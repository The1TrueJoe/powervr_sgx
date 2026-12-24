"""docs/GL3.md "GL 3.2": the geometry-shader probes, as sgx_hwt test files, one
test a file (several hang the TA on purpose; the driver's reset recovers, and
sgx_hwt stops at the first failed flush).

    python3 -I tools/isa/hwt_gs.py OUTDIR      # writes OUTDIR/<test>.txt

Run each with `sgx_hwt -o <test>.bgra <test>.txt` under the GPU lock, a
healthy test (`base`) between any two that may hang, and dmesg checked after
each. The log entry docs/log/entries/2026-12-24-0700-geometry-shader-probe.md
has the results. Groups:

- emit_*: a vertex program emitting more than once, f13, n, src0 and imm on
  the two emits (base: the H4 control program, docs/GL3.md);
- vdm_* / doutu_*: the draw's VDM index-list words and the vertex DOUTU words
  (sgx_hwt's vdm and doutu lines);
- adj_*: primitive codes with a position per index (vert lines), so the drawn
  triangles name the indices they took;
- shade_*: which indices run the vertex program (st of each index, dumped).
"""
import os
import sys

HEAD = ["phas.i @p1, #1", "nop [nosched]", "test.and.ne p0, #0, #0 [skipinv nodst=0]",
        "(p0) ld.a.d pa0, pa0, #0 [skipinv rpt=4]", "wdf",
        "limm pa3, #0x3f800000 [skipinv end]", "p1:", "phas.i @p2, #0 [wait=2]"]
OUT = ["mov o0, pa0 [skipinv rcnt rpt=4]"]
E3 = "emit.t3 r0, #0, #0 [end f12 f10]"
E3_GO = "emit.t3 r0, #0, #0 [f12 f10]"  # without end
P2 = ["p2:", "phas.i #0, #0 [wait=7]"]
E1 = "emit.t1 r0, #0, #0 [end f12 f10 f3_20]"
MOVE = ["fmad o0, pa0, c52, c52 [skipinv]"]  # x + 1: the triangle moves right
ZERO_Z = ["limm pa2, #0 [skipinv]"]  # z = 0 (pa2 holds the index)
STORE = ["limm r2, BUF [skipinv]", "ima32 r1, pa2, #16, r2 [skipinv]",
         "limm r3, #0x4834ab00 [skipinv]",
         "st.a.d r1, #0, pa0 [skipinv]", "st.a.d r1, #1, pa1 [skipinv]",
         "st.a.d r1, #2, pa2 [skipinv]", "st.a.d r1, #3, r3 [skipinv]"]
FS = ["limm r0, #0x11223344 [skipinv]", "mov o0, r0 [skipinv end mask=1]"]
PRIM_MASK = "e3ffffff"  # clears draw word 0 b26-28


def vs(*parts):
    return HEAD + [line for p in parts for line in p]


BASE = vs(OUT, [E3], P2, [E1])
T = {}


def t(name, prog, vcount=3, extra=(), dump=0):
    T[name] = [f"test {name}", f"vcount {vcount}", *extra, *("vs " + l for l in prog),
               *([f"dump {dump}"] if dump else []), *FS, "end"]


# emits
t("base", BASE)
t("emit_t3_twice_move2", vs(OUT, [E3_GO], OUT, MOVE, [E3], P2, [E1]))
t("emit_t3_twice_move1", vs(OUT, MOVE, [E3_GO], OUT, [E3], P2, [E1]))
t("emit_t3_same", vs(OUT, [E3_GO], OUT, [E3], P2, [E1]))
t("emit_t3_noend", vs(OUT, [E3_GO, "nop [end]"], P2, [E1]))
t("emit_move", vs(OUT, MOVE, [E3], P2, [E1]))
t("emit_t1_twice", vs(OUT, [E3], P2, ["emit.t1 r0, #0, #0 [f12 f10 f3_20]", E1]))
t("emit_t1_twice_move2", vs(OUT, [E3], P2, ["emit.t1 r0, #0, #0 [f12 f10 f3_20]"], MOVE, [E1]))
t("emit_t1_f13", vs(OUT, [E3], P2, ["emit.t1 r0, #0, #0 [end f12 f10 f13 f3_20]"]))
t("emit_t3_f13", vs(OUT, ["emit.t3 r0, #0, #0 [end f12 f10 f13]"], P2, [E1]))
for n in range(1, 6):
    t(f"emit_t3_n{n}", vs(OUT, [f"emit.t3 r0, #0, #0 [end n={n} f12 f10]"], P2, [E1]))
    t(f"emit_t1_n{n}", vs(OUT, [E3], P2, [f"emit.t1 r0, #0, #0 [end n={n} f12 f10 f3_20]"]))
for k in range(32):
    t(f"emit_t1_src0_b{k}", vs(OUT, [E3], P2, [f"limm r0, #0x{1 << k:x} [skipinv]", E1]))
    t(f"emit_t3_src0_b{k}", vs(OUT, [f"limm r0, #0x{1 << k:x} [skipinv]", E3], P2, [E1]))
for k in range(14):
    t(f"emit_t1_imm_b{k}", vs(OUT, [E3], P2, [f"emit.t1 r0, #0, #0 [end f12 f10 f3_20 imm={1 << k}]"]))
t("emit_d6_0", vs(OUT, [E3_GO, "op0xd6 #0", "nop [end]"], P2, [E1]))

# VDM draw words and the vertex DOUTU
for k in range(3):
    t(f"vdm_w0_b22_{k}", BASE, extra=[f"vdm 0 {k << 22:x} ff3fffff"])
    t(f"vdm_w5_b22_{k}", BASE, extra=[f"vdm 5 {k << 22:x} ff3fffff"])
for b in (24, 25):
    t(f"vdm_w0_bit{b}", BASE, extra=[f"vdm 0 {1 << b:x}"])
for b in (22, 23):
    t(f"doutu_w0_bit{b}", BASE, extra=[f"doutu 0 {1 << b:x}"])
for b in range(32):
    t(f"doutu_w1_bit{b}", BASE, extra=[f"doutu 1 {1 << b:x}"])


# primitive codes with a position per index. Group g of six (y0 = -0.9 + g):
# e0 (-0.9, y0) e1 (0.1, y0) e2 (-0.1, y0) e3 (0.9, y0) e4 (-0.5, y0 + .8)
# e5 (0.5, y0 + .8): the even ones make a left triangle, (3, 4, 5) a middle
# one, every other triple of the list is flat
def pos6(i):
    g, e = divmod(i, 6)
    y0 = -0.9 + g
    return [(-0.9, y0), (0.1, y0), (-0.1, y0), (0.9, y0), (-0.5, y0 + .8), (0.5, y0 + .8)][e]


# columns of four: v0 (bx, -.8) v1 (bx + .5, -.8) v2 (bx, 0) v3 (bx + .5, .8)
def pos4(i):
    k, e = divmod(i % 12, 4)
    bx = -0.95 + 0.65 * k
    return [(bx, -.8), (bx + .5, -.8), (bx, 0.0), (bx + .5, .8)][e]


def verts(pos):
    return [f"vert {x:g} {y:g}" for x, y in map(pos, range(12))]


PVS = vs(ZERO_Z, OUT, [E3], P2, [E1])
for code in range(8):  # draw word 0 b26-28; 5-7 are unseen in any capture
    for vc in (3, 6, 12):
        t(f"adj_code{code}_{vc}", PVS, vc,
          verts(pos6) + ([f"vdm 0 {code << 26:x} {PRIM_MASK}"] if code else []))
for code in (0, 5):
    for vc in (9, 12, 15):
        t(f"adj_col_code{code}_{vc}", PVS, vc,
          verts(pos4) + ([f"vdm 0 {code << 26:x} {PRIM_MASK}"] if code else []))
for code in (0, 3, 4):  # b24 with the triangle codes
    for vc in (3, 6, 12):
        t(f"adj_b24_code{code}_{vc}", PVS, vc,
          verts(pos6) + [f"vdm 0 {code << 26 | 1 << 24:x} {PRIM_MASK}"])
for code in (1, 5):  # under line state (prim 1), b24 or not
    for b24 in (0, 1):
        for vc in (4, 8, 12):
            w0 = code << 26 | b24 << 24
            t(f"adj_lines_code{code}_b24{b24}_{vc}", PVS, vc,
              ["prim 1"] + verts(pos4) + ([f"vdm 0 {w0:x} {PRIM_MASK}"] if w0 != 1 << 26 else []))

# which indices are shaded
for name, extra in (("shade_list", []), ("shade_b24", ["vdm 0 1000000 e3ffffff"]),
                    ("shade_b24_strip", ["vdm 0 d000000 e3ffffff"]),
                    ("shade_code5", ["vdm 0 14000000 e3ffffff"]),
                    ("shade_doutu_w1_bit0", ["doutu 1 1"]),
                    ("shade_lines", ["prim 1"]),
                    ("shade_lines_b24", ["prim 1", "vdm 0 5000000 e3ffffff"]),
                    ("shade_lines_code5", ["prim 1", "vdm 0 14000000 e3ffffff"])):
    t(name, vs(STORE, OUT, [E3], P2, [E1]), 12, extra, dump=52)

if __name__ == "__main__":
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    for name, lines in T.items():
        with open(os.path.join(out, name + ".txt"), "w") as f:
            f.write("\n".join(lines) + "\n")
    print(len(T), "tests")
