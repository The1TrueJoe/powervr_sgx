#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
"""Start the push workflows a merge into dev didn't (.github/workflows/post-merge-catchup.yml).

    catchup.py [--dry-run]     in a checkout of dev with its history

A merge that Actions' own token made (auto-merge it turned on) starts no push
workflows. When dev's head has no push or catch-up runs, this finds the newest
first-parent commit that had push runs, and dispatches on dev every workflow
whose push trigger covers dev and a path changed since, then
close-fixed-issues for the merges in between. Uses the gh CLI with GH_TOKEN;
needs PyYAML.
"""
import argparse
import glob
import json
import os
import subprocess
import sys

import yaml

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import cores_touched  # noqa: E402

SKIP = {"close-fixed-issues.yml"}  # dispatched with the merges, below


def git(*args):
    return subprocess.run(["git", *args], capture_output=True, text=True, check=True).stdout


def gh_json(*args):
    out = subprocess.run(["gh", "api", *args], capture_output=True, text=True, check=True).stdout
    return json.loads(out)


def push_paths(path):
    """(covers dev, paths or None for every path) for a workflow with workflow_dispatch."""
    with open(path) as f:
        d = yaml.safe_load(f) or {}
    on = d.get(True, d.get("on")) or {}
    if not isinstance(on, dict) or "push" not in on or "workflow_dispatch" not in on:
        return False, None
    push = on.get("push") or {}
    branches = push.get("branches")
    if branches is not None and "dev" not in branches:
        return False, None
    return True, push.get("paths")


def wanted(paths, files):
    """GitHub's path filter: the last matching pattern decides, "!" excludes."""
    if paths is None:
        return bool(files)
    pats = [(p.startswith("!"), cores_touched.compile_globs([p.lstrip("!")])) for p in paths]
    for f in files:
        keep = False
        for neg, rx in pats:
            if cores_touched.matches(f, rx):
                keep = not neg
        if keep:
            return True
    return False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--repo", default=os.environ.get("GITHUB_REPOSITORY"))
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args()
    head = git("rev-parse", "HEAD").strip()

    def has_runs(sha, event):
        return gh_json(f"repos/{a.repo}/actions/runs?head_sha={sha}&event={event}"
                       "&per_page=1")["total_count"] > 0

    if has_runs(head, "push") or has_runs(head, "workflow_dispatch"):
        print(f"dev {head[:12]} has its post-merge runs")
        return 0
    chain = git("rev-list", "--first-parent", "--max-count=20", head).split()[1:]
    # the last commit that got its runs, by a push or by an earlier catch-up
    base = next((c for c in chain if has_runs(c, "push") or has_runs(c, "workflow_dispatch")), None)
    if not base:
        print("no dev commit with push runs among the last 20; leaving it to the nightly")
        return 0
    files = [f for f in git("diff", "--name-only", "--no-renames", base, head).splitlines() if f]
    merges = git("rev-list", "--first-parent", f"{base}..{head}").split()
    print(f"dev {head[:12]}: no push runs since {base[:12]} ({len(merges)} commits, {len(files)} files)")
    todo = []
    for wf in sorted(glob.glob(".github/workflows/*.yml")):
        name = os.path.basename(wf)
        covers, paths = push_paths(wf)
        if name not in SKIP and covers and wanted(paths, files):
            todo.append(["workflow", "run", name, "-R", a.repo, "--ref", "dev"])
    todo.append(["workflow", "run", "close-fixed-issues.yml", "-R", a.repo, "--ref", "dev",
                 "-f", "shas=" + " ".join(merges[:50])])
    for args in todo:
        print("gh " + " ".join(args))
        if not a.dry_run:
            subprocess.run(["gh", *args], check=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
