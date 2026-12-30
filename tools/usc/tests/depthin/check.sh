#!/bin/bash
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
# check.sh BUILD FAKEGPU TEST [WxH...]: a rendered depth texture's reads, by value. Each wrap, filter and
# compare of mesa/tests/sgx_gl21_544.c's depthin (TEST, built for this machine) is drawn once through a glvnd
# Mesa build BUILD of the driver over the fake GPU FAKEGPU, its depth read in place (SGX_DEPTH_INPLACE=1, and
# 2: two blocks a row of the image) and from the sampled copy (0), with SGX_DEPTH_PCF off, 1, 2 and unset (the
# default, which filters); and the same for some of the pcf case's (references other than 0.5, from a uniform;
# PCF_SIZES, 24x20 and 64x64). usse_sim.py runs the programs the driver made at coordinates in and out of the
# texture. It models no texture, so sim.pl runs a program up to each read for the coordinate, gives it that
# texel of the memory the state describes, and goes on. The color must be the one worked out from the depths,
# and both ways' the same.
# Exit 1 if any is wrong. JOBS (3) run side by side; PCFS (all four) the SGX_DEPTH_PCF values run, - for unset.
BUILD=${1:?Mesa build directory} FAKE=${2:?libfakegpu.so} TEST=${3:?test program}
shift 3
[ $# -gt 0 ] || set -- 100x60 64x64 33x97
H=$(cd "$(dirname "$0")" && pwd)
export SIM=$H/../../usse_sim.py DISASM=$BUILD/src/sgx/isa/sgx2-disasm
T=$(mktemp -d) || exit 2
trap 'command rm -r "$T"' EXIT
printf '{"file_format_version":"1.0.0","ICD":{"library_path":"%s"}}\n' "$BUILD/src/egl/libEGL_mesa.so.0" > "$T/egl.json"
# the pcf case's tables (sgx_gl21_544.c pcf_ref, pcf_func as depthin's functions), the ones run, and its coordinate
PCF_REF=(0.25 0.5 0.625 0.8125)
PCF_FUNC_DI=(3 4 1 6)
PCF_FUNCS="0 1" PCF_REFS="0 3" PCF_SPAN=1.5 PCF_START=-0.25 PCF_POINTS=16
# SGX_DEPTH_PCF unset (sim.pl PCF_UNSET): the driver's default, SGX_DEPTH_PCF_VAL_DEFAULT
PCF_UNSET=-
PCFS=${PCFS:-0 1 2 $PCF_UNSET}

one() { # SIZE S T F C P PCF [FN R]: FN and R: the pcf case's state of that function and reference, S and T alike
	local d w prog args run=depthin$1 pick="G21_DEPTHIN=$2 $3 $4 $5 $6" ref="" pcfenv="SGX_DEPTH_PCF=$7"
	[ "$7" = "$PCF_UNSET" ] && pcfenv=
	if [ -n "$8" ]; then
		run=pcf$1 pick="G21_PCF=0 $2 $4 $8 $9" ref=${PCF_REF[$9]}
	fi
	d=$(mktemp -d "$T/XXXXXX")
	args=
	for w in 0 1 2; do
		mkdir "$d/$w"
		env -u SGX_DEPTH_PCF EGL_PLATFORM=surfaceless __EGL_VENDOR_LIBRARY_FILENAMES="$T/egl.json" LIBGL_DRIVERS_PATH="$BUILD/src/gallium/targets/dri" \
			LD_LIBRARY_PATH="$BUILD/src/egl:$BUILD/src/gallium/targets/dri:$BUILD/src/gbm" LD_PRELOAD="$FAKE" \
			MESA_SHADER_CACHE_DISABLE=1 SGX_COMPILER_DEBUG2=novarysum SGX_DEPTH_INPLACE=$w $pcfenv \
			"$pick" SGX_DUMP_CODE="$d/$w" "$TEST" "$run" > "$d/$w/log" 2>&1
		# (the last program that reads a texture is the draw's; never and always need no read)
		prog=
		for f in $(cd "$d/$w" && printf "%s\n" fs-*.code | sort -V | grep -x "fs-[0-9]*\.code"); do
			perl -ne '($h, $l) = split; print pack("VV", hex $l, hex $h)' "$d/$w/$f" > "$d/$w/bin"
			"$DISASM" "$d/$w/bin" > "$d/$w/text.$f"
			{ [ "$5" = 0 ] || [ "$5" = 7 ] || grep -q '^smp' "$d/$w/text.$f"; } && prog=$f
		done
		[ -n "$prog" ] || { echo "$*: way $w has no program: $(grep -m1 -i 'compile\|assert' "$d/$w/log")"; return; }
		args="$args $d/$w/$prog"
	done
	# shellcheck disable=SC2086
	if [ -n "$8" ]; then
		SIM_REF=$ref SIM_SPAN=$PCF_SPAN SIM_START=$PCF_START SIM_POINTS=$PCF_POINTS perl "$H/sim.pl" "$1" "$2" "$3" "$4" "$5" "$6" "$7" $args
	else
		perl "$H/sim.pl" "$@" $args
	fi
	command rm -r "$d"
}

for size in "$@"; do
	for pcf in $PCFS; do
		for f in 0 1; do
			[ $pcf != 0 ] && [ $f = 0 ] && continue
			for c in -1 0 1 2 3 4 5 6 7; do
				for p in 0 1; do
					for s in 0 1 2; do
						for t in 0 1 2; do
							[ $s != $t ] && { [ $p = 1 ] || { [ $c != -1 ] && [ $c != 3 ]; }; } && continue
							one "$size" $s $t $f $c $p $pcf &
							while [ "$(jobs -rp | wc -l)" -ge "${JOBS:-3}" ]; do wait -n; done
						done
					done
				done
			done
		done
	done
done > "$T/out"
# the pcf case: a reference other than 0.5 as a uniform, each wrap both ways, two functions, the 2 x 2 filter
# in both forms against the nearest texel
for size in ${PCF_SIZES:-24x20 64x64}; do
	for pcf in $PCFS; do
		for f in 0 1; do
			[ $pcf != 0 ] && [ $f = 0 ] && continue
			for fn in $PCF_FUNCS; do
				for r in $PCF_REFS; do
					for s in 0 1; do
						one "$size" $s $s $f ${PCF_FUNC_DI[$fn]} 0 $pcf $fn $r &
						while [ "$(jobs -rp | wc -l)" -ge "${JOBS:-3}" ]; do wait -n; done
					done
				done
			done
		done
	done
done >> "$T/out"
wait
sort "$T/out" | grep -v ' ok$' | head -40
echo "depthin: $(grep -c ' ok$' "$T/out") of $(wc -l < "$T/out") states right both ways"
! grep -qv ' ok$' "$T/out"
