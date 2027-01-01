# Keyword Detection (Live Audio + ML) — Zig

Source: `apps/zig/heap/example_keyword_live/src/main.zig` (both modes) | **[Browser demo](demo:freertos/example_keyword_live_zig_heap){:target="_blank"}**

The audio processor passes mono PCM through to the output. The inference
thread takes the latest complete 16,000-sample window and skips quiet audio.

Before running with a live microphone, qualify the numeric input range for
the exact target and inference provider build. Build checks alone do not
establish that range.

## Language-specific patterns

The inference thread uses `ove.allocators.c_allocator` in heap mode and a fixed-buffer allocator in zero-heap mode. Heap mode calls `ove.Model.create`. Zero-heap mode calls `Model.init` with a static model arena and supplies static audio graph buffers.

See the [overview](index.md) for architecture details and the full API list.

## How to build

```bash
# QEMU + FreeRTOS (with the dashboard)
make qemu.freertos.example_keyword_live_zig
make configure && make download && make && make run
```
