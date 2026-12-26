# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later
"""Evaluate generated settings with CMake in script mode."""

import contextlib
import io
import subprocess
import tempfile
from pathlib import Path
from types import SimpleNamespace

from ove.configure.templates import generate_configs

ROOT = Path(__file__).resolve().parents[2]

SCRIPT = """
cmake_minimum_required(VERSION 3.14)
function(add_compile_definitions)
    message("definitions=${ARGV}")
endfunction()
function(add_link_options)
    message("links=${ARGV}")
endfunction()
function(add_custom_command)
    message("commands=${ARGV}")
endfunction()
function(add_custom_target)
    message("targets=${ARGV}")
endfunction()
include("${CMAKE_CURRENT_LIST_DIR}/ove_config.cmake")
get_cmake_property(vars VARIABLES)
list(REMOVE_DUPLICATES vars)
foreach(var IN LISTS vars)
    if(var MATCHES "^(OVE_|LXP_|CONFIG_OVE_)")
        message("${var}=${${var}}")
    endif()
endforeach()
"""


def evaluate(config, *cmake_args):
    with tempfile.TemporaryDirectory() as tmp:
        with contextlib.redirect_stdout(io.StringIO()):
            generate_configs(SimpleNamespace(config=config, gen_dir=tmp, ove_dir=str(ROOT),
                                             board_name=None, board_dir=None, toolchain_dir=None))
        # One marker per external source group keeps the tests independent of downloads.
        inventory = Path(tmp) / "cmake/lxp_sources.cmake"
        inventory.parent.mkdir()
        groups = "CORE COORDINATOR PORT_SUPPORT DEV BLOCK DEV_FB DEV_DMA2D DEV_INPUT NET NETFS PTY"
        inventory.write_text("".join(f"set(LXP_{g}_SOURCES {g})\n" for g in groups.split()))
        script = Path(tmp) / "test.cmake"
        script.write_text(SCRIPT)
        result = subprocess.run(["cmake", f"-DOVE_DIR={ROOT}", f"-DOVE_LXP_DIR={tmp}",
                                 *cmake_args, "-P", script],
                                capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(result.stderr)
        values = {"definitions": [], "links": [], "commands": [], "targets": []}
        for line in result.stderr.replace(str(ROOT) + "/", "").replace(tmp + "/", "lxp/").splitlines():
            key, _, value = line.partition("=")
            values.setdefault(key, []).extend(value.split(";"))
        return values
