# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.
"""Unit tests for the Linux kstress_drive.py runner scripts."""

import io
import os
import runpy
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from contextlib import redirect_stderr, redirect_stdout, suppress
from pathlib import Path
from unittest import mock

from ove import utils

REPO = Path(__file__).resolve().parents[2]
CLI_DIR = str(REPO / "config" / "ove-cli")
ENGINES = ("freertos", "nuttx", "zephyr")
SCRIPTS = {e: REPO / "tests" / "sim" / f"{e}-linux" / "kstress_drive.py" for e in ENGINES}

EXPECTED_SEQ = (
    r"printf 'root\n'; sleep 5; "
    r"printf 'root\n'; sleep 5; "
    r"printf 'kstress ptr; echo KRC=$?\n'; sleep 5; "
    r"printf 'kstress str; echo SRC=$?\n'; sleep 4; "
    r"printf 'kstress udf; echo URC=$?\n'; sleep 5; "
    r"printf 'kstress div0; echo DRC=$?\n'; sleep 4; "
    r"printf 'kstress rsrc; echo RRC=$?\n'; sleep 4; "
    r"printf 'kstress elf; echo ERC=$?\n'; sleep 4; "
    r"printf 'uname -a\n'; sleep 3; "
    r"printf 'poweroff\n'; sleep 4"
)
EXPECTED_CMD = f"( {EXPECTED_SEQ} ) | QEMU_TIMEOUT=150 .venv/bin/ove run --headless"

PASSING_LOG = (
    b"[kstress] ptr: PASS\nKRC=0\n"
    b"[kstress] str: PASS\nSRC=0\n"
    b"[kstress] udf: executing an undefined instruction\nURC=139\n"
    b"DRC=139\n"
    b"[kstress] rsrc: PASS\nRRC=0\n"
    b"[kstress] elf: PASS\nERC=0\n"
    b"Linux overtos 0.1 armv7m\n"
)

CHILD_SCRIPT = (
    "import os, signal, subprocess, sys; "
    "signal.alarm(10); "
    "grand = subprocess.Popen([sys.executable, '-c', "
    "'import signal; signal.alarm(10); signal.pause()']); "
    "sys.stdout.buffer.write(sys.argv[2].encode('latin-1')); "
    "sys.stdout.buffer.flush(); "
    "tmp = sys.argv[1] + '.tmp'; "
    "fh = open(tmp, 'w'); fh.write(f'{grand.pid}\\n'); fh.close(); "
    "os.replace(tmp, sys.argv[1]); "
    "signal.pause()"
)


def _pid_alive(pid):
    deadline = time.monotonic() + 2.0
    while time.monotonic() < deadline:
        try:
            if Path(f"/proc/{pid}/stat").read_bytes().rsplit(b") ", 1)[1].split()[0] == b"Z":
                return False
        except (FileNotFoundError, ProcessLookupError):
            return False
        time.sleep(0.01)
    return True


def _kill_pidfd(pfd):
    try:
        with suppress(ProcessLookupError):
            signal.pidfd_send_signal(pfd, signal.SIGKILL)
    finally:
        os.close(pfd)


def _stop_proc(proc):
    if proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=2)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=2)


class _FakePopen:
    def __init__(self, command, *, pid=424242, payload=b"", wait_rc=0,
                 timeout_on_main=False, timeout_on_cleanup=False, stdout=None, **kwargs):
        self.command = command
        self.kwargs = kwargs
        self.stdout = stdout
        self.pid = pid
        self.returncode = None
        self._wait_rc = wait_rc
        self._timeout_on_main = timeout_on_main
        self._timeout_on_cleanup = timeout_on_cleanup
        self.wait_timeouts = []
        if payload and stdout is not None:
            stdout.write(payload)
            stdout.flush()

    def poll(self):
        return self.returncode

    def wait(self, timeout=None):
        self.wait_timeouts.append(timeout)
        if len(self.wait_timeouts) == 1:
            if self._timeout_on_main:
                raise subprocess.TimeoutExpired(self.command, timeout)
            self.returncode = self._wait_rc
            return self.returncode
        if self._timeout_on_cleanup:
            raise subprocess.TimeoutExpired(self.command, timeout)
        self.returncode = -signal.SIGTERM
        return self.returncode


class KstressDriveTest(unittest.TestCase):
    def _run_script(self, script, argv, sys_path=None):
        out, err = io.StringIO(), io.StringIO()
        path = sys.path.copy() if sys_path is None else sys_path
        with (
            mock.patch.object(sys, "argv", argv),
            mock.patch.object(sys, "path", path),
            redirect_stdout(out),
            redirect_stderr(err),
            self.assertRaises(SystemExit) as exited,
        ):
            runpy.run_path(str(script), run_name="__main__")
        return exited.exception.code, out.getvalue(), err.getvalue()

    def test_source_hygiene(self):
        for engine, script in SCRIPTS.items():
            with self.subTest(engine=engine):
                src = script.read_text(encoding="utf-8")
                self.assertNotIn("pkill", src)
                self.assertNotIn("killall", src)
                self.assertNotIn("> {log}", src)
                self.assertNotIn("/tmp/kstress_drive.log", src)
                self.assertIn("run_owned_process", src)

    def test_success_with_synthetic_markers(self):
        for engine, script in SCRIPTS.items():
            with self.subTest(engine=engine), tempfile.TemporaryDirectory() as tmpdir:
                log_path = Path(tmpdir) / f"{engine}.log"
                captured = {}

                def fake_popen(command, **kwargs):
                    self.assertFalse(kwargs["stdout"].closed)
                    captured.update(command=command, kwargs=kwargs, log_name=kwargs["stdout"].name)
                    captured["proc"] = _FakePopen(command, payload=PASSING_LOG, wait_rc=0, **kwargs)
                    return captured["proc"]

                with (
                    mock.patch.object(subprocess, "Popen", side_effect=fake_popen),
                    mock.patch.object(subprocess, "run") as run_mock,
                    mock.patch.object(os, "killpg") as killpg_mock,
                ):
                    rc, out, err = self._run_script(script, [str(script), str(log_path)])

                run_mock.assert_not_called()
                self.assertEqual((rc, err), (0, ""))
                self.assertEqual(captured["command"], ["/bin/sh", "-c", EXPECTED_CMD])
                self.assertNotIn(">", captured["command"][2])
                self.assertTrue(captured["kwargs"]["start_new_session"])
                self.assertEqual(captured["kwargs"]["stderr"], subprocess.STDOUT)
                self.assertEqual(captured["kwargs"]["cwd"], str(REPO))
                self.assertIsInstance(captured["kwargs"]["env"], dict)
                self.assertEqual(captured["log_name"], str(log_path))
                self.assertTrue(captured["kwargs"]["stdout"].closed)
                self.assertEqual(captured["proc"].wait_timeouts, [210])
                for call in killpg_mock.call_args_list:
                    self.assertEqual(call.args[0], captured["proc"].pid)
                self.assertEqual(log_path.read_bytes(), PASSING_LOG)
                self.assertIn("rc=0 timed_out=False", out)
                self.assertIn(
                    "ptr=True str=True udf=True div0=True rsrc=True elf=True "
                    "shell_survived=True no_kernel_fault=True",
                    out,
                )
                self.assertIn("RESULT: PASS", out)

    def test_timeout_signals_only_owned_group_and_fails_with_complete_markers(self):
        owned_pid = 424242
        for engine, script in SCRIPTS.items():
            for escalate in (False, True):
                with self.subTest(engine=engine, escalate=escalate), \
                        tempfile.TemporaryDirectory() as tmpdir:
                    log_path = Path(tmpdir) / f"{engine}.log"
                    procs, signals_sent = [], []

                    def fake_popen(command, **kwargs):
                        proc = _FakePopen(
                            command, pid=owned_pid, payload=PASSING_LOG,
                            timeout_on_main=True, timeout_on_cleanup=escalate, **kwargs,
                        )
                        procs.append(proc)
                        return proc

                    def fake_killpg(pgid, sig):
                        signals_sent.append((pgid, sig))
                        if sig == signal.SIGKILL and procs:
                            procs[-1].returncode = -signal.SIGKILL

                    with (
                        mock.patch.object(subprocess, "Popen", side_effect=fake_popen),
                        mock.patch.object(subprocess, "run") as run_mock,
                        mock.patch.object(os, "killpg", side_effect=fake_killpg),
                        mock.patch.object(utils, "_group_survived", return_value=False),
                        self.assertLogs(utils.logger, level="ERROR"),
                    ):
                        rc, out, _ = self._run_script(script, [str(script), str(log_path)])

                    run_mock.assert_not_called()
                    expected = [(owned_pid, signal.SIGTERM)]
                    if escalate:
                        expected.append((owned_pid, signal.SIGKILL))
                    self.assertEqual(signals_sent, expected)
                    self.assertEqual(procs[0].wait_timeouts, [210, 5])
                    self.assertEqual(rc, 1)
                    self.assertEqual(log_path.read_bytes(), PASSING_LOG)
                    self.assertIn("rc=124 timed_out=True", out)
                    self.assertIn("RESULT: FAIL", out)

    def test_real_owned_process_group_isolation_on_timeout(self):
        real_popen, real_wait = subprocess.Popen, subprocess.Popen.wait
        sibling = real_popen(
            [sys.executable, "-c", "import signal; signal.alarm(10); signal.pause()"],
            start_new_session=True,
        )
        self.addCleanup(_stop_proc, sibling)

        for engine, script in SCRIPTS.items():
            with self.subTest(engine=engine), tempfile.TemporaryDirectory() as tmpdir:
                log_path = Path(tmpdir) / f"{engine}.log"
                ready_path = Path(tmpdir) / "ready.pid"
                spawned, grand_pids = [], []

                def start_child(command, **kwargs):
                    self.assertTrue(kwargs["start_new_session"])
                    proc = real_popen(
                        [sys.executable, "-c", CHILD_SCRIPT,
                         str(ready_path), PASSING_LOG.decode("latin-1")],
                        start_new_session=True,
                        stdout=kwargs["stdout"],
                        stderr=kwargs["stderr"],
                    )
                    self.addCleanup(_stop_proc, proc)
                    spawned.append(proc)
                    return proc

                def wait_with_timeout(proc, timeout=None):
                    if timeout == 210:
                        deadline = time.monotonic() + 5.0
                        while not ready_path.exists():
                            self.assertLess(time.monotonic(), deadline)
                            time.sleep(0.01)
                        grand_pid = int(ready_path.read_text(encoding="ascii").strip())
                        pfd = os.pidfd_open(grand_pid, 0)
                        try:
                            fields = Path(f"/proc/{grand_pid}/stat").read_bytes().rsplit(b") ", 1)[1].split()
                            self.assertEqual(int(fields[1]), proc.pid)
                        except BaseException:
                            os.close(pfd)
                            raise
                        self.addCleanup(_kill_pidfd, pfd)
                        grand_pids.append(grand_pid)
                        raise subprocess.TimeoutExpired(proc.args, timeout)
                    return real_wait(proc, timeout=timeout)

                with (
                    mock.patch.object(subprocess, "Popen", side_effect=start_child),
                    mock.patch.object(real_popen, "wait", wait_with_timeout),
                    mock.patch.object(subprocess, "run") as run_mock,
                    self.assertLogs(utils.logger, level="ERROR"),
                ):
                    rc, out, _ = self._run_script(script, [str(script), str(log_path)])

                run_mock.assert_not_called()
                self.assertEqual(rc, 1)
                self.assertIn("rc=124 timed_out=True", out)
                self.assertIn("RESULT: FAIL", out)
                self.assertEqual(log_path.read_bytes(), PASSING_LOG)
                self.assertIsNotNone(spawned[0].poll())
                self.assertFalse(_pid_alive(grand_pids[0]))
                self.assertIsNone(sibling.poll())

    def test_launch_oserror_truncates_stale_log_and_fails(self):
        for engine, script in SCRIPTS.items():
            with self.subTest(engine=engine), tempfile.TemporaryDirectory() as tmpdir:
                log_path = Path(tmpdir) / f"{engine}.log"
                log_path.write_bytes(PASSING_LOG)
                with (
                    mock.patch.object(subprocess, "Popen", side_effect=OSError("exec failed")),
                    mock.patch.object(subprocess, "run") as run_mock,
                ):
                    rc, out, err = self._run_script(script, [str(script), str(log_path)])

                run_mock.assert_not_called()
                self.assertEqual(rc, 1)
                self.assertEqual(log_path.read_bytes(), b"")
                self.assertIn("exec failed", err)
                self.assertIn("rc=None timed_out=False", out)
                self.assertIn("RESULT: FAIL", out)

    def test_nonzero_exit_fails_even_with_complete_markers(self):
        for engine, script in SCRIPTS.items():
            for exit_rc in (1, 127, -9):
                with self.subTest(engine=engine, exit_rc=exit_rc), \
                        tempfile.TemporaryDirectory() as tmpdir:
                    log_path = Path(tmpdir) / f"{engine}.log"
                    with (
                        mock.patch.object(
                            subprocess, "Popen",
                            side_effect=lambda cmd, **kw: _FakePopen(
                                cmd, payload=PASSING_LOG, wait_rc=exit_rc, **kw),
                        ),
                        mock.patch.object(subprocess, "run") as run_mock,
                        mock.patch.object(os, "killpg"),
                    ):
                        rc, out, _ = self._run_script(script, [str(script), str(log_path)])

                    run_mock.assert_not_called()
                    self.assertEqual(rc, 1)
                    self.assertEqual(log_path.read_bytes(), PASSING_LOG)
                    self.assertIn(f"rc={exit_rc} timed_out=False", out)
                    self.assertIn("RESULT: FAIL", out)

    def test_log_path_with_shell_metacharacters_and_spaces(self):
        for engine, script in SCRIPTS.items():
            with self.subTest(engine=engine), tempfile.TemporaryDirectory() as tmpdir:
                tmp = Path(tmpdir)
                sentinel = tmp / "injected.log"
                tricky_log = tmp / f"kstress log;touch {sentinel.name}"
                seen_cmds = []

                def fake_popen(command, **kwargs):
                    seen_cmds.append(command)
                    self.assertEqual(kwargs["stdout"].name, str(tricky_log))
                    return _FakePopen(command, payload=PASSING_LOG, wait_rc=0, **kwargs)

                with (
                    mock.patch.object(subprocess, "Popen", side_effect=fake_popen),
                    mock.patch.object(subprocess, "run") as run_mock,
                    mock.patch.object(os, "killpg"),
                ):
                    rc, out, _ = self._run_script(script, [str(script), str(tricky_log)])

                run_mock.assert_not_called()
                self.assertEqual(rc, 0)
                self.assertIn("RESULT: PASS", out)
                self.assertEqual(tricky_log.read_bytes(), PASSING_LOG)
                self.assertFalse(sentinel.exists())
                self.assertNotIn(str(tricky_log), seen_cmds[0][2])
                self.assertNotIn("touch", seen_cmds[0][2])

    def test_default_log_path_is_unique_and_avoids_shared_tmp(self):
        for engine, script in SCRIPTS.items():
            with self.subTest(engine=engine), tempfile.TemporaryDirectory() as tmpdir:
                seen_paths = []

                def fake_popen(command, **kwargs):
                    seen_paths.append(Path(kwargs["stdout"].name))
                    return _FakePopen(command, payload=PASSING_LOG, wait_rc=0, **kwargs)

                with (
                    mock.patch.dict(os.environ, {"TMPDIR": tmpdir}),
                    mock.patch.object(tempfile, "tempdir", None),
                    mock.patch.object(subprocess, "Popen", side_effect=fake_popen),
                    mock.patch.object(subprocess, "run") as run_mock,
                    mock.patch.object(os, "killpg"),
                ):
                    for _ in range(2):
                        rc, out, _ = self._run_script(script, [str(script)])
                        self.assertEqual((rc, "RESULT: PASS" in out), (0, True))

                run_mock.assert_not_called()
                self.assertEqual(len(seen_paths), 2)
                self.assertNotEqual(seen_paths[0], seen_paths[1])
                for path in seen_paths:
                    self.assertNotEqual(str(path), "/tmp/kstress_drive.log")
                    self.assertEqual(path.parent, Path(tmpdir))
                    self.assertTrue(path.name.startswith(f"kstress_drive_{engine}_"))
                    self.assertTrue(path.name.endswith(".log"))
                    self.assertEqual(path.read_bytes(), PASSING_LOG)

    def test_inserts_cli_dir_into_sys_path_when_missing(self):
        for engine, script in SCRIPTS.items():
            with self.subTest(engine=engine), tempfile.TemporaryDirectory() as tmpdir:
                log_path = Path(tmpdir) / f"{engine}.log"
                stripped_path = [p for p in sys.path if os.path.abspath(p) != CLI_DIR]
                with (
                    mock.patch.object(
                        subprocess, "Popen",
                        side_effect=lambda cmd, **kw: _FakePopen(
                            cmd, payload=PASSING_LOG, wait_rc=0, **kw),
                    ),
                    mock.patch.object(subprocess, "run") as run_mock,
                    mock.patch.object(os, "killpg"),
                ):
                    rc, _, _ = self._run_script(script, [str(script), str(log_path)], stripped_path)
                run_mock.assert_not_called()
                self.assertEqual(rc, 0)
                self.assertIn(CLI_DIR, stripped_path)


if __name__ == "__main__":
    unittest.main()
