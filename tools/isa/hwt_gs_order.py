"""docs/GL3.md "Geometry shaders on the GPU": does a draw see the stores of
the draw before it in the same TA kick? As sgx_hwt test files.

    python3 -I tools/isa/hwt_gs_order.py OUTDIR   # writes OUTDIR/<test>.txt

The first draw (vs) stores each vertex's (x, y, index) at BUF + 12 * index,
what a geometry pass does with its slots. The second (vs2) reads them back:
- ld_*: its program loads them with ld.a.d (a pass-through that loads);
- fetch_*: its PDS DMA fetches them as its vertices (sgx_hwt's fetch2: the
  pass-through draw of the slots).
Either way it stores what it got at BUF + 16 * (256 + index) + 4, which
`dump` prints. Before the run the slots hold (-2, -2, index): a stale read shows
as c0000000 c0000000. slow_* puts 40 ALU instructions before the first
draw's stores. Run each test as it is (one TA kick), with `-f 0` (the
second draw a frame of its own, submitted after the first) and with
`-f 2000` (the first frame waited for). `-t 1` does nothing on powervr_sgx,
which has no TA-only kick. vcount 192 is 64 triangles, a 8x8 grid. Only
r0-r3: an instance's r4 and up are another instance's in sgx_hwt.
"""
import os
import sys

HEAD = ["phas.i @p1, #1", "nop [nosched]", "test.and.ne p0, #0, #0 [skipinv nodst=0]",
        "(p0) ld.a.d pa0, pa0, #0 [skipinv rpt=4]", "wdf",
        "limm pa3, #0x3f800000 [skipinv end]", "p1:", "phas.i @p2, #0 [wait=2]"]
OUT = ["mov o0, pa0 [skipinv rcnt rpt=4]"]
E3 = ["emit.t3 r0, #0, #0 [end f12 f10]"]
P2 = ["p2:", "phas.i #0, #0 [wait=7]"]
E1 = ["emit.t1 r0, #0, #0 [end f12 f10 f3_20]"]
# r1 = BUF + 12 * index - 4: st/ld #i reach r1 + 4 * (i + 1), the PDS
# fetch reads from the vertex's address itself
SLOT = ["limm r2, BUF [skipinv]", "ima32 r3, pa2, #12, r2 [skipinv]",
        "ima32 r1, r3, #1, -#4 [skipinv]"]
PUT = SLOT + ["st.a.d r1, #0, pa0 [skipinv]", "st.a.d r1, #1, pa1 [skipinv]",
              "st.a.d r1, #2, pa2 [skipinv]"]
SLOW = ["fmad r1, pa0, c52, c52 [skipinv]"] * 40
GET = SLOT + ["ld.a.d pa0, r1, #0 [skipinv]", "ld.a.d pa1, r1, #1 [skipinv]", "wdf"]
# what it got, at BUF + 16 * (256 + index)
SEEN = ["limm r2, BUF [skipinv]", "limm r3, #256 [skipinv]", "ima32 r1, pa2, #1, r3 [skipinv]",
        "ima32 r1, r1, #16, r2 [skipinv]", "st.a.d r1, #0, pa0 [skipinv]",
        "st.a.d r1, #1, pa1 [skipinv]", "st.a.d r1, #2, pa2 [skipinv]"]
FS = ["limm r0, #0x11223344 [skipinv]", "mov o0, r0 [skipinv end mask=1]"]


def grid(i):
    k, c = divmod(i, 3)
    x0, y0 = -0.95 + 0.24 * (k % 8), -0.95 + 0.24 * (k // 8)
    return [(x0, y0), (x0 + 0.2, y0), (x0 + 0.1, y0 + 0.2)][c]


def f32(v):
    import struct
    return struct.unpack("<I", struct.pack("<f", v))[0]


T = {}


def t(name, n, prod, cons, fetch):
    stale = []
    for i in range(n):
        stale += [f32(-2.0), f32(-2.0), i]
    bufl = [f"buf {' '.join(f'{w:08x}' for w in stale[j:j + 24])}" for j in range(0, len(stale), 24)]
    T[name] = ([f"test {name}", f"vcount {n}"] + [f"vert {x:g} {y:g}" for x, y in map(grid, range(n))]
               + bufl + ["vs " + l for l in HEAD + prod + OUT + E3 + P2 + E1]
               + ["vs2 " + l for l in HEAD + cons + OUT + E3 + P2 + E1]
               + (["fetch2"] if fetch else []) + [f"dump {(256 + n) * 4 + 4}"] + FS + ["end"])


for n in (3, 48, 192):
    t(f"ld_{n}", n, PUT, GET + SEEN, False)
    t(f"fetch_{n}", n, PUT, SEEN, True)
t("ld_slow_192", 192, SLOW + PUT, GET + SEEN, False)
t("fetch_slow_192", 192, SLOW + PUT, SEEN, True)

if __name__ == "__main__":
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    for name, lines in T.items():
        with open(os.path.join(out, name + ".txt"), "w") as fh:
            fh.write("\n".join(lines) + "\n")
    print(len(T), "tests")
