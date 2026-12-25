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
# Working registers back in r, to test DOUTU word 0's temporary count
# (probe_edm_doutu=0x0820000f); with r unwritable, probe_kpage=1 catches the stores.
TEMP_BANK = "r"
