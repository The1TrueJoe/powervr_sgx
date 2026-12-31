#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
# Combine the reused results of unchanged cases and the freshly run results
# of the selected cases into one full milestone results CSV:
#
#   fprint-merge.sh REUSED.csv FRESH.csv > results.csv
#
# REUSED.csv is fprint-select.sh's reused output (case,result) and
# FRESH.csv is the results CSV of the cases just run (tablet-run-gles2.sh's
# results.csv, or a pick of it for the selected cases).  Lines from FRESH
# override REUSED for the same case; reused lines come first, then the
# fresh ones, in their files' order.
set -e

REUSED=${1:?usage: fprint-merge.sh REUSED.csv FRESH.csv}
FRESH=${2:?usage: fprint-merge.sh REUSED.csv FRESH.csv}
[ $# -eq 2 ] || { echo "fprint-merge.sh: too many arguments" >&2; exit 2; }
[ -f "$REUSED" ] || { echo "fprint-merge.sh: no $REUSED" >&2; exit 2; }
[ -f "$FRESH" ] || { echo "fprint-merge.sh: no $FRESH" >&2; exit 2; }

awk -v fresh="$FRESH" -v reused="$REUSED" '
BEGIN {
	line = ""
	while ((getline line < fresh) > 0) {
		if (line == "" || line ~ /^#/) continue
		comma = index(line, ",")
		if (comma > 1) {
			c = substr(line, 1, comma - 1)
			if (!(c in fresh_seen)) {
				fresh_seen[c] = 1
				fresh_line[++n_fresh] = line
			}
		}
	}
	close(fresh)
	while ((getline line < reused) > 0) {
		if (line == "" || line ~ /^#/) continue
		comma = index(line, ",")
		c = comma > 1 ? substr(line, 1, comma - 1) : line
		if (!(c in fresh_seen))
			print line
	}
	close(reused)
	for (i = 1; i <= n_fresh; i++)
		print fresh_line[i]
}'
