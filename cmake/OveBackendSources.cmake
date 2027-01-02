# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later

# Archive order matters for weak and strong implementations.
set(OVE_BACKEND_SOURCES "${OVE_DIR}/src/ove_app.c")
macro(_ove_append_modules prefix)
    foreach(_ove_mod IN ITEMS ${ARGN})
        if(OVE_${_ove_mod})
            string(TOLOWER "${_ove_mod}" _ove_name)
            list(APPEND OVE_BACKEND_SOURCES "${prefix}_${_ove_name}.c")
        endif()
    endforeach()
endmacro()

_ove_append_modules("${OVE_DIR}/src/ove" SYNC EVENTGROUP QUEUE TIMER STREAM WORKQUEUE WATCHDOG)
if(OVE_FS OR OVE_BLOCK)
    list(APPEND OVE_BACKEND_SOURCES "${OVE_DIR}/src/ove_media.c")
endif()
_ove_append_modules("${OVE_DIR}/src/ove" FS BLOCK NET)
# Zephyr's libc and picolibc both provide malloc. Only the other engines wrap it.
if(OVE_ZERO_HEAP AND OVE_RTOS MATCHES "^(freertos|nuttx)$")
    list(APPEND OVE_BACKEND_SOURCES "${OVE_DIR}/backends/common/ove_heap_lock.c")
endif()
_ove_append_modules("${OVE_DIR}/src/ove" BOARD GPIO LED)
if(OVE_LVGL)
    list(APPEND OVE_BACKEND_SOURCES
        "${OVE_DIR}/src/ove_lvgl_indev.c"
        "${OVE_DIR}/src/ove_lvgl_text.c"
        "${OVE_DIR}/src/ove_lvgl_canvas.c"
        "${OVE_DIR}/src/ove_lvgl_assert.c")
endif()
_ove_append_modules("${OVE_DIR}/src/ove" PM UART SPI I2C I2S FB FT5336)
# In the NuttX app archive the weak stub can satisfy references before
# the linker reaches the board's board_init.c or AN500 Linux qemu_fb.c.
if(OVE_FB AND NOT (OVE_RTOS STREQUAL "nuttx" AND
                   (OVE_BOARD_STM32F746G_DISCO OR (OVE_BOARD_QEMU_MPS2_AN500 AND OVE_LINUX))))
    list(APPEND OVE_BACKEND_SOURCES "${OVE_DIR}/src/ove_fb_stub.c")
endif()

set(_ove_backend "${OVE_DIR}/backends/${OVE_RTOS}/${OVE_RTOS}")
if(OVE_RTOS)
    list(APPEND OVE_BACKEND_SOURCES "${_ove_backend}_thread.c")
    if(OVE_RTOS STREQUAL "freertos")
        if(OVE_ZERO_HEAP)
            list(APPEND OVE_BACKEND_SOURCES "${_ove_backend}_heap_lock.c")
        else()
            list(APPEND OVE_BACKEND_SOURCES "${_ove_backend}_libc_malloc.c")
        endif()
    elseif(OVE_RTOS STREQUAL "nuttx" AND OVE_ZERO_HEAP)
        list(APPEND OVE_BACKEND_SOURCES "${_ove_backend}_heap_lock.c" "${_ove_backend}_zh_reserved_heap.c")
    endif()
    set(_ove_modules SYNC AUDIO FS BLOCK CONSOLE TIME LVGL QUEUE TIMER EVENTGROUP
                 WORKQUEUE STREAM WATCHDOG NET PM)
    if(NOT OVE_RTOS STREQUAL "freertos")
        list(APPEND _ove_modules UART SPI I2C)
    endif()
    _ove_append_modules("${_ove_backend}" ${_ove_modules} GPIO BOARD)
    list(APPEND OVE_BACKEND_SOURCES "${_ove_backend}_irq.c")
    unset(_ove_modules)
endif()

if(OVE_SHELL)
    list(APPEND OVE_BACKEND_SOURCES "${OVE_DIR}/backends/common/ove_shell.c")
endif()
if(OVE_AUDIO)
    list(APPEND OVE_BACKEND_SOURCES "${OVE_DIR}/backends/common/ove_audio_graph.c"
                                    "${OVE_DIR}/backends/common/ove_audio_nodes.c")
endif()
if(OVE_NET_RX_READY_NOTIFY)
    list(APPEND OVE_BACKEND_SOURCES "${OVE_DIR}/backends/common/ove_net_ready.c")
endif()
if(OVE_NVS_FILES)
    list(APPEND OVE_BACKEND_SOURCES "${OVE_DIR}/backends/common/ove_nvs_fs.c")
elseif(OVE_NVS)
    list(APPEND OVE_BACKEND_SOURCES "${OVE_DIR}/backends/common/ove_nvs_ram.c")
endif()

if(OVE_LINUX)
    include("${OVE_DIR}/cmake/OveLxp.cmake")
    ove_configure_lxp()
endif()

if(OVE_THREAD_STATE_STATS AND OVE_RTOS)
    list(APPEND OVE_BACKEND_SOURCES "${_ove_backend}_state_stats.c")
endif()
if(OVE_TRACE_STREAM)
    list(APPEND OVE_BACKEND_SOURCES "${OVE_DIR}/backends/common/ove_trace_ring.c"
                                    "${OVE_DIR}/backends/common/ove_trace.c")
    if(OVE_RTOS)
        list(APPEND OVE_BACKEND_SOURCES "${_ove_backend}_trace.c")
    endif()
endif()
if(OVE_PROFILER)
    list(APPEND OVE_BACKEND_SOURCES "${OVE_DIR}/backends/common/ove_profiler_ring.c")
    if(OVE_RTOS MATCHES "^(freertos|zephyr)$")
        list(APPEND OVE_BACKEND_SOURCES "${OVE_DIR}/backends/common/ove_arm_backtrace.c")
    endif()
    if(OVE_RTOS)
        list(APPEND OVE_BACKEND_SOURCES "${_ove_backend}_profiler.c")
    endif()
endif()

# Common networking sources (platform-independent)
if(OVE_NET_TLS)
    list(APPEND OVE_BACKEND_SOURCES "${OVE_DIR}/backends/common/ove_net_tls.c")
    if(OVE_RTOS MATCHES "^(zephyr|nuttx)$")
        list(APPEND OVE_BACKEND_SOURCES "${_ove_backend}_entropy.c")
    endif()
endif()
if(OVE_NET_HTTP)
    list(APPEND OVE_BACKEND_SOURCES "${OVE_DIR}/backends/common/ove_net_http.c")
endif()
if(OVE_NET_MQTT)
    list(APPEND OVE_BACKEND_SOURCES "${OVE_DIR}/backends/common/ove_net_mqtt.c")
    list(APPEND OVE_BACKEND_SOURCES "${OVE_DIR}/backends/common/ove_mqtt_topic.c")
endif()
if(OVE_NET_HTTPD)
    # Bundle dashboard assets (gzip + xxd → C header) before compiling routes
    add_custom_command(
        OUTPUT "${OVE_DIR}/backends/common/ove_net_httpd_ui_gz.h"
        COMMAND bash "${OVE_DIR}/backends/common/httpd_ui/bundle.sh"
                "${OVE_DIR}/backends/common/ove_net_httpd_ui_gz.h"
        DEPENDS "${OVE_DIR}/backends/common/httpd_ui/index.html"
                "${OVE_DIR}/backends/common/httpd_ui/style.css"
                "${OVE_DIR}/backends/common/httpd_ui/app.js"
                "${OVE_DIR}/backends/common/httpd_ui/vendor/alpine.min.js"
        COMMENT "Bundling httpd dashboard assets"
    )
    add_custom_target(httpd_ui_bundle DEPENDS "${OVE_DIR}/backends/common/ove_net_httpd_ui_gz.h")
    list(APPEND OVE_BACKEND_SOURCES "${OVE_DIR}/backends/common/ove_net_httpd.c")
    list(APPEND OVE_BACKEND_SOURCES "${OVE_DIR}/backends/common/ove_net_httpd_routes.c")
endif()
if(OVE_NET_HTTPD_WS)
    list(APPEND OVE_BACKEND_SOURCES "${OVE_DIR}/backends/common/ove_net_httpd_ws.c")
    list(APPEND OVE_BACKEND_SOURCES "${OVE_DIR}/backends/common/ove_sha1.c")
    list(APPEND OVE_BACKEND_SOURCES "${OVE_DIR}/backends/common/ove_base64.c")
endif()
if(OVE_NET_SNTP)
    list(APPEND OVE_BACKEND_SOURCES "${OVE_DIR}/backends/common/ove_net_sntp.c")
endif()

# FreeRTOS bus drivers are MCU-specific.
if(OVE_RTOS STREQUAL "freertos")
    _ove_append_modules("${OVE_DIR}/drivers/freertos/stm32f7/stm32f7" UART SPI I2C I2S)
endif()
unset(_ove_backend)
unset(_ove_mod)
unset(_ove_name)
