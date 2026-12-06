/*
 * zcrudp_dma_wrap.h - Problem #5: Registered Page Pool State Machine,
 *                     AEAD-Before-Mutation & Modular 16-bit Wrap-Around
 *
 * Grounded in zcrudp (src/nextgen.c, src/crypto.c, src/session_rx.c):
 *   1. Registered Page Pool (Tier 1 ReBAR VRAM-to-NIC DMA / Tier 2 pinned ring):
 *      - Disjoint partition: free_stack |_| live_allocated |_| release_queue
 *      - DMA/protocol UAF freedom: proto_refs > 0 || io_refs > 0 -> live
 *      - Generation ABA guard: gen >= 1, wrap 65535 -> 1 skipping 0
 *      - Subextent bounds: len > 0 && offset + len <= ZCRUDP_PAGE_SIZE (4096)
 *   2. AEAD-Before-Mutation RX Guard:
 *      - Read-only 2048-packet sliding replay pre-check, AEAD verification, and
 *        Pass-1 structural validation BEFORE any replay/state mutation.
 *   3. Modular 16-bit Wrap-Around Comparators:
 *      - fec_seq_after: 1 <= ((a - b) mod 65536) < 32768 (strictly < 0x8000U)
 *      - ackvec_gap_ok: ((seq - expected) mod 65536) <= 32768 (<= 0x8000U)
 *      - 32-bit SACK offset validation: offset = base_offset + 1 + bit < rel_count <= 65
 *
 * Strictly C11, self-contained, zero malloc, zero float/double, zero __int128.
 */

#ifndef ZCRUDP_DMA_WRAP_H
#define ZCRUDP_DMA_WRAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ZCRUDP_PAGE_SIZE 4096U
#define ZCRUDP_PAGE_POOL_PAGES 64U
#define ZCRUDP_REPLAY_WINDOW 2048U
#define ZCRUDP_REPLAY_WORDS 32U

typedef struct {
  uint16_t page_id;
  uint16_t offset;
  uint16_t len;
  uint16_t gen;
  uint32_t _reserved;
} zcrudp_page_extent_s;

_Static_assert(sizeof(zcrudp_page_extent_s) == 12,
               "zcrudp_page_extent_s must be 12 bytes");

typedef struct {
  uint16_t gen;
  uint16_t proto_refs;
  uint16_t io_refs;
  uint8_t allocated;
  uint8_t release_pending;
} zcrudp_page_desc_s;

_Static_assert(sizeof(zcrudp_page_desc_s) == 8,
               "zcrudp_page_desc_s must be 8 bytes");

typedef struct {
  size_t page_count;
  zcrudp_page_desc_s descs[ZCRUDP_PAGE_POOL_PAGES];
  uint16_t free_stack[ZCRUDP_PAGE_POOL_PAGES];
  uint16_t release_queue[ZCRUDP_PAGE_POOL_PAGES];
  uint16_t free_top;
  uint16_t release_head;
  uint16_t release_tail;
  uint16_t release_count;
} zcrudp_page_pool_s;

typedef struct {
  uint64_t session_id;
  uint64_t rx_highest_nonce;
  uint64_t rx_replay_bitmap[ZCRUDP_REPLAY_WORDS];
  uint8_t rx_initialized;
  uint8_t initialized;
  uint8_t _pad[6];
} zcrudp_aead_rx_guard_s;

_Static_assert((ZCRUDP_REPLAY_WINDOW / 64U) == ZCRUDP_REPLAY_WORDS,
               "replay bitmap words must match replay window");
_Static_assert((ZCRUDP_REPLAY_WORDS & (ZCRUDP_REPLAY_WORDS - 1U)) == 0U,
               "replay bitmap words must be a power of 2");

/* =========================================================================
 * Modular 16-Bit Wrap-Around Comparators & 32-Bit SACK Mapping
 * ========================================================================= */

/**
 * @brief Portable C11 serial comparator matching zcrudp fec_seq_after(a, b):
 *        returns true iff 1 <= ((a - b) mod 65536) < 32768.
 *        Equivalent to two's-complement (int16_t)(a - b) > 0 without
 *        implementation-defined signed narrowing.
 */
static inline bool zcrudp_seq_after(uint16_t a, uint16_t b) {
  uint16_t d = (uint16_t)((unsigned)a - (unsigned)b);
  return (d != 0U) && (d < 0x8000U);
}

/**
 * @brief Portable C11 AckVec forward-gap bound matching rudp_ackvec_record:
 *        accepts 0 <= ((seq - expected) mod 65536) <= 32768 (including antipodal 0x8000U).
 */
static inline bool zcrudp_ackvec_gap_ok(uint16_t seq, uint16_t expected) {
  uint16_t gap = (uint16_t)((unsigned)seq - (unsigned)expected);
  return gap <= 0x8000U;
}

/**
 * @brief Validates a 32-bit SACK bit offset against the in-flight reliable window:
 *        offset = ((ack - tail_seq) mod 65536) + 1 + bit < rel_count <= 65.
 */
static inline bool zcrudp_sack_offset_valid(uint16_t ack, uint16_t tail_seq,
                                            uint16_t rel_count, unsigned bit) {
  if (bit >= 32U || rel_count > 65U) {
    return false;
  }
  uint32_t base_offset = (uint32_t)(uint16_t)((unsigned)ack - (unsigned)tail_seq);
  uint32_t offset = base_offset + 1U + (uint32_t)bit;
  return offset < (uint32_t)rel_count;
}

/* =========================================================================
 * Registered Page Pool State Machine (Generation-Guarded, Zero Raw Pointers)
 * ========================================================================= */

static inline void zcrudp_maybe_enqueue_page_release(zcrudp_page_pool_s *pool,
                                                     uint16_t page_id) {
  zcrudp_page_desc_s *d = &pool->descs[page_id];
  if (d->allocated && !d->release_pending && d->proto_refs == 0U &&
      d->io_refs == 0U && pool->release_count < pool->page_count) {
    d->release_pending = 1U;
    pool->release_queue[pool->release_tail] = page_id;
    pool->release_tail =
        (uint16_t)((pool->release_tail + 1U) % ZCRUDP_PAGE_POOL_PAGES);
    pool->release_count++;
  }
}

static inline int zcrudp_page_pool_init(zcrudp_page_pool_s *pool,
                                        size_t page_count) {
  if (!pool || page_count == 0U || page_count > ZCRUDP_PAGE_POOL_PAGES) {
    return -1;
  }
  memset(pool, 0, sizeof(*pool));
  pool->page_count = page_count;
  for (size_t i = 0U; i < page_count; ++i) {
    size_t rev = page_count - 1U - i;
    pool->descs[i].gen = 1U;
    pool->free_stack[i] = (uint16_t)rev;
  }
  pool->free_top = (uint16_t)page_count;
  return 0;
}

static inline bool zcrudp_page_extent_valid(const zcrudp_page_pool_s *pool,
                                            zcrudp_page_extent_s extent) {
  if (!pool || pool->page_count == 0U ||
      pool->page_count > ZCRUDP_PAGE_POOL_PAGES ||
      extent.page_id >= pool->page_count) {
    return false;
  }
  const zcrudp_page_desc_s *d = &pool->descs[extent.page_id];
  if (!d->allocated || d->release_pending || d->gen == 0U ||
      d->gen != extent.gen) {
    return false;
  }
  if (extent.len == 0U) {
    return false;
  }
  if ((uint32_t)extent.offset + (uint32_t)extent.len > ZCRUDP_PAGE_SIZE) {
    return false;
  }
  return true;
}

static inline int zcrudp_page_alloc(zcrudp_page_pool_s *pool, uint16_t len,
                                    zcrudp_page_extent_s *out_extent) {
  if (!pool || pool->page_count == 0U ||
      pool->page_count > ZCRUDP_PAGE_POOL_PAGES || !out_extent || len == 0U ||
      len > ZCRUDP_PAGE_SIZE) {
    return -1;
  }
  if (pool->free_top == 0U) {
    return -3;
  }
  if (pool->free_top > pool->page_count) {
    return -1;
  }
  uint16_t id = pool->free_stack[--pool->free_top];
  if (id >= pool->page_count) {
    return -1;
  }
  zcrudp_page_desc_s *d = &pool->descs[id];
  if (d->gen == 0U) {
    d->gen = 1U;
  }
  d->allocated = 1U;
  d->release_pending = 0U;
  d->proto_refs = 1U;
  d->io_refs = 0U;
  *out_extent = (zcrudp_page_extent_s){
      .page_id = id,
      .offset = 0U,
      .len = len,
      .gen = d->gen,
      ._reserved = 0U,
  };
  return 0;
}

static inline int zcrudp_page_subextent(const zcrudp_page_pool_s *pool,
                                        zcrudp_page_extent_s parent,
                                        uint16_t sub_offset, uint16_t sub_len,
                                        zcrudp_page_extent_s *out_sub) {
  if (!out_sub || !zcrudp_page_extent_valid(pool, parent) || sub_len == 0U) {
    return -1;
  }
  if ((uint32_t)sub_offset + (uint32_t)sub_len > (uint32_t)parent.len) {
    return -1;
  }
  *out_sub = (zcrudp_page_extent_s){
      .page_id = parent.page_id,
      .offset = (uint16_t)(parent.offset + sub_offset),
      .len = sub_len,
      .gen = parent.gen,
      ._reserved = 0U,
  };
  return 0;
}

static inline int zcrudp_page_retain_proto(zcrudp_page_pool_s *pool,
                                           zcrudp_page_extent_s extent) {
  if (!zcrudp_page_extent_valid(pool, extent)) {
    return -1;
  }
  zcrudp_page_desc_s *d = &pool->descs[extent.page_id];
  if (d->proto_refs == UINT16_MAX) {
    return -3;
  }
  d->proto_refs++;
  return 0;
}

static inline int zcrudp_page_release_proto(zcrudp_page_pool_s *pool,
                                            zcrudp_page_extent_s extent) {
  if (!zcrudp_page_extent_valid(pool, extent)) {
    return -1;
  }
  zcrudp_page_desc_s *d = &pool->descs[extent.page_id];
  if (d->proto_refs == 0U) {
    return -1;
  }
  d->proto_refs--;
  zcrudp_maybe_enqueue_page_release(pool, extent.page_id);
  return 0;
}

static inline int zcrudp_page_retain_io(zcrudp_page_pool_s *pool,
                                        zcrudp_page_extent_s extent) {
  if (!zcrudp_page_extent_valid(pool, extent)) {
    return -1;
  }
  zcrudp_page_desc_s *d = &pool->descs[extent.page_id];
  if (d->io_refs == UINT16_MAX) {
    return -3;
  }
  d->io_refs++;
  return 0;
}

static inline int zcrudp_page_release_io(zcrudp_page_pool_s *pool,
                                         zcrudp_page_extent_s extent) {
  if (!zcrudp_page_extent_valid(pool, extent)) {
    return -1;
  }
  zcrudp_page_desc_s *d = &pool->descs[extent.page_id];
  if (d->io_refs == 0U) {
    return -1;
  }
  d->io_refs--;
  zcrudp_maybe_enqueue_page_release(pool, extent.page_id);
  return 0;
}

static inline size_t zcrudp_page_pool_drain_releases(zcrudp_page_pool_s *pool,
                                                     uint16_t *out_page_ids,
                                                     size_t max_ids) {
  if (!pool) {
    return 0U;
  }
  size_t drained = 0U;
  while (pool->release_count > 0U && (!out_page_ids || drained < max_ids)) {
    uint16_t id = pool->release_queue[pool->release_head];
    pool->release_head =
        (uint16_t)((pool->release_head + 1U) % ZCRUDP_PAGE_POOL_PAGES);
    pool->release_count--;

    if (id < pool->page_count) {
      zcrudp_page_desc_s *d = &pool->descs[id];
      d->allocated = 0U;
      d->release_pending = 0U;
      d->gen = (uint16_t)(d->gen + 1U);
      if (d->gen == 0U) {
        d->gen = 1U;
      }
      if (pool->free_top < pool->page_count) {
        pool->free_stack[pool->free_top++] = id;
      }
    }
    if (out_page_ids) {
      out_page_ids[drained] = id;
    }
    drained++;
  }
  return drained;
}

static inline bool zcrudp_page_pool_check_invariants(const zcrudp_page_pool_s *pool) {
  if (!pool || pool->page_count == 0U ||
      pool->page_count > ZCRUDP_PAGE_POOL_PAGES) {
    return false;
  }
  if ((size_t)pool->free_top > pool->page_count ||
      (size_t)pool->release_count > pool->page_count) {
    return false;
  }
  if (pool->release_head >= ZCRUDP_PAGE_POOL_PAGES ||
      pool->release_tail >= ZCRUDP_PAGE_POOL_PAGES) {
    return false;
  }
  if (((size_t)pool->release_head + (size_t)pool->release_count) %
          ZCRUDP_PAGE_POOL_PAGES !=
      (size_t)pool->release_tail) {
    return false;
  }

  uint8_t in_free[ZCRUDP_PAGE_POOL_PAGES] = {0};
  uint8_t in_rel[ZCRUDP_PAGE_POOL_PAGES] = {0};

  for (uint16_t i = 0U; i < pool->free_top; ++i) {
    uint16_t id = pool->free_stack[i];
    if (id >= pool->page_count || in_free[id] != 0U) {
      return false;
    }
    in_free[id] = 1U;
  }

  for (uint16_t k = 0U; k < pool->release_count; ++k) {
    size_t idx = ((size_t)pool->release_head + (size_t)k) %
                 ZCRUDP_PAGE_POOL_PAGES;
    uint16_t id = pool->release_queue[idx];
    if (id >= pool->page_count || in_rel[id] != 0U) {
      return false;
    }
    in_rel[id] = 1U;
  }

  size_t live_count = 0U;
  for (size_t id = 0U; id < pool->page_count; ++id) {
    const zcrudp_page_desc_s *d = &pool->descs[id];
    if (d->gen == 0U) {
      return false;
    }
    bool f = (in_free[id] != 0U);
    bool r = (in_rel[id] != 0U);
    if (f && r) {
      return false;
    }
    if (f) {
      if (d->allocated != 0U || d->release_pending != 0U ||
          d->proto_refs != 0U || d->io_refs != 0U) {
        return false;
      }
    } else if (r) {
      if (d->allocated == 0U || d->release_pending == 0U ||
          d->proto_refs != 0U || d->io_refs != 0U) {
        return false;
      }
    } else {
      if (d->allocated == 0U || d->release_pending != 0U) {
        return false;
      }
      live_count++;
    }
    if ((d->proto_refs > 0U || d->io_refs > 0U) &&
        (d->allocated == 0U || d->release_pending != 0U || f || r)) {
      return false;
    }
  }

  return (live_count + (size_t)pool->free_top + (size_t)pool->release_count) ==
         pool->page_count;
}

/* =========================================================================
 * AEAD-Before-Mutation & 2048-Packet Sliding Anti-Replay Guard
 * ========================================================================= */

static inline int zcrudp_aead_guard_init(zcrudp_aead_rx_guard_s *g,
                                         uint64_t session_id) {
  if (!g) {
    return -1;
  }
  memset(g, 0, sizeof(*g));
  g->session_id = session_id;
  g->initialized = 1U;
  return 0;
}

static inline int zcrudp_aead_open_before_mutate(zcrudp_aead_rx_guard_s *g,
                                                 uint64_t pkt_seq,
                                                 bool aead_tag_ok,
                                                 bool pass1_valid) {
  if (!g || g->initialized == 0U) {
    return -1;
  }

  /* 1. Read-only anti-replay pre-check (zero mutation). */
  if (g->rx_initialized != 0U && pkt_seq <= g->rx_highest_nonce) {
    uint64_t diff = g->rx_highest_nonce - pkt_seq;
    if (diff >= ZCRUDP_REPLAY_WINDOW) {
      return -5;
    }
    uint32_t w = (uint32_t)((pkt_seq >> 6) & (ZCRUDP_REPLAY_WORDS - 1U));
    uint32_t b = (uint32_t)(pkt_seq & 63U);
    if ((g->rx_replay_bitmap[w] >> b) & UINT64_C(1)) {
      return -5;
    }
  }

  /* 2. AEAD tag verification before mutating replay state. */
  if (!aead_tag_ok) {
    return -5;
  }

  /* 3. Pass-1 structural validation before mutating replay state. */
  if (!pass1_valid) {
    return -1;
  }

  /* 4. Commit 2048-packet sliding anti-replay window. */
  uint32_t cur_w = (uint32_t)((pkt_seq >> 6) & (ZCRUDP_REPLAY_WORDS - 1U));
  uint32_t cur_b = (uint32_t)(pkt_seq & 63U);
  if (g->rx_initialized == 0U) {
    g->rx_initialized = 1U;
    g->rx_highest_nonce = pkt_seq;
    memset(g->rx_replay_bitmap, 0, sizeof(g->rx_replay_bitmap));
    g->rx_replay_bitmap[cur_w] = (UINT64_C(1) << cur_b);
  } else if (pkt_seq > g->rx_highest_nonce) {
    uint64_t shift = pkt_seq - g->rx_highest_nonce;
    if (shift >= ZCRUDP_REPLAY_WINDOW) {
      memset(g->rx_replay_bitmap, 0, sizeof(g->rx_replay_bitmap));
    } else {
      for (uint64_t s = g->rx_highest_nonce + 1ULL; s < pkt_seq; ++s) {
        uint32_t w = (uint32_t)((s >> 6) & (ZCRUDP_REPLAY_WORDS - 1U));
        uint32_t b = (uint32_t)(s & 63U);
        g->rx_replay_bitmap[w] &= ~(UINT64_C(1) << b);
      }
    }
    g->rx_replay_bitmap[cur_w] |= (UINT64_C(1) << cur_b);
    g->rx_highest_nonce = pkt_seq;
  } else {
    g->rx_replay_bitmap[cur_w] |= (UINT64_C(1) << cur_b);
  }
  return 0;
}

#ifdef __cplusplus
}
#endif

#endif /* ZCRUDP_DMA_WRAP_H */
