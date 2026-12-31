#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
# Triage a dEQP-GLES2 results.csv (tablet-run-gles2.sh writes it: one
# "case,Status" line per case) as markdown tables, to find the patterns in
# a run worth chasing:
#
#   triage-gles2.sh results.csv [GROUP_PREFIX]
#
# A. every group at GROUP_DEPTH components (the run's map), then one level
#    deeper inside GROUP_PREFIX (default: the depth GROUP_DEPTH group with
#    the most failures)
# B. the shader groups split by stage, precision and base type: patterns
#    like "every int case fails" or "only fragment fails"
# C. fully failing leaves: groups at any depth where every case fails (at
#    least MIN_LEAF_CASES cases) -- a candidate for one missing feature
# D. mixed leaves: groups with both passes and failures (sorted by
#    failures) -- a candidate for a bug
#
# A case passes when its status is Pass, fails on Fail, Crash, Timeout,
# QualityWarning or CompatibilityWarning (the same as summarize-gles2.sh);
# anything else (NotSupported, Waiver, ...) is other.
set -e
CSV=${1:?usage: triage-gles2.sh results.csv [GROUP_PREFIX]}
GROUP_PREFIX=${2:-}
[ -f "$CSV" ] || { echo "triage-gles2.sh: no $CSV" >&2; exit 2; }

# ---- constants
GROUP_DEPTH=4        # components per triage group (dEQP-GLES2.functional.shaders.operator)
SHADER_GROUP=dEQP-GLES2.functional.shaders   # the group B classifies by stage, precision and type
MIN_LEAF_CASES=4     # a fully failing leaf needs at least this many cases
MAX_LEAF_ROWS=30     # each leaf list is capped to this many rows
PASS_STATUS=Pass
FAIL_STATUSES="Fail Crash Timeout QualityWarning CompatibilityWarning"

# ---- the awk snippet every table shares: split a status into the buckets
# "p" (pass), "f" (fail) and "o" (other).  It needs -v pass, -v fail and
# -v passset/failset (FAIL_STATUSES, space separated), and the input line
# $1 = case name, $2 = status.
#   bucket($2) -> "p", "f" or "o"
AWK_BUCKET='
	function bucket(s) {
		if (s == pass) return "p"
		return (s in FAILS) ? "f" : "o"
	}
'

echo "# triage $CSV"
echo
echo "- pass = $PASS_STATUS; fail = $FAIL_STATUSES; other = the rest"

# ---- one group table: $1 = group depth, $2 = the GROUP_PREFIX whose
# subtree is shown ("-" for the whole run); rows are "pass fail other
# total group", sorted by group name
group_table() {
	rows=$(awk -F, -v depth="$1" -v prefix="$2" -v pass="$PASS_STATUS" -v fail="$FAIL_STATUSES" "
			BEGIN {
				n = split(fail, f, \" \")
				for (i = 1; i <= n; i++) FAILS[f[i]] = 1
			}
			$AWK_BUCKET
			(prefix == \"-\" || index(\$1, prefix \".\") == 1) {
				b = bucket(\$2)
				n = split(\$1, p, \".\")
				g = p[1]
				for (i = 2; i <= depth && i <= n; i++) g = g \".\" p[i]
				t[g]++
				c[g, b]++
			}
			END { for (g in t) print (c[g, \"p\"] + 0), (c[g, \"f\"] + 0), (c[g, \"o\"] + 0), t[g], g }" "$CSV" |
		sort -k5,5 |
		awk '{ lab = $5; for (i = 6; i <= NF; i++) lab = lab " " $i
			printf "| %s | %d | %d | %d | %d |\n", lab, $1, $2, $3, $4 }')
	printf '| group | pass | fail | other | total |\n'
	printf '|---|---:|---:|---:|---:|\n'
	if [ -n "$rows" ]; then
		printf '%s\n' "$rows"
	else
		printf '(no cases under this prefix)\n'
	fi
}

# ---- A: the run's map, then one level deeper inside GROUP_PREFIX
echo
echo "## groups at depth $GROUP_DEPTH"
group_table "$GROUP_DEPTH" -

if [ -z "$GROUP_PREFIX" ]; then
	GROUP_PREFIX=$(awk -F, -v depth="$GROUP_DEPTH" -v pass="$PASS_STATUS" -v fail="$FAIL_STATUSES" "
		BEGIN {
			n = split(fail, f, \" \")
			for (i = 1; i <= n; i++) FAILS[f[i]] = 1
		}
		$AWK_BUCKET
		{ if (bucket(\$2) != \"p\") {
				n = split(\$1, p, \".\")
				g = p[1]
				for (i = 2; i <= depth && i <= n; i++) g = g \".\" p[i]
				c[g]++
			} }
		END { best = 0; bg = \"\"; for (g in c) if (c[g] > best) { best = c[g]; bg = g } print bg }" "$CSV")
	echo
	echo "GROUP_PREFIX defaults to '$GROUP_PREFIX' (most failures at depth $GROUP_DEPTH); pass one as the second argument to look elsewhere."
fi
echo
echo "## inside $GROUP_PREFIX (one level deeper)"
group_table "$((GROUP_DEPTH + 1))" "$GROUP_PREFIX"

# ---- B: the shader group by axis.  axis_table <axis name> <awk program
# that, for each shader case line, sets the row label l>
axis_table() {
	{
		printf '| %s | pass | fail | other | total |\n' "$1"
		printf '|---|---:|---:|---:|---:|\n'
		awk -F, -v pass="$PASS_STATUS" -v fail="$FAIL_STATUSES" -v sg="$SHADER_GROUP." "
			BEGIN {
				n = split(fail, f, \" \")
				for (i = 1; i <= n; i++) FAILS[f[i]] = 1
			}
			$AWK_BUCKET
			index(\$1, sg) == 1 {
				b = bucket(\$2)
				$2
				t[l]++
				c[l, b]++
			}
			END { for (l in t) print (c[l, \"p\"] + 0), (c[l, \"f\"] + 0), (c[l, \"o\"] + 0), t[l], l }" "$CSV" |
			sort -k5,5 |
			awk '{ lab = $5; for (i = 6; i <= NF; i++) lab = lab " " $i
				printf "| %s | %d | %d | %d | %d |\n", lab, $1, $2, $3, $4 }'
	}
}

echo
echo "## $SHADER_GROUP by axis"

axis_table stage '
	# the stage is its own token somewhere in the name
	name = $1
	if (name ~ /(^|[_.])vertex([_.]|$)/) l = "vertex"
	else if (name ~ /(^|[_.])fragment([_.]|$)/) l = "fragment"
	else l = "(other)"'

axis_table precision '
	# one precision token; names with more than one (the invariance
	# tests) go to "mixed precision"
	name = $1
	k = 0
	l = "(none)"
	if (name ~ /(^|[_.])lowp([_.]|$)/)    { k++; l = "lowp" }
	if (name ~ /(^|[_.])mediump([_.]|$)/) { k++; l = "mediump" }
	if (name ~ /(^|[_.])highp([_.]|$)/)   { k++; l = "highp" }
	if (k > 1) l = "mixed precision"'

# base type: the tokens of the case''s last name segment (the case-specific
# suffix; group names carry type tokens too -- float_compare, int_compare --
# so earlier segments are not read).  One token is that type, two or more
# are mixed (float_vec3, ivec2_int, ...), none is (other).
axis_table type '
	name = $1
	n = split(name, p, ".")
	m = split(p[n], q, "_")
	k = 0
	l = ""
	for (j = 1; j <= m; j++) {
		tok = q[j]
		if (tok == "float" || tok == "int" || tok == "bool" ||
			tok ~ /^vec[0-9]+$/ || tok ~ /^ivec[0-9]+$/ ||
			tok ~ /^bvec[0-9]+$/ || tok ~ /^mat[0-9]+$/) {
			k++
			if (k == 1) l = tok
		}
	}
	if (k == 0) l = "(other)"
	else if (k >= 2) l = "mixed"'

# ---- the leaf lists: every prefix of a case name is a group, so one pass
# counts them all; a leaf is the deepest group of its kind (the root group
# is never counted: groups start at two components).  Fully failing: a
# group whose parent is not fully failing.  Mixed: a group whose children
# are not mixed (the deepest ones are where passes and fails split).
leaf_awk='
	BEGIN {
		n = split(fail, f, " ")
		for (i = 1; i <= n; i++) FAILS[f[i]] = 1
	}
	{
		if ($2 == pass) b = "p"
		else if ($2 in FAILS) b = "f"
		else b = "o"
		n = split($1, p, ".")
		g = p[1]
		for (i = 2; i <= n; i++) {
			g = g "." p[i]
			t[g]++
			c[g, b]++
		}
	}
'

# ---- C: fully failing leaves (a candidate for one missing feature)
echo
echo "## fully failing leaves (every case fails, at least $MIN_LEAF_CASES cases)"
echo
{
	printf '| group | cases |\n'
	printf '|---|---:|\n'
	awk -F, -v pass="$PASS_STATUS" -v fail="$FAIL_STATUSES" -v min="$MIN_LEAF_CASES" "
		$leaf_awk
		END {
			for (g in t)
				if (c[g, \"f\"] == t[g] && t[g] >= min) all[g] = 1
			for (g in all) {
				n = split(g, p, \".\")
				if (n < 2) continue
				parent = p[1]
				for (i = 2; i < n; i++) parent = parent \".\" p[i]
				if (parent in all) continue
				print t[g], g
			}
		}" "$CSV" |
		sort -rn |
		awk -v max="$MAX_LEAF_ROWS" '
			{ n++; if (n <= max) printf "| %s | %d |\n", $2, $1 }
			END { if (n > max) printf "\n%d more fully failing groups not shown\n", n - max }'
}

# ---- D: mixed leaves (a candidate for a bug)
echo
echo "## mixed leaves (both passes and failures, sorted by failures)"
echo
{
	printf '| group | fail | total |\n'
	printf '|---|---:|---:|\n'
	awk -F, -v pass="$PASS_STATUS" -v fail="$FAIL_STATUSES" -v max="$MAX_LEAF_ROWS" "
		$leaf_awk
		END {
			for (g in t)
				if (c[g, \"p\"] > 0 && c[g, \"f\"] > 0) mixed[g] = 1
			for (g in mixed) {
				n = split(g, p, \".\")
				if (n < 2) continue
				parent = p[1]
				for (i = 2; i < n; i++) parent = parent \".\" p[i]
				childOf[parent] = g
			}
			for (g in mixed) {
				if (g in childOf) continue
				print c[g, \"f\"], t[g], g
			}
		}" "$CSV" |
		sort -rn |
		awk -v max="$MAX_LEAF_ROWS" '
			{ n++; if (n <= max) printf "| %s | %d | %d |\n", $3, $1, $2 }
			END { if (n > max) printf "\n%d more mixed groups not shown\n", n - max }'
}
