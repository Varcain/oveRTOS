# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Manual STM32F746 hardware tests."""

import logging
import os
import re
import shutil
import subprocess
import time

from .common import (
    TestResults,
    _parse_cmocka,
)
from .rtos_sim import (
    _build_renode_stm32f746,
    _build_renode_stm32f746_nuttx,
    _build_renode_stm32f746_zephyr,
)

logger = logging.getLogger("ove")


# ── Hardware-in-the-loop targets (manual-only) ────────────────────────
#
# These reuse the Renode build helpers with board options, flash a
# real STM32F746G-Discovery board, then read CMocka output back over
# USART1 (the on-board ST-Link VCP).  They are intentionally NOT in any
# group list (SIM_TESTS / QEMU_TESTS / RENODE_TESTS) so `make test-all`
# and the GitHub Actions CI never touch them.  Run them manually with
# the env var pointing at your board:
#
#     OVE_HW_SERIAL_PORT=/dev/ttyACM0 make test-hw-stm32f746-freertos
#
# The serial-port path is the only required knob.  An optional
# OVE_HW_TIMEOUT (seconds) bounds the wall-clock read window per run;
# default 120, plenty for the largest variant.

def _run_hw_stm32f746(ove_dir, output_dir, *, label, elf):
    """Flash a pre-built ELF onto the STM32F746G-Discovery via OpenOCD,
    then capture USART1 output via pyserial and parse the CMocka
    summary.  Returns a `TestResults`.

    Reads `OVE_HW_SERIAL_PORT` (required) and `OVE_HW_TIMEOUT`
    (optional, seconds, default 120) from the environment.

    Reuses the OpenOCD invocation pattern from
    boards/stm32f746g-discovery/freertos/flash.sh — `openocd` is taken
    from PATH (system-installed; matches what flash.sh assumes).
    """
    serial_port = os.environ.get("OVE_HW_SERIAL_PORT")
    if not serial_port:
        logger.error(
            f"{label}: OVE_HW_SERIAL_PORT is not set — point it at the "
            f"board's USART1 VCP, e.g. OVE_HW_SERIAL_PORT=/dev/ttyACM0")
        return TestResults(suite=label, passed=0, failed=1,
                           failed_names=["<OVE_HW_SERIAL_PORT unset>"])

    try:
        import serial as pyserial
    except ImportError:
        logger.error(
            f"{label}: pyserial not installed in the venv.  Run "
            f"'pip install pyserial>=3.5' (or 'ove doctor' to see other "
            f"missing HW deps).")
        return TestResults(suite=label, passed=0, failed=1,
                           failed_names=["<pyserial missing>"])

    openocd = shutil.which("openocd")
    if openocd is None:
        logger.error(
            f"{label}: openocd not found on PATH.  Install via your "
            f"package manager (e.g. 'apt install openocd').")
        return TestResults(suite=label, passed=0, failed=1,
                           failed_names=["<openocd missing>"])

    def run_openocd(action, command):
        cmd = [openocd, "-f", "board/stm32f7discovery.cfg", "-c", command]
        try:
            subprocess.run(cmd, check=True, timeout=120, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, text=True)
        except subprocess.CalledProcessError as e:
            logger.error(f"{label}: OpenOCD {action} failed (exit {e.returncode})")
            if e.stdout:
                print(e.stdout, end="")
            return TestResults(suite=label, failed=1,
                               failed_names=[f"<openocd {action} failed>"])
        except subprocess.TimeoutExpired:
            logger.error(f"{label}: OpenOCD {action} timed out")
            return TestResults(suite=label, failed=1, failed_names=["<openocd timeout>"])
        except OSError as e:
            logger.error(f"{label}: OpenOCD {action} failed: {e}")
            return TestResults(suite=label, failed=1,
                               failed_names=[f"<openocd {action} failed>"])

    try:
        ser = pyserial.Serial(serial_port, 115200, timeout=1)
    except (pyserial.SerialException, OSError) as e:
        logger.error(f"{label}: failed to open {serial_port}: {e}")
        return TestResults(suite=label, passed=0, failed=1,
                           failed_names=[f"<serial open: {e}>"])

    try:
        logger.info(f"{label}: flashing {os.path.basename(elf)} via OpenOCD")
        error = run_openocd("flash", f"program {elf} verify exit")
        if error:
            return error

        # The old image can print until programming halts the CPU. Drain
        # while halted, allowing in-flight ST-LINK USB bytes to arrive.
        # Keep listening from reset onwards, including watchdog reboots.
        ser.reset_input_buffer()
        time.sleep(0.15)
        ser.reset_input_buffer()
        error = run_openocd("reset", "init; reset run; shutdown")
        if error:
            return error

        timeout_s = int(os.environ.get("OVE_HW_TIMEOUT", "120"))
        logger.info(f"{label}: reading {serial_port} @ 115200 "
                    f"(up to {timeout_s}s)")

        deadline = time.monotonic() + timeout_s
        captured = []
        summary_re = re.compile(r"=== Summary: (\d+) test group\(s\) had failures ===\r?\n")
        seen_frame = False
        summary = None
        while time.monotonic() < deadline:
            line = ser.readline()
            if not line:
                continue
            text = line.decode("utf-8", errors="replace")
            print(text, end="")
            captured.append(text)
            if text.startswith("[==========]"):
                seen_frame = True
            if seen_frame:
                summary = summary_re.fullmatch(text)
                if summary:
                    break
    except (pyserial.SerialException, OSError) as e:
        logger.error(f"{label}: serial capture failed: {e}")
        return TestResults(suite=label, failed=1, failed_names=[f"<serial capture: {e}>"])
    finally:
        ser.close()

    parsed = _parse_cmocka("".join(captured))
    parsed.suite = label
    if summary is None:
        logger.error(f"{label}: serial read timed out after {timeout_s}s")
        parsed.failed = max(parsed.failed, 1)
        parsed.failed_names.append("<hw serial timeout>")
        return parsed

    # Group setup and teardown errors can be absent from CMocka totals.
    parsed.failed = max(parsed.failed, int(summary.group(1)))
    if parsed.passed == 0 and parsed.failed == 0:
        parsed.failed = 1
        parsed.failed_names.append("<no cmocka output>")
    return parsed


def test_hw_stm32f746_freertos(ove_dir, output_dir):
    """Flash + run the STM32F746 FreeRTOS heap firmware on real hardware."""
    elf = _build_renode_stm32f746(ove_dir, output_dir,
        label="hw-stm32f746-freertos",
        extra_cmake=["-DOVE_HW=ON"])
    return _run_hw_stm32f746(ove_dir, output_dir,
                             label="hw-stm32f746-freertos", elf=elf)


def test_hw_stm32f746_freertos_zeroheap(ove_dir, output_dir):
    """Flash + run the STM32F746 FreeRTOS zero-heap firmware on hardware."""
    elf = _build_renode_stm32f746(ove_dir, output_dir,
        label="hw-stm32f746-freertos-zeroheap", zero_heap=True,
        extra_cmake=["-DOVE_HW=ON"])
    return _run_hw_stm32f746(ove_dir, output_dir,
                             label="hw-stm32f746-freertos-zeroheap", elf=elf)


def test_hw_stm32f746_zephyr(ove_dir, output_dir):
    """Flash + run the STM32F746 Zephyr heap firmware on real hardware."""
    elf = _build_renode_stm32f746_zephyr(ove_dir, output_dir,
        label="hw-stm32f746-zephyr",
        extra_cmake=["-DOVE_HW=ON"])
    return _run_hw_stm32f746(ove_dir, output_dir,
                             label="hw-stm32f746-zephyr", elf=elf)


def test_hw_stm32f746_zephyr_zeroheap(ove_dir, output_dir):
    """Flash + run the STM32F746 Zephyr zero-heap firmware on hardware."""
    elf = _build_renode_stm32f746_zephyr(ove_dir, output_dir,
        label="hw-stm32f746-zephyr-zeroheap", zero_heap=True,
        extra_cmake=["-DOVE_HW=ON"])
    return _run_hw_stm32f746(ove_dir, output_dir,
                             label="hw-stm32f746-zephyr-zeroheap", elf=elf)


def test_hw_stm32f746_nuttx(ove_dir, output_dir):
    """Flash + run the STM32F746 NuttX heap firmware on real hardware."""
    elf = _build_renode_stm32f746_nuttx(ove_dir, output_dir,
        label="hw-stm32f746-nuttx", hw=True)
    return _run_hw_stm32f746(ove_dir, output_dir,
                             label="hw-stm32f746-nuttx", elf=elf)


def test_hw_stm32f746_nuttx_zeroheap(ove_dir, output_dir):
    """Flash + run the STM32F746 NuttX zero-heap firmware on hardware."""
    elf = _build_renode_stm32f746_nuttx(ove_dir, output_dir,
        label="hw-stm32f746-nuttx-zeroheap", zero_heap=True, hw=True)
    return _run_hw_stm32f746(ove_dir, output_dir,
                             label="hw-stm32f746-nuttx-zeroheap", elf=elf)
