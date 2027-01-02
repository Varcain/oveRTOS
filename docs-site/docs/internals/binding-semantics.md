# Binding Semantics

!!! note "Audience"
    This page is for **oveRTOS developers** writing or reviewing the C++, Rust
    and Zig bindings (`bindings/{cpp,rust,zig}/ove/`). It defines what each
    wrapper must do. App developers can read the [API Reference](../api/index.md)
    instead; this page keeps the three bindings behaviourally identical.

Each binding follows its language's idioms (C++ RAII + `std::expected`, Rust
ownership + typed `Result`, Zig explicit allocators + `defer`). They must not
differ on *behaviour*. **The contract is identical, the syntax is
language-shaped.** A genuine asymmetry (e.g. Rust has channels, C++/Zig do not)
is called out explicitly.

A recurring difference is *how a scope-bound resource is released*:

- **C++** releases in a **destructor** (RAII) at scope exit.
- **Rust** releases in **`Drop`** at scope exit.
- **Zig** has no destructors and releases with an explicit **`defer
  guard.deinit()`** (or `.release()`). It is just as deterministic.

Rust-only ownership rules (typed static storage claims, context admission,
async setup) are stated per subsystem below. They add no C++ or Zig API.

---

## Rust cell lifecycle

Replace `LvCell<T>` and `LvRefCell<T>` with `ove::SharedCell<T>` in both heap
modes. Use `SharedCell::new(value)` directly in static initializers. Access
the value inside `try_with` or `try_with_mut`. Borrows cannot escape the
closure. For `Copy` values, use `try_get`, `try_set` or `try_update`.

Every access returns a `Result`. If another access to the same cell is in
progress, even a nested read returns `Err(ove::Error::Busy)` immediately.
Each cell is independent. Copy out any state needed by LVGL before calling
functions that can invoke another callback.

For both `InitCell` and `InitMut`, only one initializer can claim an empty
cell, so a competing `try_init(value)` returns `Err(value)` and `init` panics.
Shared reads remain safe throughout initialization, with `try_get` returning
`None` and `get` panicking until the value is ready.

`InitCell::shutdown` and `InitMut::shutdown` now require `unsafe`. Let local
cells drop normally. Before removing a static value with `shutdown` or
`InitCell::take`, join workers, drain callbacks, end all borrows and exclude
new users throughout removal. Both operations move the value, even when
dropping it. Never remove a `!Unpin` value that has been pinned, including
via `Pin::static_ref(cell.get())`. Moving the entire value must preserve every
pinning guarantee, including separately pinned inline fields even when the
enclosing type implements `Unpin`. Preserve pinning when using `InitMut::get_mut`.

---

## Zig static storage

Both heap modes require `zig_storage_sizes.h` from the matching target build.
The firmware build and host test runner provide it on the Zig module's
include path. Allocator-backed wrappers and caller-owned slots both embed
native storage and need its exact size and alignment.

Heap-mode documentation and compile-only probes can define
`OVE_ZIG_ANALYSIS_ONLY=1` with `-fno-emit-bin`. If the header is absent,
storage types are incomplete and cannot be allocated. A header on the
include path always takes precedence.

Zig no longer exports `ove.StaticCell(T)`. Use a file-scope `var owner: T = undefined;`
when startup initializes the owner before any access. Use `var owner: ?T = null;`
to represent an empty slot, or an array of optional owners for independent
instances. Serialize initialization, reject duplicate initialization explicitly
and synchronize access if workers can run during startup.

In either heap mode, choose the allocator for each `Queue.create` or
`Thread.spawn` call.
For static backing, supply a `std.heap.FixedBufferAllocator` over your own
buffer. Keep the allocator state and backing at stable addresses until all
users have stopped and each owner has been released once. Borrow owners by
pointer to avoid copying them.

For a thread, `spawnIn` lets the compiler size and align the slot for the
target. In either heap mode, give each concurrent worker its own slot.

```zig
const Worker = ove.Thread(4096);
var slots: [2]Worker.Storage = undefined;

fn worker(stop: ove.StopToken) void {
    while (!stop.isStopped()) ove.thread.sleepMs(1);
}

fn runPair() !void {
    var first = try Worker.spawnIn(&slots[0], .{}, worker, .{});
    defer first.deinit();
    var second = try Worker.spawnIn(&slots[1], .{}, worker, .{});
    defer second.deinit();
    // Use the two workers here.
}
```

Message queues, timers, workqueues and work items also accept typed slots
in either heap mode. Declare each slot as `undefined` before first use.

| Slot type | Constructor |
|---|---|
| `ove.Queue(T, N).Storage` | `try ove.Queue(T, N).init(&slot)` |
| `ove.Timer.Storage` | `try ove.Timer.init(&slot, cfg, callback, args)` |
| `ove.Workqueue(N).Storage` | `try ove.Workqueue(N).init(&slot, name, priority)` |
| `ove.Work.Storage` | `try queue.initWork(&slot, handler)` or `try queue.initWorkWithContext(&slot, &ctx, handler)` |

The wrapper can move. Keep one owner and leave each slot untouched at its
original address from the start of construction until cleanup succeeds.
The caller enforces exclusive use. Reuse a slot after a failed constructor
or successful cleanup. On `error.Busy`, retain the owner, slot and callback
data for retry. Release each work item before its queue.

---

## Timeouts

Relative synchronization and IPC waits use the native engine budget in C, C++,
Rust and Zig. Timeouts and stream short counts refer to this effective budget.
Only explicit FOREVER waits are indefinite; tick phase, scheduling, composed
waits and condition-variable mutex reacquisition can extend elapsed time.

- **FreeRTOS** synchronization, queue, EventGroup, stream and DNS-completion
  waits convert a positive finite budget with exact `ceil(ns * Hz / 1e9)`,
  saturating at `portMAX_DELAY - 1` before narrowing to the tick type. FOREVER
  selects `portMAX_DELAY`, which waits indefinitely only with
  `INCLUDE_vTaskSuspend=1`. A zero DNS timeout selects a ten-second default;
  the DNS serialization mutex wait is outside the budget.
- **NuttX** rounds positive finite waits up to ticks and saturates at
  `min(WDOG_MAX_DELAY - 2, INT32_MAX - 1)` ticks.
- Other engines use their own DNS timeout policies.

### Zig deadlines

Use `try` when reading the steady clock or converting an absolute deadline.

```zig
const deadline = (try ove.Instant.now()).addDuration(.millis(50));
try mutex.lockUntil(deadline);
defer mutex.unlock();
```

`ove.Instant.now()`, `ove.time.nowSteadyNs()`, `ove.time.deadlineToTimeoutNs()`
and all `*Until` methods can return `ove.time.ClockError`. A disabled
`CONFIG_OVE_TIME` gives `error.NotSupported`. Other read failures give
`error.Io`. Relative waits and `.forever` skip the clock. Relative and ISR
operations retain their existing error sets.

Durations and finite deadline arithmetic saturate at `ove.wait_forever - 1`
nanoseconds. Relative waits also clamp raw duration literals. Only
`ove.Instant.forever` encodes an indefinite deadline, and adding a duration
to it preserves that value. Expired deadlines probe with a zero timeout.
`CondVar.waitWhileUntil` checks the predicate first and returns
`error.Timeout` without waiting if the predicate remains true at expiry.

---

## Strings passed to C

| Contract | C++ | Rust | Zig |
|---|---|---|---|
| Transient core text (paths, keys, routes, metadata, TLS hostname) | `const char *` | `&str` / `Option<&str>`; FS also accepts byte paths | `[:0]const u8` / `[*:0]const u8` |
| Retained audio names | persistent C string adapted to a span | `&'static str`, retained counted span | persistent sentinel string adapted to a span |
| Retained shell/thread names | persistent C string | existing `&'static CStr` contract | persistent sentinel string |
| Copied LVGL text, image paths and symbols | `const char *` | `&str`, checked and converted privately | sentinel string |
| Retained LVGL label text | caller-owned persistent buffer | static `TextStorage<N>` + `BufferedLabel<N>` | caller-owned sentinel buffer |
| Reactive LVGL label formatting | persistent printf format | noncapturing Rust formatter function | persistent printf format |
| Built at run time, no heap | `snprintf` into a buffer | selected `_fmt(format_args!(...))` methods | `std.fmt.bufPrintZ` |
| Data with an explicit length (bodies, payloads, NVS values) | pointer + length | `&[u8]` | `[]const u8` |

**Contract notes**

- Rust privately terminates bounded C-string inputs (FS paths 255 bytes, TLS
  hostname 255, httpd method 7 / path 63) and passes counted inputs to NVS,
  response and log consumers by length. A byte slice is never handed to a
  consumer that reads to a terminator. Embedded NUL is rejected before any
  effect. FS byte paths keep non-UTF-8 names. The native `_cstr` variants
  remain available.
- Checked formatting runs once, latches errors and publishes no partial key or
  path. Core staging needs neither LVGL nor a Rust allocator.
  `FmtBuf::as_c_str()` is an optional low-level utility.
- Audio retains static `name_span { data, len }` bytes: no terminator, no
  name cap and no allocation. Readers must use the length.
- Rust LVGL string methods return `Result`: embedded NUL is `InvalidParam`,
  conversion pool exhaustion is `NoMemory`. Short conversions use stack
  scratch, longer ones LVGL's fixed pool; no Rust global allocator is needed.
  `set_text_fmt(format_args!(...))` and `cell_value_fmt` keep the old text on
  preparation errors; LVGL's own void setters follow its assertion policy for
  internal allocation failures.
- `Label::text_buffered` attaches a static `TextStorage<N>` once. Its
  `BufferedLabel` updates allocate no memory; capacity includes the NUL.
  Overflow returns `NoSpace` without truncating UTF-8 or changing the text.
  Replacement and deletion invalidate old tokens; the storage can then be reused.
- `Label::bind_text` accepts `fn(i32, &mut dyn core::fmt::Write) -> fmt::Result`.
  The binding owns the observer context until replacement, deletion or subject
  teardown. `text_status()` reports asynchronous formatting errors, and
  `NotFound` when unbound. A recursive state change that invalidates a render
  reports `Busy` unless LVGL dispatches a fresh render of the latest value.
- A `State` must keep its address while observers are attached (C++ `State`
  is non-copyable, Rust bind methods take `Pin<&State<T>>`, and Zig documents
  this requirement), and dropping or deinitialising it detaches the observers.
- Rust `State<T>::get()` now requires `T: From<i32>`. Existing `State<i32>`
  callers can keep using `get()`. For fallible conversions such as `State<u8>`,
  switch to `try_get()` and handle the original `TryFrom<i32>` error.
  A failed read leaves the LVGL subject unchanged.
- All LVGL operations, including conversion and storage updates, require
  initialized LVGL and its lock. Callbacks already holding the lock must not
  reacquire it. Image strings are borrowed only until the widget copies them;
  image descriptors and pixels must stay alive.
- Rust `ove::net_httpd::ws::send` is `unsafe`: its connection handle is a raw
  pointer that stops being valid once the connection's close callback runs.

---

## Thread

| Contract | C++ | Rust | Zig |
|---|---|---|---|
| Spawn (cooperative) | `Thread<N>(entry, prio, name)` or `t.start(entry, prio, name)` | `Thread::builder()…spawn(f)` / `spawn_cooperative(fn)` | `Thread(N).spawn(alloc, cfg, fn, args)` |
| Entry — no token | `void(void*)` | `spawn_simple(fn())` | `fn()` |
| Entry — cooperative | `void(stop_token)` | `FnOnce(StopToken)` / `fn(StopToken)` | first param `StopToken` |
| Capturing closure | heap mode only | heap `spawn` (`FnOnce`) | via context pointer arg |
| Zero-heap form | caller storage + stack | `spawn_static(&STORAGE, …)` or `spawn_static_simple(&STORAGE, …)` | `Thread(N).spawnIn(&slot, cfg, fn, args)` or `spawn` with a fixed allocator |
| Drop / deinit | `~Thread` → request-stop + join | `Drop` → request-stop + destroy | `deinit()` → request-stop + deinit |
| Opt out of join-on-drop | `detach()` (heap; deleted in zero-heap) | `detach()` | `detach()` (allocator-backed only) |
| Idempotent deinit | yes | yes | yes |
| Cancellation flag | `stop_token::stop_requested()` | `StopToken::is_stopped()` | `StopToken.isStopped()` |
| Request stop | `Thread::request_stop()` | `Thread::request_stop()` | `Thread.requestStop()` |
| Suspend / resume | `suspend()` / `resume()` → `Result<void>` | `suspend()` / `resume()` → `Result<()>` on `Thread` and `JoinHandle` | `suspendThread()` / `resumeThread()` → `Error!void` |
| Current thread | `this_thread::self()` / `get_id()` (null handle on a thread oveRTOS did not create, or from an ISR) | `Thread::with_current(f) -> Option<R>` (`None` there) | `getSelf()` (null there) |
| From an ISR | `thread_list` → `Error::WouldBlock`; sleeps return at once | `spawn_cooperative` / `spawn_simple` / `spawn_static[_simple]` / `thread_list` → `Error::WouldBlock` (claimed static storage returns `Error::Busy` first); `sleep_ms` returns at once | `threadList` → `error.WouldBlock`; `sleepMs` returns at once |
| Priority | `ove_prio_t` (C enum) + `ove::prio_above`/`prio_below` | `Priority` newtype (`u8` level, anchor consts, `above`/`below`) | `Priority` non-exhaustive `enum(c_uint)` (`above`/`below`) |
| State | `ove_thread_state_t` (C enum) | `ThreadState` enum | `State` `enum(c_uint)` |

**Contract notes**

- A live thread handle **owns** the kernel thread. Dropping it requests
  cooperative stop, then joins and releases the worker. Before FreeRTOS
  scheduler startup, teardown deletes the dormant task without running
  entry. C heap callers can register [argument cleanup](../api/threads.md#cleanup-before-entry).
  Zig borrows its context with both `spawn` and `spawnIn`, so the caller
  remains responsible for it. `detach()` discards the owner without
  stopping the worker, so its handle and stack are never reclaimed. Reserve it
  for a bounded set of program-lifetime workers.
- Rust heap `Builder::spawn` and C++ capturing entries register cleanup
  automatically. When FreeRTOS skips entry, the caller destroys the
  closure synchronously during teardown. Capture destructors must be safe
  before startup. They must never unwind, reenter the owner or access
  the thread being destroyed. Native creation failure releases the box
  in the caller. A stop request alone leaves it with the worker.
- C++ direct construction calls `OVE_STATIC_INIT_ASSERT` on startup failure
  and aborts if the hook returns, including release builds. For recovery use
  `ove::Thread<4096> t{ove::defer_init}` and check the `Result<void>` from
  `t.start(entry, prio, name)` or `t.start(entry, ctx, prio, name)`. Retry on
  an empty owner after failure or join. An owned thread returns `Error::Busy`
  without consuming captures, even when the worker already exited. Empty
  owners ignore `set_priority()`. Zero-heap owners stay at a fixed address.
- C++ rejects null entry pointers with `Error::InvalidParam`. Supply a valid
  callable whose construction, conversion, invocation and destruction do
  not throw. Heap capture allocation can return `Error::NoMemory`. Native
  refusal after allocation can consume an rvalue capture.
- Serialize C++ startup, moves, join, detach and destruction with all owner
  access. The worker can run before startup returns. Keep the raw context
  and referenced data alive through worker exit, even after detach.
  Use a string literal or another immutable name at a stable address for
  the lifetime of the program, including for detached workers. Thread
  listings and tracing can retain the name pointer beyond worker exit.
  Tokens and stop sources borrow the native thread. Finish external use
  before teardown and acquire fresh ones after restart.
- Zig `detach()` panics before modifying a live `spawnIn` owner even in release
  builds. It does nothing on an empty owner. For `spawn`, detaching leaks the
  allocation. Keep the allocator's backing memory reserved permanently.
- Zig `Thread.spawn`, `Thread.spawnIn`, `Timer.create` and `Timer.init` take
  `.{}` or `.{&ctx}`. The thread wrapper supplies a leading `StopToken`
  when declared. All four constructors check the
  argument against the declared callback type before passing it to C.
  Use a single or many-item Zig pointer, including const or optional forms.
  For example, `?*const Context` accepts `&ctx` or `null`. For a required
  `*Context`, unwrap optional values first and supply aligned mutable storage.
  Wrap slices, C pointers or `allowzero` pointers in a context struct.
  Keep the context at a stable address and synchronize shared access until
  the worker exits, including after `detach()`.
- Rust `Thread<'a>` and `StopToken<'a>` are copyable views. A view from
  `h.thread()`, `h.stop_token()` or `h.thread().stop_token()` borrows `h`.
  Finish using all copies before joining, dropping or detaching the owner.
  Use `StopToken<'_>` in helpers and keep worker tokens within the entry
  call. Replace `Thread::current().map(|t| t.get_state())` with
  `Thread::with_current(|t| t.get_state())`. The callback can return data
  such as the state. Its thread and stop token cannot escape.
- Rust zero-heap builders now require `&'static ThreadStorage<N>`. Move local
  storage to a `static` and use one slot per concurrent worker. Both builders
  return `Error::Busy` for a claimed slot. Successful join or drop permits
  reuse. Detach, `mem::forget` and failed cleanup reserve the slot permanently.
  The zero-heap `thread!` macro unwraps the result and panics on a busy slot.
- Rust `join()` consumes the owner even on error. It returns `Error::WouldBlock`
  for self-join and propagates native cleanup errors in both modes. Drop
  cannot report failure. Neither path retries or releases resources on error.
- After FreeRTOS scheduler startup, joins can consume notifications already
  pending or arriving during the join in the caller's default slot (index 0).
  This applies to C++ and Rust `join()`, C++ destruction and replacement by
  move assignment, Rust `Drop` and Zig `deinit()`.
- Cooperative cancellation is the supported shutdown path: the entry loops
  `while (!stop_requested())` and the owner calls `request_stop()` (implicitly
  via drop, or explicitly).
- Suspend and resume pass through the [C thread contract](../api/threads.md).
  NuttX reports `NotSupported` for both calls and never reports the suspended
  state. Empty C++ and Zig thread wrappers report `InvalidParam`. Zephyr
  allows ISR calls, while FreeRTOS and the host test backend require thread
  context.
- From an ISR the C thread init/deinit/create/destroy/list calls return
  `OVE_ERR_WOULD_BLOCK`, `ove_thread_get_self` returns NULL and millisecond
  sleeps and delays return at once. The bindings' list, current-thread and
  sleep calls pass this through. Spawning and owner teardown are task-context
  only. Rust heap `spawn`, Zig `spawn` and C++ capturing entries allocate
  first. Rust `join()` returns `Error::WouldBlock`. Rust Drop
  discards the error.
- In C++ and Zig, self-join and native teardown errors are fatal even in release builds.
  C++ aborts on explicit `join()`, destruction or replacement by move assignment.
  Zig `deinit()` panics before freeing the stack and storage. Neither binding
  clears the handle on failure.
- Native pthread workers have no oveRTOS identity even when an oveRTOS task
  created them; they do not inherit its stop flag or state attribution.
- `Priority` is a level on the 0..31 scale in every binding. The named values
  are anchors on it (`OVE_PRIO_NORMAL`, `Priority::Normal`, `.normal`); every
  binding steps between them the same way, clamping at both ends:
  `OVE_PRIO_ABOVE(p, n)` / `ove::prio_above(p, n)` / `p.above(n)` and the
  `below` forms. A level outside the scale cannot be built
  (`Priority::from_level` returns `None`, Zig's `fromLevel` `null`).
- `State` is a typed enum in Rust and Zig; C++ surfaces the raw C enum. Treat
  the named values as the contract, not the integers.

---

## Queue & Channel

`Queue<T, N>` is a bounded MPMC queue of trivially-copyable `T`. A **channel**
(`Sender`/`Receiver`) is a *Rust-only* refcounted layer over `Queue` that adds
peer-drop detection; **C++ and Zig have no channel type** and use `Queue`
directly.

| Contract | C++ | Rust `Queue` | Zig | Rust `channel` |
|---|---|---|---|---|
| Blocking receive | `receive() -> Result<T>` or `receive(T&) -> Result<void>` | `recv() -> Result<T>` | `recv() -> T` (infallible, forever) | `Receiver::recv() -> Result<T, RecvError>` |
| Bounded-wait receive | `try_receive_for(T&, dur) -> Result<void>` | `try_recv_for(dur) -> Result<T>` | `recvFor(dur) -> …!T` | — |
| **Non-blocking receive** | `try_receive() -> Result<T>` (value); legacy `try_receive(T&) -> bool` | `try_recv() -> Result<T>` (`QueueEmpty`) | `tryRecv() -> ?T` | `try_recv() -> Result<T, TryRecvError>` |
| Send (bounded-wait) | `try_send_for(const T&, dur) -> Result<void>` | `try_send_for(dur) -> Result<()>` | `sendFor(dur) -> …!void` | — |
| Queue empty (non-blocking) | `Error::QueueEmpty` | `Error::QueueEmpty` | `null` | `TryRecvError::Empty` |
| Queue full | `Error::QueueFull` | `Error::QueueFull` | `error.QueueFull` | `TrySendError::Full(item)` |
| Peer closed | n/a (no peers) | n/a (no peers) | n/a (no peers) | `Disconnected` on each channel error type |
| Occupancy (snapshot) | `size()` / `size_from_isr()` / `capacity()` / `empty()` / `full()` | `len()` / `len_from_isr()` / `capacity()` / `is_empty()` / `is_full()` | `len()` / `lenFromIsr()` / `capacity()` / `isEmpty()` / `isFull()` | — |

**Contract notes**

- In C++, check the result of every blocking queue transfer. Both
  `send(item)` and `receive(out)` now return `Result<void>`. Read `out`
  only after success. Use `receive()` to get the item in a `Result<T>`
  when `T` supports nonthrowing default and move construction. All three
  operations request an indefinite wait, propagate native errors and return
  `Error::BadHandle` for a null queue handle.
- **Non-blocking receive returns the item by value**, sharing one return channel
  with the empty/closed signal: C++ `Result<T>`, Rust `Result<T>`, Zig `?T`. The
  C++ `bool try_receive(T&)` out-param form remains for hot paths; new code
  should prefer the value form.
- **Empty vs Disconnected** exists only where there are peers to drop: the Rust
  channel. `Receiver::try_recv` returns `TryRecvError::Empty` while a sender is
  alive and `TryRecvError::Disconnected` once the queue is drained *and* every
  `Sender` is gone (as `std::sync::mpsc`). A bare `Queue` is never disconnected.
- Rust channel callers should match `Disconnected` in place of
  `Error::NetClosed`. The `send` and `try_send` methods return
  `Result<(), SendError<T>>` and `Result<(), TrySendError<T>>` respectively.
  Both errors retain the unsent item for `into_inner()`. Match
  `TrySendError::Full(item)` for backpressure. All four operations preserve
  native failures in `Backend`, including event wait failures.
- Each Rust channel owns two private events for readable and writable
  state. The last drop on either side wakes blocked peers. Waiters
  recheck the queue and pass on the signal because events coalesce.
  Waiter order is unspecified. A successful send racing the last
  receiver drop does not guarantee consumption. On FreeRTOS, keep
  the default task notification slot available for event waits.
- Use RESOURCE for channel creation and handle drops, and BLOCKING for
  transfers, including polls. Forgetting handles or dropping them in an
  unsupported context can retain storage. A last drop without PRODUCER
  permission can leave peers blocked.
- Zig's forever-blocking `recv()` is infallible (`T`, not `!T`): a forever wait
  either returns an item or the program is mis-built.
- Native initialization validates nonzero dimensions, size overflow and provider
  limits before entering the kernel. A partial failure retires earlier resources
  and publishes no handle, so the same quiescent backing can be retried. Rust
  and Zig propagate the error. C++ offers checked startup with
  `ove::Queue<int, 8> queue(ove::defer_init);` followed by `queue.init()`.
  Zero-heap queues store aligned bytes, so payloads without a default
  constructor work with `receive(out)` in both modes. C callers keep storage
  and the item buffer exclusive through teardown.
- Queue-only configurations provide `ove_is_in_isr` and `ove_sync_context`
  without SYNC, TIME or ASYNC.

**Rust ownership and context**

- Typed zero-heap backing stays claimed until native cleanup completes; while
  an owner is live, initializing, tearing down, forgotten or retained, another
  claim returns `Busy` before native entry. A clean initialization error
  reopens it. Heap owners are independent; raw owners deinit their backing.
- Payloads are invariant, so shared insertion cannot shorten a stored
  reference's lifetime. Owner `Send`/`Sync` requires `T: Copy + Send`.
- Construction, destruction and notification setup require RESOURCE (an
  unavailable Drop retains the resource and claim); task transfers, including
  zero timeouts, require BLOCKING before any native or clock effect. Outside
  admitted context occupancy snapshots read zero (`is_empty` true, `is_full`
  false), which is not actual emptiness. ISR-named methods called from a task
  take the task route. Relative durations work without TIME; absolute
  deadlines need it.
- `AsyncQueue::arm` and `AsyncSemaphore::arm` take exclusive `&'static mut`
  access and return the shared `&'static` reference only after installing the
  wake callback: initialize at the final address (`StaticCell` works), arm
  once, then publish the reference. `AsyncQueue` needs RESOURCE for this,
  `AsyncSemaphore` PRODUCER. An error still consumes the borrow, so safe code
  cannot retry or reclaim.

### Rust async waiters

- Each `AsyncQueue`, `AsyncSemaphore`, `AsyncEventGroup` and `AsyncStream`
  stores four slots inline. Each pending `recv()`, `acquire()`, `wait_bits()`
  or `read()` reserves one, even when futures share a task. At capacity a
  ready operation can still proceed. A new operation that would wait returns
  `Error::NoSpace`. Completion and cancellation by drop release the slot.
  Forgetting a pending future consumes it permanently.
- Each notification wakes all registered waiters. Successful queue sends,
  semaphore give attempts (even at the ceiling), successful nonzero event
  sets (regardless of mask) and stream deposits (even below the trigger)
  all notify. FreeRTOS dispatches ISR event sets in the timer daemon.
- Wakes can coalesce. A notified future keeps its slot until completion or
  drop and updates its waker when it waits again. An in-flight wake can
  reach a cancelled or replaced waker. A wake requests another poll without
  reserving data, permits or bits. There is no fairness guarantee.
- Poll and drop in a BLOCKING task. Release semaphores from a PRODUCER task.
  ISR releases have no effect. Every participant must also meet the runtime
  [critical-section requirements](#irq-and-context-queries). Delivery runs
  inline after leaving the waiter lock. Waker wake and drop must support
  concurrent and reentrant calls in every delivery context, including
  permitted ISRs and any masks the caller holds. Neither may block or
  unwind through C.

---

## Stream

### C++ queue and stream startup

Direct construction of a queue or stream calls `OVE_STATIC_INIT_ASSERT` on
native startup failure and aborts if the hook returns, even with `NDEBUG`.
For recoverable failure in either heap mode, construct with `ove::defer_init`
and check the `Result<void>` from `queue.init()` or `stream.init(trigger)`.

```cpp
ove::Stream<256> stream(ove::defer_init);
if (auto status = stream.init(1); !status)
    return status;
```

Failed startup leaves the owner ready for retry. A live owner returns
`Error::Busy` from `init` and keeps its buffered data. Exclude all other
access, including ISR calls, during initialization, moves and destruction.
Only heap owners can move. A moved-from owner can be initialized again.

Before successful startup or after a move, `valid()` is false. Transfers
and stream reset report `Error::BadHandle` (boolean polls return false)
and leave outputs untouched. Size, capacity and availability read as zero.
An uninitialized queue reports `empty()` true and `full()` false.

### Stream transfers and storage

In zero-heap Rust, `Stream::create` now returns `Error::Busy` when the same
`StreamStorage` is still in use. Each `stream!` expansion unwraps this result,
so overlapping calls at one site panic. Share a reference to the existing
stream or use separate statics for independent streams. Dropping the owner
releases the storage and ring buffer after native cleanup. Forgetting it
reserves both permanently. Heap mode is unchanged.

A stream moves bytes, so its calls report how many moved rather than failing
when a full stream or a timeout moved fewer than asked. The wrappers pass the C
result through; the C contract (see the [IPC reference](../api/ipc.md)) is that
only an invalid call is an error.

| Contract | C++ | Rust | Zig |
|---|---|---|---|
| Blocking send / receive | `send` / `receive -> Result<size_t>` | `send` / `recv -> Result<usize>` | `send` / `recv -> usize` (panic on fail) |
| Non-blocking | `try_send` / `try_receive -> bool` + count | `try_send` / `try_recv -> Result<usize>` | `sendFor` / `recvFor` with a zero duration |
| Bounded wait | `try_send_for/until` / `try_receive_for/until -> Result<void>` + count | `try_send_for/until` / `try_recv_for/until -> Result<usize>` | `sendFor/Until` / `recvFor/Until -> …!usize` |
| From an interrupt | `send_from_isr` / `receive_from_isr -> Result<void>` + count | `send_from_isr` / `receive_from_isr -> Result<usize>` | `sendFromIsr` / `receiveFromIsr -> …!usize` |
| Full stream, timeout, nothing there | success, count 0 or short | `Ok(0)` or short | 0 or short |
| Empty buffer (`len` 0) | success, count 0, never waits | `Ok(0)`, never waits | 0, never waits |

For blocking C++ transfers, replace the pointer, length and output count with
a single `std::span<const std::byte>` for `send` or `std::span<std::byte>` for
`receive`. Pass `std::byte` arrays directly. For `uint8_t` arrays, use
`stream.send(std::as_bytes(std::span{tx}))` and
`stream.receive(std::as_writable_bytes(std::span{rx}))`.
Check the result before using its count. A successful transfer can be short
or zero, and only the received prefix contains new data. A moved-from stream
returns `Error::BadHandle` even for an empty span.

**Contract notes**

- A receive waits for the stream's trigger level, then takes up to the buffer's
  length; the interrupt receive takes whatever is there.
- An empty buffer never waits, even on a forever wait, and a NULL pointer with a
  length of 0 is accepted, so an empty C++ `std::vector`'s `data()` is fine.
- Zig's `SendError` / `RecvError` (`error.Timeout`) and the async `read`'s
  `WouldBlock` / `Timeout` arms are never produced by the C layer today.

---

## Mutex

| Contract | C++ | Rust | Zig |
|---|---|---|---|
| Wraps the guarded data? | no (bare lock) | **yes** — `Mutex<T>` over `UnsafeCell<T>` | no (bare lock) |
| Blocking lock | `lock()` (abort on fail) | `with_lock(f) -> Result<R>` | `lock()` (panic on fail) |
| Non-blocking try | `try_lock() -> bool` | `try_with_lock(f) -> Result<R>` | `tryLock() -> bool` |
| Bounded-wait try | `try_lock_for/until() -> Result<void>` | `try_with_lock_for/until(..., f) -> Result<R>` | `lockFor() -> LockError!void`, `lockUntil()` adds [clock errors](#zig-deadlines) |
| Scoped access | `LockGuard` / `std::lock_guard<ove::Mutex>` | nonowning `MutexAccess` inside callback | `Guard` (from `acquire()`) |
| Native release | guard destructor | private binding lease at callback end | explicit `guard.release()` / `defer` |
| Recursive variant | `RecursiveMutex` | `RecursiveMutex` | `RecursiveMutex` |
| Idempotent deinit | yes | yes | yes |

**Contract notes**

- Rust's nonowning `MutexAccess` provides `Deref`/`DerefMut`, is `!Send` and
  cannot escape the callback. Dropping or forgetting it leaves the private
  release intact; to release early, end the callback. `RecursiveMutex` has
  matching no-data callback methods and no public unlock.
- Rust callbacks return `ove::Result<R>`. For a distinct application error, map
  it explicitly or return `Ok(app_result)` and use `??` at the call site.
- Native contention or expiry maps to a Rust error (currently `Timeout`;
  same-thread recursive entry to an ordinary data mutex is `Busy`). C++/Zig
  boolean try methods return false on contention.

---

## Synchronization primitives

**Construction and teardown.** The five native synchronization families publish
a handle only after complete initialization. A failure leaves the output
untouched and releases the pieces already initialized, so the backing can be
retried or freed. Teardown requires a successfully initialized, quiescent
object: no waiters, active operations or outstanding mutex acquisitions.

C++ constructors and void acquisition/wait methods invoke the configured
assertion on error and abort if it returns, including in release builds.
Boolean and `Result` methods stay fallible. Rust constructors return errors;
Zig constructors propagate errors and free their allocated storage, and its
void acquisition methods panic.

**Semaphore counts** require `max > 0`, `initial <= max` and counts within the
provider's domain. NuttX and the host test backend use `SEM_VALUE_MAX` as the
ceiling at initialization and on posts without retaining the requested `max`.
Counts must fit in `UBaseType_t` on FreeRTOS and `unsigned int` on Zephyr.
FreeRTOS and Zephyr enforce the requested `max` on posts.

**Condition variables.** `ove_condvar_wait_checked` reports on every return
whether the caller still owns its ordinary mutex: held after success or clean
timeout, either way after other errors. The output must be writable and
disjoint from the primitive. Rust uses it to keep its private cleanup correct
and returns reacquired access only on success or clean timeout; C++ and Zig
convenience methods use the plain status. Waiter retirement finishes before
return; a permanently broken internal mutex has no bounded recovery.

**Rust context admission.** `Mutex`, `RecursiveMutex`, `Semaphore`, `Event`
and `CondVar` check `ove_sync_context` before resource operations, waits and
deadline-clock reads (see [IRQ and context queries](#irq-and-context-queries)):

- Unsupported `Result` methods return `NotSupported` before native entry,
  including zero-time waits; `CondVar` signal/broadcast do nothing there.
  Releasing an already-owned mutex still works with interrupts masked.
- Semaphore releases outside PRODUCER admission have no effect, including in
  an ISR. The Event producer methods take the actual task or ISR route; native
  ISR setup must meet its kernel-aware priority contract.
- Typed zero-heap storage (used by all five creation macros) is claimed before
  native init, rejects a duplicate live init with `Busy`, reopens only after
  cleanup and stays reserved when its owner is forgotten or its teardown is
  unavailable; `T` is still dropped or extracted exactly once. Heap
  construction ignores it. Raw backing must stay stable through cleanup or
  retention.
- A recursive mutex admits at most 65,535 combined held and pending
  acquisitions.

`Semaphore::set_notify` requires PRODUCER admission and is `unsafe`:
registration must be serialized with every native give and other
registration, the old callback and data must outlive in-flight calls, and the
callback must tolerate concurrent calls from all release callers. Native gives
call the hook after every post attempt, even when the count ceiling prevents
an increment.

**Rust `SpinMutex`** gives scoped `with(f)` access: one exclusive data loan and
a private native IRQ key, both released when the callback returns or unwinds.
Re-entering the same object restores its key and panics; different objects can
nest and retire in reverse order. A terminal panic or abort runs no unwind
cleanup. The callback's result passes through unchanged and no reference or
key escapes it. `new` is const; `get_mut`/`into_inner` give exclusive-owner
access. It needs native SYNC plus ASYNC (Cargo `async` selects the runtime).
Keep callbacks short and nonblocking; the
[critical-section](#irq-and-context-queries) rules apply.

---

## EventGroup

- Native initialization publishes a handle only after every stage succeeds. A
  failure releases earlier stages and returns the initialization error; heap
  helpers free failed allocations. This covers C and the C++, Rust and Zig
  constructors. `ove_sync_context` is available with EVENTGROUP alone.
- Masks use the configured payload domain from the `valid_mask` accessor in
  every binding: FreeRTOS reserves its native high byte, other engines expose
  all 32 bits. Invalid scalar masks return zero without effects; ISR clear and
  invalid waits return InvalidParam. Waits reject zero masks and unknown flags
  before touching the result or a deadline clock. Zero set/clear masks are
  valid. Task clear returns the full prior value.
- NuttX snapshots share writer exclusion. Zephyr clear shares the native event
  lock through a private syscall that keeps granted user-mode callers working.
- Zig timed waits return InvalidParam alongside Timeout. Deadline waits
  also propagate [clock errors](#zig-deadlines). The forever wait
  requires valid inputs and panics on an unexpected error.
- FreeRTOS deferred commands use stable internal tokens. Teardown cancels queued
  work before native deletion and releases the backing at once; external
  sources, producers and synchronous users must already be quiescent. The timer
  daemon protects its update against task teardown, drops owner/token access,
  then runs saved notify callbacks after publication; clear propagates its wake
  request. MPU V1 teardown keeps caller privilege. Notify code and data must
  stay live through pending dispatch: unregister/deinit is not a reclamation
  fence.

**Rust ownership and context**

- Typed storage claims one native generation until legal cleanup completes,
  with the same live/forgotten/retained exclusion as `Queue`; the typed
  eventgroup macro uses it. Raw constructors need stable exclusive backing.
- Construction, cleanup and notify setup require RESOURCE; task operations,
  including zero waits, require BLOCKING. Unsupported scalar calls return zero
  and `Result` methods `NotSupported`, before any effect; an unsupported Drop
  retains the resource and claim. ISR-named calls made by a task use the task
  operations. Relative waits work without TIME; `Instant` methods need it.

**Rust async notification setup**

- `AsyncEventGroup::arm`, `AsyncStream::arm` and `AsyncUart::arm` now follow
  `AsyncQueue`. Replace shared setup with `let ready = cell.init(wrapper).arm()?;`
  using a static `StaticCell`. Setup takes `&'static mut self`. EventGroup needs
  RESOURCE permission. Stream and UART need PRODUCER permission, including
  the required task privilege. Share the returned `&'static Self` for async operations
  and use `ready.inner()` for synchronous access. Even a failed attempt
  consumes the static borrow. UART retains a single waker slot. EventGroup
  and Stream use the [four waiter slots](#rust-async-waiters) described above.
- Rust `Uart` no longer implements `Copy` or `Clone`. Borrow it for synchronous
  I/O and move it into just one async wrapper per board handle. This prevents
  another wrapper from replacing its RX wake callback.
- For these three raw setters, serialize registrations, replacements and
  removals with each other. Use task context with privileged mode on the
  FreeRTOS MPU port and supervisor mode on Zephyr. Concurrent producers
  capture the callback and data together, including active UART RX and
  FreeRTOS EventGroup dispatch of previously queued sets. Keep both alive
  through all saved and in-flight calls, even after removal or replacement.

---

## IRQ and context queries

| Query | Available with | Result |
|---|---|---|
| `ove_is_in_isr()` | always | true in interrupt context (inside simulator ISR wrappers on the host test backend) |
| `ove_sync_context()` | SYNC, QUEUE, EVENTGROUP, TIMER or WORKQUEUE | mask of `OVE_SYNC_CONTEXT_RESOURCE` / `_BLOCKING` / `_PRODUCER`; zero when disabled |
| `ove_irq_lock()` / `ove_irq_unlock()` | ASYNC | native exclusion; disabled stubs give none |

None of them needs object setup, allocation, TIME or ASYNC (except the lock).

**Context flags** (full rules on `ove_sync_context` in `ove/irq.h`):

- RESOURCE (native init/destroy) and BLOCKING (mutex acquisition, condition
  variables) need an active, non-idle thread with interrupts enabled; FreeRTOS
  also grants RESOURCE before the scheduler starts.
- PRODUCER (task semaphore/Event posts, serialized notification setup) also
  holds in masked task contexts and nested critical sections, and on FreeRTOS
  before scheduler start and while the scheduler is suspended. It permits
  nothing else.
- All flags are zero in an ISR, in unprivileged code, on unsupported
  architectures, FreeRTOS multicore and NuttX SMP. They are not the test for
  releasing an already-owned mutex, which can stay legal with interrupts masked.
- On the host test backend, timer dispatchers mark callbacks as ISR context
  and critical sections report PRODUCER only. This does not model signal
  handlers or real IRQ exclusion.

**Critical sections.** Every binding shares the native domain of
`ove_irq_lock`/`ove_irq_unlock`; Rust's global `critical_section` provider and
`SpinMutex::with` do not widen it. Pass the opaque 64-bit key back unchanged,
once, in LIFO order on the same thread or handler activation (FreeRTOS task
keys need not be zero). No binding-owned heap or application FFI is needed.
The FreeRTOS admission rules (supported ports, eligible handlers and grouping,
MPU V1 restricted tasks, stop-before-key even with assertions disabled) and the
native-body limitation (unlock restores the captured masks, but native calls in
the body can lower a stronger BASEPRI or clear PRIMASK, so this is not a global
IRQ mask) are stated on `ove_irq_lock` and in the
[IRQ contract](../api/sync.md#irq-critical-sections). Other engines keep their
native contracts.

---

## Timer

| Contract | C++ | Rust | Zig |
|---|---|---|---|
| Create | `Timer(cb, user, period_ms, one_shot)` | `Timer::create(&STORAGE, cb, period_ms, one_shot)`, heap `Timer::new` or unsafe zero-heap `Timer::from_static` | `Timer.create(alloc, cfg, cb, args)` or `Timer.init(&slot, cfg, cb, args)` |
| Mode | `one_shot` bool | `one_shot` bool | `cfg.mode = .periodic / .one_shot` |
| Callback shape | `ove_timer_fn` | `fn()` | `fn()` / `fn(*Ctx)` |
| start / stop / reset | `Result<void>` | `Result<()>` | `Error!void` |
| Period (as requested) | `period() -> std::chrono::nanoseconds` | `period() -> Duration` | `period() -> Duration` |
| Drop / deinit | `close() -> Result<void>` / `~Timer` → legacy destroy/deinit | `close(&mut self) -> Result<()>` / `Drop` → checked destroy/deinit | `close() -> Error!void` / `deinit()` → legacy deinit |
| Idempotent deinit | repeated `close()`; subsequent `~Timer` inert | repeated `close()`; subsequent `Drop` inert | repeated `close()` and `deinit()` |

**Contract notes**

- A timer is created **stopped**; `start()` arms it. `reset()` restarts the
  period from now. When cleanup succeeds in a valid context, closing, dropping,
  or deinitialising the handle stops and destroys the underlying timer; after a
  refused `close()` (or a refused Rust `Drop`), the timer remains live and
  callbacks may continue to fire (see below).
- Dropping or deinitialising the handle waits for a callback that is running,
  so none of the three may do it from the timer's own callback.
- Cleanup requires a thread allowed to block, outside the FreeRTOS timer
  service task, all host timer callbacks, and the timer's own running Zephyr
  system work-queue or NuttX HPWORK callback (retiring an unrelated timer from
  Zephyr's system worker or NuttX HPWORK, or draining from an external thread,
  remains allowed). C++ `~Timer` and move replacement over a live timer and
  Zig `deinit()` over a live timer trap on refusal or unrecoverable cleanup
  failure even in release builds.
- C++ `Timer::close()` calls checked destroy (heap) or checked deinit
  (zero-heap) and reports refusal (such as `Error::Busy`) without clearing the
  handle: the timer stays live, callbacks may continue to fire, and the object,
  inline storage, and callback data must remain valid until a later retry or
  legacy cleanup succeeds. Once `close()` succeeds, the handle is cleared,
  repeated `close()` succeeds without calling C, `~Timer()` and move
  replacement skip teardown, `start`/`stop`/`reset` return `Error::BadHandle`,
  and `period()` returns zero.
- Zig timer callbacks follow the [thread context rules](#thread). Keep
  their context alive and synchronized until cleanup succeeds, including
  while retrying a refused `close()`. Stopping alone does not drain callbacks.
- Zig `Timer.close()` calls checked deinit in both heap and zero-heap modes
  for allocated and caller-owned storage and reports refusal (`error.Busy`)
  without mutating `handle`, `storage`, or `allocator`: the timer stays live
  and callbacks may continue to fire until a later retry or `deinit()`
  succeeds. On success, `handle` and `storage` are cleared before freeing
  any allocated storage. Repeated `close()` and subsequent `deinit()` are inert no-ops,
  `start`/`stop`/`reset` return `error.BadHandle`, and `period()` returns zero.
  `Timer` has single ownership — do not copy a live `Timer` to close, `deinit`,
  or mutate a retiring handle.
- Rust `Timer::close(&mut self)` calls checked destroy/deinit and reports
  refusal (such as `Error::Busy`) without mutating ownership: the timer stays
  live, callbacks may continue to fire, and the handle and any zero-heap
  `TimerStorage` claim remain intact for retry. Once `close()` returns
  `Ok(())`, any zero-heap storage claim is released immediately (before
  `Drop`), repeated `close()` is an inert `Ok(())`, `start`/`stop`/`reset`
  return `Error::BadHandle`, and `period()` returns zero.
- Rust `Drop` also calls checked destroy/deinit (a no-op after a successful
  `close()`) and never panics or retries on refusal. If refused, it leaves heap
  backing alive or permanently forgets the zero-heap `TimerStorage` claim so
  live storage is never freed or reused; callbacks may continue to fire, and
  raw `from_static` backing remains permanently reserved. Unrecoverable native
  cleanup failure after teardown begins still traps even in release builds.
- Rust's `Timer::create` ignores `TimerStorage` in heap mode. In zero-heap
  mode, a second claim returns `Error::Busy` until cleanup succeeds (via
  `close()` or `Drop`), even after stop or one-shot expiry. Forgetting the
  timer or dropping it in a refused context keeps the claim forever. Each
  `timer!` expansion unwraps creation and panics on a collision. Raw
  `from_static` callers must provide exclusive, stable backing themselves until
  cleanup succeeds.

---

## Watchdog ownership

**C++** — Replace `ove::Watchdog watchdog(ms);` with
`auto watchdog = ove::Watchdog::try_acquire(ove::WatchdogId::Wdt0, ms);`
in either heap mode. Check the returned `ove::Result<ove::Watchdog>` before
calling `watchdog->start()`. Transfer ownership by move construction only.
The source becomes invalid and its operations return `Error::BadHandle`.
Serialize all access, including moves, destruction and calls through
the borrowed `handle()`. Never release that handle yourself or use it
after the owner releases the claim.

**Rust** — Replace `Watchdog::take(ms)`, `Watchdog::new(ms)`,
`Watchdog::from_static(storage, ms)` and `watchdog!(ms)` with
`let mut watchdog = Watchdog::take(WatchdogId::Wdt0, ms)?;` in either
heap mode. Import `ove::WatchdogId` and remove caller-provided storage.
The timeout must be nonzero. The owner is `Send` and `!Sync`.
`start()`, `feed()` and `stop()` require mutable access.

**Zig** — Replace `Watchdog.create(ms)` and `wd.init(ms)` with
`const wd = try ove.Watchdog.take(.wdt0, ms);` in either heap mode.
The selector type is `ove.WatchdogId`. Copies share one claim. Call
`try wd.deinit();` once to release it. Overlapping calls, including
cleanup, can return `error.Busy`. Retry after the active call finishes.
Once released, copies return `error.BadHandle` when idle, even if a new
owner has taken the device. To prevent token reuse, Zig returns
`error.NoSpace` after 4,294,967,294 successful acquisitions.

All callers of `ove_watchdog_take` share one claim per device and use
internal static storage. A competing take with a valid timeout returns
`Error::Busy` in C++ and Rust or `error.Busy` in Zig, including during
initialisation and teardown.
Failed initialisation releases the claim. Stopping retains ownership.
Destruction releases the claim after native cleanup. Forgetting the Rust
owner keeps the claim forever.

**Keep the handle if startup or stopping fails.** The watchdog may be armed.
Continue feeding a running watchdog to avoid a reset. Dropping the handle
can leave the device armed, and the driver may refuse a later `take` or
restart. See the [watchdog lifecycle](../api/io.md#watchdog-lifecycle).

---

## Work queue

| Contract | C++ | Rust | Zig |
|---|---|---|---|
| Submit (thread context) | `work.submit()` | `work.submit()` | `work.submit()` |
| Submit from an interrupt | `work.submit_from_isr()` | `work.submit_from_isr()` | `work.submitFromIsr()` |
| Already pending or running | `Error::Busy` | `Error::Busy` | `error.Busy` |
| No room (immediate, delayed or interrupt submit) | `Error::QueueFull` | `Error::QueueFull` | `error.QueueFull` |

In C++, default-construct the owners, then check `start()` and `bind()`.
Replace the old C-style callback with a `void()` function or captureless
lambda. Handlers run on the worker thread and must not throw. Declare
items after their queues so destruction releases the items first.

```cpp
// Inside a function returning ove::Result<>. on_work is a void() function.
ove::Workqueue<4096> queues[2];
ove::Work items[2];
if (auto result = queues[0].start("first", OVE_PRIO_NORMAL); !result)
    return result;
if (auto result = queues[1].start("second", OVE_PRIO_NORMAL); !result)
    return result;
if (auto result = items[0].bind<on_work>(queues[0]); !result)
    return result;
if (auto result = items[1].bind<[] {}>(queues[1]); !result)
    return result;
// Submit while these owners remain in scope.
```

Both modes support arrays. Each zero-heap owner embeds its own storage,
including the worker stack for a queue. Keep it at a stable address.
Heap owners support move construction. Neither mode supports move assignment.
Failed startup or binding leaves an empty owner ready for retry. Starting
a live queue or binding a live item returns `Error::Busy`.

Pass only the delay to `work.submit_delayed(std::chrono::milliseconds{50})`.
Delays outside 0 through `UINT32_MAX` milliseconds return `Error::InvalidParam`.
Submitting or cancelling an empty item returns `Error::BadHandle`.

Even an idle or cancelled item retains its queue. To change queues, call
`work.close()` and bind again after success. Close all items before closing
their queue. Use another thread that can block. An empty owner closes
successfully. On `Error::Busy`, keep the owners alive and retry. Destruction
traps on refusal even in release builds.

Rust's `ove::workqueue!(c"worker", Priority::Normal, 4096)` returns
`Result<Workqueue>` in both modes. Use `?` to propagate errors. In heap mode
each call uses `Workqueue::new`. In zero-heap mode each macro expansion
owns one static slot. A second call at the same site returns `Error::Busy`
while the queue is live. For multiple queues at one site, replace raw
`Workqueue::from_static` calls with a typed array.

```rust
use ove::{Priority, WorkqueueStorage};

static SLOTS: [WorkqueueStorage<4096>; 2] =
    [WorkqueueStorage::new(), WorkqueueStorage::new()];
let mut first = SLOTS[0].create(c"first", Priority::Normal)?;
let second = SLOTS[1].create(c"second", Priority::Normal)?;
first.close()?;
```

Rust binds each `Work<'q>` to its queue at creation. Pass a safe `fn()` path
to `ove::work!` in either mode. The handler must never panic across C.

```rust
fn on_work() {}
let mut work = ove::work!(&second, on_work)?;
work.submit_delayed(50)?;
work.cancel()?;
work.close()?;
drop(work); // End the borrow before closing the queue.
```

For typed construction use `Work::new(&second, ove::work_handler!(on_work))?`
in heap mode. In zero-heap mode each macro expansion owns one slot. Replace
raw `Work::from_static` calls with a static `WorkStorage::new()` per item
and call `slot.create(&second, ove::work_handler!(on_work))?`. Concurrent
claims return `Error::Busy`. Submit and pending queries take shared references.
Cancel and close need mutable access. Retry a refused close from a thread
that can block. Forgetting an item or dropping it on refusal keeps its slot
or allocation and prevents queue shutdown.

Each queue slot reserves the queue and worker stack together. Failed creation
releases both. After releasing all items, call `queue.close()` from another
thread that can block. Retry on `Error::Busy`. Only successful shutdown
allows reuse. Forgetting a live owner or a refused close during `Drop` retains
the allocation or static slot permanently.

In Zig each queue and item can independently use an allocator or a
[typed slot](#zig-static-storage) in either heap mode.
Never copy live owners. Keep each allocator alive until its owner is released.

```zig
var queue = try ove.Workqueue(4096).create(queue_allocator, "worker", .normal);
defer queue.deinit() catch @panic("queue still in use");
var work = try queue.createWork(item_allocator, onWork);
defer work.deinit() catch @panic("work still in use");
try work.submitDelayedFor(.millis(50));
```

For a typed callback use `try queue.createWorkWithContext(item_allocator, &ctx, handler)`.
The handler takes the same pointer type as `&ctx`. Keep the context at a stable
address and synchronize access until item cleanup succeeds. To handle refusal,
call `try work.deinit()` before `try queue.deinit()` while retaining the owners
and context for retry on `error.Busy`. Repeated cleanup succeeds. Binding,
submitting or cancelling through a released owner returns `error.BadHandle`.

**Contract notes**

- Each worker runs one handler at a time. FreeRTOS and NuttX have 16 pending
  slots per queue and the POSIX host has 64. Delayed work reserves a slot on
  submission. Dispatch takes the first ready item in submission order.
  Zephyr uses a native queue without a fixed slot limit and enqueues delayed
  work at expiry. See the [timing limits](../api/timers.md#workqueue).
- All submissions check for Busy before QueueFull and never wait for space.
  Interrupt submission is nonblocking on RTOS targets. The POSIX host
  simulates it with a mutex. Delayed submission and cancellation require a
  thread. Cancellation and cleanup can wait for a running handler.
- Serialize cancellation with submissions and cleanup. Stop submissions and
  release every bound or submitted item before its queue. Give the owner exclusive
  access during shutdown and use a different thread that can block.
- Native `ove_work_deinit_checked` and `ove_work_free_checked` wait through
  the last native item access on success. Like `ove_workqueue_deinit_checked`
  and `ove_workqueue_destroy_checked`, they preserve ownership on
  `OVE_ERR_BUSY`. A worker cannot cancel or close its own running item or
  close its queue. It may also be refused for a sibling on the same queue.
  The void cleanup calls trap on refusal.
- Native `ove_work_bind_static` and `ove_work_bind` retain one queue until
  successful item cleanup. Even a forgotten item keeps checked queue close
  busy. Exclude new bindings during shutdown. Use the item-only
  `ove_work_schedule` variants. Close and recreate to change queues.
- Rebuild all callers and regenerate storage sizes for both queues and items
  on every backend.

---

## SPI and I2C

The native rules (byte counts and provider limits, 16-bit frames and alignment,
buffer overlap, per-segment timeouts, chip-select and mutex scope, read filler,
seven-bit addresses, repeated starts, async completion context and retention)
are defined once in the [SPI](../api/spi.md) and [I2C](../api/i2c.md)
references. They are checked before any effect and apply unchanged through
every binding; I2C transfers are never split to bypass a limit.

C++ `ove::Spi` and `ove::I2c` require successful direct construction. For
recovery, construct with `ove::defer_init` and check `bus.open(cfg)`. A failed
open on an empty owner permits retry. Transfers on an empty owner return
`Error::InvalidParam`. Opening a live owner returns `Error::Busy` and preserves
the original handle even if the new configuration selects another controller.
The same error applies while another owner holds the index, including during
deferred teardown.

Serialize startup, moves and destruction with all access to the owner.
Only heap owners can move. Borrow `handle()` for C interop without closing it.
Keep zero-heap owners stationary and alive until all raw async callbacks and
active calls finish.

Zig `ove.I2c` and `ove.Spi` borrow slices for synchronous calls. Never copy a live
owner. Keep its allocator alive or its initialized `Storage` stationary
through `deinit()`. A second claim on the same slot or controller returns
`error.Busy`. Failed initialization releases any claim it acquired.
Stop all users before cleanup. Repeated cleanup is harmless and subsequent
calls return `error.BadHandle`. For raw or async access, acquire and manage
a separate handle through `ove.ffi`. Never close the owner's handle or submit
async work through it because native close can defer teardown.

Rust owners are documented with examples in the API references.

- `Spi`/`Spi16`, `I2c` and their `AsyncSpi*`/`AsyncI2c` forms take ordinary
  `Config`/`ChipSelect`/`Transfer` values and need no application FFI, Rust
  global allocator or manual pinning. Heap owners use the native allocator;
  static `*Storage` types are claimed until native deinit finishes, and a live
  or forgotten owner makes another init return `Busy`. Owners are not
  `Copy`/`Clone`/`Send`/`Sync`; moving one leaves native backing in place.
- Async owners stage TX/RX in binding-owned buffers. Static capacity overflow
  returns `NoSpace` before I/O. Only a successful live future copies RX back.
  Dropping or forgetting a future does not cancel the I/O: new nonempty work
  returns `BusBusy` until it settles, and `flush().await` consumes its result.
  Owner Drop defers cleanup until native callback, wake and submission tails
  finish; a missing completion retains bounded backing or a claim.
- The `embedded-hal`/`embedded-hal-async` adapters validate the whole operation
  list before effects and reject unsupported shapes.
- Coordinate direct native driver access and raw async users externally.

---

## Inference

The C session rules are in the [inference API](../api/infer.md) and the
[trusted-model and arena contract](inference-runtime.md): one session is
admitted at a time across handles (a second init/create returns `OVE_ERR_BUSY`
before any effect, admission is held through teardown, and a session lost
without closing keeps it); models are trusted, immutable, 16-byte-aligned
build-time assets with no general validator; operations on one handle are
serialized by the caller; model bytes, storage and arena outlive the final
close; a handle cannot be reused once its storage holds another session.

| Contract | C++ | Rust | Zig |
|---|---|---|---|
| Session, heap-allocated (heap mode) | `ove::Model<> m(cfg)` | `Model::new(&cfg)` | `Model.create(&cfg)` |
| Reusable static storage + arena | `static ove::ModelStorage<N> s` | `ModelStorage::<N>::new()` (static) | `var arena: [N]u8 align(16)` |
| Load a model into it | `auto m = s.load(data, size)` | `let mut m = s.load(&cfg)?` | `try m.init(&arena, &cfg)` (zero-heap only) |
| Session end | destructor | `Drop` | `defer m.deinit()` |
| Arena usage including front padding | `m.arena_used()` | `m.arena_used()` | `m.arenaUsed()` |
| Detected allocation/planner exhaustion | `Error::NoMemory` | `Error::NoMemory` | `error.OutOfMemory` |
| Model alignment mismatch | `Error::InvalidParam` | `Error::InvalidParam` | `error.InvalidParam` |
| Schema mismatch | `Error::NotSupported` | `Error::NotSupported` | `error.NotSupported` |
| Unsupported tensor descriptor type or rank above five | `Error::NotSupported` | `Error::NotSupported` | `error.NotSupported` |
| Other setup failure | `Error::MlFailed` | `Error::MlFailed` | `error.MlFailed` |

**Contract notes**

- Below the startup minimum, or once allocation/planning capacity is exhausted,
  setup returns NoMemory (OutOfMemory in Zig); configurations in between are
  undefined. Each setup clears the arena in O(arena_size). Size the arena from
  a measured `arena_used` plus 16 bytes on the real target and re-measure after
  model, provider or TFLM changes. `ove_model_arena_used()` returns zero for
  null or closed handles; a dangling handle is invalid.
- Descriptors keep the exact float32, int8, uint8, int16 or int32 type and rank
  zero to five; unused dimensions are zero. C getters leave the descriptor
  unchanged on error, C++ typed pointer helpers return `nullptr`, Rust and Zig
  propagate the error. Outputs are read-only.
- C++ embedded `Model<N>`, Rust `ModelStorage` and Zig zero-heap `init` reject
  a configured arena larger than their storage before native effects and pass
  smaller sizes through unchanged. C++ `ModelStorage<N>::load` always uses N.
- The arena lives in caller storage meant to be static, never inside an object
  that may land on a thread's stack. A zero-heap C++ `ove::Model<N>` with
  `N > 0` still embeds its arena; prefer `ModelStorage`.
- One session at a time: a pipeline loads its models into one storage in turn,
  ending each session before the next.
- Asymmetry: Zig has no heap-mode form that borrows caller storage; its heap
  build allocates per session with `Model.create`.

**Per binding**

- C++ zero-heap `Model<N>` keeps the constructor assertion policy; if the hook
  returns, the model is empty with a null handle. Heap models allocate the
  requested size regardless of N. `ModelStorage<N>::load` returns errors
  through `Result`.
- Zig `ove.infer.linkedModel("g_my_model_data")` references the generated
  array and its `unsigned int` length; the integration guarantees a complete,
  immutable, aligned array with program lifetime (`modelSlice` is the raw
  adapter). Zero-heap `init` publishes state only after native success, so a
  failed attempt, including `Busy`, leaves an existing owner untouched. The
  wrapper must not move while live (checked in Debug); a repeated close is a
  no-op.
- Rust puts the qualification obligations on `unsafe
  ModelConfig::from_trusted_model` and `unsafe Model::invoke`, and on the
  generated `model_data!` accessor. Sessions borrow the model bytes and their
  storage exclusively. Tensor views accept only `f32`, `i8`, `u8`, `i16` and
  `i32` of the exact descriptor type and are bounds- and alignment-checked.
  Rust uses `ove_is_in_isr()` to detect ISR context, including in the host
  test backend's ISR wrappers and timer callbacks. Construction and invocation
  there return `InvalidParam`. Drop there retains the resources and admission
  permanently, so later construction returns `Busy`. The `ove::infer` crate
  docs hold the full rules.
- `ove_model_binding_arena` reports the live span excluding front padding.
  It is available with INFER alone, also to C++ and Zig, and transfers no ownership.

---

## C++ network startup

Direct construction of `ove::NetIf`, `ove::UdpSocket`, `ove::TcpSocket` and
`ove::TcpListener` requires success.
On failure the constructor calls `OVE_STATIC_INIT_ASSERT` and aborts if the
hook returns, even with `NDEBUG`. For recoverable startup, construct with
`ove::defer_init` and check each `Result<void>` before use.

- Use `ove::NetIf iface{ove::defer_init};` then `iface.init()`. Before
  initialization, `up()` and `get_addr()` return `Error::BadHandle`.
  `down()` keeps the handle live. Destruction calls `ove_netif_deinit`.
- Use `ove::UdpSocket socket{ove::defer_init};` then `socket.open()`.
  The same pattern works for TCP sockets and listeners. `close()` clears
  the handle and permits reopening. While closed, binding, connecting,
  listening, accepting and I/O return `Error::NetClosed`.
- For incoming connections, bind and listen on the open listener. Declare
  `ove::TcpSocket client{ove::defer_init};` and check `listener.accept(client)`
  without opening the client first. Retry with the same closed client after
  a timeout. A closed listener returns `Error::NetClosed` first. Otherwise,
  passing an open client returns `Error::Busy` and preserves its connection.

Starting a live owner returns `Error::Busy` and preserves its handle.
Startup on an empty owner can be retried after failure. Heap builds allocate
backing on demand (`Error::NoMemory` on failure). Moving transfers the backing
and leaves the source empty and reusable. Zero-heap owners stay pinned.
Serialize startup, moves and teardown with all uses of the handle. Finish
I/O before teardown because neither `down()` nor `close()` guarantees that
another thread will wake. Rebuild consumers for the new socket and listener
layouts.

---

## Rust blocking network ownership

Use `let mut` for `ove::net::{NetIf, TcpStream, UdpSocket}` and pass
`&mut` through helpers, including address queries and sends. Each native
call derives its handle from the owner's current inline storage. The
owner can move between calls in either heap mode. A live TLS session
keeps its exclusive stream borrow through cleanup.

All three owners are `Send` but not `Sync`. Coordinate access to the same
physical interface across distinct owners. A mutable borrow only protects
one wrapper. TCP `send_all` returns `Error::NetClosed` on zero progress.

---

## Zig TCP ownership

Replace heap `TcpStream.create()` with `TcpStream.init(allocator)` and
zero-heap in-place initialization with `TcpStream.initIn(&slot)`. Both
return movable owners. On the POSIX test host, opening a TCP socket now
requests `SO_REUSEADDR` in both modes.

Accept returns a new owner. Pass an allocator to `accept` or a separate
`TcpStream.Storage` initialized with `.{}` to `acceptIn`. Allocation failure
(`error.OutOfMemory`) or a claimed slot (`error.Busy`) leaves pending
connections queued. A timeout releases the reservation for retry.

Keep the allocator alive or the slot stationary through `deinit()`.
Transfer ownership by retiring the source after a move. Serialize moves
and cleanup with all uses, including [TLS sessions](#tls-sessions).
Repeated cleanup on the same variable is safe.

---

## TLS sessions

Supply a CA certificate and hostname. Each binding combines setup and the
handshake in one fallible `connect` call. Use TLS I/O only after success.
Keep the connected TCP socket open, stationary and exclusive to TLS during
the call and, on success, until session cleanup finishes. Rust enforces
this borrow. C++ and Zig callers must enforce it themselves.

- In Rust, use `let mut tls = ove::tls_session!(&mut socket, &cfg)?;`.
  Heap builds also support `Session::connect(&mut socket, &cfg)?`.
  In zero-heap builds each macro expansion has one static slot. Reuse
  before drop returns `Error::Busy`, including after `mem::forget`.
  For simultaneous sessions use distinct `ove::net_tls::SessionStorage`
  instances and call `storage.connect(&mut socket, &cfg)?` on each.
  `tls.close()` consumes the session and releases the socket borrow.
- In C++, declare the `ove::TcpSocket` before `ove::tls::Session tls;`.
  The session cannot move. Check the `Result<void>` from
  `tls.connect(socket, cfg)` before using it.
- In Zig, use `var tls = try ove.TlsSession.connect(allocator, &stream, config);`
  and `defer tls.deinit();`. Move the owner without retaining a second copy.
  In both modes the allocator supplies stable native session storage and
  must outlive the session. mbedTLS still uses its heap or configured pool.

In all three bindings `close()` normally attempts to send `close_notify`
before releasing TLS resources. After a fatal TLS error, peer shutdown or
a nonempty send that makes no progress, further valid sends and receives
return `NetClosed` until cleanup and `close()` releases resources silently.
Rust drop, C++ destruction and Zig `deinit()` always release them silently.
Close TCP separately after TLS cleanup.

## HTTP clients

Rust client creation is fallible and all requests take `&mut self`. Use
`let mut client = ove::http_client!()?;` or, for explicit storage,
`let mut storage = ove::net_http::ClientStorage::new();` followed by
`let mut client = ove::net_http::Client::create(&mut storage)?;`.

In zero-heap builds each macro expansion has one static slot. Reusing
that slot before the client drops returns `Error::Busy`, including after
`mem::forget`. Use distinct storage for simultaneous clients. A response
borrows its client exclusively until the last use of the response or its
slices. Copy any bytes needed across requests before reusing the client.
Heap clients allocate independently and their responses can outlive them.

## MQTT clients

- C owns one reusable buffer pair per initialized client and each attempt's
  socket/TLS session separately. A heap pair is allocated lazily and
  atomically; disconnect or failure releases the transport, deinit/destroy also
  frees the pair. Zero-heap pairs are embedded. A `Busy` rejection preserves all
  live state; an accepted reconnect resets local clean-session subscriptions.
  CONNECT/RX preflight completes before any effect.
- C++ callbacks use an instance field with `user_data=this`; the client's
  stable address and non-movability keep the context valid. A failed connect
  restores the previous callback, and clients route independently. Rust stores
  a function pointer in the C user data; Zig uses a comptime trampoline or typed
  context. Owning cleanup in every binding releases an active transport.
- Serialize operations on one client. Message views last only until the
  synchronous callback returns. In C, C++ and Zig, a callback may disconnect
  its client without losing those views. It must return before reconnect,
  destructive cleanup or another packet operation on that client. Raw C
  destroy invalidates the handle. Never destroy through a stale handle.
- In safe Rust, `publish`, `subscribe`, `unsubscribe` and `poll` now require
  `&mut Client` in both heap and zero-heap modes. Bind the client with
  `let mut` and pass it to helpers by mutable reference. The exclusive borrow
  spans callback dispatch, so defer all work on that client, including
  `disconnect`, until the outer operation returns.

---

## Callbacks

Every binding hands the C layer a trampoline, so the context a callback runs in,
and how long its data must live, are the C contract. Each wrapper's docs must
state it the same way, including where an engine does **not** guarantee it.

| Callback | Runs in | After unregister / stop / deinit returns |
|---|---|---|
| Thread entry | the new thread, which ends on return | deinit / destroy waits for the return or skips entry before FreeRTOS scheduler startup |
| Heap thread discard (C, Rust and C++ captures) | the destroyer before FreeRTOS scheduler startup | completed before destroy returns if registered and entry skipped |
| Timer | FreeRTOS timer task, Zephyr system work queue, NuttX HPWORK or host dispatcher thread | One running or queued callback may still run after stop. On FreeRTOS, more can run if the caller outranks the timer task. Deinit and destroy wait for a running callback and require a valid [cleanup context](../api/timers.md#cleanup-context). |
| GPIO interrupt | interrupt context on every engine (host: the injecting thread) | Successful disable or unregister from thread context leaves no active callback. Retry on `Busy` and retain data until unregister succeeds. |
| Work item | the work queue's thread, one item at a time | `ove_work_cancel` / deinit drain it |
| PM policy | the engine's low-priority PM thread, without the PM lock | After replacement, keep the old `user_data` alive until all calls that selected it finish. Shutdown waits for those calls. |
| PM notifier | the PM thread with the PM lock held. Only `ove_pm_activity` and `ove_pm_get_state` are safe PM calls. | Successful unregister waits for a running call and removes one registration. Refusal during shutdown can return while the callback runs. Keep data alive until all matching registrations are removed or shutdown completes. |
| Audio node / tap | the thread driving the graph (audio thread, or the caller of `process`) | stop / deinit wait for a running cycle and stop the device sink's thread (never call them from a callback) |
| httpd handler / WebSocket | the single `httpd` thread, one at a time | stop waits for that thread, which closes open WebSocket connections and calls their `on_close`; a connection handle is valid until its `on_close` returns |
| Shell command | the thread that feeds `process_char` / `process_line` / `process_line_with_hook`, one command at a time under the shell's lock | — (never feed the shell from an ISR; a handler must not wait for another thread using the shell) |

**Contract notes**

- A binding that wraps a callback in a safe API must not promise more than this
  table does. Where a row names a gap, the wrapper documents it rather than
  hiding it (the shell docs in every binding say a handler must not wait for
  another thread using the shell).
- Strings a callback API keeps by pointer (shell command names and help, thread
  names on NuttX, Zephyr and the host test backend) must outlive the
  registration. Rust takes `&'static CStr`, Zig takes comptime or caller-owned
  names, and C++ documents the rule.
- No binding keeps a shell command table of its own, so registration is as
  thread-safe as the C shell: C++ passes the C descriptor through, Zig makes a
  trampoline per handler at comptime, and Rust takes a `Send + Sync`
  function item or closure that captures nothing and monomorphises a
  trampoline per handler (a function pointer value does not build).

---

## LVGL

LVGL widget wrappers are **non-owning** views of an `lv_obj_t`. Delete the
widget tree explicitly with `.del()`. LVGL timer wrappers own their timers.

| Contract | C++ | Rust | Zig |
|---|---|---|---|
| LVGL header version | C/C++ macros `LVGL_VERSION_MAJOR`, `LVGL_VERSION_MINOR`, `LVGL_VERSION_PATCH` | `const fn lvgl::version() -> (u32, u32, u32)` | `ove.ffi.LVGL_VERSION_*` |
| Thread-safety lock | `LvglGuard` (RAII) | `lock() -> LvglGuard` (`Drop`) | `lock() -> LvglGuard` (`defer .deinit()`) |
| `init()` | `int` (raw rc) | `Result<()>` | `Error!void` |
| `tick(ms)` / `handler()` | `void` | `void` | `void` |
| Widget create | `Label::create(parent)` | `Label::create(parent)` | `Label.create(parent)` |
| Chaining | CRTP mixins | blanket traits (`Layout`/`Styleable`/…) | comptime mixin fns |
| Widget ownership | non-owning view | checked, non-owning `Copy` | non-owning value |
| Timer cleanup | `~Timer` | `Drop` | `deinit()` on the single owning value |
| Delete tree | `.del()` | `unsafe { obj.del() }` | `.del()` |
| Canvas pixel backing | borrowed native buffer | copied `CanvasBuffer` or initialized `allocate_buffer`, native widget owns pixels | borrowed native buffer |
| Typed constants | `LV_ALIGN_*` / `LV_PALETTE_*` (C macros) | `lvgl::ALIGN_*` / `Palette` | `lvgl.ALIGN_*` / `lvgl.PALETTE_*` |
| Raw escape hatch | implicit `lv_obj_t*` / `handle()` | `Widget::raw()` + `bindings::` | `obj` field + `ove.ffi` |

**Contract notes**

- Rust seals `Widget`. Store a binding view in your own types. Each view holds
  a pointer and a lifetime token. The first view adds one native event descriptor
  per widget. Hold the LVGL lock for all access, including `is_valid()`. Checks
  search the live tree and event list. Deletion invalidates all copies, including
  event targets, even if LVGL reuses the address. Missing children and parents
  also yield invalid views. Raw access returns null, fallible operations return
  `BadHandle`, and infallible widget access panics. `Animation::start` skips
  invalid widget targets, including those passed to `Animation::tick_fn` or
  helpers with an explicit starting value such as `animate_opa`. The helpers
  `animate_x`, `animate_y` and `animate_width` read the starting value first
  and panic if the view is invalid.
- Rust requires `unsafe` for `del`, `clean`, dialog close and screen loads.
  Only remove independent subtrees outside active native calls involving them.
  Preserve internal children, animation targets in transitions and pointers
  retained by other widgets. Keyboard attachment and chart series removal also
  require `unsafe`. Keep the textarea alive throughout keyboard use and retire
  every series copy before removal. Prefer typed handlers over unsafe raw event
  and animation callbacks.
- Finite LVGL timers pause after the last callback. To rearm, set a new
  repeat count and call `resume()` (Zig `resume_()`). Neither `reset()` nor
  `ready()` resumes a paused timer. Raw timer pointers are borrowed, including
  in callbacks. Never delete the timer directly or change auto-delete.
  Keep callback data valid through owner cleanup. Hold the LVGL lock for
  timer operations, including cleanup before LVGL shutdown.
- Rust Canvas views are `Copy` and pixel storage belongs to the native widget:
  `set_buffer` copies tightly packed rows, `allocate_buffer` creates zeroed
  pixels, both use LVGL's pool and return `Result` (`InvalidParam` for bad
  dimensions, format or length, `NoMemory` on allocation failure), and a failed
  replacement keeps the current pixels. The raw buffer and layer methods are
  `unsafe`. C++/Zig Canvas buffers are borrowed, initialized, native-stride
  backing that the caller keeps valid until native close.
- The graphics thread must hold the LVGL lock around `tick`/`handler` and any
  widget mutation. C++ and Rust release the lock at scope exit (destructor /
  `Drop`); Zig uses `const g = lvgl.lock(); defer g.deinit();`.
- Zephyr LVGL workqueue rendering is unsupported on both hardware and simulators.
- Calls to `init()` during initialization return `Busy` (`OVE_ERR_BUSY` in
  C and C++). Calls after success reuse the existing display and mutex.
- Wait for `init()` to succeed before locking. With LVGL enabled, early
  locking or failed acquisition traps even in release builds.
  Do not nest locks. Release on the same thread. Rust's
  zero-sized `LvglGuard` implements neither `Send` nor `Sync`. Keep it on
  the thread that acquired the mutex and drop it there to release the lock.
- **`init()` is the one place the return shape legitimately differs.** Rust and
  Zig return their typed result; C++ returns a plain `int` rc *on purpose*:
  `lvgl.hpp` must stay **C++20-compatible** (the `test-lvgl-compile` gate compiles
  it pre-C++23), and `ove::Result` is `std::expected`, which is C++23. The
  contract is "non-zero/negative means failure" in all three.
- Prefer the typed `ALIGN_*` / `PALETTE_*` constants over the raw C macros. The
  escape hatch exists for genuinely unwrapped calls (e.g. the 3-byte `lv_color_t`
  return ABI on ARM), which should carry a one-line comment explaining why.

### C++ styles

Replace `button.add_style(style, selector)` with
`button.apply_style(style, selector)`. A `Style` stores its properties
inline and can be copied, moved or destroyed after the call. Hold the
LVGL lock while applying it. Keep the widget alive and the style intact
until all synchronous setter callbacks and the call itself return.

```cpp
// With the LVGL lock held
ove::lvgl::Style rounded;
rounded.radius(8).pad_all(4);
button.apply_style(rounded, LV_PART_MAIN);
button.apply_style(ove::lvgl::Style{}.radius(0), LV_STATE_PRESSED);
```

The pressed state overrides the radius and keeps the padding. Each call
writes only the properties you set, including explicit zeros. These local
values take precedence over ordinary attached styles for the same part
and state. Reapply changes to each widget and selector you want to update.
LVGL may allocate local storage per widget and selector even in zero-heap
applications. Fonts remain borrowed. Keep them alive for all applications
of the style and its copies, and while any widget uses them.

For live sharing, replace `Style::get()` with a caller-owned `lv_style_t`
and attach it using `lv_obj_add_style()`. Keep its address stable, report
changes with `lv_obj_report_style_change()`, and detach it from every
widget and selector or delete those widgets before resetting or destroying it.

---

## Error

All fallible `ove_*` C calls return a negative `OVE_ERR_*` code; each binding
lowers that into its language's error type.

| Contract | C++ | Rust | Zig |
|---|---|---|---|
| Error type | `enum class Error` | `enum Error` (`#[non_exhaustive]`) | `Error` error set |
| Success/failure carrier | `Result<T>` = `std::expected<T, Error>` | `Result<T>` = `Result<T, Error>` | `Error!T` |
| Unknown / unmapped code | Unnamed `Error` value (carries the code) | `Error::Unknown(i32)` (carries the code) | `Error.UnknownErrorCode` in release; **panics in `Debug`** |
| Struct-layout pin (`cmake/ove_abi_types.def`) | none (same compiler as C) | `build.rs` `const` asserts | `comptime` in `abi_contract.zig` |

**Contract notes**

- Static assertions in `include/ove/types.h` pin the numeric error codes.
  C++ defines `Error` variants using the C constants, Rust uses bindgen's
  constants in `from_code` and `to_code`, and Zig matches the imported C
  constants in `mapErrorCode`.
- Unknown-code policy: Rust always surfaces `Error::Unknown(code)`. Zig cannot
  carry a payload in an error set, so it **panics in `Debug`** (loud drift
  detection during development) and **degrades to `Error.UnknownErrorCode` in
  release**, so a shipped binary never crashes on a code the binding has not
  mapped yet.

---

## Version

The oveRTOS version (`include/ove/version.h`) is exposed as compile-time
constants in every binding; see [Versioning](versioning.md).

| Contract | C++ | Rust | Zig |
|---|---|---|---|
| Numbers | `ove::version::major` / `minor` / `patch` | `ove::version::MAJOR` / `MINOR` / `PATCH` | `ove.version.major` / `minor` / `patch` |
| Packed, for comparisons | `ove::version::packed`, `number()` | `ove::version::VERSION`, `number()` | `ove.version.packed_version`, `number()` |
| String | `ove::version::string` (`std::string_view`) | `ove::version::VERSION_STR` (`&str`) | `ove.version.string` (`[]const u8`) |
| Checked against its package manifest | — (no manifest) | at compile time: `Cargo.toml` must match the header | — (the firmware build does not read `build.zig.zon`) |

**Contract notes**

- All three take their values from the C macros (C++ directly, Rust through
  bindgen, Zig through `@cImport`), so none can disagree with the header. The
  exception is a docs.rs build of the Rust crate, which reads hand-kept copies
  in `bindings_stub.rs`. The `version-pin` lint (`make lint`) keeps those and
  the manifests (`Cargo.toml`, `build.zig.zon`, the CLI's `pyproject.toml`) in
  step with the header.

---

## Trace

| Contract | C++ | Rust | Zig |
|---|---|---|---|
| Name an id | `ove::trace::name(id, "draw")` → `bool` | `trace::name(id, c"draw")` → `bool` | `ove.ffi.ove_trace_register_name` |
| Point mark | `ove::trace::mark(id)` | `trace::mark(id)` | `ove.ffi.ove_trace_mark` |
| Scope guard | `ove::trace::Zone z{id};` closes in the destructor | `let _z = trace::Zone::new(id);` closes on drop, and `finish()` closes early | — |
| Manual zone | `zone_begin(id)` / `zone_end(id)` | `zone_begin(id)` / `zone_end(id)` | `ove.ffi.ove_trace_zone_begin` / `ove.ffi.ove_trace_zone_end` |
| Markers disabled | No-ops, `name` returns `false` | No-ops, `name` returns `false` | C semantics |

- Register names from one thread. The trace layer copies up to 31 bytes per
  name and holds 32 entries. Re-registering an id appends an entry, and the
  latest entry wins. Registration returns `false` for an empty name or a full
  table. Rust also returns `false` when another Rust registration is in progress.
- Zones with the same id may nest. An end closes the innermost open zone with
  that id on the current lane.
  Destroy a C++ `Zone` on the thread that opened it. Moving a C++ `Zone`
  transfers responsibility for closing it. Rust `Zone` implements neither
  `Send` nor `Sync`.
- Marks and zones emitted from an interrupt handler use the interrupt lane.
  Zig uses the raw C API.

---

## Maintaining this contract

When you add or change a binding API, update this page in the same change so the
three languages stay aligned. State the rule, not the history of how it was
reached; that belongs in the commit message. The examples under
`apps/{cpp,rust,zig}/` act as conformance tests for these semantics — if an
example has to drop to raw FFI to express something, that is a gap in the
contract (or the wrapper), not a licence to diverge.
