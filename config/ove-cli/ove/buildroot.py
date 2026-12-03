# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Build the Linux personality rootfs from the pinned Buildroot fork."""

import collections
import contextlib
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
from .utils import (apply_defconfig_overlay, config_assignments, diff_configs,
                    hashed_dir)
from .workspace import Workspace, get_bool, get_str

logger = logging.getLogger("ove")


def base(ws):
    """The fork's base defconfig, chosen by the guest float ABI."""
    if get_bool(ws.config, "CONFIG_OVE_LINUX_GUEST_FLOAT_ABI_HARD"):
        return "overtos_fdpic_hardfloat"
    return "overtos_fdpic"


def _load(yaml_dir, name):
    """<yaml_dir>/<name> and its data; empty when there is none."""
    if not yaml_dir:
        return None, {}
    path = os.path.join(yaml_dir, name)
    try:
        with open(path) as f:
            return path, yaml.safe_load(f) or {}
    except FileNotFoundError:
        return path, {}


def _checked(path, key, lines, pattern):
    """lines, after checking they are strings that fullmatch pattern."""
    if not isinstance(lines, list) or not all(isinstance(x, str) for x in lines):
        logger.error(f"{path}: {key} must be a list of strings "
                     "(quote the '# ...' items)")
        sys.exit(1)
    for item in lines:
        if not pattern.fullmatch(item):
            logger.error(f"{path}: {key}: not a valid line: {item}")
            sys.exit(1)
    return lines


# A buildroot.config line, as the buildroot_defconfig schema allows.
_LINE = re.compile(r"BR2_\w+=.*|# BR2_\w+ is not set|# ove:optional")

# The kconfig packages a layer can configure: the BR2_ symbol listing their
# fragment files, their line pattern, name, symbol prefix and editors.
_Package = collections.namedtuple("_Package", "fragments line name prefix editors")
_PACKAGES = {
    "busybox": _Package("BR2_PACKAGE_BUSYBOX_CONFIG_FRAGMENT_FILES", re.compile(
        r"CONFIG_\w+=.*|# CONFIG_\w+ is not set|# ove:optional"), "BusyBox",
        "CONFIG_", ("menuconfig", "xconfig", "gconfig")),
    "uclibc": _Package("BR2_UCLIBC_CONFIG_FRAGMENT_FILES", re.compile(
        r"\w+=.*|# \w+ is not set|# ove:optional"), "uClibc", "",
        ("menuconfig", "nconfig")),
}


def _lines(yaml_dir, name):
    """The buildroot_defconfig lines of <yaml_dir>/<name>; exits if malformed."""
    path, data = _load(yaml_dir, name)
    return _checked(path, "buildroot_defconfig",
                    data.get("buildroot_defconfig", []), _LINE)


def _kconfig_lines(yaml_dir, name):
    """Per package, the buildroot_kconfig lines of <yaml_dir>/<name>."""
    path, data = _load(yaml_dir, name)
    packages = data.get("buildroot_kconfig", {})
    if not isinstance(packages, dict):
        logger.error(f"{path}: buildroot_kconfig must map packages to lines")
        sys.exit(1)
    for key in packages.keys() - _PACKAGES.keys():
        logger.error(f"{path}: buildroot_kconfig: unknown package {key} "
                     f"(known: {', '.join(_PACKAGES)})")
        sys.exit(1)
    return {pkg: _checked(path, f"buildroot_kconfig.{pkg}",
                          packages.get(pkg, []), p.line)
            for pkg, p in _PACKAGES.items()}


def _workspace_config(ws, name="buildroot.config"):
    return os.path.join(ws.workspace_dir, name)


def _workspace_lines(path, pattern=_LINE, what="BR2_"):
    """The lines of a workspace config file; exits on a non-matching one."""
    lines = []
    try:
        with open(path) as f:
            text = f.read().splitlines()
    except FileNotFoundError:
        return []
    for number, line in enumerate(map(str.strip, text), 1):
        if pattern.fullmatch(line):
            lines.append(line)
        elif line and not line.startswith("#"):
            logger.error(f"{path}:{number}: not a {what} line: {line}")
            sys.exit(1)
    return lines


def _layers(ws):
    """The board, app and workspace (buildroot.config) lines, in that order."""
    return {"board": _lines(ws.board_dir, "board.yaml"),
            "app": _lines(ws.app_dir, "app.yaml"),
            "workspace": _workspace_lines(_workspace_config(ws))}


def _kconfig_layers(ws):
    """Per package, its board, app and workspace (<pkg>.config) lines."""
    board = _kconfig_lines(ws.board_dir, "board.yaml")
    app = _kconfig_lines(ws.app_dir, "app.yaml")
    return {pkg: {"board": board[pkg], "app": app[pkg],
                  "workspace": _workspace_lines(_workspace_config(ws, f"{pkg}.config"),
                                                p.line, p.name)}
            for pkg, p in _PACKAGES.items()}


def profile(ws):
    """The shared output's name: the base, then a contributing board and app."""
    layers, kconfig, name = _layers(ws), _kconfig_layers(ws), base(ws)
    if layers["board"] or any(k["board"] for k in kconfig.values()):
        name += f"-{ws.board_name}"
    if layers["app"] or any(k["app"] for k in kconfig.values()):
        name += f"-{ws.app_name}"
    return name


def _customised(ws):
    """Whether the workspace has a config file of its own (even an empty one)."""
    return any(os.path.isfile(_workspace_config(ws, name))
               for name in ("buildroot.config", *(f"{p}.config" for p in _PACKAGES)))


def _private(ws):
    return os.path.abspath(os.path.join(ws.build_dir, "buildroot", base(ws)))


def _output(ws):
    """A customised workspace builds in its own output, per ABI."""
    if _customised(ws):
        return _private(ws)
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
    # Package layers likewise count only once some package has lines.
    kconfig = _kconfig_layers(ws)
    if any(any(k.values()) for k in kconfig.values()):
        layers["kconfig"] = kconfig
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


_EDIT_HINT = ("; use 'make buildroot-menuconfig' (it saves buildroot.config) "
              "or buildroot_defconfig in board.yaml or app.yaml")
# Targets 'ove buildroot' refuses, and why.
_REFUSED = (
    (("savedefconfig", "update-defconfig"),
     "ove regenerates the defconfig from the layers" + _EDIT_HINT),
    (("*-update-config", "*-update-defconfig"),
     "it would write into the shared pinned Buildroot tree; set BusyBox and "
     "uClibc options in buildroot_kconfig (board.yaml or app.yaml) or in the "
     "workspace's busybox.config or uclibc.config, which 'make "
     "buildroot-busybox-menuconfig' and 'make buildroot-uclibc-menuconfig' "
     "save"),
    (("release", ".checkpackageignore"),
     "it would write into the shared pinned Buildroot tree"),
    (("config", "oldconfig", "defconfig", "*_defconfig", "randconfig",
      "allyesconfig", "allnoconfig", "alldefconfig", "randpackageconfig",
      "allyespackageconfig", "allnopackageconfig"),
     "its changes would be lost at the next configure" + _EDIT_HINT),
)
# Editors whose saved changes become the workspace's buildroot.config, and
# package editors (busybox-menuconfig, ...) whose changes become <pkg>.config.
_EDITORS = ("menuconfig", "nconfig", "xconfig", "gconfig")
_PACKAGE_EDITORS = tuple(f"{pkg}-{editor}" for pkg, p in _PACKAGES.items()
                         for editor in p.editors)


def _setup(ws, out):
    """The pin, source tree, inputs digest, make variables and env for out."""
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
    args = [f"O={out}",
            f"BR2_DL_DIR={os.path.join(ws.dl_dir, 'br2-downloads')}",
            f"OVERTOS_LVBENCH_SITE={lvgl}", f"OVERTOS_LVBENCH_LXP_UAPI={uapi}"]
    # An outer make's jobserver flags would cap Buildroot's own parallelism.
    env = {k: v for k, v in os.environ.items()
           if k not in ("MAKEFLAGS", "MAKELEVEL", "MFLAGS")}
    # Python helpers such as graph-depends must not write into the source.
    env["PYTHONDONTWRITEBYTECODE"] = "1"
    return sha, src, _inputs_digest(ws, src, lvgl_tag, uapi), args, env


@contextlib.contextmanager
def _locked(out, sha):
    """Hold out's lock; an output of another pin or unfinished is wiped."""
    os.makedirs(os.path.dirname(out), exist_ok=True)
    with open(out + ".lock", "w") as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            logger.info(f"Waiting for another build of {out}...")
            fcntl.flock(lock, fcntl.LOCK_EX)
        built = _read(os.path.join(out, ".ove-build"))
        if os.path.isdir(out) and built != sha:
            why = (f"Buildroot pin changed ({built[:8]} -> {sha[:8]})" if built
                   else "no finished configuration")
            logger.info(f"{why}: removing {out}")
            shutil.rmtree(out)
        os.makedirs(out, exist_ok=True)
        yield


def _write_changed(path, text):
    """Write text to path unless it holds it already; whether it wrote."""
    with contextlib.suppress(FileNotFoundError), open(path) as f:
        if f.read() == text:
            return False
    with open(path, "w") as f:
        f.write(text)
    return True


def _fragments(ws, out):
    """Write each package's layers to fragment files; the BR2_ lines listing them.

    Buildroot reconfigures and rebuilds a package whose fragment changed, so
    a file is written only when its content does. Removing a fragment would
    not revert the package's .config, so once an output has had a package's
    lines, its files stay listed, empty when the lines are gone.
    """
    lines = []
    for pkg, layers in _kconfig_layers(ws).items():
        paths = [os.path.join(out, f"ove_{pkg}_{layer}.config") for layer in layers]
        if not (any(layers.values()) or os.path.isfile(paths[0])):
            continue
        wrote = [_write_changed(path, "".join(f"{x}\n" for x in layer))
                 for path, layer in zip(paths, layers.values())]
        if (pkg == "uclibc" and any(wrote)
                and os.path.isfile(os.path.join(out, "images", "rootfs.cpio"))):
            logger.warning("The uClibc configuration changed; packages already "
                           f"built keep the old C library. Delete {out} for a "
                           "clean rebuild (about 15-20 minutes).")
        lines.append(f'{_PACKAGES[pkg].fragments}="{" ".join(paths)}"\n')
    return lines


def _configure(ws, src, out, args, env, layers):
    """Merge layers over a copy of the base defconfig and run defconfig.

    The package fragments are listed last, by ove, and not returned among
    the layer files whose lines must land.
    """
    merged = os.path.join(out, "ove_defconfig")
    shutil.copyfile(os.path.join(src, "configs", f"{base(ws)}_defconfig"), merged)
    files = []
    for layer, lines in layers.items():
        files.append(os.path.join(out, f"ove_{layer}_defconfig"))
        with open(files[-1], "w") as f:
            f.writelines(f"{line}\n" for line in lines)
        apply_defconfig_overlay(merged, files[-1], prefix="BR2_")
    fragments = _fragments(ws, out)
    if fragments:
        overlay = os.path.join(out, "ove_fragments_defconfig")
        with open(overlay, "w") as f:
            f.writelines(fragments)
        apply_defconfig_overlay(merged, overlay, prefix="BR2_")
    if subprocess.run(["make", "-C", src, *args, f"BR2_DEFCONFIG={merged}",
                       "defconfig"], env=env).returncode:
        logger.error(f"Buildroot defconfig failed for {out}")
        sys.exit(1)
    return files


def _package_dirs(src, out, args, env, pkgs):
    """The packages' build directories, from one Buildroot printvars."""
    names = [f"{pkg.upper()}_DIR" for pkg in pkgs]
    run = subprocess.run(["make", "-s", "-C", src, *args, "printvars",
                          f"VARS={' '.join(names)}"],
                         env=env, stdout=subprocess.PIPE, text=True)
    if run.returncode:
        logger.error(f"Buildroot printvars failed for {out}")
        sys.exit(1)
    dirs = dict(line.partition("=")[::2] for line in run.stdout.splitlines())
    return [dirs.get(name, "") for name in names]


def _stage(src, pkg_dir, args, env):
    """Run a package's kconfig stage: merge its fragments, then the fixups.

    Its merge stamp is removed first, so the merge always runs, as
    defconfig does for buildroot.config.
    """
    with contextlib.suppress(FileNotFoundError):
        os.unlink(os.path.join(pkg_dir, ".stamp_dotconfig"))
    target = os.path.join(pkg_dir, ".stamp_kconfig_fixup_done")
    run = subprocess.run(["make", "-C", src, *args, target], env=env,
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if run.returncode:
        tail = "".join(collections.deque(run.stdout.splitlines(True), 20))
        logger.error(f"Buildroot {target} failed:\n{tail}")
        sys.exit(1)


def _check_packages(ws, src, out, args, env):
    """Fail when a package's .config did not take its requested lines."""
    from .build import _check_config_landed
    pkgs = {pkg: layers for pkg, layers in _kconfig_layers(ws).items()
            if any(layers.values())}
    if not pkgs:
        return
    for (pkg, layers), pkg_dir in zip(pkgs.items(), _package_dirs(src, out, args, env, pkgs)):
        p, config = _PACKAGES[pkg], os.path.join(pkg_dir, ".config")
        if not (pkg_dir and os.path.isfile(config)):
            logger.error(f"{p.name} has config lines but no .config in "
                         f"{pkg_dir or pkg.upper() + '_DIR'}; is the package enabled?")
            sys.exit(1)
        _check_config_landed(p.name, [os.path.join(out, f"ove_{pkg}_{layer}.config")
                                      for layer in layers], config, prefix=p.prefix)


def ensure_rootfs(ws, force=False, words=()):
    """Build the workspace's rootfs unless it exists for the pinned revision.

    A different pin wipes the output first. The board, app and workspace
    layers are applied over a copy of the base defconfig and must land in
    .config. The stamp is written before the long build, so a failed build
    of an old pin is wiped as well. The package lines must land in their
    packages' .config after the build. .ove-inputs records the other inputs
    after a successful, checked build; when they change later, only a
    warning is given.

    words are the user's make goals and VAR=value words. With a goal, the
    output is configured and then make runs the words in it and exits with
    make's status; with variables only, they are passed to the build.
    """
    goals = [w for w in words if "=" not in w]
    out = _output(ws)
    sha, src, digest, args, env = _setup(ws, out)
    image = os.path.join(out, "images", "rootfs.cpio")
    stamp, inputs = os.path.join(out, ".ove-build"), os.path.join(out, ".ove-inputs")
    log = os.path.join(out, "br.log")

    with _locked(out, sha):
        if _read(stamp) == sha and os.path.isfile(image) and not (force or goals):
            if _read(inputs) != digest:
                logger.warning(
                    f"{image} may be out of date: its buildroot_defconfig "
                    "or buildroot_kconfig lines, buildroot.config, "
                    "busybox.config, uclibc.config, LVGL or LXP uapi headers "
                    "changed or were never recorded.\nove build does not "
                    "rebuild it; run 'ove buildroot'. If the change affects "
                    "packages already built (their options, or a library "
                    "they can use; a uClibc change can affect every package) "
                    f"or removes packages, delete {out} first.")
            return image

        layers = _configure(ws, src, out, args, env, _layers(ws))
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
        # Until this build passes its checks, the image is out of date.
        with contextlib.suppress(FileNotFoundError):
            os.unlink(inputs)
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
        _check_packages(ws, src, out, [*words, *args], env)
        with open(inputs, "w") as f:
            f.write(digest)
    return image


def _write_lines(path, lines):
    with open(path, "w") as f:
        f.writelines(f"{x}\n" for x in lines)


def edit_config(ws, editor, variables):
    """Run a configuration editor and keep its changes in a workspace file.

    It runs in the workspace's private output. For Buildroot's own editors
    the board and app layers give the reference .config, buildroot.config is
    applied over it, and a save replaces buildroot.config with the
    difference from the reference. A package editor (busybox-menuconfig,
    ...) does the same with the package's .config, which Buildroot's kconfig
    stage makes, and <pkg>.config. The private output is removed when no
    workspace config file remains.
    """
    pkg = editor.rpartition("-")[0]
    p = _PACKAGES.get(pkg)
    name, prefix = (f"{pkg}.config", p.prefix) if p else ("buildroot.config", "BR2_")
    path, priv = _workspace_config(ws, name), _private(ws)
    sha, src, _, args, env = _setup(ws, priv)
    ref, before, saved = (os.path.join(priv, f".{name}.ove-{x}")
                          for x in ("ref", "before", "saved"))
    header = (f"# Workspace {p.name if p else 'Buildroot'} customizations "
              f"(from {editor})\n# Regenerate with: make buildroot-{editor}\n")
    words = [*variables, *args]
    with _locked(priv, sha):
        try:
            layers = _layers(ws)
            workspace = {"workspace": layers.pop("workspace")}
            if p:
                _configure(ws, src, priv, args, env, {**layers, **workspace})
                pkg_dir = _package_dirs(src, priv, words, env, [pkg])[0]
                if not pkg_dir:
                    logger.error(f"Buildroot printvars gave no {pkg.upper()}_DIR")
                    sys.exit(1)
                config = os.path.join(pkg_dir, ".config")
                # The stage without the workspace's lines gives the reference,
                # with them the editor's start. The fragment is written
                # directly and ends as it was, so it gives no uClibc warning.
                fragment = os.path.join(priv, f"ove_{pkg}_workspace.config")
                current = _kconfig_layers(ws)[pkg]["workspace"]
                if current:
                    _write_lines(fragment, [])
                try:
                    _stage(src, pkg_dir, words, env)
                    shutil.copyfile(config, ref)
                finally:
                    if current:
                        _write_lines(fragment, current)
                        with contextlib.suppress(FileNotFoundError):
                            os.unlink(os.path.join(pkg_dir, ".stamp_dotconfig"))
                if current:
                    _stage(src, pkg_dir, words, env)
            else:
                config = os.path.join(priv, ".config")
                _configure(ws, src, priv, args, env, layers)
                shutil.copyfile(config, ref)
                # Not checked for landing, so a stale line can be fixed here.
                if os.path.isfile(path):
                    _configure(ws, src, priv, args, env, {**layers, **workspace})
            with open(os.path.join(priv, ".ove-build"), "w") as f:
                f.write(sha)
            shutil.copyfile(config, before)
            rc = subprocess.run(["make", "-C", src, editor, *variables, *args],
                                env=env).returncode
            if rc:
                logger.error(f"Buildroot {editor} exited with code {rc}")
                sys.exit(rc)
            # Values, not text: BusyBox's .config has a date line.
            if config_assignments(before, prefix=prefix) == config_assignments(
                    config, prefix=prefix):
                print("No changes made.")
                return
            lines = diff_configs(ref, config, prefix=prefix, header="").splitlines()
            if not lines:
                if os.path.isfile(path):
                    os.unlink(path)
                print("All changes reverted to the board and app "
                      f"configuration. {name} removed.")
                return
            shutil.copyfile(config, saved)
            # The editor keeps values that the next configure would re-derive
            # from the edited options; save those lines too, so the build
            # matches it.
            for again in (True, False):
                with open(path, "w") as f:
                    f.write(header + "".join(f"{x}\n" for x in lines))
                if not p:
                    _configure(ws, src, priv, args, env, {**layers, "workspace": lines})
                else:
                    if again:  # lists the fragments; any uClibc warning, once
                        _configure(ws, src, priv, args, env, {**layers, **workspace})
                    _write_lines(fragment, lines)
                    _stage(src, pkg_dir, words, env)
                extra = diff_configs(config, saved, prefix=prefix, header="")
                if not (extra and again):
                    break
                lines = sorted(set(lines + extra.splitlines()), key=lambda x: x.lstrip("# "))
            want, got = (config_assignments(f, prefix=prefix) for f in (saved, config))
            left = sorted(k for k in want.keys() | got.keys() if want.get(k) != got.get(k))
            if left:
                logger.warning(f"{path} does not reproduce the saved "
                               f"configuration for {', '.join(left)}")
            built = os.path.isfile(os.path.join(priv, "images", "rootfs.cpio"))
            print(f"{len(lines)} options changed, saved to {path}; run 'ove "
                  "buildroot' (make buildroot) to rebuild the rootfs."
                  + ("" if built else " The first build of a customised "
                     "workspace is a full build."))
        finally:
            if not _customised(ws):
                shutil.rmtree(priv, ignore_errors=True)
                with contextlib.suppress(OSError):
                    os.unlink(priv + ".lock")
                    os.rmdir(os.path.dirname(priv))  # only if no other ABI's output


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
    if args.cache_key:
        if args.targets:
            logger.error("ove buildroot --cache-key takes no targets")
            sys.exit(1)
        out = _output(ws)
        sha, _, digest, _, _ = _setup(ws, out)
        print(f"{os.path.basename(out)}-{sha}-{digest}")
        return
    staged = os.environ.get("OVE_LINUX_ROOTFS")
    if staged:
        logger.warning(f"OVE_LINUX_ROOTFS is set: this workspace stages "
                       f"{staged} instead")
    goals = [t for t in args.targets if "=" not in t]
    for word in goals:
        for patterns, why in _REFUSED:
            if any(fnmatch.fnmatchcase(word, p) for p in patterns):
                logger.error(f"ove buildroot refuses '{word}': {why}")
                sys.exit(1)
    if set(goals) & {*_EDITORS, *_PACKAGE_EDITORS}:
        if len(goals) > 1:
            logger.error(f"ove buildroot {' '.join(goals)}: a configuration "
                         "editor runs alone, without other targets")
            sys.exit(1)
        edit_config(ws, goals[0], [t for t in args.targets if "=" in t])
        return
    ensure_rootfs(ws, force=not goals, words=args.targets)
