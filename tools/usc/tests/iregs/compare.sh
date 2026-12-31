#!/bin/bash
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
# compare.sh BUILD OUTDIR [RUNS]: the internal registers' forms against the pair forms, by value.
# The compiler makes a pixel program both ways and keeps the cheaper (s2_better), so an ordinary
# run hides a wrong internal form wherever the pair form wins. Here every sgx2_compiler_test
# program of the Mesa build BUILD is made with them kept (SGX_COMPILER_DEBUG2=iregskeep) and
# without (SGX_COMPILER_DEBUG=noiregs), and usse_sim.py runs both on RUNS random input sets.
# Prints each program that disagrees or that the simulator can't run; fails if any disagrees, or
# if none at all was compared. The simulator has no scheduling, so a right value there is not enough:
# the words of the form with them kept are also checked for the hazards the tablet showed (HAZARD, a
# failure; usse_sim.py --hazards). "flat" are programs whose output never varied over the runs, so
# their agreeing says little. The programs are the tests', not the driver's: one the driver makes
# otherwise (a uniform specialized to an immediate changes the words and their places) needs a test
# that says so, as multi_arg_int_fragment's does.
# FILTER picks the tests, as --gtest_filter does (all of them); JOBS
# sets how many run at once (4).
# A and B, settings of the environment, are the two ways when they are given (pareuse/check.sh).
BUILD=${1:?Mesa build directory}
OUT=${2:?output directory}
RUNS=${3:-30}
TOOLS=$(cd "$(dirname "$0")/../.." && pwd)
TEST=$BUILD/src/sgx/compiler/sgx2_compiler_test
DISASM=$BUILD/src/sgx/isa/sgx2-disasm
[ -x "$TEST" ] && [ -x "$DISASM" ] || { echo "compare.sh: no $TEST or $DISASM" >&2; exit 2; }
A=${A-SGX_COMPILER_DEBUG2=iregskeep} B=${B-SGX_COMPILER_DEBUG=noiregs}
mkdir -p "$OUT/keep" "$OUT/none" || exit 2

one() {
	f=${1//\//_}
	k=$OUT/keep/$f.code n=$OUT/none/$f.code
	rm -f "$k" "$n" "$k.consts" "$n.consts"
	env $A SGX2_TEST_CODE=$k "$TEST" --gtest_filter="$1" > /dev/null 2>&1
	env $B SGX2_TEST_CODE=$n "$TEST" --gtest_filter="$1" > /dev/null 2>&1
	[ -s "$k" ] && [ -s "$n" ] || { echo "nocode $1"; return; }
	cmp -s "$k" "$n" && { echo "same $1"; return; }
	h=$(python3 -I "$TOOLS/usse_sim.py" --hazards "$k" "$DISASM" 2>&1) ||
		{ echo "HAZARD $1: $(echo "$h" | tail -1)"; return; }
	r=$(USSE_SIM_B3_AS_SA=1 python3 -I "$TOOLS/usse_sim.py" --compare "$n" "$k" "$DISASM" \
		"$RUNS" "$n.consts" "$k.consts" 2>&1 | tail -1)
	case "$r" in
	*"one output"*) echo "flat $1" ;;
	*"runs agree"*) echo "agree $1" ;;
	*"outputs differ"*) echo "DISAGREE $1: $r" ;;
	*) echo "notrun $1: $r" ;;
	esac
}
export -f one
export OUT RUNS TOOLS TEST DISASM A B
"$TEST" --gtest_list_tests --gtest_filter="${FILTER:-*}" | awk '/^[^ ]/ { s = $1 } /^  / { print s $1 }' |
	xargs -P "${JOBS:-4}" -I{} bash -c 'one "$1"' _ {} | sort > "$OUT/result.txt"
grep -E "^(DISAGREE|HAZARD|notrun) " "$OUT/result.txt"
awk '{ n[$1]++ } END {
	printf "same %d, agree %d, flat %d, not run %d, no code %d, HAZARD %d, DISAGREE %d\n",
		n["same"], n["agree"], n["flat"], n["notrun"], n["nocode"], n["HAZARD"], n["DISAGREE"]
	exit n["DISAGREE"] + n["HAZARD"] > 0 || n["agree"] == 0 }' "$OUT/result.txt"
