# SPDX-License-Identifier: MIT OR Apache-2.0
# Copyright © 2026 Joseph Telaak
"""Transition check, removed with ukernel.py: build.py's program (the .usasm
sources through usse) is the instruction stream ukernel.py emits, for every
core and build option.

    python3 ukernel/port_check.py [--show N]

For each variant it compares, instruction by instruction, ukernel.py's
resolved text with usse's (immediates in decimal, spacing normalized), and
the labels, patch sites, bounded waits and features. Equal text through the
same encoder is equal bytes.
"""
import json
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(REPO, "tools", "usse"))
sys.path.insert(0, HERE)
import build  # noqa: E402  (the new build: usse and the .usasm sources)
from usse import asm  # noqa: E402
from usse.errors import UsseError  # noqa: E402

FLAGS = ["UK_SENTINEL", "UK_XFER_BANK", "UK_RTLOG", "UK_CCBTRACE", "UK_PWRLOG", "UK_K2LOG",
         "UK_DPMLOG", "UK_TMRLOG", "UK_WAITLOG", "UK_FRAMEPROF", "UK_OVERLAP"]
VARIANTS = [("sgx545", {}), ("sgx530", {})]
VARIANTS += [("sgx545", {f: "1"}) for f in FLAGS]
VARIANTS += [("sgx530", {f: "1"}) for f in FLAGS if f != "UK_OVERLAP"]
VARIANTS += [(c, {"UK_TIMERDIV": "4"}) for c in ("sgx545", "sgx530")]
VARIANTS += [(c, {"UK_NO_IDLE_AP": "1"}) for c in ("sgx545", "sgx530")]
VARIANTS += [("sgx530", {"UK530_VAR": v}) for v in
             ("noreset", "nofl", "nodpmload", "noinv", "otpm1", "kick2")]
VARIANTS += [("sgx530", {"UK530_KICKVAL": "3"}),
             ("sgx530", {"UK530_VAR": "noreset,nofl,nodpmload,noinv,otpm1,kick2",
                         "UK530_KICKVAL": "5"}),
             ("sgx545", {"UK_OVERLAP": "1", "UK_FRAMEPROF": "1", "UK_WAITLOG": "1"}),
             ("sgx545", dict.fromkeys(FLAGS, "1")),
             ("sgx530", dict.fromkeys([f for f in FLAGS if f != "UK_OVERLAP"], "1")),
             ("sgx530", {"UK530_POKE": "0x10:0x5,0xa2c:7"}),
             ("sgx545", {"UK530_POKE": "0x4:0x1"})]

OLD = r"""
import json, re, sys
sys.path.insert(0, sys.argv[1])
import ukernel
a = ukernel.program()
idx, pending, offset, patches = 0, [], {}, {}
for kind, val in a.lines:                     # labels mark the next instruction
    if kind == "label":
        pending.append(val)
        continue
    for n in pending:
        offset[n] = idx
    pending.clear()
    if kind == "patch":
        patches[val[1]] = idx
    idx += 1
for n in pending:
    offset[n] = idx
items, idx = [], 0
for kind, val in a.lines:                     # ba absolute, br relative, as build.py did
    if kind == "label":
        continue
    if kind == "raw":
        items.append(("raw", (val[1], val[0])))
        idx += 1
        continue
    text = f"limm r{val[0]}, #0xdbeef" if kind == "patch" else val
    m = re.match(r"(\(!?p\d\)\s*)?(ba|br)\s+([A-Za-z_]\w*)\s*(\[.*\])?$", text.strip())
    if m:
        name = m.group(3)
        text = text.replace(name, f"#{offset[name] - (idx if m.group(2) == 'br' else 0)}")
    items.append(("text", text))
    idx += 1
feat = ukernel.FEATURES | (1 << 16 if ukernel.XFER_BANK_ALL else 0)
json.dump({"items": items, "labels": offset, "patches": patches, "waits": a.waits,
           "features": feat, "version": ukernel.UK_VERSION, "core": ukernel.CORE_NAME,
           "isa": ukernel.ISA_CORE}, sys.stdout)
"""


def old(core, env):
    e = {k: v for k, v in os.environ.items() if not k.startswith(("UK", "SGX_CORE"))}
    e.update(env, SGX_CORE=core)
    p = subprocess.run([sys.executable, "-c", OLD, HERE], env=e, capture_output=True, text=True)
    if p.returncode:
        raise RuntimeError(p.stderr[-2000:])
    return json.loads(p.stdout)


def new(core, env):
    return build.program(core, env)


def canon_old(kind, v):
    if kind == "raw":
        return f"raw {v[0]:#x} {v[1]:#x}"
    return asm.canonical(v)


def compare(core, env, show):
    o = old(core, env)
    try:
        p = new(core, env)
    except UsseError as e:
        return [f"usse: {e}"]
    errs = []
    a = [canon_old(k, v) for k, v in o["items"]]
    b = [f"raw {it.raw[0]:#x} {it.raw[1]:#x}" if it.raw else asm.canonical(it.text)
         for it in p.items]
    n = 0
    for i in range(max(len(a), len(b))):
        x = a[i] if i < len(a) else "<none>"
        y = b[i] if i < len(b) else "<none>"
        if x != y:
            if n < show:
                loc = p.items[i].loc if i < len(p.items) else ""
                errs.append(f"  #{i}: ukernel.py {x!r}\n        usse      {y!r}  ({loc})")
            n += 1
    if n:
        errs.insert(0, f"{n} instructions differ ({len(a)} vs {len(b)})")
    if o["labels"] != p.labels:
        miss = sorted(set(o["labels"]) - set(p.labels))[:8]
        extra = sorted(set(p.labels) - set(o["labels"]))[:8]
        moved = sorted(k for k in set(o["labels"]) & set(p.labels)
                       if o["labels"][k] != p.labels[k])[:8]
        errs.append(f"labels: missing {miss}, extra {extra}, moved {moved}")
    names = {"ctlblk": "ta3dctl", "pdtable": "pdtable"}
    op = sorted((i, names[k]) for k, i in o["patches"].items())
    np_ = sorted((i, v) for i, v, _ in p.patches)
    if op != np_:
        errs.append(f"patches: ukernel.py {op}, usse {np_}")
    ow = [tuple(w) for w in o["waits"]]
    if ow != p.waits:
        errs.append(f"waits: ukernel.py {ow[:4]}..., usse {p.waits[:4]}...")
    if o["features"] != p.features:
        errs.append(f"features: ukernel.py {o['features']:#x}, usse {p.features:#x}")
    if o["version"] != p.interface or o["core"] != p.core or f"sgx{o['isa']}" != p.encoding:
        errs.append(f"header: {o['version']:#x} {o['core']} sgx{o['isa']} vs "
                    f"{p.interface} {p.core} {p.encoding}")
    return errs


def main():
    show = int(sys.argv[sys.argv.index("--show") + 1]) if "--show" in sys.argv else 10
    bad = 0
    for core, env in VARIANTS:
        name = core + "".join(f" {k}={v}" for k, v in env.items())
        try:
            errs = compare(core, env, show)
        except Exception as e:  # noqa: BLE001  report every variant, then fail
            errs = [f"{type(e).__name__}: {e}"]
        print(("FAIL " if errs else "ok   ") + name)
        for e in errs:
            print("  " + e)
        bad += bool(errs)
    print(f"port_check: {len(VARIANTS) - bad}/{len(VARIANTS)} variants identical")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
