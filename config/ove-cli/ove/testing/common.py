# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Shared test results, process runners and build helpers."""

import logging
import os
import re
import shutil
import sys
import tempfile
import time
from contextlib import contextmanager
from dataclasses import dataclass
from pathlib import Path

from .. import download, venv
from ..utils import run_owned_process as _run_owned_test_process
from ..utils import run, nproc
from ..build import _drop_stale_cmake_cache
from ..manifest import load_manifest


logger = logging.getLogger("ove")


def _board_dir(ove_dir, board):
    return os.path.join(ove_dir, "boards", board)


@dataclass
class TestResults:
    suite: str
    passed: int = 0
    failed: int = 0
    skipped: int = 0
    failed_names: list = None

    def __post_init__(self):
        if self.failed_names is None:
            self.failed_names = []


def _parse_cmocka(stdout: str) -> TestResults:
    """Parse CMocka test output and return aggregated results.

    Sums every ``[  PASSED  ] N test(s).`` line into the passed total.
    For failures, CMocka emits a per-suite total in the form
    ``[  FAILED  ] tests: N test(s), listed below:`` followed by one
    ``[  FAILED  ] <test_name>`` per failing test — we count via the
    aggregate line so the count matches CMocka's own bookkeeping, then
    collect the individual names.  We avoid double-counting by
    skipping the count regex on lines that begin ``[  FAILED  ] tests:``.
    """
    passed = failed = 0
    failed_names = []
    for line in stdout.splitlines():
        m = re.match(r'\[\s+PASSED\s+\]\s+(\d+)\s+test', line)
        if m:
            passed += int(m.group(1))
            continue
        # Aggregate failure line: "[  FAILED  ] <group>: N test(s), listed
        # below:".  <group> is the cmocka array name (the macro stringifies
        # it) — almost always "tests", but match ANY name with \w+ so a
        # suite that renames its array still has its count summed instead of
        # falling through to the name regex below (which would capture the
        # group name and leave failed==0 — a silent pass on the sim paths
        # that can't fall back to a process exit code).
        m = re.match(r'\[\s+FAILED\s+\]\s+\w+:\s+(\d+)\s+test', line)
        if m:
            failed += int(m.group(1))
            continue
        # Older / alternative form: "[  FAILED  ] N test(s)" with no group prefix.
        m = re.match(r'\[\s+FAILED\s+\]\s+(\d+)\s+test', line)
        if m:
            failed += int(m.group(1))
            continue
        # Individual failure name (e.g. "[  FAILED  ] test_foo" or a
        # "[  FAILED  ] GROUP SETUP" error line) — no "<group>: N test" prefix.
        m = re.match(r'\[\s+FAILED\s+\]\s+([A-Za-z_]\w*)', line)
        if m:
            failed_names.append(m.group(1))
    return TestResults(suite="", passed=passed, failed=failed,
                       failed_names=failed_names)


def _summary_failures(stdout: str):
    """Return the firmware's self-reported group-failure count, or None.

    Every test firmware ends a *complete* run with a line of the form

        === Summary: N test group(s) had failures ===

    emitted by tests/stub_main.c and every per-sim main (QEMU/Renode/native
    NuttX/Zephyr) after the suite runner returns.  Its presence is proof the
    run reached the end; N is the firmware's own authoritative failure tally
    (it includes cmocka GROUP SETUP/TEARDOWN errors, which surface as
    ``total_errors`` and so never appear in the aggregate ``[  FAILED  ]
    tests: N`` line that _parse_cmocka counts).

    Returns the integer N, or None when the line is absent — i.e. an
    incomplete run (fault, hang, or early exit).  Used by the sim drivers
    that have no usable process exit code (Renode exits 0 unconditionally;
    the native NuttX sim idles until a timeout), where scraping
    ``[  PASSED  ]`` lines alone scores a partial run as a pass.

    The last occurrence wins so a reset-and-resume firmware (the HW
    watchdog suite reboots on boot #1) is scored on its final summary.
    """
    matches = re.findall(
        r'=== Summary:\s*(\d+)\s+test group\(s\) had failures ===', stdout)
    return int(matches[-1]) if matches else None


def _run_test_binary(cmd, suite, *, summary=False, fail_on=None,
                     env=None, cwd=None, timeout=600) -> TestResults:
    """Run a test binary, print its output, and parse CMocka results."""
    with tempfile.TemporaryFile("w+", errors="replace") as log:
        start = time.monotonic()
        rc = _run_owned_test_process(cmd, env=env, timeout=timeout, stdout=log, cwd=cwd)
        elapsed = time.monotonic() - start
        log.seek(0)
        output = log.read()
    print(output, end="", flush=True)
    parsed = _parse_cmocka(output)
    parsed.suite = suite
    if rc == 124:
        parsed.failed += 1
        timed_out = timeout is not None and elapsed >= timeout
        parsed.failed_names.append(f"<timeout after {timeout} s>" if timed_out else "<exit 124>")
    if summary and not re.search(r"^=== Summary:", output, re.MULTILINE):
        parsed.failed += 1
        parsed.failed_names.append("<no summary line>")
    if fail_on is not None and re.search(fail_on, output):
        parsed.failed += 1
        parsed.failed_names.append("<sanitizer report>")
    if parsed.passed == 0 and parsed.failed == 0:
        # Binary produced no CMocka output — treat exit code as pass/fail
        if rc == 0:
            parsed.passed = 1
        else:
            parsed.failed = 1
    if rc != 0 and parsed.failed == 0:
        parsed.failed = 1
    return parsed


@contextmanager
def _kconfig_srctree(ove_dir):
    """Point kconfiglib at the oveRTOS tree for the duration of a block.

    kconfiglib reads $srctree when it parses Config.in. Setting it for the
    rest of the process would also hand it to every later subprocess, and
    NuttX's olddefconfig in the nuttx-sim build would then look for its
    Kconfig in the oveRTOS tree.
    """
    previous = os.environ.get("srctree")
    os.environ["srctree"] = ove_dir
    try:
        yield
    finally:
        if previous is None:
            del os.environ["srctree"]
        else:
            os.environ["srctree"] = previous


def _venv_env(ove_dir, base_env=None):
    """Return an env dict with .venv/bin and config/scripts prepended to PATH."""
    env = dict(base_env or os.environ)
    venv_bin = venv.bin_path(ove_dir)
    scripts_bin = os.path.join(ove_dir, "config", "scripts")
    env["PATH"] = venv_bin + os.pathsep + scripts_bin + os.pathsep + env.get("PATH", "")
    return env


def _cmake_build(src_dir, build_dir, extra_args=None, env=None):
    """Configure + build a CMake project."""
    cmake = shutil.which("cmake") or "cmake"
    _drop_stale_cmake_cache(build_dir, src_dir)
    os.makedirs(build_dir, exist_ok=True)
    cmd = [cmake]
    if extra_args:
        cmd.extend(extra_args)
    cmd.append(src_dir)
    run(cmd, cwd=build_dir, env=env)
    run([cmake, "--build", build_dir, f"-j{nproc()}"], env=env)


def _lxp_env(ove_dir):
    """Return process environment with OVE_LXP_DIR set to the ensured LXP tree."""
    from ..lxp import ensure_lxp
    env = dict(os.environ)
    env["OVE_LXP_DIR"] = ensure_lxp(ove_dir)
    return env


def _ctest_suite(ove_dir, output_dir, name, label, sanitize, configs=(False, True), options=()):
    """Configure, build and CTest tests/<name> once per zero-heap setting (None: no setting)."""
    result = TestResults(suite=label)
    env = dict(os.environ)
    if sanitize:
        env.update(ASAN_OPTIONS="detect_leaks=1:halt_on_error=1",
                   UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1", LSAN_OPTIONS="exitcode=23")
    for zero in configs:
        build = os.path.join(output_dir, "tests", name,
                             ("zero" if zero else "heap") + ("-san" if sanitize else ""))
        commands = (
            ["cmake", "-S", os.path.join(ove_dir, "tests", name), "-B", build,
             *([] if zero is None else ["-DOVE_ZERO_HEAP=" + ("ON" if zero else "OFF")]),
             "-DOVE_SANITIZE=" + ("ON" if sanitize else "OFF"), *options],
            ["cmake", "--build", build, "-j", str(nproc())],
            ["ctest", "--test-dir", build, "--output-on-failure", "--no-tests=error", "--timeout", "60",
             f"-j{nproc()}"],
        )
        ok = all(_run_owned_test_process(command, env=env, timeout=300) == 0 for command in commands)
        result.passed += int(ok)
        result.failed += int(not ok)
    return result


def _ensure_arm_toolchain(ove_dir):
    """Download ARM toolchain + picolibc source if needed, return tc dir.

    Picolibc is the libc for FreeRTOS builds (the arm-gnu-toolchain ships
    only newlib).  Source is fetched here; the meson build runs at CMake
    configure time inside cmake/toolchains/arm-cortex-m7.cmake via
    cmake/PicolibcBuild.cmake.
    """
    from ..download import download_toolchain, download_picolibc

    dl_dir = os.path.join(ove_dir, "dl")
    toolchains_dir = os.path.join(ove_dir, "output", "toolchains")
    os.makedirs(dl_dir, exist_ok=True)
    os.makedirs(toolchains_dir, exist_ok=True)

    manifest = load_manifest(ove_dir)

    # Picolibc source (small, idempotent — no-op if already cloned).
    if not download_picolibc({}, dl_dir, manifest=manifest):
        logger.error("picolibc source download failed")
        sys.exit(1)

    # Check sentinel first
    sentinel = os.path.join(toolchains_dir, "path.txt")
    if os.path.isfile(sentinel):
        tc_dir = Path(sentinel).read_text().strip()
        if os.path.isfile(os.path.join(tc_dir, "bin", "arm-none-eabi-gcc")):
            return tc_dir

    ok = download_toolchain({}, dl_dir, toolchains_dir, manifest=manifest)
    if not ok:
        logger.error("ARM toolchain download failed")
        sys.exit(1)

    tc_dir = Path(sentinel).read_text().strip()
    return tc_dir


def _zephyr_sdk_build_env(ove_dir, env=None):
    """Ensure the pinned Zephyr SDK and return an env for ARM Zephyr builds."""
    from ..download import download_zephyr_sdk, zephyr_sdk_env

    dl_dir = os.path.join(ove_dir, "dl")
    toolchains_dir = os.path.join(ove_dir, "output", "toolchains")
    os.makedirs(dl_dir, exist_ok=True)
    os.makedirs(toolchains_dir, exist_ok=True)

    manifest = load_manifest(ove_dir)
    sdk_dir = download_zephyr_sdk(dl_dir, toolchains_dir, manifest=manifest)
    if sdk_dir is None:
        logger.error("Zephyr SDK unavailable")
        sys.exit(1)
    return zephyr_sdk_env(env or os.environ, sdk_dir)


def _ensure_stm32f746_renode_deps(ove_dir):
    """Ensure pinned STM32CubeF7 + lwIP checkouts exist in dl/ and return their paths."""
    manifest = load_manifest(ove_dir)
    cube_dir = download.ensure_stm32cubef7(ove_dir, manifest=manifest)
    lwip_dir = download.ensure_lwip(ove_dir, manifest=manifest)
    return cube_dir, lwip_dir


def _run_extra_binaries(build, names, suite, results, env=None):
    """Run the listed binaries and count missing binaries as failures."""
    for name in names:
        path = os.path.join(build, name)
        if not os.path.exists(path):
            results.failed += 1
            results.failed_names.append(f"<missing {name}>")
            continue
        logger.info("Running %s", name)
        extra = _run_test_binary([path], suite, cwd=build, env=env)
        results.passed += extra.passed
        results.failed += extra.failed
        results.skipped += extra.skipped
        results.failed_names += extra.failed_names


def _lcov_filter_ove_sources(lcov, raw, filtered, ove_dir, *,
                             extra_ignore=None):
    """Reduce a raw lcov tracefile to oveRTOS source files only.

    We allowlist (--extract) the four first-party directories instead of
    denylisting (--remove) known-bad paths. This catches every source of
    pollution by construction — RTOS internals (Zephyr's posix arch, NuttX
    libs, FreeRTOS kernel), SDK libc headers (e.g. zephyr-sdk-*/
    arm-zephyr-eabi/sys-include), CMocka, generated files in build
    artifacts, and any new third-party code that lands in dl/ later.
    """
    # Canonicalize — lcov matches --extract patterns literally against the
    # tracefile's SF: paths, which are already canonical. A stray `..` in
    # ove_dir would silently match nothing.
    ove_dir = os.path.realpath(ove_dir)
    patterns = [
        f"{ove_dir}/src/*",
        f"{ove_dir}/backends/*",
        f"{ove_dir}/bindings/*",
        f"{ove_dir}/include/*",
    ]
    ignore = ["unused", "empty", "inconsistent"]
    if extra_ignore:
        ignore.extend(extra_ignore)
    run([lcov, "--extract", raw, *patterns,
         "--rc", "branch_coverage=1",
         "--output-file", filtered,
         "--ignore-errors", ",".join(ignore)])
