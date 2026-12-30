# Basic Example (Producer-Consumer)

The basic example demonstrates oveRTOS core APIs using a producer-consumer pattern with optional LVGL display output.

## What it does

All eight examples use three threads and a periodic timer.

```mermaid
graph LR
    P[Producer Thread] -->|queue_send| Q[(Queue 8 slots)]
    Q -->|queue_receive| C[Consumer Thread]
    C -->|store| S[Shared Counter]
    T[UI Timer 200ms] -->|atomic flag| G[Graphics Thread]
    S -->|load| G
    G -->|30 fps| D[LVGL Display]
```

1. **Producer** — increments a counter every 500 ms, sends to a fixed-size queue
2. **Consumer** — blocks on the queue, stores the latest value
3. **Graphics** (optional) — drives LVGL display at ~30 fps with title, counter label, and progress bar

Every 200 ms the timer sets an atomic flag. The graphics thread clears it
once per frame, combining pending requests into one update. C and C++ read
the counter under a mutex and release it before locking LVGL. Rust and Zig
read an atomic counter. Every frame runs the LVGL tick and handler, even
when no refresh is pending.

The graphics thread uses a 5,120-byte stack to leave room for widget
formatting, LVGL rendering and interrupt handling. The producer and
consumer each use 4,096 bytes.

## Language implementations

| Language | Source | FreeRTOS demo | NuttX demo | Zephyr demo |
|----------|--------|---------------|------------|-------------|
| [C](c.md) | `apps/c/heap/example/src/app.c` | [heap](demo:freertos/example_c_heap){:target="_blank"} · [zero-heap](demo:freertos/example_c_zh){:target="_blank"} | [heap](demo:nuttx/example_c_heap){:target="_blank"} · [zero-heap](demo:nuttx/example_c_zh){:target="_blank"} | [heap](demo:zephyr/example_c_heap){:target="_blank"} · [zero-heap](demo:zephyr/example_c_zh){:target="_blank"} |
| [C++](cpp.md) | `apps/cpp/heap/example/src/app.cpp` | [heap](demo:freertos/example_cpp_heap){:target="_blank"} · [zero-heap](demo:freertos/example_cpp_zh){:target="_blank"} | [heap](demo:nuttx/example_cpp_heap){:target="_blank"} · [zero-heap](demo:nuttx/example_cpp_zh){:target="_blank"} | [heap](demo:zephyr/example_cpp_heap){:target="_blank"} · [zero-heap](demo:zephyr/example_cpp_zh){:target="_blank"} |
| [Rust](rust.md) | `apps/rust/heap/example/src/lib.rs` | [heap](demo:freertos/example_rust_heap){:target="_blank"} · [zero-heap](demo:freertos/example_rust_zh){:target="_blank"} | [heap](demo:nuttx/example_rust_heap){:target="_blank"} · [zero-heap](demo:nuttx/example_rust_zh){:target="_blank"} | [heap](demo:zephyr/example_rust_heap){:target="_blank"} · [zero-heap](demo:zephyr/example_rust_zh){:target="_blank"} |
| [Zig](zig.md) | `apps/zig/heap/example/src/main.zig` | [heap](demo:freertos/example_zig_heap){:target="_blank"} · [zero-heap](demo:freertos/example_zig_zh){:target="_blank"} | [heap](demo:nuttx/example_zig_heap){:target="_blank"} · [zero-heap](demo:nuttx/example_zig_zh){:target="_blank"} | [heap](demo:zephyr/example_zig_heap){:target="_blank"} · [zero-heap](demo:zephyr/example_zig_zh){:target="_blank"} |

Zero-heap variants live alongside under `apps/<lang>/zeroheap/example/`. Each browser demo is the firmware for the emulated MPS2-AN500 running in QEMU compiled to WebAssembly.

## Key APIs demonstrated

| API | Purpose |
|-----|---------|
| `ove_queue_create` / `send` / `receive` | Inter-thread FIFO communication |
| `ove_mutex_create` / `lock` / `unlock` | Shared state protection |
| `ove_timer_create` / `start` | Periodic callback timer |
| `ove_thread_create` / `sleep_ms` | Thread lifecycle and rate-limiting |
| `ove_lvgl_lock` / `unlock` / `handler` | Thread-safe LVGL access |
| `OVE_LOG_INF` / `OVE_LOG_WRN` | Compile-time filtered logging |
| `ove_run` | Complete application startup and apply the heap policy |

On FreeRTOS, startup workers begin running at `ove_run()`. NuttX, Zephyr and
the host test backend can run them as soon as they are created. All ports
initialize LVGL and release the initial UI lock before launching graphics.

## How to build

```bash
# QEMU + FreeRTOS (with the dashboard)
make qemu.freertos.example_c
make configure && make && make run

# Browser (the FreeRTOS firmware in QEMU compiled to WebAssembly)
make web.freertos.example_c
make configure && make download && make && make run

# STM32F746G-Discovery (FreeRTOS)
make stm32f746.freertos.example_c
make configure && make download && make flash
```

Replace `example_c` with `example_cpp`, `example_rust`, or `example_zig` for other languages.
