#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
"""Start the push workflows a merge into dev didn't (.github/workflows/post-merge-catchup.yml).

    catchup.py --tree DIR [--dry-run]   DIR: a checkout of dev with its history,
                                        read as data only

A merge that Actions' own token made (auto-merge it turned on) starts no push
workflows. For each workflow whose push trigger covers dev and that can be
dispatched, this finds the newest first-parent commit of dev it ran on (by a
push or an earlier catch-up) and, when that is not dev's head and a path its
filter covers changed since, dispatches it on dev. close-fixed-issues gets the
merges since its own last run. Uses the gh CLI with GH_TOKEN; needs PyYAML.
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


def git(tree, *args):
    return subprocess.run(["git", "-C", tree, *args], capture_output=True, text=True,
                          check=True).stdout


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


def ran_on(repo, name):
    """The dev commits this workflow last ran on, by a push or a dispatch."""
    try:
        runs = gh_json(f"repos/{repo}/actions/workflows/{name}/runs?branch=dev&per_page=100")
    except subprocess.CalledProcessError:  # not registered yet
        return set()
    return {r["head_sha"] for r in runs.get("workflow_runs", [])
            if r["event"] in ("push", "workflow_dispatch")}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--repo", default=os.environ.get("GITHUB_REPOSITORY"))
    ap.add_argument("--tree", required=True)
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args()
    chain = git(a.tree, "rev-list", "--first-parent", "--max-count=100", "HEAD").split()
    head = chain[0]
    todo = []
    for wf in sorted(glob.glob(os.path.join(a.tree, ".github/workflows/*.yml"))):
        name = os.path.basename(wf)
        covers, paths = push_paths(wf)
        if not covers and name not in SKIP:
            continue
        done = ran_on(a.repo, name)
        base = next((c for c in chain if c in done), None)
        if base == head:
            continue
        if not base:
            print(f"{name}: no run on the last {len(chain)} dev commits; leaving it")
            continue
        merges = git(a.tree, "rev-list", "--first-parent", f"{base}..{head}").split()
        if name in SKIP:
            todo.append(["workflow", "run", name, "-R", a.repo, "--ref", "refs/heads/dev",
                         "-f", "shas=" + " ".join(merges[:50])])
            continue
        files = [f for f in git(a.tree, "diff", "--name-only", "--no-renames", base, head)
                 .splitlines() if f]
        if wanted(paths, files):
            print(f"{name}: last ran on {base[:12]}, {len(merges)} commits behind")
            todo.append(["workflow", "run", name, "-R", a.repo, "--ref", "refs/heads/dev"])
    if not todo:
        print(f"dev {head[:12]}: every push workflow is caught up")
    for args in todo:
        print("gh " + " ".join(args))
        if not a.dry_run:
            subprocess.run(["gh", *args], check=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
