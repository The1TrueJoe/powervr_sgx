#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
#
# Which bits of an instruction word follow a value we varied in our shaders?
#
#   fieldmap.sh MANIFEST LABEL [OUTDIR]
#
# MANIFEST has one line per variant, '#' starts a comment:
#
#   LABEL=VALUE[,LABEL2=VALUE2...]  NAME.txt  IDX
#
# NAME.txt is a usse2c output (relative to OUTDIR, default the manifest's
# folder) and IDX the index of the word to look at in its main program. The
# variants of one LABEL should differ only in that label; the tool can't
# check that, but it warns when the programs' lengths or the word's class
# (h27-31) differ, which is how the compiler reshaping a program shows up.
#
# For each of the 64 bits (l0-l31, h0-h31) it prints one of:
#   const 0|1        the same in every variant
#   LABEL[k]         equals bit k of the label's value in every variant
#   ~LABEL[k]        equals its inverse
#   varies           changes, but follows no bit of the label (a confounder)
# then folds runs of LABEL[k], LABEL[k+1].. on consecutive bits into fields.
#
# A line whose word is missing, or that carries no LABEL= at all, is a warn:; a
# run with any variant dropped prints a note and fails rather than sweep the rest
# of the set as if it were the whole. Only main-program words are read: the
# secondary program has no index.
set -eu
[ $# -ge 2 ] || { echo "usage: $0 MANIFEST LABEL [OUTDIR]" >&2; exit 2; }
man=$1 lab=$2 dir=${3:-$(dirname "$1")}
awk -v lab="$lab" -v dir="$dir" '
function hex2n(s,   i, c, n) {
	n = 0; s = tolower(s)
	for (i = 1; i <= length(s); i++) {
		c = index("0123456789abcdef", substr(s, i, 1)) - 1
		if (c < 0) return -1
		n = n * 16 + c
	}
	return n
}
function bit(n, k) { return int(n / 2 ^ k) % 2 }
function num(s) { return (s ~ /^0x/) ? hex2n(substr(s, 3)) : s + 0 }
# Read one variant: its main program length and word IDX.
function load(file, idx,   line, f, inmain, len, got) {
	inmain = 0; len = -1; got = 0
	while ((getline line < file) > 0) {
		split(line, f, " ")
		if (f[1] == "main") { inmain = 1; len = f[2] + 0; continue }
		# A "sec" line is not a number, so it ends the search on its own.
		if (f[1] == "sec") inmain = 0
		if (inmain && f[1] ~ /^[0-9]+$/ && f[1] + 0 == idx) {
			LO = hex2n(f[2]); HI = hex2n(f[3]); got = 1
		}
	}
	close(file)
	LEN = len
	return got
}
/^[ \t]*(#|$)/ { next }
{
	nl = split($1, kv, ",")
	val = ""
	for (i = 1; i <= nl; i++) {
		split(kv[i], p, "=")
		if (p[1] == lab) val = p[2]
	}
	if (val == "") { printf "warn: %s has no %s= label\n", $1, lab; next }
	file = $2; if (file !~ /^\//) file = dir "/" file
	# $3 + 0 would prefix a hex string like 0x1c with "0". A decimal index is
	# passed on as text that looks like a number, and awk compares two such
	# strings as text here (a manifest whose index fits the file reported it
	# missing), so manifests write indices 0xNN and this side converts them.
	IDX = ($3 ~ /^0[xX]/) ? hex2n(substr($3, 3)) : $3 + 0
	if (!load(file, IDX)) {
		next
	}
	n++; NRECS = n
	V[n] = num(val); NAME[n] = $2
	for (b = 0; b < 32; b++) { B[n, b] = bit(LO, b); B[n, b + 32] = bit(HI, b) }
	cls = int(HI / 2 ^ 27) % 32
	if (n == 1) { cls1 = cls; len1 = LEN }
	if (cls != cls1) printf "warn: %s word is class 0x%02x, the first variant 0x%02x\n", $2, cls, cls1
	if (LEN != len1) printf "warn: %s main program is %d words, the first variant %d\n", $2, LEN, len1
	distinct[V[n]] = 1
}
END {
	nd = 0; for (v in distinct) nd++
	if (!n) { print "note: no line of the manifest carries the " lab "= label"; exit 1 }
	if (failed) exit 1
	if (NRECS != n) { print "note: a variant could not be read; fix the warnings above"; exit 1 }
	printf "%s: %d variants, %d distinct values, class 0x%02x\n", lab, n, nd, cls1
	# exit skips END, so END must only be entered on success.
	if (nd < 2) { print "need at least two distinct values"; failed = 1 }
	maxv = 0; for (i = 1; i <= n; i++) if (V[i] > maxv) maxv = V[i]
	vb = 0; while (2 ^ vb <= maxv) vb++
	for (b = 0; b < 64; b++) {
		bn = (b < 32) ? "l" b : "h" (b - 32)
		c = 1; for (i = 2; i <= n; i++) if (B[i, b] != B[1, b]) c = 0
		if (c) { R[b] = "const " B[1, b]; K[b] = -1; continue }
		K[b] = -2; R[b] = "varies"
		for (k = 0; k < vb && K[b] == -2; k++) for (pol = 0; pol < 2; pol++) {
			ok = 1
			for (i = 1; i <= n; i++) if (B[i, b] != (bit(V[i], k) + pol) % 2) { ok = 0; break }
			# A label bit that never changes across the variants proves nothing.
			chg = 0; for (i = 2; i <= n; i++) if (bit(V[i], k) != bit(V[1], k)) chg = 1
			if (ok && chg) { K[b] = k; P[b] = pol; R[b] = (pol ? "~" : "") lab "[" k "]"; break }
		}
		printf "  %-4s %s\n", bn, R[b]
	}
	# Fold runs: consecutive bits following consecutive label bits, same polarity.
	print "fields:"
	for (b = 0; b < 64; b++) {
		if (K[b] < 0) continue
		e = b
		while (e + 1 < 64 && (e + 1 == 32 ? 0 : 1) && K[e + 1] == K[e] + 1 && P[e + 1] == P[b]) e++
		lo = (b < 32) ? "l" b : "h" (b - 32); hi = (e < 32) ? "l" e : "h" (e - 32)
		printf "  %s[%d..%d] at %s-%s%s\n", lab, K[b], K[e], lo, hi, P[b] ? " (inverted)" : ""
		b = e
	}
	conf = ""; for (b = 0; b < 64; b++) if (K[b] == -2) conf = conf " " ((b < 32) ? "l" b : "h" (b - 32))
	if (conf != "") print "confounders:" conf
	if (nd < 4) print "note: fewer than 4 distinct values; call the fields probable"
	if (failed) exit 1
}' "$man"
