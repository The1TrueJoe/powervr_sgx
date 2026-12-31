#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
"""Line-level helpers for tools/lint/fix.sh. Each runs in the checkout being fixed.

    fixlines.py whitespace FILE...   strip trailing spaces, end with one newline
                                     (.patch and .diff files keep theirs)
    fixlines.py keep-added MB FILE...
        undo every change to a line the branch didn't add (git diff MB HEAD),
        in files whose line count the fixers left alone
"""
import re
import subprocess
import sys


def added(mb, path):
    diff = subprocess.run(["git", "-c", "core.quotePath=false", "diff", "-U0", "--no-renames",
                           "--no-color", mb, "HEAD", "--", path],
                          capture_output=True, text=True, check=True).stdout
    lines = set()
    for line in diff.splitlines():
        m = re.match(r"@@ -\S+ \+(\d+)(?:,(\d+))? @@", line)
        if m:
            start, count = int(m.group(1)), int(m.group(2) or 1)
            lines.update(range(start, start + count))
    return lines


def head_text(path):
    p = subprocess.run(["git", "show", f"HEAD:{path}"], capture_output=True)
    return p.stdout.decode("utf-8") if p.returncode == 0 else None


def keep_added(mb, files):
    for path in files:
        try:
            with open(path, encoding="utf-8", newline="") as f:
                now = f.read()
            old = head_text(path)
        except (OSError, UnicodeDecodeError):
            continue
        if old is None or old == now:
            continue
        a, b = old.splitlines(keepends=True), now.splitlines(keepends=True)
        if len(a) != len(b):
            print(f"fixlines: {path}: line count changed, left as the fixers wrote it",
                  file=sys.stderr)
            continue
        ok = added(mb, path)
        out = [new if n in ok else orig for n, (orig, new) in enumerate(zip(a, b), 1)]
        with open(path, "w", encoding="utf-8", newline="") as f:
            f.write("".join(out))


def whitespace(files):
    for path in files:
        if path.endswith((".patch", ".diff")):
            continue
        try:
            with open(path, encoding="utf-8", newline="") as f:
                text = f.read()
        except (OSError, UnicodeDecodeError):
            continue
        if not text:
            continue
        lines = [re.sub(r"[ \t]+(\r?)$", r"\1", ln) for ln in text.split("\n")]
        fixed = "\n".join(lines).rstrip("\n") + "\n"
        if fixed != text:
            with open(path, "w", encoding="utf-8", newline="") as f:
                f.write(fixed)


def main(argv):
    if len(argv) >= 2 and argv[1] == "whitespace":
        whitespace(argv[2:])
        return 0
    if len(argv) >= 3 and argv[1] == "keep-added":
        keep_added(argv[2], argv[3:])
        return 0
    print(__doc__)
    return 2


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv))
    except Exception:  # a crash must not look like a clean run
        import traceback
        traceback.print_exc()
        sys.exit(2)
