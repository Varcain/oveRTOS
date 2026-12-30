# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later
"""Run from the repo root with the Zig compiler as the sole argument."""
import os
import resource
import signal
import subprocess
import sys
from pathlib import Path

here = Path("tests/thread_teardown")
os.environ["ZIG_GLOBAL_CACHE_DIR"] = "output/tests/thread_teardown/cache"
os.environ["ZIG_LOCAL_CACHE_DIR"] = "output/tests/thread_teardown/local"
resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
failures = 0


def build(*args):
    subprocess.run(args, check=True, timeout=120)


def check(binary, case, fault, trace, status):
    global failures
    env = dict(os.environ)
    env.pop("SELF", None)
    env.pop("FAIL", None)
    env.pop("REFUSE", None)
    env.pop("SLOT", None)
    env.pop("DETACH", None)
    if case.startswith("slot"):
        env["SLOT"] = "1"
    if case.endswith("detach"):
        env["DETACH"] = "1"
    if fault:
        env[fault] = "1"
    result = subprocess.run([binary, case], env=env, capture_output=True, text=True, timeout=5)
    print(binary, case, fault, result.returncode, repr(result.stderr), flush=True)
    if result.returncode != status or result.stderr.strip() != trace:
        failures += 1


for mode in ("heap", "zero"):
    out = Path("output/tests/thread_teardown") / mode
    zero = mode == "zero"
    build("cmake", "-S", "tests/rust/stub_cmake", "-B", out,
          "-DOVE_STUB_ZERO_HEAP=" + ("ON" if zero else "OFF"))
    build("cmake", "--build", out, "--target", "storage_sizes")
    sizes = (out / "ove_storage_sizes.env").read_text().splitlines()
    (out / "zig_storage_sizes.h").write_text("".join(
        "#define OVE_" + line.replace("=", " ", 1) + "\n" for line in sizes if "=" in line))
    includes = ["-I" + str(out), "-Iinclude", "-Itests", "-Itests/host/posix/include"]
    if zero:
        includes.append("-DCONFIG_OVE_ZERO_HEAP=1")
    spy = out / "spy.o"
    build("gcc", *includes, "-c", here / "spy.c", "-o", spy)
    for opt in ("Debug", "ReleaseFast"):
        cpp = out / ("cpp" + opt)
        zig = out / ("zig" + opt)
        flags = [] if opt == "Debug" else ["-O2", "-DNDEBUG"]
        build("g++", "-std=c++23", *flags, *includes, "-Ibindings/cpp",
              here / "main.cpp", spy, "-o", cpp)
        build(sys.argv[1], "build-exe", "-target", "native-native-gnu", "-O" + opt,
              "--dep", "ove", "-Mroot=" + str(here / "main.zig"),
              "-Move=bindings/zig/ove/src/root.zig", *includes, spy, "-lc", "-femit-bin=" + str(zig))
        for binary, case, trace in [(cpp, "join", "join0"), (cpp, "drop", "stop0 join0"),
                                    (zig, "drop", "stop0 join0"), (zig, "slot", "stop0 join0"),
                                    (cpp, "move", "stop0 join0")]:
            if case == "move" and zero:
                continue
            fatal = 42 if binary == zig else -signal.SIGABRT
            check(binary, case, "", trace + (" stop1 join1" if case == "move" else ""), 0)
            check(binary, case, "FAIL", trace, fatal)
            check(binary, case, "SELF", "", fatal)
        if not zero:
            check(cpp, "capture", "", "stop0 join0", 0)
            check(cpp, "capture", "REFUSE", "", 0)
        check(zig, "detach", "", "", 0)
        check(zig, "slot-detach", "", "", 42)

sys.exit(bool(failures))
