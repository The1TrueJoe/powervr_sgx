#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
#
# Build the whole USSE2 corpus into OUT (outside the repository): the SGX545
# GLSL corpora c1-c3 (tools/isa/corpus), u1 (gen.py); k_mem, gen.py's constant
# family with two constant SAs left (usse2c -x 0x24:0x1f4: 0x1f6 ^ 0x1f4), so
# the constants load from memory; and the rewrite set: gen.py's rewrite bases
# compiled once per integer UniFlex opcode (AND SHL ASR NOT OR SHR XOR,
# usse2c -u 0:OP), into OUT/r_<op>.
#
#   corpus.sh SYSROOT OUT
set -eu
[ $# -eq 2 ] || { echo "usage: $0 SYSROOT OUT" >&2; exit 2; }
here=$(cd "$(dirname "$0")" && pwd)
root=$1 out=$2
mkdir -p "$out"
for c in c1 c2 c3; do
	"$here/run.sh" "$root" "$here/../isa/corpus/$c.glsl" "$out/$c"
done
python3 -I "$here/gen.py" > "$out/u1.glsl"
"$here/run.sh" "$root" "$out/u1.glsl" "$out/u1"
python3 -I "$here/gen.py" --consts > "$out/k.glsl"
X="-x 0x24:0x1f4" "$here/run.sh" "$root" "$out/k.glsl" "$out/k_mem"
python3 -I "$here/gen.py" --rewrite-bases > "$out/rb.glsl"
X="-d" "$here/run.sh" "$root" "$out/rb.glsl" "$out/rb"
for op in and:48 shl:49 asr:50 not:51 or:52 shr:53 xor:54; do
	X="-u 0:${op#*:}" "$here/run.sh" "$root" "$out/rb.glsl" "$out/r_${op%:*}"
done
