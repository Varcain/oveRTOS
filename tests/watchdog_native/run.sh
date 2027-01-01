#!/bin/sh
# Copyright (C) 2027 Kamil Lulko <kamil.lulko@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later
# Run from the repository root with the STM32CubeF7 checkout as argument.
set -eu
sdk=${1:?expected STM32CubeF7 path}/Drivers
h=output/tests/watchdog-native
mkdir -p "$h"
echo '#define CONFIG_OVE_WATCHDOG 1
#define CONFIG_OVE_RTOS_FREERTOS 1' >"$h/ove_config.h"
for f in semphr task queue timers event_groups stream_buffer; do
    echo '#include "FreeRTOS.h"' >"$h/$f.h"
done
cp tests/spi_native/sdk/FreeRTOS.h "$h/"
status=0
for mode in heap zero; do
    if [ "$mode" = zero ]; then echo '#define CONFIG_OVE_ZERO_HEAP 1' >>"$h/ove_config.h"; fi
    ${CC:-cc} ${CFLAGS:-} -UNDEBUG -ffunction-sections -Wl,--gc-sections \
        -DSTM32F746xx=1 -DUSE_HAL_DRIVER=1 -I"$h" -Iinclude -Idrivers/freertos/stm32f7 \
        -Ibackends/freertos/include -Ibackends/common -isystem "$sdk/CMSIS/Include" \
        -isystem "$sdk/CMSIS/Device/ST/STM32F7xx/Include" \
        -isystem "$sdk/STM32F7xx_HAL_Driver/Inc" tests/watchdog_native/setup.c \
        src/ove_watchdog.c backends/freertos/freertos_watchdog.c -o "$h/$mode"
    echo "STM32F746 IWDG ($mode)"
    "$h/$mode" || status=1
done
exit "$status"
