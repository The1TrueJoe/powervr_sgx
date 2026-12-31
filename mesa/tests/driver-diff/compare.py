#!/usr/bin/env python3
# Copyright © 2026 Joseph Telaak
# SPDX-License-Identifier: MIT
"""Compare two driver_diff.sh outputs: every program's exit status, compiled
programs (SGX_DUMP_CODE) and jobs (SGX_DUMP_JOBS), per core.

    compare.py BASE HEAD [--summary FILE] [--allow] [--unstable FILE]

Prints a markdown table (and appends it to FILE) and exits 1 when anything
differs, unless --allow (the pull request changes the driver's output on
purpose and says so). The mappings unstable.txt lists (core, program, address)
are compared without their contents; a program listed "*" has its jobs
compared without their mappings at all (which buffers it maps can change).

When HEAD has a second run (HEAD/again, driver_diff.sh SGX_DIFF_RUNS=2), the
two runs are compared first: anything they disagree on that unstable.txt
doesn't list fails, whatever --allow says, and a listed mapping both runs
agree on is reported, its line to go once the bug behind it is fixed."""

import argparse
import json
import os
import sys


def files(root):
    """{relative path: bytes} of the compared files under root/<core>/<prog>"""
    out = {}
    for d, dirs, names in os.walk(root):
        if d == root and "again" in dirs:
            dirs.remove("again")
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
    """a jobs dump with the listed mappings' hashes blanked, or without its
    mappings when all of them are listed"""
    if None in vas:
        return no_maps(data)
    lines = data.split(b"\n")
    for i, l in enumerate(lines):
        w = l.split()
        if len(w) == 4 and w[0] == b"map" and int(w[1], 16) in vas:
            lines[i] = b"  map " + w[1] + b" " + w[2] + b" -"
    return b"\n".join(lines)


def maps(data):
    """{address: hash} of a jobs dump's mappings, the last of each"""
    out = {}
    for l in data.split(b"\n"):
        w = l.split()
        if len(w) == 4 and w[0] == b"map":
            out[int(w[1], 16)] = w[3]
    return out


def no_maps(data):
    """a jobs dump without its mappings' contents"""
    return b"\n".join(l for l in data.split(b"\n") if not l.lstrip().startswith(b"map "))


def two_runs(head, again, listed):
    """rows for what two runs of the head disagree on (bad) and for listed
    mappings they agree on (stale)"""
    bad, stale = [], []
    progs = sorted({tuple(r.split(os.sep)[:2]) for r in set(head) | set(again)
                    if len(r.split(os.sep)) >= 3})
    for core, prog in progs:
        vas = listed.get((core, prog), set())
        pre = os.path.join(core, prog) + os.sep
        rels = sorted(r for r in set(head) | set(again) if r.startswith(pre))
        jobs = os.path.join(core, prog, "jobs")
        other = [r for r in rels if r != jobs and head.get(r) != again.get(r)]
        a, b = head.get(jobs, b""), again.get(jobs, b"")
        if no_maps(a) != no_maps(b):
            other.append(jobs)
        ma, mb = maps(a), maps(b)
        moved = sorted(va for va in set(ma) | set(mb) if ma.get(va) != mb.get(va))
        loose = [va for va in moved if None not in vas and va not in vas]
        if other or loose:
            what = ", ".join([os.path.relpath(r, pre) for r in other] +
                             [f"map {va:#x}" for va in loose])
            bad.append(f"| {core} | {prog} | {what} |")
        if vas and not moved:
            stale.append(f"| {core} | {prog} | " +
                         ", ".join("*" if v is None else f"{v:#x}" for v in sorted(vas, key=lambda v: v or 0)) +
                         " |")
    return bad, stale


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
    ap.add_argument("--json", help="write the cores whose output differs here")
    ap.add_argument("--unstable",
                    default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "unstable.txt"))
    a = ap.parse_args()
    base, head = files(a.base), files(a.head)
    listed = unstable(a.unstable)
    unsteady, stale = [], []
    if os.path.isdir(os.path.join(a.head, "again")):
        unsteady, stale = two_runs(head, files(os.path.join(a.head, "again")), listed)
    for (core, prog), vas in listed.items():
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
    differ_cores = set()
    for core, prog in sorted(progs):
        rels = sorted(progs[(core, prog)])
        bad = [r for r in rels if base.get(r) != head.get(r)]
        ex = base.get(os.path.join(core, prog, "exit"), b"?").decode().strip()
        jobs = head.get(os.path.join(core, prog, "jobs"), b"").count(b"\njob ")
        jobs += head.get(os.path.join(core, prog, "jobs"), b"").startswith(b"job ")
        code = sum(1 for r in rels if os.sep + "code" + os.sep in r)
        if bad:
            differ += 1
            differ_cores.add(core)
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
    if unsteady:
        out += ["", "Two runs of the head disagree, and unstable.txt doesn't list it:", "",
                "| core | program | what |", "|---|---|---|"] + unsteady
    if stale:
        out += ["", "Listed in unstable.txt, but two runs of the head agree "
                "(its line goes once the bug is fixed):", "",
                "| core | program | listed |", "|---|---|---|"] + stale
    text = "\n".join(out) + "\n"
    sys.stdout.write(text)
    if a.summary:
        with open(a.summary, "a") as f:
            f.write("## driver-diff\n\n" + text)
    if a.json:
        with open(a.json, "w") as f:
            json.dump({"differ": sorted(differ_cores)}, f)
    if unsteady or (differ and not a.allow):
        sys.exit(1)


if __name__ == "__main__":
    main()
