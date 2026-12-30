#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
#
# mesa/cross/zigcc's shared libraries keep zig's compiler-rt to themselves:
#
#   sh mesa/tests/zigcc/zig-rt-local.sh [TARGET]
#
# Links three small shared libraries through zigcc cc and c++ for TARGET (default
# arm-linux-musleabihf): one that needs compiler-rt helpers (a 64-bit division,
# a float conversion), one that needs none (the map then names symbols the
# library lacks), and one with a version script of its own. Each must link, and
# none may export a compiler-rt or zig libc/libm name; the first two must still
# export their own function. Needs zig and llvm-nm (or nm) on PATH.
set -eu
R=$(cd "$(dirname "$0")/../.." && pwd)
TARGET=${1:-arm-linux-musleabihf}
NM=$(command -v llvm-nm || command -v nm)
D=$(mktemp -d)
trap 'rm -rf "$D"' EXIT
# what must never be exported: the ARM EABI helpers and unwinder stubs, the
# libgcc-style helpers, and a few of zig's libm names
LEAK='^(__aeabi_|__udiv|__div|__mod|__umod|__fix|__float|__extend|__trunc|ceil|floor|fabs|fmin|fmax)'

cat > "$D/rt.c" <<'C'
unsigned long long zrt_div(unsigned long long a, unsigned long long b) { return a / b; }
float zrt_conv(long long v) { return (float)v; }
C
cat > "$D/plain.c" <<'C'
int zrt_plain(int a) { return a + 1; }
C
cat > "$D/own.map" <<'M'
{ global: zrt_div; local: *; };
M

fail=0
check() {	# check NAME WANT: NAME's exports have WANT and no compiler-rt name
	ex=$("$NM" -D --defined-only "$D/$1.so" | awk '{ print $NF }')
	if ! echo "$ex" | grep -qx "$2"; then echo "FAIL $1: $2 not exported"; fail=1; fi
	l=$(echo "$ex" | grep -E "$LEAK" || true)
	if [ -n "$l" ]; then echo "FAIL $1: exports $(echo $l)"; fail=1; else echo "ok $1"; fi
}
link() {	# link NAME SRC [ARGS]
	n=$1 s=$2; shift 2
	"$R/cross/zigcc" $mode "$TARGET" -shared -fPIC -O2 -Wl,--no-undefined -o "$D/$n.so" "$D/$s" "$@" -lm ||
		{ echo "FAIL $n: did not link"; fail=1; return 1; }
}
for mode in cc c++; do	# meson links a library with any C++ in it through c++, where the map once failed
echo "== zigcc $mode"
link rt rt.c && check rt zrt_div
link plain plain.c -Wl,--gc-sections && check plain zrt_plain	# as libGLESv1_CM links
link own rt.c -Wl,--version-script "$D/own.map" && check own zrt_div	# as meson passes it
done
exit $fail
