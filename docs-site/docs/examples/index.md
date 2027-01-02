# Examples

These six examples show how to use oveRTOS on FreeRTOS, Zephyr and NuttX.
See each guide for the available languages and supported targets.

Interactive demos run directly in your browser — no toolchain needed.

| Example | Description | APIs Demonstrated |
|---------|-------------|-------------------|
| [Basic Example](example/index.md) | Producer-consumer with LVGL display | Threads, queues, mutexes, timers, LVGL |
| [Networking](example_net/index.md) | Full network stack test suite | Sockets, DNS, HTTP, MQTT, SNTP, HTTPD |
| [Power Management](example_pm/index.md) | Sleep states, domains, wake sources | PM state machine, domains, policy, stats |
| [Keyword Detection](example_keyword_live/index.md) | Real-time "yes/no" speech recognition | Audio graph, ML inference, I2S |
| [LVGL Benchmark](lvgl_benchmark/index.md) | 16 automated rendering scenes | LVGL widgets, animations, FPS, LVGL busy, render and flush times |
| [LVGL Gallery](lvgl_gallery/index.md) | 22 pages of LVGL examples in C++, Rust and Zig | Typed widgets, events and timers |

## Language support

The examples use the following conventions across the four languages.

- **C** — `_create()` / `_destroy()` (heap mode) or `OVE_*_DEFINE_STATIC()` / `_init()` (works in both modes)
- **C++** — RAII wrappers (`ove::Thread<4096>`, `ove::Queue<T, N>`), template patterns
- **Rust** — `no_std` crate with `Result` error handling, safe abstractions over FFI
- **Zig** — `@cImport` bindings, comptime feature detection, `defer` cleanup

## Browser demos

The [basic example](example/index.md#language-implementations) runs in the browser in every language, on FreeRTOS, NuttX and Zephyr, in heap and zero-heap mode. Each demo is that example's firmware for the emulated QEMU MPS2-AN500, running in QEMU compiled to WebAssembly — the real kernel and the real image, a few times slower than on your machine.

| Example | Browser demos |
|---------|---------------|
| Basic | C, C++, Rust, Zig × FreeRTOS, NuttX, Zephyr × heap, zero-heap |
| Power Management, Keyword Detection, LVGL Gallery | TBD — not yet built for the docs site |

The networking example has no browser demo because the page lacks a network peer.
The docs site does not host the LVGL benchmark. You can [build and run it locally in a browser](lvgl_benchmark/index.md#running-it).
