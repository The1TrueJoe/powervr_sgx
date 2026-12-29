#!/bin/bash
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
# check.sh BUILD OUTDIR: the state words a read of one mipmap level gets, by value. Each level_read_*
# test's program of the Mesa build BUILD is cut before each smp and run in usse_sim.py at LODs around
# every level's limits; T0, T1 and T2 there must be the bits of sgx2_compile_test.cpp's level_table.
BUILD=${1:?Mesa build directory}
OUT=${2:?output directory}
TOOLS=$(cd "$(dirname "$0")/../.." && pwd)
TEST=$BUILD/src/sgx/compiler/sgx2_compiler_test
DISASM=$BUILD/src/sgx/isa/sgx2-disasm
MAG=0xffc00001 MIN=0x7fe1400 BASE=0x10000
T1=(0xc03e038 0xc01e01b 0xc00e00d 0xc006006 0x7f900001 0x1)
AT=(0 0x4000 0x5000 0x5400 0x7fc00040 0x5550)
LAST=5
mkdir -p "$OUT" || exit 2
bad=0 runs=0
for form in nearest nearest_half linear linear_half; do
	c=$OUT/$form.code
	rm -f "$c" "$c.consts"
	SGX2_TEST_CODE=$c "$TEST" --gtest_filter="*.level_read_$form" > "$OUT/$form.log" 2>&1
	[ -s "$c" ] || { echo "no code for $form"; exit 2; }
	sa=$(awk '$1 == "base" { b = $2; next } { printf "sa%d=%d ", b + $1, $3 }' "$c.consts" 2>/dev/null)
	# (the disassembler takes the words low half first)
	perl -ane 'print pack("L<L<", hex $F[1], hex $F[0])' "$c" > "$OUT/$form.bin"
	k=0
	while read -r line state; do
		head -$((line - 1)) "$c" > "$OUT/$form.$k.code"
		for lod in 0 0.0625 0.4375 0.5 0.5625 0.9375 1 1.25 1.5 1.5625 2 2.5 2.75 3 3.5 3.75 4 4.5 4.625 5; do
			# the level wanted: the nearest (an exact half the lower one), the one reached, or the next
			l=$(awk -v x=$lod -v f=$form -v k=$k -v last=$LAST 'BEGIN {
				if (f ~ /half/ && f ~ /linear/ && x <= 0.5) x = 0
				l = f ~ /linear/ ? int(x) + k : (x <= 0.5 ? 0 : int(x + 0.5) - (int(x + 0.5) == x + 0.5))
				print (l > last ? last : l) }')
			t0=$(awk -v x=$lod -v f=$form 'BEGIN { print (x > (f ~ /half/ ? 0.5 : 0)) }')
			[ "$t0" = 1 ] && t0=$MIN || t0=$MAG
			want=$(printf '%x %x %x' $t0 "${T1[$l]}" $((AT[l] + BASE)))
			got=$(USSE_SIM_B3_AS_SA=1 python3 -I "$TOOLS/usse_sim.py" "$OUT/$form.$k.code" pa0=f:0.25 pa1=f:0.5 pa2=f:$lod $sa \
				--disasm "$DISASM" -o "r$state,r$((state + 1)),r$((state + 2))" 2>&1 |
				awk '{ sub(/^0x/, "", $2); printf "%s%s", (NR > 1 ? " " : ""), $2 }')
			runs=$((runs + 1))
			[ "$got" = "$want" ] || { bad=$((bad + 1)); [ $bad -le 12 ] && echo "$form read $k lod $lod: $got, want $want"; }
		done
		k=$((k + 1))
	done < <("$DISASM" "$OUT/$form.bin" | grep . | awk '$1 ~ /^smp/ { sub(/^r/, "", $4); sub(/,.*/, "", $4); print NR, $4 }')
	[ $k -gt 0 ] || { echo "no reads in $form"; exit 2; }
done
echo "level states: $bad of $runs wrong"
[ $bad = 0 ]
