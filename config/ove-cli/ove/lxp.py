# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Resolve LXP sources from the manifest pin (with optional patch layers) or
from the editable layered-branch copy in output/dev/lxp/ (dev mode)."""

import logging
import os
import sys

from . import dev_tree
from .manifest import load_manifest
from .workspace import Workspace, get_bool

logger = logging.getLogger("ove")


def _ws_is_linux(ws):
    return get_bool(getattr(ws, "config", None) or {}, "CONFIG_OVE_LINUX")


SPEC = dev_tree.DevSpec(
    name="lxp",
    display_name="LXP",
    manifest_path=("libraries", "lxp"),
    dl_prefix="lxp",
    repo_subdir=None,
    board_patch_subpath=("patches", "lxp"),
    app_patch_subpath=("patches", "lxp"),
    ws_matches=_ws_is_linux,
    modify_note="Every Linux workspace and host test now builds LXP from it; run 'ove build'.",
)


def switch_path(ove_dir):
    """The file that turns LXP dev mode on: builds use output/dev/lxp/."""
    return dev_tree.switch_path(ove_dir, SPEC)


def is_dev_mode(ove_dir):
    """Whether LXP dev mode is enabled for *ove_dir*."""
    return dev_tree.is_dev_mode(ove_dir, SPEC)


def dev_copy(ove_dir):
    """The editable LXP git clone path."""
    return dev_tree.dev_repo(ove_dir, SPEC)


def lxp_dir(ove_dir, manifest=None):
    """Return the active LXP source directory (dev copy or pinned dl/ tree)."""
    return dev_tree.active_repo(ove_dir, SPEC, manifest=manifest)


def has_patches(ws=None, *, ove_dir=None):
    """Return True if any LXP patch layer has ``*.patch`` files."""
    if ws is not None:
        return dev_tree.has_patches(
            ws.ove_dir, SPEC,
            board_name=getattr(ws, "board_name", None),
            board_dir=getattr(ws, "board_dir", None),
            app_dir=getattr(ws, "app_dir", None),
        )
    return dev_tree.has_patches(ove_dir, SPEC)


def ensure_dev_branch(ws, *, quiet=False):
    """Ensure output/dev/lxp is on the ove/* branch matching *ws* and return it."""
    return dev_tree.ensure_dev_branch(ws, SPEC, quiet=quiet)


def resolve_lxp(ove_dir, ws=None, manifest=None, *, ensure=False,
                ws_dl_dir=None, quiet=False, record=True):
    """Resolve LXP sources for builds, host tests, and Buildroot UAPI.

    - In dev mode with *ws*, auto-switches matching ``ove/*`` branches.
    - In dev mode without *ws*, uses the active dev tree as-is.
    - In pinned mode, fetches if *ensure* is True and materializes a shared
      patched worktree only when ``*.patch`` files exist in any layer.
    """
    if is_dev_mode(ove_dir):
        if ws is not None:
            return ensure_dev_branch(ws, quiet=quiet)
        return dev_tree.require_repo(ove_dir, SPEC, quiet=quiet)

    if ensure:
        from .download import download_lxp
        dl_dir = os.path.join(ove_dir, "dl")
        os.makedirs(dl_dir, exist_ok=True)
        if manifest is None:
            manifest = load_manifest(ove_dir)
        if not download_lxp(manifest, dl_dir, ws_dl_dir=ws_dl_dir):
            sys.exit(1)

    src = lxp_dir(ove_dir, manifest=manifest)
    if not os.path.isdir(src):
        logger.error(f"{src} not found: run 'ove download'")
        sys.exit(1)

    board_name = getattr(ws, "board_name", None) if ws is not None else None
    board_dir = getattr(ws, "board_dir", None) if ws is not None else None
    app_dir = getattr(ws, "app_dir", None) if ws is not None else None
    layers = dev_tree.patch_layers_for(
        ove_dir, SPEC, board_name=board_name, board_dir=board_dir, app_dir=app_dir)
    if any(dev_tree._patch_files(pdir) for _, pdir in layers):
        from .build import _prepare_shared_patched_tree, _shared_patched_tree
        if record and ws is not None and getattr(ws, "build_dir", None):
            return _shared_patched_tree(ws, src, layers,
                                        log_file=getattr(ws, "build_log", None))
        return _prepare_shared_patched_tree(src, layers)
    return src


def require_lxp(ove_dir, manifest=None, *, ws=None, quiet=False, record=True):
    """Resolve and verify the active LXP source directory, or exit 1."""
    return resolve_lxp(ove_dir, ws=ws, manifest=manifest, ensure=False,
                       quiet=quiet, record=record)


def ensure_lxp(ove_dir, ws_dl_dir=None, *, ws=None, quiet=False, record=True):
    """Ensure LXP sources are available (fetching the pin if needed) and return the path."""
    return resolve_lxp(ove_dir, ws=ws, ensure=True, ws_dl_dir=ws_dl_dir,
                       quiet=quiet, record=record)


def modify(ws):
    """Set up output/dev/lxp/ with layered patch branches and enable dev mode."""
    dev_tree.modify(ws, SPEC)


def reset(ws):
    """Switch LXP dev mode off; output/dev/lxp/ stays."""
    dev_tree.reset(ws, SPEC)


def finish(ws):
    """Pin latest upstream commit in manifest.yaml and export unpushed patches."""
    dev_tree.finish(ws, SPEC)


def cmd_lxp(args):
    """CLI entry point for 'ove lxp'."""
    ws = Workspace()
    if args.modify:
        modify(ws)
    elif args.reset:
        reset(ws)
    elif args.finish:
        finish(ws)
    else:
        dev_tree.print_status(ws, SPEC)
