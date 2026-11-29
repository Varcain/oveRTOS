# Simulation Framework

The simulation framework provides virtual peripheral emulation for the QEMU MPS2-AN500 board. It replaces bare-stub HAL implementations with plugin-aware versions that support virtual peripherals, sensor injection, and a browser-based web dashboard for real-time visualisation of display, audio, LEDs, GPIO, and console output.

The an500 board selects `CONFIG_OVE_SIM` for non-Linux builds, FreeRTOS Linux
builds, and native NuttX Linux builds. The FreeRTOS Linux dashboard shows Terminal,
Log, Threads, CPU usage, RTOS heap, and trace swimlanes in native QEMU and browser
bundles. Native QEMU also shows profiling samples. The native NuttX Linux dashboard
shows the same panels without profiling samples. The LCD and pointer input need an app profile
with `/dev/fb0` and `/dev/input/event0`, which the minimal one lacks. Linux browser
bundles omit the profiler and debugger.
NuttX an500 and Zephyr Linux bundles open a guest console terminal.

## Architecture

```mermaid
flowchart LR
    subgraph Firmware
        APP["Application Code"]
        HAL["Sim HAL Layer"]
        PLUG["Plugin Registry"]
    end

    subgraph Transport
        TR["Transport Layer"]
    end

    subgraph Dashboard["Browser Dashboard"]
        DISP["Display Canvas"]
        AUDIO["Audio Panel"]
        GPIO_P["Board parts (LEDs, UART, ...)"]
        TERM["Terminal"]
        LOG["Log"]
    end

    APP --> HAL --> PLUG --> TR
    TR --> DISP & AUDIO & GPIO_P & TERM & LOG

    style APP fill:#5c6bc0,stroke:#3949ab,color:#fff
    style HAL fill:#1e88e5,stroke:#1565c0,color:#fff
    style PLUG fill:#43a047,stroke:#2e7d32,color:#fff
    style TR fill:#f57c00,stroke:#e65100,color:#fff
    style DISP fill:#546e7a,stroke:#37474f,color:#fff
    style AUDIO fill:#546e7a,stroke:#37474f,color:#fff
    style GPIO_P fill:#546e7a,stroke:#37474f,color:#fff
    style TERM fill:#546e7a,stroke:#37474f,color:#fff
    style LOG fill:#546e7a,stroke:#37474f,color:#fff
```

When `CONFIG_OVE_SIM` is enabled, the sim HAL layer intercepts calls to display, audio, GPIO, and other peripherals. Each peripheral is backed by a **plugin** that processes data and emits events through a **transport** to the browser dashboard.

## Plugin System

Plugins implement virtual peripherals using a vtable interface (`struct ove_sim_plugin_ops`):

| Callback | Required | Description |
|----------|----------|-------------|
| `init` | Yes | Initialise the plugin instance |
| `handle_cmd` | No | Process a command from the dashboard |

Up to 32 plugins can be registered concurrently (`OVE_SIM_MAX_PLUGINS`).

### Registering a Plugin

```c
#include "ove/sim/ove_sim_plugin.h"

static int my_sensor_init(void *ctx, const void *config, size_t config_len)
{
    /* initialise virtual sensor state */
    return 0;
}

static int my_sensor_cmd(void *ctx, const struct ove_sim_cmd *cmd)
{
    /* handle value injection from dashboard */
    return 0;
}

static const struct ove_sim_plugin_ops my_sensor_ops = {
    .init       = my_sensor_init,
    .handle_cmd = my_sensor_cmd,
};

/* At startup: */
int id = ove_sim_plugin_register(&my_sensor_ops, &my_ctx, NULL, 0);
```

## Transport Layers

The transport layer abstracts the communication channel between firmware and the dashboard. It speaks one protocol over files under `/dev/shm`: `ove-sim` (plugin events and commands), `ove-fb` (framebuffer), `ove-audio` (PCM rings) and `ove-input` (pointer state).

| Transport | Source | Used by | Mechanism |
|-----------|--------|---------|-----------|
| Shared memory, guest | `sim/src/ove_sim_transport_shm_guest.c` | QEMU boards | The guest reads and writes the same files through ARM semihosting file I/O; `qemu-run.sh` creates them before the firmware starts |

On the other end, the bridge process (`config/scripts/ove-dashboard-bridge.py`) maps the files and serves the dashboard over HTTP and WebSocket.

The transport implements `struct ove_sim_transport_ops`, so plugin code is transport-agnostic. In the browser the page itself plays the bridge's part (`sim/dashboard/qemu-wasm.js`), reading the same files from Emscripten's in-memory filesystem.

Browser dashboard bundles use the guest transport. The firmware's semihosting files live in the emulator's in-memory filesystem, and `sim/dashboard/qemu-wasm.js` feeds the frames to the dashboard.

### Transport Operations

| Operation | Direction | Description |
|-----------|-----------|-------------|
| `send_event` | Firmware → Dashboard | Push a plugin event |
| `recv_cmd` | Dashboard → Firmware | Receive a command. The interface takes a timeout, which the polling guest transport ignores. |
| `flush_display` | Firmware → Dashboard | Send framebuffer pixel data (XRGB8888) |
| `push_audio` | Firmware → Dashboard | Send PCM audio samples for playback |
| `pull_audio` | Dashboard → Firmware | Receive PCM audio samples (microphone / file injection) |

## Web Dashboard

The browser-based dashboard (`sim/dashboard/`) is built around a drawing of the simulated board, with every other tool in an inspector beside it.

The dashboard's CPU figures show the load over the last snapshot interval (about 0.5 s).
Tracked ove threads use their own timers and kernel threads such as `IDLE` use kernel counters, so the percentages can add up to more or less than 100%.
Under the NuttX CPU-load fallback, kernel thread figures are based on NuttX's decaying load average.

- **Board**: the LCD shows the live LVGL framebuffer or the Linux personality's `/dev/fb0`. Once a frame is visible, clicks and drags send touch input to LVGL or to `/dev/input/event0` on FreeRTOS and native NuttX an500 Linux personality builds with evdev enabled. The board's parts are drawn from `boards/<board>/board.yaml`: the MCU with its CPU load, RAM with heap usage, the console UART with TX/RX activity, the debug port, the audio codec, user LEDs, and the status LEDs. Clicking a part opens its tool. The **Reset** switch resets the board (needs the debugger). The display scales to the largest whole-number size that fits (**Auto**), or **Fit**, **1×** or **2×**.
- **Glance strip**: CPU, heap, threads and log warnings at a glance, under the board.
- **Inspector** has one pane or two stacked panes. **Terminal** shows the serial session and sends typed keys to the console UART. When you open the native dashboard later, the Terminal shows up to the last 64 KB of serial output. The `clear` command also clears the Terminal's scrollback. **Log** shows other output, dashboard events, and copies of firmware `[D]`/`[I]`/`[W]`/`[E]` lines from the serial console, with search and level filters. The other panels are Threads, Trace, Profiler, Debug and Audio. A tool the build does not enable says which Kconfig option turns it on.
- **Status bar**: run state, simulated time, run control (pause / continue / step / reset), the selected thread, and warning/error counts.

In native runs without a dashboard debugger, the **Debug** panel only browses source, and FreeRTOS and NuttX an500 Linux runs leave QEMU's GDB server available for `ove-fdpic-gdb`.

The default **Run** workspace shows Terminal above Log, **Debug** shows Debug above Terminal, and **Perf** shows Trace above Profiler. Halting the target switches to Debug and resuming switches back. Pane choices and sizes are kept per build. Selecting a thread (in Threads, or a Trace lane label) highlights it in Trace and filters the Profiler to it.

| Key | Action |
|-----|--------|
| `Ctrl+K` | Command palette |
| `1` `2` `3` | Run / Debug / Perf workspace |
| `F` | Board only |
| `` ` `` | Focus Terminal |
| `/` | Filter the Log |
| `Esc` | Clear the thread selection |
| `F6` `F10` `F11` `Shift+F11` | Pause / step over / step into / step out |
| `F5` | Continue (while the Debug panel is shown) |

With the Terminal focused, keys including `Tab`, `Esc`, and `Ctrl+K` go to
the guest and `F5`, `F6`, `F10`, and `F11` remain debugger shortcuts, so
click outside the Terminal to use the other dashboard shortcuts.

The board drawing and the tools on offer come from `manifest.json`, built from `board.yaml` and the build's `.config` by `config/scripts/ove_manifest.py`. The local bridge serves it; a `web` bundle ships it next to `index.html`.

The dashboard is served automatically for QEMU builds with `CONFIG_OVE_SIM_DASHBOARD=y`.
Use `make run HEADLESS=1` for a terminal-only run.

```bash
make run   # serves the dashboard on http://localhost:8081 (OVE_DASHBOARD_PORT=<n> for another port)
```

## Sim HAL Modules

The `sim/hal/` directory contains HAL implementations that bridge oveRTOS subsystems to the plugin framework:

| File | Subsystem |
|------|-----------|
| `sim_display.c` | LVGL display flush → display plugin |
| `sim_audio.c` | Audio graph device nodes → audio plugin |
| `sim_lvgl.c` | LVGL tick and input driver |
| `sim_board.c` | Board init and plugin registration |
| `sim_debug.c` | Thread and memory snapshots for the dashboard |
| `sim_trace.c` | Thread-state trace stream |
| `sim_profiler.c` | Sampling-profiler batches |

## Trace and Profiler

Two optional plugins stream runtime behaviour into the dashboard:

| Panel | Kconfig | Shows |
|-------|---------|-------|
| Trace | `CONFIG_OVE_TRACE_STREAM`, `CONFIG_OVE_TRACE_MARKERS` | Thread-state swimlanes, sync-primitive markers, dropped/gap intervals |
| Profiler | `CONFIG_OVE_PROFILER` | Flat top-N and flame graph of sampled PCs |

Both are drained by the consolidated sim-debug pump and forwarded by the bridge; the dashboard does not poll.

### Sampling modes

- **On-CPU (FreeRTOS, Zephyr)**: a hardware timer (CMSDK TIMER1 on the an500) or `k_timer` expiry samples the interrupted thread from ISR context. Every sample is `RUNNING`; the period is jittered by ±25% so sampling cannot phase-lock with periodic work. Zephyr's `k_timer` expiry lands on a tick boundary, so when the mean period is only one or two ticks the jitter rounds away. When the sampler preempts another handler, the interrupted handler's exception frame is read from the MSP and the sample is attributed to `[ISR n]` (exception number) instead of a thread.
- **Wall-clock (NuttX)**: for each sample, a watchdog-timed high-priority work item uses `up_backtrace()` (`CONFIG_SCHED_BACKTRACE=y`) to walk up to 32 registered threads that are running, ready or blocked. Blocked and ready threads are sampled too, so the dashboard can filter to runnable states. It has no on-CPU view, so handler (ISR) time is not attributed on NuttX.
- FreeRTOS and Zephyr share the saved-`{r7, lr}` walker in `backends/common/ove_arm_backtrace.c`; NuttX uses its own unwinder.
- On FreeRTOS an500 Linux builds, samples taken in guest code appear as `[Linux guest]`. This bucket also includes service time for LXP syscalls that return directly because TIMER1 cannot preempt the syscall handler. Blocking syscall work appears under `freertos_park_entry` and the LXP coordinator.
- Sampling rate is changed from the dashboard (`SET_RATE`, payload `uint32_t` Hz) and echoed in the caps event. The ceiling is `CONFIG_OVE_PROFILER_HZ` (250 Hz by default); on Zephyr and NuttX it is further clamped to the kernel tick rate, so the effective maximum is the lower of the two.

### Wire formats

Plugin event types and command types use disjoint per-plugin bases (`ove/sim/ove_sim_plugin.h`). The bridge routes events on `event_type` alone; the profiler's runtime plugin id is learned from its events so commands can be addressed rather than broadcast.

**Trace** (`OVE_SIM_TRACE_EVT_STREAM` = 10, `..._DESCRIPTORS` = 11). Envelope:

```
u8  sub_type      0 = descriptors, 1 = stream, 2 = names
u8  version       3
u16 count
u32 dropped       records lost since the previous batch
```

Stream records are 24 bytes each in the current format (`struct ove_trace_record`): `u64 ts_us`, `u32 tid`, `u8 kind` (1 = state, 2 = mark), `u8 code` (state value, or `prim << 4 | act` for marks), `u16 reserved` (previous state for state records; 0 for marks), `u32 object` (previous state for state records, the low 32 bits of the object address for sync marks, or the id for user marks), `u32 pad` (always 0). The dashboard also decodes 16-byte v2 records. Descriptors repeat `u32 tid`, `u32 generation` (since version 2), `u8 name_len`, `char name[name_len]`. Each ove thread start gets a new generation so a thread on reused storage starts a new lane. Generation 0 is reported for kernel threads and Zephyr ove threads that have yet to run. NAMES batches travel on the descriptor event every 500 ms and repeat `u16 id`, `u8 name_len`, `char name[name_len]` in registration order.

With `CONFIG_OVE_TRACE_MARKERS` enabled, call `ove_trace_mark(id)` for a point marker or pair `ove_trace_zone_begin(id)` and `ove_trace_zone_end(id)` around a phase. These calls emit on the calling thread's lane or the interrupt lane. A single application thread can call `ove_trace_register_name(id, name)` to append a name of up to 31 bytes. The table keeps its own copy and holds 32 entries. A repeated id uses another entry, and its latest entry supplies the name. With markers disabled, the calls are inline no-ops and registration returns false. The dashboard draws zones as bars along the bottom of the lane and shows registered names in mark and zone tooltips. The C++ and Rust bindings expose the API as `ove::trace`, with a `Zone` that closes at the end of its scope.

**Profiler samples** (`OVE_SIM_PROFILER_EVT_SAMPLES` = 20). Envelope:

```
u8  version       1
u8  word_size     sizeof(uintptr_t): 4 on Cortex-M, 8 on 64-bit hosts
u16 count
u32 dropped
```

Each sample is `u64 ts_us`, `u32 tid`, `u8 depth`, `u8 state`, `u16 isr` (interrupted handler's exception number, 0 for thread-mode samples), then `depth` PCs of `word_size` bytes. **Profiler caps** (event 21) carry `u32 max_hz` (the effective maximum, i.e. `CONFIG_OVE_PROFILER_HZ` clamped to the kernel tick rate where the backend applies such a clamp), `u32 current_hz`, `u32 flags` (bit 0 = wall-clock sampling). Symbol tables and the CFG pruner are host-side: the bridge resolves PCs from the firmware ELF with `nm`/`objdump`, so firmware images carry no symbol payload.

## Kconfig Options

| Option | Type | Default | Description |
|--------|------|---------|-------------|
| `CONFIG_OVE_SIM` | bool | selected by the an500 for non-Linux, FreeRTOS Linux and native NuttX Linux builds | Enable the simulation plugin framework |
| `CONFIG_OVE_SIM_WEB` | bool | `n` | Also package the QEMU firmware for a web browser (`make web.<rtos>.<app>`; Zephyr's Linux personality also builds as `web-an521.zephyr.<app>`) |
| `CONFIG_OVE_SIM_DASHBOARD` | bool | `y` with `CONFIG_OVE_SIM` | Enable the dashboard |
| `CONFIG_OVE_THREAD_STATE_STATS` | bool | `y` with `CONFIG_OVE_SIM` | Per-thread state time tracking (prerequisite for trace and profiler) |
| `CONFIG_OVE_TRACE_STREAM` | bool | `y` with `CONFIG_OVE_SIM` and `CONFIG_OVE_THREAD_STATE_STATS` | Stream state transitions for dashboard swimlanes |
| `CONFIG_OVE_TRACE_MARKERS` | bool | `y` | Emit sync-primitive markers (adds per-operation overhead) and enable user marks and zones |
| `CONFIG_OVE_TRACE_RING_SIZE` | int | 4096 | Trace ring capacity in 24-byte records |
| `CONFIG_OVE_PROFILER` | bool | `y` on native builds with `CONFIG_OVE_SIM` and `CONFIG_OVE_THREAD_STATE_STATS` when Linux is off or the RTOS is FreeRTOS. `n` for browser bundles. | Sampling profiler |
| `CONFIG_OVE_PROFILER_HZ` | int | 250 | Mean sample rate (10–1000 Hz) |
| `CONFIG_OVE_PROFILER_MAX_DEPTH` | int | 32 | Maximum captured stack depth |
| `CONFIG_OVE_PROFILER_RING_SIZE` | int | 1024 | Profiler ring capacity in samples |

## Headers

| Header | Contents |
|--------|----------|
| `ove/sim/ove_sim_plugin.h` | Plugin vtable, registry API, event/command types |
| `ove/sim/ove_sim_transport.h` | Transport abstraction and factory functions |
| `ove/sim/ove_sim_display.h` | Display plugin configuration |
| `ove/sim/ove_sim_audio.h` | Audio plugin configuration |
| `ove/sim/ove_sim_shm.h` | Shared memory layout definitions |
| `ove/sim/ove_sim_trace.h` | Trace event types and record envelope |
| `ove/sim/ove_sim_profiler.h` | Profiler event/command types and sample envelope |
