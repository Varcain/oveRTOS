# Capabilities & limitations

The Linux personality runs on QEMU and STM32F746 across FreeRTOS, NuttX
and Zephyr. Available programs and concurrency depend on the rootfs and
guest slot layout.

## Works

| Area | Detail |
|------|--------|
| **Boot** | BusyBox `init` → sysinit → `rcS` → real `/sbin/getty` → `overtos login:` → `root` → `/root #` |
| **Coreutils** | `ls -l`, `cat`, `cp`/`mv`/`rm`/`mkdir`, `grep`/`sed`/`awk`/`find`, `date`, `uname` |
| **Process view** | `ps` and interactive `top` — real per-process CPU%, plus the RTOS kernel threads shown bracketed (e.g. `[hpwork]`) |
| **Editors** | `vi` (edit + `:wq`), `less` (paginate, `q`), `more` |
| **Shell** | `hush` — builtins, pipelines with backpressure, background jobs (`sleep 1 &` with a free slot), `poweroff`/`reboot` |
| **Signals** | `Ctrl-C`; cross-process `kill(pid, sig)` — delivered at the target's next syscall boundary, or by the coordinator if it is parked |
| **Threads** | real pthreads (LinuxThreads: `clone(CLONE_VM)` + signal-based suspend/restart) |
| **/proc, /dev** | `/proc/{stat,uptime,meminfo,cpuinfo,…}`, `/dev/{null,console,tty}` synthesised |
| **Writable storage** | bounded volatile `/tmp`; on the STM32 Full profile, persistent microSD/FAT at `/data` through the same provider contract on FreeRTOS, NuttX, and Zephyr |
| **Networking** | socket syscalls bridge to the selected RTOS network stack; BusyBox networking, curl, dropbear/SSH, and optional 9P netfs are supported |
| **Isolation** | programs run **unprivileged** in per-program MPU regions; a stray access is contained — the process is killed (like SIGSEGV, exit 139) and the shell survives |
| **Hardening** | the syscall boundary validates user pointers (`access_ok`-style); fault classes (UsageFault/BusFault/MemManage) are contained |

## Limitations

| Simplification | Consequence |
|----------------|-------------|
| **No MMU** | NOMMU FDPIC only (bFLT retired); `vfork` has no copy-on-write; shared-library text is XIP from the rootfs backing store |
| **Fixed MPU region pool** | concurrency is bounded by compile-time `NREG` (current QEMU defaults: an521 = 6, an500 = 8 with qtmusic on FreeRTOS/NuttX/Zephyr, or without qtmusic: FreeRTOS = 10 / 7 with 256 MiB PSRAM, NuttX and Zephyr = 6); `/proc/lxp_resources` reports live capacity |
| **Read-only system root** | the CPIO rootfs remains RO and is not overlaid; `/tmp` is volatile and bounded, while STM32 Full profiles mount persistent microSD/FAT as the separate `/data` subtree |
| **FAT `/data` semantics** | no symlinks or persistent Unix uid/gid/mode bits; native volume operations are serialized and synchronously block the calling guest during SD I/O |
| **Ring-buffer pipes** | pipes are small (< 4 KiB) blocking ring buffers with backpressure — not POSIX-atomic for large writes |
| **Pipeline status** | If the last stage cannot get a slot, hush can return 0. Check the expected output and watch for `[lxp] no-slot` and `vfork` errors. Run stages sequentially through a file when slots are scarce. |
| **Interactive redirection** | A builtin can restore console input inside a redirected group. Redirect input directly into the reader, e.g. `read -t 1 value < token`. |
| **Loop jobs** | A delayed `wait` inside a loop can report success for a failed child. Run the command in the foreground or, with spare slots, launch and wait at the top level of a fresh shell per iteration. |
| **Signals are not preemptive** | delivered at syscall boundaries (or by the coordinator when the target is parked), not asynchronously mid-computation |
| **Cosmetic noise** | a few unimplemented syscalls return `ENOSYS`; harmless |

!!! note "Guest slot classes (an500: FreeRTOS, NuttX, Zephyr)"
    `CONFIG_OVE_LINUX_GUEST_SLOTS` replaces the uniform pools with fixed size
    classes, e.g. `"1x2M 6x512K"`. A program takes a free slot of the smallest
    size at or above its soft `RLIMIT_DATA`, which defaults to the smallest
    size; a full class fails the exec with `ENOMEM`. The console names both
    failures: `[lxp] no-slot` for a full class and `[lxp] alloc-fail` for the
    first allocation a program's pool cannot hold. Raise the limit for one
    program only, with `(ulimit -d 2048; exec prog)` or a wrapper script:
    `ulimit -d 2048` typed in the interactive shell raises the shell's own
    limit, so every later command takes a big slot.

    On the default AN500 `linux_interop` image (FreeRTOS, NuttX, or Zephyr;
    web or native QEMU), use `qtmusic` or `qtmusic & Q=$!` in interactive hush.
    The launcher starts in a 512 KiB slot and raises its own limit before
    executing `/usr/libexec/qtmusic` in the only 2 MiB slot. Keep the shell
    limit at 512 KiB. For the unwrapped ELF in `linux_qt`, use
    `(ulimit -d 2048; exec qtmusic) & Q=$!`.
    After `kill "$Q"`, `wait "$Q"` collects only the leader. LinuxThreads helpers
    can briefly hold the only large slot, so the next large exec may fail with
    `[lxp] no-slot`. Only if the job has its own process group with PGID `$Q`,
    poll `kill -0 "-$Q"` once a second for up to four checks. Defer the exec
    if the group still exists. Group exit does not reserve the slot.

!!! note "Scope"
    This is a compatibility *personality*, not a full Linux kernel — it
    implements the syscalls the target userspace actually uses. It is enough to
    boot a real Buildroot uClinux to an interactive shell with editors, job
    control, and threads, isolated per-process. See the
    [Benchmarks](benchmarks.md) for what that isolation and the syscall boundary
    cost in cycles.
