# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Tests for fetching the pinned Buildroot commit."""

import os
import subprocess
import tempfile
import unittest
from types import SimpleNamespace
from unittest import mock

from ove import download
from ove.utils import rev_hash


def _git(*args, cwd=None):
    cmd = ["git", "-c", "user.name=ove test",
           "-c", "user.email=ove@example.invalid",
           "-c", "commit.gpgsign=false", *args]
    return subprocess.run(cmd, cwd=cwd, check=True, capture_output=True,
                          text=True).stdout.strip()


def _manifest(url, sha):
    return {"tools": {"buildroot": {"url": url, "version": sha}}}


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
        self.assertEqual(
            [n for n in os.listdir(self.dl_dir) if n.startswith("buildroot")],
            [])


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
                    mock.patch.object(download, "download_buildroot",
                                      return_value=True) as fetch:
                download.download_all(ws)
            return lvgl.call_count, fetch.call_count

    def test_linux_gates_buildroot_and_lvgl(self):
        self.assertEqual(self._calls({"CONFIG_OVE_LINUX": "y"}), (1, 1))
        self.assertEqual(self._calls({}), (0, 0))


if __name__ == "__main__":
    unittest.main()
