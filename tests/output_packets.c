#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "defines.h"
#include "output.h"

#define CHECK(condition) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "Failed at line %d: %s\n", __LINE__, #condition); \
            return 1; \
        } \
    } while (0)

int main(void)
{
    const unsigned int front_len = 10000;
    output_t *st = calloc(1, sizeof(*st));
    uint8_t *front = malloc(front_len);
    uint8_t *back = malloc(front_len);
    uint8_t *oversized = malloc(MAX_PDU_LEN + 1);
    uint8_t marker = 'C', end = 'D';
    packet_ref_t ref = {0};

    CHECK(st && front && back && oversized);
    memset(front, 'A', front_len);
    memset(back, 'B', front_len);
    memset(oversized, 'X', MAX_PDU_LEN + 1);

    /* Keep a half-packet in the adjacent slot to detect corruption. */
    ref.seq = 1;
    ref.data = &marker;
    ref.size = 1;
    ref.shape = PACKET_HALF_FRONT;
    output_push(st, &ref);

    ref.seq = 0;
    ref.data = front;
    ref.size = front_len;
    output_push(st, &ref);
    ref.data = back;
    ref.shape = PACKET_HALF_BACK;
    output_push(st, &ref);

    packet_t *first = &st->elastic[0][0].packets[0];
    packet_t *second = &st->elastic[0][0].packets[1];
    CHECK(first->size == 0 && first->shape == PACKET_NONE);
    CHECK(second->size == 1 && second->shape == PACKET_HALF_FRONT);
    CHECK(second->data[0] == marker);

    ref.seq = 1;
    ref.data = &end;
    ref.size = 1;
    output_push(st, &ref);
    CHECK(second->size == 2 && second->shape == PACKET_FULL);
    CHECK(second->data[0] == marker && second->data[1] == end);

    /* A join that exactly fills the buffer must still be accepted. */
    ref.seq = 0;
    ref.data = front;
    ref.size = front_len;
    ref.shape = PACKET_HALF_FRONT;
    output_push(st, &ref);
    ref.data = back;
    ref.size = MAX_PDU_LEN - front_len;
    ref.shape = PACKET_HALF_BACK;
    output_push(st, &ref);
    CHECK(first->size == MAX_PDU_LEN && first->shape == PACKET_FULL);
    CHECK(first->data[0] == 'A' && first->data[front_len] == 'B');
    CHECK(first->data[MAX_PDU_LEN - 1] == 'B');

    /* An oversized single packet must not overwrite the next slot either. */
    ref.data = oversized;
    ref.size = MAX_PDU_LEN + 1;
    ref.shape = PACKET_FULL;
    output_push(st, &ref);
    CHECK(first->size == 0 && first->shape == PACKET_NONE);
    CHECK(second->size == 2 && second->data[1] == end);

    free(oversized);
    free(back);
    free(front);
    free(st);
    return 0;
}
