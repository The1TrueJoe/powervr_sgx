#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
"""Print and check a .usse file: the open microkernel powervr_sgx loads
(format 1, docs/USSE-FORMAT.md). `usse info` does the same; this script
stays for the callers that name it.

    usse-info.py FILE...                print the header and tables, check them
    usse-info.py --core sgx530 FILE     also the rules that depend on the core:
                                        its instruction set and context mode
    usse-info.py --hexdump FILE         the header area in hex, as the spec shows it
    usse-info.py --json FILE            the fields and findings as JSON
    usse-info.py --strict FILE          warnings fail too

Errors are what the driver refuses. Warnings are what a format 1 writer must
not do but the driver accepts. Notes are information. Exit status 0 when every
file has no errors (and, with --strict, no warnings), else 1.
"""
import argparse
import json
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "usse"))
from usse.container import *  # noqa: E402,F401,F403  (the reader lives in the usse package)
from usse.container import CORES, HEADER_MIN, hexdump, parse, show  # noqa: E402


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("files", nargs="+")
    ap.add_argument("--core", choices=sorted(CORES))
    ap.add_argument("--strict", action="store_true")
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--hexdump", action="store_true")
    a = ap.parse_args(argv)
    rc, out = 0, {}
    for path in a.files:
        with open(path, "rb") as fp:
            data = fp.read()
        r = parse(data, a.core)
        if r["errors"] or (a.strict and r["warnings"]):
            rc = 1
        if a.json:
            out[path] = dict(r, ok=not r["errors"])
        elif a.hexdump:
            h = r["header"]
            print(hexdump(data, h["header_size"] if h and h["header_size"] <= len(data)
                          else HEADER_MIN))
        else:
            show(path, r)
    if a.json:
        json.dump(out, sys.stdout, indent=2)
        print()
    return rc


if __name__ == "__main__":
    sys.exit(main())
