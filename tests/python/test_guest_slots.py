# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later
"""Linux guest slots and tmpfs pool sizes in the rendered config."""

import contextlib
import io
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace

import kconfiglib
from ove.configure.templates import generate_configs, guest_slots

ROOT = Path(__file__).resolve().parents[2]


def render_cmake(rtos="FREERTOS", **extra):
    config = {f"CONFIG_OVE_RTOS_{rtos}": True, "CONFIG_OVE_BOARD_QEMU_MPS2_AN500": True,
              "CONFIG_OVE_LINUX": True, "CONFIG_OVE_LINUX_GUEST_POOL_BASE": 0x61000000, **extra}
    with tempfile.TemporaryDirectory() as gen_dir, contextlib.redirect_stdout(io.StringIO()):
        generate_configs(SimpleNamespace(config=config, gen_dir=gen_dir, ove_dir=str(ROOT),
                                         board_dir=None, toolchain_dir=None))
        return (Path(gen_dir) / "ove_config.cmake").read_text()


class GuestSlotsTest(unittest.TestCase):
    def test_classes_are_merged_and_sorted_largest_first(self):
        slots = guest_slots("6x512K 1x2M 1x512K")
        self.assertEqual(slots, {"classes": [(0x200000, 1), (0x80000, 7)], "regions": 8,
                                 "largest": 0x200000, "bytes": 0x580000})
        self.assertIsNone(guest_slots(""))

    def test_malformed_strings_fail(self):
        for text in ("3x500K", "0x512K", "1x2G", "1x0K", "abc", "1x2M x", "1x2M6x512K", "1x2MB"):
            with self.subTest(text=text), contextlib.redirect_stdout(io.StringIO()):
                with self.assertRaises(SystemExit):
                    guest_slots(text)

    def test_slots_define_the_pool_layout(self):
        for rtos, psram in (("FREERTOS", False), ("FREERTOS", True), ("NUTTX", False),
                            ("ZEPHYR", False)):
            with self.subTest(rtos=rtos, psram=psram):
                text = render_cmake(rtos, CONFIG_OVE_LINUX_GUEST_SLOTS="6x512K 1x2M 1x512K",
                                    CONFIG_OVE_LINUX_QEMU_PSRAM_256M=psram)
                self.assertEqual(text.count("LXP_NREG="), 1)
                self.assertIn("LXP_NREG=8 LXP_DYN_POOL_SIZE=0x200000u OVE_LXP_POOL_BYTES=0x580000u", text)
                self.assertIn("[==[OVE_LXP_POOL_CLASSES={0x200000u, 1u}, {0x80000u, 7u}]==]", text)

    def test_qtmusic_eligibility(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "Config.in"
            path.write_text("".join(f'config OVE_{name}\n    bool "enable"\n    default n\n'
                                    for name in ("APP_LINUX_INTEROP", "BOARD_QEMU_MPS2_AN500",
                                                 "RTOS_FREERTOS", "RTOS_NUTTX", "RTOS_ZEPHYR",
                                                 "SIM_WEB"))
                            + 'config ZEPHYR_FPU\n    bool "fpu"\n    default y\n'
                            + f'source "{ROOT}/config/Config.in.modules"\n')
            syms = kconfiglib.Kconfig(str(path), warn=False).syms
        syms["OVE_APP_LINUX_INTEROP"].set_value(2)
        syms["OVE_BOARD_QEMU_MPS2_AN500"].set_value(2)
        syms["OVE_LINUX"].set_value(2)
        self.assertIn("OVE_LINUX_QTMUSIC", syms)
        qt = syms["OVE_LINUX_QTMUSIC"]

        # Without any RTOS selected, qtmusic is ineligible.
        self.assertEqual(qt.str_value, "n")

        # Eligible by default on FreeRTOS, NuttX, and Zephyr (native and web),
        # and disabled by hard-float guest ABI on every engine.
        for rtos in ("RTOS_FREERTOS", "RTOS_NUTTX", "RTOS_ZEPHYR"):
            with self.subTest(rtos=rtos):
                syms["OVE_" + rtos].set_value(2)
                self.assertEqual(qt.str_value, "y")
                syms["OVE_SIM_WEB"].set_value(2)
                self.assertEqual(qt.str_value, "y")
                syms["OVE_SIM_WEB"].set_value(0)
                syms["OVE_LINUX_GUEST_FLOAT_ABI_HARD"].set_value(2)
                self.assertEqual(qt.str_value, "n")
                syms["OVE_LINUX_GUEST_FLOAT_ABI_SOFT"].set_value(2)
                self.assertEqual(qt.str_value, "y")
                syms["OVE_" + rtos].set_value(0)

        syms["OVE_RTOS_FREERTOS"].set_value(2)
        for name in ("APP_LINUX_INTEROP", "BOARD_QEMU_MPS2_AN500"):
            self.assertEqual(qt.str_value, "y")
            syms["OVE_" + name].set_value(0)
            self.assertEqual(qt.str_value, "n")
            syms["OVE_" + name].set_value(2)
        syms["OVE_LINUX_QEMU_PSRAM_256M"].set_value(2)
        self.assertEqual(qt.str_value, "n")
        syms["OVE_LINUX_QEMU_PSRAM_256M"].set_value(0)
        self.assertEqual(qt.str_value, "y")

    def test_qtmusic_slot_defaults(self):
        for rtos in ("FREERTOS", "NUTTX", "ZEPHYR"):
            with self.subTest(rtos=rtos):
                qt = dict(CONFIG_OVE_LINUX_QTMUSIC=True, CONFIG_OVE_LINUX_GUEST_SLOTS="")
                default_cmake = render_cmake(rtos, **qt)
                self.assertIn(
                    "LXP_NREG=8 LXP_DYN_POOL_SIZE=0x200000u OVE_LXP_POOL_BYTES=0x580000u",
                    default_cmake,
                )
                self.assertIn(
                    "[==[OVE_LXP_POOL_CLASSES={0x200000u, 1u}, {0x80000u, 7u}]==]",
                    default_cmake,
                )
                qt["CONFIG_OVE_LINUX_GUEST_SLOTS"] = "1x2M 5x512K"
                override_cmake = render_cmake(rtos, **qt)
                self.assertIn(
                    "LXP_NREG=6 LXP_DYN_POOL_SIZE=0x200000u OVE_LXP_POOL_BYTES=0x480000u",
                    override_cmake,
                )
                self.assertIn(
                    "[==[OVE_LXP_POOL_CLASSES={0x200000u, 1u}, {0x80000u, 5u}]==]",
                    override_cmake,
                )

    def test_empty_string_keeps_the_board_layout(self):
        for rtos, nreg in (("FREERTOS", 10), ("NUTTX", 6), ("ZEPHYR", 6)):
            with self.subTest(rtos=rtos):
                text = render_cmake(rtos, CONFIG_OVE_LINUX_GUEST_SLOTS="")
                self.assertEqual(text, render_cmake(rtos))
                self.assertEqual(text.count("LXP_NREG="), 1)
                self.assertIn(f"add_compile_definitions(LXP_NREG={nreg})", text)
                self.assertNotIn("OVE_LXP_POOL", text)

    def test_tmpfs_pool_overrides(self):
        for rtos in ("FREERTOS", "NUTTX", "ZEPHYR"):
            for web in (False, True):
                with self.subTest(rtos=rtos, web=web):
                    text = render_cmake(rtos, CONFIG_OVE_APP_LINUX_INTEROP=True,
                                        CONFIG_OVE_SIM_WEB=web)
                    self.assertIn("add_compile_definitions(LXP_WFS_POOL=0x50000u)", text)
        for rtos in ("FREERTOS", "NUTTX", "ZEPHYR"):
            with self.subTest(rtos=rtos):
                self.assertNotIn("LXP_WFS_POOL=", render_cmake(rtos))
                f746 = render_cmake(rtos, CONFIG_OVE_APP_LINUX_INTEROP=True,
                                    CONFIG_OVE_BOARD_QEMU_MPS2_AN500=False,
                                    CONFIG_OVE_BOARD_STM32F746G_DISCO=True)
                self.assertIn("add_compile_definitions(LXP_WFS_POOL=0x40000u)", f746)
        other = render_cmake(CONFIG_OVE_BOARD_QEMU_MPS2_AN500=False, CONFIG_OVE_APP_LINUX_INTEROP=True)
        self.assertNotIn("LXP_WFS_POOL=", other)
        an521 = render_cmake("ZEPHYR", CONFIG_OVE_BOARD_QEMU_MPS2_AN500=False,
                             CONFIG_OVE_BOARD_QEMU_MPS2_AN521=True)
        self.assertNotIn("LXP_WFS_POOL=", an521)


if __name__ == "__main__":
    unittest.main()
