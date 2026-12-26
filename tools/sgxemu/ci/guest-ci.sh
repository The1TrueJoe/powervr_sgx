#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
#
# guest-ci.sh: the real kernel driver on the emulated SGX544, in an x86-64 QEMU guest.
# powervr_sgx is built with the emulated IDs (CONFIG_DRM_POWERVR_SGX_EMU), the microkernel
# from ukernel/, and QEMU 8.2.2 with tools/sgxemu's device; then run-guest.sh boots the
# kernel, loads the module and runs powervr_sgx_test's default set (the device queries,
# VMs, contexts and the NULL jobs) on the a31-mp2 profile, or on PROFILE's (ce5300: the
# SGX545, bound as the real CE5300 part).
#
#   tools/sgxemu/ci/guest-ci.sh LINUX TEST [WORK]
#
# LINUX is a built x86-64 kernel tree: its arch/x86/boot/bzImage boots the guest, and the
# driver is built against it out of tree (W=1; any warning fails the run). LINUX_SRC is
# the kernel's source tree when it is not LINUX (an O= build), for drm/ci/compat.sh.
# TEST is a static powervr_sgx_test. WORK (default build-guest) holds what is built.
#
# Needs SGX_ASM (ukernel/sgx-asm.sh), a static busybox (BUSYBOX, or busybox on the PATH),
# QEMU's build dependencies (ninja, glib, pixman, python3-venv), and QEMU_TARBALL or the
# network for QEMU's release. JOBS caps the parallel build jobs (default: every CPU).
# Exit code: run-guest.sh's (0 every test passed, 1 one failed, 2 the guest never got
# there), or 3 if a build failed. GUEST_BUILD_ONLY=1 stops after the builds (QEMU in
# WORK/qemu, the modules in WORK/modules, the microkernel in WORK/ukernel/CORE.fw), for
# ci/guest-deqp.sh to run later; TEST is then not used ("-").
set -eu

QEMU_VERSION=8.2.2
QEMU_URL=https://download.qemu.org/qemu-$QEMU_VERSION.tar.xz
QEMU_SHA256=847346c1b82c1a54b2c38f6edbd85549edeb17430b7d4d3da12620e2962bc4f3
PROFILE=${PROFILE:-a31-mp2}
# the device's trace flags (SGXEMU_TRACE_*): a failed run prints the end of QEMU's log
TRACE=${SGXEMU_GUEST_TRACE:-0}
GUEST_TIMEOUT_S=300

die() { echo "guest-ci.sh: $*" >&2; exit 3; }
[ $# -ge 2 ] || die "usage: guest-ci.sh LINUX TEST [WORK]"
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/../../.." && pwd)
LINUX=$(cd "$1" && pwd)
LINUX_SRC=${LINUX_SRC:-$LINUX}
BUILD_ONLY=${GUEST_BUILD_ONLY:-0}
[ "$BUILD_ONLY" = 1 ] || TEST=$(cd "$(dirname "$2")" && pwd)/$(basename "$2")
mkdir -p "${3:-build-guest}"
W=$(cd "${3:-build-guest}" && pwd)
JOBS=${JOBS:-$(nproc)}
[ -n "${SGX_ASM:-}" ] || die "SGX_ASM is not set (sh ukernel/sgx-asm.sh DIR)"
[ -f "$LINUX/arch/x86/boot/bzImage" ] || die "no $LINUX/arch/x86/boot/bzImage"

echo "guest-ci: QEMU $QEMU_VERSION with the emulated SGX"
if [ ! -x "$W/qemu/qemu-system-x86_64" ]; then
	T=${QEMU_TARBALL:-$W/qemu-$QEMU_VERSION.tar.xz}
	[ -f "$T" ] || curl -sfL -o "$T" "$QEMU_URL" || die "downloading $QEMU_URL"
	echo "$QEMU_SHA256  $T" | sha256sum -c - >/dev/null || die "$T is not QEMU $QEMU_VERSION's release"
	rm -rf "$W/qemu-$QEMU_VERSION"
	tar -C "$W" -xf "$T"
	TARGETS=x86_64 JOBS=$JOBS sh "$TOP/tools/sgxemu/qemu/build-qemu.sh" "$W/qemu-$QEMU_VERSION" "$W/qemu" \
		> "$W/qemu-build.log" 2>&1 || { tail -40 "$W/qemu-build.log"; die "the QEMU build failed"; }
fi

echo "guest-ci: powervr_sgx with CONFIG_DRM_POWERVR_SGX_EMU"
rm -rf "$W/powervr_sgx"
cp -RL "$TOP/drm/powervr_sgx" "$W/powervr_sgx"
sh "$TOP/drm/ci/compat.sh" "$LINUX_SRC" "$W/powervr_sgx" > "$W/compat.log" 2>&1 ||
	{ cat "$W/compat.log"; die "drm/ci/compat.sh failed"; }
make -C "$LINUX" ARCH=x86_64 M="$W/powervr_sgx" CONFIG_DRM_POWERVR_SGX=m CONFIG_DRM_POWERVR_SGX_EMU=y \
	CONFIG_DRM_POWERVR_SGX_SGX535=y \
	W=1 -j"$JOBS" modules > "$W/module.log" 2>&1 || { cat "$W/module.log"; die "the module build failed"; }
if grep -E 'warning:|error:' "$W/module.log"; then
	die "the module built with warnings"
fi
rm -rf "$W/modules" && mkdir -p "$W/modules"
cp "$W/powervr_sgx/powervr_sgx.ko" "$W/modules/"
# the modules powervr_sgx needs, where this kernel has them as modules, and theirs in turn
# (drm_shmem_helper takes drm_kms_helper on kernels with the shmem fbdev): load.txt
# lists them dependencies first
: > "$W/modules/load.txt"
need() {
	grep -qx "$1" "$W/modules/load.txt" && return 0
	set -- "$1" "$(find "$LINUX" -name "$1.ko" -o -name "$(echo "$1" | tr _ -).ko" | head -n 1)"
	[ -n "$2" ] || return 0
	for d in $(modinfo -F depends "$2" | tr , ' '); do
		need "$d"
	done
	cp "$2" "$W/modules/$1.ko"
	echo "$1" >> "$W/modules/load.txt"
}
for d in $(modinfo -F depends "$W/powervr_sgx/powervr_sgx.ko" | tr , ' '); do
	need "$d"
done
echo "guest-ci: modules $(tr '\n' ' ' < "$W/modules/load.txt")"

case $PROFILE in
a31-mp2 | omap4470) CORE=sgx544 ;;
ce5300) CORE=sgx545 ;;
omap3630) CORE=sgx530 ;;
ce4100) CORE=sgx535 ;;
*) die "no microkernel core for profile $PROFILE" ;;
esac
echo "guest-ci: the $CORE microkernel from ukernel/"
mkdir -p "$W/ukernel"
python3 "$TOP/ukernel/build.py" $CORE "$W/ukernel/$CORE.img" "$W/ukernel/$CORE.json" \
	> "$W/ukernel.log" 2>&1 || { cat "$W/ukernel.log"; die "the microkernel build failed"; }
python3 "$TOP/drm/tools/mkukfw.py" "$W/ukernel/$CORE.img" -o "$W/ukernel/$CORE.fw" \
	--manifest "$W/ukernel/$CORE.json" >> "$W/ukernel.log" 2>&1 ||
	{ cat "$W/ukernel.log"; die "packing the microkernel failed"; }
if [ "$BUILD_ONLY" = 1 ]; then
	echo "guest-ci: built in $W"
	exit 0
fi

echo "guest-ci: the guest, profile $PROFILE"
set +e
sh "$TOP/tools/sgxemu/run-guest.sh" --arch x86_64 --profile "$PROFILE" --qemu "$W/qemu" \
	--kernel "$LINUX/arch/x86/boot/bzImage" --modules "$W/modules" \
	--firmware "$W/ukernel/$CORE.fw" --test "$TEST" --timeout "$GUEST_TIMEOUT_S" \
	--trace "$TRACE" --keep "$W/guest-$PROFILE"
RC=$?
if [ $RC != 0 ] && [ -f "$W/guest-$PROFILE/qemu.log" ]; then
	echo "guest-ci: the end of QEMU's log"
	tail -n 300 "$W/guest-$PROFILE/qemu.log"
fi
set -e
echo "guest-ci: run-guest.sh exit $RC"
exit $RC
