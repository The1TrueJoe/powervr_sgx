#!/usr/bin/env python3
# Copyright 2026 Joseph Telaak
# SPDX-License-Identifier: MIT
"""Fail if an x86 library moves the stack pointer down more than one page
in a single step: built with -fstack-clash-protection, a frame bigger than
a page is reserved a page at a time, each page probed, so an overflow faults
at the guard page instead of landing below it.

    stack_probes.py LIB...   (runs objdump -d on each)
"""
import re
import subprocess
import sys

PAGE = 0x1000
FUNC = re.compile(r"^[0-9a-f]+ <(.+)>:$")
SUB = re.compile(r"\bsub[lq]?\s+\$0x([0-9a-f]+),\s*%[re]sp\b")

bad = 0
for lib in sys.argv[1:]:
    out = subprocess.run(["objdump", "-d", "--no-show-raw-insn", lib],
                         check=True, capture_output=True, text=True).stdout
    func = "?"
    for line in out.splitlines():
        m = FUNC.match(line)
        if m:
            func = m.group(1)
            continue
        m = SUB.search(line)
        # sub $-128 is how gcc adds 128 in a byte: a top bit set is negative
        if m and PAGE < int(m.group(1), 16) < 0x80000000:
            print(f"{lib}: {func}: {line.strip()}")
            bad += 1
print(f"stack_probes: {bad} unprobed frame(s) over {PAGE} bytes")
sys.exit(1 if bad else 0)
