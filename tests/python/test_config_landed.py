# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Requested RTOS config lines are checked against the resolved .config."""

import os
import tempfile
import textwrap
import unittest

from ove.utils import (apply_defconfig_overlay, config_assignments, diff_configs,
                       unlanded_assignments)


class ConfigLandedTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()

    def tearDown(self):
        self.temp.cleanup()

    def _file(self, name, text):
        path = os.path.join(self.temp.name, name)
        with open(path, "w") as f:
            f.write(textwrap.dedent(text).lstrip())
        return path

    def test_later_layer_wins(self):
        a = self._file("a", "CONFIG_FOO=1\n# CONFIG_BAR is not set\n")
        b = self._file("b", "CONFIG_FOO=2\n")
        self.assertEqual(config_assignments(a, b), {"CONFIG_FOO": "2", "CONFIG_BAR": "n"})

    def test_optional_lines_are_not_required(self):
        conf = self._file("conf", """
            # ove:optional
            CONFIG_LOG_MODE_MINIMAL=y
            CONFIG_FOO=1
            # ove:optional
            # CONFIG_BAR is not set
            """)
        self.assertEqual(config_assignments(conf), {"CONFIG_FOO": "1"})

    def test_everything_landed(self):
        final = self._file(".config", """
            CONFIG_FOO=2
            CONFIG_NAME="ove"
            # CONFIG_BAR is not set
            """)
        requested = {"CONFIG_FOO": "2", "CONFIG_NAME": '"ove"', "CONFIG_BAR": "n",
                     "CONFIG_GONE": "n"}
        self.assertEqual(unlanded_assignments(requested, final), [])

    def test_dropped_and_changed_lines_are_reported(self):
        final = self._file(".config", "CONFIG_FOO=3\nCONFIG_BAR=y\n")
        requested = {"CONFIG_FOO": "2", "CONFIG_BAR": "n", "CONFIG_RENAMED": "8"}
        self.assertEqual(
            unlanded_assignments(requested, final),
            [("CONFIG_FOO", "2", "3"), ("CONFIG_BAR", "n", "y"), ("CONFIG_RENAMED", "8", None)],
        )

    def test_br2_overlay_replaces_lines(self):
        conf = self._file("conf", "BR2_A=y\nBR2_AB=1\n# BR2_B is not set\nCONFIG_C=y\n")
        apply_defconfig_overlay(conf, self._file("ov", "BR2_A=n\nBR2_B=y\n"), prefix="BR2_")
        with open(conf) as f:
            self.assertEqual(f.read(), "BR2_AB=1\nCONFIG_C=y\nBR2_A=n\nBR2_B=y\n")
        self.assertEqual(config_assignments(conf, prefix="BR2_"),
                         {"BR2_AB": "1", "BR2_A": "n", "BR2_B": "y"})
        self.assertEqual(unlanded_assignments({"BR2_B": "y"}, conf, prefix="BR2_"), [])

    def test_diff_configs_keeps_the_prefix_lines(self):
        ref = self._file("ref", "BR2_A=y\nBR2_B=y\nCONFIG_C=y\n")
        cur = self._file("cur", "BR2_A=y\n# BR2_B is not set\nBR2_D=1\nCONFIG_C=n\n")
        self.assertEqual(diff_configs(ref, cur, prefix="BR2_", header="# h\n"),
                         "# h\n# BR2_B is not set\nBR2_D=1\n")
        self.assertTrue(diff_configs(ref, cur).endswith(
            "make <rtos>-menuconfig\nCONFIG_C=n\n"))


if __name__ == "__main__":
    unittest.main()
