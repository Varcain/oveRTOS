# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Check that Linux builds stage one rootfs.cpio and its consumers read it."""

import os
import subprocess
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

from ove import build, buildroot, image_id, rtos_menuconfig, web_bundle
from ove.utils import hash_file

ROOT = Path(__file__).resolve().parents[2]
BOARDS = ROOT / "boards"


class LinuxRootfsTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()
        self.ws = SimpleNamespace(
            ove_dir=str(self.root / "ove"), workspace_dir=str(self.root / "ws"),
            build_dir=str(self.root / "ws/build"),
            output_dir=str(self.root / "ove/output"), linux_guest_float_abi="soft",
            board_dir=None, app_dir=None, config={})
        os.makedirs(self.ws.build_dir)
        self.link = Path(self.ws.build_dir, "rootfs.cpio")
        env = mock.patch.dict(os.environ)
        env.start()
        self.addCleanup(env.stop)
        os.environ.pop(build.LINUX_ROOTFS_ENV, None)

    def _file(self, rel, data=b"070701"):
        path = self.root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        return path

    def test_stages_the_pinned_output_then_env(self):
        # Lines a saved workspace may still hold for a local tree are ignored.
        self.ws.config.update({"CONFIG_OVE_BUILDROOT": "../br",
                               "CONFIG_OVE_LINUX_ROOTFS_OUTPUT": "output"})
        self._file("br/output/images/rootfs.cpio")
        built = self._file("ove/output/buildroot/overtos_fdpic/images/rootfs.cpio")
        build._stage_linux_rootfs(self.ws)
        self.assertEqual(self.link.resolve(), built)
        self.assertFalse(os.path.isabs(os.readlink(self.link)))

        other = self._file("published.cpio")
        os.environ[build.LINUX_ROOTFS_ENV] = str(other)
        build._stage_linux_rootfs(self.ws)
        self.assertEqual(self.link.resolve(), other)

    def test_buildroot_config_stages_the_private_output(self):
        self._file("ws/buildroot.config", b"BR2_X=y\n")
        built = self._file("ws/build/buildroot/overtos_fdpic/images/rootfs.cpio")
        build._stage_linux_rootfs(self.ws)
        self.assertEqual(self.link.resolve(), built)
        self.assertFalse((self.root / "ove/output/buildroot").exists())

    def test_build_runs_buildroot_unless_the_env_names_a_rootfs(self):
        vars(self.ws).update(require_config=lambda: None,
                             ensure_dirs=lambda: None, rtos="freertos")
        cases = [(True, "", None, 1), (True, "", "env.cpio", 0),
                 (True, "../br", None, 1), (False, "", None, 0)]
        for linux, tree, env, calls in cases:
            with self.subTest(linux=linux, tree=tree, env=env):
                if env:
                    os.environ[build.LINUX_ROOTFS_ENV] = str(self.root / env)
                else:
                    os.environ.pop(build.LINUX_ROOTFS_ENV, None)
                self.ws.config.update({"CONFIG_OVE_LINUX": linux,
                                       "CONFIG_OVE_BUILDROOT": tree})
                with mock.patch("ove.manifest.warn_if_dirty"), \
                        mock.patch.object(build.logger, "warning"), \
                        mock.patch.object(build, "_preflight_check"), \
                        mock.patch.object(build, "_check_generated_current"), \
                        mock.patch.object(build, "_write_build_id_header",
                                          side_effect=StopIteration), \
                        mock.patch.object(buildroot, "ensure_rootfs",
                                          return_value="/built.cpio") as ensure, \
                        self.assertRaises(StopIteration):
                    build.build(self.ws)
                self.assertEqual(ensure.call_count, calls)

    def test_missing_rootfs_only_warns(self):
        for env, hint in ((None, "'ove buildroot'"),
                          ("gone.cpio", build.LINUX_ROOTFS_ENV)):
            with self.subTest(env=env):
                if env:
                    os.environ[build.LINUX_ROOTFS_ENV] = str(self.root / env)
                with self.assertLogs("ove", "WARNING") as logs:
                    build._stage_linux_rootfs(self.ws)
                self.assertIn(hint, logs.output[0])
                self.assertTrue(self.link.is_symlink())
                self.assertFalse(self.link.exists())

    def test_qemu_run_loads_the_staged_rootfs(self):
        target = self._file("rootfs.cpio")
        qemu = self._file("bin/qemu-system-arm", b'#!/bin/sh\necho "$@"\n')
        qemu.chmod(0o755)
        for board in ("qemu-mps2-an500", "qemu-mps2-an521"):
            with self.subTest(board=board):
                ws = self.root / board
                self._file(f"{board}/.config", b"CONFIG_OVE_LINUX=y\n"
                           b"CONFIG_OVE_LINUX_ROOTFS_BASE=0x60000000\n"
                           b"CONFIG_OVE_LINUX_ROOTFS_SIZE=0x01000000\n"
                           b"CONFIG_OVE_LINUX_GUEST_POOL_BASE=0x61000000\n"
                           b"CONFIG_OVE_LINUX_GUEST_POOL_SIZE=0x00800000\n")
                elf = self._file(f"{board}/images/firmware.elf", b"")
                (ws / "build").mkdir()
                (ws / "build/rootfs.cpio").symlink_to(target)
                cmd = [str(BOARDS / board / "qemu-run.sh"), str(elf),
                       "--headless", "--no-net", "--no-gdb"]
                # Linux builds run only on the QEMU 'ove run' provides.
                os.environ.pop("OVE_QEMU_SYSTEM_ARM", None)
                run = subprocess.run(cmd, stdin=subprocess.DEVNULL,
                                     capture_output=True, text=True, timeout=30)
                self.assertNotEqual(run.returncode, 0)
                self.assertIn("need ove's QEMU", run.stderr)
                os.environ["OVE_QEMU_SYSTEM_ARM"] = str(qemu)
                run = subprocess.run(cmd, stdin=subprocess.DEVNULL,
                                     capture_output=True, text=True, timeout=30)
                self.assertEqual(run.returncode, 0, run.stderr)
                self.assertIn(f"loader,file={ws}/build/rootfs.cpio,", run.stdout)
                # The PSRAM reaches the end of the guest pool.
                self.assertIn("-m 24 ", run.stdout)
                # A rootfs larger than its window is refused, not loaded.
                cfg = ws / ".config"
                cfg.write_bytes(cfg.read_bytes().replace(b"SIZE=0x01000000",
                                                         b"SIZE=0x4"))
                run = subprocess.run(cmd, stdin=subprocess.DEVNULL,
                                     capture_output=True, text=True, timeout=30)
                self.assertNotEqual(run.returncode, 0)
                self.assertIn("the rootfs window holds 4", run.stderr)

    def test_web_bundle_serves_the_staged_rootfs(self):
        self._file("ove/output/buildroot/overtos_fdpic/images/rootfs.cpio",
                   b"buildroot")
        staged = self._file("staged.cpio", b"staged")
        os.utime(staged, (946684800, 946684800))  # 2000-01-01
        self.link.symlink_to(staged)
        self.ws.ove_dir = str(ROOT)
        self.ws.config.update({"CONFIG_OVE_LINUX_ROOTFS_BASE": "0x60000000",
                               "CONFIG_OVE_LINUX_ROOTFS_SIZE": "0x01000000",
                               "CONFIG_OVE_LINUX_GUEST_POOL_BASE": "0x61000000",
                               "CONFIG_OVE_LINUX_GUEST_POOL_SIZE": "0x00800000"})
        serve = self.root / "serve"
        serve.mkdir()
        args = web_bundle.personality_web_config(self.ws, [], str(serve))["args"]
        self.assertEqual(args[args.index("-m") + 1], "24")
        served = serve / "rootfs.cpio"
        self.assertEqual(served.read_bytes(), b"staged")
        # A fresh mtime, so a browser that cached a newer rootfs reloads it.
        self.assertGreater(served.stat().st_mtime, 946684800)
        # A rootfs larger than its window is refused, not served.
        self.ws.config["CONFIG_OVE_LINUX_ROOTFS_SIZE"] = "0x4"
        with self.assertLogs("ove", "ERROR"), self.assertRaises(SystemExit):
            web_bundle.personality_web_config(self.ws, [], str(serve))

    def test_rtos_menuconfig_stages_before_cmake(self):
        for linux in (True, False):
            with self.subTest(linux=linux):
                calls = mock.Mock()
                ws = SimpleNamespace(
                    require_config=lambda: None, ensure_dirs=lambda: None,
                    toolchain_env=dict, rtos="zephyr",
                    config={"CONFIG_OVE_LINUX": linux})
                with mock.patch.object(rtos_menuconfig, "Workspace", return_value=ws), \
                        mock.patch.object(rtos_menuconfig, "configure_all"), \
                        mock.patch.object(build, "_stage_linux_rootfs", calls.stage), \
                        mock.patch.object(rtos_menuconfig, "_run_zephyr_menuconfig",
                                          calls.menuconfig):
                    rtos_menuconfig.cmd_rtos_menuconfig(SimpleNamespace(rtos=None))
                names = [c[0] for c in calls.mock_calls]
                self.assertEqual(names, ["stage", "menuconfig"] if linux else ["menuconfig"])
                if linux:  # staging only, never a Buildroot build
                    calls.stage.assert_called_once_with(ws)

    def test_image_id_hashes_the_staged_rootfs(self):
        target = self._file("rootfs.cpio")
        self.link.symlink_to(target)
        info = image_id._rootfs(self.ws)
        self.assertEqual(info["path"], os.path.realpath(target))
        self.assertEqual(info["sha256"], hash_file(str(target)))
        self.assertNotIn("output", info)


if __name__ == "__main__":
    unittest.main()
