# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""RTOS simulators, QEMU, Renode and configuration matrices."""

import logging
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path
from types import SimpleNamespace

from .. import download, patch_tree, venv
from ..utils import run, nproc, apply_defconfig_overlay
from ..board_yaml import nuttx_board_config, zephyr_board
from ..build import _drop_stale_cmake_cache, _prepare_zephyr_build_dir
from ..manifest import load_manifest
from ..venv import require_zephyr_python as _require_zephyr_python
from ..workspace import WORKSPACE_DIR_ENV

from .common import (
    TestResults,
    _board_dir,
    _cmake_build,
    _ensure_arm_toolchain,
    _ensure_stm32f746_renode_deps,
    _lcov_filter_ove_sources,
    _parse_cmocka,
    _run_owned_test_process,
    _run_test_binary,
    _summary_failures,
    _venv_env,
    _zephyr_sdk_build_env,
)

logger = logging.getLogger("ove")


def test_freertos_cv_context_arm(ove_dir, output_dir):
    rows = [(0, 0, 0, zero, False) for zero in (0, 1)]
    rows += [(1, enforce, allow, zero, False) for enforce in (0, 1) for allow in (0, 1) for zero in (0, 1)]
    rows += [(mpu, mpu, 0, zero, True) for mpu in (0, 1) for zero in (0, 1)]
    profiles = {f"{'v1' if mpu else 'ordinary'}-enforce{enforce}-allow{allow}-"
                f"{'zero' if zero else 'heap'}{'-trace' if trace else ''}":
                {"OVE_MPU_V1": mpu, "OVE_ZERO_HEAP": zero, "OVE_ALLOW_UNPRIVILEGED_CRITICAL": allow,
                 "OVE_SYSCALL_ENFORCE": enforce, "OVE_NATIVE_TRACE": int(trace), "OVE_ERRATUM": 1 - mpu}
                for mpu, enforce, allow, zero, trace in rows}
    return _freertos_arm_profiles(ove_dir, output_dir, "freertos_condvar_context", "freertos-cv-context-arm",
                                  "arm", "cv_context_target", profiles)


def test_freertos_event_waiters_arm(ove_dir, output_dir):
    """Check real shared Event waits, IRQ masks and syscall entry."""
    rows = [(mpu, enforce, abort, zero, False) for mpu in (0, 1) for abort in (0, 1)
            for zero in (0, 1) for enforce in ((0, 1) if mpu else (0,))]
    rows += [(mpu, mpu, 0, zero, True) for mpu in (0, 1) for zero in (0, 1)]
    profiles = {f"{'v1' if mpu else 'ordinary'}-enforce{enforce}-abort{abort}-"
                f"{'zero' if zero else 'heap'}{'-trace' if trace else ''}":
                {"OVE_MPU_V1": mpu, "OVE_ZERO_HEAP": zero, "OVE_NATIVE_ABORT": abort,
                 "OVE_SYSCALL_ENFORCE": enforce, "OVE_NATIVE_TRACE": int(trace), "OVE_ERRATUM": 1 - mpu}
                for mpu, enforce, abort, zero, trace in rows}
    return _freertos_arm_profiles(ove_dir, output_dir, "freertos_event_waiters", "freertos-event-waiters-arm",
                                  "arm", "event_waiters_target", profiles)


def test_freertos_event_timeouts_arm(ove_dir, output_dir):
    """Check real ordinary/V1 Event callers and native abort compatibility."""
    on = {False: "OFF", True: "ON"}
    profiles = {("v1-" if mpu else "ordinary-") + ("abort-" if abort else "default-") + ("zero" if zero else "heap"):
                {"OVE_MPU_V1": on[mpu], "OVE_ZERO_HEAP": on[zero], "OVE_NATIVE_ABORT": on[abort]}
                for mpu in (False, True) for abort in (False, True) for zero in (False, True)}
    return _freertos_arm_profiles(ove_dir, output_dir, "freertos_event_timeouts", "freertos-event-timeouts-arm",
                                  "target", "event_timeout_target", profiles)


def _freertos_arm_profiles(ove_dir, output_dir, name, label, source, binary, profiles):
    """Build tests/<name>/<source> per {profile: CMake options} and run each on QEMU."""
    kernel = download.ensure_freertos_kernel(ove_dir)
    toolchain = _ensure_arm_toolchain(ove_dir)
    result = TestResults(suite=label, failed=int(not profiles))
    for profile, options in profiles.items():
        build = os.path.join(output_dir, "tests", name, "arm", profile)
        commands = (
            ["cmake", "-S", os.path.join(ove_dir, "tests", name, source), "-B", build,
             "-DOVE_TOOLCHAIN_DIR=" + toolchain, "-DFREERTOS_PATH=" + kernel,
             "-DCMAKE_TOOLCHAIN_FILE=" + os.path.join(ove_dir, "boards", "qemu-mps2-an500", "cmake",
                                                      "arm-none-eabi.cmake")]
            + [f"-D{key}={value}" for key, value in options.items()],
            ["cmake", "--build", build, "-j", str(nproc())],
            ["qemu-system-arm", "-M", "mps2-an500", "-cpu", "cortex-m7", "-m", "16", "-nographic",
             "-monitor", "none", "-semihosting-config", "enable=on,target=native",
             "-kernel", os.path.join(build, binary)],
        )
        ok = all(_run_owned_test_process(command, env=dict(os.environ), timeout=timeout) == 0
                 for command, timeout in zip(commands, (240, 240, 60)))
        print(f"{label} {profile}: {'PASS' if ok else 'FAIL'}", flush=True)
        result.passed += int(ok)
        result.failed += int(not ok)
    return result


def test_eventgroup_deferred_arm(ove_dir, output_dir):
    """Check real SysTick/daemon delivery and native MPU V1 caller preservation."""
    profiles = {("mpu-" if mpu else "daemon-") + ("zero" if zero else "heap"):
                {"OVE_MPU_V1": int(mpu), "OVE_ZERO_HEAP": int(zero)}
                for mpu in (False, True) for zero in (False, True)}
    return _freertos_arm_profiles(ove_dir, output_dir, "eventgroup_deferred", "eventgroup-deferred-arm",
                                  "target", "eventgroup_target", profiles)


def test_infer_target(ove_dir, output_dir):
    """Qualify the original models on Cortex-M7 in both allocation modes."""
    del output_dir
    result = TestResults(suite="infer-target")
    rc = _run_owned_test_process(
        [sys.executable, os.path.join(ove_dir, "tests", "infer_target", "run.py")],
        env=dict(os.environ), timeout=1200, cleanup_timeout=15, cwd=ove_dir)
    result.passed = int(rc == 0)
    result.failed = int(rc != 0)
    return result


def _run_an500(elf, env):
    return _run_owned_test_process(
        ["qemu-system-arm", "-M", "mps2-an500", "-cpu", "cortex-m7", "-m", "16",
         "-nographic", "-semihosting", "-kernel", elf], env=env, timeout=30)


def _arm_cmake_args(ove_dir, toolchain):
    return ["-DOVE_TOOLCHAIN_DIR=" + toolchain,
            "-DCMAKE_TOOLCHAIN_FILE=" + os.path.join(
                ove_dir, "boards", "qemu-mps2-an500", "cmake", "arm-none-eabi.cmake")]


def _rust_async_arm(ove_dir, output_dir, *, bus):
    """Run the no_std Embassy path on the Cortex-M7 kernel port."""
    sdk = download.ensure_stm32cubef7(ove_dir) if bus == "i2c" else None
    kernel = download.ensure_freertos_kernel(ove_dir)
    toolchain = _ensure_arm_toolchain(ove_dir)
    source = os.path.join(ove_dir, "tests", f"{bus}_async_freertos")
    build = os.path.join(output_dir, "tests", f"rust_async_{bus}_arm")
    os.makedirs(build, exist_ok=True)
    target = os.path.join(build, "rust")
    triple = "thumbv7em-none-eabihf"
    library = os.path.join(target, triple, "release", f"libove_async_{bus}_arm_tests.a")
    prefix = f"OVE_RUST_{bus.upper()}"
    args = [f"-D{prefix}_TEST=ON", f"-D{prefix}_LIBRARY={library}", "-DFREERTOS_PATH=" + kernel]
    includes = [source, os.path.join(kernel, "include"),
                os.path.join(kernel, "portable", "GCC", "ARM_CM7", "r0p1")]
    if bus == "spi":
        args.insert(0, "-DOVE_ARM=ON")
        includes.append(os.path.join(ove_dir, "tests", "spi_native", "sdk"))
        binary = "ove_test_spi_freertos"
    else:
        args.append("-DSTM32_CUBE_PATH=" + sdk)
        includes.extend([os.path.join(sdk, "Drivers", "STM32F7xx_HAL_Driver", "Inc"),
                         os.path.join(sdk, "Drivers", "CMSIS", "Device", "ST", "STM32F7xx", "Include"),
                         os.path.join(sdk, "Drivers", "CMSIS", "Include")])
        binary = "ove_test_i2c_stm32"
    run(["cmake", "-S", source, "-B", build, *args, *_arm_cmake_args(ove_dir, toolchain)])
    jobs = str(os.cpu_count() or 1)
    run(["cmake", "--build", build, "--target", "storage_sizes", "-j", jobs])
    generated = os.path.join(build, "generated")
    os.makedirs(generated, exist_ok=True)
    config = f"#define {prefix}_TEST 1\n" + (Path(source) / "ove_config.h").read_text()
    (Path(generated) / "ove_config.h").write_text(config)
    env = dict(os.environ)
    env.pop("DOCS_RS", None)
    env.update({
        "OVE_DIR": ove_dir, "OVE_GEN_DIR": generated,
        "OVE_STORAGE_SIZES": os.path.join(build, "ove_storage_sizes.env"),
        "CARGO_TARGET_DIR": target, "RUSTFLAGS": "-Ctarget-cpu=cortex-m7", "RUST_IS_NATIVE": "0",
        "ARM_SYSROOT_INCLUDE": os.path.join(toolchain, "arm-none-eabi", "include"),
        "BINDGEN_EXTRA_CLANG_ARGS": "-DSTM32F746xx=1 " + " ".join("-I" + path for path in includes),
    })
    rc = _run_owned_test_process(
        ["cargo", "build", "--release", "--target", triple, "--manifest-path",
         os.path.join(ove_dir, "tests", f"rust_async_{bus}", "arm", "Cargo.toml")], env=env, timeout=300)
    if rc == 0:
        rc = _run_owned_test_process(["cmake", "--build", build, "-j", jobs], env=env, timeout=180)
    if rc == 0:
        rc = _run_an500(os.path.join(build, binary), env)
    return TestResults(suite=f"rust-async-{bus}-arm", passed=int(rc == 0), failed=int(rc != 0))


def _retirement_freertos(ove_dir, output_dir, *, bus):
    sdk = download.ensure_stm32cubef7(ove_dir) if bus == "i2c" else None
    kernel = download.ensure_freertos_kernel(ove_dir)
    result = TestResults(suite=f"{bus}-retirement-freertos")
    name = f"{bus}_async_freertos"
    source = os.path.join(ove_dir, "tests", name)
    build = os.path.join(output_dir, "tests", name)
    args = ["-DFREERTOS_PATH=" + kernel]
    if bus == "spi":
        binary = "ove_test_spi_freertos"
        _cmake_build(source, build, extra_args=args)
        rc = _run_owned_test_process([os.path.join(build, binary)], env=dict(os.environ), timeout=30)
        result.passed += int(rc == 0)
        result.failed += int(rc != 0)
        build += "_arm"
        args = [*args, "-DOVE_ARM=ON"]
    else:
        binary = "ove_test_i2c_stm32"
        args.append("-DSTM32_CUBE_PATH=" + sdk)

    args.extend(_arm_cmake_args(ove_dir, _ensure_arm_toolchain(ove_dir)))
    _cmake_build(source, build, extra_args=args)
    rc = _run_an500(os.path.join(build, binary), dict(os.environ))
    result.passed += int(rc == 0)
    result.failed += int(rc != 0)
    return result


def _retirement_zephyr(ove_dir, output_dir, *, bus):
    name = f"{bus}_async_zephyr"
    source = os.path.join(ove_dir, "tests", name)
    result = _run_zephyr_native_sim(
        ove_dir, output_dir, build_subdir=name, label=f"{bus}-retirement-zephyr",
        source_dir=source, owned_timeout=30)
    if bus == "spi" or result.failed:
        return result

    west = venv.bin_path(ove_dir, "west")
    ws_dir = _resolve_zephyr_test_workspace(ove_dir, west)
    env = _zephyr_sdk_build_env(ove_dir)
    env["ZEPHYR_BASE"] = os.path.join(ws_dir, "zephyr")
    build = os.path.join(output_dir, "tests", "i2c_async_zephyr_arm")
    _prepare_zephyr_build_dir(build, env["ZEPHYR_BASE"])
    run([west, "build", "-b", "mps2/an500", "-d", build, source], env=env)
    rc = _run_an500(os.path.join(build, "zephyr", "zephyr.elf"), env)
    result.passed += int(rc == 0)
    result.failed += int(rc != 0)
    return result


def _retirement_nuttx(ove_dir, output_dir, *, bus):
    """Exercise real native pthread/descriptor and reserved-heap retirement."""
    kernel, applications, _ = _nuttx_fetch_sources(ove_dir)
    label = f"{bus}-retirement-nuttx"
    fixture = os.path.join(ove_dir, "tests", "sim", label)
    result = TestResults(suite=label)
    toolchain = _ensure_arm_toolchain(ove_dir)
    for mode in ("heap", "zeroheap", "debug-zeroheap"):
        base = os.path.join(output_dir, "tests", f"{bus}_async_nuttx_qemu_{mode}")
        apps = os.path.join(base, "nuttx-apps")
        _nuttx_stage_test_apps(ove_dir, applications, apps, label)
        overlays = [os.path.join(ove_dir, "tests", "sim", "nuttx-qemu", "nuttx_test_defconfig"),
                    os.path.join(fixture, "retirement_defconfig")]
        if mode == "debug-zeroheap":
            overlays.append(os.path.join(fixture, "debug_defconfig"))
        build = os.path.join(base, "build")
        _nuttx_cmake_build(
            ove_dir, nuttx_src=kernel, apps_build=apps, build_dir=build,
            board_config="mps2-an500:nsh", defconfig_overlays=overlays,
            extra_env={"PATH": os.path.join(toolchain, "bin") + os.pathsep + os.environ["PATH"]},
            variant_dir=fixture, cmake_extra_args=[
                f"-DOVE_{bus.upper()}_ZERO_HEAP=" + ("OFF" if mode == "heap" else "ON")])
        rc = _run_an500(os.path.join(build, "nuttx"), dict(os.environ))
        result.passed += int(rc == 0)
        result.failed += int(rc != 0)
        if rc != 0:
            result.failed_names.append(mode)
    return result


def test_qemu_nuttx_zh_realloc(ove_dir, output_dir):
    """Check the NuttX zero-heap realloc hook under KASan on QEMU AN500."""
    kernel, applications, _ = _nuttx_fetch_sources(ove_dir)
    fixture = os.path.join(ove_dir, "tests", "sim", "nuttx-zh-realloc")
    base = os.path.join(output_dir, "tests", "qemu_nuttx_zh_realloc")
    apps = os.path.join(base, "nuttx-apps")
    _nuttx_stage_test_apps(ove_dir, applications, apps, "nuttx-zh-realloc")
    qemu_tests = os.path.join(ove_dir, "tests", "sim", "nuttx-qemu")
    build = os.path.join(base, "build")
    toolchain = _ensure_arm_toolchain(ove_dir)
    _nuttx_cmake_build(
        ove_dir, nuttx_src=kernel, apps_build=apps, build_dir=build,
        board_config="mps2-an500:nsh",
        defconfig_overlays=[os.path.join(qemu_tests, "nuttx_test_defconfig"),
                            os.path.join(qemu_tests, "nuttx_test_kasan_defconfig")],
        extra_env={"PATH": os.path.join(toolchain, "bin") + os.pathsep + os.environ["PATH"]},
        variant_dir=fixture)
    log = os.path.join(base, "run.log")
    with open(log, "wb") as stream:
        rc = _run_owned_test_process(["qemu-system-arm", "-M", "mps2-an500",
                                     "-cpu", "cortex-m7", "-m", "16", "-nographic",
                                     "-semihosting", "-kernel", os.path.join(build, "nuttx")],
                                     env=dict(os.environ), timeout=30, stdout=stream)
    with open(log, errors="replace") as stream:
        stdout = stream.read()
    print(stdout, end="")
    result = TestResults(suite="qemu-nuttx-zh-realloc")
    if rc == 0 and not re.search(NUTTX_SANITIZER_REPORT, stdout):
        result.passed = 1
    else:
        result.failed = 1
        result.failed_names.append(f"<exit {rc} or sanitizer report>")
    return result


def test_i2c_native_arm(ove_dir, output_dir):
    """Check native I2C counts with vendor types and the actual Cortex-M7 port."""
    sdk = download.ensure_stm32cubef7(ove_dir)
    kernel = download.ensure_freertos_kernel(ove_dir)
    toolchain = _ensure_arm_toolchain(ove_dir)
    build = os.path.join(output_dir, "tests", "i2c_native_arm")
    _cmake_build(os.path.join(ove_dir, "tests", "i2c_native", "freertos"), build,
                 extra_args=["-DFREERTOS_PATH=" + kernel, "-DSTM32_CUBE_PATH=" + sdk,
                             "-DOVE_TOOLCHAIN_DIR=" + toolchain,
                             "-DCMAKE_TOOLCHAIN_FILE=" + os.path.join(
                                 ove_dir, "boards", "qemu-mps2-an500", "cmake", "arm-none-eabi.cmake")])
    rc = _run_owned_test_process(
        ["qemu-system-arm", "-M", "mps2-an500", "-cpu", "cortex-m7", "-m", "16",
         "-nographic", "-semihosting", "-kernel", os.path.join(build, "ove_test_i2c_stm32")],
        env=dict(os.environ), timeout=30)
    return TestResults(suite="i2c-native-arm", passed=int(rc == 0), failed=int(rc != 0))


def test_i2c_native_zephyr(ove_dir, output_dir):
    """Check the actual Zephyr provider and driver message/count boundary."""
    return _run_zephyr_native_sim(
        ove_dir, output_dir, build_subdir="i2c_native_zephyr", label="i2c-native-zephyr",
        source_dir=os.path.join(ove_dir, "tests", "i2c_native", "zephyr"), owned_timeout=30)


def _nuttx_fetch_sources(ove_dir):
    """Resolve NuttX kernel + apps + CMocka (dev trees or manifest pins)."""
    return download.ensure_nuttx_sources(ove_dir)


def _nuttx_stage_test_apps(ove_dir, apps_dl, apps_build, app_subdir):
    """Stage nuttx-apps into *apps_build* and register the test app.

    In nuttx-apps dev mode, refresh *apps_build* from *apps_dl* (ignoring
    ``.git`` and using ``shutil.copy`` so mtimes advance even on reverts) so
    uncommitted edits in ``output/dev/nuttx-apps/`` take effect immediately.
    In pinned mode, apply ``config/patches/nuttx-apps/`` via a shared patched
    worktree when present and copy fresh whenever the resolved source changes
    (e.g. toggling dev <-> pinned, advancing pin, or editing patches).
    """
    from .. import nuttx as nuttx_dev

    marker = os.path.join(apps_build, ".ove-apps-source")
    if nuttx_dev.is_apps_dev_mode(ove_dir):
        source_key = f"dev:{os.path.realpath(apps_dl)}"
        if os.path.isdir(apps_build):
            shutil.rmtree(apps_build)
        shutil.copytree(apps_dl, apps_build, symlinks=True,
                        ignore=shutil.ignore_patterns(".git"),
                        copy_function=shutil.copy)
        with open(marker, "w", encoding="utf-8") as f:
            f.write(source_key + "\n")
    else:
        apps_src = apps_dl
        layers = [("global patch",
                   os.path.join(ove_dir, "config", "patches", "nuttx-apps"))]
        if (patch_tree.patch_files(layers[0][1])
                and os.path.exists(os.path.join(os.path.realpath(apps_dl), ".git"))):
            source_record = SimpleNamespace(
                build_dir=os.path.dirname(os.path.abspath(apps_build)))
            apps_src = patch_tree.shared_patched_tree(source_record, apps_dl, layers)
        source_key = f"pinned:{os.path.realpath(apps_src)}"
        recorded = None
        if os.path.isfile(marker):
            with open(marker, encoding="utf-8") as f:
                recorded = f.read().strip()
        if not os.path.isdir(apps_build) or recorded != source_key:
            if os.path.isdir(apps_build):
                shutil.rmtree(apps_build)
            logger.debug("Copying NuttX apps to build tree...")
            shutil.copytree(
                apps_src, apps_build, symlinks=True,
                ignore=shutil.ignore_patterns(".git", ".ove_patch_state.json"),
                copy_function=shutil.copy)
            with open(marker, "w", encoding="utf-8") as f:
                f.write(source_key + "\n")
    _nuttx_register_test_app(ove_dir, apps_build, app_subdir)


def _nuttx_register_test_app(ove_dir, apps_build, app_subdir):
    """Stage tests/sim/<app_subdir>/nuttx_app as nuttx-apps/external/ove_test
    in `apps_build`. Drops both an `add_subdirectory(ove_test)` CMakeLists
    and an `external/Kconfig` source line so the kernel's CMake-driven
    Kconfig sees CONFIG_EXTERNAL_OVE_TEST."""
    ext_dir = os.path.join(apps_build, "external")
    os.makedirs(ext_dir, exist_ok=True)
    test_dest = os.path.join(ext_dir, "ove_test")
    if os.path.exists(test_dest):
        shutil.rmtree(test_dest)
    shutil.copytree(
        os.path.join(ove_dir, "tests", "sim", app_subdir, "nuttx_app"),
        test_dest)
    with open(os.path.join(ext_dir, "Kconfig"), "w") as f:
        f.write('source "$APPSDIR/external/ove_test/Kconfig"\n')
    with open(os.path.join(ext_dir, "CMakeLists.txt"), "w") as f:
        f.write('add_subdirectory(ove_test)\n')


def _nuttx_cmake_build(ove_dir, *, nuttx_src, apps_build, build_dir,
                       board_config, defconfig_overlays, variant_dir=None,
                       extra_env=None, hw=False, cmake_extra_args=None):
    """Configure + build a NuttX target via CMake. Two-phase to thread our
    test defconfig overlays through Kconfig:

      1. cmake configure → generates build_dir/.config from the board
         defconfig + olddefconfig.
      2. apply_defconfig_overlay() + olddefconfig (kconfiglib) merges our
         overlays into .config.
      3. cmake re-configure → nuttx_mkconfig sees .config != .config.prev
         and regenerates include/nuttx/config.h, then cmake --build runs
         the kernel + libapps build.

    Build artifacts live under build_dir."""
    from .. import nuttx as nuttx_dev

    kernel_dev = nuttx_dev.is_dev_mode(ove_dir)
    apps_dev = nuttx_dev.is_apps_dev_mode(ove_dir)
    # Keep the record beside the generated CMake directory: a source-key
    # change removes that directory, while copied test apps stay intact.
    source_record = SimpleNamespace(build_dir=os.path.dirname(os.path.abspath(build_dir)))
    if not kernel_dev:
        nuttx_src = patch_tree.shared_patched_tree(source_record, nuttx_src, [
            ("global patch", os.path.join(ove_dir, "config", "patches", "nuttx"))])
    _drop_stale_cmake_cache(build_dir, nuttx_src, apps_dir=apps_build)

    apps_marker = os.path.join(apps_build, ".ove-apps-source")
    build_apps_marker = os.path.join(build_dir, ".ove-apps-source")
    apps_source = None
    if os.path.isfile(apps_marker):
        with open(apps_marker, encoding="utf-8") as f:
            apps_source = f.read().strip()
    if apps_source is not None and os.path.isdir(build_dir):
        recorded_apps = None
        if os.path.isfile(build_apps_marker):
            with open(build_apps_marker, encoding="utf-8") as f:
                recorded_apps = f.read().strip()
        if recorded_apps != apps_source:
            logger.info("NuttX apps source changed; reconfiguring %s", build_dir)
            shutil.rmtree(build_dir)

    if apps_dev:
        apps_kconfig = os.path.join(build_dir, "nuttx-apps", "Kconfig")
        if os.path.isfile(apps_kconfig):
            os.unlink(apps_kconfig)

    # The venv goes on top of extra_env's PATH (the cross toolchain's), so NuttX's
    # find_program(olddefconfig) finds kconfiglib without an activated venv.
    env = _venv_env(ove_dir, {**os.environ, **(extra_env or {})})

    if variant_dir is None:
        variant_dir = os.path.join(ove_dir, "tests", "sim", "nuttx")
    cmake_defs = [
        f"-DBOARD_CONFIG={board_config}",
        f"-DOVE_DIR={ove_dir}",
        f"-DNUTTX_APPS_DIR={apps_build}",
        # Directory holding the suite's ove_config.h. Defaults to
        # tests/sim/nuttx unless the fixture supplies its own directory.
        f"-D_OVE_VARIANT_DIR={variant_dir}",
    ]
    if hw:
        # Tells the test app it runs on silicon (OVE_HW), as the FreeRTOS
        # and Zephyr hardware builds do.
        cmake_defs.append("-DOVE_HW=ON")
    cmake_defs.extend(cmake_extra_args or [])

    logger.debug(f"cmake configure: {board_config} -> {build_dir}")
    # --no-warn-unused-cli silences "Manually-specified variables were not
    # used" for OVE_DIR, which is consumed in the
    # nuttx-apps subtree (external/ove_test/CMakeLists.txt) which CMake
    # processes after the top-level pass that emits the warning.
    run(["cmake", "-G", "Ninja", "--no-warn-unused-cli",
         "-S", nuttx_src, "-B", build_dir, *cmake_defs], env=env)

    nuttx_config = os.path.join(build_dir, ".config")
    for overlay in defconfig_overlays:
        if os.path.isfile(overlay):
            apply_defconfig_overlay(nuttx_config, overlay)

    # olddefconfig with the env vars NuttX's CMake-driven Kconfig expects;
    # mirrors KCONFIG_ENV from cmake/menuconfig.cmake. APPSBINDIR points
    # at the *generated* apps Kconfig under build_dir, not the source
    # tree — CMake's nuttx_generate_kconfig() emits a top-level
    # nuttx-apps/Kconfig there that aggregates all enabled subdir
    # Kconfigs (the source tree has no such file).
    kconfig_env = dict(env)
    kconfig_env.update({
        "KCONFIG_CONFIG": nuttx_config,
        "EXTERNALDIR": "dummy",
        "APPSDIR": apps_build,
        "DRIVERS_PLATFORM_DIR": "dummy",
        "APPSBINDIR": os.path.join(build_dir, "nuttx-apps"),
        "BINDIR": build_dir,
    })
    olddefconfig = venv.bin_path(ove_dir, "olddefconfig")
    run([olddefconfig], cwd=nuttx_src, env=kconfig_env)

    # Re-run configure: nuttx_mkconfig.cmake compares .config vs .config.prev
    # and regenerates derived headers when they differ. -S must match the
    # original source dir or CMake errors out on the cache mismatch.
    run(["cmake", "-S", nuttx_src, "-B", build_dir,
         "--no-warn-unused-cli"], env=env)
    run(["cmake", "--build", build_dir, "-j", str(nproc())], env=env)
    if apps_source is not None:
        os.makedirs(build_dir, exist_ok=True)
        with open(build_apps_marker, "w", encoding="utf-8") as f:
            f.write(apps_source + "\n")
    if not kernel_dev:
        patch_tree.check_source_trees_unchanged(source_record)


def _run_nuttx_sim(ove_dir, output_dir, *, build_subdir, label, overlay=None, env=None):
    """Build and run a NuttX simulator test."""
    build_base = os.path.join(output_dir, "tests", build_subdir)
    apps_build = os.path.join(build_base, "nuttx-apps")
    build_dir = os.path.join(build_base, "build")
    nuttx_exe = os.path.join(build_dir, "nuttx")

    logger.info("Building %s", label)
    os.makedirs(build_base, exist_ok=True)

    nuttx_src, apps_dl, _ = _nuttx_fetch_sources(ove_dir)
    _nuttx_stage_test_apps(ove_dir, apps_dl, apps_build, "nuttx-qemu")

    fixture = os.path.join(ove_dir, "tests", "sim", "nuttx")
    overlays = [os.path.join(fixture, "nuttx_sim_defconfig")]
    if overlay is not None:
        overlays.append(os.path.join(fixture, overlay))
    _nuttx_cmake_build(
        ove_dir,
        nuttx_src=nuttx_src,
        apps_build=apps_build,
        build_dir=build_dir,
        board_config="sim:nsh",
        defconfig_overlays=overlays,
        cmake_extra_args=["-D_OVE_ZERO_HEAP:BOOL=OFF"],
    )

    logger.info("Running %s", label)
    timed_out = False
    try:
        result = subprocess.run(
            [nuttx_exe], timeout=60, capture_output=True, text=True,
            env={**os.environ, **env} if env is not None else None,
        )
        stdout, stderr = result.stdout, result.stderr
    except subprocess.TimeoutExpired as e:
        timed_out = True
        stdout = e.stdout.decode() if isinstance(e.stdout, bytes) else (e.stdout or "")
        stderr = e.stderr.decode() if isinstance(e.stderr, bytes) else (e.stderr or "")
    print(stdout, end="", flush=True)
    if stderr:
        print(stderr, end="", file=sys.stderr)

    parsed = _parse_cmocka(stdout)
    parsed.suite = label
    # The sim idles after the init task returns, so any exit is a failure.
    if not timed_out:
        parsed.failed = max(parsed.failed, 1)
        parsed.failed_names.append(f"<sim exited: rc {result.returncode}>")

    n = _summary_failures(stdout)
    if n is None:
        logger.error("%s: no completion summary — run stopped early", label)
        parsed.failed = max(parsed.failed, 1)
        parsed.failed_names.append("<incomplete run: no summary>")
    elif n > 0:
        parsed.failed = max(parsed.failed, n)
    if parsed.failed > 0 or parsed.passed == 0:
        logger.error("%s had failures", label)
        parsed.failed = max(parsed.failed, 1)
    return parsed


def test_nuttx(ove_dir, output_dir):
    """Build and run NuttX sim tests (uses NuttX sim board)."""
    return _run_nuttx_sim(ove_dir, output_dir,
                          build_subdir="nuttx",
                          label="nuttx-sim")


def test_nuttx_sanitize(ove_dir, output_dir):
    """Build and run NuttX sim tests with host ASan and UBSan."""
    return _run_nuttx_sim(
        ove_dir, output_dir, build_subdir="nuttx_sanitize", label="nuttx-sim-sanitize",
        overlay="nuttx_sim_asan_defconfig",
        env={
            "ASAN_OPTIONS": "halt_on_error=1:detect_leaks=0",
            "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1",
        },
    )


def test_nuttx_startup(ove_dir, output_dir):
    """Check finite constructor reentry on host and in an ARM QEMU image."""
    kernel, applications, _ = _nuttx_fetch_sources(ove_dir)
    result = TestResults(suite="nuttx-startup")
    for sanitize in (False, True):
        build = os.path.join(output_dir, "tests", "nuttx_startup" + ("_san" if sanitize else ""))
        _cmake_build(os.path.join(ove_dir, "tests", "nuttx_startup"), build,
                     extra_args=["-DOVE_NUTTX_DIR=" + kernel,
                                 "-DOVE_SANITIZE=" + ("ON" if sanitize else "OFF")])
        env = dict(os.environ)
        if sanitize:
            env.update(ASAN_OPTIONS="detect_leaks=1:halt_on_error=1",
                       UBSAN_OPTIONS="halt_on_error=1")
        cases = [("nuttx", [case]) for case in ("recursive", "acyclic", "empty", "nulls")]
        cases.append(("guard_concurrent", []))
        for binary, args in cases:
            rc = _run_owned_test_process([os.path.join(build, binary), *args],
                                         env=env, timeout=15)
            result.passed += int(rc == 0)
            result.failed += int(rc != 0)
    fixture = os.path.join(ove_dir, "tests", "sim", "nuttx-startup")
    toolchain = _ensure_arm_toolchain(ove_dir)
    for zero in (False, True):
        base = os.path.join(output_dir, "tests", "nuttx_startup_qemu" + ("_zero" if zero else ""))
        apps = os.path.join(base, "nuttx-apps")
        _nuttx_stage_test_apps(ove_dir, applications, apps, "nuttx-startup")
        build = os.path.join(base, "build")
        _nuttx_cmake_build(
            ove_dir, nuttx_src=kernel, apps_build=apps, build_dir=build,
            board_config="mps2-an500:nsh", variant_dir=fixture,
            defconfig_overlays=[os.path.join(ove_dir, "tests", "sim", "nuttx-qemu",
                                             "nuttx_test_defconfig"),
                                os.path.join(fixture, "constructors_defconfig")],
            extra_env={"PATH": os.path.join(toolchain, "bin") + os.pathsep + os.environ["PATH"]},
            cmake_extra_args=["-DOVE_CTOR_ZERO_HEAP=" + ("ON" if zero else "OFF")])
        rc = _run_owned_test_process(
            ["qemu-system-arm", "-M", "mps2-an500", "-cpu", "cortex-m7", "-m", "16",
             "-nographic", "-monitor", "none", "-semihosting", "-kernel",
             os.path.join(build, "nuttx")], env=dict(os.environ), timeout=30)
        result.passed += int(rc == 0)
        result.failed += int(rc != 0)
    return result


def _resolve_zephyr_test_workspace(ove_dir, west=None):
    """Return the Zephyr west workspace for test suites (active dev tree or pinned)."""
    return download.ensure_zephyr_workspace(ove_dir, west=west)


def _run_zephyr_native_sim(ove_dir, output_dir, *, build_subdir, label,
                            source_dir=None, owned_timeout=None):
    """Build and run a Zephyr native_sim test."""
    _require_zephyr_python(ove_dir)
    build = os.path.join(output_dir, "tests", build_subdir)
    west = venv.bin_path(ove_dir, "west")

    logger.info("Building Zephyr native_sim tests (%s)", label)
    os.makedirs(build, exist_ok=True)

    ws_dir = _resolve_zephyr_test_workspace(ove_dir, west)
    zephyr_base = os.path.join(ws_dir, "zephyr")
    _prepare_zephyr_build_dir(build, zephyr_base)

    env = dict(os.environ)
    env["ZEPHYR_BASE"] = zephyr_base
    env["ZEPHYR_TOOLCHAIN_VARIANT"] = "host"
    build_cmd = [
        west, "build",
        "-b", "native_sim/native/64",
        "-d", build,
        source_dir or os.path.join(ove_dir, "tests", "sim", "zephyr"),
    ]
    run(build_cmd, env=env)

    logger.info("Running Zephyr native_sim tests (%s)", label)
    if owned_timeout is not None:
        rc = _run_owned_test_process([os.path.join(build, "zephyr", "zephyr.exe")],
                                     env=env, timeout=owned_timeout)
        return TestResults(suite=label, passed=int(rc == 0), failed=int(rc != 0))
    return _run_test_binary(
        [os.path.join(build, "zephyr", "zephyr.exe")], label, summary=True)


def test_zephyr(ove_dir, output_dir):
    """Build and run Zephyr native_sim tests."""
    return _run_zephyr_native_sim(ove_dir, output_dir,
                                   build_subdir="zephyr",
                                   label="zephyr-native-sim")


# ── FreeRTOS QEMU shared driver ────────────────────────────────────────
def _run_freertos_qemu(ove_dir, output_dir, *, label, zero_heap=False, coverage=False):
    """Build and run a FreeRTOS QEMU ARM test variant."""
    tc_dir = _ensure_arm_toolchain(ove_dir)
    build = os.path.join(output_dir, "tests", label)
    # Coverage builds must start from a clean tree: the toolchain and
    # --coverage flags aren't in the cmake cache, and stale .gcno files
    # will mislead lcov into reporting 0% on already-instrumented objects.
    if coverage:
        shutil.rmtree(build, ignore_errors=True)
    logger.info(f"Building {label}")
    cmake_args = [
        f"-DOVE_TOOLCHAIN_DIR={tc_dir}",
        "-DOVE_ZERO_HEAP=" + ("ON" if zero_heap else "OFF"),
    ]
    if coverage:
        cmake_args.append("-DOVE_TEST_BUILD_COVERAGE=ON")
    _cmake_build(os.path.join(ove_dir, "tests", "sim", "freertos-qemu"),
                 build, extra_args=cmake_args)
    logger.info(f"Running {label}")
    qemu_run = os.path.join(ove_dir, "boards", "qemu-mps2-an500",
                            "qemu-run.sh")
    return _run_test_binary(
        [qemu_run, os.path.join(build, "ove_test_freertos_qemu"),
         "--headless", "--timeout", "45"], label)


def test_qemu_freertos(ove_dir, output_dir):
    """Build and run FreeRTOS QEMU ARM tests."""
    return _run_freertos_qemu(ove_dir, output_dir, label="qemu-freertos")


def test_qemu_freertos_zeroheap(ove_dir, output_dir):
    """Build and run FreeRTOS QEMU ARM tests (zero-heap mode)."""
    return _run_freertos_qemu(ove_dir, output_dir,
                              label="qemu-freertos-zeroheap", zero_heap=True)


# ── Renode STM32F746 shared driver ─────────────────────────────────────
def _ensure_renode(ove_dir):
    """Locate (and, if needed, download) the Renode binary pinned in
    manifest.yaml (tools.renode).  Delegates to download.download_renode
    so `ove download` / `ove ensure-toolchain renode` / the test runner
    all go through one path.  Returns the launcher path or None if unavailable.
    """
    from ..download import download_renode

    dl_dir = os.path.join(ove_dir, "dl")
    tools_dir = os.path.join(ove_dir, "output", "tools")
    os.makedirs(dl_dir, exist_ok=True)
    os.makedirs(tools_dir, exist_ok=True)
    manifest = load_manifest(ove_dir)
    return download_renode(dl_dir, tools_dir, manifest=manifest)


def _build_renode_stm32f746(ove_dir, output_dir, *, label, zero_heap=False,
                            extra_cmake=()):
    """Build an STM32F746 FreeRTOS test firmware via the existing CMake
    sim tree.  Returns the path to the produced ELF.

    `extra_cmake` is a list of extra `-D…` flags forwarded to CMake.
    The HW runner uses this to pass `-DOVE_HW=ON`, which the FreeRTOS
    sim CMakeLists routes through to the toolchain shim selection +
    stdio backend selection.
    """
    tc_dir = _ensure_arm_toolchain(ove_dir)
    cube_dir, lwip_dir = _ensure_stm32f746_renode_deps(ove_dir)
    build = os.path.join(output_dir, "tests", label)
    logger.info(f"Building {label}")
    cmake_args = [
        f"-DOVE_TOOLCHAIN_DIR={tc_dir}",
        f"-DSTM32CUBE_PATH={cube_dir}",
        f"-DLWIP_PATH={lwip_dir}",
        f"-DOVE_ZERO_HEAP={'ON' if zero_heap else 'OFF'}",
        *extra_cmake,
    ]
    _cmake_build(os.path.join(ove_dir, "tests", "sim", "renode-stm32f746-freertos"),
                 build, extra_args=cmake_args)
    return os.path.join(build, "ove_test_renode_stm32f746_freertos.elf")


def _run_renode_stm32f746(ove_dir, output_dir, *, label, zero_heap=False):
    """Build an STM32F746 test firmware and run it under Renode.

    Output is captured via a SemihostingUart attached by test.resc and
    written to <build>/uart.log; the existing `_parse_cmocka` reads that
    for pass/fail tallies.  Semihosting SYS_EXIT_EXTENDED is unsupported
    in Renode 1.16.x, so the firmware falls through after the test
    summary and we rely on `emulation RunFor` inside test.resc to bound
    simulated time; the harness caps wall-clock at 300 s.
    """
    elf = _build_renode_stm32f746(ove_dir, output_dir,
                                  label=label, zero_heap=zero_heap)
    resc = os.path.join(ove_dir, "tests", "sim", "renode-stm32f746-freertos", "test.resc")
    return _renode_run_elf(ove_dir, output_dir,
                           label=label, elf=elf, resc=resc)


def _renode_run_elf(ove_dir, output_dir, *, label, elf, resc):
    """Launch a pre-built ELF under Renode using a sim's test.resc.

    Shared body of `_run_renode_stm32f746` and the Zephyr/NuttX-Renode
    drivers below — only the build step varies between RTOSes.  See
    `_run_renode_stm32f746` for the rationale on capture + parsing.
    """
    renode = _ensure_renode(ove_dir)
    if renode is None:
        if os.environ.get("CI"):
            return TestResults(suite=label, failed=1, failed_names=["<Renode unavailable>"])
        logger.warning(f"{label}: Renode unavailable — skipping")
        return TestResults(suite=label, skipped=1)

    build = os.path.join(output_dir, "tests", label)
    uart_out = os.path.join(build, "uart.log")
    renode_log = os.path.join(build, "renode.log")
    for f in (uart_out, renode_log):
        try:
            os.remove(f)
        except OSError:
            pass

    logger.info(f"Running {label}")
    cmd = [renode, "--console", "--disable-xwt", "--plain",
           "-e", f"$bin = @{elf}",
           "-e", f"$uart_out = @{uart_out}",
           "-e", f"$rlog = @{renode_log}",
           "-e", f"include @{resc}",
           "-e", "quit"]
    try:
        r = subprocess.run(cmd, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, text=True, timeout=300)
    except subprocess.TimeoutExpired:
        logger.error(f"{label}: Renode timed out after 300 s")
        return TestResults(suite=label, passed=0, failed=1,
                           failed_names=["<renode timeout>"])

    output = ""
    if os.path.isfile(uart_out):
        with open(uart_out, encoding="utf-8", errors="replace") as f:
            output = f.read()
    print(output, end="")
    parsed = _parse_cmocka(output)
    parsed.suite = label
    # Renode ignores ARM semihosting exit (the process exits 0 regardless),
    # so r.returncode can't distinguish a clean finish from a fault/hang.
    # Require the firmware's end-of-run summary line as proof of completion
    # (see _summary_failures): its absence means the run stopped early — a
    # partial run that printed some [ PASSED ] lines before faulting would
    # otherwise score green.  N>0 is the firmware's own tally (includes
    # cmocka GROUP errors _parse_cmocka cannot see).
    n = _summary_failures(output)
    if n is None:
        parsed.failed = max(parsed.failed, 1)
        parsed.failed_names.append("<incomplete run: no summary>")
    elif n > 0:
        parsed.failed = max(parsed.failed, n)
    # Defence-in-depth: a non-zero Renode exit (e.g. tool error) still fails.
    if r.returncode != 0 and parsed.failed == 0:
        parsed.failed = 1
    elif parsed.passed == 0 and parsed.failed == 0:
        parsed.failed = 1
        parsed.failed_names.append("<no tests ran>")
    return parsed


def _run_renode_stm32f746_nuttx(ove_dir, output_dir, *, label, zero_heap=False):
    """Build a NuttX stm32f746g-disco firmware and run it under Renode."""
    elf = _build_renode_stm32f746_nuttx(ove_dir, output_dir,
                                       label=label, zero_heap=zero_heap)
    resc = os.path.join(ove_dir, "tests", "sim", "renode-stm32f746-nuttx", "test.resc")
    return _renode_run_elf(ove_dir, output_dir,
                           label=label, elf=elf, resc=resc)


def _build_renode_stm32f746_nuttx(ove_dir, output_dir, *, label, zero_heap=False,
                                  hw=False):
    """Build a NuttX stm32f746g-disco firmware via CMake. Returns the path
    to the produced ELF (NuttX names it `nuttx`, no suffix). The HW
    runner reuses this with `hw=True`, which only defines OVE_HW for the
    test app — NuttX's stm32f7 backend already writes via USART1 by
    default."""
    tc_dir = _ensure_arm_toolchain(ove_dir)
    build_base = os.path.join(output_dir, "tests", label)
    apps_build = os.path.join(build_base, "nuttx-apps")
    build_dir = os.path.join(build_base, "build")

    logger.info(f"Building {label}")
    os.makedirs(build_base, exist_ok=True)

    nuttx_src, apps_dl, _ = _nuttx_fetch_sources(ove_dir)
    _nuttx_stage_test_apps(ove_dir, apps_dl, apps_build, "renode-stm32f746-nuttx")

    extra_env = {
        "PATH": os.path.join(tc_dir, "bin") + os.pathsep + os.environ["PATH"],
    }
    overlays = [
        os.path.join(ove_dir, "tests", "sim", "renode-stm32f746-nuttx",
                     "nuttx_test_defconfig"),
    ]

    _nuttx_cmake_build(
        ove_dir,
        nuttx_src=nuttx_src,
        apps_build=apps_build,
        build_dir=build_dir,
        board_config=nuttx_board_config(_board_dir(ove_dir, "stm32f746g-discovery")),
        defconfig_overlays=overlays,
        extra_env=extra_env,
        hw=hw,
        cmake_extra_args=[f"-D_OVE_ZERO_HEAP:BOOL={'ON' if zero_heap else 'OFF'}"],
    )

    return os.path.join(build_dir, "nuttx")


def test_renode_stm32f746_nuttx(ove_dir, output_dir):
    """Build + run the STM32F746 NuttX heap test firmware under Renode."""
    return _run_renode_stm32f746_nuttx(ove_dir, output_dir,
        label="renode-stm32f746-nuttx")


def test_renode_stm32f746_nuttx_zeroheap(ove_dir, output_dir):
    """Build + run the STM32F746 NuttX zero-heap firmware under Renode."""
    return _run_renode_stm32f746_nuttx(ove_dir, output_dir,
        label="renode-stm32f746-nuttx-zeroheap", zero_heap=True)


def _build_renode_stm32f746_zephyr(ove_dir, output_dir, *, label, zero_heap=False,
                                   extra_cmake=()):
    """Build a Zephyr stm32f746g_disco firmware via west.  Returns the
    path to the produced zephyr.elf.

    `extra_cmake` is a list of extra `-D…` flags forwarded to the
    CMake invocation.  The HW runner uses this to pass `-DOVE_HW=ON`.
    """
    _require_zephyr_python(ove_dir)
    build = os.path.join(output_dir, "tests", label)
    west = venv.bin_path(ove_dir, "west")

    logger.info(f"Building {label}")
    os.makedirs(build, exist_ok=True)

    hash_dir = _resolve_zephyr_test_workspace(ove_dir, west)

    env = _zephyr_sdk_build_env(ove_dir)
    # A pristine rebuild removes symlinks inside the build directory.
    env["ZEPHYR_BASE"] = os.path.join(hash_dir, "zephyr")
    cmd = [west, "build", "-p", "auto",
           "-b", zephyr_board(_board_dir(ove_dir, "stm32f746g-discovery")),
           "-d", build,
           os.path.join(ove_dir, "tests", "sim", "renode-stm32f746-zephyr"),
           "--", f"-DOVE_ZERO_HEAP={'ON' if zero_heap else 'OFF'}",
           *extra_cmake]
    _prepare_zephyr_build_dir(build, env["ZEPHYR_BASE"])
    run(cmd, env=env)
    return os.path.join(build, "zephyr", "zephyr.elf")


def _run_renode_stm32f746_zephyr(ove_dir, output_dir, *, label, zero_heap=False):
    """Build a Zephyr stm32f746g_disco firmware and run it under Renode."""
    elf = _build_renode_stm32f746_zephyr(ove_dir, output_dir,
                                       label=label, zero_heap=zero_heap)
    resc = os.path.join(ove_dir, "tests", "sim", "renode-stm32f746-zephyr", "test.resc")
    return _renode_run_elf(ove_dir, output_dir,
                           label=label, elf=elf, resc=resc)


def test_renode_stm32f746_zephyr(ove_dir, output_dir):
    """Build + run the STM32F746 Zephyr heap test firmware under Renode."""
    return _run_renode_stm32f746_zephyr(ove_dir, output_dir,
        label="renode-stm32f746-zephyr")


def test_renode_stm32f746_zephyr_zeroheap(ove_dir, output_dir):
    """Build + run the STM32F746 Zephyr zero-heap firmware under Renode."""
    return _run_renode_stm32f746_zephyr(ove_dir, output_dir,
        label="renode-stm32f746-zephyr-zeroheap", zero_heap=True)


def test_renode_stm32f746_freertos(ove_dir, output_dir):
    """Build + run the STM32F746 heap-mode test firmware under Renode."""
    return _run_renode_stm32f746(ove_dir, output_dir,
        label="renode-stm32f746-freertos")


def test_renode_stm32f746_freertos_zeroheap(ove_dir, output_dir):
    """Build + run the STM32F746 zero-heap test firmware under Renode."""
    return _run_renode_stm32f746(ove_dir, output_dir,
        label="renode-stm32f746-freertos-zeroheap", zero_heap=True)


def test_qemu_freertos_coverage(ove_dir, output_dir):
    """Build and run FreeRTOS QEMU tests with --coverage; emit lcov tracefile.

    libgcov's default writer calls fopen/fwrite/fclose on absolute paths
    embedded at compile time (-fprofile-abs-path). Newlib's rdimon.specs
    routes those through ARM semihosting, so QEMU writes the .gcda files
    straight to the host build tree alongside the .gcno. We then run
    lcov --capture on the build dir and filter out non-oveRTOS paths.
    """
    label = "qemu-freertos-coverage"
    result = _run_freertos_qemu(ove_dir, output_dir, label=label, coverage=True)
    build = os.path.join(output_dir, "tests", label)
    cov_dir = os.path.join(output_dir, "tests", "qemu_freertos_coverage")
    os.makedirs(cov_dir, exist_ok=True)
    raw = os.path.join(cov_dir, "coverage.info")
    filtered = os.path.join(cov_dir, "coverage.filtered.info")
    tc_dir = _ensure_arm_toolchain(ove_dir)
    gcov = os.path.join(tc_dir, "bin", "arm-none-eabi-gcov")
    lcov = shutil.which("lcov")
    if not lcov:
        logger.error("lcov not installed; skipping capture")
        return result
    run([lcov, "--capture", "--directory", build,
         "--gcov-tool", gcov,
         "--output-file", raw, "--rc", "branch_coverage=1",
         "--ignore-errors", "mismatch,source,gcov,unused,inconsistent"])
    _lcov_filter_ove_sources(lcov, raw, filtered, ove_dir)
    logger.info("FreeRTOS QEMU coverage: %s", filtered)
    return result


# ── NuttX QEMU shared driver ───────────────────────────────────────────
NUTTX_SANITIZER_REPORT = r"UBSAN: |kasan detected"


def _run_nuttx_qemu(ove_dir, output_dir, *, label, zero_heap=False,
                    board_config=None, overlay=None, fail_on=None):
    """Build and run a NuttX QEMU ARM test variant via CMake.

    `board_config` selects the NuttX base config — the an500's board.yaml one
    (mps2-an500:nsh, flat) by default, or "mps2-an500:knsh" for the
    CONFIG_BUILD_PROTECTED variant.  `overlay` names a further defconfig
    overlay in tests/sim/nuttx-qemu, applied last. `zero_heap` selects the
    zero-heap app build.
    The optional `fail_on` pattern flags matching output as a sanitizer failure.
    """
    if board_config is None:
        board_config = nuttx_board_config(_board_dir(ove_dir, "qemu-mps2-an500"))
    tc_dir = _ensure_arm_toolchain(ove_dir)
    build_base = os.path.join(output_dir, "tests", label)
    apps_build = os.path.join(build_base, "nuttx-apps")
    build_dir = os.path.join(build_base, "build")
    nuttx_exe = os.path.join(build_dir, "nuttx")

    logger.info(f"Building {label}")
    os.makedirs(build_base, exist_ok=True)

    nuttx_src, apps_dl, _ = _nuttx_fetch_sources(ove_dir)
    _nuttx_stage_test_apps(ove_dir, apps_dl, apps_build, "nuttx-qemu")

    # arm-none-eabi-gcc must be discoverable for CMake's compiler probe.
    extra_env = {
        "PATH": os.path.join(tc_dir, "bin") + os.pathsep + os.environ["PATH"],
    }

    app_dir = os.path.join(ove_dir, "tests", "sim", "nuttx-qemu")
    overlays = [os.path.join(app_dir, "nuttx_test_defconfig")]
    if overlay:
        overlays.append(os.path.join(app_dir, overlay))

    _nuttx_cmake_build(
        ove_dir,
        nuttx_src=nuttx_src,
        apps_build=apps_build,
        build_dir=build_dir,
        board_config=board_config,
        defconfig_overlays=overlays,
        extra_env=extra_env,
        cmake_extra_args=[f"-D_OVE_ZERO_HEAP:BOOL={'ON' if zero_heap else 'OFF'}"],
    )

    logger.info(f"Running {label}")
    qemu_run = os.path.join(ove_dir, "boards", "qemu-mps2-an500",
                            "qemu-run.sh")
    return _run_test_binary(
        [qemu_run, nuttx_exe, "--headless", "--timeout", "45"], label,
        fail_on=fail_on)


# ── Zephyr QEMU shared driver ──────────────────────────────────────────
def _run_zephyr_qemu(ove_dir, output_dir, *, src_subdir, label,
                     board=None, run_via_west=False,
                     build_subdir=None, exit_status=False, extra_cmake=()):
    """Build and run a Zephyr QEMU ARM test variant.

    `board` selects the Zephyr board (default the an500's board.yaml one, the
    Cortex-M7 mps2/an500). Boards
    the oveRTOS an500 qemu-run.sh can't host (e.g. mps2/an521/cpu0, the Cortex-M33
    USERSPACE target) set `run_via_west=True` to run through Zephyr's own QEMU
    integration (`west build -t run`) instead.

    `exit_status` builds and runs QEMU under a deadline and passes only when
    the guest's semihosting exit status is zero.
    """
    _require_zephyr_python(ove_dir)
    if board is None:
        board = zephyr_board(_board_dir(ove_dir, "qemu-mps2-an500"))
    build = (os.path.join(output_dir, build_subdir) if build_subdir
             else os.path.join(output_dir, "tests", label))
    west = venv.bin_path(ove_dir, "west")

    logger.info(f"Building {label}")
    os.makedirs(build, exist_ok=True)

    hash_dir = _resolve_zephyr_test_workspace(ove_dir, west)

    env = _zephyr_sdk_build_env(ove_dir)
    env["ZEPHYR_BASE"] = os.path.join(hash_dir, "zephyr")
    if exit_status:
        env["CCACHE_DIR"] = os.path.join(build, "ccache")
    build_cmd = [
        west, "build", "-p", "auto",
        "-b", board,
        "-d", build,
        os.path.join(ove_dir, "tests", "sim", src_subdir),
    ]
    if extra_cmake:
        build_cmd.extend(["--", *extra_cmake])
    _prepare_zephyr_build_dir(build, env["ZEPHYR_BASE"])
    if exit_status:
        log = Path(build) / "build.log"
        with log.open("wb") as stream:
            rc = _run_owned_test_process(build_cmd, env=env, timeout=480, stdout=stream)
        if rc != 0:
            print(log.read_text(), end="")
            return TestResults(suite=label, passed=0, failed=1)
    else:
        run(build_cmd, env=env)

    logger.info(f"Running {label}")
    if exit_status:
        elf = os.path.join(build, "zephyr", "zephyr.elf")
        command = ["qemu-system-arm", "-M", "mps2-an500", "-cpu", "cortex-m7", "-m", "16",
                   "-nographic", "-monitor", "none", "-semihosting-config", "enable=on,target=native",
                   "-kernel", elf]
        log = Path(build) / "run.log"
        with log.open("wb") as stream:
            rc = _run_owned_test_process(command, env=env, timeout=30, stdout=stream)
        print(log.read_text(), end="")
        return TestResults(suite=label, passed=int(rc == 0), failed=int(rc != 0))
    if run_via_west:
        # mps2/an521 (Cortex-M33): the oveRTOS an500 qemu-run.sh can't host it,
        # and Zephyr's own `-t run` routes the UART to a host pty without
        # semihosting. Drive QEMU directly with -semihosting so the firmware's
        # semihosting I/O reaches stdout and SYS_EXIT shuts QEMU down for us.
        elf = os.path.join(build, "zephyr", "zephyr.elf")
        qemu_cmd = ["qemu-system-arm", "-cpu", "cortex-m33",
                    "-machine", "mps2-an521", "-m", "16", "-vga", "none",
                    "-nographic", "-semihosting", "-kernel", elf]
        return _run_test_binary(qemu_cmd, label, timeout=60)
    qemu_run = os.path.join(ove_dir, "boards", "qemu-mps2-an500",
                            "qemu-run.sh")
    return _run_test_binary(
        [qemu_run, os.path.join(build, "zephyr", "zephyr.elf"),
         "--headless", "--timeout", "120"], label)


def test_qemu_nuttx(ove_dir, output_dir):
    """Build and run NuttX QEMU ARM tests (uses NuttX build system)."""
    return _run_nuttx_qemu(ove_dir, output_dir, label="qemu-nuttx")


def test_qemu_nuttx_zeroheap(ove_dir, output_dir):
    """Build and run NuttX QEMU ARM tests (zero-heap mode)."""
    return _run_nuttx_qemu(ove_dir, output_dir,
                          label="qemu-nuttx-zeroheap", zero_heap=True)


def test_qemu_nuttx_cpuload(ove_dir, output_dir):
    """Build and run NuttX QEMU ARM tests with the cpuload accounting apps use."""
    return _run_nuttx_qemu(ove_dir, output_dir,
                          label="qemu-nuttx-cpuload",
                          overlay="nuttx_test_cpuload_defconfig")


def test_qemu_nuttx_kasan(ove_dir, output_dir):
    """Build and run NuttX QEMU heap tests with KASan and app UBSan."""
    return _run_nuttx_qemu(ove_dir, output_dir,
                          label="qemu-nuttx-kasan",
                          overlay="nuttx_test_kasan_defconfig",
                          fail_on=NUTTX_SANITIZER_REPORT)


def test_qemu_zephyr(ove_dir, output_dir):
    """Build and run Zephyr QEMU ARM tests."""
    return _run_zephyr_qemu(ove_dir, output_dir,
                           src_subdir="zephyr-qemu", label="qemu-zephyr",
                           extra_cmake=["-DOVE_ZERO_HEAP=OFF"])


def test_eventgroup_user(ove_dir, output_dir):
    """Preserve full-prior clear from a granted native user thread."""
    return _run_zephyr_qemu(
        ove_dir, output_dir, src_subdir=os.path.join(ove_dir, "tests", "eventgroup_user"),
        label="eventgroup-user", board="mps2/an500",
        build_subdir="qemu-mps2-an500/zephyr/eventgroup_user",
        exit_status=True)


def test_qemu_zephyr_zeroheap(ove_dir, output_dir):
    """Build and run Zephyr QEMU ARM tests (zero-heap mode)."""
    return _run_zephyr_qemu(ove_dir, output_dir,
                           src_subdir="zephyr-qemu", label="qemu-zephyr-zeroheap",
                           extra_cmake=["-DOVE_ZERO_HEAP=ON"])


def _check_nuttx_profiler(build):
    """Require the scheduler to protect task lookup through stack unwind."""
    from elftools.elf.elffile import ELFFile

    objects = list(build.rglob("nuttx_profiler.c.obj"))
    if len(objects) != 1:
        raise ValueError(f"expected one NuttX profiler object, found {len(objects)}")
    with objects[0].open("rb") as stream:
        symbols = ELFFile(stream).get_section_by_name(".symtab")
        if symbols is None:
            raise ValueError("missing NuttX profiler symbol table")
        refs = {s.name for s in symbols.iter_symbols() if s["st_shndx"] == "SHN_UNDEF"}
    refs &= {"sched_backtrace", "nxsched_get_tcb", "up_backtrace"}
    if refs != {"sched_backtrace"}:
        raise ValueError(f"expected scheduler-protected backtrace, found references {sorted(refs)}")


def _test_kconfig_matrix(ove_dir, output_dir, *, rtos):
    board, app = "qemu-mps2-an500", "example_c_heap"
    workspace = Path(output_dir) / board / rtos / f"{app}-matrix"
    config = workspace / ".config"
    ove = venv.bin_path(ove_dir, "ove")
    setconfig = venv.bin_path(ove_dir, "setconfig")
    env = dict(os.environ)
    env.pop("srctree", None)
    env.pop("KCONFIG_CONFIG", None)
    env[WORKSPACE_DIR_ENV] = str(workspace)
    result = TestResults(suite=f"kconfig-matrix-{rtos}")

    setup = ("defconfig-fragments", f"{board}.{rtos}.{app}", "--no-activate")
    for command in (setup, ("download",)):
        if run([ove, *command], cwd=ove_dir, env=env, check=False).returncode:
            result.failed = 1
            result.failed_names.append(command[0])
            return result

    base_config = config.read_bytes()
    symbols = ("OVE_THREAD_STATE_STATS", "OVE_TRACE_STREAM",
               "OVE_TRACE_MARKERS", "OVE_PROFILER")
    setconfig_env = dict(env, KCONFIG_CONFIG=str(config))
    for combination in ("0000", "1000", "1001", "1100", "1101", "1110"):
        print(f"=== {result.suite} {combination} (stats/trace/markers/profiler) ===",
              flush=True)
        start = time.monotonic()
        assignments = [f"{symbol}={'y' if bit == '1' else 'n'}"
                       for symbol, bit in zip(symbols, combination)]
        try:
            config.write_bytes(base_config)
            subprocess.run([setconfig, "--kconfig", "Config.in", *assignments],
                           cwd=ove_dir, env=setconfig_env, check=True)
            subprocess.run([ove, "configure"], cwd=ove_dir, env=env, check=True)
            shutil.rmtree(workspace / "build")
            subprocess.run([ove, "build"], cwd=ove_dir, env=env, check=True)
            if rtos == "nuttx" and combination[-1] == "1":
                _check_nuttx_profiler(workspace / "build" / "nuttx-cmake")
        except (OSError, ValueError, subprocess.CalledProcessError) as error:
            logger.error("%s %s failed: %s", result.suite, combination, error)
            result.failed += 1
            result.failed_names.append(combination)
            status = "FAILED"
        else:
            result.passed += 1
            status = "OK"
        print(f"{result.suite} {combination}: {status} ({time.monotonic() - start:.1f}s)",
              flush=True)
    return result


def _test_qemu_trace(ove_dir, output_dir, *, rtos):
    from ..allconfigs import _run_app

    board, app = "qemu-mps2-an500", "example_c_heap"
    suite = f"qemu-{rtos}-trace"
    built, _ = _run_app(ove_dir, board, rtos, app, venv.bin_path(ove_dir, "ove"))
    if not built:
        return TestResults(suite=suite, failed=1, failed_names=["firmware build"])

    elf = os.path.join(output_dir, board, rtos, app, "images", "firmware.elf")
    script = os.path.join(ove_dir, "config", "scripts", "ove-sim-invariants.py")
    command = [venv.python_path(ove_dir), script, "--elf", elf, "--rtos", rtos]
    rc = _run_owned_test_process(command, env=os.environ, timeout=20)
    return TestResults(suite=suite, passed=int(rc == 0), failed=int(rc != 0))
