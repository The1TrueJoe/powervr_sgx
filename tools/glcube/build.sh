#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
#
# Build glcube, vkcube's scene in OpenGL ES 3.0:
#
#   tools/glcube/build.sh CUBE_DIR OUT [native|armhf]
#
# CUBE_DIR is Vulkan-Tools' cube directory (cube.c, linmath.h, lunarg.ppm.h): the mesh and its
# texture coordinates are taken from cube.c into OUT's directory (glcube_mesh.h), so glcube draws
# vkcube's own. native links the PC's EGL, GLES and GBM; armhf is zig cc for Debian's armhf glibc,
# against the libraries of a glibc Mesa install for the board ($GL_SYSROOT, with usr/include and
# usr/lib), which the board runs it with (LD_LIBRARY_PATH).
set -eu
CUBE_DIR=$1
OUT=$2
TARGET=${3:-native}
HERE=$(cd "$(dirname "$0")" && pwd)
GEN=$(dirname "$OUT")/glcube-gen-$TARGET

mkdir -p "$GEN"
# the two arrays, as cube.c has them
sed -n '/^static const float g_vertex_buffer_data\[\] = {/,/^};/p;/^static const float g_uv_buffer_data\[\] = {/,/^};/p' \
	"$CUBE_DIR/cube.c" > "$GEN/glcube_mesh.h"
grep -q g_uv_buffer_data "$GEN/glcube_mesh.h" || { echo "glcube: no mesh in $CUBE_DIR/cube.c" >&2; exit 1; }
case $TARGET in
native)
	# pkg-config gives several flags: let them split
	# shellcheck disable=SC2046
	cc -O2 -std=gnu99 -Wall -I"$GEN" -I"$CUBE_DIR" "$HERE/glcube.c" -o "$OUT" \
		$(pkg-config --cflags --libs egl glesv2 gbm libdrm) -lm ;;
armhf)
	: "${GL_SYSROOT:?armhf needs a glibc Mesa install for the board in GL_SYSROOT}"
	zig cc -target arm-linux-gnueabihf.2.38 -mcpu=cortex_a8 -O2 -std=gnu99 -Wall -I"$GEN" -I"$CUBE_DIR" \
		-I"$GL_SYSROOT/usr/include" -I"$GL_SYSROOT/usr/include/libdrm" "$HERE/glcube.c" -o "$OUT" \
		-L"$GL_SYSROOT/usr/lib" -lEGL -lGLESv2 -lgbm -ldrm -lm ;;
*) echo "glcube: target native or armhf" >&2; exit 1 ;;
esac
echo "glcube: $OUT"
