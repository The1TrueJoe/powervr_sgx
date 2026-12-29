#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
#
# guest-kernel.sh: lay out an x86-64 kernel for the emulator's QEMU guest, with no board
# tree: x86_64_defconfig and kvm_guest.config, powervr_sgx in tree as a module (so the
# DRM helpers it selects are built), and guest-kernel.fragment (9p for run-guest.sh's
# --host-root). Build it with `make bzImage modules`; ci/guest-ci.sh then builds the
# driver out of tree against it, with the emulated IDs.
#
#   tools/sgxemu/ci/guest-kernel.sh LINUX_SRC DRM_DIR
set -eu
SRC=$1
DRM=$2
HERE=$(cd "$(dirname "$0")" && pwd)

rm -rf "$SRC/drivers/gpu/drm/powervr_sgx"
cp -RL "$DRM/powervr_sgx" "$SRC/drivers/gpu/drm/powervr_sgx"
sh "$DRM/ci/compat.sh" "$SRC" "$SRC/drivers/gpu/drm/powervr_sgx"
grep -q powervr_sgx "$SRC/drivers/gpu/drm/Kconfig" ||
	printf '\nsource "drivers/gpu/drm/powervr_sgx/Kconfig"\n' >> "$SRC/drivers/gpu/drm/Kconfig"
grep -q powervr_sgx "$SRC/drivers/gpu/drm/Makefile" ||
	printf '\nobj-$(CONFIG_DRM_POWERVR_SGX) += powervr_sgx/\n' >> "$SRC/drivers/gpu/drm/Makefile"

make -C "$SRC" ARCH=x86_64 x86_64_defconfig
make -C "$SRC" ARCH=x86_64 kvm_guest.config
( cd "$SRC" && ARCH=x86_64 ./scripts/kconfig/merge_config.sh -m .config "$HERE/guest-kernel.fragment" )
make -C "$SRC" ARCH=x86_64 olddefconfig

for want in CONFIG_DRM=y CONFIG_DRM_POWERVR_SGX=m CONFIG_9P_FS=y CONFIG_NET_9P_VIRTIO=y CONFIG_DEVTMPFS=y; do
	grep -qx "$want" "$SRC/.config" || { echo "guest-kernel: $want missing" >&2; exit 1; }
done
