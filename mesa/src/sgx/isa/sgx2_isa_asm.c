/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * A small assembler for the USSE2 text notation (sgx.xml's, README.md, with
 * the differences sgx2.xml lists), into struct sgx2_isa_instr:
 *
 *    [(pred)] mnemonic[.suffix...] operand, operand, ... [item item=value ...]
 *
 * It only knows the notation (names, operand order, defaults); the bits
 * come from the encoder generated from sgx2.xml.
 */

#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sgx2_isa.h"

#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

struct asm_ctx {
   char *err;
   size_t errsize;
};

static bool
fail(struct asm_ctx *c, const char *fmt, const char *arg)
{
   if (c->err && c->errsize)
      snprintf(c->err, c->errsize, fmt, arg);
   return false;
}

static int
lookup(const char *const *names, unsigned n, const char *s)
{
   for (unsigned i = 0; i < n; i++) {
      if (names[i] && !strcmp(names[i], s))
         return i;
   }
   return -1;
}

#define LOOKUP(tbl, s) lookup(tbl, ARRAY_LEN(tbl), s)

static const char *const ld_am[] = {"a", "l", "t", "am3"};
static const char *const ld_size[] = {"d", "w", "b", "q"};
static const char *const tm_type[] = {"byte", "word", "dword", "tm3"};
static const char *const fmt8[] = {"u8", "s8", "o8"};
static const char *const imae_t2[] = {"u16", "s16", "u32", "x3"};
static const char *const emit_tgt[] = {"t0", "t1", "t2", "t3"};
static const char *const smp_dim[] = {"1d", "2d", "3d", "dim3"};
static const char *const smp_lod[] = {NULL, "bias", "lod", "grad"};
static const char *const smp_cfmt[] = {NULL, "f16", "c10", "cfmt3"};
/* the lane move's masks (sgx2.xml #m07-mask), x y z w = bits 0-3 */
static const char *const lmov_mask[] = {"none", "x",  "y",  "xy",  "z",  "xz",  "yz",  "xyz",
                                        "w",    "xw", "yw", "xyw", "zw", "xzw", "yzw", "xyzw"};

static const char *const test_alu[64] = {
   [0x00] = "fadd",    [0x03] = "fsubflr", [0x04] = "frcp",
   [0x05] = "frsq",    [0x06] = "flog2",   [0x07] = "fexp2",
   [0x08] = "fdp",     [0x09] = "fmin",    [0x0a] = "fmax",
   [0x0b] = "fdsx",    [0x0c] = "fdsy",    [0x0d] = "fmul",
   [0x0e] = "fsub",    [0x16] = "iadd16",  [0x17] = "isub16",
   [0x18] = "imul16",  [0x19] = "iaddu16", [0x1a] = "isubu16",
   [0x1b] = "imulu16", [0x1c] = "iadd32",  [0x1d] = "iaddu32",
   [0x20] = "i8op0",   [0x21] = "i8op1",   [0x22] = "i8op2",
   [0x23] = "i8op3",   [0x24] = "i8op4",   [0x25] = "i8op5",
   [0x26] = "i8op6",   [0x27] = "fpadd8",  [0x28] = "fpsub8",
   [0x30] = "and",     [0x31] = "or",      [0x32] = "xor",
   [0x33] = "shl",     [0x34] = "shr",     [0x35] = "rol",
   [0x37] = "asr",
};

static int
parse_test_alu(const char *s)
{
   int v = LOOKUP(test_alu, s);
   if (v < 0 && !strncmp(s, "alu", 3) && strlen(s) == 5 &&
       isxdigit((unsigned char)s[3]) && isxdigit((unsigned char)s[4]))
      v = strtol(s + 3, NULL, 16);
   return v;
}

static int
parse_test_cond(const char *s)
{
   static const struct {
      const char *name;
      int v;
   } named[] = {
      {"lt", 0x19}, {"le", 0x05}, {"eq", 0x14},  {"ne", 0x18},
      {"gt", 0x1a}, {"ge", 0x06}, {"neg", 0x11}, {"pos", 0x12},
   };
   for (unsigned i = 0; i < ARRAY_LEN(named); i++) {
      if (!strcmp(s, named[i].name))
         return named[i].v;
   }
   /* s<sign>z<zero><o|a> */
   if (strlen(s) == 5 && s[0] == 's' && s[2] == 'z' && s[1] >= '0' &&
       s[1] <= '3' && s[3] >= '0' && s[3] <= '3' &&
       (s[4] == 'o' || s[4] == 'a'))
      return (s[1] - '0') | (s[3] - '0') << 2 | (s[4] == 'a') << 4;
   return -1;
}

static char *
trim(char *s)
{
   while (isspace((unsigned char)*s))
      s++;
   char *e = s + strlen(s);
   while (e > s && isspace((unsigned char)e[-1]))
      *--e = '\0';
   return s;
}

/* A number as wide as a 32-bit field takes, signed or not: -2^31 .. 2^32 - 1. */
static bool
parse_int(const char *s, int64_t *v)
{
   char *end;
   if (!*s)
      return false;
   errno = 0;
   long long n = strtoll(s, &end, 0);
   if (*end || errno || n < INT32_MIN || n > UINT32_MAX)
      return false;
   *v = n;
   return true;
}

/* Store a parsed number; true if the member holds it unchanged. */
#define STORE(lv, v) ((lv) = (v), (int64_t)(lv) == (v))

/* The last of test's float ALU ops (#test-alu 0-15). */
#define TEST_ALU_FLOAT_MAX 15

/*
 * Whether a slot's bank r field counts register pairs (field n is r(2n)):
 * with a float ALU op, test's sources and testmask's sources and destination,
 * without format select (usse2-isa.md "Register numbering by class"); the
 * integer and bitwise ops count single registers. k is 0 for the destination,
 * else src[k - 1].
 */
static bool
pairs_r(const struct sgx2_isa_instr *I, unsigned k)
{
   if (I->fmt || I->alu > TEST_ALU_FLOAT_MAX)
      return false;
   if (I->opc == SGX2_ISA_OPC_TESTMASK)
      return k != 1;
   return I->opc == SGX2_ISA_OPC_TEST && k >= 2;
}

/*
 * Whether an operand's field counts register pairs (field n is
 * bank(2n)). smp counts pairs in every bank and slot but the destination, a register number (usse2-isa.md
 * "0x1c: texture reads"); the other pair classes only count bank r (and
 * only in the slots pairs_r() names), so their other banks keep the
 * field's number and are not checked.
 */
static bool
counts_pairs(const struct sgx2_isa_instr *I, unsigned k,
	     const struct sgx2_isa_src *o)
{
   switch (o->file) {
   case SGX2_ISA_FILE_R:
   case SGX2_ISA_FILE_O:
   case SGX2_ISA_FILE_PA:
   case SGX2_ISA_FILE_SA:
      break;
   default:
      return false;
   }
   if (I->opc == SGX2_ISA_OPC_SMP)
      return k != 0; /* the destination is a register number, the sources count pairs */
   /* fdual.mul's destination is a pair (l21-27 = n writes r(2n), r(2n + 1)) */
   if (I->opc == SGX2_ISA_OPC_FDUAL)
      return k == 0 && I->fdual.pop == SGX2_ISA_FDUAL_POP_VAL_MUL && o->file == SGX2_ISA_FILE_R;
   /* emit.t2: the control word, the program's address and the third word
    * are r(2n) (hardware, usse2-isa.md "Round 3") */
   if (I->opc == SGX2_ISA_OPC_EMIT)
      return I->tgt == SGX2_ISA_EMIT_TGT_VAL_T2 && k != 0 && o->file == SGX2_ISA_FILE_R;
   return pairs_r(I, k) && o->file == SGX2_ISA_FILE_R;
}

/*
 * The letters of a swizzle or mask suffix: class 0x03's A selects (x, y, z,
 * w, 0 for zero, 5-7 for the codes never seen) and B order, class 0x08's
 * lane selects and write mask.
 */
#define SWIZZLE_CHARS "xyzw0567"
/* class 0x02's B selects, by code: B's lanes, then 0.0, 1.0, 2.0 and 0.5 */
#define F16_BSEL_CHARS "xyzw012h"
#define F16_BSEL_CONST_CHARS "012h"
/* fmad4's code suffix (p4, a pattern): the letter, then the number */
#define FMAD_CODE_CHAR 'p'

/* Register-like prefixes, longest first. */
static const struct {
   const char *prefix;
   uint8_t file;
} files[] = {
   {"b3_", SGX2_ISA_FILE_B3},  {"idx", SGX2_ISA_FILE_IDX}, {"pa", SGX2_ISA_FILE_PA},
   {"sa", SGX2_ISA_FILE_SA},   {"r", SGX2_ISA_FILE_R},
   {"o", SGX2_ISA_FILE_O},     {"c", SGX2_ISA_FILE_C},
   {"g", SGX2_ISA_FILE_G},     {"i", SGX2_ISA_FILE_I},
};

static bool
parse_operand(struct asm_ctx *c, char *s, struct sgx2_isa_src *o)
{
   memset(o, 0, sizeof(*o));
   s = trim(s);
   if (*s == '-') {
      o->neg = true;
      s = trim(s + 1);
   }
   if (*s == '|') {
      size_t len = strlen(s);
      if (len < 2 || s[len - 1] != '|')
         return fail(c, "bad absolute value '%s'", s);
      s[len - 1] = '\0';
      s = trim(s + 1);
      o->abs = true;
   }

   /* suffixes: .f16[.lo|.hi], .c10; a pair operand's .x, .y, .vy, ._ */
   char *dot = strchr(s, '.');
   char *base = s;
   char *sfx = NULL;
   if (dot) {
      *dot = '\0';
      sfx = dot + 1;
   }
   while (sfx && *sfx) {
      char *next = strchr(sfx, '.');
      if (next)
         *next++ = '\0';
      if (!strcmp(sfx, "f16"))
         o->fmt = SGX2_ISA_FMT_F16;
      else if (!strcmp(sfx, "c10"))
         o->fmt = SGX2_ISA_FMT_C10;
      else if (!strcmp(sfx, "lo"))
         o->half = 0;
      else if (!strcmp(sfx, "hi"))
         o->half = 1;
      else if (!strcmp(sfx, "x"))
         o->lane = SGX2_ISA_LANE_X;
      else if (!strcmp(sfx, "y"))
         o->lane = SGX2_ISA_LANE_Y;
      else if (!strcmp(sfx, "vy"))
         o->lane = SGX2_ISA_LANE_VY;
      else if (!strcmp(sfx, "_"))
         o->lane = SGX2_ISA_LANE_NONE;
      else if (!o->sfx[0] && strlen(sfx) < sizeof(o->sfx) &&
               (strspn(sfx, SWIZZLE_CHARS F16_BSEL_CONST_CHARS) == strlen(sfx) ||
                (sfx[0] == FMAD_CODE_CHAR && sfx[1] &&
                 strspn(sfx + 1, "0123456789") == strlen(sfx + 1))))
         /* a swizzle or a mask, or fmad4's code (p4): the forms that take one read it */
         snprintf(o->sfx, sizeof(o->sfx), "%s", sfx);
      else
         return fail(c, "unknown operand suffix '%s'", sfx);
      sfx = next;
   }

   int64_t v;
   if (*base == '#') {
      if (!parse_int(base + 1, &v))
         return fail(c, "bad immediate '%s'", base);
      o->file = SGX2_ISA_FILE_IMM;
      o->num = (uint32_t)v;
      return true;
   }

   char *br = strchr(base, '[');
   if (br) {
      /* bank[idx<k>+off] */
      *br = '\0';
      static const char *const ib[] = {"r", "o", "pa", "sa"};
      int b = LOOKUP(ib, base);
      unsigned k, off = 0;
      if (b < 0 || sscanf(br + 1, "idx%u+%u]", &k, &off) < 1)
         return fail(c, "bad indexed operand '%s'", base);
      o->file = SGX2_ISA_FILE_IX;
      o->ixbank = b;
      o->ixreg = k;
      o->num = off;
      return true;
   }

   for (unsigned i = 0; i < ARRAY_LEN(files); i++) {
      size_t l = strlen(files[i].prefix);
      if (!strncmp(base, files[i].prefix, l) &&
          isdigit((unsigned char)base[l]) && parse_int(base + l, &v)) {
         o->file = files[i].file;
         o->num = (uint32_t)v;
         return true;
      }
   }
   return fail(c, "bad operand '%s'", base);
}

static int
parse_pn(const char *s)
{
   if (s[0] == 'p' && s[1] >= '0' && s[1] <= '3' && !s[2])
      return s[1] - '0';
   return -1;
}

static bool
parse_hash(struct asm_ctx *c, const char *s, int64_t *v)
{
   s = trim((char *)s);
   if (*s != '#' || !parse_int(s + 1, v))
      return fail(c, "expected #value, got '%s'", s);
   return true;
}

/* A raw word of unknown: hex, with or without 0x. */
static bool
parse_raw(struct asm_ctx *c, char *s, uint32_t *v)
{
   char *end;
   s = trim(s);
   if (!*s)
      return fail(c, "expected a hex word, got '%s'", s);
   errno = 0;
   unsigned long long n = strtoull(s, &end, 16);
   if (*end || errno || n > UINT32_MAX || *s == '-')
      return fail(c, "expected a hex word, got '%s'", s);
   *v = n;
   return true;
}

static bool
parse_pred(const char *s, bool short_form, uint8_t *pred)
{
   static const char *const p3[] = {NULL, "p0",  "p1",  "p2",
                                    "p3", "!p0", "!p1", "pn"};
   static const char *const p2[] = {NULL, "p0", "p1", "!p0"};
   int v = short_form ? LOOKUP(p2, s) : LOOKUP(p3, s);
   if (v < 0)
      return false;
   *pred = v;
   return true;
}

static bool
is_int(enum sgx2_isa_opc opc)
{
   return opc == SGX2_ISA_OPC_IMA16 || opc == SGX2_ISA_OPC_IMAE ||
          opc == SGX2_ISA_OPC_IMA32;
}

static bool
is_lowp(enum sgx2_isa_opc opc)
{
   switch (opc) {
   case SGX2_ISA_OPC_SOP2:
   case SGX2_ISA_OPC_SOPWM:
   case SGX2_ISA_OPC_SOP3:
   case SGX2_ISA_OPC_SOP3L:
   case SGX2_ISA_OPC_LRP1:
   case SGX2_ISA_OPC_SOP3X:
   case SGX2_ISA_OPC_DOT3:
   case SGX2_ISA_OPC_DOT4:
   case SGX2_ISA_OPC_DOT3S:
   case SGX2_ISA_OPC_DOT4S:
   case SGX2_ISA_OPC_FPMA:
   case SGX2_ISA_OPC_IMA8:
      return true;
   default:
      return false;
   }
}

static bool
is_bitwise(enum sgx2_isa_opc opc)
{
   switch (opc) {
   case SGX2_ISA_OPC_AND:
   case SGX2_ISA_OPC_OR:
   case SGX2_ISA_OPC_XOR:
   case SGX2_ISA_OPC_SHL:
   case SGX2_ISA_OPC_ROL:
   case SGX2_ISA_OPC_SHR:
   case SGX2_ISA_OPC_ASR:
      return true;
   default:
      return false;
   }
}

/* The float forms, whose operands are register pairs (smp's are pairs
 * too but it is not a float form: its operands go through the generic
 * check). */
static bool
is_pair_form(enum sgx2_isa_opc opc)
{
   switch (sgx2_isa_opc_class(opc)) {
   case SGX2_ISA_CLASS_VAL_FMA:
   case SGX2_ISA_CLASS_VAL_FALU:
   case SGX2_ISA_CLASS_VAL_F16:
   case SGX2_ISA_CLASS_VAL_FDP:
   case SGX2_ISA_CLASS_VAL_FSCALAR:
   case SGX2_ISA_CLASS_VAL_MOVE:
      return true;
   default:
      return false;
   }
}

static const char *too_wide(const struct sgx2_isa_instr *I);

static bool
set_enum(const char *const *tbl, unsigned n, const char *v, uint8_t *out)
{
   char *end;
   if (!v || !*v)
      return false;
   long long num = strtoll(v, &end, 0);
   if (!*end) {
      if (num < 0 || num >= (long long)n)
         return false;
      *out = num;
      return true;
   }
   int i = lookup(tbl, n, v);
   if (i < 0)
      return false;
   *out = i;
   return true;
}

/*
 * The lowp selects: a name from the table, or "1-name" (one = 1-zero,
 * zero = 1-one). A number is the stored field value, the complement bit
 * included.
 */
static bool
parse_sel(const char *const *names, unsigned n, const char *s, uint8_t *v,
          bool *comp)
{
   int i;
   char *end;
   long long num = strtoll(s, &end, 0);
   *comp = false;
   if (*s && !*end) {
      unsigned bits = 0;
      while ((1u << bits) < n)
         bits++;
      if (num < 0 || num >= (2ll << bits))
         return false;
      *v = num & ((1u << bits) - 1);
      *comp = num >> bits;
      return true;
   }
   if (!strcmp(s, "one"))
      s = "1-zero";
   if (!strncmp(s, "1-", 2)) {
      *comp = true;
      s += 2;
   }
   if (!strcmp(s, "zero") || (s[0] == 'x' && s[1] >= '0' && s[1] <= '9')) {
      long long x = strcmp(s, "zero") ? strtoll(s + 1, &end, 10) : 0;
      if (strcmp(s, "zero") && (*end || x >= (long long)n))
         return false;
      i = !strcmp(s, "zero") ? lookup(names, n, "zero") : (int)x;
      if (i < 0)
         return false;
   } else {
      i = lookup(names, n, s);
   }
   if (i < 0 || i >= (int)n)
      return false;
   *v = i;
   return true;
}

#define SEL(tbl, s, v, c) parse_sel(tbl, ARRAY_LEN(tbl), s, v, c)

static const char *const sop2_c1[] = {"zero", "s1",   "s2",  "s1a",
                                      "s2a",  "asat", "k18", NULL};
static const char *const sop2_c2[] = {"zero", "s1",   "s2",  "s1a",
                                      "s2a",  "asat", "k19", NULL};
static const char *const sop2_a1[] = {"zero", "s1a", "s2a", "k18"};
static const char *const sop2_a2[] = {"zero", "s1a", "s2a", "k19"};
static const char *const sopwm_c[] = {"zero", "asat", "s1", "s1a",
                                      NULL,   NULL,   "s2", "s2a"};
static const char *const sop3_c[] = {"zero", "asat", "s1", "s1a",
                                     "s0",   "s0a",  "s2", "s2a"};
static const char *const sop3_a[] = {"zero", "s0a", "s1a", "s2a"};
static const char *const sop3_a1[] = {"zero", "s1a"};
static const char *const sop3_a2[] = {"zero", "s2a"};
static const char *const lrp1_l1[] = {"zero", "s1"};
static const char *const lrp1_l2[] = {"zero", "s2"};
static const char *const lrp1_cs[] = {"s0", "s0a"};
static const char *const sop3x_p[] = {"s1.s2", "s1.1-s2", "one.s2", "1-s1.s2"};
static const char *const dot_a[] = {"zero", "s1a", "s2a", "x3"};
static const char *const dot_scale[] = {"x1", "x2", "x4", "x8"};
static const char *const ima8_c0[] = {"s0", "s1", "s0a", "s1a"};
static const char *const ima8_c1[] = {"s1", "s1a"};
static const char *const ima8_c2[] = {"s2", "s2a"};
static const char *const ima8_a0[] = {"s0a", "s1a"};
static const char *const ops4[] = {"add", "sub", "min", "max"};
/* fdual's ops (sgx2.xml #fdual2-pop and #fdual2-sop) */
static const char *const fdual_pop[] = {"op0", "dp3", "ssq", "mul", "mad", "add", "mul1", "sub"};
static const char *const fdual_sop[] = {"mad", "dp3", "ssq", "mul", "add", "mov", "rsq", "rcp"};

/* Bracket items: "name" or "name=value". */
static bool
parse_item(struct asm_ctx *c, struct sgx2_isa_instr *I, char *item)
{
   char *eq = strchr(item, '=');
   const char *val = NULL;
   int64_t v = 0;
   if (eq) {
      *eq = '\0';
      val = eq + 1;
      if (!parse_int(val, &v))
         v = -1;
   }

   /* class 0x02's A swizzle by its code, for the codes without a known one */
   if (sgx2_isa_opc_class(I->opc) == SGX2_ISA_CLASS_VAL_F16 &&
       !strcmp(item, "asw") && eq && v >= 0)
      return (v <= SGX2_ISA_F16_ASW_MAX && STORE(I->f16.asw, v)) ||
             fail(c, "%s doesn't fit its field", val);

   /* the lane move's items (class 0x07, move and movp) */
   if (I->opc == SGX2_ISA_OPC_MOVE || I->opc == SGX2_ISA_OPC_MOVP) {
#define FLAG(name, field)                                                     \
   if (!strcmp(item, name) && !eq) { I->lmov.field = true; return true; }
#define VAL(name, field)                                                      \
   if (!strcmp(item, name) && eq && v >= 0)                                    \
      return STORE(I->lmov.field, v) || fail(c, "%s doesn't fit its field", val);
      VAL("db", db) VAL("d", d) VAL("sb", sb) VAL("rpt", rpt)
      FLAG("f16", f16) FLAG("end", end) FLAG("stop", stop)
      if (I->opc == SGX2_ISA_OPC_MOVE) {
         VAL("sv", sv) VAL("c", c) FLAG("x1", x1)
      } else {
         VAL("s", sv)
      }
#undef FLAG
#undef VAL
   }

   /* the bits with no known meaning, by their names in this class (first:
    * class 0x08's h12_15 isn't test's) */
   for (unsigned u = 0; eq && u < SGX2_ISA_UNNAMED_COUNT; u++) {
      const struct sgx2_isa_unnamed_field *f = &sgx2_isa_unnamed_fields[u];
      if (strcmp(item, f->text) ||
          sgx2_isa_unnamed_class(u) != sgx2_isa_opc_class(I->opc) ||
          (f->opc != SGX2_ISA_OPC_NONE && f->opc != I->opc))
         continue;
      if (v < 0 || v > sgx2_isa_unnamed_max(u))
         return fail(c, "%s doesn't fit its field", val);
      I->unnamed[u] = v ^ f->usual;
      return true;
   }

   /* clang-format off */
#define FLAG(name, field)                                                     \
   if (!strcmp(item, name) && !eq) { I->field = true; return true; }
#define VAL(name, field)                                                      \
   if (!strcmp(item, name) && eq && v >= 0)                                    \
      return STORE(I->field, v) || fail(c, "%s doesn't fit its field", val);
   FLAG("skipinv", skipinv) FLAG("nosched", nosched) FLAG("syncs", syncs)
   FLAG("end_guess", end_guess) FLAG("fmt", fmt) FLAG("moe", moe)
   FLAG("f2_0", f2_0) FLAG("partial", partial) FLAG("preinc", preinc)
   FLAG("postinc", postinc) FLAG("range", range) FLAG("f2_2", f2_2)
   FLAG("f2_3", f2_3) FLAG("f2_9", f2_9) FLAG("f3_13", f3_13)
   FLAG("syncend", syncend) FLAG("xsyncend", xsyncend) FLAG("link", link)
   FLAG("f1_22", f1_22) FLAG("f2_26", f2_26) FLAG("f3_5", f3_5)
   FLAG("h13", h13)
   VAL("drc", drc) VAL("chan", chan) VAL("rot", rot) VAL("h12_15", h12_15)
   VAL("lim0", lim[0]) VAL("lim1", lim[1]) VAL("lim2", lim[2])
   VAL("am0", am4[0]) VAL("am1", am4[1]) VAL("am2", am4[2]) VAL("am3", am4[3])
   FLAG("s0f13", s0f13)
   VAL("ai", fdual.ai) VAL("asw", fdual.asw) VAL("bi", fdual.bi)
   VAL("bsw", fdual.bsw) VAL("sd", fdual.sd) VAL("smask", fdual.smask)
   VAL("route", fdual.route) FLAG("neg", fdual.neg)
#undef FLAG
#undef VAL
   /* clang-format on */

   /* the bitwise classes' h21 only (no effect seen on the hardware) */
   if (is_bitwise(I->opc) && !strcmp(item, "h21") && !eq)
      return I->h21 = true;

   /* emit's fields only, so no other form grows a spelling the encoder
    * would drop */
   /* idf's h14 (path=1 counts against an event task's ten) */
   if (I->opc == SGX2_ISA_OPC_IDF && !strcmp(item, "path") && eq && v >= 0)
      return (v <= 1 && STORE(I->path, v)) || fail(c, "%s doesn't fit its field", val);
   if (I->opc == SGX2_ISA_OPC_WDF && !strcmp(item, "texf32") && !eq) {
      I->tex_f32 = true;
      return true;
   }
   if (I->opc == SGX2_ISA_OPC_EMIT) {
#define FLAG(name, field)                                                     \
   if (!strcmp(item, name) && !eq) { I->field = true; return true; }
#define VAL(name, field)                                                      \
   if (!strcmp(item, name) && eq && v >= 0)                                    \
      return STORE(I->field, v) || fail(c, "%s doesn't fit its field", val);
      FLAG("f10", f10) FLAG("f12", f12) FLAG("f13", f13)
      FLAG("f3_20", f3_20) FLAG("sa", emit_sa)
      VAL("n", n) VAL("imm", imm)
#undef FLAG
#undef VAL
   }


   /* phas.i's wait, and its end (the phas.i.end form) */
   if ((I->opc == SGX2_ISA_OPC_PHAS_I || I->opc == SGX2_ISA_OPC_PHAS_I_END) && !strcmp(item, "wait") &&
       eq && v >= 0)
      return STORE(I->wait, v) || fail(c, "%s doesn't fit its field", val);
   if ((I->opc == SGX2_ISA_OPC_PHAS_I || I->opc == SGX2_ISA_OPC_PHAS_I_END) && !strcmp(item, "end") &&
       !eq) {
      I->opc = SGX2_ISA_OPC_PHAS_I_END;
      return true;
   }
   /* atst8's h18 ends its phase (the stock discard program) */
   if ((I->opc == SGX2_ISA_OPC_ATST8 || I->opc == SGX2_ISA_OPC_DEPTHF) && !strcmp(item, "end") &&
       !eq)
      return I->end_guess = true;

   /* h18 is confirmed as the end flag in nop, emit and the pack (usse2-isa.md;
    * sgx544-a31.md "TA bring-up" for the emit that ends a task) */
   if (!strcmp(item, "end") && !eq &&
       (I->opc == SGX2_ISA_OPC_NOP || I->opc == SGX2_ISA_OPC_EMIT ||
        I->opc == SGX2_ISA_OPC_PCK))
      return I->end_guess = true;

   if (!strcmp(item, "nodst") && eq && v >= 0) {
      I->has_nodst = true;
      return STORE(I->nodst, v) || fail(c, "%s doesn't fit its field", val);
   }
   if (!strcmp(item, "rpt") && eq && v >= 1)
      return STORE(I->rpt, v) || fail(c, "%s doesn't fit its field", val);

   if (is_int(I->opc)) {
      static const struct {
         const char *name;
         size_t off;
      } flags[] = {
#define F(n) {#n, offsetof(struct sgx2_isa_instr, n)}
         F(sat), F(dflag1), F(s0hi), F(s1hi), F(s2hi), F(cout), F(negp),
#undef F
      };
      if (!eq) {
         for (unsigned i = 0; i < ARRAY_LEN(flags); i++) {
            if (!strcmp(item, flags[i].name)) {
               *(bool *)((char *)I + flags[i].off) = true;
               return true;
            }
         }
         if (!strcmp(item, "cin") && I->opc == SGX2_ISA_OPC_IMAE)
            return I->cin = true;
      } else {
         if (!strcmp(item, "f1"))
            return (set_enum(fmt8, ARRAY_LEN(fmt8), val, &I->f1) && ++I->f1) ||
                   fail(c, "bad f1 '%s'", val);
         if (!strcmp(item, "f2"))
            return (set_enum(fmt8, ARRAY_LEN(fmt8), val, &I->f2) && ++I->f2) ||
                   fail(c, "bad f2 '%s'", val);
         if (!strcmp(item, "t2"))
            return set_enum(imae_t2, ARRAY_LEN(imae_t2), val, &I->t2) ||
                   fail(c, "bad t2 '%s'", val);
         if (!strcmp(item, "ci")) {
            static const char *const ci[] = {"i0", "i1"};
            return set_enum(ci, ARRAY_LEN(ci), val, &I->ci) ||
                   fail(c, "bad ci '%s'", val);
         }
         if (!strcmp(item, "hi") && I->opc == SGX2_ISA_OPC_IMA32) {
            static const char *const hi[] = {NULL, NULL, NULL, NULL,
                                             "i0", "i1", "i2"};
            if (v >= 0)
               return STORE(I->hi, v) ||
                      fail(c, "%s doesn't fit its field", val);
            return set_enum(hi, ARRAY_LEN(hi), val, &I->hi) ||
                   fail(c, "bad hi '%s'", val);
         }
         if (!strcmp(item, "cin") && I->opc == SGX2_ISA_OPC_IMA32) {
            static const char *const cin[] = {NULL, "i0", "i1", "i2"};
            return set_enum(cin, ARRAY_LEN(cin), val, &I->cin3) ||
                   fail(c, "bad cin '%s'", val);
         }
         if (!strcmp(item, "f2_15") && v >= 0)
            return STORE(I->f2_15, v) ||
                   fail(c, "%s doesn't fit its field", val);
      }
   }

   /*
    * The lowp classes. Each select is a value and a complement flag
    * ("1-x"); a select a form doesn't have, and a flag it doesn't have,
    * are refused here so the encoder can't drop them.
    */
   if (is_lowp(I->opc)) {
      bool sop2 = I->opc == SGX2_ISA_OPC_SOP2;
      bool sopwm = I->opc == SGX2_ISA_OPC_SOPWM;
      bool sop3 = I->opc == SGX2_ISA_OPC_SOP3;
      bool sop3l = I->opc == SGX2_ISA_OPC_SOP3L;
      bool lrp1 = I->opc == SGX2_ISA_OPC_LRP1;
      bool sop3x = I->opc == SGX2_ISA_OPC_SOP3X;
      bool dot = I->opc == SGX2_ISA_OPC_DOT3 || I->opc == SGX2_ISA_OPC_DOT4 ||
                 I->opc == SGX2_ISA_OPC_DOT3S || I->opc == SGX2_ISA_OPC_DOT4S;
      bool ima8 = I->opc == SGX2_ISA_OPC_FPMA || I->opc == SGX2_ISA_OPC_IMA8;

      if (!eq) {
         static const struct {
            const char *name;
            size_t off;
         } flags[] = {
#define F(n) {#n, offsetof(struct sgx2_isa_instr, n)}
            F(cs1c), F(as1c), F(aneg),   /* sop2 */
            F(arev),                     /* sop3 */
            F(cneg),                     /* sop3l */
            F(f4), F(f6), F(s1c), F(s2c), F(s1ac), /* dot */
#undef F
         };
         for (unsigned i = 0; i < ARRAY_LEN(flags); i++) {
            if (!strcmp(item, flags[i].name)) {
               *(bool *)((char *)I + flags[i].off) = true;
               return true;
            }
         }
         /* fpma's own flags: its A1C/A2C are plain bits, not select
          * complements as in the other forms */
         if (ima8) {
            if (!strcmp(item, "sat"))
               return I->sat = true;
            if (!strcmp(item, "a1c"))
               return I->a1c = true;
            if (!strcmp(item, "a2c"))
               return I->a2c = true;
         }
      } else if (!strcmp(item, "mask") && sopwm && v >= 0)
         return (v <= 15 && STORE(I->mask, v)) ||
                fail(c, "%s doesn't fit its field", val);
      else if (!strcmp(item, "c1")) {
         if (sop2)
            return SEL(sop2_c1, val, &I->c1, &I->c1c) ||
                   fail(c, "bad c1 '%s'", val);
         if (sopwm)
            return SEL(sopwm_c, val, &I->c1, &I->c1c) ||
                   fail(c, "bad c1 '%s'", val);
         if (sop3 || sop3l || lrp1 || sop3x)
            return SEL(sop3_c, val, &I->c1, &I->c1c) ||
                   fail(c, "bad c1 '%s'", val);
         if (ima8)
            return SEL(ima8_c1, val, &I->c1, &I->c1c) ||
                   fail(c, "bad c1 '%s'", val);
      } else if (!strcmp(item, "c2")) {
         if (sop2)
            return SEL(sop2_c2, val, &I->c2, &I->c2c) ||
                   fail(c, "bad c2 '%s'", val);
         if (sopwm)
            return SEL(sopwm_c, val, &I->c2, &I->c2c) ||
                   fail(c, "bad c2 '%s'", val);
         if (sop3 || sop3l || lrp1 || sop3x)
            return SEL(sop3_c, val, &I->c2, &I->c2c) ||
                   fail(c, "bad c2 '%s'", val);
         if (ima8)
            return SEL(ima8_c2, val, &I->c2, &I->c2c) ||
                   fail(c, "bad c2 '%s'", val);
      } else if (!strcmp(item, "c0") && ima8)
         return SEL(ima8_c0, val, &I->c0, &I->c0c) ||
                fail(c, "bad c0 '%s'", val);
      else if (!strcmp(item, "a0") && ima8)
         return SEL(ima8_a0, val, &I->a0, &I->a0c) ||
                fail(c, "bad a0 '%s'", val);
      else if (!strcmp(item, "a1")) {
         if (sop2)
            return SEL(sop2_a1, val, &I->a1, &I->a1c) ||
                   fail(c, "bad a1 '%s'", val);
         if (sop3l || sop3x)
            return SEL(sop3_a1, val, &I->a1, &I->a1c) ||
                   fail(c, "bad a1 '%s'", val);
         if (dot)
            return SEL(dot_a, val, &I->a1, &I->a1c) ||
                   fail(c, "bad a1 '%s'", val);
      } else if (!strcmp(item, "a2")) {
         if (sop2)
            return SEL(sop2_a2, val, &I->a2, &I->a2c) ||
                   fail(c, "bad a2 '%s'", val);
         if (sop3l || sop3x)
            return SEL(sop3_a2, val, &I->a2, &I->a2c) ||
                   fail(c, "bad a2 '%s'", val);
         if (dot)
            return SEL(dot_a, val, &I->a2, &I->a2c) ||
                   fail(c, "bad a2 '%s'", val);
      } else if (!strcmp(item, "a") && I->opc == SGX2_ISA_OPC_SOP3)
         return SEL(sop3_a, val, &I->asel, &I->aselc) ||
                fail(c, "bad a '%s'", val);
      else if (!strcmp(item, "l1") && lrp1)
         return SEL(lrp1_l1, val, &I->l1, &I->l1c) ||
                fail(c, "bad l1 '%s'", val);
      else if (!strcmp(item, "l2") && lrp1)
         return SEL(lrp1_l2, val, &I->l2, &I->l2c) ||
                fail(c, "bad l2 '%s'", val);
      else if (!strcmp(item, "cs")) {
         if (lrp1)
            return set_enum(lrp1_cs, ARRAY_LEN(lrp1_cs), val, &I->lcs) ||
                   fail(c, "bad cs '%s'", val);
         if (dot) {
            const char *x = val;
            if (x[0] == 'c' && x[1] == 'x')
               x++;
            return set_enum(dot_scale, ARRAY_LEN(dot_scale), x, &I->dcs) ||
                   fail(c, "bad cs '%s'", val);
         }
      } else if (!strcmp(item, "as") && dot) {
         const char *x = val;
         if (x[0] == 'a' && x[1] == 'x')
            x++;
         return set_enum(dot_scale, ARRAY_LEN(dot_scale), x, &I->das) ||
                fail(c, "bad as '%s'", val);
      } else if (!strcmp(item, "p") && sop3x)
         return set_enum(sop3x_p, ARRAY_LEN(sop3x_p), val, &I->p) ||
                fail(c, "bad p '%s'", val);
      else if (!strcmp(item, "cop")) {
         static const char *const ops2[] = {"add", "sub"};
         /* #cop2 (sop3, sop3l) holds 0-1 only */
         if (!(sop2 || sopwm || I->opc == SGX2_ISA_OPC_SOP3 || sop3l))
            return false;
         return set_enum(sop2 || sopwm ? ops4 : ops2,
                         sop2 || sopwm ? ARRAY_LEN(ops4) : 2,
                         val, &I->cop) ||
                fail(c, "bad cop '%s'", val);
      } else if (!strcmp(item, "aop")) {
         static const char *const ops2[] = {"add", "sub"};
         /* #aop2 (sop3, lrp1) holds 0-1 only */
         if (!(sop2 || sopwm || I->opc == SGX2_ISA_OPC_SOP3 || lrp1))
            return false;
         return set_enum(sop2 || sopwm ? ops4 : ops2,
                         sop2 || sopwm ? ARRAY_LEN(ops4) : 2,
                         val, &I->aop) ||
                fail(c, "bad aop '%s'", val);
      }
   }
   return fail(c, "unknown item '%s'", item);
}

/*
 * Operand patterns: D dst, 0/1/2 src slots, P pdst (pN), T #target,
 * L smlsi operand, V a MOE value (smoa, smr, smbo, imo: #n, 10 or 12 bits),
 * K a lock number (#0-#7), M #imm (limm), R a raw hex word (unknown), X a core
 * register index (#imm into imm, or a register into src2: ldr, str), Y str's
 * data (a register, or #imm, into src1).
 */
static bool
parse_operands(struct asm_ctx *c, struct sgx2_isa_instr *I, const char *pat,
               char **ops, unsigned nops)
{
   unsigned vi = 0, ri = 0;
   uint32_t raw[2] = {0, 0};

   if (strlen(pat) != nops)
      return fail(c, "wrong operand count for pattern %s", pat);

   for (unsigned i = 0; i < nops; i++) {
      char *s = trim(ops[i]);
      int64_t v;
      int p;
      switch (pat[i]) {
      case 'D':
         if (!parse_operand(c, s, &I->dst))
            return false;
         break;
      case '0':
      case '1':
      case '2':
         if (!parse_operand(c, s, &I->src[pat[i] - '0']))
            return false;
         break;
      case 'P':
         p = parse_pn(s);
         if (p < 0)
            return fail(c, "expected pN, got '%s'", s);
         I->pdst = p;
         break;
      case 'T':
         if (!parse_hash(c, s, &v))
            return false;
         if (!STORE(I->target, v))
            return fail(c, "%s doesn't fit its field", s);
         break;
      case 'L':
         if (!strncmp(s, "#0.", 3) && strlen(s) == 7) {
            unsigned sw = 0;
            for (unsigned k = 0; k < SGX2_ISA_SMLSI_LANES; k++) {
               const char *ch = strchr("xyzw", s[3 + k]);
               if (!ch || !*ch)
                  return fail(c, "bad swizzle '%s'", s);
               sw |= (ch - "xyzw") << (SGX2_ISA_SMLSI_LANE_BITS * k);
            }
            I->swzf[vi] = true;
            I->v[vi++] = sw;
         } else {
            if (!parse_hash(c, s, &v))
               return false;
            if (v < SGX2_ISA_SMLSI_STEP_MIN || v > SGX2_ISA_SMLSI_STEP_MAX)
               return fail(c, "%s doesn't fit its field", s);
            I->v[vi++] = v & SGX2_ISA_SMLSI_STEP_MASK;
         }
         break;
      case 'V':
         if (!parse_hash(c, s, &v))
            return false;
         if (v < SGX2_ISA_MOE_VALUE_MIN || v > SGX2_ISA_MOE_VALUE_MAX)
            return fail(c, "%s doesn't fit its field", s);
         I->v[vi++] = v;
         break;
      case 'K':
         if (!parse_hash(c, s, &v))
            return false;
         if (v < 0 || v >= SGX2_ISA_LOCKS)
            return fail(c, "%s is not a lock (#0-#7)", s);
         I->n = v;
         break;
      case 'N':
         if (!parse_hash(c, s, &v))
            return false;
         if (!STORE(I->temps4, v))
            return fail(c, "%s doesn't fit its field", s);
         break;
      case 'M':
         if (!parse_hash(c, s, &v))
            return false;
         I->imm = (uint32_t)v;
         break;
      case 'R':
         if (!parse_raw(c, s, &raw[ri++]))
            return false;
         break;
      case 'X':
         if (*s == '#') {
            if (!parse_hash(c, s, &v))
               return false;
            if (v < 0 || v > SGX2_ISA_CREG_INDEX_MAX)
               return fail(c, "%s doesn't fit its field", s);
            I->imm = (uint32_t)v;
         } else if (!parse_operand(c, s, &I->src[2])) {
            return false;
         }
         break;
      case 'Y':
         if (!parse_operand(c, s, &I->src[1]))
            return false;
         break;
      default:
         return fail(c, "bad pattern %s", pat);
      }
   }
   if (ri)
      I->raw = raw[0] | (uint64_t)raw[1] << 32;
   return true;
}

static const struct {
   const char *name;
   enum sgx2_isa_opc opc;
   const char *ops;
} simple[] = {
   {"and", SGX2_ISA_OPC_AND, "D12"},     {"or", SGX2_ISA_OPC_OR, "D12"},
   {"xor", SGX2_ISA_OPC_XOR, "D12"},     {"shl", SGX2_ISA_OPC_SHL, "D12"},
   {"rol", SGX2_ISA_OPC_ROL, "D12"},     {"shr", SGX2_ISA_OPC_SHR, "D12"},
   {"asr", SGX2_ISA_OPC_ASR, "D12"},     {"ima16", SGX2_ISA_OPC_IMA16, "D012"},
   {"imae", SGX2_ISA_OPC_IMAE, "D012"},  {"ima32", SGX2_ISA_OPC_IMA32, "D012"},
   {"ba", SGX2_ISA_OPC_BA, "T"},         {"br", SGX2_ISA_OPC_BR, "T"},
   {"lapc", SGX2_ISA_OPC_LAPC, ""},      {"nop", SGX2_ISA_OPC_NOP, ""},
   {"wdf", SGX2_ISA_OPC_WDF, ""},        {"limm", SGX2_ISA_OPC_LIMM, "DM"},
   {"smlsi", SGX2_ISA_OPC_SMLSI, "LLLL"},
   {"fa440700", SGX2_ISA_OPC_FA440700, ""}, {"atst8", SGX2_ISA_OPC_ATST8, "D012"},
   {"depthf", SGX2_ISA_OPC_DEPTHF, "012"},
   {"suspend", SGX2_ISA_OPC_SUSPEND, ""}, {"idf", SGX2_ISA_OPC_IDF, ""},
   {"lock", SGX2_ISA_OPC_LOCK, "K"},     {"release", SGX2_ISA_OPC_RELEASE, "K"},
   {"smoa", SGX2_ISA_OPC_SMOA, "VVVV"},  {"smr", SGX2_ISA_OPC_SMR, "VVVV"},
   {"smbo", SGX2_ISA_OPC_SMBO, "VVVV"},  {"imo", SGX2_ISA_OPC_IMO, "VVVV"},
   {"ima8", SGX2_ISA_OPC_IMA8, "D012"},  {"adif", SGX2_ISA_OPC_ADIF, "D12"},
   {"adifsum", SGX2_ISA_OPC_ADIFSUM, "D012"}, {"rlp", SGX2_ISA_OPC_RLP, "D1P"},
   {"setl", SGX2_ISA_OPC_SETL, "1"},     {"savl", SGX2_ISA_OPC_SAVL, "D"},
   {"ldr", SGX2_ISA_OPC_LDR, "DX"},      {"str", SGX2_ISA_OPC_STR, "XY"},
   {"fma", SGX2_ISA_OPC_FMA, "D012"},
   {"fmul", SGX2_ISA_OPC_FMUL, "D21"},   {"fadd", SGX2_ISA_OPC_FADD, "D21"},
   {"fmul16", SGX2_ISA_OPC_FMUL16, "D01"}, {"fadd16", SGX2_ISA_OPC_FADD16, "D01"},
   {"fsubfl16", SGX2_ISA_OPC_FSUBFL16, "D01"}, {"fsub16b", SGX2_ISA_OPC_FSUB16B, "D01"},
   {"fsub16", SGX2_ISA_OPC_FSUB16, "D01"}, {"fmin16", SGX2_ISA_OPC_FMIN16, "D01"},
   {"fmax16", SGX2_ISA_OPC_FMAX16, "D01"}, {"fdp4_16", SGX2_ISA_OPC_FDP4_16, "D01"},
   {"fsub", SGX2_ISA_OPC_FSUB, "D21"},   {"ffrc", SGX2_ISA_OPC_FFRC, "D21"},
   {"fdsx", SGX2_ISA_OPC_FDSX, "D21"},   {"fdsy", SGX2_ISA_OPC_FDSY, "D21"},
   {"fmin", SGX2_ISA_OPC_FMIN, "D21"},   {"fmax", SGX2_ISA_OPC_FMAX, "D21"},
   {"fdp2", SGX2_ISA_OPC_FDP2, "D21"},   {"frcp", SGX2_ISA_OPC_FRCP, "D1"},
   {"frsq", SGX2_ISA_OPC_FRSQ, "D1"},    {"flog2", SGX2_ISA_OPC_FLOG2, "D1"},
   {"fexp2", SGX2_ISA_OPC_FEXP2, "D1"},
   {"fdp3", SGX2_ISA_OPC_FDP, "D01"},    {"fdp4", SGX2_ISA_OPC_FDP, "D01"},
   {"c03", SGX2_ISA_OPC_FDP, "D01"},     {"pck", SGX2_ISA_OPC_PCK, "D12"},
   {"fmad4", SGX2_ISA_OPC_FDP, "D012"},
   {"fmul4", SGX2_ISA_OPC_FDP, "D01"},   {"fadd4", SGX2_ISA_OPC_FDP, "D02"},
   {"vmov", SGX2_ISA_OPC_VMOV, "D12"},   {"movi", SGX2_ISA_OPC_VMOV, "D12"},
   {"sop2", SGX2_ISA_OPC_SOP2, "D12"},   {"sopwm", SGX2_ISA_OPC_SOPWM, "D12"},
   {"sop3", SGX2_ISA_OPC_SOP3, "D012"},  {"sop3l", SGX2_ISA_OPC_SOP3L, "D012"},
   {"lrp1", SGX2_ISA_OPC_LRP1, "D012"},  {"sop3x", SGX2_ISA_OPC_SOP3X, "D012"},
   {"dot3", SGX2_ISA_OPC_DOT3, "D12"},   {"dot4", SGX2_ISA_OPC_DOT4, "D12"},
   {"dot3s", SGX2_ISA_OPC_DOT3S, "D012"}, {"dot4s", SGX2_ISA_OPC_DOT4S, "D012"},
   {"fpma", SGX2_ISA_OPC_FPMA, "D012"},
};

/* Forms with no predicate field reject a prefix. */
static bool
has_pred(enum sgx2_isa_opc opc)
{
   switch (opc) {
   case SGX2_ISA_OPC_NOP:
   case SGX2_ISA_OPC_WDF:
   case SGX2_ISA_OPC_EMIT:
   case SGX2_ISA_OPC_FA440700:
   case SGX2_ISA_OPC_SUSPEND:
   case SGX2_ISA_OPC_IDF:
   case SGX2_ISA_OPC_LOCK:
   case SGX2_ISA_OPC_RELEASE:
   case SGX2_ISA_OPC_SMOA:
   case SGX2_ISA_OPC_SMR:
   case SGX2_ISA_OPC_SMBO:
   case SGX2_ISA_OPC_IMO:
   case SGX2_ISA_OPC_FDUAL:
   case SGX2_ISA_OPC_PHAS_I:
   case SGX2_ISA_OPC_PHAS_I_END:
   case SGX2_ISA_OPC_LDR:
   case SGX2_ISA_OPC_LDR_R:
   case SGX2_ISA_OPC_SMLSI:
   case SGX2_ISA_OPC_MOVE:
   case SGX2_ISA_OPC_MOVP:
   case SGX2_ISA_OPC_SEL:
      return false;
   default:
      /* the float forms: no bit is known to be a predicate */
      return !is_pair_form(opc);
   }
}

/* Split "a, b, c" at commas. */
static unsigned
split_operands(char *s, char **ops, unsigned max)
{
   unsigned n = 0;
   s = trim(s);
   if (!*s)
      return 0;
   ops[n++] = s;
   for (char *p = s; *p && n < max; p++) {
      if (*p == ',') {
         *p = '\0';
         ops[n++] = p + 1;
      }
   }
   return n;
}

/*
 * A pair operand names the pair's first register, so its number is even
 * and below 128; the bank is r, o, pa or b3_ (srca: r or pa).
 */
static bool
pair_operand(struct asm_ctx *c, const struct sgx2_isa_src *o, bool srca,
             const char *what)
{
   bool bank = o->file == SGX2_ISA_FILE_R || o->file == SGX2_ISA_FILE_PA ||
               (!srca && (o->file == SGX2_ISA_FILE_O ||
                          o->file == SGX2_ISA_FILE_B3));

   if (!bank || o->fmt != SGX2_ISA_FMT_NONE)
      return fail(c, "%s isn't a register pair of a bank it can name", what);
   if (o->num % SGX2_ISA_REGS_PER_PAIR ||
       o->num / SGX2_ISA_REGS_PER_PAIR > SGX2_ISA_PSRC_NUM_MASK)
      return fail(c, "%s: a pair is named by its first, even, register below 128",
                  what);
   return true;
}

/* A pair source's lane suffix and modifiers, against what its slot has. */
static bool
pair_source(struct asm_ctx *c, const struct sgx2_isa_src *o, unsigned lanes,
            bool neg, bool abs, const char *what)
{
   if (o->lane == SGX2_ISA_LANE_NONE || !(lanes & BIT(o->lane)) || o->sfx[0])
      return fail(c, "%s doesn't take that lane suffix", what);
   if (o->neg && !neg)
      return fail(c, "%s has no negate", what);
   if (o->abs && !abs)
      return fail(c, "%s has no absolute value", what);
   return true;
}

/* The text's B orders of class 0x03 (l18-21), by code. */
static const char *const fdp_border[SGX2_ISA_FDP_BORDERS] = {
   "xxxx", "yyyy", "zzzz", "wwww", "xyzw", "yzww", "xyzz", "xxyz",
   "xyxy", "xywz", "zxyw", "zwzw", "yzxz", "xxyy", "xzww", "xyzx",
};

/* Four lane letters into codes: the position of each in letters. */
static bool
parse_sels(const char *sfx, const char *letters, uint8_t *sel)
{
   if (strlen(sfx) != SGX2_ISA_FDP_LANES)
      return false;
   for (unsigned k = 0; k < SGX2_ISA_FDP_LANES; k++) {
      const char *ch = strchr(letters, sfx[k]);
      if (!ch)
         return false;
      sel[k] = ch - letters;
   }
   return true;
}

/*
 * fdp3 / fdp4 / c03 dst, A.sel, i<n>.order: A a pair source with its four
 * lane selects (x y z w, 0 for zero, 5-7 the codes never seen), and -, | |
 * for the sum's negate and A's abs; B is i0 or i1 with an order from the
 * table, and | | for its abs. The destination was checked as a pair.
 */
static bool
fdp_operands(struct asm_ctx *c, struct sgx2_isa_instr *I)
{
   struct sgx2_isa_src *a = &I->src[0], *b = &I->src[1];
   int order = -1;

   if (!pair_operand(c, a, false, "A"))
      return false;
   if (a->lane != SGX2_ISA_LANE_XY || !parse_sels(a->sfx, SWIZZLE_CHARS, I->sel))
      return fail(c, "A takes four lane selects (r0.xyzw), not '%s'", a->sfx);
   if (b->file != SGX2_ISA_FILE_I || b->num > SGX2_ISA_FDP_B_VAL_MAX ||
       b->fmt || b->neg || b->lane != SGX2_ISA_LANE_XY)
      return fail(c, "B is i0 or i1 with an order (i0.xyzw)%s", "");
   for (unsigned k = 0; k < SGX2_ISA_FDP_BORDERS; k++) {
      if (!strcmp(b->sfx, fdp_border[k]))
         order = k;
   }
   if (order < 0)
      return fail(c, "B's order '%s' isn't one the field has", b->sfx);
   I->border = order;
   if (I->src[2].file != SGX2_ISA_FILE_NONE)
      return fail(c, "a dot product has two sources%s", "");
   a->sfx[0] = b->sfx[0] = '\0';
   return true;
}



static bool
fmad_code(struct asm_ctx *c, const struct sgx2_isa_src *o, const char *what, unsigned limit,
          unsigned *code)
{
   int64_t v;
   if (o->sfx[0] != FMAD_CODE_CHAR || !parse_int(o->sfx + 1, &v) || v < 0 || v >= limit)
      return fail(c, "%s takes a code its field holds (.p4)", what);
   *code = v;
   return true;
}

/*
 * fmad4 dst, A.p<n>, i<n>.p<n>, i<n>.p<n>: dst = A * B + C into a pair; A a
 * pair source (the run of four from it) with -, | | for the product's negate
 * and A's abs; B i0-i3 (l28 and l29; i0 and i1 seen) with | | for its abs; C
 * i0-i3 with - and | |. A's code takes a sixth bit, l11 (never set: open).
 */
static bool
fmad_operands(struct asm_ctx *c, struct sgx2_isa_instr *I)
{
   struct sgx2_isa_src *a = &I->src[0], *b = &I->src[1], *cc = &I->src[2];
   unsigned acode, bcode, ccode;

   if (!pair_operand(c, a, false, "A") || a->lane != SGX2_ISA_LANE_XY ||
       !fmad_code(c, a, "A", SGX2_ISA_FMAD_A_CODES, &acode))
      return false;
   if (b->file != SGX2_ISA_FILE_I || b->num >= SGX2_ISA_I_REGS || b->fmt || b->neg ||
       b->lane != SGX2_ISA_LANE_XY)
      return fail(c, "B is i0-i3 with a code (i0.p4)%s", "");
   if (!fmad_code(c, b, "B", SGX2_ISA_FMAD_CODES, &bcode))
      return false;
   if (cc->file != SGX2_ISA_FILE_I || cc->num >= SGX2_ISA_I_REGS || cc->fmt ||
       cc->lane != SGX2_ISA_LANE_XY)
      return fail(c, "C is i0-i3 with a code (i1.p4)%s", "");
   if (!fmad_code(c, cc, "C", SGX2_ISA_FMAD_CODES, &ccode))
      return false;
   sgx2_isa_fmad_pack(I, acode, bcode, cc->num, ccode, cc->abs, cc->neg);
   I->unnamed[SGX2_ISA_UNNAMED_C03_L29] =
      (b->num >> SGX2_ISA_FMAD_B_REG_HIGH_SHIFT) ^ SGX2_ISA_C03_L29_VAL_USUAL;
   b->num &= SGX2_ISA_FDP_B_VAL_MAX;
   cc->file = SGX2_ISA_FILE_NONE;
   cc->num = 0;
   cc->neg = cc->abs = false;
   a->sfx[0] = b->sfx[0] = cc->sfx[0] = '\0';
   return true;
}


/*
 * fmul4 dst, A.p<n>, i<n>.p<n>: dst = A * B (class 0x03 width 6); fadd4 dst, A.p<n>,
 * i<n>.p<n>: dst = A + C (width 2), C with - and | |, its code under 16. A and B as
 * fmad4's; the mask's z and w are h9_10.
 */
static bool
c03ab_operands(struct asm_ctx *c, struct sgx2_isa_instr *I)
{
   const bool add = I->width == SGX2_ISA_FDP_WIDTH_VAL_ADD;
   struct sgx2_isa_src *a = &I->src[0], *x = add ? &I->src[2] : &I->src[1];
   const unsigned width = I->width;
   unsigned acode, xcode;

   if (!pair_operand(c, a, false, "A") || a->lane != SGX2_ISA_LANE_XY ||
       !fmad_code(c, a, "A", SGX2_ISA_FMAD_A_CODES, &acode))
      return false;
   if (x->file != SGX2_ISA_FILE_I || x->num >= SGX2_ISA_I_REGS || x->fmt ||
       x->lane != SGX2_ISA_LANE_XY || (!add && x->neg))
      return fail(c, "the second source is i0-i3 with a code (i0.p4)%s", "");
   if (!fmad_code(c, x, add ? "C" : "B",
                  add ? SGX2_ISA_C03_ADD_C_CODES : SGX2_ISA_FMAD_CODES, &xcode))
      return false;
   if (add) {
      sgx2_isa_fmad_pack(I, acode, SGX2_ISA_C03_ADD_B_CODE_VAL, x->num, xcode, x->abs, x->neg);
      x->file = SGX2_ISA_FILE_NONE;
      x->num = 0;
      x->neg = x->abs = false;
   } else {
      sgx2_isa_fmad_pack(I, acode, xcode, 0, SGX2_ISA_C03_MUL_C_CODE_VAL, false, false);
      I->unnamed[SGX2_ISA_UNNAMED_C03_L29] =
         (x->num >> SGX2_ISA_FMAD_B_REG_HIGH_SHIFT) ^ SGX2_ISA_C03_L29_VAL_USUAL;
      x->num &= SGX2_ISA_FDP_B_VAL_MAX;
   }
   I->width = width;
   a->sfx[0] = x->sfx[0] = '\0';
   return true;
}

/* The destination's four-lane write mask (.xz, ._, nothing for all) into wmask. */
static bool
parse_mask4(struct asm_ctx *c, struct sgx2_isa_instr *I)
{
   struct sgx2_isa_src *d = &I->dst;

   if (d->sfx[0]) {
      /* the lanes written, in order: .xz */
      unsigned last = 0;
      I->wmask = 0;
      for (const char *p = d->sfx; *p; p++) {
         const char *ch = strchr("xyzw", *p);
         unsigned bit = ch ? BIT(ch - "xyzw") : 0;
         if (!bit || bit <= last)
            return fail(c, "bad write mask '%s'", d->sfx);
         I->wmask |= bit;
         last = bit;
      }
   } else {
      static const uint8_t lane_mask[] = {
         [SGX2_ISA_LANE_XY] = SGX2_ISA_MOVE_WMASK_VAL_XYZW,
         [SGX2_ISA_LANE_X] = BIT(0),
         [SGX2_ISA_LANE_Y] = BIT(1),
         [SGX2_ISA_LANE_NONE] = 0,
      };
      I->wmask = lane_mask[d->lane];
   }
   d->sfx[0] = '\0';
   d->lane = SGX2_ISA_LANE_XY;
   return true;
}

/* class 0x02's A swizzles with a known code (sgx2.xml #f16-asw) */
static const char *const f16_asw[] = {
   [SGX2_ISA_F16_ASW_VAL_XXXX] = "xxxx",
   [SGX2_ISA_F16_ASW_VAL_XYZW] = "xyzw",
   [SGX2_ISA_F16_ASW_VAL_YZWW] = "yzww",
   [SGX2_ISA_F16_ASW_VAL_YZXZ] = "yzxz",
};

/*
 * Class 0x02's ops (fmul16 fadd16 fsubfl16 fsub16b fsub16 fmin16 fmax16
 * fdp4_16) dst.mask, A.swizzle, B.selects: three pairs. A takes one of the
 * swizzles above (none: xyzw, or asw=n's code), - and | |; B a select per
 * lane, its lanes or 0 1 2 h (none: xyzw), and | |.
 */
static bool
f16_operands(struct asm_ctx *c, struct sgx2_isa_instr *I)
{
   struct sgx2_isa_src *d = &I->dst, *a = &I->src[0], *b = &I->src[1];

   if (!pair_operand(c, d, false, "the destination") || !pair_operand(c, a, false, "A") ||
       !pair_operand(c, b, false, "B"))
      return false;
   if (d->neg || d->abs || d->lane == SGX2_ISA_LANE_VY)
      return fail(c, "the destination takes a write mask only%s", "");
   if (!parse_mask4(c, I))
      return false;
   if (a->lane != SGX2_ISA_LANE_XY)
      return fail(c, "A takes a four-lane swizzle (r0.xyzw)%s", "");
   if (a->sfx[0]) {
      int code = LOOKUP(f16_asw, a->sfx);
      if (code < 0)
         return fail(c, "A's swizzle '%s' has no known code", a->sfx);
      if (I->f16.asw != SGX2_ISA_F16_ASW_VAL_XYZW)
         return fail(c, "A takes a swizzle or asw=n, not both%s", "");
      I->f16.asw = code;
   }
   if (b->neg)
      return fail(c, "B has no negate%s", "");
   if (b->lane != SGX2_ISA_LANE_XY ||
       !parse_sels(b->sfx[0] ? b->sfx : "xyzw", F16_BSEL_CHARS, I->sel))
      return fail(c, "B takes four selects of x y z w 0 1 2 h, not '%s'", b->sfx);
   a->sfx[0] = b->sfx[0] = '\0';
   return true;
}

/*
 * pck / vmov dst.mask, xy.swizzle, zw; movi i<n>.mask, ...: the destination
 * is one register (r, o, pa or b3_; movi's i0-i3 is r124-r127), its suffix
 * the write mask; the sources are pairs, the first carrying the swizzle of
 * the vec4 (xy, zw).
 */
static bool
move_operands(struct asm_ctx *c, struct sgx2_isa_instr *I, bool movi)
{
   struct sgx2_isa_src *d = &I->dst, *xy = &I->src[1], *zw = &I->src[2];
   bool bank = d->file == SGX2_ISA_FILE_R || d->file == SGX2_ISA_FILE_O ||
               d->file == SGX2_ISA_FILE_PA || d->file == SGX2_ISA_FILE_B3;

   if (movi) {
      if (d->file != SGX2_ISA_FILE_I || d->num >= SGX2_ISA_I_REGS)
         return fail(c, "movi writes i0-i3%s", "");
      d->file = SGX2_ISA_FILE_R;
      d->num += SGX2_ISA_MOVI_DST_VAL_I0;
   } else if (!bank || d->num > SGX2_ISA_SDST_NUM_MASK) {
      return fail(c, "the destination is one register of r, o, pa or b3_ below 128%s",
                  "");
   } else if (I->opc == SGX2_ISA_OPC_VMOV && d->file == SGX2_ISA_FILE_R &&
              d->num >= SGX2_ISA_MOVI_DST_VAL_I0) {
      return fail(c, "a move into r124-r127 is movi i0-i3%s", "");
   }
   if (d->neg || d->abs || d->fmt || d->lane == SGX2_ISA_LANE_VY)
      return fail(c, "the destination takes a write mask only%s", "");

   if (!parse_mask4(c, I))
      return false;

   if (!pair_operand(c, xy, false, "the x,y source") ||
       !pair_operand(c, zw, false, "the z,w source"))
      return false;
   if (xy->neg || xy->abs || zw->neg || zw->abs)
      return fail(c, "a move's sources have no modifiers%s", "");
   if (xy->lane != SGX2_ISA_LANE_XY || !parse_sels(xy->sfx, "xyzw", I->sel))
      return fail(c, "the x,y source takes the swizzle (r0.xyzw), not '%s'",
                  xy->sfx);
   if (zw->lane != SGX2_ISA_LANE_XY || zw->sfx[0])
      return fail(c, "the z,w source takes no suffix%s", "");
   if (I->src[0].file != SGX2_ISA_FILE_NONE)
      return fail(c, "a move has two sources%s", "");
   xy->sfx[0] = '\0';
   return true;
}

/*
 * What each float form's slots take; the destination's suffix is the write
 * mask (fma, the scalar functions) or absent (class 0x01, whose mask isn't
 * known).
 */
static bool
pair_operands(struct asm_ctx *c, struct sgx2_isa_instr *I, bool movi, bool fmad)
{
   static const uint8_t wmask[] = {
      [SGX2_ISA_LANE_XY] = SGX2_ISA_WMASK_VAL_XY,
      [SGX2_ISA_LANE_X] = SGX2_ISA_WMASK_LANE0_FLAG,
      [SGX2_ISA_LANE_Y] = SGX2_ISA_WMASK_LANE1_FLAG,
      [SGX2_ISA_LANE_NONE] = SGX2_ISA_WMASK_VAL_NONE,
   };
   const unsigned any = BIT(SGX2_ISA_LANE_XY) | BIT(SGX2_ISA_LANE_X) |
                        BIT(SGX2_ISA_LANE_Y) | BIT(SGX2_ISA_LANE_VY);
   const unsigned vec_or_x = BIT(SGX2_ISA_LANE_XY) | BIT(SGX2_ISA_LANE_X);
   const unsigned x_or_y = BIT(SGX2_ISA_LANE_X) | BIT(SGX2_ISA_LANE_Y);
   const unsigned vec = BIT(SGX2_ISA_LANE_XY);
   const struct sgx2_isa_src *d = &I->dst;

   if (sgx2_isa_opc_class(I->opc) == SGX2_ISA_CLASS_VAL_MOVE)
      return move_operands(c, I, movi);
   if (sgx2_isa_opc_class(I->opc) == SGX2_ISA_CLASS_VAL_F16)
      return f16_operands(c, I);
   if (!pair_operand(c, d, false, "the destination"))
      return false;
   if (d->neg || d->abs || d->lane == SGX2_ISA_LANE_VY || d->sfx[0])
      return fail(c, "the destination takes .x, .y or ._ only%s", "");

   switch (sgx2_isa_opc_class(I->opc)) {
   case SGX2_ISA_CLASS_VAL_FDP:
      if (fmad && (I->width == SGX2_ISA_FDP_WIDTH_VAL_MUL || I->width == SGX2_ISA_FDP_WIDTH_VAL_ADD)) {
         if (!c03ab_operands(c, I))
            return false;
      } else if (fmad ? !fmad_operands(c, I) : !fdp_operands(c, I))
         return false;
      break;
   case SGX2_ISA_CLASS_VAL_FMA:
      if (!pair_operand(c, &I->src[0], true, "srca") ||
          !pair_operand(c, &I->src[1], false, "srcb") ||
          !pair_operand(c, &I->src[2], false, "the addend") ||
          !pair_source(c, &I->src[0], any, true, true, "srca") ||
          !pair_source(c, &I->src[1], any, false, true,
                       "srcb (the product's negate is written on srca)") ||
          !pair_source(c, &I->src[2], vec_or_x, true, true,
                       "the addend (no lane select: r or r.x)"))
         return false;
      break;
   case SGX2_ISA_CLASS_VAL_FALU: {
      bool add = I->opc == SGX2_ISA_OPC_FADD || I->opc == SGX2_ISA_OPC_FSUB;
      if (d->lane != SGX2_ISA_LANE_XY)
         return fail(c, "this form's write mask isn't known: no suffix%s", "");
      if (!pair_operand(c, &I->src[2], false, "a") ||
          !pair_operand(c, &I->src[1], false, "b") ||
          !pair_source(c, &I->src[2], vec, false, false, "a") ||
          !pair_source(c, &I->src[1], vec_or_x, !add, false,
                       add ? "b (fsub is a - b)" : "b"))
         return false;
      break;
   }
   default:
      if (!pair_operand(c, &I->src[1], false, "the source") ||
          !pair_source(c, &I->src[1], x_or_y, false, false,
                       "the source (one register: .x or .y)"))
         return false;
      break;
   }
   I->wmask = wmask[d->lane];
   return true;
}

static bool
parse_line(const char *line, struct sgx2_isa_instr *I, char *err,
           size_t errsize)
{
   struct asm_ctx c = {err, errsize};
   char buf[512], *s, *items = NULL;
   char predtext[8] = "";

   memset(I, 0, sizeof(*I));
   snprintf(buf, sizeof(buf), "%s", line);
   if ((s = strchr(buf, ';')))
      *s = '\0';
   s = trim(buf);

   if (*s == '(') {
      char *e = strchr(s, ')');
      if (!e || e - s - 1 >= (int)sizeof(predtext))
         return fail(&c, "bad predicate in '%s'", line);
      memcpy(predtext, s + 1, e - s - 1);
      predtext[e - s - 1] = '\0';
      s = trim(e + 1);
   }

   /* trailing [items], unless the '[' belongs to an indexed operand */
   char *lb = strrchr(s, '[');
   if (lb && lb > s && isspace((unsigned char)lb[-1]) &&
       s[strlen(s) - 1] == ']') {
      *lb = '\0';
      items = lb + 1;
      items[strlen(items) - 1] = '\0';
   }

   char *mnem = s;
   char *rest = mnem;
   while (*rest && !isspace((unsigned char)*rest))
      rest++;
   if (*rest)
      *rest++ = '\0';

   char *ops[12];
   unsigned nops = split_operands(rest, ops, ARRAY_LEN(ops));

   char *parts[8];
   unsigned nparts = 0;
   char mbuf[64];
   snprintf(mbuf, sizeof(mbuf), "%s", mnem);
   for (char *t = strtok(mbuf, "."); t && nparts < ARRAY_LEN(parts);
        t = strtok(NULL, "."))
      parts[nparts++] = t;
   if (!nparts)
      return fail(&c, "empty line%s", "");
   const char *base = parts[0];
   const char *pat = NULL;
   int v;

   for (unsigned i = 0; i < ARRAY_LEN(simple); i++) {
      if (!strcmp(base, simple[i].name)) {
         I->opc = simple[i].opc;
         pat = simple[i].ops;
         break;
      }
   }
   /* sopwm's write mask defaults to all lanes set */
   if (I->opc == SGX2_ISA_OPC_SOPWM)
      I->mask = 15;
   /* class 0x03's width is the mnemonic, or c03's h20_22=n; movi is vmov
    * into i0-i3 */
   bool c03 = !strcmp(base, "c03"), movi = !strcmp(base, "movi"), fmad = !strcmp(base, "fmad4");
   if (!strcmp(base, "fdp4"))
      I->width = SGX2_ISA_FDP_WIDTH_VAL_DP4;
   fmad |= !strcmp(base, "fmul4") || !strcmp(base, "fadd4");
   if (!strcmp(base, "fmul4"))
      I->width = SGX2_ISA_FDP_WIDTH_VAL_MUL;
   if (!strcmp(base, "fadd4"))
      I->width = SGX2_ISA_FDP_WIDTH_VAL_ADD;
   if (!strcmp(base, "fmad4"))
      I->width = SGX2_ISA_FDP_WIDTH_VAL_FMAD;

   if (I->opc) {
      /* suffixes: bitwise .inv, integer .sgn */
      if (nparts > 2 ||
          (nparts == 2 &&
           !(is_bitwise(I->opc) && !strcmp(parts[1], "inv")) &&
           !(is_int(I->opc) && !strcmp(parts[1], "sgn"))))
         return fail(&c, "bad mnemonic '%s'", mnem);
      if (nparts == 2) {
         I->inv = is_bitwise(I->opc);
         I->sgn = is_int(I->opc);
      }
      if (sgx2_isa_opc_class(I->opc) == SGX2_ISA_CLASS_VAL_F16)
         I->f16.asw = SGX2_ISA_F16_ASW_VAL_XYZW;
   } else if (!strcmp(base, "phas")) {
      /* phas.i #pc, #temps4 [wait=n], or [end wait=n] (phas.i.end) */
      if (nparts != 2 || strcmp(parts[1], "i"))
         return fail(&c, "bad phas '%s'", mnem);
      I->opc = SGX2_ISA_OPC_PHAS_I;
      pat = "TN";
   } else if (!strcmp(base, "fdual")) {
      /* fdual.<primary>.<secondary> dst, S [ai= asw= bi= bsw= sd= smask= route=] */
      int pop, sop;
      if (nparts != 3 || (pop = LOOKUP(fdual_pop, parts[1])) < 0 ||
          (sop = LOOKUP(fdual_sop, parts[2])) < 0)
         return fail(&c, "bad fdual '%s'", mnem);
      I->opc = SGX2_ISA_OPC_FDUAL;
      I->fdual.pop = pop;
      I->fdual.sop = sop;
      pat = "D1";
   } else if (!strcmp(base, "unknown")) {
      if (nparts != 1)
         return fail(&c, "bad mnemonic '%s'", mnem);
      pat = "RR";
   } else if (!strcmp(base, "test") || !strcmp(base, "testmask")) {
      bool tm = base[4] == 'm';
      if (nparts != (tm ? 4u : 3u))
         return fail(&c, "bad test '%s'", mnem);
      int alu = parse_test_alu(parts[1]);
      int cnd = parse_test_cond(parts[2]);
      if (alu < 0 || cnd < 0)
         return fail(&c, "bad test op/cond '%s'", mnem);
      I->opc = tm ? SGX2_ISA_OPC_TESTMASK : SGX2_ISA_OPC_TEST;
      I->alu = alu;
      I->tcond = cnd;
      if (tm) {
         if ((v = LOOKUP(tm_type, parts[3])) < 0)
            return fail(&c, "bad testmask type '%s'", parts[3]);
         I->ttype = v;
         pat = nops == 3 ? "D12" : "12";
      } else {
         pat = nops == 4 ? "PD12" : "P12";
      }
   } else if (!strcmp(base, "smp")) {
      if (nparts < 2 || (v = LOOKUP(smp_dim, parts[1])) < 0)
         return fail(&c, "bad smp dim '%s'", parts[1]);
      I->dim = v;
      for (unsigned i = 2; i < nparts; i++) {
         if ((v = LOOKUP(smp_lod, parts[i])) > 0)
            I->lod = v;
         else if ((v = LOOKUP(smp_cfmt, parts[i])) > 0)
            I->cfmt = v;
         else
            return fail(&c, "bad smp suffix '%s'", parts[i]);
      }
      I->opc = SGX2_ISA_OPC_SMP;
      pat = I->lod ? "D012" : "D01";
      if (!I->lod) {
         I->src[2].file = SGX2_ISA_FILE_IMM; /* the unused-source pattern */
      }
   } else if (!strcmp(base, "move") || !strcmp(base, "movp")) {
      /* move.<mask> [db= d= sb= sv= c= rpt=] / movp.<mask> [db= d= sb= s= rpt=] */
      if (nparts != 2 || (v = LOOKUP(lmov_mask, parts[1])) < 0)
         return fail(&c, "bad lane move '%s' (move.<lanes>, movp.<lanes>)", mnem);
      I->opc = !strcmp(base, "move") ? SGX2_ISA_OPC_MOVE : SGX2_ISA_OPC_MOVP;
      I->lmov.mask = v;
      pat = "";
   } else if (!strcmp(base, "sel")) {
      if (nparts != 1)
         return fail(&c, "bad sel '%s'", mnem);
      if (nops != 1 || ops[0][0] != 'r')
         return fail(&c, "sel takes one r register%s", "");
      int64_t n;
      if (!parse_int(ops[0] + 1, &n) || n < 0 || n > 127)
         return fail(&c, "bad sel register '%s'", ops[0]);
      I->selreg = n;
      I->opc = SGX2_ISA_OPC_SEL;
      pat = "";
      nops = 0;
   } else if (!strcmp(base, "ld") || !strcmp(base, "st")) {
      int am = nparts == 3 ? LOOKUP(ld_am, parts[1]) : -1;
      int sz = nparts == 3 ? LOOKUP(ld_size, parts[2]) : -1;
      if (am < 0 || sz < 0)
         return fail(&c, "bad ld/st '%s'", mnem);
      I->am = am;
      I->size = sz;
      if (base[0] == 'l') {
         I->opc = SGX2_ISA_OPC_LD;
         pat = nops == 4 ? "D012" : "D01";
         if (nops == 3)
            I->src[2].file = SGX2_ISA_FILE_IMM;
      } else {
         I->opc = SGX2_ISA_OPC_ST;
         pat = "012";
      }
   } else if (!strcmp(base, "emit")) {
      if (nparts != 2 || (v = LOOKUP(emit_tgt, parts[1])) < 0)
         return fail(&c, "bad emit '%s'", mnem);
      I->opc = SGX2_ISA_OPC_EMIT;
      I->tgt = v;
      pat = "012";
   } else {
      return fail(&c, "unknown mnemonic '%s'", mnem);
   }

   if (*predtext && (pat[0] == 'R' || !has_pred(I->opc)))
      return fail(&c, "'%s' has no predicate field", mnem);
   /* str's is pred2 in h9-10 (hardware, usse2-isa.md "Round 4") */
   if (*predtext && !parse_pred(predtext, is_int(I->opc) || is_lowp(I->opc) || I->opc == SGX2_ISA_OPC_ATST8 ||
                                I->opc == SGX2_ISA_OPC_DEPTHF ||
                                I->opc == SGX2_ISA_OPC_STR,
                                &I->pred))
      return fail(&c, "bad predicate '%s'", predtext);

   if (!parse_operands(&c, I, pat, ops, nops))
      return false;

   if (pat[0] == 'R') {
      unsigned cls = FIELD_GET(SGX2_ISA_CLASS_MASK, I->raw);
      I->opc = sgx2_isa_unknown_opc(cls);
      if (I->opc == SGX2_ISA_OPC_UNKNOWN_C16) {
         unsigned form = FIELD_GET(SGX2_ISA_C16_FORM_MASK, I->raw);
         if (form == SGX2_ISA_C16_FORM_ADIF)
            I->opc = SGX2_ISA_OPC_NONE;
         else if (form == SGX2_ISA_C16_FORM_UNKNOWN_B)
            I->opc = SGX2_ISA_OPC_UNKNOWN_C16B;
      }
      if (I->opc == SGX2_ISA_OPC_UNKNOWN_C04 && !(I->raw & SGX2_ISA_C04_FORM_RAW_FLAG))
         I->opc = SGX2_ISA_OPC_NONE;
      if (!I->opc) {
         char num[8];
         snprintf(num, sizeof(num), "0x%02x", cls);
         return fail(&c, "class %s has forms: write the instruction", num);
      }
      if (items)
         return fail(&c, "'unknown' takes no items%s", "");
      return true;
   }

   /* any format suffix sets format select (forms without the field ignore
    * it, and the fit check then refuses it) */
   for (unsigned k = 0; k < 3; k++)
      I->fmt |= I->src[k].fmt != SGX2_ISA_FMT_NONE;
   I->fmt |= I->dst.fmt != SGX2_ISA_FMT_NONE;

   bool has_width = false;
   if (items) {
      for (char *t = strtok(items, " \t"); t; t = strtok(NULL, " \t")) {
         int64_t w;
         if (c03 && !strncmp(t, "h20_22=", strlen("h20_22="))) {
            if (!parse_int(t + strlen("h20_22="), &w) ||
                w <= SGX2_ISA_FDP_WIDTH_VAL_DP4 || w > SGX2_ISA_FDP_WIDTH_VAL_MAX)
               return fail(&c, "c03 takes h20_22=2..7 (0 is fdp3, 1 fdp4), not %s",
                           t);
            I->width = w;
            has_width = true;
            continue;
         }
         if (!parse_item(&c, I, t))
            return false;
      }
   }
   if (c03 && !has_width)
      return fail(&c, "c03 needs its h20_22=n%s", "");

   if (is_pair_form(I->opc)) {
      if (!pair_operands(&c, I, movi, fmad))
         return false;
   } else {
      for (unsigned k = 0; k < 4; k++) {
         const struct sgx2_isa_src *o = k ? &I->src[k - 1] : &I->dst;
         /* atst8's destination bank has a code 3 too (b3_, meaning unknown) */
         bool b3_ok = I->opc == SGX2_ISA_OPC_ATST8 && k == 0;
         if (o->lane != SGX2_ISA_LANE_XY || o->abs || o->sfx[0] ||
             (o->file == SGX2_ISA_FILE_B3 && !b3_ok))
            return fail(&c, "'%s' has no register-pair operands", mnem);
      }
   }

   /* fdual: plain r registers; op 3 writes a pair (an even first register) */
   if (I->opc == SGX2_ISA_OPC_FDUAL) {
      const struct sgx2_isa_src *d = &I->dst, *sr = &I->src[1];
      bool pair = I->fdual.pop == SGX2_ISA_FDUAL_POP_VAL_MUL;
      if (d->file != SGX2_ISA_FILE_R || sr->file != SGX2_ISA_FILE_R || d->neg ||
          sr->num > SGX2_ISA_FDUAL_REG_MAX ||
          (pair ? (d->num & 1) || d->num / 2 > SGX2_ISA_FDUAL_PAIR_MAX
                : d->num > SGX2_ISA_FDUAL_REG_MAX))
         return fail(&c, "fdual takes r registers (fdual.mul: an even one first)%s", "");
      if (I->fdual.ai > SGX2_ISA_FDUAL_IREG_MAX || I->fdual.bi > SGX2_ISA_FDUAL_IREG_MAX ||
          I->fdual.sd > SGX2_ISA_FDUAL_IREG_MAX || I->fdual.asw > SGX2_ISA_FDUAL_ASW_MAX ||
          I->fdual.bsw > SGX2_ISA_FDUAL_BSW_MAX || I->fdual.smask > SGX2_ISA_FDUAL_SMASK_MAX ||
          I->fdual.route > SGX2_ISA_FDUAL_ROUTE_MAX)
         return fail(&c, "an fdual item doesn't fit its field%s", "");
   }

   /* a source immediate is 7 bits, unsigned or (in the integer forms) two's
    * complement: -64..127; the bitwise classes' src2 takes 16 bits */
   for (unsigned k = 0; k < 3; k++) {
      bool wide = k == 2 && is_bitwise(I->opc);
      int32_t n = (int32_t)I->src[k].num;
      if (I->src[k].file == SGX2_ISA_FILE_IMM && !wide &&
          (n < -64 || n > 127)) {
         char num[16];
         snprintf(num, sizeof(num), "#%d", n);
         return fail(&c, "immediate %s doesn't fit its field", num);
      }
   }
   /*
    * ldr and str: the index is an immediate or a register (r or pa, the banks
    * that ran), str's data a temporary or a 7-bit immediate, and each pair of
    * choices is its own form (sgx544-a31.md "ldr with a register index", "The
    * core register store's forms")
    */
   if (I->opc == SGX2_ISA_OPC_LDR || I->opc == SGX2_ISA_OPC_STR) {
      const struct sgx2_isa_src *ix = &I->src[2], *data = &I->src[1];
      bool reg_index = ix->file != SGX2_ISA_FILE_NONE;
      bool imm_data = I->opc == SGX2_ISA_OPC_STR && data->file == SGX2_ISA_FILE_IMM;

      if (reg_index && ((ix->file != SGX2_ISA_FILE_R && ix->file != SGX2_ISA_FILE_PA) ||
                        ix->fmt || ix->neg || ix->abs))
         return fail(&c, "a core register index is #n, or an r or pa register%s", "");
      if (imm_data && (data->fmt || data->neg || (int32_t)data->num < 0 ||
                       data->num > SGX2_ISA_CREG_DATA_IMM_MAX))
         return fail(&c, "str's immediate data is #0 to #127%s", "");
      if (I->opc == SGX2_ISA_OPC_STR && !imm_data &&
          (data->file != SGX2_ISA_FILE_R || data->fmt || data->neg || data->abs))
         return fail(&c, "str's source is a temporary%s", "");
      if (I->opc == SGX2_ISA_OPC_LDR)
         I->opc = reg_index ? SGX2_ISA_OPC_LDR_R : SGX2_ISA_OPC_LDR;
      else
         I->opc = reg_index ? (imm_data ? SGX2_ISA_OPC_STR_RI : SGX2_ISA_OPC_STR_R)
                            : (imm_data ? SGX2_ISA_OPC_STR_I : SGX2_ISA_OPC_STR);
   }
   /* ldr writes one temporary, field l21-27 (sgx544-a31.md, "ldr with a register index") */
   /* only str #index, rD ran with a predicate (usse2-isa.md "Round 4") */
   if (I->pred && (I->opc == SGX2_ISA_OPC_STR_R || I->opc == SGX2_ISA_OPC_STR_I ||
                   I->opc == SGX2_ISA_OPC_STR_RI))
      return fail(&c, "only str #index, register takes a predicate%s", "");
   if ((I->opc == SGX2_ISA_OPC_LDR || I->opc == SGX2_ISA_OPC_LDR_R) &&
       (I->dst.file != SGX2_ISA_FILE_R || I->dst.fmt)) {
      char num[16];
      snprintf(num, sizeof(num), "%s%u", I->dst.file == SGX2_ISA_FILE_R ? "r" : "",
               I->dst.num);
      return fail(&c, "ldr writes only temporaries, not %s",
                  num);
   }
   /* setl's source and savl's destination: a plain temporary (sgx544-a31.md "setl and savl") */
   if ((I->opc == SGX2_ISA_OPC_SETL &&
        (I->src[1].file != SGX2_ISA_FILE_R || I->src[1].fmt || I->src[1].neg || I->src[1].abs)) ||
       (I->opc == SGX2_ISA_OPC_SAVL && (I->dst.file != SGX2_ISA_FILE_R || I->dst.fmt)))
      return fail(&c, "the link register moves to and from temporaries only%s", "");
   /* emit's h7 is the sa flag; imm with its old bit 10 still means it */
   if (I->opc == SGX2_ISA_OPC_EMIT && (I->imm & SGX2_ISA_EMIT_IMM_SA_FLAG)) {
      I->emit_sa = true;
      I->imm &= ~SGX2_ISA_EMIT_IMM_SA_FLAG;
   }
   /* a slot whose field counts register pairs takes an even number; smp's
    * pair sources also take the internal registers i0-i3 (r124-r127), which
    * are fields 124-127 (usse2-isa.md "Register numbering by class") */
   for (unsigned k = 0; k < 4; k++) {
      const struct sgx2_isa_src *o = k ? &I->src[k - 1] : &I->dst;
      bool smp_pair = I->opc == SGX2_ISA_OPC_SMP && k != 0;
      bool internal = smp_pair && o->file == SGX2_ISA_FILE_R &&
                      o->num >= SGX2_ISA_MOVI_DST_VAL_I0 &&
                      o->num < SGX2_ISA_MOVI_DST_VAL_I0 + SGX2_ISA_I_REGS;
      if (counts_pairs(I, k, o) && !internal &&
          o->num % SGX2_ISA_REGS_PER_PAIR) {
         char num[16];
         snprintf(num, sizeof(num), "r%u", o->num);
         return fail(&c, "this field counts register pairs: %s is odd", num);
      }
   }
   const char *what = too_wide(I);
   return !what || fail(&c, "%s doesn't fit its field", what);
}

/*
 * The generated encoder asserts that every value fits its field, so values
 * too wide for any field are refused before encoding. (Whether a value
 * reads back unchanged is misfit()'s check, after encoding.)
 */
/* i<n> in a slot without the i bank (src0, ld's destination) is r(124 + n) */
static bool
opnd_fits(const struct sgx2_isa_src *o, bool wide_imm, bool i_bank, bool pairs, bool sel)
{
   /* under format select a number keeps 6 bits, a register half 5 */
   unsigned max = o->fmt != SGX2_ISA_FMT_NONE ? SGX2_ISA_OPND_NUM_FMT_MAX : SGX2_ISA_OPND_NUM_MAX;

   /* counts_pairs() only names register banks, so pairs alone decides */
   if (pairs)
      return o->num <= max * SGX2_ISA_REGS_PER_PAIR;

   switch (o->file) {
   case SGX2_ISA_FILE_NONE:
      return true;
   case SGX2_ISA_FILE_IMM:
      return (int32_t)o->num < 0 ? (int32_t)o->num >= SGX2_ISA_OPND_IMM_NEG_MIN
                                 : o->num <= (wide_imm ? SGX2_ISA_OPND_IMM_WIDE_MAX : max);
   case SGX2_ISA_FILE_IX:
      /* without a format select: idx1 and an offset 0-31 (hardware, usse2-isa.md
       * "Round 4"); under one the SGX545's idx1/idx2 and 0-7 */
      if (!sel && o->fmt == SGX2_ISA_FMT_NONE)
         return o->num <= SGX2_ISA_IX_OFF_MAX && o->ixbank <= SGX2_ISA_OPND_IX_BANK_MAX &&
                o->ixreg == SGX2_ISA_OPND_IX_REG_MIN;
      return o->num <= SGX2_ISA_IX_FMT_OFF_MAX && o->ixbank <= SGX2_ISA_OPND_IX_BANK_MAX &&
             o->ixreg >= SGX2_ISA_OPND_IX_REG_MIN && o->ixreg <= SGX2_ISA_OPND_IX_REG_MAX;
   case SGX2_ISA_FILE_G:
      return o->num <= SGX2_ISA_OPND_G_NUM_MAX;
   case SGX2_ISA_FILE_I:
      return o->num <= (i_bank ? max : SGX2_ISA_I_REGS - 1u);
   case SGX2_ISA_FILE_C:
   case SGX2_ISA_FILE_IDX:
      return o->num <= max;
   default:
      return o->num <= (o->fmt == SGX2_ISA_FMT_F16 ? SGX2_ISA_OPND_NUM_F16_MAX : max);
   }
}

static const char *
too_wide(const struct sgx2_isa_instr *I)
{
   if (!opnd_fits(&I->dst, false, I->opc != SGX2_ISA_OPC_LD,
                  counts_pairs(I, 0, &I->dst), I->fmt))
      return "the destination";
   for (unsigned k = 0; k < 3; k++) {
      if (!opnd_fits(&I->src[k], k == 2 && is_bitwise(I->opc), k != 0,
                     counts_pairs(I, k + 1, &I->src[k]), I->fmt))
         return k == 0 ? "src0" : k == 1 ? "src1" : "src2";
   }
   if (I->rpt > ((is_int(I->opc) || is_lowp(I->opc)) ? SGX2_ISA_RPT_INT_MAX : SGX2_ISA_RPT_MAX))
      return "rpt";
   if ((I->opc == SGX2_ISA_OPC_PHAS_I || I->opc == SGX2_ISA_OPC_PHAS_I_END) &&
       (I->target < 0 || I->target > (int32_t)SGX2_ISA_PHAS_PC_MAX))
      return "the target";
   if (I->wait > (I->opc == SGX2_ISA_OPC_PHAS_I_END ? SGX2_ISA_PHAS_END_WAIT_MAX : SGX2_ISA_PHAS_WAIT_MAX))
      return "the wait";
   if (I->opc == SGX2_ISA_OPC_ATST8 &&
       (I->dst.file != SGX2_ISA_FILE_PA && I->dst.file != SGX2_ISA_FILE_O && I->dst.file != SGX2_ISA_FILE_R &&
        I->dst.file != SGX2_ISA_FILE_B3))
      return "the destination";
   if (I->opc == SGX2_ISA_OPC_ATST8 && (I->src[0].file != SGX2_ISA_FILE_PA ||
                                       I->src[1].file != SGX2_ISA_FILE_SA ||
                                       I->src[2].file != SGX2_ISA_FILE_SA))
      return "an operand (the color is pa, the test words sa)";
   if (I->opc == SGX2_ISA_OPC_DEPTHF && (I->src[0].file != SGX2_ISA_FILE_PA ||
                                        I->src[1].file != SGX2_ISA_FILE_SA ||
                                        I->src[2].file != SGX2_ISA_FILE_SA))
      return "an operand (the depth is pa, the test words sa)";
   if (I->opc == SGX2_ISA_OPC_BR ? I->target < -(1 << (SGX2_ISA_BRANCH_TARGET_BITS - 1)) ||
                                    I->target >= 1 << (SGX2_ISA_BRANCH_TARGET_BITS - 1)
                                 : I->target < 0 || I->target >= 1 << SGX2_ISA_BRANCH_TARGET_BITS)
      return "the target";
   if ((I->opc == SGX2_ISA_OPC_LDR || I->opc == SGX2_ISA_OPC_STR || I->opc == SGX2_ISA_OPC_STR_I) &&
       I->imm > SGX2_ISA_CREG_INDEX_MAX)
      return "the index";
   if (I->opc == SGX2_ISA_OPC_EMIT && (I->n > SGX2_ISA_EMIT_N_MAX || I->imm > SGX2_ISA_IMM14_MAX))
      return "a field";
   if (I->drc > SGX2_ISA_DRC_MAX || I->chan > SGX2_ISA_CHAN_MAX ||
       I->h12_15 > SGX2_ISA_H12_15_MAX || I->rot > SGX2_ISA_ROT_MAX ||
       I->nodst > SGX2_ISA_TEST_NODST_MAX || I->hi > SGX2_ISA_HI_MAX || I->ci > SGX2_ISA_CI_MAX ||
       I->f2_15 > (I->opc == SGX2_ISA_OPC_IMA16 ? SGX2_ISA_F2_15_IMA16_MAX : SGX2_ISA_F2_15_MAX))
      return "a field";
   if ((I->opc == SGX2_ISA_OPC_MOVE || I->opc == SGX2_ISA_OPC_MOVP) &&
       (I->lmov.mask > SGX2_ISA_LMOV_MASK_MAX || I->lmov.d > SGX2_ISA_LMOV_D_MAX ||
        I->lmov.db > SGX2_ISA_LMOV_BANK_MAX || I->lmov.sb > SGX2_ISA_LMOV_BANK_MAX ||
        I->lmov.rpt > SGX2_ISA_LMOV_RPT_MAX || I->lmov.c > SGX2_ISA_LMOV_C_MAX ||
        I->lmov.sv > (I->opc == SGX2_ISA_OPC_MOVE ? SGX2_ISA_LMOV_SV_MAX : SGX2_ISA_LMOV_SP_MAX)))
      return "a field";
   if (sgx2_isa_opc_class(I->opc) == SGX2_ISA_CLASS_VAL_F16) {
      if (I->f16.asw > SGX2_ISA_F16_ASW_MAX || I->wmask > SGX2_ISA_F16_WMASK_VAL_XYZW)
         return "a field";
      for (unsigned k = 0; k < SGX2_ISA_F16_LANES; k++) {
         if (I->sel[k] > SGX2_ISA_F16_BSEL_MAX)
            return "a field";
      }
   }
   if (I->opc == SGX2_ISA_OPC_SEL && I->selreg > SGX2_ISA_SEL_REG_MAX)
      return "a field";
   for (unsigned k = 0; k < 3; k++) {
      if (I->lim[k] > SGX2_ISA_LIM_MAX)
         return "lim";
   }
   for (unsigned u = 0; u < SGX2_ISA_UNNAMED_COUNT; u++) {
      if ((I->unnamed[u] ^ sgx2_isa_unnamed_fields[u].usual) >
          sgx2_isa_unnamed_max(u))
         return sgx2_isa_unnamed_fields[u].text;
   }
   return NULL;
}

/*
 * A flag the form has no field for would be dropped by the encoder, so the
 * text would claim what the word doesn't do. Each bare item must show in the
 * word's disassembly, or change the word: the line without it encodes
 * differently.
 */
static bool
has_item(const char *dis, const char *item)
{
   const char *lb = strrchr(dis, '[');
   size_t n = strlen(item);

   if (!lb)
      return false;
   for (const char *p = lb + 1; (p = strstr(p, item)); p += n) {
      if ((p[-1] == '[' || p[-1] == ' ') && (p[n] == ' ' || p[n] == ']'))
         return true;
   }
   return false;
}

static bool
check_flags(const char *line, const struct sgx2_isa_instr *I, char *err,
            size_t errsize)
{
   struct asm_ctx c = {err, errsize};
   char buf[512], *s;

   snprintf(buf, sizeof(buf), "%s", line);
   if ((s = strchr(buf, ';')))
      *s = '\0';
   s = trim(buf);
   char *lb = strrchr(s, '[');
   if (!lb || lb == s || !isspace((unsigned char)lb[-1]) ||
       s[strlen(s) - 1] != ']')
      return true;
   *lb = '\0';
   char *items = lb + 1;
   items[strlen(items) - 1] = '\0';

   char *tok[32];
   unsigned n = 0;
   for (char *t = strtok(items, " \t"); t && n < ARRAY_LEN(tok);
        t = strtok(NULL, " \t"))
      tok[n++] = t;

   uint64_t w = sgx2_isa_encode(I, 0);
   char dis[512];
   if (!sgx2_disasm_one(w, 0, dis, sizeof(dis)))
      dis[0] = '\0';
   for (unsigned i = 0; i < n; i++) {
      if (strchr(tok[i], '=') || has_item(dis, tok[i]))
         continue;
      char without[512], e[128];
      size_t len = snprintf(without, sizeof(without), "%s [", s);
      for (unsigned j = 0; j < n && len < sizeof(without); j++) {
         if (strcmp(tok[j], tok[i]))
            len +=
               snprintf(without + len, sizeof(without) - len, "%s ", tok[j]);
      }
      if (len < sizeof(without))
         snprintf(without + len, sizeof(without) - len, "]");

      struct sgx2_isa_instr J;
      if (parse_line(without, &J, e, sizeof(e)) &&
          sgx2_isa_encode(&J, 0) == w)
         return fail(&c, "'%s' isn't encoded by this form", tok[i]);
   }
   return true;
}

/*
 * i<n> in a slot without the i bank reads back as r(124 + n), and a negative
 * immediate as its two's complement in the field's width.
 */
static bool
same_opnd(const struct sgx2_isa_src *a, const struct sgx2_isa_src *b)
{
   uint32_t num = a->num;
   if (a->file == SGX2_ISA_FILE_I && b->file == SGX2_ISA_FILE_R)
      num += a->fmt != SGX2_ISA_FMT_NONE ? SGX2_ISA_I0_REG_NUM_FMT : SGX2_ISA_I0_REG_NUM;
   else if (a->file != b->file)
      return false;
   if (a->file == SGX2_ISA_FILE_IMM && (int32_t)num < 0) {
      static const unsigned widths[] = {SGX2_ISA_OPND_IMM_NEG_BITS, SGX2_ISA_OPND_IMM_WIDE_BITS};
      for (unsigned i = 0; i < ARRAY_LEN(widths); i++) {
         if ((num & ((1u << widths[i]) - 1)) == b->num)
            num = b->num;
      }
   }
   return num == b->num && a->half == b->half && a->ixbank == b->ixbank &&
          a->ixreg == b->ixreg && a->neg == b->neg && a->fmt == b->fmt &&
          a->abs == b->abs && a->lane == b->lane;
}

/*
 * The encoder keeps only the bits a field has, so a number too wide for its
 * field (or a field the form doesn't have) would be dropped silently. Every
 * value must read back from the word's disassembly unchanged.
 */
static const char *
misfit(const struct sgx2_isa_instr *I)
{
   struct sgx2_isa_instr J;
   char dis[512];

   if (!sgx2_disasm_one(sgx2_isa_encode(I, 0), 0, dis, sizeof(dis)) ||
       !parse_line(dis, &J, NULL, 0))
      return "the word";
   if (J.opc != I->opc)
      return "the form";

   if (!same_opnd(&I->dst, &J.dst))
      return "the destination";
   for (unsigned k = 0; k < 3; k++) {
      if (!same_opnd(&I->src[k], &J.src[k]))
         return k == 0 ? "src0" : k == 1 ? "src1" : "src2";
   }
   if ((I->has_nodst ? I->nodst : SGX2_ISA_TEST_NODST_VAL_DEFAULT) !=
       (J.has_nodst ? J.nodst : SGX2_ISA_TEST_NODST_VAL_DEFAULT))
      return "nodst";
#define FIT(f)                                                                 \
   do {                                                                        \
      if (I->f != J.f)                                                         \
         return #f;                                                            \
   } while (0)
   FIT(drc);
   FIT(chan);
   FIT(h12_15);
   FIT(rot);
   FIT(mask);
   FIT(imm);
   FIT(target);
   FIT(temps4);
   FIT(wait);
   FIT(f2_15);
   FIT(hi);
   FIT(cin3);
   FIT(t2);
   FIT(f1);
   FIT(f2);
   FIT(ci);
   FIT(raw);
   FIT(wmask);
   FIT(width);
   FIT(border);
   FIT(lmov.mask);
   FIT(lmov.d);
   FIT(lmov.db);
   FIT(lmov.sb);
   FIT(lmov.sv);
   FIT(lmov.c);
   FIT(lmov.rpt);
   FIT(lmov.f16);
   FIT(lmov.x1);
   FIT(lmov.end);
   FIT(lmov.stop);
   FIT(f16.asw);
   FIT(selreg);
   FIT(path);
   for (unsigned k = 0; k < SGX2_ISA_FDP_LANES; k++)
      FIT(sel[k]);
   for (unsigned k = 0; k < ARRAY_LEN(I->am4); k++)
      FIT(am4[k]);
   FIT(s0f13);
   if (I->opc == SGX2_ISA_OPC_SMOA || I->opc == SGX2_ISA_OPC_SMR ||
       I->opc == SGX2_ISA_OPC_SMBO || I->opc == SGX2_ISA_OPC_IMO) {
      for (unsigned k = 0; k < ARRAY_LEN(I->v); k++)
         FIT(v[k]);
   }
   FIT(n);
#undef FIT
   for (unsigned u = 0; u < SGX2_ISA_UNNAMED_COUNT; u++) {
      if (I->unnamed[u] != J.unnamed[u])
         return sgx2_isa_unnamed_fields[u].text;
   }
   static const char *const vn[] = {"the first value", "the second value",
                                    "the third value", "the fourth value"};
   for (unsigned k = 0; k < 4; k++) {
      if (I->v[k] != J.v[k])
         return vn[k];
   }
   for (unsigned k = 0; k < 3; k++) {
      if (I->lim[k] != J.lim[k])
         return "lim";
   }
   if ((I->rpt ? I->rpt : 1) != (J.rpt ? J.rpt : 1))
      return "rpt";
   return NULL;
}

bool
sgx2_isa_asm_line(const char *line, struct sgx2_isa_instr *I, char *err,
                  size_t errsize)
{
   struct asm_ctx c = {err, errsize};
   const char *what;

   if (!parse_line(line, I, err, errsize) ||
       !check_flags(line, I, err, errsize))
      return false;
   what = misfit(I);
   return !what || fail(&c, "%s doesn't fit its field", what);
}
