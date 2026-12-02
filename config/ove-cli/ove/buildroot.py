# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Build the Linux personality rootfs from the pinned Buildroot fork."""

import collections
import fcntl
import logging
import os
import shutil
import subprocess
import sys

from .manifest import get_component, load_manifest
from .utils import hashed_dir
from .workspace import Workspace, get_bool

logger = logging.getLogger("ove")


def profile(ws):
    """The fork's base defconfig, which also names the shared output."""
    if get_bool(ws.config, "CONFIG_OVE_LINUX_GUEST_FLOAT_ABI_HARD"):
        return "overtos_fdpic_hardfloat"
    return "overtos_fdpic"


def rootfs_path(ws):
    return os.path.join(ws.output_dir, "buildroot", profile(ws), "images",
                        "rootfs.cpio")


def _read(path):
    try:
        with open(path) as f:
            return f.read().strip()
    except FileNotFoundError:
        return ""


def ensure_rootfs(ws, force=False):
    """Build the profile's rootfs unless it exists for the pinned revision.

    A different pin wipes the output first. The stamp is written before
    the long build, so a failed build of an old pin is wiped as well.
    """
    manifest = load_manifest(ws.ove_dir)
    sha = get_component(manifest, "tools", "buildroot", "version") or ""
    lvgl_tag = get_component(manifest, "libraries", "lvgl", "version") or ""
    src = hashed_dir(ws.dl_dir, "buildroot", sha)[0]
    lvgl = hashed_dir(ws.dl_dir, "lvgl", lvgl_tag)[0]
    uapi = os.path.join(ws.ove_dir, "modules", "lxp", "include", "uapi")
    for path, hint in ((src, "run 'ove download'"),
                       (lvgl, "run 'ove download'"),
                       (uapi, "run 'git submodule update --init modules/lxp'")):
        if not os.path.isdir(path):
            logger.error(f"{path} not found: {hint}")
            sys.exit(1)

    name = profile(ws)
    out = os.path.join(os.path.abspath(ws.output_dir), "buildroot", name)
    image = os.path.join(out, "images", "rootfs.cpio")
    stamp = os.path.join(out, ".ove-build")
    log = os.path.join(out, "br.log")
    args = ["-C", src, f"O={out}",
            f"BR2_DL_DIR={os.path.join(ws.dl_dir, 'br2-downloads')}",
            f"OVERTOS_LVBENCH_SITE={lvgl}", f"OVERTOS_LVBENCH_LXP_UAPI={uapi}"]
    # An outer make's jobserver flags would cap Buildroot's own parallelism.
    env = {k: v for k, v in os.environ.items()
           if k not in ("MAKEFLAGS", "MAKELEVEL", "MFLAGS")}

    os.makedirs(os.path.dirname(out), exist_ok=True)
    with open(out + ".lock", "w") as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            logger.info(f"Waiting for another build of {out}...")
            fcntl.flock(lock, fcntl.LOCK_EX)

        built = _read(stamp)
        if os.path.isdir(out) and built != sha:
            logger.info(f"Buildroot pin changed ({built[:8] or 'unknown'} -> "
                        f"{sha[:8]}): removing {out}")
            shutil.rmtree(out)
        elif built == sha and os.path.isfile(image) and not force:
            return image

        if subprocess.run(["make", *args, f"{name}_defconfig"],
                          env=env).returncode:
            logger.error(f"Buildroot {name}_defconfig failed")
            sys.exit(1)
        with open(stamp, "w") as f:
            f.write(sha)
        logger.info(f"Building Buildroot {name} at {sha[:8]}, this takes a "
                    f"while (log: {log})")
        # brmake writes br.log through a pipeline it does not wait for; the
        # pipe reaches EOF only once that pipeline has finished the log.
        with subprocess.Popen([os.path.join(src, "utils", "brmake"), *args],
                              cwd=out, env=env, stdout=subprocess.PIPE,
                              text=True) as brmake:
            for line in brmake.stdout:
                print(line, end="", flush=True)
        if brmake.returncode:
            tail = ""
            if os.path.isfile(log):
                with open(log, errors="replace") as f:
                    tail = "".join(collections.deque(f, 20))
            logger.error(f"Buildroot build failed, see {log}:\n{tail}")
            sys.exit(1)
    return image


def cmd_buildroot(args):
    """CLI entry point for 'ove buildroot'."""
    ws = Workspace()
    ws.require_config()
    if not get_bool(ws.config, "CONFIG_OVE_LINUX"):
        logger.error("ove buildroot needs a Linux personality workspace "
                     "(CONFIG_OVE_LINUX)")
        sys.exit(1)
    ensure_rootfs(ws, force=True)
