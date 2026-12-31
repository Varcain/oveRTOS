# Copyright (C) 2027 Kamil Lulko <kamil.lulko@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check clock selection for modules with finite deadlines."""

import tempfile
import unittest
from pathlib import Path

import kconfiglib
from ove_config_cmake import ROOT, evaluate


class DeadlineClockTest(unittest.TestCase):
    def test_deadline_modules_select_time(self):
        modules = ("OVE_SYNC", "OVE_NET", "OVE_QUEUE", "OVE_STREAM", "OVE_EVENTGROUP")
        for rtos in ("freertos", "nuttx", "zephyr"):
            engine = "OVE_RTOS_" + rtos.upper()
            with tempfile.TemporaryDirectory() as tmp:
                path = Path(tmp) / "Config.in"
                path.write_text(f"config {engine}\n    def_bool y\n"
                                f'source "{ROOT}/config/Config.in.modules"\n')
                syms = kconfiglib.Kconfig(str(path), warn=False).syms
            syms["OVE_TIME"].set_value("n")
            for enabled in ((), *((name,) for name in modules), modules):
                with self.subTest(rtos=rtos, enabled=enabled):
                    for name in modules:
                        syms[name].set_value("y" if name in enabled else "n")
                    config = {"CONFIG_" + name: syms[name].str_value == "y"
                              for name in (engine, "OVE_TIME", *modules)}
                    self.assertEqual(tuple(m for m in modules if config["CONFIG_" + m]), enabled)
                    self.assertEqual(config["CONFIG_OVE_TIME"], bool(enabled))
                    sources = evaluate(config)["OVE_BACKEND_SOURCES"]
                    clock = f"backends/{rtos}/{rtos}_time.c"
                    self.assertEqual(sources.count(clock), 1 if enabled else 0)
