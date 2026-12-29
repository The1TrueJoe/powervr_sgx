#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
#
# powervr_sgx built as powervr-sgx-dkms builds it, against a kernel tree:
#
#   lts-module.sh LINUX ARCH [--cedarview]
#
# The DKMS tree from drm/dkms/mkdkms.sh, its PRE_BUILD (compat.sh) and its
# make line, with W=1. A warning or error in the driver's own files fails it,
# and so does a symbol the kernel doesn't export (modpost).
set -eu
L=$(cd "$1" && pwd)
ARCH=$2
OPT=${3:-}
HERE=$(cd "$(dirname "$0")" && pwd)
W=$(mktemp -d)
T=$(sh "$HERE/../dkms/mkdkms.sh" $OPT 0.0.0-lts "$W")
case $ARCH in
x86_64 | i386) set -- ARCH="$ARCH" ;;
arm) set -- ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- ;;
esac
# dkms.conf's MAKE[0] options for --cedarview
[ "$OPT" != --cedarview ] || set -- "$@" CONFIG_DRM_POWERVR_SGX_GMA500=y CONFIG_DRM_GMA500=m KCFLAGS=-DCONFIG_DRM_POWERVR_SGX_GMA500=1
(cd "$T" && sh ./compat.sh "$L" .)
make -C "$L" "$@" M="$T" CONFIG_DRM_POWERVR_SGX=m W=1 -k -j"$(nproc)" modules > "$W/build.log" 2>&1 ||
	{ cat "$W/build.log"; exit 1; }
cat "$W/build.log"
if grep -E '(pvrsgx_[a-z0-9_]+|powervr_sgx[a-z0-9_]*|gma500_sgx)\.[ch]:[0-9]+:[0-9]+: (warning|error):' "$W/build.log"; then
	echo "lts-module: the driver built with warnings on $(cat "$L/include/config/kernel.release")" >&2
	exit 1
fi
[ -f "$T/powervr_sgx.ko" ]
[ "$OPT" != --cedarview ] || [ -f "$T/gma500/gma500_gfx.ko" ]
modinfo "$T/powervr_sgx.ko" | grep -E "^(vermagic|import_ns|alias):" | head -8 || true
