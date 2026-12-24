#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
#
# baseline.sh MESA_LIBDIR [ROUNDS]: the short perf baseline (docs/PERF.md
# "The standing baseline"), on a CE5300 board, EGL surfaceless, nothing else
# using the GPU. Needs sgx_perfmicro, sgx_es2gears and sgx_bigscene beside it.
#
#   micro-*     sgx_perfmicro -c at 720x480, 5 s a test: fps
#   es2gears    sgx_es2gears -p 720 480 -n 1500 (default EGL platform): fps
#   bigscene    sgx_bigscene 120000 8: ms a frame, median of frames 1-7
#               (a frame several times the parameter buffer: partial renders)
#
# Prints one "name value" line per measure and round, then the medians, and
# the job timeouts the kernel logged during the run (0 or the run is void).
set -u
LIB=$1
ROUNDS=${2:-3}
HERE=$(cd "$(dirname "$0")" && pwd)
export LD_LIBRARY_PATH=$LIB EGL_PLATFORM=surfaceless
OUT=$(mktemp)
T0=$(dmesg | grep -c 'job timed out')

med() { sort -n | awk '{a[NR]=$1} END {print (NR % 2) ? a[(NR + 1) / 2] : (a[NR / 2] + a[NR / 2 + 1]) / 2}'; }

for r in $(seq "$ROUNDS"); do
	"$HERE/sgx_perfmicro" -c -s 5 -w 720 -h 480 |
		awk -F'[: ]+' '/^(fill|fill-blend|tex|verts|rows):/ {print "micro-" $1, $2}' >>"$OUT"
	(unset EGL_PLATFORM; "$HERE/sgx_es2gears" -p 720 480 -n 1500) |
		awk '/FPS/ {for (i = 1; i <= NF; i++) if ($i == "FPS") print "es2gears", $(i - 1)}' >>"$OUT"
	"$HERE/sgx_bigscene" 120000 8 |
		awk '/^frame / {n++; if (n > 1) print $3}' |
		med | sed 's/^/bigscene /' >>"$OUT"
done
cat "$OUT"
echo "--- medians of $ROUNDS"
for m in micro-fill micro-fill-blend micro-tex micro-verts micro-rows es2gears bigscene; do
	printf '%s %s\n' "$m" "$(awk -v m=$m '$1 == m {print $2}' "$OUT" | med)"
done
echo "timeouts $(($(dmesg | grep -c 'job timed out') - T0))"
rm -f "$OUT"
