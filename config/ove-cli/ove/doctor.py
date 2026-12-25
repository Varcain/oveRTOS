# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""`ove doctor` — environment health check.

Verifies that everything an oveRTOS user needs is present and reachable
on the host — PATH binaries, downloaded toolchains under
`output/toolchains/` + `output/tools/`, and source tarballs under `dl/`
that the active workspace's .config points to.  Exit code: 0 on
green/yellow, 1 on red. JSON output via `--json` for CI consumption.
"""

import glob
import json
import logging
import os
import shutil
import subprocess
import sys

from . import buildroot, dev_tree, lxp, nuttx, venv, zephyr
from .download import qemu_dir
from .manifest import get_component, load_manifest
from .workspace import Workspace, find_ove_dir

logger = logging.getLogger("ove")

_OK = "OK"
_WARN = "WARN"
_FAIL = "FAIL"


def _run(cmd):
    """Return (rc, stdout) with no stderr noise; (1, '') on missing binary."""
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=8)
        return r.returncode, (r.stdout or "").strip()
    except (FileNotFoundError, subprocess.TimeoutExpired):
        return 1, ""


def _check_binary(name, version_cmd=None, required=True, hint=None):
    path = shutil.which(name)
    if not path:
        return {
            "name": name,
            "status": _FAIL if required else _WARN,
            "detail": hint or "not found in PATH",
        }
    version = ""
    if version_cmd:
        rc, out = _run(version_cmd)
        if rc == 0 and out:
            version = out.splitlines()[0]
    return {"name": name, "status": _OK, "path": path, "version": version}


def _check_venv_python(ove_dir):
    """The interpreter Zephyr's CMake build will pick up from the venv."""
    exe = venv.python_path(ove_dir)
    version = venv.python_version(exe)
    error = venv.zephyr_error(ove_dir, version=version)
    if error:
        return {"name": "venv python", "status": _FAIL, "detail": error}
    return {"name": "venv python", "status": _OK,
            "version": venv.format_version(version), "path": exe}


def _check_downloaded_binary(display_name, path, version_cmd=None,
                             hint=None, required=False):
    """Binary that lives at a fixed path (inside output/toolchains/ or
    output/tools/), not necessarily in PATH.  `path` may be a glob."""
    matches = sorted(glob.glob(path, recursive=True))
    real = next((p for p in matches if os.path.isfile(p)), None)
    if not real:
        return {
            "name": display_name,
            "status": _WARN if not required else _FAIL,
            "detail": hint or f"not found at {path}",
        }
    version = ""
    if version_cmd:
        cmd = [real] + list(version_cmd)
        rc, out = _run(cmd)
        if rc == 0 and out:
            version = out.splitlines()[0]
    return {"name": display_name, "status": _OK, "path": real, "version": version}


def _check_python_version():
    v = sys.version_info
    ok = v >= (3, 9)
    return {
        "name": "python",
        "status": _OK if ok else _FAIL,
        "version": f"{v.major}.{v.minor}.{v.micro}",
        "detail": "" if ok else "need >= 3.9",
    }


def _check_python_pkgs():
    results = []
    for mod, required in [("jinja2", True), ("yaml", True),
                          ("jsonschema", True),
                          # pyserial — only needed by the manual HW test
                          # runner.  Surface a warning so devs know it's
                          # missing without failing the doctor check on
                          # machines that don't intend to do HIL work.
                          ("serial", False)]:
        try:
            __import__(mod)
            results.append({"name": f"py:{mod}", "status": _OK})
        except ImportError:
            results.append({
                "name": f"py:{mod}",
                "status": _FAIL if required else _WARN,
                "detail": "missing — re-run 'make setup'",
            })
    return results


def _check_workspace():
    try:
        ws = Workspace()
    except SystemExit:
        return {"name": "workspace", "status": _WARN,
                "detail": "no .config — run 'ove defconfig <name>' first"}
    info = {"name": "workspace", "status": _OK,
            "ove_dir": ws.ove_dir,
            "venv": os.path.isdir(ws.venv_dir),
            "config": os.path.isfile(ws.config_path)}
    if not info["venv"]:
        info["status"] = _WARN
        info["detail"] = "no .venv — run 'make setup'"
    return info


def _check_manifest_component(ove_dir, display, path_glob, required=False):
    """Check that a manifest-sourced source tree is present under dl/.
    `path_glob` is evaluated relative to `ove_dir/dl`. """
    dl_dir = os.path.join(ove_dir, "dl")
    full = os.path.join(dl_dir, path_glob)
    matches = glob.glob(full)
    if matches:
        return {"name": f"dl:{display}", "status": _OK,
                "path": matches[0]}
    return {"name": f"dl:{display}",
            "status": _FAIL if required else _WARN,
            "detail": "not found under dl/ — run 'ove download'"}


def _checks():
    """Run all checks. Returns a list of result dicts."""
    ove_dir = find_ove_dir()
    out = [_check_python_version()]
    out += _check_python_pkgs()
    out.append(_check_venv_python(ove_dir))

    # ── Core build tools (required) ──────────────────────────────────
    out.append(_check_binary("cmake", ["cmake", "--version"]))
    out.append(_check_binary("ninja", ["ninja", "--version"], required=False))
    out.append(_check_binary("wget", ["wget", "--version"], required=False,
                             hint="not found; needed by the Zephyr SDK "
                                  "setup script"))
    out.append(_check_binary("make", ["make", "--version"]))
    out.append(_check_binary("git", ["git", "--version"]))
    out.append(_check_binary("ccache", ["ccache", "--version"],
                             required=False))

    # ── Cross / native compilers ─────────────────────────────────────
    out.append(_check_binary("gcc", ["gcc", "--version"], required=False))
    out.append(_check_binary("clang", ["clang", "--version"], required=False))
    out.append(_check_binary("arm-none-eabi-gcc",
                             ["arm-none-eabi-gcc", "--version"],
                             required=False))

    # ── Bindings toolchains ──────────────────────────────────────────
    out.append(_check_binary("cargo", ["cargo", "--version"], required=False))
    out.append(_check_binary("rustc", ["rustc", "--version"], required=False))
    out.append(_check_binary("zig", ["zig", "version"], required=False))

    # ── RTOS / emulation (PATH binaries) ─────────────────────────────
    out.append(_check_binary("west", ["west", "--version"], required=False))
    out.append(_check_binary("kconfig-mconf",
                             ["kconfig-mconf", "--version"], required=False))
    out.append(_check_binary("qemu-system-arm",
                             ["qemu-system-arm", "--version"],
                             required=False))
    out.append(_check_binary("qemu-system-xtensa",
                             ["qemu-system-xtensa", "--version"],
                             required=False))
    # OpenOCD — only the manual HW test runner needs it (and the
    # `make flash` board script).  Optional on machines that don't
    # touch hardware.
    out.append(_check_binary("openocd", ["openocd", "--version"],
                             required=False))

    # ── Lint + format tools (optional; see `make lint`) ──────────────
    out.append(_check_binary("clang-format",
                             ["clang-format", "--version"], required=False))
    out.append(_check_binary("clang-tidy",
                             ["clang-tidy", "--version"], required=False))
    out.append(_check_binary("ruff",
                             ["ruff", "--version"], required=False))
    out.append(_check_binary("lcov",
                             ["lcov", "--version"], required=False))

    # ── Downloaded tools (output/toolchains, output/tools) ───────────
    out.append(_check_downloaded_binary(
        "arm-gnu (downloaded)",
        os.path.join(ove_dir, "output", "toolchains",
                     "arm-gnu-toolchain-*", "bin", "arm-none-eabi-gcc"),
        version_cmd=["--version"],
        hint="run 'ove download' to fetch the pinned toolchain"))
    out.append(_check_downloaded_binary(
        "zig (downloaded)",
        os.path.join(ove_dir, "output", "toolchains", "zig-*", "zig"),
        version_cmd=["version"],
        hint="run 'ove ensure-toolchain zig' to fetch"))
    out.append(_check_downloaded_binary(
        "zephyr-sdk (downloaded)",
        os.path.join(ove_dir, "output", "toolchains", "zephyr-sdk-*",
                     "**", "bin", "arm-zephyr-eabi-gcc"),
        version_cmd=["--version"],
        hint="run 'ove ensure-toolchain zephyr-sdk' to fetch"))
    out.append(_check_downloaded_binary(
        "renode (downloaded)",
        os.path.join(ove_dir, "output", "tools", "renode",
                     "renode_*_portable", "renode"),
        version_cmd=["--version"],
        hint="run 'ove ensure-toolchain renode' to fetch"))
    out.append(_check_downloaded_binary(
        "qemu-wasm (built)",
        os.path.join(ove_dir, "output", "tools", "qemu-wasm", "qemu-*",
                     "qemu-system-arm.wasm"),
        hint="run 'ove ensure-toolchain qemu-wasm' to build "
             "(browser demos; needs docker or podman)"))
    native = qemu_dir(ove_dir, os.path.join(ove_dir, "output", "tools"),
                      "native", load_manifest(ove_dir))
    out.append(_check_downloaded_binary(
        "qemu-native (built)",
        os.path.join(native or ove_dir, "qemu-system-arm"),
        version_cmd=["--version"],
        hint="run 'ove ensure-toolchain qemu-native' to build "
             "(AN500 and AN521 with more than 16 MiB of PSRAM)"))

    # ── Manifest components (source tarballs / clones under dl/) ─────
    manifest = load_manifest(ove_dir)
    if manifest:
        if get_component(manifest, "rtos", "freertos", "kernel"):
            out.append(_check_manifest_component(
                ove_dir, "FreeRTOS-Kernel", "FreeRTOS-Kernel-*"))
        if get_component(manifest, "rtos", "freertos", "stm32cubef7"):
            out.append(_check_manifest_component(
                ove_dir, "STM32CubeF7", "STM32CubeF7-*"))
        if get_component(manifest, "libraries", "lvgl"):
            out.append(_check_manifest_component(
                ove_dir, "lvgl", "lvgl-*"))
        if get_component(manifest, "libraries", "cmsis-dsp"):
            out.append(_check_manifest_component(
                ove_dir, "CMSIS-DSP", "CMSIS-DSP-*"))
        if get_component(manifest, "libraries", "mbedtls"):
            out.append(_check_manifest_component(
                ove_dir, "mbedtls", "mbedtls-*"))
        if get_component(manifest, "libraries", "lwip"):
            out.append(_check_manifest_component(
                ove_dir, "lwip", "lwip-*"))
        for spec in (zephyr.SPEC, nuttx.KERNEL_SPEC, nuttx.APPS_SPEC,
                     lxp.SPEC, buildroot.SPEC):
            if dev_tree.is_dev_mode(ove_dir, spec):
                copy = dev_tree.dev_repo(ove_dir, spec)
                if os.path.isdir(copy):
                    out.append({"name": f"dl:{spec.name}", "status": _OK,
                                "path": copy, "version": "dev mode"})
                else:
                    rel = os.path.relpath(copy, ove_dir) + "/"
                    out.append({
                        "name": f"dl:{spec.name}",
                        "status": _WARN,
                        "detail": (f"dev mode enabled but {rel} missing — "
                                   f"run '{dev_tree.cli_cmd(spec)} --modify' "
                                   "(or --reset)"),
                    })
            elif get_component(manifest, *spec.manifest_path):
                src = dev_tree.active_repo(ove_dir, spec, manifest=manifest)
                if os.path.isdir(src):
                    out.append({"name": f"dl:{spec.name}", "status": _OK,
                                "path": src})
                else:
                    out.append({
                        "name": f"dl:{spec.name}",
                        "status": _WARN,
                        "detail": "not found under dl/ — run 'ove download'",
                    })

    # ── Workspace state ──────────────────────────────────────────────
    out.append(_check_workspace())
    return out


def _format_text(results):
    lines = []
    name_w = max(len(r["name"]) for r in results)
    for r in results:
        marker = {"OK": "\u2713", "WARN": "!", "FAIL": "\u2717"}[r["status"]]
        ver = r.get("version", "") or r.get("detail", "")
        lines.append(f"  [{marker}] {r['name']:<{name_w}}  {ver}")
    return "\n".join(lines)


def cmd_doctor(args):
    """CLI entry point for 'ove doctor'."""
    results = _checks()
    failed = [r for r in results if r["status"] == _FAIL]
    warned = [r for r in results if r["status"] == _WARN]

    if getattr(args, "json", False):
        json.dump({"results": results,
                   "failed": [r["name"] for r in failed],
                   "warned": [r["name"] for r in warned]},
                  sys.stdout, indent=2)
        print()
    else:
        print("oveRTOS environment check")
        print("=" * 40)
        print(_format_text(results))
        print("=" * 40)
        if failed:
            print(f"FAIL: {len(failed)} required tool(s) missing — install "
                  "them before building.")
        elif warned:
            print(f"OK with {len(warned)} optional tool(s) missing — some "
                  "RTOS / language paths will be unavailable.")
        else:
            print("All checks passed.")

    sys.exit(1 if failed else 0)
