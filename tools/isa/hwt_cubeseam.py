"""hwt suite for hwt_open.py: does a texture word bit filter a cube map across
its faces (docs/GL3.md H8, seamless cube filtering)?

An 8x8 RGBA8888 cube without mipmaps (TEX.md "Cube maps": faces in GL order,
0x100 bytes apart) over the "idx" heap, dword i = i: face f's texels are
64 f .. 64 f + 63, so byte 1 of a texel is 1 on +Z and -Z (faces 4, 5) and 0
elsewhere. T0 0x07fe1490 (min and mag LINEAR, S and T clamp, no mipmaps),
T1 0x4d007007 (layout 2, cube; RGBA8888 8x8), T3 the U8 return.

The direction (1, 0, -0.9375) is on +X a quarter texel from its edge with
-Z (s = 0.96875, t = 0.5): a LINEAR sample that stays on the face reads +X
texels alone (byte 1 = 0); one that filters across the edge takes a quarter
of -Z's (byte 1 about 0x40).

Controls: NEAREST at the same direction (+X's last texel), LINEAR at the
face's centre, and LINEAR at the edge. Then the LINEAR edge sample with one
of the T0 bits no capture sets (0-2, 11, 13-16, 27-29, 31), and one T3 bit
at a time (all but the U8 return's b11, b23); `layout_N` tries the T1
layouts no capture uses (1, 4, 5, 7) in place of the cube's 2.
"""
from hwt_lib import END

T0 = 0x07FE1490
T1 = 0x4D007007
T3 = 0x00800800


def f32(x):
    import struct
    return struct.unpack("<I", struct.pack("<f", x))[0]


EDGE = (1.0, 0.0, -0.9375)
CENTRE = (1.0, 0.0, 0.0)
TESTS, TEXS = [], {}


def add(name, d, t0=T0, t1=T1, t3=T3):
    TEXS[name] = "idx"
    TESTS.append((name, [
        f"limm r4, #{t0:#010x}  [skipinv]",
        f"limm r5, #{t1:#010x}  [skipinv]",
        "limm r6, TEX  [skipinv]",
        f"limm r7, #{t3:#010x}  [skipinv]",
        f"limm r8, #{f32(d[0]):#010x}  [skipinv]",
        f"limm r9, #{f32(d[1]):#010x}  [skipinv]",
        f"limm r10, #{f32(d[2]):#010x}  [skipinv]",
        "limm r0, #0x5a5a5a5a  [skipinv]",
        "smp.3d r0, r8, r4  [skipinv]",
        "wdf",
        f"mov o0, r0  {END}"], None))


add("ctl_nearest_edge", EDGE, t0=T0 & ~0x1400)
add("ctl_linear_centre", CENTRE)
add("ctl_linear_edge", EDGE)
for b in (0, 1, 2, 11, 13, 14, 15, 16, 27, 28, 29, 31):
    add(f"t0_b{b}", EDGE, t0=T0 | (1 << b))
for b in range(32):
    if b not in (11, 23):
        add(f"t3_b{b}", EDGE, t3=T3 | (1 << b))
for lay in (1, 4, 5, 7):
    add(f"layout_{lay}", EDGE, t1=(T1 & 0x1FFFFFFF) | (lay << 29))
