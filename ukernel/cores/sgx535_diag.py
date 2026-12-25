# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
"""The SGX535 image with a diagnostic event entry, for gate 3 (docs/porting/cores/sgx535.md).

The same microkernel as cores/sgx535.py, but the event entry first writes
markers the host reads after a failed start, then runs phas.i and the normal
entry. Each marker answers one question: a register store (the USE task ran),
then control-block stores (its memory writes land), then a register read and the
heartbeat. A bring-up build only: it has no golden, keeps the SGX535 image's
name so it drops in for it on a board, and never ships.
"""
from .sgx535 import *  # noqa: F401,F403

DIAG_TIMER = 0xa5a           # 1: EVENT_TIMER = this, b24 (enable) clear
DIAG_ENTRY = 0xd1a60001      # 2: control block word 0x28 = this; 3: CORE_ID to word
                             # 0x18; 4: heartbeat +1, then the normal entry's own +1
DIAG_VARIANTS = True         # 0: the r, pa and o banks stored before and after writes to
                             # each, r17-relative. r17 reads 0 after its limm here, so the
                             # host maps a page at 0 to catch them (probe_kpage=1). No r-bank
                             # write landed in any form (limm, and/or, mov, imae; skipinv,
                             # rcnt, mask=1)
