#!/bin/bash
# Run an ELF binary on QEMU MPS2-AN500 with semihosting and display viewer.
#
# Usage: qemu-run.sh <elf-file> [--headless] [--machine <name>] [extra-qemu-args...]
#
# The dashboard starts by default for sim builds. Linux builds also need
# CONFIG_OVE_SIM_DASHBOARD=y. Pass --headless to disable the dashboard.
#
# Options:
#   --headless       Run without the display viewer.
#   --machine <name> QEMU machine (default: mps2-an500).
#
# Set OVE_DASHBOARD_HOST to bind the dashboard to another IPv4 address.
# Exit code is propagated from the guest via semihosting.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
OVE_DIR="$(cd "${SCRIPT_DIR}/../.." && pwd)"
VENV_PYTHON="${OVE_DIR}/.venv/bin/python"
HELPER_PYTHON="${VENV_PYTHON}"
if [ ! -x "${HELPER_PYTHON}" ]; then
    HELPER_PYTHON="python3"
fi
QEMU_BIN="${OVE_QEMU_SYSTEM_ARM:-qemu-system-arm}"
VIEWER="${OVE_DIR}/config/scripts/ove-dashboard-bridge.py"
NET_BRIDGE="${OVE_DIR}/config/scripts/qemu-net-bridge.py"
SHM_DIR="/dev/shm"
TUN_DEV="/dev/net/tun"

# Resolve ARM toolchain path for GDB.
TC_SENTINEL="${OVE_DIR}/output/toolchains/path.txt"
if [ -f "${TC_SENTINEL}" ]; then
    TC_DIR="$(cat "${TC_SENTINEL}")"
    ARM_GDB="${TC_DIR}/bin/arm-none-eabi-gdb"
else
    ARM_GDB="arm-none-eabi-gdb"
fi

ELF="${1:?Usage: $0 <elf-file> [--headless] [--machine <name>] [extra-qemu-args...]}"
shift

QEMU_MACHINE="mps2-an500"
HEADLESS=0
NO_NET=0
NO_GDB=0
GDB_PORT=1234
QEMU_TIMEOUT=""
EXTRA_ARGS=()
while [ $# -gt 0 ]; do
    case "$1" in
        --headless)
            HEADLESS=1
            ;;
        --no-net)
            NO_NET=1
            ;;
        --no-gdb)
            NO_GDB=1
            ;;
        --gdb-port)
            shift
            GDB_PORT="${1:?--gdb-port requires a port number}"
            ;;
        --timeout)
            shift
            QEMU_TIMEOUT="${1:?--timeout requires seconds}"
            ;;
        --machine)
            shift
            QEMU_MACHINE="${1:?--machine requires an argument}"
            ;;
        *)
            EXTRA_ARGS+=("$1")
            ;;
    esac
    shift
done

# ── Linux personality build: interactive UART console ────────────────────────
# CMSDK UART1 uses the dashboard console pipe when enabled and stdio otherwise.
# Semihosting output goes to a null chardev.
# Locate the workspace holding this ELF. It sits under <ws>/images/, under
# <ws>/images/<abi-variant>/ when the float ABI is recorded only in .config, or
# under <ws>/build/... when a test runs a freshly built ELF in place. Walk up to
# the nearest ancestor holding a .config rather than assuming a fixed depth:
# guessing wrong here disables the personality silently instead of failing.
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
PERS_MODE=""
if [ -f "${PERSONALITY_CFG}" ] && grep -q '^CONFIG_OVE_LINUX=y' "${PERSONALITY_CFG}"; then
    # The rootfs cpio is XIP'd from PSRAM @ 0x60000000 (not embedded in the ELF — keeps the
    # 11 MB rootfs off the 4 MB internal flash; the QEMU analog of the STM32 QSPI-NOR rootfs).
    # Inject the raw cpio into PSRAM at reset with -device loader. The cpio is the one
    # `ove build` staged in the workspace's build directory.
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
    # QEMU would load a larger image past the window, over the guest pool.
    ROOTFS_BYTES="$(stat -L -c %s "${ROOTFS_CPIO}")"
    if [ "${ROOTFS_BYTES}" -gt $(( ROOTFS_LIMIT )) ]; then
        echo "[qemu-run] ERROR: ${ROOTFS_CPIO} is ${ROOTFS_BYTES} bytes; the rootfs window holds $(( ROOTFS_LIMIT ))" >&2
        exit 1
    fi
    # The PSRAM spans the rootfs window and the guest pool above it. More than the
    # board's 16 MiB needs ove's patched QEMU, which 'ove run' passes in
    # OVE_QEMU_SYSTEM_ARM; every Linux build runs on it.
    PSRAM_MB=$(( (POOL_BASE + POOL_SIZE - ROOTFS_BASE + 0xfffff) >> 20 ))
    if [ -z "${OVE_QEMU_SYSTEM_ARM:-}" ]; then
        echo "[qemu-run] ERROR: Linux builds need ove's QEMU; start them with 'ove run'" >&2
        exit 1
    fi
    PERS_ARGS=(
        -machine "${QEMU_MACHINE}" -m "${PSRAM_MB}"
        # Discard engine output. Reserve serial1 (CMSDK UART1) for the guest console.
        -chardev null,id=c0 -serial none -monitor none -display none
        -kernel "${ELF}"
        # Rootfs XIP'd from PSRAM: raw cpio loaded to 0x60000000 at reset.
        -device "loader,file=${ROOTFS_CPIO},addr=${ROOTFS_BASE},force-raw=on"
    )
    PERS_MODE=headless
    if [ "${HEADLESS}" -eq 0 ] && grep -q '^CONFIG_OVE_SIM_DASHBOARD=y' "${PERSONALITY_CFG}"; then
        PERS_MODE=dashboard
    fi
fi

# session_drive reserves dashboard files and removes them after the group exits.
SESSION_OWNS_SHM="${OVE_SESSION_OWNS_SHM:-0}"

FB_PATH="${SHM_DIR}/ove-fb"
AUDIO_PATH="${SHM_DIR}/ove-audio"
NET_PATH="${SHM_DIR}/ove-net"
SIM_PATH="${SHM_DIR}/ove-sim"
INPUT_PATH="${SHM_DIR}/ove-input"

QEMU_PID=""
TEE_PID=""
TIMEOUT_PID=""
VIEWER_PID=""
NET_BRIDGE_PID=""
UART_IN_PID=""
UART_OUT_PID=""
SAVED_TTY=""
STDIN_FD=""
FIFO_DIR=""
LOG_FIFO=""
SERIAL_FIFO=""
UART_PIPE=""
QEMU_OUT_FIFO=""
SHM_LOCK_PATH="${SHM_DIR}/.ove-shm.lock"
SHM_LOCK_FD=""
LOCK_WAIT_PID=""
OWNED_SHM_PATHS=()
OWNED_SHM_FDS=()
OWNED_SHM_IDS=()
VERIFIED_SHM_PATHS=()
VERIFIED_SHM_IDS=()
declare -A VERIFIED_SHM_BY_PATH=()
declare -A CHILD_START=()
DEFER_SIGNALS=0
PENDING_SIGNAL=""
CLEANING_UP=0
CLEANED_UP=0
SIGNAL_RC=0

if [ -n "${QEMU_TIMEOUT}" ] && ! [[ "${QEMU_TIMEOUT}" =~ ^[0-9]+([.][0-9]+)?[smhd]?$ ]]; then
    echo "[qemu-run] ERROR: invalid --timeout value '${QEMU_TIMEOUT}'" >&2
    exit 1
fi

shm_file_id() {
    stat -c '%d:%i' -- "$1" 2>/dev/null
}

read_child_stat() {
    local pid="$1" stat_line="" rest=""
    local -a fields=()
    if [ ! -r "/proc/${pid}/stat" ]; then
        return 1
    fi
    IFS= read -r stat_line < "/proc/${pid}/stat" 2>/dev/null || return 1
    rest="${stat_line##*) }"
    read -r -a fields <<< "${rest}"
    if [ "${#fields[@]}" -lt 20 ]; then
        return 1
    fi
    CHILD_STAT_STATE="${fields[0]}"
    CHILD_STAT_PPID="${fields[1]}"
    CHILD_STAT_START="${fields[19]}"
}

record_child() {
    local pid="$1"
    local CHILD_STAT_STATE="" CHILD_STAT_PPID="" CHILD_STAT_START=""
    if [ -n "${pid}" ] && read_child_stat "${pid}" && [ "${CHILD_STAT_PPID}" = "$$" ]; then
        CHILD_START["${pid}"]="${CHILD_STAT_START}"
    fi
}

child_owned_alive() {
    local pid="$1" expected=""
    local CHILD_STAT_STATE="" CHILD_STAT_PPID="" CHILD_STAT_START=""
    if [ -z "${pid}" ]; then
        return 1
    fi
    if ! read_child_stat "${pid}"; then
        return 1
    fi
    if [ "${CHILD_STAT_PPID}" != "$$" ] || [ "${CHILD_STAT_STATE}" = "Z" ]; then
        return 1
    fi
    expected="${CHILD_START[${pid}]:-}"
    if [ -n "${expected}" ] && [ "${CHILD_STAT_START}" != "${expected}" ]; then
        return 1
    fi
    return 0
}

child_confirmed_zombie() {
    local pid="$1" expected=""
    local CHILD_STAT_STATE="" CHILD_STAT_PPID="" CHILD_STAT_START=""
    if [ -z "${pid}" ]; then
        return 1
    fi
    if ! read_child_stat "${pid}"; then
        return 1
    fi
    if [ "${CHILD_STAT_PPID}" != "$$" ] || [ "${CHILD_STAT_STATE}" != "Z" ]; then
        return 1
    fi
    expected="${CHILD_START[${pid}]:-}"
    if [ -n "${expected}" ] && [ "${CHILD_STAT_START}" != "${expected}" ]; then
        return 1
    fi
    return 0
}

stop_pid() {
    local pid="$1"
    local grace="${2:-0}"
    local expected="" rc=0
    if [ -z "${pid}" ]; then
        return 0
    fi
    expected="${CHILD_START[${pid}]:-}"
    (
        trap '' INT TERM
        "${HELPER_PYTHON}" -c '
import os, select, signal, sys

pid = int(sys.argv[1])
launcher_pid = int(sys.argv[2])
expected_start = sys.argv[3]
grace = float(sys.argv[4])

try:
    pfd = os.pidfd_open(pid, 0)
except ProcessLookupError:
    sys.exit(0)
except OSError:
    sys.exit(1)
try:
    try:
        stat_text = open(f"/proc/{pid}/stat", encoding="utf-8").read()
    except OSError:
        ready, _, _ = select.select([pfd], [], [], 0)
        sys.exit(0 if ready else 1)
    fields = stat_text.rsplit(") ", 1)[1].split()
    if len(fields) < 20:
        sys.exit(1)
    state, ppid, starttime = fields[0], int(fields[1]), fields[19]
    if ppid != launcher_pid or state == "Z":
        sys.exit(0)
    if expected_start and starttime != expected_start:
        sys.exit(1)
    try:
        signal.pidfd_send_signal(pfd, signal.SIGTERM)
    except ProcessLookupError:
        sys.exit(0)
    except OSError:
        sys.exit(1)
    wait_grace = grace if grace > 0 else 0.2
    ready, _, _ = select.select([pfd], [], [], wait_grace)
    if ready:
        sys.exit(0)
    try:
        signal.pidfd_send_signal(pfd, signal.SIGKILL)
    except ProcessLookupError:
        sys.exit(0)
    except OSError:
        sys.exit(1)
    ready, _, _ = select.select([pfd], [], [], 0.5)
    sys.exit(0 if ready else 1)
finally:
    os.close(pfd)
' "${pid}" "$$" "${expected}" "${grace}"
    ) || rc=$?
    if [ "${rc}" -eq 0 ]; then
        wait "${pid}" 2>/dev/null || true
        unset "CHILD_START[${pid}]"
    else
        echo "[qemu-run] WARNING: failed to stop child pid ${pid} (helper exit ${rc})" >&2
        if child_confirmed_zombie "${pid}"; then
            wait "${pid}" 2>/dev/null || true
            unset "CHILD_START[${pid}]"
        fi
    fi
}

configure_tty() {
    local saved=""
    if [ -t 0 ]; then
        DEFER_SIGNALS=1
        if saved="$(trap '' INT TERM; stty -g <&"${STDIN_FD}" 2>/dev/null)" && [ -n "${saved}" ]; then
            SAVED_TTY="${saved}"
            stty -icanon -echo -icrnl min 1 time 0 <&"${STDIN_FD}" 2>/dev/null || true
        fi
        DEFER_SIGNALS=0
        check_pending_signal
    fi
}

acquire_shm_lock() {
    local rc=0
    DEFER_SIGNALS=1
    exec {SHM_LOCK_FD}>> "${SHM_LOCK_PATH}" || rc=$?
    if [ "${rc}" -ne 0 ]; then
        SHM_LOCK_FD=""
        DEFER_SIGNALS=0
        check_pending_signal
        return "${rc}"
    fi
    flock -x 3 3>&"${SHM_LOCK_FD}" &
    LOCK_WAIT_PID=$!
    record_child "${LOCK_WAIT_PID}"
    DEFER_SIGNALS=0
    check_pending_signal
    wait "${LOCK_WAIT_PID}" || rc=$?
    unset "CHILD_START[${LOCK_WAIT_PID}]"
    LOCK_WAIT_PID=""
    if [ "${rc}" -ne 0 ]; then
        release_shm_lock
        return "${rc}"
    fi
}

release_shm_lock() {
    if [ -n "${LOCK_WAIT_PID}" ]; then
        stop_pid "${LOCK_WAIT_PID}" 0.5
        LOCK_WAIT_PID=""
    fi
    if [ -n "${SHM_LOCK_FD}" ]; then
        flock -u 3 3>&"${SHM_LOCK_FD}" 2>/dev/null || true
        exec {SHM_LOCK_FD}<&-
        SHM_LOCK_FD=""
    fi
}

caller_shm_fd_var() {
    case "$(basename -- "$1")" in
        ove-fb)    printf '%s\n' "OVE_SESSION_SHM_FD_FB" ;;
        ove-audio) printf '%s\n' "OVE_SESSION_SHM_FD_AUDIO" ;;
        ove-sim)   printf '%s\n' "OVE_SESSION_SHM_FD_SIM" ;;
        ove-input) printf '%s\n' "OVE_SESSION_SHM_FD_INPUT" ;;
        ove-net)   printf '%s\n' "OVE_SESSION_SHM_FD_NET" ;;
        *)         return 1 ;;
    esac
}

# Reserve a shared file atomically and initialize strictly through its open FD.
# flock serializes cooperating launchers and the open FD prevents inode reuse;
# POSIX has no atomic inode-checked unlink against a non-cooperating external
# process replacing the path between lstat and unlink.
init_shm_file() {
    local path="$1"
    local size="$2"
    local header="${3:-}"
    local fd="" file_id="" rc=0

    if [ "${SESSION_OWNS_SHM}" = 1 ]; then
        local fd_var="" caller_fd=""
        fd_var="$(caller_shm_fd_var "${path}")" || {
            echo "[qemu-run] ERROR: unsupported caller-owned shared file ${path}" >&2
            return 1
        }
        caller_fd="${!fd_var:-}"
        if ! [[ "${caller_fd}" =~ ^[0-9]+$ ]] || [ "${caller_fd}" -lt 3 ]; then
            echo "[qemu-run] ERROR: ${fd_var} must be an open file descriptor >= 3 for ${path}" >&2
            return 1
        fi
        file_id="$("${HELPER_PYTHON}" -c '
import os, stat, sys
size, header = int(sys.argv[1]), sys.argv[2].encode("ascii")
st = os.fstat(3)
if not stat.S_ISREG(st.st_mode):
    sys.exit(2)
os.ftruncate(3, 0)
if header:
    os.pwrite(3, header, 0)
os.ftruncate(3, size)
print(f"{st.st_dev}:{st.st_ino}")
' "${size}" "${header}" 3>&"${caller_fd}")" || {
            echo "[qemu-run] ERROR: failed to initialize caller-owned ${path} via ${fd_var}=${caller_fd}" >&2
            return 1
        }
        exec {caller_fd}>&-
        if [ -z "${file_id}" ]; then
            echo "[qemu-run] ERROR: failed to record identity for caller-owned ${path}" >&2
            return 1
        fi
        VERIFIED_SHM_PATHS+=("${path}")
        VERIFIED_SHM_IDS+=("${file_id}")
        VERIFIED_SHM_BY_PATH["${path}"]="${file_id}"
        return 0
    fi

    acquire_shm_lock
    DEFER_SIGNALS=1
    if [ -e "${path}" ] || [ -L "${path}" ]; then
        release_shm_lock
        DEFER_SIGNALS=0
        check_pending_signal
        echo "[qemu-run] ERROR: ${path} already exists; stop the other session first" >&2
        return 1
    fi
    set -C
    exec {fd}> "${path}" || rc=$?
    set +C
    if [ "${rc}" -ne 0 ]; then
        release_shm_lock
        DEFER_SIGNALS=0
        check_pending_signal
        echo "[qemu-run] ERROR: failed to reserve ${path} (already exists or not writable)" >&2
        return 1
    fi
    file_id="$(
        trap '' INT TERM
        "${HELPER_PYTHON}" -c '
import os, stat, sys
st = os.fstat(3)
if not stat.S_ISREG(st.st_mode):
    sys.exit(2)
print(f"{st.st_dev}:{st.st_ino}")
' 3>&"${fd}" 2>/dev/null || stat -L -c '%d:%i' /proc/self/fd/3 3>&"${fd}" 2>/dev/null || true
    )"
    if [ -z "${file_id}" ]; then
        if [ ! -L "${path}" ] && [ "/proc/self/fd/${fd}" -ef "${path}" ]; then
            rm -f -- "${path}"
        fi
        exec {fd}<&-
        release_shm_lock
        DEFER_SIGNALS=0
        check_pending_signal
        echo "[qemu-run] ERROR: failed to record ownership for ${path}" >&2
        return 1
    fi
    OWNED_SHM_PATHS+=("${path}")
    OWNED_SHM_FDS+=("${fd}")
    OWNED_SHM_IDS+=("${file_id}")
    VERIFIED_SHM_PATHS+=("${path}")
    VERIFIED_SHM_IDS+=("${file_id}")
    VERIFIED_SHM_BY_PATH["${path}"]="${file_id}"
    release_shm_lock
    DEFER_SIGNALS=0
    check_pending_signal

    "${HELPER_PYTHON}" -c '
import os, stat, sys
size, header = int(sys.argv[1]), sys.argv[2].encode("ascii")
if not stat.S_ISREG(os.fstat(3).st_mode):
    sys.exit(2)
os.ftruncate(3, 0)
if header:
    os.pwrite(3, header, 0)
os.ftruncate(3, size)
' "${size}" "${header}" 3>&"${fd}" || {
        echo "[qemu-run] ERROR: failed to initialize ${path}" >&2
        return 1
    }
}

verify_shm_identities() {
    local i path expected current
    for ((i = 0; i < ${#VERIFIED_SHM_PATHS[@]}; i++)); do
        path="${VERIFIED_SHM_PATHS[i]}"
        expected="${VERIFIED_SHM_IDS[i]}"
        current="$(shm_file_id "${path}" || true)"
        if [ -L "${path}" ] || [ -z "${current}" ] || [ "${current}" != "${expected}" ]; then
            echo "[qemu-run] ERROR: shared file ${path} was replaced before launch; refusing to start consumers" >&2
            return 1
        fi
    done
}

cleanup_owned_shm() {
    local i path fd expected current lock_fd="" lock_rc=0
    local lock_timeout="${OVE_SHM_LOCK_TIMEOUT:-2}"
    if [ "${#OWNED_SHM_PATHS[@]}" -eq 0 ]; then
        return 0
    fi
    if [ -d "${SHM_DIR}" ]; then
        exec {lock_fd}>> "${SHM_LOCK_PATH}" || lock_rc=$?
    else
        lock_rc=1
    fi
    if [ "${lock_rc}" -eq 0 ] && [ -n "${lock_fd}" ]; then
        flock -x -w "${lock_timeout}" 3 3>&"${lock_fd}" 2>/dev/null || lock_rc=$?
    else
        lock_rc=1
    fi
    if [ "${lock_rc}" -ne 0 ]; then
        echo "[qemu-run] ERROR: failed to lock ${SHM_LOCK_PATH} during cleanup; skipping shared-file removal" >&2
        for ((i = ${#OWNED_SHM_FDS[@]} - 1; i >= 0; i--)); do
            fd="${OWNED_SHM_FDS[i]}"
            exec {fd}<&-
        done
        OWNED_SHM_PATHS=()
        OWNED_SHM_FDS=()
        OWNED_SHM_IDS=()
        if [ -n "${lock_fd}" ]; then
            exec {lock_fd}<&-
        fi
        return 0
    fi
    for ((i = ${#OWNED_SHM_PATHS[@]} - 1; i >= 0; i--)); do
        path="${OWNED_SHM_PATHS[i]}"
        fd="${OWNED_SHM_FDS[i]}"
        expected="${OWNED_SHM_IDS[i]}"
        current="$(shm_file_id "${path}" || true)"
        if [ -n "${current}" ] && [ "${current}" = "${expected}" ]; then
            rm -f -- "${path}"
        fi
        exec {fd}<&-
    done
    OWNED_SHM_PATHS=()
    OWNED_SHM_FDS=()
    OWNED_SHM_IDS=()
    flock -u 3 3>&"${lock_fd}" 2>/dev/null || true
    exec {lock_fd}<&-
}

start_timeout_timer() {
    local secs=""
    if [ -z "${QEMU_TIMEOUT}" ]; then
        return 0
    fi
    secs="$("${HELPER_PYTHON}" -c '
import sys
raw = sys.argv[1]
mult = {"s": 1, "m": 60, "h": 3600, "d": 86400}
val = float(raw[:-1]) * mult[raw[-1]] if raw and raw[-1] in mult else float(raw)
print(repr(val))
' "${QEMU_TIMEOUT}")" || {
        echo "[qemu-run] ERROR: invalid --timeout value '${QEMU_TIMEOUT}'" >&2
        return 1
    }
    if [ "${secs}" = "0.0" ]; then
        return 0
    fi
    DEFER_SIGNALS=1
    "${HELPER_PYTHON}" -c '
import sys, time
time.sleep(float(sys.argv[1]))
' "${secs}" &
    TIMEOUT_PID=$!
    record_child "${TIMEOUT_PID}"
    DEFER_SIGNALS=0
    check_pending_signal
}

wait_for_qemu() {
    local done_pid="" rc=0
    if [ -n "${TIMEOUT_PID}" ]; then
        wait -p done_pid -n "${QEMU_PID}" "${TIMEOUT_PID}" || rc=$?
        if [ "${done_pid}" = "${QEMU_PID}" ]; then
            unset "CHILD_START[${QEMU_PID}]"
            QEMU_PID=""
            QEMU_EXIT="${rc}"
            stop_pid "${TIMEOUT_PID}" 0.5
            TIMEOUT_PID=""
        elif [ "${done_pid}" = "${TIMEOUT_PID}" ]; then
            unset "CHILD_START[${TIMEOUT_PID}]"
            TIMEOUT_PID=""
            stop_pid "${QEMU_PID}" 1.0
            QEMU_PID=""
            if [ "${rc}" -eq 0 ]; then
                QEMU_EXIT=124
                echo "ERROR: QEMU timed out after ${QEMU_TIMEOUT}s" >&2
            else
                QEMU_EXIT=1
                echo "[qemu-run] ERROR: timeout supervisor failed (exit ${rc})" >&2
            fi
        else
            stop_pid "${QEMU_PID}" 1.0
            QEMU_PID=""
            stop_pid "${TIMEOUT_PID}" 0.5
            TIMEOUT_PID=""
            QEMU_EXIT=1
        fi
    else
        wait "${QEMU_PID}" || rc=$?
        unset "CHILD_START[${QEMU_PID}]"
        QEMU_PID=""
        QEMU_EXIT="${rc}"
    fi
}

drain_tee() {
    local _
    if [ -z "${TEE_PID}" ]; then
        return 0
    fi
    for _ in {1..20}; do
        if ! child_owned_alive "${TEE_PID}"; then
            break
        fi
        sleep 0.05 2>/dev/null || true
    done
    stop_pid "${TEE_PID}" 0.5
    TEE_PID=""
}

cleanup() {
    if [ "${CLEANING_UP}" -ne 0 ] || [ "${CLEANED_UP}" -ne 0 ]; then
        return 0
    fi
    CLEANING_UP=1
    release_shm_lock
    stop_pid "${TIMEOUT_PID}" 0.5
    TIMEOUT_PID=""
    stop_pid "${QEMU_PID}" 1.0
    QEMU_PID=""
    stop_pid "${TEE_PID}" 0.5
    TEE_PID=""
    stop_pid "${VIEWER_PID}" 0.5
    VIEWER_PID=""
    stop_pid "${NET_BRIDGE_PID}" 0.5
    NET_BRIDGE_PID=""
    stop_pid "${UART_IN_PID}" 0.5
    UART_IN_PID=""
    stop_pid "${UART_OUT_PID}" 0.5
    UART_OUT_PID=""
    if [ -n "${SAVED_TTY}" ]; then
        if [ -n "${STDIN_FD}" ]; then
            stty "${SAVED_TTY}" <&"${STDIN_FD}" 2>/dev/null || true
        else
            stty "${SAVED_TTY}" 2>/dev/null || true
        fi
        SAVED_TTY=""
    fi
    if [ -n "${STDIN_FD}" ]; then
        exec {STDIN_FD}<&-
        STDIN_FD=""
    fi
    cleanup_owned_shm
    if [ -n "${FIFO_DIR}" ] && [ -d "${FIFO_DIR}" ]; then
        rm -rf -- "${FIFO_DIR}"
    fi
    FIFO_DIR=""
    CLEANED_UP=1
    CLEANING_UP=0
}

handle_signal() {
    local sig="$1"
    local rc=143
    if [ "${sig}" = "INT" ]; then
        rc=130
    fi
    if [ "${CLEANING_UP}" -ne 0 ] || [ "${CLEANED_UP}" -ne 0 ]; then
        return 0
    fi
    if [ "${DEFER_SIGNALS}" -ne 0 ]; then
        if [ -z "${PENDING_SIGNAL}" ]; then
            PENDING_SIGNAL="${sig}"
        fi
        return 0
    fi
    SIGNAL_RC="${rc}"
    cleanup
    trap - EXIT INT TERM
    exit "${SIGNAL_RC}"
}

check_pending_signal() {
    local sig="${PENDING_SIGNAL}"
    if [ -n "${sig}" ]; then
        PENDING_SIGNAL=""
        handle_signal "${sig}"
    fi
}

check_dashboard_port() {
    local rc=0 port_owner owner_comm
    "${HELPER_PYTHON}" -c '
import errno, socket, sys

host, port_raw = sys.argv[1], sys.argv[2]
try:
    port = int(port_raw)
except ValueError:
    print(f"ERROR: invalid dashboard port {port_raw!r}.", file=sys.stderr)
    sys.exit(2)
if not (1 <= port <= 65535):
    print(f"ERROR: dashboard port {port} is out of range (1-65535).", file=sys.stderr)
    sys.exit(2)

try:
    infos = socket.getaddrinfo(host, port, 0, socket.SOCK_STREAM, 0, socket.AI_PASSIVE)
except OSError as exc:
    print(f"ERROR: cannot resolve dashboard address {host}:{port}: {exc}", file=sys.stderr)
    sys.exit(2)
if not infos:
    print(f"ERROR: cannot resolve dashboard address {host}:{port}.", file=sys.stderr)
    sys.exit(2)

for family, socktype, proto, _, sockaddr in infos:
    try:
        with socket.socket(family, socktype, proto) as sock:
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            sock.bind(sockaddr)
    except OSError as exc:
        if exc.errno == errno.EADDRINUSE:
            sys.exit(3)
        print(f"ERROR: cannot probe dashboard port {host}:{port}: {exc}", file=sys.stderr)
        sys.exit(2)
' "${DASHBOARD_HOST}" "${DASHBOARD_PORT}" || rc=$?
    if [ "${rc}" -eq 3 ]; then
        port_owner="$(lsof -ti "tcp:${DASHBOARD_PORT}" -sTCP:LISTEN 2>/dev/null | head -1 || true)"
        if [ -n "${port_owner}" ]; then
            owner_comm="$(ps -p "${port_owner}" -o comm= 2>/dev/null || echo unknown)"
            echo "ERROR: dashboard port ${DASHBOARD_PORT} is in use by pid ${port_owner} (${owner_comm})." >&2
        else
            echo "ERROR: dashboard port ${DASHBOARD_PORT} is already in use on ${DASHBOARD_HOST}." >&2
        fi
        echo "       Set OVE_DASHBOARD_PORT=<port> to use another one, or stop that process." >&2
        return 1
    elif [ "${rc}" -ne 0 ]; then
        echo "ERROR: dashboard port availability check failed for ${DASHBOARD_HOST}:${DASHBOARD_PORT}." >&2
        return 1
    fi
}

trap cleanup EXIT
trap 'handle_signal INT' INT
trap 'handle_signal TERM' TERM

if [ "${PERS_MODE}" = headless ]; then
    if [ "${SESSION_OWNS_SHM}" = 1 ]; then
        echo "[qemu-run] ERROR: session_drive needs a dashboard build" >&2
        exit 1
    fi
    # Keep semihosting for SYS_EXIT and UART1 on pollable stdio (e.g. top's 'q').
    PERS_ARGS+=( -semihosting-config enable=on,chardev=c0 -serial stdio )
    # GDB server (enabled by default; --no-gdb turns it off): just opens the port, the firmware
    # still boots normally. Enables turnkey FDPIC source-level debugging via
    # config/scripts/ove-fdpic-gdb.py (`target remote 127.0.0.1:GDB_PORT`
    # then `ove-fdpic-auto <comm> <elf>`).
    if [ "${NO_GDB}" -eq 0 ]; then
        PERS_ARGS+=( -gdb "tcp:127.0.0.1:${GDB_PORT}" )
    fi
    # Guest networking over the same frame rings as the native builds: reserve
    # the ring file and, where TUN exists, the bridge to the TAP device that
    # config/scripts/qemu-net-setup.sh sets up (it reports and exits without one).
    if [ "${NO_NET}" -eq 0 ]; then
        init_shm_file "${NET_PATH}" 131136  # 64B hdr + 2x 64KB rings
        if [ -e "${TUN_DEV}" ]; then
            verify_shm_identities
            DEFER_SIGNALS=1
            OVE_SHM_NET_ID="${VERIFIED_SHM_BY_PATH[${NET_PATH}]:-}" \
                "${VENV_PYTHON}" "${NET_BRIDGE}" --shm "${NET_PATH}" &
            NET_BRIDGE_PID=$!
            record_child "${NET_BRIDGE_PID}"
            DEFER_SIGNALS=0
            check_pending_signal
        fi
    fi
    verify_shm_identities
    exec {STDIN_FD}<&0
    configure_tty
    DEFER_SIGNALS=1
    "${QEMU_BIN}" "${PERS_ARGS[@]}" "${EXTRA_ARGS[@]}" <&"${STDIN_FD}" &
    QEMU_PID=$!
    record_child "${QEMU_PID}"
    DEFER_SIGNALS=0
    check_pending_signal
    start_timeout_timer
    QEMU_EXIT=0
    wait_for_qemu
    cleanup
    trap - EXIT INT TERM
    exit "${QEMU_EXIT}"
fi

if [ "${PERS_MODE}" = dashboard ]; then
    QEMU_ARGS=( "${PERS_ARGS[@]}" )
else
    QEMU_ARGS=(
        -M "${QEMU_MACHINE}"
        -nographic
        -kernel "${ELF}"
        -monitor none
    )
fi

NEED_NET=0
if [ "${NO_NET}" -eq 0 ] && [ -e "${TUN_DEV}" ]; then
    NEED_NET=1
fi

if [ "${HEADLESS}" -eq 0 ]; then
    DASHBOARD_PORT="${OVE_DASHBOARD_PORT:-8081}"
    DASHBOARD_HOST="${OVE_DASHBOARD_HOST:-127.0.0.1}"

    # Check port availability before reserving or initializing any shared files.
    check_dashboard_port

    init_shm_file "${FB_PATH}" 1048576  # 16 B header + sim XRGB8888 (522 KB) or Linux RGB565 (261 KB)
    # Audio shared-memory ringbuffer: 2x ove_sim_audio_ring (32B hdr + 64KB buf each)
    init_shm_file "${AUDIO_PATH}" 131136
    # Plugin events/commands SHM (header 64B + 2x 64KB rings)
    init_shm_file "${SIM_PATH}" 131136
    # Pointer state for the LVGL input device: "INPT" magic, then x, y and
    # pressed, 16 bytes in all.  The bridge writes it, the firmware reads it.
    init_shm_file "${INPUT_PATH}" 16 "INPT"
    if [ "${NEED_NET}" -eq 1 ]; then
        init_shm_file "${NET_PATH}" 131136  # 64B hdr + 2x 64KB rings
    fi

    QEMU_ARGS+=(
        -semihosting-config "enable=on,target=native,arg=${FB_PATH}${PERS_MODE:+,chardev=c0}"
    )

    # Enable the GDB server by default without pausing the firmware at startup.
    if [ "${NO_GDB}" -eq 0 ]; then
        QEMU_ARGS+=( -gdb "tcp:127.0.0.1:${GDB_PORT}" )
    fi

    # Private directory for bridge log, serial, console UART, and QEMU output FIFOs.
    FIFO_DIR="$(mktemp -d "${TMPDIR:-/tmp}/ove-qemu.XXXXXX")"
    LOG_FIFO="${FIFO_DIR}/log"
    SERIAL_FIFO="${FIFO_DIR}/serial"
    UART_PIPE="${FIFO_DIR}/uart"
    QEMU_OUT_FIFO="${FIFO_DIR}/qemu.out"
    mkfifo "${LOG_FIFO}" "${SERIAL_FIFO}" "${UART_PIPE}.in" "${UART_PIPE}.out" "${QEMU_OUT_FIFO}"
    UART_ARGS=()
    for a in "${QEMU_ARGS[@]}"; do
        [ "${a}" = "-nographic" ] || UART_ARGS+=( "${a}" )
    done
    QEMU_ARGS=( "${UART_ARGS[@]}" -display none
                -chardev "pipe,id=uart0,path=${UART_PIPE}" -serial chardev:uart0 )

    # Derive CMake build dir from the workspace for source file indexing:
    #   FreeRTOS: .../build/firmware/
    #   Zephyr:   .../build/firmware/
    #   NuttX:    .../build/nuttx-cmake/
    ELF_DIR="$(dirname "$(realpath "${ELF}")")"
    WS_DIR="${OVE_WS_DIR:-${ELF_DIR}}"
    BUILD_DIR="${WS_DIR}/build/firmware"
    if [ ! -d "${BUILD_DIR}" ]; then
        BUILD_DIR="${WS_DIR}/build/nuttx-cmake"
    fi
    if [ ! -d "${BUILD_DIR}" ]; then
        BUILD_DIR="${WS_DIR}/build"
    fi

    # The ELF and toolchain are always passed: the profiler's symbols and
    # phantom-frame pruning (cross nm/objdump, found next to the gdb) need
    # them with or without a debugger. --gdb-port alone starts the debugger.
    VIEWER_ARGS=( --host "${DASHBOARD_HOST}" --port "${DASHBOARD_PORT}"
                  --log-fd 0 --serial-fd 4 --build-dir "${BUILD_DIR}"
                  --console-fifo "${UART_PIPE}.in"
                  --gdb-toolchain "${ARM_GDB}" --elf-path "${ELF}" )
    # Leave the Linux gdbstub available for FDPIC debugging.
    if [ "${NO_GDB}" -eq 0 ] && [ "${PERS_MODE}" != dashboard ]; then
        VIEWER_ARGS+=( --gdb-port "${GDB_PORT}" )
    elif [ "${NO_GDB}" -eq 0 ]; then
        VIEWER_ARGS+=( --gdbstub-port "${GDB_PORT}" )
    fi

    verify_shm_identities
    DEFER_SIGNALS=1
    OVE_SHM_FB_ID="${VERIFIED_SHM_BY_PATH[${FB_PATH}]:-}" \
    OVE_SHM_AUDIO_ID="${VERIFIED_SHM_BY_PATH[${AUDIO_PATH}]:-}" \
    OVE_SHM_SIM_ID="${VERIFIED_SHM_BY_PATH[${SIM_PATH}]:-}" \
    OVE_SHM_INPUT_ID="${VERIFIED_SHM_BY_PATH[${INPUT_PATH}]:-}" \
        "${VENV_PYTHON}" "${VIEWER}" "${VIEWER_ARGS[@]}" < "${LOG_FIFO}" 4< "${SERIAL_FIFO}" &
    VIEWER_PID=$!
    record_child "${VIEWER_PID}"
    DEFER_SIGNALS=0
    check_pending_signal

    # Terminal keystrokes go to the UART unbuffered and without a local echo
    # (the firmware's shell echoes); ^C still stops the run.
    exec {STDIN_FD}<&0
    configure_tty
    # A background job's default stdin is /dev/null: hand it ours explicitly.
    DEFER_SIGNALS=1
    cat <&"${STDIN_FD}" > "${UART_PIPE}.in" &
    UART_IN_PID=$!
    record_child "${UART_IN_PID}"
    DEFER_SIGNALS=0
    check_pending_signal
    DEFER_SIGNALS=1
    tee -p "${SERIAL_FIFO}" < "${UART_PIPE}.out" &
    UART_OUT_PID=$!
    record_child "${UART_OUT_PID}"
    DEFER_SIGNALS=0
    check_pending_signal

    # Wait for the dashboard HTTP server to be ready before starting QEMU.
    DASHBOARD_PROBE_HOST="${DASHBOARD_HOST}"
    if [ "${DASHBOARD_HOST}" = "0.0.0.0" ]; then
        DASHBOARD_PROBE_HOST="127.0.0.1"
    fi
    for _ in {1..30}; do
        if curl --noproxy '*' -s -o /dev/null "http://${DASHBOARD_PROBE_HOST}:${DASHBOARD_PORT}/" 2>/dev/null; then
            break
        fi
        sleep 0.1
    done
else
    QEMU_ARGS+=(
        -semihosting-config "enable=on,target=native"
    )
    if [ "${NEED_NET}" -eq 1 ]; then
        init_shm_file "${NET_PATH}" 131136  # 64B hdr + 2x 64KB rings
    fi
fi

# Network shared-memory bridge (runs in both headless and non-headless modes)
if [ "${NEED_NET}" -eq 1 ]; then
    verify_shm_identities
    DEFER_SIGNALS=1
    OVE_SHM_NET_ID="${VERIFIED_SHM_BY_PATH[${NET_PATH}]:-}" \
        "${VENV_PYTHON}" "${NET_BRIDGE}" --shm "${NET_PATH}" &
    NET_BRIDGE_PID=$!
    record_child "${NET_BRIDGE_PID}"
    DEFER_SIGNALS=0
    check_pending_signal
fi

# Copy QEMU stdout/stderr to the terminal and the bridge log.
verify_shm_identities
QEMU_EXIT=0
if [ -n "${LOG_FIFO}" ]; then
    DEFER_SIGNALS=1
    tee -p "${LOG_FIFO}" < "${QEMU_OUT_FIFO}" &
    TEE_PID=$!
    record_child "${TEE_PID}"
    DEFER_SIGNALS=0
    check_pending_signal
    DEFER_SIGNALS=1
    "${QEMU_BIN}" "${QEMU_ARGS[@]}" "${EXTRA_ARGS[@]}" > "${QEMU_OUT_FIFO}" 2>&1 &
    QEMU_PID=$!
    record_child "${QEMU_PID}"
    DEFER_SIGNALS=0
    check_pending_signal
else
    exec {STDIN_FD}<&0
    DEFER_SIGNALS=1
    "${QEMU_BIN}" "${QEMU_ARGS[@]}" "${EXTRA_ARGS[@]}" <&"${STDIN_FD}" &
    QEMU_PID=$!
    record_child "${QEMU_PID}"
    DEFER_SIGNALS=0
    check_pending_signal
fi
start_timeout_timer
wait_for_qemu
drain_tee

cleanup
trap - EXIT INT TERM
exit "${QEMU_EXIT}"
