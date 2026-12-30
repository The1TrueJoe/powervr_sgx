#!/bin/bash
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
# check.sh BUILD FAKEGPU TEST [SIZE...]: uniform arrays read from memory (sgx_umem.c), by value. The cases
# uarrSIZE (the vertex program reads the array) and uarrfsSIZE (the pixel program) of
# mesa/tests/sgx_gl21_544.c (TEST, built for this machine) run through a glvnd Mesa build BUILD of the
# driver over the fake GPU FAKEGPU, once with the array in memory and, up to 64 vec4s, once as the
# compiler's chain of selects. usse_sim.py then runs the programs the driver made, with the array where the
# program has its address, at indices in and out of it. An index in the array must give its element, one past
# the end the last, and none may read what is in front of the array or past its window. (The simulator also
# fails a register written by two loads before a wait.) Then the form the default gives each stage at one to three
# vec4s (sgx_umem_slots_kept). Exit 1 if any value or form is wrong.
BUILD=${1:?Mesa build directory} FAKE=${2:?libfakegpu.so} TEST=${3:?test program}
shift 3
[ $# -gt 0 ] || set -- 1 2 3 21 22 64 65 256
LADDER_MAX=64
WINDOW_BYTES=16384 PAD_BYTES=512 # SGX_UNIFORM_MEM_WINDOW_BYTES, SGX_UNIFORM_MEM_PAD_BYTES
SIM=$(cd "$(dirname "$0")/../.." && pwd)/usse_sim.py
DISASM=$BUILD/src/sgx/isa/sgx2-disasm
T=$(mktemp -d) || exit 2
trap 'command rm -r "$T"' EXIT
printf '{"file_format_version":"1.0.0","ICD":{"library_path":"%s"}}\n' "$BUILD/src/egl/libEGL_mesa.so.0" > "$T/egl.json"
# (the simulator takes the disassembler's lines: the stores that fill its memory come first)
cat > "$T/disasm" <<EOF
#!/bin/sh
cat "$T/fill"
exec "$DISASM" "\$@"
EOF
chmod +x "$T/disasm"

# programs CASE MODE [ENV...]: made with SGX_UNIFORM_MEM=MODE (none for "default") and ENV, into $T/code
programs() {
	local c=$1 mode=$2
	shift 2
	[ "$mode" = default ] || set -- SGX_UNIFORM_MEM="$mode" "$@"
	command rm -rf "$T/code" && mkdir "$T/code"
	env EGL_PLATFORM=surfaceless __EGL_VENDOR_LIBRARY_FILENAMES="$T/egl.json" LIBGL_DRIVERS_PATH="$BUILD/src/gallium/targets/dri" \
		LD_LIBRARY_PATH="$BUILD/src/egl:$BUILD/src/gallium/targets/dri:$BUILD/src/gbm" LD_PRELOAD="$FAKE" \
		MESA_SHADER_CACHE_DISABLE=1 SGX_DEBUG=noop "$@" SGX_DUMP_CODE="$T/code" "$TEST" "$c" > "$T/log" 2>&1
}

# the stage's second program: the first is made without the uniforms' values, the third and fourth are the
# driver's probes for the places of the values
program() {
	ls "$T/code" | sed -n "s/^$1-\([0-9]*\)\.code\$/\1/p" | sort -n | sed -n 2p | sed "s|.*|$T/code/$1-&.code|"
}

text() {
	perl -ne '($h, $l) = split; print pack("VV", hex $l, hex $h)' "$1" | "$DISASM" /dev/stdin
}

bad=0
for n in "$@"; do
	for stage in vs fs; do
		for form in memory ladder; do
			[ $form = ladder ] && [ "$n" -gt $LADDER_MAX ] && continue
			c=uarr$n mode=0
			[ $stage = fs ] && c=uarrfs$n
			[ $form = ladder ] && mode=-1
			programs "$c" $mode
			code=$(program $stage)
			text "$code" > "$T/text"
			: > "$T/fill"
			# the values the draw loads for the program: saN
			sa=$(awk '$1 == 65535 { printf "sa%d=%s ", $2, $4 }' "$code.consts")
			if [ $form = memory ]; then
				# the array's address: what the first load's address is made with
				va=$(perl -ne '$v{$1} = $2 if /^limm (\w+), #(\d+)/; $a = $v{$1} if /^ima32 \w+, \w+, \w+, (\w+)/;
					if (/^ld\./) { print $a; exit }' "$T/text")
				[ -n "$va" ] || { echo "$c $form: no load in its program"; bad=1; continue; }
				perl -e 'my ($va, $n, $end) = @ARGV;
					sub put { my ($at, $f) = @_; printf "limm r120, #%u\nlimm r121, #%u\nst.a.d r120, #0, r121\n",
						$at, unpack("V", pack("f<", $f)) }
					for my $i (0 .. $n - 1) { put($va + 16 * $i + 4 * $_, $_ == 0 ? ($i % 16 * 16 + 8) / 255 :
						$_ == 1 ? (($i >> 4) * 16 + 8) / 255 : $_ == 2 ? 190 / 255 : 1) for 0 .. 3 }
					for my $k (1 .. 8) { put($va - 4 * $k, 0.5); put($va + $end + 4 * ($k - 1), 0.5) }' \
					"$va" "$n" $((WINDOW_BYTES + PAD_BYTES)) > "$T/fill"
			fi
			wrong=0 ran=0
			for i in $(seq 0 $((n > LADDER_MAX ? 13 : 1)) $((n - 1))) $((n - 1)) $n $((n + 1)) 100000 3e9 1e30 -1 -2 -100000 -3e9 -1e30; do
				# (the index is the first attribute's or varying's register after the position's)
				in="pa0=f:$i pa1=f:0 pa2=f:0 pa3=f:0" o=o0
				[ $stage = vs ] && in="pa0=f:0.25 pa1=f:0.5 pa2=f:0 pa3=f:1 pa4=f:$i pa5=f:0 pa6=f:0 pa7=f:0" o=o4,o5,o6
				# shellcheck disable=SC2086,SC2046
				got=$(USSE_SIM_B3_AS_SA=1 python3 -I "$SIM" "$code" $in $sa --disasm "$T/disasm" -o $o $([ $stage = vs ] && echo --vertex --strict) 2>&1 | tail -3 | tr '\n' ' ')
				ran=$((ran + 1))
				# the uploads' blues in the last frame are 140 and 190: 190 is what the fill has
				verdict=$(perl -e 'my ($i, $n, $stage, $got) = @ARGV; my @v = map { hex } $got =~ /o\d+ (0x[0-9a-f]+)/g;
					my @b = $stage eq "vs" ? map { int(255 * unpack("f<", pack("V", $_)) + 0.5) } @v
						: (($v[0] >> 16) & 255, ($v[0] >> 8) & 255, $v[0] & 255);
					if (!@v || grep({ $_ == 128 } @b)) { print "bad: $got"; exit }
					if ($i < 0) { print "ok"; exit } my $e = $i >= $n ? $n - 1 : $i;
					my @w = ($e % 16 * 16 + 8, ($e >> 4) * 16 + 8);
					print $b[0] == $w[0] && $b[1] == $w[1] && ($b[2] == 190 || $b[2] == 140 || $b[2] == 40 || $b[2] == 90) ? "ok"
						: "bad: @b, not @w"' -- "$i" "$n" $stage "$got")
				[ "$verdict" = ok ] || { wrong=$((wrong + 1)); [ $wrong -gt 3 ] || echo "$c $form: index $i: $verdict"; }
			done
			echo "$c $form: $(wc -l < "$code") words, $wrong of $ran indices wrong"
			[ $wrong = 0 ] || bad=1
		done
	done
done

# The default's form for each stage (sgx_umem_slots_kept): a vertex program reads an array of more than one vec4
# from memory, a pixel program one of more than two; SGX_UMEM_VERTEX_KEPT=2 gives the vertex program the
# earlier limit of 2 and leaves the pixel program's. CASE:ENV:STAGE:FORM, ENV "-" for none
for t in uarr1:-:vs:ladder uarr2:-:vs:memory uarr3:-:vs:memory \
	uarr2:SGX_UMEM_VERTEX_KEPT=2:vs:ladder uarr3:SGX_UMEM_VERTEX_KEPT=2:vs:memory \
	uarrfs1:-:fs:ladder uarrfs2:-:fs:ladder uarrfs3:-:fs:memory uarrfs2:SGX_UMEM_VERTEX_KEPT=2:fs:ladder; do
	IFS=: read -r c e stage want <<< "$t"
	label="$c default"
	if [ "$e" = - ]; then programs "$c" default; else programs "$c" default "$e"; label="$label $e"; fi
	code=$(program $stage)
	[ -n "$code" ] || { echo "$label: no $stage program"; bad=1; continue; }
	got=ladder
	text "$code" | grep -q '^ld\.' && got=memory
	echo "$label: $got"
	[ $got = "$want" ] || { echo "$label: WRONG FORM, want $want"; bad=1; }
done
exit $bad
