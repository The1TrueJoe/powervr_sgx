#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
#
# Builds QEMU 8.2.2's system emulators for ARM and x86-64 with the emulated SGX in them.
#
#   tools/sgxemu/qemu/build-qemu.sh SRC BUILD
#
# SRC is an unpacked qemu-8.2.2 release (https://download.qemu.org/qemu-8.2.2.tar.xz);
# the patch and the device go into it, once. BUILD is where it is built.
# JOBS (default 3) caps the build's parallel jobs. TARGETS (default "arm aarch64 x86_64")
# picks the system emulators to build.
set -eu

die() { echo "build-qemu.sh: $*" >&2; exit 1; }
[ $# -eq 2 ] || die "usage: build-qemu.sh QEMU_SRC BUILD_DIR"
SRC=$(cd "$1" && pwd)
BUILD=$2
HERE=$(cd "$(dirname "$0")" && pwd)
LIB=$(cd "$HERE/.." && pwd)
JOBS=${JOBS:-3}
TARGETS=${TARGETS:-arm aarch64 x86_64}
TARGET_LIST=
PROGRAMS=
for t in $TARGETS; do
	case $t in
	arm | aarch64 | x86_64) ;;
	*) die "unknown target $t (arm, aarch64 or x86_64)" ;;
	esac
	TARGET_LIST=${TARGET_LIST:+$TARGET_LIST,}$t-softmmu
	PROGRAMS="$PROGRAMS qemu-system-$t"
done

[ -f "$SRC/VERSION" ] && [ "$(cat "$SRC/VERSION")" = 8.2.2 ] || die "$SRC is not QEMU 8.2.2"

if [ ! -f "$SRC/hw/misc/sgxemu.c" ]; then
	(cd "$SRC" && patch -p1 < "$HERE/qemu-8.2.2-sgxemu.patch")
fi
# a tree patched before later files were added: their names into its list
for f in pds_sgx544.c sgx544.c sgx544_3d.c sgx544_ta.c sgx544_tex.c usse2_float.c usse2_lowp.c \
	usse2_jit.c usse2_jit_x86.c sgx544_time.c sgx545.c sgx545_ta.c sgx545_3d.c usse1.c \
	usse1_opnd.c usse1_float.c usse1_smp.c usse1_jit.c pds_sgx545.c sgx545_tex.c; do
	if ! grep -q "sgxemu/src/$f" "$SRC/hw/misc/meson.build"; then
		sed -i "s|'sgxemu/src/pds.c',|'sgxemu/src/pds.c', 'sgxemu/src/$f',|" "$SRC/hw/misc/meson.build"
	fi
done
# the device and the library, refreshed every build
cp "$HERE/sgxemu.c" "$SRC/hw/misc/sgxemu.c"
cp "$HERE/sgxemu.h" "$SRC/include/hw/misc/sgxemu.h"
mkdir -p "$SRC/hw/misc/sgxemu/src" "$SRC/hw/misc/sgxemu/include"
cp "$LIB"/src/*.c "$LIB"/src/*.h "$SRC/hw/misc/sgxemu/src/"
cp "$LIB"/include/sgxemu.h "$SRC/hw/misc/sgxemu/include/"

mkdir -p "$BUILD"
cd "$BUILD"
# the displays a --display run can use: VNC always (it needs only pixman), GTK and SDL
# where their development files are installed; no OpenGL (the guest's GL is the SGX's)
if [ ! -f build.ninja ]; then
	"$SRC/configure" --target-list="$TARGET_LIST" \
		--disable-docs --disable-werror --disable-xen --enable-vnc \
		--disable-opengl --disable-spice --disable-capstone --disable-slirp
elif grep -q -- "-Dvnc=disabled" meson-logs/meson-log.txt 2>/dev/null; then
	# a build configured before the displays: turn them on
	meson configure -Dvnc=enabled -Dgtk=auto -Dsdl=auto .
fi
# shellcheck disable=SC2086 # one word a program
ninja -j "$JOBS" $PROGRAMS
echo "built:$PROGRAMS in $BUILD"
