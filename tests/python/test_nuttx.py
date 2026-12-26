# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Tests for NuttX kernel & apps dev mode, layered branches, finish, and wiring."""

import contextlib
import importlib.util
import io
import json
import os
import stat
import subprocess
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

from ove_config_cmake import evaluate
from ove import (
    board as ove_board,
    build,
    completion,
    dev_tree,
    doctor,
    download,
    nuttx,
    patch_tree,
    rtos_menuconfig,
)
from ove.cli import _cmd_clean
from ove.testing import rtos_sim as ove_test
from ove.configure import templates as cfg_templates
from ove.manifest import invalidate_manifest_cache, load_manifest
from ove.utils import rev_hash
from ove.workspace import WORKSPACE_DIR_ENV, Workspace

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


class _NuttxFixture(unittest.TestCase):
    """Temporary oveRTOS tree with bare upstream NuttX kernel and apps repos."""

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.addCleanup(lambda: invalidate_manifest_cache(str(self.root)))

        # Upstream NuttX kernel + bare remote
        self.kernel_work = self.root / "upstream-nuttx-work"
        self.kernel_bare = self.root / "upstream-nuttx.git"
        self.kernel_work.mkdir()
        _git(self.kernel_work, "init", "-q", "-b", "master")
        (self.kernel_work / "sched.c").write_text("int s(void) { return 0; }\n", encoding="utf-8")
        (self.kernel_work / "board.c").write_text("int b(void) { return 0; }\n", encoding="utf-8")
        (self.kernel_work / "app_hook.c").write_text("int h(void) { return 0; }\n", encoding="utf-8")
        (self.kernel_work / "include").mkdir()
        (self.kernel_work / "include/nuttx.h").write_text("/* nuttx */\n", encoding="utf-8")
        (self.kernel_work / "libs/libm/openlibm/include").mkdir(parents=True)
        (self.kernel_work / "libs/libm/openlibm/include/math.h").write_text("/* math */\n", encoding="utf-8")
        _git(self.kernel_work, "add", "-A")
        _git(self.kernel_work, "commit", "-qm", "release: nuttx-12.12.0")
        _git(self.kernel_work, "tag", "-a", "nuttx-12.12.0", "-m", "nuttx-12.12.0")
        self.kernel_base_sha = _git(self.kernel_work, "rev-parse", "HEAD")
        _git(self.root, "clone", "-q", "--bare", str(self.kernel_work), str(self.kernel_bare))

        # Upstream NuttX apps + bare remote
        self.apps_work = self.root / "upstream-apps-work"
        self.apps_bare = self.root / "upstream-apps.git"
        self.apps_work.mkdir()
        _git(self.apps_work, "init", "-q", "-b", "master")
        (self.apps_work / "nsh.c").write_text("int nsh(void) { return 0; }\n", encoding="utf-8")
        (self.apps_work / "tool.c").write_text("int tool(void) { return 0; }\n", encoding="utf-8")
        _git(self.apps_work, "add", "-A")
        _git(self.apps_work, "commit", "-qm", "release: nuttx-12.12.0")
        _git(self.apps_work, "tag", "-a", "nuttx-12.12.0", "-m", "nuttx-12.12.0")
        self.apps_base_sha = _git(self.apps_work, "rev-parse", "HEAD")
        _git(self.root, "clone", "-q", "--bare", str(self.apps_work), str(self.apps_bare))

        # Kernel patch layers: 1 global patch, 1 STM32 board patch
        self.kernel_global_patches = self.root / "config/patches/nuttx"
        self.kernel_global_patches.mkdir(parents=True)
        (self.kernel_global_patches / "0001-sched-fix.patch").write_text(
            _make_patch(
                self.kernel_work,
                "sched.c",
                "int s(void) { return 1; }\n",
                header="Subject: [PATCH] sched: global fix",
            ),
            encoding="utf-8",
        )
        self.kernel_board_patches = self.root / "boards/stm32f746g-discovery/nuttx/patches"
        self.kernel_board_patches.mkdir(parents=True)
        (self.kernel_board_patches / "0001-stm32-board.patch").write_text(
            _make_patch(
                self.kernel_work,
                "board.c",
                "int b(void) { return 42; }\n",
            ),
            encoding="utf-8",
        )
        (self.root / "boards/stm32f746g-discovery/board.yaml").write_text(
            "rtos:\n  nuttx:\n    board: stm32f746g-disco\n    config: nsh\n",
            encoding="utf-8",
        )
        (self.root / "boards/qemu-mps2-an500/nuttx").mkdir(parents=True)
        (self.root / "boards/qemu-mps2-an500/board.yaml").write_text(
            "rtos:\n  nuttx:\n    board: mps2-an500\n    config: nsh\n",
            encoding="utf-8",
        )

        # Apps patch layer: 1 global patch
        self.apps_global_patches = self.root / "config/patches/nuttx-apps"
        self.apps_global_patches.mkdir(parents=True)
        (self.apps_global_patches / "0001-nsh-hook.patch").write_text(
            _make_patch(
                self.apps_work,
                "nsh.c",
                "int nsh(void) { return 1; }\n",
                header="Subject: [PATCH] nsh: external hook",
            ),
            encoding="utf-8",
        )

        self._write_manifest()
        self.dl_kernel = self._seed_dl("nuttx", "nuttx-12.12.0", self.kernel_bare)
        self.dl_apps = self._seed_dl("nuttx-apps", "nuttx-12.12.0", self.apps_bare)
        self.ws = self._make_ws()

    def _write_manifest(self, *, kernel_ver="nuttx-12.12.0", apps_ver="nuttx-12.12.0",
                        kernel_branch=None, apps_branch=None):
        kb = f'      branch: "{kernel_branch}"\n' if kernel_branch else ""
        ab = f'      branch: "{apps_branch}"\n' if apps_branch else ""
        (self.root / "manifest.yaml").write_text(
            "rtos:\n"
            "  nuttx:\n"
            "    kernel:\n"
            f'      version: "{kernel_ver}"\n'
            f"{kb}"
            f'      url: "file://{self.kernel_bare}"\n'
            "    apps:\n"
            f'      version: "{apps_ver}"\n'
            f"{ab}"
            f'      url: "file://{self.apps_bare}"\n'
            "libraries:\n"
            "  lvgl:\n"
            '    version: "v9.5.0"\n'
            '    url: "https://example.invalid/lvgl.git"\n'
            "  cmsis5:\n"
            '    version: "5.9.0"\n'
            '    url: "https://example.invalid/cmsis5.git"\n'
            "  cmsis-dsp:\n"
            '    version: "v1.17.0"\n'
            '    url: "https://example.invalid/cmsis-dsp.git"\n',
            encoding="utf-8",
        )
        invalidate_manifest_cache(str(self.root))

    def _seed_dl(self, prefix, version, bare):
        dest = self.root / "dl" / f"{prefix}-{rev_hash(version)}"
        if not dest.exists():
            _git(self.root, "clone", "-q", f"file://{bare}", str(dest))
            _git(dest, "checkout", "-q", version)
        return dest

    def _make_ws(self, *, rtos=None, board=None, app_dir=None, config=None):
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
            config=dict(config or {}),
            toolchain_env=dict,
            require_config=lambda: None,
        )

    def _cmd(self, ws=None, *, apps=False, modify=False, reset=False, finish=False):
        ws = ws or self.ws
        with mock.patch.object(nuttx, "Workspace", lambda: ws), \
                contextlib.redirect_stdout(io.StringIO()) as out:
            nuttx.cmd_nuttx(SimpleNamespace(
                apps=apps, modify=modify, reset=reset, finish=finish))
        return out.getvalue()


class NuttxModifyResetStatusAndBranchTest(_NuttxFixture):
    def test_modify_reset_and_status_for_kernel_and_apps_independently(self):
        # Initial status shows both kernel and apps as pinned with [--apps] hint
        status0 = self._cmd(self._make_ws())
        self.assertIn("NuttX mode: pinned", status0)
        self.assertIn("NuttX apps mode: pinned", status0)
        self.assertIn("ove nuttx [--apps] --modify", status0)

        # Enable kernel dev mode only
        stm_ws = self._make_ws(rtos="nuttx", board="stm32f746g-discovery")
        out_k = self._cmd(stm_ws, modify=True)
        self.assertIn("Active branch: ove/board/stm32f746g-discovery", out_k)
        self.assertTrue(nuttx.is_dev_mode(str(self.root)))
        self.assertFalse(nuttx.is_apps_dev_mode(str(self.root)))
        k_repo = Path(nuttx.dev_copy(str(self.root)))
        self.assertEqual(_git(k_repo, "symbolic-ref", "--short", "HEAD"),
                         "ove/board/stm32f746g-discovery")
        self.assertIn("return 1;", (k_repo / "sched.c").read_text(encoding="utf-8"))
        self.assertIn("return 42;", (k_repo / "board.c").read_text(encoding="utf-8"))

        # Enable apps dev mode with --apps
        out_a = self._cmd(stm_ws, apps=True, modify=True)
        self.assertIn("Active branch: ove/global", out_a)
        self.assertTrue(nuttx.is_apps_dev_mode(str(self.root)))
        a_repo = Path(nuttx.apps_dev_copy(str(self.root)))
        self.assertEqual(_git(a_repo, "symbolic-ref", "--short", "HEAD"), "ove/global")
        self.assertIn("return 1;", (a_repo / "nsh.c").read_text(encoding="utf-8"))

        # Status without --apps reports both; status with --apps reports apps alone
        status_both = self._cmd(stm_ws)
        self.assertIn("NuttX mode: dev", status_both)
        self.assertIn("NuttX apps mode: dev", status_both)
        self.assertIn("branch: ove/board/stm32f746g-discovery (clean)", status_both)
        self.assertIn("branch: ove/global (clean)", status_both)

        status_apps = self._cmd(stm_ws, apps=True)
        self.assertNotIn("NuttX mode:", status_apps)
        self.assertIn("NuttX apps mode: dev", status_apps)
        self.assertIn("ove nuttx --apps --modify", status_apps)

        # Reset apps leaves kernel in dev mode
        self._cmd(stm_ws, apps=True, reset=True)
        self.assertFalse(nuttx.is_apps_dev_mode(str(self.root)))
        self.assertTrue(nuttx.is_dev_mode(str(self.root)))
        self.assertTrue(a_repo.is_dir())

        # Reset kernel turns kernel dev mode off
        self._cmd(stm_ws, reset=True)
        self.assertFalse(nuttx.is_dev_mode(str(self.root)))
        self.assertTrue(k_repo.is_dir())

    def test_layered_branches_auto_switch_warning_dirty_and_custom_branch(self):
        app_dir = self.root / "apps/c/demo"
        app_patches = app_dir / "patches/nuttx"
        app_patches.mkdir(parents=True)
        (app_patches / "0001-app-hook.patch").write_text(
            _make_patch(self.kernel_work, "app_hook.c", "int h(void) { return 7; }\n"),
            encoding="utf-8",
        )

        qemu_ws = self._make_ws(rtos="nuttx", board="qemu-mps2-an500")
        stm_ws = self._make_ws(rtos="nuttx", board="stm32f746g-discovery")
        stm_app_ws = self._make_ws(rtos="nuttx", board="stm32f746g-discovery", app_dir=app_dir)

        self._cmd(qemu_ws, modify=True)
        repo = Path(nuttx.dev_copy(str(self.root)))
        self.assertEqual(_git(repo, "symbolic-ref", "--short", "HEAD"), "ove/global")

        # Auto-switch creates ove/app/<board>/<slug> on demand
        nuttx.ensure_dev_branch(stm_app_ws)
        self.assertEqual(_git(repo, "symbolic-ref", "--short", "HEAD"),
                         "ove/app/stm32f746g-discovery/c-demo")
        self.assertIn("return 42;", (repo / "board.c").read_text(encoding="utf-8"))
        self.assertIn("return 7;", (repo / "app_hook.c").read_text(encoding="utf-8"))

        # Dirty working tree blocks switching
        (repo / "app_hook.c").write_text("int h(void) { return 9; }\n", encoding="utf-8")
        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
            nuttx.ensure_dev_branch(qemu_ws)
        self.assertIn("app_hook.c", "\n".join(logs.output))

        # Commit change -> switching warns about commit being left behind
        _git(repo, "add", "app_hook.c")
        _git(repo, "commit", "-qm", "app: wip tweak")
        with self.assertLogs("ove", "WARNING") as logs:
            nuttx.ensure_dev_branch(stm_ws)
        warn = "\n".join(logs.output)
        self.assertIn("leaving 1 committed change(s)", warn)
        self.assertIn("app: wip tweak", warn)
        self.assertEqual(_git(repo, "symbolic-ref", "--short", "HEAD"),
                         "ove/board/stm32f746g-discovery")

        # Detached HEAD and custom branch are left untouched by ensure_dev_branch
        _git(repo, "checkout", "-q", "--detach", "HEAD")
        with self.assertLogs("ove", "INFO"):
            nuttx.ensure_dev_branch(qemu_ws)
        self.assertIsNone(dev_tree._current_branch(str(repo)))

        _git(repo, "checkout", "-q", "-b", "my-nuttx-topic")
        with self.assertLogs("ove", "INFO"):
            nuttx.ensure_dev_branch(qemu_ws)
        self.assertEqual(_git(repo, "symbolic-ref", "--short", "HEAD"), "my-nuttx-topic")

    def test_pinned_dir_missing_manifest_fallback(self):
        ws = self._make_ws(rtos="nuttx", board="qemu-mps2-an500")
        ws.ws_dl_dir = str(self.root / "ws-dl")
        self.assertEqual(nuttx.pinned_nuttx_dir(ws), str(self.dl_kernel))
        self.assertEqual(nuttx.pinned_apps_dir(ws), str(self.dl_apps))

        (self.root / "manifest.yaml").unlink()
        invalidate_manifest_cache(str(self.root))
        self.assertEqual(nuttx.pinned_nuttx_dir(ws), os.path.join(ws.ws_dl_dir, "nuttx"))
        self.assertEqual(nuttx.pinned_apps_dir(ws), os.path.join(ws.ws_dl_dir, "nuttx-apps"))


class NuttxFinishTest(_NuttxFixture):
    def test_finish_prefers_canonical_nuttx_tag_over_rc_and_prefixed_tags(self):
        # Advance upstream kernel with competing tags on the same commit
        (self.kernel_work / "sched.c").write_text("int s(void) { return 0; } /* 12.13 */\n", encoding="utf-8")
        _git(self.kernel_work, "add", "sched.c")
        _git(self.kernel_work, "commit", "-qm", "release: nuttx-12.13.0")
        _git(self.kernel_work, "tag", "-a", "a-rc-12.13.0", "-m", "lex-first")
        _git(self.kernel_work, "tag", "-a", "nuttx-12.13.0-RC0", "-m", "rc0")
        _git(self.kernel_work, "tag", "-a", "nuttx-12.13.0", "-m", "release")
        rel_sha = _git(self.kernel_work, "rev-parse", "HEAD")
        _git(self.kernel_work, "push", "-q", str(self.kernel_bare), "master",
             "refs/tags/a-rc-12.13.0", "refs/tags/nuttx-12.13.0-RC0",
             "refs/tags/nuttx-12.13.0")

        qemu_ws = self._make_ws(rtos="nuttx", board="qemu-mps2-an500")
        self._cmd(qemu_ws, modify=True)
        repo = Path(nuttx.dev_copy(str(self.root)))
        _git(repo, "fetch", "-q", "--tags", "origin")
        _git(repo, "reset", "-q", "--hard", "nuttx-12.13.0")
        (repo / "sched.c").write_text("int s(void) { return 1; } /* 12.13 */\n", encoding="utf-8")
        _git(repo, "add", "sched.c")
        _git(repo, "commit", "-qm", "sched: global fix on 12.13")

        out = self._cmd(qemu_ws, finish=True)
        self.assertIn("Pinned NuttX nuttx-12.12.0 -> nuttx-12.13.0", out)
        manifest = load_manifest(str(self.root))
        self.assertEqual(manifest["rtos"]["nuttx"]["kernel"]["version"], "nuttx-12.13.0")
        self.assertEqual(manifest["rtos"]["nuttx"]["apps"]["version"], "nuttx-12.12.0")

        seeded = self.root / "dl" / f"nuttx-{rev_hash('nuttx-12.13.0')}"
        self.assertTrue(seeded.is_dir())
        self.assertEqual(_git(seeded, "rev-parse", "HEAD"), rel_sha)
        self.assertEqual(len(list(self.kernel_global_patches.glob("*.patch"))), 1)

    def test_finish_exports_kernel_board_and_apps_global_patches(self):
        stm_ws = self._make_ws(rtos="nuttx", board="stm32f746g-discovery")

        # Kernel board patch export
        self._cmd(stm_ws, modify=True)
        k_repo = Path(nuttx.dev_copy(str(self.root)))
        (k_repo / "board.c").write_text("int b(void) { return 99; }\n", encoding="utf-8")
        _git(k_repo, "add", "board.c")
        _git(k_repo, "commit", "-qm", "stm32: tune clock")

        out_k = self._cmd(stm_ws, finish=True)
        self.assertIn("Exported NuttX patches:", out_k)
        self.assertEqual(len(list(self.kernel_board_patches.glob("*.patch"))), 2)
        self.assertEqual(len(list(self.kernel_global_patches.glob("*.patch"))), 1)

        # Apps global patch export
        self._cmd(stm_ws, apps=True, modify=True)
        a_repo = Path(nuttx.apps_dev_copy(str(self.root)))
        (a_repo / "tool.c").write_text("int tool(void) { return 5; }\n", encoding="utf-8")
        _git(a_repo, "add", "tool.c")
        _git(a_repo, "commit", "-qm", "tool: add helper")

        out_a = self._cmd(stm_ws, apps=True, finish=True)
        self.assertIn("Exported NuttX apps patches:", out_a)
        exported_apps = sorted(p.name for p in self.apps_global_patches.glob("*.patch"))
        self.assertEqual(len(exported_apps), 2)
        self.assertTrue(any("tool-add-helper" in n for n in exported_apps))
        self.assertFalse(nuttx.is_apps_dev_mode(str(self.root)))

    def test_finish_fork_partial_push_and_absorbed_patch_removal(self):
        _git(self.apps_work, "checkout", "-q", "-B", "overtos", "nuttx-12.12.0")
        _git(self.apps_work, "push", "-q", str(self.apps_bare), "overtos")
        self._write_manifest(apps_ver=self.apps_base_sha, apps_branch="overtos")
        self._seed_dl("nuttx-apps", self.apps_base_sha, self.apps_bare)

        ws = self._make_ws(rtos="nuttx", board="qemu-mps2-an500")
        self._cmd(ws, apps=True, modify=True)
        a_repo = Path(nuttx.apps_dev_copy(str(self.root)))

        # Push initial global patch commit, keep a second commit unpushed
        pushed_sha = _git(a_repo, "rev-parse", "HEAD")
        _git(a_repo, "push", "-q", "origin", "HEAD:overtos")
        (a_repo / "tool.c").write_text("int tool(void) { return 11; }\n", encoding="utf-8")
        _git(a_repo, "add", "tool.c")
        _git(a_repo, "commit", "-qm", "tool: local wip")

        out1 = self._cmd(ws, apps=True, finish=True)
        self.assertIn(f"Pinned NuttX apps {self.apps_base_sha} -> {pushed_sha}", out1)
        self.assertEqual(load_manifest(str(self.root))["rtos"]["nuttx"]["apps"]["version"], pushed_sha)
        patches = sorted(p.name for p in self.apps_global_patches.glob("*.patch"))
        self.assertEqual(len(patches), 1)
        self.assertIn("local-wip", patches[0])

        # Push remaining commit too -> absorbed patch removed
        self._cmd(ws, apps=True, modify=True)
        head_sha = _git(a_repo, "rev-parse", "HEAD")
        _git(a_repo, "push", "-q", "origin", "HEAD:overtos")
        out2 = self._cmd(ws, apps=True, finish=True)
        self.assertIn(f"Pinned NuttX apps {pushed_sha} -> {head_sha}", out2)
        self.assertIn("removed 1 patch(es) now in upstream", out2)
        self.assertEqual(list(self.apps_global_patches.glob("*.patch")), [])


class DevTreeEdgeCasesTest(_NuttxFixture):
    def test_create_stack_branch_restores_detached_head_and_saves_ancestor_state(self):
        qemu_ws = self._make_ws(rtos="nuttx", board="qemu-mps2-an500")
        self._cmd(qemu_ws, modify=True)
        repo = Path(nuttx.dev_copy(str(self.root)))

        # Corrupt a board patch so creating the child stack fails mid-apply
        bad_dir = self.root / "boards/stm32f746g-discovery/nuttx/patches"
        (bad_dir / "9999-bad.patch").write_text("not a valid patch\n", encoding="utf-8")

        # (a) Direct detached HEAD rollback in _create_stack_branch
        _git(repo, "checkout", "-q", "--detach", "ove-base")
        base_sha = _git(repo, "rev-parse", "HEAD")
        bad_stack = dev_tree.PatchStack(
            branch="ove/board/stm32f746g-discovery",
            parent="ove/global",
            patch_dir=str(bad_dir),
        )
        with self.assertLogs("ove", "ERROR"), self.assertRaises(SystemExit):
            dev_tree._create_stack_branch(
                str(self.root), str(repo), bad_stack, base_sha,
                {"base_commit": base_sha, "branches": {}},
            )
        self.assertIsNone(dev_tree._current_branch(str(repo)))
        self.assertEqual(_git(repo, "rev-parse", "HEAD"), base_sha)
        self.assertEqual(dev_tree._dirty_files(str(repo)), [])

        # (b) Mid-chain failure in _switch_to_stack saves newly created ancestor
        _git(repo, "branch", "-D", "ove/board/stm32f746g-discovery")
        _git(repo, "branch", "-D", "ove/global")
        Path(dev_tree.state_path(str(self.root), nuttx.KERNEL_SPEC)).unlink()
        with self.assertLogs("ove", "ERROR"), self.assertRaises(SystemExit):
            dev_tree._switch_to_stack(
                str(self.root), nuttx.KERNEL_SPEC, str(repo), bad_stack, None,
                board_dir=str(self.root / "boards/stm32f746g-discovery"),
            )
        self.assertTrue(dev_tree._branch_exists(str(repo), "ove/global"))
        saved = dev_tree._load_state(str(self.root), nuttx.KERNEL_SPEC)
        self.assertIsNotNone(saved)
        self.assertIn("ove/global", saved["branches"])
        self.assertNotIn("ove/board/stm32f746g-discovery", saved["branches"])

        # (c) Mid-population failure in _populate_branches persists earlier branches
        Path(dev_tree.state_path(str(self.root), nuttx.KERNEL_SPEC)).unlink()
        stacks = dev_tree.discover_stacks(str(self.root), nuttx.KERNEL_SPEC)
        with self.assertLogs("ove", "ERROR"), self.assertRaises(SystemExit):
            dev_tree._populate_branches(
                str(self.root), nuttx.KERNEL_SPEC, str(repo), base_sha, stacks)
        saved_pop = dev_tree._load_state(str(self.root), nuttx.KERNEL_SPEC)
        self.assertIsNotNone(saved_pop)
        self.assertIn("ove/global", saved_pop["branches"])
        self.assertNotIn("ove/board/stm32f746g-discovery", saved_pop["branches"])

    def test_apply_patch_commit_passes_no_verify_with_failing_pre_commit_hook(self):
        qemu_ws = self._make_ws(rtos="nuttx", board="qemu-mps2-an500")
        self._cmd(qemu_ws, modify=True)
        repo = Path(nuttx.dev_copy(str(self.root)))

        hook = repo / ".git/hooks/pre-commit"
        hook.write_text("#!/bin/sh\nexit 1\n", encoding="utf-8")
        hook.chmod(hook.stat().st_mode | stat.S_IXUSR)

        patch = self.root / "hook-test.patch"
        patch.write_text(
            _make_patch(self.kernel_work, "app_hook.c", "int h(void) { return 3; }\n",
                        header="Subject: [PATCH] hook: bypass pre-commit"),
            encoding="utf-8",
        )
        dev_tree._apply_patch_commit(str(repo), str(patch))
        self.assertEqual(_git(repo, "log", "-1", "--format=%s"), "hook: bypass pre-commit")

    def test_load_state_rejects_empty_patch_dir(self):
        state_file = Path(dev_tree.state_path(str(self.root), nuttx.KERNEL_SPEC))
        state_file.parent.mkdir(parents=True, exist_ok=True)
        state_file.write_text(
            json.dumps({
                "base_commit": self.kernel_base_sha,
                "branches": {
                    "ove/global": {
                        "initial_tip": self.kernel_base_sha,
                        "patch_dir": "",
                        "parent": None,
                    },
                },
            }),
            encoding="utf-8",
        )
        self.assertIsNone(dev_tree._load_state(str(self.root), nuttx.KERNEL_SPEC))


class NuttxIntegrationWiringTest(_NuttxFixture):
    def test_preflight_setup_build_tree_and_stale_cmake_cache(self):
        stm_ws = self._make_ws(rtos="nuttx", board="stm32f746g-discovery")

        # Pinned mode: preflight succeeds and _setup_nuttx_build_tree creates shared worktrees
        build._preflight_check(stm_ws)
        k_src, a_src = build._setup_nuttx_build_tree(stm_ws, {})
        self.assertIn(".ove-worktrees", k_src)
        self.assertIn(".ove-worktrees", a_src)
        self.assertIn("return 42;", (Path(k_src) / "board.c").read_text(encoding="utf-8"))
        self.assertIn("return 1;", (Path(a_src) / "nsh.c").read_text(encoding="utf-8"))

        # Enable dev mode on both kernel and apps; preflight works even with empty ws_dl_dir
        self._cmd(self._make_ws(), modify=True)
        self._cmd(self._make_ws(), apps=True, modify=True)
        stm_ws.ws_dl_dir = str(self.root / "empty-dl")
        os.makedirs(stm_ws.ws_dl_dir)
        build._preflight_check(stm_ws)

        k_dev, a_dev = build._setup_nuttx_build_tree(stm_ws, {})
        self.assertEqual(k_dev, nuttx.dev_copy(str(self.root)))
        self.assertEqual(a_dev, nuttx.apps_dev_copy(str(self.root)))
        self.assertEqual(_git(k_dev, "symbolic-ref", "--short", "HEAD"),
                         "ove/board/stm32f746g-discovery")

        # _drop_stale_cmake_cache wipes build dir when NUTTX_APPS_DIR changes
        cmake_dir = self.root / "cmake-build"
        cmake_dir.mkdir()
        (cmake_dir / "CMakeCache.txt").write_text(
            f"CMAKE_HOME_DIRECTORY:INTERNAL={k_dev}\n"
            f"NUTTX_APPS_DIR:PATH={a_src}\n",
            encoding="utf-8",
        )
        build._drop_stale_cmake_cache(str(cmake_dir), k_dev, apps_dir=a_dev)
        self.assertFalse(cmake_dir.exists())

        # Unchanged source and apps keeps build dir intact
        cmake_dir.mkdir()
        (cmake_dir / "CMakeCache.txt").write_text(
            f"CMAKE_HOME_DIRECTORY:INTERNAL={k_dev}\n"
            f"NUTTX_APPS_DIR:PATH={a_dev}\n",
            encoding="utf-8",
        )
        build._drop_stale_cmake_cache(str(cmake_dir), k_dev, apps_dir=a_dev)
        self.assertTrue(cmake_dir.is_dir())

    def test_rtos_menuconfig_templates_and_board_base(self):
        stm_ws = self._make_ws(rtos="nuttx", board="stm32f746g-discovery")

        # Pinned mode: board._find_nuttx_base returns manifest-pinned dir
        self.assertEqual(ove_board._find_nuttx_base(str(self.root), stm_ws), str(self.dl_kernel))

        # Arbitrary output/<other>/dl/nuttx trees are ignored when pinned/dl trees are absent
        other_dl_nuttx = self.root / "output/other-ws/dl/nuttx"
        other_dl_nuttx.mkdir(parents=True)
        with mock.patch.object(nuttx, "nuttx_dir", return_value=str(self.root / "dl/missing")):
            isolated_ws = self._make_ws(rtos="nuttx", board="stm32f746g-discovery")
            isolated_ws.ws_dl_dir = str(self.root / "empty-ws-dl")
            self.assertIsNone(ove_board._find_nuttx_base(str(self.root), isolated_ws))

        # Real Workspace with NO .config must not raise MissingConfigError
        cfg_file = self.root / ".config"
        if cfg_file.exists():
            cfg_file.unlink()
        with mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop(WORKSPACE_DIR_ENV, None)
            real_ws = Workspace(str(self.root))
            self.assertEqual(
                ove_board._find_nuttx_base(str(self.root), real_ws),
                str(self.dl_kernel),
            )

        # board_tool._import_nuttx resolves manifest-pinned dir when --nuttx-base is omitted
        spec = importlib.util.spec_from_file_location(
            "board_tool_nuttx_under_test", str(ROOT / "config/scripts/board_tool.py"))
        board_tool = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(board_tool)

        captured_pinned = {}
        with mock.patch.object(board_tool, "ove_dir", return_value=str(self.root)), \
                mock.patch.object(board_tool, "_find_nuttx_board_dir",
                                  side_effect=lambda nb, _b: (
                                      captured_pinned.setdefault("nbase", nb),
                                      (_ for _ in ()).throw(RuntimeError("stop-after-resolve")),
                                  )):
            with self.assertRaisesRegex(RuntimeError, "stop-after-resolve"):
                board_tool._import_nuttx(SimpleNamespace(
                    nuttx_base=None, board="stm32f746g-disco", config="nsh",
                    ove_name=None, non_interactive=True, overwrite=False))
        self.assertEqual(captured_pinned["nbase"], str(self.dl_kernel))

        # Dev mode: board._find_nuttx_base, board_tool._import_nuttx, and rtos_menuconfig use dev copy
        self._cmd(stm_ws, modify=True)
        self._cmd(stm_ws, apps=True, modify=True)
        self.assertEqual(
            ove_board._find_nuttx_base(str(self.root), stm_ws),
            nuttx.dev_copy(str(self.root)),
        )

        captured_dev = {}
        with mock.patch.object(board_tool, "ove_dir", return_value=str(self.root)), \
                mock.patch.object(board_tool, "_find_nuttx_board_dir",
                                  side_effect=lambda nb, _b: (
                                      captured_dev.setdefault("nbase", nb),
                                      (_ for _ in ()).throw(RuntimeError("stop-after-resolve")),
                                  )):
            with self.assertRaisesRegex(RuntimeError, "stop-after-resolve"):
                board_tool._import_nuttx(SimpleNamespace(
                    nuttx_base=None, board="stm32f746g-disco", config="nsh",
                    ove_name=None, non_interactive=True, overwrite=False))
        self.assertEqual(captured_dev["nbase"], nuttx.dev_copy(str(self.root)))

        # _check_rtos_sources and _setup_nuttx_build_tree resolve dev dirs
        build._check_rtos_sources(stm_ws, "nuttx")
        k_menu, a_menu = build._setup_nuttx_build_tree(stm_ws, {})
        self.assertEqual(k_menu, nuttx.dev_copy(str(self.root)))
        self.assertEqual(a_menu, nuttx.apps_dev_copy(str(self.root)))

        # rtos_menuconfig._run_nuttx_menuconfig passes apps_dir to _drop_stale_cmake_cache
        cmake_build = Path(stm_ws.build_dir) / "nuttx-cmake"
        cmake_build.mkdir(parents=True, exist_ok=True)
        (cmake_build / "CMakeCache.txt").write_text(
            f"CMAKE_HOME_DIRECTORY:INTERNAL={k_menu}\n"
            f"NUTTX_APPS_DIR:PATH={self.dl_apps}\n",
            encoding="utf-8",
        )
        Path(stm_ws.gen_dir).mkdir(parents=True, exist_ok=True)

        def fake_menu_run(cmd, **_kwargs):
            if "-t" not in cmd:
                cmake_build.mkdir(parents=True, exist_ok=True)
                (cmake_build / ".config").write_text("CONFIG_FOO=y\n", encoding="utf-8")
            return SimpleNamespace(returncode=0)

        with mock.patch("ove.build._find_cmake", return_value="cmake"), \
                mock.patch("ove.build._write_nuttx_defconfig", return_value=str(self.root / "defconfig")), \
                mock.patch.object(rtos_menuconfig, "run", side_effect=fake_menu_run):
            rtos_menuconfig._run_nuttx_menuconfig(stm_ws, {})
        self.assertFalse((cmake_build / "CMakeCache.txt").exists())

        # configure/templates.py populates GCC C++ sysroot paths without baking _NUTTX_INC
        tc_bin = self.root / "tc/bin"
        tc_bin.mkdir(parents=True)
        (tc_bin / "arm-none-eabi-gcc").write_text("", encoding="utf-8")
        (tc_bin / "arm-none-eabi-g++").write_text("", encoding="utf-8")
        tpl_dir = self.root / "config/templates"
        tpl_dir.mkdir(parents=True)
        for name in ("ove_config.h.j2", "ove_config.cmake.j2", "nuttx_defconfig.j2"):
            (tpl_dir / name).write_text("/* {{ config.get('_GCC_BUILTIN_INC', '') }} */\n", encoding="utf-8")

        tpl_ws = self._make_ws(
            rtos="nuttx",
            board="stm32f746g-discovery",
            config={"CONFIG_OVE_RTOS_NUTTX": True, "CONFIG_OVE_APP_LANG_CXX": True},
        )
        tpl_ws.toolchain_dir = str(self.root / "tc")
        with mock.patch.object(cfg_templates, "_gcc_sysroot_cached",
                               return_value=("/inc", "/sys", "15", "arm-none-eabi")), \
                contextlib.redirect_stdout(io.StringIO()):
            cfg_templates.generate_configs(tpl_ws)
        self.assertEqual(tpl_ws.config["_GCC_BUILTIN_INC"], "/inc")
        self.assertNotIn("_NUTTX_INC", tpl_ws.config)
        self.assertNotIn("_NUTTX_LIBM_INC", tpl_ws.config)

    def test_download_nuttx_dev_mode_sha_pin_dry_run_and_discard(self):
        manifest = load_manifest(str(self.root))
        cfg = {}

        # Dev mode enabled but copy missing -> returns False without calling git
        sw = Path(nuttx.switch_path(str(self.root)))
        sw.parent.mkdir(parents=True)
        sw.touch()
        with mock.patch.object(download, "git_clone") as gc, \
                self.assertLogs("ove", "ERROR"):
            ok = download.download_nuttx(
                cfg, str(self.root / "dl"), str(self.root / "output/ws/build"),
                manifest=manifest, ove_dir=str(self.root),
            )
        self.assertFalse(ok)
        gc.assert_not_called()
        sw.unlink()

        # Both kernel & apps in dev mode -> skips cloning them, still fetches CMSIS + LVGL
        self._cmd(self._make_ws(), modify=True)
        self._cmd(self._make_ws(), apps=True, modify=True)
        cloned = []
        with mock.patch.object(download, "git_clone",
                               side_effect=lambda _u, _t, _d, name: cloned.append(name) or True), \
                mock.patch.object(download, "download_lvgl", return_value=True) as dl_lvgl:
            ok = download.download_nuttx(
                cfg, str(self.root / "dl"), str(self.root / "output/ws/build"),
                manifest=manifest, ove_dir=str(self.root),
            )
        self.assertTrue(ok)
        self.assertEqual(cloned, ["CMSIS-5", "CMSIS-DSP"])
        dl_lvgl.assert_called_once()

        # cmd_download --dry-run annotates both dev modes
        dry_ws = self._make_ws(rtos="nuttx", config={"CONFIG_OVE_RTOS_NUTTX": True})
        with mock.patch.object(download, "Workspace", lambda: dry_ws), \
                contextlib.redirect_stdout(io.StringIO()) as out:
            download.cmd_download(SimpleNamespace(dry_run=True, quiet=False))
        self.assertIn("nuttx (dev mode)", out.getvalue())
        self.assertIn("nuttx-apps (dev mode)", out.getvalue())

        # Reset both and verify 40-char hex SHA pin dispatches to git_fetch_commit
        self._cmd(self._make_ws(), reset=True)
        self._cmd(self._make_ws(), apps=True, reset=True)
        self._write_manifest(kernel_ver=self.kernel_base_sha, apps_ver=self.apps_base_sha)
        sha_manifest = load_manifest(str(self.root))
        fetched_commits = []
        with mock.patch.object(download, "git_fetch_commit",
                               side_effect=lambda _u, sha, _d, name: fetched_commits.append((name, sha)) or True), \
                mock.patch.object(download, "git_clone", return_value=True), \
                mock.patch.object(download, "download_lvgl", return_value=True):
            ok = download.download_nuttx(
                cfg, str(self.root / "dl"), str(self.root / "output/ws/build"),
                manifest=sha_manifest, ove_dir=str(self.root),
            )
        self.assertTrue(ok)
        self.assertEqual(fetched_commits, [
            ("NuttX", self.kernel_base_sha),
            ("NuttX apps", self.apps_base_sha),
        ])

        # Missing kernel/apps url or version fails cleanly without crashing
        incomplete_manifest = {
            "rtos": {"nuttx": {"kernel": {"url": None, "version": None}, "apps": {}}},
            "libraries": manifest["libraries"],
        }
        with mock.patch.object(download, "git_clone", return_value=True), \
                mock.patch.object(download, "download_lvgl", return_value=True), \
                self.assertLogs("ove", "ERROR") as logs:
            ok = download.download_nuttx(
                cfg, str(self.root / "dl"), str(self.root / "output/ws/build"),
                manifest=incomplete_manifest, ove_dir=str(self.root),
            )
        self.assertFalse(ok)
        err_text = "\n".join(logs.output)
        self.assertIn("nuttx kernel version/url missing", err_text)
        self.assertIn("nuttx apps version/url missing", err_text)

        # discard_old_dev_trees removes stale kernel & apps pins (and their worktrees)
        self._write_manifest()
        stale_k = self.root / "dl/nuttx-deadbeef"
        stale_a = self.root / "dl/nuttx-apps-cafebabe"
        stale_wt = self.root / "dl/.ove-worktrees/nuttx-deadbeef-1234567890abcdef"
        for d in (stale_k, stale_a, stale_wt):
            d.mkdir(parents=True)
        self.assertEqual(
            download.discard_old_dev_trees(str(self.root), str(self.root / "dl"), nuttx.KERNEL_SPEC),
            1,
        )
        self.assertEqual(
            download.discard_old_dev_trees(str(self.root), str(self.root / "dl"), nuttx.APPS_SPEC),
            1,
        )
        self.assertFalse(stale_k.exists())
        self.assertFalse(stale_a.exists())
        self.assertFalse(stale_wt.exists())
        self.assertTrue(self.dl_kernel.is_dir())
        self.assertTrue(self.dl_apps.is_dir())

        with mock.patch("ove.workspace.Workspace", return_value=self.ws), \
                mock.patch("ove.patch_tree.discard_unreferenced_source_trees", return_value=0), \
                mock.patch("ove.download.discard_old_dev_trees", return_value=0) as dd, \
                self.assertLogs("ove", "INFO"):
            _cmd_clean(SimpleNamespace(dist=False, all=False, sources=True))
        called_specs = [call.args[2] for call in dd.call_args_list]
        self.assertIn(nuttx.KERNEL_SPEC, called_specs)
        self.assertIn(nuttx.APPS_SPEC, called_specs)

    def test_nuttx_test_helpers_fetch_stage_and_cmake_build(self):
        (self.root / "dl/cmocka").mkdir(parents=True)
        test_app_src = self.root / "tests/sim/nuttx-qemu/nuttx_app"
        test_app_src.mkdir(parents=True)
        (test_app_src / "Kconfig").write_text("# test\n", encoding="utf-8")

        # Independent kernel & apps versions in manifest
        self._write_manifest(kernel_ver="nuttx-12.12.0", apps_ver=self.apps_base_sha)
        self._seed_dl("nuttx-apps", self.apps_base_sha, self.apps_bare)
        k_pin, a_pin, _ = ove_test._nuttx_fetch_sources(str(self.root))
        self.assertEqual(k_pin, str(self.dl_kernel))
        self.assertEqual(a_pin, str(self.root / "dl" / f"nuttx-apps-{rev_hash(self.apps_base_sha)}"))

        # Stage apps in pinned mode applies config/patches/nuttx-apps/, writes
        # pinned:<worktree> into .ove-apps-source, and reuses on second call.
        apps_build = self.root / "output/tests/sample/nuttx-apps"
        ove_test._nuttx_stage_test_apps(str(self.root), a_pin, str(apps_build), "nuttx-qemu")
        pin_marker = (apps_build / ".ove-apps-source").read_text(encoding="utf-8").strip()
        self.assertTrue(pin_marker.startswith("pinned:"))
        self.assertIn(".ove-worktrees", pin_marker)
        self.assertIn("return 1;", (apps_build / "nsh.c").read_text(encoding="utf-8"))
        self.assertFalse((apps_build / ".git").exists())
        self.assertFalse((apps_build / ".ove_patch_state.json").exists())
        (apps_build / "sentinel.txt").write_text("keep\n", encoding="utf-8")
        ove_test._nuttx_stage_test_apps(str(self.root), a_pin, str(apps_build), "nuttx-qemu")
        self.assertTrue((apps_build / "sentinel.txt").is_file())

        # Adding a new global nuttx-apps patch changes the worktree key and refreshes apps_build
        extra_patch = self.apps_global_patches / "0002-tool-patch.patch"
        extra_patch.write_text(
            _make_patch(self.apps_work, "tool.c", "int tool(void) { return 33; }\n"),
            encoding="utf-8",
        )
        ove_test._nuttx_stage_test_apps(str(self.root), a_pin, str(apps_build), "nuttx-qemu")
        pin_marker2 = (apps_build / ".ove-apps-source").read_text(encoding="utf-8").strip()
        self.assertNotEqual(pin_marker2, pin_marker)
        self.assertIn("return 33;", (apps_build / "tool.c").read_text(encoding="utf-8"))
        self.assertFalse((apps_build / "sentinel.txt").exists())
        extra_patch.unlink()

        # Enable dev mode on both kernel and apps (staying on STM32 branch with dirty edit)
        self._write_manifest()
        stm_ws = self._make_ws(rtos="nuttx", board="stm32f746g-discovery")
        self._cmd(stm_ws, modify=True)
        self._cmd(stm_ws, apps=True, modify=True)
        k_repo = Path(nuttx.dev_copy(str(self.root)))
        a_repo = Path(nuttx.apps_dev_copy(str(self.root)))
        (a_repo / "tool.c").write_text("int tool(void) { return 77; }\n", encoding="utf-8")
        # Backdate mtime to simulate a reverted file: shutil.copy must give a fresh mtime
        os.utime(a_repo / "tool.c", (1_000_000, 1_000_000))

        # _nuttx_fetch_sources returns dev trees without switching branches
        k_dev, a_dev, _ = ove_test._nuttx_fetch_sources(str(self.root))
        self.assertEqual(k_dev, str(k_repo))
        self.assertEqual(a_dev, str(a_repo))
        self.assertEqual(_git(k_repo, "symbolic-ref", "--short", "HEAD"),
                         "ove/board/stm32f746g-discovery")

        # _nuttx_stage_test_apps refreshes from dev copy (ignoring .git) with fresh mtimes
        ove_test._nuttx_stage_test_apps(str(self.root), a_dev, str(apps_build), "nuttx-qemu")
        self.assertFalse((apps_build / ".git").exists())
        self.assertIn("return 77;", (apps_build / "tool.c").read_text(encoding="utf-8"))
        self.assertGreater((apps_build / "tool.c").stat().st_mtime, 1_000_000)
        self.assertEqual(
            (apps_build / ".ove-apps-source").read_text(encoding="utf-8").strip(),
            f"dev:{os.path.realpath(a_dev)}",
        )

        # _nuttx_cmake_build in dev mode:
        # 1) wipes build_dir when <apps_build>/.ove-apps-source differs from <build_dir>/.ove-apps-source
        # 2) removes build_dir/nuttx-apps/Kconfig before configure in apps dev mode
        # 3) bypasses shared_patched_tree & check_source_trees_unchanged and stamps build_dir
        bdir = self.root / "output/tests/sample/build"
        bdir.mkdir(parents=True, exist_ok=True)
        (bdir / ".ove-apps-source").write_text("pinned:/old/apps\n", encoding="utf-8")
        (bdir / "stale_obj.o").write_text("stale\n", encoding="utf-8")
        seen_cmds = []
        with mock.patch.object(patch_tree, "shared_patched_tree") as shared, \
                mock.patch.object(patch_tree, "check_source_trees_unchanged") as unchanged, \
                mock.patch.object(ove_test, "run", side_effect=lambda cmd, **_kw: seen_cmds.append(cmd)), \
                mock.patch.object(ove_test.venv, "bin_path", return_value="olddefconfig"):
            ove_test._nuttx_cmake_build(
                str(self.root), nuttx_src=k_dev, apps_build=str(apps_build),
                build_dir=str(bdir), board_config="mps2-an500:nsh",
                defconfig_overlays=[],
            )
        self.assertFalse((bdir / "stale_obj.o").exists())
        self.assertEqual(
            (bdir / ".ove-apps-source").read_text(encoding="utf-8").strip(),
            f"dev:{os.path.realpath(a_dev)}",
        )
        shared.assert_not_called()
        unchanged.assert_not_called()
        self.assertIn(k_dev, seen_cmds[0])

        # Second build in apps dev mode keeps build_dir (same marker) but unlinks nuttx-apps/Kconfig
        kconfig_file = bdir / "nuttx-apps/Kconfig"
        kconfig_file.parent.mkdir(parents=True, exist_ok=True)
        kconfig_file.write_text("# stale generated kconfig\n", encoding="utf-8")
        kconfig_existed_at_configure = []

        def check_kconfig_run(cmd, **_kw):
            if cmd and cmd[0] == "cmake" and "-G" in cmd:
                kconfig_existed_at_configure.append(kconfig_file.exists())

        with mock.patch.object(ove_test, "run", side_effect=check_kconfig_run), \
                mock.patch.object(ove_test.venv, "bin_path", return_value="olddefconfig"):
            ove_test._nuttx_cmake_build(
                str(self.root), nuttx_src=k_dev, apps_build=str(apps_build),
                build_dir=str(bdir), board_config="mps2-an500:nsh",
                defconfig_overlays=[],
            )
        self.assertEqual(kconfig_existed_at_configure, [False])

        # Toggling apps dev mode back off refreshes apps_build and invalidates build_dir
        self._cmd(stm_ws, apps=True, reset=True)
        ove_test._nuttx_stage_test_apps(str(self.root), str(self.dl_apps), str(apps_build), "nuttx-qemu")
        self.assertIn("return 0;", (apps_build / "tool.c").read_text(encoding="utf-8"))
        self.assertIn("return 1;", (apps_build / "nsh.c").read_text(encoding="utf-8"))
        (bdir / "dev_artifact.o").write_text("from-dev\n", encoding="utf-8")

        # _nuttx_cmake_build in pinned mode uses shared_patched_tree, wipes build_dir on
        # apps-source change, and checks unchanged
        self._cmd(stm_ws, reset=True)
        with mock.patch.object(patch_tree, "shared_patched_tree", return_value=str(self.dl_kernel)) as shared, \
                mock.patch.object(patch_tree, "check_source_trees_unchanged") as unchanged, \
                mock.patch.object(ove_test, "run"), \
                mock.patch.object(ove_test.venv, "bin_path", return_value="olddefconfig"):
            ove_test._nuttx_cmake_build(
                str(self.root), nuttx_src=str(self.dl_kernel), apps_build=str(apps_build),
                build_dir=str(bdir), board_config="mps2-an500:nsh",
                defconfig_overlays=[],
            )
        self.assertFalse((bdir / "dev_artifact.o").exists())
        shared.assert_called_once()
        unchanged.assert_called_once()

    def test_ove_nuttx_cmake_tflm_resolves_from_nuttx_dir(self):
        cmake_text = (ROOT / "cmake/OveNuttX.cmake").read_text(encoding="utf-8")
        self.assertIn('if(DEFINED NUTTX_DIR AND NOT "${NUTTX_DIR}" STREQUAL "")', cmake_text)
        self.assertIn('set(_ove_tflm_nuttx_inc "${NUTTX_DIR}/include")', cmake_text)
        self.assertIn('file(GLOB _ove_nuttx_libm_dirs "${NUTTX_DIR}/libs/libm/*/include")', cmake_text)
        self.assertIn('"-isystem${_ove_tflm_nuttx_inc}"', cmake_text)
        self.assertIn('"-isystem${_ove_tflm_nuttx_libm_inc}"', cmake_text)
        settings = evaluate({"CONFIG_OVE_RTOS_NUTTX": True, "CONFIG_OVE_INFER": True,
                             "_GCC_BUILTIN_INC": "/gcc/include", "_GCC_CXX_DIRS": ["/gcc/cxx"]})
        self.assertEqual(settings["OVE_INFER"], ["ON"])
        self.assertEqual(settings["OVE_GCC_BUILTIN_INC"], ["/gcc/include"])
        self.assertEqual(settings["OVE_GCC_CXX_DIRS"], ["/gcc/cxx"])
        template = (ROOT / "config/templates/ove_config.cmake.j2").read_text(encoding="utf-8")
        backend = (ROOT / "cmake/OveBackendSources.cmake").read_text(encoding="utf-8")
        for key in ("OVE_NUTTX_INC", "OVE_NUTTX_LIBM_INC"):
            self.assertNotIn(key, cmake_text)
            self.assertNotIn(key, template)
            self.assertNotIn(key, backend)
            self.assertNotIn(key, settings)

    def test_doctor_and_completion(self):
        def check(name):
            with mock.patch.object(doctor, "find_ove_dir", return_value=str(self.root)):
                res = doctor._checks()
            return next(r for r in res if r["name"] == name)

        self.assertEqual(check("dl:nuttx")["status"], "OK")
        self.assertEqual(check("dl:nuttx-apps")["status"], "OK")

        # Missing dev copy warns with correct CLI command
        sw = Path(nuttx.apps_switch_path(str(self.root)))
        sw.parent.mkdir(parents=True)
        sw.touch()
        warn = check("dl:nuttx-apps")
        self.assertEqual(warn["status"], "WARN")
        self.assertIn("ove nuttx --apps --modify", warn["detail"])
        sw.unlink()

        self._cmd(self._make_ws(), modify=True)
        self._cmd(self._make_ws(), apps=True, modify=True)
        self.assertEqual(check("dl:nuttx")["version"], "dev mode")
        self.assertEqual(check("dl:nuttx-apps")["version"], "dev mode")

        for shell in ("bash", "zsh", "fish"):
            with contextlib.redirect_stdout(io.StringIO()) as out:
                completion._emit(shell)
            text = out.getvalue()
            self.assertIn("nuttx", text)
            self.assertIn("apps", text)


if __name__ == "__main__":
    unittest.main()
