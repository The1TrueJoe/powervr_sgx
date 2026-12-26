// SPDX-License-Identifier: MIT
/* Copyright © 2026 Joseph Telaak */

/*
 * The SGX545's pixel-side PDS: the background object's, a TA object's and the pixel event's
 * programs, in the SGX545's encoding (docs/PDS.md; mesa/src/sgx/pds/sgx_pds.xml), as
 * pds.c runs the EDM's. Unlike pds.c it starts nothing: it hands the 3D what the DOUTU,
 * DOUTA, DOUTD, DOUTI and DOUTT asked for (pixel.h struct sgxemu_pds_out), and the 3D
 * runs the task. pds_sgx544.c can't serve: the SGX544's MOVS and BRA fields differ.
 *
 * model, where the docs are silent:
 *  - op 0xd with b27 (op0xd.s1, PDS.md "ALU") is NOR: with a zero operand it acts as NOT
 *    (the pixel event's b8 test needs that), and NOR is the guess;
 *  - op 0x4 and 0x6 with b27 were never seen and stop the program;
 *  - conditions other than always (7) and p0 (0) stop the program (cc 3 is the vertex
 *    fetch's, which never runs here);
 *  - MUL16 reads the half its S1/S2 operand names; the other ALU ops whole words.
 */
#include <string.h>

#include "sgx545_3d.h"

#define PDS_INSN_HALT_RAW		0xaf000000u	/* HALT, condition always */
#define PDS_ROW_BYTES			16
#define PDS_ROW_WORDS			4
#define PDS_ROWS_MAX			64
/* model: a program's code is this long at most (the driver's are under 32 words) */
#define PDS_CODE_MAX_WORDS		128
#define PDS_STEP_LIMIT			4096
#define PDS_INSN_OP_MASK		GENMASK(31, 28)
#define   PDS_OP_VAL_MOVS		0x0
#define   PDS_OP_VAL_MOVS_X2		0x2
#define   PDS_OP_VAL_ADD		0x4
#define   PDS_OP_VAL_MUL16		0x6
#define   PDS_OP_VAL_TST		0x8
#define   PDS_OP_VAL_BRA		0x9
#define   PDS_OP_VAL_ANDOR		0xc
#define   PDS_OP_VAL_XOR		0xd
#define   PDS_OP_VAL_SHIFT		0xf
#define PDS_INSN_S_SHIFT		27
#define PDS_INSN_S_FLAG			BIT(PDS_INSN_S_SHIFT)
#define PDS_INSN_CC_MASK		GENMASK(26, 24)
#define   PDS_CC_VAL_P0			0
#define   PDS_CC_VAL_ALWAYS		7
/* MOVS (PDS.md "MOVS"): src1 a DS0 pair row, src2 a DS1 pair row, four selects, the DOUT */
#define PDS_MOVS_SRC1_ROW_MASK		GENMASK(23, 18)
#define PDS_MOVS_SRC2_ROW_MASK		GENMASK(17, 13)
#define PDS_MOVS_SEL0_MASK		GENMASK(12, 11)
#define PDS_MOVS_SEL1_MASK		GENMASK(10, 9)
#define PDS_MOVS_SEL2_MASK		GENMASK(8, 7)
#define PDS_MOVS_SEL3_MASK		GENMASK(6, 5)
#define   PDS_MOVS_SEL_VAL_SRC1_LO	0
#define   PDS_MOVS_SEL_VAL_SRC1_HI	1
#define   PDS_MOVS_SEL_VAL_SRC2_LO	2
#define PDS_MOVS_DEST_MASK		GENMASK(4, 0)
#define   PDS_DEST_VAL_DOUTI		2
#define   PDS_DEST_VAL_DOUTD		3
#define   PDS_DEST_VAL_DOUTT		4
#define   PDS_DEST_VAL_DOUTU		5
#define   PDS_DEST_VAL_DOUTA		6
#define PDS_MOVS_WORDS			4
/* the ALU (PDS.md "ALU"): S1 and S2 count 16-bit halves, U whole words */
#define PDS_ALU_SRC1_MASK		GENMASK(23, 16)
#define PDS_ALU_SRC2_MASK		GENMASK(15, 9)
#define PDS_ALU_DST_MASK		GENMASK(6, 0)
#define PDS_HALF_HI_SHIFT		0		/* an S1/S2 operand's b0: the high half */
#define PDS_HALF_HI_FLAG		BIT(PDS_HALF_HI_SHIFT)
#define PDS_HALF_WORD_MASK		GENMASK(7, 1)
#define PDS_HALF_LO_MASK		GENMASK(15, 0)
#define PDS_HALF_HI_MASK		GENMASK(31, 16)
#define PDS_TST_SEL_S2_SHIFT		8
#define PDS_TST_SEL_S2_FLAG		BIT(PDS_TST_SEL_S2_SHIFT)
#define PDS_BRA_TARGET_MASK		GENMASK(23, 0)
#define PDS_SHIFT_SRC_MASK		GENMASK(23, 16)
#define PDS_SHIFT_AMT_MASK		GENMASK(15, 8)
#define PDS_SHIFT_DST_MASK		GENMASK(7, 0)
#define PDS_WORD_BITS			32
/* DOUTD's control (PDS.md "DOUTD"): dwords - 1, the register, b25 secondaries */
#define PDS_DOUTD_COUNT_MASK		GENMASK(7, 0)
#define PDS_DOUTD_REG_MASK		GENMASK(21, 8)
#define PDS_DOUTD_SA_SHIFT		25
#define PDS_DOUTD_SA_FLAG		BIT(PDS_DOUTD_SA_SHIFT)
/* DOUTA's control (PDS.md "DOUTA"): b8-15 the register */
#define PDS_DOUTA_REG_MASK		GENMASK(15, 8)
/* the U numbering: DS0 0x00-0x3f, DS1 0x40-0x7f, inputs 0x80 up; S1 has the inputs at 0x40 */
#define PDS_DS_WORDS			0x40
#define PDS_U_DS1_BASE			0x40
#define PDS_U_INPUT_BASE		0x80
#define PDS_ATTRS			SGXEMU_PDS_ATTRS
#define PDS_DS_BANKS			2
#define PDS_DS_PER_ROW			2	/* each data store's words in a 16-byte row */

struct pds545 {
	struct sgxemu *e;
	unsigned int core;
	enum sgxemu_pds545_side side;
	uint32_t ds[PDS_DS_BANKS][PDS_DS_WORDS];
	uint32_t in[SGX545_PDS_INPUTS];
	bool p0;
	struct sgxemu_pds_out *out;
};

static uint32_t le32(const uint8_t *b)
{
	uint32_t v;

	memcpy(&v, b, sizeof(v));
	return v;
}

static uint32_t u_read(const struct pds545 *s, unsigned int u)
{
	if (u < PDS_U_DS1_BASE)
		return s->ds[0][u];
	if (u < PDS_U_INPUT_BASE)
		return s->ds[1][u - PDS_U_DS1_BASE];
	return s->in[(u - PDS_U_INPUT_BASE) % SGX545_PDS_INPUTS];
}

static void u_write(struct pds545 *s, unsigned int u, uint32_t v)
{
	if (u < PDS_U_DS1_BASE)
		s->ds[0][u] = v;
	else if (u < PDS_U_INPUT_BASE)
		s->ds[1][u - PDS_U_DS1_BASE] = v;
	else
		s->in[(u - PDS_U_INPUT_BASE) % SGX545_PDS_INPUTS] = v;
}

/* S1: DS0 halves, its words 0x40 up the inputs; S2: DS1 halves */
static uint32_t s1_read(const struct pds545 *s, unsigned int f)
{
	unsigned int w = FIELD_GET(PDS_HALF_WORD_MASK, f);

	return w < PDS_DS_WORDS ? s->ds[0][w] : s->in[(w - PDS_DS_WORDS) % SGX545_PDS_INPUTS];
}

static uint32_t s2_read(const struct pds545 *s, unsigned int f)
{
	return s->ds[1][FIELD_GET(PDS_HALF_WORD_MASK, f) % PDS_DS_WORDS];
}

static uint32_t half(uint32_t v, unsigned int f)
{
	return (f & PDS_HALF_HI_FLAG) ? FIELD_GET(PDS_HALF_HI_MASK, v) :
					FIELD_GET(PDS_HALF_LO_MASK, v);
}

/* a MOVS select: src1 is a DS0 pair (rows 0x20 up the inputs), src2 a DS1 pair */
static uint32_t movs_src(const struct pds545 *s, uint32_t w, unsigned int sel)
{
	unsigned int r1 = FIELD_GET(PDS_MOVS_SRC1_ROW_MASK, w);
	unsigned int r2 = FIELD_GET(PDS_MOVS_SRC2_ROW_MASK, w);
	unsigned int k;

	if (sel <= PDS_MOVS_SEL_VAL_SRC1_HI) {
		k = PDS_DS_PER_ROW * r1 + sel;
		return k < PDS_DS_WORDS ? s->ds[0][k] :
					  s->in[(k - PDS_DS_WORDS) % SGX545_PDS_INPUTS];
	}
	return s->ds[1][(PDS_DS_PER_ROW * r2 + sel - PDS_MOVS_SEL_VAL_SRC2_LO) % PDS_DS_WORDS];
}

static void pa_put(struct pds545 *s, unsigned int reg, uint32_t v)
{
	if (reg >= PDS_ATTRS)
		return;
	if (s->side == SGXEMU_PDS545_SECONDARY) {
		/* the secondaries stay in the core between tasks */
		s->e->sa[s->core][reg] = v;
		return;
	}
	s->out->pa[reg] = v;
	if (reg + 1 > s->out->npa)
		s->out->npa = reg + 1;
}

static int doutd(struct pds545 *s, uint32_t src, uint32_t ctrl)
{
	unsigned int n = FIELD_GET(PDS_DOUTD_COUNT_MASK, ctrl) + 1;
	unsigned int reg = FIELD_GET(PDS_DOUTD_REG_MASK, ctrl);

	sgxemu_logf(s->e, SGXEMU_TRACE_TASKS_FLAG, "PDS: DOUTD 0x%08x 0x%08x", src, ctrl);
	for (unsigned int i = 0; i < n; i++) {
		uint8_t b[4];
		uint32_t v;

		if (sgxemu_mmu_read(s->e, s->core, SGXEMU_REQ_3D, SGX544_BIF_REQ_PDS_SHIFT,
				    src + 4 * i, b, sizeof(b))) {
			sgxemu_fail(s->e, "PDS: a DOUTD from 0x%08x faulted", src + 4 * i);
			return -1;
		}
		v = le32(b);
		if (ctrl & PDS_DOUTD_SA_FLAG) {
			if (reg + i < PDS_ATTRS)
				s->e->sa[s->core][reg + i] = v;
		} else {
			pa_put(s, reg + i, v);
		}
	}
	return 0;
}

static int movs(struct pds545 *s, uint32_t w)
{
	uint32_t v[PDS_MOVS_WORDS] = {
		movs_src(s, w, FIELD_GET(PDS_MOVS_SEL0_MASK, w)),
		movs_src(s, w, FIELD_GET(PDS_MOVS_SEL1_MASK, w)),
		movs_src(s, w, FIELD_GET(PDS_MOVS_SEL2_MASK, w)),
		movs_src(s, w, FIELD_GET(PDS_MOVS_SEL3_MASK, w)),
	};
	struct sgxemu_pds_out *o = s->out;
	bool x2 = FIELD_GET(PDS_INSN_OP_MASK, w) == PDS_OP_VAL_MOVS_X2;

	switch (FIELD_GET(PDS_MOVS_DEST_MASK, w)) {
	case PDS_DEST_VAL_DOUTD:
		/* .x2 adds word 2 to the address (PDS.md "DOUTD") */
		return doutd(s, v[0] + (x2 ? v[2] : 0), v[1]);
	case PDS_DEST_VAL_DOUTA:
		pa_put(s, FIELD_GET(PDS_DOUTA_REG_MASK, v[1]), v[0]);
		return 0;
	case PDS_DEST_VAL_DOUTU:
		sgxemu_logf(s->e, SGXEMU_TRACE_TASKS_FLAG, "PDS: DOUTU %08x %08x %08x", v[0], v[1],
			    v[2]);
		memcpy(o->doutu, v, sizeof(o->doutu));
		o->launched = true;
		return 0;
	case PDS_DEST_VAL_DOUTI:
		if (o->ndouti >= SGXEMU_PDS_DOUTIS_MAX) {
			sgxemu_fail(s->e, "PDS: more than %u DOUTIs", SGXEMU_PDS_DOUTIS_MAX);
			return -1;
		}
		sgxemu_logf(s->e, SGXEMU_TRACE_TASKS_FLAG, "PDS: DOUTI %08x %08x", v[0], v[1]);
		o->douti[o->ndouti].word = v[0];
		o->douti[o->ndouti].next = v[1];
		o->douti[o->ndouti].regs = 0;
		o->douti[o->ndouti].texel_regs = 0;
		o->ndouti++;
		return 0;
	case PDS_DEST_VAL_DOUTT:
		if (o->ndoutt >= SGXEMU_PDS_DOUTTS_MAX) {
			sgxemu_fail(s->e, "PDS: more than %u DOUTTs", SGXEMU_PDS_DOUTTS_MAX);
			return -1;
		}
		sgxemu_logf(s->e, SGXEMU_TRACE_TASKS_FLAG, "PDS: DOUTT %08x %08x %08x %08x (pa from %u)",
			    v[0], v[1], v[2], v[3], o->npa);
		memcpy(o->doutt[o->ndoutt], v, sizeof(o->doutt[o->ndoutt]));
		o->doutt_ret[o->ndoutt] = 0;	/* the return form is T3's (sgx545_tex.c) */
		o->ndoutt++;
		return 0;
	}
	sgxemu_fail(s->e, "PDS: dout%u is not modeled",
		    (unsigned int)FIELD_GET(PDS_MOVS_DEST_MASK, w));
	return -1;
}

static int alu(struct pds545 *s, uint32_t w)
{
	unsigned int op = FIELD_GET(PDS_INSN_OP_MASK, w);
	unsigned int f1 = FIELD_GET(PDS_ALU_SRC1_MASK, w), f2 = FIELD_GET(PDS_ALU_SRC2_MASK, w);
	uint32_t a = s1_read(s, f1), b = s2_read(s, f2), r;
	bool s27 = w & PDS_INSN_S_FLAG;

	switch (op) {
	case PDS_OP_VAL_ADD:
		if (s27)
			goto unseen;
		r = a + b;
		break;
	case PDS_OP_VAL_MUL16:
		if (s27)
			goto unseen;
		r = half(a, f1) * half(b, f2);
		break;
	case PDS_OP_VAL_ANDOR:
		r = s27 ? a & b : a | b;
		break;
	default:
		r = s27 ? ~(a | b) : a ^ b;
		break;
	}
	u_write(s, FIELD_GET(PDS_ALU_DST_MASK, w), r);
	return 0;
unseen:
	sgxemu_fail(s->e, "PDS: op 0x%x with b27 (0x%08x) is not modeled", op, w);
	return -1;
}

/* up to @want words from @va into @w, a page at a time; *n gets how many were mapped */
static int fetch(struct sgxemu *e, unsigned int core, uint32_t va, uint32_t *w, unsigned int want,
		 unsigned int *n)
{
	static uint8_t b[SGX_MMU_PAGE_BYTES];

	for (*n = 0; *n < want;) {
		uint32_t at = va + 4 * *n;
		unsigned int k = (SGX_MMU_PAGE_BYTES - (at & (SGX_MMU_PAGE_BYTES - 1))) / 4;

		if (k > want - *n)
			k = want - *n;
		if (sgxemu_mmu_read(e, core, SGXEMU_REQ_3D, SGX544_BIF_REQ_PDS_SHIFT, at, b,
				    4 * k)) {
			if (*n)
				return 0;
			sgxemu_fail(e, "PDS: the program at 0x%08x faulted", va);
			return -1;
		}
		for (unsigned int i = 0; i < k; i++)
			w[*n + i] = le32(b + 4 * i);
		*n += k;
	}
	return 0;
}

int sgxemu_pds545_run(struct sgxemu *e, unsigned int core, uint32_t addr, unsigned int rows,
		      const uint32_t *in, enum sgxemu_pds545_side side, struct sgxemu_pds_out *out)
{
	static uint32_t w[PDS_ROWS_MAX * PDS_ROW_WORDS + PDS_CODE_MAX_WORDS];
	struct pds545 s = { .e = e, .core = core, .side = side, .out = out };
	unsigned int n, start, pc, steps;

	memset(out, 0, sizeof(*out));
	if (rows > PDS_ROWS_MAX) {
		sgxemu_fail(e, "PDS: %u data rows at 0x%08x", rows, addr);
		return -1;
	}
	if (fetch(e, core, addr, w, rows * PDS_ROW_WORDS + PDS_CODE_MAX_WORDS, &n))
		return -1;
	if (rows) {
		start = rows * PDS_ROW_WORDS;
	} else {
		int at = sgxemu_pds_code_start(w, n);

		if (at < 0) {
			sgxemu_fail(e, "PDS: no code found at 0x%08x", addr);
			return -1;
		}
		start = (unsigned int)at;
	}
	if (start >= n) {
		sgxemu_fail(e, "PDS: the program at 0x%08x has no code after its %u rows", addr,
			    rows);
		return -1;
	}
	/* the data segment: on the SGX545 a row is DS0's pair, then DS1's (the 2-dword interleave) */
	for (unsigned int i = 0, bank, k; i < start; i++) {
		sgxemu_pds_ds_place(e, i, &bank, &k);
		s.ds[bank][k % PDS_DS_WORDS] = w[i];
	}
	if (in)
		memcpy(s.in, in, sizeof(s.in));
	for (pc = start, steps = 0; pc < n && steps < PDS_STEP_LIMIT; steps++) {
		uint32_t i = w[pc++];
		unsigned int op = FIELD_GET(PDS_INSN_OP_MASK, i);
		unsigned int cc = FIELD_GET(PDS_INSN_CC_MASK, i);

		if (i == PDS_INSN_HALT_RAW)
			return 0;
		if (cc != PDS_CC_VAL_ALWAYS && cc != PDS_CC_VAL_P0) {
			sgxemu_fail(e, "PDS: condition %u (0x%08x at 0x%08x) is not modeled", cc, i,
				    addr + 4 * (pc - 1));
			return -1;
		}
		if (op == PDS_OP_VAL_BRA) {
			if (cc == PDS_CC_VAL_ALWAYS || s.p0)
				pc = start + FIELD_GET(PDS_BRA_TARGET_MASK, i);
			continue;
		}
		if (cc == PDS_CC_VAL_P0 && !s.p0)
			continue;
		switch (op) {
		case PDS_OP_VAL_MOVS:
		case PDS_OP_VAL_MOVS_X2:
			if (movs(&s, i))
				return -1;
			break;
		case PDS_OP_VAL_ADD:
		case PDS_OP_VAL_MUL16:
		case PDS_OP_VAL_ANDOR:
		case PDS_OP_VAL_XOR:
			if (alu(&s, i))
				return -1;
			break;
		case PDS_OP_VAL_TST: {
			uint32_t v = (i & PDS_TST_SEL_S2_FLAG) ?
				     s2_read(&s, FIELD_GET(PDS_ALU_SRC2_MASK, i)) :
				     s1_read(&s, FIELD_GET(PDS_ALU_SRC1_MASK, i));

			s.p0 = v == 0;
			break;
		}
		case PDS_OP_VAL_SHIFT: {
			unsigned int amt = FIELD_GET(PDS_SHIFT_AMT_MASK, i);
			uint32_t v = u_read(&s, FIELD_GET(PDS_SHIFT_SRC_MASK, i));

			v = amt >= PDS_WORD_BITS ? 0 : (i & PDS_INSN_S_FLAG) ? v >> amt : v << amt;
			u_write(&s, FIELD_GET(PDS_SHIFT_DST_MASK, i), v);
			break;
		}
		default:
			sgxemu_fail(e, "PDS: unknown word 0x%08x at 0x%08x", i,
				    addr + 4 * (pc - 1));
			return -1;
		}
	}
	sgxemu_fail(e, "PDS: the program at 0x%08x ran off its end", addr);
	return -1;
}
