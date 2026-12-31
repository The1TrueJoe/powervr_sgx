#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
# Cross-build the public kmscube for the armhf install (mesa/build.sh armhf):
# EGL on a GBM device over the sun4i-drm display, the SGX544 rendering through
# kmsro (mesa/patches 0004).
#
#   mesa/tests/kmscube/build-armhf.sh [KMSCUBE_SRC]
#
# KMSCUBE_SRC is a clone of https://gitlab.freedesktop.org/mesa/kmscube
# (default build/demos/kmscube). Needs the armhf install under
# $SGX_MESA_BUILD (default build/mesa; it carries libdrm, gbm.pc, egl.pc,
# glesv2.pc), meson, ninja and zig on PATH. Output:
# $SGX_MESA_BUILD/kmscube-armhf/build/kmscube.
set -e
REPO=$(cd "$(dirname "$0")/../../.." && pwd)
B=${SGX_MESA_BUILD:-$REPO/build/mesa}
SRC=${1:-$REPO/build/demos/kmscube}
# our patches to the clone, in order: the option parsing (getopt spins on the
# board's libc) and the diagnostic hooks (environment only); idempotent:
# each is skipped when already applied
for PATCH in "$REPO"/mesa/tests/kmscube/0*.patch; do
	if git -C "$SRC" apply --reverse --check "$PATCH" 2>/dev/null; then
		echo "build-armhf.sh: $(basename "$PATCH") already applied"
	elif git -C "$SRC" apply --check "$PATCH"; then
		git -C "$SRC" apply "$PATCH"
		echo "build-armhf.sh: $(basename "$PATCH") applied to $SRC"
	else
		echo "build-armhf.sh: cannot apply $PATCH to $SRC" >&2
		exit 1
	fi
done
I=$B/armhf/install
K=$B/kmscube-armhf
mkdir -p "$K"
# the armhf cross file, its pkg-config looking only in the install
sed "s|^pkg_config_libdir = .*|pkg_config_libdir = ['$I/usr/lib/pkgconfig']\nsys_root = '$I'|" \
	"$B/armhf/cross.ini" > "$K/cross.ini"
[ -f "$K/build/build.ninja" ] ||
	meson setup "$K/build" "$SRC" --cross-file "$K/cross.ini" --buildtype=release -Dgstreamer=disabled
ninja -j4 -C "$K/build"
echo "build-armhf.sh: $K/build/kmscube"
