#!/bin/sh
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
#
# The lint checks, as the lint workflow runs them. Each check looks only at the
# lines your branch adds (against the merge base with origin/dev), except
# "names", which reads every file.
#
#   tools/lint/lint.sh                 every check
#   tools/lint/lint.sh python shell    some checks
#   LINT_BASE=origin/main tools/lint/lint.sh
#   LINT_ALL=1 tools/lint/lint.sh text  every file, every line
#
# Checks: names text spelling python shell yaml markdown actions kernel mesa commits
# A check whose tool isn't installed is skipped with a note (CI installs all).
# CONTRIBUTING.md, "Lint", lists the tools.
set -u

top=$(git rev-parse --show-toplevel) || exit 2
cd "$top" || exit 2
here=tools/lint
BASE=${LINT_BASE:-origin/dev}
PY=${PYTHON:-python3}
strict=${LINT_STRICT:-}
all=
[ -n "${LINT_ALL:-}" ] && all=--all

git rev-parse -q --verify "$BASE^{commit}" >/dev/null || {
	echo "lint: no $BASE; run git fetch origin, or set LINT_BASE" >&2
	exit 2
}
MB=$(git merge-base "$BASE" HEAD) || {
	echo "lint: HEAD and $BASE share no history; set LINT_BASE" >&2
	exit 2
}
out=$(mktemp) || exit 2
trap 'rm -f "$out"' EXIT
G="git -c core.quotePath=false"

# Paths no style check reads: code kept as its upstream wrote it, and data.
EXCLUDE='^(kernel/|video/clovertrail/|mesa/patches/|docs/log/data/|LICENSES/)|\.(patch|diff)$|^tools/lint/(en-GB_to_en-US|codespell-ignore)\.txt$'

# Files changed since the merge base that still exist, matching an ERE
# (with LINT_ALL, every tracked file).
changed() {
	if [ -n "$all" ]; then
		$G ls-files
	else
		$G diff --name-only --no-renames --diff-filter=d "$MB" --
	fi | grep -E "$1" | grep -Ev "$EXCLUDE" || true
}

have() {
	command -v "$1" >/dev/null 2>&1 && return 0
	if [ -n "$strict" ]; then
		echo "::error::lint: $1 is not installed"
		exit 1
	fi
	echo "lint: skipping $check, $1 is not installed" >&2
	return 1
}

# The messages in $out on lines this change adds, as annotations. When the
# tool exited non-zero, it must have printed something difffilter can read.
filter() {
	$PY -I "$here/difffilter.py" --check "$check" --base "$BASE" $all --fix "$1" \
		${tool_failed:+--tool-failed} < "$out"
}

# tool OK_CODES CMD...: CMD's output into $out. An exit code outside OK_CODES
# means the tool broke rather than found problems: show its output and fail.
tool() {
	ok=$1
	shift
	"$@" > "$out" 2>&1
	trc=$?
	tool_failed=
	[ "$trc" = 0 ] || tool_failed=1
	case " $ok " in *" $trc "*) return 0 ;; esac
	cat "$out"
	say error "$check: $1 exited $trc, so it did not check anything"
	return 1
}

# onlist LIST OK_CODES CMD...: tool, with each line of LIST as an argument.
onlist() {
	list=$1
	shift
	if [ -z "$list" ]; then
		: > "$out"
		tool_failed=
		return 0
	fi
	set -f
	oifs=$IFS
	IFS='
'
	# shellcheck disable=SC2086 # one path per line
	tool "$@" $list
	r=$?
	IFS=$oifs
	set +f
	return $r
}

run_names() {
	$PY -I "$here/textcheck.py" selftest >/dev/null || return 1
	tool "0 1" $PY -I "$here/textcheck.py" names || return 1
	$PY -I "$here/difffilter.py" --check names --all ${tool_failed:+--tool-failed} < "$out" \
		--fix "describe the hardware generically; .github/lint/forbidden-names.txt lists the names"
}

run_text() {
	onlist "$(changed '.')" "0 1" $PY -I "$here/textcheck.py" text || return 1
	filter \
		"remove trailing spaces, end files with a newline, replace em dashes in prose"
}

run_spelling() {
	have codespell || return 0
	# codespell exits 65 when it finds something; GitHub's cancelled() function
	# keeps its spelling
	onlist "$(changed '\.(md|txt|rst|c|h|cc|cpp|py|sh|rs|ya?ml|toml|astro|mdx)$|(^|/)[^./]+$')" \
		"0 65" codespell --builtin clear,rare,en-GB_to_en-US \
		-D - -D "$here/en-GB_to_en-US.txt" -I "$here/codespell-ignore.txt" -q 3 \
		--ignore-regex '\bcancelled\(\)' || return 1
	filter \
		"use American spelling: codespell -w FILE, then check the result"
}

run_python() {
	have ruff || return 0
	onlist "$(changed '\.py$')" "0 1" ruff check --config "$here/ruff.toml" \
		--output-format concise --no-fix || return 1
	filter \
		"ruff check --config $here/ruff.toml --fix FILE"
}

shell_files() {
	changed '.' | while IFS= read -r f; do
		case $f in
		*.sh) echo "$f" ;;
		*.*) ;;
		*) case $(head -c 64 "$f" 2>/dev/null | head -1) in
			'#!/bin/sh'*|'#!/bin/bash'*|'#!/usr/bin/env sh'*|'#!/usr/bin/env bash'*) echo "$f" ;;
			esac ;;
		esac
	done
}

run_shell() {
	have shellcheck || return 0
	onlist "$(shell_files)" "0 1" shellcheck -f gcc -S warning -x || return 1
	filter \
		"shellcheck FILE; https://www.shellcheck.net/wiki/ explains each SCnnnn"
}

run_yaml() {
	have yamllint || return 0
	onlist "$(changed '\.ya?ml$')" "0 1" yamllint -f parsable -c "$here/yamllint.yml" || return 1
	filter \
		"yamllint -c $here/yamllint.yml FILE"
}

run_markdown() {
	have markdownlint-cli2 || return 0
	onlist "$(changed '\.md$')" "0 1" markdownlint-cli2 --config "$here/.markdownlint-cli2.yaml" ||
		return 1
	filter \
		"markdownlint-cli2 --config $here/.markdownlint-cli2.yaml --fix FILE"
}

run_actions() {
	have actionlint || return 0
	# run: blocks get the same shellcheck level as the shell check
	SHELLCHECK_OPTS='-S warning'
	export SHELLCHECK_OPTS
	onlist "$(changed '^\.github/workflows/.*\.ya?ml$')" "0 1" \
		actionlint -oneline || return 1
	filter \
		"actionlint FILE"
	# every action by a commit SHA, never a tag (tools/lint/pincheck.py)
	$PY -I "$here/pincheck.py" --selftest > /dev/null || return 1
	onlist "$(changed '^\.github/workflows/.*\.ya?ml$')" "0 1" $PY -I "$here/pincheck.py" || return 1
	filter \
		"pin it: owner/repo@<40 hex> # vN (gh api repos/OWNER/REPO/commits/TAG --jq .sha)"
}

# checkpatch.pl and kernel-doc from a kernel tree: KERNEL_SCRIPTS=path/to/linux
# (drm/tests/ is user-space test code, so checkpatch skips it)
run_kernel() {
	files=$(changed '^drm/.*\.[ch]$' | grep -Ev '\.mod\.c$|_trace\.h$|^drm/tests/')
	[ -n "$files" ] || return 0
	L=${KERNEL_SCRIPTS:-}
	if [ -z "$L" ] || [ ! -f "$L/scripts/checkpatch.pl" ]; then
		[ -n "$strict" ] && { echo "::error::lint: KERNEL_SCRIPTS is not set"; exit 1; }
		echo "lint: skipping kernel, set KERNEL_SCRIPTS to a Linux tree" >&2
		return 0
	fi
	rc=0
	onlist "$files" "0 1" perl "$L/scripts/checkpatch.pl" --strict --no-tree --terse --show-types \
		--ignore FILE_PATH_CHANGES,SPDX_LICENSE_TAG -f || return 1
	filter "perl \$KERNEL_SCRIPTS/scripts/checkpatch.pl --strict --no-tree -f FILE" || rc=1
	# kernel-doc prints "Warning: path:line message"; it exits non-zero only
	# when it can't run
	onlist "$files" "0" "$PY" "$L/scripts/kernel-doc" -none -Wall || return 1
	sed -e 's/^[A-Za-z]*: //' -e 's/^\([^ :]*:[0-9][0-9]*\) /\1: /' "$out" > "$out.kd" &&
		mv "$out.kd" "$out"
	filter "\$KERNEL_SCRIPTS/scripts/kernel-doc -none -Wall FILE" || rc=1
	return $rc
}

run_mesa() {
	cf=${CLANG_FORMAT:-clang-format}
	have "$cf" || return 0
	have git-clang-format || return 0
	[ -n "$(changed '^mesa/src/.*\.(c|h|cc|cpp)$')" ] || return 0
	# only the lines this change touches; .clang-format comes from the tree
	tool "0 1" git-clang-format --binary "$cf" --diff --extensions c,h,cc,cpp "$MB" -- mesa/src ||
		return 1
	$PY -I "$here/textcheck.py" diffdiag clang-format < "$out" > "$out.cf"
	case $? in
	0 | 1) ;;
	*)
		cat "$out.cf"
		say error "$check: textcheck.py diffdiag failed, so nothing was checked"
		return 1
		;;
	esac
	mv "$out.cf" "$out"
	# a warning: the driver has never been clang-formatted as a whole, and a
	# contributor isn't held to more than the code around theirs
	$PY -I "$here/difffilter.py" --check "$check" --base "$BASE" $all --warn \
		--fix "git clang-format $MB -- mesa/src" ${tool_failed:+--tool-failed} < "$out"
}

# A GitHub annotation in CI, a plain line otherwise.
say() {
	if [ -n "${GITHUB_ACTIONS:-}" ]; then echo "::$1::$2"; else echo "$1: $2"; fi
}

# Commits on this branch. A long subject or a fixup/WIP commit is a warning:
# history is never rewritten, so an error there could never clear. A
# forbidden name in a message is an error (a maintainer supersedes the PR).
run_commits() {
	rc=0
	for c in $(git rev-list --no-merges "$MB..HEAD"); do
		s=$(git log -1 --format=%s "$c")
		h=$(git log -1 --format=%h "$c")
		n=${#s}
		case $s in
		fixup!*|squash!*|amend!*|WIP*|wip*|'[WIP]'*|'Draft:'*)
			say warning "commit $h \"$s\": a fixup or WIP commit; next time fold it into the commit it fixes" ;;
		esac
		if [ "$n" -gt 100 ]; then
			say warning "commit $h: the subject is $n characters; keep it to 100 (75 for a kernel patch)"
		elif [ "$n" -gt 75 ] && git diff-tree --no-commit-id --name-only -r "$c" | grep -q '^drm/'; then
			say warning "commit $h: the subject is $n characters; a kernel patch keeps it to 75"
		fi
		git log -1 --format=%B "$c" | $PY -I "$here/textcheck.py" names-text "commit $h" ||
			rc=1
	done
	# pull request text, from the lint workflow
	if [ -n "${PR_TEXT_FILE:-}" ] && [ -f "$PR_TEXT_FILE" ]; then
		$PY -I "$here/textcheck.py" names-text "pull request title and description" \
			< "$PR_TEXT_FILE" || rc=1
	fi
	return $rc
}

checks=${*:-names text spelling python shell yaml markdown actions kernel mesa commits}
fail=
for check in $checks; do
	case $check in
	names|text|spelling|python|shell|yaml|markdown|actions|kernel|mesa|commits) ;;
	*) echo "lint: unknown check $check" >&2; exit 2 ;;
	esac
	if ! "run_$check"; then
		fail="$fail $check"
	fi
done
if [ -n "$fail" ]; then
	echo "lint: failed:$fail" >&2
	exit 1
fi
echo "lint: ok ($checks)" >&2
