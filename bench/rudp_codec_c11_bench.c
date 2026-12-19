#include "rudp_codec.h"

#include <stdint.h>
#include <stdio.h>

static uint32_t bench_codec(uint32_t iters) {
    uint8_t hdr_buf[4] = {0, 0, 0, 0};
    uint8_t rec_buf[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    uint32_t acc = 0u;
    for (uint32_t i = 0u; i < iters; ++i) {
        rudp_datagram_header_s h = {
            .ack = (uint16_t)(i & 0xFFFFu),
            .ack_channel = (uint8_t)(i & 3u),
            .count = 1u,
        };
        rudp_record_s r = {
            .channel_id = (uint8_t)((i + 1u) & 3u),
            .flags = (uint8_t)(i & 15u),
            .seq_num = (uint16_t)((i * 3u) & 0xFFFFu),
            .payload = {
                .type = (uint8_t)((i + 2u) & 7u),
                .flags = (uint8_t)(i & 1u),
                .value = (uint16_t)((i * 7u + 5u) & 0xFFFFu),
            },
        };
        (void)rudp_pack_datagram_header(&h, hdr_buf, sizeof(hdr_buf));
        (void)rudp_pack_record(&r, rec_buf, sizeof(rec_buf));
        rudp_datagram_header_s uh;
        rudp_record_s ur;
        if (rudp_unpack_datagram_header(hdr_buf, sizeof(hdr_buf), &uh) == RUDP_OK) {
            acc += (uint32_t)uh.ack + (uint32_t)uh.ack_channel;
        }
        if (rudp_unpack_record(rec_buf, sizeof(rec_buf), &ur) == RUDP_OK) {
            acc += (uint32_t)ur.seq_num + (uint32_t)ur.payload.value;
        }
    }
    return acc;
}

int main(void) {
    uint32_t chk = bench_codec(2000000u);
    printf("chk=%u\n", chk);
    return 0;
}
