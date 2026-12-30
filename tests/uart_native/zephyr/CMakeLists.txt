# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later
cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(ove_uart_native_boundary)
get_filename_component(OVE_ROOT "../../.." ABSOLUTE)
target_sources(app PRIVATE main.c ${OVE_ROOT}/src/ove_uart.c
    ${OVE_ROOT}/backends/zephyr/zephyr_uart.c
    ${OVE_ROOT}/backends/zephyr/zephyr_stream.c
    ${OVE_ROOT}/backends/zephyr/zephyr_sync.c)
target_include_directories(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${OVE_ROOT}/include
    ${OVE_ROOT}/backends/zephyr/include ${OVE_ROOT}/backends/common)
if(OVE_ZERO_HEAP)
    target_compile_definitions(app PRIVATE CONFIG_OVE_ZERO_HEAP=1)
endif()
