# Timers & Deferred Work

NuttX uses native tick resolution. The rounded period must be strictly below both `WDOG_MAX_DELAY` and `UINT32_MAX`; unsupported periods are rejected without shortening or changing an existing timer. Watchdog expiry defers callbacks to HPWORK.

oveRTOS provides two complementary primitives for time-based and deferred execution:

| Primitive | Best for | Execution context |
|-----------|----------|------------------|
| **Timer** | Periodic or one-shot callbacks at a fixed interval | RTOS timer service (backend-specific) |
| **WorkQueue** | Deferring heavier work off a latency-sensitive thread | Dedicated worker thread per queue |

Use a Timer when you need regular time-driven callbacks (polling, statistics, heartbeats). Use a WorkQueue when you need to run heavier work that a latency-sensitive thread should not do itself. From an interrupt, use `ove_work_schedule_from_isr` because `ove_work_schedule` requires thread context on FreeRTOS and NuttX.

Both follow the standard oveRTOS allocation pattern: `_init` / `_deinit` work in zero-heap mode with caller-supplied storage, while `_create` / `_destroy` are heap-only. The matching `OVE_*_DEFINE_STATIC` macros in `ove/storage.h` combine declaration and init at file scope.

---

## Timer

A software timer calls a user-supplied callback after a specified period. Callbacks run in a backend-specific RTOS context (e.g. the FreeRTOS timer service task) — they must be short and non-blocking. Two modes are supported, selected by the `one_shot` flag at init/create time:

- `one_shot != 0`: fires once then stops automatically.
- `one_shot == 0`: periodic — reloads automatically and fires repeatedly.

Where the callback runs, by backend:

| Backend | Context | Priority |
|---------|---------|----------|
| FreeRTOS | timer service task | `CONFIG_FREERTOS_TIMER_TASK_PRIORITY`, `OVE_PRIO_ABOVE_NORMAL` by default |
| Zephyr | system work queue | cooperative (-1, above every preemptible thread); `OVE_PRIO_NORMAL + 1` with the Linux personality |
| NuttX | high-priority work queue (HPWORK) | native 224, above `OVE_PRIO_REALTIME` |

The host test backend runs callbacks on a dispatcher thread. On Zephyr and NuttX, firings that pile up while a call is still pending may be merged into one. `ove_timer_stop()` may still let one call that is already running or queued run once (on FreeRTOS more, see the API table); `ove_timer_deinit()`, `ove_timer_deinit_checked()`, `ove_timer_destroy()`, and `ove_timer_destroy_checked()` wait for a running call to finish, so never expect a timer to retire itself from its own callback.

### Cleanup context

Before cleanup, ensure callers outside the timer's own callback, including
ISRs, have finished using the timer and cannot start new operations. Keep
callback data and backing storage alive until cleanup succeeds (`OVE_OK` for
checked APIs, or return from legacy void cleanup) — not merely until a refused
checked call returns. Do not stop the thread performing cleanup or hold a lock
the callback needs while waiting for it to finish.

Release a live timer only from a thread where `ove_sync_context()` reports
`OVE_SYNC_CONTEXT_BLOCKING`. On FreeRTOS the scheduler must be running, and
the timer service task cannot release any timer. On Zephyr and NuttX, a timer
cannot retire itself from its own running system work-queue or HPWORK
callback, while retiring an unrelated timer from that worker or draining from
an external thread remains allowed. On host POSIX, all timer callbacks and
async critical sections are excluded.

`ove_timer_deinit_checked()` and `ove_timer_destroy_checked()` report
inadmissible contexts and own-callback self-teardown with `OVE_ERR_BUSY`
before mutating timer state. After `OVE_ERR_BUSY`, the timer remains live and
callbacks may continue to fire, so the handle, backing storage (or heap
allocation), and callback data must remain valid until a later retry from a
valid context succeeds with `OVE_OK`. Both return `OVE_ERR_INVALID_PARAM` on
`NULL`, `OVE_ERR_NOT_SUPPORTED` when `CONFIG_OVE_TIMER` is disabled, and
`OVE_OK` once the timer is stopped and drained (`ove_timer_destroy_checked()`
frees heap storage only on `OVE_OK`).
The legacy void wrappers `ove_timer_deinit()` and `ove_timer_destroy()` treat
`NULL` as a no-op and trap on non-`NULL` refusal. Unrecoverable failure after
teardown begins (including an unproven NuttX drain) traps even in release
builds on both checked and legacy paths.

### FreeRTOS timer commands

Start, stop, reset and period changes submit commands without waiting for
queue space. `OVE_OK` means the command was accepted. A full queue returns
`OVE_ERR_TIMEOUT` without submitting a command or changing the last accepted
period. Earlier commands and expiries can still take effect.

`ove_timer_get_period_ns()` reports the exact requested value in queue
acceptance order, even when a task and an ISR change the same timer.
The countdown for a new period begins when the timer task processes the
change. An expiry from the previous period can still invoke the callback.
After a successful stop request, multiple callbacks can run before the
timer task processes the stop. Keep backing storage and callback data
alive until [cleanup](#cleanup-context) succeeds.

### State Machine

On FreeRTOS the transitions below show when the timer task applies each command.

```mermaid
stateDiagram-v2
    [*]     --> IDLE    : ove_timer_init() / ove_timer_create()

    IDLE    --> RUNNING : ove_timer_start()
    RUNNING --> IDLE    : ove_timer_stop()

    RUNNING --> RUNNING : period elapses\n(periodic mode)\ncallback fires, auto-reload
    RUNNING --> IDLE    : period elapses\n(one-shot mode)\ncallback fires

    RUNNING --> RUNNING : ove_timer_reset()\n(restart countdown)
    RUNNING --> RUNNING : ove_timer_start()\n(restarts from beginning of period)

    IDLE    --> [*]     : ove_timer_deinit() / ove_timer_destroy()
    RUNNING --> [*]     : ove_timer_deinit() / ove_timer_destroy()\n(stops first)
```

### Periodic vs One-Shot

```mermaid
graph LR
    subgraph Periodic["Periodic  (one_shot = 0, period T)"]
        direction LR
        S0(["start"]) -->|T| CB0(["callback\nfire"])
        CB0 -->|"reload"| CB1(["callback\nfire"])
        CB1 -->|"reload"| CB2(["…"])
    end

    subgraph OneShot["One-Shot  (one_shot ≠ 0, period T)"]
        direction LR
        S1(["start"]) -->|T| CB3(["callback\nfire"])
        CB3 --> DONE(["IDLE"])
        DONE -.->|"ove_timer_start() to re-arm"| S1
    end

    style CB0  fill:#48b,stroke:#333,color:#fff
    style CB1  fill:#48b,stroke:#333,color:#fff
    style CB3  fill:#48b,stroke:#333,color:#fff
    style DONE fill:#888,stroke:#333,color:#fff
```

The callback receives a handle to the fired timer and the `user_data` pointer supplied at init/create, so a single handler can serve multiple timers:

```c
struct my_ctx {
    uint32_t ticks;
};

static void on_timer(ove_timer_t timer, void *user_data)
{
    struct my_ctx *ctx = user_data;
    ctx->ticks++;
}
```

### API

| Function | Signature | Description |
|----------|-----------|-------------|
| `ove_timer_init` | `int (ove_timer_t *timer, ove_timer_storage_t *storage, ove_timer_fn callback, void *user_data, uint32_t period_ms, int one_shot)` | Initialise a timer from caller-supplied storage in the stopped state. |
| `ove_timer_deinit` | `void (ove_timer_t timer)` | Legacy void wrapper: `NULL` is a no-op; otherwise stops and releases the timer in a valid [cleanup context](#cleanup-context), trapping on refusal. The caller retains the storage. |
| `ove_timer_deinit_checked` | `int (ove_timer_t timer)` | Stop and drain the timer. Returns `OVE_OK` on success, `OVE_ERR_INVALID_PARAM` on `NULL`, `OVE_ERR_BUSY` before mutating state on an inadmissible [cleanup context](#cleanup-context) or own-callback self-teardown (retryable), or `OVE_ERR_NOT_SUPPORTED` when `CONFIG_OVE_TIMER` is disabled. |
| `ove_timer_create` | `int (ove_timer_t *timer, ove_timer_fn callback, void *user_data, uint32_t period_ms, int one_shot)` | Heap-allocate a timer in the stopped state. Requires `OVE_HEAP_TIMER`. |
| `ove_timer_destroy` | `void (ove_timer_t timer)` | Legacy void wrapper: `NULL` is a no-op; otherwise stops, drains, and frees a heap-allocated timer in a valid [cleanup context](#cleanup-context), trapping on refusal. Requires `OVE_HEAP_TIMER`. |
| `ove_timer_destroy_checked` | `int (ove_timer_t timer)` | Calls `ove_timer_deinit_checked()` and frees heap storage only on `OVE_OK`. Returns `OVE_ERR_INVALID_PARAM` on `NULL`, `OVE_ERR_BUSY` before state mutation while keeping handle and heap backing intact for retry, or `OVE_ERR_NOT_SUPPORTED` when `CONFIG_OVE_TIMER` is disabled. Requires `OVE_HEAP_TIMER`. |
| `ove_timer_start` | `int (ove_timer_t timer)` | Arm the timer. If already running, restarts from the beginning of the period. |
| `ove_timer_stop` | `int (ove_timer_t timer)` | Request a stop. A running or queued callback can still run once. [FreeRTOS](#freertos-timer-commands) allows multiple callbacks. |
| `ove_timer_reset` | `int (ove_timer_t timer)` | Restart the countdown or start a stopped timer. |
| `ove_timer_set_period_ns` | `int (ove_timer_t timer, uint64_t period_ns)` | Change the period and arm or restart the timer. An earlier expiry can still invoke the callback. |
| `ove_timer_get_period_ns` | `uint64_t (ove_timer_t timer)` | Read the exact initial or last accepted period before tick rounding. Retained while stopped. Returns 0 for NULL. |

Static-storage macro: `OVE_TIMER_DEFINE_STATIC(name, cb, user_data, period_ms, one_shot)` (in `ove/storage.h`).

### Example: 1 Hz Stats Collection

```c
#include <ove/ove.h>

extern struct ove_audio_graph *g_graph;   /* your audio graph */

static ove_timer_t g_stats_timer;

static void stats_cb(ove_timer_t t, void *user_data)
{
    (void)t;
    struct ove_audio_graph_stats stats;
    if (ove_audio_graph_get_stats(g_graph, &stats) != OVE_OK)
        return;
    OVE_LOG_INF("cycles=%llu underruns=%u avg_us=%u",
                (unsigned long long)stats.cycles,
                (unsigned)stats.underruns, (unsigned)stats.avg_process_us);
}

int app_init(void)
{
    int rc = ove_timer_create(&g_stats_timer, stats_cb, NULL,
                              1000 /* ms */, 0 /* periodic */);
    if (rc == OVE_OK)
        rc = ove_timer_start(g_stats_timer);
    return rc;
}

void app_shutdown(void)
{
    ove_timer_destroy(g_stats_timer);
}
```

Or, with the static-init macro (works in both heap and zero-heap modes):

```c
void stats_cb(ove_timer_t t, void *user_data);   /* as above */

OVE_TIMER_DEFINE_STATIC(g_stats_timer, stats_cb, NULL, 1000, 0);

int app_init(void)
{
    return ove_timer_start(g_stats_timer);
}
```

---

## WorkQueue

Each WorkQueue has a dedicated worker thread that runs one handler at a time.
FreeRTOS and NuttX have 16 pending slots per queue and the POSIX host has 64.
The worker takes the first ready item in submission order, skipping items
whose delays have yet to expire. A running handler can hold up all later work.

All three submission calls check for a pending or running item first
(`OVE_ERR_BUSY`). If no slot is free they return `OVE_ERR_QUEUE_FULL`
without waiting for space. Accepted items hold a slot until dispatch or
cancellation. Delays start at submission and need no extra space at expiry.

Zephyr uses a native queue with no fixed slot limit. Delayed items join
the queue at expiry. Standard builds use 64-bit timeouts. With custom
32-bit timeouts, keep converted tick counts below both rollover and the
reserved forever value. On NuttX, while work is pending the queue needs
to sample the tick counter at intervals shorter than one full counter
wrap. Allow the worker to run often enough, including between handlers.

Bind each item to a live queue at creation. Use `ove_work_schedule(work)`
from a thread, `ove_work_schedule_from_isr(work)` from an interrupt or
`ove_work_schedule_delayed(work, ms)` for a delay from a thread.
The ISR call is nonblocking on RTOS targets. The POSIX host simulates it
with a mutex. To switch queues, close and recreate the item.
Regenerate target storage sizes and rebuild consumers for the new FreeRTOS
and NuttX item and queue layouts.

### Execution Flow

```mermaid
graph LR
    subgraph Submitters
        THREAD["Thread"]
        ISR["ISR"]
    end

    subgraph WQ["WorkQueue"]
        direction LR
        PENDING["Pending work"]
        WORKER["Worker Thread\n(priority P)"]
        PENDING -->|"first ready item"| WORKER
    end

    THREAD -->|"ove_work_schedule(work)\nove_work_schedule_delayed(work, ms)"| PENDING
    ISR -->|"ove_work_schedule_from_isr(work)"| PENDING

    WORKER -->|"handler(work)"| HANDLER["Handler\nFunction"]

    style ISR     fill:#a54,stroke:#333,color:#fff
    style WORKER  fill:#48b,stroke:#333,color:#fff
    style HANDLER fill:#48b,stroke:#333,color:#fff
```

### Work Item Lifecycle

```mermaid
stateDiagram-v2
    [*]       --> IDLE      : ove_work_bind() / ove_work_bind_static()

    IDLE      --> PENDING   : ove_work_schedule()\nove_work_schedule_from_isr()\nove_work_schedule_delayed()

    PENDING   --> IDLE      : ove_work_cancel()\n(if not yet executing)
    PENDING   --> EXECUTING : worker thread dequeues item

    EXECUTING --> IDLE      : handler returns

    PENDING   --> PENDING   : duplicate submit rejected\nwith OVE_ERR_BUSY
    EXECUTING --> EXECUTING : duplicate submit rejected\nwith OVE_ERR_BUSY
```

### API

| Function | Signature | Description |
|----------|-----------|-------------|
| `ove_workqueue_init` | `int (ove_workqueue_t *wq, ove_workqueue_storage_t *storage, const char *name, ove_prio_t priority, size_t stack_size, void *stack)` | Initialise a work queue from caller-supplied storage and stack buffer. Spawns the worker thread. |
| `ove_workqueue_deinit_checked` | `int (ove_workqueue_t wq)` | Stop the worker and release the queue. On success the caller can reuse the storage and stack. |
| `ove_workqueue_deinit` | `void (ove_workqueue_t wq)` | Same cleanup, but ignores NULL and traps on refusal. |
| `ove_workqueue_create` | `int (ove_workqueue_t *wq, const char *name, ove_prio_t priority, size_t stack_size)` | Heap-allocate the queue and its stack. Requires `OVE_HEAP_WORKQUEUE`. |
| `ove_workqueue_destroy_checked` | `int (ove_workqueue_t wq)` | Stop the worker and free a queue allocated by `ove_workqueue_create`. Requires `OVE_HEAP_WORKQUEUE`. |
| `ove_workqueue_destroy` | `void (ove_workqueue_t wq)` | Same heap cleanup, but ignores NULL and traps on refusal. |
| `ove_work_bind_static` | `int (ove_work_t *work, ove_work_storage_t *storage, ove_workqueue_t wq, ove_work_fn handler)` | Bind caller storage to a queue. The handle equals the storage address. |
| `ove_work_bind` | `int (ove_work_t *work, ove_workqueue_t wq, ove_work_fn handler)` | Allocate and bind a heap item. Requires `OVE_HEAP_WORKQUEUE`. |
| `ove_work_deinit_checked` | `int (ove_work_t work)` | Drain a static work item and release its RTOS resources. On success the storage may be reused. |
| `ove_work_deinit` | `void (ove_work_t work)` | Same cleanup, but ignores NULL and traps on refusal. |
| `ove_work_free_checked` | `int (ove_work_t work)` | Drain and free a heap-allocated work item. Requires `OVE_HEAP_WORKQUEUE`. |
| `ove_work_free` | `void (ove_work_t work)` | Same heap cleanup, but ignores NULL and traps on refusal. |
| `ove_work_schedule` | `int (ove_work_t work)` | Submit immediately from a thread. Returns `OVE_ERR_BUSY` if active, `OVE_ERR_QUEUE_FULL` if full or `OVE_ERR_TIMEOUT` on native Zephyr refusal. |
| `ove_work_schedule_from_isr` | `int (ove_work_t work)` | Submit immediately from an interrupt. Returns `OVE_ERR_BUSY` if active or refused by Zephyr, or `OVE_ERR_QUEUE_FULL` if full. |
| `ove_work_schedule_delayed` | `int (ove_work_t work, uint32_t delay_ms)` | Submit from a thread with a minimum delay of `delay_ms`. Same errors as `ove_work_schedule`. |
| `ove_work_cancel` | `int (ove_work_t work)` | Synchronously remove a pending item, or wait for a running handler. Returns `OVE_ERR_INVAL` if the handler already began or the item was idle. |
| `ove_work_is_pending` | `bool (ove_work_t work)` | `true` while the item is queued or its delay runs (the PENDING state above), `false` once the handler starts — when a submit still returns `OVE_ERR_BUSY` — or for NULL. A snapshot; any context. |

Handler signature: `typedef void (*ove_work_fn)(ove_work_t work)`. The handler runs on the queue's own thread, one item at a time. The handle it receives is the item's storage (`ove_work_bind_static()` writes `storage` itself as the handle), so embed the storage in your own struct and recover the struct from the handle with `container_of` to attach per-item context.

Static-storage macros (in `ove/storage.h`):

- `OVE_WORKQUEUE_DEFINE_STATIC(name, stack_sz, wq_name, prio)`
- `OVE_WORK_DEFINE_STATIC(name, queue, handler)`

Queue constructors run at priority 65534, before item constructors at the
default priority. Use a queue declared with `OVE_WORKQUEUE_DEFINE_STATIC`.

Serialize cancellation with submissions and cleanup of the same item.
Exclude binding and other queue operations during shutdown. Stop submissions
and free or deinitialise every bound item first. Checked queue shutdown
returns `OVE_ERR_BUSY` while any item remains bound, even if it was never
scheduled or was cancelled. A false pending snapshot gives no guarantee
that the handler or native worker has finished.

Schedule each item on its bound queue. To change queues, close the item
and create it again on the new queue. All three scheduling functions return
`OVE_ERR_INVALID_PARAM` for NULL.

Cancel and close from another thread that can block. Cancellation and
checked cleanup return `OVE_ERR_INVALID_PARAM` for NULL and `OVE_ERR_BUSY`
in contexts that cannot wait, including the FreeRTOS timer daemon.
A worker gets `OVE_ERR_BUSY` for its own queue and running item and may
also get it for another item on the same queue. On busy, keep ownership
and retry later. Native cleanup failures trap. Only successful cleanup
ends ownership.

A handler cannot submit its own item while it is running.
Use a second item, timer, or an external submitter for recurring work.

### Example: Deferred I/O from an Interrupt

The DMA interrupt schedules a save and a periodic timer schedules
housekeeping. Both work items share `g_io_wq`. Timer callbacks run in thread
context, including NuttX HPWORK, so they can use `ove_work_schedule`
without waiting for queue space.

```c
#include <ove/ove.h>

void do_blocking_save(void);   /* your code */

OVE_WORKQUEUE_DEFINE_STATIC(g_io_wq, 2048, "io_wq", OVE_PRIO_NORMAL);

static void save_handler(ove_work_t work)
{
    (void)work;
    do_blocking_save();
}
OVE_WORK_DEFINE_STATIC(g_save_work, g_io_wq, save_handler);

/* DMA RX complete ISR: the interrupt-safe submit never waits. */
void DMA1_Stream0_IRQHandler(void)
{
    if (ove_work_schedule_from_isr(g_save_work) != OVE_OK) {
        /* OVE_ERR_BUSY: a save is already queued or running;
         * OVE_ERR_QUEUE_FULL: no room, try on the next interrupt */
    }
}

void do_background_housekeeping(void);     /* your code */

static void housekeeping_handler(ove_work_t work)
{
    (void)work;
    do_background_housekeeping();
}
OVE_WORK_DEFINE_STATIC(g_housekeeping_work, g_io_wq, housekeeping_handler);

static void housekeeping_tick(ove_timer_t t, void *user_data)
{
    (void)t;
    (void)user_data;
    int rc = ove_work_schedule(g_housekeeping_work);
    if (rc != OVE_OK) {
        /* Skip this period if the item is busy or the queue is full. */
    }
}

OVE_TIMER_DEFINE_STATIC(tick, housekeeping_tick, NULL, 500 /* ms */, 0 /* periodic */);

int housekeeping_start(void)
{
    return ove_timer_start(tick);
}
```

---

## Kconfig Options

| Option | Default | Description |
|--------|---------|-------------|
| `CONFIG_OVE_TIMER` | `n` | Enable software timer subsystem. |
| `CONFIG_OVE_WORKQUEUE` | `n` | Enable WorkQueue subsystem. |

When the corresponding `CONFIG_OVE_*` is unset, every function in that subsystem becomes a static inline stub: those returning a status return `OVE_ERR_NOT_SUPPORTED`, and the value getters `ove_timer_get_period_ns` and `ove_work_is_pending` return 0 and `false`.

## Headers

| Header | Contents |
|--------|----------|
| `ove/timer.h` | Timer handle, `ove_timer_fn` callback typedef, init/deinit, create/destroy, start/stop/reset, set/get period. |
| `ove/workqueue.h` | WorkQueue and work item handles, `ove_work_fn` typedef, queue lifecycle, item binding, scheduling, cancellation and pending status. |
| `ove/storage.h` | `OVE_TIMER_DEFINE_STATIC`, `OVE_WORKQUEUE_DEFINE_STATIC`, `OVE_WORK_DEFINE_STATIC`. |
