# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""FreeRTOS boards build against the FreeRTOSConfig.h generated from .config.

A board's own FreeRTOSConfig.h comes before the generated one on the include
path, so every CONFIG_FREERTOS_* option would silently stop applying there.
"""

import contextlib
import glob
import io
import os
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace

from ove.configure.templates import generate_configs

OVE_DIR = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def _render_freertos_config(**extra):
    config = {"CONFIG_OVE_RTOS_FREERTOS": True, **extra}
    with tempfile.TemporaryDirectory() as gen_dir, contextlib.redirect_stdout(io.StringIO()):
        generate_configs(SimpleNamespace(config=config, gen_dir=gen_dir, ove_dir=OVE_DIR,
                                         board_dir=None, toolchain_dir=None))
        return (Path(gen_dir) / "FreeRTOSConfig.h").read_text()


class FreeRTOSConfigSourceTest(unittest.TestCase):
    def test_no_board_ships_its_own_freertos_config(self):
        found = glob.glob(os.path.join(OVE_DIR, "boards", "**", "FreeRTOSConfig.h"), recursive=True)
        self.assertEqual([os.path.relpath(path, OVE_DIR) for path in found], [])

    def test_config_assert_emitted_only_when_enabled(self):
        enabled = _render_freertos_config(CONFIG_FREERTOS_ASSERT=True)
        self.assertIn("#define configASSERT(", enabled)

        for extra in ({}, {"CONFIG_FREERTOS_ASSERT": False}):
            with self.subTest(extra=extra):
                disabled = _render_freertos_config(**extra)
                self.assertNotIn("#define configASSERT(", disabled)
                self.assertIn("#define configCHECK_HANDLER_INSTALLATION", disabled)

        linux_disabled = _render_freertos_config(
            CONFIG_FREERTOS_ASSERT=False,
            CONFIG_OVE_LINUX=True,
            CONFIG_OVE_BOARD_QEMU_MPS2_AN500=True,
        )
        self.assertNotIn("#define configASSERT(", linux_disabled)
        self.assertEqual(linux_disabled.count("#define configCHECK_HANDLER_INSTALLATION"), 1)


if __name__ == "__main__":
    unittest.main()
