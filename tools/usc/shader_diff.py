"""Compile a fixed shader corpus for each core and option set, and compare two
such runs: a pull request's compiler against its base's (docs/MESA-LAYOUT.md,
"Proving a move changes nothing"; .github/workflows/shader-diff.yml).

    python3 -I tools/usc/shader_diff.py dump SGXC OUTDIR [-j N]
    python3 -I tools/usc/shader_diff.py compare BASE HEAD [--summary FILE] [--allow]

dump compiles every shader of the corpus (tools/isa/corpus/c*.glsl and
tools/usc/tests/*/*.glsl) with run_corpus.py under each configuration below and
writes OUTDIR/<config>/<corpus>/<nnn>-<name>.{code,code1,usp,info} with
OUTDIR/manifest.json. A configuration that needs an sgxc option the given sgxc
doesn't have (an older base) is recorded as skipped.

compare reports every program whose words or output differ, or that compiles on
one side only, with the instruction counts of both. It exits 1 on any
difference, unless --allow (the pull request is labeled shader-change).
"""
import argparse
import concurrent.futures
import glob
import json
import os
import re
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, HERE)
import run_corpus  # noqa: E402

# name, run_corpus switches, more sgxc arguments, sgxc options needed
# (VERSION: run_corpus's #version line)
CONFIGS = [
    ("sgx545", {}, [], ""),
    ("sgx545-f16", {"F16": True}, [], ""),
    ("sgx545-driver", {"DRIVER": True}, [], ""),
    ("sgx545-driver-all", {"DRIVER": True, "DRIVER_ALL": True, "DEP_F16": True}, [], ""),
    ("sgx545-fixed-function", {"DRIVER": True, "MEDIUMP": True}, [], ""),
    ("sgx545-glsl130", {"VERSION": "#version 130"}, ["-G", "130"], ""),
    ("sgx530", {}, ["-C", "sgx530"], "C"),
    ("sgx530-driver", {"DRIVER": True}, ["-C", "sgx530"], "C"),
]

OUTPUTS = ("code", "code1", "usp", "info")


def corpora():
    files = sorted(glob.glob(os.path.join(REPO, "tools/isa/corpus/c*.glsl")))
    files += sorted(glob.glob(os.path.join(HERE, "tests/*/*.glsl")))
    return [(os.path.relpath(f, REPO).replace("/", "_").removesuffix(".glsl"), f) for f in files]


def sgxc_options(sgxc):
    """the option letters sgxc's usage line lists"""
    r = subprocess.run([sgxc, "-?"], capture_output=True, text=True)
    usage = r.stderr + r.stdout
    return set(re.findall(r"\[-([A-Za-z])", usage))


def run_one(sgxc, switches, extra, cdir, path):
    """one corpus file under one configuration, in its own process (run_corpus
    keeps its switches in globals)"""
    for k in ("F16", "DRIVER", "MEDIUMP", "DRIVER_ALL", "DEP_F16"):
        setattr(run_corpus, k, switches.get(k, False))
    run_corpus.VERSION = switches.get("VERSION", "")
    run_corpus.EXTRA = extra
    os.makedirs(cdir, exist_ok=True)
    out = {}
    for idx, (kind, name, src) in enumerate(run_corpus.parse(path)):
        ok, line, err = run_corpus.compile_one(sgxc, kind, name, src, cdir, idx, False)
        out[f"{idx:03d}-{name}"] = {"ok": ok, "line": line, "err": err}
    shutil.rmtree(os.path.join(cdir, "work"), ignore_errors=True)
    return out


def dump(a):
    sgxc = os.path.abspath(a.sgxc)
    have = sgxc_options(sgxc)
    extra_all = ["-S"] if "S" in have else []
    man = {"options": sorted(have), "info": "S" in have, "configs": {}}
    jobs = {}
    with concurrent.futures.ProcessPoolExecutor(a.j) as ex:
        for name, switches, extra, needs in CONFIGS:
            missing = [o for o in needs if o not in have]
            if missing:
                man["configs"][name] = {"skipped": "sgxc has no -" + ", -".join(missing)}
                continue
            man["configs"][name] = {"programs": {}}
            for cname, path in corpora():
                cdir = os.path.join(a.outdir, name, cname)
                f = ex.submit(run_one, sgxc, switches, extra + extra_all, cdir, path)
                jobs[f] = (name, cname)
        for f in concurrent.futures.as_completed(jobs):
            name, cname = jobs[f]
            for prog, r in f.result().items():
                man["configs"][name]["programs"][f"{cname}/{prog}"] = r
    for name, c in man["configs"].items():
        p = c.get("programs")
        if p is not None:
            ok = sum(r["ok"] for r in p.values())
            print(f"{name}: {ok}/{len(p)} compiled")
        else:
            print(f"{name}: skipped ({c['skipped']})")
    with open(os.path.join(a.outdir, "manifest.json"), "w") as f:
        json.dump(man, f, indent=1, sort_keys=True)


def count(line):
    m = re.search(r": (\d+) instructions", line)
    return int(m.group(1)) if m else None


def read(path):
    try:
        with open(path, "rb") as f:
            return f.read()
    except FileNotFoundError:
        return None


def compare(a):
    base = json.load(open(os.path.join(a.base, "manifest.json")))
    head = json.load(open(os.path.join(a.head, "manifest.json")))
    outputs = [o for o in OUTPUTS if o != "info" or (base["info"] and head["info"])]
    lines = ["## shader-diff", ""]
    if "info" not in outputs:
        lines.append("One side's sgxc has no `-S`: the `.info` outputs are not compared.\n")
    lines += ["| configuration | programs | compiled (base, head) | differ | instructions (base, head) |",
              "|---|---|---|---|---|"]
    details = []
    n_diff = 0
    differ_cores = set()
    for name, _, _, _ in CONFIGS:
        b = base["configs"].get(name, {"skipped": "not in base's run"})
        h = head["configs"].get(name, {"skipped": "not in head's run"})
        if "skipped" in b or "skipped" in h:
            why = b.get("skipped") or h.get("skipped")
            lines.append(f"| {name} | skipped: {why} | | | |")
            continue
        bp, hp = b["programs"], h["programs"]
        differ = 0
        tb = th = 0
        for prog in sorted(set(bp) | set(hp)):
            rb, rh = bp.get(prog), hp.get(prog)
            okb, okh = bool(rb and rb["ok"]), bool(rh and rh["ok"])
            cb = count(rb["line"]) if okb else None
            ch = count(rh["line"]) if okh else None
            tb += cb or 0
            th += ch or 0
            what = []
            if okb != okh:
                what.append("compiles on " + ("base" if okb else "head") + " only")
            elif okb:
                for o in outputs:
                    if read(os.path.join(a.base, name, prog + "." + o)) != read(os.path.join(a.head, name, prog + "." + o)):
                        what.append(o)
            if what:
                differ += 1
                details.append(f"| {name} | `{prog}` | {', '.join(what)} | {cb} | {ch} |")
        n_diff += differ
        if differ:
            differ_cores.add(name.split("-")[0])
        okb = sum(r["ok"] for r in bp.values())
        okh = sum(r["ok"] for r in hp.values())
        lines.append(f"| {name} | {len(hp)} | {okb}, {okh} | {differ} | {tb}, {th} |")
    if details:
        lines += ["", "| configuration | program | differs in | instructions, base | head |", "|---|---|---|---|---|"]
        lines += details[:500]
        if len(details) > 500:
            lines.append(f"\n... and {len(details) - 500} more")
    lines.append("")
    if n_diff and a.allow:
        lines.append(f"{n_diff} programs differ; allowed by the shader-change label.")
    elif n_diff:
        lines.append(f"{n_diff} programs differ. A change meant to move shaders carries the "
                     "shader-change label and gives these counts in its description.")
    else:
        lines.append("Identical output.")
    text = "\n".join(lines) + "\n"
    sys.stdout.write(text)
    if a.summary:
        with open(a.summary, "a") as f:
            f.write(text)
    if a.json:
        with open(a.json, "w") as f:
            json.dump({"differ": sorted(differ_cores)}, f)
    return 1 if n_diff and not a.allow else 0


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    d = sub.add_parser("dump")
    d.add_argument("sgxc")
    d.add_argument("outdir")
    d.add_argument("-j", type=int, default=os.cpu_count())
    c = sub.add_parser("compare")
    c.add_argument("base")
    c.add_argument("head")
    c.add_argument("--summary")
    c.add_argument("--allow", action="store_true")
    c.add_argument("--json", help="write the cores whose output differs here")
    a = ap.parse_args()
    if a.cmd == "dump":
        os.makedirs(a.outdir, exist_ok=True)
        dump(a)
        return 0
    return compare(a)


if __name__ == "__main__":
    sys.exit(main())
