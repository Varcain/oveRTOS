# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Resolve LXP sources from the manifest pin or from the editable copy in
output/dev/lxp/ (dev mode)."""

import contextlib
import logging
import os
import re
import shutil
import subprocess
import sys

from .manifest import get_component, invalidate_manifest_cache, load_manifest
from .utils import hashed_dir, update_symlink
from .workspace import Workspace

logger = logging.getLogger("ove")


def switch_path(ove_dir):
    """The file that turns LXP dev mode on: builds use output/dev/lxp/."""
    return os.path.join(ove_dir, "output", "lxp-dev", ".ove-dev")


def is_dev_mode(ove_dir):
    """Whether LXP dev mode is enabled for *ove_dir*."""
    return os.path.isfile(switch_path(ove_dir))


def dev_copy(ove_dir):
    """The editable LXP git clone path."""
    return os.path.join(ove_dir, "output", "dev", "lxp")


def lxp_dir(ove_dir, manifest=None):
    """Return the active LXP source directory (dev copy or pinned dl/ tree)."""
    if is_dev_mode(ove_dir):
        return dev_copy(ove_dir)
    if manifest is None:
        try:
            manifest = load_manifest(ove_dir)
        except FileNotFoundError:
            manifest = None
    pin = get_component(manifest, "libraries", "lxp", "version") if manifest else None
    if pin:
        return hashed_dir(os.path.join(ove_dir, "dl"), "lxp", pin)[0]
    return os.path.join(ove_dir, "dl", "lxp")


def require_lxp(ove_dir, manifest=None):
    """Resolve and verify the active LXP source directory, or exit 1."""
    dev = is_dev_mode(ove_dir)
    src = lxp_dir(ove_dir, manifest=manifest)
    if not os.path.isdir(src):
        hint = ("run 'ove lxp --modify' (or --reset)" if dev
                else "run 'ove download'")
        logger.error(f"{src} not found: {hint}")
        sys.exit(1)
    if dev:
        logger.info(f"LXP dev mode: building from {src}")
    return src


def ensure_lxp(ove_dir, ws_dl_dir=None):
    """Ensure LXP sources are available (fetching the pin if needed) and return the path."""
    if is_dev_mode(ove_dir):
        src = dev_copy(ove_dir)
        if not os.path.isdir(src):
            logger.error(f"{src} not found: run 'ove lxp --modify' (or --reset)")
            sys.exit(1)
        logger.info(f"LXP dev mode: building from {src}")
        return src

    from .download import download_lxp

    dl_dir = os.path.join(ove_dir, "dl")
    os.makedirs(dl_dir, exist_ok=True)
    manifest = load_manifest(ove_dir)
    if not download_lxp(manifest, dl_dir, ws_dl_dir=ws_dl_dir):
        sys.exit(1)
    return lxp_dir(ove_dir, manifest=manifest)


def _git(src, *args):
    run = subprocess.run(["git", "-C", src, *args], capture_output=True)
    if run.returncode:
        logger.error(f"git {' '.join(args)} failed in {src}:\n"
                     f"{run.stderr.decode(errors='replace')}")
        sys.exit(1)
    return run.stdout


def _repo(ove_dir):
    """LXP's url, branch and pin from manifest.yaml."""
    manifest = load_manifest(ove_dir)
    url, branch, pin = (get_component(manifest, "libraries", "lxp", key)
                        for key in ("url", "branch", "version"))
    if not url or not branch or not pin:
        logger.error("libraries.lxp url/branch/version missing from manifest.yaml")
        sys.exit(1)
    return url, branch, pin


def _clone(copy, pin):
    """Exit unless copy is a git clone of its own; warn if HEAD lacks the pin."""
    top = subprocess.run(["git", "-C", copy, "rev-parse", "--show-toplevel"],
                         capture_output=True, text=True).stdout.strip()
    if top != os.path.realpath(copy):
        logger.error(f"{copy} is not a git clone; move it away and rerun")
        sys.exit(1)
    if subprocess.run(["git", "-C", copy, "merge-base", "--is-ancestor", pin,
                       "HEAD"], capture_output=True).returncode:
        logger.warning(f"{copy}: HEAD does not contain the pin {pin[:8]}")


def modify(ws):
    """Clone LXP at the pin into output/dev/lxp/ (once); dev mode on."""
    url, branch, pin = _repo(ws.ove_dir)
    copy = dev_copy(ws.ove_dir)
    if os.path.lexists(copy):
        if not os.path.isdir(copy):
            logger.error(f"{copy} exists and is not a git clone; move it away and rerun")
            sys.exit(1)
        _clone(copy, pin)
    else:
        part, ssh = copy + ".part", re.sub(r"^https://([^/]+)/", r"git@\1:", url)
        shutil.rmtree(part, ignore_errors=True)
        try:
            os.makedirs(os.path.dirname(copy), exist_ok=True)
        except OSError as exc:
            logger.error(f"Cannot create {os.path.dirname(copy)}: {exc}")
            sys.exit(1)
        steps = [["clone", "--no-checkout", "--branch", branch, url, part],
                 ["-C", part, "fetch", "-q", "origin", pin],
                 ["-C", part, "checkout", "-q", "-B", branch, pin]]
        if ssh != url:
            steps.append(["-C", part, "remote", "set-url", "--push", "origin", ssh])
        for step in steps:
            run = subprocess.run(["git", *step], text=True, stderr=None
                                 if step[0] == "clone" else subprocess.PIPE)
            if run.returncode:
                shutil.rmtree(part, ignore_errors=True)
                logger.error(f"git {' '.join(step)} failed\n{run.stderr or ''}")
                sys.exit(1)
        os.rename(part, copy)
    push = _git(copy, "remote", "get-url", "--push", "origin").decode().strip()
    sw = switch_path(ws.ove_dir)
    os.makedirs(os.path.dirname(sw), exist_ok=True)
    with open(sw, "w"):
        pass
    print(f"LXP dev copy: {copy} (push URL {push}).\nEvery Linux workspace and "
          "host test now builds LXP from it; run 'ove build'.")


def reset(ws):
    """Switch dev mode off; the output/dev/lxp/ copy stays."""
    sw = switch_path(ws.ove_dir)
    try:
        os.unlink(sw)
    except FileNotFoundError:
        print("LXP dev mode is off.")
    with contextlib.suppress(OSError):
        os.rmdir(os.path.dirname(sw))
    kept = [d for d in (dev_copy(ws.ove_dir),) if os.path.isdir(d)]
    print(f"Building from pinned LXP; kept: {', '.join(kept) or 'nothing'}. "
          "Run 'ove build' to use the pinned revision.")


def finish(ws):
    """Pin the copy's HEAD in manifest.yaml, fetched into dl/; dev mode off."""
    url, branch, pin = _repo(ws.ove_dir)
    copy = os.path.abspath(dev_copy(ws.ove_dir))
    if not os.path.isdir(copy):
        logger.error(f"No LXP dev copy in {copy}; run 'ove lxp --modify'")
        sys.exit(1)
    _clone(copy, pin)
    if subprocess.run(["git", "-C", copy, "symbolic-ref", "-q", "HEAD"],
                      capture_output=True).returncode:
        logger.error(f"{copy}: HEAD is detached (a bisect or rebase in progress?); "
                     "check out a branch first")
        sys.exit(1)
    status = _git(copy, "--no-optional-locks", "status", "-z", "--porcelain",
                  "--no-renames", "--untracked-files=all")
    names = sorted(os.fsdecode(entry[3:])
                   for entry in filter(None, status.split(b"\0")))
    if names:
        more = f" and {len(names) - 5} more" if len(names) > 5 else ""
        logger.error(f"{copy} has uncommitted changes ({', '.join(names[:5])}{more}); "
                     "commit or remove them first")
        sys.exit(1)
    head = _git(copy, "rev-parse", "HEAD").decode().strip()
    if subprocess.run(["git", "-C", copy, "cat-file", "-e", f"{pin}^{{commit}}"],
                      capture_output=True).returncode:
        logger.error(f"{copy} does not have the pin {pin[:8]}; fetch it first: "
                     f"git -C {copy} fetch origin")
        sys.exit(1)
    log = _git(copy, "log", "--oneline", f"{pin}..HEAD").decode().splitlines()
    if not log:
        logger.error(f"Nothing to finish: {copy} has no commits beyond the pin "
                     f"{pin[:8]}; commit in it, or run 'ove lxp --reset'")
        sys.exit(1)
    path = os.path.join(ws.ove_dir, "manifest.yaml")
    with open(path) as f:
        text = f.read()
    if text.count(pin) != 1:
        logger.error(f"{path} names the pin {pin[:8]} {text.count(pin)} times, not once")
        sys.exit(1)
    from .download import git_fetch_commit
    dest, link, _ = hashed_dir(ws.dl_dir, "lxp", head)
    os.makedirs(ws.dl_dir, exist_ok=True)
    if not git_fetch_commit(copy, head, dest, "lxp"):
        sys.exit(1)
    with open(path + ".tmp", "w") as f:
        f.write(text.replace(pin, head))
    os.replace(path + ".tmp", path)
    invalidate_manifest_cache(ws.ove_dir)
    update_symlink(link, dest)
    sw = switch_path(ws.ove_dir)
    with contextlib.suppress(FileNotFoundError):
        os.unlink(sw)
    with contextlib.suppress(OSError):
        os.rmdir(os.path.dirname(sw))
    more = [f"... and {len(log) - 20} more"] if len(log) > 20 else []
    print("\n".join(log[:20] + more))
    print(f"Pinned {head[:8]} in manifest.yaml; commit it. CI fetches {url}, so push "
          f"HEAD there before pushing oveRTOS:\n  git -C {copy} push origin HEAD:{branch}\n"
          "Dev mode is off.")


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
        dev = is_dev_mode(ws.ove_dir)
        manifest = load_manifest(ws.ove_dir)
        pin = get_component(manifest, "libraries", "lxp", "version") or "(unpinned)"
        src = lxp_dir(ws.ove_dir, manifest=manifest)
        mode = "dev" if dev else "pinned"
        print(f"LXP mode: {mode}")
        print(f"  path: {src}")
        print(f"  pin:  {pin}")
        print("Use 'ove lxp --modify', '--reset', or '--finish'.")
