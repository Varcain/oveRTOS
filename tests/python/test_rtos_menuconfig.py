# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Tests for rtos_menuconfig delta handling and native config merging."""

import contextlib
import io
import os
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

from ove import rtos_menuconfig
from ove.workspace import parse_dotconfig


class MenuconfigDeltaTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.ref = self.root / "ref.config"
        self.cfg = self.root / ".config"
        self.rtos_cfg = self.root / "rtos.config"
        self.ws = SimpleNamespace(rtos_config_path=str(self.rtos_cfg))
        self.ref.write_text("CONFIG_A=y\n# CONFIG_B is not set\n",
                            encoding="utf-8")
        self.cfg.write_text("CONFIG_A=y\n# CONFIG_B is not set\n",
                            encoding="utf-8")

    def _run_delta(self, fake_run):
        buf = io.StringIO()
        with mock.patch.object(rtos_menuconfig, "run", side_effect=fake_run), \
                contextlib.redirect_stdout(buf):
            rtos_menuconfig._run_menuconfig_and_save_delta(
                self.ws, "NuttX", str(self.cfg), str(self.ref),
                ["menuconfig"], {})
        return buf.getvalue()

    def test_no_change_leaves_rtos_config_untouched(self):
        out = self._run_delta(
            lambda *_a, **_kw: SimpleNamespace(returncode=0))
        self.assertIn("No changes made.", out)
        self.assertFalse(self.rtos_cfg.exists())

        self.rtos_cfg.write_text("CONFIG_B=y\n", encoding="utf-8")
        out = self._run_delta(
            lambda *_a, **_kw: SimpleNamespace(returncode=0))
        self.assertIn("No changes made.", out)
        self.assertEqual(self.rtos_cfg.read_text(encoding="utf-8"),
                         "CONFIG_B=y\n")

    def test_save_delta_writes_rtos_config(self):
        def fake_menu(*_a, **_kw):
            self.cfg.write_text("CONFIG_A=y\nCONFIG_B=y\n", encoding="utf-8")
            return SimpleNamespace(returncode=0)

        out = self._run_delta(fake_menu)
        self.assertIn("1 options changed", out)
        saved = self.rtos_cfg.read_text(encoding="utf-8")
        self.assertIn("CONFIG_B=y\n", saved)
        self.assertNotIn("CONFIG_A", saved)

    def test_revert_all_removes_rtos_config(self):
        self.rtos_cfg.write_text("CONFIG_B=y\n", encoding="utf-8")
        self.cfg.write_text("CONFIG_A=y\nCONFIG_B=y\n", encoding="utf-8")

        def fake_menu(*_a, **_kw):
            self.cfg.write_text("CONFIG_A=y\n# CONFIG_B is not set\n",
                                encoding="utf-8")
            return SimpleNamespace(returncode=0)

        out = self._run_delta(fake_menu)
        self.assertIn("rtos.config removed", out)
        self.assertFalse(self.rtos_cfg.exists())

    def test_nonzero_exit_propagates_code(self):
        with self.assertRaises(SystemExit) as exc:
            self._run_delta(lambda *_a, **_kw: SimpleNamespace(returncode=2))
        self.assertEqual(exc.exception.code, 2)


class NuttxBoardOverlayTest(unittest.TestCase):
    def test_f746_i2c_controller_and_timeout(self):
        tree = Path(__file__).resolve().parents[2]
        board = "stm32f746g-discovery"
        benchmark = tree / "tests/benchmarks/c/heap"
        with tempfile.TemporaryDirectory() as gen:
            (Path(gen) / "nuttx_defconfig").touch()
            ws = SimpleNamespace(gen_dir=gen, board_name=board,
                                 board_dir=tree / "boards" / board)
            for enabled, linux, app, ticks in (
                (False, False, None, None),
                (True, False, None, 3),
                (True, True, None, 25),
                (True, False, benchmark, 25),
            ):
                with self.subTest(i2c=enabled, linux=linux, app=app):
                    ws.config = {"CONFIG_OVE_I2C": enabled, "CONFIG_OVE_LINUX": linux}
                    ws.app_dir = app
                    cfg = parse_dotconfig(rtos_menuconfig.merge_rtos_config_layers(ws, "nuttx"))
                    for key in ("I2C", "I2C_DRIVER", "STM32F7_I2C3", "I2C_POLLED"):
                        self.assertEqual(cfg.get("CONFIG_" + key, False), enabled, key)
                    self.assertEqual(cfg.get("CONFIG_STM32F7_I2CTIMEOMS"), 25 if enabled else None)
                    self.assertEqual(cfg.get("CONFIG_STM32F7_I2CTIMEOTICKS"), ticks)
                    self.assertEqual(cfg.get("CONFIG_USEC_PER_TICK"), 1000 if linux or app else None)


class WriteZephyrMergedConfTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.ws_dir = self.root / "ws"
        self.gen_dir = self.ws_dir / "generated"
        self.app_dir = self.root / "app"
        self.gen_dir.mkdir(parents=True)
        self.app_dir.mkdir(parents=True)
        self.ws = SimpleNamespace(
            workspace_dir=str(self.ws_dir),
            gen_dir=str(self.gen_dir),
            app_dir=str(self.app_dir),
            rtos_config_path=str(self.ws_dir / "rtos.config"),
        )
        (self.gen_dir / "prj.conf").write_text("CONFIG_BASE=y\n",
                                               encoding="utf-8")
        (self.app_dir / "prj.conf").write_text("CONFIG_APP=y\n",
                                               encoding="utf-8")

    def test_merges_layers_and_rtos_config_without_sentinel(self):
        Path(self.ws.rtos_config_path).write_text("CONFIG_USER=y\n",
                                                  encoding="utf-8")
        merged = rtos_menuconfig.write_zephyr_merged_conf(self.ws)
        self.assertEqual(merged, os.path.abspath(self.gen_dir / "merged_prj.conf"))
        text = Path(merged).read_text(encoding="utf-8")
        self.assertIn("CONFIG_BASE=y\n", text)
        self.assertIn("CONFIG_APP=y\n", text)
        self.assertIn("CONFIG_USER=y\n", text)
        self.assertLess(text.index("CONFIG_BASE=y"), text.index("CONFIG_APP=y"))
        self.assertLess(text.index("CONFIG_APP=y"), text.index("CONFIG_USER=y"))
        self.assertFalse((self.ws_dir / ".rtos_config_applied_sha256").exists())

    def test_merges_without_rtos_config(self):
        merged = rtos_menuconfig.write_zephyr_merged_conf(self.ws)
        text = Path(merged).read_text(encoding="utf-8")
        self.assertIn("CONFIG_BASE=y\n", text)
        self.assertIn("CONFIG_APP=y\n", text)
        self.assertNotIn("User customizations", text)
        self.assertFalse((self.ws_dir / ".rtos_config_applied_sha256").exists())


class ZephyrMenuconfigOrderingTest(unittest.TestCase):
    def test_checks_zephyr_sources_before_sdk_and_lxp(self):
        ws = SimpleNamespace(ove_dir="/nonexistent")
        with mock.patch.object(rtos_menuconfig, "venv"), \
                mock.patch("ove.build._check_rtos_sources",
                           side_effect=SystemExit(1)) as check_sources, \
                mock.patch("ove.manifest.load_manifest") as load_manifest, \
                mock.patch("ove.build._zephyr_build_env") as build_env:
            with self.assertRaises(SystemExit) as exc:
                rtos_menuconfig._run_zephyr_menuconfig(ws, {})

        self.assertEqual(exc.exception.code, 1)
        check_sources.assert_called_once_with(ws, "zephyr")
        load_manifest.assert_not_called()
        build_env.assert_not_called()


if __name__ == "__main__":
    unittest.main()
