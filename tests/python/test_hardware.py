# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""STM32 hardware runner checks with a simulated serial port."""

import io
import os
import subprocess
import sys
import unittest
from contextlib import ExitStack, redirect_stdout
from unittest import mock

from ove.testing import hardware

FRAME = "[==========] tests: Running 1 test(s).\r\n"
PASS = FRAME + "[  PASSED  ] 1 test(s).\r\n"
SUMMARY = "=== Summary: 0 test group(s) had failures ===\r\n"


class HardwareTest(unittest.TestCase):
    def capture(self, output, *, stale="", reset_error=False):
        serial = mock.Mock()
        port = serial.Serial.return_value
        queue = []
        port.reset_input_buffer.side_effect = queue.clear
        port.readline.side_effect = lambda: queue.pop(0) if queue else b""

        def openocd(cmd, *, check, timeout, **kwargs):
            self.assertTrue(check)
            self.assertGreater(timeout, 0)
            if cmd[-1].startswith("program "):
                queue.extend(stale.encode().splitlines(True))
                if "reset" not in cmd[-1]:
                    return
            else:
                self.assertEqual(cmd[-1], "init; reset run; shutdown")
                if reset_error:
                    raise subprocess.CalledProcessError(1, cmd)
            serial.Serial.assert_called_once()
            port.close.assert_not_called()
            queue.extend(output.encode().splitlines(True))

        with ExitStack() as stack:
            enter = stack.enter_context
            enter(mock.patch.dict(os.environ, OVE_HW_SERIAL_PORT="vcp", OVE_HW_TIMEOUT="30"))
            enter(mock.patch.dict(sys.modules, serial=serial))
            enter(mock.patch.object(hardware.shutil, "which", return_value="openocd"))
            enter(mock.patch.object(subprocess, "run", side_effect=openocd))
            clock = enter(mock.patch.object(hardware, "time"))
            log = enter(redirect_stdout(io.StringIO()))
            clock.monotonic.side_effect = range(40)
            result = hardware._run_hw_stm32f746(".", ".", label="hw", elf="test.elf")
        port.close.assert_called_once()
        self.assertEqual(result.suite, "hw")
        return result, log.getvalue()

    def test_isolate_flash_and_keep_both_watchdog_boots(self):
        boots = FRAME + "[ RUN      ] test_hw_watchdog_real_reset\r\n" + PASS + SUMMARY
        result, log = self.capture(boots, stale="old image\n" + PASS + SUMMARY)
        self.assertEqual(log, boots)
        self.assertEqual((result.passed, result.failed), (1, 0))

    def test_incomplete_summary_times_out(self):
        for suffix in ("", " had failures ===garbage\r\n"):
            with self.subTest(suffix=suffix):
                result, _ = self.capture(PASS + "=== Summary: 0 test group(s)" + suffix)
                self.assertEqual(result.failed, 1)
                self.assertIn("<hw serial timeout>", result.failed_names)

    def test_group_errors_without_failure_aggregate(self):
        result, _ = self.capture(PASS + "[  FAILED  ] GROUP SETUP\r\n" +
                                 "=== Summary: 2 test group(s) had failures ===\r\n")
        self.assertEqual((result.passed, result.failed), (1, 2))

    def test_mixed_groups(self):
        group = (FRAME + "[  SKIPPED ] ignored\n[  FAILED  ] broken\n"
                 "[==========] tests: 3 test(s) run.\n[  PASSED  ] 1 test(s).\n"
                 "[  SKIPPED ] tests: 1 test(s), listed below:\n[  SKIPPED ] ignored\n"
                 "[  FAILED  ] tests: 1 test(s), listed below:\n[  FAILED  ] broken\n")
        result, _ = self.capture(group * 2 + SUMMARY)
        self.assertEqual((result.passed, result.failed, result.skipped), (2, 2, 2))
        self.assertEqual(result.failed_names, ["broken", "broken"])

    def test_reset_failure(self):
        result, _ = self.capture(PASS + SUMMARY, reset_error=True)
        self.assertEqual(result.failed, 1)
        self.assertIn("<openocd reset failed>", result.failed_names)
