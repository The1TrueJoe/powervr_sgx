#!/bin/bash
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
# check.sh BUILD FAKEGPU TEST: varyings from the vertex program to the pixel program, by value. Each pair of
# stages of the varyfit case of mesa/tests/sgx_gl21_544.c (TEST, built for this machine), and the two-sided
# one, is drawn once through a glvnd Mesa build BUILD of the driver over the fake GPU FAKEGPU. usse_sim.py
# runs the vertex program the draw used on the case's attributes, puts what it wrote where the pixel
# program's iterations deliver it, and runs the pixel program once for each input component, with that
# component's weight one and the others zero. The result must be the component's own value: value k is
# (k + 1) * 10 of 255. Exit 1 if any is wrong.
BUILD=${1:?Mesa build directory} FAKE=${2:?libfakegpu.so} TEST=${3:?test program}
SIM=$(cd "$(dirname "$0")/../.." && pwd)/usse_sim.py
DISASM=$BUILD/src/sgx/isa/sgx2-disasm
T=$(mktemp -d) || exit 2
trap 'command rm -r "$T"' EXIT
printf '{"file_format_version":"1.0.0","ICD":{"library_path":"%s"}}\n' "$BUILD/src/egl/libEGL_mesa.so.0" > "$T/egl.json"

cat > "$T/unit.pl" <<'P'
# unit.pl K BACK: G21_FIT_WEIGHT + K becomes 1.0 and the other weights 0.0, where a program loads them itself
my ($k, $back) = @ARGV;
while (<STDIN>) {
	s{^(limm \w+, #)(\d+)}{ $1 . unit($2) }e;
	# (the simulator has one value for every special register; g16's lowest bit is set at the back)
	s{^shl (r\d+), g16, #31}{limm $1, #2147483648} if $back;
	print;
}
sub unit {
	my ($bits) = @_;
	my $f = unpack("f<", pack("V", $bits));
	return $bits unless $f >= 100 && $f < 124 && $f == int($f);
	return $f == 100 + $k ? unpack("V", pack("f<", 1)) : 0;
}
P
cat > "$T/disasm" <<P
#!/bin/sh
"$DISASM" "\$@" | perl "$T/unit.pl" \$(cat "$T/k") \$(cat "$T/back")
P
chmod +x "$T/disasm"

# The programs the draw used: the last vertex program, and the first pixel program with the draw's weights among
# its constants (the ones before are made without the draw)
vertex_program() {
	ls "$T/code" | sed -n 's/^vs-\([0-9]*\)\.code$/\1/p' | sort -n | sed -n "\$s|.*|$T/code/vs-&.code|p"
}
pixel_program() {
	for n in $(ls "$T/code" | sed -n 's/^fs-\([0-9]*\)\.code$/\1/p' | sort -n); do
		awk '$1 == 65535 && $4 > 1120000000 && $4 < 1123500000 { found = 1 } END { exit !found }' \
			"$T/code/fs-$n.code.consts" && echo "$T/code/fs-$n.code" && return
	done
}

# value K, as a float
val() {
	perl -e 'printf "%.9g", ($ARGV[0] + 1) * 10 / 255' "$1"
}

ATTRS_ALL="p 16,17,18,19 20,21,22,- 23,-,-,- 0,1 2,3 4,5 6,7 8,9 10,11 12,13 14,15"
bad=0
# pair, name, the vertex program's attributes (values' numbers), the pixel program's inputs
while IFS='|' read -r pair name attrs reads; do
	command rm -rf "$T/code" && mkdir "$T/code"
	env EGL_PLATFORM=surfaceless __EGL_VENDOR_LIBRARY_FILENAMES="$T/egl.json" LIBGL_DRIVERS_PATH="$BUILD/src/gallium/targets/dri" \
		LD_LIBRARY_PATH="$BUILD/src/egl:$BUILD/src/gallium/targets/dri:$BUILD/src/gbm" LD_PRELOAD="$FAKE" \
		MESA_SHADER_CACHE_DISABLE=1 SGX_DEBUG=noop SGX_VARY_DUMP=1 SGX_DUMP_CODE="$T/code" "$TEST" "varyfit$pair" > "$T/log" 2>&1
	sets=$(sed -n 's/^sgx vary: draw .* sets ( \([0-9 ]*\)).*/\1/p' "$T/log" | tail -1)
	vs=$(vertex_program) fs=$(pixel_program)
	[ -n "$sets" ] && [ -n "$vs" ] && [ -n "$fs" ] || { echo "$name: not drawn"; bad=1; continue; }
	echo -1 > "$T/k"
	[ "$pair" = back1 ] && echo 1 > "$T/back" || echo 0 > "$T/back"
	in="" r=0
	for a in $attrs; do
		c=0
		for v in $(echo "$a" | tr ',' ' '); do
			[ "$v" = p ] || [ "$v" = - ] || in="$in pa$((r + c))=f:$(val "$v")"
			c=$((c + 1))
		done
		if [ "$a" = p ]; then
			in="$in pa0=f:0.25 pa1=f:0.5 pa2=f:0 pa3=f:1"
		else
			# (not given: 0, 0, 1)
			while [ $c -lt 4 ]; do in="$in pa$((r + c))=f:$((c == 3))"; c=$((c + 1)); done
			in=$(echo "$in" | sed 's/ pa[0-9]*=f:$//')
		fi
		r=$((r + 4))
	done
	n=0 outs=""
	for s in $sets; do n=$((n + s)); done
	outs=$(seq -s, 4 $((3 + n)) | sed 's/\([0-9][0-9]*\)/o\1/g')
	# shellcheck disable=SC2086
	USSE_SIM_B3_AS_SA=1 python3 -I "$SIM" "$vs" $in --disasm "$T/disasm" -o "$outs" --vertex > "$T/vout" 2>&1
	# where set s starts in the outputs, and the pixel program's iterations: set, components, first pa
	pa=$(perl -e 'my ($sets, $vout, $log) = @ARGV; my (@at, %o, @it); my $n = 4;
		for (split " ", $sets) { push @at, $n; $n += $_ }
		open F, $vout; while (<F>) { $o{$1} = $2 if /\bo(\d+)\s+(0x[0-9a-f]+)/ } close F;
		open F, $log; while (<F>) { last if /^sgx vary: draw/ && @it;
			@it = () if /iter 0:/; push @it, [$1, $2, $3] if /iter \d+: set (\d+) comps (\d+) pa (\d+) regs \d+ f16 0/ } close F;
		for my $i (@it) { for my $c (0 .. $i->[1] - 1) { my $r = $at[$i->[0]] + $c;
			printf "pa%d=%s ", $i->[2] + $c, defined $o{$r} ? $o{$r} : "0x7fc00000" } }' "$sets" "$T/vout" "$T/log")
	wrong=0 ran=0
	for k in $reads; do
		want=$k comp=$k
		case $k in *:*) comp=${k%:*} want=${k#*:};; esac
		echo "$comp" > "$T/k"
		sa=$(perl -e 'my ($k, $f) = @ARGV; open F, $f; while (<F>) { my ($b, $n, $fmt, $v) = split; next unless $b eq "65535";
			my $w = unpack("f<", pack("V", $v)); $v = $w == 100 + $k ? unpack("V", pack("f<", 1)) : 0 if $w >= 100 && $w < 124;
			print "sa$n=$v " }' "$comp" "$fs.consts")
		# shellcheck disable=SC2086
		got=$(USSE_SIM_B3_AS_SA=1 python3 -I "$SIM" "$fs" $pa $sa --disasm "$T/disasm" -o o0 2>&1 | tail -1)
		ran=$((ran + 1))
		verdict=$(perl -e 'my ($want, $got) = @ARGV; my ($v) = $got =~ /o0 (0x[0-9a-f]+)/ or do { print "no value: $got"; exit };
			my $r = hex($v) >> 16 & 255; my $w = ($want + 1) * 10;
			print abs($r - $w) <= 1 ? "ok" : "$r, not $w ($v)"' "$want" "$got")
		[ "$verdict" = ok ] || { wrong=$((wrong + 1)); echo "$name: component $comp: $verdict"; }
	done
	echo "$name: $(echo $sets | wc -w) sets, $wrong of $ran components wrong"
	[ $wrong = 0 ] || bad=1
done <<EOF
0|fixed vertex, GLSL pixel|p|$(seq -s' ' 0 23)
1|GLSL vertex and pixel|$ATTRS_ALL|$(seq -s' ' 0 23)
2|ARB vertex, GLSL pixel|$ATTRS_ALL|$(seq -s' ' 0 23)
3|fixed vertex, GLSL pixel of three inputs|p|2 3 10 11 16 17 18 19
4|GLSL vertex and pixel of three inputs|$ATTRS_ALL|2 3 10 11 16 17 18 19
5|ARB vertex, GLSL pixel of three inputs|$ATTRS_ALL|2 3 10 11 16 17 18 19
6|fixed vertex, GLSL pixel, indexed|p|$(seq -s' ' 0 7) 16 17 18 19
7|GLSL vertex and pixel, indexed|$ATTRS_ALL|$(seq -s' ' 0 7) 16 17 18 19
8|ARB vertex, GLSL pixel, indexed|$ATTRS_ALL|$(seq -s' ' 0 7) 16 17 18 19
9|fixed vertex, ARB pixel|p|$(seq -s' ' 0 23)
10|GLSL vertex, ARB pixel|$ATTRS_ALL|$(seq -s' ' 0 23)
11|ARB vertex and pixel|$ATTRS_ALL|$(seq -s' ' 0 23)
12|fixed vertex, ARB pixel of three inputs|p|2 3 10 11 16 17 18 19
13|GLSL vertex, ARB pixel of three inputs|$ATTRS_ALL|2 3 10 11 16 17 18 19
14|ARB vertex, ARB pixel of three inputs|$ATTRS_ALL|2 3 10 11 16 17 18 19
back1|two-sided, the back face|p 16,17,18,19 20,21,22,- 23,-,-,- 0,1|$(seq -s' ' 0 15) 16:19 17:18 18:17 19:16 20:22 21 22:20 23
EOF
exit $bad
