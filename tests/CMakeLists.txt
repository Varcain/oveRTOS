# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
#
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.

cmake_minimum_required(VERSION 3.14)
project(ove_tests C)

# Emit compile_commands.json so `ove lint` can feed clang-tidy real -I/-D
# flags for the suite + backend sources.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# Strict warnings
add_compile_options(-Wall -Wextra -Werror -Wno-unused-parameter)

# Fetch CMocka
include(FetchContent)
FetchContent_Declare(
    cmocka
    GIT_REPOSITORY https://gitlab.com/cmocka/cmocka.git
    GIT_TAG        cmocka-1.1.7
)
set(WITH_EXAMPLES OFF CACHE BOOL "" FORCE)
set(UNIT_TESTING ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(cmocka)

# oveRTOS source paths
set(OVE_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/..)
set(OVE_INCLUDE ${OVE_ROOT}/include)
set(OVE_SRC ${OVE_ROOT}/src)

include(${OVE_ROOT}/cmake/OveLxp.cmake)
ove_resolve_lxp_dir("${OVE_ROOT}")
if(NOT EXISTS "${OVE_LXP_DIR}/include/lxp/lxp_rt_metrics.h")
    message(FATAL_ERROR
        "LXP sources not found at ${OVE_LXP_DIR} "
        "(missing include/lxp/lxp_rt_metrics.h). "
        "Run 'ove download' (or 'ove lxp --modify' / '--reset' in dev mode).")
endif()

# Include test helpers
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/OveTest.cmake)
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/OveCoverage.cmake)

# Fail configure early if the category lists drift from disk reality
# (file added but not listed, listed but missing, listed twice).
ove_test_validate_suite_membership(${CMAKE_CURRENT_SOURCE_DIR}/suites)

# Also fail if the cmake category lists drift from the runtime dispatch
# categories in framework/suites.inc (e.g. COMMON in one, STUB in the other).
ove_test_validate_suites_inc_parity(${CMAKE_CURRENT_SOURCE_DIR}/framework/suites.inc)

# Stub backend sources (direct-linked, no dispatcher layer)
set(POSIX_CORE_DIR ${OVE_ROOT}/tests/host/posix)
set(STUB_DIR ${CMAKE_CURRENT_SOURCE_DIR}/backends/stub)
set(STUB_SOURCES
    # Core POSIX (shared with real backend)
    ${POSIX_CORE_DIR}/posix_thread.c
    ${POSIX_CORE_DIR}/posix_sync.c
    ${OVE_SRC}/ove_sync.c
    ${POSIX_CORE_DIR}/posix_queue.c
    ${OVE_SRC}/ove_queue.c
    ${POSIX_CORE_DIR}/posix_timer.c
    ${OVE_SRC}/ove_timer.c
    ${POSIX_CORE_DIR}/posix_time.c
    ${POSIX_CORE_DIR}/posix_console.c
    ${POSIX_CORE_DIR}/posix_eventgroup.c
    ${OVE_SRC}/ove_eventgroup.c
    ${POSIX_CORE_DIR}/posix_workqueue.c
    ${OVE_SRC}/ove_watchdog.c
    ${OVE_SRC}/ove_workqueue.c
    ${POSIX_CORE_DIR}/posix_stream.c
    ${OVE_SRC}/ove_stream.c
    ${POSIX_CORE_DIR}/posix_watchdog.c
    ${OVE_ROOT}/backends/common/ove_nvs_ram.c
    ${OVE_ROOT}/backends/common/ove_shell.c
    ${POSIX_CORE_DIR}/posix_fs.c
    ${OVE_SRC}/ove_fs.c
    ${POSIX_CORE_DIR}/posix_block.c
    ${OVE_SRC}/ove_media.c
    ${OVE_SRC}/ove_block.c
    ${OVE_SRC}/ove_net.c
    ${POSIX_CORE_DIR}/posix_net.c
    # Async runtime substrate (compiled to no-ops when CONFIG_OVE_ASYNC=n).
    ${POSIX_CORE_DIR}/posix_irq.c
    # Shared BSP modules
    ${OVE_SRC}/ove_board.c
    ${OVE_SRC}/ove_gpio.c
    ${OVE_SRC}/ove_led.c
    # Audio graph engine (platform-independent)
    ${OVE_ROOT}/backends/common/ove_audio_graph.c
    ${OVE_ROOT}/backends/common/ove_audio_nodes.c
    # Host adapters for LXP's handle-based network port and thread snapshots.
    # The LXP module itself is tested in isolation in its repo. The oveRTOS host
    # test compiles only the provider gate used by the consumer-side storage glue.
    ${OVE_ROOT}/backends/common/lxp_ove_net_adapter.c
    ${OVE_ROOT}/backends/common/lxp_ove_storage_adapter.c
    ${OVE_LXP_DIR}/src/lxp_async_gate.c
    ${OVE_ROOT}/backends/common/ove_net_ready.c
    ${OVE_ROOT}/backends/common/lxp_ove_host.c
    ${OVE_ROOT}/backends/common/lxp_ove_observability.c
    ${OVE_ROOT}/backends/common/lxp_ove_rt_scope.c
    ${OVE_ROOT}/backends/common/lxp_ove_console.c
    ${OVE_ROOT}/backends/common/lxp_ove_console_native.c
    ${OVE_ROOT}/backends/common/ove_lxp_metrics.c
    ${OVE_LXP_DIR}/src/lxp_rt_metrics.c
    # Explicit thread-snapshot type translation at the oveRTOS/LXP boundary.
    ${OVE_ROOT}/backends/common/lxp_ove_thread_adapter.c
    # Heap-lock machinery: portable wrappers + stub-only weak __real_*
    # fallbacks (analogue of {freertos,zephyr,nuttx}_heap_lock.c).
    ${OVE_ROOT}/backends/common/ove_heap_lock.c
    ${STUB_DIR}/stub_heap_lock.c
    # Power management (platform-independent)
    ${OVE_SRC}/ove_pm.c
    # Headless stubs (display, HAL)
    ${STUB_DIR}/stub_gpio.c
    ${STUB_DIR}/stub_board.c
    ${STUB_DIR}/stub_pm.c
    # Bus-driver public API + stub HAL impls.  The .c files are gated
    # by CONFIG_OVE_{I2C,SPI,UART}, which is enabled per-target below
    # (kept off the global tests/ove_config.h to avoid disturbing the
    # Rust-bindings sizeof/alignof probe — same rationale as
    # CONFIG_OVE_NET).
    ${OVE_SRC}/ove_i2c.c
    ${OVE_SRC}/ove_spi.c
    ${OVE_SRC}/ove_uart.c
    ${STUB_DIR}/stub_i2c.c
    ${STUB_DIR}/stub_spi.c
    ${STUB_DIR}/stub_uart.c
    # App framework
    ${OVE_SRC}/ove_app.c
    # Networking helpers (SHA-1, Base64 for WebSocket/HTTPD tests)
    ${OVE_ROOT}/backends/common/ove_sha1.c
    ${OVE_ROOT}/backends/common/ove_base64.c
    # MQTT topic matcher (shared between production MQTT client and unit tests)
    ${OVE_ROOT}/backends/common/ove_mqtt_topic.c
)

# Test suite sources — list defined once in cmake/OveTest.cmake.
set(SUITE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/suites)
ove_test_all_suite_sources(SUITE_SOURCES ${SUITE_DIR})

# ove_add_stub_variant(<name> [compile_opts...])
# Declares a stub-test executable that shares STUB_SOURCES + SUITE_SOURCES
# but applies extra compile/link options (sanitizer, coverage, ...).
function(ove_add_stub_variant name)
    add_executable(${name}
        ${CMAKE_CURRENT_SOURCE_DIR}/stub_main.c
        ${STUB_SOURCES}
        ${SUITE_SOURCES}
    )
    target_include_directories(${name} PRIVATE
        ${OVE_INCLUDE}
        # lxp public headers — the adapter + test_lxp_adapter.c include lxp/lxp_net_ops.h.
        ${OVE_LXP_DIR}/include
        ${OVE_ROOT}/backends/common
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${POSIX_CORE_DIR}/include
        ${cmocka_SOURCE_DIR}/include
    )
    target_link_libraries(${name} PRIVATE cmocka-static pthread rt m)
    # Enable the socket / bus APIs for the stub test target only.  See
    # tests/ove_config.h for why this is per-target rather than global.
    target_compile_definitions(${name} PRIVATE
        CONFIG_OVE_NET=1
        # CONFIG_OVE_LINUX_NET gates the LXP net adapter
        # (backends/common/lxp_ove_net_adapter.c),
        # the one lxp-touching TU the host test compiles. The lxp module sources + their
        # LXP_ENABLE_* gates live in the lxp repo's own test build now, not here.
        CONFIG_OVE_LINUX_NET=1
        CONFIG_OVE_LINUX_LATENCY=1
        CONFIG_OVE_LINUX_FS=1
        CONFIG_OVE_BLOCK=1
        CONFIG_OVE_LINUX_BLOCK=1
        CONFIG_OVE_LINUX_BLOCK_WRITE=1
        CONFIG_OVE_LINUX_FS_SERVER_PERIOD_US=1000
        CONFIG_OVE_LINUX_FS_SERVER_BUDGET_US=300
        CONFIG_OVE_NET_RX_READY_NOTIFY=1
        LXP_ENABLE_RT_METRICS=1
        LXP_ENABLE_LATENCY=1
        CONFIG_OVE_I2C=1
        CONFIG_OVE_SPI=1
        CONFIG_OVE_UART=1
    )
    if(ARGN)
        target_compile_options(${name} PRIVATE ${ARGN})
        target_link_options(${name} PRIVATE ${ARGN})
    endif()
endfunction()

# --- Stub test target ---
ove_add_stub_variant(ove_test_stub)

# --- ASAN/UBSAN variant — catches UAFs, races-that-are-leaks, stack overflow,
#     UB like integer overflow/signed conversion surprises. Enable via:
#       cmake --build . --target ove_test_stub_asan && ./ove_test_stub_asan
option(OVE_TEST_BUILD_ASAN "Build ove_test_stub_asan with -fsanitize=address,undefined" ON)
if(OVE_TEST_BUILD_ASAN)
    ove_add_stub_variant(ove_test_stub_asan
        -fsanitize=address,undefined
        -fno-omit-frame-pointer
        -fno-sanitize-recover=all
        -g
    )
endif()

# --- Observability ring tests (tests/obs/) — standalone, no CMocka, so the
#     multi-producer cases also run under ThreadSanitizer. Uses its own
#     minimal ove_config.h from tests/obs/.
function(ove_add_obs_test name)
    add_executable(${name}
        ${CMAKE_CURRENT_SOURCE_DIR}/obs/test_trace_ring.c
        ${OVE_ROOT}/backends/common/ove_trace_ring.c
    )
    target_include_directories(${name} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/obs
        ${OVE_ROOT}/backends/common
    )
    target_compile_definitions(${name} PRIVATE _GNU_SOURCE)
    target_link_libraries(${name} PRIVATE pthread)
    if(ARGN)
        target_compile_options(${name} PRIVATE ${ARGN})
        target_link_options(${name} PRIVATE ${ARGN})
    endif()
endfunction()
ove_add_obs_test(ove_test_trace_ring)
# Cortex-M stack-scan unwinder on synthetic stacks (host-portable C).
add_executable(ove_test_arm_backtrace
    ${CMAKE_CURRENT_SOURCE_DIR}/obs/test_arm_backtrace.c
    ${OVE_ROOT}/backends/common/ove_arm_backtrace.c
)
target_include_directories(ove_test_arm_backtrace PRIVATE ${OVE_INCLUDE})
# Division-free Q32 scaling of the SysTick time sources vs exact division.
add_executable(ove_test_systick_q32 ${CMAKE_CURRENT_SOURCE_DIR}/obs/test_systick_q32.c)
target_include_directories(ove_test_systick_q32 PRIVATE ${OVE_ROOT}/backends/common)
# Synthetic timestamps exercise the shared statistics and JSON code on the host.
add_executable(ove_test_bench_stats
    benchmarks/test_stats.c
    benchmarks/c/src/bench_harness.c
    benchmarks/c/src/bench_output.c
    benchmarks/c/src/bench_workqueue.c
)
target_include_directories(ove_test_bench_stats PRIVATE
    ${OVE_INCLUDE} ${CMAKE_CURRENT_SOURCE_DIR} ${POSIX_CORE_DIR}/include
    ${OVE_ROOT}/backends/common benchmarks/c/include
)
target_compile_definitions(ove_test_bench_stats PRIVATE
    CONFIG_OVE_ZERO_HEAP=1
    _GNU_SOURCE CONFIG_OVE_BENCHMARK_WARMUP=0 CONFIG_OVE_BENCHMARK_PERCENTILES=1
    CONFIG_OVE_BENCHMARK_NOISE_AUDIT=1 CONFIG_OVE_BENCHMARK_OUTPUT_JSON=1
)
# Per-state snapshot the RTOS backends report from ove_thread_list().
add_executable(ove_test_state_track_read ${CMAKE_CURRENT_SOURCE_DIR}/obs/test_state_track_read.c)
target_include_directories(ove_test_state_track_read PRIVATE ${OVE_INCLUDE})
# Guest event backpressure and audio wire layout. The shim directory comes
# first, so its ove_config.h, ove/thread.h and semihosting.h are used.
add_executable(ove_test_sim_shm_backpressure ${CMAKE_CURRENT_SOURCE_DIR}/obs/test_sim_shm_backpressure.c)
target_include_directories(ove_test_sim_shm_backpressure PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/obs/sim_shm
    ${OVE_ROOT}/sim/src
    ${OVE_ROOT}/sim/include
    ${OVE_INCLUDE}
    ${cmocka_SOURCE_DIR}/include
)
target_link_libraries(ove_test_sim_shm_backpressure PRIVATE cmocka-static)
# Exercise each simulator audio driver with the real graph and POSIX threads.
foreach(driver IN ITEMS qemu sim)
    set(target ove_test_${driver}_audio)
    add_executable(${target} obs/test_sim_audio.c
        ${OVE_ROOT}/backends/common/ove_audio_graph.c
        ${POSIX_CORE_DIR}/posix_thread.c
        ${POSIX_CORE_DIR}/posix_time.c
        ${POSIX_CORE_DIR}/posix_irq.c)
    target_include_directories(${target} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR} ${POSIX_CORE_DIR}/include ${OVE_INCLUDE}
        ${OVE_ROOT}/backends/common ${OVE_ROOT}/sim/include ${OVE_ROOT}/sim/src
        ${cmocka_SOURCE_DIR}/include)
    target_link_libraries(${target} PRIVATE cmocka-static pthread)
endforeach()
target_compile_definitions(ove_test_qemu_audio PRIVATE TEST_QEMU_AUDIO)
target_include_directories(ove_test_qemu_audio PRIVATE ${OVE_ROOT}/boards/qemu-mps2-an500/src)
target_sources(ove_test_sim_audio PRIVATE ${OVE_ROOT}/sim/hal/sim_audio.c
    ${OVE_ROOT}/sim/src/ove_sim_registry.c)
# Thread snapshots calculate CPU load from consecutive running-time samples.
add_executable(ove_test_sim_debug_cpu obs/test_sim_debug_cpu.c)
target_include_directories(ove_test_sim_debug_cpu PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${POSIX_CORE_DIR}/include
    ${OVE_INCLUDE}
    ${OVE_ROOT}/sim/include
    ${cmocka_SOURCE_DIR}/include
)
target_link_libraries(ove_test_sim_debug_cpu PRIVATE cmocka-static)
# Profiler drain against a transport that refuses events: refused samples
# are reported once and stay out of the ring's overflow counter.
add_executable(ove_test_sim_profiler_refused
    ${CMAKE_CURRENT_SOURCE_DIR}/obs/test_sim_profiler_refused.c
    ${OVE_ROOT}/sim/hal/sim_profiler.c
    ${OVE_ROOT}/backends/common/ove_profiler_ring.c
)
target_include_directories(ove_test_sim_profiler_refused PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/obs/sim_profiler
    ${OVE_INCLUDE}
    ${OVE_ROOT}/sim/include
    ${OVE_ROOT}/backends/common
)
# Trace drain against a refusing transport, including overflow and descriptors.
add_executable(ove_test_sim_trace_refused
    ${CMAKE_CURRENT_SOURCE_DIR}/obs/test_sim_trace_refused.c
    ${OVE_ROOT}/sim/hal/sim_trace.c
    ${OVE_ROOT}/backends/common/ove_trace_ring.c
)
target_compile_definitions(ove_test_sim_trace_refused PRIVATE CONFIG_OVE_TRACE_RING_SIZE=384)
target_include_directories(ove_test_sim_trace_refused PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/obs
    ${OVE_INCLUDE}
    ${OVE_ROOT}/sim/include
    ${OVE_ROOT}/backends/common
)
# Kernel-thread state table. Use the shim for ove/thread.h.
add_executable(ove_test_trace_kthread
    ${CMAKE_CURRENT_SOURCE_DIR}/obs/test_trace_kthread.c
    ${OVE_ROOT}/backends/common/ove_trace.c
)
target_include_directories(ove_test_trace_kthread PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/obs/trace_kthread
    ${CMAKE_CURRENT_SOURCE_DIR}/obs
    ${OVE_INCLUDE}
    ${OVE_ROOT}/backends/common
)
add_executable(ove_test_nuttx_note
    ${CMAKE_CURRENT_SOURCE_DIR}/obs/test_nuttx_note.c
    ${OVE_ROOT}/backends/common/ove_trace.c
)
target_include_directories(ove_test_nuttx_note PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/obs/trace_kthread
    ${CMAKE_CURRENT_SOURCE_DIR}/obs
    ${OVE_INCLUDE}
    ${OVE_ROOT}/backends/common
    ${OVE_ROOT}/backends/nuttx
)
target_compile_definitions(ove_test_nuttx_note PRIVATE CONFIG_OVE_THREAD_STATE_STATS=1)

add_executable(ove_test_nuttx_profiler obs/test_nuttx_profiler.c)
target_include_directories(ove_test_nuttx_profiler PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/obs/nuttx_profiler
    ${CMAKE_CURRENT_SOURCE_DIR}/obs/trace_kthread
    ${OVE_INCLUDE}
    ${OVE_ROOT}/backends/common
    ${OVE_ROOT}/backends/nuttx
)

add_executable(ove_test_trace_api
    ${CMAKE_CURRENT_SOURCE_DIR}/obs/test_trace_api.c
    ${OVE_ROOT}/backends/common/ove_trace.c
    ${OVE_ROOT}/backends/common/ove_trace_ring.c
)
target_include_directories(ove_test_trace_api PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/obs/trace_kthread
    ${CMAKE_CURRENT_SOURCE_DIR}/obs
    ${OVE_INCLUDE}
    ${OVE_ROOT}/backends/common
)
target_compile_definitions(ove_test_trace_api PRIVATE CONFIG_OVE_TRACE_MARKERS=1)

enable_language(CXX)
add_executable(ove_test_trace_cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/obs/test_trace_cpp.cpp
    ${OVE_ROOT}/backends/common/ove_trace.c
    ${OVE_ROOT}/backends/common/ove_trace_ring.c
)
target_include_directories(ove_test_trace_cpp PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/obs/trace_kthread
    ${CMAKE_CURRENT_SOURCE_DIR}/obs
    ${OVE_INCLUDE}
    ${OVE_ROOT}/backends/common
    ${OVE_ROOT}/bindings/cpp
)
target_compile_definitions(ove_test_trace_cpp PRIVATE CONFIG_OVE_TRACE_MARKERS=1)
target_compile_features(ove_test_trace_cpp PRIVATE cxx_std_17)

option(OVE_TEST_BUILD_TSAN "Build ThreadSanitizer tests" ON)
# TSan cannot share a binary with ASan or MSan: when the whole tree is
# configured with either (make test-stub-sanitize, test-stub-msan), skip
# the TSan variant instead of failing the build.
set(OVE_TEST_TSAN_ACTIVE ${OVE_TEST_BUILD_TSAN})
if(CMAKE_C_FLAGS MATCHES "-fsanitize=[^ ]*(address|memory)")
    set(OVE_TEST_TSAN_ACTIVE OFF)
endif()
if(OVE_TEST_TSAN_ACTIVE)
    ove_add_obs_test(ove_test_trace_ring_tsan -fsanitize=thread -O1 -g)
    add_executable(ove_test_timer_init_tsan
        ${POSIX_CORE_DIR}/test_timer_init.c
        ${POSIX_CORE_DIR}/posix_timer.c
        ${POSIX_CORE_DIR}/posix_irq.c
    )
    target_include_directories(ove_test_timer_init_tsan PRIVATE
        ${OVE_INCLUDE}
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${POSIX_CORE_DIR}/include
    )
    target_compile_options(ove_test_timer_init_tsan PRIVATE -fsanitize=thread -O1 -g)
    target_link_options(ove_test_timer_init_tsan PRIVATE -fsanitize=thread)
    target_link_libraries(ove_test_timer_init_tsan PRIVATE pthread)
endif()

# Deterministic preemption of the trace ring push: trace_ring_preempt.c
# builds the ring with a hook before every atomic load, so the test can
# run a nested push and drain at an exact point of one push.
add_executable(ove_test_trace_ring_preempt
    ${CMAKE_CURRENT_SOURCE_DIR}/obs/test_trace_ring_preempt.c
    ${CMAKE_CURRENT_SOURCE_DIR}/obs/trace_ring_preempt.c
)
target_include_directories(ove_test_trace_ring_preempt PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/obs
    ${OVE_ROOT}/backends/common
)
target_compile_definitions(ove_test_trace_ring_preempt PRIVATE CONFIG_OVE_TRACE_RING_SIZE=8)

# --- Coverage variant — gcov instrumentation for the `coverage` target. ---
# Two binaries share the same gcov tree: the default (heap-allocated *_create
# path) and a CONFIG_OVE_ZERO_HEAP twin that routes ove_test_*_create() through
# the static-storage *_init() APIs in tests/framework/ove_test.h. Without the
# zero-heap twin, half the sync/queue/timer/workqueue/stream/eventgroup init
# surface stays untouched in the report.
option(OVE_TEST_BUILD_COVERAGE "Build ove_test_stub_coverage with --coverage" OFF)
if(OVE_TEST_BUILD_COVERAGE)
    # Keep gcov counters consistent when threads execute the same code.
    ove_add_stub_variant(ove_test_stub_coverage --coverage -fprofile-update=atomic -O0 -g)
    ove_add_stub_variant(ove_test_stub_coverage_zh --coverage -fprofile-update=atomic -O0 -g)
    target_compile_definitions(ove_test_stub_coverage_zh PRIVATE CONFIG_OVE_ZERO_HEAP=1)
endif()

# --- TLS client tests (ove_test_net_tls) ---
# The HTTP and MQTT clients and the shared TLS layer against an in-process
# mbedTLS server (tests/net_tls).  A separate binary so CONFIG_OVE_NET_TLS
# and friends stay off the global tests/ove_config.h, built with ASan so a
# TLS session outliving its storage is caught.  mbedTLS comes from
# dl/mbedtls after `make download`, otherwise from upstream at the
# manifest's tag (CI fetches cmocka the same way).
option(OVE_TEST_BUILD_NET_TLS "Build ove_test_net_tls (needs mbedTLS)" ON)
option(OVE_TEST_BUILD_MQTT "Build production MQTT lifecycle tests" ON)
# Sanitizer builds of this tree set their own -fsanitize flags, which ASan
# here would clash with; the plain stub build runs these tests.
if(OVE_TEST_BUILD_NET_TLS OR OVE_TEST_BUILD_MQTT)
    set(OVE_TEST_MBEDTLS_DIR ${OVE_ROOT}/dl/mbedtls)
    if(NOT EXISTS ${OVE_TEST_MBEDTLS_DIR}/library/ssl_tls.c)
        FetchContent_Declare(
            ove_test_mbedtls
            GIT_REPOSITORY https://github.com/Mbed-TLS/mbedtls.git
            GIT_TAG        v3.6.6 # keep in step with manifest.yaml's mbedtls
            GIT_SHALLOW    TRUE
            GIT_SUBMODULES ""
            # Sources only: built below with the oveRTOS user config.
            SOURCE_SUBDIR  ove-no-cmake
            # .../mbedtls, where ove_build_mbedtls() looks (below).
            SOURCE_DIR     ${CMAKE_BINARY_DIR}/_deps/dl/mbedtls
        )
        FetchContent_MakeAvailable(ove_test_mbedtls)
        set(OVE_TEST_MBEDTLS_DIR ${ove_test_mbedtls_SOURCE_DIR})
    endif()

endif()

if(OVE_TEST_BUILD_NET_TLS AND NOT CMAKE_C_FLAGS MATCHES "-fsanitize")
    file(GLOB OVE_TEST_MBEDTLS_SRC CONFIGURE_DEPENDS ${OVE_TEST_MBEDTLS_DIR}/library/*.c)
    add_library(ove_test_mbedtls STATIC ${OVE_TEST_MBEDTLS_SRC})
    # SYSTEM: clang-tidy (make lint) reads this build and should not
    # analyse mbedTLS's own headers.
    target_include_directories(ove_test_mbedtls SYSTEM PUBLIC ${OVE_TEST_MBEDTLS_DIR}/include)
    target_include_directories(ove_test_mbedtls PUBLIC ${OVE_ROOT}/config/mbedtls)
    target_include_directories(ove_test_mbedtls PRIVATE ${OVE_TEST_MBEDTLS_DIR}/library)
    target_compile_definitions(ove_test_mbedtls PUBLIC
        "MBEDTLS_USER_CONFIG_FILE=\"ove_mbedtls_config.h\""
    )
    target_compile_options(ove_test_mbedtls PRIVATE -w)

    set(OVE_TEST_NET_TLS_SAN -fsanitize=address,undefined -fno-omit-frame-pointer
        -fno-sanitize-recover=all -g)
    add_executable(ove_test_net_tls
        ${CMAKE_CURRENT_SOURCE_DIR}/net_tls/test_net_tls.c
        ${POSIX_CORE_DIR}/posix_net.c
        ${POSIX_CORE_DIR}/posix_thread.c
        ${POSIX_CORE_DIR}/posix_time.c
        ${POSIX_CORE_DIR}/posix_irq.c
        ${POSIX_CORE_DIR}/posix_console.c
        ${POSIX_CORE_DIR}/posix_sync.c
        ${OVE_SRC}/ove_net.c
        ${OVE_ROOT}/backends/common/ove_net_tls.c
        ${OVE_ROOT}/backends/common/ove_net_http.c
        ${OVE_ROOT}/backends/common/ove_net_mqtt.c
        ${OVE_ROOT}/backends/common/ove_mqtt_topic.c
    )
    target_include_directories(ove_test_net_tls PRIVATE
        ${OVE_INCLUDE}
        ${OVE_ROOT}/backends/common
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${POSIX_CORE_DIR}/include
        ${cmocka_SOURCE_DIR}/include
    )
    target_compile_definitions(ove_test_net_tls PRIVATE
        CONFIG_OVE_NET=1
        CONFIG_OVE_SYNC=1
        CONFIG_OVE_NET_TLS=1
        CONFIG_OVE_NET_HTTP=1
        CONFIG_OVE_NET_HTTP_MAX_RESPONSE=8192
        CONFIG_OVE_NET_MQTT=1
        CONFIG_OVE_NET_MQTT_TX_BUF=8192
        CONFIG_OVE_NET_SNTP=1
        "OVE_TEST_TLS_PKI_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/net_tls/pki\""
    )
    target_compile_options(ove_test_net_tls PRIVATE ${OVE_TEST_NET_TLS_SAN})
    target_link_options(ove_test_net_tls PRIVATE ${OVE_TEST_NET_TLS_SAN} "LINKER:--wrap=ove_tls_init")
    target_link_libraries(ove_test_net_tls PRIVATE ove_test_mbedtls cmocka-static pthread)

    # Zero-heap: mbedTLS as zero-heap firmware builds it, the TLS layer with
    # -Werror against its headers as found there (not as SYSTEM headers,
    # which hide warnings such as a macro redefinition), and pool exhaustion
    # checked end to end.  Out of compile_commands.json: clang-tidy
    # (make lint) would analyse mbedTLS's headers through it.
    function(ove_test_add_net_tls_zh)
        set(OVE_DIR ${OVE_ROOT})
        get_filename_component(OVE_DL_DIR ${OVE_TEST_MBEDTLS_DIR} DIRECTORY)
        set(OVE_ZERO_HEAP ON)
        include(${OVE_ROOT}/cmake/OveMbedtls.cmake)
        ove_build_mbedtls()
        set_target_properties(ove_mbedtls PROPERTIES EXPORT_COMPILE_COMMANDS OFF)

        add_executable(ove_test_net_tls_zh
            ${CMAKE_CURRENT_SOURCE_DIR}/net_tls/test_net_tls_zh.c
            ${POSIX_CORE_DIR}/posix_net.c
            ${POSIX_CORE_DIR}/posix_time.c
            ${POSIX_CORE_DIR}/posix_irq.c
            ${POSIX_CORE_DIR}/posix_console.c
            ${POSIX_CORE_DIR}/posix_sync.c
            ${OVE_SRC}/ove_net.c
            ${OVE_ROOT}/backends/common/ove_net_tls.c
            ${OVE_ROOT}/backends/common/ove_net_mqtt.c
            ${OVE_ROOT}/backends/common/ove_mqtt_topic.c
        )
        target_include_directories(ove_test_net_tls_zh PRIVATE
            ${OVE_INCLUDE}
            ${OVE_ROOT}/backends/common
            ${CMAKE_CURRENT_SOURCE_DIR}
            ${POSIX_CORE_DIR}/include
            ${cmocka_SOURCE_DIR}/include
        )
        target_compile_definitions(ove_test_net_tls_zh PRIVATE
            CONFIG_OVE_ZERO_HEAP=1
            CONFIG_OVE_NET=1
            CONFIG_OVE_SYNC=1
            CONFIG_OVE_NET_TLS=1
            CONFIG_OVE_NET_MQTT=1
            CONFIG_OVE_NET_MQTT_RX_BUF=1024
            CONFIG_OVE_NET_MQTT_TX_BUF=512
            # Larger than the default: the sweep hands a session one
            # contiguous run, the concurrency test runs four sessions from
            # the one pool, and the host's 64-bit structures are larger.
            CONFIG_OVE_NET_TLS_HEAP_SIZE=262144
            CONFIG_OVE_NET_SNTP=1
            "OVE_TEST_TLS_PKI_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/net_tls/pki\""
        )
        target_compile_options(ove_test_net_tls_zh PRIVATE
            -Wall -Wextra -Werror ${OVE_TEST_NET_TLS_SAN})
        target_link_options(ove_test_net_tls_zh PRIVATE ${OVE_TEST_NET_TLS_SAN})
        target_link_libraries(ove_test_net_tls_zh PRIVATE ove_mbedtls cmocka-static pthread)
        set_target_properties(ove_test_net_tls_zh PROPERTIES EXPORT_COMPILE_COMMANDS OFF)
    endfunction()
    ove_test_add_net_tls_zh()
    foreach(target ove_test_net_tls ove_test_net_tls_zh)
        foreach(call setup handshake read write close_notify)
            target_link_options(${target} PRIVATE "LINKER:--wrap=mbedtls_ssl_${call}")
        endforeach()
    endforeach()
endif()

# --- CTest registration ---
enable_testing()
add_executable(ove_test_watchdog_claim host/test_watchdog_claim.c ${OVE_SRC}/ove_watchdog.c)
target_include_directories(ove_test_watchdog_claim PRIVATE
    ${OVE_INCLUDE} ${OVE_ROOT}/backends/common ${CMAKE_CURRENT_SOURCE_DIR} ${POSIX_CORE_DIR}/include)
add_test(NAME ove_watchdog_claim COMMAND ove_test_watchdog_claim)
add_executable(ove_test_gpio_irq host/test_gpio_irq.c ${OVE_SRC}/ove_gpio.c ${STUB_DIR}/stub_gpio.c)
target_include_directories(ove_test_gpio_irq PRIVATE
    ${OVE_INCLUDE} ${OVE_ROOT}/backends/common ${CMAKE_CURRENT_SOURCE_DIR} ${POSIX_CORE_DIR}/include)
target_link_libraries(ove_test_gpio_irq PRIVATE pthread)
target_link_options(ove_test_gpio_irq PRIVATE "LINKER:--wrap=ove_hal_gpio_irq_hw_enable")
add_test(NAME ove_gpio_irq COMMAND ove_test_gpio_irq)
set_tests_properties(ove_gpio_irq PROPERTIES TIMEOUT 5)
add_test(NAME ove_stub_tests COMMAND ove_test_stub)
add_test(NAME ove_trace_ring COMMAND ove_test_trace_ring)
add_test(NAME ove_trace_ring_preempt COMMAND ove_test_trace_ring_preempt)
add_test(NAME ove_arm_backtrace COMMAND ove_test_arm_backtrace)
add_test(NAME ove_systick_q32 COMMAND ove_test_systick_q32)
add_test(NAME ove_bench_stats COMMAND ove_test_bench_stats)
add_test(NAME ove_state_track_read COMMAND ove_test_state_track_read)
add_test(NAME ove_sim_shm_backpressure COMMAND ove_test_sim_shm_backpressure)
add_test(NAME ove_qemu_audio COMMAND ove_test_qemu_audio)
add_test(NAME ove_sim_audio COMMAND ove_test_sim_audio)
set_tests_properties(ove_qemu_audio ove_sim_audio PROPERTIES TIMEOUT 15)
add_test(NAME ove_sim_debug_cpu COMMAND ove_test_sim_debug_cpu)
add_test(NAME ove_sim_profiler_refused COMMAND ove_test_sim_profiler_refused)
add_test(NAME ove_sim_trace_refused COMMAND ove_test_sim_trace_refused)
add_test(NAME ove_trace_kthread COMMAND ove_test_trace_kthread)
add_test(NAME ove_nuttx_note COMMAND ove_test_nuttx_note)
add_test(NAME ove_nuttx_profiler COMMAND ove_test_nuttx_profiler)
add_test(NAME ove_trace_api COMMAND ove_test_trace_api)
add_test(NAME ove_trace_cpp COMMAND ove_test_trace_cpp)
if(OVE_TEST_TSAN_ACTIVE)
    add_test(NAME ove_trace_ring_tsan COMMAND ove_test_trace_ring_tsan)
    add_test(NAME ove_timer_init_tsan COMMAND ove_test_timer_init_tsan)
    set_tests_properties(ove_timer_init_tsan PROPERTIES TIMEOUT 15)
    set_tests_properties(ove_trace_ring_tsan ove_timer_init_tsan PROPERTIES
        ENVIRONMENT "TSAN_OPTIONS=halt_on_error=1")
endif()

# Production MQTT lifecycle with scripted transport/allocator dependencies.
if(OVE_TEST_BUILD_MQTT)
    add_subdirectory(net_mqtt)
endif()

add_subdirectory(audio_native)
add_subdirectory(bus_cpp)
add_subdirectory(uart_native)
add_subdirectory(spi_native)
add_subdirectory(i2c_native)
add_subdirectory(i2c_async_native)
add_subdirectory(spi_async_native)

# --- httpd WebSocket connection lifetime (ove_test_httpd_ws) ---
# The real httpd and WebSocket server on the POSIX socket backend, driven by
# raw-socket clients.  Its own ove_config.h (tests/net_httpd) keeps the
# server, built-in routes and shell without audio, LVGL or the Linux
# personality.
add_executable(ove_test_httpd_ws
    ${CMAKE_CURRENT_SOURCE_DIR}/net_httpd/test_httpd_ws.c
    ${POSIX_CORE_DIR}/posix_net.c
    ${POSIX_CORE_DIR}/posix_time.c
    ${POSIX_CORE_DIR}/posix_irq.c
    ${POSIX_CORE_DIR}/posix_console.c
    ${POSIX_CORE_DIR}/posix_sync.c
    ${POSIX_CORE_DIR}/posix_thread.c
    ${OVE_SRC}/ove_sync.c
    ${OVE_SRC}/ove_net.c
    ${OVE_SRC}/ove_board.c
    ${OVE_SRC}/ove_gpio.c
    ${OVE_SRC}/ove_led.c
    ${STUB_DIR}/stub_gpio.c
    ${STUB_DIR}/stub_board.c
    ${OVE_ROOT}/backends/common/ove_net_httpd.c
    ${OVE_ROOT}/backends/common/ove_net_httpd_ws.c
    ${OVE_ROOT}/backends/common/ove_net_httpd_routes.c
    ${OVE_ROOT}/backends/common/ove_shell.c
    ${OVE_ROOT}/backends/common/ove_sha1.c
    ${OVE_ROOT}/backends/common/ove_base64.c
)
target_include_directories(ove_test_httpd_ws BEFORE PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/net_httpd
)
target_include_directories(ove_test_httpd_ws PRIVATE
    ${OVE_INCLUDE}
    ${OVE_ROOT}/backends/common
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${POSIX_CORE_DIR}/include
    ${cmocka_SOURCE_DIR}/include
)
target_link_libraries(ove_test_httpd_ws PRIVATE cmocka-static pthread rt m)
target_link_options(ove_test_httpd_ws PRIVATE "LINKER:--wrap=ove_socket_send")
add_test(NAME ove_test_httpd_ws COMMAND ove_test_httpd_ws)

if(TARGET ove_test_net_tls)
    add_test(NAME ove_net_tls_tests COMMAND ove_test_net_tls)
    add_test(NAME ove_net_tls_zh_tests COMMAND ove_test_net_tls_zh)
endif()
add_test(NAME ove_arm_float_abi_cmake
    COMMAND ${CMAKE_COMMAND}
        -DOVE_ROOT=${OVE_ROOT}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/TestArmFloatAbi.cmake)
add_test(NAME ove_build_type_cmake
    COMMAND ${CMAKE_COMMAND}
        -DOVE_ROOT=${OVE_ROOT}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/TestBuildType.cmake)
foreach(_sizes_variant make ninja)
    set(_sizes_generator "Unix Makefiles")
    if(_sizes_variant STREQUAL "ninja")
        set(_sizes_generator "Ninja")
    endif()
    add_test(NAME ove_binding_sizes_${_sizes_variant}_cmake
        COMMAND ${CMAKE_COMMAND}
            -DOVE_ROOT=${OVE_ROOT}
            "-DTEST_GENERATOR=${_sizes_generator}"
            -DTEST_VARIANT=${_sizes_variant}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/TestBindingStorageSizes.cmake)
    set_tests_properties(ove_binding_sizes_${_sizes_variant}_cmake PROPERTIES
        TIMEOUT 180 SKIP_REGULAR_EXPRESSION "SKIP:")
endforeach()
add_test(NAME ove_backend_filter_cmake
    COMMAND ${CMAKE_COMMAND}
        -DOVE_ROOT=${OVE_ROOT}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/TestBackendFilter.cmake)
if(OVE_TEST_BUILD_ASAN)
    add_test(NAME ove_stub_tests_asan COMMAND ove_test_stub_asan)
    # libasan's leak-detector is noisy against CMocka's intentional allocations
    # in the suite group teardown; default to off and let CI flip it back on.
    set_tests_properties(ove_stub_tests_asan PROPERTIES
        ENVIRONMENT "ASAN_OPTIONS=detect_leaks=0:abort_on_error=1:print_stats=0")
endif()

# --- JUnit XML harness for CI ---
# Two independent XMLs are produced:
#   1. CMocka per-test XML: fine-grained pass/fail for every assert group.
#      CMocka 1.1.7 expands %g in CMOCKA_XML_FILE to the group-array name.
#      Our suites currently all use the C array name `tests`, so every
#      group overwrites the same file and only the *last* suite's XML
#      survives; that is good enough for CI pass/fail signal but not for
#      coverage-style reporting. Renaming the arrays is Tier 3 work.
#   2. CTest-level JUnit (requires CMake 3.21+): one case per ctest entry,
#      always usable, coarse-grained.
set(OVE_TEST_JUNIT_DIR ${CMAKE_BINARY_DIR}/junit)
add_custom_target(junit
    COMMAND ${CMAKE_COMMAND} -E rm -rf ${OVE_TEST_JUNIT_DIR}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${OVE_TEST_JUNIT_DIR}
    COMMAND ${CMAKE_COMMAND} -E env
        CMOCKA_MESSAGE_OUTPUT=xml
        CMOCKA_XML_FILE=${OVE_TEST_JUNIT_DIR}/cmocka_%g.xml
        $<TARGET_FILE:ove_test_stub>
    DEPENDS ove_test_stub
    COMMENT "Running ove_test_stub with CMocka XML output -> ${OVE_TEST_JUNIT_DIR}"
    USES_TERMINAL
)
if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.21)
    add_custom_target(junit-ctest
        COMMAND ${CMAKE_COMMAND} -E make_directory ${OVE_TEST_JUNIT_DIR}
        COMMAND ${CMAKE_CTEST_COMMAND} --output-on-failure
                --output-junit ${OVE_TEST_JUNIT_DIR}/ctest.xml
        DEPENDS ove_test_stub
        COMMENT "Running CTest with JUnit output -> ${OVE_TEST_JUNIT_DIR}/ctest.xml"
        USES_TERMINAL
    )
endif()

# --- Coverage report ---
if(OVE_TEST_BUILD_COVERAGE)
    ove_test_coverage_report(stub
        ove_test_stub_coverage
        ove_test_stub_coverage_zh)
endif()

# Native file-key composition uses the selected directory's actual byte count.
foreach(_nvs_variant default custom full)
    set(_nvs_prefix "/nvs")
    if(_nvs_variant STREQUAL "custom")
        set(_nvs_prefix "/tmp/ove-nvs")
    elseif(_nvs_variant STREQUAL "full")
        string(REPEAT "p" 94 _nvs_prefix)
    endif()
    add_executable(ove_test_nvs_${_nvs_variant}
        ${CMAKE_CURRENT_SOURCE_DIR}/rust_strings/test_nvs_limits.c
        ${OVE_ROOT}/backends/common/ove_nvs_fs.c)
    target_include_directories(ove_test_nvs_${_nvs_variant} PRIVATE
        ${OVE_INCLUDE} ${OVE_ROOT}/backends/common ${CMAKE_CURRENT_SOURCE_DIR}
        ${POSIX_CORE_DIR}/include)
    target_compile_definitions(ove_test_nvs_${_nvs_variant} PRIVATE
        OVE_NVS_FS_DIR="${_nvs_prefix}" OVE_TEST_NVS_PREFIX="${_nvs_prefix}")
    target_compile_options(ove_test_nvs_${_nvs_variant} PRIVATE -UNDEBUG)
    add_test(NAME ove_nvs_${_nvs_variant}_limits COMMAND ove_test_nvs_${_nvs_variant})
endforeach()
