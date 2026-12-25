# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.
#
# ============================================================================
# OveStm32Cube.cmake — STM32Cube HAL, BSP, FatFs, and CMSIS-DSP integration
# ============================================================================
#
# Provides:
#   ove_add_stm32cube_hal(FAMILY <f7|f4|h7> [STARTUP <mcu>])
#   ove_add_stm32cube_bsp(BOARD <name> [FILES <src>...] [COMPONENTS <c>...])
#   ove_add_cmsis_dsp()
#   ove_add_fatfs([BOARD_DISKIO <path>])
#
# Must be called after ove_setup_project() (populates _OVE_EXTRA_SOURCES).

# ─── ove_add_stm32cube_hal(FAMILY <f7|f4|h7> [STARTUP <mcu>]) ────────
# Add STM32CubeXX HAL driver sources, CMSIS device headers, and the
# system_stm32XXxx.c init file.  Sets OVE_STM32CUBE_PATH as a side-effect
# for subsequent ove_add_stm32cube_bsp / ove_add_fatfs / ove_add_cmsis_dsp.
#
# Arguments:
#   FAMILY <fam>       Required: f7 / f4 / h7 / etc. (lowercase).
#   STARTUP <mcu>      Optional: MCU name for the startup file lookup.
#                      e.g. STARTUP stm32f746xx adds
#                      Source/Templates/gcc/startup_stm32f746xx.s
macro(ove_add_stm32cube_hal)
    cmake_parse_arguments(_OVE_CUBE "" "FAMILY;STARTUP" "" ${ARGN})
    if(NOT _OVE_CUBE_FAMILY)
        message(FATAL_ERROR "ove_add_stm32cube_hal: FAMILY not specified (e.g. FAMILY f7)")
    endif()
    string(TOUPPER "${_OVE_CUBE_FAMILY}" _CUBE_FAM_UPPER)
    set(OVE_STM32CUBE_PATH "${OVE_DL_DIR}/STM32Cube${_CUBE_FAM_UPPER}")
    if(NOT EXISTS "${OVE_STM32CUBE_PATH}")
        message(FATAL_ERROR
            "STM32Cube${_CUBE_FAM_UPPER} not found at ${OVE_STM32CUBE_PATH}. "
            "Run 'make download' first.")
    endif()

    # HAL driver sources (exclude *_template.c)
    file(GLOB _HAL_SOURCES CONFIGURE_DEPENDS
        "${OVE_STM32CUBE_PATH}/Drivers/STM32${_CUBE_FAM_UPPER}xx_HAL_Driver/Src/*.c")
    list(FILTER _HAL_SOURCES EXCLUDE REGEX ".*_template\\.c$")
    list(APPEND _OVE_EXTRA_SOURCES ${_HAL_SOURCES})

    # system_stm32XXxx.c (clock init, family-level)
    set(_CMSIS_DEVICE_DIR
        "${OVE_STM32CUBE_PATH}/Drivers/CMSIS/Device/ST/STM32${_CUBE_FAM_UPPER}xx")
    list(APPEND _OVE_EXTRA_SOURCES
        "${_CMSIS_DEVICE_DIR}/Source/Templates/system_stm32${_OVE_CUBE_FAMILY}xx.c")

    # Startup assembly (MCU-specific)
    if(_OVE_CUBE_STARTUP)
        list(APPEND _OVE_EXTRA_SOURCES
            "${_CMSIS_DEVICE_DIR}/Source/Templates/gcc/startup_${_OVE_CUBE_STARTUP}.s")
    endif()

    # Include paths (keep CMSIS/Include — required by Rust bindgen)
    include_directories(
        ${OVE_STM32CUBE_PATH}/Drivers/CMSIS/Include
        ${_CMSIS_DEVICE_DIR}/Include
        ${OVE_STM32CUBE_PATH}/Drivers/STM32${_CUBE_FAM_UPPER}xx_HAL_Driver/Inc
    )

    message(STATUS "  STM32Cube: ${OVE_STM32CUBE_PATH}")
endmacro()


# ─── ove_add_stm32cube_bsp(BOARD <name> [FILES <src>...] [COMPONENTS <c>...]) ──
# Add STM32Cube BSP sources for the given board.  Requires explicit file
# list because a BSP directory typically contains sources for peripherals
# the target doesn't use (camera, audio, qspi, ...), some of which have
# dependencies on sub-components that are not part of COMPONENTS.
#
# Arguments:
#   BOARD <name>              Required: STM32Cube BSP board directory name
#                             (e.g. STM32746G-Discovery).
#   FILES <src>...            BSP sources to compile, relative to the BSP
#                             directory (e.g. stm32746g_discovery.c).
#   COMPONENTS <c>...         BSP component drivers to compile (assumes
#                             each component has a single <name>.c file).
macro(ove_add_stm32cube_bsp)
    cmake_parse_arguments(_OVE_BSP "" "BOARD" "FILES;COMPONENTS" ${ARGN})
    if(NOT OVE_STM32CUBE_PATH)
        message(FATAL_ERROR
            "ove_add_stm32cube_bsp: call ove_add_stm32cube_hal(...) first")
    endif()
    if(NOT _OVE_BSP_BOARD)
        message(FATAL_ERROR "ove_add_stm32cube_bsp: BOARD not specified")
    endif()

    set(_BSP_DIR "${OVE_STM32CUBE_PATH}/Drivers/BSP/${_OVE_BSP_BOARD}")
    include_directories(${_BSP_DIR})

    foreach(_bsp_src ${_OVE_BSP_FILES})
        list(APPEND _OVE_EXTRA_SOURCES "${_BSP_DIR}/${_bsp_src}")
    endforeach()

    foreach(_comp ${_OVE_BSP_COMPONENTS})
        set(_COMP_DIR "${OVE_STM32CUBE_PATH}/Drivers/BSP/Components/${_comp}")
        list(APPEND _OVE_EXTRA_SOURCES "${_COMP_DIR}/${_comp}.c")
        include_directories(${_COMP_DIR})
    endforeach()
endmacro()


# ─── ove_add_cmsis_dsp() ────────────────────────────────────────────
# Add the full CMSIS-DSP library from the STM32Cube bundle.  Must be
# called after ove_add_stm32cube_hal.
macro(ove_add_cmsis_dsp)
    if(NOT OVE_STM32CUBE_PATH)
        message(FATAL_ERROR
            "ove_add_cmsis_dsp: call ove_add_stm32cube_hal(...) first")
    endif()
    set(_DSP_DIR "${OVE_STM32CUBE_PATH}/Drivers/CMSIS/DSP")
    foreach(_sub BasicMathFunctions CommonTables ComplexMathFunctions
                 ControllerFunctions FastMathFunctions FilteringFunctions
                 MatrixFunctions StatisticsFunctions SupportFunctions
                 TransformFunctions)
        file(GLOB _DSP_SRC CONFIGURE_DEPENDS "${_DSP_DIR}/Source/${_sub}/*.c")
        list(APPEND _OVE_EXTRA_SOURCES ${_DSP_SRC})
    endforeach()
    file(GLOB _DSP_ASM CONFIGURE_DEPENDS "${_DSP_DIR}/Source/TransformFunctions/*.S")
    list(APPEND _OVE_EXTRA_SOURCES ${_DSP_ASM})
    include_directories(${_DSP_DIR}/Include)
endmacro()


# ─── ove_add_fatfs([BOARD_DISKIO <path>]) ───────────────────────────
# Add FatFs sources from STM32Cube middleware, plus optional board-supplied
# sd_diskio.c.  Must be called after ove_add_stm32cube_hal.
macro(ove_add_fatfs)
    cmake_parse_arguments(_OVE_FATFS "" "" "BOARD_DISKIO" ${ARGN})
    if(NOT OVE_STM32CUBE_PATH)
        message(FATAL_ERROR "ove_add_fatfs: call ove_add_stm32cube_hal(...) first")
    endif()
    set(_FATFS_DIR "${OVE_STM32CUBE_PATH}/Middlewares/Third_Party/FatFs/src")
    file(GLOB _FATFS_SOURCES CONFIGURE_DEPENDS "${_FATFS_DIR}/*.c")
    list(APPEND _FATFS_SOURCES "${_FATFS_DIR}/option/ccsbcs.c")
    list(APPEND _OVE_EXTRA_SOURCES ${_FATFS_SOURCES})
    include_directories(
        ${_FATFS_DIR}
        ${_FATFS_DIR}/drivers
    )
    foreach(_diskio ${_OVE_FATFS_BOARD_DISKIO})
        if(IS_ABSOLUTE "${_diskio}")
            list(APPEND _OVE_EXTRA_SOURCES "${_diskio}")
        else()
            list(APPEND _OVE_EXTRA_SOURCES "${BOARD_DIR}/${_diskio}")
        endif()
    endforeach()
endmacro()
