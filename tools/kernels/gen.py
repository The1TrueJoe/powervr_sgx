#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
"""The supported-kernels table in docs/INSTALL.md, from docs/data/kernels.json.

    python3 tools/kernels/gen.py           rewrite the table
    python3 tools/kernels/gen.py --check   fail if it is stale (CI)

The table goes between <!-- kernels.json:table --> and <!-- /kernels.json:table -->.
"""
import argparse
import json
import pathlib
import re
import sys

TOP = pathlib.Path(__file__).resolve().parents[2]
DATA = TOP / "docs/data/kernels.json"
DOCS = ["docs/INSTALL.md"]
MONTHS = "Jan Feb Mar Apr May Jun Jul Aug Sep Oct Nov Dec".split()


def eol(s):
    year, month = s.split("-")
    return "%s %s" % (MONTHS[int(month) - 1], year)


def table(d):
    rows = ["| Kernel | Longterm until | `powervr-sgx-dkms` | Note |", "|---|---|---|---|"]
    for k in d["longterm"]:
        rows.append("| %s | %s | %s | %s |" % (k["series"], eol(k["eol"]),
                                               "Yes" if k["supported"] else "No", k.get("note", "")))
    rows.append("")
    rows.append("Any kernel from %s on works, longterm or not (Ubuntu 24.04's 6.8 too), if it has the four helpers below."
                % d["minimum"])
    return "\n".join(rows)


def render(text, body):
    pat = re.compile(r"(<!-- kernels\.json:table -->\n).*?(<!-- /kernels\.json:table -->)", re.S)
    if not pat.search(text):
        raise SystemExit("gen.py: no kernels.json:table markers")
    return pat.sub(lambda m: m.group(1) + body + "\n" + m.group(2), text)


def main(argv):
    ap = argparse.ArgumentParser()
    ap.add_argument("--check", action="store_true", help="only report a stale table; write nothing")
    check = ap.parse_args(argv).check
    body = table(json.loads(DATA.read_text()))
    stale = []
    for name in DOCS:
        p = TOP / name
        old = p.read_text()
        new = render(old, body)
        if new != old:
            stale.append(name)
            if not check:
                p.write_text(new)
    if check and stale:
        print("gen.py: stale: %s (python3 tools/kernels/gen.py)" % ", ".join(stale))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
