# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later
"""Every build compiles its native interrupt-context query source."""

import unittest
from itertools import product

from ove_config_cmake import evaluate


class SyncContextSourcesTest(unittest.TestCase):
    def test_minimal_and_disabled_source_selection(self):
        for platform in ("freertos", "zephyr", "nuttx"):
            for sync, asynchronous, queue in product((False, True), repeat=3):
                with self.subTest(platform=platform, sync=sync, asynchronous=asynchronous, queue=queue):
                    config = {
                        "CONFIG_OVE_RTOS_" + platform.upper(): True,
                        "CONFIG_OVE_SYNC": sync,
                        "CONFIG_OVE_ASYNC": asynchronous,
                        "CONFIG_OVE_QUEUE": queue,
                        "CONFIG_OVE_TIME": False,
                        "CONFIG_OVE_CONSOLE": False,
                        "CONFIG_OVE_INFER": False,
                    }
                    sources = evaluate(config)["OVE_BACKEND_SOURCES"]
                    source = "backends/" + platform + "/" + platform + "_irq.c"
                    self.assertEqual(sources.count(source), 1)
                    for other in {"freertos", "zephyr", "nuttx"} - {platform}:
                        self.assertNotIn("backends/" + other + "/" + other + "_irq.c", sources)


if __name__ == "__main__":
    unittest.main()
