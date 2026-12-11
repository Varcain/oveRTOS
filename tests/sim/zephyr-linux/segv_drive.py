#!/usr/bin/env python3
# Negative MPU-isolation test for the Zephyr Linux personality (QEMU mps2-an521, Cortex-M33).
#
# Boots the firmware, logs in, and runs /usr/bin/segv — a tiny UNPRIVILEGED Linux program that
# deliberately writes to kernel SRAM (0x20000000), outside its K_USER MPU domain. The MPU raises a
# fatal fault; Zephyr's default k_sys_fatal_error_handler HALTS the whole system, so the personality
# OVERRIDES it (modules/lxp/ports/zephyr/lxp_zephyr_port.c): a faulting program is marked killed
# (exit 139), and the coordinator reaps it. The program dies like a default-action SIGSEGV and the
# shell survives, matching the FreeRTOS/NuttX MemManage containment. Broken containment would instead
# hang the system (no SEGV_RC, QEMU runs to timeout) or let the store return (segv prints "FAILED").
#
# Same shell-pipeline shape as the freertos/nuttx segv_drive.py (piped keystrokes, output redirected
# to a file, parsed afterward — the Cortex-M MPU emulation is timing-fragile and dislikes host-side
# readers). NOTE the FULL board name for the workspace: this drive and the DSP note below target
# the AN521 and `qemu.zephyr` prefix-matches the an500, so the build is
# qemu-mps2-an521.zephyr.linux_interop_minimal.
# The AN500 targets set OVE_WORKSPACE_DIR, so ove run uses that workspace instead.
# --headless keeps an AN500 dashboard build on stdio; the AN521 runner ignores it.
#
# mpufault periph (a precise BusFault on the SCB, AN500 only: on the AN521 the read halts the
# system, tracked separately) and mpufault nxexec (an instruction fetch from data) follow. Each
# guest-exit line must name the right address: MMFAR for segv, BFAR for periph, none for nxexec,
# which runs while the earlier faults' addresses are still in those registers.
#
# A SQLite statement then runs ARMv7E-M DSP code (SMLABB): QEMU models the AN521 CPU0 without the
# DSP extension, which the shared guest needs, so qemu-run.sh must enable it for this to pass.
#
# Usage: segv_drive.py [logfile]
import subprocess, sys, re, os

log = sys.argv[1] if len(sys.argv) > 1 else "/tmp/zephyr_segv_drive.log"
config = os.path.join(os.environ.get("OVE_WORKSPACE_DIR", "."), ".config")
an500 = "CONFIG_OVE_BOARD_QEMU_MPS2_AN500=y" in open(config).read()

# Two 'root' lines: the account has a password
# (BR2_TARGET_GENERIC_ROOT_PASSWD), so login prompts for name and password.
# With only the first, the next command is eaten as the password.
seq = (r"printf 'root\n'; sleep 5; "
       r"printf 'root\n'; sleep 5; "
       r"printf 'segv; echo SEGV_RC=$?\n'; sleep 4; " +
       (r"printf 'mpufault periph; echo PERIPH_RC=$?\n'; sleep 4; " if an500 else "") +
       r"printf 'mpufault nxexec; echo NXEXEC_RC=$?\n'; sleep 4; "
       r"""printf '%s\n' "micropython -c 'import sqlite3; c=sqlite3.connect(\":memory:\"); """
       r"""c.execute(\"create table t(x)\")'; echo DSP_RC=\$?"; sleep 10; """
       r"printf 'uname -a\n'; sleep 3; "
       r"printf 'poweroff\n'; sleep 4")
cmd = f"( {seq} ) | QEMU_TIMEOUT=90 .venv/bin/ove run --headless > {log} 2>&1"

try:
    subprocess.run(["/bin/sh", "-c", cmd], timeout=140)
except subprocess.TimeoutExpired:
    subprocess.run(["pkill", "-9", "-f", "qemu-system-arm"])

text = open(log, "rb").read().decode("latin-1", "replace") if os.path.exists(log) else ""

ran        = "[segv] write kernel SRAM" in text        # the program started
contained  = "[segv] isolation FAILED" not in text     # the kernel-SRAM store did NOT return
killed     = "SEGV_RC=139" in text                      # killed by SIGSEGV (128 + 11)
shell_alive= "Linux overtos" in text                    # uname ran AFTER segv -> the shell survived
# The Zephyr kernel console (UART0) is routed to null by the runner, so a panic would NOT reach this
# stdio log — a hang instead shows up as shell_alive=False + no SEGV_RC (QEMU ran to timeout).
dsp_ok     = "DSP_RC=0" in text                         # guest DSP instructions executed
exits      = re.findall(r"\[lxp\] guest-exit [^\n]*comm=(\S+) [^\n]*address=(0x[0-9a-f]{8})", text)
periph     = [("mpufault", "0xe000ed00")] if an500 else []
addr_ok    = exits == [("segv", "0x20000000"), *periph, ("mpufault", "0x00000000")]
no_kfault  = not re.search(r"MPU FAULT|FATAL|K_ERR|Halting system|>>> ZEPHYR", text)

print(f"ran={ran} contained={contained} killed(139)={killed} "
      f"shell_survived={shell_alive} dsp_ok={dsp_ok} no_kernel_fault={no_kfault}")
print(f"fault addresses: {exits} ok={addr_ok}")
ok = ran and contained and killed and shell_alive and dsp_ok and no_kfault and addr_ok
print("RESULT:", "PASS" if ok else "FAIL")
sys.exit(0 if ok else 1)
