// SPDX-License-Identifier: MIT
/* Copyright © 2026 Andrew Haines */

/*
 * The USSE2 subset the model runs: limm, the bitwise class, test,
 * imae and ima16, ld/st, br and lapc, nop [end], wdf, ldr/str, emit,
 * fa440700, the suspend word and the SLC wait. Encodings are mesa/src/sgx/isa/sgx2.xml's; what each does is
 * docs/porting/cores/usse2-isa.md's "Settled on the hardware" where the
 * hardware ran it, and marked "model:" where it is our reading.
 *
 * sgxemu_usse2_format() prints the forms in sgx2-disasm's words, so the
 * decoder can be checked against it over a whole program (make check-dis).
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sgxemu_int.h"
#include "usse1.h"
#include "usse2_jit.h"

/* fields: bit n of the 64-bit word, the low word being bits 0-31 */
#define F(w, lo, hi)		((uint32_t)(((w) >> (lo)) & ((1ull << ((hi) - (lo) + 1)) - 1)))
#define B(w, pos)		((uint32_t)(((w) >> (pos)) & 1))
#define BIT64(pos)		(1ull << (pos))

#define USSE_INSN_BYTES		8
#define USSE_WORD_HIGH_SHIFT	32
#define USSE_CLASS_LO		59
#define USSE_CLASS_HI		63
#define   USSE_CLASS_VAL_TEST		0x09
#define   USSE_CLASS_VAL_ANDOR		0x0a
#define   USSE_CLASS_VAL_XOR		0x0b
#define   USSE_CLASS_VAL_SHL		0x0c
#define   USSE_CLASS_VAL_SHR		0x0d
#define   USSE_CLASS_VAL_TESTMASK	0x0f
#define   USSE_CLASS_VAL_IMA16		0x14
#define   USSE_CLASS_VAL_IMAE		0x15
#define   USSE_CLASS_VAL_IMA32		0x1a
#define   USSE_CLASS_VAL_LD		0x1d
#define   USSE_CLASS_VAL_ST		0x1e
#define   USSE_CLASS_VAL_SPECIAL	0x1f
#define   USSE_CLASS_VAL_RLP		0x0e
#define   USSE_CLASS_VAL_IMA8		0x13
#define   USSE_CLASS_VAL_ADIF		0x16
/* the special class's groups (h20-22) and their ops */
#define USSE_SPECIAL_GROUP_LO		52
#define USSE_SPECIAL_GROUP_HI		54
#define   USSE_SPECIAL_GROUP_VAL_FLOW	0
#define USSE_OTHER_LO			52
#define USSE_OTHER_HI			53
#define   USSE_OTHER_VAL		2
/*
 * The MOE-control group (h20-22 = 1, sgx2.xml smlsi): op h24-26; smlsi (op 2) a byte per
 * operand, dst b24-31, src0 b16-23, src1 b8-15, src2 b0-7, each a signed increment unless
 * its swizzle flag (h3 dst ... h0 src2) is set; lim0-2 h12-15, h8-11, h4-7; nosched h18.
 */
#define   USSE_SPECIAL_GROUP_VAL_MOE	1
#define USSE_MOE_OP_LO			56
#define USSE_MOE_OP_HI			58
#define   USSE_MOE_OP_VAL_SMLSI		2
#define USSE_SMLSI_BYTE_BITS		8
#define USSE_SMLSI_SWIZZLE_LO		32
#define USSE_SMLSI_SWIZZLE_HI		35
#define USSE_SMLSI_LIMITS_LO		36
#define USSE_SMLSI_LIMITS_HI		47
#define USSE_SMLSI_ZERO_LO		48
#define USSE_SMLSI_ZERO_HI		49
#define USSE_SMLSI_NOSCHED_POS		50
#define USSE_SMLSI_B51_POS		51
#define USSE_SMLSI_B55_POS		55
/*
 * The MOE group's other ops, the SGX545's layouts (sgx2.xml smoa, #moe12; hardware, A31 2026-12-27,
 * usse2-isa.md "The MOE group's other ops"): smr (op 1), smbo (op 3) and imo (op 4) carry four
 * 12-bit values, v0 h4-15, v1 l24-31 + h0-3, v2 l12-23, v3 l0-11; smoa (op 0) four signed
 * 10-bit ones, v3 l0-9, v2 l10-19, v1 l20-29, v0 l30-31 + h0-7, and four 2-bit modes h8-15.
 * v0..v3 offset the dst, src0, src1 and src2 operands (SGXEMU_MOE_*): around a [moe] store of
 * r4 and a [moe] load into r4, smoa v3 = 2 and smbo v3 = 2 made the store's data r6, smbo
 * v0 = 2 the load's destination r6; imo adds to the offsets (imo #0 does not undo them) and
 * after imo v0 = 2 a limm's destination moved too. smr changed nothing seen. Not run: smoa's
 * v0..v2 and modes, v1 and v2 on a register operand, negative values, the offsets on any
 * other instruction or on a repeat (the model stops the task there).
 */
#define   USSE_MOE_OP_VAL_SMOA		0
#define   USSE_MOE_OP_VAL_SMR		1
#define   USSE_MOE_OP_VAL_SMBO		3
#define   USSE_MOE_OP_VAL_IMO		4
#define USSE_MOE12_V3_LO		0
#define USSE_MOE12_V3_HI		11
#define USSE_MOE12_V2_LO		12
#define USSE_MOE12_V2_HI		23
#define USSE_MOE12_V1LO_LO		24
#define USSE_MOE12_V1LO_HI		31
#define USSE_MOE12_V1HI_LO		32
#define USSE_MOE12_V1HI_HI		35
#define USSE_MOE12_V1LO_BITS		8
#define USSE_MOE12_V0_LO		36
#define USSE_MOE12_V0_HI		47
#define USSE_MOE12_BITS			12
#define USSE_SMOA_V3_LO			0
#define USSE_SMOA_V3_HI			9
#define USSE_SMOA_V2_LO			10
#define USSE_SMOA_V2_HI			19
#define USSE_SMOA_V1_LO			20
#define USSE_SMOA_V1_HI			29
#define USSE_SMOA_V0_LO			30
#define USSE_SMOA_V0_HI			39
#define USSE_SMOA_BITS			10
#define USSE_SMOA_MODES_LO		40
#define USSE_SMOA_MODES_HI		47
/* the visibility group (h20-22 = 3): op 1 atst8, op 3 depthf (below) */
#define   USSE_SPECIAL_GROUP_VAL_VIS	3
/*
 * group 5 (h20-22 = 5): ops 0-7 all stopped the task before any store, with no fault
 * (hardware, A31 2026-12-27, usse2-isa.md "The special class and the class map")
 */
#define   USSE_SPECIAL_GROUP_VAL_STOP	5
#define USSE_FLOW_OP_LO			38
#define USSE_FLOW_OP_HI			40
#define   USSE_FLOW_OP_VAL_BA		0
#define   USSE_FLOW_OP_VAL_BR		1
#define   USSE_FLOW_OP_VAL_LAPC		2
/* setl and savl (hardware, sgx544-a31.md "setl and savl"): the link register as an
 * instruction index from the code base; setl's source l7-13, savl's destination l21-27 */
#define   USSE_FLOW_OP_VAL_SETL		3
#define   USSE_FLOW_OP_VAL_SAVL		4
#define USSE_LINK_SRC_LO		7
#define USSE_LINK_SRC_HI		13
#define USSE_LINK_DST_LO		21
#define USSE_LINK_DST_HI		27
#define   USSE_FLOW_OP_VAL_NOP		5
#define USSE_OTHER_OP_LO		56
#define USSE_OTHER_OP_HI		58
#define   USSE_OTHER_OP_VAL_WDF		1
#define   USSE_OTHER_OP_VAL_EMIT	3
#define   USSE_OTHER_OP_VAL_LIMM	4
#define   USSE_OTHER_OP_VAL_LOCK	5
#define   USSE_OTHER_OP_VAL_CREG	6
/*
 * lock #n / release #n (sgx2.xml lock and release; hardware, A31 2026-12-27, usse2-isa.md
 * "lock and release"): the other group's op 5 with l0 clear (lock) or set (release), n in
 * l4-6 and h0 (drc=1, behaving the same) the only other bits. Eight locks shared by every
 * task of the GPU (SGXEMU_LOCKS): lock #n waits while n is held, by another task or by the
 * same one (it is not recursive), then takes it; release #n frees it, a free lock's release
 * goes on. A held lock outlives its task and the soft reset; only a release or the power-up
 * frees it, not the CPU's SLC command 0x4d2c. The four instances of a pixel task share it:
 * 4096 pixels adding 1 under lock #0 added 1024 (A31, S4 and Fire). Round 4's reading of
 * this word, a wait for 0x4d2c after a store, came from a lock its earlier case left held.
 */
#define USSE_LOCK_RAW			0xfd20000000000000ull
#define USSE_LOCK_RELEASE_POS		0	/* l0 */
#define USSE_LOCK_N_LO			4	/* l4-6 */
#define USSE_LOCK_N_HI			6
#define USSE_LOCK_DRC_POS		32	/* h0 */
#define USSE_LOCK_FIELDS_MASK		(BIT64(USSE_LOCK_RELEASE_POS) | \
					 (uint64_t)GENMASK(USSE_LOCK_N_HI, USSE_LOCK_N_LO) | \
					 BIT64(USSE_LOCK_DRC_POS))
/*
 * flow op 0 with h9 and h19, the SGX545's op0x98 (00000000 f8080200): it stops the task,
 * no later store landing and no fault (hardware, A31 2026-12-27, usse2-isa.md "What did not
 * show"); only that word was run
 */
#define USSE_WORD_OP98_RAW		0xf808020000000000ull
#define USSE_CREG_KIND_LO		32
#define USSE_CREG_KIND_HI		51
/*
 * h0-19; the src2 slot's ext bit is h16 (0x10000), str's h19. Kind 0 is the ldr whose src2
 * slot is a register (hardware, sgx544-a31.md "ldr with a register index"), 0x80000 the str
 * whose src2 slot is (sgx544-a31.md "The core register store's forms"). h0 is the data
 * return counter (DRC) of the load, and of idf; h17 with l30-31 = 2 makes str's data
 * l7-13 an immediate.
 */
#define   USSE_CREG_KIND_VAL_LDR_REG	0x0
#define   USSE_CREG_KIND_VAL_LDR	0x10000
#define   USSE_CREG_KIND_VAL_STR	0x90000
#define   USSE_CREG_KIND_VAL_STR_REG	0x80000
#define USSE_CREG_DRC_POS		32	/* h0 */
/*
 * h9-11: str's predicate, pred2 in h9-10 (1 p0 stored with p0 set and skipped with it
 * clear, 5 skipped with p0 clear; h11 not settled); ldr ran whatever the field and p0
 * held (hardware, round 4)
 */
#define USSE_CREG_PRED_LO		41
#define USSE_CREG_PRED_HI		42
#define USSE_CREG_PRED_H11_POS		43
#define   USSE_CREG_KIND_PRED_MASK	GENMASK(USSE_CREG_PRED_H11_POS - USSE_CREG_KIND_LO, \
						USSE_CREG_PRED_LO - USSE_CREG_KIND_LO)
#define USSE_CREG_DATA_IMM_POS		49	/* h17 */
#define   USSE_CREG_KIND_DRC_FLAG	BIT(USSE_CREG_DRC_POS - USSE_CREG_KIND_LO)
#define   USSE_CREG_KIND_DATA_IMM_FLAG	BIT(USSE_CREG_DATA_IMM_POS - USSE_CREG_KIND_LO)
#define USSE_CREG_DATA_LO		7
#define USSE_CREG_DATA_HI		13
#define USSE_CREG_DATA_BANK_LO		30
#define USSE_CREG_DATA_BANK_HI		31
#define   USSE_CREG_DATA_BANK_VAL_R	0
#define   USSE_CREG_DATA_BANK_VAL_IMM	2
#define USSE_CREG_BANK_LO		28	/* the src2 slot's bank; 2 with h16 an immediate */
#define USSE_CREG_BANK_HI		29
#define   USSE_CREG_BANK_VAL_IMM	2
#define USSE_CREG_L30_LO		30
#define USSE_CREG_L30_HI		31
#define USSE_CREG_DST_LO		21
#define USSE_CREG_DST_HI		27
#define USSE_CREG_ZERO_LO		7	/* clear in the register-index form */
#define USSE_CREG_ZERO_HI		20
/*
 * A load's h1: USSE1's cache-control bit. Hardware (sgx544-a31.md "The load's h1"): the
 * load returns what the plain one does and does not go past the SLC, about six times
 * slower in a polling loop; the model runs it as the plain load. A store's h1 changed nothing
 * seen (hardware, sgx544-a31.md "A store with h1"): the model runs it as the plain store.
 */
#define USSE_LD_CACHE_POS		33
/*
 * h8 and h9 of a dword absolute ld or st write the base register back (hardware, round 4;
 * sgx2-asm's preinc and postinc). With moe: the address is base + 4 off (h8) or the base
 * (h9), and each iteration's base register gets 4 off. Without moe: the address is
 * base + 4 (off + 1 + i) (h8, as the plain form) or base + 4 (off + i) (h9), and the last
 * iteration's base register gets 4 times the count.
 */
#define USSE_LDST_PREINC_POS		40
#define USSE_LDST_POSTINC_POS		41
/* a dword absolute load's h0: its data return counter, DRC 1 (hardware, round 3) */
#define USSE_LD_DRC_POS			32
/* the whole words with no fields */
#define USSE_WORD_FA440700_RAW		0xfa44070000000000ull
#define USSE_WORD_IDF_PATH0_RAW		0xf820000000000000ull
#define USSE_IDF_DRC_POS		32	/* idf's h0: its DRC (hardware, a wdf on DRC 1 returned) */
/*
 * The special group's word with h22, op 2, h19 and h23 (hardware, round 4, sgx544-a31.md
 * "The suspend word"): the task starts again at its first instruction, at once and over
 * and over (a KICK2 task of a load and two stores ran about 50,000 times in 100 ms), its
 * temporaries kept; 0x0b10 does not count the runs, and a limited task is not stopped by
 * the ten operations. The register-write request round 3 read in sa44-46 was not served.
 */
#define USSE_WORD_SUSPEND_RAW		0xfac8000000000000ull
/* phas.i: h20-22 = 4 with h18 (end) set; h19 marks the last phase (sgx2.xml #phas-i) */
#define USSE_PHAS_GROUP_LO		52
#define USSE_PHAS_GROUP_HI		54
#define   USSE_PHAS_GROUP_VAL		4
#define USSE_PHAS_SUB_LO		56
#define USSE_PHAS_SUB_HI		58
#define   USSE_PHAS_SUB_VAL		2
#define USSE_PHAS_LAST_POS		51
#define USSE_PHAS_TARGET_LO		0	/* the next phase's word, 8-byte units from the code base */
#define USSE_PHAS_TARGET_HI		17
#define USSE_PHAS_ZERO_LO		18
#define USSE_PHAS_ZERO_HI		31
#define USSE_PHAS_TEMPS4_LO		32
#define USSE_PHAS_TEMPS4_HI		39
#define USSE_PHAS_WAIT_LO		40
#define USSE_PHAS_WAIT_HI		41	/* phas.i (h19 clear): waits 0-3 */
#define USSE_PHAS_WAIT_HI_END		42	/* phas.i.end */
#define USSE_PHAS_ZERO2_LO		43
#define USSE_PHAS_ZERO2_HI		49
#define USSE_PHAS_B55_POS		55
/* atst8 (sgx2.xml atst8): h20-22 = 3, sub 1; the discard's kill */
#define USSE_ATST8_GROUP_VAL		3
#define USSE_ATST8_SUB_VAL		1
#define USSE_ATST8_SA1_LO		0
#define USSE_ATST8_SA1_HI		6
#define USSE_ATST8_SA0_LO		7
#define USSE_ATST8_SA0_HI		13
#define USSE_ATST8_COLOR_LO		14	/* a pa register */
#define USSE_ATST8_COLOR_HI		20
#define USSE_ATST8_DST_LO		21
#define USSE_ATST8_DST_HI		27
#define USSE_ATST8_SA_BANKS_LO		28
#define USSE_ATST8_SA_BANKS_HI		31
#define   USSE_ATST8_SA_BANKS_VAL	0xf	/* both sa */
#define USSE_ATST8_DST_BANK_LO		32
#define USSE_ATST8_DST_BANK_HI		33
#define USSE_ATST8_COLOR_PA_POS	34
#define USSE_ATST8_ZERO_LO		35
#define USSE_ATST8_ZERO_HI		40
#define USSE_ATST8_PRED_LO		41
#define USSE_ATST8_PRED_HI		42
/*
 * depthf (sgx2.xml depthf; hardware, A31 rev 1.1.5, 2026-12-27, sgx544-a31.md "Several color
 * targets on the A31", D1): group 3 op 3, the SGX545 form. src0 the pa register holding the
 * depth (atst8's color field, l14-20 with h2), the kill test's sa words in src1/src2 (atst8's),
 * PRED2 in h9-10, h18 ending phase 0, no destination (l21-27 and h0-1 clear). In atst8's place
 * under ISP pass type 5 or 4 the pixel's depth is src0's float; under pass type 0 none is written.
 */
#define USSE_DEPTHF_SUB_VAL		3
#define USSE_DEPTHF_DST_LO		USSE_ATST8_DST_LO
#define USSE_DEPTHF_DST_HI		USSE_ATST8_DST_HI
#define USSE_DEPTHF_DST_BANK_LO		USSE_ATST8_DST_BANK_LO
#define USSE_DEPTHF_DST_BANK_HI		USSE_ATST8_DST_BANK_HI
#define USSE_DEPTHF_DEPTH_LO		USSE_ATST8_COLOR_LO	/* a pa register */
#define USSE_DEPTHF_DEPTH_HI		USSE_ATST8_COLOR_HI
#define USSE_DEPTHF_DEPTH_PA_POS	USSE_ATST8_COLOR_PA_POS
/*
 * A depthf whose predicate is false kills the pixel as atst8's does: neither depth nor color
 * is written (hardware, A31 2026-12-27, a discard's rows under pass type 5: they kept the
 * clear's depth and color). With no predicate it kills nothing.
 */
#define USSE_END_POS			50
#define USSE_NOSCHED_SHIFT		43	/* h11 in #flow (nop [nosched]) */
#define USSE_WDF_DRC_POS		32	/* wdf's DRC, h0 */
#define USSE_WDF_TEXF32_POS		51	/* wdf's texf32, h19 */
#define USSE_SYNCS_POS			55	/* h23 in #flow */
#define USSE_NOP_F2_26_POS		0	/* l0: nop's f2_26 */
#define USSE_NOP_F3_5_POS		1	/* l1: nop's f3_5 */
#define USSE_SKIPINV_POS		55
#define USSE_PAIR_REGS			2
#define USSE_G16_NUM			80	/* special register g16, c/g bank 0x50 */
/* g16, g17, g21 and g22 in an EDM task (hardware, sgx544-a31.md "The special registers in an
 * EDM task"): g21 0x1f in an event task, 0x1e in an emitted one; the others 0 */
#define USSE_G17_NUM			81
#define USSE_G21_NUM			85
/*
 * g45 and g17 in a pixel or vertex task: a spilling program's region key, 4 x g45 + g17
 * (hardware, sgx2-spilling.md "Fifth round": g17 0-3 in a quad, g40 = 4 x g17). The model
 * runs one task (or one quad) at a time and gives both 0, one region [model]
 */
#define USSE_G45_NUM			(USSE_G16_NUM + 29)
#define USSE_SPILL_KEY_RAW		0
#define USSE_G22_NUM			86
#define USSE_G21_EVENT_RAW		0x1f
#define USSE_G21_EMITTED_RAW		0x1e
/*
 * g21, g22 and g24 in a vertex task (hardware, A31 2026-12-29, sgx2-spilling.md "Vertex tasks'
 * slots"): g21 0x1d-0x1f (the task's slot, guess), g22 the instance's group of four in the
 * task (0-7: the `l` slot / 4), g24 8-0xb or 0x18-0x1b. The model's one task at a time takes
 * 0x1f, 0 and 8 [model]
 */
#define USSE_G24_NUM			88
#define USSE_G21_VERTEX_RAW		0x1f
#define USSE_G22_VERTEX_RAW		0
#define USSE_G24_VERTEX_RAW		0x8
#define USSE_G16_CCW_SHIFT		0
#define USSE_G16_CCW_FLAG		BIT(USSE_G16_CCW_SHIFT)	/* a field that counts pairs names r(2n) */
/* emit: lo bits 21-25 name the unit (sgx544_words.h SGX544_EMIT_LO_L_MASK) */
#define USSE_EMIT_L_LO			21
#define USSE_EMIT_L_HI			25
/*
 * emit.t2 (the PDS start), hardware round 3: its three fields count temporaries in pairs
 * (the control word in r(2 s0), the program's address >> 4 in r(2 s1), and a word in
 * r(2 s2) that reaches the program as in0 = its b0-23 and in2 = its b24-31); h7 makes the
 * program's DOUTD load the core's secondaries
 */
#define USSE_EMIT_PAIR_REGS		2
#define USSE_EMIT_SA_POS		39

/* operand banks, a 10-bit source = num | bank << 7 (sgx2.xml #src) */
enum usse_bank {
	BANK_R, BANK_O, BANK_PA, BANK_SA, BANK_IX, BANK_C, BANK_IMM, BANK_I,
	BANK_NONE,
	BANK_IDX,		/* the index registers, as a destination */
};
/* destination banks (sgx2.xml #dst) differ: 3 indexed, 4 sa, 6 the index registers */
#define USSE_DST_BANK_VAL_R		0
#define USSE_DST_BANK_VAL_O		1
#define USSE_DST_BANK_VAL_PA		2
#define USSE_DST_BANK_VAL_IX		3
#define USSE_DST_BANK_VAL_SA		4
#define USSE_DST_BANK_VAL_IDX		6
/*
 * An indexed operand (source bank 4, destination bank 3), hardware round 4: its number's
 * b5-6 pick the bank (3 sa, the one tried; model: 0 r, 1 o, 2 pa as testmask's) and b0-4
 * are an offset 0-31 added to the second index register's value. Destination bank 6
 * number 1 writes that register, number 0 the first, which no indexed read was seen to use.
 */
#define USSE_IX_OFF_MASK		GENMASK(4, 0)
#define USSE_IX_BANK_MASK		GENMASK(6, 5)
#define   USSE_IX_BANK_VAL_R		0
#define   USSE_IX_BANK_VAL_O		1
#define   USSE_IX_BANK_VAL_PA		2
#define   USSE_IX_BANK_VAL_SA		3
#define USSE_IX_READ_REG		1
/* src0 (9 bits: num | bank << 7): 0 r, 1 pa, 2 o, 3 sa */
#define USSE_SRC0_BANK_VAL_R		0
#define USSE_SRC0_BANK_VAL_PA		1
#define USSE_SRC0_BANK_VAL_O		2
#define USSE_SRC0_BANK_VAL_SA		3
/* the integer classes (sgx2.xml #int): skipinv h23, nosched h22, end h18 */
#define USSE_INT_SKIPINV_POS		55
#define USSE_INT_NOSCHED_POS		54
/* ima32 (sgx2.xml ima32): src0's extension h15, hi h4-6, S2NEG h7, negp h8, sgn h9,
 * cin h10-11; src1 is its low 16 bits (hardware, usse2-isa.md), or with h20 its high 16
 * bits and the product shifted up 16 (hardware, round 4: the plain form and the h20 form
 * added give the 32 x 32 product's low word) */
#define USSE_IMA32_S0E_POS		47
#define USSE_IMA32_B35_POS		35
#define USSE_IMA32_HI_LO		36
#define USSE_IMA32_HI_HI		38
#define USSE_IMA32_S2NEG_POS		39
#define USSE_IMA32_NEGP_POS		40
#define USSE_IMA32_SGN_POS		41
#define USSE_IMA32_CIN_LO		42
#define USSE_IMA32_CIN_HI		43
#define USSE_IMA32_RPT_LO		44
#define USSE_IMA32_RPT_HI		46
#define USSE_IMA32_SRC1_HI_POS		52
#define USSE_IMA32_B53_POS		53
#define USSE_IMA32_HALF_SHIFT		16
#define USSE_IMA32_B56_POS		56
#define USSE_BITWISE_IMM_BANK_RAW	2	/* S2B == 2 with S2E: the 16-bit immediate */
/*
 * The byte classes (sgx2.xml ima8, adif, adifsum, rlp; hardware, A31 2026-12-27 and the
 * pixel path on the A31, S4 and Fire, usse2-isa.md "The byte classes"), only the forms run:
 * ima8 (0x13) per byte src0 + src1 * src2 with the default selects (h3-15 clear; a byte
 * overflowing was not run); adif (0x16, h20-21 = 0) per byte |src1 - src2|; adifsum (h6 set)
 * the four bytes' |src1 - src2| summed plus src0's low 16 bits; rlp (0x0e) src1 << 1 with pN
 * (l14-15) in bit 0, repeated over the next registers as the bitwise classes repeat (only a
 * clear predicate was run)
 */
#define USSE_BYTEOPS_IMA8_ZERO_LO	35
#define USSE_BYTEOPS_IMA8_ZERO_HI	47
#define USSE_BYTEOPS_ADIFSUM_POS	38	/* h6 */
#define USSE_ADIFSUM_SRC0_MASK		GENMASK(15, 0)
#define USSE_RLP_PN_LO			14
#define USSE_RLP_PN_HI			15

/* the test ALU ops the model runs (sgx2.xml #test-alu) */
#define TEST_ALU_VAL_FADD		0
#define TEST_ALU_VAL_ISUB16		23
#define TEST_ALU_VAL_ISUBU16		26
#define TEST_ALU_VAL_IADD32		28
#define TEST_ALU_VAL_AND		48
#define TEST_ALU_VAL_OR			49
#define TEST_ALU_VAL_XOR		50
#define TEST_ALU_VAL_SHL		51
#define TEST_ALU_VAL_SHR		52
#define TEST_ALU_VAL_FSUB		14
#define USSE_TEST_H12_15_LO		44
#define USSE_TEST_H12_15_HI		47
/* the conditions (sgx2.xml #test-cond: sign | zero << 2 | and << 4) */
#define TEST_COND_VAL_LE		5
#define TEST_COND_VAL_GE		6
#define TEST_COND_VAL_NEG		17
#define TEST_COND_VAL_POS		18
#define TEST_COND_VAL_EQ		20
#define TEST_COND_VAL_NE		24
#define TEST_COND_VAL_LT		25
#define TEST_COND_VAL_GT		26
#define TEST_COND_TERM_MASK		GENMASK(1, 0)
#define TEST_COND_ZERO_SHIFT		2
#define TEST_COND_AND_SHIFT		4
/* a term: 0 the combination's identity, 1 negative / zero, 2 not */
#define TEST_TERM_VAL_NONE		0
#define TEST_TERM_VAL_SET		1
#define TEST_TERM_VAL_CLEAR		2
/* testmask (sgx2.xml testmask extends #test): fields on lo and hi */
#define USSE_TM_S2N_MASK		GENMASK(6, 0)	/* l0-6 */
#define USSE_TM_S1N_MASK		GENMASK(13, 7)	/* l7-13 */
#define USSE_TM_ALU_MASK		GENMASK(19, 14)	/* l14-19 */
#define USSE_TM_DW_SHIFT		20		/* l20 */
#define USSE_TM_DW_FLAG			BIT(USSE_TM_DW_SHIFT)
#define USSE_TM_DN_MASK			GENMASK(27, 21)	/* l21-27 */
#define USSE_TM_S2B_MASK		GENMASK(29, 28)	/* l28-29 */
#define USSE_TM_S1B_MASK		GENMASK(31, 30)	/* l30-31 */
#define USSE_TM_DB_MASK			GENMASK(1, 0)	/* h0-1 */
#define USSE_TM_H2_3_MASK		GENMASK(3, 2)	/* h2-3 = 00 */
#define USSE_TM_TTYPE_MASK		GENMASK(5, 4)	/* h4-5 */
#define USSE_TM_H6_SHIFT		6		/* h6 = 0 */
#define USSE_TM_H6_FLAG			BIT(USSE_TM_H6_SHIFT)
#define USSE_TM_COMB_SHIFT		7		/* h7 */
#define USSE_TM_COMB_FLAG		BIT(USSE_TM_COMB_SHIFT)
#define USSE_TM_ZERO_MASK		GENMASK(9, 8)	/* h8-9 */
#define USSE_TM_SIGN_MASK		GENMASK(11, 10)	/* h10-11 */
#define USSE_TM_H12_15_MASK		GENMASK(15, 12)	/* h12-15 */
#define USSE_TM_S2E_SHIFT		16		/* h16 */
#define USSE_TM_S2E_FLAG		BIT(USSE_TM_S2E_SHIFT)
#define USSE_TM_S1E_SHIFT		17		/* h17 */
#define USSE_TM_S1E_FLAG		BIT(USSE_TM_S1E_SHIFT)
#define USSE_TM_FMT_SHIFT		18		/* h18 */
#define USSE_TM_FMT_FLAG		BIT(USSE_TM_FMT_SHIFT)
#define USSE_TM_DE_SHIFT		19		/* h19 */
#define USSE_TM_DE_FLAG			BIT(USSE_TM_DE_SHIFT)
#define USSE_TM_SYNCS_SHIFT		20		/* h20 */
#define USSE_TM_SYNCS_FLAG		BIT(USSE_TM_SYNCS_SHIFT)
#define USSE_TM_F2_0_SHIFT		21		/* h21 */
#define USSE_TM_F2_0_FLAG		BIT(USSE_TM_F2_0_SHIFT)
#define USSE_TM_NOSCHED_SHIFT		22		/* h22 */
#define USSE_TM_NOSCHED_FLAG		BIT(USSE_TM_NOSCHED_SHIFT)
#define USSE_TM_SKIPINV_SHIFT		23		/* h23 */
#define USSE_TM_SKIPINV_FLAG		BIT(USSE_TM_SKIPINV_SHIFT)
#define USSE_TM_PRED_MASK		GENMASK(26, 24)	/* h24-26 */
#define USSE_TM_NODST_DEFAULT		0x280
/* operand layout (10-bit raw value) */
#define USSE_TM_OPND_NUM_MASK		GENMASK(6, 0)
#define USSE_TM_OPND_FMT_SHIFT		6		/* bit 6 under fmt */
#define USSE_TM_OPND_FMT_FLAG		BIT(USSE_TM_OPND_FMT_SHIFT)
#define USSE_TM_OPND_NUM6_MASK		GENMASK(5, 0)
#define USSE_TM_OPND_BANK_SHIFT		7
#define USSE_TM_OPND_BANK_MASK		GENMASK(8, 7)
#define USSE_TM_OPND_EXT_SHIFT		9
#define USSE_TM_OPND_EXT_FLAG		BIT(USSE_TM_OPND_EXT_SHIFT)
#define USSE_TM_DST_BANK_MASK		GENMASK(9, 7)
#define USSE_TM_DST_DE_BANK_VAL		4
#define USSE_TM_F16_HALF_FLAG		BIT(0)
#define USSE_TM_F16_REG_SHIFT		1
#define USSE_TM_F16_REG_MASK		GENMASK(5, 1)
#define USSE_TM_IX_PLAIN_OFF_MASK	GENMASK(3, 0)
#define USSE_TM_IX_PLAIN_K_SHIFT	4
#define USSE_TM_IX_PLAIN_K_FLAG		BIT(USSE_TM_IX_PLAIN_K_SHIFT)
#define USSE_TM_IX_PLAIN_IB_SHIFT	5
#define USSE_TM_IX_PLAIN_IB_MASK	GENMASK(6, 5)
#define USSE_TM_IX_FMT_OFF_MASK		GENMASK(2, 0)
#define USSE_TM_IX_FMT_K_SHIFT		3
#define USSE_TM_IX_FMT_K_FLAG		BIT(USSE_TM_IX_FMT_K_SHIFT)
#define USSE_TM_IX_FMT_IB_SHIFT		4
#define USSE_TM_IX_FMT_IB_MASK		GENMASK(5, 4)
#define USSE_TM_ALU_GROUP_SHIFT		4
#define USSE_TM_ALU_GROUP_MASK		GENMASK(5, 4)
#define USSE_TM_ALU_GROUP_VAL_FIXED	2
#define USSE_TM_ALU_FLOAT_MAX		16
#define USSE_TM_C_G_OFFSET		0x40
#define USSE_TM_TYPE_VAL_BYTE		0
#define USSE_TM_TYPE_VAL_WORD		1
#define USSE_TM_TYPE_VAL_DWORD		2
#define USSE_TM_TYPE_VAL_TM3		3
#define USSE_TM_TRUE_BYTE_RAW		0x000000ffu
#define USSE_TM_TRUE_WORD_RAW		0x0000ffffu
#define USSE_TM_TRUE_DWORD_RAW		0xffffffffu
#define USSE_TM_TRUE_ONE_RAW		0x3f800000u	/* hardware: dword, h12_15=8 */
#define USSE_TM_H12_15_ONE_VAL		8
#define USSE_TM_F32_SIGN_SHIFT		31
#define USSE_TM_F32_SIGN_FLAG		BIT(USSE_TM_F32_SIGN_SHIFT)
#define USSE_TM_F32_EXP_MASK		GENMASK(30, 23)
#define USSE_TM_F32_EXP_VAL_ZERO	0
#define IMAE_T2_VAL_S16			1
#define IMAE_T2_VAL_U32			2
#define LD_SIZE_VAL_D			0
/*
 * ld/st's sizes b and w (h4-5 = 2, 1), the SGX545's (hardware, A31 2026-12-27, usse2-isa.md
 * "byte and halfword ld and st"): a load reads one byte or halfword, zero-extended; a store
 * writes only that byte or half of the word. With [moe] an immediate offset k counts units of
 * the size from the base, without it one unit further. Not run: a register offset, a
 * repeat, pre- and post-increment (the model stops the task there).
 */
#define LD_SIZE_VAL_W			1
#define LD_SIZE_VAL_B			2
/*
 * ld's size q (h4-5 = 3, hardware, A31 2026-12-27, usse2-isa.md "A load of two dwords"): a load
 * of two dwords into d and d + 1. Its immediate offset counts bytes: with [moe] base + n, without
 * it base + 8 + n. Not run: a store of that size, a register offset, a repeat, pre- and
 * post-increment, an MOE offset (the model stops the task there).
 */
#define LD_SIZE_VAL_Q			3
#define LD_QWORD_BYTES			8
#define LD_QWORD_NO_MOE_BYTES		8	/* without [moe]: eight bytes further */
#define LD_DWORD_BYTES			4
#define LD_HALF_BYTES			2
#define LD_BYTE_BYTES			1
#define LD_SUBWORD_NO_MOE_UNITS		1	/* without [moe]: one unit further */
#define USSE_BYTE_BITS			8
#define USSE_BYTE_MASK			0xffu
#define USSE_BYTES_PER_DWORD		4
#define LD_AM_VAL_A			0
/*
 * h10-11 = 1, `l` (local): a spill word's form on the SGX544 (hardware, sgx2-spilling.md
 * rounds 6 and 7): the offset operand is a register holding S << 16 | a byte offset, and
 * the instance's slot within its 64-slot region is slot x S further on; the region is the
 * base the program made from g45 and g17. With S 0 every instance shares the address
 * (round 7's L0). Modeled: the dword form with a register offset and no repeat; the
 * slot is the pixel's place in its quad (a vertex or event task, run alone, slot 0),
 * which keeps the quad's four apart: the hardware's slot numbering is its own [model]
 */
#define LD_AM_VAL_L			1
#define LD_LOCAL_SLOT_SHIFT		16
#define LD_LOCAL_BYTE_MASK		0xffffu
#define EMIT_TGT_VAL_T0			0
#define EMIT_TGT_VAL_T1			1	/* the TA: a state block or a vertex's outputs */
#define EMIT_TGT_VAL_T2			2
#define EMIT_PDS_ADDR_SHIFT		4
/*
 * emit's control word: b23 up the emitted program's data rows of 16 bytes, its code after
 * them (hardware: 0 to 4 rows seen; sgx544-a31.md "The emit's control word")
 */
#define EMIT_CTRL_DATA_ROWS_MASK	GENMASK(31, 23)
#define EMIT_PDS_ROW_WORDS		4
#define USSE_BR_TARGET_BITS		20
#define USSE_SIGN16_SHIFT		15
#define USSE_SIGN32_SHIFT		31
#define USSE_LO16_MASK			GENMASK(15, 0)
#define USSE_HI16_MASK			GENMASK(31, 16)
#define USSE_SHIFT_MAX			32
#define USSE_TEMPS			128
#define USSE_OUTPUTS			SGXEMU_USSE_OUTPUTS
#define USSE_PREDS			4
#define USSE_TEXT_BYTES			96

enum kind {
	K_UNKNOWN, K_LIMM, K_BITWISE, K_TEST, K_TESTMASK, K_IMAE, K_IMA16, K_IMA32, K_LD, K_ST,
	K_BR, K_BA, K_LAPC, K_NOP, K_WDF, K_IDF, K_LDR, K_STR, K_EMIT, K_FA44, K_PHAS_END,
	K_PHAS, K_SMLSI, K_SETL, K_SAVL, K_SUSPEND, K_LOCK, K_SMOA, K_SMR, K_SMBO, K_IMO,
	K_STOP, K_VIS_NOP, K_IMA8, K_ADIF, K_ADIFSUM, K_RLP, K_ATST8, K_DEPTHF,
};
#define K_KINDS				(K_DEPTHF + 1)	/* K_DEPTHF stays last */

enum bw_op { BW_AND, BW_OR, BW_XOR, BW_SHL, BW_ROL, BW_SHR, BW_ASR, BW_NONE };

struct opnd {
	enum usse_bank bank;
	uint32_t num;
};

struct insn {
	enum kind k;
	unsigned int pred;		/* pred3 numbering */
	enum bw_op bw;
	struct opnd d, s0, s1, s2;
	uint32_t imm;
	int32_t target;
	unsigned int alu, cond, pdst, rpt, t2, rot, eimm, tgt;
	bool has_dst, inv, sgn, s2neg, moe, link, end, f12, f13;
	bool ldr_reg;			/* ldr: the index is s2's value, not imm */
	bool ldcache;			/* ld: h1 (USSE_LD_CACHE_POS), sgx2-asm's f2_2 */
	bool preinc, postinc;		/* ld/st: h8, h9 (USSE_LDST_PREINC_POS) */
	bool local;			/* ld/st: the `l` mode (LD_AM_VAL_L) */
	int8_t moe_inc[SGXEMU_MOE_OPERANDS];	/* smlsi: dst, src0, src1, src2 */
	bool moe_unmodeled;		/* smlsi: a swizzle or a limit */
	bool skipinv, nosched, syncs, f2_26, f3_5, texf32;
	unsigned int drc;
	unsigned int emit_l;		/* emit: lo bits 21-25, the unit and its form */
	unsigned int size;		/* ld/st: the bytes it moves (LD_*_BYTES) */
	bool release;			/* lock: release #n (imm is n) */
	bool moe_bad;			/* smoa/smbo/imo: a value or mode the model doesn't run */
	int16_t moe_val[SGXEMU_MOE_OPERANDS];	/* smoa, smbo, imo: v0..v3 */
	const char *stop_why;		/* K_STOP: what the hardware did */
	/* testmask: the raw 10-bit operands and its extra fields */
	uint32_t tm_d, tm_s1, tm_s2;
	unsigned int ttype, h12_15;
	bool f2_0, fmt;
};

static struct opnd src10(uint32_t n, uint32_t b, uint32_t e)
{
	return (struct opnd){ (enum usse_bank)(b | e << 2), n };
}

static struct opnd dst10(uint32_t n, uint32_t b, uint32_t e)
{
	switch (b | e << 2) {
	case USSE_DST_BANK_VAL_R:
		return (struct opnd){ BANK_R, n };
	case USSE_DST_BANK_VAL_O:
		return (struct opnd){ BANK_O, n };
	case USSE_DST_BANK_VAL_PA:
		return (struct opnd){ BANK_PA, n };
	case USSE_DST_BANK_VAL_SA:
		return (struct opnd){ BANK_SA, n };
	case USSE_DST_BANK_VAL_IX:
		return (struct opnd){ BANK_IX, n };
	case USSE_DST_BANK_VAL_IDX:
		return (struct opnd){ BANK_IDX, n };
	}
	return (struct opnd){ BANK_NONE, n };
}

static struct opnd src0_9(uint32_t n, uint32_t b)
{
	static const enum usse_bank map[] = {
		[USSE_SRC0_BANK_VAL_R] = BANK_R, [USSE_SRC0_BANK_VAL_PA] = BANK_PA,
		[USSE_SRC0_BANK_VAL_O] = BANK_O, [USSE_SRC0_BANK_VAL_SA] = BANK_SA,
	};
	return (struct opnd){ map[b & 3], n };
}

/* pred2 (the integer classes: none, p0, p1, !p0) in pred3's numbering */
static unsigned int pred2(uint32_t p)
{
	static const unsigned int map[] = { 0, 1, 2, 5 };
	return map[p & 3];
}

/* [class - and/or][b35] */
static const enum bw_op bw_ops[4][2] = {
	{ BW_AND, BW_OR }, { BW_XOR, BW_NONE }, { BW_SHL, BW_ROL }, { BW_SHR, BW_ASR },
};
static const char *const bw_names[] = { "and", "or", "xor", "shl", "rol", "shr", "asr" };

static void decode_flow(uint64_t w, struct insn *in)
{
	switch (F(w, USSE_FLOW_OP_LO, USSE_FLOW_OP_HI)) {
	case USSE_FLOW_OP_VAL_BR:
	case USSE_FLOW_OP_VAL_BA:
		if (F(w, 20, 37) || F(w, 45, 51) || B(w, 42) || B(w, 44) || B(w, 55))
			return;
		in->k = F(w, USSE_FLOW_OP_LO, USSE_FLOW_OP_HI) == USSE_FLOW_OP_VAL_BR ? K_BR : K_BA;
		in->pred = F(w, 56, 58);
		in->link = B(w, 41);
		if (in->k == K_BA)
			in->target = (int32_t)F(w, 0, 19);
		else
			in->target = (int32_t)(F(w, 0, 19) << (32 - USSE_BR_TARGET_BITS)) >>
				     (32 - USSE_BR_TARGET_BITS);
		return;
	case USSE_FLOW_OP_VAL_LAPC:
		if (F(w, 0, 37) || F(w, 41, 42) || F(w, 45, 51))
			return;
		in->k = K_LAPC;
		in->pred = F(w, 56, 58);
		return;
	case USSE_FLOW_OP_VAL_SETL:
		if (F(w, 0, USSE_LINK_SRC_LO - 1) || F(w, USSE_LINK_SRC_HI + 1, 37) || F(w, 41, 55))
			return;
		in->k = K_SETL;
		in->pred = F(w, 56, 58);
		in->s1 = (struct opnd){ BANK_R, F(w, USSE_LINK_SRC_LO, USSE_LINK_SRC_HI) };
		return;
	case USSE_FLOW_OP_VAL_SAVL:
		if (F(w, 0, USSE_LINK_DST_LO - 1) || F(w, USSE_LINK_DST_HI + 1, 37) || F(w, 41, 55))
			return;
		in->k = K_SAVL;
		in->pred = F(w, 56, 58);
		in->d = (struct opnd){ BANK_R, F(w, USSE_LINK_DST_LO, USSE_LINK_DST_HI) };
		return;
	case USSE_FLOW_OP_VAL_NOP:
		if (F(w, 2, 37) || F(w, 41, 42) || F(w, 44, 49) || B(w, 51) || F(w, 56, 58))
			return;
		in->k = K_NOP;
		in->end = B(w, 50);
		in->nosched = B(w, USSE_NOSCHED_SHIFT);
		in->syncs = B(w, USSE_SYNCS_POS);
		in->f2_26 = B(w, USSE_NOP_F2_26_POS);
		in->f3_5 = B(w, USSE_NOP_F3_5_POS);
		return;
	}
}

static void decode_other(uint64_t w, struct insn *in)
{
	switch (F(w, USSE_OTHER_OP_LO, USSE_OTHER_OP_HI)) {
	case USSE_OTHER_OP_VAL_WDF:
		/* sgx2.xml wdf: DRC h0, nosched h11, texf32 h19; the model's reads have no fence */
		if (F(w, 0, 31) || F(w, 33, 42) || F(w, 44, 50) || F(w, 54, 55))
			return;
		in->k = K_WDF;
		in->drc = B(w, USSE_WDF_DRC_POS);
		in->nosched = B(w, USSE_NOSCHED_SHIFT);
		in->texf32 = B(w, USSE_WDF_TEXF32_POS);
		return;
	case USSE_OTHER_OP_VAL_LIMM:
		if (F(w, 28, 31) || F(w, 34, 35))
			return;
		in->k = K_LIMM;
		in->pred = F(w, 41, 43);
		in->end = B(w, USSE_END_POS);
		in->skipinv = B(w, USSE_SKIPINV_POS);
		in->d = dst10(F(w, 21, 27), F(w, 32, 33), B(w, 51));
		in->imm = F(w, 0, 20) | F(w, 36, 40) << 21 | F(w, 44, 49) << 26;
		return;
	case USSE_OTHER_OP_VAL_CREG: {
		uint32_t kind = F(w, USSE_CREG_KIND_LO, USSE_CREG_KIND_HI) &
				~(USSE_CREG_KIND_DRC_FLAG | USSE_CREG_KIND_PRED_MASK);
		bool data_imm = kind & USSE_CREG_KIND_DATA_IMM_FLAG;

		if (F(w, 54, 55))
			return;
		in->drc = B(w, USSE_CREG_DRC_POS);
		kind &= ~USSE_CREG_KIND_DATA_IMM_FLAG;
		/* str's data: r(l7-13), or with h17 and l30-31 = 2 the immediate l7-13 */
		if (kind == USSE_CREG_KIND_VAL_STR || kind == USSE_CREG_KIND_VAL_STR_REG) {
			if (F(w, USSE_CREG_DATA_BANK_LO, USSE_CREG_DATA_BANK_HI) !=
				    (data_imm ? USSE_CREG_DATA_BANK_VAL_IMM : USSE_CREG_DATA_BANK_VAL_R) || F(w, 21, 27))
				return;
			in->s1 = (struct opnd){ data_imm ? BANK_IMM : BANK_R,
						F(w, USSE_CREG_DATA_LO, USSE_CREG_DATA_HI) };
			if (kind == USSE_CREG_KIND_VAL_STR_REG) {
				/* the index is a register's value; l14-20 are not read (hardware) */
				in->s2 = src10(F(w, 0, 6), F(w, USSE_CREG_BANK_LO, USSE_CREG_BANK_HI), 0);
				if (in->s2.bank != BANK_R && in->s2.bank != BANK_PA)
					return;
				in->ldr_reg = true;
			} else {
				if (F(w, USSE_CREG_BANK_LO, USSE_CREG_BANK_HI) != USSE_CREG_BANK_VAL_IMM)
					return;
				in->imm = F(w, 0, 6) | F(w, 14, 20) << 7;
			}
			in->pred = pred2(F(w, USSE_CREG_PRED_LO, USSE_CREG_PRED_HI));
			in->k = K_STR;
			return;
		}
		if (data_imm || F(w, USSE_CREG_L30_LO, USSE_CREG_L30_HI))
			return;
		/* hardware: the destination is l21-27, one register each (sgx544-a31.md) */
		if (kind == USSE_CREG_KIND_VAL_LDR_REG &&
		    !F(w, USSE_CREG_ZERO_LO, USSE_CREG_ZERO_HI)) {
			/* the src2 slot a register: its value is the word index (hardware, r and pa) */
			in->s2 = src10(F(w, 0, 6), F(w, USSE_CREG_BANK_LO, USSE_CREG_BANK_HI), 0);
			if (in->s2.bank != BANK_R && in->s2.bank != BANK_PA)
				return;
			in->k = K_LDR;
			in->ldr_reg = true;
			in->d = (struct opnd){ BANK_R, F(w, USSE_CREG_DST_LO, USSE_CREG_DST_HI) };
			return;
		}
		if (F(w, USSE_CREG_BANK_LO, USSE_CREG_BANK_HI) != USSE_CREG_BANK_VAL_IMM)
			return;
		in->imm = F(w, 0, 6) | F(w, 14, 20) << 7;
		if (kind == USSE_CREG_KIND_VAL_LDR && !F(w, 7, 13)) {
			in->k = K_LDR;
			in->d = (struct opnd){ BANK_R, F(w, USSE_CREG_DST_LO, USSE_CREG_DST_HI) };
		}
		return;
	}
	case USSE_OTHER_OP_VAL_EMIT:
		if (F(w, 32, 33) || F(w, 41, 43))
			return;
		in->k = K_EMIT;
		in->emit_l = F(w, USSE_EMIT_L_LO, USSE_EMIT_L_HI);
		in->s0 = src0_9(F(w, 14, 20), B(w, 34) | B(w, 51) << 1);
		in->s1 = src10(F(w, 7, 13), F(w, 30, 31), B(w, 49));
		in->s2 = src10(F(w, 0, 6), F(w, 28, 29), B(w, 48));
		in->tgt = F(w, 46, 47);
		in->end = B(w, 50);
		in->f12 = B(w, 44);
		in->f13 = B(w, 45);
		in->eimm = F(w, 22, 27) | F(w, 35, 40) << 6 | F(w, 54, 55) << 12;
		return;
	}
}

/* a @bits-bit field's value as a signed one */
static int16_t sext(uint32_t v, unsigned int bits)
{
	return (int16_t)((int32_t)(v << (32 - bits)) >> (32 - bits));
}

/* smoa, smr, smbo, imo (USSE_MOE_OP_VAL_*): their values, and whether the model runs them */
static void decode_moe_offsets(uint64_t w, unsigned int op, struct insn *in)
{
	uint32_t v[SGXEMU_MOE_OPERANDS];

	in->nosched = B(w, USSE_SMLSI_NOSCHED_POS);
	if (op == USSE_MOE_OP_VAL_SMOA) {
		in->k = K_SMOA;
		in->moe_val[SGXEMU_MOE_DST] = sext(F(w, USSE_SMOA_V0_LO, USSE_SMOA_V0_HI), USSE_SMOA_BITS);
		in->moe_val[SGXEMU_MOE_SRC0] = sext(F(w, USSE_SMOA_V1_LO, USSE_SMOA_V1_HI), USSE_SMOA_BITS);
		in->moe_val[SGXEMU_MOE_SRC1] = sext(F(w, USSE_SMOA_V2_LO, USSE_SMOA_V2_HI), USSE_SMOA_BITS);
		in->moe_val[SGXEMU_MOE_SRC2] = sext(F(w, USSE_SMOA_V3_LO, USSE_SMOA_V3_HI), USSE_SMOA_BITS);
		/* only v3, and only a positive one, was run (USSE_MOE_OP_VAL_SMOA) */
		in->moe_bad = F(w, USSE_SMOA_MODES_LO, USSE_SMOA_MODES_HI) ||
			      in->moe_val[SGXEMU_MOE_DST] || in->moe_val[SGXEMU_MOE_SRC0] ||
			      in->moe_val[SGXEMU_MOE_SRC1] || in->moe_val[SGXEMU_MOE_SRC2] < 0;
		return;
	}
	v[SGXEMU_MOE_DST] = F(w, USSE_MOE12_V0_LO, USSE_MOE12_V0_HI);
	v[SGXEMU_MOE_SRC0] = F(w, USSE_MOE12_V1LO_LO, USSE_MOE12_V1LO_HI) |
			     F(w, USSE_MOE12_V1HI_LO, USSE_MOE12_V1HI_HI) << USSE_MOE12_V1LO_BITS;
	v[SGXEMU_MOE_SRC1] = F(w, USSE_MOE12_V2_LO, USSE_MOE12_V2_HI);
	v[SGXEMU_MOE_SRC2] = F(w, USSE_MOE12_V3_LO, USSE_MOE12_V3_HI);
	in->k = op == USSE_MOE_OP_VAL_SMR ? K_SMR : op == USSE_MOE_OP_VAL_SMBO ? K_SMBO : K_IMO;
	for (unsigned int k = 0; k < SGXEMU_MOE_OPERANDS; k++) {
		in->moe_val[k] = sext(v[k], USSE_MOE12_BITS);
		/* negative values (or smbo's top half, unsigned in sgx2.xml) were not run */
		if (in->moe_val[k] < 0)
			in->moe_bad = true;
	}
}

static void decode_moe(uint64_t w, struct insn *in)
{
	unsigned int op = F(w, USSE_MOE_OP_LO, USSE_MOE_OP_HI);

	if (F(w, USSE_SMLSI_ZERO_LO, USSE_SMLSI_ZERO_HI) || B(w, USSE_SMLSI_B51_POS) ||
	    B(w, USSE_SMLSI_B55_POS))
		return;
	if (op == USSE_MOE_OP_VAL_SMOA || op == USSE_MOE_OP_VAL_SMR || op == USSE_MOE_OP_VAL_SMBO ||
	    op == USSE_MOE_OP_VAL_IMO) {
		decode_moe_offsets(w, op, in);
		return;
	}
	if (op != USSE_MOE_OP_VAL_SMLSI)
		return;
	in->k = K_SMLSI;
	for (unsigned int k = 0; k < SGXEMU_MOE_OPERANDS; k++) {
		unsigned int lo = (SGXEMU_MOE_OPERANDS - 1 - k) * USSE_SMLSI_BYTE_BITS;

		in->moe_inc[k] = (int8_t)F(w, lo, lo + USSE_SMLSI_BYTE_BITS - 1);
	}
	in->moe_unmodeled = F(w, USSE_SMLSI_SWIZZLE_LO, USSE_SMLSI_SWIZZLE_HI) ||
			     F(w, USSE_SMLSI_LIMITS_LO, USSE_SMLSI_LIMITS_HI);
	in->nosched = B(w, USSE_SMLSI_NOSCHED_POS);
}

static void decode(uint64_t w, struct insn *in)
{
	unsigned int cls = F(w, USSE_CLASS_LO, USSE_CLASS_HI);
	uint32_t lo = (uint32_t)w, hi = (uint32_t)(w >> USSE_WORD_HIGH_SHIFT);

	memset(in, 0, sizeof(*in));
	if (w == USSE_WORD_FA440700_RAW) {
		in->k = K_FA44;
		return;
	}
	if ((w & ~BIT64(USSE_IDF_DRC_POS)) == USSE_WORD_IDF_PATH0_RAW) {
		in->k = K_IDF;
		in->drc = B(w, USSE_IDF_DRC_POS);
		return;
	}
	if (w == USSE_WORD_SUSPEND_RAW) {
		in->k = K_SUSPEND;
		return;
	}
	if ((w & ~USSE_LOCK_FIELDS_MASK) == USSE_LOCK_RAW) {
		in->k = K_LOCK;
		in->release = B(w, USSE_LOCK_RELEASE_POS);
		in->imm = F(w, USSE_LOCK_N_LO, USSE_LOCK_N_HI);
		in->drc = B(w, USSE_LOCK_DRC_POS);
		return;
	}
	if (w == USSE_WORD_OP98_RAW) {
		in->k = K_STOP;
		in->stop_why = "op0x98 (flow op 0 with h9 and h19) stops the task on the hardware";
		return;
	}
	switch (cls) {
	case USSE_CLASS_VAL_ANDOR:
	case USSE_CLASS_VAL_XOR:
	case USSE_CLASS_VAL_SHL:
	case USSE_CLASS_VAL_SHR:
		in->bw = bw_ops[cls - USSE_CLASS_VAL_ANDOR][B(w, 35)];
		in->pred = F(w, 56, 58);
		in->d = dst10(F(w, 21, 27), F(w, 32, 33), B(w, 51));
		in->s1 = src10(F(w, 7, 13), F(w, 30, 31), B(w, 49));
		in->s2 = src10(F(w, 0, 6), F(w, 28, 29), B(w, 48));
		in->rot = F(w, 38, 42);
		in->inv = B(w, 43);
		in->rpt = F(w, 44, 47);
		in->end = B(w, USSE_END_POS);
		in->skipinv = B(w, USSE_SKIPINV_POS);
		/* h21 (b53) changes nothing seen: the count and the results of a
		 * repeated OR matched those without it (round 5, C 2026-12-26 on the S4 and the A31) */
		if (in->bw == BW_NONE || B(w, 34) || B(w, 52))
			return;
		if (in->s2.bank == BANK_IMM)
			in->s2.num = F(w, 0, 6) | F(w, 14, 20) << 7 | F(w, 36, 37) << 14;
		else if (F(w, 14, 20) || F(w, 36, 37))
			return;
		in->k = K_BITWISE;
		return;
	case USSE_CLASS_VAL_TEST:
		/* float tests under fmt, channels, syncs, f2_0 and nosched are not run; h12-15 is
		 * run as 0 or the one-lane float form 8 (an integer test ignores it: hardware) */
		if (B(w, 50) || F(w, 36, 38) || F(w, 52, 54))
			return;
		in->h12_15 = F(w, USSE_TEST_H12_15_LO, USSE_TEST_H12_15_HI);
		if (in->h12_15 && in->h12_15 != USSE_TM_H12_15_ONE_VAL)
			return;
		in->skipinv = B(w, USSE_SKIPINV_POS);
		in->k = K_TEST;
		in->pred = F(w, 56, 58);
		in->alu = F(w, 14, 19);
		in->has_dst = B(w, 20);
		in->d = dst10(F(w, 21, 27), F(w, 32, 33), B(w, 51));
		in->s1 = src10(F(w, 7, 13), F(w, 30, 31), B(w, 49));
		in->s2 = src10(F(w, 0, 6), F(w, 28, 29), B(w, 48));
		in->pdst = F(w, 34, 35);
		in->cond = F(w, 42, 43) | F(w, 40, 41) << TEST_COND_ZERO_SHIFT | B(w, 39) << TEST_COND_AND_SHIFT;
		return;
	case USSE_CLASS_VAL_TESTMASK:
		/* sgx2.xml testmask: h2-3 = 00 and h6 = 0; the rest is #test */
		if (FIELD_GET(USSE_TM_H2_3_MASK, hi) || (hi & USSE_TM_H6_FLAG))
			return;
		in->k = K_TESTMASK;
		in->pred = FIELD_GET(USSE_TM_PRED_MASK, hi);
		in->alu = FIELD_GET(USSE_TM_ALU_MASK, lo);
		in->has_dst = (lo & USSE_TM_DW_FLAG) ? true : false;
		in->tm_d = FIELD_GET(USSE_TM_DN_MASK, lo) |
			   FIELD_PREP(USSE_TM_DST_BANK_MASK,
				      FIELD_GET(USSE_TM_DB_MASK, hi) |
				      ((hi & USSE_TM_DE_FLAG) ? USSE_TM_DST_DE_BANK_VAL : 0));
		in->tm_s1 = FIELD_GET(USSE_TM_S1N_MASK, lo) |
			    FIELD_PREP(USSE_TM_OPND_BANK_MASK, FIELD_GET(USSE_TM_S1B_MASK, lo)) |
			    FIELD_PREP(USSE_TM_OPND_EXT_FLAG, (hi & USSE_TM_S1E_FLAG) ? 1 : 0);
		in->tm_s2 = FIELD_GET(USSE_TM_S2N_MASK, lo) |
			    FIELD_PREP(USSE_TM_OPND_BANK_MASK, FIELD_GET(USSE_TM_S2B_MASK, lo)) |
			    FIELD_PREP(USSE_TM_OPND_EXT_FLAG, (hi & USSE_TM_S2E_FLAG) ? 1 : 0);
		in->ttype = FIELD_GET(USSE_TM_TTYPE_MASK, hi);
		in->cond = FIELD_GET(USSE_TM_SIGN_MASK, hi) |
			   (FIELD_GET(USSE_TM_ZERO_MASK, hi) << TEST_COND_ZERO_SHIFT) |
			   ((hi & USSE_TM_COMB_FLAG) ? BIT(TEST_COND_AND_SHIFT) : 0);
		in->h12_15 = FIELD_GET(USSE_TM_H12_15_MASK, hi);
		in->fmt = (hi & USSE_TM_FMT_FLAG) ? true : false;
		in->syncs = (hi & USSE_TM_SYNCS_FLAG) ? true : false;
		in->f2_0 = (hi & USSE_TM_F2_0_FLAG) ? true : false;
		in->nosched = (hi & USSE_TM_NOSCHED_FLAG) ? true : false;
		in->skipinv = (hi & USSE_TM_SKIPINV_FLAG) ? true : false;
		return;
	case USSE_CLASS_VAL_IMAE:
	case USSE_CLASS_VAL_IMA16:
		in->pred = pred2(F(w, 57, 58));
		in->d = dst10(F(w, 21, 27), F(w, 32, 33), B(w, 51));
		in->s0 = src0_9(F(w, 14, 20), B(w, 34));
		in->s1 = src10(F(w, 7, 13), F(w, 30, 31), B(w, 49));
		in->s2 = src10(F(w, 0, 6), F(w, 28, 29), B(w, 48));
		in->sgn = B(w, 43);
		in->rpt = F(w, 44, 46);
		/* skipinv changes nothing for a task the model runs */
		in->skipinv = B(w, USSE_INT_SKIPINV_POS);
		if (B(w, 50) || B(w, USSE_INT_NOSCHED_POS))
			return;
		if (cls == USSE_CLASS_VAL_IMAE) {
			in->t2 = F(w, 38, 39);
			/* carries, saturation and the high halves are not run */
			if (F(w, 35, 37) || F(w, 40, 42) || B(w, 47) || B(w, 52) || B(w, 53) || B(w, 56))
				return;
			in->k = K_IMAE;
		} else {
			in->s2neg = B(w, 53);
			if (F(w, 35, 42) || B(w, 47) || B(w, 52) || B(w, 56))
				return;
			in->k = K_IMA16;
		}
		return;
	case USSE_CLASS_VAL_IMA32:
		in->pred = pred2(F(w, 57, 58));
		in->d = dst10(F(w, 21, 27), F(w, 32, 33), B(w, 51));
		in->s0 = src0_9(F(w, 14, 20), B(w, 34) | B(w, USSE_IMA32_S0E_POS) << 1);
		in->s1 = src10(F(w, 7, 13), F(w, 30, 31), B(w, 49));
		in->s2 = src10(F(w, 0, 6), F(w, 28, 29), B(w, 48));
		in->s2neg = B(w, USSE_IMA32_S2NEG_POS);
		in->sgn = B(w, USSE_IMA32_SGN_POS);
		in->rpt = F(w, USSE_IMA32_RPT_LO, USSE_IMA32_RPT_HI);
		in->skipinv = B(w, USSE_INT_SKIPINV_POS);
		/* hi, cin and negp are not run (hi changes nothing on hardware; cin adds 1). nosched
		 * changes no result: the A31 runs the iregs form of dEQP-VK.ubo.*.std140.f16vec4.both,
		 * 36 ima32 nosched words, to the right pixels (superopt6, 2026-12-28) */
		in->nosched = B(w, USSE_INT_NOSCHED_POS);
		if (B(w, 50) || B(w, USSE_IMA32_B35_POS) ||
		    F(w, USSE_IMA32_HI_LO, USSE_IMA32_HI_HI) || B(w, USSE_IMA32_NEGP_POS) ||
		    F(w, USSE_IMA32_CIN_LO, USSE_IMA32_CIN_HI) ||
		    B(w, USSE_IMA32_B53_POS) || B(w, USSE_IMA32_B56_POS))
			return;
		in->f12 = B(w, USSE_IMA32_SRC1_HI_POS);
		in->k = K_IMA32;
		return;
	case USSE_CLASS_VAL_IMA8:
	case USSE_CLASS_VAL_ADIF:
		/* sgx2.xml ima8 (#ima8 on #int) and adif/adifsum (#int); usse2-isa.md "The byte
		 * classes": only the forms run on the hardware (USSE_BYTEOPS_*) */
		in->pred = pred2(F(w, 57, 58));
		in->d = dst10(F(w, 21, 27), F(w, 32, 33), B(w, 51));
		in->s0 = src0_9(F(w, 14, 20), B(w, 34));
		in->s1 = src10(F(w, 7, 13), F(w, 30, 31), B(w, 49));
		in->s2 = src10(F(w, 0, 6), F(w, 28, 29), B(w, 48));
		in->skipinv = B(w, USSE_INT_SKIPINV_POS);
		if (B(w, USSE_END_POS) || B(w, USSE_INT_NOSCHED_POS) || F(w, 52, 53) || B(w, 56))
			return;
		if (cls == USSE_CLASS_VAL_IMA8) {
			/* the default selects, no negate, saturation or repeat (h3-15 clear) */
			if (F(w, USSE_BYTEOPS_IMA8_ZERO_LO, USSE_BYTEOPS_IMA8_ZERO_HI))
				return;
			in->k = K_IMA8;
		} else if (B(w, USSE_BYTEOPS_ADIFSUM_POS)) {
			/* h3-5 and h7-15 clear: no repeat, no s0f13 */
			if (F(w, USSE_BYTEOPS_IMA8_ZERO_LO, USSE_BYTEOPS_ADIFSUM_POS - 1) ||
			    F(w, USSE_BYTEOPS_ADIFSUM_POS + 1, USSE_BYTEOPS_IMA8_ZERO_HI))
				return;
			in->k = K_ADIFSUM;
		} else {
			/* no src0, h2-15 clear */
			if (F(w, 14, 20) || F(w, 34, USSE_BYTEOPS_IMA8_ZERO_HI))
				return;
			in->k = K_ADIF;
		}
		return;
	case USSE_CLASS_VAL_RLP:
		/* sgx2.xml rlp: src2's slot holds 0x300 (l0-6 clear, l28-29 = 2, h16 set) */
		in->pred = F(w, 56, 58);
		in->d = dst10(F(w, 21, 27), F(w, 32, 33), B(w, 51));
		in->s1 = src10(F(w, 7, 13), F(w, 30, 31), B(w, 49));
		in->pdst = F(w, USSE_RLP_PN_LO, USSE_RLP_PN_HI);
		in->rpt = F(w, 44, 47);
		in->skipinv = B(w, USSE_SKIPINV_POS);
		if (F(w, 0, 6) || F(w, 16, 20) || F(w, 28, 29) != USSE_BITWISE_IMM_BANK_RAW ||
		    !B(w, 48) || F(w, 34, 43) || B(w, USSE_END_POS) || F(w, 52, 54))
			return;
		in->k = K_RLP;
		return;
	case USSE_CLASS_VAL_LD:
	case USSE_CLASS_VAL_ST:
		in->pred = F(w, 56, 58);
		in->s0 = src0_9(F(w, 14, 20), B(w, 34) | B(w, 50) << 1);
		in->s1 = src10(F(w, 7, 13), F(w, 30, 31), B(w, 49));
		in->rpt = F(w, 44, 47);
		in->moe = B(w, 53);
		/* skipinv (h23, ISA.md "hw 1d"): a store's, below */
		in->skipinv = B(w, USSE_SKIPINV_POS);
		/* the dword, byte and halfword absolute-mode forms; h1 (USSE_LD_CACHE_POS) either way */
		in->ldcache = B(w, USSE_LD_CACHE_POS);
		in->preinc = B(w, USSE_LDST_PREINC_POS);
		in->postinc = B(w, USSE_LDST_POSTINC_POS);
		switch (F(w, 36, 37)) {
		case LD_SIZE_VAL_D:
			in->size = LD_DWORD_BYTES;
			break;
		case LD_SIZE_VAL_W:
			in->size = LD_HALF_BYTES;
			break;
		case LD_SIZE_VAL_B:
			in->size = LD_BYTE_BYTES;
			break;
		case LD_SIZE_VAL_Q:
			if (cls != USSE_CLASS_VAL_LD)
				return;
			in->size = LD_QWORD_BYTES;
			break;
		default:
			return;
		}
		in->local = F(w, 42, 43) == LD_AM_VAL_L;
		if (B(w, 35) || B(w, 38) || (in->preinc && in->postinc) ||
		    B(w, 51) || B(w, 52) ||
		    (F(w, 42, 43) != LD_AM_VAL_A &&
		     !(in->local && in->size == LD_DWORD_BYTES && !in->rpt && !in->preinc && !in->postinc)))
			return;
		if (cls == USSE_CLASS_VAL_LD) {
			in->d = (struct opnd){ B(w, 39) ? BANK_PA : BANK_R, F(w, 21, 27) };
			if (F(w, 0, 6) || F(w, 28, 29) != USSE_BITWISE_IMM_BANK_RAW ||
			    !B(w, 48) || B(w, 54))
				return;
			/* model: the load is done at once, whichever counter a wdf waits on */
			in->drc = B(w, USSE_LD_DRC_POS);
			in->k = K_LD;
		} else {
			in->s2 = src10(F(w, 0, 6), F(w, 28, 29), B(w, 48));
			if (F(w, 21, 27) || B(w, 32) || B(w, 39) || B(w, 54))
				return;
			in->k = K_ST;
		}
		return;
	case USSE_CLASS_VAL_SPECIAL:
		if (F(w, USSE_PHAS_GROUP_LO, USSE_PHAS_GROUP_HI) == USSE_PHAS_GROUP_VAL &&
		    F(w, USSE_PHAS_SUB_LO, USSE_PHAS_SUB_HI) == USSE_PHAS_SUB_VAL && B(w, USSE_END_POS)) {
			if (F(w, USSE_PHAS_ZERO_LO, USSE_PHAS_ZERO_HI) ||
			    F(w, USSE_PHAS_ZERO2_LO, USSE_PHAS_ZERO2_HI) || B(w, USSE_PHAS_B55_POS))
				return;
			if (B(w, USSE_PHAS_LAST_POS)) {
				/* the program's last phase ends (phas.i.end) */
				if (!F(w, USSE_PHAS_TARGET_LO, USSE_PHAS_TARGET_HI) &&
				    !F(w, USSE_PHAS_TEMPS4_LO, USSE_PHAS_TEMPS4_HI))
					in->k = K_PHAS_END;
				return;
			}
			if (B(w, USSE_PHAS_WAIT_HI_END))
				return;
			in->k = K_PHAS;
			in->imm = F(w, USSE_PHAS_TARGET_LO, USSE_PHAS_TARGET_HI);
			return;
		}
		if (F(w, USSE_PHAS_GROUP_LO, USSE_PHAS_GROUP_HI) == USSE_ATST8_GROUP_VAL &&
		    F(w, USSE_PHAS_SUB_LO, USSE_PHAS_SUB_HI) == USSE_ATST8_SUB_VAL) {
			static const enum usse_bank dbank[] = { BANK_R, BANK_O, BANK_PA, BANK_SA };

			if (F(w, USSE_ATST8_SA_BANKS_LO, USSE_ATST8_SA_BANKS_HI) != USSE_ATST8_SA_BANKS_VAL ||
			    !B(w, USSE_ATST8_COLOR_PA_POS) || F(w, USSE_ATST8_ZERO_LO, USSE_ATST8_ZERO_HI) ||
			    F(w, USSE_PHAS_ZERO2_LO, USSE_PHAS_ZERO2_HI) || B(w, USSE_PHAS_LAST_POS) ||
			    B(w, USSE_PHAS_B55_POS))
				return;
			in->k = K_ATST8;
			in->pred = pred2(F(w, USSE_ATST8_PRED_LO, USSE_ATST8_PRED_HI));
			in->d = (struct opnd){ dbank[F(w, USSE_ATST8_DST_BANK_LO, USSE_ATST8_DST_BANK_HI)],
					       F(w, USSE_ATST8_DST_LO, USSE_ATST8_DST_HI) };
			in->s0 = (struct opnd){ BANK_PA, F(w, USSE_ATST8_COLOR_LO, USSE_ATST8_COLOR_HI) };
			in->s1 = (struct opnd){ BANK_SA, F(w, USSE_ATST8_SA0_LO, USSE_ATST8_SA0_HI) };
			in->s2 = (struct opnd){ BANK_SA, F(w, USSE_ATST8_SA1_LO, USSE_ATST8_SA1_HI) };
			in->end = B(w, USSE_END_POS);
			return;
		}
		if (F(w, USSE_PHAS_GROUP_LO, USSE_PHAS_GROUP_HI) == USSE_ATST8_GROUP_VAL &&
		    F(w, USSE_PHAS_SUB_LO, USSE_PHAS_SUB_HI) == USSE_DEPTHF_SUB_VAL) {
			if (F(w, USSE_ATST8_SA_BANKS_LO, USSE_ATST8_SA_BANKS_HI) != USSE_ATST8_SA_BANKS_VAL ||
			    !B(w, USSE_DEPTHF_DEPTH_PA_POS) || F(w, USSE_DEPTHF_DST_LO, USSE_DEPTHF_DST_HI) ||
			    F(w, USSE_DEPTHF_DST_BANK_LO, USSE_DEPTHF_DST_BANK_HI) ||
			    F(w, USSE_ATST8_ZERO_LO, USSE_ATST8_ZERO_HI) ||
			    F(w, USSE_PHAS_ZERO2_LO, USSE_PHAS_ZERO2_HI) || B(w, USSE_PHAS_LAST_POS) ||
			    B(w, USSE_PHAS_B55_POS))
				return;
			in->k = K_DEPTHF;
			in->pred = pred2(F(w, USSE_ATST8_PRED_LO, USSE_ATST8_PRED_HI));
			in->s0 = (struct opnd){ BANK_PA, F(w, USSE_DEPTHF_DEPTH_LO, USSE_DEPTHF_DEPTH_HI) };
			in->s1 = (struct opnd){ BANK_SA, F(w, USSE_ATST8_SA0_LO, USSE_ATST8_SA0_HI) };
			in->s2 = (struct opnd){ BANK_SA, F(w, USSE_ATST8_SA1_LO, USSE_ATST8_SA1_HI) };
			in->end = B(w, USSE_END_POS);
			return;
		}
		if (F(w, USSE_SPECIAL_GROUP_LO, USSE_SPECIAL_GROUP_HI) == USSE_SPECIAL_GROUP_VAL_VIS &&
		    F(w, USSE_PHAS_SUB_LO, USSE_PHAS_SUB_HI) != USSE_ATST8_SUB_VAL &&
		    F(w, USSE_PHAS_SUB_LO, USSE_PHAS_SUB_HI) != USSE_DEPTHF_SUB_VAL) {
			/* the visibility group's other ops (pcoeff's and ptoff's slot, 2, 4-7): in
			 * depthf's place without [end] they changed nothing seen; with it every job
			 * timed out (hardware, A31 2026-12-27, usse2-isa.md "What did not show") */
			in->k = K_VIS_NOP;
			in->end = B(w, USSE_END_POS);
			return;
		}
		if (F(w, USSE_SPECIAL_GROUP_LO, USSE_SPECIAL_GROUP_HI) == USSE_SPECIAL_GROUP_VAL_STOP) {
			in->k = K_STOP;
			in->stop_why = "group 5 of the special class stops the task on the hardware";
			return;
		}
		if (F(w, USSE_SPECIAL_GROUP_LO, USSE_SPECIAL_GROUP_HI) == USSE_SPECIAL_GROUP_VAL_FLOW)
			decode_flow(w, in);
		else if (F(w, USSE_SPECIAL_GROUP_LO, USSE_SPECIAL_GROUP_HI) == USSE_SPECIAL_GROUP_VAL_MOE)
			decode_moe(w, in);
		else if (F(w, USSE_OTHER_LO, USSE_OTHER_HI) == USSE_OTHER_VAL)
			decode_other(w, in);
		return;
	}
}

/* ---- the text, as sgx2-disasm prints it ---------------------------------- */

static const char *const pred_text[] = {
	"", "(p0) ", "(p1) ", "(p2) ", "(p3) ", "(!p0) ", "(!p1) ", "(pn) ",
};

static const char *opnd_text(char *b, size_t n, struct opnd o)
{
	static const char *const bank[] = { "r", "o", "pa", "sa", "ix", "c", "#", "i", "?", "idx" };

	snprintf(b, n, "%s%u", bank[o.bank], o.num);
	return b;
}

static const char *test_alu_text(unsigned int alu)
{
	switch (alu) {
	case TEST_ALU_VAL_ISUB16: return ".isub16";
	case TEST_ALU_VAL_ISUBU16: return ".isubu16";
	case TEST_ALU_VAL_IADD32: return ".iadd32";
	case TEST_ALU_VAL_AND: return ".and";
	case TEST_ALU_VAL_OR: return ".or";
	case TEST_ALU_VAL_XOR: return ".xor";
	case TEST_ALU_VAL_SHL: return ".shl";
	case TEST_ALU_VAL_SHR: return ".shr";
	}
	return NULL;
}

static const char *test_cond_text(unsigned int c)
{
	switch (c) {
	case TEST_COND_VAL_LE: return ".le";
	case TEST_COND_VAL_GE: return ".ge";
	case TEST_COND_VAL_NEG: return ".neg";
	case TEST_COND_VAL_POS: return ".pos";
	case TEST_COND_VAL_EQ: return ".eq";
	case TEST_COND_VAL_NE: return ".ne";
	case TEST_COND_VAL_LT: return ".lt";
	case TEST_COND_VAL_GT: return ".gt";
	}
	return NULL;
}

/* the bracketed flags: " a b" → " [a b]" */
static void flags_add(char *fl, size_t n, const char *fmt, unsigned int v)
{
	size_t l = strlen(fl);

	snprintf(fl + l, n - l, fmt, v);
}

/* ---- testmask's text (sgx2.xml testmask extends #test) ------------------- */

static const char *const testmask_alu_text[64] = {
	".fadd", ".alu01", ".alu02", ".fsubflr", ".frcp", ".frsq", ".flog2", ".fexp2",
	".fdp", ".fmin", ".fmax", ".fdsx", ".fdsy", ".fmul", ".fsub", ".alu0f",
	".alu10", ".alu11", ".alu12", ".alu13", ".alu14", ".alu15", ".iadd16", ".isub16",
	".imul16", ".iaddu16", ".isubu16", ".imulu16", ".iadd32", ".iaddu32", ".alu1e",
	".alu1f", ".i8op0", ".i8op1", ".i8op2", ".i8op3", ".i8op4", ".i8op5", ".i8op6",
	".fpadd8", ".fpsub8", ".alu29", ".alu2a", ".alu2b", ".alu2c", ".alu2d", ".alu2e",
	".alu2f", ".and", ".or", ".xor", ".shl", ".shr", ".rol", ".alu36",
	".asr", ".alu38", ".alu39", ".alu3a", ".alu3b", ".alu3c", ".alu3d", ".alu3e",
	".alu3f",
};

static const char *const testmask_cond_text[32] = {
	".s0z0o", ".s1z0o", ".s2z0o", ".s3z0o", ".s0z1o", ".le", ".ge", ".s3z1o",
	".s0z2o", ".s1z2o", ".s2z2o", ".s3z2o", ".s0z3o", ".s1z3o", ".s2z3o", ".s3z3o",
	".s0z0a", ".neg", ".pos", ".s3z0a", ".eq", ".s1z1a", ".s2z1a", ".s3z1a",
	".ne", ".lt", ".gt", ".s3z2a", ".s0z3a", ".s1z3a", ".s2z3a", ".s3z3a",
};

static const char *const testmask_type_text[4] = { ".byte", ".word", ".dword", ".tm3" };
static const char *const testmask_ibank_text[4] = { "r", "o", "pa", "sa" };

static void testmask_suffix(char *s, size_t n, unsigned int mode, bool f)
{
	if (!f || (mode != 1 && mode != 2)) {
		s[0] = '\0';
		return;
	}
	snprintf(s, n, "%s", mode == 1 ? ".f16" : ".c10");
}

static void testmask_ix_text(char *b, size_t n, unsigned int num, unsigned int mode, bool f)
{
	bool fmt = mode == 1 || mode == 2;
	char suffix[8];
	unsigned int off, k, ib;

	if (fmt) {
		off = FIELD_GET(USSE_TM_IX_FMT_OFF_MASK, num);
		k = (num & USSE_TM_IX_FMT_K_FLAG) ? 1 : 0;
		ib = FIELD_GET(USSE_TM_IX_FMT_IB_MASK, num);
	} else {
		off = FIELD_GET(USSE_TM_IX_PLAIN_OFF_MASK, num);
		k = (num & USSE_TM_IX_PLAIN_K_FLAG) ? 1 : 0;
		ib = FIELD_GET(USSE_TM_IX_PLAIN_IB_MASK, num);
	}
	testmask_suffix(suffix, sizeof(suffix), mode, f);
	snprintf(b, n, "%s[idx%u+%u]%s", testmask_ibank_text[ib], k + 1, off, suffix);
}

static void testmask_reg_text(char *b, size_t n, const char *bank, unsigned int num,
			      unsigned int mode)
{
	bool f = num & USSE_TM_OPND_FMT_FLAG;

	if (mode == 3 && !strcmp(bank, "r")) {
		snprintf(b, n, "r%u", num * 2);
		return;
	}
	if (mode == 1 && f) {
		unsigned int half = (num & USSE_TM_F16_HALF_FLAG) ? 1 : 0;
		unsigned int reg = FIELD_GET(USSE_TM_F16_REG_MASK, num);

		snprintf(b, n, "%s%u.f16.%s", bank, reg, half ? "hi" : "lo");
		return;
	}
	if (mode == 2 && f) {
		snprintf(b, n, "%s%u.c10", bank, FIELD_GET(USSE_TM_OPND_NUM6_MASK, num));
		return;
	}
	snprintf(b, n, "%s%u", bank, num);
}

static void testmask_opnd_text(char *b, size_t n, uint32_t v, bool is_dst,
			       unsigned int mode)
{
	unsigned int num = FIELD_GET(USSE_TM_OPND_NUM_MASK, v);
	bool f = num & USSE_TM_OPND_FMT_FLAG;
	bool fmt = mode == 1 || mode == 2;
	char suffix[8];

	testmask_suffix(suffix, sizeof(suffix), mode, f);
	if (is_dst) {
		unsigned int bank = FIELD_GET(USSE_TM_DST_BANK_MASK, v);

		switch (bank) {
		case 0:
			testmask_reg_text(b, n, "r", num, mode);
			break;
		case 1:
			testmask_reg_text(b, n, "o", num, mode);
			break;
		case 2:
			testmask_reg_text(b, n, "pa", num, mode);
			break;
		case 3:
			testmask_ix_text(b, n, num, mode, f);
			break;
		case 4:
			testmask_reg_text(b, n, "sa", num, mode);
			break;
		case 5:
			if (num >= USSE_TM_C_G_OFFSET)
				snprintf(b, n, "g%u", num - USSE_TM_C_G_OFFSET);
			else
				snprintf(b, n, "c%u", num);
			break;
		case 6:
			if (fmt && f)
				snprintf(b, n, "idx%u%s",
					 FIELD_GET(USSE_TM_OPND_NUM6_MASK, num), suffix);
			else
				snprintf(b, n, "idx%u", num);
			break;
		case 7:
			if (fmt && f)
				snprintf(b, n, "i%u%s",
					 FIELD_GET(USSE_TM_OPND_NUM6_MASK, num), suffix);
			else
				snprintf(b, n, "i%u", num);
			break;
		}
		return;
	}
	{
		static const char *const bank_text[] = { "r", "o", "pa", "sa" };
		unsigned int bank = FIELD_GET(USSE_TM_OPND_BANK_MASK, v);
		bool ext = v & USSE_TM_OPND_EXT_FLAG;

		if (!ext) {
			testmask_reg_text(b, n, bank_text[bank], num, mode);
			return;
		}
		switch (bank) {
		case 0:
			testmask_ix_text(b, n, num, mode, f);
			break;
		case 1:
			if (fmt && f)
				snprintf(b, n, "c%u%s",
					 FIELD_GET(USSE_TM_OPND_NUM6_MASK, num), suffix);
			else if (num >= USSE_TM_C_G_OFFSET)
				snprintf(b, n, "g%u", num - USSE_TM_C_G_OFFSET);
			else
				snprintf(b, n, "c%u", num);
			break;
		case 2:
			if (fmt && f)
				snprintf(b, n, "#%u%s",
					 FIELD_GET(USSE_TM_OPND_NUM6_MASK, num), suffix);
			else
				snprintf(b, n, "#%u", num);
			break;
		case 3:
			if (fmt && f)
				snprintf(b, n, "i%u%s",
					 FIELD_GET(USSE_TM_OPND_NUM6_MASK, num), suffix);
			else
				snprintf(b, n, "i%u", num);
			break;
		}
	}
}

#define FLAGS_FMT	"%s%s%s"
#define FLAGS_ARGS(fl)	*(fl) ? " [" : "", *(fl) ? (fl) + 1 : "", *(fl) ? "]" : ""

int sgxemu_usse2_format(uint32_t lo, uint32_t hi, char *buf, size_t len)
{
	uint64_t w = (uint64_t)hi << 32 | lo;
	char a[24], b[24], c[24], d[24], fl[96] = "";
	const char *alu, *cond;
	struct insn in;

	decode(w, &in);
	switch (in.k) {
	case K_FA44:
		return snprintf(buf, len, "fa440700");
	case K_LIMM:
		if (in.skipinv)
			flags_add(fl, sizeof(fl), " skipinv", 0);
		if (in.end)
			flags_add(fl, sizeof(fl), " end_guess", 0);
		return snprintf(buf, len, "%slimm %s, #%u" FLAGS_FMT, pred_text[in.pred],
				opnd_text(a, sizeof(a), in.d), in.imm, FLAGS_ARGS(fl));
	case K_PHAS_END:
		return snprintf(buf, len, "phas.i #0, #0 [end wait=%u]", (unsigned int)F(w, 40, 42));
	case K_PHAS:
		return snprintf(buf, len, "phas.i #%u, #%u [wait=%u]", in.imm,
				(unsigned int)F(w, USSE_PHAS_TEMPS4_LO, USSE_PHAS_TEMPS4_HI),
				(unsigned int)F(w, USSE_PHAS_WAIT_LO, USSE_PHAS_WAIT_HI));
	case K_ATST8: {
		static const char *const dbank_text[] = { "r", "o", "pa", "bank3_" };

		return snprintf(buf, len, "%satst8 %s%u, pa%u, sa%u, sa%u%s", pred_text[in.pred],
				dbank_text[F(w, USSE_ATST8_DST_BANK_LO, USSE_ATST8_DST_BANK_HI)], in.d.num,
				in.s0.num, in.s1.num, in.s2.num, in.end ? " [end]" : "");
	}
	case K_DEPTHF:
		return snprintf(buf, len, "%sdepthf pa%u, sa%u, sa%u%s", pred_text[in.pred], in.s0.num,
				in.s1.num, in.s2.num, in.end ? " [end]" : "");
	case K_BITWISE:
		if (in.skipinv)
			flags_add(fl, sizeof(fl), " skipinv", 0);
		if (in.end)
			flags_add(fl, sizeof(fl), " end_guess", 0);
		if (in.rpt)
			flags_add(fl, sizeof(fl), " rpt=%u", in.rpt + 1);
		if (in.rot)
			flags_add(fl, sizeof(fl), " rot=%u", in.rot);
		return snprintf(buf, len, "%s%s%s %s, %s, %s" FLAGS_FMT, pred_text[in.pred],
				bw_names[in.bw], in.inv ? ".inv" : "", opnd_text(a, sizeof(a), in.d),
				opnd_text(b, sizeof(b), in.s1), opnd_text(c, sizeof(c), in.s2),
				FLAGS_ARGS(fl));
	case K_TEST: {
		struct opnd s1 = in.s1, s2 = in.s2;
		bool fl_op = in.alu == TEST_ALU_VAL_FSUB || in.alu == TEST_ALU_VAL_FADD;

		alu = fl_op ? (in.alu == TEST_ALU_VAL_FSUB ? ".fsub" : ".fadd") : test_alu_text(in.alu);
		cond = test_cond_text(in.cond);
		if (!alu || !cond)
			break;
		/* a float test's bank r fields count pairs (sgx2.xml MODE 3) */
		if (fl_op && s1.bank == BANK_R)
			s1.num *= USSE_PAIR_REGS;
		if (fl_op && s2.bank == BANK_R)
			s2.num *= USSE_PAIR_REGS;
		opnd_text(b, sizeof(b), s1);
		opnd_text(c, sizeof(c), s2);
		if (in.skipinv)
			flags_add(fl, sizeof(fl), " skipinv", 0);
		if (in.h12_15)
			flags_add(fl, sizeof(fl), " h12_15=%u", in.h12_15);
		if (in.has_dst)
			return snprintf(buf, len, "%stest%s%s p%u, %s, %s, %s" FLAGS_FMT, pred_text[in.pred],
					alu, cond, in.pdst, opnd_text(a, sizeof(a), in.d), b, c,
					FLAGS_ARGS(fl));
		return snprintf(buf, len, "%stest%s%s p%u, %s, %s" FLAGS_FMT, pred_text[in.pred], alu,
				cond, in.pdst, b, c, FLAGS_ARGS(fl));
	}
	case K_TESTMASK: {
		unsigned int mode;
		unsigned int nodst = FIELD_GET(USSE_TM_DN_MASK, lo) |
				     FIELD_PREP(USSE_TM_DST_BANK_MASK,
						FIELD_GET(USSE_TM_DB_MASK, hi) |
						((hi & USSE_TM_DE_FLAG) ? USSE_TM_DST_DE_BANK_VAL : 0));

		if (in.fmt)
			mode = FIELD_GET(USSE_TM_ALU_GROUP_MASK, in.alu) ==
				       USSE_TM_ALU_GROUP_VAL_FIXED ? 2 : 1;
		else
			mode = in.alu < USSE_TM_ALU_FLOAT_MAX ? 3 : 0;
		if (in.skipinv)
			flags_add(fl, sizeof(fl), " skipinv", 0);
		if (in.nosched)
			flags_add(fl, sizeof(fl), " nosched", 0);
		if (in.syncs)
			flags_add(fl, sizeof(fl), " syncs", 0);
		if (in.h12_15)
			flags_add(fl, sizeof(fl), " h12_15=%u", in.h12_15);
		if (in.fmt)
			flags_add(fl, sizeof(fl), " fmt", 0);
		if (in.f2_0)
			flags_add(fl, sizeof(fl), " f2_0", 0);
		if (!in.has_dst && nodst != USSE_TM_NODST_DEFAULT)
			flags_add(fl, sizeof(fl), " nodst=%u", nodst);
		testmask_opnd_text(b, sizeof(b), in.tm_s1, false, mode);
		testmask_opnd_text(c, sizeof(c), in.tm_s2, false, mode);
		if (in.has_dst) {
			testmask_opnd_text(a, sizeof(a), in.tm_d, true, mode);
			return snprintf(buf, len, "%stestmask%s%s%s %s, %s, %s" FLAGS_FMT,
					pred_text[in.pred], testmask_alu_text[in.alu],
					testmask_cond_text[in.cond], testmask_type_text[in.ttype],
					a, b, c, FLAGS_ARGS(fl));
		}
		return snprintf(buf, len, "%stestmask%s%s%s %s, %s" FLAGS_FMT,
				pred_text[in.pred], testmask_alu_text[in.alu],
				testmask_cond_text[in.cond], testmask_type_text[in.ttype],
				b, c, FLAGS_ARGS(fl));
	}
	case K_IMAE:
	case K_IMA16:
	case K_IMA32:
		if (in.skipinv)
			flags_add(fl, sizeof(fl), " skipinv", 0);
		if (in.rpt)
			flags_add(fl, sizeof(fl), " rpt=%u", in.rpt + 1);
		if (in.k == K_IMA32 && in.f12)
			flags_add(fl, sizeof(fl), " s1hi", 0);
		if (in.nosched)
			flags_add(fl, sizeof(fl), " nosched", 0);
		if (in.t2 == IMAE_T2_VAL_U32)
			flags_add(fl, sizeof(fl), " t2=u32", 0);
		else if (in.t2 == IMAE_T2_VAL_S16)
			flags_add(fl, sizeof(fl), " t2=s16", 0);
		else if (in.t2)
			flags_add(fl, sizeof(fl), " t2=x3", 0);
		return snprintf(buf, len, "%s%s%s %s, %s, %s, %s%s" FLAGS_FMT, pred_text[in.pred],
				in.k == K_IMAE ? "imae" : in.k == K_IMA32 ? "ima32" : "ima16",
				in.sgn ? ".sgn" : "",
				opnd_text(a, sizeof(a), in.d), opnd_text(b, sizeof(b), in.s0),
				opnd_text(c, sizeof(c), in.s1), in.s2neg ? "-" : "",
				opnd_text(d, sizeof(d), in.s2), FLAGS_ARGS(fl));
	case K_LD:
	case K_ST:
		if (in.skipinv)
			flags_add(fl, sizeof(fl), " skipinv", 0);
		if (in.moe)
			flags_add(fl, sizeof(fl), " moe", 0);
		if (in.ldcache)
			flags_add(fl, sizeof(fl), " f2_2", 0);
		if (in.preinc)
			flags_add(fl, sizeof(fl), " preinc", 0);
		if (in.postinc)
			flags_add(fl, sizeof(fl), " postinc", 0);
		if (in.drc)
			flags_add(fl, sizeof(fl), " drc=%u", in.drc);
		if (in.rpt)
			flags_add(fl, sizeof(fl), " rpt=%u", in.rpt + 1);
		opnd_text(b, sizeof(b), in.s0);
		opnd_text(c, sizeof(c), in.s1);
		{
			const char *sz = in.size == LD_BYTE_BYTES ? "b" : in.size == LD_HALF_BYTES ? "w" :
					 in.size == LD_QWORD_BYTES ? "q" : "d";

			const char *am = in.local ? "l" : "a";

			if (in.k == K_LD)
				return snprintf(buf, len, "%sld.%s.%s %s, %s, %s" FLAGS_FMT,
						pred_text[in.pred], am, sz, opnd_text(a, sizeof(a), in.d), b,
						c, FLAGS_ARGS(fl));
			return snprintf(buf, len, "%sst.%s.%s %s, %s, %s" FLAGS_FMT, pred_text[in.pred],
					am, sz, b, c, opnd_text(d, sizeof(d), in.s2), FLAGS_ARGS(fl));
		}
	case K_BR:
	case K_BA:
		return snprintf(buf, len, "%s%s #%d%s", pred_text[in.pred], in.k == K_BR ? "br" : "ba",
				in.target, in.link ? " [link]" : "");
	case K_LAPC:
		return snprintf(buf, len, "%slapc", pred_text[in.pred]);
	case K_NOP:
		if (in.nosched)
			flags_add(fl, sizeof(fl), " nosched", 0);
		if (in.syncs)
			flags_add(fl, sizeof(fl), " syncs", 0);
		if (in.end)
			flags_add(fl, sizeof(fl), " end", 0);
		if (in.f2_26)
			flags_add(fl, sizeof(fl), " f2_26", 0);
		if (in.f3_5)
			flags_add(fl, sizeof(fl), " f3_5", 0);
		return snprintf(buf, len, "nop" FLAGS_FMT, FLAGS_ARGS(fl));
	case K_WDF:
		if (in.nosched)
			flags_add(fl, sizeof(fl), " nosched", 0);
		if (in.drc)
			flags_add(fl, sizeof(fl), " drc=%u", in.drc);
		if (in.texf32)
			flags_add(fl, sizeof(fl), " texf32", 0);
		return snprintf(buf, len, "wdf" FLAGS_FMT, FLAGS_ARGS(fl));
	case K_SMLSI:
		if (in.nosched)
			flags_add(fl, sizeof(fl), " nosched", 0);
		if (in.moe_unmodeled)
			flags_add(fl, sizeof(fl), " swizzle/lim", 0);
		return snprintf(buf, len, "smlsi #%d, #%d, #%d, #%d" FLAGS_FMT, in.moe_inc[0],
				in.moe_inc[1], in.moe_inc[2], in.moe_inc[3], FLAGS_ARGS(fl));
	case K_LDR:
		if (in.drc)
			flags_add(fl, sizeof(fl), " drc1", 0);
		if (in.ldr_reg)
			return snprintf(buf, len, "ldr r%u, %s" FLAGS_FMT, in.d.num,
					opnd_text(a, sizeof(a), in.s2), FLAGS_ARGS(fl));
		return snprintf(buf, len, "ldr r%u, #%u" FLAGS_FMT, in.d.num, in.imm, FLAGS_ARGS(fl));
	case K_STR:
		if (in.drc)
			flags_add(fl, sizeof(fl), " drc1", 0);
		if (in.ldr_reg)
			opnd_text(a, sizeof(a), in.s2);
		else
			snprintf(a, sizeof(a), "#%u", in.imm);
		return snprintf(buf, len, "%sstr %s, %s" FLAGS_FMT, pred_text[in.pred], a,
				opnd_text(b, sizeof(b), in.s1), FLAGS_ARGS(fl));
	case K_SETL:
		return snprintf(buf, len, "%ssetl %s", pred_text[in.pred], opnd_text(a, sizeof(a), in.s1));
	case K_SAVL:
		return snprintf(buf, len, "%ssavl %s", pred_text[in.pred], opnd_text(a, sizeof(a), in.d));
	case K_SUSPEND:
		return snprintf(buf, len, "suspend");
	case K_LOCK:
		if (in.drc)
			flags_add(fl, sizeof(fl), " drc=%u", in.drc);
		return snprintf(buf, len, "%s #%u" FLAGS_FMT, in.release ? "release" : "lock", in.imm,
				FLAGS_ARGS(fl));
	case K_SMOA:
	case K_SMR:
	case K_SMBO:
	case K_IMO: {
		static const char *const names[] = {
			[K_SMOA] = "smoa", [K_SMR] = "smr", [K_SMBO] = "smbo", [K_IMO] = "imo",
		};

		if (in.nosched)
			flags_add(fl, sizeof(fl), " nosched", 0);
		return snprintf(buf, len, "%s #%d, #%d, #%d, #%d" FLAGS_FMT, names[in.k],
				in.moe_val[SGXEMU_MOE_DST], in.moe_val[SGXEMU_MOE_SRC0],
				in.moe_val[SGXEMU_MOE_SRC1], in.moe_val[SGXEMU_MOE_SRC2], FLAGS_ARGS(fl));
	}
	case K_STOP:
		if (w == USSE_WORD_OP98_RAW)
			return snprintf(buf, len, "op0x98");
		return snprintf(buf, len, "g5.op%u", (unsigned int)F(w, USSE_PHAS_SUB_LO, USSE_PHAS_SUB_HI));
	case K_VIS_NOP:
		return snprintf(buf, len, "vis.op%u%s", (unsigned int)F(w, USSE_PHAS_SUB_LO, USSE_PHAS_SUB_HI),
				in.end ? " [end]" : "");
	case K_IMA8:
		return snprintf(buf, len, "%sima8 %s, %s, %s, %s [c0=s0 c1=s1 c2=s2 a0=s0a]",
				pred_text[in.pred], opnd_text(a, sizeof(a), in.d),
				opnd_text(b, sizeof(b), in.s0), opnd_text(c, sizeof(c), in.s1),
				opnd_text(d, sizeof(d), in.s2));
	case K_ADIF:
		return snprintf(buf, len, "%sadif %s, %s, %s", pred_text[in.pred],
				opnd_text(a, sizeof(a), in.d), opnd_text(b, sizeof(b), in.s1),
				opnd_text(c, sizeof(c), in.s2));
	case K_ADIFSUM:
		return snprintf(buf, len, "%sadifsum %s, %s, %s, %s", pred_text[in.pred],
				opnd_text(a, sizeof(a), in.d), opnd_text(b, sizeof(b), in.s0),
				opnd_text(c, sizeof(c), in.s1), opnd_text(d, sizeof(d), in.s2));
	case K_RLP:
		if (in.skipinv)
			flags_add(fl, sizeof(fl), " skipinv", 0);
		if (in.rpt)
			flags_add(fl, sizeof(fl), " rpt=%u", in.rpt + 1);
		return snprintf(buf, len, "%srlp %s, %s, p%u" FLAGS_FMT, pred_text[in.pred],
				opnd_text(a, sizeof(a), in.d), opnd_text(b, sizeof(b), in.s1), in.pdst,
				FLAGS_ARGS(fl));
	case K_EMIT:
		if (in.end)
			flags_add(fl, sizeof(fl), " end", 0);
		if (in.f12)
			flags_add(fl, sizeof(fl), " f12", 0);
		if (in.f13)
			flags_add(fl, sizeof(fl), " f13", 0);
		if (in.emit_l & 1)
			flags_add(fl, sizeof(fl), " f3_20", 0);
		if (in.eimm)
			flags_add(fl, sizeof(fl), " imm=%u", in.eimm);
		return snprintf(buf, len, "emit.t%u %s, %s, %s" FLAGS_FMT, in.tgt,
				opnd_text(a, sizeof(a), in.s0), opnd_text(b, sizeof(b), in.s1),
				opnd_text(c, sizeof(c), in.s2), FLAGS_ARGS(fl));
	case K_IDF:
		break;
	case K_UNKNOWN: {
		/* the float, vector and sample classes (usse2_float.c), if one is theirs */
		int n = sgxemu_usse2_float_format(lo, hi, buf, len);

		if (n >= 0)
			return n;
		/* the lowp classes (usse2_lowp.c), if one is theirs */
		n = sgxemu_usse2_lowp_format(lo, hi, buf, len);
		if (n >= 0)
			return n;
		break;
	}
	}
	return snprintf(buf, len, "no match: %08x%08x", hi, lo);
}

/* ---- execution ---------------------------------------------------------- */

/*
 * An indexed operand's register (USSE_IX_*): its bank and number, or false when the index
 * register has not been written since power-on (model: it reads 0 and a write is dropped)
 */
static bool ix_resolve(const struct sgxemu *e, const struct sgxemu_task *t, uint32_t num,
		       enum usse_bank *bank, uint32_t *n)
{
	static const enum usse_bank banks[] = {
		[USSE_IX_BANK_VAL_R] = BANK_R, [USSE_IX_BANK_VAL_O] = BANK_O,
		[USSE_IX_BANK_VAL_PA] = BANK_PA, [USSE_IX_BANK_VAL_SA] = BANK_SA,
	};
	uint32_t idx = e->idx[t->core][USSE_IX_READ_REG];

	if (idx == SGXEMU_IDX_POWER_ON_RAW)
		return false;
	*bank = banks[FIELD_GET(USSE_IX_BANK_MASK, num)];
	*n = idx + FIELD_GET(USSE_IX_OFF_MASK, num);
	return true;
}

static bool rd(struct sgxemu *e, struct sgxemu_task *t, struct opnd o, uint32_t *v)
{
	switch (o.bank) {
	case BANK_R:
		*v = t->r[o.num % USSE_TEMPS];
		return true;
	case BANK_O:
		*v = t->o[o.num % USSE_OUTPUTS];
		return true;
	case BANK_PA:
		*v = t->pa[o.num % USSE_TEMPS];
		return true;
	case BANK_SA:
		*v = e->sa[t->core][o.num % USSE_TEMPS];
		return true;
	case BANK_IX: {
		struct opnd x;

		if (!ix_resolve(e, t, o.num, &x.bank, &x.num)) {
			*v = 0;
			return true;
		}
		return rd(e, t, x, v);
	}
	case BANK_IMM:
		*v = o.num;
		return true;
	case BANK_C:
		/* g16 (c80) bit 0, the facing bit: set for a primitive wound
		 * counter-clockwise in memory, as the tablet's results through our driver
		 * settle it for the SGX544 (docs/porting/sgx544-emulator.md, "The facing
		 * sense"); ISA.md "Fragment shaders" has an SGX545 capture's opposite
		 * reading. The rest of the constant bank is not modeled here */
		if (!t->pix && !t->ta) {
			/* an EDM task's (see USSE_G21_NUM) */
			switch (o.num) {
			case USSE_G21_NUM:
				*v = t->event ? USSE_G21_EVENT_RAW : USSE_G21_EMITTED_RAW;
				return true;
			case USSE_G16_NUM:
			case USSE_G17_NUM:
			case USSE_G22_NUM:
				*v = 0;
				return true;
			}
			return false;
		}
		if (o.num == USSE_G17_NUM || o.num == USSE_G45_NUM) {
			*v = USSE_SPILL_KEY_RAW;
			return true;
		}
		if (t->ta && (o.num == USSE_G21_NUM || o.num == USSE_G22_NUM || o.num == USSE_G24_NUM)) {
			*v = o.num == USSE_G21_NUM ? USSE_G21_VERTEX_RAW :
			     o.num == USSE_G22_NUM ? USSE_G22_VERTEX_RAW : USSE_G24_VERTEX_RAW;
			return true;
		}
		if (o.num != USSE_G16_NUM || !t->pix)
			return false;
		*v = t->clockwise ? 0 : USSE_G16_CCW_FLAG;
		return true;
	default:
		return false;
	}
}

static bool wr(struct sgxemu *e, struct sgxemu_task *t, struct opnd o, uint32_t v)
{
	switch (o.bank) {
	case BANK_R:
		t->r[o.num % USSE_TEMPS] = v;
		t->dirty |= sgxemu_task_dirty_r(o.num % USSE_TEMPS);
		return true;
	case BANK_O:
		t->o[o.num % USSE_OUTPUTS] = v;
		t->dirty |= sgxemu_task_dirty_o(o.num % USSE_OUTPUTS);
		return true;
	case BANK_PA:
		t->pa[o.num % USSE_TEMPS] = v;
		t->dirty |= sgxemu_task_dirty_pa(o.num % USSE_TEMPS);
		return true;
	case BANK_SA:
		if (sgxemu_sa_write_dropped(e, t))
			return true;
		e->sa[t->core][o.num % USSE_TEMPS] = v;
		return true;
	case BANK_IX: {
		struct opnd x;

		if (!ix_resolve(e, t, o.num, &x.bank, &x.num))
			return true;
		return wr(e, t, x, v);
	}
	case BANK_IDX:
		if (o.num >= SGXEMU_IDX_REGS)
			return false;
		e->idx[t->core][o.num] = v;
		return true;
	default:
		return false;
	}
}

/* a repeat steps every register operand by one (model: MOE increments of 1) */
static struct opnd step(struct opnd o, unsigned int i)
{
	if (o.bank != BANK_IMM)
		o.num += i;
	return o;
}

/* false with *bad set: the predicate isn't modeled (pn) */
static bool pred_ok(const struct sgxemu_task *t, unsigned int p, bool *bad)
{
	switch (p) {
	case 0:
		return true;
	case 1: case 2: case 3: case 4:
		return t->p[p - 1];
	case 5:
		return !t->p[0];
	case 6:
		return !t->p[1];
	}
	*bad = true;
	return false;
}

static bool term(unsigned int f, bool flag, bool and_comb)
{
	switch (f) {
	case TEST_TERM_VAL_NONE:
		return and_comb;
	case TEST_TERM_VAL_SET:
		return flag;
	case TEST_TERM_VAL_CLEAR:
		return !flag;
	}
	return false;	/* model: 3 never holds */
}

static uint32_t rotl(uint32_t v, unsigned int r)
{
	r %= USSE_SHIFT_MAX;
	return r ? v << r | v >> (USSE_SHIFT_MAX - r) : v;
}

static uint32_t bitwise(enum bw_op op, uint32_t a, uint32_t b)
{
	switch (op) {
	case BW_AND: return a & b;
	case BW_OR: return a | b;
	case BW_XOR: return a ^ b;
	case BW_SHL: return b >= USSE_SHIFT_MAX ? 0 : a << b;
	case BW_SHR: return b >= USSE_SHIFT_MAX ? 0 : a >> b;
	case BW_ROL: return rotl(a, b);
	case BW_ASR: return (uint32_t)((int32_t)a >> (b >= USSE_SHIFT_MAX ? USSE_SIGN32_SHIFT : b));
	case BW_NONE: break;
	}
	return 0;
}

static int32_t s16(uint32_t v)
{
	return (int16_t)(v & USSE_LO16_MASK);
}

static int64_t mul16(bool sgn, uint32_t a, uint32_t b)
{
	return sgn ? (int64_t)s16(a) * s16(b) : (int64_t)(a & USSE_LO16_MASK) * (b & USSE_LO16_MASK);
}

void sgxemu_usse_start(struct sgxemu *e, unsigned int core, uint32_t pc, bool event, bool limited,
		       const uint32_t *pa, unsigned int npa)
{
	struct sgxemu_task *t = &e->task;

	memset(t, 0, sizeof(*t));
	t->pc = pc;
	t->core = core;
	t->event = event;
	t->limited = limited;
	t->entry = pc;
	if (npa > USSE_TEMPS)
		npa = USSE_TEMPS;
	if (npa)
		memcpy(t->pa, pa, npa * sizeof(uint32_t));
	if (e->p->isa == SGXEMU_ISA_USSE1)
		sgxemu_usse1_task_init(t);
	e->task_live = true;
	if (event)
		e->stats.event_tasks++;
	sgxemu_logf(e, SGXEMU_TRACE_TASKS_FLAG, "core %u: %s task at 0x%08x%s", core,
		    event ? "event" : "emitted", pc, limited ? " (limited)" : "");
}

/* The task stops for good: the EDM is left busy, as a stalled task leaves it on the hardware. */
static bool stall(struct sgxemu *e, struct sgxemu_task *t, const char *why)
{
	if (t->pix || t->ta) {
		/* a 3D or TA task: the render goes on without it, its pixel or vertex left as it was */
		t->failed = true;
		e->stats.stalled_tasks++;
		if (!e->err[0])
			sgxemu_fail(e, "%s task stopped at 0x%08x: %s", t->pix ? "3D" : "TA", t->pc, why);
		return false;
	}
	e->stats.stalled_tasks++;
	e->task_live = false;
	e->edm_wedged = true;
	if (!e->err[0])
		sgxemu_fail(e, "task stalled at 0x%08x: %s", t->pc, why);
	return false;
}

/* whose directory list a task's memory goes through */
static enum sgxemu_req task_req(const struct sgxemu_task *t)
{
	return t->pix ? SGXEMU_REQ_3D : t->ta ? SGXEMU_REQ_TA : SGXEMU_REQ_EDM;
}

/*
 * Hardware (round 4): limited tasks share ten memory operations between resets, not ten
 * each (round 1's reading): timer tasks of one, two and four stores ran ten, five and two
 * times, and KICK2 tasks of six stores landed six, then four, then none. The eleventh
 * stalls its task.
 */
static bool mem_op(struct sgxemu *e, struct sgxemu_task *t)
{
	if (t->limited) {
		if (e->limited_ops >= SGXEMU_LIMITED_MEM_OPS)
			return stall(e, t, "the eleventh memory operation of limited tasks since the reset");
		e->limited_ops++;
	}
	t->mem_ops++;
	return true;
}

static double testmask_f32(uint32_t b);
static double test_result_f32(double r);

static bool test(struct sgxemu *e, struct sgxemu_task *t, const struct insn *in)
{
	bool sign, zero, and_comb = in->cond >> TEST_COND_AND_SHIFT, ts, tz;
	uint32_t a, b, v;

	if (in->alu == TEST_ALU_VAL_FSUB || in->alu == TEST_ALU_VAL_FADD) {
		/* hardware: a float test counts bank r in pairs and compares lane 0, r(2n) */
		struct opnd s1 = in->s1, s2 = in->s2;
		double fa, fb, r;

		if (s1.bank == BANK_R)
			s1.num *= USSE_PAIR_REGS;
		if (s2.bank == BANK_R)
			s2.num *= USSE_PAIR_REGS;
		if (in->has_dst)
			return stall(e, t, "a float test's destination is not modeled");
		if (!rd(e, t, s1, &a) || !rd(e, t, s2, &b))
			return stall(e, t, "test source bank");
		fa = testmask_f32(a);
		fb = testmask_f32(b);
		r = test_result_f32(in->alu == TEST_ALU_VAL_FSUB ? fa - fb : fa + fb);
		sign = r < 0.0;
		zero = r == 0.0;
		ts = term(in->cond & TEST_COND_TERM_MASK, sign, and_comb);
		tz = term((in->cond >> TEST_COND_ZERO_SHIFT) & TEST_COND_TERM_MASK, zero, and_comb);
		/* (a NaN's sign term fails either way: testmask_cond_nan's GUESS) */
		if (isnan(r) && (in->cond & TEST_COND_TERM_MASK) != TEST_TERM_VAL_NONE)
			ts = false;
		t->p[in->pdst % USSE_PREDS] = and_comb ? ts && tz : ts || tz;
		return true;
	}
	if (!rd(e, t, in->s1, &a) || !rd(e, t, in->s2, &b))
		return stall(e, t, "test source bank");
	switch (in->alu) {
	case TEST_ALU_VAL_ISUB16:
		/* model: the low half, signed; its upper half wasn't measured */
		v = (a - b) & USSE_LO16_MASK;
		sign = v >> USSE_SIGN16_SHIFT;
		zero = !v;
		break;
	case TEST_ALU_VAL_ISUBU16:
		/* hardware: the low half is the result and the upper half reads 0xffff */
		v = ((a - b) & USSE_LO16_MASK) | USSE_HI16_MASK;
		sign = ((a & USSE_LO16_MASK) < (b & USSE_LO16_MASK));
		zero = !(v & USSE_LO16_MASK);
		break;
	case TEST_ALU_VAL_IADD32:
		v = a + b;
		sign = v >> USSE_SIGN32_SHIFT;
		zero = !v;
		break;
	case TEST_ALU_VAL_AND:
	case TEST_ALU_VAL_OR:
	case TEST_ALU_VAL_XOR:
	case TEST_ALU_VAL_SHL:
	case TEST_ALU_VAL_SHR: {
		static const enum bw_op ops[] = { BW_AND, BW_OR, BW_XOR, BW_SHL, BW_SHR };

		v = bitwise(ops[in->alu - TEST_ALU_VAL_AND], a, b);
		sign = v >> USSE_SIGN32_SHIFT;
		zero = !v;
		break;
	}
	default:
		return stall(e, t, "test ALU op not modeled");
	}
	ts = term(in->cond & TEST_COND_TERM_MASK, sign, and_comb);
	tz = term((in->cond >> TEST_COND_ZERO_SHIFT) & TEST_COND_TERM_MASK, zero, and_comb);
	t->p[in->pdst % USSE_PREDS] = and_comb ? ts && tz : ts || tz;
	if (in->has_dst && !wr(e, t, in->d, v))
		return stall(e, t, "test destination bank");
	return true;
}

/* usse_sim.py's f(): f32 bits to a double, denormals as zero */
static double testmask_f32(uint32_t b)
{
	float f;

	if (FIELD_GET(USSE_TM_F32_EXP_MASK, b) == USSE_TM_F32_EXP_VAL_ZERO)
		return (b & USSE_TM_F32_SIGN_FLAG) ? -0.0 : 0.0;
	memcpy(&f, &b, sizeof(f));
	return (double)f;
}

/*
 * A float test's a - b as the hardware has it: a float32, a denormal one zero. Measured through
 * Vulkan's comparison precision cases on the A31 (2026-12-29, vk8g): 0x1.000002p-126 and
 * 0x1.000000p-126, both normal, tested equal, and neither less than the other.
 */
static double test_result_f32(double r)
{
	const float f = (float)r;

	return isnormal(f) || isinf(f) || isnan(f) ? (double)f : 0.0;
}

/* testmask's sources and destination count bank r in pairs (MODE 3, no fmt) */
static bool testmask_read(struct sgxemu *e, struct sgxemu_task *t, uint32_t raw, uint32_t *v)
{
	unsigned int num = FIELD_GET(USSE_TM_OPND_NUM_MASK, raw);
	unsigned int bank = FIELD_GET(USSE_TM_OPND_BANK_MASK, raw);

	if (raw & USSE_TM_OPND_EXT_FLAG)
		return stall(e, t, "testmask source bank");
	switch (bank) {
	case 0:
		*v = t->r[(num * 2) % USSE_TEMPS];
		return true;
	case 1:
		*v = t->o[num % USSE_OUTPUTS];
		return true;
	case 2:
		*v = t->pa[num % USSE_TEMPS];
		return true;
	case 3:
		*v = e->sa[t->core][num % USSE_TEMPS];
		return true;
	}
	return stall(e, t, "testmask source bank");
}

static bool testmask_write(struct sgxemu *e, struct sgxemu_task *t, uint32_t raw, uint32_t v)
{
	unsigned int num = FIELD_GET(USSE_TM_OPND_NUM_MASK, raw);
	unsigned int bank = FIELD_GET(USSE_TM_DST_BANK_MASK, raw);

	switch (bank) {
	case 0:
		t->r[(num * 2) % USSE_TEMPS] = v;
		t->dirty |= sgxemu_task_dirty_r((num * 2) % USSE_TEMPS);
		return true;
	case 1:
		t->o[num % USSE_OUTPUTS] = v;
		t->dirty |= sgxemu_task_dirty_o(num % USSE_OUTPUTS);
		return true;
	case 2:
		t->pa[num % USSE_TEMPS] = v;
		t->dirty |= sgxemu_task_dirty_pa(num % USSE_TEMPS);
		return true;
	case 4:
		if (!sgxemu_sa_write_dropped(e, t))
			e->sa[t->core][num % USSE_TEMPS] = v;
		return true;
	}
	return stall(e, t, "testmask destination bank");
}

/*
 * A float test whose result is NaN (inf - inf): neither its sign nor its zero holds, and a term on
 * the sign fails whether it asks for the sign set or clear, so only "not zero" (NE) passes. Measured
 * through Vulkan's comparison precision cases on the A31, S4 and Fire (2026-12-29, vk8g): for two
 * equal infinities a - b tested LT, GE and EQ were all false. GUESS, the form: that it is the
 * result's NaN that the terms see, as the zero flag clear and the sign "unordered"; the other
 * conditions (LE, GT, NEG, POS) of a NaN are this rule's, not seen.
 */
static bool testmask_cond_nan(unsigned int cond)
{
	return cond == TEST_COND_VAL_NE;
}

static bool testmask_cond(unsigned int cond, bool sign, bool zero, bool *ok)
{
	*ok = true;
	switch (cond) {
	case TEST_COND_VAL_LE:
		return sign || zero;
	case TEST_COND_VAL_GE:
		return !sign || zero;
	case TEST_COND_VAL_NEG:
		return sign;
	case TEST_COND_VAL_POS:
		return !sign;
	case TEST_COND_VAL_EQ:
		return zero;
	case TEST_COND_VAL_NE:
		return !zero;
	case TEST_COND_VAL_LT:
		return sign && !zero;
	case TEST_COND_VAL_GT:
		return !sign && !zero;
	}
	*ok = false;
	return false;
}

/* usse_sim.py's test/testmask: only fadd/fsub write; integer/bitwise write nothing */
static bool testmask(struct sgxemu *e, struct sgxemu_task *t, const struct insn *in)
{
	uint32_t a, b, w;
	double x, y, r;
	bool sign, zero, pass, ok;

	if (in->alu != TEST_ALU_VAL_FADD && in->alu != TEST_ALU_VAL_FSUB)
		return true;
	if (in->fmt)
		return stall(e, t, "testmask with fmt is not modeled");
	if (!testmask_read(e, t, in->tm_s1, &a) || !testmask_read(e, t, in->tm_s2, &b))
		return false;
	x = testmask_f32(a);
	y = testmask_f32(b);
	r = test_result_f32(in->alu == TEST_ALU_VAL_FSUB ? x - y : x + y);
	sign = r < 0.0;
	zero = r == 0.0;
	pass = testmask_cond(in->cond, sign, zero, &ok);
	if (ok && isnan(r))
		pass = testmask_cond_nan(in->cond);
	if (!ok)
		return stall(e, t, "testmask condition not modeled");
	switch (in->ttype) {
	case USSE_TM_TYPE_VAL_BYTE:
		w = USSE_TM_TRUE_BYTE_RAW;
		break;
	case USSE_TM_TYPE_VAL_WORD:
		w = USSE_TM_TRUE_WORD_RAW;
		break;
	case USSE_TM_TYPE_VAL_DWORD:
		w = in->h12_15 == USSE_TM_H12_15_ONE_VAL ? USSE_TM_TRUE_ONE_RAW :
							   USSE_TM_TRUE_DWORD_RAW;
		break;
	default:
		return stall(e, t, "testmask type .tm3 is not modeled");
	}
	if (!pass)
		w = 0;
	return testmask_write(e, t, in->tm_d, w);
}

static bool integer(struct sgxemu *e, struct sgxemu_task *t, const struct insn *in)
{
	for (unsigned int i = 0; i <= in->rpt; i++) {
		uint32_t a, b, c, v;
		int64_t r = 0;

		if (!rd(e, t, step(in->s0, i), &a) || !rd(e, t, step(in->s1, i), &b) ||
		    !rd(e, t, step(in->s2, i), &c))
			return stall(e, t, "integer source bank");
		if (in->k == K_IMA32) {
			/* hardware: src0 x (src1's low half, zero-extended) + src2, the low word;
			 * .sgn changes nothing; h20: src0 x src1's high half, shifted up 16, + src2 */
			if (in->f12)
				v = (a * (b >> USSE_IMA32_HALF_SHIFT) << USSE_IMA32_HALF_SHIFT) +
				    (in->s2neg ? 0u - c : c);
			else
				v = a * (b & USSE_LO16_MASK) + (in->s2neg ? 0u - c : c);
			if (!wr(e, t, step(in->d, i), v))
				return stall(e, t, "integer destination bank");
			continue;
		}
		r = mul16(in->sgn, a, b);
		if (in->k == K_IMAE) {
			/* hardware: without t2=u32 the addend is src2's low half, zero-extended */
			v = (uint32_t)(r + (in->t2 == IMAE_T2_VAL_U32 ? c : c & USSE_LO16_MASK));
		} else {
			/* model: 16 bits, written sign- (sgn) or zero-extended */
			int32_t add = in->sgn ? s16(c) : (int32_t)(c & USSE_LO16_MASK);

			r += in->s2neg ? -add : add;
			v = in->sgn ? (uint32_t)(int32_t)(int16_t)r : (uint32_t)r & USSE_LO16_MASK;
		}
		if (!wr(e, t, step(in->d, i), v))
			return stall(e, t, "integer destination bank");
	}
	return true;
}

/* the MOE's increment for operand @k (SGXEMU_MOE_*): 1 until an smlsi sets them */
static int moe_inc(const struct sgxemu_task *t, unsigned int k)
{
	return t->moe_set ? t->moe_inc[k] : 1;
}

/* operand @o of iteration @i, stepped by @inc each */
static struct opnd step_by(struct opnd o, unsigned int i, int inc)
{
	if (o.bank != BANK_IMM)
		o.num = (uint32_t)((int64_t)o.num + (int64_t)i * inc);
	return o;
}

/*
 * Hardware (usse2-isa.md "Loads and stores from a pixel task", round 4): with moe the base,
 * the data and the destination step by the MOE's increments (smlsi; 1 each by default) and
 * the address is base + 4 off; without moe the address is base + 4 (off + 1 + i), a load's
 * base register is held (round 4: a repeated load reads through its one base register) and
 * its destination steps by 1 whatever smlsi set, and a store's base register and data step
 * by the MOE's src0 and src2 increments as with moe (round 5, C 2026-12-26 on the S4 and the A31: after
 * smlsi src0 0 the base was held, after src0 2 it stepped by two registers, after src2 0
 * both stores carried the first data register). h8 and h9 (USSE_LDST_PREINC_POS) as there.
 * A load without moe is one memory operation whatever its repeat; a store, or a load with
 * moe, one per iteration.
 */
static bool ldst_sub(struct sgxemu *e, struct sgxemu_task *t, const struct insn *in)
{
	bool ld = in->k == K_LD;
	uint32_t off, base, v = 0;

	if (in->rpt || in->preinc || in->postinc)
		return stall(e, t, "a byte or halfword ld/st with a repeat or an increment was not run");
	if (in->s1.bank != BANK_IMM)
		return stall(e, t, "a byte or halfword ld/st with a register offset was not run");
	if (!rd(e, t, in->s1, &off) || !rd(e, t, in->s0, &base))
		return stall(e, t, "ld/st address bank");
	if (!sgxemu_usse_mem_op(e, t))
		return false;
	if (!ld && !rd(e, t, in->s2, &v))
		return stall(e, t, "store data bank");
	if (!sgxemu_usse_sub_access(e, t, ld, base, off, in->moe, in->size, &v))
		return false;
	if (ld && !wr(e, t, in->d, v))
		return stall(e, t, "load destination bank");
	return true;
}

/*
 * ld.a.q (LD_SIZE_VAL_Q): two dwords at base + n bytes with [moe], base + 8 + n without, into d
 * and d + 1; one memory operation
 */
static bool ld_pair(struct sgxemu *e, struct sgxemu_task *t, const struct insn *in)
{
	uint32_t off, base, addr;
	uint8_t buf[LD_QWORD_BYTES];

	if (in->rpt || in->preinc || in->postinc)
		return stall(e, t, "a two-dword ld with a repeat or an increment was not run");
	if (in->s1.bank != BANK_IMM)
		return stall(e, t, "a two-dword ld with a register offset was not run");
	if (in->d.bank != BANK_R && in->d.bank != BANK_PA)
		return stall(e, t, "a two-dword ld outside r and pa was not run");
	if (t->moe_off_on)
		return stall(e, t, "a two-dword ld under the MOE's offsets was not run");
	if (!rd(e, t, in->s1, &off) || !rd(e, t, in->s0, &base))
		return stall(e, t, "ld/st address bank");
	if (!mem_op(e, t))
		return false;
	addr = base + off + (in->moe ? 0 : LD_QWORD_NO_MOE_BYTES);
	if (sgxemu_mmu_read(e, t->core, task_req(t), SGX544_BIF_REQ_USSE_DATA_SHIFT, addr, buf,
			    sizeof(buf)))
		return stall(e, t, "load fault");
	for (unsigned int k = 0; k < LD_QWORD_BYTES / LD_DWORD_BYTES; k++) {
		const uint8_t *b = buf + k * LD_DWORD_BYTES;
		uint32_t v = (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 |
			     (uint32_t)b[3] << 24;

		if (!wr(e, t, step_by(in->d, k, 1), v))
			return stall(e, t, "load destination bank");
	}
	return true;
}

/* mem_op(), for the code cache's handler of ldst_sub()'s forms */
bool sgxemu_usse_mem_op(struct sgxemu *e, struct sgxemu_task *t)
{
	return mem_op(e, t);
}

/*
 * ldst_sub()'s access, after its memory operation is counted and its operands read (the code
 * cache's handler shares it): the address from @base, @off and @moe, then a load of @size
 * bytes into *@v or a store of *@v's low @size bytes; false (the task stopped) on a fault
 */
bool sgxemu_usse_sub_access(struct sgxemu *e, struct sgxemu_task *t, bool ld, uint32_t base,
			    uint32_t off, bool moe, unsigned int size, uint32_t *v)
{
	uint32_t addr = base + (off + (moe ? 0 : LD_SUBWORD_NO_MOE_UNITS)) * size;
	uint8_t buf[LD_DWORD_BYTES] = { 0 };

	if (ld) {
		if (sgxemu_mmu_read(e, t->core, task_req(t), SGX544_BIF_REQ_USSE_DATA_SHIFT, addr, buf,
				    size))
			return stall(e, t, "load fault");
		*v = 0;
		for (unsigned int i = 0; i < size; i++)
			*v |= (uint32_t)buf[i] << (USSE_BYTE_BITS * i);
		return true;
	}
	for (unsigned int i = 0; i < size; i++)
		buf[i] = (uint8_t)(*v >> (USSE_BYTE_BITS * i));
	if (sgxemu_mmu_write(e, t->core, task_req(t), SGX544_BIF_REQ_USSE_DATA_SHIFT, addr, buf, size))
		return stall(e, t, "store fault");
	return true;
}

/*
 * The MOE's operand offsets (USSE_MOE_OP_VAL_*) on a [moe] ld/st or a limm, into @out: false
 * (the task stopped) where the hardware never ran the form
 */
static bool moe_offsets(struct sgxemu *e, struct sgxemu_task *t, const struct insn *in,
			struct insn *out)
{
	const int16_t *o = t->moe_off;

	*out = *in;
	if (!t->moe_off_on)
		return true;
	if (in->k == K_LIMM) {
		if (!o[SGXEMU_MOE_DST])
			return true;
		if (in->d.bank != BANK_R)
			return stall(e, t, "an MOE destination offset on a limm outside r was not run");
		out->d.num += o[SGXEMU_MOE_DST];
		return true;
	}
	if (!in->moe)
		return stall(e, t, "the MOE's offsets on an ld/st without [moe] were not run");
	if (in->rpt)
		return stall(e, t, "the MOE's offsets on a repeated ld/st were not run");
	if (o[SGXEMU_MOE_SRC0] || (o[SGXEMU_MOE_SRC1] && in->s1.bank != BANK_IMM))
		return stall(e, t, "an MOE offset on an ld/st's base or register offset was not run");
	if (in->k == K_LD && o[SGXEMU_MOE_DST]) {
		if (in->d.bank != BANK_R)
			return stall(e, t, "an MOE destination offset outside r was not run");
		out->d.num += o[SGXEMU_MOE_DST];
	}
	if (in->k == K_ST && o[SGXEMU_MOE_SRC2]) {
		if (in->s2.bank != BANK_R)
			return stall(e, t, "an MOE data offset outside r was not run");
		out->s2.num += o[SGXEMU_MOE_SRC2];
	}
	return true;
}

/* an `l` dword load or store (LD_AM_VAL_L) */
static bool ld_local(struct sgxemu *e, struct sgxemu_task *t, const struct insn *in)
{
	uint32_t base, off, v, addr;
	uint8_t buf[LD_DWORD_BYTES];
	unsigned int slot = t->quad ? t->quad_idx : 0;

	if (in->s1.bank == BANK_IMM)
		return stall(e, t, "an `l` load or store with an immediate offset (not modeled)");
	if (!rd(e, t, in->s0, &base) || !rd(e, t, in->s1, &off))
		return stall(e, t, "ld/st address bank");
	addr = base + slot * (off >> LD_LOCAL_SLOT_SHIFT) + (off & LD_LOCAL_BYTE_MASK);
	if (!mem_op(e, t))
		return false;
	if (in->k == K_LD) {
		if (sgxemu_mmu_read(e, t->core, task_req(t), SGX544_BIF_REQ_USSE_DATA_SHIFT, addr, buf,
				    sizeof(buf)))
			return stall(e, t, "load fault");
		v = (uint32_t)buf[0] | (uint32_t)buf[1] << 8 | (uint32_t)buf[2] << 16 |
		    (uint32_t)buf[3] << 24;
		return wr(e, t, in->d, v) || stall(e, t, "load destination bank");
	}
	if (!rd(e, t, in->s2, &v))
		return stall(e, t, "store data bank");
	buf[0] = (uint8_t)v;
	buf[1] = (uint8_t)(v >> 8);
	buf[2] = (uint8_t)(v >> 16);
	buf[3] = (uint8_t)(v >> 24);
	if (sgxemu_mmu_write(e, t->core, task_req(t), SGX544_BIF_REQ_USSE_DATA_SHIFT, addr, buf,
			     sizeof(buf)))
		return stall(e, t, "store fault");
	return true;
}

static bool ldst(struct sgxemu *e, struct sgxemu_task *t, const struct insn *in)
{
	bool ld = in->k == K_LD;
	int inc_base = ld && !in->moe ? 0 : moe_inc(t, SGXEMU_MOE_SRC0);
	int inc_data = ld ? (in->moe ? moe_inc(t, SGXEMU_MOE_DST) : 1) :
			    moe_inc(t, SGXEMU_MOE_SRC2);
	bool wback = in->preinc || in->postinc;
	struct opnd last = in->s0;
	uint32_t off;

	if (in->local)
		return ld_local(e, t, in);
	if (in->size == LD_QWORD_BYTES)
		return ld_pair(e, t, in);
	if (in->size != LD_DWORD_BYTES)
		return ldst_sub(e, t, in);
	if (!rd(e, t, in->s1, &off))
		return stall(e, t, "ld/st address bank");
	if (ld && !in->moe && !mem_op(e, t))
		return false;
	for (unsigned int i = 0; i <= in->rpt; i++) {
		struct opnd bo = step_by(in->s0, i, inc_base);
		uint32_t base, addr, v;
		uint8_t buf[4];

		if (!rd(e, t, bo, &base))
			return stall(e, t, "ld/st address bank");
		if (in->moe)
			addr = in->postinc ? base : base + 4 * off;
		else
			addr = base + 4 * (off + i + (in->postinc ? 0 : 1));
		if ((!ld || in->moe) && !mem_op(e, t))
			return false;
		if (ld) {
			if (sgxemu_mmu_read(e, t->core, task_req(t), SGX544_BIF_REQ_USSE_DATA_SHIFT, addr,
					    buf, sizeof(buf)))
				return stall(e, t, "load fault");
			v = (uint32_t)buf[0] | (uint32_t)buf[1] << 8 | (uint32_t)buf[2] << 16 |
			    (uint32_t)buf[3] << 24;
			if (!wr(e, t, step_by(in->d, i, inc_data), v))
				return stall(e, t, "load destination bank");
		} else {
			if (!rd(e, t, step_by(in->s2, i, inc_data), &v))
				return stall(e, t, "store data bank");
			buf[0] = (uint8_t)v;
			buf[1] = (uint8_t)(v >> 8);
			buf[2] = (uint8_t)(v >> 16);
			buf[3] = (uint8_t)(v >> 24);
			if (sgxemu_mmu_write(e, t->core, task_req(t), SGX544_BIF_REQ_USSE_DATA_SHIFT,
					     addr, buf, sizeof(buf)))
				return stall(e, t, "store fault");
		}
		if (wback && in->moe && !wr(e, t, bo, base + 4 * off))
			return stall(e, t, "ld/st base write-back bank");
		last = bo;
	}
	if (wback && !in->moe) {
		uint32_t base;

		if (!rd(e, t, last, &base) || !wr(e, t, last, base + 4 * (in->rpt + 1)))
			return stall(e, t, "ld/st base write-back bank");
	}
	return true;
}

/* the kinds that run while the MOE's offsets are not zero: no register operand, or moe_offsets()'s */
static bool moe_offsets_run(enum kind k)
{
	switch (k) {
	case K_LD: case K_ST: case K_LIMM: case K_NOP: case K_WDF: case K_IDF: case K_FA44:
	case K_PHAS: case K_PHAS_END: case K_BR: case K_BA: case K_LAPC: case K_SUSPEND:
	case K_LOCK: case K_SMOA: case K_SMR: case K_SMBO: case K_IMO: case K_SMLSI: case K_STOP:
	case K_VIS_NOP:
		return true;
	default:
		return false;
	}
}

/*
 * lock #n (USSE_LOCK_RAW): false (the task stopped) when n is held by any task but a sibling
 * of this pixel task's quad that has not passed this word yet: on the hardware it waits for a
 * release, and in the model no task that could make one is still running
 */
static bool lock_take(struct sgxemu *e, struct sgxemu_task *t, unsigned int n)
{
	uint32_t bit = BIT(n), me = t->quad ? BIT(t->quad_idx) : 0;

	if (!(e->locks_held & bit)) {
		e->locks_held |= bit;
		e->lock_quad[n] = t->quad ? t->quad->serial : 0;
		e->lock_tasks[n] = me;
		return true;
	}
	if (t->quad && e->lock_quad[n] == t->quad->serial && !(e->lock_tasks[n] & me)) {
		e->lock_tasks[n] |= me;
		return true;
	}
	return stall(e, t, "a lock already held (by this task, or one that ended holding it): the "
			   "hardware waits for a release that no running task will make");
}

static void lock_release(struct sgxemu *e, unsigned int n)
{
	e->locks_held &= ~BIT(n);
	e->lock_quad[n] = 0;
	e->lock_tasks[n] = 0;
}

bool sgxemu_usse_lock_op(struct sgxemu *e, struct sgxemu_task *t, unsigned int n, bool release)
{
	if (!release)
		return lock_take(e, t, n);
	lock_release(e, n);
	return true;
}

/* smoa / smbo set the MOE's offsets, imo adds to them (USSE_MOE_OP_VAL_*) */
static void moe_offsets_set(struct sgxemu_task *t, const struct insn *in)
{
	t->moe_off_on = false;
	for (unsigned int k = 0; k < SGXEMU_MOE_OPERANDS; k++) {
		if (in->k == K_IMO)
			t->moe_off[k] = (int16_t)(t->moe_off[k] + in->moe_val[k]);
		else
			t->moe_off[k] = in->moe_val[k];
		if (t->moe_off[k])
			t->moe_off_on = true;
	}
}

/* the four bytes of @v, byte 0 the lowest */
static void bytes_of(uint32_t v, unsigned int b[USSE_BYTES_PER_DWORD])
{
	for (unsigned int i = 0; i < USSE_BYTES_PER_DWORD; i++)
		b[i] = (v >> (USSE_BYTE_BITS * i)) & USSE_BYTE_MASK;
}

/* ima8, adif, adifsum (USSE_BYTEOPS_*) */
static bool byteop(struct sgxemu *e, struct sgxemu_task *t, const struct insn *in)
{
	unsigned int x[USSE_BYTES_PER_DWORD], y[USSE_BYTES_PER_DWORD], z[USSE_BYTES_PER_DWORD];
	uint32_t a = 0, b, c, v = 0;

	if ((in->k != K_ADIF && !rd(e, t, in->s0, &a)) || !rd(e, t, in->s1, &b) ||
	    !rd(e, t, in->s2, &c))
		return stall(e, t, "byte-class source bank");
	bytes_of(a, x);
	bytes_of(b, y);
	bytes_of(c, z);
	for (unsigned int i = 0; i < USSE_BYTES_PER_DWORD; i++) {
		unsigned int r;

		switch (in->k) {
		case K_IMA8:
			r = x[i] + y[i] * z[i];
			if (r > USSE_BYTE_MASK)
				return stall(e, t, "an ima8 byte past 255 was not run");
			v |= r << (USSE_BYTE_BITS * i);
			break;
		case K_ADIF:
			r = y[i] > z[i] ? y[i] - z[i] : z[i] - y[i];
			v |= r << (USSE_BYTE_BITS * i);
			break;
		default:
			v += y[i] > z[i] ? y[i] - z[i] : z[i] - y[i];
			break;
		}
	}
	if (in->k == K_ADIFSUM)
		v += a & USSE_ADIFSUM_SRC0_MASK;
	if (!wr(e, t, in->d, v))
		return stall(e, t, "byte-class destination bank");
	return true;
}

/* rlp (USSE_RLP_*): src1 << 1 with pN in bit 0, a register a repeat */
static bool rlp(struct sgxemu *e, struct sgxemu_task *t, const struct insn *in)
{
	if (t->p[in->pdst % USSE_PREDS])
		return stall(e, t, "an rlp with its predicate set was not run");
	for (unsigned int i = 0; i <= in->rpt; i++) {
		uint32_t x;

		if (!rd(e, t, step(in->s1, i), &x))
			return stall(e, t, "rlp source bank");
		if (!wr(e, t, step(in->d, i), x << 1))
			return stall(e, t, "rlp destination bank");
	}
	return true;
}

/* Run one instruction; false when the task ended or stalled (e->task_live says which). */
static bool exec_insn(struct sgxemu *e, struct sgxemu_task *t, uint64_t w, const struct insn *dec)
{
	uint32_t next = t->pc + USSE_INSN_BYTES, a, c, idx;
	bool bad = false;
	struct insn in = *dec;

	e->stats.insns++;
	sgxemu_time_word(t, sgxemu_usse2_time_flags(w));
	if (e->trace & SGXEMU_TRACE_INSNS_FLAG) {
		char text[USSE_TEXT_BYTES];

		sgxemu_usse2_format((uint32_t)w, (uint32_t)(w >> 32), text, sizeof(text));
		sgxemu_logf(e, SGXEMU_TRACE_INSNS_FLAG, "%08x: %s  ; %08x %08x", t->pc, text,
			    (uint32_t)w, (uint32_t)(w >> 32));
	}
	if (t->moe_off_on && !moe_offsets_run(in.k))
		return stall(e, t, "the MOE's offsets (smoa, smbo, imo) on this instruction were not run");
	if (in.k == K_UNKNOWN) {
		/* the float, vector and sample classes (usse2_float.c) */
		int f = sgxemu_usse2_float_exec(e, t, w);

		if (f == SGXEMU_FLOAT_RAN) {
			t->pc = next;
			return true;
		}
		if (f == SGXEMU_FLOAT_ENDED)
			return false;
		if (f == SGXEMU_FLOAT_FAILED)
			return stall(e, t, "a float-class instruction the model can't run");
		/* the lowp classes (usse2_lowp.c) */
		f = sgxemu_usse2_lowp_exec(e, t, w);
		if (f == SGXEMU_LOWP_RAN) {
			t->pc = next;
			return true;
		}
		if (f == SGXEMU_LOWP_ENDED)
			return false;
		if (f == SGXEMU_LOWP_FAILED)
			return stall(e, t, "a lowp-class instruction the model can't run");
		e->stats.unknown_insns++;
		sgxemu_fail(e, "unknown instruction %08x %08x at 0x%08x", (uint32_t)w,
			    (uint32_t)(w >> 32), t->pc);
		return stall(e, t, "unknown instruction");
	}
	/* atst8's predicate is its kill test, not a skip; depthf's is handled in its case */
	bool holds = pred_ok(t, in.pred, &bad);

	if (bad && in.k != K_ATST8 && in.k != K_DEPTHF)
		return stall(e, t, "predicate pn is not modeled");
	if (in.pred && (in.k == K_BR || in.k == K_BA || in.k == K_LAPC))
		holds = sgxemu_branch_taken(t, holds);
	if (in.k != K_ATST8 && in.k != K_DEPTHF && !holds) {
		t->pc = next;
		return true;
	}
	switch (in.k) {
	case K_UNKNOWN:
		break;
	case K_FA44:
		t->ran_fa44 = true;
		break;
	case K_IDF:
	case K_WDF:
		/* memory is in order in the model: nothing to wait for */
		break;
	case K_LIMM:
		if (!moe_offsets(e, t, dec, &in))
			return false;
		if (!wr(e, t, in.d, in.imm))
			return stall(e, t, "limm destination bank");
		if (in.end)
			return false;
		break;
	case K_BITWISE:
		for (unsigned int i = 0; i <= in.rpt; i++) {
			uint32_t x, y;

			if (!rd(e, t, step(in.s1, i), &x) || !rd(e, t, step(in.s2, i), &y))
				return stall(e, t, "bitwise source bank");
			if (in.s2.bank == BANK_IMM)
				y = rotl(y, in.rot);
			if (in.inv)
				y = ~y;
			if (!wr(e, t, step(in.d, i), bitwise(in.bw, x, y)))
				return stall(e, t, "bitwise destination bank");
		}
		/* model: h18 ends the task (the clear program ends on it, sgx544_clear_program) */
		if (in.end)
			return false;
		break;
	case K_TEST:
		if (!test(e, t, &in))
			return false;
		break;
	case K_TESTMASK:
		if (!testmask(e, t, &in))
			return false;
		break;
	case K_IMAE:
	case K_IMA16:
	case K_IMA32:
		if (!integer(e, t, &in))
			return false;
		break;
	case K_LD:
	case K_ST:
		/* hardware: a store with skipinv does nothing in an instance that isn't valid
		 * (usse2-isa.md "Loads and stores from a pixel task"); model: a quad's uncovered
		 * pixels are such, their loads harmless */
		if (in.k == K_ST && in.skipinv && t->quad && !t->quad->covered[t->quad_idx])
			break;
		if (!moe_offsets(e, t, dec, &in) || !ldst(e, t, &in))
			return false;
		break;
	case K_IMA8:
	case K_ADIF:
	case K_ADIFSUM:
		if (!byteop(e, t, &in))
			return false;
		break;
	case K_RLP:
		if (!rlp(e, t, &in))
			return false;
		break;
	case K_LOCK:
		if (in.release)
			lock_release(e, in.imm);
		else if (!lock_take(e, t, in.imm))
			return false;
		break;
	case K_SMOA:
	case K_SMBO:
	case K_IMO:
		if (in.moe_bad)
			return stall(e, t, "an MOE offset value or mode that was not run");
		moe_offsets_set(t, &in);
		break;
	case K_SMR:
		/* hardware: no effect seen (2 in v0, v2 or v3; 1 in v3 on the A31, S4 and Fire) */
		break;
	case K_STOP:
		return stall(e, t, in.stop_why);
	case K_VIS_NOP:
		if (in.end)
			return stall(e, t, "a visibility op other than atst8 and depthf with [end]: the "
					   "hardware's job timed out");
		break;
	case K_BR:
		/* hardware: relative to the branch, in instructions */
		if (in.link)
			t->link = next;
		next = t->pc + (uint32_t)in.target * USSE_INSN_BYTES;
		break;
	case K_BA:
		/* open: whether ba counts from the code window or the program; the model takes the window */
		if (in.link)
			t->link = next;
		next = t->code_base + (uint32_t)in.target * USSE_INSN_BYTES;
		break;
	case K_LAPC:
		next = t->link;
		break;
	case K_SETL:
		/* hardware: the value is an instruction index from the code base */
		if (!rd(e, t, in.s1, &a))
			return stall(e, t, "setl source");
		t->link = t->code_base + a * USSE_INSN_BYTES;
		break;
	case K_SAVL:
		if (!wr(e, t, in.d, (t->link - t->code_base) / USSE_INSN_BYTES))
			return stall(e, t, "savl destination");
		break;
	case K_SUSPEND:
		/* hardware (round 4): again from the first instruction, the temporaries kept and
		 * the limited tasks' ten operations not counted against it */
		t->suspended = true;
		e->stats.suspends++;
		if (t->limited)
			e->limited_ops = 0;
		next = t->entry;
		break;
	case K_NOP:
		if (in.end)
			return false;
		break;
	case K_PHAS_END:
		return false;
	case K_PHAS:
		/* phase 0's opening word: where a kept pixel's phase 1 starts */
		t->phase1 = t->code_base + in.imm * USSE_INSN_BYTES;
		t->has_phase1 = true;
		break;
	case K_ATST8: {
		/* the kill (hardware; usse2-isa.md, the two-phase discard): a pixel whose
		 * predicate is false is killed; [end] ends phase 0, and a kept pixel goes on at
		 * phase 1. model: the atst8's depth and alpha sources are not read, and every
		 * register survives the phase change */
		bool keep = pred_ok(t, in.pred, &bad);
		uint32_t v;

		if (bad)
			return stall(e, t, "atst8 predicate");
		if (!keep) {
			t->killed = true;
			return false;
		}
		if (!rd(e, t, in.s0, &v) || !wr(e, t, in.d, v))
			return stall(e, t, "atst8 operands");
		if (!in.end)
			break;
		if (!t->has_phase1)
			return stall(e, t, "atst8 ends phase 0, but no phas.i named phase 1");
		next = t->phase1;
		break;
	}
	case K_DEPTHF: {
		/* the pixel's depth from a pa register (hardware, A31 2026-12-27; USSE_DEPTHF_*):
		 * sgx544_3d.c writes it under ISP pass type 5 or 4. A false predicate kills the
		 * pixel as atst8's does, and [end] ends phase 0 as atst8's does. model: the sa
		 * words are not read (only the kill's were run) and every register survives the
		 * phase change */
		bool on = pred_ok(t, in.pred, &bad);
		uint32_t v;

		if (bad)
			return stall(e, t, "depthf predicate");
		if (!on) {
			t->killed = true;
			return false;
		}
		if (!rd(e, t, in.s0, &v))
			return stall(e, t, "depthf operand");
		t->depth_out = true;
		t->depth_raw = v;
		if (!in.end)
			break;
		if (!t->has_phase1)
			return stall(e, t, "depthf ends phase 0, but no phas.i named phase 1");
		next = t->phase1;
		break;
	}
	case K_SMLSI:
		/* model: the swizzle mode and the limits are not run */
		if (in.moe_unmodeled)
			return stall(e, t, "smlsi with a swizzle or a limit");
		t->moe_set = true;
		memcpy(t->moe_inc, in.moe_inc, sizeof(t->moe_inc));
		break;
	case K_LDR:
		if (in.ldr_reg) {
			if (!rd(e, t, in.s2, &a))
				return stall(e, t, "ldr index");
			idx = a;
		} else {
			idx = in.imm;
		}
		if (!wr(e, t, in.d, sgxemu_window_read(e, idx * 4, true)))
			return stall(e, t, "ldr destination");
		break;
	case K_STR:
		if (!rd(e, t, in.s1, &a))
			return stall(e, t, "str source");
		idx = in.imm;
		if (in.ldr_reg && !rd(e, t, in.s2, &idx))
			return stall(e, t, "str index");
		sgxemu_window_write(e, idx * 4, a, true);
		break;
	case K_EMIT:
		if (in.tgt == EMIT_TGT_VAL_T0) {
			uint32_t s[SGXEMU_EMIT_REGS];

			for (unsigned int i = 0; i < SGXEMU_EMIT_REGS; i++)
				if (!rd(e, t, step(in.s0, i), &s[i]))
					return stall(e, t, "emit source bank");
			if (!t->pix || !sgxemu_3d_emit(e, t, in.emit_l, s))
				return stall(e, t, "emit.t0 of a form the model doesn't run");
			if (in.end)
				return false;
			break;
		}
		if (in.tgt == EMIT_TGT_VAL_T1) {
			if (!t->ta || !sgxemu_ta_emit(e, t))
				return stall(e, t, "emit.t1 outside a TA task");
			if (in.end)
				return false;
			break;
		}
		if (t->pix)
			return stall(e, t, "a 3D task's emit.t2");
		if (in.tgt != EMIT_TGT_VAL_T2 || !in.f12 || !in.f13)
			return stall(e, t, "emit form not modeled (only the PDS start)");
		if (in.s0.bank != BANK_R || in.s1.bank != BANK_R || in.s2.bank != BANK_R)
			return stall(e, t, "emit.t2 operand bank (only temporaries, in pairs)");
		{
			uint32_t third;
			struct opnd o0 = in.s0, o1 = in.s1, o2 = in.s2;

			o0.num *= USSE_EMIT_PAIR_REGS;
			o1.num *= USSE_EMIT_PAIR_REGS;
			o2.num *= USSE_EMIT_PAIR_REGS;
			if (!rd(e, t, o0, &a) || !rd(e, t, o1, &c) || !rd(e, t, o2, &third))
				return stall(e, t, "emit source bank");
			sgxemu_edm_emit(e, c << EMIT_PDS_ADDR_SHIFT, a, third,
					B(w, USSE_EMIT_SA_POS) ? SGXEMU_PDS_RUN_SA_FLAG : 0);
		}
		if (in.end)
			return false;
		break;
	}
	t->pc = next;
	return true;
}

static bool exec(struct sgxemu *e, struct sgxemu_task *t, uint64_t w)
{
	struct insn in;

	decode(w, &in);
	return exec_insn(e, t, w, &in);
}

unsigned int sgxemu_usse_emit_data_words(uint32_t ctrl)
{
	return FIELD_GET(EMIT_CTRL_DATA_ROWS_MASK, ctrl) * EMIT_PDS_ROW_WORDS;
}

bool sgxemu_usse_step(struct sgxemu *e, uint64_t *budget)
{
	struct sgxemu_task *t = &e->task;

	if (e->p->isa == SGXEMU_ISA_USSE1)
		return e->jit ? sgxemu_jit_usse_step(e, budget) : sgxemu_usse1_step(e, budget);
	if (e->jit)
		return sgxemu_jit_usse_step(e, budget);
	while (*budget && e->task_live) {
		uint8_t b[USSE_INSN_BYTES];
		uint64_t w = 0;

		if (sgxemu_mmu_read(e, t->core, task_req(t), SGX544_BIF_REQ_USSE_CODE_SHIFT, t->pc, b,
				    sizeof(b)))
			return stall(e, t, "instruction fetch fault");
		for (int i = USSE_INSN_BYTES - 1; i >= 0; i--)
			w = w << 8 | b[i];
		(*budget)--;
		if (!exec(e, t, w))
			return false;
	}
	return true;
}

int sgxemu_usse_task_step(struct sgxemu *e, struct sgxemu_task *t)
{
	uint8_t b[USSE_INSN_BYTES];
	uint64_t w = 0;

	if (e->p->isa == SGXEMU_ISA_USSE1) {
		int r = e->jit ? sgxemu_jit_task_step(e, t) : SGXEMU_JIT_NOT_CACHED;

		return r != SGXEMU_JIT_NOT_CACHED ? r : sgxemu_usse1_task_step(e, t);
	}
	if (e->jit) {
		int r = sgxemu_jit_task_step(e, t);

		if (r != SGXEMU_JIT_NOT_CACHED)
			return r;
	}
	if (sgxemu_mmu_read(e, t->core, task_req(t), SGX544_BIF_REQ_USSE_CODE_SHIFT, t->pc, b,
			    sizeof(b))) {
		stall(e, t, "instruction fetch fault");
		return SGXEMU_TASK_STEP_FAILED;
	}
	for (int i = USSE_INSN_BYTES - 1; i >= 0; i--)
		w = w << 8 | b[i];
	if (exec(e, t, w))
		return SGXEMU_TASK_STEP_RUNNING;
	return t->failed ? SGXEMU_TASK_STEP_FAILED : SGXEMU_TASK_STEP_ENDED;
}

bool sgxemu_usse_run(struct sgxemu *e, struct sgxemu_task *t, uint64_t budget)
{
	if (e->p->isa == SGXEMU_ISA_USSE1)
		return e->jit ? sgxemu_jit_run(e, t, budget) : sgxemu_usse1_run(e, t, budget);
	if (e->jit)
		return sgxemu_jit_run(e, t, budget);
	while (budget--) {
		uint8_t b[USSE_INSN_BYTES];
		uint64_t w = 0;

		if (sgxemu_mmu_read(e, t->core, task_req(t), SGX544_BIF_REQ_USSE_CODE_SHIFT, t->pc, b,
				    sizeof(b)))
			return stall(e, t, "instruction fetch fault");
		for (int i = USSE_INSN_BYTES - 1; i >= 0; i--)
			w = w << 8 | b[i];
		if (!exec(e, t, w))
			return !t->failed;
	}
	return stall(e, t, "ran past the instruction budget");
}

/* ---- for the JIT (usse2_jit.c) ------------------------------------------- */

bool sgxemu_usse_exec(struct sgxemu *e, struct sgxemu_task *t, uint64_t w)
{
	return exec(e, t, w);
}

size_t sgxemu_usse_insn_bytes(void)
{
	return sizeof(struct insn);
}

bool sgxemu_usse_predecode(uint64_t w, void *dec)
{
	decode(w, dec);
	return ((struct insn *)dec)->k != K_UNKNOWN;
}

bool sgxemu_usse_exec_predecoded(struct sgxemu *e, struct sgxemu_task *t, uint64_t w, const void *dec)
{
	return exec_insn(e, t, w, dec);
}

int sgxemu_usse_fetch_exec(struct sgxemu *e, struct sgxemu_task *t, uint64_t *budget)
{
	uint8_t b[USSE_INSN_BYTES];
	uint64_t w = 0;

	if (sgxemu_mmu_read(e, t->core, task_req(t), SGX544_BIF_REQ_USSE_CODE_SHIFT, t->pc, b,
			    sizeof(b))) {
		stall(e, t, "instruction fetch fault");
		return SGXEMU_USSE_FETCH_FAULT;
	}
	for (int i = USSE_INSN_BYTES - 1; i >= 0; i--)
		w = w << 8 | b[i];
	if (budget)
		(*budget)--;
	return exec(e, t, w) ? SGXEMU_USSE_FETCH_RAN : SGXEMU_USSE_FETCH_STOPPED;
}

bool sgxemu_usse_stall(struct sgxemu *e, struct sgxemu_task *t, const char *why)
{
	return stall(e, t, why);
}

/* the form of a word of usse2.c's own classes, for the JIT's own handlers */
bool sgxemu_usse_describe(uint64_t w, struct sgxemu_usse_form *f)
{
	static const uint8_t banks[] = {
		[BANK_R] = SGXEMU_USSE_BANK_R, [BANK_O] = SGXEMU_USSE_BANK_O,
		[BANK_PA] = SGXEMU_USSE_BANK_PA, [BANK_SA] = SGXEMU_USSE_BANK_SA,
		[BANK_IX] = SGXEMU_USSE_BANK_OTHER, [BANK_C] = SGXEMU_USSE_BANK_OTHER,
		[BANK_IMM] = SGXEMU_USSE_BANK_IMM, [BANK_I] = SGXEMU_USSE_BANK_OTHER,
		[BANK_NONE] = SGXEMU_USSE_BANK_OTHER, [BANK_IDX] = SGXEMU_USSE_BANK_OTHER,
	};
	static const uint8_t ops[] = {
		[BW_AND] = SGXEMU_USSE_BW_AND, [BW_OR] = SGXEMU_USSE_BW_OR,
		[BW_XOR] = SGXEMU_USSE_BW_XOR, [BW_SHL] = SGXEMU_USSE_BW_SHL,
		[BW_ROL] = SGXEMU_USSE_BW_ROL, [BW_SHR] = SGXEMU_USSE_BW_SHR,
		[BW_ASR] = SGXEMU_USSE_BW_ASR, [BW_NONE] = SGXEMU_USSE_BW_NONE,
	};
	static const uint8_t kinds[K_KINDS] = {
		[K_LIMM] = SGXEMU_USSE_FORM_LIMM, [K_BITWISE] = SGXEMU_USSE_FORM_BITWISE,
		[K_NOP] = SGXEMU_USSE_FORM_NOP, [K_WDF] = SGXEMU_USSE_FORM_WDF,
		[K_IDF] = SGXEMU_USSE_FORM_IDF, [K_FA44] = SGXEMU_USSE_FORM_FA44,
		[K_PHAS] = SGXEMU_USSE_FORM_PHAS, [K_BR] = SGXEMU_USSE_FORM_BR,
		[K_BA] = SGXEMU_USSE_FORM_BA, [K_LAPC] = SGXEMU_USSE_FORM_LAPC,
		[K_ATST8] = SGXEMU_USSE_FORM_OTHER, [K_DEPTHF] = SGXEMU_USSE_FORM_DEPTHF,
		[K_LOCK] = SGXEMU_USSE_FORM_LOCK, [K_SMOA] = SGXEMU_USSE_FORM_MOE_SET,
		[K_SMBO] = SGXEMU_USSE_FORM_MOE_SET, [K_IMO] = SGXEMU_USSE_FORM_MOE_ADD,
		[K_SMR] = SGXEMU_USSE_FORM_SMR, [K_VIS_NOP] = SGXEMU_USSE_FORM_VIS_NOP,
		[K_LD] = SGXEMU_USSE_FORM_LD, [K_ST] = SGXEMU_USSE_FORM_ST,
		[K_IMA8] = SGXEMU_USSE_FORM_IMA8, [K_ADIF] = SGXEMU_USSE_FORM_ADIF,
		[K_ADIFSUM] = SGXEMU_USSE_FORM_ADIFSUM, [K_RLP] = SGXEMU_USSE_FORM_RLP,
	};
	struct insn in;

	decode(w, &in);
	memset(f, 0, sizeof(*f));
	f->kind = kinds[in.k];
	f->pred = (uint8_t)in.pred;
	f->op = ops[in.bw];
	f->d = (struct sgxemu_usse_opnd){ banks[in.d.bank], in.d.num };
	f->s1 = (struct sgxemu_usse_opnd){ banks[in.s1.bank], in.s1.num };
	f->s2 = (struct sgxemu_usse_opnd){ banks[in.s2.bank], in.s2.num };
	f->imm = in.imm;
	f->target = in.target;
	f->rpt = (uint8_t)in.rpt;
	f->rot = (uint8_t)in.rot;
	f->inv = in.inv;
	f->link = in.link;
	f->end = in.end;
	f->s0 = (struct sgxemu_usse_opnd){ banks[in.s0.bank], in.s0.num };
	f->release = in.release;
	f->pdst = (uint8_t)in.pdst;
	f->size = (uint8_t)in.size;
	f->moe = in.moe;
	f->preinc = in.preinc;
	f->skipinv = in.skipinv;
	f->postinc = in.postinc;
	f->moe_bad = in.moe_bad;
	memcpy(f->moe_val, in.moe_val, sizeof(f->moe_val));
	f->moe_runs = moe_offsets_run(in.k);
	return f->kind != SGXEMU_USSE_FORM_OTHER;
}
