"""hwt suite for hwt_open.py: smp.2d.pcf's reference clamp and its result
format.  TEX.md 15 leaves both open ("Not tested: whether ref is clamped to
[0, 1], .pcf16, projected forms, and cube shadow").

clamp: an all-zero (or all-1.0) F32 texture and EQUAL (T3 b29-31 = 2) with a
reference just outside [0, 1] tells them apart: 0.0 == -0.1 is false
unclamped and true once the reference is clamped to 0; 1.0 == 1.1 is false
unclamped and true clamped to 1.

format: the same true compare with T3 b16-17 = 0, 1, 2, 3: F32 (0x3f800000),
U8 (0xff), F16 (0x3c00), F32.

Not here: the LINEAR filter of the compare (hwt_pcf7), cube and projected
forms (a texture with a face layout, a projector is a shader divide).
"""
import struct

from hwt_lib import END

TESTS = []
TEXS = {}

T = [0x00060E00, 0xD200F00F, None, 0x00800800]
ZERO = 0x00000000
ONE = 0x3F800000


def f32(x):
    return struct.unpack("<I", struct.pack("<f", x))[0]


def add(name, texel, t3, ref, r="r0"):
    TEXS[name] = texel
    TESTS.append((name, [
        f"limm r4, #{T[0]:#010x}  [skipinv]",
        f"limm r5, #{T[1]:#010x}  [skipinv]",
        "limm r6, TEX  [skipinv]",
        f"limm r7, #{t3:#010x}  [skipinv]",
        f"limm r8, #{f32(0.5):#010x}  [skipinv]",
        f"limm r9, #{f32(0.5):#010x}  [skipinv]",
        f"limm r10, #{f32(ref):#010x}  [skipinv]",
    ] + [f"limm r{k}, #0x5a5a5a{k:02x}  [skipinv]" for k in range(4)] +
        ["smp.2d.pcf r0, r8, r4  [skipinv]", "wdf", f"mov o0, {r}  {END}"], None))


EQUAL = 2
# the clamp, on an all-zero and an all-1.0 texture, EQUAL just across 0 and 1
for ref in (0.0, -0.1, -1.0):
    add(f"clamp0_ref{int(round(ref * -100)):03d}", ZERO, T[3] | EQUAL << 29, ref)
for ref in (1.0, 1.1, 2.0):
    add(f"clamp1_ref{int(round(ref * 100)):03d}", ONE, T[3] | EQUAL << 29, ref)
# ... and with LESS/GEQUAL across the texel 0.5, which no clamp changes
for ref in (-1.0, 2.0):
    add(f"less_ref{'m1' if ref < 0 else 'p2'}", ONE, T[3] | 4 << 29, ref)
    add(f"ge_ref{'m1' if ref < 0 else 'p2'}", ZERO, T[3] | 3 << 29, ref)
# the result format: b16-17 = 0..3 with a compare that is true
for fmt in range(4):
    for op in ("smp.2d.pcf", "smp.2d.pcf16"):
        add(f"fmt{fmt}_{'pcf16' if op.endswith('16') else 'pcf'}",
            ONE, T[3] | 3 << 29 | fmt << 16, 0.25, r="r0")
