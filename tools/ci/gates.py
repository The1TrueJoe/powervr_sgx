#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
"""The board gates a pull request needs, and the "required-gates" status.

    gates.py --pr N [--dry-run]     evaluate one pull request
    gates.py --sha SHA [--dry-run]  every open pull request with that head
    gates.py --selftest

.github/gates.toml says which changes need which core's gate. This reads the
pull request's files and labels, the driver-diff and shader-diff runs on its
head, and the lab's statuses; adds the "gate: <core>" labels, which the board
lab reads as its request; re-runs a failed diff once its change label is on;
and posts "required-gates": success when every needed gate and every lab run
the labels ask for passed (or none is needed), pending while one is still to
come, failure when one failed. Uses the gh CLI with GH_TOKEN.
"""
import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
import tomllib

HERE = os.path.dirname(os.path.abspath(__file__))
REPO_DIR = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
import cores_touched  # noqa: E402

CONTEXT = "required-gates"
# drm-shim and compiler diffs: the workflow file, its change label, its result artifact
DIFFS = [(".github/workflows/driver-diff.yml", "driver-change", "diff-result"),
         (".github/workflows/shader-diff.yml", "shader-change", "shader-diff-result")]
DIFF_CORES = {"sgx545", "sgx530"}  # the cores both diffs run


# Paths that always need the core gates, whatever driver-diff and shader-diff say: those two run the
# pull request's own code, so a fork's change can make them report "no change".
FLOOR = ("mesa/src/gallium/drivers/sgx/", "mesa/src/gallium/winsys/sgx/", "mesa/src/sgx/", "ukernel/",
         "libpvr/", "libdrm/")


LAB_LABEL = re.compile(r"(gate|bench|smoke): sgx\d{3}")


def load_config(path=None):
    with open(path or os.path.join(REPO_DIR, ".github", "gates.toml"), "rb") as f:
        cfg = tomllib.load(f)
    # the only labels this script adds; never "lab: approve", which only a
    # maintainer gives (the lab ignores it from a bot)
    for g in list(cfg["gate"].values()) + list(cfg.get("run", {}).values()):
        if not LAB_LABEL.fullmatch(g["label"]):
            raise SystemExit(f"gates.toml: label {g['label']!r} is not gate:/bench:/smoke: <core>")
    return cfg


def needs(cfg, files, labels, diff_cores, globs):
    """Cores whose gate the change needs: {core: [reasons]}."""
    gates = cfg["gate"]
    kp = cores_touched.compile_globs(cfg["kernel_paths"])
    kn = cores_touched.compile_globs(cfg.get("kernel_paths_not", []))
    ng = cores_touched.compile_globs(cfg.get("no_gate_paths", []))
    ngn = cores_touched.compile_globs(cfg.get("no_gate_paths_not", []))
    regs = {c: cores_touched.compile_globs(globs.get(c, [])) for c in cores_touched.CORES}
    out = {}
    no_gate = bool(files) and all(cores_touched.matches(f, ng) and not cores_touched.matches(f, ngn)
                                  for f in files)

    def add(core, why):
        if core in gates and why not in out.setdefault(core, []):
            out[core].append(why)

    for f in files:
        hit = [c for c in cores_touched.CORES if cores_touched.matches(f, regs[c])]
        if cores_touched.matches(f, kp) and not cores_touched.matches(f, kn):
            for c in hit or gates:
                add(c, "kernel")
        if f.startswith("ukernel/golden/") and f.endswith(".sha256"):
            add(os.path.basename(f)[:-len(".sha256")], "microkernel golden")
        if f.startswith(FLOOR) and not f.endswith(".md"):
            for c in hit or gates:
                add(c, "driver path")
        # a core the diffs don't run: its own Mesa files
        if f.startswith("mesa/"):
            for c in hit:
                if c in gates and c not in DIFF_CORES:
                    add(c, "its Mesa files")
    # the emulator, its workflows and docs alone: the kernel and driver checks above still
    # apply, the diffs' results don't
    if no_gate:
        diff_cores = set()
    for c in diff_cores:
        add(c, "output changed")
    for c, g in gates.items():
        if g.get("follows") in diff_cores:
            add(c, f"{g['follows']} output changed")
        if g["label"] in labels:
            add(c, "label")
    return out


def gh(*args, data=None, check=True):
    p = subprocess.run(["gh", *args], input=data, capture_output=True, text=True)
    if check and p.returncode:
        sys.stderr.write(p.stderr)
        raise SystemExit(f"gh {' '.join(args[:3])}: exit {p.returncode}")
    return p.stdout


def api(path, *args, **kw):
    out = gh("api", path, *args, **kw)
    return json.loads(out) if out.strip() else None


def api_lines(path, jq):
    return [x for x in gh("api", "--paginate", path, "--jq", jq).splitlines() if x]


class Repo:
    def __init__(self, name, dry):
        self.name, self.dry = name, dry

    def write(self, method, path, body):
        if self.dry:
            print(f"dry run: {method} {path} {json.dumps(body)}")
            return
        gh("api", "-X", method, f"repos/{self.name}/{path}", "--input", "-", data=json.dumps(body))

    def latest_runs(self, sha):
        """workflow file -> its newest pull_request run on sha. By file, not by
        name: a pull request can add a workflow with any name."""
        runs = api(f"repos/{self.name}/actions/runs?head_sha={sha}&per_page=100")["workflow_runs"]
        out = {}
        for r in sorted(runs, key=lambda r: (r["run_number"], r["run_attempt"])):
            if r["event"] == "pull_request":
                out[r["path"]] = r
        return out

    def diff_result(self, run_id, artifact):
        with tempfile.TemporaryDirectory() as d:
            p = subprocess.run(["gh", "run", "download", str(run_id), "-R", self.name,
                                "-n", artifact, "-D", d], capture_output=True, text=True)
            if p.returncode:
                return None
            try:
                with open(os.path.join(d, "result.json"), encoding="utf-8") as f:
                    got = json.load(f)
            except (OSError, ValueError):
                return None
            return parse_diff(got)


def parse_diff(got):
    """The cores a diff result says changed, or None (read as: every core) for anything but exactly
    {"differ": ["sgx545-...", ...]}: the artifact is built from the pull request's code."""
    if not isinstance(got, dict) or not isinstance(got.get("differ"), list):
        return None
    out = set()
    for c in got["differ"]:
        m = re.fullmatch(r"(sgx\d{3})(-[A-Za-z0-9_.-]*)?", c) if isinstance(c, str) else None
        if not m:
            return None
        out.add(m.group(1))
    return out


def evaluate(repo, cfg, number, run_url):
    pr = api(f"repos/{repo.name}/pulls/{number}")
    sha = pr["head"]["sha"]
    labels = {lb["name"] for lb in pr["labels"]}
    trusted = (pr["head"]["repo"] or {}).get("full_name") == repo.name
    files = api_lines(f"repos/{repo.name}/pulls/{number}/files?per_page=100", ".[].filename")
    globs = cores_touched.labeler_globs(os.path.join(REPO_DIR, ".github", "labeler.yml"))
    runs = repo.latest_runs(sha)
    statuses = {s["context"]: s for s in
                api(f"repos/{repo.name}/commits/{sha}/status?per_page=100")["statuses"]}
    mine = statuses.get(CONTEXT, {}).get("description") or ""
    mine_state = statuses.get(CONTEXT, {}).get("state")
    if mine_state is None:
        # ours first, before anything here can fail
        repo.write("POST", f"statuses/{sha}", {"state": "pending", "context": CONTEXT,
                                              "description": "working out the gates"})

    failed, waiting, passed, notes = [], [], [], []
    diff_cores = set()
    for path, label, artifact in DIFFS:
        wf = os.path.basename(path)[:-len(".yml")]
        r = runs.get(path)
        if not r:
            continue
        if r["status"] != "completed":
            waiting.append(wf)
        elif r["conclusion"] == "success":
            if label in labels:
                got = repo.diff_result(r["id"], artifact) if trusted else None
                diff_cores |= DIFF_CORES if got is None else got & DIFF_CORES
        elif r["conclusion"] == "failure" and label in labels and r["run_attempt"] < 2:
            repo.write("POST", f"actions/runs/{r['id']}/rerun-failed-jobs", {})
            waiting.append(f"{wf} (re-run with {label})")
        elif r["conclusion"] == "failure":
            failed.append(f"{wf} (fix it, or label {label} if the change is meant)")
        else:
            waiting.append(f"{wf} {r['conclusion']}: re-run it")

    need = needs(cfg, files, labels, diff_cores, globs)
    # a gate that has run on this head counts, whatever its label does now (the
    # lab may take a label off once it queues the job)
    for core, g in cfg["gate"].items():
        if g["status"] in statuses and core not in need:
            need[core] = ["has a status"]
    for core in sorted(need):
        lb = cfg["gate"][core]["label"]
        if lb not in labels:
            repo.write("POST", f"issues/{number}/labels", {"labels": [lb]})

    wanted = [(core, g["status"], g["enabled"]) for core, g in cfg["gate"].items() if core in need]
    wanted += [(name, r["status"], r["enabled"]) for name, r in cfg.get("run", {}).items()
               if r["label"] in labels or r["status"] in statuses]
    waived = cfg["waive_label"] in labels
    for core, ctx, enabled in wanted:
        if not enabled:
            notes.append(f"{ctx} advisory (lab not serving it yet)")
            continue
        if ctx not in statuses and not waived:
            # recorded on first sight: once it exists, taking the label off
            # can't drop the requirement; the lab's own result replaces it
            repo.write("POST", f"statuses/{sha}", {"state": "pending", "context": ctx,
                                                  "description": "waiting for the board lab"})
            statuses[ctx] = {"state": "pending"}
        st = statuses.get(ctx, {}).get("state")
        if waived:
            notes.append(f"{ctx} waived")
        elif st == "success":
            passed.append(ctx)
        elif st in ("failure", "error"):
            failed.append(ctx)
        else:
            waiting.append(ctx)

    if failed:
        state, desc = "failure", "failed: " + ", ".join(failed)
    elif waiting:
        state, desc = "pending", "waiting for " + ", ".join(waiting)
    elif waived and wanted:
        state, desc = "success", "gates waived by a maintainer"
    elif passed:
        state, desc = "success", "passed: " + ", ".join(passed)
    else:
        state, desc = "success", "no board gate needed" + ("; " + notes[0] if notes else "")
    if len(desc) > 140:
        desc = desc[:137] + "..."
    print(f"#{number} {sha[:12]}: {state}: {desc}")
    for core, why in sorted(need.items()):
        print(f"  needs {core}: {', '.join(why)}")
    for n in notes:
        print(f"  {n}")
    summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if summary:
        with open(summary, "a", encoding="utf-8") as f:
            f.write(f"### #{number}: {state}\n\n{desc}\n\n")
            for core, why in sorted(need.items()):
                f.write(f"- needs the {core} gate: {', '.join(why)}\n")
            for n in notes:
                f.write(f"- {n}\n")
    if mine != desc or mine_state != state:
        body = {"state": state, "context": CONTEXT, "description": desc}
        if run_url:
            body["target_url"] = run_url
        repo.write("POST", f"statuses/{sha}", body)


SELFTEST = [
    # files, labels, diff cores, the cores needed
    (["docs/CORES.md", "README.md"], set(), set(), set()),
    (["mesa/src/sgx/compiler/usse1/x.c"], set(), set(), {"sgx545", "sgx530", "sgx535"}),   # the floor
    (["mesa/src/sgx/compiler/usse1/x.c"], set(), {"sgx530"}, {"sgx545", "sgx530", "sgx535"}),
    (["mesa/src/gallium/winsys/sgx/x.c"], set(), set(), {"sgx545", "sgx530", "sgx535"}),
    (["mesa/src/sgx/README.md"], set(), set(), set()),
    (["drm/powervr_sgx/pvrsgx_core.c"], set(), set(), {"sgx545", "sgx530", "sgx535"}),
    (["drm/powervr_sgx/pvrsgx_530.c"], set(), set(), {"sgx530"}),
    (["drm/powervr_sgx/tests/pvrsgx_mmu_test.c"], set(), set(), set()),
    (["drm/gma500/0001-x.patch"], set(), set(), {"sgx545"}),
    (["ukernel/src/x.usasm", "ukernel/golden/sgx530.sha256"], set(), set(), {"sgx545", "sgx530", "sgx535"}),
    (["ukernel/golden/sgx530.sha256"], set(), set(), {"sgx530"}),
    (["ukernel/src/x.usasm"], set(), set(), {"sgx545", "sgx530", "sgx535"}),
    (["mesa/src/gallium/drivers/sgx/sgx_state535.c"], set(), set(), {"sgx535"}),
    (["mesa/src/sgx/isa/sgx2.xml"], set(), set(), set()),                                   # sgx544 only: no gate
    ([".github/workflows/lint.yml"], {"gate: sgx545"}, set(), {"sgx545"}),
    # the emulator, its workflows and docs: no gate even when the diffs say output changed
    (["tools/sgxemu/src/core.c", ".github/workflows/sgxemu-deqp.yml", "docs/porting/x.md"],
     set(), {"sgx545", "sgx530"}, set()),
    (["tools/sgxemu/ci/guest-ci.sh"], {"gate: sgx545"}, set(), {"sgx545"}),
    # ... but a kernel or driver file beside them still gates
    (["tools/sgxemu/src/core.c", "drm/powervr_sgx/pvrsgx_drv.c"], set(), set(),
     {"sgx545", "sgx530", "sgx535"}),
    (["tools/sgxemu/src/core.c", "ukernel/src/x.usasm"], set(), set(), {"sgx545", "sgx530", "sgx535"}),
    (["tools/sgxemu/src/core.c", "docs/uapi/powervr_sgx_drm.h"], set(), set(),
     {"sgx545", "sgx530", "sgx535"}),
    (["tools/sgxemu/src/core.c", ".github/workflows/lint.yml"], set(), {"sgx545"}, {"sgx545", "sgx535"}),
    (["docs/uapi/cmd/pvrsgx_cmd_defs.c"], set(), {"sgx545"}, {"sgx545", "sgx535"}),        # uAPI isn't docs
]


def selftest():
    bad = 0
    for got, want in [({"differ": ["sgx545-gles2", "sgx530"]}, {"sgx545", "sgx530"}), ({"differ": []}, set()),
                      ({"differ": "none"}, None), ({"differ": [1]}, None), ({"differ": ["x; rm"]}, None),
                      ([], None), ({}, None), ("no change", None), ({"differ": ["sgx545"], "x": 1}, {"sgx545"})]:
        if parse_diff(got) != want:
            print(f"gates: parse_diff({got!r}) gave {parse_diff(got)!r}, want {want!r}")
            bad += 1
    cfg = load_config()
    globs = cores_touched.labeler_globs(os.path.join(REPO_DIR, ".github", "labeler.yml"))
    for files, labels, diff, want in SELFTEST:
        got = set(needs(cfg, files, labels, diff, globs))
        if got != want:
            print(f"gates: {files} {sorted(labels)} {sorted(diff)} gave {sorted(got)}, want {sorted(want)}")
            bad += 1
    print(f"gates: selftest, {bad} wrong of {len(SELFTEST) + 9}")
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
    cfg = load_config()
    run_url = None
    if os.environ.get("GITHUB_RUN_ID"):
        run_url = (f"{os.environ.get('GITHUB_SERVER_URL', 'https://github.com')}/{a.repo}"
                   f"/actions/runs/{os.environ['GITHUB_RUN_ID']}")
    if a.pr:
        prs = [a.pr]
    else:
        if not all(c in "0123456789abcdef" for c in a.sha) or len(a.sha) != 40:
            raise SystemExit("gates: bad sha")
        prs = [int(n) for n in api_lines(f"repos/{a.repo}/pulls?state=open&per_page=100",
                                         f'.[] | select(.head.sha == "{a.sha}") | .number')]
    for n in prs:
        evaluate(repo, cfg, n, run_url)
    return 0


if __name__ == "__main__":
    sys.exit(main())
