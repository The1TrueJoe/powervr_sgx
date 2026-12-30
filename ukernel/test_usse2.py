# SPDX-License-Identifier: MIT OR Apache-2.0
# Copyright © 2026 Andrew Haines
"""Offline checks of the SGX544 (USSE2) microkernel image. No GPU.

    SGX_ASM=.../sgx-asm python3 -I ukernel/test_usse2.py

sgx2-asm is taken from beside SGX_ASM (or SGX2_ASM), sgx2-disasm from beside
sgx2-asm. The image is the core file's (cores/sgx544/core.usasm), lowered from
the handlers' USSE1 spelling (docs/USSE-ASM.md, "Lowering"). Checks:
  - the image disassembles through sgx2-disasm with no word undecoded, and
    every idf (a settled USSE2 form, usse2-isa.md "Round 2") is the word
    00000000 f8200000;
  - the forms the hardware rounds settled (setl, savl, ldr with a register
    index, str's four forms, idf with its DRC, suspend, ...) assemble to the
    words the hardware ran;
  - every ld/st carries moe (h21: base + 4*i on the SGX544);
  - h18 is set only in nop (the end flag the hardware confirmed) and in the
    fixed word fa440700, and the
    task ends only there;
  - every br lands on the instruction its label resolved to (the targets are
    relative, 20 bits, signed);
  - the control-block patch site is a limm with the 0xdbeef placeholder the
    driver's loader checks for (pvrsgx_fw.c, fw_limm());
  - the event task (EVENT_EMIT) is limm r0, the emitpds patch site, limm r4,
    emit, fa440700 and nop [end], with no memory operation, and the worker after it
    starts with the ctlblk patch site;
  - the serial variant (HOST_EVENTS and XR_RELEASE_BY_HOST off,
    HOST_TA_EVENTS on) builds, with feature bits 7 and 8 and not 9 or 10;
  - idf=drop (UK_USSE2_GUESS) builds and leaves no idf word.
"""
import json
import re
import os
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
IDF_WORD = (0, 0xf8200000)      # idf, the SGX545's word
EMIT_WORD = (0x00c00082, 0xfb20b108)
END_WORD = (0, 0xfa440700)
RENDER_3D, HOST_TA_EVENTS, XR_RELEASE_BY_HOST, HOST_EVENTS = (1 << b for b in (7, 8, 9, 10))
SERIAL = {"UK_HOST_EVENTS": "0", "UK_XR_RELEASE_BY_HOST": "0", "UK_HOST_TA_EVENTS": "1"}


def build(tmp, extra=None):
    env = {k: v for k, v in os.environ.items() if not k.startswith("UK_") and k != "SGX_CORE"}
    env.update(extra or {})
    b, j = os.path.join(tmp, "u.bin"), os.path.join(tmp, "u.json")
    p = subprocess.run([sys.executable, "-I", os.path.join(HERE, "build.py"), "sgx544", b, j],
                       env=env, capture_output=True, text=True)
    return p, b, j


# The second, fourth and fifth rounds' words (usse2-isa.md "Round 2", "Round 4" and "Round 5";
# sgx544-a31.md "setl and savl", "The core register store's forms", "ldr and
# idf with h0", "The suspend word", "Round 4"): text -> (lo, hi), from sgx2-asm.
SETTLED_WORDS = {
    "setl r5": (0x00000280, 0xf80000c0),
    "savl r5": (0x00a00000, 0xf8000100),
    "setl r23": (0x00000b80, 0xf80000c0),
    "savl r23": (0x02e00000, 0xf8000100),
    "ldr r7, r5": (0x00e00005, 0xfe200000),
    "ldr r7, pa5": (0x20e00005, 0xfe200000),
    "ldr r7, r5 [drc=1]": (0x00e00005, 0xfe200001),
    "str #657, r3": (0x20014191, 0xfe290000),
    "str r5, r3": (0x00000185, 0xfe280000),
    "str #666, #112": (0xa001781a, 0xfe2b0000),
    "str r5, #112": (0x80003805, 0xfe2a0000),
    "idf": (0x00000000, 0xf8200000),
    "idf [drc=1]": (0x00000000, 0xf8200001),
    "suspend": (0x00000000, 0xfac80000),
    # the fourth round's (usse2-isa.md "Round 4"; sgx544-a31.md "Round 4")
    "(p0) str #666, r2": (0x2001411a, 0xfe290200),
    "lock #0": (0x00000000, 0xfd200000),  # round 4's "wslc" (A31 2026-12-27)
    "ima32 r10, r1, r2, r3 [s1hi]": (0x01404103, 0xd0100000),
    "ld.a.d r4, r1, #5 [postinc rpt=2]": (0xa0804280, 0xe8031200),
    "st.a.d r1, #0, r20 [preinc rpt=2]": (0x80004014, 0xf0021100),
    "or r11, sa[idx1+16], #0": (0x21603800, 0x50030008),
    # the fifth round's (usse2-isa.md "Round 5"): h21 in the bitwise class changed nothing
    "or r8, r20, #0 [rpt=3 h21]": (0x21000a00, 0x50212008),
}


def asm_words(asm2, texts):
    """The words sgx2-asm gives for @texts, one line each."""
    p = subprocess.run([asm2], input="".join(t + "\n" for t in texts), capture_output=True,
                       text=True)
    if p.returncode:
        return None
    return [tuple(int(x, 16) for x in line.split()[:2]) for line in p.stdout.splitlines()]


def words(path):
    data = open(path, "rb").read()
    return [struct.unpack_from("<II", data, i) for i in range(0, len(data), 8)]


def main():
    asm = os.environ.get("SGX_ASM")
    asm2 = os.environ.get("SGX2_ASM") or (asm and os.path.join(os.path.dirname(asm), "sgx2-asm"))
    if not asm or not asm2 or not os.path.exists(asm2):
        sys.exit("test_usse2.py: set SGX_ASM (with sgx2-asm and sgx2-disasm beside it)")
    dis2 = os.path.join(os.path.dirname(asm2), "sgx2-disasm")
    fails = []

    def check(ok, what):
        print(f"  {what}  {'OK' if ok else 'FAIL'}")
        if not ok:
            fails.append(what)

    with tempfile.TemporaryDirectory() as tmp:
        got = asm_words(asm2, list(SETTLED_WORDS))
        check(got == list(SETTLED_WORDS.values()),
              f"{len(SETTLED_WORDS)} settled forms assemble to the words the hardware ran")
        p, b, j = build(tmp)
        check(p.returncode == 0, "the image builds")
        if p.returncode:
            print(p.stderr)
            sys.exit(1)
        man = json.load(open(j))
        w = words(b)
        text = subprocess.run([dis2, b], capture_output=True, text=True).stdout.splitlines()
        undecoded = [i for i, t in enumerate(text) if t.startswith(("no match", "unknown"))]
        idf = [i for i, x in enumerate(w) if x == IDF_WORD]
        check(len(text) == len(w) and not undecoded and idf and all(text[i] == "idf" for i in idf),
              f"{len(w)} words, none undecoded; {len(idf)} idf, each 00000000 f8200000")
        check(man["features"] & (RENDER_3D | XR_RELEASE_BY_HOST | HOST_EVENTS)
              == RENDER_3D | XR_RELEASE_BY_HOST | HOST_EVENTS and not man["features"] & HOST_TA_EVENTS,
              f"features {man['features']:#x}: RENDER_3D, XR_RELEASE_BY_HOST, HOST_EVENTS")

        cls = [hi >> 27 for lo, hi in w]
        ldst = [i for i, c in enumerate(cls) if c in (0x1d, 0x1e)]
        check(all(w[i][1] >> 21 & 1 for i in ldst), f"{len(ldst)} ld/st, every one with moe")

        # the fixed word fa440700 has h18 set too; it is not a task end
        h18 = [i for i, (lo, hi) in enumerate(w) if hi >> 18 & 1 and w[i] != END_WORD]
        nop_end = [i for i in h18 if text[i].startswith("nop") and "end" in text[i]]
        # smlsi has nosched at h18 (usse2-isa.md); the microkernel has none
        check(h18 == nop_end and len(nop_end) > 0,
              f"h18 only in nop [end] and fa440700 ({len(nop_end)} task ends)")

        entries = {v // 8 for v in man["entries"].values()}
        bad = []
        nbr = 0
        for i, t in enumerate(text):
            body = t.split(") ", 1)[1] if t.startswith("(") else t
            if body.startswith("br #"):
                nbr += 1
                tgt = i + int(body.split("#", 1)[1].split()[0])
                if tgt not in entries:
                    bad.append((i, t))
        check(not bad and nbr > 0, f"{nbr} br, every target a label")

        off = man["patches"]["ctlblk"] // 8
        lo, hi = w[off]
        check(text[off].startswith("limm r17") and (lo & 0x1fffff) == 0xdbeef
              and not (hi & 0x0003f1f0), "ctlblk patch site: limm r17, #0xdbeef")

        # every ldr loads the pair r14/r15 and is waited for; every task end
        # has fa440700 before it
        lds = [i for i, t in enumerate(text) if t.startswith("ldr ")]
        check(lds and all(text[i].startswith("ldr r14, #") and text[i + 1] == "wdf" for i in lds),
              f"{len(lds)} ldr, each into r14 and followed by wdf")
        strs = [i for i, t in enumerate(text) if t.startswith("str ")]
        check(len(strs) > 0 and all((w[i][1] >> 16) == 0xfe29 for i in strs), f"{len(strs)} str")
        check(all(text[i - 1] == "fa440700" for i in nop_end),
              f"every task end ({len(nop_end)}) has fa440700 before it")
        check(not any(re.search(r"\br1[45]\b", t) for t in text if not t.startswith(("ldr r14", "or "))
                      ) and all(not re.search(r"\br15\b", t) for t in text),
              "r14/r15 only in the ldr rewrites")

        # EVENT_EMIT: the event task is six words with no memory operation and
        # no core register access, fa440700 before nop [end]; emitpds is r2's limm
        ev, wk = man["entries"]["event"] // 8, man["entries"]["worker"] // 8
        epds = man["patches"]["emitpds"] // 8
        lo, hi = w[epds]
        check(text[ev:wk] == ["limm r0, #8390912", text[epds], "limm r4, #0", "emit.t2 r0, r2, r4 [f12 f13 imm=2115]",
                              "fa440700", "nop [end]"] and epds == ev + 1
              and w[ev + 3] == EMIT_WORD and w[ev + 4] == END_WORD
              and text[epds].startswith("limm r2") and (lo & 0x1fffff) == 0xdbeef
              and not (hi & 0x0003f1f0),
              "event task: limm r0 #0x00800900, limm r2 #emitpds, limm r4 #0, emit, "
              "fa440700, nop [end]")
        check(man["patches"]["ctlblk"] // 8 == wk, "the worker starts with the ctlblk limm")

        p, b, j = build(tmp, SERIAL)
        f = json.load(open(j))["features"] if p.returncode == 0 else 0
        check(p.returncode == 0 and f & (RENDER_3D | HOST_TA_EVENTS) == RENDER_3D | HOST_TA_EVENTS
              and not f & (XR_RELEASE_BY_HOST | HOST_EVENTS),
              f"the serial variant: features {f:#x}, RENDER_3D and HOST_TA_EVENTS")

        p, b, j = build(tmp, {"UK_USSE2_GUESS": "idf=drop"})
        w2 = words(b) if p.returncode == 0 else []
        check(p.returncode == 0 and IDF_WORD not in w2 and len(w2) == len(w) - len(idf),
              "idf=drop: no idf word left")

    print("all OK" if not fails else f"{len(fails)} FAILED")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
