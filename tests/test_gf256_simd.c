#include "rudp_nextgen.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static uint32_t next_prng(uint32_t *state) {
  uint32_t x = *state;
  x ^= x << 13U;
  x ^= x >> 17U;
  x ^= x << 5U;
  *state = x;
  return x;
}

static void fill_pattern(uint8_t *buf, size_t len, uint32_t seed) {
  uint32_t s = seed;
  for (size_t i = 0U; i < len; ++i) {
    buf[i] = (uint8_t)(next_prng(&s) & 0xFFU);
  }
}

static void test_backend_reporting(void) {
  rudp_gf256_set_force_scalar(0);
  const char *hw_name = rudp_gf256_simd_name();
  assert(hw_name != NULL);
  assert(strcmp(hw_name, "AVX2") == 0 || strcmp(hw_name, "SSSE3") == 0 ||
         strcmp(hw_name, "NEON") == 0 || strcmp(hw_name, "SCALAR") == 0);

  rudp_gf256_set_force_scalar(1);
  assert(strcmp(rudp_gf256_simd_name(), "SCALAR") == 0);

  rudp_gf256_set_force_scalar(0);
  assert(strcmp(rudp_gf256_simd_name(), hw_name) == 0);
}

static void test_exhaustive_bit_exactness(void) {
  static const size_t k_lengths[] = {0U,   1U,   2U,   3U,   7U,    15U,
                                     16U,  17U,  31U,  32U,  33U,   63U,
                                     64U,  65U,  1200U, 1472U, 4097U};
  static const size_t k_offsets[] = {1U, 3U, 7U};
  enum { BUF_CAP = 4097U + 32U };

  uint8_t src_base[BUF_CAP];
  uint8_t dst_base[BUF_CAP];
  uint8_t dst_simd[BUF_CAP];
  uint8_t dst_scalar[BUF_CAP];

  fill_pattern(src_base, BUF_CAP, 0x13579BDFU);
  fill_pattern(dst_base, BUF_CAP, 0x2468ACE1U);

  assert(rudp_gf256_xor_scaled(NULL, src_base, 16U, 2U) == RUDP_ERR_INVALID_ARG);
  assert(rudp_gf256_xor_scaled(dst_simd, NULL, 16U, 2U) == RUDP_ERR_INVALID_ARG);

  for (unsigned coeff = 0U; coeff < 256U; ++coeff) {
    for (size_t li = 0U; li < sizeof(k_lengths) / sizeof(k_lengths[0]); ++li) {
      size_t len = k_lengths[li];
      for (size_t di = 0U; di < sizeof(k_offsets) / sizeof(k_offsets[0]); ++di) {
        size_t dst_off = k_offsets[di];
        size_t span = dst_off + len + 8U;
        assert(span <= BUF_CAP);
        for (size_t si = 0U; si < sizeof(k_offsets) / sizeof(k_offsets[0]);
             ++si) {
          size_t src_off = k_offsets[si];
          assert(src_off + len <= BUF_CAP);

          memcpy(dst_simd, dst_base, span);
          memcpy(dst_scalar, dst_base, span);

          rudp_gf256_set_force_scalar(0);
          assert(rudp_gf256_xor_scaled(dst_simd + dst_off, src_base + src_off,
                                       len, (uint8_t)coeff) == RUDP_OK);

          rudp_gf256_set_force_scalar(1);
          assert(rudp_gf256_xor_scaled(dst_scalar + dst_off, src_base + src_off,
                                       len, (uint8_t)coeff) == RUDP_OK);

          assert(memcmp(dst_simd, dst_scalar, span) == 0);
        }
      }
    }
  }

  rudp_gf256_set_force_scalar(0);
}

static double bench_1400b(int force_scalar, size_t iters) {
  enum { PKT_LEN = 1400U };
  uint8_t src[PKT_LEN];
  uint8_t dst[PKT_LEN];
  fill_pattern(src, PKT_LEN, 0xCAFEBABEU);
  fill_pattern(dst, PKT_LEN, 0xDEADBEEFU);

  rudp_gf256_set_force_scalar(force_scalar);

  /* Warmup */
  for (size_t w = 0U; w < 1024U; ++w) {
    assert(rudp_gf256_xor_scaled(dst, src, PKT_LEN, 0x5AU) == RUDP_OK);
  }

  struct timespec t0;
  struct timespec t1;
  assert(timespec_get(&t0, TIME_UTC) == TIME_UTC);
  for (size_t it = 0U; it < iters; ++it) {
    uint8_t coeff = (uint8_t)(2U + (it & 0x7FU));
    assert(rudp_gf256_xor_scaled(dst, src, PKT_LEN, coeff) == RUDP_OK);
  }
  assert(timespec_get(&t1, TIME_UTC) == TIME_UTC);

  volatile uint8_t sink = dst[0] ^ dst[PKT_LEN - 1U];
  (void)sink;

  double elapsed_s = (double)(t1.tv_sec - t0.tv_sec) +
                     (double)(t1.tv_nsec - t0.tv_nsec) * 1e-9;
  if (elapsed_s <= 0.0) {
    elapsed_s = 1e-9;
  }
  return ((double)iters * (double)PKT_LEN) / (elapsed_s * 1e9);
}

int main(void) {
  test_backend_reporting();
  test_exhaustive_bit_exactness();

  rudp_gf256_set_force_scalar(0);
  const char *backend = rudp_gf256_simd_name();
  const size_t iters = 500000U;
  double scalar_gbps = bench_1400b(1, iters);
  double simd_gbps = bench_1400b(0, iters);
  rudp_gf256_set_force_scalar(0);

  printf("test_gf256_simd: backend=%s Scalar=%.2f GB/s %s=%.2f GB/s "
         "(speedup=%.2fx)\n",
         backend, scalar_gbps, backend, simd_gbps,
         scalar_gbps > 0.0 ? (simd_gbps / scalar_gbps) : 0.0);
  return 0;
}
