#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
# Summarize a dEQP-GLES2 results.csv (tablet-run-gles2.sh writes it: one
# "case,Status" line per case): counts per status, then the top 20 failing
# groups by the first three name components.  With a board fails file in the
# mkexpect.py / deqp-runner format ("case,Status" lines plus # comments;
# ci/*.txt, ddk/ddk-fails.txt), also print the new failures and the new
# passes against it:
#
#   summarize-gles2.sh results.csv [fails.txt]
#
# A case counts as failing when its status is Fail, Crash, Timeout,
# QualityWarning or CompatibilityWarning; everything else (Pass,
# NotSupported, Waiver, ...) is not.  The fails file counts a case as a known
# fail when it is listed there with any fail status (Fail, Crash, Timeout,
# Warn or Missing, mkexpect's vocabulary).
set -e
CSV=${1:?usage: summarize-gles2.sh results.csv [fails.txt]}
FAILS=${2:-}
[ -f "$CSV" ] || { echo "summarize-gles2.sh: no $CSV" >&2; exit 2; }
if [ -n "$FAILS" ]; then
	[ -f "$FAILS" ] || { echo "summarize-gles2.sh: no $FAILS" >&2; exit 2; }
fi

# ---- counts per status
echo "== statuses"
awk -F, '{ c[$2]++ } END { for (s in c) printf "%8d %s\n", c[s], s }' "$CSV" | sort -rn

# ---- failing cases, by group (first three name components)
echo
echo "== top failing groups (first 3 components)"
awk -F, '
	$2 == "Fail" || $2 == "Crash" || $2 == "Timeout" ||
		$2 == "QualityWarning" || $2 == "CompatibilityWarning" {
		n = split($1, p, ".")
		g = p[1]
		for (i = 2; i <= 3 && i <= n; i++) g = g "." p[i]
		c[g]++
	}
	END { for (g in c) print c[g], g }' "$CSV" | sort -rn | head -20 |
awk '{ i = index($0, " "); printf "%5d  %s\n", $1, substr($0, i + 1) }'

if [ -z "$FAILS" ]; then
	exit 0
fi

# ---- against the board fails file
echo
echo "== new failures (not in $FAILS)"
awk -F, '
	FNR == NR {
		if (substr($0, 1, 1) == "#") next
		if (NF && ($2 == "Fail" || $2 == "Crash" || $2 == "Timeout" || $2 == "Warn" || $2 == "Missing"))
			known[$1] = 1
		next
	}
	{
		if (($2 == "Fail" || $2 == "Crash" || $2 == "Timeout" ||
			$2 == "QualityWarning" || $2 == "CompatibilityWarning") && !($1 in known))
			print
	}' "$FAILS" "$CSV"

echo
echo "== new passes (in $FAILS, passing now)"
awk -F, '
	FNR == NR {
		if (substr($0, 1, 1) != "#" && NF && $2 != "") known[$1] = 1
		next
	}
	{ if ($1 in known && $2 == "Pass") print }' "$FAILS" "$CSV"
