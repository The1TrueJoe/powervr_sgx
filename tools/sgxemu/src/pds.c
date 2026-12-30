// SPDX-License-Identifier: MIT
/* Copyright © 2026 Andrew Haines */

/*
 * The PDS: runs a program (docs/PDS.md) and starts the USSE task its DOUTU
 * asks for. A port of tools/ukernel/pds.py's interpreter: MOVS to DOUTU, DOUTA
 * and DOUTD, the small ALU, TST, BRA, the shifts and HALT.
 *
 * On the SGX544 (hardware, sgx544-a31.md "Event programs with several data
 * rows") an event program's code starts at word 4 x EVENT_PDS_DATA0, its data
 * is in 2-dword rows as an emitted program's, its DOUTU takes the pair the
 * emitted program's does, its DOUTA has the pixel side's selects, and rows
 * 0x20 up are its inputs: in0 tells the cause (0x10000 EVENT_KICK2, 2 the
 * event timer) and the timer's start has EVENT_TIMER in in4. TST and BRA have
 * the SGX544 forms (BRA b23 inverts, target b0-22 from the first code word),
 * and the ALU's destination is b0-8.
 *
 * Elsewhere (the SGX545's and SGX530's programs) the model takes the code to
 * start at the first 16-byte row from which every word up to the first HALT is
 * nonzero: a program's data rows hold zeros in the programs the driver
 * writes, its code none.
 *
 * A program an emit starts is told, by the emit's control word: b23 up count its
 * data rows of 16 bytes, and the code starts after them (hardware, sgx544-a31.md
 * "The emit's control word"). Such a program's data is laid out as 2-dword rows
 * (DS0's pair, then DS1's), all its fetched words are loaded whatever the row
 * count, a DOUTU takes its first two words as a pair (b11 clear: src1's row of
 * DS0; set: src2's row of DS1) and the task it starts is limited to ten memory
 * operations unless b0 of that pair's second word is set. On the SGX544 a
 * DOUTD takes its pair (address, control) the same way and loads the started
 * task's primaries: the count less one in b0-7, the first register in b8-15;
 * b25 sent nothing to the secondaries (hardware, sgx544-a31.md "A DOUTD in an
 * emitted program"). The words of a DOUTD in a program that starts no task
 * reached neither the next task's pa0-3 nor its sa0-7; the model drops them.
 *
 * Round 3 (hardware, sgx544-a31.md "Round 3"): a DOUT MOVS on the SGX544 takes
 * the DOUTA's selects for its words: b10-11 the first (DOUTU's task word 0,
 * DOUTD's address), b8-9 the second (the task word whose b0 lifts the limit,
 * DOUTD's control), each 0/1 src1's row's words, 2/3 src2's. The limit's b0
 * holds for an event program's task too. An emit whose word has h7 set
 * (SGXEMU_PDS_RUN_SA_FLAG) sends its program's DOUTD words to the core's
 * secondaries, from the control word's first register, where they stay for
 * later tasks; and an emit's third operand reaches its program as in0 (its
 * b0-23) and in2 (its b24-31).
 */
#include <string.h>

#include "sgxemu_int.h"

#define PDS_INSN_HALT_RAW		0xaf000000
/* a page: zero words run as skipped MOVS, so a program may run on far into its page */
#define PDS_PROGRAM_MAX_WORDS		1024
#define PDS_ROW_WORDS			4
/* model: a program's code is this long at most (the driver's are under 10 words) */
#define PDS_CODE_MAX_WORDS		32
#define PDS_STEP_LIMIT			4096
#define PDS_INSN_OP_MASK		GENMASK(31, 28)
#define PDS_INSN_S_SHIFT		27
#define PDS_INSN_S_FLAG			BIT(PDS_INSN_S_SHIFT)
#define PDS_INSN_CC_MASK		GENMASK(26, 24)
#define   PDS_INSN_CC_VAL_P0		0
#define   PDS_INSN_CC_VAL_ALWAYS	7
#define PDS_OP_VAL_MOVS			0x0
#define PDS_OP_VAL_MOVS_X2		0x2
#define PDS_OP_VAL_ADD			0x4
#define PDS_OP_VAL_MUL16		0x6
#define PDS_OP_VAL_TST			0x8
#define PDS_OP_VAL_BRA			0x9
#define PDS_OP_VAL_ANDOR		0xc
#define PDS_OP_VAL_XOR			0xd
#define PDS_OP_VAL_SHIFT		0xf
#define PDS_MOVS_SRC1_ROW_MASK		GENMASK(23, 18)
#define PDS_MOVS_SRC2_ROW_MASK		GENMASK(17, 13)
#define PDS_MOVS_SEL0_MASK		GENMASK(12, 11)
#define PDS_MOVS_SEL1_MASK		GENMASK(10, 9)
#define PDS_MOVS_SEL2_MASK		GENMASK(8, 7)
#define PDS_MOVS_SEL3_MASK		GENMASK(6, 5)
#define PDS_MOVS_DEST_MASK		GENMASK(4, 0)
#define   PDS_MOVS_DEST_VAL_DOUTD	3
#define   PDS_MOVS_DEST_VAL_DOUTU	5
#define   PDS_MOVS_DEST_VAL_DOUTA	6
#define PDS_ALU_SRC1_MASK		GENMASK(23, 16)
#define PDS_ALU_SRC2_MASK		GENMASK(15, 9)
#define PDS_ALU_DST_MASK		GENMASK(6, 0)
#define PDS_TST_SEL_SHIFT		8
#define PDS_TST_SEL_FLAG		BIT(PDS_TST_SEL_SHIFT)
#define PDS_BRA_TARGET_MASK		GENMASK(23, 0)
#define PDS_SHIFT_SRC_MASK		GENMASK(23, 16)
#define PDS_SHIFT_AMT_MASK		GENMASK(15, 8)
#define PDS_SHIFT_DST_MASK		GENMASK(7, 0)
/* DOUTD's control word: count - 1 in b0-7, the first register b8-21, b25 secondaries (pds.py) */
#define PDS_DOUTD_COUNT_MASK		GENMASK(7, 0)
#define PDS_DOUTD_REG_MASK		GENMASK(21, 8)
#define PDS_DOUTD_SA_SHIFT		25
#define PDS_DOUTD_SA_FLAG		BIT(PDS_DOUTD_SA_SHIFT)
#define PDS_DOUTA_REG_MASK		GENMASK(19, 8)
/* DOUTU word 0: code base b0-3, entry in 8-byte instructions b4-21 (sgx544-a31.md "The way round") */
#define PDS_DOUTU0_CODE_BASE_MASK	GENMASK(3, 0)
#define PDS_DOUTU0_ENTRY_MASK		GENMASK(21, 4)
#define USSE_INSN_BYTES			8
/* the SGX530's: offset b3-14 in b7-18, offset b15 in b4 (PDS.md "Word 0 on the SGX530") */
#define PDS_DOUTU0_530_OFF_LO_MASK	GENMASK(18, 7)
#define PDS_DOUTU0_530_OFF_LO_SHIFT	3
#define PDS_DOUTU0_530_OFF_HI_SHIFT	4
#define PDS_DOUTU0_530_OFF_HI_FLAG	BIT(PDS_DOUTU0_530_OFF_HI_SHIFT)
#define PDS_DOUTU0_530_OFF_HI_BYTES	0x8000
/* the unified numbering: DS0 0x00-0x3f, DS1 0x40-0x7f, inputs 0x80 up */
#define PDS_DS_WORDS			0x40
#define PDS_INPUTS			16
#define PDS_ATTRS			128
#define PDS_U_DS1_BASE			0x40
#define PDS_U_INPUT_BASE		0x80
/* the 8-word layout's block (pvrsgx_pds_interleave.h) */
#define PDS_8W_BLOCK_WORDS		16
#define PDS_8W_PER_BLOCK		8
#define PDS_2W_ROW_WORDS		4
#define PDS_2W_PER_ROW			2
/* a program an emit starts (sgx544-a31.md "The emit's control word") */
#define PDS_EMIT_PAIR_SRC2_SHIFT	11
#define PDS_EMIT_PAIR_SRC2_FLAG		BIT(PDS_EMIT_PAIR_SRC2_SHIFT)
#define PDS_EMIT_SRC2_ROW_MASK		GENMASK(17, 12)
#define PDS_DOUTU1_UNLIMITED_SHIFT	0
#define PDS_DOUTU1_UNLIMITED_FLAG	BIT(PDS_DOUTU1_UNLIMITED_SHIFT)
/* the SGX544's forms (see the top; pds_sgx544.c has the pixel side's) */
#define PDS544_EVENT_CODE_WORDS_PER_DATA0	4	/* the code starts at word 4 x EVENT_PDS_DATA0 */
#define PDS544_INPUT_ROW		0x20
#define PDS544_ROW_PAIR_WORDS		2
#define PDS544_DOUTA_VALUE_SEL_MASK	GENMASK(11, 10)
#define PDS544_DOUTA_CTL_SEL_MASK	GENMASK(9, 8)
#define PDS544_DOUTA_REG_MASK		GENMASK(15, 8)
#define PDS544_DOUTA_CTL_HIGH_MASK	GENMASK(31, 16)	/* set: the DOUTA writes no pa register */
#define PDS544_DOUTD_REG_MASK		GENMASK(15, 8)
#define PDS544_SEL_VAL_SRC1_LO		0
#define PDS544_SEL_VAL_SRC1_HI		1
#define PDS544_SEL_VAL_SRC2_LO		2
#define PDS544_ALU_DST_MASK		GENMASK(8, 0)
#define PDS544_BRA_INV_SHIFT		23
#define PDS544_BRA_INV_FLAG		BIT(PDS544_BRA_INV_SHIFT)
#define PDS544_BRA_TARGET_MASK		GENMASK(22, 0)
/* a DOUTU's or DOUTD's two words: the DOUTA's selects (round 3) */
#define PDS544_DOUT_SEL0_MASK		GENMASK(11, 10)
#define PDS544_DOUT_SEL1_MASK		GENMASK(9, 8)

struct pds {
	struct sgxemu *e;
	unsigned int core;
	uint32_t ds[2][PDS_DS_WORDS];
	uint32_t in[PDS_INPUTS];
	uint32_t pa[PDS_ATTRS];
	unsigned int npa;
	bool p0;
	uint32_t doutu[3];
	bool launched;
	bool emitted;			/* an emit's program: the rules at the top */
	bool sgx544;			/* the SGX544's forms (see the top) */
	bool sa_load;			/* its DOUTD loads the core's secondaries (an emit's h7) */
};

/* The code's offset from its base, as word 0 of a DOUTU gives it. */
uint32_t sgxemu_pds_doutu_offset(const struct sgxemu *e, uint32_t w0)
{
	if (!e->p->doutu_offset_bytes)
		return USSE_INSN_BYTES * FIELD_GET(PDS_DOUTU0_ENTRY_MASK, w0);
	return FIELD_GET(PDS_DOUTU0_530_OFF_LO_MASK, w0) << PDS_DOUTU0_530_OFF_LO_SHIFT |
	       ((w0 & PDS_DOUTU0_530_OFF_HI_FLAG) ? PDS_DOUTU0_530_OFF_HI_BYTES : 0);
}

/* An SGX544 row's word @k (0 or 1) of DS@bank; rows 0x20 up are the inputs, either bank. */
static uint32_t row544(const struct pds *s, unsigned int bank, unsigned int row, unsigned int k)
{
	if (row >= PDS544_INPUT_ROW)
		return s->in[(PDS544_ROW_PAIR_WORDS * (row - PDS544_INPUT_ROW) + k) % PDS_INPUTS];
	return s->ds[bank][(PDS544_ROW_PAIR_WORDS * row + k) % PDS_DS_WORDS];
}

/* An SGX544 MOVS's select @sel: src1's pair (0, 1) or src2's (2, 3). */
static uint32_t sel544(const struct pds *s, uint32_t w, unsigned int sel)
{
	unsigned int r1 = FIELD_GET(PDS_MOVS_SRC1_ROW_MASK, w), r2 = FIELD_GET(PDS_EMIT_SRC2_ROW_MASK, w);

	return sel < PDS544_SEL_VAL_SRC2_LO ? row544(s, 0, r1, sel - PDS544_SEL_VAL_SRC1_LO) :
					      row544(s, 1, r2, sel - PDS544_SEL_VAL_SRC2_LO);
}

/*
 * The two words a DOUTU or DOUTD takes: the first by b10-11, the second by b8-9 (hardware,
 * round 3; the forms 0x...185 and 0x...985 read as a pair of one row before).
 */
static void pair544(const struct pds *s, uint32_t w, uint32_t out[2])
{
	out[0] = sel544(s, w, FIELD_GET(PDS544_DOUT_SEL0_MASK, w));
	out[1] = sel544(s, w, FIELD_GET(PDS544_DOUT_SEL1_MASK, w));
}

static uint32_t le32(const uint8_t *b)
{
	return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
}

/* Where DS@bank word @k sits in the data segment. */
static unsigned int ds_word(const struct sgxemu *e, bool two_dword, unsigned int bank, unsigned int k)
{
	if (two_dword || e->p->pds_2dword_interleave)
		return k / PDS_2W_PER_ROW * PDS_2W_ROW_WORDS + bank * PDS_2W_PER_ROW + k % PDS_2W_PER_ROW;
	return k / PDS_8W_PER_BLOCK * PDS_8W_BLOCK_WORDS + bank * PDS_8W_PER_BLOCK +
	       k % PDS_8W_PER_BLOCK;
}

/* the SGX535 reaches 32 KiB of code from a DOUTU's base (sgx535.md, read on a CE4100) */
#define SGX535_DOUTU_REACH_BYTES	0x8000

bool sgxemu_pds_doutu_reaches(struct sgxemu *e, uint32_t w0)
{
	uint32_t off = sgxemu_pds_doutu_offset(e, w0);

	if (e->p->family != SGXEMU_FAMILY_SGX535 || off < SGX535_DOUTU_REACH_BYTES)
		return true;
	sgxemu_fail(e, "PDS: DOUTU 0x%08x: offset 0x%x is past the SGX535's 32 KiB of code", w0,
		    off);
	return false;
}

void sgxemu_pds_ds_place(const struct sgxemu *e, unsigned int i, unsigned int *bank,
			 unsigned int *k)
{
	if (e->p->pds_2dword_interleave) {
		*bank = i % PDS_2W_ROW_WORDS / PDS_2W_PER_ROW;
		*k = i / PDS_2W_ROW_WORDS * PDS_2W_PER_ROW + i % PDS_2W_PER_ROW;
		return;
	}
	*bank = i % PDS_8W_BLOCK_WORDS / PDS_8W_PER_BLOCK;
	*k = i / PDS_8W_BLOCK_WORDS * PDS_8W_PER_BLOCK + i % PDS_8W_PER_BLOCK;
}

static uint32_t u_read(struct pds *s, unsigned int u)
{
	if (u < PDS_U_DS1_BASE)
		return s->ds[0][u];
	if (u < PDS_U_INPUT_BASE)
		return s->ds[1][u - PDS_U_DS1_BASE];
	return u - PDS_U_INPUT_BASE < PDS_INPUTS ? s->in[u - PDS_U_INPUT_BASE] : 0;
}

static void u_write(struct pds *s, unsigned int u, uint32_t v)
{
	if (u < PDS_U_DS1_BASE)
		s->ds[0][u] = v;
	else if (u < PDS_U_INPUT_BASE)
		s->ds[1][u - PDS_U_DS1_BASE] = v;
	else if (u - PDS_U_INPUT_BASE < PDS_INPUTS)
		s->in[u - PDS_U_INPUT_BASE] = v;
}

/* S1 and S2 count 16-bit halves; the model keeps whole words (pds.py). */
static uint32_t s1_read(struct pds *s, unsigned int f)
{
	unsigned int w = f >> 1;

	return w < PDS_DS_WORDS ? s->ds[0][w] : s->in[(w - PDS_DS_WORDS) % PDS_INPUTS];
}

static uint32_t s2_read(struct pds *s, unsigned int f)
{
	return s->ds[1][(f >> 1) % PDS_DS_WORDS];
}

static uint32_t movs_src(struct pds *s, uint32_t w, unsigned int sel)
{
	unsigned int r1 = FIELD_GET(PDS_MOVS_SRC1_ROW_MASK, w), r2 = FIELD_GET(PDS_MOVS_SRC2_ROW_MASK, w);

	if (sel < 2)
		return u_read(s, 2 * r1 + sel < PDS_DS_WORDS ? 2 * r1 + sel :
				 PDS_U_INPUT_BASE + 2 * r1 + sel - PDS_DS_WORDS);
	return s->ds[1][(2 * r2 + sel - 2) % PDS_DS_WORDS];
}

static void doutd(struct pds *s, uint32_t src, uint32_t ctrl, uint32_t off)
{
	unsigned int n = FIELD_GET(PDS_DOUTD_COUNT_MASK, ctrl) + 1;
	unsigned int reg = s->sgx544 ? FIELD_GET(PDS544_DOUTD_REG_MASK, ctrl) :
				       FIELD_GET(PDS_DOUTD_REG_MASK, ctrl);
	uint32_t v;

	for (unsigned int i = 0; i < n; i++) {
		uint8_t b[4];

		if (sgxemu_mmu_read(s->e, s->core, SGXEMU_REQ_EDM, SGX544_BIF_REQ_PDS_SHIFT,
				    src + off + 4 * i, b, sizeof(b)))
			return;
		v = le32(b);
		if ((s->sgx544 && s->sa_load) || (!s->sgx544 && (ctrl & PDS_DOUTD_SA_FLAG))) {
			/* the secondaries persist in the core between tasks; from now on the
			 * EDM's tasks' writes to them hold (hardware, round 4) */
			if (reg + i < PDS_ATTRS)
				s->e->sa[s->core][reg + i] = v;
			s->e->sa_loaded[s->core] = true;
			continue;
		}
		if (reg + i < PDS_ATTRS) {
			s->pa[reg + i] = v;
			if (reg + i + 1 > s->npa)
				s->npa = reg + i + 1;
		}
	}
}

static void movs544(struct pds *s, uint32_t w)
{
	uint32_t pair[PDS544_ROW_PAIR_WORDS];

	switch (FIELD_GET(PDS_MOVS_DEST_MASK, w)) {
	case PDS_MOVS_DEST_VAL_DOUTD:
		pair544(s, w, pair);
		doutd(s, pair[0], pair[1],
		      FIELD_GET(PDS_INSN_OP_MASK, w) == PDS_OP_VAL_MOVS_X2 ?
			      row544(s, 1, FIELD_GET(PDS_EMIT_SRC2_ROW_MASK, w), 0) : 0);
		break;
	case PDS_MOVS_DEST_VAL_DOUTA: {
		uint32_t value = sel544(s, w, FIELD_GET(PDS544_DOUTA_VALUE_SEL_MASK, w));
		uint32_t ctl = sel544(s, w, FIELD_GET(PDS544_DOUTA_CTL_SEL_MASK, w));
		unsigned int reg = FIELD_GET(PDS544_DOUTA_REG_MASK, ctl);

		if ((ctl & PDS544_DOUTA_CTL_HIGH_MASK) || reg >= PDS_ATTRS)
			break;
		s->pa[reg] = value;
		if (reg + 1 > s->npa)
			s->npa = reg + 1;
		break;
	}
	case PDS_MOVS_DEST_VAL_DOUTU:
		pair544(s, w, pair);
		s->doutu[0] = pair[0];
		s->doutu[1] = pair[1];
		s->doutu[2] = 0;
		s->launched = true;
		break;
	default:
		sgxemu_logf(s->e, SGXEMU_TRACE_TASKS_FLAG, "PDS: dout%u not modeled",
			    (unsigned int)FIELD_GET(PDS_MOVS_DEST_MASK, w));
	}
}

static void movs(struct pds *s, uint32_t w)
{
	if (s->sgx544) {
		movs544(s, w);
		return;
	}
	uint32_t out[4] = {
		movs_src(s, w, FIELD_GET(PDS_MOVS_SEL0_MASK, w)),
		movs_src(s, w, FIELD_GET(PDS_MOVS_SEL1_MASK, w)),
		movs_src(s, w, FIELD_GET(PDS_MOVS_SEL2_MASK, w)),
		movs_src(s, w, FIELD_GET(PDS_MOVS_SEL3_MASK, w)),
	};
	bool x2 = FIELD_GET(PDS_INSN_OP_MASK, w) == PDS_OP_VAL_MOVS_X2;

	switch (FIELD_GET(PDS_MOVS_DEST_MASK, w)) {
	case PDS_MOVS_DEST_VAL_DOUTD:
		doutd(s, out[0], out[1], x2 ? out[2] : 0);
		break;
	case PDS_MOVS_DEST_VAL_DOUTA: {
		unsigned int reg = FIELD_GET(PDS_DOUTA_REG_MASK, out[1]);

		if (reg < PDS_ATTRS) {
			s->pa[reg] = out[0];
			if (reg + 1 > s->npa)
				s->npa = reg + 1;
		}
		break;
	}
	case PDS_MOVS_DEST_VAL_DOUTU:
		if (s->emitted) {
			/* hardware: b11 picks the row pair, src1's in DS0 or src2's in DS1 */
			unsigned int bank = (w & PDS_EMIT_PAIR_SRC2_FLAG) ? 1 : 0;
			unsigned int row = bank ? FIELD_GET(PDS_EMIT_SRC2_ROW_MASK, w) :
						  FIELD_GET(PDS_MOVS_SRC1_ROW_MASK, w);

			out[0] = s->ds[bank][(PDS_2W_PER_ROW * row) % PDS_DS_WORDS];
			out[1] = s->ds[bank][(PDS_2W_PER_ROW * row + 1) % PDS_DS_WORDS];
		}
		memcpy(s->doutu, out, sizeof(s->doutu));
		s->launched = true;
		break;
	default:
		sgxemu_logf(s->e, SGXEMU_TRACE_TASKS_FLAG, "PDS: dout%u not modeled",
			    (unsigned int)FIELD_GET(PDS_MOVS_DEST_MASK, w));
	}
}

static void alu(struct pds *s, uint32_t w)
{
	unsigned int op = FIELD_GET(PDS_INSN_OP_MASK, w);
	uint32_t a = s1_read(s, FIELD_GET(PDS_ALU_SRC1_MASK, w));
	uint32_t b = s2_read(s, FIELD_GET(PDS_ALU_SRC2_MASK, w));
	bool sub = w & PDS_INSN_S_FLAG;
	uint32_t r;

	switch (op) {
	case PDS_OP_VAL_ADD:
		r = sub ? a - b : a + b;
		break;
	case PDS_OP_VAL_MUL16:
		r = (a & 0xffff) * (b & 0xffff);
		break;
	case PDS_OP_VAL_ANDOR:
		r = sub ? a & b : a | b;
		break;
	default:
		r = a ^ b;
	}
	u_write(s, s->sgx544 ? FIELD_GET(PDS544_ALU_DST_MASK, w) : FIELD_GET(PDS_ALU_DST_MASK, w), r);
}

/* Where the code starts: see the comment at the top. Returns the word index, or -1. */
int sgxemu_pds_code_start(const uint32_t *w, unsigned int n)
{
	for (unsigned int row = 0; row * PDS_ROW_WORDS < n; row++) {
		unsigned int first = row * PDS_ROW_WORDS;

		for (unsigned int i = first; i < n && i < first + PDS_CODE_MAX_WORDS; i++) {
			if (!w[i])
				break;
			if (w[i] == PDS_INSN_HALT_RAW)
				return (int)first;
		}
	}
	return -1;
}

int sgxemu_pds_run(struct sgxemu *e, unsigned int core, uint32_t addr, bool event, int data_words,
		   const uint32_t in[SGXEMU_PDS_EVENT_INPUTS], unsigned int flags)
{
	uint8_t raw[PDS_PROGRAM_MAX_WORDS * 4];
	uint32_t w[PDS_PROGRAM_MAX_WORDS];
	struct pds s = { .e = e, .core = core, .emitted = data_words >= 0,
			  .sgx544 = e->p->family == SGXEMU_FAMILY_SGX544,
			  .sa_load = flags & SGXEMU_PDS_RUN_SA_FLAG };
	unsigned int n = PDS_PROGRAM_MAX_WORDS, pc, idx;
	int start;
	uint32_t base;
	bool limited;

	/* read what is mapped, a page at most past the start */
	n = (SGX_MMU_PAGE_BYTES - (addr & (SGX_MMU_PAGE_BYTES - 1))) / 4;
	if (n > PDS_PROGRAM_MAX_WORDS)
		n = PDS_PROGRAM_MAX_WORDS;
	if (sgxemu_mmu_read(e, core, SGXEMU_REQ_EDM, SGX544_BIF_REQ_PDS_SHIFT, addr, raw, n * 4)) {
		sgxemu_fail(e, "PDS: program fetch at 0x%08x faulted", addr);
		return -1;
	}
	for (unsigned int i = 0; i < n; i++)
		w[i] = le32(raw + 4 * i);
	if (s.emitted)
		start = data_words;
	else if (s.sgx544)
		start = (int)(PDS544_EVENT_CODE_WORDS_PER_DATA0 *
			      e->core[core].w[SGX_CR_EVENT_PDS_DATA0 / 4]);
	else
		start = sgxemu_pds_code_start(w, n);
	if (in)
		for (unsigned int k = 0; k < SGXEMU_PDS_EVENT_INPUTS && k < PDS_INPUTS; k++)
			s.in[k] = in[k];
	if (start < 0 || (unsigned int)start >= n) {
		sgxemu_fail(e, "PDS: no code found at 0x%08x", addr);
		return -1;
	}
	for (unsigned int k = 0; k < PDS_DS_WORDS; k++)
		for (unsigned int b = 0; b < 2; b++) {
			unsigned int at = ds_word(e, s.emitted || s.sgx544, b, k);

			/* hardware: an emit's program has its words loaded past its rows too; model: an
			 * SGX544 event program's as well */
			s.ds[b][k] = at < (s.emitted || s.sgx544 ? n : (unsigned int)start) ? w[at] : 0;
		}
	sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG, "PDS at 0x%08x: data %d words, %s", addr, start,
		    event ? "event" : "emitted");
	for (pc = (unsigned int)start, idx = 0; pc < n && idx < PDS_STEP_LIMIT; idx++) {
		uint32_t i = w[pc++];
		unsigned int op = FIELD_GET(PDS_INSN_OP_MASK, i), cc = FIELD_GET(PDS_INSN_CC_MASK, i);

		if (i == PDS_INSN_HALT_RAW)
			break;
		if (cc == PDS_INSN_CC_VAL_P0 && !s.p0 && op != PDS_OP_VAL_BRA)
			continue;
		switch (op) {
		case PDS_OP_VAL_MOVS:
		case PDS_OP_VAL_MOVS_X2:
			movs(&s, i);
			break;
		case PDS_OP_VAL_ADD:
		case PDS_OP_VAL_MUL16:
		case PDS_OP_VAL_ANDOR:
		case PDS_OP_VAL_XOR:
			alu(&s, i);
			break;
		case PDS_OP_VAL_TST: {
			uint32_t v = (i & PDS_TST_SEL_FLAG) ? s2_read(&s, FIELD_GET(PDS_ALU_SRC2_MASK, i)) :
							      s1_read(&s, FIELD_GET(PDS_ALU_SRC1_MASK, i));

			s.p0 = v == 0;
			break;
		}
		case PDS_OP_VAL_BRA: {
			bool take = cc == PDS_INSN_CC_VAL_ALWAYS || (cc == PDS_INSN_CC_VAL_P0 && s.p0);

			if (s.sgx544 && (i & PDS544_BRA_INV_FLAG))
				take = !take;
			if (take)
				pc = (unsigned int)start + (s.sgx544 ? FIELD_GET(PDS544_BRA_TARGET_MASK, i) :
								      FIELD_GET(PDS_BRA_TARGET_MASK, i));
			break;
		}
		case PDS_OP_VAL_SHIFT: {
			unsigned int src = FIELD_GET(PDS_SHIFT_SRC_MASK, i), amt = FIELD_GET(PDS_SHIFT_AMT_MASK, i);
			uint32_t v = u_read(&s, src);

			v = amt >= 32 ? 0 : (i & PDS_INSN_S_FLAG) ? v >> amt : v << amt;
			u_write(&s, FIELD_GET(PDS_SHIFT_DST_MASK, i), v);
			break;
		}
		default:
			sgxemu_fail(e, "PDS: unknown word 0x%08x at 0x%08x", i, addr + 4 * (pc - 1));
			return -1;
		}
	}
	if (!s.launched) {
		sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG, "PDS at 0x%08x started no task", addr);
		return 0;
	}
	if (!sgxemu_pds_doutu_reaches(e, s.doutu[0]))
		return -1;
	/*
	 * the task is limited unless its second word's b0 is set: an emit's (hardware), and on the
	 * SGX544 an event program's too (round 3); elsewhere an event's task never is (UKERNEL.md
	 * "The SGX544")
	 */
	limited = (s.emitted || s.sgx544) && !(s.doutu[1] & PDS_DOUTU1_UNLIMITED_FLAG);
	base = sgxemu_code_base(e, core, FIELD_GET(PDS_DOUTU0_CODE_BASE_MASK, s.doutu[0]));
	sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG, "PDS at 0x%08x: DOUTU %08x %08x %08x", addr,
		    s.doutu[0], s.doutu[1], s.doutu[2]);
	sgxemu_usse_start(e, core, base + sgxemu_pds_doutu_offset(e, s.doutu[0]), event, limited, s.pa, s.npa);
	e->task.code_base = base;
	return 0;
}
