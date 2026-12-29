#!/usr/bin/env python3
# Kernel-hardening regression for the Zephyr Linux personality (QEMU mps2-an521, Cortex-M33). Workspace = the FULL board name qemu-mps2-an521.zephyr.linux_interop_minimal.
#
# Runs /usr/bin/kstress, which attacks the KERNEL through paths the MPU isolation does not cover:
#   ptr - feeds write() a kernel / device / unmapped pointer; the syscall layer's access_ok must
#         reject each (-EFAULT) so the PRIVILEGED handler never dereferences it. Prints "ptr: PASS".
#         An unhardened kernel crashes here (the privileged deref of an unmapped pointer faults).
#   udf - executes an undefined instruction (UsageFault); the fault handler must CONTAIN it (exit
#         139), not escalate to a HardFault / panic. A MemManage-only handler crashes here.
# The shell must survive both and poweroff cleanly. Same shell-pipeline shape as segv_drive.py (the
# Cortex-M MPU emulation is timing-fragile — no host-side pty/reader). Run from the repo root with the
# active workspace = this engine's linux_interop_minimal build (ove run uses it).
# The AN500 targets set OVE_WORKSPACE_DIR, so ove run uses that workspace instead.
# --headless keeps an AN500 dashboard build on stdio; the AN521 runner ignores it.
#
# Usage: kstress_drive.py [logfile]
import os
import re
import sys
import tempfile

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
_CLI_DIR = os.path.join(REPO, "config", "ove-cli")
if _CLI_DIR not in sys.path:
    sys.path.insert(0, _CLI_DIR)
from ove.utils import run_owned_process  # noqa: E402

# Two 'root' lines: the account has a password
# (BR2_TARGET_GENERIC_ROOT_PASSWD), so login prompts for name and password.
# With only the first, the next command is eaten as the password.
seq = (r"printf 'root\n'; sleep 5; "
       r"printf 'root\n'; sleep 5; "
       r"printf 'kstress ptr; echo KRC=$?\n'; sleep 5; "
       r"printf 'kstress str; echo SRC=$?\n'; sleep 4; "
       r"printf 'kstress udf; echo URC=$?\n'; sleep 5; "
       r"printf 'kstress div0; echo DRC=$?\n'; sleep 4; "
       r"printf 'kstress rsrc; echo RRC=$?\n'; sleep 4; "
       r"printf 'kstress elf; echo ERC=$?\n'; sleep 4; "
       r"printf 'uname -a\n'; sleep 3; "
       r"printf 'poweroff\n'; sleep 4")
cmd = f"( {seq} ) | QEMU_TIMEOUT=150 .venv/bin/ove run --headless"

log = None
run_rc = None
try:
    with (open(sys.argv[1], "wb") if len(sys.argv) > 1 else
          tempfile.NamedTemporaryFile(mode="wb", prefix="kstress_drive_zephyr_",
                                      suffix=".log", delete=False)) as log_fh:
        log = log_fh.name
        run_rc = run_owned_process(
            ["/bin/sh", "-c", cmd],
            env=dict(os.environ),
            timeout=210,
            stdout=log_fh,
            cwd=REPO,
        )
except OSError as exc:
    print(f"kstress launch failed: {exc}", file=sys.stderr)

text = ""
if log and os.path.exists(log):
    try:
        with open(log, "rb") as fh:
            text = fh.read().decode("latin-1", "replace")
    except OSError as exc:
        print(f"kstress log read failed: {exc}", file=sys.stderr)

run_ok      = run_rc == 0
ptr_ok      = "[kstress] ptr: PASS" in text and "KRC=0" in text  # every bad pointer -> EFAULT
str_ok      = "[kstress] str: PASS" in text and "SRC=0" in text  # unterminated path -> EFAULT
udf_ran     = "[kstress] udf: executing an undefined instruction" in text
udf_ok      = "URC=139" in text and "[kstress] udf: NOT CONTAINED" not in text  # UsageFault contained
div0_ok     = ("DRC=0" in text or "DRC=139" in text)             # trapped(139) OR benign(0): either policy
rsrc_ok     = "[kstress] rsrc: PASS" in text and "RRC=0" in text # fd table exhausted -> EMFILE, no OOB
# A refused exec returns ENOEXEC to its caller; ERC=127 would mean it tore the caller down.
elf_ok      = "[kstress] elf: PASS" in text and "ERC=0" in text
shell_alive = "Linux overtos" in text                            # uname ran after all -> survived
# Kernel-console panic markers differ per engine (Zephyr's go to a null UART); shell_alive + the RCs
# are the definitive signal — a crash shows as shell_alive=False + missing RCs (QEMU timed out).
no_kfault   = not re.search(r"HardFault|up_assert|PANIC|panic|Assertion|MPU FAULT|FATAL", text)

print(f"rc={run_rc} timed_out={run_rc == 124} "
      f"ptr={ptr_ok} str={str_ok} udf={udf_ran and udf_ok} div0={div0_ok} "
      f"rsrc={rsrc_ok} elf={elf_ok} shell_survived={shell_alive} no_kernel_fault={no_kfault}")
ok = (run_ok and ptr_ok and str_ok and udf_ran and udf_ok and div0_ok and rsrc_ok and elf_ok
      and shell_alive and no_kfault)
print("RESULT:", "PASS" if ok else "FAIL")
sys.exit(0 if ok else 1)
