# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later

function(ove_add_native_audio_test backend suffix)
    set(target ove_test_audio_${backend}${suffix})
    set(sources
        ${CMAKE_CURRENT_SOURCE_DIR}/test_${backend}_audio.c
        ${OVE_ROOT}/backends/common/ove_audio_graph.c
        ${POSIX_CORE_DIR}/posix_thread.c
        ${POSIX_CORE_DIR}/posix_time.c
        ${POSIX_CORE_DIR}/posix_irq.c
    )
    if(backend STREQUAL "freertos")
        list(APPEND sources ${OVE_SRC}/ove_i2s.c test_freertos_codec.c)
    endif()

    add_executable(${target} ${sources})
    target_include_directories(${target} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/${backend}_sdk
        ${OVE_ROOT}/backends/${backend}/include
        ${OVE_ROOT}/backends/${backend}
        ${OVE_ROOT}/tests
        ${POSIX_CORE_DIR}/include
        ${OVE_INCLUDE}
        ${OVE_ROOT}/backends/common
    )
    target_compile_definitions(${target} PRIVATE _GNU_SOURCE)
    if(backend STREQUAL "freertos")
        target_compile_definitions(${target} PRIVATE CONFIG_OVE_I2S=1)
    elseif(backend STREQUAL "nuttx")
        target_compile_options(${target} PRIVATE -Wno-sign-compare)
    endif()
    target_link_libraries(${target} PRIVATE pthread rt)
    set_target_properties(${target} PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})

    if(ARGN)
        target_compile_options(${target} PRIVATE ${ARGN})
        target_link_options(${target} PRIVATE ${ARGN})
    endif()

    set(test_name ove_audio_${backend}${suffix})
    add_test(NAME ${test_name} COMMAND ${target})
    if(suffix STREQUAL "_tsan")
        set_tests_properties(${test_name} PROPERTIES
            TIMEOUT 30
            ENVIRONMENT "TSAN_OPTIONS=halt_on_error=1")
    else()
        set_tests_properties(${test_name} PROPERTIES TIMEOUT 15)
    endif()
endfunction()

foreach(backend IN ITEMS freertos nuttx zephyr)
    ove_add_native_audio_test(${backend} "")
    if(OVE_TEST_TSAN_ACTIVE)
        ove_add_native_audio_test(${backend} "_tsan" -fsanitize=thread -O1 -g)
    endif()
endforeach()
