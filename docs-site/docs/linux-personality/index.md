# Linux Personality

Run unmodified Linux/POSIX userspace software — BusyBox, uClibc-ng, `vi`/`less`,
`ps`/`top`, pthreads — as **processes** on top of FreeRTOS, NuttX, or Zephyr, on
an **MMU-less Cortex-M**. A real Buildroot uClinux boots to `init → login →
shell` over the serial console; the *same* rootfs runs on all three engines.

!!! note "Status"
    Functional on QEMU (mps2-an500 / an521) and on real **STM32F746G-DISCOVERY**
    hardware, across all three RTOS engines. Programs run **unprivileged in
    per-program MPU regions**; a stray access is contained (killed like SIGSEGV,
    the shell survives).

## Architecture

The "kernel" is the RTOS plus a thin **Linux syscall personality**. Guest
programs are **FDPIC** dynamic executables (uClibc-ng) whose read-only text is
executed in place (XIP) from a rootfs CPIO backed by internal flash, emulator
PSRAM, or external QSPI NOR, depending on the board.

```mermaid
flowchart LR
  P["FDPIC guest process<br/>(BusyBox, /bin/sh, vi…)"] -->|"SVC (Linux syscall)"| S
  subgraph K["Linux personality (the kernel)"]
    S["syscall dispatch<br/>open/read/write/execve<br/>vfork/wait4/pipe/clock_gettime…"]
    R["run loop + coordinator<br/>schedules processes,<br/>park/wake, signals"]
    V["VFS<br/>RO CPIO + /tmp + /data"]
    S --- R
    S --- V
  end
  S --> RTOS["RTOS kernel<br/>FreeRTOS / NuttX / Zephyr"]
```

- **Processes** are RTOS threads placed in fixed, MPU-isolated regions (a small
  pool of `NREG` slots). The single-source run loop + coordinator
  (`lxp`'s `src/lxp_run.c`, fetched into `dl/lxp`) schedules them: `vfork`/`exec` co-run,
  `wait4`/pipe reads block via park/wake, signals deliver at syscall boundaries.
- **Isolation** — programs run unprivileged with a per-program MPU region set
  (Zephyr K_USER domains; FreeRTOS `ARM_CM4_MPU` restricted tasks; NuttX raw MPU
  regions). A fault traps to a containment handler → the process is killed, the
  kernel and other processes are untouched.
- **Filesystem** — a read-only Buildroot rootfs (BusyBox + coreutils + editors)
  supplied as a CPIO blob, a bounded volatile `/tmp`, and an optional
  host-backed `/data` mount (microSD/FAT on STM32). `/proc`, `/dev/null`, and
  `/dev/console` are synthesised. `/data` is a separate subtree, not an overlay
  on the immutable system root.
- **No MMU** — NOMMU FDPIC only (bFLT retired); `vfork` (no copy-on-write `fork`);
  shared-library text is XIP from the board's rootfs backing store.

## Use it

```bash
# QEMU (an500 = FreeRTOS/NuttX/Zephyr, an521 = Zephyr)
ove defconfig-fragments qemu.freertos.linux_interop
ove all
ove run                       # boots uClinux → `overtos login:` → root → /root #

# real hardware (STM32F746G-DISCOVERY via ST-Link)
ove defconfig-fragments stm32f746g-discovery.freertos.linux_interop
ove all
boards/stm32f746g-discovery/freertos/flash-qspi.sh \
    output/stm32f746g-discovery/freertos/linux_interop/build/rootfs.cpio
ove flash
#   console: /dev/ttyACM0 @ 115200
```

On the an500, `make run` serves the dashboard and shows `/dev/fb0` on its LCD.
Without a DMA2D accelerator, the personality copies each LVGL flush rectangle with the
CPU in one call instead of one write per scanline.
The **Terminal** panel shows the guest serial session and sends typed keys to the UART.
The **Log** panel shows other output and dashboard events.
The dashboard shows CPU usage and RTOS heap usage. The **Threads** panel
lists RTOS tasks, including Linux guest slots named `lnxN`. The **Perf**
workspace shows trace swimlanes and, on FreeRTOS, sampling profiles, with guest
code grouped as `[Linux guest]`.
The **Debug** panel browses firmware source. On FreeRTOS and NuttX, QEMU's GDB server stays
available for [debugging Linux programs with `ove-fdpic-gdb`](debugging.md).
Once a frame is visible, LCD clicks and drags feed `/dev/input/event0`.
Use `make run HEADLESS=1` for a terminal-only console.

Swap `freertos` for `nuttx` or `zephyr` — the same demo runs on each. Try
`uname -a`, `ls -l /` and `ps` at the shell. With two free ordinary guest
slots, try `seq 5 | wc -l`. Check for a count of `5` and no launch errors
even if the [pipeline returns 0](capabilities.md#limitations). Run
`poweroff` to finish.

Try it in the browser:
[FreeRTOS dashboard](demo:freertos/linux_interop){:target="_blank"} ·
[NuttX dashboard](demo:nuttx/linux_interop){:target="_blank"} ·
[Zephyr dashboard](demo:zephyr/linux_interop){:target="_blank"}. Log in as `root`,
password `root`.

The an500 browser dashboards also show Terminal, Log, Threads, CPU, RTOS
heap, and trace swimlanes, show `/dev/fb0` on the LCD and send pointer input
to `/dev/input/event0`. The browser has no profiler or debugger. The Zephyr
an521 bundle opens a guest console terminal. All three demos use the full
`linux_interop` profile.
Besides the shell, the rootfs has `micropython` (with `sqlite3`) and `lua`
(with SQLite, LuaSocket, cjson and lfs); on the dashboard,
`lvmusic >/dev/null &` draws an LVGL demo on the LCD.

```bash
make web.freertos.linux_interop                 # an500, FreeRTOS dashboard
make web.nuttx.linux_interop                    # an500, NuttX dashboard
make web.zephyr.linux_interop                   # an500, Zephyr dashboard
make web-an521.zephyr.linux_interop             # an521, Zephyr terminal
make && make run                                # http://127.0.0.1:8080, or the next free port
```

The bundle carries the rootfs and needs nothing else to run, so `serve/` can be
put on a static host. Set `OVE_LINUX_ROOTFS=<rootfs.cpio>` to bundle another
image than the Buildroot output. See
[Board Configurations](../build-system/boards.md).

The guest userspace comes from the pinned Buildroot fork (`manifest.yaml`
`tools.buildroot`), which `ove build` builds on first use (about 10 GB per
profile; two profiles built in parallel took about 28 minutes);
`OVE_LINUX_ROOTFS=<rootfs.cpio>` makes a build use a rootfs built elsewhere
instead. See [Configure](../getting-started/configure.md) for
the Buildroot layers and `make buildroot-menuconfig`. Add your own guest
programs as FDPIC binaries under the fork's `board/overtos/progs/` (see
`post-build.sh`), as the test programs (`dbgdemo`, `lbench`) are, never in the
shared read-only `dl/buildroot` checkout; `ove buildroot --modify` gives an
editable copy of the fork to work in, and `ove buildroot --finish` pins its
committed HEAD (see Configure).

### C++ guest programs

Both guest ABIs have a C++ compiler, and every rootfs ships
`libstdc++.so.6`. The base profile is `overtos_fdpic` for soft-float or
`overtos_fdpic_hardfloat` for hard-float. Board and app names follow
the base name when they add Buildroot lines, as in
`overtos_fdpic-linux_qt` (see
[Configure](../getting-started/configure.md#how-fragment-composition-works)).

On STM32F746 FreeRTOS, `linux_interop` includes `qtmusic` by default with
hard-float guests, a QSPI rootfs and a framebuffer. Use
`overtos_fdpic_hardfloat-linux_interop` for `<profile>` with Qt. To opt out
or enable Qt in an older saved configuration, toggle **Include the Qt music
player in linux_interop** in `ove menuconfig`, rebuild and flash both images.

The compiler is in the Buildroot output at
`output/buildroot/<profile>/host/bin/arm-buildroot-uclinuxfdpiceabi-g++`
(`output/buildroot-dev/` in dev mode; a customised workspace has its own
output under `<workspace>/build/`).

```bash
arm-buildroot-uclinuxfdpiceabi-g++ -mfdpic -O2 -pthread hello.cc -o hello
```

Exceptions, `std::thread` and static constructors work as on Linux. The
hard-float Qt profile enables wide-character support. The standard
`overtos_fdpic_hardfloat` profile omits it, so the wide streams
(`std::wcout`, `std::wstringstream`) and `std::to_wstring` are missing
there.

## More

- [Capabilities & limitations](capabilities.md) — what runs, and the current simplifications.
- [Debugging](debugging.md) — turnkey source-level GDB of FDPIC guest programs.
- [Benchmarks](benchmarks.md) — the personality tax (process vs native thread) on silicon.

LXP owns the port boundary (pinned in `manifest.yaml` under `libraries.lxp`;
use `ove lxp --modify` / `--finish` for local development). See
`docs/port-ownership.md` and `scripts/check-decoupled.sh` in the LXP repository
(`dl/lxp/` or `output/dev/lxp/`), which runs in LXP CI.
