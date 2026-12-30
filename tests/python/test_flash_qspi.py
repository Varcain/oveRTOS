# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Check F746 QSPI programming commands without a board."""

import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
FLASH = ROOT / "boards/stm32f746g-discovery/freertos/flash-qspi.sh"
LIMIT = 16 * 1024 * 1024

OPENOCD = """#!/bin/bash
set -eu
printf '%s\\n' "$@" >> commands
for arg in "$@"; do
    case "$arg" in
        "flash write_bank "*|"flash verify_bank "*)
            read -r flash action bank alias offset <<< "$arg"
            test -L "$alias"
            test "$(readlink "$alias")" = "$IMAGE"
            test "$alias" -ef "$IMAGE"
            ;;
    esac
done
"""


class FlashQspiTest(unittest.TestCase):
    def test_image_size(self):
        for size in (LIMIT - 1, LIMIT, LIMIT + 1):
            for linked in (False, True):
                with self.subTest(size=size, linked=linked), tempfile.TemporaryDirectory() as tmp:
                    self.check_image(Path(tmp).resolve(), size, linked)

    def check_image(self, work, size, linked):
        image = work / "root fs.cpio"
        with image.open("wb") as stream:
            stream.truncate(size)
        link = work / "staged.cpio"
        link.symlink_to(image.name)
        args = [link.name if linked else image.name]
        if size == LIMIT:
            args.insert(0, "firmware.elf")

        fake = work / "openocd"
        fake.write_text(OPENOCD)
        fake.chmod(0o755)
        result = subprocess.run(
            ["bash", FLASH, *args], cwd=work, capture_output=True, text=True,
            env={"PATH": os.environ["PATH"], "OPENOCD": str(fake), "IMAGE": str(image)},
        )
        log = work / "commands"
        if size > LIMIT:
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(f"rootfs too large for QSPI: {size} > {LIMIT}", result.stderr)
            self.assertFalse(log.exists())
            return

        self.assertEqual(result.returncode, 0, result.stderr)
        commands = [s for s in log.read_text().splitlines() if s.startswith("flash ")]
        alias = commands[2].split()[3]
        self.assertEqual(commands, [
            "flash probe 3",
            f"flash erase_address pad 0x90000000 {size}",
            f"flash write_bank 3 {alias} 0",
            f"flash verify_bank 3 {alias} 0",
        ])
