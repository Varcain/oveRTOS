# SPDX-License-Identifier: GPL-3.0-or-later
# Build for native_sim/native/64 and run zephyr/zephyr.exe -stop_at=2.
# Require "total 0 failures" since the simulator can also stop on a hung wait.
cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(ove_socket_waits)
get_filename_component(OVE_ROOT "../.." ABSOLUTE)
target_include_directories(app PRIVATE . ${OVE_ROOT}/include
    ${OVE_ROOT}/backends/zephyr/include ${OVE_ROOT}/backends/common)
target_sources(app PRIVATE main.c ${OVE_ROOT}/backends/zephyr/zephyr_net.c)
# Interpose only the backend's calls, leaving the native resolver intact.
set_source_files_properties(${OVE_ROOT}/backends/zephyr/zephyr_net.c PROPERTIES
    COMPILE_DEFINITIONS "net_if_get_default=test_get_default;dns_resolve_name=test_resolve_name")
option(OVE_ZERO_HEAP "Test zero-heap sockets" OFF)
if(OVE_ZERO_HEAP)
    target_compile_definitions(app PRIVATE CONFIG_OVE_ZERO_HEAP=1)
endif()
