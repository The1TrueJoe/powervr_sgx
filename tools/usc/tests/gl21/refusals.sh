#!/bin/bash
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
# refusals.sh BUILD FAKEGPU TEST CASE...: the cases of mesa/tests/sgx_gl21_544.c (TEST, built for this
# machine) through a glvnd Mesa build BUILD of the driver over the fake GPU FAKEGPU
# (tools/usc/fakegpu/fakegpu.c). Nothing is drawn, so the pictures say nothing: a case passes when every
# program and draw was taken, with no refusal, no assert and no crash. Prints a line a case and its
# messages; exit 1 if any case has one.
BUILD=${1:?Mesa build directory} FAKE=${2:?libfakegpu.so} TEST=${3:?test program}
shift 3
T=$(mktemp -d) || exit 2
trap 'command rm -r "$T"' EXIT
printf '{"file_format_version":"1.0.0","ICD":{"library_path":"%s"}}\n' "$BUILD/src/egl/libEGL_mesa.so.0" > "$T/egl.json"
bad=0
for c in "$@"; do
	env EGL_PLATFORM=surfaceless __EGL_VENDOR_LIBRARY_FILENAMES="$T/egl.json" LIBGL_DRIVERS_PATH="$BUILD/src/gallium/targets/dri" \
		LD_LIBRARY_PATH="$BUILD/src/egl:$BUILD/src/gallium/targets/dri:$BUILD/src/gbm" LD_PRELOAD="$FAKE" \
		MESA_SHADER_CACHE_DISABLE=1 SGX_DEBUG=draw timeout 300 "$TEST" "$c" > "$T/log" 2>&1
	x=$?
	grep -aE '^error:|^compile|^link|not drawn|NOT DRAWN|not rendered|not a render target|did not finish|drawn filled|Assertion|incomplete|no framebuffer|has no texture|not a 2D texture' "$T/log" |
		sort | uniq -c | sort -rn | cut -c1-300 > "$T/said"
	# (1: wrong pixels, which is all a fake GPU can give)
	if [ -s "$T/said" ] || [ $x -gt 1 ] || ! grep -q '^RESULT' "$T/log"; then
		echo "$c: refused (exit $x)"
		cat "$T/said"
		bad=1
	else
		echo "$c: taken"
	fi
done
exit $bad
