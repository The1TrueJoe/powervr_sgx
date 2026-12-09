# SPDX-License-Identifier: MIT
# Copyright © 2026 Joseph Telaak
"""Per-core microkernel configuration for the SGX530 (docs/UKERNEL-TOOLING.md §3).

Built from the fact sheet, docs/porting/cores/sgx530.md; each value carries its
tag from there (K: the GPL kernel register headers, D: derived, G: a guess).
Nothing here is confirmed on SGX530 hardware yet (no C tag). Everything this
file does not override is the SGX545's value, and the TA, 3D, DPM, ISP, TSP,
PBE and PDS registers among those are unknown on the SGX530 (the sheet's gap
13): the first-boot stages (docs/porting/microkernel.md) confirm them one at a
time, and the bounded waits below keep a wrong guess from freezing the EDM.
"""
from .sgx545 import *  # noqa: F401,F403  the SGX545 is the base; override what differs

CORE_NAME = "sgx530"
MISC_CORE = 530

# ---- identity (K) -----------------------------------------------------------
CR_CORE_ID = 0x10
CR_CORE_REVISION = 0x14      # 0x00010205, rev 125 (C: read on the board)

# ---- clock gating (K) -------------------------------------------------------
CR_CLKGATESTATUS = 0x004     # 0x008 is CLKGATECTLOVR here
CLKGATE_ISP_MASK = 0x30      # CLKGATECTL's ISP field is b4-5 (2D takes b0-1)
CLKGATE_ISP_AUTO = 0x20      # field value 2 = on demand, as on the SGX545 (G)
CLKGATESTATUS_ISP = 0x10     # CLKGATESTATUS b4

# ---- reset (K) --------------------------------------------------------------
SOFT_RESET_TA = 0x8          # b3: every unit above the BIF moves up a bit for the
                             # 2D's b1. The microkernel resets only the TA; the 2D
                             # bit is the host's.

# ---- the BIF: one memory context (K) ----------------------------------------
MULTI_MEM_CONTEXTS = False   # only DIR_LIST_BASE0, no BANK registers. A job's PD
                             # goes in list 0 for the whole job, so every requestor,
                             # the EDM included, translates through it: the host maps
                             # the firmware heaps into every client PD. The PD comes
                             # from the host's read-only PD table (base: the "pdtable"
                             # patch, r14; the context's CTX_PD word is a slot), and
                             # slot 0, the firmware PD, goes back before any completion.
CR_BIF_DIR_LIST_BASE1 = None  # absent; using one is a build error
CR_BIF_BANK0 = None
FIX_HW_BRN_28889 = True      # listed for every SGX530 revision
BIF_MEM_REQ_MASK = 0xff      # BIF_MEM_REQ_STAT reads b0-7 here (K); the fence after a
                             # PD switch spins until they clear (what they mean: G)

# ---- events and kicks (K) ---------------------------------------------------
MULTI_EVENT_KICK = False     # FIX_HW_BRN_22934: EVENT_KICK only; the host's init kick
                             # uses it too. No microkernel change (see sgx545.py).
DCU_INVALID = 0              # EVENT_STATUS2 has only b0/b1 (the DPM free-list loads)
# dpm_load's OTPM waits: STATUS b20 is unknown here (kept, bounded); the SGX545's
# STATUS2 b12 doesn't exist. STATUS b21, OTPM loaded, is the SGX530's own and the
# first candidate if b20 times out (G).
OTPM_CLEAR_WAITS = [(CR_EVENT_STATUS, 0x100000, CR_EVENT_HOST_CLEAR)]  # noqa: F405

ISA_CORE = 545               # assembled with the SGX545's encodings: sgx.xml describes
                             # only the 545 (sgx-asm -c 530 refuses), and the image uses
                             # only forms the SGX545 microkernel uses (sgx530.md, ISA).
                             # 530 once sgx.xml has the SGX530's confirmed forms.

# ---- bring-up ---------------------------------------------------------------
# The invalidate-done bits in 0x138 (C, a host probe on an OMAP3630 board,
# 2026-11-14): PDS_INV0 sets b1+b5, PDS_INV1 b2+b6, PDS_INV2 b3+b7, PDS_INV3
# b4+b8, PDS_INV_CSC b0. The TA side requests PDS_INV0 and the CSC, so it waits
# for 0x23; the SGX545's 0x27 needs b2, which only PDS_INV1 sets here, and timed
# out on every TA kick (bounded wait 0xd).
INV_DONE_TA = 0x23
# The 3D side (PDS_INV1 + CSC) sets b2+b6 and b0, so it waits for 0x45; the
# SGX545's 0x4b timed out on every transfer (C, an OMAP3630 board, 2026-11-26).
INV_DONE_3D = 0x45
WAIT_BOUND = 0xffff          # every wait gives up after 65535 polls and logs itself
                             # in WAIT_TIMEOUT_ID/CT (the manifest's "waits" names it)
FEATURES = 0x4              # PVRSGX_UKFW_SINGLE_CONTEXT (bit 2, proposed): EDM on list
                             # 0, the PD table, the firmware PD restored, init on
                             # EVENT_KICK. Not SECURE: the firmware heaps are in every PD.
                             # BIT COLLISION (sgx530-kernel, for the main port): on m2-drm
                             # PVRSGX_UKFW_DONE_SEQ already owns bit 2 (0x4), so wip/multicore
                             # (the 530-on-main series) moves SINGLE_CONTEXT to bit 3 (0x8),
                             # patch value 6 still the PD table. When the 530 image lands on
                             # main this must become 0x8. The sgx530 branch driver stays at
                             # 0x4, so these images keep loading there; don't change it yet.
# The DPM free-list selector (0x664) and the SGX545's PDS threshold offset (0x668) aren't in
# TI's sgx530defs.h; its PDS page threshold is 0x614 (L). Null on the board, 2026-11-27.
CR_DPM_FL_MODE = None
# The microkernel's temporaries share storage with pixel output partition 0: a pixel task
# writing o0 there overwrites them, and a load through one then reads the colour as an
# address (requestor b1). So the transfer advances its CCB first and starts the 3D last
# (C, an OMAP3630 board, 2026-11-30).
XFER_KICK_LAST = True
# Host-tiled depth and stencil across transfers (ZLS): transfer command words 17-22 are
# ISP_ZLSCTL, the depth load and store bases, the stencil load and store bases, and
# BIF_ZLS_REQ_BASE. The kernel fills them (0: no ZLS, as the constant 0 was) and lists the
# extension only for an image with PVRSGX_UKFW_SGX530_ZLS (bit 5): for dev's driver, build with
# UK_FEATURES=0x28 (SINGLE_CONTEXT is bit 3 there, see FEATURES) and package with dev's mkukfw.
T3_CMD = T3_CMD + [(0x480, 17), (0x484, 18), (0x488, 19), (0x48c, 20), (0x490, 21),  # noqa: F405
                   (0xcb0, 22)]
T3_CONST = [e for e in T3_CONST if e[0] != 0x480]  # noqa: F405
TA_PB = [e if e[0] != 0x668 else (0x614,) + tuple(e[1:]) for e in TA_PB]  # noqa: F405
# On the SGX530, 0x230/0x234 are the MTE's OTPM CSM flush and load bases and 0x62c/0x634 the
# DPM state and control table bases, not the SGX545's TE word and render-target regions. The
# stock leaves all four at 0 through its TAs (O); so do we.
TA_TE = [e for e in TA_TE if e[0] != 0x230]  # noqa: F405
TA_RT = []
TA_ZERO = [0x230, 0x234, 0x62c, 0x634]
INIT_DPM_CLEAR = []          # the SGX545's 0x65c/0x630 aren't named here (gap 13);
                             # stage 1 touches only named registers
HEARTBEAT = 0x2a             # control block +0xa8: +1 per event, the watchdog's progress
                             # word (the SGX545's EDM task registers are unnamed here)
