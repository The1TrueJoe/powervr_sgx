# SPDX-License-Identifier: MIT
# Copyright © 2026 Andrew Haines
"""Edge-value results of the native-integer shortcuts on USSE2 (the SGX544),
compiled with sgxc -2 -G 300 and run through usse_sim.py.

    python3 -I tools/usc/int_edge_check.py SGXC SGX2_DISASM OUTDIR

Each shader takes ivec4 attributes a and b, computes one scalar integer
expression on a.x / b.x and writes the raw 32-bit result to o0 through
intBitsToFloat (the vertex output keeps the integer bits).  The values are
0, 1, -1, INT_MIN, INT_MAX and a spread of negative and positive powers of
two and small constants.

GLSL ES 3.00 integer division truncates toward zero; % with a negative
operand is undefined, so the signed modulo-by-power-of-two check uses the
floored mask the NIR imod/umod rule produces (e.g. -1 % 16 = 15).  NIR's
irem keeps the dividend's sign and is checked by the compiler's
sgx2_compiler_test (int_irem16_sign_adjust).
"""
import argparse
import os
import subprocess
import sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import usse_sim as U

ap = argparse.ArgumentParser()
ap.add_argument("sgxc")
ap.add_argument("disasm")
ap.add_argument("out")
args = ap.parse_args()
SGXC, DIS, W = args.sgxc, args.disasm, args.out
os.makedirs(W, exist_ok=True)

M = 0xffffffff
def s(v):
    v &= M
    return v - (1 << 32) if v >> 31 else v
def tdiv(a, b):
    q = abs(a) // abs(b)
    return q if (a < 0) == (b < 0) else -q

EDGE = [0, 1, M, 0x80000000, 0x7fffffff,
        2, M - 1, 3, M - 2, 4, M - 3, 7, M - 6, 8, M - 7,
        15, M - 15, 16, M - 16, 0xffff, 0x10000, 0x80000001, 0x7ffffffe]
# keep the list unique without reordering
EDGE = list(dict.fromkeys(EDGE))
EDGE_PAIRS = [v for v in EDGE if v != 0]

# name: (result type, expression, expected fn of the unsigned input word,
#        values to try; None means all EDGE, or list of (a, b) pairs)
OPS = {
    "mul2": ("int", "xi * 2", lambda a, b: s(a) * 2),
    "mul8": ("int", "xi * 8", lambda a, b: s(a) * 8),
    "div4": ("int", "xi / 4", lambda a, b: tdiv(s(a), 4)),
    "udiv4": ("uint", "xu / 4u", lambda a, b: (a & M) // 4),
    "mod16": ("int", "xi % 16", lambda a, b: s(a) & 15),
    "umod16": ("uint", "xu % 16u", lambda a, b: (a & M) & 15),
    "div3": ("int", "xi / 3", lambda a, b: tdiv(s(a), 3)),
    "udiv3": ("uint", "xu / 3u", lambda a, b: (a & M) // 3),
    "div10": ("int", "xi / 10", lambda a, b: tdiv(s(a), 10)),
    "udiv10": ("uint", "xu / 10u", lambda a, b: (a & M) // 10),
    "umod7": ("uint", "xu % 7u", lambda a, b: (a & M) % 7),
    "divneg4": ("int", "xi / -4", lambda a, b: tdiv(s(a), -4)),
    "sign": ("int", "sign(xi)", lambda a, b: (s(a) > 0) - (s(a) < 0)),
}
# signed % is undefined for negative operands in GLSL: test its defined range
OPS["mod7"] = ("int", "xi % 7", lambda a, b: s(a) % 7)
MOD7_VALUES = [v for v in EDGE if s(v) >= 0]

PAIR_OPS = {
    "div": ("int", "xi / yi", lambda a, b: tdiv(s(a), s(b))),
    "udiv": ("uint", "xu / yu", lambda a, b: (a & M) // (b & M)),
    "umod": ("uint", "xu % yu", lambda a, b: (a & M) % (b & M)),
}

def compile_op(name, rty, expr):
    base = os.path.join(W, name)
    vs = f"""#version 300 es
precision highp int;
precision highp float;
in ivec4 a;
in ivec4 b;
void main() {{
   int xi = a.x;
   int yi = b.x;
   uint xu = uint(a.x);
   uint yu = uint(b.x);
   {"int r = " + expr if rty == "int" else "uint ru = " + expr + "; int r = int(ru);"};
   gl_Position = vec4(intBitsToFloat(r), 0.0, 0.0, 1.0);
}}
"""
    fs = """#version 300 es
precision highp float;
out vec4 c;
void main() { c = vec4(0.0); }
"""
    open(base + ".vert", "w").write(vs)
    open(base + ".frag", "w").write(fs)
    p = subprocess.run([SGXC, "-2", "-D", "-G", "300", "-o", base,
                        base + ".vert", base + ".frag"],
                       capture_output=True, text=True)
    if p.returncode:
        return None, p.stdout + p.stderr
    return U.disasm(base + ".vert.code", DIS), ""

def run_one(lines, av, bv=0):
    regs = {("pa", k): av & M for k in range(4)}
    regs.update({("pa", 4 + k): bv & M for k in range(4)})
    sim = U.Sim(regs)
    sim.run(lines)
    got = sim.r.get(("o", 0))
    return None if got is None else got & M

bad = 0
for name, (rty, expr, fn) in OPS.items():
    lines, err = compile_op(name, rty, expr)
    if lines is None:
        print(f"{name}: COMPILE FAIL\n{err}")
        bad += 1
        continue
    vals = MOD7_VALUES if name == "mod7" else EDGE
    errs = 0
    for a in vals:
        got = run_one(lines, a)
        want = fn(a, 0) & M
        if got != want:
            if errs < 3:
                print(f"{name}: a={a:#x} want {want:#x} got {None if got is None else hex(got)}")
            errs += 1
    print(f"{name:8} {len(vals):2} values  {'ok' if not errs else str(errs) + ' wrong'}")
    bad += bool(errs)

for name, (rty, expr, fn) in PAIR_OPS.items():
    lines, err = compile_op(name, rty, expr)
    if lines is None:
        print(f"{name}: COMPILE FAIL\n{err}")
        bad += 1
        continue
    errs = 0
    n = 0
    for a in EDGE:
        for b in EDGE_PAIRS:
            if s(a) == -0x80000000 and s(b) == -1:
                continue
            n += 1
            got = run_one(lines, a, b)
            want = fn(a, b) & M
            if got != want:
                if errs < 3:
                    print(f"{name}: a={a:#x} b={b:#x} want {want:#x} got {None if got is None else hex(got)}")
                errs += 1
    print(f"{name:8} {n:4} pairs   {'ok' if not errs else str(errs) + ' wrong'}")
    bad += bool(errs)

sys.exit(1 if bad else 0)
