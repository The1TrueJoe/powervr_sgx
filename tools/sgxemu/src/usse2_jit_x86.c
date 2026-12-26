// SPDX-License-Identifier: MIT
/* Copyright © 2026 Andrew Haines */

/*
 * The code cache's x86-64 back end (usse2_jit_x86.h). The functions it writes keep the
 * device in rbx, the task in r12 and the task's core's row of secondary attributes in
 * r13, and use eax and ecx for the values. Only integer instructions are written: the
 * float words are calls of their handlers, so no float is ever computed differently.
 */
#include <stddef.h>
#include <string.h>

#include "sgxemu_int.h"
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

/* the register numbers in ModRM's fields */
#define X86_EAX			0u
#define X86_ECX			1u
#define X86_EBX			3u
#define X86_R12			4u	/* with REX.B: its rm 100 needs a SIB byte */
#define X86_R13			5u	/* with REX.B: rm 101 at mod 10 is [r13 + disp32] */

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
#define X86_RDI			7u
#define X86_RSI			6u
#define X86_RDX			2u
#define X86_REL32_BYTES		4u

#define X86_SHIFT_BITS		32u
#define X86_SIGN_SHIFT		31u

/* the banks' sizes in registers */
#define X86_REGS		128u
#define X86_INSN_BYTES		8u
/* pred3 numbers up to this one test a flag set, the later ones a flag clear */
#define X86_PRED_LAST_PLAIN	4u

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

static bool translatable(const struct jit_x86_op *op)
{
	if (op->kind != JIT_X86_BITWISE)
		return true;
	/* a shift by a register's count is a call: its count past 31 is the interpreter's */
	return op->s2.bank == JIT_X86_BANK_IMM || op->bw <= JIT_X86_XOR;
}

static size_t op_bytes(const struct jit_x86_op *op)
{
	return X86_OP_BYTES_MAX * (op->kind == JIT_X86_BITWISE ? op->rpt + 1u : 1u);
}

jit_x86_stretch jit_x86_compile(struct jit_x86 *x, uint32_t pc, const struct jit_x86_op *ops,
				unsigned int n)
{
	size_t at = (x->used + X86_ALIGN_BYTES - 1) & ~(size_t)(X86_ALIGN_BYTES - 1);
	/* written aside and copied in at once: stores next to code just run are slow */
	struct x86_emit o = { x->stage, x->stage + X86_STAGE_BYTES };
	uint8_t *start = x->buf + at;
	uint32_t pending = 0;	/* instructions run since the counter was last brought up */
	bool pc_set = false;	/* the task's pc is up to date (a call set it) */
	size_t need = X86_FRAME_BYTES;

	for (unsigned int k = 0; k < n; k++)
		need += ops[k].kind != JIT_X86_CALL && translatable(&ops[k]) ?
				op_bytes(&ops[k]) : X86_OP_BYTES_MAX + X86_COUNT_BYTES;
	if (need > X86_STAGE_BYTES || at + need > X86_BUFFER_BYTES)
		return NULL;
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

	for (unsigned int k = 0; k < n; k++) {
		const struct jit_x86_op *op = &ops[k];
		uint32_t insn_pc = pc + k * X86_INSN_BYTES;
		uint8_t *skip;

		if (op->kind == JIT_X86_CALL || !translatable(op)) {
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
			continue;
		}
		pending++;
		pc_set = false;
		switch (op->kind) {
		case JIT_X86_NOTHING:
			break;
		case JIT_X86_FA44:
			mem_op(&o, 0, X86_OP_MOV_IMM8_RM, 0, X86_R12,
			       offsetof(struct sgxemu_task, ran_fa44));
			b1(&o, 1);
			break;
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
		}
	}
	count(&o, pending);
	if (!pc_set)
		task_pc(&o, pc + n * X86_INSN_BYTES);
	b1(&o, X86_REX | X86_REX_B_FLAG);
	b1(&o, X86_OP_POP + X86_R13);
	b1(&o, X86_REX | X86_REX_B_FLAG);
	b1(&o, X86_OP_POP + X86_R12);
	b1(&o, X86_OP_POP + X86_EBX);
	b1(&o, X86_OP_RET);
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
				unsigned int n)
{
	(void)x;
	(void)pc;
	(void)ops;
	(void)n;
	return NULL;
}

void jit_x86_reset(struct jit_x86 *x)
{
	(void)x;
}

#endif
