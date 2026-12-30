# oveRTOS C++ API Reference {#mainpage}

C++23 RAII wrappers for the oveRTOS embedded RTOS framework.
These wrappers provide type-safe handles with automatic resource
cleanup, compile-time stack sizing, `Result<T>` (`std::expected`-based)
error handling, and fluent LVGL widget builders.

The C++ binding builds with `-std=c++23` on FreeRTOS, NuttX, and Zephyr.

Include every module at once with the umbrella header:

```cpp
#include <ove/ove.hpp>
```

## Error handling

Checked operations return `ove::Result<T>` — an alias for
`std::expected<T, ove::Error>`. The error side is a typed
`enum class ove::Error` mirroring every substrate `OVE_ERR_*`
constant, and round-trips through `std::error_code` via the
bundled category.

```cpp
// Result<void> when there's nothing to return:
if (auto r = mtx.try_lock_for(100ms); !r) {
    if (r.error() == ove::Error::Timeout) { /* timed out */ }
}

// Result<T> when there's a value:
auto resp = http_client.get("http://example.com/");
if (resp) { use(resp->status(), resp->body()); }

auto sent = sock.send(buf, len);  // Result<size_t>
if (sent && *sent == len) { /* fully sent */ }
```

Check blocking transfers even when the wait has no deadline.

- On a queue, `send(item)` and `receive(out)` return `Result<void>`. Read
  `out` only on success. Use `receive()` for a `Result<T>` when `T` supports
  nonthrowing default and move construction.
- On a stream, `send(std::span<const std::byte>)` and
  `receive(std::span<std::byte>)` return `Result<size_t>`. Check the byte
  count on success. A transfer can be short or return zero bytes.

`ove::Mutex::lock()` returns `void`. On failure it calls
`OVE_STATIC_INIT_ASSERT` and aborts if the hook returns, even with `NDEBUG`.

### Resource startup

Direct construction of the owners below follows the same failure policy
as `Mutex::lock()`. For recoverable startup in either heap mode, construct
an empty owner with `ove::defer_init` and check the `Result<void>` from
the corresponding operation before use.

| Owner | Checked startup in place |
|-------|--------------------------|
| `ove::Queue<T, N>` | `queue.init()` |
| `ove::Stream<N>` | `stream.init(trigger)` |
| `ove::Thread<N>` | `thread.start(entry, ctx, prio, name)` |
| `ove::NetIf` | `iface.init()` |
| `ove::TcpSocket`, `ove::UdpSocket`, `ove::TcpListener` | `socket.open()` or `listener.open()` |
| `ove::Spi`, `ove::I2c` | `bus.open(cfg)` |

For an incoming connection, pass an unopened client to a listening socket.

```cpp
ove::TcpSocket client{ove::defer_init};
if (auto status = listener.accept(client); !status)
    return status;
```

An empty owner can retry after startup failure. Starting a live owner
returns `Error::Busy` and preserves its handle. Serialize startup, moves
and teardown with all other access to the owner.

## Wrapper Classes

### Core kernel primitives

| Class | Header | Description |
|-------|--------|-------------|
| `ove::Thread<StackSize>` | `ove/thread.hpp` | Thread with compile-time stack size |
| `ove::Mutex` | `ove/sync.hpp` | Non-recursive mutex |
| `ove::RecursiveMutex` | `ove/sync.hpp` | Recursive mutex |
| `ove::Semaphore` | `ove/sync.hpp` | Counting semaphore |
| `ove::Event` | `ove/sync.hpp` | Binary event flag |
| `ove::CondVar` | `ove/sync.hpp` | Condition variable |
| `ove::LockGuard` | `ove/sync.hpp` | RAII mutex lock guard |
| `ove::Queue<T, N>` | `ove/queue.hpp` | Type-safe, fixed-depth message queue |
| `ove::Timer` | `ove/timer.hpp` | Software timer |
| `ove::EventGroup` | `ove/eventgroup.hpp` | Multi-bit event flags |
| `ove::Workqueue` / `ove::Work` | `ove/workqueue.hpp` | Deferred work queue |
| `ove::Stream` | `ove/stream.hpp` | Byte-stream ring buffer |
| `ove::time::` | `ove/time.hpp` | Monotonic clock and delay helpers |

### Board, hardware I/O, and bus drivers

| Class / namespace | Header | Description |
|-------|--------|-------------|
| `ove::board::` | `ove/board.hpp` | Board lifecycle and descriptor helpers |
| `ove::gpio::` | `ove/gpio.hpp` | GPIO pin configuration and interrupt callbacks |
| `ove::led::` | `ove/led.hpp` | On-board LED helpers |
| `ove::Watchdog` | `ove/watchdog.hpp` | Hardware watchdog timer |
| `ove::console::` | `ove/console.hpp` | Serial console I/O helpers |
| `ove::Uart` | `ove/uart.hpp` | UART driver wrapper |
| `ove::Spi` | `ove/spi.hpp` | SPI driver wrapper |
| `ove::I2c` | `ove/i2c.hpp` | I2C driver wrapper |

### Storage, filesystem, and NVS

| Class / namespace | Header | Description |
|-------|--------|-------------|
| `ove::fs::File` / `ove::fs::Dir` | `ove/fs.hpp` | RAII file and directory handles |
| `ove::nvs::` | `ove/nvs.hpp` | Non-volatile key-value storage helpers |

### Audio and ML

| Class / namespace | Header | Description |
|-------|--------|-------------|
| `ove::audio::` | `ove/audio.hpp` | Audio graph engine (sources, processors, sinks) |
| `ove::infer::` | `ove/infer.hpp` | RAII wrappers for TFLite Micro model lifecycle |

### Networking

| Class / namespace | Header | Description |
|-------|--------|-------------|
| `ove::NetIf`, `ove::TcpSocket`, `ove::UdpSocket`, `ove::TcpListener` | `ove/net.hpp` | Network interface, sockets and TCP listener |
| `ove::tls::` | `ove/net_tls.hpp` | TLS session wrapper (mbedTLS) |
| `ove::http::Client` | `ove/net_http.hpp` | HTTP/1.1 client |
| `ove::mqtt::Client` | `ove/net_mqtt.hpp` | MQTT 3.1.1 client |
| `ove::httpd::` / `ove::ws::` | `ove/net_httpd.hpp` | Embedded HTTP server with WebSocket support |
| `ove::sntp::` | `ove/net_sntp.hpp` | SNTP time sync helpers |

### Power management

| Class / namespace | Header | Description |
|-------|--------|-------------|
| `ove::pm::` | `ove/pm.hpp` | Sleep states, wake sources, power domains |

### Shell and benchmarking

| Class / namespace | Header | Description |
|-------|--------|-------------|
| `ove::shell::` | `ove/shell.hpp` | Interactive shell registration helpers |
| `ove::bench::` | `ove/bench.hpp` | Common latency / throughput benchmarking utilities |

## LVGL C++ Wrappers

When `CONFIG_OVE_LVGL` is enabled, `ove/lvgl.hpp` provides:

| Class | Description |
|-------|-------------|
| `ove::lvgl::LvglGuard` | RAII guard for the LVGL display lock |
| `ove::lvgl::Component<T>` | CRTP base for composable widget components |
| `ove::lvgl::State<T>` | Reactive observable value (uses `LV_USE_OBSERVER`) |
| `ove::lvgl::Label` / `ove::lvgl::Bar` / `ove::lvgl::Box` | Fluent widget builders |

## Design Principles

- **RAII**: All kernel objects are released in destructors. No manual `_destroy()` calls needed.
- **Ownership** — The owners listed under Resource startup are non-copyable. Only heap builds support moving them.
- **Compile-time configuration**: Template parameters encode stack sizes and queue depths.
- **Typed errors** — `Result<T>` carries a value or an `ove::Error`. Some calls, including timed stream transfers, write counts through output parameters.
- **std-composability**: `ove::Mutex` satisfies the `Lockable` requirement (composes with `std::lock_guard`, `std::scoped_lock`); `ove::stop_token` / `ove::stop_source` mirror their `std::` counterparts; `ove::this_thread::*` mirrors `std::this_thread::*`.
- **[Minimal overhead](https://varcain.github.io/oveRTOS/benchmarks/)**: Wrappers inline to the underlying C API; per-op cost is benchmarked across all bindings on every commit.

## Further Documentation

For setup, build, configuration, and example walkthroughs, see the
[oveRTOS documentation site](../index.html).
