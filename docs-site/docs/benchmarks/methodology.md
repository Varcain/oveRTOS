# Benchmark methodology

!!! note "Audience"
    This page is for **oveRTOS developers** and anyone reproducing or interrogating the benchmark numbers. App developers can skip to [Benchmarks overview](index.md).

## What we measure

For every primitive (mutex, semaphore, event, condvar, queue, stream, timer, eventgroup, workqueue) we run three classes of test:

| Class | Meaning |
|-------|---------|
| **Latency** | Wall-clock cost of a single operation (e.g. `lock+unlock`), with statistical filtering |
| **Throughput** | Two-thread contention runs (e.g. mutex contention, queue producer/consumer) |
| **Memory** | Heap delta of `create()` (heap mode only — gated out under zero-heap) |

Each binding runs the exact same suite. The C suite calls oveRTOS C directly, and the C++, Rust, and Zig suites use wrappers around the C API. The **wrapper-vs-native delta** column in each report quantifies binding overhead within a single hardware run, so it isolates wrapper cost from cross-run scheduler noise.

A per-RTOS `native_<rtos>` suite calls the raw backend API (FreeRTOS `xSemaphoreTake`, NuttX `nxsem_*`, Zephyr `k_sem_*`) identically across every binding. Those rows show **scheduler noise** more than binding cost — the meaningful comparison is the wrapper-vs-native table below each main report.

## Allocation modes

Two configurations are benchmarked separately:

- **Heap mode** — `_create()` / `_destroy()` API; objects are kernel-heap-allocated.
- **Zero-heap mode** (`CONFIG_OVE_ZERO_HEAP=y`) uses `_init()` / `_deinit()` with caller-supplied static storage. After `ove_run()` locks the heap, wrapped allocations return `NULL` on FreeRTOS and use a fixed reserve on NuttX. On reserve failure, the NuttX wrapper asserts with `CONFIG_DEBUG_ASSERTIONS` outside test mode and returns `NULL` otherwise. Zephyr has no kernel heap and leaves libc allocators unwrapped, so the lock has no effect there.

## Build & timing

- **Build flags**: `-O2 -fno-omit-frame-pointer` (frame pointers kept for the trace-view backtrace walker; benchmarks don't unwind during measurement).
- **Iterations**: 1000 per latency case, 100 per long-running case (e.g. `delay_1ms`), 500 per context-switch / event-signal case. Settled by the calibrate-then-lock procedure below.
- **Warmup**: 100 iterations dropped before measurement starts.
- **Timing**: on ARMv7-M targets the harness reads the DWT cycle counter (`DWT->CYCCNT` at `0xE0001004`) directly via a single volatile load — uniform across FreeRTOS / NuttX / Zephyr, so no per-RTOS counter-read overhead leaks into the per-call deltas. Per-measurement floor ≈ 50 ns (two LDRs at 216 MHz). Elsewhere the harness falls back to `ove_time_get_ns`. Source: `tests/benchmarks/c/include/bench_cyccnt.h`.
- **Statistics** include minimum, p50, p95, p99, maximum and trimmed mean in nanoseconds per operation. The harness divides the sample count by the total measured time in seconds to compute operations per second.
- **Sample standard deviation** uses Welford’s algorithm over all timed samples with divisor `n − 1` and is zero for fewer than two samples. In case results and audit checkpoints, JSON reports `stddev_ns_q1000` in thousandths of a nanosecond, rounded to the nearest integer and capped at `UINT64_MAX`. Divide by 1000 to obtain nanoseconds.

In C, C++, Rust and Zig, `workqueue/submit_execute` times 500 iterations from work submission until the runner acquires the semaphore posted by the handler.
The runner waits for the handler to return after each warmup and after each timed interval, outside the measurement.
A rejected submission skips the semaphore wait.
Any failed iteration invalidates the entire case, which appears as `FAILED` in the table and is omitted from JSON.
Older runs could include a one-second semaphore timeout after a rejected submission, inflating the reported latency.

!!! warning "Historical noise measurements"
    Earlier harnesses could miscalculate standard deviation and truncate it to 32 bits in JSON. Rerun measurements with the corrected harness before relying on historical standard deviations, coefficients of variation (CV) or iteration counts calibrated from those CVs.

## Hot-path audit

The Substrate Audits workflow checks selected wrappers from the four STM32F746
FreeRTOS heap benchmark ELFs nightly and on manual dispatch. After the
firmware builds, the audit step compares the callees against
`tests/audit/hotpath_expected.yaml` and fails on missing wrappers or
unexpected callees.
The separate symbol audit still runs at build time.

To check the Rust ELF locally, build the heap benchmark with
`make stm32f746.freertos.benchmark_rust` followed by `make all`. From the
repository root, with the ARM toolchain on `PATH`, run

```bash
.venv/bin/python scripts/dump_hotpaths.py \
  --elf output/stm32f746/freertos/benchmark_rust/images/firmware.elf \
  --target stm32f746_freertos_benchmark_rust
```

## Worst-case timing mode

The published numbers are taken with `CONFIG_OVE_BENCHMARK_WORST_CASE_TIMING=y` on STM32F7. When set, the harness disables every hardware feature that hides flash-fetch latency or otherwise injects per-call non-determinism:

- Cortex-M7 **I-cache** and **D-cache** (`SCB_DisableICache` / `SCB_DisableDCache`)
- Cortex-M7 **branch prediction** (clears `SCB->CCR` bit 18)
- STM32F7 **ART accelerator** + **flash prefetch buffer** (clears `FLASH->ACR` `ARTEN` and `PRFTEN`)

Motivation: many ARM microcontrollers in oveRTOS's target class (Cortex-M0+, M3, lower-end M4) ship without caches or accelerators. A bench taken with all of those on would overstate real-world performance for that class of target. With this knob on, the F746 benches behave like a cacheless ARM MCU at 216 MHz — a defensible upper bound on per-op cost across the supported part families. The toggle is applied once at the first bench-case entry in `bench_apply_diagnostics_once()` (see `bench_harness.c`) and gated on `CONFIG_OVE_BOARD_STM32F746G_DISCO`.

## Iteration-count calibration

Iteration counts were settled by running the bench in noise-audit mode (`CONFIG_OVE_BENCHMARK_NOISE_AUDIT=y`) on the same hardware, with worst-case timing also enabled, and observing how CV (stddev / mean) converges with iteration count. The harness snapshots running mean and stddev at iteration counts 100, 500, 1000, 2500, 5000, 10000 and emits them as an `audit` array per case in the JSON envelope. `scripts/bench_audit.py` reads the envelopes, computes CV at each checkpoint per case, and recommends a per-class iteration count defined as the smallest `N` where either CV ≤ 2% or doubling `N` reduces CV by less than 5% of its current value (the elbow). The class recommendation is the maximum across all cases in that class so every case in the class converges.

The audit Kconfig is `default n` — flip it on for calibration runs, read the produced report, lock the recommended counts in via per-case `iterations` overrides or `CONFIG_OVE_BENCHMARK_ITERATIONS`, then turn it off again for production runs.

## Reproducing

Run the heap-mode benches on STM32F746G-DISCO hardware:

```bash
make benchmarks-stm32f746g-discovery        # FreeRTOS
make benchmarks-stm32f746g-discovery-nuttx
make benchmarks-stm32f746g-discovery-zephyr
```

Each invocation builds all four bindings, flashes the board, captures the serial output, generates a Markdown report at `output/stm32f746/<rtos>/_benchmarks/report.md`, and emits raw per-binding logs alongside.

The zero-heap reports use the same target with `ZEROHEAP=1` (or `ove benchmarks --zeroheap <platform>` directly), writing straight to `docs-site/docs/benchmarks/<rtos>-zeroheap.md`:

```bash
make benchmarks-stm32f746g-discovery        ZEROHEAP=1   # FreeRTOS zh
make benchmarks-stm32f746g-discovery-nuttx  ZEROHEAP=1   # NuttX zh
make benchmarks-stm32f746g-discovery-zephyr ZEROHEAP=1   # Zephyr zh
```
