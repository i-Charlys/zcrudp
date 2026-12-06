#ifndef ZCRUDP_FEC_GE_H
#define ZCRUDP_FEC_GE_H

/**
 * @file zcrudp_fec_ge.h
 * @brief Problem #2: Online 2-State Gilbert-Elliott RLE Inference, Cauchy GF(2^8)
 *        FEC Parity Allocation & Closed-Loop Pacer Coupling.
 *
 * Strictly C11, self-contained, zero dynamic allocation (malloc/free never called),
 * zero floating-point arithmetic, zero __int128, strict-aliasing safe.
 *
 * Return convention: 0 = OK, -1 = INVALID_ARG, -4 = OUT_OF_WINDOW / DEADLINE.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ZCRUDP_ACKVEC_RECV 0U
#define ZCRUDP_ACKVEC_RECV_CE 1U
#define ZCRUDP_ACKVEC_LOST 2U
#define ZCRUDP_ACKVEC_LOST_DROPPED 3U
#define ZCRUDP_ACKVEC_MAX_RUNS 32U
#define ZCRUDP_ACKVEC_MAX_RUN_LEN 63U
#define ZCRUDP_SLIDING_FEC_MAX_W 8U
#define ZCRUDP_FEC_MAX_BLOCK 255U
#define ZCRUDP_GF256_POLY 0x1DU
#define ZCRUDP_GE_SCALE 256U

typedef struct {
  uint16_t acked_count;
  uint16_t ecn_ce_count;
  uint16_t lost_count;
  uint16_t dropped_count;
} zcrudp_ackvec_counts_s;

_Static_assert(sizeof(zcrudp_ackvec_counts_s) == 8,
               "zcrudp_ackvec_counts_s ABI size must be 8 bytes");

typedef struct {
  uint64_t c_gg;
  uint64_t c_gb;
  uint64_t c_bg;
  uint64_t c_bb;
  uint64_t total_ce;
  uint64_t total_pkts;
  uint32_t p_loss_ppm;
  uint32_t burst_len_q16;
  uint32_t p_gb_q16;
  uint32_t r_bg_q16;
  uint8_t last_state;
  uint8_t initialized;
  uint8_t decay_shift;
  uint8_t _pad[5];
} zcrudp_ge_estimator_s;

_Static_assert(sizeof(zcrudp_ge_estimator_s) == 72,
               "zcrudp_ge_estimator_s ABI size must be 72 bytes");

typedef struct {
  uint32_t frame_id;
  uint32_t media_budget_bps;
  uint32_t wire_budget_bps;
  uint32_t fail_prob_q30;
  uint16_t k_src;
  uint16_t r_parity;
} zcrudp_fec_alloc_plan_s;

_Static_assert(sizeof(zcrudp_fec_alloc_plan_s) == 20,
               "zcrudp_fec_alloc_plan_s ABI size must be 20 bytes");

/* =========================================================================
 * GF(2^8) Arithmetic (x^8 + x^4 + x^3 + x^2 + 1, 0x11D / 0x1D) & Cauchy
 * ========================================================================= */

static inline uint8_t zcrudp_gf256_mul(uint8_t a, uint8_t b) {
  uint8_t p = 0U;
  for (unsigned i = 0U; i < 8U; ++i) {
    p ^= (b & 1U) ? a : 0U;
    uint8_t hi = (uint8_t)(a & 0x80U);
    a = (uint8_t)((uint8_t)(a << 1U) ^ (hi ? ZCRUDP_GF256_POLY : 0U));
    b = (uint8_t)(b >> 1U);
  }
  return p;
}

static inline uint8_t zcrudp_gf256_inv(uint8_t a) {
  uint8_t acc = 1U;
  uint8_t p = a;
  for (unsigned bit = 1U; bit < 8U; ++bit) {
    p = zcrudp_gf256_mul(p, p);
    acc = zcrudp_gf256_mul(acc, p);
  }
  return (a <= 1U) ? a : acc;
}

/**
 * Cauchy GF(2^8) coefficient (x ^ y)^{-1} using zcrudp's 7-bit coordinate split:
 *   x = repair_seq & 0x7F in [0, 127],  y = 0x80 | (src_seq & 0x7F) in [128, 255].
 * Disjointness guarantees x != y; 7-bit Cauchy MDS holds for k_src <= 128 distinct
 * source coordinates (src_seq mod 128) and r <= 128 distinct repair coordinates
 * (repair_seq mod 128), with k_src + r <= 255 (ZCRUDP_FEC_MAX_BLOCK).
 */
static inline uint8_t zcrudp_cauchy_coeff(uint16_t repair_seq, uint16_t src_seq) {
  uint8_t x = (uint8_t)(repair_seq & 0x7FU);
  uint8_t y = (uint8_t)(0x80U | (src_seq & 0x7FU));
  return zcrudp_gf256_inv((uint8_t)(x ^ y));
}

/* =========================================================================
 * Online 2-State Gilbert-Elliott Inference from RLE Ack Vectors
 * ========================================================================= */

static inline void zcrudp_ge_recompute_params_(zcrudp_ge_estimator_s *ge) {
  uint64_t g_out = ge->c_gg + ge->c_gb;
  uint64_t b_out = ge->c_bg + ge->c_bb;
  uint64_t total_trans = g_out + b_out;

  if (total_trans == 0ULL) {
    ge->p_loss_ppm = 0U;
  } else {
    uint64_t bad_trans = ge->c_gb + ge->c_bb;
    ge->p_loss_ppm = (uint32_t)((bad_trans * 1000000ULL) / total_trans);
  }

  if (g_out == 0ULL) {
    ge->p_gb_q16 = 0U;
  } else if (ge->c_gb == 0ULL) {
    ge->p_gb_q16 = 0U;
  } else {
    uint64_t pgb = ((ge->c_gb << 16) + g_out - 1ULL) / g_out;
    ge->p_gb_q16 = (pgb > 65536ULL) ? 65536U : (uint32_t)pgb;
  }

  if (b_out == 0ULL) {
    ge->r_bg_q16 = 65536U;
    ge->burst_len_q16 = 65536U;
  } else {
    ge->r_bg_q16 = (uint32_t)((ge->c_bg << 16) / b_out);
    uint64_t bg_denom = (ge->c_bg > 0ULL) ? ge->c_bg : 1ULL;
    uint64_t bl_q16 = (b_out << 16) / bg_denom;
    ge->burst_len_q16 =
        (bl_q16 > (uint64_t)UINT32_MAX) ? UINT32_MAX : (uint32_t)bl_q16;
  }
}

static inline int zcrudp_ge_init(zcrudp_ge_estimator_s *ge, uint8_t decay_shift) {
  if (!ge || decay_shift > 31U) {
    return -1;
  }
  memset(ge, 0, sizeof(*ge));
  ge->decay_shift = decay_shift;
  ge->r_bg_q16 = 65536U;
  ge->burst_len_q16 = 65536U;
  return 0;
}

static inline int zcrudp_ge_ingest_ackvec_runs(zcrudp_ge_estimator_s *ge,
                                               const uint8_t *runs,
                                               size_t run_count,
                                               zcrudp_ackvec_counts_s *out_counts) {
  if (!ge || (run_count > 0U && !runs)) {
    return -1;
  }
  if (run_count == 0U) {
    if (out_counts) {
      memset(out_counts, 0, sizeof(*out_counts));
    }
    return 0;
  }

  /* Pass 1: validate all run lengths before mutating estimator state. */
  uint32_t acked_sum = 0U;
  uint32_t ce_sum = 0U;
  uint32_t lost_sum = 0U;
  uint32_t dropped_sum = 0U;
  for (size_t i = 0U; i < run_count; ++i) {
    uint8_t entry = runs[i];
    uint8_t st = (uint8_t)((entry >> 6) & 0x03U);
    uint8_t len = (uint8_t)(entry & 0x3FU);
    if (len == 0U) {
      return -1;
    }
    if (st == ZCRUDP_ACKVEC_RECV) {
      acked_sum += len;
    } else if (st == ZCRUDP_ACKVEC_RECV_CE) {
      acked_sum += len;
      ce_sum += len;
    } else if (st == ZCRUDP_ACKVEC_LOST) {
      lost_sum += len;
    } else {
      dropped_sum += len;
    }
  }

  /* Block-boundary EWMA decay applied at most once per ingested block. */
  if (ge->initialized && ge->decay_shift > 0U) {
    ge->c_gg >>= ge->decay_shift;
    ge->c_gb >>= ge->decay_shift;
    ge->c_bg >>= ge->decay_shift;
    ge->c_bb >>= ge->decay_shift;
  }

  /* Pass 2: O(1)-per-run transition counting (undecayed within the block). */
  for (size_t i = 0U; i < run_count; ++i) {
    uint8_t entry = runs[i];
    uint8_t st = (uint8_t)((entry >> 6) & 0x03U);
    uint8_t len = (uint8_t)(entry & 0x3FU);
    uint8_t cur_bad = (st >= ZCRUDP_ACKVEC_LOST) ? 1U : 0U;

    if (ge->initialized) {
      if (ge->last_state == 0U) {
        if (cur_bad == 0U) {
          ge->c_gg += ZCRUDP_GE_SCALE;
        } else {
          ge->c_gb += ZCRUDP_GE_SCALE;
        }
      } else {
        if (cur_bad == 0U) {
          ge->c_bg += ZCRUDP_GE_SCALE;
        } else {
          ge->c_bb += ZCRUDP_GE_SCALE;
        }
      }
    } else {
      ge->initialized = 1U;
    }

    if (len > 1U) {
      uint64_t self_inc = (uint64_t)(len - 1U) * (uint64_t)ZCRUDP_GE_SCALE;
      if (cur_bad == 0U) {
        ge->c_gg += self_inc;
      } else {
        ge->c_bb += self_inc;
      }
    }

    ge->last_state = cur_bad;
    ge->total_pkts += len;
    if (st == ZCRUDP_ACKVEC_RECV_CE) {
      ge->total_ce += len;
    }
  }

  /* Prevent uint64_t growth when decay_shift == 0 over very long sessions. */
  if ((ge->c_gg + ge->c_gb + ge->c_bg + ge->c_bb) > (1ULL << 24)) {
    ge->c_gg >>= 1U;
    ge->c_gb >>= 1U;
    ge->c_bg >>= 1U;
    ge->c_bb >>= 1U;
  }

  zcrudp_ge_recompute_params_(ge);

  if (out_counts) {
    out_counts->acked_count =
        (acked_sum > UINT16_MAX) ? UINT16_MAX : (uint16_t)acked_sum;
    out_counts->ecn_ce_count =
        (ce_sum > UINT16_MAX) ? UINT16_MAX : (uint16_t)ce_sum;
    out_counts->lost_count =
        (lost_sum > UINT16_MAX) ? UINT16_MAX : (uint16_t)lost_sum;
    out_counts->dropped_count =
        (dropped_sum > UINT16_MAX) ? UINT16_MAX : (uint16_t)dropped_sum;
  }
  return 0;
}

static inline int zcrudp_ge_decode_ackvec_record_bytes(
    zcrudp_ge_estimator_s *ge, const uint8_t rec_wire[8],
    zcrudp_ackvec_counts_s *out_counts) {
  if (!ge || !rec_wire) {
    return -1;
  }
  _Alignas(8) uint8_t wire[8];
  memcpy(wire, rec_wire, 8U);
  if ((wire[1] & 0x82U) != 0x82U) {
    return -1;
  }

  uint8_t runs[4];
  memcpy(runs, &wire[4], 4U);
  size_t run_count = 0U;
  while (run_count < 4U && (runs[run_count] & 0x3FU) != 0U) {
    run_count++;
  }
  return zcrudp_ge_ingest_ackvec_runs(ge, runs, run_count, out_counts);
}

/* =========================================================================
 * Cauchy GF(2^8) Frame Parity Allocation & Closed-Loop Rate Coupling
 * ========================================================================= */

/**
 * Allocates frame parity r_parity in [0, min(max_r, N_budget - k_src, 255 - k_src)]
 * via a stack-allocated Q30 2-state GE DP (k_src + r_parity <= ZCRUDP_FEC_MAX_BLOCK = 255).
 * Note: For 7-bit zcrudp_cauchy_coeff() MDS nonsingularity, callers using Cauchy coding
 * must keep distinct source coordinates k_src <= 128 and repair coordinates r <= 128
 * (disjoint [0, 127] vs [128, 255], k_src + r <= 255).
 */
static inline int zcrudp_fec_allocate_frame(
    const zcrudp_ge_estimator_s *ge, uint32_t frame_id, uint16_t k_src,
    uint16_t pkt_wire_bytes, uint64_t rem_deadline_us, uint32_t pacer_rate_bps,
    uint32_t target_fail_q30, uint16_t max_r,
    zcrudp_fec_alloc_plan_s *out_plan) {
  if (!ge || !out_plan || k_src == 0U || k_src > ZCRUDP_FEC_MAX_BLOCK ||
      pkt_wire_bytes == 0U || pacer_rate_bps == 0U) {
    return -1;
  }

  uint64_t denom = 1000000ULL * (uint64_t)pkt_wire_bytes;
  uint64_t n_budget;
  if (rem_deadline_us > 0ULL &&
      (uint64_t)pacer_rate_bps > UINT64_MAX / rem_deadline_us) {
    n_budget = ZCRUDP_FEC_MAX_BLOCK;
  } else {
    n_budget = ((uint64_t)pacer_rate_bps * rem_deadline_us) / denom;
  }

  if (n_budget < (uint64_t)k_src) {
    memset(out_plan, 0, sizeof(*out_plan));
    out_plan->frame_id = frame_id;
    out_plan->k_src = k_src;
    out_plan->fail_prob_q30 = (uint32_t)(1U << 30);
    return -4;
  }

  uint64_t rem_budget = n_budget - (uint64_t)k_src;
  uint64_t rem_block = (uint64_t)(ZCRUDP_FEC_MAX_BLOCK - k_src);
  uint64_t cap_r = (uint64_t)max_r;
  if (rem_budget < cap_r) {
    cap_r = rem_budget;
  }
  if (rem_block < cap_r) {
    cap_r = rem_block;
  }
  uint16_t r_max_feas = (uint16_t)cap_r;
  uint16_t n_max = (uint16_t)(k_src + r_max_feas);

  uint64_t p_gb = (ge->p_gb_q16 <= 65536U) ? (uint64_t)ge->p_gb_q16 : 65536ULL;
  uint64_t p_gg = 65536ULL - p_gb;
  uint64_t r_bg = (ge->r_bg_q16 <= 65536U) ? (uint64_t)ge->r_bg_q16 : 65536ULL;
  uint64_t p_bb = 65536ULL - r_bg;

  uint64_t pi_b_q30;
  uint64_t pi_g_q30;
  if (p_gb + r_bg == 0ULL) {
    pi_b_q30 = (1ULL << 30);
    pi_g_q30 = 0ULL;
  } else {
    pi_b_q30 = (p_gb << 30) / (p_gb + r_bg);
    pi_g_q30 = (1ULL << 30) - pi_b_q30;
  }

  uint64_t dp_g[ZCRUDP_FEC_MAX_BLOCK + 1U];
  uint64_t dp_b[ZCRUDP_FEC_MAX_BLOCK + 1U];
  memset(dp_g, 0, sizeof(dp_g));
  memset(dp_b, 0, sizeof(dp_b));
  dp_g[0] = pi_g_q30;
  dp_b[1] = pi_b_q30;

  uint16_t best_r = r_max_feas;
  uint32_t best_fail_q30 = (uint32_t)(1U << 30);

  for (uint16_t n = 1U; n <= n_max; ++n) {
    if (n >= k_src) {
      uint16_t r_cur = (uint16_t)(n - k_src);
      uint64_t fail_sum = 0ULL;
      for (uint16_t l = (uint16_t)(r_cur + 1U); l <= n; ++l) {
        fail_sum += dp_g[l] + dp_b[l];
      }
      uint32_t fail_q30 = (fail_sum > (1ULL << 30)) ? (uint32_t)(1U << 30)
                                                    : (uint32_t)fail_sum;
      if (fail_q30 <= target_fail_q30) {
        best_r = r_cur;
        best_fail_q30 = fail_q30;
        break;
      }
      if (r_cur == r_max_feas) {
        best_r = r_cur;
        best_fail_q30 = fail_q30;
      }
    }

    if (n < n_max) {
      for (uint16_t idx = 0U; idx <= n; ++idx) {
        uint16_t l = (uint16_t)(n - idx);
        uint64_t g_val = dp_g[l];
        uint64_t b_val = dp_b[l];
        dp_b[l + 1U] = (g_val * p_gb + b_val * p_bb + 32768ULL) >> 16;
        dp_g[l] = (g_val * p_gg + b_val * r_bg + 32768ULL) >> 16;
      }
      dp_b[0] = 0ULL;
    }
  }

  uint16_t n_tot = (uint16_t)(k_src + best_r);
  uint32_t media_bps =
      (uint32_t)(((uint64_t)k_src * (uint64_t)pacer_rate_bps) / (uint64_t)n_tot);
  uint32_t wire_bps =
      (uint32_t)(((uint64_t)media_bps * (uint64_t)n_tot + (uint64_t)(k_src - 1U)) /
                 (uint64_t)k_src);

  out_plan->frame_id = frame_id;
  out_plan->media_budget_bps = media_bps;
  out_plan->wire_budget_bps = wire_bps;
  out_plan->fail_prob_q30 = best_fail_q30;
  out_plan->k_src = k_src;
  out_plan->r_parity = best_r;
  return 0;
}

/**
 * Closed-loop FEC + bitrate allocator: when k_src at full size cannot hit
 * target_fail_q30 within the deadline/pacer wire budget n_budget, searches
 * downward for the largest source block k_eff in [1, min(k_src, n_budget)]
 * that satisfies BOTH n_budget and fail_prob_q30 <= target_fail_q30, adjusting
 * plan->media_budget_bps accordingly.
 */
static inline int zcrudp_fec_allocate_frame_closed_loop(
    const zcrudp_ge_estimator_s *ge, uint32_t frame_id, uint16_t k_src,
    uint16_t pkt_wire_bytes, uint64_t rem_deadline_us, uint32_t pacer_rate_bps,
    uint32_t target_fail_q30, uint16_t max_r,
    zcrudp_fec_alloc_plan_s *out_plan) {
  if (!ge || !out_plan || k_src == 0U || k_src > ZCRUDP_FEC_MAX_BLOCK ||
      pkt_wire_bytes == 0U || pacer_rate_bps == 0U) {
    return -1;
  }

  int rc = zcrudp_fec_allocate_frame(ge, frame_id, k_src, pkt_wire_bytes,
                                     rem_deadline_us, pacer_rate_bps,
                                     target_fail_q30, max_r, out_plan);
  if (rc == 0 && out_plan->fail_prob_q30 <= target_fail_q30) {
    return 0;
  }

  uint64_t denom = 1000000ULL * (uint64_t)pkt_wire_bytes;
  uint64_t n_budget;
  if (rem_deadline_us > 0ULL &&
      (uint64_t)pacer_rate_bps > UINT64_MAX / rem_deadline_us) {
    n_budget = ZCRUDP_FEC_MAX_BLOCK;
  } else {
    n_budget = ((uint64_t)pacer_rate_bps * rem_deadline_us) / denom;
  }
  if (n_budget == 0ULL) {
    memset(out_plan, 0, sizeof(*out_plan));
    out_plan->frame_id = frame_id;
    out_plan->k_src = k_src;
    out_plan->fail_prob_q30 = (uint32_t)(1U << 30);
    return -4;
  }

  uint16_t k_hi = (n_budget < (uint64_t)k_src) ? (uint16_t)n_budget : (uint16_t)(k_src - 1U);
  if (k_hi == 0U) {
    return rc;
  }

  zcrudp_fec_alloc_plan_s best_fallback = *out_plan;
  int have_fallback = (rc == 0) ? 1 : 0;

  for (uint16_t k_try = k_hi; k_try >= 1U; --k_try) {
    zcrudp_fec_alloc_plan_s cand;
    int crc = zcrudp_fec_allocate_frame(ge, frame_id, k_try, pkt_wire_bytes,
                                        rem_deadline_us, pacer_rate_bps,
                                        target_fail_q30, max_r, &cand);
    if (crc == 0) {
      if (cand.fail_prob_q30 <= target_fail_q30) {
        *out_plan = cand;
        return 0;
      }
      if (!have_fallback || cand.fail_prob_q30 < best_fallback.fail_prob_q30) {
        best_fallback = cand;
        have_fallback = 1;
      }
    }
    if (k_try == 1U) {
      break;
    }
  }

  if (have_fallback) {
    *out_plan = best_fallback;
    return 0;
  }
  return -4;
}

#ifdef __cplusplus
}
#endif

#endif /* ZCRUDP_FEC_GE_H */
