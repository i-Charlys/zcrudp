#include "rudp_nextgen.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void test_p1_pacer_hull_drift_and_queue(void) {
  rudp_pacer_hull_s p;
  assert(rudp_pacer_hull_init(&p, 10000000U, 1000000U, 50000000U, 4000U,
                              10000000ULL, 1000000ULL) == RUDP_OK);

  /* +200 ppm linear clock skew without queuing must NOT deflate or inflate queue delay */
  uint64_t t = 1000000ULL;
  uint32_t d0 = 5000U;
  for (uint32_t i = 0U; i < 40U; ++i) {
    uint64_t now_us = t + (uint64_t)i * 100000ULL;
    uint32_t owd_us = d0 + (uint32_t)(((uint64_t)i * 100000ULL * 200ULL) / 1000000ULL);
    assert(rudp_pacer_hull_on_owd(&p, now_us, owd_us, 1404U, 0U) == RUDP_OK);
    assert(p.hull.last_qdelay_us <= 200U);
  }
  uint32_t rate_before = p.base.rate_bytes_per_sec;

  /* Standing queue (+12000 us > target 4000 us) must stay visible across samples,
     preserve +200 ppm physical drift instead of jumping to 500 ppm, and cut rate */
  uint64_t t_q0 = t + 40ULL * 100000ULL;
  for (uint32_t i = 0U; i < 12U; ++i) {
    uint64_t now_us = t_q0 + (uint64_t)i * 20000ULL;
    uint32_t base_drift = d0 + (uint32_t)(((now_us - t) * 200ULL) / 1000000ULL);
    uint32_t owd_us = base_drift + 12000U;
    assert(rudp_pacer_hull_on_owd(&p, now_us, owd_us, 1404U, 0U) == RUDP_OK);
    assert(p.hull.last_qdelay_us >= 8000U);
  }
  assert(p.hull.est_drift_ppm >= 195LL && p.hull.est_drift_ppm <= 205LL);
  assert(p.base.rate_bytes_per_sec < rate_before);
  assert(p.base.rate_bytes_per_sec > p.base.min_rate_bytes_per_sec);

  /* AckVec wrapper applies ECN-CE accurately */
  rudp_ackvec_s av;
  assert(rudp_ackvec_init(&av, 100U) == RUDP_OK);
  assert(rudp_ackvec_push_run(&av, RUDP_ACKVEC_RECV_CE, 4U) == RUDP_OK);
  rudp_record_s rec;
  assert(rudp_ackvec_encode_record(&av, 0U, 0U, &rec, NULL) == RUDP_OK);
  uint32_t before_ce = p.base.rate_bytes_per_sec;
  uint64_t t_ce = t_q0 + 12ULL * 20000ULL + 1000ULL;
  assert(rudp_ackvec_apply_to_pacer_hull(&rec, &p, t_ce, 6000U, 1024U) == RUDP_OK);
  assert(p.base.rate_bytes_per_sec < before_ce);

  /* Token refill + consume arrival bound */
  assert(rudp_pacer_hull_refill_and_can_send(&p, t_ce + 20000ULL, 1024U));
  assert(rudp_pacer_hull_consume(&p, 1024U) == RUDP_OK);
  assert(rudp_pacer_hull_next_wait_us(&p, 1024U) < UINT32_MAX);
}

static void test_p2_ge_estimator_and_fec_allocator(void) {
  rudp_ge_estimator_s ge_runs, ge_pkts;
  assert(rudp_ge_init(&ge_runs, 0U) == RUDP_OK);
  assert(rudp_ge_init(&ge_pkts, 0U) == RUDP_OK);

  /* Run pattern: 10 RECV, 6 RECV_CE (still Good state!), 4 LOST, 20 RECV */
  const uint8_t runs[4] = {
      rudp_ackvec_entry_make(RUDP_ACKVEC_RECV, 10U),
      rudp_ackvec_entry_make(RUDP_ACKVEC_RECV_CE, 6U),
      rudp_ackvec_entry_make(RUDP_ACKVEC_LOST, 4U),
      rudp_ackvec_entry_make(RUDP_ACKVEC_RECV, 20U),
  };
  uint16_t acked = 0U, ce = 0U;
  assert(rudp_ge_ingest_runs(&ge_runs, runs, 4U, &acked, &ce) == RUDP_OK);
  assert(acked == 36U && ce == 6U);
  assert(ge_runs.total_ce == 6ULL && ge_runs.total_pkts == 40ULL);

  /* ECN-CE must equal RECV for transition counts (ECN isolation invariant) */
  const uint8_t runs_no_ce[4] = {
      rudp_ackvec_entry_make(RUDP_ACKVEC_RECV, 10U),
      rudp_ackvec_entry_make(RUDP_ACKVEC_RECV, 6U),
      rudp_ackvec_entry_make(RUDP_ACKVEC_LOST, 4U),
      rudp_ackvec_entry_make(RUDP_ACKVEC_RECV, 20U),
  };
  uint16_t acked2 = 0U, ce2 = 99U;
  assert(rudp_ge_ingest_runs(&ge_pkts, runs_no_ce, 4U, &acked2, &ce2) == RUDP_OK);
  assert(acked2 == 36U && ce2 == 0U);
  assert(ge_runs.c_gg == ge_pkts.c_gg && ge_runs.c_gb == ge_pkts.c_gb &&
         ge_runs.c_bg == ge_pkts.c_bg && ge_runs.c_bb == ge_pkts.c_bb);

  /* Deadline Cauchy FEC parity allocator preserves rate conservation */
  rudp_fec_alloc_plan_s plan;
  uint32_t pacer_bps = 20000000U;
  assert(rudp_fec_allocate_frame(&ge_runs, 7U, 16U, 1216U, 5000ULL, pacer_bps,
                                 (1U << 30) / 100U, 8U, &plan) == RUDP_OK);
  assert(plan.frame_id == 7U && plan.k_src == 16U && plan.r_parity > 0U &&
         plan.r_parity <= 8U);
  assert((uint64_t)plan.media_budget_bps * (uint64_t)(plan.k_src + plan.r_parity) <=
         (uint64_t)plan.k_src * (uint64_t)pacer_bps);

  /* Closed-loop burst allocator enforces <= target_fail_q30 inside wire budget */
  assert(rudp_fec_allocate_frame_closed_loop(&ge_runs, 8U, 24U, 1200U, 8000ULL,
                                             5000000U, 1073742U, 24U,
                                             &plan) == RUDP_OK);
  assert(plan.frame_id == 8U && plan.k_src >= 1U && plan.k_src <= 24U);
  assert((uint32_t)plan.k_src + (uint32_t)plan.r_parity <= 33U);
  assert(plan.fail_prob_q30 <= 1073742U);
}

static void test_p3_multipath_cauchy_split(void) {
  rudp_multipath_s mp;
  assert(rudp_multipath_init(&mp, 0x1234U, RUDP_MP_ECF_SPRAY) == RUDP_OK);
  assert(rudp_multipath_add_path(&mp, 0U, 4U, 1U) == RUDP_OK);
  assert(rudp_multipath_add_path(&mp, 1U, 2U, 2U) == RUDP_OK);
  /* Path 0: 4 ms RTT (2ms OWD), 1% loss; Path 1: 12 ms RTT (6ms OWD), 4% loss */
  for (int i = 0; i < 8; ++i) {
    assert(rudp_multipath_on_feedback(&mp, 0U, 4U, false, 100U + (uint32_t)i) ==
           RUDP_OK);
    assert(rudp_multipath_on_feedback(&mp, 1U, 12U, (i % 4 == 0),
                                      100U + (uint32_t)i) == RUDP_OK);
  }
  rudp_mp_split_plan_s plan;
  assert(rudp_multipath_plan_cauchy_split(
             &mp, 0U, 1U, 12U, 6U, 1100U, 12000ULL, 12000000U, 8000000U,
             (1U << 30) / 50U, 65536U / 8U, &plan) == RUDP_OK);
  assert(plan.feasible == 1U);
  assert(plan.k1 + plan.k2 == 12U);
  /* Strictly < 2x duplication overhead while remaining resilient */
  assert((plan.k1 + plan.r1 + plan.k2 + plan.r2) < 24U);
  /* Lower-delay path gets systematic packets first */
  assert(plan.k1 >= plan.k2);
}

static void test_p4_mixed_scheduler(void) {
  rudp_sched_config_s cfg = {
      .link_rate_bps = 40000000U,
      .video_rate_bps = 32000000U,
      .wakeup_theta_us = 150U,
      .crit_burst_bytes = 256U,
      .crit_rate_bps = 500000U,
      .max_low_pkt_bytes = 1404U,
      .crit_reserve_bytes = 2808U,
      .max_tokens_bytes = 16384U,
  };
  rudp_mixed_sched_s sched;
  assert(rudp_mixed_sched_init(&sched, &cfg, 1000ULL) == RUDP_OK);
  uint64_t wc = rudp_mixed_sched_wc_delay_us(&cfg);
  assert(wc >= cfg.wakeup_theta_us && wc < 500ULL);

  /* Drain down near reserve using large video frame, then verify critical still sends immediately */
  assert(rudp_mixed_sched_submit_video_frame(&sched, 1U, 20U, 1200U, 2U,
                                             10000ULL, 1000ULL) == RUDP_OK);
  for (int i = 0; i < 20; ++i) {
    uint8_t cls = 99U;
    uint16_t bytes = 0U;
    int d = rudp_mixed_sched_dispatch_next(&sched, 1000ULL, &cls, &bytes);
    if (d == 1) {
      break;
    }
    assert(d == 0 && cls == RUDP_PRIO_VIDEO);
    assert((sched.tokens_q16 >> 16) >= cfg.crit_reserve_bytes);
  }

  assert(rudp_mixed_sched_enqueue_crit(&sched, 128U) == RUDP_OK);
  uint8_t cls = 99U;
  uint16_t bytes = 0U;
  assert(rudp_mixed_sched_dispatch_next(&sched, 1000ULL, &cls, &bytes) == 0);
  assert(cls == RUDP_PRIO_CRITICAL && bytes == 128U);

  /* Exhausted parity margin triggers immediate video frame drop */
  assert(rudp_mixed_sched_report_video_loss(&sched, 3U) == RUDP_OK);
  assert(rudp_mixed_sched_should_drop_video(&sched, 1000ULL));
}

static void test_p5_wrap_and_page_pool(void) {
  assert(rudp_seq_after_u16(1U, 0U));
  assert(rudp_seq_after_u16(0U, 65535U));
  assert(!rudp_seq_after_u16(0x8000U, 0U));
  assert(!rudp_seq_after_u16(0U, 0x8000U));
  assert(rudp_ackvec_gap_ok_u16(0x8000U, 0U));
  assert(!rudp_ackvec_gap_ok_u16(0x8001U, 0U));
  assert(rudp_sack_offset_valid_u16(100U, 95U, 10U, 2U));
  assert(!rudp_sack_offset_valid_u16(100U, 95U, 8U, 2U));

  static uint8_t backing[4U * RUDP_PAGE_SIZE];
  rudp_page_pool_s pool;
  assert(rudp_page_pool_init(&pool, backing, 4U) == RUDP_OK);
  rudp_page_extent_s ext;
  assert(rudp_page_alloc(&pool, 1024U, &ext) == RUDP_OK);
  assert(rudp_page_retain_io(&pool, ext) == RUDP_OK);
  assert(rudp_page_release_proto(&pool, ext) == RUDP_OK);
  /* io_refs still 1 -> must NOT enter release queue yet (UAF prevention) */
  assert(rudp_page_pool_drain_releases(&pool, NULL, 4U) == 0U);
  assert(rudp_page_release_io(&pool, ext) == RUDP_OK);
  assert(rudp_page_pool_drain_releases(&pool, NULL, 4U) == 1U);
  /* Stale generation extent rejected (ABA prevention) */
  assert(rudp_page_resolve(&pool, ext) == NULL);
}

int main(void) {
  test_p1_pacer_hull_drift_and_queue();
  test_p2_ge_estimator_and_fec_allocator();
  test_p3_multipath_cauchy_split();
  test_p4_mixed_scheduler();
  test_p5_wrap_and_page_pool();
  puts("PASS: zcmath P1-P5 certified streaming primitives in zcrudp");
  return 0;
}
