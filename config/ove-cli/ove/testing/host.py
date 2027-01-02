# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Host tests and binding checks."""

import logging
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
from itertools import product
from pathlib import Path

from .. import download
from ..utils import CARGO_CLIPPY_COMMAND, run, nproc
from ..appgen import generate_app_kconfig
from ..boardgen import generate_board_kconfig
from ..manifest import load_manifest

from .common import (
    TestResults,
    _cmake_build,
    _ctest_suite,
    _kconfig_srctree,
    _lcov_filter_ove_sources,
    _lxp_env,
    _parse_cmocka,
    _run_extra_binaries,
    _run_owned_test_process,
    _run_test_binary,
    _summary_failures,
)

logger = logging.getLogger("ove")


def test_stub(ove_dir, output_dir):
    """Build and run stub backend tests."""
    build = os.path.join(output_dir, "tests", "stub")
    logger.info("Building stub tests")
    _cmake_build(os.path.join(ove_dir, "tests"), build, env=_lxp_env(ove_dir))
    logger.info("Running stub tests")
    results = _run_test_binary([os.path.join(build, "ove_test_stub")], "stub", summary=True)
    # TLS client tests (heap and zero-heap) and the httpd WebSocket tests:
    # binaries of their own (tests/CMakeLists.txt).
    _run_extra_binaries(build, ("ove_test_net_tls", "ove_test_net_tls_zh",
                                "ove_test_spi_stm32", "ove_test_spi_nuttx",
                                "ove_test_spi_retire_heap", "ove_test_spi_retire_zero",
                                "ove_test_i2c_front_heap", "ove_test_i2c_front_zero", "ove_test_i2c_nuttx",
                                "ove_test_i2c_retire_heap", "ove_test_i2c_retire_zero",
                                "ove_test_mqtt_heap", "ove_test_mqtt_zh",
                                "ove_test_mqtt_no_tls", "ove_test_mqtt_zh_no_tls",
                                "ove_test_mqtt_wide", "ove_test_mqtt_varint",
                                "ove_test_mqtt_small_rx", "ove_test_mqtt_zh_small_rx",
                                "ove_test_qemu_audio", "ove_test_sim_audio",
                                "ove_test_httpd_ws", "ove_test_nvs_default",
                                "ove_test_nvs_custom", "ove_test_nvs_full",
                                "ove_test_trace_ring", "ove_test_trace_ring_preempt",
                                "ove_test_trace_ring_tsan", "ove_test_timer_init_tsan",
                                "ove_test_arm_backtrace", "ove_test_systick_q32",
                                "ove_test_state_track_read",
                                "ove_test_sim_shm_backpressure",
                                "ove_test_sim_profiler_refused",
                                "ove_test_trace_kthread",
                                "ove_test_nuttx_note",
                                "ove_test_trace_api",
                                "ove_test_trace_cpp",
                                "ove_test_sim_trace_refused"), "stub", results)
    return results


def _sanitize_extra_args(flags):
    return [
        f"-DCMAKE_C_FLAGS={flags}",
        f"-DCMAKE_CXX_FLAGS={flags}",
        f"-DCMAKE_EXE_LINKER_FLAGS={flags}",
        "-DCMAKE_BUILD_TYPE=Debug",
    ]


def _stub_sanitize(ove_dir, output_dir, *, zero_heap):
    """Shared body for the heap and zero-heap UBSan+ASan stub runs."""
    label = "stub-sanitize-zh" if zero_heap else "stub-sanitize"
    build = os.path.join(output_dir, "tests",
                         "stub_sanitize_zh" if zero_heap else "stub_sanitize")
    sanitize_flags = (
        "-fsanitize=undefined,address "
        "-fno-omit-frame-pointer "
        "-fno-sanitize-recover=all"
    )
    # Zero-heap twin: define CONFIG_OVE_ZERO_HEAP so every object routes
    # through the static-storage *_init() APIs instead of the heap *_create()
    # path the default run exercises.  Passed as a -D inside CMAKE_C_FLAGS so
    # it reaches every translation unit — same effect as the
    # ove_test_stub_coverage_zh target in tests/CMakeLists.txt, but under
    # ASan+UBSan rather than gcov.
    if zero_heap:
        sanitize_flags += " -DCONFIG_OVE_ZERO_HEAP=1"
    mode = "zero-heap" if zero_heap else "heap"
    logger.info("Building C stub tests (%s) with -fsanitize=undefined,address",
                mode)
    _cmake_build(os.path.join(ove_dir, "tests"), build,
                 extra_args=_sanitize_extra_args(sanitize_flags),
                 env=_lxp_env(ove_dir))
    logger.info("Running C stub tests (%s) under sanitizers", mode)
    env = dict(os.environ)
    env["UBSAN_OPTIONS"] = "halt_on_error=1:print_stacktrace=1"
    env["ASAN_OPTIONS"] = "halt_on_error=1:detect_leaks=1:strict_string_checks=1"
    results = _run_test_binary(
        [os.path.join(build, "ove_test_stub")], label, env=env, summary=True)
    _run_extra_binaries(build, ("ove_test_mqtt_heap", "ove_test_mqtt_zh",
                                "ove_test_spi_stm32", "ove_test_spi_nuttx",
                                "ove_test_spi_retire_heap", "ove_test_spi_retire_zero",
                                "ove_test_i2c_front_heap", "ove_test_i2c_front_zero", "ove_test_i2c_nuttx",
                                "ove_test_i2c_retire_heap", "ove_test_i2c_retire_zero",
                                "ove_test_mqtt_no_tls", "ove_test_mqtt_zh_no_tls",
                                "ove_test_mqtt_wide", "ove_test_mqtt_varint",
                                "ove_test_mqtt_small_rx", "ove_test_mqtt_zh_small_rx",
                                "ove_test_qemu_audio", "ove_test_sim_audio",
                                "ove_test_httpd_ws", "ove_test_nvs_default",
                                "ove_test_nvs_custom", "ove_test_nvs_full"),
                        label, results, env=env)
    return results


def test_stub_sanitize(ove_dir, output_dir):
    """Build C-side stub tests with UBSan + ASan, then run them.

    Direct analog of `test_cpp_sanitize` and the Rust `make miri` job —
    catches UB at the substrate layer (uninitialized reads, OOB writes,
    use-after-free, signed overflow, alignment violations) on the host
    POSIX target without needing an embedded toolchain.
    """
    return _stub_sanitize(ove_dir, output_dir, zero_heap=False)


def test_stub_sanitize_zh(ove_dir, output_dir):
    """UBSan + ASan over the zero-heap (static-storage) stub build.

    The default sanitize run exercises only the heap *_create() path; this
    twin defines CONFIG_OVE_ZERO_HEAP so the *_init() static-storage APIs
    (mutex/sem/queue/timer/workqueue/stream/eventgroup/...) are checked for
    UAF/UB too — they otherwise get only -O0 gcov coverage, no sanitizer.
    """
    return _stub_sanitize(ove_dir, output_dir, zero_heap=True)


def test_stub_tsan(ove_dir, output_dir):
    """Build C-side stub tests with ThreadSanitizer, then run them.

    TSan catches data races (concurrent unsynchronized access to
    shared memory) that UBSan + ASan miss.  TSan is mutually exclusive
    with ASan (both override malloc) so it lives in its own build, and
    we explicitly turn off the tests/CMakeLists.txt asan-variant target
    that would otherwise pick up the thread flag and conflict.
    """
    build = os.path.join(output_dir, "tests", "stub_tsan")
    flags = (
        "-fsanitize=thread -fno-omit-frame-pointer -fno-sanitize-recover=all"
    )
    logger.info("Building C stub tests with -fsanitize=thread")
    extra = _sanitize_extra_args(flags)
    extra.append("-DOVE_TEST_BUILD_ASAN=OFF")
    _cmake_build(os.path.join(ove_dir, "tests"), build, extra_args=extra,
                 env=_lxp_env(ove_dir))
    logger.info("Running C stub tests under TSan")
    env = dict(os.environ)
    # report_thread_leaks=0: tests that intentionally let threads finish
    # without explicit join trip TSan's leak bookkeeping; that's a test-
    # harness artefact, not a real issue.  All race-detection categories
    # remain on.
    env["TSAN_OPTIONS"] = ("halt_on_error=1:second_deadlock_stack=1:"
                           "report_thread_leaks=0")
    results = _run_test_binary(
        [os.path.join(build, "ove_test_stub")], "stub-tsan", env=env, summary=True)
    # The httpd WebSocket tests send from other threads on purpose.
    _run_extra_binaries(build, ("ove_test_httpd_ws",), "stub-tsan", results,
                        env=env)
    return results


def test_stub_msan(ove_dir, output_dir):
    """Build C-side stub tests with MemorySanitizer, then run them.

    MSan catches uninitialized-memory reads — bugs UBSan/ASan don't
    see and `-Wmaybe-uninitialized` only catches at compile time when
    flow is statically obvious.  MSan requires every linked TU
    (including any C deps that read memory the test wrote) to be
    instrumented; on Ubuntu the system libc isn't, so suppressions
    are expected for libc internals.  C-only — libstdc++/libc++ are
    rarely msan-instrumented on stock distros, so we don't extend
    this to the C++ wrapper tests.
    """
    if not shutil.which("clang"):
        logger.warning("Cannot run test-stub-msan: clang not installed")
        if os.environ.get("CI"):
            return TestResults(suite="stub-msan", failed=1,
                               failed_names=["<clang not installed>"])
        return TestResults(suite="stub-msan", skipped=1)
    build = os.path.join(output_dir, "tests", "stub_msan")
    flags = (
        "-fsanitize=memory -fsanitize-memory-track-origins=2 "
        "-fno-omit-frame-pointer -fno-sanitize-recover=all"
    )
    extra_args = [
        "-DCMAKE_C_COMPILER=clang",
        "-DCMAKE_CXX_COMPILER=clang++",
        f"-DCMAKE_C_FLAGS={flags}",
        f"-DCMAKE_CXX_FLAGS={flags}",
        f"-DCMAKE_EXE_LINKER_FLAGS={flags}",
        "-DCMAKE_BUILD_TYPE=Debug",
        "-DOVE_TEST_BUILD_ASAN=OFF",
    ]
    logger.info("Building C stub tests with -fsanitize=memory (clang)")
    _cmake_build(os.path.join(ove_dir, "tests"), build, extra_args=extra_args,
                 env=_lxp_env(ove_dir))
    logger.info("Running C stub tests under MSan")
    env = dict(os.environ)
    # halt_on_error: any uninit-read aborts.  exit_code=1 ensures the test
    # runner sees a failure even if MSan would otherwise just warn.
    env["MSAN_OPTIONS"] = "halt_on_error=1:exit_code=1:print_stats=0"
    return _run_test_binary(
        [os.path.join(build, "ove_test_stub")], "stub-msan", env=env, summary=True)


def test_cpp(ove_dir, output_dir):
    """Build and run C++ binding tests."""
    build = os.path.join(output_dir, "tests", "cpp")
    logger.info("Building C++ tests")
    _cmake_build(os.path.join(ove_dir, "tests", "cpp"), build)
    logger.info("Running C++ tests")
    return _run_test_binary([os.path.join(build, "ove_test_cpp")], "cpp", summary=True)


def _fetch_freertos_posix_deps(ove_dir):
    """Fetch the pinned FreeRTOS kernel and CMocka for the host lanes."""
    try:
        kernel = download.ensure_freertos_kernel(ove_dir)
        download.ensure_cmocka(ove_dir)
    except SystemExit:
        return None
    return kernel


def test_cpp_freertos_posix(ove_dir, output_dir):
    """Run the C++ mutex suite on the FreeRTOS GCC/Posix port in both heap modes."""
    result = TestResults(suite="cpp-freertos-posix")
    kernel = _fetch_freertos_posix_deps(ove_dir)
    if kernel is None:
        result.failed = 1
        return result
    source = os.path.join(ove_dir, "tests", "sim", "freertos-posix")
    for suffix, zero_heap, mode in (("", "OFF", "heap"), ("_zh", "ON", "zero-heap")):
        build = Path(output_dir) / "tests" / f"cpp_freertos_posix{suffix}"
        logger.info("Building and running C++ FreeRTOS POSIX tests (%s)", mode)
        _cmake_build(source, str(build), ["-DFREERTOS_PATH=" + kernel, "-DOVE_ZERO_HEAP=" + zero_heap])
        log = build / "run.log"
        with log.open("w") as stream:
            rc = _run_owned_test_process([build / "ove_test_cpp_freertos_posix"],
                                         env=dict(os.environ), timeout=60, stdout=stream)
        stdout = log.read_text(errors="replace")
        print(stdout, end="", flush=True)
        parsed = _parse_cmocka(stdout)
        summary = _summary_failures(stdout)
        if summary is None:
            parsed.failed_names.append(f"<{mode}: no completion summary>")
        if rc != 0 and not parsed.failed_names:
            parsed.failed_names.append(f"<{mode}: exit {rc}>")
        result.passed += parsed.passed
        result.failed += max(parsed.failed, summary or 0, int(bool(parsed.failed_names)))
        result.failed_names.extend(parsed.failed_names)
        if zero_heap == "OFF":
            for exe, label in (("ove_test_freertos_libc_malloc", "FreeRTOS libc realloc ASan"),
                               ("ove_test_freertos_posix_alloc", "FreeRTOS concurrent malloc ASan"),
                               ("ove_test_freertos_cxx_new", "FreeRTOS aligned operator new")):
                rc = _run_owned_test_process([build / exe], env=dict(os.environ), timeout=60)
                result.passed += int(rc == 0)
                result.failed += int(rc != 0)
                if rc != 0:
                    result.failed_names.append(f"<{label}: exit {rc}>")
    return result


def _cpp_sanitize(ove_dir, output_dir, *, zero_heap):
    """Shared body for the heap and zero-heap UBSan+ASan C++ runs."""
    label = "cpp-sanitize-zh" if zero_heap else "cpp-sanitize"
    build = os.path.join(output_dir, "tests",
                         "cpp_sanitize_zh" if zero_heap else "cpp_sanitize")
    sanitize_flags = (
        "-fsanitize=undefined,address "
        "-fno-omit-frame-pointer "
        "-fno-sanitize-recover=all"
    )
    # Zero-heap twin: define CONFIG_OVE_ZERO_HEAP so the C++ wrappers route
    # through the static-storage *_init() APIs instead of the heap path the
    # default run exercises.  Passed as a -D inside CMAKE_CXX_FLAGS (via
    # _sanitize_extra_args) so it reaches every TU — same effect as the
    # ove_test_cpp_coverage_zh target, but under ASan+UBSan rather than gcov.
    if zero_heap:
        sanitize_flags += " -DCONFIG_OVE_ZERO_HEAP=1"
    mode = "zero-heap" if zero_heap else "heap"
    logger.info("Building C++ tests (%s) with -fsanitize=undefined,address",
                mode)
    _cmake_build(os.path.join(ove_dir, "tests", "cpp"), build,
                 extra_args=_sanitize_extra_args(sanitize_flags))
    logger.info("Running C++ tests (%s) under sanitizers", mode)
    env = dict(os.environ)
    # halt_on_error: any sanitizer hit aborts immediately so the test
    # runner sees a non-zero exit.  detect_leaks: catch leaks at exit.
    env["UBSAN_OPTIONS"] = "halt_on_error=1:print_stacktrace=1"
    env["ASAN_OPTIONS"] = "halt_on_error=1:detect_leaks=1:strict_string_checks=1"
    return _run_test_binary(
        [os.path.join(build, "ove_test_cpp")], label, env=env, summary=True)


def test_cpp_sanitize(ove_dir, output_dir):
    """Build C++ tests with UBSan + ASan, then run them.

    Direct analog of the Rust `make miri` job — catches binding-side UB
    (uninitialized reads, use-after-free, alignment violations, integer
    overflow under signed-overflow rules) on the host POSIX target,
    without needing an embedded toolchain.

    The firmware-side `OVE_CXX_NOEXCEPT_NORTTI` build profile does not
    apply here — host tests build with full C++ runtime so sanitizer
    libs link cleanly.
    """
    return _cpp_sanitize(ove_dir, output_dir, zero_heap=False)


def test_cpp_sanitize_zh(ove_dir, output_dir):
    """UBSan + ASan over the zero-heap (static-storage) C++ build.

    The default C++ sanitize run exercises only the heap path; this twin
    defines CONFIG_OVE_ZERO_HEAP so the binding's *_init() static-storage
    constructors are checked for UAF/UB too — they otherwise get only -O0
    gcov coverage (ove_test_cpp_coverage_zh), no sanitizer.  C analog:
    test_stub_sanitize_zh.
    """
    return _cpp_sanitize(ove_dir, output_dir, zero_heap=True)


def test_cpp_tsan(ove_dir, output_dir):
    """Build C++ tests with ThreadSanitizer, then run them.

    Companion to test_stub_tsan — catches races in the C++ RAII wrapper
    layer (e.g. a Mutex moved across threads, an Event whose `signal()`
    races with `wait()` due to a missed memory barrier in a stub).
    Mutually exclusive with ASan; lives in its own build dir.
    """
    build = os.path.join(output_dir, "tests", "cpp_tsan")
    flags = (
        "-fsanitize=thread -fno-omit-frame-pointer -fno-sanitize-recover=all"
    )
    logger.info("Building C++ tests with -fsanitize=thread")
    _cmake_build(os.path.join(ove_dir, "tests", "cpp"), build,
                 extra_args=_sanitize_extra_args(flags))
    logger.info("Running C++ tests under TSan")
    env = dict(os.environ)
    env["TSAN_OPTIONS"] = ("halt_on_error=1:second_deadlock_stack=1:"
                           "report_thread_leaks=0")
    return _run_test_binary(
        [os.path.join(build, "ove_test_cpp")], "cpp-tsan", env=env, summary=True)


def _llvm_major(cmd, pattern):
    """LLVM major version a tool reports, or None if it can't be read."""
    try:
        out = subprocess.check_output(cmd, text=True,
                                      stderr=subprocess.STDOUT)
    except (OSError, subprocess.CalledProcessError):
        return None
    m = re.search(pattern, out)
    return int(m.group(1)) if m else None


def _rust_test_env(ove_dir, output_dir, target_dir, *, zero_heap=False):
    """Return (rust_dir, env) set up to build tests/rust/ against the
    rust_stub CMake library. test_rust, test_rust_coverage and
    test_rust_zeroheap use this.

    zero_heap=True builds the stub with CONFIG_OVE_ZERO_HEAP and points
    OVE_GEN_DIR at a generated ove_config.h carrying that define, so both the
    ove crate and the test crate light up their zero-heap (`zero_heap` cfg)
    static-storage paths against a matching stub. build.rs text-greps the
    config, so the define must be literal (not pulled in via #include)."""
    suffix = "_zh" if zero_heap else ""
    stub_build = os.path.join(output_dir, "tests", "rust_stub" + suffix)
    _cmake_build(
        os.path.join(ove_dir, "tests", "rust", "stub_cmake"),
        stub_build,
        extra_args=(["-DOVE_STUB_ZERO_HEAP=ON"] if zero_heap else None))

    gen_dir = os.path.join(ove_dir, "tests")
    if zero_heap:
        gen_dir = os.path.join(output_dir, "tests", "rust_zh_gen")
        os.makedirs(gen_dir, exist_ok=True)
        with open(os.path.join(ove_dir, "tests", "ove_config.h")) as f:
            base_cfg = f.read()
        zh_cfg = base_cfg.replace(
            "#endif /* OVE_CONFIG_H */",
            "#define CONFIG_OVE_ZERO_HEAP 1\n\n#endif /* OVE_CONFIG_H */")
        with open(os.path.join(gen_dir, "ove_config.h"), "w") as f:
            f.write(zh_cfg)

    rust_dir = os.path.join(ove_dir, "tests", "rust")
    env = dict(os.environ)
    env.update({
        "OVE_DIR": ove_dir,
        "OVE_GEN_DIR": gen_dir,
        "RUST_IS_NATIVE": "1",
        "STUB_LIB_DIR": stub_build,
        "OVE_STORAGE_SIZES": os.path.join(stub_build,
                                               "ove_storage_sizes.env"),
        "CARGO_TARGET_DIR": target_dir,
    })
    env["RUSTFLAGS"] = (env.get("RUSTFLAGS", "").strip() +
                        " --cfg ove_test").strip()
    return rust_dir, env


def _run_rust_uart(ove_dir, output_dir, result, *, zero_heap):
    """Run the UART binding with the same native fixture as Zig."""
    suffix = "_zh" if zero_heap else ""
    native = os.path.join(output_dir, "tests", "rust_uart_c" + suffix)
    _cmake_build(os.path.join(ove_dir, "tests", "rust_uart"), native,
                 extra_args=["-DOVE_ZERO_HEAP=" + ("ON" if zero_heap else "OFF")])
    env = dict(os.environ)
    env.pop("DOCS_RS", None)
    env.update({
        "OVE_DIR": ove_dir,
        "OVE_GEN_DIR": native,
        "RUST_IS_NATIVE": "1",
        "OVE_STORAGE_SIZES": os.path.join(native, "ove_storage_sizes.env"),
        "CARGO_TARGET_DIR": os.path.join(output_dir, "tests", "rust_uart" + suffix),
    })
    rc = _run_owned_test_process(
        ["cargo", "run", "--release", "--locked", "--manifest-path",
         os.path.join(ove_dir, "tests", "rust", "Cargo.toml"),
         "--features", "uart", "--bin", "uart"], env=env, timeout=180)
    if rc == 0:
        result.passed += 1
    else:
        logger.error("Rust UART contracts failed with status %d", rc)
        result.failed += 1
        result.failed_names.append("uart")


def test_rust(ove_dir, output_dir):
    """Build and run Rust tests."""
    target_dir = os.path.join(output_dir, "tests", "rust")
    logger.info("Building Rust stub library")
    rust_dir, env = _rust_test_env(ove_dir, output_dir, target_dir)
    logger.info("Building Rust tests")
    run(["cargo", "build", "--release"], env=env, cwd=rust_dir)
    logger.info("Running Rust tests")
    result = _run_test_binary(
        [os.path.join(target_dir, "release", "ove-tests")], "rust", summary=True)
    _run_rust_uart(ove_dir, output_dir, result, zero_heap=False)
    return result


def test_rust_freertos_posix(ove_dir, output_dir):
    """Run the Rust semaphore suite on the FreeRTOS GCC/Posix port."""
    suite = "rust-freertos-posix"
    kernel = _fetch_freertos_posix_deps(ove_dir)
    if kernel is None:
        return TestResults(suite=suite, failed=1)

    output = Path(output_dir).resolve() / "tests"
    provider, target = output / "rust_freertos_posix_provider", output / "rust_freertos_posix"
    sim = Path(ove_dir) / "tests" / "sim"
    logger.info("Building Rust FreeRTOS POSIX provider")
    _cmake_build(str(sim / "freertos-posix"), str(provider),
                 ["-DFREERTOS_PATH=" + kernel, "-DOVE_ZERO_HEAP=OFF"])

    env = dict(os.environ)
    env.pop("DOCS_RS", None)
    env.update(OVE_DIR=ove_dir, OVE_GEN_DIR=str(sim / "freertos-qemu"), RUST_IS_NATIVE="1",
               OVE_STORAGE_SIZES=str(provider / "ove_storage_sizes.env"),
               FREERTOS_POSIX_LIB_DIR=str(provider), CARGO_TARGET_DIR=str(target))
    cargo = ["cargo", "build", "--locked", "--release", "--manifest-path",
             Path(ove_dir) / "tests" / "rust" / "Cargo.toml",
             "--features", "freertos-posix", "--bin", "freertos-posix"]
    logger.info("Building Rust FreeRTOS POSIX tests")
    rc = _run_owned_test_process(cargo, env=env, timeout=600)
    if rc != 0:
        return TestResults(suite=suite, failed=1, failed_names=[f"<cargo build: exit {rc}>"])

    logger.info("Running Rust FreeRTOS POSIX tests")
    log = target / "run.log"
    with log.open("w") as stream:
        rc = _run_owned_test_process([target / "release" / "freertos-posix"],
                                     env=env, timeout=60, stdout=stream)
    stdout = log.read_text(errors="replace")
    print(stdout, end="", flush=True)
    result = _parse_cmocka(stdout)
    result.suite = suite
    summary = re.search(r"^=== Summary: (\d+) passed, (\d+) failed ===$", stdout, re.MULTILINE)
    if summary is None:
        result.failed_names.append("<no completion summary>")
    else:
        result.passed = int(summary[1])
        result.failed = max(result.failed, int(summary[2]))
    if rc != 0 and not result.failed_names:
        result.failed_names.append(f"<exit {rc}>")
    result.failed = max(result.failed, int(bool(result.failed_names)))
    return result


def _test_rust_async(ove_dir, output_dir, short, program, doc_filter, sanitize=False):
    """Run one async wake program, and its doctests, in heap and zero-heap profiles."""
    result = TestResults(suite=f"rust-async-{short}" + ("-sanitize" if sanitize else ""))
    for zero in (False, True):
        mode = "zero" if zero else "heap"
        base = Path(output_dir) / "tests" / f"rust_async_{short}" / (mode + ("-san" if sanitize else ""))
        native, generated, target = base / "native", base / "generated", base / "cargo"
        generated.mkdir(parents=True, exist_ok=True)
        config = (Path(ove_dir) / "tests" / "ove_config.h").read_text()
        if zero:
            config = config.replace("#endif /* OVE_CONFIG_H */",
                                    "#define CONFIG_OVE_ZERO_HEAP 1\n#endif /* OVE_CONFIG_H */")
        config_path = generated / "ove_config.h"
        if not config_path.exists() or config_path.read_text() != config:
            config_path.write_text(config)
        env = dict(os.environ)
        env.pop("DOCS_RS", None)
        env.update(OVE_DIR=ove_dir, OVE_GEN_DIR=str(generated), RUST_IS_NATIVE="1",
                   STUB_LIB_DIR=str(native), CARGO_TARGET_DIR=str(target),
                   OVE_STORAGE_SIZES=str(native / "ove_storage_sizes.env"))
        configure = ["cmake", "-S", os.path.join(ove_dir, "tests", "rust", "stub_cmake"),
                     "-B", str(native), "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON",
                     "-DOVE_STUB_CONFIG_DIR=" + str(generated),
                     "-DOVE_STUB_ZERO_HEAP=" + ("ON" if zero else "OFF")]
        build = ["cmake", "--build", str(native), "--target", "ove_stub", "storage_sizes",
                 "--parallel", str(nproc())]
        cargo = ["cargo", "build", "--locked", "--release", "--manifest-path",
                 os.path.join(ove_dir, "tests", "rust", "Cargo.toml"),
                 "--features", program, "--bin", program]
        runs = []
        if sanitize:
            configure.append("-DCMAKE_C_FLAGS=-fsanitize=address,undefined "
                             "-fno-omit-frame-pointer -fno-sanitize-recover=all")
            env.update(RUSTC_BOOTSTRAP="1",
                       RUSTFLAGS=env.get("RUSTFLAGS", "") + " -Zsanitizer=address "
                       "-Cforce-frame-pointers=yes -Clink-arg=-lubsan",
                       ASAN_OPTIONS="detect_leaks=1:halt_on_error=1",
                       UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1", LSAN_OPTIONS="exitcode=23")
            cargo += ["--target", "x86_64-unknown-linux-gnu"]
            target = target / "x86_64-unknown-linux-gnu"
        else:
            # A mistyped fence such as compile-fail only warns and skips the block.
            env["RUSTDOCFLAGS"] = (env.get("RUSTDOCFLAGS", "") +
                                   " -D rustdoc::invalid_codeblock_attributes").strip()
            runs.append(("doctests", ["cargo", "test", "--locked", "--doc", "--manifest-path",
                                      os.path.join(ove_dir, "bindings", "rust", "ove", "Cargo.toml"),
                                      "--no-default-features", "--features", "std,async", "--", doc_filter], 300))
        runs.append(("program", [str(target / "release" / program)], 30))
        if any(_run_owned_test_process(command, env=env, timeout=300) != 0
               for command in (configure, build, cargo)):
            result.failed += 1
            result.failed_names.append(mode + "/build")
            continue
        for label, command, timeout in runs:
            log = base / (label + ".log")
            with log.open("wb") as stream:
                rc = _run_owned_test_process(command, env=env, timeout=timeout, stdout=stream)
            text = log.read_text(errors="backslashreplace")
            # A filtered doctest run exits 0 when nothing matches the filter.
            ok = rc == 0 and (label == "program" or bool(re.search(r"^test result: ok\. [1-9]", text, re.M)
                                                          and not re.search(r"[1-9]\d* ignored;", text)))
            if not ok:
                print(text, end="")
                result.failed_names.append(f"{mode}/{label}")
            result.passed += int(ok)
            result.failed += int(not ok)
    result.failed += int(result.passed == 0)
    return result


def test_rust_async_queue(ove_dir, output_dir):
    return _test_rust_async(ove_dir, output_dir, "queue", "async-queue", "AsyncQueue")


def test_rust_async_queue_sanitize(ove_dir, output_dir):
    return _test_rust_async(ove_dir, output_dir, "queue", "async-queue", "AsyncQueue", sanitize=True)


def test_rust_async_sem(ove_dir, output_dir):
    return _test_rust_async(ove_dir, output_dir, "sem", "async-semaphore", "AsyncSemaphore::arm")


def test_rust_async_sem_sanitize(ove_dir, output_dir):
    return _test_rust_async(ove_dir, output_dir, "sem", "async-semaphore", "AsyncSemaphore::arm",
                            sanitize=True)


def _test_rust_lvgl(ove_dir, output_dir, sanitize=False):
    """Exercise Rust and C++ ownership with native LVGL."""
    suite = "rust-lvgl-sanitize" if sanitize else "rust-lvgl"
    result = TestResults(suite=suite)
    for clib in ([False, True] if sanitize else [False]):
        for zero in (False, True):
            suffix = ("_zh" if zero else "") + ("_san" if sanitize else "") + ("_clib" if clib else "")
            target = os.path.join(output_dir, "tests", "rust_lvgl" + suffix)
            _, env = _rust_test_env(ove_dir, output_dir, target, zero_heap=zero)
            native = os.path.join(output_dir, "tests", "rust_lvgl_c" + suffix)
            _cmake_build(os.path.join(ove_dir, "tests", "rust_lvgl"), native,
                         extra_args=["-DOVE_ZERO_HEAP=" + ("ON" if zero else "OFF"),
                                     "-DOVE_SANITIZE=" + ("ON" if sanitize else "OFF"),
                                     "-DOVE_DRAW_ALIGNMENT=" + ("32" if zero else "4"),
                                     "-DOVE_CLIB=" + ("ON" if clib else "OFF")])
            env.pop("DOCS_RS", None)
            env.update({
                "OVE_GEN_DIR": os.path.join(native, "generated"),
                "LV_CONF_PATH": os.path.join(native, "generated"),
                "LVGL_INCLUDE_PATH": os.path.join(ove_dir, "dl", "lvgl"),
                "LVGL_PARENT_PATH": os.path.join(ove_dir, "dl"),
                "OVE_LVGL_TEST_LIB": native,
            })
            command = ["cargo", "test", "--locked", "--manifest-path",
                       os.path.join(ove_dir, "tests", "rust_lvgl", "Cargo.toml")]
            if sanitize:
                env.update({
                    "RUSTC_BOOTSTRAP": "1",
                    "RUSTFLAGS": env.get("RUSTFLAGS", "") + " -Zsanitizer=address -Cforce-frame-pointers=yes",
                    "OVE_LVGL_TEST_SANITIZE": "1",
                    "ASAN_OPTIONS": "detect_leaks=1:halt_on_error=1",
                    "UBSAN_OPTIONS": "halt_on_error=1",
                })
                command += ["--target", "x86_64-unknown-linux-gnu"]
            style = _run_owned_test_process(
                [os.path.join(native, "lvgl_style")], env=env, timeout=30)
            result.passed += int(style == 0)
            result.failed += int(style != 0)
            command += ["--", "--test-threads=1"]
            # Legacy text exhaustion checks intentionally depend on the fixed pool.
            if clib:
                command += ["canvas::", "object::", "timer::"]
            rc = _run_owned_test_process(command, env=env, timeout=300)
            result.passed += int(rc == 0)
            result.failed += int(rc != 0)
            if not sanitize and rc == 0:
                types = _run_owned_test_process(
                    [sys.executable, os.path.join(ove_dir, "tests", "rust_lvgl", "type_checks.py"),
                     os.path.join(output_dir, "tests", "rust_lvgl_types" + suffix)],
                    env=env, timeout=120)
                result.passed += int(types == 0)
                result.failed += int(types != 0)
    return result


def test_rust_lvgl(ove_dir, output_dir):
    return _test_rust_lvgl(ove_dir, output_dir)


def test_rust_lvgl_sanitize(ove_dir, output_dir):
    return _test_rust_lvgl(ove_dir, output_dir, sanitize=True)


def test_rust_strings(ove_dir, output_dir):
    """Exercise ordinary Rust strings against real HTTP/WS/TLS and file NVS."""
    result = TestResults(suite="rust-strings")
    for zero_heap in (False, True):
        suffix = "_zh" if zero_heap else ""
        native = os.path.join(output_dir, "tests", "rust_strings_c" + suffix)
        _cmake_build(os.path.join(ove_dir, "tests", "rust_strings"), native,
                     extra_args=["-DOVE_ZERO_HEAP=" + ("ON" if zero_heap else "OFF")])
        env = dict(os.environ)
        env.update({
            "OVE_DIR": ove_dir,
            "OVE_GEN_DIR": native,
            "RUST_IS_NATIVE": "1",
            "OVE_STRING_TEST_LIB": native,
            "OVE_STORAGE_SIZES": os.path.join(native, "ove_storage_sizes.env"),
            "CARGO_TARGET_DIR": os.path.join(output_dir, "tests", "rust_strings" + suffix),
        })
        check = subprocess.run(
            ["cargo", "test", "--manifest-path",
             os.path.join(ove_dir, "tests", "rust_strings", "Cargo.toml"),
             "--", "--test-threads=1"], env=env, timeout=180)
        result.passed += int(check.returncode == 0)
        result.failed += int(check.returncode != 0)
    return result


def _test_sync_condvar(ove_dir, output_dir, sanitize=False):
    """Check native CondVar contracts using guarded, initialized SDK models."""
    return _ctest_suite(ove_dir, output_dir, "sync_condvar_native",
                        "sync-condvar-sanitize" if sanitize else "sync-condvar", sanitize)


def test_sync_condvar(ove_dir, output_dir):
    return _test_sync_condvar(ove_dir, output_dir)


def test_sync_condvar_sanitize(ove_dir, output_dir):
    return _test_sync_condvar(ove_dir, output_dir, sanitize=True)


def _test_freertos_irq_masks(ove_dir, output_dir, sanitize=False):
    """Check the FreeRTOS IRQ adapter against initialized register models."""
    return _ctest_suite(ove_dir, output_dir, "freertos_irq_masks",
                        "freertos-irq-masks" + ("-sanitize" if sanitize else ""), sanitize)


def test_freertos_irq_masks(ove_dir, output_dir):
    return _test_freertos_irq_masks(ove_dir, output_dir)


def test_freertos_irq_masks_sanitize(ove_dir, output_dir):
    return _test_freertos_irq_masks(ove_dir, output_dir, sanitize=True)


def _test_freertos_irq_bindings(ove_dir, output_dir, sanitize=False):
    """Check the Rust IRQ entry paths against the same register models."""
    label = "freertos-irq-bindings" + ("-sanitize" if sanitize else "")
    command = [sys.executable, os.path.join(ove_dir, "tests/freertos_irq_masks/run_rust.py"),
               os.path.join(output_dir, "tests", label)] + (["--sanitize"] if sanitize else [])
    rc = _run_owned_test_process(command, env=dict(os.environ), timeout=660)
    return TestResults(suite=label, passed=int(rc == 0), failed=int(rc != 0))


def test_freertos_irq_bindings(ove_dir, output_dir):
    return _test_freertos_irq_bindings(ove_dir, output_dir)


def test_freertos_irq_bindings_sanitize(ove_dir, output_dir):
    return _test_freertos_irq_bindings(ove_dir, output_dir, sanitize=True)


def test_backend_lint(ove_dir, output_dir):
    """Check backend target, ABI and diagnostic preservation with pinned Clang."""
    folder = Path(output_dir) / "tests/backend-lint"
    folder.mkdir(parents=True, exist_ok=True)
    command = [sys.executable, os.path.join(ove_dir, "tests/backend_lint/run.py"), str(folder / "cases")]
    log = folder / "gate.log"
    with log.open("wb") as stream:
        status = _run_owned_test_process(command, env=dict(os.environ), timeout=180, stdout=stream)
    if status != 0:
        print(log.read_text(), end="")
    return TestResults(suite="backend-lint", passed=int(status == 0), failed=int(status != 0))


def test_rust_native_core(ove_dir, output_dir):
    """Compile real native bindings without requiring the std feature."""
    command = [sys.executable, os.path.join(ove_dir, "tests/rust_native_core/run.py"),
               os.path.join(output_dir, "tests", "rust-native-core", "profiles")]
    rc = _run_owned_test_process(command, env=dict(os.environ), timeout=660)
    return TestResults(suite="rust-native-core", passed=int(rc == 0), failed=int(rc != 0))


def _test_rust_spinmutex(ove_dir, output_dir, sanitize=False):
    """Check scoped data ownership and exact native key retirement."""
    label = "rust-spinmutex" + ("-sanitize" if sanitize else "")
    folder = Path(output_dir) / "tests" / label
    result = TestResults(suite=label)
    stages = [("run.py", "ownership")] + ([] if sanitize else [("contracts.py", "contracts")])
    for script, stage in stages:
        command = [sys.executable, os.path.join(ove_dir, "tests/rust_spinmutex", script), str(folder / stage)]
        rc = _run_owned_test_process(command + (["--sanitize"] if sanitize else []), env=dict(os.environ), timeout=600)
        result.passed += int(rc == 0)
        result.failed += int(rc != 0)
    return result


def test_rust_spinmutex(ove_dir, output_dir):
    return _test_rust_spinmutex(ove_dir, output_dir)


def test_rust_spinmutex_sanitize(ove_dir, output_dir):
    return _test_rust_spinmutex(ove_dir, output_dir, sanitize=True)


def _test_freertos_cv_context(ove_dir, output_dir, sanitize=False):
    return _ctest_suite(ove_dir, output_dir, "freertos_condvar_context",
                        "freertos-cv-context" + ("-sanitize" if sanitize else ""), sanitize, configs=(None,))


def test_freertos_cv_context(ove_dir, output_dir):
    return _test_freertos_cv_context(ove_dir, output_dir)


def test_freertos_cv_context_sanitize(ove_dir, output_dir):
    return _test_freertos_cv_context(ove_dir, output_dir, sanitize=True)


def _test_sync_contracts(ove_dir, output_dir, sanitize=False):
    """Check construction, error and context contracts with guarded native observers."""
    return _ctest_suite(ove_dir, output_dir, "sync_contracts",
                        "sync-contracts-sanitize" if sanitize else "sync-contracts", sanitize)


def test_sync_contracts(ove_dir, output_dir):
    return _test_sync_contracts(ove_dir, output_dir)


def test_sync_contracts_sanitize(ove_dir, output_dir):
    return _test_sync_contracts(ove_dir, output_dir, sanitize=True)


def _test_eventgroup_contracts(ove_dir, output_dir, sanitize=False):
    """Check native eventgroup setup, cleanup and minimal context availability."""
    label = "eventgroup-contracts-sanitize" if sanitize else "eventgroup-contracts"
    result = _ctest_suite(ove_dir, output_dir, "eventgroup_contracts", label, sanitize)
    _run_context_models(ove_dir, output_dir, "eventgroup_contracts", sanitize, result)
    return result


def test_eventgroup_contracts(ove_dir, output_dir):
    return _test_eventgroup_contracts(ove_dir, output_dir)


def test_eventgroup_contracts_sanitize(ove_dir, output_dir):
    return _test_eventgroup_contracts(ove_dir, output_dir, sanitize=True)


def _test_eventgroup_scalar(ove_dir, output_dir, sanitize=False):
    """Check configured masks, rejected waits and native snapshots."""
    return _ctest_suite(ove_dir, output_dir, "eventgroup_scalar",
                        "eventgroup-scalar-sanitize" if sanitize else "eventgroup-scalar", sanitize)


def test_eventgroup_scalar(ove_dir, output_dir):
    return _test_eventgroup_scalar(ove_dir, output_dir)


def test_eventgroup_scalar_sanitize(ove_dir, output_dir):
    return _test_eventgroup_scalar(ove_dir, output_dir, sanitize=True)


def test_eventgroup_bindings(ove_dir, output_dir):
    """Exercise public scalar APIs against real POSIX event groups."""
    command = [sys.executable, os.path.join(ove_dir, "tests", "eventgroup_scalar", "bindings.py"),
               os.path.join(output_dir, "tests", "eventgroup_scalar", "bindings"),
               "--zig", _find_zig(ove_dir)]
    rc = _run_owned_test_process(command, env=dict(os.environ), timeout=600)
    return TestResults(suite="eventgroup-bindings", passed=int(rc == 0), failed=int(rc != 0))


def test_freertos_event_bindings(ove_dir, output_dir):
    """Check ordinary shared binding APIs against the actual Event adapter."""
    command = [sys.executable, os.path.join(ove_dir, "tests", "freertos_event_waiters", "bindings.py"),
               os.path.join(output_dir, "tests", "freertos_event_waiters", "bindings"),
               "--zig", _find_zig(ove_dir)]
    rc = _run_owned_test_process(command, env=dict(os.environ), timeout=900)
    return TestResults(suite="freertos-event-bindings", passed=int(rc == 0), failed=int(rc != 0))


def _test_freertos_event_waiters(ove_dir, output_dir, sanitize=False):
    """Check shared binary Event waits and private registration lifetimes."""
    return _ctest_suite(ove_dir, output_dir, "freertos_event_waiters",
                        "freertos-event-waiters-sanitize" if sanitize else "freertos-event-waiters",
                        sanitize, configs=(None,))


def test_freertos_event_waiters(ove_dir, output_dir):
    return _test_freertos_event_waiters(ove_dir, output_dir)


def test_freertos_event_waiters_sanitize(ove_dir, output_dir):
    return _test_freertos_event_waiters(ove_dir, output_dir, sanitize=True)


def _test_freertos_event_timeouts(ove_dir, output_dir, sanitize=False):
    """Check complete finite Event budgets, latch ordering and native epochs."""
    return _ctest_suite(ove_dir, output_dir, "freertos_event_timeouts",
                        "freertos-event-timeouts-sanitize" if sanitize else "freertos-event-timeouts",
                        sanitize, configs=(None,))


def test_freertos_event_timeouts(ove_dir, output_dir):
    return _test_freertos_event_timeouts(ove_dir, output_dir)


def test_freertos_event_timeouts_sanitize(ove_dir, output_dir):
    return _test_freertos_event_timeouts(ove_dir, output_dir, sanitize=True)


def _test_freertos_timeouts(ove_dir, output_dir, sanitize=False):
    """Check exact finite budgets and all shared native conversion consumers."""
    label = "freertos-timeouts-sanitize" if sanitize else "freertos-timeouts"
    try:
        lwip = download.ensure_lwip(ove_dir)
    except SystemExit:
        return TestResults(suite=label, failed=1)
    return _ctest_suite(ove_dir, output_dir, "freertos_timeouts", label, sanitize, configs=(None,),
                        options=("-DOVE_LWIP_DIR=" + lwip,))


def test_freertos_timeouts(ove_dir, output_dir):
    return _test_freertos_timeouts(ove_dir, output_dir)


def test_freertos_timeouts_sanitize(ove_dir, output_dir):
    return _test_freertos_timeouts(ove_dir, output_dir, sanitize=True)


def _test_nuttx_timeouts(ove_dir, output_dir, sanitize=False):
    """Check finite budgets, deadline accounting and timer range admission."""
    return _ctest_suite(ove_dir, output_dir, "nuttx_timeouts",
                        "nuttx-timeouts-sanitize" if sanitize else "nuttx-timeouts", sanitize,
                        configs=(None,))


def test_nuttx_timeouts(ove_dir, output_dir):
    return _test_nuttx_timeouts(ove_dir, output_dir)


def test_nuttx_timeouts_sanitize(ove_dir, output_dir):
    return _test_nuttx_timeouts(ove_dir, output_dir, sanitize=True)


def _test_eventgroup_deferred(ove_dir, output_dir, sanitize=False):
    """Check deferred command ownership and post-publication notification."""
    return _ctest_suite(ove_dir, output_dir, "eventgroup_deferred",
                        "eventgroup-deferred-sanitize" if sanitize else "eventgroup-deferred",
                        sanitize, configs=(None,))


def test_eventgroup_deferred(ove_dir, output_dir):
    return _test_eventgroup_deferred(ove_dir, output_dir)


def test_eventgroup_deferred_sanitize(ove_dir, output_dir):
    return _test_eventgroup_deferred(ove_dir, output_dir, sanitize=True)


def _test_queue_contracts(ove_dir, output_dir, sanitize=False):
    """Check native queue setup, dimensions and minimal context availability."""
    result = _ctest_suite(ove_dir, output_dir, "queue_contracts",
                          "queue-contracts-sanitize" if sanitize else "queue-contracts", sanitize)
    _run_context_models(ove_dir, output_dir, "queue_contracts", sanitize, result)
    return result


def _run_context_models(ove_dir, output_dir, name, sanitize, result):
    """Build the images of tests/<name>/context_models.py and run each one."""
    env = dict(os.environ)
    if sanitize:
        env.update(ASAN_OPTIONS="detect_leaks=1:halt_on_error=1",
                   UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1", LSAN_OPTIONS="exitcode=23")
    models = Path(output_dir) / "tests" / name / ("context-models-san" if sanitize else "context-models")
    shutil.rmtree(models, ignore_errors=True)
    command = [sys.executable, os.path.join(ove_dir, "tests", name, "context_models.py"), str(models)]
    rc = _run_owned_test_process(command + (["--sanitize"] if sanitize else []), env=env, timeout=300)
    binaries = sorted(models.glob("*/model"))
    result.failed += int(rc != 0 or not binaries)
    for binary in binaries:
        log = binary.with_suffix(".log")
        with log.open("wb") as stream:
            ok = _run_owned_test_process([str(binary)], env=env, timeout=15, stdout=stream) == 0
        if not ok:
            print(log.read_text(errors="backslashreplace"), end="")
        result.passed += int(ok)
        result.failed += int(not ok)
    print(f"{name}: {len(binaries)} context models run")


def test_queue_contracts(ove_dir, output_dir):
    return _test_queue_contracts(ove_dir, output_dir)


def test_queue_contracts_sanitize(ove_dir, output_dir):
    return _test_queue_contracts(ove_dir, output_dir, sanitize=True)


def _test_rust_queue(ove_dir, output_dir, sanitize=False):
    """Check Rust Queue ownership and context with guarded native operations."""
    command = [sys.executable, os.path.join(ove_dir, "tests", "rust_queue", "run.py"),
               os.path.join(output_dir, "tests", "rust_queue", "sanitize" if sanitize else "normal")]
    rc = _run_owned_test_process(command + (["--sanitize"] if sanitize else []), env=dict(os.environ), timeout=600)
    return TestResults(suite="rust-queue-sanitize" if sanitize else "rust-queue",
                       passed=int(rc == 0), failed=int(rc != 0))


def test_rust_queue(ove_dir, output_dir):
    return _test_rust_queue(ove_dir, output_dir)


def test_rust_queue_sanitize(ove_dir, output_dir):
    return _test_rust_queue(ove_dir, output_dir, sanitize=True)


def _test_rust_eventgroup(ove_dir, output_dir, sanitize=False):
    """Check Rust EventGroup ownership and context with guarded native operations."""
    command = [sys.executable, os.path.join(ove_dir, "tests", "rust_eventgroup", "run.py"),
               os.path.join(output_dir, "tests", "rust_eventgroup", "sanitize" if sanitize else "normal")]
    rc = _run_owned_test_process(command + (["--sanitize"] if sanitize else []), env=dict(os.environ), timeout=600)
    return TestResults(suite="rust-eventgroup-sanitize" if sanitize else "rust-eventgroup",
                       passed=int(rc == 0), failed=int(rc != 0))


def test_rust_eventgroup(ove_dir, output_dir):
    return _test_rust_eventgroup(ove_dir, output_dir)


def test_rust_eventgroup_sanitize(ove_dir, output_dir):
    return _test_rust_eventgroup(ove_dir, output_dir, sanitize=True)


def _test_cpp_infer(ove_dir, output_dir, sanitize=False):
    """Check C++ arena capacity and cleanup against recording-only C fakes."""
    result = TestResults(suite="cpp-infer-sanitize" if sanitize else "cpp-infer")
    build = os.path.join(output_dir, "tests", "cpp_infer_san" if sanitize else "cpp_infer")
    _cmake_build(os.path.join(ove_dir, "tests", "cpp_infer"), build,
                 extra_args=["-DOVE_SANITIZE=" + ("ON" if sanitize else "OFF")])
    env = dict(os.environ)
    if sanitize:
        env.update(ASAN_OPTIONS="detect_leaks=1:halt_on_error=1", UBSAN_OPTIONS="halt_on_error=1",
                   LSAN_OPTIONS="exitcode=23")
    for mode in ("heap", "zero"):
        for policy in ("hook", "hook_release", "default_release", "default_debug"):
            binary = os.path.join(build, "infer_" + mode + "_" + policy)
            for case in ("capacity", "lifetime", "errors", "storage", "moves"):
                if policy == "default_debug" and case == "errors":
                    continue
                rc = _run_owned_test_process([binary, case], env=env, timeout=30)
                result.passed += int(rc == 0)
                result.failed += int(rc != 0)
    return result


def test_cpp_infer(ove_dir, output_dir):
    return _test_cpp_infer(ove_dir, output_dir)


def test_cpp_infer_sanitize(ove_dir, output_dir):
    return _test_cpp_infer(ove_dir, output_dir, sanitize=True)


def _scoped_cases(zero, optional):
    """Cases of tests/rust_scoped/contracts.rs for one profile."""
    lifecycle = ("controls", "live", "init_overlap", "drop_overlap", "failure", "cleaned_error",
                 "forget_owner", "construct_isr", "construct_masked", "drop_isr", "drop_masked", "raw", "macros")
    names = tuple(f"{family}_{case}" for family in ("mutex", "recursive", "condvar") for case in lifecycle)
    names += tuple("scope_mutex_" + case for case in (
        "forget", "error", "drop", "reentry", "masked_release", "blocked_entry", "startup_entry"))
    names += tuple("scope_recursive_" + case for case in (
        "forget", "error", "nested", "masked_release", "blocked_entry", "startup_entry"))
    names += ("native_flags", "genuine_contender", "cv_second_owner", "cv_real_wake", "value_busy",
              "value_error", "value_retained_drop", "cv_held_error", "cv_unheld_error",
              "cv_propagated_held_error", "cv_blocked_wait", "cv_timeout_forget", "cv_signal_context")
    if not zero:
        names += ("value_into_inner", "value_retained_into_inner")
    if optional:
        names += ("scope_mutex_deadline_entry", "scope_recursive_deadline_entry",
                  "cv_deadline_context", "cv_predicate_context", "actual_masked_release")
    return names


def _scoped_private_units(ove_dir, native, env):
    """Run the bindings' private scoped tests against the native fixture."""
    unit_env = dict(env, RUST_MIN_STACK="67108864")
    unit_env["RUSTFLAGS"] = (env.get("RUSTFLAGS", "") + " --cfg ove_test -L native=" + native
                             + " -l static=ove_scoped_test -l pthread")
    if env.get("SCOPED_TEST_SANITIZE"):
        unit_env["RUSTFLAGS"] += " -l ubsan"
    command = ["cargo", "test", "--locked", "--manifest-path",
               os.path.join(ove_dir, "bindings", "rust", "ove", "Cargo.toml"),
               "--target", "x86_64-unknown-linux-gnu", "--no-default-features", "--features", "std",
               "--lib", "--", "sync::scoped_tests"]
    log = Path(native) / "private-units.log"
    with log.open("wb") as stream:
        rc = _run_owned_test_process(command, env=unit_env, timeout=600, stdout=stream)
    text = log.read_text(errors="backslashreplace")
    passed = re.search(r"test result: ok\. ([1-9][0-9]*) passed", text)
    if rc or not passed:
        print(text, end="")
        return 0, 1
    return int(passed[1]), 0


def _test_rust_scoped(ove_dir, output_dir, sanitize=False):
    """Check scoped Rust ownership against guarded native POSIX primitives."""
    result = TestResults(suite="rust-scoped-sanitize" if sanitize else "rust-scoped")
    for zero in (False, True):
        for optional in (False, True):
            profile = ("zero" if zero else "heap") + ("-optional" if optional else "-minimal")
            profile += "-san" if sanitize else ""
            native = os.path.join(output_dir, "tests", "rust_scoped", "fixture-" + profile)
            target = os.path.join(output_dir, "tests", "rust_scoped", "cargo-" + profile)
            env = dict(os.environ)
            for key in ("DOCS_RS", "SCOPED_TEST_SANITIZE"):
                env.pop(key, None)
            env.update(OVE_DIR=ove_dir, OVE_GEN_DIR=native, RUST_IS_NATIVE="1",
                       SCOPED_TEST_LIB_DIR=native, CARGO_TARGET_DIR=target,
                       OVE_STORAGE_SIZES=os.path.join(native, "ove_storage_sizes.env"))
            if sanitize:
                env.update(RUSTC_BOOTSTRAP="1", SCOPED_TEST_SANITIZE="1",
                           RUSTFLAGS=env.get("RUSTFLAGS", "") + " -Zsanitizer=address -Cforce-frame-pointers=yes",
                           ASAN_OPTIONS="detect_leaks=1:halt_on_error=1",
                           UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1", LSAN_OPTIONS="exitcode=23")
            command = ["cmake", "-S", os.path.join(ove_dir, "tests", "rust_scoped"), "-B", native,
                       "-DOVE_ZERO_HEAP=" + ("ON" if zero else "OFF"),
                       "-DOVE_SCOPED_OPTIONAL=" + ("ON" if optional else "OFF"),
                       "-DOVE_SANITIZE=" + ("ON" if sanitize else "OFF")]
            rc = _run_owned_test_process(command, env=env, timeout=180)
            if rc == 0:
                rc = _run_owned_test_process(["cmake", "--build", native, "-j", str(nproc())], env=env, timeout=180)
            if rc == 0:
                rc = _run_owned_test_process(["cargo", "build", "--locked", "--target", "x86_64-unknown-linux-gnu",
                                              "--manifest-path", os.path.join(ove_dir, "tests", "rust_scoped", "Cargo.toml")],
                                             env=env, timeout=300)
            if rc:
                result.failed += 1
                continue
            binary = os.path.join(target, "x86_64-unknown-linux-gnu", "debug", "scoped-contracts")
            before = result.passed
            for case in _scoped_cases(zero, optional):
                log = os.path.join(native, case + ".log")
                with open(log, "wb") as stream:
                    rc = _run_owned_test_process([binary, case], env=env, timeout=30, stdout=stream)
                if rc:
                    print(Path(log).read_text(errors="backslashreplace"), end="")
                    result.failed_names.append(f"{profile}/{case}")
                result.passed += int(rc == 0)
                result.failed += int(rc != 0)
            result.failed += int(result.passed == before)
            passed, failed = _scoped_private_units(ove_dir, native, env)
            result.passed += passed
            result.failed += failed
    context_command = [sys.executable,
                       os.path.join(ove_dir, "tests", "rust_scoped", "context_flags", "run.py"),
                       os.path.join(output_dir, "tests", "rust_scoped", "context-models"
                                    + ("-san" if sanitize else ""))]
    if sanitize:
        context_command.append("--sanitize")
    context_env = dict(os.environ)
    if sanitize:
        context_env.update(ASAN_OPTIONS="detect_leaks=1:halt_on_error=1",
                           UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1", LSAN_OPTIONS="exitcode=23")
    rc = _run_owned_test_process(context_command, env=context_env, timeout=300)
    result.passed += int(rc == 0)
    result.failed += int(rc != 0)
    return result


def test_rust_scoped(ove_dir, output_dir):
    return _test_rust_scoped(ove_dir, output_dir)


def test_rust_scoped_sanitize(ove_dir, output_dir):
    return _test_rust_scoped(ove_dir, output_dir, sanitize=True)


_RUST_SYNC_COMMON = (
    "normal", "live", "concurrent_init", "concurrent_live", "teardown", "init_error", "cleaned_error",
    "forget", "drop_isr", "drop_masked", "drop_unknown", "construct_isr", "wait_isr", "relative_isr",
    "forever_isr", "post_isr", "named_producer", "named_producer_isr", "macro_reuse", "post_n",
    "post_n_isr", "handoff", "reuse",
)


def _rust_sync_cases(family, zero, optional):
    """Cases of tests/rust_sync/contracts.rs for one family and profile."""
    operations = ("create", "try", "relative", "forever", "post", "named", "many")
    operations += ("deadline",) if optional else ()
    names = _RUST_SYNC_COMMON + tuple(f"context_{operation}_{mode}" for operation in operations
                                      for mode in ("prestart", "masked", "resource", "unknown"))
    if family == "semaphore":
        names += ("invalid_counts",)
    if zero:
        names += ("raw_construct_isr", "raw_origin")
    if optional:
        names += ("deadline_isr",)
        names += ("notify",) if family == "semaphore" else ("actual_masked", "actual_masked_named", "actual_waker")
    return names


def _test_rust_sync(ove_dir, output_dir, sanitize=False):
    """Check Rust semaphore and event ownership against guarded POSIX primitives."""
    result = TestResults(suite="rust-sync-sanitize" if sanitize else "rust-sync")
    for zero in (False, True):
        for optional in (False, True):
            profile = ("zero" if zero else "heap") + ("-optional" if optional else "-minimal")
            profile += "-san" if sanitize else ""
            native = os.path.join(output_dir, "tests", "rust_sync", "fixture-" + profile)
            target = os.path.join(output_dir, "tests", "rust_sync", "cargo-" + profile)
            env = dict(os.environ)
            for key in ("DOCS_RS", "SYNC_TEST_SANITIZE", "CARGO_ENCODED_RUSTFLAGS"):
                env.pop(key, None)
            env.update(OVE_DIR=ove_dir, OVE_GEN_DIR=native, RUST_IS_NATIVE="1",
                       SYNC_TEST_LIB_DIR=native, CARGO_TARGET_DIR=target,
                       OVE_STORAGE_SIZES=os.path.join(native, "ove_storage_sizes.env"))
            if sanitize:
                env.update(RUSTC_BOOTSTRAP="1", SYNC_TEST_SANITIZE="1",
                           RUSTFLAGS=env.get("RUSTFLAGS", "") + " -Zsanitizer=address -Cforce-frame-pointers=yes",
                           ASAN_OPTIONS="detect_leaks=1:halt_on_error=1",
                           UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1", LSAN_OPTIONS="exitcode=23")
            command = ["cmake", "-S", os.path.join(ove_dir, "tests", "rust_sync"), "-B", native,
                       "-DOVE_ZERO_HEAP=" + ("ON" if zero else "OFF"),
                       "-DOVE_SYNC_OPTIONAL=" + ("ON" if optional else "OFF"),
                       "-DOVE_SANITIZE=" + ("ON" if sanitize else "OFF")]
            rc = _run_owned_test_process(command, env=env, timeout=180)
            if rc == 0:
                rc = _run_owned_test_process(["cmake", "--build", native, "-j", str(nproc())], env=env, timeout=180)
            if rc == 0:
                command = ["cargo", "build", "--locked", "--target", "x86_64-unknown-linux-gnu",
                           "--manifest-path", os.path.join(ove_dir, "tests", "rust_sync", "Cargo.toml")]
                if optional:
                    command += ["--features", "optional"]
                rc = _run_owned_test_process(command, env=env, timeout=300)
            if rc:
                result.failed += 1
                result.failed_names.append(profile + "/build")
                continue
            binary = os.path.join(target, "x86_64-unknown-linux-gnu", "debug", "sync-contracts")
            for family in ("semaphore", "event"):
                for case in _rust_sync_cases(family, zero, optional):
                    log = os.path.join(native, family + "-" + case + ".log")
                    with open(log, "wb") as stream:
                        rc = _run_owned_test_process([binary, family, case], env=env, timeout=30, stdout=stream)
                    if rc:
                        print(Path(log).read_text(errors="backslashreplace"), end="")
                        result.failed_names.append(f"{profile}/{family}/{case}")
                    result.passed += int(rc == 0)
                    result.failed += int(rc != 0)
    result.failed += int(result.passed == 0)
    return result


def test_rust_sync(ove_dir, output_dir):
    return _test_rust_sync(ove_dir, output_dir)


def test_rust_sync_sanitize(ove_dir, output_dir):
    return _test_rust_sync(ove_dir, output_dir, sanitize=True)


def _test_rust_infer(ove_dir, output_dir, sanitize=False):
    """Check Rust model ownership and initialized synthetic tensor records."""
    suite = "rust-infer-sanitize" if sanitize else "rust-infer"
    result = TestResults(suite=suite)
    cases = (
        "normal", "wrong_type", "partial", "outside", "constant_input",
        "constant_output", "empty", "null", "misaligned", "too_large",
        "straddle", "small_storage", "qualified_capacity", "setup_error", "construct_isr",
        "invoke_error", "invoke_isr", "shared_readers", "drop_isr", "forget",
    )
    for zero in (False, True):
        suffix = ("_zh" if zero else "") + ("_san" if sanitize else "")
        native = os.path.join(output_dir, "tests", "rust_infer_c" + suffix)
        target = os.path.join(output_dir, "tests", "rust_infer" + suffix)
        _cmake_build(os.path.join(ove_dir, "tests", "rust_infer"), native,
                     extra_args=["-DOVE_ZERO_HEAP=" + ("ON" if zero else "OFF"),
                                 "-DOVE_SANITIZE=" + ("ON" if sanitize else "OFF")])
        env = dict(os.environ)
        env.pop("DOCS_RS", None)
        env.update({
            "OVE_DIR": ove_dir, "OVE_GEN_DIR": native, "RUST_IS_NATIVE": "1",
            "INFER_TEST_LIB_DIR": native,
            "OVE_STORAGE_SIZES": os.path.join(native, "ove_storage_sizes.env"),
            "CARGO_TARGET_DIR": target,
        })
        command = ["cargo", "build", "--locked", "--manifest-path",
                   os.path.join(ove_dir, "tests", "rust_infer", "Cargo.toml"), "--bins"]
        if sanitize:
            env.update({
                "RUSTC_BOOTSTRAP": "1", "INFER_TEST_SANITIZE": "1",
                "RUSTFLAGS": env.get("RUSTFLAGS", "") + " -Zsanitizer=address -Cforce-frame-pointers=yes",
                "ASAN_OPTIONS": "detect_leaks=1:halt_on_error=1",
                "UBSAN_OPTIONS": "halt_on_error=1",
            })
            command += ["--target", "x86_64-unknown-linux-gnu"]
        rc = _run_owned_test_process(command, env=env, timeout=300)
        result.passed += int(rc == 0)
        result.failed += int(rc != 0)
        if rc != 0:
            continue
        binary_dir = os.path.join(target, "x86_64-unknown-linux-gnu") if sanitize else target
        binary = os.path.join(binary_dir, "debug", "infer-contracts")
        for case in cases + (() if zero else ("heap", "heap_construct_isr", "heap_drop_isr", "heap_forget")):
            rc = _run_owned_test_process([binary, case], env=env, timeout=30)
            result.passed += int(rc == 0)
            result.failed += int(rc != 0)
        if not sanitize:
            rc = _run_owned_test_process(
                [sys.executable, os.path.join(ove_dir, "tests", "rust_infer", "type_checks.py"),
                 os.path.join(output_dir, "tests", "rust_infer_types" + suffix),
                 "zero" if zero else "heap"], env=env, timeout=300)
            result.passed += int(rc == 0)
            result.failed += int(rc != 0)
    return result


def test_rust_infer(ove_dir, output_dir):
    return _test_rust_infer(ove_dir, output_dir)


def test_rust_infer_sanitize(ove_dir, output_dir):
    return _test_rust_infer(ove_dir, output_dir, sanitize=True)


def test_rust_spi(ove_dir, output_dir):
    """Exercise typed Rust SPI against the production C frontend and POSIX locks."""
    result = TestResults(suite="rust-spi")
    for minimal, zero_heap in product((False, True), repeat=2):
        suffix = ("_zh" if zero_heap else "") + ("_minimal" if minimal else "")
        native = os.path.join(output_dir, "tests", "rust_spi_c" + suffix)
        _cmake_build(os.path.join(ove_dir, "tests", "rust_spi"), native,
                     extra_args=["-DOVE_ZERO_HEAP=" + ("ON" if zero_heap else "OFF"),
                                 "-DOVE_MINIMAL=" + ("ON" if minimal else "OFF")])
        env = dict(os.environ)
        env.pop("DOCS_RS", None)
        env.update({
            "OVE_DIR": ove_dir,
            "OVE_GEN_DIR": native,
            "RUST_IS_NATIVE": "1",
            "SPI_TEST_LIB_DIR": native,
            "OVE_STORAGE_SIZES": os.path.join(native, "ove_storage_sizes.env"),
            "CARGO_TARGET_DIR": os.path.join(output_dir, "tests", "rust_spi" + suffix),
        })
        check = _run_owned_test_process(
            ["cargo", "test", "--manifest-path",
             os.path.join(ove_dir, "tests", "rust_spi", "Cargo.toml"),
             "--", "--test-threads=1"], env=env, timeout=180)
        result.passed += int(check == 0)
        result.failed += int(check != 0)
        if check != 0:
            continue
        for case in ("tx_short", "rx_short", "trait_rx_short"):
            span = _run_owned_test_process(
                [os.path.join(env["CARGO_TARGET_DIR"], "debug", "span-regression"), case],
                env=env, timeout=30)
            result.passed += int(span == 0)
            result.failed += int(span != 0)
        types = _run_owned_test_process(
            [sys.executable, os.path.join(ove_dir, "tests", "rust_spi", "type_checks.py"),
             os.path.join(output_dir, "tests", "rust_spi_types" + suffix)],
            env=env, timeout=300)
        result.passed += int(types == 0)
        result.failed += int(types != 0)
    return result


def test_rust_i2c(ove_dir, output_dir):
    """Exercise synchronous Rust I2C owners and honest trait dispatch."""
    result = TestResults(suite="rust-i2c")
    for zero_heap in (False, True):
        for optional in (True, False):
            suffix = ("_zh" if zero_heap else "") + ("" if optional else "_minimal")
            native = os.path.join(output_dir, "tests", "rust_i2c_c" + suffix)
            enabled = "ON" if optional else "OFF"
            _cmake_build(os.path.join(ove_dir, "tests", "rust_i2c"), native,
                         extra_args=["-DOVE_ZERO_HEAP=" + ("ON" if zero_heap else "OFF"),
                                     "-DOVE_TIME=" + enabled, "-DOVE_CONSOLE=" + enabled])
            env = dict(os.environ)
            env.pop("DOCS_RS", None)
            env.update({
                "OVE_DIR": ove_dir,
                "OVE_GEN_DIR": native,
                "RUST_IS_NATIVE": "1",
                "I2C_TEST_LIB_DIR": native,
                "OVE_STORAGE_SIZES": os.path.join(native, "ove_storage_sizes.env"),
                "CARGO_TARGET_DIR": os.path.join(output_dir, "tests", "rust_i2c" + suffix),
            })
            check = _run_owned_test_process(
                ["cargo", "test", "--manifest-path",
                 os.path.join(ove_dir, "tests", "rust_i2c", "Cargo.toml"),
                 "--", "--test-threads=1"], env=env, timeout=180)
            result.passed += int(check == 0)
            result.failed += int(check != 0)
            if check != 0:
                continue
            types = _run_owned_test_process(
                [sys.executable, os.path.join(ove_dir, "tests", "rust_i2c", "type_checks.py"),
                 os.path.join(output_dir, "tests", "rust_i2c_types" + suffix)],
                env=env, timeout=300)
            result.passed += int(types == 0)
            result.failed += int(types != 0)
    return result


def test_rust_async_spi(ove_dir, output_dir):
    """Exercise owned Rust SPI staging, lifetime and public type contracts."""
    result = TestResults(suite="rust-async-spi")
    for zero_heap in (False, True):
        suffix = "-zero" if zero_heap else ""
        native = os.path.join(output_dir, "tests", "rust_async_spi_c" + suffix)
        _cmake_build(os.path.join(ove_dir, "tests", "rust_async_spi"), native,
                     extra_args=["-DOVE_ZERO_HEAP=" + ("ON" if zero_heap else "OFF")])
        env = dict(os.environ)
        env.pop("DOCS_RS", None)
        env.update({
            "OVE_DIR": ove_dir,
            "OVE_GEN_DIR": native,
            "RUST_IS_NATIVE": "1",
            "ASYNC_SPI_TEST_LIB_DIR": native,
            "OVE_STORAGE_SIZES": os.path.join(native, "ove_storage_sizes.env"),
            "CARGO_TARGET_DIR": os.path.join(output_dir, "tests", "rust_async_spi" + suffix),
        })
        check = _run_owned_test_process(
            ["cargo", "test", "--manifest-path",
             os.path.join(ove_dir, "tests", "rust_async_spi", "Cargo.toml"),
             "--test", "spi", "--", "--test-threads=1"], env=env, timeout=300)
        result.passed += int(check == 0)
        result.failed += int(check != 0)
        if check != 0:
            continue
        cases = ["static-forget", "static-no-completion"]
        if not zero_heap:
            cases += ["heap-forget", "heap-no-completion"]
        for case in cases:
            retained = _run_owned_test_process(
                [os.path.join(env["CARGO_TARGET_DIR"], "debug", "retention"), case],
                env=env, timeout=30)
            result.passed += int(retained == 0)
            result.failed += int(retained != 0)
        types = _run_owned_test_process(
            [sys.executable, os.path.join(ove_dir, "tests", "rust_async_spi", "type_checks.py"),
             os.path.join(output_dir, "tests", "rust_async_spi_types" + suffix)],
            env=env, timeout=180)
        result.passed += int(types == 0)
        result.failed += int(types != 0)
    return result

def _test_infer_admission(ove_dir, output_dir, sanitize=False):
    """Check native admission and trusted-model arena resource handling."""
    from ..download import download_tflm
    suite = "infer-admission" + ("-sanitize" if sanitize else "")
    result = TestResults(suite=suite)
    if not download_tflm({}, os.path.join(ove_dir, "dl"), manifest=load_manifest(ove_dir)):
        result.failed += 1
        return result
    for zero in (False, True):
        suffix = ("-zero" if zero else "") + ("-san" if sanitize else "")
        build = os.path.join(output_dir, "tests", "infer_admission" + suffix)
        _cmake_build(os.path.join(ove_dir, "tests", "infer_admission"), build,
                     extra_args=["-DOVE_ZERO_HEAP=" + ("ON" if zero else "OFF"),
                                 "-DOVE_SANITIZE=" + ("ON" if sanitize else "OFF")])
        for suite_dir in ("infer_admission", "infer_arena"):
            command = [sys.executable, os.path.join(ove_dir, "tests", suite_dir, "run.py"), build]
            if zero:
                command.append("--zero-heap")
            if sanitize:
                command.append("--sanitize")
            # The arena runner owns separate case groups and needs five seconds
            # for its inner cleanup before this outer owner may kill it.
            grace = 15 if suite_dir == "infer_arena" else 5
            rc = _run_owned_test_process(command, env=dict(os.environ), timeout=180,
                                         cleanup_timeout=grace)
            result.passed += int(rc == 0)
            result.failed += int(rc != 0)
    return result


def test_infer_admission(ove_dir, output_dir):
    return _test_infer_admission(ove_dir, output_dir)


def test_infer_admission_sanitize(ove_dir, output_dir):
    return _test_infer_admission(ove_dir, output_dir, sanitize=True)


def test_rust_async_i2c(ove_dir, output_dir):
    """Exercise owned Rust I2C staging, lifetime and public type contracts."""
    result = TestResults(suite="rust-async-i2c")
    for zero_heap in (False, True):
        suffix = "-zero" if zero_heap else ""
        native = os.path.join(output_dir, "tests", "rust_async_i2c_c" + suffix)
        _cmake_build(os.path.join(ove_dir, "tests", "rust_async_i2c"), native,
                     extra_args=["-DOVE_ZERO_HEAP=" + ("ON" if zero_heap else "OFF")])
        env = dict(os.environ)
        env.pop("DOCS_RS", None)
        env.update({
            "OVE_DIR": ove_dir,
            "OVE_GEN_DIR": native,
            "RUST_IS_NATIVE": "1",
            "ASYNC_I2C_TEST_LIB_DIR": native,
            "OVE_STORAGE_SIZES": os.path.join(native, "ove_storage_sizes.env"),
            "CARGO_TARGET_DIR": os.path.join(output_dir, "tests", "rust_async_i2c" + suffix),
        })
        check = _run_owned_test_process(
            ["cargo", "test", "--manifest-path",
             os.path.join(ove_dir, "tests", "rust_async_i2c", "Cargo.toml"),
             "--test", "i2c", "--", "--test-threads=1"], env=env, timeout=300)
        result.passed += int(check == 0)
        result.failed += int(check != 0)
        if check != 0:
            continue
        cases = ["static-forget", "static-no-completion"]
        if not zero_heap:
            cases += ["heap-forget", "heap-no-completion"]
        for case in cases:
            retained = _run_owned_test_process(
                [os.path.join(env["CARGO_TARGET_DIR"], "debug", "retention"), case],
                env=env, timeout=30)
            result.passed += int(retained == 0)
            result.failed += int(retained != 0)
        types = _run_owned_test_process(
            [sys.executable, os.path.join(ove_dir, "tests", "rust_async_i2c", "type_checks.py"),
             os.path.join(output_dir, "tests", "rust_async_i2c_types" + suffix)],
            env=env, timeout=180)
        result.passed += int(types == 0)
        result.failed += int(types != 0)
    return result



def test_rust_zeroheap(ove_dir, output_dir):
    """Build and run the Rust tests in zero-heap (static-storage) mode.

    Exercises the binding's `create(&STORAGE, …)` / `from_static` paths (the
    test_zero_heap suite, gated `#[cfg(zero_heap)]`) that the default heap-mode
    `test_rust` compiles out — the heap suites use `::new()` constructors that
    don't exist under CONFIG_OVE_ZERO_HEAP and are themselves gated off."""
    target_dir = os.path.join(output_dir, "tests", "rust_zh")
    logger.info("Building Rust stub library (zero-heap)")
    rust_dir, env = _rust_test_env(ove_dir, output_dir, target_dir,
                                   zero_heap=True)
    logger.info("Building Rust tests (zero-heap)")
    run(["cargo", "build", "--release"], env=env, cwd=rust_dir)
    logger.info("Running Rust tests (zero-heap)")
    result = _run_test_binary(
        [os.path.join(target_dir, "release", "ove-tests")], "rust-zeroheap", summary=True)
    _run_rust_uart(ove_dir, output_dir, result, zero_heap=True)
    return result


def test_rust_coverage(ove_dir, output_dir):
    """Build and run Rust tests under LLVM source-based coverage, emit lcov.

    Rust uses a different instrumentation format (.profraw) than GCC gcov.
    We produce an lcov-format tracefile so the top-level `make coverage`
    pipeline can merge it with the C/C++ gcov data. Output files:
      <cov_dir>/profraw/coverage-*.profraw  — raw per-process counters
      <cov_dir>/coverage.profdata           — merged counters
      <cov_dir>/coverage.filtered.info      — lcov format, filtered to oveRTOS
    """
    cov_dir = os.path.join(output_dir, "tests", "rust_coverage")
    target_dir = os.path.join(cov_dir, "target")
    profraw_dir = os.path.join(cov_dir, "profraw")
    os.makedirs(profraw_dir, exist_ok=True)

    logger.info("Building Rust stub library (coverage)")
    rust_dir, env = _rust_test_env(ove_dir, output_dir, target_dir)
    # A fresh build with instrumentation — existing release artifacts in
    # output/tests/rust don't have the profile sections we need.
    env["RUSTFLAGS"] = env.get("RUSTFLAGS", "") + " -C instrument-coverage"
    env["LLVM_PROFILE_FILE"] = os.path.join(
        profraw_dir, "coverage-%p-%m.profraw")

    logger.info("Building Rust tests (coverage)")
    run(["cargo", "build", "--release"], env=env, cwd=rust_dir)
    logger.info("Running Rust tests (coverage)")
    binary = os.path.join(target_dir, "release", "ove-tests")
    result = _run_test_binary([binary], "rust", env=env, summary=True)

    # Also exercise the zero-heap suite under the same instrumentation so the
    # binding's static-storage create()/from_static paths are counted — the C
    # stub coverage runs heap + zero-heap twins for the same reason.  Its
    # .profraw lands in the same profraw_dir (distinct name → merged below),
    # and its binary is passed to llvm-cov as a second `-object`.
    zh_target = os.path.join(cov_dir, "target_zh")
    _, zh_env = _rust_test_env(ove_dir, output_dir, zh_target, zero_heap=True)
    zh_env["RUSTFLAGS"] = zh_env.get("RUSTFLAGS", "") + " -C instrument-coverage"
    zh_env["LLVM_PROFILE_FILE"] = os.path.join(
        profraw_dir, "coverage-zh-%p-%m.profraw")
    logger.info("Building Rust tests (coverage, zero-heap)")
    run(["cargo", "build", "--release"], env=zh_env, cwd=rust_dir)
    logger.info("Running Rust tests (coverage, zero-heap)")
    zh_binary = os.path.join(zh_target, "release", "ove-tests")
    zh_result = _run_test_binary([zh_binary], "rust-zeroheap", env=zh_env, summary=True)
    # Fold the zero-heap verdict into the coverage run's result.
    result.failed += zh_result.failed
    result.failed_names += zh_result.failed_names

    # Rust's raw profile format moves with the compiler's bundled LLVM; the
    # system llvm-profdata will frequently be older and reject the .profraw.
    # Prefer the toolchain-bundled tools under $(rustc --print sysroot).
    try:
        sysroot = subprocess.check_output(
            ["rustc", "--print", "sysroot"], text=True).strip()
    except Exception:
        sysroot = ""
    rust_bin = ""
    if sysroot:
        import glob
        matches = glob.glob(os.path.join(
            sysroot, "lib", "rustlib", "*", "bin", "llvm-profdata"))
        if matches:
            rust_bin = os.path.dirname(matches[0])
    llvm_profdata = (os.path.join(rust_bin, "llvm-profdata") if rust_bin
                     else shutil.which("llvm-profdata"))
    llvm_cov = (os.path.join(rust_bin, "llvm-cov") if rust_bin
                else shutil.which("llvm-cov"))
    if not llvm_profdata or not os.path.isfile(llvm_profdata) \
            or not llvm_cov or not os.path.isfile(llvm_cov):
        logger.error("llvm-profdata/llvm-cov not found — install with "
                     "`rustup component add llvm-tools-preview`")
        return result
    if not rust_bin:
        rustc_llvm = _llvm_major(["rustc", "-vV"], r"LLVM version: (\d+)")
        tool_llvm = _llvm_major([llvm_profdata, "--version"],
                                r"LLVM version (\d+)")
        if rustc_llvm and tool_llvm and rustc_llvm != tool_llvm:
            logger.error(f"{llvm_profdata} is LLVM {tool_llvm} but rustc "
                         f"uses LLVM {rustc_llvm}, so it cannot read the "
                         "profiles — install the matching tools with "
                         "`rustup component add llvm-tools-preview`")
            result.failed += 1
            result.failed_names.append("rust-coverage (llvm-tools)")
            return result

    profdata = os.path.join(cov_dir, "coverage.profdata")
    import glob
    profraws = sorted(glob.glob(os.path.join(profraw_dir, "*.profraw")))
    if not profraws:
        logger.error("no .profraw files produced — did the binary run?")
        return result
    run([llvm_profdata, "merge", "-sparse", *profraws, "-o", profdata])

    info = os.path.join(cov_dir, "coverage.info")
    with open(info, "w") as f:
        subprocess.run(
            [llvm_cov, "export", "--format=lcov",
             "--instr-profile=" + profdata, binary, "-object", zh_binary],
            stdout=f, check=True)

    filtered = os.path.join(cov_dir, "coverage.filtered.info")
    _lcov_filter_ove_sources("lcov", info, filtered, ove_dir,
                             extra_ignore=["format"])
    logger.info("Rust coverage: %s", filtered)
    return result


def _find_zig(ove_dir):
    """Find the zig binary — toolchain dir first, download if needed, then PATH."""
    zig = download.find_zig(ove_dir, allow_download=True)
    if zig:
        return zig
    logger.error("zig compiler not found")
    sys.exit(1)


def _build_zig_test_binary(ove_dir, output_dir, *, debug=False, zero_heap=False):
    """Build tests/zig/main.zig into an executable; return (exe_path, cwd).

    Debug builds use `-ODebug` to keep Zig's safety checks enabled.
    """
    stub_build = os.path.join(output_dir, "tests",
                              "zig_stub_zh" if zero_heap else "zig_stub")
    logger.info("Building Zig stub library%s",
                " (zero-heap)" if zero_heap else "")
    _cmake_build(
        os.path.join(ove_dir, "tests", "rust", "stub_cmake"),
        stub_build,
        extra_args=(["-DOVE_STUB_ZERO_HEAP=ON"] if zero_heap else None))

    # Zig embeds native storage in both heap modes. Provide the same
    # @cImport header as ove_zig.cmake using the host stub's measurements.
    gen_dir = os.path.join(output_dir, "tests",
                           "zig_zh_gen" if zero_heap else "zig_gen")
    os.makedirs(gen_dir, exist_ok=True)
    with open(os.path.join(stub_build, "ove_storage_sizes.env")) as f:
        sizes = f.read()
    with open(os.path.join(gen_dir, "zig_storage_sizes.h"), "w") as out:
        out.write("/* Auto-generated storage sizes for the Zig test build. */\n")
        for line in sizes.splitlines():
            line = line.strip()
            if "=" in line and not line.startswith("#"):
                key, val = line.split("=", 1)
                out.write(f"#define OVE_{key} {val}\n")

    # Zero-heap: also generate an ove_config.h carrying CONFIG_OVE_ZERO_HEAP
    # in the same dir, first on the include path, so the ove module's
    # @cImport sees it — `pin.zero_heap = @hasDecl(c, "CONFIG_OVE_ZERO_HEAP")`
    # then flips on and the zero-heap-only wrapper variants are selected.
    if zero_heap:
        with open(os.path.join(ove_dir, "tests", "ove_config.h")) as f:
            base_cfg = f.read()
        zh_cfg = base_cfg.replace(
            "#endif /* OVE_CONFIG_H */",
            "#define CONFIG_OVE_ZERO_HEAP 1\n\n#endif /* OVE_CONFIG_H */")
        with open(os.path.join(gen_dir, "ove_config.h"), "w") as f:
            f.write(zh_cfg)
    zh_include = ["-I" + gen_dir]

    zig = _find_zig(ove_dir)
    zig_test_dir = os.path.join(ove_dir, "tests", "zig")
    zig_bindings = os.path.join(ove_dir, "bindings", "zig", "ove",
                                "src", "root.zig")
    output_subdir = "zig_debug" if debug else "zig_zh" if zero_heap else "zig"
    zig_output = os.path.join(output_dir, "tests", output_subdir)
    os.makedirs(zig_output, exist_ok=True)
    zig_exe = os.path.join(zig_output, "ove_test_zig")

    include_args = zh_include + [
        "-I" + os.path.join(ove_dir, "include"),
        "-I" + os.path.join(ove_dir, "tests"),
        "-I" + os.path.join(ove_dir, "tests", "host", "posix", "include"),
        "-I" + os.path.join(ove_dir, "tests", "host"),
    ]

    logger.info("Building Zig tests%s",
                " (debug)" if debug else "")
    opt_flag = "-ODebug" if debug else "-OReleaseSafe"
    cmd = [
        zig, "build-exe",
        "-target", "native-native-gnu",
        opt_flag,
        "--dep", "ove",
        "-Mroot=" + os.path.join(zig_test_dir, "main.zig"),
        "-Move=" + zig_bindings,
    ] + include_args + [
        "-L" + stub_build, "-love_stub",
        "-lpthread", "-lrt",
        "-lc",
        "-femit-bin=" + zig_exe,
    ]
    run(cmd, cwd=zig_test_dir)
    return zig_exe, zig_test_dir


def _build_zig_infer_binaries(ove_dir, output_dir):
    """Build real bindings, recording fakes and complete linked model arrays."""
    zig = _find_zig(ove_dir)
    binaries = []
    for zero in (False, True):
        mode = "zero" if zero else "heap"
        native = os.path.join(output_dir, "tests", "zig_infer_c_zh" if zero else "zig_infer_c")
        _cmake_build(os.path.join(ove_dir, "tests", "zig_infer"), native,
                     extra_args=["-DOVE_ZERO_HEAP=" + ("ON" if zero else "OFF")])
        sizes = Path(native, "ove_storage_sizes.env").read_text()
        Path(native, "zig_storage_sizes.h").write_text("".join(
            "#define OVE_" + line.replace("=", " ", 1) + "\n"
            for line in sizes.splitlines() if "=" in line))
        for model in ("audio_preprocessor_int8", "micro_speech_quantized"):
            generated = Path(native, "models", "g_" + model + "_model_data.c").read_text()
            actual = bytes(int(value, 16) for value in re.findall(r"0x([0-9a-fA-F]{2})", generated))
            if actual != Path(ove_dir, "models", "keyword", model + ".tflite").read_bytes():
                logger.error("Generated model payload differs: %s", model)
                sys.exit(1)
        for opt in ("Debug", "ReleaseSafe", "ReleaseFast", "ReleaseSmall"):
            out = os.path.join(output_dir, "tests", "zig_infer", mode, opt)
            os.makedirs(out, exist_ok=True)
            for kind in ("contracts", "assets"):
                cache = os.path.join(out, kind + "-cache")
                shared_cache = os.path.join(output_dir, "tests", "zig_infer", "global-cache")
                env = dict(os.environ, ZIG_LOCAL_CACHE_DIR=cache, ZIG_GLOBAL_CACHE_DIR=shared_cache)
                binary = os.path.join(out, kind)
                command = [zig, "build-exe", "-target", "native-native-gnu", "-O" + opt,
                           "-fllvm", "-fno-strip", "--cache-dir", cache,
                           "--global-cache-dir", shared_cache, "--dep", "ove",
                           "-Mroot=" + os.path.join(ove_dir, "tests", "zig_infer", kind + ".zig"),
                           "-Move=" + os.path.join(ove_dir, "bindings", "zig", "ove", "src", "root.zig")]
                command += ["-I" + path for path in (
                    native, os.path.join(ove_dir, "include"),
                    os.path.join(ove_dir, "tests", "host", "posix", "include"),
                    os.path.join(ove_dir, "tests", "host"))]
                command += ["-L" + native, "-love_zig_infer_fixture"]
                if kind == "assets":
                    command.append("-love_zig_infer_assets")
                command += ["-lc", "-femit-bin=" + binary]
                rc = _run_owned_test_process(command, env=env, timeout=300)
                if rc != 0:
                    logger.error("Zig inference fixture build failed: %s/%s/%s", mode, opt, kind)
                    sys.exit(rc)
                binaries.append((zero, opt, kind, binary, env))
    return binaries


def test_zig_infer(ove_dir, output_dir):
    """Check linked arrays and inference storage without running model programs."""
    result = TestResults(suite="zig-infer")
    for zero, _opt, kind, binary, env in _build_zig_infer_binaries(ove_dir, output_dir):
        if kind == "assets":
            cases = (None,)
        else:
            cases = ("forward", "extent", "errors", "busy_live", "closed")
            if zero:
                cases += ("busy_candidate",)
        for case in cases:
            command = [binary] + ([case] if case else [])
            rc = _run_owned_test_process(command, env=env, timeout=30)
            result.passed += int(rc == 0)
            result.failed += int(rc != 0)
    result.failed += int(result.passed == 0)
    return result


def _run_zig_owner(ove_dir, output_dir, result, owner, *, debug, zero_heap):
    """Run the Zig owner against the production C front end and host HAL."""
    suffix = ("_debug" if debug else "") + ("_zh" if zero_heap else "")
    native = os.path.join(output_dir, "tests", f"zig_{owner}_c{suffix}")
    _cmake_build(os.path.join(ove_dir, "tests", "rust_" + owner), native,
                 extra_args=["-DOVE_ZERO_HEAP=" + ("ON" if zero_heap else "OFF")])
    sizes = Path(native, "ove_storage_sizes.env").read_text()
    Path(native, "zig_storage_sizes.h").write_text("".join(
        "#define OVE_" + line.replace("=", " ", 1) + "\n"
        for line in sizes.splitlines() if "=" in line))
    cmd = [_find_zig(ove_dir), "test", "-target", "native-native-gnu",
           "-ODebug" if debug else "-OReleaseSafe", "--dep", "ove",
           "-Mroot=" + os.path.join(ove_dir, "tests", "zig", owner + ".zig"),
           *(["-DCONFIG_OVE_NET_HTTPD=1"] if owner == "tcp" else []),
           "-Move=" + os.path.join(ove_dir, "bindings", "zig", "ove", "src", "root.zig"),
           "-I" + native, "-I" + os.path.join(ove_dir, "include"),
           "-I" + os.path.join(ove_dir, "tests", "host", "posix", "include"),
           "-L" + native, f"-love_{owner}_test", "-lpthread", "-lc"]
    rc = _run_owned_test_process(cmd, env=None, timeout=120)
    if rc == 0:
        result.passed += 1
    else:
        logger.error("Zig %s contracts failed with status %d", owner, rc)
        result.failed += 1
        result.failed_names.append(owner)


def _run_zig_contracts(ove_dir, output_dir, result, *, debug=False, zero_heap=False):
    """Check storage and context diagnostics, timers and resource owners."""
    for owner in ("i2c", "spi", "uart", "tcp"):
        _run_zig_owner(ove_dir, output_dir, result, owner, debug=debug, zero_heap=zero_heap)
    zig = _find_zig(ove_dir)
    gen_dir = os.path.join(output_dir, "tests",
                           "zig_zh_gen" if zero_heap else "zig_gen")
    zig_test_dir = os.path.join(ove_dir, "tests", "zig")
    zig_bindings = os.path.join(ove_dir, "bindings", "zig", "ove",
                                "src", "root.zig")
    output_subdir = "zig_debug" if debug else "zig_zh" if zero_heap else "zig"
    contracts_exe = os.path.join(output_dir, "tests", output_subdir,
                                 "ove_test_zig_timer_contracts")
    opt_flag = "-ODebug" if debug else "-OReleaseSafe"
    flags = ["-target", "native-native-gnu", opt_flag, "--dep", "ove"]
    includes = [
        "-I" + os.path.join(ove_dir, "include"),
        "-I" + os.path.join(ove_dir, "tests"),
        "-I" + os.path.join(ove_dir, "tests", "host", "posix", "include"),
        "-I" + os.path.join(ove_dir, "tests", "host"),
    ]
    lvgl_dir = os.path.join(ove_dir, "dl", "lvgl")
    if not os.path.isfile(os.path.join(lvgl_dir, "lvgl.h")):
        download.ensure_lvgl(ove_dir)
    native = os.path.join(output_dir, "tests", output_subdir + "_lvgl_c")
    _cmake_build(os.path.join(ove_dir, "tests", "rust_lvgl"), native,
                 extra_args=["-DOVE_ZERO_HEAP=" + ("ON" if zero_heap else "OFF")])
    lvgl = [zig, "test", *flags, "-Mroot=" + os.path.join(zig_test_dir, "lvgl_timer.zig"),
            "-DLV_CONF_INCLUDE_SIMPLE=1", "-Move=" + zig_bindings,
            "-I" + os.path.join(native, "generated"), "-I" + gen_dir, *includes, "-I" + lvgl_dir,
            "-I" + os.path.join(ove_dir, "dl"), "-L" + os.path.join(native, "lvgl", "lib"),
            "-llvgl", "-L" + native, "-love_lvgl_text_test", "-lpthread", "-lm", "-lc"]
    rc = _run_owned_test_process(lvgl, env=None, timeout=120)
    if rc == 0:
        result.passed += 1
    else:
        logger.error("Zig LVGL timer failed with status %d", rc)
        result.failed += 1
        result.failed_names.append("lvgl_timer")

    # Omit the generated include directory, including its zero-heap config.
    mode = ["-DCONFIG_OVE_ZERO_HEAP=1"] if zero_heap else []
    analysis = ["-DOVE_ZIG_ANALYSIS_ONLY=1"]
    with tempfile.TemporaryDirectory(dir=os.path.dirname(contracts_exe)) as partial:
        Path(partial, "zig_storage_sizes.h").write_text("#define OVE_SIZEOF_OVE_MUTEX_STORAGE 64\n")
        for name, extra in [
            ("missing_storage", []),
            ("analysis_storage", analysis if zero_heap else ["-I" + partial, *analysis]),
        ]:
            probe = [zig, "build-obj", *flags, "-Mroot=storage_metadata.zig",
                     *mode, *extra, *includes, "-Move=" + zig_bindings,
                     "-lc", "-fno-emit-bin", "--color", "off"]
            check = subprocess.run(probe, cwd=zig_test_dir, text=True, timeout=30,
                                   stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            if check.returncode == 1 and any(
                "zig_storage_sizes.h" in line.partition("error:")[2]
                for line in check.stdout.splitlines()
            ):
                result.passed += 1
            else:
                logger.error("Unexpected Zig %s diagnostics (status %d)\n%s",
                             name, check.returncode, check.stdout)
                result.failed += 1
                result.failed_names.append(name)

    bindings = ["-Move=" + zig_bindings, "-I" + gen_dir, *includes, "-lc"]
    cases = [("io", [*flags, "-Mroot=" + os.path.join(zig_test_dir, "io.zig"), *bindings])]
    if not zero_heap:
        cases.extend([
            ("allocators", [*flags, "-Mroot=" + os.path.join(zig_test_dir, "allocators.zig"), *bindings]),
            ("containers", [opt_flag, os.path.join(os.path.dirname(zig_bindings), "containers.zig")]),
        ])
    for name, args in cases:
        rc = _run_owned_test_process([zig, "test", *args], env=None, timeout=120)
        if rc == 0:
            result.passed += 1
        else:
            logger.error("Zig %s failed with status %d", name, rc)
            result.failed += 1
            result.failed_names.append(name)

    probe = [zig, "build-obj", *flags, "-Mroot=invalid_contexts.zig", *bindings,
             "-fno-emit-bin", "--color", "off"]
    check = subprocess.run(probe, cwd=zig_test_dir, text=True, timeout=30,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    errors = [line for line in check.stdout.splitlines() if "error:" in line]
    expected = ("*u32", "?*u64", "*align(1) u64")
    if check.returncode == 1 and len(errors) == len(expected) and all(
        any(f"expected type '*u64', found '{arg}'" in line for line in errors)
        for arg in expected
    ):
        result.passed += 1
    else:
        logger.error("Unexpected Zig context diagnostics (status %d)\n%s",
                     check.returncode, check.stdout)
        result.failed += 1
        result.failed_names.append("invalid_contexts")

    cmd = [zig, "build-exe", *flags, "-Mroot=timer_contracts.zig", *bindings,
           "-femit-bin=" + contracts_exe]
    run(cmd, cwd=zig_test_dir)
    rc = _run_owned_test_process([contracts_exe], env=None, timeout=30)
    if rc == 0:
        result.passed += 1
    else:
        logger.error("zig timer_contracts failed with status %d", rc)
        result.failed += 1
        result.failed_names.append("timer_contracts")


def test_zig(ove_dir, output_dir):
    """Build and run Zig binding tests."""
    zig_exe, _ = _build_zig_test_binary(ove_dir, output_dir)
    logger.info("Running Zig tests")
    result = _run_test_binary([zig_exe], "zig", summary=True)
    _run_zig_contracts(ove_dir, output_dir, result)
    return result


def test_zig_zeroheap(ove_dir, output_dir):
    """Build and run the Zig binding tests in zero-heap (static-storage) mode.

    The Zig primitives' `create(allocator)` already allocate the storage from
    the caller's allocator and call the static `ove_*_init()` APIs, so the
    core suites run unchanged with CONFIG_OVE_ZERO_HEAP defined.  Suites using
    zero-heap-incompatible type variants (audio Graph buf-storage, net, infer)
    are `comptime`-gated off in main.zig via `ove.pin.zero_heap`."""
    zig_exe, _ = _build_zig_test_binary(ove_dir, output_dir, zero_heap=True)
    logger.info("Running Zig tests (zero-heap)")
    result = _run_test_binary([zig_exe], "zig-zeroheap", summary=True)
    _run_zig_contracts(ove_dir, output_dir, result, zero_heap=True)
    return result


def test_zig_debug(ove_dir, output_dir):
    """Build and run Zig binding tests under -ODebug.

    ReleaseSafe (the default for `make test-zig`) keeps integer-overflow,
    bounds, alignment, and unreachable-code checks but folds them as
    branches the optimizer may dead-code if it proves safety.  Debug mode
    keeps every check live and additionally enables the LLVM-level
    sanitizer hooks Zig's stdlib emits — useful for catching defects in
    paths that ReleaseSafe optimization may have erased.

    This is the Zig analog of the C/C++ `*-sanitize` jobs: a separate
    test mode whose CI signal is "the safety net is intact" rather than
    "the production build works."
    """
    zig_exe, _ = _build_zig_test_binary(ove_dir, output_dir, debug=True)
    logger.info("Running Zig tests (Debug mode)")
    result = _run_test_binary([zig_exe], "zig-debug", summary=True)
    _run_zig_contracts(ove_dir, output_dir, result, debug=True)
    for case in ("copy-build", "copy-add-processor"):
        with tempfile.TemporaryFile("w+", errors="replace") as log:
            rc = _run_owned_test_process([zig_exe, case], env=None, timeout=30, stdout=log)
            log.seek(0)
            output = log.read()
        if rc == -signal.SIGABRT and "ove.audio.Graph: wrapper moved after init()" in output:
            result.passed += 1
        else:
            logger.error("%s: expected moved graph panic, got status %d\n%s", case, rc, output)
            result.failed += 1
            result.failed_names.append(case)
    return result


def _compile_probe(label, cmd, *, env=None, cwd=None):
    """Run a compile-only command; return (ok, combined_output).

    Never raises — unlike `run()` — so all three bindings get probed even
    when one fails, and every failure is reported together.
    """
    logger.info("lvgl-compile: %s", label)
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       text=True, env=env, cwd=cwd)
    if p.returncode != 0:
        print(p.stdout, end="")
    return p.returncode == 0, (p.stdout or "")


def test_lvgl_bindings_compile(ove_dir, output_dir):
    """Compile the C++ and Zig bindings and lint Rust against the real LVGL headers."""
    res = TestResults(suite="lvgl-compile")
    lvgl_dir = os.path.join(ove_dir, "dl", "lvgl")
    if not os.path.isfile(os.path.join(lvgl_dir, "lvgl.h")):
        if os.environ.get("CI"):
            res.failed = 1
            res.failed_names.append("<missing dl/lvgl/lvgl.h>")
        else:
            logger.warning("lvgl-compile: dl/lvgl not present — skipping")
            res.skipped = 3
        return res

    host_lv_conf = os.path.join(ove_dir, "tests", "host")
    gen_dir = os.path.join(output_dir, "tests", "lvgl_compile_gen")
    os.makedirs(gen_dir, exist_ok=True)
    # build.rs needs a literal CONFIG_OVE_LVGL define in this header.
    base_config = Path(ove_dir, "tests", "ove_config.h").read_text()
    Path(gen_dir, "ove_config.h").write_text(base_config.replace(
        "#endif /* OVE_CONFIG_H */",
        "#define CONFIG_OVE_LVGL 1\n\n#endif /* OVE_CONFIG_H */"))

    def _inc(*parts):
        return "-I" + os.path.join(ove_dir, *parts)

    # The Zig binding backs Animation with a fixed byte buffer because
    # @cImport renders lv_anim_t opaque (inline union + bitfields).  Pull
    # its size out of the Zig source and static-assert it against real
    # LVGL below, so the buffer can never silently under-size.
    anim_buf = 256
    try:
        zsrc = Path(ove_dir, "bindings", "zig", "ove", "src", "lvgl.zig").read_text()
        m = re.search(r"pub const ANIM_STORAGE_SIZE\s*=\s*(\d+)", zsrc)
        if m:
            anim_buf = int(m.group(1))
    except OSError:
        pass

    # ── C++ : syntax-only compile of a TU that includes the binding ──
    probe_cpp = os.path.join(output_dir, "tests", "lvgl_compile_probe.cpp")
    os.makedirs(os.path.dirname(probe_cpp), exist_ok=True)
    with open(probe_cpp, "w") as f:
        f.write(
            "#include <ove/lvgl.hpp>\n"
            f"static_assert(sizeof(lv_anim_t) <= {anim_buf},\n"
            '    "ANIM_STORAGE_SIZE in bindings/zig/ove/src/lvgl.zig is '
            'smaller than sizeof(lv_anim_t) against real LVGL — enlarge it");\n')
    ok, _ = _compile_probe("cpp", [
        "g++", "-std=c++20", "-fsyntax-only",
        _inc("bindings", "cpp"), _inc("include"), "-I" + gen_dir,
        _inc("dl"), "-I" + host_lv_conf, _inc("tests", "host", "posix", "include"),
        probe_cpp,
    ])
    res.passed += ok
    if not ok:
        res.failed += 1
        res.failed_names.append("cpp")

    # ── Zig : build-obj of the binding against real LVGL ──
    # Zig analyses function bodies lazily — `build-obj root.zig` skips any
    # wrapper method that isn't referenced, so a typo in an uncalled method
    # would slip through.  Compile a probe that force-references every decl
    # in the lvgl module (refAllDeclsRecursive), which instantiates the
    # comptime mixins and analyses each method body.
    zig = _find_zig(ove_dir)
    # std.testing.refAllDecls is a no-op outside test builds AND
    # non-recursive, so roll our own: ref every decl (forcing fn/const
    # analysis) and recurse into nested type decls so each widget's method
    # bodies — including the comptime-mixin re-exports — get analysed.
    zig_probe = os.path.join(output_dir, "tests", "lvgl_compile_probe.zig")
    with open(zig_probe, "w") as f:
        f.write(
            'const std = @import("std");\n'
            'const ove = @import("ove");\n'
            'fn refAll(comptime T: type) void {\n'
            '    inline for (comptime std.meta.declarations(T)) |decl| {\n'
            '        _ = &@field(T, decl.name);\n'
            '        const D = @field(T, decl.name);\n'
            '        if (@TypeOf(D) == type) switch (@typeInfo(D)) {\n'
            '            .@"struct", .@"enum", .@"union", .@"opaque" '
            '=> refAll(D),\n'
            '            else => {},\n'
            '        };\n'
            '    }\n'
            '}\n'
            'comptime {\n'
            '    @setEvalBranchQuota(1000000);\n'
            '    refAll(ove.lvgl);\n'
            '}\n')
    ok, _ = _compile_probe("zig", [
        zig, "build-obj", "-target", "native-native-gnu", "-OReleaseSafe",
        "--dep", "ove",
        "-Mroot=" + zig_probe,
        "-DOVE_ZIG_ANALYSIS_ONLY=1",
        "-Move=" + os.path.join(ove_dir, "bindings", "zig", "ove", "src",
                                "root.zig"),
        _inc("include"), _inc("tests", "host", "posix", "include"),
        _inc("dl", "lvgl"), _inc("dl"), "-I" + host_lv_conf, "-I" + gen_dir,
        "-lc",  # add libc include paths so @cImport finds <stdio.h> etc.
        "-fno-emit-bin",
    ])
    res.passed += ok
    if not ok:
        res.failed += 1
        res.failed_names.append("zig")

    # ── Rust : cargo clippy the binding crate against real LVGL ──
    # Reuse the host storage sizes and supply the LVGL config and headers.
    rust_target = os.path.join(output_dir, "tests", "lvgl_compile_rust")
    _rust_dir, env = _rust_test_env(ove_dir, output_dir, rust_target)
    env.pop("DOCS_RS", None)
    env.update(OVE_GEN_DIR=gen_dir, LV_CONF_PATH=host_lv_conf,
               LVGL_INCLUDE_PATH=lvgl_dir, LVGL_PARENT_PATH=os.path.join(ove_dir, "dl"))
    rust_crate = os.path.join(ove_dir, "bindings", "rust", "ove")
    ok, _ = _compile_probe("rust (cargo clippy)", CARGO_CLIPPY_COMMAND,
                           env=env, cwd=rust_crate)
    res.passed += ok
    if not ok:
        res.failed += 1
        res.failed_names.append("rust")

    logger.info("lvgl-compile: %d/3 bindings compiled against real LVGL",
                res.passed)
    return res


def test_lxp_memory_layout_config(ove_dir, output_dir):
    """Verify the generated Linux rootfs/pool topology for every external-memory substrate."""
    del output_dir
    import kconfiglib

    cases = [
        ("freertos-an500", "FREERTOS", "QEMU_MPS2_AN500", False,
         ("0x60000000", "0x01000000", "0x61000000", "0x00800000")),
        ("nuttx-an500", "NUTTX", "QEMU_MPS2_AN500", False,
         ("0x60000000", "0x01000000", "0x61000000", "0x00800000")),
        ("zephyr-an521", "ZEPHYR", "QEMU_MPS2_AN521", False,
         ("0x80000000", "0x01000000", "0x81000000", "0x00800000")),
        ("zephyr-stm32", "ZEPHYR", "STM32F746G_DISCO", True,
         ("0x90000000", "0x01000000", "0", "0")),
    ]
    names = ("OVE_LINUX_ROOTFS_BASE", "OVE_LINUX_ROOTFS_SIZE",
             "OVE_LINUX_GUEST_POOL_BASE", "OVE_LINUX_GUEST_POOL_SIZE")
    result = TestResults(suite="lxp-layout-config")
    generate_app_kconfig(ove_dir)
    generate_board_kconfig(ove_dir)

    for label, rtos, board, qspi, expected in cases:
        with _kconfig_srctree(ove_dir):
            kconf = kconfiglib.Kconfig(os.path.join(ove_dir, "Config.in"),
                                       warn=False)
        kconf.syms[f"OVE_RTOS_{rtos}"].set_value(2)
        kconf.syms[f"OVE_BOARD_{board}"].set_value(2)
        kconf.syms["OVE_LINUX"].set_value(2)
        if qspi:
            kconf.syms["OVE_LINUX_ROOTFS_QSPI"].set_value(2)
        actual = tuple(kconf.syms[name].str_value for name in names)
        if actual == expected:
            result.passed += 1
        else:
            result.failed += 1
            result.failed_names.append(label)
            logger.error("%s memory layout: expected %s, got %s",
                         label, expected, actual)
    return result
