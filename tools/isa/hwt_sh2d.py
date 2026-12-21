"""sh2d: smp.2d.pcf reference-vs-texel probe (Clover Trail SGX545).

Hardware, not compiler: a 16x16 depth texture stored as the DDK stores it
(TEX.md 15: F32 texels, T0 00060e00, T1 d200f00f, T3 00800800), sampled with
an F32 coordinate at the centre and a reference swept to +/- 1 ulp of the
stored texel, with every compare function in T3 b29-31.  o0 is the compare
result's raw F32 word.  Controls: a plain smp (must read the texel), NEVER
and ALWAYS (must read 0 and 1), plus references far below/above.
"""
import struct

from hwt_lib import END

TESTS = []
TEXS = {}

T0 = 0x00060E00
T1 = 0xD200F00F
T3_BASE = 0x00800800
TEXEL = 0x3F000000  # 0.5
D16 = 0x37800080  # 1/65535, as depth16 is uploaded (TEX.md 15)


def f32(x):
    return struct.unpack("<I", struct.pack("<f", x))[0]


def bits(x):
    return x if isinstance(x, int) else f32(x)


FUNC = {"never": 0, "greater": 1, "equal": 2, "gequal": 3,
        "less": 4, "lequal": 5, "notequal": 6, "always": 7}


def test(name, ref, func, texel=TEXEL, plain=False):
    TEXS[name] = texel
    t3 = T3_BASE | (FUNC[func] << 29)
    lines = [
        f"limm r4, #{T0:#010x}  [skipinv]",
        f"limm r5, #{T1:#010x}  [skipinv]",
        "limm r6, TEX  [skipinv]",
        f"limm r7, #{t3:#010x}  [skipinv]",
        f"limm r8, #{f32(0.5):#010x}  [skipinv]",
        f"limm r9, #{f32(0.5):#010x}  [skipinv]",
    ]
    if not plain:
        lines.append(f"limm r10, #{bits(ref):#010x}  [skipinv]")
    lines += [
        "limm r0, #0x5a5a5a00  [skipinv]",
        "limm r1, #0x5a5a5a01  [skipinv]",
        "smp.2d r0, r8, r4  [skipinv]" if plain else
        "smp.2d.pcf r0, r8, r4  [skipinv]",
        "wdf",
        f"mov o0, r0  {END}",
    ]
    TESTS.append((name, lines, None))


# controls: the texel is where the words say, the compare gates are honest
test("ctl_plain_texel", 0, "never", plain=True)
test("ctl_plain_d16", 0, "never", texel=D16, plain=True)
test("ctl_never", 0.25, "never")
test("ctl_always", 0.25, "always")
test("ctl_equal_far", 0.25, "equal")
test("ctl_lequal_below", 0.25, "lequal")
test("ctl_lequal_above", 0.75, "lequal")

# reference exactly at the texel, one ULP below and one above, and far away
REFS = [("m1", 0x3EFFFFFF), ("hi", TEXEL), ("p1", 0x3F000001),
        ("farlo", 0x3E800000), ("farhi", 0x3F400000)]
for func in ("equal", "notequal", "less", "lequal", "greater", "gequal"):
    for tag, ref in REFS:
        test(f"t_{func}_{tag}", ref, func)

# the same boundary with the texel depth16 uploads actually use
DREFS = [("m1", D16 - 1), ("hi", D16), ("p1", D16 + 1)]
for func in ("equal", "notequal", "less", "lequal", "greater", "gequal"):
    for tag, ref in DREFS:
        test(f"d16_{func}_{tag}", ref, func, texel=D16)
