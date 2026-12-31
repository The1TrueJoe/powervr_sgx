// SPDX-License-Identifier: MIT
/* Copyright © 2026 Andrew Haines */

/*
 * The USSE2's float, vector, pack and sample classes (sgx2.xml): fma (0x00),
 * the two-source ops (0x01), the dot products and the other class 0x03 forms
 * (0x03), sel (0x05), the scalar functions (0x06), the vector move (0x07),
 * pck/vmov/movi (0x08) and smp (0x1c).
 *
 * Encodings are mesa/src/sgx/isa/sgx2.xml's. What each does is
 * tools/usc/usse_sim.py's, with the hardware facts of
 * docs/porting/cores/usse2-isa.md; where the
 * simulator and the page disagree, the simulator's reading is used and noted
 * below.
 *
 * sgxemu_usse2_float_format() prints the forms in sgx2-disasm's words (the
 * same text templates, custom fields and tidy pass), so the decoder can be
 * checked against it over a whole program (make check-dis).
 *
 * Model notes (tools/usc/usse_sim.py is the reference):
 *  - none of these classes has a repeat field in sgx2.xml;
 *  - fma's abs modifiers follow the page (the simulator's pair_lane keeps the
 *    closing bar and stops); fma's h13 is ignored as the simulator ignores it;
 *  - fscalar's frsq/flog2/fexp2 write masks 0 and 3 follow the page (the
 *    simulator's scalar_math parses only .x/.y); frcp follows its branch,
 *    lane by lane; fexp2 overflows to +inf where Python's math.pow raises;
 *  - pck's conversion format is read from h9-11; the usual 6 (not printed by
 *    the disassembler) is the U8 form, as the simulator's default "0" makes
 *    it;
 *  - sel, class 0x07's move, vmov to a register, the c03 widths and fop7
 *    decode and format, and fail cleanly in _exec; fdsx/fdsy run in a pixel
 *    task's quad only;
 *  - an internal register read before a write returns the zeroed lane (the
 *    struct has no valid mask), and the o bank wraps at SGXEMU_USSE_OUTPUTS
 *    as usse2.c's does (the simulator has 128 o registers).
 */
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "pixel.h"

/* ---- the word and its class --------------------------------------------- */

#define USSE2_CLASS_MASK		GENMASK(31, 27)	/* h27-31 of the high word */
#define   USSE2_CLASS_VAL_FMA		0x00
#define   USSE2_CLASS_VAL_FALU		0x01
#define   USSE2_CLASS_VAL_FDP		0x03
#define   USSE2_CLASS_VAL_SEL		0x05
#define   USSE2_CLASS_VAL_FSCALAR	0x06
#define   USSE2_CLASS_VAL_MOVE07	0x07
#define   USSE2_CLASS_VAL_MOVE		0x08
#define   USSE2_CLASS_VAL_SMP		0x1c

/* ---- the register-pair operands shared by fma, falu, fdp and fscalar ---- */

/* pair number n names registers 2n and 2n+1; the text names the first */
#define USSE2_PAIR_REGS_PER_PAIR	2
#define USSE2_PAIR_ADDEND_NUM_MASK	GENMASK(5, 0)	/* l0-5 */
#define USSE2_PAIR_SRCB_NUM_MASK	GENMASK(11, 6)	/* l6-11 */
#define USSE2_PAIR_SRCA_NUM_MASK	GENMASK(17, 12)	/* l12-17, fma */
#define USSE2_PAIR_DST_NUM_MASK		GENMASK(27, 22)	/* l22-27 */
#define USSE2_PAIR_ADDEND_BANK_MASK	GENMASK(29, 28)	/* l28-29 */
#define USSE2_PAIR_SRCB_BANK_MASK	GENMASK(31, 30)	/* l30-31 */
#define USSE2_PAIR_DST_BANK_MASK	GENMASK(1, 0)	/* h0-1 */
#define   USSE2_PAIR_BANK_VAL_R		0
#define   USSE2_PAIR_BANK_VAL_O		1
#define   USSE2_PAIR_BANK_VAL_PA	2
/*
 * Bank 3 in a pair-numbered slot reads sa at the slot's register number: b3_N (the text's
 * register N, pair N / 2) reads saN and saN+1, as docs/porting/cores/usse2-isa.md has
 * it ("Bank 3 in the pair classes") and usse_sim's USSE_SIM_B3_AS_SA does. Evidence (2026-12-23): the A31 passes 79 of the 81 dEQP-GLES2
 * shaders.constants cases, whose programs read their constants as b3_N (fadd r0, pa0,
 * b3_2 and the like). The model passes the same 79 this way, and only 50 with b3_N as
 * sa(N / 2). A bank-3 destination has not been seen, and is still refused.
 */
#define   USSE2_PAIR_BANK_VAL_B3	3
/* fma's srca has a 1-bit bank (h2): 0 r, 1 pa */
#define USSE2_PAIR_SRCA_BANK_SHIFT	2		/* h2 */
#define USSE2_PAIR_SRCA_BANK_FLAG	BIT(USSE2_PAIR_SRCA_BANK_SHIFT)

/* the lane-select code (l18/h21 etc): lane select | vec flag << 1 */
#define USSE2_PLANE_VAL_X		0	/* .x: lane 0, broadcast */
#define USSE2_PLANE_VAL_Y		1	/* .y: lane 1, broadcast */
#define USSE2_PLANE_VAL_XY		2	/* both lanes, vector */
#define USSE2_PLANE_VAL_VY		3	/* vector with lane select set */
/* the write-mask code (h7-8, or l0-1 in fscalar) */
#define USSE2_WMASK_VAL_NONE		0	/* ._ */
#define USSE2_WMASK_VAL_X		1	/* .x */
#define USSE2_WMASK_VAL_Y		2	/* .y */
#define USSE2_WMASK_VAL_XY		3	/* both lanes, no suffix */

/* units and small counts shared by the classes */
#define USSE2_WORD_LOW_BITS		32	/* bits in the low word */
#define USSE2_PAIR_LANES		2	/* registers in a pair */
#define USSE2_PAIR_LANE1_REG		1	/* the pair's second register */
#define USSE2_LANES_PER_PAIR		2	/* lanes in a pair */
#define USSE2_MOVE_LANES		4	/* lanes in a vec4 move/pack */
#define USSE2_LANE_VAL_X		0
#define USSE2_LANE_VAL_Y		1
#define USSE2_LANE_VAL_Z		2
#define USSE2_LANE_VAL_W		3
#define USSE2_U8_BITS			8
#define USSE2_U8_MASK			0xffu
#define USSE2_U8_MAX_VAL		255
#define USSE2_U8_DIVISOR		255.0
#define USSE2_U8_ROUND			0.5
#define USSE2_F16_BITS			16
#define USSE2_F16_MASK			0xffffu

/* ---- 0x00 fma ------------------------------------------------------------ */

#define USSE2_FMA_SRCA_LANE_SEL_SHIFT	18		/* l18: SELA */
#define USSE2_FMA_SRCA_LANE_SEL_FLAG	BIT(USSE2_FMA_SRCA_LANE_SEL_SHIFT)
#define USSE2_FMA_L19_20_MASK		GENMASK(20, 19)
#define USSE2_FMA_L19_20_VAL_USUAL	0
#define USSE2_FMA_SRCB_LANE_SEL_SHIFT	21		/* l21: SELB */
#define USSE2_FMA_SRCB_LANE_SEL_FLAG	BIT(USSE2_FMA_SRCB_LANE_SEL_SHIFT)
#define USSE2_FMA_NEGADD_SHIFT		3		/* h3 */
#define USSE2_FMA_NEGADD_FLAG		BIT(USSE2_FMA_NEGADD_SHIFT)
#define USSE2_FMA_ABSADD_SHIFT		4		/* h4 */
#define USSE2_FMA_ABSADD_FLAG		BIT(USSE2_FMA_ABSADD_SHIFT)
#define USSE2_FMA_NEGPROD_SHIFT		5		/* h5 */
#define USSE2_FMA_NEGPROD_FLAG		BIT(USSE2_FMA_NEGPROD_SHIFT)
#define USSE2_FMA_ABSB_SHIFT		6		/* h6 */
#define USSE2_FMA_ABSB_FLAG		BIT(USSE2_FMA_ABSB_SHIFT)
#define USSE2_FMA_WMASK_MASK		GENMASK(8, 7)	/* h7-8 */
#define USSE2_FMA_H9_11_MASK		GENMASK(11, 9)
#define USSE2_FMA_H9_11_VAL_USUAL	0
#define USSE2_FMA_VECB_SHIFT		12		/* h12 */
#define USSE2_FMA_VECB_FLAG		BIT(USSE2_FMA_VECB_SHIFT)
#define USSE2_FMA_H13_SHIFT		13		/* h13 */
#define USSE2_FMA_H13_FLAG		BIT(USSE2_FMA_H13_SHIFT)
#define USSE2_FMA_H14_SHIFT		14		/* h14 */
#define USSE2_FMA_H14_FLAG		BIT(USSE2_FMA_H14_SHIFT)
#define USSE2_FMA_H14_VAL_USUAL		0
#define USSE2_FMA_VECADD_SHIFT		15		/* h15 */
#define USSE2_FMA_VECADD_FLAG		BIT(USSE2_FMA_VECADD_SHIFT)
#define USSE2_FMA_H16_17_MASK		GENMASK(17, 16)
#define USSE2_FMA_H16_17_VAL_USUAL	0
#define USSE2_FMA_ABSA_SHIFT		18		/* h18 */
#define USSE2_FMA_ABSA_FLAG		BIT(USSE2_FMA_ABSA_SHIFT)
#define USSE2_FMA_H19_20_MASK		GENMASK(20, 19)
#define USSE2_FMA_H19_20_VAL_USUAL	0
#define USSE2_FMA_VECA_SHIFT		21		/* h21 */
#define USSE2_FMA_VECA_FLAG		BIT(USSE2_FMA_VECA_SHIFT)
#define USSE2_FMA_H22_SHIFT		22		/* h22 */
#define USSE2_FMA_H22_FLAG		BIT(USSE2_FMA_H22_SHIFT)
#define USSE2_FMA_H22_VAL_USUAL		0
#define USSE2_FMA_H23_SHIFT		23		/* h23 */
#define USSE2_FMA_H23_FLAG		BIT(USSE2_FMA_H23_SHIFT)
#define USSE2_FMA_H23_VAL_USUAL		1
#define USSE2_FMA_H24_26_MASK		GENMASK(26, 24)
#define USSE2_FMA_H24_26_VAL_USUAL	0

/* ---- 0x01 falu: fmul fadd fsub ffrc fdsx fdsy fmin fmax fop7 ------------ */

#define USSE2_FALU_OP_MASK		GENMASK(14, 12)	/* l12-14 */
#define   USSE2_FALU_OP_VAL_MUL		0
#define   USSE2_FALU_OP_VAL_ADD		1
#define   USSE2_FALU_OP_VAL_FRC		2
#define   USSE2_FALU_OP_VAL_DSX		3
#define   USSE2_FALU_OP_VAL_DSY		4
#define   USSE2_FALU_OP_VAL_MIN		5
#define   USSE2_FALU_OP_VAL_MAX		6
#define   USSE2_FALU_OP_VAL_OP7		7
#define USSE2_FALU_L15_17_MASK		GENMASK(17, 15)
#define USSE2_FALU_L15_17_VAL_USUAL	0
#define USSE2_FALU_LANE1B_SHIFT		18		/* l18: srcb vec flag */
#define USSE2_FALU_LANE1B_FLAG		BIT(USSE2_FALU_LANE1B_SHIFT)
#define USSE2_FALU_L19_21_MASK		GENMASK(21, 19)
#define USSE2_FALU_L19_21_VAL_USUAL	0
#define USSE2_FALU_L19_21_L19_SHIFT	0	/* l19 in the l19-21 field */
#define USSE2_FALU_L19_21_L19_FLAG	BIT(USSE2_FALU_L19_21_L19_SHIFT)
#define USSE2_FALU_L19_21_L20_SHIFT	1	/* l20: the refused third bit */
#define USSE2_FALU_L19_21_L20_FLAG	BIT(USSE2_FALU_L19_21_L20_SHIFT)
#define USSE2_FALU_L19_21_L21_SHIFT	2	/* l21 */
#define USSE2_FALU_L19_21_L21_FLAG	BIT(USSE2_FALU_L19_21_L21_SHIFT)
#define USSE2_FALU_SEL_BIT0_SHIFT	0	/* a lane-select code's bit 0 */
#define USSE2_FALU_SEL_BIT0_FLAG	BIT(USSE2_FALU_SEL_BIT0_SHIFT)
#define USSE2_FALU_SEL_BIT1_SHIFT	1	/* a lane-select code's bit 1 */
#define USSE2_FALU_SEL_BIT1_FLAG	BIT(USSE2_FALU_SEL_BIT1_SHIFT)
#define USSE2_FALU_H2_SHIFT		2		/* h2 */
#define USSE2_FALU_H2_FLAG		BIT(USSE2_FALU_H2_SHIFT)
#define USSE2_FALU_H2_VAL_USUAL		1
#define USSE2_FALU_H3_SHIFT		3		/* h3 */
#define USSE2_FALU_H3_FLAG		BIT(USSE2_FALU_H3_SHIFT)
#define USSE2_FALU_H3_VAL_USUAL		0
#define USSE2_FALU_H4_SHIFT		4		/* h4: addend abs */
#define USSE2_FALU_H4_FLAG		BIT(USSE2_FALU_H4_SHIFT)
#define USSE2_FALU_H4_VAL_USUAL		0
#define USSE2_FALU_NEGB_SHIFT		5		/* h5: negate b / fsub */
#define USSE2_FALU_NEGB_FLAG		BIT(USSE2_FALU_NEGB_SHIFT)
#define USSE2_FALU_H6_SHIFT		6		/* h6: srcb abs */
#define USSE2_FALU_H6_FLAG		BIT(USSE2_FALU_H6_SHIFT)
#define USSE2_FALU_H6_VAL_USUAL		0
#define USSE2_FALU_H7_8_MASK		GENMASK(8, 7)	/* h7-8: write mask */
#define USSE2_FALU_H7_8_VAL_USUAL	3
#define USSE2_FALU_H9_11_MASK		GENMASK(11, 9)	/* four-lane codes 3, 7 */
#define USSE2_FALU_H9_11_VAL_USUAL	0
#define USSE2_FALU_H9_11_VAL_FOUR_A	3
#define USSE2_FALU_H9_11_VAL_FOUR_B	7
#define USSE2_FALU_H12_SHIFT		12		/* h12: scalar addend lane */
#define USSE2_FALU_H12_FLAG		BIT(USSE2_FALU_H12_SHIFT)
#define USSE2_FALU_H12_VAL_USUAL	0
#define USSE2_FALU_H13_SHIFT		13		/* h13 */
#define USSE2_FALU_H13_FLAG		BIT(USSE2_FALU_H13_SHIFT)
#define USSE2_FALU_H13_VAL_USUAL	0
#define USSE2_FALU_H14_SHIFT		14		/* h14: 0 = scalar addend */
#define USSE2_FALU_H14_FLAG		BIT(USSE2_FALU_H14_SHIFT)
#define USSE2_FALU_H14_VAL_USUAL	1
#define USSE2_FALU_H15_SHIFT		15		/* h15 */
#define USSE2_FALU_H15_FLAG		BIT(USSE2_FALU_H15_SHIFT)
#define USSE2_FALU_H15_VAL_USUAL	0
#define USSE2_FALU_H16_17_MASK		GENMASK(17, 16)
#define USSE2_FALU_H16_17_VAL_USUAL	0
#define USSE2_FALU_H18_SHIFT		18		/* h18: srcb lane 3 select */
#define USSE2_FALU_H18_FLAG		BIT(USSE2_FALU_H18_SHIFT)
#define USSE2_FALU_H18_VAL_USUAL	1
#define USSE2_FALU_H19_20_MASK		GENMASK(20, 19)
#define USSE2_FALU_H19_20_VAL_USUAL	0
#define USSE2_FALU_H21_SHIFT		21		/* h21: srcb lane 3 select */
#define USSE2_FALU_H21_FLAG		BIT(USSE2_FALU_H21_SHIFT)
#define USSE2_FALU_H21_VAL_USUAL	1
#define USSE2_FALU_H22_SHIFT		22		/* h22 */
#define USSE2_FALU_H22_FLAG		BIT(USSE2_FALU_H22_SHIFT)
#define USSE2_FALU_H22_VAL_USUAL	0
#define USSE2_FALU_H23_SHIFT		23		/* h23 */
#define USSE2_FALU_H23_FLAG		BIT(USSE2_FALU_H23_SHIFT)
#define USSE2_FALU_H23_VAL_USUAL	1
#define USSE2_FALU_H24_26_MASK		GENMASK(26, 24)
#define USSE2_FALU_H24_26_VAL_USUAL	0
#define USSE2_FALU_LANE_SEL_MAX		3	/* two bits of lane select */
#define USSE2_FALU_ADDEND_CODE_BROADCASTS 4	/* codes 0-3 broadcast a lane */

/* ---- 0x03 fdp / c03 / fmad4 / fmul4 / fadd4 ----------------------------- */

#define USSE2_FDP_A_NUM_MASK		GENMASK(5, 0)	/* l0-5 */
#define USSE2_FDP_A_BANK_MASK		GENMASK(31, 30)	/* l30-31 */
#define USSE2_FDP_S0_MASK		GENMASK(8, 6)	/* l6-8 */
#define USSE2_FDP_S1_MASK		GENMASK(11, 9)	/* l9-11 */
#define USSE2_FDP_S2_MASK		GENMASK(14, 12)	/* l12-14 */
#define USSE2_FDP_S3_MASK		GENMASK(17, 15)	/* l15-17 */
#define USSE2_FDP_SEL_VAL_X		0
#define USSE2_FDP_SEL_VAL_Y		1
#define USSE2_FDP_SEL_VAL_Z		2
#define USSE2_FDP_SEL_VAL_W		3
#define USSE2_FDP_SEL_VAL_ZERO		4	/* the product reads 0 */
#define USSE2_FDP_SEL_VAL_MAX		7
#define USSE2_FDP_LANES			4
#define USSE2_FDP_LANES3		3
#define USSE2_FDP_BORDER_MASK		GENMASK(21, 18)	/* l18-21 */
#define USSE2_FDP_BORDER_COUNT		16
#define USSE2_FDP_BI_SHIFT		28		/* l28: B i0/i1 */
#define USSE2_FDP_BI_FLAG		BIT(USSE2_FDP_BI_SHIFT)
#define USSE2_FDP_C03_L29_SHIFT		29		/* l29 */
#define USSE2_FDP_C03_L29_FLAG		BIT(USSE2_FDP_C03_L29_SHIFT)
#define USSE2_FDP_C03_L29_VAL_USUAL	0
#define USSE2_FDP_C03_H2_4_MASK		GENMASK(4, 2)	/* h2-4 */
#define USSE2_FDP_C03_H2_4_VAL_USUAL	0
#define USSE2_FDP_ABSA_SHIFT		5		/* h5 */
#define USSE2_FDP_ABSA_FLAG		BIT(USSE2_FDP_ABSA_SHIFT)
#define USSE2_FDP_NEG_SHIFT		6		/* h6: sum negated */
#define USSE2_FDP_NEG_FLAG		BIT(USSE2_FDP_NEG_SHIFT)
#define USSE2_FDP_WMASK_MASK		GENMASK(8, 7)	/* h7-8 */
#define USSE2_FDP_C03_H9_10_MASK	GENMASK(10, 9)	/* h9-10 */
#define USSE2_FDP_C03_H9_10_VAL_USUAL	0
#define USSE2_FDP_C03_H9_10_VAL_FOUR	3	/* fmad4 four-lane form */
#define USSE2_FDP_C03_H11_SHIFT		11		/* h11 */
#define USSE2_FDP_C03_H11_FLAG		BIT(USSE2_FDP_C03_H11_SHIFT)
#define USSE2_FDP_C03_H11_VAL_USUAL	0
#define USSE2_FDP_C03_H12_13_MASK	GENMASK(13, 12)
#define USSE2_FDP_C03_H12_13_VAL_USUAL	0
#define USSE2_FDP_ABSB_SHIFT		14		/* h14 */
#define USSE2_FDP_ABSB_FLAG		BIT(USSE2_FDP_ABSB_SHIFT)
#define USSE2_FDP_C03_H15_SHIFT		15		/* h15 */
#define USSE2_FDP_C03_H15_FLAG		BIT(USSE2_FDP_C03_H15_SHIFT)
#define USSE2_FDP_C03_H15_VAL_USUAL	1
#define USSE2_FDP_C03_H16_SHIFT		16		/* h16 */
#define USSE2_FDP_C03_H16_FLAG		BIT(USSE2_FDP_C03_H16_SHIFT)
#define USSE2_FDP_C03_H16_VAL_USUAL	1
#define USSE2_FDP_C03_H17_19_MASK	GENMASK(19, 17)
#define USSE2_FDP_C03_H17_19_VAL_USUAL	0
#define USSE2_FDP_WIDTH_MASK		GENMASK(22, 20)	/* h20-22 */
#define   USSE2_FDP_WIDTH_VAL_DP3	0
#define   USSE2_FDP_WIDTH_VAL_DP4	1
#define   USSE2_FDP_WIDTH_VAL_ADD	2	/* fadd4: dst = A + C */
#define   USSE2_FDP_WIDTH_VAL_FMAD	3	/* fmad4: dst = A * B + C */
#define   USSE2_FDP_WIDTH_VAL_FMAD_FORM	3	/* low two width bits of fmad4 */
#define   USSE2_FDP_WIDTH_VAL_C03	4	/* the other c03 widths */
#define   USSE2_FDP_WIDTH_VAL_C03B	5
#define   USSE2_FDP_WIDTH_VAL_MUL	6	/* fmul4: dst = A * B */
#define   USSE2_FDP_WIDTH_VAL_FMAD7	7	/* fmad4 with C code bit 4 */
#define USSE2_FDP_WIDTH_LOW_MASK	GENMASK(1, 0)
#define USSE2_FDP_WIDTH_C4_SHIFT	2	/* width bit 2 is C's code bit 4 */
#define USSE2_FDP_C03_H23_SHIFT		23		/* h23 */
#define USSE2_FDP_C03_H23_FLAG		BIT(USSE2_FDP_C03_H23_SHIFT)
#define USSE2_FDP_C03_H23_VAL_USUAL	1
#define USSE2_FDP_C03_H24_26_MASK	GENMASK(26, 24)
#define USSE2_FDP_C03_H24_26_VAL_USUAL	0
/* fmad4/fmul4/fadd4 source codes */
#define USSE2_FDP_FMAD_A_CODE_HIGH_SHIFT 3	/* sel[1] holds the high bits */
#define USSE2_FDP_FMAD_B_CODE_BIT4_SHIFT 4
#define USSE2_FDP_FMAD_B_REG_HIGH_SHIFT	1	/* l29 is B's register bit 1 */
#define USSE2_FDP_FMAD_B_REG_HIGH_FLAG	BIT(USSE2_FDP_FMAD_B_REG_HIGH_SHIFT)
#define USSE2_FDP_FMAD_C_CODE_S2_BIT2_SHIFT 2 /* S2's bit 2 is code bit 0 */
#define USSE2_FDP_FMAD_C_CODE_S2_BIT2_FLAG BIT(USSE2_FDP_FMAD_C_CODE_S2_BIT2_SHIFT)
#define USSE2_FDP_FMAD_C_CODE_S3_SHIFT	1	/* S3 is code bits 1-3 */
#define USSE2_FDP_FMAD_C_REG_MASK	GENMASK(1, 0)
#define USSE2_FDP_FMAD_H2_BIT4_SHIFT	0	/* h2: B code bit 4 */
#define USSE2_FDP_FMAD_H2_BIT4_FLAG	BIT(USSE2_FDP_FMAD_H2_BIT4_SHIFT)
#define USSE2_FDP_FMAD_H3_C_ABS_SHIFT	1	/* h3: C abs */
#define USSE2_FDP_FMAD_H3_C_ABS_FLAG	BIT(USSE2_FDP_FMAD_H3_C_ABS_SHIFT)
#define USSE2_FDP_FMAD_H4_C_NEG_SHIFT	2	/* h4: C negated */
#define USSE2_FDP_FMAD_H4_C_NEG_FLAG	BIT(USSE2_FDP_FMAD_H4_C_NEG_SHIFT)
#define USSE2_FDP_FMAD_WIDTH_C4_SHIFT	2	/* width bit 2 is C's code bit 4 */
#define USSE2_FDP_FMAD_WIDTH_C4_FLAG	BIT(USSE2_FDP_FMAD_WIDTH_C4_SHIFT)
#define USSE2_FDP_LANE_MASK_ZW_SHIFT	2	/* h9-10 are the z,w mask bits */
#define USSE2_FDP_LANE_MASK_ZW_MASK	GENMASK(3, 2)
/* the fmad4/fmul4/fadd4 five-bit pattern codes that the hardware ran */
#define USSE2_FMAD_CODE_VAL_P0		0
#define USSE2_FMAD_CODE_VAL_P1		1
#define USSE2_FMAD_CODE_VAL_P2		2
#define USSE2_FMAD_CODE_VAL_P3		3
#define USSE2_FMAD_CODE_VAL_P4		4
#define USSE2_FMAD_CODE_VAL_P5		5
#define USSE2_FMAD_CODE_VAL_P9		9
#define USSE2_FMAD_CODE_VAL_P10		10
#define USSE2_FMAD_CODE_VAL_P11		11
#define USSE2_FMAD_CODE_VAL_P14		14
#define USSE2_FMAD_CODE_VAL_P16		16
#define USSE2_FMAD_CODE_VAL_P17		17
#define USSE2_FMAD_CODE_VAL_P18		18
#define USSE2_FMAD_CODE_VAL_P20		20
#define USSE2_FMAD_CODE_VAL_P21		21
#define USSE2_FMAD_CODE_VAL_P24		24
#define USSE2_FMAD_CODE_VAL_P27		27
#define USSE2_FMAD_CODE_VAL_P29		29

/* ---- 0x06 fscalar: frcp frsq flog2 fexp2 --------------------------------- */

#define USSE2_FSCALAR_WMASK_MASK	GENMASK(1, 0)	/* l0-1 */
#define USSE2_FSCALAR_L2_6_MASK		GENMASK(6, 2)
#define USSE2_FSCALAR_L2_6_VAL_USUAL	0
#define USSE2_FSCALAR_SRC_NUM_MASK	GENMASK(12, 7)	/* l7-12 */
#define USSE2_FSCALAR_L13_20_MASK	GENMASK(20, 13)
#define USSE2_FSCALAR_L13_20_VAL_USUAL	0
#define USSE2_FSCALAR_DST_NUM_MASK	GENMASK(26, 21)	/* l21-26 */
#define USSE2_FSCALAR_L27_29_MASK	GENMASK(29, 27)
#define USSE2_FSCALAR_L27_29_VAL_USUAL	0
#define USSE2_FSCALAR_SRC_BANK_MASK	GENMASK(31, 30)	/* l30-31 */
#define USSE2_FSCALAR_DST_BANK_MASK	GENMASK(1, 0)	/* h0-1 */
#define USSE2_FSCALAR_H2_SHIFT		2
#define USSE2_FSCALAR_H2_FLAG		BIT(USSE2_FSCALAR_H2_SHIFT)
#define USSE2_FSCALAR_H2_VAL_USUAL	0
#define USSE2_FSCALAR_SRC_LANE_SHIFT	3		/* h3: 1 = lane 1 */
#define USSE2_FSCALAR_SRC_LANE_FLAG	BIT(USSE2_FSCALAR_SRC_LANE_SHIFT)
#define USSE2_FSCALAR_H4_8_MASK		GENMASK(8, 4)
#define USSE2_FSCALAR_H4_8_VAL_USUAL	0
#define USSE2_FSCALAR_OP_MASK		GENMASK(10, 9)	/* h9-10 */
#define   USSE2_FSCALAR_OP_VAL_RCP	0
#define   USSE2_FSCALAR_OP_VAL_RSQ	1
#define   USSE2_FSCALAR_OP_VAL_LOG2	2
#define   USSE2_FSCALAR_OP_VAL_EXP2	3
#define USSE2_FSCALAR_H11_22_MASK	GENMASK(22, 11)
#define USSE2_FSCALAR_H11_22_VAL_USUAL	0
#define USSE2_FSCALAR_H23_SHIFT		23
#define USSE2_FSCALAR_H23_FLAG		BIT(USSE2_FSCALAR_H23_SHIFT)
#define USSE2_FSCALAR_H23_VAL_USUAL	1
#define USSE2_FSCALAR_H24_26_MASK	GENMASK(26, 24)
#define USSE2_FSCALAR_H24_26_VAL_USUAL	0

/* ---- 0x05 sel ------------------------------------------------------------ */

#define USSE2_SEL_L0_20_MASK		GENMASK(20, 0)
#define USSE2_SEL_L0_20_VAL_USUAL	0x141b85
#define USSE2_SEL_REG_MASK		GENMASK(27, 21)	/* l21-27 */
#define USSE2_SEL_L28_31_MASK		GENMASK(31, 28)
#define USSE2_SEL_L28_31_VAL_USUAL	0xd
#define USSE2_SEL_H0_3_MASK		GENMASK(3, 0)
#define USSE2_SEL_H0_3_VAL_USUAL	0
#define USSE2_SEL_H4_SHIFT		4
#define USSE2_SEL_H4_FLAG		BIT(USSE2_SEL_H4_SHIFT)
#define USSE2_SEL_H4_VAL_USUAL		1
#define USSE2_SEL_H5_7_MASK		GENMASK(7, 5)
#define USSE2_SEL_H5_7_VAL_USUAL	0
#define USSE2_SEL_H8_SHIFT		8
#define USSE2_SEL_H8_FLAG		BIT(USSE2_SEL_H8_SHIFT)
#define USSE2_SEL_H8_VAL_USUAL		0
#define USSE2_SEL_H9_11_MASK		GENMASK(11, 9)
#define USSE2_SEL_H9_11_VAL_USUAL	0
#define USSE2_SEL_H12_15_MASK		GENMASK(15, 12)
#define USSE2_SEL_H12_15_VAL_USUAL	0
#define USSE2_SEL_H16_17_MASK		GENMASK(17, 16)
#define USSE2_SEL_H16_17_VAL_USUAL	0
#define USSE2_SEL_H18_SHIFT		18
#define USSE2_SEL_H18_FLAG		BIT(USSE2_SEL_H18_SHIFT)
#define USSE2_SEL_H18_VAL_USUAL		1
#define USSE2_SEL_H19_26_MASK		GENMASK(26, 19)
#define USSE2_SEL_H19_26_VAL_USUAL	0x18

/* ---- 0x07 the vector move ------------------------------------------------ */

#define USSE2_MOVE07_SEL_LO_SHIFT	6		/* l6: select bit 0 */
#define USSE2_MOVE07_SEL_LO_FLAG	BIT(USSE2_MOVE07_SEL_LO_SHIFT)
#define USSE2_MOVE07_SEL_HI_SHIFT	3		/* h3: select bit 1 */
#define USSE2_MOVE07_SEL_HI_FLAG	BIT(USSE2_MOVE07_SEL_HI_SHIFT)
#define   USSE2_MOVE07_SEL_VAL_X	0
#define   USSE2_MOVE07_SEL_VAL_Y	1
#define   USSE2_MOVE07_SEL_VAL_Z	2
#define   USSE2_MOVE07_SEL_VAL_W	3
#define USSE2_MOVE07_SLOT_MASK		GENMASK(21, 19)	/* l19-21 */
/*
 * The class 0x07 word the hardware has run (round 5, C 2026-12-26 on the S4 and the A31,
 * in an EDM task), its output slot (l19-21) taken out: the gl_Position = a word
 * (usse2-isa.md, class 0x07) copies pa0-pa3 to the slot's four outputs, o(4 slot) up
 * (slots 0 and 1 run), reading pa as it stands (pa cleared before it gave zeros). Every
 * other 0x07 word is still not modeled.
 */
#define USSE2_MOVE07_LO_RAW_VEC4_COPY	0x83000000	/* the gl_Position = a move */
#define USSE2_MOVE07_HI_RAW_VEC4_COPY	0x38801521
#define USSE2_MOVE07_SLOT_OUTPUTS	4	/* the outputs one slot holds */
#define USSE2_MOVE07_COPY_FIRST_PA	0	/* the copy's first source, pa0 */
#define USSE2_MOVE07_L0_5_MASK		GENMASK(5, 0)
#define USSE2_MOVE07_L0_5_VAL_USUAL	0
#define USSE2_MOVE07_L7_8_MASK		GENMASK(8, 7)
#define USSE2_MOVE07_L7_8_VAL_USUAL	0
#define USSE2_MOVE07_L9_11_MASK		GENMASK(11, 9)
#define USSE2_MOVE07_L9_11_VAL_USUAL	0
#define USSE2_MOVE07_L12_17_MASK	GENMASK(17, 12)
#define USSE2_MOVE07_L12_17_VAL_USUAL	0
#define USSE2_MOVE07_L18_SHIFT		18
#define USSE2_MOVE07_L18_FLAG		BIT(USSE2_MOVE07_L18_SHIFT)
#define USSE2_MOVE07_L18_VAL_USUAL	0
#define USSE2_MOVE07_L22_23_MASK	GENMASK(23, 22)
#define USSE2_MOVE07_L22_23_VAL_USUAL	0
#define USSE2_MOVE07_L24_25_MASK	GENMASK(25, 24)
#define USSE2_MOVE07_L24_25_VAL_USUAL	3
#define USSE2_MOVE07_L26_29_MASK	GENMASK(29, 26)
#define USSE2_MOVE07_L26_29_VAL_USUAL	0
#define USSE2_MOVE07_L30_31_MASK	GENMASK(31, 30)
#define USSE2_MOVE07_L30_31_VAL_USUAL	2
#define USSE2_MOVE07_H0_2_MASK		GENMASK(2, 0)
#define USSE2_MOVE07_H0_2_VAL_USUAL	1
#define USSE2_MOVE07_H4_SHIFT		4
#define USSE2_MOVE07_H4_FLAG		BIT(USSE2_MOVE07_H4_SHIFT)
#define USSE2_MOVE07_H4_VAL_USUAL	0
#define USSE2_MOVE07_H5_SHIFT		5
#define USSE2_MOVE07_H5_FLAG		BIT(USSE2_MOVE07_H5_SHIFT)
#define USSE2_MOVE07_H5_VAL_USUAL	1
#define USSE2_MOVE07_H6_7_MASK		GENMASK(7, 6)
#define USSE2_MOVE07_H6_7_VAL_USUAL	0
#define USSE2_MOVE07_H8_SHIFT		8
#define USSE2_MOVE07_H8_FLAG		BIT(USSE2_MOVE07_H8_SHIFT)
#define USSE2_MOVE07_H8_VAL_USUAL	1
#define USSE2_MOVE07_H9_SHIFT		9
#define USSE2_MOVE07_H9_FLAG		BIT(USSE2_MOVE07_H9_SHIFT)
#define USSE2_MOVE07_H9_VAL_USUAL	0
#define USSE2_MOVE07_H10_SHIFT		10
#define USSE2_MOVE07_H10_FLAG		BIT(USSE2_MOVE07_H10_SHIFT)
#define USSE2_MOVE07_H10_VAL_USUAL	1
#define USSE2_MOVE07_H11_SHIFT		11
#define USSE2_MOVE07_H11_FLAG		BIT(USSE2_MOVE07_H11_SHIFT)
#define USSE2_MOVE07_H11_VAL_USUAL	0
#define USSE2_MOVE07_H12_13_MASK	GENMASK(13, 12)
#define USSE2_MOVE07_H12_13_VAL_USUAL	1
#define USSE2_MOVE07_H14_22_MASK	GENMASK(22, 14)
#define USSE2_MOVE07_H14_22_VAL_USUAL	0
#define USSE2_MOVE07_H23_SHIFT		23
#define USSE2_MOVE07_H23_FLAG		BIT(USSE2_MOVE07_H23_SHIFT)
#define USSE2_MOVE07_H23_VAL_USUAL	1
#define USSE2_MOVE07_H24_26_MASK	GENMASK(26, 24)
#define USSE2_MOVE07_H24_26_VAL_USUAL	0

/* ---- 0x08 pck, vmov, movi ------------------------------------------------ */

/* the destination is a single register: l21-27 with bank h0-1 */
#define USSE2_MOVE_DST_NUM_MASK		GENMASK(27, 21)
#define USSE2_MOVE_DST_BANK_MASK	GENMASK(1, 0)	/* h0-1 */
#define   USSE2_MOVE_DST_BANK_VAL_R	0
#define   USSE2_MOVE_DST_BANK_VAL_O	1
#define   USSE2_MOVE_DST_BANK_VAL_PA	2
#define   USSE2_MOVE_DST_BANK_VAL_B3	3
/* the two pair sources: x,y in l8-13 / l30-31, z,w in l1-6 / l28-29 */
#define USSE2_MOVE_SXY_NUM_MASK		GENMASK(13, 8)
#define USSE2_MOVE_SXY_BANK_MASK	GENMASK(31, 30)
#define USSE2_MOVE_SZW_NUM_MASK		GENMASK(6, 1)
#define USSE2_MOVE_SZW_BANK_MASK	GENMASK(29, 28)
/* the four 2-bit lane selects: SW0 is l0 (low) and l7 (high) */
#define USSE2_MOVE_SEL0_LO_SHIFT		0
#define USSE2_MOVE_SEL0_LO_FLAG		BIT(USSE2_MOVE_SEL0_LO_SHIFT)
#define USSE2_MOVE_SEL0_HI_SHIFT		7
#define USSE2_MOVE_SEL0_HI_FLAG		BIT(USSE2_MOVE_SEL0_HI_SHIFT)
#define USSE2_MOVE_SEL1_MASK		GENMASK(17, 16)
#define USSE2_MOVE_SEL2_MASK		GENMASK(15, 14)
#define USSE2_MOVE_SEL3_MASK		GENMASK(20, 19)
#define   USSE2_MOVE_SEL_VAL_X		0
#define   USSE2_MOVE_SEL_VAL_Y		1
#define   USSE2_MOVE_SEL_VAL_Z		2
#define   USSE2_MOVE_SEL_VAL_W		3
/* the write mask h2-5: bit k writes lane k */
#define USSE2_MOVE_MASK_MASK		GENMASK(5, 2)	/* h2-5 */
#define   USSE2_MOVE_MASK_VAL_XYZW	0xf
#define USSE2_MOVE_H6_SHIFT		6
#define USSE2_MOVE_H6_FLAG		BIT(USSE2_MOVE_H6_SHIFT)
#define USSE2_MOVE_H6_VAL_USUAL		0
#define USSE2_MOVE_H9_11_MASK		GENMASK(11, 9)
#define USSE2_MOVE_H9_11_VAL_USUAL	6
#define USSE2_MOVE_H9_11_VAL_U8		0	/* conversion move: U8 bytes */
#define USSE2_MOVE_H9_11_VAL_F16	5	/* conversion move: F16 halves */
#define USSE2_MOVE_H12_15_MASK		GENMASK(15, 12)
#define USSE2_MOVE_H12_15_VAL_USUAL	0
#define USSE2_MOVE_H16_SHIFT		16
#define USSE2_MOVE_H16_FLAG		BIT(USSE2_MOVE_H16_SHIFT)
#define USSE2_MOVE_H16_VAL_USUAL	0
#define USSE2_MOVE_H17_21_MASK		GENMASK(21, 17)
#define USSE2_MOVE_H17_21_VAL_USUAL	0
#define USSE2_MOVE_FLOAT_SHIFT		22		/* h22: vmov/movi */
#define USSE2_MOVE_FLOAT_FLAG		BIT(USSE2_MOVE_FLOAT_SHIFT)
#define USSE2_MOVE_H23_SHIFT		23
#define USSE2_MOVE_H23_FLAG		BIT(USSE2_MOVE_H23_SHIFT)
#define USSE2_MOVE_H23_VAL_USUAL	1
#define USSE2_MOVE_H24_26_MASK		GENMASK(26, 24)
#define USSE2_MOVE_H24_26_VAL_USUAL	0
#define USSE2_MOVE_PCK_L18_SHIFT		18
#define USSE2_MOVE_PCK_L18_FLAG		BIT(USSE2_MOVE_PCK_L18_SHIFT)
#define USSE2_MOVE_PCK_L18_VAL_USUAL	1
#define USSE2_MOVE_PCK_H7_8_MASK	GENMASK(8, 7)
#define USSE2_MOVE_PCK_H7_8_VAL_USUAL	0
#define USSE2_MOVE_VMOV_L18_SHIFT	18
#define USSE2_MOVE_VMOV_L18_FLAG	BIT(USSE2_MOVE_VMOV_L18_SHIFT)
#define USSE2_MOVE_VMOV_L18_VAL_USUAL	0
#define USSE2_MOVE_VMOV_H7_8_MASK	GENMASK(8, 7)
#define USSE2_MOVE_VMOV_H7_8_VAL_USUAL	3
/* movi is vmov whose destination bank is r and number is 124-127 */
#define USSE2_MOVE_MOVI_DST_FIRST	124

/* ---- 0x1c smp ------------------------------------------------------------ */

#define USSE2_SMP_S2_NUM_MASK		GENMASK(6, 0)	/* l0-6: lod source */
#define USSE2_SMP_S1_NUM_MASK		GENMASK(13, 7)	/* l7-13: state */
#define USSE2_SMP_COORD_NUM_MASK	GENMASK(20, 14)	/* l14-20 */
#define USSE2_SMP_DST_NUM_MASK		GENMASK(27, 21)	/* l21-27 */
#define USSE2_SMP_S2_BANK_MASK		GENMASK(29, 28)	/* l28-29 */
#define USSE2_SMP_S1_BANK_MASK		GENMASK(31, 30)	/* l30-31 */
#define USSE2_SMP_DRC_SHIFT		0		/* h0 */
#define USSE2_SMP_DRC_FLAG		BIT(USSE2_SMP_DRC_SHIFT)
#define USSE2_SMP_H1_SHIFT		1		/* h1 */
#define USSE2_SMP_H1_FLAG		BIT(USSE2_SMP_H1_SHIFT)
#define USSE2_SMP_H1_VAL_USUAL		0
#define USSE2_SMP_COORD_BANK0_SHIFT	2		/* h2: bank bit 0 */
#define USSE2_SMP_COORD_BANK0_FLAG	BIT(USSE2_SMP_COORD_BANK0_SHIFT)
#define USSE2_SMP_COORD_BANK_HIGH_SHIFT	1		/* h18 is bank bit 1 */
#define USSE2_SMP_COORD_BANK_HIGH_FLAG	BIT(USSE2_SMP_COORD_BANK_HIGH_SHIFT)
#define USSE2_SMP_CFMT_MASK		GENMASK(4, 3)	/* h3-4 */
#define   USSE2_SMP_CFMT_VAL_NONE	0
#define   USSE2_SMP_CFMT_VAL_F16	1
#define   USSE2_SMP_CFMT_VAL_C10	2
#define   USSE2_SMP_CFMT_VAL_3		3
#define USSE2_SMP_H5_6_MASK		GENMASK(6, 5)
#define USSE2_SMP_H5_6_VAL_USUAL	0
#define USSE2_SMP_DST_BANK_SHIFT		7		/* h7: 0 r, 1 pa */
#define USSE2_SMP_DST_BANK_FLAG		BIT(USSE2_SMP_DST_BANK_SHIFT)
#define   USSE2_SMP_DST_BANK_VAL_R	0
#define   USSE2_SMP_DST_BANK_VAL_PA	1
#define USSE2_SMP_LOD_MASK		GENMASK(9, 8)	/* h8-9 */
#define   USSE2_SMP_LOD_VAL_NONE	0
#define   USSE2_SMP_LOD_VAL_BIAS	1
#define   USSE2_SMP_LOD_VAL_LOD		2
#define   USSE2_SMP_LOD_VAL_GRAD	3
#define USSE2_SMP_DIM_MASK		GENMASK(11, 10)	/* h10-11 */
#define   USSE2_SMP_DIM_VAL_1D		0
#define   USSE2_SMP_DIM_VAL_2D		1
#define   USSE2_SMP_DIM_VAL_3D		2
#define   USSE2_SMP_DIM_VAL_3		3
#define USSE2_SMP_H12_15_MASK		GENMASK(15, 12)	/* h12-15: open */
#define USSE2_SMP_S2_EXT_SHIFT		16		/* h16 */
#define USSE2_SMP_S2_EXT_FLAG		BIT(USSE2_SMP_S2_EXT_SHIFT)
#define USSE2_SMP_S1_EXT_SHIFT		17		/* h17 */
#define USSE2_SMP_S1_EXT_FLAG		BIT(USSE2_SMP_S1_EXT_SHIFT)
#define USSE2_SMP_COORD_BANK1_SHIFT	18		/* h18: bank bit 1 */
#define USSE2_SMP_COORD_BANK1_FLAG	BIT(USSE2_SMP_COORD_BANK1_SHIFT)
#define USSE2_SMP_SRC_BANK_EXT_SHIFT	2		/* h16/h17 is bank bit 2 */
#define USSE2_SMP_SRC_BANK_EXT_FLAG	BIT(USSE2_SMP_SRC_BANK_EXT_SHIFT)
#define USSE2_SMP_H19_22_MASK		GENMASK(22, 19)
#define USSE2_SMP_H19_22_VAL_USUAL	0
#define USSE2_SMP_SKIPINV_SHIFT		23		/* h23 */
#define USSE2_SMP_SKIPINV_FLAG		BIT(USSE2_SMP_SKIPINV_SHIFT)
#define USSE2_SMP_PRED_MASK		GENMASK(26, 24)	/* h24-26: pred3 */
#define   USSE2_SMP_PRED_VAL_NONE	0
#define   USSE2_SMP_PRED_VAL_P0		1
#define   USSE2_SMP_PRED_VAL_P1		2
#define   USSE2_SMP_PRED_VAL_P2		3
#define   USSE2_SMP_PRED_VAL_P3		4
#define   USSE2_SMP_PRED_VAL_NOT_P0	5
#define   USSE2_SMP_PRED_VAL_NOT_P1	6
#define   USSE2_SMP_PRED_VAL_PN		7
/* smp's operand banks: #src0 has 0 r, 1 pa, 2 o, 3 sa; #src has 8 codes */
#define USSE2_SMP_SRC0_BANK_VAL_R	0
#define USSE2_SMP_SRC0_BANK_VAL_PA	1
#define USSE2_SMP_SRC0_BANK_VAL_O	2
#define USSE2_SMP_SRC0_BANK_VAL_SA	3
#define USSE2_SMP_SRC_BANK_VAL_R	0
#define USSE2_SMP_SRC_BANK_VAL_O	1
#define USSE2_SMP_SRC_BANK_VAL_PA	2
#define USSE2_SMP_SRC_BANK_VAL_SA	3
#define USSE2_SMP_SRC_BANK_VAL_IX	4
#define USSE2_SMP_SRC_BANK_VAL_C	5
#define USSE2_SMP_SRC_BANK_VAL_IMM	6
#define USSE2_SMP_SRC_BANK_VAL_I	7
#define USSE2_SMP_SRC0_IREG_FIRST	124	/* fields 124-127 are i0-i3 */
#define USSE2_SMP_COORD_WORDS_MAX	3
#define USSE2_SMP_CUBE_F32_WORDS	3	/* x, y, z */
#define USSE2_SMP_CUBE_F16_WORDS	2	/* x and y halves, then z's */
#define USSE2_SMP_IX_OFF_MASK		GENMASK(3, 0)
#define USSE2_SMP_IX_K_SHIFT		4
#define USSE2_SMP_IX_K_FLAG		BIT(USSE2_SMP_IX_K_SHIFT)
#define USSE2_SMP_IX_IB_MASK		GENMASK(6, 5)
#define USSE2_SMP_C_G_VAL		64	/* c bank: >= 64 is g<n - 64> */
/* the unused lod-source pattern (lod 0): S2N 0, S2B 2, S2E 1 */
#define USSE2_SMP_UNUSED_S2_NUM_VAL	0
#define USSE2_SMP_UNUSED_S2_BANK_VAL	2
#define USSE2_SMP_UNUSED_S2_EXT_VAL	1
/* bit ranges of the three LOD 0 asserts, in the 64-bit word (l0-31, h0-31) */
#define USSE2_SMP_WORD_S2_NUM_SHIFT	0
#define USSE2_SMP_WORD_S2_NUM_HI	6
#define USSE2_SMP_WORD_S2_BANK_SHIFT	28
#define USSE2_SMP_WORD_S2_BANK_HI	29
#define USSE2_SMP_WORD_S2_EXT_SHIFT	48
#define USSE2_SMP_WORD_S2_EXT_HI	48

/* ---- text tables --------------------------------------------------------- */

static const char *const pair_bank_text[] = { "r", "o", "pa", "b3_" };
static const char *const psrc0_bank_text[] = { "r", "pa" };
static const char *const src_bank_text[] = {
	"r", "o", "pa", "sa", "ix", "c", "#", "i",
};
static const char *const src0_bank_text[] = { "r", "pa", "o", "sa" };
static const char *const ibank_text[] = { "r", "o", "pa", "sa" };
static const char *const plane_text[] = { ".x", ".y", "", ".vy" };
static const char *const wmask_text[] = { "._", ".x", ".y", "" };
static const char *const pred_text[] = {
	"", "(p0) ", "(p1) ", "(p2) ", "(p3) ", "(!p0) ", "(!p1) ", "(pn) ",
};
static const char *const smp_dim_text[] = { ".1d", ".2d", ".3d", ".dim3" };
static const char *const smp_cfmt_text[] = { "", ".f16", ".c10", ".cfmt3" };
static const char *const smp_lod_text[] = { "", ".bias", ".lod", ".grad" };
static const char *const move07_sel_text[] = { "", ".y", ".z", ".w" };
static const char *const dsel_text[] = { "x", "y", "z", "w", "0", "5", "6", "7" };
static const char *const border_text[] = {
	"xxxx", "yyyy", "zzzz", "wwww", "xyzw", "yzww", "xyzz", "xxyz",
	"xyxy", "xywz", "zxyw", "zwzw", "yzxz", "xxyy", "xzww", "xyzx",
};
static const char *const mask4_text[] = {
	"._", ".x", ".y", ".xy", ".z", ".xz", ".yz", ".xyz",
	".w", ".xw", ".yw", ".xyw", ".zw", ".xzw", ".yzw", "",
};

/* ---- output buffer and sgx2-disasm's tidy pass --------------------------- */

#define USSE2_TEXT_MAX		768

struct out {
	char b[USSE2_TEXT_MAX];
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

/* sgx2_isa_disasm.c's tidy(): tabs to spaces, trailing spaces off, and the
 * bracket items collapsed and an empty " []" dropped.
 */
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

/* an unnamed custom field: " name=value" only when it differs from its usual value */
static void item_add(struct out *o, const char *name, unsigned int v, unsigned int usual)
{
	if (v != usual)
		out_add(o, " %s=%u", name, v);
}

/* ---- the classes, for classify() ----------------------------------------- */

enum fkind {
	FK_NONE,
	FK_FMA,
	FK_FMUL,
	FK_FADD,
	FK_FSUB,
	FK_FFRC,
	FK_FDSX,
	FK_FDSY,
	FK_FMIN,
	FK_FMAX,
	FK_FOP7,
	FK_FSCALAR,
	FK_FDP3,
	FK_FDP4,
	FK_C03,
	FK_FMAD4,
	FK_FMUL4,
	FK_FADD4,
	FK_SEL,
	FK_MOVE07,
	FK_PCK,
	FK_VMOV,
	FK_MOVI,
	FK_SMP,
};

static enum fkind classify(uint32_t lo, uint32_t hi)
{
	unsigned int cls = FIELD_GET(USSE2_CLASS_MASK, hi);

	switch (cls) {
	case USSE2_CLASS_VAL_FMA:
		return FK_FMA;
	case USSE2_CLASS_VAL_FALU: {
		unsigned int op = FIELD_GET(USSE2_FALU_OP_MASK, lo);

		switch (op) {
		case USSE2_FALU_OP_VAL_MUL:
			return FK_FMUL;
		case USSE2_FALU_OP_VAL_ADD:
			return (hi & USSE2_FALU_NEGB_FLAG) ? FK_FSUB : FK_FADD;
		case USSE2_FALU_OP_VAL_FRC:
			return FK_FFRC;
		case USSE2_FALU_OP_VAL_DSX:
			return FK_FDSX;
		case USSE2_FALU_OP_VAL_DSY:
			return FK_FDSY;
		case USSE2_FALU_OP_VAL_MIN:
			return FK_FMIN;
		case USSE2_FALU_OP_VAL_MAX:
			return FK_FMAX;
		case USSE2_FALU_OP_VAL_OP7:
			return FK_FOP7;
		}
		return FK_NONE;
	}
	case USSE2_CLASS_VAL_FDP: {
		unsigned int w = FIELD_GET(USSE2_FDP_WIDTH_MASK, hi);

		if (w == USSE2_FDP_WIDTH_VAL_DP3)
			return FK_FDP3;
		if (w == USSE2_FDP_WIDTH_VAL_DP4)
			return FK_FDP4;
		if ((w & USSE2_FDP_WIDTH_LOW_MASK) == USSE2_FDP_WIDTH_VAL_FMAD_FORM)
			return FK_FMAD4;
		if (w == USSE2_FDP_WIDTH_VAL_ADD)
			return FK_FADD4;
		if (w == USSE2_FDP_WIDTH_VAL_MUL)
			return FK_FMUL4;
		return FK_C03;
	}
	case USSE2_CLASS_VAL_SEL:
		return FK_SEL;
	case USSE2_CLASS_VAL_FSCALAR:
		return FK_FSCALAR;
	case USSE2_CLASS_VAL_MOVE07:
		return FK_MOVE07;
	case USSE2_CLASS_VAL_MOVE: {
		unsigned int dn = FIELD_GET(USSE2_MOVE_DST_NUM_MASK, lo);
		unsigned int db = FIELD_GET(USSE2_MOVE_DST_BANK_MASK, hi);

		if (hi & USSE2_MOVE_FLOAT_FLAG) {
			if (db == USSE2_MOVE_DST_BANK_VAL_R && dn >= USSE2_MOVE_MOVI_DST_FIRST)
				return FK_MOVI;
			return FK_VMOV;
		}
		return FK_PCK;
	}
	case USSE2_CLASS_VAL_SMP:
		return FK_SMP;
	}
	return FK_NONE;
}

/*
 * What the time estimate (sgx544_time.c) counts a word as beside a word: a class 0x01 word
 * over four lanes of an internal register (h9_11 3 or 7, ffrc's excepted, as decode_falu()
 * reads it), a sample the program makes, or a word of the scalar unit.
 */
uint32_t sgxemu_usse2_time_flags(uint64_t w)
{
	uint32_t lo = (uint32_t)w, hi = (uint32_t)(w >> USSE2_WORD_LOW_BITS);
	unsigned int h9_11 = FIELD_GET(USSE2_FALU_H9_11_MASK, hi);

	switch (classify(lo, hi)) {
	case FK_FMUL:
	case FK_FADD:
	case FK_FSUB:
	case FK_FDSX:
	case FK_FDSY:
	case FK_FMIN:
	case FK_FMAX:
	case FK_FOP7:
		return h9_11 == USSE2_FALU_H9_11_VAL_FOUR_A || h9_11 == USSE2_FALU_H9_11_VAL_FOUR_B ?
			       SGXEMU_TIME_WORD_FOUR_LANE_FLAG : 0;
	case FK_SMP:
		return SGXEMU_TIME_WORD_SAMPLE_FLAG;
	case FK_FSCALAR:
		return SGXEMU_TIME_WORD_SCALAR_FLAG;
	default:
		return 0;
	}
}

/* ---- formatting helpers -------------------------------------------------- */

static void pair_text(struct out *o, unsigned int num, unsigned int bank,
		      const char *const *names, unsigned int banks)
{
	unsigned int reg = num * USSE2_PAIR_REGS_PER_PAIR;

	if (bank < banks)
		out_add(o, "%s%u", names[bank], reg);
	else
		out_add(o, "?%u", reg);
}

static void sdst_text(struct out *o, unsigned int num, unsigned int bank)
{
	if (bank < 4)
		out_add(o, "%s%u", pair_bank_text[bank], num);
	else
		out_add(o, "?%u", num);
}

/* #src0 (smp's coordinate): 7-bit pair number, banks 0 r, 1 pa, 2 o, 3 sa.
 * In bank r, fields 124-127 are the internal registers i0-i3 (printed r124-r127).
 */
static void src0_text(struct out *o, unsigned int num, unsigned int bank)
{
	if (bank == USSE2_SMP_SRC0_BANK_VAL_R) {
		unsigned int reg = num >= USSE2_SMP_SRC0_IREG_FIRST ? num :
				   num * USSE2_PAIR_REGS_PER_PAIR;

		out_add(o, "%s%u", src0_bank_text[bank], reg);
		return;
	}
	if (bank < 4)
		out_add(o, "%s%u", src0_bank_text[bank],
			num * USSE2_PAIR_REGS_PER_PAIR);
	else
		out_add(o, "?%u", num);
}

/* #src (smp's state and lod source): 7-bit pair number and a 3-bit bank.
 * MODE 4: every register bank counts pairs (the internal alias is not in #src).
 */
static void src_text(struct out *o, unsigned int num, unsigned int bank)
{
	switch (bank) {
	case USSE2_SMP_SRC_BANK_VAL_R:
	case USSE2_SMP_SRC_BANK_VAL_O:
	case USSE2_SMP_SRC_BANK_VAL_PA:
	case USSE2_SMP_SRC_BANK_VAL_SA:
		out_add(o, "%s%u", src_bank_text[bank],
			num * USSE2_PAIR_REGS_PER_PAIR);
		break;
	case USSE2_SMP_SRC_BANK_VAL_IX: {
		unsigned int off = num & USSE2_SMP_IX_OFF_MASK;
		unsigned int k = (num & USSE2_SMP_IX_K_FLAG) ? 1 : 0;
		unsigned int ib = FIELD_GET(USSE2_SMP_IX_IB_MASK, num);

		out_add(o, "%s[idx%u+%u]", ibank_text[ib], k + 1, off);
		break;
	}
	case USSE2_SMP_SRC_BANK_VAL_C:
		if (num >= USSE2_SMP_C_G_VAL)
			out_add(o, "g%u", num - USSE2_SMP_C_G_VAL);
		else
			out_add(o, "c%u", num);
		break;
	case USSE2_SMP_SRC_BANK_VAL_IMM:
		out_add(o, "#%u", num);
		break;
	case USSE2_SMP_SRC_BANK_VAL_I:
		out_add(o, "i%u", num);
		break;
	}
}

/* the pair suffix of a source lane code */
static const char *plane_suffix(unsigned int lane)
{
	return plane_text[lane & 3];
}

/* ---- per-class formatting ------------------------------------------------ */

static void format_fma(struct out *o, uint32_t lo, uint32_t hi)
{
	unsigned int an = FIELD_GET(USSE2_PAIR_ADDEND_NUM_MASK, lo);
	unsigned int sbn = FIELD_GET(USSE2_PAIR_SRCB_NUM_MASK, lo);
	unsigned int san = FIELD_GET(USSE2_PAIR_SRCA_NUM_MASK, lo);
	unsigned int dn = FIELD_GET(USSE2_PAIR_DST_NUM_MASK, lo);
	unsigned int ab = FIELD_GET(USSE2_PAIR_ADDEND_BANK_MASK, lo);
	unsigned int sbb = FIELD_GET(USSE2_PAIR_SRCB_BANK_MASK, lo);
	unsigned int db = FIELD_GET(USSE2_PAIR_DST_BANK_MASK, hi);
	unsigned int sab = (hi & USSE2_PAIR_SRCA_BANK_FLAG) ? 1 : 0;
	unsigned int wmask = FIELD_GET(USSE2_FMA_WMASK_MASK, hi);
	unsigned int lanea = ((lo & USSE2_FMA_SRCA_LANE_SEL_FLAG) ? 1 : 0) |
			     ((hi & USSE2_FMA_VECA_FLAG) ? 2 : 0);
	unsigned int laneb = ((lo & USSE2_FMA_SRCB_LANE_SEL_FLAG) ? 1 : 0) |
			     ((hi & USSE2_FMA_VECB_FLAG) ? 2 : 0);
	unsigned int laneadd = (hi & USSE2_FMA_VECADD_FLAG) ? 2 : 0;
	const char *bar_a = (hi & USSE2_FMA_ABSA_FLAG) ? "|" : "";
	const char *bar_b = (hi & USSE2_FMA_ABSB_FLAG) ? "|" : "";
	const char *bar_add = (hi & USSE2_FMA_ABSADD_FLAG) ? "|" : "";
	unsigned int l19_20 = FIELD_GET(USSE2_FMA_L19_20_MASK, lo);
	unsigned int h9_11 = FIELD_GET(USSE2_FMA_H9_11_MASK, hi);
	unsigned int h14 = (hi & USSE2_FMA_H14_FLAG) ? 1 : 0;
	unsigned int h16_17 = FIELD_GET(USSE2_FMA_H16_17_MASK, hi);
	unsigned int h19_20 = FIELD_GET(USSE2_FMA_H19_20_MASK, hi);
	unsigned int h22 = (hi & USSE2_FMA_H22_FLAG) ? 1 : 0;
	unsigned int h23 = (hi & USSE2_FMA_H23_FLAG) ? 1 : 0;
	unsigned int h24_26 = FIELD_GET(USSE2_FMA_H24_26_MASK, hi);

	out_add(o, "fma ");
	pair_text(o, dn, db, pair_bank_text, 4);
	out_add(o, "%s", wmask_text[wmask]);
	out_add(o, ", ");
	if (hi & USSE2_FMA_NEGPROD_FLAG)
		out_add(o, "-");
	out_add(o, "%s", bar_a);
	pair_text(o, san, sab, psrc0_bank_text, 2);
	out_add(o, "%s%s", plane_suffix(lanea), bar_a);
	out_add(o, ", %s", bar_b);
	pair_text(o, sbn, sbb, pair_bank_text, 4);
	out_add(o, "%s%s", plane_suffix(laneb), bar_b);
	out_add(o, ", ");
	if (hi & USSE2_FMA_NEGADD_FLAG)
		out_add(o, "-");
	out_add(o, "%s", bar_add);
	pair_text(o, an, ab, pair_bank_text, 4);
	out_add(o, "%s%s", plane_suffix(laneadd), bar_add);
	out_add(o, " [");
	item_add(o, "l19_20", l19_20, USSE2_FMA_L19_20_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h9_11", h9_11, USSE2_FMA_H9_11_VAL_USUAL);
	out_add(o, " %s", (hi & USSE2_FMA_H13_FLAG) ? "h13" : "");
	out_add(o, " ");
	item_add(o, "h14", h14, USSE2_FMA_H14_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h16_17", h16_17, USSE2_FMA_H16_17_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h19_20", h19_20, USSE2_FMA_H19_20_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h22", h22, USSE2_FMA_H22_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h23", h23, USSE2_FMA_H23_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h24_26", h24_26, USSE2_FMA_H24_26_VAL_USUAL);
	out_add(o, "]");
}

static void format_falu(struct out *o, uint32_t lo, uint32_t hi, enum fkind k)
{
	unsigned int an = FIELD_GET(USSE2_PAIR_ADDEND_NUM_MASK, lo);
	unsigned int sbn = FIELD_GET(USSE2_PAIR_SRCB_NUM_MASK, lo);
	unsigned int dn = FIELD_GET(USSE2_PAIR_DST_NUM_MASK, lo);
	unsigned int ab = FIELD_GET(USSE2_PAIR_ADDEND_BANK_MASK, lo);
	unsigned int sbb = FIELD_GET(USSE2_PAIR_SRCB_BANK_MASK, lo);
	unsigned int db = FIELD_GET(USSE2_PAIR_DST_BANK_MASK, hi);
	unsigned int lane1b = (lo & USSE2_FALU_LANE1B_FLAG) ? 2 : 0;
	const char *name;
	bool negb_shown;

	switch (k) {
	case FK_FMUL: name = "fmul"; negb_shown = true; break;
	case FK_FADD: name = "fadd"; negb_shown = false; break;
	case FK_FSUB: name = "fsub"; negb_shown = false; break;
	case FK_FFRC: name = "ffrc"; negb_shown = true; break;
	case FK_FDSX: name = "fdsx"; negb_shown = true; break;
	case FK_FDSY: name = "fdsy"; negb_shown = true; break;
	case FK_FMIN: name = "fmin"; negb_shown = true; break;
	case FK_FMAX: name = "fmax"; negb_shown = true; break;
	default: name = "fop7"; negb_shown = true; break;
	}

	out_add(o, "%s ", name);
	pair_text(o, dn, db, pair_bank_text, 4);
	out_add(o, ", ");
	pair_text(o, an, ab, pair_bank_text, 4);
	out_add(o, ", ");
	if (negb_shown && (hi & USSE2_FALU_NEGB_FLAG))
		out_add(o, "-");
	pair_text(o, sbn, sbb, pair_bank_text, 4);
	out_add(o, "%s [", plane_suffix(lane1b));
	item_add(o, "l15_17", FIELD_GET(USSE2_FALU_L15_17_MASK, lo),
		 USSE2_FALU_L15_17_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "l19_21", FIELD_GET(USSE2_FALU_L19_21_MASK, lo),
		 USSE2_FALU_L19_21_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h2", (hi & USSE2_FALU_H2_FLAG) ? 1 : 0, USSE2_FALU_H2_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h3", (hi & USSE2_FALU_H3_FLAG) ? 1 : 0, USSE2_FALU_H3_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h4", (hi & USSE2_FALU_H4_FLAG) ? 1 : 0, USSE2_FALU_H4_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h6", (hi & USSE2_FALU_H6_FLAG) ? 1 : 0, USSE2_FALU_H6_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h7_8", FIELD_GET(USSE2_FALU_H7_8_MASK, hi),
		 USSE2_FALU_H7_8_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h9_11", FIELD_GET(USSE2_FALU_H9_11_MASK, hi),
		 USSE2_FALU_H9_11_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h12", (hi & USSE2_FALU_H12_FLAG) ? 1 : 0, USSE2_FALU_H12_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h13", (hi & USSE2_FALU_H13_FLAG) ? 1 : 0, USSE2_FALU_H13_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h14", (hi & USSE2_FALU_H14_FLAG) ? 1 : 0, USSE2_FALU_H14_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h15", (hi & USSE2_FALU_H15_FLAG) ? 1 : 0, USSE2_FALU_H15_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h16_17", FIELD_GET(USSE2_FALU_H16_17_MASK, hi),
		 USSE2_FALU_H16_17_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h18", (hi & USSE2_FALU_H18_FLAG) ? 1 : 0, USSE2_FALU_H18_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h19_20", FIELD_GET(USSE2_FALU_H19_20_MASK, hi),
		 USSE2_FALU_H19_20_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h21", (hi & USSE2_FALU_H21_FLAG) ? 1 : 0, USSE2_FALU_H21_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h22", (hi & USSE2_FALU_H22_FLAG) ? 1 : 0, USSE2_FALU_H22_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h23", (hi & USSE2_FALU_H23_FLAG) ? 1 : 0, USSE2_FALU_H23_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h24_26", FIELD_GET(USSE2_FALU_H24_26_MASK, hi),
		 USSE2_FALU_H24_26_VAL_USUAL);
	out_add(o, "]");
}

static void format_fscalar(struct out *o, uint32_t lo, uint32_t hi)
{
	static const char *const names[] = { "frcp", "frsq", "flog2", "fexp2" };
	unsigned int wmask = FIELD_GET(USSE2_FSCALAR_WMASK_MASK, lo);
	unsigned int sn = FIELD_GET(USSE2_FSCALAR_SRC_NUM_MASK, lo);
	unsigned int dn = FIELD_GET(USSE2_FSCALAR_DST_NUM_MASK, lo);
	unsigned int sb = FIELD_GET(USSE2_FSCALAR_SRC_BANK_MASK, lo);
	unsigned int db = FIELD_GET(USSE2_FSCALAR_DST_BANK_MASK, hi);
	unsigned int op = FIELD_GET(USSE2_FSCALAR_OP_MASK, hi);
	unsigned int lane = (hi & USSE2_FSCALAR_SRC_LANE_FLAG) ?
			    USSE2_PLANE_VAL_Y : USSE2_PLANE_VAL_X;

	out_add(o, "%s ", names[op]);
	pair_text(o, dn, db, pair_bank_text, 4);
	out_add(o, "%s, ", wmask_text[wmask]);
	pair_text(o, sn, sb, pair_bank_text, 4);
	out_add(o, "%s [", plane_suffix(lane));
	item_add(o, "l2_6", FIELD_GET(USSE2_FSCALAR_L2_6_MASK, lo),
		 USSE2_FSCALAR_L2_6_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "l13_20", FIELD_GET(USSE2_FSCALAR_L13_20_MASK, lo),
		 USSE2_FSCALAR_L13_20_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "l27_29", FIELD_GET(USSE2_FSCALAR_L27_29_MASK, lo),
		 USSE2_FSCALAR_L27_29_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h2", (hi & USSE2_FSCALAR_H2_FLAG) ? 1 : 0, USSE2_FSCALAR_H2_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h4_8", FIELD_GET(USSE2_FSCALAR_H4_8_MASK, hi),
		 USSE2_FSCALAR_H4_8_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h11_22", FIELD_GET(USSE2_FSCALAR_H11_22_MASK, hi),
		 USSE2_FSCALAR_H11_22_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h23", (hi & USSE2_FSCALAR_H23_FLAG) ? 1 : 0, USSE2_FSCALAR_H23_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h24_26", FIELD_GET(USSE2_FSCALAR_H24_26_MASK, hi),
		 USSE2_FSCALAR_H24_26_VAL_USUAL);
	out_add(o, "]");
}

static void fdp_operands(struct out *o, uint32_t lo, uint32_t hi)
{
	unsigned int an = FIELD_GET(USSE2_FDP_A_NUM_MASK, lo);
	unsigned int ab = FIELD_GET(USSE2_FDP_A_BANK_MASK, lo);
	unsigned int dn = FIELD_GET(USSE2_PAIR_DST_NUM_MASK, lo);
	unsigned int db = FIELD_GET(USSE2_PAIR_DST_BANK_MASK, hi);
	unsigned int wmask = FIELD_GET(USSE2_FDP_WMASK_MASK, hi);
	unsigned int s0 = FIELD_GET(USSE2_FDP_S0_MASK, lo);
	unsigned int s1 = FIELD_GET(USSE2_FDP_S1_MASK, lo);
	unsigned int s2 = FIELD_GET(USSE2_FDP_S2_MASK, lo);
	unsigned int s3 = FIELD_GET(USSE2_FDP_S3_MASK, lo);
	unsigned int border = FIELD_GET(USSE2_FDP_BORDER_MASK, lo);
	unsigned int bi = (lo & USSE2_FDP_BI_FLAG) ? 1 : 0;
	const char *bar_a = (hi & USSE2_FDP_ABSA_FLAG) ? "|" : "";
	const char *bar_b = (hi & USSE2_FDP_ABSB_FLAG) ? "|" : "";

	pair_text(o, dn, db, pair_bank_text, 4);
	out_add(o, "%s, ", wmask_text[wmask]);
	if (hi & USSE2_FDP_NEG_FLAG)
		out_add(o, "-");
	out_add(o, "%s", bar_a);
	pair_text(o, an, ab, pair_bank_text, 4);
	out_add(o, ".%s%s%s%s%s, %s", dsel_text[s0], dsel_text[s1], dsel_text[s2],
		dsel_text[s3], bar_a, bar_b);
	out_add(o, "i%u.%s%s", bi, border_text[border], bar_b);
}

static void format_fdp(struct out *o, uint32_t lo, uint32_t hi, enum fkind k)
{
	unsigned int l29 = (lo & USSE2_FDP_C03_L29_FLAG) ? 1 : 0;
	unsigned int h2_4 = FIELD_GET(USSE2_FDP_C03_H2_4_MASK, hi);
	unsigned int h9_10 = FIELD_GET(USSE2_FDP_C03_H9_10_MASK, hi);
	unsigned int h11 = (hi & USSE2_FDP_C03_H11_FLAG) ? 1 : 0;
	unsigned int h12_13 = FIELD_GET(USSE2_FDP_C03_H12_13_MASK, hi);
	unsigned int h15 = (hi & USSE2_FDP_C03_H15_FLAG) ? 1 : 0;
	unsigned int h16 = (hi & USSE2_FDP_C03_H16_FLAG) ? 1 : 0;
	unsigned int h17_19 = FIELD_GET(USSE2_FDP_C03_H17_19_MASK, hi);
	unsigned int h23 = (hi & USSE2_FDP_C03_H23_FLAG) ? 1 : 0;
	unsigned int h24_26 = FIELD_GET(USSE2_FDP_C03_H24_26_MASK, hi);

	out_add(o, "%s ", k == FK_FDP3 ? "fdp3" : "fdp4");
	fdp_operands(o, lo, hi);
	out_add(o, " [");
	item_add(o, "l29", l29, USSE2_FDP_C03_L29_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h2_4", h2_4, USSE2_FDP_C03_H2_4_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h9_10", h9_10, USSE2_FDP_C03_H9_10_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h11", h11, USSE2_FDP_C03_H11_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h12_13", h12_13, USSE2_FDP_C03_H12_13_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h15", h15, USSE2_FDP_C03_H15_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h16", h16, USSE2_FDP_C03_H16_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h17_19", h17_19, USSE2_FDP_C03_H17_19_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h23", h23, USSE2_FDP_C03_H23_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h24_26", h24_26, USSE2_FDP_C03_H24_26_VAL_USUAL);
	out_add(o, "]");
}

static void format_c03(struct out *o, uint32_t lo, uint32_t hi)
{
	unsigned int w = FIELD_GET(USSE2_FDP_WIDTH_MASK, hi);

	out_add(o, "c03 ");
	fdp_operands(o, lo, hi);
	out_add(o, " [h20_22=%u", w);
	item_add(o, "l29", (lo & USSE2_FDP_C03_L29_FLAG) ? 1 : 0,
		 USSE2_FDP_C03_L29_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h2_4", FIELD_GET(USSE2_FDP_C03_H2_4_MASK, hi),
		 USSE2_FDP_C03_H2_4_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h9_10", FIELD_GET(USSE2_FDP_C03_H9_10_MASK, hi),
		 USSE2_FDP_C03_H9_10_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h11", (hi & USSE2_FDP_C03_H11_FLAG) ? 1 : 0,
		 USSE2_FDP_C03_H11_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h12_13", FIELD_GET(USSE2_FDP_C03_H12_13_MASK, hi),
		 USSE2_FDP_C03_H12_13_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h15", (hi & USSE2_FDP_C03_H15_FLAG) ? 1 : 0,
		 USSE2_FDP_C03_H15_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h16", (hi & USSE2_FDP_C03_H16_FLAG) ? 1 : 0,
		 USSE2_FDP_C03_H16_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h17_19", FIELD_GET(USSE2_FDP_C03_H17_19_MASK, hi),
		 USSE2_FDP_C03_H17_19_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h23", (hi & USSE2_FDP_C03_H23_FLAG) ? 1 : 0,
		 USSE2_FDP_C03_H23_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h24_26", FIELD_GET(USSE2_FDP_C03_H24_26_MASK, hi),
		 USSE2_FDP_C03_H24_26_VAL_USUAL);
	out_add(o, "]");
}

/* the fmad4/fmul4/fadd4 derived fields */
static void fmad4_fields(uint32_t lo, uint32_t hi, unsigned int *asw,
			 unsigned int *bsel, unsigned int *bsw,
			 unsigned int *csel, unsigned int *csw,
			 unsigned int *barc, unsigned int *negc)
{
	unsigned int s0 = FIELD_GET(USSE2_FDP_S0_MASK, lo);
	unsigned int s1 = FIELD_GET(USSE2_FDP_S1_MASK, lo);
	unsigned int s2 = FIELD_GET(USSE2_FDP_S2_MASK, lo);
	unsigned int s3 = FIELD_GET(USSE2_FDP_S3_MASK, lo);
	unsigned int border = FIELD_GET(USSE2_FDP_BORDER_MASK, lo);
	unsigned int bi = (lo & USSE2_FDP_BI_FLAG) ? 1 : 0;
	unsigned int l29 = (lo & USSE2_FDP_C03_L29_FLAG) ? 1 : 0;
	unsigned int h2_4 = FIELD_GET(USSE2_FDP_C03_H2_4_MASK, hi);
	unsigned int w = FIELD_GET(USSE2_FDP_WIDTH_MASK, hi);

	*asw = s0 | (s1 << USSE2_FDP_FMAD_A_CODE_HIGH_SHIFT);
	*bsel = bi | FIELD_PREP(USSE2_FDP_FMAD_B_REG_HIGH_FLAG, l29);
	*bsw = border | (FIELD_GET(USSE2_FDP_FMAD_H2_BIT4_FLAG, h2_4) <<
			 USSE2_FDP_FMAD_B_CODE_BIT4_SHIFT);
	*csel = s2 & USSE2_FDP_FMAD_C_REG_MASK;
	*csw = FIELD_GET(USSE2_FDP_FMAD_C_CODE_S2_BIT2_FLAG, s2) |
	       (s3 << USSE2_FDP_FMAD_C_CODE_S3_SHIFT) |
	       (FIELD_GET(USSE2_FDP_FMAD_WIDTH_C4_FLAG, w) <<
		USSE2_FDP_FMAD_B_CODE_BIT4_SHIFT);
	*barc = FIELD_GET(USSE2_FDP_FMAD_H3_C_ABS_FLAG, h2_4);
	*negc = FIELD_GET(USSE2_FDP_FMAD_H4_C_NEG_FLAG, h2_4);
}

static void format_fmad4(struct out *o, uint32_t lo, uint32_t hi, enum fkind k)
{
	unsigned int an = FIELD_GET(USSE2_FDP_A_NUM_MASK, lo);
	unsigned int ab = FIELD_GET(USSE2_FDP_A_BANK_MASK, lo);
	unsigned int dn = FIELD_GET(USSE2_PAIR_DST_NUM_MASK, lo);
	unsigned int db = FIELD_GET(USSE2_PAIR_DST_BANK_MASK, hi);
	unsigned int wmask = FIELD_GET(USSE2_FDP_WMASK_MASK, hi);
	unsigned int asw, bsel, bsw, csel, csw, barc, negc;
	const char *bar_a = (hi & USSE2_FDP_ABSA_FLAG) ? "|" : "";
	const char *bar_b = (hi & USSE2_FDP_ABSB_FLAG) ? "|" : "";

	fmad4_fields(lo, hi, &asw, &bsel, &bsw, &csel, &csw, &barc, &negc);
	out_add(o, "%s ", k == FK_FMAD4 ? "fmad4" : k == FK_FMUL4 ? "fmul4" : "fadd4");
	pair_text(o, dn, db, pair_bank_text, 4);
	out_add(o, "%s, ", wmask_text[wmask]);
	if (hi & USSE2_FDP_NEG_FLAG)
		out_add(o, "-");
	out_add(o, "%s", bar_a);
	pair_text(o, an, ab, pair_bank_text, 4);
	out_add(o, ".p%u%s, ", asw, bar_a);
	if (k == FK_FADD4) {
		if (negc)
			out_add(o, "-");
		out_add(o, "%s", barc ? "|" : "");
		out_add(o, "i%u.p%u%s", csel, csw, barc ? "|" : "");
	} else {
		out_add(o, "%s", bar_b);
		out_add(o, "i%u.p%u%s", bsel, bsw, bar_b);
	}
	if (k == FK_FMAD4) {
		out_add(o, ", ");
		if (negc)
			out_add(o, "-");
		out_add(o, "%s", barc ? "|" : "");
		out_add(o, "i%u.p%u%s", csel, csw, barc ? "|" : "");
	}
	out_add(o, " [");
	item_add(o, "h9_10", FIELD_GET(USSE2_FDP_C03_H9_10_MASK, hi),
		 USSE2_FDP_C03_H9_10_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h11", (hi & USSE2_FDP_C03_H11_FLAG) ? 1 : 0,
		 USSE2_FDP_C03_H11_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h12_13", FIELD_GET(USSE2_FDP_C03_H12_13_MASK, hi),
		 USSE2_FDP_C03_H12_13_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h15", (hi & USSE2_FDP_C03_H15_FLAG) ? 1 : 0,
		 USSE2_FDP_C03_H15_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h16", (hi & USSE2_FDP_C03_H16_FLAG) ? 1 : 0,
		 USSE2_FDP_C03_H16_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h17_19", FIELD_GET(USSE2_FDP_C03_H17_19_MASK, hi),
		 USSE2_FDP_C03_H17_19_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h23", (hi & USSE2_FDP_C03_H23_FLAG) ? 1 : 0,
		 USSE2_FDP_C03_H23_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h24_26", FIELD_GET(USSE2_FDP_C03_H24_26_MASK, hi),
		 USSE2_FDP_C03_H24_26_VAL_USUAL);
	out_add(o, "]");
}

static void format_sel(struct out *o, uint32_t lo, uint32_t hi)
{
	out_add(o, "sel r%u [", FIELD_GET(USSE2_SEL_REG_MASK, lo));
	item_add(o, "l0_20", FIELD_GET(USSE2_SEL_L0_20_MASK, lo),
		 USSE2_SEL_L0_20_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "l28_31", FIELD_GET(USSE2_SEL_L28_31_MASK, lo),
		 USSE2_SEL_L28_31_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h0_3", FIELD_GET(USSE2_SEL_H0_3_MASK, hi), USSE2_SEL_H0_3_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h4", (hi & USSE2_SEL_H4_FLAG) ? 1 : 0, USSE2_SEL_H4_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h5_7", FIELD_GET(USSE2_SEL_H5_7_MASK, hi), USSE2_SEL_H5_7_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h8", (hi & USSE2_SEL_H8_FLAG) ? 1 : 0, USSE2_SEL_H8_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h9_11", FIELD_GET(USSE2_SEL_H9_11_MASK, hi),
		 USSE2_SEL_H9_11_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h12_15", FIELD_GET(USSE2_SEL_H12_15_MASK, hi),
		 USSE2_SEL_H12_15_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h16_17", FIELD_GET(USSE2_SEL_H16_17_MASK, hi),
		 USSE2_SEL_H16_17_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h18", (hi & USSE2_SEL_H18_FLAG) ? 1 : 0, USSE2_SEL_H18_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h19_26", FIELD_GET(USSE2_SEL_H19_26_MASK, hi),
		 USSE2_SEL_H19_26_VAL_USUAL);
	out_add(o, "]");
}

static void format_move07(struct out *o, uint32_t lo, uint32_t hi)
{
	unsigned int sel = ((lo & USSE2_MOVE07_SEL_LO_FLAG) ? 1 : 0) |
			   ((hi & USSE2_MOVE07_SEL_HI_FLAG) ? 2 : 0);
	unsigned int slot = FIELD_GET(USSE2_MOVE07_SLOT_MASK, lo);

	out_add(o, "move%s [", move07_sel_text[sel]);
	if (slot)
		out_add(o, " slot=%u", slot);
	out_add(o, " ");
	item_add(o, "l0_5", FIELD_GET(USSE2_MOVE07_L0_5_MASK, lo),
		 USSE2_MOVE07_L0_5_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "l7_8", FIELD_GET(USSE2_MOVE07_L7_8_MASK, lo),
		 USSE2_MOVE07_L7_8_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "l9_11", FIELD_GET(USSE2_MOVE07_L9_11_MASK, lo),
		 USSE2_MOVE07_L9_11_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "l12_17", FIELD_GET(USSE2_MOVE07_L12_17_MASK, lo),
		 USSE2_MOVE07_L12_17_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "l18", (lo & USSE2_MOVE07_L18_FLAG) ? 1 : 0,
		 USSE2_MOVE07_L18_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "l22_23", FIELD_GET(USSE2_MOVE07_L22_23_MASK, lo),
		 USSE2_MOVE07_L22_23_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "l24_25", FIELD_GET(USSE2_MOVE07_L24_25_MASK, lo),
		 USSE2_MOVE07_L24_25_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "l26_29", FIELD_GET(USSE2_MOVE07_L26_29_MASK, lo),
		 USSE2_MOVE07_L26_29_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "l30_31", FIELD_GET(USSE2_MOVE07_L30_31_MASK, lo),
		 USSE2_MOVE07_L30_31_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h0_2", FIELD_GET(USSE2_MOVE07_H0_2_MASK, hi),
		 USSE2_MOVE07_H0_2_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h4", (hi & USSE2_MOVE07_H4_FLAG) ? 1 : 0, USSE2_MOVE07_H4_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h5", (hi & USSE2_MOVE07_H5_FLAG) ? 1 : 0, USSE2_MOVE07_H5_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h6_7", FIELD_GET(USSE2_MOVE07_H6_7_MASK, hi),
		 USSE2_MOVE07_H6_7_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h8", (hi & USSE2_MOVE07_H8_FLAG) ? 1 : 0, USSE2_MOVE07_H8_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h9", (hi & USSE2_MOVE07_H9_FLAG) ? 1 : 0, USSE2_MOVE07_H9_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h10", (hi & USSE2_MOVE07_H10_FLAG) ? 1 : 0,
		 USSE2_MOVE07_H10_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h11", (hi & USSE2_MOVE07_H11_FLAG) ? 1 : 0,
		 USSE2_MOVE07_H11_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h12_13", FIELD_GET(USSE2_MOVE07_H12_13_MASK, hi),
		 USSE2_MOVE07_H12_13_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h14_22", FIELD_GET(USSE2_MOVE07_H14_22_MASK, hi),
		 USSE2_MOVE07_H14_22_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h23", (hi & USSE2_MOVE07_H23_FLAG) ? 1 : 0,
		 USSE2_MOVE07_H23_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h24_26", FIELD_GET(USSE2_MOVE07_H24_26_MASK, hi),
		 USSE2_MOVE07_H24_26_VAL_USUAL);
	out_add(o, "]");
}

static void move08_sources(struct out *o, uint32_t lo, uint32_t hi)
{
	unsigned int xn = FIELD_GET(USSE2_MOVE_SXY_NUM_MASK, lo);
	unsigned int xb = FIELD_GET(USSE2_MOVE_SXY_BANK_MASK, lo);
	unsigned int zn = FIELD_GET(USSE2_MOVE_SZW_NUM_MASK, lo);
	unsigned int zb = FIELD_GET(USSE2_MOVE_SZW_BANK_MASK, lo);
	unsigned int sw0 = ((lo & USSE2_MOVE_SEL0_LO_FLAG) ? 1 : 0) |
			   ((lo & USSE2_MOVE_SEL0_HI_FLAG) ? 2 : 0);
	unsigned int sw1 = FIELD_GET(USSE2_MOVE_SEL1_MASK, lo);
	unsigned int sw2 = FIELD_GET(USSE2_MOVE_SEL2_MASK, lo);
	unsigned int sw3 = FIELD_GET(USSE2_MOVE_SEL3_MASK, lo);

	pair_text(o, xn, xb, pair_bank_text, 4);
	out_add(o, ".%c%c%c%c, ", "xyzw"[sw0], "xyzw"[sw1], "xyzw"[sw2], "xyzw"[sw3]);
	pair_text(o, zn, zb, pair_bank_text, 4);
}

static void move08_common_items(struct out *o, uint32_t lo, uint32_t hi,
				bool pck)
{
	unsigned int l18 = (lo & (pck ? USSE2_MOVE_PCK_L18_FLAG : USSE2_MOVE_VMOV_L18_FLAG)) ? 1 : 0;
	unsigned int h7_8 = FIELD_GET(pck ? USSE2_MOVE_PCK_H7_8_MASK :
				      USSE2_MOVE_VMOV_H7_8_MASK, hi);
	unsigned int l18_usual = pck ? USSE2_MOVE_PCK_L18_VAL_USUAL :
				 USSE2_MOVE_VMOV_L18_VAL_USUAL;
	unsigned int h7_8_usual = pck ? USSE2_MOVE_PCK_H7_8_VAL_USUAL :
				  USSE2_MOVE_VMOV_H7_8_VAL_USUAL;

	item_add(o, "l18", l18, l18_usual);
	out_add(o, " ");
	item_add(o, "h7_8", h7_8, h7_8_usual);
	out_add(o, " ");
	item_add(o, "h6", (hi & USSE2_MOVE_H6_FLAG) ? 1 : 0, USSE2_MOVE_H6_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h9_11", FIELD_GET(USSE2_MOVE_H9_11_MASK, hi),
		 USSE2_MOVE_H9_11_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h12_15", FIELD_GET(USSE2_MOVE_H12_15_MASK, hi),
		 USSE2_MOVE_H12_15_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h16", (hi & USSE2_MOVE_H16_FLAG) ? 1 : 0, USSE2_MOVE_H16_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h17_21", FIELD_GET(USSE2_MOVE_H17_21_MASK, hi),
		 USSE2_MOVE_H17_21_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h23", (hi & USSE2_MOVE_H23_FLAG) ? 1 : 0, USSE2_MOVE_H23_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h24_26", FIELD_GET(USSE2_MOVE_H24_26_MASK, hi),
		 USSE2_MOVE_H24_26_VAL_USUAL);
}

static void format_move08(struct out *o, uint32_t lo, uint32_t hi, enum fkind k)
{
	unsigned int dn = FIELD_GET(USSE2_MOVE_DST_NUM_MASK, lo);
	unsigned int db = FIELD_GET(USSE2_MOVE_DST_BANK_MASK, hi);
	unsigned int mask = FIELD_GET(USSE2_MOVE_MASK_MASK, hi);

	if (k == FK_MOVI) {
		out_add(o, "movi i%u%s, ", dn - USSE2_MOVE_MOVI_DST_FIRST,
			mask4_text[mask]);
	} else {
		out_add(o, "%s ", k == FK_PCK ? "pck" : "vmov");
		sdst_text(o, dn, db);
		out_add(o, "%s, ", mask4_text[mask]);
	}
	move08_sources(o, lo, hi);
	out_add(o, " [");
	move08_common_items(o, lo, hi, k == FK_PCK);
	out_add(o, "]");
}

static void format_smp(struct out *o, uint32_t lo, uint32_t hi)
{
	unsigned int s2n = FIELD_GET(USSE2_SMP_S2_NUM_MASK, lo);
	unsigned int s1n = FIELD_GET(USSE2_SMP_S1_NUM_MASK, lo);
	unsigned int cn = FIELD_GET(USSE2_SMP_COORD_NUM_MASK, lo);
	unsigned int dn = FIELD_GET(USSE2_SMP_DST_NUM_MASK, lo);
	unsigned int s2b = FIELD_GET(USSE2_SMP_S2_BANK_MASK, lo);
	unsigned int s1b = FIELD_GET(USSE2_SMP_S1_BANK_MASK, lo);
	unsigned int s2e = (hi & USSE2_SMP_S2_EXT_FLAG) ? 1 : 0;
	unsigned int s1e = (hi & USSE2_SMP_S1_EXT_FLAG) ? 1 : 0;
	unsigned int cb0 = (hi & USSE2_SMP_COORD_BANK0_FLAG) ? 1 : 0;
	unsigned int cb1 = (hi & USSE2_SMP_COORD_BANK1_FLAG) ? 1 : 0;
	unsigned int db = (hi & USSE2_SMP_DST_BANK_FLAG) ?
			  USSE2_SMP_DST_BANK_VAL_PA : USSE2_SMP_DST_BANK_VAL_R;
	unsigned int cfmt = FIELD_GET(USSE2_SMP_CFMT_MASK, hi);
	unsigned int lod = FIELD_GET(USSE2_SMP_LOD_MASK, hi);
	unsigned int dim = FIELD_GET(USSE2_SMP_DIM_MASK, hi);
	unsigned int drc = (hi & USSE2_SMP_DRC_FLAG) ? 1 : 0;
	unsigned int pred = FIELD_GET(USSE2_SMP_PRED_MASK, hi);
	unsigned int h1 = (hi & USSE2_SMP_H1_FLAG) ? 1 : 0;
	unsigned int h5_6 = FIELD_GET(USSE2_SMP_H5_6_MASK, hi);
	unsigned int h12_15 = FIELD_GET(USSE2_SMP_H12_15_MASK, hi);
	unsigned int h19_22 = FIELD_GET(USSE2_SMP_H19_22_MASK, hi);
	unsigned int skipinv = (hi & USSE2_SMP_SKIPINV_FLAG) ? 1 : 0;
	unsigned int coord_bank = cb0 |
				  FIELD_PREP(USSE2_SMP_COORD_BANK_HIGH_FLAG, cb1);
	unsigned int s1_bank = s1b | FIELD_PREP(USSE2_SMP_SRC_BANK_EXT_FLAG, s1e);
	unsigned int s2_bank = s2b | FIELD_PREP(USSE2_SMP_SRC_BANK_EXT_FLAG, s2e);
	bool three_op = lod == USSE2_SMP_LOD_VAL_NONE;
	bool assert_bad = three_op && !(s2n == USSE2_SMP_UNUSED_S2_NUM_VAL &&
					s2b == USSE2_SMP_UNUSED_S2_BANK_VAL &&
					s2e == USSE2_SMP_UNUSED_S2_EXT_VAL);

	out_add(o, "%s", pred_text[pred]);
	out_add(o, "smp%s%s%s ", smp_dim_text[dim], smp_cfmt_text[cfmt],
		smp_lod_text[lod]);
	sdst_text(o, dn, db == USSE2_SMP_DST_BANK_VAL_PA ? USSE2_PAIR_BANK_VAL_PA :
		  USSE2_PAIR_BANK_VAL_R);
	out_add(o, ", ");
	src0_text(o, cn, coord_bank);
	out_add(o, ", ");
	src_text(o, s1n, s1_bank);
	if (!three_op) {
		out_add(o, ", ");
		src_text(o, s2n, s2_bank);
	}
	out_add(o, " [");
	out_add(o, "%s", skipinv ? "skipinv" : "");
	out_add(o, " %s", drc ? " drc=1" : "");
	out_add(o, " ");
	item_add(o, "h1", h1, USSE2_SMP_H1_VAL_USUAL);
	out_add(o, " ");
	item_add(o, "h5_6", h5_6, USSE2_SMP_H5_6_VAL_USUAL);
	out_add(o, " ");
	if (h12_15)
		out_add(o, " h12_15=%u", h12_15);
	out_add(o, " ");
	item_add(o, "h19_22", h19_22, USSE2_SMP_H19_22_VAL_USUAL);
	out_add(o, "]");

	if (assert_bad) {
		/* the LOD 0 override still applies: sgx2-disasm warns of the
		 * asserted bits that differ, and its tidy pass then leaves the
		 * bracket's spacing as it was */
		if (s2n != USSE2_SMP_UNUSED_S2_NUM_VAL)
			out_add(o, "\t; WARNING: unexpected bits[%u:%u] in smp: %016llx vs %016llx",
				USSE2_SMP_WORD_S2_NUM_SHIFT, USSE2_SMP_WORD_S2_NUM_HI,
				(unsigned long long)s2n,
				(unsigned long long)USSE2_SMP_UNUSED_S2_NUM_VAL);
		if (s2b != USSE2_SMP_UNUSED_S2_BANK_VAL)
			out_add(o, "%sWARNING: unexpected bits[%u:%u] in smp: %016llx vs %016llx",
				s2n != USSE2_SMP_UNUSED_S2_NUM_VAL ? ", " : "\t; ",
				USSE2_SMP_WORD_S2_BANK_SHIFT, USSE2_SMP_WORD_S2_BANK_HI,
				(unsigned long long)s2b,
				(unsigned long long)USSE2_SMP_UNUSED_S2_BANK_VAL);
		if (s2e != USSE2_SMP_UNUSED_S2_EXT_VAL)
			out_add(o, "%sWARNING: unexpected bits[%u:%u] in smp: %016llx vs %016llx",
				(s2n != USSE2_SMP_UNUSED_S2_NUM_VAL ||
				 s2b != USSE2_SMP_UNUSED_S2_BANK_VAL) ? ", " : "\t; ",
				USSE2_SMP_WORD_S2_EXT_SHIFT, USSE2_SMP_WORD_S2_EXT_HI,
				(unsigned long long)s2e,
				(unsigned long long)USSE2_SMP_UNUSED_S2_EXT_VAL);
	}
}

/* ---- the format entry point ---------------------------------------------- */

int sgxemu_usse2_float_format(uint32_t lo, uint32_t hi, char *buf, size_t len)
{
	enum fkind k = classify(lo, hi);
	struct out o = { .n = 0 };

	if (k == FK_NONE)
		return -1;
	o.b[0] = '\0';
	switch (k) {
	case FK_FMA:
		format_fma(&o, lo, hi);
		break;
	case FK_FMUL:
	case FK_FADD:
	case FK_FSUB:
	case FK_FFRC:
	case FK_FDSX:
	case FK_FDSY:
	case FK_FMIN:
	case FK_FMAX:
	case FK_FOP7:
		format_falu(&o, lo, hi, k);
		break;
	case FK_FSCALAR:
		format_fscalar(&o, lo, hi);
		break;
	case FK_FDP3:
	case FK_FDP4:
		format_fdp(&o, lo, hi, k);
		break;
	case FK_C03:
		format_c03(&o, lo, hi);
		break;
	case FK_FMAD4:
	case FK_FMUL4:
	case FK_FADD4:
		format_fmad4(&o, lo, hi, k);
		break;
	case FK_SEL:
		format_sel(&o, lo, hi);
		break;
	case FK_MOVE07:
		format_move07(&o, lo, hi);
		break;
	case FK_PCK:
	case FK_VMOV:
	case FK_MOVI:
		format_move08(&o, lo, hi, k);
		break;
	case FK_SMP:
		format_smp(&o, lo, hi);
		break;
	case FK_NONE:
		return -1;
	}
	tidy(o.b);
	return snprintf(buf, len, "%s", o.b);
}

/* ---- execution ----------------------------------------------------------- */

/* IEEE binary32/16 constants (tools/usc/usse_sim.py f(), b(), h16()) */
#define IEEE_F32_SIGN_SHIFT		31
#define IEEE_F32_SIGN_FLAG		BIT(IEEE_F32_SIGN_SHIFT)
#define IEEE_F32_EXP_SHIFT		23
#define IEEE_F32_EXP_MASK		GENMASK(30, IEEE_F32_EXP_SHIFT)
#define IEEE_F32_EXP_VAL_ZERO		0
#define IEEE_F32_EXP_VAL_MAX		0xff
#define IEEE_F32_BIAS			127
#define IEEE_F32_MANT_BITS		23
#define IEEE_F16_SIGN_SHIFT		15
#define IEEE_F16_SIGN_FLAG		BIT(IEEE_F16_SIGN_SHIFT)
#define IEEE_F16_EXP_MASK		GENMASK(14, 10)
#define IEEE_F16_EXP_VAL_ZERO		0
#define IEEE_F16_EXP_VAL_MAX		0x1f
#define IEEE_F16_MANT_MASK		GENMASK(9, 0)
#define IEEE_F16_BIAS			15
#define IEEE_F16_MANT_BITS		10
#define IEEE_F16_TO_F32_BIAS_DIFF	(IEEE_F32_BIAS - IEEE_F16_BIAS)
#define IEEE_F16_MANT_TO_F32_SHIFT	(IEEE_F32_MANT_BITS - IEEE_F16_MANT_BITS)
#define USSE2_F16_SUBNORMAL_EXP		(1 - IEEE_F16_BIAS - IEEE_F16_MANT_BITS)

#define USSE2_TEMPS			128
#define USSE2_IREG_FIRST_REG		120	/* pair 60 is i0; pair 61 i1 */

/* fma/falu/fdp/fscalar/fmad4 register banks: 0 r, 1 o, 2 pa (3 is b3_) */
static uint32_t reg_get(const struct sgxemu *e, const struct sgxemu_task *t, unsigned int bank,
			unsigned int idx)
{
	switch (bank) {
	case USSE2_PAIR_BANK_VAL_R:
		return t->r[idx % USSE2_TEMPS];
	case USSE2_PAIR_BANK_VAL_O:
		return t->o[idx % SGXEMU_USSE_OUTPUTS];
	case USSE2_PAIR_BANK_VAL_PA:
		return t->pa[idx % USSE2_TEMPS];
	case USSE2_PAIR_BANK_VAL_B3:
		/* sa at the register number (USSE2_PAIR_BANK_VAL_B3) */
		return e->sa[t->core][idx % USSE2_TEMPS];
	default:
		return 0;
	}
}

static void reg_set(struct sgxemu_task *t, unsigned int bank, unsigned int idx,
		    uint32_t v)
{
	switch (bank) {
	case USSE2_PAIR_BANK_VAL_R:
		t->r[idx % USSE2_TEMPS] = v;
		t->dirty |= sgxemu_task_dirty_r(idx % USSE2_TEMPS);
		break;
	case USSE2_PAIR_BANK_VAL_O:
		t->o[idx % SGXEMU_USSE_OUTPUTS] = v;
		t->dirty |= sgxemu_task_dirty_o(idx % SGXEMU_USSE_OUTPUTS);
		break;
	case USSE2_PAIR_BANK_VAL_PA:
		t->pa[idx % USSE2_TEMPS] = v;
		t->dirty |= sgxemu_task_dirty_pa(idx % USSE2_TEMPS);
		break;
	default:
		break;
	}
}

/* the internal register a pair-numbered operand names, or -1 */
static int pair_ireg(unsigned int bank, unsigned int first)
{
	if (bank == USSE2_PAIR_BANK_VAL_R && first >= USSE2_IREG_FIRST_REG &&
	    first < USSE2_TEMPS)
		return (int)((first - USSE2_IREG_FIRST_REG) /
			     USSE2_PAIR_REGS_PER_PAIR);
	return -1;
}

/* f32 bits -> double value, denormals flushed to zero (usse_sim f()) */
static double f32_from_bits(uint32_t b)
{
	float f;

	if (FIELD_GET(IEEE_F32_EXP_MASK, b) == IEEE_F32_EXP_VAL_ZERO)
		return (b & IEEE_F32_SIGN_FLAG) ? -0.0 : 0.0;
	memcpy(&f, &b, sizeof(f));
	return (double)f;
}

/* double value -> f32 bits, rounded to nearest, denormals flushed to zero
 * (usse_sim b())
 */
static uint32_t f32_to_bits(double x)
{
	float f = (float)x;
	uint32_t b;

	memcpy(&b, &f, sizeof(b));
	if (FIELD_GET(IEEE_F32_EXP_MASK, b) == IEEE_F32_EXP_VAL_ZERO)
		b &= IEEE_F32_SIGN_FLAG;
	return b;
}

/* F16 bits -> double value (Python struct's half float) */
static double f16_from_bits(uint16_t h)
{
	uint32_t sign = (h & IEEE_F16_SIGN_FLAG) ? IEEE_F32_SIGN_FLAG : 0;
	unsigned int exp = FIELD_GET(IEEE_F16_EXP_MASK, h);
	unsigned int mant = FIELD_GET(IEEE_F16_MANT_MASK, h);
	uint32_t bits;
	float f;

	if (exp == IEEE_F16_EXP_VAL_ZERO) {
		if (mant == 0) {
			bits = sign;
			memcpy(&f, &bits, sizeof(f));
			return (double)f;
		}
		double v = ldexp((double)mant, USSE2_F16_SUBNORMAL_EXP);

		return sign ? -v : v;
	}
	if (exp == IEEE_F16_EXP_VAL_MAX)
		bits = sign | (IEEE_F32_EXP_VAL_MAX << IEEE_F32_EXP_SHIFT) |
		       ((uint32_t)mant << IEEE_F16_MANT_TO_F32_SHIFT);
	else
		bits = sign |
		       ((uint32_t)(exp + IEEE_F16_TO_F32_BIAS_DIFF) << IEEE_F32_EXP_SHIFT) |
		       ((uint32_t)mant << IEEE_F16_MANT_TO_F32_SHIFT);
	memcpy(&f, &bits, sizeof(f));
	return (double)f;
}

/* one lane of a pair operand: plane code selects the register */
static uint32_t pair_lane_bits(const struct sgxemu *e, const struct sgxemu_task *t, unsigned int bank,
			       unsigned int first, unsigned int plane,
			       unsigned int lane)
{
	unsigned int reg;

	switch (plane) {
	case USSE2_PLANE_VAL_X:
		reg = first;
		break;
	case USSE2_PLANE_VAL_Y:
		reg = first + USSE2_PAIR_LANE1_REG;
		break;
	case USSE2_PLANE_VAL_VY:
		reg = first + USSE2_PAIR_LANE1_REG;	/* fma's .vy: lane 0 reads lane 1 */
		break;
	case USSE2_PLANE_VAL_XY:
	default:
		reg = first + lane;
		break;
	}
	return reg_get(e, t, bank, reg);
}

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
	return SGXEMU_FLOAT_FAILED;
}

static bool lane_written(unsigned int wmask, unsigned int l)
{
	switch (wmask) {
	case USSE2_WMASK_VAL_X:
		return l == 0;
	case USSE2_WMASK_VAL_Y:
		return l == 1;
	case USSE2_WMASK_VAL_XY:
		return true;
	default:
		return false;
	}
}

/* ---- 0x00 fma ------------------------------------------------------------ */

/*
 * Each split class has its word's fields decoded once into a form (decode_*()), which
 * sgxemu_usse2_float_decode() gives the code cache to keep, and run from it (run_*()):
 * the run is the class's whole behavior, the decode only reads the word.
 */

/* fma's fields; lane_clash: a lane reads the register the other lane writes */
struct fma_form {
	unsigned int sab, sbb, ab, db, first_a, first_b, first_c, first_d;
	unsigned int plane_a, plane_b, plane_c, wmask;
	bool abs_a, abs_b, abs_c, neg_a, neg_c, lane_clash;
};

static void decode_fma(uint32_t lo, uint32_t hi, struct fma_form *f)
{
	unsigned int an = FIELD_GET(USSE2_PAIR_ADDEND_NUM_MASK, lo);
	unsigned int sbn = FIELD_GET(USSE2_PAIR_SRCB_NUM_MASK, lo);
	unsigned int san = FIELD_GET(USSE2_PAIR_SRCA_NUM_MASK, lo);
	unsigned int dn = FIELD_GET(USSE2_PAIR_DST_NUM_MASK, lo);

	f->ab = FIELD_GET(USSE2_PAIR_ADDEND_BANK_MASK, lo);
	f->sbb = FIELD_GET(USSE2_PAIR_SRCB_BANK_MASK, lo);
	f->db = FIELD_GET(USSE2_PAIR_DST_BANK_MASK, hi);
	f->sab = (hi & USSE2_PAIR_SRCA_BANK_FLAG) ? USSE2_PAIR_BANK_VAL_PA : USSE2_PAIR_BANK_VAL_R;
	f->first_a = san * USSE2_PAIR_REGS_PER_PAIR;
	f->first_b = sbn * USSE2_PAIR_REGS_PER_PAIR;
	f->first_c = an * USSE2_PAIR_REGS_PER_PAIR;
	f->first_d = dn * USSE2_PAIR_REGS_PER_PAIR;
	f->plane_a = ((lo & USSE2_FMA_SRCA_LANE_SEL_FLAG) ? 1 : 0) |
		     ((hi & USSE2_FMA_VECA_FLAG) ? 2 : 0);
	f->plane_b = ((lo & USSE2_FMA_SRCB_LANE_SEL_FLAG) ? 1 : 0) |
		     ((hi & USSE2_FMA_VECB_FLAG) ? 2 : 0);
	f->plane_c = (hi & USSE2_FMA_VECADD_FLAG) ? USSE2_PLANE_VAL_XY : USSE2_PLANE_VAL_X;
	f->wmask = FIELD_GET(USSE2_FMA_WMASK_MASK, hi);
	f->abs_a = (hi & USSE2_FMA_ABSA_FLAG) != 0;
	f->abs_b = (hi & USSE2_FMA_ABSB_FLAG) != 0;
	f->abs_c = (hi & USSE2_FMA_ABSADD_FLAG) != 0;
	f->neg_a = (hi & USSE2_FMA_NEGPROD_FLAG) != 0;
	f->neg_c = (hi & USSE2_FMA_NEGADD_FLAG) != 0;

	/* a lane reading the register the other lane writes is not measured
	 * (usse_sim refuses it; the compiler keeps such words out)
	 */
	f->lane_clash = false;
	for (unsigned int l = 0; l < USSE2_PAIR_LANES; l++) {
		unsigned int op_bank[3] = { f->sab, f->sbb, f->ab };
		unsigned int op_first[3] = { f->first_a, f->first_b, f->first_c };
		unsigned int op_plane[3] = { f->plane_a, f->plane_b, f->plane_c };

		if (!lane_written(f->wmask, l))
			continue;
		for (unsigned int o = 0; o < 3; o++) {
			unsigned int reg;
			unsigned int l2;

			if (op_plane[o] == USSE2_PLANE_VAL_X)
				reg = op_first[o];
			else if (op_plane[o] == USSE2_PLANE_VAL_Y ||
				 op_plane[o] == USSE2_PLANE_VAL_VY)
				reg = op_first[o] + 1;
			else
				reg = op_first[o] + l;
			for (l2 = 0; l2 < USSE2_PAIR_LANES; l2++) {
				if (l2 == l || !lane_written(f->wmask, l2))
					continue;
				if (op_bank[o] == f->db && reg == f->first_d + l2)
					f->lane_clash = true;
			}
		}
	}
}

static int run_fma(struct sgxemu *e, struct sgxemu_task *t, const struct fma_form *f)
{
	unsigned int sab = f->sab, sbb = f->sbb, ab = f->ab, db = f->db;
	unsigned int first_a = f->first_a, first_b = f->first_b, first_c = f->first_c;
	unsigned int first_d = f->first_d;
	unsigned int plane_a = f->plane_a, plane_b = f->plane_b, plane_c = f->plane_c;
	unsigned int wmask = f->wmask;
	bool abs_a = f->abs_a, abs_b = f->abs_b, abs_c = f->abs_c;
	bool neg_a = f->neg_a, neg_c = f->neg_c;
	uint32_t out[USSE2_PAIR_LANES];
	bool have[USSE2_PAIR_LANES] = { false, false };

	if (db == USSE2_PAIR_BANK_VAL_B3)
		return fail(e, "fma: a bank-3 destination in a pair-numbered slot is not modeled");
	if (f->lane_clash)
		return fail(e, "fma lane reads a register the other lane writes");

	for (unsigned int l = 0; l < USSE2_PAIR_LANES; l++) {
		unsigned int pa = plane_a, pb = plane_b;
		double x, y, z, p;

		if (plane_a == USSE2_PLANE_VAL_VY && l == 1) {
			if (lane_written(wmask, l))
				return fail(e, "fma srca .vy: lane 1 reads zero (not a compiler form)");
			continue;
		}
		if (plane_a == USSE2_PLANE_VAL_VY)
			pa = USSE2_PLANE_VAL_Y;
		if (plane_b == USSE2_PLANE_VAL_VY)
			pb = USSE2_PLANE_VAL_Y;

		x = f32_from_bits(pair_lane_bits(e, t, sab, first_a, pa, l));
		if (abs_a)
			x = fabs(x);
		if (neg_a)
			x = -x;
		y = f32_from_bits(pair_lane_bits(e, t, sbb, first_b, pb, l));
		if (abs_b)
			y = fabs(y);
		z = f32_from_bits(pair_lane_bits(e, t, ab, first_c, plane_c, l));
		if (abs_c)
			z = fabs(z);
		if (neg_c)
			z = -z;
		p = f32_from_bits(f32_to_bits(x * y));
		out[l] = f32_to_bits(p + z);
		have[l] = true;
	}
	for (unsigned int l = 0; l < USSE2_PAIR_LANES; l++)
		if (have[l] && lane_written(wmask, l))
			reg_set(t, db, first_d + l, out[l]);
	return SGXEMU_FLOAT_RAN;
}

/* ---- 0x01 falu ----------------------------------------------------------- */

static bool fmad_code_pair(unsigned int code, unsigned int out[USSE2_PAIR_LANES])
{
	switch (code) {
	case USSE2_FMAD_CODE_VAL_P0:
		out[0] = USSE2_LANE_VAL_X; out[1] = USSE2_LANE_VAL_X; return true;
	case USSE2_FMAD_CODE_VAL_P1:
		out[0] = USSE2_LANE_VAL_Y; out[1] = USSE2_LANE_VAL_Y; return true;
	case USSE2_FMAD_CODE_VAL_P2:
		out[0] = USSE2_LANE_VAL_Z; out[1] = USSE2_LANE_VAL_Z; return true;
	case USSE2_FMAD_CODE_VAL_P3:
		out[0] = USSE2_LANE_VAL_W; out[1] = USSE2_LANE_VAL_W; return true;
	case USSE2_FMAD_CODE_VAL_P4:
		out[0] = USSE2_LANE_VAL_X; out[1] = USSE2_LANE_VAL_Y; return true;
	case USSE2_FMAD_CODE_VAL_P5:
		out[0] = USSE2_LANE_VAL_Y; out[1] = USSE2_LANE_VAL_Z; return true;
	case USSE2_FMAD_CODE_VAL_P11:
		out[0] = USSE2_LANE_VAL_Z; out[1] = USSE2_LANE_VAL_W; return true;
	case USSE2_FMAD_CODE_VAL_P14:
		out[0] = USSE2_LANE_VAL_X; out[1] = USSE2_LANE_VAL_Z; return true;
	case USSE2_FMAD_CODE_VAL_P20:
		out[0] = USSE2_LANE_VAL_W; out[1] = USSE2_LANE_VAL_Y; return true;
	case USSE2_FMAD_CODE_VAL_P21:
		out[0] = USSE2_LANE_VAL_W; out[1] = USSE2_LANE_VAL_Z; return true;
	case USSE2_FMAD_CODE_VAL_P24:
		out[0] = USSE2_LANE_VAL_X; out[1] = USSE2_LANE_VAL_W; return true;
	case USSE2_FMAD_CODE_VAL_P29:
		out[0] = USSE2_LANE_VAL_Z; out[1] = USSE2_LANE_VAL_Y; return true;
	}
	return false;
}

static bool fmad_code_four(unsigned int code, unsigned int out[USSE2_FDP_LANES])
{
	switch (code) {
	case USSE2_FMAD_CODE_VAL_P0:
		out[USSE2_LANE_VAL_X] = USSE2_LANE_VAL_X;
		out[USSE2_LANE_VAL_Y] = USSE2_LANE_VAL_X;
		out[USSE2_LANE_VAL_Z] = USSE2_LANE_VAL_X;
		out[USSE2_LANE_VAL_W] = USSE2_LANE_VAL_X;
		return true;
	case USSE2_FMAD_CODE_VAL_P1:
		out[USSE2_LANE_VAL_X] = USSE2_LANE_VAL_Y;
		out[USSE2_LANE_VAL_Y] = USSE2_LANE_VAL_Y;
		out[USSE2_LANE_VAL_Z] = USSE2_LANE_VAL_Y;
		out[USSE2_LANE_VAL_W] = USSE2_LANE_VAL_Y;
		return true;
	case USSE2_FMAD_CODE_VAL_P2:
		out[USSE2_LANE_VAL_X] = USSE2_LANE_VAL_Z;
		out[USSE2_LANE_VAL_Y] = USSE2_LANE_VAL_Z;
		out[USSE2_LANE_VAL_Z] = USSE2_LANE_VAL_Z;
		out[USSE2_LANE_VAL_W] = USSE2_LANE_VAL_Z;
		return true;
	case USSE2_FMAD_CODE_VAL_P3:
		out[USSE2_LANE_VAL_X] = USSE2_LANE_VAL_W;
		out[USSE2_LANE_VAL_Y] = USSE2_LANE_VAL_W;
		out[USSE2_LANE_VAL_Z] = USSE2_LANE_VAL_W;
		out[USSE2_LANE_VAL_W] = USSE2_LANE_VAL_W;
		return true;
	case USSE2_FMAD_CODE_VAL_P4:
		out[USSE2_LANE_VAL_X] = USSE2_LANE_VAL_X;
		out[USSE2_LANE_VAL_Y] = USSE2_LANE_VAL_Y;
		out[USSE2_LANE_VAL_Z] = USSE2_LANE_VAL_Z;
		out[USSE2_LANE_VAL_W] = USSE2_LANE_VAL_W;
		return true;
	case USSE2_FMAD_CODE_VAL_P9:
		out[USSE2_LANE_VAL_X] = USSE2_LANE_VAL_X;
		out[USSE2_LANE_VAL_Y] = USSE2_LANE_VAL_Y;
		out[USSE2_LANE_VAL_Z] = USSE2_LANE_VAL_W;
		out[USSE2_LANE_VAL_W] = USSE2_LANE_VAL_Z;
		return true;
	case USSE2_FMAD_CODE_VAL_P10:
		out[USSE2_LANE_VAL_X] = USSE2_LANE_VAL_Z;
		out[USSE2_LANE_VAL_Y] = USSE2_LANE_VAL_X;
		out[USSE2_LANE_VAL_Z] = USSE2_LANE_VAL_Y;
		out[USSE2_LANE_VAL_W] = USSE2_LANE_VAL_W;
		return true;
	case USSE2_FMAD_CODE_VAL_P16:
		out[USSE2_LANE_VAL_X] = USSE2_LANE_VAL_Y;
		out[USSE2_LANE_VAL_Y] = USSE2_LANE_VAL_Z;
		out[USSE2_LANE_VAL_Z] = USSE2_LANE_VAL_X;
		out[USSE2_LANE_VAL_W] = USSE2_LANE_VAL_W;
		return true;
	case USSE2_FMAD_CODE_VAL_P17:
		out[USSE2_LANE_VAL_X] = USSE2_LANE_VAL_Z;
		out[USSE2_LANE_VAL_Y] = USSE2_LANE_VAL_W;
		out[USSE2_LANE_VAL_Z] = USSE2_LANE_VAL_X;
		out[USSE2_LANE_VAL_W] = USSE2_LANE_VAL_Y;
		return true;
	case USSE2_FMAD_CODE_VAL_P18:
		out[USSE2_LANE_VAL_X] = USSE2_LANE_VAL_X;
		out[USSE2_LANE_VAL_Y] = USSE2_LANE_VAL_Z;
		out[USSE2_LANE_VAL_Z] = USSE2_LANE_VAL_W;
		out[USSE2_LANE_VAL_W] = USSE2_LANE_VAL_Y;
		return true;
	case USSE2_FMAD_CODE_VAL_P27:
		out[USSE2_LANE_VAL_X] = USSE2_LANE_VAL_X;
		out[USSE2_LANE_VAL_Y] = USSE2_LANE_VAL_Z;
		out[USSE2_LANE_VAL_Z] = USSE2_LANE_VAL_Y;
		out[USSE2_LANE_VAL_W] = USSE2_LANE_VAL_W;
		return true;
	case USSE2_FMAD_CODE_VAL_P29:
		out[USSE2_LANE_VAL_X] = USSE2_LANE_VAL_Z;
		out[USSE2_LANE_VAL_Y] = USSE2_LANE_VAL_Y;
		out[USSE2_LANE_VAL_Z] = USSE2_LANE_VAL_X;
		out[USSE2_LANE_VAL_W] = USSE2_LANE_VAL_W;
		return true;
	}
	return false;
}

/* a class 0x01 read: (lane, bank, register) for the clash check */
struct falu_read {
	unsigned int lane, bank, reg;
};

static double falu_mod(double x, bool absf, bool neg)
{
	if (absf)
		x = fabs(x);
	return neg ? -x : x;
}

static double falu_op(enum fkind k, double x, double y)
{
	switch (k) {
	case FK_FMUL:
		return x * y;
	case FK_FADD:
		return x + y;
	case FK_FSUB:
		return x - y;
	/* a NaN operand gives the other (hardware 2026-12-24, our ES 3.0 probe: fmax(NaN, 0.5) is 0.5, so the
	 * volume wrap's clamp of an infinite coordinate is the first texel's center); otherwise y only
	 * if it is the smaller (larger), as Python's min and max */
	case FK_FMIN:
		if (isnan(x) || isnan(y))
			return isnan(x) ? y : x;
		return (y < x) ? y : x;
	case FK_FMAX:
		if (isnan(x) || isnan(y))
			return isnan(x) ? y : x;
		return (y > x) ? y : x;
	case FK_FFRC: {
		/* x - floor(x) (hardware 2026-12-24, our ES 3.0 probe's ALU case): an infinity's is
		 * NaN, a zero's +0, and a negative x's rounded up, not to nearest: fract(-0.1) is
		 * 0x3f666667, fract(-1e-7) 0x3f7fffff, and fract(-5e-8) 1.0 (so the mirror fold
		 * 2 - 2 fract(x / 2) of x = -1e-7 gives 0). A positive x's is exact. */
		if (!isfinite(x))
			return NAN;
		if (x == 0.0)
			return 0.0;
		double r = x - floor(x);
		float f = (float)r;

		if (x < 0.0 && (double)f < r)
			f = nextafterf(f, INFINITY);
		return f;
	}
	default:
		return 0.0;
	}
}

/*
 * falu's fields: acodes the addend's four-lane code when acode is past the broadcasts
 * (acodes_ok false where that code is not modeled); lane_clash, for the pair form, a
 * lane reading the register the other lane writes
 */
struct falu_form {
	unsigned int ab, sbb, db, first_a, first_b, first_d;
	bool a_abs, b_abs, b_neg, scalar_a, four, acodes_ok, lane_clash;
	unsigned int a_lane, mask, acode, l15_17, l19_21, lanes;
	unsigned int sel[USSE2_FDP_LANES], acodes[USSE2_FDP_LANES];
	int ak, bk;
};

static void decode_falu(uint32_t lo, uint32_t hi, enum fkind k, struct falu_form *f)
{
	unsigned int an = FIELD_GET(USSE2_PAIR_ADDEND_NUM_MASK, lo);
	unsigned int sbn = FIELD_GET(USSE2_PAIR_SRCB_NUM_MASK, lo);
	unsigned int dn = FIELD_GET(USSE2_PAIR_DST_NUM_MASK, lo);
	unsigned int h9_11 = FIELD_GET(USSE2_FALU_H9_11_MASK, hi);
	bool bx = (lo & USSE2_FALU_LANE1B_FLAG) == 0;	/* .x broadcast */
	struct falu_read reads[8];
	unsigned int nreads = 0;

	f->ab = FIELD_GET(USSE2_PAIR_ADDEND_BANK_MASK, lo);
	f->sbb = FIELD_GET(USSE2_PAIR_SRCB_BANK_MASK, lo);
	f->db = FIELD_GET(USSE2_PAIR_DST_BANK_MASK, hi);
	f->first_a = an * USSE2_PAIR_REGS_PER_PAIR;
	f->first_b = sbn * USSE2_PAIR_REGS_PER_PAIR;
	f->first_d = dn * USSE2_PAIR_REGS_PER_PAIR;
	f->a_abs = (hi & USSE2_FALU_H4_FLAG) != 0;
	f->b_abs = (hi & USSE2_FALU_H6_FLAG) != 0;
	f->b_neg = (hi & USSE2_FALU_NEGB_FLAG) != 0;
	f->scalar_a = (hi & USSE2_FALU_H14_FLAG) == 0;
	f->a_lane = (hi & USSE2_FALU_H12_FLAG) ? 1 : 0;
	f->mask = FIELD_GET(USSE2_FALU_H7_8_MASK, hi);
	f->four = (h9_11 == USSE2_FALU_H9_11_VAL_FOUR_A ||
		   h9_11 == USSE2_FALU_H9_11_VAL_FOUR_B) && k != FK_FFRC;
	f->acode = ((hi & USSE2_FALU_H12_FLAG) ? 1 : 0) |
		   ((hi & USSE2_FALU_H13_FLAG) ? 2 : 0) |
		   ((hi & USSE2_FALU_H14_FLAG) ? 4 : 0) |
		   ((hi & USSE2_FALU_H15_FLAG) ? 8 : 0);
	f->l15_17 = FIELD_GET(USSE2_FALU_L15_17_MASK, lo);
	f->l19_21 = FIELD_GET(USSE2_FALU_L19_21_MASK, lo);
	f->ak = pair_ireg(f->ab, f->first_a);
	f->bk = pair_ireg(f->sbb, f->first_b);
	f->lanes = f->four ? USSE2_FDP_LANES : USSE2_PAIR_LANES;
	f->sel[0] = f->l15_17;
	f->sel[1] = (bx ? 0 : USSE2_FALU_SEL_BIT0_FLAG) |
		    ((f->l19_21 & USSE2_FALU_L19_21_L19_FLAG) ?
		     USSE2_FALU_SEL_BIT1_FLAG : 0);
	f->sel[2] = ((f->l19_21 & USSE2_FALU_L19_21_L21_FLAG) ?
		     USSE2_FALU_SEL_BIT0_FLAG : 0) |
		    ((hi & USSE2_FALU_H2_FLAG) ? USSE2_FALU_SEL_BIT1_FLAG : 0);
	f->sel[3] = ((hi & USSE2_FALU_H18_FLAG) ? USSE2_FALU_SEL_BIT0_FLAG : 0) |
		    ((hi & USSE2_FALU_H21_FLAG) ? USSE2_FALU_SEL_BIT1_FLAG : 0);
	f->acodes_ok = f->acode < USSE2_FALU_ADDEND_CODE_BROADCASTS ||
		       fmad_code_four(f->acode, f->acodes);

	/* the pair form's reads, as run_falu() makes them, for the clash check */
	f->lane_clash = false;
	if (f->four)
		return;
	for (unsigned int l = 0; l < USSE2_PAIR_LANES; l++) {
		if (!(f->mask & BIT(l)))
			continue;
		if (f->ak < 0)
			reads[nreads++] = (struct falu_read){ l, f->ab, f->first_a +
							      (f->scalar_a ? f->a_lane : l) };
		if (f->bk < 0)
			reads[nreads++] = (struct falu_read){ l, f->sbb, f->first_b + f->sel[l] };
	}
	for (unsigned int i = 0; i < nreads; i++) {
		for (unsigned int l = 0; l < USSE2_PAIR_LANES; l++) {
			if (!(f->mask & BIT(l)) || l == reads[i].lane)
				continue;
			if (reads[i].bank == f->db &&
			    reads[i].reg == f->first_d + l)
				f->lane_clash = true;
		}
	}
}

static int run_falu(struct sgxemu *e, struct sgxemu_task *t, enum fkind k,
		    const struct falu_form *f)
{
	unsigned int ab = f->ab, sbb = f->sbb, db = f->db;
	unsigned int first_a = f->first_a, first_b = f->first_b, first_d = f->first_d;
	bool a_abs = f->a_abs, b_abs = f->b_abs, b_neg = f->b_neg;
	bool scalar_a = f->scalar_a, four = f->four;
	unsigned int a_lane = f->a_lane, mask = f->mask, acode = f->acode;
	unsigned int l15_17 = f->l15_17, l19_21 = f->l19_21;
	const unsigned int *sel = f->sel;
	int ak = f->ak, bk = f->bk;
	uint32_t out[USSE2_FDP_LANES];
	bool have[USSE2_FDP_LANES] = { false, false, false, false };
	unsigned int lanes = f->lanes;

	if (db == USSE2_PAIR_BANK_VAL_B3)
		return fail(e, "falu: a bank-3 destination in a pair-numbered slot is not modeled");
	if ((k == FK_FDSX || k == FK_FDSY) && !t->quad)
		return fail(e, "%s outside a pixel task's quad", k == FK_FDSX ? "fdsx" : "fdsy");
	if (k == FK_FOP7)
		return fail(e, "fop7 is not modeled: its meaning is unknown");

	if (l15_17 > USSE2_FALU_LANE_SEL_MAX ||
	    (l19_21 & USSE2_FALU_L19_21_L20_FLAG))
		return fail(e, "class 0x01 third select bits (l17, l20) are not modeled");

	for (unsigned int l = 0; l < lanes; l++) {
		double x, y;

		if (!four && !(mask & BIT(l)))
			continue;
		if (ak >= 0) {
			unsigned int al;

			if (acode < USSE2_FALU_ADDEND_CODE_BROADCASTS) {
				al = acode;
			} else {
				if (!f->acodes_ok)
					return fail(e, "class 0x01 addend code %u is not modeled",
						    acode);
				al = f->acodes[l];
			}
			x = f32_from_bits(t->iv[ak][al]);
		} else {
			unsigned int ra;

			if (l >= USSE2_PAIR_LANES && !scalar_a)
				return fail(e, "class 0x01 four lanes from a register run addend is not modeled");
			ra = first_a + (scalar_a ? a_lane : l);
			x = f32_from_bits(reg_get(e, t, ab, ra));
		}
		x = falu_mod(x, a_abs, false);

		if (bk >= 0) {
			y = f32_from_bits(t->iv[bk][sel[l]]);
		} else {
			unsigned int rb = first_b + sel[l];

			y = f32_from_bits(reg_get(e, t, sbb, rb));
		}
		y = falu_mod(y, b_abs, b_neg && k != FK_FADD && k != FK_FSUB);
		if (k == FK_FDSX || k == FK_FDSY) {
			/* coarse: the source's difference across the quad's first row (fdsx) or
			 * first column (fdsy), the right or lower pixel's less the upper-left
			 * one's (rows as in memory), the same for all four pixels
			 * (emulator probe 16, docs/porting/sgx544-emulator.md "Settled on the hardware") */
			unsigned int axis = k == FK_FDSX ? SGXEMU_QUAD_X_FLAG : SGXEMU_QUAD_Y_FLAG;
			unsigned int q00 = t->quad_idx & ~(SGXEMU_QUAD_X_FLAG | SGXEMU_QUAD_Y_FLAG);
			const struct sgxemu_task *n0 = t->quad->t[q00];
			const struct sgxemu_task *n1 = t->quad->t[q00 | axis];
			double v0, v1;

			if (!n0 || !n1 || n0->failed || n1->failed)
				return fail(e, "%s: a neighbor in the quad has no task", k == FK_FDSX ? "fdsx" : "fdsy");
			if (bk >= 0) {
				v0 = f32_from_bits(n0->iv[bk][sel[l]]);
				v1 = f32_from_bits(n1->iv[bk][sel[l]]);
			} else {
				v0 = f32_from_bits(reg_get(e, n0, sbb, first_b + sel[l]));
				v1 = f32_from_bits(reg_get(e, n1, sbb, first_b + sel[l]));
			}
			v0 = falu_mod(v0, b_abs, b_neg);
			v1 = falu_mod(v1, b_abs, b_neg);
			out[l] = f32_to_bits((float)(v1 - v0));
			have[l] = true;
			continue;
		}
		out[l] = f32_to_bits(falu_op(k, x, y));
		have[l] = true;
	}

	if (four) {
		int kd;

		if (db != USSE2_PAIR_BANK_VAL_R)
			return fail(e, "class 0x01 four lanes into a register that is not internal");
		kd = pair_ireg(db, first_d);
		if (kd < 0)
			return fail(e, "class 0x01 four lanes into a register that is not internal");
		t->dirty |= SGXEMU_TASK_DIRTY_IV_FLAG;
		for (unsigned int l = 0; l < USSE2_FDP_LANES; l++)
			t->iv[kd][l] = out[l];
		return SGXEMU_FLOAT_RAN;
	}

	/* a lane reading the register the other lane writes: not measured */
	if (f->lane_clash)
		return fail(e, "class 0x01 lane reads a register the other lane writes");
	for (unsigned int l = 0; l < USSE2_PAIR_LANES; l++)
		if (have[l])
			reg_set(t, db, first_d + l, out[l]);
	return SGXEMU_FLOAT_RAN;
}

/* ---- 0x06 fscalar -------------------------------------------------------- */

struct fscalar_form {
	unsigned int wmask, sb, db, op, src_reg, first_d;
};

static void decode_fscalar(uint32_t lo, uint32_t hi, struct fscalar_form *f)
{
	unsigned int sn = FIELD_GET(USSE2_FSCALAR_SRC_NUM_MASK, lo);
	unsigned int dn = FIELD_GET(USSE2_FSCALAR_DST_NUM_MASK, lo);

	f->wmask = FIELD_GET(USSE2_FSCALAR_WMASK_MASK, lo);
	f->sb = FIELD_GET(USSE2_FSCALAR_SRC_BANK_MASK, lo);
	f->db = FIELD_GET(USSE2_FSCALAR_DST_BANK_MASK, hi);
	f->op = FIELD_GET(USSE2_FSCALAR_OP_MASK, hi);
	f->src_reg = sn * USSE2_PAIR_REGS_PER_PAIR +
		     ((hi & USSE2_FSCALAR_SRC_LANE_FLAG) ? USSE2_PAIR_LANE1_REG : 0);
	f->first_d = dn * USSE2_PAIR_REGS_PER_PAIR;
}

/*
 * fexp2's result.  Of a negative integer whose magnitude has more than one bit set, the
 * hardware's is a hair short of the power of two: a level's size floor(size * 2^-l) in our
 * driver's seamless cube filter came out one texel less for l = 3, 5, 6 and 7, and not for
 * l = 1, 2 and 4 (a tablet run of our driver: GLES2 and GLES3 mipmap.cube.basic.linear_nearest,
 * projected.linear_nearest and bias.linear_linear, vertex.texturecubelod; the emulator's
 * images match the tablet's to within 3 with it, and differ in hundreds of pixels without).
 * By how much it is short is not measured: one unit in the last place here.  Past l = 7 the
 * rule (more than one bit) is a guess; exp2(2) = 4 exactly and exp2(0.5) = 0x3fb504f4 were
 * measured, see docs/porting/cores/usse2-isa.md
 */
#define FEXP2_SHORT_MAX_MAGNITUDE	126	/* past it the result is subnormal or zero */

static double fexp2_value(double x)
{
	double r = pow(2.0, x);
	double m = -x;

	if (x < 0.0 && m == floor(m) && m <= FEXP2_SHORT_MAX_MAGNITUDE) {
		unsigned int n = (unsigned int)m;

		if (n & (n - 1))
			r = nextafterf((float)r, 0.0f);
	}
	return r;
}

static int run_fscalar(struct sgxemu *e, struct sgxemu_task *t, const struct fscalar_form *f)
{
	unsigned int wmask = f->wmask, sb = f->sb, db = f->db, op = f->op;
	unsigned int src_reg = f->src_reg, first_d = f->first_d;
	double x, r;
	uint32_t v;

	if (db == USSE2_PAIR_BANK_VAL_B3)
		return fail(e, "fscalar: a bank-3 destination in a pair-numbered slot is not modeled");
	if (op == USSE2_FSCALAR_OP_VAL_RCP) {
		/* usse_sim's frcp branch reads the source and writes each lane
		 * in turn, so a lane whose source is the other lane's register
		 * sees the reciprocal it just wrote
		 */
		for (unsigned int l = 0; l < USSE2_PAIR_LANES; l++) {
			x = f32_from_bits(reg_get(e, t, sb, src_reg));
			r = (x == 0.0) ? INFINITY : 1.0 / x;
			if (lane_written(wmask, l))
				reg_set(t, db, first_d + l, f32_to_bits(r));
		}
		return SGXEMU_FLOAT_RAN;
	}
	x = f32_from_bits(reg_get(e, t, sb, src_reg));
	switch (op) {
	case USSE2_FSCALAR_OP_VAL_RSQ:
		/* rsq(-0) is -inf (hardware 2026-12-24, our ES 3.0 probe), rsq(+inf) 0 */
		r = (x == 0.0) ? copysign(INFINITY, x) : (x > 0.0) ? 1.0 / sqrt(x) : NAN;
		break;
	case USSE2_FSCALAR_OP_VAL_LOG2:
		r = (x > 0.0) ? log2(x) : (x == 0.0) ? -INFINITY : NAN;
		break;
	default:
		r = fexp2_value(x);
		break;
	}
	v = f32_to_bits(r);
	for (unsigned int l = 0; l < USSE2_PAIR_LANES; l++)
		if (lane_written(wmask, l))
			reg_set(t, db, first_d + l, v);
	return SGXEMU_FLOAT_RAN;
}

/* ---- 0x03 fdp, fmad4, fmul4, fadd4, c03 ---------------------------------- */

static const unsigned int fdp_border_lane[USSE2_FDP_BORDER_COUNT][USSE2_FDP_LANES] = {
	{ 0, 0, 0, 0 }, { 1, 1, 1, 1 }, { 2, 2, 2, 2 }, { 3, 3, 3, 3 },
	{ 0, 1, 2, 3 }, { 1, 2, 3, 3 }, { 0, 1, 2, 2 }, { 0, 0, 1, 2 },
	{ 0, 1, 0, 1 }, { 0, 1, 3, 2 }, { 2, 0, 1, 3 }, { 2, 3, 2, 3 },
	{ 1, 2, 0, 2 }, { 0, 0, 1, 1 }, { 0, 2, 3, 3 }, { 0, 1, 2, 0 },
};

/* fdp's fields; sel_bad: a select code past zero, the first of them sel_bad_val */
struct fdp_form {
	unsigned int ab, db, wmask, border, bi, first_a, first_d, nprod, sel_bad_val;
	unsigned int sel[USSE2_FDP_LANES];
	bool neg, a_abs, b_abs, sel_bad;
};

static void decode_fdp(uint32_t lo, uint32_t hi, enum fkind k, struct fdp_form *f)
{
	unsigned int an = FIELD_GET(USSE2_FDP_A_NUM_MASK, lo);
	unsigned int dn = FIELD_GET(USSE2_PAIR_DST_NUM_MASK, lo);

	f->ab = FIELD_GET(USSE2_FDP_A_BANK_MASK, lo);
	f->db = FIELD_GET(USSE2_PAIR_DST_BANK_MASK, hi);
	f->wmask = FIELD_GET(USSE2_FDP_WMASK_MASK, hi);
	f->sel[0] = FIELD_GET(USSE2_FDP_S0_MASK, lo);
	f->sel[1] = FIELD_GET(USSE2_FDP_S1_MASK, lo);
	f->sel[2] = FIELD_GET(USSE2_FDP_S2_MASK, lo);
	f->sel[3] = FIELD_GET(USSE2_FDP_S3_MASK, lo);
	f->border = FIELD_GET(USSE2_FDP_BORDER_MASK, lo);
	f->bi = (lo & USSE2_FDP_BI_FLAG) ? 1 : 0;
	f->neg = (hi & USSE2_FDP_NEG_FLAG) != 0;
	f->a_abs = (hi & USSE2_FDP_ABSA_FLAG) != 0;
	f->b_abs = (hi & USSE2_FDP_ABSB_FLAG) != 0;
	f->first_a = an * USSE2_PAIR_REGS_PER_PAIR;
	f->first_d = dn * USSE2_PAIR_REGS_PER_PAIR;
	f->nprod = k == FK_FDP4 ? USSE2_FDP_LANES : USSE2_FDP_LANES3;
	/* usse_sim parses all four selects of the text, even for fdp3 */
	f->sel_bad = false;
	f->sel_bad_val = 0;
	for (unsigned int i = 0; i < USSE2_FDP_LANES && !f->sel_bad; i++)
		if (f->sel[i] > USSE2_FDP_SEL_VAL_ZERO) {
			f->sel_bad = true;
			f->sel_bad_val = f->sel[i];
		}
}

static int run_fdp(struct sgxemu *e, struct sgxemu_task *t, const struct fdp_form *f)
{
	unsigned int ab = f->ab, db = f->db, wmask = f->wmask, border = f->border, bi = f->bi;
	const unsigned int *sel = f->sel;
	bool neg = f->neg, a_abs = f->a_abs, b_abs = f->b_abs;
	unsigned int first_a = f->first_a, first_d = f->first_d, nprod = f->nprod;
	double total = 0.0;
	uint32_t v;

	if (db == USSE2_PAIR_BANK_VAL_B3)
		return fail(e, "fdp: a bank-3 destination in a pair-numbered slot is not modeled");
	if (f->sel_bad)
		return fail(e, "fdp: A select code %u is not modeled", f->sel_bad_val);
	for (unsigned int i = 0; i < nprod; i++) {
		unsigned int code = sel[i];
		double x, y;

		/* a zero select's product is 0 times the other side's lane, so an infinite or NaN
		 * lane there makes the sum NaN (hardware 2026-12-24, our ES 3.0 probe: dot(vec2(inf, 1.5))
		 * is NaN, so normalize of an infinite x gives NaN where GL allows any y) */
		x = code == USSE2_FDP_SEL_VAL_ZERO ? 0.0 : f32_from_bits(reg_get(e, t, ab, first_a + code));
		if (a_abs)
			x = fabs(x);
		y = f32_from_bits(t->iv[bi][fdp_border_lane[border][i]]);
		if (b_abs)
			y = fabs(y);
		total += x * y;
	}
	if (neg)
		total = -total;
	v = f32_to_bits(total);
	for (unsigned int l = 0; l < USSE2_PAIR_LANES; l++)
		if (lane_written(wmask, l))
			reg_set(t, db, first_d + l, v);
	return SGXEMU_FLOAT_RAN;
}

/* an fmad4/fmul4/fadd4 operand: bank 0 r, 1 o, 2 pa, 3 b3_; an internal
 * register is written as r120 + 2n (pair 60-63) and mapped by pair_ireg()
 */
struct fmad_operand {
	int ireg;		/* internal register, or -1 */
	unsigned int bank;
	unsigned int first;
	bool absf;
};

static void fmad_operand_set(struct fmad_operand *o, unsigned int bank,
			     unsigned int pair, bool absf)
{
	unsigned int first = pair * USSE2_PAIR_REGS_PER_PAIR;

	o->absf = absf;
	o->ireg = pair_ireg(bank, first);
	o->bank = bank;
	o->first = first;
}

static double fmad_lane(const struct sgxemu *e, const struct sgxemu_task *t, const struct fmad_operand *o,
			const unsigned int *lanes, unsigned int l)
{
	double x;

	if (o->ireg >= 0)
		x = f32_from_bits(t->iv[o->ireg][lanes[l]]);
	else
		x = f32_from_bits(reg_get(e, t, o->bank, o->first + lanes[l]));
	return o->absf ? fabs(x) : x;
}

/* fmad4/fmul4/fadd4's fields; a_ok-c_ok: the operand's code is in its table */
struct fmad4_form {
	unsigned int db, wmask, h9_10, asw, bsw, csw, negc, first_d, nlanes;
	unsigned int codes_a[USSE2_FDP_LANES], codes_b[USSE2_FDP_LANES], codes_c[USSE2_FDP_LANES];
	bool four, neg_a, a_ok, b_ok, c_ok;
	struct fmad_operand oa, ob, oc;
};

static void decode_fmad4(uint32_t lo, uint32_t hi, enum fkind k, struct fmad4_form *f)
{
	unsigned int an = FIELD_GET(USSE2_FDP_A_NUM_MASK, lo);
	unsigned int ab = FIELD_GET(USSE2_FDP_A_BANK_MASK, lo);
	unsigned int dn = FIELD_GET(USSE2_PAIR_DST_NUM_MASK, lo);
	unsigned int bsel, csel, barc;
	bool abs_a = (hi & USSE2_FDP_ABSA_FLAG) != 0;
	bool abs_b = (hi & USSE2_FDP_ABSB_FLAG) != 0;

	f->db = FIELD_GET(USSE2_PAIR_DST_BANK_MASK, hi);
	f->wmask = FIELD_GET(USSE2_FDP_WMASK_MASK, hi);
	f->h9_10 = FIELD_GET(USSE2_FDP_C03_H9_10_MASK, hi);
	f->four = (k != FK_FMAD4) || (f->h9_10 == USSE2_FDP_C03_H9_10_VAL_FOUR);
	f->neg_a = (hi & USSE2_FDP_NEG_FLAG) != 0;
	f->first_d = dn * USSE2_PAIR_REGS_PER_PAIR;
	f->nlanes = f->four ? USSE2_FDP_LANES : USSE2_PAIR_LANES;
	fmad4_fields(lo, hi, &f->asw, &bsel, &f->bsw, &csel, &f->csw, &barc, &f->negc);

	/* the code tables: pair codes for fmad4's pair form, four-lane codes
	 * for its internal form and for fmul4/fadd4 (usse_sim fmad4)
	 */
	if (f->four) {
		f->a_ok = fmad_code_four(f->asw, f->codes_a);
		f->b_ok = fmad_code_four(f->bsw, f->codes_b);
		f->c_ok = fmad_code_four(f->csw, f->codes_c);
	} else {
		f->a_ok = fmad_code_pair(f->asw, f->codes_a);
		f->b_ok = fmad_code_pair(f->bsw, f->codes_b);
		f->c_ok = fmad_code_pair(f->csw, f->codes_c);
	}

	fmad_operand_set(&f->oa, ab, an, abs_a);
	f->ob.ireg = (int)bsel;
	f->ob.bank = USSE2_PAIR_BANK_VAL_R;
	f->ob.first = 0;
	f->ob.absf = abs_b;
	f->oc.ireg = (int)csel;
	f->oc.bank = USSE2_PAIR_BANK_VAL_R;
	f->oc.first = 0;
	f->oc.absf = barc != 0;
}

static int run_fmad4(struct sgxemu *e, struct sgxemu_task *t, enum fkind k,
		     const struct fmad4_form *f)
{
	unsigned int db = f->db, wmask = f->wmask, h9_10 = f->h9_10;
	unsigned int asw = f->asw, bsw = f->bsw, csw = f->csw, negc = f->negc;
	bool four = f->four, neg_a = f->neg_a;
	unsigned int first_d = f->first_d, nlanes = f->nlanes;
	const unsigned int *codes_a = f->codes_a, *codes_b = f->codes_b, *codes_c = f->codes_c;
	const struct fmad_operand *oa = &f->oa, *ob = &f->ob, *oc = &f->oc;
	uint32_t out[USSE2_FDP_LANES];

	if (db == USSE2_PAIR_BANK_VAL_B3)
		return fail(e, "class 0x03: a bank-3 destination in a pair-numbered slot is not modeled");

	if (four) {
		if (!f->a_ok)
			return fail(e, "class 0x03: A code %u is not modeled", asw);
		if (k != FK_FADD4 && !f->b_ok)
			return fail(e, "class 0x03: B code %u is not modeled", bsw);
		if (k != FK_FMUL4 && !f->c_ok)
			return fail(e, "class 0x03: C code %u is not modeled", csw);
	} else {
		if (!f->a_ok)
			return fail(e, "class 0x03: A code %u is not modeled", asw);
		if (!f->b_ok)
			return fail(e, "class 0x03: B code %u is not modeled", bsw);
		if (!f->c_ok)
			return fail(e, "class 0x03: C code %u is not modeled", csw);
	}

	if (k == FK_FMAD4) {
		for (unsigned int l = 0; l < nlanes; l++) {
			double x = fmad_lane(e, t, oa, codes_a, l);
			double y = fmad_lane(e, t, ob, codes_b, l);
			double p = f32_from_bits(f32_to_bits(x * y));
			double z = fmad_lane(e, t, oc, codes_c, l);

			if (neg_a)
				p = -p;
			if (negc)
				z = -z;
			out[l] = f32_to_bits(p + z);
		}
		if (four) {
			int kd = pair_ireg(db, first_d);

			if (db != USSE2_PAIR_BANK_VAL_R || kd < 0 ||
			    wmask != USSE2_WMASK_VAL_XY)
				return fail(e, "fmad4 four lanes into a register that is not internal (or with a partial mask)");
			t->dirty |= SGXEMU_TASK_DIRTY_IV_FLAG;
			for (unsigned int l = 0; l < USSE2_FDP_LANES; l++)
				t->iv[kd][l] = out[l];
		} else {
			for (unsigned int l = 0; l < USSE2_PAIR_LANES; l++)
				if (lane_written(wmask, l))
					reg_set(t, db, first_d + l, out[l]);
		}
		return SGXEMU_FLOAT_RAN;
	}

	/* fmul4 (A * B) and fadd4 (A + C): always four-lane codes, into an
	 * internal register, lanes x,y from the write mask and z,w from h9-10
	 */
	if (wmask == USSE2_WMASK_VAL_NONE)
		return fail(e, "%s write mask ._ is not modeled",
			    k == FK_FMUL4 ? "fmul4" : "fadd4");
	{
		int kd = pair_ireg(db, first_d);
		unsigned int mask = wmask |
				    FIELD_PREP(USSE2_FDP_LANE_MASK_ZW_MASK, h9_10);
		const struct fmad_operand *o2 = k == FK_FMUL4 ? ob : oc;
		const unsigned int *codes2 = k == FK_FMUL4 ? codes_b : codes_c;

		if (db != USSE2_PAIR_BANK_VAL_R || kd < 0)
			return fail(e, "%s into a register that is not internal",
				    k == FK_FMUL4 ? "fmul4" : "fadd4");
		for (unsigned int l = 0; l < USSE2_FDP_LANES; l++) {
			double x, y;

			if (!(mask & BIT(l)))
				continue;
			x = fmad_lane(e, t, oa, codes_a, l);
			if (neg_a)
				x = -x;
			y = fmad_lane(e, t, o2, codes2, l);
			if (k == FK_FMUL4)
				out[l] = f32_to_bits(x * y);
			else
				out[l] = f32_to_bits(x + (negc ? -y : y));
		}
		t->dirty |= SGXEMU_TASK_DIRTY_IV_FLAG;
		for (unsigned int l = 0; l < USSE2_FDP_LANES; l++)
			if (mask & BIT(l))
				t->iv[kd][l] = out[l];
	}
	return SGXEMU_FLOAT_RAN;
}

/* ---- 0x08 pck, vmov, movi ------------------------------------------------ */

static uint32_t move_src_get(const struct sgxemu *e, const struct sgxemu_task *t, unsigned int bank,
			     unsigned int idx)
{
	if (idx >= USSE2_TEMPS)
		return 0;
	return reg_get(e, t, bank, idx);
}

struct pck_form {
	unsigned int dn, db, mask, xb, zn, zb, xfirst, zfirst, fmt;
	unsigned int sw[USSE2_MOVE_LANES];
};

static void decode_pck(uint32_t lo, uint32_t hi, struct pck_form *f)
{
	unsigned int xn = FIELD_GET(USSE2_MOVE_SXY_NUM_MASK, lo);

	f->dn = FIELD_GET(USSE2_MOVE_DST_NUM_MASK, lo);
	f->db = FIELD_GET(USSE2_MOVE_DST_BANK_MASK, hi);
	f->mask = FIELD_GET(USSE2_MOVE_MASK_MASK, hi);
	f->xb = FIELD_GET(USSE2_MOVE_SXY_BANK_MASK, lo);
	f->zn = FIELD_GET(USSE2_MOVE_SZW_NUM_MASK, lo);
	f->zb = FIELD_GET(USSE2_MOVE_SZW_BANK_MASK, lo);
	f->sw[0] = ((lo & USSE2_MOVE_SEL0_LO_FLAG) ? 1 : 0) |
		   ((lo & USSE2_MOVE_SEL0_HI_FLAG) ? 2 : 0);
	f->sw[1] = FIELD_GET(USSE2_MOVE_SEL1_MASK, lo);
	f->sw[2] = FIELD_GET(USSE2_MOVE_SEL2_MASK, lo);
	f->sw[3] = FIELD_GET(USSE2_MOVE_SEL3_MASK, lo);
	f->xfirst = xn * USSE2_PAIR_REGS_PER_PAIR;
	f->zfirst = f->zn * USSE2_PAIR_REGS_PER_PAIR;
	f->fmt = FIELD_GET(USSE2_MOVE_H9_11_MASK, hi);
}

static int run_pck(struct sgxemu *e, struct sgxemu_task *t, const struct pck_form *f)
{
	unsigned int dn = f->dn, db = f->db, mask = f->mask, xb = f->xb, zn = f->zn, zb = f->zb;
	const unsigned int *sw = f->sw;
	unsigned int xfirst = f->xfirst, zfirst = f->zfirst;

	if (db == USSE2_MOVE_DST_BANK_VAL_B3)
		return fail(e, "pck: a bank-3 destination is not modeled");

	if (mask != USSE2_MOVE_MASK_VAL_XYZW) {
		/* class 0x08's format conversion move (usse_sim conv_pck):
		 * the destination has a lane suffix, and h9-11 names the source
		 * format: 0 a U8 byte, 5 an F16 half.
		 */
		unsigned int fmt = f->fmt;
		unsigned int dst_reg, ch = sw[0], second;
		uint32_t v;
		double x;

		if (mask == USSE2_WMASK_VAL_X)
			dst_reg = dn;
		else if (mask == USSE2_WMASK_VAL_Y)
			dst_reg = dn + 1;
		else
			return fail(e, "pck conversion write mask %u is not modeled", mask);
		second = zn % USSE2_LANES_PER_PAIR;	/* the second pair's number, mod 2 */
		/* usse_sim reads h9_11 from the text with default "0"; the
		 * usual value 6 is not printed, so it is the U8 form there
		 */
		if (fmt == USSE2_MOVE_H9_11_VAL_U8 ||
		    fmt == USSE2_MOVE_H9_11_VAL_USUAL) {
			v = move_src_get(e, t, xb, xfirst + ch / USSE2_LANES_PER_PAIR);
			x = (double)((v >> (USSE2_U8_BITS *
					    (ch % USSE2_LANES_PER_PAIR +
					     USSE2_LANES_PER_PAIR * second))) &
				     USSE2_U8_MASK) / USSE2_U8_DIVISOR;
		} else if (fmt == USSE2_MOVE_H9_11_VAL_F16) {
			v = move_src_get(e, t, xb, xfirst + second);
			x = f16_from_bits((uint16_t)((v >>
				 (USSE2_F16_BITS * (ch % USSE2_LANES_PER_PAIR))) &
				 USSE2_F16_MASK));
		} else {
			return fail(e, "pck conversion format h9_11=%u is not modeled", fmt);
		}
		reg_set(t, db, dst_reg, f32_to_bits(x));
		return SGXEMU_FLOAT_RAN;
	}

	/* the color pack: four floats to 8-bit unorm, lane 0 in the low byte */
	{
		uint32_t lanes[USSE2_MOVE_LANES], out = 0;

		lanes[0] = move_src_get(e, t, xb, xfirst);
		lanes[1] = move_src_get(e, t, xb, xfirst + USSE2_PAIR_LANE1_REG);
		lanes[2] = move_src_get(e, t, zb, zfirst);
		lanes[3] = move_src_get(e, t, zb, zfirst + USSE2_PAIR_LANE1_REG);
		for (unsigned int k = 0; k < USSE2_MOVE_LANES; k++) {
			double x = f32_from_bits(lanes[sw[k]]);
			unsigned int u;

			if (!isfinite(x)) {
				u = 0;
			} else {
				double scaled = floor(x * USSE2_U8_DIVISOR +
						      USSE2_U8_ROUND);

				if (scaled < 0.0)
					u = 0;
				else if (scaled > USSE2_U8_MAX_VAL)
					u = USSE2_U8_MAX_VAL;
				else
					u = (unsigned int)scaled;
			}
			out |= u << (USSE2_U8_BITS * k);
		}
		reg_set(t, db, dn, out);
	}
	return SGXEMU_FLOAT_RAN;
}

static int exec_movi(struct sgxemu *e, struct sgxemu_task *t, uint32_t lo,
		     uint32_t hi)
{
	unsigned int dn = FIELD_GET(USSE2_MOVE_DST_NUM_MASK, lo);
	unsigned int mask = FIELD_GET(USSE2_MOVE_MASK_MASK, hi);
	unsigned int xn = FIELD_GET(USSE2_MOVE_SXY_NUM_MASK, lo);
	unsigned int xb = FIELD_GET(USSE2_MOVE_SXY_BANK_MASK, lo);
	unsigned int zn = FIELD_GET(USSE2_MOVE_SZW_NUM_MASK, lo);
	unsigned int zb = FIELD_GET(USSE2_MOVE_SZW_BANK_MASK, lo);
	unsigned int sw[USSE2_MOVE_LANES] = {
		((lo & USSE2_MOVE_SEL0_LO_FLAG) ? 1 : 0) |
		((lo & USSE2_MOVE_SEL0_HI_FLAG) ? 2 : 0),
		FIELD_GET(USSE2_MOVE_SEL1_MASK, lo),
		FIELD_GET(USSE2_MOVE_SEL2_MASK, lo),
		FIELD_GET(USSE2_MOVE_SEL3_MASK, lo),
	};
	unsigned int xfirst = xn * USSE2_PAIR_REGS_PER_PAIR;
	unsigned int zfirst = zn * USSE2_PAIR_REGS_PER_PAIR;
	unsigned int idx = dn - USSE2_MOVE_MOVI_DST_FIRST;
	uint32_t lanes[USSE2_MOVE_LANES];

	if (idx >= SGXEMU_USSE_IREGS)
		return fail(e, "movi: destination is not an internal register");
	lanes[0] = move_src_get(e, t, xb, xfirst);
	lanes[1] = move_src_get(e, t, xb, xfirst + USSE2_PAIR_LANE1_REG);
	lanes[2] = move_src_get(e, t, zb, zfirst);
	lanes[3] = move_src_get(e, t, zb, zfirst + USSE2_PAIR_LANE1_REG);
	for (unsigned int k = 0; k < USSE2_MOVE_LANES; k++) {
		if (!(mask & BIT(k)))
			continue;
		t->iv[idx][k] = lanes[sw[k]];
		t->dirty |= SGXEMU_TASK_DIRTY_IV_FLAG;
	}
	return SGXEMU_FLOAT_RAN;
}

/* ---- 0x1c smp ------------------------------------------------------------ */

/*
 * smp's operands (usse2-isa.md "0x1c, dependent reads" and "0x1c on hardware"): the
 * coordinate a pair number (F32 lanes, or with cfmt F16 both halves in its first
 * register), the four texture words at a pair number, the lod source a register, and
 * the destination a register number. h12-15 is the return form.
 */
#define USSE2_SMP_RET_VAL_U8		0x0
#define USSE2_SMP_RET_VAL_F16		0x8
#define USSE2_SMP_RET_VAL_F32		0xc
#define USSE2_SMP_STATE_WORDS		4
#define USSE2_SMP_HALF_BITS		16
#define USSE2_SMP_HALF_MASK		GENMASK(15, 0)

static bool smp_src0(const struct sgxemu *e, const struct sgxemu_task *t, unsigned int bank,
		     unsigned int idx, uint32_t *v)
{
	switch (bank) {
	case USSE2_SMP_SRC0_BANK_VAL_R:
		*v = t->r[idx % USSE2_TEMPS];
		return true;
	case USSE2_SMP_SRC0_BANK_VAL_PA:
		*v = t->pa[idx % USSE2_TEMPS];
		return true;
	case USSE2_SMP_SRC0_BANK_VAL_O:
		*v = t->o[idx % SGXEMU_USSE_OUTPUTS];
		return true;
	case USSE2_SMP_SRC0_BANK_VAL_SA:
		*v = e->sa[t->core][idx % USSE2_TEMPS];
		return true;
	}
	return false;
}

static bool smp_src(const struct sgxemu *e, const struct sgxemu_task *t, unsigned int bank,
		    unsigned int idx, uint32_t *v)
{
	switch (bank) {
	case USSE2_SMP_SRC_BANK_VAL_R:
		*v = t->r[idx % USSE2_TEMPS];
		return true;
	case USSE2_SMP_SRC_BANK_VAL_O:
		*v = t->o[idx % SGXEMU_USSE_OUTPUTS];
		return true;
	case USSE2_SMP_SRC_BANK_VAL_PA:
		*v = t->pa[idx % USSE2_TEMPS];
		return true;
	case USSE2_SMP_SRC_BANK_VAL_SA:
		*v = e->sa[t->core][idx % USSE2_TEMPS];
		return true;
	}
	return false;
}

static float f32_of(uint32_t u)
{
	float f;

	memcpy(&f, &u, sizeof(f));
	return f;
}

/*
 * An smp's coordinate in task @t: 2D two F32 registers or one of F16 halves; a cube's
 * direction three F32 registers or two of halves (usse2-isa.md "The cube read"). In bank r,
 * 124-127 name i0-i3, whose lanes are the run. False with the reason in sgxemu_fail.
 */
static bool smp_coord(struct sgxemu *e, const struct sgxemu_task *t, uint32_t lo, uint32_t hi,
		      float c[SGXEMU_QUAD_COORD_COMPS])
{
	unsigned int cn = FIELD_GET(USSE2_SMP_COORD_NUM_MASK, lo);
	unsigned int cbank = ((hi & USSE2_SMP_COORD_BANK0_FLAG) ? 1 : 0) |
			     ((hi & USSE2_SMP_COORD_BANK1_FLAG) ? USSE2_SMP_COORD_BANK_HIGH_FLAG : 0);
	unsigned int cfmt = FIELD_GET(USSE2_SMP_CFMT_MASK, hi);
	bool cube = FIELD_GET(USSE2_SMP_DIM_MASK, hi) == USSE2_SMP_DIM_VAL_3D;
	uint32_t cw[USSE2_SMP_COORD_WORDS_MAX] = { 0 };
	unsigned int cwords = cfmt == USSE2_SMP_CFMT_VAL_F16 ? (cube ? USSE2_SMP_CUBE_F16_WORDS : 1) :
							     (cube ? USSE2_SMP_CUBE_F32_WORDS : 2);

	for (unsigned int k = 0; k < cwords; k++) {
		if (cbank == USSE2_SMP_SRC0_BANK_VAL_R && cn >= USSE2_SMP_SRC0_IREG_FIRST) {
			cw[k] = t->iv[(cn - USSE2_SMP_SRC0_IREG_FIRST) % SGXEMU_USSE_IREGS][k];
			continue;
		}
		if (!smp_src0(e, t, cbank, USSE2_PAIR_REGS_PER_PAIR * cn + k, &cw[k])) {
			fail(e, "smp: the coordinate's bank %u is not modeled", cbank);
			return false;
		}
	}
	switch (cfmt) {
	case USSE2_SMP_CFMT_VAL_NONE:
		c[0] = f32_of(cw[0]);
		c[1] = f32_of(cw[1]);
		c[2] = f32_of(cw[2]);
		return true;
	case USSE2_SMP_CFMT_VAL_F16:
		c[0] = (float)f16_from_bits((uint16_t)(cw[0] & USSE2_SMP_HALF_MASK));
		c[1] = (float)f16_from_bits((uint16_t)(cw[0] >> USSE2_SMP_HALF_BITS));
		c[2] = (float)f16_from_bits((uint16_t)(cw[1] & USSE2_SMP_HALF_MASK));
		return true;
	}
	fail(e, "smp: coordinate format %u is not modeled", cfmt);
	return false;
}

/*
 * The coordinate quad neighbor @j had at the sample @t runs now: read live if @j has not
 * run it yet in this step, else as @j recorded it. False if @j is elsewhere in the program.
 */
static bool smp_neighbor(struct sgxemu *e, const struct sgxemu_task *t, unsigned int j,
			  uint32_t lo, uint32_t hi, float c[SGXEMU_QUAD_COORD_COMPS])
{
	const struct sgxemu_quad *q = t->quad;
	const struct sgxemu_task *n = q->t[j];

	if (j == t->quad_idx) {
		memcpy(c, q->coord[j], sizeof(q->coord[j]));
		return true;
	}
	if (!n || n->failed)
		return false;
	if (n->pc == t->pc)
		return smp_coord(e, n, lo, hi, c);
	if (q->has[j] && q->smp_pc[j] == t->pc) {
		memcpy(c, q->coord[j], sizeof(q->coord[j]));
		return true;
	}
	return false;
}

/*
 * A pixel sample's state words: the 2 x 2's, from its first covered pixel in memory order
 * (hardware, the tablet's images of dEQP-GLES3 2d_array.combinations.
 * nearest_mipmap_linear_linear_mirror_repeat and linear_mipmap_linear_linear_repeat_mirror,
 * our driver: a read whose layer's state differs between the pixels of a 2 x 2 gave the lone
 * pixel of the other layer, the 2 x 2's first in memory, the next pixel's layer; with this rule
 * the emulator's images of their sections are the tablet's at every pixel but on the triangle
 * seam, where either layer passes). A helper's own; a pixel's own where the first one's state
 * is not to be had (it has gone elsewhere, a branch). Each task's state is kept for the others.
 */
_Static_assert(SGXEMU_QUAD_STATE_WORDS == USSE2_SMP_STATE_WORDS, "a quad's kept state words");

static bool smp_state(struct sgxemu *e, struct sgxemu_task *t, unsigned int bank, unsigned int n,
		      uint32_t words[USSE2_SMP_STATE_WORDS])
{
	struct sgxemu_quad *q = t->quad;
	const struct sgxemu_task *src = t;
	bool kept = false;

	if (q && t->pix && q->covered[t->quad_idx]) {
		unsigned int f = 0;

		while (f < SGXEMU_QUAD_TASKS && !q->covered[f])
			f++;
		if (f < t->quad_idx && q->t[f] && !q->t[f]->failed) {
			if (q->t[f]->pc == t->pc)
				src = q->t[f];
			else if (q->has_state[f] && q->state_pc[f] == t->pc)
				kept = true;
		}
		if (kept)
			memcpy(words, q->state[f], sizeof(uint32_t) * USSE2_SMP_STATE_WORDS);
	}
	if (!kept)
		for (unsigned int k = 0; k < USSE2_SMP_STATE_WORDS; k++)
			if (!smp_src(e, src, bank, USSE2_PAIR_REGS_PER_PAIR * n + k, &words[k]))
				return false;
	if (q) {
		/* (its own words, for the ones after it) */
		for (unsigned int k = 0; k < USSE2_SMP_STATE_WORDS; k++)
			if (!smp_src(e, t, bank, USSE2_PAIR_REGS_PER_PAIR * n + k, &q->state[t->quad_idx][k]))
				return false;
		q->state_pc[t->quad_idx] = t->pc;
		q->has_state[t->quad_idx] = true;
	}
	return true;
}

/* a sample's derivatives from its quad (the rows' and columns' differences, as the
 * iterated reads take them); false when a neighbor's coordinate is not to be had */
static bool smp_derivs(struct sgxemu *e, struct sgxemu_task *t, uint32_t lo, uint32_t hi,
		       struct sgxemu_tex_coord *tc)
{
	unsigned int i = t->quad_idx;
	float x0[SGXEMU_QUAD_COORD_COMPS], x1[SGXEMU_QUAD_COORD_COMPS];
	float y0[SGXEMU_QUAD_COORD_COMPS], y1[SGXEMU_QUAD_COORD_COMPS];

	if (!t->quad)
		return false;
	if (!smp_neighbor(e, t, i & ~SGXEMU_QUAD_X_FLAG, lo, hi, x0) ||
	    !smp_neighbor(e, t, i | SGXEMU_QUAD_X_FLAG, lo, hi, x1) ||
	    !smp_neighbor(e, t, i & ~SGXEMU_QUAD_Y_FLAG, lo, hi, y0) ||
	    !smp_neighbor(e, t, i | SGXEMU_QUAD_Y_FLAG, lo, hi, y1))
		return false;
	tc->dudx = x1[0] - x0[0];
	tc->dvdx = x1[1] - x0[1];
	tc->drdx = x1[2] - x0[2];
	tc->dudy = y1[0] - y0[0];
	tc->dvdy = y1[1] - y0[1];
	tc->drdy = y1[2] - y0[2];
	if (tc->cube) {
		unsigned int q00 = i & ~(SGXEMU_QUAD_X_FLAG | SGXEMU_QUAD_Y_FLAG);

		if (!smp_neighbor(e, t, q00, lo, hi, tc->dir00) ||
		    !smp_neighbor(e, t, q00 | SGXEMU_QUAD_X_FLAG, lo, hi, tc->dir10) ||
		    !smp_neighbor(e, t, q00 | SGXEMU_QUAD_Y_FLAG, lo, hi, tc->dir01))
			return false;
		tc->quad_dirs = true;
	}
	return true;
}

static int smp_run(struct sgxemu *e, struct sgxemu_task *t, uint32_t lo, uint32_t hi)
{
	unsigned int s2n = FIELD_GET(USSE2_SMP_S2_NUM_MASK, lo);
	unsigned int s1n = FIELD_GET(USSE2_SMP_S1_NUM_MASK, lo);
	unsigned int dn = FIELD_GET(USSE2_SMP_DST_NUM_MASK, lo);
	unsigned int s1bank = FIELD_GET(USSE2_SMP_S1_BANK_MASK, lo) |
			      ((hi & USSE2_SMP_S1_EXT_FLAG) ? USSE2_SMP_SRC_BANK_EXT_FLAG : 0);
	unsigned int s2bank = FIELD_GET(USSE2_SMP_S2_BANK_MASK, lo) |
			      ((hi & USSE2_SMP_S2_EXT_FLAG) ? USSE2_SMP_SRC_BANK_EXT_FLAG : 0);
	unsigned int lod = FIELD_GET(USSE2_SMP_LOD_MASK, hi);
	unsigned int dim = FIELD_GET(USSE2_SMP_DIM_MASK, hi);
	unsigned int ret = FIELD_GET(USSE2_SMP_H12_15_MASK, hi), regs;
	uint32_t words[USSE2_SMP_STATE_WORDS], out[SGXEMU_TEX_RET_F32_REGS];
	struct sgxemu_tex_coord tc;
	float ch[SGXEMU_TEX_CHANNELS];

	bool cube = dim == USSE2_SMP_DIM_VAL_3D;

	if (dim != USSE2_SMP_DIM_VAL_2D && !cube)
		return fail(e, "smp: a 1d read is not modeled yet");
	if (!t->pix && !t->ta)
		return fail(e, "smp: a read outside a pixel or vertex task is not modeled");
	switch (ret) {
	case USSE2_SMP_RET_VAL_U8:
		regs = SGXEMU_TEX_RET_U8_REGS;
		break;
	case USSE2_SMP_RET_VAL_F16:
		regs = SGXEMU_TEX_RET_F16_REGS;
		break;
	case USSE2_SMP_RET_VAL_F32:
		regs = SGXEMU_TEX_RET_F32_REGS;
		break;
	default:
		return fail(e, "smp: return form 0x%x (h12-15) is not known", ret);
	}
	if (!smp_state(e, t, s1bank, s1n, words))
		return fail(e, "smp: the texture words' bank %u is not modeled", s1bank);
	memset(&tc, 0, sizeof(tc));
	{
		float c[SGXEMU_QUAD_COORD_COMPS];

		if (!smp_coord(e, t, lo, hi, c))
			return SGXEMU_FLOAT_FAILED;
		tc.u = c[0];
		tc.v = c[1];
		tc.r = c[2];
		if (t->quad) {
			memcpy(t->quad->coord[t->quad_idx], c, sizeof(c));
			t->quad->smp_pc[t->quad_idx] = t->pc;
			t->quad->has[t->quad_idx] = true;
		}
	}
	tc.cube = cube;
	/* model: a vertex task's read has no derivatives, so without a level it reads level 0
	 * (GL ES: a vertex shader's texture2D samples the base level) */
	tc.vertex = !t->pix;
	if (lod != USSE2_SMP_LOD_VAL_NONE) {
		uint32_t l;

		if (lod == USSE2_SMP_LOD_VAL_GRAD)
			return fail(e, "smp: gradients are not modeled yet");
		if (!smp_src(e, t, s2bank, USSE2_PAIR_REGS_PER_PAIR * s2n, &l))
			return fail(e, "smp: the lod source's bank %u is not modeled", s2bank);
		if (lod == USSE2_SMP_LOD_VAL_LOD) {
			tc.lod_known = true;
			tc.lod = f32_of(l);
		} else {
			tc.bias = f32_of(l);
		}
	}
	/* the quad's differences; model: a task whose quad has gone elsewhere (a branch) samples
	 * level 0 */
	if (!tc.lod_known)
		tc.derivs = smp_derivs(e, t, lo, hi, &tc);
	if (sgxemu_tex544_sample(e, t->core, words, &tc, ch))
		return SGXEMU_FLOAT_FAILED;
	sgxemu_tex544_put(words, ch, regs, out);
	for (unsigned int k = 0; k < regs; k++) {
		if (hi & USSE2_SMP_DST_BANK_FLAG) {
			t->pa[(dn + k) % USSE2_TEMPS] = out[k];
			t->dirty |= sgxemu_task_dirty_pa((dn + k) % USSE2_TEMPS);
		} else {
			t->r[(dn + k) % USSE2_TEMPS] = out[k];
			t->dirty |= sgxemu_task_dirty_r((dn + k) % USSE2_TEMPS);
		}
	}
	return SGXEMU_FLOAT_RAN;
}

static int exec_smp(struct sgxemu *e, struct sgxemu_task *t, uint32_t lo,
		    uint32_t hi)
{
	unsigned int pred = FIELD_GET(USSE2_SMP_PRED_MASK, hi);
	bool run;

	switch (pred) {
	case USSE2_SMP_PRED_VAL_NONE:
		run = true;
		break;
	case USSE2_SMP_PRED_VAL_P0:
	case USSE2_SMP_PRED_VAL_P1:
	case USSE2_SMP_PRED_VAL_P2:
	case USSE2_SMP_PRED_VAL_P3:
		run = t->p[pred - USSE2_SMP_PRED_VAL_P0];
		break;
	case USSE2_SMP_PRED_VAL_NOT_P0:
		run = !t->p[0];
		break;
	case USSE2_SMP_PRED_VAL_NOT_P1:
		run = !t->p[1];
		break;
	default:
		return fail(e, "predicate pn is not modeled");
	}
	if (!run)
		return SGXEMU_FLOAT_RAN;
	return smp_run(e, t, lo, hi);
}

/* a float-class word decoded: its kind, the word, and the split classes' fields */
struct float_form {
	enum fkind k;
	uint32_t lo, hi;
	union {
		struct fma_form fma;
		struct falu_form falu;
		struct fscalar_form fscalar;
		struct fdp_form fdp;
		struct fmad4_form fmad4;
		struct pck_form pck;
	};
};

/* sgxemu_int.h's storage, seen as the form it holds */
union float_form_view {
	struct sgxemu_float_form pub;
	struct float_form f;
};

_Static_assert(sizeof(struct float_form) <= sizeof(struct sgxemu_float_form),
	       "SGXEMU_FLOAT_FORM_WORDS is too small for struct float_form");

bool sgxemu_usse2_float_decode(uint64_t w, struct sgxemu_float_form *pub)
{
	struct float_form *f = &((union float_form_view *)pub)->f;

	f->lo = (uint32_t)w;
	f->hi = (uint32_t)(w >> USSE2_WORD_LOW_BITS);
	f->k = classify(f->lo, f->hi);
	switch (f->k) {
	case FK_NONE:
		return false;
	case FK_FMA:
		decode_fma(f->lo, f->hi, &f->fma);
		break;
	case FK_FMUL:
	case FK_FADD:
	case FK_FSUB:
	case FK_FFRC:
	case FK_FDSX:
	case FK_FDSY:
	case FK_FMIN:
	case FK_FMAX:
	case FK_FOP7:
		decode_falu(f->lo, f->hi, f->k, &f->falu);
		break;
	case FK_FSCALAR:
		decode_fscalar(f->lo, f->hi, &f->fscalar);
		break;
	case FK_FDP3:
	case FK_FDP4:
		decode_fdp(f->lo, f->hi, f->k, &f->fdp);
		break;
	case FK_FMAD4:
	case FK_FMUL4:
	case FK_FADD4:
		decode_fmad4(f->lo, f->hi, f->k, &f->fmad4);
		break;
	case FK_PCK:
		decode_pck(f->lo, f->hi, &f->pck);
		break;
	default:	/* run from the word itself */
		break;
	}
	return true;
}

/* the class 0x07 word the hardware has run (USSE2_MOVE07_*_RAW_VEC4_COPY); others fail */
static int run_move07(struct sgxemu *e, struct sgxemu_task *t, uint32_t lo, uint32_t hi)
{
	unsigned int slot = FIELD_GET(USSE2_MOVE07_SLOT_MASK, lo);
	uint32_t shape = lo & ~USSE2_MOVE07_SLOT_MASK;

	if (shape == USSE2_MOVE07_LO_RAW_VEC4_COPY && hi == USSE2_MOVE07_HI_RAW_VEC4_COPY) {
		uint32_t v[USSE2_MOVE07_SLOT_OUTPUTS];

		for (unsigned int k = 0; k < USSE2_MOVE07_SLOT_OUTPUTS; k++)
			v[k] = reg_get(e, t, USSE2_PAIR_BANK_VAL_PA, USSE2_MOVE07_COPY_FIRST_PA + k);
		for (unsigned int k = 0; k < USSE2_MOVE07_SLOT_OUTPUTS; k++)
			reg_set(t, USSE2_PAIR_BANK_VAL_O, slot * USSE2_MOVE07_SLOT_OUTPUTS + k, v[k]);
		return SGXEMU_FLOAT_RAN;
	}
	return fail(e, "move: the source register is not in the word, so it is not modeled");
}

int sgxemu_usse2_float_run(struct sgxemu *e, struct sgxemu_task *t,
			   const struct sgxemu_float_form *pub)
{
	const struct float_form *f = &((const union float_form_view *)pub)->f;
	uint32_t lo = f->lo, hi = f->hi;

	switch (f->k) {
	case FK_NONE:
		return SGXEMU_FLOAT_NOT_MINE;
	case FK_FMA:
		return run_fma(e, t, &f->fma);
	case FK_FMUL:
	case FK_FADD:
	case FK_FSUB:
	case FK_FFRC:
	case FK_FDSX:
	case FK_FDSY:
	case FK_FMIN:
	case FK_FMAX:
	case FK_FOP7:
		return run_falu(e, t, f->k, &f->falu);
	case FK_FSCALAR:
		return run_fscalar(e, t, &f->fscalar);
	case FK_FDP3:
	case FK_FDP4:
		return run_fdp(e, t, &f->fdp);
	case FK_FMAD4:
	case FK_FMUL4:
	case FK_FADD4:
		return run_fmad4(e, t, f->k, &f->fmad4);
	case FK_C03:
		return fail(e, "c03 width %u is not modeled",
			    FIELD_GET(USSE2_FDP_WIDTH_MASK, hi));
	case FK_SEL:
		return fail(e, "sel: the value operands are not decoded, so it is not modeled");
	case FK_MOVE07:
		return run_move07(e, t, lo, hi);
	case FK_PCK:
		return run_pck(e, t, &f->pck);
	case FK_VMOV:
		return fail(e, "vmov: the move to a register is not modeled");
	case FK_MOVI:
		return exec_movi(e, t, lo, hi);
	case FK_SMP:
		return exec_smp(e, t, lo, hi);
	}
	return SGXEMU_FLOAT_NOT_MINE;
}

int sgxemu_usse2_float_exec(struct sgxemu *e, struct sgxemu_task *t, uint64_t w)
{
	struct sgxemu_float_form f;

	if (!sgxemu_usse2_float_decode(w, &f))
		return SGXEMU_FLOAT_NOT_MINE;
	return sgxemu_usse2_float_run(e, t, &f);
}
