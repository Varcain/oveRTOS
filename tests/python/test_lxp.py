# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Tests for LXP manifest resolution, dev mode, image identity, and CMake policy."""

import contextlib
import io
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

from ove import dev_tree, download, image_id, lxp
from ove.manifest import invalidate_manifest_cache, load_manifest
from ove.utils import rev_hash

ROOT = Path(__file__).resolve().parents[2]


def _git(cwd, *args):
    return subprocess.run(
        ["git", "-c", "user.name=ove test", "-c", "user.email=ove@example.invalid",
         "-c", "commit.gpgsign=false", "-C", str(cwd), *args],
        check=True, capture_output=True, text=True,
    ).stdout.strip()


def _make_patch(work_repo, filename, content):
    target = Path(work_repo) / filename
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_text(content, encoding="utf-8")
    _git(work_repo, "add", filename)
    diff = _git(work_repo, "diff", "--cached")
    _git(work_repo, "reset", "-q", "--hard", "HEAD")
    _git(work_repo, "clean", "-fdq")
    return diff + "\n"


class LxpDevModeTest(unittest.TestCase):
    URL = "https://github.com/Varcain/lxp.git"

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.addCleanup(lambda: invalidate_manifest_cache(str(self.root)))
        self.ws = SimpleNamespace(
            ove_dir=str(self.root),
            dl_dir=str(self.root / "dl"),
            output_dir=str(self.root / "output"),
            require_config=mock.Mock(side_effect=AssertionError),
        )
        self.sha = "a" * 40
        self.switch = Path(lxp.switch_path(str(self.root)))
        self.copy = Path(lxp.dev_copy(str(self.root)))

    def _write_manifest(self, sha=None, url=None, extra=""):
        sha = sha if sha is not None else self.sha
        url = url if url is not None else self.URL
        path = self.root / "manifest.yaml"
        path.write_text(
            "libraries:\n"
            "  lxp:\n"
            f'    url: "{url}"\n'
            '    branch: "main"\n'
            f'    version: "{sha}"\n'
            f"{extra}",
            encoding="utf-8",
        )
        invalidate_manifest_cache(str(self.root))
        return path

    def _cmd(self, ws=None, *, modify=False, reset=False, finish=False):
        ws = ws or self.ws
        with mock.patch.object(lxp, "Workspace", lambda: ws), \
                contextlib.redirect_stdout(io.StringIO()) as out:
            lxp.cmd_lxp(SimpleNamespace(modify=modify, reset=reset, finish=finish))
        return out.getvalue()

    def _make_remote_and_dev(self):
        """Create a bare upstream repo, write manifest, and run --modify."""
        work = self.root / "upstream-work"
        bare = self.root / "upstream.git"
        shutil.rmtree(work, ignore_errors=True)
        shutil.rmtree(bare, ignore_errors=True)
        shutil.rmtree(self.copy, ignore_errors=True)
        state_file = Path(dev_tree.state_path(str(self.root), lxp.SPEC))
        if state_file.exists():
            state_file.unlink()
        work.mkdir(parents=True)
        _git(work, "init", "-q", "-b", "main")
        (work / ".gitignore").write_text("/build/\n", encoding="utf-8")
        (work / "README").write_text("base\n", encoding="utf-8")
        (work / "core.c").write_text("int lxp(void) { return 0; }\n", encoding="utf-8")
        (work / "board.c").write_text("int brd(void) { return 0; }\n", encoding="utf-8")
        _git(work, "add", "-A")
        _git(work, "commit", "-qm", "base")
        self.sha = _git(work, "rev-parse", "HEAD")
        _git(self.root, "clone", "-q", "--bare", str(work), str(bare))
        manifest = self._write_manifest(url=f"file://{bare}")
        self._cmd(modify=True)
        return work, bare, manifest

    def _make_ahead_dev_repo(self, *, push=True):
        work, bare, manifest = self._make_remote_and_dev()
        (self.copy / "new.c").write_text("int x;\n", encoding="utf-8")
        _git(self.copy, "add", "new.c")
        _git(self.copy, "commit", "-qm", "add new feature")
        head = _git(self.copy, "rev-parse", "HEAD")
        if push:
            _git(self.copy, "push", "-q", "origin", "HEAD:main")
        return manifest, head

    def test_lxp_dir_require_and_ensure(self):
        # Missing manifest falls back to dl/lxp
        self.assertEqual(lxp.lxp_dir(str(self.root)), str(self.root / "dl/lxp"))

        work = self.root / "upstream"
        bare = self.root / "upstream.git"
        _git(self.root, "init", "-q", "-b", "main", str(work))
        (work / "README").write_text("hi\n", encoding="utf-8")
        _git(work, "add", "README")
        _git(work, "commit", "-qm", "init")
        self.sha = _git(work, "rev-parse", "HEAD")
        _git(self.root, "clone", "-q", "--bare", str(work), str(bare))
        self._write_manifest(url=f"file://{bare}")

        expected = str(self.root / "dl" / f"lxp-{rev_hash(self.sha)}")
        self.assertEqual(lxp.lxp_dir(str(self.root)), expected)
        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
            lxp.require_lxp(str(self.root))
        self.assertIn("ove download", "\n".join(logs.output))

        # ensure_lxp fetches pinned revision when absent (no patches -> direct dl/ path)
        fetched = lxp.ensure_lxp(str(self.root))
        self.assertEqual(fetched, expected)
        self.assertEqual(_git(fetched, "rev-parse", "HEAD"), self.sha)
        self.assertEqual(lxp.require_lxp(str(self.root)), expected)

        # Dev mode selects output/dev/lxp/ and fails cleanly when copy is missing
        self.assertEqual(self.copy, self.root / "output/dev/lxp")
        self.switch.parent.mkdir(parents=True, exist_ok=True)
        self.switch.touch()
        self.assertEqual(lxp.lxp_dir(str(self.root)), str(self.copy))
        for fn in (lxp.require_lxp, lxp.ensure_lxp):
            with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
                fn(str(self.root))
            self.assertIn("ove lxp --modify", "\n".join(logs.output))

        self.copy.mkdir(parents=True)
        with self.assertLogs("ove", "INFO") as logs:
            self.assertEqual(lxp.require_lxp(str(self.root)), str(self.copy))
        self.assertIn("LXP dev mode", "\n".join(logs.output))
        with self.assertLogs("ove", "INFO"):
            self.assertEqual(lxp.ensure_lxp(str(self.root)), str(self.copy))

    def test_modify_clones_once_sets_ssh_push_layered_branches_and_reset_keeps_copy(self):
        work = self.root / "fork"
        bare = self.root / "fork.git"
        _git(self.root, "init", "-q", "-b", "main", str(work))
        for text in ("one", "two"):
            (work / "a").write_text(text, encoding="utf-8")
            _git(work, "add", "a")
            _git(work, "commit", "-qm", text)
        self.sha = _git(work, "rev-parse", "HEAD~")
        _git(self.root, "clone", "-q", "--bare", str(work), str(bare))
        self._write_manifest()

        def run(src=bare, **flags):
            with mock.patch.dict(os.environ, {
                    "GIT_CONFIG_COUNT": "1",
                    "GIT_CONFIG_KEY_0": f"url.{src}.insteadOf",
                    "GIT_CONFIG_VALUE_0": self.URL,
                    "GIT_ALLOW_PROTOCOL": "file"}):
                return self._cmd(**flags)

        self.assertFalse(self.copy.parent.exists())
        out = run(modify=True)
        self.assertIn("run 'ove build'", out)
        self.assertIn("Active branch: ove/global", out)
        self.assertEqual(_git(self.copy, "rev-parse", "HEAD"), self.sha)
        self.assertEqual(_git(self.copy, "rev-parse", "ove-base^{commit}"), self.sha)
        self.assertEqual(_git(self.copy, "branch", "--show-current"), "ove/global")
        self.assertEqual(_git(self.copy, "config", "remote.origin.url"), self.URL)
        self.assertEqual(_git(self.copy, "config", "remote.origin.pushurl"),
                         "git@github.com:Varcain/lxp.git")
        self.assertTrue(self.switch.exists())
        # State file lives outside the git clone so git status stays clean
        self.assertTrue(Path(dev_tree.state_path(str(self.root), lxp.SPEC)).is_file())
        self.assertEqual(_git(self.copy, "status", "--porcelain"), "")

        # Existing copy on another branch: --modify switches back to ove/global
        _git(self.copy, "checkout", "-q", "--orphan", "other")
        _git(self.copy, "commit", "-qm", "orphan")
        with self.assertLogs("ove", "WARNING") as logs:
            run(modify=True)
        self.assertIn("leaving 1 committed change(s)", "\n".join(logs.output))
        self.assertEqual(_git(self.copy, "branch", "--show-current"), "ove/global")

        # Reset turns dev mode off, keeps copy, and is idempotent
        out = run(reset=True)
        self.assertIn(str(self.copy), out)
        self.assertFalse(self.switch.exists())
        self.assertTrue(self.copy.is_dir())
        self.assertIn("LXP dev mode is off.", run(reset=True))

        # Failed clone leaves no .part or switch
        shutil.rmtree(self.copy)
        with self.assertLogs("ove", "ERROR"), self.assertRaises(SystemExit):
            run(src=self.root / "missing", modify=True)
        self.assertFalse(self.switch.exists())
        self.assertEqual(sorted(p.name for p in self.copy.parent.glob("lxp*")), [])

    def test_modify_refuses_non_clone_directory(self):
        self._write_manifest()
        _git(self.root, "init", "-q")
        self.copy.mkdir(parents=True)
        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit) as ex:
            self._cmd(modify=True)
        self.assertEqual(ex.exception.code, 1)
        self.assertIn("is not a git clone", "\n".join(logs.output))
        self.assertFalse(self.switch.exists())

    def test_finish_pushed_pins_head_invalidates_cache_and_disables_dev_mode(self):
        manifest, new_head = self._make_ahead_dev_repo(push=True)
        self.assertEqual(load_manifest(str(self.root))["libraries"]["lxp"]["version"],
                         self.sha)
        (self.copy / "build").mkdir()  # ignored by .gitignore
        out = self._cmd(finish=True)
        self.assertIn(new_head, manifest.read_text(encoding="utf-8"))
        self.assertEqual(load_manifest(str(self.root))["libraries"]["lxp"]["version"],
                         new_head)
        dest = self.root / "dl" / f"lxp-{rev_hash(new_head)}"
        self.assertEqual(_git(dest, "rev-parse", "HEAD"), new_head)
        self.assertEqual(_git(dest, "rev-list", "--count", "HEAD"), "1")
        self.assertEqual(os.path.realpath(self.root / "dl/lxp"), str(dest))
        self.assertFalse(self.switch.exists())
        self.assertIn(f"Pinned LXP {self.sha} -> {new_head}", out)
        self.assertNotIn("Tip: to pin", out)
        self.assertIn("LXP dev mode is off.", out)

    def test_finish_unpushed_exports_patches_with_tip_and_partial_push_splits(self):
        work, bare, manifest = self._make_remote_and_dev()
        # Unpushed commit -> pin stays unchanged, patch exported to config/patches/lxp/
        (self.copy / "core.c").write_text("int lxp(void) { return 1; }\n", encoding="utf-8")
        _git(self.copy, "add", "core.c")
        _git(self.copy, "commit", "-qm", "lxp: first tweak")
        pushed_sha = _git(self.copy, "rev-parse", "HEAD")

        out = self._cmd(finish=True)
        self.assertEqual(load_manifest(str(self.root))["libraries"]["lxp"]["version"], self.sha)
        patches_dir = self.root / "config/patches/lxp"
        patches = sorted(p.name for p in patches_dir.glob("*.patch"))
        self.assertEqual(len(patches), 1)
        self.assertIn("lxp-first-tweak", patches[0])
        self.assertIn(f"git -C {self.copy} push origin HEAD:main", out)
        self.assertFalse(self.switch.exists())

        # Partial push: push first commit, add a second unpushed commit -> pins first, exports second
        self._cmd(modify=True)
        _git(self.copy, "push", "-q", "origin", f"{pushed_sha}:main")
        (self.copy / "core.c").write_text("int lxp(void) { return 2; }\n", encoding="utf-8")
        _git(self.copy, "add", "core.c")
        _git(self.copy, "commit", "-qm", "lxp: second local tweak")
        out2 = self._cmd(finish=True)
        self.assertIn(f"Pinned LXP {self.sha} -> {pushed_sha}", out2)
        self.assertEqual(load_manifest(str(self.root))["libraries"]["lxp"]["version"], pushed_sha)
        patches2 = sorted(p.name for p in patches_dir.glob("*.patch"))
        self.assertEqual(len(patches2), 1)
        self.assertIn("lxp-second-local-tweak", patches2[0])

        # Push the remaining commit -> pins HEAD and drops absorbed patch
        self._cmd(modify=True)
        final_sha = _git(self.copy, "rev-parse", "HEAD")
        _git(self.copy, "push", "-q", "origin", "HEAD:main")
        out3 = self._cmd(finish=True)
        self.assertIn(f"Pinned LXP {pushed_sha} -> {final_sha}", out3)
        self.assertIn("removed 1 patch(es) now in upstream", out3)
        self.assertFalse(patches_dir.exists())

    def test_pinned_lxp_applies_patches_via_worktree_and_dev_auto_switches(self):
        work, bare, _ = self._make_remote_and_dev()
        self._cmd(reset=True)

        # Create global + board LXP patches
        global_pdir = self.root / "config/patches/lxp"
        global_pdir.mkdir(parents=True)
        (global_pdir / "0001-core.patch").write_text(
            _make_patch(work, "core.c", "int lxp(void) { return 7; }\n"),
            encoding="utf-8",
        )
        board_dir = self.root / "boards/stm32f746g-discovery"
        board_pdir = board_dir / "patches/lxp"
        board_pdir.mkdir(parents=True)
        (board_pdir / "0001-board.patch").write_text(
            _make_patch(work, "board.c", "int brd(void) { return 42; }\n"),
            encoding="utf-8",
        )

        # Pinned ensure_lxp without ws applies global patch via shared worktree
        ws_build = self.root / "output/ws/build"
        stm_ws = SimpleNamespace(
            ove_dir=str(self.root), dl_dir=str(self.root / "dl"),
            output_dir=str(self.root / "output"), build_dir=str(ws_build),
            board_name="stm32f746g-discovery", board_dir=str(board_dir),
            app_dir=None, build_log=None,
            config_path=str(self.root / ".config"),
            config={"CONFIG_OVE_LINUX": True},
        )
        (self.root / ".config").write_text("CONFIG_OVE_LINUX=y\n", encoding="utf-8")

        global_tree = lxp.ensure_lxp(str(self.root))
        self.assertIn(".ove-worktrees", global_tree)
        self.assertIn("return 7;", (Path(global_tree) / "core.c").read_text(encoding="utf-8"))
        self.assertIn("return 0;", (Path(global_tree) / "board.c").read_text(encoding="utf-8"))

        # Pinned require_lxp with ws applies both global + board patches and records worktree
        stm_tree = lxp.require_lxp(str(self.root), ws=stm_ws)
        self.assertIn(".ove-worktrees", stm_tree)
        self.assertIn("return 7;", (Path(stm_tree) / "core.c").read_text(encoding="utf-8"))
        self.assertIn("return 42;", (Path(stm_tree) / "board.c").read_text(encoding="utf-8"))
        self.assertTrue((ws_build / ".ove-source-trees").is_file())

        # Dev mode: auto-switching between ove/global and ove/board/<board>
        shutil.rmtree(self.copy)
        Path(dev_tree.state_path(str(self.root), lxp.SPEC)).unlink()
        qemu_ws = SimpleNamespace(
            ove_dir=str(self.root), dl_dir=str(self.root / "dl"),
            output_dir=str(self.root / "output"), build_dir=str(ws_build),
            board_name="qemu-mps2-an500", board_dir=str(self.root / "boards/qemu-mps2-an500"),
            app_dir=None, config_path=str(self.root / ".config"),
            config={"CONFIG_OVE_LINUX": True},
        )
        self._cmd(qemu_ws, modify=True)
        self.assertEqual(_git(self.copy, "branch", "--show-current"), "ove/global")

        # Dirty cross-branch switch fails fast
        (self.copy / "core.c").write_text("dirty\n", encoding="utf-8")
        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit):
            lxp.require_lxp(str(self.root), ws=stm_ws)
        self.assertIn("core.c", "\n".join(logs.output))

        # Commit on ove/global, switch to STM32 -> warns leaving commit behind
        _git(self.copy, "add", "core.c")
        _git(self.copy, "commit", "-qm", "wip: lxp global")
        with self.assertLogs("ove", "WARNING") as logs:
            res_dir = lxp.require_lxp(str(self.root), ws=stm_ws)
        self.assertEqual(res_dir, str(self.copy))
        self.assertIn("leaving 1 committed change(s)", "\n".join(logs.output))
        self.assertEqual(_git(self.copy, "branch", "--show-current"),
                         "ove/board/stm32f746g-discovery")

        # Detached HEAD and custom branches are left alone
        _git(self.copy, "checkout", "-q", "--detach", "HEAD")
        lxp.require_lxp(str(self.root), ws=qemu_ws)
        self.assertIsNone(dev_tree._current_branch(str(self.copy)))
        _git(self.copy, "checkout", "-q", "-b", "custom-lxp")
        lxp.require_lxp(str(self.root), ws=qemu_ws)
        self.assertEqual(_git(self.copy, "branch", "--show-current"), "custom-lxp")

    def test_download_lxp_respects_dev_mode(self):
        self._write_manifest()
        self.switch.parent.mkdir(parents=True, exist_ok=True)
        self.switch.touch()
        manifest = load_manifest(str(self.root))
        # Dev mode enabled but output/dev/lxp missing -> returns False without fetching
        with mock.patch.object(download, "git_fetch_commit") as fetch, \
                self.assertLogs("ove", "ERROR"):
            self.assertFalse(download.download_lxp(
                manifest, str(self.root / "dl"), ove_dir=str(self.root)))
        fetch.assert_not_called()

        # Dev mode with output/dev/lxp present -> returns True without fetching
        self.copy.mkdir(parents=True)
        with mock.patch.object(download, "git_fetch_commit") as fetch, \
                self.assertLogs("ove", "INFO") as logs:
            self.assertTrue(download.download_lxp(
                manifest, str(self.root / "dl"), ove_dir=str(self.root)))
        fetch.assert_not_called()
        self.assertIn("LXP (dev mode)", "\n".join(logs.output))

    def test_finish_refusals_change_nothing(self):
        cases = (
            ("untracked file", lambda c, _: (c / "u").touch(), "(u)"),
            ("staged edit", lambda c, _: ((c / "README").write_text("2"),
                                          _git(c, "add", "README")), "(README)"),
            ("no changes", lambda c, _: (_git(c, "reset", "-q", "--hard", "ove-base"),
                                         _git(c, "push", "-q", "-f", "origin", "ove-base:main")),
             "Nothing to finish"),
            ("detached HEAD", lambda c, _: _git(c, "checkout", "-q", "--detach"),
             "HEAD is detached"),
            ("non-ove branch", lambda c, _: _git(c, "checkout", "-q", "-b", "topic"),
             "not an ove/* patch branch"),
            ("pin not in copy", lambda *_: (setattr(self, "sha", "b" * 40),
                                            self._write_manifest(url=f"file://{self.root / 'upstream.git'}")),
             "does not have the pin"),
            ("no copy", lambda c, _: shutil.rmtree(c), "No LXP dev copy"),
        )
        for name, mutate, expected in cases:
            with self.subTest(name):
                manifest, new_head = self._make_ahead_dev_repo(push=True)
                mutate(self.copy, manifest)
                before = manifest.read_text(encoding="utf-8")
                with self.assertLogs("ove", "ERROR") as logs, \
                        self.assertRaises(SystemExit) as ex:
                    self._cmd(finish=True)
                self.assertEqual(ex.exception.code, 1)
                self.assertIn(expected, "\n".join(logs.output))
                self.assertEqual(manifest.read_text(encoding="utf-8"), before)
                self.assertFalse((self.root / "dl" / f"lxp-{rev_hash(new_head)}").exists())
                self.assertTrue(self.switch.exists())

    def test_finish_refuses_non_clone_copy_isolated(self):
        manifest, _ = self._make_ahead_dev_repo(push=True)
        before = manifest.read_text(encoding="utf-8")
        shutil.rmtree(self.copy)
        self.copy.mkdir()
        _git(self.root, "init", "-q")
        with self.assertLogs("ove", "ERROR") as logs, \
                self.assertRaises(SystemExit) as ex:
            self._cmd(finish=True)
        self.assertEqual(ex.exception.code, 1)
        self.assertIn("is not a git clone", "\n".join(logs.output))
        self.assertEqual(manifest.read_text(encoding="utf-8"), before)
        self.assertTrue(self.switch.exists())

    def test_modify_refuses_file_or_broken_symlink_and_missing_origin(self):
        self._write_manifest()
        self.copy.parent.mkdir(parents=True, exist_ok=True)
        # Regular file at output/dev/lxp
        self.copy.write_text("not a dir\n", encoding="utf-8")
        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit) as ex:
            self._cmd(modify=True)
        self.assertEqual(ex.exception.code, 1)
        self.assertIn("exists and is not a git clone", "\n".join(logs.output))
        self.assertFalse(self.switch.exists())
        self.assertEqual(sorted(p.name for p in self.copy.parent.glob("lxp.part*")), [])
        self.copy.unlink()

        # Broken symlink at output/dev/lxp
        self.copy.symlink_to(self.root / "nonexistent-target")
        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit) as ex:
            self._cmd(modify=True)
        self.assertEqual(ex.exception.code, 1)
        self.assertIn("exists and is not a git clone", "\n".join(logs.output))
        self.assertFalse(self.switch.exists())
        self.copy.unlink()

        # Non-directory parent at output/dev
        self.copy.parent.rmdir()
        self.copy.parent.write_text("not a dir\n", encoding="utf-8")
        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit) as ex:
            self._cmd(modify=True)
        self.assertEqual(ex.exception.code, 1)
        self.assertIn("Cannot create", "\n".join(logs.output))
        self.assertFalse(self.switch.exists())
        self.copy.parent.unlink()

        # Existing git clone with no origin remote
        self.copy.mkdir(parents=True)
        (self.copy / "README").write_text("x\n", encoding="utf-8")
        _git(self.copy, "init", "-q", "-b", "main")
        _git(self.copy, "add", "README")
        _git(self.copy, "commit", "-qm", "init")
        self.sha = _git(self.copy, "rev-parse", "HEAD")
        self._write_manifest()
        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit) as ex:
            self._cmd(modify=True)
        self.assertEqual(ex.exception.code, 1)
        self.assertIn("remote get-url --push origin failed", "\n".join(logs.output))
        self.assertFalse(self.switch.exists())

    def test_finish_keeps_pin_when_fetch_fails(self):
        manifest, _ = self._make_ahead_dev_repo(push=True)
        before = manifest.read_text(encoding="utf-8")
        with mock.patch("ove.download.git_fetch_commit", return_value=False), \
                self.assertRaises(SystemExit) as ex:
            self._cmd(finish=True)
        self.assertEqual(ex.exception.code, 1)
        self.assertEqual(manifest.read_text(encoding="utf-8"), before)
        self.assertFalse(os.path.lexists(self.root / "dl/lxp"))
        self.assertTrue(self.switch.exists())

    def test_status_output_without_flags(self):
        self._write_manifest()
        out = self._cmd()
        self.assertIn("LXP mode: pinned", out)
        self.assertIn(self.sha, out)
        self.assertIn(f"lxp-{rev_hash(self.sha)}", out)

        self._make_remote_and_dev()
        out = self._cmd()
        self.assertIn("LXP mode: dev", out)
        self.assertIn(str(self.copy), out)
        self.assertIn("branch: ove/global (clean)", out)

    def test_image_id_tracks_pinned_patched_and_dev_lxp(self):
        # Pinned checkout in dl/lxp-<hash>
        pinned = self.root / "dl" / f"lxp-{rev_hash(self.sha)}"
        pinned.mkdir(parents=True)
        (pinned / "a.c").write_text("int a;\n", encoding="utf-8")
        _git(pinned, "init", "-q", "-b", "main")
        _git(pinned, "add", "a.c")
        _git(pinned, "commit", "-qm", "pinned")
        pinned_sha = _git(pinned, "rev-parse", "HEAD")
        real_pinned = self.root / "dl" / f"lxp-{rev_hash(pinned_sha)}"
        pinned.rename(real_pinned)
        self.sha = pinned_sha
        self._write_manifest()

        ws = SimpleNamespace(ove_dir=str(self.root))
        self.assertEqual(image_id.source_ids(ws)["lxp"], pinned_sha[:7])

        # Adding a pinned LXP patch marks lxp dirty without mutating dl/
        pdir = self.root / "config/patches/lxp"
        pdir.mkdir(parents=True)
        (pdir / "0001-tweak.patch").write_text("diff\n", encoding="utf-8")
        self.assertEqual(image_id.source_ids(ws)["lxp"], f"{pinned_sha[:7]}-dirty")
        self.assertFalse((self.root / "dl/.ove-worktrees").exists())
        shutil.rmtree(pdir)

        # Switch to dev mode with a distinct commit + dirty working tree
        self._make_remote_and_dev()
        dev_sha = _git(self.copy, "rev-parse", "HEAD")
        self.assertEqual(image_id.source_ids(ws)["lxp"], dev_sha[:7])
        (self.copy / "README").write_text("modified\n", encoding="utf-8")
        self.assertEqual(image_id.source_ids(ws)["lxp"], f"{dev_sha[:7]}-dirty")

    def test_replace_manifest_version_on_real_manifest_with_blank_lines_and_exact_match(self):
        # Copy the real repository manifest.yaml (contains blank lines & comments under tools/libraries/rtos)
        mpath = self.root / "manifest.yaml"
        shutil.copyfile(ROOT / "manifest.yaml", mpath)
        manifest = load_manifest(str(self.root))

        br_old = manifest["tools"]["buildroot"]["version"]
        lxp_old = manifest["libraries"]["lxp"]["version"]
        zep_old = manifest["rtos"]["zephyr"]["version"]

        # Replace tools.buildroot.version across blank lines between renode, qemu-wasm, buildroot
        br_new = "1" * 40
        updated = dev_tree._replace_manifest_version(
            str(mpath), ("tools", "buildroot"), br_old, br_new)
        mpath.write_text(updated, encoding="utf-8")
        invalidate_manifest_cache(str(self.root))
        self.assertEqual(load_manifest(str(self.root))["tools"]["buildroot"]["version"], br_new)
        self.assertEqual(load_manifest(str(self.root))["libraries"]["lxp"]["version"], lxp_old)

        # Replace libraries.lxp.version and rtos.zephyr.version
        lxp_new = "2" * 40
        updated2 = dev_tree._replace_manifest_version(
            str(mpath), ("libraries", "lxp"), lxp_old, lxp_new)
        mpath.write_text(updated2, encoding="utf-8")
        zep_new = "v4.4.1"
        updated3 = dev_tree._replace_manifest_version(
            str(mpath), ("rtos", "zephyr"), zep_old, zep_new)
        mpath.write_text(updated3, encoding="utf-8")
        invalidate_manifest_cache(str(self.root))
        parsed = load_manifest(str(self.root))
        self.assertEqual(parsed["libraries"]["lxp"]["version"], lxp_new)
        self.assertEqual(parsed["rtos"]["zephyr"]["version"], zep_new)

        # Substring match must be rejected; whitespace before ':' must work
        mpath.write_text(
            'rtos:\n  zephyr:\n    version : "v4.4.1" # pinned\n',
            encoding="utf-8",
        )
        with self.assertLogs("ove", "ERROR"), self.assertRaises(SystemExit):
            dev_tree._replace_manifest_version(str(mpath), ("rtos", "zephyr"), "v4.4", "v4.5")
        spaced = dev_tree._replace_manifest_version(
            str(mpath), ("rtos", "zephyr"), "v4.4.1", "v4.4.2")
        self.assertIn('version : "v4.4.2" # pinned', spaced)

    def test_finish_seeds_unadvertised_ancestor_upstream_commit(self):
        work, bare, _ = self._make_remote_and_dev()
        # Advance origin/main by TWO commits: P0 -> C1 -> C2
        (work / "c1.c").write_text("int c1 = 1;\n", encoding="utf-8")
        _git(work, "add", "c1.c")
        _git(work, "commit", "-qm", "upstream: C1")
        c1_sha = _git(work, "rev-parse", "HEAD")

        (work / "c2.c").write_text("int c2 = 2;\n", encoding="utf-8")
        _git(work, "add", "c2.c")
        _git(work, "commit", "-qm", "upstream: C2")
        _git(work, "push", "-q", str(bare), "main")

        # Move local ove/global onto C1 (NOT C2!) and add local commit L1
        _git(self.copy, "fetch", "-q", "origin", "main")
        _git(self.copy, "reset", "-q", "--hard", c1_sha)
        (self.copy / "local.c").write_text("int l1 = 1;\n", encoding="utf-8")
        _git(self.copy, "add", "local.c")
        _git(self.copy, "commit", "-qm", "local: L1 on C1")

        # C1 is an unadvertised ancestor of origin/main (C2); finish must still seed dl/
        out = self._cmd(finish=True)
        self.assertIn(f"Pinned LXP {self.sha} -> {c1_sha}", out)
        self.assertEqual(load_manifest(str(self.root))["libraries"]["lxp"]["version"], c1_sha)
        dest = self.root / "dl" / f"lxp-{rev_hash(c1_sha)}"
        self.assertEqual(_git(dest, "rev-parse", "HEAD"), c1_sha)
        patches = sorted(p.name for p in (self.root / "config/patches/lxp").glob("*.patch"))
        self.assertEqual(len(patches), 1)
        self.assertIn("local-L1-on-C1", patches[0])

    def test_corrupt_and_missing_state_recovery_and_noprefix_patch_export(self):
        work, bare, _ = self._make_remote_and_dev()
        state_file = Path(dev_tree.state_path(str(self.root), lxp.SPEC))

        # Corrupt JSON structures and invalid field types return None from _load_state
        for payload in (
            "null",
            "[]",
            '{"branches": null}',
            '{"base_commit": 123, "branches": {}}',
            '{"branches": {"ove/global": "bad"}}',
            '{"branches": {"ove/global": {"patch_dir": 1}}}',
            '{"branches": {"ove/global": {"patch_dir": "x", "initial_tip": 42}}}',
            '{"branches": {"ove/global": {"patch_dir": "x", "parent": 99}}}',
            "{broken",
        ):
            state_file.write_text(payload, encoding="utf-8")
            self.assertIsNone(dev_tree._load_state(str(self.root), lxp.SPEC))

        # Deleting state while ove/global exists: modify() reconstructs and saves state
        state_file.unlink()
        self._cmd(modify=True)
        reconstructed = dev_tree._load_state(str(self.root), lxp.SPEC)
        self.assertIsNotNone(reconstructed)
        self.assertEqual(reconstructed["base_commit"], self.sha)
        self.assertIn("ove/global", reconstructed["branches"])
        self.assertIsNone(reconstructed["branches"]["ove/global"]["initial_tip"])

        # L1: diff.noprefix=true / diff.mnemonicPrefix=true still exports standard a/ b/ patches
        _git(self.copy, "config", "diff.noprefix", "true")
        _git(self.copy, "config", "diff.mnemonicPrefix", "true")
        (self.copy / "core.c").write_text("int lxp(void) { return 33; }\n", encoding="utf-8")
        _git(self.copy, "add", "core.c")
        _git(self.copy, "commit", "-qm", "lxp: noprefix test")
        # Also create an extra tracked branch entry in state whose git branch is deleted (L4)
        st = dev_tree._load_state(str(self.root), lxp.SPEC)
        st["branches"]["ove/board/ghost"] = {
            "initial_tip": self.sha, "patch_dir": "boards/ghost/patches/lxp", "parent": "ove/global"
        }
        dev_tree._save_state(str(self.root), lxp.SPEC, st)

        self._cmd(finish=True)
        patch = next((self.root / "config/patches/lxp").glob("*.patch")).read_text(encoding="utf-8")
        self.assertIn("diff --git a/core.c b/core.c", patch)
        # L4: ghost branch purged from saved state
        after_state = dev_tree._load_state(str(self.root), lxp.SPEC)
        self.assertNotIn("ove/board/ghost", after_state["branches"])

    def test_clean_sources_removes_old_lxp_worktrees_and_build_succeeds(self):
        from ove.build import _check_source_trees_unchanged, discard_unreferenced_source_trees

        work, bare, _ = self._make_remote_and_dev()
        self._cmd(reset=True)
        pdir = self.root / "config/patches/lxp"
        pdir.mkdir(parents=True)
        (pdir / "0001-tweak.patch").write_text(
            _make_patch(work, "core.c", "int lxp(void) { return 5; }\n"),
            encoding="utf-8",
        )
        ws = SimpleNamespace(
            ove_dir=str(self.root), dl_dir=str(self.root / "dl"),
            output_dir=str(self.root / "output"),
            build_dir=str(self.root / "output/ws/build"),
            board_name="qemu", board_dir=None, app_dir=None, build_log=None,
        )
        old_sha = self.sha
        wt_old = lxp.ensure_lxp(str(self.root), ws=ws)
        self.assertTrue(os.path.isdir(wt_old))
        _check_source_trees_unchanged(ws)

        # Advance manifest pin to a new commit
        (work / "README").write_text("v2\n", encoding="utf-8")
        _git(work, "add", "README")
        _git(work, "commit", "-qm", "v2")
        new_sha = _git(work, "rev-parse", "HEAD")
        _git(work, "push", "-q", str(bare), "main")
        self.sha = new_sha
        self._write_manifest(sha=new_sha, url=f"file://{bare}")

        # Clean old pinned trees -> removes dl/lxp-<oldhash> AND its dl/.ove-worktrees/lxp-<oldhash>-*
        removed = download.discard_old_lxp_trees(str(self.root), str(self.root / "dl"))
        self.assertEqual(removed, 1)
        self.assertFalse((self.root / "dl" / f"lxp-{rev_hash(old_sha)}").exists())
        self.assertFalse(os.path.exists(wt_old))

        # Re-resolve with new pin (patched) -> works and _check_source_trees_unchanged passes
        wt_new = lxp.ensure_lxp(str(self.root), ws=ws)
        self.assertTrue(os.path.isdir(wt_new))
        _check_source_trees_unchanged(ws)
        # Re-recording deduplicated the old-pin entry in .ove-source-trees
        rec = (Path(ws.build_dir) / ".ove-source-trees").read_text(encoding="utf-8").splitlines()
        self.assertEqual(rec, [wt_new])

        # Drop patches and verify clean --sources + _check_source_trees_unchanged succeed
        shutil.rmtree(pdir)
        (Path(ws.build_dir) / ".ove-source-trees").unlink()
        self.assertEqual(discard_unreferenced_source_trees(str(self.root), str(self.root / "dl")), 1)
        self.assertEqual(lxp.require_lxp(str(self.root), ws=ws),
                         str(self.root / "dl" / f"lxp-{rev_hash(new_sha)}"))
        _check_source_trees_unchanged(ws)

    def test_build_switches_lxp_dev_branch_before_writing_build_id_header(self):
        from ove import build

        work, bare, _ = self._make_remote_and_dev()
        board_dir = self.root / "boards/stm32"
        board_pdir = board_dir / "patches/lxp"
        board_pdir.mkdir(parents=True)
        (board_pdir / "0001-board.patch").write_text(
            _make_patch(work, "board.c", "int brd(void) { return 99; }\n"),
            encoding="utf-8",
        )
        # Recreate dev copy so ove/board/stm32 exists while HEAD starts on ove/global
        shutil.rmtree(self.copy)
        Path(dev_tree.state_path(str(self.root), lxp.SPEC)).unlink()
        self._cmd(modify=True)
        self.assertEqual(_git(self.copy, "branch", "--show-current"), "ove/global")
        board_sha = _git(self.copy, "rev-parse", "ove/board/stm32")

        gen_dir = self.root / "output/ws/gen"
        build_dir = self.root / "output/ws/build"
        images_dir = self.root / "output/ws/images"
        for d in (gen_dir, build_dir, images_dir):
            d.mkdir(parents=True, exist_ok=True)
        (self.root / "fake.cpio").write_bytes(b"cpio")

        ws = SimpleNamespace(
            ove_dir=str(self.root), dl_dir=str(self.root / "dl"),
            output_dir=str(self.root / "output"),
            workspace_dir=str(self.root / "output/ws"),
            build_dir=str(build_dir), gen_dir=str(gen_dir),
            images_dir=str(images_dir), rtos="freertos",
            board_name="stm32", board_dir=str(board_dir),
            app_name="linux", app_dir=str(self.root / "apps/c/linux"),
            arm_float_abi="soft", linux_guest_float_abi="soft",
            image_variant=None, is_isolated=True,
            config={"CONFIG_OVE_LINUX": True},
            require_config=lambda: None, ensure_dirs=lambda: None,
            open_build_log=lambda _p: contextlib.nullcontext(),
        )
        with mock.patch.dict(os.environ, {"OVE_LINUX_ROOTFS": str(self.root / "fake.cpio")}), \
                mock.patch("ove.manifest.warn_if_dirty"), \
                mock.patch.object(build, "_preflight_check"), \
                mock.patch.object(build, "_check_generated_current"), \
                mock.patch.object(build, "build_freertos"):
            build.build(ws)

        header = (gen_dir / "ove_build_id.h").read_text(encoding="utf-8")
        self.assertIn(f"lxp-{board_sha[:7]}", header)
        ident = image_id.load(str(images_dir))
        self.assertIn(f"lxp-{board_sha[:7]}", ident["build_id"])

    def test_state_reconstruction_preserves_unpushed_commits_and_dirty_writes_nothing(self):
        work, bare, manifest = self._make_remote_and_dev()
        os.chmod(manifest, 0o644)

        # Add a board patch so ove/board/stm32 exists
        board_dir = self.root / "boards/stm32"
        board_pdir = board_dir / "patches/lxp"
        board_pdir.mkdir(parents=True)
        (board_pdir / "0001-board.patch").write_text(
            _make_patch(work, "board.c", "int brd(void) { return 10; }\n"),
            encoding="utf-8",
        )
        shutil.rmtree(self.copy)
        state_file = Path(dev_tree.state_path(str(self.root), lxp.SPEC))
        state_file.unlink()

        cfg = self.root / ".config"
        cfg.write_text("CONFIG_OVE_LINUX=y\n", encoding="utf-8")
        stm_ws = SimpleNamespace(
            ove_dir=str(self.root), dl_dir=str(self.root / "dl"),
            output_dir=str(self.root / "output"),
            board_name="stm32", board_dir=str(board_dir), app_dir=None,
            config_path=str(cfg), config={"CONFIG_OVE_LINUX": True},
        )
        global_ws = SimpleNamespace(
            ove_dir=str(self.root), dl_dir=str(self.root / "dl"),
            output_dir=str(self.root / "output"),
            board_name="qemu", board_dir=str(self.root / "boards/qemu"), app_dir=None,
            config_path=str(cfg), config={"CONFIG_OVE_LINUX": True},
        )
        self._cmd(global_ws, modify=True)

        # Make unpushed commits on BOTH ove/global and ove/board/stm32
        (self.copy / "core.c").write_text("int lxp(void) { return 77; }\n", encoding="utf-8")
        _git(self.copy, "add", "core.c")
        _git(self.copy, "commit", "-qm", "lxp: unpushed global")

        _git(self.copy, "checkout", "-q", "ove/board/stm32")
        _git(self.copy, "rebase", "-q", "ove/global")
        (self.copy / "board.c").write_text("int brd(void) { return 88; }\n", encoding="utf-8")
        _git(self.copy, "add", "board.c")
        _git(self.copy, "commit", "-qm", "lxp: unpushed board")

        # Delete state file while working tree is dirty on ove/board/stm32 ->
        # modify() targeting ove/global must fail fast and NOT write state_file!
        state_file.unlink()
        (self.copy / "dirty.c").write_text("x\n", encoding="utf-8")
        with self.assertLogs("ove", "ERROR"), self.assertRaises(SystemExit):
            self._cmd(global_ws, modify=True)
        self.assertFalse(state_file.exists())
        (self.copy / "dirty.c").unlink()

        # Now run modify() cleanly -> reconstructs state with initial_tip=None
        self._cmd(global_ws, modify=True)
        self.assertTrue(state_file.exists())
        st = dev_tree._load_state(str(self.root), lxp.SPEC)
        self.assertIsNone(st["branches"]["ove/global"]["initial_tip"])
        self.assertIsNone(st["branches"]["ove/board/stm32"]["initial_tip"])

        # finish() must export BOTH ove/global and ove/board/stm32 without deleting ove/board/stm32!
        self._cmd(global_ws, finish=True)
        self.assertTrue(dev_tree._branch_exists(str(self.copy), "ove/board/stm32"))
        g_patches = sorted(p.name for p in (self.root / "config/patches/lxp").glob("*.patch"))
        b_patches = sorted(p.name for p in board_pdir.glob("*.patch"))
        self.assertTrue(any("unpushed-global" in n for n in g_patches))
        self.assertTrue(any("unpushed-board" in n for n in b_patches))

        # L1: verify manifest.yaml preserves its 0o644 file mode after atomic write on pin advance
        self._cmd(global_ws, modify=True)
        _git(self.copy, "push", "-q", "origin", "HEAD:main")
        self._cmd(global_ws, finish=True)
        self.assertEqual(os.stat(manifest).st_mode & 0o777, 0o644)

    def test_create_stack_branch_atomic_on_bad_patch(self):
        work, bare, _ = self._make_remote_and_dev()
        board_dir = self.root / "boards/stm32"
        board_pdir = board_dir / "patches/lxp"
        board_pdir.mkdir(parents=True)
        (board_pdir / "0001-ok.patch").write_text(
            _make_patch(work, "board.c", "int brd(void) { return 11; }\n"),
            encoding="utf-8",
        )
        bad_patch = board_pdir / "0002-bad.patch"
        bad_patch.write_text(
            "diff --git a/nonexistent.c b/nonexistent.c\n"
            "--- a/nonexistent.c\n"
            "+++ b/nonexistent.c\n"
            "@@ -1 +1 @@\n"
            "-nope\n"
            "+broken\n",
            encoding="utf-8",
        )
        stm_ws = SimpleNamespace(
            ove_dir=str(self.root), dl_dir=str(self.root / "dl"),
            output_dir=str(self.root / "output"),
            board_name="stm32", board_dir=str(board_dir), app_dir=None,
        )

        # Failing on 0002-bad.patch must NOT leave a partial ove/board/stm32 branch
        # and must restore ove/global cleanly.
        self.assertEqual(_git(self.copy, "branch", "--show-current"), "ove/global")
        with self.assertLogs("ove", "ERROR"), self.assertRaises(SystemExit):
            lxp.ensure_dev_branch(stm_ws)
        self.assertFalse(dev_tree._branch_exists(str(self.copy), "ove/board/stm32"))
        self.assertEqual(_git(self.copy, "branch", "--show-current"), "ove/global")

        # Fix 0002-bad.patch and retry ensure_dev_branch -> succeeds cleanly with both patches
        bad_patch.write_text(
            _make_patch(work, "core.c", "int lxp(void) { return 22; }\n"),
            encoding="utf-8",
        )
        lxp.ensure_dev_branch(stm_ws)
        self.assertEqual(_git(self.copy, "branch", "--show-current"), "ove/board/stm32")
        self.assertIn("return 11;", (self.copy / "board.c").read_text(encoding="utf-8"))
        self.assertIn("return 22;", (self.copy / "core.c").read_text(encoding="utf-8"))


@unittest.skipUnless(shutil.which("cmake"), "cmake is not available")
class OveWerrorLxpSourcesTest(unittest.TestCase):
    def test_lxp_under_dl_stays_own_source_for_werror_and_canaries(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            ove_dir = root / "ove"
            dl_dir = ove_dir / "dl"
            ws_dl = root / "ws-dl"
            lxp_real = dl_dir / "lxp-26d1bf7c"
            lvgl_real = dl_dir / "lvgl-11223344"
            for d in (lxp_real / "src", lvgl_real / "src", ws_dl, ove_dir / "src"):
                d.mkdir(parents=True)
            (ws_dl / "lxp").symlink_to(lxp_real)
            (ws_dl / "lvgl").symlink_to(lvgl_real)

            lxp_file = lxp_real / "src/lxp_run.c"
            lxp_link_file = ws_dl / "lxp/src/lxp_run.c"
            lvgl_file = ws_dl / "lvgl/src/lv_core.c"
            own_file = ove_dir / "src/app.c"
            for f in (lxp_file, lvgl_file, own_file):
                f.write_text("int dummy(void) { return 0; }\n", encoding="utf-8")

            cmakelists = root / "probe" / "CMakeLists.txt"
            cmakelists.parent.mkdir()
            cmakelists.write_text(
                "cmake_minimum_required(VERSION 3.20)\n"
                "project(probe C)\n"
                f'set(OVE_DIR "{ove_dir}")\n'
                f'set(OVE_DL_DIR "{ws_dl}")\n'
                f'set(OVE_LXP_DIR "{lxp_real}")\n'
                "set(OVE_STACK_CANARIES ON)\n"
                f'include("{ROOT}/cmake/OveCommon.cmake")\n'
                f'add_library(probe_tgt OBJECT "{own_file}" "{lxp_file}" "{lvgl_file}")\n'
                f'ove_werror_own_sources(probe_tgt "{own_file};{lxp_file};{lvgl_file}")\n'
                "foreach(_f IN ITEMS "
                f'"{own_file}" "{lxp_file}" "{lvgl_file}")\n'
                "    get_source_file_property(_opts \"${_f}\" TARGET_DIRECTORY probe_tgt COMPILE_OPTIONS)\n"
                '    message(STATUS "OPTS:${_f}=${_opts}")\n'
                "endforeach()\n",
                encoding="utf-8",
            )
            build_dir = root / "build"
            res = subprocess.run(
                ["cmake", "-S", str(cmakelists.parent), "-B", str(build_dir)],
                capture_output=True, text=True, check=True,
            )
            out = res.stdout + res.stderr
            self.assertIn(f"OPTS:{own_file}=-Werror;-fstack-protector-strong", out)
            self.assertIn(f"OPTS:{lxp_file}=-Werror;-fstack-protector-strong", out)
            self.assertIn(f"OPTS:{lvgl_file}=NOTFOUND", out)

            # Also verify when OVE_LXP_DIR is the symlink path under ws_dl.
            build_dir2 = root / "build2"
            cmakelists.write_text(
                "cmake_minimum_required(VERSION 3.20)\n"
                "project(probe C)\n"
                f'set(OVE_DIR "{ove_dir}")\n'
                f'set(OVE_DL_DIR "{ws_dl}")\n'
                f'set(OVE_LXP_DIR "{ws_dl / "lxp"}")\n'
                "set(OVE_STACK_CANARIES OFF)\n"
                f'include("{ROOT}/cmake/OveCommon.cmake")\n'
                f'add_library(probe_tgt OBJECT "{lxp_link_file}" "{lvgl_file}")\n'
                f'ove_werror_own_sources(probe_tgt "{lxp_link_file};{lvgl_file}")\n'
                "foreach(_f IN ITEMS "
                f'"{lxp_link_file}" "{lvgl_file}")\n'
                "    get_source_file_property(_opts \"${_f}\" TARGET_DIRECTORY probe_tgt COMPILE_OPTIONS)\n"
                '    message(STATUS "OPTS:${_f}=${_opts}")\n'
                "endforeach()\n",
                encoding="utf-8",
            )
            res2 = subprocess.run(
                ["cmake", "-S", str(cmakelists.parent), "-B", str(build_dir2)],
                capture_output=True, text=True, check=True,
            )
            out2 = res2.stdout + res2.stderr
            self.assertIn(f"OPTS:{lxp_link_file}=-Werror", out2)
            self.assertIn(f"OPTS:{lvgl_file}=NOTFOUND", out2)

    def test_ove_resolve_lxp_dir_precedence(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            ove_dir = root / "ove"
            ws_dl = root / "ws-dl"
            (ove_dir / "dl").mkdir(parents=True)
            ws_dl.mkdir(parents=True)
            script = root / "check.cmake"
            script.write_text(
                f'include("{ROOT}/cmake/OveLxp.cmake")\n'
                f'ove_resolve_lxp_dir("{ove_dir}")\n'
                'message(STATUS "RESOLVED=${OVE_LXP_DIR}")\n',
                encoding="utf-8",
            )

            def resolve(extra=(), env=None):
                e = {k: v for k, v in os.environ.items() if k != "OVE_LXP_DIR"}
                if env:
                    e.update(env)
                res = subprocess.run(
                    ["cmake", *extra, "-P", str(script)],
                    capture_output=True, text=True, check=True, env=e,
                )
                for line in (res.stdout + res.stderr).splitlines():
                    if "RESOLVED=" in line:
                        return line.split("RESOLVED=", 1)[1]
                raise AssertionError(res.stdout + res.stderr)

            # Fallback: <ove_root>/dl/lxp
            self.assertEqual(resolve(), str(ove_dir / "dl/lxp"))
            # ${OVE_DL_DIR}/lxp when <ove_root>/dl/lxp does not exist
            (ws_dl / "lxp").mkdir()
            self.assertEqual(resolve((f"-DOVE_DL_DIR={ws_dl}",)), str(ws_dl / "lxp"))
            # <ove_root>/dl/lxp beats ${OVE_DL_DIR}/lxp when both exist
            (ove_dir / "dl/lxp").mkdir()
            self.assertEqual(resolve((f"-DOVE_DL_DIR={ws_dl}",)), str(ove_dir / "dl/lxp"))
            # Dev switch beats <ove_root>/dl/lxp
            sw = ove_dir / "output/lxp-dev/.ove-dev"
            sw.parent.mkdir(parents=True)
            sw.touch()
            self.assertEqual(resolve((f"-DOVE_DL_DIR={ws_dl}",)),
                             str(ove_dir / "output/dev/lxp"))
            # ENV{OVE_LXP_DIR} beats dev switch
            self.assertEqual(resolve((f"-DOVE_DL_DIR={ws_dl}",), env={"OVE_LXP_DIR": "/env/lxp"}),
                             "/env/lxp")
            # Explicit -DOVE_LXP_DIR beats ENV{OVE_LXP_DIR}
            self.assertEqual(resolve((f"-DOVE_DL_DIR={ws_dl}", "-DOVE_LXP_DIR=/arg/lxp"),
                                     env={"OVE_LXP_DIR": "/env/lxp"}),
                             "/arg/lxp")

    def test_cmake_reconfigure_follows_dev_toggle_and_pin_roll(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            ove_dir = root / "ove"
            pin_a = ove_dir / "dl/lxp-aaaaaaaa"
            pin_b = ove_dir / "dl/lxp-bbbbbbbb"
            dev = ove_dir / "output/dev/lxp"
            for tree in (pin_a, pin_b, dev):
                (tree / "src").mkdir(parents=True)
                (tree / "src/a.c").write_text("int f(void) { return 0; }\n", encoding="utf-8")
            link = ove_dir / "dl/lxp"
            link.symlink_to(pin_a)

            src_dir = root / "proj"
            src_dir.mkdir()
            (src_dir / "CMakeLists.txt").write_text(
                "cmake_minimum_required(VERSION 3.20)\n"
                "project(reconf C)\n"
                f'include("{ROOT}/cmake/OveLxp.cmake")\n'
                f'ove_resolve_lxp_dir("{ove_dir}")\n'
                'get_filename_component(_real "${OVE_LXP_DIR}" REALPATH)\n'
                'message(STATUS "LXP_REAL=${_real}")\n'
                'add_library(obj OBJECT "${OVE_LXP_DIR}/src/a.c")\n',
                encoding="utf-8",
            )
            build_dir = root / "build"

            def configure(env_lxp=None):
                e = {k: v for k, v in os.environ.items() if k != "OVE_LXP_DIR"}
                if env_lxp is not None:
                    e["OVE_LXP_DIR"] = str(env_lxp)
                res = subprocess.run(
                    ["cmake", "-S", str(src_dir), "-B", str(build_dir)],
                    capture_output=True, text=True, check=True, env=e,
                )
                for line in (res.stdout + res.stderr).splitlines():
                    if "LXP_REAL=" in line:
                        return line.split("LXP_REAL=", 1)[1]
                raise AssertionError(res.stdout + res.stderr)

            # Pinned A -> Dev -> Pinned A on the SAME build dir (env-based)
            self.assertEqual(configure(env_lxp=pin_a), str(pin_a))
            self.assertNotIn("OVE_LXP_DIR:", (build_dir / "CMakeCache.txt").read_text())
            self.assertEqual(configure(env_lxp=dev), str(dev))
            self.assertEqual(configure(env_lxp=pin_a), str(pin_a))

            # Dev switch -> Pinned B after pin A is deleted (no ENV, no -D)
            sw = ove_dir / "output/lxp-dev/.ove-dev"
            sw.parent.mkdir(parents=True)
            sw.touch()
            self.assertEqual(configure(), str(dev))
            sw.unlink()
            link.unlink()
            link.symlink_to(pin_b)
            shutil.rmtree(pin_a)
            self.assertEqual(configure(), str(pin_b))


class BuildLxpWiringTest(unittest.TestCase):
    def test_freertos_passes_lxp_dir_in_env_and_port_patches(self):
        from ove.build import build_freertos

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            lxp_dir = root / "dl" / f"lxp-{rev_hash('a' * 40)}"
            lxp_dir.mkdir(parents=True)
            ws = SimpleNamespace(
                ove_dir=str(root), app_dir=str(root / "app"),
                gen_dir=str(root / "gen"), ws_dl_dir=str(root / "ws-dl"),
                board_dir=str(root / "board"), build_dir=str(root / "build"),
                build_log=str(root / "build.log"), arm_float_abi="soft",
                toolchain_dir=None, config={"CONFIG_OVE_LINUX": True},
                toolchain_env=dict,
            )
            for d in (ws.app_dir, ws.gen_dir, os.path.join(ws.ws_dl_dir, "FreeRTOS-Kernel"),
                      ws.board_dir):
                os.makedirs(d, exist_ok=True)
            run_mock = mock.Mock()
            patch_mock = mock.Mock(return_value=str(root / "patched-freertos"))
            with mock.patch("ove.build._find_cmake", return_value="cmake"), \
                    mock.patch("ove.build.run", run_mock), \
                    mock.patch("ove.build._shared_patched_tree", patch_mock), \
                    mock.patch("ove.build._copy_images"), \
                    mock.patch("ove.build._check_source_trees_unchanged"), \
                    mock.patch("ove.build._create_run_or_flash_script"), \
                    mock.patch("ove.lxp.require_lxp", return_value=str(lxp_dir)):
                build_freertos(ws)
            layers = patch_mock.call_args.args[2]
            self.assertIn(("LXP FreeRTOS port patch",
                           os.path.join(str(lxp_dir), "ports", "freertos", "patches")),
                          layers)
            cmake_call = run_mock.call_args_list[0]
            self.assertEqual(cmake_call.kwargs["env"]["OVE_LXP_DIR"], str(lxp_dir))
            self.assertFalse(any(a.startswith("-DOVE_LXP_DIR=") for a in cmake_call.args[0]))

    def test_zephyr_passes_lxp_dir_in_env(self):
        from ove.build import build_zephyr

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            lxp_dir = root / "output/dev/lxp"
            lxp_dir.mkdir(parents=True)
            ws = SimpleNamespace(
                ove_dir=str(root), app_dir=str(root / "app"),
                gen_dir=str(root / "gen"), dl_dir=str(root / "dl"),
                ws_dl_dir=str(root / "ws-dl"), toolchains_dir=str(root / "tc"),
                board_dir=str(root / "board"), build_dir=str(root / "build"),
                images_dir=str(root / "images"), toolchain_dir=None,
                build_log=None, board_name="qemu-mps2-an500",
                config={"CONFIG_OVE_LINUX": True}, toolchain_env=dict,
            )
            run_mock = mock.Mock()
            with mock.patch("ove.build.venv.require_zephyr_python"), \
                    mock.patch("ove.build.venv.bin_path", return_value="west"), \
                    mock.patch("ove.download.download_zephyr_sdk", return_value="sdk"), \
                    mock.patch("ove.download.zephyr_sdk_env", side_effect=lambda env, _: dict(env)), \
                    mock.patch("ove.manifest.load_manifest"), \
                    mock.patch("ove.rtos_menuconfig.ensure_rtos_config_applied", return_value=None), \
                    mock.patch("ove.build.yaml_zephyr_board", return_value="mps2/an500"), \
                    mock.patch("ove.build.run", run_mock), \
                    mock.patch("ove.build._check_rtos_config_drift"), \
                    mock.patch("ove.build._check_source_trees_unchanged"), \
                    mock.patch("ove.build._create_run_or_flash_script"), \
                    mock.patch("ove.lxp.require_lxp", return_value=str(lxp_dir)):
                build_zephyr(ws)
            west_call = run_mock.call_args_list[0]
            self.assertEqual(west_call.kwargs["env"]["OVE_LXP_DIR"], str(lxp_dir))
            self.assertFalse(any(a.startswith("-DOVE_LXP_DIR=") for a in west_call.args[0]))

    def test_nuttx_passes_lxp_dir_in_env_and_omits_from_ove_env(self):
        from ove.build import build_nuttx

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            lxp_dir = root / "output/dev/lxp"
            lxp_dir.mkdir(parents=True)
            board_nuttx = root / "board/nuttx"
            board_nuttx.mkdir(parents=True)
            ws = SimpleNamespace(
                ove_dir=str(root), app_dir=str(root / "app"),
                gen_dir=str(root / "gen"), ws_dl_dir=str(root / "ws-dl"),
                board_dir=str(root / "board"), build_dir=str(root / "build"),
                images_dir=str(root / "images"), build_log=None,
                rtos_config_path=str(root / "rtos.config"),
                board_name="qemu-mps2-an500", config={"CONFIG_OVE_LINUX": True},
                toolchain_env=dict,
            )
            for d in (ws.app_dir, ws.gen_dir, ws.ws_dl_dir, ws.build_dir):
                os.makedirs(d, exist_ok=True)
            defconfig = root / "build/nuttx-defconfig"
            defconfig.write_text("CONFIG_A=y\n", encoding="utf-8")
            run_mock = mock.Mock()
            with mock.patch("ove.build._find_cmake", return_value="cmake"), \
                    mock.patch("ove.build._shared_patched_tree", side_effect=lambda _w, src, *_a, **_k: src), \
                    mock.patch("ove.build._drop_legacy_source_copy"), \
                    mock.patch("ove.build.nuttx_board_config", return_value="mps2-an500:nsh"), \
                    mock.patch("ove.build._write_nuttx_defconfig", return_value=str(defconfig)), \
                    mock.patch("ove.build.run", run_mock), \
                    mock.patch("ove.build._check_config_landed"), \
                    mock.patch("ove.build._check_source_trees_unchanged"), \
                    mock.patch("ove.build._create_run_or_flash_script"), \
                    mock.patch("ove.lxp.require_lxp", return_value=str(lxp_dir)):
                build_nuttx(ws)
            cmake_call = run_mock.call_args_list[0]
            self.assertEqual(cmake_call.kwargs["env"]["OVE_LXP_DIR"], str(lxp_dir))
            self.assertFalse(any(a.startswith("-DOVE_LXP_DIR=") for a in cmake_call.args[0]))
            ove_env = (root / "build/nuttx-app/.ove_env").read_text(encoding="utf-8")
            self.assertNotIn("OVE_LXP_DIR", ove_env)

    def test_rtos_menuconfig_sets_lxp_dir_in_env(self):
        from ove import rtos_menuconfig

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            lxp_dir = root / "output/dev/lxp"
            lxp_dir.mkdir(parents=True)
            ws = SimpleNamespace(
                ove_dir=str(root), app_dir=str(root / "app"),
                gen_dir=str(root / "gen"), dl_dir=str(root / "dl"),
                ws_dl_dir=str(root / "ws-dl"), toolchains_dir=str(root / "tc"),
                board_dir=str(root / "board"), build_dir=str(root / "build"),
                rtos_config_path=str(root / "rtos.config"),
                board_name="qemu-mps2-an500", config={"CONFIG_OVE_LINUX": True},
            )
            os.makedirs(ws.gen_dir, exist_ok=True)
            os.makedirs(os.path.join(ws.build_dir, "nuttx-cmake"), exist_ok=True)
            nx_cfg = Path(ws.build_dir) / "nuttx-cmake/.config"
            nx_cfg.write_text("CONFIG_A=y\n", encoding="utf-8")

            nx_run = mock.Mock(return_value=SimpleNamespace(returncode=0))
            with mock.patch.object(rtos_menuconfig, "ensure_rtos_build_tree",
                                   return_value=(str(root / "nx"), str(root / "apps"))), \
                    mock.patch.object(rtos_menuconfig, "nuttx_board_config",
                                      return_value="mps2-an500:nsh"), \
                    mock.patch("ove.build._drop_stale_cmake_cache"), \
                    mock.patch("ove.build._find_cmake", return_value="cmake"), \
                    mock.patch("ove.build._write_nuttx_defconfig", return_value=str(root / "def")), \
                    mock.patch("ove.build._nuttx_cmake_configure_args", return_value=["cmake"]), \
                    mock.patch.object(rtos_menuconfig, "run", side_effect=lambda *a, **kw: (
                        nx_cfg.write_text("CONFIG_A=y\n", encoding="utf-8"),
                        nx_run(*a, **kw))[1]), \
                    mock.patch("ove.lxp.require_lxp", return_value=str(lxp_dir)):
                rtos_menuconfig._run_nuttx_menuconfig(ws, {})
            self.assertEqual(nx_run.call_args_list[0].kwargs["env"]["OVE_LXP_DIR"], str(lxp_dir))

            z_cfg = Path(ws.build_dir) / "firmware/zephyr/.config"
            z_cfg.parent.mkdir(parents=True, exist_ok=True)
            z_run = mock.Mock(return_value=SimpleNamespace(returncode=0))
            with mock.patch.object(rtos_menuconfig, "venv"), \
                    mock.patch("ove.download.download_zephyr_sdk", return_value="sdk"), \
                    mock.patch("ove.download.zephyr_sdk_env", side_effect=lambda env, _: dict(env)), \
                    mock.patch("ove.manifest.load_manifest"), \
                    mock.patch.object(rtos_menuconfig, "ensure_rtos_build_tree"), \
                    mock.patch.object(rtos_menuconfig, "yaml_zephyr_board",
                                      return_value="mps2/an500"), \
                    mock.patch.object(rtos_menuconfig, "merge_rtos_config_layers",
                                      return_value=str(root / "merged.conf")), \
                    mock.patch.object(rtos_menuconfig, "run", side_effect=lambda *a, **kw: (
                        z_cfg.write_text("CONFIG_A=y\n", encoding="utf-8"),
                        z_run(*a, **kw))[1]), \
                    mock.patch("ove.lxp.require_lxp", return_value=str(lxp_dir)):
                rtos_menuconfig._run_zephyr_menuconfig(ws, {})
            self.assertEqual(z_run.call_args_list[0].kwargs["env"]["OVE_LXP_DIR"], str(lxp_dir))


class DoctorLxpCheckTest(unittest.TestCase):
    def test_doctor_dl_lxp_pinned_and_dev_states(self):
        from ove import doctor

        sha = "a" * 40
        manifest = {"libraries": {"lxp": {"version": sha, "branch": "main",
                                          "url": "https://github.com/Varcain/lxp.git"}}}

        def check_lxp(root):
            with mock.patch.object(doctor, "find_ove_dir", return_value=str(root)), \
                    mock.patch.object(doctor, "load_manifest", return_value=manifest), \
                    mock.patch.object(doctor, "_check_binary", return_value={"name": "b", "status": "OK"}), \
                    mock.patch.object(doctor, "_check_downloaded_binary", return_value={"name": "d", "status": "OK"}), \
                    mock.patch.object(doctor, "_check_venv_python", return_value={"name": "v", "status": "OK"}), \
                    mock.patch.object(doctor, "_check_workspace", return_value={"name": "w", "status": "OK"}), \
                    mock.patch.object(doctor, "qemu_dir", return_value=None):
                results = doctor._checks()
            return next(r for r in results if r["name"] == "dl:lxp")

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp).resolve()
            dl = root / "dl"
            dl.mkdir()
            # Missing -> WARN
            self.assertEqual(check_lxp(root)["status"], "WARN")
            # Lock file alone -> still WARN
            (dl / f"lxp-{rev_hash(sha)}.lock").touch()
            self.assertEqual(check_lxp(root)["status"], "WARN")
            # Old pin dir alone -> still WARN
            (dl / f"lxp-{rev_hash('b' * 40)}").mkdir()
            self.assertEqual(check_lxp(root)["status"], "WARN")
            # Exact pinned dir -> OK
            pinned = dl / f"lxp-{rev_hash(sha)}"
            pinned.mkdir()
            res = check_lxp(root)
            self.assertEqual(res["status"], "OK")
            self.assertEqual(res["path"], str(pinned))

            # Dev mode without output/dev/lxp/ -> WARN
            sw = Path(lxp.switch_path(str(root)))
            sw.parent.mkdir(parents=True)
            sw.touch()
            res = check_lxp(root)
            self.assertEqual(res["status"], "WARN")
            self.assertIn("output/dev/lxp/", res["detail"])
            # Dev mode with output/dev/lxp/ -> OK with "dev mode"
            dev = Path(lxp.dev_copy(str(root)))
            dev.mkdir(parents=True)
            res = check_lxp(root)
            self.assertEqual(res["status"], "OK")
            self.assertEqual(res["path"], str(dev))
            self.assertEqual(res["version"], "dev mode")


if __name__ == "__main__":
    unittest.main()
