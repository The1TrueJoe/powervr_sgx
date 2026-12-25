#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
"""Text checks for tools/lint/lint.sh. Each prints "path:line:col: message".

  names [FILE...]     forbidden names (.github/lint/forbidden-names.txt) in the
                      tracked files and their paths, or in the files given
  names-text LABEL    the same, in text on stdin (commit messages, PR text)
  text FILE...        em dashes in Markdown prose and in code, trailing
                      whitespace, a missing final newline
  diffdiag CHECK      a unified diff on stdin (git clang-format --diff) as one
                      message per hunk, with the suggested lines
  selftest
"""
import os
import re
import subprocess
import sys

NAMES_FILE = ".github/lint/forbidden-names.txt"  # and -tests.txt, its samples
EM_DASH = "\u2014"
MD_EXT = (".md", ".markdown")
CODE_EXT = (".c", ".h", ".cc", ".cpp", ".py", ".sh", ".rs")
NO_WS_CHECK = (".patch", ".diff")


def load_names(path=NAMES_FILE):
    pats = []
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if line and not line.startswith("#"):
                pats.append(line)
    return re.compile("|".join(f"(?:{p})" for p in pats), re.I)


def exempt(path):
    return path == ".github" or path.startswith(".github/")


def read_text(path):
    try:
        with open(path, "rb") as f:
            data = f.read()
    except (IsADirectoryError, FileNotFoundError):
        return None
    if b"\0" in data[:8192]:
        return None
    return data.decode("utf-8", errors="replace")


def names(files):
    rx = load_names()
    if not files:
        out = subprocess.run(["git", "ls-files", "-z"], capture_output=True, check=True).stdout
        files = [f for f in out.decode().split("\0") if f]
    bad = 0
    for path in files:
        if exempt(path):
            continue
        m = rx.search(path)
        if m:
            print(f"{path}:1:1: the path contains the forbidden name \"{m.group(0)}\"")
            bad += 1
        text = read_text(path)
        if text is None:
            continue
        for n, line in enumerate(text.splitlines(), 1):
            for m in rx.finditer(line):
                print(f"{path}:{n}:{m.start() + 1}: forbidden name \"{m.group(0)}\": "
                      "describe the hardware generically (docs/CORES.md names the chips)")
                bad += 1
    return bad


def names_text(label):
    rx = load_names()
    bad = 0
    for n, line in enumerate(sys.stdin.read().splitlines(), 1):
        for m in rx.finditer(line):
            print(f"{label}:{n}:{m.start() + 1}: forbidden name \"{m.group(0)}\"")
            bad += 1
    return bad


INLINE_CODE = re.compile(r"(`+)(?:(?!\1).)+?\1")


def md_prose_lines(text):
    """(line number, line with code spans blanked) for Markdown prose lines."""
    fence = None
    for n, line in enumerate(text.splitlines(), 1):
        s = line.lstrip()
        m = re.match(r"(`{3,}|~{3,})", s)
        if fence:
            if m and m.group(1)[0] == fence[0] and len(m.group(1)) >= len(fence):
                fence = None
            continue
        if m:
            fence = m.group(1)
            continue
        if line.startswith("    ") or line.startswith("\t"):
            continue  # indented code block (or a nested list line; rare with dashes)
        yield n, INLINE_CODE.sub(lambda c: " " * len(c.group(0)), line)


def text_checks(files):
    bad = 0
    for path in files:
        text = read_text(path)
        if text is None or not text:
            continue
        lower = path.lower()
        if lower.endswith(MD_EXT):
            lines = md_prose_lines(text)
        elif lower.endswith(CODE_EXT):
            lines = enumerate(text.splitlines(), 1)
        else:
            lines = ()
        for n, line in lines:
            col = line.find(EM_DASH)
            if col >= 0:
                print(f"{path}:{n}:{col + 1}: em dash: use a comma, a colon, parentheses "
                      "or two sentences (fenced code and `code spans` are exempt)")
                bad += 1
        if lower.endswith(NO_WS_CHECK):
            continue
        all_lines = text.split("\n")
        for n, line in enumerate(all_lines, 1):
            stripped = line.rstrip("\r")
            kept = stripped.rstrip(" \t")
            if kept != stripped:
                print(f"{path}:{n}:{len(kept) + 1}: trailing whitespace")
                bad += 1
        if not text.endswith("\n"):
            print(f"{path}:{len(all_lines)}:1: no newline at the end of the file")
            bad += 1
    return bad


def diffdiag(check):
    """git clang-format --diff output -> one message per hunk."""
    path = None
    hunk = None
    bad = 0

    def flush():
        nonlocal bad
        if hunk:
            start, count, plus = hunk
            # %0A is a line break in a GitHub annotation
            sep = "%0A" if os.environ.get("GITHUB_ACTIONS") else "\n    "
            end = start + max(count, 1) - 1
            span = f"line {start}" if end == start else f"lines {start}-{end}"
            print(f"{path}:{start}:1: {check} would rewrite {span} as:{sep}{sep.join(plus)}")
            bad += 1

    for line in sys.stdin.read().splitlines():
        if line.startswith("+++ "):
            flush()
            hunk = None
            path = line[4:]
            path = path[2:] if path.startswith("b/") else path
        elif line.startswith("@@"):
            flush()
            m = re.match(r"@@ -(\d+)(?:,(\d+))? \+\d+(?:,\d+)? @@", line)
            hunk = [int(m.group(1)), int(m.group(2) or 1), []]
        elif hunk is not None and line.startswith("+"):
            hunk[2].append(line[1:] or " ")
    flush()
    return bad


def selftest():
    import tempfile
    rx = load_names()
    with open(".github/lint/forbidden-names-tests.txt", encoding="utf-8") as f:
        for line in f:
            kind, _, sample = line.rstrip("\n").partition(" ")
            if kind in ("hit", "miss"):
                assert bool(rx.search(sample)) == (kind == "hit"), line
    md = "a \u2014 b\n```\nc \u2014 d\n```\n`e \u2014 f` ok\ng  \nno newline"
    with tempfile.NamedTemporaryFile("w", suffix=".md", delete=False, encoding="utf-8") as f:
        f.write(md)
    out = subprocess.run([sys.executable, "-I", __file__, "text", f.name],
                         capture_output=True, text=True).stdout
    os.unlink(f.name)
    got = [ln.split(":", 3)[1] + ":" + ln.split(":", 3)[3].split(":")[0].strip()
           for ln in out.splitlines()]
    assert got == ["1:em dash", "6:trailing whitespace", "7:no newline at the end of the file"], got
    print("selftest ok")
    return 0


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 2
    cmd, args = argv[1], argv[2:]
    if cmd == "names":
        return 1 if names(args) else 0
    if cmd == "names-text":
        return 1 if names_text(args[0] if args else "stdin") else 0
    if cmd == "text":
        return 1 if text_checks(args) else 0
    if cmd == "diffdiag":
        return 1 if diffdiag(args[0] if args else "formatter") else 0
    if cmd == "selftest":
        return selftest()
    print(__doc__)
    return 2


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv))
    except Exception:  # exit 1 means "found problems": a crash must not look like that
        import traceback
        traceback.print_exc()
        sys.exit(2)
