#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
#
# Build sgx_apibench544 (mesa/tests/sgx_apibench544.c):
#
#   mesa/tests/sgx_apibench544.sh MESA_INSTALL OUT [native|armhf]
#
# The Vulkan scenes' GLSL (mesa/tests/apibench/*.vert, *.frag) through glslc into OUT's directory
# (apibench_spv.h, a uint32_t array spv_NAME_STAGE each); MESA_INSTALL the Mesa install whose EGL,
# GLESv2 and headers it links (armhf: the musl build's usr, zig cc; native: the PC's cc). The Vulkan
# headers: $VK_INCLUDE, by default the Mesa tree's include beside the install (mk.sh's layout).
set -eu
INST=$1
OUT=$2
TARGET=${3:-armhf}
HERE=$(cd "$(dirname "$0")" && pwd)
GEN=$(dirname "$OUT")/apibench-gen
mkdir -p "$GEN"
: > "$GEN/apibench_spv.h"
for s in cube.vert cube.frag quad.vert jelly.frag draw.vert draw.frag; do
	name=spv_$(echo "$s" | tr . _)
	glslc -O -mfmt=num "$HERE/apibench/$s" -o "$GEN/$s.num"
	{ echo "static const uint32_t ${name}[] = {"; cat "$GEN/$s.num"; echo "};"; } >> "$GEN/apibench_spv.h"
done
case $TARGET in
armhf)
	zig cc -target arm-linux-musleabihf -mcpu=cortex_a8 -O2 -I"$GEN" -I"$INST/include" -I"${VK_INCLUDE:-$INST/../../../mesa-26.2.5/include}" "$HERE/sgx_apibench544.c" \
		-L"$INST/lib" -Wl,--no-as-needed -lEGL -lGLESv2 -ldrm -ldl -lm -o "$OUT" ;;
native)
	cc -O2 -I"$GEN" -I"$INST/include" -I"${VK_INCLUDE:-$INST/../../../mesa-26.2.5/include}" "$HERE/sgx_apibench544.c" -L"$INST/lib" -lEGL -lGLESv2 -ldl -lm -o "$OUT" ;;
esac
