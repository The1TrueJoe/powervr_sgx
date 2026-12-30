// SPDX-License-Identifier: MIT
/* Copyright © 2026 Andrew Haines */

/*
 * The code cache's x86-64 back end (usse2_jit_x86.h). The functions it writes keep the
 * device in rbx, the task in r12 and the task's core's row of secondary attributes in
 * r13, and use eax, ecx and edx for the values. Only integer instructions are written:
 * the float words are calls of their handlers, so no float is ever computed differently.
 * A USSE1 word's operands come resolved for the MOE state in the function's guard
 * (usse2_jit_x86.h); its words keep the task's history ring as usse1.c's exec() does.
 */
#include <stddef.h>
#include <string.h>

#include "sgxemu_int.h"
#include "usse1.h"
#include "usse2_jit_x86.h"

#if defined(__x86_64__) && defined(__linux__)

#include <stdlib.h>
#include <sys/mman.h>

#define X86_BUFFER_BYTES	(16u << 20)
#define X86_STAGE_BYTES		(1u << 20)	/* one function at most */
#define X86_ALIGN_BYTES		64u	/* each function on a cache line of its own */
/* room an op may take at most, and the prologue and epilogue: checked before each */
#define X86_OP_BYTES_MAX	64u
#define X86_COUNT_BYTES		32u	/* count(): its two adds, before a call or at the end */
#define X86_FRAME_BYTES		(64u + X86_COUNT_BYTES)
/* the guard (two compares of 8 bytes at most) and its exit */
#define X86_GUARD_BYTES		96u
/* hist_flush(): the counter's add and its time words, and the ring's last entries */
#define X86_HIST_ENTRY_BYTES	40u
#define X86_HIST_BYTES		(64u + X86_HIST_ENTRY_BYTES * X86_HIST_ENTRIES)
/* usse1.c's history ring (sgxemu_int.h hist_pc, hist_w) */
#define X86_HIST_ENTRIES	(sizeof(((struct sgxemu_task *)0)->hist_pc) / sizeof(uint32_t))
#define X86_HIST_MASK		(X86_HIST_ENTRIES - 1)

/* the register numbers in ModRM's fields */
#define X86_EAX			0u
#define X86_ECX			1u
#define X86_EBX			3u
#define X86_R12			4u	/* with REX.B: its rm 100 needs a SIB byte */
#define X86_R13			5u	/* with REX.B: rm 101 at mod 10 is [r13 + disp32] */
#define X86_EDX			2u

#define X86_REX			0x40u
#define X86_REX_W_FLAG		BIT(3)
#define X86_REX_R_FLAG		BIT(2)
#define X86_REX_B_FLAG		BIT(0)
#define X86_MOD_DISP32_VAL	0x80u	/* ModRM mod 10 */
#define X86_MOD_REG_VAL		0xc0u	/* ModRM mod 11 */
#define X86_MODRM_REG_SHIFT	3
#define X86_SIB_R12_VAL		0x24u	/* no index, base r12 */
#define X86_RM_SIB		4u	/* ModRM rm 100: a SIB byte follows */

#define X86_OP_PUSH		0x50u	/* + register */
#define X86_OP_POP		0x58u
#define X86_OP_RET		0xc3u
#define X86_OP_MOV_LOAD		0x8bu	/* mov r32, r/m32 */
#define X86_OP_MOV_STORE	0x89u	/* mov r/m32, r32 */
#define X86_OP_MOV_IMM_RM	0xc7u	/* mov r/m32, imm32 */
#define X86_OP_MOV_IMM8_RM	0xc6u	/* mov r/m8, imm8 */
#define X86_OP_MOV_IMM_EAX	0xb8u	/* mov r32, imm32: + register */
#define X86_OP_AND_LOAD		0x23u
#define X86_OP_OR_LOAD		0x0bu
#define X86_OP_XOR_LOAD		0x33u
#define X86_OP_AND_EAX_IMM	0x25u
#define X86_OP_OR_EAX_IMM	0x0du
#define X86_OP_XOR_EAX_IMM	0x35u
#define X86_OP_GRP1_IMM32	0x81u	/* /0 add, /1 or */
#define X86_OP_GRP1_IMM8B	0x80u	/* /7 cmp r/m8, imm8 */
#define X86_GRP1_ADD		0u
#define X86_GRP1_OR		1u
#define X86_GRP1_AND		4u
#define X86_GRP1_CMP		7u
#define X86_OP_GRP2_IMM8	0xc1u	/* /0 rol, /4 shl, /5 shr, /7 sar */
#define X86_GRP2_ROL		0u
#define X86_GRP2_SHL		4u
#define X86_GRP2_SHR		5u
#define X86_GRP2_SAR		7u
#define X86_OP_GRP3		0xf7u	/* /2 not */
#define X86_GRP3_NOT		2u
#define X86_OP_AND_STORE	0x21u	/* and r/m32, r32 */
#define X86_OP_OR_STORE		0x09u	/* or r/m32, r32 */
#define X86_OP_XOR_STORE	0x31u	/* xor r/m32, r32 */
#define X86_OP_MOV_RM_R64	0x89u
#define X86_OP_MOV_IMM64	0xb8u	/* with REX.W: mov r64, imm64, + register */
#define X86_OP_IMUL_IMM32	0x69u
#define X86_OP_LEA		0x8du
#define X86_OP_CALL_GRP5	0xffu	/* /2 call r/m64 */
#define X86_GRP5_CALL		2u
#define X86_OP_ESCAPE		0x0fu
#define X86_OP_JE_REL32		0x84u	/* after the escape */
#define X86_OP_JNE_REL32	0x85u
#define X86_SIB_RAX_RBX_VAL	0x03u	/* index rax, scale 1, base rbx */
#define X86_SIB_SCALE_SHIFT	6
#define X86_SIB_SCALE4_VAL	2u
#define X86_SIB_SCALE8_VAL	3u
#define X86_SIB_INDEX_SHIFT	3
#define X86_OP_GRP1_IMM8	0x83u	/* /4 and r/m32, imm8 */
#define X86_GRP1_AND		4u
#define X86_OP_CMP_EAX_IMM	0x3du
#define X86_OP_CMP_STORE	0x39u	/* cmp r/m, r */
#define X86_OP_GRP2_CL		0xd3u	/* rol, shl, shr, sar r/m32 by cl */
#define X86_OP_CMOVAE		0x43u	/* after the escape */
#define X86_OP_CMOVA		0x47u
#define X86_OP_XOR_REG		0x31u
#define X86_OP_TEST_R8		0x84u	/* test r/m8, r8 */
#define X86_SHIFT_COUNT_MAX	31u
/* the f32 words: SSE2 on xmm0-3, each step rounded to f32 as usse1_float.c's f32_mul() and f32_add() */
#define X86_XMM0		0u
#define X86_XMM1		1u
#define X86_XMM2		2u
#define X86_XMM3		3u
#define X86_PFX_OPSIZE		0x66u	/* movd, movapd */
#define X86_PFX_SS		0xf3u	/* cvtss2sd */
#define X86_PFX_SD		0xf2u	/* cvtsd2ss, mulsd, addsd */
#define X86_OP_MOVD_TO_XMM	0x6eu	/* after the escape: movd xmm, r/m32 */
#define X86_OP_MOVD_FROM_XMM	0x7eu	/* movd r/m32, xmm */
#define X86_OP_MOVAPD		0x28u
#define X86_OP_CVT		0x5au	/* cvtss2sd (f3), cvtsd2ss (f2) */
#define X86_OP_MULSD		0x59u
#define X86_OP_ADDSD		0x58u
#define X86_OP_CMOVE		0x44u	/* after the escape */
#define X86_OP_TEST_EAX_IMM	0xa9u
#define X86_F32_EXP_MASK	0x7f800000u
#define X86_F32_SIGN_FLAG	0x80000000u
#define X86_F32_ABS_MASK	0x7fffffffu
#define X86_FMAD_LANE_BYTES	384u	/* an fmad lane's code at most */
#define X86_OP_UCOMISD		0x2eu	/* 66 0f: unordered compare, PF set for a NaN */
#define X86_OP_JNP_REL32	0x8bu	/* after the escape */
#define X86_OP_JMP_REL32	0xe9u
/* x86_fmad()'s last argument: the sub-op, and the modifiers above it */
#define X86_FMAD_SUB_MASK	0xffu
#define X86_FMAD_MODS_SHIFT	8
#define X86_RDI			7u
#define X86_RSI			6u
#define X86_RDX			2u
#define X86_REL32_BYTES		4u

#define X86_SHIFT_BITS		32u
#define X86_SIGN_SHIFT		31u

/* the banks' sizes in registers */
#define X86_REGS		128u
/* a USSE1 task's internal registers, i0-i3 */
#define X86_U1_IREGS		(sizeof(((struct sgxemu_task *)0)->i) / sizeof(uint32_t))
#define X86_INSN_BYTES		8u
/* pred3 numbers up to this one test a flag set, the later ones a flag clear */
#define X86_PRED_LAST_PLAIN	4u
#define X86_MOE_VAL_BITS	16u	/* each of the task's moe_off */

_Static_assert(JIT_X86_MOE_OPERANDS == SGXEMU_MOE_OPERANDS, "the MOE's operands");
_Static_assert(sizeof(((struct sgxemu_task *)0)->moe_off) == sizeof(uint64_t),
	       "the MOE's offsets in one 64-bit store");
_Static_assert(sizeof(bool) == 1, "a task's flag in one byte");

struct jit_x86 {
	uint8_t *buf;
	uint8_t *stage;
	size_t used;
};

struct x86_emit {
	uint8_t *p, *end;
};

static void b1(struct x86_emit *o, unsigned int v)
{
	*o->p++ = (uint8_t)v;
}

static void b4(struct x86_emit *o, uint32_t v)
{
	memcpy(o->p, &v, sizeof(v));
	o->p += sizeof(v);
}

static void b8(struct x86_emit *o, uint64_t v)
{
	memcpy(o->p, &v, sizeof(v));
	o->p += sizeof(v);
}

/* @op with the 32-bit register @reg (or a group's /digit) and [@base + @disp] */
static void mem_op(struct x86_emit *o, unsigned int rex_w, unsigned int op, unsigned int reg,
		   unsigned int base, uint32_t disp)
{
	unsigned int rex = rex_w | (base == X86_EBX ? 0 : X86_REX_B_FLAG);

	if (rex)
		b1(o, X86_REX | rex);
	b1(o, op);
	b1(o, X86_MOD_DISP32_VAL | reg << X86_MODRM_REG_SHIFT | base);
	if (base == X86_R12)
		b1(o, X86_SIB_R12_VAL);
	b4(o, disp);
}

/* where an operand's register @i steps lie: the base register and the byte offset */
static void opnd_at(const struct jit_x86_opnd *d, unsigned int i, unsigned int *base, uint32_t *off)
{
	switch (d->bank) {
	case JIT_X86_BANK_R:
		*base = X86_R12;
		*off = offsetof(struct sgxemu_task, r) + 4 * ((d->num + i) % X86_REGS);
		return;
	case JIT_X86_BANK_O:
		*base = X86_R12;
		*off = offsetof(struct sgxemu_task, o) + 4 * ((d->num + i) % SGXEMU_USSE_OUTPUTS);
		return;
	case JIT_X86_BANK_PA:
		*base = X86_R12;
		*off = offsetof(struct sgxemu_task, pa) + 4 * ((d->num + i) % X86_REGS);
		return;
	case JIT_X86_BANK_I:
		*base = X86_R12;
		*off = offsetof(struct sgxemu_task, i) + 4 * ((d->num + i) % X86_U1_IREGS);
		return;
	default:	/* sa */
		*base = X86_R13;
		*off = 4 * ((d->num + i) % X86_REGS);
		return;
	}
}

/* eax or ecx (@reg) = operand @d's step @i */
static void load(struct x86_emit *o, unsigned int reg, const struct jit_x86_opnd *d, unsigned int i)
{
	unsigned int base;
	uint32_t off;

	if (d->bank == JIT_X86_BANK_IMM) {
		b1(o, X86_OP_MOV_IMM_EAX + reg);
		b4(o, d->num);
		return;
	}
	opnd_at(d, i, &base, &off);
	mem_op(o, 0, X86_OP_MOV_LOAD, reg, base, off);
}

/* the task's dirty line for operand @d's step @i (sgxemu_int.h), written as the interpreter does */
static void mark_dirty(struct x86_emit *o, const struct jit_x86_opnd *d, unsigned int i)
{
	uint32_t bit;

	switch (d->bank) {
	case JIT_X86_BANK_R:
		bit = sgxemu_task_dirty_r((d->num + i) % X86_REGS);
		break;
	case JIT_X86_BANK_PA:
		bit = sgxemu_task_dirty_pa((d->num + i) % X86_REGS);
		break;
	case JIT_X86_BANK_O:
		bit = sgxemu_task_dirty_o((d->num + i) % SGXEMU_USSE_OUTPUTS);
		if (!bit)
			return;
		break;
	case JIT_X86_BANK_I:
		bit = SGXEMU_TASK_DIRTY_IV_FLAG;
		break;
	default:
		return;
	}
	mem_op(o, 0, X86_OP_GRP1_IMM32, X86_GRP1_OR, X86_R12, offsetof(struct sgxemu_task, dirty));
	b4(o, bit);
}

static void store_eax(struct x86_emit *o, const struct jit_x86_opnd *d, unsigned int i)
{
	unsigned int base;
	uint32_t off;

	opnd_at(d, i, &base, &off);
	mem_op(o, 0, X86_OP_MOV_STORE, X86_EAX, base, off);
	mark_dirty(o, d, i);
}

static void store_imm(struct x86_emit *o, const struct jit_x86_opnd *d, unsigned int i, uint32_t v)
{
	unsigned int base;
	uint32_t off;

	opnd_at(d, i, &base, &off);
	mem_op(o, 0, X86_OP_MOV_IMM_RM, 0, base, off);
	b4(o, v);
	mark_dirty(o, d, i);
}

static void task_pc(struct x86_emit *o, uint32_t pc)
{
	mem_op(o, 0, X86_OP_MOV_IMM_RM, 0, X86_R12, offsetof(struct sgxemu_task, pc));
	b4(o, pc);
}

/* @n words run: the model's instruction counter and the task's words (sgxemu_time_word(); the
 * words translated here have no time flags) */
static void count(struct x86_emit *o, uint32_t n)
{
	if (!n)
		return;
	mem_op(o, X86_REX_W_FLAG, X86_OP_GRP1_IMM32, X86_GRP1_ADD, X86_EBX,
	       offsetof(struct sgxemu, stats.insns));
	b4(o, n);
	mem_op(o, 0, X86_OP_GRP1_IMM32, X86_GRP1_ADD, X86_R12,
	       offsetof(struct sgxemu_task, time.words));
	b4(o, n);
}

/* the predicate's test: a jump over the op when it fails, its rel32 to patch (NULL: none) */
static uint8_t *pred_skip(struct x86_emit *o, unsigned int pred)
{
	/* pred3: 1-4 p0-p3, 5 !p0, 6 !p1 (usse2_jit.c pred_holds()) */
	static const uint8_t flag[] = { 0, 0, 1, 2, 3, 0, 1 };
	uint8_t *rel;

	if (!pred)
		return NULL;
	mem_op(o, 0, X86_OP_GRP1_IMM8B, X86_GRP1_CMP, X86_R12,
	       offsetof(struct sgxemu_task, p) + flag[pred]);
	b1(o, 0);
	b1(o, X86_OP_ESCAPE);
	b1(o, pred <= X86_PRED_LAST_PLAIN ? X86_OP_JE_REL32 : X86_OP_JNE_REL32);
	rel = o->p;
	b4(o, 0);
	return rel;
}

static void pred_land(struct x86_emit *o, uint8_t *rel)
{
	uint32_t d;

	if (!rel)
		return;
	d = (uint32_t)(o->p - (rel + X86_REL32_BYTES));
	memcpy(rel, &d, sizeof(d));
}

/* eax = eax op (an immediate @y) */
static void op_imm(struct x86_emit *o, unsigned int bw, uint32_t y)
{
	unsigned int grp;

	switch (bw) {
	case JIT_X86_AND:
		b1(o, X86_OP_AND_EAX_IMM);
		b4(o, y);
		return;
	case JIT_X86_OR:
		b1(o, X86_OP_OR_EAX_IMM);
		b4(o, y);
		return;
	case JIT_X86_XOR:
		b1(o, X86_OP_XOR_EAX_IMM);
		b4(o, y);
		return;
	case JIT_X86_SHL:
	case JIT_X86_SHR:
		if (y >= X86_SHIFT_BITS) {
			/* usse2.c: a shift by 32 or more gives 0 */
			b1(o, X86_OP_XOR_STORE);
			b1(o, X86_MOD_REG_VAL | X86_EAX << X86_MODRM_REG_SHIFT | X86_EAX);
			return;
		}
		grp = bw == JIT_X86_SHL ? X86_GRP2_SHL : X86_GRP2_SHR;
		break;
	case JIT_X86_ASR:
		if (y >= X86_SHIFT_BITS)
			y = X86_SIGN_SHIFT;
		grp = X86_GRP2_SAR;
		break;
	default:	/* rol */
		y %= X86_SHIFT_BITS;
		grp = X86_GRP2_ROL;
		break;
	}
	if (!y)
		return;
	b1(o, X86_OP_GRP2_IMM8);
	b1(o, X86_MOD_REG_VAL | grp << X86_MODRM_REG_SHIFT | X86_EAX);
	b1(o, y);
}

/* eax = eax op ecx: and, or, xor */
static void op_reg(struct x86_emit *o, unsigned int bw)
{
	static const uint8_t store_form[] = { X86_OP_AND_STORE, X86_OP_OR_STORE, X86_OP_XOR_STORE };

	b1(o, store_form[bw]);
	b1(o, X86_MOD_REG_VAL | X86_ECX << X86_MODRM_REG_SHIFT | X86_EAX);
}

/* eax = eax shifted or rotated by ecx, as usse1.c's bitwise_op(): shl and shr by 32 or more
 * give 0, asr by more than 31 shifts 31, rol takes the count modulo 32 */
static void op_shift_reg(struct x86_emit *o, unsigned int bw)
{
	unsigned int grp;

	switch (bw) {
	case JIT_X86_ASR:
		/* mov edx, 31; cmp ecx, edx; cmova ecx, edx */
		b1(o, X86_OP_MOV_IMM_EAX + X86_EDX);
		b4(o, X86_SHIFT_COUNT_MAX);
		b1(o, X86_OP_CMP_STORE);
		b1(o, X86_MOD_REG_VAL | X86_EDX << X86_MODRM_REG_SHIFT | X86_ECX);
		b1(o, X86_OP_ESCAPE);
		b1(o, X86_OP_CMOVA);
		b1(o, X86_MOD_REG_VAL | X86_ECX << X86_MODRM_REG_SHIFT | X86_EDX);
		grp = X86_GRP2_SAR;
		break;
	case JIT_X86_ROL:
		grp = X86_GRP2_ROL;
		break;
	default:
		grp = bw == JIT_X86_SHL ? X86_GRP2_SHL : X86_GRP2_SHR;
		break;
	}
	b1(o, X86_OP_GRP2_CL);
	b1(o, X86_MOD_REG_VAL | grp << X86_MODRM_REG_SHIFT | X86_EAX);
	if (bw != JIT_X86_SHL && bw != JIT_X86_SHR)
		return;
	/* xor edx, edx; cmp ecx, 32; cmovae eax, edx */
	b1(o, X86_OP_XOR_REG);
	b1(o, X86_MOD_REG_VAL | X86_EDX << X86_MODRM_REG_SHIFT | X86_EDX);
	b1(o, X86_OP_GRP1_IMM8);
	b1(o, X86_MOD_REG_VAL | X86_GRP1_CMP << X86_MODRM_REG_SHIFT | X86_ECX);
	b1(o, X86_SHIFT_BITS);
	b1(o, X86_OP_ESCAPE);
	b1(o, X86_OP_CMOVAE);
	b1(o, X86_MOD_REG_VAL | X86_EAX << X86_MODRM_REG_SHIFT | X86_EDX);
}

/* the USSE1 words run since the last flush: their pcs and words, for the history ring */
struct x86_hist {
	unsigned int n;
	uint32_t four, samples, scalar;	/* their time flags, summed */
	uint32_t pc[X86_HIST_ENTRIES];	/* the last ones, in a ring of the same size */
	uint64_t w[X86_HIST_ENTRIES];
};

static void hist_add(struct x86_hist *h, uint32_t pc, const struct jit_x86_op *op)
{
	h->pc[h->n & X86_HIST_MASK] = pc;
	h->w[h->n & X86_HIST_MASK] = op->w;
	h->n++;
	h->four += (op->tflags >> SGXEMU_TIME_WORD_FOUR_LANE_SHIFT) & 1u;
	h->samples += (op->tflags >> SGXEMU_TIME_WORD_SAMPLE_SHIFT) & 1u;
	h->scalar += (op->tflags >> SGXEMU_TIME_WORD_SCALAR_SHIFT) & 1u;
}

static void add_task(struct x86_emit *o, size_t off, uint32_t v)
{
	if (!v)
		return;
	mem_op(o, 0, X86_OP_GRP1_IMM32, X86_GRP1_ADD, X86_R12, (uint32_t)off);
	b4(o, v);
}

/*
 * What exec() keeps for the USSE1 words since the last flush, before a call or the end:
 * the time words' flags (count() adds the words), and the history ring's entries, of
 * which only the last X86_HIST_ENTRIES can still be there.
 */
static void hist_flush(struct x86_emit *o, struct x86_hist *h)
{
	unsigned int first = h->n > X86_HIST_ENTRIES ? h->n - X86_HIST_ENTRIES : 0;

	if (!h->n)
		return;
	add_task(o, offsetof(struct sgxemu_task, time.four_lane), h->four);
	add_task(o, offsetof(struct sgxemu_task, time.samples), h->samples);
	add_task(o, offsetof(struct sgxemu_task, time.scalar), h->scalar);
	/* eax = hist_n */
	mem_op(o, 0, X86_OP_MOV_LOAD, X86_EAX, X86_R12, offsetof(struct sgxemu_task, hist_n));
	for (unsigned int k = first; k < h->n; k++) {
		/* lea ecx, [rax + k]; and ecx, 7 */
		b1(o, X86_OP_LEA);
		b1(o, X86_MOD_DISP32_VAL | X86_ECX << X86_MODRM_REG_SHIFT | X86_EAX);
		b4(o, k);
		b1(o, X86_OP_GRP1_IMM8);
		b1(o, X86_MOD_REG_VAL | X86_GRP1_AND << X86_MODRM_REG_SHIFT | X86_ECX);
		b1(o, X86_HIST_MASK);
		/* mov dword [r12 + rcx * 4 + hist_pc], pc */
		b1(o, X86_REX | X86_REX_B_FLAG);
		b1(o, X86_OP_MOV_IMM_RM);
		b1(o, X86_MOD_DISP32_VAL | X86_RM_SIB);
		b1(o, X86_SIB_SCALE4_VAL << X86_SIB_SCALE_SHIFT | X86_ECX << X86_SIB_INDEX_SHIFT | X86_R12);
		b4(o, offsetof(struct sgxemu_task, hist_pc));
		b4(o, h->pc[k & X86_HIST_MASK]);
		/* mov rdx, w; mov [r12 + rcx * 8 + hist_w], rdx */
		b1(o, X86_REX | X86_REX_W_FLAG);
		b1(o, X86_OP_MOV_IMM64 + X86_EDX);
		b8(o, h->w[k & X86_HIST_MASK]);
		b1(o, X86_REX | X86_REX_W_FLAG | X86_REX_B_FLAG);
		b1(o, X86_OP_MOV_STORE);
		b1(o, X86_MOD_DISP32_VAL | X86_EDX << X86_MODRM_REG_SHIFT | X86_RM_SIB);
		b1(o, X86_SIB_SCALE8_VAL << X86_SIB_SCALE_SHIFT | X86_ECX << X86_SIB_INDEX_SHIFT | X86_R12);
		b4(o, offsetof(struct sgxemu_task, hist_w));
	}
	add_task(o, offsetof(struct sgxemu_task, hist_n), h->n);
	memset(h, 0, sizeof(*h));
}

/* the lanes of a USSE1 mov or bitwise word */
static void u1_alu(struct x86_emit *o, const struct jit_x86_op *op)
{
	for (unsigned int i = 0; i < op->lanes; i++) {
		const struct jit_x86_lane *l = &op->lane[i];

		load(o, X86_EAX, &l->s1, 0);
		if (op->bw == JIT_X86_MOV) {
			/* nothing more */
		} else if (l->s2.bank == JIT_X86_BANK_IMM) {
			/* an immediate s2 comes inverted already */
			op_imm(o, op->bw, l->s2.num);
		} else {
			load(o, X86_ECX, &l->s2, 0);
			if (op->inv) {
				b1(o, X86_OP_GRP3);
				b1(o, X86_MOD_REG_VAL | X86_GRP3_NOT << X86_MODRM_REG_SHIFT | X86_ECX);
			}
			if (op->bw <= JIT_X86_XOR)
				op_reg(o, op->bw);
			else
				op_shift_reg(o, op->bw);
		}
		store_eax(o, &l->d, 0);
	}
}

/* @pfx 0f @op with ModRM register-to-register @reg, @rm (SSE2, cmov) */
static void op_rr(struct x86_emit *o, unsigned int pfx, unsigned int op, unsigned int reg,
		  unsigned int rm)
{
	if (pfx)
		b1(o, pfx);
	b1(o, X86_OP_ESCAPE);
	b1(o, op);
	b1(o, X86_MOD_REG_VAL | reg << X86_MODRM_REG_SHIFT | rm);
}

/* eax with a zero exponent made a zero of its sign, as usse1_float.c's f32_get() and f32_put() */
static void f32_flush_eax(struct x86_emit *o)
{
	/* mov ecx, eax; and ecx, sign; test eax, exponent; cmove eax, ecx */
	b1(o, X86_OP_MOV_STORE);
	b1(o, X86_MOD_REG_VAL | X86_EAX << X86_MODRM_REG_SHIFT | X86_ECX);
	b1(o, X86_OP_GRP1_IMM32);
	b1(o, X86_MOD_REG_VAL | X86_GRP1_AND << X86_MODRM_REG_SHIFT | X86_ECX);
	b4(o, X86_F32_SIGN_FLAG);
	b1(o, X86_OP_TEST_EAX_IMM);
	b4(o, X86_F32_EXP_MASK);
	op_rr(o, 0, X86_OP_CMOVE, X86_EAX, X86_ECX);
}

/* xmm@x = source @s as a double: flushed, its absolute value and negation applied */
static void f32_source(struct x86_emit *o, const struct jit_x86_opnd *s, unsigned int x, bool abs,
		       bool neg)
{
	load(o, X86_EAX, s, 0);
	f32_flush_eax(o);
	if (abs) {
		b1(o, X86_OP_AND_EAX_IMM);
		b4(o, X86_F32_ABS_MASK);
	}
	if (neg) {
		b1(o, X86_OP_XOR_EAX_IMM);
		b4(o, X86_F32_SIGN_FLAG);
	}
	op_rr(o, X86_PFX_OPSIZE, X86_OP_MOVD_TO_XMM, x, X86_EAX);
	op_rr(o, X86_PFX_SS, X86_OP_CVT, x, x);
}

/* xmm@x rounded to f32 and back to a double: the C's (float) of a double sum or product */
static void f32_round(struct x86_emit *o, unsigned int x, bool back)
{
	op_rr(o, X86_PFX_SD, X86_OP_CVT, x, x);
	if (back)
		op_rr(o, X86_PFX_SS, X86_OP_CVT, x, x);
}

/*
 * A lane whose result is a NaN: usse1_float.c's own computation, since which NaN a sum or
 * product of two keeps is its compiled code's
 */
static uint32_t x86_fmad(uint32_t a, uint32_t b, uint32_t c, uint32_t how)
{
	return sgxemu_usse1_fmad(how & X86_FMAD_SUB_MASK, how >> X86_FMAD_MODS_SHIFT, a, b, c);
}

/* the rel32 at @at made to reach the code's end now */
static void land_here(struct x86_emit *o, uint8_t *at)
{
	uint32_t d = (uint32_t)(o->p - (at + X86_REL32_BYTES));

	memcpy(at, &d, sizeof(d));
}

/* the lanes of a USSE1 fmad, fadm or fmsa word */
static void u1_fmad(struct x86_emit *o, const struct jit_x86_op *op)
{
	unsigned int m = op->mods;

	for (unsigned int i = 0; i < op->lanes; i++) {
		const struct jit_x86_lane *l = &op->lane[i];
		uint8_t *number, *done;

		f32_source(o, &l->s0, X86_XMM0, m & SGXEMU_USSE1_JIT_S0ABS_FLAG,
			   m & SGXEMU_USSE1_JIT_S0NEG_FLAG);
		f32_source(o, &l->s1, X86_XMM1, m & SGXEMU_USSE1_JIT_S1ABS_FLAG,
			   m & SGXEMU_USSE1_JIT_S1NEG_FLAG);
		f32_source(o, &l->s2, X86_XMM2, m & SGXEMU_USSE1_JIT_S2ABS_FLAG,
			   m & SGXEMU_USSE1_JIT_S2NEG_FLAG);
		switch (op->fmad) {
		case SGXEMU_USSE1_JIT_FMAD_MAD:		/* s0 * s1 + s2 */
			op_rr(o, X86_PFX_SD, X86_OP_MULSD, X86_XMM0, X86_XMM1);
			f32_round(o, X86_XMM0, true);
			op_rr(o, X86_PFX_SD, X86_OP_ADDSD, X86_XMM0, X86_XMM2);
			break;
		case SGXEMU_USSE1_JIT_FMAD_ADM:		/* (s0 + s1) * s2 */
			op_rr(o, X86_PFX_SD, X86_OP_ADDSD, X86_XMM0, X86_XMM1);
			f32_round(o, X86_XMM0, true);
			op_rr(o, X86_PFX_SD, X86_OP_MULSD, X86_XMM0, X86_XMM2);
			break;
		default:				/* s0 * s0 + s1 * s2 */
			op_rr(o, X86_PFX_OPSIZE, X86_OP_MOVAPD, X86_XMM3, X86_XMM0);
			op_rr(o, X86_PFX_SD, X86_OP_MULSD, X86_XMM0, X86_XMM3);
			f32_round(o, X86_XMM0, true);
			op_rr(o, X86_PFX_SD, X86_OP_MULSD, X86_XMM1, X86_XMM2);
			f32_round(o, X86_XMM1, true);
			op_rr(o, X86_PFX_SD, X86_OP_ADDSD, X86_XMM0, X86_XMM1);
			break;
		}
		/* a NaN: x86_fmad(s0, s1, s2, how), the sources reread (no lane wrote yet) */
		op_rr(o, X86_PFX_OPSIZE, X86_OP_UCOMISD, X86_XMM0, X86_XMM0);
		b1(o, X86_OP_ESCAPE);
		b1(o, X86_OP_JNP_REL32);
		number = o->p;
		b4(o, 0);
		load(o, X86_RDI, &l->s0, 0);
		load(o, X86_RSI, &l->s1, 0);
		load(o, X86_RDX, &l->s2, 0);
		b1(o, X86_OP_MOV_IMM_EAX + X86_ECX);
		b4(o, op->fmad | m << X86_FMAD_MODS_SHIFT);
		b1(o, X86_REX | X86_REX_W_FLAG);
		b1(o, X86_OP_MOV_IMM64 + X86_EAX);
		b8(o, (uint64_t)(uintptr_t)x86_fmad);
		b1(o, X86_OP_CALL_GRP5);
		b1(o, X86_MOD_REG_VAL | X86_GRP5_CALL << X86_MODRM_REG_SHIFT | X86_EAX);
		b1(o, X86_OP_JMP_REL32);
		done = o->p;
		b4(o, 0);
		land_here(o, number);
		f32_round(o, X86_XMM0, false);
		/* movd eax, xmm0 */
		op_rr(o, X86_PFX_OPSIZE, X86_OP_MOVD_FROM_XMM, X86_XMM0, X86_EAX);
		f32_flush_eax(o);
		land_here(o, done);
		store_eax(o, &l->d, 0);
	}
}

/* eax = the task's code base + @off; then the task's word at @dst = eax */
static void code_base_plus(struct x86_emit *o, uint32_t off, size_t dst)
{
	mem_op(o, 0, X86_OP_MOV_LOAD, X86_EAX, X86_R12, offsetof(struct sgxemu_task, code_base));
	/* add eax, imm32 */
	b1(o, X86_OP_GRP1_IMM32);
	b1(o, X86_MOD_REG_VAL | X86_GRP1_ADD << X86_MODRM_REG_SHIFT | X86_EAX);
	b4(o, off);
	mem_op(o, 0, X86_OP_MOV_STORE, X86_EAX, X86_R12, (uint32_t)dst);
}

static bool translatable(const struct jit_x86_op *op)
{
	if (op->kind != JIT_X86_BITWISE)
		return true;
	/* a shift by a register's count is a call: its count past 31 is the interpreter's */
	return op->s2.bank == JIT_X86_BANK_IMM || op->bw <= JIT_X86_XOR;
}

static size_t op_bytes(const struct jit_x86_op *op)
{
	if (op->kind == JIT_X86_U1_ALU)
		return X86_OP_BYTES_MAX * (op->lanes + 1u);
	if (op->kind == JIT_X86_U1_FMAD)
		return X86_OP_BYTES_MAX + X86_FMAD_LANE_BYTES * op->lanes;
	return X86_OP_BYTES_MAX * (op->kind == JIT_X86_BITWISE ? op->rpt + 1u : 1u);
}

/* the guard: jump to the function's exit (patched later) where the task's bytes differ */
static void guard(struct x86_emit *o, const struct jit_x86_guard *g, uint8_t **fail, unsigned int *nfail)
{
	for (uint32_t at = 0; at < g->len; ) {
		uint64_t k8;
		uint32_t k4;

		if (g->len - at >= sizeof(k8)) {
			/* mov rax, [r12 + off]; mov rcx, key; cmp rax, rcx */
			memcpy(&k8, g->key + at, sizeof(k8));
			mem_op(o, X86_REX_W_FLAG, X86_OP_MOV_LOAD, X86_EAX, X86_R12, g->off + at);
			b1(o, X86_REX | X86_REX_W_FLAG);
			b1(o, X86_OP_MOV_IMM64 + X86_ECX);
			b8(o, k8);
			b1(o, X86_REX | X86_REX_W_FLAG);
			b1(o, X86_OP_CMP_STORE);
			b1(o, X86_MOD_REG_VAL | X86_ECX << X86_MODRM_REG_SHIFT | X86_EAX);
			at += sizeof(k8);
		} else {
			/* mov eax, [r12 + off]; cmp eax, key */
			memcpy(&k4, g->key + at, sizeof(k4));
			mem_op(o, 0, X86_OP_MOV_LOAD, X86_EAX, X86_R12, g->off + at);
			b1(o, X86_OP_CMP_EAX_IMM);
			b4(o, k4);
			at += sizeof(k4);
		}
		b1(o, X86_OP_ESCAPE);
		b1(o, X86_OP_JNE_REL32);
		fail[(*nfail)++] = o->p;
		b4(o, 0);
	}
}

/* the function's return: @r (JIT_X86_*) in eax, the registers it took back */
static void leave(struct x86_emit *o, uint32_t r)
{
	b1(o, X86_OP_MOV_IMM_EAX + X86_EAX);
	b4(o, r);
	b1(o, X86_REX | X86_REX_B_FLAG);
	b1(o, X86_OP_POP + X86_R13);
	b1(o, X86_REX | X86_REX_B_FLAG);
	b1(o, X86_OP_POP + X86_R12);
	b1(o, X86_OP_POP + X86_EBX);
	b1(o, X86_OP_RET);
}

jit_x86_stretch jit_x86_compile(struct jit_x86 *x, uint32_t pc, const struct jit_x86_op *ops,
				unsigned int n, const struct jit_x86_guard *g)
{
	size_t at = (x->used + X86_ALIGN_BYTES - 1) & ~(size_t)(X86_ALIGN_BYTES - 1);
	/* written aside and copied in at once: stores next to code just run are slow */
	struct x86_emit o = { x->stage, x->stage + X86_STAGE_BYTES };
	uint8_t *start = x->buf + at;
	uint32_t pending = 0;	/* instructions run since the counter was last brought up */
	bool pc_set = false;	/* the task's pc is up to date (a call set it) */
	bool left = false;	/* an [end] word's return is written */
	size_t need = X86_FRAME_BYTES + X86_GUARD_BYTES + X86_HIST_BYTES;
	struct x86_hist hist;
	uint8_t *fail[JIT_X86_GUARD_BYTES_MAX / sizeof(uint32_t)];
	unsigned int nfail = 0;

	if (g && (g->len > JIT_X86_GUARD_BYTES_MAX || g->len % sizeof(uint32_t)))
		return NULL;
	for (unsigned int k = 0; k < n; k++)
		need += ops[k].kind != JIT_X86_CALL && translatable(&ops[k]) ?
				op_bytes(&ops[k]) : X86_OP_BYTES_MAX + X86_COUNT_BYTES + X86_HIST_BYTES;
	if (need > X86_STAGE_BYTES || at + need > X86_BUFFER_BYTES)
		return NULL;
	memset(&hist, 0, sizeof(hist));
	b1(&o, X86_OP_PUSH + X86_EBX);
	b1(&o, X86_REX | X86_REX_B_FLAG);
	b1(&o, X86_OP_PUSH + X86_R12);
	b1(&o, X86_REX | X86_REX_B_FLAG);
	b1(&o, X86_OP_PUSH + X86_R13);
	/* mov rbx, rdi; mov r12, rsi */
	b1(&o, X86_REX | X86_REX_W_FLAG);
	b1(&o, X86_OP_MOV_RM_R64);
	b1(&o, X86_MOD_REG_VAL | X86_RDI << X86_MODRM_REG_SHIFT | X86_EBX);
	b1(&o, X86_REX | X86_REX_W_FLAG | X86_REX_B_FLAG);
	b1(&o, X86_OP_MOV_RM_R64);
	b1(&o, X86_MOD_REG_VAL | X86_RSI << X86_MODRM_REG_SHIFT | X86_R12);
	/* r13 = &e->sa[t->core][0]: eax = core; rax *= row; lea r13, [rbx + rax + sa] */
	mem_op(&o, 0, X86_OP_MOV_LOAD, X86_EAX, X86_R12, offsetof(struct sgxemu_task, core));
	b1(&o, X86_REX | X86_REX_W_FLAG);
	b1(&o, X86_OP_IMUL_IMM32);
	b1(&o, X86_MOD_REG_VAL | X86_EAX << X86_MODRM_REG_SHIFT | X86_EAX);
	b4(&o, sizeof(((struct sgxemu *)0)->sa[0]));
	b1(&o, X86_REX | X86_REX_W_FLAG | X86_REX_R_FLAG);
	b1(&o, X86_OP_LEA);
	b1(&o, X86_MOD_DISP32_VAL | X86_R13 << X86_MODRM_REG_SHIFT | X86_RM_SIB);
	b1(&o, X86_SIB_RAX_RBX_VAL);
	b4(&o, offsetof(struct sgxemu, sa));
	if (g)
		guard(&o, g, fail, &nfail);

	for (unsigned int k = 0; k < n; k++) {
		const struct jit_x86_op *op = &ops[k];
		uint32_t insn_pc = pc + k * X86_INSN_BYTES;
		uint8_t *skip;

		if (op->kind == JIT_X86_CALL || !translatable(op)) {
			hist_flush(&o, &hist);
			count(&o, pending);
			pending = 0;
			task_pc(&o, insn_pc);
			b1(&o, X86_REX | X86_REX_W_FLAG);
			b1(&o, X86_OP_MOV_RM_R64);
			b1(&o, X86_MOD_REG_VAL | X86_EBX << X86_MODRM_REG_SHIFT | X86_RDI);
			b1(&o, X86_REX | X86_REX_W_FLAG | X86_REX_R_FLAG);
			b1(&o, X86_OP_MOV_RM_R64);
			b1(&o, X86_MOD_REG_VAL | X86_R12 << X86_MODRM_REG_SHIFT | X86_RSI);
			b1(&o, X86_REX | X86_REX_W_FLAG);
			b1(&o, X86_OP_MOV_IMM64 + X86_RDX);
			b8(&o, (uint64_t)(uintptr_t)op->arg);
			b1(&o, X86_REX | X86_REX_W_FLAG);
			b1(&o, X86_OP_MOV_IMM64 + X86_EAX);
			b8(&o, (uint64_t)(uintptr_t)op->fn);
			b1(&o, X86_OP_CALL_GRP5);
			b1(&o, X86_MOD_REG_VAL | X86_GRP5_CALL << X86_MODRM_REG_SHIFT | X86_EAX);
			pc_set = true;
			if (op->end) {
				/* a USSE1 [end] word's handler: false is the task's end */
				b1(&o, X86_OP_TEST_R8);
				b1(&o, X86_MOD_REG_VAL | X86_EAX << X86_MODRM_REG_SHIFT | X86_EAX);
				b1(&o, X86_OP_ESCAPE);
				b1(&o, X86_OP_JNE_REL32);
				skip = o.p;
				b4(&o, 0);
				leave(&o, JIT_X86_ENDED);
				pred_land(&o, skip);
			}
			continue;
		}
		pending++;
		pc_set = false;
		if (op->u1)
			hist_add(&hist, insn_pc, op);
		switch (op->kind) {
		case JIT_X86_NOTHING:
			break;
		case JIT_X86_FA44:
			mem_op(&o, 0, X86_OP_MOV_IMM8_RM, 0, X86_R12,
			       offsetof(struct sgxemu_task, ran_fa44));
			b1(&o, 1);
			break;
		case JIT_X86_RELEASE:
			/* usse2.c lock_release(): the bit, the quad and the tasks cleared */
			mem_op(&o, 0, X86_OP_GRP1_IMM32, X86_GRP1_AND, X86_EBX,
			       offsetof(struct sgxemu, locks_held));
			b4(&o, ~(uint32_t)BIT(op->s2.num));
			mem_op(&o, X86_REX_W_FLAG, X86_OP_MOV_IMM_RM, 0, X86_EBX,
			       offsetof(struct sgxemu, lock_quad) + sizeof(uint64_t) * op->s2.num);
			b4(&o, 0);
			mem_op(&o, 0, X86_OP_MOV_IMM_RM, 0, X86_EBX,
			       offsetof(struct sgxemu, lock_tasks) + sizeof(uint32_t) * op->s2.num);
			b4(&o, 0);
			break;
		case JIT_X86_MOE_SET: {
			/* usse2.c moe_offsets_set(): the four offsets, and whether any is set */
			uint64_t v = 0;
			bool on = false;

			for (unsigned int i = 0; i < JIT_X86_MOE_OPERANDS; i++) {
				v |= (uint64_t)(uint16_t)op->moe_val[i] << (X86_MOE_VAL_BITS * i);
				on |= op->moe_val[i] != 0;
			}
			b1(&o, X86_REX | X86_REX_W_FLAG);
			b1(&o, X86_OP_MOV_IMM64 + X86_EAX);
			b8(&o, v);
			mem_op(&o, X86_REX_W_FLAG, X86_OP_MOV_STORE, X86_EAX, X86_R12,
			       offsetof(struct sgxemu_task, moe_off));
			mem_op(&o, 0, X86_OP_MOV_IMM8_RM, 0, X86_R12,
			       offsetof(struct sgxemu_task, moe_off_on));
			b1(&o, on);
			break;
		}
		case JIT_X86_LIMM:
			skip = pred_skip(&o, op->pred);
			store_imm(&o, &op->d, 0, op->s2.num);
			pred_land(&o, skip);
			break;
		case JIT_X86_BITWISE:
			skip = pred_skip(&o, op->pred);
			for (unsigned int i = 0; i <= op->rpt; i++) {
				load(&o, X86_EAX, &op->s1, i);
				if (op->s2.bank == JIT_X86_BANK_IMM) {
					op_imm(&o, op->bw, op->s2.num);
				} else {
					load(&o, X86_ECX, &op->s2, i);
					if (op->inv) {
						b1(&o, X86_OP_GRP3);
						b1(&o, X86_MOD_REG_VAL |
						       X86_GRP3_NOT << X86_MODRM_REG_SHIFT | X86_ECX);
					}
					op_reg(&o, op->bw);
				}
				store_eax(&o, &op->d, i);
			}
			pred_land(&o, skip);
			break;
		case JIT_X86_U1_ALU:
			skip = pred_skip(&o, op->pred);
			u1_alu(&o, op);
			pred_land(&o, skip);
			break;
		case JIT_X86_U1_FMAD:
			skip = pred_skip(&o, op->pred);
			u1_fmad(&o, op);
			pred_land(&o, skip);
			break;
		case JIT_X86_U1_BRANCH:
			/* the next word's address, then the target's where the predicate holds */
			task_pc(&o, insn_pc + X86_INSN_BYTES);
			skip = pred_skip(&o, op->pred);
			if (op->link) {
				mem_op(&o, 0, X86_OP_MOV_IMM_RM, 0, X86_R12, offsetof(struct sgxemu_task, link));
				b4(&o, insn_pc + X86_INSN_BYTES);
			}
			switch (op->branch) {
			case JIT_X86_BRANCH_BA:
				code_base_plus(&o, op->target, offsetof(struct sgxemu_task, pc));
				break;
			case JIT_X86_BRANCH_BR:
				task_pc(&o, insn_pc + op->target);
				break;
			default:	/* lapc */
				mem_op(&o, 0, X86_OP_MOV_LOAD, X86_EAX, X86_R12,
				       offsetof(struct sgxemu_task, link));
				mem_op(&o, 0, X86_OP_MOV_STORE, X86_EAX, X86_R12,
				       offsetof(struct sgxemu_task, pc));
				break;
			}
			pred_land(&o, skip);
			pc_set = true;
			break;
		case JIT_X86_U1_PHASI:
			if (op->fa44) {
				mem_op(&o, 0, X86_OP_MOV_IMM8_RM, 0, X86_R12,
				       offsetof(struct sgxemu_task, ran_fa44));
				b1(&o, 1);
			}
			if (op->end)
				break;
			code_base_plus(&o, op->target, offsetof(struct sgxemu_task, phase1));
			mem_op(&o, 0, X86_OP_MOV_IMM8_RM, 0, X86_R12, offsetof(struct sgxemu_task, has_phase1));
			b1(&o, 1);
			break;
		}
		if (op->end) {
			/* the last word: the task ends where its predicate holds, its pc on the word */
			hist_flush(&o, &hist);
			count(&o, pending);
			pending = 0;
			skip = pred_skip(&o, op->pred);
			task_pc(&o, insn_pc);
			leave(&o, JIT_X86_ENDED);
			pred_land(&o, skip);
			task_pc(&o, insn_pc + X86_INSN_BYTES);
			leave(&o, JIT_X86_RAN);
			left = true;
			break;
		}
	}
	if (!left) {
		hist_flush(&o, &hist);
		count(&o, pending);
		if (!pc_set)
			task_pc(&o, pc + n * X86_INSN_BYTES);
		leave(&o, JIT_X86_RAN);
	}
	if (nfail) {
		/* the guard failed: nothing has run */
		for (unsigned int k = 0; k < nfail; k++) {
			uint32_t d = (uint32_t)(o.p - (fail[k] + X86_REL32_BYTES));

			memcpy(fail[k], &d, sizeof(d));
		}
		leave(&o, JIT_X86_TURNED_BACK);
	}
	memcpy(start, x->stage, (size_t)(o.p - x->stage));
	x->used = at + (size_t)(o.p - x->stage);
	return (jit_x86_stretch)(void *)start;
}

struct jit_x86 *jit_x86_create(void)
{
	struct jit_x86 *x = calloc(1, sizeof(*x));

	if (!x)
		return NULL;
	x->buf = mmap(NULL, X86_BUFFER_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC,
		      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	x->stage = malloc(X86_STAGE_BYTES);
	if (x->buf == MAP_FAILED || !x->stage) {
		if (x->buf != MAP_FAILED)
			munmap(x->buf, X86_BUFFER_BYTES);
		free(x->stage);
		free(x);
		return NULL;
	}
	return x;
}

void jit_x86_destroy(struct jit_x86 *x)
{
	if (!x)
		return;
	munmap(x->buf, X86_BUFFER_BYTES);
	free(x->stage);
	free(x);
}

void jit_x86_reset(struct jit_x86 *x)
{
	x->used = 0;
}

#else	/* not an x86-64 Linux host: the cache runs its handlers (SGXEMU_JIT=1) */

struct jit_x86 *jit_x86_create(void)
{
	return NULL;
}

void jit_x86_destroy(struct jit_x86 *x)
{
	(void)x;
}

jit_x86_stretch jit_x86_compile(struct jit_x86 *x, uint32_t pc, const struct jit_x86_op *ops,
				unsigned int n, const struct jit_x86_guard *g)
{
	(void)x;
	(void)pc;
	(void)ops;
	(void)n;
	(void)g;
	return NULL;
}

void jit_x86_reset(struct jit_x86 *x)
{
	(void)x;
}

#endif
