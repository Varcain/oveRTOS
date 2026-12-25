# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Resolve NuttX kernel and apps sources from manifest pins or from editable
dev copies in output/dev/nuttx/ and output/dev/nuttx-apps/ (dev mode).

In dev mode, each repository holds layered branches mirroring the repository's
patch stacks (ove/global, ove/board/<board>, ove/app/<board-or-global>/<slug>).
"""

import os

from . import dev_tree
from .manifest import get_component, load_manifest
from .utils import hashed_dir
from .workspace import Workspace, get_bool


def _ws_is_nuttx(ws):
    return ws.rtos == "nuttx"


KERNEL_SPEC = dev_tree.DevSpec(
    name="nuttx",
    display_name="NuttX",
    manifest_path=("rtos", "nuttx", "kernel"),
    dl_prefix="nuttx",
    repo_subdir=None,
    board_patch_subpath=("nuttx", "patches"),
    app_patch_subpath=("patches", "nuttx"),
    ws_matches=_ws_is_nuttx,
    tag_pattern=r"nuttx-\d+(?:\.\d+)*",
    modify_note="Every NuttX build and test suite now uses it; run 'ove build'.",
)

APPS_SPEC = dev_tree.DevSpec(
    name="nuttx-apps",
    display_name="NuttX apps",
    manifest_path=("rtos", "nuttx", "apps"),
    dl_prefix="nuttx-apps",
    repo_subdir=None,
    board_patch_subpath=("patches", "nuttx-apps"),
    app_patch_subpath=("patches", "nuttx-apps"),
    ws_matches=_ws_is_nuttx,
    tag_pattern=r"nuttx-\d+(?:\.\d+)*",
    cli_cmd="ove nuttx --apps",
    modify_note="Every NuttX build and test suite now uses it; run 'ove build'.",
)


def _pinned_dir(ws, spec: dev_tree.DevSpec, manifest=None):
    fallback = os.path.join(ws.ws_dl_dir, spec.dl_prefix)
    try:
        cfg = getattr(ws, "config", None) or {}
    except FileNotFoundError:
        cfg = {}
    if get_bool(cfg, "CONFIG_NUTTX_SOURCE_LOCAL"):
        return fallback
    if manifest is None:
        try:
            manifest = load_manifest(ws.ove_dir)
        except FileNotFoundError:
            manifest = None
    pin = get_component(manifest, *spec.manifest_path, "version") if manifest else None
    if not pin:
        return fallback
    dl_dir = getattr(ws, "dl_dir", None) or os.path.join(ws.ove_dir, "dl")
    return hashed_dir(dl_dir, spec.dl_prefix, pin)[0]


# ---------------------------------------------------------------------------
# Kernel helpers
# ---------------------------------------------------------------------------


def switch_path(ove_dir):
    """The file that turns NuttX kernel dev mode on: builds use output/dev/nuttx/."""
    return dev_tree.switch_path(ove_dir, KERNEL_SPEC)


def is_dev_mode(ove_dir):
    """Whether NuttX kernel dev mode is enabled for *ove_dir*."""
    return dev_tree.is_dev_mode(ove_dir, KERNEL_SPEC)


def dev_copy(ove_dir):
    """The editable NuttX kernel git repository path."""
    return dev_tree.dev_repo(ove_dir, KERNEL_SPEC)


def pinned_nuttx_dir(ws, manifest=None):
    """Return the manifest-addressed pinned NuttX kernel dir for *ws*.

    Falls back to ``<ws.ws_dl_dir>/nuttx`` when ``CONFIG_NUTTX_SOURCE_LOCAL``
    is set or the manifest is absent/unpinned.
    """
    return _pinned_dir(ws, KERNEL_SPEC, manifest=manifest)


def nuttx_dir(ove_dir, manifest=None):
    """Return the active NuttX kernel directory (dev copy or pinned dl/ tree)."""
    return dev_tree.active_repo(ove_dir, KERNEL_SPEC, manifest=manifest)


def require_nuttx(ove_dir, manifest=None, *, quiet=False):
    """Resolve and verify the active NuttX kernel directory, or exit 1."""
    return dev_tree.require_repo(ove_dir, KERNEL_SPEC, manifest=manifest, quiet=quiet)


def ensure_dev_branch(ws, *, quiet=False):
    """Ensure output/dev/nuttx is on the ove/* branch matching *ws* and return it."""
    return dev_tree.ensure_dev_branch(ws, KERNEL_SPEC, quiet=quiet)


# ---------------------------------------------------------------------------
# Apps helpers
# ---------------------------------------------------------------------------


def apps_switch_path(ove_dir):
    """The file that turns NuttX apps dev mode on: builds use output/dev/nuttx-apps/."""
    return dev_tree.switch_path(ove_dir, APPS_SPEC)


def is_apps_dev_mode(ove_dir):
    """Whether NuttX apps dev mode is enabled for *ove_dir*."""
    return dev_tree.is_dev_mode(ove_dir, APPS_SPEC)


def apps_dev_copy(ove_dir):
    """The editable NuttX apps git repository path."""
    return dev_tree.dev_repo(ove_dir, APPS_SPEC)


def pinned_apps_dir(ws, manifest=None):
    """Return the manifest-addressed pinned NuttX apps dir for *ws*.

    Falls back to ``<ws.ws_dl_dir>/nuttx-apps`` when
    ``CONFIG_NUTTX_SOURCE_LOCAL`` is set or the manifest is absent/unpinned.
    """
    return _pinned_dir(ws, APPS_SPEC, manifest=manifest)


def apps_dir(ove_dir, manifest=None):
    """Return the active NuttX apps directory (dev copy or pinned dl/ tree)."""
    return dev_tree.active_repo(ove_dir, APPS_SPEC, manifest=manifest)


def require_apps(ove_dir, manifest=None, *, quiet=False):
    """Resolve and verify the active NuttX apps directory, or exit 1."""
    return dev_tree.require_repo(ove_dir, APPS_SPEC, manifest=manifest, quiet=quiet)


def ensure_apps_dev_branch(ws, *, quiet=False):
    """Ensure output/dev/nuttx-apps is on the ove/* branch matching *ws* and return it."""
    return dev_tree.ensure_dev_branch(ws, APPS_SPEC, quiet=quiet)


# ---------------------------------------------------------------------------
# Actions & CLI
# ---------------------------------------------------------------------------


def modify(ws, *, apps=False):
    """Prepare output/dev/nuttx/ (or nuttx-apps/) with layered branches and enable dev mode."""
    dev_tree.modify(ws, APPS_SPEC if apps else KERNEL_SPEC)


def reset(ws, *, apps=False):
    """Switch NuttX kernel (or apps) dev mode off; output/dev/<name>/ stays."""
    dev_tree.reset(ws, APPS_SPEC if apps else KERNEL_SPEC)


def finish(ws, *, apps=False):
    """Pin latest upstream commit in manifest.yaml and export unpushed patches."""
    dev_tree.finish(ws, APPS_SPEC if apps else KERNEL_SPEC)


def cmd_nuttx(args):
    """CLI entry point for 'ove nuttx'."""
    ws = Workspace()
    apps = getattr(args, "apps", False)
    if args.modify:
        modify(ws, apps=apps)
    elif args.reset:
        reset(ws, apps=apps)
    elif args.finish:
        finish(ws, apps=apps)
    elif apps:
        dev_tree.print_status(ws, APPS_SPEC)
    else:
        dev_tree.print_status(ws, KERNEL_SPEC, show_hint=False)
        dev_tree.print_status(ws, APPS_SPEC, show_hint=False)
        print("Use 'ove nuttx [--apps] --modify', '--reset', or '--finish'.")
