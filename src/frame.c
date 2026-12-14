/*
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <string.h>

#include "defines.h"
#include "frame.h"
#include "input.h"
#include "rs_char.h"
#include "private.h"

#define PCI_AUDIO 0x38D8D3
#define PCI_AUDIO_OPP 0xCE3634
#define PCI_AUDIO_FIXED 0xE3634C
#define PCI_AUDIO_FIXED_OPP 0x8D8D33
#define PCI_FIXED 0x3634CE
#define PCI_RESERVED_CW5 0x8D338D
#define PCI_RESERVED_CW6 0xD8D338
#define PCI_RESERVED_CW7 0x634CE3
#define PCI_MAX_ERRORS 4
#define PCI_COUNT 8

static const unsigned int PCI_POSSIBILITIES[PCI_COUNT] = {
    PCI_AUDIO,
    PCI_AUDIO_OPP,
    PCI_AUDIO_FIXED,
    PCI_AUDIO_FIXED_OPP,
    PCI_FIXED,
    PCI_RESERVED_CW5,
    PCI_RESERVED_CW6,
    PCI_RESERVED_CW7,
};

#define MAX_AUDIO_PACKETS 64

typedef struct
{
    unsigned int codec_mode;
    unsigned int stream_id;
    unsigned int pdu_seq;
    unsigned int blend_control;
    unsigned int per_stream_delay;
    unsigned int common_delay;
    unsigned int latency;
    unsigned int pfirst;
    unsigned int plast;
    unsigned int seq;
    unsigned int nop;
    unsigned int hef;
    unsigned int la_location;
} frame_header_t;

typedef struct
{
    unsigned int class_ind;
    unsigned int prog_num;
    unsigned int pdu_len;
    unsigned int prog_type;
    unsigned int access;
    unsigned int applied_services;
    unsigned int pdu_marker;
} hef_t;

static const uint8_t crc8_tab[] = {
    0, 0x31, 0x62, 0x53, 0xC4, 0xF5, 0xA6, 0x97, 0xB9,
    0x88, 0xDB, 0xEA, 0x7D, 0x4C, 0x1F, 0x2E, 0x43, 0x72,
    0x21, 0x10, 0x87, 0xB6, 0xE5, 0xD4, 0xFA, 0xCB, 0x98,
    0xA9, 0x3E, 0xF, 0x5C, 0x6D, 0x86, 0xB7, 0xE4, 0xD5,
    0x42, 0x73, 0x20, 0x11, 0x3F, 0xE, 0x5D, 0x6C, 0xFB,
    0xCA, 0x99, 0xA8, 0xC5, 0xF4, 0xA7, 0x96, 1, 0x30,
    0x63, 0x52, 0x7C, 0x4D, 0x1E, 0x2F, 0xB8, 0x89, 0xDA,
    0xEB, 0x3D, 0xC, 0x5F, 0x6E, 0xF9, 0xC8, 0x9B, 0xAA,
    0x84, 0xB5, 0xE6, 0xD7, 0x40, 0x71, 0x22, 0x13, 0x7E,
    0x4F, 0x1C, 0x2D, 0xBA, 0x8B, 0xD8, 0xE9, 0xC7, 0xF6,
    0xA5, 0x94, 3, 0x32, 0x61, 0x50, 0xBB, 0x8A, 0xD9,
    0xE8, 0x7F, 0x4E, 0x1D, 0x2C, 2, 0x33, 0x60, 0x51,
    0xC6, 0xF7, 0xA4, 0x95, 0xF8, 0xC9, 0x9A, 0xAB, 0x3C,
    0xD, 0x5E, 0x6F, 0x41, 0x70, 0x23, 0x12, 0x85, 0xB4,
    0xE7, 0xD6, 0x7A, 0x4B, 0x18, 0x29, 0xBE, 0x8F, 0xDC,
    0xED, 0xC3, 0xF2, 0xA1, 0x90, 7, 0x36, 0x65, 0x54,
    0x39, 8, 0x5B, 0x6A, 0xFD, 0xCC, 0x9F, 0xAE, 0x80,
    0xB1, 0xE2, 0xD3, 0x44, 0x75, 0x26, 0x17, 0xFC, 0xCD,
    0x9E, 0xAF, 0x38, 9, 0x5A, 0x6B, 0x45, 0x74, 0x27,
    0x16, 0x81, 0xB0, 0xE3, 0xD2, 0xBF, 0x8E, 0xDD, 0xEC,
    0x7B, 0x4A, 0x19, 0x28, 6, 0x37, 0x64, 0x55, 0xC2,
    0xF3, 0xA0, 0x91, 0x47, 0x76, 0x25, 0x14, 0x83, 0xB2,
    0xE1, 0xD0, 0xFE, 0xCF, 0x9C, 0xAD, 0x3A, 0xB, 0x58,
    0x69, 4, 0x35, 0x66, 0x57, 0xC0, 0xF1, 0xA2, 0x93,
    0xBD, 0x8C, 0xDF, 0xEE, 0x79, 0x48, 0x1B, 0x2A, 0xC1,
    0xF0, 0xA3, 0x92, 5, 0x34, 0x67, 0x56, 0x78, 0x49,
    0x1A, 0x2B, 0xBC, 0x8D, 0xDE, 0xEF, 0x82, 0xB3, 0xE0,
    0xD1, 0x46, 0x77, 0x24, 0x15, 0x3B, 0xA, 0x59, 0x68,
    0xFF, 0xCE, 0x9D, 0xAC
};

static const uint16_t fcs_tab[] = {
    0x0000, 0x1189, 0x2312, 0x329b, 0x4624, 0x57ad, 0x6536, 0x74bf,
    0x8c48, 0x9dc1, 0xaf5a, 0xbed3, 0xca6c, 0xdbe5, 0xe97e, 0xf8f7,
    0x1081, 0x0108, 0x3393, 0x221a, 0x56a5, 0x472c, 0x75b7, 0x643e,
    0x9cc9, 0x8d40, 0xbfdb, 0xae52, 0xdaed, 0xcb64, 0xf9ff, 0xe876,
    0x2102, 0x308b, 0x0210, 0x1399, 0x6726, 0x76af, 0x4434, 0x55bd,
    0xad4a, 0xbcc3, 0x8e58, 0x9fd1, 0xeb6e, 0xfae7, 0xc87c, 0xd9f5,
    0x3183, 0x200a, 0x1291, 0x0318, 0x77a7, 0x662e, 0x54b5, 0x453c,
    0xbdcb, 0xac42, 0x9ed9, 0x8f50, 0xfbef, 0xea66, 0xd8fd, 0xc974,
    0x4204, 0x538d, 0x6116, 0x709f, 0x0420, 0x15a9, 0x2732, 0x36bb,
    0xce4c, 0xdfc5, 0xed5e, 0xfcd7, 0x8868, 0x99e1, 0xab7a, 0xbaf3,
    0x5285, 0x430c, 0x7197, 0x601e, 0x14a1, 0x0528, 0x37b3, 0x263a,
    0xdecd, 0xcf44, 0xfddf, 0xec56, 0x98e9, 0x8960, 0xbbfb, 0xaa72,
    0x6306, 0x728f, 0x4014, 0x519d, 0x2522, 0x34ab, 0x0630, 0x17b9,
    0xef4e, 0xfec7, 0xcc5c, 0xddd5, 0xa96a, 0xb8e3, 0x8a78, 0x9bf1,
    0x7387, 0x620e, 0x5095, 0x411c, 0x35a3, 0x242a, 0x16b1, 0x0738,
    0xffcf, 0xee46, 0xdcdd, 0xcd54, 0xb9eb, 0xa862, 0x9af9, 0x8b70,
    0x8408, 0x9581, 0xa71a, 0xb693, 0xc22c, 0xd3a5, 0xe13e, 0xf0b7,
    0x0840, 0x19c9, 0x2b52, 0x3adb, 0x4e64, 0x5fed, 0x6d76, 0x7cff,
    0x9489, 0x8500, 0xb79b, 0xa612, 0xd2ad, 0xc324, 0xf1bf, 0xe036,
    0x18c1, 0x0948, 0x3bd3, 0x2a5a, 0x5ee5, 0x4f6c, 0x7df7, 0x6c7e,
    0xa50a, 0xb483, 0x8618, 0x9791, 0xe32e, 0xf2a7, 0xc03c, 0xd1b5,
    0x2942, 0x38cb, 0x0a50, 0x1bd9, 0x6f66, 0x7eef, 0x4c74, 0x5dfd,
    0xb58b, 0xa402, 0x9699, 0x8710, 0xf3af, 0xe226, 0xd0bd, 0xc134,
    0x39c3, 0x284a, 0x1ad1, 0x0b58, 0x7fe7, 0x6e6e, 0x5cf5, 0x4d7c,
    0xc60c, 0xd785, 0xe51e, 0xf497, 0x8028, 0x91a1, 0xa33a, 0xb2b3,
    0x4a44, 0x5bcd, 0x6956, 0x78df, 0x0c60, 0x1de9, 0x2f72, 0x3efb,
    0xd68d, 0xc704, 0xf59f, 0xe416, 0x90a9, 0x8120, 0xb3bb, 0xa232,
    0x5ac5, 0x4b4c, 0x79d7, 0x685e, 0x1ce1, 0x0d68, 0x3ff3, 0x2e7a,
    0xe70e, 0xf687, 0xc41c, 0xd595, 0xa12a, 0xb0a3, 0x8238, 0x93b1,
    0x6b46, 0x7acf, 0x4854, 0x59dd, 0x2d62, 0x3ceb, 0x0e70, 0x1ff9,
    0xf78f, 0xe606, 0xd49d, 0xc514, 0xb1ab, 0xa022, 0x92b9, 0x8330,
    0x7bc7, 0x6a4e, 0x58d5, 0x495c, 0x3de3, 0x2c6a, 0x1ef1, 0x0f78
};

/* Good final FCS value */
#define VALIDFCS16 0xf0b8

static uint8_t crc8(const uint8_t *pkt, unsigned int cnt)
{
    unsigned int i, crc = 0xFF;
    for (i = 0; i < cnt; ++i)
        crc = crc8_tab[crc ^ pkt[i]];
    return crc;
}

static uint16_t fcs16(const uint8_t *cp, int len)
{
    uint16_t crc = 0xFFFF;
    while (len--)
        crc = (crc >> 8) ^ fcs_tab[(crc ^ *cp++) & 0xFF];
    return (crc);
}

static int has_audio(unsigned int pci)
{
    return pci == PCI_AUDIO
           || pci == PCI_AUDIO_OPP
           || pci == PCI_AUDIO_FIXED
           || pci == PCI_AUDIO_FIXED_OPP;
}

static int has_fixed(unsigned int pci)
{
    return pci == PCI_AUDIO_FIXED
           || pci == PCI_AUDIO_FIXED_OPP
           || pci == PCI_FIXED;
}

static int fix_header(frame_t *st, uint8_t *buf)
{
    uint8_t hdr[RS_BLOCK_LEN];
    int i, corrections;

    memset(hdr, 0, RS_BLOCK_LEN-RS_CODEWORD_LEN);
    for (i = 0; i < RS_CODEWORD_LEN; i++)
        hdr[RS_BLOCK_LEN-i-1] = buf[i];

    corrections = decode_rs_char(st->rs_dec, hdr, NULL, 0);

    if (corrections == -1)
        return 0;

    for (i = 0; i < RS_BLOCK_LEN-RS_CODEWORD_LEN; i++)
        if (hdr[i] != 0)
            return 0;

    for (i = 0; i < RS_CODEWORD_LEN; i++)
        buf[i] = hdr[RS_BLOCK_LEN-i-1];
    return 1;
}

static void parse_header(uint8_t *buf, frame_header_t *hdr)
{
    hdr->codec_mode = buf[8] & 0xf;
    hdr->stream_id = (buf[8] >> 4) & 0x3;
    hdr->pdu_seq = (buf[8] >> 6) | ((buf[9] & 1) << 2);
    hdr->blend_control = (buf[9] >> 1) & 0x3;
    hdr->per_stream_delay = buf[9] >> 3;
    hdr->common_delay = buf[10] & 0x3f;
    hdr->latency = (buf[10] >> 6) | ((buf[11] & 1) << 2);
    hdr->pfirst = (buf[11] >> 1) & 1;
    hdr->plast = (buf[11] >> 2) & 1;
    hdr->seq = (buf[11] >> 3) | ((buf[12] & 1) << 5);
    hdr->nop = (buf[12] >> 1) & 0x3f;
    hdr->hef = buf[12] >> 7;
    hdr->la_location = buf[13];
}

static unsigned int parse_hef(uint8_t *buf, unsigned int length, hef_t *hef)
{
    uint8_t *byte = buf, *end = buf + length;

    do
    {
        if (byte >= end) return length;

        switch ((*byte >> 4) & 0x7)
        {
            case 0:
                hef->class_ind = *byte & 0xf;
                break;
            case 1:
                hef->prog_num = (*byte >> 1) & 0x7;
                if (*byte & 0x1)
                {
                    if (byte + 2 >= end) return length;
                    byte++;
                    hef->pdu_len = (*byte & 0x7f) << 7;
                    byte++;
                    hef->pdu_len |= (*byte & 0x7f);
                }
                break;
            case 2:
                if (byte + 1 >= end) return length;
                hef->access = (*byte >> 3) & 0x1;
                hef->prog_type = (*byte & 0x1) << 7;
                byte++;
                hef->prog_type |= (*byte & 0x7f);
                break;
            case 3:
                if (*byte & 0x8)
                {
                    if (byte + 4 >= end) return length;
                    byte += 4;
                }
                else
                {
                    if (byte + 3 >= end) return length;
                    byte += 3;
                }
                break;
            case 4:
                if (*byte & 0x8)
                {
                    if (byte + 3 >= end) return length;
                    hef->applied_services = (*byte & 0x7);
                    byte++;
                    hef->pdu_marker = (*byte & 0x7f) << 14;
                    byte++;
                    hef->pdu_marker |= (*byte & 0x7f) << 7;
                    byte++;
                    hef->pdu_marker |= (*byte & 0x7f);
                }
                else
                {
                    if (byte + 1 >= end) return length;
                    byte++;
                }
                break;
            default:
                log_debug("unknown header expansion ID");
        }
    } while (*(byte++) & 0x80);

    return byte - buf;
}

static unsigned int calc_lc_bits(frame_header_t *hdr)
{
    switch(hdr->codec_mode)
    {
    case 0:
        return 16;
    case 1:
    case 2:
    case 3:
        if (hdr->stream_id == 0)
            return 12;
        else
            return 16;
    case 10:
    case 13:
        return 12;
    default:
        log_warn("unknown codec field (%d)", hdr->codec_mode);
        return 16;
    }
}

static unsigned int calc_avg_packets(frame_header_t *hdr)
{
    switch(hdr->codec_mode)
    {
        case 0:
            return 32;
        case 1:
        case 2:
        case 3:
            if (hdr->stream_id == 0)
                return 4;
            else
                return 32;
        case 10:
            if (hdr->stream_id == 0)
                return 32;
            else
                return 4;
        case 13:
            return 4;
        default:
            log_warn("unknown codec field (%d)", hdr->codec_mode);
            return 32;
    }
}

static unsigned int parse_location(uint8_t *buf, unsigned int lc_bits, unsigned int i)
{
    if (lc_bits == 16)
        return (buf[2*i + 1] << 8) | buf[2*i];
    else
    {
        if (i % 2 == 0)
            return ((buf[i/2*3 + 1] & 0xf) << 8) | buf[i/2*3];
        else
            return (buf[i/2*3 + 2] << 4) | (buf[i/2*3 + 1] >> 4);
    }
}

static int unescape_hdlc(uint8_t *data, int length)
{
    uint8_t *p = data;

    for (int i = 0; i < length; i++)
    {
        if (data[i] == 0x7D)
            *p++ = data[++i] | 0x20;
        else
            *p++ = data[i];
    }

    return p - data;
}

static void aas_push(frame_t *st, uint8_t* psd, unsigned int length, logical_channel_t lc)
{
    (void)lc; // UNUSED

    length = unescape_hdlc(psd, length);

    if (length == 0)
    {
        // empty frames are used as padding
    }
    else if (fcs16(psd, length) != VALIDFCS16)
    {
        // occasional CRC errors are normal, because transmitters abandon their HDLC
        // frame mid-stream when switching to new PSD data
    }
    else if (psd[0] != 0x21)
    {
        log_warn("unknown AAS protocol %x", psd[0]);
    }
    else
    {
        // remove protocol and fcs fields
        output_aas_push(st->input->output, psd + 1, length - 3);
    }
}

static void parse_hdlc(frame_t *st, void (*process)(frame_t *, uint8_t *, unsigned int, logical_channel_t), uint8_t *buffer, int *bufidx, int bufsz, uint8_t *input, size_t inlen, logical_channel_t lc)
{
    for (size_t i = 0; i < inlen; i++)
    {
        uint8_t byte = input[i];
        if (byte == 0x7E)
        {
            if (*bufidx >= 0)
                process(st, buffer, *bufidx, lc);
            *bufidx = 0;
        }
        else if (*bufidx >= 0)
        {
            if (*bufidx == bufsz)
            {
                log_error("HDLC buffer overflow");
                *bufidx = -1;
                continue;
            }
            buffer[(*bufidx)++] = byte;
        }
    }
}

static void process_fixed_ccc(frame_t *st, uint8_t *buf, unsigned int buflen, logical_channel_t lc)
{
    ccc_data_t *ccc_data = &st->ccc_data[lc];
    buflen = unescape_hdlc(buf, buflen);

    // padding
    if (buflen == 0)
        return;

    // ignore new CCC packets (XXX they shouldn't change)
    if (ccc_data->fixed_ready)
        return;

    if (fcs16(buf, buflen) != VALIDFCS16)
    {
        log_info("bad CCC checksum");
        return;
    }

    for (unsigned int i = 0; i < MAX_FIXED_SUBCHANNELS; i++)
    {
        fixed_subchannel_t *subch = &ccc_data->subchannel[i];
        subch->mode = 0;
        subch->length = 0;

        if (5 + i * 4 <= buflen)
        {
            uint16_t mode = buf[1 + i * 4] | (buf[2 + i * 4] << 8);
            uint16_t length = buf[3 + i * 4] | (buf[4 + i * 4] << 8);

            if (mode == 0)
            {
                subch->mode = mode;
                subch->length = length;
                subch->block_idx = 0;
                subch->idx = -1;
            }
            else
            {
                log_warn("Subchannel mode %04X not supported", mode);
            }
        }
    }

    ccc_data->fixed_ready = 1;
}

/* FIXME: We only support mode=0 (no FEC, no interleaving) */
static void process_fixed_block(frame_t *st, int i, logical_channel_t lc)
{
    ccc_data_t *ccc_data = &st->ccc_data[lc];
    fixed_subchannel_t *subch = &ccc_data->subchannel[i];
    parse_hdlc(st, aas_push, subch->data, &subch->idx, MAX_AAS_LEN, &subch->blocks[4], 255, lc);
}

static unsigned int sync_width(uint8_t byte)
{
    if (byte == 0x00)
        return 1;
    else if ((byte >> 4) == (byte & 0xf))
        return (byte & 0xf) * 2;
    else
        return 0; // invalid
}

static size_t process_fixed_data(frame_t *st, size_t length, logical_channel_t lc)
{
    ccc_data_t *ccc_data = &st->ccc_data[lc];

    static const uint8_t bbm[] = { 0x7D, 0x3A, 0xE2, 0x42 };
    uint8_t *p = &st->buffer[length - 1];

    if (ccc_data->sync_count < 2)
    {
        unsigned int width = sync_width(*p);
        if ((width > 0) && (ccc_data->sync_width == width))
            ccc_data->sync_count++;
        else
            ccc_data->sync_count = 0;
        ccc_data->sync_width = width;

        if (ccc_data->sync_count < 2)
            return p - st->buffer;
    }

    p -= ccc_data->sync_width;
    parse_hdlc(st, process_fixed_ccc, ccc_data->ccc_buf, &ccc_data->ccc_idx, sizeof(ccc_data->ccc_buf), p, ccc_data->sync_width, lc);

    // wait until we have subchannel information
    if (!ccc_data->fixed_ready)
        return p - st->buffer;

    for (int i = MAX_FIXED_SUBCHANNELS - 1; i >= 0; i--)
    {
        fixed_subchannel_t *subch = &ccc_data->subchannel[i];
        int length = subch->length;

        if (length == 0)
            continue;

        p -= length;
        for (int j = 0; j < length; j++)
        {
            subch->blocks[subch->block_idx++] = p[j];
            if (subch->block_idx == 4 && memcmp(subch->blocks, bbm, sizeof(bbm)) != 0)
            {
                // mis-aligned, skip a byte
                memmove(subch->blocks, subch->blocks + 1, 3);
                subch->block_idx--;
            }

            if (subch->block_idx == 255 + 4)
            {
                // we have a complete block, deinterleave and process
                process_fixed_block(st, i, lc);
                subch->block_idx = 0;
            }
        }
    }

    return p - st->buffer;
}

void frame_process(frame_t *st, size_t length, logical_channel_t lc, unsigned int pci)
{
    unsigned int offset = 0;
    unsigned int audio_end = length;

    if (has_fixed(pci))
        audio_end = process_fixed_data(st, length, lc);

    if (!has_audio(pci))
        return;

    while (offset < audio_end - RS_CODEWORD_LEN)
    {
        unsigned int start = offset;
        unsigned int j, lc_bits, loc_bytes, prog, avg, seq, output_offset;
        unsigned short locations[MAX_AUDIO_PACKETS];
        frame_header_t hdr = {0};
        hef_t hef = {0};

        if (!fix_header(st, st->buffer + offset))
            return;

        parse_header(st->buffer + offset, &hdr);
        offset += 14;
        lc_bits = calc_lc_bits(&hdr);
        loc_bytes = ((lc_bits * hdr.nop) + 4) / 8;
        if (start + hdr.la_location + 1 < offset + loc_bytes || start + hdr.la_location >= audio_end)
            return;

        for (j = 0; j < hdr.nop; j++)
        {
            locations[j] = parse_location(st->buffer + offset, lc_bits, j);
            if (j == 0 && locations[j] <= hdr.la_location) return;
            if (j > 0 && locations[j] <= locations[j-1]) return;
            if (start + locations[j] >= audio_end) return;
        }
        offset += loc_bytes;

        if (hdr.stream_id >= MAX_STREAMS)
        {
            log_warn("invalid stream_id: %d", hdr.stream_id);
            offset = start + locations[hdr.nop - 1] + 1;
            continue;
        }

        if (hdr.hef)
            offset += parse_hef(st->buffer + offset, audio_end - offset, &hef);
        prog = hef.prog_num;
        audio_service_t *service = &st->services[prog];

        if ((hdr.stream_id == 0) && (
            (service->access != (int) hef.access) ||
            (service->type != (int) hef.prog_type) ||
            (service->codec_mode != (int) hdr.codec_mode) ||
            (service->blend_control != (int) hdr.blend_control) ||
            (service->digital_audio_gain != (int) hdr.per_stream_delay) ||
            (service->common_delay != (int) hdr.common_delay) ||
            (service->latency != (int) hdr.latency)
        ))
        {
            service->access = hef.access;
            service->type = hef.prog_type;
            service->codec_mode = hdr.codec_mode;
            service->blend_control = hdr.blend_control;
            service->digital_audio_gain = hdr.per_stream_delay;
            service->common_delay = hdr.common_delay;
            service->latency = hdr.latency;

            nrsc5_report_audio_service(
                st->input->radio,
                prog,
                service->access,
                service->type,
                service->codec_mode,
                service->blend_control,
                (service->digital_audio_gain < 16) ? service->digital_audio_gain : (service->digital_audio_gain - 32),
                service->common_delay * 4,
                service->latency * 2
            );
        }

        avg = calc_avg_packets(&hdr);
        seq = (ELASTIC_BUFFER_LEN + hdr.seq - hdr.pfirst) % ELASTIC_BUFFER_LEN;

        output_offset = (ELASTIC_BUFFER_LEN + (hdr.pdu_seq * avg) - (hdr.latency * 2)) % ELASTIC_BUFFER_LEN;
        if (((ELASTIC_BUFFER_LEN + seq - output_offset) % ELASTIC_BUFFER_LEN) >= (ELASTIC_BUFFER_LEN / 2))
            output_offset = (output_offset + (ELASTIC_BUFFER_LEN / 2)) % ELASTIC_BUFFER_LEN;

        output_align(st->input->output, prog, hdr.stream_id, output_offset);

        parse_hdlc(st, aas_push, st->psd_buf[prog], &st->psd_idx[prog], MAX_AAS_LEN, st->buffer + offset, start + hdr.la_location + 1 - offset, lc);
        offset = start + hdr.la_location + 1;

        for (j = 0; j < hdr.nop; ++j)
        {
            unsigned int cnt = start + locations[j] - offset;
            uint8_t crc = crc8(st->buffer + offset, cnt + 1);

            packet_ref_t ref;
            ref.program = prog;
            ref.stream_id = hdr.stream_id;
            ref.data = st->buffer + offset;
            ref.size = cnt;
            ref.seq = seq;
            ref.flags = PACKET_FLAG_NONE;

            if (crc != 0)
                ref.flags |= PACKET_FLAG_CRC_ERROR;
            if (j == 0 && hdr.pfirst)
                ref.shape = PACKET_HALF_BACK;
            else if (j == hdr.nop - 1 && hdr.plast)
                ref.shape = PACKET_HALF_FRONT;
            else
                ref.shape = PACKET_FULL;

            output_push(st->input->output, &ref);

            offset += cnt + 1;
            seq = (seq + 1) % ELASTIC_BUFFER_LEN;
        }
    }

}

static unsigned int pop_count(unsigned int n)
{
    int c = 0;
    for (; n; ++c)
        n &= n - 1;
    return c;
}

static int fuzzy_pci(const unsigned int pci, const unsigned int pci_len, unsigned int* match)
{
    for (int i = 0; i < PCI_COUNT; i++)
    {
        const unsigned int score = pop_count((pci ^ PCI_POSSIBILITIES[i]) >> (24 - pci_len));
        if (score <= PCI_MAX_ERRORS) {
            *match = PCI_POSSIBILITIES[i];
            return (int) score;
        }
    }
    return -1;
}

void frame_push(frame_t *st, uint8_t *bits, size_t length, logical_channel_t lc)
{
    unsigned int start, offset, pci_len;
    unsigned int i, j = 0, h = 0, header = 0, val = 0;
    uint8_t *ptr = st->buffer;

    switch (length)
    {
    case P1_FRAME_LEN_FM:
        start = P1_FRAME_LEN_FM - 30000;
        offset = 1248;
        pci_len = 24;
        break;
    case P3_FRAME_LEN_MP3_MP11:
        start = 120;
        offset = 184;
        pci_len = 24;
        break;
    case P3_FRAME_LEN_MP2:
        start = 120;
        offset = 88;
        pci_len = 24;
        break;
    case P1_FRAME_LEN_AM:
        start = 120;
        offset = 160;
        pci_len = 22;
        break;
    case P3_FRAME_LEN_MA1:
        start = 120;
        offset = 992;
        pci_len = 24;
        break;
    case P3_FRAME_LEN_MA3:
        start = 120;
        offset = 1240;
        pci_len = 24;
        break;
    default:
        log_error("Unknown frame length: %u", (unsigned int)length);
        return;
    }

    for (i = 0; i < length; ++i)
    {
        // swap bit order
        unsigned int byte_start = (i>>3)<<3;
        unsigned int byte_len = (length - byte_start < 8) ? length - byte_start : 8;
        uint8_t bit = bits[byte_start + byte_len - 1 - (i & 7)];

        if (i >= start && ((i - start) % offset) == 0 && h < pci_len)
        {
            header |= bit << (23 - h);
            ++h;
        }
        else
        {
            val |= bit << (7 - j);
            if (++j == 8)
            {
                *ptr++ = val;
                val = 0;
                j = 0;
            }
        }
    }

    unsigned int pci;
    if (fuzzy_pci(header, pci_len, &pci) < 0)
    {
        if (lc == P1_LOGICAL_CHANNEL)
        {
            if (st->input->radio->mode == NRSC5_MODE_FM)
                sync_p1_frame_bad(&st->input->sync);
            else
                input_set_sync_state(st->input, SYNC_STATE_NONE);
        }
        return;
    }

    if (lc == P1_LOGICAL_CHANNEL && st->input->radio->mode == NRSC5_MODE_FM)
        sync_p1_frame_ok(&st->input->sync);
    
    frame_process(st, ptr - st->buffer, lc, pci);
}

void frame_reset(frame_t *st)
{
    for (int prog = 0; prog < MAX_PROGRAMS; prog++)
    {
        st->services[prog].access = -1;
        st->services[prog].type = -1;
        st->services[prog].codec_mode = -1;
        st->services[prog].blend_control = -1;
        st->services[prog].digital_audio_gain = -1;
        st->services[prog].common_delay = -1;
        st->services[prog].latency = -1;
        }

    for (int prog = 0; prog < MAX_PROGRAMS; prog++)
    {
        st->psd_idx[prog] = -1;
    }

    for (int channel = 0; channel < NUM_LOGICAL_CHANNELS; channel++)
    {
        st->ccc_data[channel].fixed_ready = 0;
        st->ccc_data[channel].sync_width = 0;
        st->ccc_data[channel].sync_count = 0;
        st->ccc_data[channel].ccc_idx = -1;
    }
}

void frame_init(frame_t *st, input_t *input)
{
    st->input = input;
    st->rs_dec = init_rs_char(8, 0x11d, 1, 1, 8);
    frame_reset(st);
}

void frame_free(frame_t *st)
{
    free_rs_char(st->rs_dec);
}
