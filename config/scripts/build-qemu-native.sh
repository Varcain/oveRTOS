#!/bin/bash
# Build a native qemu-system-arm with the patches in config/qemu-native/patches/.
#
# Stock QEMU gives the MPS2-AN500 and AN521 their real 16 MiB of PSRAM.
# Linux profiles that need more run on this build, which accepts a larger
# -m on both.  It uses the release tarball and the browser emulator's
# device list (config/qemu-wasm/mps2.mak), so only the MPS2 boards are
# built, and no optional host features, so the binary needs only glib,
# zlib and libfdt (when the host has it) at run time.
#
# Needs a C compiler, Python 3.9 or later, Ninja, pkg-config and the
# glib-2.0 (2.66 or later) and zlib development files.
#
# Usage: build-qemu-native.sh <qemu-X.Y.Z.tar.xz> <work-dir> <out-dir>
#
#   <work-dir>  scratch space for the extracted source and the build tree
#   <out-dir>   receives qemu-system-arm

set -euo pipefail

TARBALL="${1:?Usage: $0 <qemu-X.Y.Z.tar.xz> <work-dir> <out-dir>}"
WORK="${2:?Usage: $0 <qemu-X.Y.Z.tar.xz> <work-dir> <out-dir>}"
OUT="${3:?Usage: $0 <qemu-X.Y.Z.tar.xz> <work-dir> <out-dir>}"

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
DEVICES="${SCRIPT_DIR}/../qemu-wasm/mps2.mak"
PATCHES=("${SCRIPT_DIR}"/../qemu-native/patches/*.patch)

mkdir -p "${WORK}" "${OUT}"
WORK="$(cd "${WORK}" && pwd)"
OUT="$(cd "${OUT}" && pwd)"
rm -rf "${WORK}/src" "${WORK}/build"
mkdir -p "${WORK}/src" "${WORK}/build"
echo "[qemu-native] extracting $(basename "${TARBALL}")"
tar xf "${TARBALL}" -C "${WORK}/src" --strip-components=1
for p in "${PATCHES[@]}"; do
    echo "[qemu-native] applying $(basename "${p}")"
    patch -d "${WORK}/src" -p1 --forward --quiet < "${p}"
done
cp "${DEVICES}" "${WORK}/src/configs/devices/arm-softmmu/ove-mps2.mak"

cd "${WORK}/build"
../src/configure --target-list=arm-softmmu --without-default-features \
    --without-default-devices --with-devices-arm=ove-mps2 \
    --disable-docs --disable-tools --disable-debug-info
make -j"$(nproc)" qemu-system-arm
# Copy under a temporary name first: ove trusts any qemu-system-arm it finds.
cp qemu-system-arm "${OUT}/qemu-system-arm.tmp"
mv -f "${OUT}/qemu-system-arm.tmp" "${OUT}/qemu-system-arm"
echo "[qemu-native] done: ${OUT}/qemu-system-arm"
