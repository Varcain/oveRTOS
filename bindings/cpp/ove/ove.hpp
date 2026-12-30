/*
 * Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * This file is part of oveRTOS.
 */

/**
 * @file ove.hpp
 * @brief Umbrella header — includes all oveRTOS C++ wrappers
 *
 * @note All three language bindings (C++/Rust/Zig) conform to one
 *       cross-binding behavioural contract — blocking vs non-blocking
 *       semantics, ownership/RAII, error mapping, the LVGL lock.  It is
 *       defined once in `docs-site/docs/internals/binding-semantics.md`
 *       (docs-site: Internals → Binding Semantics); keep this binding in
 *       sync with it.
 *
 * @section discipline Hot-path inline discipline
 *
 * Every wrapper in this binding lives in a `.hpp` (header-only).  The
 * compiler sees through to the underlying `ove_*(...)` C call without
 * any cross-TU function-call boundary, so the LLVM optimizer folds
 * the wrapper into the caller's frame natively — no
 * `[[gnu::always_inline]]` annotation is required to reach the
 * zero-cost-abstraction baseline.  STM32F746 wrapper-Δ rows verified
 * at 65–500 ns over the raw native RTOS API, matching the Zig binding
 * (which also relies on whole-program LLVM inlining without explicit
 * `inline fn` markers in most places).
 *
 * Discipline rules for any new wrapper added here:
 *   - Define the wrapper body in this `.hpp` (no separate `.cpp` TU
 *     for the hot path).
 *   - Mark dtors and move operations `noexcept`.  No `throw` anywhere.
 *   - Mark error-returning calls `[[nodiscard]]`.  Lift the substrate's
 *     `int rc` into a `Result<T>` (see @ref error.hpp) via
 *     @ref from_rc / @ref from_rc(int, T&&).  Blocking queue and
 *     stream transfers also return checked results.  Check the byte
 *     count on stream success, which can be short or zero.
 *   - @ref Mutex::lock calls @c OVE_STATIC_INIT_ASSERT on failure and
 *     aborts if the hook returns, even in release builds.  The same
 *     applies to direct construction of queues, streams, threads,
 *     network interfaces, sockets, listeners and SPI, I2C and UART controllers.
 *     For checked startup in place, construct these owners with
 *     @c ove::defer_init.
 *
 * @section build Build profile
 *
 * The firmware-side build (via `cmake/OveCommon.cmake`) compiles C++
 * with `-fno-exceptions -fno-rtti` by default — gated by the CMake
 * option `OVE_CXX_NOEXCEPT_NORTTI=ON`.  This pulls `.eh_frame` /
 * `.gcc_except_table` / typeinfo vtables out of the firmware ELF for
 * a meaningful binary-size shrink.  Disable via
 * `-DOVE_CXX_NOEXCEPT_NORTTI=OFF` if a downstream project legitimately
 * needs C++ exceptions or RTTI.
 *
 * Cross-language LTO (between C, C++, Rust, and Zig) is gated behind
 * `OVE_CROSS_LTO=ON` (also declared in `cmake/OveCommon.cmake`).  Per
 * Gale's "three quiet barriers" analysis the win on already-fast hot
 * paths is small (1–4 cycles per cross-call) and the failure mode
 * silent — turn it on only after measuring the FFI hop dominates a
 * real workload.
 *
 * @section compile_check Compile-time C-ABI shape check
 *
 * The C header `<ove/types.h>` pins the numeric `OVE_ERR_*` values
 * with assertions that also compile in C++.  `ove::Error` uses those
 * C constants directly.
 */

#pragma once

#include <ove/version.hpp>
#include <ove/types.hpp>
#include <ove/error.hpp>
#include <ove/sync.hpp>
#include <ove/eventgroup.hpp>
#include <ove/queue.hpp>
#include <ove/timer.hpp>
#include <ove/thread.hpp>
#include <ove/console.hpp>
#include <ove/time.hpp>
#include <ove/trace.hpp>
#include <ove/nvs.hpp>
#include <ove/shell.hpp>
#include <ove/board.hpp>
#include <ove/gpio.hpp>
#include <ove/spi.hpp>
#include <ove/i2c.hpp>
#include <ove/uart.hpp>
#include <ove/led.hpp>
#include <ove/bsp.hpp>
#include <ove/audio.hpp>
#include <ove/watchdog.hpp>
#include <ove/fs.hpp>
#include <ove/stream.hpp>
#include <ove/workqueue.hpp>
#include <ove/app.hpp>
#include <ove/net.hpp>
#include <ove/net_tls.hpp>
#include <ove/net_http.hpp>
#include <ove/net_mqtt.hpp>
#include <ove/net_httpd.hpp>
#include <ove/pm.hpp>

/* Zephyr's <zephyr/kernel_structs.h> defines `_current` and `_kernel`
 * as global object-like macros (`#define _current _kernel.cpus[0].current`).
 * Both leak into every TU that pulls in any Zephyr header (i.e. anything
 * including ove.hpp on Zephyr).  Third-party C++ libraries — notably
 * ETL's <etl/ranges.h>, used by lvgl_gallery_cpp — declare members
 * named `_current`, which the preprocessor then mangles into
 * `_kernel.cpus[0].current` before C++ parses, producing a torrent of
 * "expected unqualified-id" errors.
 *
 * Undef both AT THE END of the umbrella header.  oveRTOS's C++ bindings
 * never call into raw Zephyr scheduler internals from app code; the
 * affected macros are only used inside Zephyr's own static-inline
 * accessors, which have already been parsed by this point. */
#ifdef __ZEPHYR__
#undef _current
#undef _kernel
#endif
