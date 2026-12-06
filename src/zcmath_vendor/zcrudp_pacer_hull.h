#ifndef ZCRUDP_PACER_HULL_H
#define ZCRUDP_PACER_HULL_H

/**
 * @file zcrudp_pacer_hull.h
 * @brief Problem #1: Time-Indexed Lower Convex Hull OWD Baseline &
 *        Integer Lyapunov-Krasovskii / Network-Calculus Pacer.
 *
 * Strictly C11, self-contained, zero malloc, zero float/double, zero __int128,
 * strict-aliasing safe, ABI-compatible with zcrudp's `rudp_pacer_s`.
 *
 * Verified mathematical counterparts:
 *   - lean4/ZcrudpPacerHull.lean
 *   - python/verify_zcrudp_p1_pacer.py
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ZCRUDP_HULL_CAP 16U
#define ZCRUDP_HULL_WINDOW_US 10000000ULL
#define ZCRUDP_HULL_MAX_WINDOW_US 60000000ULL
#define ZCRUDP_MAX_DRIFT_PPM 500LL

#define ZCRUDP_PACER_MTU_BYTES 1404U
#define ZCRUDP_PACER_GRAD_INCREASE_US 250LL
#define ZCRUDP_PACER_RTT_GUARD_MIN_US 10000ULL

#define ZCRUDP_OK 0
#define ZCRUDP_ERR_INVALID_ARG (-1)
#define ZCRUDP_ERR_BUFFER_FULL (-3)

typedef struct {
  uint32_t rate_bytes_per_sec;
  uint32_t min_rate_bytes_per_sec;
  uint32_t max_rate_bytes_per_sec;
  uint32_t cwnd_bytes;
  uint32_t inflight_bytes;
  uint32_t base_owd_us;
  uint32_t epoch_min_owd_us;
  uint32_t prev_epoch_min_owd_us;
  uint32_t smooth_owd_us;
  uint32_t prev_smooth_owd_us;
  uint32_t target_queue_us;
  uint64_t token_fp;
  uint64_t last_refill_us;
  uint64_t last_reduce_us;
  uint8_t owd_initialized;
  uint8_t epoch_samples;
  uint8_t has_reduced;
} zcrudp_compat_pacer_s;

#if defined(__LP64__) || defined(_WIN64)
_Static_assert(sizeof(zcrudp_compat_pacer_s) == 80,
               "LP64/Win64 rudp_pacer_s ABI size");
#endif
_Static_assert(offsetof(zcrudp_compat_pacer_s, rate_bytes_per_sec) == 0U,
               "rate_bytes_per_sec must be at offset 0");
_Static_assert(offsetof(zcrudp_compat_pacer_s, token_fp) >= 44U,
               "token_fp must follow the 11 uint32_t header fields");
_Static_assert(offsetof(zcrudp_compat_pacer_s, last_refill_us) >
                   offsetof(zcrudp_compat_pacer_s, token_fp),
               "last_refill_us must follow token_fp");
_Static_assert(offsetof(zcrudp_compat_pacer_s, has_reduced) >
                   offsetof(zcrudp_compat_pacer_s, last_reduce_us),
               "tail flags must follow last_reduce_us");

typedef struct {
  uint64_t t_us;
  uint32_t owd_us;
  uint32_t _pad;
} zcrudp_hull_pt_s;

_Static_assert(sizeof(zcrudp_hull_pt_s) == 16U,
               "zcrudp_hull_pt_s must be 16 bytes");

typedef struct {
  zcrudp_hull_pt_s pts[ZCRUDP_HULL_CAP];
  uint64_t window_us;
  uint64_t last_t_us;
  int64_t est_drift_ppm;
  uint32_t last_base_us;
  uint32_t last_qdelay_us;
  uint8_t head;
  uint8_t count;
  uint8_t initialized;
  uint8_t _pad[5];
} zcrudp_owd_hull_s;

typedef struct {
  zcrudp_compat_pacer_s base;
  zcrudp_owd_hull_s hull;
  uint64_t lyap_v_prev;
  uint32_t smooth_qdelay_us;
  uint32_t prev_smooth_qdelay_us;
  uint32_t deadband_us;
  uint32_t _pad;
} zcrudp_pacer_hull_s;

_Static_assert(offsetof(zcrudp_pacer_hull_s, base) == 0U,
               "zcrudp_compat_pacer_s base must be first member");

/* =========================================================================
 * Internal Overflow-Safe Integer Helpers (Zero float, zero __int128)
 * ========================================================================= */

static inline uint8_t zcrudp_hull_slot_(const zcrudp_owd_hull_s *h, uint8_t idx) {
  return (uint8_t)(((uint32_t)h->head + (uint32_t)idx) % ZCRUDP_HULL_CAP);
}

static inline zcrudp_hull_pt_s zcrudp_hull_get_(const zcrudp_owd_hull_s *h,
                                                uint8_t idx) {
  return h->pts[zcrudp_hull_slot_(h, idx)];
}

static inline void zcrudp_hull_set_(zcrudp_owd_hull_s *h, uint8_t idx,
                                    zcrudp_hull_pt_s pt) {
  h->pts[zcrudp_hull_slot_(h, idx)] = pt;
}

static inline int64_t zcrudp_clamp_drift_ppm_(int64_t ppm) {
  if (ppm > ZCRUDP_MAX_DRIFT_PPM) {
    return ZCRUDP_MAX_DRIFT_PPM;
  }
  if (ppm < -ZCRUDP_MAX_DRIFT_PPM) {
    return -ZCRUDP_MAX_DRIFT_PPM;
  }
  return ppm;
}

/**
 * @brief Exact integer cross-product pruning test for t_a < t_b < t_c:
 *        returns true iff B lies on or above segment AC:
 *        (y_b - y_a)(t_c - t_a) >= (y_c - y_a)(t_b - t_a).
 *        Precondition: 0 <= t_b - t_a <= 60e6 and 0 <= t_c - t_a <= 60e6.
 */
static inline bool zcrudp_hull_prune_ge_(zcrudp_hull_pt_s a, zcrudp_hull_pt_s b,
                                         zcrudp_hull_pt_s c) {
  int64_t dt_ab = (int64_t)(b.t_us - a.t_us);
  int64_t dt_ac = (int64_t)(c.t_us - a.t_us);
  int64_t dy_ab = (int64_t)b.owd_us - (int64_t)a.owd_us;
  int64_t dy_ac = (int64_t)c.owd_us - (int64_t)a.owd_us;
  int64_t lhs = dy_ab * dt_ac;
  int64_t rhs = dy_ac * dt_ab;
  return lhs >= rhs;
}

/**
 * @brief Exact overflow-free rational comparison (n1 / d1) < (n2 / d2)
 *        for non-negative numerators and 1 <= d1, d2 <= 60,000,000.
 */
static inline bool zcrudp_hull_rat_lt_(uint64_t n1, uint64_t d1, uint64_t n2,
                                       uint64_t d2) {
  uint64_t q1 = n1 / d1;
  uint64_t q2 = n2 / d2;
  if (q1 != q2) {
    return q1 < q2;
  }
  uint64_t r1 = n1 % d1;
  uint64_t r2 = n2 % d2;
  return (r1 * d2) < (r2 * d1);
}

static inline int64_t zcrudp_hull_edge_slope_ppm_(zcrudp_hull_pt_s a,
                                                  zcrudp_hull_pt_s b) {
  if (b.t_us <= a.t_us) {
    return 0LL;
  }
  int64_t dt = (int64_t)(b.t_us - a.t_us);
  int64_t dy = (int64_t)b.owd_us - (int64_t)a.owd_us;
  int64_t scaled = dy * 1000000LL;
  int64_t max_scaled = ZCRUDP_MAX_DRIFT_PPM * dt;
  if (scaled >= max_scaled) {
    return ZCRUDP_MAX_DRIFT_PPM;
  }
  if (scaled <= -max_scaled) {
    return -ZCRUDP_MAX_DRIFT_PPM;
  }
  return scaled / dt;
}

static inline void zcrudp_hull_update_drift_ppm_(zcrudp_owd_hull_s *h) {
  if (h->count < 2U) {
    return;
  }
  for (uint8_t j = (uint8_t)(h->count - 1U); j >= 1U; --j) {
    zcrudp_hull_pt_s a = zcrudp_hull_get_(h, (uint8_t)(j - 1U));
    zcrudp_hull_pt_s b = zcrudp_hull_get_(h, j);
    int64_t dt = (int64_t)(b.t_us - a.t_us);
    int64_t dy = (int64_t)b.owd_us - (int64_t)a.owd_us;
    if (dt > 0LL && dy * 1000000LL <= ZCRUDP_MAX_DRIFT_PPM * dt &&
        dy * 1000000LL >= -ZCRUDP_MAX_DRIFT_PPM * dt) {
      h->est_drift_ppm = (dy * 1000000LL) / dt;
      return;
    }
  }
  /* Preserve prior est_drift_ppm when only steep queue/recovery edges remain. */
}

static inline uint32_t zcrudp_hull_eval_baseline_(const zcrudp_owd_hull_s *h,
                                                  uint64_t t_us,
                                                  uint32_t owd_us) {
  if (h->count == 0U) {
    return owd_us;
  }
  if (h->count == 1U) {
    zcrudp_hull_pt_s a = zcrudp_hull_get_(h, 0U);
    int64_t dt = (int64_t)(t_us - a.t_us);
    int64_t ppm = zcrudp_clamp_drift_ppm_(h->est_drift_ppm);
    int64_t drift_us = (ppm * dt) / 1000000LL;
    int64_t base_signed = (int64_t)a.owd_us + drift_us;
    if (base_signed < 0LL) {
      return 0U;
    }
    if (base_signed > (int64_t)UINT32_MAX) {
      return UINT32_MAX;
    }
    return (uint32_t)base_signed;
  }

  /* Walk backward to the rightmost hull edge whose slope <= +ZCRUDP_MAX_DRIFT_PPM;
     steeper trailing edges reflect queue buildup rather than physical clock drift. */
  for (uint8_t j = (uint8_t)(h->count - 1U); j >= 1U; --j) {
    zcrudp_hull_pt_s a = zcrudp_hull_get_(h, (uint8_t)(j - 1U));
    zcrudp_hull_pt_s b = zcrudp_hull_get_(h, j);
    int64_t dt_ab = (int64_t)(b.t_us - a.t_us);
    int64_t dy_ab = (int64_t)b.owd_us - (int64_t)a.owd_us;
    if (dt_ab > 0LL && dy_ab * 1000000LL <= ZCRUDP_MAX_DRIFT_PPM * dt_ab) {
      int64_t dt_bt = (int64_t)(t_us - b.t_us);
      int64_t drift_us = 0LL;
      if (dt_bt > 0LL) {
        if (dy_ab * 1000000LL <= -ZCRUDP_MAX_DRIFT_PPM * dt_ab) {
          drift_us = (-ZCRUDP_MAX_DRIFT_PPM * dt_bt) / 1000000LL;
        } else {
          drift_us = (dy_ab * dt_bt) / dt_ab;
        }
      }
      int64_t base_signed = (int64_t)b.owd_us + drift_us;
      if (base_signed < 0LL) {
        return 0U;
      }
      if (base_signed > (int64_t)UINT32_MAX) {
        return UINT32_MAX;
      }
      return (uint32_t)base_signed;
    }
  }

  zcrudp_hull_pt_s a0 = zcrudp_hull_get_(h, 0U);
  int64_t dt0 = (int64_t)(t_us - a0.t_us);
  int64_t base_signed =
      (int64_t)a0.owd_us +
      (zcrudp_clamp_drift_ppm_(h->est_drift_ppm) * dt0) / 1000000LL;
  if (base_signed < 0LL) {
    return 0U;
  }
  if (base_signed > (int64_t)UINT32_MAX) {
    return UINT32_MAX;
  }
  return (uint32_t)base_signed;
}

static inline uint32_t zcrudp_pacer_burst_cap_bytes_(uint32_t rate_bps) {
  uint32_t two_mtu = (uint32_t)(2U * ZCRUDP_PACER_MTU_BYTES);
  uint32_t burst_20ms = rate_bps / 50U;
  return (burst_20ms > two_mtu) ? burst_20ms : two_mtu;
}

/* =========================================================================
 * Public C11 Lower Convex Hull & Pacer API
 * ========================================================================= */

static inline int zcrudp_hull_init(zcrudp_owd_hull_s *h, uint64_t window_us) {
  if (!h || window_us == 0ULL || window_us > ZCRUDP_HULL_MAX_WINDOW_US) {
    return ZCRUDP_ERR_INVALID_ARG;
  }
  memset(h, 0, sizeof(*h));
  h->window_us = window_us;
  return ZCRUDP_OK;
}

static inline int zcrudp_hull_push(zcrudp_owd_hull_s *h, uint64_t t_us,
                                   uint32_t owd_us, uint32_t *out_base_us,
                                   uint32_t *out_qdelay_us) {
  if (!h || h->window_us == 0ULL || h->window_us > ZCRUDP_HULL_MAX_WINDOW_US) {
    return ZCRUDP_ERR_INVALID_ARG;
  }

  /* 1. Backward-timestamp guard (zero state mutation on rejection). */
  if (h->initialized && t_us < h->last_t_us) {
    return ZCRUDP_ERR_INVALID_ARG;
  }

  /* 2. Horizon eviction BEFORE any cross-product or slope computation. */
  while (h->count > 0U) {
    zcrudp_hull_pt_s front = zcrudp_hull_get_(h, 0U);
    if ((t_us - front.t_us) <= h->window_us) {
      break;
    }
    h->head = (uint8_t)(((uint32_t)h->head + 1U) % ZCRUDP_HULL_CAP);
    h->count--;
  }

  /* 3. Pre-insertion baseline evaluation BEFORE inserting (t_us, owd_us). */
  uint32_t base_us = zcrudp_hull_eval_baseline_(h, t_us, owd_us);
  uint32_t qdelay_us = (owd_us > base_us) ? (owd_us - base_us) : 0U;

  /* 4. Monotone lower-hull insertion & capacity-16 decimation. */
  if (h->count > 0U) {
    zcrudp_hull_pt_s back = zcrudp_hull_get_(h, (uint8_t)(h->count - 1U));
    if (t_us == back.t_us) {
      if (owd_us < back.owd_us) {
        back.owd_us = owd_us;
        zcrudp_hull_set_(h, (uint8_t)(h->count - 1U), back);
        while (h->count >= 2U) {
          zcrudp_hull_pt_s b_new = zcrudp_hull_get_(h, (uint8_t)(h->count - 1U));
          if (h->count >= 3U) {
            zcrudp_hull_pt_s p_a = zcrudp_hull_get_(h, (uint8_t)(h->count - 3U));
            zcrudp_hull_pt_s p_b = zcrudp_hull_get_(h, (uint8_t)(h->count - 2U));
            if (zcrudp_hull_prune_ge_(p_a, p_b, b_new)) {
              zcrudp_hull_set_(h, (uint8_t)(h->count - 2U), b_new);
              h->count--;
              continue;
            }
          }
          break;
        }
      }
      zcrudp_hull_update_drift_ppm_(h);
      h->last_t_us = t_us;
      h->last_base_us = base_us;
      h->last_qdelay_us = qdelay_us;
      h->initialized = 1U;
      if (out_base_us) {
        *out_base_us = base_us;
      }
      if (out_qdelay_us) {
        *out_qdelay_us = qdelay_us;
      }
      return ZCRUDP_OK;
    }
  }

  zcrudp_hull_pt_s new_pt = {.t_us = t_us, .owd_us = owd_us, ._pad = 0U};

  while (h->count >= 2U) {
    zcrudp_hull_pt_s a = zcrudp_hull_get_(h, (uint8_t)(h->count - 2U));
    zcrudp_hull_pt_s b = zcrudp_hull_get_(h, (uint8_t)(h->count - 1U));
    if (zcrudp_hull_prune_ge_(a, b, new_pt)) {
      h->count--;
    } else {
      break;
    }
  }

  bool skip_insert = false;
  if (h->count == ZCRUDP_HULL_CAP) {
    zcrudp_hull_pt_s last = zcrudp_hull_get_(h, (uint8_t)(h->count - 1U));
    int64_t dt_last = (int64_t)(t_us - last.t_us);
    int64_t lhs_env = (int64_t)owd_us * 1000000LL;
    int64_t rhs_env =
        (int64_t)last.owd_us * 1000000LL + ZCRUDP_MAX_DRIFT_PPM * dt_last;
    if (lhs_env > rhs_env) {
      skip_insert = true;
    } else {
      /* Decimate interior vertex i in 1..(count-2) with minimum curvature
         surplus, preserving anchor 0 and rightmost vertex (count-1). */
      uint8_t best_i = 1U;
      uint64_t best_num = 0ULL;
      uint64_t best_den = 1ULL;
      bool have_best = false;

      for (uint8_t i = 1U; i + 1U < h->count; ++i) {
        zcrudp_hull_pt_s prev = zcrudp_hull_get_(h, (uint8_t)(i - 1U));
        zcrudp_hull_pt_s cur = zcrudp_hull_get_(h, i);
        zcrudp_hull_pt_s next = zcrudp_hull_get_(h, (uint8_t)(i + 1U));
        int64_t dt_span = (int64_t)(next.t_us - prev.t_us);
        int64_t dt_cur = (int64_t)(cur.t_us - prev.t_us);
        int64_t dy_cur = (int64_t)cur.owd_us - (int64_t)prev.owd_us;
        int64_t dy_span = (int64_t)next.owd_us - (int64_t)prev.owd_us;
        /* Positive curvature surplus = (y_next - y_prev)*(t_cur - t_prev)
                                        - (y_cur - y_prev)*(t_next - t_prev). */
        int64_t surplus = dy_span * dt_cur - dy_cur * dt_span;
        uint64_t num = (surplus > 0LL) ? (uint64_t)surplus : 0ULL;
        uint64_t den = (dt_span > 0LL) ? (uint64_t)dt_span : 1ULL;

        if (!have_best || zcrudp_hull_rat_lt_(num, den, best_num, best_den)) {
          best_i = i;
          best_num = num;
          best_den = den;
          have_best = true;
        }
      }

      for (uint8_t i = best_i; i + 1U < h->count; ++i) {
        zcrudp_hull_set_(h, i, zcrudp_hull_get_(h, (uint8_t)(i + 1U)));
      }
      h->count--;
    }
  }

  if (!skip_insert) {
    zcrudp_hull_set_(h, h->count, new_pt);
    h->count++;
  }

  zcrudp_hull_update_drift_ppm_(h);

  h->last_t_us = t_us;
  h->last_base_us = base_us;
  h->last_qdelay_us = qdelay_us;
  h->initialized = 1U;

  if (out_base_us) {
    *out_base_us = base_us;
  }
  if (out_qdelay_us) {
    *out_qdelay_us = qdelay_us;
  }
  return ZCRUDP_OK;
}

static inline int zcrudp_pacer_hull_init(zcrudp_pacer_hull_s *p,
                                         uint32_t init_bps, uint32_t min_bps,
                                         uint32_t max_bps,
                                         uint32_t target_queue_us,
                                         uint64_t now_us) {
  if (!p || min_bps == 0U || min_bps > init_bps || init_bps > max_bps ||
      target_queue_us == 0U) {
    return ZCRUDP_ERR_INVALID_ARG;
  }
  memset(p, 0, sizeof(*p));
  p->base.rate_bytes_per_sec = init_bps;
  p->base.min_rate_bytes_per_sec = min_bps;
  p->base.max_rate_bytes_per_sec = max_bps;
  p->base.target_queue_us = target_queue_us;
  uint32_t min_cwnd = (uint32_t)(4U * ZCRUDP_PACER_MTU_BYTES);
  uint32_t rate_cwnd = init_bps / 10U;
  p->base.cwnd_bytes = (rate_cwnd > min_cwnd) ? rate_cwnd : min_cwnd;
  p->base.token_fp = (uint64_t)(2U * ZCRUDP_PACER_MTU_BYTES) << 16;
  p->base.last_refill_us = now_us;
  p->deadband_us = target_queue_us / 8U;
  (void)zcrudp_hull_init(&p->hull, ZCRUDP_HULL_WINDOW_US);
  return ZCRUDP_OK;
}

static inline int zcrudp_pacer_hull_on_owd(zcrudp_pacer_hull_s *p,
                                           uint64_t now_us, uint32_t owd_us,
                                           uint32_t acked_bytes,
                                           uint8_t ce_marked) {
  if (!p || p->base.min_rate_bytes_per_sec == 0U ||
      p->base.target_queue_us == 0U) {
    return ZCRUDP_ERR_INVALID_ARG;
  }
  if (p->hull.initialized && now_us < p->hull.last_t_us) {
    return ZCRUDP_ERR_INVALID_ARG;
  }

  uint32_t hull_base = owd_us;
  uint32_t hull_qdelay = 0U;
  int rc = zcrudp_hull_push(&p->hull, now_us, owd_us, &hull_base, &hull_qdelay);
  if (rc != ZCRUDP_OK) {
    return rc;
  }

  if (acked_bytes >= p->base.inflight_bytes) {
    p->base.inflight_bytes = 0U;
  } else {
    p->base.inflight_bytes -= acked_bytes;
  }

  p->base.base_owd_us = hull_base;
  p->base.epoch_min_owd_us = hull_base;
  p->base.prev_epoch_min_owd_us = hull_base;

  if (!p->base.owd_initialized) {
    p->base.smooth_owd_us = owd_us;
    p->base.prev_smooth_owd_us = owd_us;
    p->smooth_qdelay_us = hull_qdelay;
    p->prev_smooth_qdelay_us = hull_qdelay;
    p->base.owd_initialized = 1U;
  } else {
    p->base.prev_smooth_owd_us = p->base.smooth_owd_us;
    p->base.smooth_owd_us =
        (uint32_t)(((uint64_t)p->base.smooth_owd_us * 7ULL + (uint64_t)owd_us) /
                   8ULL);
    p->prev_smooth_qdelay_us = p->smooth_qdelay_us;
    p->smooth_qdelay_us =
        (uint32_t)(((uint64_t)p->smooth_qdelay_us * 7ULL +
                    (uint64_t)hull_qdelay) /
                   8ULL);
  }

  uint32_t q_hat = p->smooth_qdelay_us;
  uint32_t d_star = p->base.target_queue_us;
  uint32_t deadband = p->deadband_us;
  int64_t grad_q =
      (int64_t)p->smooth_qdelay_us - (int64_t)p->prev_smooth_qdelay_us;

  uint64_t e_abs = (q_hat > d_star) ? (uint64_t)(q_hat - d_star)
                                    : (uint64_t)(d_star - q_hat);
  p->lyap_v_prev = e_abs * e_abs;

  uint64_t rtt_guard_us = (uint64_t)p->base.base_owd_us * 2ULL;
  if (rtt_guard_us < ZCRUDP_PACER_RTT_GUARD_MIN_US) {
    rtt_guard_us = ZCRUDP_PACER_RTT_GUARD_MIN_US;
  }
  bool time_advancing = (now_us >= p->base.last_reduce_us);
  bool rtt_guarded =
      (p->base.has_reduced != 0U) && time_advancing &&
      ((now_us - p->base.last_reduce_us) < rtt_guard_us);
  bool can_reduce = (ce_marked != 0U) || !rtt_guarded;

  bool over_upper = ((uint64_t)q_hat > (uint64_t)d_star + (uint64_t)deadband);
  bool below_lower = ((uint64_t)q_hat + (uint64_t)deadband < (uint64_t)d_star);

  if (ce_marked != 0U || over_upper) {
    if (can_reduce) {
      uint32_t div = 8U;
      uint32_t drop = p->base.rate_bytes_per_sec / div;
      if (drop < 1024U) {
        drop = 1024U;
      }
      uint32_t next = (p->base.rate_bytes_per_sec > drop)
                          ? (p->base.rate_bytes_per_sec - drop)
                          : p->base.min_rate_bytes_per_sec;
      if (next < p->base.min_rate_bytes_per_sec) {
        next = p->base.min_rate_bytes_per_sec;
      }
      if (next > p->base.max_rate_bytes_per_sec) {
        next = p->base.max_rate_bytes_per_sec;
      }
      p->base.rate_bytes_per_sec = next;

      uint32_t cwnd_floor = (uint32_t)(2U * ZCRUDP_PACER_MTU_BYTES);
      uint32_t c_drop = p->base.cwnd_bytes / div;
      p->base.cwnd_bytes = (p->base.cwnd_bytes > c_drop)
                               ? (p->base.cwnd_bytes - c_drop)
                               : cwnd_floor;
      if (p->base.cwnd_bytes < cwnd_floor) {
        p->base.cwnd_bytes = cwnd_floor;
      }
      if (ce_marked == 0U) {
        p->base.last_reduce_us = now_us;
        p->base.has_reduced = 1U;
      }
    }
  } else if (below_lower && grad_q <= ZCRUDP_PACER_GRAD_INCREASE_US) {
    uint32_t gain = p->base.rate_bytes_per_sec / 16U;
    if (gain < 1024U) {
      gain = 1024U;
    }
    uint64_t next = (uint64_t)p->base.rate_bytes_per_sec + (uint64_t)gain;
    if (next > p->base.max_rate_bytes_per_sec) {
      next = p->base.max_rate_bytes_per_sec;
    }
    if (next < p->base.min_rate_bytes_per_sec) {
      next = p->base.min_rate_bytes_per_sec;
    }
    p->base.rate_bytes_per_sec = (uint32_t)next;

    uint32_t cwnd_step =
        (acked_bytes > ZCRUDP_PACER_MTU_BYTES) ? ZCRUDP_PACER_MTU_BYTES
                                               : acked_bytes;
    uint64_t next_cwnd = (uint64_t)p->base.cwnd_bytes + (uint64_t)cwnd_step;
    uint64_t max_cwnd = (uint64_t)p->base.max_rate_bytes_per_sec / 4ULL;
    if (max_cwnd < 4ULL * ZCRUDP_PACER_MTU_BYTES) {
      max_cwnd = 4ULL * ZCRUDP_PACER_MTU_BYTES;
    }
    p->base.cwnd_bytes =
        (next_cwnd > max_cwnd) ? (uint32_t)max_cwnd : (uint32_t)next_cwnd;
  }

  return ZCRUDP_OK;
}

/**
 * @brief ABI adapter matching `rudp_pacer_on_owd_sample` signature.
 *        Precondition: caller updated `p->base.last_refill_us` via
 *        `zcrudp_pacer_hull_refill_can_send` beforehand.
 */
static inline int zcrudp_pacer_hull_on_owd_compat(zcrudp_pacer_hull_s *p,
                                                  uint32_t owd_us,
                                                  uint32_t acked_bytes,
                                                  uint8_t ce_marked) {
  if (!p) {
    return ZCRUDP_ERR_INVALID_ARG;
  }
  return zcrudp_pacer_hull_on_owd(p, p->base.last_refill_us, owd_us,
                                  acked_bytes, ce_marked);
}

static inline bool zcrudp_pacer_hull_refill_can_send(zcrudp_pacer_hull_s *p,
                                                     uint64_t now_us,
                                                     uint32_t packet_bytes) {
  if (!p || p->base.rate_bytes_per_sec == 0U || packet_bytes == 0U) {
    return false;
  }
  if (now_us > p->base.last_refill_us) {
    uint64_t elapsed_us = now_us - p->base.last_refill_us;
    if (elapsed_us > 1000000ULL) {
      elapsed_us = 1000000ULL;
    }
    uint64_t prod = elapsed_us * (uint64_t)p->base.rate_bytes_per_sec;
    uint64_t whole = prod / 1000000ULL;
    uint64_t rem = ((prod % 1000000ULL) << 16) / 1000000ULL;
    uint64_t add_fp = (whole << 16) + rem;
    uint64_t cap_fp =
        (uint64_t)zcrudp_pacer_burst_cap_bytes_(p->base.rate_bytes_per_sec)
        << 16;
    if (p->base.token_fp + add_fp > cap_fp) {
      p->base.token_fp = cap_fp;
    } else {
      p->base.token_fp += add_fp;
    }
    p->base.last_refill_us = now_us;
  }
  uint64_t need_fp = (uint64_t)packet_bytes << 16;
  return (p->base.token_fp >= need_fp) &&
         ((uint64_t)p->base.inflight_bytes + (uint64_t)packet_bytes <=
          (uint64_t)p->base.cwnd_bytes);
}

static inline int zcrudp_pacer_hull_consume(zcrudp_pacer_hull_s *p,
                                            uint32_t packet_bytes) {
  if (!p || packet_bytes == 0U) {
    return ZCRUDP_ERR_INVALID_ARG;
  }
  uint64_t need_fp = (uint64_t)packet_bytes << 16;
  if (p->base.token_fp < need_fp ||
      (uint64_t)p->base.inflight_bytes + (uint64_t)packet_bytes >
          (uint64_t)p->base.cwnd_bytes) {
    return ZCRUDP_ERR_BUFFER_FULL;
  }
  p->base.token_fp -= need_fp;
  p->base.inflight_bytes += packet_bytes;
  return ZCRUDP_OK;
}

#ifdef __cplusplus
}
#endif

#endif /* ZCRUDP_PACER_HULL_H */
