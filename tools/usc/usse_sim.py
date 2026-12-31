"""A model of the USSE instructions the open compiler emits for integer and
conversion code, run on one instance, from the disassembler's text.

    python3 -I tools/usc/usse_sim.py PROGRAM.code pa0=1 pa4=0x10 ... [-o o4,o5] [--pred] [--killp1]
        [--kill] [--vertex] [--strict]

--pred prints the predicates after the run; --killp1 reports killed or kept from p1
(the discard hypothesis: a false p1 kills the pixel; the hardware kill is not
modeled, it is what the tablet probe settles). --kill reports whether a discarding
program's kill killed the pixel. A discarding pixel program (usse2-isa.md "discard",
hardware 2026-12-18) runs in two phases: phas.i #N opens phase 0, (p1) atst8 [end] kills
the pixel where p1 is false (the draw's two sa words, the values our driver gives them, test nothing) and
ends phase 0, a kept pixel goes on at word N, and phas.i [end] closes the program. Only
pa, o and sa are taken over the phase change: a read of an r or i register phase 0 wrote
fails the run. --vertex says the program is a vertex program: a class 0x08 movi directly
after an ALU word, or whose reader does not come right after it, is then warned about, and
fails the run with --strict (usse2-isa.md "The dot products on hardware"; the simulator
cannot model the randomness).

The semantics are docs/ISA.md's: what is tagged hardware there is modeled as
measured, the rest as documented (oracle) or as the compiler assumes it
(flagged ASSUMED below). This checks that emitted sequences compute what
they should under those semantics; it is no substitute for hwt tests on the
hardware, which check the semantics themselves.

Covered: mov, limm, movc (z/nz/ltz/gez, i32/f32), fmad, fsubflr, fminmax,
fmaxmin, frcp, pck (f32/f16-free pairs: s16, u16, f32; USSE2's color pack),
test/testmask with fsub/fadd and the bitwise ALU ops, and/or/xor/shl/shr/asr
(immediates with rot, inv), ima32 (hi, src2 negate), predicates, br to an
offset, and USSE2's float classes (fmul, fadd, fsub, fmax, fmin, ffrc, fma,
frcp, flog2, fexp2, frsq; testmask's dword true value 1.0 at h12_15=8,
hardware), class 0x01's lane selects (srcb a four-register run: l15-16, l18, l19),
scalar addend (h14 clear, h12 the lane), abs (h4, h6) and write mask (h7-8), all
hardware (o0 probes, 2026-12-17), class 0x03's staged multiply-add (fmad4: the
codes, negates, abs and mask, the same probes), and class 0x08's conversion move from a U8 byte or an F16 half.
USSE2's dot products (fdp3, fdp4) with the class 0x08 move into an internal
register that feeds their second source (usse2-isa.md "The dot products on
hardware"), and a bitwise repeat (rpt=n) stepping the destination and every
register source (usse2-isa.md "Bitwise", corpus: not measured on hardware).
A texture read (smp) is a fixed hash of its coordinate and state registers,
so that two programs reading the same texel agree; no texture is modeled. The
texture state's wrap applies to a dependent read (usse2-isa.md "0x1c on hardware: the
texture's wrap", hardware): a program that clamps, repeats or mirrors its coordinate and one
that leaves the wrap to the unit read the same texel, which the hash cannot show, so compare
such programs with the wrap done the same way in both (SGX_COMPILER_DEBUG=nodephwclamp and
SGX_COMPILER_DEBUG2=nodephwwrap: the in-shader clamp, fraction and fold). A
sample overwrites the internal registers i0-i3 (hardware, a tablet run of
2026-12-18): reading one after a sample fails until a movi or a four-lane
word writes it again. Branches keep the internal registers (the i7a probe).
Bank 3 in a pair-numbered slot (b3_<n>) is not sa: the model stops on it unless
USSE_SIM_B3_AS_SA=1 (the pairsa model the tablet rejected).
ima32's src1 is its low 16 bits zero-extended and a testmask with an integer
or bitwise ALU writes nothing (hardware).
Memory (docs/porting/sgx2-spilling.md, "The simulator"): `ld` and `st` in the
`a` and `l` modes, dword size, with a repeat (one dword and one register per
repeat), and `wdf`. A load is asynchronous: its destination registers are
poisoned until a `wdf` on the load's data return channel (DRC) delivers the
data, and reading or writing a poisoned register, storing from one, or ending
the program with a load pending fails the run (SimError). ASSUMED: an
immediate offset counts dwords from the base (the SGX544 stores `st.a.d
base, #0` at base + 0, sgx544-a31.md); `l` memory is per instance, which one
instance cannot tell from `a` memory, so both are one dword map here.
`--self-test` runs the memory model's and the vector forms' own checks; `--compare A.code B.code
DISASM [RUNS]` runs two programs (a spilled one and the same shader unspilled)
on the same random inputs and fails if their outputs differ.
Not covered: F16/C10 operands, repeats of anything but the float classes'
inc/moe, the bitwise ops and ld/st, efo, fdual, texture contents, the atst8's own depth and
alpha tests. Nor the pixel task's register
window and its pixel control word: a program that runs here can still hang
the 3D with the wrong word (fragment.74 ran clean here and hung on the tablet
at a window of 28 without b24; usse2-isa.md on the window of 28). The observed hang rules are
checked in the SGX544 winsys tests (pctl_known_hang()).
"""
import os
import math
import re
import struct
import subprocess
import sys

M32 = 0xffffffff
SPECIAL_REG_VALUE = 0  # the g registers (instance and slot numbers) of the one instance run
DRCS = 2  # data return channels, each with its own wdf
# smp's h12-15 return formats (hardware 2026-12-18, usse2-isa.md "0x1c on hardware: the return
# format"); 0 and 4 return one register of packed U8
SMP_RETURN_F16 = 0x8
SMP_RETURN_F32 = 0xc
SMP_HASH_SEED = 0x811c9dc5
SMP_HASH_MUL = 0x01000193
# T3 b31 (the state's fourth word) on an F32 read: the floats come back 0-1, a byte's value over 255
# (hardware, a tablet run of 2026-12-19: sgx_tri544 op=mul under SGX_DEP_FORCE, 0 of
# 4096 pixels off with no 1/255 in the program). F16 with it has not run on a dependent read
SMP_STATE_T3 = 3
SMP_T3_UNORM_FLAG = 1 << 31
U8_UNORM_MAX = 255.0
# USSE_SIM_B3_AS_SA=1: read bank 3 of a pair slot as sa (the pairsa model, which the tablet rejected)
B3_AS_SA = os.environ.get("USSE_SIM_B3_AS_SA") == "1"
DWORD_BYTES = 4
RANDOM_INPUT_REGS = 128  # pa and sa registers given random floats by --compare
RANDOM_INPUT_RANGE = 4.0
COMPARE_OUTPUTS = 16  # o registers --compare checks
BITWISE_OPS = ("and", "or", "xor", "shl", "shr", "asr")
# USSE2 bitwise ops: a repeat steps the destination and every register source by one
# register a repeat (usse2-isa.md "Bitwise": h12-15 = components - 1, one instruction over
# that many consecutive registers)
DOT_LANES = 4  # the dot's products, and an internal register's lanes
INTERNAL_REGS = 4  # i0-i3, the internal registers a dot and the four-lane forms use
DOT3_LANES = 3
LANE_NAMES = "xyzw"
# a class 0x08 movi into an internal register (the disassembler prints it "movi iN")
MOVI_LINE_RE = re.compile(r"^(?:\(!?p\d\)\s+)?movi\s+i(\d+)\b")
# the instructions that are not ALU work for the vertex movi hazard: a nop, another movi,
# a branch, or the pixel program's start word
VERTEX_MOVI_NON_ALU_OPS = ("nop", "movi", "br", "ba", "lapc", "fa440700")
# class 0x01 (usse2-isa.md "The vector form of class 0x01"): the write mask h7-8 with both lanes
# on, the largest two-bit lane select, and l19 as the high bit of lane 1's select
FALU_WMASK_BOTH = 3
FALU_SEL_MAX = 3
FALU_L19_LANE1_HIGH_FLAG = 1
# class 0x03's staged multiply-add into a pair: the two lanes of a source's four each code picks
# (usse2-isa.md, "Class 0x03 with h20-21 = 3"; 0-4, 11 and 20 checked by the o0 probes)
FMAD_PAIR_CODES = {0: (0, 0), 1: (1, 1), 2: (2, 2), 3: (3, 3), 4: (0, 1), 5: (1, 2), 11: (2, 3),
                   14: (0, 2), 20: (3, 1), 21: (3, 2), 24: (0, 3), 29: (2, 1)}
# the four-lane forms (usse2-isa.md "Internal registers i0-i3"; the reference compiler's words,
# not yet on hardware): class 0x01 with h9-11 = 3 or 7 and class 0x03 with h9-10 = 3 write all
# four lanes of an internal register, which a pair-numbered field names as r120 + 2n; the
# five-bit codes then pick four lanes, and class 0x01's addend reads an internal register by
# the h12-15 code
I_PAIR_FIRST_REG = 120
I_FOUR_H9_11 = ("3", "7")
FMAD_FOUR_CODES = {0: (0, 0, 0, 0), 1: (1, 1, 1, 1), 2: (2, 2, 2, 2), 3: (3, 3, 3, 3),
                   4: (0, 1, 2, 3), 9: (0, 1, 3, 2), 10: (2, 0, 1, 3), 16: (1, 2, 0, 3),
                   17: (2, 3, 0, 1), 18: (0, 2, 3, 1), 27: (0, 2, 1, 3), 29: (2, 1, 0, 3)}
FALU_ADDEND_CODE_BROADCASTS = 4  # h12-15 codes 0-3 broadcast one lane of an internal addend
# the two-source class 0x03 forms' lane mask: x and y from the destination's lane (h7-8), z and w
# from h9-10
C03_LANE_MASK_X = 1
C03_LANE_MASK_Y = 2
C03_LANE_MASK_XY = 3
C03_LANE_MASK_XY_BITS = 2


def line_op(line):
    """the instruction's base op from a disassembled line, or None for blank or a comment"""
    s = line.strip()
    if not s or s.startswith("#"):
        return None
    m = re.match(r"(?:\(!?p\d\)\s+)?(\S+)", s)
    return m.group(1).split(".")[0] if m else None


def reads_internal(line, n):
    """whether the instruction's source operands read internal register i<n> (as i<n>, or
    the pair-numbered alias r(120 + 2n) of the four-lane and fmad4 forms)"""
    s = line.strip()
    bracket = s.find("[")
    if bracket >= 0:
        s = s[:bracket]
    comma = s.find(",")
    if comma < 0:
        return False
    sources = s[comma + 1:]
    return (re.search(rf"\bi{n}\b", sources) is not None or
            re.search(rf"\br{I_PAIR_FIRST_REG + 2 * n}\b", sources) is not None)


def vertex_movi_hazards(lines):
    """The vertex movi hazard (usse2-isa.md "The dot products on hardware"): a class 0x08
    movi into an internal register that directly follows an ALU word is unreliable on the
    hardware, and the movi's reader must come right after it. Returns one message per
    hazard. A run of movis (fmad4 stages B and C that way) is one staged group whose
    reader must follow the run and read every internal register the run wrote."""
    hazards = []
    prev_op = None
    k = 0
    while k < len(lines):
        line = lines[k]
        op = line_op(line)
        if op is None:
            k += 1
            continue
        m = MOVI_LINE_RE.match(line.strip())
        if not m:
            prev_op = op
            k += 1
            continue
        regs = [int(m.group(1))]
        if prev_op is not None and prev_op not in VERTEX_MOVI_NON_ALU_OPS:
            hazards.append(f"word {k}: movi i{regs[0]} directly follows {prev_op}")
        # a run of movis stages its values for the one reader after the run
        j = k + 1
        while j < len(lines):
            nxt = lines[j].strip()
            if not nxt or nxt.startswith("#"):
                j += 1
                continue
            m2 = MOVI_LINE_RE.match(nxt)
            if not m2:
                break
            regs.append(int(m2.group(1)))
            j += 1
        if j >= len(lines):
            for n in regs:
                hazards.append(f"word {k}: movi i{n} has no reader after it")
        else:
            reader = lines[j].strip()
            for n in regs:
                if not reads_internal(reader, n):
                    hazards.append(f"word {k}: movi i{n}'s reader does not come right after it "
                                   f"(next is {reader!r})")
        prev_op = "movi"
        k = j
    return hazards


class SimError(Exception):
    """a program the hardware would run wrongly: a fence missing or misplaced"""
HWC = {4: 0x40000000, 5: 0x40800000, 6: 0x41000000, 7: 0x41800000, 8: 0x42000000,
       9: 0x42800000, 10: 0x43000000, 11: 0x43800000, 12: 0x44000000, 13: 0x44800000,
       14: 0x3f000000, 15: 0x3e800000, 16: 0x3e000000, 17: 0x3d800000, 18: 0x3d000000,
       19: 0x3c800000, 20: 0x3c000000, 21: 0x3b800000, 22: 0x3b000000, 23: 0x3a800000,
       24: 0x3a000000, 25: 0x39800000, 26: 0x39000000, 27: 0x38800000, 39: 0x37800000,
       45: 0x3c003c00, 48: 0, 49: 0, 50: 0, 51: 0, 52: 0x3f800000, 53: 0x3f800000,
       54: 0x3f800000, 55: 0x3f800000, 56: M32}


def f(b):
    """f32 bits to a float, denormals as zero (ISA.md: movc z is true for one)"""
    b &= M32
    if (b >> 23) & 0xff == 0:
        return -0.0 if b >> 31 else 0.0
    return struct.unpack("<f", struct.pack("<I", b))[0]


def b(x):
    """a float to f32 bits, rounded to nearest; denormals flush to zero"""
    try:
        r = struct.unpack("<I", struct.pack("<f", x))[0]
    except OverflowError:
        r = 0xff800000 if x < 0 else 0x7f800000
    if (r >> 23) & 0xff == 0:
        r &= 0x80000000
    return r


def h16(x):
    """x as F16 bits"""
    return struct.unpack("<H", struct.pack("<e", x))[0]


def smp_hash(words):
    """the model's texel for a read whose coordinate pair and state quad hold words (six)"""
    h = SMP_HASH_SEED
    for w in words:
        h = ((h ^ w) * SMP_HASH_MUL) & M32
    return h


def s32(v):
    v &= M32
    return v - (1 << 32) if v >> 31 else v


class Sim:
    def __init__(self, regs, vertex=False, strict=False):
        self.r = {}
        for bank, n in (("r", 128), ("pa", 128), ("o", 128), ("sa", 128), ("i", 4)):
            for k in range(n):
                self.r[(bank, k)] = 0
        self.r.update(regs)
        self.p = [False] * 4
        self.iv = {}  # internal register -> its four lanes' bits
        self.iv_clobbered = set()  # internal registers a sample overwrote
        self.vertex = vertex  # check the vertex movi hazard
        self.strict = strict  # a vertex movi or internal-register deschedule hazard fails
        self.color = []  # the color pack's float lanes, in output order
        self.mem = {}  # byte address -> dword
        self.pending = [[] for _ in range(DRCS)]  # per DRC: (register key, value)
        self.poison = {}  # register key -> the DRC its load is on
        self.pc = 0
        # a discarding pixel program's two phases (usse2-isa.md "discard"): phase 1's word
        # from the opening phas.i, the registers phase 0 wrote that a phase change does not
        # keep (r and i: not known to survive it), and the kill's outcome
        self.phase1 = None
        self.phase_lost = set()
        self.killed = None
        self.ended = False
        self.i_lost = set()

    def rd(self, o, step=0):
        neg = absf = False
        o = o.strip()
        if o.startswith("-"):
            neg, o = True, o[1:]
        if o.startswith("|"):
            absf, o = True, o.strip("|")
        lane = 0
        m = re.match(r"(.*)\.l(\d)$", o)
        if m:
            o, lane = m.group(1), int(m.group(2))
        if o.startswith("#"):
            v = int(o[1:], 0) & M32
            return v, neg, absf, lane, True
        m = re.match(r"([a-z]+)(\d+)$", o)
        bank, n = m.group(1), int(m.group(2)) + step
        if bank == "c":
            v = HWC[n]
        elif bank == "g":
            v = SPECIAL_REG_VALUE  # one instance: every special register reads as this
        else:
            if (bank, n) in self.poison:
                raise SimError(f"word {self.pc}: read of {bank}{n} before the wdf of its load "
                               f"(drc {self.poison[(bank, n)]})")
            if (bank, n) in self.phase_lost:
                raise SimError(f"word {self.pc}: read of {bank}{n}, written before the phase "
                               f"change (not known to survive it)")
            v = self.r.get((bank, n))
            if v is None:
                raise KeyError(f"read of {bank}{n} before a write")
        return v, neg, absf, lane, False

    def fv(self, o, step=0):
        v, neg, absf, _, _ = self.rd(o, step)
        x = f(v)
        if absf:
            x = abs(x)
        return -x if neg else x

    def wr(self, o, v, step=0):
        m = re.match(r"([a-z]+)(\d+)$", o.strip())
        key = (m.group(1), int(m.group(2)) + step)
        if key in self.poison:
            raise SimError(f"word {self.pc}: write of {key[0]}{key[1]} while a load to it is "
                           f"pending (drc {self.poison[key]})")
        self.phase_lost.discard(key)
        self.r[(m.group(1), int(m.group(2)) + step)] = v & M32

    def run(self, lines):
        if self.vertex:
            for h in vertex_movi_hazards(lines):
                if self.strict:
                    raise SimError("vertex movi hazard: " + h)
                print("warning: vertex movi hazard: " + h, file=sys.stderr)
        for h in ireg_deschedule_hazards(lines) + ireg_line_end_hazards(lines, self.vertex):
            if self.strict:
                raise SimError("internal-register deschedule hazard: " + h)
            print("warning: internal-register deschedule hazard: " + h, file=sys.stderr)
        pc = 0
        n = 0
        while pc < len(lines):
            n += 1
            if n > 100000:
                raise RuntimeError("runaway")
            self.pc = pc
            pc = self.step(lines[pc], pc)
            if self.ended:
                break
        for d in range(DRCS):
            if self.pending[d]:
                raise SimError(f"the program ends with a load pending on drc {d}")

    def step(self, line, pc):
        # bank 3 of a pair-numbered slot: the reference compiler's words read it as sa (usse2-isa.md
        # "Banks for sa, constants and immediates"), but programs that read their literals there
        # failed dEQP on the tablet (2026-12-18), so the model stops unless asked for that reading
        if re.search(r"\bb3_\d", line):
            if not B3_AS_SA:
                raise SimError(f"bank 3 in a pair-numbered slot, not sa on the hardware: {line.strip()}")
            line = re.sub(r"\bb3_(\d+)", r"sa\1", line)
        m = re.match(r"(?:\((!?)p(\d)\)\s+)?(\S+)\s*(.*?)\s*(?:\[(.*)\])?\s*$", line)
        inv_p, pn, op, args, flags = m.groups()
        flags = flags or ""
        fl = dict((k, v) for k, _, v in (x.partition("=") for x in flags.split()))
        a = [x for x in re.split(r",\s*", args) if x] if args else []
        base = op.split(".")[0]
        # the two phases and the kill (usse2-isa.md "discard") act whatever their predicate
        if base == "phas":
            return self.phas(a, flags.split(), pc)
        if base == "atst8":
            return self.atst8(pn, inv_p, flags.split(), pc)
        if pn is not None and self.p[int(pn)] == bool(inv_p):
            return pc + 1
        if base == "br":
            return pc + int(a[0].lstrip('#'), 0)
        rpt = int(fl.get("rpt", 1))
        for k in range(rpt):
            st = [0, 0, 0, 0]
            if "moe" in fl or "rcnt" in fl or base in BITWISE_OPS:
                st = [k] * 4
            else:
                st[0] = k
                for j in range(3):
                    if f"inc{j}" in fl:
                        st[1 + j] = k
            self.one(op, base, a, fl, st)
        return pc + 1

    def phas(self, a, flags, pc):
        """phas.i #N, #T [wait=W]: phase 0's opening word names phase 1's word N (the
        program's own numbering: the uploader adds where it lands); phas.i [end]: the
        program ends (usse2-isa.md "discard")"""
        if "end" in flags:
            self.ended = True
            return pc + 1
        if pc != 0 or self.phase1 is not None:
            raise SimError(f"word {pc}: a phas.i that does not open the program")
        self.phase1 = int(a[0].lstrip("#"), 0)
        return pc + 1

    def atst8(self, pn, inv_p, flags, pc):
        """(p1) atst8 pa0, pa0, saN, saN+1 [end]: the kill. With the draw's two sa words
        (the values our driver gives them, which test nothing) a pixel survives where its predicate is
        true and is killed where it is false (hardware, 2026-12-18). Its [end] ends phase
        0: a killed pixel runs no further, a kept one goes on at phase 1, its r and i
        registers not known to survive the change"""
        keep = pn is None or self.p[int(pn)] != bool(inv_p)
        self.killed = not keep
        if "end" not in flags:
            return pc + 1
        if self.phase1 is None:
            raise SimError(f"word {pc}: the kill ends phase 0, but no phas.i names phase 1")
        if self.killed:
            self.ended = True
            return pc + 1
        self.phase_lost = {k for k in self.r if k[0] in ("r", "i")}
        self.i_lost = set(self.iv)
        self.iv = {}
        return self.phase1

    def one(self, op, base, a, fl, st):
        parts = op.split(".")
        if base == "fa440700":
            return
        if base == "mov":
            self.wr(a[0], self.rd(a[1], st[1])[0], st[0])
        elif base == "limm":
            self.wr(a[0], int(a[1][1:], 0))
        elif base == "movc":
            cond, ty = parts[1], parts[2]
            v = self.rd(a[1], st[1])[0]
            if ty == "i32":
                t = {"z": v == 0, "nz": v != 0, "ltz": s32(v) < 0, "gez": s32(v) >= 0}[cond]
            elif ty == "f32":
                x = f(v)
                nan = (v >> 23) & 0xff == 0xff and v & 0x7fffff
                t = {"z": x == 0 and not nan, "nz": x != 0 or nan, "ltz": x < 0 and not nan,
                     "gez": x >= 0 and not nan}[cond]
            else:
                raise NotImplementedError(op)
            self.wr(a[0], self.rd(a[2] if t else a[3], st[2 if t else 3])[0], st[0])
        elif base in ("fmad", "fsubflr", "fminmax", "fmaxmin"):
            x, y = self.fv(a[1], st[1]), self.fv(a[2], st[2])
            if base == "fsubflr":
                r = x - math.floor(y)
            else:
                z = self.fv(a[3], st[3])
                if base == "fmad":
                    r = f(b(x * y)) + z
                elif base == "fminmax":
                    r = max(min(x, y), z)
                else:
                    r = min(max(x, y), z)
            self.wr(a[0], b(r), st[0])
        elif base == "pck":
            if len(parts) == 1:
                if "." in a[0]:
                    self.conv_pck(a, fl)
                else:
                    self.color_pck(a)
            else:
                self.pck(parts[1], parts[2], a, fl)
        elif base == "smp":
            self.smp(a, fl)
        elif base == "movi":
            self.movi(a)
        elif base in ("fmad4", "fmul4", "fadd4"):
            self.fmad4(a, fl, base)
        elif base in ("fdp3", "fdp4"):
            self.fdp(base, a)
        elif base in ("flog2", "fexp2", "frsq"):
            self.scalar_math(base, a)
        elif base in ("fmul", "fadd", "fsub", "fmax", "fmin", "ffrc", "frcp"):
            self.falu2(base, a, fl, st)
        elif base == "fma":
            self.fma_op(a, fl, st)
        elif base in BITWISE_OPS:
            x = self.rd(a[1], st[1])[0]
            y, _, _, _, imm = self.rd(a[2], st[2])
            if imm:
                r = int(fl.get("rot", 0))
                y = ((y << r) | (y >> (32 - r))) & M32 if r else y
            if "inv" in parts:
                y = ~y & M32
            if base == "and":
                v = x & y
            elif base == "or":
                v = x | y
            elif base == "xor":
                v = x ^ y
            elif base == "shl":
                v = (x << y) & M32 if y < 32 else 0  # hardware: 33 gives 0
            elif base == "shr":
                v = x >> y if y < 32 else 0
            else:
                v = (s32(x) >> min(y, 31)) & M32
            self.wr(a[0], v, st[0])
        elif base == "ima32":
            x = self.rd(a[1])[0]
            y = self.rd(a[2])
            e = self.rd(a[3])
            sgn = "sgn" in parts
            # hardware: src0 and src2 are full 32-bit values; src1 is only its
            # low 16 bits, zero-extended (.sgn does not sign-extend it)
            yv = y[0] & 0xffff
            ev = e[0]
            if e[4] and sgn and ev & 0x40:
                ev -= 0x80
            xv = x
            ev = -ev if e[1] else ev
            full = xv * yv + ev
            self.wr(a[0], full)
            hi = fl.get("hi")
            if hi:
                self.r[("i", int(hi[1]))] = (full >> 32) & M32
        elif base in ("test", "testmask"):
            # TODO: hardware disagrees with this model for test.and on the
            # lt_parts sign result used as a loop exit against a run-time
            # bound (SGX_VLOOP isolation run, 2026-12-17): direct test.and.ge/lt
            # exited at once (zero trips), and the 0 / ~0 mask with
            # test.and.ne ran 101 trips for bound 3 or 101, while the same
            # direct test passed in an if. Cause unknown; update this model
            # when known.
            alu, cond = parts[1], parts[2]
            pd, x, y = a[0], a[1], a[2]
            # hardware: a testmask with an integer or bitwise ALU writes
            # nothing; only the float group writes its 1.0 / 0.0
            if base == "testmask" and alu not in ("fsub", "fadd"):
                return
            r = self.alu(alu, x, y)
            t = self.cond(cond, r)
            if base == "test":
                self.p[int(pd[1])] = t
            else:
                if parts[3] == "dword" and fl.get("h12_15") == "8":
                    w = 0x3f800000  # hardware: this word gives 1.0, not ~0
                else:
                    w = {"byte": 0xff, "word": 0xffff, "dword": M32}[parts[3]]
                self.wr(pd, w if t else 0)
        elif base in ("ld", "st"):
            self.mem_op(base, parts, a, fl, st[0])
        elif base == "wdf":
            d = int(fl.get("drc", 0))
            for key, v in self.pending[d]:
                del self.poison[key]
                self.r[key] = v
            self.pending[d] = []
        elif base == "nop":
            pass
        else:
            raise NotImplementedError(op)

    def mem_op(self, base, parts, a, fl, k):
        """ld or st, repeat step k: one dword at base + offset + k dwords"""
        if len(parts) != 3 or parts[1] not in ("a", "l") or parts[2] != "d":
            raise NotImplementedError(".".join(parts))
        if base == "ld":
            dst, addr_base, off = a[0], a[1], a[2]
        else:
            addr_base, off, data = a[0], a[1], a[2]
        bv = self.rd(addr_base)[0]
        ov, _, _, _, imm = self.rd(off)
        # ASSUMED: an immediate offset counts dwords, a register offset bytes
        addr = (bv + (ov * DWORD_BYTES if imm else ov) + k * DWORD_BYTES) & M32
        if base == "st":
            self.mem[addr] = self.rd(data, k)[0]
            return
        m = re.match(r"([a-z]+)(\d+)$", dst.strip())
        key = (m.group(1), int(m.group(2)) + k)
        if key in self.poison:
            raise SimError(f"word {self.pc}: a second load to {key[0]}{key[1]} before the "
                           f"first one's wdf")
        d = int(fl.get("drc", 0))
        self.poison[key] = d
        self.pending[d].append((key, self.mem.get(addr, 0)))

    def alu(self, alu, x, y):
        """(sign, zero) of the test's ALU result"""
        if alu in ("fsub", "fadd"):
            r = self.fv(x) - self.fv(y) if alu == "fsub" else self.fv(x) + self.fv(y)
            return (r < 0 or (r == 0 and math.copysign(1, r) < 0 and False), r == 0)
        xv = self.rd(x)[0]
        yv = self.rd(y)[0]
        v = {"and": xv & yv, "or": xv | yv, "xor": xv ^ yv}[alu]
        return (v >> 31 == 1, v == 0)

    def pair_lane(self, o, lane_i):
        o = o.strip()
        neg = absf = False
        while o.startswith("-") or o.startswith("|"):
            if o.startswith("-"):
                neg, o = not neg, o[1:]
            else:
                absf, o = True, o[1:]
        m = re.match(r"([a-z]+)(\d+)(?:\.(x|y|z|w|vy))?$", o)
        if not m:
            raise NotImplementedError("pair operand " + o)
        bank, n, sfx = m.group(1), int(m.group(2)), m.group(3)
        if sfx == "x":
            pass
        elif sfx == "y":
            n = n + 1
        elif sfx == "vy":
            n = n + lane_i
        elif sfx in ("z", "w"):
            raise NotImplementedError("pair suffix " + sfx)
        else:
            n = n + lane_i
        v = self.r.get((bank, n))
        if v is None:
            raise KeyError(f"read of {bank}{n} before a write")
        x = f(v)
        if absf:
            x = abs(x)
        if neg:
            x = -x
        return x

    def pair_lane_reg(self, o, lane_i):
        """the register (bank, number) lane lane_i of a pair operand reads, None for one not read so"""
        m = re.match(r"[-|]*([a-z]+)(\d+)(?:\.(x|y|vy))?\|?$", o.strip())
        if not m:
            return None
        n = int(m.group(2))
        return (m.group(1), n + {"x": 0, "y": 1, "vy": 1}.get(m.group(3), lane_i))  # (.vy: fma's select, lane 0 reads the second)

    def pair_dst(self, o, lane_i, v, mask=False):
        m = re.match(r"([a-z]+)(\d+)(?:\.(x|y|_))?$", o.strip())
        if not m:
            raise NotImplementedError("pair dst " + o)
        bank, n, sfx = m.group(1), int(m.group(2)), m.group(3)
        if mask:
            if sfx == "x" and lane_i != 0:
                return
            if sfx == "y" and lane_i != 1:
                return
            if sfx == "_":
                return
        self.r[(bank, n + lane_i)] = v & M32

    def conv_pck(self, a, fl):
        """class 0x08's format conversion move: a U8 byte (h9_11 = 0) or an
        F16 half (h9_11 = 5) of a pair register to one F32 lane. An F16 source is the
        first operand's pair, and the second operand's pair number's lowest bit says which of
        its two registers; with a U8 one the selects z and w are the pair's second register,
        and that bit picks bytes 0-1 or 2-3 (hardware, the o0 probes of 2026-12-20)."""
        m = re.match(r"([a-z]+)(\d+)(?:\.(x|y))?$", a[0].strip())
        if not m:
            raise NotImplementedError("conv pck dst " + a[0])
        dbank, dn, dlane = m.group(1), int(m.group(2)), m.group(3)
        if dlane == "y":
            dn += 1
        m = re.match(r"([a-z]+)(\d+)(?:\.([xyzw]{4}))?$", a[1].strip())
        if not m:
            raise NotImplementedError("conv pck src " + a[1])
        sbank, sn, swz = m.group(1), int(m.group(2)), m.group(3) or "xxxx"
        ch = "xyzw".index(swz[0])
        fmt = fl.get("h9_11", "0")
        m = re.match(r"[a-z]+(\d+)$", a[2].strip())
        if not m:
            raise NotImplementedError("conv pck second src " + a[2])
        second = int(m.group(1)) // 2 % 2
        if fmt == "0":
            v = self.r.get((sbank, sn // 2 * 2 + ch // 2), 0)
            x = ((v >> (8 * (ch % 2 + 2 * second))) & 0xff) / 255.0
        elif fmt == "5":
            v = self.r.get((sbank, sn // 2 * 2 + second), 0)
            h = (v >> (16 * (ch % 2))) & 0xffff
            x = struct.unpack("<e", struct.pack("<H", h))[0]
        else:
            raise NotImplementedError("conv pck format h9_11=" + fmt)
        self.r[(dbank, dn)] = b(x)

    def scalar_math(self, base, a):
        """class 0x06's one scalar lane to the lanes its mask names."""
        m = re.match(r"([a-z]+)(\d+)\.(x|y)$", a[0].strip())
        if not m:
            raise NotImplementedError(base + " dst " + a[0])
        dbank, dn, dlane = m.group(1), int(m.group(2)), m.group(3)
        if dlane == "y":
            dn += 1
        m = re.match(r"([a-z]+)(\d+)\.(x|y)$", a[1].strip())
        if not m:
            raise NotImplementedError(base + " src " + a[1])
        sbank, sn, slane = m.group(1), int(m.group(2)), m.group(3)
        if slane == "y":
            sn += 1
        x = f(self.r.get((sbank, sn), 0))
        if base == "flog2":
            r = math.log2(x) if x > 0 else (float("-inf") if x == 0 else float("nan"))
        elif base == "fexp2":
            r = math.pow(2.0, x)
        else:
            r = math.inf if x == 0 else 1.0 / math.sqrt(x) if x > 0 else float("nan")
        self.r[(dbank, dn)] = b(r)

    def falu_operand(self, o):
        """a class 0x01 operand: (bank, first register, negate, abs)"""
        o = o.strip()
        neg = absf = False
        while o.startswith("-") or o.startswith("|"):
            if o.startswith("-"):
                neg, o = not neg, o[1:]
            else:
                absf, o = True, o[1:]
        m = re.match(r"([a-z]+)(\d+)(\.x)?$", o.rstrip("|"))
        if not m:
            raise NotImplementedError("class 0x01 operand " + o)
        return m.group(1), int(m.group(2)), m.group(3) is not None, neg, absf

    def falu_read(self, bank, n, neg, absf):
        v = self.r.get((bank, n))
        if v is None:
            raise KeyError(f"read of {bank}{n} before a write")
        x = f(v)
        if absf:
            x = abs(x)
        return -x if neg else x

    def falu2(self, base, a, fl, st):
        """class 0x01 over a pair (usse2-isa.md "The vector form of class 0x01"): srcb
        (a[2]) is a four-register run from its pair, each lane picking one of the four
        (lane 0's select l15-16, lane 1's l18 (no .x) and l19); the addend slot (a[1])
        reads per lane, or with h14 clear the one register h12 picks; h4 and h6 are
        the addend's and srcb's abs, h7-8 the write mask"""
        if base == "frcp":
            for lane_i in range(2):
                x = self.pair_lane(a[1], lane_i)
                self.pair_dst(a[0], lane_i, b(math.inf if x == 0 else 1.0 / x), mask=True)
            return
        dst, sa = a[0], a[1]
        sb = a[2] if len(a) > 2 else None
        abank, an, ax, aneg, aabs = self.falu_operand(sa)
        aabs |= fl.get("h4", "0") == "1"
        scalar_a = fl.get("h14", "1") == "0"
        a_lane = int(fl.get("h12", "0"))
        mask = int(fl.get("h7_8", str(FALU_WMASK_BOTH)))
        # (ffrc's word that ran has h9_11 = 7 over a pair, the compiler's S2_FFRC_C01_*: not four
        # lanes into an internal register)
        four = fl.get("h9_11") in I_FOUR_H9_11 and base != "ffrc"
        acode = (int(fl.get("h12", "0")) | int(fl.get("h13", "0")) << 1 |
                 int(fl.get("h14", "1")) << 2 | int(fl.get("h15", "0")) << 3)
        ak = self.ireg(abank, an)
        if sb is not None:
            bbank, bn, bx, bneg, babs = self.falu_operand(sb)
            babs |= fl.get("h6", "0") == "1"
            l15 = int(fl.get("l15_17", "0"))
            l19 = int(fl.get("l19_21", "0"))
            if l15 > FALU_SEL_MAX or l19 & 2:
                raise NotImplementedError("class 0x01 third select bits (l17, l20)")
            sel = (l15, (0 if bx else 1) | ((l19 & FALU_L19_LANE1_HIGH_FLAG) << 1),
                   (l19 >> 2) | int(fl.get("h2", "1")) << 1,
                   int(fl.get("h18", "1")) | int(fl.get("h21", "1")) << 1)
            bk = self.ireg(bbank, bn)
        out, reads = [], []
        for lane_i in range(DOT_LANES if four else 2):
            if not four and not (mask >> lane_i) & 1:
                continue
            if ak is not None:
                if acode < FALU_ADDEND_CODE_BROADCASTS:
                    al = acode
                elif acode in FMAD_FOUR_CODES:
                    al = FMAD_FOUR_CODES[acode][lane_i]
                else:
                    raise NotImplementedError(f"class 0x01 addend code {acode}")
                x = f(self.iread(ak, al))
                x = abs(x) if aabs else x
                x = -x if aneg else x
            else:
                if lane_i >= 2 and not scalar_a:
                    raise NotImplementedError("class 0x01 four lanes from a register run addend")
                ra = an + (a_lane if scalar_a else (0 if ax else lane_i))
                reads.append((lane_i, (abank, ra)))
                x = self.falu_read(abank, ra, aneg, aabs)
            y = 0.0
            if sb is not None and bk is not None:
                y = f(self.iread(bk, sel[lane_i]))
                y = abs(y) if babs else y
                y = -y if bneg else y
            elif sb is not None:
                reads.append((lane_i, (bbank, bn + sel[lane_i])))
                y = self.falu_read(bbank, bn + sel[lane_i], bneg, babs)
            if base == "fmul":
                r = x * y
            elif base == "fadd":
                r = x + y
            elif base == "fsub":
                r = x - y
            elif base == "fmax":
                r = max(x, y)
            elif base == "fmin":
                r = min(x, y)
            elif base == "ffrc":
                r = x - math.floor(x) if math.isfinite(x) else x
            out.append((lane_i, b(r)))
        if four:
            m = re.match(r"r(\d+)$", dst.strip())
            k = self.ireg("r", int(m.group(1))) if m else None
            if k is None:
                raise NotImplementedError("class 0x01 four lanes into " + dst)
            self.iv[k] = [v for _, v in out]
            self.iv_clobbered.discard(k)
            return
        # a lane reading the register the other lane writes: not measured, so not allowed
        dm = re.match(r"([a-z]+)(\d+)", dst.strip())
        written = {(dm.group(1), int(dm.group(2)) + lane_i) for lane_i, _ in out}
        if any(rd in written and rd != (dm.group(1), int(dm.group(2)) + lane_i) for lane_i, rd in reads):
            raise SimError("class 0x01 lane reads a register the other lane writes")
        for lane_i, v in out:
            self.pair_dst(dst, lane_i, v, mask=True)

    def fma_op(self, a, fl, st):
        dst, sa, sb, sc = a[0], a[1], a[2], a[3]
        # a lane reading the register the other lane writes: not measured, so not allowed (the
        # compiler's s2_inplace_lane_clash keeps such a word out of its in-place placement)
        dm = re.match(r"([a-z]+)(\d+)(?:\.(x|y|_))?$", dst.strip())
        if dm:
            lanes = [lane_i for lane_i in range(2) if dm.group(3) in (None, "xy"[lane_i])]
            written = {(dm.group(1), int(dm.group(2)) + lane_i) for lane_i in lanes}
            for lane_i in lanes:
                for o in (sa, sb, sc):
                    rd = self.pair_lane_reg(o, lane_i)
                    if rd in written and rd != (dm.group(1), int(dm.group(2)) + lane_i):
                        raise SimError("fma lane reads a register the other lane writes")
        # .vy on a product source (the vec form with its select, usse2-isa.md "fma on hardware"
        # F24-F29, F35-F41): lane 0 reads the pair's second register; lane 1 reads zero through
        # sela (srca) and its own register through selb (srcb). The addend has no select
        def vy(o):
            return re.search(r"\.vy\|?$", o.strip()) is not None

        def as_y(o):
            return re.sub(r"\.vy(\|?)$", r".y\1", o.strip())

        if vy(sc):
            raise NotImplementedError("fma addend .vy")
        lanes_written = [lane_i for lane_i in range(2) if not dm or dm.group(3) in (None, "xy"[lane_i])]
        out = []
        for lane_i in range(2):
            if vy(sa) and lane_i == 1:
                if lane_i in lanes_written:
                    raise SimError("fma srca .vy: lane 1 reads zero (not a compiler form)")
                continue
            x = self.pair_lane(as_y(sa) if vy(sa) else sa, lane_i)
            y = self.pair_lane(as_y(sb) if vy(sb) else sb, lane_i)
            z = self.pair_lane(sc, lane_i)
            out.append((lane_i, b(f(b(x * y)) + z)))
        for lane_i, v in out:
            self.pair_dst(dst, lane_i, v, mask=True)

    def clobber_iregs(self):
        """a texture sample overwrites the internal registers i0-i3 (hardware,
        a tablet run of 2026-12-18)"""
        self.iv.clear()
        self.iv_clobbered.update(range(INTERNAL_REGS))

    def smp(self, a, fl=None):
        """a texture read, for comparing two programs only: the texel is a fixed hash of
        the coordinate pair's and the state words' bits (no texture is modeled). h12-15 is the
        return format (hardware 2026-12-18): 0 or 4 the hash as one register of packed bytes,
        12 four F32 registers holding its bytes' values 0-255 (byte k in register k), 8 two
        registers of F16 pairs of the same (bytes 0, 1 in the first); F32 with T3 b31 on the
        state (its fourth word) the values over 255, 0-1. A sample also overwrites
        the internal registers i0-i3."""
        m = re.match(r"([a-z]+)(\d+)$", a[1].strip())
        s = re.match(r"([a-z]+)(\d+)$", a[2].strip())
        if not m or not s:
            raise NotImplementedError("smp " + ", ".join(a))
        h = SMP_HASH_SEED
        for bank, n, k in ((m.group(1), int(m.group(2)), 2), (s.group(1), int(s.group(2)), 4)):
            for j in range(k):
                h = ((h ^ self.r.get((bank, n + j), 0)) * SMP_HASH_MUL) & M32
        ret = int((fl or {}).get("h12_15", "0"), 0)
        t3 = self.r.get((s.group(1), int(s.group(2)) + SMP_STATE_T3), 0)
        unorm = U8_UNORM_MAX if t3 & SMP_T3_UNORM_FLAG else 1.0
        byte = [(h >> (8 * k)) & 0xff for k in range(4)]
        if ret == SMP_RETURN_F32:
            for k in range(4):
                self.wr(a[0], b(float(byte[k]) / unorm), k)
        elif ret == SMP_RETURN_F16:
            for k in range(2):
                self.wr(a[0], h16(float(byte[2 * k])) | h16(float(byte[2 * k + 1])) << 16, k)
        else:
            self.wr(a[0], h)
        self.clobber_iregs()

    def movi(self, a):
        """class 0x08's move into an internal register (usse2-isa.md "The dot products on
        hardware"): lanes x, y from the first pair, z, w from the second, each output lane
        picking one of the four by its select; the mask suffix names the lanes written."""
        m = re.match(r"i(\d+)(?:\.([xyzw]+))?$", a[0].strip())
        if not m:
            raise NotImplementedError("movi dst " + a[0])
        n, mask = int(m.group(1)), m.group(2) or LANE_NAMES
        m = re.match(r"([a-z]+)(\d+)\.([xyzw]{4})$", a[1].strip())
        m2 = re.match(r"([a-z]+)(\d+)$", a[2].strip())
        if not m or not m2:
            raise NotImplementedError("movi src " + a[1] + ", " + a[2])
        xb, xn, swz = m.group(1), int(m.group(2)), m.group(3)
        zb, zn = m2.group(1), int(m2.group(2))
        lanes = [self.r.get((xb, xn)), self.r.get((xb, xn + 1)), self.r.get((zb, zn)),
                 self.r.get((zb, zn + 1))]
        iv = self.iv.setdefault(n, [0] * DOT_LANES)
        self.iv_clobbered.discard(n)
        for k, ch in enumerate(swz):
            if LANE_NAMES[k] not in mask:
                continue
            v = lanes[LANE_NAMES.index(ch)]
            if v is None:
                raise KeyError("movi reads a register before a write")
            iv[k] = v

    def ireg(self, bank, n):
        """the internal register a pair-numbered operand names (r120 + 2k is ik), else None"""
        if bank == "r" and n >= I_PAIR_FIRST_REG:
            return (n - I_PAIR_FIRST_REG) // 2
        return None

    def ivec(self, k, who):
        """internal register k's lanes, None before a write; a read of one phase 0 wrote,
        after the phase change, fails"""
        iv = self.iv.get(k)
        if iv is None and k in self.i_lost:
            raise SimError(f"word {self.pc}: {who} reads i{k}, written before the phase change "
                           f"(not known to survive it)")
        return iv

    def iread(self, k, lane):
        iv = self.ivec(k, "a read")
        if iv is None:
            if k in self.iv_clobbered:
                raise SimError(f"word {self.pc}: read of internal register i{k} after a "
                               "sample clobbered it")
            raise KeyError(f"a read of i{k} before a write")
        return iv[lane]

    def fmad4(self, a, fl, form="fmad4"):
        """class 0x03's staged multiply-add into a pair (usse2-isa.md, "Class 0x03 with
        h20-21 = 3"; the o0 probes): dst = A * B + C, A a four-register run from its pair,
        B and C internal registers, each source's code picking the two lanes
        (FMAD_PAIR_CODES). The two-source forms ("Class 0x03 width 2" and "width 6";
        oracle): fmul4 is A * B (width 6), fadd4 A + C (width 2), into an internal
        register over the lanes h7-8 and h9-10 give (C03_LANE_MASK_*)."""
        def operand(o):
            o = o.strip()
            neg = o.startswith("-")
            o = o.lstrip("-")
            absf = o.startswith("|")
            m = re.match(r"\|?([a-z]+)(\d+)\.p(\d+)\|?$", o)
            if not m:
                raise NotImplementedError("fmad4 operand " + o)
            code = int(m.group(3))
            codes = FMAD_FOUR_CODES if four else FMAD_PAIR_CODES
            if code not in codes:
                raise NotImplementedError(f"fmad4 code {code}")
            bank, n = m.group(1), int(m.group(2))
            k = self.ireg(bank, n)
            if k is not None:
                bank, n = "i", k
            return bank, n, codes[code], neg, absf

        def lane(src, lane_i):
            bank, n, lanes, _, absf = src
            if bank == "i":
                iv = self.ivec(n, "fmad4")
                if iv is None:
                    if n in self.iv_clobbered:
                        raise SimError(f"word {self.pc}: fmad4 reads i{n} after a sample "
                                       "clobbered it")
                    raise KeyError("fmad4 reads an internal register before a move")
                v = iv[lanes[lane_i]]
            else:
                v = self.r.get((bank, n + lanes[lane_i]))
                if v is None:
                    raise KeyError(f"fmad4 reads {bank}{n + lanes[lane_i]} before a write")
            return abs(f(v)) if absf else f(v)

        four = form != "fmad4" or fl.get("h9_10") == "3"
        if form != "fmad4":
            return self.c03_two(a, fl, form, operand, lane)
        sa, sb, sc = operand(a[1]), operand(a[2]), operand(a[3])
        out = []
        for lane_i in range(DOT_LANES if four else 2):
            p = f(b(lane(sa, lane_i) * lane(sb, lane_i)))
            if sa[3]:
                p = -p
            c = lane(sc, lane_i)
            out.append(b(p + (-c if sc[3] else c)))
        if four:
            m = re.match(r"r(\d+)$", a[0].strip())
            k = self.ireg("r", int(m.group(1))) if m else None
            if k is None:
                raise NotImplementedError("fmad4 four lanes into " + a[0])
            self.iv[k] = out
            self.iv_clobbered.discard(k)
            return
        for lane_i in range(2):
            self.pair_dst(a[0], lane_i, out[lane_i], mask=True)

    def c03_two(self, a, fl, form, operand, lane):
        """fmul4 dst, A, B and fadd4 dst, A, C (fmad4's helpers read the operands): A * B
        with A's negate the product's, or A + C with each source's own; the lanes the mask
        names (x, y from the destination's .x/.y, z and w from h9_10) written into the
        internal register the destination names, the others kept."""
        sa, sx = operand(a[1]), operand(a[2])
        dst = a[0].strip()
        m = re.match(r"r(\d+)(?:\.([xy]))?$", dst)
        k = self.ireg("r", int(m.group(1))) if m else None
        if k is None:
            raise NotImplementedError(form + " into " + dst)
        mask = C03_LANE_MASK_XY if not m.group(2) else (
            C03_LANE_MASK_X if m.group(2) == "x" else C03_LANE_MASK_Y)
        mask |= int(fl.get("h9_10", "0")) << C03_LANE_MASK_XY_BITS
        old = self.iv.get(k) or [None] * DOT_LANES
        out = list(old)
        for lane_i in range(DOT_LANES):
            if not mask & (1 << lane_i):
                continue
            x = lane(sa, lane_i)
            if sa[3]:
                x = -x
            y = lane(sx, lane_i)
            if form == "fmul4":
                out[lane_i] = b(x * y)
            else:
                out[lane_i] = b(x + (-y if sx[3] else y))
        self.iv[k] = out
        self.iv_clobbered.discard(k)

    def fdp(self, base, a):
        """the dot products: A's four lanes are a pair and the next one, each product
        taking A's lane by its select (0 reads zero) and the internal register's lane by
        the order; the sum goes to the masked lanes of the destination pair."""
        dst, sa, sb = a[0], a[1].strip(), a[2].strip()
        neg = sa.startswith("-")
        sa = sa.lstrip("-")
        aabs = sa.startswith("|")
        m = re.match(r"\|?([a-z]+)(\d+)\.([xyzw0]{4})\|?$", sa)
        if not m:
            raise NotImplementedError("fdp A " + sa)
        ab, an, sel = m.group(1), int(m.group(2)), m.group(3)
        babs = sb.startswith("|")
        m = re.match(r"\|?i(\d+)\.([xyzw]{4})\|?$", sb)
        if not m:
            raise NotImplementedError("fdp B " + sb)
        bi = int(m.group(1))
        iv, order = self.ivec(bi, "fdp"), m.group(2)
        if iv is None:
            if bi in self.iv_clobbered:
                raise SimError(f"word {self.pc}: fdp reads i{bi} after a sample clobbered it")
            raise KeyError("fdp reads an internal register before a move")
        total = 0.0
        for k in range(DOT_LANES if base == "fdp4" else DOT3_LANES):
            if sel[k] == "0":
                continue
            v = self.r.get((ab, an + LANE_NAMES.index(sel[k])))
            if v is None:
                raise KeyError(f"fdp reads {ab}{an + LANE_NAMES.index(sel[k])} before a write")
            x = abs(f(v)) if aabs else f(v)
            y = f(iv[LANE_NAMES.index(order[k])])
            total += x * (abs(y) if babs else y)
        if neg:
            total = -total
        for lane_i in range(2):
            self.pair_dst(dst, lane_i, b(total), mask=True)

    def color_pck(self, a):
        dst, s1, s2 = a[0], a[1], a[2]
        m = re.match(r"([a-z]+)(\d+)(?:\.([xyzw]{4}))?$", s1.strip())
        if not m:
            raise NotImplementedError("color pck src " + s1)
        bank1, n1, swz = m.group(1), int(m.group(2)), m.group(3) or "xyzw"
        m2 = re.match(r"([a-z]+)(\d+)$", s2.strip())
        if not m2:
            raise NotImplementedError("color pck src2 " + s2)
        bank2, n2 = m2.group(1), int(m2.group(2))
        lanes = [self.r.get((bank1, n1)), self.r.get((bank1, n1 + 1)),
                 self.r.get((bank2, n2)), self.r.get((bank2, n2 + 1))]
        out = 0
        for k, ch in enumerate(swz):
            v = lanes["xyzw".index(ch)]
            if v is None:
                raise KeyError("color pck uninit lane")
            self.color.append(v)
            x = f(v)
            if not math.isfinite(x):
                u = 0
            else:
                u = int(math.floor(x * 255.0 + 0.5))
                u = max(0, min(255, u))
            out |= u << (8 * k)
        dm = re.match(r"([a-z]+)(\d+)$", dst.strip())
        self.r[(dm.group(1), int(dm.group(2)))] = out & M32

    @staticmethod
    def cond(c, r):
        sgn, zero = r
        return {"lt": sgn and not zero, "le": sgn or zero, "eq": zero, "ne": not zero,
                "gt": not sgn and not zero, "ge": not sgn or zero, "neg": sgn,
                "pos": not sgn}[c]

    def pck(self, dst, src, a, fl):
        vals = []
        for o in a[1:3]:
            v, neg, absf, lane, imm = self.rd(o)
            if src == "f32":
                vals.append(f(v))
            elif src in ("u16", "s16"):
                h = (v >> (16 * (lane // 2))) & 0xffff
                if src == "s16" and h >> 15:
                    h -= 0x10000
                vals.append(float(h))
            else:
                raise NotImplementedError(src)
        if dst == "f32":
            x = vals[0]
            if src == "f32" and "rint" in fl:
                rnd = fl.get("rnd", "nearest")
                x = {"zero": math.trunc, "down": math.floor, "up": math.ceil,
                     "nearest": lambda v: round(v)}[rnd](x) if math.isfinite(x) else x
            self.wr(a[0], b(float(x)))
        elif dst in ("u16", "s16"):
            out = 0
            for i, x in enumerate(vals):
                x = round(x)  # nearest-even (hardware, hwt_p4, s16)
                if dst == "u16":
                    x = min(max(x, 0), 0xffff)
                else:
                    x = min(max(x, -0x8000), 0x7fff) & 0xffff
                out |= x << (16 * i)
            self.wr(a[0], out)
        else:
            raise NotImplementedError(dst)


def disasm(code, disasm_tool):
    words = b""
    for line in open(code):
        hi, lo = line.split()
        words += struct.pack("<II", int(lo, 16), int(hi, 16))
    out = subprocess.run([disasm_tool, "/dev/stdin"], input=words, capture_output=True, check=True)
    return [l for l in out.stdout.decode().splitlines() if l.strip()]


# a self-test whose pixel the kill must kill
KILLED = "killed"

SELF_TESTS = [
    # (name, program, the value o0 must hold, or None: the run must fail)
    # a read's return formats: one packed register, four F32 bytes, two F16 pairs
    ("smp packed", ["smp.2d pa0, pa0, sa0", "wdf", "or o0, pa0, #0"], smp_hash([0, 0, 0x1000, 0, 0, 0])),
    ("smp f32 byte 2", ["smp.2d pa0, pa0, sa0 [h12_15=12]", "wdf", "or o0, pa2, #0"],
     b(float(smp_hash([0, 0, 0x1000, 0, 0, 0]) >> 16 & 0xff))),
    # the coordinate and the F32 texel in temporaries, as a compiler may place its reads
    # (hardware 2026-12-18: sm_jelly's CHECK pixels with smp.2d r0, r0 and smp.2d r4, r4)
    ("smp f32 into temporaries", ["smp.2d r4, r4, sa0 [h12_15=12]", "wdf", "or o0, r6, #0"],
     b(float(smp_hash([0, 0, 0x1000, 0, 0, 0]) >> 16 & 0xff))),
    ("smp f16 bytes 2, 3", ["smp.2d pa0, pa0, sa0 [h12_15=8]", "wdf", "or o0, pa1, #0"],
     h16(float(smp_hash([0, 0, 0x1000, 0, 0, 0]) >> 16 & 0xff)) |
     h16(float(smp_hash([0, 0, 0x1000, 0, 0, 0]) >> 24)) << 16),
    # T3 b31 on the state: the F32 texel normalized, 0-1 (hardware 2026-12-19)
    ("smp f32 normalized by T3 b31", ["limm r3, #0x80000000", "smp.2d pa0, pa0, r0 [h12_15=12]",
                                     "wdf", "or o0, pa2, #0"],
     b(float(smp_hash([0, 0, 0, 0, 0, 0x80000000]) >> 16 & 0xff) / 255.0)),
    # fract over a pair with h9_11 = 7, the word that ran (the compiler's S2_FFRC_*): a pair, not
    # four lanes into an internal register (2026-12-19)
    ("ffrc pair h9_11=7", ["limm r0, #0x40200000", "limm r1, #0x3fc00000",
                           "ffrc r2, r0, r0 [h2=0 h9_11=7]", "or o0, r3, #0"], b(0.5)),
    ("store, load, wait", ["limm r1, #0x1234", "st.l.d sa0, #2, r1", "ld.l.d r2, sa0, #2",
                           "wdf", "or o0, r2, #0"], 0x1234),
    ("no wait", ["limm r1, #5", "st.l.d sa0, #0, r1", "ld.l.d r2, sa0, #0",
                 "or o0, r2, #0"], None),
    ("wait on the other channel", ["limm r1, #5", "st.l.d sa0, #0, r1",
                                   "ld.l.d r2, sa0, #0 [drc=1]", "wdf", "or o0, r2, #0"], None),
    ("both channels", ["limm r1, #3", "limm r2, #4", "st.l.d sa0, #0, r1 [rpt=2]",
                       "ld.l.d r4, sa0, #0 [drc=0]", "ld.l.d r6, sa0, #1 [drc=1]",
                       "wdf [drc=1]", "or r8, r6, #0", "wdf [drc=0]", "or r9, r4, #0",
                       "xor o0, r8, r9"], 7),
    ("a repeated load waits for every register", ["limm r1, #9", "limm r2, #6",
                                                  "st.l.d sa0, #0, r1 [rpt=2]",
                                                  "ld.l.d r4, sa0, #0 [rpt=2]",
                                                  "wdf", "xor o0, r4, r5"], 15),
    ("write over a pending load", ["ld.l.d r2, sa0, #0", "limm r2, #1", "wdf"], None),
    ("end with a load pending", ["ld.l.d r2, sa0, #0", "limm o0, #1"], None),
    ("store from a pending register", ["ld.l.d r2, sa0, #0", "st.l.d sa0, #1, r2",
                                       "wdf"], None),
    # fma's selects (F24-F29): .vy on srca and srcb, lane 0 alone written, reads r1 = 3 for both
    # (3 * 3 + 0.5); srca .vy into lane 1 reads zero, which no compiler word does
    ("fma .vy into lane 0", ["limm r0, #0x40000000", "limm r1, #0x40400000",
                             "limm r2, #0x3f000000", "limm r4, #0", "limm r5, #0",
                             "fma r4.x, r0.vy, r0.vy, r2.x", "or o0, r4, #0"], 0x41180000),
    ("fma srca .vy into lane 1", ["limm r0, #0x40000000", "limm r1, #0x40400000",
                                  "limm r2, #0x3f000000", "fma r4, r0.vy, r0, r2.x",
                                  "or o0, r5, #0"], None),
    # fma written over its own operands, lane by lane (2 * 2 + 2, 3 * 3 + 3); a lane reading the
    # register the other lane writes is refused (not measured)
    ("fma in place", ["limm r0, #0x40000000", "limm r1, #0x40400000", "fma r0, r0, r0, r0",
                      "or o0, r1, #0"], 0x41400000),
    ("fma lane reads the other lane's write", ["limm r0, #0x3f800000", "limm r1, #0x40000000",
                                                "fma r0, r0.x, r0, r0", "or o0, r1, #0"], None),
    # a bitwise repeat steps the destination and the register source together
    ("or repeat", ["limm r1, #3", "limm r2, #4", "or r5, r1, #0 [rpt=2]", "or o0, r6, #0"], 4),
    ("or repeat, an immediate source stays", ["limm r1, #1", "limm r2, #2",
                                               "or r5, r1, #8 [rpt=2]", "or o0, r6, #0"], 10),
    # (1, 2, 3, 4) . (4, 3, 2, 1) = 20; the move's selects reverse the second vector
    ("dot of four", ["limm r0, #0x3f800000", "limm r1, #0x40000000", "limm r2, #0x40400000",
                     "limm r3, #0x40800000", "movi i0, r0.wzyx, r2",
                     "fdp4 r4.x, r0.xyzw, i0.xyzw", "or o0, r4, #0"], 0x41a00000),
    # (1, 2, 3) . (1, 2, 3) = 14, the fourth product left out
    ("dot of three", ["limm r0, #0x3f800000", "limm r1, #0x40000000", "limm r2, #0x40400000",
                      "limm r3, #0x40800000", "movi i0, r0.xyzw, r2",
                      "fdp3 r4.x, r0.xyzw, i0.xyzw", "or o0, r4, #0"], 0x41600000),
    # a select of 0 reads zero: 2 * 2 + 4 * 4 = 20
    ("dot with a zero select", ["limm r0, #0x3f800000", "limm r1, #0x40000000",
                                "limm r2, #0x40400000", "limm r3, #0x40800000",
                                "movi i0, r0.xyzw, r2", "fdp4 r4.x, -r0.0y0w, i0.xyzw",
                                "or o0, r4, #0"], 0xc1a00000),
    # class 0x01 over r0-r3 = 1, 2, 3, 4 and r4, r5 = 10, 20 (the hardware probes' values)
] + [(name, ["limm r0, #0x3f800000", "limm r1, #0x40000000", "limm r2, #0x40400000",
             "limm r3, #0x40800000", "limm r4, #0x41200000", "limm r5, #0x41a00000",
             "limm r6, #0x42c60000", "limm r7, #0x42c60000"] + op.split("; ") +
            ["or o0, " + rd + ", #0"], want)
     for name, op, rd, want in [
    ("falu select w, then z", "fadd r6, r4, r0.x [l15_17=3 l19_21=1]", "r7", 0x41b80000),
    ("falu select w, from the next pair", "fadd r6, r4, r2.x [l15_17=3]", "r6", 0x41f00000),
    ("falu scalar addend", "fadd r6, r4, r0 [h12=1 h14=0]", "r6", 0x41a80000),
    ("falu abs addend", "fsub r6, r0, r4; fadd r6, r6, r0 [h4=1]", "r6", 0x41200000),
    ("falu abs srcb", "fsub r0, r0, r4; fadd r6, r4, r0.x [h6=1]", "r7", 0x41e80000),
    ("falu mask keeps lane 1", "fadd r6, r4, r0 [h7_8=1]", "r7", 0x42c60000),
    # the four-lane forms into an internal register (r120 + 2n in a pair field): i0 = 10 * r0-r3,
    # then 10 + its lane w; class 0x03's i1 = r0-r3 * i0 + i0, then its w + its x
    ("falu four lanes into i0", "fmul r120, r4, r0 [h9_11=7 h14=0]; "
     "fadd r6, r4, r120 [l15_17=3 h14=0]", "r6", 0x42480000),
    ("fmad4 four lanes into i1", "fmul r120, r4, r0 [h9_11=7 h14=0]; "
     "fmad4 r122, r0.p4, i0.p4, i0.p4 [h9_10=3 h11=1]; "
     "fadd r6, r122, r122 [h12=1 h13=1 h14=0]", "r6", 0x435c0000),
    # the two-source class 0x03 forms over xyz into i1 (oracle): its z, then 10 + it
    ("fmul4 xyz into i1", "fmul r120, r4, r0 [h9_11=7 h14=0]; "
     "fmul4 r122, r0.p4, i0.p4 [h9_10=1 h11=1]; fadd r6, r4, r122 [l15_17=2 h14=0]", "r6",
     0x42c80000),
    ("fadd4 xyz into i1", "fmul r120, r4, r0 [h9_11=7 h14=0]; "
     "fadd4 r122, r0.p4, i0.p4 [h9_10=1 h11=1]; fadd r6, r4, r122 [l15_17=2 h14=0]", "r6",
     0x422c0000),
    ("fadd4 negated C", "fmul r120, r4, r0 [h9_11=7 h14=0]; "
     "fadd4 r122, r0.p4, -i0.p4 [h9_10=1 h11=1]; fadd r6, r4, r122 [l15_17=2 h14=0]", "r6",
     0xc1880000),
]] + [(name, ["limm r0, #0x3f800000", "limm r1, #0x40000000", "limm r2, #0x40400000",
             "limm r3, #0x40800000", "limm r6, #0x42c60000", "limm r7, #0x42c60000",
             "movi i0, r0.xyzw, r2", "movi i1, r2.xyzw, r0", op, "or o0, " + rd + ", #0"], want)
     for name, op, rd, want in [
    # class 0x03's multiply-add over A = r0-r3 = 1, 2, 3, 4, i0 = 1, 2, 3, 4 and
    # i1 = 3, 4, 1, 2 (the hardware probes' values)
    ("fmad4 lane 0", "fmad4 r6, r0.p4, i0.p4, i1.p4 [h11=1]", "r6", 0x40800000),
    ("fmad4 lane 1", "fmad4 r6, r0.p4, i0.p4, i1.p4", "r7", 0x41000000),
    ("fmad4 A broadcast w", "fmad4 r6, r0.p3, i0.p4, i1.p4", "r6", 0x40e00000),
    ("fmad4 negated addend", "fmad4 r6, r0.p4, i0.p4, -i1.p4", "r6", 0xc0000000),
    ("fmad4 negated product", "fmad4 r6, -r0.p4, i0.p4, i1.p4", "r6", 0x40000000),
    ("fmad4 B and C swapped", "fmad4 r6, r0.p4, i1.p4, i0.p4", "r7", 0x41200000),
    ("fmad4 mask keeps lane 1", "fmad4 r6.x, r0.p4, i0.p4, i1.p4", "r7", 0x42c60000),
    ("fmad4 mask writes lane 1", "fmad4 r6.y, r0.p4, i0.p4, i1.p4", "r7", 0x41000000),
]] + [(name, ["limm r0, #0x3f800000", "limm r1, #0x40000000", "limm r2, #0x40400000",
              "limm r3, #0x40800000", "movi i0, r0.xyzw, r2", "movi i1, r0.xxxx, r0"] + ops +
       ["or o0, r4, #0"], want)
      for name, ops, want in [
    # the tablet's o0 probes (2026-12-18, a tablet run of 2026-12-17): i8a, an fmad4 whose
    # destination is its own A reads all four lanes before it writes (lane z + 1 = 5)
    ("probe i8a: fmad4 dst = A", ["fmad4 r120, r120.p4, i1.p4, i1.p4 [h9_10=3 h11=1]",
                                  "fmad4 r4, r120.p2, i1.p0, i1.p0"], 0x40a00000),
    # i7a: the internal registers keep their values over a branch (3 * 1 + 1 = 4)
    ("probe i7a: i0 kept over a branch", ["br #2", "movi i0, r0.xxxx, r0",
                                          "fmad4 r4, r120.p2, i0.p0, i0.p0"], 0x40800000),
    # i14a: B = i2 (2.0) from l29 (3 * 2 + 1 = 7)
    ("probe i14a: fmad4 B = i2", ["movi i2, r0.yyyy, r0", "fmad4 r4, r0.p2, i2.p0, i1.p0"],
     0x40e00000),
]] + [
    # a sample overwrites i0-i3 (hardware, a tablet run of 2026-12-18): reading i0 after
    # it fails until a movi writes it again
    ("sample clobbers i0", ["limm r0, #0x3f800000", "limm r1, #0x40000000",
                            "limm r2, #0x40400000", "limm r3, #0x40800000",
                            "movi i0, r0.wzyx, r2", "smp r8, r2, sa0",
                            "fdp4 r4.x, r0.xyzw, i0.xyzw", "or o0, r4, #0"], None),
    ("sample clobber, movi rewrites i0", ["limm r0, #0x3f800000", "limm r1, #0x40000000",
                                          "limm r2, #0x40400000", "limm r3, #0x40800000",
                                          "movi i0, r0.wzyx, r2", "smp r8, r2, sa0",
                                          "movi i0, r0.wzyx, r2", "fdp4 r4.x, r0.xyzw, i0.xyzw",
                                          "or o0, r4, #0"], 0x41a00000),
    # bank 3 in a pair-numbered slot is not sa: refused unless USSE_SIM_B3_AS_SA=1
    ("bank 3 in a pair slot", ["limm r0, #0x3f800000", "or o0, r0, b3_10"],
     None if not B3_AS_SA else 0x3f800000),
] + [(name, ["phas.i #6, #1 [wait=1]", "limm r0, #" + x, "limm r2, #0x3f000000",
              "limm pa1, #0x55", "test.fsub.ge p1, r0, r2 [skipinv h12_15=8]",
              "(p1) atst8 pa0, pa0, sa3, sa4 [end]", "nop"] + phase1 +
       ["phas.i #0, #0 [end wait=7]", "limm o0, #0x99"], want)
      for name, x, phase1, want in [
    # a discarding program's two phases (usse2-isa.md "discard"): the keep test into p1, the
    # kill, phase 1 from the opening phas.i, the closing phas.i [end] the last word run.
    # A kept pixel runs phase 1 (the nop after the kill is not run: phase 1 is the next word)
    ("discard: kept, phase 1 runs", "0x3f800000", ["or o0, pa1, #0"], 0x55),
    # a killed pixel runs nothing after the kill
    ("discard: killed", "0x3e800000", ["or o0, pa1, #0"], KILLED),
    # pa survives the phase change; r and i are not known to: reading one fails
    ("discard: r read across the phases", "0x3f800000", ["or o0, r2, #0"], None),
    ("discard: r written again in phase 1", "0x3f800000", ["limm r2, #3", "or o0, r2, #0"], 3),
]] + [
    ("discard: kill with no phas.i", ["limm r0, #0", "test.fsub.ge p1, r0, r0",
                                      "(p1) atst8 pa0, pa0, sa3, sa4 [end]", "nop",
                                      "limm o0, #1"], None),
    ("discard: i read across the phases", ["phas.i #5, #1 [wait=1]", "limm r0, #0x3f800000",
                                           "movi i0, r0.xxxx, r0", "test.fsub.ge p1, r0, r0",
                                           "(p1) atst8 pa0, pa0, sa3, sa4 [end]",
                                           "fmad4 r4, r0.p2, i0.p0, i0.p0", "or o0, r4, #0",
                                           "phas.i #0, #0 [end wait=7]"], None),
]

def self_test():
    bad = 0
    for name, prog, want in SELF_TESTS:
        s = Sim({("sa", 0): 0x1000})
        try:
            s.run(prog)
            got = s.r[("o", 0)]
            if want == KILLED:
                ok, what = s.killed is True, "killed" if s.killed else "kept"
                bad += not ok
                print(f"{'ok  ' if ok else 'FAIL'} {name}: {what}")
                continue
            ok = want is not None and got == want
            what = hex(got)
        except SimError as e:
            ok = want is None
            what = f"fails: {e}"
        bad += not ok
        print(f"{'ok  ' if ok else 'FAIL'} {name}: {what}")
    # the vertex movi hazard (usse2-isa.md "The dot products on hardware"): a movi directly
    # after an ALU word, or whose reader does not come right after it, is flagged; a staged
    # run of movis with the reader after the run is allowed
    good = ["nop", "movi i0, r0.xyzw, r2", "fdp4 r4.x, r0.xyzw, i0.xyzw"]
    after_alu = ["fma r0, r1, r2, r3", "movi i0, r0.xyzw, r2",
                 "fdp4 r4.x, r0.xyzw, i0.xyzw"]
    late_reader = ["nop", "movi i0, r0.xyzw, r2", "nop",
                   "fdp4 r4.x, r0.xyzw, i0.xyzw"]
    staged = ["movi i0, r0.xyzw, r2", "movi i1, r0.xxxx, r0",
              "fmad4 r4, r0.p4, i0.p4, i1.p4"]
    for name, prog, want_hazards in (
            ("vertex movi: clean program", good, 0),
            ("vertex movi: follows an ALU word", after_alu, 1),
            ("vertex movi: reader not next", late_reader, 1),
            ("vertex movi: staged pair", staged, 0)):
        got = len(vertex_movi_hazards(prog))
        ok = got == want_hazards
        bad += not ok
        print(f"{'ok  ' if ok else 'FAIL'} {name}: {got} hazard(s)")
    try:
        Sim({("sa", 0): 0x1000}, vertex=True, strict=True).run(after_alu)
        ok, what = False, "ran"
    except SimError:
        ok, what = True, "fails"
    bad += not ok
    print(f"{'ok  ' if ok else 'FAIL'} vertex movi: --strict fails: {what}")
    # the internal-register deschedule hazard: every word over an internal value's life carries
    # a nosched bit (class 0x01's h11 in h9_11, class 0x03's h11, the others' nosched); a movi
    # run staging an fmad4 has none and is not flagged
    held = ["fmul r120, b3_14, pa8 [h9_11=7]", "fmul r0, b3_14, r120 [h9_11=4]",
            "or pa0, pa3, #0 [skipinv nosched]", "fmul r2, b3_14, r120",
            "fma r0.y, pa0.x, pa0.x, pa2.x"]
    gap_fma = ["fmul r120, b3_14, pa8 [h9_11=7]", "fma r0.y, pa0.x, pa0.x, pa2.x",
               "fmul r2, b3_14, r120"]
    gap_limm = ["fmad4 r122, b3_12.p0, i0.p17, i0.p4 [h9_10=3 h11=1]", "limm r4, #0x10",
                "fadd r124, r120, r122.x [h9_11=7]"]
    four_no_h11 = ["fmul r120, b3_14, pa8 [h9_11=3]", "fmul r2, b3_14, r120"]
    for name, prog, want_hazards in (
            ("ireg deschedule: every word held", held, 0),
            ("ireg deschedule: fma in a life", gap_fma, 1),
            ("ireg deschedule: limm in a life", gap_limm, 1),
            ("ireg deschedule: four-lane write without h11", four_no_h11, 1),
            ("ireg deschedule: staged movi run", staged, 0)):
        got = len(ireg_deschedule_hazards(prog))
        ok = got == want_hazards
        bad += not ok
        print(f"{'ok  ' if ok else 'FAIL'} {name}: {got} hazard(s)")
    # the line-end hazard: multi_arg_int_fragment as the tablet ran it wrong, one word on, and with
    # h11 on the word before the write
    filler = ["limm r4, #0x10"] * (INSTR_LINE_WORDS - 2)
    write = ["fmul r120, b3_0, pa0 [h9_11=7 h14=0]", "fmul pa0, b3_4, r120 [h9_11=4 h14=0]"]
    movi = ["movi i0, r0.xyzw, r2", "fdp4 r4.x, r0.xyzw, i0.xyzw"]
    for name, prog, want_hazards in (
            ("ireg line end: write ends a line", filler + ["fsub r2, r6, r2"] + write, 1),
            ("ireg line end: one word on", filler + ["nop", "fsub r2, r6, r2"] + write, 0),
            ("ireg line end: word before held",
             filler + ["fsub r2, r6, r2 [h9_11=4]"] + write, 0),
            ("ireg line end: movi after a plain nop", filler + ["nop"] + movi, 1),
            ("ireg line end: movi after a held nop", filler + ["nop [nosched]"] + movi, 0),
            ("ireg line end: movi one word on", filler + ["nop"] * 2 + movi, 0)):
        got = len(ireg_line_end_hazards(prog))
        ok = got == want_hazards
        bad += not ok
        print(f"{'ok  ' if ok else 'FAIL'} {name}: {got} hazard(s)")
    got = len(ireg_line_end_hazards(filler[1:] + ["nop"] + movi, vertex=True))
    bad += got != 1
    print(f"{'ok  ' if got == 1 else 'FAIL'} ireg line end: vertex movi, after the phas.i: {got} hazard(s)")
    # the cost model: nine fifths past a window of 36, tripled past 128 words
    for name, got, want in (
            ("cost fast", cost(100, 36, False), 100.0),
            ("cost slow window", cost(100, 40, False), 180.0),
            ("cost dependent fast", cost(100, 24, True), 100.0),
            ("cost dependent slow", cost(100, 28, True), 180.0),
            ("cost long", cost(129, 36, False), 387.0),
            ("cost three DOUTIs", cost(100, 36, False, 3), 100.0),
            ("cost four DOUTIs", cost(100, 36, False, 4), 101.0),
            ("cost four-lane words", cost(100, 24, True, 0, 5), 105.0),
            ("four-lane word", float(is_four_lane_word("fadd r122, r120, pa4 [h9_11=7 h18=0]")), 1.0),
            ("ffrc pair word", float(is_four_lane_word("ffrc r0, pa0, pa0 [h2=0 h9_11=7]")), 0.0)):
        ok = abs(got - want) < 1e-9
        bad += not ok
        print(f"{'ok  ' if ok else 'FAIL'} {name}: {got:g}")
    return bad


CONST_FMT_F32 = 1  # sgx_const_map.fmt: a uniform component
CONST_FMT_LITERAL = 0x11  # a literal: the record's value


def read_consts(path):
    """a program's constant map (the PC harness's .consts: "base N", then "k slot fmt value"
    lines): its sa base and records"""
    base, recs = 0, []
    for line in open(path):
        w = line.split()
        if w[0] == "base":
            base = int(w[1])
        else:
            recs.append(tuple(int(x) for x in w))
    return base, recs


def place_consts(regs, consts, uniform):
    """regs with a program's sa as its constant map places them: each uniform component's
    value (uniform[k], the same for both programs) and each literal"""
    regs = dict(regs)
    base, recs = consts
    for k, slot, fmt, value in recs:
        if fmt == CONST_FMT_F32:
            regs[("sa", base + slot)] = uniform.setdefault(k, regs[("sa", base + slot)])
        elif fmt == CONST_FMT_LITERAL:
            regs[("sa", base + slot)] = value & M32
    return regs


def compare(code_a, code_b, disasm_tool, runs, seed, outs, consts=(None, None)):
    """run two programs (one spilled, one not) on the same random inputs; the
    outputs must agree and neither may fail the memory model. With the programs'
    constant maps, each uniform component and literal is where its program reads it."""
    import random
    rnd = random.Random(seed)
    seen = set()
    la, lb = disasm(code_a, disasm_tool), disasm(code_b, disasm_tool)
    maps = [read_consts(c) if c else None for c in consts]
    for n in range(runs):
        regs = {}
        for bank in ("pa", "sa"):
            for k in range(RANDOM_INPUT_REGS):
                regs[(bank, k)] = b(rnd.uniform(-RANDOM_INPUT_RANGE, RANDOM_INPUT_RANGE))
        res = []
        uniform = {}
        for lines, cm in ((la, maps[0]), (lb, maps[1])):
            s = Sim(place_consts(regs, cm, uniform) if cm else regs)
            s.run(lines)
            res.append([s.r[("o", k)] for k in outs] + s.color)
        seen.add(tuple(res[0]))
        if res[0] != res[1]:
            print(f"run {n}: outputs differ: {[hex(v) for v in res[0]]} {[hex(v) for v in res[1]]}")
            return 1
    # (an equality test of random values: one output whatever the programs do)
    print(f"{runs} runs agree" + (", one output" if len(seen) == 1 else ""))
    return 0


# The cost notes: what the tablet measured of a pixel program's time (no timing is modeled,
# only this estimate; the compiler's s2_cost is the same model). From the register sweep
# (a tablet run of 2026-12-17, r3/r4/s3): time follows the words, about 0.4 ms a word up to a
# window of 36 registers and 0.72 from 40 to 56. The window-slope check (w1-p24-*: the same
# program at windows 32, 36, 40 and 44 took 27.9, 24.6, 43.0 and 42.2 ms) puts the step past
# 36, and the iregs results (r06 80 words at a window of 40, 56.6 ms against 99 words at 32,
# 40.6 ms; r07 89 words at 44, 69.7 ms against 116 words at 36, 44.4 ms) fit a factor of nine
# fifths (mean 0.41 ms a word fast, 0.74 slow). Past about 128 words a word costs 1.6 to 3
# times as much again, whatever the window (an instruction fetch or cache limit, probable). A
# program with dependent texture reads (smp then wdf) slows past a window of 24 instead: the
# desktop blur ran 0.63 ms a word at 24 and 1.12 at 28 (r5, r6, s6). Relative units.
# Iterating (a tablet run of 2026-12-18, sm_jelly variants at 2048x1536): one to three DOUTIs
# cost the same whatever their components (a vec2 and a vec4, one and three of them, all within
# 0.1 ms), and a fourth costs about one word (1.3 ms, with a word 1.2 to 1.4 ms in that scene).
# A component left out of a DOUTI saves nothing; one DOUTI fewer past three saves a word.
# Four lanes (a tablet run of 2026-12-19, sm_jelly at 2048x1536): a class 0x01 word over four
# lanes of an internal register costs about two words. The dependent read's sums as five
# four-lane words took 55.5 ms of 3D a frame at 19 words against 48.3 ms at 19 (pair words, the
# sums in dead pa): 1.35 ms more a four-lane word, a word there being 1.2-1.4 ms. The wait's h11
# before such a word saved 0.4 ms (55.9 without it); the nop before the sample cost nothing
# measurable (48.3 with, 48.8 without). Again on jg2 a5 (a tablet run of 2026-12-19, res-f,
# iregskeep): three class 0x01 four-lane words at 18 words took 49.98 ms against 43.35 at 17 pair
# words, about 1.8 ms more a four-lane word past its word (1.3 ms). The class 0x03 width 2 and 6
# words (c03four) cost about as much (51.1 ms at 19 words, one of them class 0x01) and gave a wrong
# color, so no four-lane form is a single word yet.
# 2026-12-18 (vec w1, i2): the same program (regtime p24) with only its window padded ran 27.9,
# 24.6, 43.0 and 42.2 ms at 32, 36, 40 and 44, so the step past 36 is the window field's own
# (x1.55-1.75; r06 and r07 went 0.71-0.78 ms a word at 40-44 to 0.38-0.41 at 32-36 under iregs).
# But t28, with one dependent read, stayed at 80-91 ms from 36 to 48: the doubling past 36 is not
# seen on top of the dependent-read step there, which this model (and s2_cost) still apply. Open.
COST_FAST_WINDOW_REGS = 36
COST_TEX_FAST_WINDOW_REGS = 24
COST_SLOW_WINDOW_MUL = 9 / 5
COST_TEX_SLOW_WINDOW_MUL = 9 / 5
COST_LONG_WORDS = 128
COST_LONG_MUL = 3
COST_FREE_DOUTIS = 3
COST_DOUTI_WORDS = 1
COST_FOUR_LANE_EXTRA_WORDS = 1


def is_four_lane_word(line):
    """a class 0x01 word over four lanes of an internal register (h9_11 3 or 7 into r120 on;
    ffrc's word that ran has h9_11 7 over a pair)"""
    w = line.split()
    if len(w) < 2 or w[0].split(".")[0] not in ("fmul", "fadd", "fsub", "fmax", "fmin"):
        return False
    m = re.match(r"r(\d+)", w[1])
    fl = re.search(r"h9_11=(\d+)", line)
    return bool(m and int(m.group(1)) >= I_PAIR_FIRST_REG and fl and fl.group(1) in I_FOUR_H9_11)


# The internal registers do not survive a deschedule, and the task may be descheduled after any
# word without a nosched bit (a tablet run of 2026-12-19, res-p1: the 11 dynamic-indexing
# programs that held i0-i2 over limm, testmask and pair words read wrong values until every word
# over those lives carried one). The bit: "nosched" in the classes with a field, h11 in class
# 0x03, and h11 (h9_11's top bit) in class 0x01. A movi has none: a run of movis staging a dot or
# fmad4 is the reference compiler's own form and is not flagged.
I_COUNT = 4
C01_H11_FLAG = 4  # h11 within class 0x01's h9_11
IREG_WRITE_OPS_FOUR = ("fmad4", "fmul4", "fadd4")
IREG_HAZARD_EXEMPT_OPS = ("movi", "fa440700")


def writes_internal(line):
    """the internal register a word writes (a movi's i<n>, a four-lane word's r(120 + 2n)), or
    None"""
    s = line.strip()
    m = MOVI_LINE_RE.match(s)
    if m:
        return int(m.group(1))
    w = s.split()
    if len(w) < 2:
        return None
    m = re.match(r"r(\d+)", w[1])
    if not m or int(m.group(1)) < I_PAIR_FIRST_REG:
        return None
    n = (int(m.group(1)) - I_PAIR_FIRST_REG) // 2
    if n >= I_COUNT:
        return None
    if is_four_lane_word(s) or w[0].split(".")[0] in IREG_WRITE_OPS_FOUR:
        return n
    return None


def has_nosched_bit(line):
    """whether a word is marked not to be descheduled after it"""
    s = line.strip()
    bracket = s.find("[")
    flags = s[bracket:] if bracket >= 0 else ""
    if re.search(r"\bnosched\b", flags) or re.search(r"\bh11=1\b", flags):
        return True
    m = re.search(r"\bh9_11=(\d+)", flags)
    return bool(m and int(m.group(1)) & C01_H11_FLAG)


# An internal register's write (a four-lane word's or a movi's) in the last word of an instruction
# line is lost unless the word before it has a nosched bit too, whatever the write itself carries
# (a tablet run of 2026-12-19: the write at words 15, 23 and 31 wrong, at 16, 17, 19 and 30
# right, and right at 15 and 31 with h11 on the word before; a movi the same, in vertex programs and
# in pixel ones, a plain nop before it not being enough). The place counts from the start of the
# program, which is line aligned; a vertex program's words come after the driver's phas.i.
INSTR_LINE_WORDS = 8  # 64 bytes
VERTEX_START_WORDS = 1  # phas.i


def ireg_line_end_hazards(lines, vertex=False):
    """one message per internal write that ends an instruction line after a word without a
    nosched bit"""
    words = [ln for ln in lines if line_op(ln) is not None]
    hazards = []
    start = VERTEX_START_WORDS if vertex else 0
    for k in range(INSTR_LINE_WORDS - 1 - start, len(words), INSTR_LINE_WORDS):
        n = writes_internal(words[k])
        if n is None:
            continue
        if not has_nosched_bit(words[k - 1]):
            hazards.append(f"word {k - 1}: {line_op(words[k - 1])} without nosched before the "
                           f"write of i{n} that ends an instruction line (word {k})")
    return hazards


def ireg_deschedule_hazards(lines):
    """One message per word without a nosched bit from a word writing an internal register up to
    (not including) the last word reading that value before it is written again."""
    words = [(k, ln) for k, ln in enumerate(lines) if line_op(ln) is not None]
    hazards = []
    for a, (k, line) in enumerate(words):
        n = writes_internal(line)
        if n is None:
            continue
        last = a
        for b2 in range(a + 1, len(words)):
            if reads_internal(words[b2][1], n):
                last = b2
            if writes_internal(words[b2][1]) == n:
                break
        for c in range(a, last):
            kc, lc = words[c]
            if line_op(lc) in IREG_HAZARD_EXEMPT_OPS or has_nosched_bit(lc):
                continue
            hazards.append(f"word {kc}: {line_op(lc)} without nosched while i{n} (word {k}) "
                           f"is still to be read")
    return hazards


def cost(words, window, dep_reads, doutis=0, four_lane=0):
    """the estimate for a pixel program of words at a window, with dependent reads or not, its
    primary program's DOUTIs (plain iterations) and its four-lane internal-register words"""
    c = float(words + COST_DOUTI_WORDS * max(0, doutis - COST_FREE_DOUTIS) +
              COST_FOUR_LANE_EXTRA_WORDS * four_lane)
    if dep_reads and window > COST_TEX_FAST_WINDOW_REGS:
        c *= COST_TEX_SLOW_WINDOW_MUL
    if window > COST_FAST_WINDOW_REGS:
        c *= COST_SLOW_WINDOW_MUL
    if words > COST_LONG_WORDS:
        c *= COST_LONG_MUL
    return c


def main():
    import argparse
    ap = argparse.ArgumentParser()
    if sys.argv[1:] == ["--self-test"]:
        sys.exit(1 if self_test() else 0)
    if sys.argv[1:2] == ["--cost"]:
        # --cost A.code DISASM WINDOW: the estimate of the cost notes (smp marks dependent reads)
        a = sys.argv[2:]
        text = disasm(a[0], a[1])
        words = sum(1 for ln in text if ln.strip() and not ln.startswith("#"))
        dep = any(ln.split()[0].startswith("smp") for ln in text if ln.split())
        four = sum(1 for ln in text if is_four_lane_word(ln))
        print(f"words {words} window {a[2]} dependent reads {dep} four-lane {four}: "
              f"cost {cost(words, int(a[2]), dep, 0, four):.0f}")
        sys.exit(0)
    if sys.argv[1:2] == ["--hazards"]:
        # --hazards A.code DISASM [vertex]: the internal-register hazards of a program, a line each
        text = disasm(sys.argv[2], sys.argv[3])
        vertex = sys.argv[4:5] == ["vertex"]
        found = ireg_line_end_hazards(text, vertex)
        found += vertex_movi_hazards(text) if vertex else ireg_deschedule_hazards(text)
        for h in found:
            print(h)
        sys.exit(1 if found else 0)
    if sys.argv[1:2] == ["--compare"]:
        # --compare A.code B.code DISASM [RUNS [A.consts B.consts]]
        a = sys.argv[2:]
        sys.exit(compare(a[0], a[1], a[2], int(a[3]) if len(a) > 3 else 20, 1,
                         range(COMPARE_OUTPUTS), (a[4], a[5]) if len(a) > 5 else (None, None)))
    ap.add_argument("code")
    ap.add_argument("regs", nargs="*", help="reg=value (pa0=1, sa9=0x10, pa1=f:2.5)")
    ap.add_argument("--disasm", default="sgx-disasm")
    ap.add_argument("-o", default="o4,o5,o6,o7")
    ap.add_argument("--pred", action="store_true", help="print p0-p3 after the run")
    ap.add_argument("--killp1", action="store_true",
                    help="report killed/kept from p1 (a false p1 kills: the discard hypothesis)")
    ap.add_argument("--kill", action="store_true",
                    help="report whether the kill (atst8) killed the pixel, or that it has none")
    ap.add_argument("--vertex", action="store_true",
                    help="the program is a vertex program: check the movi hazard")
    ap.add_argument("--strict", action="store_true",
                    help="fail on a vertex movi or internal-register deschedule hazard "
                         "instead of warning")
    args = ap.parse_args()
    regs = {}
    for r in args.regs:
        k, v = r.split("=")
        m = re.match(r"([a-z]+)(\d+)$", k)
        regs[(m.group(1), int(m.group(2)))] = b(float(v[2:])) if v.startswith("f:") else int(v, 0) & M32
    s = Sim(regs, vertex=args.vertex, strict=args.strict)
    s.run(disasm(args.code, args.disasm))
    if args.pred:
        print("p0", int(s.p[0]), "p1", int(s.p[1]), "p2", int(s.p[2]), "p3", int(s.p[3]))
    if args.killp1:
        print("killed" if not s.p[1] else "kept")
    if args.kill:
        print("no kill" if s.killed is None else "killed" if s.killed else "kept")
    if s.killed:
        return
    for o in args.o.split(","):
        print(o, hex(s.rd(o)[0]))


if __name__ == "__main__":
    main()
