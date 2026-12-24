#!/usr/bin/env python3
# Copyright © 2026 Joseph Telaak
# SPDX-License-Identifier: MIT
"""Compare two driver_diff.sh outputs: every program's exit status, compiled
programs (SGX_DUMP_CODE) and jobs (SGX_DUMP_JOBS), per core.

    compare.py BASE HEAD [--summary FILE] [--allow] [--unstable FILE]

Prints a markdown table (and appends it to FILE) and exits 1 when anything
differs, unless --allow (the pull request changes the driver's output on
purpose and says so). The mappings unstable.txt lists (core, program, address)
are compared without their contents ("*": all of the program's)."""

import argparse
import os
import sys


def files(root):
    """{relative path: bytes} of the compared files under root/<core>/<prog>"""
    out = {}
    for d, _, names in os.walk(root):
        for n in names:
            p = os.path.join(d, n)
            rel = os.path.relpath(p, root)
            if n == "log":
                continue
            with open(p, "rb") as f:
                out[rel] = f.read()
    return out


def unstable(path):
    """{(core, program): {address, or None for all}} whose contents differ from run to run"""
    out = {}
    if not path or not os.path.exists(path):
        return out
    with open(path) as f:
        for line in f:
            w = line.split("#", 1)[0].split()
            if len(w) == 3:
                out.setdefault((w[0], w[1]), set()).add(None if w[2] == "*" else int(w[2], 16))
    return out


def mask(data, vas):
    """a jobs dump with the listed mappings' hashes blanked"""
    lines = data.split(b"\n")
    for i, l in enumerate(lines):
        w = l.split()
        if len(w) == 4 and w[0] == b"map" and (None in vas or int(w[1], 16) in vas):
            lines[i] = b"  map " + w[1] + b" " + w[2] + b" -"
    return b"\n".join(lines)


def first_diff(a, b):
    """the first differing line of two dumps, for the report"""
    la, lb = a.decode(errors="replace").splitlines(), b.decode(errors="replace").splitlines()
    for i, (x, y) in enumerate(zip(la, lb)):
        if x != y:
            return f"line {i + 1}: `{x[:60]}` / `{y[:60]}`"
    return f"{len(la)} / {len(lb)} lines"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("base")
    ap.add_argument("head")
    ap.add_argument("--summary")
    ap.add_argument("--allow", action="store_true")
    ap.add_argument("--unstable",
                    default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "unstable.txt"))
    a = ap.parse_args()
    base, head = files(a.base), files(a.head)
    for (core, prog), vas in unstable(a.unstable).items():
        r = os.path.join(core, prog, "jobs")
        for side in (base, head):
            if r in side:
                side[r] = mask(side[r], vas)
    progs = {}
    for rel in set(base) | set(head):
        parts = rel.split(os.sep)
        if len(parts) < 3:
            continue
        progs.setdefault((parts[0], parts[1]), []).append(rel)

    rows, differ = [], 0
    for core, prog in sorted(progs):
        rels = sorted(progs[(core, prog)])
        bad = [r for r in rels if base.get(r) != head.get(r)]
        ex = base.get(os.path.join(core, prog, "exit"), b"?").decode().strip()
        jobs = head.get(os.path.join(core, prog, "jobs"), b"").count(b"\njob ")
        jobs += head.get(os.path.join(core, prog, "jobs"), b"").startswith(b"job ")
        code = sum(1 for r in rels if os.sep + "code" + os.sep in r)
        if bad:
            differ += 1
            r = bad[0]
            what = (f"{os.path.relpath(r, os.path.join(core, prog))} "
                    + ("missing on one side" if r not in base or r not in head
                       else first_diff(base[r], head[r])))
        else:
            what = ""
        rows.append(f"| {core} | {prog} | {ex} | {jobs} | {code} | {what} |")

    out = ["| core | program | exit | jobs | programs | first difference |",
           "|---|---|---|---|---|---|"] + rows
    out.append("")
    out.append(f"{differ} of {len(rows)} runs differ." if differ
               else f"All {len(rows)} runs identical.")
    text = "\n".join(out) + "\n"
    sys.stdout.write(text)
    if a.summary:
        with open(a.summary, "a") as f:
            f.write("## driver-diff\n\n" + text)
    if differ and not a.allow:
        sys.exit(1)


if __name__ == "__main__":
    main()
