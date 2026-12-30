#!/bin/bash
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
# check.sh BUILD FAKEGPU: varyings the pixel program reads only through sums, differences and
# products by constants (sgx_vary_sum.c: the fragment layout moves that arithmetic into the
# vertex program), by value. varysum.c, built here for this machine, draws once for each case
# through a glvnd Mesa build BUILD of the driver over the fake GPU FAKEGPU. usse_sim.py runs the
# vertex program the draw used on the case's attributes, puts what it wrote where the pixel
# program's iterations deliver it, and runs the pixel program; its color must be what the
# case's fragment shader computes from the attributes, each channel to within one of 255.
# A fragment layout that drops the arithmetic while the vertex program still writes the plain
# varyings (the pixel program reading v0 for v0 + v1) is wrong here. Exit 1 if any is.
BUILD=${1:?Mesa build directory} FAKE=${2:?libfakegpu.so}
HERE=$(cd "$(dirname "$0")" && pwd)
SIM=$HERE/../../usse_sim.py
DISASM=$BUILD/src/sgx/isa/sgx2-disasm
# varysum.c's attributes (varysum_a0, varysum_a1), read as pa4-pa7 and pa8-pa11
VARYSUM_A0="0.2 0.4 0.6 0.8"
VARYSUM_A1="0.1 0.3 0.05 0.15"
COLOR_FULL=255
COLOR_TOLERANCE=1
# the position the vertex program writes first (o0-o3); the varyings' sets follow from o4
POS_REGS=4
T=$(mktemp -d) || exit 2
trap 'command rm -r "$T"' EXIT
printf '{"file_format_version":"1.0.0","ICD":{"library_path":"%s"}}\n' "$BUILD/src/egl/libEGL_mesa.so.0" > "$T/egl.json"
cc -O2 -Wall -o "$T/varysum" "$HERE/varysum.c" -lEGL -lGLESv2 || { echo "varysum.c: not built"; exit 2; }

# the newest program of a stage (vs or fs): the one compiled to the draw's layout
newest() {
	ls "$T/code" | sed -n "s/^$1-\([0-9]*\)\.code\$/\1/p" | sort -n | sed -n "\$s|.*|$T/code/$1-&.code|p"
}
# a program's constants as the simulator's sa inputs
consts() {
	awk '$1 == 65535 { printf "sa%d=%s ", $2, $4 }' "$1.consts"
}

bad=0
# case, what the fragment shader makes of v0 (a) and v1 (b) in perl
while IFS='|' read -r name expr; do
	command rm -rf "$T/code" && mkdir "$T/code"
	env EGL_PLATFORM=surfaceless __EGL_VENDOR_LIBRARY_FILENAMES="$T/egl.json" LIBGL_DRIVERS_PATH="$BUILD/src/gallium/targets/dri" \
		LD_LIBRARY_PATH="$BUILD/src/egl:$BUILD/src/gallium/targets/dri:$BUILD/src/gbm" LD_PRELOAD="$FAKE" \
		MESA_SHADER_CACHE_DISABLE=1 SGX_DEBUG=noop SGX_VARY_DUMP=1 SGX_DUMP_CODE="$T/code" "$T/varysum" "$name" > "$T/log" 2>&1
	sets=$(sed -n 's/^sgx vary: draw .* sets ( \([0-9 ]*\)).*/\1/p' "$T/log" | tail -1)
	vs=$(newest vs) fs=$(newest fs)
	[ -n "$sets" ] && [ -n "$vs" ] && [ -n "$fs" ] || { echo "$name: not drawn"; bad=1; continue; }
	in="pa0=f:0 pa1=f:0 pa2=f:0 pa3=f:1" r=4
	for v in $VARYSUM_A0 $VARYSUM_A1; do in="$in pa$r=f:$v"; r=$((r + 1)); done
	n=0
	for s in $sets; do n=$((n + s)); done
	outs=$(seq -s, $POS_REGS $((POS_REGS - 1 + n)) | sed 's/\([0-9][0-9]*\)/o\1/g')
	# shellcheck disable=SC2086,SC2046
	USSE_SIM_B3_AS_SA=1 python3 -I "$SIM" "$vs" $in $(consts "$vs") --disasm "$DISASM" -o "$outs" --vertex > "$T/vout" 2>&1
	# where set s starts in the outputs, and the pixel program's iterations (the draw's layout,
	# the last before the draw line): set, components, first pa
	pa=$(perl -e 'my ($sets, $vout, $log, $n) = @ARGV; my (@at, %o, @it);
		for (split " ", $sets) { push @at, $n; $n += $_ }
		open F, $vout; while (<F>) { $o{$1} = $2 if /\bo(\d+)\s+(0x[0-9a-f]+)/ } close F;
		open F, $log; while (<F>) { last if /^sgx vary: draw/ && @it;
			@it = () if /iter 0:/; push @it, [$1, $2, $3] if /iter \d+: set (\d+) comps (\d+) pa (\d+) regs \d+ f16 0/ } close F;
		for my $i (@it) { for my $c (0 .. $i->[1] - 1) { my $r = $at[$i->[0]] + $c;
			printf "pa%d=%s ", $i->[2] + $c, defined $o{$r} ? $o{$r} : "0x7fc00000" } }' "$sets" "$T/vout" "$T/log" $POS_REGS)
	# shellcheck disable=SC2086,SC2046
	got=$(USSE_SIM_B3_AS_SA=1 python3 -I "$SIM" "$fs" $pa $(consts "$fs") --disasm "$DISASM" -o o0 2>&1 | tail -1)
	# o0 is the packed color: alpha in its top byte, then red, green, blue
	verdict=$(perl -e 'my ($expr, $av, $bv, $full, $tol, $got) = @ARGV; my @av = split " ", $av; my @bv = split " ", $bv;
		my ($v) = $got =~ /o0 (0x[0-9a-f]+)/ or do { print "no value: $got"; exit };
		my @at = (16, 8, 0, 24); my @bad;
		for my $c (0 .. 3) { local ($a, $b) = ($av[$c], $bv[$c]); my $w = eval $expr;
			$w = $w < 0 ? 0 : $w > 1 ? 1 : $w; $w = int($w * $full + 0.5);
			my $g = hex($v) >> $at[$c] & 255; push @bad, "channel $c $g, not $w" if abs($g - $w) > $tol }
		print @bad ? join(", ", @bad) . " ($v)" : "ok"' "$expr" "$VARYSUM_A0" "$VARYSUM_A1" $COLOR_FULL $COLOR_TOLERANCE "$got")
	[ "$verdict" = ok ] || { bad=1; echo "$name: WRONG: $verdict"; continue; }
	echo "$name: $(echo $sets | wc -w) sets, right"
done <<'EOF'
sum|$a + $b
lin|($a - $b) * 0.5 + 0.25
neg|1.0 - $a
EOF
exit $bad
