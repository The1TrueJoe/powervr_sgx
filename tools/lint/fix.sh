#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
#
# Fix what a tool can fix of the lint findings on the lines a branch adds, in
# the working tree: spelling (codespell -w), trailing spaces and final
# newlines, Markdown (markdownlint-cli2 --fix), Python (ruff --fix) and Mesa C
# (git clang-format). The lint-fix workflow runs it on a pull request and
# uploads the result as a patch; review it before you commit it. Em dashes,
# kernel style and forbidden names need a person.
#
#   tools/lint/fix.sh [DIR]      DIR: the checkout to fix (default: this one)
#   LINT_BASE=origin/main tools/lint/fix.sh
#
# It runs this copy's settings on DIR's files and runs nothing from DIR.
set -u

here=$(cd "$(dirname "$0")" && pwd) || exit 2
cd "${1:-.}" || exit 2
top=$(git rev-parse --show-toplevel) || exit 2
cd "$top" || exit 2
BASE=${LINT_BASE:-origin/dev}
PY=${PYTHON:-python3}
MB=$(git merge-base "$BASE" HEAD) || {
	echo "fix: HEAD and $BASE share no history; set LINT_BASE" >&2
	exit 2
}
G="git -c core.quotePath=false"

# as tools/lint/lint.sh
EXCLUDE='^(kernel/|video/clovertrail/|mesa/patches/|docs/log/data/|LICENSES/)|\.(patch|diff)$|^tools/lint/(en-GB_to_en-US|codespell-ignore)\.txt$'

changed() {
	$G diff --name-only --no-renames --diff-filter=d "$MB" HEAD -- |
		grep -E "$1" | grep -Ev "$EXCLUDE" || true
}

# FIX_SKIP: fixers not to run, e.g. "markdown" on a checkout you don't trust
# (markdownlint-cli2 loads .markdownlint-cli2.cjs files from the tree)
have() {
	case " ${FIX_SKIP:-} " in *" $2 "*) echo "fix: skipping $2" >&2; return 1 ;; esac
	command -v "$1" >/dev/null 2>&1 && return 0
	echo "fix: skipping $2, $1 is not installed" >&2
	return 1
}

# onlist LIST CMD...: CMD with each line of LIST as an argument
onlist() {
	list=$1
	shift
	[ -n "$list" ] || return 0
	set -f
	oifs=$IFS
	IFS='
'
	# shellcheck disable=SC2086 # one path per line
	"$@" $list
	r=$?
	IFS=$oifs
	set +f
	return $r
}

text=$(changed '.')

# the line-for-line fixes first, then back out what they did to lines the
# branch didn't add
if have codespell spelling; then
	onlist "$(changed '\.(md|txt|rst|c|h|cc|cpp|py|sh|rs|ya?ml|toml|astro|mdx)$|(^|/)[^./]+$')" \
		codespell -w --builtin clear,rare,en-GB_to_en-US \
		-D - -D "$here/en-GB_to_en-US.txt" -I "$here/codespell-ignore.txt" -q 3 \
		--ignore-regex '\bcancelled\(\)' >/dev/null
fi
onlist "$text" $PY -I "$here/fixlines.py" whitespace || exit 2
onlist "$text" $PY -I "$here/fixlines.py" keep-added "$MB" || exit 2

if have markdownlint-cli2 markdown; then
	onlist "$(changed '\.md$')" markdownlint-cli2 --fix --config "$here/.markdownlint-cli2.yaml" \
		>/dev/null
fi
if have ruff python; then
	onlist "$(changed '\.py$')" ruff check --fix --quiet --config "$here/ruff.toml" >/dev/null
fi
if have git-clang-format mesa && have "${CLANG_FORMAT:-clang-format}" mesa &&
	[ -n "$(changed '^mesa/src/.*\.(c|h|cc|cpp)$')" ]; then
	git-clang-format --binary "${CLANG_FORMAT:-clang-format}" --force \
		--extensions c,h,cc,cpp "$MB" -- mesa/src >/dev/null
fi
$G diff --stat
exit 0
