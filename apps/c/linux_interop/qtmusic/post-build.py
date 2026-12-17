#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later

import os
import shutil
import subprocess
import sys
from pathlib import Path

target = Path(sys.argv[1])
player = target / "usr/bin/qtmusic"
if player.exists():
    # Buildroot may rerun this hook with either a fresh ELF or our launcher.
    with player.open("rb") as f:
        if f.read(4) == b"\x7fELF":
            (target / "usr/libexec").mkdir(exist_ok=True)
            player.replace(target / "usr/libexec/qtmusic")
    shutil.copy(Path(__file__).with_name("qtmusic"), player)

library = target / "usr/lib/micropython"
if library.is_dir():
    compiler, = Path(os.environ["BUILD_DIR"]).glob("micropython-*/mpy-cross/build/mpy-cross")
    for source in library.rglob("*.py"):
        data = source.read_bytes()
        bytecode = source.with_suffix(".mpy")
        if source.name == "__main__.py" or data.startswith(b"#!") or b"__main__" in data:
            bytecode.unlink(missing_ok=True)
            continue
        subprocess.run([compiler, "-msmall-int-bits=31", "-s", "/" + str(source.relative_to(target)),
                        "-o", bytecode, source], check=True)
        if bytecode.stat().st_size < len(data):
            source.unlink()
        else:
            bytecode.unlink()
