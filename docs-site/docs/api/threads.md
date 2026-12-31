# Thread Management

oveRTOS threads are portable wrappers around the native thread primitive of each supported backend: FreeRTOS tasks, Zephyr threads and NuttX tasks (and pthreads on the host test backend). The same `ove/thread.h` API compiles unchanged for every backend — priority mapping, state reporting, and stack profiling are translated at compile time with no runtime indirection.

`ove_thread_get_self()` identifies only threads created through oveRTOS, from
their first entry statement. It returns NULL in native pthread workers even
when an oveRTOS task created them. Worker sleeps and waits therefore do not
update the owner's oveRTOS state, trace identity, or implicit stop token.

!!! warning "`ove_main()` locals are UB after `ove_run()`"
    Anything in `ove_main()`'s automatic storage becomes dangling once the scheduler starts. Pass long-lived state to workers via `static` locals, file-scope variables, or heap allocation. See [Troubleshooting → `ove_main` locals](../getting-started/troubleshooting.md#ove_main-locals-are-ub-after-ove_run) for the full rule.

## Thread States

```mermaid
stateDiagram-v2
    [*] --> READY: heap creation or ove_thread_init()
    READY --> [*]: teardown before FreeRTOS scheduler startup

    READY --> RUNNING: scheduler selects thread
    RUNNING --> READY: ove_thread_yield() / preempted

    RUNNING --> BLOCKED: ove_thread_sleep_ms() / sync wait
    BLOCKED --> READY: delay expires / object signalled

    RUNNING --> SUSPENDED: ove_thread_suspend()
    READY --> SUSPENDED: ove_thread_suspend()
    SUSPENDED --> READY: ove_thread_resume()

    RUNNING --> TERMINATED: entry function returns
    TERMINATED --> [*]: ove_thread_destroy() / ove_thread_deinit()
```

| State | Meaning |
|-------|---------|
| **READY** | Thread is runnable; waiting for the CPU. |
| **RUNNING** | Currently executing on the CPU. |
| **BLOCKED** | Sleeping or waiting on a sync object; will be unblocked automatically. |
| **SUSPENDED** | Explicitly paused via `ove_thread_suspend()`; stays suspended until `ove_thread_resume()`. |
| **TERMINATED** | Entry function has returned. The handle is still valid until the thread is destroyed. |
| **UNKNOWN** | State could not be determined by the backend. |

## Priority Levels

| Constant | Value | Description |
|----------|-------|-------------|
| `OVE_PRIO_IDLE` | 0 | Lowest priority; runs only when no other thread is ready. Suitable for background statistics collection. |
| `OVE_PRIO_LOW` | 4 | Low-priority background work (logging, cleanup). |
| `OVE_PRIO_BELOW_NORMAL` | 8 | Below-default priority; useful for deferring non-urgent work. |
| `OVE_PRIO_NORMAL` | 12 | Default application priority. Most application threads should use this level. |
| `OVE_PRIO_ABOVE_NORMAL` | 16 | Slightly elevated; useful for UI or moderate-latency tasks. |
| `OVE_PRIO_HIGH` | 20 | High priority; prefer for time-sensitive processing threads. |
| `OVE_PRIO_REALTIME` | 24 | Real-time priority; use with care — starvation of lower-priority threads is possible. |
| `OVE_PRIO_CRITICAL` | 31 | Highest priority; reserved for critical system tasks (watchdog feeds, safety monitors). |

Priorities form a scale from 0 to `OVE_PRIO_MAX` (31); the constants above are named anchors on it, and every value in between is a valid priority as well. `OVE_PRIO_ABOVE(p, n)` and `OVE_PRIO_BELOW(p, n)` step `n` levels from a priority, clamped to the scale, for example `OVE_PRIO_ABOVE(OVE_PRIO_NORMAL, 1)` for a thread that must preempt `OVE_PRIO_NORMAL` work but stay below `OVE_PRIO_ABOVE_NORMAL`. Thread and workqueue creation reject a priority above `OVE_PRIO_MAX` with `OVE_ERR_INVALID_PARAM`; `ove_thread_set_priority()` ignores one.

Each RTOS maps the 32 values to 32 distinct native priorities. Higher values mean higher scheduling priority.

From a running task, pass `NULL` to `ove_thread_set_priority()` to change the calling thread's priority. This includes native NuttX pthreads sharing a task group. The POSIX host records the requested priority for `ove_thread_list()` and leaves OS scheduling unchanged. On the host, `NULL` has no effect for callers created outside oveRTOS.

The bindings use the same scale: C++ has `ove::prio_above(p, n)` / `ove::prio_below(p, n)`, Rust `Priority::Normal.above(n)` (with `level()` and `Priority::from_level()`), and Zig `ove.Priority.normal.above(n)` (with `level()` and `fromLevel()`).

## Thread Lifecycle

```mermaid
sequenceDiagram
    participant App as Application
    participant Sched as Scheduler
    participant T as Worker Thread

    App->>Sched: ove_thread_create(&handle, "name", entry, arg, prio, STACK_SZ)
    Note over Sched: Thread enters READY state

    Sched->>T: entry(arg) thread begins executing
    activate T

    T->>Sched: ove_thread_sleep_ms(100)
    Note over T,Sched: Thread moves to BLOCKED
    deactivate T

    Sched-->>T: delay expires, READY then RUNNING
    activate T

    T->>Sched: ove_thread_yield()
    Note over T,Sched: Voluntarily relinquishes CPU
    deactivate T

    Sched-->>T: rescheduled
    activate T

    App->>Sched: ove_thread_suspend(handle)
    Note over T,Sched: Thread moves to SUSPENDED

    App->>Sched: ove_thread_resume(handle)
    Note over T,Sched: Thread returns to READY

    T-->>Sched: entry returns, TERMINATED
    deactivate T

    App->>Sched: ove_thread_destroy(handle)
    Note over Sched: Resources freed
```

## Allocation Strategies

### Heap allocation — `ove_thread_create` / `ove_thread_destroy`

The simpler API when the heap is available. Both the backend storage object and the stack are allocated from the RTOS heap. Available only when `OVE_HEAP_THREAD` is defined (i.e. `CONFIG_OVE_ZERO_HEAP` is **not** set).

```c
#include <ove/ove.h>

static void worker_entry(void *arg)
{
    (void)arg;
    ove_thread_t self = ove_thread_get_self();
    while (!ove_thread_should_stop(self)) {
        /* do work */
        ove_thread_sleep_ms(50);
    }
}

static ove_thread_t worker;

int app_start(void)
{
    return ove_thread_create(&worker, "worker", worker_entry, NULL, OVE_PRIO_NORMAL, 2048);
}

void app_stop(void)
{
    ove_thread_request_stop(worker);
    ove_thread_destroy(worker); /* joins, then frees */
}
```

Before the FreeRTOS scheduler starts, `ove_thread_destroy()` and
`ove_thread_deinit()` delete the dormant task without running its entry.
Otherwise they join the worker. A worker that can run indefinitely must
return on a cooperative stop request. Its owner must wake any unrelated
blocking wait before teardown.

If a worker calls either function on itself, the call returns
`OVE_ERR_WOULD_BLOCK`. The worker continues running and its handle stays
valid. Another thread must perform cleanup.

Once the FreeRTOS scheduler starts, both calls use the joining task's
default notification slot (index 0). They can consume notifications already
pending or sent during the join. Keep application notifications that must
survive a join in a separate slot or use another synchronization primitive.

### Cleanup before entry

If the worker takes ownership of its argument, use
`ove_thread_create_with_cleanup()` with a final `discard` callback. For example,
pass `free` if the argument is a single allocation from `malloc` and the worker
would normally free it.

- If creation fails, neither callback runs. The output handle stays unchanged
  and the caller retains ownership.
- On success, entry may consume the argument before creation returns.
  Once entry runs, cleanup belongs to the worker.
- If destroyed before FreeRTOS scheduler startup, the task never runs.
  After deleting it, the destroyer calls `discard(arg)` exactly once,
  even for a null argument. The callback must be safe before startup and
  must not access the handle being destroyed.

A null callback gives the same behavior as `ove_thread_create()`. A stop
request alone never calls `discard`.

### Static allocation — `ove_thread_init` / `ove_thread_deinit`

Works in both heap and zero-heap mode. The caller supplies both a storage object and a stack buffer.

```c
#include <ove/ove.h>

void worker_entry(void *arg);   /* your thread function */

/* Declare storage at file scope (backend-specific opaque type). */
static ove_thread_storage_t worker_storage;
static uint8_t              worker_stack[2048] __attribute__((aligned(8)));

static ove_thread_t worker;

int app_start(void)
{
    return ove_thread_init(&worker, &worker_storage, "worker", worker_entry, NULL,
                           OVE_PRIO_NORMAL, sizeof(worker_stack), worker_stack);
}
```

### `OVE_THREAD_DEFINE_STATIC` macro

Combines storage declaration, stack allocation, and initialisation into a single file-scope statement. Works in both heap and zero-heap mode. Parameters: `(hname, stack_sz, fn, ctx, prio, tname)`.

```c
void worker_entry(void *arg);

OVE_THREAD_DEFINE_STATIC(worker, 2048, worker_entry, NULL, OVE_PRIO_NORMAL, "worker");
```

When initialization order or error handling must remain explicit, pair
`OVE_THREAD_DEFINE` with `OVE_THREAD_INIT_DEFINED`. The companion derives the
storage and stack arguments without using a file-scope constructor:

```c
void worker_entry(void *arg);

static ove_thread_t worker;
OVE_THREAD_DEFINE(worker_storage, 2048);

int start_worker(void)
{
    return OVE_THREAD_INIT_DEFINED(worker, worker_storage, "worker",
                                   worker_entry, NULL, OVE_PRIO_NORMAL);
}
```

## API Reference

| Function | Signature | Description |
|----------|-----------|-------------|
| `ove_thread_init` | `int (ove_thread_t *handle, ove_thread_storage_t *storage, const char *name, ove_thread_fn entry, void *arg, ove_prio_t priority, size_t stack_size, void *stack)` | Initialise a thread from caller-supplied static storage and stack. `name` must outlive the thread: NuttX, Zephyr and the host test backend keep the pointer. Returns `OVE_ERR_WOULD_BLOCK` from an ISR. |
| `ove_thread_deinit` | `int (ove_thread_t handle)` | Join an initialized thread or delete it before FreeRTOS scheduler startup. Static storage is not freed. Returns `OVE_ERR_WOULD_BLOCK` from an ISR or on self-join. |
| `ove_thread_create` | `int (ove_thread_t *handle, const char *name, ove_thread_fn entry, void *arg, ove_prio_t priority, size_t stack_size)` | Heap-allocate and start a thread. Requires `OVE_HEAP_THREAD` (not declared in zero-heap mode). `name` must outlive the thread, as for `ove_thread_init`. Returns `OVE_ERR_WOULD_BLOCK` from an ISR. |
| `ove_thread_create_with_cleanup` | `int (ove_thread_t *handle, const char *name, ove_thread_fn entry, void *arg, ove_prio_t priority, size_t stack_size, void (*discard)(void *))` | Same as `ove_thread_create` with optional [cleanup before entry](#cleanup-before-entry). |
| `ove_thread_destroy` | `int (ove_thread_t handle)` | Join and free a heap thread or delete it before FreeRTOS scheduler startup and invoke any registered cleanup. Heap mode only. Returns `OVE_ERR_WOULD_BLOCK` from an ISR or on self-join. |
| `ove_thread_get_self` | `ove_thread_t (void)` | Return the handle of the currently executing thread: valid from the first statement of an oveRTOS thread's entry, NULL on a thread oveRTOS did not create. Task context only; NULL from an ISR. |
| `ove_thread_set_priority` | `void (ove_thread_t handle, ove_prio_t prio)` | Call from a running task. Pass a thread handle or `NULL` for the caller. |
| `ove_thread_sleep_ms` | `void (uint32_t ms)` | Block the calling thread for at least `ms` milliseconds. Passing `0` yields for one scheduler tick. Returns immediately from an ISR. |
| `ove_thread_yield` | `void (void)` | Voluntarily relinquish the CPU to another ready thread of equal or higher priority. |
| `ove_thread_start_scheduler` | `void (void)` | Start the RTOS scheduler. Usually called indirectly via `ove_run()`. Does not return on most platforms. |
| `ove_thread_suspend` | `int (ove_thread_t handle)` | Prevent a thread from being scheduled. May be called on the calling thread itself. |
| `ove_thread_resume` | `int (ove_thread_t handle)` | Resume a previously suspended thread. |
| `ove_thread_get_stack_headroom` | `int (ove_thread_t handle, size_t *headroom_bytes)` | Return the minimum free stack observed, with `OVE_ERR_NOT_SUPPORTED` when profiling is unavailable. |
| `ove_thread_get_stack_usage` | `size_t (ove_thread_t handle)` | Legacy, misnamed minimum-free-stack query. Returns `0` both for an exhausted stack and when profiling is unavailable. |
| `ove_thread_get_state` | `ove_thread_state_t (ove_thread_t handle)` | Query the current execution state of a thread. Returns `OVE_THREAD_STATE_UNKNOWN` for a NULL handle. |
| `ove_thread_request_stop` | `void (ove_thread_t handle)` | Cooperative stop signal. The thread keeps running until it observes `ove_thread_should_stop()` and exits its entry function. |
| `ove_thread_should_stop` | `bool (ove_thread_t handle)` | Returns `true` once `ove_thread_request_stop()` has been called for the thread. Polled inside the worker's main loop. |
| `ove_thread_get_runtime_stats` | `int (ove_thread_t handle, struct ove_thread_stats *stats)` | Retrieve total CPU time (`runtime_us`) and utilisation percentage (`cpu_percent_x100`) since the scheduler started. Returns `OVE_ERR_INVALID_PARAM` for a NULL handle or `stats`, `OVE_ERR_NOT_SUPPORTED` if the backend does not provide runtime accounting. |
| `ove_thread_list` | `int (struct ove_thread_info *out, size_t max_count, size_t *actual_count)` | Enumerate all threads. Identity, state, and priority are always populated. `identity` is the RTOS's native identity of the thread. `priority` is the ove-scale priority (a thread created at an ove priority reports that priority; an RTOS service thread reports the highest ove priority at or below its native one). `valid_fields` identifies the optional metrics supplied by the backend. `native_priority` is the value the RTOS uses. `generation` changes with every ove thread start to distinguish threads on reused storage. It is 0 for kernel threads, for Zephyr ove threads that have yet to run, and for NuttX tasks without a state tracker, including builds without `CONFIG_OVE_THREAD_STATE_STATS`. `trace_id` is its tid in trace records, descriptors and profiler samples. `state_times` holds cumulative time per state. Returns `OVE_ERR_NOT_SUPPORTED` if enumeration itself is unavailable, `OVE_ERR_WOULD_BLOCK` from an ISR. |
| `ove_sys_get_mem_stats` | `int (struct ove_mem_stats *stats)` | Query system heap totals: `total`, `free`, `used`, `peak_used` bytes. Returns `OVE_ERR_NOT_SUPPORTED` if unavailable. |

Both controls return `OVE_OK` when the request is handled,
`OVE_ERR_INVALID_PARAM` for a NULL handle, or `OVE_ERR_NOT_SUPPORTED` when
the backend lacks suspension support. Call them from thread context on
FreeRTOS and the host test backend. Zephyr also allows calls from an
ISR. On Zephyr SMP, an ISR suspending a thread running on another CPU may
spin until the target halts.

On the host test backend, external suspension is asynchronous. Resume or
teardown can cancel a pending request before signal delivery. Both controls
and teardown can return `OVE_ERR_BUSY` while a wake is in progress. A failed
wake leaves the worker suspended so the caller can retry.

NuttX returns `OVE_ERR_NOT_SUPPORTED` from both calls for a non-NULL handle.
Its state queries and thread listings never report `SUSPENDED`.

Coordinate initiating calls with destruction on every backend. Deinitialization
invalidates the handle. On supported single-core NuttX ports, deinit waits for
the kernel to release the task ID before caller storage and stacks can be
reused.

## Runtime Statistics and Stack Profiling

```mermaid
graph LR
    T["Worker Thread<br/><small>ove_thread_t handle</small>"]

    subgraph Stats
        direction TB
        R["ove_thread_get_runtime_stats()"]
        S["ove_thread_get_stack_headroom()"]
        ST["ove_thread_get_state()"]
    end

    T --> R
    T --> S
    T --> ST

    R --> RU["runtime_us<br/><small>total CPU time μs</small>"]
    R --> CPU["cpu_percent_x100<br/><small>e.g. 1250 = 12.50%</small>"]
    S --> HW["minimum stack headroom<br/><small>free bytes at deepest use</small>"]
    ST --> STATE["OVE_THREAD_STATE_*<br/><small>RUNNING / READY / BLOCKED<br/>SUSPENDED / TERMINATED</small>"]
```

`ove_thread_get_runtime_stats()` returns `OVE_ERR_NOT_SUPPORTED` when the
backend does not provide CPU accounting: FreeRTOS provides it with
`configGENERATE_RUN_TIME_STATS`, Zephyr with `CONFIG_THREAD_RUNTIME_STATS`,
and NuttX and the host test backend never do. Stack profiling follows the same
explicit convention: `ove_thread_get_stack_headroom()` returns
`OVE_ERR_NOT_SUPPORTED` instead of conflating unavailable data with a real
zero-byte margin. FreeRTOS, Zephyr with stack initialization enabled, and
the heap-enabled host test backend provide the measurement. NuttX currently does
not expose a safe high-water query for an oveRTOS-owned task handle.

<!-- ove:fragment -->
```c
struct ove_thread_stats stats;
int rc = ove_thread_get_runtime_stats(worker, &stats);
if (rc == OVE_OK) {
    /* stats.cpu_percent_x100 == 1250 means 12.50 % */
}

size_t headroom;
rc = ove_thread_get_stack_headroom(worker, &headroom);
if (rc == OVE_OK) {
    /* A zero value is meaningful: this thread exhausted its measured margin. */
}
```

## Thread Snapshot Validity

`ove_thread_list()` initializes every metric deterministically, but a numeric
zero is a measurement only when its validity bit is present. Use
`ove_thread_info_has()` rather than inferring availability from the value:

```c
void consume_cpu_percent(uint32_t pct_x100);   /* your code */

void report_cpu(void)
{
    struct ove_thread_info threads[16];
    size_t count;
    int rc = ove_thread_list(threads, 16, &count);
    if (rc == OVE_OK || rc == OVE_ERR_QUEUE_FULL) {
        for (size_t i = 0; i < count; i++) {
            if (ove_thread_info_has(&threads[i], OVE_THREAD_INFO_VALID_CPU_PERCENT)) {
                consume_cpu_percent(threads[i].cpu_percent_x100);
            }
        }
    }
}
```

| Flag | Field made valid |
|------|------------------|
| `OVE_THREAD_INFO_VALID_STACK_USED` | `stack_used` |
| `OVE_THREAD_INFO_VALID_STACK_SIZE` | `stack_size` |
| `OVE_THREAD_INFO_VALID_CPU_PERCENT` | `cpu_percent_x100` |
| `OVE_THREAD_INFO_VALID_RUNNING_TIME` | `state_times.running_us` |
| `OVE_THREAD_INFO_VALID_READY_TIME` | `state_times.ready_us` |
| `OVE_THREAD_INFO_VALID_BLOCKED_TIME` | `state_times.blocked_us` |
| `OVE_THREAD_INFO_VALID_SUSPENDED_TIME` | `state_times.suspended_us` |
| `OVE_THREAD_INFO_VALID_STATE_TIMES` | All four state-time fields |

Each entry holds its own copy of the thread's name, up to
`OVE_THREAD_NAME_MAX - 1` characters, so it stays valid however long the
caller keeps the entry.

How many threads one call can list depends on the engine. FreeRTOS lists the
tasks in a 32-entry registry kept by the `traceTASK_CREATE`/`traceTASK_DELETE`
hooks, which its FreeRTOSConfig.h installs along with `configUSE_TRACE_FACILITY`,
or with `OVE_FREERTOS_TASK_REGISTRY` set to 1 plus `INCLUDE_uxTaskPriorityGet`,
`INCLUDE_eTaskGetState` and `configUSE_APPLICATION_TASK_TAG` (a RAM-tight build
can skip the trace facility, which grows every kernel object); NuttX, Zephyr and
the host test backend have no limit. `OVE_ERR_QUEUE_FULL` means the call left a live thread out; on
FreeRTOS that includes a task created while the registry was full, which stays
unlisted while it lives. A thread NuttX has no run-time accounting slot for is
still listed, with its running-time bit clear unless it has a state tracker
(below).

The flags are deliberately granular. With `CONFIG_OVE_THREAD_STATE_STATS`,
FreeRTOS, NuttX and Zephyr report all four state buckets for live threads
created through `ove_thread_*`. The host test backend does too until a thread
actually suspends. Signal handlers cannot update the tracker safely, so from
that point the host clears all four flags and counters for that thread, even
after resume. Its current state remains available. Kernel and other
native threads have no state tracker: FreeRTOS, NuttX and Zephyr report only
their cumulative running time, without pretending that `total - running` is
exact blocked time, since that remainder can also include time spent ready or
suspended. Snapshot stack scanning stays
disabled in bounded scheduler-locked traversals, so a backend may know the
allocation size without providing `stack_used`.

The host test backend never scans another pthread's live stack: doing so would
race ordinary stack writes. It publishes a final coloration snapshot when the
thread reaches `TERMINATED`; live external stack-headroom queries therefore
return `OVE_ERR_NOT_SUPPORTED`, and live enumeration reports `stack_size`
without marking `stack_used` valid.

### Rust and Zig snapshots

The Rust and Zig bindings pass their caller-owned snapshot arrays directly to
the C API. They do not allocate and do not impose a smaller binding-specific
thread limit. An undersized array returns `QueueFull`; otherwise its complete
capacity is available to the backend.

Rust exposes validity-aware methods on its zero-copy `ThreadInfo` alias:

```rust
let mut threads = [ove::ThreadInfo::empty(); 32];
for info in ove::thread::thread_list(&mut threads)? {
    if let Some(cpu_x100) = info.cpu_percent_x100() {
        consume_cpu_percent(cpu_x100);
    }
}
```

Zig uses an ABI-pinned `extern struct` with equivalent helpers:

```zig
var threads: [32]ove.thread.ThreadInfo = undefined;
for (try ove.thread.threadList(&threads)) |*info| {
    if (info.cpuPercentX100()) |cpu_x100| {
        consumeCpuPercent(cpu_x100);
    }
}
```

## Example: Worker Thread with Sleep Loop

A typical pattern for a periodic background task — create once at startup, run forever with a fixed sleep interval, and inspect the remaining stack margin during development.

```c
#include <ove/ove.h>

#define WORKER_STACK_SZ  2048
#define WORKER_PERIOD_MS 100

int32_t read_sensor(void);   /* your driver */

static volatile uint32_t sensor_value;
static ove_thread_t       sensor_thread;

static void sensor_entry(void *arg)
{
    (void)arg;
    for (;;) {
        sensor_value = read_sensor();
        ove_thread_sleep_ms(WORKER_PERIOD_MS);
    }
}

void ove_main(void)
{
    if (ove_thread_create(&sensor_thread, "sensor", sensor_entry, NULL,
                          OVE_PRIO_NORMAL, WORKER_STACK_SZ) != OVE_OK)
        return;
    ove_run();  /* starts the scheduler — does not return */
}
```

## Kconfig Options

| Option | Default | Description |
|--------|---------|-------------|
| `CONFIG_OVE_THREAD` | always enabled | Thread management is always compiled. FreeRTOS supports thread creation and teardown before scheduler startup. |

## Header

| Header | Contents |
|--------|----------|
| `ove/thread.h` | Priority enum (`ove_prio_t`), state enum (`ove_thread_state_t`), runtime stats (`struct ove_thread_stats`), thread info / state-time / memory stat structs and thread management functions. See also `OVE_THREAD_DEFINE_STATIC` in `ove/storage.h`. |
