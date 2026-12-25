#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
#
# Lay out an ARMv7 kernel for the Allwinner A31 (SGX544MP2) with powervr_sgx
# in tree:
#
#   a31-kernel.sh <linux source> <drm dir> [extra fragment...]
#
# The config is the kernel's own sunxi_defconfig plus a31.fragment, so any
# kernel the driver targets builds it. It checks that the driver compiles for
# the A31; the modules are not meant to load on a particular board's kernel.
# CROSS_COMPILE defaults to arm-linux-gnueabihf-.
set -eu

SRC=$1
DRM=$2
shift 2
X=${CROSS_COMPILE:-arm-linux-gnueabihf-}

rm -rf "$SRC/drivers/gpu/drm/powervr_sgx"
cp -RL "$DRM/powervr_sgx" "$SRC/drivers/gpu/drm/powervr_sgx"
sh "$DRM/ci/compat.sh" "$SRC" "$SRC/drivers/gpu/drm/powervr_sgx"
grep -q powervr_sgx "$SRC/drivers/gpu/drm/Kconfig" ||
	printf '\nsource "drivers/gpu/drm/powervr_sgx/Kconfig"\n' >> "$SRC/drivers/gpu/drm/Kconfig"
grep -q powervr_sgx "$SRC/drivers/gpu/drm/Makefile" ||
	printf '\nobj-$(CONFIG_DRM_POWERVR_SGX) += powervr_sgx/\n' >> "$SRC/drivers/gpu/drm/Makefile"

make -C "$SRC" ARCH=arm CROSS_COMPILE="$X" sunxi_defconfig
( cd "$SRC" && ARCH=arm CROSS_COMPILE=$X ./scripts/kconfig/merge_config.sh -m .config \
	"$DRM/ci/a31.fragment" "$@" )
make -C "$SRC" ARCH=arm CROSS_COMPILE="$X" olddefconfig

for want in CONFIG_MACH_SUN6I=y CONFIG_DRM_POWERVR_SGX=m CONFIG_DRM_POWERVR_SGX_OF=y \
	    CONFIG_MODVERSIONS=y CONFIG_PM=y CONFIG_DEBUG_FS=y; do
	grep -qx "$want" "$SRC/.config" || { echo "a31-kernel: $want missing" >&2; exit 1; }
done
