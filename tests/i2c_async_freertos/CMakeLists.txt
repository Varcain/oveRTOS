# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later
cmake_minimum_required(VERSION 3.14)
project(ove_i2c_stm32_retirement C ASM)
get_filename_component(OVE_ROOT "../.." ABSOLUTE)
set(port "${FREERTOS_PATH}/portable/GCC/ARM_CM7/r0p1")
set(hal "${STM32_CUBE_PATH}/Drivers/STM32F7xx_HAL_Driver")
if(NOT EXISTS "${hal}/Inc/stm32f7xx_hal_i2c.h")
    message(FATAL_ERROR "STM32_CUBE_PATH must name the manifest-pinned SDK")
endif()
add_library(i2c_front OBJECT ${OVE_ROOT}/src/ove_i2c.c)

add_executable(ove_test_i2c_stm32 main.c $<TARGET_OBJECTS:i2c_front>
    ${OVE_ROOT}/drivers/freertos/stm32f7/stm32f7_i2c.c
    ${OVE_ROOT}/backends/freertos/freertos_sync.c
    ${hal}/Src/stm32f7xx_hal_cortex.c
    ${hal}/Src/stm32f7xx_hal_i2c.c ${hal}/Src/stm32f7xx_hal_dma.c
    ${FREERTOS_PATH}/tasks.c ${FREERTOS_PATH}/queue.c ${FREERTOS_PATH}/list.c
    ${FREERTOS_PATH}/timers.c ${FREERTOS_PATH}/portable/MemMang/heap_4.c ${port}/port.c
    ${OVE_ROOT}/boards/qemu-mps2-an500/freertos/startup_CMSDK_CM7.s
    ${OVE_ROOT}/boards/qemu-mps2-an500/freertos/system_CMSDK_CM7.c)
foreach(target ove_test_i2c_stm32 i2c_front)
    target_include_directories(${target} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
        ${FREERTOS_PATH}/include ${port} ${OVE_ROOT}/include
        ${OVE_ROOT}/backends/freertos/include ${OVE_ROOT}/backends/common
        ${OVE_ROOT}/drivers/freertos/stm32f7 ${hal}/Inc
        ${STM32_CUBE_PATH}/Drivers/CMSIS/Device/ST/STM32F7xx/Include
        ${STM32_CUBE_PATH}/Drivers/CMSIS/Include ${OVE_ROOT}/tests)
    target_compile_definitions(${target} PRIVATE STM32F746xx=1 OVE_ARM=1)
    target_compile_options(${target} PRIVATE -Os -ffunction-sections -fdata-sections)
endforeach()
target_link_options(ove_test_i2c_stm32 PRIVATE -Wl,--gc-sections
    -T${OVE_ROOT}/boards/qemu-mps2-an500/freertos/mps2_an500.ld)

target_link_options(ove_test_i2c_stm32 PRIVATE -Wl,--wrap=HAL_I2C_Init -Wl,--wrap=HAL_I2C_DeInit)

target_link_options(ove_test_i2c_stm32 PRIVATE
    -Wl,--wrap=xTimerPendFunctionCallFromISR -Wl,--wrap=xTimerPendFunctionCall
    -Wl,--wrap=xTimerCreateStatic -Wl,--wrap=ove_i2c_async_retired
    -Wl,--wrap=xTimerGenericCommandFromTask)

option(OVE_I2C_CAPTURE_BARRIER "Capture HAL ordering without pending heap destruction" OFF)
if(OVE_I2C_CAPTURE_BARRIER)
    target_compile_definitions(ove_test_i2c_stm32 PRIVATE OVE_I2C_CAPTURE_BARRIER=1)
endif()

target_link_options(ove_test_i2c_stm32 PRIVATE
    -Wl,--wrap=HAL_I2C_Master_Seq_Receive_IT -Wl,--wrap=HAL_I2C_Master_Seq_Transmit_IT)

option(OVE_RUST_I2C_TEST "Exercise the production Rust I2C/Embassy path" OFF)
if(OVE_RUST_I2C_TEST)
    target_link_options(ove_test_i2c_stm32 PRIVATE
        -Wl,--wrap=HAL_I2C_Master_Transmit_IT -Wl,--wrap=HAL_I2C_Master_Receive_IT)
    foreach(target ove_test_i2c_stm32 i2c_front)
        target_compile_definitions(${target} PRIVATE OVE_RUST_I2C_TEST=1)
    endforeach()
    target_compile_definitions(ove_test_i2c_stm32 PRIVATE OVE_FREERTOS_IRQ_PORT_SUPPORTED=1)
    target_sources(ove_test_i2c_stm32 PRIVATE ${OVE_ROOT}/src/ove_sync.c
        ${OVE_ROOT}/src/ove_timer.c
        ${OVE_ROOT}/backends/freertos/freertos_timer.c
        ${OVE_ROOT}/backends/freertos/freertos_time_systick.c
        ${OVE_ROOT}/backends/freertos/freertos_irq.c)
    set(OVE_DIR "${OVE_ROOT}")
    set(OVE_I2C ON)
    set(OVE_SYNC ON)
    include(${OVE_ROOT}/cmake/OveBindingsCommon.cmake)
    _ove_binding_write_sizes_probe("${CMAKE_BINARY_DIR}/ove_storage_sizes.c"
        "#include \"ove/ove.h\"\n#include \"ove/storage.h\"\n")
    _ove_binding_build_sizes_probe(_rust_i2c_sizes ove_test_i2c_stm32
        "${CMAKE_BINARY_DIR}/ove_storage_sizes.c")
    _ove_binding_extract_sizes("${CMAKE_BINARY_DIR}/ove_storage_sizes.env"
        _rust_i2c_sizes "Extracting actual ARM fixture storage sizes")
    add_custom_target(storage_sizes DEPENDS "${CMAKE_BINARY_DIR}/ove_storage_sizes.env")
    target_link_libraries(ove_test_i2c_stm32 PRIVATE "${OVE_RUST_I2C_LIBRARY}")
endif()
