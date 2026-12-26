# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Test target management."""

import logging
import os
import sys
from functools import partial

from .testing import hardware, host, linux, rtos_sim
from .testing.common import (
    TestResults as TestResults,
    _cmake_build as _cmake_build,
    _kconfig_srctree as _kconfig_srctree,
    _run_owned_test_process as _run_owned_test_process,
    _run_test_binary as _run_test_binary,
    _run_extra_binaries as _run_extra_binaries,
)
from .testing.host import (
    _rust_test_env as _rust_test_env,
    test_stub_msan as test_stub_msan,
    test_lvgl_bindings_compile as test_lvgl_bindings_compile,
    test_lxp_memory_layout_config as test_lxp_memory_layout_config,
)
from .testing.rtos_sim import (
    NUTTX_SANITIZER_REPORT as NUTTX_SANITIZER_REPORT,
    _build_renode_stm32f746 as _build_renode_stm32f746,
    _ensure_stm32f746_renode_deps as _ensure_stm32f746_renode_deps,
    _nuttx_cmake_build as _nuttx_cmake_build,
    _nuttx_fetch_sources as _nuttx_fetch_sources,
    _nuttx_stage_test_apps as _nuttx_stage_test_apps,
    _renode_run_elf as _renode_run_elf,
    _resolve_zephyr_test_workspace as _resolve_zephyr_test_workspace,
    test_nuttx as test_nuttx,
    test_nuttx_sanitize as test_nuttx_sanitize,
    test_zephyr as test_zephyr,
)
from .workspace import find_ove_dir

logger = logging.getLogger("ove")


# Test name -> function mapping
TEST_TARGETS = {
    "lxp-layout-config": host.test_lxp_memory_layout_config,
    "stub": host.test_stub,
    "lvgl-compile": host.test_lvgl_bindings_compile,
    "stub-sanitize": host.test_stub_sanitize,
    "stub-sanitize-zh": host.test_stub_sanitize_zh,
    "stub-tsan": host.test_stub_tsan,
    "stub-msan": host.test_stub_msan,
    "cpp": host.test_cpp,
    "cpp-freertos-posix": host.test_cpp_freertos_posix,
    "cpp-sanitize": host.test_cpp_sanitize,
    "cpp-sanitize-zh": host.test_cpp_sanitize_zh,
    "cpp-tsan": host.test_cpp_tsan,
    "rust": host.test_rust,
    "rust-freertos-posix": host.test_rust_freertos_posix,
    "rust-zeroheap": host.test_rust_zeroheap,
    "rust-lvgl": host.test_rust_lvgl,
    "rust-lvgl-sanitize": host.test_rust_lvgl_sanitize,
    "rust-strings": host.test_rust_strings,
    "rust-spi": host.test_rust_spi,
    "sync-condvar": host.test_sync_condvar,
    "sync-condvar-sanitize": host.test_sync_condvar_sanitize,
    "sync-contracts": host.test_sync_contracts,
    "sync-contracts-sanitize": host.test_sync_contracts_sanitize,
    "eventgroup-contracts": host.test_eventgroup_contracts,
    "eventgroup-contracts-sanitize": host.test_eventgroup_contracts_sanitize,
    "eventgroup-scalar": host.test_eventgroup_scalar,
    "eventgroup-scalar-sanitize": host.test_eventgroup_scalar_sanitize,
    "eventgroup-user": rtos_sim.test_eventgroup_user,
    "eventgroup-bindings": host.test_eventgroup_bindings,
    "freertos-timeouts": host.test_freertos_timeouts,
    "freertos-timeouts-sanitize": host.test_freertos_timeouts_sanitize,
    "freertos-event-timeouts": host.test_freertos_event_timeouts,
    "freertos-event-waiters": host.test_freertos_event_waiters,
    "freertos-event-waiters-sanitize": host.test_freertos_event_waiters_sanitize,
    "freertos-event-waiters-arm": rtos_sim.test_freertos_event_waiters_arm,
    "freertos-cv-context": host.test_freertos_cv_context,
    "freertos-cv-context-sanitize": host.test_freertos_cv_context_sanitize,
    "freertos-cv-context-arm": rtos_sim.test_freertos_cv_context_arm,
    "freertos-event-bindings": host.test_freertos_event_bindings,
    "freertos-event-timeouts-sanitize": host.test_freertos_event_timeouts_sanitize,
    "freertos-event-timeouts-arm": rtos_sim.test_freertos_event_timeouts_arm,
    "nuttx-timeouts": host.test_nuttx_timeouts,
    "nuttx-timeouts-sanitize": host.test_nuttx_timeouts_sanitize,
    "eventgroup-deferred": host.test_eventgroup_deferred,
    "eventgroup-deferred-sanitize": host.test_eventgroup_deferred_sanitize,
    "eventgroup-deferred-arm": rtos_sim.test_eventgroup_deferred_arm,
    "queue-contracts": host.test_queue_contracts,
    "queue-contracts-sanitize": host.test_queue_contracts_sanitize,
    "rust-queue": host.test_rust_queue,
    "rust-queue-sanitize": host.test_rust_queue_sanitize,
    "rust-eventgroup": host.test_rust_eventgroup,
    "rust-eventgroup-sanitize": host.test_rust_eventgroup_sanitize,
    "rust-scoped": host.test_rust_scoped,
    "rust-scoped-sanitize": host.test_rust_scoped_sanitize,
    "rust-sync": host.test_rust_sync,
    "rust-sync-sanitize": host.test_rust_sync_sanitize,
    "rust-async-queue": host.test_rust_async_queue,
    "rust-async-queue-sanitize": host.test_rust_async_queue_sanitize,
    "rust-native-core": host.test_rust_native_core,
    "backend-lint": host.test_backend_lint,
    "rust-spinmutex": host.test_rust_spinmutex,
    "freertos-irq-masks": host.test_freertos_irq_masks,
    "freertos-irq-masks-sanitize": host.test_freertos_irq_masks_sanitize,
    "freertos-irq-bindings": host.test_freertos_irq_bindings,
    "freertos-irq-bindings-sanitize": host.test_freertos_irq_bindings_sanitize,
    "rust-spinmutex-sanitize": host.test_rust_spinmutex_sanitize,
    "rust-async-sem": host.test_rust_async_sem,
    "rust-async-sem-sanitize": host.test_rust_async_sem_sanitize,
    "cpp-infer": host.test_cpp_infer,
    "cpp-infer-sanitize": host.test_cpp_infer_sanitize,
    "rust-infer": host.test_rust_infer,
    "rust-infer-sanitize": host.test_rust_infer_sanitize,
    "rust-i2c": host.test_rust_i2c,
    "rust-async-spi": host.test_rust_async_spi,
    "infer-admission": host.test_infer_admission,
    "infer-admission-sanitize": host.test_infer_admission_sanitize,
    "infer-target": rtos_sim.test_infer_target,
    "rust-async-i2c": host.test_rust_async_i2c,
    "rust-async-i2c-arm": partial(rtos_sim._rust_async_arm, bus="i2c"),
    "rust-async-spi-arm": partial(rtos_sim._rust_async_arm, bus="spi"),
    "i2c-retirement-freertos": partial(rtos_sim._retirement_freertos, bus="i2c"),
    "i2c-retirement-zephyr": partial(rtos_sim._retirement_zephyr, bus="i2c"),
    "i2c-retirement-nuttx": partial(rtos_sim._retirement_nuttx, bus="i2c"),
    "qemu-nuttx-zh-realloc": rtos_sim.test_qemu_nuttx_zh_realloc,
    "i2c-native-arm": rtos_sim.test_i2c_native_arm,
    "i2c-native-zephyr": rtos_sim.test_i2c_native_zephyr,
    "spi-retirement-freertos": partial(rtos_sim._retirement_freertos, bus="spi"),
    "spi-retirement-zephyr": partial(rtos_sim._retirement_zephyr, bus="spi"),
    "spi-retirement-nuttx": partial(rtos_sim._retirement_nuttx, bus="spi"),
    "rust-coverage": host.test_rust_coverage,
    "zig": host.test_zig,
    "zig-infer": host.test_zig_infer,
    "zig-zeroheap": host.test_zig_zeroheap,
    "zig-debug": host.test_zig_debug,
    "nuttx": rtos_sim.test_nuttx,
    "nuttx-sanitize": rtos_sim.test_nuttx_sanitize,
    "nuttx-startup": rtos_sim.test_nuttx_startup,
    "zephyr": rtos_sim.test_zephyr,
    "qemu-freertos": rtos_sim.test_qemu_freertos,
    "qemu-freertos-zeroheap": rtos_sim.test_qemu_freertos_zeroheap,
    "qemu-freertos-coverage": rtos_sim.test_qemu_freertos_coverage,
    "qemu-nuttx": rtos_sim.test_qemu_nuttx,
    "qemu-nuttx-zeroheap": rtos_sim.test_qemu_nuttx_zeroheap,
    "qemu-nuttx-cpuload": rtos_sim.test_qemu_nuttx_cpuload,
    "qemu-nuttx-kasan": rtos_sim.test_qemu_nuttx_kasan,
    "qemu-zephyr": rtos_sim.test_qemu_zephyr,
    "qemu-zephyr-zeroheap": rtos_sim.test_qemu_zephyr_zeroheap,
    "qemu-freertos-trace": partial(rtos_sim._test_qemu_trace, rtos="freertos"),
    "qemu-nuttx-trace": partial(rtos_sim._test_qemu_trace, rtos="nuttx"),
    "qemu-zephyr-trace": partial(rtos_sim._test_qemu_trace, rtos="zephyr"),
    "kconfig-matrix-freertos": partial(rtos_sim._test_kconfig_matrix, rtos="freertos"),
    "kconfig-matrix-nuttx": partial(rtos_sim._test_kconfig_matrix, rtos="nuttx"),
    "kconfig-matrix-zephyr": partial(rtos_sim._test_kconfig_matrix, rtos="zephyr"),
    **linux.LINUX_TARGETS,
    "renode-stm32f746-freertos": rtos_sim.test_renode_stm32f746_freertos,
    "renode-stm32f746-freertos-zeroheap": rtos_sim.test_renode_stm32f746_freertos_zeroheap,
    "renode-stm32f746-zephyr": rtos_sim.test_renode_stm32f746_zephyr,
    "renode-stm32f746-zephyr-zeroheap": rtos_sim.test_renode_stm32f746_zephyr_zeroheap,
    "renode-stm32f746-nuttx": rtos_sim.test_renode_stm32f746_nuttx,
    "renode-stm32f746-nuttx-zeroheap": rtos_sim.test_renode_stm32f746_nuttx_zeroheap,
    # Hardware-in-the-loop targets — manual only.  Deliberately absent
    # from any group list below so `ove test all` and CI never run them.
    "hw-stm32f746-freertos": hardware.test_hw_stm32f746_freertos,
    "hw-stm32f746-freertos-zeroheap": hardware.test_hw_stm32f746_freertos_zeroheap,
    "hw-stm32f746-zephyr": hardware.test_hw_stm32f746_zephyr,
    "hw-stm32f746-zephyr-zeroheap": hardware.test_hw_stm32f746_zephyr_zeroheap,
    "hw-stm32f746-nuttx": hardware.test_hw_stm32f746_nuttx,
    "hw-stm32f746-nuttx-zeroheap": hardware.test_hw_stm32f746_nuttx_zeroheap,
}

test_i2c_retirement_zephyr = TEST_TARGETS["i2c-retirement-zephyr"]

# Grouped test sets
SIM_TESTS = ["lxp-layout-config", "stub", "cpp", "rust", "rust-lvgl", "zig", "nuttx", "zephyr"]
QEMU_TESTS = ["qemu-freertos", "qemu-freertos-zeroheap", "qemu-nuttx",
               "qemu-nuttx-zeroheap", "qemu-nuttx-cpuload", "qemu-nuttx-kasan",
               "qemu-zephyr", "qemu-zephyr-zeroheap",
               "qemu-freertos-trace", "qemu-nuttx-trace", "qemu-zephyr-trace",
               "kconfig-matrix-freertos", "kconfig-matrix-nuttx", "kconfig-matrix-zephyr"]
RENODE_TESTS = ["renode-stm32f746-freertos",
                "renode-stm32f746-freertos-zeroheap",
                "renode-stm32f746-zephyr",
                "renode-stm32f746-zephyr-zeroheap",
                "renode-stm32f746-nuttx",
                "renode-stm32f746-nuttx-zeroheap"]
# HW_TESTS is deliberately a separate group, NOT included in `all`.
# Invoke via `ove test hw` (or by individual name) — the user must
# have a board attached and OVE_HW_SERIAL_PORT set.
HW_TESTS = ["hw-stm32f746-freertos",
            "hw-stm32f746-freertos-zeroheap",
            "hw-stm32f746-zephyr",
            "hw-stm32f746-zephyr-zeroheap",
            "hw-stm32f746-nuttx",
            "hw-stm32f746-nuttx-zeroheap"]


def _save_terminal():
    """Save terminal settings; returns state or None if not a tty."""
    try:
        import termios
        fd = sys.stdin.fileno()
        return termios.tcgetattr(fd)
    except Exception:
        return None


def _restore_terminal(state):
    """Restore terminal settings saved by _save_terminal."""
    if state is None:
        return
    try:
        import termios
        fd = sys.stdin.fileno()
        termios.tcsetattr(fd, termios.TCSADRAIN, state)
    except Exception:
        pass


def cmd_test(args):
    """CLI entry point for 'ove test [name]'."""
    ove_dir = find_ove_dir()
    output_dir = os.path.join(ove_dir, "output")
    term_state = _save_terminal()

    names = args.names if args.names else SIM_TESTS

    # Expand group names
    expanded = []
    for n in names:
        if n == "all":
            # Intentionally excludes HW_TESTS — those need a board.
            expanded.extend(SIM_TESTS + QEMU_TESTS + RENODE_TESTS)
        elif n == "qemu":
            expanded.extend(QEMU_TESTS)
        elif n == "sim":
            expanded.extend(SIM_TESTS)
        elif n == "renode":
            expanded.extend(RENODE_TESTS)
        elif n == "hw":
            expanded.extend(HW_TESTS)
        else:
            expanded.append(n)

    results = []
    any_failed = False
    try:
        for name in expanded:
            func = TEST_TARGETS.get(name)
            if not func:
                logger.error(f"unknown test target '{name}'")
                print(f"Available: {', '.join(sorted(TEST_TARGETS.keys()))}")
                sys.exit(1)
            result = func(ove_dir, output_dir)
            if result:
                results.append(result)
                # A populated failed_names with failed==0 can occur when
                # _parse_cmocka captured a failure it couldn't fold into the
                # integer count (a cmocka GROUP SETUP/TEARDOWN error, which
                # cmocka reports as total_errors not total_failed) or a
                # driver appended a "<...>" marker. Treat that as a real
                # failure too — never let names-without-count slip past.
                if result.failed == 0 and result.failed_names:
                    result.failed = len(result.failed_names)
                if result.failed > 0:
                    any_failed = True
    finally:
        _restore_terminal(term_state)

    # Print summary table
    if results:
        print()
        print(f"{'Suite':<25} {'Passed':>8} {'Failed':>8} {'Skipped':>8}")
        print("-" * 51)
        total_p = total_f = total_s = 0
        for r in results:
            print(f"{r.suite:<25} {r.passed:>8} {r.failed:>8} {r.skipped:>8}")
            total_p += r.passed
            total_f += r.failed
            total_s += r.skipped
        print("-" * 51)
        print(f"{'TOTAL':<25} {total_p:>8} {total_f:>8} {total_s:>8}")

    if getattr(args, "json", False):
        import json
        json.dump({
            "suites": [
                {"suite": r.suite, "passed": r.passed, "failed": r.failed,
                 "skipped": r.skipped, "failed_names": r.failed_names}
                for r in results
            ],
            "total": {
                "passed": sum(r.passed for r in results),
                "failed": sum(r.failed for r in results),
                "skipped": sum(r.skipped for r in results),
            },
            "ok": not any_failed,
        }, sys.stdout, indent=2)
        print()

    if any_failed:
        # Print failed test names grouped by suite
        all_failures = []
        for r in results:
            if r.failed_names:
                all_failures.extend(
                    f"  {r.suite}: {name}" for name in r.failed_names)
            elif r.failed > 0 and not r.failed_names:
                all_failures.append(f"  {r.suite}: ({r.failed} failure(s))")
        if all_failures:
            print()
            print("Failed tests:")
            for line in all_failures:
                print(line)
        sys.exit(1)
