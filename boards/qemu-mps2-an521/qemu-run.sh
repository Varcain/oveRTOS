#!/usr/bin/env bash
#
# Copyright (C) 2026 Kamil Lulko <kamil.lulko@gmail.com>
# SPDX-License-Identifier: GPL-3.0-or-later
#
# This file is part of oveRTOS.
#
# Run a QEMU MPS2-AN521 (Cortex-M33) firmware. This board targets the Linux
# personality, so it wires up an interactive semihosting console: the firmware's
# SYS_WRITEC/SYS_READC reach this terminal's stdout/stdin through a dedicated
# stdio chardev (the default -nographic semihosting does NOT route stdin), and
# the terminal is put in raw-ish mode so a personality shell sees each keystroke.
#
# Usage: qemu-run.sh <elf-file> [--headless] [--timeout <s>] [extra-qemu-args...]
set -u
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
OVE_DIR="$(cd "${SCRIPT_DIR}/../.." && pwd)"
ELF="${1:?Usage: $0 <elf-file> [--headless] [--timeout <s>] [extra-qemu-args...]}"
shift

QEMU_TIMEOUT=""
EXTRA_ARGS=()
while [ $# -gt 0 ]; do
    case "$1" in
        --headless|--no-net|--no-gdb) ;;             # no display/net/gdb on this board
        --gdb-port) shift ;;
        --timeout) shift; QEMU_TIMEOUT="${1:-}" ;;
        --machine) shift ;;                          # machine is fixed (mps2-an521)
        *) EXTRA_ARGS+=("$1") ;;
    esac
    shift
done

ove_ws_dir() {
    local d top
    d="$(dirname "$(realpath "$1")")"
    top="$(realpath "${OVE_DIR}")"
    # Stop below the checkout: its .config only names the active workspace, so a
    # unit-test ELF would otherwise run as a personality whenever that is a Linux app.
    while [ "${d}" != "/" ] && [ "${d}" != "${top}" ]; do
        if [ -f "${d}/.config" ]; then
            printf '%s\n' "${d}"
            return 0
        fi
        d="$(dirname "${d}")"
    done
    return 1
}

OVE_WS_DIR="$(ove_ws_dir "${ELF}" || true)"
PERSONALITY_CFG="${OVE_WS_DIR:-$(dirname "$(realpath "${ELF}")")}/.config"
PERS_ARGS=()
if [ -f "${PERSONALITY_CFG}" ] && grep -q '^CONFIG_OVE_LINUX=y' "${PERSONALITY_CFG}"; then
    # The cpio `ove build` staged in the workspace's build directory.
    ROOTFS_CPIO="${OVE_WS_DIR:-$(dirname "$(realpath "${ELF}")")}/build/rootfs.cpio"
    if [ ! -f "${ROOTFS_CPIO}" ]; then
        echo "[qemu-run] ERROR: rootfs.cpio not found at ${ROOTFS_CPIO} (run 'ove build')" >&2
        exit 1
    fi
    ROOTFS_BASE="$(sed -n 's/^CONFIG_OVE_LINUX_ROOTFS_BASE=//p' "${PERSONALITY_CFG}")"
    ROOTFS_LIMIT="$(sed -n 's/^CONFIG_OVE_LINUX_ROOTFS_SIZE=//p' "${PERSONALITY_CFG}")"
    POOL_BASE="$(sed -n 's/^CONFIG_OVE_LINUX_GUEST_POOL_BASE=//p' "${PERSONALITY_CFG}")"
    POOL_SIZE="$(sed -n 's/^CONFIG_OVE_LINUX_GUEST_POOL_SIZE=//p' "${PERSONALITY_CFG}")"
    if [ -z "${ROOTFS_BASE}" ] || [ -z "${ROOTFS_LIMIT}" ] || [ -z "${POOL_BASE}" ] ||
        [ -z "${POOL_SIZE}" ]; then
        echo "[qemu-run] ERROR: the rootfs window or guest pool is not configured" >&2
        exit 1
    fi
    # Use the full image when it fits the window, else a copy without optional tools.
    ROOTFS_FIT_DIR="${OVE_WS_DIR:-$(dirname "$(realpath "${ELF}")")}/build"
    mkdir -p "${ROOTFS_FIT_DIR}"
    ROOTFS_CPIO="$(python3 "${OVE_DIR}/boards/qemu-mps2/fit-rootfs.py" "${ROOTFS_CPIO}" \
        "${ROOTFS_LIMIT}" "${ROOTFS_FIT_DIR}/rootfs-fit.cpio")" || exit 1
    # The PSRAM spans the rootfs window and the guest pool above it. More than the
    # board's 16 MiB needs ove's patched QEMU, which 'ove run' passes in
    # OVE_QEMU_SYSTEM_ARM; every Linux build runs on it.
    PSRAM_MB=$(( (POOL_BASE + POOL_SIZE - ROOTFS_BASE + 0xfffff) >> 20 ))
    if [ -z "${OVE_QEMU_SYSTEM_ARM:-}" ]; then
        echo "[qemu-run] ERROR: Linux builds need ove's QEMU; start them with 'ove run'" >&2
        exit 1
    fi
    PERS_ARGS=(-device "loader,file=${ROOTFS_CPIO},addr=${ROOTFS_BASE},force-raw=on")
fi
QEMU_BIN="${OVE_QEMU_SYSTEM_ARM:-qemu-system-arm}"

QEMU_ARGS=(
    -cpu cortex-m33 -machine mps2-an521 -m "${PSRAM_MB:-16}"
    # Like the real AN521, SSE-200 CPU0 has no DSP extension (QEMU include/hw/arm/armsse.h). This
    # board exists only in the emulator, so enable it for the shared ARMv7E-M guest, whose code
    # (libc, BusyBox, SQLite, LVGL) uses DSP instructions such as SMLABB.
    -global sse-200.CPU0_DSP=on
    # Program console = CMSDK UART1 on stdio (non-blocking-pollable: interactive top's
    # 'q' quit). UART0 (serial0) = the engine's own console, discarded. Semihosting →
    # null (kept only for the clean SYS_EXIT).
    -semihosting-config enable=on,chardev=c0 -chardev null,id=c0
    -serial none -serial stdio -monitor none -display none
    -kernel "${ELF}"
    "${PERS_ARGS[@]}"
)

# Interactive personality shell: deliver each keystroke and let the guest echo.
SAVED=""
if [ -t 0 ]; then
    SAVED="$(stty -g 2>/dev/null || true)"
    stty -icanon -echo -icrnl min 1 time 0 2>/dev/null || true
fi
restore() { [ -n "${SAVED}" ] && stty "${SAVED}" 2>/dev/null || true; }
trap restore EXIT INT TERM

if [ -n "${QEMU_TIMEOUT}" ]; then
    timeout --foreground "${QEMU_TIMEOUT}" "${QEMU_BIN}" "${QEMU_ARGS[@]}" "${EXTRA_ARGS[@]}"
else
    "${QEMU_BIN}" "${QEMU_ARGS[@]}" "${EXTRA_ARGS[@]}"
fi
