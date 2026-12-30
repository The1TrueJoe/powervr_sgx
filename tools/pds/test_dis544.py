# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
"""dis.py --sgx544 against the hardware's words (docs/porting/cores/sgx544-a31.md,
"The emit's control word", "Event programs with several data rows", "A DOUTD
in an emitted program", "Round 3"), and the SGX545 decoding left as it was.

    python3 tools/pds/test_dis544.py
"""
import os
import subprocess
import sys

DIS = os.path.join(os.path.dirname(os.path.abspath(__file__)), "dis.py")

SGX544 = {
    "07000185": "doutu ds0[0], ds0[1] [b5-7=4]",           # DOUTU word 0 from w0, word 1 w1
    "07000985": "doutu ds1[0], ds0[1] [b5-7=4]",           # b10-11 = 2: w2; b8-9 = 1: w1
    "07001985": "doutu ds1[2], ds0[1] [b5-7=4]",           # src2 row 1: w6
    "07040185": "doutu ds0[2], ds0[3] [b5-7=4]",           # src1 row 1: w4
    "07040985": "doutu ds1[0], ds0[3] [b5-7=4]",           # src2.lo with src1 row 1: w2, w5
    "07003185": "doutu ds0[0], ds0[1] [r2=3] [b5-7=4]",    # src2 row 3 unread: w0
    "07140185": "doutu ds0[0xa], ds0[0xb] [b5-7=4]",       # src1 row 5: worker 20
    "07145985": "doutu ds1[0xa], ds0[0xb] [b5-7=4]",       # src2 row 5: worker 22
    "07000585": "doutu ds0[1], ds0[1] [b5-7=4]",           # round 3: W1
    "07000d85": "doutu ds1[1], ds0[1] [b5-7=4]",           # round 3: W3
    "07001d85": "doutu ds1[3], ds0[1] [b5-7=4]",           # round 3: W7
    "07040585": "doutu ds0[3], ds0[3] [b5-7=4]",           # round 3: W5
    "07000145": "doutu ds0[0], ds0[1] [b5-7=2]",           # a low byte of 0x45 runs as 0x85
    "07000183": "doutd ds0[0], ds0[1] [b5-7=4]",           # the DOUTD's address and control
    "07802406": "douta in1, in0 [r2=2]",                   # value b10-11, control b8-9
    "87800000": "tst in0",                                 # S1 0x80 reads in0
    "87380000": "tst ds0[0x1c]",                           # S1 0x38: DS0 word 28
    "87390000": "tst ds0[0x1c].hi",                        # S1 0x39: its other half
    "90000004": "(p0) bra #4",
    "90800004": "(!p0) bra #4",                            # b23 inverts
    "c7000084": "or in4, ds0[0], ds1[0]",                  # the destination is b0-8
    "c7000010": "or ds0[0x10], ds0[0], ds1[0]",            # it counts DS0 words
    "af000000": "halt",
}
SGX545 = {
    "07000185": "doutu ds0[0], ds0[0], ds1[1], ds0[0]",
    "87000000": "tst ds0[0]",
    "90000006": "(p0) bra #6",
}


def run(words, *flags):
    out = subprocess.run([sys.executable, DIS, *flags, "--words", *words], capture_output=True,
                         text=True, check=True).stdout.splitlines()
    return [line.split(": ", 1)[1].split("  ", 1)[1] for line in out]


def main():
    fails = 0
    for table, flags in ((SGX544, ("--sgx544",)), (SGX545, ())):
        got = run(list(table), *flags)
        for (w, want), text in zip(table.items(), got):
            ok = text == want
            fails += not ok
            print(f"  {' '.join(flags) or 'sgx545'} {w}: {text}  {'OK' if ok else 'FAIL (want ' + want + ')'}")
    print("all OK" if not fails else f"{fails} FAILED")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
