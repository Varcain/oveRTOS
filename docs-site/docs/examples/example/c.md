# Basic Example — C

Source: `apps/c/heap/example/src/app.c` (heap mode) and `apps/c/zeroheap/example/src/app.c` (zero-heap mode) | **Browser demos:** FreeRTOS ([heap](demo:freertos/example_c_heap){:target="_blank"}, [zero-heap](demo:freertos/example_c_zh){:target="_blank"}) · NuttX ([heap](demo:nuttx/example_c_heap){:target="_blank"}, [zero-heap](demo:nuttx/example_c_zh){:target="_blank"}) · Zephyr ([heap](demo:zephyr/example_c_heap){:target="_blank"}, [zero-heap](demo:zephyr/example_c_zh){:target="_blank"})

The C example demonstrates a producer-consumer pattern with optional LVGL display output. Two sibling apps share the same logic but pick different allocation strategies. Heap mode uses `_create()` calls inside `ove_main()`; zero-heap mode uses `OVE_*_DEFINE_STATIC()` macros at file scope.

## Heap mode — `_create()`

`apps/c/heap/example/src/app.c` allocates handles inside `ove_main()` from the RTOS heap. Sizes can be runtime values:

```c
ove_queue_t counter_queue;
ove_mutex_t value_mutex;
ove_thread_t producer_thread_handle;

ove_queue_create(&counter_queue, sizeof(uint32_t), 8);
ove_mutex_create(&value_mutex);
ove_thread_create(&producer_thread_handle, "producer", producer_thread, NULL,
                  OVE_PRIO_NORMAL, 4096);
```

`_create()` / `_destroy()` are gated behind `OVE_HEAP_*` macros and unavailable in zero-heap builds — calling them produces a link error.

## Zero-heap mode — `OVE_*_DEFINE_STATIC()`

`OVE_*_DEFINE_STATIC` constructors initialize the queue, mutex, timer, producer and consumer before `ove_main`. For graphics, `OVE_THREAD_DEFINE` reserves storage and `ove_main` calls `OVE_THREAD_INIT_DEFINED` after UI setup.

```c
OVE_QUEUE_DEFINE_STATIC(counter_queue, sizeof(uint32_t), 8);
OVE_MUTEX_DEFINE_STATIC(value_mutex);
OVE_THREAD_DEFINE_STATIC(producer_thread_handle, 4096, producer_thread, NULL,
                         OVE_PRIO_NORMAL, "producer");
```

`OVE_*_DEFINE_STATIC()` always expands to the static-storage form regardless of build mode, so the same source also compiles cleanly in heap mode. Size parameters must be compile-time constants.

For **arrays, loops, or struct-embedded objects**, use `_init()` / `_deinit()` with caller-supplied storage. Both modes support that path.

## Producer thread

```c
static void producer_thread(void *arg)
{
    uint32_t count = 0;
    OVE_LOG_INF("Producer started");

    while (1) {
        ++count;
        int ret = ove_queue_send(counter_queue, &count, OVE_MS(1000));
        if (ret != OVE_OK) {
            OVE_LOG_WRN("Producer: queue full, dropped %u", count);
        }
        ove_thread_sleep_ms(500);
    }
}
```

`ove_queue_send` blocks for up to 1000 ms if the queue (8 slots) is full. A warning is logged and the value is dropped when the timeout expires.

## Consumer thread

```c
static void consumer_thread(void *arg)
{
    uint32_t val = 0;

    while (1) {
        int ret = ove_queue_receive(counter_queue, &val, OVE_WAIT_FOREVER);
        if (ret == OVE_OK) {
            ove_mutex_lock(value_mutex, OVE_WAIT_FOREVER);
            last_value = val;
            ove_mutex_unlock(value_mutex);

            if (val % 5 == 0) {
                OVE_LOG_INF("Consumer: count = %u", val);
            }
        }
    }
}
```

The consumer blocks indefinitely on `ove_queue_receive`. The mutex protects `last_value` while the consumer stores a new count.

## UI refresh

The periodic timer requests a refresh every 200 ms. Its callback must never block.

```c
#include <stdatomic.h>
#include <stdbool.h>

_Static_assert(ATOMIC_BOOL_LOCK_FREE == 2, "UI timer requires a lock-free flag");
static atomic_bool ui_pending;

static void ui_timer_cb(ove_timer_t timer, void *user_data)
{
    (void)timer;
    (void)user_data;
    atomic_store_explicit(&ui_pending, true, memory_order_relaxed);
}
```

Once per frame the graphics thread calls
`atomic_exchange_explicit(&ui_pending, false, memory_order_relaxed)`.
Multiple requests before the exchange produce one update. A request arriving
after the exchange remains pending for the next frame.

Relaxed ordering suffices because the flag carries only a refresh request.
The graphics thread copies `last_value` under `value_mutex`, releases the
mutex and takes the LVGL lock. It advances the tick,
updates the label and bar if requested, and runs the handler every frame.

Heap mode formats the count in a local buffer before taking the LVGL lock.
In zero-heap mode LVGL borrows the static `count_buf` through
`lv_label_set_text_static()`, so graphics rewrites it under the LVGL lock.

## Entry point

After creating the queue and mutex, the heap example calls `ove_lvgl_init()`.
If initialization fails, it destroys the mutex and queue and returns.
On success it builds the UI under the LVGL lock, releases the lock and
creates the graphics, producer and consumer threads in that order. It then
creates the UI timer.

Both modes start the timer after creating the workers and call `ove_run()`.

If checked timer destruction fails during heap cleanup, the timer can still
set the static flag. Once the workers have stopped, the app can safely
destroy the value mutex and queue. Zero-heap workers run indefinitely, so
the static objects stay live even if `ove_run()` returns.

## Key APIs demonstrated

| API | Purpose |
|-----|---------|
| `ove_queue_create` / `ove_queue_destroy` | Create/destroy a fixed-size FIFO queue |
| `ove_queue_send` / `ove_queue_receive` | Inter-thread data transfer |
| `ove_mutex_create` / `ove_mutex_destroy` | Create/destroy a mutex |
| `ove_mutex_lock` / `ove_mutex_unlock` | Shared state protection |
| `ove_timer_create` / `ove_timer_start` | Create and arm a periodic timer |
| `ove_thread_create` / `ove_thread_sleep_ms` | Thread lifecycle |
| `OVE_LOG_INF` / `OVE_LOG_WRN` | Compile-time filtered logging |
| `ove_lvgl_lock` / `ove_lvgl_unlock` | Safe multi-threaded LVGL access |
| `ove_run` | Complete application startup and apply the heap policy |

## How to build

```bash
make qemu.freertos.example_c # or web.freertos.example_c
make configure && make download && make && make run
```
