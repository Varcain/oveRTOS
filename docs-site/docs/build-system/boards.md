# Board Configurations

oveRTOS ships with two reference board definitions, `stm32f746g-discovery` and `qemu-mps2-an500`, plus `qemu-mps2-an521`, a Cortex-M33 board that also runs Zephyr's Linux personality. Each board lives under `boards/<name>/` and supplies:

- `board.yaml` — machine-readable hardware description (clocks, memory, peripherals), plus under `rtos:` the engines the board supports and the upstream NuttX/Zephyr board each one builds. The board's Kconfig entry (`board.symbol`, `title`, `description`, optional `kconfig` attributes) and `OVE_BOARD_NAME` / `OVE_FLASH_SIZE` / `OVE_RAM_SIZE` / `OVE_MCU` are generated from it into `output/kconfig/boards/Config.in`
- A CMakeLists.txt (or equivalent) that selects the correct backend and passes hardware parameters to the build
- Board-specific source files (clock init, peripheral configuration)

The active board is selected by adding its subdirectory in the parent project's CMakeLists.

## Importing a board

Run `ove board import --rtos zephyr --name <zephyr-board>` to generate a
starter `board.yaml`, Zephyr scaffold, and flash scripts under `boards/<name>/`.
It requires the oveRTOS Python environment, CMake, Ninja, the manifest-pinned Zephyr
workspace with its west modules, and the pinned Zephyr SDK (`ove ensure-toolchain
zephyr-sdk`). The configure log and resolved devicetree are written under
`output/board-import/<sanitized-zephyr-board>/`. The chosen `zephyr,sram` is
reported as RAM, so boards that choose external SDRAM need manual correction.
NuttX uses a separate import path via `ove board import --rtos nuttx --name <nuttx-board>`.

---

## STM32F746G-DISCO (`stm32f746g-discovery`)

The ST STM32F746G-DISCO discovery kit is the primary hardware target and the reference board for FreeRTOS integration.

**Hardware summary**

| Parameter | Value |
|-----------|-------|
| MCU family | STM32F7 (Cortex-M7) |
| MCU | STM32F746xx |
| CPU frequency | 216 MHz |
| Flash | 1024 KB |
| Internal RAM | 320 KB, including the 64 KB DTCM |
| External SDRAM | 8192 KB @ 0xC0000000 |
| Display | 480 × 272 px, RGB565 |
| Audio codec | WM8994 via I2C @ 0x1A, 44100 Hz, 16-bit stereo |
| Console UART | 115200 baud, TX=PA9 / RX=PB7 |
| SD card | SDMMC1 |
| GPIO ports | 9 ports, 16 pins each |
| LEDs | 1 (port 8, pin 1, active-high) |

**Backends available**

The board directory contains subdirectories for `freertos`, `nuttx`, and `zephyr`. The FreeRTOS backend is the primary integration target and the one used in the reference examples.

Audio (`ove_audio`) is not available on NuttX: NuttX's WM8994 driver plays audio but cannot record, and the audio graph needs both, so on NuttX starting an audio graph with an I2S device returns `OVE_ERR_NOT_SUPPORTED`. FreeRTOS and Zephyr drive the codec in both directions.

**Clock tree**

HSE crystal at 25 MHz is used as the PLL source. The PLL output drives SYSCLK at 216 MHz, AHB at 216 MHz (divider 1), APB1 at 54 MHz (divider 4), and APB2 at 108 MHz (divider 2).

---

## QEMU MPS2 AN500 (`qemu-mps2-an500`)

The MPS2 AN500 model emulates a Cortex-M7 SoC on the QEMU machine. It is the primary emulation target for running oveRTOS without physical hardware.

**Hardware summary**

| Parameter | Value |
|-----------|-------|
| MCU family | ARM (emulated) |
| MCU model | CMSDK_CM7 |
| CPU frequency | 25 MHz |
| Flash | 4096 KB |
| RAM | 4096 KB |
| Display | 480 × 272 px, RGB565 (the sim dashboard carries it to the host as XRGB8888) |
| Console | CMSDK UART0 on QEMU's stdio (the Linux personality guest uses UART1) |
| GPIO ports | 8 ports, 16 pins each |
| LEDs | None |

**Backends available**

The board directory contains subdirectories for `freertos`, `nuttx`, and `zephyr`.

**Running under QEMU**

The board directory includes a `qemu-run.sh` helper that launches the correct QEMU invocation with the MPS2 machine type and memory map; the console UART is on its stdio, and the sim display, audio and input files go over semihosting.

Linux personality builds keep the rootfs and the guest programs in 24 MiB of PSRAM at 0x60000000 (0x80000000 on the AN521): a 16 MiB rootfs window, the size of the STM32F746 board's QSPI rootfs, and an 8 MiB guest pool above it. With `CONFIG_OVE_LINUX_QEMU_PSRAM_256M` (FreeRTOS only, used by the `linux_qt` app) they run on 256 MiB instead: a 128 MiB rootfs window and a 128 MiB guest-pool window, of which seven 4 MiB process pools and their program regions use about 30 MiB. Every Linux personality build on the AN500 and AN521 runs on ove's own QEMU, because the PSRAM it lays out exceeds the 16 MiB stock QEMU accepts: `ove run` builds and uses a native `qemu-system-arm` from the pinned QEMU release with the patches in `config/qemu-native/patches/` (`ove ensure-toolchain qemu-native`, about 40 seconds, into `output/tools/qemu-native/`), and `qemu-run.sh` started directly refuses a Linux build. Other apps keep the system `qemu-system-arm`. Building it needs a C compiler, Python 3.9 or later, Ninja, pkg-config and the glib-2.0 (2.66 or later) and zlib development files. Real AN500 hardware has 16 MiB.

**What the emulated machine provides**

QEMU emulates no AN500 GPIO, storage or STM32 peripherals, so the board supplies its own drivers where the RTOS backend expects that hardware:

| Module | FreeRTOS | NuttX |
|--------|----------|-------|
| Console | `freertos_console.c` over the board's UART0 driver (`qemu_serial.c`) | NuttX `/dev/console` (UART0) |
| Time | `freertos_time_systick.c` (QEMU has no DWT cycle counter) | NuttX clock |
| GPIO | `boards/qemu-mps2/qemu_gpio.c`: a RAM bank of the 8 × 16 pins in `board.yaml`; pins read back what was written, and no pin interrupt ever fires (Zephyr, and the AN521, use it too) | same |
| NVS | `backends/common/ove_nvs_ram.c`: kept in RAM until QEMU exits | same |
| Filesystem | not available: `OVE_FS` cannot be enabled, and `ove_fs_*` return `OVE_ERR_NOT_SUPPORTED` | NuttX backend |
| Watchdog | `qemu_watchdog.c`: QEMU's CMSDK APB watchdog; an unfed dog resets the machine `timeout_ms` after the last feed | same |
| Network | `qemu_net.c`: lwIP netif over the frame rings in `/dev/shm/ove-net` | `qemu_netdev.c`: `eth0` over the same rings |

FreeRTOS and NuttX do not use QEMU's LAN9118; Zephyr's Linux build drives it through Zephyr's SMSC911x driver, without a host peer. `qemu-run.sh` creates the ring file, and `config/scripts/qemu-net-bridge.py` connects it to the `tap-ove` interface that `sudo config/scripts/qemu-net-setup.sh` sets up. Without the TAP the interface still comes up, without a carrier, and network configuration succeeds.

```bash
# After building:
boards/qemu-mps2-an500/qemu-run.sh ./firmware.elf
```

The `cmake/` subdirectory contains toolchain files and CMake helpers for cross-compilation targeting this board.

**In a web browser (`web` variant)**

The `web` variant packages the firmware with QEMU compiled to WebAssembly.

```bash
make web.freertos.example_c
make
make run        # serves the bundle and opens it
```

For this example, `output/web/<rtos>/<app>/serve/` contains the sim dashboard, the firmware, and a link to the emulator. The directory is self-contained — copy it with the link dereferenced to put it on any static host. The public demos on the docs site are built this way: `make docs-demos` builds the configurations `docs-site/demos.yml` lists and adds those that start to the built site as `demos/<rtos>/<app>/`; the others get a TBD page.

- The emulator is built once, on first use, by `ove ensure-toolchain qemu-wasm` into `output/tools/qemu-wasm/`. It is the upstream QEMU release pinned in `manifest.yaml`, built with upstream's own Emscripten container recipe (so it needs Docker or Podman), plus the small patches in `config/qemu-wasm/patches/`. Each patch says why it is there; so far they keep guests that reprogram the MPU often, such as the Linux personality, from running several times slower in the browser, one optimises the final WebAssembly link that upstream leaves unoptimised, and another leaves the vCPU's interpreter path out of Asyncify (Emscripten's stack-unwinding instrumentation) and aborts to prevent corruption if a coroutine ever switches on a vCPU thread. One patch lets the emulator's main loop sleep instead of spinning while the guest is idle. On single-vCPU machines with instruction counting off, the emulator remembers where a block replayed a device access and ends future translations at that instruction. Three patches call the interpreter's translation-block lookup helper, and helpers with the signatures most common on M-profile, directly instead of through libffi's JavaScript bridge. Another does the interpreter's softmmu TLB check inline, as native code generators do, so guest loads and stores that hit ordinary RAM skip the helper. Another merges the interpreter's per-block exit check and I/O flag store into one operation and names memory-access descriptors too wide for the operation (on a single vCPU, those of every load and store) by table index. One more makes the emulator's build image fetch zlib from its GitHub release, because zlib.net keeps only the latest release at the URL QEMU's recipe uses. The last two are the native build's patches that let the AN500 and AN521 take more than 16 MiB of PSRAM. Changing a patch builds a new emulator on the next build, and the bundle's `qemu/SOURCE.txt` carries the exact source, recipe and patches.
- QEMU has no JIT for a WebAssembly host and runs its interpreter instead, several times slower than the native `qemu-system-arm`. The variant therefore builds the optimised firmware rather than the debug build plain `qemu.<rtos>.<app>` uses. Simple UIs run at interactive rates; full-screen animation does not.
- The page needs `SharedArrayBuffer`, so it must be cross-origin isolated. `serve/run.sh` sends the COOP/COEP headers; on a static host such as GitHub Pages the bundled `coi-serviceworker.js` supplies them.
- The dashboard shows the display, terminal, log, audio, thread panel and trace swimlanes and takes pointer, terminal and audio input. The browser has no profiler, debugger or network peer.

Linux personality bundles carry the rootfs image `qemu-run.sh` would load. On the an500 they open the dashboard. Zephyr on the an521 opens a guest console terminal.

```bash
make web.freertos.linux_interop       # FreeRTOS, NuttX or Zephyr, on the an500 (dashboard)
make web-an521.zephyr.linux_interop   # Zephyr, on the an521 (terminal)
```

`make docs-demos` adds the FreeRTOS, NuttX and Zephyr an500 bundles to the site as `demos/<rtos>/linux_interop/`, booting each under ove's native QEMU first and keeping those that reach the login prompt. Each demo uses the rootfs that `ove build` stages from the pinned Buildroot fork. Locally, ove builds the shared profile on first use. The docs workflow restores the shared `overtos_fdpic-linux_interop` Qt image (with `qtmusic`) from the Buildroot workflow for FreeRTOS, NuttX and Zephyr. `OVE_LINUX_ROOTFS=<rootfs.cpio>` makes them, like any Linux personality build, use that file instead.

A variant is declared under `variants:` in `board.yaml`: a name that stands in for the board in `<board>.<rtos>.<app>` and adds Kconfig lines (`CONFIG_OVE_SIM_WEB=y` here).

