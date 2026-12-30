#!/usr/bin/env python3
# evdev touch input under the FreeRTOS Linux personality (QEMU mps2-an500).
#
# Runs /usr/bin/evread, which blocking-reads /dev/input/event0 and prints the
# single-touch coordinates the QEMU testpad injector produces — exercising the
# personality's evdev class, input feeder, and the park/retry + coordinator-kick
# path (a blocking read on an empty ring). Asserts a 16-byte input_event layout,
# several touch reports, and shell survival. Same piped-stdin shape as the other
# *_drive.py tests. Run from the repo root with the linux_interop workspace.
#
# Usage: evread_drive.py [logfile]
import os
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "config" / "ove-cli"))
from ove.testing.sim_driver import run_sim  # noqa: E402
sys.path.pop(0)

if os.path.exists("/dev/shm/ove-input"):
    print("Remove /dev/shm/ove-input before running evread (stop any running dashboard first).")
    sys.exit(1)

log = sys.argv[1] if len(sys.argv) > 1 else None

# Two 'root' lines: the account has a password
# (BR2_TARGET_GENERIC_ROOT_PASSWD), so login prompts for name and password.
# With only the first, the next command is eaten as the password.
seq = (r"printf 'root\n'; sleep 5; "
       r"printf 'root\n'; sleep 5; "
       r"printf 'evread; echo ERC=$?\n'; sleep 8; "
       r"printf 'uname -a\n'; sleep 3; "
       r"printf 'poweroff\n'; sleep 4")
text, _ = run_sim(log, qemu_timeout=120, timeout=170, seq=seq)

size_ok    = "evread: input_event size=16" in text          # kernel/uClibc layout agree
touches    = re.findall(r"evread: touch x=(\d+) y=(\d+) down=1", text)
touch_ok   = len(touches) >= 3                               # the injector fed a drag
done_ok    = bool(re.search(r"evread: DONE got=[1-9]", text)) and "ERC=0" in text
shell_ok   = "Linux overtos" in text
no_kfault  = not re.search(r"HardFault|up_assert|PANIC|panic|Assertion|MPU FAULT|FATAL", text)

print(f"size16={size_ok} touches={len(touches)} done={done_ok} "
      f"shell_survived={shell_ok} no_kernel_fault={no_kfault}")
ok = size_ok and touch_ok and done_ok and shell_ok and no_kfault
print("RESULT:", "PASS" if ok else "FAIL")
sys.exit(0 if ok else 1)
