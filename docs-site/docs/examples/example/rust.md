# Basic Example — Rust

Source: `apps/rust/heap/example/src/lib.rs` (also `apps/rust/zeroheap/example/src/lib.rs`) | **Browser demos:** FreeRTOS ([heap](demo:freertos/example_rust_heap){:target="_blank"}, [zero-heap](demo:freertos/example_rust_zh){:target="_blank"}) · NuttX ([heap](demo:nuttx/example_rust_heap){:target="_blank"}, [zero-heap](demo:nuttx/example_rust_zh){:target="_blank"}) · Zephyr ([heap](demo:zephyr/example_rust_heap){:target="_blank"}, [zero-heap](demo:zephyr/example_rust_zh){:target="_blank"})

Both `no_std` examples initialize LVGL, create the widgets under the LVGL lock,
then start the UI timer. If LVGL initialization or timer startup fails,
`app_main` returns before spawning the graphics, producer or consumer thread.

The timer callback only sets an `AtomicBool`. Each frame the graphics
worker consumes pending requests with `UI_PENDING.swap(false, Ordering::Relaxed)`.
On a refresh it reads the atomic counter and updates both widgets under
the LVGL lock.

These workers don't poll for stop requests. Dropping a local `JoinHandle`
requests a stop and can block waiting for the worker to exit. The heap example
detaches all three workers before calling `ove::run()`. The zero-heap example
keeps their handles in static cells.

## Heap mode — channel endpoints and closures

The producer and consumer each take ownership of one channel endpoint.
The consumer captures a clone of the shared counter. The graphics worker
takes the original `Arc`. This excerpt omits the UI helper definitions.

```rust
#![cfg_attr(not(feature = "std"), no_std)]

use core::sync::atomic::{AtomicBool, AtomicU32, Ordering};
use ove::heap::Arc;
use ove::{channel, lvgl, InitCell, Priority, Thread, Timer};

// Pull in the libc-malloc-backed `#[global_allocator]` for bare-metal
// builds. On host (`feature = "std"`) it's a no-op.
use ove_allocator as _;

static UI_TIMER: InitCell<Timer> = InitCell::new();
static UI_PENDING: AtomicBool = AtomicBool::new(false);

fn ui_timer_cb() {
    UI_PENDING.store(true, Ordering::Relaxed);
}

#[ove::main]
fn app_main() {
    ove::log::try_init();
    log::info!("Rust example (heap mode): init");

    let (tx, rx) = channel::channel::<u32, 8>().expect("channel create");
    let last_value: Arc<AtomicU32> = Arc::new(AtomicU32::new(0));

    UI_TIMER.init(Timer::new(ui_timer_cb, 200, false).expect("timer"));
    if lvgl::init().is_err() {
        return;
    }
    {
        let _g = lvgl::lock();
        create_ui();
    }
    if UI_TIMER.start().is_err() {
        return;
    }

    let producer = Thread::builder()
        .name(c"producer")
        .priority(Priority::Normal)
        .stack_size(4096)
        .spawn(move |_stop| {
            let mut count: u32 = 0;
            loop {
                count += 1;
                match tx.try_send(count) {
                    Ok(()) => {}
                    Err(channel::TrySendError::Full(item)) => {
                        log::warn!("Queue full, dropped {item}")
                    }
                    Err(channel::TrySendError::Disconnected(_)) => break,
                    Err(channel::TrySendError::Backend(_, error)) => {
                        log::error!("Send failed: {error}");
                        break;
                    }
                }
                Thread::sleep_ms(500);
            }
        })
        .expect("producer spawn");

    let lv = Arc::clone(&last_value);
    let consumer = Thread::builder()
        .name(c"consumer")
        .priority(Priority::Normal)
        .stack_size(4096)
        .spawn(move |_stop| loop {
            match rx.recv() {
                Ok(v) => lv.store(v, Ordering::Relaxed),
                Err(channel::RecvError::Disconnected) => break,
                Err(channel::RecvError::Backend(error)) => {
                    log::error!("Receive failed: {error}");
                    break;
                }
            }
        })
        .expect("consumer spawn");

    let graphics = Thread::builder()
        .name(c"graphics")
        .priority(Priority::High)
        .stack_size(5120)
        .spawn(move |_tok| {
            let mut last_us = ove::time::get_us().unwrap_or(0);
            loop {
                let now_us = ove::time::get_us().unwrap_or(last_us);
                let elapsed_ms = ((now_us - last_us) / 1000) as u32;
                last_us = now_us;
                {
                    let _g = lvgl::lock();
                    lvgl::tick(elapsed_ms);
                    if UI_PENDING.swap(false, Ordering::Relaxed) {
                        update_ui(last_value.load(Ordering::Relaxed));
                    }
                    lvgl::handler();
                }
                Thread::sleep_ms(33);
            }
        })
        .expect("graphics spawn");

    producer.detach();
    consumer.detach();
    graphics.detach();
    ove::run();
}
```

### What changes between heap and zero-heap

The examples use different communication primitives. The channel tracks
endpoint disconnection. The static queue uses a timed send and a blocking
`recv()` that returns a `Result`.

| | Heap mode | Zero-heap mode |
|---|---|---|
| Communication | `channel::channel::<u32, 8>()` | `ove::queue!(u32, 8)` claims `QueueStorage` through `Queue::create` |
| Thread | `Thread::builder().spawn(closure)` | `ove::thread!(name, fn, prio, stack)` |
| Sharing | Move endpoints and clone `Arc<T>` | `ove::shared!(NAME: T)` → static `InitCell<T>` |
| Global allocator | `use ove_allocator as _;` (libc-malloc shim) | none |

This zero-heap excerpt shows the producer. The full example stores the
graphics and consumer handles the same way.

```rust
#![cfg_attr(not(feature = "std"), no_std)]
use ove::{lvgl, InitCell, JoinHandle, Priority, Queue, Thread, Timer};

ove::shared!(QUEUE: Queue<u32, 8>);
ove::shared!(UI_TIMER: Timer);
static PROD_THREAD: InitCell<JoinHandle<()>> = InitCell::new();

fn producer_entry() {
    let mut count: u32 = 0;
    loop {
        count += 1;
        if let Err(error) = QUEUE.try_send_for(&count, core::time::Duration::from_millis(1000)) {
            log::warn!("Dropped {count}: {error}");
        }
        Thread::sleep_ms(500);
    }
}

#[ove::main]
fn app_main() {
    ove::log::try_init();
    QUEUE.init(ove::queue!(u32, 8));
    UI_TIMER.init(ove::timer!(ui_timer_cb, 200, false));
    if lvgl::init().is_err() {
        return;
    }
    {
        let _g = lvgl::lock();
        create_ui();
    }
    if UI_TIMER.start().is_err() {
        return;
    }

    PROD_THREAD.init(ove::thread!("producer", producer_entry, Priority::Normal, 4096));
    ove::run();
}
```

## Label updates

Normal text uses Rust strings: `label.set_text("Ready")?`. Runtime values
use `label.set_text_fmt(format_args!("Count: {count}"))?`; applications do
not build C strings. For a counter that allocates no text memory per update,
attach binding-managed static storage once under the LVGL lock:

```rust
use ove::lvgl::TextStorage;
static COUNT_TEXT: TextStorage<24> = TextStorage::new();
let counter = label.text_buffered(&COUNT_TEXT, format_args!("Count: 0"))?;
counter.set_text_fmt(format_args!("Count: {count}"))?;
```

The capacity includes the terminator. Overflow and embedded NUL fail without
changing the displayed text. Deleting the label or replacing its text
invalidates the buffered handle.

## Compile-time RTOS detection

`build.rs` emits `rtos_freertos`, `rtos_nuttx`, `rtos_zephyr` as `cfg` flags based on the substrate's `ove_config.h`:

```rust
#[cfg(rtos_freertos)]
const APP_TITLE: &str = "oveRTOS(FreeRTOS) Rust Demo";
#[cfg(rtos_nuttx)]
const APP_TITLE: &str = "oveRTOS(NuttX) Rust Demo";
#[cfg(rtos_zephyr)]
const APP_TITLE: &str = "oveRTOS(Zephyr) Rust Demo";
#[cfg(not(any(rtos_freertos, rtos_nuttx, rtos_zephyr)))]
const APP_TITLE: &str = "oveRTOS Rust Demo";
```

## Logging

The standard `log` crate (`log::info!`, `log::warn!`, `log::error!`, `log::debug!`) routes through the oveRTOS console once `ove::log::try_init()` has been called. Any third-party crate using `log::` macros logs through the same path.

```rust
ove::log::try_init();
log::info!("Producer started, queue at {:p}", &*queue);
```

## Cooperative cancellation

The closure passed to `Thread::builder().spawn(...)` receives a `StopToken`. Outside code calls `handle.request_stop()` (returned from `spawn`); the worker observes `stop.is_stopped()` at its own polling points:

```rust
let handle = Thread::builder()
    .name(c"worker")
    .spawn(move |stop| {
        while !stop.is_stopped() {
            // do work…
            Thread::sleep_ms(10);
        }
        log::info!("worker exiting cleanly");
    })
    .expect("spawn");

// later, from anywhere:
handle.request_stop();
```

## Key APIs demonstrated

| Rust API | C Equivalent | Purpose |
|----------|-------------|---------|
| `channel::channel::<T, N>()` | No direct equivalent | Bounded channel with owned endpoints |
| `ove::queue!(T, N)` | `ove_queue_init` + storage | Typed fixed-size queue with static storage |
| `Arc<AtomicU32>` | manual refcount | Shared counter |
| `Thread::builder().spawn(...)` | `ove_thread_create_with_cleanup` | Closure-capturing spawn with stop-token |
| `Timer::new(cb, ms, oneshot)` | `ove_timer_create` | Periodic callback timer |
| `InitCell<T>` | static initialization | OnceCell-style global cell |
| `#[ove::main]` | `void ove_main(void)` | Export the C-ABI entry point |
| `ove::log::try_init()` + `log::info!` | `OVE_LOG_INF` | std `log` crate integration |
| `AtomicU32` | `ove_mutex_*` over int | Lock-free shared counter |
| `Result<T, ove::Error>` | `int rc` | Typed errors; narrow per-op sets |
| `core::time::Duration` | `uint64_t timeout_ns` | Typed timeouts |
| `lvgl::init()` / `lvgl::lock()` | `ove_lvgl_init` | LVGL bring-up + cross-thread mutex |
| `ove::run()` | `ove_run` | Complete application startup and apply the heap policy |

## How to build

```bash
make qemu.freertos.example_rust         # heap mode
make qemu.freertos.example_rust_zh      # zero-heap mode
make configure && make download && make && make run
```
