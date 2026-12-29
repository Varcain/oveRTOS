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

Callbacks run in interrupt context, from the GPIO interrupt handler, on every engine (the host test backend calls them from the thread that injects the edge). Keep handlers short and non-blocking, using only `_from_isr` APIs. Once `ove_gpio_irq_disable()` or `ove_gpio_irq_unregister()` has returned in thread context, no new call starts, and on a single core none is still running; nothing is guaranteed if they are called from an interrupt of higher priority than the GPIO one.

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

```mermaid
stateDiagram-v2
    [*] --> READY: create() / init()
    READY --> RUNNING: start() succeeds
    RUNNING --> RUNNING: feed() resets countdown
    RUNNING --> STOPPED: stop() succeeds
    STOPPED --> [*]: destroy() / deinit()
    READY --> [*]: destroy() / deinit()
```

**Releasing the handle can leave the watchdog armed.** To disarm it, call
`ove_watchdog_stop()` and check for `OVE_OK` before cleanup. If stopping fails,
keep the handle and continue feeding the running watchdog to avoid a reset.
For example, `ove_watchdog_stop()` returns `OVE_ERR_NOT_SUPPORTED` for the
STM32 IWDG on FreeRTOS and the STM32F746 Discovery IWDG on NuttX.

You can reuse caller storage after `ove_watchdog_deinit()` returns. The
driver may still reject a new configuration or a restart. The Zephyr
backend installs a timeout during initialisation and makes no attempt
to remove it during deinit.

### Watchdog API

| Function | Signature | Description |
|----------|-----------|-------------|
| `ove_watchdog_init` | `(wdt, storage, timeout_ms) → int` | Initialise using caller-supplied static storage |
| `ove_watchdog_deinit` | `(wdt) → void` | Release the handle so the caller can reuse its storage |
| `ove_watchdog_create` | `(wdt, timeout_ms) → int` | Allocate and initialise a handle in heap mode |
| `ove_watchdog_destroy` | `(wdt) → void` | Free a heap-allocated handle |
| `ove_watchdog_start` | `(wdt) → int` | Arm the watchdog; begin countdown |
| `ove_watchdog_stop` | `(wdt) → int` | Disarm the watchdog if supported |
| `ove_watchdog_feed` | `(wdt) → int` | Reset the countdown to `timeout_ms`; must be called periodically |

### Example: Feeding the Watchdog from a Heartbeat Thread

```c
#include "ove/ove.h"

#define WDT_TIMEOUT_MS 5000

static ove_watchdog_t wdt;

static void heartbeat_thread(void *arg)
{
    (void)arg;

    /* Create watchdog with a 5-second timeout */
    if (ove_watchdog_create(&wdt, WDT_TIMEOUT_MS) != OVE_OK) {
        OVE_LOG_ERR("Watchdog create failed");
        return;
    }

    if (ove_watchdog_start(wdt) != OVE_OK)
        return;
    OVE_LOG_INF("Watchdog armed (%d ms)", WDT_TIMEOUT_MS);

    for (;;) {
        /* Feed every 2 seconds — well within the 5-second window */
        ove_thread_sleep_ms(2000);
        ove_watchdog_feed(wdt);
        OVE_LOG_DBG("Watchdog fed");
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
| `ove/watchdog.h` | Watchdog storage type, all watchdog functions |
