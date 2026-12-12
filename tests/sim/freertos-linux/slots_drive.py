#!/usr/bin/env python3
# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.
#
# Guest slot classes on the AN500 Linux personality (FreeRTOS, NuttX or Zephyr),
# built with CONFIG_OVE_LINUX_GUEST_SLOTS="1x2M 7x512K". Asserts that:
#
#   - the default soft data limit is 512 KiB and the layout has 8 regions
#     with a 2 MiB largest pool
#   - a 1 MiB dd fails in a default slot, with one `[lxp] alloc-fail` line,
#     and works under `ulimit -d 2048`
#   - while a big-limit program holds the big slot, a second big-limit exec or
#     vfork fails with one `[lxp] no-slot` line and no fallback to a small slot,
#     and small programs still run
#   - `xregion pool` faults exactly at the end of its own pool (512 KiB small,
#     2 MiB big), inside the pool window: the MPU grants each slot its own
#     pool size, no more and no less, and the fault hits a neighbour pool
#   - init, inetd and the shell survive, and the kernel never faults
#
# Needs a rootfs whose xregion has the pool mode. Runs session_drive.py.
#
# Usage: slots_drive.py <firmware.elf> <outdir>
import os
import re
import subprocess
import sys

# Every engine starts the AN500 pools at the guest pool base: 1x2M + 7x512K.
POOL_BASE, POOL_END = 0x61000000, 0x61580000
SMALL, BIG = 0x80000, 0x200000
DD = "dd if=/dev/zero of=/dev/null bs=1M count=1"
TINY = "dd if=/dev/null of=/dev/null"  # a real exec that needs almost no memory
BIG_EXEC = "ulimit -d 2048; exec"
ALLOC_FAIL = r"\[lxp\] alloc-fail pid=\d+ comm=dd len=1048576 pool=524288 used=\d+"
NO_SLOT = r"\[lxp\] no-slot pid=\d+ comm=\S+ pool=2097152"

elf, outdir = sys.argv[1], sys.argv[2]
steps = [
    "cmd:ulimit -d; cat /proc/lxp_resources",
    "cmd:ps; echo PS_BEFORE",
    f"cmd:{DD}; echo RC_dd_small=$?",
    f"cmd:({BIG_EXEC} {DD}); echo RC_dd_big=$?",
    f"cmd:({BIG_EXEC} sleep 60) &",
    f"cmd:({BIG_EXEC} {TINY}); echo RC_big_held=$?",
    f"cmd:{TINY}; echo RC_small_held=$?",
    f"cmd:(ulimit -d 2048; {TINY}); echo RC_big_vfork=$?",
    "cmd:kill $!; wait",
    # A small sleeper takes the small pool that ends on a 2 MiB boundary, where
    # a 2 MiB over-grant would end too; the walk then lands in the next one.
    "cmd:sleep 60 &",
    "cmd:xregion pool; echo RC_xp_small=$?",
    f"cmd:({BIG_EXEC} xregion pool); echo RC_xp_big=$?",
    "cmd:ps; echo PS_AFTER",
    "cmd:uname -a",
]
here = os.path.dirname(os.path.abspath(__file__))
os.makedirs(outdir, exist_ok=True)
env = dict(os.environ, QEMU_TIMEOUT=os.environ.get("QEMU_TIMEOUT", "300"))
try:
    run = subprocess.run([sys.executable, os.path.join(here, "session_drive.py"), elf, outdir,
                          *steps], capture_output=True, text=True, env=env, timeout=420)
    out = run.stdout + run.stderr
except subprocess.TimeoutExpired as exc:
    out = f"session_drive.py timed out: {exc}"
with open(os.path.join(outdir, "drive.log"), "w") as f:
    f.write(out)
failures = []


def want(ok, message):
    if not ok:
        failures.append(message)


def step(tag):
    """(output, exit status) of the step that echoes RC_<tag>."""
    m = re.search(rf"^> cmd:[^\n]*RC_{tag}=\$\?\n(.*?)^RC_{tag}=(\d+)", out, re.M | re.S)
    return (m.group(1), int(m.group(2))) if m else ("", None)


m = re.search(r"^FAILED: .*", out, re.M)
want(not m, f"session_drive.py {m and m.group(0)}")
m = re.search(r"> cmd:ulimit -d.*?\n(\S+)", out)
want(m and m.group(1) == "512", f"ulimit -d is {m and m.group(1)}, want 512")
for field, value in (("regions_total", 8), ("dynamic_pool_bytes", 2097152)):
    m = re.search(rf"^{field} (\d+)", out, re.M)
    want(m and int(m.group(1)) == value, f"{field} is {m and m.group(1)}, want {value}")
text, rc = step("dd_small")
want(rc and "out of memory" in text, f"1 MiB dd in a default slot: exit {rc}, {text!r}")
text, rc = step("dd_big")
want(rc == 0, f"1 MiB dd under ulimit -d 2048: exit {rc}, {text!r}, want 0")
text, rc = step("big_held")
# hush reports the PATH search's last errno, not ENOMEM; dd itself exists (it ran above).
want(rc and "can't execute" in text, f"big exec with the big slot held: exit {rc}, {text!r}")
text, rc = step("small_held")
want(rc == 0, f"small exec with the big slot held: exit {rc}, {text!r}, want 0")
text, rc = step("big_vfork")
want("vfork" in text, f"big vfork with the big slot held: exit {rc}, {text!r}")
# Each step prints exactly the expected [lxp] memory line, or none.
for tag, pattern in (("dd_small", ALLOC_FAIL), ("dd_big", None), ("big_held", NO_SLOT),
                     ("small_held", None), ("big_vfork", NO_SLOT)):
    found = re.findall(r"\[lxp\] (?:alloc-fail|no-slot) [^\r\n]*", step(tag)[0])
    ok = len(found) == 1 and re.fullmatch(pattern, found[0]) if pattern else not found
    want(ok, f"{tag}: [lxp] lines {found}, want {pattern or 'none'}")
found = re.findall(r"\[lxp\] (?:alloc-fail|no-slot) ", out)
want(len(found) == 3, f"{len(found)} [lxp] alloc-fail/no-slot lines in the run, want 3")

for tag, size in (("small", SMALL), ("big", BIG)):
    text, rc = step(f"xp_{tag}")
    start = re.search(r"\[xregion\] pool walk from 0x([0-9a-f]{8})", text)
    if not start:
        old = "[xregion] write sibling" in text
        want(False, f"xregion pool ({tag}): no walk marker"
             + (": the rootfs predates xregion's pool mode" if old else f" (exit {rc})"))
        continue
    want(rc == 139, f"xregion pool ({tag}): exit {rc}, want 139")
    m = re.search(r"\[lxp\] guest-exit [^\n]*comm=xregion [^\n]*reason=memory-fault "
                  r"signal=11 [^\n]*address=0x([0-9a-f]{8})", text)
    address, p = int(m.group(1), 16) if m else None, int(start.group(1), 16)
    pool_end = (p & ~(size - 1)) + size
    want(tag == "big" or pool_end % BIG, f"small pool end {pool_end:#x} cannot show an over-grant")
    want(address == pool_end, f"xregion pool ({tag}): memory fault at {address and hex(address)}, "
         f"want its own pool end {pool_end:#x} (walk from {p:#x})")
    # A neighbour pool, not a program row; the big pool is first, so it ends at pool 1.
    neighbour = address and POOL_BASE < address < POOL_END
    want(neighbour and (tag == "small" or address == POOL_BASE + BIG),
         f"xregion pool ({tag}): fault at {address and hex(address)}, want a neighbour pool "
         f"inside {POOL_BASE:#x}-{POOL_END:#x} ({POOL_BASE + BIG:#x} for the big pool)")


def pids(marker):
    """{command: pid} from the ps output just before @p marker."""
    end = out.find(f"\n{marker}")
    ps = out[out.rfind("> cmd:", 0, end):end] if end >= 0 else ""
    rows = re.findall(r"^\s*(\d+)\s+\S+\s+\d+\s+\S+\s+(\S+)", ps, re.M)
    return {cmd: pid for pid, cmd in rows}


before, after = pids("PS_BEFORE"), pids("PS_AFTER")
want(after.get("busybox") == "1", f"init is not PID 1 after the faults: {after}")
want(before.get("inetd") and before.get("inetd") == after.get("inetd"),
     f"inetd pid {before.get('inetd')} before, {after.get('inetd')} after")
want("Linux overtos" in out, "the shell did not survive (no uname output)")
console = ""
for name in ("serial.log", "qemu.log"):
    if os.path.exists(os.path.join(outdir, name)):
        console += open(os.path.join(outdir, name), "rb").read().decode("latin-1")
# Kernel fault markers: FreeRTOS HardFault/Default_Handler, NuttX "PANIC!!!" and "panic",
# Zephyr "***** <kind> FAULT *****" and ">>> ZEPHYR FATAL ERROR".
want(not re.search(r"HardFault|Default_Handler|panic|PANIC|FAULT \*\*\*\*\*|FATAL", console),
     "the kernel faulted")

for failure in failures:
    print(f"  FAIL: {failure}")
print("RESULT:", "PASS" if not failures else "FAIL")
sys.exit(0 if not failures else 1)
