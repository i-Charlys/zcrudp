#ifndef ZCRUDP_MIXED_SCHEDULER_H
#define ZCRUDP_MIXED_SCHEDULER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ZCRUDP_PRIO_CRITICAL 0U
#define ZCRUDP_PRIO_TELEMETRY 1U
#define ZCRUDP_PRIO_VIDEO 2U
#define ZCRUDP_NUM_CLASSES 3U

typedef struct {
  uint32_t link_rate_bps;
  uint32_t video_rate_bps;
  uint32_t wakeup_theta_us;
  uint32_t crit_burst_bytes;
  uint32_t crit_rate_bps;
  uint32_t max_low_pkt_bytes;
  uint32_t crit_reserve_bytes;
  uint32_t max_tokens_bytes;
} zcrudp_sched_config_s;

typedef struct {
  uint64_t deadline_us;
  uint32_t frame_id;
  uint16_t total_chunks;
  uint16_t rem_chunks;
  uint16_t chunk_wire_bytes;
  uint16_t parity_margin;
  uint16_t lost_chunks;
  uint8_t active;
  uint8_t _pad;
} zcrudp_video_frame_s;

typedef struct {
  zcrudp_sched_config_s cfg;
  zcrudp_video_frame_s video;
  uint64_t tokens_q16;
  uint64_t max_tokens_q16;
  uint64_t last_us;
  uint32_t last_frame_id;
  uint32_t frames_dropped;
  uint32_t crit_max_obs_delay_us;
  uint16_t queued_pkts[ZCRUDP_NUM_CLASSES];
  uint16_t queued_bytes[ZCRUDP_NUM_CLASSES];
  uint8_t has_last_frame_id;
  uint8_t _pad[7];
} zcrudp_mixed_sched_s;

_Static_assert(sizeof(zcrudp_sched_config_s) == 32,
               "zcrudp_sched_config_s must be 32 bytes");
_Static_assert(sizeof(zcrudp_video_frame_s) == 24,
               "zcrudp_video_frame_s must be 24 bytes");
_Static_assert(sizeof(zcrudp_mixed_sched_s) == 112,
               "zcrudp_mixed_sched_s must be 112 bytes");

static inline bool zcrudp_mixed_sched_frame_id_after(uint32_t a, uint32_t b) {
  uint32_t d = a - b;
  return d != 0U && d < 0x80000000U;
}

static inline int zcrudp_mixed_sched_init(zcrudp_mixed_sched_s *s,
                                          const zcrudp_sched_config_s *cfg,
                                          uint64_t now_us) {
  if (!s || !cfg) {
    return -1;
  }
  if (cfg->link_rate_bps == 0U ||
      cfg->crit_rate_bps > cfg->link_rate_bps ||
      cfg->video_rate_bps > cfg->link_rate_bps ||
      cfg->crit_burst_bytes > cfg->crit_reserve_bytes ||
      cfg->crit_reserve_bytes > cfg->max_tokens_bytes) {
    return -1;
  }

  memset(s, 0, sizeof(*s));
  s->cfg = *cfg;
  s->max_tokens_q16 = ((uint64_t)cfg->max_tokens_bytes) << 16;
  s->tokens_q16 = s->max_tokens_q16;
  s->last_us = now_us;
  return 0;
}

static inline uint64_t zcrudp_mixed_sched_wc_delay_us(const zcrudp_sched_config_s *cfg) {
  if (!cfg || cfg->link_rate_bps == 0U) {
    return UINT64_MAX;
  }
  uint64_t c = (uint64_t)cfg->link_rate_bps;
  uint64_t bytes = (uint64_t)cfg->crit_burst_bytes + (uint64_t)cfg->max_low_pkt_bytes;
  uint64_t num = bytes * 1000000ULL;
  uint64_t trans_us = (num == 0ULL) ? 0ULL : ((num + c - 1ULL) / c);
  return (uint64_t)cfg->wakeup_theta_us + trans_us;
}

static inline int zcrudp_mixed_sched_enqueue_class(zcrudp_mixed_sched_s *s,
                                                   uint8_t prio,
                                                   uint16_t pkt_bytes) {
  if (!s || prio >= ZCRUDP_NUM_CLASSES || pkt_bytes == 0U) {
    return -1;
  }
  if (s->queued_pkts[prio] == UINT16_MAX ||
      ((uint32_t)s->queued_bytes[prio] + (uint32_t)pkt_bytes) > (uint32_t)UINT16_MAX) {
    return -3;
  }
  s->queued_pkts[prio]++;
  s->queued_bytes[prio] = (uint16_t)(s->queued_bytes[prio] + pkt_bytes);
  return 0;
}

static inline int zcrudp_mixed_sched_enqueue_crit(zcrudp_mixed_sched_s *s,
                                                  uint16_t pkt_bytes) {
  return zcrudp_mixed_sched_enqueue_class(s, ZCRUDP_PRIO_CRITICAL, pkt_bytes);
}

static inline int zcrudp_mixed_sched_enqueue_telem(zcrudp_mixed_sched_s *s,
                                                   uint16_t pkt_bytes) {
  return zcrudp_mixed_sched_enqueue_class(s, ZCRUDP_PRIO_TELEMETRY, pkt_bytes);
}

static inline bool zcrudp_mixed_sched_should_drop_video(const zcrudp_mixed_sched_s *s,
                                                        uint64_t now_us) {
  if (!s || !s->video.active || s->video.rem_chunks == 0U) {
    return false;
  }
  if (s->video.lost_chunks > s->video.parity_margin) {
    return true;
  }
  if (now_us >= s->video.deadline_us) {
    return true;
  }
  uint64_t c_video = (s->cfg.video_rate_bps != 0U)
                         ? (uint64_t)s->cfg.video_rate_bps
                         : (uint64_t)s->cfg.link_rate_bps;
  if (c_video == 0ULL) {
    return true;
  }
  uint64_t rem_us = s->video.deadline_us - now_us;
  uint64_t work_scaled =
      (uint64_t)s->video.rem_chunks * (uint64_t)s->video.chunk_wire_bytes * 1000000ULL;
  uint64_t q = work_scaled / c_video;
  uint64_t r = work_scaled % c_video;
  if (rem_us < q || (rem_us == q && r != 0ULL)) {
    return true;
  }
  return false;
}

static inline int zcrudp_mixed_sched_submit_video_frame(zcrudp_mixed_sched_s *s,
                                                        uint32_t frame_id,
                                                        uint16_t chunks,
                                                        uint16_t chunk_wire_bytes,
                                                        uint16_t parity_margin,
                                                        uint64_t deadline_us,
                                                        uint64_t now_us) {
  if (!s || chunks == 0U || chunk_wire_bytes == 0U || s->cfg.link_rate_bps == 0U) {
    return -1;
  }
  (void)now_us;
  if (s->has_last_frame_id &&
      !zcrudp_mixed_sched_frame_id_after(frame_id, s->last_frame_id)) {
    return -4;
  }

  if (s->video.active && s->video.rem_chunks > 0U) {
    s->frames_dropped++;
  }

  s->last_frame_id = frame_id;
  s->has_last_frame_id = 1U;

  s->video.deadline_us = deadline_us;
  s->video.frame_id = frame_id;
  s->video.total_chunks = chunks;
  s->video.rem_chunks = chunks;
  s->video.chunk_wire_bytes = chunk_wire_bytes;
  s->video.parity_margin = parity_margin;
  s->video.lost_chunks = 0U;
  s->video.active = 1U;
  s->video._pad = 0U;

  uint32_t total_bytes = (uint32_t)chunks * (uint32_t)chunk_wire_bytes;
  s->queued_pkts[ZCRUDP_PRIO_VIDEO] = chunks;
  s->queued_bytes[ZCRUDP_PRIO_VIDEO] =
      (total_bytes > (uint32_t)UINT16_MAX) ? UINT16_MAX : (uint16_t)total_bytes;

  return 0;
}

static inline int zcrudp_mixed_sched_report_video_loss(zcrudp_mixed_sched_s *s,
                                                       uint16_t lost_delta) {
  if (!s || !s->video.active) {
    return -1;
  }
  uint32_t next_lost = (uint32_t)s->video.lost_chunks + (uint32_t)lost_delta;
  s->video.lost_chunks =
      (next_lost > (uint32_t)UINT16_MAX) ? UINT16_MAX : (uint16_t)next_lost;
  return 0;
}

static inline int zcrudp_mixed_sched_dispatch_next(zcrudp_mixed_sched_s *s,
                                                   uint64_t now_us,
                                                   uint8_t *out_class,
                                                   uint16_t *out_bytes) {
  if (!s || !out_class || !out_bytes || s->cfg.link_rate_bps == 0U) {
    return -1;
  }
  if (now_us < s->last_us) {
    return -1;
  }

  uint64_t dt_us = now_us - s->last_us;
  if (dt_us > 0ULL && s->tokens_q16 < s->max_tokens_q16) {
    uint64_t fill_num = (uint64_t)s->cfg.max_tokens_bytes * 1000000ULL;
    uint64_t max_fill_us = (fill_num / (uint64_t)s->cfg.link_rate_bps) + 2ULL;
    if (dt_us >= max_fill_us) {
      s->tokens_q16 = s->max_tokens_q16;
    } else {
      uint64_t prod = dt_us * (uint64_t)s->cfg.link_rate_bps;
      uint64_t whole_bytes = prod / 1000000ULL;
      if (whole_bytes >= (uint64_t)s->cfg.max_tokens_bytes) {
        s->tokens_q16 = s->max_tokens_q16;
      } else {
        uint64_t rem = prod % 1000000ULL;
        uint64_t add_q16 = (whole_bytes << 16) + ((rem << 16) / 1000000ULL);
        uint64_t next_q16 = s->tokens_q16 + add_q16;
        s->tokens_q16 = (next_q16 > s->max_tokens_q16) ? s->max_tokens_q16 : next_q16;
      }
    }
  }
  s->last_us = now_us;

  if (s->video.active && s->video.rem_chunks > 0U &&
      zcrudp_mixed_sched_should_drop_video(s, now_us)) {
    s->video.active = 0U;
    s->video.rem_chunks = 0U;
    s->queued_pkts[ZCRUDP_PRIO_VIDEO] = 0U;
    s->queued_bytes[ZCRUDP_PRIO_VIDEO] = 0U;
    s->frames_dropped++;
  }

  uint64_t avail_bytes = s->tokens_q16 >> 16;

  if (s->queued_pkts[ZCRUDP_PRIO_CRITICAL] > 0U) {
    uint16_t pkt = (s->queued_pkts[ZCRUDP_PRIO_CRITICAL] == 1U)
                       ? s->queued_bytes[ZCRUDP_PRIO_CRITICAL]
                       : (uint16_t)(s->queued_bytes[ZCRUDP_PRIO_CRITICAL] /
                                    s->queued_pkts[ZCRUDP_PRIO_CRITICAL]);
    if (pkt == 0U) {
      pkt = s->queued_bytes[ZCRUDP_PRIO_CRITICAL];
    }
    if (avail_bytes >= (uint64_t)pkt) {
      s->tokens_q16 -= ((uint64_t)pkt << 16);
      s->queued_pkts[ZCRUDP_PRIO_CRITICAL]--;
      s->queued_bytes[ZCRUDP_PRIO_CRITICAL] =
          (uint16_t)(s->queued_bytes[ZCRUDP_PRIO_CRITICAL] - pkt);
      *out_class = ZCRUDP_PRIO_CRITICAL;
      *out_bytes = pkt;
      return 0;
    }
    *out_class = 0U;
    *out_bytes = 0U;
    return 1;
  }

  if (s->queued_pkts[ZCRUDP_PRIO_TELEMETRY] > 0U) {
    uint16_t pkt = (s->queued_pkts[ZCRUDP_PRIO_TELEMETRY] == 1U)
                       ? s->queued_bytes[ZCRUDP_PRIO_TELEMETRY]
                       : (uint16_t)(s->queued_bytes[ZCRUDP_PRIO_TELEMETRY] /
                                    s->queued_pkts[ZCRUDP_PRIO_TELEMETRY]);
    if (pkt == 0U) {
      pkt = s->queued_bytes[ZCRUDP_PRIO_TELEMETRY];
    }
    if (avail_bytes >= (uint64_t)pkt + (uint64_t)s->cfg.crit_reserve_bytes) {
      s->tokens_q16 -= ((uint64_t)pkt << 16);
      s->queued_pkts[ZCRUDP_PRIO_TELEMETRY]--;
      s->queued_bytes[ZCRUDP_PRIO_TELEMETRY] =
          (uint16_t)(s->queued_bytes[ZCRUDP_PRIO_TELEMETRY] - pkt);
      *out_class = ZCRUDP_PRIO_TELEMETRY;
      *out_bytes = pkt;
      return 0;
    }
    *out_class = 0U;
    *out_bytes = 0U;
    return 1;
  }

  if (s->video.active && s->video.rem_chunks > 0U) {
    uint16_t pkt = s->video.chunk_wire_bytes;
    if (avail_bytes >= (uint64_t)pkt + (uint64_t)s->cfg.crit_reserve_bytes) {
      s->tokens_q16 -= ((uint64_t)pkt << 16);
      s->video.rem_chunks--;
      s->queued_pkts[ZCRUDP_PRIO_VIDEO] = s->video.rem_chunks;
      uint32_t rem_bytes = (uint32_t)s->video.rem_chunks * (uint32_t)pkt;
      s->queued_bytes[ZCRUDP_PRIO_VIDEO] =
          (rem_bytes > (uint32_t)UINT16_MAX) ? UINT16_MAX : (uint16_t)rem_bytes;
      if (s->video.rem_chunks == 0U) {
        s->video.active = 0U;
      }
      *out_class = ZCRUDP_PRIO_VIDEO;
      *out_bytes = pkt;
      return 0;
    }
  }

  *out_class = 0U;
  *out_bytes = 0U;
  return 1;
}

#ifdef __cplusplus
}
#endif

#endif /* ZCRUDP_MIXED_SCHEDULER_H */
