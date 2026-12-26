# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


class MakefileTargetsTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        shutil.copy(ROOT / "Makefile", self.root)
        for file in ("config/requirements.txt", "config/ove-cli/pyproject.toml", ".venv/.stamp"):
            path = self.root / file
            path.parent.mkdir(parents=True, exist_ok=True)
            path.touch()

    def make(self, *args):
        return subprocess.check_output(
            ["make", "--no-print-directory", *args], cwd=self.root, text=True, timeout=15)

    def test_dev_mode_targets(self):
        for dep in ("buildroot", "lxp", "zephyr", "nuttx", "nuttx-apps"):
            command = "nuttx --apps" if dep == "nuttx-apps" else dep
            for action in ("modify", "reset", "finish"):
                target = f"{dep}-{action}"
                with self.subTest(target=target):
                    (self.root / target).touch()
                    result = self.make(target, "OVE=echo")
                    self.assertEqual(result.splitlines(), [f"{command} --{action}"])

    def test_dev_mode_help(self):
        help_text = self.make("help")
        self.assertIn("make buildroot-modify", help_text)
        self.assertIn("make nuttx-apps-modify", help_text)

    def test_board_lists_require_manifest(self):
        (self.root / "boards/qemu-mps2").mkdir(parents=True)
        board = self.root / "boards/qemu-mps2-an500"
        board.mkdir()
        (board / "board.yaml").touch()
        help_text = self.make("help")
        self.assertIn("clean-sources", help_text)
        self.assertIn("qemu-mps2-an500", help_text)
        self.assertNotIn("qemu-mps2 ", help_text)
        matrix = self.make("alldefconfigs", "OVE=echo")
        self.assertIn("allconfigs qemu-mps2-an500.freertos", matrix)
        self.assertNotIn("allconfigs qemu-mps2.", matrix)

    def test_board_names_are_literal(self):
        name = "test (rev2) 'board' `touch unexpected`"
        board = self.root / "boards" / name
        (board / "freertos").mkdir(parents=True)
        (board / "board.yaml").touch()
        self.assertIn(f"{name}  [freertos ]", self.make("help"))
        matrix = self.make("alldefconfigs", "OVE=echo")
        self.assertIn(f"allconfigs {name}.freertos", matrix.splitlines())
        self.assertFalse((self.root / "unexpected").exists())

    def test_clean_fallback_respects_workspace_override(self):
        output = self.root / "output"
        active = output / "active"
        selected = output / "other workspace"
        for workspace in (active, selected):
            for name in ("build", "generated", "images"):
                (workspace / name).mkdir(parents=True)
            (workspace / "toolchain").symlink_to(output / "missing")
        (output / "current").symlink_to(active)
        self.make("clean", "OVE=false", f"OVE_WORKSPACE_DIR={selected}")
        self.assertEqual(list(selected.iterdir()), [])
        self.assertEqual({p.name for p in active.iterdir()},
                         {"build", "generated", "images", "toolchain"})

    def test_clean_fallback_only_removes_active_artifacts(self):
        output = self.root / "output"
        active = output / "board/rtos/app"
        inactive = output / "board/rtos/other/build"
        shared = output / "shared/build"
        for path in (inactive, shared, active / "build", active / "generated", active / "images"):
            path.mkdir(parents=True)
        (active / "toolchain").symlink_to(shared)
        self.make("clean", "OVE=false", "OVE_WORKSPACE_DIR=")
        self.assertTrue(shared.exists())
        self.assertTrue((active / "build").exists())
        (output / "current").symlink_to(active)
        self.make("clean", "OVE=false", "OVE_WORKSPACE_DIR=")
        self.assertEqual(list(active.iterdir()), [])
        self.assertTrue((output / "current").is_symlink())
        self.assertTrue(inactive.exists())
        self.assertTrue(shared.exists())

    def test_external_all_forwards_flags_once(self):
        result = self.make("-f", str(ROOT / "config/make/ove_app.mk"),
                           f"OVE_DIR={self.root}", f"APP_DIR={self.root}",
                           "OVE=echo", "V=1", "JSON=1", "DRYRUN=1", "all")
        self.assertEqual(result.splitlines(), ["-v all --json --dry-run"])
