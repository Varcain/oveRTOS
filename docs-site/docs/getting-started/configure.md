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

Under `oveRTOS Modules`, thread management and application lifecycle are always enabled.
Optional modules can enable other modules they need. For example, enabling
`OVE_SYNC`, `OVE_QUEUE`, `OVE_EVENTGROUP`, `OVE_STREAM` or `OVE_NET` selects
`OVE_TIME` even if a configuration fragment requests `CONFIG_OVE_TIME=n`.
These modules use the monotonic clock to track the time left in finite waits.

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
| Networking | `OVE_NET` | disabled |
| Power management | `OVE_PM` | disabled |

Defconfig files enable commonly used modules for each board/RTOS combination. When starting from scratch with `make menuconfig`, all optional modules default to disabled.

### Zero-Heap Mode

At the bottom of `oveRTOS Modules`, enable `Zero-heap build` (`OVE_ZERO_HEAP`) to remove the `_create()`/`_destroy()` function declarations entirely (they are gated behind `OVE_HEAP_*`, which is undefined in zero-heap mode). Apps must use `_init()`/`_deinit()` with caller-supplied storage, or `OVE_*_DEFINE_STATIC()` at file scope. Calling a `_create()` symbol in a zero-heap build is a link error.

### Backend-Specific Submenus

After selecting a backend, a dedicated menu appears with kernel configuration options. For advanced NuttX or Zephyr kernel tuning, use the dedicated targets:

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

`make buildroot` (or `ove buildroot`) rebuilds the rootfs. `make buildroot-<target>` (or `ove buildroot <target>`) runs a Buildroot target in the workspace's rootfs output, after configuring it, and passes `VAR=value` words on: for example `make buildroot-busybox-rebuild` or `make buildroot-printvars VARS=BUSYBOX_VERSION`. Through make, pass plain values only, since the shell re-reads them; use `ove buildroot <target> VAR=...` for values with shell characters. Some targets are refused; use `make buildroot-menuconfig` or `buildroot_defconfig` instead. `savedefconfig` and `update-defconfig` would overwrite the defconfig ove generates from the layers. `<pkg>-update-config`, `<pkg>-update-defconfig`, `release` and `.checkpackageignore` would write into the Buildroot source tree. The configuration replacers (`config`, `oldconfig`, `defconfig`, `<name>_defconfig`, `randconfig`, `all{yes,no,def}config` and `{rand,allyes,allno}packageconfig`) make changes the next configure discards. A package rebuilt with `<pkg>-rebuild` lands in the workspace's rootfs output; a shared output passes it on to every workspace using it until the package is dircleaned, the output is wiped or a package line changes. Run `make buildroot` afterwards to regenerate the image. `ove buildroot --cache-key` builds nothing; it prints `<profile>-<pin>-<digest>`, which changes whenever the rootfs inputs do, for keying a CI cache.

### Editing External Dependencies (`--modify` / `--reset` / `--finish`)

From the repository root, use `make <dep>-modify`, `make <dep>-reset` or `make <dep>-finish` with `buildroot`, `lxp`, `zephyr`, `nuttx` (kernel) or `nuttx-apps`. For example, `make nuttx-apps-modify` runs `ove nuttx --apps --modify`. The root Makefile reserves `buildroot-modify`, `buildroot-reset` and `buildroot-finish` for dev mode.

**Buildroot** (`ove buildroot`), **LXP** (`ove lxp`), **Zephyr** (`ove zephyr`), and **NuttX** (`ove nuttx` / `ove nuttx --apps`) all share the same layered dev-mode workflow modeled on Yocto `devtool`:

- **`ove <dep> --modify`** prepares an editable checkout in `output/dev/<dep>/` (with SSH push URLs), populates layered patch branches rooted at the `ove-base` tag (`ove/global`, `ove/board/<board>`, and `ove/app/<board-or-global>/<slug>` when the active workspace has app patches), checks out the branch matching the active `.config` (or `ove/global`), and turns dev mode on (`output/<dep>-dev/.ove-dev`).
- **In dev mode**, builds compile directly from `output/dev/<dep>/` so uncommitted edits take effect immediately. Switching workspaces auto-checks-out the matching `ove/*` branch when the tree is clean and on an `ove/*` branch (leaving detached HEAD or custom branches untouched, warning when leaving commits behind, and failing fast if dirty). `make clean-all` and `make distclean` clear the dev-mode switch and outputs while preserving `output/dev/` (including its `output/dev/.<name>-state.json` state files).
- **`ove <dep> --reset`** turns dev mode off and returns to the pinned `dl/` tree while keeping `output/dev/<dep>/` intact.
- **`ove <dep> --finish`** intersects local history with `origin`: it pins the newest commit present both locally and upstream in `manifest.yaml` (seeding `dl/` first), exports any unpushed commits per modified layer as patches under `config/patches/<dep>/`, board patches, or `apps/<app>/patches/<dep>/` (leaving untouched layers alone), and turns dev mode off. To pin commits on a fork branch instead of exporting patches, push to `origin` before running `--finish` (`ove` never pushes).
- Pinned builds automatically apply any exported `.patch` files via a shared read-only git worktree (`dl/zephyr-workspace-<hash>/.ove-worktrees/` for Zephyr, `dl/.ove-worktrees/` for NuttX, LXP, and Buildroot). LXP and Buildroot use `dl/<dep>-<hash>` directly with zero overhead when no patches exist, while Zephyr and NuttX always use a shared worktree.

Component-specific notes:

- **Buildroot** (`tools.buildroot`, board patches in `boards/<board>/patches/buildroot/`): in dev mode every Linux workspace builds its rootfs into `output/buildroot-dev/<profile>` (or `<workspace>/build/buildroot-dev/<base>` when customised; the first build of each profile is a full build, about 15 minutes and 9 GB). `ove build` warns on edits to the dev copy, and `make buildroot` dircleans packages whose files changed since the last build (warning to delete the dev output on Buildroot infrastructure changes). `--cache-key` is refused in Buildroot or LXP dev mode.
- **LXP** (`libraries.lxp`, board patches in `boards/<board>/patches/lxp/`): in dev mode every Linux workspace, Buildroot UAPI build, and host stub test builds from `output/dev/lxp/`. Run `ove lxp` without flags to see mode, path, pin, and branch.
- **Zephyr** (`rtos.zephyr`, board patches in `boards/<board>/zephyr/patches/`): `--modify` seeds `output/dev/zephyr/` from `dl/zephyr-workspace-<hash>` when already downloaded (or runs `west init` + `west update`). In dev mode `ove build`, `ove rtos-menuconfig`, and Zephyr test suites (`ove test zephyr`, `qemu-zephyr`, `renode-stm32f746-zephyr`) build against `output/dev/zephyr/zephyr/`. Run `ove zephyr` without flags to see mode, path, pin, and branch.
- **NuttX** (`rtos.nuttx.kernel` with board patches in `boards/<board>/nuttx/patches/`, and `rtos.nuttx.apps` via `--apps` with board patches in `boards/<board>/patches/nuttx-apps/`): kernel (`output/dev/nuttx/`) and apps (`output/dev/nuttx-apps/`) toggle independently. In dev mode `ove build`, `ove rtos-menuconfig`, `ove configure`, `ove board import --rtos nuttx`, and NuttX test suites (`ove test nuttx`, `qemu-nuttx`, `renode-stm32f746-nuttx`) build against the active dev tree(s). Run `ove nuttx` without flags to see status for both kernel and apps (or `ove nuttx --apps` for apps alone).

## Saving a Modified Configuration

After customising settings in `menuconfig`, save the minimal diff as a defconfig:

```bash
make savedefconfig
```
