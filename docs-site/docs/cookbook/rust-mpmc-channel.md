# MPMC channel between Rust threads (`ove::channel`)

**Pattern** — multiple producer threads, one or more consumer threads,
exchanging messages through a fixed-capacity FIFO. Crossbeam-style
`Sender` / `Receiver` halves are both cloneable; dropping all of one
side closes the channel to the other.

For C, C++ or Zig peers, use the native `ove_queue_t` API via `ove::ffi`.
Give one owner responsibility for queue storage and cleanup.

## What to enable

`app.yaml`:

```yaml
defconfig:
  - CONFIG_OVE_QUEUE=y
  - CONFIG_OVE_SYNC=y
  - CONFIG_OVE_TIMER=y        # for sleep / timeout demos
```

Each channel uses one queue and two events, so enable both QUEUE and SYNC.
For heap mode enable `features = ["alloc"]` (already implied by `std`).

Create and drop handles in a RESOURCE context. Forgetting a handle or
dropping it in an unsupported context can retain storage indefinitely.
If the last peer drops without PRODUCER permission, waiters can stay
blocked. Use a BLOCKING context even for `try_send` and `try_recv`.
On FreeRTOS, reserve the default task notification slot for event waits.

## Heap mode

```rust
use ove::channel;
use ove::{Priority, Thread};

#[ove::main]
fn app_main() {
    ove::log::try_init();

    let (tx, rx) = channel::channel::<u32, 8>()
        .expect("channel create");

    // Move the only sender into the producer.
    let producer = Thread::builder()
        .name(c"producer")
        .priority(Priority::Normal)
        .stack_size(4096)
        .spawn(move |_tok| {
            for n in 0u32.. {
                match tx.try_send(n) {
                    Ok(()) => {}
                    Err(channel::TrySendError::Full(item)) => {
                        log::warn!("queue full, dropped {item}")
                    }
                    Err(channel::TrySendError::Disconnected(_)) => break,  // all receivers gone
                    Err(channel::TrySendError::Backend(item, error)) => {
                        log::error!("sending {item} failed: {error}");
                        break;
                    }
                }
                Thread::sleep_ms(500);
            }
        })
        .expect("producer spawn");

    // Consumer: move the Receiver in.
    let consumer = Thread::builder()
        .name(c"consumer")
        .priority(Priority::Normal)
        .stack_size(4096)
        .spawn(move |_tok| {
            loop {
                match rx.recv() {
                    Ok(n) => log::info!("got {n}"),
                    Err(channel::RecvError::Disconnected) => break,  // all senders gone
                    Err(channel::RecvError::Backend(error)) => {
                        log::error!("receive failed: {error}");
                        break;
                    }
                }
            }
        })
        .expect("consumer spawn");

    producer.detach();
    consumer.detach();

    ove::run();
}
```

## Zero-heap mode

Replace both unsafe constructors and the counters with one static slot.

```rust
use ove::ChannelStorage;

static CH: ChannelStorage<u32, 8> = ChannelStorage::new();

fn round_trip() {
    let (tx, rx) = CH.split().unwrap();
    tx.try_send(7).unwrap();
    assert_eq!(rx.try_recv(), Ok(7));
}
```

Each slot supports one live channel. After all handles and clones drop,
`split()` starts empty.

## What you get over `Queue<T, N>` directly

- **`Sender` / `Receiver` are `Clone`** — no `Arc::clone(&queue)`
  juggling, no `Arc<Queue<u32, 8>>` typing noise.
- **Disconnection** — after the last sender drops, `recv()` drains
  buffered items before returning `RecvError::Disconnected`. With no
  receivers, `send(item)` returns `SendError::Disconnected(item)`.
  The last drop on either side wakes blocked peers. A send that races
  the last receiver drop may succeed even if nobody reads the item.
- **Retrying a send** — `TrySendError::Full(item)` lets you retry when
  space becomes available. Both send error types provide `into_inner()`
  to recover the item. The `Backend` variants preserve the native error.
- **Shared handle API** — both constructors return the same handle types.

## See also

- [`ove::channel` rustdoc](../api/rust/ove/channel/)
- [`ove_queue` C API](../api/ipc.md#queue) — what the channel sits on top of
- [`embassy_sync::Channel`](https://docs.embassy.dev/embassy-sync/git/default/channel/struct.Channel.html)
  — async equivalent for tasks on the embassy executor (different
  pattern: pure-Rust state, no `ove_queue`).
