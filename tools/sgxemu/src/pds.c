// SPDX-License-Identifier: MIT
/* Copyright © 2026 Andrew Haines */

/*
 * The PDS: runs a program (docs/PDS.md) and starts the USSE task its DOUTU
 * asks for. A port of tools/ukernel/pds.py's interpreter: MOVS to DOUTU, DOUTA
 * and DOUTD, the small ALU, TST, BRA, the shifts and HALT.
 *
 * Where the code starts is not told to the PDS by any register our docs know
 * (EVENT_PDS_DATA0/1's meaning is unknown, sgx544-a31.md "The event PDS
 * registers"). The model takes the code to start at the first 16-byte row
 * from which every word up to the first HALT is nonzero: a program's data
 * rows hold zeros in the programs the driver writes, its code none.
 */
#include <string.h>

#include "sgxemu_int.h"

#define PDS_INSN_HALT_RAW		0xaf000000
#define PDS_PROGRAM_MAX_WORDS		256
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
};

/* The code's offset from its base, as word 0 of a DOUTU gives it. */
uint32_t sgxemu_pds_doutu_offset(const struct sgxemu *e, uint32_t w0)
{
	if (!e->p->doutu_offset_bytes)
		return USSE_INSN_BYTES * FIELD_GET(PDS_DOUTU0_ENTRY_MASK, w0);
	return FIELD_GET(PDS_DOUTU0_530_OFF_LO_MASK, w0) << PDS_DOUTU0_530_OFF_LO_SHIFT |
	       ((w0 & PDS_DOUTU0_530_OFF_HI_FLAG) ? PDS_DOUTU0_530_OFF_HI_BYTES : 0);
}

static uint32_t le32(const uint8_t *b)
{
	return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
}

/* Where DS@bank word @k sits in the data segment. */
static unsigned int ds_word(const struct sgxemu *e, unsigned int bank, unsigned int k)
{
	if (e->p->pds_2dword_interleave)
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
	unsigned int reg = FIELD_GET(PDS_DOUTD_REG_MASK, ctrl);
	uint32_t v;

	for (unsigned int i = 0; i < n; i++) {
		uint8_t b[4];

		if (sgxemu_mmu_read(s->e, s->core, SGXEMU_REQ_EDM, SGX544_BIF_REQ_PDS_SHIFT,
				    src + off + 4 * i, b, sizeof(b)))
			return;
		v = le32(b);
		if (ctrl & PDS_DOUTD_SA_FLAG) {
			/* the secondaries persist in the core between tasks */
			if (reg + i < PDS_ATTRS)
				s->e->sa[s->core][reg + i] = v;
			continue;
		}
		if (reg + i < PDS_ATTRS) {
			s->pa[reg + i] = v;
			if (reg + i + 1 > s->npa)
				s->npa = reg + i + 1;
		}
	}
}

static void movs(struct pds *s, uint32_t w)
{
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
	u_write(s, FIELD_GET(PDS_ALU_DST_MASK, w), r);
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

int sgxemu_pds_run(struct sgxemu *e, unsigned int core, uint32_t addr, bool event, bool limited)
{
	uint8_t raw[PDS_PROGRAM_MAX_WORDS * 4];
	uint32_t w[PDS_PROGRAM_MAX_WORDS];
	struct pds s = { .e = e, .core = core };
	unsigned int n = PDS_PROGRAM_MAX_WORDS, pc, idx;
	int start;
	uint32_t base;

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
	start = sgxemu_pds_code_start(w, n);
	if (start < 0) {
		sgxemu_fail(e, "PDS: no code found at 0x%08x", addr);
		return -1;
	}
	for (unsigned int k = 0; k < PDS_DS_WORDS; k++)
		for (unsigned int b = 0; b < 2; b++) {
			unsigned int at = ds_word(e, b, k);

			s.ds[b][k] = at < (unsigned int)start ? w[at] : 0;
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
		case PDS_OP_VAL_BRA:
			if (cc == PDS_INSN_CC_VAL_ALWAYS || (cc == PDS_INSN_CC_VAL_P0 && s.p0))
				pc = (unsigned int)start + FIELD_GET(PDS_BRA_TARGET_MASK, i);
			break;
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
	base = sgxemu_code_base(e, core, FIELD_GET(PDS_DOUTU0_CODE_BASE_MASK, s.doutu[0]));
	sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG, "PDS at 0x%08x: DOUTU %08x %08x %08x", addr,
		    s.doutu[0], s.doutu[1], s.doutu[2]);
	sgxemu_usse_start(e, core, base + sgxemu_pds_doutu_offset(e, s.doutu[0]), event, limited, s.pa, s.npa);
	e->task.code_base = base;
	return 0;
}
