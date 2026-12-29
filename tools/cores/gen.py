#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
"""Write the tables generated from docs/data/cores.json into README.md and the docs.

    python3 tools/cores/gen.py           rewrite them
    python3 tools/cores/gen.py --check   fail if any is stale (CI)

Each table sits between `<!-- cores.json:NAME -->` and `<!-- /cores.json:NAME -->`
in its page. Edit cores.json, not the tables.
"""

import argparse
import json
import os
import re
import sys

REPO = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))
DATA = os.path.join(REPO, "docs", "data", "cores.json")


def cell(s):
    return (s or "").replace("|", "\\|").replace("\n", " ")


def table(head, rows):
    out = ["| " + " | ".join(head) + " |", "|" + "---|" * len(head)]
    out += ["| " + " | ".join(cell(c) for c in r) + " |" for r in rows]
    return "\n".join(out)


def tier_label(t):
    return "**%s**" % (t[:1].upper() + t[1:])


def matrix(d):
    rows = []
    for c in d["cores"]:
        if c.get("matrix") is False:
            continue
        rows.append([c["name"], c["platforms"], tier_label(c["tier"]), c["kernel"], c["microkernel"],
                     c["mesa"], c["gating"], c["tests"]])
    return table(["Core", "Platforms", "Tier", "Kernel", "Microkernel", "Mesa, GL/ES level", "Gating",
                  "Tests and expectations"], rows)


def chip_id(ch):
    ids = []
    for p in ch.get("pci", []):
        v, dev = p.split(":")
        lo, _, hi = dev.partition("-")
        ids.append("PCI `%s:%s` to `%s:%s`" % (v, lo, v, hi) if hi else "PCI `%s`" % p)
    ids += ["`%s`" % c for c in ch.get("dt", [])]
    return ", ".join(ids) or "None in mainline"


def chips(d):
    cores = {c["id"]: c for c in d["cores"]}
    fams = {f["id"]: f for f in d["families"]}
    order = {"supported": 0, "experimental": 1, "bring-up": 2, "wanted": 3}
    rows = []
    for ch in sorted(d["chips"], key=lambda ch: order[cores[ch["core"]]["tier"]]):
        core = cores[ch["core"]]
        status = tier_label(core["tier"])
        if not ch.get("tested") and core["tier"] != "wanted":
            status += ", untried"
        fam = fams.get(ch.get("family") or "")
        rows.append([ch["name"], ch.get("devices", ""), chip_id(ch), core["name"], status,
                     "[%s](devices/%s.md)" % (fam["title"], fam["id"]) if fam else "None yet"])
    return table(["Chip", "Found in", "ID", "Core", "Status", "Install"], rows)


# README.md's "What works": one row per entry in each core's "readme" list
MARK = {"supported": "🟢", "works": "🟢", "experimental": "🟡", "bring-up": "🟠", "wanted": "⚪"}
WORD = {"supported": "Supported", "works": "Works", "experimental": "Experimental", "bring-up": "In bring-up",
        "wanted": "Not started"}


def version_key(v):
    return tuple(int(x) for x in v.lstrip("v").split("."))


def releases():
    with open(os.path.join(REPO, "docs", "data", "releases.json")) as f:
        return json.load(f)


def api_level():
    """The newest release's levels from docs/data/releases.json, as "OpenGL 3.1 and ES 3.0"."""
    latest = max(releases()["releases"], key=lambda r: version_key(r["version"]))
    return "OpenGL %s and ES %s" % (latest["gl"], latest["gles"])


def listing(xs):
    return " and ".join(xs) if len(xs) < 3 else ", ".join(xs[:-1]) + " and " + xs[-1]


def headline(d):
    """README.md's headline, the same words as the website's (site/src/lib/data.ts headline)."""
    rel = releases()
    rows = sorted(rel["releases"], key=lambda r: version_key(r["version"]))
    now = rows[-1]
    since = next(r["version"] for r in rows if r["gl"] == now["gl"])
    chip = next(c for c in d["chips"] if c.get("family") == "cedarview")
    models = re.sub(r"^Atom\s+", "", chip["devices"]).split(", ")
    netbooks = [m for m in models if m.startswith("N")]
    nettops = [m for m in models if m.startswith("D")]
    out = [
        '<h2 align="center">GMA 3600 netbooks get OpenGL %s</h2>' % now["gl"],
        "",
        '<p align="center">',
        "  <b>Intel Cedarview with GMA 3600 and 3650 graphics: Atom %s netbooks and %s nettops.</b><br>"
        % (listing(netbooks), listing(nettops)),
        "  OpenGL %s and OpenGL ES %s on open drivers since %s, from Debian 13 packages."
        % (now["gl"], now["gles"], since),
    ]
    nxt = rel.get("next")
    if nxt and float(nxt["gl"]) > float(now["gl"]):
        out[-1] += "<br>"
        out.append("  OpenGL %s is coming in %s." % (nxt["gl"], nxt["version"].lstrip("v")))
    out.append("</p>")
    return "\n".join(out)


def what_works(d):
    api = api_level()
    rows = []
    for c in d["cores"]:
        if not c.get("readme"):
            raise SystemExit("gen.py: %s has no readme rows" % c["id"])
        name = c["name"] + (" (5XT)" if c["isa"] == "USSE2" else "")
        for r in c["readme"]:
            state = r.get("state", c["tier"])
            if state != c["tier"] and not (state == "works" and c["tier"] == "supported"):
                raise SystemExit("gen.py: %s row state %s doesn't fit tier %s" % (c["id"], state, c["tier"]))
            note = r.get("note", "").replace("{api}", api)
            rows.append([name, r["hardware"], "%s **%s**%s" % (MARK[state], WORD[state], ": " + note if note else "")])
    return table(["GPU", "Hardware", "Status"], rows)


TABLES = {
    "README.md": {"headline": headline, "what-works": what_works},
    "docs/CORES.md": {"matrix": matrix},
    "docs/CHIPS.md": {"chips": chips},
}


def render(text, name, body):
    pat = re.compile(r"(<!-- cores\.json:%s -->\n).*?(<!-- /cores\.json:%s -->)" % (name, name), re.S)
    if not pat.search(text):
        raise SystemExit("gen.py: no cores.json:%s markers" % name)
    return pat.sub(lambda m: m.group(1) + body + "\n" + m.group(2), text)


def main(argv):
    ap = argparse.ArgumentParser(prog="gen.py", description="Regenerate the cores.json tables in the docs.")
    ap.add_argument("--check", action="store_true", help="only report stale tables; write nothing")
    check = ap.parse_args(argv).check
    with open(DATA) as f:
        d = json.load(f)
    stale = []
    for rel, tables in TABLES.items():
        path = os.path.join(REPO, rel)
        with open(path) as f:
            old = f.read()
        new = old
        for name, fn in tables.items():
            new = render(new, name, fn(d))
        if new != old:
            stale.append(rel)
            if not check:
                with open(path, "w") as f:
                    f.write(new)
    if check and stale:
        print("gen.py: stale (run python3 tools/cores/gen.py): " + ", ".join(stale))
        return 1
    for rel in stale:
        print("gen.py: wrote " + rel)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
