#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
"""One short comment on a pull request listing its failing checks and the fix
for each, edited in place on every run (.github/workflows/ci-summary.yml).

    ci_summary.py --sha SHA [--dry-run]

Reads the check runs and statuses on the head commit. With nothing failing and
no comment yet it posts nothing; an earlier comment becomes "all passing".
Uses the gh CLI with GH_TOKEN.
"""
import argparse
import json
import os
import re
import subprocess
import sys

MARK = "<!-- ci-summary -->"
BAD = {"failure", "timed_out", "action_required", "startup_failure"}

# check name (a regular expression) -> what to do about it
HINTS = [
    (r"lint", None),  # the summary job: its checks are listed
    (r"pr-gate", "a commit lacks `Signed-off-by` (`git rebase --signoff origin/dev`, then push),"
                 " or a shell, Python or microkernel check failed: the job log names it"),
    (r"diff", "driver-diff: output changed. Meant? Ask for the `driver-change` label;"
              " required-gates re-runs it. Not meant: the job summary shows the first difference"),
    (r"compare", "shader-diff: compiled shaders changed. Meant? Ask for the `shader-change`"
                 " label and give the counts; not meant: the summary lists the programs"),
    (r"required-gates", "a board gate failed or a diff failed; the status says which"),
    (r"lab/(.+)", "the board lab's run failed; its link has the log"),
]


def gh_json(*args):
    out = subprocess.run(["gh", "api", *args], capture_output=True, text=True, check=True).stdout
    return json.loads(out) if out.strip() else None


def code(text, limit=80):
    """Text from a pull request's own workflows (job names) as a code span:
    no mentions, links or markup, even if the span itself were broken."""
    t = re.sub(r"[`@\[\]<>\\|\r\n]", "-", str(text))[:limit]
    return f"`{t}`"


def safe_url(url):
    return url if re.fullmatch(r"https://github\.com/[\w./?=&%#-]+", url or "") else ""


def hint(name):
    for rx, text in HINTS:
        m = re.fullmatch(rx, name)
        if m:
            return None if text is None else text.format(*m.groups())
    return "see the job log"


def warnings(repo, run):
    """lint (commits)'s warnings (long subjects, fixup commits), which don't fail it."""
    if not run or run["conclusion"] != "success" or not (run.get("output") or {}).get(
            "annotations_count"):
        return []
    notes = gh_json(f"repos/{repo}/check-runs/{run['id']}/annotations?per_page=50")
    return [code(a["message"], 160) for a in notes
            if a.get("annotation_level") == "warning" and
            re.match(r"commit [0-9a-f]{7,40}\b", a.get("message") or "")]


def failures(repo, sha):
    """([(name, url, hint)] of failing checks, [warning] from lint (commits))."""
    out = []
    wf = {r["check_suite_id"]: r["name"] for r in
          gh_json(f"repos/{repo}/actions/runs?head_sha={sha}&per_page=100")["workflow_runs"]}
    runs = gh_json("--paginate", "--slurp", f"repos/{repo}/commits/{sha}/check-runs?per_page=100")
    latest = {}
    for page in runs:
        for r in page["check_runs"]:
            if r["status"] != "completed":
                continue
            name = r["name"]
            w = wf.get(r["check_suite"]["id"])
            if w and not name.startswith(w) and hint(name) == "see the job log":
                name = f"{w} / {name}"
            prev = latest.get(name)
            if not prev or r["completed_at"] > prev["completed_at"]:
                latest[name] = r
    lint = []
    for name, r in sorted(latest.items()):
        if r["conclusion"] not in BAD:
            continue
        m = re.fullmatch(r"lint \((\w+)\)", name)
        if m:
            lint.append((m.group(1), r["html_url"]))
            continue
        h = hint(name)
        if h:
            out.append((name, r["html_url"], h))
    if lint:
        checks = " ".join(c for c, _ in lint)
        links = ", ".join(f"[{c}]({safe_url(u)})" for c, u in lint)
        out.insert(0, ("lint", "", f"{links}. Each problem is annotated on its line;"
                                   f" locally: `tools/lint/lint.sh {checks}`"))
    st = gh_json(f"repos/{repo}/commits/{sha}/status?per_page=100")
    for s in st["statuses"]:
        if s["state"] in ("failure", "error"):
            h = hint(s["context"])
            desc = f" ({s['description']})" if s.get("description") else ""
            out.append((s["context"] + desc, s.get("target_url") or "", h or "see its link"))
    # the lint line is ours; every other name came from a workflow or status
    out = [(n, u, h) if n == "lint" else (code(n), u, h) for n, u, h in out]
    return out, warnings(repo, latest.get("lint (commits)"))


def body(sha, fails, notes=()):
    if not fails and not notes:
        return f"{MARK}\nAll finished checks pass on {sha[:10]}."
    if fails:
        lines = [MARK, f"**{len(fails)} check(s) failing on {sha[:10]}:**", ""]
    else:
        lines = [MARK, f"All finished checks pass on {sha[:10]}.", ""]
    for name, url, h in fails:
        url = safe_url(url)
        link = f"[{name}]({url})" if url else name
        lines.append(f"- {link}: {h}")
    if notes:
        lines += ([""] if fails else []) + ["Commit notes (warnings, nothing blocks on them):", ""]
        lines += [f"- {n}" for n in notes[:20]]
    lines += ["", "<sub>Updated in place on every run. CONTRIBUTING.md has the details.</sub>"]
    return "\n".join(lines)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--sha", required=True)
    ap.add_argument("--repo", default=os.environ.get("GITHUB_REPOSITORY"))
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args()
    if not re.fullmatch(r"[0-9a-f]{40}", a.sha):
        raise SystemExit("ci_summary: bad sha")
    pulls = gh_json("--paginate", "--slurp", f"repos/{a.repo}/pulls?state=open&per_page=100")
    prs = [p["number"] for page in pulls for p in page if p["head"]["sha"] == a.sha]
    if not prs:
        return 0
    fails, notes = failures(a.repo, a.sha)
    text = body(a.sha, fails, notes)
    for n in prs:
        comments = gh_json("--paginate", "--slurp", f"repos/{a.repo}/issues/{n}/comments?per_page=100")
        mine = [c for page in comments for c in page
                if c["user"]["login"] == "github-actions[bot]" and c["body"].startswith(MARK)]
        if not mine and not fails and not notes:
            continue
        if mine and mine[-1]["body"] == text:
            continue
        print(f"#{n}:\n{text}\n")
        if a.dry_run:
            continue
        if mine:
            path, method = f"repos/{a.repo}/issues/comments/{mine[-1]['id']}", "PATCH"
        else:
            path, method = f"repos/{a.repo}/issues/{n}/comments", "POST"
        subprocess.run(["gh", "api", "-X", method, path, "--input", "-"],
                       input=json.dumps({"body": text}), text=True, check=True,
                       capture_output=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
