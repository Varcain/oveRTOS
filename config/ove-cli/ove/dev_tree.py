# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Shared layered dev-tree engine for editable external dependencies.

Provides the uniform ``--modify`` / ``--reset`` / ``--finish`` workflow across
Zephyr, NuttX, LXP, and Buildroot:

- Editable git checkouts live under ``output/dev/<name>/`` with per-layer
  branches (``ove/global``, ``ove/board/<board>``,
  ``ove/app/<board-or-global>/<slug>``) rooted at the ``ove-base`` tag.
- Metadata state lives outside the git clones at
  ``output/dev/.<name>-state.json`` so ``git status`` is never polluted and
  ``clean --all`` / ``clean --dist`` preserve it alongside ``output/dev/``.
- ``--finish`` intersects local history with ``origin``: it pins the newest
  commit present both locally and upstream in ``manifest.yaml`` (seeding
  ``dl/`` first), and exports any unpushed commits per modified layer as
  patches.
"""

import contextlib
from dataclasses import dataclass
import json
import logging
import os
import re
import shutil
import subprocess
import sys
import tempfile
from typing import Any, Callable

from .manifest import get_component, invalidate_manifest_cache, load_manifest
from .patch_tree import patch_files
from .utils import hashed_dir, update_symlink

logger = logging.getLogger("ove")

_BASE_TAG = "ove-base"
_GLOBAL_BRANCH = "ove/global"
_BOARD_BRANCH_PREFIX = "ove/board/"
_APP_BRANCH_PREFIX = "ove/app/"
_EMPTY_TREE_SHA = "4b825dc642cb6eb9a060e54bf8d69288fbee4904"


@dataclass(frozen=True)
class DevSpec:
    """Component descriptor for the shared dev-tree workflow."""

    name: str
    display_name: str
    manifest_path: tuple[str, ...]
    dl_prefix: str
    repo_subdir: str | None = None
    board_patch_subpath: tuple[str, ...] = ()
    app_patch_subpath: tuple[str, ...] = ()
    ws_matches: Callable[[Any], bool] | None = None
    tag_pattern: str = r"v\d+(?:\.\d+)*"
    cli_cmd: str | None = None
    init_dev: Callable[[str, str, str | None, str], None] | None = None
    on_reuse_dev: Callable[[str], None] | None = None
    pre_finish_check: Callable[[str], None] | None = None
    seed_pinned: Callable[[str, str, str, str, str, str | None], str] | None = None
    modify_note: str | None = None
    reset_extra_kept: Callable[[str], list[str]] | None = None


@dataclass(frozen=True)
class PatchStack:
    """One layered patch branch inside an editable dev repository."""

    branch: str
    parent: str | None
    patch_dir: str


def all_dev_specs():
    """Return all registered DevSpec descriptors in canonical order."""
    from . import buildroot, lxp, nuttx, zephyr

    return (
        zephyr.SPEC,
        nuttx.KERNEL_SPEC,
        nuttx.APPS_SPEC,
        lxp.SPEC,
        buildroot.SPEC,
    )


# ---------------------------------------------------------------------------
# Paths & state
# ---------------------------------------------------------------------------


def cli_cmd(spec: DevSpec):
    """CLI command prefix for *spec* (e.g. ``ove nuttx --apps``)."""
    return spec.cli_cmd or f"ove {spec.name}"


def switch_path(ove_dir, spec: DevSpec):
    """The switch file that enables dev mode for *spec*."""
    return os.path.join(ove_dir, "output", f"{spec.name}-dev", ".ove-dev")


def is_dev_mode(ove_dir, spec: DevSpec):
    """Whether dev mode is enabled for *spec* in *ove_dir*."""
    return os.path.isfile(switch_path(ove_dir, spec))


def dev_root(ove_dir, spec: DevSpec):
    """The editable workspace/clone root (``output/dev/<name>``)."""
    return os.path.join(ove_dir, "output", "dev", spec.name)


def dev_repo(ove_dir, spec: DevSpec):
    """The editable git repository path for *spec*."""
    root = dev_root(ove_dir, spec)
    return os.path.join(root, spec.repo_subdir) if spec.repo_subdir else root


def state_path(ove_dir, spec: DevSpec):
    """Persistent branch/base state file outside the git clone."""
    return os.path.join(ove_dir, "output", "dev", f".{spec.name}-state.json")


def pinned_root(ove_dir, spec: DevSpec, manifest=None, *, dl_dir=None):
    """Return the pinned ``dl/<dl_prefix>-<hash>`` directory (or unhashed fallback)."""
    if manifest is None:
        try:
            manifest = load_manifest(ove_dir)
        except FileNotFoundError:
            manifest = None
    pin = get_component(manifest, *spec.manifest_path, "version") if manifest else None
    base_dl = dl_dir or os.path.join(ove_dir, "dl")
    if pin:
        return hashed_dir(base_dl, spec.dl_prefix, pin)[0]
    return os.path.join(base_dl, spec.dl_prefix)


def pinned_repo(ove_dir, spec: DevSpec, manifest=None, *, dl_dir=None):
    """Return the pinned git repository directory for *spec*."""
    root = pinned_root(ove_dir, spec, manifest=manifest, dl_dir=dl_dir)
    return os.path.join(root, spec.repo_subdir) if spec.repo_subdir else root


def active_repo(ove_dir, spec: DevSpec, manifest=None):
    """Return the active source repo (dev repo in dev mode, else pinned repo)."""
    if is_dev_mode(ove_dir, spec):
        return dev_repo(ove_dir, spec)
    return pinned_repo(ove_dir, spec, manifest=manifest)


def require_repo(ove_dir, spec: DevSpec, manifest=None, *, quiet=False):
    """Resolve and verify the active repository directory exists, or exit 1."""
    dev = is_dev_mode(ove_dir, spec)
    src = active_repo(ove_dir, spec, manifest=manifest)
    if not os.path.isdir(src):
        hint = (f"run '{cli_cmd(spec)} --modify' (or --reset)" if dev
                else "run 'ove download'")
        logger.error(f"{src} not found: {hint}")
        sys.exit(1)
    if dev and not quiet:
        logger.info(f"{spec.display_name} dev mode: building from {src}")
    return src


# ---------------------------------------------------------------------------
# Patch layers & stack discovery
# ---------------------------------------------------------------------------


def _global_patch_dir(ove_dir, spec: DevSpec):
    return os.path.join(ove_dir, "config", "patches", spec.name)


def board_patch_dir(board_dir, spec: DevSpec):
    """Return the board-level patch directory for *spec*, or None."""
    if board_dir and spec.board_patch_subpath:
        return os.path.join(board_dir, *spec.board_patch_subpath)
    return None


def app_patch_dir(app_dir, spec: DevSpec):
    """Return the app-level patch directory for *spec*, or None."""
    if app_dir and spec.app_patch_subpath:
        return os.path.join(app_dir, *spec.app_patch_subpath)
    return None


def patch_layers_for(ove_dir, spec: DevSpec, board_name=None, board_dir=None,
                     app_dir=None):
    """Return ordered ``[(label, path), ...]`` patch directories for *spec*."""
    layers = [("global patch", _global_patch_dir(ove_dir, spec))]
    bdir = board_patch_dir(board_dir, spec)
    if bdir:
        layers.append(("board patch", bdir))
    adir = app_patch_dir(app_dir, spec)
    if adir:
        layers.append(("app patch", adir))
    return layers


def has_patches(ove_dir, spec: DevSpec, board_name=None, board_dir=None,
                app_dir=None):
    """Return True if any patch layer for *spec* contains ``*.patch`` files."""
    return any(
        patch_files(pdir)
        for _, pdir in patch_layers_for(ove_dir, spec, board_name=board_name,
                                        board_dir=board_dir, app_dir=app_dir)
    )


def _app_slug(ove_dir, app_dir):
    """Stable git-branch-safe slug for *app_dir*."""
    apps_root = os.path.realpath(os.path.join(ove_dir, "apps"))
    real_app = os.path.realpath(app_dir)
    if real_app.startswith(apps_root + os.sep):
        raw = os.path.relpath(real_app, apps_root).replace(os.sep, "-")
    else:
        raw = os.path.basename(real_app) or "app"
    slug = re.sub(r"[^A-Za-z0-9._-]+", "-", raw)
    slug = re.sub(r"\.{2,}", "-", slug).strip("-.")
    while slug.endswith(".lock"):
        slug = slug[:-len(".lock")].strip("-.")
    return slug or "app"


def workspace_stack(ove_dir, spec: DevSpec, board_name=None, board_dir=None,
                    app_dir=None):
    """Return the PatchStack corresponding to a workspace's patch layers."""
    global_dir = _global_patch_dir(ove_dir, spec)
    board_patches = board_patch_dir(board_dir, spec) if board_name and board_dir else None
    has_board = bool(board_patches and patch_files(board_patches))
    app_patches = app_patch_dir(app_dir, spec)
    has_app = bool(app_patches and patch_files(app_patches))

    if has_app:
        slug = _app_slug(ove_dir, app_dir)
        parent = f"{_BOARD_BRANCH_PREFIX}{board_name}" if has_board else _GLOBAL_BRANCH
        scope = board_name if has_board else "global"
        branch = f"{_APP_BRANCH_PREFIX}{scope}/{slug}"
        return PatchStack(branch=branch, parent=parent, patch_dir=app_patches)
    if has_board:
        return PatchStack(branch=f"{_BOARD_BRANCH_PREFIX}{board_name}",
                          parent=_GLOBAL_BRANCH, patch_dir=board_patches)
    return PatchStack(branch=_GLOBAL_BRANCH, parent=None, patch_dir=global_dir)


def discover_stacks(ove_dir, spec: DevSpec, *, board_name=None, board_dir=None,
                    app_dir=None):
    """Return global + patched board stacks plus the active workspace's stack."""
    global_dir = _global_patch_dir(ove_dir, spec)
    stacks = [PatchStack(branch=_GLOBAL_BRANCH, parent=None, patch_dir=global_dir)]
    seen = {_GLOBAL_BRANCH}

    boards_root = os.path.join(ove_dir, "boards")
    if spec.board_patch_subpath and os.path.isdir(boards_root):
        for name in sorted(os.listdir(boards_root)):
            pdir = os.path.join(boards_root, name, *spec.board_patch_subpath)
            if patch_files(pdir):
                branch = f"{_BOARD_BRANCH_PREFIX}{name}"
                stacks.append(PatchStack(branch=branch, parent=_GLOBAL_BRANCH,
                                         patch_dir=pdir))
                seen.add(branch)

    if board_name or app_dir:
        active = workspace_stack(ove_dir, spec, board_name, board_dir, app_dir)
        if active.parent and active.parent not in seen and board_name and board_dir:
            bp = board_patch_dir(board_dir, spec)
            if bp:
                stacks.append(PatchStack(branch=active.parent, parent=_GLOBAL_BRANCH,
                                         patch_dir=bp))
                seen.add(active.parent)
        if active.branch not in seen:
            stacks.append(active)
            seen.add(active.branch)

    return stacks


def _active_ws_context(ws, spec: DevSpec):
    """Return ``(board_name, board_dir, app_dir)`` when *ws* selects *spec*."""
    cfg_path = getattr(ws, "config_path", None)
    if cfg_path and os.path.isfile(cfg_path):
        try:
            if spec.ws_matches is None or spec.ws_matches(ws):
                return ws.board_name, ws.board_dir, ws.app_dir
        except Exception:
            pass
    return None, None, None


def _active_ws_stack(ws, spec: DevSpec):
    """Stack for the active .config if it matches *spec*, else ``ove/global``."""
    board_name, board_dir, app_dir = _active_ws_context(ws, spec)
    if board_name or app_dir:
        return workspace_stack(ws.ove_dir, spec, board_name, board_dir, app_dir)
    return PatchStack(
        branch=_GLOBAL_BRANCH,
        parent=None,
        patch_dir=_global_patch_dir(ws.ove_dir, spec),
    )


def _stack_chain(ove_dir, spec: DevSpec, stack: PatchStack, *, board_dir=None):
    """Return ``[root_stack, ..., stack]`` in ancestor-first creation order."""
    chain = [stack]
    cur = stack
    while cur.parent:
        if cur.parent == _GLOBAL_BRANCH:
            cur = PatchStack(
                branch=_GLOBAL_BRANCH,
                parent=None,
                patch_dir=_global_patch_dir(ove_dir, spec),
            )
        elif cur.parent.startswith(_BOARD_BRANCH_PREFIX):
            bname = cur.parent[len(_BOARD_BRANCH_PREFIX):]
            bdir = board_dir if board_dir else os.path.join(ove_dir, "boards", bname)
            cur = PatchStack(
                branch=cur.parent,
                parent=_GLOBAL_BRANCH,
                patch_dir=board_patch_dir(bdir, spec) or "",
            )
        else:
            break
        chain.append(cur)
    chain.reverse()
    return chain


# ---------------------------------------------------------------------------
# Git helpers
# ---------------------------------------------------------------------------


def _git(repo, *args, check=True):
    run = subprocess.run(["git", "-C", repo, *args], capture_output=True)
    if check and run.returncode:
        logger.error(f"git {' '.join(args)} failed in {repo}:\n"
                     f"{run.stderr.decode(errors='replace')}")
        sys.exit(1)
    return run


def _git_out(repo, *args):
    return _git(repo, *args).stdout.decode(errors="replace").strip()


def _repo_meta(ove_dir, spec: DevSpec):
    """Return ``(url, branch, pin)`` for *spec* from ``manifest.yaml``."""
    manifest = load_manifest(ove_dir)
    url = get_component(manifest, *spec.manifest_path, "url")
    branch = get_component(manifest, *spec.manifest_path, "branch")
    pin = get_component(manifest, *spec.manifest_path, "version")
    if not url or not pin:
        dotted = ".".join(spec.manifest_path)
        logger.error(f"{dotted} url/version missing from manifest.yaml")
        sys.exit(1)
    return url, branch, pin


def _verify_git_repo(repo):
    """Exit unless *repo* is a git repository of its own."""
    top = subprocess.run(["git", "-C", repo, "rev-parse", "--show-toplevel"],
                         capture_output=True, text=True).stdout.strip()
    if top != os.path.realpath(repo):
        logger.error(f"{repo} is not a git clone; move it away and rerun")
        sys.exit(1)


def _current_branch(repo):
    res = _git(repo, "symbolic-ref", "--short", "-q", "HEAD", check=False)
    if res.returncode != 0:
        return None
    return res.stdout.decode(errors="replace").strip() or None


def _dirty_files(repo):
    out = _git(repo, "--no-optional-locks", "status", "-z", "--porcelain",
               "--no-renames", "--untracked-files=all").stdout
    return sorted(os.fsdecode(entry[3:])
                  for entry in filter(None, out.split(b"\0")))


def _branch_exists(repo, branch):
    return _git(repo, "show-ref", "--verify", "--quiet",
                f"refs/heads/{branch}", check=False).returncode == 0


def _is_ancestor(repo, ancestor, descendant):
    return _git(repo, "merge-base", "--is-ancestor", ancestor, descendant,
                check=False).returncode == 0


def _commit_exists(repo, rev):
    return _git(repo, "cat-file", "-e", f"{rev}^{{commit}}",
                check=False).returncode == 0


def _list_ove_branches(repo):
    res = _git(repo, "for-each-ref", "--format=%(refname:lstrip=2)",
               "refs/heads/ove/", check=False)
    if res.returncode != 0:
        return []
    return [line for line in res.stdout.decode(errors="replace").splitlines() if line]


def _git_user_config_args(repo):
    """Provide fallback author/committer identity only when git has none."""
    args = ["-c", "commit.gpgsign=false"]
    name = _git(repo, "config", "user.name", check=False)
    if name.returncode != 0 or not name.stdout.decode(errors="replace").strip():
        args += ["-c", "user.name=oveRTOS"]
    email = _git(repo, "config", "user.email", check=False)
    if email.returncode != 0 or not email.stdout.decode(errors="replace").strip():
        args += ["-c", "user.email=overtos@local"]
    return args


def _parse_patch_message(patch_path):
    """Extract a commit message from a patch file, or derive one from its name."""
    with open(patch_path, encoding="utf-8", errors="replace") as f:
        lines = f.read().splitlines()

    preamble = []
    for line in lines:
        if line.startswith(("diff --git ", "--- ", "Index: ")):
            break
        preamble.append(line)

    subject_idx = None
    for idx, line in enumerate(preamble):
        if line.startswith("Subject:"):
            subject_idx = idx
            break

    if subject_idx is not None:
        subj = preamble[subject_idx][len("Subject:"):].strip()
        j = subject_idx + 1
        while j < len(preamble) and preamble[j].startswith((" ", "\t")):
            subj += " " + preamble[j].strip()
            j += 1
        subj = re.sub(r"^\[PATCH[^\]]*\]\s*", "", subj).strip()
        body_lines = []
        skip_headers = ("From:", "Date:", "Message-Id:", "MIME-Version:",
                        "Content-Type:", "Content-Transfer-Encoding:")
        for line in preamble[j:]:
            if line.strip() == "---":
                break
            if not body_lines and (not line.strip() or line.startswith(skip_headers)):
                continue
            body_lines.append(line)
        while body_lines and not body_lines[-1].strip():
            body_lines.pop()
        if subj:
            return subj + ("\n\n" + "\n".join(body_lines) if body_lines else "")

    prose = "\n".join(preamble).strip()
    if prose:
        return prose

    stem = os.path.splitext(os.path.basename(patch_path))[0]
    cleaned = re.sub(r"^\d+[-_]*", "", stem).replace("-", " ").replace("_", " ").strip()
    return cleaned or stem


def _apply_patch_commit(repo, patch_path):
    """Apply *patch_path* to *repo* and commit it."""
    _git(repo, "apply", "--index", patch_path)
    msg = _parse_patch_message(patch_path)
    _git(repo, *_git_user_config_args(repo), "commit", "--no-verify", "-q", "-m", msg)


def _rm_path(path):
    """Remove a file, symlink, or directory tree if it exists."""
    if os.path.islink(path) or os.path.isfile(path):
        os.unlink(path)
    elif os.path.isdir(path):
        shutil.rmtree(path)


def _rel_patch_dir(ove_dir, patch_dir):
    """Return *patch_dir* relative to *ove_dir* when inside it, else absolute."""
    abs_pdir = os.path.abspath(patch_dir)
    abs_ove = os.path.abspath(ove_dir)
    if abs_pdir.startswith(abs_ove + os.sep):
        return os.path.relpath(abs_pdir, abs_ove)
    return abs_pdir


def _write_atomic(path, content):
    """Atomically write *content* to *path* via a unique temp file."""
    parent = os.path.dirname(os.path.abspath(path))
    os.makedirs(parent, exist_ok=True)
    tmp = None
    try:
        with tempfile.NamedTemporaryFile(
            mode="w", encoding="utf-8", dir=parent,
            prefix=f".{os.path.basename(path)}.", suffix=".tmp",
            delete=False,
        ) as f:
            tmp = f.name
            f.write(content)
        if os.path.exists(path):
            shutil.copymode(path, tmp)
        os.replace(tmp, path)
    except BaseException:
        if tmp and os.path.exists(tmp):
            with contextlib.suppress(OSError):
                os.unlink(tmp)
        raise


def _load_state(ove_dir, spec: DevSpec):
    path = state_path(ove_dir, spec)
    if not os.path.isfile(path):
        return None
    try:
        with open(path, encoding="utf-8") as f:
            data = json.load(f)
    except (OSError, ValueError):
        return None
    if not isinstance(data, dict):
        return None
    base = data.get("base_commit")
    if base is not None and not isinstance(base, str):
        return None
    branches = data.get("branches")
    if not isinstance(branches, dict):
        return None
    for k, v in branches.items():
        if not isinstance(k, str) or not isinstance(v, dict):
            return None
        if not isinstance(v.get("patch_dir"), str) or not v["patch_dir"]:
            return None
        if v.get("initial_tip") is not None and not isinstance(v.get("initial_tip"), str):
            return None
        if v.get("parent") is not None and not isinstance(v.get("parent"), str):
            return None
    return data


def _save_state(ove_dir, spec: DevSpec, state):
    path = state_path(ove_dir, spec)
    _write_atomic(path, json.dumps(state, indent=2, sort_keys=True) + "\n")


# ---------------------------------------------------------------------------
# Default init / seed hooks
# ---------------------------------------------------------------------------


def _default_init_dev(ove_dir, spec: DevSpec, url, branch, pin):
    """Clone *url* into ``output/dev/<name>`` at *pin* with SSH push URL."""
    root = dev_root(ove_dir, spec)
    part = root + ".part"
    _rm_path(part)
    try:
        os.makedirs(os.path.dirname(root), exist_ok=True)
    except OSError as exc:
        logger.error(f"Cannot create {os.path.dirname(root)}: {exc}")
        sys.exit(1)

    try:
        clone_cmd = ["git", "clone", "--no-checkout"]
        if branch:
            clone_cmd += ["--branch", branch]
        clone_cmd += [url, part]
        run = subprocess.run(clone_cmd, text=True)
        if run.returncode != 0:
            logger.error(f"git clone {url} failed")
            sys.exit(1)

        if not _commit_exists(part, pin):
            _git(part, "fetch", "-q", "origin", pin)

        ssh = re.sub(r"^https://([^/]+)/", r"git@\1:", url)
        if ssh != url:
            _git(part, "remote", "set-url", "--push", "origin", ssh)

        os.rename(part, root)
    except BaseException:
        _rm_path(part)
        raise


def _default_seed_pinned(ove_dir, dl_dir, root, new_pin, upstream_sha,
                         old_pin_sha, spec: DevSpec):
    """Fetch *upstream_sha* from *root* into ``dl/<dl_prefix>-<hash>``."""
    from .download import git_fetch_commit

    repo = os.path.join(root, spec.repo_subdir) if spec.repo_subdir else root
    dest, link, _ = hashed_dir(dl_dir, spec.dl_prefix, new_pin)
    os.makedirs(dl_dir, exist_ok=True)
    if not git_fetch_commit(repo, upstream_sha, dest, spec.name):
        sys.exit(1)
    update_symlink(link, dest)
    return dest


# ---------------------------------------------------------------------------
# Branch creation, switching, modify, reset
# ---------------------------------------------------------------------------


def _create_stack_branch(ove_dir, repo, stack: PatchStack, base_sha, state):
    """Create *stack.branch* from its parent (or *base_sha*) and apply its patches."""
    prev = _current_branch(repo)
    prev_head = _git_out(repo, "rev-parse", "HEAD")
    start = stack.parent if stack.parent else base_sha
    _git(repo, "checkout", "-q", "--detach", start)
    try:
        for patch in patch_files(stack.patch_dir):
            _apply_patch_commit(repo, patch)
        _git(repo, "checkout", "-q", "-B", stack.branch)
    except BaseException:
        _git(repo, "reset", "--hard", "-q", check=False)
        if prev and _branch_exists(repo, prev):
            _git(repo, "checkout", "-q", "-f", prev, check=False)
        elif prev_head and _commit_exists(repo, prev_head):
            _git(repo, "checkout", "-q", "-f", "--detach", prev_head, check=False)
        raise
    tip = _git_out(repo, "rev-parse", "HEAD")
    state["branches"][stack.branch] = {
        "initial_tip": tip,
        "patch_dir": _rel_patch_dir(ove_dir, stack.patch_dir),
        "parent": stack.parent,
    }


def _populate_branches(ove_dir, spec: DevSpec, repo, base_sha, stacks):
    """Create ``ove-base`` tag and all patch-stack branches up front."""
    _git(repo, "checkout", "-q", "--detach", base_sha)
    wanted = {s.branch for s in stacks}
    for b in _list_ove_branches(repo):
        if b not in wanted:
            _git(repo, "branch", "-D", b)
    _git(repo, "tag", "-f", _BASE_TAG, base_sha)
    state = {"base_commit": base_sha, "branches": {}}
    for stack in stacks:
        _create_stack_branch(ove_dir, repo, stack, base_sha, state)
        _save_state(ove_dir, spec, state)
    return state


def _commits_leaving(repo, cur_branch, state):
    """Return oneline summaries of user commits on *cur_branch* being left behind."""
    head = _git_out(repo, "rev-parse", "HEAD")
    branches = (state or {}).get("branches", {})
    base_commit = (state or {}).get("base_commit")

    if cur_branch and cur_branch in branches:
        info = branches[cur_branch]
        init_tip = info.get("initial_tip")
        if init_tip and head == init_tip:
            return []
        if init_tip and _commit_exists(repo, init_tip) and _is_ancestor(repo, init_tip, head):
            out = _git_out(repo, "log", "--oneline", f"{init_tip}..HEAD")
            return out.splitlines() if out else []
        parent = info.get("parent")
        ref = parent if (parent and _branch_exists(repo, parent)) else base_commit
        if ref and _commit_exists(repo, ref):
            out = _git_out(repo, "log", "--oneline", f"{ref}..HEAD")
            return out.splitlines() if out else []
        return [_git_out(repo, "log", "-1", "--oneline", "HEAD")]

    if base_commit and _commit_exists(repo, base_commit):
        if head == base_commit:
            return []
        out = _git_out(repo, "log", "--oneline", f"{base_commit}..HEAD")
        if out:
            return out.splitlines()
    return [_git_out(repo, "log", "-1", "--oneline", "HEAD")]


def _switch_to_stack(ove_dir, spec: DevSpec, repo, target_stack: PatchStack,
                     state, *, board_dir=None):
    """Switch *repo* to *target_stack.branch*, failing fast if dirty."""
    cur = _current_branch(repo)
    if cur == target_stack.branch:
        return

    dirty = _dirty_files(repo)
    if dirty:
        shown = ", ".join(dirty[:5])
        more = f" and {len(dirty) - 5} more" if len(dirty) > 5 else ""
        from_label = cur or "detached HEAD"
        logger.error(
            f"Cannot switch {spec.display_name} dev branch from '{from_label}' to "
            f"'{target_stack.branch}': {repo} has uncommitted changes "
            f"({shown}{more}). Commit, stash ('git -C {repo} stash -u'), "
            "or discard them first.")
        sys.exit(1)

    leaving = _commits_leaving(repo, cur, state)
    if leaving:
        from_label = cur or "detached HEAD"
        logger.warning(
            f"Switching {spec.display_name} dev branch '{from_label}' -> "
            f"'{target_stack.branch}'; leaving {len(leaving)} committed "
            f"change(s) on '{from_label}':")
        for line in leaving[:10]:
            logger.warning(f"  {line}")
        if len(leaving) > 10:
            logger.warning(f"  ... and {len(leaving) - 10} more")

    if not _branch_exists(repo, target_stack.branch):
        base_sha = (state or {}).get("base_commit")
        if not base_sha or not _commit_exists(repo, base_sha):
            if _commit_exists(repo, _BASE_TAG):
                base_sha = _git_out(repo, "rev-parse", f"{_BASE_TAG}^{{commit}}")
            else:
                base_sha = _git_out(repo, "rev-parse", "HEAD")
        if state is None:
            state = {"base_commit": base_sha, "branches": {}}
        for s in _stack_chain(ove_dir, spec, target_stack, board_dir=board_dir):
            if not _branch_exists(repo, s.branch):
                _create_stack_branch(ove_dir, repo, s, base_sha, state)
                _save_state(ove_dir, spec, state)
        if _current_branch(repo) != target_stack.branch:
            _git(repo, "checkout", "-q", target_stack.branch)
    else:
        _git(repo, "checkout", "-q", target_stack.branch)

    logger.info(
        f"{spec.display_name} dev mode: switched branch "
        f"'{cur or 'detached HEAD'}' -> '{target_stack.branch}'")


def ensure_dev_branch(ws, spec: DevSpec, *, quiet=False):
    """Ensure ``output/dev/<name>`` is on the ``ove/*`` branch matching *ws*."""
    repo = dev_repo(ws.ove_dir, spec)
    if not os.path.isdir(repo):
        logger.error(
            f"{repo} not found: run '{cli_cmd(spec)} --modify' (or --reset)")
        sys.exit(1)
    if not quiet:
        logger.info(f"{spec.display_name} dev mode: building from {repo}")
    # Only auto-switch when repo is its own git clone (never walk up to oveRTOS).
    if not os.path.exists(os.path.join(repo, ".git")):
        return repo
    cur = _current_branch(repo)
    if not cur or not cur.startswith("ove/"):
        if not quiet:
            label = f"branch '{cur}'" if cur else "detached HEAD"
            logger.info(
                f"{spec.display_name} dev mode: staying on {label} "
                "(not auto-switching to an ove/* branch)")
        return repo
    board_name = getattr(ws, "board_name", None)
    board_dir = getattr(ws, "board_dir", None)
    app_dir = getattr(ws, "app_dir", None)
    target = workspace_stack(ws.ove_dir, spec, board_name, board_dir, app_dir)
    state = _load_state(ws.ove_dir, spec)
    _switch_to_stack(ws.ove_dir, spec, repo, target, state, board_dir=board_dir)
    return repo


def modify(ws, spec: DevSpec):
    """Prepare ``output/dev/<name>/`` with layered patch branches and enable dev mode."""
    url, branch, pin = _repo_meta(ws.ove_dir, spec)
    root = dev_root(ws.ove_dir, spec)
    repo = dev_repo(ws.ove_dir, spec)
    active_board, active_board_dir, active_app_dir = _active_ws_context(ws, spec)
    target = _active_ws_stack(ws, spec)
    stacks = discover_stacks(ws.ove_dir, spec, board_name=active_board,
                             board_dir=active_board_dir, app_dir=active_app_dir)

    if os.path.lexists(root):
        if spec.repo_subdir:
            if not os.path.isdir(repo):
                logger.error(
                    f"{root} exists without a {spec.repo_subdir}/ git clone; "
                    "move it away and rerun")
                sys.exit(1)
        elif not os.path.isdir(root):
            logger.error(
                f"{root} exists and is not a git clone; move it away and rerun")
            sys.exit(1)
        _verify_git_repo(repo)
        push = _git_out(repo, "remote", "get-url", "--push", "origin")
        if spec.on_reuse_dev:
            spec.on_reuse_dev(ws.ove_dir)
        state = _load_state(ws.ove_dir, spec)
        pin_present = _commit_exists(repo, pin)
        if not pin_present:
            logger.warning(f"{repo} does not contain the manifest pin {pin}")
        elif state is not None:
            pin_sha = _git_out(repo, "rev-parse", f"{pin}^{{commit}}")
            if state.get("base_commit") and state["base_commit"] != pin_sha:
                logger.warning(
                    f"Manifest {spec.display_name} pin ({pin} -> {pin_sha[:8]}) "
                    f"differs from dev workspace base ({state['base_commit'][:8]}); "
                    f"rebase branches or recreate {root} if needed")
        need_save_reconstructed = False
        if state is None:
            base_sha = (
                _git_out(repo, "rev-parse", f"{_BASE_TAG}^{{commit}}")
                if _commit_exists(repo, _BASE_TAG)
                else _git_out(repo, "rev-parse", f"{pin}^{{commit}}")
                if pin_present
                else _git_out(repo, "rev-parse", "HEAD")
            )
            dirty = _dirty_files(repo)
            if not _branch_exists(repo, _GLOBAL_BRANCH):
                if dirty:
                    logger.error(
                        f"{repo} has uncommitted changes; commit or stash "
                        "before initializing ove/* branches")
                    sys.exit(1)
                state = _populate_branches(ws.ove_dir, spec, repo, base_sha, stacks)
            elif dirty and not _branch_exists(repo, target.branch):
                logger.error(
                    f"{repo} has uncommitted changes; commit or stash "
                    "before initializing ove/* branches")
                sys.exit(1)
            else:
                branches = {}
                for s in stacks:
                    if _branch_exists(repo, s.branch):
                        branches[s.branch] = {
                            "initial_tip": None,
                            "patch_dir": _rel_patch_dir(ws.ove_dir, s.patch_dir),
                            "parent": s.parent,
                        }
                state = {"base_commit": base_sha, "branches": branches}
                need_save_reconstructed = True
        _switch_to_stack(ws.ove_dir, spec, repo, target, state,
                         board_dir=active_board_dir)
        if need_save_reconstructed:
            _save_state(ws.ove_dir, spec, state)
    else:
        if spec.init_dev:
            spec.init_dev(ws.ove_dir, url, branch, pin)
        else:
            _default_init_dev(ws.ove_dir, spec, url, branch, pin)
        base_sha = _git_out(repo, "rev-parse", f"{pin}^{{commit}}")
        state = _populate_branches(ws.ove_dir, spec, repo, base_sha, stacks)
        _git(repo, "checkout", "-q", target.branch)
        push = _git_out(repo, "remote", "get-url", "--push", "origin")

    sw = switch_path(ws.ove_dir, spec)
    os.makedirs(os.path.dirname(sw), exist_ok=True)
    with open(sw, "w"):
        pass

    prepared = [s.branch for s in stacks if _branch_exists(repo, s.branch)]
    branch_list = ", ".join(prepared)
    if spec.repo_subdir:
        print(f"{spec.display_name} dev workspace: {root} "
              f"(repo: {repo}, push URL {push}).")
    else:
        print(f"{spec.display_name} dev copy: {repo} (push URL {push}).")
    print(f"Active branch: {target.branch} (prepared: {branch_list}).")
    if spec.modify_note:
        print(spec.modify_note)


def reset(ws, spec: DevSpec):
    """Switch dev mode off; ``output/dev/<name>/`` stays."""
    sw = switch_path(ws.ove_dir, spec)
    try:
        os.unlink(sw)
    except FileNotFoundError:
        print(f"{spec.display_name} dev mode is off.")
    with contextlib.suppress(OSError):
        os.rmdir(os.path.dirname(sw))
    candidates = [dev_root(ws.ove_dir, spec)]
    if spec.reset_extra_kept:
        candidates.extend(spec.reset_extra_kept(ws.ove_dir))
    kept = [d for d in candidates if os.path.isdir(d)]
    print(f"Building from pinned {spec.display_name}; "
          f"kept: {', '.join(kept) or 'nothing'}. "
          "Run 'ove build' to use the pinned revision.")


# ---------------------------------------------------------------------------
# Upstream intersection, manifest update, patch export, finish
# ---------------------------------------------------------------------------


def _query_upstream_refs(repo, branch, pin_sha, *,
                         tag_pattern=r"v\d+(?:\.\d+)*"):
    """Query remote origin once and return ``(existing_commits, tag_for_sha)``.

    Online: trusts only *pin_sha*, live FETCH_HEAD (if *branch* fetched), and
    live ``ls-remote --heads --tags origin`` commits present locally.
    Offline (only when ls-remote fails): falls back to local
    ``refs/remotes/origin/*`` tracking refs.
    """
    raw_candidates = {pin_sha}
    fetched_branch = False

    if branch:
        res = _git(repo, "fetch", "--no-tags", "-q", "origin", branch, check=False)
        if res.returncode == 0:
            fetched_branch = True
            fh = _git(repo, "rev-parse", "FETCH_HEAD", check=False)
            if fh.returncode == 0:
                sha = fh.stdout.decode().strip()
                if sha:
                    raw_candidates.add(sha)
        else:
            logger.warning(f"Could not fetch origin/{branch} (offline?); "
                           "using local refs for upstream check")

    ls = _git(repo, "ls-remote", "--heads", "--tags", "origin", check=False)
    tag_shas = {}
    if ls.returncode == 0:
        peeled_tags = {}
        raw_tags = {}
        for line in ls.stdout.decode(errors="replace").splitlines():
            parts = line.split("\t", 1)
            if len(parts) != 2:
                continue
            sha, ref = parts
            if ref.startswith("refs/heads/"):
                raw_candidates.add(sha)
            elif ref.startswith("refs/tags/"):
                if ref.endswith("^{}"):
                    tag = ref[len("refs/tags/"):-3]
                    peeled_tags[tag] = sha
                else:
                    tag = ref[len("refs/tags/"):]
                    raw_tags[tag] = sha

        def _tag_sort_key(tag):
            return (0 if re.fullmatch(tag_pattern, tag) else 1, len(tag), tag)

        for tag in sorted(peeled_tags, key=_tag_sort_key):
            sha = peeled_tags[tag]
            raw_candidates.add(sha)
            tag_shas.setdefault(sha, tag)
        for tag in sorted(raw_tags, key=_tag_sort_key):
            if tag in peeled_tags:
                continue
            sha = raw_tags[tag]
            raw_candidates.add(sha)
            tag_shas.setdefault(sha, tag)
    else:
        logger.warning("Could not query remote origin (offline?); "
                       "using local refs for upstream check")
        refs = _git(repo, "for-each-ref", "--format=%(refname) %(objectname)",
                    "refs/remotes/origin/", check=False)
        if refs.returncode == 0:
            for line in refs.stdout.decode(errors="replace").splitlines():
                parts = line.split(" ", 1)
                if len(parts) != 2:
                    continue
                ref, sha = parts
                if ref.endswith("/HEAD"):
                    continue
                if fetched_branch and ref == f"refs/remotes/origin/{branch}":
                    continue
                raw_candidates.add(sha)

    existing = set()
    if raw_candidates:
        stdin_data = "".join(
            f"{sha}^{{commit}}\n" for sha in sorted(raw_candidates)
        ).encode()
        res = subprocess.run(
            ["git", "-C", repo, "cat-file", "--batch-check=%(objecttype) %(objectname)"],
            input=stdin_data, capture_output=True,
        )
        if res.returncode == 0:
            for line in res.stdout.decode(errors="replace").splitlines():
                parts = line.split(" ", 1)
                if len(parts) == 2 and parts[0] == "commit":
                    existing.add(parts[1])
    existing.add(pin_sha)
    tag_for_sha = {sha: tag for sha, tag in tag_shas.items() if sha in existing}
    return existing, tag_for_sha


def _find_upstream_base(repo, tip_ref, branch, pin, pin_sha, upstream_refs=None,
                        *, tag_pattern=r"v\d+(?:\.\d+)*"):
    """Find the newest commit on *tip_ref* that also exists in remote origin.

    Returns ``(commit_sha, pin_value)`` where ``pin_value`` keeps *pin* if
    unchanged, uses a confirmed upstream tag when no fork branch is configured,
    or falls back to the 40-char commit SHA.
    """
    if upstream_refs is None:
        candidates, tag_for_sha = _query_upstream_refs(
            repo, branch, pin_sha, tag_pattern=tag_pattern)
    else:
        candidates, tag_for_sha = upstream_refs

    tip_sha = _git_out(repo, "rev-parse", f"{tip_ref}^{{commit}}")
    stdin_lines = [tip_sha, *(f"^{c}" for c in sorted(candidates))]
    res = subprocess.run(
        ["git", "-C", repo, "rev-list", "--boundary", "--stdin"],
        input=("\n".join(stdin_lines) + "\n").encode(),
        capture_output=True,
    )
    if res.returncode != 0:
        return pin_sha, pin

    lines = res.stdout.decode(errors="replace").splitlines()
    if not lines:
        best = tip_sha
    else:
        boundaries = [line[1:] for line in lines if line.startswith("-")]
        if not boundaries:
            return pin_sha, pin
        if len(boundaries) == 1:
            best = boundaries[0]
        else:
            indep = _git_out(repo, "merge-base", "--independent", *boundaries).splitlines()
            maximal = indep or boundaries
            if len(maximal) == 1:
                best = maximal[0]
            else:
                best = max(
                    maximal,
                    key=lambda s: int(_git_out(repo, "rev-list", "--count", s)),
                )

    if best == pin_sha:
        return best, pin
    if not branch and best in tag_for_sha:
        return best, tag_for_sha[best]
    return best, best


def _replace_manifest_version(manifest_path, key_path, old_pin, new_pin):
    """Return updated manifest.yaml text with *key_path*.version replaced."""
    with open(manifest_path, encoding="utf-8") as f:
        lines = f.readlines()

    stack = []
    replaced = 0
    out = []
    target = tuple(key_path)

    for line in lines:
        stripped = line.lstrip(" ")
        indent = len(line) - len(stripped)
        if stripped.strip() and not stripped.startswith("#"):
            while stack and stack[-1][0] >= indent:
                stack.pop()
            key_match = re.match(r"^([A-Za-z0-9_.-]+)\s*:", stripped)
            if key_match:
                key = key_match.group(1)
                current_path = tuple(k for _, k in stack)
                if key == "version" and current_path == target:
                    key_end = indent + key_match.end()
                    prefix = line[:key_end]
                    value = line[key_end:]
                    val_part, sep, comment = value.partition("#")
                    scalar = val_part.strip()
                    if (len(scalar) >= 2 and scalar[0] == scalar[-1]
                            and scalar[0] in ("'", '"')):
                        unquoted = scalar[1:-1]
                    else:
                        unquoted = scalar
                    if unquoted == old_pin:
                        val_part = val_part.replace(old_pin, new_pin, 1)
                        line = prefix + val_part + sep + comment
                        replaced += 1
                else:
                    stack.append((indent, key))
        out.append(line)

    if replaced != 1:
        dotted = ".".join((*target, "version"))
        logger.error(f"{manifest_path}: expected 1 {dotted} entry "
                     f"matching {old_pin!r}, found {replaced}")
        sys.exit(1)

    return "".join(out)


def _write_manifest(manifest_path, content):
    _write_atomic(manifest_path, content)


def _validate_linear_nonempty_range(repo, spec: DevSpec, branch, base_rev, tip_rev):
    """Fail fast if *base_rev..tip_rev* contains merge commits or empty commits."""
    merges = _git_out(repo, "rev-list", "--merges", f"{base_rev}..{tip_rev}").splitlines()
    if merges:
        logger.error(
            f"Branch '{branch}' contains merge commit(s) ({merges[0][:8]}) in "
            f"{base_rev[:8]}..{tip_rev[:8]}; rebase onto a linear history before "
            f"running '{cli_cmd(spec)} --finish'.")
        sys.exit(1)

    lines = _git_out(repo, "log", "--reverse", "--format=%H %T %P",
                     f"{base_rev}..{tip_rev}").splitlines()
    if not lines:
        return
    base_tree = _git_out(repo, "rev-parse", f"{base_rev}^{{tree}}")
    trees = {base_rev: base_tree}
    for line in lines:
        parts = line.split()
        c_sha, c_tree = parts[0], parts[1]
        p_sha = parts[2] if len(parts) >= 3 else None
        if p_sha:
            p_tree = trees.get(p_sha) or _git_out(repo, "rev-parse", f"{p_sha}^{{tree}}")
            if c_tree == p_tree:
                logger.error(
                    f"Branch '{branch}' contains empty commit {c_sha[:8]}; "
                    f"drop empty commits before running '{cli_cmd(spec)} --finish'.")
                sys.exit(1)
        elif c_tree == _EMPTY_TREE_SHA:
            logger.error(
                f"Branch '{branch}' contains empty commit {c_sha[:8]}; "
                f"drop empty commits before running '{cli_cmd(spec)} --finish'.")
            sys.exit(1)
        trees[c_sha] = c_tree


def _export_layer_patches(repo, base_rev, tip_rev, patch_dir):
    """Export commits in *base_rev..tip_rev* as ``*.patch`` files in *patch_dir*.

    Returns ``(written_names, removed_count)``.
    """
    commits = _git_out(repo, "rev-list", "--reverse", f"{base_rev}..{tip_rev}").splitlines()
    old_patches = patch_files(patch_dir)

    if not commits:
        for old in old_patches:
            os.unlink(old)
        if os.path.isdir(patch_dir):
            with contextlib.suppress(OSError):
                os.rmdir(patch_dir)
        return [], len(old_patches)

    with tempfile.TemporaryDirectory() as tmp:
        _git(repo, "-c", "diff.noprefix=false", "-c", "diff.mnemonicPrefix=false",
             "format-patch", "--binary", "--suffix=.patch",
             "--no-signature", "--no-stat",
             "--no-encode-email-headers", "--no-cover-letter", "-N",
             "-o", tmp, f"{base_rev}..{tip_rev}")
        generated = sorted(name for name in os.listdir(tmp) if name.endswith(".patch"))
        os.makedirs(patch_dir, exist_ok=True)
        for old in old_patches:
            os.unlink(old)
        for name in generated:
            shutil.copyfile(os.path.join(tmp, name), os.path.join(patch_dir, name))
        return generated, len(old_patches)


def _plan_layer_exports(ws, spec: DevSpec, repo, ordered, known_branches,
                        tips, orig_init_tips, upstream_sha, pin, pin_changed):
    """Build and validate the per-layer patch export plan before disk mutations."""
    export_plan = []
    for b in ordered:
        info = known_branches[b]
        tip = tips[b]
        init_tip = orig_init_tips[b]
        parent = info.get("parent")
        pdir = info["patch_dir"]
        if not os.path.isabs(pdir):
            pdir = os.path.join(ws.ove_dir, pdir)

        branch_modified = tip != init_tip
        if not branch_modified and not pin_changed:
            continue

        if parent is None:
            if _is_ancestor(repo, tip, upstream_sha):
                eff_base = tip
            elif _is_ancestor(repo, upstream_sha, tip):
                eff_base = upstream_sha
            else:
                logger.error(f"Branch '{b}' does not descend from upstream commit "
                             f"{upstream_sha[:8]}; rebase '{b}' first")
                sys.exit(1)
        else:
            if not branch_modified:
                if _is_ancestor(repo, tip, upstream_sha):
                    eff_base = tip
                else:
                    continue
            else:
                anc = parent
                seen_ancs = set()
                while anc is not None:
                    if anc in seen_ancs:
                        break
                    seen_ancs.add(anc)
                    if anc not in tips:
                        logger.error(
                            f"Branch '{b}' requires ancestor branch '{anc}', "
                            f"which is missing from {repo}. Restore or recreate "
                            f"'{anc}' before running '{cli_cmd(spec)} --finish'.")
                        sys.exit(1)
                    if not _is_ancestor(repo, tips[anc], tip):
                        logger.error(
                            f"Branch '{b}' diverged from ancestor layer '{anc}' "
                            f"(did you edit '{anc}' or rebase without updating "
                            f"'{b}'?). Rebase '{b}' onto '{anc}' first.")
                        sys.exit(1)
                    anc = (known_branches.get(anc) or {}).get("parent")
                if _is_ancestor(repo, tip, upstream_sha):
                    eff_base = tip
                elif not _is_ancestor(repo, upstream_sha, tip):
                    logger.error(
                        f"Branch '{b}' does not descend from upstream commit "
                        f"{upstream_sha[:8]}; rebase '{b}' first")
                    sys.exit(1)
                elif _is_ancestor(repo, tips[parent], upstream_sha):
                    eff_base = upstream_sha
                else:
                    eff_base = tips[parent]

        export_plan.append((b, eff_base, tip, pdir))

    if not pin_changed and not export_plan:
        logger.error(
            f"Nothing to finish: no upstream advance beyond {pin} and no "
            f"modified patch branches in {repo}; commit changes or run "
            f"'{cli_cmd(spec)} --reset'")
        sys.exit(1)

    seen_pdirs = {}
    for b, eff_base, tip, pdir in export_plan:
        canon = os.path.realpath(pdir)
        if canon in seen_pdirs:
            other = seen_pdirs[canon]
            logger.error(
                f"Branches '{other}' and '{b}' both target patch directory "
                f"'{pdir}'; finish or reset one branch at a time.")
            sys.exit(1)
        seen_pdirs[canon] = b
        _validate_linear_nonempty_range(repo, spec, b, eff_base, tip)

    return export_plan


def _execute_finish_plan(ws, spec: DevSpec, root, repo, export_plan,
                         known_branches, pin, pin_sha, new_pin,
                         upstream_sha, pin_changed):
    """Seed dl/, export planned layer patches, and update manifest.yaml."""
    # Render manifest update and seed dl/ BEFORE mutating patches or manifest.yaml.
    manifest_path = os.path.join(ws.ove_dir, "manifest.yaml")
    new_manifest_text = None
    if pin_changed:
        new_manifest_text = _replace_manifest_version(
            manifest_path, spec.manifest_path, pin, new_pin)
        if spec.seed_pinned:
            spec.seed_pinned(ws.ove_dir, ws.dl_dir, root, new_pin,
                             upstream_sha, pin_sha)
        else:
            _default_seed_pinned(ws.ove_dir, ws.dl_dir, root, new_pin,
                                 upstream_sha, pin_sha, spec)

    # Export patches now that dl/ seeding and manifest validation have succeeded.
    summaries = []
    updated_branches = set()
    exported_any = False
    for b, eff_base, tip, pdir in export_plan:
        written, removed = _export_layer_patches(repo, eff_base, tip, pdir)
        rel_pdir = _rel_patch_dir(ws.ove_dir, pdir)
        known_branches[b]["initial_tip"] = tip
        updated_branches.add(b)
        if written:
            exported_any = True
            summaries.append(f"  {b} -> {rel_pdir}/ ({len(written)} patch(es)): "
                             + ", ".join(written))
        elif removed:
            suffix = " now in upstream" if pin_changed else ""
            summaries.append(f"  {b} -> {rel_pdir}/ (removed {removed} patch(es){suffix})")

    if pin_changed:
        _write_manifest(manifest_path, new_manifest_text)
        invalidate_manifest_cache(ws.ove_dir)
        _git(repo, "tag", "-f", _BASE_TAG, upstream_sha)

    return summaries, updated_branches, exported_any


def _prune_stale_branches(ws, repo, cur, root_branch, ordered, known_branches,
                          tips, orig_init_tips, export_plan, updated_branches,
                          upstream_sha, pin_changed):
    """Remove untouched child branches invalidated by an upstream/parent move."""
    updated_pdirs = {os.path.realpath(pdir) for _, _, _, pdir in export_plan}
    stale_branches = set()
    for b in ordered:
        info = known_branches[b]
        parent = info.get("parent")
        if parent is None:
            continue
        if tips[b] != orig_init_tips[b]:
            continue
        pdir = info["patch_dir"]
        if not os.path.isabs(pdir):
            pdir = os.path.join(ws.ove_dir, pdir)
        if (pin_changed or parent in updated_branches
                or parent in stale_branches
                or os.path.realpath(pdir) in updated_pdirs):
            stale_branches.add(b)

    if cur in stale_branches:
        if root_branch not in stale_branches and _branch_exists(repo, root_branch):
            _git(repo, "checkout", "-q", root_branch)
            cur = root_branch
        else:
            _git(repo, "checkout", "-q", "--detach", upstream_sha)
            cur = None
    for b in reversed(ordered):
        if b in stale_branches:
            _git(repo, "branch", "-D", b)
            known_branches.pop(b, None)

    if (pin_changed and root_branch not in stale_branches
            and root_branch in tips and tips[root_branch] != upstream_sha
            and _is_ancestor(repo, tips[root_branch], upstream_sha)):
        if cur == root_branch:
            _git(repo, "merge", "--ff-only", "-q", upstream_sha)
        else:
            _git(repo, "branch", "-f", root_branch, upstream_sha)
        known_branches[root_branch]["initial_tip"] = upstream_sha

    return {b: info for b, info in known_branches.items() if _branch_exists(repo, b)}


def finish(ws, spec: DevSpec):
    """Pin latest upstream commit in manifest.yaml and export unpushed patches."""
    _url, branch, pin = _repo_meta(ws.ove_dir, spec)
    root = dev_root(ws.ove_dir, spec)
    repo = os.path.abspath(dev_repo(ws.ove_dir, spec))
    if not os.path.isdir(repo):
        logger.error(
            f"No {spec.display_name} dev copy in {repo}; "
            f"run '{cli_cmd(spec)} --modify'")
        sys.exit(1)
    _verify_git_repo(repo)

    cur = _current_branch(repo)
    if not cur:
        logger.error(f"{repo}: HEAD is detached (a bisect or rebase in progress?); "
                     "check out a branch first")
        sys.exit(1)

    dirty = _dirty_files(repo)
    if dirty:
        more = f" and {len(dirty) - 5} more" if len(dirty) > 5 else ""
        logger.error(f"{repo} has uncommitted changes ({', '.join(dirty[:5])}{more}); "
                     "commit or remove them first")
        sys.exit(1)

    if spec.pre_finish_check:
        spec.pre_finish_check(ws.ove_dir)

    if not _commit_exists(repo, pin):
        logger.error(f"{repo} does not have the pin {pin}; fetch it first: "
                     f"git -C {repo} fetch origin")
        sys.exit(1)
    pin_sha = _git_out(repo, "rev-parse", f"{pin}^{{commit}}")

    state = _load_state(ws.ove_dir, spec) or {"base_commit": pin_sha, "branches": {}}
    known_branches = {k: dict(v) for k, v in state.get("branches", {}).items()}
    active_board, active_board_dir, active_app_dir = _active_ws_context(ws, spec)
    for stack in discover_stacks(ws.ove_dir, spec, board_name=active_board,
                                 board_dir=active_board_dir, app_dir=active_app_dir):
        if stack.branch not in known_branches and _branch_exists(repo, stack.branch):
            known_branches[stack.branch] = {
                "initial_tip": None,
                "patch_dir": _rel_patch_dir(ws.ove_dir, stack.patch_dir),
                "parent": stack.parent,
            }

    if cur not in known_branches:
        logger.error(
            f"{repo}: active branch '{cur}' is not an ove/* patch branch "
            f"(known: {', '.join(sorted(known_branches)) or _GLOBAL_BRANCH}). "
            "Check out or merge into the target ove/* branch first.")
        sys.exit(1)

    # Order layers topologically: root first, then children.
    ordered = []
    remaining = [b for b in known_branches if _branch_exists(repo, b)]
    while remaining:
        progressed = False
        for b in list(remaining):
            parent = known_branches[b].get("parent")
            if parent is None or parent in ordered or parent not in remaining:
                ordered.append(b)
                remaining.remove(b)
                progressed = True
        if not progressed:
            ordered.extend(remaining)
            break

    root_branch = _GLOBAL_BRANCH if _GLOBAL_BRANCH in ordered else ordered[0]
    upstream_refs = _query_upstream_refs(
        repo, branch, pin_sha, tag_pattern=spec.tag_pattern)
    upstream_sha, new_pin = _find_upstream_base(
        repo, root_branch, branch, pin, pin_sha, upstream_refs=upstream_refs)
    if cur != root_branch:
        cur_up_sha, cur_new_pin = _find_upstream_base(
            repo, cur, branch, pin, pin_sha, upstream_refs=upstream_refs)
        if cur_up_sha != upstream_sha and _is_ancestor(repo, upstream_sha, cur_up_sha):
            upstream_sha, new_pin = cur_up_sha, cur_new_pin

    pin_changed = upstream_sha != pin_sha
    tips = {b: _git_out(repo, "rev-parse", b) for b in ordered}
    orig_init_tips = {b: known_branches[b].get("initial_tip") for b in ordered}

    export_plan = _plan_layer_exports(
        ws, spec, repo, ordered, known_branches, tips, orig_init_tips,
        upstream_sha, pin, pin_changed,
    )
    summaries, updated_branches, exported_any = _execute_finish_plan(
        ws, spec, root, repo, export_plan, known_branches,
        pin, pin_sha, new_pin, upstream_sha, pin_changed,
    )
    known_branches = _prune_stale_branches(
        ws, repo, cur, root_branch, ordered, known_branches, tips,
        orig_init_tips, export_plan, updated_branches, upstream_sha,
        pin_changed,
    )
    _save_state(ws.ove_dir, spec, {"base_commit": upstream_sha, "branches": known_branches})

    sw = switch_path(ws.ove_dir, spec)
    with contextlib.suppress(FileNotFoundError):
        os.unlink(sw)
    with contextlib.suppress(OSError):
        os.rmdir(os.path.dirname(sw))

    if pin_changed:
        print(f"Pinned {spec.display_name} {pin} -> {new_pin} ({upstream_sha[:8]}) "
              "in manifest.yaml.")
    if summaries:
        print(f"Exported {spec.display_name} patches:")
        print("\n".join(summaries))
    if exported_any and branch:
        print("Tip: to pin instead of exporting patches, push to origin first: "
              f"git -C {repo} push origin HEAD:{branch}")
    print(f"{spec.display_name} dev mode is off.")


def print_status(ws, spec: DevSpec, *, show_hint=True):
    """Print the active mode, path, pin, and dev branch status for *spec*."""
    dev = is_dev_mode(ws.ove_dir, spec)
    manifest = load_manifest(ws.ove_dir)
    pin = get_component(manifest, *spec.manifest_path, "version") or "(unpinned)"
    src = active_repo(ws.ove_dir, spec, manifest=manifest)
    mode = "dev" if dev else "pinned"
    print(f"{spec.display_name} mode: {mode}")
    print(f"  path: {src}")
    print(f"  pin:  {pin}")
    if dev and os.path.isdir(src) and os.path.exists(os.path.join(src, ".git")):
        cur = _current_branch(src) or "(detached HEAD)"
        dirty = _dirty_files(src)
        state_str = f" ({len(dirty)} uncommitted)" if dirty else " (clean)"
        print(f"  branch: {cur}{state_str}")
    if show_hint:
        print(f"Use '{cli_cmd(spec)} --modify', '--reset', or '--finish'.")
