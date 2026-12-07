"""Run hwt.py's suites on the SGX530 through the host-tiled frame's test hook.

    python3 hwt530.py prep OUTDIR <suite> [<suite> ...]   assemble each test into OUTDIR/<suite>.<name>.w
    python3 hwt530.py check OUTDIR RESULTS <suite> [...]  RESULTS against the suites' expectations
    python3 hwt530.py compare RESULTS <suite> [...]         against the SGX545's (hwt_out)

Each test runs as the pixel program of one flat quad (the winsys's SGX_HT_HWT hook, 16
temporaries; mesa/tests/sgx_hwt530.c prints the pixel as the o0 word).  A suite's last
line, `mov o0, rN`, becomes `or o0, rN, rN [skipinv end]`: `mov` hangs SGX530 pixel tasks
(docs/log/entries/2026-11-30-0030).  A test that hangs shows as a reset, no o0.
"""
import importlib
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import hwt  # noqa: E402


SENTINEL = 0xDEADBEEF


def lines530(lines):
    """the read-out `or` in place of `mov`, and the register it reads preloaded with
    SENTINEL first: temporaries keep the last task's values, so an instruction that
    doesn't write would otherwise read back as an earlier test's result"""
    out = list(lines)
    if out and out[-1].startswith("mov o0, "):
        r = out[-1].split()[2].rstrip(",")
        out[-1] = f"or o0, {r}, {r}  [skipinv end]"
        if r.startswith("r"):
            out.insert(0, f"limm {r}, #{SENTINEL:#x}  [skipinv]")
    return out


def prep(d, suites):
    os.makedirs(d, exist_ok=True)
    for s in suites:
        for name, lines, *_ in importlib.import_module(s).TESTS:
            if not lines:
                continue
            w = hwt.program(lines530(lines))
            open(os.path.join(d, f"{s}.{name}.w"), "w").write(" ".join(f"{x:08x}" for x in w) + "\n")


def check(d, results, suites):
    got = {}
    for line in open(results):
        p = line.split()
        if len(p) >= 3 and p[1] == "O0":
            got[p[0]] = (int(p[2], 16), "reset" in line)
        elif len(p) >= 2 and p[1] in ("NONE", "RESET"):
            got[p[0]] = (None, True)
    tot = ok = bad = hang = 0
    for s in suites:
        for name, lines, expect, *_ in importlib.import_module(s).TESTS:
            if not lines:
                continue
            k = f"{s}.{name}.w"
            tot += 1
            w, reset = got.get(k, (None, False))
            if w == SENTINEL:
                bad += 1
                print(f"{s:10} {name:28} NOT WRITTEN (sentinel)")
                continue
            if w is None or reset:
                hang += 1
                print(f"{s:10} {name:28} HANG/NO RESULT")
                continue
            f = struct.unpack("<f", struct.pack("<I", w))[0]
            if expect is None:
                st = "rec"
            elif (expect(w) if callable(expect) else w == expect):
                st, ok = "ok", ok + 1
            else:
                st, bad = "FAIL" + ("" if callable(expect) else f" want {expect:#010x}"), bad + 1
            print(f"{s:10} {name:28} {w:#010x} f32 {f:<12.6g} {st}")
    print(f"total {tot}: ok {ok}, fail {bad}, hang/no result {hang}, recorded {tot - ok - bad - hang}")




def compare(results, suites):
    """the SGX530's words against the SGX545's (hwt_out/<suite>.txt, the CE5300 board):
    same, different, not written, or hung, per suite and per instruction"""
    import collections
    import re
    got = {}
    for line in open(results):
        p = line.split()
        if len(p) >= 3 and p[1] == "O0":
            got[p[0]] = None if "reset" in line else int(p[2], 16)
    per = collections.defaultdict(collections.Counter)
    rows = []
    for s in suites:
        ref = {}
        path = os.path.join(HERE, "hwt_out", f"{s}.txt")
        if os.path.exists(path):
            for line in open(path):
                m = re.match(r"(\S+)\s+(0x[0-9a-f]{8})\b", line)
                if m:
                    ref[m.group(1)] = int(m.group(2), 16)
        for name, lines, *_ in importlib.import_module(s).TESTS:
            if not lines:
                continue
            w = got.get(f"{s}.{name}.w", "missing")
            r = ref.get(name)
            if w is None or w == "missing":
                k = "hang"
            elif w == SENTINEL:
                k = "not written"
            elif r is None:
                k = "no 545 result"
            elif w == r:
                k = "same"
            else:
                k = "different"
            per[s][k] += 1
            if k in ("different", "not written", "hang"):
                insn = lines530(lines)[-2] if len(lines530(lines)) > 1 else ""
                rows.append(f"{s:8} {name:30} {k:12} 530 {w if isinstance(w, str) or w is None else hex(w)} 545 {hex(r) if r is not None else '-'}  {insn}")
    for s in suites:
        print(s, dict(per[s]))
    print("\n".join(rows))


if __name__ == "__main__":
    if sys.argv[1] == "prep":
        prep(sys.argv[2], sys.argv[3:])
    elif sys.argv[1] == "compare":
        compare(sys.argv[2], sys.argv[3:])
    else:
        check(sys.argv[2], sys.argv[3], sys.argv[4:])
