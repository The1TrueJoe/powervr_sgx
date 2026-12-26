#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
"""Fail on a workflow step that uses an action by a tag or branch instead of a commit SHA.

    pincheck.py FILE...

A tag can be moved to other code after review; a 40-hex commit SHA cannot. Local actions (./path) are
the repository's own code and need no pin. A docker:// image needs its @sha256: digest. Prints
actionlint's one-line format (file:line:col: message [pin]) so tools/lint/lint.sh reads it like
actionlint's own findings. Dependabot (.github/dependabot.yml) proposes the updates.
"""
import re
import sys

USES = re.compile(r"^\s*(?:-\s+)?uses:\s*['\"]?([^\s'\"#]+)")
SHA = re.compile(r"@[0-9a-f]{40}$")
DIGEST = re.compile(r"@sha256:[0-9a-f]{64}$")


def problem(ref):
    if ref.startswith("./"):
        return None
    if ref.startswith("docker://"):
        return None if DIGEST.search(ref) else f"{ref} has no @sha256: digest"
    return None if SHA.search(ref) else f"{ref} is not pinned to a commit SHA (owner/repo@<40 hex> # vN)"


def check(path):
    out = []
    with open(path, encoding="utf-8") as f:
        for n, line in enumerate(f, 1):
            m = USES.match(line)
            msg = problem(m.group(1)) if m else None
            if msg:
                out.append(f"{path}:{n}:{m.start(1) + 1}: {msg} [pin]")
    return out


def selftest():
    sha = "0" * 40
    cases = [("actions/checkout@" + sha, True), ("actions/checkout@v4", False), ("./x/action.yml", True),
             ("a/b/c@main", False), ("docker://alpine:3", False), ("docker://alpine@sha256:" + "a" * 64, True),
             ("a/b@" + sha + "x", False), ("a/b@" + sha[:39], False)]
    bad = [r for r, ok in cases if (problem(r) is None) != ok]
    if bad:
        print(f"pincheck: wrong for {bad}")
        return 1
    print(f"pincheck: selftest {len(cases)}/{len(cases)}")
    return 0


def main(argv):
    if argv == ["--selftest"]:
        return selftest()
    found = [msg for p in argv for msg in check(p)]
    print("\n".join(found))
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
