"""hwt suite for hwt_open.py: do any 32-bit format codes filter two 16-bit
channels? (hwt_filt16 found 0x07-0x0a filter as unorm16 and 0x0b as F16.)

The "idx" heap (dword i = i) as a 2x2 strided texture, pitch 256 dwords: the
two texels in column 0 are 0x000 and 0x100. LINEAR at t = 0.5 (halfway down)
gives 0x0080 for a 16-bit low channel, and 0x0000 or 0x0100 for 8-bit bytes
(the carry is lost). `c<code>_n` is NEAREST at t = 0.75 (0x100).
"""
from hwt_lib import END
from hwt_filt16 import T3, f32

TESTS = []
TEXS = {}
T0 = 31 << 17 | 7 << 9  # strided, pitch - 1 = 255, nearest, repeat
MAG_LINEAR = 1 << 12


def t1(code):
    return 6 << 29 | code << 24 | 1 << 12 | 1


def sample(code, t, linear):
    return [
        f"limm r4, #{T0 | (MAG_LINEAR if linear else 0):#010x}  [skipinv]",
        f"limm r5, #{t1(code):#010x}  [skipinv]",
        "limm r6, TEX  [skipinv]",
        f"limm r7, #{T3:#010x}  [skipinv]",
        f"limm r8, #{f32(0.25):#010x}  [skipinv]",
        f"limm r9, #{f32(t):#010x}  [skipinv]",
        "limm r0, #0x5a5a5a00  [skipinv]",
        "smp.2d r0, r8, r4  [skipinv]",
        "wdf",
        f"mov o0, r0  {END}",
    ]


for code in (0x0C, 0x0D, 0x0F, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x1E, 0x1F, 0x07):
    for name, t, lin in (("n", 0.75, False), ("l", 0.5, True)):
        n = f"c{code:02x}_{name}"
        TEXS[n] = "idx"
        TESTS.append((n, sample(code, t, lin), None))
