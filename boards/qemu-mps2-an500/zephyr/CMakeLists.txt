# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

# oveRTOS Zephyr board CMakeLists.txt for QEMU MPS2-AN500.

cmake_minimum_required(VERSION 3.20.0)

include(${CMAKE_CURRENT_LIST_DIR}/../../../cmake/OveZephyrCommon.cmake)

ove_zephyr_pre_find()

if(OVE_LINUX)
    # Split PSRAM between the QEMU-loaded rootfs and the NOLOAD program-pool
    # region (see ove-psram.overlay), as on the AN521, and move the LAN9118
    # node to the address QEMU's AN500 model uses.
    set(EXTRA_DTC_OVERLAY_FILE ${CMAKE_CURRENT_LIST_DIR}/ove-psram.overlay)
    # A build directory reused from a non-Linux build still caches the
    # display overlay below.
    unset(DTC_OVERLAY_FILE CACHE)
else()
    # DTS overlay for semihosting display (adds zephyr,display chosen node)
    set(DTC_OVERLAY_FILE "${OVE_BOARD_DIR}/dts/shmem_display.overlay" CACHE STRING "" FORCE)

    # Shmem display driver (writes to /dev/shm/ove-fb via semihosting)
    list(APPEND ZEPHYR_EXTRA_MODULES ${OVE_BOARD_DIR}/drivers)
endif()

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(ove_firmware)

# ── Sim framework (replaces semihosting display/audio drivers) ──────
# Exclude the NuttX/Zephyr audio+lvgl backends; the sim framework
# handles display + audio through the SHM guest transport.
if(OVE_AUDIO)
    list(FILTER OVE_BACKEND_SOURCES EXCLUDE REGEX "_audio\\.c$")
endif()
if(OVE_LVGL)
    list(FILTER OVE_BACKEND_SOURCES EXCLUDE REGEX "_lvgl\\.c$")
endif()

# GPIO is the board's RAM bank, as on the other engines: Zephyr's backend
# drives STM32 ports, which the MPS2 devicetree does not have.
if(OVE_GPIO)
    list(FILTER OVE_BACKEND_SOURCES EXCLUDE REGEX "zephyr_gpio\\.c$")
    list(APPEND OVE_BACKEND_SOURCES ${OVE_DIR}/boards/qemu-mps2/qemu_gpio.c)
endif()

set(SIM_QEMU_SOURCES
    ${OVE_DIR}/sim/src/ove_sim_registry.c
    ${OVE_DIR}/sim/src/ove_sim_input.c
    ${OVE_DIR}/sim/src/ove_sim_transport_shm_guest.c
    ${OVE_DIR}/sim/hal/sim_board.c
    ${OVE_DIR}/sim/hal/sim_display.c
    ${OVE_DIR}/sim/hal/sim_debug.c
    ${OVE_DIR}/sim/hal/sim_trace.c
    ${OVE_DIR}/sim/hal/sim_profiler.c
)
if(OVE_LVGL)
    list(APPEND SIM_QEMU_SOURCES ${OVE_DIR}/sim/hal/sim_lvgl.c)
endif()
if(OVE_AUDIO)
    list(APPEND SIM_QEMU_SOURCES ${OVE_DIR}/sim/hal/sim_audio.c)
endif()
# The headless Linux personality (OVE_SIM off) has no sim transport.
if(NOT OVE_SIM)
    set(SIM_QEMU_SOURCES)
endif()
if(OVE_ASYNC_NET)
    list(APPEND SIM_QEMU_SOURCES ${OVE_BOARD_DIR}/../src/qemu_net_async.c)
endif()
# Linux guest /dev/fb0 pushes its RGB565 framebuffer to /dev/shm/ove-fb. The
# app library links whole-archive, so qemu_fb.c overrides the weak fb stubs.
if(OVE_LINUX AND OVE_FB)
    list(APPEND SIM_QEMU_SOURCES ${OVE_BOARD_DIR}/../src/qemu_fb.c)
endif()

target_sources(app PRIVATE
    ${OVE_BOARD_DIR}/main.c
    ${OVE_BACKEND_SOURCES}
    ${SIM_QEMU_SOURCES}
)

# The Linux personality seam traps the program's svc by interposing the
# engine's software-fault handler at link time; qemu-run.sh loads the rootfs.
if(OVE_LINUX)
    target_link_options(app PUBLIC "-Wl,--wrap=z_do_kernel_oops")
endif()

ove_zephyr_add_tflm_if_enabled()
ove_zephyr_add_mbedtls_if_enabled()
ove_zephyr_include_app_sources()
ove_zephyr_add_profiler_flags()
ove_zephyr_add_common_includes(
    EXTRA
        ${OVE_DIR}/sim/include
        ${OVE_DIR}/sim/src
        ${OVE_BOARD_DIR}/../src
)

# Redirect malloc/free to k_malloc/k_free so allocations go through
# Zephyr's _system_heap (queryable via sys_heap_runtime_stats_get).
# Only affects ove C sources — the prebuilt libc is unaffected.
# C++ is excluded: libstdc++ `<cstdlib>` does `using ::calloc;` etc.,
# which the preprocessor would rewrite to `using ::k_calloc;` and
# fail because k_calloc isn't declared at namespace scope yet.  C++
# code that wants Zephyr's heap should call k_malloc/k_calloc/etc
# directly (or go through OVE_BACKEND_MALLOC).
target_compile_definitions(app PRIVATE
    $<$<COMPILE_LANGUAGE:C>:malloc=k_malloc>
    $<$<COMPILE_LANGUAGE:C>:free=k_free>
    $<$<COMPILE_LANGUAGE:C>:calloc=k_calloc>
    $<$<COMPILE_LANGUAGE:C>:realloc=k_realloc>
)
