# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Tests for fetching Buildroot fork checkouts and building QEMU."""

import fcntl
import glob
import os
import subprocess
import tempfile
import unittest
from types import SimpleNamespace
from unittest import mock

from ove import download
from ove.cli import _cmd_clean
from ove.utils import rev_hash


def _git(*args, cwd=None):
    cmd = ["git", "-c", "user.name=ove test",
           "-c", "user.email=ove@example.invalid",
           "-c", "commit.gpgsign=false", *args]
    return subprocess.run(cmd, cwd=cwd, check=True, capture_output=True,
                          text=True).stdout.strip()


def _manifest(url, sha):
    return {
        "tools": {"buildroot": {"url": url, "version": sha}},
        "libraries": {"lxp": {"url": url, "version": sha}},
    }


class DownloadBuildrootTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        root = self.temp.name
        src = os.path.join(root, "src")
        self.bare = os.path.join(root, "bare.git")
        self.dl_dir = os.path.join(root, "dl")
        self.ws_dl_dir = os.path.join(root, "ws-dl")
        os.makedirs(self.dl_dir)
        os.makedirs(self.ws_dl_dir)
        _git("init", "-q", src)
        for msg in ("one", "two"):
            _git("commit", "-q", "--allow-empty", "-m", msg, cwd=src)
        self.tip = _git("rev-parse", "HEAD", cwd=src)
        _git("clone", "-q", "--bare", src, self.bare)

    def tearDown(self):
        self.temp.cleanup()

    def _download(self, url, sha):
        return download.download_buildroot(_manifest(url, sha), self.dl_dir,
                                           self.ws_dl_dir)

    def test_fetches_pinned_commit_shallow(self):
        self.assertTrue(self._download(f"file://{self.bare}", self.tip))
        dest = os.path.join(self.dl_dir, f"buildroot-{rev_hash(self.tip)}")
        self.assertEqual(_git("rev-parse", "HEAD", cwd=dest), self.tip)
        self.assertEqual(_git("rev-list", "--count", "HEAD", cwd=dest), "1")
        for link_dir in (self.ws_dl_dir, self.dl_dir):
            self.assertEqual(
                os.path.realpath(os.path.join(link_dir, "buildroot")),
                os.path.realpath(dest))
        missing = os.path.join(self.temp.name, "missing.git")
        self.assertTrue(self._download(f"file://{missing}", self.tip))

    def test_unknown_commit_leaves_nothing(self):
        with mock.patch.object(download.time, "sleep"), \
                self.assertLogs("ove", "WARNING"):
            self.assertFalse(self._download(f"file://{self.bare}", "1" * 40))
        # Only the fetch lock stays; a later fetch reuses it.
        self.assertEqual(
            [n for n in os.listdir(self.dl_dir) if n.startswith("buildroot")],
            [f"buildroot-{rev_hash('1' * 40)}.lock"])

    def test_waits_for_a_concurrent_fetch(self):
        dest = os.path.join(self.dl_dir, "buildroot-0badc0de")
        real_flock = fcntl.flock

        def flock(f, op):
            # Another fetch finishes while this one waits for the lock.
            if op & fcntl.LOCK_EX:
                os.makedirs(dest, exist_ok=True)
            return real_flock(f, op)

        with mock.patch("fcntl.flock", side_effect=flock), \
                mock.patch.object(download.subprocess, "run") as run:
            self.assertTrue(download.git_fetch_commit(
                f"file://{self.bare}", self.tip, dest, "buildroot"))
        run.assert_not_called()

    def test_download_lxp_fetches_shallow_and_links(self):
        self.assertTrue(download.download_lxp(
            _manifest(f"file://{self.bare}", self.tip), self.dl_dir,
            self.ws_dl_dir))
        dest = os.path.join(self.dl_dir, f"lxp-{rev_hash(self.tip)}")
        self.assertEqual(_git("rev-parse", "HEAD", cwd=dest), self.tip)
        self.assertEqual(_git("rev-list", "--count", "HEAD", cwd=dest), "1")
        for link_dir in (self.ws_dl_dir, self.dl_dir):
            self.assertEqual(
                os.path.realpath(os.path.join(link_dir, "lxp")),
                os.path.realpath(dest))
        missing = os.path.join(self.temp.name, "missing.git")
        self.assertTrue(download.download_lxp(
            _manifest(f"file://{missing}", self.tip), self.dl_dir,
            self.ws_dl_dir))


class CleanOldBuildrootTest(unittest.TestCase):
    OLD = {"buildroot-deadbeef", "buildroot-deadbeef.part",
           "buildroot-deadbeef.lock", "buildroot-cafef00d",
           "lxp-deadbeef", "lxp-deadbeef.part",
           "lxp-deadbeef.lock", "lxp-cafef00d"}

    def _clean(self, pin):
        with tempfile.TemporaryDirectory() as root:
            dl = os.path.join(root, "dl")
            cur = f"buildroot-{rev_hash('a' * 40)}"
            cur_lxp = f"lxp-{rev_hash('a' * 40)}"
            os.makedirs(os.path.join(root, "output"))
            for d in (cur, cur + ".part", "buildroot-deadbeef",
                      "buildroot-deadbeef.part", "br2-downloads",
                      cur_lxp, cur_lxp + ".part", "lxp-deadbeef",
                      "lxp-deadbeef.part"):
                os.makedirs(os.path.join(dl, d))
            for f in (cur + ".lock", "buildroot-deadbeef.lock",
                      "buildroot-deadbeef.lock.tmp",
                      cur_lxp + ".lock", "lxp-deadbeef.lock"):
                open(os.path.join(dl, f), "w").close()
            # An old link must be unlinked, not followed.
            os.symlink("br2-downloads",
                       os.path.join(dl, "buildroot-cafef00d"))
            os.symlink(cur, os.path.join(dl, "buildroot"))
            os.symlink("br2-downloads",
                       os.path.join(dl, "lxp-cafef00d"))
            os.symlink(cur_lxp, os.path.join(dl, "lxp"))
            with open(os.path.join(root, "manifest.yaml"), "w") as f:
                f.write(
                    f"tools:\n  buildroot:\n    version: '{pin}'\n"
                    f"libraries:\n  lxp:\n    version: '{pin}'\n"
                )
            before = set(os.listdir(dl))
            with mock.patch("ove.workspace.find_ove_dir",
                            return_value=root), \
                    self.assertLogs("ove", "INFO") as logs:
                _cmd_clean(SimpleNamespace(dist=False, all=False,
                                           sources=True))
            return before - set(os.listdir(dl)), "\n".join(logs.output)

    def test_sources_removes_only_old_pins(self):
        gone, log = self._clean("a" * 40)
        self.assertEqual(gone, self.OLD)
        self.assertNotIn("buildroot-deadbeef.lock.tmp", gone)
        self.assertIn("Removed 1 old Buildroot tree(s)", log)
        self.assertIn("Removed 1 old LXP tree(s)", log)

    def test_missing_pin_removes_nothing(self):
        self.assertEqual(self._clean("")[0], set())


class DownloadAllGateTest(unittest.TestCase):
    def _calls(self, config):
        with tempfile.TemporaryDirectory() as root:
            ws = SimpleNamespace(
                require_config=lambda: None, ove_dir=root, config=config,
                dl_dir=os.path.join(root, "dl"),
                ws_dl_dir=os.path.join(root, "ws-dl"),
                build_dir=os.path.join(root, "build"))
            with mock.patch.object(download, "load_manifest",
                                   return_value={}), \
                    mock.patch.object(download, "warn_if_dirty"), \
                    mock.patch.object(download, "download_lvgl",
                                      return_value=True) as lvgl, \
                    mock.patch.object(download, "download_lxp",
                                      return_value=True) as fetch_lxp, \
                    mock.patch.object(download, "download_buildroot",
                                      return_value=True) as fetch:
                download.download_all(ws)
            return lvgl.call_count, fetch_lxp.call_count, fetch.call_count

    def test_linux_gates_buildroot_lxp_and_lvgl(self):
        self.assertEqual(self._calls({"CONFIG_OVE_LINUX": "y"}), (1, 1, 1))
        self.assertEqual(self._calls({}), (0, 0, 0))

    def test_linux_skips_extra_lvgl_after_zephyr_or_nuttx(self):
        for rtos_key, patch_target in (
            ("CONFIG_OVE_RTOS_ZEPHYR", "download_zephyr"),
            ("CONFIG_OVE_RTOS_NUTTX", "download_nuttx"),
        ):
            with self.subTest(rtos=rtos_key), \
                    mock.patch.object(download, "download_zephyr_sdk",
                                      return_value="/sdk"), \
                    mock.patch.object(download, patch_target,
                                      return_value=True):
                with tempfile.TemporaryDirectory() as root:
                    ws = SimpleNamespace(
                        require_config=lambda: None, ove_dir=root,
                        config={rtos_key: True, "CONFIG_OVE_LINUX": True},
                        dl_dir=os.path.join(root, "dl"),
                        ws_dl_dir=os.path.join(root, "ws-dl"),
                        build_dir=os.path.join(root, "build"),
                        toolchains_dir=os.path.join(root, "tc"))
                    with mock.patch.object(download, "load_manifest",
                                           return_value={}), \
                            mock.patch.object(download, "warn_if_dirty"), \
                            mock.patch.object(download, "download_lvgl",
                                              return_value=True) as lvgl, \
                            mock.patch.object(download, "download_lxp",
                                              return_value=True), \
                            mock.patch.object(download, "download_buildroot",
                                              return_value=True):
                        download.download_all(ws)
                self.assertEqual(lvgl.call_count, 0)


class QemuKindTest(unittest.TestCase):
    OVE = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
    MANIFEST = {"tools": {"qemu-wasm": {
        "version": "1.0", "url": "https://example.invalid/qemu-1.0.tar.xz"}}}

    def test_recipes_and_directories(self):
        config = os.path.join(self.OVE, "config")
        self.assertEqual(download._qemu_recipe(self.OVE, "native"), (
            os.path.join(config, "scripts", "build-qemu-native.sh"),
            os.path.join(config, "qemu-wasm", "mps2.mak"),
            *sorted(glob.glob(os.path.join(config, "qemu-native", "patches", "*.patch")))))
        self.assertEqual(download._qemu_recipe(self.OVE, "wasm"), (
            os.path.join(config, "scripts", "build-qemu-wasm.sh"),
            os.path.join(config, "qemu-wasm", "mps2.mak"),
            *sorted(glob.glob(os.path.join(config, "qemu-wasm", "patches", "*.patch")))))
        for kind in ("wasm", "native"):
            path = download.qemu_dir(self.OVE, "/tools", kind, self.MANIFEST)
            self.assertEqual(os.path.dirname(path), f"/tools/qemu-{kind}")

    def test_ready_per_kind(self):
        with tempfile.TemporaryDirectory() as out:
            open(os.path.join(out, "qemu-system-arm"), "w").close()
            self.assertTrue(download.qemu_ready(out, "native"))
            self.assertFalse(download.qemu_ready(out, "wasm"))

    def test_failed_build_leaves_no_binary(self):
        with tempfile.TemporaryDirectory() as root:
            open(os.path.join(root, "qemu-1.0.tar.xz"), "w").close()

            def partial_build(cmd):
                os.makedirs(cmd[3])
                open(os.path.join(cmd[3], "qemu-system-arm"), "w").close()
                return SimpleNamespace(returncode=1)

            with mock.patch.object(download.subprocess, "run", side_effect=partial_build):
                self.assertIsNone(download.build_qemu(self.OVE, root, root, "native",
                                                      self.MANIFEST))
            out = download.qemu_dir(self.OVE, root, "native", self.MANIFEST)
            self.assertFalse(download.qemu_ready(out, "native"))


if __name__ == "__main__":
    unittest.main()
