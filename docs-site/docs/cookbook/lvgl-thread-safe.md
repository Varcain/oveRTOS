# Show a value on LVGL with thread-safe locking

A worker thread produces values. A periodic timer requests a refresh by setting
a lock-free flag. The graphics thread reads the latest value and updates the
widgets. Timer callbacks must never wait for a mutex or enter LVGL.

**What to enable** (in your `app.yaml`'s `defconfig:` list):

```yaml
defconfig:
  - CONFIG_OVE_CONSOLE=y
  - CONFIG_OVE_LOG=y
  - CONFIG_OVE_LVGL=y
  - CONFIG_OVE_TIMER=y
  - CONFIG_OVE_THREAD=y
  - CONFIG_OVE_SYNC=y
```

## Why two locks?

The producer and graphics thread share `latest_value` through `value_mutex`.
The graphics thread copies the value and releases that mutex before taking
the LVGL lock for widget updates and the handler.

The flag carries only a request, so relaxed atomic operations suffice.
One exchange per frame combines pending requests and leaves any later
request for the next frame.

## Code

```c
#include "ove/ove.h"
#include "ove/log.h"
#include "ove/lvgl.h"
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>

static ove_mutex_t  value_mutex;
static ove_timer_t  ui_timer;
static ove_thread_t producer;
static ove_thread_t graphics;

static uint32_t latest_value;     /* shared, protected by value_mutex */

_Static_assert(ATOMIC_BOOL_LOCK_FREE == 2, "UI timer requires a lock-free flag");
static atomic_bool ui_pending;

static lv_obj_t *value_label;
static lv_obj_t *value_bar;

/* --- Producer --- */
static void producer_fn(void *arg)
{
    (void)arg;
    uint32_t v = 0;
    while (1) {
        v++;
        if (ove_mutex_lock(value_mutex, OVE_WAIT_FOREVER) != OVE_OK)
            continue;
        latest_value = v;
        ove_mutex_unlock(value_mutex);
        ove_thread_sleep_ms(50);
    }
}

static void ui_tick(ove_timer_t t, void *arg)
{
    (void)t;
    (void)arg;
    atomic_store_explicit(&ui_pending, true, memory_order_relaxed);
}

static bool take_ui_update(uint32_t *v)
{
    if (!atomic_exchange_explicit(&ui_pending, false, memory_order_relaxed))
        return false;
    if (ove_mutex_lock(value_mutex, OVE_WAIT_FOREVER) != OVE_OK)
        return false;
    *v = latest_value;
    ove_mutex_unlock(value_mutex);
    return true;
}

/* --- Graphics thread: the only caller of the LVGL handler. --- */
static void graphics_fn(void *arg)
{
    (void)arg;
    uint64_t last_us = 0;
    ove_time_get_us(&last_us);
    while (1) {
        uint64_t now_us = 0;
        uint32_t v = 0;
        bool update = take_ui_update(&v);
        char buf[32];

        if (update)
            snprintf(buf, sizeof(buf), "Count: %u", (unsigned)v);

        ove_time_get_us(&now_us);
        ove_lvgl_lock();
        ove_lvgl_tick((uint32_t)((now_us - last_us) / 1000));
        if (update) {
            lv_label_set_text(value_label, buf);
            lv_bar_set_value(value_bar, (int32_t)(v % 101), LV_ANIM_ON);
        }
        ove_lvgl_handler();
        ove_lvgl_unlock();
        last_us = now_us;
        ove_thread_sleep_ms(33);
    }
}

static void build_ui(void)
{
    ove_lvgl_lock();
    lv_obj_t *scr = lv_screen_active();

    value_label = lv_label_create(scr);
    lv_obj_align(value_label, LV_ALIGN_TOP_MID, 0, 20);
    lv_label_set_text(value_label, "Count: 0");

    value_bar = lv_bar_create(scr);
    lv_obj_set_size(value_bar, 240, 16);
    lv_obj_align(value_bar, LV_ALIGN_CENTER, 0, 0);
    lv_bar_set_range(value_bar, 0, 100);
    ove_lvgl_unlock();
}

void ove_main(void)
{
    if (ove_mutex_create(&value_mutex) != OVE_OK)
        return;
    if (ove_lvgl_init() != OVE_OK)
        return;
    build_ui();

    if (ove_thread_create(&graphics, "graphics", graphics_fn, NULL,
                          OVE_PRIO_HIGH, 4096) != OVE_OK ||
        ove_thread_create(&producer, "producer", producer_fn, NULL,
                          OVE_PRIO_NORMAL, 4096) != OVE_OK ||
        ove_timer_create(&ui_timer, ui_tick, NULL, 200 /* ms */, 0 /* periodic */) != OVE_OK ||
        ove_timer_start(ui_timer) != OVE_OK)
        return;

    ove_run();
}
```

## Building UI from `ove_main`

The first widgets must be created before LVGL starts ticking — that's why `ove_lvgl_init()` and `build_ui()` run in `ove_main`, before the graphics thread exists. After that, every widget mutation must hold the LVGL lock.

If your app builds the UI from a worker thread (data-driven layout), lock the same way:

<!-- ove:fragment -->
```c
ove_lvgl_lock();
lv_obj_t *card = lv_obj_create(parent);
ove_lvgl_unlock();
```

## Don't sleep with the lock held

`ove_lvgl_lock()` is a regular mutex. Anything you do under it stalls the graphics thread. So:

- No `ove_thread_sleep_ms` while locked.
- No blocking I/O (network, filesystem) while locked.
- No log statements at high frequency — `OVE_LOG_INF` is fast but not free; batch them.

If your update touches many widgets, take one lock around the whole batch rather than one per widget — fewer lock toggles, more atomic visuals.

## Binding flavors

The bindings provide guards for the LVGL lock.

- **C++** `ove::lvgl::LvglGuard guard;`
- **Rust** `let _g = ove::lvgl::lock();`
- **Zig** `const g = ove.lvgl.lock(); defer g.deinit();`

All three release on scope exit.

## Where else in the tree

- [API: Synchronization](../api/sync.md) — mutex, semaphore, condvar semantics.
- [`apps/c/heap/example/src/app.c`](https://github.com/Varcain/oveRTOS/tree/main/apps/c/heap/example/src/app.c) — timer requests and graphics updates in the C heap example.
- [`apps/cpp/heap/lvgl_gallery/`](https://github.com/Varcain/oveRTOS/tree/main/apps/cpp/heap/lvgl_gallery) — comprehensive LVGL widget showcase.
