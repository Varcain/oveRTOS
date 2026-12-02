# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Build the Linux personality rootfs from the pinned Buildroot fork."""

import collections
import fcntl
import fnmatch
import hashlib
import logging
import os
import re
import shutil
import subprocess
import sys

import yaml

from .manifest import get_component, load_manifest
from .utils import apply_defconfig_overlay, hashed_dir
from .workspace import Workspace, get_bool, get_str

logger = logging.getLogger("ove")


def base(ws):
    """The fork's base defconfig, chosen by the guest float ABI."""
    if get_bool(ws.config, "CONFIG_OVE_LINUX_GUEST_FLOAT_ABI_HARD"):
        return "overtos_fdpic_hardfloat"
    return "overtos_fdpic"


def _lines(yaml_dir, name):
    """The buildroot_defconfig lines of <yaml_dir>/<name>; exits if malformed."""
    if not yaml_dir:
        return []
    path = os.path.join(yaml_dir, name)
    try:
        with open(path) as f:
            lines = (yaml.safe_load(f) or {}).get("buildroot_defconfig", [])
    except FileNotFoundError:
        return []
    if not isinstance(lines, list) or not all(isinstance(x, str) for x in lines):
        logger.error(f"{path}: buildroot_defconfig must be a list of strings "
                     "(quote the '# ...' items)")
        sys.exit(1)
    return lines


def _workspace_config(ws):
    return os.path.join(ws.workspace_dir, "buildroot.config")


# A buildroot.config line, as the buildroot_defconfig schema allows.
_LINE = re.compile(r"BR2_\w+=.*|# BR2_\w+ is not set|# ove:optional")


def _workspace_lines(ws):
    """The lines of buildroot.config; exits on one that is not a BR2_ line."""
    path, lines = _workspace_config(ws), []
    try:
        with open(path) as f:
            text = f.read().splitlines()
    except FileNotFoundError:
        return []
    for number, line in enumerate(map(str.strip, text), 1):
        if _LINE.fullmatch(line):
            lines.append(line)
        elif line and not line.startswith("#"):
            logger.error(f"{path}:{number}: not a BR2_ line: {line}")
            sys.exit(1)
    return lines


def _layers(ws):
    """The board, app and workspace (buildroot.config) lines, in that order."""
    return {"board": _lines(ws.board_dir, "board.yaml"),
            "app": _lines(ws.app_dir, "app.yaml"),
            "workspace": _workspace_lines(ws)}


def profile(ws):
    """The shared output's name: the base, then a contributing board and app."""
    layers, name = _layers(ws), base(ws)
    if layers["board"]:
        name += f"-{ws.board_name}"
    if layers["app"]:
        name += f"-{ws.app_name}"
    return name


def _output(ws):
    """A workspace with buildroot.config builds in its own output, per ABI."""
    if os.path.isfile(_workspace_config(ws)):
        return os.path.abspath(os.path.join(ws.build_dir, "buildroot", base(ws)))
    return os.path.abspath(os.path.join(ws.output_dir, "buildroot", profile(ws)))


def rootfs_path(ws):
    return os.path.join(_output(ws), "images", "rootfs.cpio")


def _read(path):
    try:
        with open(path) as f:
            return f.read().strip()
    except FileNotFoundError:
        return ""


def _inputs_digest(ws, src, lvgl_tag, uapi):
    """A sha256 over the base defconfig, the layers, LVGL pin and uapi files."""
    digest = hashlib.sha256()
    with open(os.path.join(src, "configs", f"{base(ws)}_defconfig"), "rb") as f:
        digest.update(f.read())
    # An empty workspace layer is left out: uncustomised digests stay as
    # they were before the layer existed.
    layers = {k: v for k, v in _layers(ws).items() if v or k != "workspace"}
    digest.update(repr((layers, lvgl_tag)).encode())
    for root, dirs, files in os.walk(uapi):
        dirs.sort()
        for name in sorted(files):
            path = os.path.join(root, name)
            with open(path, "rb") as f:
                data = f.read()
            digest.update(f"{os.path.relpath(path, uapi)}\0{len(data)}\0".encode())
            digest.update(data)
    return digest.hexdigest()


# Targets 'ove buildroot' refuses, and why; buildroot_defconfig replaces them.
_REFUSED = (
    (("savedefconfig", "update-defconfig"),
     "ove regenerates the defconfig from the buildroot_defconfig layers"),
    (("*-update-config", "*-update-defconfig", "release", ".checkpackageignore"),
     "it would write into the shared pinned Buildroot tree"),
    (("menuconfig", "nconfig", "xconfig", "gconfig", "config", "oldconfig",
      "defconfig", "*_defconfig", "randconfig", "allyesconfig", "allnoconfig",
      "alldefconfig", "randpackageconfig", "allyespackageconfig",
      "allnopackageconfig"),
     "its changes would be lost at the next configure"),
)


def ensure_rootfs(ws, force=False, words=()):
    """Build the workspace's rootfs unless it exists for the pinned revision.

    A different pin wipes the output first. The board, app and workspace
    layers are applied over a copy of the base defconfig and must land in
    .config. The stamp is written before the long build, so a failed build
    of an old pin is wiped as well. .ove-inputs records the other inputs
    after a successful build; when they change later, only a warning is
    given.

    words are the user's make goals and VAR=value words. With a goal, the
    output is configured and then make runs the words in it and exits with
    make's status; with variables only, they are passed to the build.
    """
    goals = [w for w in words if "=" not in w]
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

    out = _output(ws)
    image = os.path.join(out, "images", "rootfs.cpio")
    stamp, inputs = os.path.join(out, ".ove-build"), os.path.join(out, ".ove-inputs")
    digest = _inputs_digest(ws, src, lvgl_tag, uapi)
    log = os.path.join(out, "br.log")
    args = [f"O={out}",
            f"BR2_DL_DIR={os.path.join(ws.dl_dir, 'br2-downloads')}",
            f"OVERTOS_LVBENCH_SITE={lvgl}", f"OVERTOS_LVBENCH_LXP_UAPI={uapi}"]
    # An outer make's jobserver flags would cap Buildroot's own parallelism.
    env = {k: v for k, v in os.environ.items()
           if k not in ("MAKEFLAGS", "MAKELEVEL", "MFLAGS")}
    # Python helpers such as graph-depends must not write into the source.
    env["PYTHONDONTWRITEBYTECODE"] = "1"

    os.makedirs(os.path.dirname(out), exist_ok=True)
    with open(out + ".lock", "w") as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            logger.info(f"Waiting for another build of {out}...")
            fcntl.flock(lock, fcntl.LOCK_EX)

        built = _read(stamp)
        if os.path.isdir(out) and built != sha:
            why = (f"Buildroot pin changed ({built[:8]} -> {sha[:8]})" if built
                   else "no finished configuration")
            logger.info(f"{why}: removing {out}")
            shutil.rmtree(out)
        elif built == sha and os.path.isfile(image) and not (force or goals):
            if _read(inputs) != digest:
                logger.warning(
                    f"{image} may be out of date: its buildroot_defconfig "
                    "lines, buildroot.config, LVGL or LXP uapi headers "
                    "changed or were never recorded.\nove build does not "
                    "rebuild it; run 'ove buildroot'. If the change affects "
                    "packages already built (their options, or a library "
                    f"they can use) or removes packages, delete {out} first.")
            return image

        os.makedirs(out, exist_ok=True)
        merged = os.path.join(out, "ove_defconfig")
        shutil.copyfile(os.path.join(src, "configs", f"{base(ws)}_defconfig"),
                        merged)
        layers = []
        for layer, lines in _layers(ws).items():
            layers.append(os.path.join(out, f"ove_{layer}_defconfig"))
            with open(layers[-1], "w") as f:
                f.writelines(f"{line}\n" for line in lines)
            apply_defconfig_overlay(merged, layers[-1], prefix="BR2_")
        if subprocess.run(["make", "-C", src, *args, f"BR2_DEFCONFIG={merged}",
                           "defconfig"], env=env).returncode:
            logger.error(f"Buildroot defconfig failed for {out}")
            sys.exit(1)
        from .build import _check_config_landed
        _check_config_landed("Buildroot", layers,
                             os.path.join(out, ".config"), prefix="BR2_")
        with open(stamp, "w") as f:
            f.write(sha)
        if goals:
            # ove's variables come last, so they win over the user's.
            sys.exit(subprocess.run(["make", "-C", src, *words, *args],
                                    env=env).returncode)
        logger.info(f"Building Buildroot {out} at {sha[:8]}, this takes a "
                    f"while (log: {log})")
        # The local lvbench package is re-synced only from a clean state.
        # Explicit goals turn off Buildroot's package dependency check.
        # brmake writes br.log through a pipeline it does not wait for; the
        # pipe reaches EOF only once that pipeline has finished the log.
        with subprocess.Popen([os.path.join(src, "utils", "brmake"), "-C",
                               src, *words, *args,
                               "BR_FORCE_CHECK_DEPENDENCIES=YES",
                               "overtos-lvbench-dirclean", "all"],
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
        with open(inputs, "w") as f:
            f.write(digest)
    return image


def cmd_buildroot(args):
    """CLI entry point for 'ove buildroot'."""
    ws = Workspace()
    ws.require_config()
    if not get_bool(ws.config, "CONFIG_OVE_LINUX"):
        logger.error("ove buildroot needs a Linux personality workspace "
                     "(CONFIG_OVE_LINUX)")
        sys.exit(1)
    tree = get_str(ws.config, "CONFIG_OVE_BUILDROOT")
    if tree:
        logger.error(f"This workspace uses {tree}'s rootfs; set "
                     "CONFIG_OVE_BUILDROOT to empty to build and use the "
                     "pinned fork")
        sys.exit(1)
    staged = os.environ.get("OVE_LINUX_ROOTFS")
    if staged:
        logger.warning(f"OVE_LINUX_ROOTFS is set: this workspace stages "
                       f"{staged} instead")
    goals = [t for t in args.targets if "=" not in t]
    for word in goals:
        for patterns, why in _REFUSED:
            if any(fnmatch.fnmatchcase(word, p) for p in patterns):
                logger.error(f"ove buildroot refuses '{word}': {why}; set "
                             "buildroot_defconfig in board.yaml or app.yaml "
                             "instead")
                sys.exit(1)
    ensure_rootfs(ws, force=not goals, words=args.targets)
