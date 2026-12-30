/* SPDX-License-Identifier: MIT */
/* Copyright © 2026 Andrew Haines */

/*
 * The register facts the model uses, named per docs/NAMING.md. Every value is
 * from this repository's docs (the page is named beside it); a value the model
 * only assumes is marked "model:" and listed in docs/porting/sgx544-emulator.md
 * ("What the model assumes").
 */
#ifndef SGXEMU_HW_H
#define SGXEMU_HW_H

#include <stdint.h>

#define BIT(n)			(1u << (n))
#define GENMASK(h, l)		(((~0u) >> (31 - (h))) & ~((1u << (l)) - 1))
#define FIELD_GET(m, v)		(((v) & (m)) >> __builtin_ctz(m))
#define FIELD_PREP(m, v)	(((uint32_t)(v) << __builtin_ctz(m)) & (m))

/* ---- the window (sgx544-a31.md, "The MP register window") ---------------- */
#define SGX_BANK_BYTES			0x4000
#define SGX_BANK_WORDS			(SGX_BANK_BYTES / 4)
#define SGX_MASTER_BANK_OFF		0x4000
/*
 * core i at (i + 2) * 16 KiB, the window (n + 2) * 16 KiB for n cores (C on two and
 * three). SGX_MAX_CORES is the SGX544 family's most, for the virtual parts
 * (profile.c, "virtual-mpN"): sixteen cores end at 0x48000.
 */
#define SGX_CORE_BANK_FIRST		2
#define SGX_MAX_CORES			16
#define SGX_WINDOW_BYTES(cores)		(((cores) + SGX_CORE_BANK_FIRST) * SGX_BANK_BYTES)
#define SGX_WINDOW_MP_BYTES		SGX_WINDOW_BYTES(2)
/* the cores the bit masks of kicked cores hold (uint32_t) */
_Static_assert(SGX_MAX_CORES <= 32, "a kicked-cores mask is 32 bits");

/* ---- clock gating (sgx544-a31.md, "Unit clock gating") ------------------- */
#define SGX_CR_CLKGATECTL		0x0000
#define SGX_CR_CLKGATECTL2		0x0004
#define SGX_CR_CLKGATESTATUS		0x0008
#define SGX_CR_CLKGATECTLOVR		0x000c
#define SGX_CR_POWER			0x001c	/* SGX544; b0 PIPE_DISABLE reads 1 after reset */
#define   SGX_CR_POWER_PIPE_DISABLE_SHIFT	0
#define   SGX_CR_POWER_PIPE_DISABLE_FLAG	BIT(SGX_CR_POWER_PIPE_DISABLE_SHIFT)

/* ---- identity --------------------------------------------------------- */
#define SGX544_CR_CORE_ID		0x0020
#define SGX544_CR_CORE_REVISION		0x0024
#define SGX545_CR_CORE_ID		0x001c	/* drm/powervr_sgx: the SGX545's */
#define SGX545_CR_CORE_REVISION		0x0020
#define SGX530_CR_CORE_ID		0x0010
#define SGX530_CR_CORE_REVISION		0x0014

#define SGX_CR_SOFT_RESET		0x0080
#define   SGX_CR_SOFT_RESET_USE_RESET_FLAG	BIT(3)
#define   SGX530_CR_SOFT_RESET_USE_RESET_FLAG	BIT(4)	/* and the SGX535's */
#define SGX_CR_0040			0x0040

/* ---- events (sgx544-a31.md, "The event timer and the interrupt") ---------- */
#define SGX_CR_EVENT_HOST_ENABLE2	0x0110
#define SGX_CR_EVENT_HOST_CLEAR2	0x0114
#define SGX_CR_EVENT_STATUS2		0x0118
#define SGX_CR_EVENT_STATUS		0x012c
#define   SGX_CR_EVENT_STATUS_MASTER_INTERRUPT_SHIFT	31
#define   SGX_CR_EVENT_STATUS_MASTER_INTERRUPT_FLAG	BIT(SGX_CR_EVENT_STATUS_MASTER_INTERRUPT_SHIFT)
#define   SGX_CR_EVENT_STATUS_TIMER_SHIFT		29
#define   SGX_CR_EVENT_STATUS_TIMER_FLAG		BIT(SGX_CR_EVENT_STATUS_TIMER_SHIFT)
/* the TCU invalidate's done bit (ukernel/cores/sgx544/core.usasm, TCU_INVAL_DONE) */
#define   SGX_CR_EVENT_STATUS_TCU_INVAL_SHIFT		26
#define   SGX_CR_EVENT_STATUS_TCU_INVAL_FLAG		BIT(SGX_CR_EVENT_STATUS_TCU_INVAL_SHIFT)
#define   SGX_CR_EVENT_STATUS_SW_EVENT_SHIFT		14
#define   SGX_CR_EVENT_STATUS_SW_EVENT_FLAG		BIT(SGX_CR_EVENT_STATUS_SW_EVENT_SHIFT)
#define SGX_CR_EVENT_HOST_ENABLE	0x0130
#define SGX_CR_EVENT_HOST_CLEAR		0x0134
/* the cache invalidates' done bits (sgxsim.py: 0x138) and their ack */
#define SGX_CR_INV_DONE			0x0138
#define SGX_CR_INV_DONE_ACK		0x0140
#define SGX_CR_TIMER			0x0144
/* TIMER counts the core clock / 16 (sgx544-a31.md, "The GPU timer") */
#define SGX_TIMER_CORE_CLOCKS_PER_TICK	16
#define SGX544_CR_EVENT_STATUS2_DCU_INVAL_SHIFT		7
#define SGX544_CR_EVENT_STATUS2_DCU_INVAL_FLAG		BIT(SGX544_CR_EVENT_STATUS2_DCU_INVAL_SHIFT)

/* ---- the EDM: event PDS, kicks, code bases (sgx544-a31.md, "Starting a task") */
#define SGX_CR_USE_CODE_BASE_0		0x0a0c
#define SGX_USE_CODE_BASES		16
#define   SGX544_USE_CODE_BASE_ADDR_MASK	GENMASK(25, 0)
#define   SGX544_USE_CODE_BASE_DM_MASK		GENMASK(27, 26)
#define SGX544_USE_CODE_BASE_UNIT_SHIFT		6
/* pvrsgx_core.c: the address below the data master's field, dm_shift 25 / 24 */
#define   SGX545_USE_CODE_BASE_ADDR_MASK	GENMASK(24, 0)
#define SGX545_USE_CODE_BASE_UNIT_SHIFT		7
#define   SGX530_USE_CODE_BASE_ADDR_MASK	GENMASK(23, 0)
#define SGX530_USE_CODE_BASE_UNIT_SHIFT		8
#define SGX_CR_EVENT_PDS_ENABLE		0x0a58
#define SGX_CR_EVENT_PDS_BASE		0x0a68
#define SGX_CR_EVENT_PDS_DATA0		0x0a6c
#define SGX_CR_EVENT_PDS_DATA1		0x0a70
/* what core 0's EVENT_PDS_ENABLE holds, and bank 0's (the master's) */
#define SGX544_CORE_EVENT_PDS_ENABLE_HOLDS_RAW	0x37fcbfff
#define SGX544_MASTER_EVENT_PDS_ENABLE_HOLDS_RAW	0x0804300f
#define SGX_CR_EVENT_KICKER		0x0ac4
#define SGX_CR_EVENT_KICK		0x0ac8	/* the SGX545's and SGX530's doorbell (UKERNEL.md section 3) */
#define   SGX_CR_EVENT_KICK_NOW_SHIFT		0
#define   SGX_CR_EVENT_KICK_NOW_FLAG		BIT(SGX_CR_EVENT_KICK_NOW_SHIFT)
#define SGX_CR_EVENT_TIMER		0x0acc
#define   SGX_CR_EVENT_TIMER_RUN_SHIFT		24
#define   SGX_CR_EVENT_TIMER_RUN_FLAG		BIT(SGX_CR_EVENT_TIMER_RUN_SHIFT)
#define   SGX_CR_EVENT_TIMER_PERIOD_MASK	GENMASK(23, 0)
#define SGX544_CR_EVENT_KICK2		0x0ac0
/* the SGX545's second doorbell, the host's init kick (UKERNEL.md, SGX_FEATURE_MULTI_EVENT_KICK) */
#define SGX545_CR_EVENT_KICK2		0x0ae8
#define   SGX_CR_EVENT_KICK2_NOW_SHIFT		0
#define   SGX_CR_EVENT_KICK2_NOW_FLAG		BIT(SGX_CR_EVENT_KICK2_NOW_SHIFT)
/* sgx544-a31.md "The first task ran": each reads 0x00010000 at idle; 0x0b10's low half counts fa440700 ends */
#define SGX544_CR_EDM_BUSY_A		0x0b10
#define SGX544_CR_EDM_BUSY_B		0x0b1c
#define   SGX544_CR_EDM_BUSY_IDLE_RAW		0x00010000
#define   SGX544_CR_EDM_BUSY_A_ENDS_MASK	GENMASK(15, 0)
/* polled for b0 after an idf; reads b0 set in every bank (round 3), what it is not known */
#define SGX544_CR_0B04			0x0b04
#define   SGX544_CR_0B04_B0_SHIFT		0
#define   SGX544_CR_0B04_B0_FLAG		BIT(SGX544_CR_0B04_B0_SHIFT)

/* ---- the PDS cache invalidates (sgxsim.py install_hw_model) ------------- */
#define SGX_CR_PDS_INV0			0x0ad0
#define SGX_CR_PDS_INV1			0x0ad4
#define SGX_CR_PDS_INV2			0x0ad8
#define SGX_CR_PDS_INV3			0x0adc
#define SGX_CR_PDS_INV_CSC		0x0ae0
#define SGX_CR_USE_INVAL		0x0a08
#define   SGX_CR_PDS_INV_REQ_SHIFT		0
#define   SGX_CR_PDS_INV_REQ_FLAG		BIT(SGX_CR_PDS_INV_REQ_SHIFT)
/* the done groups in 0x0138, from sgxsim.py (the SGX545's) and sgx544-a31.md "First transfers" (0x5) */
#define   SGX_CR_INV_DONE_PDS0_RAW		0x00000004
#define   SGX_CR_INV_DONE_PDS1_RAW		0x00000008
#define   SGX_CR_INV_DONE_CSC_RAW		0x00000003
#define   SGX_CR_INV_DONE_USE_RAW		0x00000060
#define   SGX544_CR_INV_DONE_3D_RAW		0x00000005
/* the SGX530's (ukernel/cores/sgx530/core.usasm: a host probe on an OMAP3630 board) */
#define   SGX530_CR_INV_DONE_PDS0_RAW		0x00000022
#define   SGX530_CR_INV_DONE_PDS1_RAW		0x00000044
#define   SGX530_CR_INV_DONE_PDS2_RAW		0x00000088
#define   SGX530_CR_INV_DONE_PDS3_RAW		0x00000110
#define   SGX530_CR_INV_DONE_CSC_RAW		0x00000001
/* the PDS code base (pvrsgx_regs.h); the SGX530's event PDS base counts from it (pvrsgx_fw.c) */
#define SGX_CR_PDS_EXEC_BASE		0x0ab8

/* ---- the DCU (pvrsgx_hw.h names; sgx544-a31.md "Cache units") ----------- */
#define SGX544_CR_DCU_INVAL		0x0810
#define   SGX544_CR_DCU_INVAL_START_SHIFT	0
#define   SGX544_CR_DCU_INVAL_START_FLAG	BIT(SGX544_CR_DCU_INVAL_START_SHIFT)
#define SGX544_CR_TCU_INVAL		0x0808
#define   SGX544_CR_TCU_INVAL_START_SHIFT	0
#define   SGX544_CR_TCU_INVAL_START_FLAG	BIT(SGX544_CR_TCU_INVAL_START_SHIFT)

/* ---- the BIF and its MMU (pvrsgx_hw.h, sgx544-a31.md "The first task ran") */
#define SGX_CR_BIF_CTRL			0x0c00
#define   SGX_CR_BIF_CTRL_INVALDC_SHIFT		3
#define   SGX_CR_BIF_CTRL_INVALDC_FLAG		BIT(SGX_CR_BIF_CTRL_INVALDC_SHIFT)
#define   SGX_CR_BIF_CTRL_CLEAR_FAULT_SHIFT	4
#define   SGX_CR_BIF_CTRL_CLEAR_FAULT_FLAG	BIT(SGX_CR_BIF_CTRL_CLEAR_FAULT_SHIFT)
/* the MMU bypass bits the MP reset leaves (0x000ef600); model: any of them set bypasses every requestor */
#define   SGX544_CR_BIF_CTRL_RESET_RAW		0x000ef600
#define SGX_CR_BIF_INT_STAT		0x0c04
#define   SGX_CR_BIF_INT_STAT_FAULT_REQ_MASK	GENMASK(13, 0)
#define   SGX_CR_BIF_INT_STAT_FAULT_TYPE_MASK	GENMASK(18, 16)
#define   SGX_CR_BIF_INT_STAT_FAULT_TYPE_VAL_UNMAPPED	1
#define   SGX_CR_BIF_INT_STAT_FLUSH_COMPLETE_SHIFT	19
#define   SGX_CR_BIF_INT_STAT_FLUSH_COMPLETE_FLAG	BIT(SGX_CR_BIF_INT_STAT_FLUSH_COMPLETE_SHIFT)
/* the SGX530's and SGX535's: requestor b0-13, read/write b14, flush complete b15 */
#define   SGX530_CR_BIF_INT_STAT_RW_FLAG	BIT(14)
#define   SGX530_CR_BIF_INT_STAT_FLUSH_COMPLETE_FLAG	BIT(15)
#define SGX_CR_BIF_FAULT		0x0c08
#define SGX_CR_BIF_DIR_LIST_BASE0	0x0c84
#define SGX_CR_BIF_DIR_LIST_BASE1	0x0c38
#define SGX544_CR_BIF_CTRL_INVAL	0x0c34
#define SGX_CR_BIF_BANK_SET		0x0c74
#define SGX_CR_BIF_BANK0		0x0c78
#define   SGX_CR_BIF_BANK0_INDEX_EDM_MASK	GENMASK(3, 0)
#define   SGX_CR_BIF_BANK0_INDEX_TA_MASK	GENMASK(7, 4)
#define   SGX_CR_BIF_BANK0_INDEX_HOST_MASK	GENMASK(11, 8)
#define   SGX_CR_BIF_BANK0_INDEX_3D_MASK	GENMASK(15, 12)
#define   SGX_CR_BIF_BANK0_INDEX_2D_MASK	GENMASK(19, 16)
#define SGX_CR_BIF_MEM_REQ_STAT		0x0ca8
/* the fault requesters seen (sgx544-a31.md, "The first task ran", "First transfers") */
#define SGX544_BIF_REQ_ISP_SHIFT		7
#define SGX544_BIF_REQ_USSE_CODE_SHIFT		12
#define SGX544_BIF_REQ_PDS_SHIFT		13
/* model: the USSE's data requests report as the code fetch's requestor (no doc) */
#define SGX544_BIF_REQ_USSE_DATA_SHIFT		SGX544_BIF_REQ_USSE_CODE_SHIFT
#define SGX544_CR_0BB4			0x0bb4	/* the 3D's directory choice: 0 = list 0 */
#define   SGX544_CR_0BB4_RESET_RAW		0x00000001
#define SGX_MAX_DIR_LISTS		16

#define SGX_MMU_PAGE_SHIFT		12
#define SGX_MMU_PAGE_BYTES		(1u << SGX_MMU_PAGE_SHIFT)
#define SGX_MMU_PT_SHIFT		10
#define SGX_MMU_ADDR_MASK		GENMASK(31, 12)
#define SGX_MMU_PT_INDEX_MASK		GENMASK(21, 12)
#define SGX_MMU_PD_INDEX_MASK		GENMASK(31, 22)
#define SGX_MMU_PDE_VALID_SHIFT		0
#define SGX_MMU_PDE_VALID_FLAG		BIT(SGX_MMU_PDE_VALID_SHIFT)
#define SGX_MMU_PTE_VALID_SHIFT		0
#define SGX_MMU_PTE_VALID_FLAG		BIT(SGX_MMU_PTE_VALID_SHIFT)
#define SGX_MMU_PTE_WRITEONLY_SHIFT	1
#define SGX_MMU_PTE_WRITEONLY_FLAG	BIT(SGX_MMU_PTE_WRITEONLY_SHIFT)
#define SGX_MMU_PTE_READONLY_SHIFT	2
#define SGX_MMU_PTE_READONLY_FLAG	BIT(SGX_MMU_PTE_READONLY_SHIFT)

/* ---- the DPM loads and ops (sgxsim.py install_hw_model) ----------------- */
#define SGX_CR_DPM_3D_FREE_LOAD		0x0680
#define SGX_CR_DPM_TA_FREE_LOAD		0x0684
#define   SGX_CR_DPM_FREE_LOAD_RUN_SHIFT	0
#define   SGX_CR_DPM_FREE_LOAD_RUN_FLAG		BIT(SGX_CR_DPM_FREE_LOAD_RUN_SHIFT)
#define   SGX_CR_EVENT_STATUS2_TA_FREE_LOADED_SHIFT	0
#define   SGX_CR_EVENT_STATUS2_TA_FREE_LOADED_FLAG	BIT(SGX_CR_EVENT_STATUS2_TA_FREE_LOADED_SHIFT)
#define   SGX_CR_EVENT_STATUS2_3D_FREE_LOADED_SHIFT	1
#define   SGX_CR_EVENT_STATUS2_3D_FREE_LOADED_FLAG	BIT(SGX_CR_EVENT_STATUS2_3D_FREE_LOADED_SHIFT)
#define SGX_CR_DPM_TA_STATE_CTL		0x0694
#define SGX_CR_DPM_3D_STATE_CTL		0x0698
#define   SGX_CR_DPM_STATE_CTL_STORE_SHIFT	0
#define   SGX_CR_DPM_STATE_CTL_STORE_FLAG	BIT(SGX_CR_DPM_STATE_CTL_STORE_SHIFT)
#define   SGX_CR_DPM_STATE_CTL_CLEAR_SHIFT	1
#define   SGX_CR_DPM_STATE_CTL_CLEAR_FLAG	BIT(SGX_CR_DPM_STATE_CTL_CLEAR_SHIFT)
#define   SGX_CR_DPM_STATE_CTL_LOAD_SHIFT	2
#define   SGX_CR_DPM_STATE_CTL_LOAD_FLAG	BIT(SGX_CR_DPM_STATE_CTL_LOAD_SHIFT)
/* their EVENT_STATUS done bits: TA store/clear/load, 3D store/clear/load */
#define   SGX_DPM_TA_STORE_DONE_RAW		0x00000010
#define   SGX_DPM_TA_CLEAR_DONE_RAW		0x00000040
#define   SGX_DPM_TA_LOAD_DONE_RAW		0x00000020
#define   SGX_DPM_3D_STORE_DONE_RAW		0x00000080
#define   SGX_DPM_3D_CLEAR_DONE_RAW		0x00000200
#define   SGX_DPM_3D_LOAD_DONE_RAW		0x00000100
#define SGX_CR_OTPM			0x024c
#define   SGX_CR_OTPM_INVAL_SHIFT		0
#define   SGX_CR_OTPM_INVAL_FLAG		BIT(SGX_CR_OTPM_INVAL_SHIFT)
/* the state load's bit (0x024c = 2 after the DPM loads), done in EVENT_STATUS b21 below */
#define   SGX_CR_OTPM_LOAD_SHIFT		1
#define   SGX_CR_OTPM_LOAD_FLAG			BIT(SGX_CR_OTPM_LOAD_SHIFT)
#define   SGX_CR_OTPM_CLEAR_SHIFT		3
#define   SGX_CR_OTPM_FLUSH_SHIFT		2	/* our kernel's store: 0x024c = 4 */
#define   SGX_CR_OTPM_FLUSH_FLAG		BIT(SGX_CR_OTPM_FLUSH_SHIFT)
#define   SGX_CR_OTPM_CLEAR_FLAG		BIT(SGX_CR_OTPM_CLEAR_SHIFT)
#define   SGX_CR_EVENT_STATUS_OTPM_FLUSHED_SHIFT	19	/* the store waits for it (pvrsgx_ta.c) */
#define   SGX_CR_EVENT_STATUS_OTPM_FLUSHED_FLAG	BIT(SGX_CR_EVENT_STATUS_OTPM_FLUSHED_SHIFT)
#define   SGX_CR_EVENT_STATUS_OTPM_INVAL_SHIFT	20
#define   SGX_CR_EVENT_STATUS_OTPM_INVAL_FLAG	BIT(SGX_CR_EVENT_STATUS_OTPM_INVAL_SHIFT)
/* C (2026-12-15, A31): after 0x0694 = 4, 0x0698 = 4, 0x024c = 2, EVENT_STATUS reads 0x00200100 */
#define   SGX_CR_EVENT_STATUS_OTPM_LOADED_SHIFT	21
#define   SGX_CR_EVENT_STATUS_OTPM_LOADED_FLAG	BIT(SGX_CR_EVENT_STATUS_OTPM_LOADED_SHIFT)
#define   SGX_CR_EVENT_STATUS2_OTPM_CLEAR_SHIFT	12
#define   SGX_CR_EVENT_STATUS2_OTPM_CLEAR_FLAG	BIT(SGX_CR_EVENT_STATUS2_OTPM_CLEAR_SHIFT)
/* the invalidate's second event: our kernel's first-kick clear waits for it after
 * 0x024c = 1, and gets it on the hardware (pvrsgx_ta.c, "first-kick clear, second event") */
#define   SGX_CR_EVENT_STATUS2_OTPM_INVAL_SHIFT	5
#define   SGX_CR_EVENT_STATUS2_OTPM_INVAL_FLAG	BIT(SGX_CR_EVENT_STATUS2_OTPM_INVAL_SHIFT)
#define SGX_CR_TPC			0x0224
#define   SGX_CR_TPC_FLUSH_SHIFT		30
#define   SGX_CR_TPC_FLUSH_FLAG			BIT(SGX_CR_TPC_FLUSH_SHIFT)
#define   SGX_CR_EVENT_STATUS_TPC_FLUSH_SHIFT	10
#define   SGX_CR_EVENT_STATUS_TPC_FLUSH_FLAG	BIT(SGX_CR_EVENT_STATUS_TPC_FLUSH_SHIFT)
/* the DPM commit (ukernel/cores/sgx544/core.usasm, CR_DPM_COMMIT): EVENT_STATUS b0 when done */
#define SGX544_CR_DPM_COMMIT		0x06a4
#define   SGX544_CR_DPM_COMMIT_RUN_SHIFT	0
#define   SGX544_CR_DPM_COMMIT_RUN_FLAG		BIT(SGX544_CR_DPM_COMMIT_RUN_SHIFT)
#define   SGX_CR_EVENT_STATUS_DPM_COMMIT_SHIFT	0
#define   SGX_CR_EVENT_STATUS_DPM_COMMIT_FLAG	BIT(SGX_CR_EVENT_STATUS_DPM_COMMIT_SHIFT)
/* the 3D's page return: 3 hands its scene's pages back at the render's end, 0 keeps them
 * (drm/powervr_sgx/pvrsgx_ta.c, SGX544_TA_DPM_063C_*); the return raises b0 above, the
 * "pages freed" event the microkernel waits for after a render (ta-3d-single-list.md) */
#define SGX544_CR_DPM_3D_RETURN		0x063c
#define   SGX544_CR_DPM_3D_RETURN_KEEP_VAL	0

/* ---- the master (pvrsgx_hw.h; sgx544-a31.md "Core clocks before the first core access") */
/*
 * MASTER_CORE: the enabled cores - 1. b0-1 C (the A31's 1, the MP3's 2); ASSUMPTION: b0-3
 * for the virtual parts past four cores (docs/porting/sgx544-emulator.md, "Virtual parts").
 */
#define SGX544_CR_MASTER_CORE		0x4000
#define   SGX544_CR_MASTER_CORE_ENABLED_MASK	GENMASK(3, 0)
#define   SGX544_CR_MASTER_CORE_RESET_RAW	0x00000003
/*
 * 0x4004: a 2-bit gate field per core, b(2c)-b(2c+1); 2 automatic (0xa on the MP2, 0x2a the
 * MP3's). C: on the MP3, 0xa left core 2's bank stalling the bus. ASSUMPTION: any nonzero
 * field lets its core's bank answer, a zero field hangs it, for every core.
 */
#define SGX544_CR_MASTER_CLKGATECTL_4004	0x4004
#define   SGX544_CR_MASTER_CLKGATECTL_4004_CORE_BITS	2
#define   SGX544_CR_MASTER_CLKGATECTL_4004_CORE_MASK(c)	\
	GENMASK(SGX544_CR_MASTER_CLKGATECTL_4004_CORE_BITS * (c) + 1, \
		SGX544_CR_MASTER_CLKGATECTL_4004_CORE_BITS * (c))
/*
 * 0x4008: core c's clock status at b(c), the bits b(n)-b3 above an n-core part's cores
 * reading 1: the A31's 0xc (C), the MP3's 0x8 (C), 0 from four cores (ASSUMPTION). The
 * cores' bits read 0, idle, as their CLKGATESTATUS does between tasks (model).
 */
#define SGX544_CR_MASTER_CLKGATESTATUS_4008	0x4008
#define   SGX544_CR_MASTER_CLKGATESTATUS_4008_ABOVE_LAST	3
#define   SGX544_CR_MASTER_CLKGATESTATUS_4008_RAW_FOR(cores)	\
	((cores) > SGX544_CR_MASTER_CLKGATESTATUS_4008_ABOVE_LAST ? 0u : \
	 GENMASK(SGX544_CR_MASTER_CLKGATESTATUS_4008_ABOVE_LAST, (cores)))
#define   SGX544_CR_MASTER_CLKGATESTATUS_4008_RAW	SGX544_CR_MASTER_CLKGATESTATUS_4008_RAW_FOR(2)
/* the count in b8-11 (C on two and three); ASSUMPTION: sixteen reads 0 there */
#define SGX544_CR_MASTER_CORE_ID	0x4010
#define   SGX544_CR_MASTER_CORE_ID_CORES_MASK	GENMASK(11, 8)
#define SGX544_CR_MASTER_CORE_REVISION	0x4014
#define SGX544_CR_MASTER_CLKGATECTL_4020	0x4020
#define SGX544_CR_MASTER_CLKGATESTATUS_4024	0x4024
#define SGX544_CR_MASTER_SOFT_RESET	0x4080
#define SGX544_CR_MASTER_EVENT_PDS_ENABLE	0x4a58
#define SGX544_CR_MASTER_BIF_CTRL	0x4c00
#define SGX544_CR_MASTER_SLC_CTRL	0x4d00
#define   SGX544_CR_MASTER_SLC_CTRL_RESET_RAW	0x0000c000
#define SGX544_CR_MASTER_SLC_CTRL_BYPASS	0x4d04
#define   SGX544_CR_MASTER_SLC_CTRL_BYPASS_RESET_RAW	0x00000001
/* the SLC step our kernel runs with the first kick's invalidates: a command, a poll of
 * the status's b2, an acknowledge (drm/powervr_sgx/pvrsgx_ta.c, sgx544_ta_first_seq b7) */
#define SGX544_CR_MASTER_SLC_STATUS	0x4d10
/* hardware (round 4): 5 at rest (b0 and b2); b1 set by a write to 0x4d2c */
#define   SGX544_CR_MASTER_SLC_STATUS_RESET_RAW	0x00000005
#define   SGX544_CR_MASTER_SLC_STATUS_FLUSHED_SHIFT	1
#define   SGX544_CR_MASTER_SLC_STATUS_FLUSHED_FLAG	BIT(SGX544_CR_MASTER_SLC_STATUS_FLUSHED_SHIFT)
#define   SGX544_CR_MASTER_SLC_STATUS_DONE_SHIFT	2
#define   SGX544_CR_MASTER_SLC_STATUS_DONE_FLAG	BIT(SGX544_CR_MASTER_SLC_STATUS_DONE_SHIFT)
#define   SGX544_CR_MASTER_SLC_STATUS_ACK_MASK	(SGX544_CR_MASTER_SLC_STATUS_FLUSHED_FLAG | \
						 SGX544_CR_MASTER_SLC_STATUS_DONE_FLAG)
#define SGX544_CR_MASTER_SLC_ACK	0x4d14
/* the SLC command (round 4 read the other group's op 5 as a wait for it: that was lock #0, usse2.c K_LOCK) */
#define SGX544_CR_MASTER_SLC_FLUSH	0x4d2c
#define SGX544_CR_MASTER_SLC_CMD	0x4d34
#define   SGX544_CR_MASTER_SLC_CMD_RESET_RAW	0x000000f0	/* hardware: read at rest */
/* the master's command handshake on its scene buffer (pvrsgx_ta.c, ta_master_cmd): a
 * command (1 clear, 2 load, 4 store), polls of 0x4360 b0 and of the command's bit in
 * 0x436c, then an acknowledge of the same bits */
#define SGX544_CR_MASTER_CMD_STATUS	0x4360
#define   SGX544_CR_MASTER_CMD_STATUS_BUSY_SHIFT	0
#define   SGX544_CR_MASTER_CMD_STATUS_BUSY_FLAG	BIT(SGX544_CR_MASTER_CMD_STATUS_BUSY_SHIFT)
#define SGX544_CR_MASTER_CMD		0x4368
#define SGX544_CR_MASTER_CMD_DONE	0x436c
#define SGX544_CR_MASTER_CMD_ACK	0x4370
/* reset values (sgx544-a31.md "The first task ran") */
#define SGX544_CR_MASTER_4808		0x4808
#define   SGX544_CR_MASTER_4808_RESET_RAW	0x00010000
#define SGX544_CR_MASTER_4144		0x4144
#define   SGX544_CR_MASTER_4144_RESET_RAW	0x004003e8
#define SGX544_CR_0AB8			0x0ab8
#define   SGX544_CR_0AB8_RESET_RAW		0x00000004
#define SGX544_CR_0804			0x0804
#define   SGX535_CR_0804_DC_INVAL_FLAG		BIT(28)
#define   SGX535_CR_EVENT_STATUS_DC_INVAL_DONE_FLAG	BIT(26)
#define   SGX544_CR_0804_RESET_RAW		0x00000600
/* b28 starts the MADD cache invalidate, done in EVENT_STATUS b26 (sgxsim.py cr804) */
#define   SGX_CR_0804_MADD_INVAL_SHIFT		28
#define   SGX_CR_0804_MADD_INVAL_FLAG		BIT(SGX_CR_0804_MADD_INVAL_SHIFT)
/*
 * the clock writes switch the cores on: the A31's 0x4000 = 1; the model takes any write of
 * 0x4000 that enables at most the part's cores as the one
 */
#define SGX544_CR_MASTER_CORE_CLOCKS_ON_RAW	0x00000001

/* ---- TI's OCP wrapper (sgx544-omap4470.md) ------ */
#define SGX_OCP_DEBUG_CONFIG		0xff08
#define   SGX_OCP_DEBUG_CONFIG_INT_BYPASS_SHIFT	31
#define   SGX_OCP_DEBUG_CONFIG_INT_BYPASS_FLAG	BIT(SGX_OCP_DEBUG_CONFIG_INT_BYPASS_SHIFT)

/*
 * ---- The SGX544 3D: the registers a 3D-only render's command programs ----
 * (ukernel/cores/sgx544/core.usasm's T3_CMD table, the SGX545's offsets;
 * drm/powervr_sgx/pvrsgx_transfer.c pvrsgx_transfer_job_build() and
 * pvrsgx_transfer_sgx544_setup(), pvrsgx_fwif.h XTR_*)
 */
#define SGX544_CR_3D_KICK			0x0428	/* 1 starts the 3D (the microkernel's k_transfer) */
#define   SGX544_CR_3D_KICK_START_SHIFT		0
#define   SGX544_CR_3D_KICK_START_FLAG		BIT(SGX544_CR_3D_KICK_START_SHIFT)
#define SGX544_CR_3D_RENDER_TYPE		0x0404	/* command word 3 */
#define   SGX544_RENDER_TYPE_VAL_REGIONS	0	/* walk the region headers */
#define   SGX544_RENDER_TYPE_VAL_TRANSFER	3	/* the background object over the tile range */
#define SGX544_CR_ISP_RGN_BASE			0x0408	/* the region headers core 0 walks */
#define SGX544_CR_3D_FIRST_TILE			0x040c	/* word 12: x b0-15, y b16-31, in 32-pixel tiles */
#define SGX544_CR_3D_LAST_TILE			0x0410	/* word 13 */
#define   SGX544_3D_TILE_X_MASK			GENMASK(15, 0)
#define   SGX544_3D_TILE_Y_MASK			GENMASK(31, 16)
#define SGX544_CR_ISP_IPFMISC			0x0414	/* word 5: b8 empty tiles processed */
#define   SGX544_IPFMISC_PROCESS_EMPTY_SHIFT	8
#define   SGX544_IPFMISC_PROCESS_EMPTY_FLAG	BIT(SGX544_IPFMISC_PROCESS_EMPTY_SHIFT)
#define SGX544_CR_ISP_BG_DEPTH			0x04b8	/* word 2: the background's depth, float32 bits */
#define SGX544_CR_ISP_BGOBJ			0x04bc	/* word 1: 0x300 the background object on, 0x200 off */
#define   SGX544_ISP_BGOBJ_ON_SHIFT		8
#define   SGX544_ISP_BGOBJ_ON_FLAG		BIT(SGX544_ISP_BGOBJ_ON_SHIFT)
/*
 * The occlusion-query results (drm/powervr_sgx/pvrsgx_transfer.c sgx544_vis_setup, the uapi's
 * DRM_POWERVR_SGX_EXT_VIS_RESULTS): each core's base of the render's page of result words. A
 * draw of a query (ISP A SGX544_ISPA_VIS_*) writes 1 to the word its ISP B word's index names
 * when one of its samples passes, never a count, and nothing writes a 0 over it.
 */
#define SGX544_CR_VIS_RESULTS_BASE		0x04c0
#define SGX544_CR_ISP_BG_OBJECT			0x04c4	/* word 0: 0x2000000 | block offset >> 4 */
#define   SGX544_BG_OBJECT_BLOCK_MASK		GENMASK(23, 0)
#define   SGX544_BG_OBJECT_BLOCK_UNIT_BYTES	16
#define SGX544_CR_RGN_WALK			0x0510	/* the master's: core 1's region array, then core 2's... */
/*
 * Core c's region-array word in the master (c >= 1): 0x0510 + 4 (c - 1) for cores 1-3
 * (cores 1 and 2 C), then past the stride word at 0x051c (SGX544_MASTER_RGN_STRIDE in
 * drm/powervr_sgx/pvrsgx_transfer.c) from 0x0520 (ASSUMPTION).
 */
#define SGX544_CR_RGN_WALK_CORES_BEFORE_STRIDE	4
#define SGX544_CR_RGN_WALK_PAST_STRIDE		0x0520
#define SGX544_CR_RGN_WALK_CORE(c)					\
	((c) < SGX544_CR_RGN_WALK_CORES_BEFORE_STRIDE ?			\
	 SGX544_CR_RGN_WALK + 4u * ((c) - 1) :				\
	 SGX544_CR_RGN_WALK_PAST_STRIDE + 4u * ((c) - SGX544_CR_RGN_WALK_CORES_BEFORE_STRIDE))
#define SGX544_CR_PIXEL_EVENT_PDS		0x0a5c	/* word 9: the pixel-event program's address */
#define SGX544_CR_PIXEL_EVENT_ROWS		0x0a60	/* word 10: its data rows */
#define SGX_CR_BIF_TA_REQ_BASE			0x0c90	/* the TA's request base */
#define SGX_CR_BIF_3D_REQ_BASE			0x0cac	/* word 6: the 3D's request base */
/*
 * Depth and stencil kept across renders (ZLS), as our kernel programs them
 * (drm/powervr_sgx/pvrsgx_transfer.c, sgx544_zls_setup; sgx544-a31.md "Spec answers",
 * Q1, probable). The plane addresses are offsets from BIF_ZLS_REQ_BASE, and a plane is
 * the target's 32 x 32 blocks in rows, each block's pixels in rows: a float a pixel for
 * depth, a byte for stencil (sgx_tex544.h SGX544_DEPTH_BLOCK).
 */
#define SGX_CR_BIF_ZLS_REQ_BASE			0x0cb0
/* the size of a polygon-offset unit, a signed power of two (pvrsgx_transfer.c SGX544_CR_DEPTH_BIAS) */
#define SGX544_CR_DEPTH_BIAS			0x0424
#define   SGX544_DEPTH_BIAS_LOG2_VAL_OURS	(-20)	/* our kernel's, 8 float32 steps */
#define   SGX544_DEPTH_BIAS_LOG2_MASK		GENMASK(7, 0)
#define   SGX544_DEPTH_BIAS_OURS		(SGX544_DEPTH_BIAS_LOG2_VAL_OURS & SGX544_DEPTH_BIAS_LOG2_MASK)
#define SGX544_CR_ZLS_CTL			0x0480
#define   SGX544_ZLS_CTL_FORCE_LOAD_SHIFT	1
#define   SGX544_ZLS_CTL_FORCE_LOAD_FLAG	BIT(SGX544_ZLS_CTL_FORCE_LOAD_SHIFT)
#define   SGX544_ZLS_CTL_FORCE_STORE_SHIFT	2
#define   SGX544_ZLS_CTL_FORCE_STORE_FLAG	BIT(SGX544_ZLS_CTL_FORCE_STORE_SHIFT)
#define   SGX544_ZLS_CTL_STRIDE_MASK		GENMASK(9, 3)	/* 32-pixel tiles across, less one (b3-9 at least) */
#define   SGX544_ZLS_CTL_STENCIL_LOAD_SHIFT	13
#define   SGX544_ZLS_CTL_STENCIL_LOAD_FLAG	BIT(SGX544_ZLS_CTL_STENCIL_LOAD_SHIFT)
#define   SGX544_ZLS_CTL_DEPTH_LOAD_SHIFT	14
#define   SGX544_ZLS_CTL_DEPTH_LOAD_FLAG	BIT(SGX544_ZLS_CTL_DEPTH_LOAD_SHIFT)
#define   SGX544_ZLS_CTL_STENCIL_STORE_SHIFT	17
#define   SGX544_ZLS_CTL_STENCIL_STORE_FLAG	BIT(SGX544_ZLS_CTL_STENCIL_STORE_SHIFT)
#define   SGX544_ZLS_CTL_DEPTH_STORE_SHIFT	18
#define   SGX544_ZLS_CTL_DEPTH_STORE_FLAG	BIT(SGX544_ZLS_CTL_DEPTH_STORE_SHIFT)
#define SGX544_CR_ZLS_DEPTH_LOAD		0x0484
#define SGX544_CR_ZLS_DEPTH_STORE		0x0488
#define SGX544_CR_ZLS_STENCIL_LOAD		0x048c
#define SGX544_CR_ZLS_STENCIL_STORE		0x0490
#define   SGX544_ZLS_STENCIL_B0_SHIFT		0	/* set in every stencil word; meaning unknown */
#define   SGX544_ZLS_STENCIL_B0_FLAG		BIT(SGX544_ZLS_STENCIL_B0_SHIFT)
/* EVENT_STATUS b18: the pixel back end ended the render (sgx544-a31.md "End of tile", K) */
#define   SGX_CR_EVENT_STATUS_PIXELBE_END_RENDER_SHIFT	18
#define   SGX_CR_EVENT_STATUS_PIXELBE_END_RENDER_FLAG	BIT(SGX_CR_EVENT_STATUS_PIXELBE_END_RENDER_SHIFT)

/*
 * ---- The SGX544 TA: the registers the kernel sets for a kick ----------------
 * (drm/powervr_sgx/pvrsgx_ta.c SGX544_TA_*; the TA runs on core 0 alone)
 */
#define SGX544_CR_TA_KICK			0x0200
#define   SGX544_TA_KICK_RUN_SHIFT		0
#define   SGX544_TA_KICK_RUN_FLAG		BIT(SGX544_TA_KICK_RUN_SHIFT)
#define SGX544_CR_TA_LAST_TILE			0x0210	/* the render's last tile: x b0 up, y b12 up */
#define   SGX544_TA_LAST_TILE_X_MASK		GENMASK(11, 0)
#define   SGX544_TA_LAST_TILE_Y_MASK		GENMASK(23, 12)
#define SGX544_CR_TA_FLAGS			0x0218
#define SGX544_CR_TA_RGN			0x021c	/* the region headers the TA marks */
/* the region-header clear (sgx544_ta.c sgxemu_ta_region_clear): b0 starts it, it reads 0 */
#define SGX544_CR_TA_RGN_CLEAR			0x0380
#define   SGX544_TA_RGN_CLEAR_RUN_SHIFT		0
#define   SGX544_TA_RGN_CLEAR_RUN_FLAG		BIT(SGX544_TA_RGN_CLEAR_RUN_SHIFT)
/* EVENT_STATUS2 b5: the clear is done (hardware, with no OTPM write) */
#define   SGX544_EVENT_STATUS2_RGN_CLEARED_SHIFT	5
#define   SGX544_EVENT_STATUS2_RGN_CLEARED_FLAG	BIT(SGX544_EVENT_STATUS2_RGN_CLEARED_SHIFT)
#define SGX544_CR_TA_VDM			0x0238	/* the VDM control stream */
#define SGX544_CR_TA_SCREEN			0x0248	/* pixels less one: width b0 up, height b12 up */
#define   SGX544_TA_SCREEN_WIDTH_MASK		GENMASK(11, 0)
#define   SGX544_TA_SCREEN_HEIGHT_MASK		GENMASK(23, 12)
#define SGX544_CR_TA_SAMPLES			0x0250	/* the sample positions: 4x when not the 1x value */
/* the 3D's sample positions (pvrsgx_transfer.c SGX544_CR_SAMPLE_POS): a byte a sample from the low
 * one, x b0-3 and y b4-7 in sixteenths of a pixel; 0x88 (the center) one sample, else 4x */
#define SGX544_CR_3D_SAMPLE_POS			0x04c8
#define   SGX544_SAMPLE_POS_1X_VAL		0x00000088u
#define   SGX544_SAMPLE_POS_4X_VAL		0xeaa26e26u
#define   SGX544_SAMPLE_POS_X_MASK		GENMASK(3, 0)
#define   SGX544_SAMPLE_POS_Y_MASK		GENMASK(7, 4)
#define   SGX544_SAMPLE_POS_BITS		8
#define   SGX544_SAMPLE_POS_UNIT		16.0f
/* EVENT_STATUS b13: the TA finished (pvrsgx_ta.c SGX544_TA_EVENT_STATUS_TA_FINISHED) */
#define   SGX544_EVENT_STATUS_TA_FINISHED_SHIFT	13
#define   SGX544_EVENT_STATUS_TA_FINISHED_FLAG	BIT(SGX544_EVENT_STATUS_TA_FINISHED_SHIFT)

#endif /* SGXEMU_HW_H */
