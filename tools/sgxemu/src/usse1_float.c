// SPDX-License-Identifier: MIT
/* Copyright © 2026 Joseph Telaak */

/*
 * The USSE1's float, pack, efo, lowp and dual-issue classes: hw 00-04 and 06 (the float
 * classes), hw 01 (the scalar functions), 07 (efo), 08 (pck), 10-13, 18 and 19 (the lowp
 * color classes) and 1b (fdual). Encodings and text are mesa/src/sgx/isa/sgx.xml's; what
 * each does is docs/ISA.md's ("Float, moves and dual issue", "hw 08: pck", "Integer,
 * fixed-point and multi-unit ops"). usse1.c calls _exec for every word and _format to print.
 *
 * Model notes (each marked model: where it is decided):
 *  - f32 inputs and results flush denormals to zero (the movc results of hwt_p2); each
 *    product and sum rounds to f32 (fmad is not fused, hwt_p7);
 *  - frcp and fsqrt are correctly rounded (frcp is, hwt_int); frsq, flog2, fexp2, fsin and
 *    fcos are libm's, as the docs give no accuracy;
 *  - hw 1 with rcnt clear and mask 0 writes iteration 0, as mask 1 does: the corpus's
 *    scalar words (frcp pa9, pa9 [f16 chan=1 f16d], frsq o1, i2) have mask 0 and must
 *    write, though ISA.md records hwt_p3's mask=0 as writing nothing;
 *  - a predicated-off word with [end] still ends the task;
 *  - fdsx/fdsy are coarse: the row and column of the quad's pixel at even x, odd y (ISA.md
 *    "Derivatives"), the far pixel's src1 less that pixel's; src2 is ignored (the compiler
 *    writes x twice); outside a quad they give 0;
 *  - the lowp classes work in signed 1/255 units: a U8 lane is its byte, a C10 lane its
 *    10-bit channel (alpha channel 0), products round to nearest, a U8 result clamps to
 *    0-255 and a C10 one to -512..511;
 *  - forms the docs leave open fail with "not modeled": fdpc, fddpc, sop3 arev, sop3l,
 *    lrp1, sop3x, dot's alpha ops, the k18/k19/x4/x5/x7 selects, fpma sat, efo f3_10,
 *    pck's o8, the ima32 and fmad16 halves of fdual.
 */
#include <float.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "usse1.h"

/* ---- fields of the float classes (hw 0, 2, 3, 4) ------------------------ */

#define FL_SUBOP_LO		USSE1_H(9)
#define FL_SUBOP_HI		USSE1_H(10)
#define FL_S2NEG_POS		USSE1_H(3)
#define FL_S2ABS_POS		USSE1_H(4)
#define FL_S1NEG_POS		USSE1_H(5)
#define FL_S1ABS_POS		USSE1_H(6)
#define FL_S0ABS_POS		USSE1_H(7)
#define FL_INC2_POS		USSE1_H(8)
#define FL_RPT_LO		USSE1_H(12)
#define FL_RPT_HI		USSE1_H(13)
#define FL_INC1_POS		USSE1_H(14)
#define FL_INC0_POS		USSE1_H(15)
#define FL_MOE_POS		USSE1_H(21)
#define   FL0_SUBOP_VAL_FMAD		0
#define   FL0_SUBOP_VAL_FADM		1
#define   FL0_SUBOP_VAL_FMSA		2
#define   FL0_SUBOP_VAL_FSUBFLR		3
#define   FL2_SUBOP_VAL_FDP		0
#define   FL2_SUBOP_VAL_FDDP		1
#define   FL2_SUBOP_VAL_FDDPC		2
#define   FL3_SUBOP_VAL_FMAXMIN		0
#define   FL3_SUBOP_VAL_FMINMAX		1
#define   FL4_SUBOP_VAL_FDSX		0
#define   FL4_SUBOP_VAL_FDSY		1
/* fdpc: l14 set, cp<n> in l15-17; fddp/fddpc: i<n> in h19, fddpc's planes h3-5, h6-8 */
#define FDPC_FLAG_POS		14
#define FDPC_CP_LO		15
#define FDPC_CP_HI		17
#define FDDP_IDST_POS		USSE1_H(19)
#define FDDPC_CPA_LO		USSE1_H(3)
#define FDDPC_CPA_HI		USSE1_H(5)
#define FDDPC_CPB_LO		USSE1_H(6)
#define FDDPC_CPB_HI		USSE1_H(8)
/* the SGX530's hw 0-4 repeat (ISA.md "SGX530"): h21 rcnt, h12-15 count - 1 or mask */
#define FL530_RPTMASK_LO	USSE1_H(12)
#define FL530_RPTMASK_HI	USSE1_H(15)

/* ---- hw 1 (scalar) ------------------------------------------------------- */

#define SC_F16D_POS		USSE1_H(2)
#define SC_CHAN_LO		USSE1_H(3)
#define SC_CHAN_HI		USSE1_H(4)
#define SC_S1NEG_POS		USSE1_H(5)
#define SC_S1ABS_POS		USSE1_H(6)
#define SC_F16_POS		USSE1_H(7)
#define SC_C10_POS		USSE1_H(8)
#define SC_SUBOP_LO		USSE1_H(9)
#define SC_SUBOP_HI		USSE1_H(10)
#define SC_SUBOP2_POS		USSE1_H(16)	/* the sub-op's bit 2 */
#define SC_SUBOP2_SHIFT		2
#define   SC_SUBOP_VAL_FRCP		0
#define   SC_SUBOP_VAL_FRSQ		1
#define   SC_SUBOP_VAL_FLOG2		2
#define   SC_SUBOP_VAL_FEXP2		3
#define   SC_SUBOP_VAL_FSQRT		4
#define   SC_SUBOP_VAL_FSIN		5
#define   SC_SUBOP_VAL_FCOS		6
#define   SC_SUBOP_VAL_LAST		SC_SUBOP_VAL_FCOS
/* the SGX530 runs sub-ops 4-6 as 0-2 (ISA.md "SGX530") */
#define SC530_SUBOP_ALIAS_MASK	GENMASK(1, 0)
/* h3 picks the F16 half (h4 ignored) */
#define SC_CHAN_HALF_SHIFT	0
#define SC_CHAN_HALF_FLAG	BIT(SC_CHAN_HALF_SHIFT)
/* the repeat or mask, and how many iterations a mask covers */
#define RM_ITERS		4

/* ---- hw 6 (fmad16) ------------------------------------------------------- */

#define F16M_SW0_LO		USSE1_H(9)
#define F16M_SW0_HI		USSE1_H(10)
#define F16M_RPT_POS		USSE1_H(12)
#define F16M_SW1LO_POS		USSE1_H(13)
#define F16M_SW1HI_POS		USSE1_H(18)
#define F16M_SW2_LO		USSE1_H(21)
#define F16M_SW2_HI		USSE1_H(22)
#define F16M_SW1HI_SHIFT	1
#define   F16M_SWZ_VAL_LOHI		0
#define   F16M_SWZ_VAL_LL		1
#define   F16M_SWZ_VAL_HH		2
#define   F16M_SWZ_VAL_F32		3
#define F16_LANES		2

/* ---- hw 8 (pck) ---------------------------------------------------------- */

#define PCK_L2_LO		14
#define PCK_L2_HI		15
#define PCK_L1_LO		16
#define PCK_L1_HI		17
#define PCK_L18_POS		18
#define PCK_RND_LO		19
#define PCK_RND_HI		20
#define PCK_DMASK_LO		USSE1_H(2)
#define PCK_DMASK_HI		USSE1_H(5)
#define PCK_DFMT_LO		USSE1_H(6)
#define PCK_DFMT_HI		USSE1_H(8)
#define PCK_SFMT_LO		USSE1_H(9)
#define PCK_SFMT_HI		USSE1_H(11)
#define PCK_NOSCHED_POS		USSE1_H(22)
#define   PCK_FMT_VAL_U8		0
#define   PCK_FMT_VAL_S8		1
#define   PCK_FMT_VAL_O8		2
#define   PCK_FMT_VAL_U16		3
#define   PCK_FMT_VAL_S16		4
#define   PCK_FMT_VAL_F16		5
#define   PCK_FMT_VAL_F32		6
#define   PCK_FMT_VAL_C10		7
#define   PCK_RND_VAL_EVEN		0
#define   PCK_RND_VAL_DOWN		1
#define   PCK_RND_VAL_UP		2
#define   PCK_RND_VAL_ZERO		3
#define PCK_DMASK_ALL		0xf
#define PCK_MASK_DEFAULT	1

/* ---- hw 10-19 (#int): the lowp classes ---------------------------------- */

#define INT_PRED_LO		USSE1_H(25)
#define INT_PRED_HI		USSE1_H(26)
#define INT_NOSCHED_POS		USSE1_H(22)
#define INT_RPT_LO		USSE1_H(12)
#define INT_RPT_HI		USSE1_H(14)
/* c1 / c2 selects shared by sop2, sopwm and the sop3 family */
#define LP_C2SEL_LO		USSE1_H(3)
#define LP_C2SEL_HI		USSE1_H(5)
#define LP_C1SEL_LO		USSE1_H(6)
#define LP_C1SEL_HI		USSE1_H(8)
#define LP_C2C_POS		USSE1_H(15)
#define LP_C1C_POS		USSE1_H(24)
#define LP_SEL3_COMP_SHIFT	3		/* a 3-bit select's complement bit */
#define LP_SEL2_COMP_SHIFT	2
#define LP_SEL1_COMP_SHIFT	1
/* sop2 */
#define SOP2_ANEG_POS		14
#define SOP2_AS1C_POS		15
#define SOP2_AOP_LO		16
#define SOP2_AOP_HI		17
#define SOP2_COP_LO		18
#define SOP2_COP_HI		19
#define SOP2_CS1C_POS		20
#define SOP2_A2C_POS		USSE1_H(2)
#define SOP2_A2SEL_LO		USSE1_H(9)
#define SOP2_A2SEL_HI		USSE1_H(10)
#define SOP2_A1C_POS		USSE1_H(11)
#define SOP2_A1SEL_LO		USSE1_H(20)
#define SOP2_A1SEL_HI		USSE1_H(21)
/* sopwm */
#define SOPWM_AOP_LO		USSE1_H(9)
#define SOPWM_AOP_HI		USSE1_H(10)
#define SOPWM_M3_POS		USSE1_H(11)
#define SOPWM_M012_LO		USSE1_H(12)
#define SOPWM_M012_HI		USSE1_H(14)
#define SOPWM_M3_SHIFT		3
#define SOPWM_COP_LO		USSE1_H(20)
#define SOPWM_COP_HI		USSE1_H(21)
#define SOPWM_MASK_DEFAULT	0xf
/* the sop3 family: h21 the color op, h10 the alpha op */
#define SOP3_H9_POS		USSE1_H(9)
#define SOP3_ALRP_POS		USSE1_H(10)
#define SOP3_H11_POS		USSE1_H(11)
#define SOP3_H12_POS		USSE1_H(12)
#define SOP3_H13_POS		USSE1_H(13)
#define SOP3_H14_POS		USSE1_H(14)
#define SOP3_H20_POS		USSE1_H(20)
#define SOP3_LRP_POS		USSE1_H(21)
#define SOP3_ASEL_LO		USSE1_H(12)
#define SOP3_ASEL_HI		USSE1_H(13)
/* dot3 / dot4 */
#define DOT_A1C_POS		USSE1_H(2)
#define DOT_A2C_POS		USSE1_H(3)
#define DOT_F4_POS		USSE1_H(4)
#define DOT_S0_POS		USSE1_H(5)
#define DOT_F6_POS		USSE1_H(6)
#define DOT_CS_LO		USSE1_H(7)
#define DOT_CS_HI		USSE1_H(8)
#define DOT_A2SEL_LO		USSE1_H(9)
#define DOT_A2SEL_HI		USSE1_H(10)
#define DOT_S1C_POS		USSE1_H(11)
#define DOT_S2C_POS		USSE1_H(15)
#define DOT_A1SEL_LO		USSE1_H(20)
#define DOT_A1SEL_HI		USSE1_H(21)
#define DOT_VEC4_POS		USSE1_H(24)
#define DOT_S1AC_POS		15
#define DOT_AS_LO		16
#define DOT_AS_HI		17
#define   DOT_A_VAL_ZERO		0
#define   DOT_A_VAL_X3			3
/* ima8 / fpma */
#define IMA8_S0NEG_POS		USSE1_H(3)
#define IMA8_C2SEL_POS		USSE1_H(4)
#define IMA8_C1SEL_POS		USSE1_H(5)
#define IMA8_A0C_POS		USSE1_H(6)
#define IMA8_A1C_POS		USSE1_H(7)
#define IMA8_A2C_POS		USSE1_H(8)
#define IMA8_A0SEL_POS		USSE1_H(9)
#define IMA8_C0C_POS		USSE1_H(10)
#define IMA8_SAT_POS		USSE1_H(11)
#define IMA8_C2C_POS		USSE1_H(15)
#define IMA8_C0SEL_LO		USSE1_H(20)
#define IMA8_C0SEL_HI		USSE1_H(21)
/* cop / aop */
#define   LP_OP_VAL_ADD			0
#define   LP_OP_VAL_SUB			1
#define   LP_OP_VAL_MIN			2
#define   LP_OP_VAL_MAX			3

/* ---- hw 7 (efo) ---------------------------------------------------------- */

#define EFO_S2NEG_POS		USSE1_H(3)
#define EFO_S1NEG_POS		USSE1_H(4)
#define EFO_S0NEG_POS		USSE1_H(5)
#define EFO_S2E_POS		USSE1_H(7)
#define EFO_F3_10_POS		USSE1_H(8)
#define EFO_WI1_POS		USSE1_H(9)
#define EFO_WI0_POS		USSE1_H(10)
#define EFO_RPT_LO		USSE1_H(12)
#define EFO_RPT_HI		USSE1_H(13)
#define EFO_M_LO		USSE1_H(14)
#define EFO_M_HI		USSE1_H(15)
#define EFO_A_LO		USSE1_H(16)
#define EFO_A_HI		USSE1_H(17)
#define EFO_I_LO		USSE1_H(18)
#define EFO_I_HI		USSE1_H(19)
#define EFO_D_LO		USSE1_H(20)
#define EFO_D_HI		USSE1_H(21)
#define EFO_A0LNEG_POS		USSE1_H(22)
#define EFO_PRED_LO		USSE1_H(24)
#define EFO_PRED_HI		USSE1_H(25)
#define EFO_A0RNEG_POS		USSE1_H(26)
#define   EFO_D_VAL_I0			0
#define   EFO_D_VAL_I1			1
#define   EFO_D_VAL_A0			2
#define   EFO_D_VAL_A1			3
#define   EFO_A_VAL_S0S2		3

/* ---- hw 1b (fdual) ------------------------------------------------------- */

#define FD_NEG2_POS		USSE1_H(3)
#define FD_NEG1_POS		USSE1_H(4)
#define FD_SDLO_POS		USSE1_H(5)
#define FD_SEC_LO		USSE1_H(6)
#define FD_SEC_HI		USSE1_H(9)
#define FD_SCLO_POS		USSE1_H(10)
#define FD_RPT_POS		USSE1_H(12)
#define FD_SDHI_POS		USSE1_H(13)
#define FD_SB_LO		USSE1_H(14)
#define FD_SB_HI		USSE1_H(15)
#define FD_PRI0_POS		USSE1_H(18)
#define FD_PRI1_POS		USSE1_H(19)
#define FD_SCHI_POS		USSE1_H(21)
#define FD_PRED_LO		USSE1_H(24)
#define FD_PRED_HI		USSE1_H(25)
#define FD_PRI2_POS		USSE1_H(26)
#define FD_HI_SHIFT		1	/* sd, sc: the second piece is bit 1 */
#define FD_PRI2_SHIFT		2
#define FD_MSRC_HI_SHIFT	2
#define   FD_PRI_VAL_FMAD		0
#define   FD_PRI_VAL_MOV		1
#define   FD_PRI_VAL_FADM		2
#define   FD_PRI_VAL_FMSA		3
#define   FD_PRI_VAL_FDDP		4
#define   FD_PRI_VAL_FMINMAX		5
#define   FD_PRI_VAL_IMA32		6
#define   FD_PRI_VAL_FSSQ		7
#define   FD_SEC_VAL_FMAD		0
#define   FD_SEC_VAL_FMAD16		1
#define   FD_SEC_VAL_FMSA		2
#define   FD_SEC_VAL_FSUBFLR		3
#define   FD_SEC_VAL_FMAXMIN		4
#define   FD_SEC_VAL_FRCP		5
#define   FD_SEC_VAL_FRSQ		6
#define   FD_SEC_VAL_FEXP2		7
#define   FD_SEC_VAL_FLOG2		8
#define   FD_SEC_VAL_FSIN		9
#define   FD_SEC_VAL_FCOS		10
#define   FD_SEC_VAL_FADD		11
#define   FD_SEC_VAL_FSUB		12
#define   FD_SEC_VAL_FMUL		13
#define   FD_SEC_VAL_IMA32		14
#define   FD_SEC_VAL_MOV		15
#define   FD_SD_VAL_I0S0		3
#define   FD_SB_VAL_SRC1		3
#define   FD_SC_VAL_SRC2		3
#define   FD_MSRC_VAL_SRC0		4
#define   FD_MSRC_VAL_SRC1		5
#define   FD_MSRC_VAL_SRC2		6
#define FD_IREGS		3	/* the secondary works in i0-i2 */

/* ---- a slot's raw bits (usse1_opnd.c's layout) --------------------------- */

#define SLOT_NOEXT_MASK		GENMASK(8, 0)	/* number and bank, no extension */
#define SLOT_EXT_SHIFT		9
/* an F16 register operand: two halves per register */
#define HALVES_PER_REG		2
/* a smlsi swizzle: four 2-bit selects (as usse1_opnd.c) */
#define MOE_SWZ_SEL_BITS	2
#define MOE_SWZ_SEL_MASK	GENMASK(1, 0)
#define MOE_SWZ_SELS		4

/* ---- number formats ------------------------------------------------------ */

#define IEEE_F32_SIGN_SHIFT	31
#define IEEE_F32_SIGN_FLAG	BIT(IEEE_F32_SIGN_SHIFT)
#define IEEE_F32_EXP_MASK	GENMASK(30, 23)
#define   IEEE_F32_EXP_VAL_ZERO		0
#define IEEE_F16_SIGN_SHIFT	15
#define IEEE_F16_SIGN_FLAG	BIT(IEEE_F16_SIGN_SHIFT)
#define IEEE_F16_EXP_MASK	GENMASK(14, 10)
#define IEEE_F16_MANT_MASK	GENMASK(9, 0)
#define   IEEE_F16_EXP_VAL_ZERO		0
#define   IEEE_F16_EXP_VAL_MAX		0x1f
#define   IEEE_F16_VAL_INF		0x7c00
#define   IEEE_F16_VAL_QNAN		0x7e00
#define   IEEE_F16_VAL_MAX_FINITE	0x7bff
#define IEEE_F16_EXP_SHIFT	10
#define IEEE_F16_MANT_BITS	10
#define IEEE_F16_BIAS		15
#define IEEE_F16_EMIN		(-14)
#define IEEE_F16_SUBNORMAL_EXP	(-24)	/* the least subnormal is 2^-24 */
#define F16_HALF_MASK		GENMASK(15, 0)
#define F16_HI_SHIFT		16

/* C10: three signed 10-bit channels at bits 0-29, channel 3 bits 30-31 (unsigned) */
#define C10_CHAN_BITS		10
#define C10_CHAN_MASK		GENMASK(9, 0)
#define C10_CHAN_SIGN_FLAG	BIT(9)
#define C10_CHAN3_MASK		GENMASK(31, 30)
#define C10_COLOR_CHANS		3
#define C10_CHAN3		3
#define C10_MIN			(-512)
#define C10_MAX			511
#define C10_CHAN3_MAX		3
#define C10_ONE			255	/* 1.0 */
#define C10_READ_LIMIT		2.0	/* hw 1 reads clamp(v / 255, -2, 2) */

/* U8: byte i is lane i, byte 3 alpha */
#define U8_LANE_BITS		8
#define U8_LANE_MASK		GENMASK(7, 0)
#define U8_MAX			255
#define S8_MIN			(-128)
#define S8_MAX			127
#define U16_MAX			65535
#define S16_MIN			(-32768)
#define S16_MAX			32767
#define S16_SIGN_FLAG		BIT(15)
#define S8_SIGN_FLAG		BIT(7)
#define U16_LANE_BITS		16
#define LOWP_LANES		4
#define LOWP_ALPHA		3
#define LOWP_ONE		255
#define LOWP_MUL_HALF		127	/* model: round to nearest */

#define QUARTER_TURN_RAD	1.57079632679489661923	/* fsin/fcos take quarter turns */
#define TEXT_BYTES		512
#define OPND_TEXT_BYTES		32

static const char *const pred3_text[] = {
	"", "(p0) ", "(p1) ", "(p2) ", "(p3) ", "(!p0) ", "(!p1) ", "(pn) ",
};
static const char *const pred2_text[] = { "", "(p0) ", "(p1) ", "(!p0) " };

/* ---- the text --------------------------------------------------------- */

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

/* sgx_isa_disasm.c's tidy(): the bracket items collapsed, an empty " []" dropped */
static void tidy(char *s)
{
	char *d, *e, *lb;
	bool space = false;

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

static void out_opnd(struct out *o, const struct usse1_opnd *op)
{
	char t[OPND_TEXT_BYTES];

	usse1_opnd_text(t, sizeof(t), op);
	out_add(o, "%s", t);
}

/* -x, |x|, -|x| */
static void out_mod(struct out *o, const struct usse1_opnd *op, bool neg, bool abs)
{
	out_add(o, "%s%s", neg ? "-" : "", abs ? "|" : "");
	out_opnd(o, op);
	out_add(o, "%s", abs ? "|" : "");
}

static void out_flag(struct out *o, uint64_t w, unsigned int pos, const char *name)
{
	if (USSE1_B(w, pos))
		out_add(o, " %s", name);
}

static void out_rpt(struct out *o, unsigned int rpt)
{
	if (rpt)
		out_add(o, " rpt=%u", rpt + 1);
}

/* the #rm0 / #rm1 / #rm15 bracket item: rcnt [rpt=n], or mask=v off its default */
static void out_rm(struct out *o, bool rcnt, unsigned int rm, unsigned int mask_default)
{
	if (rcnt) {
		out_add(o, " rcnt");
		out_rpt(o, rm);
	} else if (rm != mask_default) {
		out_add(o, " mask=%u", rm);
	}
}

static enum usse1_mode fc_mode_c10(uint8_t fc)
{
	return (fc & USSE1_FC_C10_FLAG) ? USSE1_MODE_FC_C10 : USSE1_MODE_PLAIN;
}

static enum usse1_mode fc_mode_efo(uint8_t fc)
{
	return (fc & USSE1_FC_EFO_F16_FLAG) ? USSE1_MODE_FC_F16 : USSE1_MODE_PLAIN;
}

static enum usse1_mode float_smode(uint64_t w)
{
	return USSE1_B(w, USSE1_FMT_SEL_POS) ? USSE1_MODE_SEL_F16 : USSE1_MODE_PLAIN;
}

/* the destination slot without its extension bit (fddp, efo, fdual) */
static uint32_t dst_raw_noext(uint64_t w)
{
	return usse1_dst_raw(w) & SLOT_NOEXT_MASK;
}

/* efo's src1 has no extension bit and src2's is h7 */
static uint32_t efo_src1_raw(uint64_t w)
{
	return usse1_src1_raw(w) & SLOT_NOEXT_MASK;
}

static uint32_t efo_src2_raw(uint64_t w)
{
	return (usse1_src2_raw(w) & SLOT_NOEXT_MASK) | USSE1_B(w, EFO_S2E_POS) << SLOT_EXT_SHIFT;
}

/* [skipinv nosched syncs end rpt moe inc0 inc1 inc2 fmt] (FLOAT_FLAGS) */
static void out_float_flags(struct out *o, uint64_t w, bool inc2)
{
	out_add(o, " [");
	out_flag(o, w, USSE1_SKIPINV_POS, "skipinv");
	out_flag(o, w, USSE1_NOSCHED_POS, "nosched");
	out_flag(o, w, USSE1_SYNCS_POS, "syncs");
	out_flag(o, w, USSE1_END_POS, "end");
	out_rpt(o, USSE1_F(w, FL_RPT_LO, FL_RPT_HI));
	out_flag(o, w, FL_MOE_POS, "moe");
	out_flag(o, w, FL_INC0_POS, "inc0");
	out_flag(o, w, FL_INC1_POS, "inc1");
	if (inc2)
		out_flag(o, w, FL_INC2_POS, "inc2");
	out_flag(o, w, USSE1_FMT_SEL_POS, "fmt");
	out_add(o, "]");
}

static bool format_float(struct out *o, uint64_t w, unsigned int cls)
{
	static const char *const n0[] = { "fmad", "fadm", "fmsa", "fsubflr" };
	enum usse1_mode sm = float_smode(w);
	unsigned int sub = USSE1_F(w, FL_SUBOP_LO, FL_SUBOP_HI);
	struct usse1_opnd d = usse1_dst(usse1_dst_raw(w), USSE1_MODE_PLAIN);
	struct usse1_opnd s0 = usse1_src0(usse1_src0_raw(w, USSE1_SRC0_EXT_NONE), sm);
	struct usse1_opnd s1 = usse1_src(usse1_src1_raw(w), sm);
	struct usse1_opnd s2 = usse1_src(usse1_src2_raw(w), sm);
	bool s1n = USSE1_B(w, FL_S1NEG_POS), s1a = USSE1_B(w, FL_S1ABS_POS);
	bool s2n = USSE1_B(w, FL_S2NEG_POS), s2a = USSE1_B(w, FL_S2ABS_POS);
	const char *name = NULL;
	bool three = false;

	out_add(o, "%s", pred3_text[USSE1_F(w, USSE1_PRED3_LO, USSE1_PRED3_HI)]);
	switch (cls) {
	case USSE1_CLASS_VAL_FMAD:
		name = n0[sub];
		three = sub != FL0_SUBOP_VAL_FSUBFLR;
		break;
	case USSE1_CLASS_VAL_FDP:
		if (sub == FL2_SUBOP_VAL_FDP && USSE1_B(w, FDPC_FLAG_POS)) {
			out_add(o, "fdpc ");
			out_opnd(o, &d);
			out_add(o, ", cp%u, ", USSE1_F(w, FDPC_CP_LO, FDPC_CP_HI));
			out_mod(o, &s1, s1n, s1a);
			out_add(o, ", ");
			out_mod(o, &s2, s2n, s2a);
			out_float_flags(o, w, true);
			return true;
		}
		if (sub == FL2_SUBOP_VAL_FDDP || sub == FL2_SUBOP_VAL_FDDPC) {
			d = usse1_dst(dst_raw_noext(w), USSE1_MODE_PLAIN);
			out_add(o, "%s ", sub == FL2_SUBOP_VAL_FDDP ? "fddp" : "fddpc");
			out_opnd(o, &d);
			out_add(o, ", i%u, ", USSE1_B(w, FDDP_IDST_POS));
			if (sub == FL2_SUBOP_VAL_FDDPC) {
				out_add(o, "cp%u, cp%u, ", USSE1_F(w, FDDPC_CPA_LO, FDDPC_CPA_HI),
					USSE1_F(w, FDDPC_CPB_LO, FDDPC_CPB_HI));
				out_opnd(o, &s0);
				out_add(o, ", ");
				out_opnd(o, &s1);
				out_add(o, ", ");
				out_opnd(o, &s2);
				out_float_flags(o, w, false);
				return true;
			}
			out_mod(o, &s0, false, USSE1_B(w, FL_S0ABS_POS));
			out_add(o, ", ");
			out_mod(o, &s1, s1n, s1a);
			out_add(o, ", ");
			out_mod(o, &s2, s2n, s2a);
			out_float_flags(o, w, true);
			return true;
		}
		if (sub != FL2_SUBOP_VAL_FDP)
			return false;
		name = "fdp";
		break;
	case USSE1_CLASS_VAL_FMINMAX:
		if (sub > FL3_SUBOP_VAL_FMINMAX)
			return false;
		name = sub == FL3_SUBOP_VAL_FMAXMIN ? "fmaxmin" : "fminmax";
		three = true;
		break;
	case USSE1_CLASS_VAL_FDERIV:
		if (sub > FL4_SUBOP_VAL_FDSY)
			return false;
		name = sub == FL4_SUBOP_VAL_FDSX ? "fdsx" : "fdsy";
		break;
	}
	out_add(o, "%s ", name);
	out_opnd(o, &d);
	out_add(o, ", ");
	if (three) {
		out_mod(o, &s0, false, USSE1_B(w, FL_S0ABS_POS));
		out_add(o, ", ");
	}
	out_mod(o, &s1, s1n, s1a);
	out_add(o, ", ");
	out_mod(o, &s2, s2n, s2a);
	out_float_flags(o, w, true);
	return true;
}

static bool format_scalar(struct out *o, uint64_t w)
{
	static const char *const names[] = {
		"frcp", "frsq", "flog2", "fexp2", "fsqrt", "fsin", "fcos",
	};
	unsigned int sub = USSE1_F(w, SC_SUBOP_LO, SC_SUBOP_HI) |
			   USSE1_B(w, SC_SUBOP2_POS) << SC_SUBOP2_SHIFT;
	struct usse1_opnd d = usse1_dst(usse1_dst_raw(w), USSE1_MODE_PLAIN);
	struct usse1_opnd s = usse1_src(usse1_src1_raw(w), USSE1_MODE_PLAIN);
	unsigned int chan = USSE1_F(w, SC_CHAN_LO, SC_CHAN_HI);

	if (sub > SC_SUBOP_VAL_LAST)
		return false;
	out_add(o, "%s%s ", pred3_text[USSE1_F(w, USSE1_PRED3_LO, USSE1_PRED3_HI)], names[sub]);
	out_opnd(o, &d);
	out_add(o, ", ");
	out_mod(o, &s, USSE1_B(w, SC_S1NEG_POS), USSE1_B(w, SC_S1ABS_POS));
	out_add(o, " [");
	out_flag(o, w, USSE1_SKIPINV_POS, "skipinv");
	out_flag(o, w, USSE1_NOSCHED_POS, "nosched");
	out_flag(o, w, USSE1_SYNCS_POS, "syncs");
	out_flag(o, w, USSE1_END_POS, "end");
	out_rm(o, USSE1_B(w, USSE1_RCNT_POS), USSE1_F(w, USSE1_RPTMASK_LO, USSE1_RPTMASK_HI), 0);
	out_flag(o, w, SC_F16_POS, "f16");
	out_flag(o, w, SC_C10_POS, "c10");
	if (chan)
		out_add(o, " chan=%u", chan);
	out_flag(o, w, SC_F16D_POS, "f16d");
	out_add(o, "]");
	return true;
}

static unsigned int fmad16_swz(uint64_t w, unsigned int n)
{
	switch (n) {
	case 0:
		return USSE1_F(w, F16M_SW0_LO, F16M_SW0_HI);
	case 1:
		return USSE1_B(w, F16M_SW1LO_POS) | USSE1_B(w, F16M_SW1HI_POS) << F16M_SW1HI_SHIFT;
	}
	return USSE1_F(w, F16M_SW2_LO, F16M_SW2_HI);
}

static void format_fmad16(struct out *o, uint64_t w)
{
	static const char *const swz[] = { "", "ll", "hh", "f32" };
	struct usse1_opnd d = usse1_dst(usse1_dst_raw(w), USSE1_MODE_PLAIN);
	struct usse1_opnd s0 = usse1_src0(usse1_src0_raw(w, USSE1_SRC0_EXT_NONE), USSE1_MODE_PLAIN);
	struct usse1_opnd s1 = usse1_src(usse1_src1_raw(w), USSE1_MODE_PLAIN);
	struct usse1_opnd s2 = usse1_src(usse1_src2_raw(w), USSE1_MODE_PLAIN);

	out_add(o, "%sfmad16 ", pred3_text[USSE1_F(w, USSE1_PRED3_LO, USSE1_PRED3_HI)]);
	out_opnd(o, &d);
	out_add(o, ", ");
	out_mod(o, &s0, false, USSE1_B(w, FL_S0ABS_POS));
	out_add(o, ", ");
	out_mod(o, &s1, USSE1_B(w, FL_S1NEG_POS), USSE1_B(w, FL_S1ABS_POS));
	out_add(o, ", ");
	out_mod(o, &s2, USSE1_B(w, FL_S2NEG_POS), USSE1_B(w, FL_S2ABS_POS));
	out_add(o, " [");
	out_flag(o, w, USSE1_SKIPINV_POS, "skipinv");
	out_flag(o, w, USSE1_NOSCHED_POS, "nosched");
	out_flag(o, w, USSE1_SYNCS_POS, "syncs");
	out_rpt(o, USSE1_B(w, F16M_RPT_POS));
	out_flag(o, w, FL_INC0_POS, "inc0");
	out_flag(o, w, FL_INC1_POS, "inc1");
	out_flag(o, w, FL_INC2_POS, "inc2");
	for (unsigned int i = 0; i < 3; i++)
		if (fmad16_swz(w, i))
			out_add(o, " swz%u=%s", i, swz[fmad16_swz(w, i)]);
	out_add(o, "]");
}

static bool pck_fmt_float(unsigned int f)
{
	return f == PCK_FMT_VAL_F16 || f == PCK_FMT_VAL_F32;
}

static void format_pck(struct out *o, uint64_t w)
{
	static const char *const fmt[] = { "u8", "s8", "o8", "u16", "s16", "f16", "f32", "c10" };
	unsigned int df = USSE1_F(w, PCK_DFMT_LO, PCK_DFMT_HI);
	unsigned int sf = USSE1_F(w, PCK_SFMT_LO, PCK_SFMT_HI);
	unsigned int l1 = USSE1_F(w, PCK_L1_LO, PCK_L1_HI), l2 = USSE1_F(w, PCK_L2_LO, PCK_L2_HI);
	unsigned int dmask = USSE1_F(w, PCK_DMASK_LO, PCK_DMASK_HI);
	unsigned int rnd = USSE1_F(w, PCK_RND_LO, PCK_RND_HI);
	static const char *const rnd_text[] = { "", "down", "up", "zero" };
	struct usse1_opnd d = usse1_dst(usse1_dst_raw(w), USSE1_MODE_PLAIN);
	struct usse1_opnd s1 = usse1_src(usse1_src1_raw(w), USSE1_MODE_PLAIN);
	struct usse1_opnd s2 = usse1_src(usse1_src2_raw(w), USSE1_MODE_PLAIN);

	out_add(o, "%spck.%s.%s ", pred3_text[USSE1_F(w, USSE1_PRED3_LO, USSE1_PRED3_HI)],
		fmt[df], fmt[sf]);
	out_opnd(o, &d);
	out_add(o, ", ");
	out_opnd(o, &s1);
	if (l1)
		out_add(o, ".l%u", l1);
	out_add(o, ", ");
	out_opnd(o, &s2);
	if (l2)
		out_add(o, ".l%u", l2);
	out_add(o, " [");
	out_flag(o, w, USSE1_SKIPINV_POS, "skipinv");
	out_flag(o, w, PCK_NOSCHED_POS, "nosched");
	out_flag(o, w, USSE1_SYNCS_POS, "syncs");
	out_flag(o, w, USSE1_END_POS, "end");
	out_rm(o, USSE1_B(w, USSE1_RCNT_POS), USSE1_F(w, USSE1_RPTMASK_LO, USSE1_RPTMASK_HI),
	       PCK_MASK_DEFAULT);
	if (dmask != PCK_DMASK_ALL)
		out_add(o, " dmask=%u", dmask);
	if (USSE1_B(w, PCK_L18_POS))
		out_add(o, " %s", pck_fmt_float(df) && pck_fmt_float(sf) ? "rint" : "scale");
	if (rnd)
		out_add(o, " rnd=%s", rnd_text[rnd]);
	out_add(o, "]");
}

/* a select field and its complement bit, as one value (the select in the low bits) */
static unsigned int sel_of(uint64_t w, unsigned int lo, unsigned int hi, unsigned int cpos,
			   unsigned int cshift)
{
	return USSE1_F(w, lo, hi) | USSE1_B(w, cpos) << cshift;
}

/* a 1-bit select and its complement bit */
static unsigned int sel1(uint64_t w, unsigned int pos, unsigned int cpos)
{
	return USSE1_B(w, pos) | USSE1_B(w, cpos) << LP_SEL1_COMP_SHIFT;
}

static void out_int_flags(struct out *o, uint64_t w)
{
	out_add(o, " [");
	out_flag(o, w, USSE1_SKIPINV_POS, "skipinv");
	out_flag(o, w, INT_NOSCHED_POS, "nosched");
	out_flag(o, w, USSE1_END_POS, "end");
}

static const char *const op4_text[] = { "", "sub", "min", "max" };

static void out_op(struct out *o, const char *name, unsigned int op)
{
	if (op)
		out_add(o, " %s=%s", name, op4_text[op]);
}

static void format_lowp(struct out *o, uint64_t w, unsigned int cls, uint8_t fc)
{
	static const char *const sop2_c1[] = {
		"zero", "s1", "s2", "s1a", "s2a", "asat", "k18", "x7",
		"one", "1-s1", "1-s2", "1-s1a", "1-s2a", "1-asat", "1-k18", "1-x7",
	};
	static const char *const sop2_c2[] = {
		"zero", "s1", "s2", "s1a", "s2a", "asat", "k19", "x7",
		"one", "1-s1", "1-s2", "1-s1a", "1-s2a", "1-asat", "1-k19", "1-x7",
	};
	static const char *const sop2_a1[] = {
		"zero", "s1a", "s2a", "k18", "one", "1-s1a", "1-s2a", "1-k18",
	};
	static const char *const sop2_a2[] = {
		"zero", "s1a", "s2a", "k19", "one", "1-s1a", "1-s2a", "1-k19",
	};
	static const char *const sopwm_c[] = {
		"zero", "asat", "s1", "s1a", "x4", "x5", "s2", "s2a",
		"one", "1-asat", "1-s1", "1-s1a", "1-x4", "1-x5", "1-s2", "1-s2a",
	};
	static const char *const sop3_c[] = {
		"zero", "asat", "s1", "s1a", "s0", "s0a", "s2", "s2a",
		"one", "1-asat", "1-s1", "1-s1a", "1-s0", "1-s0a", "1-s2", "1-s2a",
	};
	static const char *const sop3_a[] = {
		"zero", "s0a", "s1a", "s2a", "one", "1-s0a", "1-s1a", "1-s2a",
	};
	static const char *const sop3_a1[] = { "zero", "s1a", "one", "1-s1a" };
	static const char *const sop3_a2[] = { "zero", "s2a", "one", "1-s2a" };
	static const char *const lrp1_l1[] = { "zero", "s1", "one", "1-s1" };
	static const char *const lrp1_l2[] = { "zero", "s2", "one", "1-s2" };
	static const char *const sop3x_p[] = { "s1.s2", "s1.1-s2", "one.s2", "1-s1.s2" };
	static const char *const dot_a[] = {
		"zero", "s1a", "s2a", "x3", "one", "1-s1a", "1-s2a", "1-x3",
	};
	static const char *const ima8_c0[] = {
		"s0", "s1", "s0a", "s1a", "1-s0", "1-s1", "1-s0a", "1-s1a",
	};
	static const char *const ima8_c1[] = { "s1", "s1a", "1-s1", "1-s1a" };
	static const char *const ima8_c2[] = { "s2", "s2a", "1-s2", "1-s2a" };
	static const char *const ima8_a0[] = { "s0a", "s1a", "1-s0a", "1-s1a" };
	static const char *const scale[] = { "", "x2", "x4", "x8" };
	enum usse1_mode m = fc_mode_c10(fc);
	struct usse1_opnd d = usse1_dst(usse1_dst_raw(w), m);
	struct usse1_opnd s0 = usse1_src0(usse1_src0_raw(w, USSE1_SRC0_EXT_NONE), m);
	struct usse1_opnd s1 = usse1_src(usse1_src1_raw(w), m);
	struct usse1_opnd s2 = usse1_src(usse1_src2_raw(w), m);
	unsigned int c1 = sel_of(w, LP_C1SEL_LO, LP_C1SEL_HI, LP_C1C_POS, LP_SEL3_COMP_SHIFT);
	unsigned int c2 = sel_of(w, LP_C2SEL_LO, LP_C2SEL_HI, LP_C2C_POS, LP_SEL3_COMP_SHIFT);
	unsigned int rpt = USSE1_F(w, INT_RPT_LO, INT_RPT_HI);
	const char *name;
	bool src0;

	out_add(o, "%s", pred2_text[USSE1_F(w, INT_PRED_LO, INT_PRED_HI)]);
	switch (cls) {
	case USSE1_CLASS_VAL_SOP2:
	case USSE1_CLASS_VAL_SOPWM:
		name = cls == USSE1_CLASS_VAL_SOP2 ? "sop2" : "sopwm";
		src0 = false;
		break;
	case USSE1_CLASS_VAL_SOP3:
		name = USSE1_B(w, SOP3_LRP_POS) ? (USSE1_B(w, SOP3_ALRP_POS) ? "sop3x" : "lrp1") :
						  (USSE1_B(w, SOP3_ALRP_POS) ? "sop3l" : "sop3");
		src0 = true;
		break;
	case USSE1_CLASS_VAL_DOT:
		src0 = USSE1_B(w, DOT_S0_POS);
		if (USSE1_B(w, DOT_VEC4_POS))
			name = src0 ? "dot4s" : "dot4";
		else
			name = src0 ? "dot3s" : "dot3";
		break;
	default:
		name = cls == USSE1_CLASS_VAL_IMA8 ? "ima8" : "fpma";
		src0 = true;
		break;
	}
	out_add(o, "%s ", name);
	out_opnd(o, &d);
	out_add(o, ", ");
	if (src0) {
		if (cls == USSE1_CLASS_VAL_IMA8 || cls == USSE1_CLASS_VAL_FPMA)
			out_add(o, "%s", USSE1_B(w, IMA8_S0NEG_POS) ? "-" : "");
		out_opnd(o, &s0);
		out_add(o, ", ");
	}
	out_opnd(o, &s1);
	out_add(o, ", ");
	out_opnd(o, &s2);
	out_int_flags(o, w);

	switch (cls) {
	case USSE1_CLASS_VAL_SOP2:
		out_rpt(o, rpt);
		out_add(o, " c1=%s c2=%s", sop2_c1[c1], sop2_c2[c2]);
		out_op(o, "cop", USSE1_F(w, SOP2_COP_LO, SOP2_COP_HI));
		out_flag(o, w, SOP2_CS1C_POS, "cs1c");
		out_add(o, " a1=%s a2=%s",
			sop2_a1[sel_of(w, SOP2_A1SEL_LO, SOP2_A1SEL_HI, SOP2_A1C_POS,
				       LP_SEL2_COMP_SHIFT)],
			sop2_a2[sel_of(w, SOP2_A2SEL_LO, SOP2_A2SEL_HI, SOP2_A2C_POS,
				       LP_SEL2_COMP_SHIFT)]);
		out_op(o, "aop", USSE1_F(w, SOP2_AOP_LO, SOP2_AOP_HI));
		out_flag(o, w, SOP2_AS1C_POS, "as1c");
		out_flag(o, w, SOP2_ANEG_POS, "aneg");
		break;
	case USSE1_CLASS_VAL_SOPWM: {
		unsigned int mask = USSE1_F(w, SOPWM_M012_LO, SOPWM_M012_HI) |
				    USSE1_B(w, SOPWM_M3_POS) << SOPWM_M3_SHIFT;

		out_rm(o, false, mask, SOPWM_MASK_DEFAULT);
		out_add(o, " c1=%s c2=%s", sopwm_c[c1], sopwm_c[c2]);
		out_op(o, "cop", USSE1_F(w, SOPWM_COP_LO, SOPWM_COP_HI));
		out_op(o, "aop", USSE1_F(w, SOPWM_AOP_LO, SOPWM_AOP_HI));
		break;
	}
	case USSE1_CLASS_VAL_SOP3: {
		bool lrp = USSE1_B(w, SOP3_LRP_POS), alrp = USSE1_B(w, SOP3_ALRP_POS);
		unsigned int a1 = sel1(w, SOP3_H13_POS, SOP3_H9_POS);
		unsigned int a2 = sel1(w, SOP3_H12_POS, SOP3_H14_POS);

		if (lrp && !alrp) {
			unsigned int l1 = sel1(w, SOP3_H13_POS, SOP3_H20_POS);

			out_add(o, " l1=%s l2=%s cs=%s c1=%s c2=%s", lrp1_l1[l1], lrp1_l2[a2],
				USSE1_B(w, SOP3_H11_POS) ? "s0a" : "s0", sop3_c[c1], sop3_c[c2]);
			out_op(o, "aop", USSE1_B(w, SOP3_H9_POS));
			break;
		}
		out_add(o, " c1=%s c2=%s", sop3_c[c1], sop3_c[c2]);
		if (lrp) {
			unsigned int p = sel1(w, SOP3_H11_POS, SOP3_H20_POS);

			out_add(o, " p=%s a1=%s a2=%s", sop3x_p[p], sop3_a1[a1], sop3_a2[a2]);
			break;
		}
		out_op(o, "cop", USSE1_B(w, SOP3_H20_POS));
		if (alrp) {
			out_add(o, " a1=%s a2=%s", sop3_a1[a1], sop3_a2[a2]);
			out_flag(o, w, SOP3_H11_POS, "cneg");
			break;
		}
		out_add(o, " a=%s", sop3_a[sel_of(w, SOP3_ASEL_LO, SOP3_ASEL_HI, SOP3_H14_POS,
						  LP_SEL2_COMP_SHIFT)]);
		out_op(o, "aop", USSE1_B(w, SOP3_H9_POS));
		out_flag(o, w, SOP3_H11_POS, "arev");
		break;
	}
	case USSE1_CLASS_VAL_DOT: {
		unsigned int a1 = sel_of(w, DOT_A1SEL_LO, DOT_A1SEL_HI, DOT_A1C_POS,
					 LP_SEL2_COMP_SHIFT);
		unsigned int a2 = sel_of(w, DOT_A2SEL_LO, DOT_A2SEL_HI, DOT_A2C_POS,
					 LP_SEL2_COMP_SHIFT);
		unsigned int as = USSE1_F(w, DOT_AS_LO, DOT_AS_HI);

		out_rpt(o, rpt);
		if (USSE1_F(w, DOT_CS_LO, DOT_CS_HI))
			out_add(o, " cs=%s", scale[USSE1_F(w, DOT_CS_LO, DOT_CS_HI)]);
		if (!src0 && as)
			out_add(o, " as=%s", scale[as]);
		if (src0)	/* the s form has no a1 complement */
			a1 = USSE1_F(w, DOT_A1SEL_LO, DOT_A1SEL_HI);
		out_add(o, " a1=%s a2=%s", dot_a[a1], dot_a[a2]);
		out_flag(o, w, DOT_S1C_POS, "s1c");
		out_flag(o, w, DOT_S2C_POS, "s2c");
		if (!src0)
			out_flag(o, w, DOT_S1AC_POS, "s1ac");
		out_flag(o, w, DOT_F4_POS, "f4");
		out_flag(o, w, DOT_F6_POS, "f6");
		break;
	}
	default:
		out_rpt(o, rpt);
		out_add(o, " c0=%s c1=%s c2=%s a0=%s",
			ima8_c0[sel_of(w, IMA8_C0SEL_LO, IMA8_C0SEL_HI, IMA8_C0C_POS,
				       LP_SEL2_COMP_SHIFT)],
			ima8_c1[sel1(w, IMA8_C1SEL_POS, LP_C1C_POS)],
			ima8_c2[sel1(w, IMA8_C2SEL_POS, IMA8_C2C_POS)],
			ima8_a0[sel1(w, IMA8_A0SEL_POS, IMA8_A0C_POS)]);
		out_flag(o, w, IMA8_A1C_POS, "a1c");
		out_flag(o, w, IMA8_A2C_POS, "a2c");
		out_flag(o, w, IMA8_SAT_POS, "sat");
		break;
	}
	out_add(o, "]");
}

static void format_efo(struct out *o, uint64_t w, uint8_t fc)
{
	static const char *const dt[] = { "", "i1", "a0", "a1" };
	static const char *const it[] = { "", "a1/a0", "m0/m1", "a0/m1" };
	static const char *const at[] = { "", "m0+s0/i1+i0", "m0+i0/i1+m1", "s0+s2/s1+s2" };
	static const char *const mt[] = { "", "s2*s1/s2*s2", "s1*s0/s2*s2", "s1*i0/s2*i1" };
	enum usse1_mode m = fc_mode_efo(fc);
	struct usse1_opnd d = usse1_dst(dst_raw_noext(w), m);
	struct usse1_opnd s0 = usse1_src0(usse1_src0_raw(w, USSE1_SRC0_EXT_EFO_POS), m);
	struct usse1_opnd s1 = usse1_src(efo_src1_raw(w), m);
	struct usse1_opnd s2 = usse1_src(efo_src2_raw(w), m);
	unsigned int v;

	out_add(o, "%sefo ", pred2_text[USSE1_F(w, EFO_PRED_LO, EFO_PRED_HI)]);
	out_opnd(o, &d);
	out_add(o, ", ");
	out_mod(o, &s0, USSE1_B(w, EFO_S0NEG_POS), false);
	out_add(o, ", ");
	out_mod(o, &s1, USSE1_B(w, EFO_S1NEG_POS), false);
	out_add(o, ", ");
	out_mod(o, &s2, USSE1_B(w, EFO_S2NEG_POS), false);
	out_add(o, " [");
	out_flag(o, w, USSE1_SKIPINV_POS, "skipinv");
	out_flag(o, w, USSE1_NOSCHED_POS, "nosched");
	out_rpt(o, USSE1_F(w, EFO_RPT_LO, EFO_RPT_HI));
	if ((v = USSE1_F(w, EFO_D_LO, EFO_D_HI)))
		out_add(o, " d=%s", dt[v]);
	if ((v = USSE1_F(w, EFO_I_LO, EFO_I_HI)))
		out_add(o, " i=%s", it[v]);
	if ((v = USSE1_F(w, EFO_A_LO, EFO_A_HI)))
		out_add(o, " a=%s", at[v]);
	if ((v = USSE1_F(w, EFO_M_LO, EFO_M_HI)))
		out_add(o, " m=%s", mt[v]);
	out_flag(o, w, EFO_WI0_POS, "wi0");
	out_flag(o, w, EFO_WI1_POS, "wi1");
	out_flag(o, w, EFO_A0LNEG_POS, "a0lneg");
	out_flag(o, w, EFO_A0RNEG_POS, "a0rneg");
	out_flag(o, w, EFO_F3_10_POS, "f3_10");
	out_add(o, "]");
}

/* fdual's split fields */
static unsigned int fd_pri(uint64_t w)
{
	return USSE1_B(w, FD_PRI0_POS) | USSE1_B(w, FD_PRI1_POS) << FD_HI_SHIFT |
	       USSE1_B(w, FD_PRI2_POS) << FD_PRI2_SHIFT;
}

static unsigned int fd_sd(uint64_t w)
{
	return USSE1_B(w, FD_SDLO_POS) | USSE1_B(w, FD_SDHI_POS) << FD_HI_SHIFT;
}

static unsigned int fd_sc(uint64_t w)
{
	return USSE1_B(w, FD_SCLO_POS) | USSE1_B(w, FD_SCHI_POS) << FD_HI_SHIFT;
}

static unsigned int fd_msrc(uint64_t w)
{
	return USSE1_F(w, FD_SB_LO, FD_SB_HI) | USSE1_B(w, FD_SCHI_POS) << FD_MSRC_HI_SHIFT;
}

static void format_fdual(struct out *o, uint64_t w)
{
	static const char *const pri[] = {
		"fmad", "mov", "fadm", "fmsa", "fddp", "fminmax", "ima32", "fssq",
	};
	static const char *const sec[] = {
		"fmad", "fmad16", "fmsa", "fsubflr", "fmaxmin", "frcp", "frsq", "fexp2",
		"flog2", "fsin", "fcos", "fadd", "fsub", "fmul", "ima32", "mov",
	};
	static const char *const sd[] = { "i0", "i1", "i2", "i0s0" };
	static const char *const sb[] = { "i0", "i1", "i2", "src1" };
	static const char *const sc[] = { "i0", "i1", "i2", "src2" };
	static const char *const msrc[] = { "i0", "i1", "i2", "x3", "src0", "src1", "src2", "x7" };
	enum usse1_mode sm = float_smode(w);
	struct usse1_opnd d = usse1_dst(dst_raw_noext(w), USSE1_MODE_PLAIN);
	struct usse1_opnd s0 = usse1_src0(usse1_src0_raw(w, USSE1_SRC0_EXT_NONE), sm);
	struct usse1_opnd s1 = usse1_src(usse1_src1_raw(w), sm);
	struct usse1_opnd s2 = usse1_src(usse1_src2_raw(w), sm);
	unsigned int s = USSE1_F(w, FD_SEC_LO, FD_SEC_HI);

	out_add(o, "%sfdual.%s.%s ", pred2_text[USSE1_F(w, FD_PRED_LO, FD_PRED_HI)],
		pri[fd_pri(w)], sec[s]);
	out_opnd(o, &d);
	out_add(o, ", ");
	out_opnd(o, &s0);
	out_add(o, ", ");
	out_mod(o, &s1, USSE1_B(w, FD_NEG1_POS), false);
	out_add(o, ", ");
	out_mod(o, &s2, USSE1_B(w, FD_NEG2_POS), false);
	out_add(o, " [");
	out_flag(o, w, USSE1_SKIPINV_POS, "skipinv");
	out_flag(o, w, USSE1_NOSCHED_POS, "nosched");
	out_flag(o, w, USSE1_SYNCS_POS, "syncs");
	out_rpt(o, USSE1_B(w, FD_RPT_POS));
	out_flag(o, w, USSE1_FMT_SEL_POS, "fmt");
	out_add(o, " sd=%s", sd[fd_sd(w)]);
	if (s == FD_SEC_VAL_MOV)
		out_add(o, " msrc=%s", msrc[fd_msrc(w)]);
	else
		out_add(o, " sb=%s sc=%s", sb[USSE1_F(w, FD_SB_LO, FD_SB_HI)], sc[fd_sc(w)]);
	out_add(o, "]");
}

int sgxemu_usse1_float_format(uint64_t w, uint8_t fc, char *buf, size_t len)
{
	unsigned int cls = USSE1_F(w, USSE1_CLASS_LO, USSE1_CLASS_HI);
	struct out o = { .n = 0 };

	o.b[0] = '\0';
	switch (cls) {
	case USSE1_CLASS_VAL_FMAD:
	case USSE1_CLASS_VAL_FDP:
	case USSE1_CLASS_VAL_FMINMAX:
	case USSE1_CLASS_VAL_FDERIV:
		if (!format_float(&o, w, cls))
			return -1;
		break;
	case USSE1_CLASS_VAL_FSCALAR:
		if (!format_scalar(&o, w))
			return -1;
		break;
	case USSE1_CLASS_VAL_FMAD16:
		format_fmad16(&o, w);
		break;
	case USSE1_CLASS_VAL_EFO:
		format_efo(&o, w, fc);
		break;
	case USSE1_CLASS_VAL_PCK:
		format_pck(&o, w);
		break;
	case USSE1_CLASS_VAL_SOP2:
	case USSE1_CLASS_VAL_SOP3:
	case USSE1_CLASS_VAL_SOPWM:
	case USSE1_CLASS_VAL_IMA8:
	case USSE1_CLASS_VAL_DOT:
	case USSE1_CLASS_VAL_FPMA:
		format_lowp(&o, w, cls, fc);
		break;
	case USSE1_CLASS_VAL_FDUAL:
		format_fdual(&o, w);
		break;
	default:
		return -1;
	}
	tidy(o.b);
	return snprintf(buf, len, "%s", o.b);
}

/* ---- execution: values ---------------------------------------------------- */

static int fail(struct sgxemu *e, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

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

/* f32 bits to a value and back, denormals flushed to zero (model) */
static float f32_get(uint32_t b)
{
	float f;

	if (FIELD_GET(IEEE_F32_EXP_MASK, b) == IEEE_F32_EXP_VAL_ZERO)
		b &= IEEE_F32_SIGN_FLAG;
	memcpy(&f, &b, sizeof(f));
	return f;
}

static uint32_t f32_put(float f)
{
	uint32_t b;

	memcpy(&b, &f, sizeof(b));
	if (FIELD_GET(IEEE_F32_EXP_MASK, b) == IEEE_F32_EXP_VAL_ZERO)
		b &= IEEE_F32_SIGN_FLAG;
	return b;
}

static float f16_get(uint16_t h);
static uint16_t f16_put(double x, bool to_zero);

/* for usse1.c: an IEEE half as f32 bits, and f32 bits as a half (to nearest even) */
uint32_t sgxemu_usse1_f16_bits(uint16_t h)
{
	return f32_put(f16_get(h));
}

uint16_t sgxemu_usse1_f16_of_bits(uint32_t f)
{
	return f16_put(f32_get(f), false);
}

/* an IEEE half, exactly (subnormals included) */
static float f16_get(uint16_t h)
{
	unsigned int exp = FIELD_GET(IEEE_F16_EXP_MASK, h);
	unsigned int mant = FIELD_GET(IEEE_F16_MANT_MASK, h);
	double v;

	if (exp == IEEE_F16_EXP_VAL_MAX)
		v = mant ? NAN : INFINITY;
	else if (exp == IEEE_F16_EXP_VAL_ZERO)
		v = ldexp((double)mant, IEEE_F16_SUBNORMAL_EXP);
	else
		v = ldexp((double)(mant | BIT(IEEE_F16_MANT_BITS)),
			  (int)exp - IEEE_F16_BIAS - IEEE_F16_MANT_BITS);
	return (float)((h & IEEE_F16_SIGN_FLAG) ? -v : v);
}

static double round_even(double x)
{
	double f = floor(x), d = x - f;

	if (d > 0.5 || (d == 0.5 && fmod(f, 2.0) != 0.0))
		f += 1.0;
	return f;
}

/* a value to an IEEE half: round to nearest even, or toward zero (@to_zero) */
static uint16_t f16_put(double x, bool to_zero)
{
	uint16_t sign = signbit(x) ? IEEE_F16_SIGN_FLAG : 0;
	double a = fabs(x), q;
	int e;

	if (isnan(x))
		return sign | IEEE_F16_VAL_QNAN;
	if (isinf(x))
		return sign | (to_zero ? IEEE_F16_VAL_MAX_FINITE : IEEE_F16_VAL_INF);
	if (a == 0.0)
		return sign;
	frexp(a, &e);
	e--;				/* a = 1.m * 2^e */
	if (e < IEEE_F16_EMIN)
		e = IEEE_F16_EMIN;	/* subnormal: count 2^-24 units */
	q = ldexp(a, IEEE_F16_MANT_BITS - e);
	q = to_zero ? floor(q) : round_even(q);
	/* q counts 2^(e - 10) units: 1024-2048 normal, below 1024 subnormal at e = -14 */
	if (q >= (double)BIT(IEEE_F16_MANT_BITS + 1)) {
		q /= 2;
		e++;
	}
	if (e > IEEE_F16_BIAS)
		return sign | (to_zero ? IEEE_F16_VAL_MAX_FINITE : IEEE_F16_VAL_INF);
	if (q < (double)BIT(IEEE_F16_MANT_BITS))
		return sign | (uint16_t)q;
	return sign | (uint16_t)((uint32_t)(e + IEEE_F16_BIAS) << IEEE_F16_EXP_SHIFT |
				 ((uint32_t)q & IEEE_F16_MANT_MASK));
}

/* each product and sum rounds to f32 once: a double holds a float product exactly */
static float f32_mul(float a, float b)
{
	return (float)((double)a * (double)b);
}

static float f32_add(float a, float b)
{
	return (float)((double)a + (double)b);
}

static float fl_mods(float v, bool abs, bool neg)
{
	if (abs)
		v = fabsf(v);
	return neg ? -v : v;
}

/* a C10 channel: signed 10-bit, channel 3 bits 30-31 unsigned */
static int c10_chan_get(uint32_t reg, unsigned int ch)
{
	uint32_t v;

	if (ch >= C10_CHAN3)
		return (int)FIELD_GET(C10_CHAN3_MASK, reg);
	v = (reg >> (C10_CHAN_BITS * ch)) & C10_CHAN_MASK;
	return (v & C10_CHAN_SIGN_FLAG) ? (int)v - (int)BIT(C10_CHAN_BITS) : (int)v;
}

static int clampi(int64_t v, int lo, int hi)
{
	return v < lo ? lo : v > hi ? hi : (int)v;
}

static uint32_t c10_chan_set(uint32_t reg, unsigned int ch, int64_t v)
{
	if (ch >= C10_CHAN3)
		return (reg & ~C10_CHAN3_MASK) |
		       FIELD_PREP(C10_CHAN3_MASK, (uint32_t)clampi(v, 0, C10_CHAN3_MAX));
	reg &= ~(C10_CHAN_MASK << (C10_CHAN_BITS * ch));
	v = clampi(v, C10_MIN, C10_MAX);
	return reg | ((uint32_t)v & C10_CHAN_MASK) << (C10_CHAN_BITS * ch);
}

/* hw 1's C10 read: clamp(v / 255, -2, 2) */
static double c10_value(uint32_t reg, unsigned int ch)
{
	double v = (double)c10_chan_get(reg, ch) / C10_ONE;

	return v > C10_READ_LIMIT ? C10_READ_LIMIT : v < -C10_READ_LIMIT ? -C10_READ_LIMIT : v;
}

/* ---- execution: operands -------------------------------------------------- */

/* how a repeat steps an operand: not at all, by the task's MOE state, or by one */
enum step { STEP_NONE, STEP_MOE, STEP_ONE };

static bool reg_kind(const struct usse1_opnd *o)
{
	return o->kind == USSE1_KIND_R || o->kind == USSE1_KIND_O || o->kind == USSE1_KIND_PA ||
	       o->kind == USSE1_KIND_SA;
}

static int moe_steps(const struct sgxemu_task *t, unsigned int slot, unsigned int k)
{
	if (t->moe_swz[slot])
		return (int)((t->moe_sel[slot] >> (MOE_SWZ_SEL_BITS * (k % MOE_SWZ_SELS))) &
			     MOE_SWZ_SEL_MASK);
	return (int)k * t->moe_inc[slot];
}

/*
 * Operand @o at repeat @k, and the k to hand usse1_read(). MOE stepping of an operand
 * that isn't an F16 register is usse1_read()'s own; an F16 register steps in halves
 * (hwt_p11), as does the inc bits' stepping by one. An immediate never steps.
 */
static struct usse1_opnd opnd_at(const struct sgxemu_task *t, const struct usse1_opnd *o,
				 unsigned int slot, unsigned int k, enum step s, unsigned int *rk)
{
	struct usse1_opnd r = *o;
	bool half = reg_kind(o) && o->fmt == USSE1_FMT_F16;
	int n;

	*rk = 0;
	if (!k || s == STEP_NONE)
		return r;
	if (s == STEP_MOE && !half) {
		*rk = k;
		return r;
	}
	n = s == STEP_MOE ? moe_steps(t, slot, k) : (int)k;
	if (half) {
		int h = (int)(o->num * HALVES_PER_REG + o->half) + n;

		if (h < 0)
			h = 0;
		r.num = (uint32_t)(h / HALVES_PER_REG);
		r.half = (uint8_t)(h % HALVES_PER_REG);
	} else if (o->kind != USSE1_KIND_IMM) {
		r.num = (uint32_t)((int)o->num + n);
	}
	return r;
}

static int opnd_fail(struct sgxemu *e, const char *name, const struct usse1_opnd *o, bool write)
{
	char t[OPND_TEXT_BYTES];

	usse1_opnd_text(t, sizeof(t), o);
	fail(e, "%s: %s %s is not modeled", name, write ? "a write to" : "a read of", t);
	return -1;
}

/* the 32 bits operand @o names at repeat @k; @at, if not NULL, gets the stepped operand */
static int rd(struct sgxemu *e, struct sgxemu_task *t, const char *name,
	      const struct usse1_opnd *o, unsigned int slot, unsigned int k, enum step s,
	      uint32_t *v, struct usse1_opnd *at)
{
	unsigned int rk;
	struct usse1_opnd a = opnd_at(t, o, slot, k, s, &rk);

	if (!usse1_read(e, t, &a, slot, rk, v))
		return opnd_fail(e, name, &a, false);
	if (at)
		*at = a;
	return 0;
}

static int wr(struct sgxemu *e, struct sgxemu_task *t, const char *name,
	      const struct usse1_opnd *o, unsigned int slot, unsigned int k, enum step s,
	      uint32_t v)
{
	unsigned int rk;
	struct usse1_opnd a = opnd_at(t, o, slot, k, s, &rk);

	if (!usse1_write(e, t, &a, slot, rk, v))
		return opnd_fail(e, name, &a, true);
	return 0;
}

/* a float operand's value: an F16 operand is its half, anything else an f32 */
static int rdf(struct sgxemu *e, struct sgxemu_task *t, const char *name,
	       const struct usse1_opnd *o, unsigned int slot, unsigned int k, enum step s, float *v)
{
	struct usse1_opnd a;
	uint32_t raw;

	if (rd(e, t, name, o, slot, k, s, &raw, &a))
		return -1;
	*v = a.fmt == USSE1_FMT_F16 ? f16_get(usse1_half_get(&a, raw)) : f32_get(raw);
	return 0;
}

/* an operand's 32 bits for a move: an F16 operand moves as its f32 value */
static int rd_move(struct sgxemu *e, struct sgxemu_task *t, const char *name,
		   const struct usse1_opnd *o, unsigned int slot, unsigned int k, uint32_t *v)
{
	struct usse1_opnd a;
	uint32_t raw;

	if (rd(e, t, name, o, slot, k, STEP_MOE, &raw, &a))
		return -1;
	*v = a.fmt == USSE1_FMT_F16 ? f32_put(f16_get(usse1_half_get(&a, raw))) : raw;
	return 0;
}

static bool sgx530(const struct sgxemu *e)
{
	return e->p && e->p->family == SGXEMU_FAMILY_SGX530;
}

/* the predicate: 1 run, 0 skip, -1 failed (pn) */
static int pred3_run(struct sgxemu *e, const struct sgxemu_task *t, uint64_t w)
{
	bool bad = false;
	bool run = usse1_pred3(t, USSE1_F(w, USSE1_PRED3_LO, USSE1_PRED3_HI), &bad);

	if (bad) {
		fail(e, "usse1: the predicate pn is not modeled");
		return -1;
	}
	return run;
}

static int ended(uint64_t w)
{
	return USSE1_B(w, USSE1_END_POS) ? SGXEMU_FLOAT_ENDED : SGXEMU_FLOAT_RAN;
}

/* the scalar functions (hw 1, and fdual's secondary) */
static float scalar_op(unsigned int op, float x)
{
	switch (op) {
	case SC_SUBOP_VAL_FRCP:
		return (float)(1.0 / (double)x);
	case SC_SUBOP_VAL_FRSQ:
		return (float)(1.0 / sqrt((double)x));		/* model: libm */
	case SC_SUBOP_VAL_FLOG2:
		return log2f(x);				/* model: libm */
	case SC_SUBOP_VAL_FEXP2:
		return exp2f(x);				/* model: libm */
	case SC_SUBOP_VAL_FSQRT:
		return (float)sqrt((double)x);
	case SC_SUBOP_VAL_FSIN:
		return (float)sin((double)x * QUARTER_TURN_RAD);	/* model: libm */
	}
	return (float)cos((double)x * QUARTER_TURN_RAD);		/* model: libm */
}

/* ---- hw 0, 2, 3, 4 ------------------------------------------------------- */

struct fl_ops {
	struct usse1_opnd d, s[3];
	bool s0abs, s0neg, s1neg, s1abs, s2neg, s2abs;
	enum step step[3], dstep;
};

static int fl_srcs(struct sgxemu *e, struct sgxemu_task *t, const char *name,
		   const struct fl_ops *f, unsigned int k, bool three, float v[3])
{
	if (three && rdf(e, t, name, &f->s[0], USSE1_SLOT_SRC0, k, f->step[0], &v[0]))
		return -1;
	if (rdf(e, t, name, &f->s[1], USSE1_SLOT_SRC1, k, f->step[1], &v[1]) ||
	    rdf(e, t, name, &f->s[2], USSE1_SLOT_SRC2, k, f->step[2], &v[2]))
		return -1;
	v[0] = fl_mods(v[0], f->s0abs, f->s0neg);
	v[1] = fl_mods(v[1], f->s1abs, f->s1neg);
	v[2] = fl_mods(v[2], f->s2abs, f->s2neg);
	return 0;
}

/* fdsx/fdsy: src1 at the far pixel less at the quad's pixel at even x, odd y (model) */
static int fl_deriv(struct sgxemu *e, struct sgxemu_task *t, const char *name,
		    const struct fl_ops *f, unsigned int k, bool dsy, float *out)
{
	unsigned int base = SGXEMU_QUAD_Y_FLAG;
	struct sgxemu_task *n0, *n1;
	float v0, v1;

	if (!t->quad) {
		*out = 0.0f;		/* model: no quad, no neighbors */
		return 0;
	}
	n0 = t->quad->t[dsy ? 0 : base];
	n1 = t->quad->t[dsy ? base : base | SGXEMU_QUAD_X_FLAG];
	if (!n0 || !n1 || n0->failed || n1->failed) {
		fail(e, "%s: a neighbor in the quad has no task", name);
		return -1;
	}
	if (rdf(e, n0, name, &f->s[1], USSE1_SLOT_SRC1, k, f->step[1], &v0) ||
	    rdf(e, n1, name, &f->s[1], USSE1_SLOT_SRC1, k, f->step[1], &v1))
		return -1;
	v0 = fl_mods(v0, f->s1abs, f->s1neg);
	v1 = fl_mods(v1, f->s1abs, f->s1neg);
	*out = f32_add(v1, -v0);
	return 0;
}

/*
 * hw 0's result. One function for exec_float() and the code cache's sgxemu_usse1_fmad(),
 * never inlined: which NaN a sum or product of two NaNs keeps is the compiled code's, so
 * both must run the same code.
 */
static __attribute__((noinline)) float fl0_value(unsigned int sub, float v0, float v1, float v2)
{
	switch (sub) {
	case FL0_SUBOP_VAL_FMAD:
		return f32_add(f32_mul(v0, v1), v2);
	case FL0_SUBOP_VAL_FADM:
		return f32_mul(f32_add(v0, v1), v2);
	case FL0_SUBOP_VAL_FMSA:
		return f32_add(f32_mul(v0, v0), f32_mul(v1, v2));
	default:
		return f32_add(v1, -floorf(v2));
	}
}

static int exec_float(struct sgxemu *e, struct sgxemu_task *t, uint64_t w, unsigned int cls)
{
	static const char *const n0[] = { "fmad", "fadm", "fmsa", "fsubflr" };
	enum usse1_mode sm = float_smode(w);
	unsigned int sub = USSE1_F(w, FL_SUBOP_LO, FL_SUBOP_HI);
	unsigned int iters = USSE1_F(w, FL_RPT_LO, FL_RPT_HI) + 1, mask = ~0u;
	bool moe = USSE1_B(w, FL_MOE_POS), three = false;
	float acc0 = 0.0f, acc1 = 0.0f;
	const char *name = "fdp";
	struct fl_ops f;
	int run;

	switch (cls) {
	case USSE1_CLASS_VAL_FMAD:
		name = n0[sub];
		three = sub != FL0_SUBOP_VAL_FSUBFLR;
		break;
	case USSE1_CLASS_VAL_FDP:
		if (sub == FL2_SUBOP_VAL_FDP && USSE1_B(w, FDPC_FLAG_POS))
			return fail(e, "fdpc: the clip-plane result is unconfirmed, not modeled");
		if (sub == FL2_SUBOP_VAL_FDDPC)
			return fail(e, "fddpc: clip planes are unconfirmed, not modeled");
		if (sub == FL2_SUBOP_VAL_FDDP) {
			name = "fddp";
			three = true;
		} else if (sub != FL2_SUBOP_VAL_FDP) {
			return fail(e, "hw 2 sub-op %u is not a form", sub);
		}
		break;
	case USSE1_CLASS_VAL_FMINMAX:
		if (sub > FL3_SUBOP_VAL_FMINMAX)
			return fail(e, "hw 3 sub-op %u is not a form", sub);
		name = sub == FL3_SUBOP_VAL_FMAXMIN ? "fmaxmin" : "fminmax";
		three = true;
		break;
	default:
		if (sub > FL4_SUBOP_VAL_FDSY)
			return fail(e, "hw 4 sub-op %u is not a form", sub);
		name = sub == FL4_SUBOP_VAL_FDSX ? "fdsx" : "fdsy";
		break;
	}
	run = pred3_run(e, t, w);
	if (run < 0)
		return SGXEMU_FLOAT_FAILED;
	if (!run)
		return SGXEMU_FLOAT_RAN;	/* model: skipped, [end] or not, as usse1.c (emu.py) */

	memset(&f, 0, sizeof(f));
	f.d = usse1_dst(cls == USSE1_CLASS_VAL_FDP && sub == FL2_SUBOP_VAL_FDDP ?
			dst_raw_noext(w) : usse1_dst_raw(w), USSE1_MODE_PLAIN);
	f.s[0] = usse1_src0(usse1_src0_raw(w, USSE1_SRC0_EXT_NONE), sm);
	f.s[1] = usse1_src(usse1_src1_raw(w), sm);
	f.s[2] = usse1_src(usse1_src2_raw(w), sm);
	f.s0abs = USSE1_B(w, FL_S0ABS_POS);
	f.s1neg = USSE1_B(w, FL_S1NEG_POS);
	f.s1abs = USSE1_B(w, FL_S1ABS_POS);
	f.s2neg = USSE1_B(w, FL_S2NEG_POS);
	f.s2abs = USSE1_B(w, FL_S2ABS_POS);
	if (sgx530(e)) {
		/* h21 rcnt, h12-15 count - 1 or the mask; a count steps everything; h7 negates */
		unsigned int rm = USSE1_F(w, FL530_RPTMASK_LO, FL530_RPTMASK_HI);

		if (moe) {
			iters = rm + 1;
		} else {
			iters = RM_ITERS;
			mask = rm;
		}
		for (unsigned int i = 0; i < 3; i++)
			f.step[i] = STEP_MOE;
		f.dstep = STEP_MOE;
		f.s0neg = f.s0abs;
		f.s0abs = false;
	} else {
		f.step[0] = moe ? STEP_MOE : USSE1_B(w, FL_INC0_POS) ? STEP_ONE : STEP_NONE;
		f.step[1] = moe ? STEP_MOE : USSE1_B(w, FL_INC1_POS) ? STEP_ONE : STEP_NONE;
		f.step[2] = moe ? STEP_MOE : USSE1_B(w, FL_INC2_POS) ? STEP_ONE : STEP_NONE;
		/* the destination steps every iteration (hwt_p1) */
		f.dstep = moe ? STEP_MOE : STEP_ONE;
	}

	for (unsigned int k = 0; k < iters; k++) {
		float v[3] = { 0.0f, 0.0f, 0.0f }, r;

		if (!(mask & BIT(k)))
			continue;
		if (cls == USSE1_CLASS_VAL_FDERIV) {
			if (fl_deriv(e, t, name, &f, k, sub == FL4_SUBOP_VAL_FDSY, &r))
				return SGXEMU_FLOAT_FAILED;
		} else {
			if (fl_srcs(e, t, name, &f, k, three, v))
				return SGXEMU_FLOAT_FAILED;
			switch (cls) {
			case USSE1_CLASS_VAL_FMAD:
				r = fl0_value(sub, v[0], v[1], v[2]);
				break;
			case USSE1_CLASS_VAL_FDP:
				/*
				 * fdp sums s1 * s2 over the repeat and writes only the last
				 * iteration's destination (hwt_p7); fddp sums s0 * s1 into it and
				 * s0 * s2 into i<n> (hwt_gaps; what a repeat sums is model)
				 */
				if (sub == FL2_SUBOP_VAL_FDDP) {
					acc0 = f32_add(acc0, f32_mul(v[0], v[1]));
					acc1 = f32_add(acc1, f32_mul(v[0], v[2]));
				} else {
					acc0 = f32_add(acc0, f32_mul(v[1], v[2]));
				}
				if (k + 1 < iters)
					continue;
				r = acc0;
				break;
			default:
				if (sgx530(e))		/* two sources (ISA.md "SGX530") */
					r = sub == FL3_SUBOP_VAL_FMINMAX ? fmaxf(v[1], v[2]) :
									   fminf(v[1], v[2]);
				else if (sub == FL3_SUBOP_VAL_FMINMAX)
					r = fminf(fmaxf(v[0], v[1]), v[2]);
				else
					r = fmaxf(fminf(v[0], v[2]), v[1]);
				break;
			}
		}
		if (wr(e, t, name, &f.d, USSE1_SLOT_DST, k, f.dstep, f32_put(r)))
			return SGXEMU_FLOAT_FAILED;
	}
	if (cls == USSE1_CLASS_VAL_FDP && sub == FL2_SUBOP_VAL_FDDP) {
		t->i[USSE1_B(w, FDDP_IDST_POS)] = f32_put(acc1);
		t->dirty |= SGXEMU_TASK_DIRTY_IV_FLAG;
	}
	return ended(w);
}

/* ---- hw 1 ---------------------------------------------------------------- */

static int exec_scalar(struct sgxemu *e, struct sgxemu_task *t, uint64_t w)
{
	static const char *const names[] = {
		"frcp", "frsq", "flog2", "fexp2", "fsqrt", "fsin", "fcos",
	};
	unsigned int sub = USSE1_F(w, SC_SUBOP_LO, SC_SUBOP_HI) |
			   USSE1_B(w, SC_SUBOP2_POS) << SC_SUBOP2_SHIFT;
	unsigned int chan = USSE1_F(w, SC_CHAN_LO, SC_CHAN_HI);
	unsigned int rm = USSE1_F(w, USSE1_RPTMASK_LO, USSE1_RPTMASK_HI), iters, mask, op;
	bool f16 = USSE1_B(w, SC_F16_POS), c10 = USSE1_B(w, SC_C10_POS);
	bool f16d = USSE1_B(w, SC_F16D_POS), hi = chan & SC_CHAN_HALF_FLAG;
	struct usse1_opnd d = usse1_dst(usse1_dst_raw(w), USSE1_MODE_PLAIN);
	struct usse1_opnd s = usse1_src(usse1_src1_raw(w), USSE1_MODE_PLAIN);
	const char *name;
	int run;

	if (sub > SC_SUBOP_VAL_LAST)
		return fail(e, "hw 1 sub-op %u is not a form", sub);
	name = names[sub];
	run = pred3_run(e, t, w);
	if (run < 0)
		return SGXEMU_FLOAT_FAILED;
	if (!run)
		return SGXEMU_FLOAT_RAN;	/* model: skipped, [end] or not, as usse1.c (emu.py) */
	if (f16 && c10)
		return fail(e, "%s: an F16 and C10 source at once is not modeled", name);
	op = sgx530(e) ? sub & SC530_SUBOP_ALIAS_MASK : sub;
	if (USSE1_B(w, USSE1_RCNT_POS)) {
		iters = rm + 1;
		mask = ~0u;
	} else {
		/* bit n writes iteration n; model: mask 0 writes iteration 0 (see the top) */
		iters = RM_ITERS;
		mask = rm ? rm : BIT(0);
	}
	for (unsigned int k = 0; k < iters; k++) {
		uint32_t raw, out;
		float x, r;

		if (!(mask & BIT(k)))
			continue;
		if (rd(e, t, name, &s, USSE1_SLOT_SRC1, k, STEP_MOE, &raw, NULL))
			return SGXEMU_FLOAT_FAILED;
		if (f16)
			x = f16_get((uint16_t)(hi ? raw >> F16_HI_SHIFT : raw & F16_HALF_MASK));
		else if (c10)
			x = (float)c10_value(raw, chan);
		else
			x = f32_get(raw);
		x = fl_mods(x, USSE1_B(w, SC_S1ABS_POS), USSE1_B(w, SC_S1NEG_POS));
		r = scalar_op(op, x);
		/* f16d: an F16 result in the source's half, the other half zeroed (hwt_p3) */
		if (f16d && f16) {
			uint32_t h = f16_put(r, false);

			out = hi ? h << F16_HI_SHIFT : h;
		} else {
			out = f32_put(r);
		}
		if (wr(e, t, name, &d, USSE1_SLOT_DST, k, STEP_MOE, out))
			return SGXEMU_FLOAT_FAILED;
	}
	return ended(w);
}

/* ---- hw 6 (fmad16) ------------------------------------------------------- */

/* the two F16 lanes of a source under swizzle @swz */
static void fmad16_lanes(uint32_t raw, unsigned int swz, float v[F16_LANES])
{
	uint16_t lo = (uint16_t)(raw & F16_HALF_MASK), hi = (uint16_t)(raw >> F16_HI_SHIFT);

	switch (swz) {
	case F16M_SWZ_VAL_LL:
		hi = lo;
		break;
	case F16M_SWZ_VAL_HH:
		lo = hi;
		break;
	case F16M_SWZ_VAL_F32:
		/* the register as an f32, rounded to F16 for both lanes (hwt_p4, hwt_p7) */
		lo = hi = f16_put(f32_get(raw), false);
		break;
	}
	v[0] = f16_get(lo);
	v[1] = f16_get(hi);
}

/* an F16 product or sum, rounded to nearest (hwt_p7); model: not fused, as fmad */
static float f16_round(double x)
{
	return f16_get(f16_put(x, false));
}

static int exec_fmad16(struct sgxemu *e, struct sgxemu_task *t, uint64_t w)
{
	struct usse1_opnd d = usse1_dst(usse1_dst_raw(w), USSE1_MODE_PLAIN);
	struct usse1_opnd s[3] = {
		usse1_src0(usse1_src0_raw(w, USSE1_SRC0_EXT_NONE), USSE1_MODE_PLAIN),
		usse1_src(usse1_src1_raw(w), USSE1_MODE_PLAIN),
		usse1_src(usse1_src2_raw(w), USSE1_MODE_PLAIN),
	};
	static const unsigned int inc_pos[] = { FL_INC0_POS, FL_INC1_POS, FL_INC2_POS };
	unsigned int iters = USSE1_B(w, F16M_RPT_POS) + 1;
	bool s0abs = USSE1_B(w, FL_S0ABS_POS);
	bool s1abs = USSE1_B(w, FL_S1ABS_POS), s1neg = USSE1_B(w, FL_S1NEG_POS);
	bool s2abs = USSE1_B(w, FL_S2ABS_POS), s2neg = USSE1_B(w, FL_S2NEG_POS);
	int run = pred3_run(e, t, w);

	if (run < 0)
		return SGXEMU_FLOAT_FAILED;
	if (!run)
		return SGXEMU_FLOAT_RAN;
	for (unsigned int k = 0; k < iters; k++) {
		float v[3][F16_LANES];
		uint32_t out = 0;

		for (unsigned int i = 0; i < 3; i++) {
			uint32_t raw;
			enum step st = USSE1_B(w, inc_pos[i]) ? STEP_ONE : STEP_NONE;

			if (rd(e, t, "fmad16", &s[i], USSE1_SLOT_SRC0 + i, k, st, &raw, NULL))
				return SGXEMU_FLOAT_FAILED;
			fmad16_lanes(raw, fmad16_swz(w, i), v[i]);
		}
		for (unsigned int l = 0; l < F16_LANES; l++) {
			float a = fl_mods(v[0][l], s0abs, false);
			float b = fl_mods(v[1][l], s1abs, s1neg);
			float c = fl_mods(v[2][l], s2abs, s2neg);
			float p = f16_round((double)a * (double)b);
			uint32_t h = f16_put((double)p + (double)c, false);

			out |= l ? h << F16_HI_SHIFT : h;
		}
		/* model: the destination steps every iteration, as hw 0's */
		if (wr(e, t, "fmad16", &d, USSE1_SLOT_DST, k, STEP_ONE, out))
			return SGXEMU_FLOAT_FAILED;
	}
	return SGXEMU_FLOAT_RAN;
}

/* ---- hw 8 (pck) ---------------------------------------------------------- */

/* a pck value: a float, or an integer (a C10 channel is its signed 1/255 count) */
struct pval {
	bool isf;
	double f;
	int64_t i;
};

static int64_t sext(uint32_t v, uint32_t sign)
{
	return (v & sign) ? (int64_t)v - 2 * (int64_t)sign : (int64_t)v;
}

/* source lane @l: a byte, a half (l >> 1), the register, or a C10 channel */
static struct pval pck_get(uint32_t raw, unsigned int fmt, unsigned int l)
{
	struct pval v = { .isf = false };
	uint32_t byte = (raw >> (U8_LANE_BITS * l)) & U8_LANE_MASK;
	uint32_t half = (raw >> (U16_LANE_BITS * (l / HALVES_PER_REG))) & F16_HALF_MASK;

	switch (fmt) {
	case PCK_FMT_VAL_U8:
		v.i = byte;
		break;
	case PCK_FMT_VAL_S8:
		v.i = sext(byte, S8_SIGN_FLAG);
		break;
	case PCK_FMT_VAL_U16:
		v.i = half;
		break;
	case PCK_FMT_VAL_S16:
		v.i = sext(half, S16_SIGN_FLAG);
		break;
	case PCK_FMT_VAL_F16:
		v.isf = true;
		v.f = f16_get((uint16_t)half);
		break;
	case PCK_FMT_VAL_F32:
		v.isf = true;
		v.f = f32_get(raw);
		break;
	default:
		v.i = c10_chan_get(raw, l);
		break;
	}
	return v;
}

/* the integer formats' normalized one (scale), and their ranges */
static double pck_one(unsigned int fmt)
{
	switch (fmt) {
	case PCK_FMT_VAL_S8: return S8_MAX;
	case PCK_FMT_VAL_U16: return U16_MAX;
	case PCK_FMT_VAL_S16: return S16_MAX;
	}
	return U8_MAX;			/* u8, and C10's 1.0 */
}

static void pck_range(unsigned int fmt, unsigned int lane, int *lo, int *hi)
{
	switch (fmt) {
	case PCK_FMT_VAL_U8: *lo = 0; *hi = U8_MAX; return;
	case PCK_FMT_VAL_S8: *lo = S8_MIN; *hi = S8_MAX; return;
	case PCK_FMT_VAL_U16: *lo = 0; *hi = U16_MAX; return;
	case PCK_FMT_VAL_S16: *lo = S16_MIN; *hi = S16_MAX; return;
	}
	*lo = lane == C10_CHAN3 ? 0 : C10_MIN;
	*hi = lane == C10_CHAN3 ? C10_CHAN3_MAX : C10_MAX;
}

static double round_mode(double x, unsigned int rnd)
{
	switch (rnd) {
	case PCK_RND_VAL_DOWN: return floor(x);
	case PCK_RND_VAL_UP: return ceil(x);
	case PCK_RND_VAL_ZERO: return trunc(x);
	}
	return round_even(x);
}

/*
 * One lane converted (ISA.md "hw 08", hwt_p4, hwt_int): f32 -> u8 [scale] is x * 255
 * rounded to nearest (1/510 -> 1: model, ties away) whatever rnd says; another float ->
 * integer rounds to nearest even (rnd with scale), and saturates; f32 -> f16 truncates
 * (model: every source to f16 does); [rint] rounds a float -> float pair by rnd; an
 * integer -> float pair is the integer, or with scale over the format's one. C10 is
 * always a 1/255 fraction (model). Integer -> integer copies and saturates (model).
 * The result is a float destination's bits, or an integer destination's value.
 */
static int64_t pck_conv(struct pval v, unsigned int sf, unsigned int df, unsigned int lane,
			bool l18, unsigned int rnd)
{
	int lo, hi;

	if (pck_fmt_float(df)) {
		double x;

		if (v.isf)
			x = l18 ? round_mode(v.f, rnd) : v.f;
		else if (sf == PCK_FMT_VAL_C10)
			x = fmax(fmin((double)v.i / C10_ONE, C10_READ_LIMIT), -C10_READ_LIMIT);
		else
			x = l18 ? (double)v.i / pck_one(sf) : (double)v.i;
		if (df == PCK_FMT_VAL_F32)
			return f32_put((float)x);
		return f16_put(x, true);
	}
	pck_range(df, lane, &lo, &hi);
	if (v.isf) {
		double y = v.f;

		if (isnan(y))
			return 0;
		if (l18 || df == PCK_FMT_VAL_C10)
			y *= pck_one(df);
		if (l18 && df == PCK_FMT_VAL_U8)
			y = floor(y + 0.5);
		else if (l18)
			y = round_mode(y, rnd);
		else
			y = round_even(y);
		return y < lo ? lo : y > hi ? hi : (int64_t)y;
	}
	return clampi(v.i, lo, hi);
}

static int exec_pck(struct sgxemu *e, struct sgxemu_task *t, uint64_t w)
{
	static const char *const fmt[] = { "u8", "s8", "o8", "u16", "s16", "f16", "f32", "c10" };
	unsigned int df = USSE1_F(w, PCK_DFMT_LO, PCK_DFMT_HI);
	unsigned int sf = USSE1_F(w, PCK_SFMT_LO, PCK_SFMT_HI);
	unsigned int l[2] = { USSE1_F(w, PCK_L1_LO, PCK_L1_HI), USSE1_F(w, PCK_L2_LO, PCK_L2_HI) };
	unsigned int dmask = USSE1_F(w, PCK_DMASK_LO, PCK_DMASK_HI);
	unsigned int rnd = USSE1_F(w, PCK_RND_LO, PCK_RND_HI);
	unsigned int rm = USSE1_F(w, USSE1_RPTMASK_LO, USSE1_RPTMASK_HI), iters, mask;
	unsigned int lanes, lane_bytes;
	bool l18 = USSE1_B(w, PCK_L18_POS);
	struct usse1_opnd d = usse1_dst(usse1_dst_raw(w), USSE1_MODE_PLAIN);
	struct usse1_opnd s[2] = {
		usse1_src(usse1_src1_raw(w), USSE1_MODE_PLAIN),
		usse1_src(usse1_src2_raw(w), USSE1_MODE_PLAIN),
	};
	char name[16];
	int run;

	snprintf(name, sizeof(name), "pck.%s.%s", fmt[df], fmt[sf]);
	run = pred3_run(e, t, w);
	if (run < 0)
		return SGXEMU_FLOAT_FAILED;
	if (!run)
		return SGXEMU_FLOAT_RAN;	/* model: skipped, [end] or not, as usse1.c (emu.py) */
	if (df == PCK_FMT_VAL_O8 || sf == PCK_FMT_VAL_O8)
		return fail(e, "%s: o8 is not modeled (the name is a guess)", name);
	if (USSE1_B(w, USSE1_RCNT_POS)) {
		iters = rm + 1;
		mask = ~0u;
	} else {
		iters = RM_ITERS;
		mask = rm;
	}
	switch (df) {
	case PCK_FMT_VAL_U8:
	case PCK_FMT_VAL_S8:
		lanes = 4;
		lane_bytes = 1;
		break;
	case PCK_FMT_VAL_U16:
	case PCK_FMT_VAL_S16:
	case PCK_FMT_VAL_F16:
		lanes = 2;
		lane_bytes = 2;
		break;
	case PCK_FMT_VAL_F32:
		lanes = 1;
		lane_bytes = 4;
		break;
	default:
		lanes = LOWP_LANES;	/* C10: dmask bit n is channel n (model) */
		lane_bytes = 0;
		break;
	}
	for (unsigned int k = 0; k < iters; k++) {
		uint32_t raw[2], old = 0, out;
		unsigned int next = 0;

		if (!(mask & BIT(k)))
			continue;
		if (rd(e, t, name, &s[0], USSE1_SLOT_SRC1, k, STEP_MOE, &raw[0], NULL) ||
		    rd(e, t, name, &s[1], USSE1_SLOT_SRC2, k, STEP_MOE, &raw[1], NULL))
			return SGXEMU_FLOAT_FAILED;
		if (dmask != PCK_DMASK_ALL &&
		    rd(e, t, name, &d, USSE1_SLOT_DST, k, STEP_MOE, &old, NULL))
			return SGXEMU_FLOAT_FAILED;
		out = old;
		/* the enabled lanes, low to high, take src1, src2, src1, src2 (hwt_p4) */
		for (unsigned int i = 0; i < lanes; i++) {
			unsigned int which;
			int64_t v;

			uint32_t lane_dmask = lane_bytes ?
				GENMASK(lane_bytes * (i + 1) - 1, lane_bytes * i) : BIT(i);

			if (!(dmask & lane_dmask))
				continue;
			which = next++ % 2;
			v = pck_conv(pck_get(raw[which], sf, l[which]), sf, df, i, l18, rnd);
			if (!lane_bytes) {
				out = c10_chan_set(out, i, v);
				continue;
			}
			/* a lane's bytes go in where dmask enables them */
			for (unsigned int b = 0; b < lane_bytes; b++) {
				unsigned int byte = lane_bytes * i + b;
				uint32_t bm = U8_LANE_MASK << (U8_LANE_BITS * byte);
				uint32_t bits = ((uint32_t)v >> (U8_LANE_BITS * b)) & U8_LANE_MASK;

				if (dmask & BIT(byte))
					out = (out & ~bm) | bits << (U8_LANE_BITS * byte);
			}
		}
		if (wr(e, t, name, &d, USSE1_SLOT_DST, k, STEP_MOE, out))
			return SGXEMU_FLOAT_FAILED;
	}
	return ended(w);
}

/* ---- the lowp classes ------------------------------------------------------ */

/* an operand's four lanes in signed 1/255 units: U8 bytes, or C10 channels (alpha ch 0) */
struct lc {
	int c[LOWP_LANES];
};

static struct lc lowp_get(uint32_t raw, const struct usse1_opnd *o)
{
	struct lc v;

	if (o->fmt == USSE1_FMT_C10) {
		for (unsigned int i = 0; i < C10_COLOR_CHANS; i++)
			v.c[i] = c10_chan_get(raw, i);
		v.c[LOWP_ALPHA] = v.c[0];	/* hwt_p7/p8 */
	} else {
		for (unsigned int i = 0; i < LOWP_LANES; i++)
			v.c[i] = (int)((raw >> (U8_LANE_BITS * i)) & U8_LANE_MASK);
	}
	return v;
}

/* the lanes of @mask written over @old: U8 clamps to a byte, C10 to 10 bits (alpha dropped) */
static uint32_t lowp_put(const struct usse1_opnd *d, uint32_t old, const struct lc *v,
			 unsigned int mask)
{
	uint32_t out = old;

	if (d->fmt == USSE1_FMT_C10) {
		/* a whole write zeroes bits 30-31 (hwt_p6) */
		if ((mask & GENMASK(C10_COLOR_CHANS - 1, 0)) == GENMASK(C10_COLOR_CHANS - 1, 0))
			out &= ~C10_CHAN3_MASK;
		for (unsigned int i = 0; i < C10_COLOR_CHANS; i++)
			if (mask & BIT(i))
				out = c10_chan_set(out, i, v->c[i]);
		return out;
	}
	for (unsigned int i = 0; i < LOWP_LANES; i++) {
		uint32_t bm = U8_LANE_MASK << (U8_LANE_BITS * i);

		if (mask & BIT(i))
			out = (out & ~bm) |
			      (uint32_t)clampi(v->c[i], 0, U8_MAX) << (U8_LANE_BITS * i);
	}
	return out;
}

/* a * b / 255, rounded to nearest (model) */
static int lmul(int a, int b)
{
	int p = a * b;

	return p >= 0 ? (p + LOWP_MUL_HALF) / LOWP_ONE : -((-p + LOWP_MUL_HALF) / LOWP_ONE);
}

static int lcomb(unsigned int op, int a, int b)
{
	switch (op) {
	case LP_OP_VAL_ADD: return a + b;
	case LP_OP_VAL_SUB: return a - b;
	case LP_OP_VAL_MIN: return a < b ? a : b;
	}
	return a > b ? a : b;
}

/* what a select names */
enum lsel { LS_ZERO, LS_S0, LS_S0A, LS_S1, LS_S1A, LS_S2, LS_S2A, LS_ASAT, LS_BAD };

struct lsrc {
	struct lc s[3];
};

static int lsel_val(enum lsel sel, const struct lsrc *s, unsigned int lane)
{
	switch (sel) {
	case LS_S0: return s->s[0].c[lane];
	case LS_S0A: return s->s[0].c[LOWP_ALPHA];
	case LS_S1: return s->s[1].c[lane];
	case LS_S1A: return s->s[1].c[LOWP_ALPHA];
	case LS_S2: return s->s[2].c[lane];
	case LS_S2A: return s->s[2].c[LOWP_ALPHA];
	case LS_ASAT: {
		/* model: min(s1.a, 1 - s2.a), GL's SRC_ALPHA_SATURATE (as usse2_lowp.c) */
		int a = s->s[1].c[LOWP_ALPHA], b = LOWP_ONE - s->s[2].c[LOWP_ALPHA];

		return a < b ? a : b;
	}
	default:
		return 0;
	}
}

/* a select's value, its complement applied (1 - x) */
static int lsel_get(enum lsel sel, bool comp, const struct lsrc *s, unsigned int lane)
{
	int v = lsel_val(sel, s, lane);

	return comp ? LOWP_ONE - v : v;
}

/* the alpha select matching a color select (sop3's c2 alpha) */
static enum lsel lsel_alpha(enum lsel sel)
{
	switch (sel) {
	case LS_S0: return LS_S0A;
	case LS_S1: return LS_S1A;
	case LS_S2: return LS_S2A;
	default: return sel;
	}
}

static const enum lsel sop2_c_sel[] = {
	LS_ZERO, LS_S1, LS_S2, LS_S1A, LS_S2A, LS_ASAT, LS_BAD, LS_BAD,
};
static const enum lsel sop2_a_sel[] = { LS_ZERO, LS_S1A, LS_S2A, LS_BAD };
static const enum lsel sopwm_c_sel[] = {
	LS_ZERO, LS_ASAT, LS_S1, LS_S1A, LS_BAD, LS_BAD, LS_S2, LS_S2A,
};
static const enum lsel sop3_c_sel[] = {
	LS_ZERO, LS_ASAT, LS_S1, LS_S1A, LS_S0, LS_S0A, LS_S2, LS_S2A,
};
static const enum lsel sop3_a_sel[] = { LS_ZERO, LS_S0A, LS_S1A, LS_S2A };
static const enum lsel ima8_c0_sel[] = { LS_S0, LS_S1, LS_S0A, LS_S1A };
static const enum lsel ima8_c1_sel[] = { LS_S1, LS_S1A };
static const enum lsel ima8_c2_sel[] = { LS_S2, LS_S2A };
static const enum lsel ima8_a0_sel[] = { LS_S0A, LS_S1A };

struct lowp_ops {
	const char *name;
	struct usse1_opnd d, s[3];
	bool has_s0;
};

static int lowp_srcs(struct sgxemu *e, struct sgxemu_task *t, const struct lowp_ops *f,
		     unsigned int k, struct lsrc *v)
{
	for (unsigned int i = f->has_s0 ? 0 : 1; i < 3; i++) {
		uint32_t raw;

		if (rd(e, t, f->name, &f->s[i], USSE1_SLOT_SRC0 + i, k, STEP_MOE, &raw, NULL))
			return -1;
		v->s[i] = lowp_get(raw, &f->s[i]);
	}
	if (!f->has_s0)
		memset(&v->s[0], 0, sizeof(v->s[0]));
	return 0;
}

static int lowp_out(struct sgxemu *e, struct sgxemu_task *t, const struct lowp_ops *f,
		    unsigned int k, const struct lc *v, unsigned int mask)
{
	uint32_t old = 0;

	if (mask != GENMASK(LOWP_LANES - 1, 0) &&
	    rd(e, t, f->name, &f->d, USSE1_SLOT_DST, k, STEP_MOE, &old, NULL))
		return -1;
	return wr(e, t, f->name, &f->d, USSE1_SLOT_DST, k, STEP_MOE, lowp_put(&f->d, old, v, mask));
}

static int sel_bad(struct sgxemu *e, const char *name, const char *field, unsigned int v)
{
	return fail(e, "%s: %s select %u is not defined in the docs, not modeled", name, field, v);
}

/* sop2: rgb = (s1 * c1) cop (s2 * c2), a = (s1a * a1) aop (s2a * a2) (hwt_p6) */
static int run_sop2(struct sgxemu *e, struct sgxemu_task *t, uint64_t w, const struct lowp_ops *f)
{
	unsigned int c1 = USSE1_F(w, LP_C1SEL_LO, LP_C1SEL_HI);
	unsigned int c2 = USSE1_F(w, LP_C2SEL_LO, LP_C2SEL_HI);
	unsigned int a1 = USSE1_F(w, SOP2_A1SEL_LO, SOP2_A1SEL_HI);
	unsigned int a2 = USSE1_F(w, SOP2_A2SEL_LO, SOP2_A2SEL_HI);
	unsigned int cop = USSE1_F(w, SOP2_COP_LO, SOP2_COP_HI);
	unsigned int aop = USSE1_F(w, SOP2_AOP_LO, SOP2_AOP_HI);
	unsigned int iters = USSE1_F(w, INT_RPT_LO, INT_RPT_HI) + 1;
	bool c1c = USSE1_B(w, LP_C1C_POS), c2c = USSE1_B(w, LP_C2C_POS);

	if (sop2_c_sel[c1] == LS_BAD)
		return sel_bad(e, f->name, "c1", c1);
	if (sop2_c_sel[c2] == LS_BAD)
		return sel_bad(e, f->name, "c2", c2);
	if (sop2_a_sel[a1] == LS_BAD)
		return sel_bad(e, f->name, "a1", a1);
	if (sop2_a_sel[a2] == LS_BAD)
		return sel_bad(e, f->name, "a2", a2);
	for (unsigned int k = 0; k < iters; k++) {
		struct lsrc s;
		struct lc r;

		if (lowp_srcs(e, t, f, k, &s))
			return SGXEMU_FLOAT_FAILED;
		/* cs1c / as1c complement src1's color / alpha first */
		if (USSE1_B(w, SOP2_CS1C_POS))
			for (unsigned int i = 0; i < C10_COLOR_CHANS; i++)
				s.s[1].c[i] = LOWP_ONE - s.s[1].c[i];
		if (USSE1_B(w, SOP2_AS1C_POS))
			s.s[1].c[LOWP_ALPHA] = LOWP_ONE - s.s[1].c[LOWP_ALPHA];
		for (unsigned int i = 0; i < C10_COLOR_CHANS; i++)
			r.c[i] = lcomb(cop, lmul(s.s[1].c[i], lsel_get(sop2_c_sel[c1], c1c, &s, i)),
				       lmul(s.s[2].c[i], lsel_get(sop2_c_sel[c2], c2c, &s, i)));
		r.c[LOWP_ALPHA] = lcomb(aop,
			lmul(s.s[1].c[LOWP_ALPHA],
			     lsel_get(sop2_a_sel[a1], USSE1_B(w, SOP2_A1C_POS), &s, LOWP_ALPHA)),
			lmul(s.s[2].c[LOWP_ALPHA],
			     lsel_get(sop2_a_sel[a2], USSE1_B(w, SOP2_A2C_POS), &s, LOWP_ALPHA)));
		/* model: aneg negates the alpha result before it is clamped */
		if (USSE1_B(w, SOP2_ANEG_POS))
			r.c[LOWP_ALPHA] = -r.c[LOWP_ALPHA];
		if (lowp_out(e, t, f, k, &r, GENMASK(LOWP_LANES - 1, 0)))
			return SGXEMU_FLOAT_FAILED;
	}
	return ended(w);
}

/* sopwm: each masked lane (s1 * c1) op (s2 * c2), cop for rgb and aop for alpha */
static int run_sopwm(struct sgxemu *e, struct sgxemu_task *t, uint64_t w, const struct lowp_ops *f)
{
	unsigned int c1 = USSE1_F(w, LP_C1SEL_LO, LP_C1SEL_HI);
	unsigned int c2 = USSE1_F(w, LP_C2SEL_LO, LP_C2SEL_HI);
	unsigned int cop = USSE1_F(w, SOPWM_COP_LO, SOPWM_COP_HI);
	unsigned int aop = USSE1_F(w, SOPWM_AOP_LO, SOPWM_AOP_HI);
	unsigned int mask = USSE1_F(w, SOPWM_M012_LO, SOPWM_M012_HI) |
			    USSE1_B(w, SOPWM_M3_POS) << SOPWM_M3_SHIFT;
	bool c1c = USSE1_B(w, LP_C1C_POS), c2c = USSE1_B(w, LP_C2C_POS);
	struct lsrc s;
	struct lc r;

	if (sopwm_c_sel[c1] == LS_BAD)
		return sel_bad(e, f->name, "c1", c1);
	if (sopwm_c_sel[c2] == LS_BAD)
		return sel_bad(e, f->name, "c2", c2);
	if (lowp_srcs(e, t, f, 0, &s))
		return SGXEMU_FLOAT_FAILED;
	for (unsigned int i = 0; i < LOWP_LANES; i++)
		r.c[i] = lcomb(i == LOWP_ALPHA ? aop : cop,
			       lmul(s.s[1].c[i], lsel_get(sopwm_c_sel[c1], c1c, &s, i)),
			       lmul(s.s[2].c[i], lsel_get(sopwm_c_sel[c2], c2c, &s, i)));
	if (lowp_out(e, t, f, 0, &r, mask))
		return SGXEMU_FLOAT_FAILED;
	return ended(w);
}

/* sop3: rgb as sop2's with s0 selects; a = (s1a * a) aop (s2a * c2's alpha) */
static int run_sop3(struct sgxemu *e, struct sgxemu_task *t, uint64_t w, const struct lowp_ops *f)
{
	unsigned int c1 = USSE1_F(w, LP_C1SEL_LO, LP_C1SEL_HI);
	unsigned int c2 = USSE1_F(w, LP_C2SEL_LO, LP_C2SEL_HI);
	bool c1c = USSE1_B(w, LP_C1C_POS), c2c = USSE1_B(w, LP_C2C_POS);
	unsigned int cop = USSE1_B(w, SOP3_H20_POS) ? LP_OP_VAL_SUB : LP_OP_VAL_ADD;
	unsigned int aop = USSE1_B(w, SOP3_H9_POS) ? LP_OP_VAL_SUB : LP_OP_VAL_ADD;
	unsigned int a = USSE1_F(w, SOP3_ASEL_LO, SOP3_ASEL_HI);
	struct lsrc s;
	struct lc r;

	if (USSE1_B(w, SOP3_LRP_POS))
		return fail(e, "%s: the lrp color op is a guess in the docs, not modeled", f->name);
	if (USSE1_B(w, SOP3_ALRP_POS))
		return fail(e, "%s: the alrp alpha op is not defined in the docs, not modeled",
			    f->name);
	if (USSE1_B(w, SOP3_H11_POS))
		return fail(e, "sop3: arev (arsop) is unconfirmed in the docs, not modeled");
	if (lowp_srcs(e, t, f, 0, &s))
		return SGXEMU_FLOAT_FAILED;
	for (unsigned int i = 0; i < C10_COLOR_CHANS; i++)
		r.c[i] = lcomb(cop, lmul(s.s[1].c[i], lsel_get(sop3_c_sel[c1], c1c, &s, i)),
			       lmul(s.s[2].c[i], lsel_get(sop3_c_sel[c2], c2c, &s, i)));
	r.c[LOWP_ALPHA] = lcomb(aop,
		lmul(s.s[1].c[LOWP_ALPHA],
		     lsel_get(sop3_a_sel[a], USSE1_B(w, SOP3_H14_POS), &s, 0)),
		lmul(s.s[2].c[LOWP_ALPHA], lsel_get(lsel_alpha(sop3_c_sel[c2]), c2c, &s, 0)));
	if (lowp_out(e, t, f, 0, &r, GENMASK(LOWP_LANES - 1, 0)))
		return SGXEMU_FLOAT_FAILED;
	return ended(w);
}

/*
 * dot3/dot4 with [a1=zero a2=x3], the corpus's only form: the sum of s1 * s2 over rgb
 * (and alpha for dot4), times cs, s1c / s2c complementing a source first. Model: the
 * product goes to every lane, alpha too.
 */
static int run_dot(struct sgxemu *e, struct sgxemu_task *t, uint64_t w, const struct lowp_ops *f)
{
	unsigned int a1 = sel_of(w, DOT_A1SEL_LO, DOT_A1SEL_HI, DOT_A1C_POS, LP_SEL2_COMP_SHIFT);
	unsigned int a2 = sel_of(w, DOT_A2SEL_LO, DOT_A2SEL_HI, DOT_A2C_POS, LP_SEL2_COMP_SHIFT);
	unsigned int lanes = USSE1_B(w, DOT_VEC4_POS) ? LOWP_LANES : C10_COLOR_CHANS;
	unsigned int iters = USSE1_F(w, INT_RPT_LO, INT_RPT_HI) + 1;
	int scale = (int)BIT(USSE1_F(w, DOT_CS_LO, DOT_CS_HI));

	if (USSE1_B(w, DOT_S0_POS))
		return fail(e, "%s: the coissued alpha op is not defined in the docs, not modeled",
			    f->name);
	if (a1 != DOT_A_VAL_ZERO || a2 != DOT_A_VAL_X3 || USSE1_F(w, DOT_AS_LO, DOT_AS_HI) ||
	    USSE1_B(w, DOT_S1AC_POS))
		return fail(e, "%s: an alpha op other than a1=zero a2=x3 is not modeled", f->name);
	if (USSE1_B(w, DOT_F4_POS) || USSE1_B(w, DOT_F6_POS))
		return fail(e, "%s: f4 and f6 are unknown, not modeled", f->name);
	for (unsigned int k = 0; k < iters; k++) {
		struct lsrc s;
		struct lc r;
		int sum = 0;

		if (lowp_srcs(e, t, f, k, &s))
			return SGXEMU_FLOAT_FAILED;
		for (unsigned int i = 0; i < lanes; i++) {
			int x = s.s[1].c[i], y = s.s[2].c[i];

			if (USSE1_B(w, DOT_S1C_POS))
				x = LOWP_ONE - x;
			if (USSE1_B(w, DOT_S2C_POS))
				y = LOWP_ONE - y;
			sum += lmul(x, y);
		}
		for (unsigned int i = 0; i < LOWP_LANES; i++)
			r.c[i] = sum * scale;
		if (lowp_out(e, t, f, k, &r, GENMASK(LOWP_LANES - 1, 0)))
			return SGXEMU_FLOAT_FAILED;
	}
	return ended(w);
}

/* ima8 / fpma: rgb = c0 * c1 + c2, a = a0 * s1a + s2a (ISA.md gives the one formula for both) */
static int run_ima8(struct sgxemu *e, struct sgxemu_task *t, uint64_t w, const struct lowp_ops *f)
{
	unsigned int c0 = USSE1_F(w, IMA8_C0SEL_LO, IMA8_C0SEL_HI);
	unsigned int c1 = USSE1_B(w, IMA8_C1SEL_POS), c2 = USSE1_B(w, IMA8_C2SEL_POS);
	unsigned int a0 = USSE1_B(w, IMA8_A0SEL_POS);
	unsigned int iters = USSE1_F(w, INT_RPT_LO, INT_RPT_HI) + 1;

	if (USSE1_B(w, IMA8_SAT_POS))
		return fail(e, "%s: sat (a guessed name) is not modeled", f->name);
	for (unsigned int k = 0; k < iters; k++) {
		struct lsrc s;
		struct lc r;

		if (lowp_srcs(e, t, f, k, &s))
			return SGXEMU_FLOAT_FAILED;
		/* model: the src0 negate negates its lanes (a C10 source can go below 0) */
		if (USSE1_B(w, IMA8_S0NEG_POS))
			for (unsigned int i = 0; i < LOWP_LANES; i++)
				s.s[0].c[i] = -s.s[0].c[i];
		for (unsigned int i = 0; i < C10_COLOR_CHANS; i++)
			r.c[i] = lmul(lsel_get(ima8_c0_sel[c0], USSE1_B(w, IMA8_C0C_POS), &s, i),
				      lsel_get(ima8_c1_sel[c1], USSE1_B(w, LP_C1C_POS), &s, i)) +
				 lsel_get(ima8_c2_sel[c2], USSE1_B(w, IMA8_C2C_POS), &s, i);
		r.c[LOWP_ALPHA] =
			lmul(lsel_get(ima8_a0_sel[a0], USSE1_B(w, IMA8_A0C_POS), &s, 0),
			     lsel_get(LS_S1A, USSE1_B(w, IMA8_A1C_POS), &s, 0)) +
			lsel_get(LS_S2A, USSE1_B(w, IMA8_A2C_POS), &s, 0);
		if (lowp_out(e, t, f, k, &r, GENMASK(LOWP_LANES - 1, 0)))
			return SGXEMU_FLOAT_FAILED;
	}
	return ended(w);
}

static int exec_lowp(struct sgxemu *e, struct sgxemu_task *t, uint64_t w, unsigned int cls)
{
	enum usse1_mode m = usse1_fc_mode_c10(t);
	struct lowp_ops f = {
		.d = usse1_dst(usse1_dst_raw(w), m),
		.s = {
			usse1_src0(usse1_src0_raw(w, USSE1_SRC0_EXT_NONE), m),
			usse1_src(usse1_src1_raw(w), m),
			usse1_src(usse1_src2_raw(w), m),
		},
	};

	if (!usse1_pred2(t, USSE1_F(w, INT_PRED_LO, INT_PRED_HI)))
		return SGXEMU_FLOAT_RAN;
	switch (cls) {
	case USSE1_CLASS_VAL_SOP2:
		f.name = "sop2";
		return run_sop2(e, t, w, &f);
	case USSE1_CLASS_VAL_SOPWM:
		f.name = "sopwm";
		return run_sopwm(e, t, w, &f);
	case USSE1_CLASS_VAL_SOP3:
		f.name = USSE1_B(w, SOP3_LRP_POS) ? (USSE1_B(w, SOP3_ALRP_POS) ? "sop3x" : "lrp1") :
						    (USSE1_B(w, SOP3_ALRP_POS) ? "sop3l" : "sop3");
		f.has_s0 = true;
		return run_sop3(e, t, w, &f);
	case USSE1_CLASS_VAL_DOT:
		f.name = USSE1_B(w, DOT_VEC4_POS) ? "dot4" : "dot3";
		return run_dot(e, t, w, &f);
	}
	f.name = cls == USSE1_CLASS_VAL_IMA8 ? "ima8" : "fpma";
	f.has_s0 = true;
	return run_ima8(e, t, w, &f);
}

/* ---- hw 7 (efo) ---------------------------------------------------------- */

static int exec_efo(struct sgxemu *e, struct sgxemu_task *t, uint64_t w)
{
	enum usse1_mode m = usse1_fc_mode_efo(t);
	struct usse1_opnd d = usse1_dst(dst_raw_noext(w), m);
	struct usse1_opnd s[3] = {
		usse1_src0(usse1_src0_raw(w, USSE1_SRC0_EXT_EFO_POS), m),
		usse1_src(efo_src1_raw(w), m),
		usse1_src(efo_src2_raw(w), m),
	};
	static const unsigned int neg_pos[] = { EFO_S0NEG_POS, EFO_S1NEG_POS, EFO_S2NEG_POS };
	unsigned int dsel = USSE1_F(w, EFO_D_LO, EFO_D_HI), isel = USSE1_F(w, EFO_I_LO, EFO_I_HI);
	unsigned int asel = USSE1_F(w, EFO_A_LO, EFO_A_HI), msel = USSE1_F(w, EFO_M_LO, EFO_M_HI);
	unsigned int iters = USSE1_F(w, EFO_RPT_LO, EFO_RPT_HI) + 1;
	bool wi0 = USSE1_B(w, EFO_WI0_POS), wi1 = USSE1_B(w, EFO_WI1_POS);
	bool rneg = USSE1_B(w, EFO_A0RNEG_POS);

	if (!usse1_pred2(t, USSE1_F(w, EFO_PRED_LO, EFO_PRED_HI)))
		return SGXEMU_FLOAT_RAN;
	if (USSE1_B(w, EFO_F3_10_POS))
		return fail(e, "efo: f3_10's meaning is unknown, not modeled");
	/* a0lneg made no difference with a=s0+s2 (hwt_p12); elsewhere it is unknown */
	if (USSE1_B(w, EFO_A0LNEG_POS) && asel != EFO_A_VAL_S0S2)
		return fail(e, "efo: a0lneg outside a=s0+s2/s1+s2 is not modeled");
	if (dsel == EFO_D_VAL_I0 && wi0)
		return fail(e, "efo: d=i0 with wi0 races on hardware (hwt_p12), not modeled");

	for (unsigned int k = 0; k < iters; k++) {
		float v[3], m0, m1, a0, a1, i0, i1, dv, ni0, ni1;
		uint32_t out;

		for (unsigned int i = 0; i < 3; i++) {
			if (rdf(e, t, "efo", &s[i], USSE1_SLOT_SRC0 + i, k, STEP_MOE, &v[i]))
				return SGXEMU_FLOAT_FAILED;
			if (USSE1_B(w, neg_pos[i]))
				v[i] = -v[i];
		}
		/* I0 and I1 as they were before the word (hwt_p12) */
		i0 = f32_get(t->i[0]);
		i1 = f32_get(t->i[1]);
		switch (msel) {
		case 0: m0 = f32_mul(v[0], v[2]); m1 = f32_mul(v[1], v[2]); break;
		case 1: m0 = f32_mul(v[2], v[1]); m1 = f32_mul(v[2], v[2]); break;
		case 2: m0 = f32_mul(v[1], v[0]); m1 = f32_mul(v[2], v[2]); break;
		default: m0 = f32_mul(v[1], i0); m1 = f32_mul(v[2], i1); break;
		}
		/* a0rneg negates A0's right input */
		switch (asel) {
		case 0:
			a0 = f32_add(m0, rneg ? -m1 : m1);
			a1 = f32_add(i1, i0);
			break;
		case 1:
			a0 = f32_add(m0, rneg ? -v[0] : v[0]);
			a1 = f32_add(i1, i0);
			break;
		case 2:
			a0 = f32_add(m0, rneg ? -i0 : i0);
			a1 = f32_add(i1, m1);
			break;
		default:
			a0 = f32_add(v[0], rneg ? -v[2] : v[2]);
			a1 = f32_add(v[1], v[2]);
			break;
		}
		switch (dsel) {
		case EFO_D_VAL_I0: dv = i0; break;
		case EFO_D_VAL_I1: dv = i1; break;
		case EFO_D_VAL_A0: dv = a0; break;
		default: dv = a1; break;
		}
		switch (isel) {
		case 0: ni0 = a0; ni1 = a1; break;
		case 1: ni0 = a1; ni1 = a0; break;
		case 2: ni0 = m0; ni1 = m1; break;
		default: ni0 = a0; ni1 = m1; break;
		}
		/* the result is f32; model: an F16 destination takes it rounded into its half */
		out = f32_put(dv);
		if (d.fmt == USSE1_FMT_F16) {
			struct usse1_opnd at;
			uint32_t old;

			if (rd(e, t, "efo", &d, USSE1_SLOT_DST, k, STEP_MOE, &old, &at))
				return SGXEMU_FLOAT_FAILED;
			out = usse1_half_set(&at, old, f16_put(dv, false));
		}
		if (wr(e, t, "efo", &d, USSE1_SLOT_DST, k, STEP_MOE, out))
			return SGXEMU_FLOAT_FAILED;
		if (wi0)
			t->i[0] = f32_put(ni0);
		if (wi1)
			t->i[1] = f32_put(ni1);
		if (wi0 || wi1)
			t->dirty |= SGXEMU_TASK_DIRTY_IV_FLAG;
	}
	return SGXEMU_FLOAT_RAN;
}

/* ---- hw 1b (fdual) ------------------------------------------------------- */

/* a secondary source: i0-i2, or a slot read as the primary reads it (no negate) */
static int fd_src(struct sgxemu *e, struct sgxemu_task *t, const struct usse1_opnd *s,
		  unsigned int sel, unsigned int slot_sel, unsigned int slot, float *v)
{
	if (sel == slot_sel)
		return rdf(e, t, "fdual", &s[slot - USSE1_SLOT_SRC0], slot, 0, STEP_MOE, v);
	*v = f32_get(t->i[sel]);
	return 0;
}

static int exec_fdual(struct sgxemu *e, struct sgxemu_task *t, uint64_t w)
{
	static const char *const pri_name[] = {
		"fmad", "mov", "fadm", "fmsa", "fddp", "fminmax", "ima32", "fssq",
	};
	enum usse1_mode sm = float_smode(w);
	struct usse1_opnd d = usse1_dst(dst_raw_noext(w), USSE1_MODE_PLAIN);
	struct usse1_opnd s[3] = {
		usse1_src0(usse1_src0_raw(w, USSE1_SRC0_EXT_NONE), sm),
		usse1_src(usse1_src1_raw(w), sm),
		usse1_src(usse1_src2_raw(w), sm),
	};
	unsigned int pri = fd_pri(w), sec = USSE1_F(w, FD_SEC_LO, FD_SEC_HI), sd = fd_sd(w);
	unsigned int sb = USSE1_F(w, FD_SB_LO, FD_SB_HI), sc = fd_sc(w);
	unsigned int iters = USSE1_B(w, FD_RPT_POS) + 1, sdst = sd == FD_SD_VAL_I0S0 ? 0 : sd;
	bool neg1 = USSE1_B(w, FD_NEG1_POS), neg2 = USSE1_B(w, FD_NEG2_POS);
	uint32_t sres = 0;
	float ddp_i0 = 0.0f;

	if (!usse1_pred2(t, USSE1_F(w, FD_PRED_LO, FD_PRED_HI)))
		return SGXEMU_FLOAT_RAN;
	if (pri == FD_PRI_VAL_IMA32)
		return fail(e, "fdual: the ima32 primary is not modeled");
	if (sec == FD_SEC_VAL_IMA32 || sec == FD_SEC_VAL_FMAD16)
		return fail(e, "fdual: the %s secondary's meaning was not drawn, not modeled",
			    sec == FD_SEC_VAL_IMA32 ? "ima32" : "fmad16");

	/* the secondary first: it reads i0-i2 before the primary writes (hwt_p12), once */
	if (sec == FD_SEC_VAL_MOV) {
		unsigned int msrc = fd_msrc(w);

		if (msrc < FD_IREGS)
			sres = t->i[msrc];
		else if (msrc >= FD_MSRC_VAL_SRC0 && msrc <= FD_MSRC_VAL_SRC2) {
			unsigned int i = msrc - FD_MSRC_VAL_SRC0;

			if (rd_move(e, t, "fdual", &s[i], USSE1_SLOT_SRC0 + i, 0, &sres))
				return SGXEMU_FLOAT_FAILED;
		} else {
			return fail(e, "fdual: msrc %u is not a source", msrc);
		}
	} else {
		float a, b, c, r;

		if (sd == FD_SD_VAL_I0S0) {
			if (rdf(e, t, "fdual", &s[0], USSE1_SLOT_SRC0, 0, STEP_MOE, &a))
				return SGXEMU_FLOAT_FAILED;
		} else {
			a = f32_get(t->i[sd]);
		}
		if (fd_src(e, t, s, sb, FD_SB_VAL_SRC1, USSE1_SLOT_SRC1, &b) ||
		    fd_src(e, t, s, sc, FD_SC_VAL_SRC2, USSE1_SLOT_SRC2, &c))
			return SGXEMU_FLOAT_FAILED;
		switch (sec) {
		case FD_SEC_VAL_FMAD: r = f32_add(f32_mul(a, b), c); break;
		case FD_SEC_VAL_FMSA: r = f32_add(f32_mul(a, a), f32_mul(b, c)); break;
		case FD_SEC_VAL_FSUBFLR: r = f32_add(b, -floorf(c)); break;
		/* model: min(max(sd, sb), sc), one of hwt_p12's two readings */
		case FD_SEC_VAL_FMAXMIN: r = fminf(fmaxf(a, b), c); break;
		case FD_SEC_VAL_FRCP: r = scalar_op(SC_SUBOP_VAL_FRCP, b); break;
		case FD_SEC_VAL_FRSQ: r = scalar_op(SC_SUBOP_VAL_FRSQ, b); break;
		case FD_SEC_VAL_FEXP2: r = scalar_op(SC_SUBOP_VAL_FEXP2, b); break;
		case FD_SEC_VAL_FLOG2: r = scalar_op(SC_SUBOP_VAL_FLOG2, b); break;
		case FD_SEC_VAL_FSIN: r = scalar_op(SC_SUBOP_VAL_FSIN, b); break;
		case FD_SEC_VAL_FCOS: r = scalar_op(SC_SUBOP_VAL_FCOS, b); break;
		case FD_SEC_VAL_FADD: r = f32_add(b, c); break;
		case FD_SEC_VAL_FSUB: r = f32_add(b, -c); break;
		default: r = f32_mul(b, c); break;
		}
		sres = f32_put(r);
	}

	/* the primary steps over a repeat (hwt_p12); neg1/neg2 are its own */
	for (unsigned int k = 0; k < iters; k++) {
		float v[3] = { 0.0f, 0.0f, 0.0f }, r;
		uint32_t out;

		if (pri == FD_PRI_VAL_MOV) {
			if (rd_move(e, t, "fdual", &s[1], USSE1_SLOT_SRC1, k, &out))
				return SGXEMU_FLOAT_FAILED;
			if (neg1)
				out ^= IEEE_F32_SIGN_FLAG;
		} else {
			for (unsigned int i = 0; i < 3; i++)
				if (rdf(e, t, "fdual", &s[i], USSE1_SLOT_SRC0 + i, k, STEP_MOE,
					&v[i]))
					return SGXEMU_FLOAT_FAILED;
			if (neg1)
				v[1] = -v[1];
			if (neg2)
				v[2] = -v[2];
			switch (pri) {
			case FD_PRI_VAL_FMAD: r = f32_add(f32_mul(v[0], v[1]), v[2]); break;
			case FD_PRI_VAL_FADM: r = f32_mul(f32_add(v[0], v[1]), v[2]); break;
			case FD_PRI_VAL_FMSA: r = f32_add(f32_mul(v[0], v[0]), f32_mul(v[1], v[2])); break;
			case FD_PRI_VAL_FDDP:
				r = f32_mul(v[0], v[1]);
				ddp_i0 = f32_mul(v[0], v[2]);
				break;
			case FD_PRI_VAL_FMINMAX: r = fminf(fmaxf(v[0], v[1]), v[2]); break;
			default: r = f32_add(f32_mul(v[1], v[1]), f32_mul(v[2], v[2])); break;
			}
			out = f32_put(r);
		}
		if (wr(e, t, pri_name[pri], &d, USSE1_SLOT_DST, k, STEP_MOE, out))
			return SGXEMU_FLOAT_FAILED;
	}
	t->i[sdst] = sres;
	/* fddp's second product lands in i0 over the secondary's (hwt_p12) */
	if (pri == FD_PRI_VAL_FDDP)
		t->i[0] = f32_put(ddp_i0);
	t->dirty |= SGXEMU_TASK_DIRTY_IV_FLAG;
	return SGXEMU_FLOAT_RAN;
}

int sgxemu_usse1_float_exec(struct sgxemu *e, struct sgxemu_task *t, uint64_t w)
{
	unsigned int cls = USSE1_F(w, USSE1_CLASS_LO, USSE1_CLASS_HI);

	switch (cls) {
	case USSE1_CLASS_VAL_FMAD:
	case USSE1_CLASS_VAL_FDP:
	case USSE1_CLASS_VAL_FMINMAX:
	case USSE1_CLASS_VAL_FDERIV:
		return exec_float(e, t, w, cls);
	case USSE1_CLASS_VAL_FSCALAR:
		return exec_scalar(e, t, w);
	case USSE1_CLASS_VAL_FMAD16:
		return exec_fmad16(e, t, w);
	case USSE1_CLASS_VAL_EFO:
		return exec_efo(e, t, w);
	case USSE1_CLASS_VAL_PCK:
		return exec_pck(e, t, w);
	case USSE1_CLASS_VAL_SOP2:
	case USSE1_CLASS_VAL_SOP3:
	case USSE1_CLASS_VAL_SOPWM:
	case USSE1_CLASS_VAL_IMA8:
	case USSE1_CLASS_VAL_DOT:
	case USSE1_CLASS_VAL_FPMA:
		return exec_lowp(e, t, w, cls);
	case USSE1_CLASS_VAL_FDUAL:
		return exec_fdual(e, t, w);
	}
	return SGXEMU_FLOAT_NOT_MINE;
}

/* ---- the code cache's part (usse1.h) -------------------------------------- */

#define JIT_ITERS_BITS		32u	/* the iterations' mask, a bit each */

_Static_assert(FL0_SUBOP_VAL_FMAD == SGXEMU_USSE1_JIT_FMAD_MAD &&
	       FL0_SUBOP_VAL_FADM == SGXEMU_USSE1_JIT_FMAD_ADM &&
	       FL0_SUBOP_VAL_FMSA == SGXEMU_USSE1_JIT_FMAD_MSA, "fmad's sub-ops");

static uint8_t jit_step(enum step s)
{
	switch (s) {
	case STEP_NONE: return SGXEMU_USSE1_JIT_STEP_NONE;
	case STEP_ONE: return SGXEMU_USSE1_JIT_STEP_ONE;
	default: return SGXEMU_USSE1_JIT_STEP_MOE;
	}
}

/* exec_float()'s decode of an fmad, fadm or fmsa word; fsubflr and the F16 sources are its own */
bool sgxemu_usse1_float_describe(const struct sgxemu *e, uint64_t w, struct sgxemu_usse1_jit_form *jf)
{
	unsigned int sub = USSE1_F(w, FL_SUBOP_LO, FL_SUBOP_HI);
	unsigned int iters = USSE1_F(w, FL_RPT_LO, FL_RPT_HI) + 1, mask = ~0u;
	bool moe = USSE1_B(w, FL_MOE_POS);
	struct fl_ops f;

	/*
	 * Where floats are evaluated wider than f32 (x87: FLT_EVAL_METHOD 2), a NaN's bits
	 * depend on where the compiled code keeps each value, so the cache's run of a word
	 * could keep another NaN than exec_float()'s: those hosts leave fmad to the interpreter
	 */
	if (FLT_EVAL_METHOD != 0)
		return false;
	if (USSE1_F(w, USSE1_CLASS_LO, USSE1_CLASS_HI) != USSE1_CLASS_VAL_FMAD ||
	    sub == FL0_SUBOP_VAL_FSUBFLR || float_smode(w) != USSE1_MODE_PLAIN)
		return false;
	memset(&f, 0, sizeof(f));
	f.s0abs = USSE1_B(w, FL_S0ABS_POS);
	f.s1neg = USSE1_B(w, FL_S1NEG_POS);
	f.s1abs = USSE1_B(w, FL_S1ABS_POS);
	f.s2neg = USSE1_B(w, FL_S2NEG_POS);
	f.s2abs = USSE1_B(w, FL_S2ABS_POS);
	if (sgx530(e)) {
		unsigned int rm = USSE1_F(w, FL530_RPTMASK_LO, FL530_RPTMASK_HI);

		if (moe) {
			iters = rm + 1;
		} else {
			iters = RM_ITERS;
			mask = rm;
		}
		for (unsigned int i = 0; i < SGXEMU_USSE1_JIT_SRCS; i++)
			f.step[i] = STEP_MOE;
		f.dstep = STEP_MOE;
		f.s0neg = f.s0abs;
		f.s0abs = false;
	} else {
		f.step[0] = moe ? STEP_MOE : USSE1_B(w, FL_INC0_POS) ? STEP_ONE : STEP_NONE;
		f.step[1] = moe ? STEP_MOE : USSE1_B(w, FL_INC1_POS) ? STEP_ONE : STEP_NONE;
		f.step[2] = moe ? STEP_MOE : USSE1_B(w, FL_INC2_POS) ? STEP_ONE : STEP_NONE;
		f.dstep = moe ? STEP_MOE : STEP_ONE;
	}
	jf->kind = SGXEMU_USSE1_JIT_FMAD;
	jf->sub = (uint8_t)sub;
	jf->pred = (uint8_t)USSE1_F(w, USSE1_PRED3_LO, USSE1_PRED3_HI);
	jf->iters = (iters >= JIT_ITERS_BITS ? ~0u : BIT(iters) - 1) & mask;
	jf->mods = (f.s0abs ? SGXEMU_USSE1_JIT_S0ABS_FLAG : 0) |
		   (f.s0neg ? SGXEMU_USSE1_JIT_S0NEG_FLAG : 0) |
		   (f.s1abs ? SGXEMU_USSE1_JIT_S1ABS_FLAG : 0) |
		   (f.s1neg ? SGXEMU_USSE1_JIT_S1NEG_FLAG : 0) |
		   (f.s2abs ? SGXEMU_USSE1_JIT_S2ABS_FLAG : 0) |
		   (f.s2neg ? SGXEMU_USSE1_JIT_S2NEG_FLAG : 0);
	for (unsigned int i = 0; i < SGXEMU_USSE1_JIT_SRCS; i++)
		jf->step[i] = jit_step(f.step[i]);
	jf->dstep = jit_step(f.dstep);
	jf->d = usse1_dst(usse1_dst_raw(w), USSE1_MODE_PLAIN);
	jf->s0 = usse1_src0(usse1_src0_raw(w, USSE1_SRC0_EXT_NONE), USSE1_MODE_PLAIN);
	jf->s1 = usse1_src(usse1_src1_raw(w), USSE1_MODE_PLAIN);
	jf->s2 = usse1_src(usse1_src2_raw(w), USSE1_MODE_PLAIN);
	return true;
}

/* exec_float()'s fmad, fadm and fmsa on one repeat's source bits */
uint32_t sgxemu_usse1_fmad(unsigned int sub, unsigned int mods, uint32_t a, uint32_t b, uint32_t c)
{
	float v0 = fl_mods(f32_get(a), mods & SGXEMU_USSE1_JIT_S0ABS_FLAG,
			   mods & SGXEMU_USSE1_JIT_S0NEG_FLAG);
	float v1 = fl_mods(f32_get(b), mods & SGXEMU_USSE1_JIT_S1ABS_FLAG,
			   mods & SGXEMU_USSE1_JIT_S1NEG_FLAG);
	float v2 = fl_mods(f32_get(c), mods & SGXEMU_USSE1_JIT_S2ABS_FLAG,
			   mods & SGXEMU_USSE1_JIT_S2NEG_FLAG);

	return f32_put(fl0_value(sub, v0, v1, v2));
}
