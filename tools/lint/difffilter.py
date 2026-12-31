#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
"""Keep the linter messages that fall on lines this change adds.

Reads "path:line[:col][:] message" lines on stdin (gcc, ruff, shellcheck -f gcc,
yamllint -f parsable, markdownlint-cli2, checkpatch --terse, kernel-doc, the
text checks), drops those on lines the change doesn't add, and prints the
rest: as GitHub annotations under GitHub Actions, as they came otherwise.
Exits 1 if anything is left. Lines that aren't messages are dropped.

  difffilter.py --check NAME --base REV [--all] [--fix "command"]

--base: compare the working tree with the merge base of REV and HEAD.
--all: keep every message (a whole-file run).
"""
import argparse
import os
import re
import subprocess
import sys

MSG = re.compile(
    r"^(?:\./)?(?P<path>[^:\s][^:]*?):(?P<line>\d+)(?::(?P<col>\d+))?[: ]\s*"
    r"(?:\[?(?P<sev>error|warning|note|info|style|ERROR|WARNING|CHECK)\]?:?\s*)?"
    r"(?P<msg>.*)$")


def added_lines(base):
    mb = subprocess.run(["git", "merge-base", base, "HEAD"], capture_output=True,
                        text=True, check=True).stdout.strip()
    diff = subprocess.run(["git", "-c", "core.quotePath=false", "diff", "-U0", "--no-renames", "--no-color", mb],
                          capture_output=True, text=True, check=True).stdout
    added = {}
    path = None
    for line in diff.splitlines():
        if line.startswith("+++ "):
            p = line[4:]
            path = None if p == "/dev/null" else (p[2:] if p.startswith("b/") else p)
        elif line.startswith("@@") and path:
            m = re.match(r"@@ -\S+ \+(\d+)(?:,(\d+))? @@", line)
            start, count = int(m.group(1)), int(m.group(2) or 1)
            added.setdefault(path, set()).update(range(start, start + count))
    return added


def esc(s, prop=False):
    s = s.replace("%", "%25").replace("\r", "%0D").replace("\n", "%0A")
    if prop:
        s = s.replace(":", "%3A").replace(",", "%2C")
    return s


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--check", required=True)
    ap.add_argument("--base")
    ap.add_argument("--all", action="store_true")
    ap.add_argument("--fix", default="")
    ap.add_argument("--warn", action="store_true",
                    help="report as warnings and pass (a check nobody is held to yet)")
    ap.add_argument("--tool-failed", action="store_true",
                    help="the tool exited non-zero: no message at all means it broke")
    a = ap.parse_args()
    added = None if a.all or not a.base else added_lines(a.base)
    gha = bool(os.environ.get("GITHUB_ACTIONS"))
    kept = []
    seen = 0
    for raw in sys.stdin.read().splitlines():
        m = MSG.match(raw)
        if not m:
            continue
        seen += 1
        path, line = m.group("path"), int(m.group("line"))
        if added is not None and line not in added.get(path, ()):
            continue
        item = (path, line, m.group("col"), m.group("sev"), m.group("msg"))
        if item not in kept:  # kernel-doc repeats itself
            kept.append(item)
    if a.tool_failed and not seen:
        print(f"::error title={esc(a.check, True)}::{a.check}: the tool exited non-zero but "
              "printed no problem this check can read, so it did not check anything"
              if gha else f"{a.check}: the tool exited non-zero but printed no problems")
        return 2
    for path, line, col, sev, msg in kept:
        if gha:
            # a GitHub annotation message keeps %0A breaks; textcheck makes them
            msg = msg.replace("\r", "")
            loc = f"file={esc(path, True)},line={line}" + (f",col={col}" if col else "")
            print(f"::{'warning' if a.warn else 'error'} {loc},title={esc(a.check, True)}::{msg}")
        else:
            print(f"{path}:{line}:{col + ':' if col else ''} {(sev + ': ') if sev else ''}{msg}")
    if kept:
        what = "warning(s)" if a.warn else "problem(s)"
        print(f"{a.check}: {len(kept)} {what} on lines this change adds.", file=sys.stderr)
        if a.fix:
            print(f"Fix: {a.fix}", file=sys.stderr)
        summary = os.environ.get("GITHUB_STEP_SUMMARY")
        if summary:
            with open(summary, "a", encoding="utf-8") as f:
                f.write(f"### {a.check}: {len(kept)} {what}\n\n")
                if a.fix:
                    f.write(f"Fix: `{a.fix}`\n\n")
                for path, line, col, sev, msg in kept[:200]:
                    f.write(f"- `{path}:{line}` {msg.split('%0A')[0]}\n")
                f.write("\n")
        return 0 if a.warn else 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
