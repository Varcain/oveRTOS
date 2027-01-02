# ============================================================================
# OveBindingsCommon.cmake — Shared scaffolding for binding-language integration
# ============================================================================
#
# Helpers used by ove_rust.cmake and ove_zig.cmake. Adding a new binding
# language (AssemblyScript, Carbon, …) should reuse these helpers rather than
# copy/paste the Rust/Zig glue.
#
# Public helpers (single-leading-underscore = "module-internal but reusable
# across binding files"):
#
#   _ove_binding_resolve_board_dir(OUTVAR)
#       Sets OUTVAR to OVE_BOARD_DIR if defined, else BOARD_DIR, else empty.
#
#   _ove_binding_arm_sysroot_include(OUTVAR)
#       Resolves the ARM toolchain's <triple>/include directory from
#       CMAKE_C_COMPILER. Sets OUTVAR to "" if not resolvable.
#
#   _ove_binding_align_arm_float_target(OUTVAR TARGET)
#       Aligns an eabi/eabihf Rust or Zig target suffix with the active
#       RTOS float ABI (FreeRTOS OVE_ARM_FLOAT_ABI, Zephyr CONFIG_FPU +
#       CONFIG_FP_HARDABI, NuttX CONFIG_ARCH_FPU).
#
#   ove_binding_cortex_cpu(MCU OUT_VAR)
#       Maps an MCU string (e.g. OVE_MCU) to its canonical Cortex-M CPU
#       name (cortex-m33, cortex-m7, cortex-m4, cortex-m3, cortex-m0plus,
#       cortex-m0), or empty if unknown.
#
#   _ove_binding_write_sizes_probe(OUT_C_PATH ROOT_INCLUDES)
#       Writes a C file at OUT_C_PATH containing sizeof/alignof arrays for
#       all conditionally-compiled storage types, plus the public struct
#       layouts of ove_abi_types.def. ROOT_INCLUDES is the
#       initial #include block (e.g. "#include \"ove/storage.h\"\n").
#
#   _ove_binding_build_sizes_probe(LIB_NAME TARGET)
#       Adds an OBJECT library LIB_NAME compiling a sizes probe and
#       inheriting includes/defines/options from TARGET (or
#       zephyr_interface when applicable).
#
#   _ove_binding_extract_sizes(OUT_ENV LIB_NAME COMMENT)
#       Adds a custom_command that runs extract_storage_sizes.py on
#       LIB_NAME's object output, producing OUT_ENV.
#
#   _ove_binding_link_lib(TARGET LIB)
#       Links a binding-produced static library into TARGET, using the
#       RTOS-specific mechanism (zephyr_link_libraries / NuttX
#       NUTTX_EXTRA_LIBRARIES global / target_link_libraries fallback).

if(_OVE_BINDINGS_COMMON_INCLUDED)
    return()
endif()
set(_OVE_BINDINGS_COMMON_INCLUDED TRUE)

# Layout probe for the public structs listed in ove_abi_types.def; the
# bindings assert these values and each field's offset and size.  Offsets
# are stored +1 (no 0-size arrays).
set(_OVE_ABI_PROBE "#include \"ove/ove.h\"\n\
#define OVE_ABI_STRUCT(t) unsigned char _sizeof_struct_##t[sizeof(struct t)]; \
unsigned char _alignof_struct_##t[_Alignof(struct t)];\n\
#define OVE_ABI_FIELD(t, f) unsigned char _offsetof_##t##__##f[offsetof(struct t, f) + 1]; \
unsigned char _fieldsize_##t##__##f[sizeof(((struct t *)0)->f)];\n\
#include \"${CMAKE_CURRENT_LIST_DIR}/ove_abi_types.def\"\n")


function(_ove_binding_resolve_board_dir OUTVAR)
    if(DEFINED OVE_BOARD_DIR)
        set(${OUTVAR} "${OVE_BOARD_DIR}" PARENT_SCOPE)
    elseif(DEFINED BOARD_DIR)
        set(${OUTVAR} "${BOARD_DIR}" PARENT_SCOPE)
    else()
        set(${OUTVAR} "" PARENT_SCOPE)
    endif()
endfunction()




function(_ove_binding_arm_sysroot_include OUTVAR)
    set(${OUTVAR} "" PARENT_SCOPE)
    if(NOT DEFINED CMAKE_C_COMPILER)
        return()
    endif()
    get_filename_component(_BIN "${CMAKE_C_COMPILER}" DIRECTORY)
    get_filename_component(_ROOT "${_BIN}" DIRECTORY)
    get_filename_component(_NAME "${CMAKE_C_COMPILER}" NAME)
    string(REGEX REPLACE "-gcc$" "" _TRIPLE "${_NAME}")
    set(${OUTVAR} "${_ROOT}/${_TRIPLE}/include" PARENT_SCOPE)
endfunction()


function(_ove_binding_align_arm_float_target OUTVAR TARGET_NAME)
    set(_target "${TARGET_NAME}")
    if(OVE_RTOS STREQUAL "freertos")
        if(NOT DEFINED OVE_ARM_FLOAT_ABI)
            message(FATAL_ERROR
                "FreeRTOS binding target cannot be selected without "
                "OVE_ARM_FLOAT_ABI")
        endif()
        if(NOT _target MATCHES "eabi(hf)?$")
            message(FATAL_ERROR
                "Cannot verify ARM float ABI for binding target '${_target}'; "
                "expected a target ending in eabi or eabihf")
        endif()
        if(OVE_ARM_FLOAT_ABI STREQUAL "hard" AND _target MATCHES "eabi$")
            string(REGEX REPLACE "eabi$" "eabihf" _target "${_target}")
        elseif(OVE_ARM_FLOAT_ABI STREQUAL "softfp" AND
               _target MATCHES "eabihf$")
            # Rust/Zig's eabi target uses the same base procedure-call
            # standard as GCC softfp. It may use software FP internally, but
            # values cross the C boundary in core registers as required.
            string(REGEX REPLACE "eabihf$" "eabi" _target "${_target}")
        endif()
        if(NOT "${_target}" STREQUAL "${TARGET_NAME}")
            message(STATUS
                "[ove] Binding target ${TARGET_NAME} -> ${_target} "
                "(${OVE_ARM_FLOAT_ABI} ABI)")
        endif()
    elseif(OVE_RTOS STREQUAL "zephyr")
        # Zephyr on QEMU (or without hard-float FPU enabled) uses soft float;
        # linking a hard-float staticlib against it fails with VFP ABI mismatch.
        if(_target MATCHES "eabihf$" AND
           (NOT CONFIG_FPU OR NOT CONFIG_FP_HARDABI))
            string(REGEX REPLACE "eabihf$" "eabi" _target "${_target}")
        endif()
    elseif(OVE_RTOS STREQUAL "nuttx")
        # NuttX uses soft float unless CONFIG_ARCH_FPU is enabled.
        if(_target MATCHES "eabihf$" AND NOT CONFIG_ARCH_FPU)
            string(REGEX REPLACE "eabihf$" "eabi" _target "${_target}")
        endif()
    endif()
    set(${OUTVAR} "${_target}" PARENT_SCOPE)
endfunction()


function(ove_binding_cortex_cpu MCU OUT_VAR)
    string(TOLOWER "${MCU}" _mcu)
    set(_cpu "")
    if(_mcu MATCHES "cortex.m33" OR _mcu MATCHES "cmsdk_cm33"
       OR _mcu MATCHES "stm32u5" OR _mcu MATCHES "stm32l5"
       OR _mcu MATCHES "stm32h5" OR _mcu MATCHES "nrf53"
       OR _mcu MATCHES "nrf91")
        set(_cpu "cortex-m33")
    elseif(_mcu MATCHES "stm32f7" OR _mcu MATCHES "stm32h7"
           OR _mcu MATCHES "cortex.m7" OR _mcu MATCHES "cmsdk_cm7")
        set(_cpu "cortex-m7")
    elseif(_mcu MATCHES "stm32f4" OR _mcu MATCHES "stm32f3"
           OR _mcu MATCHES "stm32l4" OR _mcu MATCHES "stm32g4"
           OR _mcu MATCHES "nrf52" OR _mcu MATCHES "cortex.m4"
           OR _mcu MATCHES "cmsdk_cm4")
        set(_cpu "cortex-m4")
    elseif(_mcu MATCHES "stm32f[12]" OR _mcu MATCHES "cortex.m3"
           OR _mcu MATCHES "cmsdk_cm3")
        set(_cpu "cortex-m3")
    elseif(_mcu MATCHES "cortex.m0(plus|\\+)"
           OR _mcu MATCHES "cmsdk_cm0(plus|\\+)"
           OR _mcu MATCHES "stm32l0" OR _mcu MATCHES "stm32g0"
           OR _mcu MATCHES "rp2040")
        set(_cpu "cortex-m0plus")
    elseif(_mcu MATCHES "cortex.m0" OR _mcu MATCHES "cmsdk_cm0"
           OR _mcu MATCHES "stm32f0")
        set(_cpu "cortex-m0")
    endif()
    set(${OUT_VAR} "${_cpu}" PARENT_SCOPE)
endfunction()


function(_ove_binding_write_sizes_probe OUT_C_PATH ROOT_INCLUDES)
    file(WRITE ${OUT_C_PATH}
"${ROOT_INCLUDES}\
#include <stddef.h>\n\
#define S(type) unsigned char _sizeof_##type[sizeof(type)];\n\
#define A(type) unsigned char _alignof_##type[_Alignof(type)];\n\
S(ove_thread_storage_t)     A(ove_thread_storage_t)\n\
S(ove_queue_storage_t)      A(ove_queue_storage_t)\n\
S(ove_timer_storage_t)      A(ove_timer_storage_t)\n\
S(ove_mutex_storage_t)      A(ove_mutex_storage_t)\n\
S(ove_sem_storage_t)        A(ove_sem_storage_t)\n\
S(ove_event_storage_t)      A(ove_event_storage_t)\n\
S(ove_condvar_storage_t)    A(ove_condvar_storage_t)\n\
S(ove_eventgroup_storage_t) A(ove_eventgroup_storage_t)\n\
S(ove_workqueue_storage_t)  A(ove_workqueue_storage_t)\n\
S(ove_work_storage_t)       A(ove_work_storage_t)\n\
S(ove_stream_storage_t)     A(ove_stream_storage_t)\n\
S(ove_file_storage_t)       A(ove_file_storage_t)\n\
S(ove_dir_storage_t)        A(ove_dir_storage_t)\n"
    )
    if(OVE_NET)
        file(APPEND ${OUT_C_PATH}
"S(ove_socket_storage_t)     A(ove_socket_storage_t)\n\
S(ove_netif_storage_t)      A(ove_netif_storage_t)\n"
        )
    endif()
    if(OVE_NET_HTTP)
        file(APPEND ${OUT_C_PATH}
"S(ove_http_client_storage_t) A(ove_http_client_storage_t)\n"
        )
    endif()
    if(OVE_NET_MQTT)
        file(APPEND ${OUT_C_PATH}
"S(ove_mqtt_client_storage_t) A(ove_mqtt_client_storage_t)\n"
        )
    endif()
    if(OVE_NET_TLS)
        file(APPEND ${OUT_C_PATH}
"S(ove_tls_storage_t)        A(ove_tls_storage_t)\n"
        )
    endif()
    if(OVE_INFER)
        file(APPEND ${OUT_C_PATH}
"S(ove_model_storage_t)      A(ove_model_storage_t)\n"
        )
    endif()
    if(OVE_UART)
        file(APPEND ${OUT_C_PATH}
"S(ove_uart_storage_t)       A(ove_uart_storage_t)\n"
        )
    endif()
    if(OVE_SPI)
        file(APPEND ${OUT_C_PATH}
"S(ove_spi_storage_t)        A(ove_spi_storage_t)\n"
        )
    endif()
    if(OVE_I2C)
        file(APPEND ${OUT_C_PATH}
"S(ove_i2c_storage_t)        A(ove_i2c_storage_t)\n"
        )
    endif()
    if(OVE_I2S)
        file(APPEND ${OUT_C_PATH}
"S(ove_i2s_storage_t)        A(ove_i2s_storage_t)\n"
        )
    endif()
    file(APPEND ${OUT_C_PATH} "${_OVE_ABI_PROBE}")
endfunction()


function(_ove_binding_build_sizes_probe LIB_NAME TARGET SIZES_C)
    add_library(${LIB_NAME} OBJECT ${SIZES_C})
    if(OVE_RTOS STREQUAL "zephyr" AND TARGET zephyr_interface)
        # Inherit Zephyr's defines/flags AND build-order deps for generated
        # syscall headers. Add oveRTOS includes that aren't in zephyr_interface.
        target_link_libraries(${LIB_NAME} PRIVATE zephyr_interface)
        if(OVE_NET_TLS)
            # Storage embeds mbedTLS contexts. Match app's header order and config.
            target_include_directories(${LIB_NAME} PRIVATE
                $<TARGET_PROPERTY:ove_mbedtls,INTERFACE_INCLUDE_DIRECTORIES>)
            target_compile_definitions(${LIB_NAME} PRIVATE
                $<TARGET_PROPERTY:ove_mbedtls,INTERFACE_COMPILE_DEFINITIONS>)
        endif()
        target_include_directories(${LIB_NAME} PRIVATE
            ${OVE_DIR}/include
            ${OVE_DIR}/backends/zephyr/include
            ${OVE_GEN_DIR}
        )
        # Zephyr 4.4 added `heap_constants` (a gen_offset target that
        # emits `<build>/zephyr/include/generated/zephyr/heap_constants.h`,
        # transitively included from `kernel.h`).  zephyr_interface
        # carries the include path but not the build-order edge, so the
        # OBJECT probe races the generator and fails with
        # `fatal error: zephyr/heap_constants.h: No such file`.
        if(TARGET heap_constants)
            add_dependencies(${LIB_NAME} heap_constants)
        endif()
        if(TARGET offsets)
            add_dependencies(${LIB_NAME} offsets)
        endif()
    else()
        target_include_directories(${LIB_NAME} PRIVATE
            $<TARGET_PROPERTY:${TARGET},INCLUDE_DIRECTORIES>)
        target_compile_definitions(${LIB_NAME} PRIVATE
            $<TARGET_PROPERTY:${TARGET},COMPILE_DEFINITIONS>)
        target_compile_options(${LIB_NAME} PRIVATE
            $<TARGET_PROPERTY:${TARGET},COMPILE_OPTIONS>)
    endif()
    target_compile_options(${LIB_NAME} PRIVATE -w)
endfunction()


function(_ove_binding_extract_sizes OUT_ENV LIB_NAME COMMENT)
    if(NOT EXISTS "${OVE_DIR}/config/scripts/extract_storage_sizes.py")
        message(FATAL_ERROR
            "extract_storage_sizes.py is missing at "
            "${OVE_DIR}/config/scripts/extract_storage_sizes.py")
    endif()
    add_custom_command(
        OUTPUT ${OUT_ENV}
        COMMAND python3
            ${OVE_DIR}/config/scripts/extract_storage_sizes.py
            $<TARGET_OBJECTS:${LIB_NAME}> ${OUT_ENV}
        # The OBJECT target orders the build; its files track freshness.
        DEPENDS ${LIB_NAME}
                $<TARGET_OBJECTS:${LIB_NAME}>
                ${OVE_DIR}/config/scripts/extract_storage_sizes.py
                ${OVE_DIR}/include/ove/storage.h
        COMMENT "${COMMENT}"
    )
endfunction()


function(_ove_binding_link_lib TARGET LIB)
    if(OVE_RTOS STREQUAL "zephyr" AND COMMAND zephyr_link_libraries)
        zephyr_link_libraries(${LIB})
    elseif(OVE_RTOS STREQUAL "nuttx")
        # NuttX link: add to NUTTX_EXTRA_LIBRARIES so it's in the link group.
        set_property(GLOBAL APPEND PROPERTY NUTTX_EXTRA_LIBRARIES ${LIB})
        target_link_libraries(${TARGET} PRIVATE ${LIB})
    else()
        target_link_libraries(${TARGET} PRIVATE ${LIB})
    endif()
endfunction()
