#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
#
# run-ci.sh: libsgxemu's headless check, with no hardware, display or QEMU.
#
#   tools/sgxemu/ci/run-ci.sh
#
# Always: build the library and libfakegpu-emu, then the unit tests.
# With SGXEMU_CI_DEQP=DIR (a dEQP build: DIR/deqp-gles2) and SGXEMU_CI_GL=LIBDIR (the
# GLES driver's lib dir, built with the SGX544's Gallium driver): the cases in
# deqp-gles2-cases.txt must end as deqp-gles2-expected.csv says, which is the tablet's
# result for each. SGXEMU_CI_DEQP_TABLET=CSV (a tablet run's results.csv files joined:
# "case,Status" lines) takes that run's cases and results instead, so the list is the
# tablet's own: a case is agreement only when both ended with the same status, and a case
# the emulator did not end counts against it.
# The list runs with the library's default (the code cache, SGXEMU_JIT=2), then its first
# SGXEMU_CI_DEQP_SMOKE cases (default 30) again with the interpreter alone (SGXEMU_JIT=0).
#
# Exits 0 when every check that ran passed. A missing optional input is skipped, and the
# run says so. O=DIR builds outside the tree (default build-ci).
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/.." && pwd)
O=${O:-$TOP/build-ci}
FAILS=0
note() { printf '%s\n' "ci: $*"; }
bad() { note "FAIL $*"; FAILS=$((FAILS + 1)); }

note "build in $O"
make -s -C "$TOP" O="$O" all fakegpu "$O/sgxemu-float-test" "$O/sgxemu-lowp-test" "$O/sgxemu-jit-test" \
	"$O/sgxemu-usse1-test" "$O/sgxemu-usse1-float-test" "$O/sgxemu-sgx545-ta-test" \
	"$O/sgxemu-sgx545-3d-test" "$O/sgxemu-usse1-jit-test" || { bad build; exit 1; }
for t in sgxemu-test sgxemu-float-test sgxemu-lowp-test sgxemu-jit-test sgxemu-usse1-test \
	sgxemu-usse1-float-test sgxemu-sgx545-ta-test sgxemu-sgx545-3d-test sgxemu-usse1-jit-test; do
	out=$("$O/$t" | tail -n 1)
	case "$out" in
	*" 0 failed" | *" 0 failures") note "$t: $out" ;;
	*) bad "$t: $out" ;;
	esac
done
LIB=$O/libfakegpu-emu.so

if [ -n "${SGXEMU_CI_DEQP:-}" ] && [ -n "${SGXEMU_CI_GL:-}" ]; then
	Q=$O/deqp-gles2.qpa
	EXP=$HERE/deqp-gles2-expected.csv
	CASES=$HERE/deqp-gles2-cases.txt
	if [ -n "${SGXEMU_CI_DEQP_TABLET:-}" ]; then
		EXP=$O/deqp-gles2-tablet.csv
		grep '^dEQP-GLES2\.' "$SGXEMU_CI_DEQP_TABLET" | LC_ALL=C sort -t, -k1,1 -u > "$EXP"
		CASES=$O/deqp-gles2-tablet-cases.txt
		cut -d, -f1 "$EXP" > "$CASES"
	fi
	(cd "$SGXEMU_CI_DEQP" && SGXEMU_QUIET=1 LD_PRELOAD="$LIB" LD_LIBRARY_PATH="$SGXEMU_CI_GL" \
	 EGL_PLATFORM=surfaceless timeout "${SGXEMU_CI_DEQP_TIMEOUT:-3600}" ./deqp-gles2 \
	 --deqp-caselist-file="$CASES" --deqp-surface-type=pbuffer \
	 --deqp-gl-config-name=rgba8888d24s8ms0 --deqp-surface-width=256 \
	 --deqp-surface-height=256 --deqp-log-filename="$Q" --deqp-log-images=disable \
	 --deqp-log-shader-sources=disable > "$O/deqp-gles2.log" 2>&1)
	awk '/^#beginTestCaseResult /{c=$2} /<Result StatusCode=/{match($0,/StatusCode="[A-Za-z]*"/); print c "," substr($0, RSTART + 12, RLENGTH - 13)}' \
		"$Q" | LC_ALL=C sort > "$O/deqp-gles2.csv"
	LC_ALL=C sort "$EXP" > "$O/deqp-gles2-expected.sorted"
	# each case once: case,emulator,tablet (Missing where one side has no result)
	LC_ALL=C join -t, -a1 -a2 -e Missing -o 0,1.2,2.2 "$O/deqp-gles2.csv" \
		"$O/deqp-gles2-expected.sorted" > "$O/deqp-gles2-join.csv"
	same=$(awk -F, '$2 == $3' "$O/deqp-gles2-join.csv" | wc -l)
	diffs=$(awk -F, '$2 != $3' "$O/deqp-gles2-join.csv" | wc -l)
	if [ "$diffs" = 0 ]; then
		note "dEQP-GLES2: $same cases as the tablet ended them"
	else
		bad "dEQP-GLES2: $same cases as the tablet ended them, $diffs not (emulator / tablet):"
		awk -F, '$2 != $3 { print "ci:   " $2 " / " $3 }' "$O/deqp-gles2-join.csv" | sort | uniq -c
		note "the cases: awk -F, '\$2 != \$3' $O/deqp-gles2-join.csv"
	fi
	# the interpreter alone (SGXEMU_JIT=0) on the list's first cases: the reference the code
	# cache is checked against must keep working while the default runs the cache
	SMOKE=${SGXEMU_CI_DEQP_SMOKE:-30}
	head -n "$SMOKE" "$CASES" > "$O/deqp-gles2-smoke.txt"
	(cd "$SGXEMU_CI_DEQP" && SGXEMU_JIT=0 SGXEMU_QUIET=1 LD_PRELOAD="$LIB" LD_LIBRARY_PATH="$SGXEMU_CI_GL" \
	 EGL_PLATFORM=surfaceless timeout "${SGXEMU_CI_DEQP_TIMEOUT:-3600}" ./deqp-gles2 \
	 --deqp-caselist-file="$O/deqp-gles2-smoke.txt" --deqp-surface-type=pbuffer \
	 --deqp-gl-config-name=rgba8888d24s8ms0 --deqp-surface-width=256 \
	 --deqp-surface-height=256 --deqp-log-filename="$O/deqp-gles2-smoke.qpa" --deqp-log-images=disable \
	 --deqp-log-shader-sources=disable > "$O/deqp-gles2-smoke.log" 2>&1)
	awk '/^#beginTestCaseResult /{c=$2} /<Result StatusCode=/{match($0,/StatusCode="[A-Za-z]*"/); print c "," substr($0, RSTART + 12, RLENGTH - 13)}' \
		"$O/deqp-gles2-smoke.qpa" | LC_ALL=C sort > "$O/deqp-gles2-smoke.csv"
	LC_ALL=C join -t, -a1 -e Missing -o 0,1.2,2.2 "$O/deqp-gles2-smoke.csv" \
		"$O/deqp-gles2-expected.sorted" > "$O/deqp-gles2-smoke-join.csv"
	smoke=$(wc -l < "$O/deqp-gles2-smoke.csv")
	diffs=$(awk -F, '$2 != $3' "$O/deqp-gles2-smoke-join.csv" | wc -l)
	if [ "$smoke" = "$SMOKE" ] && [ "$diffs" = 0 ]; then
		note "dEQP-GLES2, the interpreter alone: $smoke cases as the tablet ended them"
	else
		bad "dEQP-GLES2, the interpreter alone: $smoke of $SMOKE cases ended, $diffs not as the tablet: $O/deqp-gles2-smoke-join.csv"
	fi
else
	note "skip dEQP-GLES2 (no SGXEMU_CI_DEQP and SGXEMU_CI_GL)"
fi

[ "$FAILS" = 0 ] && note "all checks passed" && exit 0
note "$FAILS checks failed"
exit 1
