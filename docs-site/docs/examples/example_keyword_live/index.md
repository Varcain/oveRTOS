# Keyword Detection (Live Audio + ML)

The TensorFlow Lite Micro `micro_speech` model listens for “yes” and “no”.
The audio processor passes 16 kHz mono PCM to the output and publishes a
complete window every 16,000 samples.

Three static buffers hold the window being written, the window being read
and a spare or the newest unread window. The threads atomically exchange
buffer indices. A slow reader skips older windows while retaining exclusive
access to the one it is processing.

The inference thread skips quiet windows. For each classification it builds
49 fresh feature rows from 480-sample frames spaced 320 samples apart.
If feature extraction fails, the thread skips classification for that window.
It logs “yes” or “no” only when that class wins with confidence strictly
above 60%. It rounds the percentage for display after this check.

## Language implementations

| Language | Source | Browser demo |
|----------|--------|--------------|
| [C](c.md) | `apps/c/heap/example_keyword_live/` | **[Run in browser](demo:freertos/example_keyword_live_heap){:target="_blank"}** |
| [C++](cpp.md) | `apps/cpp/heap/example_keyword_live/` | **[Run in browser](demo:freertos/example_keyword_live_cpp_heap){:target="_blank"}** |
| [Rust](rust.md) | `apps/rust/heap/example_keyword_live/` | **[Run in browser](demo:freertos/example_keyword_live_rust_heap){:target="_blank"}** |
| [Zig](zig.md) | `apps/zig/heap/example_keyword_live/` | **[Run in browser](demo:freertos/example_keyword_live_zig_heap){:target="_blank"}** |

The browser demos for this example are not yet built for the docs site.

Each port uses the listed source tree in both modes. Zero-heap configurations are under `apps/<lang>/zeroheap/example_keyword_live/`.

## Key APIs demonstrated

ove_audio_graph_*, ove_audio_device_source/sink, ove_model_init, ove_model_invoke, ove_model_input/output, ove_model_deinit

## Required Kconfig

`CONFIG_OVE_BSP=y, CONFIG_OVE_AUDIO=y, CONFIG_OVE_INFER=y`

## How to build

```bash
make qemu.freertos.example_keyword_live   # C
make qemu.freertos.example_keyword_live_cpp  # C++
make configure && make download && make && make run
```
