# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later
foreach(mode heap zero)
    foreach(policy release hook)
        set(name ove_test_bus_cpp_${mode}_${policy})
        add_executable(${name} owners.cpp
            ${OVE_SRC}/ove_uart.c ${STUB_DIR}/stub_uart.c ${POSIX_CORE_DIR}/posix_stream.c
            ${OVE_SRC}/ove_spi.c ${OVE_SRC}/ove_i2c.c ${OVE_SRC}/ove_gpio.c
            ${STUB_DIR}/stub_spi.c ${STUB_DIR}/stub_i2c.c ${STUB_DIR}/stub_gpio.c
            ${POSIX_CORE_DIR}/posix_sync.c ${POSIX_CORE_DIR}/posix_irq.c)
        target_include_directories(${name} PRIVATE ${OVE_ROOT}/tests ${OVE_INCLUDE}
            ${OVE_ROOT}/bindings/cpp ${OVE_ROOT}/backends/common ${POSIX_CORE_DIR}/include)
        set_target_properties(${name} PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON)
        target_compile_definitions(${name} PRIVATE
            CONFIG_OVE_SPI=1 CONFIG_OVE_I2C=1 CONFIG_OVE_UART=1 NDEBUG=1)
        if(mode STREQUAL "zero")
            target_compile_definitions(${name} PRIVATE CONFIG_OVE_ZERO_HEAP=1)
        endif()
        if(policy STREQUAL "hook")
            target_compile_definitions(${name} PRIVATE OVE_RETURNING_ASSERT=1)
        endif()
        target_link_libraries(${name} PRIVATE pthread)
        target_link_options(${name} PRIVATE -Wl,--wrap=abort)
        foreach(case checked spi i2c uart)
            add_test(NAME ${name}_${case} COMMAND ${name} ${case})
        endforeach()
    endforeach()
endforeach()
