#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
# Turn a dEQP-GLES2 run log into the case list of every case whose shaders
# would compile differently with the native integers on (SGX_DEBUG=nicheck):
# one case per line, in log order, usable as a dEQP caselist
# (--deqp-caselist-file, or tablet-run-gles2.sh's CASELIST):
#
#   nicheck-caselist.sh LOG [LOG...] > caselist.txt
#
# Each LOG is a dEQP run's stdout and stderr merged into one file, as
# tablet-run-gles2.sh writes $RESULTS/chunk-NNN.log with "> log 2>&1" and as a
# single deqp-gles2 invocation does with "> log 2>&1".  dEQP sets stdout
# line-buffered (tcuMain.cpp: setvbuf(stdout, nullptr, _IOLBF, 4 * 1024)) and
# stderr is unbuffered, so each "Test case 'NAME'.." line is written before the
# case's shader compiles and the "sgx: nicheck ..." lines that follow belong to
# that case.  With no LOG, read standard input.
#
# A case is picked when any of its shaders printed
#   sgx: nicheck <stage> <hash> differs
#   sgx: nicheck <stage> <hash> refused-on
#   sgx: nicheck <stage> <hash> refused-off
# Cases are listed once each, in the order they first appear.  Lines outside a
# case (before the first "Test case" header) are ignored.
set -e

# the header line is "Test case '" + NAME + "'.."
HEADER_PREFIX_LEN=11
HEADER_SUFFIX_LEN=3

for f in "$@"; do
	[ -f "$f" ] || { echo "nicheck-caselist.sh: no $f" >&2; exit 2; }
done

awk -v prefix="$HEADER_PREFIX_LEN" -v suffix="$HEADER_SUFFIX_LEN" '
	FNR == 1 { case_name = "" }
	/^Test case / {
		case_name = substr($0, prefix + 1)
		if (length(case_name) > suffix)
			case_name = substr(case_name, 1, length(case_name) - suffix)
		next
	}
	/^sgx: nicheck / {
		if ($NF == "differs" || $NF ~ /^refused-/) {
			if (case_name != "" && !(case_name in seen)) {
				seen[case_name] = 1
				print case_name
			}
		}
		next
	}
' "$@"
