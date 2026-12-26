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
"do-not-merge" nor "design", changes nothing under .github/, tools/ci/ or
tools/lint/ (those a maintainer merges by hand), and:
  - a maintainer opened it against dev, or
  - a maintainer opened it and a maintainer labeled it "automerge" (into main
    or a release branch), or
  - a maintainer approved its head commit, and no maintainer's latest review
    asks for changes.
For someone else's pull request, or one whose branch is in another repository
(a fork), only that approval counts, and auto-merge is tied to the approved
commit (--match-head-commit): a new push needs a new approval.

The performance fast lane is one more way in, for a pull request into dev: the
board lab's "lab/fast-lane" status on the head commit is a success that starts
"no review needed" (a maintainer's account posted it: the lab found no pass to
fail on the gate, and the perf run faster or neutral), the author is a
maintainer or listed in .github/trusted.yml (read from the base branch, never
from the pull request), and the change touches none of FAST_PROTECTED: what
decides what passes (CI, lint, uAPI headers, microkernel goldens, expected-fail
lists) is never changed by a pull request that merges itself. Auto-merge is
tied to the head commit. Uses the gh CLI with GH_TOKEN.
"""
import argparse
import json
import os
import re
import subprocess
import sys
import tomllib

BLOCK = {"do-not-merge", "design"}
# the workflows, the scripts they run, and the lint rules: never merged unattended
CI_PATHS = (".github/", "tools/ci/", "tools/lint/")
# what judges a change: a pull request that edits these gets a person's review, however fast it measures
# (.github/ also holds CODEOWNERS, trusted.yml, gates.toml and every workflow; tools/release/ and site/ are run by
# the release and apt-repo workflows with a write token or the signing key, docs/data/ feeds the site's build)
FAST_PROTECTED = CI_PATHS + (
    "tools/release/", "site/", "docs/data/",
    "docs/uapi/", "drm/powervr_sgx/include/uapi/", "ukernel/golden/", "mesa/src/gallium/drivers/sgx/ci/")
# a change here needs every enabled core's lab gate, whatever labels say (the same floor as gates.py)
FLOOR = ("mesa/src/gallium/drivers/sgx/", "mesa/src/gallium/winsys/sgx/", "mesa/src/sgx/", "drm/", "ukernel/",
         "libpvr/", "libdrm/")
GATES_FILE = ".github/gates.toml"
FAST_PROTECTED_NAMES = re.compile(r"(^|/)[^/]*(-fails|-flakes|-skips|-xfail|expected[^/]*|golden[^/]*)\.(txt|csv|h|sha256|json|toml)$")
FAST_CONTEXT = "lab/fast-lane"
FAST_OK = "no review needed"
TRUSTED_FILE = ".github/trusted.yml"
LABEL = "automerge"
MAINTAINER_PERMS = {"admin", "maintain", "write"}
# who turns auto-merge on here: Actions' token, or the account of AUTOMERGE_TOKEN
OURS = {"github-actions", "github-actions[bot]", os.environ.get("AUTOMERGE_ACTOR", "")} - {""}
FIELDS = ("number,state,isDraft,author,labels,baseRefName,headRefOid,autoMergeRequest,reviews,"
          "isCrossRepository")
# the most files GitHub lists for a pull request: a list that long may be cut short
FILES_CAP = 3000


def fast_protected(path):
    return path.startswith(FAST_PROTECTED) or bool(FAST_PROTECTED_NAMES.search(path))


def trusted_logins(text):
    """The logins in .github/trusted.yml: one `- login` per line, `#` starts a comment."""
    out = set()
    for line in (text or "").splitlines():
        m = re.fullmatch(r"\s*-\s+([A-Za-z0-9][A-Za-z0-9-]*)\s*(#.*)?", line)
        if m:
            out.add(m.group(1))
    return out


def decide(pr, maintainers, label_by_maintainer, ci_files=(), fast=None):
    """('enable', why, match_head) | ('disable', why) | ('keep', why). fast: the fast lane's verdict for this
    head, (True, why) when its status, author and files all pass, else None or (False, why)."""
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
    if ci_files:
        why = f"changes {ci_files[0]}" + (f" and {len(ci_files) - 1} more CI files"
                                          if len(ci_files) > 1 else "")
        return ("disable", why) if ours else ("keep", f"{why}: a maintainer merges it")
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
    # commits from another repository (a fork, even a maintainer's pull request
    # carrying someone's branch) get in only by an approval of that commit
    own = author in maintainers and not pr.get("isCrossRepository")
    if changes:
        return ("disable", f"changes requested by {', '.join(changes)}") if ours else \
               ("keep", "changes requested")
    if own and pr["baseRefName"] == "dev":
        why, match = f"opened by {author}", False
    elif own and LABEL in labels and label_by_maintainer:
        why, match = f"labeled {LABEL} by a maintainer", False
    elif approved:
        why, match = f"approved by {', '.join(approved)} at {head[:12]}", not own
    elif fast and fast[0] and pr["baseRefName"] == "dev":
        why, match = f"fast lane: {fast[1]}", True
    else:
        why = "no maintainer go-ahead on this head" + (f" ({fast[1]})" if fast else "")
        return ("disable", why) if ours else ("keep", "waiting for a maintainer's go-ahead" + (f" ({fast[1]})" if fast else ""))
    if am:
        return ("keep", f"auto-merge already on ({why})")
    return ("enable", why, match)


def check_args(args):
    """Nothing here merges except by turning auto-merge on, so GitHub itself enforces the required checks and
    the head commit: no --admin, no merge without --auto, no merge through the API."""
    a = list(args)
    if "--" + "admin" in a:
        raise SystemExit("automerge: never an admin merge")
    if a[:2] == ["pr", "merge"] and not ({"--auto", "--disable-auto"} & set(a)):
        raise SystemExit("automerge: a merge only ever through --auto")
    if a and a[0] == "api" and any(re.search(r"/(merge|git/refs)\b", x) for x in a[1:]):
        raise SystemExit("automerge: no merging through the API")
    return a


def merge_args(repo_name, number, head=None):
    """The one merge command: auto-merge on, as a merge commit, tied to a head commit when given."""
    args = ["pr", "merge", str(number), "-R", repo_name, "--auto", "--merge"]
    if head:
        args += ["--match-head-commit", head]
    return args


def gh(*args, data=None):
    args = check_args(args)
    p = subprocess.run(["gh", *args], input=data, capture_output=True, text=True)
    if p.returncode:
        sys.stderr.write(p.stderr)
        raise SystemExit(f"gh {' '.join(args[:3])}: exit {p.returncode}")
    return p.stdout


class Repo:
    def __init__(self, name, dry):
        self.name, self.dry = name, dry
        self.perm = {}
        self.tr = {}

    def is_maintainer(self, login):
        if login not in self.perm:
            out = subprocess.run(["gh", "api", f"repos/{self.name}/collaborators/{login}/permission",
                                  "--jq", ".permission"], capture_output=True, text=True)
            self.perm[login] = out.stdout.strip() if out.returncode == 0 else ""
        return self.perm[login] in MAINTAINER_PERMS

    def trusted(self, base):
        """TRUSTED_FILE on the base branch (never the pull request's copy), as a set of logins."""
        if base not in self.tr:
            out = subprocess.run(["gh", "api", f"repos/{self.name}/contents/{TRUSTED_FILE}?ref={base}",
                                  "-H", "Accept: application/vnd.github.raw"], capture_output=True, text=True)
            self.tr[base] = trusted_logins(out.stdout) if out.returncode == 0 else set()
        return self.tr[base]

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


def gate_contexts(cfg, labels, files):
    """The lab gate statuses the fast lane needs: each enabled gate whose label the pull request carries, and
    every enabled gate when it touches the driver floor."""
    floor = any(f.startswith(FLOOR) and not f.endswith(".md") for f in files)
    return sorted(g["status"] for g in cfg.get("gate", {}).values()
                  if g.get("enabled") and (floor or g["label"] in labels))


def fast_lane(repo, pr, maintainers, files, base):
    """(ok, why) for the performance fast lane, or None when the lab never posted its status."""
    st = json.loads(gh("api", f"repos/{repo.name}/commits/{pr['headRefOid']}/status"))
    s = next((x for x in st.get("statuses", []) if x["context"] == FAST_CONTEXT), None)
    if not s:
        return None
    if s["state"] != "success" or not (s.get("description") or "").startswith(FAST_OK):
        return (False, s.get("description") or s["state"])
    who = (s.get("creator") or {}).get("login")
    if not (who and repo.is_maintainer(who)):
        return (False, f"{FAST_CONTEXT} was not posted by a maintainer's account")
    prot = sorted({f for f in files if fast_protected(f)})
    if prot:
        return (False, f"changes {prot[0]}" + (f" and {len(prot) - 1} more protected files" if len(prot) > 1 else ""))
    author = pr["author"]["login"]
    if author not in maintainers and author not in repo.trusted(base):
        return (False, f"{author} is neither a maintainer nor in {TRUSTED_FILE}")
    # the lab's gate for every core the change needs, not only the summary: the base branch's gates.toml
    raw = subprocess.run(["gh", "api", f"repos/{repo.name}/contents/{GATES_FILE}?ref={base}",
                          "-H", "Accept: application/vnd.github.raw"], capture_output=True, text=True)
    if raw.returncode:
        return (False, f"cannot read {GATES_FILE} on {base}")
    try:
        need = gate_contexts(tomllib.loads(raw.stdout), {lb["name"] for lb in pr["labels"]}, files)
    except tomllib.TOMLDecodeError:
        return (False, f"{GATES_FILE} on {base} does not parse")
    states = {x["context"]: x["state"] for x in st.get("statuses", [])}
    if not need:
        return (False, "no lab gate applies to this change")
    miss = [c for c in need if states.get(c) != "success"]
    if miss:
        return (False, f"{', '.join(miss)} has not passed")
    return (True, s["description"])


def handle(repo, number):
    pr = json.loads(gh("pr", "view", str(number), "-R", repo.name, "--json", FIELDS))
    people = {pr["author"]["login"]} | {(r.get("author") or {}).get("login")
                                        for r in pr.get("reviews") or []}
    maintainers = {p for p in people if p and repo.is_maintainer(p)}
    labels = {lb["name"] for lb in pr["labels"]}
    by_maint = LABEL in labels and repo.label_by_maintainer(number)
    files = gh("api", "--paginate", f"repos/{repo.name}/pulls/{number}/files?per_page=100",
               "--jq", ".[] | .filename, (.previous_filename // empty)").splitlines()
    ci = sorted({f for f in files if f.startswith(CI_PATHS)})
    if len(files) >= FILES_CAP:
        ci = ci or [f"{len(files)} files (GitHub may not list them all)"]
    fast = fast_lane(repo, pr, maintainers, files, pr["baseRefName"]) if pr["baseRefName"] == "dev" else None
    d = decide(pr, maintainers, by_maint, ci, fast)
    print(f"#{number}: {d[0]}: {d[1]}")
    if d[0] == "enable":
        repo.run(*merge_args(repo.name, number, pr["headRefOid"] if d[2] else None))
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
        (pr(author="andrewd207", labels=["automerge"]), True, ("keep",)),
        (pr(author="andrewd207", labels=["automerge"], reviews=[rv("maint", "APPROVED")]), True,
         ("enable", True)),
        (pr(base="main", labels=["automerge"], am=ours), True, ("keep",)),
        (pr(base="main", reviews=[rv("maint", "APPROVED")]), False, ("enable", False)),
        (pr(author="andrewd207", reviews=[rv("maint", "APPROVED")]), False, ("enable", True)),
        (pr(author="andrewd207", reviews=[rv("maint", "APPROVED", "old")]), False, ("keep",)),
        (pr(author="andrewd207", reviews=[rv("maint", "APPROVED", "old")], am=ours), False,
         ("disable",)),
        (pr(author="andrewd207", reviews=[rv("someone", "APPROVED")]), False, ("keep",)),
        (pr(author="andrewd207", reviews=[rv("maint", "APPROVED"), rv("maint", "CHANGES_REQUESTED")]),
         False, ("keep",)),
        (pr(reviews=[rv("maint", "CHANGES_REQUESTED")], am=ours), False, ("disable",)),
    ]
    cases += [
        (dict(pr(), isCrossRepository=True), False, ("keep",)),
        (dict(pr(base="main", labels=["automerge"]), isCrossRepository=True), True, ("keep",)),
        (dict(pr(reviews=[rv("maint", "APPROVED")]), isCrossRepository=True), False,
         ("enable", True)),
    ]
    ci = [".github/workflows/lint.yml"]
    cases += [
        (pr(), False, ("keep",), ci),
        (pr(am=ours), False, ("disable",), ci),
        (pr(am={"enabledBy": {"login": "The1TrueJoe"}}), False, ("keep",), ci),
        (pr(author="andrewd207", reviews=[rv("maint", "APPROVED")]), False, ("keep",),
         ["tools/ci/gates.py", "tools/lint/lint.sh"]),
    ]
    ok = (True, "no review needed: gate 0 pass->fail, perf faster")
    cases += [
        (pr(author="andrewd207"), False, ("enable", True), (), ok),                         # trusted, fast lane
        (pr(author="andrewd207", base="main"), False, ("keep",), (), ok),                   # dev only
        (pr(author="andrewd207"), False, ("keep",), (), (False, "perf: slower")),           # slower: waits for a person
        (pr(author="andrewd207"), False, ("keep",), (), None),                              # the lab said nothing
        (pr(author="andrewd207", labels=["do-not-merge"]), False, ("keep",), (), ok),
        (pr(author="andrewd207", reviews=[rv("maint", "CHANGES_REQUESTED")]), False, ("keep",), (), ok),
        (pr(author="andrewd207", draft=True), False, ("keep",), (), ok),
        (dict(pr(author="andrewd207"), isCrossRepository=True), False, ("enable", True), (), ok),  # a trusted fork
        (pr(author="andrewd207", am=ours), False, ("keep",), (), ok),
        (pr(author="andrewd207"), False, ("keep",), [".github/workflows/lint.yml"], ok),   # CI paths stay by hand
    ]
    prot = {".github/trusted.yml": True, "docs/uapi/powervr_sgx_drm.h": True,
            "drm/powervr_sgx/include/uapi/drm/powervr_sgx_drm.h": True, "ukernel/golden/sgx545.sha256": True,
            "mesa/src/gallium/drivers/sgx/ci/sgx-fails.txt": True, "mesa/ci/foo-flakes.txt": True,
            "drm/ci/expected-fails.txt": True, "tools/lint/lint.sh": True, "mesa/src/sgx/ci/x-skips.txt": True,
            "drm/powervr_sgx/tests/pvrsgx_equiv_golden.h": True, "mesa/src/sgx/compiler/usse1/emit.c": False,
            "drm/powervr_sgx/pvr_sched.c": False, "docs/UAPI.md": False}
    bad = 0
    # the merge command is only ever auto-merge; --admin and a plain merge are refused
    for args, ok in [(merge_args("o/r", 5), True), (merge_args("o/r", 5, "abc"), True),
                     (["pr", "merge", "5", "--disable-auto"], True), (["pr", "view", "5"], True),
                     (["pr", "merge", "5", "--merge"], False), (["pr", "merge", "5", "--auto", "--admin"], False),
                     (["pr", "merge", "5", "--admin"], False), (["api", "-X", "PUT", "repos/o/r/pulls/5/merge"], False),
                     (["api", "-X", "POST", "repos/o/r/git/refs"], False)]:
        try:
            check_args(args)
            got = True
        except SystemExit:
            got = False
        if got != ok:
            print(f"automerge: check_args({args}) allowed={got}")
            bad += 1
    m = merge_args("o/r", 5, "abc")
    if not ({"--auto", "--merge", "--match-head-commit"} <= set(m)) or "--" + "admin" in m:
        print("automerge: merge_args")
        bad += 1
    # every gh call goes through gh(), which runs check_args; the only merge it builds is merge_args
    cfg = {"gate": {"a": {"status": "lab/a-gate", "label": "gate: a", "enabled": True},
                    "b": {"status": "lab/b-gate", "label": "gate: b", "enabled": False},
                    "c": {"status": "lab/c-gate", "label": "gate: c", "enabled": True}}}
    for labels, files, want in [(set(), ["docs/x.md"], []), ({"gate: c"}, ["docs/x.md"], ["lab/c-gate"]),
                                (set(), ["mesa/src/sgx/compiler/x.c"], ["lab/a-gate", "lab/c-gate"]),
                                ({"gate: b"}, ["x.c"], []), (set(), ["drm/powervr_sgx/x.c"], ["lab/a-gate", "lab/c-gate"]),
                                (set(), ["mesa/src/sgx/README.md"], [])]:
        if gate_contexts(cfg, labels, files) != want:
            print(f"automerge: gate_contexts({sorted(labels)}, {files}) gave {gate_contexts(cfg, labels, files)}")
            bad += 1
    for f in (".github/CODEOWNERS", ".github/trusted.yml", ".github/gates.toml", ".github/labeler.yml",
              ".github/dependabot.yml", ".github/workflows/automerge.yml", "tools/ci/gates.py", "tools/lint/lint.sh",
              "tools/release/assets.sh", "site/package-lock.json", "docs/data/releases.json"):
        if not fast_protected(f):
            print(f"automerge: {f} is not protected")
            bad += 1
    for f, want in prot.items():
        if fast_protected(f) != want:
            print(f"automerge: fast_protected({f!r}) gave {not want}")
            bad += 1
    if trusted_logins("# who\nusers:\n- andrewd207  # reviewer\n  - Some-One\nfoo: bar\n") != {"andrewd207", "Some-One"}:
        print("automerge: trusted_logins")
        bad += 1
    for i, (p, lab, want, *files) in enumerate(cases):
        got = decide(p, M, lab, *files)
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
