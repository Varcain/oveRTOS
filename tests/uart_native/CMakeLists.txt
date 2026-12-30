# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later
foreach(mode heap zero)
    set(name ove_test_uart_owner_${mode})
    add_executable(${name} owner.c ${OVE_SRC}/ove_uart.c
        ${POSIX_CORE_DIR}/posix_stream.c ${POSIX_CORE_DIR}/posix_sync.c
        ${POSIX_CORE_DIR}/posix_irq.c)
    target_include_directories(${name} PRIVATE ${OVE_ROOT}/tests ${OVE_INCLUDE}
        ${OVE_ROOT}/backends/common ${POSIX_CORE_DIR}/include)
    target_compile_definitions(${name} PRIVATE CONFIG_OVE_UART=1)
    if(mode STREQUAL "zero")
        target_compile_definitions(${name} PRIVATE CONFIG_OVE_ZERO_HEAP=1)
    endif()
    target_link_libraries(${name} PRIVATE pthread)
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES TIMEOUT 10)
endforeach()
