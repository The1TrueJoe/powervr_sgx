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
MB=$(git merge-base "$BASE" HEAD)

# Paths no style check reads: code kept as its upstream wrote it, and data.
EXCLUDE='^(kernel/|video/clovertrail/|mesa/patches/|docs/log/data/|LICENSES/)|\.(patch|diff)$|^tools/lint/(en-GB_to_en-US|codespell-ignore)\.txt$'

# Files changed since the merge base that still exist, matching an ERE
# (with LINT_ALL, every tracked file).
changed() {
	if [ -n "$all" ]; then
		git ls-files
	else
		git diff --name-only --no-renames --diff-filter=d "$MB" --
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

filter() {
	$PY -I "$here/difffilter.py" --check "$check" --base "$BASE" $all --fix "$1"
}

# xargs with no input runs nothing
xa() { tr '\n' '\0' | xargs -0 -r "$@"; }

run_names() {
	$PY -I "$here/textcheck.py" selftest >/dev/null || return 1
	$PY -I "$here/textcheck.py" names | $PY -I "$here/difffilter.py" --check names --all \
		--fix "describe the hardware generically; .github/lint/forbidden-names.txt lists the names"
}

run_text() {
	changed '.' | xa $PY -I "$here/textcheck.py" text | filter \
		"remove trailing spaces, end files with a newline, replace em dashes in prose"
}

run_spelling() {
	have codespell || return 0
	changed '\.(md|txt|rst|c|h|cc|cpp|py|sh|rs|ya?ml|toml|astro|mdx)$|(^|/)[^./]+$' |
		xa codespell --builtin clear,rare,en-GB_to_en-US \
			-D - -D "$here/en-GB_to_en-US.txt" \
			-I "$here/codespell-ignore.txt" -q 3 | filter \
		"use American spelling: codespell -w FILE, then check the result"
}

run_python() {
	have ruff || return 0
	changed '\.py$' | xa ruff check --config "$here/ruff.toml" \
		--output-format concise --no-fix | filter \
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
	shell_files | xa shellcheck -f gcc -S warning -x | filter \
		"shellcheck FILE; https://www.shellcheck.net/wiki/ explains each SCnnnn"
}

run_yaml() {
	have yamllint || return 0
	changed '\.ya?ml$' | xa yamllint -f parsable -c "$here/yamllint.yml" | filter \
		"yamllint -c $here/yamllint.yml FILE"
}

run_markdown() {
	have markdownlint-cli2 || return 0
	changed '\.md$' | xa markdownlint-cli2 --config "$here/.markdownlint-cli2.yaml" 2>&1 | filter \
		"markdownlint-cli2 --config $here/.markdownlint-cli2.yaml --fix FILE"
}

run_actions() {
	have actionlint || return 0
	# run: blocks get the same shellcheck level as the shell check
	changed '^\.github/workflows/.*\.ya?ml$' | SHELLCHECK_OPTS='-S warning' xa actionlint -oneline | filter \
		"actionlint FILE"
}

# checkpatch.pl and kernel-doc from a kernel tree: KERNEL_SCRIPTS=path/to/linux
run_kernel() {
	files=$(changed '^drm/.*\.[ch]$' | grep -Ev '\.mod\.c$|_trace\.h$')
	[ -n "$files" ] || return 0
	L=${KERNEL_SCRIPTS:-}
	if [ -z "$L" ] || [ ! -f "$L/scripts/checkpatch.pl" ]; then
		[ -n "$strict" ] && { echo "::error::lint: KERNEL_SCRIPTS is not set"; exit 1; }
		echo "lint: skipping kernel, set KERNEL_SCRIPTS to a Linux tree" >&2
		return 0
	fi
	rc=0
	# shellcheck disable=SC2086 # one path per word
	perl "$L/scripts/checkpatch.pl" --strict --no-tree --terse --show-types \
		--ignore FILE_PATH_CHANGES,SPDX_LICENSE_TAG -f $files | filter \
		"perl \$KERNEL_SCRIPTS/scripts/checkpatch.pl --strict --no-tree -f FILE" || rc=1
	# kernel-doc prints "Warning: path:line message"; it exits non-zero only
	# when it can't run
	# shellcheck disable=SC2086
	if ! kd=$("$PY" "$L/scripts/kernel-doc" -none -Wall $files 2>&1); then
		printf '%s\n' "$kd"
		say error "kernel-doc did not run"
		return 1
	fi
	printf '%s\n' "$kd" |
		sed -e 's/^[A-Za-z]*: //' -e 's/^\([^ :]*:[0-9][0-9]*\) /\1: /' | filter \
		"\$KERNEL_SCRIPTS/scripts/kernel-doc -none -Wall FILE" || rc=1
	return $rc
}

run_mesa() {
	cf=${CLANG_FORMAT:-clang-format}
	have "$cf" || return 0
	have git-clang-format || return 0
	[ -n "$(changed '^mesa/src/.*\.(c|h|cc|cpp)$')" ] || return 0
	# only the lines this change touches; .clang-format comes from the tree
	git-clang-format --binary "$cf" --diff --extensions c,h,cc,cpp "$MB" -- mesa/src |
		$PY -I "$here/textcheck.py" diffdiag clang-format | filter \
		"git clang-format $MB -- mesa/src"
}

# A GitHub annotation in CI, a plain line otherwise.
say() {
	if [ -n "${GITHUB_ACTIONS:-}" ]; then echo "::$1::$2"; else echo "$1: $2"; fi
}

# Commits on this branch: subject length, no fixup/WIP, no forbidden names.
run_commits() {
	rc=0
	for c in $(git rev-list --no-merges "$MB..HEAD"); do
		s=$(git log -1 --format=%s "$c")
		h=$(git log -1 --format=%h "$c")
		n=${#s}
		case $s in
		fixup!*|squash!*|amend!*|WIP*|wip*|'[WIP]'*|'Draft:'*)
			say error "commit $h \"$s\": a fixup or WIP commit; fold it into the commit it fixes (git rebase -i --autosquash)"
			rc=1 ;;
		esac
		if [ "$n" -gt 100 ]; then
			say error "commit $h: the subject is $n characters; keep it to 100 (75 for a kernel patch)"
			rc=1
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
