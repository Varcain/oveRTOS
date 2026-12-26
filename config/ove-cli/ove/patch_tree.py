# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Content-addressed patched Git worktrees shared across workspaces."""

import fcntl
import glob
import hashlib
import json
import logging
import os
import re
import shutil
import subprocess
import sys

from .ui import current_ui
from .utils import run

logger = logging.getLogger("ove")

_PATCH_STATE_VERSION = 1
_PATCH_STATE_FILE = ".ove_patch_state.json"
_SOURCE_TREES_DIR = ".ove-worktrees"
_SOURCE_TREES_RECORD = ".ove-source-trees"


def patch_files(directory):
    """Sorted list of ``*.patch`` files inside *directory* (empty if absent)."""
    if not directory or not os.path.isdir(directory):
        return []
    return [
        os.path.join(directory, name)
        for name in sorted(os.listdir(directory))
        if name.endswith(".patch") and os.path.isfile(os.path.join(directory, name))
    ]


def _collect_patch_series(layers):
    """Return the complete ordered patch series for ``(label, dir)`` layers."""
    series = []
    for label, patches_dir in layers:
        if not patches_dir or not os.path.isdir(patches_dir):
            continue
        for name in sorted(os.listdir(patches_dir)):
            if name.endswith(".patch"):
                series.append((label, os.path.join(patches_dir, name)))
    return series


def _git_capture(repo, args, *, binary=False):
    """Run a read-only git query and return its output."""
    result = subprocess.run(
        ["git", *args], cwd=repo, capture_output=True,
        text=not binary)
    if result.returncode != 0:
        stderr = result.stderr
        if isinstance(stderr, bytes):
            stderr = stderr.decode("utf-8", errors="replace")
        raise RuntimeError(
            f"git {' '.join(args)} failed in {repo}: {stderr.strip()}")
    return result.stdout


def _patch_manifest(source_dir, series):
    """Describe the immutable source revision and complete ordered patch set."""
    base = _git_capture(source_dir, ["rev-parse", "HEAD"]).strip()
    patches = []
    for label, path in series:
        with open(path, "rb") as f:
            digest = hashlib.sha256(f.read()).hexdigest()
        patches.append({
            "label": label,
            "name": os.path.basename(path),
            "sha256": digest,
        })
    return {
        "version": _PATCH_STATE_VERSION,
        "base": base,
        "patches": patches,
    }


def _patched_paths(worktree):
    """Return every tracked path changed by the applied patch series."""
    output = _git_capture(
        worktree, ["diff", "--name-only", "-z", "HEAD"], binary=True)
    return sorted(p.decode("utf-8", errors="surrogateescape")
                  for p in output.split(b"\0") if p)


def _patch_fingerprint(worktree, paths):
    """Hash the effective diff for patch-owned paths only.

    NuttX legitimately edits its board defconfig after source preparation. By
    restricting validation to paths actually owned by patches, those generated
    edits do not invalidate the source while interrupted or manually damaged
    patch application still does.
    """
    if not paths:
        return hashlib.sha256(b"").hexdigest()
    diff = _git_capture(
        worktree, ["diff", "--binary", "HEAD", "--", *paths], binary=True)
    return hashlib.sha256(diff).hexdigest()


def _load_patch_state(worktree):
    try:
        with open(os.path.join(worktree, _PATCH_STATE_FILE)) as f:
            return json.load(f)
    except (OSError, ValueError, TypeError):
        return None


def _patch_tree_matches(worktree, manifest):
    """Return true only for a complete, undamaged prepared worktree."""
    state = _load_patch_state(worktree)
    if not state:
        return False
    expected = {key: state.get(key) for key in manifest}
    if expected != manifest:
        return False
    paths = state.get("paths")
    fingerprint = state.get("fingerprint")
    if not isinstance(paths, list) or not isinstance(fingerprint, str):
        return False
    try:
        if _git_capture(worktree, ["rev-parse", "HEAD"]).strip() \
                != manifest["base"]:
            return False
        return _patch_fingerprint(worktree, paths) == fingerprint
    except (OSError, RuntimeError):
        return False


def _run_quiet_git(cmd, *, cwd, log_file=None):
    """Run a git plumbing command without leaking output to stdout on success."""
    if log_file is not None:
        return run(cmd, cwd=cwd, log_file=log_file)
    res = run(cmd, cwd=cwd, capture=True, check=False)
    if res.returncode != 0:
        combined = "\n".join(
            s.strip() for s in (res.stderr, res.stdout) if s and s.strip()
        )
        tail = combined.splitlines()[-25:] if combined else None
        ui = current_ui()
        if ui is not None and (not ui.verbose or ui.json_mode or ui.quiet):
            ui.fail_phase(f"exit {res.returncode}", tail=tail)
        else:
            detail = f":\n{combined}" if combined else ""
            logger.error(f"Command failed (exit {res.returncode}): "
                         f"{' '.join(cmd)}{detail}")
        sys.exit(res.returncode)
    return res


def _discard_patch_worktree(source_dir, worktree, *, log_file=None):
    """Remove a generated worktree and its now-stale Git registration."""
    if os.path.islink(worktree) or os.path.isfile(worktree):
        os.unlink(worktree)
    elif os.path.isdir(worktree):
        shutil.rmtree(worktree)
    # A deleted worktree becomes prunable immediately. This never touches the
    # source checkout's files or revision.
    _run_quiet_git(["git", "worktree", "prune"], cwd=source_dir,
                   log_file=log_file)


def _prepare_patched_git_tree(source_dir, worktree, layers, *,
                              log_file=None):
    """Materialize and verify a build-owned RTOS source worktree.

    The download cache is an immutable Git source. The destination is recreated
    from its exact HEAD whenever a patch is added, removed, renamed, reordered,
    or edited in place. State is committed only after every patch applies, so an
    interrupted preparation is also rebuilt on the next invocation.
    """
    source_dir = os.path.realpath(source_dir)
    worktree = os.path.abspath(worktree)
    series = _collect_patch_series(layers)
    manifest = _patch_manifest(source_dir, series)

    if os.path.isdir(worktree) and _patch_tree_matches(worktree, manifest):
        logger.debug("Patched RTOS source is current: %s", worktree)
        return worktree

    logger.info("Refreshing patched RTOS source: %s", worktree)
    os.makedirs(os.path.dirname(worktree), exist_ok=True)
    _discard_patch_worktree(source_dir, worktree, log_file=log_file)

    state_tmp = os.path.join(
        worktree, f"{_PATCH_STATE_FILE}.tmp.{os.getpid()}")
    try:
        _run_quiet_git(["git", "worktree", "add", "--quiet", "--detach", "--force",
                        worktree, manifest["base"]], cwd=source_dir,
                       log_file=log_file)
        for label, patch_path in series:
            logger.debug("Applying %s: %s", label,
                         os.path.basename(patch_path))
            # Updating the worktree index makes new files part of the verified
            # diff as well; a plain git apply would leave them untracked.
            _run_quiet_git(["git", "apply", "--index", patch_path], cwd=worktree,
                           log_file=log_file)

        paths = _patched_paths(worktree)
        state = dict(manifest)
        state["paths"] = paths
        state["fingerprint"] = _patch_fingerprint(worktree, paths)
        with open(state_tmp, "w") as f:
            json.dump(state, f, indent=2, sort_keys=True)
            f.write("\n")
        os.replace(state_tmp, os.path.join(worktree, _PATCH_STATE_FILE))
    except BaseException:
        if os.path.exists(state_tmp):
            os.unlink(state_tmp)
        _discard_patch_worktree(source_dir, worktree, log_file=log_file)
        raise

    return worktree


def prepare_shared_patched_tree(source_dir, layers, *, log_file=None,
                                on_ready=None):
    """Materialize the patched source tree shared by every user of this patch set.

    Workspace-independent: places the worktree under ``<parent>/.ove-worktrees/``
    and serializes preparation with a file lock. If *on_ready* is provided, it
    is called with the prepared worktree path while the lock is held.
    """
    source_dir = os.path.realpath(source_dir)
    manifest = _patch_manifest(source_dir, _collect_patch_series(layers))
    key = hashlib.sha256(
        json.dumps(manifest, sort_keys=True).encode()).hexdigest()[:16]
    root = os.path.join(os.path.dirname(source_dir), _SOURCE_TREES_DIR)
    tree = os.path.join(root, f"{os.path.basename(source_dir)}-{key}")
    os.makedirs(root, exist_ok=True)
    with open(tree + ".lock", "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        _prepare_patched_git_tree(source_dir, tree, layers, log_file=log_file)
        if on_ready is not None:
            on_ready(tree)
    return tree


def shared_patched_tree(ws, source_dir, layers, *, log_file=None):
    """Return the patched source tree shared by every workspace with this patch set.

    The tree is named after its content (source revision plus the ordered patch
    set), next to the download, so workspaces with the same patches use one
    checkout. A build must not write into it (check_source_trees_unchanged).
    A lock serializes its preparation, and the workspace records it for
    ``ove clean --sources``.
    """
    return prepare_shared_patched_tree(
        source_dir, layers, log_file=log_file,
        on_ready=lambda tree: _record_source_tree(ws, tree),
    )


def drop_legacy_source_copy(ws, name, download):
    """Remove a source copy an older ove kept inside the workspace's build dir."""
    legacy = os.path.join(ws.build_dir, name)
    if not os.path.isdir(legacy):
        return
    logger.info("Removing the workspace's own source copy %s (now shared)", legacy)
    shutil.rmtree(legacy)
    if os.path.isdir(os.path.join(download, ".git")):
        run(["git", "worktree", "prune"], cwd=download, capture=True)


def clear_source_tree_record(ws):
    """Remove any prior shared-tree record for *ws* before a fresh build."""
    record = os.path.join(ws.build_dir, _SOURCE_TREES_RECORD)
    if os.path.isfile(record):
        os.unlink(record)


def check_source_trees_unchanged(ws):
    """Fail when a build changed one of the shared source trees it used.

    Other workspaces build from the same tree. Its patches are staged in the
    worktree index, so anything git reports beyond them (a modified tracked
    file, a new file the tree does not ignore) came from a build.
    """
    record = os.path.join(ws.build_dir, _SOURCE_TREES_RECORD)
    if not os.path.isfile(record):
        return
    with open(record) as f:
        trees = [line.strip() for line in f if line.strip()]
    changed = []
    for tree in trees:
        if not os.path.isdir(tree):
            continue
        status = _git_capture(
            tree, ["status", "--porcelain", "-z", "--no-renames"])
        for entry in status.split("\0"):
            if not entry or entry[3:] == _PATCH_STATE_FILE:
                continue
            # "XY path": staged patch changes have Y == " "
            if entry[1] != " ":
                changed.append(os.path.join(tree, entry[3:]))
    if not changed:
        return
    logger.error("The build wrote into shared source trees "
                 "(other workspaces build from them):")
    for path in changed:
        logger.error(f"  {path}")
    sys.exit(1)


def _source_tree_slot(tree):
    """Identify the component slot of *tree*, stripping patch key and pin hash."""
    prefix = tree.rsplit("-", 1)[0]
    base = re.sub(r"-[0-9a-f]{8}$", "", os.path.basename(prefix))
    return os.path.dirname(prefix), base


def _record_source_tree(ws, tree):
    """Note in the workspace that its build uses a shared source tree."""
    record = os.path.join(ws.build_dir, _SOURCE_TREES_RECORD)
    trees = set()
    if os.path.isfile(record):
        with open(record) as f:
            trees = {line.strip() for line in f if line.strip()}
    slot = _source_tree_slot(tree)
    updated_trees = {path for path in trees if _source_tree_slot(path) != slot}
    updated_trees.add(tree)
    if updated_trees == trees:
        return
    os.makedirs(ws.build_dir, exist_ok=True)
    with open(record, "w") as f:
        f.writelines(f"{path}\n" for path in sorted(updated_trees))


def _source_tree_roots(dl_dir):
    """Every directory that holds shared source trees, with its Git source."""
    roots = {}
    for candidate in glob.glob(os.path.join(dl_dir, "zephyr-workspace-*")):
        topdir = os.path.realpath(candidate)
        roots[os.path.join(topdir, _SOURCE_TREES_DIR)] = topdir
    roots[os.path.join(os.path.realpath(dl_dir), _SOURCE_TREES_DIR)] = None
    return {root: topdir for root, topdir in roots.items() if os.path.isdir(root)}


def _discard_source_tree(path):
    """Remove one shared tree (or a legacy one) and its Git registration."""
    git_file = os.path.join(path, ".git")
    source = None
    if os.path.isfile(git_file):
        with open(git_file) as f:
            gitdir = f.read().strip().removeprefix("gitdir: ")
        # <source>/.git/worktrees/<name>
        source = os.path.dirname(os.path.dirname(os.path.dirname(gitdir)))
    shutil.rmtree(path, ignore_errors=True)
    if source and os.path.isdir(source):
        run(["git", "worktree", "prune"], cwd=source, capture=True)


def discard_unreferenced_source_trees(ove_dir, dl_dir):
    """Remove shared source trees no workspace under output/ records."""
    referenced = set()
    output = os.path.join(ove_dir, "output")
    # output/current may name an external app's workspace outside output/.
    current = os.path.realpath(os.path.join(output, "current"))
    roots = [output]
    if os.path.isdir(current) and not current.startswith(
            os.path.realpath(output) + os.sep):
        roots.append(current)
    for top, dirs, files in (w for root in roots for w in os.walk(root)):
        # Buildroot outputs (shared or private) and dev clones hold no records.
        if top == output:
            dirs[:] = [d for d in dirs if d not in ("buildroot", "buildroot-dev", "dev")]
        elif os.path.basename(top) == "build":
            dirs[:] = [d for d in dirs if d not in ("buildroot", "buildroot-dev")]
        if _SOURCE_TREES_RECORD in files:
            with open(os.path.join(top, _SOURCE_TREES_RECORD)) as f:
                referenced.update(line.strip() for line in f if line.strip())
    removed = 0
    for root in _source_tree_roots(dl_dir):
        for name in sorted(os.listdir(root)):
            path = os.path.join(root, name)
            if not os.path.isdir(path) or path in referenced:
                continue
            # The lock file stays: a build may be waiting on it.
            with open(path + ".lock", "w") as lock:
                fcntl.flock(lock, fcntl.LOCK_EX)
                _discard_source_tree(path)
            removed += 1
    return removed


def discard_all_patch_worktrees(dl_dir):
    """Remove every shared source tree retained outside output/."""
    for root in _source_tree_roots(dl_dir):
        for name in sorted(os.listdir(root)):
            path = os.path.join(root, name)
            if os.path.isdir(path):
                _discard_source_tree(path)
        shutil.rmtree(root)
