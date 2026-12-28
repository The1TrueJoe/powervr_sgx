# SPDX-License-Identifier: MIT
"""Offline checks of the SGX531 build's per-core paths (cores/sgx531/core.usasm).

The SGX531 shares the SGX530's one-context paths, so this runs test_sgx530.py's
checks on the SGX531 image and adds what differs. The emulator's register model is
the SGX545's: this checks the microkernel's own logic, not the SGX531's hardware.
No GPU. Run: python3 ukernel/test_sgx531.py
"""
import re
import types

import test_sgx530 as t

P = t.build.program("sgx531")
C = t.C = types.SimpleNamespace(**P.symbols)
# EVENT_KICK1/2/3 are at 0xab0, 0xac0 and 0xad8 here (docs/porting/cores/sgx531.md)
t.STAGE1_NAMED = {0x0020: "CORE_ID", 0x0024: "CORE_REVISION",
                  **{a: n for a, n in t.STAGE1_NAMED.items() if a > 0x24}}


def test_static(man):
    regs = {int(m.group(2)) * 4 for m in
            (re.match(r"(?:\(!?p\d\)\s*)?(str|ldr)\s.*#(\d+)", x) for x in P.text() if x) if m}
    assert not regs & set(t.ABSENT), [t.ABSENT[a] for a in regs & set(t.ABSENT)]
    assert 0x664 not in regs, "the DPM free-list selector is not used here"
    assert man["core"] == "sgx531" and man["features"] == 0x28   # SINGLE_CONTEXT, SGX530_ZLS
    assert set(man["patches"]) == {"ctlblk", "pdtable"}, man["patches"]
    assert C.SOFT_RESET_TA == 0x20000
    waits = {(int(w["poll"], 16), int(w["mask"], 16)) for w in man["waits"].values()}
    assert {m for (a, m) in waits if a == 0x138} == {0x3, 0x5}, "the invalidate-done masks (C)"
    print(f"  static: no absent register in {man['instructions']} instructions, "
          f"{len(man['waits'])} bounded waits  OK")


def main():
    code, man = t.load("sgx531")
    print("SGX531 microkernel offline tests:")
    test_static(man)
    t.test_init(code, man)
    t.test_stage1_named(code, man)
    t.test_getmiscinfo(code, man, 531, 0x01160000, 0x00010100, (0x10, 0x14, 0x1c))
    t.test_restore_pd(code, man)
    t.test_bounded_wait(code, man)
    t.test_first_ta(code, man)
    t.test_render_complete(code, man)
    print("all passed")


if __name__ == "__main__":
    main()
