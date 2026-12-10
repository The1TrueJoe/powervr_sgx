"""hwt suite for hwt_open.py: does the TPU filter the 16-bit format codes?

GL3.md H2 found codes 0x07-0x0b return 16 bits raw with NEAREST. This samples
each with LINEAR between two texels, to see whether any is a filterable 16-bit
channel (unorm16 or F16). One would let sRGB textures be stored decoded, a
plane a channel, and filtered by the TPU (TEX.md "Gaps").

A 2x2 strided texture (T1 layout 6, pitch field 7) over the "pat" heap
(dword i = 0x5a5a0000 | i): as 16-bit texels, row 0 starts 0x0000, 0x5a5a.
t = 0.25 is row 0's centre, so only s mixes.

- `c<code>_n0`: NEAREST at s = 0.25 (texel 0)
- `c<code>_n1`: NEAREST at s = 0.75 (texel 1)
- `c<code>_l`: LINEAR at s = 0.5, halfway: unorm16 gives ~0x2d2d, F16 ~0x5659
  (half of 203.25), a raw or unfiltered code one of the two texels.

Controls: 0x0d (RGBA8) and 0x1a (L8), which TEX.md §1 shows filtered.
"""
from hwt_lib import END

TESTS = []
TEXS = {}

T0 = 0x00000E00  # strided pitch field 7, nearest, repeat
MAG_LINEAR = 1 << 12
T3 = 0x00800800  # the plain sample's T3


def t1(code):
    """layout 6 strided, the format, 2x2"""
    return 6 << 29 | code << 24 | 1 << 12 | 1


def f32(x):
    import struct
    return struct.unpack("<I", struct.pack("<f", x))[0]


def sample(code, s, linear):
    return [
        f"limm r4, #{T0 | (MAG_LINEAR if linear else 0):#010x}  [skipinv]",
        f"limm r5, #{t1(code):#010x}  [skipinv]",
        "limm r6, TEX  [skipinv]",
        f"limm r7, #{T3:#010x}  [skipinv]",
        f"limm r8, #{f32(s):#010x}  [skipinv]",
        f"limm r9, #{f32(0.25):#010x}  [skipinv]",
        "limm r0, #0x5a5a5a00  [skipinv]",
        "smp.2d r0, r8, r4  [skipinv]",
        "wdf",
        f"mov o0, r0  {END}",
    ]


for code in (0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0D, 0x1A):
    for name, s, lin in (("n0", 0.25, False), ("n1", 0.75, False), ("l", 0.5, True)):
        n = f"c{code:02x}_{name}"
        TEXS[n] = "pat"
        TESTS.append((n, sample(code, s, lin), None))
