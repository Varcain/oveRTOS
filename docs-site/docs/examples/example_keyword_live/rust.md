# Keyword Detection (Live Audio + ML) — Rust

Source: `apps/rust/heap/example_keyword_live/src/lib.rs` (both modes) | **[Browser demo](demo:freertos/example_keyword_live_rust_heap){:target="_blank"}**

The audio processor passes mono PCM through to the output. The inference
thread takes the latest complete 16,000-sample window and skips quiet audio.

Before running with a live microphone, qualify the numeric input range for
the exact target and inference provider build. Build checks alone do not
establish that range.

## Language-specific patterns

This example uses the `ove` Rust crate with `no_std` support. Error handling uses `Result<T, ove::Error>` with per-op narrow error sets. A single reader borrows each window from `Reader::take()`, so it cannot exchange the slot while the borrow is in use. Both modes start the inference thread with `ove::thread!`. The macro uses the RTOS heap in heap mode and static storage in zero-heap mode. `#[ove::main]` exports the C-ABI entry symbol.

See the [overview](index.md) for architecture details and the full API list.

## How to build

```bash
# QEMU + FreeRTOS (with the dashboard)
make qemu.freertos.example_keyword_live_rust
make configure && make download && make && make run
```

Audio node names are ordinary static Rust string literals, retained as native
counted spans without app C-string conversion or name allocation.
