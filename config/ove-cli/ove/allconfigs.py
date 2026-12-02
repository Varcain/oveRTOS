# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Build configuration matrices without changing the active workspace.

Supports generated board/RTOS app combinations and saved external-app
defconfigs. Each entry runs the standard configuration, download, generation
and build pipeline in its own workspace.
"""

import json
import logging
import os
import signal
import subprocess
import sys
import time

from . import venv
from .kconfig import parse_defconfig_name, workspace_path
from .workspace import WORKSPACE_DIR_ENV, Workspace

logger = logging.getLogger("ove")


class _TerminationRequested(Exception):
    """Turn SIGTERM into normal cleanup while a child build is running."""

    def __init__(self, signum):
        super().__init__(signum)
        self.signum = signum


def _discover_apps(ove_dir):
    """Return sorted list of (config_name, incompatible_boards, skip_reason)
    tuples discovered from app.yaml files.

    `incompatible_boards` is a list of board names as used in the spec
    (e.g. `["web"]`); empty when the app sets no such field. Used to
    skip board/rtos combos an app cannot satisfy (e.g. networking apps on
    the browser variant, which has no network peer).

    `skip_reason` is the app's `allconfigs_skip` string, or None. It keeps
    an app out of every matrix, for apps too costly to build there (e.g.
    one that can start a Buildroot build of the guest rootfs).
    """
    import yaml
    apps_dir = os.path.join(ove_dir, "apps")
    found = {}
    for root, _dirs, files in os.walk(apps_dir):
        if "app.yaml" not in files:
            continue
        path = os.path.join(root, "app.yaml")
        with open(path) as f:
            data = yaml.safe_load(f) or {}
        name = data.get("config_name")
        if not name:
            continue
        incompat = data.get("incompatible_boards") or []
        if not isinstance(incompat, list):
            incompat = []
        skip = data.get("allconfigs_skip")
        found[name] = (sorted(str(b) for b in incompat),
                       str(skip) if skip else None)
    return sorted((name, incompat, skip)
                  for name, (incompat, skip) in found.items())


def _discover_defconfigs(app_dir):
    """Return saved external-app defconfigs in deterministic order."""
    root = os.path.join(app_dir, "defconfigs")
    found = []
    for directory, _dirs, files in os.walk(root):
        found.extend(os.path.join(directory, name) for name in files
                     if name.endswith("_defconfig"))
    found.sort()

    seen = set()
    duplicates = set()
    for path in found:
        name = os.path.basename(path)
        parse_defconfig_name(name)
        if name in seen:
            duplicates.add(name)
        seen.add(name)
    if duplicates:
        raise ValueError(
            "duplicate defconfig filename(s): "
            + ", ".join(sorted(duplicates)))
    return found


def _stop_child(proc):
    """Terminate a command and every descendant in its process group."""
    if proc.poll() is not None:
        return
    try:
        os.killpg(proc.pid, signal.SIGTERM)
    except ProcessLookupError:
        proc.wait()
        return
    try:
        proc.wait(timeout=5)
        return
    except subprocess.TimeoutExpired:
        pass
    try:
        os.killpg(proc.pid, signal.SIGKILL)
    except ProcessLookupError:
        proc.wait()
        return
    proc.wait()


def _run_command(cmd, env, cwd):
    """Run one build stage without allowing descendants to outlive it."""
    proc = subprocess.Popen(cmd, env=env, cwd=cwd, start_new_session=True)
    try:
        return proc.wait()
    except BaseException:
        _stop_child(proc)
        raise


def _run_pipeline(ove_dir, ove_bin, setup_command, workspace_dir,
                  env_overrides=None):
    """Configure and build one workspace without selecting it globally."""
    start = time.time()
    env = os.environ.copy()
    env.pop(WORKSPACE_DIR_ENV, None)
    if env_overrides:
        env.update(env_overrides)

    if _run_command(setup_command, env, ove_dir) != 0:
        return False, time.time() - start

    env[WORKSPACE_DIR_ENV] = workspace_dir
    for command in ("download", "configure", "build"):
        if _run_command([ove_bin, command], env, ove_dir) != 0:
            return False, time.time() - start
    return True, time.time() - start


def _run_app(ove_dir, board, rtos, app, ove_bin):
    """Configure and build one isolated <board>.<rtos>.<app> workspace."""
    spec = f"{board}.{rtos}.{app}"
    workspace_dir = os.path.join(ove_dir, "output", board, rtos, app)
    setup = [ove_bin, "defconfig-fragments", spec, "--no-activate"]
    return _run_pipeline(ove_dir, ove_bin, setup, workspace_dir)


def _run_defconfig(ove_dir, app_dir, defconfig_path, ove_bin):
    """Configure and build one isolated external-app saved defconfig."""
    name, board, rtos, app = parse_defconfig_name(
        os.path.basename(defconfig_path))
    workspace_dir = workspace_path(
        ove_dir, board, rtos, app, ext_app_dir=app_dir)
    setup = [ove_bin, "defconfig", name, "--no-activate"]
    external_apps = [app_dir]
    external_apps.extend(
        path for path in os.environ.get(
            "OVE_EXTERNAL_APPS", "").split(os.pathsep)
        if path and os.path.realpath(path) != app_dir)
    return _run_pipeline(
        ove_dir, ove_bin, setup, workspace_dir,
        {"OVE_EXTERNAL_APPS": os.pathsep.join(external_apps)})


def _ove_bin(ws):
    """The venv's own ove, so child stages run this checkout's CLI."""
    ove_bin = venv.bin_path(ws.ove_dir, "ove")
    return ove_bin if os.path.isfile(ove_bin) else "ove"


def _canonical_board(ove_dir, name):
    """One spelling for a board in a spec or an incompatible_boards entry.

    A variant ('web') stays itself: it is a different target from its board.
    Any other name ('stm32f746', 'stm32f746g-discovery') becomes the board's
    directory name; a name no board has is kept as written.
    """
    from .kconfig import _find_board_dir, _find_board_variant

    variant_dir, _ = _find_board_variant(ove_dir, name)
    if variant_dir:
        return name
    board_dir = _find_board_dir(ove_dir, name)
    return os.path.basename(board_dir) if board_dir else name


def _incompatible(ove_dir, board, rtos, entries):
    """The incompatible_boards entry that rules out <board>.<rtos>, or None.

    Entries are a board ('web', skip on any rtos) or '<board>.<rtos>' (skip
    only that pair), in any spelling of the board.
    """
    target = _canonical_board(ove_dir, board)
    for entry in entries:
        name, _, entry_rtos = entry.partition(".")
        if _canonical_board(ove_dir, name) == target and entry_rtos in ("", rtos):
            return entry
    return None


def build_matrix(ws, board, rtos):
    """Build every app for <board>.<rtos>, each in its own workspace.

    Returns one result per discovered app, in build order:
    {"app", "ok", "skipped", "seconds"}.
    """
    apps = _discover_apps(ws.ove_dir)
    if not apps:
        logger.error("no app.yaml files found under apps/")
        sys.exit(1)

    ove_bin = _ove_bin(ws)
    results = []
    total = len(apps)
    for i, (app, incompat, app_skip) in enumerate(apps, 1):
        print(f"\n{'=' * 60}")
        # `<board>.<rtos>` entries cover board/rtos combos that lack a C-side
        # driver (e.g. the STM32F7 ETH driver lives in drivers/freertos, so
        # the NuttX/Zephyr combos won't link).
        skip_reason = None
        entry = _incompatible(ws.ove_dir, board, rtos, incompat)
        if app_skip is not None:
            skip_reason = app_skip
        elif entry is not None:
            skip_reason = f"incompatible_boards includes {entry}"
        if skip_reason is not None:
            print(f"[{i}/{total}] Skipping {board}.{rtos}.{app}"
                  f" ({skip_reason})")
            print(f"{'=' * 60}")
            results.append({"app": app, "ok": True, "skipped": True,
                            "seconds": 0.0})
            print(f"[{i}/{total}] {board}.{rtos}.{app}: SKIPPED")
            continue
        print(f"[{i}/{total}] Building {board}.{rtos}.{app}")
        print(f"{'=' * 60}")
        ok, elapsed = _run_app(ws.ove_dir, board, rtos, app, ove_bin)
        results.append({"app": app, "ok": ok, "skipped": False,
                        "seconds": round(elapsed, 1)})
        status = "OK" if ok else "FAILED"
        print(f"[{i}/{total}] {board}.{rtos}.{app}: {status} ({elapsed:.1f}s)")
    return results


def _cmd_allconfigs(args):
    spec = args.spec
    if "." not in spec:
        logger.error("usage: ove allconfigs <board>.<rtos>")
        sys.exit(2)
    board, rtos = spec.split(".", 1)
    if not board or not rtos:
        logger.error("usage: ove allconfigs <board>.<rtos>")
        sys.exit(2)

    results = build_matrix(Workspace(), board, rtos)

    failed = [r["app"] for r in results if not r["ok"]]
    print(f"\n{'=' * 60}")
    print(f"allconfigs-{board}.{rtos}: {len(results)} configurations processed")
    if args.json:
        json.dump({"board": board, "rtos": rtos, "results": results,
                   "failed": failed}, sys.stdout, indent=2)
        print()
    if failed:
        print(f"FAILED: {' '.join(failed)}")
        sys.exit(1)
    print("All configurations built successfully")


def _cmd_alldefconfigs(args):
    ws = Workspace()
    app_dir = os.path.realpath(os.path.abspath(args.app_dir or os.getcwd()))
    if not os.path.isfile(os.path.join(app_dir, "app.yaml")):
        logger.error(f"external app has no app.yaml: {app_dir}")
        sys.exit(1)

    try:
        defconfigs = _discover_defconfigs(app_dir)
    except ValueError as exc:
        logger.error(str(exc))
        sys.exit(1)
    if not defconfigs:
        logger.error(f"no saved defconfigs found under {app_dir}/defconfigs")
        sys.exit(1)

    ove_bin = _ove_bin(ws)

    results = []
    total = len(defconfigs)
    for index, path in enumerate(defconfigs, 1):
        label = os.path.relpath(path, app_dir)
        print(f"\n{'=' * 60}")
        print(f"[{index}/{total}] Building {label}")
        print(f"{'=' * 60}")
        ok, elapsed = _run_defconfig(
            ws.ove_dir, app_dir, path, ove_bin)
        results.append({"defconfig": label, "ok": ok,
                        "seconds": round(elapsed, 1)})
        status = "OK" if ok else "FAILED"
        print(f"[{index}/{total}] {label}: {status} ({elapsed:.1f}s)")

    failed = [result["defconfig"] for result in results
              if not result["ok"]]
    print(f"\n{'=' * 60}")
    print(f"alldefconfigs: {total} configurations processed")
    if args.json:
        json.dump({"app_dir": app_dir, "results": results,
                   "failed": failed}, sys.stdout, indent=2)
        print()
    if failed:
        print(f"FAILED: {' '.join(failed)}")
        sys.exit(1)
    print("All saved defconfigs built successfully")


def _run_interruptible(label, action, args):
    """Run a matrix command with signal-safe child cleanup."""
    def _request_termination(signum, _frame):
        raise _TerminationRequested(signum)

    previous = signal.signal(signal.SIGTERM, _request_termination)
    try:
        action(args)
    except _TerminationRequested as exc:
        logger.error(f"{label} interrupted")
        raise SystemExit(128 + exc.signum) from None
    except KeyboardInterrupt:
        logger.error(f"{label} interrupted")
        raise SystemExit(130) from None
    finally:
        signal.signal(signal.SIGTERM, previous)


def cmd_allconfigs(args):
    """CLI entry point for 'ove allconfigs <board>.<rtos>'."""
    _run_interruptible("allconfigs", _cmd_allconfigs, args)


def cmd_alldefconfigs(args):
    """CLI entry point for 'ove alldefconfigs [external-app]'."""
    _run_interruptible("alldefconfigs", _cmd_alldefconfigs, args)


def add_subcommands(sub):
    p = sub.add_parser("allconfigs",
                       help="Build every app for <board>.<rtos>")
    p.add_argument("spec", help="board.rtos (e.g. qemu.freertos)")
    p.add_argument("--json", action="store_true",
                   help="Emit JSON summary in addition to text")

    p = sub.add_parser("alldefconfigs",
                       help="Build every saved external-app defconfig")
    p.add_argument("app_dir", nargs="?",
                   help="External app directory (default: current directory)")
    p.add_argument("--json", action="store_true",
                   help="Emit JSON summary in addition to text")
    return p
