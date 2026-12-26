# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

import inspect
import os
import runpy
import subprocess
import sys
import unittest
from pathlib import Path
from tempfile import TemporaryDirectory
from unittest import mock

from ove import allconfigs, completion, test
from ove.testing import linux
from ove.workspace import WORKSPACE_DIR_ENV


class TestTargets(unittest.TestCase):
    def test_registry_and_groups(self):
        self.assertEqual(len(test.TEST_TARGETS), 147)
        self.assertEqual(test.SIM_TESTS, [
            "lxp-layout-config", "stub", "cpp", "rust", "rust-lvgl", "zig", "nuttx", "zephyr"])
        for name, runner in test.TEST_TARGETS.items():
            with self.subTest(name=name):
                inspect.signature(runner).bind("root", "output")
        groups = test.SIM_TESTS + test.QEMU_TESTS + test.RENODE_TESTS + test.HW_TESTS
        self.assertEqual(len(groups), len(set(groups)))
        self.assertTrue(set(groups) <= test.TEST_TARGETS.keys())
        self.assertTrue(set(groups).isdisjoint(linux.LINUX_TARGETS))
        self.assertEqual(completion._TEST_NAMES, sorted(test.TEST_TARGETS) +
                         ["sim", "qemu", "renode", "hw", "all"])


class LinuxDrives(unittest.TestCase):
    def setUp(self):
        temp = TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.output = self.root / "output"
        self.output.mkdir()
        (self.output / "current").symlink_to("active")
        (self.root / ".config").symlink_to("output/current/.config")

    def test_all_drives_use_inactive_workspace(self):
        self.assertEqual(len(linux.LINUX_TARGETS), 22)
        for label in linux.LINUX_TARGETS:
            with (
                self.subTest(label=label),
                mock.patch.dict(os.environ, {WORKSPACE_DIR_ENV: "active"}),
                mock.patch.object(allconfigs, "_run_command", return_value=0) as stage,
                mock.patch.object(linux.download, "native_qemu", return_value="/qemu"),
                mock.patch.object(linux, "_run_test_binary") as drive,
            ):
                result = test.TEST_TARGETS[label](str(self.root), self.output)
                self.assertIs(result, drive.return_value)
                cmd, suite = drive.call_args.args
                self.assertEqual(suite, label)
                env = drive.call_args.kwargs["env"]
                ws = Path(env[WORKSPACE_DIR_ENV])
                self.assertEqual(ws.parents[2], self.output)
                self.assertEqual(os.environ[WORKSPACE_DIR_ENV], "active")
                engine = label.split("-")[1]
                name = label.split("-")[-1]
                if label == "linux-abi-switch":
                    engine, name = "freertos", "abi_switch"
                    stage.assert_not_called()
                else:
                    commands = [c.args[0] for c in stage.call_args_list]
                    self.assertEqual(commands[0][1], "defconfig-fragments")
                    self.assertEqual(commands[0][-1], "--no-activate")
                    self.assertEqual([c[1] for c in commands[-3:]], ["download", "configure", "build"])
                    for call in stage.call_args_list:
                        self.assertEqual(call.args[1][WORKSPACE_DIR_ENV], str(ws))
                    if name in ("slots", "hardfloat"):
                        self.assertEqual(stage.call_args_list[1].args[1]["KCONFIG_CONFIG"], str(ws / ".config"))
                        settings = (["OVE_LINUX_GUEST_SLOTS=1x2M 7x512K"] if name == "slots" else
                                    ["OVE_LINUX_GUEST_FLOAT_ABI_HARD=y", "OVE_LINUX_GUEST_FP_SELFTEST=y"])
                        self.assertEqual(commands[1][1:], ["--kconfig", "Config.in", *settings])
                if name == "hardfloat":
                    name = "fpcheck"
                logdir = self.output / "tests" / label
                args = [str(logdir / f"{name}.log")]
                if name == "slots":
                    images = ws / "images"
                    if engine == "freertos":
                        images /= "hard-guest-soft"
                    args = [str(images / "firmware.elf"), str(logdir)]
                if name == "fbmap":
                    args.insert(0, str(ws))
                    self.assertEqual(env["OVE_QEMU_SYSTEM_ARM"], "/qemu")
                if name in ("dashboard", "slots"):
                    engine = "freertos"
                script = self.root / "tests" / "sim" / f"{engine}-linux" / f"{name}_drive.py"
                self.assertEqual(cmd, [sys.executable, str(script), *args])
                self.assertEqual(os.readlink(self.output / "current"), "active")
                self.assertEqual(os.readlink(self.root / ".config"), "output/current/.config")

    def run_abi_switch(self, workspace):
        script = Path(__file__).resolve().parents[1] / "sim/freertos-linux/abi_switch_drive.py"
        commands = []

        def run(cmd, **kwargs):
            commands.append((cmd[1:], os.environ[WORKSPACE_DIR_ENV]))
            # Stop each leg before it needs real firmware.
            return subprocess.CompletedProcess(cmd, int(cmd[1] == "build"), stdout="")

        with (
            mock.patch.dict(os.environ, {WORKSPACE_DIR_ENV: workspace}),
            mock.patch("os.getcwd", return_value=str(self.root)),
            mock.patch.object(sys, "path", sys.path.copy()),
            mock.patch("builtins.print"),
            mock.patch.object(sys, "argv", [str(script), str(self.root / "switch.log")]),
            mock.patch("subprocess.run", side_effect=run),
            mock.patch("kconfiglib.Kconfig") as kconfig,
            self.assertRaises(SystemExit) as exit_status,
        ):
            runpy.run_path(str(script), run_name="__main__")
        self.assertEqual(exit_status.exception.code, 1)
        return commands, kconfig.return_value

    def test_abi_switch_empty_workspace(self):
        ws = self.output / "qemu-mps2-an500/freertos/linux_interop-abi-switch"
        commands, config = self.run_abi_switch("")
        expected = [
            ["defconfig-fragments", "qemu.freertos.linux_interop", "--no-activate"],
            ["download"],
        ] + [["configure"], ["build"]] * 3
        self.assertEqual(commands, [(cmd, str(ws)) for cmd in expected])
        select = mock.call.__getitem__
        expected_calls = []
        for abi in ("SOFT", "HARD", "SOFT"):
            expected_calls.extend(select(f"OVE_LINUX_GUEST_FLOAT_ABI_{abi}").set_value(2).call_list())
            expected_calls.extend(select("OVE_LINUX_GUEST_FP_SELFTEST").set_value(0).call_list())
        self.assertEqual(config.syms.mock_calls, expected_calls)
        for operation in (config.load_config, config.write_config):
            self.assertEqual(operation.call_args_list, [mock.call(str(ws / ".config"))] * 3)

    def test_abi_switch_rejects_active_workspace(self):
        (self.output / "active").mkdir()
        (self.output / "active/.config").touch()
        commands, config = self.run_abi_switch(str(self.output / "current"))
        self.assertEqual(commands, [])
        config.write_config.assert_not_called()
        self.assertIn("active workspace", (self.root / "switch.log").read_text())

    def test_selected_test_workspace_is_protected(self):
        current = self.output / "current"
        current.unlink()
        current.symlink_to("qemu-mps2-an500/freertos/linux_interop-test")
        with mock.patch.object(allconfigs, "_run_pipeline") as pipeline:
            result = test.TEST_TARGETS["qemu-freertos-linux-segv"](str(self.root), self.output)
        pipeline.assert_not_called()
        self.assertEqual(result.failed, 1)

    def test_failed_setup_stops_drive(self):
        label = "qemu-freertos-linux-slots"
        with (
            mock.patch.object(allconfigs, "_run_command", side_effect=[0, 1]),
            mock.patch.object(linux, "_run_test_binary") as drive,
        ):
            result = test.TEST_TARGETS[label](str(self.root), self.output)
        drive.assert_not_called()
        self.assertEqual(result, test.TestResults(label, failed=1, failed_names=["firmware build"]))

    def test_drive_failure(self):
        label = "qemu-zephyr-linux-segv"
        with (
            mock.patch.object(allconfigs, "_run_pipeline", return_value=(True, 1)) as pipeline,
            mock.patch("ove.testing.common._run_owned_test_process", return_value=1),
        ):
            result = test.TEST_TARGETS[label](str(self.root), self.output)
        self.assertEqual(pipeline.call_args.args[2][2], "qemu-mps2-an521.zephyr.linux_interop_minimal")
        self.assertEqual(result, test.TestResults(label, failed=1))
