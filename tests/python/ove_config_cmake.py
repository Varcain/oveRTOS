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

SCRIPT = r"""
cmake_minimum_required(VERSION 3.14)
function(add_compile_definitions)
    file(APPEND "${OVE_OUT_FILE}" "definitions=${ARGV}\n")
endfunction()
function(add_link_options)
    file(APPEND "${OVE_OUT_FILE}" "links=${ARGV}\n")
endfunction()
function(add_custom_command)
    file(APPEND "${OVE_OUT_FILE}" "commands=${ARGV}\n")
endfunction()
function(add_custom_target)
    file(APPEND "${OVE_OUT_FILE}" "targets=${ARGV}\n")
endfunction()
include("${CMAKE_CURRENT_LIST_DIR}/ove_config.cmake")
get_cmake_property(vars VARIABLES)
list(REMOVE_DUPLICATES vars)
list(REMOVE_ITEM vars OVE_OUT_FILE)
foreach(var IN LISTS vars)
    if(var MATCHES "^(OVE_|LXP_|CONFIG_OVE_)")
        file(APPEND "${OVE_OUT_FILE}" "${var}=${${var}}\n")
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
        output = Path(tmp) / "values.txt"
        result = subprocess.run(["cmake", f"-DOVE_DIR={ROOT}", f"-DOVE_LXP_DIR={tmp}",
                                 *cmake_args, f"-DOVE_OUT_FILE={output}", "-P", script],
                                capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(result.stderr)
        values = {"definitions": [], "links": [], "commands": [], "targets": []}
        records = output.read_text().replace(tmp + "/", "lxp/").replace(str(ROOT) + "/", "")
        for line in records.splitlines():
            key, _, value = line.partition("=")
            values.setdefault(key, []).extend(value.split(";"))
        return values
