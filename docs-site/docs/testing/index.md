# Testing

oveRTOS ships a layered test harness that runs the same CMocka suite
sources against many backends.  Each layer trades fidelity for speed:

| Layer | Where it runs | What it catches | Typical wall time |
|---|---|---|---|
| **Stub** | host process | API contracts, pure logic | ~2 s |
| **QEMU** (`mps2/an500`) | generic Cortex-M emulator | RTOS port, scheduler, ISR plumbing | ~10 s per variant |
| **Renode** (`stm32f7_discovery-bb`) | full STM32F7 silicon model | HAL register paths, peripheral driver state machines | ~60–90 s per variant |
| **HW (HIL)** | real STM32F746G-Discovery board over OpenOCD + USART1 | silicon errata, real PHY autoneg, real wall-clock, watchdog actually resetting | ~25 s per variant + flash |

The first three are gated by CI on every PR and on `make test-all`.
The HW layer is **manual-only** — needs a board attached, never run by
CI or `make test-all`.

## Backend static analysis

`make lint-backends` analyzes the freshest existing compilation database for
each RTOS. It retains that command's ARM bare-metal or Linux x86_64 GNU target,
explicit ABI options, macro definitions and include search order. It does not
build missing firmware databases or cover every available configuration.
Unsupported compiler targets, response files and command wrappers fail with an
explanation. Unprefixed native compilers must answer a bounded `-dumpmachine`
query. Original compilation databases are unchanged.

Analysis uses Clang's compiler headers in place of explicitly listed GCC
compiler headers. Explicit RTOS/libc include paths and sysroot restrictions
remain in effect. GCC `-fno-freestanding` becomes `-fhosted`. For ARM commands
without an explicit float ABI, analysis uses the supported GCC toolchains'
soft ABI default. IEEE half format is supported; other half formats fail.

GCC `-fsingle-precision-constant` is translated to Clang18's frontend option
so unsuffixed floating literals have type `float`. Clang first parses a
`double` and then rounds it to `float`; GCC rounds directly to `float`.
Decimal and hexadecimal literals close to a rounding midpoint can therefore
have different values during analysis. Compiler builds and their static
assertions remain authoritative for numerical behavior. This check is not an
exact GCC numerical simulation.

`make test-backend-lint` (or `ove test backend-lint`) checks target layouts,
float ABIs, literal types and the known rounding difference, include selection,
malformed commands, and diagnostics in our sources and headers. It requires
GCC and clang-tidy 18.1.8, uses generated compile-only fixtures, and needs no
RTOS downloads or firmware builds. CI runs this regression separately from
analysis of the available backend databases.

The remaining pages cover the two layers that aren't already documented
under [Build System → Simulation](../build-system/sim.md):

- [Renode](renode.md) — six targets (FreeRTOS / Zephyr / NuttX × heap /
  zero-heap) running the full common-suite list against a modelled
  stm32f7_discovery-bb.  Driven by `make test-renode-stm32f746-…` or
  the grouped `make test-renode`.
- [Hardware-in-the-loop](hw.md) — the same six targets flashed onto an
  actual STM32F746G-Discovery via OpenOCD, with USART1 captured by
  pyserial.  Driven by
  `OVE_HW_SERIAL_PORT=/dev/ttyACMx make test-hw-stm32f746-…`.

## The Stub layer

The Stub layer builds the common CMocka suites against the host test backend (`tests/host/posix/`, pthreads) — same test sources, no kernel, no QEMU. It runs in ~2 s on a developer laptop. Sources live under `tests/suites/`; the harness driver is `tests/stub_main.c` and the CMake glue is `tests/cmake/`. Run it with:

```bash
make test-stub
```

The Stub layer catches API contracts and pure-logic bugs but cannot exercise RTOS-port code (scheduler, ISR plumbing, HAL paths). For those, the QEMU and Renode layers run the same suite list against real backend implementations.

## FreeRTOS GCC/Posix

`make test-cpp-freertos-posix` runs the C++ mutex suite on the FreeRTOS GCC/Posix pthread port in heap and zero-heap builds.
`make test-rust-freertos-posix` runs the Rust semaphore suite on the same port in a heap build.

The port can suspend a pthread while it holds a host library lock. Another
task that tries to print or allocate can then block the scheduler. Keep
host output and host allocations in one runner task. Have workers, timer
callbacks and tick hooks publish results for the runner to check and print.

The C++ command includes a two-task AddressSanitizer test
(`ove_test_freertos_posix_alloc`). It links `ove_posix_alloc_guard` to block
the scheduler tick (`SIGALRM`) during direct host `malloc` and `free` calls.
Only fixtures that link this target get the wrappers. Keep other host calls
on the runner, including output, other allocators and calls that allocate
inside shared libraries.

The C++ command also runs the C allocator test (`ove_test_freertos_libc_malloc`)
under AddressSanitizer and the C++ aligned allocation test
(`ove_test_freertos_cxx_new`) without starting the scheduler.

Host leak detection cannot track individual blocks in the FreeRTOS `heap_4`
pool. In heap builds, the mutex and semaphore suites and both standalone
allocator tests record free bytes and live blocks before testing. Each run
fails if either value differs after cleanup. These totals can reveal a leak
but cannot identify the allocation responsible.

## Coverage

`make coverage` merges the host stub, C++ and Rust coverage with the
FreeRTOS QEMU coverage. It uses lcov and writes the HTML report to
`output/tests/coverage/html/index.html`. The CI coverage badge uses the
same four sources.

## Common-suite list

`tests/cmake/OveTest.cmake::OVE_TEST_COMMON_SUITES` is the single source
of truth for which suites every backend runs.  All four layers consume
the same list (Stub, QEMU, Renode, HW) — the only differences are the
build glue and the runner that captures CMocka output.  Renode-only
and HW-only tests live in `tests/suites/test_renode_stm32_*.c` and
`tests/suites/test_hw_stm32f746.c`; both files emit a single `[SKIP]`
line on backends that can't run them, keeping suite counts comparable.

## Test-target naming

Every target follows a predictable shape:

- `test-stub` — host test backend (`tests/host/posix/`)
- `test-qemu-<rtos>{,-zeroheap}` — QEMU MPS2-AN500
- `test-qemu-nuttx-kasan` — NuttX heap tests with kernel-wide KASan and app-only UBSan (nightly CI)
- `test-qemu-nuttx-zh-realloc` — NuttX zero-heap realloc, product lock, and reserve exhaustion under KASan (nightly CI)
- `test-nuttx-sanitize` — NuttX simulator tests with host ASan and UBSan (nightly CI)
- `test-kconfig-matrix-<rtos>` — six trace and profiler configuration builds for QEMU MPS2-AN500
- `test-qemu-<rtos>-trace` — check trace and profiler streams from the C heap example on QEMU MPS2-AN500.
  Because this target uses and removes the same `/dev/shm/ove-*` files as `ove run`, run it only when no QEMU dashboard session is active.
  The same restriction applies to `make test-qemu` and `make test-all` because both include these targets.
- `test-renode-stm32f746-<rtos>{,-zeroheap}` — Renode
- `test-hw-stm32f746-<rtos>{,-zeroheap}` — real Discovery board (manual)

`<rtos>` is one of `freertos` / `zephyr` / `nuttx`.  Group aliases:

| Group | Expansion |
|---|---|
| `make test-qemu` | all QEMU targets |
| `make test-renode` | all Renode targets |
| `make test-hw` | all HW targets — **only useful with a board attached** |
| `make test-all` | sim + QEMU + Renode (HW excluded) |

`ove test <name>` accepts the same names; `ove test all` excludes HW
the same way `make test-all` does.

The FreeRTOS QEMU targets share `tests/sim/freertos-qemu`. The
`test-qemu-freertos-zeroheap` target sets `OVE_ZERO_HEAP=ON`.
The Zephyr QEMU targets share `tests/sim/zephyr-qemu`. The
`test-qemu-zephyr-zeroheap` target uses the same CMake option.
The NuttX QEMU targets share `tests/sim/nuttx-qemu`. The
`test-qemu-nuttx-zeroheap` target sets `_OVE_ZERO_HEAP=ON`.
