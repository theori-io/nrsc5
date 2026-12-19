#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "private.h"

#define AUDIO_PCI 0x38D8D3u
#define P3_PDU_LEN ((P3_FRAME_LEN_MP3_MP11 - PCI_LEN) / 8)

/*
 * Shortened RS(255,247) headers with 159 leading zero symbols. The first
 * eight bytes are parity. Both specify codec mode 0, stream 0, one packet,
 * and LA location 15. The P1 header ends a front half at location 18268;
 * the P3 header starts the matching back half and ends it at location 572.
 * The remaining 80 bytes of each RS codeword are zero.
 */
static const uint8_t p1_header[16] = {
    0x50, 0x5a, 0x4b, 0x13, 0x37, 0x5d, 0xc0, 0x75,
    0x00, 0x00, 0x00, 0x0c, 0x02, 0x0f, 0x5c, 0x47,
};
static const uint8_t p3_header[16] = {
    0x61, 0x4c, 0x29, 0xbe, 0xe1, 0x23, 0x82, 0x19,
    0x00, 0x00, 0x00, 0x12, 0x02, 0x0f, 0x3c, 0x02,
};

static uint8_t packet_crc8(const uint8_t *data, size_t length)
{
    uint8_t crc = 0xff;
    for (size_t i = 0; i < length; ++i)
    {
        crc ^= data[i];
        for (unsigned int bit = 0; bit < 8; ++bit)
            crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x31) : (uint8_t)(crc << 1);
    }
    return crc;
}

static void make_pdu(uint8_t *pdu, size_t length, const uint8_t header[16], uint8_t fill)
{
    memset(pdu, 0, length);
    memcpy(pdu, header, 16);
    memset(pdu + 96, fill, length - 97);
    pdu[length - 1] = packet_crc8(pdu + 16, length - 17);
}

/* Reverse frame_push's bit order and PCI placement for a complete frame. */
static int push_frame(frame_t *frame, const uint8_t *pdu, size_t pdu_len,
                      unsigned int frame_bits, unsigned int pci_start,
                      unsigned int pci_step, logical_channel_t channel)
{
    uint8_t *bits = calloc(frame_bits, 1);
    if (!bits)
        return 0;

    unsigned int pci_bits = 0, data_bits = 0;
    for (unsigned int i = 0; i < frame_bits; ++i)
    {
        unsigned int bit;
        if (i >= pci_start && (i - pci_start) % pci_step == 0 && pci_bits < 24)
        {
            bit = (AUDIO_PCI >> (23 - pci_bits)) & 1;
            pci_bits++;
        }
        else
        {
            bit = (pdu[data_bits / 8] >> (7 - (data_bits % 8))) & 1;
            data_bits++;
        }
        bits[(i & ~7u) + 7u - (i & 7u)] = bit;
    }

    int valid = pci_bits == 24 && data_bits == pdu_len * 8;
    if (valid)
        frame_push(frame, bits, frame_bits, channel);
    free(bits);
    return valid;
}

static int check(int condition, const char *description)
{
    if (!condition)
        fprintf(stderr, "frame_packet_join: %s\n", description);
    return condition;
}

int main(void)
{
    nrsc5_t *radio = calloc(1, sizeof(*radio));
    if (!check(radio != NULL, "could not allocate receiver"))
        return 1;

    radio->input.radio = radio;
    radio->input.output = &radio->output;
    output_init(&radio->output, radio);
    frame_init(&radio->input.frame, &radio->input);

    int result = 1;
    frame_t *frame = &radio->input.frame;
    packet_t *joined = &radio->output.elastic[0][0].packets[1];
    packet_t *neighbor = &radio->output.elastic[0][0].packets[2];
    uint8_t marker = 'N';
    packet_ref_t pending = {
        .data = &marker,
        .size = 1,
        .seq = 2,
        .shape = PACKET_HALF_FRONT,
    };
    uint8_t p1[MAX_PDU_LEN];
    uint8_t p3[P3_PDU_LEN];

    if (!check(frame->rs_dec != NULL, "could not initialize RS decoder"))
        goto done;

    output_push(&radio->output, &pending);
    make_pdu(p1, sizeof(p1), p1_header, 'A');
    make_pdu(p3, sizeof(p3), p3_header, 'B');
    if (!check(packet_crc8(p1 + 16, sizeof(p1) - 16) == 0 &&
               packet_crc8(p3 + 16, sizeof(p3) - 16) == 0,
               "packet CRC is invalid"))
        goto done;

    /* sync_process_fm processes P1 before P3 at block 15, without a drain. */
    if (!check(push_frame(frame, p1, sizeof(p1), P1_FRAME_LEN_FM,
                          P1_FRAME_LEN_FM - 30000, 1248, P1_LOGICAL_CHANNEL),
               "could not pack P1 frame"))
        goto done;
    if (!check(joined->size == MAX_PDU_LEN - 17 &&
               joined->shape == PACKET_HALF_FRONT && joined->flags == PACKET_FLAG_NONE,
               "RS/CRC-clean P1 front half was not stored"))
        goto done;

    if (!check(push_frame(frame, p3, sizeof(p3), P3_FRAME_LEN_MP3_MP11,
                          120, 184, P3_LOGICAL_CHANNEL),
               "could not pack P3 frame"))
        goto done;
    if (!check(joined->size == 0 && joined->shape == PACKET_NONE,
               "oversized joined packet was not discarded"))
        goto done;
    if (!check(neighbor->size == 1 && neighbor->shape == PACKET_HALF_FRONT &&
               neighbor->data[0] == marker,
               "oversized join corrupted the adjacent packet"))
        goto done;

    result = 0;

done:
    frame_free(frame);
    output_free(&radio->output);
    free(radio);
    return result;
}
