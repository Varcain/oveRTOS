#!/usr/bin/env python3
# /dev/fb0 regression for the NuttX Linux personality (QEMU mps2-an500, full profile).
#
# kstress fbmap mmaps /dev/fb0 RW. The framebuffer lives in kernel RAM and its 261,120 bytes can
# never be granted exactly by the MPU, so the only correct result is refusal (exit 0,
# "fbmap: PASS (refused)"). fbtest then writes the panel through pwrite and must PASS, and the
# run-loop present must reach /dev/shm/ove-fb (the TXFB header and fbtest's marker row), the
# backing the dashboard viewer reads. The drive truncates and then removes /dev/shm/ove-fb, so
# do not run it alongside an AN500 dashboard.
#
# Usage: fbmap_drive.py <workspace> <logfile>
import os
import re
import signal
import struct
import subprocess
import sys
import time

DEADLINE = 170
SHM = "/dev/shm/ove-fb"


def grade(t):
    """Return the console-log checks (everything except the shm frame)."""
    return {
        "fbmap": "FBMAP_RC=0" in t and "fbmap: PASS (refused)" in t,
        "fbtest": "fbtest: PASS" in t and "FBTEST_RC=0" in t,
        "shell_survived": "Linux overtos" in t and bool(re.search(r"^DONE_MARK\r?$", t, re.M)),
        "no_kernel_fault": not re.search(r"HardFault|up_assert|PANIC|panic|Assertion|MPU FAULT|FATAL",
                                         t),
    }


def main(ws, log):
    repo = os.path.dirname(os.path.abspath(__file__)).rsplit("/tests/", 1)[0]
    with open(SHM, "wb") as f:  # as qemu-run.sh does for the dashboard; qemu_fb.c needs it at boot
        f.truncate(1 << 20)
    cmd = [os.path.join(repo, "boards/qemu-mps2-an500/qemu-run.sh"),
           os.path.join(ws, "images/firmware.elf"),
           "--headless", "--no-gdb", "--timeout", str(DEADLINE - 10)]
    out = open(log, "wb")
    p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=out, stderr=subprocess.STDOUT,
                         start_new_session=True)
    t0 = time.monotonic()

    def text():
        with open(log, "rb") as f:
            return f.read().decode("latin-1", "replace")

    def wait_for(pattern, after=0):
        rx = re.compile(pattern)
        while time.monotonic() - t0 < DEADLINE and p.poll() is None:
            m = rx.search(text(), after)
            if m:
                return m.end()
            time.sleep(0.2)
        return None

    # root has a password: login asks for the name, then the password.
    steps = [(r"login: ", "root\n"), (r"[Pp]assword: ", "root\n"),
             (r"# ", "kstress fbmap; echo FBMAP_RC=$?\n"),
             (r"FBMAP_RC=\d+", "fbtest; echo FBTEST_RC=$?\n"),
             (r"FBTEST_RC=\d+", "sleep 1; uname -a; echo DONE_MARK; poweroff\n")]
    pos = 0
    for pattern, reply in steps:
        pos = wait_for(pattern, pos)
        if pos is None:
            break
        try:
            p.stdin.write(reply.encode())
            p.stdin.flush()
        except BrokenPipeError:
            pass
    try:
        p.wait(timeout=max(1, DEADLINE - (time.monotonic() - t0)))
    except subprocess.TimeoutExpired:
        os.killpg(p.pid, signal.SIGKILL)
        p.wait()
    out.close()

    frame = open(SHM, "rb").read()
    os.unlink(SHM)
    magic, w, h = struct.unpack_from("<IHH", frame)
    row = 16 + (h // 2) * w * 2
    mark = struct.pack("<16H", *range(0xA000, 0xA010))
    res = grade(text())
    res["present"] = magic == 0x42465854 and frame[row:row + 32] == mark
    print(" ".join(f"{k}={v}" for k, v in res.items()), f"wall={time.monotonic() - t0:.0f}s")
    ok = all(res.values())
    print("RESULT:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1], sys.argv[2]))
