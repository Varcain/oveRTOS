# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later
"""CONFIG_OVE_LINUX_GUEST_SLOTS becomes LXP's pool class table on AN500 FreeRTOS."""

import contextlib
import io
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace

from ove.configure.templates import generate_configs, guest_slots

ROOT = Path(__file__).resolve().parents[2]


def render_cmake(**extra):
    config = {"CONFIG_OVE_RTOS_FREERTOS": True, "CONFIG_OVE_BOARD_QEMU_MPS2_AN500": True,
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
        for psram in (False, True):
            with self.subTest(psram=psram):
                text = render_cmake(CONFIG_OVE_LINUX_GUEST_SLOTS="6x512K 1x2M 1x512K",
                                    CONFIG_OVE_LINUX_QEMU_PSRAM_256M=psram)
                self.assertEqual(text.count("LXP_NREG="), 1)
                self.assertIn("LXP_NREG=8 LXP_DYN_POOL_SIZE=0x200000u OVE_LXP_POOL_BYTES=0x580000u", text)
                self.assertIn("[==[OVE_LXP_POOL_CLASSES={0x200000u, 1u}, {0x80000u, 7u}]==]", text)

    def test_empty_string_keeps_the_board_layout(self):
        text = render_cmake(CONFIG_OVE_LINUX_GUEST_SLOTS="")
        self.assertEqual(text, render_cmake())
        self.assertEqual(text.count("LXP_NREG="), 1)
        self.assertIn("add_compile_definitions(LXP_NREG=10)", text)
        self.assertNotIn("OVE_LXP_POOL", text)


if __name__ == "__main__":
    unittest.main()
