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
Use one byte for an unused array.

### FreeRTOS on STM32F746G-Discovery

Only instance 1 (SAI2) has DMA connections. Use TX for playback or
TXRX for capture, since the RX slave needs the TX master clock.
The raw bus accepts 8000, 11025, 16000, 22050, 32000, 44100, 48000,
96000 and 192000 Hz. Check the actual board clocks and codec support
separately. The [audio graph](audio.md) excludes 192000 Hz.

Both mono and stereo use four 16-bit slots per frame. Slots 0 and 2
carry left and right line input or playback. Slots 1 and 3 carry left
and right DMIC2 input. Count every slot in both halves, including
unused slots. Use a multiple of eight from 8 through 65528 so each
half contains whole frames. Active buffers must be halfword aligned
and disjoint from one another and the handle storage. The driver
returns `OVE_ERR_INVALID_PARAM` for unsupported layouts.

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

## Capture one microphone block

Enable `CONFIG_OVE_SYNC` and supply a function that configures the codec
for DMIC2 at 16000 Hz once the bus clocks are running. The FreeRTOS
Discovery linker script places these buffers in non-cacheable memory.
The default heap is cached. Use the dedicated sections in either heap mode
and check their capacity if linking other audio buffers.

The ISR copies one half before DMA reuses it. Run one capture at a time
and read `mono` after a successful return.

```c
static ove_event_t buf_ready;
static int16_t mono[128];
static int copied;

static void rx_ready(ove_i2s_t i2s, void *user_data)
{
    (void)user_data;
    if (copied)
        return;
    const int16_t *slots = ove_i2s_rx_buf(i2s);
    for (size_t i = 0; i < 128; i++)
        mono[i] = slots[4 * i + 1];  /* DMIC2 left */
    copied = 1;
    ove_event_signal_from_isr(buf_ready);
}

int capture_block(int (*configure_codec)(void))
{
    static ove_event_storage_t event;
    static ove_i2s_storage_t storage;
    static int16_t tx[1024] __attribute__((section(".TxBUF"), aligned(32)));
    static int16_t rx[1024] __attribute__((section(".RxBUF"), aligned(32)));
    struct ove_i2s_cfg cfg = {
        .instance        = 1,
        .sample_rate     = 16000,
        .bit_depth       = 16,
        .channels        = 1,
        .direction       = OVE_I2S_DIR_TXRX,
        .dma_buf_samples = 1024,        /* two halves of 512 samples */
    };

    ove_i2s_t i2s;
    int rc = ove_event_init(&buf_ready, &event);
    if (rc != OVE_OK)
        return rc;
    copied = 0;
    rc = ove_i2s_init(&i2s, &storage, tx, rx, &cfg);
    if (rc == OVE_OK) {
        rc = configure_codec();
        if (rc == OVE_OK)
            rc = ove_i2s_set_rx_callback(i2s, rx_ready, NULL);
        if (rc == OVE_OK)
            rc = ove_i2s_start(i2s);
        if (rc == OVE_OK)
            rc = ove_event_wait(buf_ready, 1000000000ULL);
        ove_i2s_deinit(i2s);
    }
    ove_event_deinit(buf_ready);
    return rc;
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
