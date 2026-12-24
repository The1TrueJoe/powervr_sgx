"""hwt suite for hwt_open.py: what smp's other PCF bit, h6 (.pcf16), does.
ISA.md lists it as .pcf with F16 coordinates, meaning unconfirmed (hw 1c),
and the vendor corpus has .pcf with .f16 coordinates instead.

F16 coordinates are read two to a register (s low, t high); the reference is
put after them, in r9, either as two F16 halves (ref | ref << 16) or as one
F32. Each is run with .pcf16.f16 and, as the control, .pcf.f16.

- the F32 depth format 0x12 (the DDK's words, every texel 0.5), NEAREST, LESS
  at ref 0.25 and 0.75: a compare gives 1 then 0;
- hwt_pcf9's L8 texture (4x4, every dword 0x00ffffff, three of the four
  texels around the center 0xff), LINEAR, LESS at ref 0.25, 0.5 and 0.9: a
  filtered compare gives 0.75 at all three; the plain filtered texel
  (ffc0c0c0) means no compare.

Controls: a plain smp.2d.f16 on each, to show the coordinates are read.
"""
import struct

from hwt_lib import END

TESTS = []
TEXS = {}
SENT = [f"limm r{k}, #0x5a5a5a{k:02x}  [skipinv]" for k in range(4)]
T3 = 0x00800800
LESS = T3 | 4 << 29
TEXES = {
    # name: (T0, T1, heap dword, refs)
    "f32": (0x00060E00, 0xD200F00F, 0x3F000000, (0.25, 0.75)),
    "l8": (0x07FE0090 | 1 << 30 | 1 << 10 | 1 << 12, 0x1A << 24 | 3 << 12 | 3,
           0x00FFFFFF, (0.25, 0.5, 0.9)),
}


def h16(x):
    return struct.unpack("<H", struct.pack("<e", x))[0]


def f32(x):
    return struct.unpack("<I", struct.pack("<f", x))[0]


def add(name, tex, t3, op, ref=None):
    t0, t1, fill, _ = TEXES[tex]
    lines = [
        f"limm r4, #{t0:#010x}  [skipinv]",
        f"limm r5, #{t1:#010x}  [skipinv]",
        "limm r6, TEX  [skipinv]",
        f"limm r7, #{t3:#010x}  [skipinv]",
        f"limm r8, #{h16(0.5) | h16(0.5) << 16:#010x}  [skipinv]",
    ]
    if ref is not None:
        lines.append(f"limm r9, #{ref:#010x}  [skipinv]")
    TEXS[name] = fill
    TESTS.append((name, lines + SENT + [f"{op} r0, r8, r4  [skipinv]", "wdf",
                                        f"mov o0, r0  {END}"], None))


for tex, (_, _, _, refs) in TEXES.items():
    add(f"{tex}_plain_f16", tex, T3, "smp.2d.f16")
    for op in ("pcf16", "pcf"):
        for ref in refs:
            r = int(ref * 100)
            add(f"{tex}_{op}_h_r{r:02d}", tex, LESS, f"smp.2d.{op}.f16",
                h16(ref) | h16(ref) << 16)
            add(f"{tex}_{op}_f_r{r:02d}", tex, LESS, f"smp.2d.{op}.f16", f32(ref))
