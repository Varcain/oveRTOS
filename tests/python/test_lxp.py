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

from ove import image_id, lxp
from ove.manifest import invalidate_manifest_cache, load_manifest
from ove.utils import rev_hash

ROOT = Path(__file__).resolve().parents[2]


def _git(cwd, *args):
    return subprocess.run(
        ["git", "-c", "user.name=ove test", "-c", "user.email=ove@example.invalid",
         "-c", "commit.gpgsign=false", "-C", str(cwd), *args],
        check=True, capture_output=True, text=True,
    ).stdout.strip()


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

    def _cmd(self, *, modify=False, reset=False, finish=False):
        with mock.patch.object(lxp, "Workspace", lambda: self.ws), \
                contextlib.redirect_stdout(io.StringIO()) as out:
            lxp.cmd_lxp(SimpleNamespace(modify=modify, reset=reset, finish=finish))
        return out.getvalue()

    def _make_dev_repo(self):
        self.copy.mkdir(parents=True, exist_ok=True)
        (self.copy / ".gitignore").write_text("/build/\n", encoding="utf-8")
        (self.copy / "README").write_text("base\n", encoding="utf-8")
        _git(self.copy, "init", "-q", "-b", "main")
        _git(self.copy, "add", "-A")
        _git(self.copy, "commit", "-qm", "base")
        self.sha = _git(self.copy, "rev-parse", "HEAD")
        self.switch.parent.mkdir(parents=True, exist_ok=True)
        self.switch.touch()
        return self._write_manifest()

    def _make_ahead_dev_repo(self):
        manifest = self._make_dev_repo()
        (self.copy / "new.c").write_text("int x;\n", encoding="utf-8")
        _git(self.copy, "add", "new.c")
        _git(self.copy, "commit", "-qm", "add new feature")
        return manifest, _git(self.copy, "rev-parse", "HEAD")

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

        # ensure_lxp fetches pinned revision when absent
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

    def test_modify_clones_once_sets_ssh_push_and_reset_keeps_copy(self):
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
        self.assertEqual(_git(self.copy, "rev-parse", "HEAD"), self.sha)
        self.assertEqual(_git(self.copy, "branch", "--show-current"), "main")
        self.assertEqual(_git(self.copy, "config", "remote.origin.url"), self.URL)
        self.assertEqual(_git(self.copy, "config", "remote.origin.pushurl"),
                         "git@github.com:Varcain/lxp.git")
        self.assertTrue(self.switch.exists())

        # Existing copy without pin in HEAD warns
        _git(self.copy, "checkout", "-q", "--orphan", "other")
        _git(self.copy, "commit", "-qm", "orphan")
        with self.assertLogs("ove", "WARNING") as logs:
            run(modify=True)
        self.assertIn(f"HEAD does not contain the pin {self.sha[:8]}", logs.output[0])
        self.assertEqual(_git(self.copy, "branch", "--show-current"), "other")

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

    def test_finish_pins_head_invalidates_cache_and_disables_dev_mode(self):
        manifest, new_head = self._make_ahead_dev_repo()
        # Prime manifest cache to verify finish invalidates it.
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
        self.assertIn("add new feature", out)
        self.assertIn(f"git -C {self.copy} push origin HEAD:main", out)
        self.assertIn("Dev mode is off.", out)

    def test_finish_refusals_change_nothing(self):
        def behind(_copy, _manifest):
            self.sha = _git(self.copy, "rev-parse", "HEAD")
            self._write_manifest()
            _git(self.copy, "reset", "-q", "--hard", "HEAD~")

        cases = (
            ("untracked file", lambda c, _: (c / "u").touch(), "(u)"),
            ("staged edit", lambda c, _: ((c / "README").write_text("2"),
                                          _git(c, "add", "README")), "(README)"),
            ("HEAD at pin", lambda c, _: _git(c, "reset", "-q", "--hard", "HEAD~"),
             "no commits beyond the pin"),
            ("HEAD behind pin", behind, "no commits beyond the pin"),
            ("detached HEAD", lambda c, _: _git(c, "checkout", "-q", "--detach"),
             "HEAD is detached"),
            ("pin not in copy", lambda *_: (setattr(self, "sha", "b" * 40),
                                            self._write_manifest()),
             "does not have the pin"),
            ("pin twice", lambda _, m: self._write_manifest(extra=f"# {self.sha}\n"),
             "2 times"),
            ("no copy", lambda c, _: shutil.rmtree(c), "No LXP dev copy"),
        )
        for name, mutate, expected in cases:
            with self.subTest(name):
                shutil.rmtree(self.copy, ignore_errors=True)
                manifest, new_head = self._make_ahead_dev_repo()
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
        manifest, _ = self._make_ahead_dev_repo()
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

    def test_finish_warns_when_head_lacks_pin_and_works_when_dev_mode_off(self):
        manifest, _ = self._make_ahead_dev_repo()
        self.switch.unlink()
        _git(self.copy, "checkout", "-q", "--orphan", "other")
        _git(self.copy, "commit", "-qm", "unrelated", "--allow-empty")
        new_head = _git(self.copy, "rev-parse", "HEAD")
        with self.assertLogs("ove", "WARNING") as logs:
            out = self._cmd(finish=True)
        self.assertIn(f"HEAD does not contain the pin {self.sha[:8]}", logs.output[0])
        self.assertIn(new_head, manifest.read_text(encoding="utf-8"))
        self.assertIn("Dev mode is off.", out)
        self.assertFalse(self.switch.exists())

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
        self._make_dev_repo()
        self.switch.unlink()
        with self.assertLogs("ove", "ERROR") as logs, self.assertRaises(SystemExit) as ex:
            self._cmd(modify=True)
        self.assertEqual(ex.exception.code, 1)
        self.assertIn("remote get-url --push origin failed", "\n".join(logs.output))
        self.assertFalse(self.switch.exists())

    def test_finish_keeps_pin_when_fetch_fails(self):
        manifest, _ = self._make_ahead_dev_repo()
        before = manifest.read_text(encoding="utf-8")
        with mock.patch("ove.download.git_fetch_commit", return_value=False), \
                self.assertRaises(SystemExit) as ex:
            self._cmd(finish=True)
        self.assertEqual(ex.exception.code, 1)
        self.assertEqual(manifest.read_text(encoding="utf-8"), before)
        self.assertFalse(os.path.lexists(self.root / "dl/lxp"))
        self.assertTrue(self.switch.exists())

    def test_finish_truncates_log_over_20_commits(self):
        manifest, _ = self._make_ahead_dev_repo()
        for i in range(21):
            _git(self.copy, "commit", "-qm", f"commit {i}", "--allow-empty")
        out = self._cmd(finish=True)
        self.assertIn("commit 20\n", out)
        self.assertIn("... and 2 more\nPinned", out)
        self.assertIn(_git(self.copy, "rev-parse", "HEAD"),
                      manifest.read_text(encoding="utf-8"))

    def test_status_output_without_flags(self):
        self._write_manifest()
        out = self._cmd()
        self.assertIn("LXP mode: pinned", out)
        self.assertIn(self.sha, out)
        self.assertIn(f"lxp-{rev_hash(self.sha)}", out)

        self.switch.parent.mkdir(parents=True, exist_ok=True)
        self.switch.touch()
        out = self._cmd()
        self.assertIn("LXP mode: dev", out)
        self.assertIn(str(self.copy), out)

    def test_image_id_tracks_pinned_and_dev_lxp(self):
        # Pinned checkout in dl/lxp-<hash>
        pinned = self.root / "dl" / f"lxp-{rev_hash(self.sha)}"
        pinned.mkdir(parents=True)
        (pinned / "a.c").write_text("int a;\n", encoding="utf-8")
        _git(pinned, "init", "-q", "-b", "main")
        _git(pinned, "add", "a.c")
        _git(pinned, "commit", "-qm", "pinned")
        pinned_sha = _git(pinned, "rev-parse", "HEAD")
        # Move to the real hash dir matching pinned_sha
        real_pinned = self.root / "dl" / f"lxp-{rev_hash(pinned_sha)}"
        pinned.rename(real_pinned)
        self.sha = pinned_sha
        self._write_manifest()

        ws = SimpleNamespace(ove_dir=str(self.root))
        self.assertEqual(image_id.source_ids(ws)["lxp"], pinned_sha[:7])

        # Switch to dev mode with a distinct commit + dirty working tree
        self._make_dev_repo()
        dev_sha = _git(self.copy, "rev-parse", "HEAD")
        self.assertEqual(image_id.source_ids(ws)["lxp"], dev_sha[:7])
        (self.copy / "README").write_text("modified\n", encoding="utf-8")
        self.assertEqual(image_id.source_ids(ws)["lxp"], f"{dev_sha[:7]}-dirty")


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
