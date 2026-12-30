# UART — Serial Bus Driver

Header: `ove/uart.h` | Kconfig: `CONFIG_OVE_UART` | Selects: `OVE_SYNC`, `OVE_STREAM`

## Overview

Multi-instance UART driver with configurable baud rate and framing, RX buffering via `ove_stream`, and thread-safe TX.

Each instance has one owner. The common layer accepts indices 0–999 on NuttX and POSIX and 0–31 elsewhere. The backend determines which ports exist. A competing open returns `OVE_ERR_BUSY` until cleanup finishes. Both open functions leave the output handle unchanged on failure.

Use `OVE_UART_DATA` to select the board data port. On STM32F746G-Discovery this selects USART6 on the Arduino header (PC6 TX, PC7 RX). Instance 0 is reserved for the USART1 console and returns `OVE_ERR_BUSY`. All three backends reject other indices on this board. Simulators retain their native mapping for index 1.

On NuttX, close the UART in the task group that opened it, before that group exits. This lets the owner join the RX polling thread and close its descriptor. Other task groups may read, write and flush. A failed drain returns `OVE_ERR_BUS_ERROR`. On AN500, the configured CMSDK console port is reserved.

Zephyr reserves the device selected by `zephyr,console` on all boards. Its byte-oriented RX path rejects nine data bits with `OVE_ERR_NOT_SUPPORTED`. Open and close from thread context on single-core targets.

Give each static owner separate storage and a separate RX buffer of at least `cfg.rx_buf_size` bytes through deinit. A reader can run alongside a writer. Writes and flushes share a TX mutex with an unlimited lock wait, even for timed writes.

Before closing, prevent new calls and wait for outstanding operations. Never close from an RX callback. Keep callback data alive until all callbacks finish.

## Configuration

<!-- ove:body -->
```c
struct ove_uart_cfg {
    unsigned int      instance;      // Logical port selector
    uint32_t          baudrate;      // Baud rate in bps (e.g. 115200)
    uint8_t           data_bits;     // 7, 8, or 9
    ove_uart_parity_t parity;        // NONE, ODD, EVEN
    ove_uart_stop_t   stop_bits;     // 1, 1.5, 2
    ove_uart_flow_t   flow_control;  // NONE, RTS_CTS
    size_t            rx_buf_size;   // RX ring buffer size in bytes
};
```

## API

| Function | Description |
|---|---|
| `ove_uart_init()` | Initialise with static storage and caller-supplied RX buffer |
| `ove_uart_create()` | Create with heap allocation (heap mode only) |
| `ove_uart_write()` | Blocking write with timeout |
| `ove_uart_read()` | Blocking read from RX buffer with timeout |
| `ove_uart_bytes_available()` | Query bytes in RX buffer |
| `ove_uart_flush()` | Wait for the TX lock and request a drain. RX is untouched. Zephyr skips the drain, so the last byte may still be on the wire. |
| `ove_uart_deinit()` / `ove_uart_destroy()` | Release resources |

## Example

<!-- ove:body -->
```c
struct ove_uart_cfg cfg = {
    .instance    = OVE_UART_DATA,
    .baudrate    = 115200,
    .data_bits   = 8,
    .parity      = OVE_UART_PARITY_NONE,
    .stop_bits   = OVE_UART_STOP_1,
    .flow_control = OVE_UART_FLOW_NONE,
    .rx_buf_size = 256,
};

ove_uart_t uart;
if (ove_uart_create(&uart, &cfg) != OVE_OK)
    return;

if (ove_uart_write(uart, "Hello\n", 6, OVE_WAIT_FOREVER, NULL) != OVE_OK) {
    ove_uart_destroy(uart);
    return;
}

uint8_t buf[32];
size_t n;
if (ove_uart_read(uart, buf, sizeof(buf), 1000, &n) == OVE_OK) {
    /* n bytes arrived in buf */
}
ove_uart_destroy(uart);
```

## C++ ownership

Include `<ove/uart.hpp>` or `<ove/ove.hpp>`. In both allocation modes,
`ove::Uart<N>` uses `N` bytes for RX and ignores `cfg.rx_buf_size`.
Choose a positive capacity and omit that field. Use `ove::defer_init`
when the application can recover from a failed open.

```cpp
ove_uart_cfg cfg{};
cfg.instance = OVE_UART_DATA;
cfg.baudrate = 115200;
cfg.data_bits = 8;
ove::Uart<256> port{ove::defer_init};
if (!port.open(cfg))
    return;

std::byte buffer[32];
auto received = port.read(buffer, std::chrono::milliseconds{100});
if (!received || !*received)
    return;
auto sent = port.write(std::span{buffer}.first(*received));
if (!sent || *sent != *received)
    return;
```

An empty owner can retry after failure. Opening a live owner returns
`ove::Error::Busy` and leaves the port unchanged. Direct construction
with `ove::Uart<256> port{cfg}` calls `OVE_STATIC_INIT_ASSERT` on failure
and aborts if the hook returns, even in release builds.

The pointer and length overloads remain available. Check the returned byte
count for short transfers. A reader and a writer can share the owner.
Coordinate opening, moving and destruction with all users, including
borrowers of `handle()`. Only heap owners can move. On NuttX, destruction
and move assignment that closes a port must run in its opening task group.

## Rust

Use static storage in either allocation mode. The buffer size comes from
the storage type. Heap builds also provide `Uart::new(config, rx_capacity)`.

```rust
use ove::uart::{Config, DATA, FlowControl, Parity, StopBits};
use ove::{Uart, UartStorage};

static PORT: UartStorage<256> = UartStorage::new();

fn open() -> ove::Result<Uart> {
    PORT.init(Config {
        instance: DATA,
        baudrate: 115200,
        data_bits: 8,
        parity: Parity::None,
        stop_bits: StopBits::One,
        flow_control: FlowControl::None,
    })
}
```

Open and drop with RESOURCE permission. Forgetting the owner or dropping
without permission keeps both port and backing claimed. Unsafe
`Uart::from_handle` borrows a live, shareable native handle and leaves
cleanup to the caller. Share references for concurrent RX and TX.
Both `Uart` and `AsyncUart` are `Sync` and neither is `Send`.
I/O requires BLOCKING permission. Without it, `bytes_available()`
returns zero and read, write and flush return `Error::NotSupported`.

Move the owner into `AsyncUart::new` and arm it once in static storage.
Use one pending async reader per port. Even a failed arm permanently
retains the wrapper and its port. On NuttX the opening task group must
therefore stay alive permanently for either outcome.

## Zig

`ove.Uart.Storage(N)` includes the native storage and an `N`-byte RX
buffer. Choose a positive capacity. Both constructors work in either
heap mode when UART is enabled.

```zig
const config: ove.Uart.Config = .{ .instance = .data, .baudrate = 115200 };
var slot: ove.Uart.Storage(256) = .{};
var port = try ove.Uart.initIn(&slot, config);
defer port.deinit();

var buf: [32]u8 = undefined;
const received = try port.read(&buf, .millis(100));
if (received > 0) {
    const sent = try port.write(buf[0..received], null);
    if (sent != received) return error.ShortWrite;
}
```

For dynamic capacity, use `try ove.Uart.init(allocator, rx_capacity, config)`.
Keep the allocator alive or the caller's slot stationary and dedicated
through `deinit`. Use `.instance = @enumFromInt(index)` for a native port.
Pass `null` to wait indefinitely. Write timeouts are best effort.

Share a pointer for concurrent RX and TX. Never copy a live owner.
Stop all users before closing. On NuttX, close in the opening task group
before it exits. For raw C handles, call `ove.ffi.ove_uart_*` directly
in place of the former `ove.uart` helpers.

> Per-backend implementation (which HAL call or `/dev/*` node the wrapper resolves to) is documented under [Internals → Backends → Peripheral wrappers](../backends/index.md#peripheral-wrappers).
