#!/usr/bin/env python3
"""Offline wall-crossing (J_2-style) threshold calibration for zcrudp sliding-window FEC.

Models the exact integer EWMA loss detector, parity interval mapping, Cauchy GF(2^8)
encoding, and bounded Gaussian-elimination decoder from ``zcrudp/src/nextgen.c``
(``rudp_sliding_fec_*``) across synthetic Gilbert-Elliott burst-loss channel traces.

Pure Python standard library only (zero third-party dependencies).
"""

from __future__ import annotations

import argparse
import math
import random
from dataclasses import dataclass
from typing import Dict, List, Sequence, Tuple


DEFAULT_REGIMES: Tuple[Tuple[float, float], ...] = (
    (0.01, 1.0),
    (0.03, 2.0),
    (0.05, 3.0),
    (0.10, 4.0),
)

BASELINE_THRESHOLDS: Tuple[int, int, int] = (10, 40, 120)


# ---------------------------------------------------------------------------
# Exact GF(2^8) and Cauchy coefficient helpers matching zcrudp/src/nextgen.c
# ---------------------------------------------------------------------------

def _gf256_mul_uncached(a: int, b: int) -> int:
    p = 0
    for _ in range(8):
        if b & 1:
            p ^= a
        hi = a & 0x80
        a = (a << 1) & 0xFF
        if hi:
            a ^= 0x1D
        b >>= 1
    return p


def _gf256_inv_uncached(a: int) -> int:
    if a <= 1:
        return a
    acc = 1
    p = a
    for _ in range(1, 8):
        p = _gf256_mul_uncached(p, p)
        acc = _gf256_mul_uncached(acc, p)
    return acc


_GF256_INV: Tuple[int, ...] = tuple(_gf256_inv_uncached(a) for a in range(256))
_GF256_MUL: Tuple[Tuple[int, ...], ...] = tuple(
    tuple(_gf256_mul_uncached(a, b) for b in range(256)) for a in range(256)
)


def _build_cauchy_table() -> Tuple[Tuple[int, ...], ...]:
    table: List[Tuple[int, ...]] = []
    for rx in range(128):
        row = tuple(_GF256_INV[rx ^ (0x80 | sx)] for sx in range(128))
        table.append(row)
    return tuple(table)


_CAUCHY_TABLE = _build_cauchy_table()


def cauchy_coeff(repair_seq: int, src_seq: int) -> int:
    return _CAUCHY_TABLE[repair_seq & 0x7F][src_seq & 0x7F]


def fec_seq_after(a: int, b: int) -> bool:
    diff = (a - b) & 0xFFFF
    return 0 < diff < 0x8000


# ---------------------------------------------------------------------------
# Gilbert-Elliott burst-loss trace generation (Common Random Numbers)
# ---------------------------------------------------------------------------

@dataclass(frozen=True)
class ChannelTrace:
    p_loss: float
    burst_len: float
    src_lost: Tuple[bool, ...]
    rep_lost: Tuple[bool, ...]
    ewma_permille: Tuple[int, ...]
    raw_lost_count: int


def generate_gilbert_elliott_trace(
    p_loss: float,
    burst_len: float,
    num_packets: int,
    seed: int,
) -> ChannelTrace:
    """Generate deterministic Gilbert-Elliott source and coupled repair loss traces.

    Uses a 2-state Markov chain (G: 0% loss, B: 100% loss) with mean burst length
    L_B = 1 / r and steady-state loss p_loss = p / (p + r).
    ``rep_lost[i]`` is sampled via a separate RNG draw from one GE transition out of
    the channel state at packet ``i`` so source traces remain invariant across
    threshold candidates (strict Common Random Numbers).
    """
    rng_src = random.Random(seed)
    rng_rep = random.Random(seed ^ 0x9E3779B97F4A7C15)

    r = 1.0 / burst_len  # P(B -> G)
    if p_loss <= 0.0:
        p = 0.0
    elif p_loss >= 1.0:
        p = 1.0
    else:
        p = (p_loss * r) / (1.0 - p_loss)
        if p > 1.0:
            p = 1.0

    # Initialize in stationary distribution
    in_bad = rng_src.random() < p_loss
    src_lost_list: List[bool] = [False] * num_packets
    rep_lost_list: List[bool] = [False] * num_packets
    ewma_list: List[int] = [0] * num_packets

    loss_permille = 0
    raw_lost = 0

    for i in range(num_packets):
        src_lost_list[i] = in_bad
        if in_bad:
            raw_lost += 1

        # Coupled 1-step repair channel draw from current state
        if in_bad:
            rep_lost_list[i] = rng_rep.random() >= r
        else:
            rep_lost_list[i] = rng_rep.random() < p

        # Exact nextgen.c rudp_sliding_fec_update_loss EWMA
        sample = 1000 if in_bad else 0
        loss_permille = (loss_permille * 7 + sample) // 8
        ewma_list[i] = loss_permille

        # Advance main Gilbert-Elliott state
        if in_bad:
            if rng_src.random() < r:
                in_bad = False
        else:
            if rng_src.random() < p:
                in_bad = True

    return ChannelTrace(
        p_loss=p_loss,
        burst_len=burst_len,
        src_lost=tuple(src_lost_list),
        rep_lost=tuple(rep_lost_list),
        ewma_permille=tuple(ewma_list),
        raw_lost_count=raw_lost,
    )


# ---------------------------------------------------------------------------
# Exact sliding-window FEC encode + GF(2^8) RX solver matching nextgen.c
# ---------------------------------------------------------------------------

def _solve_pending_eqs(
    pending_eqs: List[List[int] | None],
    present: List[bool],
    rx_seqs: List[int],
    max_seq: int,
    has_seq: bool,
    mod: int,
    max_eqs: int,
    max_cols: int,
    src_lost: Tuple[bool, ...],
) -> Tuple[int, int]:
    """Port of ``fec_rx_solve_pending`` from ``zcrudp/src/nextgen.c``.

    Tracks presence/recovery of sequence numbers over GF(2^8) Cauchy equations.
    Returns ``(recovered_lost_count, updated_max_seq)``.
    """
    recovered_lost = 0
    progress = True
    n_src = len(src_lost)

    while progress:
        progress = False
        col_seqs: List[int] = []
        col_map: Dict[int, int] = {}
        mat: List[List[int]] = []
        num_rows = 0

        for e in range(max_eqs):
            eq = pending_eqs[e]
            if eq is None:
                continue
            base_seq, span = eq[0], eq[1]
            if has_seq and fec_seq_after(max_seq, base_seq) and ((max_seq - base_seq) & 0xFFFF) >= mod:
                pending_eqs[e] = None
                continue

            repair_seq = (base_seq + span - 1) & 0xFFFF
            missing = 0
            miss_seq = 0
            miss_seqs: List[int] = []

            for k in range(span):
                seq = (base_seq + k) & 0xFFFF
                idx = seq % mod
                if present[idx] and rx_seqs[idx] == seq:
                    continue
                missing += 1
                miss_seq = seq
                miss_seqs.append(seq)

            if missing == 0:
                pending_eqs[e] = None
                continue

            if missing == 1:
                idx = miss_seq % mod
                if not (present[idx] and rx_seqs[idx] == miss_seq):
                    rx_seqs[idx] = miss_seq
                    present[idx] = True
                    if fec_seq_after(miss_seq, max_seq):
                        max_seq = miss_seq
                    if miss_seq < n_src and src_lost[miss_seq]:
                        recovered_lost += 1
                pending_eqs[e] = None
                progress = True
                continue

            if num_rows < max_eqs:
                row_entries: List[Tuple[int, int]] = []
                overflow = False
                for seq in miss_seqs:
                    col_idx = col_map.get(seq, -1)
                    if col_idx < 0:
                        if len(col_seqs) >= max_cols:
                            overflow = True
                            break
                        col_idx = len(col_seqs)
                        col_seqs.append(seq)
                        col_map[seq] = col_idx
                    row_entries.append((col_idx, cauchy_coeff(repair_seq, seq)))
                if not overflow:
                    row = [0] * max_cols
                    for col_idx, coeff in row_entries:
                        row[col_idx] = coeff
                    mat.append(row)
                    num_rows += 1

        if progress or num_rows < 2 or not col_seqs:
            continue

        num_cols = len(col_seqs)
        # Bounded RREF Gaussian elimination over GF(2^8)
        piv_row = 0
        for c in range(num_cols):
            if piv_row >= num_rows:
                break
            sel = num_rows
            for r in range(piv_row, num_rows):
                if mat[r][c] != 0:
                    sel = r
                    break
            if sel == num_rows:
                continue
            if sel != piv_row:
                mat[piv_row], mat[sel] = mat[sel], mat[piv_row]
            inv_piv = _GF256_INV[mat[piv_row][c]]
            piv_vec = mat[piv_row]
            mul_row = _GF256_MUL[inv_piv]
            for j in range(num_cols):
                piv_vec[j] = mul_row[piv_vec[j]]
            for r in range(num_rows):
                if r != piv_row and mat[r][c] != 0:
                    factor = mat[r][c]
                    mul_f = _GF256_MUL[factor]
                    target_row = mat[r]
                    for j in range(num_cols):
                        target_row[j] ^= mul_f[piv_vec[j]]
            piv_row += 1

        for r in range(num_rows):
            nz = 0
            nz_col = 0
            row_r = mat[r]
            for c in range(num_cols):
                if row_r[c] != 0:
                    nz += 1
                    nz_col = c
                    if nz > 1:
                        break
            if nz == 1:
                rec_seq = col_seqs[nz_col]
                idx = rec_seq % mod
                if not (present[idx] and rx_seqs[idx] == rec_seq):
                    rx_seqs[idx] = rec_seq
                    present[idx] = True
                    if fec_seq_after(rec_seq, max_seq):
                        max_seq = rec_seq
                    if rec_seq < n_src and src_lost[rec_seq]:
                        recovered_lost += 1
                progress = True

    return recovered_lost, max_seq


@dataclass(frozen=True)
class EvalResult:
    raw_lost: int
    recovered: int
    unrecovered: int
    repairs_sent: int
    num_packets: int
    unrecovered_loss: float
    fec_overhead: float
    recovery_rate: float
    objective: float


def simulate_trace(
    trace: ChannelTrace,
    thresholds: Tuple[int, int, int],
    window_w: int,
    beta: float,
) -> EvalResult:
    """Simulate ``rudp_sliding_fec_*`` over a single pre-generated channel trace."""
    t1, t2, t3 = thresholds
    interval_6 = 6 if window_w > 6 else window_w
    interval_4 = 4 if window_w > 4 else window_w
    interval_2 = 2

    max_w = window_w if window_w >= 8 else 8
    mod = max_w * 2
    max_eqs = max_w
    max_cols = 16 if window_w <= 8 else max_w * 2

    present = [False] * mod
    rx_seqs = [0] * mod
    pending_eqs: List[List[int] | None] = [None] * max_eqs
    eq_cursor = 0
    has_seq = False
    max_seq = 0

    since_last_repair = 0
    parity_interval = window_w
    repairs_sent = 0
    recovered_lost = 0

    src_lost = trace.src_lost
    rep_lost = trace.rep_lost
    ewma_permille = trace.ewma_permille
    n = len(src_lost)

    for seq in range(n):
        # 1. TX encodes packet `seq` using current `parity_interval`
        since_last_repair += 1
        emitted_repair = False
        repair_base = 0
        repair_span = 0
        if since_last_repair >= parity_interval:
            span = seq + 1 if (seq + 1) < window_w else window_w
            if span >= 2:
                since_last_repair = 0
                repairs_sent += 1
                emitted_repair = True
                repair_base = (seq - span + 1) & 0xFFFF
                repair_span = span

        # 2. Source packet delivery to RX
        if not src_lost[seq]:
            if not has_seq:
                max_seq = seq
                has_seq = True
            else:
                if fec_seq_after(seq, max_seq):
                    max_seq = seq
            idx = seq % mod
            rx_seqs[idx] = seq
            present[idx] = True

        # 3. Repair packet delivery to RX
        if emitted_repair and not rep_lost[seq]:
            missing = 0
            miss_seq = 0
            for k in range(repair_span):
                s = (repair_base + k) & 0xFFFF
                idx = s % mod
                if not (present[idx] and rx_seqs[idx] == s):
                    missing += 1
                    miss_seq = s
            if missing == 1:
                idx = miss_seq % mod
                if not (present[idx] and rx_seqs[idx] == miss_seq):
                    rx_seqs[idx] = miss_seq
                    present[idx] = True
                    if not has_seq:
                        max_seq = miss_seq
                        has_seq = True
                    elif fec_seq_after(miss_seq, max_seq):
                        max_seq = miss_seq
                    if miss_seq < n and src_lost[miss_seq]:
                        recovered_lost += 1
                if any(eq is not None for eq in pending_eqs):
                    rec_delta, max_seq = _solve_pending_eqs(
                        pending_eqs, present, rx_seqs, max_seq, has_seq,
                        mod, max_eqs, max_cols, src_lost,
                    )
                    recovered_lost += rec_delta
            elif missing >= 2:
                pending_eqs[eq_cursor] = [repair_base, repair_span]
                eq_cursor = (eq_cursor + 1) % max_eqs
                rec_delta, max_seq = _solve_pending_eqs(
                    pending_eqs, present, rx_seqs, max_seq, has_seq,
                    mod, max_eqs, max_cols, src_lost,
                )
                recovered_lost += rec_delta

        # 4. Feedback updates EWMA threshold decision for next packet
        lp = ewma_permille[seq]
        if lp >= t3:
            parity_interval = interval_2
        elif lp >= t2:
            parity_interval = interval_4
        elif lp >= t1:
            parity_interval = interval_6
        else:
            parity_interval = window_w

    raw_lost = trace.raw_lost_count
    unrecovered = raw_lost - recovered_lost
    unrec_rate = unrecovered / n
    overhead_rate = repairs_sent / n
    rec_rate = (recovered_lost / raw_lost) if raw_lost > 0 else 1.0
    obj = unrec_rate + beta * overhead_rate

    return EvalResult(
        raw_lost=raw_lost,
        recovered=recovered_lost,
        unrecovered=unrecovered,
        repairs_sent=repairs_sent,
        num_packets=n,
        unrecovered_loss=unrec_rate,
        fec_overhead=overhead_rate,
        recovery_rate=rec_rate,
        objective=obj,
    )


# ---------------------------------------------------------------------------
# Deterministic offline wall-crossing (J_2-style) threshold calibration
# ---------------------------------------------------------------------------

def calibrate_thresholds_j2(
    traces: Sequence[ChannelTrace],
    window_w: int,
    beta: float,
    baseline: Tuple[int, int, int] = BASELINE_THRESHOLDS,
) -> Tuple[Tuple[int, int, int], float, int]:
    """Calibrate (t1, t2, t3) permille via offline wall-crossing (J_2-style) search.

    Because ``ewma_permille`` is integer-valued in [0, 1000] and independent of the
    thresholds, the objective ``J(t1, t2, t3)`` only jumps when a threshold crosses
    an observed EWMA state boundary ("wall").  We extract active EWMA quantiles/levels
    from the traces, evaluate a structured multi-start grid, and perform coordinate-wise
    wall-crossing sweeps plus +-1 permille boundary refinement to convergence.
    """
    cache: Dict[Tuple[int, int, int], float] = {}

    def eval_obj(th: Tuple[int, int, int]) -> float:
        if th in cache:
            return cache[th]
        total = 0.0
        for tr in traces:
            total += simulate_trace(tr, th, window_w, beta).objective
        score = total / len(traces)
        cache[th] = score
        return score

    # Collect active EWMA boundaries observed across all regimes
    observed = sorted({lp for tr in traces for lp in tr.ewma_permille if lp <= 400})
    coarse_levels = [
        0, 5, 10, 15, 20, 30, 40, 50, 60, 75, 90, 110, 130, 150, 175, 200, 250, 300,
    ]
    if observed:
        step = max(1, len(observed) // 16)
        for idx in range(0, len(observed), step):
            coarse_levels.append(observed[idx])
    coarse_levels = sorted({v for v in coarse_levels if 0 <= v <= 400})

    best_th = baseline
    best_score = eval_obj(best_th)

    # Multi-start structured sweep on a compact wall-crossing grid
    anchor_levels = [0, 15, 40, 80, 140, 220]
    starts: List[Tuple[int, int, int]] = [baseline]
    for a in anchor_levels:
        for b in anchor_levels:
            if b < a:
                continue
            for c in anchor_levels:
                if c < b:
                    continue
                starts.append((a, b, c))

    # Evaluate starts and take top 2 distinct seeds + baseline for wall-crossing refinement
    ranked: List[Tuple[float, Tuple[int, int, int]]] = []
    for s in starts:
        ranked.append((eval_obj(s), s))
    ranked.sort(key=lambda item: item[0])

    seeds = [ranked[0][1]]
    for _, s in ranked[1:]:
        if all(
            abs(s[0] - x[0]) + abs(s[1] - x[1]) + abs(s[2] - x[2]) >= 30
            for x in seeds
        ):
            seeds.append(s)
        if len(seeds) >= 2:
            break
    if baseline not in seeds:
        seeds.append(baseline)

    # Coordinate-wise wall-crossing sweep + +-1 permille boundary refinement
    for seed_th in seeds:
        cur = seed_th
        cur_score = eval_obj(cur)

        # Stage A: broad coordinate-wise wall sweep over coarse_levels
        improved = True
        while improved:
            improved = False
            for dim in range(3):
                lo = 0 if dim == 0 else cur[dim - 1]
                hi = 500 if dim == 2 else cur[dim + 1]
                for cand_val in coarse_levels:
                    if cand_val < lo or cand_val > hi:
                        continue
                    nxt = list(cur)
                    nxt[dim] = cand_val
                    nxt_th = (nxt[0], nxt[1], nxt[2])
                    sc = eval_obj(nxt_th)
                    if sc + 1e-12 < cur_score:
                        cur = nxt_th
                        cur_score = sc
                        improved = True

        # Stage B: exact integer wall-crossing refinement (+-8 around each wall)
        improved = True
        while improved:
            improved = False
            for dim in range(3):
                lo = 0 if dim == 0 else cur[dim - 1]
                hi = 500 if dim == 2 else cur[dim + 1]
                center = cur[dim]
                span_lo = max(lo, center - 8)
                span_hi = min(hi, center + 8)
                for cand_val in range(span_lo, span_hi + 1):
                    nxt = list(cur)
                    nxt[dim] = cand_val
                    nxt_th = (nxt[0], nxt[1], nxt[2])
                    sc = eval_obj(nxt_th)
                    if sc + 1e-12 < cur_score:
                        cur = nxt_th
                        cur_score = sc
                        improved = True

        if cur_score + 1e-12 < best_score:
            best_th = cur
            best_score = cur_score

    return best_th, best_score, len(cache)


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Offline J_2 wall-crossing FEC threshold calibration for zcrudp::nextgen"
    )
    parser.add_argument(
        "--packets",
        type=int,
        default=50000,
        help="Packets per Gilbert-Elliott channel regime (default: 50000)",
    )
    parser.add_argument(
        "--window-w",
        type=int,
        default=8,
        help="Sliding FEC window W (default: 8, matching RUDP_SLIDING_FEC_MAX_W)",
    )
    parser.add_argument(
        "--beta",
        type=float,
        default=0.10,
        help="Bandwidth-overhead penalty weight beta in E[loss] + beta * E[overhead] (default: 0.10)",
    )
    parser.add_argument(
        "--seed",
        type=int,
        default=20261130,
        help="Deterministic base PRNG seed (default: 20261130)",
    )
    return parser.parse_args()


def main() -> None:
    args = parse_args()
    if args.window_w < 2:
        raise SystemExit("--window-w must be >= 2")
    if args.packets < 100:
        raise SystemExit("--packets must be >= 100")

    traces: List[ChannelTrace] = []
    for idx, (p_loss, burst_len) in enumerate(DEFAULT_REGIMES):
        traces.append(
            generate_gilbert_elliott_trace(
                p_loss=p_loss,
                burst_len=burst_len,
                num_packets=args.packets,
                seed=args.seed + idx * 1009,
            )
        )

    base_results = [
        simulate_trace(tr, BASELINE_THRESHOLDS, args.window_w, args.beta)
        for tr in traces
    ]
    base_mean_obj = sum(r.objective for r in base_results) / len(base_results)

    cal_th, cal_mean_obj, eval_count = calibrate_thresholds_j2(
        traces=traces,
        window_w=args.window_w,
        beta=args.beta,
        baseline=BASELINE_THRESHOLDS,
    )
    cal_results = [
        simulate_trace(tr, cal_th, args.window_w, args.beta)
        for tr in traces
    ]

    print("zcrudp Sliding-Window FEC Offline J_2 Wall-Crossing Calibration")
    print("=" * 78)
    print(
        f"Model      : nextgen.c EWMA (loss*7 + sample)//8, "
        f"intervals=[W={args.window_w}, 6, 4, 2]"
    )
    print(
        f"Channel    : Gilbert-Elliott, {args.packets:,} packets/regime, "
        f"seed={args.seed}, beta={args.beta:.3f}"
    )
    print(f"Baseline   : thresholds = {BASELINE_THRESHOLDS} permille")
    print(
        f"Calibrated : thresholds = {cal_th} permille "
        f"({eval_count} deterministic evaluations)"
    )
    print()

    header = (
        f"{'Regime (p, burst)':<18} | {'Profile':<10} | {'RawLoss%':>8} | "
        f"{'Unrec%':>7} | {'FEC_OH%':>7} | {'Recov%':>7} | {'Score J':>9}"
    )
    print(header)
    print("-" * len(header))

    for tr, br, cr in zip(traces, base_results, cal_results):
        label = f"({tr.p_loss:.2f}, {tr.burst_len:.0f})"
        raw_pct = 100.0 * tr.raw_lost_count / br.num_packets
        print(
            f"{label:<18} | {'Baseline':<10} | {raw_pct:8.3f} | "
            f"{100.0 * br.unrecovered_loss:7.3f} | {100.0 * br.fec_overhead:7.3f} | "
            f"{100.0 * br.recovery_rate:7.2f} | {br.objective:9.6f}"
        )
        print(
            f"{'':<18} | {'J2-Calib':<10} | {raw_pct:8.3f} | "
            f"{100.0 * cr.unrecovered_loss:7.3f} | {100.0 * cr.fec_overhead:7.3f} | "
            f"{100.0 * cr.recovery_rate:7.2f} | {cr.objective:9.6f}"
        )

    print("-" * len(header))
    base_unrec = 100.0 * sum(r.unrecovered_loss for r in base_results) / len(base_results)
    base_oh = 100.0 * sum(r.fec_overhead for r in base_results) / len(base_results)
    base_rec = 100.0 * sum(r.recovery_rate for r in base_results) / len(base_results)

    cal_unrec = 100.0 * sum(r.unrecovered_loss for r in cal_results) / len(cal_results)
    cal_oh = 100.0 * sum(r.fec_overhead for r in cal_results) / len(cal_results)
    cal_rec = 100.0 * sum(r.recovery_rate for r in cal_results) / len(cal_results)

    print(
        f"{'Mean (4 regimes)':<18} | {'Baseline':<10} | {'-':>8} | "
        f"{base_unrec:7.3f} | {base_oh:7.3f} | {base_rec:7.2f} | {base_mean_obj:9.6f}"
    )
    print(
        f"{'Mean (4 regimes)':<18} | {'J2-Calib':<10} | {'-':>8} | "
        f"{cal_unrec:7.3f} | {cal_oh:7.3f} | {cal_rec:7.2f} | {cal_mean_obj:9.6f}"
    )

    delta_obj = cal_mean_obj - base_mean_obj
    rel_pct = (100.0 * delta_obj / base_mean_obj) if base_mean_obj > 0 else 0.0
    print()
    print(
        f"Tradeoff summary: mean J changed from {base_mean_obj:.6f} to "
        f"{cal_mean_obj:.6f} ({delta_obj:+.6f}, {rel_pct:+.2f}%), "
        f"mean unrecovered loss {base_unrec:.3f}% -> {cal_unrec:.3f}%, "
        f"mean FEC overhead {base_oh:.3f}% -> {cal_oh:.3f}%."
    )


if __name__ == "__main__":
    main()
