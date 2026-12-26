#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
#
# check-names.sh: the driver's constants follow docs/NAMING.md.
#
# Reports, for drm/powervr_sgx/*.c and *.h (and with --blit,
# drm/tests/powervr_sgx_blit.c):
#   - a #define *_FLAG that isn't BIT(<stem>_SHIFT), alone on its line;
#   - a #define *_MASK that isn't GENMASK(...);
#   - a #define *_SHIFT that isn't a plain number;
#   - a shift by a number (x << 3, x >> 1) in code, outside comments;
#   - BIT(<number>) in code, outside a #define.
# Comments and string literals are ignored everywhere, and a shift or BIT()
# in a #define is left alone.
# It exits 0 when there is nothing to report and 1 otherwise.
#
#   tools/check-names.sh [--blit] [dir]
#
# dir defaults to the drm/powervr_sgx directory beside this script.

set -u

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/.." && pwd)
blit=0
dir=
for a in "$@"; do
	case $a in
	--blit) blit=1 ;;
	-h | --help) sed -n '3,/^$/s/^# \{0,1\}//p' "$0"; exit 0 ;;
	*) dir=$a ;;
	esac
done
[ -n "$dir" ] || dir=$root/drm/powervr_sgx

files=$(ls "$dir"/*.c "$dir"/*.h 2>/dev/null)
[ $blit = 1 ] && files="$files $root/drm/tests/powervr_sgx_blit.c"
[ -n "$files" ] || { echo "check-names: no files under $dir" >&2; exit 2; }

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT INT TERM

# A copy of one file with comments and string literals blanked out, its line
# count kept, so the passes below see code only.
strip() {
	awk '
	BEGIN { inc = 0 }
	{
		line = $0
		out = ""
		i = 1
		n = length(line)
		while (i <= n) {
			c = substr(line, i, 1)
			if (inc) {
				if (c == "*" && substr(line, i + 1, 1) == "/") {
					inc = 0
					i += 2
					out = out "  "
				} else {
					i++
					out = out " "
				}
				continue
			}
			if (c == "/" && substr(line, i + 1, 1) == "*") {
				inc = 1
				i += 2
				out = out "  "
				continue
			}
			if (c == "/" && substr(line, i + 1, 1) == "/") {
				break
			}
			if (c == "\"") {
				out = out " "
				i++
				while (i <= n && substr(line, i, 1) != "\"") {
					if (substr(line, i, 1) == "\\") {
						out = out "  "
						i++
					} else {
						out = out " "
					}
					i++
				}
				if (i <= n) {
					out = out " "
					i++
				}
				continue
			}
			out = out c
			i++
		}
		print out
	}'
}

# The defines, one "line<TAB>#define body" per line. A define continued onto
# the next line is reported as it stands, so it has to be one line.
defines() {
	awk '
	{
		if ($0 ~ /^[ \t]*#[ \t]*define/) {
			body = $0
			gsub(/[ \t]+/, " ", body)
			sub(/^ /, "", body)
			print NR "\t" body
		}
	}'
}

: > "$tmp/out"
n=0
for f in $files; do
	strip < "$f" > "$tmp/code"

	defines < "$tmp/code" | while IFS='	' read -r ln body; do
		rest=${body#*define }
		rest=${rest#"${rest%%[! ]*}"}
		name=${rest%% *}
		val=${rest#* }
		[ "$val" = "$rest" ] && val=
		val=${val%"${val##*[! ]}"}
		case ${name##*_} in
		FLAG)
			stem=$(printf '%s' "$name" | sed 's/_FLAG$//')
			want="BIT(${stem}_SHIFT)"
			[ "$val" = "$want" ] && continue
			printf '%s:%s: a _FLAG that is not %s: %s = %s\n' "$f" "$ln" "$want" "$name" "$val" ;;
		MASK)
			case $val in
			GENMASK\(*\)*) ;;
			\(GENMASK\(*\)*) ;;
			"") ;;
			*) printf '%s:%s: a _MASK that is not GENMASK: %s = %s\n' \
				"$f" "$ln" "$name" "$val" ;;
			esac ;;
		SHIFT)
			case $val in
			# One decimal number, 0-63.
			[0-9]) ;;
			[0-9][0-9]) ;;
			*) printf '%s:%s: a _SHIFT that is not a number: %s = %s\n' \
				"$f" "$ln" "$name" "$val" ;;
			esac ;;
		esac
	done >> "$tmp/out"

	awk -v file="$f" '
	{
		if ($0 ~ /^[ \t]*#/) {	# in a define: not code
			next
		}
		if ($0 ~ /^[ \t]*enum([ \t(]|$)/)	# in an enum: its members are names
			inenum = 1
		if (inenum) {
			if ($0 ~ /^[ \t]*};/)
				inenum = 0
			next
		}
		l = $0
		t = l
		gsub(/[ \t]+/, " ", t)
		if (t ~ /[^-]<< ?[0-9]/ || t ~ /[^>]>> ?[0-9]/)
			printf "%s:%d: a shift by a number: %s\n", file, NR, l
		if (t ~ /BIT ?\( ?[0-9]/)
			printf "%s:%d: BIT() of a number outside a #define: %s\n", file, NR, l
	}' "$tmp/code" >> "$tmp/out"
done

n=$(wc -l < "$tmp/out")
cat "$tmp/out"
[ "$n" = 0 ] || exit 1
exit 0
