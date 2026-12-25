#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
"""Turn GitHub's auto-merge on for a pull request that may merge itself, and
off for one that may not (.github/workflows/automerge.yml).

    automerge.py --sha SHA [--dry-run]   the open pull requests with that head
    automerge.py --pr N [--dry-run]
    automerge.py --selftest

A pull request may merge itself, as a merge commit once every check the
ruleset requires passes, when it is not a draft, carries neither
"do-not-merge" nor "design", and:
  - a maintainer opened it against dev, or
  - a maintainer approved its head commit (no maintainer's latest review asks
    for changes), or
  - a maintainer labeled it "automerge". The label is a one-time go-ahead for
    the head it was given on: the workflow takes it off once auto-merge is on,
    and GitHub turns auto-merge off when someone without write access pushes.
For a go-ahead on someone else's commits, auto-merge is tied to that head
commit (--match-head-commit). Into main or a release branch, only the label or
an approval counts. Uses the gh CLI with GH_TOKEN.
"""
import argparse
import json
import os
import re
import subprocess
import sys

BLOCK = {"do-not-merge", "design"}
LABEL = "automerge"
MAINTAINER_PERMS = {"admin", "maintain", "write"}
# who turns auto-merge on here: Actions' token, or the account of AUTOMERGE_TOKEN
OURS = {"github-actions", "github-actions[bot]", os.environ.get("AUTOMERGE_ACTOR", "")} - {""}
FIELDS = "number,state,isDraft,author,labels,baseRefName,headRefOid,autoMergeRequest,reviews"


def decide(pr, maintainers, label_by_maintainer):
    """('enable', why, match_head) | ('disable', why) | ('keep', why)."""
    labels = {lb["name"] for lb in pr["labels"]}
    am = pr.get("autoMergeRequest")
    ours = bool(am) and (am.get("enabledBy") or {}).get("login") in OURS
    if pr["state"] != "OPEN":
        return ("keep", "not open")
    blocked = sorted(labels & BLOCK)
    if blocked:
        return ("disable", f"labeled {', '.join(blocked)}") if am else ("keep", "blocked")
    if pr["isDraft"]:
        return ("disable", "a draft") if ours else ("keep", "a draft")
    head = pr["headRefOid"]
    latest = {}
    for r in pr.get("reviews") or []:
        who = (r.get("author") or {}).get("login")
        if who in maintainers and r["state"] in ("APPROVED", "CHANGES_REQUESTED", "DISMISSED"):
            latest[who] = r
    changes = [w for w, r in latest.items() if r["state"] == "CHANGES_REQUESTED"]
    approved = [w for w, r in latest.items()
                if r["state"] == "APPROVED" and (r.get("commit") or {}).get("oid") == head]
    author = pr["author"]["login"]
    if changes:
        return ("disable", f"changes requested by {', '.join(changes)}") if ours else \
               ("keep", "changes requested")
    if author in maintainers and pr["baseRefName"] == "dev":
        why, match = f"opened by {author}", False
    elif LABEL in labels and label_by_maintainer:
        why, match = f"labeled {LABEL} by a maintainer", author not in maintainers
    elif approved:
        why, match = f"approved by {', '.join(approved)}", author not in maintainers
    else:
        return ("disable", "no maintainer go-ahead on this head") if ours else \
               ("keep", "waiting for a maintainer's go-ahead")
    if am:
        return ("keep", f"auto-merge already on ({why})")
    return ("enable", why, match)


def gh(*args, data=None):
    p = subprocess.run(["gh", *args], input=data, capture_output=True, text=True)
    if p.returncode:
        sys.stderr.write(p.stderr)
        raise SystemExit(f"gh {' '.join(args[:3])}: exit {p.returncode}")
    return p.stdout


class Repo:
    def __init__(self, name, dry):
        self.name, self.dry = name, dry
        self.perm = {}

    def is_maintainer(self, login):
        if login not in self.perm:
            out = subprocess.run(["gh", "api", f"repos/{self.name}/collaborators/{login}/permission",
                                  "--jq", ".permission"], capture_output=True, text=True)
            self.perm[login] = out.stdout.strip() if out.returncode == 0 else ""
        return self.perm[login] in MAINTAINER_PERMS

    def label_by_maintainer(self, number):
        who = None
        for line in gh("api", "--paginate", f"repos/{self.name}/issues/{number}/events?per_page=100",
                       "--jq", f'.[] | select(.event == "labeled" and .label.name == "{LABEL}")'
                               " | .actor.login").splitlines():
            who = line.strip() or who
        return bool(who) and self.is_maintainer(who)

    def run(self, *args):
        if self.dry:
            print("dry run: gh " + " ".join(args))
        else:
            gh(*args)


def handle(repo, number):
    pr = json.loads(gh("pr", "view", str(number), "-R", repo.name, "--json", FIELDS))
    people = {pr["author"]["login"]} | {(r.get("author") or {}).get("login")
                                        for r in pr.get("reviews") or []}
    maintainers = {p for p in people if p and repo.is_maintainer(p)}
    labels = {lb["name"] for lb in pr["labels"]}
    by_maint = LABEL in labels and repo.label_by_maintainer(number)
    d = decide(pr, maintainers, by_maint)
    print(f"#{number}: {d[0]}: {d[1]}")
    if d[0] == "enable":
        args = ["pr", "merge", str(number), "-R", repo.name, "--auto", "--merge"]
        if d[2]:
            args += ["--match-head-commit", pr["headRefOid"]]
        repo.run(*args)
        if LABEL in labels and pr["author"]["login"] not in maintainers:
            repo.run("pr", "edit", str(number), "-R", repo.name, "--remove-label", LABEL)
    elif d[0] == "disable":
        repo.run("pr", "merge", str(number), "-R", repo.name, "--disable-auto")


def selftest():
    M = {"The1TrueJoe", "maint"}

    def pr(author="The1TrueJoe", base="dev", labels=(), draft=False, am=None, reviews=()):
        return {"state": "OPEN", "isDraft": draft, "author": {"login": author},
                "labels": [{"name": n} for n in labels], "baseRefName": base,
                "headRefOid": "h", "autoMergeRequest": am, "reviews": list(reviews)}

    ours = {"enabledBy": {"login": "github-actions"}}
    rv = lambda who, st, oid="h": {"author": {"login": who}, "state": st, "commit": {"oid": oid}}  # noqa: E731
    cases = [
        (pr(), False, ("enable", False)),
        (pr(base="main"), False, ("keep",)),
        (pr(base="main", labels=["automerge"]), True, ("enable", False)),
        (pr(labels=["do-not-merge"]), False, ("keep",)),
        (pr(labels=["design"], am=ours), False, ("disable",)),
        (pr(draft=True), False, ("keep",)),
        (pr(am=ours), False, ("keep",)),
        (pr(author="andrewd207"), False, ("keep",)),
        (pr(author="andrewd207", labels=["automerge"]), False, ("keep",)),
        (pr(author="andrewd207", labels=["automerge"]), True, ("enable", True)),
        (pr(author="andrewd207", reviews=[rv("maint", "APPROVED")]), False, ("enable", True)),
        (pr(author="andrewd207", reviews=[rv("maint", "APPROVED", "old")]), False, ("keep",)),
        (pr(author="andrewd207", reviews=[rv("maint", "APPROVED", "old")], am=ours), False,
         ("disable",)),
        (pr(author="andrewd207", reviews=[rv("someone", "APPROVED")]), False, ("keep",)),
        (pr(author="andrewd207", reviews=[rv("maint", "APPROVED"), rv("maint", "CHANGES_REQUESTED")]),
         False, ("keep",)),
        (pr(reviews=[rv("maint", "CHANGES_REQUESTED")], am=ours), False, ("disable",)),
    ]
    bad = 0
    for i, (p, lab, want) in enumerate(cases):
        got = decide(p, M, lab)
        if got[0] != want[0] or (len(want) > 1 and got[2] != want[1]):
            print(f"automerge: case {i} gave {got}, want {want}")
            bad += 1
    print(f"automerge: selftest {len(cases) - bad}/{len(cases)}")
    return 1 if bad else 0


def main():
    ap = argparse.ArgumentParser()
    g = ap.add_mutually_exclusive_group(required=True)
    g.add_argument("--pr", type=int)
    g.add_argument("--sha")
    g.add_argument("--selftest", action="store_true")
    ap.add_argument("--repo", default=os.environ.get("GITHUB_REPOSITORY"))
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    repo = Repo(a.repo, a.dry_run)
    if a.pr:
        prs = [a.pr]
    else:
        if not re.fullmatch(r"[0-9a-f]{40}", a.sha):
            raise SystemExit("automerge: bad sha")
        prs = [int(n) for n in gh("api", "--paginate", f"repos/{a.repo}/pulls?state=open&per_page=100",
                                  "--jq", f'.[] | select(.head.sha == "{a.sha}") | .number').split()]
    for n in prs:
        handle(repo, n)
    return 0


if __name__ == "__main__":
    sys.exit(main())
