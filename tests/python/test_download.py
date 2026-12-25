# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Tests for download helpers, symlinks, tarballs, and dry-run planning."""

import contextlib
import fcntl
import glob
import hashlib
import io
import os
import subprocess
import tarfile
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


class PlannedDownloadsTest(unittest.TestCase):
    def _ws(self, root, config):
        return SimpleNamespace(
            ove_dir=root,
            ws_dl_dir=os.path.join(root, "ws-dl"),
            config=config,
            require_config=lambda: None,
        )

    def test_freertos_qemu_vs_stm32_and_optional_components(self):
        with tempfile.TemporaryDirectory() as root:
            qemu_cfg = {
                "CONFIG_OVE_TOOLCHAIN_DOWNLOAD": True,
                "CONFIG_OVE_RTOS_FREERTOS": True,
                "CONFIG_OVE_BOARD_QEMU_MPS2_AN500": True,
                "CONFIG_OVE_INFER": True,
                "CONFIG_OVE_NET": True,
                "CONFIG_OVE_NET_TLS": True,
                "CONFIG_OVE_APP_LANG_CXX": True,
            }
            self.assertEqual(
                download.planned_downloads(self._ws(root, qemu_cfg)),
                [
                    "arm-gnu",
                    "picolibc",
                    "FreeRTOS-Kernel",
                    "lvgl",
                    "tflite-micro",
                    "lwip",
                    "mbedtls",
                    "etl",
                ],
            )

            stm32_cfg = {
                "CONFIG_OVE_RTOS_FREERTOS": True,
                "CONFIG_OVE_APP_LANG_RUST": True,
                "CONFIG_OVE_APP_LANG_ZIG": True,
            }
            self.assertEqual(
                download.planned_downloads(self._ws(root, stm32_cfg)),
                [
                    "picolibc",
                    "FreeRTOS-Kernel",
                    "STM32CubeF7",
                    "lvgl",
                    "rust",
                    "zig",
                ],
            )

    def test_zephyr_nuttx_and_linux_gates(self):
        with tempfile.TemporaryDirectory() as root:
            zephyr_cfg = {
                "CONFIG_OVE_RTOS_ZEPHYR": True,
                "CONFIG_OVE_LINUX": True,
                "CONFIG_OVE_NET": True,
            }
            self.assertEqual(
                download.planned_downloads(self._ws(root, zephyr_cfg)),
                ["zephyr-sdk", "zephyr-workspace", "lvgl", "lxp", "buildroot"],
            )

            nuttx_cfg = {
                "CONFIG_OVE_RTOS_NUTTX": True,
                "CONFIG_OVE_NET": True,
                "CONFIG_OVE_NET_TLS": True,
            }
            self.assertEqual(
                download.planned_downloads(self._ws(root, nuttx_cfg)),
                ["nuttx", "nuttx-apps", "CMSIS_5", "CMSIS-DSP", "lvgl", "mbedtls"],
            )

            linux_only_cfg = {"CONFIG_OVE_LINUX": True}
            self.assertEqual(
                download.planned_downloads(self._ws(root, linux_only_cfg)),
                ["lvgl", "lxp", "buildroot"],
            )

    def test_cmd_download_dry_run_matches_planned_downloads(self):
        with tempfile.TemporaryDirectory() as root:
            for sw in ("nuttx-dev", "nuttx-apps-dev", "lxp-dev", "buildroot-dev"):
                path = os.path.join(root, "output", sw, ".ove-dev")
                os.makedirs(os.path.dirname(path), exist_ok=True)
                open(path, "w").close()
            ws = self._ws(root, {
                "CONFIG_OVE_RTOS_NUTTX": True,
                "CONFIG_OVE_LINUX": True,
                "CONFIG_OVE_APP_LANG_CXX": True,
            })
            expected = [
                "nuttx (dev mode)",
                "nuttx-apps (dev mode)",
                "CMSIS_5",
                "CMSIS-DSP",
                "lvgl",
                "lxp (dev mode)",
                "buildroot (dev mode)",
                "etl",
            ]
            self.assertEqual(download.planned_downloads(ws), expected)

            with mock.patch.object(download, "Workspace", lambda: ws), \
                    contextlib.redirect_stdout(io.StringIO()) as out:
                download.cmd_download(SimpleNamespace(dry_run=True, quiet=False))
            lines = out.getvalue().splitlines()
            self.assertEqual(lines[0], f"[dry-run] would download into {ws.ws_dl_dir}")
            self.assertEqual(lines[1:], [f"[dry-run]   {name}" for name in expected])

            with mock.patch.object(download, "Workspace", lambda: ws), \
                    contextlib.redirect_stdout(io.StringIO()) as quiet_out:
                download.cmd_download(SimpleNamespace(dry_run=True, quiet=True))
            self.assertEqual(quiet_out.getvalue(), "")


class DownloadSymlinksTest(unittest.TestCase):
    def test_download_freertos_updates_global_and_workspace_links(self):
        with tempfile.TemporaryDirectory() as root:
            dl_dir = os.path.join(root, "dl")
            ws_dl_dir = os.path.join(root, "ws-dl")
            build_dir = os.path.join(root, "build")
            os.makedirs(dl_dir)
            os.makedirs(ws_dl_dir)
            manifest = {
                "rtos": {
                    "freertos": {
                        "kernel": {"url": "https://example.invalid/fr.git", "version": "V11.2.0"},
                        "stm32cubef7": {"url": "https://example.invalid/cube.git", "version": "v1.17.2"},
                    },
                },
                "libraries": {
                    "picolibc": {"url": "https://example.invalid/pico.git", "version": "1.8.10"},
                    "lvgl": {"url": "https://example.invalid/lvgl.git", "version": "v9.5.0"},
                },
            }

            def fake_clone(_url, _tag, dest, _name, submodules=None):
                os.makedirs(dest, exist_ok=True)
                return True

            with mock.patch.object(download, "git_clone", side_effect=fake_clone):
                ok = download.download_freertos(
                    {}, dl_dir, build_dir, ws_dl_dir=ws_dl_dir, manifest=manifest)
            self.assertTrue(ok)

            expected = [
                ("picolibc", "1.8.10"),
                ("FreeRTOS-Kernel", "V11.2.0"),
                ("STM32CubeF7", "v1.17.2"),
                ("lvgl", "v9.5.0"),
            ]
            for prefix, rev in expected:
                dest = os.path.join(dl_dir, f"{prefix}-{rev_hash(rev)}")
                for link_dir in (ws_dl_dir, dl_dir):
                    self.assertEqual(
                        os.path.realpath(os.path.join(link_dir, prefix)),
                        os.path.realpath(dest))

    def test_download_zephyr_updates_global_link_on_fresh_and_cache_hit(self):
        with tempfile.TemporaryDirectory() as root:
            dl_dir = os.path.join(root, "dl")
            ws_dl_dir = os.path.join(root, "ws-dl")
            build_dir = os.path.join(root, "build")
            os.makedirs(dl_dir)
            os.makedirs(ws_dl_dir)
            manifest = {
                "rtos": {
                    "zephyr": {"url": "https://example.invalid/zephyr.git", "version": "v4.4.0"},
                },
                "libraries": {
                    "lvgl": {"url": "https://example.invalid/lvgl.git", "version": "v9.5.0"},
                },
            }
            zephyr_dir = os.path.join(dl_dir, f"zephyr-workspace-{rev_hash('v4.4.0')}")
            lvgl_dir = os.path.join(dl_dir, f"lvgl-{rev_hash('v9.5.0')}")

            def fake_run(cmd, **_kwargs):
                if len(cmd) >= 2 and cmd[1] == "init":
                    os.makedirs(os.path.join(zephyr_dir, ".west"), exist_ok=True)
                return SimpleNamespace(returncode=0, stdout="", stderr="")

            def fake_clone(_url, _tag, dest, _name, submodules=None):
                os.makedirs(dest, exist_ok=True)
                return True

            with mock.patch.object(download, "_find_west", return_value="west"), \
                    mock.patch.object(download.subprocess, "run", side_effect=fake_run), \
                    mock.patch.object(download, "git_clone", side_effect=fake_clone):
                self.assertTrue(download.download_zephyr(
                    {}, dl_dir, build_dir, ws_dl_dir=ws_dl_dir,
                    ove_dir=root, manifest=manifest))

            for link_dir in (ws_dl_dir, dl_dir):
                self.assertEqual(
                    os.path.realpath(os.path.join(link_dir, "zephyr-workspace")),
                    os.path.realpath(zephyr_dir))
            self.assertEqual(
                os.path.realpath(os.path.join(zephyr_dir, "modules", "lib", "gui", "lvgl")),
                os.path.realpath(lvgl_dir))

            # Remove links and verify the cache-hit path restores both links.
            os.unlink(os.path.join(ws_dl_dir, "zephyr-workspace"))
            os.unlink(os.path.join(dl_dir, "zephyr-workspace"))
            with mock.patch.object(download.subprocess, "run") as run_mock, \
                    mock.patch.object(download, "git_clone", side_effect=fake_clone):
                self.assertTrue(download.download_zephyr(
                    {}, dl_dir, build_dir, ws_dl_dir=ws_dl_dir,
                    ove_dir=root, manifest=manifest))
            run_mock.assert_not_called()
            for link_dir in (ws_dl_dir, dl_dir):
                self.assertEqual(
                    os.path.realpath(os.path.join(link_dir, "zephyr-workspace")),
                    os.path.realpath(zephyr_dir))

    def test_download_zephyr_missing_manifest_returns_false(self):
        with tempfile.TemporaryDirectory() as root, \
                self.assertLogs("ove", "ERROR") as logs:
            ok = download.download_zephyr(
                {}, os.path.join(root, "dl"), os.path.join(root, "build"),
                ove_dir=root, manifest={})
        self.assertFalse(ok)
        self.assertIn("zephyr version/url missing", "\n".join(logs.output))

    def test_freertos_failed_submodule_init_leaves_no_dest_or_links_and_retries(self):
        with tempfile.TemporaryDirectory() as root:
            dl_dir = os.path.join(root, "dl")
            ws_dl_dir = os.path.join(root, "ws-dl")
            build_dir = os.path.join(root, "build")
            os.makedirs(dl_dir)
            os.makedirs(ws_dl_dir)
            manifest = {
                "rtos": {
                    "freertos": {
                        "kernel": {"url": "https://example.invalid/fr.git", "version": "V11.2.0"},
                        "stm32cubef7": {"url": "https://example.invalid/cube.git", "version": "v1.17.2"},
                    },
                },
                "libraries": {
                    "picolibc": {"url": "https://example.invalid/pico.git", "version": "1.8.10"},
                    "lvgl": {"url": "https://example.invalid/lvgl.git", "version": "v9.5.0"},
                },
            }
            cube_base = f"STM32CubeF7-{rev_hash('v1.17.2')}"
            cube_dest = os.path.join(dl_dir, cube_base)
            cube_part = os.path.join(dl_dir, f".{cube_base}.part")
            cube_lock = os.path.join(dl_dir, f".{cube_base}.lock")
            fail_submodules = True
            seen_cube_targets = []

            def fake_run(cmd, **_kwargs):
                if cmd[:2] == ["git", "clone"]:
                    if "https://example.invalid/cube.git" in cmd:
                        seen_cube_targets.append(cmd[-1])
                    os.makedirs(cmd[-1], exist_ok=True)
                    return SimpleNamespace(returncode=0, stdout="", stderr="")
                if len(cmd) >= 4 and cmd[0] == "git" and cmd[3] == "submodule":
                    if fail_submodules:
                        return SimpleNamespace(returncode=1, stdout="", stderr="submodule err")
                    return SimpleNamespace(returncode=0, stdout="", stderr="")
                raise AssertionError(f"unexpected subprocess call: {cmd}")

            with mock.patch.object(download.subprocess, "run", side_effect=fake_run), \
                    self.assertLogs("ove", "ERROR"):
                ok = download.download_freertos(
                    {}, dl_dir, build_dir, ws_dl_dir=ws_dl_dir, manifest=manifest)
            self.assertFalse(ok)
            self.assertEqual(seen_cube_targets, [cube_part])
            self.assertFalse(os.path.exists(cube_dest))
            self.assertFalse(os.path.exists(cube_part))
            self.assertTrue(os.path.isfile(cube_lock))
            self.assertEqual(glob.glob(os.path.join(dl_dir, "STM32CubeF7-*")), [])
            self.assertFalse(os.path.lexists(os.path.join(ws_dl_dir, "STM32CubeF7")))
            self.assertFalse(os.path.lexists(os.path.join(dl_dir, "STM32CubeF7")))

            fail_submodules = False
            with mock.patch.object(download.subprocess, "run", side_effect=fake_run):
                ok = download.download_freertos(
                    {}, dl_dir, build_dir, ws_dl_dir=ws_dl_dir, manifest=manifest)
            self.assertTrue(ok)
            self.assertTrue(os.path.isdir(cube_dest))
            self.assertEqual(glob.glob(os.path.join(dl_dir, "STM32CubeF7-*")),
                             [cube_dest])
            for link_dir in (ws_dl_dir, dl_dir):
                self.assertEqual(
                    os.path.realpath(os.path.join(link_dir, "STM32CubeF7")),
                    os.path.realpath(cube_dest))

    def test_git_clone_submodules_waits_for_concurrent_clone(self):
        with tempfile.TemporaryDirectory() as root:
            dl_dir = os.path.join(root, "dl")
            dest = os.path.join(dl_dir, "STM32CubeF7-0badc0de")
            real_flock = fcntl.flock

            def flock(f, op):
                if op & fcntl.LOCK_EX:
                    os.makedirs(dest, exist_ok=True)
                return real_flock(f, op)

            with mock.patch("fcntl.flock", side_effect=flock), \
                    mock.patch.object(download.subprocess, "run") as run_mock:
                self.assertTrue(download.git_clone(
                    "https://example.invalid/cube.git", "v1.17.2", dest,
                    "STM32CubeF7", submodules=["Drivers/STM32F7xx_HAL_Driver"]))
            run_mock.assert_not_called()
            self.assertTrue(os.path.isfile(
                os.path.join(dl_dir, ".STM32CubeF7-0badc0de.lock")))
            self.assertEqual(glob.glob(os.path.join(dl_dir, "STM32CubeF7-*")),
                             [dest])


class DownloadTflmTest(unittest.TestCase):
    EXPECTED_MAKE_CMD = [
        "make", "-f",
        "tensorflow/lite/micro/tools/make/Makefile",
        "third_party_downloads",
    ]

    def _make_bare_repo(self, root):
        src = os.path.join(root, "src")
        bare = os.path.join(root, "bare.git")
        _git("init", "-q", src)
        for msg in ("one", "two"):
            _git("commit", "-q", "--allow-empty", "-m", msg, cwd=src)
        tip = _git("rev-parse", "HEAD", cwd=src)
        _git("clone", "-q", "--bare", src, bare)
        return bare, tip

    def test_download_tflm_uses_shallow_fetch_and_links_both(self):
        with tempfile.TemporaryDirectory() as root:
            bare, tip = self._make_bare_repo(root)
            dl_dir = os.path.join(root, "dl")
            ws_dl_dir = os.path.join(root, "ws-dl")
            os.makedirs(dl_dir)
            os.makedirs(ws_dl_dir)

            manifest = {
                "libraries": {
                    "tflm": {"url": f"file://{bare}", "version": tip},
                },
            }
            real_run = subprocess.run
            make_calls = []

            def intercept_make(cmd, *args, **kwargs):
                if cmd and cmd[0] == "make":
                    make_calls.append(cmd)
                    fb = os.path.join(
                        kwargs["cwd"], "tensorflow", "lite", "micro",
                        "tools", "make", "downloads", "flatbuffers")
                    os.makedirs(fb, exist_ok=True)
                    return SimpleNamespace(returncode=0, stdout="", stderr="")
                return real_run(cmd, *args, **kwargs)

            with mock.patch.object(download.subprocess, "run", side_effect=intercept_make), \
                    mock.patch.object(download, "_note_fetched", wraps=download._note_fetched) as fetched, \
                    mock.patch.object(download, "_note_up_to_date", wraps=download._note_up_to_date) as cached:
                self.assertTrue(download.download_tflm(
                    {}, dl_dir, ws_dl_dir=ws_dl_dir, manifest=manifest))

            dest = os.path.join(dl_dir, f"tflite-micro-{rev_hash(tip)}")
            self.assertEqual(_git("rev-parse", "HEAD", cwd=dest), tip)
            self.assertEqual(_git("rev-list", "--count", "HEAD", cwd=dest), "1")
            for link_dir in (ws_dl_dir, dl_dir):
                self.assertEqual(
                    os.path.realpath(os.path.join(link_dir, "tflite-micro")),
                    os.path.realpath(dest))
            self.assertEqual(make_calls, [self.EXPECTED_MAKE_CMD])
            self.assertEqual(
                [c.args[0] for c in fetched.call_args_list],
                ["TFLM", "TFLM third-party"],
            )
            cached.assert_not_called()

            # Second call is a cache hit: no make call, single up-to-date note.
            with mock.patch.object(download.subprocess, "run", side_effect=intercept_make), \
                    mock.patch.object(download, "_note_fetched") as fetched2, \
                    mock.patch.object(download, "_note_up_to_date") as cached2:
                self.assertTrue(download.download_tflm(
                    {}, dl_dir, ws_dl_dir=ws_dl_dir, manifest=manifest))
            self.assertEqual(make_calls, [self.EXPECTED_MAKE_CMD])
            fetched2.assert_not_called()
            cached2.assert_called_once_with("TFLM")

    def test_download_tflm_creates_missing_dl_dir(self):
        with tempfile.TemporaryDirectory() as root:
            bare, tip = self._make_bare_repo(root)
            dl_dir = os.path.join(root, "missing", "dl")
            manifest = {
                "libraries": {
                    "tflm": {"url": f"file://{bare}", "version": tip},
                },
            }
            real_run = subprocess.run

            def intercept_make(cmd, *args, **kwargs):
                if cmd and cmd[0] == "make":
                    fb = os.path.join(
                        kwargs["cwd"], "tensorflow", "lite", "micro",
                        "tools", "make", "downloads", "flatbuffers")
                    os.makedirs(fb, exist_ok=True)
                    return SimpleNamespace(returncode=0, stdout="", stderr="")
                return real_run(cmd, *args, **kwargs)

            with mock.patch.object(download.subprocess, "run", side_effect=intercept_make):
                self.assertTrue(download.download_tflm({}, dl_dir, manifest=manifest))
            dest = os.path.join(dl_dir, f"tflite-micro-{rev_hash(tip)}")
            self.assertEqual(_git("rev-parse", "HEAD", cwd=dest), tip)
            self.assertEqual(
                os.path.realpath(os.path.join(dl_dir, "tflite-micro")),
                os.path.realpath(dest))

    def test_download_tflm_third_party_failure_returns_false(self):
        with tempfile.TemporaryDirectory() as root:
            bare, tip = self._make_bare_repo(root)
            dl_dir = os.path.join(root, "dl")
            manifest = {
                "libraries": {
                    "tflm": {"url": f"file://{bare}", "version": tip},
                },
            }
            real_run = subprocess.run

            def fail_make(cmd, *args, **kwargs):
                if cmd and cmd[0] == "make":
                    self.assertEqual(cmd, self.EXPECTED_MAKE_CMD)
                    return SimpleNamespace(returncode=2, stdout="", stderr="make boom")
                return real_run(cmd, *args, **kwargs)

            with mock.patch.object(download.subprocess, "run", side_effect=fail_make), \
                    self.assertLogs("ove", "ERROR") as logs:
                self.assertFalse(download.download_tflm({}, dl_dir, manifest=manifest))
            self.assertIn("make boom", "\n".join(logs.output))


class DownloadTarballTest(unittest.TestCase):
    def test_download_error_unlinks_partial_file_and_respects_fatal(self):
        with tempfile.TemporaryDirectory() as root:
            tarball = os.path.join(root, "dl", "pkg.tar.xz")

            def fail_retrieve(_url, path, _hook):
                with open(path, "wb") as f:
                    f.write(b"partial")
                raise OSError("boom")

            for fatal, level in ((True, "ERROR"), (False, "WARNING")):
                with self.subTest(fatal=fatal), \
                        mock.patch.object(download.urllib.request, "urlretrieve",
                                          side_effect=fail_retrieve), \
                        mock.patch.object(download.time, "sleep"), \
                        mock.patch.object(download, "_end_download_progress"), \
                        self.assertLogs("ove", level) as logs:
                    ok = download._download_tarball(
                        "https://example.invalid/pkg.tar.xz",
                        tarball, "Pkg", fatal=fatal)
                self.assertFalse(ok)
                self.assertFalse(os.path.exists(tarball))
                self.assertTrue(any(f"{level}:ove:Pkg download failed: boom" in line
                                    for line in logs.output))

    def test_bad_sha256_rejected_without_extracting(self):
        with tempfile.TemporaryDirectory() as root:
            tarball = os.path.join(root, "pkg.tar.gz")
            extract_dir = os.path.join(root, "out")
            with open(tarball, "wb") as f:
                f.write(b"not the expected archive")

            with mock.patch.object(download.subprocess, "run") as run_mock, \
                    self.assertLogs("ove", "ERROR") as logs:
                ok = download._download_tarball(
                    "https://example.invalid/pkg.tar.gz",
                    tarball, "Pkg", extract_to=extract_dir, sha256="0" * 64)
            self.assertFalse(ok)
            run_mock.assert_not_called()
            self.assertIn("sha256", "\n".join(logs.output))

    def test_good_sha256_extracts_tarball(self):
        with tempfile.TemporaryDirectory() as root:
            tarball = os.path.join(root, "pkg.tar.gz")
            extract_dir = os.path.join(root, "out")
            payload = os.path.join(root, "hello.txt")
            with open(payload, "w") as f:
                f.write("ok\n")
            with tarfile.open(tarball, "w:gz") as tf:
                tf.add(payload, arcname="hello.txt")
            with open(tarball, "rb") as f:
                good_sha = hashlib.sha256(f.read()).hexdigest()

            ok = download._download_tarball(
                "https://example.invalid/pkg.tar.gz",
                tarball, "Pkg", extract_to=extract_dir, sha256=good_sha)
            self.assertTrue(ok)
            with open(os.path.join(extract_dir, "hello.txt")) as f:
                self.assertEqual(f.read(), "ok\n")


if __name__ == "__main__":
    unittest.main()
