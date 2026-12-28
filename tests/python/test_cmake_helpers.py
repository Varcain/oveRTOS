# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

"""Regression tests for shared CMake binding, language, and ETL helpers."""

from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


def _run_cmake_script(script_text: str) -> str:
    with tempfile.TemporaryDirectory() as tmp:
        script = Path(tmp) / "test.cmake"
        script.write_text(script_text, encoding="utf-8")
        res = subprocess.run(
            ["cmake", "-P", str(script)],
            capture_output=True,
            text=True,
            check=False,
        )
        if res.returncode != 0:
            raise AssertionError(
                f"cmake -P failed (rc={res.returncode}):\n{res.stdout}\n{res.stderr}"
            )
        return res.stdout + res.stderr


def _configure_project(cmakelists_text: str, extra_args=(), sources=()) -> str:
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        src = root / "src"
        bld = root / "build"
        src.mkdir()
        for rel, content in sources:
            path = src / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(content, encoding="utf-8")
        (src / "CMakeLists.txt").write_text(cmakelists_text, encoding="utf-8")
        res = subprocess.run(
            ["cmake", "-S", str(src), "-B", str(bld), *extra_args],
            capture_output=True,
            text=True,
            check=False,
        )
        if res.returncode != 0:
            raise AssertionError(
                f"cmake configure failed (rc={res.returncode}):\n"
                f"{res.stdout}\n{res.stderr}"
            )
        return res.stdout + res.stderr


class CMakeHelpersTest(unittest.TestCase):
    def test_binding_cortex_cpu_mapping(self):
        cases = [
            ("CMSDK_CM33", "cortex-m33"),
            ("cortex-m33", "cortex-m33"),
            ("STM32U575", "cortex-m33"),
            ("STM32F746xx", "cortex-m7"),
            ("STM32H743", "cortex-m7"),
            ("CMSDK_CM7", "cortex-m7"),
            ("STM32F407", "cortex-m4"),
            ("STM32F303", "cortex-m4"),
            ("CMSDK_CM4", "cortex-m4"),
            ("STM32F103", "cortex-m3"),
            ("CMSDK_CM3", "cortex-m3"),
            ("cortex-m3", "cortex-m3"),
            ("cortex-m0plus", "cortex-m0plus"),
            ("cortex-m0+", "cortex-m0plus"),
            ("STM32L053", "cortex-m0plus"),
            ("RP2040", "cortex-m0plus"),
            ("cortex-m0", "cortex-m0"),
            ("CMSDK_CM0", "cortex-m0"),
            ("STM32F051", "cortex-m0"),
            ("x86_64", ""),
            ("", ""),
        ]
        lines = [f'include("{ROOT}/cmake/OveBindingsCommon.cmake")']
        for idx, (mcu, expected) in enumerate(cases):
            lines.append(f'ove_binding_cortex_cpu("{mcu}" _out_{idx})')
            lines.append(
                f'if(NOT "${{_out_{idx}}}" STREQUAL "{expected}")\n'
                f'    message(FATAL_ERROR "{mcu}: got ${{_out_{idx}}}, expected {expected}")\n'
                f'endif()'
            )
        _run_cmake_script("\n".join(lines) + "\n")

    def test_binding_align_arm_float_target_all_rtoses(self):
        script = f"""
include("{ROOT}/cmake/OveBindingsCommon.cmake")

function(expect_align RTOS ABI FPU HARDABI NX_FPU INPUT EXPECTED)
    set(OVE_RTOS "${{RTOS}}")
    if(NOT "${{ABI}}" STREQUAL "")
        set(OVE_ARM_FLOAT_ABI "${{ABI}}")
    else()
        unset(OVE_ARM_FLOAT_ABI)
    endif()
    if(NOT "${{FPU}}" STREQUAL "")
        set(CONFIG_FPU "${{FPU}}")
    else()
        unset(CONFIG_FPU)
    endif()
    if(NOT "${{HARDABI}}" STREQUAL "")
        set(CONFIG_FP_HARDABI "${{HARDABI}}")
    else()
        unset(CONFIG_FP_HARDABI)
    endif()
    if(NOT "${{NX_FPU}}" STREQUAL "")
        set(CONFIG_ARCH_FPU "${{NX_FPU}}")
    else()
        unset(CONFIG_ARCH_FPU)
    endif()
    _ove_binding_align_arm_float_target(_actual "${{INPUT}}")
    if(NOT "${{_actual}}" STREQUAL "${{EXPECTED}}")
        message(FATAL_ERROR "${{RTOS}}: ${{INPUT}} -> ${{_actual}}, expected ${{EXPECTED}}")
    endif()
endfunction()

# FreeRTOS
expect_align("freertos" "hard"   "" "" "" "thumbv7em-none-eabi"        "thumbv7em-none-eabihf")
expect_align("freertos" "hard"   "" "" "" "thumbv7em-none-eabihf"      "thumbv7em-none-eabihf")
expect_align("freertos" "softfp" "" "" "" "thumbv7em-none-eabihf"      "thumbv7em-none-eabi")
expect_align("freertos" "softfp" "" "" "" "thumb-freestanding-eabihf"  "thumb-freestanding-eabi")

# Zephyr
expect_align("zephyr" "" ""  ""  "" "thumbv7em-none-eabihf"     "thumbv7em-none-eabi")
expect_align("zephyr" "" "y" ""  "" "thumbv7em-none-eabihf"     "thumbv7em-none-eabi")
expect_align("zephyr" "" "y" "y" "" "thumbv7em-none-eabihf"     "thumbv7em-none-eabihf")
expect_align("zephyr" "" "y" "y" "" "thumb-freestanding-eabihf" "thumb-freestanding-eabihf")
expect_align("zephyr" "hard" "" "" "" "thumbv8m.main-none-eabi" "thumbv8m.main-none-eabi")

# NuttX
expect_align("nuttx" "" "" "" ""  "thumbv7em-none-eabihf"     "thumbv7em-none-eabi")
expect_align("nuttx" "" "" "" "y" "thumbv7em-none-eabihf"     "thumbv7em-none-eabihf")
expect_align("nuttx" "" "" "" ""  "thumb-freestanding-eabihf" "thumb-freestanding-eabi")
expect_align("nuttx" "" "" "" "y" "thumb-freestanding-eabihf" "thumb-freestanding-eabihf")
"""
        _run_cmake_script(script)

    def test_rust_cortex_cpu_flags_respect_zephyr_fpu(self):
        script = f"""
cmake_minimum_required(VERSION 3.20)
include("{ROOT}/config/cmake/ove_rust.cmake")
set(APP_RUST_CRATE_DIR ".")
set(APP_RUST_LIB_NAME probe)
set(OVE_MCU CMSDK_CM7)
set(OVE_RUST_TARGET thumbv7em-none-eabi)

# Capture the Cargo environment and stop before generating build targets.
macro(_ove_binding_write_sizes_probe)
    list(FILTER CARGO_ENV_VARS INCLUDE REGEX "^RUSTFLAGS=")
    message("flags=[${{CARGO_ENV_VARS}}]")
    return()
endmacro()

set(OVE_RTOS zephyr)
ove_build_rust_crate(app)
set(CONFIG_FPU OFF)
set(OVE_CROSS_LTO ON)
ove_build_rust_crate(app)
set(CONFIG_FPU y)
ove_build_rust_crate(app)
set(OVE_RTOS freertos)
set(OVE_ARM_FLOAT_ABI softfp)
unset(CONFIG_FPU)
set(OVE_CROSS_LTO OFF)
ove_build_rust_crate(app)
"""
        output = _run_cmake_script(script)
        self.assertEqual(
            [line for line in output.splitlines() if line.startswith("flags=")],
            [
                "flags=[]",
                "flags=[RUSTFLAGS=-Clinker-plugin-lto]",
                "flags=[RUSTFLAGS=-Ctarget-cpu=cortex-m7 -Clinker-plugin-lto]",
                "flags=[RUSTFLAGS=-Ctarget-cpu=cortex-m7]",
            ],
        )

    def test_app_lang_honors_cxx_noexcept_nortti(self):
        cmakelists = f"""
cmake_minimum_required(VERSION 3.20)
project(probe CXX)
set(OVE_APP_LANG "cpp")
set(APP_SOURCES "${{CMAKE_CURRENT_SOURCE_DIR}}/app.cpp")
add_library(app_tgt OBJECT)
include("{ROOT}/config/cmake/ove_app_lang.cmake")
ove_apply_app_language(app_tgt)
get_target_property(_opts app_tgt COMPILE_OPTIONS)
get_target_property(_std app_tgt CXX_STANDARD)
message(STATUS "CXX_STANDARD=${{_std}}")
message(STATUS "COMPILE_OPTIONS=${{_opts}}")
"""
        sources = [("app.cpp", "int main_entry() { return 0; }\n")]

        out_default = _configure_project(cmakelists, sources=sources)
        self.assertIn("CXX_STANDARD=23", out_default)
        self.assertIn("$<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>", out_default)
        self.assertIn("$<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>", out_default)

        out_off = _configure_project(
            cmakelists,
            extra_args=["-DOVE_CXX_NOEXCEPT_NORTTI=OFF"],
            sources=sources,
        )
        self.assertIn("CXX_STANDARD=23", out_off)
        self.assertNotIn("-fno-exceptions", out_off)
        self.assertNotIn("-fno-rtti", out_off)

    def test_etl_directory_and_target_scopes(self):
        with tempfile.TemporaryDirectory() as dl_tmp:
            dl_dir = Path(dl_tmp)
            etl_hdr = dl_dir / "etl" / "include" / "etl" / "vector.h"
            etl_hdr.parent.mkdir(parents=True)
            etl_hdr.write_text("// stub\n", encoding="utf-8")

            # Directory-scoped ove_use_etl()
            out_dir = _configure_project(
                f"""
cmake_minimum_required(VERSION 3.20)
project(probe NONE)
set(OVE_DL_DIR "{dl_dir}")
include("{ROOT}/cmake/OveEtl.cmake")
ove_use_etl()
get_property(_incs DIRECTORY PROPERTY INCLUDE_DIRECTORIES)
get_property(_defs DIRECTORY PROPERTY COMPILE_DEFINITIONS)
message(STATUS "DIR_INCS=${{_incs}}")
message(STATUS "DIR_DEFS=${{_defs}}")
"""
            )
            self.assertIn(f"DIR_INCS={dl_dir}/etl/include", out_dir)
            self.assertIn(
                "DIR_DEFS=$<$<COMPILE_LANGUAGE:CXX>:ETL_NO_EXCEPTIONS>",
                out_dir,
            )

            # Target-scoped ove_use_etl(TARGET app_tgt)
            out_tgt = _configure_project(
                f"""
cmake_minimum_required(VERSION 3.20)
project(probe C)
set(OVE_DL_DIR "{dl_dir}")
add_library(app_tgt OBJECT app.c)
include("{ROOT}/cmake/OveEtl.cmake")
ove_use_etl(TARGET app_tgt)
get_target_property(_tincs app_tgt INCLUDE_DIRECTORIES)
get_target_property(_tdefs app_tgt COMPILE_DEFINITIONS)
get_property(_dincs DIRECTORY PROPERTY INCLUDE_DIRECTORIES)
get_property(_ddefs DIRECTORY PROPERTY COMPILE_DEFINITIONS)
message(STATUS "TGT_INCS=${{_tincs}}")
message(STATUS "TGT_DEFS=${{_tdefs}}")
message(STATUS "DIR_INCS=${{_dincs}}")
message(STATUS "DIR_DEFS=${{_ddefs}}")
""",
                sources=[("app.c", "int f(void) { return 0; }\n")],
            )
            self.assertIn(f"TGT_INCS={dl_dir}/etl/include", out_tgt)
            self.assertIn(
                "TGT_DEFS=$<$<COMPILE_LANGUAGE:CXX>:ETL_NO_EXCEPTIONS>",
                out_tgt,
            )
            self.assertNotIn(f"{dl_dir}/etl/include", out_tgt.split("DIR_INCS=")[1])
            self.assertNotIn("ETL_NO_EXCEPTIONS", out_tgt.split("DIR_DEFS=")[1])

            # Missing ETL directory is a clean no-op
            empty_dl = dl_dir / "empty"
            empty_dl.mkdir()
            out_missing = _configure_project(
                f"""
cmake_minimum_required(VERSION 3.20)
project(probe NONE)
set(OVE_DL_DIR "{empty_dl}")
include("{ROOT}/cmake/OveEtl.cmake")
ove_use_etl()
get_property(_incs DIRECTORY PROPERTY INCLUDE_DIRECTORIES)
get_property(_defs DIRECTORY PROPERTY COMPILE_DEFINITIONS)
message(STATUS "DIR_INCS=${{_incs}}")
message(STATUS "DIR_DEFS=${{_defs}}")
"""
            )
            self.assertIn("ETL: not vendored", out_missing)
            self.assertNotIn("ETL_NO_EXCEPTIONS", out_missing)

    def test_stm32cube_extracted_and_dead_cpu_utils_removed(self):
        script = f"""
include("{ROOT}/cmake/OveCommon.cmake")
if(COMMAND ove_add_cpu_utils)
    message(FATAL_ERROR "ove_add_cpu_utils should be removed")
endif()
foreach(_macro ove_add_stm32cube_hal ove_add_stm32cube_bsp ove_add_cmsis_dsp ove_add_fatfs)
    if(COMMAND ${{_macro}})
        message(FATAL_ERROR "${{_macro}} should live in OveStm32Cube.cmake, not OveCommon.cmake")
    endif()
endforeach()

include("{ROOT}/cmake/OveStm32Cube.cmake")
foreach(_macro ove_add_stm32cube_hal ove_add_stm32cube_bsp ove_add_cmsis_dsp ove_add_fatfs)
    if(NOT COMMAND ${{_macro}})
        message(FATAL_ERROR "${{_macro}} missing from OveStm32Cube.cmake")
    endif()
endforeach()
"""
        _run_cmake_script(script)


if __name__ == "__main__":
    unittest.main()
