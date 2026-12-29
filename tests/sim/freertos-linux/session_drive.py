#!/usr/bin/env python3
"""Drive a Linux dashboard session on QEMU mps2-an500 from a list of steps.

A bring-up and measurement tool, not a pass/fail regression (that is
dashboard_drive.py). It boots an an500 Linux dashboard ELF of any engine,
logs in as root over the dashboard WebSocket and runs the steps in order.
Exit status is 0 when every step succeeded: a host command exiting
non-zero or a shot before any LCD frame is an error. A cmd waits up to
300 s for the shell prompt and a host command may take up to 300 s.

Usage: session_drive.py <firmware.elf> <outdir> <step>...
  cmd:<line>     run a shell line, print its output, wait for the prompt;
                 the shell must own the console (after bg:, stop the
                 program with key:\\x03 first)
  bg:<line>      type a line without waiting for the prompt
  key:<text>     send raw bytes, with escapes (\\x03 is Ctrl-C)
  wait:<s>       keep receiving frames for s seconds
  touch:x,y,d    send a pointer event (d: 1 down, 0 up)
  fps:<s>        count distinct LCD frames for s seconds; print the busiest
                 threads' CPU and their run/ready/blocked/suspended deltas
  shot:<name>    save the LCD as <outdir>/<name>.png
  host:<cmd>     run a host shell command; {gdb} expands to the gdb port

The outdir receives serial.log (guest console) and qemu.log. Environment:
OVE_QEMU_SYSTEM_ARM (QEMU binary; default: ove's native QEMU, which Linux
builds need, built on first use),
QEMU_TIMEOUT (seconds, default 600), SESSION_DRIVE_SLOW_MS (delay after
each frame, to emulate a slow page).
"""
import os
import re
import signal
import socket
import struct
import subprocess
import sys
import time
from contextlib import ExitStack, suppress
from pathlib import Path
from tempfile import TemporaryDirectory

from PIL import Image
from websockets.exceptions import WebSocketException
from websockets.sync.client import connect

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
sys.path.insert(0, os.path.join(REPO, "config", "scripts"))
sys.path.insert(0, os.path.join(REPO, "config", "ove-cli"))
from ove.utils import signal_guard, terminate_process_group  # noqa: E402
from ove_dashboard.protocol import (  # noqa: E402
    FRAME_CMD, FRAME_FB, FRAME_INPUT, FRAME_SERIAL, FRAME_SERIAL_TAIL, FRAME_THREAD,
)

SHM_DIR = Path("/dev/shm")
TUN = Path("/dev/net/tun")
W, H = 480, 272
SERIAL_HDRS = tuple(struct.pack("<I", k) for k in (FRAME_SERIAL, FRAME_SERIAL_TAIL))
FB_HDR = struct.pack("<IHHHH", FRAME_FB, 0, 0, W - 1, H - 1)
THREAD_HDR = struct.pack("<I", FRAME_THREAD)
# Per-thread row after the name (sim/include/ove/sim/ove_sim_debug.h): state,
# priority, valid, stack used/size, cpu_x100, state_x100[4], tid, generation.
ROW = struct.Struct("<BB10I")
VALID_CPU_PERCENT = 1 << 2
PROMPT = re.compile(rb"(?:^|\n)(?:/[^\s#]*|~) # ")  # BusyBox root prompt at a line start


def parse_threads(frame):
    """Return {name: (cpu %, state_x100 tuple)} for threads with a CPU figure."""
    out, pos = {}, 4 + 17  # frame type, thread count and four heap words
    for _ in range(frame[4]):
        end = pos + 1 + frame[pos]
        name = frame[pos + 1:end].decode(errors="replace")
        row = ROW.unpack_from(frame, end)
        pos = end + ROW.size
        if row[2] & VALID_CPU_PERCENT:
            out[name] = (row[5] / 100, row[6:10])
    return out


class Session:
    def __init__(self, ws, outdir):
        self.ws = ws
        self.buf = bytearray()
        self.fb = None
        self.threads = {}
        self.frames = 0
        self.serial_log = open(os.path.join(outdir, "serial.log"), "wb")
        self.slow = float(os.environ.get("SESSION_DRIVE_SLOW_MS", "0")) / 1000

    def pump(self, timeout):
        with suppress(TimeoutError):
            f = self.ws.recv(timeout=timeout)
            if self.slow:
                time.sleep(self.slow)
            if not isinstance(f, bytes):
                return
            if f.startswith(SERIAL_HDRS):
                self.buf.extend(f[4:])
                self.serial_log.write(f[4:])
                self.serial_log.flush()
            elif f.startswith(THREAD_HDR):
                self.threads = parse_threads(f)
            elif f.startswith(FB_HDR) and len(f) == len(FB_HDR) + W * H * 4:
                px = f[len(FB_HDR):]
                self.frames += px != self.fb
                self.fb = px

    def pump_for(self, seconds, step=0.5):
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            self.pump(step)

    def expect(self, pattern, seconds):
        """Consume the serial stream through a regex match; return the bytes before it."""
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            m = re.search(pattern, self.buf)
            if m:
                before = bytes(self.buf[:m.start()])
                del self.buf[:m.end()]
                return before
            self.pump(0.5)
        raise TimeoutError(f"waiting for {pattern!r}")

    def prompt(self, seconds):
        """Wait for a shell prompt; return the output before it."""
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            m = PROMPT.search(self.buf)
            if m:
                out = bytes(self.buf[:m.start()])
                self.buf.clear()
                return out
            self.pump(0.5)
        raise TimeoutError("waiting for the shell prompt")

    def send(self, data):
        self.ws.send(struct.pack("<IIII", FRAME_CMD, 0xFFFFFFFF, 0, len(data)) + data)

    def login(self):
        self.expect(rb"overtos login: ", 180)
        self.send(b"root\r")
        end = time.monotonic() + 60
        while b"Password: " not in self.buf and b"# " not in self.buf:
            if time.monotonic() > end:
                raise TimeoutError("waiting for a password or shell prompt")
            self.pump(0.5)
        if b"Password: " in self.buf:
            self.buf.clear()
            self.send(b"root\r")
        self.prompt(60)

    def fps(self, seconds):
        self.frames = 0
        before = self.threads
        self.pump_for(seconds, 0.05)
        print(f"fps {self.frames / seconds:.1f} over {seconds:g} s")
        busy = sorted(((c, n, st) for n, (c, st) in self.threads.items() if c >= 0.5),
                      reverse=True)
        if busy:
            print("cpu " + ", ".join(f"{n} {c:.1f}%" for c, n, _ in busy))
        for _, n, st in busy:
            if n in before:
                d = [a - b for a, b in zip(st, before[n][1])]
                print(f"  {n}: run {d[0]} ready {d[1]} blocked {d[2]} susp {d[3]}")

    def step(self, step, outdir, gdb_port):
        kind, _, arg = step.partition(":")
        if kind == "cmd":
            self.buf.clear()
            self.send(arg.encode() + b"\r")
            # Wait for this command's echo. A line may split it: the terminal's
            # \r\r\n wrap at 80 columns, or output from a background program.
            gap = rb"(?:[^\n]*\n)??"  # lazy: never borrow the output line
            tail = [re.escape(bytes((c,))) for c in arg.encode()[-8:]]
            self.expect(gap.join(tail) + gap + rb"\r?\r\n", 30)
            out = self.prompt(300)
            if out.strip():
                print(out.decode(errors="replace").replace("\r", "").rstrip())
        elif kind == "bg":
            self.send(arg.encode() + b"\r")
        elif kind == "key":
            self.send(arg.encode().decode("unicode_escape").encode("latin-1"))
        elif kind == "wait":
            self.pump_for(float(arg))
        elif kind == "touch":
            x, y, down = (int(v) for v in arg.split(","))
            self.ws.send(struct.pack("<IhhB", FRAME_INPUT, x, y, down))
        elif kind == "fps":
            self.fps(float(arg))
        elif kind == "shot":
            if self.fb is None:
                raise RuntimeError("no LCD frame yet")
            path = os.path.join(outdir, f"{arg}.png")
            Image.frombuffer("RGBX", (W, H), self.fb, "raw", "BGRX", 0, 1).convert("RGB").save(path)
            print(f"saved {path}")
        elif kind == "host":
            subprocess.run(arg.replace("{gdb}", str(gdb_port)), shell=True, timeout=300, check=True)
        else:
            raise ValueError(f"unknown step {step!r}")


def unlink_owned(path, file):
    # Keep the descriptor open through the comparison to prevent inode reuse.
    with suppress(FileNotFoundError):
        if os.path.samestat(path.lstat(), os.fstat(file.fileno())):
            path.unlink()


def reserve_shm(cleanup):
    network = TUN.exists()
    shm_fds = {}
    for name in ("fb", "sim", "audio", "input", "net"):
        path = SHM_DIR / f"ove-{name}"
        if name == "net" and not network:
            if os.path.lexists(path):
                raise RuntimeError(f"{path} exists; stop the running dashboard first")
            continue
        try:
            file = cleanup.enter_context(path.open("xb"))
        except FileExistsError as exc:
            raise RuntimeError(f"{path} exists; stop the running dashboard first") from exc
        cleanup.callback(unlink_owned, path, file)
        shm_fds[name] = file.fileno()
    return network, shm_fds


def main(elf, outdir, steps):
    os.makedirs(outdir, exist_ok=True)
    if not os.environ.get("OVE_QEMU_SYSTEM_ARM"):
        from ove.download import native_qemu
        os.environ["OVE_QEMU_SYSTEM_ARM"] = native_qemu(REPO)
    with socket.socket() as a, socket.socket() as b:
        a.bind(("127.0.0.1", 0))
        b.bind(("127.0.0.1", 0))
        port, gdb_port = a.getsockname()[1], b.getsockname()[1]
    print(f"dashboard port {port}, gdb port {gdb_port}", flush=True)
    with signal_guard(handle_sigterm=True) as arm, ExitStack() as cleanup:
        network, shm_fds = reserve_shm(cleanup)
        runtime = cleanup.enter_context(TemporaryDirectory())
        qemu_log = cleanup.enter_context(open(os.path.join(outdir, "qemu.log"), "wb"))
        shm_env = {f"OVE_SESSION_SHM_FD_{name.upper()}": str(fd) for name, fd in shm_fds.items()}
        proc = subprocess.Popen(
            [os.path.join(REPO, "boards", "qemu-mps2-an500", "qemu-run.sh"), elf,
             "--gdb-port", str(gdb_port), "--timeout", os.environ.get("QEMU_TIMEOUT", "600")]
            + ([] if network else ["--no-net"]),
            cwd=REPO, stdin=subprocess.DEVNULL, stdout=qemu_log, stderr=subprocess.STDOUT,
            env=dict(os.environ, OVE_DASHBOARD_PORT=str(port), OVE_SESSION_OWNS_SHM="1",
                     TMPDIR=runtime, XDG_RUNTIME_DIR=runtime, **shm_env),
            pass_fds=tuple(shm_fds.values()), start_new_session=True)
        cleanup.callback(terminate_process_group, proc, timeout=0.5)
        arm()
        deadline = time.monotonic() + 20
        while True:
            try:
                ws = connect(f"ws://127.0.0.1:{port}/ws", open_timeout=1, max_size=None)
                break
            except OSError:
                if time.monotonic() > deadline:
                    raise
                time.sleep(0.2)
        with ws:
            session = Session(ws, outdir)
            try:
                session.login()
                for step in steps:
                    print(f"> {step}", flush=True)
                    session.step(step, outdir, gdb_port)
                    sys.stdout.flush()
            finally:
                session.serial_log.close()


if __name__ == "__main__":
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    signal.signal(signal.SIGTERM, signal.default_int_handler)
    try:
        main(sys.argv[1], sys.argv[2], sys.argv[3:])
    except (OSError, RuntimeError, ValueError, struct.error,
            subprocess.SubprocessError, WebSocketException) as exc:
        sys.exit(f"FAILED: {exc}")
