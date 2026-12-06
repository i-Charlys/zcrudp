#include "protocol_profiles.h"
#include "protocol_rudp.h"
#include "rudp_crypto.h"
#include "rudp_nextgen.h"
#include "rudp_zcv_validator.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint32_t prng_next(uint32_t *state) {
  uint32_t x = *state;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  *state = x;
  return x;
}

static bool expected_record_flags_valid(uint8_t flags, uint16_t seq_num) {
  if ((flags & ~RUDP_RECORD_VALID_FLAGS_MASK) != 0U) {
    return false;
  }
  bool is_ack = (flags & RUDP_RECORD_FLAG_ACK) != 0U;
  bool is_rel = (flags & RUDP_RECORD_FLAG_RELIABLE) != 0U;
  bool is_fec = (flags & RUDP_RECORD_FLAG_FEC_PARITY) != 0U;
  bool is_fwd = (flags & RUDP_RECORD_FLAG_FWD_SEQ) != 0U;
  bool is_ack_vec = (flags & RUDP_RECORD_FLAG_ACK_VEC) != 0U;
  bool has_req =
      (flags & (RUDP_RECORD_FLAG_SREQ | RUDP_RECORD_FLAG_DREQ)) != 0U;
  unsigned kind_count =
      (unsigned)is_ack + (unsigned)is_rel + (unsigned)is_fec + (unsigned)is_fwd;
  if (is_ack) {
    return (kind_count == 1U) && !has_req;
  }
  if (is_rel) {
    return (kind_count == 1U) && !is_ack_vec;
  }
  if (is_fec) {
    return (flags == RUDP_RECORD_FLAG_FEC_PARITY) && ((seq_num & 1U) == 0U);
  }
  if (is_fwd) {
    return flags == RUDP_RECORD_FLAG_FWD_SEQ;
  }
  return (flags & (uint8_t)~RUDP_RECORD_FLAG_SREQ) == 0U;
}

static void make_raw_record(uint8_t out[8], uint8_t ch, uint8_t flags,
                            uint16_t seq, uint8_t ptype, uint8_t pflags,
                            uint16_t pval) {
  out[0] = ch;
  out[1] = flags;
  out[2] = (uint8_t)(seq >> 8);
  out[3] = (uint8_t)(seq & 0xFFU);
  out[4] = ptype;
  out[5] = pflags;
  out[6] = (uint8_t)(pval >> 8);
  out[7] = (uint8_t)(pval & 0xFFU);
}

static void make_raw_header(uint8_t out[4], uint16_t ack, uint8_t ack_ch,
                            uint8_t count) {
  out[0] = (uint8_t)(ack >> 8);
  out[1] = (uint8_t)(ack & 0xFFU);
  out[2] = ack_ch;
  out[3] = count;
}

typedef struct {
  rudp_crypto_ctx_s *inner;
  uint32_t open_calls;
} counting_crypto_ctx_s;

static int counting_seal(void *ctx, const uint8_t *aad, size_t aad_len,
                         const uint8_t *pt, size_t pt_len, uint8_t *out,
                         size_t max_out) {
  counting_crypto_ctx_s *c = (counting_crypto_ctx_s *)ctx;
  return rudp_crypto_seal(c->inner, aad, aad_len, pt, pt_len, out, max_out);
}

static int counting_open(void *ctx, const uint8_t *aad, size_t aad_len,
                         const uint8_t *in_wire, size_t in_len, uint8_t *pt,
                         size_t max_pt) {
  counting_crypto_ctx_s *c = (counting_crypto_ctx_s *)ctx;
  c->open_calls++;
  return rudp_crypto_open(c->inner, aad, aad_len, in_wire, in_len, pt, max_pt);
}

static void test_zcv_direct_unit_and_exhaustive_flags(void) {
  uint8_t rec_buf[16];
  memset(rec_buf, 0, sizeof(rec_buf));

  /* NULL, truncated, length mismatch, overflow, invalid max_channels/channel */
  assert(rudp_zcv_validate_record(NULL, 8U, RUDP_MAX_CHANNELS) ==
         RUDP_ZCV_ERR_NULL);
  for (size_t len = 0U; len < 8U; ++len) {
    assert(rudp_zcv_validate_record(rec_buf, len, RUDP_MAX_CHANNELS) ==
           RUDP_ZCV_ERR_TRUNCATED);
  }
  assert(rudp_zcv_validate_record(rec_buf, 9U, RUDP_MAX_CHANNELS) ==
         RUDP_ZCV_ERR_LENGTH_MISMATCH);
  assert(rudp_zcv_validate_record(rec_buf, 16U, RUDP_MAX_CHANNELS) ==
         RUDP_ZCV_ERR_LENGTH_MISMATCH);
  assert(rudp_zcv_validate_record(rec_buf, (size_t)0x80000000ULL,
                                  RUDP_MAX_CHANNELS) == RUDP_ZCV_ERR_OVERFLOW);
  assert(rudp_zcv_validate_record(rec_buf, SIZE_MAX, RUDP_MAX_CHANNELS) ==
         RUDP_ZCV_ERR_OVERFLOW);
  assert(rudp_zcv_validate_record(rec_buf, 8U, 0U) == RUDP_ZCV_ERR_BAD_FIELD);
  make_raw_record(rec_buf, RUDP_MAX_CHANNELS, RUDP_RECORD_FLAG_RELIABLE, 0U, 1U,
                  0U, 2U);
  assert(rudp_zcv_validate_record(rec_buf, 8U, RUDP_MAX_CHANNELS) ==
         RUDP_ZCV_ERR_BAD_FIELD);
  make_raw_record(rec_buf, 255U, RUDP_RECORD_FLAG_RELIABLE, 0U, 1U, 0U, 2U);
  assert(rudp_zcv_validate_record(rec_buf, 8U, 255U) ==
         RUDP_ZCV_ERR_BAD_FIELD);

  /* Exhaustive 256-flag sweep for both even (0) and odd (1) seq_num */
  for (unsigned f = 0U; f < 256U; ++f) {
    uint8_t flags = (uint8_t)f;
    for (uint16_t seq = 0U; seq <= 1U; ++seq) {
      make_raw_record(rec_buf, 0U, flags, seq, 1U, 0U, 42U);
      bool exp_ok = expected_record_flags_valid(flags, seq);
      RudpZcvStatus st = rudp_zcv_validate_record(rec_buf, 8U, RUDP_MAX_CHANNELS);
      assert((st == RUDP_ZCV_OK) == exp_ok);

      uint8_t dgram[12];
      make_raw_header(dgram, 123U, 0U, 1U);
      memcpy(dgram + 4U, rec_buf, 8U);
      rudp_datagram_header_s hdr_out = {0};
      rudp_record_s rec_out = {0};
      int uret = rudp_unpack_datagram(dgram, sizeof(dgram), &hdr_out, &rec_out, 1U);
      assert((uret == RUDP_OK) == exp_ok);
      if (!exp_ok) {
        assert(uret == RUDP_ERR_INVALID_ARG);
        assert(hdr_out.ack == 0U && hdr_out.count == 0U);
      } else {
        assert(hdr_out.ack == 123U && hdr_out.count == 1U);
        assert(rec_out.flags == flags && rec_out.seq_num == seq);
      }
    }
  }

  /* Datagram header boundaries & max 255-record round-trip */
  uint8_t big_dgram[4U + 255U * 8U];
  make_raw_header(big_dgram, 0xABCDU, (uint8_t)(RUDP_MAX_CHANNELS - 1U), 255U);
  for (uint8_t i = 0U; i < 255U; ++i) {
    uint8_t fl = (i % 5U == 0U) ? RUDP_RECORD_FLAG_RELIABLE
               : (i % 5U == 1U) ? RUDP_RECORD_FLAG_ACK
               : (i % 5U == 2U) ? (uint8_t)(RUDP_RECORD_FLAG_ACK | RUDP_RECORD_FLAG_ACK_VEC)
               : (i % 5U == 3U) ? RUDP_RECORD_FLAG_FWD_SEQ
                                : RUDP_RECORD_FLAG_FEC_PARITY;
    uint16_t seq = (fl == RUDP_RECORD_FLAG_FEC_PARITY) ? (uint16_t)(i * 2U) : (uint16_t)i;
    make_raw_record(big_dgram + 4U + (size_t)i * 8U,
                    (uint8_t)(i % RUDP_MAX_CHANNELS), fl, seq, 7U, 0U, i);
  }
  RudpZcvDatagramView view = {0};
  assert(rudp_zcv_validate_datagram_view(big_dgram, sizeof(big_dgram),
                                         RUDP_MAX_CHANNELS, &view) == RUDP_ZCV_OK);
  assert(view.ack == 0xABCDU && view.ack_channel == RUDP_MAX_CHANNELS - 1U &&
         view.count == 255U);

  rudp_datagram_header_s big_hdr = {0};
  rudp_record_s big_recs[255];
  assert(rudp_unpack_datagram(big_dgram, sizeof(big_dgram), &big_hdr, big_recs,
                              255U) == RUDP_OK);
  assert(big_hdr.ack == 0xABCDU && big_hdr.count == 255U);
  assert(rudp_unpack_datagram(big_dgram, sizeof(big_dgram), &big_hdr, big_recs,
                              254U) == RUDP_ERR_INVALID_ARG);
  assert(rudp_zcv_validate_datagram(big_dgram, sizeof(big_dgram) - 1U,
                                    RUDP_MAX_CHANNELS) == RUDP_ZCV_ERR_TRUNCATED);
  assert(rudp_zcv_validate_datagram(big_dgram, sizeof(big_dgram), 0U) ==
         RUDP_ZCV_ERR_BAD_FIELD);

  /* Trailing bytes and overflow on count==0 */
  uint8_t empty_dgram[8];
  make_raw_header(empty_dgram, 7U, 0U, 0U);
  assert(rudp_zcv_validate_datagram(empty_dgram, 4U, RUDP_MAX_CHANNELS) ==
         RUDP_ZCV_OK);
  assert(rudp_zcv_validate_datagram(empty_dgram, 5U, RUDP_MAX_CHANNELS) ==
         RUDP_ZCV_ERR_LENGTH_MISMATCH);
  assert(rudp_zcv_validate_datagram(empty_dgram, (size_t)0x80000000ULL,
                                    RUDP_MAX_CHANNELS) == RUDP_ZCV_ERR_OVERFLOW);
  assert(rudp_zcv_validate_datagram(NULL, 4U, RUDP_MAX_CHANNELS) ==
         RUDP_ZCV_ERR_NULL);

  /* NextGen envelope direct unit checks */
  uint8_t env[64];
  memset(env, 0, sizeof(env));
  const uint64_t cid = 0x0102030405060708ULL;
  for (unsigned i = 0U; i < 8U; ++i) {
    env[i] = (uint8_t)((cid >> (i * 8U)) & 0xFFU);
  }
  assert(rudp_zcv_validate_nextgen_envelope(NULL, 36U, true, cid, true,
                                            RUDP_CRYPTO_OVERHEAD_BYTES) ==
         RUDP_ZCV_ERR_NULL);
  assert(rudp_zcv_validate_nextgen_envelope(env, 3U, false, 0ULL, false,
                                            RUDP_CRYPTO_OVERHEAD_BYTES) ==
         RUDP_ZCV_ERR_TRUNCATED);
  assert(rudp_zcv_validate_nextgen_envelope(env, 4U, false, 0ULL, false,
                                            RUDP_CRYPTO_OVERHEAD_BYTES) ==
         RUDP_ZCV_OK);
  assert(rudp_zcv_validate_nextgen_envelope(env, 11U, true, cid, false,
                                            RUDP_CRYPTO_OVERHEAD_BYTES) ==
         RUDP_ZCV_ERR_TRUNCATED);
  assert(rudp_zcv_validate_nextgen_envelope(env, 12U, true, cid ^ 1ULL, false,
                                            RUDP_CRYPTO_OVERHEAD_BYTES) ==
         RUDP_ZCV_ERR_BAD_MAGIC);
  assert(rudp_zcv_validate_nextgen_envelope(env, 12U, true, cid, false,
                                            RUDP_CRYPTO_OVERHEAD_BYTES) ==
         RUDP_ZCV_OK);
  assert(rudp_zcv_validate_nextgen_envelope(env, 35U, true, cid, true,
                                            RUDP_CRYPTO_OVERHEAD_BYTES) ==
         RUDP_ZCV_ERR_TRUNCATED);
  assert(rudp_zcv_validate_nextgen_envelope(env, 36U, true, cid, true,
                                            RUDP_CRYPTO_OVERHEAD_BYTES) ==
         RUDP_ZCV_OK);
  assert(rudp_zcv_validate_nextgen_envelope(env, 36U, true, cid, true,
                                            SIZE_MAX) == RUDP_ZCV_ERR_OVERFLOW);
  assert(rudp_zcv_validate_nextgen_envelope(env, (size_t)0x80000008ULL, true,
                                            cid, false, 0U) ==
         RUDP_ZCV_ERR_OVERFLOW);
  assert(rudp_zcv_validate_nextgen_envelope(env, (size_t)0x80000000ULL, true,
                                            cid, true,
                                            RUDP_CRYPTO_OVERHEAD_BYTES) ==
         RUDP_ZCV_ERR_OVERFLOW);
  assert(rudp_zcv_validate_nextgen_envelope(env, (size_t)0x80000008ULL, true,
                                            cid, true,
                                            RUDP_CRYPTO_OVERHEAD_BYTES) ==
         RUDP_ZCV_ERR_OVERFLOW);
  assert(rudp_zcv_validate_nextgen_envelope(env, (size_t)0x80000000ULL, false,
                                            0ULL, true,
                                            RUDP_CRYPTO_OVERHEAD_BYTES) ==
         RUDP_ZCV_ERR_OVERFLOW);
}

static void test_session_rx_atomic_pass1_and_stateful(void) {
  rudp_session_s sess, snap;
  assert(rudp_session_init(&sess) == RUDP_OK);
  assert(rudp_session_config_channel(
             &sess, 0U,
             RUDP_CHANNEL_FLAG_RELIABLE | RUDP_CHANNEL_FLAG_ORDERED |
                 RUDP_CHANNEL_FLAG_FEC_K2 | RUDP_CHANNEL_FLAG_PR_SCTP) ==
         RUDP_OK);
  assert(rudp_session_config_channel(&sess, 1U, RUDP_CHANNEL_FLAG_UNRELIABLE) ==
         RUDP_OK);

  /* Seed TX state so any unintended ACK processing in Pass 2 would mutate sess */
  assert(rudp_session_send_reliable(
             &sess, 0U, (tfv_packet_u){.type = 1U, .value = 55U}, 100U) ==
         RUDP_OK);
  uint8_t tmp_tx[64];
  assert(rudp_session_build_datagram(&sess, 0U, tmp_tx, sizeof(tmp_tx), 100U,
                                     500U) == 12);

  rudp_stats_s stats = {0};
  rudp_record_s out[8];
  memcpy(&snap, &sess, sizeof(sess));

  /* Valid multi-record round-trip: ACK + RELIABLE + UNRELIABLE */
  uint8_t valid_dgram[4U + 3U * 8U];
  make_raw_header(valid_dgram, 0U, 0U, 3U);
  make_raw_record(valid_dgram + 4U, 0U, RUDP_RECORD_FLAG_ACK, 0U, 0U, 0U, 0U);
  make_raw_record(valid_dgram + 12U, 0U,
                  (uint8_t)(RUDP_RECORD_FLAG_RELIABLE | RUDP_RECORD_FLAG_SREQ),
                  0U, 3U, 1U, 777U);
  make_raw_record(valid_dgram + 20U, 1U,
                  (uint8_t)(RUDP_RECORD_FLAG_UNRELIABLE | RUDP_RECORD_FLAG_SREQ),
                  0U, 4U, 0U, 888U);
  assert(rudp_session_process_datagram_ex(&sess, valid_dgram,
                                          sizeof(valid_dgram), out, 8U, true,
                                          120U, &stats) == 2);
  assert(stats.rx_datagrams == 1U && stats.rx_malformed == 0U);
  assert(out[0].payload.value == 777U && out[1].payload.value == 888U);

  /* Snapshot after valid delivery; every malformed case must keep sess identical */
  memcpy(&snap, &sess, sizeof(sess));

  /* Case 1: NULL in_buf & truncated header */
  uint32_t expected_malformed = 0U;
  assert(rudp_session_process_datagram_ex(&sess, NULL, 4U, out, 8U, true, 125U,
                                          &stats) == RUDP_ERR_INVALID_ARG);
  expected_malformed++;
  assert(stats.rx_malformed == expected_malformed);
  assert(stats.rx_datagrams == 1U);
  assert(memcmp(&sess, &snap, sizeof(sess)) == 0);

  uint8_t short_buf[3] = {0, 0, 0};
  assert(rudp_session_process_datagram_ex(&sess, short_buf, 3U, out, 8U, true,
                                          125U, &stats) == RUDP_ERR_INVALID_ARG);
  expected_malformed++;
  assert(stats.rx_malformed == expected_malformed);
  assert(memcmp(&sess, &snap, sizeof(sess)) == 0);

  /* Case 2: Multi-record atomicity: valid ACK(seq=1) in rec0 + invalid rec1 */
  uint8_t bad_multi[4U + 2U * 8U];
  make_raw_header(bad_multi, 1U, 0U, 2U); /* hdr ack=1 would advance tail! */
  make_raw_record(bad_multi + 4U, 0U, RUDP_RECORD_FLAG_ACK, 1U, 0U, 0U, 0U);

  /* 2a: illegal flag combo (ACK | SREQ) */
  make_raw_record(bad_multi + 12U, 0U,
                  (uint8_t)(RUDP_RECORD_FLAG_ACK | RUDP_RECORD_FLAG_SREQ), 1U,
                  0U, 0U, 0U);
  assert(rudp_session_process_datagram_ex(&sess, bad_multi, sizeof(bad_multi),
                                          out, 8U, true, 125U,
                                          &stats) == RUDP_ERR_INVALID_ARG);
  expected_malformed++;
  assert(stats.rx_malformed == expected_malformed && stats.rx_datagrams == 1U);
  assert(memcmp(&sess, &snap, sizeof(sess)) == 0);

  /* 2b: odd FEC seq */
  make_raw_record(bad_multi + 12U, 0U, RUDP_RECORD_FLAG_FEC_PARITY, 3U, 0U, 0U,
                  0U);
  assert(rudp_session_process_datagram_ex(&sess, bad_multi, sizeof(bad_multi),
                                          out, 8U, true, 125U,
                                          &stats) == RUDP_ERR_INVALID_ARG);
  expected_malformed++;
  assert(stats.rx_malformed == expected_malformed);
  assert(memcmp(&sess, &snap, sizeof(sess)) == 0);

  /* 2c: invalid channel_id */
  make_raw_record(bad_multi + 12U, RUDP_MAX_CHANNELS, RUDP_RECORD_FLAG_RELIABLE,
                  1U, 1U, 0U, 0U);
  assert(rudp_session_process_datagram_ex(&sess, bad_multi, sizeof(bad_multi),
                                          out, 8U, true, 125U,
                                          &stats) == RUDP_ERR_INVALID_ARG);
  expected_malformed++;
  assert(stats.rx_malformed == expected_malformed);
  assert(memcmp(&sess, &snap, sizeof(sess)) == 0);

  /* 2d: stateful check — RELIABLE/FEC/FWD_SEQ targeting unreliable channel 1 */
  static const uint8_t rel_kinds[3] = {RUDP_RECORD_FLAG_RELIABLE,
                                       RUDP_RECORD_FLAG_FEC_PARITY,
                                       RUDP_RECORD_FLAG_FWD_SEQ};
  for (size_t k = 0U; k < 3U; ++k) {
    make_raw_record(bad_multi + 12U, 1U, rel_kinds[k], 2U, 1U, 0U, 0U);
    assert(rudp_session_process_datagram_ex(&sess, bad_multi, sizeof(bad_multi),
                                            out, 8U, true, 125U,
                                            &stats) == RUDP_ERR_INVALID_ARG);
    expected_malformed++;
    assert(stats.rx_malformed == expected_malformed);
    assert(memcmp(&sess, &snap, sizeof(sess)) == 0);
  }

  /* 2e: needs_delivery with NULL out_delivered or max_delivered == 0 */
  make_raw_record(bad_multi + 12U, 0U, RUDP_RECORD_FLAG_RELIABLE, 1U, 1U, 0U,
                  99U);
  assert(rudp_session_process_datagram_ex(&sess, bad_multi, sizeof(bad_multi),
                                          NULL, 0U, true, 125U,
                                          &stats) == RUDP_ERR_INVALID_ARG);
  expected_malformed++;
  assert(stats.rx_malformed == expected_malformed);
  assert(memcmp(&sess, &snap, sizeof(sess)) == 0);

  assert(rudp_session_process_datagram_ex(&sess, bad_multi, sizeof(bad_multi),
                                          out, 0U, true, 125U,
                                          &stats) == RUDP_ERR_INVALID_ARG);
  expected_malformed++;
  assert(stats.rx_malformed == expected_malformed);
  assert(memcmp(&sess, &snap, sizeof(sess)) == 0);
}

static void test_nextgen_envelope_and_post_aead_validation(void) {
  static const uint8_t key[RUDP_CRYPTO_KEY_BYTES] = {
      0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xAA, 0xBB,
      0xCC, 0xDD, 0xEE, 0xFF, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
      0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10, 0x20};
  const uint64_t cid = 0xCAFEBABE11223344ULL;

  rudp_session_s cli_s, srv_s;
  assert(rudp_session_init(&cli_s) == RUDP_OK);
  assert(rudp_session_init(&srv_s) == RUDP_OK);

  rudp_crypto_ctx_s cli_c, srv_c;
  assert(rudp_crypto_init(&cli_c, key, cid, 1U) == RUDP_OK);
  assert(rudp_crypto_init(&srv_c, key, cid, 0U) == RUDP_OK);

  counting_crypto_ctx_s cli_cc = {.inner = &cli_c, .open_calls = 0U};
  counting_crypto_ctx_s srv_cc = {.inner = &srv_c, .open_calls = 0U};

  rudp_nextgen_crypto_s cli_ops = {counting_seal, counting_open, &cli_cc};
  rudp_nextgen_crypto_s srv_ops = {counting_seal, counting_open, &srv_cc};

  rudp_nextgen_transport_s cli_tr, srv_tr;
  assert(rudp_nextgen_transport_init(&cli_tr, &cli_s, &cli_ops, cid) == RUDP_OK);
  assert(rudp_nextgen_transport_init(&srv_tr, &srv_s, &srv_ops, cid) == RUDP_OK);

  assert(rudp_session_send_reliable(
             &cli_s, 0U, (tfv_packet_u){.type = 9U, .value = 31415U}, 10U) ==
         RUDP_OK);
  uint8_t wire[256];
  int wlen = rudp_nextgen_transport_send_datagram(
      &cli_tr, 0U, wire, sizeof(wire), 10000ULL, 100U, NULL, NULL);
  assert(wlen == (int)(8U + RUDP_CRYPTO_OVERHEAD_BYTES + 12U));

  rudp_nextgen_transport_s tr_snap = srv_tr;
  rudp_session_s s_snap = srv_s;
  rudp_stats_s stats = {0};
  rudp_record_s recs[8];

  /* 1. Every truncated pre-AEAD length (0 .. 8+24+4-1 = 35) must reject BEFORE open() */
  for (size_t trunc_len = 0U;
       trunc_len < RUDP_NEXTGEN_CID_WIRE_BYTES + RUDP_CRYPTO_OVERHEAD_BYTES +
                       RUDP_WIRE_DATAGRAM_HEADER_SIZE;
       ++trunc_len) {
    assert(rudp_nextgen_transport_recv_datagram(
               &srv_tr, wire, trunc_len, recs, 8U, 20000ULL, &stats, 0U) ==
           RUDP_ERR_INVALID_ARG);
    assert(srv_cc.open_calls == 0U);
    assert(memcmp(&srv_tr, &tr_snap, sizeof(srv_tr)) == 0);
    assert(memcmp(&srv_s, &s_snap, sizeof(srv_s)) == 0);
  }
  assert(stats.rx_malformed ==
         (uint32_t)(RUDP_NEXTGEN_CID_WIRE_BYTES + RUDP_CRYPTO_OVERHEAD_BYTES +
                    RUDP_WIRE_DATAGRAM_HEADER_SIZE));

  /* 2. Tampered CID must return RUDP_ERR_AUTH BEFORE open() */
  wire[3] ^= 0x80U;
  assert(rudp_nextgen_transport_recv_datagram(&srv_tr, wire, (size_t)wlen, recs,
                                             8U, 20000ULL, &stats, 0U) ==
         RUDP_ERR_AUTH);
  assert(srv_cc.open_calls == 0U);
  assert(memcmp(&srv_tr, &tr_snap, sizeof(srv_tr)) == 0);
  assert(memcmp(&srv_s, &s_snap, sizeof(srv_s)) == 0);
  wire[3] ^= 0x80U;

  /* 3. Valid encrypted + CID round-trip succeeds */
  assert(rudp_nextgen_transport_recv_datagram(&srv_tr, wire, (size_t)wlen, recs,
                                             8U, 20000ULL, &stats, 0U) == 1);
  assert(srv_cc.open_calls == 1U);
  assert(recs[0].payload.value == 31415U);
  assert(stats.rx_datagrams == 1U);

  /* 4. Authentic AEAD packet carrying malformed inner datagram -> rejected by Pass-1 */
  uint8_t bad_inner[12];
  make_raw_header(bad_inner, 0U, 0U, 1U);
  make_raw_record(bad_inner + 4U, 0U, RUDP_RECORD_FLAG_FEC_PARITY, 7U, 0U, 0U,
                  0U); /* odd FEC seq */
  uint8_t sealed_bad[128];
  for (unsigned i = 0U; i < 8U; ++i) {
    sealed_bad[i] = (uint8_t)((cid >> (i * 8U)) & 0xFFU);
  }
  int slen = rudp_crypto_seal(&cli_c, sealed_bad, 8U, bad_inner,
                              sizeof(bad_inner), sealed_bad + 8U,
                              sizeof(sealed_bad) - 8U);
  assert(slen == (int)(sizeof(bad_inner) + RUDP_CRYPTO_OVERHEAD_BYTES));
  tr_snap = srv_tr;
  s_snap = srv_s;
  uint32_t mal_before = stats.rx_malformed;
  assert(rudp_nextgen_transport_recv_datagram(
             &srv_tr, sealed_bad, (size_t)(8 + slen), recs, 8U, 30000ULL,
             &stats, 0U) == RUDP_ERR_INVALID_ARG);
  assert(srv_cc.open_calls == 2U);
  assert(stats.rx_malformed == mal_before + 1U);
  assert(stats.rx_datagrams == 1U);
  assert(memcmp(&srv_tr, &tr_snap, sizeof(srv_tr)) == 0);
  assert(memcmp(&srv_s, &s_snap, sizeof(srv_s)) == 0);

  /* 5. Plaintext NextGen (no CID, no crypto) round-trip + malformed rejection */
  rudp_session_s p_cli_s, p_srv_s;
  assert(rudp_session_init(&p_cli_s) == RUDP_OK);
  assert(rudp_session_init(&p_srv_s) == RUDP_OK);
  rudp_nextgen_transport_s p_cli, p_srv;
  assert(rudp_nextgen_transport_init(&p_cli, &p_cli_s, NULL, 0ULL) == RUDP_OK);
  assert(rudp_nextgen_transport_init(&p_srv, &p_srv_s, NULL, 0ULL) == RUDP_OK);
  assert(rudp_session_send_reliable(
             &p_cli_s, 0U, (tfv_packet_u){.type = 2U, .value = 999U}, 10U) ==
         RUDP_OK);
  int plen = rudp_nextgen_transport_send_datagram(&p_cli, 0U, wire, sizeof(wire),
                                                  10000ULL, 100U, NULL, NULL);
  assert(plen == 12);
  assert(rudp_nextgen_transport_recv_datagram(&p_srv, wire, (size_t)plen, recs,
                                             8U, 20000ULL, &stats, 0U) == 1);
  assert(recs[0].payload.value == 999U);

  rudp_crypto_wipe(&cli_c);
  rudp_crypto_wipe(&srv_c);
}

static void test_adversarial_fuzz_12000(void) {
  uint32_t rng = 0x5A435637U;
  rudp_session_s sess, sess_snap;
  assert(rudp_session_init(&sess) == RUDP_OK);
  assert(rudp_session_config_channel(
             &sess, 0U,
             RUDP_CHANNEL_FLAG_RELIABLE | RUDP_CHANNEL_FLAG_ORDERED |
                 RUDP_CHANNEL_FLAG_FEC_K2 | RUDP_CHANNEL_FLAG_PR_SCTP) ==
         RUDP_OK);
  assert(rudp_session_config_channel(&sess, 1U, RUDP_CHANNEL_FLAG_UNRELIABLE) ==
         RUDP_OK);
  assert(rudp_session_config_recovery(&sess, 0U, 100U, 10U, 1000U) == RUDP_OK);
  assert(rudp_session_send_reliable(
             &sess, 0U, (tfv_packet_u){.type = 1U, .value = 11U}, 10U) ==
         RUDP_OK);
  uint8_t seed_tx[32];
  assert(rudp_session_build_datagram(&sess, 0U, seed_tx, sizeof(seed_tx), 10U,
                                     100U) == 12);

  static const uint8_t key[RUDP_CRYPTO_KEY_BYTES] = {
      0xA1, 0xB2, 0xC3, 0xD4, 0xE5, 0xF6, 0x07, 0x18, 0x29, 0x3A, 0x4B,
      0x5C, 0x6D, 0x7E, 0x8F, 0x90, 0x01, 0x12, 0x23, 0x34, 0x45, 0x56,
      0x67, 0x78, 0x89, 0x9A, 0xAB, 0xBC, 0xCD, 0xDE, 0xEF, 0xF0};
  const uint64_t cid = 0xDEADBEEFCAFE0001ULL;
  rudp_crypto_ctx_s cli_c, srv_c;
  assert(rudp_crypto_init(&cli_c, key, cid, 1U) == RUDP_OK);
  assert(rudp_crypto_init(&srv_c, key, cid, 0U) == RUDP_OK);
  counting_crypto_ctx_s srv_cc = {.inner = &srv_c, .open_calls = 0U};
  rudp_nextgen_crypto_s srv_ops = {counting_seal, counting_open, &srv_cc};

  rudp_session_s ng_sess, ng_sess_snap;
  assert(rudp_session_init(&ng_sess) == RUDP_OK);
  rudp_nextgen_transport_s ng_tr, ng_tr_snap;
  assert(rudp_nextgen_transport_init(&ng_tr, &ng_sess, &srv_ops, cid) ==
         RUDP_OK);
  rudp_session_s pt_sess, pt_sess_snap;
  assert(rudp_session_init(&pt_sess) == RUDP_OK);
  rudp_nextgen_transport_s pt_tr, pt_tr_snap;
  assert(rudp_nextgen_transport_init(&pt_tr, &pt_sess, NULL, cid) == RUDP_OK);

  rudp_record_s recs[255];
  rudp_datagram_header_s hdr;
  uint8_t buf[256];

  /* 1. 4,000 arbitrary byte / length fuzz inputs */
  for (int iter = 0; iter < 4000; ++iter) {
    size_t len = (size_t)(prng_next(&rng) % 140U);
    for (size_t j = 0U; j < len; ++j) {
      buf[j] = (uint8_t)(prng_next(&rng) & 0xFFU);
    }
    RudpZcvStatus vst =
        rudp_zcv_validate_datagram(buf, len, RUDP_MAX_CHANNELS);
    int uret = rudp_unpack_datagram(buf, len, &hdr, recs, 255U);
    assert((vst == RUDP_ZCV_OK) == (uret == RUDP_OK));

    sess_snap = sess;
    rudp_stats_s stats = {0};
    int sret = rudp_session_process_datagram_ex(&sess, buf, len, recs, 255U,
                                                true, 50U, &stats);
    if (vst != RUDP_ZCV_OK) {
      assert(sret == RUDP_ERR_INVALID_ARG);
      assert(stats.rx_malformed == 1U && stats.rx_datagrams == 0U);
      assert(memcmp(&sess, &sess_snap, sizeof(sess)) == 0);
    } else if (sret < 0) {
      assert(sret == RUDP_ERR_INVALID_ARG);
      assert(stats.rx_malformed == 1U);
      assert(memcmp(&sess, &sess_snap, sizeof(sess)) == 0);
    } else {
      sess = sess_snap; /* Restore baseline for uniform fuzz coverage */
    }
  }

  /* 2. 4,000 mutated valid datagrams: truncation, extension, bit-flips, illegal flags, odd FEC */
  for (int iter = 0; iter < 4000; ++iter) {
    uint8_t count = (uint8_t)(1U + (prng_next(&rng) % 4U));
    size_t base_len = 4U + (size_t)count * 8U;
    make_raw_header(buf, 0U, (uint8_t)(prng_next(&rng) % RUDP_MAX_CHANNELS),
                    count);
    for (uint8_t r = 0U; r < count; ++r) {
      uint8_t fl = (r == 0U) ? RUDP_RECORD_FLAG_RELIABLE
                             : RUDP_RECORD_FLAG_UNRELIABLE;
      make_raw_record(buf + 4U + (size_t)r * 8U, 0U, fl, (uint16_t)r, 1U, 0U,
                      (uint16_t)(100U + r));
    }

    size_t len = base_len;
    switch (iter % 6) {
    case 0: /* Truncate by 1..base_len bytes */
      len = base_len - (size_t)(1U + (prng_next(&rng) % base_len));
      break;
    case 1: /* Extend by 1..7 trailing bytes */
      len = base_len + (size_t)(1U + (prng_next(&rng) % 7U));
      buf[base_len] = 0xAAU;
      break;
    case 2: /* Illegal flag combo on random record */
      buf[4U + (size_t)(prng_next(&rng) % count) * 8U + 1U] = (uint8_t)(
          RUDP_RECORD_FLAG_RELIABLE | RUDP_RECORD_FLAG_ACK_VEC);
      break;
    case 3: /* Odd FEC parity sequence */
      {
        size_t off = 4U + (size_t)(prng_next(&rng) % count) * 8U;
        buf[off + 1U] = RUDP_RECORD_FLAG_FEC_PARITY;
        buf[off + 2U] = 0U;
        buf[off + 3U] = (uint8_t)((prng_next(&rng) | 1U) & 0xFFU);
      }
      break;
    case 4: /* Invalid channel_id or ack_channel */
      if (iter & 8) {
        buf[2] = (uint8_t)(RUDP_MAX_CHANNELS + (prng_next(&rng) % 250U));
      } else {
        buf[4U + (size_t)(prng_next(&rng) % count) * 8U] =
            (uint8_t)(RUDP_MAX_CHANNELS + (prng_next(&rng) % 250U));
      }
      break;
    default: /* Random single bit-flip anywhere in datagram */
      {
        size_t bidx = (size_t)(prng_next(&rng) % base_len);
        uint8_t bit = (uint8_t)(1U << (prng_next(&rng) & 7U));
        buf[bidx] ^= bit;
      }
      break;
    }

    RudpZcvStatus vst =
        rudp_zcv_validate_datagram(buf, len, RUDP_MAX_CHANNELS);
    int uret = rudp_unpack_datagram(buf, len, &hdr, recs, 255U);
    assert((vst == RUDP_ZCV_OK) == (uret == RUDP_OK));

    sess_snap = sess;
    rudp_stats_s stats = {0};
    int sret = rudp_session_process_datagram_ex(&sess, buf, len, recs, 255U,
                                                true, 60U, &stats);
    if (sret < 0) {
      assert(sret == RUDP_ERR_INVALID_ARG);
      assert(stats.rx_malformed == 1U && stats.rx_datagrams == 0U);
      assert(memcmp(&sess, &sess_snap, sizeof(sess)) == 0);
    } else {
      assert(vst == RUDP_ZCV_OK);
      sess = sess_snap;
    }
  }

  /* 3. 4,000 adversarial NextGen envelopes (encrypted + plaintext) */
  for (int iter = 0; iter < 4000; ++iter) {
    uint8_t inner[20];
    make_raw_header(inner, 0U, 0U, 2U);
    make_raw_record(inner + 4U, 0U, RUDP_RECORD_FLAG_UNRELIABLE,
                    (uint16_t)iter, 1U, 0U, (uint16_t)iter);
    make_raw_record(inner + 12U, 0U, RUDP_RECORD_FLAG_UNRELIABLE,
                    (uint16_t)(iter + 1), 1U, 0U, (uint16_t)iter);

    bool encrypted = (iter % 2) == 0;
    uint8_t wire[128];
    for (unsigned i = 0U; i < 8U; ++i) {
      wire[i] = (uint8_t)((cid >> (i * 8U)) & 0xFFU);
    }

    size_t wire_len = 0U;
    if (encrypted) {
      if ((iter % 4) == 0) {
        /* Seal a malformed inner datagram (bad flags / odd FEC / length) */
        inner[12U + 1U] = RUDP_RECORD_FLAG_FEC_PARITY;
        inner[12U + 3U] = 1U;
      }
      int sl = rudp_crypto_seal(&cli_c, wire, 8U, inner, sizeof(inner),
                                wire + 8U, sizeof(wire) - 8U);
      assert(sl > 0);
      wire_len = 8U + (size_t)sl;
    } else {
      memcpy(wire + 8U, inner, sizeof(inner));
      wire_len = 8U + sizeof(inner);
    }

    switch (iter % 5) {
    case 0: /* Truncate below minimum envelope */
      wire_len = (size_t)(prng_next(&rng) %
                          (encrypted ? (8U + RUDP_CRYPTO_OVERHEAD_BYTES + 4U)
                                     : 12U));
      break;
    case 1: /* Corrupt CID */
      wire[prng_next(&rng) % 8U] ^= (uint8_t)(1U << (prng_next(&rng) & 7U));
      break;
    case 2: /* Bit-flip payload/ciphertext */
      if (wire_len > 8U) {
        wire[8U + (prng_next(&rng) % (wire_len - 8U))] ^= 0x5AU;
      }
      break;
    case 3: /* Truncate plaintext inner length mismatch */
      if (!encrypted && wire_len > 13U) {
        wire_len -= 1U;
      }
      break;
    default:
      break;
    }

    rudp_stats_s stats = {0};
    if (encrypted) {
      ng_tr_snap = ng_tr;
      ng_sess_snap = ng_sess;
      uint32_t prev_opens = srv_cc.open_calls;
      int r = rudp_nextgen_transport_recv_datagram(
          &ng_tr, wire, wire_len, recs, 255U, 10000ULL, &stats, 0U);
      if (wire_len < 8U + RUDP_CRYPTO_OVERHEAD_BYTES + 4U) {
        assert(r == RUDP_ERR_INVALID_ARG);
        assert(srv_cc.open_calls == prev_opens);
      }
      if (r < 0) {
        assert(memcmp(&ng_tr, &ng_tr_snap, sizeof(ng_tr)) == 0);
        assert(memcmp(&ng_sess, &ng_sess_snap, sizeof(ng_sess)) == 0);
      } else {
        ng_tr = ng_tr_snap;
        ng_sess = ng_sess_snap;
      }
    } else {
      pt_tr_snap = pt_tr;
      pt_sess_snap = pt_sess;
      int r = rudp_nextgen_transport_recv_datagram(
          &pt_tr, wire, wire_len, recs, 255U, 10000ULL, &stats, 0U);
      if (r < 0) {
        assert(memcmp(&pt_tr, &pt_tr_snap, sizeof(pt_tr)) == 0);
        assert(memcmp(&pt_sess, &pt_sess_snap, sizeof(pt_sess)) == 0);
      } else {
        pt_tr = pt_tr_snap;
        pt_sess = pt_sess_snap;
      }
    }
  }

  rudp_crypto_wipe(&cli_c);
  rudp_crypto_wipe(&srv_c);
}

int main(void) {
  test_zcv_direct_unit_and_exhaustive_flags();
  test_session_rx_atomic_pass1_and_stateful();
  test_nextgen_envelope_and_post_aead_validation();
  test_adversarial_fuzz_12000();
  printf("ALL ZCV VALIDATOR TESTS PASSED (unit + exhaustive flags + nextgen + 12000 fuzz)\n");
  return 0;
}
