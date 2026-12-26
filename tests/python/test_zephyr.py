# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Tests for Zephyr dev mode, layered patch branches, upstream-pin finish, and wiring."""

import contextlib
import importlib.util
import io
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

from ove import (
    build,
    completion,
    dev_tree,
    doctor,
    download,
    rtos_menuconfig,
    run as ove_run,
    test as ove_test,
    zephyr,
)
from ove.cli import _cmd_clean
from ove.manifest import invalidate_manifest_cache, load_manifest
from ove.utils import rev_hash

ROOT = Path(__file__).resolve().parents[2]


def _git(cwd, *args):
    return subprocess.run(
        ["git", "-c", "user.name=ove test", "-c", "user.email=ove@example.invalid",
         "-c", "commit.gpgsign=false", "-C", str(cwd), *args],
        check=True, capture_output=True, text=True,
    ).stdout.strip()


def _make_patch(work_repo, filename, content, *, header=None):
    """Create a unified patch file text against *work_repo*'s current HEAD."""
    target = Path(work_repo) / filename
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_text(content, encoding="utf-8")
    _git(work_repo, "add", filename)
    diff = _git(work_repo, "diff", "--cached")
    _git(work_repo, "reset", "-q", "--hard", "HEAD")
    _git(work_repo, "clean", "-fdq")
    return (header + "\n\n" if header else "") + diff + "\n"


class _ZephyrFixture(unittest.TestCase):
    """Temporary oveRTOS tree with a bare upstream Zephyr repo and cached west workspace."""

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.addCleanup(lambda: invalidate_manifest_cache(str(self.root)))

        # Upstream Zephyr repo + bare remote
        self.upstream_work = self.root / "upstream-work"
        self.bare = self.root / "upstream.git"
        self.upstream_work.mkdir()
        _git(self.upstream_work, "init", "-q", "-b", "main")
        (self.upstream_work / "VERSION").write_text("4.4.0\n", encoding="utf-8")
        (self.upstream_work / "west.yml").write_text("manifest:\n  projects: []\n", encoding="utf-8")
        (self.upstream_work / "kernel.c").write_text("int k(void) { return 0; }\n", encoding="utf-8")
        (self.upstream_work / "driver.c").write_text("int d(void) { return 0; }\n", encoding="utf-8")
        (self.upstream_work / "app.c").write_text("int a(void) { return 0; }\n", encoding="utf-8")
        _git(self.upstream_work, "add", "-A")
        _git(self.upstream_work, "commit", "-qm", "release: Zephyr 4.4.0")
        _git(self.upstream_work, "tag", "-a", "v4.4.0", "-m", "v4.4.0")
        self.v440_sha = _git(self.upstream_work, "rev-parse", "HEAD")
        _git(self.root, "clone", "-q", "--bare", str(self.upstream_work), str(self.bare))

        # Patch layers: 1 global patch (Subject style), 1 STM32 board patch (raw diff)
        self.global_patches = self.root / "config/patches/zephyr"
        self.global_patches.mkdir(parents=True)
        (self.global_patches / "0000-global-fix.patch").write_text(
            _make_patch(
                self.upstream_work,
                "kernel.c",
                "int k(void) { return 1; }\n",
                header="Subject: [PATCH] kernel: global fix\n\nFix kernel behavior.",
            ),
            encoding="utf-8",
        )
        self.board_patches = self.root / "boards/stm32f746g-discovery/zephyr/patches"
        self.board_patches.mkdir(parents=True)
        (self.board_patches / "0001-stm32-driver.patch").write_text(
            _make_patch(
                self.upstream_work,
                "driver.c",
                "int d(void) { return 42; }\n",
            ),
            encoding="utf-8",
        )
        # Unpatched board
        (self.root / "boards/qemu-mps2-an500/zephyr").mkdir(parents=True)

        # Cached LVGL and pinned west workspace
        self.lvgl_dir = self.root / "dl" / f"lvgl-{rev_hash('v9.5.0')}"
        self.lvgl_dir.mkdir(parents=True)
        (self.lvgl_dir / "lvgl.h").write_text("/* lvgl */\n", encoding="utf-8")

        self._write_manifest(version="v4.4.0")
        self._seed_dl_workspace("v4.4.0")

        self.ws = self._make_ws()

    def _write_manifest(self, *, version="v4.4.0", branch=None, url=None):
        url = url or f"file://{self.bare}"
        branch_line = f'    branch: "{branch}"\n' if branch else ""
        (self.root / "manifest.yaml").write_text(
            "rtos:\n"
            "  zephyr:\n"
            f'    version: "{version}"\n'
            f"{branch_line}"
            f'    url: "{url}"\n'
            "libraries:\n"
            "  lvgl:\n"
            '    version: "v9.5.0"\n'
            '    url: "https://example.invalid/lvgl.git"\n',
            encoding="utf-8",
        )
        invalidate_manifest_cache(str(self.root))

    def _seed_dl_workspace(self, version):
        ws_dir = self.root / "dl" / f"zephyr-workspace-{rev_hash(version)}"
        (ws_dir / ".west").mkdir(parents=True, exist_ok=True)
        (ws_dir / ".west/config").write_text(
            "[manifest]\npath = zephyr\nfile = west.yml\n[zephyr]\nbase = zephyr\n",
            encoding="utf-8",
        )
        (ws_dir / "modules/hal/stm32").mkdir(parents=True, exist_ok=True)
        (ws_dir / "modules/hal/stm32/hal.c").write_text("/* hal */\n", encoding="utf-8")
        (ws_dir / ".ove-worktrees/stale").mkdir(parents=True, exist_ok=True)
        _git(self.root, "clone", "-q", f"file://{self.bare}", str(ws_dir / "zephyr"))
        _git(ws_dir / "zephyr", "checkout", "-q", version)
        # Simulate a stale worktree entry inside .git/worktrees that must not leak on copy
        (ws_dir / "zephyr/.git/worktrees/stale-wt").mkdir(parents=True, exist_ok=True)
        (ws_dir / "zephyr/.git/worktrees/stale-wt/gitdir").write_text("/nonexistent\n", encoding="utf-8")
        (ws_dir / ".west_update_done").write_text(version + "\n", encoding="utf-8")
        return ws_dir

    def _make_ws(self, *, rtos=None, board=None, app_dir=None):
        cfg = self.root / ".config"
        if rtos:
            cfg.write_text(f"CONFIG_OVE_RTOS_{rtos.upper()}=y\n", encoding="utf-8")
        elif cfg.exists():
            cfg.unlink()
        board_dir = str(self.root / "boards" / board) if board else None
        return SimpleNamespace(
            ove_dir=str(self.root),
            dl_dir=str(self.root / "dl"),
            ws_dl_dir=str(self.root / "dl"),
            output_dir=str(self.root / "output"),
            build_dir=str(self.root / "output/ws/build"),
            gen_dir=str(self.root / "output/ws/gen"),
            images_dir=str(self.root / "output/ws/images"),
            toolchains_dir=str(self.root / "output/toolchains"),
            rtos_config_path=str(self.root / "output/ws/rtos.config"),
            config_path=str(cfg),
            rtos=rtos,
            board_name=board,
            board_dir=board_dir,
            app_dir=str(app_dir) if app_dir else None,
            toolchain_dir=None,
            build_log=None,
            config={},
            toolchain_env=dict,
        )

    def _cmd(self, ws=None, *, modify=False, reset=False, finish=False):
        ws = ws or self.ws
        with mock.patch.object(zephyr, "Workspace", lambda: ws), \
                contextlib.redirect_stdout(io.StringIO()) as out:
            zephyr.cmd_zephyr(SimpleNamespace(modify=modify, reset=reset, finish=finish))
        return out.getvalue()


class ZephyrModifyAndBranchSwitchTest(_ZephyrFixture):
    def test_patch_message_and_slug_sanitization(self):
        p1 = self.root / "0001-subject.patch"
        p1.write_text("From: A <a@b>\nSubject: [PATCH 1/2] foo: bar\n\nBody line.\n---\n foo | 1 +\ndiff --git a/x b/x\n",
                      encoding="utf-8")
        self.assertEqual(dev_tree._parse_patch_message(str(p1)), "foo: bar\n\nBody line.")

        p2 = self.root / "0002-prose.patch"
        p2.write_text("plain title\n\nMore context.\n\ndiff --git a/x b/x\n", encoding="utf-8")
        self.assertEqual(dev_tree._parse_patch_message(str(p2)), "plain title\n\nMore context.")

        p3 = self.root / "0003-raw-diff-fix.patch"
        p3.write_text("diff --git a/x b/x\n--- a/x\n+++ b/x\n", encoding="utf-8")
        self.assertEqual(dev_tree._parse_patch_message(str(p3)), "raw diff fix")

        # Slug sanitizes '..' and trailing '.lock'
        weird = self.root / "apps/c/a..b.lock"
        weird.mkdir(parents=True)
        slug = dev_tree._app_slug(str(self.root), str(weird))
        self.assertNotIn("..", slug)
        self.assertFalse(slug.endswith(".lock"))
        self.assertEqual(slug, "c-a-b")

    def test_modify_seeds_workspace_prepares_stacks_and_selects_active(self):
        out = self._cmd(self._make_ws(), modify=True)
        self.assertIn("Active branch: ove/global", out)
        self.assertIn("ove/board/stm32f746g-discovery", out)
        self.assertTrue(zephyr.is_dev_mode(str(self.root)))

        dev_ws = Path(zephyr.dev_workspace(str(self.root)))
        repo = Path(zephyr.dev_copy(str(self.root)))
        self.assertFalse((dev_ws / ".ove-worktrees").exists())
        self.assertFalse((repo / ".git/worktrees").exists())
        self.assertTrue((dev_ws / "modules/hal/stm32/hal.c").is_file())
        self.assertEqual(
            os.path.realpath(dev_ws / "modules/lib/gui/lvgl"),
            os.path.realpath(self.lvgl_dir),
        )
        self.assertEqual(_git(repo, "symbolic-ref", "--short", "HEAD"), "ove/global")
        self.assertEqual(_git(repo, "rev-parse", "ove-base^{commit}"), self.v440_sha)
        self.assertIn("return 1;", (repo / "kernel.c").read_text(encoding="utf-8"))
        self.assertIn("return 0;", (repo / "driver.c").read_text(encoding="utf-8"))

        # Re-running --modify with STM32 config switches to ove/board/stm32f746g-discovery
        stm_ws = self._make_ws(rtos="zephyr", board="stm32f746g-discovery")
        out2 = self._cmd(stm_ws, modify=True)
        self.assertIn("Active branch: ove/board/stm32f746g-discovery", out2)
        self.assertEqual(_git(repo, "symbolic-ref", "--short", "HEAD"),
                         "ove/board/stm32f746g-discovery")
        self.assertIn("return 1;", (repo / "kernel.c").read_text(encoding="utf-8"))
        self.assertIn("return 42;", (repo / "driver.c").read_text(encoding="utf-8"))

        status = self._cmd(stm_ws)
        self.assertIn("Zephyr mode: dev", status)
        self.assertIn("branch: ove/board/stm32f746g-discovery (clean)", status)

        self._cmd(stm_ws, reset=True)
        self.assertFalse(zephyr.is_dev_mode(str(self.root)))
        self.assertTrue(dev_ws.is_dir())
        self.assertIn("Zephyr dev mode is off.", self._cmd(stm_ws, reset=True))

    def test_app_patch_stacks_df_safe_and_no_cartesian_explosion(self):
        app_dir = self.root / "apps/c/demo"
        app_patches = app_dir / "patches/zephyr"
        app_patches.mkdir(parents=True)
        (app_patches / "0001-app-tweak.patch").write_text(
            _make_patch(self.upstream_work, "app.c", "int a(void) { return 7; }\n"),
            encoding="utf-8",
        )
        # Another unrelated app with patches must NOT be eagerly materialized
        other_app = self.root / "apps/c/other/patches/zephyr"
        other_app.mkdir(parents=True)
        (other_app / "0001-other.patch").write_text(
            _make_patch(self.upstream_work, "app.c", "int a(void) { return 8; }\n"),
            encoding="utf-8",
        )

        # Without active app: discover_stacks returns only global + patched boards
        default_branches = [s.branch for s in zephyr.discover_stacks(str(self.root))]
        self.assertEqual(default_branches, ["ove/global", "ove/board/stm32f746g-discovery"])

        # Active app on unpatched board -> ove/app/global/c-demo (coexists with ove/global!)
        qemu_app_ws = self._make_ws(rtos="zephyr", board="qemu-mps2-an500", app_dir=app_dir)
        self._cmd(qemu_app_ws, modify=True)
        repo = Path(zephyr.dev_copy(str(self.root)))
        self.assertEqual(_git(repo, "symbolic-ref", "--short", "HEAD"),
                         "ove/app/global/c-demo")
        self.assertIn("return 7;", (repo / "app.c").read_text(encoding="utf-8"))
        self.assertFalse(dev_tree._branch_exists(str(repo), "ove/app/global/c-other"))

        # Switching to same app on patched board -> ove/app/stm32f746g-discovery/c-demo
        stm_app_ws = self._make_ws(rtos="zephyr", board="stm32f746g-discovery", app_dir=app_dir)
        zephyr.ensure_dev_branch(stm_app_ws)
        self.assertEqual(_git(repo, "symbolic-ref", "--short", "HEAD"),
                         "ove/app/stm32f746g-discovery/c-demo")
        self.assertIn("return 42;", (repo / "driver.c").read_text(encoding="utf-8"))
        self.assertIn("return 7;", (repo / "app.c").read_text(encoding="utf-8"))

        # Multi-level ancestor creation from scratch: delete all ove/* branches and state,
        # switch directly to ove/app/stm32f746g-discovery/c-demo.
        _git(repo, "checkout", "-q", "--detach", "ove-base")
        for b in ("ove/app/stm32f746g-discovery/c-demo", "ove/app/global/c-demo",
                  "ove/board/stm32f746g-discovery", "ove/global"):
            _git(repo, "branch", "-D", b)
        Path(zephyr._state_path(str(self.root))).unlink()

        target = zephyr.workspace_stack(
            str(self.root), "stm32f746g-discovery",
            str(self.root / "boards/stm32f746g-discovery"), str(app_dir))
        dev_tree._switch_to_stack(
            str(self.root), zephyr.SPEC, str(repo), target, None,
            board_dir=str(self.root / "boards/stm32f746g-discovery"))
        self.assertEqual(_git(repo, "symbolic-ref", "--short", "HEAD"),
                         "ove/app/stm32f746g-discovery/c-demo")
        self.assertTrue(dev_tree._branch_exists(str(repo), "ove/global"))
        self.assertTrue(dev_tree._branch_exists(str(repo), "ove/board/stm32f746g-discovery"))

    def test_ensure_dev_branch_auto_switch_and_preserves_detached_or_custom_branch(self):
        self._cmd(self._make_ws(rtos="zephyr", board="qemu-mps2-an500"), modify=True)
        repo = Path(zephyr.dev_copy(str(self.root)))
        qemu_ws = self._make_ws(rtos="zephyr", board="qemu-mps2-an500")
        stm_ws = self._make_ws(rtos="zephyr", board="stm32f746g-discovery")

        # Dirty tree on matching branch -> allowed
        (repo / "kernel.c").write_text("int k(void) { return 9; }\n", encoding="utf-8")
        self.assertEqual(zephyr.ensure_dev_branch(qemu_ws), str(repo))

        # Dirty tree switching to another branch -> fail fast
        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
            zephyr.ensure_dev_branch(stm_ws)
        msg = "\n".join(logs.output)
        self.assertIn("kernel.c", msg)
        self.assertIn("stash", msg)
        self.assertEqual(_git(repo, "symbolic-ref", "--short", "HEAD"), "ove/global")

        # Commit change on ove/global, switch to STM32 -> warning lists commit
        _git(repo, "add", "kernel.c")
        _git(repo, "commit", "-qm", "wip: global experiment")
        with self.assertLogs("ove", "WARNING") as logs:
            zephyr.ensure_dev_branch(stm_ws)
        warn = "\n".join(logs.output)
        self.assertIn("leaving 1 committed change(s)", warn)
        self.assertIn("wip: global experiment", warn)
        self.assertEqual(_git(repo, "symbolic-ref", "--short", "HEAD"),
                         "ove/board/stm32f746g-discovery")

        # Detached HEAD (e.g. git bisect) is NOT hijacked by ensure_dev_branch
        _git(repo, "checkout", "-q", "--detach", "HEAD")
        with self.assertLogs("ove", "INFO") as logs:
            zephyr.ensure_dev_branch(qemu_ws)
        self.assertIsNone(dev_tree._current_branch(str(repo)))
        self.assertTrue(any("detached HEAD" in line for line in logs.output))

        # Custom non-ove/* branch is NOT hijacked by ensure_dev_branch
        _git(repo, "checkout", "-q", "-b", "my-topic")
        with self.assertLogs("ove", "INFO") as logs:
            zephyr.ensure_dev_branch(qemu_ws)
        self.assertEqual(_git(repo, "symbolic-ref", "--short", "HEAD"), "my-topic")
        self.assertTrue(any("my-topic" in line for line in logs.output))

        # Explicit ove zephyr --modify DOES switch back to target ove/* branch
        self._cmd(qemu_ws, modify=True)
        self.assertEqual(_git(repo, "symbolic-ref", "--short", "HEAD"), "ove/global")

    def test_malformed_dev_workspace_pin_drift_and_lvgl_link_guards(self):
        dev_ws = Path(zephyr.dev_workspace(str(self.root)))
        dev_ws.mkdir(parents=True)
        # Missing zephyr/ dir -> error
        with self.assertLogs("ove", "ERROR"), self.assertRaises(SystemExit):
            self._cmd(self._make_ws(), modify=True)

        # Non-git zephyr/ dir -> error
        (dev_ws / "zephyr").mkdir()
        with self.assertLogs("ove", "ERROR"), self.assertRaises(SystemExit):
            self._cmd(self._make_ws(), modify=True)
        shutil.rmtree(dev_ws)

        # Valid dev workspace; test pin-drift warning & dirty-tree guard when state missing
        stm_ws = self._make_ws(rtos="zephyr", board="stm32f746g-discovery")
        self._cmd(stm_ws, modify=True)
        repo = Path(zephyr.dev_copy(str(self.root)))

        # Advance manifest pin to an unknown commit -> modify warns about missing pin
        self._write_manifest(version="deadbeef" * 5)
        with self.assertLogs("ove", "WARNING") as logs:
            self._cmd(stm_ws, modify=True)
        self.assertTrue(any("does not contain the manifest pin" in line for line in logs.output))

        # Restore pin to a different commit that DOES exist -> warns about pin drift
        (self.upstream_work / "VERSION").write_text("4.4.1\n", encoding="utf-8")
        _git(self.upstream_work, "add", "VERSION")
        _git(self.upstream_work, "commit", "-qm", "release: 4.4.1")
        _git(self.upstream_work, "push", "-q", str(self.bare), "main")
        new_sha = _git(self.upstream_work, "rev-parse", "HEAD")
        _git(repo, "fetch", "-q", "origin", "main")
        self._write_manifest(version=new_sha)
        with self.assertLogs("ove", "WARNING") as logs:
            self._cmd(stm_ws, modify=True)
        self.assertTrue(any("differs from dev workspace base" in line for line in logs.output))
        self._write_manifest(version="v4.4.0")

        # State missing + ove/global missing + dirty tree (even though target branch exists) -> refuse!
        Path(zephyr._state_path(str(self.root))).unlink()
        _git(repo, "branch", "-D", "ove/global")
        (repo / "dirty.txt").write_text("x\n", encoding="utf-8")
        with self.assertLogs("ove", "ERROR"), self.assertRaises(SystemExit):
            self._cmd(stm_ws, modify=True)
        (repo / "dirty.txt").unlink()

        # _refresh_lvgl_link repoints stale symlink even when dl/lvgl-<tag> is absent
        shutil.rmtree(self.lvgl_dir)
        lvgl_link = dev_ws / "modules/lib/gui/lvgl"
        if lvgl_link.is_symlink():
            lvgl_link.unlink()
        lvgl_link.symlink_to("/stale/output/lvgl")
        zephyr._refresh_lvgl_link(str(self.root), str(dev_ws), allow_download=False)
        self.assertEqual(os.path.realpath(lvgl_link), str(self.lvgl_dir))

        # _on_reuse_dev (default replace_dir=False) preserves a user's real
        # modules/lib/gui/lvgl directory both when dl/lvgl-<tag> is absent and when it exists.
        lvgl_link.unlink()
        lvgl_link.mkdir(parents=True)
        user_file = lvgl_link / "local_edit.c"
        user_file.write_text("// user checkout\n", encoding="utf-8")
        zephyr._on_reuse_dev(str(self.root))
        self.assertFalse(lvgl_link.is_symlink())
        self.assertTrue(user_file.is_file())

        self.lvgl_dir.mkdir(parents=True, exist_ok=True)
        (self.lvgl_dir / "lvgl.h").write_text("#define LVGL 1\n", encoding="utf-8")
        zephyr._on_reuse_dev(str(self.root))
        self.assertFalse(lvgl_link.is_symlink())
        self.assertTrue(user_file.is_file())

        # _refresh_lvgl_link(..., allow_download=True, replace_dir=False) must also
        # preserve a real modules/lib/gui/lvgl checkout without mocking _ensure_lvgl.
        shutil.rmtree(self.lvgl_dir)

        def fake_clone(_url, _tag, dest, _name, submodules=None):
            os.makedirs(dest, exist_ok=True)
            return True

        with mock.patch.object(download, "git_clone", side_effect=fake_clone):
            zephyr._refresh_lvgl_link(
                str(self.root), str(dev_ws), allow_download=True, replace_dir=False)
        self.assertFalse(lvgl_link.is_symlink())
        self.assertTrue(user_file.is_file())
        self.assertTrue(self.lvgl_dir.is_dir())

        # replace_dir=True with an existing dl/lvgl-<tag> replaces a real directory with the symlink.
        zephyr._refresh_lvgl_link(str(self.root), str(dev_ws), allow_download=False, replace_dir=True)
        self.assertTrue(lvgl_link.is_symlink())
        self.assertEqual(os.path.realpath(lvgl_link), os.path.realpath(self.lvgl_dir))

    def test_modify_falls_back_to_west_init_when_dl_cache_absent(self):
        cached = Path(zephyr.pinned_workspace(str(self.root)))
        shutil.rmtree(cached)

        calls = []
        real_run = subprocess.run

        def fake_run(cmd, **kwargs):
            if cmd and cmd[0] == "west":
                calls.append((cmd, kwargs.get("cwd")))
                if len(cmd) >= 2 and cmd[1] == "init":
                    part = Path(cmd[-1])
                    (part / ".west").mkdir(parents=True, exist_ok=True)
                    _git(self.root, "clone", "-q", f"file://{self.bare}", str(part / "zephyr"))
                elif len(cmd) >= 2 and cmd[1] == "update":
                    (Path(kwargs["cwd"]) / "modules/hal").mkdir(parents=True, exist_ok=True)
                return SimpleNamespace(returncode=0, stdout="", stderr="")
            return real_run(cmd, **kwargs)

        with mock.patch("ove.download._find_west", return_value="west"), \
                mock.patch.object(zephyr.subprocess, "run", side_effect=fake_run):
            self._cmd(self._make_ws(), modify=True)

        self.assertEqual([c[0][1] for c in calls], ["init", "update"])
        self.assertTrue(Path(zephyr.dev_copy(str(self.root)), ".git").is_dir())


class ZephyrFinishTest(_ZephyrFixture):
    def test_finish_exports_only_modified_board_layer_and_preserves_pin(self):
        stm_ws = self._make_ws(rtos="zephyr", board="stm32f746g-discovery")
        self._cmd(stm_ws, modify=True)
        repo = Path(zephyr.dev_copy(str(self.root)))
        orig_global = (self.global_patches / "0000-global-fix.patch").read_text(encoding="utf-8")

        (repo / "driver.c").write_text("int d(void) { return 99; }\n", encoding="utf-8")
        _git(repo, "add", "driver.c")
        _git(repo, "commit", "-qm", "driver: tune timing")

        out = self._cmd(stm_ws, finish=True)
        self.assertFalse(zephyr.is_dev_mode(str(self.root)))
        self.assertIn("Exported Zephyr patches:", out)
        self.assertNotIn("Pinned Zephyr", out)

        manifest = load_manifest(str(self.root))
        self.assertEqual(manifest["rtos"]["zephyr"]["version"], "v4.4.0")
        self.assertEqual(
            (self.global_patches / "0000-global-fix.patch").read_text(encoding="utf-8"),
            orig_global,
        )
        exported = sorted(p.name for p in self.board_patches.glob("*.patch"))
        self.assertEqual(len(exported), 2)
        self.assertTrue(any("driver-tune-timing" in n for n in exported))

        # Dropping all board commits without moving pin prints "removed N patch(es)" (not "now in upstream")
        self._cmd(stm_ws, modify=True)
        _git(repo, "reset", "-q", "--hard", "ove/global")
        out2 = self._cmd(stm_ws, finish=True)
        self.assertIn("removed 2 patch(es))", out2)
        self.assertNotIn("now in upstream", out2)
        self.assertFalse(self.board_patches.exists())

    def test_repeat_modify_finish_cycle_cleans_stale_child_and_recreates_cleanly(self):
        qemu_ws = self._make_ws(rtos="zephyr", board="qemu-mps2-an500")
        stm_ws = self._make_ws(rtos="zephyr", board="stm32f746g-discovery")

        # Cycle 1: edit ove/global while ove/board/stm32f746g-discovery is untouched
        self._cmd(qemu_ws, modify=True)
        repo = Path(zephyr.dev_copy(str(self.root)))
        (repo / "kernel.c").write_text("int k(void) { return 11; }\n", encoding="utf-8")
        _git(repo, "add", "kernel.c")
        _git(repo, "commit", "-qm", "kernel: second global fix")

        self._cmd(qemu_ws, finish=True)
        # Untouched child branch must be removed rather than left stranded on old ove/global
        self.assertFalse(dev_tree._branch_exists(str(repo), "ove/board/stm32f746g-discovery"))

        # Cycle 2: re-enter dev mode on STM32 -> child branch is recreated cleanly on updated ove/global
        self._cmd(stm_ws, modify=True)
        self.assertEqual(_git(repo, "symbolic-ref", "--short", "HEAD"),
                         "ove/board/stm32f746g-discovery")
        self.assertIn("return 11;", (repo / "kernel.c").read_text(encoding="utf-8"))
        self.assertIn("return 42;", (repo / "driver.c").read_text(encoding="utf-8"))

        # Edit STM32 and finish cleanly without divergence errors
        (repo / "driver.c").write_text("int d(void) { return 43; }\n", encoding="utf-8")
        _git(repo, "add", "driver.c")
        _git(repo, "commit", "-qm", "driver: follow-up fix")
        self._cmd(stm_ws, finish=True)
        self.assertEqual(len(list(self.board_patches.glob("*.patch"))), 2)

    def test_multi_layer_simultaneous_edits_export_both_layers(self):
        qemu_ws = self._make_ws(rtos="zephyr", board="qemu-mps2-an500")
        stm_ws = self._make_ws(rtos="zephyr", board="stm32f746g-discovery")
        self._cmd(qemu_ws, modify=True)
        repo = Path(zephyr.dev_copy(str(self.root)))

        (repo / "kernel.c").write_text("int k(void) { return 21; }\n", encoding="utf-8")
        _git(repo, "add", "kernel.c")
        _git(repo, "commit", "-qm", "kernel: layer1 edit")

        _git(repo, "checkout", "-q", "ove/board/stm32f746g-discovery")
        _git(repo, "rebase", "-q", "ove/global")
        (repo / "driver.c").write_text("int d(void) { return 84; }\n", encoding="utf-8")
        _git(repo, "add", "driver.c")
        _git(repo, "commit", "-qm", "driver: layer2 edit")

        out = self._cmd(stm_ws, finish=True)
        self.assertIn("ove/global ->", out)
        self.assertIn("ove/board/stm32f746g-discovery ->", out)
        self.assertEqual(len(list(self.global_patches.glob("*.patch"))), 2)
        self.assertEqual(len(list(self.board_patches.glob("*.patch"))), 2)

    def test_finish_refuses_two_modified_branches_targeting_same_patch_dir(self):
        app_dir = self.root / "apps/c/demo"
        app_patches = app_dir / "patches/zephyr"
        app_patches.mkdir(parents=True)
        (app_patches / "0001-app.patch").write_text(
            _make_patch(self.upstream_work, "app.c", "int a(void) { return 7; }\n"),
            encoding="utf-8",
        )
        qemu_app_ws = self._make_ws(rtos="zephyr", board="qemu-mps2-an500", app_dir=app_dir)
        stm_app_ws = self._make_ws(rtos="zephyr", board="stm32f746g-discovery", app_dir=app_dir)

        self._cmd(qemu_app_ws, modify=True)
        repo = Path(zephyr.dev_copy(str(self.root)))
        (repo / "app.c").write_text("int a(void) { return 10; }\n", encoding="utf-8")
        _git(repo, "add", "app.c")
        _git(repo, "commit", "-qm", "app: edit on global")

        zephyr.ensure_dev_branch(stm_app_ws)
        (repo / "app.c").write_text("int a(void) { return 20; }\n", encoding="utf-8")
        _git(repo, "add", "app.c")
        _git(repo, "commit", "-qm", "app: edit on stm32")

        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
            self._cmd(stm_app_ws, finish=True)
        self.assertIn("both target patch directory", "\n".join(logs.output))

    def test_finish_pins_new_upstream_tag_and_pinned_build_uses_new_pin_immediately(self):
        (self.upstream_work / "VERSION").write_text("4.4.1\n", encoding="utf-8")
        _git(self.upstream_work, "add", "VERSION")
        _git(self.upstream_work, "commit", "-qm", "release: Zephyr 4.4.1")
        _git(self.upstream_work, "tag", "-a", "v4.4.1", "-m", "v4.4.1")
        v441_sha = _git(self.upstream_work, "rev-parse", "HEAD")
        _git(self.upstream_work, "push", "-q", str(self.bare), "main", "refs/tags/v4.4.1")

        qemu_ws = self._make_ws(rtos="zephyr", board="qemu-mps2-an500")
        self._cmd(qemu_ws, modify=True)
        repo = Path(zephyr.dev_copy(str(self.root)))

        _git(repo, "fetch", "-q", "--tags", "origin")
        _git(repo, "rebase", "-q", "v4.4.1")

        out = self._cmd(qemu_ws, finish=True)
        self.assertIn("Pinned Zephyr v4.4.0 -> v4.4.1", out)
        manifest = load_manifest(str(self.root))
        self.assertEqual(manifest["rtos"]["zephyr"]["version"], "v4.4.1")

        new_dl = self.root / "dl" / f"zephyr-workspace-{rev_hash('v4.4.1')}"
        self.assertTrue((new_dl / ".west_update_done").is_file())
        self.assertFalse((new_dl / "zephyr/.git/worktrees").exists())
        self.assertEqual(_git(new_dl / "zephyr", "rev-parse", "HEAD"), v441_sha)
        self.assertEqual(len(list(self.global_patches.glob("*.patch"))), 1)

        # Clean old pin: another workspace whose ws_dl_dir symlink still pointed
        # at old pin must now resolve the manifest-pinned new workspace!
        download.discard_old_zephyr_trees(str(self.root), str(self.root / "dl"))
        other_ws = self._make_ws(rtos="zephyr", board="qemu-mps2-an500")
        other_ws.ws_dl_dir = str(self.root / "other-ws-dl")
        os.makedirs(other_ws.ws_dl_dir)
        self.assertEqual(zephyr.pinned_zephyr_dir(other_ws), str(new_dl / "zephyr"))

    def test_seed_pinned_workspace_west_yml_change_protects_lvgl_and_fails_atomically(self):
        # Upstream updates west.yml in v4.4.1
        (self.upstream_work / "west.yml").write_text("manifest:\n  projects:\n    - name: hal\n", encoding="utf-8")
        _git(self.upstream_work, "add", "west.yml")
        _git(self.upstream_work, "commit", "-qm", "manifest: bump west.yml")
        _git(self.upstream_work, "tag", "-a", "v4.4.1", "-m", "v4.4.1")
        _git(self.upstream_work, "push", "-q", str(self.bare), "main", "refs/tags/v4.4.1")

        qemu_ws = self._make_ws(rtos="zephyr", board="qemu-mps2-an500")
        self._cmd(qemu_ws, modify=True)
        repo = Path(zephyr.dev_copy(str(self.root)))
        _git(repo, "fetch", "-q", "--tags", "origin")
        _git(repo, "rebase", "-q", "v4.4.1")

        orig_manifest = (self.root / "manifest.yaml").read_text(encoding="utf-8")
        orig_patch = (self.global_patches / "0000-global-fix.patch").read_text(encoding="utf-8")
        new_dl = self.root / "dl" / f"zephyr-workspace-{rev_hash('v4.4.1')}"

        # Case 1: west update FAILS -> exit 1, NO .west_update_done, manifest & patches UNTOUCHED!
        real_run = subprocess.run

        def fail_west_update(cmd, **kwargs):
            if cmd and cmd[0] == "west":
                if len(cmd) >= 2 and cmd[1] == "update":
                    return SimpleNamespace(returncode=1, stdout="", stderr="network error")
                return SimpleNamespace(returncode=0, stdout="", stderr="")
            return real_run(cmd, **kwargs)

        with mock.patch("ove.download._find_west", return_value="west"), \
                mock.patch.object(zephyr.subprocess, "run", side_effect=fail_west_update), \
                self.assertLogs("ove", "ERROR"), self.assertRaises(SystemExit):
            self._cmd(qemu_ws, finish=True)

        self.assertFalse(new_dl.exists())
        self.assertEqual((self.root / "manifest.yaml").read_text(encoding="utf-8"), orig_manifest)
        self.assertEqual((self.global_patches / "0000-global-fix.patch").read_text(encoding="utf-8"), orig_patch)
        self.assertTrue(zephyr.is_dev_mode(str(self.root)))

        # Case 2: west update SUCCEEDS -> lvgl symlink was unlinked BEFORE west update
        # (without persisting a project-filter), dl/lvgl untouched, and symlink restored after.
        west_calls = []
        lvgl_present_during_update = []

        def ok_west_update(cmd, **kwargs):
            if cmd and cmd[0] == "west":
                west_calls.append(cmd)
                if len(cmd) >= 2 and cmd[1] == "update":
                    lvgl_path = Path(kwargs["cwd"]) / "modules/lib/gui/lvgl"
                    lvgl_present_during_update.append(lvgl_path.exists() or lvgl_path.is_symlink())
                    # Simulate west update cloning upstream's bundled lvgl dir.
                    lvgl_path.mkdir(parents=True, exist_ok=True)
                    (lvgl_path / "upstream_bundled.txt").write_text("bundled\n", encoding="utf-8")
                return SimpleNamespace(returncode=0, stdout="", stderr="")
            return real_run(cmd, **kwargs)

        with mock.patch("ove.download._find_west", return_value="west"), \
                mock.patch.object(zephyr.subprocess, "run", side_effect=ok_west_update):
            self._cmd(qemu_ws, finish=True)

        self.assertEqual(lvgl_present_during_update, [False])
        self.assertEqual(west_calls, [["west", "update"]])
        self.assertTrue((new_dl / ".west_update_done").is_file())
        self.assertTrue((new_dl / "modules/lib/gui/lvgl").is_symlink())
        self.assertEqual(
            os.path.realpath(new_dl / "modules/lib/gui/lvgl"),
            os.path.realpath(self.lvgl_dir),
        )
        self.assertTrue((self.lvgl_dir / "lvgl.h").is_file())

        # When dl/lvgl-<hash> is absent, _seed_pinned_workspace does not delete
        # the west-cloned directory or leave a dangling symlink behind.
        old_pin_sha = _git(repo, "rev-parse", "v4.4.0^{commit}")
        new_pin_sha = _git(repo, "rev-parse", "v4.4.1^{commit}")
        shutil.rmtree(self.lvgl_dir)
        shutil.rmtree(new_dl)
        with mock.patch("ove.download._find_west", return_value="west"), \
                mock.patch.object(zephyr.subprocess, "run", side_effect=ok_west_update):
            zephyr._seed_pinned_workspace(
                str(self.root), str(self.root / "dl"), zephyr.dev_workspace(str(self.root)),
                "v4.4.1", new_pin_sha, old_pin_sha=old_pin_sha,
            )
        seeded_lvgl = new_dl / "modules/lib/gui/lvgl"
        self.assertFalse(seeded_lvgl.is_symlink())
        self.assertTrue((seeded_lvgl / "upstream_bundled.txt").is_file())

        # _seed_pinned_workspace unlinks a copied symlinked modules/lib/gui in
        # part before west update, leaving the external target directory untouched.
        external_gui = self.root / "external_gui"
        (external_gui / "lvgl").mkdir(parents=True)
        sentinel = external_gui / "lvgl" / "keep_me.c"
        sentinel.write_text("// outside workspace\n", encoding="utf-8")
        self.lvgl_dir.mkdir(parents=True, exist_ok=True)
        dev_ws = Path(zephyr.dev_workspace(str(self.root)))
        gui_dir = dev_ws / "modules/lib/gui"
        if gui_dir.is_symlink():
            gui_dir.unlink()
        elif gui_dir.is_dir():
            shutil.rmtree(gui_dir)
        gui_dir.parent.mkdir(parents=True, exist_ok=True)
        gui_dir.symlink_to(external_gui)
        shutil.rmtree(new_dl)
        gui_existed_during_update = []

        def check_unlinked_gui_update(cmd, **kwargs):
            if cmd and cmd[0] == "west" and len(cmd) >= 2 and cmd[1] == "update":
                part_gui = Path(kwargs["cwd"]) / "modules/lib/gui"
                gui_existed_during_update.append(part_gui.exists() or part_gui.is_symlink())
                lvgl_path = part_gui / "lvgl"
                lvgl_path.mkdir(parents=True, exist_ok=True)
                (lvgl_path / "upstream_bundled.txt").write_text("bundled\n", encoding="utf-8")
                return SimpleNamespace(returncode=0, stdout="", stderr="")
            return real_run(cmd, **kwargs)

        with mock.patch("ove.download._find_west", return_value="west"), \
                mock.patch.object(zephyr.subprocess, "run", side_effect=check_unlinked_gui_update):
            zephyr._seed_pinned_workspace(
                str(self.root), str(self.root / "dl"), str(dev_ws),
                "v4.4.1", new_pin_sha, old_pin_sha=old_pin_sha,
            )
        self.assertEqual(gui_existed_during_update, [False])
        self.assertTrue(sentinel.is_file())
        self.assertFalse((external_gui / "lvgl").is_symlink())
        self.assertFalse((new_dl / "modules/lib/gui").is_symlink())
        self.assertTrue((new_dl / "modules/lib/gui/lvgl").is_symlink())

    def test_online_rejects_stale_remote_tracking_ref_and_offline_uses_fallback(self):
        qemu_ws = self._make_ws(rtos="zephyr", board="qemu-mps2-an500")
        self._cmd(qemu_ws, modify=True)
        repo = Path(zephyr.dev_copy(str(self.root)))

        (repo / "kernel.c").write_text("int k(void) { return 5; }\n", encoding="utf-8")
        _git(repo, "add", "kernel.c")
        _git(repo, "commit", "-qm", "kernel: unpushed commit")
        local_tip = _git(repo, "rev-parse", "HEAD")

        # Fabricate a stale local refs/remotes/origin/stale pointing at local_tip
        # even though bare origin does NOT have local_tip!
        _git(repo, "update-ref", "refs/remotes/origin/stale", local_tip)

        # Online: ls-remote succeeds -> stale local ref is IGNORED; pin stays v4.4.0!
        up_sha, new_pin = dev_tree._find_upstream_base(
            str(repo), "ove/global", None, "v4.4.0", self.v440_sha)
        self.assertEqual(up_sha, self.v440_sha)
        self.assertEqual(new_pin, "v4.4.0")

        # Offline: break origin URL so ls-remote fails -> falls back to refs/remotes/origin/*
        _git(repo, "remote", "set-url", "origin", "/nonexistent/offline.git")
        with self.assertLogs("ove", "WARNING"):
            off_sha, off_pin = dev_tree._find_upstream_base(
                str(repo), "ove/global", None, "v4.4.0", self.v440_sha)
        self.assertEqual(off_sha, local_tip)
        self.assertEqual(off_pin, local_tip)

    def test_finish_fork_pushed_partial_and_unpushed(self):
        _git(self.upstream_work, "checkout", "-q", "-B", "ove", "v4.4.0")
        _git(self.upstream_work, "push", "-q", str(self.bare), "ove")
        self._write_manifest(version=self.v440_sha, branch="ove")
        self._seed_dl_workspace(self.v440_sha)

        qemu_ws = self._make_ws(rtos="zephyr", board="qemu-mps2-an500")
        self._cmd(qemu_ws, modify=True)
        repo = Path(zephyr.dev_copy(str(self.root)))

        # Push global patch commit + add unpushed local commit
        pushed_sha = _git(repo, "rev-parse", "HEAD")
        _git(repo, "push", "-q", "origin", "HEAD:ove")
        (repo / "kernel.c").write_text("int k(void) { return 7; }\n", encoding="utf-8")
        _git(repo, "add", "kernel.c")
        _git(repo, "commit", "-qm", "kernel: local only")

        out = self._cmd(qemu_ws, finish=True)
        self.assertIn(f"Pinned Zephyr {self.v440_sha} -> {pushed_sha}", out)
        self.assertEqual(load_manifest(str(self.root))["rtos"]["zephyr"]["version"], pushed_sha)
        patches = sorted(p.name for p in self.global_patches.glob("*.patch"))
        self.assertEqual(len(patches), 1)
        self.assertIn("local-only", patches[0])

        # Now push remaining commit too -> drops patch with "now in upstream"
        self._cmd(qemu_ws, modify=True)
        head_sha = _git(repo, "rev-parse", "HEAD")
        _git(repo, "push", "-q", "origin", "HEAD:ove")
        out2 = self._cmd(qemu_ws, finish=True)
        self.assertIn(f"Pinned Zephyr {pushed_sha} -> {head_sha}", out2)
        self.assertIn("removed 1 patch(es) now in upstream", out2)
        self.assertEqual(list(self.global_patches.glob("*.patch")), [])

    def test_finish_guards_dirty_detached_diverged_merge_empty_and_dirty_module(self):
        stm_ws = self._make_ws(rtos="zephyr", board="stm32f746g-discovery")
        self._cmd(stm_ws, modify=True)
        dev_ws = Path(zephyr.dev_workspace(str(self.root)))
        repo = Path(zephyr.dev_copy(str(self.root)))

        # No-op finish refused
        with self.assertLogs("ove", "ERROR"), self.assertRaises(SystemExit):
            self._cmd(stm_ws, finish=True)

        # Dirty Zephyr working tree refused
        (repo / "untracked.c").write_text("x\n", encoding="utf-8")
        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
            self._cmd(stm_ws, finish=True)
        self.assertIn("untracked.c", "\n".join(logs.output))
        (repo / "untracked.c").unlink()

        # Dirty non-Zephyr west module refused (while dirty symlinked lvgl is ignored)
        hal_mod = dev_ws / "modules/hal/stm32"
        _git(hal_mod, "init", "-q")
        _git(hal_mod, "add", "-A")
        _git(hal_mod, "commit", "-qm", "init hal")
        (hal_mod / "hal.c").write_text("/* dirty */\n", encoding="utf-8")
        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
            self._cmd(stm_ws, finish=True)
        self.assertIn("modules/hal/stm32", "\n".join(logs.output))
        _git(hal_mod, "checkout", "-q", "--", "hal.c")

        # Detached HEAD refused
        _git(repo, "checkout", "-q", "--detach", "HEAD")
        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
            self._cmd(stm_ws, finish=True)
        self.assertIn("detached", "\n".join(logs.output))
        _git(repo, "checkout", "-q", "ove/board/stm32f746g-discovery")

        # Empty commit refused
        _git(repo, "commit", "-q", "--allow-empty", "-m", "empty wip")
        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
            self._cmd(stm_ws, finish=True)
        self.assertIn("empty commit", "\n".join(logs.output))
        _git(repo, "reset", "-q", "--hard", "HEAD~1")

        # Merge commit refused
        _git(repo, "checkout", "-q", "-b", "side", "ove/global")
        (repo / "side.c").write_text("int s = 1;\n", encoding="utf-8")
        _git(repo, "add", "side.c")
        _git(repo, "commit", "-qm", "side commit")
        _git(repo, "checkout", "-q", "ove/board/stm32f746g-discovery")
        _git(repo, "merge", "-q", "--no-ff", "side", "-m", "merge side")
        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
            self._cmd(stm_ws, finish=True)
        self.assertIn("merge commit", "\n".join(logs.output))
        _git(repo, "reset", "-q", "--hard", "HEAD~1")
        _git(repo, "branch", "-D", "side")

        # Diverged child branch refused
        _git(repo, "reset", "-q", "--hard", "ove-base")
        (repo / "driver.c").write_text("int d(void) { return 55; }\n", encoding="utf-8")
        _git(repo, "add", "driver.c")
        _git(repo, "commit", "-qm", "diverged board commit")
        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
            self._cmd(stm_ws, finish=True)
        self.assertIn("diverged from ancestor layer", "\n".join(logs.output))

    def test_finish_validates_full_ancestor_chain_and_missing_parent(self):
        app_dir = self.root / "apps/c/demo"
        app_patches = app_dir / "patches/zephyr"
        app_patches.mkdir(parents=True)
        (app_patches / "0001-app.patch").write_text(
            _make_patch(self.upstream_work, "app.c", "int a(void) { return 7; }\n"),
            encoding="utf-8",
        )
        stm_app_ws = self._make_ws(rtos="zephyr", board="stm32f746g-discovery", app_dir=app_dir)
        self._cmd(stm_app_ws, modify=True)
        repo = Path(zephyr.dev_copy(str(self.root)))

        # (a) 3-level stack: modify ove/global and ove/app/<board>/<slug> while
        # ove/board/<board> stays untouched on the old ove/global -> must fail fast.
        _git(repo, "checkout", "-q", "ove/global")
        (repo / "kernel.c").write_text("int k(void) { return 12; }\n", encoding="utf-8")
        _git(repo, "add", "kernel.c")
        _git(repo, "commit", "-qm", "kernel: move global ahead")

        _git(repo, "checkout", "-q", "ove/app/stm32f746g-discovery/c-demo")
        (repo / "app.c").write_text("int a(void) { return 77; }\n", encoding="utf-8")
        _git(repo, "add", "app.c")
        _git(repo, "commit", "-qm", "app: stale board parent")

        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
            self._cmd(stm_app_ws, finish=True)
        msg = "\n".join(logs.output)
        self.assertIn("diverged from ancestor layer 'ove/global'", msg)

        # (b) Modified child branch whose parent branch was deleted -> must fail fast.
        _git(repo, "branch", "-D", "ove/board/stm32f746g-discovery")
        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
            self._cmd(stm_app_ws, finish=True)
        msg = "\n".join(logs.output)
        self.assertIn("requires ancestor branch 'ove/board/stm32f746g-discovery'", msg)

    def test_finish_strips_ove_refs_in_seeded_dl_and_prunes_on_remodify(self):
        app_dir = self.root / "apps/c/demo"
        app_patches = app_dir / "patches/zephyr"
        app_patches.mkdir(parents=True)
        (app_patches / "0001-app.patch").write_text(
            _make_patch(self.upstream_work, "app.c", "int a(void) { return 7; }\n"),
            encoding="utf-8",
        )
        other_app = self.root / "apps/c/plain"
        other_app.mkdir(parents=True)

        # Advance upstream to v4.4.1 with multiple annotated tags on the same commit,
        # including one ('a-rc-4.4.1') sorting lexicographically before 'v4.4.1'.
        (self.upstream_work / "VERSION").write_text("4.4.1\n", encoding="utf-8")
        _git(self.upstream_work, "add", "VERSION")
        _git(self.upstream_work, "commit", "-qm", "release: Zephyr 4.4.1")
        _git(self.upstream_work, "tag", "-a", "a-rc-4.4.1", "-m", "early-sort")
        _git(self.upstream_work, "tag", "-a", "v4.4.1-rc3", "-m", "rc3")
        _git(self.upstream_work, "tag", "-a", "zephyr-v4.4.1", "-m", "prefixed")
        _git(self.upstream_work, "tag", "-a", "v4.4.1", "-m", "v4.4.1")
        v441_sha = _git(self.upstream_work, "rev-parse", "HEAD")
        _git(self.upstream_work, "push", "-q", str(self.bare), "main",
             "refs/tags/a-rc-4.4.1", "refs/tags/v4.4.1-rc3",
             "refs/tags/zephyr-v4.4.1", "refs/tags/v4.4.1")

        # Enable coverLetter in dev repo to ensure --no-cover-letter guards export
        qemu_app_ws = self._make_ws(rtos="zephyr", board="qemu-mps2-an500", app_dir=app_dir)
        self._cmd(qemu_app_ws, modify=True)
        repo = Path(zephyr.dev_copy(str(self.root)))
        _git(repo, "config", "format.coverLetter", "true")
        _git(repo, "checkout", "-q", "ove/global")
        _git(repo, "fetch", "-q", "--tags", "origin")
        _git(repo, "rebase", "-q", "v4.4.1")

        out = self._cmd(self._make_ws(rtos="zephyr", board="qemu-mps2-an500"), finish=True)
        # Canonical release tag v4.4.1 beats v4.4.1-rc3 and zephyr-v4.4.1
        self.assertIn("Pinned Zephyr v4.4.0 -> v4.4.1", out)
        # No cover letter exported
        self.assertFalse(any("cover-letter" in p.name for p in self.global_patches.glob("*.patch")))

        # Seeded dl/zephyr-workspace-<new_hash>/zephyr has NO ove/* branches or ove-base tag
        new_dl_repo = self.root / "dl" / f"zephyr-workspace-{rev_hash('v4.4.1')}" / "zephyr"
        self.assertEqual(dev_tree._list_ove_branches(str(new_dl_repo)), [])
        self.assertEqual(_git(new_dl_repo, "tag", "-l", "ove-base"), "")

        # Delete output/dev/zephyr -> --modify (other app) -> ensure_dev_branch (patched app)
        shutil.rmtree(zephyr.dev_workspace(str(self.root)))
        other_ws = self._make_ws(rtos="zephyr", board="qemu-mps2-an500", app_dir=other_app)
        self._cmd(other_ws, modify=True)
        self.assertEqual(_git(repo, "rev-parse", "ove-base^{commit}"), v441_sha)

        zephyr.ensure_dev_branch(qemu_app_ws)
        self.assertEqual(_git(repo, "symbolic-ref", "--short", "HEAD"), "ove/app/global/c-demo")
        self.assertTrue(dev_tree._is_ancestor(str(repo), v441_sha, "HEAD"))
        self.assertIn("return 7;", (repo / "app.c").read_text(encoding="utf-8"))

    def test_finish_invalidates_untouched_sibling_sharing_patch_dir_and_modify_reports_existing(self):
        app_dir = self.root / "apps/c/demo"
        app_patches = app_dir / "patches/zephyr"
        app_patches.mkdir(parents=True)
        (app_patches / "0001-app.patch").write_text(
            _make_patch(self.upstream_work, "app.c", "int a(void) { return 7; }\n"),
            encoding="utf-8",
        )
        qemu_app_ws = self._make_ws(rtos="zephyr", board="qemu-mps2-an500", app_dir=app_dir)
        stm_app_ws = self._make_ws(rtos="zephyr", board="stm32f746g-discovery", app_dir=app_dir)

        # Materialize both sibling app branches
        self._cmd(qemu_app_ws, modify=True)
        zephyr.ensure_dev_branch(stm_app_ws)
        repo = Path(zephyr.dev_copy(str(self.root)))
        self.assertTrue(dev_tree._branch_exists(str(repo), "ove/app/global/c-demo"))
        self.assertTrue(dev_tree._branch_exists(str(repo), "ove/app/stm32f746g-discovery/c-demo"))

        # Edit ove/app/global/c-demo and finish while sibling stm32 branch stays untouched
        _git(repo, "checkout", "-q", "ove/app/global/c-demo")
        (repo / "app.c").write_text("int a(void) { return 99; }\n", encoding="utf-8")
        _git(repo, "add", "app.c")
        _git(repo, "commit", "-qm", "app: update return value")
        self._cmd(qemu_app_ws, finish=True)

        # Untouched sibling sharing apps/c/demo/patches/zephyr must be removed
        self.assertFalse(dev_tree._branch_exists(str(repo), "ove/app/stm32f746g-discovery/c-demo"))

        # Re-entering dev mode on STM32+demo recreates the sibling with the updated patch
        self._cmd(stm_app_ws, modify=True)
        self.assertEqual(_git(repo, "symbolic-ref", "--short", "HEAD"),
                         "ove/app/stm32f746g-discovery/c-demo")
        self.assertIn("return 99;", (repo / "app.c").read_text(encoding="utf-8"))

        # Delete ove/board/stm32f746g-discovery (simulating stale removal) and check
        # modify() on qemu only lists currently existing prepared branches
        _git(repo, "checkout", "-q", "ove/global")
        _git(repo, "branch", "-D", "ove/board/stm32f746g-discovery")
        out = self._cmd(self._make_ws(rtos="zephyr", board="qemu-mps2-an500"), modify=True)
        self.assertIn("(prepared: ove/global)", out)
        self.assertNotIn("ove/board/stm32f746g-discovery", out)

    def test_populate_branches_prunes_checked_out_stale_ove_branch(self):
        self._cmd(self._make_ws(), modify=True)
        repo = Path(zephyr.dev_copy(str(self.root)))
        # Create and check out a stale ove/* branch not in discover_stacks()
        _git(repo, "checkout", "-q", "-b", "ove/board/obsolete-board")
        stacks = zephyr.discover_stacks(str(self.root))
        dev_tree._populate_branches(str(self.root), zephyr.SPEC, str(repo),
                                    self.v440_sha, stacks)
        self.assertFalse(dev_tree._branch_exists(str(repo), "ove/board/obsolete-board"))
        self.assertTrue(dev_tree._branch_exists(str(repo), "ove/global"))
        self.assertTrue(dev_tree._branch_exists(str(repo), "ove/board/stm32f746g-discovery"))

    def test_finish_detaches_and_deletes_unmodified_child_when_global_deleted(self):
        _git(self.upstream_work, "checkout", "-q", "-B", "ove", "v4.4.0")
        _git(self.upstream_work, "push", "-q", str(self.bare), "ove")
        self._write_manifest(version=self.v440_sha, branch="ove")
        self._seed_dl_workspace(self.v440_sha)

        stm_ws = self._make_ws(rtos="zephyr", board="stm32f746g-discovery")
        self._cmd(stm_ws, modify=True)
        repo = Path(zephyr.dev_copy(str(self.root)))
        # Push the unmodified child branch tip to origin/ove, then delete ove/global.
        child_tip = _git(repo, "rev-parse", "HEAD")
        _git(repo, "push", "-q", "origin", "HEAD:ove")
        _git(repo, "branch", "-D", "ove/global")

        out = self._cmd(stm_ws, finish=True)
        self.assertIn(f"Pinned Zephyr {self.v440_sha} -> {child_tip}", out)
        self.assertFalse(dev_tree._branch_exists(str(repo), "ove/board/stm32f746g-discovery"))
        self.assertIsNone(dev_tree._current_branch(str(repo)))
        self.assertEqual(_git(repo, "rev-parse", "HEAD"), child_tip)
        self.assertFalse(zephyr.is_dev_mode(str(self.root)))

    def test_pinned_zephyr_dir_missing_manifest_fallback(self):
        ws = self._make_ws(rtos="zephyr", board="qemu-mps2-an500")
        ws.ws_dl_dir = str(self.root / "ws-dl")
        fallback = os.path.join(ws.ws_dl_dir, "zephyr-workspace", "zephyr")
        pinned = os.path.join(zephyr.pinned_workspace(str(self.root)), "zephyr")

        self.assertEqual(zephyr.pinned_zephyr_dir(ws), pinned)

        # Missing manifest -> fallback
        (self.root / "manifest.yaml").unlink()
        invalidate_manifest_cache(str(self.root))
        self.assertEqual(zephyr.pinned_zephyr_dir(ws), fallback)


class ZephyrIntegrationWiringTest(_ZephyrFixture):
    def test_build_zephyr_uses_dev_branch_and_logs_once(self):
        stm_ws = self._make_ws(rtos="zephyr", board="stm32f746g-discovery")
        (self.root / "boards/stm32f746g-discovery/board.yaml").write_text(
            "rtos:\n  zephyr:\n    board: stm32f746g_disco\n", encoding="utf-8")
        self._cmd(self._make_ws(), modify=True)  # starts on ove/global
        repo = Path(zephyr.dev_copy(str(self.root)))
        seen_env = {}

        def fake_run(cmd, env=None, **_kwargs):
            if "--cmake-only" in cmd:
                seen_env.update(env or {})

        with mock.patch("ove.build.venv"), \
                mock.patch("ove.download.download_zephyr_sdk", return_value="sdk"), \
                mock.patch("ove.download.zephyr_sdk_env", side_effect=lambda env, _: dict(env)), \
                mock.patch("ove.rtos_menuconfig.write_zephyr_merged_conf", return_value=None), \
                mock.patch("ove.build.yaml_zephyr_board", return_value="stm32f746g_disco"), \
                mock.patch("ove.build.run", side_effect=fake_run), \
                mock.patch("ove.build._shared_patched_tree") as shared, \
                mock.patch("ove.build._check_source_trees_unchanged"), \
                mock.patch("ove.build._create_run_or_flash_script"), \
                self.assertLogs("ove", "INFO") as logs:
            build._preflight_check(stm_ws)
            build.build_zephyr(stm_ws)

        shared.assert_not_called()
        self.assertEqual(seen_env["ZEPHYR_BASE"], str(repo))
        self.assertEqual(_git(repo, "symbolic-ref", "--short", "HEAD"),
                         "ove/board/stm32f746g-discovery")
        dev_lines = [line for line in logs.output if "Zephyr dev mode: building from" in line]
        self.assertEqual(len(dev_lines), 1)

    def test_preflight_allows_zephyr_dev_mode_without_dl_workspace(self):
        stm_ws = self._make_ws(rtos="zephyr", board="stm32f746g-discovery")
        (self.root / "boards/stm32f746g-discovery/board.yaml").write_text(
            "rtos:\n  zephyr:\n    board: stm32f746g_disco\n", encoding="utf-8")
        self._cmd(stm_ws, modify=True)
        stm_ws.ws_dl_dir = str(self.root / "empty-dl")
        os.makedirs(stm_ws.ws_dl_dir)
        build._preflight_check(stm_ws)

    def test_pinned_menuconfig_uses_shared_patched_worktree(self):
        stm_ws = self._make_ws(rtos="zephyr", board="stm32f746g-discovery")
        Path(stm_ws.gen_dir).mkdir(parents=True, exist_ok=True)
        z_cfg = Path(stm_ws.build_dir) / "firmware/zephyr/.config"
        seen_env = {}

        def fake_menu_run(cmd, env=None, **_kwargs):
            seen_env.update(env or {})
            z_cfg.parent.mkdir(parents=True, exist_ok=True)
            z_cfg.write_text("CONFIG_FOO=y\n", encoding="utf-8")
            return SimpleNamespace(returncode=0)

        with mock.patch("ove.rtos_menuconfig.venv"), \
                mock.patch("ove.download.download_zephyr_sdk", return_value="sdk"), \
                mock.patch("ove.download.zephyr_sdk_env", side_effect=lambda env, _: dict(env)), \
                mock.patch.object(rtos_menuconfig, "yaml_zephyr_board",
                                  return_value="stm32f746g_disco"), \
                mock.patch.object(rtos_menuconfig, "merge_rtos_config_layers",
                                  return_value=str(self.root / "merged.conf")), \
                mock.patch.object(rtos_menuconfig, "run", side_effect=fake_menu_run):
            rtos_menuconfig._run_zephyr_menuconfig(stm_ws, {})

        # Pinned menuconfig must use the shared patched worktree (with global + board patches applied)
        zbase = Path(seen_env["ZEPHYR_BASE"])
        self.assertIn(".ove-worktrees", str(zbase))
        self.assertIn("return 1;", (zbase / "kernel.c").read_text(encoding="utf-8"))
        self.assertIn("return 42;", (zbase / "driver.c").read_text(encoding="utf-8"))

    def test_test_i2c_retirement_zephyr_invalidates_arm_cache_on_mode_switch(self):
        out_dir = self.root / "output"
        arm_build = out_dir / "tests/i2c_async_zephyr_arm"
        arm_build.mkdir(parents=True)
        pinned_zbase = Path(zephyr.pinned_workspace(str(self.root))) / "zephyr"
        (arm_build / "CMakeCache.txt").write_text(
            f"ZEPHYR_BASE:PATH={pinned_zbase}\n", encoding="utf-8")
        (arm_build / "stale_artifact").write_text("old\n", encoding="utf-8")

        # Turn dev mode on -> test_i2c_retirement_zephyr must see real dev ZEPHYR_BASE
        # and wipe the stale ARM build directory!
        self._cmd(self._make_ws(), modify=True)
        dev_zbase = Path(zephyr.dev_copy(str(self.root)))
        seen_env = {}

        def fake_run(cmd, env=None, **_kwargs):
            seen_env.update(env or {})

        with mock.patch.object(ove_test, "_run_zephyr_native_sim",
                               return_value=ove_test.TestResults(suite="i2c", passed=1)), \
                mock.patch.object(ove_test, "_zephyr_sdk_build_env", return_value={}), \
                mock.patch.object(ove_test.venv, "bin_path", return_value="west"), \
                mock.patch.object(ove_test, "run", side_effect=fake_run), \
                mock.patch.object(ove_test, "_run_owned_test_process", return_value=0):
            res = ove_test.test_i2c_retirement_zephyr(str(self.root), str(out_dir))

        self.assertEqual(res.failed, 0)
        self.assertEqual(seen_env["ZEPHYR_BASE"], str(dev_zbase))
        self.assertFalse((arm_build / "stale_artifact").exists())

    def test_test_suite_uses_active_dev_tree_without_switching_branches(self):
        stm_ws = self._make_ws(rtos="zephyr", board="stm32f746g-discovery")
        self._cmd(stm_ws, modify=True)
        repo = Path(zephyr.dev_copy(str(self.root)))
        (repo / "driver.c").write_text("int d(void) { return 123; }\n", encoding="utf-8")
        ws_dir = ove_test._resolve_zephyr_test_workspace(str(self.root), "west")
        self.assertEqual(ws_dir, zephyr.dev_workspace(str(self.root)))
        self.assertEqual(_git(repo, "symbolic-ref", "--short", "HEAD"),
                         "ove/board/stm32f746g-discovery")

    def test_dev_menuconfig_flash_and_board_tool_import(self):
        stm_ws = self._make_ws(rtos="zephyr", board="stm32f746g-discovery")
        Path(stm_ws.gen_dir).mkdir(parents=True, exist_ok=True)
        self._cmd(self._make_ws(), modify=True)  # starts on ove/global
        repo = Path(zephyr.dev_copy(str(self.root)))

        z_cfg = Path(stm_ws.build_dir) / "firmware/zephyr/.config"
        seen_menu_env = {}

        def fake_menu_run(cmd, env=None, **_kwargs):
            seen_menu_env.update(env or {})
            z_cfg.parent.mkdir(parents=True, exist_ok=True)
            z_cfg.write_text("CONFIG_FOO=y\n", encoding="utf-8")
            return SimpleNamespace(returncode=0)

        with mock.patch("ove.rtos_menuconfig.venv"), \
                mock.patch("ove.download.download_zephyr_sdk", return_value="sdk"), \
                mock.patch("ove.download.zephyr_sdk_env", side_effect=lambda env, _: dict(env)), \
                mock.patch.object(rtos_menuconfig, "yaml_zephyr_board",
                                  return_value="stm32f746g_disco"), \
                mock.patch.object(rtos_menuconfig, "merge_rtos_config_layers",
                                  return_value=str(self.root / "merged.conf")), \
                mock.patch.object(rtos_menuconfig, "run", side_effect=fake_menu_run), \
                self.assertLogs("ove", "INFO") as logs:
            rtos_menuconfig._run_zephyr_menuconfig(stm_ws, {})

        self.assertEqual(seen_menu_env["ZEPHYR_BASE"], str(repo))
        self.assertEqual(_git(repo, "symbolic-ref", "--short", "HEAD"),
                         "ove/board/stm32f746g-discovery")
        dev_lines = [line for line in logs.output if "Zephyr dev mode: building from" in line]
        self.assertEqual(len(dev_lines), 1)

        seen_flash_env = {}
        with mock.patch.object(ove_run, "Workspace", lambda: stm_ws), \
                mock.patch.object(ove_run, "_check_image_identity"), \
                mock.patch.object(ove_run.subprocess, "run",
                                  side_effect=lambda cmd, env=None: seen_flash_env.update(env or {})):
            stm_ws.require_config = mock.Mock()
            ove_run.cmd_flash(SimpleNamespace(force=False))
        self.assertEqual(seen_flash_env["ZEPHYR_BASE"], str(repo))

        # board_tool._import_zephyr resolves dev copy in dev mode and pinned dir otherwise
        spec = importlib.util.spec_from_file_location(
            "board_tool_under_test", str(ROOT / "config/scripts/board_tool.py"))
        board_tool = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(board_tool)

        captured = {}
        with mock.patch.object(board_tool, "ove_dir", return_value=str(self.root)), \
                mock.patch.object(board_tool, "_configure_zephyr",
                                  side_effect=lambda zb, _b: (
                                      captured.setdefault("zbase", zb),
                                      (_ for _ in ()).throw(RuntimeError("stop-after-resolve")),
                                  )):
            with self.assertRaisesRegex(RuntimeError, "stop-after-resolve"):
                board_tool._import_zephyr(SimpleNamespace(
                    zephyr_base=None, board="stm32f746g_disco",
                    ove_name=None, non_interactive=True, overwrite=False))
        self.assertEqual(captured["zbase"], str(repo))

        self._cmd(self._make_ws(), reset=True)
        captured_pinned = {}
        with mock.patch.object(board_tool, "ove_dir", return_value=str(self.root)), \
                mock.patch.object(board_tool, "_configure_zephyr",
                                  side_effect=lambda zb, _b: (
                                      captured_pinned.setdefault("zbase", zb),
                                      (_ for _ in ()).throw(RuntimeError("stop-after-resolve")),
                                  )):
            with self.assertRaisesRegex(RuntimeError, "stop-after-resolve"):
                board_tool._import_zephyr(SimpleNamespace(
                    zephyr_base=None, board="stm32f746g_disco",
                    ove_name=None, non_interactive=True, overwrite=False))
        self.assertEqual(captured_pinned["zbase"], zephyr.zephyr_dir(str(self.root)))

    def test_doctor_clean_sources_download_and_completion(self):
        def check_zephyr():
            with mock.patch.object(doctor, "find_ove_dir", return_value=str(self.root)):
                res = doctor._checks()
            return next(r for r in res if r["name"] == "dl:zephyr")

        self.assertEqual(check_zephyr()["status"], "OK")

        # Dev mode enabled but output/dev/zephyr/ missing -> doctor warns, download returns False
        sw = Path(zephyr.switch_path(str(self.root)))
        sw.parent.mkdir(parents=True)
        sw.touch()
        missing_res = check_zephyr()
        self.assertEqual(missing_res["status"], "WARN")
        self.assertIn("output/dev/zephyr/zephyr/", missing_res["detail"])

        with mock.patch.object(download.subprocess, "run") as dl_run, \
                self.assertLogs("ove", "ERROR"):
            ok = download.download_zephyr(
                {},
                str(self.root / "dl"),
                str(self.root / "output/ws/build"),
                ove_dir=str(self.root),
                manifest=load_manifest(str(self.root)),
            )
        self.assertFalse(ok)
        dl_run.assert_not_called()

        sw.unlink()
        self._cmd(self._make_ws(), modify=True)
        dev_res = check_zephyr()
        self.assertEqual(dev_res["status"], "OK")
        self.assertEqual(dev_res["version"], "dev mode")

        stale = self.root / "dl/zephyr-workspace-deadbeef"
        stale.mkdir(parents=True)
        self.assertEqual(download.discard_old_zephyr_trees(str(self.root), str(self.root / "dl")), 1)
        self.assertFalse(stale.exists())
        self.assertTrue(Path(zephyr.pinned_workspace(str(self.root))).is_dir())

        for shell in ("bash", "zsh", "fish"):
            with contextlib.redirect_stdout(io.StringIO()) as out:
                completion._emit(shell)
            self.assertIn("zephyr", out.getvalue())

        with mock.patch("ove.workspace.Workspace", return_value=self.ws), \
                mock.patch("ove.build.discard_unreferenced_source_trees", return_value=0), \
                mock.patch("ove.download.discard_old_buildroot_trees", return_value=0), \
                mock.patch("ove.download.discard_old_lxp_trees", return_value=0), \
                mock.patch("ove.download.discard_old_zephyr_trees", return_value=2) as dz, \
                self.assertLogs("ove", "INFO"):
            _cmd_clean(SimpleNamespace(dist=False, all=False, sources=True))
        dz.assert_called_once()

        with mock.patch.object(download, "_ensure_lvgl", return_value=True) as ensure_lvgl, \
                mock.patch.object(download.subprocess, "run") as dl_run:
            ok = download.download_zephyr(
                {},
                str(self.root / "dl"),
                str(self.root / "output/ws/build"),
                ove_dir=str(self.root),
                manifest=load_manifest(str(self.root)),
            )
        self.assertTrue(ok)
        dl_run.assert_not_called()
        ensure_lvgl.assert_called_once()
        self.assertEqual(ensure_lvgl.call_args.args[3], zephyr.dev_workspace(str(self.root)))
        self.assertEqual(ensure_lvgl.call_args.kwargs, {"replace_dir": False})

        # Without mocking _ensure_lvgl: download_zephyr in dev mode preserves a
        # real modules/lib/gui/lvgl checkout with uncommitted files.
        dev_ws = Path(zephyr.dev_workspace(str(self.root)))
        dev_lvgl = dev_ws / "modules/lib/gui/lvgl"
        if dev_lvgl.is_symlink():
            dev_lvgl.unlink()
        dev_lvgl.mkdir(parents=True, exist_ok=True)
        uncommitted = dev_lvgl / "wip.c"
        uncommitted.write_text("// uncommitted work\n", encoding="utf-8")

        def fake_clone(_url, _tag, dest, _name, submodules=None):
            os.makedirs(dest, exist_ok=True)
            return True

        with mock.patch.object(download, "git_clone", side_effect=fake_clone):
            ok = download.download_zephyr(
                {},
                str(self.root / "dl"),
                str(self.root / "output/ws/build"),
                ove_dir=str(self.root),
                manifest=load_manifest(str(self.root)),
            )
        self.assertTrue(ok)
        self.assertFalse(dev_lvgl.is_symlink())
        self.assertTrue(uncommitted.is_file())


if __name__ == "__main__":
    unittest.main()
