"""hwt suite for hwt_open.py: an NPOT 2D mip chain as a volume one slice deep
(TEX.md sections 1 and 14).

A linear (T1 layout 3) NPOT texture sampled through mipmaps locks the 3D
(PIGLIT.md), so no linear chain is known. A volume (layout 1) is cubes of
side min(w, h, d, 16) rounded up to a power of two, so one slice deep it is
plain rows of exactly w texels, and the sampler puts an NPOT volume's next
level w * h * d texels on (hwt_vol5) -- except 5x7x3, whose level 2 came 8
texels after level 1 (2x3x1) instead of 6. Here, layout 1 with T3's depth
field 0 at 2D NPOT sizes:

  l1_<W>x<H>_<d>_l<L>_<x>_<y>  every level L of a W x H chain (NEAREST,
                              nearest mip), its first texels and its last,
                              through smp.2d.lod (d = 2) and smp.3d.lod at
                              r = 0.5 (d = 3): where each level starts, its
                              pitch, and whether a 2D sample reads layout 1.
  wrap<V>_<W>x<H>_<x>         T0 wrap S and T = V (0 repeat, 1 mirror) at
                              s = 1 + (x + 0.5) / W on level 0.
  lin_<W>x<H>_*               LINEAR within level 0 half way between two
                              texels, and the mip filter half way between
                              levels 0 and 1 (lod 0.5).

The heap is the `idx` one (dword i = i), RGBA8888, so a texel names its
index: bytes (i, i >> 8, ...) come back as R, G, .... Nothing here samples
a linear layout with mipmaps.
"""
import struct

from hwt_lib import END

TESTS = []
TEXS = {}

T0 = 0x07FE0000  # nearest, repeat, no mipmaps (hwt_smp's 2D word)
T0M = T0 & ~(1 << 18)  # mipmaps, nearest mip
T3 = 0x00800800  # U8 return; depth field 0: one slice


def f32(x):
    return struct.unpack("<I", struct.pack("<f", x))[0]


def t1(layout, w, h):
    return layout << 29 | 0x0D << 24 | (w - 1) << 12 | (h - 1)


def add(name, t0, t1w, s, t, lod, dim):
    TEXS[name] = "idx"
    coord = [f"limm r8, #{f32(s):#010x}  [skipinv]",
             f"limm r9, #{f32(t):#010x}  [skipinv]",
             f"limm r10, #{f32(0.5):#010x}  [skipinv]"]
    TESTS.append((name, [
        f"limm r4, #{t0:#010x}  [skipinv]",
        f"limm r5, #{t1w:#010x}  [skipinv]",
        "limm r6, TEX  [skipinv]",
        f"limm r7, #{T3:#010x}  [skipinv]",
        *coord,
        f"limm r11, #{f32(lod):#010x}  [skipinv]",
        "limm r0, #0x5a5a5a5a  [skipinv]",
        f"smp.{dim}d.lod r0, r8, r4, r11  [skipinv]",
        "wdf",
        f"mov o0, r0  {END}"], None))


def level(n, lod):
    return max(n >> lod, 1)


SIZES = [(5, 7), (2, 3), (3, 2), (6, 10), (12, 4), (13, 9), (17, 1), (1, 17),
         (31, 33), (63, 29), (100, 30), (255, 3)]

for w, h in SIZES:
    for dim in (2, 3):
        lod = 0
        while True:
            lw, lh = level(w, lod), level(h, lod)
            pts = [(0, 0), (1 % lw, 0), (0, 1 % lh), (lw - 1, lh - 1)]
            for x, y in dict.fromkeys(pts):
                add(f"l1_{w}x{h}_{dim}_l{lod}_{x}_{y}", T0M, t1(1, w, h),
                    (x + 0.5) / lw, (y + 0.5) / lh, float(lod), dim)
            if lw == 1 and lh == 1:
                break
            lod += 1

# wrap: repeat and mirror one period on, level 0
for v in (0, 1):
    for w, h in ((5, 7), (63, 29)):
        for x in (0, 1, w - 1):
            add(f"wrap{v}_{w}x{h}_{x}", T0M | v << 6 | v << 3, t1(1, w, h),
                1 + (x + 0.5) / w, 1 + 0.5 / h, 0.0, 2)

# filters: LINEAR half way between texels 1 and 2 of row 0; LINEAR_MIPMAP
# at lod 0.5 on texel 0's centre
TL = T0M | 1 << 12 | 1 << 10
for w, h in ((5, 7), (63, 29)):
    add(f"lin_{w}x{h}_s", TL, t1(1, w, h), 2.0 / w, 0.5 / h, 0.0, 2)
    add(f"lin_{w}x{h}_t", TL, t1(1, w, h), 0.5 / w, 2.0 / h, 0.0, 2)
    add(f"lin_{w}x{h}_mip", TL | 1 << 9, t1(1, w, h), 0.5 / w, 0.5 / h, 0.5, 2)
