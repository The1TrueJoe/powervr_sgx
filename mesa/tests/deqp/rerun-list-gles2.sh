#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
# Pick cases out of a dEQP-GLES2 results.csv into a list for another run
# (one case per line), for rerunning a pattern's cases on the board with
# tablet-run-gles2.sh:
#
#   rerun-list-gles2.sh results.csv [--status STATUS] [--grep REGEX]
#                                   [--max N] > list.txt
#
#   CASELIST=list.txt RESULTS=... tablet-run-gles2.sh
#
# CASELIST points tablet-run-gles2.sh at the list (its default is the
# full case list, $DEQP_DIR/gles2-main.txt).
#
#   --status STATUS  keep only these statuses, comma separated (default:
#                    Fail).  The fail statuses of the run are Fail, Crash,
#                    Timeout, QualityWarning, CompatibilityWarning
#                    (summarize-gles2.sh); --status Fail takes exactly Fail.
#   --grep REGEX     keep only cases whose name matches this ERE (grep -E,
#                    the same patterns tablet-run-gles2.sh's FILTER takes;
#                    dots stay literal, no need to write add[.])
#   --max N          stop after N cases
#
# Cases come out once each, in the results file's order.
set -e
CSV=${1:?usage: rerun-list-gles2.sh results.csv [--status STATUS] [--grep REGEX] [--max N]}
[ -f "$CSV" ] || { echo "rerun-list-gles2.sh: no $CSV" >&2; exit 2; }
shift
STATUS=Fail
GREP=
MAX=
while [ $# -gt 0 ]; do
	case $1 in
	--status) STATUS=${2:?--status needs a value}; shift 2 ;;
	--grep) GREP=${2:?--grep needs a value}; shift 2 ;;
	--max) MAX=${2:?--max needs a value}; shift 2 ;;
	*) echo "rerun-list-gles2.sh: unknown option $1" >&2; exit 2 ;;
	esac
done

# the picked cases: one per line, in file order, each case only once;
# the status filter and the dedup live here, --grep and --max come after
pick() {
	awk -F, -v want="$STATUS" '
		BEGIN {
			n = split(want, w, ",")
			for (i = 1; i <= n; i++) OK[w[i]] = 1
		}
		{
			if (!($2 in OK) || ($1 in seen)) next
			seen[$1] = 1
			print $1
		}' "$CSV"
}

# grep -E on standard input: nothing matched (rc 1) is an empty list, not
# an error; a broken pattern (rc 2) stops the script
grep_pick() {
	grep -E -- "$GREP" || {
		rc=$?
		[ "$rc" -eq 1 ] || exit 2
	}
}

if [ -n "$GREP" ] && [ -n "$MAX" ]; then
	pick | grep_pick | head -n "$MAX"
elif [ -n "$GREP" ]; then
	pick | grep_pick
elif [ -n "$MAX" ]; then
	pick | head -n "$MAX"
else
	pick
fi
