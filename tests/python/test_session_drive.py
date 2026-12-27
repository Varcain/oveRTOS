# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise session teardown with an isolated, bounded dashboard stand-in."""

import importlib.util
import os
import signal
import subprocess
import sys
import time
import unittest
from pathlib import Path
from tempfile import TemporaryDirectory
from unittest.mock import patch

DRIVER = Path(__file__).resolve().parents[1] / "sim/freertos-linux/session_drive.py"
POPEN = subprocess.Popen
RUNNER = """
import signal, sys, time
from pathlib import Path

signal.alarm(10)
if sys.argv[2] == 'hang':
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
root = Path(sys.argv[1])
for name in sys.argv[3:]:
    (root / ('ove-' + name)).write_bytes(b'initialized')
(root / 'ready').touch()
signal.pause()
"""


class SessionDriveTest(unittest.TestCase):
    def setUp(self):
        spec = importlib.util.spec_from_file_location("session_drive", DRIVER)
        self.drive = importlib.util.module_from_spec(spec)
        with patch.object(sys, "path", sys.path.copy()):
            spec.loader.exec_module(self.drive)
        self.root = Path(self.enterContext(TemporaryDirectory()))
        self.drive.SHM_DIR = self.root
        self.drive.TUN = self.root / "tun"
        self.enterContext(patch.dict(os.environ, OVE_QEMU_SYSTEM_ARM="unused"))
        self.spawn = self.enterContext(patch.object(subprocess, "Popen", side_effect=self.start))
        sock = self.enterContext(patch.object(self.drive.socket, "socket"))
        sock.return_value.__enter__.return_value.getsockname.return_value = ("localhost", 1234)
        self.enterContext(patch.object(self.drive, "connect"))
        self.login = self.enterContext(patch.object(self.drive.Session, "login"))
        self.mode = "hang"

    def start(self, args, **kwargs):
        self.assertTrue(kwargs["start_new_session"])
        names = ["fb", "audio", "input", "sim"]
        if self.drive.TUN.exists():
            names.append("net")
        ready = self.root / "ready"
        ready.unlink(missing_ok=True)
        self.proc = POPEN([sys.executable, "-c", RUNNER, str(self.root), self.mode, *names], **kwargs)
        self.addCleanup(self.stop, self.proc)
        deadline = time.monotonic() + 4
        while not ready.exists():
            self.assertLess(time.monotonic(), deadline)
            time.sleep(0.01)
        self.assertEqual((self.root / "ove-net").exists(), "net" in names)
        return self.proc

    @staticmethod
    def stop(proc):
        if proc.poll() is None:
            proc.kill()
            proc.wait(timeout=2)

    def launch(self):
        self.drive.main("unused.elf", self.root, [])

    def test_failed_boot_then_retry(self):
        self.drive.TUN.touch()
        self.login.side_effect = TimeoutError("boot")
        with self.assertRaisesRegex(TimeoutError, "boot"):
            self.launch()
        self.assertEqual(self.proc.returncode, -signal.SIGKILL)
        self.mode = "normal"
        self.login.side_effect = None
        self.launch()
        self.assertEqual(self.proc.returncode, -signal.SIGTERM)
        self.assertEqual(list(self.root.glob("ove-*")), [])

    def test_existing_files_block_launch(self):
        for name in ("audio", "input", "net"):
            with self.subTest(name=name):
                path = self.root / f"ove-{name}"
                if name == "input":
                    path.symlink_to("missing")
                else:
                    path.write_bytes(b"other")
                with self.assertRaisesRegex(RuntimeError, "exists"):
                    self.launch()
                self.spawn.assert_not_called()
                self.assertEqual(list(self.root.glob("ove-*")), [path])
                if name == "input":
                    self.assertEqual(os.readlink(path), "missing")
                else:
                    self.assertEqual(path.read_bytes(), b"other")
                path.unlink()

    def test_replacement_survives_without_tun(self):
        path = self.root / "ove-fb"

        def replace():
            path.unlink()
            path.write_bytes(b"replacement")
            raise TimeoutError("boot")

        self.login.side_effect = replace
        with self.assertRaisesRegex(TimeoutError, "boot"):
            self.launch()
        self.assertEqual(path.read_bytes(), b"replacement")
        self.assertEqual(list(self.root.glob("ove-*")), [path])

    def test_spawn_failure(self):
        def fail(*args, **kwargs):
            self.assertTrue((self.root / "ove-fb").exists())
            raise OSError("spawn")

        self.spawn.side_effect = fail
        with self.assertRaisesRegex(OSError, "spawn"):
            self.launch()
        self.assertEqual(list(self.root.glob("ove-*")), [])
