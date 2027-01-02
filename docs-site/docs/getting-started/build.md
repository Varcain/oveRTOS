# Build

## Full Build Pipeline

With a configuration in place (`.config` exists), run the complete pipeline:

```bash
make
```

This is equivalent to:

```bash
make download    # Fetch RTOS sources into dl/
make configure   # Generate config headers and CMake files from .config
make build       # Compile and link
```

Each step delegates to the `ove` CLI tool in `.venv/bin/ove`.

### Step by Step

If you want to run stages individually:

```bash
# 1. Download RTOS kernel sources (clones git repos or unpacks tarballs into dl/)
make download

# 2. Generate ove_config.h, CMakeLists fragments, and RTOS config files
make configure

# 3. Compile
make build
```

`make configure` re-runs automatically whenever `.config` changes.

## Build Output

Compiled artifacts are placed under `output/`:

```
output/
└── <board>/
    └── <rtos>/
        └── <app>/
            ├── .config         # Expanded Kconfig
            ├── build/          # CMake build directory
            ├── build.log       # Firmware build output
            ├── generated/      # Generated config headers (ove_config.h, etc.)
            ├── images/         # Final binary images (.elf, .bin, .hex)
            └── serve/          # `web` variant only: the browser bundle
```

The workspace path is derived from the active configuration. The `.elf` file in `images/` is the primary build product for flashing or QEMU.

The build checklist counts distinct warning messages that the CLI recognizes
in each phase. It shows each message once, in first-seen order, ignoring
terminal colors. The same warning counts again in a later phase.

The CLI skips some formats, including `CMake Warning (policy)` and
`ld.bfd: warning:` linker messages. Check the workspace’s `build.log` for
firmware diagnostics, including repeated warnings and those missing from
the checklist.

## Cross-Compilation

For embedded targets (`stm32f746g-discovery`, `qemu-mps2-an500`), the build uses an ARM Cortex-M7 cross-compiler with the `arm-none-eabi-` prefix. FreeRTOS defaults to the hard-float calling convention; its Toolchain menu can instead select softfp.

The compiler is selected according to the `Toolchain` Kconfig menu:

- **Download** (default) — the `ove` CLI downloads the official ARM GNU toolchain (`arm-gnu-toolchain-15.2.rel1`) automatically into `dl/` on first use
- **System** — uses `arm-none-eabi-gcc` found on `PATH`
- **Custom** — absolute path configured via `OVE_TOOLCHAIN_CUSTOM_PATH`

### FreeRTOS floating-point ABI

`Toolchain > ARM floating-point calling convention` selects one complete
firmware variant:

- **Hard-float** (default) uses `-mfloat-abi=hard`; floating-point parameters
  cross C ABI boundaries in VFP registers.
- **Softfp** uses `-mfloat-abi=softfp`; parameters use core registers while
  generated C/C++ code may still use the Cortex-M7 FPU.

The selection applies to C, C++, assembly, Picolibc, and Rust/Zig application
libraries. These variants cannot be mixed in one image. Picolibc is cached
separately for each ABI, and the build checks the final ELF attributes after
linking so a stale or externally supplied archive with the wrong convention
fails the build.

The Linux-personality FDPIC guest has its own soft-float Linux syscall ABI and
does not directly call host firmware functions, so its ABI is independent of
this host FreeRTOS setting.

## Building All Configurations

Build all apps for a specific board/RTOS pair:

```bash
make allconfigs-qemu.freertos
make allconfigs-stm32f746.zephyr
```

Build every configuration across all boards and RTOSes:

```bash
make alldefconfigs
```

These targets iterate over all app definitions, compose the configuration from fragments, and run the full pipeline. A summary is printed at the end listing any failures. This is the target used in CI to validate all supported configurations.

## Cleaning

```bash
make clean          # Remove build artifacts for the active workspace
make clean-sources  # Remove shared patched RTOS sources no workspace uses
make clean-all      # Remove all output/ workspaces (preserves output/dev/)
make distclean      # Remove output/ (except output/dev/), dl/, .venv, and .config
```

Workspaces that apply the same RTOS patches (the global, board and app patch layers) share one patched source tree, kept next to the download under `dl/`; a build that writes into one fails, naming the files. A workspace's `make clean` leaves those trees in place; `make clean-sources` removes the ones no workspace uses, and also the Buildroot fork checkouts of pins other than the manifest's.
