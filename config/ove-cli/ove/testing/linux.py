# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Opt-in QEMU Linux personality drives."""

import os
import sys
from functools import partial
from pathlib import Path

from .. import allconfigs, download, venv
from ..workspace import WORKSPACE_DIR_ENV
from .common import TestResults, _run_test_binary

FREERTOS = "qemu.freertos.linux_interop"
NUTTX = "qemu-mps2-an500.nuttx.linux_interop"
ZEPHYR = "qemu-mps2-an500.zephyr.linux_interop"
# Isolation drives need no peripherals. On AN521, SLIP consumes console input.
NUTTX_MIN = "qemu.nuttx.linux_interop_minimal"
ZEPHYR_MIN = "qemu-mps2-an521.zephyr.linux_interop_minimal"

# Target -> (fragment, drive script stem). Dashboard and slots share drivers.
_DRIVES = {
    "qemu-freertos-linux-segv": (FREERTOS, "segv"),
    "qemu-freertos-linux-hardfloat": (FREERTOS, "fpcheck"),
    "qemu-freertos-linux-faultmatrix": (FREERTOS, "faultmatrix"),
    "qemu-freertos-linux-slots": ("qemu-mps2-an500.freertos.linux_interop", "slots"),
    "qemu-nuttx-linux-slots": (NUTTX, "slots"),
    "qemu-zephyr-an500-linux-slots": (ZEPHYR, "slots"),
    "linux-abi-switch": (FREERTOS, "abi_switch"),
    "qemu-freertos-linux-fbtest": (FREERTOS, "fbtest"),
    "qemu-freertos-linux-dashboard": (FREERTOS, "dashboard"),
    "qemu-freertos-linux-lvbench": (FREERTOS, "lvbench"),
    "qemu-freertos-linux-evread": (FREERTOS, "evread"),
    "qemu-nuttx-linux-segv": (NUTTX_MIN, "segv"),
    "qemu-nuttx-linux-xregion": (NUTTX_MIN, "xregion"),
    "qemu-nuttx-linux-fbmap": (NUTTX, "fbmap"),
    "qemu-nuttx-linux-dashboard": (NUTTX, "dashboard"),
    "qemu-zephyr-linux-segv": (ZEPHYR_MIN, "segv"),
    "qemu-nuttx-linux-kstress": (NUTTX_MIN, "kstress"),
    "qemu-zephyr-linux-kstress": (ZEPHYR_MIN, "kstress"),
    "qemu-zephyr-an500-linux-segv": (ZEPHYR, "segv"),
    "qemu-zephyr-an500-linux-kstress": (ZEPHYR, "kstress"),
    "qemu-zephyr-an500-linux-dashboard": (ZEPHYR, "dashboard"),
    "qemu-freertos-linux-kstress": (FREERTOS, "kstress"),
}


def _run_linux_drive(ove_dir, output_dir, *, label):
    fragment, name = _DRIVES[label]
    board, rtos, app = fragment.split(".")
    if board == "qemu":
        board = "qemu-mps2-an500"
    # Keep even a selected linux_interop workspace's .config intact.
    suffix = {"slots": "slots", "abi_switch": "abi-switch"}.get(name, "test")
    workspace = Path(output_dir) / board / rtos / f"{app}-{suffix}"
    if (workspace.resolve() == (Path(output_dir) / "current").resolve() or
            (workspace / ".config").resolve() == (Path(ove_dir) / ".config").resolve()):
        return TestResults(label, failed=1, failed_names=["test workspace is active"])
    overrides = {WORKSPACE_DIR_ENV: str(workspace)}
    env = dict(os.environ, **overrides)

    # The ABI drive configures once and checks soft -> hard -> soft without cleaning.
    if name != "abi_switch":
        assignments = ()
        if name == "fpcheck":
            assignments = ("OVE_LINUX_GUEST_FLOAT_ABI_HARD=y", "OVE_LINUX_GUEST_FP_SELFTEST=y")
        elif name == "slots":
            assignments = ("OVE_LINUX_GUEST_SLOTS=1x2M 7x512K",)
        ove = venv.bin_path(ove_dir, "ove")
        setup = [ove, "defconfig-fragments", fragment, "--no-activate"]
        built, _ = allconfigs._run_pipeline(
            ove_dir, ove, setup, str(workspace), overrides, assignments=assignments)
        if not built:
            return TestResults(suite=label, failed=1, failed_names=["firmware build"])

    engine = "freertos" if name in ("slots", "dashboard") else rtos
    drive = Path(ove_dir) / "tests" / "sim" / f"{engine}-linux" / f"{name}_drive.py"
    logdir = Path(output_dir) / "tests" / label
    logdir.mkdir(parents=True, exist_ok=True)
    args = [str(logdir / f"{name}.log")]
    if name == "slots":
        images = workspace / "images"
        if rtos == "freertos":
            images /= "hard-guest-soft"
        args = [str(images / "firmware.elf"), str(logdir)]
    elif name == "fbmap":
        env["OVE_QEMU_SYSTEM_ARM"] = download.native_qemu(ove_dir)
        args.insert(0, str(workspace))
    return _run_test_binary([sys.executable, str(drive), *args], label, cwd=ove_dir, env=env)


LINUX_TARGETS = {label: partial(_run_linux_drive, label=label) for label in _DRIVES}
