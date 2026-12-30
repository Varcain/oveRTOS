# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later
cmake_minimum_required(VERSION 3.14)
project(ove_tcp_tests C)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
get_filename_component(OVE_DIR "../.." ABSOLUTE)
option(OVE_ZERO_HEAP "Use static native storage" OFF)
include(${OVE_DIR}/cmake/OveBindingsCommon.cmake)

set(_config "#pragma once\n#define CONFIG_OVE_RTOS_POSIX 1\n#define CONFIG_OVE_NET 1\n")
if(OVE_ZERO_HEAP)
    string(APPEND _config "#define CONFIG_OVE_ZERO_HEAP 1\n")
endif()
file(WRITE "${CMAKE_BINARY_DIR}/ove_config.h" "${_config}")

add_library(ove_tcp_test STATIC
    ${OVE_DIR}/tests/host/posix/posix_net.c ${OVE_DIR}/src/ove_net.c)
target_include_directories(ove_tcp_test PRIVATE ${CMAKE_BINARY_DIR}
    ${OVE_DIR}/include ${OVE_DIR}/backends/common ${OVE_DIR}/tests/host/posix/include)

set(OVE_NET ON)
_ove_binding_write_sizes_probe("${CMAKE_BINARY_DIR}/ove_storage_sizes.c"
    "#include \"ove/ove.h\"\n#include \"ove/storage.h\"\n")
_ove_binding_build_sizes_probe(_ove_sizes ove_tcp_test "${CMAKE_BINARY_DIR}/ove_storage_sizes.c")
_ove_binding_extract_sizes("${CMAKE_BINARY_DIR}/ove_storage_sizes.env" _ove_sizes
    "Extracting host TCP storage sizes")
add_custom_target(storage_sizes ALL DEPENDS "${CMAKE_BINARY_DIR}/ove_storage_sizes.env")
