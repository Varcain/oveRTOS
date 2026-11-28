# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""A Zephyr build checks the requested config lines before compiling.

Kconfig drops a line whose dependencies are unmet, so checking only after a
full build would show the compile errors the missing option causes instead.
"""

import os
import tempfile
import unittest
from unittest import mock

from ove.build import build_zephyr


class _Workspace:
    def __init__(self, root):
        for name in ("ove_dir", "app_dir", "gen_dir", "dl_dir", "ws_dl_dir",
                     "toolchains_dir", "board_dir", "build_dir", "images_dir"):
            setattr(self, name, os.path.join(root, name))
        self.toolchain_dir = None
        self.build_log = None
        self.board_name = "qemu-mps2-an500"

    @staticmethod
    def toolchain_env():
        return {}


class ZephyrBuildSequenceTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.ws = _Workspace(temp.name)
        self.events = []
        patches = [
            mock.patch("ove.build.venv"),
            mock.patch("ove.download.download_zephyr_sdk", return_value="sdk"),
            mock.patch("ove.download.zephyr_sdk_env", side_effect=lambda env, _: env),
            mock.patch("ove.manifest.load_manifest"),
            mock.patch("ove.rtos_menuconfig.ensure_rtos_config_applied",
                       return_value="merged_prj.conf"),
            mock.patch("ove.build.yaml_zephyr_board", return_value="mps2/an500"),
            mock.patch("ove.build.run", side_effect=self._run),
            mock.patch("ove.build._check_config_landed", side_effect=self._landed),
            mock.patch("ove.build._check_rtos_config_drift"),
            mock.patch("ove.build._check_source_trees_unchanged"),
            mock.patch("ove.build._create_run_or_flash_script"),
        ]
        for patcher in patches:
            patcher.start()
            self.addCleanup(patcher.stop)

    def _run(self, cmd, **_kwargs):
        self.events.append("configure" if "--cmake-only" in cmd else "build")

    def _landed(self, *_args):
        self.events.append("landed")

    def test_config_is_checked_between_configure_and_compile(self):
        build_zephyr(self.ws)
        self.assertEqual(self.events, ["configure", "landed", "build"])


if __name__ == "__main__":
    unittest.main()
