#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
#
# run-ci.sh: libsgxemu's headless check, with no hardware, display or QEMU.
#
#   tools/sgxemu/ci/run-ci.sh [--update]
#
# Always: build the library and libfakegpu-emu, then the unit tests.
# With SGXEMU_CI_VK=DIR (a build of the Vulkan driver: DIR/sgx_vk544 and the ICD in
# SGXV_ICD): each case in vk-cases.txt must print "RESULT <case> pass", and the frame it
# leaves must match its reference image's checksum in ref-images.sha256 (a case marked
# "noframe" in vk-cases.txt draws nothing), and its CHECK lines (a CRC of the pixels it read back) must
# be the ones the tablet printed, in vk-checks.txt. --update writes the image checksums again
# (after a change you have checked by eye: the frames stay in $O/frames).
# With SGXEMU_CI_DEQP=DIR (a dEQP build: DIR/deqp-gles2) and SGXEMU_CI_GL=LIBDIR (the GLES
# driver's lib dir, built with the SGX544's Gallium driver): the cases in deqp-gles2-cases.txt must end as deqp-gles2-expected.csv
# says, which is the tablet's result for each. SGXEMU_CI_DEQP_TABLET=CSV (a tablet run's
# results.csv files joined: "case,Status" lines) takes that run's cases and results instead,
# so the list is the tablet's own: a case is agreement only when both ended with the same
# status, and a case the emulator did not end counts against it.
# The list runs with the library's default (the code cache, SGXEMU_JIT=2), then its first
# SGXEMU_CI_DEQP_SMOKE cases (default 30) again with the interpreter alone (SGXEMU_JIT=0).
# With SGXEMU_CI_DEQP3=DIR (DIR/deqp-gles3) and SGXEMU_CI_GL3=LIBDIR (a GLES driver with ES 3.0,
# default SGXEMU_CI_GL): each case in deqp-gles3-cases.txt, one case a run as on the tablet
# with SGX_ES3=1, Mesa's 3.0 override and SGX_NATIVE_INTS=1, must end as
# deqp-gles3-expected.csv says. (Here a batch stopped after its first case until the emulator
# had occlusion queries, DRM_POWERVR_SGX_EXT_VIS_RESULTS, which dEQP's state reset needs.)
# With SGXEMU_CI_GL21=PROG (sgx_gl21_544 built against SGXEMU_CI_GL3): each case in
# gl21-cases.txt, with the same ES 3.0 settings and the line's own after its name (VAR=value
# words), must print "RESULT <case> pass".
#
# Exits 0 when every check that ran passed. A missing optional input is skipped, and the
# run says so. O=DIR builds outside the tree (default build-ci).
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/.." && pwd)
O=${O:-$TOP/build-ci}
UPDATE=0
[ "${1:-}" = "--update" ] && UPDATE=1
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

if [ -n "${SGXEMU_CI_VK:-}" ]; then
	mkdir -p "$O/frames"
	REF=$HERE/ref-images.sha256
	NEW=$O/ref-images.sha256
	: > "$NEW"
	while read -r c how; do
		case "$c" in '#'* | '') continue ;; esac
		d=$O/frames/$c
		rm -rf "$d" && mkdir -p "$d"
		out=$(cd "$SGXEMU_CI_VK" && SGXEMU_QUIET=1 SGXEMU_DUMP="$d" LD_PRELOAD="$LIB" \
		      timeout 300 ./sgx_vk544 "$c" 2>&1 < /dev/null)
		res=$(printf '%s\n' "$out" | grep '^RESULT')
		case "$res" in
		"RESULT $c pass"*) note "vk $c: pass" ;;
		*) bad "vk $c: ${res:-no result}" ;;
		esac
		got=$(printf '%s\n' "$out" | grep '^CHECK ' | cut -d' ' -f2-)
		want=$(awk -v c="$c" '$1 == c { print $2 " " $3 }' "$HERE/vk-checks.txt")
		[ "$got" = "$want" ] || bad "vk $c: CHECK [$got], the tablet's [$want]"
		[ "$how" = noframe ] && continue
		last=$(ls "$d"/render-*.ppm 2>/dev/null | tail -n 1)
		[ -n "$last" ] || { bad "vk $c: no frame dumped"; continue; }
		sum=$(sha256sum "$last" | cut -d' ' -f1)
		echo "$sum  $c" >> "$NEW"
		if [ "$UPDATE" = 0 ]; then
			want=$(awk -v c="$c" '$2 == c { print $1 }' "$REF" 2>/dev/null)
			if [ -z "$want" ]; then
				bad "vk $c: no reference image (run with --update once it looks right)"
			elif [ "$want" != "$sum" ]; then
				bad "vk $c: the frame differs from its reference ($last)"
			fi
		fi
	done < "$HERE/vk-cases.txt"
	[ "$UPDATE" = 1 ] && cp "$NEW" "$REF" && note "references written to $REF"
else
	note "skip the Vulkan cases (no SGXEMU_CI_VK)"
fi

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

GL3=${SGXEMU_CI_GL3:-${SGXEMU_CI_GL:-}}
ES3_ENV="SGX_ES3=1 MESA_GLES_VERSION_OVERRIDE=3.0 SGX_NATIVE_INTS=1"
if [ -n "${SGXEMU_CI_DEQP3:-}" ] && [ -n "$GL3" ]; then
	: > "$O/deqp-gles3.csv"
	n=0
	for c in $(grep -v '^#' "$HERE/deqp-gles3-cases.txt"); do
		n=$((n + 1))
		echo "$c" > "$O/deqp-gles3-one.txt"
		(cd "$SGXEMU_CI_DEQP3" && env $ES3_ENV SGXEMU_QUIET=1 LD_PRELOAD="$LIB" LD_LIBRARY_PATH="$GL3" \
		 EGL_PLATFORM=surfaceless timeout 600 ./deqp-gles3 --deqp-caselist-file="$O/deqp-gles3-one.txt" \
		 --deqp-surface-type=pbuffer --deqp-gl-config-name=rgba8888d24s8ms0 \
		 --deqp-surface-width=256 --deqp-surface-height=256 --deqp-log-filename="$O/deqp-gles3.qpa" \
		 --deqp-log-images=disable --deqp-log-shader-sources=disable > "$O/deqp-gles3.log" 2>&1 < /dev/null)
		awk '/^#beginTestCaseResult /{c=$2} /<Result StatusCode=/{match($0,/StatusCode="[A-Za-z]*"/); print c "," substr($0, RSTART + 12, RLENGTH - 13)}' \
			"$O/deqp-gles3.qpa" >> "$O/deqp-gles3.csv"
	done
	LC_ALL=C sort -o "$O/deqp-gles3.csv" "$O/deqp-gles3.csv"
	grep -v '^#' "$HERE/deqp-gles3-expected.csv" | LC_ALL=C sort > "$O/deqp-gles3-expected.sorted"
	LC_ALL=C join -t, -a1 -a2 -e Missing -o 0,1.2,2.2 "$O/deqp-gles3.csv" \
		"$O/deqp-gles3-expected.sorted" > "$O/deqp-gles3-join.csv"
	same=$(awk -F, '$2 == $3' "$O/deqp-gles3-join.csv" | wc -l)
	diffs=$(awk -F, '$2 != $3' "$O/deqp-gles3-join.csv" | wc -l)
	if [ "$diffs" = 0 ]; then
		note "dEQP-GLES3: $same of $n cases as the tablet ended them"
	else
		bad "dEQP-GLES3: $same of $n cases as the tablet ended them, $diffs not: awk -F, '\$2 != \$3' $O/deqp-gles3-join.csv"
	fi
else
	note "skip dEQP-GLES3 (no SGXEMU_CI_DEQP3, or no SGXEMU_CI_GL3 / SGXEMU_CI_GL)"
fi
if [ -n "${SGXEMU_CI_GL21:-}" ] && [ -n "$GL3" ]; then
	grep -v '^#' "$HERE/gl21-cases.txt" > "$O/gl21-cases"
	while read -r c case_env; do
		[ -n "$c" ] || continue
		res=$(env $ES3_ENV $case_env SGXEMU_QUIET=1 LD_PRELOAD="$LIB" LD_LIBRARY_PATH="$GL3" EGL_PLATFORM=surfaceless \
		      timeout 300 "$SGXEMU_CI_GL21" "$c" 2>&1 < /dev/null | grep '^RESULT')
		case "$res" in
		"RESULT $c pass"*) note "gl21 $c: pass" ;;
		*) bad "gl21 $c: ${res:-no result}" ;;
		esac
	done < "$O/gl21-cases"
else
	note "skip sgx_gl21_544 (no SGXEMU_CI_GL21, or no SGXEMU_CI_GL3 / SGXEMU_CI_GL)"
fi

[ "$FAILS" = 0 ] && note "all checks passed" && exit 0
note "$FAILS checks failed"
exit 1
