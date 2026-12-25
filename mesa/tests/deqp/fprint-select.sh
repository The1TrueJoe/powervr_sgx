#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
# Pick the dEQP-GLES2 cases whose GPU work changed since the old run, and
# keep the old results of the unchanged ones:
#
#   REUSED_OUT=reused.csv fprint-select.sh OLD.tsv NEW.tsv OLDRESULTS.csv \
#       > selected.txt
#
# OLD.tsv and NEW.tsv are fprint-collect.sh outputs (case<TAB>hash, with an
# optional #fprint-version header); OLDRESULTS.csv is a milestone results
# CSV (case,result).  Prints to standard output the case list to run: cases
# whose hash changed, is new (not in OLD.tsv), or has no result in
# OLDRESULTS.csv.  Writes to $REUSED_OUT (default reused.csv) the CSV of
# reused results for the unchanged cases that have an old result, in the
# same case,result format.  $LIST_OUT may name a file for the case list
# instead of standard output.
#
# Version key: if both TSVs carry a #fprint-version header (written by
# fprint-collect.sh from FPRINT_CASELIST_MD5, FPRINT_KMOD_MD5 and
# FPRINT_UKERNEL_MD5) and the headers differ, or one has a header and the
# other does not, every case in NEW.tsv is selected and no result is
# reused.  With no header in either TSV, the hashes are compared directly.
set -e

OLD=${1:?usage: fprint-select.sh OLD.tsv NEW.tsv OLDRESULTS.csv}
NEW=${2:?usage: fprint-select.sh OLD.tsv NEW.tsv OLDRESULTS.csv}
RESULTS=${3:?usage: fprint-select.sh OLD.tsv NEW.tsv OLDRESULTS.csv}
[ $# -eq 3 ] || { echo "fprint-select.sh: too many arguments" >&2; exit 2; }
for f in "$OLD" "$NEW" "$RESULTS"; do
	[ -f "$f" ] || { echo "fprint-select.sh: no $f" >&2; exit 2; }
done

LIST_OUT=${LIST_OUT:--}
REUSED_OUT=${REUSED_OUT:-reused.csv}
if [ "$LIST_OUT" = - ] && [ "$REUSED_OUT" = - ]; then
	echo "fprint-select.sh: LIST_OUT and REUSED_OUT cannot both be -" >&2
	exit 2
fi

# the #fprint-version header's value, empty when there is none
version_of() {
	awk -F'\t' '$1 == "#fprint-version" { print $2 "\t" $3 "\t" $4; exit }' "$1"
}

OLD_VER=$(version_of "$OLD")
NEW_VER=$(version_of "$NEW")
MISMATCH=0
if [ -n "$OLD_VER" ] || [ -n "$NEW_VER" ]; then
	if [ "$OLD_VER" != "$NEW_VER" ]; then
		MISMATCH=1
		echo "fprint-select.sh: version key differs (old '$OLD_VER', new '$NEW_VER'); selecting every case" >&2
	fi
fi

# start from an empty reused CSV, even when every case is selected
if [ "$REUSED_OUT" != - ]; then
	: > "$REUSED_OUT"
fi

awk -v old="$OLD" -v new="$NEW" -v resfile="$RESULTS" \
    -v list_out="$LIST_OUT" -v reused_out="$REUSED_OUT" \
    -v mismatch="$MISMATCH" '
function trim(s) {
	sub(/^[ \t\r]+/, "", s)
	sub(/[ \t\r]+$/, "", s)
	return s
}
BEGIN {
	line = ""
	while ((getline line < old) > 0) {
		if (line == "" || line ~ /^#/) continue
		n = split(line, a, "\t")
		if (n >= 2) oldhash[trim(a[1])] = tolower(trim(a[2]))
	}
	close(old)
	while ((getline line < new) > 0) {
		if (line == "" || line ~ /^#/) continue
		n = split(line, a, "\t")
		if (n >= 2) {
			c = trim(a[1])
			newcase[++n_new] = c
			newhash[c] = tolower(trim(a[2]))
		}
	}
	close(new)
	while ((getline line < resfile) > 0) {
		if (line == "" || line ~ /^#/) continue
		comma = index(line, ",")
		if (comma > 1) {
			c = substr(line, 1, comma - 1)
			r = substr(line, comma + 1)
			sub(/\r$/, "", r)
			res[c] = r
		}
	}
	close(resfile)
	for (i = 1; i <= n_new; i++) {
		c = newcase[i]
		selected = 1
		if (!mismatch && (c in res) && (c in oldhash) && (c in newhash) &&
		    newhash[c] == oldhash[c])
			selected = 0
		if (selected) {
			if (list_out == "-")
				print c
			else
				print c > list_out
		} else {
			if (reused_out == "-")
				print c "," res[c]
			else
				print c "," res[c] > reused_out
		}
	}
	if (list_out != "-")
		close(list_out)
	if (reused_out != "-")
		close(reused_out)
}'
