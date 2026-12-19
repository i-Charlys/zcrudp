"""Noise-free in-process benchmark: ZC (`bench/rudp_codec_zc.zc`) vs native C11 (`src/codec.c`).

Measures the hot loop directly via `clock_gettime(CLOCK_MONOTONIC)` (no fork/exec noise)
over 20,000,000 round-trips across both SSE2 (`-O3 -flto`) and AVX2 (`-O3 -flto -mavx2`).
"""

from __future__ import annotations

import json
from pathlib import Path
import statistics
import subprocess
import tempfile

REPO = Path(__file__).resolve().parent.parent
ZC_ROOT = REPO.parent / "ZC"
ZC_BIN = ZC_ROOT / "bin" / "zc"
ZC_SRC = REPO / "bench" / "rudp_codec_zc.zc"
C_CODEC = REPO / "src" / "codec.c"

_DRIVER = r"""
#define _POSIX_C_SOURCE 199309L
#include <stdint.h>
#include <stdio.h>
#include <time.h>
extern uint32_t BENCH_FN(uint32_t iters);
static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}
int main(void) {
    const uint32_t ITERS = 20000000u;
    volatile uint32_t sink = BENCH_FN(200000u);
    uint64_t t0 = now_ns();
    sink = BENCH_FN(ITERS);
    uint64_t t1 = now_ns();
    printf("ms=%.3f ns=%.3f chk=%u\n", (double)(t1 - t0) / 1e6, (double)(t1 - t0) / (double)ITERS, (unsigned)sink);
    return 0;
}
"""

_C11_LIB = r"""
#include "rudp_codec.h"
uint32_t c11_bench_codec(uint32_t iters) {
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
"""


def _measure(exe: Path, runs: int = 15) -> tuple[float, float, str]:
    vals = []
    chk = ""
    for _ in range(runs):
        out = subprocess.check_output([str(exe)], text=True).strip()
        parts = out.split()
        vals.append(float(parts[0].split("=")[1]))
        chk = parts[2]
    return statistics.median(vals), min(vals), chk


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="zcrudp_zc_bench_") as td:
        t = Path(td)
        insp = subprocess.run(
            [str(ZC_BIN), "inspect-fn", str(ZC_SRC), "bench_codec", "--json"],
            capture_output=True,
            text=True,
            check=True,
        )
        info = json.loads(insp.stdout)
        print(f"ZC oracle bench_codec: c_symbol={info['c_symbol']} env_elided={info['env_elided']} uses_raw={info['uses_raw']}")

        zc_c = t / "zc_codec.c"
        subprocess.run([str(ZC_BIN), str(ZC_SRC), "--emit-c", str(zc_c)], check=True)
        txt = zc_c.read_text(encoding="utf-8")
        txt = txt[:txt.find("int main(")].replace(
            "static inline uint32_t zc_fn_bench_codec", "uint32_t zc_fn_bench_codec"
        )
        zc_c.write_text(txt, encoding="utf-8")

        (t / "c_lib.c").write_text(_C11_LIB, encoding="utf-8")
        (t / "drv_zc.c").write_text(_DRIVER.replace("BENCH_FN", "zc_fn_bench_codec"), encoding="utf-8")
        (t / "drv_c.c").write_text(_DRIVER.replace("BENCH_FN", "c11_bench_codec"), encoding="utf-8")

        for label, extra in [("SSE2 (-O3 -flto)", []), ("AVX2 (-O3 -flto -mavx2)", ["-mavx2"])]:
            zc_exe = t / "b_zc"
            c_exe = t / "b_c11"
            subprocess.run(
                ["clang", "-std=c11", "-O3", "-flto", *extra, "-I", str(ZC_ROOT / "csrc"), str(t / "drv_zc.c"), str(zc_c), "-o", str(zc_exe)],
                check=True,
            )
            subprocess.run(
                ["clang", "-std=c11", "-O3", "-flto", *extra, "-I", str(REPO / "include"), str(t / "drv_c.c"), str(t / "c_lib.c"), str(C_CODEC), "-o", str(c_exe)],
                check=True,
            )
            z_med, z_min, z_chk = _measure(zc_exe)
            c_med, c_min, c_chk = _measure(c_exe)
            assert z_chk == c_chk, f"checksum mismatch: {z_chk} vs {c_chk}"
            speedup = c_med / z_med
            print(f"=== {label} (20,000,000 iters, median of 15 runs, {z_chk}) ===")
            print(f"  ZC   : median={z_med:>6.3f} ms (min={z_min:>6.3f} ms)")
            print(f"  C11  : median={c_med:>6.3f} ms (min={c_min:>6.3f} ms)")
            print(f"  gain : C11/ZC = {speedup:.2f}x")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
