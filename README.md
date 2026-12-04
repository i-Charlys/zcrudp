# zcrudp

A caller-owned, fixed-storage UDP message library in pure C.
zcrudp is a C11 library for reliable and unreliable UDP messaging, intended for
small game updates and embedded telemetry. It uses caller-owned buffers, with no
heap allocation or external dependencies. The application provides the clock,
socket and event loop.

## Why zcrudp?

An ordered reliable channel waits for a missing message before delivering later
messages on that channel. Separate channels let an unreliable update continue
while a reliable channel waits for retransmission.

The library provides:
- **Unreliable updates:** `rudp_session_send_unreliable()` emits an immediate datagram,
  while `rudp_session_queue_unreliable()` bundles multiple unreliable updates and reliable
  records into a single MTU-bounded datagram (`rudp_session_has_pending_work()` checks pending state).
  Older sequence numbers are discarded.
- **Reliable messages:** Each channel has its own TX window and bounded RX buffer.
  Ordered or zero-HoL reliable unordered delivery is attempted until the retry limit is
  reached; applications must handle disconnection and coordinate resets with their peers.
- **Caller-owned storage:** The core does not call `malloc`. A default four-channel
  session occupies 5,364 bytes on the tested ABI (1,340 bytes per channel), including
  storage reserved for channels configured as unreliable.
- **Phase 5 recovery, security & zero-copy I/O:** Includes 32-bit SACK + FACK 1-RTT
  multi-loss repair, RFC 8985 Tail-Loss Probe and RACK reorder timer, reliable
  unordered zero-HoL delivery, optional zero-RTT XOR K=2 FEC (`RUDP_CHANNEL_FLAG_FEC_K2`),
  constant-time RFC 8439 ChaCha20-Poly1305 AEAD envelope (`zcrudp::crypto` with 64-packet
  anti-replay and pluggable hardware/OS AEAD vtable), transactional scatter-gather TX
  (`rudp_session_build_iovec` / `rudp_session_prepare_iovec`), and kinematic dead-reckoning
  (`zcrudp::motion`).
- **Phase 6 & 7 bindings, fuzzing & `zcrudp::nextgen`:** Includes `tests/fuzz_rudp.c`,
  multi-language bindings under `bindings/` (C++, Python, Rust, Go, Node.js via `make bindings`),
  and `zcrudp::nextgen` (`include/rudp_nextgen.h`) providing a registered page pool with 12-byte
  generation-checked extents, 256-slot shared static metadata pool with per-channel quotas,
  SCReAM/L4S OWD micro-pacing, RFC 8681 sliding-window convolutional FEC, and multipath scheduling.

[Transport benchmarks](#transport-benchmarks-vs-enet-enet-zpl-and-kcp) ·
[Codec benchmarks](#codec-benchmarks) ·
[Interactive CLI demo](#interactive-loss-and-latency-demo)

## Key Features
**Try it in two terminals:**

```bash
make demo
./build/demo_loss server --loss 20 --latency 40
# In another terminal:
./build/demo_loss client --loss 20 --latency 40
```

Type `r 1234` for a reliable event, `u 5678` for a fresh update, or `stats` to see
loss and recovery. [Demo options](#interactive-loss-and-latency-demo) ·
[Measure it yourself](#codec-benchmarks) · [Compare throughput and latency](#transport-benchmarks-vs-enet-enet-zpl-and-kcp)

## Memory and wire format

There are two wire formats. The original single-context format is a 4-byte ACK
or an 8-byte frame (`rudp_header_s` + one 4-byte TFV). The session format is a
4-byte datagram header followed by zero or more 8-byte records. A record carries
a channel ID, flags, sequence number and TFV; a session is the local in-memory
state for all channels, not a network record. These formats require an explicit
choice by the application; do not infer one from UDP length alone.

`tx_buffer` stores reliable messages awaiting ACKs. A session channel's
`rx_buffer` stores reliable messages received ahead of a missing sequence until
they can be delivered in order. Unreliable records bypass both windows.

- **1,040 bytes per context; 5,364 bytes per four-channel session** on the measured
  host ABI with default settings (4,392 bytes with `ZCRUDP_EXTERNAL_RX_STORAGE=ON`).
  Run `make test` to inspect sizes on your target.
  Each default TX ring has 64 slots and holds 63 outstanding reliable messages.
  Sessions retain out-of-order reliable payloads in a fixed RX window or deliver
  reliable unordered channels immediately with zero head-of-line blocking.
- **4-byte ACK; 12-byte single-update datagram; 132 bytes for 16 data records.**
  These are UDP payload sizes, excluding UDP/IP and link-layer overhead (add 24 bytes
  when wrapped in `zcrudp::crypto` AEAD).
- **No heap calls, background threads or socket API in the core.** Integrate
  only the modules you need; call the protocol from your own loop.
  See [module targets, source lists and ownership](docs/MODULES.md).
- **Optional profiles, crypto & nextgen:** bounded multipart messages, compact4/rolling8 scalar
  telemetry, kinematic dead-reckoning, RFC 8439 ChaCha20-Poly1305 AEAD envelope, and the
  copy-avoiding/multipath next-gen extension (`rudp_nextgen.h`).
  Link `zcrudp::crypto`, `zcrudp::stream`, `zcrudp::scalar`, `zcrudp::motion` or `zcrudp::nextgen` when needed.
  Session priorities and recovery state remain in the core and its fixed session size.
  [Wire formats and tradeoffs](docs/PHASE4.md).

## Modular integration

Use `zcrudp::codec`, `zcrudp::reliability`, `zcrudp::session`, `zcrudp::io`,
`zcrudp::crypto`, `zcrudp::stream`, `zcrudp::scalar`, `zcrudp::motion` and `zcrudp::nextgen` independently.
`zcrudp::core` and `zcrudp::profiles` remain facade targets; the original public
headers remain available. The default memory layout and wire format are preserved.

An opt-in `ZCRUDP_EXTERNAL_RX_STORAGE=ON` build lets the caller attach reliable
RX storage only to channels that need it. This changes the ABI and must be used
consistently by the library and its consumers. See [module integration and the
migration notes](docs/MODULES.md), including direct compilation and binary-library
changes. Run `make test-modules test-external-rx` to validate module boundaries.

## Transport benchmarks vs ENet, ENet (zpl), and KCP

The comparative runner executes zcrudp, ENet (lsalzman), ENet-zpl (zpl-c), and KCP (default and fast profiles):
2,400 reliable ordered four-byte messages, nine scenarios, five seeds — **225 recorded runs**.

The [raw results](docs/bench/comparison/results.csv) preserve all five engines.
On the clean 250 ms ping path at 240 Hz, channel backoff inheritance suppresses
repeated cold-start timeouts so zcrudp emits 16.0 UDP payload bytes per message
(38,432 B total) versus 24.1 B/message for ENet (57,886 B).

A companion sensitivity sweep compares 100 ms and 300 ms initial retransmission
timeouts on the virtual 250 ms ping path: clean traffic goes from 16.01 to 16.00
UDP payload bytes per delivered message at unchanged 125 ms p99, while under 2%
loss p99 moves from 403 ms to 878 ms. The 100 ms profile remains the published
comparison; [the sensitivity data](docs/bench/comparison/rto-sensitivity.csv)
shows the tradeoff rather than replacing it.

These are **virtual-link transport measurements**: common delay/loss/jitter and
1 ms service cadence, not physical-NIC benchmarks. The no-loss saturation cases
show zcrudp matching ENet and ENet-zpl goodput at the common 63-message admission limit
while using 5x less host CPU per message (`63.1 ns` vs `317.4 ns` for ENet).
This is a matched in-flight-capacity result, not a measurement of each engine's
maximum throughput with its native/default window capacity.
In high-density saturation bursts, zcrudp aggregates records tightly to emit fewer
UDP-payload bytes (8.1 B vs 18.2 B per message).

With adaptive recovery, 63-slot extended SACK, FACK, TLP and RACK enabled, the median of the five per-run p99 values shows:
- **Saturated WAN with 2% loss (10 ms delay)**: 15 ms p99 for zcrudp, compared with 48 ms for ENet, 48 ms for ENet-zpl, and 107 ms for KCP-fast, at 56% lower UDP payload bytes than ENet.
- **5% loss (10 ms delay, 5 ms jitter)**: 51 ms for zcrudp, compared with 167 ms for ENet, 378 ms for ENet-zpl, and 69 ms for KCP-fast, with 23% fewer UDP payload bytes than ENet (47,556 B vs 62,096 B).
- **High jitter (20 ms delay, 2% loss, 40 ms jitter)**: 139 ms for zcrudp, ahead of KCP-fast (159 ms), ENet-zpl (203 ms), and ENet (338 ms).
- **Clean 250 ms ping (125 ms one-way)**: 125 ms p99 for zcrudp, ENet, and ENet-zpl, with zcrudp emitting 38,432 B (-34% vs ENet's 57,886 B).
- **High latency with loss (250 ms ping / 125 ms one-way, 2% loss, 10 ms jitter)**: 403 ms p99 for zcrudp (ahead of 673 ms for ENet-zpl, 803 ms for ENet, and 10,422 ms for KCP-fast) while emitting 54% fewer UDP payload bytes than ENet (22,712 B vs 49,664 B).

By packing per-slot timeout backoff into the upper nibble of `fast_retransmit`, Phase 5 reduces session RAM by 256 B relative to Phase 4 (5,364 B total) while improving tail latency and CPU efficiency.
These results depend on the workload and transport settings, including KCP's
selected profile. See [recovery settings and tradeoffs](docs/ADAPTIVE_RECOVERY.md).

[Raw CSV](docs/bench/comparison/results.csv) ·
[Methodology and exact settings](docs/bench/comparison/README.md)

```bash
make compare COMPARE_PYTHON='uv run --with matplotlib python'
make test-compare  # Small deterministic comparisons; no plotting package needed
```

Competitor sources are pinned and checksummed, downloaded only for this optional
target. The core still has no external dependency. Already have Matplotlib?
Run `make compare` directly with Python 3.12+.

## CMake integration

The Makefile remains available. CMake 3.21+ can build static (default) or shared
libraries, with no downloaded dependencies:

```bash
cmake -S . -B build/cmake -DCMAKE_BUILD_TYPE=Release -DZCRUDP_BUILD_TOOLS=ON
cmake --build build/cmake --parallel
ctest --test-dir build/cmake --output-on-failure
# Optional: cmake --install build/cmake --prefix /your/install/prefix
```

Embed with `add_subdirectory(path/to/zcrudp)` and link `zcrudp::core` or
`zcrudp::profiles`. Installed packages support `find_package(zcrudp CONFIG REQUIRED)`
with the same target names. Profiles link the core transitively. Tests default
to off when embedded; tools are always opt-in and currently require POSIX.

Options: `BUILD_SHARED_LIBS`, `ZCRUDP_BUILD_PROFILES`, `ZCRUDP_BUILD_TESTS`,
`ZCRUDP_BUILD_TOOLS`, `ZCRUDP_WARNINGS_AS_ERRORS`, and `ZCRUDP_SIMD`
(`AUTO|PORTABLE|AVX2|NEON|SCALAR`, or define `ZCRUDP_DISABLE_SIMD=1` to force
the scalar fallback). ABI settings
`ZCRUDP_WINDOW_SIZE` (default 64) and `ZCRUDP_MAX_CHANNELS` (default 4) propagate
to consumers through targets; do not override their corresponding C macros
independently. Non-default ABIs run the generic window tests, not the existing
default-specific suite. Assertions remain enabled in Release tests.

### Hardware-Agnostic SIMD & Cross-Architecture Targets

Configure SIMD backend selection explicitly via CMake (or disable vector paths
with `ZCRUDP_DISABLE_SIMD=1` for strict scalar verification):

```bash
cmake -S . -B build/cmake -DCMAKE_BUILD_TYPE=Release -DZCRUDP_SIMD=AUTO
# Alternatives: -DZCRUDP_SIMD=PORTABLE | AVX2 | NEON | SCALAR
# Preprocessor override: -DCMAKE_C_FLAGS="-DZCRUDP_DISABLE_SIMD=1"
```

The C11 core and profile sources (`codec.c`, `reliability.c`, `session.c`,
`session_rx.c`, `session_tx.c`, `rx.c`, `io.c`, `crypto.c`, `scalar.c`,
`motion.c`, `stream.c`) have zero OS headers and compile cleanly with strict
flags (`-std=c11 -O2 -Wall -Wextra -pedantic -Werror`) across `x86_64` and via
`zig cc` cross-compilation for `aarch64-linux-gnu`, `aarch64-macos`,
`aarch64-windows-gnu`, and `riscv64-linux-gnu`:

```bash
for target in aarch64-linux-gnu aarch64-macos aarch64-windows-gnu riscv64-linux-gnu; do
  for src in src/codec.c src/reliability.c src/session.c src/session_rx.c \
             src/session_tx.c src/rx.c src/io.c src/crypto.c src/scalar.c \
             src/motion.c src/stream.c; do
    zig cc -target "$target" -std=c11 -O2 -Wall -Wextra -pedantic -Werror -Iinclude -c "$src"
  done
done
```

`make test-cmake` verifies installation/relocation, embedding and configuration.
Linux static/shared builds are tested; this does not certify every compiler or
game engine. Packaging follows CMake's
[import/export model](https://cmake.org/cmake/help/latest/guide/importing-exporting/index.html).

## Protocol features

- **Zero-malloc**: All memory is managed through static or stack-allocated contexts.
- **Fixed-frame RUDP**: Optimized for 32-bit architectures with a total frame size of 8 bytes (4-byte header + 4-byte payload).
- **Explicit wire format**: Unified datagrams use a 4-byte envelope and 8-byte records (channel, flags, sequence, TFV). The legacy single-context frame is 8 bytes total.
- **Cumulative ACKs**: Implements a sliding window (default 64 slots) with cumulative acknowledgment logic.
- **Retransmission**: Built-in timeout handling and retransmission tracking.
- **TFV Integration**: Uses a 32-bit Type-Flags-Value (TFV) structure for the payload.
- **Sequence Rollover**: Robust handling of 16-bit sequence number wraparound.

## Project Structure

| Path | Purpose |
| --- | --- |
| `include/protocol_rudp.h` | Compatible transport facade |
| `include/rudp_*.h` | Module APIs, configuration and shared types |
| `include/protocol_tfv.h` | 32-bit TFV packet structure |
| `include/protocol_profiles.h` | Optional profile facade |
| `src/codec.c` | Stateless wire codecs |
| `src/reliability.c` | Standalone ARQ engine |
| `src/session*.c`, `src/rx.c` | Session setup, scheduling, routing and ordered RX |
| `src/io.c` | Portable scatter/gather helpers |
| `src/crypto.c` | Optional RFC 8439 ChaCha20-Poly1305 AEAD envelope & anti-replay |
| `src/nextgen.c` | Optional Phase 7 page pool, 256-slot metadata pool, SCReAM pacer, conv FEC, multipath |
| `src/stream.c`, `src/scalar.c`, `src/motion.c` | Optional profiles (streaming, scalar, kinematic dead-reckoning) |
| `bindings/` | Multi-language bindings (`cpp`, `python`, `rust`, `go`, `node`) built via `make bindings` |
| `examples/demo_loss.c` | Interactive POSIX UDP peers with simulated loss/delay |
| `bench/` | Benchmark and trace tools |
| `docs/bench/` | Recorded benchmark data and methodology |
| `tests/` | Protocol (`test_phase4`..`test_phase7`), `fuzz_rudp.c`, integration and module checks |

## Quick Start / Usage

### Basic Initialization and Sending

```c
#include "protocol_rudp.h"

rudp_context_s ctx;
rudp_init(&ctx);

tfv_packet_u packet = {
    .type = 1,
    .flags = 0,
    .value = 123,
};

// Send a packet at current timestamp (1000ms)
rudp_send(&ctx, packet, 1000);
```

### Handling ACKs and Retransmissions

```c
// Receive an ACK under N+1 convention: ACK=1 acknowledges packet 0
rudp_recv_ack(&ctx, 1);

// Check for timed-out packets (100ms timeout)
uint16_t expired_slots[64];
rudp_tick_result_s res = rudp_tick(&ctx, 1200, 100, expired_slots, 64);

if (res.status == RUDP_OK && res.count > 0) {
    for (int i = 0; i < res.count; i++) {
        const rudp_frame_s *frame = rudp_get_slot_frame(&ctx, expired_slots[i]);
        // Resend frame via sendto()
    }
}
```

## Building & Testing

The project includes a `Makefile` for compilation, strict C11 compliance, and sanitizers.

### Run all tests
```bash
make test
```

The Makefile uses the system C compiler (`cc`) by default; Zig is not required.
You can choose another compiler explicitly, for example `make CC=clang test` or
`make CC='zig cc' test` if Zig is installed. GitHub CI runs the test suite with
both Zig and GCC.

### Run Memory & Undefined Behavior Sanitizers (ASan & UBSan)
```bash
make asan
```

### Build individual tests and multi-language bindings
```bash
make test_rudp
make test_tfv
make test_window
make test_phase6    # Unreliable bundling, io.c, retry disconnect, stream/WAN BDP, deterministic fuzz
make test_phase7    # zcrudp::nextgen page pool, slot pool, SCReAM, conv FEC, multipath
make bindings       # Build libzcrudp.so for Python/Rust/Go/Node/C++ bindings
make test-bindings  # Verify C++11/17/20, Python ctypes, and shared library symbols
```

### Manual compilation (alternative)
If you don't have `make`, you can compile manually (ensure the `build/` directory exists):
```bash
mkdir -p build
gcc -Iinclude -std=c11 -Wall -Wextra -O2 src/codec.c src/reliability.c \
  src/session.c src/session_tx.c src/session_rx.c src/rx.c src/io.c src/crypto.c \
  tests/test_rudp.c -o build/test_rudp
./build/test_rudp
```

## Interactive loss and latency demo

Build with `make demo`. This host example uses POSIX IPv4 UDP sockets and
`CLOCK_MONOTONIC` (Linux/macOS); the core library still has no OS dependency.
Open two terminals and start the server first:

```bash
# Terminal 1: listens on 127.0.0.1:9000, sends to port 9001
./build/demo_loss server --loss 20 --latency 40 --jitter 20 --seed 1

# Terminal 2: listens on 127.0.0.1:9001, sends to port 9000
./build/demo_loss client --loss 20 --latency 40 --jitter 20 --seed 2
```

Either terminal accepts these commands:

```text
r 1234    # Send a reliable, ordered value on channel 0
u 5678    # Send an unreliable, sequenced value on channel 1
stats     # Show drops, retries, deliveries and outstanding reliable messages
q         # Exit (Ctrl-C also works)
```

Enter just the command and value, without the explanatory comment. Values are
unsigned 16-bit integers. Reliable retransmissions should eventually deliver
each value once, in order, provided the retry limit is not reached. Unreliable
values can be lost; duplicates and older sequences are discarded.

For an automatic run, keep the server above running and start:

```bash
./build/demo_loss client --count 20 --interval 100 --duration 8000 \
  --loss 20 --latency 40 --jitter 20 --seed 2
```

This sends 20 values **on each channel**. `--duration` is a hard deadline in ms;
allow time for retries after generation finishes. Exit statistics include reliable
messages still pending and delayed datagrams abandoned on exit. EOF on stdin
leaves the network loop running, allowing redirection from `/dev/null`.

Loss is an independent integer percentage applied to every outgoing datagram,
including ACKs and retransmissions. Each surviving datagram waits `--latency`
plus a uniform integer delay from zero through `--jitter` ms in a fixed 512-slot
queue. Queue saturation is reported separately. Both peers apply their own
settings, so injected round-trip delay is the sum of the two directions. While a
burst is outstanding (automatic generation still running, reliable slots unacked,
or datagrams waiting in the delay queue) the event loop polls without blocking, so
burst latency is not quantised to the OS scheduler tick; it falls back to a 5 ms
wait only when the loop is idle. A seed fixes the PRNG stream; OS scheduling and
retransmissions can still change the full trace. On Linux the intra-tick burst is
flushed with a single `sendmmsg()` call; other POSIX hosts loop on `sendto()`.

`--timeout` defaults to 500 ms and starts when the reliable message is queued,
before injected delay. Set it above the expected round-trip delay to avoid
premature retries. Retries use `rudp_tick()` and the library retry limit; exceeding
that limit exits with a nonzero status. The example serializes only new or
expired reliable slots, so ACK emission does not retransmit the whole window.

Use `--bind`, `--peer`, `--port` and `--peer-port` for two machines or alternative
ports. Addresses must be numeric IPv4. The peer address is configured explicitly;
there is no discovery, handshake, encryption or peer authentication in this demo.
Run `./build/demo_loss --help` for all options.

## Codec benchmarks

```bash
make bench                              # Run seven batches per codec
make bench BENCH_ITERATIONS=10000000    # Longer batches
make bench-report                       # Refresh docs/bench data/log; SVG goes to build/
```

The executable also supports independent output paths:

```bash
./build/bench_rudp --iterations 1000000 --csv build/codec.csv --svg build/codec.svg
```

The suite measures legacy 8-byte frame encoding/decoding, unified 8-byte record
encoding/decoding, and decoding a complete 132-byte datagram containing 16 records.
Each case warms up for 10,000 operations, then reports the median, minimum and
maximum batch-average cost across seven samples. Inputs vary; outputs contribute
to an observable checksum. The benchmark builds without LTO to keep codec calls
in the timed loop. No socket calls or explicit allocations occur in that loop.

**ns/op is amortized CPU-side elapsed time, not individual-call tail latency or
network latency.** It includes loop/checksum overhead. Mops/s equals `1000 / ns/op`;
for the single-frame/record cases this is Mpps of codec processing, not achievable
UDP packet rate. The final row counts whole datagrams per operation; its CSV also
reports the corresponding record throughput. Encoding and decoding are measured
separately, with hot data, and not as an end-to-end transport workload.

The checked-in example was measured on an Intel Core Ultra 9 288V, x86-64 WSL2,
with GCC 13.3.0, `-O2` and `-fno-lto`, using 1,000,000 operations per batch.
See the [raw CSV](docs/bench/codec.csv) and [environment/run log](docs/bench/environment.txt).
These host-specific observations are not performance guarantees for STM32 or
other targets. CPU frequency, background load, compiler and virtualization affect
the results. Regenerate on the target host before comparing changes; use the same
build flags and batch size. Short runs are useful for smoke tests only.

### Sliding-Window FEC Calibration (`zcrudp::nextgen`)

`bench/tune_fec_j2.py` (pure Python 3 standard library) models the exact integer
EWMA loss detector (`(loss_permille * 7 + sample) / 8`), parity interval mapping
(`[W, 6, 4, 2]`), Cauchy GF(2^8) encoding, and bounded Gaussian-elimination
decoder from `src/nextgen.c`, and runs deterministic offline wall-crossing
(`J_2`-style) threshold calibration over 50,000-packet synthetic Gilbert-Elliott
burst-loss traces per regime (`W=8`, `beta=0.10`, `seed=20261130`, objective
`J = E[unrecovered_loss] + beta * E[fec_overhead]`):

```bash
python bench/tune_fec_j2.py --packets 50000 --window-w 8 --beta 0.10 --seed 20261130
```

| Regime `(p_loss, burst_len)` | Profile | Raw Loss % | Unrecovered % | FEC Overhead % | Recovery % | Score `J` |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| `(0.01, 1)` | Baseline `(10, 40, 120)` | 1.014 | 0.000 | 14.142 | 100.00 | 0.014142 |
| `(0.01, 1)` | `J_2`-Calib `(114, 127, 146)` | 1.014 | 0.020 | 12.634 | 98.03 | 0.012834 |
| `(0.03, 2)` | Baseline `(10, 40, 120)` | 2.924 | 0.532 | 16.916 | 81.81 | 0.022236 |
| `(0.03, 2)` | `J_2`-Calib `(114, 127, 146)` | 2.924 | 0.588 | 14.644 | 79.89 | 0.020524 |
| `(0.05, 3)` | Baseline `(10, 40, 120)` | 5.074 | 2.430 | 19.154 | 52.11 | 0.043454 |
| `(0.05, 3)` | `J_2`-Calib `(114, 127, 146)` | 5.074 | 2.516 | 16.596 | 50.41 | 0.041756 |
| `(0.10, 4)` | Baseline `(10, 40, 120)` | 10.150 | 6.628 | 24.402 | 34.70 | 0.090682 |
| `(0.10, 4)` | `J_2`-Calib `(114, 127, 146)` | 10.150 | 6.530 | 20.840 | 35.67 | 0.086140 |
| **Mean (4 regimes)** | **Baseline `(10, 40, 120)`** | **-** | **2.397** | **18.654** | **67.15** | **0.042628** |
| **Mean (4 regimes)** | **`J_2`-Calib `(114, 127, 146)`** | **-** | **2.413** | **16.178** | **66.00** | **0.040314** |

Under `beta = 0.10`, raising the EWMA thresholds from `(10, 40, 120)` to
`(114, 127, 146)` permille reduces mean FEC parity overhead from `18.654%` to
`16.178%` (`-2.476` pp) and lowers mean objective `J` by `5.43%`
(`0.042628 -> 0.040314`), at the trade-off of `+0.016` pp higher mean
unrecovered loss (`2.397% -> 2.413%`, `67.15% -> 66.00%` recovery) on the mild
regimes.

### Host-tool integration tests

```bash
make test-tools
```

Requires Python 3 (standard library only) and permission to open loopback UDP
sockets. Tests cover CLI validation, two real peers, interactive commands,
reliable recovery under simulated loss/jitter, unreliable ordering, total loss,
and CSV/SVG report validity. This target does not enforce timing-based performance
thresholds and is separate from the portable core tests.

## How it compares

zcrudp specializes in small TFV updates with caller-owned, fixed storage. It
provides independent channel state, but an ordered reliable channel can still
wait for a missing message. The core provides no handshake, authentication,
encryption, congestion control or socket management. QUIC targets a broader,
secure transport; it is not an equivalent replacement for this small-message
protocol, nor is this library a general QUIC replacement.
For a single four-byte message, the unified zcrudp datagram occupies **12 bytes
of UDP payload**, compared with **28 bytes for a KCP PUSH segment**: 57% fewer
bytes at this layer in that specific case. ENet's reliable encoding is already
close, at 12–14 bytes under the stated assumptions. These are calculations from
wire definitions, not throughput measurements. See the
[sourced layouts and assumptions](docs/COMPARISON.md#small-message-wire-comparison).

For complete technical benchmarks, packet layouts, and architectural analysis, see [docs/COMPARISON.md](docs/COMPARISON.md).
The strongest reason to choose zcrudp is its combination of caller-owned fixed
storage, small records and separate reliable/unreliable paths. The current tests
verify that automatic unreliable updates continue when the reliable TX window
fills, that the simulation preserves deadline order, and that sequence gaps
trigger ACKs without wrapping the duplicate-ACK counter.

For general large messages, built-in security or broader networking features,
evaluate ENet, KCP, GNS or QUIC against those needs. The repository includes
matched virtual-link runs for ENet and KCP. Peak-memory comparisons, physical-network
tests, bulk KV-cache transfer and hardware-validated MCU integration remain open.
The [comparison guide](docs/COMPARISON.md) separates measured transport behavior
from wire-layout calculations and architectural tradeoffs.

## License

This project is licensed under the MIT License - see the [LICENSE](LICENSE) file for details.
