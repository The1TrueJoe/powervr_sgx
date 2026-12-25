# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
"""The SGX535 image with a diagnostic event entry, for gate 3 (docs/porting/cores/sgx535.md).

The same microkernel as cores/sgx535.py, with markers the host reads in the
control block: init stores one before its end and one after it. A bring-up build only: it has no golden, keeps the SGX535 image's
name so it drops in for it on a board, and never ships.
"""
from .sgx535 import *  # noqa: F401,F403

DIAG_END_MARK = True         # init: 0xe0d00001 at control block word 0x28 before its
                             # end, 0xe0d00002 at word 0x29 after it (lands only if the
                             # end doesn't end the task)
# The event PDS block, EVENT_KICKER and EVENT_TIMER as the init task sees them, at words
# 0x30-0x38; with no init status the host logs the block again after the task ended.
DIAG_REG_SNAP = (0xa58, 0xa5c, 0xa60, 0xa64, 0xa68, 0xa6c, 0xa70, 0xac4, 0xacc)
DIAG_NO_INIT_DONE = True
