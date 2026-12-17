#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later

import os
import shutil
import subprocess
import sys
from pathlib import Path

target = Path(sys.argv[1])

# LuaRocks wrappers reference the build host. The scripts use guest Lua.
for name in ("json2lua", "lua2json"):
    script = target / f"usr/share/lua/5.4/{name}.lua"
    command = target / "usr/bin" / name
    if script.is_file() and command.is_file() and not command.is_symlink():
        shutil.copyfile(script, command)
        command.chmod(0o755)

# The minimal init skips these scripts and hush cannot run wcurl.
for path in ("etc/init.d/rcK", "etc/init.d/S01seedrng", "usr/bin/wcurl"):
    (target / path).unlink(missing_ok=True)

# LXP already provides a writable root overlay.
inittab = target / "etc/inittab"
if inittab.is_file() and not inittab.is_symlink():
    lines = inittab.read_bytes().splitlines(keepends=True)
    remount = b"::sysinit:/bin/mount -o remount,rw /"
    inittab.write_bytes(b"".join(line for line in lines if line.rstrip(b"\r\n") != remount))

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
