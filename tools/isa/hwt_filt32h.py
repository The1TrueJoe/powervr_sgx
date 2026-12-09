"""hwt suite for hwt_open.py: both halves of the 32-bit codes that filter a
16-bit low channel (hwt_filt32: 0x0f, 0x10, 0x15, 0x16), and their signs.

A 2x2 strided texture over the data buffer (pitch 8 dwords), row 0 =
0x00000000, 0xa5a55a5a. LINEAR at s = 0.5 is halfway: unorm16 channels give
0x52d2 (high) and 0x2d2d (low); a signed channel gives something else for
0xa5a5 (negative). `_n` is NEAREST at s = 0.75 (the raw second texel).
"""
from hwt_lib import END
from hwt_filt16 import T3, f32

TESTS = []
BUFS = {}
T0 = 0x00000E00
MAG_LINEAR = 1 << 12


def t1(code):
    return 6 << 29 | code << 24 | 1 << 12 | 1


def sample(code, s, linear, reg):
    return [
        f"limm r4, #{T0 | (MAG_LINEAR if linear else 0):#010x}  [skipinv]",
        f"limm r5, #{t1(code):#010x}  [skipinv]",
        "limm r6, BUF  [skipinv]",
        f"limm r7, #{T3:#010x}  [skipinv]",
        f"limm r8, #{f32(s):#010x}  [skipinv]",
        f"limm r9, #{f32(0.25):#010x}  [skipinv]",
        "limm r0, #0x5a5a5a00  [skipinv]",
        "limm r1, #0x5a5a5a01  [skipinv]",
        "smp.2d r0, r8, r4  [skipinv]",
        "wdf",
        f"mov o0, {reg}  {END}",
    ]


for code in (0x0F, 0x10, 0x11, 0x15, 0x16, 0x07, 0x0B):
    for name, s, lin in (("n", 0.75, False), ("l", 0.5, True)):
        for reg in ("r0", "r1"):
            n = f"c{code:02x}_{name}_{reg}"
            BUFS[n] = [0x00000000, 0xA5A55A5A] + [0] * 14
            TESTS.append((n, sample(code, s, lin, reg), None))
