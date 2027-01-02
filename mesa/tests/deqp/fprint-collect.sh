#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
# Turn merged dEQP-GLES2 run logs (stdout and stderr in one file, as
# tablet-run-gles2.sh writes chunk-NNN.log) into one line per test case:
#
#   fprint-collect.sh LOG [LOG...] > fprints.tsv
#
# Each output line is
#
#   case<TAB>combined-hash
#
# where combined-hash is a 64-bit hash of the ordered list of that case's
# sgx: fprint lines (each 16 hex digits, from the SGX544 driver with
# SGX_DEBUG=fprint).  The list is concatenated in log order (every job hash
# is fixed width, so no separator is needed) and hashed with two independent
# 32-bit rolling hashes, output as 16 lowercase hex digits.  A case with no
# job lines gets the hash of the empty list.
#
# The per-case header parsing is the same as nicheck-caselist.sh: dEQP sets
# stdout line-buffered and stderr is unbuffered, so "Test case 'NAME'.."
# (stdout) comes before the case's sgx: fprint lines (stderr).  A case is
# recorded from its header, so cases with no GPU work still appear.  Lines
# outside a case (before the first header) are ignored.  With no LOG, read
# standard input.
#
# Version key: set FPRINT_CASELIST_MD5, FPRINT_KMOD_MD5 and
# FPRINT_UKERNEL_MD5 to the md5s of the dEQP case list, the kernel module
# and the microkernel.  When all three are set, the output begins with
#
#   #fprint-version<TAB>caselist<TAB>kmod<TAB>ukernel
#
# which fprint-select.sh compares with the old run's header.
set -e

# the header line is "Test case '" + NAME + "'.."
HEADER_PREFIX_LEN=11
HEADER_SUFFIX_LEN=3
# combined hash: two 32-bit multiplicative hashes (exact in double
# arithmetic: the products stay below 2^53)
COMBINED_SEED_1=2166136261
COMBINED_MUL_1=65599
COMBINED_MOD_1=4294967296
COMBINED_SEED_2=2654435769
COMBINED_MUL_2=131
COMBINED_MOD_2=4294967291
HEX_DIGITS=0123456789abcdef

for f in "$@"; do
	[ -f "$f" ] || { echo "fprint-collect.sh: no $f" >&2; exit 2; }
done

if [ -n "$FPRINT_CASELIST_MD5$FPRINT_KMOD_MD5$FPRINT_UKERNEL_MD5" ]; then
	if [ -z "$FPRINT_CASELIST_MD5" ] || [ -z "$FPRINT_KMOD_MD5" ] || [ -z "$FPRINT_UKERNEL_MD5" ]; then
		echo "fprint-collect.sh: set all of FPRINT_CASELIST_MD5, FPRINT_KMOD_MD5 and FPRINT_UKERNEL_MD5, or none" >&2
		exit 2
	fi
	printf '#fprint-version\t%s\t%s\t%s\n' \
		"$FPRINT_CASELIST_MD5" "$FPRINT_KMOD_MD5" "$FPRINT_UKERNEL_MD5"
fi

awk -v prefix="$HEADER_PREFIX_LEN" -v suffix="$HEADER_SUFFIX_LEN" \
    -v seed1="$COMBINED_SEED_1" -v mul1="$COMBINED_MUL_1" -v mod1="$COMBINED_MOD_1" \
    -v seed2="$COMBINED_SEED_2" -v mul2="$COMBINED_MUL_2" -v mod2="$COMBINED_MOD_2" \
    -v digits="$HEX_DIGITS" '
function hex8(n,   s, d, i) {
	s = ""
	for (i = 0; i < 8; i++) {
		d = n - int(n / 16) * 16
		s = substr(digits, d + 1, 1) s
		n = int(n / 16)
	}
	return s
}
function combined(list,   h1, h2, i, c, d) {
	h1 = seed1
	h2 = seed2
	for (i = 1; i <= length(list); i++) {
		c = index(digits, substr(list, i, 1))
		if (c == 0)
			continue
		d = c - 1
		h1 = h1 * mul1 + d
		h1 = h1 - int(h1 / mod1) * mod1
		h2 = h2 * mul2 + d
		h2 = h2 - int(h2 / mod2) * mod2
	}
	return hex8(h1) hex8(h2)
}
function remember(name) {
	if (!(name in seen)) {
		seen[name] = 1
		order[++n_order] = name
	}
}
	FNR == 1 { case_name = "" }
	/^Test case / {
		case_name = substr($0, prefix + 1)
		if (length(case_name) > suffix)
			case_name = substr(case_name, 1, length(case_name) - suffix)
		if (case_name != "")
			remember(case_name)
		next
	}
	/^sgx: fprint / {
		if (case_name != "" && $3 ~ /^[0-9a-fA-F]+$/ && length($3) == 16) {
			remember(case_name)
			hashes[case_name] = hashes[case_name] tolower($3)
		}
		next
	}
	END {
		for (i = 1; i <= n_order; i++) {
			c = order[i]
			printf "%s\t%s\n", c, combined(hashes[c])
		}
	}
' "$@"
