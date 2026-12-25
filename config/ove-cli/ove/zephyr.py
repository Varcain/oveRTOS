# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Resolve Zephyr sources from the manifest pin or from the editable west
workspace in output/dev/zephyr/ (dev mode).

In dev mode, output/dev/zephyr/zephyr/ holds layered branches mirroring the
repository's patch stacks (ove/global, ove/board/<board>,
ove/app/<board-or-global>/<slug>).
"""

import logging
import os
import re
import shutil
import subprocess
import sys

from . import dev_tree
from .dev_tree import (
    PatchStack,
    _commit_exists,
    _dirty_files,
    _git,
    _list_ove_branches,
    _rm_path,
)
from .manifest import get_component, load_manifest
from .utils import hashed_dir, update_symlink
from .workspace import Workspace, get_bool

logger = logging.getLogger("ove")

_LEGACY_STATE_FILE = ".ove-dev-state.json"


def _ws_is_zephyr(ws):
    return ws.rtos == "zephyr"


def _copy_workspace(src, dst, *, exclude=()):
    """Copy a west workspace locally, preferring CoW reflinks when supported."""
    os.makedirs(dst, exist_ok=True)
    cp = shutil.which("cp")
    exclude_set = set(exclude)
    for name in sorted(os.listdir(src)):
        if name in exclude_set:
            continue
        s = os.path.join(src, name)
        d = os.path.join(dst, name)
        if cp:
            res = subprocess.run([cp, "-a", "--reflink=auto", s, d],
                                 capture_output=True, text=True)
            if res.returncode == 0:
                continue
            if os.path.islink(d) or os.path.isfile(d):
                os.unlink(d)
            elif os.path.isdir(d):
                shutil.rmtree(d)
        if os.path.islink(s):
            os.symlink(os.readlink(s), d)
        elif os.path.isdir(s):
            shutil.copytree(s, d, symlinks=True)
        else:
            shutil.copy2(s, d)


def _refresh_lvgl_link(ove_dir, ws_dir, *, allow_download=False):
    """Point modules/lib/gui/lvgl in *ws_dir* at the manifest-pinned LVGL."""
    manifest = load_manifest(ove_dir)
    lvgl_tag = get_component(manifest, "libraries", "lvgl", "version")
    if not lvgl_tag:
        return
    dl_dir = os.path.join(ove_dir, "dl")
    lvgl_dest, _, _ = hashed_dir(dl_dir, "lvgl", lvgl_tag)
    zephyr_lvgl = os.path.join(ws_dir, "modules", "lib", "gui", "lvgl")
    if not os.path.isdir(lvgl_dest):
        if allow_download:
            from .download import _ensure_lvgl
            os.makedirs(dl_dir, exist_ok=True)
            if not _ensure_lvgl(manifest, dl_dir, None, ws_dir):
                sys.exit(1)
            return
        if os.path.lexists(zephyr_lvgl) and not os.path.islink(zephyr_lvgl):
            return
        os.makedirs(os.path.dirname(zephyr_lvgl), exist_ok=True)
        update_symlink(zephyr_lvgl, lvgl_dest)
        return
    os.makedirs(os.path.dirname(zephyr_lvgl), exist_ok=True)
    if os.path.isdir(zephyr_lvgl) and not os.path.islink(zephyr_lvgl):
        shutil.rmtree(zephyr_lvgl)
    update_symlink(zephyr_lvgl, lvgl_dest)


def _dirty_west_modules(ws_dir):
    """Return list of (rel_path, dirty_files) for non-Zephyr west git repos."""
    dirty_repos = []
    for root_name in ("modules", "bootloader", "tools"):
        root = os.path.join(ws_dir, root_name)
        if not os.path.isdir(root) or os.path.islink(root):
            continue
        for top, dirs, _ in os.walk(root, followlinks=False):
            dirs[:] = sorted(d for d in dirs
                             if not os.path.islink(os.path.join(top, d)))
            if os.path.exists(os.path.join(top, ".git")):
                dirty = _dirty_files(top)
                if dirty:
                    dirty_repos.append((os.path.relpath(top, ws_dir), dirty))
                dirs[:] = []
    return dirty_repos


def _init_dev_workspace(ove_dir, url, branch, pin):
    """Create output/dev/zephyr/ by seeding from dl/ or running west init/update."""
    ws_dir = dev_workspace(ove_dir)
    part = ws_dir + ".part"
    _rm_path(part)
    try:
        os.makedirs(os.path.dirname(ws_dir), exist_ok=True)
    except OSError as exc:
        logger.error(f"Cannot create {os.path.dirname(ws_dir)}: {exc}")
        sys.exit(1)

    cached = pinned_workspace(ove_dir)
    seeded = (os.path.isfile(os.path.join(cached, ".west_update_done"))
              and os.path.isdir(os.path.join(cached, "zephyr", ".git")))
    try:
        if seeded:
            logger.info(f"Seeding Zephyr dev workspace from {cached}...")
            _copy_workspace(cached, part,
                            exclude=(".ove-worktrees", ".west_update_done"))
            shutil.rmtree(os.path.join(part, "zephyr", ".git", "worktrees"),
                          ignore_errors=True)
        else:
            from .download import _find_west
            west = _find_west(ove_dir)
            init_branch = (branch if branch
                           else pin if "/" not in pin and len(pin) < 40
                           else "main")
            logger.info(f"Initializing Zephyr dev workspace ({url} @ {pin})...")
            res = subprocess.run(
                [west, "init", "-m", url, "--mr", init_branch, part],
                text=True)
            if res.returncode != 0:
                logger.error("west init failed")
                sys.exit(1)
            zrepo = os.path.join(part, "zephyr")
            if not _commit_exists(zrepo, pin):
                _git(zrepo, "fetch", "-q", "origin", pin)
            _git(zrepo, "checkout", "-q", pin)
            res = subprocess.run([west, "update"], cwd=part, text=True)
            if res.returncode != 0:
                logger.error("west update failed")
                sys.exit(1)

        zrepo = os.path.join(part, "zephyr")
        _git(zrepo, "remote", "set-url", "origin", url)
        ssh = re.sub(r"^https://([^/]+)/", r"git@\1:", url)
        if ssh != url:
            _git(zrepo, "remote", "set-url", "--push", "origin", ssh)
        if not _commit_exists(zrepo, pin):
            _git(zrepo, "fetch", "-q", "origin", pin)
        _refresh_lvgl_link(ove_dir, part, allow_download=not seeded)
        os.rename(part, ws_dir)
    except BaseException:
        _rm_path(part)
        raise


def _on_reuse_dev(ove_dir):
    _refresh_lvgl_link(ove_dir, dev_workspace(ove_dir))


def _check_dirty_west_modules(ove_dir):
    ws_dir = dev_workspace(ove_dir)
    dirty_mods = _dirty_west_modules(ws_dir)
    if dirty_mods:
        summary = ", ".join(
            f"{mod} ({', '.join(files[:3])}{'...' if len(files) > 3 else ''})"
            for mod, files in dirty_mods[:5]
        )
        logger.error(
            f"Non-Zephyr west module(s) in {ws_dir} have uncommitted changes "
            f"({summary}). 'ove zephyr --finish' does not export module edits; "
            "clean or discard them before finishing.")
        sys.exit(1)


def _seed_pinned_workspace(ove_dir, dl_dir, dev_ws, new_pin, upstream_sha,
                           old_pin_sha=None):
    """Populate dl/zephyr-workspace-<new_hash> from *dev_ws* at *upstream_sha*."""
    dest, link, _ = hashed_dir(dl_dir, "zephyr-workspace", new_pin)
    os.makedirs(dl_dir, exist_ok=True)
    if not os.path.isfile(os.path.join(dest, ".west_update_done")):
        part = dest + ".part"
        _rm_path(part)
        try:
            _copy_workspace(dev_ws, part,
                            exclude=(_LEGACY_STATE_FILE, ".ove-worktrees"))
            zrepo = os.path.join(part, "zephyr")
            shutil.rmtree(os.path.join(zrepo, ".git", "worktrees"),
                          ignore_errors=True)
            _git(zrepo, "checkout", "-q", "--detach", upstream_sha)
            for b in _list_ove_branches(zrepo):
                _git(zrepo, "branch", "-D", b)
            _git(zrepo, "tag", "-d", dev_tree._BASE_TAG, check=False)
            if (old_pin_sha and _commit_exists(zrepo, old_pin_sha)
                    and _git(zrepo, "diff", "--quiet", old_pin_sha, upstream_sha,
                             "--", "west.yml", check=False).returncode != 0):
                lvgl_link = os.path.join(part, "modules", "lib", "gui", "lvgl")
                if os.path.islink(lvgl_link):
                    os.unlink(lvgl_link)
                from .download import _find_west
                west = _find_west(ove_dir)
                subprocess.run(
                    [west, "config", "manifest.project-filter", "--", "-lvgl"],
                    cwd=part, capture_output=True, text=True,
                )
                res = subprocess.run([west, "update"], cwd=part, text=True)
                if res.returncode != 0:
                    logger.error(
                        f"west update failed while seeding pinned workspace {dest}; "
                        "not marking it complete. Fix network/modules and retry.")
                    sys.exit(1)
            _refresh_lvgl_link(ove_dir, part)
            with open(os.path.join(part, ".west_update_done"), "w", encoding="utf-8") as f:
                f.write(new_pin + "\n")
            if os.path.isdir(dest):
                shutil.rmtree(dest)
            os.rename(part, dest)
        except BaseException:
            _rm_path(part)
            raise
    update_symlink(link, dest)
    return dest


SPEC = dev_tree.DevSpec(
    name="zephyr",
    display_name="Zephyr",
    manifest_path=("rtos", "zephyr"),
    dl_prefix="zephyr-workspace",
    repo_subdir="zephyr",
    board_patch_subpath=("zephyr", "patches"),
    app_patch_subpath=("patches", "zephyr"),
    ws_matches=_ws_is_zephyr,
    init_dev=_init_dev_workspace,
    on_reuse_dev=_on_reuse_dev,
    pre_finish_check=_check_dirty_west_modules,
    seed_pinned=_seed_pinned_workspace,
    modify_note="Every Zephyr build and test suite now uses it; run 'ove build'.",
)


def switch_path(ove_dir):
    """The file that turns Zephyr dev mode on: builds use output/dev/zephyr/."""
    return dev_tree.switch_path(ove_dir, SPEC)


def is_dev_mode(ove_dir):
    """Whether Zephyr dev mode is enabled for *ove_dir*."""
    return dev_tree.is_dev_mode(ove_dir, SPEC)


def dev_workspace(ove_dir):
    """The editable Zephyr west workspace root (output/dev/zephyr)."""
    return dev_tree.dev_root(ove_dir, SPEC)


def dev_copy(ove_dir):
    """The editable Zephyr git repository (ZEPHYR_BASE in dev mode)."""
    return dev_tree.dev_repo(ove_dir, SPEC)


def _state_path(ove_dir):
    return dev_tree.state_path(ove_dir, SPEC)


def pinned_workspace(ove_dir, manifest=None):
    """Return the pinned dl/zephyr-workspace-<hash> directory."""
    return dev_tree.pinned_root(ove_dir, SPEC, manifest=manifest)


def pinned_zephyr_dir(ws, manifest=None):
    """Return the manifest-addressed pinned ZEPHYR_BASE for *ws*.

    Falls back to ``<ws.ws_dl_dir>/zephyr-workspace/zephyr`` when
    ``CONFIG_ZEPHYR_SOURCE_LOCAL`` is set or the manifest has no Zephyr pin.
    """
    fallback = os.path.join(ws.ws_dl_dir, "zephyr-workspace", "zephyr")
    cfg = getattr(ws, "config", None) or {}
    if get_bool(cfg, "CONFIG_ZEPHYR_SOURCE_LOCAL"):
        return fallback
    if manifest is None:
        try:
            manifest = load_manifest(ws.ove_dir)
        except FileNotFoundError:
            manifest = None
    pin = get_component(manifest, "rtos", "zephyr", "version") if manifest else None
    if not pin:
        return fallback
    dl_dir = getattr(ws, "dl_dir", None) or os.path.join(ws.ove_dir, "dl")
    return os.path.join(hashed_dir(dl_dir, "zephyr-workspace", pin)[0], "zephyr")


def zephyr_workspace(ove_dir, manifest=None):
    """Return the active Zephyr west workspace (dev or pinned)."""
    if is_dev_mode(ove_dir):
        return dev_workspace(ove_dir)
    return pinned_workspace(ove_dir, manifest=manifest)


def zephyr_dir(ove_dir, manifest=None):
    """Return the active ZEPHYR_BASE directory (dev copy or pinned dl/ tree)."""
    return dev_tree.active_repo(ove_dir, SPEC, manifest=manifest)


def require_zephyr(ove_dir, manifest=None, *, quiet=False):
    """Resolve and verify the active ZEPHYR_BASE directory, or exit 1."""
    return dev_tree.require_repo(ove_dir, SPEC, manifest=manifest, quiet=quiet)


def workspace_stack(ove_dir, board_name=None, board_dir=None, app_dir=None):
    """Return the PatchStack corresponding to a workspace's patch layers."""
    return dev_tree.workspace_stack(ove_dir, SPEC, board_name=board_name,
                                    board_dir=board_dir, app_dir=app_dir)


def discover_stacks(ove_dir, *, board_name=None, board_dir=None, app_dir=None):
    """Return global + patched board stacks plus the active workspace's stack."""
    return dev_tree.discover_stacks(ove_dir, SPEC, board_name=board_name,
                                    board_dir=board_dir, app_dir=app_dir)


def ensure_dev_branch(ws, *, quiet=False):
    """Ensure output/dev/zephyr/zephyr is on the branch matching *ws* and return it."""
    return dev_tree.ensure_dev_branch(ws, SPEC, quiet=quiet)


def modify(ws):
    """Set up output/dev/zephyr/ with layered patch branches and enable dev mode."""
    dev_tree.modify(ws, SPEC)


def reset(ws):
    """Switch Zephyr dev mode off; output/dev/zephyr/ stays."""
    dev_tree.reset(ws, SPEC)


def finish(ws):
    """Pin latest upstream commit in manifest.yaml and export unpushed patches."""
    dev_tree.finish(ws, SPEC)


def cmd_zephyr(args):
    """CLI entry point for 'ove zephyr'."""
    ws = Workspace()
    if args.modify:
        modify(ws)
    elif args.reset:
        reset(ws)
    elif args.finish:
        finish(ws)
    else:
        dev_tree.print_status(ws, SPEC)
