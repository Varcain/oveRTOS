#!/bin/sh
# Copyright (C) 2027 Kamil Lulko <kamil.lulko@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later
# Run from the repository root with the STM32CubeF7 checkout as argument.
set -eu
sdk=${1:?expected STM32CubeF7 path}/Drivers
h=output/tests/i2s-native
mkdir -p "$h"
echo '#define CONFIG_OVE_I2S 1
#define CONFIG_OVE_RTOS_FREERTOS 1' >"$h/ove_config.h"
echo '#define OVE_AUDIO_CODEC_I2C_ADDR 0x1a' >"$h/board_desc.h"
for f in semphr task queue timers event_groups stream_buffer; do
    echo '#include "FreeRTOS.h"' >"$h/$f.h"
done
cp tests/spi_native/sdk/FreeRTOS.h "$h/"
for mode in heap zero; do
    if [ "$mode" = zero ]; then echo '#define CONFIG_OVE_ZERO_HEAP 1' >>"$h/ove_config.h"; fi
    ${CC:-cc} ${CFLAGS:-} -UNDEBUG -ffunction-sections -Wl,--gc-sections,--wrap=malloc -DpvPortMalloc=malloc \
        -Wl,--wrap=HAL_SAI_Init,--wrap=HAL_SAI_DeInit,--wrap=HAL_SAI_DMAResume \
        -DvPortFree=free -include stdlib.h -DSTM32F746xx=1 -DUSE_HAL_DRIVER=1 \
        -I"$h" -Iinclude -Idrivers/freertos/stm32f7 -Ibackends/freertos/include \
        -Ibackends/common -isystem "$sdk/CMSIS/Include" \
        -isystem "$sdk/CMSIS/Device/ST/STM32F7xx/Include" \
        -isystem "$sdk/STM32F7xx_HAL_Driver/Inc" -isystem "$sdk/BSP/STM32746G-Discovery" \
        -isystem "$sdk/BSP/Components/wm8994" tests/i2s_native/setup.c src/ove_i2s.c \
        -Wno-pointer-to-int-cast "$sdk/STM32F7xx_HAL_Driver/Src/stm32f7xx_hal_sai.c" \
        -o "$h/$mode"
    "$h/$mode"
done
