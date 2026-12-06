/*
 * zcrudp_multipath_fec.h — Problem #3: Multi-Path Joint Cauchy FEC Splitting
 *
 * Self-contained C11 header (zero malloc, zero float/double, zero __int128,
 * fixed stack arrays <= ZCRUDP_MP_MAX_BLOCK + 2).
 *
 * Return convention:
 *   0  = OK
 *  -1  = INVALID_ARG
 *  -4  = OUT_OF_WINDOW / DEADLINE
 */

#ifndef ZCRUDP_MULTIPATH_FEC_H
#define ZCRUDP_MULTIPATH_FEC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ZCRUDP_MP_MAX_BLOCK 64U
#define ZCRUDP_MP_Q30_ONE 1073741824U

typedef struct {
  uint32_t owd_us;
  uint32_t rate_bps;
  uint32_t marginal_loss_q30;
  uint32_t cond_bad_loss_q30;
  uint16_t max_pkts_cap;
  uint16_t _pad;
} zcrudp_mp_path_param_s;

_Static_assert(sizeof(zcrudp_mp_path_param_s) == 20,
               "zcrudp_mp_path_param_s ABI size");

typedef struct {
  uint32_t miss_prob_q30;
  uint32_t overhead_q16;
  uint16_t k1;
  uint16_t r1;
  uint16_t k2;
  uint16_t r2;
  uint16_t n1_max;
  uint16_t n2_max;
  uint8_t feasible;
  uint8_t _pad[3];
} zcrudp_mp_split_plan_s;

_Static_assert(sizeof(zcrudp_mp_split_plan_s) == 24,
               "zcrudp_mp_split_plan_s ABI size");

static inline uint16_t zcrudp_mp_deadline_cap(uint64_t deadline_us,
                                              uint32_t owd_us,
                                              uint32_t rate_bps,
                                              uint16_t pkt_bytes) {
  if (pkt_bytes == 0U || rate_bps == 0U || deadline_us <= (uint64_t)owd_us) {
    return 0U;
  }
  uint64_t rem_us = deadline_us - (uint64_t)owd_us;
  uint64_t den = 1000000ULL * (uint64_t)pkt_bytes;
  uint64_t limit = (uint64_t)UINT16_MAX * den;
  uint64_t max_rem = limit / (uint64_t)rate_bps;
  if (rem_us > max_rem) {
    return UINT16_MAX;
  }
  uint64_t cap = (rem_us * (uint64_t)rate_bps) / den;
  return (cap > (uint64_t)UINT16_MAX) ? UINT16_MAX : (uint16_t)cap;
}

static inline void zcrudp_mp_binom_step_q30(
    uint16_t prev_n, uint32_t loss_q30,
    uint64_t pmf[ZCRUDP_MP_MAX_BLOCK + 1U]) {
  uint64_t p = (loss_q30 > ZCRUDP_MP_Q30_ONE) ? (uint64_t)ZCRUDP_MP_Q30_ONE
                                              : (uint64_t)loss_q30;
  uint64_t q = (uint64_t)ZCRUDP_MP_Q30_ONE - p;
  for (uint16_t a = (uint16_t)(prev_n + 1U); a > 0U; --a) {
    pmf[a] = (pmf[a] * p + pmf[a - 1U] * q) >> 30U;
  }
  pmf[0] = (pmf[0] * p) >> 30U;
}

static inline void zcrudp_mp_binom_pmf_q30(
    uint16_t n, uint32_t loss_q30, uint64_t out_pmf[ZCRUDP_MP_MAX_BLOCK + 1U]) {
  memset(out_pmf, 0, (ZCRUDP_MP_MAX_BLOCK + 1U) * sizeof(uint64_t));
  out_pmf[0] = (uint64_t)ZCRUDP_MP_Q30_ONE;
  for (uint16_t step = 0U; step < n; ++step) {
    zcrudp_mp_binom_step_q30(step, loss_q30, out_pmf);
  }
}

static inline uint64_t zcrudp_mp_miss_from_pmfs_q30(
    uint16_t k_src, uint16_t n1,
    const uint64_t pmf1[ZCRUDP_MP_MAX_BLOCK + 1U], uint16_t n2,
    const uint64_t pref2[ZCRUDP_MP_MAX_BLOCK + 2U]) {
  if (k_src == 0U) {
    return 0ULL;
  }
  if ((uint32_t)n1 + (uint32_t)n2 < (uint32_t)k_src) {
    return (uint64_t)ZCRUDP_MP_Q30_ONE;
  }
  uint64_t acc = 0ULL;
  uint16_t a1_lim = (n1 < k_src) ? n1 : (uint16_t)(k_src - 1U);
  for (uint16_t a1 = 0U; a1 <= a1_lim; ++a1) {
    uint16_t need_lt = (uint16_t)(k_src - a1);
    uint16_t idx =
        (need_lt <= (uint16_t)(n2 + 1U)) ? need_lt : (uint16_t)(n2 + 1U);
    acc += pmf1[a1] * pref2[idx];
  }
  uint64_t miss_z = acc >> 30U;
  if (miss_z > (uint64_t)ZCRUDP_MP_Q30_ONE) {
    miss_z = (uint64_t)ZCRUDP_MP_Q30_ONE;
  }
  return miss_z;
}

static inline void zcrudp_mp_build_prefix(
    uint16_t n, const uint64_t pmf[ZCRUDP_MP_MAX_BLOCK + 1U],
    uint64_t pref[ZCRUDP_MP_MAX_BLOCK + 2U]) {
  pref[0] = 0ULL;
  for (uint16_t a = 0U; a <= n; ++a) {
    pref[a + 1U] = pref[a] + pmf[a];
  }
}

static inline uint32_t zcrudp_mp_eval_miss_q30(
    uint16_t k_src, uint16_t n1, uint16_t n2,
    const zcrudp_mp_path_param_s *p1, const zcrudp_mp_path_param_s *p2,
    uint32_t common_shock_q30) {
  if (k_src == 0U) {
    return 0U;
  }
  if (!p1 || !p2) {
    return ZCRUDP_MP_Q30_ONE;
  }
  if ((uint32_t)n1 + (uint32_t)n2 < (uint32_t)k_src) {
    return ZCRUDP_MP_Q30_ONE;
  }

  uint16_t c1 = (n1 > ZCRUDP_MP_MAX_BLOCK) ? (uint16_t)ZCRUDP_MP_MAX_BLOCK : n1;
  uint16_t c2 = (n2 > ZCRUDP_MP_MAX_BLOCK) ? (uint16_t)ZCRUDP_MP_MAX_BLOCK : n2;

  uint64_t pmf1[ZCRUDP_MP_MAX_BLOCK + 1U];
  uint64_t pmf2[ZCRUDP_MP_MAX_BLOCK + 1U];
  uint64_t pref2[ZCRUDP_MP_MAX_BLOCK + 2U];

  /* State Z = 0 (marginal / nominal regime) */
  zcrudp_mp_binom_pmf_q30(c1, p1->marginal_loss_q30, pmf1);
  zcrudp_mp_binom_pmf_q30(c2, p2->marginal_loss_q30, pmf2);
  zcrudp_mp_build_prefix(c2, pmf2, pref2);
  uint64_t miss0 = zcrudp_mp_miss_from_pmfs_q30(k_src, c1, pmf1, c2, pref2);

  /* State Z = 1 (common-shock bad regime) */
  zcrudp_mp_binom_pmf_q30(c1, p1->cond_bad_loss_q30, pmf1);
  zcrudp_mp_binom_pmf_q30(c2, p2->cond_bad_loss_q30, pmf2);
  zcrudp_mp_build_prefix(c2, pmf2, pref2);
  uint64_t miss1 = zcrudp_mp_miss_from_pmfs_q30(k_src, c1, pmf1, c2, pref2);

  uint64_t pi1 = (common_shock_q30 > ZCRUDP_MP_Q30_ONE)
                     ? (uint64_t)ZCRUDP_MP_Q30_ONE
                     : (uint64_t)common_shock_q30;
  uint64_t pi0 = (uint64_t)ZCRUDP_MP_Q30_ONE - pi1;

  uint64_t total_miss = (pi0 * miss0 + pi1 * miss1) >> 30U;
  if (total_miss > (uint64_t)ZCRUDP_MP_Q30_ONE) {
    total_miss = (uint64_t)ZCRUDP_MP_Q30_ONE;
  }
  return (uint32_t)total_miss;
}

static inline int zcrudp_mp_optimize_split(
    uint16_t k_src, uint16_t pkt_bytes, uint64_t deadline_us,
    const zcrudp_mp_path_param_s *p1, const zcrudp_mp_path_param_s *p2,
    uint32_t common_shock_q30, uint16_t max_extra_r, uint32_t beta_q16,
    zcrudp_mp_split_plan_s *out_plan) {
  if (!p1 || !p2 || !out_plan) {
    return -1;
  }
  memset(out_plan, 0, sizeof(*out_plan));

  if (pkt_bytes == 0U || common_shock_q30 > ZCRUDP_MP_Q30_ONE ||
      p1->marginal_loss_q30 > ZCRUDP_MP_Q30_ONE ||
      p1->cond_bad_loss_q30 > ZCRUDP_MP_Q30_ONE ||
      p2->marginal_loss_q30 > ZCRUDP_MP_Q30_ONE ||
      p2->cond_bad_loss_q30 > ZCRUDP_MP_Q30_ONE) {
    return -1;
  }

  if (k_src == 0U || k_src > ZCRUDP_MP_MAX_BLOCK) {
    out_plan->feasible = 0U;
    out_plan->miss_prob_q30 = ZCRUDP_MP_Q30_ONE;
    return -4;
  }

  uint16_t n1_max =
      zcrudp_mp_deadline_cap(deadline_us, p1->owd_us, p1->rate_bps, pkt_bytes);
  uint16_t n2_max =
      zcrudp_mp_deadline_cap(deadline_us, p2->owd_us, p2->rate_bps, pkt_bytes);
  if (p1->max_pkts_cap > 0U && p1->max_pkts_cap < n1_max) {
    n1_max = p1->max_pkts_cap;
  }
  if (p2->max_pkts_cap > 0U && p2->max_pkts_cap < n2_max) {
    n2_max = p2->max_pkts_cap;
  }
  out_plan->n1_max = n1_max;
  out_plan->n2_max = n2_max;

  uint16_t s1_max =
      (n1_max > ZCRUDP_MP_MAX_BLOCK) ? (uint16_t)ZCRUDP_MP_MAX_BLOCK : n1_max;
  uint16_t s2_max =
      (n2_max > ZCRUDP_MP_MAX_BLOCK) ? (uint16_t)ZCRUDP_MP_MAX_BLOCK : n2_max;

  if ((uint32_t)n1_max + (uint32_t)n2_max < (uint32_t)k_src ||
      (uint32_t)s1_max + (uint32_t)s2_max < (uint32_t)k_src) {
    out_plan->feasible = 0U;
    out_plan->miss_prob_q30 = ZCRUDP_MP_Q30_ONE;
    return -4;
  }

  /* Strictly < 2x traffic: R <= min(max_extra_r, K - 1, 255 - K). */
  uint16_t max_r = (uint16_t)(k_src - 1U);
  if (max_extra_r < max_r) {
    max_r = max_extra_r;
  }
  if ((uint32_t)k_src + (uint32_t)max_r > 255U) {
    max_r = (uint16_t)(255U - k_src);
  }
  uint32_t n_tot_cap = (uint32_t)k_src + (uint32_t)max_r;

  uint64_t pi1 = (uint64_t)common_shock_q30;
  uint64_t pi0 = (uint64_t)ZCRUDP_MP_Q30_ONE - pi1;

  uint64_t pmf1_0[ZCRUDP_MP_MAX_BLOCK + 1U];
  uint64_t pmf1_1[ZCRUDP_MP_MAX_BLOCK + 1U];
  memset(pmf1_0, 0, sizeof(pmf1_0));
  memset(pmf1_1, 0, sizeof(pmf1_1));
  pmf1_0[0] = (uint64_t)ZCRUDP_MP_Q30_ONE;
  pmf1_1[0] = (uint64_t)ZCRUDP_MP_Q30_ONE;

  bool has_best = false;
  uint64_t best_cost_q32 = 0ULL;
  uint32_t best_miss_q30 = ZCRUDP_MP_Q30_ONE;
  uint32_t best_overhead_q16 = 0U;
  uint16_t best_n1 = 0U;
  uint16_t best_n2 = 0U;

  bool prefer_p1 = (p1->owd_us <= p2->owd_us);

  for (uint16_t n1 = 0U; n1 <= s1_max; ++n1) {
    if (n1 > 0U) {
      zcrudp_mp_binom_step_q30((uint16_t)(n1 - 1U), p1->marginal_loss_q30,
                               pmf1_0);
      zcrudp_mp_binom_step_q30((uint16_t)(n1 - 1U), p1->cond_bad_loss_q30,
                               pmf1_1);
    }
    if ((uint32_t)n1 > n_tot_cap) {
      break;
    }

    uint64_t pmf2_0[ZCRUDP_MP_MAX_BLOCK + 1U];
    uint64_t pmf2_1[ZCRUDP_MP_MAX_BLOCK + 1U];
    memset(pmf2_0, 0, sizeof(pmf2_0));
    memset(pmf2_1, 0, sizeof(pmf2_1));
    pmf2_0[0] = (uint64_t)ZCRUDP_MP_Q30_ONE;
    pmf2_1[0] = (uint64_t)ZCRUDP_MP_Q30_ONE;

    uint16_t n2_lim = s2_max;
    if ((uint32_t)n1 + (uint32_t)n2_lim > n_tot_cap) {
      n2_lim = (uint16_t)(n_tot_cap - (uint32_t)n1);
    }

    for (uint16_t n2 = 0U; n2 <= n2_lim; ++n2) {
      if (n2 > 0U) {
        zcrudp_mp_binom_step_q30((uint16_t)(n2 - 1U), p2->marginal_loss_q30,
                                 pmf2_0);
        zcrudp_mp_binom_step_q30((uint16_t)(n2 - 1U), p2->cond_bad_loss_q30,
                                 pmf2_1);
      }

      uint32_t n_tot = (uint32_t)n1 + (uint32_t)n2;
      if (n_tot < (uint32_t)k_src) {
        continue;
      }

      uint64_t pref2_0[ZCRUDP_MP_MAX_BLOCK + 2U];
      uint64_t pref2_1[ZCRUDP_MP_MAX_BLOCK + 2U];
      zcrudp_mp_build_prefix(n2, pmf2_0, pref2_0);
      zcrudp_mp_build_prefix(n2, pmf2_1, pref2_1);

      uint64_t miss0 =
          zcrudp_mp_miss_from_pmfs_q30(k_src, n1, pmf1_0, n2, pref2_0);
      uint64_t miss1 =
          zcrudp_mp_miss_from_pmfs_q30(k_src, n1, pmf1_1, n2, pref2_1);

      uint64_t total_miss = (pi0 * miss0 + pi1 * miss1) >> 30U;
      if (total_miss > (uint64_t)ZCRUDP_MP_Q30_ONE) {
        total_miss = (uint64_t)ZCRUDP_MP_Q30_ONE;
      }
      uint32_t miss_q30 = (uint32_t)total_miss;
      uint32_t overhead_q16 = (uint32_t)((n_tot << 16U) / (uint32_t)k_src);
      uint64_t cost_q32 = ((uint64_t)miss_q30 << 2U) +
                          ((uint64_t)beta_q16 * (uint64_t)overhead_q16);

      bool better = false;
      if (!has_best) {
        better = true;
      } else if (cost_q32 < best_cost_q32) {
        better = true;
      } else if (cost_q32 == best_cost_q32) {
        uint32_t best_tot = (uint32_t)best_n1 + (uint32_t)best_n2;
        if (n_tot < best_tot) {
          better = true;
        } else if (n_tot == best_tot) {
          if (miss_q30 < best_miss_q30) {
            better = true;
          } else if (miss_q30 == best_miss_q30) {
            better = prefer_p1 ? (n1 > best_n1) : (n2 > best_n2);
          }
        }
      }

      if (better) {
        has_best = true;
        best_cost_q32 = cost_q32;
        best_miss_q30 = miss_q30;
        best_overhead_q16 = overhead_q16;
        best_n1 = n1;
        best_n2 = n2;
      }
    }
  }

  if (!has_best) {
    out_plan->feasible = 0U;
    out_plan->miss_prob_q30 = ZCRUDP_MP_Q30_ONE;
    return -4;
  }

  /* Deterministic systematic lower-delay-first assignment. */
  if (prefer_p1) {
    out_plan->k1 = (k_src < best_n1) ? k_src : best_n1;
    out_plan->r1 = (uint16_t)(best_n1 - out_plan->k1);
    out_plan->k2 = (uint16_t)(k_src - out_plan->k1);
    out_plan->r2 = (uint16_t)(best_n2 - out_plan->k2);
  } else {
    out_plan->k2 = (k_src < best_n2) ? k_src : best_n2;
    out_plan->r2 = (uint16_t)(best_n2 - out_plan->k2);
    out_plan->k1 = (uint16_t)(k_src - out_plan->k2);
    out_plan->r1 = (uint16_t)(best_n1 - out_plan->k1);
  }

  out_plan->miss_prob_q30 = best_miss_q30;
  out_plan->overhead_q16 = best_overhead_q16;
  out_plan->feasible = 1U;
  return 0;
}

#ifdef __cplusplus
}
#endif

#endif /* ZCRUDP_MULTIPATH_FEC_H */
