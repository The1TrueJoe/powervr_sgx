#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
#
# A longterm kernel to build powervr_sgx against out of tree:
#
#   lts-kernel.sh SERIES ARCH DIR      -> DIR/linux (configured and built)
#
# SERIES is a line of docs/data/kernels.json (6.12, or its minimum); the newest
# release of it on kernel.org is built, so stable backports show up as they land. ARCH is
# x86_64, i386 or arm. The config is tinyconfig with drm/ci/lts.fragment (and
# lts-arm.fragment); GUEST=1 adds lts-guest.fragment and a bzImage that
# tools/sgxemu/run-guest.sh boots. The helpers the driver selects come from a
# Kconfig symbol added to this copy of the tree only.
set -eu
SERIES=$1
ARCH=$2
OUT=$3
HERE=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$OUT"

VER=$(curl -sfL https://www.kernel.org/releases.json | python3 -c '
import json, sys
s = sys.argv[1]
v = [r["version"] for r in json.load(sys.stdin)["releases"]
     if r["version"] == s or r["version"].startswith(s + ".")]
print(max(v, key=lambda x: [int(p) for p in x.split(".")]) if v else s)' "$SERIES") || VER=$SERIES
# A line no longer on releases.json (the minimum, 6.8): its last release.
if [ "$VER" = "$SERIES" ]; then
	VER=$(curl -sfL "https://cdn.kernel.org/pub/linux/kernel/v${SERIES%%.*}.x/" |
		grep -o "linux-$SERIES\.[0-9]*\.tar\.xz" | sed 's/^linux-//; s/\.tar\.xz$//' | sort -V | tail -1)
	[ -n "$VER" ] || VER=$SERIES
fi
echo "lts-kernel: Linux $VER ($SERIES) for $ARCH"
curl -sfL "https://cdn.kernel.org/pub/linux/kernel/v${VER%%.*}.x/linux-$VER.tar.xz" | tar -xJ -C "$OUT"
L=$OUT/linux
mv "$OUT/linux-$VER" "$L"
echo "$VER" > "$OUT/version"

cat >> "$L/drivers/gpu/drm/Kconfig" <<'KCONFIG'

config PVRSGX_LTS_HELPERS
	tristate "The DRM helpers powervr_sgx selects (out-of-tree CI only)"
	depends on DRM && MMU
	select AUXILIARY_BUS
	select DRM_EXEC
	select DRM_GEM_SHMEM_HELPER
	select DRM_GPUVM
	select DRM_SCHED
	select CRC32
	select FW_LOADER
	select WANT_DEV_COREDUMP

config PVRSGX_LTS_GMA500
	tristate "What the carried gma500 selects (out-of-tree CI only)"
	depends on DRM && X86 && PCI && HAS_IOPORT
	select DRM_KMS_HELPER
	select DRM_CLIENT_SELECTION
	select I2C
	select I2C_ALGOBIT
	select FB_IOMEM_HELPERS if DRM_FBDEV_EMULATION
	select ACPI_VIDEO if ACPI
	select BACKLIGHT_CLASS_DEVICE if ACPI
	select INPUT if ACPI
	select X86_PLATFORM_DEVICES if ACPI
	select ACPI_WMI if ACPI
KCONFIG

case $ARCH in
x86_64 | i386) set -- ARCH="$ARCH" ;;
arm) set -- ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- ;;
*) echo "lts-kernel: x86_64, i386 or arm, not '$ARCH'" >&2; exit 2 ;;
esac
F="$HERE/lts.fragment"
[ "$ARCH" != arm ] || F="$F $HERE/lts-arm.fragment"
[ "$ARCH" = arm ] || F="$F $HERE/lts-x86.fragment"
[ "${GUEST:-0}" != 1 ] || F="$F $HERE/lts-guest.fragment"
make -C "$L" "$@" tinyconfig >/dev/null
# shellcheck disable=SC2086
(cd "$L" && scripts/kconfig/merge_config.sh -m .config $F >/dev/null)
make -C "$L" "$@" olddefconfig >/dev/null
for c in MODULES CRC32 FW_LOADER DRM DRM_EXEC DRM_GEM_SHMEM_HELPER DRM_GPUVM DRM_SCHED AUXILIARY_BUS PM DEBUG_FS; do
	grep -Eq "^CONFIG_$c=[ym]$" "$L/.config" || { echo "lts-kernel: no CONFIG_$c" >&2; exit 1; }
done
[ "$ARCH" != arm ] || grep -q '^CONFIG_OF=y$' "$L/.config" || { echo "lts-kernel: no CONFIG_OF" >&2; exit 1; }
T="vmlinux modules"
[ "${GUEST:-0}" != 1 ] || T="$T bzImage"
# shellcheck disable=SC2086
make -C "$L" "$@" -j"$(nproc)" $T
