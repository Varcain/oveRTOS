# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.
"""Launch checks for the Linux simulator drivers."""

import io
import os
import runpy
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path
from unittest import mock

from ove import utils

REPO = Path(__file__).resolve().parents[2]
DRIVERS = {
    "freertos-linux/evread": (120, 170),
    "freertos-linux/faultmatrix": (160, 240),
    "freertos-linux/fbtest": (150, 210),
    "freertos-linux/fpcheck": (75, 100),
    "freertos-linux/latency": (200, 280),
    "freertos-linux/lvbench": (260, 320),
    "freertos-linux/segv": (75, 120),
    "nuttx-linux/segv": (75, 120),
    "nuttx-linux/xregion": (75, 120),
    "zephyr-linux/segv": (90, 140),
}
FP_LOG = (b"[demo] phase 1 OK\nhardfloat-fp-ok loops=100\n"
          b"interop demo done (hard-float self-test exited)\n")


class SimDriversTest(unittest.TestCase):
    def launch(self, driver, rc, log=None, replace=False):
        script = REPO / "tests" / "sim" / f"{driver}_drive.py"
        argv = [str(script)] + ([str(log)] if log else [])
        inner, outer = DRIVERS[driver]

        def run(command, *, stdout, cwd, env, timeout, stdin=None):
            self.assertEqual(Path(cwd), REPO)
            self.assertEqual(timeout, outer)
            path = Path(stdout.name)
            if log:
                self.assertEqual(path, log)
            self.assertNotIn(str(path), " ".join(command))
            expected = os.environ.copy()
            if driver == "freertos-linux/fpcheck":
                self.assertEqual(command, [".venv/bin/ove", "run", "--headless"])
                self.assertEqual(stdin, subprocess.DEVNULL)
                expected["QEMU_TIMEOUT"] = str(inner)
            else:
                self.assertEqual(command[:2], ["/bin/sh", "-c"])
                self.assertTrue(command[2].endswith(f"| QEMU_TIMEOUT={inner} .venv/bin/ove run --headless"))
            self.assertTrue(env == expected, "driver changed the launch environment")
            stdout.write(FP_LOG)
            if replace:
                path.unlink()
                path.write_bytes(b"PANIC")
            return rc

        def absent_shm(check):
            return lambda path: False if str(path).startswith("/dev/shm/ove-") else check(path)

        with (
            mock.patch.object(sys, "argv", argv),
            mock.patch.object(sys, "path", sys.path.copy()),
            mock.patch.object(os.path, "exists", absent_shm(os.path.exists)),
            mock.patch.object(os.path, "lexists", absent_shm(os.path.lexists)),
            mock.patch.object(subprocess, "run", side_effect=AssertionError("unowned run")),
            mock.patch.object(subprocess, "Popen", side_effect=AssertionError("unowned Popen")),
            mock.patch.object(utils, "run_owned_process", side_effect=run) as owned,
            redirect_stdout(io.StringIO()),
            redirect_stderr(io.StringIO()),
            self.assertRaises(SystemExit) as exited,
        ):
            runpy.run_path(str(script), run_name="__main__")
        owned.assert_called_once()
        self.assertEqual(exited.exception.code, int(rc != 0))
        output = owned.call_args.kwargs["stdout"]
        self.assertTrue(output.closed)
        return Path(output.name)

    def test_failed_launch(self):
        with tempfile.TemporaryDirectory() as tmp:
            for driver in DRIVERS:
                for rc in (7, 124):
                    with self.subTest(driver=driver, rc=rc):
                        self.launch(driver, rc, Path(tmp) / "sim log; $HOME")

    def test_reads_original_descriptor(self):
        with tempfile.TemporaryDirectory() as tmp:
            self.launch("freertos-linux/fpcheck", 0, Path(tmp) / "original", replace=True)

    def test_distinct_persistent_defaults(self):
        with tempfile.TemporaryDirectory() as tmp, mock.patch.object(tempfile, "tempdir", tmp):
            paths = [self.launch("nuttx-linux/segv", 124) for _ in range(2)]
            self.assertNotEqual(*paths)
            for path in paths:
                self.assertEqual(path.parent, Path(tmp))
                self.assertEqual(path.read_bytes(), FP_LOG)
