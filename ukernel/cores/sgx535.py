# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
"""Per-core microkernel configuration for the SGX535 (docs/UKERNEL-TOOLING.md §3).

Built from the fact sheet, docs/porting/cores/sgx535.md, and nothing here is
confirmed on SGX535 hardware yet. The SGX535 has the SGX530's identity, clock
and reset registers and the SGX545's BIF (16 directory lists, BANK0 routing),
so this starts from the SGX545 and keeps its multi-context paths. The TA, 3D,
DPM, ISP, TSP, PBE and PDS tables are the SGX545's and unconfirmed (the sheet's
gap 13); the bounded waits keep a wrong guess from freezing the EDM.

Not handled yet: FIX_HW_BRN_23410 (revisions up to 1.2.1 translate the TA
through the EDM's directory list, where this image routes it to list 1). Which
revision the board has decides whether that is needed (sgx535.md, "Errata").
"""
from .sgx545 import *  # noqa: F401,F403  the SGX545 is the base; override what differs

CORE_NAME = "sgx535"
MISC_CORE = 535

# ---- identity (sgx535defs.h) ------------------------------------------------
CR_CORE_ID = 0x10
CR_CORE_REVISION = 0x14

# ---- clock gating (sgx535defs.h: the SGX530's layout) -----------------------
CR_CLKGATESTATUS = 0x004     # 0x008 is CLKGATECTLOVR here
CLKGATE_ISP_MASK = 0x30      # CLKGATECTL's ISP field is b4-5 (2D takes b0-1)
CLKGATE_ISP_AUTO = 0x20      # field value 2 = on demand, as on the SGX545
CLKGATESTATUS_ISP = 0x10     # CLKGATESTATUS b4

# ---- reset (sgx535defs.h) ---------------------------------------------------
SOFT_RESET_TA = 0x8          # b3: the 2D takes b1, so every unit above the BIF
                             # moves up a bit. The microkernel resets only the TA.

# ---- the BIF (sgx535defs.h: the SGX545's lists and banks) -------------------
BIF_MEM_REQ_MASK = 0xff      # BIF_MEM_REQ_STAT reads b0-7 here

# ---- events and kicks (sgx535defs.h, sgxerrata.h) ---------------------------
MULTI_EVENT_KICK = False     # FIX_HW_BRN_22934 at every revision: EVENT_KICK only;
                             # the host's init kick uses it too.
DCU_INVALID = 0              # EVENT_STATUS2 has b0-7 only: no DCU invalidate event
# dpm_load's OTPM wait: EVENT_STATUS b20 is OTPM_INV here, as on the SGX545. The
# SGX545's second wait, EVENT_STATUS2 b12, has no bit here.
OTPM_CLEAR_WAITS = [(CR_EVENT_STATUS, 0x100000, CR_EVENT_HOST_CLEAR)]  # noqa: F405

# The event task's r bank takes no writes here, and its 36 primary attributes take every
# write the image makes (hardware, sgx535.md "Gate 3"; ISA.md "SGX535 event task"): its
# working registers r<n> are assembled as pa<n>.
TEMP_BANK = "pa"
# The start leaves EVENT_STATUS b26 set (the init script's data cache invalidate), and b29
# (the timer) is latched before every start (hardware, a CE4100): init acknowledges both.
# The host waits for b26 before each kick (PVRSGX_QUIRK_KICKER_DC_INVAL), so the
# dispatcher leaves it alone.
INIT_EVENT_ACK = 0x04000000
ISA_CORE = 545               # assembled with the SGX545's encodings, as the SGX530's
                             # image is: sgx.xml describes only the SGX545

# ---- bring-up ---------------------------------------------------------------
# The invalidate-done bits in 0x138. The SGX535 has the SGX530's five invalidates
# (PDS_INV0 to 3 and the CSC, sgx535defs.h), so the SGX530's measured masks are the
# guess: the TA side (PDS_INV0 + CSC) 0x23, the 3D side (PDS_INV1 + CSC) 0x45.
INV_DONE_TA = 0x23
INV_DONE_3D = 0x45
# The working registers are pa<n> (TEMP_BANK), the pixel tasks' storage: the first transfer
# (2026-12-25, CE4100) started the 3D, then a USSE write faulted at a fixed 0x37040000 that
# the color, the clear shader's offset and the tile width didn't move. As on the SGX530, the
# transfer advances its CCB first and starts the 3D last.
XFER_KICK_LAST = True
# A CE4100's microkernel read the kernel CCB's offsets through its data cache after a
# transfer completed, took a command the host hadn't written, and left the read offset one
# past the write offset (2026-12-25): it invalidates the cache before those reads.
KCCB_DC_INVAL = True
# ISP_END_TILE is every tile's end: only the pixel back-end's end of render
# completes, or a transfer is done before its writes land (sgx535.md).
ISP_END_COMPLETES = False
WAIT_BOUND = 0xffff          # every wait gives up after 65535 polls and logs itself
                             # in WAIT_TIMEOUT_ID/CT (the manifest's "waits" names it)
HEARTBEAT = 0x2a             # control block +0xa8: +1 per event, the watchdog's progress
                             # word (the SGX545's EDM task registers are unnamed here)
