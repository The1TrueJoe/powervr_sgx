#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
# check.sh BUILD: a texel's second register (its blue and alpha) unpacked from a temporary other than
# r0, by value. The move from F16 takes its register from two fields (usse2-isa.md), and a compiler
# that puts the same pair in both reads the register beside the copy: the program of
# sgx2_compile_test.texture_f16_unpack_source_number, red times alpha, then loses alpha. BUILD is the
# Mesa build directory.
set -u
BUILD=${1:?Mesa build directory}
TOOLS=$(cd "$(dirname "$0")/../.." && pwd)
CODE=$(mktemp) || exit 2
trap 'rm -f "$CODE"' EXIT
SGX2_TEST_CODE=$CODE "$BUILD/src/sgx/compiler/sgx2_compiler_test" \
	--gtest_filter='sgx2_compile_test.texture_f16_unpack_source_number' > /dev/null 2>&1
[ -s "$CODE" ] || { echo "f16src: no program" >&2; exit 2; }
# the texel's halves: red 0.75, green 0.25; blue 0.125, alpha 0.5
got=$(python3 -I "$TOOLS/usse_sim.py" "$CODE" pa0=0x34003a00 pa1=0x38003000 -o o0 \
	--disasm "$BUILD/src/sgx/isa/sgx2-disasm")
want=0xff600000	# red 0.375 as 96, alpha 1
case "$got" in
*"$want"*) echo "f16src: pass ($got)" ;;
*) echo "f16src: FAIL: want $want, got $got"; exit 1 ;;
esac
