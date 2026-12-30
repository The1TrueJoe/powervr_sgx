#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
# Cross-check the two USSE2 disassemblers over the golden words: sgx2.xml's
# sgx2-disasm (A) and usse2.def's usse2dis (B). Fails on a mnemonic
# disagreement. Spelling differences that name the same instruction are
# folded: A's fsub is B's fadd with negb, A's ffrc is B's ffract, A's move is
# B's vmov, A's c03 is B's fop03, and a raw no-match / .word is unknown on both sides.
#
#   check-usse2dis.py [--a PATH] [--b PATH] [--defs PATH]

import argparse
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
GOLDEN_USSE2 = os.path.join(ROOT, "mesa/src/sgx/isa/tests/sgx2/usse2.txt")
GOLDEN_FIXED = os.path.join(ROOT, "mesa/src/sgx/compiler/tests/sgx_fixed_golden.h")
DEFAULT_A = os.path.join(ROOT, "build/m544-dis/native/src/sgx/isa/sgx2-disasm")
DEFAULT_B = os.path.join(ROOT, "tools/usse2/usse2dis/usse2dis/target/release/usse2dis")
DEFAULT_DEFS = os.path.join(ROOT, "tools/usse2/usse2dis/usse2.def")

HEX_WORD = re.compile(r"0x([0-9a-fA-F]{8})")


def golden_words():
    """The USSE2 golden words: the usse2.txt quotes and the fixed programs."""
    words = set()
    with open(GOLDEN_USSE2, encoding="utf-8") as f:
        for line in f:
            m = re.search(r";\s*([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})", line)
            if m:
                words.add((m.group(1).lower(), m.group(2).lower()))
    with open(GOLDEN_FIXED, encoding="utf-8") as f:
        text = f.read()
    # Each program is a flat list of 32-bit words; pair them low then high.
    raw = [w.lower() for w in HEX_WORD.findall(text)]
    for i in range(0, len(raw) - 1, 2):
        words.add((raw[i], raw[i + 1]))
    return sorted(words)


def a_mnemonic(text):
    text = text.strip()
    if text.startswith("no match") or text.startswith("unknown"):
        return "unknown"
    if re.fullmatch(r"[0-9a-f]{8}", text):
        return text  # the one fixed word fa440700
    t = re.sub(r"^\((!?p\d+|pn)\)\s+", "", text)
    t = t.split("[", 1)[0].strip()
    if not t:
        return "unknown"
    mn = t.split()[0]
    base = mn.split(".")[0]
    if base == "fsub":
        base = "fadd"
    elif base == "ffrc":
        base = "ffract"
    elif base == "move":
        base = "vmov"
    elif base == "c03":
        base = "fop03"
    return base


def b_mnemonic(text):
    text = text.strip()
    if text.startswith(".word"):
        return "unknown"
    return text.split()[0]


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--a", default=DEFAULT_A, help="sgx2-disasm path")
    ap.add_argument("--b", default=DEFAULT_B, help="usse2dis path")
    ap.add_argument("--defs", default=DEFAULT_DEFS, help="usse2.def path")
    args = ap.parse_args()

    words = golden_words()
    if not words:
        print("no golden words found", file=sys.stderr)
        return 2

    a_input = "".join(f"{lo} {hi}\n" for lo, hi in words)
    b_input = "".join(f"{i} {lo} {hi}\n" for i, (lo, hi) in enumerate(words))

    a_run = subprocess.run([args.a, "-x", "-w"], input=a_input, text=True,
                           capture_output=True)
    b_run = subprocess.run([args.b, "--defs", args.defs], input=b_input,
                           text=True, capture_output=True)
    if b_run.returncode != 0:
        print("usse2dis failed:", b_run.stderr.strip(), file=sys.stderr)
        return 2

    a_lines = [lane_i for lane_i in a_run.stdout.splitlines() if lane_i.strip()]
    b_lines = [lane_i for lane_i in b_run.stdout.splitlines()
               if lane_i.strip() and not lane_i.startswith(";")]
    if len(a_lines) != len(words) or len(b_lines) != len(words):
        print(f"line counts: {len(words)} words, A {len(a_lines)}, B {len(b_lines)}",
              file=sys.stderr)
        return 2

    bad = 0
    for (lo, hi), al, bl in zip(words, a_lines, b_lines):
        # A: "lo hi  text"; B: "idx  lo hi  text" (or ".word lo hi ; class")
        am_re = re.match(r"^[0-9a-f]{8} [0-9a-f]{8}  (.*)$", al)
        bm_re = re.match(r"^\S+\s+[0-9a-f]{8} [0-9a-f]{8}  (.*)$", bl)
        a_text = am_re.group(1) if am_re else al
        b_text = bm_re.group(1) if bm_re else bl
        am, bm = a_mnemonic(a_text), b_mnemonic(b_text)
        if am != bm:
            bad += 1
            print(f"{lo} {hi}: A={am} ({a_text}) B={bm} ({b_text})")
    print(f"{len(words)} golden words, {bad} mnemonic disagreements")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
