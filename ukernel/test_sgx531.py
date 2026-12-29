# SPDX-License-Identifier: MIT
"""Offline checks of the SGX531 build's per-core paths (cores/sgx531/core.usasm).

The SGX531 shares the SGX530's one-context paths, so this runs test_sgx530.py's
checks on the SGX531 image and adds what differs. The emulator's register model is
the SGX545's: this checks the microkernel's own logic, not the SGX531's hardware.
No GPU. Run: python3 ukernel/test_sgx531.py
"""
import types

import test_sgx530 as t

t.PROGRAM = t.build.program("sgx531")
t.C = types.SimpleNamespace(**t.PROGRAM.symbols)
t.ABSENT = {**t.ABSENT, 0x0664: "DPM_FL_MODE"}      # the free-list selector is not used here
# EVENT_KICK1/2/3 are at 0xab0, 0xac0 and 0xad8 here (docs/porting/cores/sgx531.md)
t.STAGE1_NAMED = {0x0020: "CORE_ID", 0x0024: "CORE_REVISION",
                  **{a: n for a, n in t.STAGE1_NAMED.items() if a > 0x24}}


def test_inv_done(man):
    waits = {(int(w["poll"], 16), int(w["mask"], 16)) for w in man["waits"].values()}
    assert {m for (a, m) in waits if a == 0x138} == {0x3, 0x5}, "the invalidate-done masks (C)"


def main():
    code, man = t.load("sgx531")
    print("SGX531 microkernel offline tests:")
    t.test_static(man, "sgx531", 0x20000)
    test_inv_done(man)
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
