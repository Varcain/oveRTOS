# ============================================================================
# OveNuttX.cmake — NuttX CMake integration for oveRTOS external applications
# ============================================================================
#
# Runs within NuttX's CMake build system.  The board-level CMakeLists.txt
# (copied to the workspace's build/nuttx-app/, which apps/external builds)
# includes this module and uses its macros to register the oveRTOS app via
# nuttx_add_application().
#
# NuttX owns the CMake project, toolchain file, and linker script.
#
# Usage (in boards/<board>/nuttx/CMakeLists.txt):
#   include(${OVE_DIR}/cmake/OveNuttX.cmake)
#   ove_nuttx_setup()
#   ove_nuttx_add_backend_sources()
#   ove_nuttx_exclude_backends(LVGL AUDIO)
#   ove_nuttx_add_sources(${SIM_SOURCES})
#   ove_nuttx_build_lvgl()
#   ove_nuttx_register_app()

cmake_minimum_required(VERSION 3.16)

include(${CMAKE_CURRENT_LIST_DIR}/OveHelpers.cmake)


# ─── ove_nuttx_setup() ─────────────────────────────────────────────
# Resolve paths, include generated config, initialise accumulators.
# Call once at the top of the board CMakeLists.txt.
macro(ove_nuttx_setup)
    # Resolve OVE_DIR from environment (set by build.py)
    if(DEFINED ENV{OVE_DIR} AND NOT DEFINED OVE_DIR)
        set(OVE_DIR "$ENV{OVE_DIR}")
    endif()
    if(DEFINED ENV{OVE_GEN_DIR} AND NOT DEFINED OVE_GEN_DIR)
        set(OVE_GEN_DIR "$ENV{OVE_GEN_DIR}")
    endif()
    if(DEFINED ENV{OVE_APP_DIR} AND NOT DEFINED OVE_APP_DIR)
        set(OVE_APP_DIR "$ENV{OVE_APP_DIR}")
    endif()
    if(DEFINED ENV{OVE_DL_DIR} AND NOT "$ENV{OVE_DL_DIR}" STREQUAL ""
       AND NOT DEFINED OVE_DL_DIR)
        set(OVE_DL_DIR "$ENV{OVE_DL_DIR}")
    endif()

    # Fallback: read .ove_env (key=value format, written by build.py) for any
    # variable not already provided via -D or the environment.
    set(_ove_env "${CMAKE_CURRENT_SOURCE_DIR}/.ove_env")
    if(EXISTS "${_ove_env}")
        file(STRINGS "${_ove_env}" _env_lines)
        foreach(_line ${_env_lines})
            if(_line MATCHES "^([A-Za-z_]+)=(.+)$")
                if(NOT DEFINED ${CMAKE_MATCH_1})
                    set(${CMAKE_MATCH_1} "${CMAKE_MATCH_2}")
                endif()
            endif()
        endforeach()
    endif()

    if(NOT DEFINED OVE_DIR)
        message(FATAL_ERROR "OVE_DIR not set — run 'ove build'")
    endif()
    if(NOT DEFINED OVE_GEN_DIR)
        set(OVE_GEN_DIR "${OVE_DIR}/output/generated")
    endif()
    if(NOT DEFINED OVE_DL_DIR OR "${OVE_DL_DIR}" STREQUAL "")
        set(OVE_DL_DIR "${OVE_DIR}/dl")
    endif()

    set(BOARD_DIR "${CMAKE_CURRENT_SOURCE_DIR}")

    # Generated config — sets OVE_RTOS, OVE_BACKEND_SOURCES, module flags
    if(EXISTS "${OVE_GEN_DIR}/ove_config.cmake")
        include("${OVE_GEN_DIR}/ove_config.cmake")
    else()
        message(FATAL_ERROR
            "Generated config not found at ${OVE_GEN_DIR}/ove_config.cmake "
            "— run 'ove configure' first")
    endif()

    # Generated app sources — sets APP_SOURCES, APP_RUST_*, APP_ZIG_*, etc.
    if(EXISTS "${OVE_GEN_DIR}/app_sources.cmake")
        include("${OVE_GEN_DIR}/app_sources.cmake")
    else()
        message(FATAL_ERROR
            "App sources not found at ${OVE_GEN_DIR}/app_sources.cmake "
            "— run 'ove configure' first")
    endif()

    # Initialise accumulator lists
    set(_OVE_NX_BACKEND_SRC "")
    set(_OVE_NX_EXTRA_SOURCES "")
    set(_OVE_NX_INCLUDE_DIRS
        ${OVE_DIR}/include
        ${OVE_DIR}/backends/nuttx/include
        ${OVE_DIR}/backends/common
        ${OVE_GEN_DIR}
        ${OVE_GEN_DIR}/generated_models
    )
    if(OVE_LINUX)
        # LXP public headers; the module's own units get its private src/ from
        # lxp_sources.cmake.
        list(APPEND _OVE_NX_INCLUDE_DIRS ${OVE_LXP_DIR}/include)
    endif()

    # App include paths
    if(APP_INCLUDE_DIRS)
        list(APPEND _OVE_NX_INCLUDE_DIRS ${APP_INCLUDE_DIRS})
    endif()

    # C++ bindings + ETL fixed-capacity containers (header-only).  ETL
    # is no-op when the dl/etl tree isn't present (C-only builds).
    if(OVE_APP_LANG STREQUAL "cpp")
        list(APPEND _OVE_NX_INCLUDE_DIRS ${OVE_DIR}/bindings/cpp)
        if(EXISTS "${OVE_DL_DIR}/etl/include/etl/vector.h")
            list(APPEND _OVE_NX_INCLUDE_DIRS ${OVE_DL_DIR}/etl/include)
        endif()
    endif()

    message(STATUS "oveRTOS NuttX app setup")
    message(STATUS "  OVE_DIR:  ${OVE_DIR}")
    message(STATUS "  APP_DIR:  ${OVE_APP_DIR}")
    message(STATUS "  GEN_DIR:  ${OVE_GEN_DIR}")
    message(STATUS "  DL_DIR:   ${OVE_DL_DIR}")
endmacro()


# ─── ove_nuttx_add_backend_sources() ───────────────────────────────
# Copy OVE_BACKEND_SOURCES (from ove_config.cmake) into the accumulator.
macro(ove_nuttx_add_backend_sources)
    if(DEFINED OVE_BACKEND_SOURCES)
        set(_OVE_NX_BACKEND_SRC ${OVE_BACKEND_SOURCES})
    else()
        message(WARNING "OVE_BACKEND_SOURCES not defined — run 'ove configure'")
    endif()
endmacro()


# ─── ove_nuttx_exclude_backends(MOD ...) ───────────────────────────
# Remove backend source files for the listed modules from the accumulator.
macro(ove_nuttx_exclude_backends)
    _ove_filter_backend_list(_OVE_NX_BACKEND_SRC ${ARGN})
endmacro()


# ─── ove_nuttx_add_sources(src ...) ────────────────────────────────
# Add extra source files to the accumulator.
macro(ove_nuttx_add_sources)
    list(APPEND _OVE_NX_EXTRA_SOURCES ${ARGN})
endmacro()


# ─── ove_nuttx_add_include_dirs(dir ...) ───────────────────────────
# Add extra include directories.
macro(ove_nuttx_add_include_dirs)
    list(APPEND _OVE_NX_INCLUDE_DIRS ${ARGN})
endmacro()


# ─── ove_nuttx_build_lvgl() ───────────────────────────────────────
# Build LVGL as a static library and register it with NuttX's linker.
macro(ove_nuttx_build_lvgl)
    if(OVE_LVGL)
        set(_LVGL_PATH "${OVE_DL_DIR}/lvgl")
        if(EXISTS "${_LVGL_PATH}/src")
            file(GLOB_RECURSE _LVGL_SOURCES CONFIGURE_DEPENDS "${_LVGL_PATH}/src/*.c")
            # Exclude Helium/NEON SIMD blends (Cortex-M only has Thumb)
            list(FILTER _LVGL_SOURCES EXCLUDE REGEX "/blend/helium/")
            list(FILTER _LVGL_SOURCES EXCLUDE REGEX "/blend/neon/")
            # Exclude LVGL's built-in NuttX drivers — oveRTOS uses its
            # own display/input backend, not LVGL's native NuttX drivers
            list(FILTER _LVGL_SOURCES EXCLUDE REGEX "/drivers/nuttx/")

            add_library(ove_lvgl STATIC ${_LVGL_SOURCES})
            target_include_directories(ove_lvgl PRIVATE
                ${BOARD_DIR}
                ${_LVGL_PATH}
                ${OVE_DL_DIR}
                # oveRTOS include (lv_conf.h may include ove/lv_conf_common.h)
                ${OVE_DIR}/include
                # NuttX system headers — LVGL's lv_conf_kconfig.h
                # includes nuttx/config.h when __NuttX__ is defined
                ${CMAKE_BINARY_DIR}/include
                ${CMAKE_BINARY_DIR}/include_arch
            )
            target_compile_definitions(ove_lvgl PRIVATE LV_CONF_INCLUDE_SIMPLE)
            target_compile_options(ove_lvgl PRIVATE -w)

            # Register with NuttX so it gets linked into the final binary
            set_property(GLOBAL APPEND PROPERTY NUTTX_EXTRA_LIBRARIES ove_lvgl)

            # Make LVGL headers available to the app
            list(APPEND _OVE_NX_INCLUDE_DIRS
                ${_LVGL_PATH}
                ${OVE_DL_DIR}
                ${BOARD_DIR}
            )
            add_compile_definitions(LV_CONF_INCLUDE_SIMPLE)
        endif()
    endif()
endmacro()


# ─── ove_nuttx_build_tflm() ──────────────────────────────────────
# Build TFLM if inference is enabled.  Uses cmake/OveTflm.cmake.
macro(ove_nuttx_build_tflm)
    if(OVE_INFER AND NOT TARGET ove_tflm)
        set(OVE_INCLUDE_DIR ${OVE_DIR}/include)
        set(OVE_BACKENDS_COMMON_DIR ${OVE_DIR}/backends/common)
        include(${OVE_DIR}/cmake/OveTflm.cmake)
        ove_build_tflm()

        # GCC's C++ headers use #include_next to chain to C headers.
        # Newlib in the default search conflicts with NuttX's libc
        # (div_t redefinition).  Strip defaults, re-add in the order
        # that makes #include_next resolve to NuttX's C headers.
        # Prefer the active NUTTX_DIR (tracks dev mode and patched worktrees),
        # falling back to configure-time paths in ove_config.cmake.
        if(DEFINED NUTTX_DIR)
            set(_ove_tflm_nuttx_inc "${NUTTX_DIR}/include")
            file(GLOB _ove_nuttx_libm_dirs "${NUTTX_DIR}/libs/libm/*/include")
            if(_ove_nuttx_libm_dirs)
                list(SORT _ove_nuttx_libm_dirs)
                list(GET _ove_nuttx_libm_dirs 0 _ove_tflm_nuttx_libm_inc)
            else()
                set(_ove_tflm_nuttx_libm_inc "${OVE_NUTTX_LIBM_INC}")
            endif()
        else()
            set(_ove_tflm_nuttx_inc "${OVE_NUTTX_INC}")
            set(_ove_tflm_nuttx_libm_inc "${OVE_NUTTX_LIBM_INC}")
        endif()
        set(_TFLM_PREFIX_H "${CMAKE_CURRENT_BINARY_DIR}/tflm_nuttx_prefix.h")
        file(WRITE "${_TFLM_PREFIX_H}"
            "#include <nuttx/config.h>\n"
            "#include <nuttx/compiler.h>\n")
        foreach(_tflm_target ove_tflm ove_tflm_port)
            target_compile_options(${_tflm_target} PRIVATE -nostdinc
                "$<$<COMPILE_LANGUAGE:CXX>:-nostdinc++>")
            target_compile_options(${_tflm_target} PRIVATE
                "SHELL:-include ${_TFLM_PREFIX_H}"
                "-isystem${OVE_GCC_BUILTIN_INC}")
            foreach(_dir ${OVE_GCC_CXX_DIRS})
                target_compile_options(${_tflm_target} PRIVATE
                    "$<$<COMPILE_LANGUAGE:CXX>:-isystem${_dir}>")
            endforeach()
            target_compile_options(${_tflm_target} PRIVATE
                "-isystem${CMAKE_BINARY_DIR}/include"
                "-isystem${_ove_tflm_nuttx_inc}"
                "-isystem${_ove_tflm_nuttx_libm_inc}"
                "-I${OVE_DIR}/backends/nuttx/include")
        endforeach()
        set_property(GLOBAL APPEND PROPERTY NUTTX_EXTRA_LIBRARIES ove_tflm)
    endif()
endmacro()


# ─── ove_nuttx_build_mbedtls() ───────────────────────────────────
# Build the vendored mbedTLS with the oveRTOS config when OVE_NET_TLS is set.
# It shares types (time_t, the storage structs) with the app, so it sees the
# C headers the app does: NuttX's include trees ahead of the toolchain's.
macro(ove_nuttx_build_mbedtls)
    if(OVE_NET_TLS AND NOT TARGET ove_mbedtls)
        include(${OVE_DIR}/cmake/OveMbedtls.cmake)
        ove_build_mbedtls()
        target_include_directories(ove_mbedtls SYSTEM BEFORE PRIVATE
            ${NUTTX_DIR}/include
            ${CMAKE_BINARY_DIR}/include)
        target_compile_definitions(ove_mbedtls PRIVATE __NuttX__)
        set_property(GLOBAL APPEND PROPERTY NUTTX_EXTRA_LIBRARIES ove_mbedtls)
    endif()
endmacro()


# ─── ove_nuttx_add_cmsis_dsp() ────────────────────────────────────
# Add CMSIS-DSP sources and includes (for boards like stm32f746g-discovery).
macro(ove_nuttx_add_cmsis_dsp)
    set(_CMSIS_DSP_DIR "${OVE_DL_DIR}/CMSIS-DSP")
    set(_CMSIS_CORE_DIR "${OVE_DL_DIR}/CMSIS_5/CMSIS/Core")

    if(EXISTS "${_CMSIS_DSP_DIR}")
        list(APPEND _OVE_NX_EXTRA_SOURCES
            ${_CMSIS_DSP_DIR}/Source/TransformFunctions/TransformFunctions.c
            ${_CMSIS_DSP_DIR}/Source/ComplexMathFunctions/ComplexMathFunctions.c
            ${_CMSIS_DSP_DIR}/Source/BasicMathFunctions/BasicMathFunctions.c
            ${_CMSIS_DSP_DIR}/Source/CommonTables/CommonTables.c
            ${_CMSIS_DSP_DIR}/Source/SupportFunctions/SupportFunctions.c
        )
        list(APPEND _OVE_NX_INCLUDE_DIRS
            ${_CMSIS_DSP_DIR}/Include
            ${_CMSIS_DSP_DIR}/PrivateInclude
        )
    endif()
    if(EXISTS "${_CMSIS_CORE_DIR}")
        list(APPEND _OVE_NX_INCLUDE_DIRS ${_CMSIS_CORE_DIR}/Include)
    endif()
endmacro()


# ─── ove_nuttx_register_app() ─────────────────────────────────────
# Final step: combine all accumulated sources and register the oveRTOS
# application with NuttX via nuttx_add_application().  Then apply the
# app language layer (C/C++/Rust/Zig) to the resulting target.
macro(ove_nuttx_register_app)
    # Assemble core sources — main.c + backends + board extras
    set(_OVE_NX_ALL_SRCS
        main.c
        ${_OVE_NX_BACKEND_SRC}
        ${_OVE_NX_EXTRA_SOURCES}
    )

    # Build TFLM and mbedTLS if enabled
    ove_nuttx_build_tflm()
    ove_nuttx_build_mbedtls()

    # Compile flags.  A nonnull-compare warning means the compiler is deleting a
    # NULL check the API promises (see OVE_NONNULL in include/ove/types.h); the
    # lint rule nonnull-public covers checks the warning cannot see.  An ignored
    # OVE_NODISCARD result is an error too, as it is in the -Werror builds.
    set(_OVE_NX_CFLAGS -Werror=nonnull-compare -Werror=unused-result)

    # Register with NuttX
    nuttx_add_application(
        NAME      ${CONFIG_EXTERNAL_OVE_APP_PROGNAME}
        PRIORITY  ${CONFIG_EXTERNAL_OVE_APP_PRIORITY}
        STACKSIZE ${CONFIG_EXTERNAL_OVE_APP_STACKSIZE}
        SRCS      ${_OVE_NX_ALL_SRCS}
        COMPILE_FLAGS ${_OVE_NX_CFLAGS}
        INCLUDE_DIRECTORIES ${_OVE_NX_INCLUDE_DIRS}
    )

    include(${OVE_DIR}/cmake/OveNuttXStartup.cmake)
    ove_nuttx_guard_cxx_initialization()

    # The target created by nuttx_add_application is apps_<NAME>
    set(_OVE_NX_TARGET "apps_${CONFIG_EXTERNAL_OVE_APP_PROGNAME}")

    # ove_net_tls.c and the storage header include mbedTLS: give the app the
    # same headers and config define the library was built with.
    if(TARGET ove_mbedtls)
        target_include_directories(${_OVE_NX_TARGET} PRIVATE
            $<TARGET_PROPERTY:ove_mbedtls,INTERFACE_INCLUDE_DIRECTORIES>)
        target_compile_definitions(${_OVE_NX_TARGET} PRIVATE
            $<TARGET_PROPERTY:ove_mbedtls,INTERFACE_COMPILE_DEFINITIONS>)
    endif()

    # Apply app language support (adds app sources, handles Rust/Zig/models)
    include(${OVE_DIR}/config/cmake/ove_app_lang.cmake)
    ove_apply_app_language(${_OVE_NX_TARGET})

    # Force C++23 for oveRTOS C++ bindings — NuttX defaults to C++17
    # but the bindings use concepts/requires (C++20) and `ove::cpp`
    # builds on `std::expected` (C++23).
    #
    # `-D_STDLIB_H_=1` suppresses the toolchain's <stdlib.h> body when
    # libstdc++'s <cstdlib> does `#include_next <stdlib.h>`.  NuttX's
    # own stdlib.h has already been pulled in via the NuttX header chain
    # (e.g. nuttx/lib/lib.h → kmalloc.h → stdlib.h) and uses guard
    # `__INCLUDE_STDLIB_H`; the toolchain's picolibc stdlib.h uses
    # `_STDLIB_H_`.  Without this define, both bodies are processed and
    # `div_t` / `ldiv_t` / `lldiv_t` collide (toolchain declares them as
    # anonymous-struct typedefs, NuttX as `struct div_s` aliases).
    # NuttX's stdlib.h provides all malloc/free/abort/exit/atoi
    # declarations libstdc++ needs, so dropping the toolchain's body is
    # safe.
    if(OVE_APP_LANG STREQUAL "cpp")
        target_compile_options(${_OVE_NX_TARGET} PRIVATE
            $<$<COMPILE_LANGUAGE:CXX>:-std=c++23>
            $<$<COMPILE_LANGUAGE:CXX>:-D_STDLIB_H_=1>)
    endif()

    # NuttX doesn't link libstdc++, so std::optional/std::array hard-
    # coded calls to __glibcxx_assert_fail are unresolved.  Generate the
    # stub once and add it to whichever target needs C++ (app or TFLM).
    set(_GLIBCXX_COMPAT "${CMAKE_CURRENT_BINARY_DIR}/glibcxx_compat.cpp")
    if(NOT EXISTS "${_GLIBCXX_COMPAT}")
        file(WRITE "${_GLIBCXX_COMPAT}"
            "namespace std {\n"
            "  void __glibcxx_assert_fail(\n"
            "      const char*, int, const char*, const char*) noexcept {\n"
            "    while(1) {}\n"
            "  }\n"
            "}\n")
    endif()
    if(OVE_APP_LANG STREQUAL "cpp" OR TARGET ove_tflm)
        target_sources(${_OVE_NX_TARGET} PRIVATE "${_GLIBCXX_COMPAT}")
    endif()

    # Wrap libc and kmm allocators to use a fixed reserve after the heap
    # lock. Reserve exhaustion asserts in debug builds and returns NULL
    # in release builds.
    #
    # Apply to the kernel `nuttx` target (the final exe) — applying to
    # the apps_${name} archive doesn't propagate to the final link in
    # NuttX flat-build.  target_link_options on a target outside this
    # CMake scope works as long as the target exists by the time the
    # link command is generated; nuttx_add_application above guarantees
    # that.
    if(OVE_ZERO_HEAP AND TARGET nuttx)
        include(${OVE_DIR}/cmake/OveZeroHeapAudit.cmake)
        # libc malloc family + NuttX kernel-mm allocator surface.
        ove_apply_zero_heap_wrap(nuttx
            EXTRA kmm_malloc kmm_zalloc kmm_calloc
                  kmm_realloc kmm_memalign kmm_free)
        # Forbid CONFIG_MM_KERNEL_HEAP split-mode pool (g_kmmheap).
        # g_mmheap is the irreducible NuttX kernel-mm region — accepted.
        ove_zero_heap_assert_no_kernel_alloc(nuttx
            RTOS NUTTX
            ELF_PATH ${CMAKE_BINARY_DIR}/nuttx)
    endif()

    # Link LVGL if built
    if(TARGET ove_lvgl)
        target_link_libraries(${_OVE_NX_TARGET} PRIVATE ove_lvgl)
    endif()
    # Link TFLM if built.  TFLite is compiled with -fno-exceptions -fno-rtti
    # so it does not need libstdc++.  NuttX already provides the minimal
    # C++ runtime helpers (operator new, __cxa_pure_virtual, etc.).
    if(TARGET ove_tflm)
        target_link_libraries(${_OVE_NX_TARGET} PRIVATE ove_tflm)
    endif()

    # NuttX link-order fix: Rust/Zig static libraries reference oveRTOS +
    # LVGL symbols. The NuttX linker processes libs left-to-right; ensure
    # the Rust/Zig lib can back-reference LVGL/oveRTOS by re-adding ove_lvgl
    # AFTER the Rust/Zig lib in the link command.
    if(OVE_APP_LANG STREQUAL "rust" OR OVE_APP_LANG STREQUAL "zig")
        if(TARGET ove_lvgl)
            target_link_libraries(${_OVE_NX_TARGET} PRIVATE ove_lvgl)
        endif()
        target_link_options(${_OVE_NX_TARGET} PRIVATE
            "LINKER:--undefined=ove_lvgl_lock")
    endif()

    message(STATUS "oveRTOS NuttX app registered: ${CONFIG_EXTERNAL_OVE_APP_PROGNAME}")
endmacro()
