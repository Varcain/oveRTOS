# I2S — Audio Bus Driver

Header: `ove/i2s.h` | Kconfig: `CONFIG_OVE_I2S`

## Overview

I2S / SAI master driver for DMA-based audio streaming. Uses double-buffered
(ping-pong) DMA with half-buffer completion callbacks delivered from ISR
context, enabling continuous low-latency capture and playback.

The codec attached to the bus is **not** initialised by this driver — codec
bring-up is board-specific and is normally done from the board BSP (e.g. via
I2C register writes).

## Ownership

One handle owns the bus across all instance numbers. This includes the
FreeRTOS audio graph sink. Competing opens return `OVE_ERR_BUSY` even
during setup and teardown. A failed open leaves the output handle unchanged.
Use only one static constructor. For simultaneous capture and playback,
open one full-duplex handle.

Keep caller storage and enabled DMA buffers alive until `ove_i2s_deinit()`
returns. Pair heap creation with `ove_i2s_destroy()`. Serialize teardown
with all uses of the handle. Serialize stream control calls and register
callbacks while stopped.

On FreeRTOS STM32F7, callbacks begin after all enabled directions start.
A running or paused stream rejects another start with `OVE_ERR_BUSY`.
If DMA startup fails, call `ove_i2s_stop()` to check that rollback finished.
If stop fails, DMA may still access the buffers. Retry stop before reusing
buffers or restarting. Pending cleanup blocks start, pause and resume.
Deinit and destroy retry failed cleanup and trap if DMA remains enabled.

The FreeRTOS graph sink joins its worker even when DMA stop fails.
Check the graph stop result. The sink retries pending cleanup before
starting another worker and during destruction.

## Configuration

<!-- ove:body -->
```c
struct ove_i2s_cfg {
    unsigned int  instance;         // Peripheral index (0, 1, ...)
    uint32_t      sample_rate;      // Hz (e.g. 44100, 48000)
    uint8_t       bit_depth;        // 16, 24, or 32
    uint8_t       channels;         // 1 (mono) or 2 (stereo)
    ove_i2s_dir_t direction;        // TX, RX, or TXRX
    size_t        dma_buf_samples;  // Total samples in DMA buffer (both halves)
};
```

`ove_i2s_dir_t` values: `OVE_I2S_DIR_TX`, `OVE_I2S_DIR_RX`, `OVE_I2S_DIR_TXRX`.

Each enabled direction needs at least `dma_buf_samples * (bit_depth / 8)`
bytes of DMA-accessible, cache-coherent memory. The sample count includes
both halves. With `ove_i2s_init()`, check each buffer's capacity yourself.
Pass `NULL` for a disabled direction. Its buffer accessor returns `NULL`
even if you supplied a pointer.

`OVE_I2S_DEFINE_STATIC` checks each enabled buffer before opening the bus.
Use one byte for the unused array. For example, an RX-only configuration
with 1024 samples at 16 bits uses `OVE_I2S_DEFINE_STATIC(mic, 1, 2048, &cfg)`.

## API

| Function | Description |
|---|---|
| `ove_i2s_init()` / `ove_i2s_deinit()` | Initialise with static storage and caller-supplied DMA buffers |
| `ove_i2s_create()` / `ove_i2s_destroy()` | Allocate and release storage and DMA buffers in heap mode |
| `ove_i2s_set_rx_callback()` | Register RX half-buffer-complete ISR callback |
| `ove_i2s_set_tx_callback()` | Register TX half-buffer-complete ISR callback |
| `ove_i2s_start()` / `ove_i2s_stop()` | Start / stop circular DMA streaming |
| `ove_i2s_pause()` / `ove_i2s_resume()` | Pause and resume a running stream |
| `ove_i2s_rx_buf()` | Pointer to the completed RX half-buffer (call from RX callback) |
| `ove_i2s_tx_buf()` | Pointer to the TX half-buffer safe to refill |
| `ove_i2s_half_buf_size()` | Size of one half-buffer in bytes |

Callback signature:

```c
typedef void (*ove_i2s_cb_t)(ove_i2s_t i2s, void *user_data);
```

Callbacks run in ISR context. Keep them short — typically they just signal
a worker thread to process the buffer.

## Example: Capturing Microphone Audio

```c
static ove_event_t buf_ready;

/* ISR context: only signal the worker. */
static void rx_ready(ove_i2s_t i2s, void *user_data)
{
    (void)i2s;
    (void)user_data;
    ove_event_signal_from_isr(buf_ready);
}

void capture_task(void *arg)
{
    (void)arg;
    struct ove_i2s_cfg cfg = {
        .instance        = 2,
        .sample_rate     = 16000,
        .bit_depth       = 16,
        .channels        = 1,
        .direction       = OVE_I2S_DIR_RX,
        .dma_buf_samples = 1024,        /* two halves of 512 samples */
    };

    ove_i2s_t i2s;
    if (ove_event_create(&buf_ready) != OVE_OK || ove_i2s_create(&i2s, &cfg) != OVE_OK)
        return;
    ove_i2s_set_rx_callback(i2s, rx_ready, NULL);
    if (ove_i2s_start(i2s) != OVE_OK)
        return;

    for (;;) {
        if (ove_event_wait(buf_ready, OVE_WAIT_FOREVER) != OVE_OK)
            continue;
        const int16_t *samples = ove_i2s_rx_buf(i2s);
        size_t bytes           = ove_i2s_half_buf_size(i2s);
        /* process samples ... */
        (void)samples;
        (void)bytes;
    }
}
```

## Backend Notes

| Backend | Implementation |
|---|---|
| FreeRTOS/STM32 | HAL SAI / I2S with `HAL_SAI_Transmit/Receive_DMA` and half/full-complete ISR hooks |
| Zephyr, NuttX, QEMU | None: `CONFIG_OVE_I2S` is not available, and every `ove_i2s_*` call returns `OVE_ERR_NOT_SUPPORTED`. Audio on these goes through the RTOS's own drivers (see [audio](audio.md)). |

## Kconfig Options

| Option | Default | Description |
|--------|---------|-------------|
| `CONFIG_OVE_I2S` | `n` | Enable the I2S / SAI driver (FreeRTOS on the STM32F746G-Discovery; `CONFIG_OVE_AUDIO` selects it there) |

`ove_i2s` is the low-level transport used by the higher-level
[audio graph engine](audio.md) when the graph is connected to I2S device
nodes.
