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
# These flash a real STM32F746G-Discovery board with the same firmware
# the matching Renode target builds, then read CMocka output back over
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

    # Open the serial port BEFORE flashing.  OpenOCD's `reset exit`
    # releases the CPU; if pyserial isn't already listening we miss the
    # first lines (early test summary frames have been observed within
    # ~20 ms of release on this board).
    try:
        ser = pyserial.Serial(serial_port, 115200, timeout=1)
    except (pyserial.SerialException, OSError) as e:
        logger.error(f"{label}: failed to open {serial_port}: {e}")
        return TestResults(suite=label, passed=0, failed=1,
                           failed_names=[f"<serial open: {e}>"])

    try:
        # Drain BEFORE flashing.  Two passes: the first clears bytes
        # already in the kernel's tty buffer, then we sleep ~150 ms so
        # any in-flight bytes still queued in the ST-LINK USB pipeline
        # land in the kernel buffer, then we drain again.  Without the
        # second pass, leftover bytes from the previous firmware's
        # post-summary tail (especially on Zephyr/NuttX, which boot
        # fast and start printing again) get mixed into the parsed
        # output and double-count CMocka frames (we saw +11 phantom
        # tests on FreeRTOS heap with single-pass drain).
        #
        # Drain only happens pre-flash — once OpenOCD halts the CPU
        # for programming, the prior firmware can't emit anything new,
        # so the buffer stays clean through the reset.  After OpenOCD
        # exits we read straight away to catch the new firmware's
        # boot output from the very first byte.
        ser.reset_input_buffer()
        time.sleep(0.15)
        ser.reset_input_buffer()

        logger.info(f"{label}: flashing {os.path.basename(elf)} via OpenOCD")
        flash_cmd = [openocd,
                     "-f", "board/stm32f7discovery.cfg",
                     "-c", f"program {elf} verify reset exit"]
        try:
            subprocess.run(flash_cmd, check=True, timeout=120,
                           stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, text=True)
        except subprocess.CalledProcessError as e:
            logger.error(f"{label}: OpenOCD failed (exit {e.returncode})")
            if e.stdout:
                print(e.stdout, end="")
            return TestResults(suite=label, passed=0, failed=1,
                               failed_names=["<openocd flash failed>"])
        except subprocess.TimeoutExpired:
            logger.error(f"{label}: OpenOCD timed out")
            return TestResults(suite=label, passed=0, failed=1,
                               failed_names=["<openocd timeout>"])

        timeout_s = int(os.environ.get("OVE_HW_TIMEOUT", "120"))
        logger.info(f"{label}: reading {serial_port} @ 115200 "
                    f"(up to {timeout_s}s)")

        # Read line-by-line; mirror to stdout for live progress.  Stop
        # when the firmware emits the CMocka end-of-run sentinel — same
        # line _parse_cmocka uses to compute pass/fail tallies.
        deadline = time.monotonic() + timeout_s
        captured = []
        summary_re = re.compile(r"^=== Summary: \d+ test group\(s\)")
        seen_frame = False
        while time.monotonic() < deadline:
            line = ser.readline()
            if not line:
                continue
            try:
                text = line.decode("utf-8", errors="replace")
            except Exception:
                text = repr(line)
            print(text, end="")
            captured.append(text)
            if "[==========]" in text:
                seen_frame = True
            if seen_frame and summary_re.match(text):
                break
        else:
            logger.error(f"{label}: serial read timed out after {timeout_s}s")
            output = "".join(captured)
            parsed = _parse_cmocka(output)
            parsed.suite = label
            if parsed.failed == 0:
                parsed.failed = 1
                parsed.failed_names.append("<hw serial timeout>")
            return parsed

        output = "".join(captured)
    finally:
        ser.close()

    parsed = _parse_cmocka(output)
    parsed.suite = label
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
