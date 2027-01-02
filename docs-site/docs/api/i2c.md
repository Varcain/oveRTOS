# I2C — Bus Master Driver

Header: `ove/i2c.h` | Kconfig: `CONFIG_OVE_I2C` | Selects: `OVE_SYNC`

## Overview

One oveRTOS owner can open each I2C index. A second open returns
`OVE_ERR_BUSY` until cleanup finishes, including deferred close.
Select devices by address through the same owner.
FreeRTOS and Zephyr accept indices 0–31 and NuttX and POSIX accept 0–999,
subject to driver support. Coordinate direct native driver access externally.

I2C master driver with configurable bus speed, thread-safe bus locking, register-level convenience functions, and device probing. All addresses are 7-bit. Only the FreeRTOS STM32 driver honours `timeout_ns`, in whole milliseconds rounded down (anything under 1 ms times out at once); Zephyr and NuttX ignore it and rely on their drivers' own timeouts. After validation, synchronous calls wait without a timeout for the bus lock held by another synchronous transfer through the same handle. A transfer the FreeRTOS STM32 driver abandons on a timeout or an error leaves the bus released. Before the scheduler starts, that driver refuses `ove_i2c_write_read()` with more than two bytes to write (`OVE_ERR_NOT_SUPPORTED`): it runs on interrupts, which FreeRTOS keeps masked until then. `ove_i2c_write_read()` with nothing to write is a plain read.

Async submissions skip the mutex. If synchronous and async operations
contend on the same handle, the second returns `OVE_ERR_BUS_BUSY` before any
transfer. Async ownership lasts through provider retirement and ends before
callback dispatch. Quiesce synchronous callers before closing the handle.

Addresses above `0x7f` return `OVE_ERR_INVALID_PARAM` before locking, I/O or async
publication. TX and RX have independent byte counts. STM32 FreeRTOS accepts up
to 65535 bytes in each phase, Zephyr requires each to fit `uint32_t`, and NuttX
requires each to fit both `ssize_t` and the supported F7 driver's `int` counter.
Oversize requests fail before effects; transfers are never split to bypass a
limit. Register writes include their extra prefix byte in the count.

Zero-byte synchronous writes and probes retain the native address/ACK operation.
A zero TX length in write-read selects a plain read. Async write-read also
supports pure write when RX is empty, rejects both empty, and has no timeout
argument or automatic watchdog. NuttX combined transfers mark the first message
with `I2C_M_NOSTOP` to preserve the public repeated-start contract.

## Configuration

On STM32F746G-Discovery with NuttX, enabling `CONFIG_OVE_I2C` selects
board initialization and registers I2C3 as `/dev/i2c2` (instance 2).
Reserve PH7 (SCL) and PH8 (SDA) even when no portable handle is open.
The polled driver uses a fixed timeout of three 10 ms ticks by default.
Linux and benchmark profiles use 25 ticks of 1 ms each. If you override
`CONFIG_USEC_PER_TICK`, adjust `CONFIG_STM32F7_I2CTIMEOTICKS` to match.

<!-- ove:body -->
```c
struct ove_i2c_cfg {
    unsigned int    instance;  // I2C peripheral index (0, 1, 2...)
    ove_i2c_speed_t speed;     // STANDARD (100kHz), FAST (400kHz), FAST_PLUS (1MHz)
};
```

## API

| Function | Description |
|---|---|
| `ove_i2c_write()` | Write data to a device |
| `ove_i2c_read()` | Read data from a device |
| `ove_i2c_write_read()` | Combined write-then-read with repeated start |
| `ove_i2c_reg_write()` | Write to a single-byte register (portable convenience) |
| `ove_i2c_reg_read()` | Read from a single-byte register (portable convenience) |
| `ove_i2c_probe()` | Probe for device presence (zero-length write, check ACK) |

## Example

<!-- ove:body -->
```c
struct ove_i2c_cfg cfg = { .instance = 0, .speed = OVE_I2C_SPEED_FAST };

ove_i2c_t i2c;
if (ove_i2c_create(&i2c, &cfg) != OVE_OK)
    return;

// Read WHO_AM_I register from an accelerometer at 0x68
uint8_t who_am_i;
if (ove_i2c_reg_read(i2c, 0x68, 0x75, &who_am_i, 1, OVE_WAIT_FOREVER) == OVE_OK) {
    /* who_am_i holds the chip ID */
}

// Scan the bus
for (uint16_t addr = 0x08; addr < 0x78; addr++) {
    if (ove_i2c_probe(i2c, addr, 10) == OVE_OK)
        OVE_LOG_INF("Found device at 0x%02X", addr);
}
ove_i2c_destroy(i2c);
```

> Per-backend implementation (which HAL call or `/dev/*` node the wrapper resolves to) is documented under [Internals → Backends → Peripheral wrappers](../backends/index.md#peripheral-wrappers).

### C++ controller ownership

Direct construction with `ove::I2c bus{cfg}` requires success. On failure it
calls `OVE_STATIC_INIT_ASSERT` and aborts if the hook returns, even in release
builds. For recoverable startup in either heap mode, pass an `ove_i2c_cfg`
to an empty owner and check the result.

```cpp
ove::I2c bus{ove::defer_init};
if (auto status = bus.open(cfg); !status)
    return status;
```

See [controller lifetimes and retry](../internals/binding-semantics.md#spi-and-i2c).

### Synchronous Zig ownership

Choose an explicit controller index. Speed defaults to `.standard` (100 kHz).
Use `.fast` for 400 kHz or `.fast_plus` for 1 MHz.

```zig
var storage: ove.I2c.Storage = .{};
var bus = try ove.I2c.initIn(&storage, .{ .instance = 1, .speed = .fast });
defer bus.deinit();
var data: [2]u8 = undefined;
try bus.writeRead(0x42, &.{0x10}, &data, .millis(20));
try bus.probe(0x50, null);
```

For allocator-backed storage, use `try ove.I2c.init(allocator, config)`.
Both constructors work in either heap mode. Replace `ove.i2c` calls with
`write`, `read`, `writeRead`, `regWrite`, `regRead` and `probe` on the owner.
Pass a seven-bit address on each call and a final `?ove.Duration` for the
transfer timeout. `null` requests an indefinite wait. The native driver
rules above apply. See [owner lifetimes](../internals/binding-semantics.md#spi-and-i2c).

### Synchronous Rust ownership and traits

Use ordinary Rust configuration and an exclusive owner; application FFI and a
Rust allocator are unnecessary. Heap builds support `I2c::new(Config { ... })`.
Static storage works in either allocation mode:

```rust
use core::time::Duration;
use ove::{I2cStorage, i2c::{Config, Speed}};
static BUS: I2cStorage = I2cStorage::new();

fn read_sensor() -> ove::Result<()> {
    let mut bus = BUS.init(Config { instance: 0, speed: Speed::Fast })?;
    let mut data = [0; 7];
    bus.write_read(0x42, &[1, 2, 3], &mut data, Duration::from_millis(20))?;
    Ok(())
}
```

Drop completes native cleanup before static reuse. A live or forgotten static
owner keeps its claim, so another initialization returns `Busy`. Owners move
without moving their native backing and are neither Copy/Clone nor Send/Sync.
Unsafe `from_handle` wrappers remain nonowning and require external lifetime,
exclusivity and quiescence coordination. Raw async integration must finish
before owned cleanup.

With the `embedded-hal` feature, supported transaction shapes are an empty
list, one write (including empty), one nonempty read, and nonempty write followed
by nonempty read. Other shapes return `NotSupported` before effects. Empty reads
in otherwise supported shapes return `InvalidParam`. An empty write followed by
read, including explicit trait `write_read`, is unsupported because a plain read
cannot preserve its write address phase. Inherent `write_read` keeps its native
empty-prefix plain-read convenience. Pure empty writes/probes preserve native
address/ACK behavior. Trait addresses are validated even for an empty list.

I2C selects `OVE_SYNC`, which enables `OVE_TIME` for absolute deadlines.
I2C transfers still use relative durations and the native transfer timeout rules.
Logging with CONSOLE disabled produces no output.

### Asynchronous completion and lifetime

Submit, prepare, deinit and destroy from thread context. Final I2C callbacks run in task context after native submission and provider
retirement. FreeRTOS uses its existing timer daemon after the HAL interrupt
returns; Zephyr dispatches after the transfer work's kernel cleanup; NuttX uses
the final worker or submitter access. The internal write-to-read transition stays
in the STM32 interrupt. Callbacks must be non-blocking. Replace unconditional
FromISR-only callback calls with task APIs.

Deinit/destroy consume the handle and defer cleanup for accepted work. Caller
storage, TX/RX buffers and userdata must survive both callback completion and
every active API call returning. Callback notification does not join an
independent concurrent close call. Only a live unconsumed handle may be reused
from a callback. Rejected submissions produce no callback. A missing completion
retains one controller; async submission has no automatic watchdog.

Preparation is automatic during submission; `ove_i2c_async_prepare()` can establish
the completion service beforehand. The FreeRTOS and Zephyr services retain a
small permanent list/timer and retry every 10ms, using existing tasks and bounded
drain batches. Queue/service starvation has no hard completion deadline. NuttX
workers allocate a native TCB and stack. Release zero-heap builds use the reserve
and can return `OVE_ERR_NO_MEMORY` if it runs out. Zero-heap builds with
`CONFIG_DEBUG_ASSERTIONS` return `OVE_ERR_NOT_SUPPORTED` before admission, even
before the heap lock, because reserve exhaustion after the lock triggers an
assertion. Native thread resource reclamation may outlast notification.

### Owned asynchronous Rust I2C

Enable the Rust `async` feature and native I2C, ASYNC, TIMER, SYNC and TIME.
SPI, GPIO and CONSOLE are unnecessary. Use `AsyncI2c::new(Config)` in heap
builds, or claimed static storage in either allocation mode:

```rust
use ove::{AsyncI2cStorage, i2c::Config};
static BUS: AsyncI2cStorage<3, 7> = AsyncI2cStorage::new();

async fn read_sensor() -> ove::Result<()> {
    let mut bus = BUS.init(Config::default())?;
    let mut rx = [0; 7];
    bus.write_read(0x42, &[1, 2, 3], &mut rx).await?;
    bus.flush().await?;
    Ok(())
}
```

The binding owns stable native backing and independent TX/RX byte staging;
applications need no FFI, Rust allocator or manual pinning. Operations borrow
`&mut self`. Owners and operation futures are neither Send nor Sync, and owners
are neither Copy nor Clone. Moving an owner leaves native memory in place.
Static capacity defaults to equal TX/RX sizes; either direction may have zero
capacity. Exceeding either returns `NoSpace` before I/O. Heap staging grows
fallibly, preserving each direction's high-water capacity and allocating the
new pair before freeing the old pair. Native alignment overhead also applies.

Drop or forget of a future releases application buffers without cancellation;
native code retains only internal spans. Only a successful live future copies
RX back. New work returns `BusBusy` while an orphan is active. Once complete,
new work may replace its result; `flush().await` instead consumes the actual
result without copyback. Owner Drop defers cleanup through native callback,
wake and submission tails. A missing completion or forgotten owner retains one
bounded context and its capacities/claim. No automatic watchdog, splitting or
filler is introduced.

The `embedded-hal-async` seven-bit trait supports an empty no-op list, one
nonempty write/read, or one nonempty write followed by one nonempty read in one
native transaction. Other whole lists return `NotSupported` before effects.
Empty single phases and a nonempty write with empty read return `InvalidParam`; an empty
write prefix before a read returns `NotSupported`, including trait
`write_read`. Inherent `write_read` uses a plain read for empty TX, pure write
for empty RX, and rejects both empty. Empty trait lists validate the address
and do not flush an orphan. Provider limits and NuttX native worker/reserve
qualifications described above still apply.
