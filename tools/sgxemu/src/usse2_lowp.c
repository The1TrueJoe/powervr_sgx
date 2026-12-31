// SPDX-License-Identifier: MIT
/* Copyright © 2026 Andrew Haines */

/*
 * The USSE2 lowp (8-bit color) classes (sgx2.xml): sop2 (0x10), the sop3
 * family (0x11: sop3, sop3l, lrp1, sop3x), sopwm (0x12), the dot products
 * (0x18: dot3, dot4, dot3s, dot4s) and fpma (0x19).
 *
 * Encodings, field layouts and the text are sgx2.xml's; the execution
 * rules are docs/ISA.md "sop2", "sopwm", "sop3 family", "dot3 / dot4",
 * "ima8 / fpma" and "Fields shared by hw 10-19" (the SGX545 layout, which
 * usse2-isa.md "The lowp classes" finds fits on USSE2), plus the U8
 * hardware results ISA.md "sop2" records (saturating add, subtract clamped
 * at 0, per-byte multiply a*b/255).  The model's operands are 32-bit U8x4
 * registers (byte 0 R, byte 1 G, byte 2 B, byte 3 A).
 *
 * What executes, and the open points that fail cleanly:
 *  - sop2: U8 color and alpha as ISA.md "sop2" (1225-1255).  The asat,
 *    k18/k19 and x7 selects, aneg, C10 operands, and a repeat (RPT) fail (ISA.md 1231-1239;
 *    CLEANROOM-COVERAGE.md 440).
 *  - sopwm: U8 per byte with the 4-bit write mask (h12,h13,h14,h11; ISA.md
 *    1257-1269, usse2-isa.md 2680-2691).  asat, x4/x5, C10 operands and
 *    undefined selects fail.
 *  - sop3: U8 color (src1*c1) cop (src2*c2) and alpha (src1.a * a) aop
 *    (src2.a * c2's alpha) as ISA.md 1273-1282 (the mix and mod examples
 *    at usse2-isa.md 2652-2653 and ISA.md 1309).  asat, arev, C10 and undefined
 *    selects fail.
 *  - sop3l, lrp1, sop3x: decode and format only.  sop3l's alrp alpha is
 *    not defined in ISA.md 1284-1291; lrp1's color is explicitly a guess
 *    from the name (ISA.md 1303); sop3x has never been seen (1305-1307).
 *  - dot3/dot4/dot3s/dot4s: decode and format only.  ISA.md 1311-1327
 *    gives the encoding and the corpus use but no execution formula;
 *    usse2-isa.md "The dot products on hardware" (3001) is class 0x03's
 *    fdp dot, already in usse2_float.c, not this class.
 *  - fpma: U8 c0*c1+c2 per color byte and a0*s1a+s2a for alpha from the
 *    sgx2.xml <doc> and ISA.md 1329-1342; sat (h11, a guessed name) and
 *    the src0 negate (h3) fail, as do C10 and a repeat.
 *  - the U8 multiply's rounding (a*b/255) is not given in the docs: the
 *    model rounds to nearest (the documented 0x80*0x40 -> 0x20 holds either
 *    way); an open question.
 *  - end_guess (h18), skipinv and nosched are formatted; h18 ends the task,
 *    the model's reading for the bitwise class too (not settled on USSE2).
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "sgxemu_int.h"

/* ---- the word and its class --------------------------------------------- */

#define USSE2_CLASS_MASK		GENMASK(31, 27)	/* h27-31 of the high word */
#define   USSE2_CLASS_VAL_SOP2		0x10
#define   USSE2_CLASS_VAL_SOP3		0x11
#define   USSE2_CLASS_VAL_SOPWM		0x12
#define   USSE2_CLASS_VAL_DOT		0x18
#define   USSE2_CLASS_VAL_FPMA		0x19
#define USSE2_LOWP_WORD_LOW_BITS	32		/* bits in the low word */

/* ---- the generic #int slots shared by the lowp classes ------------------ */

#define USSE2_INT_S2N_MASK		GENMASK(6, 0)	/* l0-6 */
#define USSE2_INT_S1N_MASK		GENMASK(13, 7)	/* l7-13 */
#define USSE2_INT_S0N_MASK		GENMASK(20, 14)	/* l14-20 */
#define USSE2_INT_DN_MASK		GENMASK(27, 21)	/* l21-27 */
#define USSE2_INT_S2B_MASK		GENMASK(29, 28)	/* l28-29 */
#define USSE2_INT_S1B_MASK		GENMASK(31, 30)	/* l30-31 */
#define USSE2_INT_DB_MASK		GENMASK(1, 0)	/* h0-1 */
#define USSE2_INT_S0B_SHIFT		2		/* h2 */
#define USSE2_INT_S0B_FLAG		BIT(USSE2_INT_S0B_SHIFT)
#define USSE2_INT_S2E_SHIFT		16		/* h16 */
#define USSE2_INT_S2E_FLAG		BIT(USSE2_INT_S2E_SHIFT)
#define USSE2_INT_S1E_SHIFT		17		/* h17 */
#define USSE2_INT_S1E_FLAG		BIT(USSE2_INT_S1E_SHIFT)
#define USSE2_INT_END_SHIFT		18		/* h18 */
#define USSE2_INT_END_FLAG		BIT(USSE2_INT_END_SHIFT)
#define USSE2_INT_DE_SHIFT		19		/* h19 */
#define USSE2_INT_DE_FLAG		BIT(USSE2_INT_DE_SHIFT)
#define USSE2_INT_NOSCHED_SHIFT		22		/* h22 */
#define USSE2_INT_NOSCHED_FLAG		BIT(USSE2_INT_NOSCHED_SHIFT)
#define USSE2_INT_SKIPINV_SHIFT		23		/* h23 */
#define USSE2_INT_SKIPINV_FLAG		BIT(USSE2_INT_SKIPINV_SHIFT)
#define USSE2_INT_PRED2_MASK		GENMASK(26, 25)	/* h25-26 */

/* the operand layouts (sgx2.xml #dst, #src, #src0) */
#define USSE2_LOWP_OPERAND_NUM_MASK	GENMASK(6, 0)
#define USSE2_LOWP_OPERAND_C10_SHIFT	6		/* bit 6 under C10 enable */
#define USSE2_LOWP_OPERAND_C10_FLAG	BIT(USSE2_LOWP_OPERAND_C10_SHIFT)
#define USSE2_LOWP_DST_BANK_SHIFT	7
#define USSE2_LOWP_DST_BANK_MASK	GENMASK(9, 7)
#define   USSE2_LOWP_DST_BANK_VAL_R	0
#define   USSE2_LOWP_DST_BANK_VAL_O	1
#define   USSE2_LOWP_DST_BANK_VAL_PA	2
#define   USSE2_LOWP_DST_BANK_VAL_IX	3
#define   USSE2_LOWP_DST_BANK_VAL_SA	4
#define   USSE2_LOWP_DST_BANK_VAL_G	5
#define   USSE2_LOWP_DST_BANK_VAL_IDX	6
#define   USSE2_LOWP_DST_BANK_VAL_I	7
#define USSE2_LOWP_DST_DE_BANK_VAL	4	/* h19 is bank code bit 2 */
#define USSE2_LOWP_SRC_BANK_SHIFT	7
#define USSE2_LOWP_SRC_BANK_MASK	GENMASK(8, 7)
#define   USSE2_LOWP_SRC_BANK_VAL_R	0
#define   USSE2_LOWP_SRC_BANK_VAL_O	1
#define   USSE2_LOWP_SRC_BANK_VAL_PA	2
#define   USSE2_LOWP_SRC_BANK_VAL_SA	3
#define USSE2_LOWP_SRC_EXT_SHIFT	9
#define USSE2_LOWP_SRC_EXT_FLAG		BIT(USSE2_LOWP_SRC_EXT_SHIFT)
#define USSE2_LOWP_SRC0_BANK_SHIFT	7
#define USSE2_LOWP_SRC0_BANK_FLAG	BIT(USSE2_LOWP_SRC0_BANK_SHIFT)
#define   USSE2_LOWP_SRC0_BANK_VAL_R	0
#define   USSE2_LOWP_SRC0_BANK_VAL_PA	1
/* indexed operand fields, plain mode (sgx2.xml #dst.ix, #src.ix) */
#define USSE2_LOWP_IX_OFF_MASK		GENMASK(3, 0)
#define USSE2_LOWP_IX_K_SHIFT		4
#define USSE2_LOWP_IX_K_FLAG		BIT(USSE2_LOWP_IX_K_SHIFT)
#define USSE2_LOWP_IX_IB_SHIFT		5
#define USSE2_LOWP_IX_IB_MASK		GENMASK(6, 5)
#define USSE2_LOWP_C_G_OFFSET		0x40	/* g<n> is n + 64 */

/* ---- the U8 values and the fixed-point arithmetic ----------------------- */

#define USSE2_LOWP_BYTE_BITS		8
#define USSE2_LOWP_BYTE_MASK		GENMASK(7, 0)
#define USSE2_LOWP_BYTE_MAX_VAL		0xff
#define USSE2_LOWP_BYTES		4
#define USSE2_LOWP_ALPHA_LANE		3
#define USSE2_LOWP_ONE_VAL		0xff
#define USSE2_LOWP_ZERO_VAL		0
#define USSE2_LOWP_MUL_DIVISOR		255
/* floor and round-to-nearest agree for a remainder up to 127 */
#define USSE2_LOWP_MUL_ROUND_HALF	127	/* model: round to nearest */
#define USSE2_LOWP_SELECT_BASE_MASK	GENMASK(2, 0)
#define USSE2_LOWP_SELECT_COMPLEMENT_VAL 8

/* the operation codes shared by cop/aop */
#define USSE2_LOWP_OP_VAL_ADD		0
#define USSE2_LOWP_OP_VAL_SUB		1
#define USSE2_LOWP_OP_VAL_MIN		2
#define USSE2_LOWP_OP_VAL_MAX		3

/* select values */
#define USSE2_LOWP_SEL_VAL_ZERO		0

/* ---- 0x10 sop2 ---------------------------------------------------------- */

#define USSE2_SOP2_ANEG_SHIFT		14		/* l14 */
#define USSE2_SOP2_ANEG_FLAG		BIT(USSE2_SOP2_ANEG_SHIFT)
#define USSE2_SOP2_AS1C_SHIFT		15		/* l15 */
#define USSE2_SOP2_AS1C_FLAG		BIT(USSE2_SOP2_AS1C_SHIFT)
#define USSE2_SOP2_AOP_MASK		GENMASK(17, 16)	/* l16-17 */
#define USSE2_SOP2_COP_MASK		GENMASK(19, 18)	/* l18-19 */
#define USSE2_SOP2_CS1C_SHIFT		20		/* l20 */
#define USSE2_SOP2_CS1C_FLAG		BIT(USSE2_SOP2_CS1C_SHIFT)
#define USSE2_SOP2_A2C_SHIFT		2		/* h2 */
#define USSE2_SOP2_A2C_FLAG		BIT(USSE2_SOP2_A2C_SHIFT)
#define USSE2_SOP2_C2SEL_MASK		GENMASK(5, 3)	/* h3-5 */
#define USSE2_SOP2_C1SEL_MASK		GENMASK(8, 6)	/* h6-8 */
#define USSE2_SOP2_A2SEL_MASK		GENMASK(10, 9)	/* h9-10 */
#define USSE2_SOP2_A1C_SHIFT		11		/* h11 */
#define USSE2_SOP2_A1C_FLAG		BIT(USSE2_SOP2_A1C_SHIFT)
#define USSE2_SOP2_RPT_MASK		GENMASK(14, 12)	/* h12-14 */
#define USSE2_SOP2_C2C_SHIFT		15		/* h15 */
#define USSE2_SOP2_C2C_FLAG		BIT(USSE2_SOP2_C2C_SHIFT)
#define USSE2_SOP2_A1SEL_MASK		GENMASK(21, 20)	/* h20-21 */
#define USSE2_SOP2_C1C_SHIFT		24		/* h24 */
#define USSE2_SOP2_C1C_FLAG		BIT(USSE2_SOP2_C1C_SHIFT)
#define USSE2_SOP2_C_COMPLEMENT_VAL	8
#define USSE2_SOP2_A_COMPLEMENT_VAL	4
#define USSE2_SOP2_C_VAL_S1		1
#define USSE2_SOP2_C_VAL_S2		2
#define USSE2_SOP2_C_VAL_S1A		3
#define USSE2_SOP2_C_VAL_S2A		4
#define USSE2_SOP2_C_VAL_ASAT		5
#define USSE2_SOP2_C_VAL_K18		6
#define USSE2_SOP2_C_VAL_X7		7
#define USSE2_SOP2_A_VAL_S1A		1
#define USSE2_SOP2_A_VAL_S2A		2
#define USSE2_SOP2_A_VAL_K18		3
#define USSE2_SOP2_A_VAL_ONE		4
#define USSE2_SOP2_A_VAL_1_S1A		5
#define USSE2_SOP2_A_VAL_1_S2A		6
#define USSE2_SOP2_A_VAL_1_K18		7

/* ---- 0x12 sopwm --------------------------------------------------------- */

#define USSE2_SOPWM_L14_20_MASK		GENMASK(20, 14)	/* l14-20 = 0 */
#define USSE2_SOPWM_H2_SHIFT		2		/* h2 = 0 */
#define USSE2_SOPWM_H2_FLAG		BIT(USSE2_SOPWM_H2_SHIFT)
#define USSE2_SOPWM_C2SEL_MASK		GENMASK(5, 3)	/* h3-5 */
#define USSE2_SOPWM_C1SEL_MASK		GENMASK(8, 6)	/* h6-8 */
#define USSE2_SOPWM_AOP_MASK		GENMASK(10, 9)	/* h9-10 */
#define USSE2_SOPWM_M3_SHIFT		11		/* h11 */
#define USSE2_SOPWM_M3_FLAG		BIT(USSE2_SOPWM_M3_SHIFT)
#define USSE2_SOPWM_M012_MASK		GENMASK(14, 12)	/* h12-14 */
#define USSE2_SOPWM_C2C_SHIFT		15		/* h15 */
#define USSE2_SOPWM_C2C_FLAG		BIT(USSE2_SOPWM_C2C_SHIFT)
#define USSE2_SOPWM_COP_MASK		GENMASK(21, 20)	/* h20-21 */
#define USSE2_SOPWM_C1C_SHIFT		24		/* h24 */
#define USSE2_SOPWM_C1C_FLAG		BIT(USSE2_SOPWM_C1C_SHIFT)
#define USSE2_SOPWM_MASK_DEFAULT	15
#define USSE2_SOPWM_MASK_M3_VAL		8
#define USSE2_SOPWM_C_COMPLEMENT_VAL	8
#define USSE2_SOPWM_C_VAL_ASAT		1
#define USSE2_SOPWM_C_VAL_S1		2
#define USSE2_SOPWM_C_VAL_S1A		3
#define USSE2_SOPWM_C_VAL_X4		4
#define USSE2_SOPWM_C_VAL_X5		5
#define USSE2_SOPWM_C_VAL_S2		6
#define USSE2_SOPWM_C_VAL_S2A		7

/* ---- 0x11 the sop3 family ----------------------------------------------- */

#define USSE2_SOP3_H10_SHIFT		10		/* h10: alpha op (0 asop, 1 alrp) */
#define USSE2_SOP3_H10_FLAG		BIT(USSE2_SOP3_H10_SHIFT)
#define USSE2_SOP3_H21_SHIFT		21		/* h21: color op (0 sop, 1 lrp) */
#define USSE2_SOP3_H21_FLAG		BIT(USSE2_SOP3_H21_SHIFT)
#define USSE2_SOP3_S0B_SHIFT		2		/* h2 */
#define USSE2_SOP3_S0B_FLAG		BIT(USSE2_SOP3_S0B_SHIFT)
#define USSE2_SOP3_C2SEL_MASK		GENMASK(5, 3)	/* h3-5 */
#define USSE2_SOP3_C1SEL_MASK		GENMASK(8, 6)	/* h6-8 */
#define USSE2_SOP3_C2C_SHIFT		15		/* h15 */
#define USSE2_SOP3_C2C_FLAG		BIT(USSE2_SOP3_C2C_SHIFT)
#define USSE2_SOP3_C1C_SHIFT		24		/* h24 */
#define USSE2_SOP3_C1C_FLAG		BIT(USSE2_SOP3_C1C_SHIFT)
#define USSE2_SOP3_C_COMPLEMENT_VAL	8
#define USSE2_SOP3_A_COMPLEMENT_VAL	4
#define USSE2_SOP3_C_VAL_ASAT		1
#define USSE2_SOP3_C_VAL_S1		2
#define USSE2_SOP3_C_VAL_S1A		3
#define USSE2_SOP3_C_VAL_S0		4
#define USSE2_SOP3_C_VAL_S0A		5
#define USSE2_SOP3_C_VAL_S2		6
#define USSE2_SOP3_C_VAL_S2A		7
/* sop3: color op sop, alpha op asop */
#define USSE2_SOP3_AOP_SHIFT		9		/* h9 */
#define USSE2_SOP3_AOP_FLAG		BIT(USSE2_SOP3_AOP_SHIFT)
#define USSE2_SOP3_AREV_SHIFT		11		/* h11 */
#define USSE2_SOP3_AREV_FLAG		BIT(USSE2_SOP3_AREV_SHIFT)
#define USSE2_SOP3_ASEL_MASK		GENMASK(13, 12)	/* h12-13 */
#define USSE2_SOP3_AC_SHIFT		14		/* h14 */
#define USSE2_SOP3_AC_FLAG		BIT(USSE2_SOP3_AC_SHIFT)
#define USSE2_SOP3_COP_SHIFT		20		/* h20 */
#define USSE2_SOP3_COP_FLAG		BIT(USSE2_SOP3_COP_SHIFT)
#define USSE2_SOP3_A_VAL_S0A		1
#define USSE2_SOP3_A_VAL_S1A		2
#define USSE2_SOP3_A_VAL_S2A		3
#define USSE2_SOP3_A_VAL_ONE		4
#define USSE2_SOP3_A_VAL_1_S0A		5
#define USSE2_SOP3_A_VAL_1_S1A		6
#define USSE2_SOP3_A_VAL_1_S2A		7
/* sop3l: alpha op alrp */
#define USSE2_SOP3L_A1C_SHIFT		9		/* h9 */
#define USSE2_SOP3L_A1C_FLAG		BIT(USSE2_SOP3L_A1C_SHIFT)
#define USSE2_SOP3L_CNEG_SHIFT		11		/* h11 */
#define USSE2_SOP3L_CNEG_FLAG		BIT(USSE2_SOP3L_CNEG_SHIFT)
#define USSE2_SOP3L_A2SEL_SHIFT		12		/* h12 */
#define USSE2_SOP3L_A2SEL_FLAG		BIT(USSE2_SOP3L_A2SEL_SHIFT)
#define USSE2_SOP3L_A1SEL_SHIFT		13		/* h13 */
#define USSE2_SOP3L_A1SEL_FLAG		BIT(USSE2_SOP3L_A1SEL_SHIFT)
#define USSE2_SOP3L_A2C_SHIFT		14		/* h14 */
#define USSE2_SOP3L_A2C_FLAG		BIT(USSE2_SOP3L_A2C_SHIFT)
#define USSE2_SOP3L_A_COMPLEMENT_VAL	2
#define USSE2_SOP3L_A1_VAL_S1A		1
#define USSE2_SOP3L_A1_VAL_ONE		2
#define USSE2_SOP3L_A1_VAL_1_S1A	3
#define USSE2_SOP3L_A2_VAL_S2A		1
#define USSE2_SOP3L_A2_VAL_ONE		2
#define USSE2_SOP3L_A2_VAL_1_S2A	3
/* lrp1: color op lrp, alpha op asop */
#define USSE2_LRP1_AOP_SHIFT		9		/* h9 */
#define USSE2_LRP1_AOP_FLAG		BIT(USSE2_LRP1_AOP_SHIFT)
#define USSE2_LRP1_LCS_SHIFT		11		/* h11 */
#define USSE2_LRP1_LCS_FLAG		BIT(USSE2_LRP1_LCS_SHIFT)
#define USSE2_LRP1_L2SEL_SHIFT		12		/* h12 */
#define USSE2_LRP1_L2SEL_FLAG		BIT(USSE2_LRP1_L2SEL_SHIFT)
#define USSE2_LRP1_L1SEL_SHIFT		13		/* h13 */
#define USSE2_LRP1_L1SEL_FLAG		BIT(USSE2_LRP1_L1SEL_SHIFT)
#define USSE2_LRP1_L2C_SHIFT		14		/* h14 */
#define USSE2_LRP1_L2C_FLAG		BIT(USSE2_LRP1_L2C_SHIFT)
#define USSE2_LRP1_L1C_SHIFT		20		/* h20 */
#define USSE2_LRP1_L1C_FLAG		BIT(USSE2_LRP1_L1C_SHIFT)
#define USSE2_LRP1_L_COMPLEMENT_VAL	2
/* sop3x: both lrp */
#define USSE2_SOP3X_A1C_SHIFT		9		/* h9 */
#define USSE2_SOP3X_A1C_FLAG		BIT(USSE2_SOP3X_A1C_SHIFT)
#define USSE2_SOP3X_P0_SHIFT		11		/* h11 */
#define USSE2_SOP3X_P0_FLAG		BIT(USSE2_SOP3X_P0_SHIFT)
#define USSE2_SOP3X_A2SEL_SHIFT		12		/* h12 */
#define USSE2_SOP3X_A2SEL_FLAG		BIT(USSE2_SOP3X_A2SEL_SHIFT)
#define USSE2_SOP3X_A1SEL_SHIFT		13		/* h13 */
#define USSE2_SOP3X_A1SEL_FLAG		BIT(USSE2_SOP3X_A1SEL_SHIFT)
#define USSE2_SOP3X_A2C_SHIFT		14		/* h14 */
#define USSE2_SOP3X_A2C_FLAG		BIT(USSE2_SOP3X_A2C_SHIFT)
#define USSE2_SOP3X_P1_SHIFT		20		/* h20 */
#define USSE2_SOP3X_P1_FLAG		BIT(USSE2_SOP3X_P1_SHIFT)
#define USSE2_SOP3X_P1_VAL		2

/* ---- 0x18 the dot products ---------------------------------------------- */

#define USSE2_DOT_H5_SHIFT		5		/* h5: coissued alpha (s form) */
#define USSE2_DOT_H5_FLAG		BIT(USSE2_DOT_H5_SHIFT)
#define USSE2_DOT_H24_SHIFT		24		/* h24: dot4 */
#define USSE2_DOT_H24_FLAG		BIT(USSE2_DOT_H24_SHIFT)
#define USSE2_DOT_NOALPHA_L14_SHIFT	14		/* l14 = 0 */
#define USSE2_DOT_NOALPHA_L14_FLAG	BIT(USSE2_DOT_NOALPHA_L14_SHIFT)
#define USSE2_DOT_NOALPHA_L18_20_MASK	GENMASK(20, 18)	/* l18-20 = 000 */
#define USSE2_DOT_A2C_SHIFT		3		/* h3 */
#define USSE2_DOT_A2C_FLAG		BIT(USSE2_DOT_A2C_SHIFT)
#define USSE2_DOT_F4_SHIFT		4		/* h4 */
#define USSE2_DOT_F4_FLAG		BIT(USSE2_DOT_F4_SHIFT)
#define USSE2_DOT_F6_SHIFT		6		/* h6 */
#define USSE2_DOT_F6_FLAG		BIT(USSE2_DOT_F6_SHIFT)
#define USSE2_DOT_DCS_MASK		GENMASK(8, 7)	/* h7-8 */
#define USSE2_DOT_A2SEL_MASK		GENMASK(10, 9)	/* h9-10 */
#define USSE2_DOT_S1C_SHIFT		11		/* h11 */
#define USSE2_DOT_S1C_FLAG		BIT(USSE2_DOT_S1C_SHIFT)
#define USSE2_DOT_RPT_MASK		GENMASK(14, 12)	/* h12-14 */
#define USSE2_DOT_S2C_SHIFT		15		/* h15 */
#define USSE2_DOT_S2C_FLAG		BIT(USSE2_DOT_S2C_SHIFT)
#define USSE2_DOT_A1SEL_MASK		GENMASK(21, 20)	/* h20-21 */
#define USSE2_DOT_A1C_SHIFT		2		/* h2 (no-alpha form) */
#define USSE2_DOT_A1C_FLAG		BIT(USSE2_DOT_A1C_SHIFT)
#define USSE2_DOT_S0B_SHIFT		2		/* h2 (s form) */
#define USSE2_DOT_S0B_FLAG		BIT(USSE2_DOT_S0B_SHIFT)
#define USSE2_DOT_S1AC_SHIFT		15		/* l15 (no-alpha form) */
#define USSE2_DOT_S1AC_FLAG		BIT(USSE2_DOT_S1AC_SHIFT)
#define USSE2_DOT_DAS_MASK		GENMASK(17, 16)	/* l16-17 */
#define USSE2_DOT_A_COMPLEMENT_VAL	4

/* ---- 0x19 fpma ---------------------------------------------------------- */

#define USSE2_FPMA_S0B_SHIFT		2		/* h2 */
#define USSE2_FPMA_S0B_FLAG		BIT(USSE2_FPMA_S0B_SHIFT)
#define USSE2_FPMA_S0NEG_SHIFT		3		/* h3 */
#define USSE2_FPMA_S0NEG_FLAG		BIT(USSE2_FPMA_S0NEG_SHIFT)
#define USSE2_FPMA_C2SEL_SHIFT		4		/* h4 */
#define USSE2_FPMA_C2SEL_FLAG		BIT(USSE2_FPMA_C2SEL_SHIFT)
#define USSE2_FPMA_C1SEL_SHIFT		5		/* h5 */
#define USSE2_FPMA_C1SEL_FLAG		BIT(USSE2_FPMA_C1SEL_SHIFT)
#define USSE2_FPMA_A0C_SHIFT		6		/* h6 */
#define USSE2_FPMA_A0C_FLAG		BIT(USSE2_FPMA_A0C_SHIFT)
#define USSE2_FPMA_A1C_SHIFT		7		/* h7 */
#define USSE2_FPMA_A1C_FLAG		BIT(USSE2_FPMA_A1C_SHIFT)
#define USSE2_FPMA_A2C_SHIFT		8		/* h8 */
#define USSE2_FPMA_A2C_FLAG		BIT(USSE2_FPMA_A2C_SHIFT)
#define USSE2_FPMA_A0SEL_SHIFT		9		/* h9 */
#define USSE2_FPMA_A0SEL_FLAG		BIT(USSE2_FPMA_A0SEL_SHIFT)
#define USSE2_FPMA_C0C_SHIFT		10		/* h10 */
#define USSE2_FPMA_C0C_FLAG		BIT(USSE2_FPMA_C0C_SHIFT)
#define USSE2_FPMA_SAT_SHIFT		11		/* h11 */
#define USSE2_FPMA_SAT_FLAG		BIT(USSE2_FPMA_SAT_SHIFT)
#define USSE2_FPMA_RPT_MASK		GENMASK(14, 12)	/* h12-14 */
#define USSE2_FPMA_C2C_SHIFT		15		/* h15 */
#define USSE2_FPMA_C2C_FLAG		BIT(USSE2_FPMA_C2C_SHIFT)
#define USSE2_FPMA_C0SEL_MASK		GENMASK(21, 20)	/* h20-21 */
#define USSE2_FPMA_C1C_SHIFT		24		/* h24 */
#define USSE2_FPMA_C1C_FLAG		BIT(USSE2_FPMA_C1C_SHIFT)
#define USSE2_FPMA_C0_COMPLEMENT_VAL	4
#define USSE2_FPMA_C1_COMPLEMENT_VAL	2
#define USSE2_FPMA_C2_COMPLEMENT_VAL	2
#define USSE2_FPMA_A0_COMPLEMENT_VAL	2

/* ---- text tables --------------------------------------------------------- */

static const char *const lowp_pred2_text[] = { "", "(p0) ", "(p1) ", "(!p0) " };
static const char *const lowp_ibank_text[] = { "r", "o", "pa", "sa" };

static const char *const lowp_sop2_c1_names[16] = {
	"zero", "s1", "s2", "s1a", "s2a", "asat", "k18", "x7",
	"one", "1-s1", "1-s2", "1-s1a", "1-s2a", "1-asat", "1-k18", "1-x7",
};
static const char *const lowp_sop2_c2_names[16] = {
	"zero", "s1", "s2", "s1a", "s2a", "asat", "k19", "x7",
	"one", "1-s1", "1-s2", "1-s1a", "1-s2a", "1-asat", "1-k19", "1-x7",
};
static const char *const lowp_sop2_a1_names[8] = {
	"zero", "s1a", "s2a", "k18", "one", "1-s1a", "1-s2a", "1-k18",
};
static const char *const lowp_sop2_a2_names[8] = {
	"zero", "s1a", "s2a", "k19", "one", "1-s1a", "1-s2a", "1-k19",
};
static const char *const lowp_sopwm_c_names[16] = {
	"zero", "asat", "s1", "s1a", "x4", "x5", "s2", "s2a",
	"one", "1-asat", "1-s1", "1-s1a", "1-x4", "1-x5", "1-s2", "1-s2a",
};
static const char *const lowp_sop3_c_names[16] = {
	"zero", "asat", "s1", "s1a", "s0", "s0a", "s2", "s2a",
	"one", "1-asat", "1-s1", "1-s1a", "1-s0", "1-s0a", "1-s2", "1-s2a",
};
static const char *const lowp_sop3_a_names[8] = {
	"zero", "s0a", "s1a", "s2a", "one", "1-s0a", "1-s1a", "1-s2a",
};
static const char *const lowp_sop3_a1_names[4] = { "zero", "s1a", "one", "1-s1a" };
static const char *const lowp_sop3_a2_names[4] = { "zero", "s2a", "one", "1-s2a" };
static const char *const lowp_lrp1_l1_names[4] = { "zero", "s1", "one", "1-s1" };
static const char *const lowp_lrp1_l2_names[4] = { "zero", "s2", "one", "1-s2" };
static const char *const lowp_lrp1_cs_names[2] = { "s0", "s0a" };
static const char *const lowp_sop3x_p_names[4] = {
	"s1.s2", "s1.1-s2", "one.s2", "1-s1.s2",
};
static const char *const lowp_dot_a_names[8] = {
	"zero", "s1a", "s2a", "x3", "one", "1-s1a", "1-s2a", "1-x3",
};
static const char *const lowp_ima8_c0_names[8] = {
	"s0", "s1", "s0a", "s1a", "1-s0", "1-s1", "1-s0a", "1-s1a",
};
static const char *const lowp_ima8_c1_names[4] = { "s1", "s1a", "1-s1", "1-s1a" };
static const char *const lowp_ima8_c2_names[4] = { "s2", "s2a", "1-s2", "1-s2a" };
static const char *const lowp_ima8_a0_names[4] = { "s0a", "s1a", "1-s0a", "1-s1a" };
static const char *const lowp_cop4_text[4] = { "", " cop=sub", " cop=min", " cop=max" };
static const char *const lowp_aop4_text[4] = { "", " aop=sub", " aop=min", " aop=max" };
static const char *const lowp_cop2_text[2] = { "", " cop=sub" };
static const char *const lowp_aop2_text[2] = { "", " aop=sub" };
static const char *const lowp_dot_cs_text[4] = { "", " cs=x2", " cs=x4", " cs=x8" };
static const char *const lowp_dot_as_text[4] = { "", " as=x2", " as=x4", " as=x8" };

/* ---- output buffer and sgx2-disasm's tidy pass --------------------------- */

#define USSE2_LOWP_TEXT_MAX	512

struct out {
	char b[USSE2_LOWP_TEXT_MAX];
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

static void tidy(char *s)
{
	char *d, *e, *lb;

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
	bool space = false;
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

/* ---- the classes, for classify() ----------------------------------------- */

enum lowp_kind {
	LK_NONE,
	LK_SOP2,
	LK_SOP3,
	LK_SOP3L,
	LK_LRP1,
	LK_SOP3X,
	LK_SOPWM,
	LK_DOT3,
	LK_DOT4,
	LK_DOT3S,
	LK_DOT4S,
	LK_FPMA,
};

static enum lowp_kind classify(uint32_t lo, uint32_t hi)
{
	switch (FIELD_GET(USSE2_CLASS_MASK, hi)) {
	case USSE2_CLASS_VAL_SOP2:
		return LK_SOP2;
	case USSE2_CLASS_VAL_SOP3: {
		bool alpha_lrp = hi & USSE2_SOP3_H10_FLAG;
		bool color_lrp = hi & USSE2_SOP3_H21_FLAG;

		if (!color_lrp && !alpha_lrp)
			return LK_SOP3;
		if (!color_lrp)
			return LK_SOP3L;
		if (!alpha_lrp)
			return LK_LRP1;
		return LK_SOP3X;
	}
	case USSE2_CLASS_VAL_SOPWM:
		if ((lo & USSE2_SOPWM_L14_20_MASK) || (hi & USSE2_SOPWM_H2_FLAG))
			return LK_NONE;
		return LK_SOPWM;
	case USSE2_CLASS_VAL_DOT:
		if (hi & USSE2_DOT_H5_FLAG)
			return (hi & USSE2_DOT_H24_FLAG) ? LK_DOT4S : LK_DOT3S;
		if ((lo & USSE2_DOT_NOALPHA_L14_FLAG) || (lo & USSE2_DOT_NOALPHA_L18_20_MASK))
			return LK_NONE;
		return (hi & USSE2_DOT_H24_FLAG) ? LK_DOT4 : LK_DOT3;
	case USSE2_CLASS_VAL_FPMA:
		return LK_FPMA;
	}
	return LK_NONE;
}

/* ---- formatting helpers -------------------------------------------------- */

static void lowp_dst_text(struct out *o, uint32_t v)
{
	unsigned int num = FIELD_GET(USSE2_LOWP_OPERAND_NUM_MASK, v);
	unsigned int bank = FIELD_GET(USSE2_LOWP_DST_BANK_MASK, v);

	switch (bank) {
	case USSE2_LOWP_DST_BANK_VAL_R:
		out_add(o, "r%u", num);
		break;
	case USSE2_LOWP_DST_BANK_VAL_O:
		out_add(o, "o%u", num);
		break;
	case USSE2_LOWP_DST_BANK_VAL_PA:
		out_add(o, "pa%u", num);
		break;
	case USSE2_LOWP_DST_BANK_VAL_IX: {
		unsigned int off = FIELD_GET(USSE2_LOWP_IX_OFF_MASK, num);
		unsigned int k = (num & USSE2_LOWP_IX_K_FLAG) ? 1 : 0;
		unsigned int ib = FIELD_GET(USSE2_LOWP_IX_IB_MASK, num);

		out_add(o, "%s[idx%u+%u]", lowp_ibank_text[ib], k + 1, off);
		break;
	}
	case USSE2_LOWP_DST_BANK_VAL_SA:
		out_add(o, "sa%u", num);
		break;
	case USSE2_LOWP_DST_BANK_VAL_G:
		if (num >= USSE2_LOWP_C_G_OFFSET)
			out_add(o, "g%u", num - USSE2_LOWP_C_G_OFFSET);
		else
			out_add(o, "c%u", num);
		break;
	case USSE2_LOWP_DST_BANK_VAL_IDX:
		out_add(o, "idx%u", num);
		break;
	case USSE2_LOWP_DST_BANK_VAL_I:
		out_add(o, "i%u", num);
		break;
	}
}

static void lowp_src_text(struct out *o, uint32_t v)
{
	unsigned int num = FIELD_GET(USSE2_LOWP_OPERAND_NUM_MASK, v);
	unsigned int bank = FIELD_GET(USSE2_LOWP_SRC_BANK_MASK, v);
	bool ext = v & USSE2_LOWP_SRC_EXT_FLAG;

	if (!ext) {
		static const char *const bank_text[] = { "r", "o", "pa", "sa" };

		out_add(o, "%s%u", bank_text[bank], num);
		return;
	}
	switch (bank) {
	case USSE2_LOWP_SRC_BANK_VAL_R: {
		unsigned int off = FIELD_GET(USSE2_LOWP_IX_OFF_MASK, num);
		unsigned int k = (num & USSE2_LOWP_IX_K_FLAG) ? 1 : 0;
		unsigned int ib = FIELD_GET(USSE2_LOWP_IX_IB_MASK, num);

		out_add(o, "%s[idx%u+%u]", lowp_ibank_text[ib], k + 1, off);
		break;
	}
	case USSE2_LOWP_SRC_BANK_VAL_O:
		if (num >= USSE2_LOWP_C_G_OFFSET)
			out_add(o, "g%u", num - USSE2_LOWP_C_G_OFFSET);
		else
			out_add(o, "c%u", num);
		break;
	case USSE2_LOWP_SRC_BANK_VAL_PA:
		out_add(o, "#%u", num);
		break;
	case USSE2_LOWP_SRC_BANK_VAL_SA:
		out_add(o, "i%u", num);
		break;
	}
}

static void lowp_src0_text(struct out *o, uint32_t v)
{
	unsigned int num = FIELD_GET(USSE2_LOWP_OPERAND_NUM_MASK, v);
	bool bank = v & USSE2_LOWP_SRC0_BANK_FLAG;

	out_add(o, "%s%u", bank ? "pa" : "r", num);
}

static uint32_t lowp_src10(uint32_t num, unsigned int bank, unsigned int ext)
{
	return num | FIELD_PREP(USSE2_LOWP_SRC_BANK_MASK, bank) |
	       FIELD_PREP(USSE2_LOWP_SRC_EXT_FLAG, ext);
}

static uint32_t lowp_dst10(uint32_t num, unsigned int bank)
{
	return num | FIELD_PREP(USSE2_LOWP_DST_BANK_MASK, bank);
}

static uint32_t lowp_src1_field(uint32_t lo, uint32_t hi)
{
	return lowp_src10(FIELD_GET(USSE2_INT_S1N_MASK, lo),
			  FIELD_GET(USSE2_INT_S1B_MASK, lo),
			  FIELD_GET(USSE2_INT_S1E_FLAG, hi));
}

static uint32_t lowp_src2_field(uint32_t lo, uint32_t hi)
{
	return lowp_src10(FIELD_GET(USSE2_INT_S2N_MASK, lo),
			  FIELD_GET(USSE2_INT_S2B_MASK, lo),
			  FIELD_GET(USSE2_INT_S2E_FLAG, hi));
}

static uint32_t lowp_dst_field(uint32_t lo, uint32_t hi)
{
	unsigned int bank = FIELD_GET(USSE2_INT_DB_MASK, hi) |
			    ((hi & USSE2_INT_DE_FLAG) ? USSE2_LOWP_DST_DE_BANK_VAL : 0);

	return lowp_dst10(FIELD_GET(USSE2_INT_DN_MASK, lo), bank);
}

static uint32_t lowp_src0_field(uint32_t lo, uint32_t hi)
{
	return FIELD_GET(USSE2_INT_S0N_MASK, lo) |
	       FIELD_PREP(USSE2_LOWP_SRC0_BANK_FLAG, (hi & USSE2_INT_S0B_FLAG) ? 1 : 0);
}

static void lowp_int_flags(struct out *o, uint32_t hi)
{
	if (hi & USSE2_INT_SKIPINV_FLAG)
		out_add(o, " skipinv");
	if (hi & USSE2_INT_NOSCHED_FLAG)
		out_add(o, " nosched");
	if (hi & USSE2_INT_END_FLAG)
		out_add(o, " end_guess");
}

static void lowp_rpt_item(struct out *o, unsigned int rpt)
{
	if (rpt)
		out_add(o, " rpt=%u", rpt + 1);
}

/* ---- per-class formatting ------------------------------------------------ */

static void format_sop2(struct out *o, uint32_t lo, uint32_t hi)
{
	unsigned int c1 = FIELD_GET(USSE2_SOP2_C1SEL_MASK, hi) |
			  ((hi & USSE2_SOP2_C1C_FLAG) ? USSE2_SOP2_C_COMPLEMENT_VAL : 0);
	unsigned int c2 = FIELD_GET(USSE2_SOP2_C2SEL_MASK, hi) |
			  ((hi & USSE2_SOP2_C2C_FLAG) ? USSE2_SOP2_C_COMPLEMENT_VAL : 0);
	unsigned int a1 = FIELD_GET(USSE2_SOP2_A1SEL_MASK, hi) |
			  ((hi & USSE2_SOP2_A1C_FLAG) ? USSE2_SOP2_A_COMPLEMENT_VAL : 0);
	unsigned int a2 = FIELD_GET(USSE2_SOP2_A2SEL_MASK, hi) |
			  ((hi & USSE2_SOP2_A2C_FLAG) ? USSE2_SOP2_A_COMPLEMENT_VAL : 0);
	unsigned int cop = FIELD_GET(USSE2_SOP2_COP_MASK, lo);
	unsigned int aop = FIELD_GET(USSE2_SOP2_AOP_MASK, lo);
	unsigned int rpt = FIELD_GET(USSE2_SOP2_RPT_MASK, hi);
	unsigned int pred = FIELD_GET(USSE2_INT_PRED2_MASK, hi);

	out_add(o, "%ssop2 ", lowp_pred2_text[pred]);
	lowp_dst_text(o, lowp_dst_field(lo, hi));
	out_add(o, ", ");
	lowp_src_text(o, lowp_src1_field(lo, hi));
	out_add(o, ", ");
	lowp_src_text(o, lowp_src2_field(lo, hi));
	out_add(o, " [");
	lowp_int_flags(o, hi);
	lowp_rpt_item(o, rpt);
	out_add(o, " c1=%s", lowp_sop2_c1_names[c1]);
	out_add(o, " c2=%s", lowp_sop2_c2_names[c2]);
	out_add(o, "%s", lowp_cop4_text[cop]);
	if (lo & USSE2_SOP2_CS1C_FLAG)
		out_add(o, " cs1c");
	out_add(o, " a1=%s", lowp_sop2_a1_names[a1]);
	out_add(o, " a2=%s", lowp_sop2_a2_names[a2]);
	out_add(o, "%s", lowp_aop4_text[aop]);
	if (lo & USSE2_SOP2_AS1C_FLAG)
		out_add(o, " as1c");
	if (lo & USSE2_SOP2_ANEG_FLAG)
		out_add(o, " aneg");
	out_add(o, "]");
}

static void format_sopwm(struct out *o, uint32_t lo, uint32_t hi)
{
	unsigned int c1 = FIELD_GET(USSE2_SOPWM_C1SEL_MASK, hi) |
			  ((hi & USSE2_SOPWM_C1C_FLAG) ? USSE2_SOPWM_C_COMPLEMENT_VAL : 0);
	unsigned int c2 = FIELD_GET(USSE2_SOPWM_C2SEL_MASK, hi) |
			  ((hi & USSE2_SOPWM_C2C_FLAG) ? USSE2_SOPWM_C_COMPLEMENT_VAL : 0);
	unsigned int mask = FIELD_GET(USSE2_SOPWM_M012_MASK, hi) |
			    ((hi & USSE2_SOPWM_M3_FLAG) ? USSE2_SOPWM_MASK_M3_VAL : 0);
	unsigned int cop = FIELD_GET(USSE2_SOPWM_COP_MASK, hi);
	unsigned int aop = FIELD_GET(USSE2_SOPWM_AOP_MASK, hi);
	unsigned int pred = FIELD_GET(USSE2_INT_PRED2_MASK, hi);

	out_add(o, "%ssopwm ", lowp_pred2_text[pred]);
	lowp_dst_text(o, lowp_dst_field(lo, hi));
	out_add(o, ", ");
	lowp_src_text(o, lowp_src1_field(lo, hi));
	out_add(o, ", ");
	lowp_src_text(o, lowp_src2_field(lo, hi));
	out_add(o, " [");
	lowp_int_flags(o, hi);
	if (mask != USSE2_SOPWM_MASK_DEFAULT)
		out_add(o, " mask=%u", mask);
	out_add(o, " c1=%s", lowp_sopwm_c_names[c1]);
	out_add(o, " c2=%s", lowp_sopwm_c_names[c2]);
	out_add(o, "%s", lowp_cop4_text[cop]);
	out_add(o, "%s", lowp_aop4_text[aop]);
	out_add(o, "]");
}

static void format_sop3(struct out *o, uint32_t lo, uint32_t hi)
{
	unsigned int c1 = FIELD_GET(USSE2_SOP3_C1SEL_MASK, hi) |
			  ((hi & USSE2_SOP3_C1C_FLAG) ? USSE2_SOP3_C_COMPLEMENT_VAL : 0);
	unsigned int c2 = FIELD_GET(USSE2_SOP3_C2SEL_MASK, hi) |
			  ((hi & USSE2_SOP3_C2C_FLAG) ? USSE2_SOP3_C_COMPLEMENT_VAL : 0);
	unsigned int a = FIELD_GET(USSE2_SOP3_ASEL_MASK, hi) |
			 ((hi & USSE2_SOP3_AC_FLAG) ? USSE2_SOP3_A_COMPLEMENT_VAL : 0);
	unsigned int aop = (hi & USSE2_SOP3_AOP_FLAG) ? 1 : 0;
	unsigned int cop = (hi & USSE2_SOP3_COP_FLAG) ? 1 : 0;
	unsigned int pred = FIELD_GET(USSE2_INT_PRED2_MASK, hi);

	out_add(o, "%ssop3 ", lowp_pred2_text[pred]);
	lowp_dst_text(o, lowp_dst_field(lo, hi));
	out_add(o, ", ");
	lowp_src0_text(o, lowp_src0_field(lo, hi));
	out_add(o, ", ");
	lowp_src_text(o, lowp_src1_field(lo, hi));
	out_add(o, ", ");
	lowp_src_text(o, lowp_src2_field(lo, hi));
	out_add(o, " [");
	lowp_int_flags(o, hi);
	out_add(o, " c1=%s", lowp_sop3_c_names[c1]);
	out_add(o, " c2=%s", lowp_sop3_c_names[c2]);
	out_add(o, "%s", lowp_cop2_text[cop]);
	out_add(o, " a=%s", lowp_sop3_a_names[a]);
	out_add(o, "%s", lowp_aop2_text[aop]);
	if (hi & USSE2_SOP3_AREV_FLAG)
		out_add(o, " arev");
	out_add(o, "]");
}

static void format_sop3l(struct out *o, uint32_t lo, uint32_t hi)
{
	unsigned int c1 = FIELD_GET(USSE2_SOP3_C1SEL_MASK, hi) |
			  ((hi & USSE2_SOP3_C1C_FLAG) ? USSE2_SOP3_C_COMPLEMENT_VAL : 0);
	unsigned int c2 = FIELD_GET(USSE2_SOP3_C2SEL_MASK, hi) |
			  ((hi & USSE2_SOP3_C2C_FLAG) ? USSE2_SOP3_C_COMPLEMENT_VAL : 0);
	unsigned int a1 = ((hi & USSE2_SOP3L_A1SEL_FLAG) ? 1 : 0) |
			  ((hi & USSE2_SOP3L_A1C_FLAG) ? USSE2_SOP3L_A_COMPLEMENT_VAL : 0);
	unsigned int a2 = ((hi & USSE2_SOP3L_A2SEL_FLAG) ? 1 : 0) |
			  ((hi & USSE2_SOP3L_A2C_FLAG) ? USSE2_SOP3L_A_COMPLEMENT_VAL : 0);
	unsigned int cop = (hi & USSE2_SOP3_COP_FLAG) ? 1 : 0;
	unsigned int pred = FIELD_GET(USSE2_INT_PRED2_MASK, hi);

	out_add(o, "%ssop3l ", lowp_pred2_text[pred]);
	lowp_dst_text(o, lowp_dst_field(lo, hi));
	out_add(o, ", ");
	lowp_src0_text(o, lowp_src0_field(lo, hi));
	out_add(o, ", ");
	lowp_src_text(o, lowp_src1_field(lo, hi));
	out_add(o, ", ");
	lowp_src_text(o, lowp_src2_field(lo, hi));
	out_add(o, " [");
	lowp_int_flags(o, hi);
	out_add(o, " c1=%s", lowp_sop3_c_names[c1]);
	out_add(o, " c2=%s", lowp_sop3_c_names[c2]);
	out_add(o, "%s", lowp_cop2_text[cop]);
	out_add(o, " a1=%s", lowp_sop3_a1_names[a1]);
	out_add(o, " a2=%s", lowp_sop3_a2_names[a2]);
	if (hi & USSE2_SOP3L_CNEG_FLAG)
		out_add(o, " cneg");
	out_add(o, "]");
}

static void format_lrp1(struct out *o, uint32_t lo, uint32_t hi)
{
	unsigned int c1 = FIELD_GET(USSE2_SOP3_C1SEL_MASK, hi) |
			  ((hi & USSE2_SOP3_C1C_FLAG) ? USSE2_SOP3_C_COMPLEMENT_VAL : 0);
	unsigned int c2 = FIELD_GET(USSE2_SOP3_C2SEL_MASK, hi) |
			  ((hi & USSE2_SOP3_C2C_FLAG) ? USSE2_SOP3_C_COMPLEMENT_VAL : 0);
	unsigned int l1 = ((hi & USSE2_LRP1_L1SEL_FLAG) ? 1 : 0) |
			  ((hi & USSE2_LRP1_L1C_FLAG) ? USSE2_LRP1_L_COMPLEMENT_VAL : 0);
	unsigned int l2 = ((hi & USSE2_LRP1_L2SEL_FLAG) ? 1 : 0) |
			  ((hi & USSE2_LRP1_L2C_FLAG) ? USSE2_LRP1_L_COMPLEMENT_VAL : 0);
	unsigned int lcs = (hi & USSE2_LRP1_LCS_FLAG) ? 1 : 0;
	unsigned int aop = (hi & USSE2_LRP1_AOP_FLAG) ? 1 : 0;
	unsigned int pred = FIELD_GET(USSE2_INT_PRED2_MASK, hi);

	out_add(o, "%slrp1 ", lowp_pred2_text[pred]);
	lowp_dst_text(o, lowp_dst_field(lo, hi));
	out_add(o, ", ");
	lowp_src0_text(o, lowp_src0_field(lo, hi));
	out_add(o, ", ");
	lowp_src_text(o, lowp_src1_field(lo, hi));
	out_add(o, ", ");
	lowp_src_text(o, lowp_src2_field(lo, hi));
	out_add(o, " [");
	lowp_int_flags(o, hi);
	out_add(o, " l1=%s", lowp_lrp1_l1_names[l1]);
	out_add(o, " l2=%s", lowp_lrp1_l2_names[l2]);
	out_add(o, " cs=%s", lowp_lrp1_cs_names[lcs]);
	out_add(o, " c1=%s", lowp_sop3_c_names[c1]);
	out_add(o, " c2=%s", lowp_sop3_c_names[c2]);
	out_add(o, "%s", lowp_aop2_text[aop]);
	out_add(o, "]");
}

static void format_sop3x(struct out *o, uint32_t lo, uint32_t hi)
{
	unsigned int c1 = FIELD_GET(USSE2_SOP3_C1SEL_MASK, hi) |
			  ((hi & USSE2_SOP3_C1C_FLAG) ? USSE2_SOP3_C_COMPLEMENT_VAL : 0);
	unsigned int c2 = FIELD_GET(USSE2_SOP3_C2SEL_MASK, hi) |
			  ((hi & USSE2_SOP3_C2C_FLAG) ? USSE2_SOP3_C_COMPLEMENT_VAL : 0);
	unsigned int a1 = ((hi & USSE2_SOP3X_A1SEL_FLAG) ? 1 : 0) |
			  ((hi & USSE2_SOP3X_A1C_FLAG) ? USSE2_SOP3L_A_COMPLEMENT_VAL : 0);
	unsigned int a2 = ((hi & USSE2_SOP3X_A2SEL_FLAG) ? 1 : 0) |
			  ((hi & USSE2_SOP3X_A2C_FLAG) ? USSE2_SOP3L_A_COMPLEMENT_VAL : 0);
	unsigned int p = ((hi & USSE2_SOP3X_P0_FLAG) ? 1 : 0) |
			 ((hi & USSE2_SOP3X_P1_FLAG) ? USSE2_SOP3X_P1_VAL : 0);
	unsigned int pred = FIELD_GET(USSE2_INT_PRED2_MASK, hi);

	out_add(o, "%ssop3x ", lowp_pred2_text[pred]);
	lowp_dst_text(o, lowp_dst_field(lo, hi));
	out_add(o, ", ");
	lowp_src0_text(o, lowp_src0_field(lo, hi));
	out_add(o, ", ");
	lowp_src_text(o, lowp_src1_field(lo, hi));
	out_add(o, ", ");
	lowp_src_text(o, lowp_src2_field(lo, hi));
	out_add(o, " [");
	lowp_int_flags(o, hi);
	out_add(o, " c1=%s", lowp_sop3_c_names[c1]);
	out_add(o, " c2=%s", lowp_sop3_c_names[c2]);
	out_add(o, " p=%s", lowp_sop3x_p_names[p]);
	out_add(o, " a1=%s", lowp_sop3_a1_names[a1]);
	out_add(o, " a2=%s", lowp_sop3_a2_names[a2]);
	out_add(o, "]");
}

static void format_dot_noalpha(struct out *o, uint32_t lo, uint32_t hi, enum lowp_kind k)
{
	unsigned int a1 = FIELD_GET(USSE2_DOT_A1SEL_MASK, hi) |
			  ((hi & USSE2_DOT_A1C_FLAG) ? USSE2_DOT_A_COMPLEMENT_VAL : 0);
	unsigned int a2 = FIELD_GET(USSE2_DOT_A2SEL_MASK, hi) |
			  ((hi & USSE2_DOT_A2C_FLAG) ? USSE2_DOT_A_COMPLEMENT_VAL : 0);
	unsigned int dcs = FIELD_GET(USSE2_DOT_DCS_MASK, hi);
	unsigned int das = FIELD_GET(USSE2_DOT_DAS_MASK, lo);
	unsigned int rpt = FIELD_GET(USSE2_DOT_RPT_MASK, hi);
	unsigned int pred = FIELD_GET(USSE2_INT_PRED2_MASK, hi);

	out_add(o, "%s%s ", lowp_pred2_text[pred], k == LK_DOT4 ? "dot4" : "dot3");
	lowp_dst_text(o, lowp_dst_field(lo, hi));
	out_add(o, ", ");
	lowp_src_text(o, lowp_src1_field(lo, hi));
	out_add(o, ", ");
	lowp_src_text(o, lowp_src2_field(lo, hi));
	out_add(o, " [");
	lowp_int_flags(o, hi);
	lowp_rpt_item(o, rpt);
	out_add(o, "%s", lowp_dot_cs_text[dcs]);
	out_add(o, "%s", lowp_dot_as_text[das]);
	out_add(o, " a1=%s", lowp_dot_a_names[a1]);
	out_add(o, " a2=%s", lowp_dot_a_names[a2]);
	if (hi & USSE2_DOT_S1C_FLAG)
		out_add(o, " s1c");
	if (hi & USSE2_DOT_S2C_FLAG)
		out_add(o, " s2c");
	if (lo & USSE2_DOT_S1AC_FLAG)
		out_add(o, " s1ac");
	if (hi & USSE2_DOT_F4_FLAG)
		out_add(o, " f4");
	if (hi & USSE2_DOT_F6_FLAG)
		out_add(o, " f6");
	out_add(o, "]");
}

static void format_dot_s(struct out *o, uint32_t lo, uint32_t hi, enum lowp_kind k)
{
	unsigned int a1 = FIELD_GET(USSE2_DOT_A1SEL_MASK, hi);
	unsigned int a2 = FIELD_GET(USSE2_DOT_A2SEL_MASK, hi) |
			  ((hi & USSE2_DOT_A2C_FLAG) ? USSE2_DOT_A_COMPLEMENT_VAL : 0);
	unsigned int dcs = FIELD_GET(USSE2_DOT_DCS_MASK, hi);
	unsigned int rpt = FIELD_GET(USSE2_DOT_RPT_MASK, hi);
	unsigned int pred = FIELD_GET(USSE2_INT_PRED2_MASK, hi);

	out_add(o, "%s%s ", lowp_pred2_text[pred], k == LK_DOT4S ? "dot4s" : "dot3s");
	lowp_dst_text(o, lowp_dst_field(lo, hi));
	out_add(o, ", ");
	lowp_src0_text(o, lowp_src0_field(lo, hi));
	out_add(o, ", ");
	lowp_src_text(o, lowp_src1_field(lo, hi));
	out_add(o, ", ");
	lowp_src_text(o, lowp_src2_field(lo, hi));
	out_add(o, " [");
	lowp_int_flags(o, hi);
	lowp_rpt_item(o, rpt);
	out_add(o, "%s", lowp_dot_cs_text[dcs]);
	out_add(o, " a1=%s", lowp_dot_a_names[a1]);
	out_add(o, " a2=%s", lowp_dot_a_names[a2]);
	if (hi & USSE2_DOT_S1C_FLAG)
		out_add(o, " s1c");
	if (hi & USSE2_DOT_S2C_FLAG)
		out_add(o, " s2c");
	if (hi & USSE2_DOT_F4_FLAG)
		out_add(o, " f4");
	if (hi & USSE2_DOT_F6_FLAG)
		out_add(o, " f6");
	out_add(o, "]");
}

static void format_fpma(struct out *o, uint32_t lo, uint32_t hi)
{
	unsigned int c0 = FIELD_GET(USSE2_FPMA_C0SEL_MASK, hi) |
			  ((hi & USSE2_FPMA_C0C_FLAG) ? USSE2_FPMA_C0_COMPLEMENT_VAL : 0);
	unsigned int c1 = ((hi & USSE2_FPMA_C1SEL_FLAG) ? 1 : 0) |
			  ((hi & USSE2_FPMA_C1C_FLAG) ? USSE2_FPMA_C1_COMPLEMENT_VAL : 0);
	unsigned int c2 = ((hi & USSE2_FPMA_C2SEL_FLAG) ? 1 : 0) |
			  ((hi & USSE2_FPMA_C2C_FLAG) ? USSE2_FPMA_C2_COMPLEMENT_VAL : 0);
	unsigned int a0 = ((hi & USSE2_FPMA_A0SEL_FLAG) ? 1 : 0) |
			  ((hi & USSE2_FPMA_A0C_FLAG) ? USSE2_FPMA_A0_COMPLEMENT_VAL : 0);
	unsigned int rpt = FIELD_GET(USSE2_FPMA_RPT_MASK, hi);
	unsigned int pred = FIELD_GET(USSE2_INT_PRED2_MASK, hi);

	out_add(o, "%sfpma ", lowp_pred2_text[pred]);
	lowp_dst_text(o, lowp_dst_field(lo, hi));
	out_add(o, ", ");
	if (hi & USSE2_FPMA_S0NEG_FLAG)
		out_add(o, "-");
	lowp_src0_text(o, lowp_src0_field(lo, hi));
	out_add(o, ", ");
	lowp_src_text(o, lowp_src1_field(lo, hi));
	out_add(o, ", ");
	lowp_src_text(o, lowp_src2_field(lo, hi));
	out_add(o, " [");
	lowp_int_flags(o, hi);
	lowp_rpt_item(o, rpt);
	out_add(o, " c0=%s", lowp_ima8_c0_names[c0]);
	out_add(o, " c1=%s", lowp_ima8_c1_names[c1]);
	out_add(o, " c2=%s", lowp_ima8_c2_names[c2]);
	out_add(o, " a0=%s", lowp_ima8_a0_names[a0]);
	if (hi & USSE2_FPMA_A1C_FLAG)
		out_add(o, " a1c");
	if (hi & USSE2_FPMA_A2C_FLAG)
		out_add(o, " a2c");
	if (hi & USSE2_FPMA_SAT_FLAG)
		out_add(o, " sat");
	out_add(o, "]");
}

/* ---- the format entry point ---------------------------------------------- */

int sgxemu_usse2_lowp_format(uint32_t lo, uint32_t hi, char *buf, size_t len)
{
	enum lowp_kind k = classify(lo, hi);
	struct out o = { .n = 0 };

	if (k == LK_NONE)
		return -1;
	o.b[0] = '\0';
	switch (k) {
	case LK_SOP2:
		format_sop2(&o, lo, hi);
		break;
	case LK_SOP3:
		format_sop3(&o, lo, hi);
		break;
	case LK_SOP3L:
		format_sop3l(&o, lo, hi);
		break;
	case LK_LRP1:
		format_lrp1(&o, lo, hi);
		break;
	case LK_SOP3X:
		format_sop3x(&o, lo, hi);
		break;
	case LK_SOPWM:
		format_sopwm(&o, lo, hi);
		break;
	case LK_DOT3:
	case LK_DOT4:
		format_dot_noalpha(&o, lo, hi, k);
		break;
	case LK_DOT3S:
	case LK_DOT4S:
		format_dot_s(&o, lo, hi, k);
		break;
	case LK_FPMA:
		format_fpma(&o, lo, hi);
		break;
	case LK_NONE:
		return -1;
	}
	tidy(o.b);
	return snprintf(buf, len, "%s", o.b);
}

/* ---- execution ----------------------------------------------------------- */

#define USSE2_LOWP_TEMPS	128

static int fail(struct sgxemu *e, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));

static int fail(struct sgxemu *e, const char *fmt, ...)
{
	char msg[SGXEMU_LOG_BYTES];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	sgxemu_fail(e, "%s", msg);
	return SGXEMU_LOWP_FAILED;
}

static unsigned int lowp_byte(uint32_t v, unsigned int lane)
{
	return FIELD_GET(USSE2_LOWP_BYTE_MASK, v >> (lane * USSE2_LOWP_BYTE_BITS));
}

static unsigned int lowp_alpha(uint32_t v)
{
	return lowp_byte(v, USSE2_LOWP_ALPHA_LANE);
}

static uint32_t lowp_bytes_set(uint32_t v, unsigned int lane, unsigned int byte)
{
	uint32_t shift = lane * USSE2_LOWP_BYTE_BITS;

	return (v & ~(USSE2_LOWP_BYTE_MASK << shift)) |
	       ((uint32_t)byte << shift);
}

/* an operand of #src (or #dst when dst is set): 0 ok, -1 failed */
static int lowp_read(struct sgxemu *e, struct sgxemu_task *t, const char *cls,
		     const char *role, uint32_t raw, uint32_t *v)
{
	unsigned int num = FIELD_GET(USSE2_LOWP_OPERAND_NUM_MASK, raw);
	unsigned int bank = FIELD_GET(USSE2_LOWP_SRC_BANK_MASK, raw);

	if (raw & USSE2_LOWP_SRC_EXT_FLAG)
		return fail(e, "%s: %s's indexed/constant/internal bank is not modeled", cls, role);
	if (num & USSE2_LOWP_OPERAND_C10_FLAG)
		return fail(e, "%s: C10 operands are not modeled", cls);
	switch (bank) {
	case USSE2_LOWP_SRC_BANK_VAL_R:
		*v = t->r[num % USSE2_LOWP_TEMPS];
		return 0;
	case USSE2_LOWP_SRC_BANK_VAL_O:
		*v = t->o[num % SGXEMU_USSE_OUTPUTS];
		return 0;
	case USSE2_LOWP_SRC_BANK_VAL_PA:
		*v = t->pa[num % USSE2_LOWP_TEMPS];
		return 0;
	case USSE2_LOWP_SRC_BANK_VAL_SA:
		*v = e->sa[t->core][num % USSE2_LOWP_TEMPS];
		return 0;
	}
	return fail(e, "%s: %s bank %u is not modeled", cls, role, bank);
}

static int lowp_read_dst(struct sgxemu *e, struct sgxemu_task *t, const char *cls,
			 uint32_t raw, uint32_t *v)
{
	unsigned int num = FIELD_GET(USSE2_LOWP_OPERAND_NUM_MASK, raw);
	unsigned int bank = FIELD_GET(USSE2_LOWP_DST_BANK_MASK, raw);

	if (num & USSE2_LOWP_OPERAND_C10_FLAG)
		return fail(e, "%s: C10 operands are not modeled", cls);
	switch (bank) {
	case USSE2_LOWP_DST_BANK_VAL_R:
		*v = t->r[num % USSE2_LOWP_TEMPS];
		return 0;
	case USSE2_LOWP_DST_BANK_VAL_O:
		*v = t->o[num % SGXEMU_USSE_OUTPUTS];
		return 0;
	case USSE2_LOWP_DST_BANK_VAL_PA:
		*v = t->pa[num % USSE2_LOWP_TEMPS];
		return 0;
	case USSE2_LOWP_DST_BANK_VAL_SA:
		*v = e->sa[t->core][num % USSE2_LOWP_TEMPS];
		return 0;
	}
	return fail(e, "%s: destination bank %u is not modeled", cls, bank);
}

static int lowp_write(struct sgxemu *e, struct sgxemu_task *t, const char *cls,
		      uint32_t raw, uint32_t v)
{
	unsigned int num = FIELD_GET(USSE2_LOWP_OPERAND_NUM_MASK, raw);
	unsigned int bank = FIELD_GET(USSE2_LOWP_DST_BANK_MASK, raw);

	if (num & USSE2_LOWP_OPERAND_C10_FLAG)
		return fail(e, "%s: C10 operands are not modeled", cls);
	switch (bank) {
	case USSE2_LOWP_DST_BANK_VAL_R:
		t->r[num % USSE2_LOWP_TEMPS] = v;
		t->dirty |= sgxemu_task_dirty_r(num % USSE2_LOWP_TEMPS);
		return 0;
	case USSE2_LOWP_DST_BANK_VAL_O:
		t->o[num % SGXEMU_USSE_OUTPUTS] = v;
		t->dirty |= sgxemu_task_dirty_o(num % SGXEMU_USSE_OUTPUTS);
		return 0;
	case USSE2_LOWP_DST_BANK_VAL_PA:
		t->pa[num % USSE2_LOWP_TEMPS] = v;
		t->dirty |= sgxemu_task_dirty_pa(num % USSE2_LOWP_TEMPS);
		return 0;
	case USSE2_LOWP_DST_BANK_VAL_SA:
		if (!sgxemu_sa_write_dropped(e, t))
			e->sa[t->core][num % USSE2_LOWP_TEMPS] = v;
		return 0;
	}
	return fail(e, "%s: destination bank %u is not modeled", cls, bank);
}

static int lowp_read_src0(struct sgxemu *e, struct sgxemu_task *t, const char *cls,
			  uint32_t raw, uint32_t *v)
{
	unsigned int num = FIELD_GET(USSE2_LOWP_OPERAND_NUM_MASK, raw);

	if (num & USSE2_LOWP_OPERAND_C10_FLAG)
		return fail(e, "%s: C10 operands are not modeled", cls);
	if (raw & USSE2_LOWP_SRC0_BANK_FLAG) {
		*v = t->pa[num % USSE2_LOWP_TEMPS];
		return 0;
	}
	*v = t->r[num % USSE2_LOWP_TEMPS];
	return 0;
}

/* false when the predicate (pred2) does not hold */
static bool lowp_pred_ok(const struct sgxemu_task *t, unsigned int pred)
{
	switch (pred) {
	case 0:
		return true;
	case 1:
		return t->p[0];
	case 2:
		return t->p[1];
	case 3:
		return !t->p[0];
	}
	return false;
}

/*
 * U8 multiply a*b/255. The docs give the formula and 0x80*0x40 -> 0x20 but no rounding:
 * model: round to nearest, which agrees with truncation wherever the docs' examples reach
 * (an open question for a tablet probe of our own program).
 */
static int lowp_mul(struct sgxemu *e, const char *cls, unsigned int a, unsigned int b,
		    unsigned int *out)
{
	(void)e;
	(void)cls;
	*out = (a * b + USSE2_LOWP_MUL_ROUND_HALF) / USSE2_LOWP_MUL_DIVISOR;
	return 0;
}

static int lowp_combine(struct sgxemu *e, const char *cls, unsigned int op,
			unsigned int a, unsigned int b, unsigned int *out)
{
	unsigned int sum;

	switch (op) {
	case USSE2_LOWP_OP_VAL_ADD:
		sum = a + b;
		*out = sum > USSE2_LOWP_BYTE_MAX_VAL ? USSE2_LOWP_BYTE_MAX_VAL : sum;
		return 0;
	case USSE2_LOWP_OP_VAL_SUB:
		*out = a > b ? a - b : USSE2_LOWP_ZERO_VAL;
		return 0;
	case USSE2_LOWP_OP_VAL_MIN:
		*out = a < b ? a : b;
		return 0;
	case USSE2_LOWP_OP_VAL_MAX:
		*out = a > b ? a : b;
		return 0;
	}
	return fail(e, "%s: operation %u is not modeled", cls, op);
}

static unsigned int lowp_complement(unsigned int v)
{
	return USSE2_LOWP_BYTE_MAX_VAL - v;
}

/*
 * asat: min(s1.a, 1 - s2.a), as our driver uses it for GL's SRC_ALPHA_SATURATE (sgx_state.c),
 * whose blends pass on the tablet; the docs name the select only.
 */
static unsigned int lowp_asat(uint32_t s1, uint32_t s2)
{
	unsigned int a = lowp_alpha(s1), b = lowp_complement(lowp_alpha(s2));

	return a < b ? a : b;
}

/* the selects of sop2's color formula */
static int sop2_c_select(struct sgxemu *e, uint32_t s1, uint32_t s2,
			 unsigned int code, unsigned int lane, unsigned int *out)
{
	bool comp = code & USSE2_LOWP_SELECT_COMPLEMENT_VAL;
	unsigned int base = code & USSE2_LOWP_SELECT_BASE_MASK;
	unsigned int val;

	switch (base) {
	case USSE2_LOWP_SEL_VAL_ZERO:
		val = USSE2_LOWP_ZERO_VAL;
		break;
	case USSE2_SOP2_C_VAL_S1:
		val = lowp_byte(s1, lane);
		break;
	case USSE2_SOP2_C_VAL_S2:
		val = lowp_byte(s2, lane);
		break;
	case USSE2_SOP2_C_VAL_S1A:
		val = lowp_alpha(s1);
		break;
	case USSE2_SOP2_C_VAL_S2A:
		val = lowp_alpha(s2);
		break;
	case USSE2_SOP2_C_VAL_ASAT:
		val = lowp_asat(s1, s2);
		break;
	case USSE2_SOP2_C_VAL_K18:
		return fail(e, "sop2: the k18/k19 select is not defined in the docs");
	case USSE2_SOP2_C_VAL_X7:
		return fail(e, "sop2: the x7 select is not defined in the docs");
	default:
		return fail(e, "sop2: select code %u is not modeled", code);
	}
	*out = comp ? lowp_complement(val) : val;
	return 0;
}

/* the selects of sop2's alpha formula */
static int sop2_a_select(struct sgxemu *e, uint32_t s1, uint32_t s2,
			 unsigned int code, unsigned int *out)
{
	switch (code) {
	case 0:
		*out = USSE2_LOWP_ZERO_VAL;
		return 0;
	case USSE2_SOP2_A_VAL_S1A:
		*out = lowp_alpha(s1);
		return 0;
	case USSE2_SOP2_A_VAL_S2A:
		*out = lowp_alpha(s2);
		return 0;
	case USSE2_SOP2_A_VAL_K18:
		return fail(e, "sop2: the k18/k19 select is not defined in the docs");
	case USSE2_SOP2_A_VAL_ONE:
		*out = USSE2_LOWP_ONE_VAL;
		return 0;
	case USSE2_SOP2_A_VAL_1_S1A:
		*out = lowp_complement(lowp_alpha(s1));
		return 0;
	case USSE2_SOP2_A_VAL_1_S2A:
		*out = lowp_complement(lowp_alpha(s2));
		return 0;
	case USSE2_SOP2_A_VAL_1_K18:
		return fail(e, "sop2: the k18/k19 select is not defined in the docs");
	}
	return fail(e, "sop2: alpha select code %u is not modeled", code);
}

/* the selects of sopwm's formula (c1/c2 share one table) */
static int sopwm_c_select(struct sgxemu *e, uint32_t s1, uint32_t s2,
			  unsigned int code, unsigned int lane, unsigned int *out)
{
	bool comp = code & USSE2_LOWP_SELECT_COMPLEMENT_VAL;
	unsigned int base = code & USSE2_LOWP_SELECT_BASE_MASK;
	unsigned int val;

	switch (base) {
	case USSE2_LOWP_SEL_VAL_ZERO:
		val = USSE2_LOWP_ZERO_VAL;
		break;
	case USSE2_SOPWM_C_VAL_ASAT:
		val = lowp_asat(s1, s2);
		break;
	case USSE2_SOPWM_C_VAL_S1:
		val = lowp_byte(s1, lane);
		break;
	case USSE2_SOPWM_C_VAL_S1A:
		val = lowp_alpha(s1);
		break;
	case USSE2_SOPWM_C_VAL_X4:
		return fail(e, "sopwm: the x4 select is not defined in the docs");
	case USSE2_SOPWM_C_VAL_X5:
		return fail(e, "sopwm: the x5 select is not defined in the docs");
	case USSE2_SOPWM_C_VAL_S2:
		val = lowp_byte(s2, lane);
		break;
	case USSE2_SOPWM_C_VAL_S2A:
		val = lowp_alpha(s2);
		break;
	default:
		return fail(e, "sopwm: select code %u is not modeled", code);
	}
	*out = comp ? lowp_complement(val) : val;
	return 0;
}

/* the selects of the sop3 family's color formula */
static int sop3_c_select(struct sgxemu *e, uint32_t s0, uint32_t s1, uint32_t s2,
			 unsigned int code, unsigned int lane, unsigned int *out)
{
	bool comp = code & USSE2_LOWP_SELECT_COMPLEMENT_VAL;
	unsigned int base = code & USSE2_LOWP_SELECT_BASE_MASK;
	unsigned int val;

	switch (base) {
	case USSE2_LOWP_SEL_VAL_ZERO:
		val = USSE2_LOWP_ZERO_VAL;
		break;
	case USSE2_SOP3_C_VAL_ASAT:
		val = lowp_asat(s1, s2);
		break;
	case USSE2_SOP3_C_VAL_S1:
		val = lowp_byte(s1, lane);
		break;
	case USSE2_SOP3_C_VAL_S1A:
		val = lowp_alpha(s1);
		break;
	case USSE2_SOP3_C_VAL_S0:
		val = lowp_byte(s0, lane);
		break;
	case USSE2_SOP3_C_VAL_S0A:
		val = lowp_alpha(s0);
		break;
	case USSE2_SOP3_C_VAL_S2:
		val = lowp_byte(s2, lane);
		break;
	case USSE2_SOP3_C_VAL_S2A:
		val = lowp_alpha(s2);
		break;
	default:
		return fail(e, "sop3: select code %u is not modeled", code);
	}
	*out = comp ? lowp_complement(val) : val;
	return 0;
}

/* sop3's `a` select */
static int sop3_a_select(struct sgxemu *e, uint32_t s0, uint32_t s1, uint32_t s2,
			 unsigned int code, unsigned int *out)
{
	unsigned int s0a = lowp_alpha(s0), s1a = lowp_alpha(s1), s2a = lowp_alpha(s2);

	switch (code) {
	case 0:
		*out = USSE2_LOWP_ZERO_VAL;
		return 0;
	case USSE2_SOP3_A_VAL_S0A:
		*out = s0a;
		return 0;
	case USSE2_SOP3_A_VAL_S1A:
		*out = s1a;
		return 0;
	case USSE2_SOP3_A_VAL_S2A:
		*out = s2a;
		return 0;
	case USSE2_SOP3_A_VAL_ONE:
		*out = USSE2_LOWP_ONE_VAL;
		return 0;
	case USSE2_SOP3_A_VAL_1_S0A:
		*out = lowp_complement(s0a);
		return 0;
	case USSE2_SOP3_A_VAL_1_S1A:
		*out = lowp_complement(s1a);
		return 0;
	case USSE2_SOP3_A_VAL_1_S2A:
		*out = lowp_complement(s2a);
		return 0;
	}
	return fail(e, "sop3: alpha select code %u is not modeled", code);
}

/* c2's alpha (ISA.md 1282: "the other alpha select is c2's alpha") */
static int sop3_c2_alpha(struct sgxemu *e, uint32_t s0, uint32_t s1, uint32_t s2,
			 unsigned int code, unsigned int *out)
{
	bool comp = code & USSE2_LOWP_SELECT_COMPLEMENT_VAL;
	unsigned int base = code & USSE2_LOWP_SELECT_BASE_MASK;
	unsigned int val;

	switch (base) {
	case USSE2_LOWP_SEL_VAL_ZERO:
		val = USSE2_LOWP_ZERO_VAL;
		break;
	case USSE2_SOP3_C_VAL_ASAT:
		val = lowp_asat(s1, s2);
		break;
	case USSE2_SOP3_C_VAL_S1:
	case USSE2_SOP3_C_VAL_S1A:
		val = lowp_alpha(s1);
		break;
	case USSE2_SOP3_C_VAL_S0:
	case USSE2_SOP3_C_VAL_S0A:
		val = lowp_alpha(s0);
		break;
	case USSE2_SOP3_C_VAL_S2:
	case USSE2_SOP3_C_VAL_S2A:
		val = lowp_alpha(s2);
		break;
	default:
		return fail(e, "sop3: c2 alpha select code %u is not modeled", code);
	}
	*out = comp ? lowp_complement(val) : val;
	return 0;
}

/* fpma's selects (sgx2.xml #ima8-c0/c1/c2/a0) */
static int ima8_c0_select(struct sgxemu *e, uint32_t s0, uint32_t s1,
			  unsigned int code, unsigned int lane, unsigned int *out)
{
	switch (code) {
	case 0:
		*out = lowp_byte(s0, lane);
		return 0;
	case 1:
		*out = lowp_byte(s1, lane);
		return 0;
	case 2:
		*out = lowp_alpha(s0);
		return 0;
	case 3:
		*out = lowp_alpha(s1);
		return 0;
	case 4:
		*out = lowp_complement(lowp_byte(s0, lane));
		return 0;
	case 5:
		*out = lowp_complement(lowp_byte(s1, lane));
		return 0;
	case 6:
		*out = lowp_complement(lowp_alpha(s0));
		return 0;
	case 7:
		*out = lowp_complement(lowp_alpha(s1));
		return 0;
	}
	return fail(e, "fpma: c0 select code %u is not modeled", code);
}

static int ima8_c1_select(struct sgxemu *e, uint32_t s1, unsigned int code,
			  unsigned int lane, unsigned int *out)
{
	switch (code) {
	case 0:
		*out = lowp_byte(s1, lane);
		return 0;
	case 1:
		*out = lowp_alpha(s1);
		return 0;
	case 2:
		*out = lowp_complement(lowp_byte(s1, lane));
		return 0;
	case 3:
		*out = lowp_complement(lowp_alpha(s1));
		return 0;
	}
	return fail(e, "fpma: c1 select code %u is not modeled", code);
}

static int ima8_c2_select(struct sgxemu *e, uint32_t s2, unsigned int code,
			  unsigned int lane, unsigned int *out)
{
	switch (code) {
	case 0:
		*out = lowp_byte(s2, lane);
		return 0;
	case 1:
		*out = lowp_alpha(s2);
		return 0;
	case 2:
		*out = lowp_complement(lowp_byte(s2, lane));
		return 0;
	case 3:
		*out = lowp_complement(lowp_alpha(s2));
		return 0;
	}
	return fail(e, "fpma: c2 select code %u is not modeled", code);
}

static int ima8_a0_select(struct sgxemu *e, uint32_t s0, uint32_t s1,
			  unsigned int code, unsigned int *out)
{
	switch (code) {
	case 0:
		*out = lowp_alpha(s0);
		return 0;
	case 1:
		*out = lowp_alpha(s1);
		return 0;
	case 2:
		*out = lowp_complement(lowp_alpha(s0));
		return 0;
	case 3:
		*out = lowp_complement(lowp_alpha(s1));
		return 0;
	}
	return fail(e, "fpma: a0 select code %u is not modeled", code);
}

static int exec_sop2(struct sgxemu *e, struct sgxemu_task *t, uint32_t lo, uint32_t hi)
{
	unsigned int pred = FIELD_GET(USSE2_INT_PRED2_MASK, hi);
	unsigned int c1 = FIELD_GET(USSE2_SOP2_C1SEL_MASK, hi) |
			  ((hi & USSE2_SOP2_C1C_FLAG) ? USSE2_SOP2_C_COMPLEMENT_VAL : 0);
	unsigned int c2 = FIELD_GET(USSE2_SOP2_C2SEL_MASK, hi) |
			  ((hi & USSE2_SOP2_C2C_FLAG) ? USSE2_SOP2_C_COMPLEMENT_VAL : 0);
	unsigned int a1 = FIELD_GET(USSE2_SOP2_A1SEL_MASK, hi) |
			  ((hi & USSE2_SOP2_A1C_FLAG) ? USSE2_SOP2_A_COMPLEMENT_VAL : 0);
	unsigned int a2 = FIELD_GET(USSE2_SOP2_A2SEL_MASK, hi) |
			  ((hi & USSE2_SOP2_A2C_FLAG) ? USSE2_SOP2_A_COMPLEMENT_VAL : 0);
	unsigned int cop = FIELD_GET(USSE2_SOP2_COP_MASK, lo);
	unsigned int aop = FIELD_GET(USSE2_SOP2_AOP_MASK, lo);
	unsigned int rpt = FIELD_GET(USSE2_SOP2_RPT_MASK, hi);
	uint32_t s1 = 0, s2 = 0, d, out = 0;
	bool cs1c = lo & USSE2_SOP2_CS1C_FLAG;
	bool as1c = lo & USSE2_SOP2_AS1C_FLAG;

	if (!lowp_pred_ok(t, pred))
		return SGXEMU_LOWP_RAN;
	if (rpt)
		return fail(e, "sop2: repeat is not modeled");
	if (lo & USSE2_SOP2_ANEG_FLAG)
		return fail(e, "sop2: aneg (negating the U8 alpha result) is not defined in the docs");
	d = lowp_dst_field(lo, hi);
	if (lowp_read(e, t, "sop2", "src1", lowp_src1_field(lo, hi), &s1) ||
	    lowp_read(e, t, "sop2", "src2", lowp_src2_field(lo, hi), &s2))
		return SGXEMU_LOWP_FAILED;
	if (cs1c) {
		for (unsigned int i = 0; i < USSE2_LOWP_ALPHA_LANE; i++)
			s1 = lowp_bytes_set(s1, i, lowp_complement(lowp_byte(s1, i)));
	}
	if (as1c)
		s1 = lowp_bytes_set(s1, USSE2_LOWP_ALPHA_LANE,
				    lowp_complement(lowp_alpha(s1)));
	for (unsigned int i = 0; i < USSE2_LOWP_ALPHA_LANE; i++) {
		unsigned int cv1 = 0, cv2 = 0, left = 0, right = 0, val = 0;

		if (sop2_c_select(e, s1, s2, c1, i, &cv1) ||
		    sop2_c_select(e, s1, s2, c2, i, &cv2) ||
		    lowp_mul(e, "sop2", lowp_byte(s1, i), cv1, &left) ||
		    lowp_mul(e, "sop2", lowp_byte(s2, i), cv2, &right) ||
		    lowp_combine(e, "sop2", cop, left, right, &val))
			return SGXEMU_LOWP_FAILED;
		out = lowp_bytes_set(out, i, val);
	}
	{
		unsigned int av1 = 0, av2 = 0, left = 0, right = 0, val = 0;

		if (sop2_a_select(e, s1, s2, a1, &av1) ||
		    sop2_a_select(e, s1, s2, a2, &av2) ||
		    lowp_mul(e, "sop2", lowp_alpha(s1), av1, &left) ||
		    lowp_mul(e, "sop2", lowp_alpha(s2), av2, &right) ||
		    lowp_combine(e, "sop2", aop, left, right, &val))
			return SGXEMU_LOWP_FAILED;
		out = lowp_bytes_set(out, USSE2_LOWP_ALPHA_LANE, val);
	}
	if (lowp_write(e, t, "sop2", d, out))
		return SGXEMU_LOWP_FAILED;
	return SGXEMU_LOWP_RAN;
}

static int exec_sopwm(struct sgxemu *e, struct sgxemu_task *t, uint32_t lo, uint32_t hi)
{
	unsigned int pred = FIELD_GET(USSE2_INT_PRED2_MASK, hi);
	unsigned int c1 = FIELD_GET(USSE2_SOPWM_C1SEL_MASK, hi) |
			  ((hi & USSE2_SOPWM_C1C_FLAG) ? USSE2_SOPWM_C_COMPLEMENT_VAL : 0);
	unsigned int c2 = FIELD_GET(USSE2_SOPWM_C2SEL_MASK, hi) |
			  ((hi & USSE2_SOPWM_C2C_FLAG) ? USSE2_SOPWM_C_COMPLEMENT_VAL : 0);
	unsigned int mask = FIELD_GET(USSE2_SOPWM_M012_MASK, hi) |
			    ((hi & USSE2_SOPWM_M3_FLAG) ? USSE2_SOPWM_MASK_M3_VAL : 0);
	unsigned int cop = FIELD_GET(USSE2_SOPWM_COP_MASK, hi);
	unsigned int aop = FIELD_GET(USSE2_SOPWM_AOP_MASK, hi);
	uint32_t s1 = 0, s2 = 0, d, out = 0;

	if (!lowp_pred_ok(t, pred))
		return SGXEMU_LOWP_RAN;
	d = lowp_dst_field(lo, hi);
	if (lowp_read(e, t, "sopwm", "src1", lowp_src1_field(lo, hi), &s1) ||
	    lowp_read(e, t, "sopwm", "src2", lowp_src2_field(lo, hi), &s2) ||
	    lowp_read_dst(e, t, "sopwm", d, &out))
		return SGXEMU_LOWP_FAILED;
	for (unsigned int i = 0; i < USSE2_LOWP_BYTES; i++) {
		unsigned int cv1 = 0, cv2 = 0, left = 0, right = 0, val = 0, op;

		if (!(mask & (1u << i)))
			continue;
		op = i == USSE2_LOWP_ALPHA_LANE ? aop : cop;
		if (sopwm_c_select(e, s1, s2, c1, i, &cv1) ||
		    sopwm_c_select(e, s1, s2, c2, i, &cv2) ||
		    lowp_mul(e, "sopwm", lowp_byte(s1, i), cv1, &left) ||
		    lowp_mul(e, "sopwm", lowp_byte(s2, i), cv2, &right) ||
		    lowp_combine(e, "sopwm", op, left, right, &val))
			return SGXEMU_LOWP_FAILED;
		out = lowp_bytes_set(out, i, val);
	}
	if (lowp_write(e, t, "sopwm", d, out))
		return SGXEMU_LOWP_FAILED;
	return SGXEMU_LOWP_RAN;
}

static int exec_sop3(struct sgxemu *e, struct sgxemu_task *t, uint32_t lo, uint32_t hi)
{
	unsigned int pred = FIELD_GET(USSE2_INT_PRED2_MASK, hi);
	unsigned int c1 = FIELD_GET(USSE2_SOP3_C1SEL_MASK, hi) |
			  ((hi & USSE2_SOP3_C1C_FLAG) ? USSE2_SOP3_C_COMPLEMENT_VAL : 0);
	unsigned int c2 = FIELD_GET(USSE2_SOP3_C2SEL_MASK, hi) |
			  ((hi & USSE2_SOP3_C2C_FLAG) ? USSE2_SOP3_C_COMPLEMENT_VAL : 0);
	unsigned int a = FIELD_GET(USSE2_SOP3_ASEL_MASK, hi) |
			 ((hi & USSE2_SOP3_AC_FLAG) ? USSE2_SOP3_A_COMPLEMENT_VAL : 0);
	unsigned int cop = (hi & USSE2_SOP3_COP_FLAG) ? USSE2_LOWP_OP_VAL_SUB : USSE2_LOWP_OP_VAL_ADD;
	unsigned int aop = (hi & USSE2_SOP3_AOP_FLAG) ? USSE2_LOWP_OP_VAL_SUB : USSE2_LOWP_OP_VAL_ADD;
	uint32_t s0 = 0, s1 = 0, s2 = 0, d, out = 0;

	if (!lowp_pred_ok(t, pred))
		return SGXEMU_LOWP_RAN;
	if (hi & USSE2_SOP3_AREV_FLAG)
		return fail(e, "sop3: arev (arsop) is unconfirmed in ISA.md and not modeled");
	d = lowp_dst_field(lo, hi);
	if (lowp_read_src0(e, t, "sop3", lowp_src0_field(lo, hi), &s0) ||
	    lowp_read(e, t, "sop3", "src1", lowp_src1_field(lo, hi), &s1) ||
	    lowp_read(e, t, "sop3", "src2", lowp_src2_field(lo, hi), &s2))
		return SGXEMU_LOWP_FAILED;
	for (unsigned int i = 0; i < USSE2_LOWP_ALPHA_LANE; i++) {
		unsigned int cv1 = 0, cv2 = 0, left = 0, right = 0, val = 0;

		if (sop3_c_select(e, s0, s1, s2, c1, i, &cv1) ||
		    sop3_c_select(e, s0, s1, s2, c2, i, &cv2) ||
		    lowp_mul(e, "sop3", lowp_byte(s1, i), cv1, &left) ||
		    lowp_mul(e, "sop3", lowp_byte(s2, i), cv2, &right) ||
		    lowp_combine(e, "sop3", cop, left, right, &val))
			return SGXEMU_LOWP_FAILED;
		out = lowp_bytes_set(out, i, val);
	}
	{
		unsigned int av = 0, c2a = 0, left = 0, right = 0, val = 0;

		if (sop3_a_select(e, s0, s1, s2, a, &av) ||
		    sop3_c2_alpha(e, s0, s1, s2, c2, &c2a) ||
		    lowp_mul(e, "sop3", lowp_alpha(s1), av, &left) ||
		    lowp_mul(e, "sop3", lowp_alpha(s2), c2a, &right) ||
		    lowp_combine(e, "sop3", aop, left, right, &val))
			return SGXEMU_LOWP_FAILED;
		out = lowp_bytes_set(out, USSE2_LOWP_ALPHA_LANE, val);
	}
	if (lowp_write(e, t, "sop3", d, out))
		return SGXEMU_LOWP_FAILED;
	return SGXEMU_LOWP_RAN;
}

static int exec_fpma(struct sgxemu *e, struct sgxemu_task *t, uint32_t lo, uint32_t hi)
{
	unsigned int pred = FIELD_GET(USSE2_INT_PRED2_MASK, hi);
	unsigned int c0 = FIELD_GET(USSE2_FPMA_C0SEL_MASK, hi) |
			  ((hi & USSE2_FPMA_C0C_FLAG) ? USSE2_FPMA_C0_COMPLEMENT_VAL : 0);
	unsigned int c1 = ((hi & USSE2_FPMA_C1SEL_FLAG) ? 1 : 0) |
			  ((hi & USSE2_FPMA_C1C_FLAG) ? USSE2_FPMA_C1_COMPLEMENT_VAL : 0);
	unsigned int c2 = ((hi & USSE2_FPMA_C2SEL_FLAG) ? 1 : 0) |
			  ((hi & USSE2_FPMA_C2C_FLAG) ? USSE2_FPMA_C2_COMPLEMENT_VAL : 0);
	unsigned int a0 = ((hi & USSE2_FPMA_A0SEL_FLAG) ? 1 : 0) |
			  ((hi & USSE2_FPMA_A0C_FLAG) ? USSE2_FPMA_A0_COMPLEMENT_VAL : 0);
	unsigned int rpt = FIELD_GET(USSE2_FPMA_RPT_MASK, hi);
	uint32_t s0 = 0, s1 = 0, s2 = 0, d, out = 0;

	if (!lowp_pred_ok(t, pred))
		return SGXEMU_LOWP_RAN;
	if (hi & USSE2_FPMA_SAT_FLAG)
		return fail(e, "fpma: sat (h11) is a guessed field and is not modeled");
	if (hi & USSE2_FPMA_S0NEG_FLAG)
		return fail(e, "fpma: the U8 src0 negate (h3) is not defined in the docs");
	if (rpt)
		return fail(e, "fpma: repeat is not modeled");
	d = lowp_dst_field(lo, hi);
	if (lowp_read_src0(e, t, "fpma", lowp_src0_field(lo, hi), &s0) ||
	    lowp_read(e, t, "fpma", "src1", lowp_src1_field(lo, hi), &s1) ||
	    lowp_read(e, t, "fpma", "src2", lowp_src2_field(lo, hi), &s2))
		return SGXEMU_LOWP_FAILED;
	for (unsigned int i = 0; i < USSE2_LOWP_ALPHA_LANE; i++) {
		unsigned int v0 = 0, v1 = 0, v2 = 0, prod = 0, val = 0;

		if (ima8_c0_select(e, s0, s1, c0, i, &v0) ||
		    ima8_c1_select(e, s1, c1, i, &v1) ||
		    ima8_c2_select(e, s2, c2, i, &v2) ||
		    lowp_mul(e, "fpma", v0, v1, &prod) ||
		    lowp_combine(e, "fpma", USSE2_LOWP_OP_VAL_ADD, prod, v2, &val))
			return SGXEMU_LOWP_FAILED;
		out = lowp_bytes_set(out, i, val);
	}
	{
		unsigned int v0 = 0, v1 = 0, v2 = 0, prod = 0, val = 0;

		if (ima8_a0_select(e, s0, s1, a0, &v0))
			return SGXEMU_LOWP_FAILED;
		v1 = lowp_alpha(s1);
		v2 = lowp_alpha(s2);
		if (hi & USSE2_FPMA_A1C_FLAG)
			v1 = lowp_complement(v1);
		if (hi & USSE2_FPMA_A2C_FLAG)
			v2 = lowp_complement(v2);
		if (lowp_mul(e, "fpma", v0, v1, &prod) ||
		    lowp_combine(e, "fpma", USSE2_LOWP_OP_VAL_ADD, prod, v2, &val))
			return SGXEMU_LOWP_FAILED;
		out = lowp_bytes_set(out, USSE2_LOWP_ALPHA_LANE, val);
	}
	if (lowp_write(e, t, "fpma", d, out))
		return SGXEMU_LOWP_FAILED;
	return SGXEMU_LOWP_RAN;
}

static int lowp_exec(struct sgxemu *e, struct sgxemu_task *t, uint64_t w)
{
	uint32_t lo = (uint32_t)w;
	uint32_t hi = (uint32_t)(w >> USSE2_LOWP_WORD_LOW_BITS);
	enum lowp_kind k = classify(lo, hi);

	switch (k) {
	case LK_NONE:
		return SGXEMU_LOWP_NOT_MINE;
	case LK_SOP2:
		return exec_sop2(e, t, lo, hi);
	case LK_SOPWM:
		return exec_sopwm(e, t, lo, hi);
	case LK_SOP3:
		return exec_sop3(e, t, lo, hi);
	case LK_SOP3L:
		if (!lowp_pred_ok(t, FIELD_GET(USSE2_INT_PRED2_MASK, hi)))
			return SGXEMU_LOWP_RAN;
		return fail(e, "sop3l: the alrp alpha operation is not defined in the docs");
	case LK_LRP1:
		if (!lowp_pred_ok(t, FIELD_GET(USSE2_INT_PRED2_MASK, hi)))
			return SGXEMU_LOWP_RAN;
		return fail(e, "lrp1: the lrp color formula is a guess in ISA.md");
	case LK_SOP3X:
		if (!lowp_pred_ok(t, FIELD_GET(USSE2_INT_PRED2_MASK, hi)))
			return SGXEMU_LOWP_RAN;
		return fail(e, "sop3x: never seen, its operation is not defined in the docs");
	case LK_DOT3:
	case LK_DOT4:
	case LK_DOT3S:
	case LK_DOT4S:
		if (!lowp_pred_ok(t, FIELD_GET(USSE2_INT_PRED2_MASK, hi)))
			return SGXEMU_LOWP_RAN;
		return fail(e, "lowp dot: execution is not defined in the docs (class 0x03's fdp dot is another class)");
	case LK_FPMA:
		return exec_fpma(e, t, lo, hi);
	}
	return SGXEMU_LOWP_NOT_MINE;
}

/*
 * model: h18 ends the task, as it does for the bitwise class (usse2.c): our driver's
 * blending pixel programs end on their sop2 or sopwm, with other code after them.
 */
int sgxemu_usse2_lowp_exec(struct sgxemu *e, struct sgxemu_task *t, uint64_t w)
{
	int r = lowp_exec(e, t, w);

	if (r == SGXEMU_LOWP_RAN && ((uint32_t)(w >> USSE2_LOWP_WORD_LOW_BITS) & USSE2_INT_END_FLAG))
		return SGXEMU_LOWP_ENDED;
	return r;
}

/* ---- for the code cache (usse2_jit.c) ------------------------------------- */

/* pred2's values in pred3's numbering (usse2_jit.c's): always, p0, p1, !p0 */
#define USSE2_LOWP_PRED3_ALWAYS		0
#define USSE2_LOWP_PRED3_P0		1
#define USSE2_LOWP_PRED3_P1		2
#define USSE2_LOWP_PRED3_NOT_P0		5

static struct sgxemu_usse_opnd describe_src(uint32_t raw)
{
	static const uint8_t bank[] = {
		[USSE2_LOWP_SRC_BANK_VAL_R] = SGXEMU_USSE_BANK_R,
		[USSE2_LOWP_SRC_BANK_VAL_O] = SGXEMU_USSE_BANK_O,
		[USSE2_LOWP_SRC_BANK_VAL_PA] = SGXEMU_USSE_BANK_PA,
		[USSE2_LOWP_SRC_BANK_VAL_SA] = SGXEMU_USSE_BANK_SA,
	};
	unsigned int num = FIELD_GET(USSE2_LOWP_OPERAND_NUM_MASK, raw);
	struct sgxemu_usse_opnd o = { SGXEMU_USSE_BANK_OTHER, num };

	if (!(raw & USSE2_LOWP_SRC_EXT_FLAG) && !(num & USSE2_LOWP_OPERAND_C10_FLAG))
		o.bank = bank[FIELD_GET(USSE2_LOWP_SRC_BANK_MASK, raw)];
	return o;
}

static struct sgxemu_usse_opnd describe_dst(uint32_t raw)
{
	unsigned int num = FIELD_GET(USSE2_LOWP_OPERAND_NUM_MASK, raw);
	struct sgxemu_usse_opnd o = { SGXEMU_USSE_BANK_OTHER, num };

	if (num & USSE2_LOWP_OPERAND_C10_FLAG)
		return o;
	switch (FIELD_GET(USSE2_LOWP_DST_BANK_MASK, raw)) {
	case USSE2_LOWP_DST_BANK_VAL_R:
		o.bank = SGXEMU_USSE_BANK_R;
		break;
	case USSE2_LOWP_DST_BANK_VAL_O:
		o.bank = SGXEMU_USSE_BANK_O;
		break;
	case USSE2_LOWP_DST_BANK_VAL_PA:
		o.bank = SGXEMU_USSE_BANK_PA;
		break;
	case USSE2_LOWP_DST_BANK_VAL_SA:
		o.bank = SGXEMU_USSE_BANK_SA;
		break;
	}
	return o;
}

static uint8_t describe_op(unsigned int op)
{
	switch (op) {
	case USSE2_LOWP_OP_VAL_ADD: return SGXEMU_LOWP_OP_ADD;
	case USSE2_LOWP_OP_VAL_SUB: return SGXEMU_LOWP_OP_SUB;
	case USSE2_LOWP_OP_VAL_MIN: return SGXEMU_LOWP_OP_MIN;
	case USSE2_LOWP_OP_VAL_MAX: return SGXEMU_LOWP_OP_MAX;
	}
	return SGXEMU_LOWP_OP_BAD;
}

/* a color select code as sop2_c_select() (@sopwm false) or sopwm_c_select() reads it */
static struct sgxemu_lowp_sel_form describe_c_sel(unsigned int code, bool sopwm)
{
	static const uint8_t sop2[] = {
		[USSE2_LOWP_SEL_VAL_ZERO] = SGXEMU_LOWP_SEL_ZERO,
		[USSE2_SOP2_C_VAL_S1] = SGXEMU_LOWP_SEL_S1,
		[USSE2_SOP2_C_VAL_S2] = SGXEMU_LOWP_SEL_S2,
		[USSE2_SOP2_C_VAL_S1A] = SGXEMU_LOWP_SEL_S1A,
		[USSE2_SOP2_C_VAL_S2A] = SGXEMU_LOWP_SEL_S2A,
		[USSE2_SOP2_C_VAL_ASAT] = SGXEMU_LOWP_SEL_ASAT,
		[USSE2_SOP2_C_VAL_K18] = SGXEMU_LOWP_SEL_BAD,
		[USSE2_SOP2_C_VAL_X7] = SGXEMU_LOWP_SEL_BAD,
	};
	static const uint8_t wm[] = {
		[USSE2_LOWP_SEL_VAL_ZERO] = SGXEMU_LOWP_SEL_ZERO,
		[USSE2_SOPWM_C_VAL_ASAT] = SGXEMU_LOWP_SEL_ASAT,
		[USSE2_SOPWM_C_VAL_S1] = SGXEMU_LOWP_SEL_S1,
		[USSE2_SOPWM_C_VAL_S1A] = SGXEMU_LOWP_SEL_S1A,
		[USSE2_SOPWM_C_VAL_X4] = SGXEMU_LOWP_SEL_BAD,
		[USSE2_SOPWM_C_VAL_X5] = SGXEMU_LOWP_SEL_BAD,
		[USSE2_SOPWM_C_VAL_S2] = SGXEMU_LOWP_SEL_S2,
		[USSE2_SOPWM_C_VAL_S2A] = SGXEMU_LOWP_SEL_S2A,
	};
	unsigned int base = code & USSE2_LOWP_SELECT_BASE_MASK;

	return (struct sgxemu_lowp_sel_form){ sopwm ? wm[base] : sop2[base],
					       (code & USSE2_LOWP_SELECT_COMPLEMENT_VAL) != 0 };
}

/* an alpha select code as sop2_a_select() reads it */
static struct sgxemu_lowp_sel_form describe_a_sel(unsigned int code)
{
	switch (code) {
	case 0:
		return (struct sgxemu_lowp_sel_form){ SGXEMU_LOWP_SEL_ZERO, false };
	case USSE2_SOP2_A_VAL_S1A:
		return (struct sgxemu_lowp_sel_form){ SGXEMU_LOWP_SEL_S1A, false };
	case USSE2_SOP2_A_VAL_S2A:
		return (struct sgxemu_lowp_sel_form){ SGXEMU_LOWP_SEL_S2A, false };
	case USSE2_SOP2_A_VAL_ONE:
		return (struct sgxemu_lowp_sel_form){ SGXEMU_LOWP_SEL_ONE, false };
	case USSE2_SOP2_A_VAL_1_S1A:
		return (struct sgxemu_lowp_sel_form){ SGXEMU_LOWP_SEL_S1A, true };
	case USSE2_SOP2_A_VAL_1_S2A:
		return (struct sgxemu_lowp_sel_form){ SGXEMU_LOWP_SEL_S2A, true };
	}
	return (struct sgxemu_lowp_sel_form){ SGXEMU_LOWP_SEL_BAD, false };
}

bool sgxemu_usse2_lowp_describe(uint64_t w, struct sgxemu_lowp_form *f)
{
	static const uint8_t pred3[] = { USSE2_LOWP_PRED3_ALWAYS, USSE2_LOWP_PRED3_P0,
					 USSE2_LOWP_PRED3_P1, USSE2_LOWP_PRED3_NOT_P0 };
	uint32_t lo = (uint32_t)w;
	uint32_t hi = (uint32_t)(w >> USSE2_LOWP_WORD_LOW_BITS);
	enum lowp_kind k = classify(lo, hi);

	if (k != LK_SOP2 && k != LK_SOPWM)
		return false;
	memset(f, 0, sizeof(*f));
	f->pred = pred3[FIELD_GET(USSE2_INT_PRED2_MASK, hi)];
	f->end = hi & USSE2_INT_END_FLAG;
	f->d = describe_dst(lowp_dst_field(lo, hi));
	f->s1 = describe_src(lowp_src1_field(lo, hi));
	f->s2 = describe_src(lowp_src2_field(lo, hi));
	if (k == LK_SOPWM) {
		f->kind = SGXEMU_LOWP_FORM_SOPWM;
		f->c1 = describe_c_sel(FIELD_GET(USSE2_SOPWM_C1SEL_MASK, hi) |
				       ((hi & USSE2_SOPWM_C1C_FLAG) ? USSE2_SOPWM_C_COMPLEMENT_VAL : 0),
				       true);
		f->c2 = describe_c_sel(FIELD_GET(USSE2_SOPWM_C2SEL_MASK, hi) |
				       ((hi & USSE2_SOPWM_C2C_FLAG) ? USSE2_SOPWM_C_COMPLEMENT_VAL : 0),
				       true);
		f->mask = FIELD_GET(USSE2_SOPWM_M012_MASK, hi) |
			  ((hi & USSE2_SOPWM_M3_FLAG) ? USSE2_SOPWM_MASK_M3_VAL : 0);
		f->cop = describe_op(FIELD_GET(USSE2_SOPWM_COP_MASK, hi));
		f->aop = describe_op(FIELD_GET(USSE2_SOPWM_AOP_MASK, hi));
		return true;
	}
	f->kind = SGXEMU_LOWP_FORM_SOP2;
	f->c1 = describe_c_sel(FIELD_GET(USSE2_SOP2_C1SEL_MASK, hi) |
			       ((hi & USSE2_SOP2_C1C_FLAG) ? USSE2_SOP2_C_COMPLEMENT_VAL : 0), false);
	f->c2 = describe_c_sel(FIELD_GET(USSE2_SOP2_C2SEL_MASK, hi) |
			       ((hi & USSE2_SOP2_C2C_FLAG) ? USSE2_SOP2_C_COMPLEMENT_VAL : 0), false);
	f->a1 = describe_a_sel(FIELD_GET(USSE2_SOP2_A1SEL_MASK, hi) |
			       ((hi & USSE2_SOP2_A1C_FLAG) ? USSE2_SOP2_A_COMPLEMENT_VAL : 0));
	f->a2 = describe_a_sel(FIELD_GET(USSE2_SOP2_A2SEL_MASK, hi) |
			       ((hi & USSE2_SOP2_A2C_FLAG) ? USSE2_SOP2_A_COMPLEMENT_VAL : 0));
	f->cop = describe_op(FIELD_GET(USSE2_SOP2_COP_MASK, lo));
	f->aop = describe_op(FIELD_GET(USSE2_SOP2_AOP_MASK, lo));
	f->cs1c = lo & USSE2_SOP2_CS1C_FLAG;
	f->as1c = lo & USSE2_SOP2_AS1C_FLAG;
	f->unmodeled = FIELD_GET(USSE2_SOP2_RPT_MASK, hi) || (lo & USSE2_SOP2_ANEG_FLAG);
	return true;
}
