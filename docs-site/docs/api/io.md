# Hardware I/O

The oveRTOS hardware I/O layer provides portable abstractions for GPIO pins, on-board LEDs, board identity, and the system watchdog timer. Each subsystem is independently enabled via Kconfig and degrades gracefully to no-op stubs when disabled.

## GPIO

The GPIO subsystem (`ove/gpio.h`) provides pin configuration, digital read/write, and edge-triggered interrupt registration.

### Pin Modes

| Mode | Enum Value | Description |
|------|------------|-------------|
| `OVE_GPIO_MODE_INPUT` | `0` | High-impedance digital input |
| `OVE_GPIO_MODE_OUTPUT_PP` | `1` | Push-pull digital output |
| `OVE_GPIO_MODE_OUTPUT_OD` | `2` | Open-drain digital output |

### IRQ Trigger Modes

| Mode | Value | Description |
|------|-------|-------------|
| `OVE_GPIO_IRQ_RISING` | `0x01` | Trigger on rising edge only |
| `OVE_GPIO_IRQ_FALLING` | `0x02` | Trigger on falling edge only |
| `OVE_GPIO_IRQ_BOTH` | `0x03` | Trigger on both edges |

### GPIO API

| Function | Signature | Description |
|----------|-----------|-------------|
| `ove_gpio_configure` | `(port, pin, mode) → int` | Configure the direction and drive mode of a pin |
| `ove_gpio_set` | `(port, pin, value) → int` | Set the output level of a configured output pin |
| `ove_gpio_get` | `(port, pin) → int` | Read the current logical level (returns 0 or 1, or negative on error) |
| `ove_gpio_irq_register` | `(port, pin, mode, callback, user_data) → int` | Register a non-NULL interrupt callback; does not enable the interrupt. A pin has one owner: a second registration returns `OVE_ERR_ALREADY_EXISTS`. On most STM32 parts (the STM32F7 among them) pin N of every port shares one EXTI line, so it goes to one port at a time and the others get `OVE_ERR_BUSY` |
| `ove_gpio_irq_enable` | `(port, pin) → int` | Enable a previously registered GPIO interrupt |
| `ove_gpio_irq_disable` | `(port, pin) → int` | Disable an interrupt without unregistering the callback |
| `ove_gpio_irq_unregister` | `(port, pin) → int` | Disable the interrupt and release the line so it can be registered again |

The interrupt callback type is:

```c
typedef void (*ove_gpio_irq_cb)(unsigned int port, unsigned int pin,
                                void *user_data);
```

Callbacks run in interrupt context, from the GPIO interrupt handler, on every engine (the host test backend calls them from the thread that injects the edge). Keep handlers short and non-blocking, using only `_from_isr` APIs.

Manage registrations from thread context. Concurrent GPIO IRQ operations can
return `OVE_ERR_BUSY` even for different pins. Delivery can start before enable
returns, even on error. Disable and unregister return `OVE_ERR_BUSY` when a
callback is in flight. Retry after it returns. Successful disable stops delivery
until re-enabled. Keep callback data alive until unregister succeeds.

### Rust async input

Call `AsyncInput::arm` from thread context. Only wait for events after it
succeeds. Use one waiter with an ISR-safe waker. A fresh registration clears
old events before enabling delivery, so an edge during enable is preserved.
Even a failed attempt can wake a previously registered waker.

If enable fails, `arm` tries to unregister before returning. Successful
rollback returns the enable error and permits another attempt. Failed
rollback returns the cleanup error and retains the registration. `Error::Busy`
can also mean contention before registration. Coordinate all users of the
pin before calling `gpio::irq_unregister(input.pin())` to retry cleanup.
The call acts on the current owner. A duplicate arm leaves that owner intact.

### Example: Button Interrupt Handler

```c
#include "ove/ove.h"

static void button_cb(unsigned int port, unsigned int pin, void *user_data)
{
    (void)user_data;
    /* Button on port 0, pin 13 (active-low, falling edge) */
    OVE_LOG_INF("Button pressed: port=%u pin=%u", port, pin);
}

void setup_button(void)
{
    /* Configure pin as input */
    if (ove_gpio_configure(0, 13, OVE_GPIO_MODE_INPUT) != OVE_OK)
        return;

    /* Register falling-edge interrupt */
    if (ove_gpio_irq_register(0, 13, OVE_GPIO_IRQ_FALLING, button_cb, NULL) != OVE_OK)
        return;

    /* Arm the interrupt */
    ove_gpio_irq_enable(0, 13);
}
```

---

## LED

The LED subsystem (`ove/led.h`) provides simple control of board LEDs described by the active board descriptor. LED indices are 0-based. Active-low polarity is handled transparently; callers always pass a logical level.

### LED API

| Function | Signature | Description |
|----------|-----------|-------------|
| `ove_led_set` | `(led, on) → void` | Turn an LED on (`on != 0`) or off (`on == 0`) |
| `ove_led_toggle` | `(led) → void` | Toggle the current state of an LED |
| `ove_led_count` | `(void) → unsigned int` | Return the number of LEDs available on the current board |

---

## Board

The board subsystem (`ove/board.h`) exposes hardware identity information and a single initialisation entry point. It must be called before any other oveRTOS API.

### Board API

| Function | Signature | Description |
|----------|-----------|-------------|
| `ove_board_init` | `(void) → int` | Configure system clocks, enable peripherals, and perform board-specific low-level setup |
| `ove_board_name` | `(void) → const char *` | Return a human-readable board name string (e.g. `"STM32F746G-Discovery"`) |
| `ove_board_desc` | `(void) → const struct ove_board_desc *` | Return a pointer to the board descriptor, or NULL if none is registered |

The board descriptor structure:

<!-- ove:body -->
```c
struct ove_board_desc {
    const char             *name;               /* human-readable board name  */
    const char             *mcu_family;         /* MCU family, e.g. "STM32F7" */
    const char             *mcu;                /* specific part number        */
    unsigned int            gpio_port_count;    /* number of GPIO ports        */
    unsigned int            gpio_pins_per_port; /* pins per port               */
    unsigned int            led_count;          /* number of on-board LEDs     */
    const struct ove_led_desc *leds;            /* array of LED descriptors    */
};
```

---

## Watchdog

Use `ove/watchdog.h` to arm and feed a hardware or software watchdog.
If the countdown expires, the backend can reset the system.

### Watchdog Lifecycle

Select `OVE_WATCHDOG_0` explicitly in both heap modes. The driver uses
internal storage. A competing take returns `OVE_ERR_BUSY` during setup,
use and cleanup. Failed setup releases the claim. Serialize all access
to the handle and release it exactly once when finished.

On STM32F746 with FreeRTOS or NuttX, the IWDG accepts 1 to 32,768 ms.
Setup rejects other timeouts with `OVE_ERR_INVALID_PARAM`. The driver
rounds up to whole counts at the nominal 32 kHz LSI frequency. Clock
tolerance can make the actual period shorter or longer. Schedule feeds
with enough margin for the fastest clock.

```mermaid
stateDiagram-v2
    [*] --> READY: take() succeeds
    READY --> RUNNING: start() succeeds
    RUNNING --> RUNNING: feed() resets countdown
    RUNNING --> STOPPED: stop() succeeds
    STOPPED --> [*]: release()
    READY --> [*]: release()
```

**Releasing the handle can leave the watchdog armed.** To disarm it, call
`ove_watchdog_stop()` and check for `OVE_OK` before cleanup. If starting or
stopping fails, keep the handle and continue feeding because the watchdog
may be running.
For example, `ove_watchdog_stop()` returns `OVE_ERR_NOT_SUPPORTED` for the
STM32 IWDG on FreeRTOS and the STM32F746 Discovery IWDG on NuttX.

Stopping retains ownership. Release invalidates all copies of the handle.
The driver may still reject a new configuration or a restart. The Zephyr
backend installs a timeout during setup and leaves it installed on release.

### Watchdog API

| Function | Signature | Description |
|----------|-----------|-------------|
| `ove_watchdog_take` | `(wdt, id, timeout_ms) → int` | Claim a device with a nonzero timeout |
| `ove_watchdog_release` | `(wdt) → void` | Release the claim after cleanup |
| `ove_watchdog_start` | `(wdt) → int` | Arm the watchdog; begin countdown |
| `ove_watchdog_stop` | `(wdt) → int` | Disarm the watchdog if supported |
| `ove_watchdog_feed` | `(wdt) → int` | Call periodically to restart the countdown |

### Example: Feeding the Watchdog from a Heartbeat Thread

```c
#include "ove/ove.h"

#define WDT_TIMEOUT_MS 5000

static void heartbeat_thread(void *arg)
{
    (void)arg;

    ove_watchdog_t wdt;
    if (ove_watchdog_take(&wdt, OVE_WATCHDOG_0, WDT_TIMEOUT_MS) != OVE_OK) {
        OVE_LOG_ERR("Watchdog acquisition failed");
        return;
    }

    if (ove_watchdog_start(wdt) != OVE_OK)
        OVE_LOG_ERR("Watchdog start failed, device may be armed");

    for (;;) {
        /* Feed every 2 seconds — well within the 5-second window */
        ove_thread_sleep_ms(2000);
        if (ove_watchdog_feed(wdt) != OVE_OK)
            OVE_LOG_ERR("Watchdog feed failed");
    }
}
```

---

## Kconfig Options

| Option | Default | Description |
|--------|---------|-------------|
| `CONFIG_OVE_GPIO` | `n` | Enable GPIO pin control and interrupt support |
| `CONFIG_OVE_LED` | `n` | Enable on-board LED control |
| `CONFIG_OVE_BOARD` | `y` | Enable board initialisation and identity APIs |
| `CONFIG_OVE_WATCHDOG` | `n` | Enable watchdog timer support |

## Headers

| Header | Contents |
|--------|----------|
| `ove/gpio.h` | Pin mode enum, IRQ mode enum, IRQ callback typedef, all GPIO functions |
| `ove/led.h` | LED set, toggle, and count |
| `ove/board.h` | Board init, name, and descriptor pointer |
| `ove/board_types.h` | `ove_board_desc` and `ove_led_desc` struct definitions |
| `ove/watchdog.h` | Watchdog device selector and all watchdog functions |
