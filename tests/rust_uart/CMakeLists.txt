# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later
cmake_minimum_required(VERSION 3.14)
project(ove_uart_binding_tests C)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
get_filename_component(OVE_DIR "../.." ABSOLUTE)
option(OVE_ZERO_HEAP "Use static native storage" OFF)
include(${OVE_DIR}/cmake/OveBindingsCommon.cmake)

# Rust and Zig share a quiet UART. Tests supply RX bytes explicitly.
set(_config "${CMAKE_BINARY_DIR}/ove_config.h")
file(WRITE "${_config}" [=[
#ifndef OVE_CONFIG_H
#define OVE_CONFIG_H
#define CONFIG_OVE_RTOS_POSIX 1
#define CONFIG_OVE_SYNC 1
#define CONFIG_OVE_STREAM 1
#define CONFIG_OVE_TIME 1
#define CONFIG_OVE_TIMER 1
#define CONFIG_OVE_ASYNC 1
#define CONFIG_OVE_UART 1
]=])
if(OVE_ZERO_HEAP)
    file(APPEND "${_config}" "#define CONFIG_OVE_ZERO_HEAP 1\n")
endif()
file(APPEND "${_config}" "#endif\n")

set(_posix ${OVE_DIR}/tests/host/posix)
add_library(ove_uart_test STATIC ${OVE_DIR}/src/ove_uart.c
    ${OVE_DIR}/tests/backends/stub/stub_uart.c
    ${_posix}/posix_stream.c ${_posix}/posix_sync.c ${_posix}/posix_irq.c
    ${_posix}/posix_time.c ${_posix}/posix_timer.c)
target_include_directories(ove_uart_test PRIVATE ${CMAKE_BINARY_DIR}
    ${OVE_DIR}/include ${OVE_DIR}/backends/common ${_posix}/include)

set(OVE_UART ON)
_ove_binding_write_sizes_probe("${CMAKE_BINARY_DIR}/ove_storage_sizes.c"
    "#include \"ove/ove.h\"\n#include \"ove/storage.h\"\n")
_ove_binding_build_sizes_probe(_ove_sizes ove_uart_test "${CMAKE_BINARY_DIR}/ove_storage_sizes.c")
_ove_binding_extract_sizes("${CMAKE_BINARY_DIR}/ove_storage_sizes.env" _ove_sizes
    "Extracting host UART storage sizes")
add_custom_target(storage_sizes ALL DEPENDS "${CMAKE_BINARY_DIR}/ove_storage_sizes.env")
