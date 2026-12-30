// SPDX-License-Identifier: MIT
/* Copyright © 2026 Andrew Haines */

/*
 * The SGX544's pixel-side PDS: the programs the 3D runs (a background or
 * object's secondary and primary, the pixel event). The encodings are the
 * SGX544's as our driver writes them (mesa/src/gallium/winsys/sgx/drm/
 * sgx544_words.h, "PDS instructions") and docs/PDS.md's:
 *
 *   MOVS   op 0: src1 row b18-23, src2 row b12-17, selects out0 b11 (one bit),
 *          out1 b9-10, out2 b7-8, out3 b5-6 (0 src1.lo, 1 src1.hi, 2 src2.lo,
 *          3 src2.hi), dest b0-4; a DOUTI's MOVS has its own fields (below)
 *   CMOV   op 1, TEST op 8, BRA op 9 (b23 inverts, target b0-22), LOGIC op c
 *          (b27 and/or), HALT 0xaf000000
 *
 * Data is in the two-dword interleave: row r is DS0 words 2r and 2r+1, then
 * DS1 words 2r and 2r+1 (sgx544-a31.md, "The pixel-event program's data
 * layout", D). Rows 0x18 up are the temporaries, rows 0x20 up the inputs.
 *
 * model (G): a DOUT's words are its selects out0, out3, out2 in that order:
 * the driver's programs put DOUTU word 1 and DOUTA's control word where out3
 * reads them. A TEST sets p0 when its source is 0 (PDS.md "TST"); a CMOV
 * writes src1 when p0 is set and src2 when not.
 */
#include <string.h>

#include "pixel.h"

#define PDS_INSN_HALT_RAW		0xaf000000u
#define PDS_PROGRAM_MAX_WORDS		256
#define PDS_ROW_WORDS			4
#define PDS_ROW_DS_WORDS		2
#define PDS_STEP_LIMIT			4096
#define PDS_DS_WORDS			0x40
#define PDS_INPUTS			2
#define PDS_TEMP_ROW			0x18
#define PDS_INPUT_ROW			0x20

#define PDS_OP_MASK			GENMASK(31, 28)
#define   PDS_OP_VAL_MOVS		0x0
#define   PDS_OP_VAL_CMOV		0x1
#define   PDS_OP_VAL_MOVS_X2		0x2	/* a MOVS whose DOUT adds src2's first word to its address */
#define   PDS_OP_VAL_MUL16		0x6
#define   PDS_OP_VAL_TEST		0x8
#define   PDS_OP_VAL_BRA		0x9
#define   PDS_OP_VAL_LOGIC		0xc
#define PDS_LOGIC_AND_SHIFT		27
#define PDS_LOGIC_AND_FLAG		BIT(PDS_LOGIC_AND_SHIFT)
#define PDS_CC_MASK			GENMASK(26, 24)
#define   PDS_CC_VAL_P0			0
#define   PDS_CC_VAL_PE_A		3
#define   PDS_CC_VAL_PE_B		4
#define   PDS_CC_VAL_ALWAYS		7
#define PDS_MOVS_SRC1_MASK		GENMASK(23, 18)
#define PDS_MOVS_SRC2_MASK		GENMASK(17, 12)
#define PDS_MOVS_SEL0_SHIFT		11
#define PDS_MOVS_SEL0_FLAG		BIT(PDS_MOVS_SEL0_SHIFT)
#define PDS_MOVS_SEL1_MASK		GENMASK(10, 9)
#define PDS_MOVS_SEL2_MASK		GENMASK(8, 7)
#define PDS_MOVS_SEL3_MASK		GENMASK(6, 5)
#define PDS_MOVS_DEST_MASK		GENMASK(3, 0)	/* b4: a vertex DOUTU's, not understood */
#define   PDS_DEST_VAL_DOUTI		2
#define   PDS_DEST_VAL_DOUTD		3
#define   PDS_DEST_VAL_DOUTT		4
#define   PDS_DEST_VAL_DOUTU		5
#define   PDS_DEST_VAL_DOUTA		6
#define PDS_SEL_VAL_SRC1_LO		0
#define PDS_SEL_VAL_SRC1_HI		1
#define PDS_SEL_VAL_SRC2_LO		2
#define PDS_SEL_VAL_SRC2_HI		3
/* a DOUTT word's index ^ this: the other pair (src1's two words against src2's) */
#define PDS_DOUTT_HALVES_SWAP		2u
/* a DOUTI's MOVS (sgx544_words.h SGX544_PDS_DOUTI_MOVS_*): its word's row and place, the next's */
#define PDS_DOUTI_DEST_MASK		GENMASK(3, 0)
#define PDS_DOUTI_REGS_MASK		GENMASK(5, 4)
#define PDS_DOUTI_NEXT_SEL_MASK		GENMASK(9, 8)
#define PDS_DOUTI_WORD_SEL_MASK		GENMASK(11, 10)
#define PDS_DOUTI_TEXEL_REGS_MASK	GENMASK(7, 6)	/* sgx544_words.h SGX544_PDS_DOUTI_TEXEL_REGS_MASK */
#define PDS_DOUTT_RETURN_MASK		GENMASK(5, 4)	/* sgx544_words.h SGX544_PDS_DOUTT_RETURN_MASK */
/* DOUTA's control word: the register in b8 up (PDS.md "DOUTA") */
#define PDS_DOUTA_REG_MASK		GENMASK(15, 8)
#define PDS_DOUTA_CTL_HIGH_MASK		GENMASK(31, 16)
/* a DOUTA's own selects (emulator probes 7 and 8 on the tablet; the PDS_SEL_VAL_* values): not the DOUT
 * swizzle fields the other DOUTs read */
#define PDS_DOUTA_VALUE_SEL_MASK	GENMASK(11, 10)
#define PDS_DOUTA_CTL_SEL_MASK		GENMASK(9, 8)
/* DOUTD's control word: the dwords less one, the first pa register (sgx544_words.h SGX544_PDS_DOUTD_CTL_*) */
#define PDS_DOUTD_DWORDS_MASK		GENMASK(7, 0)
#define PDS_DOUTD_REG_MASK		GENMASK(15, 8)
#define PDS_DOUTD_DWORD_BYTES		4
#define PDS_S1_HALF_SHIFT		0	/* an S1 operand's b0: the word's high half */
#define PDS_S1_HALF_FLAG		BIT(PDS_S1_HALF_SHIFT)
#define PDS_HALF_BITS			16
#define PDS_HALF_MASK			GENMASK(15, 0)
#define PDS_ALU_SRC1_MASK		GENMASK(23, 16)	/* S1: 16-bit halves */
#define PDS_ALU_SRC2_MASK		GENMASK(15, 9)	/* S2: DS1 words; 0x40 up the inputs */
#define PDS_ALU_DST_MASK		GENMASK(8, 0)	/* U: DS0, DS1 at 0x40, inputs at 0x80 */
#define PDS_U_DS1_BASE			0x40
#define PDS_U_INPUT_BASE		0x80
#define PDS_S2_INPUT_BASE		0x40
#define PDS_BRA_INV_SHIFT		23
#define PDS_BRA_INV_FLAG		BIT(PDS_BRA_INV_SHIFT)
#define PDS_BRA_TARGET_MASK		GENMASK(22, 0)

/* DOUTU word 0 (sgx544_words.h SGX544_DOUTU_W0_*) */
#define DOUTU_W0_TEMPS_MASK		GENMASK(31, 24)
#define DOUTU_W0_OFFSET_MASK		GENMASK(22, 4)
#define DOUTU_W0_VTX_OFFSET_MASK	GENMASK(23, 4)	/* a vertex task's (sgx544_words.h SGX544_VTX_DOUTU_W0_OFFSET_MASK) */
#define DOUTU_W0_BASE_MASK		GENMASK(3, 0)
#define DOUTU_TEMPS_PER_UNIT		4
#define USSE_INSN_BYTES			8

struct pds544 {
	uint32_t ds[2][PDS_DS_WORDS];
	uint32_t in[PDS_INPUTS];
	bool p0;
};

static uint32_t le32(const uint8_t *b)
{
	return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
}

/* a row's pair: DS0's (bank 0) or DS1's (bank 1); rows 0x20 up are the inputs */
static uint32_t row_word(const struct pds544 *s, unsigned int bank, unsigned int row, unsigned int k)
{
	if (row >= PDS_INPUT_ROW)
		return s->in[k % PDS_INPUTS];
	return s->ds[bank][(PDS_ROW_DS_WORDS * row + k) % PDS_DS_WORDS];
}

static uint32_t sel_word(const struct pds544 *s, uint32_t w, unsigned int sel)
{
	unsigned int r1 = FIELD_GET(PDS_MOVS_SRC1_MASK, w), r2 = FIELD_GET(PDS_MOVS_SRC2_MASK, w);

	switch (sel) {
	case PDS_SEL_VAL_SRC1_LO: return row_word(s, 0, r1, 0);
	case PDS_SEL_VAL_SRC1_HI: return row_word(s, 0, r1, 1);
	case PDS_SEL_VAL_SRC2_LO: return row_word(s, 1, r2, 0);
	default: return row_word(s, 1, r2, 1);
	}
}

/* a row's four places as memory holds them: DS0 lo, DS0 hi, DS1 lo, DS1 hi */
static uint32_t place_word(const struct pds544 *s, unsigned int row, unsigned int place)
{
	return row_word(s, place / PDS_ROW_DS_WORDS, row, place % PDS_ROW_DS_WORDS);
}

static uint32_t s1_read(const struct pds544 *s, unsigned int f)
{
	unsigned int w = f >> 1;

	return w < PDS_DS_WORDS ? s->ds[0][w] : s->in[(w - PDS_DS_WORDS) % PDS_INPUTS];
}

static uint32_t s2_read(const struct pds544 *s, unsigned int f)
{
	return f < PDS_S2_INPUT_BASE ? s->ds[1][f] : s->in[(f - PDS_S2_INPUT_BASE) % PDS_INPUTS];
}

static void u_write(struct pds544 *s, unsigned int u, uint32_t v)
{
	if (u < PDS_U_DS1_BASE)
		s->ds[0][u] = v;
	else if (u < PDS_U_INPUT_BASE)
		s->ds[1][u - PDS_U_DS1_BASE] = v;
}

/* an S1 operand's 16-bit half: the word f >> 1, its high half when b0 is set */
static uint32_t s1_half(const struct pds544 *s, unsigned int f)
{
	uint32_t v = s1_read(s, f);

	return (f & PDS_S1_HALF_FLAG) ? v >> PDS_HALF_BITS : v & PDS_HALF_MASK;
}

/* the base the task's absolute targets (ba, phas.i) count from (docs/ISA.md, hwt_window) */
uint32_t sgxemu_pds544_doutu_base(struct sgxemu *e, unsigned int core, uint32_t w0)
{
	return sgxemu_code_base(e, core, FIELD_GET(DOUTU_W0_BASE_MASK, w0));
}

uint32_t sgxemu_pds544_doutu_pc(struct sgxemu *e, unsigned int core, uint32_t w0, bool vertex)
{
	return sgxemu_pds544_doutu_base(e, core, w0) +
	       USSE_INSN_BYTES * (vertex ? FIELD_GET(DOUTU_W0_VTX_OFFSET_MASK, w0) :
					   FIELD_GET(DOUTU_W0_OFFSET_MASK, w0));
}

/* whether condition @cc holds: 0 p0, 3 and 4 the conditions the hardware hands in, 7 always */
static int cond(struct sgxemu *e, const struct pds544 *s, unsigned int cc, uint32_t conds, bool *ok)
{
	switch (cc) {
	case PDS_CC_VAL_ALWAYS: return true;
	case PDS_CC_VAL_P0: return s->p0;
	case PDS_CC_VAL_PE_A: return conds & SGXEMU_PDS_COND_PE_A_FLAG;
	case PDS_CC_VAL_PE_B: return conds & SGXEMU_PDS_COND_PE_B_FLAG;
	}
	sgxemu_fail(e, "PDS: condition %u is not modeled", cc);
	*ok = false;
	return false;
}

/* DOUTD: @ctl's dwords from @addr into the task's pa (model: the TA's requestor) */
static int doutd(struct sgxemu *e, unsigned int core, uint32_t addr, uint32_t ctl,
		 struct sgxemu_pds_out *out)
{
	unsigned int n = FIELD_GET(PDS_DOUTD_DWORDS_MASK, ctl) + 1, reg = FIELD_GET(PDS_DOUTD_REG_MASK, ctl);
	uint8_t b[PDS_DOUTD_DWORD_BYTES];

	if (reg + n > SGXEMU_PDS_ATTRS) {
		sgxemu_fail(e, "PDS: DOUTD of %u dwords to pa%u", n, reg);
		return -1;
	}
	for (unsigned int i = 0; i < n; i++) {
		if (sgxemu_mmu_read(e, core, SGXEMU_REQ_TA, SGX544_BIF_REQ_PDS_SHIFT,
				    addr + PDS_DOUTD_DWORD_BYTES * i, b, sizeof(b))) {
			sgxemu_fail(e, "PDS: DOUTD from 0x%08x faulted", addr);
			return -1;
		}
		out->pa[reg + i] = le32(b);
	}
	if (reg + n > out->npa)
		out->npa = reg + n;
	return 0;
}

unsigned int sgxemu_pds544_doutu_temps(uint32_t w0)
{
	return FIELD_GET(DOUTU_W0_TEMPS_MASK, w0) * DOUTU_TEMPS_PER_UNIT;
}

static int movs(struct sgxemu *e, unsigned int core, struct pds544 *s, uint32_t w,
		enum sgxemu_pds544_side side, bool x2, struct sgxemu_pds_out *out)
{
	uint32_t sel[4] = {
		sel_word(s, w, (w & PDS_MOVS_SEL0_FLAG) ? PDS_SEL_VAL_SRC1_HI : PDS_SEL_VAL_SRC1_LO),
		sel_word(s, w, FIELD_GET(PDS_MOVS_SEL1_MASK, w)),
		sel_word(s, w, FIELD_GET(PDS_MOVS_SEL2_MASK, w)),
		sel_word(s, w, FIELD_GET(PDS_MOVS_SEL3_MASK, w)),
	};
	/* model: a DOUT's words in the order out0, out3, out2 (see the top) */
	uint32_t d[3] = { sel[0], sel[3], sel[2] };

	/* model: .x2 adds src2's first word (a MUL16's product) to the DOUT's address word */
	if (x2)
		d[0] += row_word(s, 1, FIELD_GET(PDS_MOVS_SRC2_MASK, w), 0);
	if (FIELD_GET(PDS_DOUTI_DEST_MASK, w) == PDS_DEST_VAL_DOUTI) {
		unsigned int row = FIELD_GET(PDS_MOVS_SRC2_MASK, w), next = FIELD_GET(PDS_MOVS_SRC1_MASK, w);

		if (out->ndouti >= SGXEMU_PDS_DOUTIS_MAX) {
			sgxemu_fail(e, "PDS: more than %u DOUTIs", SGXEMU_PDS_DOUTIS_MAX);
			return -1;
		}
		out->douti[out->ndouti].word = place_word(s, row, FIELD_GET(PDS_DOUTI_WORD_SEL_MASK, w));
		out->douti[out->ndouti].next = place_word(s, next, FIELD_GET(PDS_DOUTI_NEXT_SEL_MASK, w));
		out->douti[out->ndouti].regs = FIELD_GET(PDS_DOUTI_REGS_MASK, w);
		out->douti[out->ndouti].texel_regs = FIELD_GET(PDS_DOUTI_TEXEL_REGS_MASK, w);
		out->ndouti++;
		return 0;
	}
	switch (FIELD_GET(PDS_MOVS_DEST_MASK, w)) {
	case PDS_DEST_VAL_DOUTU:
		memcpy(out->doutu, d, sizeof(out->doutu));
		out->launched = true;
		return 0;
	case PDS_DEST_VAL_DOUTA: {
		/* emulator probes 7 and 8: the value's select is b10-11, the control's b8-9 */
		uint32_t value = sel_word(s, w, FIELD_GET(PDS_DOUTA_VALUE_SEL_MASK, w));
		uint32_t ctl = sel_word(s, w, FIELD_GET(PDS_DOUTA_CTL_SEL_MASK, w));
		unsigned int reg = FIELD_GET(PDS_DOUTA_REG_MASK, ctl);

		/* emulator probe 8: a control word with b16 up set (0x30000, in0) wrote no pa
		 * register; where it went, if anywhere, is not known */
		if (ctl & PDS_DOUTA_CTL_HIGH_MASK)
			return 0;

		if (reg >= SGXEMU_PDS_ATTRS)
			return 0;
		if (side == SGXEMU_PDS544_SECONDARY) {
			/* model: as a DOUTD load of the secondaries (pds.c) */
			e->sa[core][reg] = value;
			e->sa_loaded[core] = true;
		} else {
			out->pa[reg] = value;
			if (reg + 1 > out->npa)
				out->npa = reg + 1;
		}
		return 0;
	}
	case PDS_DEST_VAL_DOUTT:
		/*
		 * model: a DOUTT takes src1's pair then src2's (sgx544_words.h: the driver's
		 * DOUTTs, whose selects are all 0, hand over data words 4-7 from rows 1 and 1,
		 * and 8-11 from rows 2 and 2, and the hardware read them as T0-T3). With
		 * out0's select set (b11) the pairs swap: src2's pair is T0-T1 and src1's T2-T3.
		 * The second sample of the PDS's two-sample form (pds_two_samples, A31
		 * 2026-12-28) is 0x070c2834 with its texture's
		 * T0-T3 in data words 10-13: rows 3 (DS0, words 12-13) and 2 (DS1, words 10-11),
		 * sampled right on the hardware. model: b11 swaps (the two words seen)
		 */
		if (out->ndoutt >= SGXEMU_PDS_DOUTTS_MAX) {
			sgxemu_fail(e, "PDS: more than %u DOUTTs", SGXEMU_PDS_DOUTTS_MAX);
			return -1;
		}
		for (unsigned int k = 0; k < SGXEMU_PDS_DOUTT_WORDS; k++)
			out->doutt[out->ndoutt][k] =
				sel_word(s, w, (w & PDS_MOVS_SEL0_FLAG) ? k ^ PDS_DOUTT_HALVES_SWAP : k);
		out->doutt_ret[out->ndoutt++] = FIELD_GET(PDS_DOUTT_RETURN_MASK, w);
		return 0;
	case PDS_DEST_VAL_DOUTD:
		if (side == SGXEMU_PDS544_VERTEX)
			return doutd(e, core, d[0], d[1], out);
		break;
	}
	sgxemu_fail(e, "PDS: dout%u is not modeled on this side",
		    (unsigned int)FIELD_GET(PDS_MOVS_DEST_MASK, w));
	return -1;
}

int sgxemu_pds544_run(struct sgxemu *e, unsigned int core, uint32_t addr, int data_words,
		      const uint32_t in[2], uint32_t conds, enum sgxemu_pds544_side side,
		      struct sgxemu_pds_out *out)
{
	enum sgxemu_req req = side == SGXEMU_PDS544_VERTEX ? SGXEMU_REQ_TA : SGXEMU_REQ_3D;
	uint8_t raw[PDS_PROGRAM_MAX_WORDS * 4];
	uint32_t w[PDS_PROGRAM_MAX_WORDS];
	struct pds544 s = { .in = { in ? in[0] : 0, in ? in[1] : 0 } };
	unsigned int n, pc, steps;
	int start;

	memset(out, 0, sizeof(*out));
	/*
	 * The program's first page, then the next while it is mapped: a program may cross a page
	 * (a vertex program 0xfc0 into its page, dEQP fragment_ops.stencil), and the fetch stops
	 * at the first unmapped page without a fault, as the model cannot tell the end beforehand.
	 */
	n = (SGX_MMU_PAGE_BYTES - (addr & (SGX_MMU_PAGE_BYTES - 1))) / 4;
	if (n > PDS_PROGRAM_MAX_WORDS)
		n = PDS_PROGRAM_MAX_WORDS;
	if (sgxemu_mmu_read(e, core, req, SGX544_BIF_REQ_PDS_SHIFT, addr, raw, n * 4)) {
		sgxemu_fail(e, "PDS: program fetch at 0x%08x faulted", addr);
		return -1;
	}
	if (n < PDS_PROGRAM_MAX_WORDS) {
		uint32_t next = addr + 4 * n;
		uint64_t pa;

		if (!sgxemu_mmu_translate(e, core, req, next, false, &pa) &&
		    !sgxemu_mmu_read(e, core, req, SGX544_BIF_REQ_PDS_SHIFT, next, raw + 4 * n,
				     4 * (PDS_PROGRAM_MAX_WORDS - n)))
			n = PDS_PROGRAM_MAX_WORDS;
	}
	for (unsigned int i = 0; i < n; i++)
		w[i] = le32(raw + 4 * i);
	start = data_words >= 0 ? data_words : sgxemu_pds_code_start(w, n);
	if (start < 0 || (unsigned int)start >= n) {
		sgxemu_fail(e, "PDS: no code found at 0x%08x", addr);
		return -1;
	}
	for (unsigned int i = 0; i < (unsigned int)start; i++) {
		unsigned int row = i / PDS_ROW_WORDS, place = i % PDS_ROW_WORDS;

		s.ds[place / PDS_ROW_DS_WORDS][(PDS_ROW_DS_WORDS * row + place % PDS_ROW_DS_WORDS) %
					       PDS_DS_WORDS] = w[i];
	}
	for (pc = (unsigned int)start, steps = 0; pc < n && steps < PDS_STEP_LIMIT; steps++) {
		uint32_t i = w[pc++];
		unsigned int cc = FIELD_GET(PDS_CC_MASK, i);
		bool ok = true;

		if (i == PDS_INSN_HALT_RAW)
			return 0;
		switch (FIELD_GET(PDS_OP_MASK, i)) {
		case PDS_OP_VAL_MOVS:
		case PDS_OP_VAL_MOVS_X2:
			if (!cond(e, &s, cc, conds, &ok)) {
				if (!ok)
					return -1;
				break;
			}
			if (movs(e, core, &s, i, side, FIELD_GET(PDS_OP_MASK, i) == PDS_OP_VAL_MOVS_X2, out))
				return -1;
			break;
		case PDS_OP_VAL_MUL16:
			u_write(&s, FIELD_GET(PDS_ALU_DST_MASK, i),
				s1_half(&s, FIELD_GET(PDS_ALU_SRC1_MASK, i)) *
				(s2_read(&s, FIELD_GET(PDS_ALU_SRC2_MASK, i)) & PDS_HALF_MASK));
			break;
		case PDS_OP_VAL_CMOV:
			u_write(&s, FIELD_GET(PDS_ALU_DST_MASK, i),
				s.p0 ? s1_read(&s, FIELD_GET(PDS_ALU_SRC1_MASK, i)) :
				       s2_read(&s, FIELD_GET(PDS_ALU_SRC2_MASK, i)));
			break;
		case PDS_OP_VAL_TEST:
			s.p0 = s1_read(&s, FIELD_GET(PDS_ALU_SRC1_MASK, i)) == 0;
			break;
		case PDS_OP_VAL_LOGIC: {
			uint32_t a = s1_read(&s, FIELD_GET(PDS_ALU_SRC1_MASK, i));
			uint32_t b = s2_read(&s, FIELD_GET(PDS_ALU_SRC2_MASK, i));

			u_write(&s, FIELD_GET(PDS_ALU_DST_MASK, i),
				(i & PDS_LOGIC_AND_FLAG) ? a & b : a | b);
			break;
		}
		case PDS_OP_VAL_BRA: {
			bool take = cond(e, &s, cc, conds, &ok);

			if (!ok)
				return -1;
			if (i & PDS_BRA_INV_FLAG)
				take = !take;
			if (take)
				pc = (unsigned int)start + FIELD_GET(PDS_BRA_TARGET_MASK, i);
			break;
		}
		default:
			sgxemu_fail(e, "PDS: unknown word 0x%08x at 0x%08x", i,
				    addr + 4 * (pc - 1));
			return -1;
		}
	}
	sgxemu_fail(e, "PDS: program at 0x%08x ran off its end", addr);
	return -1;
}
