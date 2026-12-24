#!/usr/bin/env python3
# Copyright © 2026 Andrew Haines
# SPDX-License-Identifier: MIT
"""Blind check of the USSE2 encoder (mesa/src/sgx/isa/sgx2.xml) on a list of
instruction words: each word is disassembled with sgx2-disasm, the text is
assembled again with sgx2-asm, and the word must come back exactly.

    python3 -I tools/isa/blind2.py [-t DIR] WORDS

WORDS has one instruction per line, "<lo> <hi>" in hex (the low word first,
as sgx2-asm and sgx2-disasm -w write them; anything after the two words is
ignored, and blank and '#' lines are skipped). -t DIR is where sgx2-asm and
sgx2-disasm are (`sh ukernel/sgx-asm.sh DIR` builds them); SGX2_ASM and
SGX2_DISASM name them otherwise.

A word of a class sgx2.xml describes is exact when it decodes to one of its
forms and the text assembles to the same 64 bits; it is inexact otherwise
(no form matches, the text is refused, or it assembles to other bits). A
word of a class sgx2.xml doesn't describe prints as "unknown <lo>, <hi>" and
is only counted. The output is a summary per class, then every inexact word
once (with how often it occurs, the text, and the bits that differ). The exit
status is 1 if a word is inexact.
"""
import argparse
import collections
import os
import re
import subprocess
import sys

# the classes sgx2.xml has forms for; the others (0x02, 0x04, 0x0e, 0x13,
# 0x16, 0x17, 0x1b) decode as "unknown"
DESCRIBED = {0x00, 0x01, 0x03, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c,
             0x0d, 0x0f, 0x10, 0x11, 0x12, 0x14, 0x15, 0x18, 0x19, 0x1a, 0x1c,
             0x1d, 0x1e, 0x1f}
# an instruction is two 32-bit words, low first; the class is h27-31
WORD_BITS = 32
WORD_MASK = (1 << WORD_BITS) - 1
INSTR_BITS = 2 * WORD_BITS
CLASS_SHIFT = WORD_BITS + 27
# what sgx2_disasm_one() counts as a word no form matched
DECODE_ERRORS = ("no match", "unexpected bits", "dontcare")


def tool(d, name, env):
    if d:
        return os.path.join(d, name)
    if os.environ.get(env):
        return os.environ[env]
    sys.exit(f"blind2.py: give -t DIR or set {env} "
             "(sh ukernel/sgx-asm.sh DIR builds sgx2-asm and sgx2-disasm)")


def read_words(path):
    words = []
    with open(path, encoding="utf-8") as f:
        for n, line in enumerate(f, 1):
            p = line.split()
            if not p or p[0].startswith("#"):
                continue
            try:
                lo, hi = int(p[0], 16), int(p[1], 16)
            except (IndexError, ValueError):
                sys.exit(f"{path}:{n}: not two hex words: {line.strip()}")
            if lo >> WORD_BITS or hi >> WORD_BITS:
                sys.exit(f"{path}:{n}: a word is wider than 32 bits")
            words.append(hi << WORD_BITS | lo)
    return words


def bit_names(diff):
    return " ".join(("l%d" % b) if b < WORD_BITS else ("h%d" % (b - WORD_BITS))
                    for b in range(INSTR_BITS) if diff >> b & 1)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("-t", dest="tools", help="directory of sgx2-asm and sgx2-disasm")
    ap.add_argument("words", help='file of "<lo> <hi>" lines')
    a = ap.parse_args()
    asm = tool(a.tools, "sgx2-asm", "SGX2_ASM")
    dis = tool(a.tools, "sgx2-disasm", "SGX2_DISASM")

    words = read_words(a.words)
    count = collections.Counter(words)
    distinct = list(count)

    hexes = "".join("%08x %08x\n" % (w & WORD_MASK, w >> WORD_BITS) for w in distinct)
    r = subprocess.run([dis, "-x"], input=hexes, capture_output=True, text=True)
    texts = r.stdout.splitlines()
    if len(texts) != len(distinct):
        sys.exit(f"sgx2-disasm gave {len(texts)} lines for {len(distinct)} words: "
                 f"{r.stderr.strip()}")

    # assemble every text in one run; sgx2-asm writes nothing for a line it
    # refuses and names it on stderr as "<stdin>:<line>: <text>: <why>"
    r = subprocess.run([asm], input="".join(t + "\n" for t in texts),
                       capture_output=True, text=True)
    refused = {}
    for line in r.stderr.splitlines():
        m = re.match(r"<stdin>:(\d+): (.*)$", line)
        if m:
            refused[int(m.group(1)) - 1] = m.group(2)
    out = iter(r.stdout.splitlines())

    tally = collections.defaultdict(lambda: [0, 0, 0])  # exact, inexact, unknown
    bad = []
    for i, (w, text) in enumerate(zip(distinct, texts)):
        cls = w >> CLASS_SHIFT
        back = None
        if i not in refused:
            lo, hi = next(out).split()
            back = int(hi, 16) << WORD_BITS | int(lo, 16)
        decoded = not any(e in text for e in DECODE_ERRORS)
        unknown = text.startswith("unknown ")
        if cls not in DESCRIBED and unknown and back == w:
            tally[cls][2] += count[w]
            continue
        if decoded and not unknown and back == w:
            tally[cls][0] += count[w]
            continue
        tally[cls][1] += count[w]
        if not decoded:
            why = "no form matches"
        elif unknown:
            why = "decodes as unknown"
        elif back is None:
            why = "refused: " + refused[i].rsplit(": ", 1)[-1]
        else:
            why = "assembles to %08x %08x, bits %s differ" % (
                back & WORD_MASK, back >> WORD_BITS, bit_names(back ^ w))
        bad.append((w, text, why))

    n = len(words)
    exact = sum(t[0] for t in tally.values())
    inexact = sum(t[1] for t in tally.values())
    unk = sum(t[2] for t in tally.values())
    print(f"{n} words ({len(distinct)} distinct): {exact} exact, {inexact} inexact, "
          f"{unk} of classes sgx2.xml doesn't describe")
    print("class  exact  inexact  undescribed")
    for cls in sorted(tally):
        e, b, u = tally[cls]
        print(f"0x{cls:02x}  {e:6}  {b:7}  {u:11}")
    if bad:
        print(f"\n{len(bad)} distinct inexact words:")
        for w, text, why in sorted(bad, key=lambda b: (b[0] >> CLASS_SHIFT, b[0])):
            print(f"{w & WORD_MASK:08x} {w >> WORD_BITS:08x}  x{count[w]:<4} class 0x{w >> CLASS_SHIFT:02x}  "
                  f"{why}\n    {text}")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
