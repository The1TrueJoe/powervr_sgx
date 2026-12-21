"""hwt suite for hwt_open.py: whether smp.2d.pcf filters its compares on a
format the TPU filters (hwt_pcf7 showed the F32 depth format 0x12 is never
filtered, so a LINEAR compare there is the nearest texel's).

A 4x4 twiddled texture, clamped, its heap every dword 0x00ffffff. The four
texels around the centre (s = t = 0.5) come from four 2x2 blocks, one texel
of each: for L8 and A8 three bytes 0xff and one 0x00 whatever the twiddle
order; for LA88 and RGB565 (16-bit texels, 0xffff and 0x00ff alternating) two
of each. A LINEAR sample there weights them 1/4 each. With LESS (T3 b29-31 =
4, ref < texel passes) and the F32 result (T3 b16-17 = 0):

- per-tap compares filtered (percentage closer): the passing share for every
  reference between the two texel values (L8: 0.75 at ref 0.25, 0.5, 0.9);
- the filtered texel compared: 1 below the filtered value, 0 above it;
- no filter: 0 or 1, the same at every reference.

Controls: the plain sample (no .pcf) NEAREST and LINEAR, to show the format
filters at all and which channel a compare would read.
"""
import struct

from hwt_lib import END

TESTS = []
TEXS = {}
FILL = 0x00FFFFFF
SENT = [f"limm r{k}, #0x5a5a5a{k:02x}  [skipinv]" for k in range(4)]
# T0: clamp S and T (0x90), no mipmaps, no bias (0x07fe0000); L8/A8/LA88 set
# b30 as the DDK's tl8/ta8/tla88 captures do; LINEAR min b10 + mag b12
CLAMP = 0x07FE0090
LIN = 1 << 10 | 1 << 12
T3 = 0x00800800
LESS = T3 | 4 << 29
FORMATS = (("l8", 0x1A, 1 << 30), ("a8", 0x19, 1 << 30),
           ("la88", 0x1B, 1 << 30), ("565", 0x05, 0))


def f32(x):
    return struct.unpack("<I", struct.pack("<f", x))[0]


def add(name, t0, t1, t3, op, ref=None):
    lines = [
        f"limm r4, #{t0:#010x}  [skipinv]",
        f"limm r5, #{t1:#010x}  [skipinv]",
        "limm r6, TEX  [skipinv]",
        f"limm r7, #{t3:#010x}  [skipinv]",
        f"limm r8, #{f32(0.5):#010x}  [skipinv]",
        f"limm r9, #{f32(0.5):#010x}  [skipinv]",
    ]
    if ref is not None:
        lines.append(f"limm r10, #{f32(ref):#010x}  [skipinv]")
    TEXS[name] = FILL
    TESTS.append((name, lines + SENT + [f"{op} r0, r8, r4  [skipinv]", "wdf",
                                        f"mov o0, r0  {END}"], None))


for fmt, code, b30 in FORMATS:
    t1 = code << 24 | 3 << 12 | 3  # layout 0 (twiddled), 4x4
    t0 = CLAMP | b30
    add(f"{fmt}_plain_near", t0, t1, T3, "smp.2d")
    add(f"{fmt}_plain_lin", t0 | LIN, t1, T3, "smp.2d")
    add(f"{fmt}_pcf_near_r50", t0, t1, LESS, "smp.2d.pcf", 0.5)
    for ref in (0.25, 0.5, 0.9):
        add(f"{fmt}_pcf_lin_r{int(ref * 100):02d}", t0 | LIN, t1, LESS, "smp.2d.pcf", ref)
