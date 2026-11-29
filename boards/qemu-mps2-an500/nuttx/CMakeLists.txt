# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

############################################################################
# boards/qemu-mps2-an500/nuttx/CMakeLists.txt
#
# NuttX CMake application for oveRTOS on QEMU MPS2-AN500.
# The sim framework replaces the NuttX display/audio backends and carries
# the dashboard over its semihosting transport; QEMU has no native drivers.
############################################################################

if(NOT CONFIG_EXTERNAL_OVE_APP)
    return()
endif()

# Resolve OVE_DIR from environment (set by build.py) or .ove_env file
if(DEFINED ENV{OVE_DIR})
    set(OVE_DIR "$ENV{OVE_DIR}")
elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/.ove_env")
    file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/.ove_env" _env_lines)
    foreach(_line ${_env_lines})
        if(_line MATCHES "^OVE_DIR=(.+)$")
            set(OVE_DIR "${CMAKE_MATCH_1}")
        endif()
    endforeach()
endif()

# oveRTOS NuttX integration
include(${OVE_DIR}/cmake/OveNuttX.cmake)
ove_nuttx_setup()

# oveRTOS backend sources (from generated config)
ove_nuttx_add_backend_sources()

# The NuttX backends for console, time and filesystem run unchanged on this
# machine; a module whose device QEMU lacks reports that at run time. GPIO and
# NVS are the board's RAM bank and table (QEMU emulates no AN500 GPIO and no
# storage), the watchdog is the board's CMSDK driver (NuttX has none for it),
# and qemu_board.c is the BOARD backend.
ove_nuttx_exclude_backends(BOARD GPIO)
ove_nuttx_add_sources(${OVE_DIR}/boards/qemu-mps2-an500/qemu_board.c)
if(OVE_GPIO)
    ove_nuttx_add_sources(${OVE_DIR}/boards/qemu-mps2/qemu_gpio.c)
endif()
if(OVE_WATCHDOG)
    ove_nuttx_exclude_backends(WATCHDOG)
    ove_nuttx_add_sources(${OVE_DIR}/boards/qemu-mps2-an500/qemu_watchdog.c)
endif()
# eth0 over the shared-memory frame rings (QEMU's LAN9118 has no NuttX driver).
if(OVE_NET)
    ove_nuttx_add_sources(${OVE_DIR}/boards/qemu-mps2-an500/nuttx/qemu_netdev.c)
    ove_nuttx_add_include_dirs(${OVE_DIR}/boards/qemu-mps2-an500/src)
endif()

# QEMU has no native display or audio device: LVGL and audio go through the
# sim framework, and the Linux personality's /dev/fb0 through qemu_fb.c.
# QEMU loads a Linux build's rootfs into PSRAM (OVE_LINUX_ROOTFS_EXTERNAL), so
# the firmware embeds no rootfs fixture.
ove_nuttx_exclude_backends(LVGL AUDIO)

# Guest /dev/fb0 pushes its RGB565 framebuffer to /dev/shm/ove-fb, as on
# FreeRTOS. The template omits the weak fb stub here: in NuttX's single
# archive it would satisfy ove_fb.c first and this object never pull.
if(OVE_LINUX AND OVE_FB)
    ove_nuttx_add_sources(${OVE_DIR}/boards/qemu-mps2-an500/src/qemu_fb.c)
    ove_nuttx_add_include_dirs(${OVE_DIR}/boards/qemu-mps2-an500/src)
endif()

# ── Sim framework (dashboard statistics and virtual peripherals) ─
if(OVE_SIM)
set(SIM_DIR "${OVE_DIR}/sim")
set(OVE_BOARD_BASE "${OVE_DIR}/boards/qemu-mps2-an500")
set(QEMU_SRC_DIR "${OVE_BOARD_BASE}/src")

set(SIM_QEMU_SOURCES
    ${SIM_DIR}/hal/sim_board.c
    ${SIM_DIR}/hal/sim_display.c
    ${SIM_DIR}/hal/sim_debug.c
    ${SIM_DIR}/hal/sim_trace.c
    ${SIM_DIR}/hal/sim_profiler.c
    ${SIM_DIR}/hal/sim_audio.c
    ${SIM_DIR}/src/ove_sim_registry.c
    ${SIM_DIR}/src/ove_sim_input.c
    ${SIM_DIR}/src/ove_sim_transport_shm_guest.c
)
if(OVE_LVGL)
    list(APPEND SIM_QEMU_SOURCES ${SIM_DIR}/hal/sim_lvgl.c)
endif()
if(OVE_ASYNC_NET)
    list(APPEND SIM_QEMU_SOURCES ${QEMU_SRC_DIR}/qemu_net_async.c)
endif()

ove_nuttx_add_sources(${SIM_QEMU_SOURCES})

ove_nuttx_add_include_dirs(
    ${OVE_DIR}/sim/include
    ${OVE_DIR}/sim/src
    ${QEMU_SRC_DIR}
)
endif() # OVE_SIM

# LVGL (builds only with OVE_LVGL)
ove_nuttx_build_lvgl()

# Build firmware app
ove_nuttx_register_app()
