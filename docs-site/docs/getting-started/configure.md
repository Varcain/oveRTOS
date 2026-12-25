# Configure

oveRTOS uses [Kconfig](https://www.kernel.org/doc/html/latest/kbuild/kconfig-language.html) for build configuration, processed by the `ove` CLI. All configuration is stored in `.config` in the project root.

## Interactive Configuration

```bash
make menuconfig
```

This opens the Kconfig TUI. Use arrow keys to navigate, space to toggle options, and `?` to read help text. Save with `S` and exit with `Q`.

The top-level menu is organised into:

- **RTOS Selection** — choose the backend
- **Hardware Target** — choose the board
- **Toolchain** — ARM cross-compiler source and settings
- **oveRTOS Modules** — enable or disable individual API modules
- **Debug Options** — log level, debug builds, stack canaries

### Selecting the RTOS Backend

Under `RTOS Selection > RTOS backend`, choose one of:

| Option | Backend |
|---|---|
| `FreeRTOS` | FreeRTOS via STM32CubeF7 SDK |
| `Zephyr RTOS` | Zephyr Project via West |
| `Apache NuttX` | Apache NuttX RTOS |

### Enabling and Disabling Modules

Under `oveRTOS Modules`, each subsystem can be toggled independently. Two modules are always enabled (thread management and application lifecycle). The remaining modules are optional:

| Module | Config symbol | Kconfig default |
|---|---|---|
| Synchronization primitives | `OVE_SYNC` | disabled |
| Audio engine | `OVE_AUDIO` | disabled |
| Filesystem | `OVE_FS` | disabled |
| Console I/O | `OVE_CONSOLE` | disabled |
| Logging | `OVE_LOG` | disabled |
| Time and delays | `OVE_TIME` | disabled |
| Board descriptor | `OVE_BOARD` | disabled |
| GPIO | `OVE_GPIO` | disabled |
| LED control | `OVE_LED` | disabled |
| BSP compatibility shim | `OVE_BSP` | disabled |
| LVGL UI framework | `OVE_LVGL` | disabled |
| Message queues | `OVE_QUEUE` | disabled |
| Software timers | `OVE_TIMER` | disabled |
| Event groups | `OVE_EVENTGROUP` | disabled |
| Interactive shell | `OVE_SHELL` | disabled |
| Non-volatile storage | `OVE_NVS` | disabled |
| Watchdog timer | `OVE_WATCHDOG` | disabled |
| Work queues | `OVE_WORKQUEUE` | disabled |
| Stream I/O | `OVE_STREAM` | disabled |
| Power management | `OVE_PM` | disabled |

Defconfig files enable commonly used modules for each board/RTOS combination. When starting from scratch with `make menuconfig`, all optional modules default to disabled.

### Zero-Heap Mode

At the bottom of `oveRTOS Modules`, enable `Zero-heap build` (`OVE_ZERO_HEAP`) to remove the `_create()`/`_destroy()` function declarations entirely (they are gated behind `OVE_HEAP_*`, which is undefined in zero-heap mode). Apps must use `_init()`/`_deinit()` with caller-supplied storage, or `OVE_*_DEFINE_STATIC()` at file scope. Calling a `_create()` symbol in a zero-heap build is a link error.

### Backend-Specific Submenus

After selecting a backend, a dedicated menu appears with source method and kernel configuration options. For advanced NuttX or Zephyr kernel tuning, use the dedicated targets:

```bash
make nuttx-menuconfig   # NuttX native kernel config TUI
make zephyr-menuconfig  # Zephyr native kernel config TUI
```

## Loading a Configuration

Configurations use dot-separated `<board>.<rtos>.<app>` syntax. The build system composes the final `.config` from config fragments (global, board, RTOS, app) defined in `config/fragments/`, `board.yaml`, and `app.yaml`:

```bash
make <board>.<rtos>.<app>
```

For example:

```bash
make qemu.freertos.example_c
make stm32f746.zephyr.example_cpp
make qemu.nuttx.example_rust
```

Zero-heap variants are separate apps with the `_zh` suffix:

```bash
make qemu.freertos.example_c_zh
make qemu.zephyr.example_cpp_zh
```

Each `_zh` app has its own `app.yaml` with `CONFIG_OVE_ZERO_HEAP=y`
and any storage-mode-specific tuning.

### Available Boards, RTOSes, and Apps

**Boards:**

| Short name | Board |
|---|---|
| `qemu` | QEMU MPS2-AN500 (Cortex-M7) |
| `stm32f746` | STM32F746G-Discovery |
| `web` | The `qemu` board packaged for a web browser (firmware + QEMU compiled to WebAssembly) |

**RTOSes:**

| Name | Boards |
|---|---|
| `freertos` | qemu, web, stm32f746 |
| `nuttx` | qemu, web, stm32f746 |
| `zephyr` | qemu, web, stm32f746 |

**Apps** — the third token of the dot-syntax target is the `config_name` field from each `app.yaml`. The values below are the heap-mode `config_name`s; each has a `_zh` zero-heap sibling (e.g. `example_c_zh`, `example_cpp_zh`).

| `config_name` (heap mode) | Description |
|---|---|
| `example_c`, `example_cpp`, `example_rust`, `example_zig` | Basic example |
| `benchmark`, `benchmark_cpp`, `benchmark_rust`, `benchmark_zig` | Latency/throughput benchmark |
| `example_net`, `example_net_cpp`, `example_net_rust`, `example_net_zig` | Networking |
| `example_pm_c`, `example_pm_cpp`, `example_pm_rust`, `example_pm_zig` | Power management |
| `example_keyword_live`, `example_keyword_live_cpp`, `example_keyword_live_rust`, `example_keyword_live_zig` | Keyword detection |

`make help` prints the live list pulled from the on-disk `app.yaml` files — authoritative if this table drifts.

### Building All Configurations

Build all apps for a specific board/RTOS pair:

```bash
make allconfigs-qemu.freertos
make allconfigs-stm32f746.zephyr
```

Build every configuration across all boards and RTOSes:

```bash
make alldefconfigs
```

Run `make help` to see available targets at any time.

### How Fragment Composition Works

The `ove` CLI composes the final `.config` by layering these fragments in order:

1. **Global fragment** (`config/fragments/global.defconfig`) — common modules
2. **RTOS fragment** (`config/fragments/rtos/<rtos>.defconfig`) — RTOS selection and settings
3. **Board selection** + `board.yaml` `defconfig` entries, then the variant's entries when the spec names one — board-specific symbols
4. **Board+RTOS overrides** from `board.yaml` `rtos_defconfig.<rtos>` — per-RTOS board tuning
5. **App selection** + `app.yaml` defconfig entries — app language and required modules
6. **App+RTOS overrides** from `app.yaml` `rtos_defconfig.<rtos>` — per-RTOS app tuning
7. **App+RTOS+board overrides** from `app.yaml` `rtos_defconfig.<rtos>@<board>` (e.g. `freertos@stm32f746g-discovery`) — app values sized for one board's memory

The layers go from generic to specific, and a later layer overrides a symbol an earlier one set; a symbol no layer sets keeps its Kconfig default.

NuttX and Zephyr resolve the requested lines with their own Kconfig, which drops a line for an unknown symbol or one whose dependencies are unmet. The build fails when a line oveRTOS asked for (the generated config, the board and app overlays, `rtos.config`) did not land, and names it. A line meant only for builds that meet its dependencies goes right after a `# ove:optional` comment.

A Linux personality rootfs, built from the pinned Buildroot fork, is configured the same way. A `buildroot_defconfig` list in `board.yaml` and `app.yaml` layers `BR2_` lines, board lines first, then app lines, over the fork's base defconfig, which follows the guest float ABI. A line that does not land fails the build. In YAML the optional marker must be a quoted item, and "not set" is written `BR2_X=n`, which needs no marker:

```yaml
buildroot_defconfig:
  - BR2_PACKAGE_WHETSTONE=y
  - "# ove:optional"
  - BR2_PACKAGE_STRESS=y   # needs an MMU, so it may not land
  - BR2_PACKAGE_IPERF3=n
```

An app that selects another member of a Kconfig choice the board set (`BR2_PACKAGE_LUA_5_4=y` over the board's `BR2_PACKAGE_LUA_5_3=y`) also sets the board's member to `=n` in its own list; otherwise the board line is reported as not landed.

A board or app that contributes lines gets its own rootfs output, `output/buildroot/<base>-<board>-<app>` (only the contributing parts are named), which `ove build` builds on first use. After later changes `ove build` warns that the rootfs is out of date, and `ove buildroot` rebuilds it; delete `output/buildroot/<profile>` first when lines were removed or affect packages already built. An output nothing uses any more stays on disk: for example after an app stops contributing lines or is renamed, or after a board starts contributing lines and its Linux apps move to new output names. Remove `output/buildroot/<profile>` and its `.lock` by hand; `make clean-all` removes every output.

A workspace can also have a `buildroot.config` file of `BR2_` lines, like `rtos.config`. It is normally written by `make buildroot-menuconfig` (or `ove buildroot menuconfig`; `nconfig`, `xconfig` and `gconfig` work too), which opens Buildroot's configuration editor on the workspace's own output and saves only the difference from the board and app configuration. Exiting without saving changes nothing; a save that reverts every change removes the file. `make buildroot` (or `ove buildroot`) then builds the customised rootfs; `ove build` builds it only while it has no image yet, and otherwise warns that it is out of date. Its lines are applied after the app lines and checked the same way. The file's existence alone, even when it is empty, makes the workspace build its own rootfs in `<workspace>/build/buildroot/<base>/` instead of the shared output. Its first build is a full one, because a Buildroot output cannot be copied. Like any incremental Buildroot output, it keeps in its target what removed lines had added until it is deleted, so delete `<workspace>/build/buildroot/<base>/` when lines were removed or affect packages already built. `ove clean` removes that output but keeps `buildroot.config`, so the next build is a full one again. Delete `buildroot.config` and the output to return the workspace to the shared output.

BusyBox and uClibc-ng options are set with a `buildroot_kconfig` mapping in `board.yaml` and `app.yaml` and with `<workspace>/busybox.config` and `<workspace>/uclibc.config` files, which, like `buildroot.config`, give the workspace its own output. BusyBox lines are `CONFIG_` lines; uClibc lines have no prefix:

```yaml
buildroot_kconfig:
  busybox:
    - CONFIG_PSTREE=y
    - "# CONFIG_SEQ is not set"
  uclibc:
    - UCLIBC_HAS_BSD_B64_NTOP_B64_PTON=y
```

Buildroot merges the board, app and workspace lines, in that order, over each package's base configuration; write one line per symbol in each layer, and a later layer wins. A line that did not land in the package's configuration fails the build after it, naming the line, and the rootfs counts as out of date until a build passes. Buildroot's fixups force some symbols from its `BR2_` configuration (a NOMMU BusyBox has no `ash`, a Thumb-2-only uClibc no context functions); a line for one does not land, so change the `BR2_` option where one exists. A line meant for only one guest float ABI goes after a quoted `"# ove:optional"` item, as in `buildroot_defconfig`. A disabled applet keeps its link in the output until the output is deleted. A uClibc change can affect every package already built: ove warns when it first writes a changed uClibc configuration to a built output; delete the output for a clean rebuild.

`make buildroot-busybox-menuconfig` (also `xconfig` and `gconfig`) and `make buildroot-uclibc-menuconfig` (also `nconfig`) open the package's configuration editor on the workspace's own output and save only the difference from the board and app configuration into `busybox.config` or `uclibc.config`, as `make buildroot-menuconfig` does for `buildroot.config`. A session in a workspace with its own output rebuilds that package at the next `make buildroot`. Options Buildroot forces are reset when the editor exits, so toggling one saves nothing.

`make buildroot` (or `ove buildroot`) rebuilds the rootfs. `make buildroot-<target>` (or `ove buildroot <target>`) runs any Buildroot target in the workspace's rootfs output, after configuring it, and passes `VAR=value` words on: for example `make buildroot-busybox-rebuild` or `make buildroot-printvars VARS=BUSYBOX_VERSION`. Through make, pass plain values only, since the shell re-reads them; use `ove buildroot <target> VAR=...` for values with shell characters. Some targets are refused; use `make buildroot-menuconfig` or `buildroot_defconfig` instead. `savedefconfig` and `update-defconfig` would overwrite the defconfig ove generates from the layers. `<pkg>-update-config`, `<pkg>-update-defconfig`, `release` and `.checkpackageignore` would write into the Buildroot source tree. The configuration replacers (`config`, `oldconfig`, `defconfig`, `<name>_defconfig`, `randconfig`, `all{yes,no,def}config` and `{rand,allyes,allno}packageconfig`) make changes the next configure discards. A package rebuilt with `<pkg>-rebuild` lands in the workspace's rootfs output; a shared output passes it on to every workspace using it until the package is dircleaned, the output is wiped or a package line changes. Run `make buildroot` afterwards to regenerate the image. `ove buildroot --cache-key` builds nothing; it prints `<profile>-<pin>-<digest>`, which changes whenever the rootfs inputs do, for keying a CI cache.

To work on the fork itself, `ove buildroot --modify` clones it (the manifest's `branch`) at the pin into `output/dev/buildroot/` in the repository, with pushes going over ssh, and switches dev mode on; `ove buildroot --reset` switches back to the pinned fork, whose outputs are still there. In dev mode every Linux workspace builds its rootfs from the copy into `output/buildroot-dev/<profile>` (or `<workspace>/build/buildroot-dev/<base>`), the first build of each profile being a full one; the layers, the checks, `make buildroot-<target>` and the editors all apply. After an edit to the copy `ove build` warns that the rootfs is out of date and `make buildroot` rebuilds it. Board files, the overlay, the post-build scripts and the profile defconfig take effect at the next `make buildroot`, which also dircleans, and so rebuilds, each package whose recipe, patches or other files changed in the copy since that output's last build; a change to the Buildroot infrastructure (any other file outside `board/`, `configs/` and `fs/`, apart from the package menus, `DEVELOPERS`, `docs/` and `support/testing/`) gives a warning to delete the dev output. Files removed from the overlay or no longer installed by a rebuilt package stay in the image, and packages built before a changed library or `BR2_` option are not rebuilt: delete the dev output in those cases. `--cache-key` is refused in dev mode. `make clean-all` and `make distclean` remove the dev outputs and the switch while preserving `output/dev/`. Local `allconfigs` and `docs-demos` runs in dev mode build every profile they need from the copy. When the work is committed in the copy, `ove buildroot --finish` pins its HEAD in `manifest.yaml`, fetching it into `dl/` from the copy, and switches dev mode off; the next build of each profile is a full one. Commit `manifest.yaml`; CI fetches the pin from the fork, so push HEAD to the manifest's branch before pushing oveRTOS (`--finish` prints the command; ove never pushes). If that push is rejected because the branch moved on, rebase the copy onto it and run `--finish` again; a copy rebased onto newer upstream needs a deliberate force push of the branch, after which earlier pins are unreachable on the fork.

LXP (`manifest.yaml` `libraries.lxp`, fetched into `dl/lxp-<hash>`) supports the same dev-mode workflow. `ove lxp --modify` clones it (the manifest's `branch`) at the pin into `output/dev/lxp/` in the repository, with pushes going over ssh, and switches dev mode on (`output/lxp-dev/.ove-dev`); `ove lxp --reset` switches back to the pinned LXP while keeping `output/dev/lxp/`. In dev mode every Linux workspace, Buildroot uapi header build, and host stub test builds from `output/dev/lxp/`, and `ove buildroot --cache-key` is refused. `make clean-all` and `make distclean` clear the dev-mode switch without touching `output/dev/lxp/`. When changes are committed in `output/dev/lxp/`, `ove lxp --finish` fetches its HEAD into `dl/`, pins it in `manifest.yaml`, and turns dev mode off; push `output/dev/lxp/`'s HEAD before pushing oveRTOS (the command is printed; ove never pushes). Run `ove lxp` without flags to see the active mode, path, and pin.

## Saving a Modified Configuration

After customising settings in `menuconfig`, save the minimal diff as a defconfig:

```bash
make savedefconfig
```
