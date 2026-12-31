// SPDX-License-Identifier: MIT
/* Copyright © 2026 Joseph Telaak */

/*
 * The USSE1's core: hw 05 (moves), 09 and 0f (test, testmask), 0a-0e (bitwise), 14-17 and 1a
 * (integer), 1c (smp), 1d and 1e (memory) and 1f (special). Each word is decoded, run and
 * printed here; usse1_float.c runs and prints the other classes. Encodings and text are
 * mesa/src/sgx/isa/sgx.xml's, printed as sgx-disasm prints them; what a word does is
 * docs/ISA.md's, with tools/ukernel/emu.py for the microkernel's subset. The task's entry
 * points are at the end.
 *
 * Model notes (each marked model: where it is decided):
 *  - a word whose predicate is false is skipped, [end] or not (emu.py);
 *  - a mask with rcnt clear runs the iterations its bits name; a mov with mask 0 runs once
 *    on the SGX545 and not at all on the SGX530 (hardware, ISA.md "Encoding conventions");
 *  - ld/st address as emu.py's addrs() (UKERNEL.md); .l, .t, preinc, range, .q and moe
 *    with a repeat stop the task;
 *  - the link register holds a byte address; savl and setl move it as an instruction
 *    index from the task's code base, as ba counts;
 *  - forms the docs give no meaning for stop the task as "not modeled".
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "usse1.h"

/* ---- slot raw values (usse1.h: number | bank << 7 | extension << 9) ------ */

#define SLOT_NUM_MASK		GENMASK(6, 0)
#define SLOT_NOEXT_MASK		GENMASK(8, 0)	/* number and bank */
#define SLOT_BANK_SHIFT		7
#define SLOT_EXT_SHIFT		9
#define   SLOT_SRC_BANK_VAL_IMM		2	/* bank 2 + extension: an immediate */
#define DST1_BANK_SHIFT		7		/* #dst1: number | pa << 7 */
#define IMM7_BITS		7
#define ARRAY_SIZE(a)		(sizeof(a) / sizeof((a)[0]))

/* ---- hw 05 moves --------------------------------------------------------- */

#define MV_FORM_LO		USSE1_H(8)
#define MV_FORM_HI		USSE1_H(10)
#define MOVC_C0_POS		USSE1_H(7)
#define MOVC_C1_POS		USSE1_H(22)
#define MOVC_C1_SHIFT		1
#define   MOVC_COND_VAL_Z		0
#define   MOVC_COND_VAL_NZ		1
#define   MOVC_COND_VAL_LTZ		2
#define   MOVC_COND_VAL_GEZ		3
#define F3_A3F_LO		USSE1_H(5)
#define F3_A3F_HI		USSE1_H(6)
#define F3_F1_1_POS		USSE1_H(7)
#define F3_F1_26_POS		USSE1_H(22)

/* ---- hw 09, 0f test and testmask ------------------------------------------ */

#define TS_ALU_LO		14
#define TS_ALU_HI		19
#define TS_DW_POS		20
#define TS_COMB_POS		USSE1_H(7)
#define TS_ZERO_LO		USSE1_H(8)
#define TS_ZERO_HI		USSE1_H(9)
#define TS_SIGN_LO		USSE1_H(10)
#define TS_SIGN_HI		USSE1_H(11)
#define TS_MASK_LO		USSE1_H(12)
#define TS_MASK_HI		USSE1_H(15)
#define TS_FMT_POS		USSE1_H(18)
#define TS_F2_0_POS		USSE1_H(21)
#define TS_NOSCHED_POS		USSE1_H(22)
#define TS_PDST_LO		USSE1_H(2)
#define TS_PDST_HI		USSE1_H(3)
#define TS_CHAN_LO		USSE1_H(4)
#define TS_CHAN_HI		USSE1_H(6)
#define TM_TYPE_LO		USSE1_H(4)
#define TM_TYPE_HI		USSE1_H(5)
#define   TM_TYPE_VAL_BYTE		0
#define   TM_TYPE_VAL_WORD		1
#define   TM_TYPE_VAL_DWORD		2
#define TM_TRUE_BYTE_MASK	GENMASK(7, 0)
#define TM_TRUE_WORD_MASK	GENMASK(15, 0)
#define TM_TRUE_DWORD_MASK	GENMASK(31, 0)
/* cond = sign | zero << 2 | AND << 4; a term is 0 none, 1 set, 2 clear */
#define TS_COND_SIGN_MASK	GENMASK(1, 0)
#define TS_COND_ZERO_MASK	GENMASK(3, 2)
#define TS_COND_AND_SHIFT	4
#define TS_COND_AND_FLAG	BIT(TS_COND_AND_SHIFT)
#define TS_ZERO_SHIFT		2
#define   TS_TERM_VAL_NONE		0
#define   TS_TERM_VAL_SET		1
#define   TS_TERM_VAL_CLEAR		2
#define TS_NODST_DEFAULT	0x280	/* the dst field without a destination */
#define TS_ALU_GROUP_SHIFT	4	/* sgx.xml's #test-mode: group 2 reads C10 */
#define   TS_ALU_GROUP_VAL_C10		2
#define   TS_ALU_VAL_FADD		0x00
#define   TS_ALU_VAL_FMIN		0x09
#define   TS_ALU_VAL_FMAX		0x0a
#define   TS_ALU_VAL_FMUL		0x0d
#define   TS_ALU_VAL_FSUB		0x0e
#define   TS_ALU_VAL_IADD16		0x16
#define   TS_ALU_VAL_ISUB16		0x17
#define   TS_ALU_VAL_IADDU16		0x19
#define   TS_ALU_VAL_ISUBU16		0x1a
#define   TS_ALU_VAL_IADD32		0x1c
#define   TS_ALU_VAL_IADDU32		0x1d
#define   TS_ALU_VAL_AND		0x30
#define   TS_ALU_VAL_OR			0x31
#define   TS_ALU_VAL_XOR		0x32
#define   TS_ALU_VAL_SHL		0x33
#define   TS_ALU_VAL_SHR		0x34
#define   TS_ALU_VAL_ROL		0x35
#define   TS_ALU_VAL_ASR		0x37
#define TS_PREDS		4

/* ---- hw 0a-0e bitwise, rlp ------------------------------------------------ */

#define BW_PARTIAL_POS		USSE1_H(2)
#define BW_IM1_LO		14
#define BW_IM1_HI		20
#define BW_IM2_LO		USSE1_H(4)
#define BW_IM2_HI		USSE1_H(5)
#define BW_ROT_LO		USSE1_H(6)
#define BW_ROT_HI		USSE1_H(10)
#define BW_INV_POS		USSE1_H(11)
#define BW_NOSCHED_POS		USSE1_H(22)
#define BW_IM1_SHIFT		7
#define BW_IM2_SHIFT		14
#define RLP_PN_LO		14
#define RLP_PN_HI		15
#define RLP_UNUSED2_DEFAULT	0x300	/* src2's unused pattern */
#define WORD_BITS		32
#define WORD_SIGN_SHIFT		31
#define HALF_SIGN_SHIFT		15
#define HALF_MASK		GENMASK(15, 0)
#define HALF_BITS		16

/* ---- hw 1c smp ------------------------------------------------------------ */

#define SMP_DRC_POS		USSE1_H(0)
#define SMP_CFMT_LO		USSE1_H(3)
#define SMP_CFMT_HI		USSE1_H(4)
#define SMP_PCF_LO		USSE1_H(5)
#define SMP_PCF_HI		USSE1_H(6)
#define SMP_DB_POS		USSE1_H(7)
#define SMP_LOD_LO		USSE1_H(8)
#define SMP_LOD_HI		USSE1_H(9)
#define SMP_DIM_LO		USSE1_H(10)
#define SMP_DIM_HI		USSE1_H(11)
#define SMP_NOSCHED_POS		USSE1_H(22)
#define SMP_RM_MASK		GENMASK(1, 0)
#define SMP_RET_SHIFT		2

/* ---- hw 1d, 1e ld, eld, st ------------------------------------------------ */

#define LS_DRC_POS		USSE1_H(0)	/* st: f3_13 */
#define LS_F2_2_POS		USSE1_H(1)
#define LS_F2_9_POS		USSE1_H(3)
#define LS_SIZE_LO		USSE1_H(4)
#define LS_SIZE_HI		USSE1_H(5)
#define   LS_SIZE_VAL_D			0
#define   LS_SIZE_VAL_W			1
#define   LS_SIZE_VAL_B			2
#define LS_RANGE_POS		USSE1_H(6)
#define LS_DB_POS		USSE1_H(7)
#define LS_PREINC_POS		USSE1_H(8)
#define LS_POSTINC_POS		USSE1_H(9)
#define LS_AM_LO		USSE1_H(10)
#define LS_AM_HI		USSE1_H(11)
#define   LS_AM_VAL_A			0
#define LS_RPT_LO		USSE1_H(12)
#define LS_RPT_HI		USSE1_H(15)
#define LS_F2_3_POS		USSE1_H(19)
#define LS_MOE_POS		USSE1_H(21)
#define LS_NOSCHED_POS		USSE1_H(22)	/* st */
#define ELD_SIZE_POS		USSE1_H(3)
#define ELD_DB_POS		USSE1_H(4)
#define ELD_IMMLO_LO		USSE1_H(5)
#define ELD_IMMLO_HI		USSE1_H(11)
#define ELD_IMMHI_LO		USSE1_H(16)
#define ELD_IMMHI_HI		USSE1_H(19)
#define ELD_IMMHI_SHIFT		7
#define ELD_F2_3_POS		USSE1_H(21)
#define LS_DWORD_BYTES		4
#define LS_HALF_BYTES		2
#define LS_BYTE_BYTES		1
#define BYTE_BITS		8
#define LIMITED_MEM_OPS		10		/* as usse2.c's */

/* ---- hw 1f special: groups ------------------------------------------------ */

#define SP_GROUP_LO		USSE1_H(20)
#define SP_GROUP_HI		USSE1_H(22)
#define SP_OP_LO		USSE1_H(24)
#define SP_OP_HI		USSE1_H(26)

/* flow control */
#define FL_TARGET_LO		0
#define FL_TARGET_HI		17
#define FL_TARGET_BITS		18
#define FL_NOSCHED_POS		USSE1_H(11)
#define FL_LINK_POS		USSE1_H(9)
#define FL_F1_22_POS		USSE1_H(10)
#define FL_XSYNCEND_POS		USSE1_H(12)
#define FL_SYNCEND_POS		USSE1_H(23)
#define NOP_F2_26_POS		0
#define NOP_F3_5_POS		1
#define NOP_SYNCS_POS		USSE1_H(23)

/* MOE control */
#define MOE_NOSCHED_POS		USSE1_H(18)
#define SMOA_V3_LO		0
#define SMOA_V3_HI		9
#define SMOA_V2_LO		10
#define SMOA_V2_HI		19
#define SMOA_V1_LO		20
#define SMOA_V1_HI		29
#define SMOA_V0_LO		30
#define SMOA_V0_HI		USSE1_H(7)
#define SMOA_V_BITS		10
#define SMOA_AM3_LO		USSE1_H(8)
#define SMOA_AM3_HI		USSE1_H(9)
#define SMOA_AM2_LO		USSE1_H(10)
#define SMOA_AM2_HI		USSE1_H(11)
#define SMOA_AM1_LO		USSE1_H(12)
#define SMOA_AM1_HI		USSE1_H(13)
#define SMOA_AM0_LO		USSE1_H(14)
#define SMOA_AM0_HI		USSE1_H(15)
#define MOE12_V3_LO		0
#define MOE12_V3_HI		11
#define MOE12_V2_LO		12
#define MOE12_V2_HI		23
#define MOE12_V1_LO		24
#define MOE12_V1_HI		USSE1_H(3)
#define MOE12_V0_LO		USSE1_H(4)
#define MOE12_V0_HI		USSE1_H(15)
#define MOE12_V_BITS		12
#define SMLSI_V3_LO		0
#define SMLSI_V_BITS		8
#define SMLSI_SW3_POS		USSE1_H(0)
#define SMLSI_LIM2_LO		USSE1_H(4)
#define SMLSI_LIM2_HI		USSE1_H(7)
#define SMLSI_LIM1_LO		USSE1_H(8)
#define SMLSI_LIM1_HI		USSE1_H(11)
#define SMLSI_LIM0_LO		USSE1_H(12)
#define SMLSI_LIM0_HI		USSE1_H(15)
#define SMLSI_SL_SWZ_SHIFT	8		/* sgx.xml's SL<n>: value | swizzle << 8 */
#define SMLSI_SL_SWZ_FLAG	BIT(SMLSI_SL_SWZ_SHIFT)
#define SMLSI_SL_VAL_MASK	GENMASK(7, 0)
#define SMLSI_SWZ_SEL_MASK	GENMASK(1, 0)
#define SMLSI_SWZ_SEL_BITS	2
#define SMLSI_SWZ_SELS		4
#define SETFC_A0_POS		0
#define SETFC_A1_POS		8
#define OPFD_NVAL_LO		USSE1_H(11)
#define OPFD_NVAL_HI		USSE1_H(14)

/* other */
#define OT_NOSCHED_POS		USSE1_H(11)
#define OT_DRC_POS		USSE1_H(0)
#define OT_PATH_POS		USSE1_H(14)
#define D7_NVAL_LO		0
#define D7_NVAL_HI		3
#define EMIT_F3_20_POS		21
#define EMIT_IMMA_LO		22
#define EMIT_IMMA_HI		27
#define EMIT_NLO_LO		USSE1_H(0)
#define EMIT_NLO_HI		USSE1_H(1)
#define EMIT_IMMB_LO		USSE1_H(3)
#define EMIT_IMMB_HI		USSE1_H(8)
#define EMIT_NHI_POS		USSE1_H(9)
#define EMIT_F10_POS		USSE1_H(10)
#define EMIT_F12_POS		USSE1_H(12)
#define EMIT_F13_POS		USSE1_H(13)
#define EMIT_TGT_LO		USSE1_H(14)
#define EMIT_TGT_HI		USSE1_H(15)
#define EMIT_IMMC_LO		USSE1_H(22)
#define EMIT_IMMC_HI		USSE1_H(23)
#define EMIT_NHI_SHIFT		2
#define EMIT_IMMB_SHIFT		6
#define EMIT_IMMC_SHIFT		12
#define LIMM_I0_LO		0
#define LIMM_I0_HI		20
#define LIMM_I1_LO		USSE1_H(4)
#define LIMM_I1_HI		USSE1_H(8)
#define LIMM_PRED_LO		USSE1_H(9)
#define LIMM_PRED_HI		USSE1_H(11)
#define LIMM_I2_LO		USSE1_H(12)
#define LIMM_I2_HI		USSE1_H(17)
#define LIMM_NOSCHED_POS	USSE1_H(22)
#define LIMM_I1_SHIFT		21
#define LIMM_I2_SHIFT		26
#define LOCK_NVAL_LO		4
#define LOCK_NVAL_HI		6
#define LDR_AHI_LO		14
#define LDR_AHI_HI		20
#define LDR_AHI_SHIFT		7
#define LDR_DB_POS		USSE1_H(7)
#define D6_NVAL_LO		0
#define D6_NVAL_HI		2
#define D6_F3_6_POS		3
#define WINDOW_WORD_BYTES	4

/* visibility test */
#define VIS_SEL36_POS		USSE1_H(3)
#define VIS_SEL37_POS		USSE1_H(4)
#define VIS_SEL34_POS		USSE1_H(5)
#define VIS_NOSCHED_POS		USSE1_H(11)
#define VIS_SYNCS_POS		USSE1_H(23)
#define ATST8_PW_POS		USSE1_H(6)
#define ATST8_PDST_LO		USSE1_H(7)
#define ATST8_PDST_HI		USSE1_H(8)
#define VIS_PRED2_LO		USSE1_H(9)
#define VIS_PRED2_HI		USSE1_H(10)
#define ATST8_F2_25_POS		USSE1_H(22)

/* phase */
#define PH_NOSCHED_POS		USSE1_H(11)
#define PH_END_POS		USSE1_H(19)
#define PHASI_PC_LO		0
#define PHASI_PC_HI		17
#define PHASI_TEMPS4_LO		USSE1_H(0)
#define PHASI_TEMPS4_HI		USSE1_H(7)
#define PHASI_WAIT_LO		USSE1_H(8)
#define PHASI_WAIT_HI		USSE1_H(10)
#define PHASI_RATE_LO		USSE1_H(11)
#define PHASI_RATE_HI		USSE1_H(12)
#define PHASI_SEL43_POS		USSE1_H(13)
#define OPFF_NVAL_LO		USSE1_H(8)
#define OPFF_NVAL_HI		USSE1_H(9)
#define OPFF_F3_12_POS		USSE1_H(14)
#define OPFF_F3_11_POS		USSE1_H(15)
/* "phas.i #0, #0 [wait=7]": the EDM's event program needs it before its task starts
 * (UKERNEL.md); what else it does is unknown */
#define PHAS_WORD_RAW_EVENT_START	0xfa44070000000000ull

/* ---- hw 14-17, 1a integer ------------------------------------------------- */

#define INT_PRED_LO		USSE1_H(25)
#define INT_PRED_HI		USSE1_H(26)
#define INT_NOSCHED_POS		USSE1_H(22)
#define INT_RPT_LO		USSE1_H(12)
#define INT_RPT_HI		USSE1_H(14)
#define INT_RPT4_HI		USSE1_H(13)
#define IMA16_F2_15_LO		USSE1_H(3)
#define IMA16_F2_15_HI		USSE1_H(4)
#define IMA16_S2HI_POS		USSE1_H(5)
#define IMA16_F1_LO		USSE1_H(6)
#define IMA16_F1_HI		USSE1_H(7)
#define IMA16_F2_LO		USSE1_H(8)
#define IMA16_F2_HI		USSE1_H(9)
#define IMA16_SAT_POS		USSE1_H(10)
#define IMA16_SGN_POS		USSE1_H(11)
#define IMA16_S1HI_POS		USSE1_H(20)
#define IMA16_S2NEG_POS		USSE1_H(21)
#define IMA16_DFLAG1_POS	USSE1_H(24)
#define   IMA16_FMT_VAL_16		0
#define   IMA16_FMT_VAL_U8		1
#define   IMA16_FMT_VAL_S8		2
#define IMAE_F2_15_LO		USSE1_H(3)
#define IMAE_F2_15_HI		USSE1_H(5)
#define IMAE_T2_LO		USSE1_H(6)
#define IMAE_T2_HI		USSE1_H(7)
#define   IMAE_T2_VAL_U16		0
#define   IMAE_T2_VAL_S16		1
#define   IMAE_T2_VAL_U32		2
#define IMAE_COUT_POS		USSE1_H(8)
#define IMAE_CIN_POS		USSE1_H(9)
#define IMAE_SAT_POS		USSE1_H(10)
#define IMAE_SGN_POS		USSE1_H(11)
#define IMAE_CI_POS		USSE1_H(15)
#define IMAE_S2HI_POS		USSE1_H(20)
#define IMAE_S1HI_POS		USSE1_H(21)
#define IMAE_S0HI_POS		USSE1_H(24)
#define IMA32_HI_LO		USSE1_H(4)
#define IMA32_HI_HI		USSE1_H(6)
#define   IMA32_HI_VAL_NONE		0
#define   IMA32_HI_VAL_I0		4
#define   IMA32_HI_VAL_I2		6
#define IMA32_S2NEG_POS		USSE1_H(7)
#define IMA32_NEGP_POS		USSE1_H(8)
#define IMA32_SGN_POS		USSE1_H(9)
#define IMA32_CIN_LO		USSE1_H(10)
#define IMA32_CIN_HI		USSE1_H(11)
#define OP1A_DRC_POS		USSE1_H(0)
#define OP1A_DB_POS		USSE1_H(7)
#define ADIF_S0F13_POS		USSE1_H(15)
#define O16_F2_15_LO		USSE1_H(3)
#define O16_F2_15_HI		USSE1_H(6)
#define O16_S8_POS		USSE1_H(7)
#define O16_X38_POS		USSE1_H(8)
#define O16_X1C_POS		USSE1_H(9)
#define O16_X39_LO		USSE1_H(10)
#define O16_X39_HI		USSE1_H(11)
#define O16_II_POS		USSE1_H(15)
#define BIL_FMTX_LO		USSE1_H(8)
#define BIL_FMTX_HI		USSE1_H(9)
#define BIL_DST23_POS		USSE1_H(10)
#define BIL_SRC23_POS		USSE1_H(11)
#define BIL_IRND_POS		USSE1_H(15)
#define BIL_ILEAVE_POS		USSE1_H(24)
#define SS_X1C_POS		USSE1_H(7)
#define SS_X1D_POS		USSE1_H(10)
#define SS_NF16_POS		USSE1_H(15)
#define SS_X1B_POS		USSE1_H(24)
#define FIR_SH23H_LO		USSE1_H(0)	/* firh */
#define FIR_SH23H_HI		USSE1_H(1)
#define FIR_COEF_LO		USSE1_H(3)
#define FIR_COEF_HI		USSE1_H(5)
#define FIR_A5_LO		USSE1_H(6)
#define FIR_A5_HI		USSE1_H(7)
#define FIR_FMTX_LO		USSE1_H(8)
#define FIR_FMTX_HI		USSE1_H(9)
#define FIR_SH01_LO		USSE1_H(10)
#define FIR_SH01_HI		USSE1_H(11)
#define FIR_SH23V_LO		USSE1_H(14)	/* firv */
#define FIR_SH23V_HI		USSE1_H(15)
#define FIRH_F2_27_POS		USSE1_H(19)
#define FIR_A8_LO		USSE1_H(20)
#define FIR_A8_HI		USSE1_H(21)
#define FIR_SH4_POS		USSE1_H(24)
#define FIR_SH23_SHIFT		2
#define FIR_SH4_SHIFT		4

/* sgx.xml's #rm0 / #rm1 value: mask, or count - 1 | 16 with rcnt */
#define RM_RCNT_SHIFT		4
#define RM_RCNT_FLAG		BIT(RM_RCNT_SHIFT)
#define C10_CHAN_BITS		10
#define C10_CHANS		3
#define TEXT_BYTES		512
#define ITEM_BYTES		32
#define F32_EXP_MASK		GENMASK(30, 23)
#define F32_SIGN_FLAG		BIT(31)

/* ---- the forms ------------------------------------------------------------ */

enum form {
	F_MOV, F_MOVC_U8, F_MOVC_I16, F_MOVC_I32, F_MOVC_F32, F_MOVC_C10, F_F3_S6, F_F3_S7,
	F_TEST, F_TESTMASK, F_AND, F_OR, F_XOR, F_SHL, F_ROL, F_SHR, F_ASR, F_RLP,
	F_SMP, F_LD, F_ST, F_ELD_D, F_ELD_Q,
	F_BA, F_BR, F_LAPC, F_SETL, F_SAVL, F_NOP, F_OP98,
	F_SMOA, F_SMR, F_SMBO, F_IMO, F_SMLSI, F_SMOA_R, F_SMR_R, F_SMLSI_R, F_SMBO_R,
	F_SETFC, F_OPFD,
	F_IDF, F_WDF, F_OPD7, F_EMIT, F_LIMM, F_LOCK, F_RELEASE, F_LDR, F_STR, F_OPD6,
	F_PCOEFF, F_PTOFF, F_ATST8, F_DEPTHF, F_PHAS, F_PHASI, F_OPFF, F_OPFE, F_OP100,
	F_IMA16, F_IMAE, F_IMA32, F_OP1ADRC, F_ADIF, F_ADIFSUM, F_OP16S1, F_BILIN,
	F_SSUM16, F_SSUM16_S8, F_SSUM16_O8, F_SSUM16I, F_FIRV, F_FIRH,
	F_COUNT,
	F_NONE = F_COUNT,
};

/*
 * Each form's name and the bits sgx.xml's <pattern>s fix, with their values (generated from
 * the XML, every pattern of the bitset and its parents), in the XML's order.
 */
static const struct {
	const char *name;
	uint64_t fixed, match;
} forms[F_COUNT] = {
	[F_MOV] = { "mov", 0xf84107fc301fc07full, 0x2801000020000000ull },
	[F_MOVC_U8] = { "movc.u8", 0xf800077800000000ull, 0x2800010000000000ull },
	[F_MOVC_I16] = { "movc.i16", 0xf800077800000000ull, 0x2800020000000000ull },
	[F_MOVC_I32] = { "movc.i32", 0xf800077800000000ull, 0x2800030000000000ull },
	[F_MOVC_F32] = { "movc.f32", 0xf800077800000000ull, 0x2800040000000000ull },
	[F_MOVC_C10] = { "movc.c10", 0xf800077800000000ull, 0x2800050000000000ull },
	[F_F3_S6] = { "op0xf3.s6", 0xf800071c001fc000ull, 0x2800060000000000ull },
	[F_F3_S7] = { "op0xf3.s7", 0xf800071800000000ull, 0x2800070000000000ull },
	[F_TEST] = { "test", 0xf800000000000000ull, 0x4800000000000000ull },
	[F_TESTMASK] = { "testmask", 0xf800004c00000000ull, 0x7800000000000000ull },
	[F_AND] = { "and", 0xf800000800000000ull, 0x5000000000000000ull },
	[F_OR] = { "or", 0xf800000800000000ull, 0x5000000800000000ull },
	[F_XOR] = { "xor", 0xf800000800000000ull, 0x5800000000000000ull },
	[F_SHL] = { "shl", 0xf800000800000000ull, 0x6000000000000000ull },
	[F_ROL] = { "rol", 0xf800000800000000ull, 0x6000000800000000ull },
	[F_SHR] = { "shr", 0xf800000800000000ull, 0x6800000000000000ull },
	[F_ASR] = { "asr", 0xf800000800000000ull, 0x6800000800000000ull },
	[F_RLP] = { "rlp", 0xf8000ff8001f0000ull, 0x7000000000000000ull },
	[F_SMP] = { "smp", 0xf808000200000000ull, 0xe000000000000000ull },
	[F_LD] = { "ld", 0xf840000000000000ull, 0xe800000000000000ull },
	[F_ST] = { "st", 0xf80000800fe00000ull, 0xf000000000000000ull },
	[F_ELD_D] = { "eld.d", 0xf840000800000000ull, 0xe840000000000000ull },
	[F_ELD_Q] = { "eld.q", 0xf840000800000000ull, 0xe840000800000000ull },
	[F_BA] = { "ba", 0xf87fe1fffffc0000ull, 0xf800000000000000ull },
	[F_BR] = { "br", 0xf87fe1fffffc0000ull, 0xf800004000000000ull },
	[F_LAPC] = { "lapc", 0xf87fe7ffffffffffull, 0xf800008000000000ull },
	[F_SETL] = { "setl", 0xf87de7ff3fffc07full, 0xf80000c000000000ull },
	[F_SAVL] = { "savl", 0xf87fe7fcf01fffffull, 0xf800010000000000ull },
	[F_NOP] = { "nop", 0xff7bf7fffffffffcull, 0xf800014000000000ull },
	[F_OP98] = { "op0x98", 0xff7fe7ffffffffffull, 0xf808020000000000ull },
	[F_SMOA] = { "smoa", 0xfffb000000000000ull, 0xf810000000000000ull },
	[F_SMR] = { "smr", 0xfffb000000000000ull, 0xf910000000000000ull },
	[F_SMBO] = { "smbo", 0xfffb000000000000ull, 0xfb10000000000000ull },
	[F_IMO] = { "imo", 0xfffb000000000000ull, 0xfc10000000000000ull },
	[F_SMLSI] = { "smlsi", 0xfffb000000000000ull, 0xfa10000000000000ull },
	[F_SMOA_R] = { "smoa.r", 0xfff8ffff0fffc000ull, 0xf818000000000000ull },
	[F_SMR_R] = { "smr.r", 0xfff8ffff0fffc000ull, 0xf918000000000000ull },
	[F_SMLSI_R] = { "smlsi.r", 0xfff8ffff0fffc000ull, 0xfa18000000000000ull },
	[F_SMBO_R] = { "smbo.r", 0xfff8ffff0fffc000ull, 0xfb18000000000000ull },
	[F_SETFC] = { "setfc", 0xfffbfffffffffefeull, 0xfd10000000000000ull },
	[F_OPFD] = { "op0xfd", 0xff7387fcf01fffffull, 0xfe10000000000000ull },
	[F_IDF] = { "idf", 0xffffb7feffffffffull, 0xf820000000000000ull },
	[F_WDF] = { "wdf", 0xfffff7feffffffffull, 0xf920000000000000ull },
	[F_OPD7] = { "op0xd7", 0xfffff7fffffffff0ull, 0xfa20000000000000ull },
	[F_EMIT] = { "emit", 0xff30000000000000ull, 0xfb20000000000000ull },
	[F_LIMM] = { "limm", 0xff30000cf0000000ull, 0xfc20000000000000ull },
	[F_LOCK] = { "lock", 0xfffff7ffffffff8full, 0xfd20000000000000ull },
	[F_RELEASE] = { "release", 0xfffff7ffffffff8full, 0xfd20000000000001ull },
	[F_LDR] = { "ldr", 0xff7ef77ec0003f80ull, 0xfe20000000000000ull },
	[F_STR] = { "str", 0xff7cf7ff0fe00000ull, 0xfe28000000000000ull },
	[F_OPD6] = { "op0xd6", 0xfffff7fffffffff0ull, 0xff20000000000000ull },
	[F_PCOEFF] = { "pcoeff", 0xff70f7c30fe00000ull, 0xf830000000000000ull },
	[F_PTOFF] = { "ptoff", 0xff7bf7ffffffffffull, 0xf830800000000000ull },
	[F_ATST8] = { "atst8", 0xff30f00000000000ull, 0xf930000000000000ull },
	[F_DEPTHF] = { "depthf", 0xff70f1cb0fe00000ull, 0xfb30000000000000ull },
	[F_PHAS] = { "phas", 0xfff4f7ff0fffc000ull, 0xfa40000000000000ull },
	[F_PHASI] = { "phas.i", 0xfff7c000fffc0000ull, 0xfa44000000000000ull },
	[F_OPFF] = { "op0xff", 0xfffc34ff0fffc000ull, 0xf840100000000000ull },
	[F_OPFE] = { "op0xfe", 0xfffc34ff0fffc000ull, 0xf840200000000000ull },
	[F_OP100] = { "op0x100", 0xfffc34ff0fffc000ull, 0xf840300000000000ull },
	[F_IMA16] = { "ima16", 0xf800800000000000ull, 0xa000000000000000ull },
	[F_IMAE] = { "imae", 0xf800000000000000ull, 0xa800000000000000ull },
	[F_IMA32] = { "ima32", 0xf930000800000000ull, 0xd000000000000000ull },
	[F_OP1ADRC] = { "op1adrc", 0xf9388f7e001fc000ull, 0xd010000000000000ull },
	[F_ADIF] = { "adif", 0xf9308ffc001fc000ull, 0xb000000000000000ull },
	[F_ADIFSUM] = { "adifsum", 0xf9300ff800000000ull, 0xb000004000000000ull },
	[F_OP16S1] = { "op16s1", 0xf930400000000000ull, 0xb010000000000000ull },
	[F_BILIN] = { "bilin", 0xf83000f800000000ull, 0xb020000000000000ull },
	[F_SSUM16] = { "ssum16", 0xf8320b7c00000000ull, 0xb030000000000000ull },
	[F_SSUM16_S8] = { "ssum16.s8", 0xf8320b7c00000000ull, 0xb030010000000000ull },
	[F_SSUM16_O8] = { "ssum16.o8", 0xf8320b7c00000000ull, 0xb030020000000000ull },
	[F_SSUM16I] = { "ssum16i", 0xf8320b7cc0003f80ull, 0xb030030000000000ull },
	[F_FIRV] = { "firv", 0xf800000400000000ull, 0xb800000000000000ull },
	[F_FIRH] = { "firh", 0xf800800400000000ull, 0xb800000400000000ull },
};

/* the classes this file runs and prints */
static bool class_mine(unsigned int cls)
{
	switch (cls) {
	case USSE1_CLASS_VAL_MOV:
	case USSE1_CLASS_VAL_TEST:
	case USSE1_CLASS_VAL_ANDOR:
	case USSE1_CLASS_VAL_XOR:
	case USSE1_CLASS_VAL_SHL:
	case USSE1_CLASS_VAL_SHR:
	case USSE1_CLASS_VAL_RLP:
	case USSE1_CLASS_VAL_TESTMASK:
	case USSE1_CLASS_VAL_IMA16:
	case USSE1_CLASS_VAL_IMAE:
	case USSE1_CLASS_VAL_16:
	case USSE1_CLASS_VAL_17:
	case USSE1_CLASS_VAL_1A:
	case USSE1_CLASS_VAL_SMP:
	case USSE1_CLASS_VAL_LD:
	case USSE1_CLASS_VAL_ST:
	case USSE1_CLASS_VAL_SPECIAL:
		return true;
	}
	return false;
}

/* the form of @w (isaspec's match: the one whose fixed bits match); a second match is a
 * conflict, which isaspec reports as no match */
static enum form form_of(uint64_t w, enum form *conflict)
{
	enum form f = F_NONE;

	if (conflict)
		*conflict = F_NONE;
	for (unsigned int i = 0; i < F_COUNT; i++) {
		if ((w & forms[i].fixed) != forms[i].match)
			continue;
		if (f != F_NONE) {
			if (conflict)
				*conflict = (enum form)i;
			return F_NONE;
		}
		f = (enum form)i;
	}
	return f;
}

/* ---- small helpers -------------------------------------------------------- */

static int32_t sext(uint32_t v, unsigned int bits)
{
	uint32_t sign = BIT(bits - 1);

	v &= GENMASK(bits - 1, 0);
	return (int32_t)((v ^ sign) - sign);
}

static uint32_t rotl32(uint32_t v, unsigned int n)
{
	n %= WORD_BITS;
	return n ? (v << n) | (v >> (WORD_BITS - n)) : v;
}

static bool is_imm_slot(uint32_t raw)
{
	return (raw >> SLOT_BANK_SHIFT) ==
	       (SLOT_SRC_BANK_VAL_IMM | BIT(SLOT_EXT_SHIFT - SLOT_BANK_SHIFT));
}

static struct usse1_opnd dst1_opnd(uint32_t raw)
{
	struct usse1_opnd o = {
		.kind = (raw >> DST1_BANK_SHIFT) & 1 ? USSE1_KIND_PA : USSE1_KIND_R,
		.fmt = USSE1_FMT_F32,
		.num = raw & SLOT_NUM_MASK,
	};

	return o;
}

/* f32 bits to a float and back, denormals as zero (ISA.md: movc and the float tests) */
static float f32_of(uint32_t b)
{
	float f;

	if (!(b & F32_EXP_MASK))
		b &= F32_SIGN_FLAG;
	memcpy(&f, &b, sizeof(f));
	return f;
}

static uint32_t f32_bits(float f)
{
	uint32_t b;

	memcpy(&b, &f, sizeof(b));
	if (!(b & F32_EXP_MASK))
		b &= F32_SIGN_FLAG;
	return b;
}

/* ---- the text -------------------------------------------------------------- */

static const char *const pred3_text[] = {
	"", "(p0) ", "(p1) ", "(p2) ", "(p3) ", "(!p0) ", "(!p1) ", "(pn) ",
};
static const char *const pred2_text[] = { "", "(p0) ", "(p1) ", "(!p0) " };
static const char *const movc_cond_text[] = { ".z", ".nz", ".ltz", ".gez" };
static const char *const movc_type_text[] = { "", ".u8", ".i16", ".i32", ".f32", ".c10" };
static const char *const tm_type_text[] = { ".byte", ".word", ".dword", ".tm3" };
static const char *const test_cond_text[] = {
	".s0z0o", ".s1z0o", ".s2z0o", ".s3z0o", ".s0z1o", ".le", ".ge", ".s3z1o",
	".s0z2o", ".s1z2o", ".s2z2o", ".s3z2o", ".s0z3o", ".s1z3o", ".s2z3o", ".s3z3o",
	".s0z0a", ".neg", ".pos", ".s3z0a", ".eq", ".s1z1a", ".s2z1a", ".s3z1a",
	".ne", ".lt", ".gt", ".s3z2a", ".s0z3a", ".s1z3a", ".s2z3a", ".s3z3a",
};
static const char *const test_alu_text[] = {
	".fadd", ".alu01", ".alu02", ".fsubflr", ".frcp", ".frsq", ".flog2", ".fexp2",
	".fdp", ".fmin", ".fmax", ".fdsx", ".fdsy", ".fmul", ".fsub", ".alu0f",
	".alu10", ".alu11", ".alu12", ".alu13", ".alu14", ".alu15", ".iadd16", ".isub16",
	".imul16", ".iaddu16", ".isubu16", ".imulu16", ".iadd32", ".iaddu32", ".alu1e", ".alu1f",
	".i8op0", ".i8op1", ".i8op2", ".i8op3", ".i8op4", ".i8op5", ".i8op6", ".fpadd8",
	".fpsub8", ".alu29", ".alu2a", ".alu2b", ".alu2c", ".alu2d", ".alu2e", ".alu2f",
	".and", ".or", ".xor", ".shl", ".shr", ".rol", ".alu36", ".asr",
	".alu38", ".alu39", ".alu3a", ".alu3b", ".alu3c", ".alu3d", ".alu3e", ".alu3f",
};
static const char *const smp_dim_text[] = { ".1d", ".2d", ".3d", ".dim3" };
static const char *const smp_lod_text[] = { "", ".bias", ".lod", ".grad" };
static const char *const smp_cfmt_text[] = { "", ".f16", ".c10", ".cfmt3" };
static const char *const smp_pcf_text[] = { "", ".pcf", ".pcf16", ".pcf3" };
static const char *const smp_ret_text[] = { "", ".rdata", ".rinfo", ".ret3" };
static const char *const ld_am_text[] = { ".a", ".l", ".t", ".am3" };
static const char *const ld_size_text[] = { ".d", ".w", ".b", ".q" };
static const char *const eld_size_text[] = { ".d", ".q" };
static const char *const emit_tgt_text[] = { ".t0", ".t1", ".t2", ".t3" };
static const char *const ima16_f1_text[] = { "", " f1=u8", " f1=s8", " f1=o8" };
static const char *const ima16_f2_text[] = { "", " f2=u8", " f2=s8", " f2=o8" };
static const char *const imae_t2_text[] = { "", " t2=s16", " t2=u32", " t2=x3" };
static const char *const ima32_hi_text[] = {
	"", " hi=1", " hi=2", " hi=3", " hi=i0", " hi=i1", " hi=i2", " hi=7",
};
static const char *const ima32_cin_text[] = { "", " cin=i0", " cin=i1", " cin=i2" };
static const char *const fmt_u8_text[] = { "", ".s8", ".o8", ".fmt3" };

struct out {
	char b[TEXT_BYTES];
	size_t n;
};

static void __attribute__((format(printf, 2, 3))) out_add(struct out *o, const char *fmt, ...)
{
	va_list ap;
	int r;

	va_start(ap, fmt);
	r = vsnprintf(o->b + o->n, sizeof(o->b) - o->n, fmt, ap);
	va_end(ap);
	if (r < 0)
		return;
	if ((size_t)r >= sizeof(o->b) - o->n)
		o->n = sizeof(o->b) - 1;
	else
		o->n += (size_t)r;
}

/* the template's " [{A} {B} ...]": the items with the spaces between them */
static void out_items(struct out *o, const char *const *it, size_t n)
{
	out_add(o, " [");
	for (size_t i = 0; i < n; i++)
		out_add(o, "%s%s", i ? " " : "", it[i]);
	out_add(o, "]");
}

#define OUT_ITEMS(o, ...) do {						\
	const char *const items_[] = { __VA_ARGS__ };			\
									\
	out_items(o, items_, ARRAY_SIZE(items_));			\
} while (0)

/* sgx_isa_disasm.c's tidy(): the bracket items collapsed, an empty " []" dropped */
static void tidy(char *s)
{
	char *d, *e, *lb;
	bool space = false;

	for (char *p = s; *p; p++)
		if (*p == '\n' || *p == '\t')
			*p = ' ';
	e = s + strlen(s);
	while (e > s && e[-1] == ' ')
		*--e = '\0';
	lb = strrchr(s, '[');
	if (!lb || e == s || e[-1] != ']' || (lb > s && lb[-1] != ' '))
		return;
	d = lb + 1;
	for (char *p = lb + 1; *p; p++) {
		if (*p == ' ') {
			space = true;
			continue;
		}
		if (space && d > lb + 1 && *p != ']')
			*d++ = ' ';
		space = false;
		*d++ = *p;
	}
	*d = '\0';
	if (!strcmp(lb, "[]")) {
		if (lb > s)
			lb[-1] = '\0';
		else
			lb[0] = '\0';
	}
}

/* a bool field's display (isaspec prints it when the bit is set) */
static const char *bit(uint64_t w, unsigned int pos, const char *disp)
{
	return USSE1_B(w, pos) ? disp : "";
}

/* sgx.xml's #rm0 (@dflt 0) and #rm1 (@dflt 1): rcnt [rpt=n], or mask=v off its default */
static const char *rm_text(char *b, size_t n, unsigned int v, unsigned int dflt)
{
	if (v & RM_RCNT_FLAG) {
		v &= ~RM_RCNT_FLAG;
		if (v)
			snprintf(b, n, " rcnt rpt=%u", v + 1);
		else
			snprintf(b, n, " rcnt");
	} else if (v != dflt) {
		snprintf(b, n, " mask=%u", v);
	} else {
		b[0] = '\0';
	}
	return b;
}

/* #rpt16 / #rpt8 / #rpt4: rpt=count */
static const char *rpt_text(char *b, size_t n, unsigned int v)
{
	if (v)
		snprintf(b, n, " rpt=%u", v + 1);
	else
		b[0] = '\0';
	return b;
}

/* sgx_isa_disasm.c's print_custom() for a plain custom field: " name=v" when nonzero */
static const char *custom_text(char *b, size_t n, const char *name, unsigned int v)
{
	if (v)
		snprintf(b, n, " %s=%u", name, v);
	else
		b[0] = '\0';
	return b;
}

static const char *drc_text(uint64_t w, unsigned int pos)
{
	return USSE1_B(w, pos) ? " drc=1" : "";
}

/* the RM item of a word with h21 rcnt and h12-15 */
static const char *word_rm_text(char *b, size_t n, uint64_t w, unsigned int dflt)
{
	unsigned int v = USSE1_F(w, USSE1_RPTMASK_LO, USSE1_RPTMASK_HI);

	if (USSE1_B(w, USSE1_RCNT_POS))
		v |= RM_RCNT_FLAG;
	return rm_text(b, n, v, dflt);
}

static void out_opnd(struct out *o, struct usse1_opnd op)
{
	char t[ITEM_BYTES];

	usse1_opnd_text(t, sizeof(t), &op);
	out_add(o, "%s", t);
}

static void out_dst(struct out *o, uint64_t w, enum usse1_mode m)
{
	out_opnd(o, usse1_dst(usse1_dst_raw(w), m));
}

static void out_src1(struct out *o, uint64_t w, enum usse1_mode m)
{
	out_opnd(o, usse1_src(usse1_src1_raw(w), m));
}

static void out_src2(struct out *o, uint64_t w, enum usse1_mode m)
{
	out_opnd(o, usse1_src(usse1_src2_raw(w), m));
}

static void out_src0(struct out *o, uint64_t w, int ext_pos)
{
	out_opnd(o, usse1_src0(usse1_src0_raw(w, ext_pos), USSE1_MODE_PLAIN));
}

/* dst, src1, src2 in plain mode */
static void out_d12(struct out *o, uint64_t w)
{
	out_dst(o, w, USSE1_MODE_PLAIN);
	out_add(o, ", ");
	out_src1(o, w, USSE1_MODE_PLAIN);
	out_add(o, ", ");
	out_src2(o, w, USSE1_MODE_PLAIN);
}

/* dst, src0, src1, src2 in plain mode, src0 without an extension */
static void out_d012(struct out *o, uint64_t w)
{
	out_dst(o, w, USSE1_MODE_PLAIN);
	out_add(o, ", ");
	out_src0(o, w, USSE1_SRC0_EXT_NONE);
	out_add(o, ", ");
	out_src1(o, w, USSE1_MODE_PLAIN);
	out_add(o, ", ");
	out_src2(o, w, USSE1_MODE_PLAIN);
}

/* isaspec's check of a chosen case's <assert>s */
static void check_assert(struct out *err, uint64_t w, unsigned int lo, unsigned int hi,
			 uint32_t expect, const char *bitset)
{
	uint32_t v = USSE1_F(w, lo, hi);

	if (v == expect)
		return;
	out_add(err, "%sWARNING: unexpected bits[%u:%u] in %s: %08x%08x vs %08x%08x",
		err->n ? ", " : "", lo, hi, bitset, 0u, v, 0u, expect);
}

/* the unused-source pattern the "no src2" overrides assert: l0-6 = 0, bank 2, extension */
static void check_unused_src2(struct out *err, uint64_t w, const char *bitset)
{
	check_assert(err, w, USSE1_SRC2_NUM_LO, USSE1_SRC2_NUM_HI, 0, bitset);
	check_assert(err, w, USSE1_SRC2_BANK_LO, USSE1_SRC2_BANK_HI, SLOT_SRC_BANK_VAL_IMM, bitset);
	check_assert(err, w, USSE1_SRC2_EXT_POS, USSE1_SRC2_EXT_POS, 1, bitset);
}

static void format_move(struct out *o, uint64_t w, enum form f)
{
	char rm[ITEM_BYTES], a3f[ITEM_BYTES];
	const char *pred = pred3_text[USSE1_F(w, USSE1_PRED3_LO, USSE1_PRED3_HI)];

	word_rm_text(rm, sizeof(rm), w, 0);
	if (f == F_MOV) {
		out_add(o, "%smov ", pred);
		out_dst(o, w, USSE1_MODE_PLAIN);
		out_add(o, ", ");
		out_src1(o, w, USSE1_MODE_PLAIN);
		OUT_ITEMS(o, bit(w, USSE1_SKIPINV_POS, "skipinv"),
			  bit(w, USSE1_NOSCHED_POS, "nosched"), bit(w, USSE1_SYNCS_POS, "syncs"),
			  bit(w, USSE1_END_POS, "end"), rm);
		return;
	}
	if (f == F_F3_S6 || f == F_F3_S7) {
		out_add(o, "%s%s ", pred, forms[f].name);
		out_dst(o, w, USSE1_MODE_PLAIN);
		out_add(o, ", ");
		if (f == F_F3_S7) {
			out_src0(o, w, USSE1_SRC0_EXT_NONE);
			out_add(o, ", ");
		}
		out_src1(o, w, USSE1_MODE_PLAIN);
		out_add(o, ", ");
		out_src2(o, w, USSE1_MODE_PLAIN);
		snprintf(a3f, sizeof(a3f), "a3f=%u", USSE1_F(w, F3_A3F_LO, F3_A3F_HI));
		OUT_ITEMS(o, bit(w, USSE1_SKIPINV_POS, "skipinv"),
			  bit(w, USSE1_NOSCHED_POS, "nosched"), bit(w, USSE1_SYNCS_POS, "syncs"),
			  bit(w, USSE1_END_POS, "end"), rm, bit(w, F3_F1_1_POS, "f1_1"),
			  bit(w, F3_F1_26_POS, "f1_26"), a3f);
		return;
	}
	out_add(o, "%smovc%s%s ", pred,
		movc_cond_text[USSE1_B(w, MOVC_C0_POS) | USSE1_B(w, MOVC_C1_POS) << MOVC_C1_SHIFT],
		movc_type_text[USSE1_F(w, MV_FORM_LO, MV_FORM_HI)]);
	out_d012(o, w);
	OUT_ITEMS(o, bit(w, USSE1_SKIPINV_POS, "skipinv"), bit(w, USSE1_NOSCHED_POS, "nosched"),
		  bit(w, USSE1_SYNCS_POS, "syncs"), bit(w, USSE1_END_POS, "end"), rm);
}

/* sgx.xml's #test-mode */
static enum usse1_mode test_mode(uint64_t w)
{
	if (!USSE1_B(w, TS_FMT_POS))
		return USSE1_MODE_PLAIN;
	return (USSE1_F(w, TS_ALU_LO, TS_ALU_HI) >> TS_ALU_GROUP_SHIFT) == TS_ALU_GROUP_VAL_C10 ?
	       USSE1_MODE_SEL_C10 : USSE1_MODE_SEL_F16;
}

static unsigned int test_cond_of(uint64_t w)
{
	return USSE1_F(w, TS_SIGN_LO, TS_SIGN_HI) |
	       USSE1_F(w, TS_ZERO_LO, TS_ZERO_HI) << TS_ZERO_SHIFT |
	       USSE1_B(w, TS_COMB_POS) << TS_COND_AND_SHIFT;
}

static void format_test(struct out *o, uint64_t w, enum form f)
{
	enum usse1_mode m = test_mode(w);
	bool dw = USSE1_B(w, TS_DW_POS);
	char mask[ITEM_BYTES], chan[ITEM_BYTES], nodst[ITEM_BYTES];
	uint32_t nd = usse1_dst_raw(w);
	const char *skipinv = bit(w, USSE1_SKIPINV_POS, "skipinv");
	const char *nosched = bit(w, TS_NOSCHED_POS, "nosched");
	const char *syncs = bit(w, USSE1_SYNCS_POS, "syncs");
	const char *fmt = bit(w, TS_FMT_POS, "fmt"), *f2_0 = bit(w, TS_F2_0_POS, "f2_0");

	out_add(o, "%s%s%s%s", pred3_text[USSE1_F(w, USSE1_PRED3_LO, USSE1_PRED3_HI)],
		forms[f].name, test_alu_text[USSE1_F(w, TS_ALU_LO, TS_ALU_HI)],
		test_cond_text[test_cond_of(w)]);
	rm_text(mask, sizeof(mask), USSE1_F(w, TS_MASK_LO, TS_MASK_HI), 1);
	nodst[0] = '\0';
	if (!dw && nd != TS_NODST_DEFAULT)
		snprintf(nodst, sizeof(nodst), " nodst=%u", nd);
	if (f == F_TEST) {
		out_add(o, " p%u, ", USSE1_F(w, TS_PDST_LO, TS_PDST_HI));
		custom_text(chan, sizeof(chan), "chan", USSE1_F(w, TS_CHAN_LO, TS_CHAN_HI));
	} else {
		out_add(o, "%s ", tm_type_text[USSE1_F(w, TM_TYPE_LO, TM_TYPE_HI)]);
		chan[0] = '\0';
	}
	if (dw) {
		out_dst(o, w, m);
		out_add(o, ", ");
	}
	out_src1(o, w, m);
	out_add(o, ", ");
	out_src2(o, w, m);
	if (f == F_TEST && dw)
		OUT_ITEMS(o, skipinv, nosched, syncs, mask, chan, fmt, f2_0);
	else if (f == F_TEST)
		OUT_ITEMS(o, skipinv, nosched, syncs, mask, chan, fmt, f2_0, nodst);
	else if (dw)
		OUT_ITEMS(o, skipinv, nosched, syncs, mask, fmt, f2_0);
	else
		OUT_ITEMS(o, skipinv, nosched, syncs, mask, fmt, f2_0, nodst);
}

static bool bw_imm(uint64_t w)
{
	return is_imm_slot(usse1_src2_raw(w));
}

static uint32_t bw_imm16(uint64_t w)
{
	return USSE1_F(w, USSE1_SRC2_NUM_LO, USSE1_SRC2_NUM_HI) |
	       USSE1_F(w, BW_IM1_LO, BW_IM1_HI) << BW_IM1_SHIFT |
	       USSE1_F(w, BW_IM2_LO, BW_IM2_HI) << BW_IM2_SHIFT;
}

static void format_bitwise(struct out *o, struct out *err, uint64_t w, enum form f)
{
	char rm[ITEM_BYTES], rot[ITEM_BYTES];

	out_add(o, "%s%s%s ", pred3_text[USSE1_F(w, USSE1_PRED3_LO, USSE1_PRED3_HI)],
		forms[f].name, bit(w, BW_INV_POS, ".inv"));
	out_dst(o, w, USSE1_MODE_PLAIN);
	out_add(o, ", ");
	out_src1(o, w, USSE1_MODE_PLAIN);
	out_add(o, ", ");
	if (bw_imm(w)) {
		out_add(o, "#%u", bw_imm16(w));
	} else {
		out_src2(o, w, USSE1_MODE_PLAIN);
		check_assert(err, w, BW_IM1_LO, BW_IM1_HI, 0, "#bitwise");
		check_assert(err, w, BW_IM2_LO, BW_IM2_HI, 0, "#bitwise");
	}
	word_rm_text(rm, sizeof(rm), w, 1);
	custom_text(rot, sizeof(rot), "rot", USSE1_F(w, BW_ROT_LO, BW_ROT_HI));
	OUT_ITEMS(o, bit(w, USSE1_SKIPINV_POS, "skipinv"), bit(w, BW_NOSCHED_POS, "nosched"),
		  bit(w, USSE1_SYNCS_POS, "syncs"), bit(w, USSE1_END_POS, "end"), rm,
		  bit(w, BW_PARTIAL_POS, "partial"), rot);
}

static void format_rlp(struct out *o, uint64_t w)
{
	char rm[ITEM_BYTES], u2[ITEM_BYTES];
	uint32_t raw = usse1_src2_raw(w);

	out_add(o, "%srlp ", pred3_text[USSE1_F(w, USSE1_PRED3_LO, USSE1_PRED3_HI)]);
	out_dst(o, w, USSE1_MODE_PLAIN);
	out_add(o, ", ");
	out_src1(o, w, USSE1_MODE_PLAIN);
	out_add(o, ", p%u", USSE1_F(w, RLP_PN_LO, RLP_PN_HI));
	word_rm_text(rm, sizeof(rm), w, 1);
	u2[0] = '\0';
	if (raw != RLP_UNUSED2_DEFAULT)
		snprintf(u2, sizeof(u2), " unused2=%u", raw);
	OUT_ITEMS(o, bit(w, USSE1_SKIPINV_POS, "skipinv"), bit(w, BW_NOSCHED_POS, "nosched"),
		  bit(w, USSE1_SYNCS_POS, "syncs"), bit(w, USSE1_END_POS, "end"), rm,
		  bit(w, BW_PARTIAL_POS, "partial"), u2);
}

static void format_smp(struct out *o, struct out *err, uint64_t w)
{
	char rm[ITEM_BYTES];
	unsigned int rptmask = USSE1_F(w, USSE1_RPTMASK_LO, USSE1_RPTMASK_HI);
	unsigned int lod = USSE1_F(w, SMP_LOD_LO, SMP_LOD_HI), v, ret;
	bool rcnt = USSE1_B(w, USSE1_RCNT_POS);

	v = rcnt ? (rptmask | RM_RCNT_FLAG) : (rptmask & SMP_RM_MASK);
	ret = rcnt ? 0 : rptmask >> SMP_RET_SHIFT;
	out_add(o, "%ssmp%s%s%s%s%s ", pred3_text[USSE1_F(w, USSE1_PRED3_LO, USSE1_PRED3_HI)],
		smp_dim_text[USSE1_F(w, SMP_DIM_LO, SMP_DIM_HI)], smp_ret_text[ret],
		smp_pcf_text[USSE1_F(w, SMP_PCF_LO, SMP_PCF_HI)],
		smp_cfmt_text[USSE1_F(w, SMP_CFMT_LO, SMP_CFMT_HI)], smp_lod_text[lod]);
	out_opnd(o, dst1_opnd(USSE1_F(w, USSE1_DST_NUM_LO, USSE1_DST_NUM_HI) |
			      USSE1_B(w, SMP_DB_POS) << DST1_BANK_SHIFT));
	out_add(o, ", ");
	out_src0(o, w, USSE1_SRC0_EXT_MEM_POS);
	out_add(o, ", ");
	out_src1(o, w, USSE1_MODE_PLAIN);
	if (lod) {
		out_add(o, ", ");
		out_src2(o, w, USSE1_MODE_PLAIN);
	} else {
		check_unused_src2(err, w, "smp");
	}
	OUT_ITEMS(o, bit(w, USSE1_SKIPINV_POS, "skipinv"), bit(w, SMP_NOSCHED_POS, "nosched"),
		  bit(w, USSE1_SYNCS_POS, "syncs"), drc_text(w, SMP_DRC_POS),
		  rm_text(rm, sizeof(rm), v, 1));
}

static void format_ldst(struct out *o, struct out *err, uint64_t w, enum form f)
{
	char rpt[ITEM_BYTES];
	const char *pred = pred3_text[USSE1_F(w, USSE1_PRED3_LO, USSE1_PRED3_HI)];

	rpt_text(rpt, sizeof(rpt), USSE1_F(w, LS_RPT_LO, LS_RPT_HI));
	if (f == F_ELD_D || f == F_ELD_Q) {
		out_add(o, "%seld%s ", pred, eld_size_text[USSE1_B(w, ELD_SIZE_POS)]);
		out_opnd(o, dst1_opnd(USSE1_F(w, USSE1_DST_NUM_LO, USSE1_DST_NUM_HI) |
				      USSE1_B(w, ELD_DB_POS) << DST1_BANK_SHIFT));
		out_add(o, ", ");
		out_opnd(o, usse1_src(usse1_src1_raw(w) & SLOT_NOEXT_MASK, USSE1_MODE_PLAIN));
		out_add(o, ", ");
		out_src0(o, w, USSE1_SRC0_EXT_NONE);
		out_add(o, ", #%u, ", USSE1_F(w, ELD_IMMLO_LO, ELD_IMMLO_HI) |
			USSE1_F(w, ELD_IMMHI_LO, ELD_IMMHI_HI) << ELD_IMMHI_SHIFT);
		out_opnd(o, usse1_src(usse1_src2_raw(w) & SLOT_NOEXT_MASK, USSE1_MODE_PLAIN));
		OUT_ITEMS(o, bit(w, USSE1_SKIPINV_POS, "skipinv"), bit(w, USSE1_SYNCS_POS, "syncs"),
			  drc_text(w, LS_DRC_POS), rpt, bit(w, LS_F2_2_POS, "f2_2"),
			  bit(w, ELD_F2_3_POS, "f2_3"));
		return;
	}
	out_add(o, "%s%s%s%s ", pred, forms[f].name, ld_am_text[USSE1_F(w, LS_AM_LO, LS_AM_HI)],
		ld_size_text[USSE1_F(w, LS_SIZE_LO, LS_SIZE_HI)]);
	if (f == F_LD) {
		out_opnd(o, dst1_opnd(USSE1_F(w, USSE1_DST_NUM_LO, USSE1_DST_NUM_HI) |
				      USSE1_B(w, LS_DB_POS) << DST1_BANK_SHIFT));
		out_add(o, ", ");
	}
	out_src0(o, w, USSE1_SRC0_EXT_MEM_POS);
	out_add(o, ", ");
	out_src1(o, w, USSE1_MODE_PLAIN);
	if (f == F_ST || USSE1_B(w, LS_RANGE_POS)) {
		out_add(o, ", ");
		out_src2(o, w, USSE1_MODE_PLAIN);
	} else {
		check_unused_src2(err, w, "ld");
	}
	if (f == F_LD)
		OUT_ITEMS(o, bit(w, USSE1_SKIPINV_POS, "skipinv"), "",
			  bit(w, USSE1_SYNCS_POS, "syncs"), drc_text(w, LS_DRC_POS),
			  bit(w, LS_PREINC_POS, "preinc"), bit(w, LS_POSTINC_POS, "postinc"),
			  bit(w, LS_RANGE_POS, "range"), bit(w, LS_MOE_POS, "moe"), rpt,
			  bit(w, LS_F2_2_POS, "f2_2"), bit(w, LS_F2_3_POS, "f2_3"),
			  bit(w, LS_F2_9_POS, "f2_9"));
	else
		OUT_ITEMS(o, bit(w, USSE1_SKIPINV_POS, "skipinv"),
			  bit(w, LS_NOSCHED_POS, "nosched"), bit(w, USSE1_SYNCS_POS, "syncs"), "",
			  bit(w, LS_PREINC_POS, "preinc"), bit(w, LS_POSTINC_POS, "postinc"),
			  bit(w, LS_RANGE_POS, "range"), bit(w, LS_MOE_POS, "moe"), rpt,
			  bit(w, LS_F2_2_POS, "f2_2"), bit(w, LS_F2_3_POS, "f2_3"),
			  bit(w, LS_F2_9_POS, "f2_9"), bit(w, LS_DRC_POS, "f3_13"));
}

static void format_flow(struct out *o, uint64_t w, enum form f)
{
	const char *pred = pred3_text[USSE1_F(w, USSE1_PRED3_LO, USSE1_PRED3_HI)];
	uint32_t target = USSE1_F(w, FL_TARGET_LO, FL_TARGET_HI);

	switch (f) {
	case F_BA:
	case F_BR:
		if (f == F_BA)
			out_add(o, "%sba #%u", pred, target);
		else
			out_add(o, "%sbr #%d", pred, sext(target, FL_TARGET_BITS));
		OUT_ITEMS(o, bit(w, FL_NOSCHED_POS, "nosched"), bit(w, FL_SYNCEND_POS, "syncend"),
			  bit(w, FL_XSYNCEND_POS, "xsyncend"), bit(w, FL_LINK_POS, "link"),
			  bit(w, FL_F1_22_POS, "f1_22"));
		return;
	case F_NOP:
		out_add(o, "nop");
		OUT_ITEMS(o, bit(w, FL_NOSCHED_POS, "nosched"), bit(w, NOP_SYNCS_POS, "syncs"),
			  bit(w, USSE1_END_POS, "end"), bit(w, NOP_F2_26_POS, "f2_26"),
			  bit(w, NOP_F3_5_POS, "f3_5"));
		return;
	case F_SETL:
		out_add(o, "%ssetl ", pred);
		out_src1(o, w, USSE1_MODE_PLAIN);
		break;
	case F_SAVL:
		out_add(o, "%ssavl ", pred);
		out_opnd(o, usse1_dst(usse1_dst_raw(w) & SLOT_NOEXT_MASK, USSE1_MODE_PLAIN));
		break;
	case F_OP98:
		out_add(o, "op0x98");
		break;
	default:
		out_add(o, "%slapc", pred);
		break;
	}
	OUT_ITEMS(o, bit(w, FL_NOSCHED_POS, "nosched"), bit(w, FL_SYNCEND_POS, "syncend"),
		  bit(w, FL_XSYNCEND_POS, "xsyncend"));
}

/* sgx_isa_disasm.c's SL<n>: a swizzle (#0.xyzw) or a signed increment */
static void out_sl(struct out *o, uint32_t sl)
{
	if (sl & SMLSI_SL_SWZ_FLAG) {
		out_add(o, "#0.");
		for (unsigned int i = 0; i < SMLSI_SWZ_SELS; i++)
			out_add(o, "%c", "xyzw"[(sl >> (SMLSI_SWZ_SEL_BITS * i)) &
						SMLSI_SWZ_SEL_MASK]);
	} else {
		out_add(o, "#%d", sext(sl & SMLSI_SL_VAL_MASK, SMLSI_V_BITS));
	}
}

/* smlsi's value for operand @i (0 dst, 1 src0, 2 src1, 3 src2), with its swizzle flag */
static uint32_t smlsi_sl(uint64_t w, unsigned int i)
{
	unsigned int lo = SMLSI_V3_LO + (USSE1_SLOTS - 1 - i) * SMLSI_V_BITS;
	unsigned int sw = SMLSI_SW3_POS + (USSE1_SLOTS - 1 - i);

	return (uint32_t)((w >> lo) & SMLSI_SL_VAL_MASK) | USSE1_B(w, sw) << SMLSI_SL_SWZ_SHIFT;
}

static void format_moe(struct out *o, uint64_t w, enum form f)
{
	char a[USSE1_SLOTS][ITEM_BYTES];
	const char *nosched = bit(w, MOE_NOSCHED_POS, "nosched");

	switch (f) {
	case F_SMOA:
		out_add(o, "smoa #%d, #%d, #%d, #%d",
			sext(USSE1_F(w, SMOA_V0_LO, SMOA_V0_HI), SMOA_V_BITS),
			sext(USSE1_F(w, SMOA_V1_LO, SMOA_V1_HI), SMOA_V_BITS),
			sext(USSE1_F(w, SMOA_V2_LO, SMOA_V2_HI), SMOA_V_BITS),
			sext(USSE1_F(w, SMOA_V3_LO, SMOA_V3_HI), SMOA_V_BITS));
		OUT_ITEMS(o, nosched,
			  custom_text(a[0], ITEM_BYTES, "am0",
				      USSE1_F(w, SMOA_AM0_LO, SMOA_AM0_HI)),
			  custom_text(a[1], ITEM_BYTES, "am1",
				      USSE1_F(w, SMOA_AM1_LO, SMOA_AM1_HI)),
			  custom_text(a[2], ITEM_BYTES, "am2",
				      USSE1_F(w, SMOA_AM2_LO, SMOA_AM2_HI)),
			  custom_text(a[3], ITEM_BYTES, "am3",
				      USSE1_F(w, SMOA_AM3_LO, SMOA_AM3_HI)));
		return;
	case F_SMR:
	case F_SMBO:
		out_add(o, "%s #%u, #%u, #%u, #%u", forms[f].name,
			USSE1_F(w, MOE12_V0_LO, MOE12_V0_HI), USSE1_F(w, MOE12_V1_LO, MOE12_V1_HI),
			USSE1_F(w, MOE12_V2_LO, MOE12_V2_HI), USSE1_F(w, MOE12_V3_LO, MOE12_V3_HI));
		break;
	case F_IMO:
		out_add(o, "imo #%d, #%d, #%d, #%d",
			sext(USSE1_F(w, MOE12_V0_LO, MOE12_V0_HI), MOE12_V_BITS),
			sext(USSE1_F(w, MOE12_V1_LO, MOE12_V1_HI), MOE12_V_BITS),
			sext(USSE1_F(w, MOE12_V2_LO, MOE12_V2_HI), MOE12_V_BITS),
			sext(USSE1_F(w, MOE12_V3_LO, MOE12_V3_HI), MOE12_V_BITS));
		break;
	case F_SMLSI:
		out_add(o, "smlsi ");
		for (unsigned int i = 0; i < USSE1_SLOTS; i++) {
			out_add(o, "%s", i ? ", " : "");
			out_sl(o, smlsi_sl(w, i));
		}
		OUT_ITEMS(o, nosched,
			  custom_text(a[0], ITEM_BYTES, "lim0",
				      USSE1_F(w, SMLSI_LIM0_LO, SMLSI_LIM0_HI)),
			  custom_text(a[1], ITEM_BYTES, "lim1",
				      USSE1_F(w, SMLSI_LIM1_LO, SMLSI_LIM1_HI)),
			  custom_text(a[2], ITEM_BYTES, "lim2",
				      USSE1_F(w, SMLSI_LIM2_LO, SMLSI_LIM2_HI)));
		return;
	case F_SETFC:
		out_add(o, "setfc #%u, #%u", USSE1_B(w, SETFC_A0_POS), USSE1_B(w, SETFC_A1_POS));
		break;
	case F_OPFD:
		out_add(o, "op0xfd ");
		out_dst(o, w, USSE1_MODE_PLAIN);
		out_add(o, ", #%u", USSE1_F(w, OPFD_NVAL_LO, OPFD_NVAL_HI));
		OUT_ITEMS(o, bit(w, USSE1_SKIPINV_POS, "skipinv"), nosched);
		return;
	default:	/* the register forms */
		out_add(o, "%s ", forms[f].name);
		out_src1(o, w, USSE1_MODE_PLAIN);
		out_add(o, ", ");
		out_src2(o, w, USSE1_MODE_PLAIN);
		break;
	}
	OUT_ITEMS(o, nosched);
}

static uint32_t limm_value(uint64_t w)
{
	return USSE1_F(w, LIMM_I0_LO, LIMM_I0_HI) |
	       USSE1_F(w, LIMM_I1_LO, LIMM_I1_HI) << LIMM_I1_SHIFT |
	       USSE1_F(w, LIMM_I2_LO, LIMM_I2_HI) << LIMM_I2_SHIFT;
}

static uint32_t emit_imm(uint64_t w)
{
	return USSE1_F(w, EMIT_IMMA_LO, EMIT_IMMA_HI) |
	       USSE1_F(w, EMIT_IMMB_LO, EMIT_IMMB_HI) << EMIT_IMMB_SHIFT |
	       USSE1_F(w, EMIT_IMMC_LO, EMIT_IMMC_HI) << EMIT_IMMC_SHIFT;
}

static unsigned int emit_n(uint64_t w)
{
	return USSE1_F(w, EMIT_NLO_LO, EMIT_NLO_HI) | USSE1_B(w, EMIT_NHI_POS) << EMIT_NHI_SHIFT;
}

static uint32_t ldr_aimm(uint64_t w)
{
	return USSE1_F(w, USSE1_SRC2_NUM_LO, USSE1_SRC2_NUM_HI) |
	       USSE1_F(w, LDR_AHI_LO, LDR_AHI_HI) << LDR_AHI_SHIFT;
}

static void format_other(struct out *o, struct out *err, uint64_t w, enum form f)
{
	char a[2][ITEM_BYTES];
	const char *nosched = bit(w, OT_NOSCHED_POS, "nosched");

	switch (f) {
	case F_IDF:
	case F_WDF:
		out_add(o, "%s", forms[f].name);
		OUT_ITEMS(o, nosched, drc_text(w, OT_DRC_POS),
			  custom_text(a[0], ITEM_BYTES, "path",
				      f == F_IDF ? USSE1_B(w, OT_PATH_POS) : 0));
		return;
	case F_OPD7:
		out_add(o, "op0xd7 #%u", USSE1_F(w, D7_NVAL_LO, D7_NVAL_HI));
		OUT_ITEMS(o, nosched);
		return;
	case F_EMIT:
		out_add(o, "emit%s ", emit_tgt_text[USSE1_F(w, EMIT_TGT_LO, EMIT_TGT_HI)]);
		out_src0(o, w, USSE1_SRC0_EXT_EMIT_POS);
		out_add(o, ", ");
		out_src1(o, w, USSE1_MODE_PLAIN);
		out_add(o, ", ");
		out_src2(o, w, USSE1_MODE_PLAIN);
		OUT_ITEMS(o, nosched, bit(w, USSE1_END_POS, "end"),
			  custom_text(a[0], ITEM_BYTES, "n", emit_n(w)),
			  bit(w, EMIT_F10_POS, "f10"),
			  bit(w, EMIT_F12_POS, "f12"), bit(w, EMIT_F13_POS, "f13"),
			  bit(w, EMIT_F3_20_POS, "f3_20"),
			  custom_text(a[1], ITEM_BYTES, "imm", emit_imm(w)));
		return;
	case F_LIMM:
		out_add(o, "%slimm ", pred3_text[USSE1_F(w, LIMM_PRED_LO, LIMM_PRED_HI)]);
		out_dst(o, w, USSE1_MODE_PLAIN);
		out_add(o, ", #%u", limm_value(w));
		OUT_ITEMS(o, bit(w, USSE1_SKIPINV_POS, "skipinv"),
			  bit(w, LIMM_NOSCHED_POS, "nosched"),
			  bit(w, USSE1_END_POS, "end"));
		return;
	case F_LOCK:
	case F_RELEASE:
		out_add(o, "%s #%u", forms[f].name, USSE1_F(w, LOCK_NVAL_LO, LOCK_NVAL_HI));
		OUT_ITEMS(o, nosched);
		return;
	case F_LDR:
		out_add(o, "ldr ");
		out_opnd(o, dst1_opnd(USSE1_F(w, USSE1_DST_NUM_LO, USSE1_DST_NUM_HI) |
				      USSE1_B(w, LDR_DB_POS) << DST1_BANK_SHIFT));
		if (is_imm_slot(usse1_src2_raw(w))) {
			out_add(o, ", #%u", ldr_aimm(w));
		} else {
			out_add(o, ", ");
			out_src2(o, w, USSE1_MODE_PLAIN);
			check_assert(err, w, LDR_AHI_LO, LDR_AHI_HI, 0, "ldr");
		}
		OUT_ITEMS(o, bit(w, USSE1_SKIPINV_POS, "skipinv"), nosched,
			  drc_text(w, OT_DRC_POS));
		return;
	case F_STR:
		if (is_imm_slot(usse1_src2_raw(w))) {
			out_add(o, "str #%u, ", ldr_aimm(w));
		} else {
			out_add(o, "str ");
			out_src2(o, w, USSE1_MODE_PLAIN);
			out_add(o, ", ");
			check_assert(err, w, LDR_AHI_LO, LDR_AHI_HI, 0, "str");
		}
		out_src1(o, w, USSE1_MODE_PLAIN);
		OUT_ITEMS(o, bit(w, USSE1_SKIPINV_POS, "skipinv"), nosched);
		return;
	default:
		out_add(o, "op0xd6 #%u", USSE1_F(w, D6_NVAL_LO, D6_NVAL_HI));
		OUT_ITEMS(o, nosched, bit(w, D6_F3_6_POS, "f3_6"));
		return;
	}
}

static void format_vis(struct out *o, uint64_t w, enum form f)
{
	const char *syncs = bit(w, VIS_SYNCS_POS, "syncs");
	const char *nosched = bit(w, VIS_NOSCHED_POS, "nosched");
	const char *end = bit(w, USSE1_END_POS, "end");

	if (f == F_PTOFF) {
		out_add(o, "ptoff");
		OUT_ITEMS(o, syncs, nosched, end);
		return;
	}
	if (f == F_ATST8) {
		out_add(o, "%satst8 ", pred2_text[USSE1_F(w, VIS_PRED2_LO, VIS_PRED2_HI)]);
		out_opnd(o, usse1_dst(usse1_dst_raw(w) & SLOT_NOEXT_MASK, USSE1_MODE_PLAIN));
		out_add(o, ", p%u%s, ", USSE1_F(w, ATST8_PDST_LO, ATST8_PDST_HI),
			USSE1_B(w, ATST8_PW_POS) ? "" : ".nw");
	} else if (f == F_DEPTHF) {
		out_add(o, "%sdepthf ", pred2_text[USSE1_F(w, VIS_PRED2_LO, VIS_PRED2_HI)]);
	} else {
		out_add(o, "pcoeff ");
	}
	out_src0(o, w, USSE1_SRC0_EXT_EMIT_POS);
	out_add(o, ", ");
	out_src1(o, w, USSE1_MODE_PLAIN);
	out_add(o, ", ");
	out_src2(o, w, USSE1_MODE_PLAIN);
	if (f == F_ATST8)
		OUT_ITEMS(o, syncs, nosched, end, bit(w, VIS_SEL34_POS, "sel34"),
			  bit(w, VIS_SEL36_POS, "sel36"), bit(w, VIS_SEL37_POS, "sel37"),
			  bit(w, ATST8_F2_25_POS, "f2_25"));
	else if (f == F_DEPTHF)
		OUT_ITEMS(o, syncs, nosched, end, bit(w, VIS_SEL34_POS, "sel34"),
			  bit(w, VIS_SEL37_POS, "sel37"));
	else
		OUT_ITEMS(o, syncs, nosched, end, bit(w, VIS_SEL34_POS, "sel34"),
			  bit(w, VIS_SEL36_POS, "sel36"), bit(w, VIS_SEL37_POS, "sel37"));
}

static void format_phase(struct out *o, uint64_t w, enum form f)
{
	char a[2][ITEM_BYTES];
	const char *nosched = bit(w, PH_NOSCHED_POS, "nosched");

	if (f == F_PHASI) {
		out_add(o, "phas.i #%u, #%u", USSE1_F(w, PHASI_PC_LO, PHASI_PC_HI),
			USSE1_F(w, PHASI_TEMPS4_LO, PHASI_TEMPS4_HI));
		OUT_ITEMS(o, bit(w, PH_END_POS, "end"),
			  custom_text(a[0], ITEM_BYTES, "rate",
				      USSE1_F(w, PHASI_RATE_LO, PHASI_RATE_HI)),
			  custom_text(a[1], ITEM_BYTES, "wait",
				      USSE1_F(w, PHASI_WAIT_LO, PHASI_WAIT_HI)),
			  bit(w, PHASI_SEL43_POS, "sel43"));
		return;
	}
	out_add(o, "%s ", forms[f].name);
	out_src1(o, w, USSE1_MODE_PLAIN);
	out_add(o, ", ");
	out_src2(o, w, USSE1_MODE_PLAIN);
	if (f == F_PHAS) {
		OUT_ITEMS(o, nosched, bit(w, PH_END_POS, "end"));
		return;
	}
	out_add(o, ", #%u", USSE1_F(w, OPFF_NVAL_LO, OPFF_NVAL_HI));
	OUT_ITEMS(o, nosched, bit(w, OPFF_F3_11_POS, "f3_11"), bit(w, OPFF_F3_12_POS, "f3_12"));
}

/* the integer classes' src0 or src1 read in src1's bank (ssum16, firv, firh) */
static struct usse1_opnd src_in_s1_bank(uint64_t w, bool ext)
{
	uint32_t raw = usse1_src1_raw(w) & ~SLOT_NUM_MASK;

	if (!ext)
		raw &= SLOT_NOEXT_MASK;
	return usse1_src(raw | USSE1_F(w, USSE1_SRC0_NUM_LO, USSE1_SRC0_NUM_HI), USSE1_MODE_PLAIN);
}

static void format_int(struct out *o, uint64_t w, enum form f)
{
	char a[4][ITEM_BYTES], rpt[ITEM_BYTES];
	const char *pred = pred2_text[USSE1_F(w, INT_PRED_LO, INT_PRED_HI)];
	const char *skipinv = bit(w, USSE1_SKIPINV_POS, "skipinv");
	const char *nosched = bit(w, INT_NOSCHED_POS, "nosched");
	const char *end = bit(w, USSE1_END_POS, "end");
	unsigned int shift;

	rpt_text(rpt, sizeof(rpt), USSE1_F(w, INT_RPT_LO, INT_RPT_HI));
	switch (f) {
	case F_IMA16:
		out_add(o, "%sima16%s ", pred, bit(w, IMA16_SGN_POS, ".sgn"));
		out_dst(o, w, USSE1_MODE_PLAIN);
		out_add(o, ", ");
		out_src0(o, w, USSE1_SRC0_EXT_NONE);
		out_add(o, ", ");
		out_src1(o, w, USSE1_MODE_PLAIN);
		out_add(o, ", %s", bit(w, IMA16_S2NEG_POS, "-"));
		out_src2(o, w, USSE1_MODE_PLAIN);
		OUT_ITEMS(o, skipinv, nosched, end, rpt,
			  ima16_f1_text[USSE1_F(w, IMA16_F1_LO, IMA16_F1_HI)],
			  ima16_f2_text[USSE1_F(w, IMA16_F2_LO, IMA16_F2_HI)],
			  bit(w, IMA16_S1HI_POS, "s1hi"), bit(w, IMA16_S2HI_POS, "s2hi"),
			  bit(w, IMA16_SAT_POS, "sat"),
			  custom_text(a[0], ITEM_BYTES, "f2_15",
				      USSE1_F(w, IMA16_F2_15_LO, IMA16_F2_15_HI)),
			  bit(w, IMA16_DFLAG1_POS, "dflag1"));
		return;
	case F_IMAE:
		out_add(o, "%simae%s ", pred, bit(w, IMAE_SGN_POS, ".sgn"));
		out_d012(o, w);
		OUT_ITEMS(o, skipinv, nosched, end, rpt,
			  imae_t2_text[USSE1_F(w, IMAE_T2_LO, IMAE_T2_HI)],
			  bit(w, IMAE_S0HI_POS, "s0hi"), bit(w, IMAE_S1HI_POS, "s1hi"),
			  bit(w, IMAE_S2HI_POS, "s2hi"), bit(w, IMAE_COUT_POS, "cout"),
			  bit(w, IMAE_CIN_POS, "cin"), USSE1_B(w, IMAE_CI_POS) ? " ci=i1" : "",
			  bit(w, IMAE_SAT_POS, "sat"),
			  custom_text(a[0], ITEM_BYTES, "f2_15",
				      USSE1_F(w, IMAE_F2_15_LO, IMAE_F2_15_HI)));
		return;
	case F_IMA32:
		out_add(o, "%sima32%s ", pred, bit(w, IMA32_SGN_POS, ".sgn"));
		out_dst(o, w, USSE1_MODE_PLAIN);
		out_add(o, ", ");
		out_src0(o, w, USSE1_SRC0_EXT_IMA32_POS);
		out_add(o, ", ");
		out_src1(o, w, USSE1_MODE_PLAIN);
		out_add(o, ", %s", bit(w, IMA32_S2NEG_POS, "-"));
		out_src2(o, w, USSE1_MODE_PLAIN);
		OUT_ITEMS(o, skipinv, nosched, end, rpt,
			  ima32_hi_text[USSE1_F(w, IMA32_HI_LO, IMA32_HI_HI)],
			  ima32_cin_text[USSE1_F(w, IMA32_CIN_LO, IMA32_CIN_HI)],
			  bit(w, IMA32_NEGP_POS, "negp"));
		return;
	case F_OP1ADRC:
		out_add(o, "%sop1adrc ", pred);
		out_opnd(o, dst1_opnd(USSE1_F(w, USSE1_DST_NUM_LO, USSE1_DST_NUM_HI) |
				      USSE1_B(w, OP1A_DB_POS) << DST1_BANK_SHIFT));
		out_add(o, ", ");
		out_src1(o, w, USSE1_MODE_PLAIN);
		out_add(o, ", ");
		out_src2(o, w, USSE1_MODE_PLAIN);
		OUT_ITEMS(o, skipinv, nosched, end, drc_text(w, OP1A_DRC_POS), rpt);
		return;
	case F_ADIF:
		out_add(o, "%sadif ", pred);
		out_d12(o, w);
		OUT_ITEMS(o, skipinv, nosched, end, rpt);
		return;
	case F_ADIFSUM:
		out_add(o, "%sadifsum ", pred);
		out_d012(o, w);
		OUT_ITEMS(o, skipinv, nosched, end, rpt, bit(w, ADIF_S0F13_POS, "s0f13"));
		return;
	case F_OP16S1:
		out_add(o, "%sop16s1 ", pred);
		out_d012(o, w);
		rpt_text(rpt, sizeof(rpt), USSE1_F(w, INT_RPT_LO, INT_RPT4_HI));
		OUT_ITEMS(o, skipinv, nosched, end, rpt,
			  custom_text(a[0], ITEM_BYTES, "f2_15",
				      USSE1_F(w, O16_F2_15_LO, O16_F2_15_HI)),
			  bit(w, O16_S8_POS, "s8"), bit(w, O16_X38_POS, "x38"),
			  bit(w, O16_X1C_POS, "x1c"),
			  custom_text(a[1], ITEM_BYTES, "x39", USSE1_F(w, O16_X39_LO, O16_X39_HI)),
			  USSE1_B(w, O16_II_POS) ? " i=i1" : "");
		return;
	case F_BILIN:
		out_add(o, "%sbilin%s ", pred, fmt_u8_text[USSE1_F(w, BIL_FMTX_LO, BIL_FMTX_HI)]);
		out_d012(o, w);
		OUT_ITEMS(o, skipinv, nosched, end, rpt, bit(w, BIL_ILEAVE_POS, "ileave"),
			  bit(w, BIL_SRC23_POS, "src23"), bit(w, BIL_DST23_POS, "dst23"),
			  bit(w, BIL_IRND_POS, "rnd"));
		return;
	case F_SSUM16:
	case F_SSUM16_S8:
	case F_SSUM16_O8:
		out_add(o, "%sssum16%s ", pred, fmt_u8_text[f - F_SSUM16]);
		out_dst(o, w, USSE1_MODE_PLAIN);
		out_add(o, ", ");
		out_opnd(o, src_in_s1_bank(w, false));
		out_add(o, ", ");
		out_opnd(o, usse1_src(usse1_src1_raw(w) & SLOT_NOEXT_MASK, USSE1_MODE_PLAIN));
		out_add(o, ", ");
		out_src2(o, w, USSE1_MODE_PLAIN);
		OUT_ITEMS(o, skipinv, nosched, end, rpt, bit(w, SS_X1B_POS, "x1b"),
			  bit(w, SS_X1C_POS, "x1c"), bit(w, SS_X1D_POS, "x1d"),
			  bit(w, SS_NF16_POS, "nf16"));
		return;
	case F_SSUM16I:
		out_add(o, "%sssum16i ", pred);
		out_dst(o, w, USSE1_MODE_PLAIN);
		out_add(o, ", i%u, ", USSE1_F(w, USSE1_SRC0_NUM_LO, USSE1_SRC0_NUM_HI));
		out_src2(o, w, USSE1_MODE_PLAIN);
		OUT_ITEMS(o, skipinv, nosched, end, rpt, bit(w, SS_X1B_POS, "x1b"),
			  bit(w, SS_X1C_POS, "x1c"), bit(w, SS_X1D_POS, "x1d"),
			  bit(w, SS_NF16_POS, "nf16"));
		return;
	default:	/* firv, firh */
		shift = USSE1_F(w, FIR_SH01_LO, FIR_SH01_HI) |
			(f == F_FIRV ? USSE1_F(w, FIR_SH23V_LO, FIR_SH23V_HI) :
				       USSE1_F(w, FIR_SH23H_LO, FIR_SH23H_HI)) << FIR_SH23_SHIFT |
			USSE1_B(w, FIR_SH4_POS) << FIR_SH4_SHIFT;
		out_add(o, "%s%s%s ", pred, forms[f].name,
			fmt_u8_text[USSE1_F(w, FIR_FMTX_LO, FIR_FMTX_HI)]);
		if (f == F_FIRV)
			out_dst(o, w, USSE1_MODE_PLAIN);
		else
			out_add(o, "i%u", USSE1_F(w, USSE1_DST_NUM_LO, USSE1_DST_NUM_HI));
		out_add(o, ", ");
		out_opnd(o, src_in_s1_bank(w, true));
		out_add(o, ", ");
		out_src1(o, w, USSE1_MODE_PLAIN);
		out_add(o, ", ");
		out_src2(o, w, USSE1_MODE_PLAIN);
		if (f == F_FIRV)
			rpt_text(rpt, sizeof(rpt), USSE1_F(w, INT_RPT_LO, INT_RPT4_HI));
		custom_text(a[0], ITEM_BYTES, "a5", USSE1_F(w, FIR_A5_LO, FIR_A5_HI));
		custom_text(a[1], ITEM_BYTES, "coef", USSE1_F(w, FIR_COEF_LO, FIR_COEF_HI));
		custom_text(a[2], ITEM_BYTES, "shift", shift);
		custom_text(a[3], ITEM_BYTES, "a8", USSE1_F(w, FIR_A8_LO, FIR_A8_HI));
		if (f == F_FIRV)
			OUT_ITEMS(o, skipinv, nosched, end, rpt, a[0], a[1], a[2], a[3]);
		else
			OUT_ITEMS(o, skipinv, nosched, end, rpt, a[0], a[1], a[2], a[3],
				  bit(w, FIRH_F2_27_POS, "f2_27"));
		return;
	}
}

/* one of these classes' words, of form @f */
static void format_mine(struct out *o, struct out *err, uint64_t w, enum form f)
{
	switch (f) {
	case F_MOV: case F_MOVC_U8: case F_MOVC_I16: case F_MOVC_I32: case F_MOVC_F32:
	case F_MOVC_C10: case F_F3_S6: case F_F3_S7:
		format_move(o, w, f);
		break;
	case F_TEST: case F_TESTMASK:
		format_test(o, w, f);
		break;
	case F_AND: case F_OR: case F_XOR: case F_SHL: case F_ROL: case F_SHR: case F_ASR:
		format_bitwise(o, err, w, f);
		break;
	case F_RLP:
		format_rlp(o, w);
		break;
	case F_SMP:
		format_smp(o, err, w);
		break;
	case F_LD: case F_ST: case F_ELD_D: case F_ELD_Q:
		format_ldst(o, err, w, f);
		break;
	case F_BA: case F_BR: case F_LAPC: case F_SETL: case F_SAVL: case F_NOP: case F_OP98:
		format_flow(o, w, f);
		break;
	case F_SMOA: case F_SMR: case F_SMBO: case F_IMO: case F_SMLSI: case F_SMOA_R:
	case F_SMR_R: case F_SMLSI_R: case F_SMBO_R: case F_SETFC: case F_OPFD:
		format_moe(o, w, f);
		break;
	case F_IDF: case F_WDF: case F_OPD7: case F_EMIT: case F_LIMM: case F_LOCK:
	case F_RELEASE: case F_LDR: case F_STR: case F_OPD6:
		format_other(o, err, w, f);
		break;
	case F_PCOEFF: case F_PTOFF: case F_ATST8: case F_DEPTHF:
		format_vis(o, w, f);
		break;
	case F_PHAS: case F_PHASI: case F_OPFF: case F_OPFE: case F_OP100:
		format_phase(o, w, f);
		break;
	default:
		format_int(o, w, f);
		break;
	}
}

int sgxemu_usse1_format(uint64_t w, uint8_t fc, char *buf, size_t len)
{
	unsigned int cls = USSE1_F(w, USSE1_CLASS_LO, USSE1_CLASS_HI);
	struct out o = { .n = 0 }, err = { .n = 0 };
	enum form f = F_NONE, conflict = F_NONE;

	o.b[0] = '\0';
	err.b[0] = '\0';
	if (!class_mine(cls)) {
		int n = sgxemu_usse1_float_format(w, fc, buf, len);

		if (n >= 0)
			return n;
	} else {
		f = form_of(w, &conflict);
	}
	if (f != F_NONE) {
		format_mine(&o, &err, w, f);
	} else {
		/* isaspec's text for a word no form (or two) matches */
		out_add(&o, "no match: %08x%08x", (uint32_t)(w >> WORD_BITS), (uint32_t)w);
		for (unsigned int i = 0; conflict != F_NONE && i < F_COUNT; i++) {
			if ((w & forms[i].fixed) == forms[i].match) {
				out_add(&err, "bitset conflict: %s vs %s", forms[i].name,
					forms[conflict].name);
				break;
			}
		}
	}
	if (err.n)
		out_add(&o, "\t; %s", err.b);
	tidy(o.b);
	return snprintf(buf, len, "%s", o.b);
}

/* ---- execution ------------------------------------------------------------- */

/* The task's last words and its first temporaries, to the task trace */
static void stall_note(struct sgxemu *e, struct sgxemu_task *t, const char *why)
{
	char text[TEXT_BYTES];
	unsigned int n = t->hist_n < 8 ? t->hist_n : 8;

	if (!(e->trace & SGXEMU_TRACE_TASKS_FLAG))
		return;
	sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG, "task stalled at 0x%08x: %s", t->pc, why);
	for (unsigned int k = t->hist_n - n; k != t->hist_n; k++) {
		sgxemu_usse1_format(t->hist_w[k % 8], t->fc, text, sizeof(text));
		sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG, "  %08x: %s", t->hist_pc[k % 8], text);
	}
	for (unsigned int r = 0; r < 16; r += 4)
		sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG, "  r%u-r%u %08x %08x %08x %08x", r, r + 3,
			    t->r[r], t->r[r + 1], t->r[r + 2], t->r[r + 3]);
}

/* The task stops for good, as usse2.c's stall(): a 3D or TA task fails, an EDM task wedges. */
static bool stall(struct sgxemu *e, struct sgxemu_task *t, const char *why)
{
	stall_note(e, t, why);
	if (t->pix || t->ta) {
		t->failed = true;
		e->stats.stalled_tasks++;
		if (!e->err[0])
			sgxemu_fail(e, "%s task stopped at 0x%08x: %s", t->pix ? "3D" : "TA",
				    t->pc, why);
		return false;
	}
	e->stats.stalled_tasks++;
	e->task_live = false;
	e->edm_wedged = true;
	if (!e->err[0])
		sgxemu_fail(e, "task stalled at 0x%08x: %s", t->pc, why);
	return false;
}

static enum sgxemu_req task_req(const struct sgxemu_task *t)
{
	return t->pix ? SGXEMU_REQ_3D : t->ta ? SGXEMU_REQ_TA : SGXEMU_REQ_EDM;
}

static bool mem_op(struct sgxemu *e, struct sgxemu_task *t)
{
	if (t->limited && t->mem_ops >= LIMITED_MEM_OPS)
		return stall(e, t, "the eleventh memory operation of a limited task");
	t->mem_ops++;
	return true;
}

/*
 * The iterations a word with h21 rcnt and h12-15 runs, as a mask: with rcnt every one of
 * count h12-15 + 1, without it the write mask's (ISA.md "Encoding conventions"). A mov
 * with mask 0 runs once on the SGX545 (hardware) and not at all on the SGX530; model:
 * movc, whose mask 0 is the usual encoding, the same.
 */
static uint32_t rm_iters(const struct sgxemu *e, uint64_t w, bool mov)
{
	unsigned int rm = USSE1_F(w, USSE1_RPTMASK_LO, USSE1_RPTMASK_HI);

	if (USSE1_B(w, USSE1_RCNT_POS))
		return GENMASK(rm, 0);
	if (!rm && mov && e->p->family != SGXEMU_FAMILY_SGX530)
		return BIT(0);
	return rm;
}

/* the word's own predicate; *bad for pn */
static bool pred_ok(const struct sgxemu_task *t, uint64_t w, enum form f, bool *bad)
{
	switch (f) {
	case F_IMA16: case F_IMAE: case F_IMA32: case F_OP1ADRC: case F_ADIF: case F_ADIFSUM:
	case F_OP16S1: case F_BILIN: case F_SSUM16: case F_SSUM16_S8: case F_SSUM16_O8:
	case F_SSUM16I: case F_FIRV: case F_FIRH:
		return usse1_pred2(t, USSE1_F(w, INT_PRED_LO, INT_PRED_HI));
	case F_LIMM:
		return usse1_pred3(t, USSE1_F(w, LIMM_PRED_LO, LIMM_PRED_HI), bad);
	case F_DEPTHF:
		return usse1_pred2(t, USSE1_F(w, VIS_PRED2_LO, VIS_PRED2_HI));
	case F_BA: case F_BR: case F_LAPC: case F_SETL: case F_SAVL:
		return usse1_pred3(t, USSE1_F(w, USSE1_PRED3_LO, USSE1_PRED3_HI), bad);
	default:
		break;
	}
	if (USSE1_F(w, USSE1_CLASS_LO, USSE1_CLASS_HI) == USSE1_CLASS_VAL_SPECIAL)
		return true;	/* h24-26 is the op; atst8 tests its own */
	return usse1_pred3(t, USSE1_F(w, USSE1_PRED3_LO, USSE1_PRED3_HI), bad);
}

/* movc's test of one lane: @v signed in @bits */
static bool movc_lane(unsigned int cond, int32_t v)
{
	switch (cond) {
	case MOVC_COND_VAL_Z: return v == 0;
	case MOVC_COND_VAL_NZ: return v != 0;
	case MOVC_COND_VAL_LTZ: return v < 0;
	default: return v >= 0;
	}
}

/* movc: per type (hardware, ISA.md "Moves"): f32 with denormals as zero, i32, and per byte,
 * half or 10-bit channel signed for u8, i16 and c10 */
static uint32_t movc_pick(enum form f, unsigned int cond, uint32_t s0, uint32_t s1, uint32_t s2)
{
	uint32_t r = 0, m;
	float x;
	bool take;

	switch (f) {
	case F_MOVC_F32:
		x = f32_of(s0);
		if (x != x)
			take = cond == MOVC_COND_VAL_NZ;	/* NaN is nz only */
		else
			take = cond == MOVC_COND_VAL_Z ? x == 0.0f : cond == MOVC_COND_VAL_NZ ?
			       x != 0.0f : cond == MOVC_COND_VAL_LTZ ? x < 0.0f : x >= 0.0f;
		return take ? s1 : s2;
	case F_MOVC_I32:
		return movc_lane(cond, (int32_t)s0) ? s1 : s2;
	case F_MOVC_U8:
		for (unsigned int i = 0; i < sizeof(uint32_t); i++) {
			m = GENMASK(BYTE_BITS * i + BYTE_BITS - 1, BYTE_BITS * i);
			take = movc_lane(cond, sext((s0 & m) >> (BYTE_BITS * i), BYTE_BITS));
			r |= (take ? s1 : s2) & m;
		}
		return r;
	case F_MOVC_I16:
		for (unsigned int i = 0; i < sizeof(uint32_t) / sizeof(uint16_t); i++) {
			m = GENMASK(HALF_BITS * i + HALF_BITS - 1, HALF_BITS * i);
			take = movc_lane(cond, sext((s0 & m) >> (HALF_BITS * i), HALF_BITS));
			r |= (take ? s1 : s2) & m;
		}
		return r;
	default:
		/* c10: channels at bits 0-9, 10-19, 20-29; model: bits 30-31 go with channel 2 */
		for (unsigned int i = 0; i < C10_CHANS; i++) {
			unsigned int lo = C10_CHAN_BITS * i;
			unsigned int hi = i == C10_CHANS - 1 ? WORD_SIGN_SHIFT :
						 lo + C10_CHAN_BITS - 1;

			m = GENMASK(hi, lo);
			take = movc_lane(cond, sext(s0 >> lo, C10_CHAN_BITS));
			r |= (take ? s1 : s2) & m;
		}
		return r;
	}
}

static bool x_move(struct sgxemu *e, struct sgxemu_task *t, uint64_t w, enum form f)
{
	struct usse1_opnd d = usse1_dst(usse1_dst_raw(w), USSE1_MODE_PLAIN);
	struct usse1_opnd s1 = usse1_src(usse1_src1_raw(w), USSE1_MODE_PLAIN);
	struct usse1_opnd s2 = usse1_src(usse1_src2_raw(w), USSE1_MODE_PLAIN);
	struct usse1_opnd s0 = usse1_src0(usse1_src0_raw(w, USSE1_SRC0_EXT_NONE), USSE1_MODE_PLAIN);
	unsigned int cond = USSE1_B(w, MOVC_C0_POS) | USSE1_B(w, MOVC_C1_POS) << MOVC_C1_SHIFT;
	uint32_t iters = rm_iters(e, w, true);

	if (f == F_F3_S6 || f == F_F3_S7)
		return stall(e, t, "op0xf3 is not modeled");
	for (unsigned int k = 0; iters; k++, iters >>= 1) {
		uint32_t a, b, c, v;

		if (!(iters & 1))
			continue;
		if (f == F_MOV) {
			if (!usse1_read(e, t, &s1, USSE1_SLOT_SRC1, k, &v))
				return stall(e, t, "mov source bank");
		} else {
			if (!usse1_read(e, t, &s0, USSE1_SLOT_SRC0, k, &a) ||
			    !usse1_read(e, t, &s1, USSE1_SLOT_SRC1, k, &b) ||
			    !usse1_read(e, t, &s2, USSE1_SLOT_SRC2, k, &c))
				return stall(e, t, "movc source bank");
			v = movc_pick(f, cond, a, b, c);
		}
		if (!usse1_write(e, t, &d, USSE1_SLOT_DST, k, v))
			return stall(e, t, "move destination bank");
	}
	return true;
}

/* a shift or rotate as the bitwise class and test run it (ISA.md: shifts by 32 or more give 0) */
static uint32_t shift_op(enum form f, uint32_t a, uint32_t b)
{
	switch (f) {
	case F_SHL: return b >= WORD_BITS ? 0 : a << b;
	case F_SHR: return b >= WORD_BITS ? 0 : a >> b;
	case F_ROL: return rotl32(a, b);
	default: return (uint32_t)((int32_t)a >> (b > WORD_SIGN_SHIFT ? WORD_SIGN_SHIFT : b));
	}
}

static uint32_t bitwise_op(enum form f, uint32_t a, uint32_t b)
{
	switch (f) {
	case F_AND: return a & b;
	case F_OR: return a | b;
	case F_XOR: return a ^ b;
	default: return shift_op(f, a, b);
	}
}

static bool x_bitwise(struct sgxemu *e, struct sgxemu_task *t, uint64_t w, enum form f)
{
	struct usse1_opnd d = usse1_dst(usse1_dst_raw(w), USSE1_MODE_PLAIN);
	struct usse1_opnd s1 = usse1_src(usse1_src1_raw(w), USSE1_MODE_PLAIN);
	struct usse1_opnd s2 = usse1_src(usse1_src2_raw(w), USSE1_MODE_PLAIN);
	unsigned int rot = USSE1_F(w, BW_ROT_LO, BW_ROT_HI);
	uint32_t iters = rm_iters(e, w, false);
	bool imm = bw_imm(w);

	if (USSE1_B(w, BW_PARTIAL_POS))
		return stall(e, t, "a bitwise partial write is not modeled");
	if (!imm && rot)
		return stall(e, t, "rot on a register src2 is not modeled");
	for (unsigned int k = 0; iters; k++, iters >>= 1) {
		uint32_t a, b;

		if (!(iters & 1))
			continue;
		if (!usse1_read(e, t, &s1, USSE1_SLOT_SRC1, k, &a))
			return stall(e, t, "bitwise source bank");
		if (imm)
			b = rotl32(bw_imm16(w), rot);
		else if (!usse1_read(e, t, &s2, USSE1_SLOT_SRC2, k, &b))
			return stall(e, t, "bitwise source bank");
		if (USSE1_B(w, BW_INV_POS))
			b = ~b;
		if (!usse1_write(e, t, &d, USSE1_SLOT_DST, k, bitwise_op(f, a, b)))
			return stall(e, t, "bitwise destination bank");
	}
	return true;
}

/* test's ALU op: its result, sign and zero; false if the model doesn't run it */
static bool test_alu(unsigned int alu, uint32_t a, uint32_t b, uint32_t *v, bool *sign, bool *zero)
{
	static const enum form bw[] = {
		[TS_ALU_VAL_AND - TS_ALU_VAL_AND] = F_AND,
		[TS_ALU_VAL_OR - TS_ALU_VAL_AND] = F_OR,
		[TS_ALU_VAL_XOR - TS_ALU_VAL_AND] = F_XOR,
		[TS_ALU_VAL_SHL - TS_ALU_VAL_AND] = F_SHL,
		[TS_ALU_VAL_SHR - TS_ALU_VAL_AND] = F_SHR,
		[TS_ALU_VAL_ROL - TS_ALU_VAL_AND] = F_ROL,
		[TS_ALU_VAL_ASR - TS_ALU_VAL_AND] = F_ASR,
	};
	float x = f32_of(a), y = f32_of(b), r;

	switch (alu) {
	case TS_ALU_VAL_FADD:
	case TS_ALU_VAL_FSUB:
	case TS_ALU_VAL_FMUL:
	case TS_ALU_VAL_FMIN:
	case TS_ALU_VAL_FMAX:
		/* model: f32 with denormals as zero; fmin/fmax take x when unordered */
		r = alu == TS_ALU_VAL_FADD ? x + y : alu == TS_ALU_VAL_FSUB ? x - y :
		    alu == TS_ALU_VAL_FMUL ? x * y : alu == TS_ALU_VAL_FMIN ? (y < x ? y : x) :
		    (y > x ? y : x);
		*v = f32_bits(r);
		*sign = r < 0.0f;
		*zero = r == 0.0f;
		return true;
	case TS_ALU_VAL_IADD16:
	case TS_ALU_VAL_IADDU16:
	case TS_ALU_VAL_ISUB16:
	case TS_ALU_VAL_ISUBU16:
		/* emu.py: 16 bits, the sign bit 15; isubu16's sign is the borrow */
		a &= HALF_MASK;
		b &= HALF_MASK;
		*v = (alu == TS_ALU_VAL_IADD16 || alu == TS_ALU_VAL_IADDU16 ? a + b : a - b) &
		     HALF_MASK;
		*sign = alu == TS_ALU_VAL_ISUBU16 ? a < b : (*v >> HALF_SIGN_SHIFT) & 1;
		*zero = !*v;
		return true;
	case TS_ALU_VAL_IADD32:
	case TS_ALU_VAL_IADDU32:
		*v = a + b;
		break;
	case TS_ALU_VAL_AND: case TS_ALU_VAL_OR: case TS_ALU_VAL_XOR: case TS_ALU_VAL_SHL:
	case TS_ALU_VAL_SHR: case TS_ALU_VAL_ROL: case TS_ALU_VAL_ASR:
		*v = bitwise_op(bw[alu - TS_ALU_VAL_AND], a, b);
		break;
	default:
		return false;
	}
	*sign = (*v >> WORD_SIGN_SHIFT) & 1;
	*zero = !*v;
	return true;
}

/* the condition on the result (ISA.md "Conditions"): none passes under AND, fails under OR */
static bool test_cond(unsigned int cond, bool sign, bool zero, bool *ok)
{
	unsigned int s = FIELD_GET(TS_COND_SIGN_MASK, cond), z = FIELD_GET(TS_COND_ZERO_MASK, cond);
	bool comb = cond & TS_COND_AND_FLAG, ts, tz;

	*ok = s <= TS_TERM_VAL_CLEAR && z <= TS_TERM_VAL_CLEAR;
	ts = s == TS_TERM_VAL_NONE ? comb : s == TS_TERM_VAL_SET ? sign : !sign;
	tz = z == TS_TERM_VAL_NONE ? comb : z == TS_TERM_VAL_SET ? zero : !zero;
	return comb ? ts && tz : ts || tz;
}

/* test's destination: an F16 one (under fmt) gets its half, @fl rounding an f32 result */
static bool test_dst(struct sgxemu *e, struct sgxemu_task *t, const struct usse1_opnd *d,
		     unsigned int k, uint32_t v, bool fl)
{
	uint32_t old;

	if (d->fmt != USSE1_FMT_F16)
		return usse1_write(e, t, d, USSE1_SLOT_DST, k, v);
	if (!usse1_read(e, t, d, USSE1_SLOT_DST, k, &old))
		return false;
	return usse1_write(e, t, d, USSE1_SLOT_DST, k,
			   usse1_half_set(d, old, fl ? sgxemu_usse1_f16_of_bits(v) : (uint16_t)v));
}

static bool x_test(struct sgxemu *e, struct sgxemu_task *t, uint64_t w, enum form f)
{
	enum usse1_mode mode = test_mode(w);
	struct usse1_opnd d = usse1_dst(usse1_dst_raw(w), mode);
	struct usse1_opnd s1 = usse1_src(usse1_src1_raw(w), mode);
	struct usse1_opnd s2 = usse1_src(usse1_src2_raw(w), mode);
	unsigned int alu = USSE1_F(w, TS_ALU_LO, TS_ALU_HI), cond = test_cond_of(w);
	unsigned int mask = USSE1_F(w, TS_MASK_LO, TS_MASK_HI);
	bool dw = USSE1_B(w, TS_DW_POS), per_chan = f == F_TESTMASK || mask > 1;
	uint32_t iters = per_chan ? mask : BIT(0), tm;

	/*
	 * fmt (ISA.md h18): the float group's operands may be F16 halves, numbered in halves
	 * (hardware, hwt_p10), compared as their f32 values. model: the destination is
	 * numbered as the sources (ISA.md: not drawn); an F16 one gets its half, the result
	 * rounded to F16 or testmask's mask's low 16 bits. The C10 group is not modeled.
	 */
	if (mode == USSE1_MODE_SEL_C10)
		return stall(e, t, "a test with fmt on C10 operands is not modeled");
	if (USSE1_B(w, TS_F2_0_POS))
		return stall(e, t, "test's f2_0 is not modeled");
	if (f == F_TEST && USSE1_F(w, TS_CHAN_LO, TS_CHAN_HI))
		return stall(e, t, "test's chan is not modeled");
	if (f == F_TESTMASK && !dw)
		return stall(e, t, "a testmask without a destination is not modeled");
	switch (USSE1_F(w, TM_TYPE_LO, TM_TYPE_HI)) {
	case TM_TYPE_VAL_BYTE: tm = TM_TRUE_BYTE_MASK; break;
	case TM_TYPE_VAL_WORD: tm = TM_TRUE_WORD_MASK; break;
	case TM_TYPE_VAL_DWORD: tm = TM_TRUE_DWORD_MASK; break;
	default:
		if (f == F_TESTMASK)
			return stall(e, t, "testmask .tm3 is not modeled");
		tm = 0;
		break;
	}
	/* hardware (ISA.md "test vs testmask"): with mask > 1, channel n tests repeat n into pn */
	for (unsigned int k = 0; iters; k++, iters >>= 1) {
		uint32_t a, b, v;
		bool sign, zero, ok, pass;

		if (!(iters & 1))
			continue;
		if (!usse1_read(e, t, &s1, USSE1_SLOT_SRC1, k, &a) ||
		    !usse1_read(e, t, &s2, USSE1_SLOT_SRC2, k, &b))
			return stall(e, t, "test source bank");
		if (s1.fmt == USSE1_FMT_F16)
			a = sgxemu_usse1_f16_bits(usse1_half_get(&s1, a));
		if (s2.fmt == USSE1_FMT_F16)
			b = sgxemu_usse1_f16_bits(usse1_half_get(&s2, b));
		if (!test_alu(alu, a, b, &v, &sign, &zero))
			return stall(e, t, "test ALU op not modeled");
		pass = test_cond(cond, sign, zero, &ok);
		if (!ok)
			return stall(e, t, "test condition not modeled");
		if (f == F_TESTMASK) {
			if (!test_dst(e, t, &d, k, pass ? tm : 0, false))
				return stall(e, t, "testmask destination bank");
			continue;
		}
		t->p[per_chan ? k % TS_PREDS : USSE1_F(w, TS_PDST_LO, TS_PDST_HI)] = pass;
		if (dw && !test_dst(e, t, &d, k, v, true))
			return stall(e, t, "test destination bank");
	}
	return true;
}

/* ld and st (emu.py's addrs(), UKERNEL.md): the address of each repeat */
static bool x_ldst(struct sgxemu *e, struct sgxemu_task *t, uint64_t w, enum form f)
{
	static const unsigned int size_bytes[] = {
		[LS_SIZE_VAL_D] = LS_DWORD_BYTES, [LS_SIZE_VAL_W] = LS_HALF_BYTES,
		[LS_SIZE_VAL_B] = LS_BYTE_BYTES,
	};
	struct usse1_opnd base = usse1_src0(usse1_src0_raw(w, USSE1_SRC0_EXT_MEM_POS),
					     USSE1_MODE_PLAIN);
	struct usse1_opnd off = usse1_src(usse1_src1_raw(w), USSE1_MODE_PLAIN);
	struct usse1_opnd data = usse1_src(usse1_src2_raw(w), USSE1_MODE_PLAIN);
	struct usse1_opnd d = dst1_opnd(USSE1_F(w, USSE1_DST_NUM_LO, USSE1_DST_NUM_HI) |
					USSE1_B(w, LS_DB_POS) << DST1_BANK_SHIFT);
	unsigned int size = USSE1_F(w, LS_SIZE_LO, LS_SIZE_HI), sz;
	unsigned int n = USSE1_F(w, LS_RPT_LO, LS_RPT_HI) + 1;
	bool moe = USSE1_B(w, LS_MOE_POS), post = USSE1_B(w, LS_POSTINC_POS);
	enum sgxemu_req req = task_req(t);
	uint32_t b, o;

	if (f == F_ELD_D || f == F_ELD_Q)
		return stall(e, t, "eld is not modeled");
	if (USSE1_F(w, LS_AM_LO, LS_AM_HI) != LS_AM_VAL_A)
		return stall(e, t, "ld/st address modes .l and .t are not modeled");
	if (size >= ARRAY_SIZE(size_bytes))
		return stall(e, t, "ld/st size .q is not modeled");
	if (f == F_LD && USSE1_B(w, LS_RANGE_POS))
		return stall(e, t, "ld range is not modeled");
	if (USSE1_B(w, LS_PREINC_POS))
		return stall(e, t, "ld/st pre-increment is not modeled");
	if (moe && n != 1)
		return stall(e, t, "ld/st with moe and a repeat is not modeled");
	sz = size_bytes[size];
	if (!usse1_read(e, t, &base, USSE1_SLOT_SRC0, 0, &b) ||
	    !usse1_read(e, t, &off, USSE1_SLOT_SRC1, 0, &o))
		return stall(e, t, "ld/st address bank");
	/* the base register's increment lands before the accesses, as emu.py does it */
	if (post && !usse1_write(e, t, &base, USSE1_SLOT_SRC0, 0, moe ? b + o * sz : b + n * sz))
		return stall(e, t, "ld/st base bank");
	for (unsigned int k = 0; k < n; k++) {
		uint32_t addr, v = 0;
		uint8_t buf[LS_DWORD_BYTES] = { 0 };

		if (moe)
			addr = post ? b : b + o * sz;
		else
			addr = b + (o + (post ? 0 : 1) + k) * sz;
		addr &= ~(sz - 1);	/* model: a halfword or byte from its aligned place */
		if (!mem_op(e, t))
			return false;
		if (f == F_LD) {
			if (sgxemu_mmu_read(e, t->core, req, USSE1_BIF_REQ_USSE_SHIFT, addr, buf,
					    sz))
				return stall(e, t, "load fault");
			for (unsigned int i = 0; i < sz; i++)
				v |= (uint32_t)buf[i] << (BYTE_BITS * i);
			if (!usse1_write(e, t, &d, USSE1_SLOT_DST, k, v))
				return stall(e, t, "load destination bank");
		} else {
			if (!usse1_read(e, t, &data, USSE1_SLOT_SRC2, k, &v))
				return stall(e, t, "store data bank");
			for (unsigned int i = 0; i < sz; i++)
				buf[i] = (uint8_t)(v >> (BYTE_BITS * i));
			if (sgxemu_mmu_write(e, t->core, req, USSE1_BIF_REQ_USSE_SHIFT, addr, buf,
					     sz))
				return stall(e, t, "store fault");
			if (t->event)
				sgxemu_logf(e, SGXEMU_TRACE_UREGS_FLAG, "%08x: st [0x%08x] = 0x%08x",
					    t->pc, addr, v);
		}
	}
	return true;
}

/* an immediate source of an integer op: 7 bits, signed when @sgn */
static uint32_t int_imm(const struct usse1_opnd *o, uint32_t v, bool sgn)
{
	if (o->kind == USSE1_KIND_IMM && sgn)
		return (uint32_t)sext(v, IMM7_BITS);
	return v;
}

/* ima16's source: a 16-bit half or, in the 8-bit formats, a byte (hi picks byte 1) */
static bool ima16_src(const struct usse1_opnd *o, uint32_t v, unsigned int fmt, bool hi, bool sgn,
		      int32_t *r)
{
	switch (fmt) {
	case IMA16_FMT_VAL_16:
		/* ISA.md: immediates are 7-bit signed unless the format is u8 */
		if (o->kind == USSE1_KIND_IMM)
			*r = sext(v, IMM7_BITS);
		else
			*r = sgn ? sext(v, HALF_BITS) : (int32_t)(v & HALF_MASK);
		return true;
	case IMA16_FMT_VAL_U8:
		*r = o->kind == USSE1_KIND_IMM ? (int32_t)v :
		     (int32_t)((v >> (hi ? BYTE_BITS : 0)) & GENMASK(BYTE_BITS - 1, 0));
		return true;
	case IMA16_FMT_VAL_S8:
		*r = o->kind == USSE1_KIND_IMM ? sext(v, IMM7_BITS) :
		     sext(v >> (hi ? BYTE_BITS : 0), BYTE_BITS);
		return true;
	default:
		return false;
	}
}

static bool x_int(struct sgxemu *e, struct sgxemu_task *t, uint64_t w, enum form f)
{
	struct usse1_opnd d = usse1_dst(usse1_dst_raw(w), USSE1_MODE_PLAIN);
	struct usse1_opnd s1 = usse1_src(usse1_src1_raw(w), USSE1_MODE_PLAIN);
	struct usse1_opnd s2 = usse1_src(usse1_src2_raw(w), USSE1_MODE_PLAIN);
	struct usse1_opnd s0;
	unsigned int n = USSE1_F(w, INT_RPT_LO, INT_RPT_HI) + 1;

	switch (f) {
	case F_IMA16:
		if (USSE1_B(w, IMA16_SAT_POS) || USSE1_B(w, IMA16_DFLAG1_POS) ||
		    USSE1_F(w, IMA16_F2_15_LO, IMA16_F2_15_HI))
			return stall(e, t, "ima16 sat, dflag1 or f2_15 is not modeled");
		s0 = usse1_src0(usse1_src0_raw(w, USSE1_SRC0_EXT_NONE), USSE1_MODE_PLAIN);
		break;
	case F_IMAE:
		if (USSE1_B(w, IMAE_COUT_POS) || USSE1_B(w, IMAE_CIN_POS) ||
		    USSE1_B(w, IMAE_SAT_POS) || USSE1_F(w, IMAE_F2_15_LO, IMAE_F2_15_HI) ||
		    USSE1_F(w, IMAE_T2_LO, IMAE_T2_HI) > IMAE_T2_VAL_U32)
			return stall(e, t, "imae carry, sat, f2_15 or t2=x3 is not modeled");
		s0 = usse1_src0(usse1_src0_raw(w, USSE1_SRC0_EXT_NONE), USSE1_MODE_PLAIN);
		break;
	case F_IMA32:
		if (USSE1_F(w, IMA32_CIN_LO, IMA32_CIN_HI))
			return stall(e, t, "ima32 carry-in is not modeled");
		if (USSE1_F(w, IMA32_HI_LO, IMA32_HI_HI) != IMA32_HI_VAL_NONE &&
		    (USSE1_F(w, IMA32_HI_LO, IMA32_HI_HI) < IMA32_HI_VAL_I0 ||
		     USSE1_F(w, IMA32_HI_LO, IMA32_HI_HI) > IMA32_HI_VAL_I2))
			return stall(e, t, "ima32 hi=1, 2, 3 or 7 is not modeled");
		s0 = usse1_src0(usse1_src0_raw(w, USSE1_SRC0_EXT_IMA32_POS), USSE1_MODE_PLAIN);
		break;
	default:
		return stall(e, t, "this integer op is not modeled (ISA.md gives no meaning)");
	}
	for (unsigned int k = 0; k < n; k++) {
		uint32_t a, b, c, v;

		if (!usse1_read(e, t, &s0, USSE1_SLOT_SRC0, k, &a) ||
		    !usse1_read(e, t, &s1, USSE1_SLOT_SRC1, k, &b) ||
		    !usse1_read(e, t, &s2, USSE1_SLOT_SRC2, k, &c))
			return stall(e, t, "integer source bank");
		if (f == F_IMA16) {
			bool sgn = USSE1_B(w, IMA16_SGN_POS);
			int32_t x, y, z;
			int64_t r;

			/* src0 has no format field: a 16-bit half (model) */
			x = sgn ? sext(a, HALF_BITS) : (int32_t)(a & HALF_MASK);
			if (!ima16_src(&s1, b, USSE1_F(w, IMA16_F1_LO, IMA16_F1_HI),
				       USSE1_B(w, IMA16_S1HI_POS), sgn, &y) ||
			    !ima16_src(&s2, c, USSE1_F(w, IMA16_F2_LO, IMA16_F2_HI),
				       USSE1_B(w, IMA16_S2HI_POS), sgn, &z))
				return stall(e, t, "ima16 format o8 is not modeled");
			if (USSE1_B(w, IMA16_S2NEG_POS))
				z = -z;
			/* model (emu.py): the low 16 bits, zero-extended */
			r = (int64_t)x * y + z;
			v = (uint32_t)r & HALF_MASK;
		} else if (f == F_IMAE) {
			bool sgn = USSE1_B(w, IMAE_SGN_POS);
			unsigned int t2 = USSE1_F(w, IMAE_T2_LO, IMAE_T2_HI);
			uint32_t ah = USSE1_B(w, IMAE_S0HI_POS) ? a >> HALF_BITS : a & HALF_MASK;
			uint32_t bh = USSE1_B(w, IMAE_S1HI_POS) ? b >> HALF_BITS : b & HALF_MASK;
			uint32_t ch = USSE1_B(w, IMAE_S2HI_POS) ? c >> HALF_BITS : c & HALF_MASK;
			int64_t x = sgn ? sext(ah, HALF_BITS) : (int64_t)ah;
			int64_t y = s1.kind == USSE1_KIND_IMM ?
				    (int64_t)(int32_t)int_imm(&s1, b, sgn) :
				    sgn ? sext(bh, HALF_BITS) : (int64_t)bh;
			int64_t z;

			/* ISA.md: src2 immediates are signed whenever t2 isn't 0 */
			if (s2.kind == USSE1_KIND_IMM)
				z = t2 == IMAE_T2_VAL_U16 ? (int64_t)c : sext(c, IMM7_BITS);
			else if (t2 == IMAE_T2_VAL_U16)
				z = ch;
			else if (t2 == IMAE_T2_VAL_S16)
				z = sext(ch, HALF_BITS);
			else
				z = c;
			v = (uint32_t)(x * y + z);
		} else {
			bool sgn = USSE1_B(w, IMA32_SGN_POS);
			unsigned int hi = USSE1_F(w, IMA32_HI_LO, IMA32_HI_HI);
			uint32_t bb = int_imm(&s1, b, sgn), cc = int_imm(&s2, c, sgn);
			uint64_t p, add, r;

			/* hardware (ISA.md, hw 1a): the low word of src0 * src1 + src2, the high
			 * word to i0-i2; model: the high word of the full sum, signed with .sgn */
			if (sgn) {
				p = (uint64_t)((int64_t)(int32_t)a * (int32_t)bb);
				add = (uint64_t)(int64_t)(int32_t)cc;
			} else {
				p = (uint64_t)a * bb;
				add = cc;
			}
			if (USSE1_B(w, IMA32_NEGP_POS))
				p = 0 - p;
			if (USSE1_B(w, IMA32_S2NEG_POS))
				add = 0 - add;
			r = p + add;
			v = (uint32_t)r;
			if (hi != IMA32_HI_VAL_NONE)
				t->i[hi - IMA32_HI_VAL_I0] = (uint32_t)(r >> WORD_BITS);
		}
		if (!usse1_write(e, t, &d, USSE1_SLOT_DST, k, v))
			return stall(e, t, "integer destination bank");
	}
	return true;
}

/* the link register as savl writes and setl reads it: an instruction index from the code base */
static uint32_t link_index(const struct sgxemu_task *t)
{
	return (t->link - t->code_base) / USSE1_INSN_BYTES;
}

static bool x_flow(struct sgxemu *e, struct sgxemu_task *t, uint64_t w, enum form f,
		   uint32_t *next, bool *end)
{
	uint32_t target = USSE1_F(w, FL_TARGET_LO, FL_TARGET_HI), v;
	struct usse1_opnd o;

	switch (f) {
	case F_BA:
		/* hardware (ISA.md): an instruction index from the task's code base */
		if (USSE1_B(w, FL_LINK_POS))
			t->link = *next;
		*next = t->code_base + target * USSE1_INSN_BYTES;
		return true;
	case F_BR:
		/* hardware: relative to the branch, in instructions */
		if (USSE1_B(w, FL_LINK_POS))
			t->link = *next;
		*next = t->pc + (uint32_t)sext(target, FL_TARGET_BITS) * USSE1_INSN_BYTES;
		return true;
	case F_LAPC:
		*next = t->link;
		return true;
	case F_SETL:
		o = usse1_src(usse1_src1_raw(w), USSE1_MODE_PLAIN);
		if (!usse1_read(e, t, &o, USSE1_SLOT_SRC1, 0, &v))
			return stall(e, t, "setl source bank");
		t->link = t->code_base + v * USSE1_INSN_BYTES;
		return true;
	case F_SAVL:
		o = usse1_dst(usse1_dst_raw(w) & SLOT_NOEXT_MASK, USSE1_MODE_PLAIN);
		if (!usse1_write(e, t, &o, USSE1_SLOT_DST, 0, link_index(t)))
			return stall(e, t, "savl destination bank");
		return true;
	case F_NOP:
		*end = USSE1_B(w, USSE1_END_POS);
		return true;
	default:
		return stall(e, t, "op0x98 is not modeled");
	}
}

static bool x_moe(struct sgxemu *e, struct sgxemu_task *t, uint64_t w, enum form f)
{
	switch (f) {
	case F_SMLSI:
		/* ISA.md (MOE op 2): per operand a signed increment or a swizzle */
		if (USSE1_F(w, SMLSI_LIM0_LO, SMLSI_LIM0_HI) ||
		    USSE1_F(w, SMLSI_LIM1_LO, SMLSI_LIM1_HI) ||
		    USSE1_F(w, SMLSI_LIM2_LO, SMLSI_LIM2_HI))
			return stall(e, t, "smlsi limits are not modeled");
		for (unsigned int i = 0; i < USSE1_SLOTS; i++) {
			uint32_t sl = smlsi_sl(w, i);

			t->moe_swz[i] = sl & SMLSI_SL_SWZ_FLAG;
			if (t->moe_swz[i])
				t->moe_sel[i] = (uint8_t)(sl & SMLSI_SL_VAL_MASK);
			else
				t->moe_inc[i] = (int8_t)sext(sl, SMLSI_V_BITS);
		}
		return true;
	case F_SETFC:
		t->fc = (USSE1_B(w, SETFC_A0_POS) ? USSE1_FC_EFO_F16_FLAG : 0) |
			(USSE1_B(w, SETFC_A1_POS) ? USSE1_FC_C10_FLAG : 0);
		return true;
	case F_SMOA: case F_SMOA_R:
		return stall(e, t, "smoa is not modeled");
	case F_SMR: case F_SMR_R:
		return stall(e, t, "smr is not modeled");
	case F_SMBO: case F_SMBO_R:
		return stall(e, t, "smbo is not modeled");
	case F_IMO:
		return stall(e, t, "imo is not modeled");
	case F_SMLSI_R:
		return stall(e, t, "smlsi.r is not modeled");
	default:
		return stall(e, t, "op0xfd is not modeled");
	}
}

static bool x_emit(struct sgxemu *e, struct sgxemu_task *t, uint64_t w, bool *end)
{
	struct usse1_emit em = {
		.tgt = USSE1_F(w, EMIT_TGT_LO, EMIT_TGT_HI),
		.s0 = usse1_src0(usse1_src0_raw(w, USSE1_SRC0_EXT_EMIT_POS), USSE1_MODE_PLAIN),
		.s1 = usse1_src(usse1_src1_raw(w), USSE1_MODE_PLAIN),
		.s2 = usse1_src(usse1_src2_raw(w), USSE1_MODE_PLAIN),
		.imm = emit_imm(w),
		.n = emit_n(w),
		.f10 = USSE1_B(w, EMIT_F10_POS),
		.f12 = USSE1_B(w, EMIT_F12_POS),
		.f13 = USSE1_B(w, EMIT_F13_POS),
		.f3_20 = USSE1_B(w, EMIT_F3_20_POS),
		.end = USSE1_B(w, USSE1_END_POS),
	};

	if (!sgxemu_usse1_emit(e, t, &em))
		return stall(e, t, "emit form not modeled");
	*end = em.end;
	return true;
}

static bool x_other(struct sgxemu *e, struct sgxemu_task *t, uint64_t w, enum form f, bool *end)
{
	struct usse1_opnd o, a;
	uint32_t addr, v;

	switch (f) {
	case F_IDF:
	case F_WDF:
		/* memory is in order in the model: nothing to wait for */
		return true;
	case F_EMIT:
		return x_emit(e, t, w, end);
	case F_LIMM:
		o = usse1_dst(usse1_dst_raw(w), USSE1_MODE_PLAIN);
		if (!usse1_write(e, t, &o, USSE1_SLOT_DST, 0, limm_value(w)))
			return stall(e, t, "limm destination bank");
		*end = USSE1_B(w, USSE1_END_POS);
		return true;
	case F_LOCK:
		return stall(e, t, "lock (the microkernel's halt; mutexes are not modeled)");
	case F_RELEASE:
		/* model: one task at a time, nothing to release */
		return true;
	case F_LDR:
	case F_STR:
		/* addr in dwords from the register window (emu.py), an immediate or a register */
		a = usse1_src(usse1_src2_raw(w), USSE1_MODE_PLAIN);
		if (is_imm_slot(usse1_src2_raw(w)))
			addr = ldr_aimm(w);
		else if (!usse1_read(e, t, &a, USSE1_SLOT_SRC2, 0, &addr))
			return stall(e, t, "ldr/str address bank");
		if (f == F_LDR) {
			o = dst1_opnd(USSE1_F(w, USSE1_DST_NUM_LO, USSE1_DST_NUM_HI) |
				      USSE1_B(w, LDR_DB_POS) << DST1_BANK_SHIFT);
			if (!usse1_write(e, t, &o, USSE1_SLOT_DST, 0,
					 sgxemu_window_read(e, addr * WINDOW_WORD_BYTES, true)))
				return stall(e, t, "ldr destination bank");
			return true;
		}
		o = usse1_src(usse1_src1_raw(w), USSE1_MODE_PLAIN);
		if (!usse1_read(e, t, &o, USSE1_SLOT_SRC1, 0, &v))
			return stall(e, t, "str source bank");
		sgxemu_logf(e, SGXEMU_TRACE_UREGS_FLAG, "%08x: str 0x%04x = 0x%08x", t->pc,
			    addr * WINDOW_WORD_BYTES, v);
		sgxemu_window_write(e, addr * WINDOW_WORD_BYTES, v, true);
		return true;
	case F_OPD7:
		return stall(e, t, "op0xd7 is not modeled");
	case F_OPD6:
		/* model: state_emit's op0xd6 between emit.t3 and emit.t1 (ISA.md: unknown) */
		if (t->ta)
			return true;
		return stall(e, t, "op0xd6 is not modeled");
	default:
		return stall(e, t, "not modeled");
	}
}

static bool x_vis(struct sgxemu *e, struct sgxemu_task *t, uint64_t w, enum form f,
		  uint32_t *next, bool *end)
{
	struct usse1_opnd d, s0;
	uint32_t v;
	bool keep;

	if (f != F_ATST8) {
		/* model: outside a pixel task there is nothing for them to act on */
		if (t->pix)
			return stall(e, t, "pcoeff, ptoff and depthf are not modeled in a 3D task");
		*end = USSE1_B(w, USSE1_END_POS);
		return true;
	}
	/* the kill (as usse2.c's atst8): a false PRED2 kills the pixel; [end] ends phase 0 and a
	 * kept pixel goes on at phase 1. model: the depth and alpha sources are not read */
	if (USSE1_B(w, ATST8_PW_POS))
		return stall(e, t, "atst8's predicate write is not modeled");
	keep = usse1_pred2(t, USSE1_F(w, VIS_PRED2_LO, VIS_PRED2_HI));
	if (!keep) {
		t->killed = true;
		return false;
	}
	d = usse1_dst(usse1_dst_raw(w) & SLOT_NOEXT_MASK, USSE1_MODE_PLAIN);
	s0 = usse1_src0(usse1_src0_raw(w, USSE1_SRC0_EXT_EMIT_POS), USSE1_MODE_PLAIN);
	if (!usse1_read(e, t, &s0, USSE1_SLOT_SRC0, 0, &v) ||
	    !usse1_write(e, t, &d, USSE1_SLOT_DST, 0, v))
		return stall(e, t, "atst8 operands");
	if (!USSE1_B(w, USSE1_END_POS))
		return true;
	if (!t->has_phase1)
		return stall(e, t, "atst8 ends phase 0, but no phas.i named phase 1");
	*next = t->phase1;
	return true;
}

static bool x_phase(struct sgxemu *e, struct sgxemu_task *t, uint64_t w, enum form f, bool *end)
{
	switch (f) {
	case F_PHASI:
		if (w == PHAS_WORD_RAW_EVENT_START)
			t->ran_fa44 = true;
		if (USSE1_B(w, PH_END_POS)) {
			*end = true;
			return true;
		}
		/* phase 0's opening word: where a kept pixel's phase 1 starts (as ba counts) */
		t->phase1 = t->code_base + USSE1_F(w, PHASI_PC_LO, PHASI_PC_HI) * USSE1_INSN_BYTES;
		t->has_phase1 = true;
		return true;
	case F_PHAS:
		return stall(e, t, "phas with register operands is not modeled");
	default:
		/* op0xff, op0xfe, op0x100: emu.py's cache maintenance, nothing in the model */
		return true;
	}
}

/* what the time estimate counts a word as (model: smp a sample, hw 01 a scalar function) */
static uint32_t time_flags(uint64_t w)
{
	switch (USSE1_F(w, USSE1_CLASS_LO, USSE1_CLASS_HI)) {
	case USSE1_CLASS_VAL_SMP:
		return SGXEMU_TIME_WORD_SAMPLE_FLAG;
	case USSE1_CLASS_VAL_FSCALAR:
		return SGXEMU_TIME_WORD_SCALAR_FLAG;
	}
	return 0;
}

/*
 * Run one word, @f being its form_of() (F_NONE for the float classes); false when the task
 * ended, was killed or stalled.
 */
static bool exec_form(struct sgxemu *e, struct sgxemu_task *t, uint64_t w, enum form f)
{
	unsigned int cls = USSE1_F(w, USSE1_CLASS_LO, USSE1_CLASS_HI);
	uint32_t next = t->pc + USSE1_INSN_BYTES;
	bool bad = false, end = false, ok;

	e->stats.insns++;
	t->hist_pc[t->hist_n % 8] = t->pc;
	t->hist_w[t->hist_n++ % 8] = w;
	sgxemu_time_word(t, time_flags(w));
	if (e->trace & SGXEMU_TRACE_INSNS_FLAG) {
		char text[TEXT_BYTES];

		sgxemu_usse1_format(w, t->fc, text, sizeof(text));
		sgxemu_logf(e, SGXEMU_TRACE_INSNS_FLAG, "%08x: %s  ; %08x %08x", t->pc, text,
			    (uint32_t)w, (uint32_t)(w >> WORD_BITS));
	}
	if (!class_mine(cls)) {
		int r = sgxemu_usse1_float_exec(e, t, w);

		if (r == SGXEMU_FLOAT_RAN) {
			t->pc = next;
			return true;
		}
		if (r == SGXEMU_FLOAT_ENDED)
			return false;
		if (r == SGXEMU_FLOAT_FAILED)
			return stall(e, t, "a float-class instruction the model can't run");
		f = F_NONE;
	}
	if (f == F_NONE) {
		e->stats.unknown_insns++;
		sgxemu_fail(e, "unknown instruction %08x %08x at 0x%08x", (uint32_t)w,
			    (uint32_t)(w >> WORD_BITS), t->pc);
		return stall(e, t, "unknown instruction");
	}
	if (f != F_ATST8 && !pred_ok(t, w, f, &bad)) {
		if (bad)
			return stall(e, t, "predicate pn is not modeled");
		t->pc = next;
		return true;
	}
	switch (f) {
	case F_MOV: case F_MOVC_U8: case F_MOVC_I16: case F_MOVC_I32: case F_MOVC_F32:
	case F_MOVC_C10: case F_F3_S6: case F_F3_S7:
		ok = x_move(e, t, w, f);
		end = USSE1_B(w, USSE1_END_POS);
		break;
	case F_TEST: case F_TESTMASK:
		ok = x_test(e, t, w, f);
		break;
	case F_AND: case F_OR: case F_XOR: case F_SHL: case F_ROL: case F_SHR: case F_ASR:
		ok = x_bitwise(e, t, w, f);
		end = USSE1_B(w, USSE1_END_POS);
		break;
	case F_RLP:
		ok = stall(e, t, "rlp is not modeled (ISA.md's meaning is a guess)");
		break;
	case F_SMP: {
		int r = sgxemu_usse1_smp_exec(e, t, w);

		if (r == SGXEMU_FLOAT_FAILED)
			return stall(e, t, "an smp the model can't run");
		ok = true;
		end = r == SGXEMU_FLOAT_ENDED;
		break;
	}
	case F_LD: case F_ST: case F_ELD_D: case F_ELD_Q:
		ok = x_ldst(e, t, w, f);
		break;
	case F_BA: case F_BR: case F_LAPC: case F_SETL: case F_SAVL: case F_NOP: case F_OP98:
		ok = x_flow(e, t, w, f, &next, &end);
		break;
	case F_SMOA: case F_SMR: case F_SMBO: case F_IMO: case F_SMLSI: case F_SMOA_R:
	case F_SMR_R: case F_SMLSI_R: case F_SMBO_R: case F_SETFC: case F_OPFD:
		ok = x_moe(e, t, w, f);
		break;
	case F_IDF: case F_WDF: case F_OPD7: case F_EMIT: case F_LIMM: case F_LOCK:
	case F_RELEASE: case F_LDR: case F_STR: case F_OPD6:
		ok = x_other(e, t, w, f, &end);
		break;
	case F_PCOEFF: case F_PTOFF: case F_ATST8: case F_DEPTHF:
		ok = x_vis(e, t, w, f, &next, &end);
		break;
	case F_PHAS: case F_PHASI: case F_OPFF: case F_OPFE: case F_OP100:
		ok = x_phase(e, t, w, f, &end);
		break;
	default:
		ok = x_int(e, t, w, f);
		end = USSE1_B(w, USSE1_END_POS);
		break;
	}
	if (!ok || end)
		return false;
	t->pc = next;
	return true;
}

/* Run one word; false when the task ended, was killed or stalled. */
static bool exec(struct sgxemu *e, struct sgxemu_task *t, uint64_t w)
{
	unsigned int cls = USSE1_F(w, USSE1_CLASS_LO, USSE1_CLASS_HI);

	return exec_form(e, t, w, class_mine(cls) ? form_of(w, NULL) : F_NONE);
}

/* ---- the task's entry points ----------------------------------------------- */

void sgxemu_usse1_task_init(struct sgxemu_task *t)
{
	t->fc = USSE1_FC_START_RAW;
	for (unsigned int i = 0; i < USSE1_SLOTS; i++) {
		t->moe_inc[i] = 1;
		t->moe_swz[i] = false;
		t->moe_sel[i] = 0;
	}
}

static bool fetch(struct sgxemu *e, struct sgxemu_task *t, uint64_t *w)
{
	uint8_t b[USSE1_INSN_BYTES];

	if (sgxemu_mmu_read(e, t->core, task_req(t), USSE1_BIF_REQ_USSE_SHIFT, t->pc, b, sizeof(b)))
		return false;
	*w = 0;
	for (int i = USSE1_INSN_BYTES - 1; i >= 0; i--)
		*w = *w << BYTE_BITS | b[i];
	return true;
}

bool sgxemu_usse1_step(struct sgxemu *e, uint64_t *budget)
{
	struct sgxemu_task *t = &e->task;

	while (*budget && e->task_live) {
		uint64_t w;

		if (!fetch(e, t, &w))
			return stall(e, t, "instruction fetch fault");
		(*budget)--;
		if (!exec(e, t, w))
			return false;
	}
	return true;
}

int sgxemu_usse1_task_step(struct sgxemu *e, struct sgxemu_task *t)
{
	uint64_t w;

	if (!fetch(e, t, &w)) {
		stall(e, t, "instruction fetch fault");
		return SGXEMU_TASK_STEP_FAILED;
	}
	if (exec(e, t, w))
		return SGXEMU_TASK_STEP_RUNNING;
	return t->failed ? SGXEMU_TASK_STEP_FAILED : SGXEMU_TASK_STEP_ENDED;
}

bool sgxemu_usse1_run(struct sgxemu *e, struct sgxemu_task *t, uint64_t budget)
{
	while (budget--) {
		uint64_t w;

		if (!fetch(e, t, &w))
			return stall(e, t, "instruction fetch fault");
		if (!exec(e, t, w))
			return !t->failed;
	}
	return stall(e, t, "ran past the instruction budget");
}

/* ---- for the code cache (usse1_jit.c) ------------------------------------- */

int sgxemu_usse1_form(uint64_t w)
{
	unsigned int cls = USSE1_F(w, USSE1_CLASS_LO, USSE1_CLASS_HI);

	return class_mine(cls) ? (int)form_of(w, NULL) : (int)F_NONE;
}

bool sgxemu_usse1_exec(struct sgxemu *e, struct sgxemu_task *t, uint64_t w)
{
	return exec(e, t, w);
}

bool sgxemu_usse1_exec_form(struct sgxemu *e, struct sgxemu_task *t, uint64_t w, int form)
{
	return exec_form(e, t, w, (enum form)form);
}

int sgxemu_usse1_fetch_exec(struct sgxemu *e, struct sgxemu_task *t, uint64_t *budget)
{
	uint64_t w;

	if (!fetch(e, t, &w)) {
		stall(e, t, "instruction fetch fault");
		return SGXEMU_USSE_FETCH_FAULT;
	}
	if (budget)
		(*budget)--;
	return exec(e, t, w) ? SGXEMU_USSE_FETCH_RAN : SGXEMU_USSE_FETCH_STOPPED;
}

bool sgxemu_usse1_stall(struct sgxemu *e, struct sgxemu_task *t, const char *why)
{
	return stall(e, t, why);
}

uint32_t sgxemu_usse1_time_flags(uint64_t w)
{
	return time_flags(w);
}

/* an operand the cache's handlers read (@write false) or write with no failure: the same
 * banks usse1_read() and usse1_write() always find */
static bool jit_opnd_ok(const struct usse1_opnd *o, bool write)
{
	switch (o->kind) {
	case USSE1_KIND_R:
	case USSE1_KIND_O:
	case USSE1_KIND_PA:
	case USSE1_KIND_SA:
	case USSE1_KIND_I:
		return o->fmt == USSE1_FMT_F32;
	case USSE1_KIND_IX:
		return o->fmt == USSE1_FMT_F32 && o->ibank <= USSE1_KIND_SA;
	case USSE1_KIND_IMM:
	case USSE1_KIND_C:
		return !write;
	}
	return false;
}

static const uint8_t jit_bw_ops[] = {
	[F_AND] = SGXEMU_USSE_BW_AND, [F_OR] = SGXEMU_USSE_BW_OR, [F_XOR] = SGXEMU_USSE_BW_XOR,
	[F_SHL] = SGXEMU_USSE_BW_SHL, [F_ROL] = SGXEMU_USSE_BW_ROL, [F_SHR] = SGXEMU_USSE_BW_SHR,
	[F_ASR] = SGXEMU_USSE_BW_ASR,
};

bool sgxemu_usse1_jit_describe(const struct sgxemu *e, uint64_t w, struct sgxemu_usse1_jit_form *jf)
{
	enum form f = (enum form)sgxemu_usse1_form(w);
	bool ok = false;

	memset(jf, 0, sizeof(*jf));
	jf->kind = SGXEMU_USSE1_JIT_OTHER;
	jf->form = (int)f;
	jf->tflags = time_flags(w);
	jf->end = USSE1_B(w, USSE1_END_POS);
	switch (f) {
	case F_MOV:
		jf->kind = SGXEMU_USSE1_JIT_MOV;
		jf->pred = (uint8_t)USSE1_F(w, USSE1_PRED3_LO, USSE1_PRED3_HI);
		jf->iters = rm_iters(e, w, true);
		jf->d = usse1_dst(usse1_dst_raw(w), USSE1_MODE_PLAIN);
		jf->s1 = usse1_src(usse1_src1_raw(w), USSE1_MODE_PLAIN);
		ok = jit_opnd_ok(&jf->d, true) && jit_opnd_ok(&jf->s1, false);
		break;
	case F_AND: case F_OR: case F_XOR: case F_SHL: case F_ROL: case F_SHR: case F_ASR:
		jf->kind = SGXEMU_USSE1_JIT_BITWISE;
		jf->pred = (uint8_t)USSE1_F(w, USSE1_PRED3_LO, USSE1_PRED3_HI);
		jf->op = jit_bw_ops[f];
		jf->iters = rm_iters(e, w, false);
		jf->d = usse1_dst(usse1_dst_raw(w), USSE1_MODE_PLAIN);
		jf->s1 = usse1_src(usse1_src1_raw(w), USSE1_MODE_PLAIN);
		jf->s2 = usse1_src(usse1_src2_raw(w), USSE1_MODE_PLAIN);
		jf->s2_imm = bw_imm(w);
		jf->inv = USSE1_B(w, BW_INV_POS);
		if (jf->s2_imm)
			jf->imm = rotl32(bw_imm16(w), USSE1_F(w, BW_ROT_LO, BW_ROT_HI));
		ok = !USSE1_B(w, BW_PARTIAL_POS) &&
		     (jf->s2_imm || !USSE1_F(w, BW_ROT_LO, BW_ROT_HI)) &&
		     jit_opnd_ok(&jf->d, true) && jit_opnd_ok(&jf->s1, false) &&
		     (jf->s2_imm || jit_opnd_ok(&jf->s2, false));
		break;
	case F_LIMM:
		jf->kind = SGXEMU_USSE1_JIT_LIMM;
		jf->pred = (uint8_t)USSE1_F(w, LIMM_PRED_LO, LIMM_PRED_HI);
		jf->d = usse1_dst(usse1_dst_raw(w), USSE1_MODE_PLAIN);
		jf->imm = limm_value(w);
		ok = jit_opnd_ok(&jf->d, true);
		break;
	case F_BA:
	case F_BR:
		jf->kind = f == F_BA ? SGXEMU_USSE1_JIT_BA : SGXEMU_USSE1_JIT_BR;
		jf->pred = (uint8_t)USSE1_F(w, USSE1_PRED3_LO, USSE1_PRED3_HI);
		jf->link = USSE1_B(w, FL_LINK_POS);
		jf->target = f == F_BA ? (int32_t)USSE1_F(w, FL_TARGET_LO, FL_TARGET_HI) :
					 sext(USSE1_F(w, FL_TARGET_LO, FL_TARGET_HI), FL_TARGET_BITS);
		jf->end = false;
		ok = true;
		break;
	case F_LAPC:
		jf->kind = SGXEMU_USSE1_JIT_LAPC;
		jf->pred = (uint8_t)USSE1_F(w, USSE1_PRED3_LO, USSE1_PRED3_HI);
		jf->end = false;
		ok = true;
		break;
	case F_NOP:
	case F_IDF:
	case F_WDF:
		/* the special class: no predicate; a nop's [end] is the interpreter's */
		jf->kind = SGXEMU_USSE1_JIT_NOTHING;
		ok = f != F_NOP || !jf->end;
		jf->end = false;
		break;
	case F_PHASI:
		/* the special class: no predicate; [end] is h19 */
		jf->kind = SGXEMU_USSE1_JIT_PHASI;
		jf->fa44 = w == PHAS_WORD_RAW_EVENT_START;
		jf->end = USSE1_B(w, PH_END_POS);
		jf->target = (int32_t)USSE1_F(w, PHASI_PC_LO, PHASI_PC_HI);
		ok = true;
		break;
	case F_NONE:
		/* a float word: fmad, fadm and fmsa on f32 operands */
		ok = sgxemu_usse1_float_describe(e, w, jf) && jit_opnd_ok(&jf->d, true) &&
		     jit_opnd_ok(&jf->s0, false) && jit_opnd_ok(&jf->s1, false) &&
		     jit_opnd_ok(&jf->s2, false);
		break;
	default:
		break;
	}
	if (jf->pred == USSE1_PRED3_VAL_PN)
		ok = false;
	if (!ok)
		jf->kind = SGXEMU_USSE1_JIT_OTHER;
	return ok;
}

bool sgxemu_usse1_reaches_out(uint64_t w)
{
	switch (USSE1_F(w, USSE1_CLASS_LO, USSE1_CLASS_HI)) {
	case USSE1_CLASS_VAL_FDERIV:
	case USSE1_CLASS_VAL_SMP:
	case USSE1_CLASS_VAL_LD:
	case USSE1_CLASS_VAL_ST:
		return true;
	case USSE1_CLASS_VAL_SPECIAL:
		break;
	default:
		return false;
	}
	switch (form_of(w, NULL)) {
	case F_BA: case F_BR: case F_LAPC: case F_SETL: case F_SAVL: case F_NOP:
	case F_SMLSI: case F_SETFC: case F_IDF: case F_WDF: case F_LIMM:
	/* phas.i keeps its next phase, and the event task's fa44, in its own task */
	case F_PHASI:
		return false;
	default:
		return true;
	}
}

bool sgxemu_usse1_writes_moe(uint64_t w)
{
	switch ((enum form)sgxemu_usse1_form(w)) {
	case F_SMOA: case F_SMR: case F_SMBO: case F_IMO: case F_SMLSI: case F_SMOA_R:
	case F_SMR_R: case F_SMLSI_R: case F_SMBO_R: case F_OPFD:
		return true;
	default:
		return false;
	}
}
