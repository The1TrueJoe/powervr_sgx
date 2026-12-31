#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
# Build scangrab: cross-compiled for the armhf install with zig cc's musl
# target (static, so it runs on the board without the kit's loader), plus a
# native build for the host-side tests.
#
#	mesa/tests/scangrab/build-armhf.sh
#
# Needs zig on PATH and the armhf install under $SGX_MESA_BUILD (default
# build/mesa: mesa/build.sh armhf) for its libdrm headers. Output, only ever
# under build/scangrab:
#	build/scangrab/scangrab          armhf, static
#	build/scangrab/scangrab-native   the host's, for --selftest and its own DRM
#	build/scangrab/include/drm/      staged <drm/drm.h> includes for the
#					 ARM build (the armhf libdrm headers
#					 live in usr/include/libdrm/)
set -e
R=$(cd "$(dirname "$0")/../../.." && pwd)
B=${SGX_MESA_BUILD:-$R/build/mesa}
OUT=$R/build/scangrab
I=$B/armhf/install
SRC=$R/mesa/tests/scangrab/scangrab.c

mkdir -p "$OUT/include/drm"
for h in drm.h drm_mode.h drm_fourcc.h; do
	ln -sf "$I/usr/include/libdrm/$h" "$OUT/include/drm/$h"
done

"$R/mesa/cross/zigcc" cc arm-linux-musleabihf -mcpu=cortex_a8 -O2 -Wall \
	-static -I"$OUT/include" \
	"$SRC" -o "$OUT/scangrab"

# the native build picks <drm/drm.h> up from /usr/include/drm
cc -O2 -Wall "$SRC" -o "$OUT/scangrab-native"

echo "build-armhf.sh: $OUT/scangrab (armhf) and $OUT/scangrab-native (the host's)"
