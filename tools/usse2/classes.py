# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
"""Survey a usse2c corpus: every program's words, grouped by the hardware
class (h27-31), each word run through the SGX545 (USSE1) disassembler built
from mesa/src/sgx/isa (sh ukernel/sgx-asm.sh DIR). A class whose every word
decodes with no unexplained bit, and whose operands make sense for the
shader, is a candidate for sharing the SGX545 layout; docs/porting/cores/
usse2-isa.md says which ones do and on what evidence.

  SGX_DISASM=DIR/sgx-disasm python3 -I classes.py CORPUS [-c CLASS] [-n]

  -c CLASS   list the class's distinct words with their decode and the first
             program that has them (CLASS in hex, e.g. 1f)
  -n         list only the words the USSE1 decoder rejects

Reads the NAME.txt files usse2c writes (main and sec sections)."""

import collections
import os
import subprocess
import sys


def load(root):
    progs = {}
    for d in sorted(os.listdir(root)):
        p = os.path.join(root, d)
        if not os.path.isdir(p):
            continue
        for f in sorted(os.listdir(p)):
            if not f.endswith(".txt"):
                continue
            sect = None
            for line in open(os.path.join(p, f)):
                t = line.split()
                if not t:
                    continue
                if t[0] in ("main", "sec") and len(t) == 2:
                    sect = t[0]
                    progs[(d, f[:-4], sect)] = []
                elif sect and len(t) == 3 and len(t[1]) == 8 and t[0].isdigit():
                    progs[(d, f[:-4], sect)].append((int(t[1], 16), int(t[2], 16)))
                else:
                    sect = None
    return progs


def disasm(words):
    exe = os.environ.get("SGX_DISASM", "sgx-disasm")
    inp = "".join(f"{lo:08x} {hi:08x}\n" for lo, hi in words)
    out = subprocess.run([exe, "-x", "-w"], input=inp, capture_output=True,
                         text=True).stdout.splitlines()
    return {(int(l[:8], 16), int(l[9:17], 16)): l[19:] for l in out}


def mnemonic(text):
    t = text.split()
    if t and t[0].startswith("("):
        t = t[1:]
    return t[0].split(".")[0] if t else "?"


def main():
    args = sys.argv[1:]
    if not args:
        print(__doc__)
        return 2
    root = args[0]
    cls = int(args[args.index("-c") + 1], 16) if "-c" in args else None
    only_bad = "-n" in args
    progs = load(root)
    occ = collections.defaultdict(list)
    for key, words in progs.items():
        for i, w in enumerate(words):
            occ[w].append((key, i, len(words)))
    dis = disasm(sorted(occ))
    if cls is None and not only_bad:
        print(f"{len(progs)} programs, {sum(len(v) for v in progs.values())} words, "
              f"{len(occ)} distinct")
        stats = collections.defaultdict(lambda: [0, 0, 0, collections.Counter()])
        for w, o in occ.items():
            s = stats[w[1] >> 27]
            text = dis.get(w, "no match")
            if text.startswith("no match"):
                s[1] += 1
            else:
                s[0] += 1
                s[3][mnemonic(text)] += 1
            s[2] += len(o)
        print("class  distinct  usse1-decodes  uses  usse1 names")
        for c in sorted(stats):
            a, b, n, names = stats[c]
            print(f"0x{c:02x}   {a + b:8d}  {a:13d}  {n:4d}  "
                  + " ".join(f"{k}:{v}" for k, v in names.most_common(6)))
        return 0
    for w in sorted(occ, key=lambda w: (w[1] >> 27, w[1], w[0])):
        text = dis.get(w, "no match")
        if cls is not None and w[1] >> 27 != cls:
            continue
        if only_bad and not text.startswith("no match"):
            continue
        (d, name, sect), i, n = occ[w][0]
        print(f"{w[0]:08x} {w[1]:08x}  {len(occ[w]):3d}x  {text:58s} {d}/{name}.{sect}[{i}/{n}]")
    return 0


if __name__ == "__main__":
    sys.exit(main())
