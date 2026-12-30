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

add_library(ove_test_uart_nuttx_adapter OBJECT ${OVE_ROOT}/backends/nuttx/nuttx_uart.c)
target_compile_definitions(ove_test_uart_nuttx_adapter PRIVATE
    CONFIG_OVE_BOARD_STM32F746G_DISCO=1 CONFIG_USART1_SERIAL_CONSOLE=1
    CONFIG_STM32F7_USART1=1 CONFIG_STM32F7_USART6=1
    open=test_open close=test_close tcgetattr=test_get tcsetattr=test_set
    pthread_create=test_create pthread_join=test_join write=test_write tcdrain=test_drain)
add_executable(ove_test_uart_nuttx nuttx.c ${OVE_SRC}/ove_uart.c
    ${POSIX_CORE_DIR}/posix_stream.c ${POSIX_CORE_DIR}/posix_sync.c
    ${POSIX_CORE_DIR}/posix_irq.c $<TARGET_OBJECTS:ove_test_uart_nuttx_adapter>)
foreach(target ove_test_uart_nuttx ove_test_uart_nuttx_adapter)
    target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/sdk
        ${OVE_ROOT}/tests ${OVE_INCLUDE} ${OVE_ROOT}/backends/common ${POSIX_CORE_DIR}/include)
    target_compile_definitions(${target} PRIVATE CONFIG_OVE_UART=1 UART_TEST_NUTTX=1)
endforeach()
target_link_libraries(ove_test_uart_nuttx PRIVATE pthread)
add_test(NAME ove_test_uart_nuttx COMMAND ove_test_uart_nuttx)
set_tests_properties(ove_test_uart_nuttx PROPERTIES TIMEOUT 10)
