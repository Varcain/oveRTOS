# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise AN500 QEMU runner isolation with bounded temporary fixtures."""

import fcntl
import os
import shlex
import signal
import socket
import stat
import subprocess
import sys
import termios
import time
import unittest
from contextlib import ExitStack, suppress
from pathlib import Path
from tempfile import TemporaryDirectory

REPO = Path(__file__).resolve().parents[2]
RUNNER_SRC = REPO / "boards/qemu-mps2-an500/qemu-run.sh"

FAKE_BRIDGE_PY = """
import signal, sys
signal.alarm(10)
signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))
signal.signal(signal.SIGINT, lambda *_: sys.exit(0))
signal.pause()
"""

FAKE_QEMU_PY = """
import os, signal, sys, time
from pathlib import Path

signal.alarm(10)
root = Path(os.environ["FAKE_QEMU_ROOT"]).resolve()


def inside_root(raw):
    path = Path(raw).resolve()
    if not path.is_relative_to(root):
        raise RuntimeError(f"path outside fixture root: {path}")
    return path


if os.environ.get("FAKE_QEMU_IGNORE_TERM") == "1":
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
else:
    term_delay = float(os.environ.get("FAKE_QEMU_TERM_DELAY", "0"))
    if term_delay > 0:
        def on_term(_signum, _frame):
            if seen := os.environ.get("FAKE_QEMU_TERM_SEEN"):
                inside_root(seen).write_text("seen\\n", encoding="utf-8")
            time.sleep(term_delay)
            sys.exit(0)
        signal.signal(signal.SIGTERM, on_term)

uart_out_fh = None
try:
    if log := os.environ.get("FAKE_QEMU_LOG"):
        with open(inside_root(log), "a", encoding="utf-8") as fh:
            fh.write(f"{os.getpid()}\\n")
    if write_spec := os.environ.get("FAKE_QEMU_WRITE"):
        target, data = write_spec.split("=", 1)
        inside_root(target).write_bytes(data.encode())
    if replace_spec := os.environ.get("FAKE_QEMU_REPLACE"):
        target, data = replace_spec.split("=", 1)
        path = inside_root(target)
        path.unlink()
        path.write_bytes(data.encode())
        if replace_size := os.environ.get("FAKE_QEMU_REPLACE_SIZE"):
            os.truncate(path, int(replace_size))
    if os.environ.get("FAKE_QEMU_CONNECT_FIFOS") == "1":
        for idx, arg in enumerate(sys.argv):
            if arg == "-chardev" and idx + 1 < len(sys.argv):
                spec = sys.argv[idx + 1]
                if spec.startswith("pipe,id=uart0,path="):
                    uart_base = spec.split("path=", 1)[1]
                    uart_out_fh = open(inside_root(f"{uart_base}.out"), "wb")
                    uart_out_fh.write(b"boot\\n")
                    uart_out_fh.flush()
                    break
        sys.stdout.write("qemu started\\n")
        sys.stdout.flush()
    if ready := os.environ.get("FAKE_QEMU_READY"):
        inside_root(ready).write_text(f"{os.getpid()}\\n", encoding="utf-8")
    if stdout_bytes := os.environ.get("FAKE_QEMU_STDOUT_BYTES"):
        sys.stdout.write("x" * int(stdout_bytes))
        sys.stdout.flush()
    if sleep_s := os.environ.get("FAKE_QEMU_SLEEP"):
        time.sleep(float(sleep_s))
    if barrier := os.environ.get("FAKE_QEMU_BARRIER"):
        barrier_path = inside_root(barrier)
        deadline = time.monotonic() + 8
        while not barrier_path.exists() and time.monotonic() < deadline:
            time.sleep(0.02)
finally:
    if uart_out_fh is not None:
        uart_out_fh.close()
sys.exit(int(os.environ.get("FAKE_QEMU_RC", "0")))
"""

BASH_ENV_SH = """
kill() {
    printf 'kill %s\\n' "$*" >> "${TEST_KILL_LOG}"
    local arg
    for arg in "$@"; do
        case " ${TEST_FOREIGN_PIDS:-} " in
            *" ${arg} "*) return 0 ;;
        esac
    done
    builtin kill "$@"
}
"""


def write_exec(path, content):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")
    path.chmod(0o755)


def stat_id(path):
    st = os.lstat(path)
    return (st.st_dev, st.st_ino)


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def pid_alive(pid, wait_seconds=2.0):
    deadline = time.monotonic() + wait_seconds
    while time.monotonic() < deadline:
        try:
            text = Path(f"/proc/{pid}/stat").read_text(encoding="utf-8")
            if text.rsplit(")", 1)[1].split()[0] == "Z":
                return False
        except (FileNotFoundError, ProcessLookupError):
            return False
        time.sleep(0.01)
    return True


class QemuRunTest(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(TemporaryDirectory()))
        self._stopped_procs = set()
        self.repo = self.root / "repo"
        self.shm_dir = self.root / "shm"
        self.tun_dev = self.root / "tun"
        self.runtime_dir = self.root / "runtime"
        self.tmp_dir = self.root / "tmp"
        self.bin_dir = self.root / "bin"
        for directory in (self.shm_dir, self.runtime_dir, self.tmp_dir, self.bin_dir):
            directory.mkdir(parents=True, exist_ok=True)

        self.runner = self.repo / "boards/qemu-mps2-an500/qemu-run.sh"
        script = RUNNER_SRC.read_text(encoding="utf-8")
        script = script.replace("/dev/shm", str(self.shm_dir))
        script = script.replace("/dev/net/tun", str(self.tun_dev))
        self.assertNotIn("/dev/shm", script)
        self.assertNotIn("/dev/net/tun", script)
        write_exec(self.runner, script)

        self.venv_python = self.repo / ".venv/bin/python"
        self.venv_python.parent.mkdir(parents=True, exist_ok=True)
        os.symlink(sys.executable, self.venv_python)
        write_exec(self.repo / "config/scripts/ove-dashboard-bridge.py", FAKE_BRIDGE_PY)
        write_exec(self.repo / "config/scripts/qemu-net-bridge.py", FAKE_BRIDGE_PY)

        self.elf = self.repo / "ws/images/firmware.elf"
        self.elf.parent.mkdir(parents=True, exist_ok=True)
        self.elf.write_bytes(b"elf")

        linux_ws = self.repo / "linux_ws"
        self.linux_elf = linux_ws / "images/firmware.elf"
        self.linux_elf.parent.mkdir(parents=True, exist_ok=True)
        self.linux_elf.write_bytes(b"elf")
        (linux_ws / "build").mkdir(parents=True, exist_ok=True)
        (linux_ws / "build/rootfs.cpio").write_bytes(b"cpio")
        (linux_ws / ".config").write_text(
            "CONFIG_OVE_LINUX=y\n"
            "CONFIG_OVE_LINUX_ROOTFS_BASE=0x60000000\n"
            "CONFIG_OVE_LINUX_ROOTFS_SIZE=0x01000000\n"
            "CONFIG_OVE_LINUX_GUEST_POOL_BASE=0x61000000\n"
            "CONFIG_OVE_LINUX_GUEST_POOL_SIZE=0x00400000\n",
            encoding="utf-8",
        )

        self.bash_env = self.root / "bash_env.sh"
        self.bash_env.write_text(BASH_ENV_SH, encoding="utf-8")
        self.kill_log = self.root / "kill.log"
        self.qemu_log = self.root / "qemu.log"

        fake_qemu_py = self.root / "fake_qemu.py"
        fake_qemu_py.write_text(FAKE_QEMU_PY, encoding="utf-8")
        self.fake_qemu = self.bin_dir / "qemu-system-arm"
        write_exec(
            self.fake_qemu,
            f"#!/bin/sh\nexec {shlex.quote(sys.executable)} {shlex.quote(str(fake_qemu_py))} \"$@\"\n",
        )
        write_exec(
            self.bin_dir / "pgrep",
            "#!/bin/sh\nif [ -n \"${FAKE_PGREP_OUT:-}\" ]; then\n"
            "    printf '%s\\n' \"${FAKE_PGREP_OUT}\"\n    exit 0\nfi\nexit 1\n",
        )
        write_exec(
            self.bin_dir / "pkill",
            "#!/bin/sh\nprintf 'pkill %s\\n' \"$*\" >> \"${TEST_KILL_LOG}\"\nexit 0\n",
        )
        write_exec(
            self.bin_dir / "ps",
            "#!/bin/sh\nif [ -n \"${FAKE_PS_OUT:-}\" ]; then\n"
            "    printf '%s\\n' \"${FAKE_PS_OUT}\"\n    exit 0\nfi\nexit 1\n",
        )
        write_exec(
            self.bin_dir / "lsof",
            "#!/bin/sh\nif [ -n \"${FAKE_LSOF_PORT:-}\" ]; then\n"
            "    case \" $* \" in\n        *\" tcp:${FAKE_LSOF_PORT} \"*)\n"
            "            printf '%s\\n' \"${FAKE_LSOF_PID}\"\n            exit 0\n            ;;\n"
            "    esac\nfi\nexit 1\n",
        )
        write_exec(self.bin_dir / "curl", "#!/bin/sh\nexit 0\n")

    def make_env(self, **extra):
        env = {
            k: v for k, v in os.environ.items()
            if not k.startswith(("FAKE_", "TEST_", "OVE_SESSION_SHM_FD_", "OVE_SHM_"))
            and k not in (
                "OVE_SESSION_OWNS_SHM",
                "OVE_DASHBOARD_HOST",
                "OVE_DASHBOARD_PORT",
                "OVE_SHM_LOCK_TIMEOUT",
            )
        }
        env.update(
            PATH=f"{self.bin_dir}:{os.environ.get('PATH', '')}",
            BASH_ENV=str(self.bash_env),
            TMPDIR=str(self.tmp_dir),
            XDG_RUNTIME_DIR=str(self.runtime_dir),
            OVE_QEMU_SYSTEM_ARM=str(self.fake_qemu),
            OVE_DASHBOARD_HOST="127.0.0.1",
            OVE_DASHBOARD_PORT=str(free_port()),
            TEST_KILL_LOG=str(self.kill_log),
            FAKE_QEMU_ROOT=str(self.root),
            FAKE_QEMU_LOG=str(self.qemu_log),
        )
        env.update(extra)
        return env

    def _kill_stray_group_members(self, pgid):
        needle = f"TMPDIR={self.tmp_dir}".encode()
        for entry in Path("/proc").iterdir():
            if not entry.name.isdigit():
                continue
            pid = int(entry.name)
            try:
                pfd = os.pidfd_open(pid, 0)
            except (ProcessLookupError, PermissionError, OSError):
                continue
            try:
                stat_bytes = (entry / "stat").read_bytes()
                fields = stat_bytes.rsplit(b") ", 1)[1].split()
                if len(fields) < 3 or int(fields[2]) != pgid or fields[0] == b"Z":
                    continue
                env_bytes = (entry / "environ").read_bytes()
                if needle not in env_bytes.split(b"\0"):
                    continue
                with suppress(ProcessLookupError):
                    signal.pidfd_send_signal(pfd, signal.SIGKILL)
            except (FileNotFoundError, ProcessLookupError, PermissionError, OSError):
                pass
            finally:
                os.close(pfd)

    def _stop_group(self, proc):
        if id(proc) in self._stopped_procs:
            return
        self._stopped_procs.add(id(proc))
        if proc.poll() is None:
            # Leader is still unreaped, so the kernel cannot reuse PGID proc.pid.
            with suppress(ProcessLookupError):
                os.killpg(proc.pid, signal.SIGKILL)
            with suppress(subprocess.TimeoutExpired):
                proc.wait(timeout=2)
        else:
            self._kill_stray_group_members(proc.pid)
        for stream in (proc.stdout, proc.stderr):
            if stream is not None and not stream.closed:
                stream.close()

    def spawn_runner(self, args, env, stdin=subprocess.DEVNULL, pass_fds=()):
        proc = subprocess.Popen(
            [str(self.runner), *args],
            stdin=stdin,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            env=env,
            text=True,
            pass_fds=pass_fds,
            start_new_session=True,
        )
        self.addCleanup(self._stop_group, proc)
        return proc

    def run_runner(self, args, env, stdin=subprocess.DEVNULL, timeout=8, pass_fds=()):
        proc = self.spawn_runner(args, env, stdin=stdin, pass_fds=pass_fds)
        try:
            stdout, stderr = proc.communicate(timeout=timeout)
        finally:
            self._stop_group(proc)
        return subprocess.CompletedProcess(proc.args, proc.returncode, stdout, stderr)

    def wait_for_file(self, path, proc, label, timeout=5.0):
        deadline = time.monotonic() + timeout
        while not (path.exists() and path.read_text(encoding="utf-8").endswith("\n")):
            self.assertLess(time.monotonic(), deadline, f"timed out waiting for {label}")
            self.assertIsNone(proc.poll(), f"runner exited before {label}")
            time.sleep(0.02)
        return path.read_text(encoding="utf-8").strip()

    def assert_no_foreign_kills(self, foreign_pids, kill_log=None):
        log_path = kill_log or self.kill_log
        if not log_path.exists():
            return
        targets = {str(pid) for pid in foreign_pids}
        for line in log_path.read_text(encoding="utf-8").splitlines():
            self.assertFalse(line.startswith("pkill "), f"unexpected pkill call: {line}")
            tokens = line.split()[1:]
            hit = targets.intersection(tokens)
            self.assertFalse(hit, f"runner signaled foreign pid(s) {hit}: {line}")

    def test_foreign_pgrep_and_pidfile_untouched(self):
        port = free_port()
        foreign_qemu_pid = "9999901"
        foreign_bridge_pid = "9999902"
        pidfile = self.runtime_dir / f"ove-dashboard-bridge-{port}.pid"
        pidfile.write_text(f"{foreign_bridge_pid}\n", encoding="utf-8")
        pidfile_id = stat_id(pidfile)

        env = self.make_env(
            OVE_DASHBOARD_PORT=str(port),
            FAKE_PGREP_OUT=foreign_qemu_pid,
            FAKE_PS_OUT="ove-dashboard-bridge.py",
            TEST_FOREIGN_PIDS=f"{foreign_qemu_pid} {foreign_bridge_pid}",
        )
        res = self.run_runner([str(self.elf), "--no-net"], env)
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assert_no_foreign_kills({foreign_qemu_pid, foreign_bridge_pid})
        self.assertEqual(stat_id(pidfile), pidfile_id)
        self.assertEqual(pidfile.read_text(encoding="utf-8"), f"{foreign_bridge_pid}\n")
        self.assertEqual(list(self.shm_dir.glob("ove-*")), [])
        self.assertEqual(list(self.tmp_dir.glob("ove-qemu.*")), [])

    def test_occupied_port_and_invalid_port_fail_closed_without_touching_files(self):
        listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.addCleanup(listener.close)
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        port = listener.getsockname()[1]

        foreign_bridge_pid = "9999903"
        pidfile = self.runtime_dir / f"ove-dashboard-bridge-{port}.pid"
        pidfile.write_text(f"{foreign_bridge_pid}\n", encoding="utf-8")
        pidfile_id = stat_id(pidfile)
        foreign_fb = self.shm_dir / "ove-fb"
        foreign_fb.write_bytes(b"foreign-fb")
        fb_id = stat_id(foreign_fb)

        # Fake lsof reports nothing; the bind probe itself must refuse the occupied port.
        env = self.make_env(
            OVE_DASHBOARD_PORT=str(port),
            TEST_FOREIGN_PIDS=foreign_bridge_pid,
        )
        res = self.run_runner([str(self.elf), "--no-net"], env)
        self.assertNotEqual(res.returncode, 0)
        self.assertIn(str(port), res.stderr)
        self.assert_no_foreign_kills({foreign_bridge_pid})
        self.assertEqual(stat_id(pidfile), pidfile_id)
        self.assertEqual(pidfile.read_text(encoding="utf-8"), f"{foreign_bridge_pid}\n")
        self.assertEqual(list(self.shm_dir.glob("ove-*")), [foreign_fb])
        self.assertEqual(stat_id(foreign_fb), fb_id)
        self.assertEqual(foreign_fb.read_bytes(), b"foreign-fb")
        self.assertFalse(self.qemu_log.exists())

        foreign_fb.unlink()
        self.assertEqual(list(self.shm_dir.glob("ove-*")), [])
        bad_env = self.make_env(OVE_DASHBOARD_PORT="notaport")
        bad_res = self.run_runner([str(self.elf), "--no-net"], bad_env)
        self.assertNotEqual(bad_res.returncode, 0)
        self.assertIn("invalid dashboard port", bad_res.stderr)
        self.assertIn("notaport", bad_res.stderr)
        self.assertEqual(list(self.shm_dir.glob("ove-*")), [])
        self.assertFalse(self.qemu_log.exists())

    def test_headless_no_net_preserves_foreign_files(self):
        self.tun_dev.touch()
        foreign = {}
        for name in ("fb", "audio", "net", "sim", "input"):
            path = self.shm_dir / f"ove-{name}"
            payload = f"foreign-{name}".encode()
            path.write_bytes(payload)
            foreign[path] = (stat_id(path), payload)

        env = self.make_env(
            FAKE_PGREP_OUT="9999904",
            TEST_FOREIGN_PIDS="9999904",
        )
        res = self.run_runner([str(self.elf), "--headless", "--no-net"], env)
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assert_no_foreign_kills({"9999904"})
        for path, (expected_id, expected_payload) in foreign.items():
            self.assertEqual(stat_id(path), expected_id)
            self.assertEqual(path.read_bytes(), expected_payload)

    def test_linux_headless_net_conflict_preserves_foreign_net_and_tty(self):
        foreign_net = self.shm_dir / "ove-net"
        foreign_net.write_bytes(b"foreign-net")
        net_id = stat_id(foreign_net)
        precreated_fb = self.shm_dir / "ove-fb"
        precreated_fb.write_bytes(b"fbmap-frame")
        fb_id = stat_id(precreated_fb)

        master, slave = os.openpty()
        self.addCleanup(os.close, master)
        self.addCleanup(os.close, slave)
        tty_before = termios.tcgetattr(slave)

        env = self.make_env()
        res = self.run_runner([str(self.linux_elf), "--headless", "--no-gdb"], env, stdin=slave)
        self.assertNotEqual(res.returncode, 0)
        self.assertEqual(stat_id(foreign_net), net_id)
        self.assertEqual(foreign_net.read_bytes(), b"foreign-net")
        self.assertEqual(stat_id(precreated_fb), fb_id)
        self.assertEqual(precreated_fb.read_bytes(), b"fbmap-frame")
        self.assertEqual(termios.tcgetattr(slave), tty_before)
        self.assertFalse(self.qemu_log.exists())

        # Removing the conflicting net file lets Linux headless succeed while preserving ove-fb.
        foreign_net.unlink()
        ok = self.run_runner([str(self.linux_elf), "--headless", "--no-gdb"], env, stdin=slave)
        self.assertEqual(ok.returncode, 0, ok.stderr)
        self.assertFalse(foreign_net.exists())
        self.assertEqual(stat_id(precreated_fb), fb_id)
        self.assertEqual(precreated_fb.read_bytes(), b"fbmap-frame")
        self.assertEqual(termios.tcgetattr(slave), tty_before)

    def test_partial_reservation_failure_cleans_only_acquired_files(self):
        cases = (
            ("audio", False, b"foreign-audio"),
            ("sim", True, "missing"),
        )
        for name, is_symlink, payload in cases:
            with self.subTest(name=name):
                self.qemu_log.unlink(missing_ok=True)
                conflict = self.shm_dir / f"ove-{name}"
                if is_symlink:
                    conflict.symlink_to(payload)
                else:
                    conflict.write_bytes(payload)
                conflict_id = stat_id(conflict)

                res = self.run_runner([str(self.elf), "--no-net"], self.make_env())
                self.assertNotEqual(res.returncode, 0)
                self.assertFalse(self.qemu_log.exists())
                self.assertEqual(list(self.shm_dir.glob("ove-*")), [conflict])
                self.assertEqual(stat_id(conflict), conflict_id)
                if is_symlink:
                    self.assertEqual(os.readlink(conflict), payload)
                else:
                    self.assertEqual(conflict.read_bytes(), payload)
                conflict.unlink()

    def test_replacement_file_during_run_preserved(self):
        fb_path = self.shm_dir / "ove-fb"
        env = self.make_env(FAKE_QEMU_REPLACE=f"{fb_path}=replacement-fb")
        res = self.run_runner([str(self.elf), "--no-net"], env)
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertEqual(list(self.shm_dir.glob("ove-*")), [fb_path])
        self.assertEqual(fb_path.read_bytes(), b"replacement-fb")

    def test_replacement_between_reservation_and_init_preserved(self):
        fb_path = self.shm_dir / "ove-fb"
        self.venv_python.unlink()
        replace_cmd = (
            f"from pathlib import Path; p = Path({str(fb_path)!r}); "
            "p.unlink(); p.write_bytes(b'external-during-init')"
        )
        write_exec(
            self.venv_python,
            "#!/bin/sh\n"
            "if [ \"$#\" -ge 3 ] && [ \"$3\" = \"1048576\" ]; then\n"
            f"    {shlex.quote(sys.executable)} -c {shlex.quote(replace_cmd)}\n"
            "fi\n"
            f"exec {shlex.quote(sys.executable)} \"$@\"\n",
        )
        res = self.run_runner([str(self.elf), "--no-net"], self.make_env())
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("replaced before launch", res.stderr)
        self.assertFalse(self.qemu_log.exists())
        self.assertEqual(list(self.shm_dir.glob("ove-*")), [fb_path])
        self.assertEqual(fb_path.read_bytes(), b"external-during-init")

    def test_audio_replacement_before_bridge_launch_fails_closed(self):
        bridge_log = self.root / "bridge.log"
        audio_path = self.shm_dir / "ove-audio"
        # Mimic ove_dashboard/shm.py extending an undersized ove-audio file if started.
        write_exec(
            self.repo / "config/scripts/ove-dashboard-bridge.py",
            "import os, signal, sys\n"
            "from pathlib import Path\n"
            "signal.alarm(10)\n"
            f"Path({str(bridge_log)!r}).write_text('started\\n', encoding='utf-8')\n"
            f"with open({str(audio_path)!r}, 'r+b') as fh:\n"
            "    os.ftruncate(fh.fileno(), 131136)\n"
            "signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))\n"
            "signal.pause()\n",
        )

        # Runner-owned mode: replace ove-audio right before the bridge launches.
        self.venv_python.unlink()
        replace_cmd = (
            f"from pathlib import Path; p = Path({str(audio_path)!r}); "
            "p.unlink(); p.write_bytes(b'short-audio')"
        )
        write_exec(
            self.venv_python,
            "#!/bin/sh\n"
            "if [ \"$#\" -ge 4 ] && [ \"$3\" = \"16\" ] && [ \"$4\" = \"INPT\" ]; then\n"
            f"    {shlex.quote(sys.executable)} -c {shlex.quote(replace_cmd)}\n"
            "fi\n"
            f"exec {shlex.quote(sys.executable)} \"$@\"\n",
        )
        res = self.run_runner([str(self.elf), "--no-net"], self.make_env())
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("replaced before launch", res.stderr)
        self.assertFalse(bridge_log.exists())
        self.assertFalse(self.qemu_log.exists())
        self.assertEqual(list(self.shm_dir.glob("ove-*")), [audio_path])
        self.assertEqual(audio_path.read_bytes(), b"short-audio")

        # Caller-owned mode: replace ove-audio after caller opens its FD, before launch.
        audio_path.unlink()
        self.venv_python.unlink()
        os.symlink(sys.executable, self.venv_python)
        with ExitStack() as stack:
            caller_files = {}
            for name in ("fb", "audio", "sim", "input"):
                path = self.shm_dir / f"ove-{name}"
                caller_files[name] = stack.enter_context(path.open("xb"))
            audio_path.unlink()
            audio_path.write_bytes(b"short-caller-audio")
            replacement_id = stat_id(audio_path)

            shm_env = {
                f"OVE_SESSION_SHM_FD_{name.upper()}": str(fh.fileno())
                for name, fh in caller_files.items()
            }
            fds = tuple(fh.fileno() for fh in caller_files.values())
            env = self.make_env(OVE_SESSION_OWNS_SHM="1", **shm_env)
            res2 = self.run_runner([str(self.elf), "--no-net"], env, pass_fds=fds)
            self.assertNotEqual(res2.returncode, 0)
            self.assertIn("replaced before launch", res2.stderr)
            self.assertFalse(bridge_log.exists())
            self.assertFalse(self.qemu_log.exists())
            self.assertEqual(stat_id(audio_path), replacement_id)
            self.assertEqual(audio_path.read_bytes(), b"short-caller-audio")
            self.assertEqual(os.fstat(caller_files["audio"].fileno()).st_size, 131136)

    def test_session_owns_shm_preserves_caller_files(self):
        self.tun_dev.touch()
        names = ("fb", "audio", "sim", "input", "net")
        with ExitStack() as stack:
            caller_files = {}
            caller_ids = {}
            for name in names:
                path = self.shm_dir / f"ove-{name}"
                fh = stack.enter_context(path.open("xb"))
                caller_files[name] = fh
                caller_ids[name] = stat_id(path)

            shm_env = {
                f"OVE_SESSION_SHM_FD_{name.upper()}": str(fh.fileno())
                for name, fh in caller_files.items()
            }
            fds = tuple(fh.fileno() for fh in caller_files.values())
            env = self.make_env(OVE_SESSION_OWNS_SHM="1", **shm_env)
            res = self.run_runner([str(self.elf)], env, pass_fds=fds)
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertTrue(self.qemu_log.exists())
            for name, expected_id in caller_ids.items():
                path = self.shm_dir / f"ove-{name}"
                self.assertEqual(stat_id(path), expected_id)
            self.assertEqual((self.shm_dir / "ove-fb").stat().st_size, 1 << 20)
            self.assertEqual((self.shm_dir / "ove-audio").stat().st_size, 131136)
            self.assertEqual((self.shm_dir / "ove-sim").stat().st_size, 131136)
            self.assertEqual((self.shm_dir / "ove-net").stat().st_size, 131136)
            input_bytes = (self.shm_dir / "ove-input").read_bytes()
            self.assertEqual(len(input_bytes), 16)
            self.assertTrue(input_bytes.startswith(b"INPT"))
            self.assertEqual(list(self.tmp_dir.glob("ove-qemu.*")), [])

            # Replacing ove-fb at the pathname before launch must fail closed before
            # starting consumers while leaving the replacement un-truncated and
            # initializing only the caller's inherited descriptor.
            self.qemu_log.unlink(missing_ok=True)
            fb_path = self.shm_dir / "ove-fb"
            fb_path.unlink()
            fb_path.write_bytes(b"external-replacement")
            replacement_id = stat_id(fb_path)
            os.ftruncate(caller_files["fb"].fileno(), 0)
            res2 = self.run_runner([str(self.elf)], env, pass_fds=fds)
            self.assertNotEqual(res2.returncode, 0)
            self.assertIn("replaced before launch", res2.stderr)
            self.assertFalse(self.qemu_log.exists())
            self.assertEqual(stat_id(fb_path), replacement_id)
            self.assertEqual(fb_path.read_bytes(), b"external-replacement")
            self.assertEqual(os.fstat(caller_files["fb"].fileno()).st_size, 1 << 20)

            # Missing caller FD env var must fail closed without touching files.
            self.qemu_log.unlink(missing_ok=True)
            bad_shm_env = dict(shm_env)
            bad_shm_env.pop("OVE_SESSION_SHM_FD_FB")
            bad_env = self.make_env(OVE_SESSION_OWNS_SHM="1", **bad_shm_env)
            res3 = self.run_runner([str(self.elf)], bad_env, pass_fds=fds)
            self.assertNotEqual(res3.returncode, 0)
            self.assertIn("OVE_SESSION_SHM_FD_FB", res3.stderr)
            self.assertEqual(stat_id(fb_path), replacement_id)
            self.assertEqual(fb_path.read_bytes(), b"external-replacement")
            self.assertFalse(self.qemu_log.exists())

    def test_overlapping_invocations_and_fifo_privacy(self):
        ready = self.root / "ready"
        barrier = self.root / "barrier"
        fb_path = self.shm_dir / "ove-fb"
        env1 = self.make_env(
            OVE_DASHBOARD_PORT=str(free_port()),
            FAKE_QEMU_WRITE=f"{fb_path}=run1-fb",
            FAKE_QEMU_READY=str(ready),
            FAKE_QEMU_BARRIER=str(barrier),
        )
        proc1 = self.spawn_runner([str(self.elf), "--no-net"], env1)
        qemu1_pid = self.wait_for_file(ready, proc1, "first run barrier")

        # Verify FIFOs live strictly inside a private 0700 directory.
        tmp_entries = list(self.tmp_dir.iterdir())
        self.assertEqual(len(tmp_entries), 1)
        fifo_dir = tmp_entries[0]
        self.assertTrue(fifo_dir.name.startswith("ove-qemu."))
        self.assertEqual(stat.S_IMODE(fifo_dir.stat().st_mode), 0o700)
        for fifo_name in ("log", "serial", "uart.in", "uart.out", "qemu.out"):
            self.assertTrue(stat.S_ISFIFO((fifo_dir / fifo_name).lstat().st_mode))

        acquired = {
            name: stat_id(self.shm_dir / f"ove-{name}")
            for name in ("fb", "audio", "sim", "input")
        }
        self.assertEqual(fb_path.read_bytes(), b"run1-fb")

        run2_kill_log = self.root / "kill2.log"
        run2_qemu_log = self.root / "qemu2.log"
        env2 = self.make_env(
            OVE_DASHBOARD_PORT=str(free_port()),
            FAKE_PGREP_OUT=qemu1_pid,
            TEST_KILL_LOG=str(run2_kill_log),
            TEST_FOREIGN_PIDS=f"{proc1.pid} {qemu1_pid}",
            FAKE_QEMU_LOG=str(run2_qemu_log),
        )
        res2 = self.run_runner([str(self.elf), "--no-net"], env2)
        self.assertNotEqual(res2.returncode, 0)
        self.assertFalse(run2_qemu_log.exists())
        self.assert_no_foreign_kills({str(proc1.pid), qemu1_pid}, kill_log=run2_kill_log)
        self.assertIsNone(proc1.poll())
        for name, expected_id in acquired.items():
            self.assertEqual(stat_id(self.shm_dir / f"ove-{name}"), expected_id)
        self.assertEqual(fb_path.read_bytes(), b"run1-fb")

        barrier.touch()
        _, stderr1 = proc1.communicate(timeout=8)
        self.assertEqual(proc1.returncode, 0, stderr1)
        self.assertEqual(list(self.shm_dir.glob("ove-*")), [])
        self.assertEqual(list(self.tmp_dir.glob("ove-qemu.*")), [])

    def test_sigterm_to_launcher_stops_qemu_restores_tty_and_cleans_shm(self):
        ready = self.root / "ready"
        barrier = self.root / "barrier"
        master, slave = os.openpty()
        self.addCleanup(os.close, master)
        self.addCleanup(os.close, slave)
        tty_before = termios.tcgetattr(slave)

        env = self.make_env(
            FAKE_QEMU_READY=str(ready),
            FAKE_QEMU_BARRIER=str(barrier),
        )
        proc = self.spawn_runner([str(self.linux_elf), "--headless", "--no-gdb"], env, stdin=slave)
        qemu_pid = int(self.wait_for_file(ready, proc, "qemu start"))
        self.assertTrue((self.shm_dir / "ove-net").exists())
        self.assertNotEqual(termios.tcgetattr(slave), tty_before)

        # Signal only the launcher PID (not the process group).
        os.kill(proc.pid, signal.SIGTERM)
        _, stderr = proc.communicate(timeout=5)
        self.assertEqual(proc.returncode, 143, stderr)
        self.assertFalse(pid_alive(qemu_pid))
        self.assertEqual(termios.tcgetattr(slave), tty_before)
        self.assertEqual(list(self.shm_dir.glob("ove-*")), [])

    def test_reentrant_sigterm_during_cleanup_completes_teardown(self):
        ready = self.root / "ready"
        barrier = self.root / "barrier"
        term_seen = self.root / "term_seen"
        master, slave = os.openpty()
        self.addCleanup(os.close, master)
        self.addCleanup(os.close, slave)
        tty_before = termios.tcgetattr(slave)

        env = self.make_env(
            FAKE_QEMU_READY=str(ready),
            FAKE_QEMU_BARRIER=str(barrier),
            FAKE_QEMU_TERM_DELAY="0.3",
            FAKE_QEMU_TERM_SEEN=str(term_seen),
        )
        proc = self.spawn_runner([str(self.linux_elf), "--headless", "--no-gdb"], env, stdin=slave)
        qemu_pid = int(self.wait_for_file(ready, proc, "qemu start"))
        self.assertNotEqual(termios.tcgetattr(slave), tty_before)

        os.kill(proc.pid, signal.SIGTERM)
        self.wait_for_file(term_seen, proc, "cleanup forwarding SIGTERM")
        os.kill(proc.pid, signal.SIGTERM)
        os.kill(proc.pid, signal.SIGINT)

        _, stderr = proc.communicate(timeout=5)
        self.assertEqual(proc.returncode, 143, stderr)
        self.assertFalse(pid_alive(qemu_pid))
        self.assertEqual(termios.tcgetattr(slave), tty_before)
        self.assertEqual(list(self.shm_dir.glob("ove-*")), [])

    def test_sigterm_while_waiting_on_shm_lock_exits_cleanly(self):
        foreign_audio = self.shm_dir / "ove-audio"
        foreign_audio.write_bytes(b"foreign-audio")
        audio_id = stat_id(foreign_audio)

        lock_path = self.shm_dir / ".ove-shm.lock"
        lock_file = open(lock_path, "ab")
        self.addCleanup(lock_file.close)
        fcntl.flock(lock_file.fileno(), fcntl.LOCK_EX)
        self.addCleanup(fcntl.flock, lock_file.fileno(), fcntl.LOCK_UN)

        proc = self.spawn_runner([str(self.elf), "--no-net"], self.make_env())
        deadline = time.monotonic() + 5
        flock_pid = None
        while time.monotonic() < deadline:
            self.assertIsNone(proc.poll(), "runner exited while shm lock was held")
            children_path = Path(f"/proc/{proc.pid}/task/{proc.pid}/children")
            if children_path.exists():
                for tok in children_path.read_text(encoding="utf-8").split():
                    comm = Path(f"/proc/{tok}/comm")
                    with suppress(FileNotFoundError, ProcessLookupError):
                        if comm.read_text(encoding="utf-8").strip() == "flock":
                            flock_pid = int(tok)
                            break
            if flock_pid is not None:
                break
            time.sleep(0.02)
        self.assertIsNotNone(flock_pid, "runner did not block on shm lock")

        os.kill(proc.pid, signal.SIGTERM)
        _, stderr = proc.communicate(timeout=5)
        self.assertEqual(proc.returncode, 143, stderr)
        self.assertFalse(pid_alive(flock_pid))
        self.assertFalse(self.qemu_log.exists())
        self.assertEqual(list(self.shm_dir.glob("ove-*")), [foreign_audio])
        self.assertEqual(stat_id(foreign_audio), audio_id)
        self.assertEqual(foreign_audio.read_bytes(), b"foreign-audio")

    def test_timeout_kills_term_ignoring_qemu_restores_tty_and_cleans_shm(self):
        ready = self.root / "ready"
        barrier = self.root / "barrier"
        master, slave = os.openpty()
        self.addCleanup(os.close, master)
        self.addCleanup(os.close, slave)
        tty_before = termios.tcgetattr(slave)

        env = self.make_env(
            FAKE_QEMU_IGNORE_TERM="1",
            FAKE_QEMU_READY=str(ready),
            FAKE_QEMU_BARRIER=str(barrier),
        )
        proc = self.spawn_runner(
            [str(self.linux_elf), "--headless", "--no-gdb", "--timeout", "1"],
            env,
            stdin=slave,
        )
        qemu_pid = int(self.wait_for_file(ready, proc, "qemu start"))
        self.assertTrue((self.shm_dir / "ove-net").exists())
        self.assertNotEqual(termios.tcgetattr(slave), tty_before)

        _, stderr = proc.communicate(timeout=6)
        self.assertEqual(proc.returncode, 124, stderr)
        self.assertIn("timed out", stderr)
        self.assertFalse(pid_alive(qemu_pid))
        self.assertEqual(termios.tcgetattr(slave), tty_before)
        self.assertEqual(list(self.shm_dir.glob("ove-*")), [])

    def test_group_sigterm_during_fstat_probe_cleans_reserved_file(self):
        marker = self.root / "group_sigterm_sent"
        self.venv_python.unlink()
        signal_cmd = (
            f"import os, signal; from pathlib import Path; "
            f"Path({str(marker)!r}).write_text('1', encoding='utf-8'); "
            f"os.killpg(os.getpgrp(), signal.SIGTERM)"
        )
        write_exec(
            self.venv_python,
            "#!/bin/sh\n"
            f"if [ \"$#\" -eq 2 ] && [ \"$1\" = \"-c\" ] && [ ! -f {shlex.quote(str(marker))} ]; then\n"
            f"    {shlex.quote(sys.executable)} -c {shlex.quote(signal_cmd)}\n"
            "fi\n"
            f"exec {shlex.quote(sys.executable)} \"$@\"\n",
        )
        res = self.run_runner([str(self.elf), "--no-net"], self.make_env())
        self.assertTrue(marker.exists(), "fstat probe wrapper did not fire")
        self.assertEqual(res.returncode, 143, res.stderr)
        self.assertEqual(list(self.shm_dir.glob("ove-*")), [])
        self.assertFalse(self.qemu_log.exists())

    def test_held_shm_lock_during_teardown_fails_closed_and_completes_cleanup(self):
        ready = self.root / "ready"
        barrier = self.root / "barrier"
        master, slave = os.openpty()
        self.addCleanup(os.close, master)
        self.addCleanup(os.close, slave)
        tty_before = termios.tcgetattr(slave)

        env = self.make_env(
            OVE_SHM_LOCK_TIMEOUT="1",
            FAKE_QEMU_READY=str(ready),
            FAKE_QEMU_BARRIER=str(barrier),
        )
        proc = self.spawn_runner([str(self.elf), "--no-net"], env, stdin=slave)
        self.wait_for_file(ready, proc, "qemu start")
        self.assertNotEqual(termios.tcgetattr(slave), tty_before)
        acquired = {
            name: stat_id(self.shm_dir / f"ove-{name}")
            for name in ("fb", "audio", "sim", "input")
        }

        lock_path = self.shm_dir / ".ove-shm.lock"
        lock_file = open(lock_path, "ab")
        self.addCleanup(lock_file.close)
        fcntl.flock(lock_file.fileno(), fcntl.LOCK_EX)
        self.addCleanup(fcntl.flock, lock_file.fileno(), fcntl.LOCK_UN)

        barrier.touch()
        _, stderr = proc.communicate(timeout=5)
        self.assertEqual(proc.returncode, 0, stderr)
        self.assertIn("failed to lock", stderr)
        self.assertEqual(termios.tcgetattr(slave), tty_before)
        self.assertEqual(list(self.tmp_dir.glob("ove-qemu.*")), [])
        for name, expected_id in acquired.items():
            self.assertEqual(stat_id(self.shm_dir / f"ove-{name}"), expected_id)

    def test_timeout_supervisor_failure_fails_closed(self):
        ready = self.root / "ready"
        barrier = self.root / "barrier"
        self.venv_python.unlink()
        fail_timer = (
            "import sys, time\n"
            "from pathlib import Path\n"
            f"ready = Path({str(ready)!r})\n"
            "deadline = time.monotonic() + 3\n"
            "while not ready.exists() and time.monotonic() < deadline:\n"
            "    time.sleep(0.02)\n"
            "sys.exit(7)\n"
        )
        write_exec(
            self.venv_python,
            "#!/bin/sh\n"
            "if [ \"$#\" -eq 3 ] && [ \"$1\" = \"-c\" ] && [ \"$3\" = \"30.0\" ]; then\n"
            f"    exec {shlex.quote(sys.executable)} -c {shlex.quote(fail_timer)}\n"
            "fi\n"
            f"exec {shlex.quote(sys.executable)} \"$@\"\n",
        )
        env = self.make_env(
            FAKE_QEMU_READY=str(ready),
            FAKE_QEMU_BARRIER=str(barrier),
        )
        res = self.run_runner(
            [str(self.linux_elf), "--headless", "--no-gdb", "--timeout", "30"],
            env,
        )
        self.assertEqual(res.returncode, 1, res.stderr)
        self.assertIn("timeout supervisor failed", res.stderr)
        self.assertTrue(ready.exists(), "qemu did not start before timer failed")
        self.assertFalse(pid_alive(int(ready.read_text(encoding="utf-8").strip())))
        self.assertEqual(list(self.shm_dir.glob("ove-*")), [])

    def test_dashboard_stalled_bridge_timeout_drains_tee_and_cleans_up(self):
        ready = self.root / "ready"
        barrier = self.root / "barrier"
        master, slave = os.openpty()
        self.addCleanup(os.close, master)
        self.addCleanup(os.close, slave)
        tty_before = termios.tcgetattr(slave)

        env = self.make_env(
            FAKE_QEMU_IGNORE_TERM="1",
            FAKE_QEMU_READY=str(ready),
            FAKE_QEMU_STDOUT_BYTES="81920",
            FAKE_QEMU_BARRIER=str(barrier),
        )
        proc = self.spawn_runner([str(self.elf), "--no-net", "--timeout", "1"], env, stdin=slave)
        qemu_pid = int(self.wait_for_file(ready, proc, "dashboard qemu start"))
        self.assertNotEqual(termios.tcgetattr(slave), tty_before)

        tee_pids = []
        children_path = Path(f"/proc/{proc.pid}/task/{proc.pid}/children")
        deadline = time.monotonic() + 2
        while not tee_pids and time.monotonic() < deadline:
            if children_path.exists():
                for tok in children_path.read_text(encoding="utf-8").split():
                    with suppress(FileNotFoundError, ProcessLookupError):
                        if Path(f"/proc/{tok}/comm").read_text(encoding="utf-8").strip() == "tee":
                            tee_pids.append(int(tok))
            if not tee_pids:
                time.sleep(0.02)
        self.assertTrue(tee_pids, "expected tee child process in dashboard mode")

        _, stderr = proc.communicate(timeout=8)
        self.assertEqual(proc.returncode, 124, stderr)
        self.assertIn("timed out", stderr)
        self.assertFalse(pid_alive(qemu_pid))
        for tee_pid in tee_pids:
            self.assertFalse(pid_alive(tee_pid))
        self.assertEqual(termios.tcgetattr(slave), tty_before)
        self.assertEqual(list(self.shm_dir.glob("ove-*")), [])
        self.assertEqual(list(self.tmp_dir.glob("ove-qemu.*")), [])

    def test_early_exiting_bridge_reaped_without_kill(self):
        self.tun_dev.touch()
        bridge_pid_file = self.root / "bridge.pid"
        write_exec(
            self.repo / "config/scripts/qemu-net-bridge.py",
            f"import os\nfrom pathlib import Path\n"
            f"Path({str(bridge_pid_file)!r}).write_text(f'{{os.getpid()}}\\n', encoding='utf-8')\n",
        )
        ready = self.root / "ready"
        barrier = self.root / "barrier"
        env = self.make_env(
            FAKE_QEMU_READY=str(ready),
            FAKE_QEMU_BARRIER=str(barrier),
        )
        proc = self.spawn_runner([str(self.linux_elf), "--headless", "--no-gdb"], env)
        self.wait_for_file(ready, proc, "qemu start")
        bridge_pid = self.wait_for_file(bridge_pid_file, proc, "early bridge exit")
        # Wait until the exited bridge child has become a zombie before releasing QEMU.
        self.assertFalse(pid_alive(int(bridge_pid)))

        barrier.touch()
        _, stderr = proc.communicate(timeout=5)
        self.assertEqual(proc.returncode, 0, stderr)
        self.assertFalse(Path(f"/proc/{bridge_pid}").exists())
        self.assert_no_foreign_kills({bridge_pid})
        self.assertEqual(list(self.shm_dir.glob("ove-*")), [])

    def test_stty_capture_failure_skips_tty_modification(self):
        stty_log = self.root / "stty.log"
        write_exec(
            self.bin_dir / "stty",
            "#!/bin/sh\n"
            "printf '%s\\n' \"$*\" >> \"${TEST_STTY_LOG}\"\n"
            "if [ \"$1\" = \"-g\" ]; then\n"
            "    exit 1\n"
            "fi\n"
            "exit 0\n",
        )
        master, slave = os.openpty()
        self.addCleanup(os.close, master)
        self.addCleanup(os.close, slave)
        tty_before = termios.tcgetattr(slave)

        env = self.make_env(TEST_STTY_LOG=str(stty_log))
        res = self.run_runner(
            [str(self.linux_elf), "--headless", "--no-gdb", "--no-net"],
            env,
            stdin=slave,
        )
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertEqual(stty_log.read_text(encoding="utf-8").splitlines(), ["-g"])
        self.assertEqual(termios.tcgetattr(slave), tty_before)

    def test_external_sigterm_to_timeout_timer_fails_closed(self):
        ready = self.root / "ready"
        barrier = self.root / "barrier"
        env = self.make_env(
            FAKE_QEMU_READY=str(ready),
            FAKE_QEMU_BARRIER=str(barrier),
        )
        proc = self.spawn_runner(
            [str(self.linux_elf), "--headless", "--no-gdb", "--timeout", "10"],
            env,
        )
        qemu_pid = int(self.wait_for_file(ready, proc, "qemu start"))

        timer_pfd = None
        children_path = Path(f"/proc/{proc.pid}/task/{proc.pid}/children")
        deadline = time.monotonic() + 3
        while timer_pfd is None and time.monotonic() < deadline:
            self.assertIsNone(proc.poll(), "runner exited before timer was found")
            if children_path.exists():
                for tok in children_path.read_text(encoding="utf-8").split():
                    pid = int(tok)
                    try:
                        pfd = os.pidfd_open(pid, 0)
                    except (ProcessLookupError, PermissionError, OSError):
                        continue
                    try:
                        stat_text = Path(f"/proc/{pid}/stat").read_text(encoding="utf-8")
                        fields = stat_text.rsplit(") ", 1)[1].split()
                        cmdline = Path(f"/proc/{pid}/cmdline").read_bytes()
                        if (
                            len(fields) >= 2
                            and fields[0] != "Z"
                            and int(fields[1]) == proc.pid
                            and b"time.sleep" in cmdline
                        ):
                            timer_pfd = pfd
                            pfd = None
                            break
                    except (FileNotFoundError, ProcessLookupError, OSError):
                        pass
                    finally:
                        if pfd is not None:
                            os.close(pfd)
            if timer_pfd is None:
                time.sleep(0.02)
        self.assertIsNotNone(timer_pfd, "timeout timer child not found")

        try:
            signal.pidfd_send_signal(timer_pfd, signal.SIGTERM)
        finally:
            os.close(timer_pfd)
        _, stderr = proc.communicate(timeout=5)
        self.assertEqual(proc.returncode, 1, stderr)
        self.assertIn("timeout supervisor failed", stderr)
        self.assertFalse(pid_alive(qemu_pid))
        self.assertEqual(list(self.shm_dir.glob("ove-*")), [])

    def test_stop_pid_helper_failure_does_not_hang_cleanup(self):
        # Verify both helper failure and unreadable /proc stat while fake QEMU stays alive.
        missing_proc = self.root / "missing_proc"
        noproc_runner = self.repo / "boards/qemu-mps2-an500/qemu-run-noproc.sh"
        script = self.runner.read_text(encoding="utf-8")
        script = script.replace('"/proc/${pid}/stat"', f'"{missing_proc}/${{pid}}/stat"')
        script = script.replace('f"/proc/{pid}/stat"', f'f"{missing_proc}/{{pid}}/stat"')
        self.assertNotIn("/proc/${pid}/stat", script)
        self.assertNotIn("/proc/{pid}/stat", script)
        write_exec(noproc_runner, script)

        for label, runner_path, wrap_python in (
            ("unreadable_proc", noproc_runner, False),
            ("helper_exit_error", self.runner, True),
        ):
            with self.subTest(mode=label):
                ready = self.root / f"ready_{label}"
                barrier = self.root / f"barrier_{label}"
                self.venv_python.unlink()
                if wrap_python:
                    write_exec(
                        self.venv_python,
                        "#!/bin/sh\n"
                        "if [ \"$#\" -ge 2 ] && [ \"$1\" = \"-c\" ]; then\n"
                        "    case \"$2\" in\n"
                        "        *pidfd_open*) exit 1 ;;\n"
                        "    esac\n"
                        "fi\n"
                        f"exec {shlex.quote(sys.executable)} \"$@\"\n",
                    )
                else:
                    os.symlink(sys.executable, self.venv_python)
                master, slave = os.openpty()
                self.addCleanup(os.close, master)
                self.addCleanup(os.close, slave)
                tty_before = termios.tcgetattr(slave)

                env = self.make_env(
                    FAKE_QEMU_READY=str(ready),
                    FAKE_QEMU_BARRIER=str(barrier),
                )
                orig_runner = self.runner
                self.runner = runner_path
                try:
                    proc = self.spawn_runner(
                        [str(self.linux_elf), "--headless", "--no-gdb"], env, stdin=slave
                    )
                finally:
                    self.runner = orig_runner
                qemu_pid = int(self.wait_for_file(ready, proc, f"qemu start ({label})"))
                self.assertTrue((self.shm_dir / "ove-net").exists())
                self.assertNotEqual(termios.tcgetattr(slave), tty_before)

                os.kill(proc.pid, signal.SIGTERM)
                rc = proc.wait(timeout=5)
                self.assertEqual(rc, 143)
                self.assertEqual(termios.tcgetattr(slave), tty_before)
                self.assertEqual(list(self.shm_dir.glob("ove-*")), [])

                # Release the surviving fake QEMU so inherited stdout/stderr pipes close cleanly.
                barrier.touch()
                self.assertFalse(pid_alive(qemu_pid))
                stderr = proc.stderr.read()
                self.assertIn("failed to stop child pid", stderr)

    def test_fifo_connected_real_audio_bridge_and_delayed_replacement(self):
        audio_path = self.shm_dir / "ove-audio"
        mapped_marker = self.root / "audio_mapped"
        rejected_marker = self.root / "audio_rejected"
        write_exec(
            self.repo / "config/scripts/ove-dashboard-bridge.py",
            "import signal, sys, threading, time\n"
            "from pathlib import Path\n"
            "signal.alarm(10)\n"
            f"sys.path.insert(0, {str(REPO / 'config/scripts')!r})\n"
            "from ove_dashboard import shm\n"
            f"shm.AUDIO_PATH = {str(audio_path)!r}\n"
            f"mapped = Path({str(mapped_marker)!r})\n"
            f"rejected = Path({str(rejected_marker)!r})\n"
            "def run_audio():\n"
            "    shm.audio_bridge()\n"
            "    rejected.write_text('rejected\\n', encoding='utf-8')\n"
            "def watch_mapped():\n"
            "    while shm.audio_in_mm[0] is None:\n"
            "        time.sleep(0.01)\n"
            "    mapped.write_text('mapped\\n', encoding='utf-8')\n"
            "threading.Thread(target=watch_mapped, daemon=True).start()\n"
            "threading.Thread(target=run_audio, daemon=True).start()\n"
            "signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))\n"
            "signal.signal(signal.SIGINT, lambda *_: sys.exit(0))\n"
            "signal.pause()\n",
        )

        # Control: FIFOs connect and real shm.audio_bridge() maps the verified ove-audio.
        ready1 = self.root / "ready1"
        barrier1 = self.root / "barrier1"
        env1 = self.make_env(
            FAKE_QEMU_CONNECT_FIFOS="1",
            FAKE_QEMU_READY=str(ready1),
            FAKE_QEMU_BARRIER=str(barrier1),
        )
        proc1 = self.spawn_runner([str(self.elf), "--no-net"], env1)
        self.wait_for_file(mapped_marker, proc1, "real audio_bridge mapping")
        self.assertFalse(rejected_marker.exists())
        barrier1.touch()
        _, stderr1 = proc1.communicate(timeout=8)
        self.assertEqual(proc1.returncode, 0, stderr1)
        self.assertEqual(list(self.shm_dir.glob("ove-*")), [])

        # Delayed replacement: ove-audio is replaced after qemu-run.sh's pre-launch
        # verify_shm_identities check, right before QEMU opens the FIFOs unblocking VIEWER.
        mapped_marker.unlink(missing_ok=True)
        rejected_marker.unlink(missing_ok=True)
        ready2 = self.root / "ready2"
        barrier2 = self.root / "barrier2"
        env2 = self.make_env(
            FAKE_QEMU_REPLACE=f"{audio_path}=delayed-audio",
            FAKE_QEMU_CONNECT_FIFOS="1",
            FAKE_QEMU_READY=str(ready2),
            FAKE_QEMU_BARRIER=str(barrier2),
        )
        proc2 = self.spawn_runner([str(self.elf), "--no-net"], env2)
        self.wait_for_file(rejected_marker, proc2, "real audio_bridge rejection")
        self.assertFalse(mapped_marker.exists())
        replacement_id = stat_id(audio_path)
        barrier2.touch()
        _, stderr2 = proc2.communicate(timeout=8)
        self.assertEqual(proc2.returncode, 0, stderr2)
        self.assertEqual(list(self.shm_dir.glob("ove-*")), [audio_path])
        self.assertEqual(stat_id(audio_path), replacement_id)
        self.assertEqual(audio_path.read_bytes(), b"delayed-audio")

    def test_delayed_net_replacement_refused_by_real_net_bridge(self):
        self.tun_dev.touch()
        net_path = self.shm_dir / "ove-net"
        ready = self.root / "ready"
        barrier = self.root / "barrier"
        bridge_result = self.root / "net_bridge_result.txt"
        tap_opened = self.root / "tap_opened"
        real_net_bridge = REPO / "config/scripts/qemu-net-bridge.py"
        # Hold real qemu-net-bridge.py until fake QEMU replaces ove-net after launch checks.
        # Confine SHM defaults/args strictly inside self.root and stub TAP access.
        write_exec(
            self.repo / "config/scripts/qemu-net-bridge.py",
            "import importlib.util, io, signal, sys, time\n"
            "from contextlib import redirect_stdout\n"
            "from pathlib import Path\n"
            "signal.alarm(10)\n"
            f"root = Path({str(self.root)!r}).resolve()\n"
            f"net_path = Path({str(net_path)!r}).resolve()\n"
            f"ready = Path({str(ready)!r})\n"
            f"tap_opened = Path({str(tap_opened)!r})\n"
            "for idx, arg in enumerate(sys.argv):\n"
            "    if arg == '--shm' and idx + 1 < len(sys.argv):\n"
            "        if not Path(sys.argv[idx + 1]).resolve().is_relative_to(root):\n"
            "            raise RuntimeError('shm path outside fixture root')\n"
            "    elif arg.startswith('--shm='):\n"
            "        if not Path(arg.split('=', 1)[1]).resolve().is_relative_to(root):\n"
            "            raise RuntimeError('shm path outside fixture root')\n"
            "deadline = time.monotonic() + 5\n"
            "while not ready.exists() and time.monotonic() < deadline:\n"
            "    time.sleep(0.02)\n"
            f"spec = importlib.util.spec_from_file_location('qemu_net_bridge', {str(real_net_bridge)!r})\n"
            "mod = importlib.util.module_from_spec(spec)\n"
            "spec.loader.exec_module(mod)\n"
            "mod.DEFAULT_SHM = str(net_path)\n"
            "def _stub_open_tap(_dev):\n"
            "    tap_opened.write_text('opened\\n', encoding='utf-8')\n"
            "    sys.exit(2)\n"
            "mod.open_tap = _stub_open_tap\n"
            "buf = io.StringIO()\n"
            "rc = 0\n"
            "try:\n"
            "    with redirect_stdout(buf):\n"
            "        mod.main()\n"
            "except SystemExit as exc:\n"
            "    rc = exc.code if isinstance(exc.code, int) else 1\n"
            f"Path({str(bridge_result)!r}).write_text(f'{{rc}}\\n{{buf.getvalue()}}\\n', encoding='utf-8')\n"
            "sys.exit(rc)\n",
        )
        # "TNVO" is little-endian NET_SHM_MAGIC (0x4F564E54); byte 32 (OFF_LINK_UP) stays 0.
        env = self.make_env(
            FAKE_QEMU_REPLACE=f"{net_path}=TNVO",
            FAKE_QEMU_REPLACE_SIZE="131136",
            FAKE_QEMU_READY=str(ready),
            FAKE_QEMU_BARRIER=str(barrier),
        )
        proc = self.spawn_runner([str(self.linux_elf), "--headless", "--no-gdb"], env)
        self.wait_for_file(bridge_result, proc, "real net-bridge identity rejection")
        self.assertFalse(tap_opened.exists(), "net bridge attempted to open TAP after identity mismatch")
        result_lines = bridge_result.read_text(encoding="utf-8").splitlines()
        self.assertEqual(result_lines[0], "1", result_lines)
        self.assertIn("identity mismatch", "\n".join(result_lines[1:]))

        replacement_id = stat_id(net_path)
        net_bytes = net_path.read_bytes()
        self.assertEqual(len(net_bytes), 131136)
        self.assertEqual(net_bytes[:4], b"TNVO")
        self.assertEqual(net_bytes[32], 0)

        barrier.touch()
        _, stderr = proc.communicate(timeout=5)
        self.assertEqual(proc.returncode, 0, stderr)
        self.assertEqual(list(self.shm_dir.glob("ove-*")), [net_path])
        self.assertEqual(stat_id(net_path), replacement_id)
        after_bytes = net_path.read_bytes()
        self.assertEqual(after_bytes[:4], b"TNVO")
        self.assertEqual(after_bytes[32], 0)

    def test_timeout_zero_disables_deadline(self):
        for raw in ("0", "0s"):
            with self.subTest(timeout=raw):
                self.qemu_log.unlink(missing_ok=True)
                env = self.make_env(FAKE_QEMU_SLEEP="0.2")
                res = self.run_runner(
                    [str(self.linux_elf), "--headless", "--no-gdb", "--timeout", raw],
                    env,
                )
                self.assertEqual(res.returncode, 0, res.stderr)
                self.assertTrue(self.qemu_log.exists())
                self.assertEqual(list(self.shm_dir.glob("ove-*")), [])


if __name__ == "__main__":
    unittest.main()
