/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * SGX545 compiler backend: instruction selection from NIR (after
 * sgx_lower()), register allocation, encoding.
 *
 * Vector operations become one USSE instruction with a repeat where the
 * operands allow it: the float 3-source/dot/min-max
 * classes step each source or hold it (inc bits, or moe when all step);
 * the scalar, move, select and testmask classes step every operand. A NIR
 * vector op is split into runs of components that one instruction covers.
 */
#include <math.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "util/os_time.h"
#include "util/half_float.h"
#include "util/hash_table.h"
#include "util/ralloc.h"
#include "util/register_allocate.h"
#include "util/set.h"
#include "util/u_debug.h"
#include "util/u_math.h"
#include "nir.h"
#include "nir_legacy.h"

#include "sgx_priv.h"
#include "sgx_backend.h"

#define SGX_F_K 20 /* constant bits, resolved to c<n> or limm when legalized */

enum { VAL_NONE, VAL_V, VAL_PA, VAL_U, VAL_CONST, VAL_REFS };

/* tex instrs whose coordinate is v.xy * rcp(v.w) of a vec4 varying v: the
 * PDS's projected iteration does that divide (non-dependent, proj) */
struct proj_tex {
   nir_tex_instr *tex;
   nir_intrinsic_instr *load;
};

struct sgx_val {
   uint8_t kind;
   uint8_t comp;
   uint32_t n;
   nir_load_const_instr *lc;
   /* VAL_REFS: one ref per component (F16 halves, aliases) */
   struct sgx_ref *refs;
   struct sgx_ref
      *shadow; /* a 16-bit register only assembled then read (find_shadow_regs):
                * what each component was stored from, read as an alias */
};

#define NUM_TEMPS 124

/* ------------------------------------------------------------------------
 * logging */

void
sgx_logf(struct sgx_ctx *c, const char *fmt, ...)
{
   va_list ap;
   char buf[1024];
   va_start(ap, fmt);
   int n = vsnprintf(buf, sizeof buf, fmt, ap);
   va_end(ap);
   if (n < 0)
      return;
   if (n >= (int)sizeof buf)
      n = sizeof buf - 1;
   if (c->log_len + n + 1 > c->log_cap) {
      c->log_cap = MAX2(c->log_cap * 2, c->log_len + n + 4096);
      c->log = realloc(c->log, c->log_cap);
   }
   memcpy(c->log + c->log_len, buf, n + 1);
   c->log_len += n;
}

void
sgx_fail(struct sgx_ctx *c, const char *fmt, ...)
{
   va_list ap;
   char buf[512];
   va_start(ap, fmt);
   vsnprintf(buf, sizeof buf, fmt, ap);
   va_end(ap);
   if (!c->failed)
      sgx_logf(c, "error: %s\n", buf);
   c->failed = true;
}

/* ------------------------------------------------------------------------
 * IR helpers */

static unsigned
new_vreg(struct sgx_ctx *c, unsigned size)
{
   struct sgx_vreg v = {.size = size, .phys = -1, .first = -1, .last = -1};
   util_dynarray_append_typed(&c->vregs, struct sgx_vreg, v);
   return util_dynarray_num_elements(&c->vregs, struct sgx_vreg) - 1;
}

/* a 16-bit vreg: `halves` F16 values, two per register */
static unsigned
new_vreg16(struct sgx_ctx *c, unsigned halves)
{
   unsigned v = new_vreg(c, halves);
   sgx_vreg(c, v)->half = true;
   return v;
}

static struct sgx_ref
ref(unsigned file, unsigned n)
{
   struct sgx_ref r = {.file = file, .n = n, .step = 1};
   return r;
}

static struct sgx_ref
vref(unsigned v, unsigned comp)
{
   struct sgx_ref r = {.file = SGX_F_V, .n = v, .comp = comp, .step = 1};
   return r;
}

static struct sgx_ref
cref(unsigned n)
{
   return ref(SGX_F_C, n);
}

static struct sgx_ref
href(unsigned v, unsigned half)
{
   struct sgx_ref r = vref(v, half);
   r.h16 = 1;
   return r;
}

static struct sgx_ins *
ins_alloc(struct sgx_ctx *c, unsigned kind, enum sgx_form form)
{
   struct sgx_ins *i = rzalloc(c, struct sgx_ins);
   i->kind = kind;
   i->form = form;
   i->rpt = 1;
   i->ndst = 1;
   return i;
}

static void
fld(struct sgx_ins *i, enum sgx_field id, int32_t v)
{
   for (unsigned k = 0; k < i->nfld; k++) {
      if (i->fld[k].id == id) {
         i->fld[k].v = v;
         return;
      }
   }
   assert(i->nfld < SGX_MAX_FLD);
   i->fld[i->nfld].id = id;
   i->fld[i->nfld++].v = v;
}

/* the instruction classes, by how a repeat steps their operands */
enum { CLS_INC, CLS_ALL, CLS_TESTMASK, CLS_ONE };

static unsigned
form_class(unsigned form)
{
   switch (form) {
   case SGX_OP_FMAD:
   case SGX_OP_FADM:
   case SGX_OP_FMSA:
   case SGX_OP_FSUBFLR:
   case SGX_OP_FMINMAX:
   case SGX_OP_FMAXMIN:
   case SGX_OP_FDP:
   case SGX_OP_FDPC:
   case SGX_OP_FDSX:
   case SGX_OP_FDSY:
      return CLS_INC;
   case SGX_OP_FRCP:
   case SGX_OP_FRSQ:
   case SGX_OP_FLOG2:
   case SGX_OP_FEXP2:
   case SGX_OP_FSQRT:
   case SGX_OP_FSIN:
   case SGX_OP_FCOS:
   case SGX_OP_MOV:
   case SGX_OP_MOVC_F32:
   case SGX_OP_MOVC_I32:
      return CLS_ALL;
   case SGX_OP_TESTMASK:
      return CLS_TESTMASK;
   default:
      return CLS_ONE;
   }
}

static unsigned
max_rpt(unsigned cls)
{
   return cls == CLS_INC || cls == CLS_TESTMASK ? 4 : cls == CLS_ALL ? 16 : 1;
}

/* the encoder's register file of an IR file, -1 for none */
static int
file_kind(unsigned file)
{
   switch (file) {
   case SGX_F_V:
   case SGX_F_R:
      return SGX_ISA_FILE_R;
   case SGX_F_PA:
      return SGX_ISA_FILE_PA;
   case SGX_F_SA:
   case SGX_F_U:
      return SGX_ISA_FILE_SA;
   case SGX_F_O:
      return SGX_ISA_FILE_O;
   case SGX_F_C:
      return SGX_ISA_FILE_C;
   case SGX_F_G:
      return SGX_ISA_FILE_G;
   case SGX_F_I:
      return SGX_ISA_FILE_I;
   case SGX_F_IMM:
      return SGX_ISA_FILE_IMM;
   case SGX_F_P:
      return SGX_FILE_PRED;
   case SGX_F_LIT:
      return SGX_ISA_FILE_SA;
   default:
      return -1;
   }
}

static const struct sgx_slot *
slot_of(unsigned form, unsigned k)
{
   return sgx_form_slot(form, k);
}

/* can this slot of the form hold an operand of this file? */
static bool
slot_ok(unsigned form, unsigned k, const struct sgx_ref *r)
{
   const struct sgx_slot *s = slot_of(form, k);
   int kind = file_kind(r->file);
   if (!s || !s->role || kind < 0 || !(s->files & SGX_FILE_BIT(kind)))
      return false;
   if (r->neg && !s->neg)
      return false;
   if (r->abs && !s->abs)
      return false;
   return true;
}

/* hardware constants (checked on hardware) as f32 bits */
/* fdpc is fdp with a clip-plane result besides: the same operands and
 * repeat rules (it writes only the last iteration's destination) */
static inline bool
is_fdp(unsigned form)
{
   return form == SGX_OP_FDP || form == SGX_OP_FDPC;
}

static int
hw_const(uint32_t bits)
{
   static const struct {
      uint8_t c;
      uint32_t bits;
   } tab[] = {
      {4, 0x40000000},  /* 2^1 */
      {5, 0x40800000},  /* 2^2 */
      {6, 0x41000000},  /* 2^3 */
      {7, 0x41800000},  /* 2^4 */
      {8, 0x42000000},  /* 2^5 */
      {9, 0x42800000},  /* 2^6 */
      {10, 0x43000000}, /* 2^7 */
      {11, 0x43800000}, /* 2^8 */
      {12, 0x44000000}, /* 2^9 */
      {13, 0x44800000}, /* 2^10 */
      {14, 0x3f000000}, /* 2^-1 */
      {15, 0x3e800000}, /* 2^-2 */
      {16, 0x3e000000}, /* 2^-3 */
      {17, 0x3d800000}, /* 2^-4 */
      {18, 0x3d000000}, /* 2^-5 */
      {19, 0x3c800000}, /* 2^-6 */
      {20, 0x3c000000}, /* 2^-7 */
      {21, 0x3b800000}, /* 2^-8 */
      {22, 0x3b000000}, /* 2^-9 */
      {23, 0x3a800000}, /* 2^-10 */
      {24, 0x3a000000}, /* 2^-11 */
      {25, 0x39800000}, /* 2^-12 */
      {26, 0x39000000}, /* 2^-13 */
      {27, 0x38800000}, /* 2^-14 */
      {28, 0x402df854}, /* e */
      {29, 0x3ebc5ab2}, /* 1/e */
      {30, 0x3fb504f3}, /* sqrt(2) */
      {31, 0x3f3504f3}, /* sqrt(1/2) */
      {32, 0x3f490fdb}, /* pi/4 */
      {33, 0x3fc90fdb}, /* pi/2 */
      {34, 0x40490fdb}, /* pi */
      {35, 0x3ea2f983}, /* 1/pi */
      {36, 0x3f22f983}, /* 2/pi */
      {37, 0x3fa2f983}, /* 4/pi */
      {38, 0x40c90fdb}, /* 2pi */
      {39, 0x37800000}, /* 2^-16 */
      {48, 0x00000000}, /* 0.0 */
      {52, 0x3f800000}, /* 1.0 */
      {56, 0xffffffff}, /* all ones */
   };
   for (unsigned i = 0; i < ARRAY_SIZE(tab); i++)
      if (tab[i].bits == bits)
         return tab[i].c;
   return -1;
}

static void
insert_before(struct sgx_ins *at, struct sgx_ins *n)
{
   list_addtail(&n->link, &at->link);
}

static void legalize(struct sgx_ctx *c, struct sgx_ins *i);
static int lit_run(struct sgx_ctx *c, const uint32_t *w, unsigned n);

/* append, legalizing its operands (copies go in front of it) */
static struct sgx_ins *
emit(struct sgx_ctx *c, struct sgx_ins *i)
{
   list_addtail(&i->link, &c->ins);
   if (i->kind == SGX_INS_ALU)
      legalize(c, i);
   return i;
}

/* a copy of src (rpt iterations, stepping if src steps) into a new vreg */
static struct sgx_ref
materialize(struct sgx_ctx *c, struct sgx_ins *at, struct sgx_ref src,
            unsigned rpt)
{
   unsigned n = src.step ? rpt : 1;
   unsigned v = new_vreg(c, n);
   struct sgx_ins *m;
   if (src.file == SGX_F_K) {
      /* one limm per component (a stepping constant only has 0.0 / 1.0) */
      assert(n == 1 || !src.step);
      m = ins_alloc(c, SGX_INS_ALU, SGX_OP_LIMM);
      m->nops = 2;
      m->op[0] = vref(v, 0);
      m->op[1] = ref(SGX_F_IMM, src.neg ? src.n ^ 0x80000000u : src.n);
      if (src.abs)
         m->op[1].n &= 0x7fffffff;
      insert_before(at, m);
   } else if (src.h16) {
      /* F16 -> f32: x.f16 - floor(0) under format select (src1 takes any bank
       * and the modifiers) */
      m = ins_alloc(c, SGX_INS_ALU, SGX_OP_FSUBFLR);
      m->nops = 3;
      m->rpt = n;
      m->op[0] = vref(v, 0);
      m->op[1] = src;
      m->op[1].step = n > 1;
      m->op[2] = cref(48);
      m->op[2].step = 0;
      insert_before(at, m);
   } else if (src.neg || src.abs) {
      /* x - floor(0): a move that applies the source modifiers */
      m = ins_alloc(c, SGX_INS_ALU, SGX_OP_FSUBFLR);
      m->nops = 3;
      m->rpt = n;
      m->op[0] = vref(v, 0);
      m->op[1] = src;
      m->op[1].step = n > 1;
      m->op[2] = cref(48);
      m->op[2].step = 0;
      insert_before(at, m);
      legalize(c, m);
   } else {
      m = ins_alloc(c, SGX_INS_ALU, SGX_OP_MOV);
      m->nops = 2;
      m->rpt = n;
      m->op[0] = vref(v, 0);
      m->op[1] = src;
      insert_before(at, m);
      legalize(c, m);
   }
   struct sgx_ref r = vref(v, 0);
   r.step = src.step;
   return r;
}

static void
legalize(struct sgx_ctx *c, struct sgx_ins *i)
{
   unsigned cls = form_class(i->form);
   for (unsigned k = i->ndst; k < i->nops; k++) {
      struct sgx_ref *r = &i->op[k];
      if (r->file == SGX_F_K && r->h16) {
         sgx_fail(c, "16-bit constant in a 32-bit instruction");
         continue;
      }
      if (r->file == SGX_F_K) {
         const struct sgx_slot *s = slot_of(i->form, k);
         int h = hw_const(r->n);
         bool negok = s && s->neg;
         if (r->step && i->rpt > 1) {
            /* only 0.0 / 1.0 have four in a row */
            assert(h == 48 || h == 52);
            if (cls != CLS_INC && cls != CLS_ALL && cls != CLS_TESTMASK)
               h = -1;
         }
         /* ima's src2 negate subtracts: -x is two's complement there */
         bool ineg = i->form == SGX_OP_IMA32 || i->form == SGX_OP_IMA16;
         uint32_t want = r->n;
         if (r->abs)
            want &= 0x7fffffff;
         if (r->neg)
            want = ineg ? -want : want ^ 0x80000000u;
         uint32_t nwant = ineg ? -want : want ^ 0x80000000u;
         if ((h = hw_const(want)) >= 0) {
            *r = cref(h);
            r->step = i->rpt > 1 && (h == 48 || h == 52) ? 1 : 0;
         } else if (negok && i->form != SGX_OP_IMA16 &&
                    (h = hw_const(nwant)) >= 0) {
            bool st = r->step;
            *r = cref(h);
            r->neg = 1;
            r->step = st && i->rpt > 1 && (h == 48 || h == 52);
         } else {
            /* a literal in SA where the slot takes one (driver_consts), else
             * limm */
            struct sgx_ref lit = ref(SGX_F_LIT, 0);
            int ln = c->opts->driver_consts && !c->lit_off &&
                           !sgx_debug(c, SGX_DBG_NO_LIT32) &&
                           slot_ok(i->form, k, &lit)
                        ? lit_run(c, &want, 1)
                        : -1;
            if (ln >= 0) {
               *r = ref(SGX_F_LIT, ln);
            } else {
               struct sgx_ref k2 = ref(SGX_F_K, want);
               k2.step = 0;
               *r = materialize(c, i, k2, 1);
            }
            r->step = 0;
         }
         if (!r->step && cls != CLS_INC && i->rpt > 1)
            sgx_fail(c, "constant can't step in %s", sgx_form_name(i->form));
         if (r->file == SGX_F_C && !slot_ok(i->form, k, r)) {
            /* a slot without constants (src0): through a register */
            struct sgx_ref m = materialize(c, i, *r, i->rpt);
            *r = m;
         }
         continue;
      }
      if (r->h16) {
         /* an F16 half: a format-select operand of the float classes and
          * test (numbers count halves: registers 0-31), the scalar class's
          * F16 source, or a 16-bit pck source; anything else reads it as f32 */
         const struct sgx_slot *s = slot_of(i->form, k);
         bool scalar = sgx_form_is_scalar(i->form);
         bool pck16 = i->form == SGX_OP_PCK_U8_F16 ||
                      i->form == SGX_OP_PCK_F16_F16 ||
                      i->form == SGX_OP_PCK_F32_F16;
         unsigned reg = r->file == SGX_F_V ? r->comp / 2 : r->n / 2;
         bool small = r->file == SGX_F_V || r->file == SGX_F_U || reg < 32;
         struct sgx_ref plain = *r;
         plain.h16 = 0;
         bool kind_ok = slot_ok(i->form, k, &plain);
         if (((s && s->fmt && small && i->form != SGX_OP_TESTMASK) || scalar ||
              pck16 || i->form == SGX_OP_FMAD16) &&
             kind_ok)
            continue;
         /* (a slot with no format select can't read a half at all: mov would
          * take the whole register) */
         if (s && s->fmt && slot_ok(i->form, k, r))
            continue;
      } else if (slot_ok(i->form, k, r)) {
         continue;
      }
      struct sgx_ref m = materialize(c, i, *r, i->rpt);
      r->h16 = 0;
      r->file = m.file;
      r->n = m.n;
      r->comp = m.comp;
      r->neg = r->abs = 0;
   }
}

/* ------------------------------------------------------------------------
 * NIR values -> refs */

static struct sgx_ref
src_comp(struct sgx_ctx *c, nir_legacy_src *ls, unsigned comp)
{
   if (!ls->is_ssa) {
      struct sgx_val *v = &c->vals[ls->reg.handle->index];
      if (v->shadow)
         return v->shadow[comp + ls->reg.base_offset * 4];
      if (sgx_vreg(c, v->n)->half)
         return href(v->n, comp + ls->reg.base_offset * 4);
      return vref(v->n, comp + ls->reg.base_offset * 4);
   }
   struct sgx_val *v = &c->vals[ls->ssa->index];
   switch (v->kind) {
   case VAL_REFS:
      return v->refs[comp];
   case VAL_V:
      if (sgx_vreg(c, v->n)->half)
         return href(v->n, v->comp + comp);
      return vref(v->n, v->comp + comp);
   case VAL_PA:
      return ref(SGX_F_PA, v->n + comp);
   case VAL_U: {
      c->const_used[v->n + comp] = 1;
      struct sgx_ref r = ref(SGX_F_U, v->n + comp);
      r.h16 = c->const_fmt[v->n + comp] == 2 || c->const_fmt[v->n + comp] == 5;
      return r;
   }
   case VAL_CONST:
      if (v->lc && v->lc->def.bit_size == 16) {
         struct sgx_ref r = ref(SGX_F_K, v->lc->value[comp].u16);
         r.h16 = 1;
         return r;
      }
      return ref(SGX_F_K, v->lc ? v->lc->value[comp].u32 : 0);
   default: {
      /* a 32-bit constant no pass recorded (a vec3 load_const a lowering
       * left behind, e.g. the 0, 0, 1 of a shadow sample's vec4): still a
       * constant */
      nir_instr *in = nir_def_instr(ls->ssa);

      if (in && in->type == nir_instr_type_load_const &&
          ls->ssa->bit_size == 32 && comp < ls->ssa->num_components)
         return ref(SGX_F_K, nir_instr_as_load_const(in)->value[comp].u32);
      sgx_fail(c, "use of a value with no register (ssa %u)", ls->ssa->index);
      return ref(SGX_F_C, 48);
   }
   }
}

static struct sgx_ref
alu_src(struct sgx_ctx *c, nir_alu_instr *alu, unsigned s, unsigned comp)
{
   nir_legacy_alu_src ls = nir_legacy_chase_alu_src(&alu->src[s], true);
   struct sgx_ref r = src_comp(c, &ls.src, ls.swizzle[comp]);
   /* on top of any modifiers the value's refs already carry (an F16 view of
    * an fneg folded into f2f32) */
   if (ls.fabs)
      r.abs = 1, r.neg = 0;
   r.neg ^= ls.fneg;
   return r;
}

/* an F16 constant in f32 math: its f32 bits */
static struct sgx_ref
const_f32(struct sgx_ref r)
{
   if (r.file == SGX_F_K && r.h16) {
      union {
         float f;
         uint32_t u;
      } x = {.f = _mesa_half_to_float(r.n & 0xffff)};
      r.n = x.u;
      r.h16 = 0;
   }
   return r;
}

/* the destination of an instruction writing def: a vreg (new for SSA) */
static void
def_dest(struct sgx_ctx *c, nir_def *def, nir_legacy_dest *d, unsigned *vreg,
         unsigned *base)
{
   if (!d->is_ssa) {
      *vreg = c->vals[d->reg.handle->index].n;
      *base = d->reg.base_offset * 4;
      return;
   }
   struct sgx_val *v = &c->vals[d->ssa->index];
   if (v->kind != VAL_V) {
      v->kind = VAL_V;
      v->n = new_vreg(c, d->ssa->num_components);
      v->comp = 0;
   }
   *vreg = v->n;
   *base = v->comp;
}

static bool
ref_next(const struct sgx_ref *a, const struct sgx_ref *b)
{
   if (a->file != b->file || a->neg != b->neg || a->abs != b->abs)
      return false;
   if (a->file == SGX_F_V)
      return a->n == b->n && a->comp + 1 == b->comp;
   if (a->file == SGX_F_K)
      return a->n == b->n && (a->n == 0 || a->n == 0x3f800000);
   return a->n + 1 == b->n;
}

static bool
ref_same(const struct sgx_ref *a, const struct sgx_ref *b)
{
   return a->file == b->file && a->n == b->n && a->comp == b->comp &&
          a->neg == b->neg && a->abs == b->abs;
}

/*
 * Emit form over the components in wmask: dst[i] <- op(src[j][i]).
 * dsts/srcs are per-component refs; splits into runs one instruction can do.
 * fields are applied to each instruction.
 */
struct fieldset {
   unsigned n;
   struct {
      uint16_t id;
      int32_t v;
   } f[6];
};

static void
fs_add(struct fieldset *fs, unsigned id, int32_t v)
{
   assert(fs->n < ARRAY_SIZE(fs->f));
   fs->f[fs->n].id = id;
   fs->f[fs->n++].v = v;
}

/* the register a vreg reference names (h16 refs count halves) */
static bool
same_vreg_reg(const struct sgx_ref *a, const struct sgx_ref *b)
{
   return a->file == SGX_F_V && b->file == SGX_F_V && a->n == b->n &&
          (a->h16 ? a->comp / 2 : a->comp) == (b->h16 ? b->comp / 2 : b->comp);
}

/* two F16 halves of one register */
static bool
same_reg16(const struct sgx_ref *a, const struct sgx_ref *b)
{
   if (!a->h16 || !b->h16 || a->file != b->file || a->lane || b->lane)
      return false;
   if (a->file == SGX_F_V)
      return a->n == b->n && a->comp / 2 == b->comp / 2;
   return (a->file == SGX_F_PA || a->file == SGX_F_R) && a->n / 2 == b->n / 2;
}

static void emit_runs_raw(struct sgx_ctx *c, unsigned form, unsigned wmask,
                          struct sgx_ref dst[4], unsigned nsrc,
                          struct sgx_ref src[][4], const struct fieldset *fs,
                          uint8_t pred);
static void emit_bw(struct sgx_ctx *c, unsigned form, struct sgx_ref d,
                    struct sgx_ref a, struct sgx_ref b, bool inv);

/* components are written in order, so a source naming a register an earlier
 * component already wrote (r = r.yzwx in a loop) would read the new value:
 * compute into a temporary, then copy */
static void
emit_runs(struct sgx_ctx *c, unsigned form, unsigned wmask,
          struct sgx_ref dst[4], unsigned nsrc, struct sgx_ref src[][4],
          const struct fieldset *fs, uint8_t pred)
{
   /* a core that reads src0's abs bit of fmad, fadm and fmsa as a negate
    * (the SGX530, ISA.md "SGX530"): src0 takes |x| from a register,
    * max(x, -x) */
   struct sgx_ref s530[3][4];
   if (c->core->src0_abs_negates && nsrc == 3 &&
       (form == SGX_OP_FMAD || form == SGX_OP_FADM || form == SGX_OP_FMSA)) {
      bool abs0 = false;
      for (unsigned k = 0; k < 4; k++)
         abs0 |= (wmask >> k & 1) && src[0][k].abs;
      if (abs0) {
         unsigned t = new_vreg(c, 4);
         struct sgx_ref td[4], mx[3][4];
         memcpy(s530, src, sizeof(s530));
         for (unsigned k = 0; k < 4; k++) {
            bool ab = src[0][k].abs;

            td[k] = vref(t, k);
            mx[0][k] = mx[1][k] = mx[2][k] = src[0][k];
            mx[0][k].abs = mx[1][k].abs = mx[2][k].abs = 0;
            if (ab) {
               mx[0][k].neg = mx[1][k].neg = 0;
               mx[2][k].neg = 1;
            }
            s530[0][k] = td[k];
            if (ab && src[0][k].neg) {
               /* src0 has no negate: -|x| * y = |x| * -y */
               if (form != SGX_OP_FMAD)
                  sgx_fail(c, "%s: -|src0|", sgx_form_name(form));
               s530[1][k].neg ^= 1;
            }
         }
         /* (sub 1 is max(src1, src2) there) */
         emit_runs_raw(c, SGX_OP_FMINMAX, wmask, td, 3, mx, &(struct fieldset){0}, 0);
         src = s530;
      }
   }
   bool clash = false;
   for (unsigned w = 0; w < 4; w++)
      for (unsigned k = w + 1; k < 4; k++)
         for (unsigned s = 0; s < nsrc; s++)
            if ((wmask >> w & 1) && (wmask >> k & 1) &&
                same_vreg_reg(&dst[w], &src[s][k]))
               clash = true;
   if (!clash || dst[ffs(wmask) - 1].h16) {
      emit_runs_raw(c, form, wmask, dst, nsrc, src, fs, pred);
      return;
   }
   unsigned t = new_vreg(c, 4);
   struct sgx_ref td[4], ts[1][4];
   for (unsigned k = 0; k < 4; k++) {
      td[k] = vref(t, k);
      ts[0][k] = td[k];
   }
   emit_runs_raw(c, form, wmask, td, nsrc, src, fs, pred);
   emit_runs_raw(c, SGX_OP_MOV, wmask, dst, 1, ts, &(struct fieldset){0}, pred);
}

static void
emit_runs_raw(struct sgx_ctx *c, unsigned form, unsigned wmask,
              struct sgx_ref dst[4], unsigned nsrc, struct sgx_ref src[][4],
              const struct fieldset *fs, uint8_t pred)
{
   unsigned cls = form_class(form);
   unsigned mr = max_rpt(cls);
   bool scalar = sgx_form_is_scalar(form);
   unsigned i = 0;
   while (i < 4) {
      if (!(wmask & (1u << i))) {
         i++;
         continue;
      }
      unsigned n = 1;
      int mode[3] = {-1, -1, -1}; /* 1 step, 0 hold */
      while (n < mr && i + n < 4 && (wmask & (1u << (i + n)))) {
         unsigned j = i + n;
         struct sgx_ref dp = dst[j - 1];
         if (scalar && dp.h16) {
            if (dp.file == SGX_F_V)
               dp.comp += 1;
            else
               dp.n += 1;
         }
         if (!ref_next(&dp, &dst[j]) || dst[j].file == SGX_F_K)
            break;
         bool ok = true;
         int nm[3];
         for (unsigned s = 0; s < nsrc; s++) {
            nm[s] = mode[s];
            bool st = ref_next(&src[s][j - 1], &src[s][j]);
            if (scalar && src[s][j].h16) {
               /* a scalar op's F16 source steps by register, its half fixed
                * (the source format has no half step) */
               struct sgx_ref a = src[s][j - 1];
               if (a.file == SGX_F_V)
                  a.comp += 1;
               else
                  a.n += 1;
               st = ref_next(&a, &src[s][j]);
            }
            bool hd = ref_same(&src[s][j - 1], &src[s][j]) && cls == CLS_INC;
            if (nm[s] < 0)
               nm[s] = st ? 1 : hd ? 0 : -2;
            else if ((nm[s] == 1 && !st) || (nm[s] == 0 && !hd))
               nm[s] = -2;
            if (nm[s] == -2)
               ok = false;
         }
         if (!ok)
            break;
         for (unsigned s = 0; s < nsrc; s++)
            mode[s] = nm[s];
         n++;
      }
      struct sgx_ins *in = ins_alloc(c, SGX_INS_ALU, form);
      in->rpt = n;
      in->pred = pred;
      in->nops = 1 + nsrc;
      in->op[0] = dst[i];
      for (unsigned s = 0; s < nsrc; s++) {
         in->op[1 + s] = src[s][i];
         in->op[1 + s].step = n > 1 ? mode[s] == 1 : 1;
      }
      for (unsigned k = 0; k < fs->n; k++)
         fld(in, fs->f[k].id, fs->f[k].v);
      emit(c, in);
      i += n;
   }
}

static bool
is_rpa(const struct sgx_ref *r)
{
   return r->file == SGX_F_V || r->file == SGX_F_R || r->file == SGX_F_PA;
}

/* ------------------------------------------------------------------------
 * ALU */

static const struct fieldset NOF = {0};

/* d = min(max(s0, s1), s2).  One fminmax on the SGX545; the SGX530's
 * min/max take two sources (sub 1 max, sub 0 min of src1 and src2, ISA.md
 * "SGX530"), so there it is max into a temporary, then min */
static void
emit_clamp(struct sgx_ctx *c, unsigned wmask, struct sgx_ref d[4], struct sgx_ref s[3][4])
{
   if (c->core->fminmax3) {
      emit_runs(c, SGX_OP_FMINMAX, wmask, d, 3, s, &NOF, 0);
      return;
   }
   unsigned t = new_vreg(c, 4);
   struct sgx_ref td[4], mx[3][4], mn[3][4];
   for (unsigned k = 0; k < 4; k++) {
      td[k] = vref(t, k);
      mx[0][k] = s[0][k], mx[1][k] = s[0][k], mx[2][k] = s[1][k];
      mn[0][k] = td[k], mn[1][k] = td[k], mn[2][k] = s[2][k];
   }
   emit_runs(c, SGX_OP_FMINMAX, wmask, td, 3, mx, &NOF, 0);
   emit_runs(c, SGX_OP_FMAXMIN, wmask, d, 3, mn, &NOF, 0);
}

/* ------------------------------------------------------------------------
 * float16 (mediump): values are F16 halves, two per
 * register; arithmetic is fmad16 on lane pairs (per-source swizzle
 * lohi / ll / hh / f32-converted, rounds to nearest), packing is
 * pck.f16.f16, conversions pck/fmad16. */

enum { SWZ_LOHI = 0, SWZ_LL = 1, SWZ_HH = 2, SWZ_F32 = 3 };

static bool
same_reg_pair(const struct sgx_ref *a, const struct sgx_ref *b)
{
   if (!a->h16 || !b->h16 || a->file != b->file || a->neg != b->neg ||
       a->abs != b->abs)
      return false;
   if (a->file == SGX_F_V)
      return a->n == b->n && !(a->comp & 1) && b->comp == a->comp + 1;
   if (a->file == SGX_F_U)
      return !(a->n & 1) && b->n == a->n + 1;
   return a->file != SGX_F_K && !(a->n & 1) && b->n == a->n + 1;
}

static struct sgx_ins *
add(struct sgx_ctx *c, struct sgx_ins *i)
{
   list_addtail(&i->link, &c->ins);
   return i;
}

/* lo <- a, hi <- b (F16 halves) into a new register (a 2-half vreg) */
static struct sgx_ref pair_reg(struct sgx_ctx *c, struct sgx_ref a,
                               struct sgx_ref b);
static struct sgx_ref pair_reg_plain(struct sgx_ctx *c, struct sgx_ref a,
                                     struct sgx_ref b);

/* an F16 value of a 32-bit ref: fmad16 t, x(f32), c45, c48 -> both lanes */
static struct sgx_ref
f32_to_h(struct sgx_ctx *c, struct sgx_ref x)
{
   unsigned t = new_vreg16(c, 2);
   struct sgx_ins *i = ins_alloc(c, SGX_INS_ALU, SGX_OP_FMAD16);
   i->nops = 4;
   i->op[0] = href(t, 0);
   /* (an F16 constant: its f32 value, not its bits read as f32; dEQP random
    * exponential.14's log(vec4(c, 2.0, ...)) took log2(denormal)) */
   x = const_f32(x);
   if (x.file == SGX_F_K) {
      int h = hw_const(x.n);
      if (h < 0) {
         unsigned l = new_vreg(c, 1);
         struct sgx_ins *m = ins_alloc(c, SGX_INS_ALU, SGX_OP_LIMM);
         m->nops = 2;
         m->op[0] = vref(l, 0);
         m->op[1] = ref(SGX_F_IMM, x.n);
         add(c, m);
         x = vref(l, 0);
      } else {
         x = cref(h);
      }
   }
   if (!is_rpa(&x) || x.neg || x.abs) {
      unsigned v = new_vreg(c, 1);
      struct sgx_ref dd[4] = {vref(v, 0)}, ss[2][4] = {{x}, {cref(48)}};
      emit_runs(c, x.neg || x.abs ? SGX_OP_FSUBFLR : SGX_OP_MOV, 1, dd,
                x.neg || x.abs ? 2 : 1, ss, &NOF, 0);
      x = vref(v, 0);
   }
   i->op[1] = x;
   i->op[2] = cref(45);
   i->op[3] = cref(48);
   fld(i, SGX_FLD_SWZ0, SWZ_F32);
   add(c, i);
   return href(t, 0);
}

static struct sgx_ref pair_src(struct sgx_ctx *c, struct sgx_ref a,
                               struct sgx_ref b, int *swz);

/* a pck.f16.f16 source for an F16 value: a constant's half bits go in as a
 * register pair (an F16 constant's bits are not an f32), f32 is converted */
static struct sgx_ref
store_h(struct sgx_ctx *c, struct sgx_ref x)
{
   if (x.file == SGX_F_K && x.h16) {
      int sw;
      struct sgx_ref r = pair_src(c, x, x, &sw);
      r.h16 = 1;
      r.lane = 0;
      return r;
   }
   if (!x.h16 || x.file == SGX_F_K)
      return f32_to_h(c, x);
   return x;
}

/* n literal words in consecutive SA slots (driver_consts): an existing run
 * of them or new ones; -1 when there is no room */
static int
lit_run(struct sgx_ctx *c, const uint32_t *w, unsigned n)
{
   for (unsigned s = 0; s + n <= c->n_lits; s++) {
      unsigned j = 0;
      while (j < n && c->lit_packed_k[s + j] < 0 && c->lit_bits[s + j] == w[j])
         j++;
      if (j == n)
         return s;
   }
   if (c->n_lits + n > ARRAY_SIZE(c->lit_bits))
      return -1;
   unsigned s = c->n_lits;
   for (unsigned j = 0; j < n; j++)
      c->lit_bits[c->n_lits++] = w[j];
   return s;
}

/* a register operand for a fmad16 source reading lanes (a, b), and its
 * swizzle */
static struct sgx_ref
pair_src(struct sgx_ctx *c, struct sgx_ref a, struct sgx_ref b, int *swz)
{
   if (a.file == SGX_F_K && a.h16 && b.file == SGX_F_K && b.h16) {
      /* the modifiers go into the bits (abs, then negate) */
      uint32_t ha = a.n & 0xffff, hb = b.n & 0xffff;
      if (a.abs)
         ha &= 0x7fff;
      if (a.neg)
         ha ^= 0x8000;
      if (b.abs)
         hb &= 0x7fff;
      if (b.neg)
         hb ^= 0x8000;
      uint32_t w = ha | hb << 16;
      *swz = SWZ_LOHI;
      if (w == 0)
         return cref(48);
      if (w == 0x3c003c00)
         return cref(45);
      if (c->opts->driver_consts && !c->lit_off) {
         /* a literal in SA, beside the uniforms */
         unsigned n;
         for (n = 0;
              n < c->n_lits && (c->lit_packed_k[n] >= 0 || c->lit_bits[n] != w);
              n++)
            ;
         if (n < ARRAY_SIZE(c->lit_bits)) {
            if (n == c->n_lits)
               c->lit_bits[c->n_lits++] = w;
            struct sgx_ref r = ref(SGX_F_LIT, n);
            r.h16 = 1;
            return r;
         }
      }
      unsigned l = new_vreg16(c, 2);
      struct sgx_ins *m = ins_alloc(c, SGX_INS_ALU, SGX_OP_LIMM);
      m->nops = 2;
      m->op[0] = href(l, 0);
      m->op[1] = ref(SGX_F_IMM, w);
      add(c, m);
      return href(l, 0);
   }
   if (same_reg_pair(&a, &b)) {
      *swz = SWZ_LOHI;
      return a;
   }
   if (ref_same(&a, &b) && a.h16 && a.file != SGX_F_K) {
      bool hi = a.file == SGX_F_V ? (a.comp & 1) : (a.n & 1);
      *swz = hi ? SWZ_HH : SWZ_LL;
      struct sgx_ref r = a;
      if (r.file == SGX_F_V)
         r.comp &= ~1u;
      else if (r.file != SGX_F_U)
         r.n &= ~1u;
      /* (a uniform keeps its own number: the encoder finds its SA register,
       * and constant 2m may have none when only 2m+1 is read) */
      return r;
   }
   if (ref_same(&a, &b) && !a.h16 && a.file != SGX_F_K) {
      *swz = SWZ_F32;
      return a;
   }
   *swz = SWZ_LOHI;
   return pair_reg(c, a, b);
}

static struct sgx_ref
pair_reg(struct sgx_ctx *c, struct sgx_ref a, struct sgx_ref b)
{
   /* pck has no modifiers: pack the plain halves, put the (common) modifiers
    * on the packed register */
   if (a.neg != b.neg || a.abs != b.abs) {
      sgx_fail(c, "F16 pair with different modifiers per lane");
      return a;
   }
   bool ng = a.neg, ab = a.abs;
   a.neg = a.abs = b.neg = b.abs = 0;
   struct sgx_ref r = pair_reg_plain(c, a, b);
   r.neg = ng;
   r.abs = ab;
   return r;
}

static struct sgx_ref
pair_reg_plain(struct sgx_ctx *c, struct sgx_ref a, struct sgx_ref b)
{
   if (!a.h16)
      a = f32_to_h(c, a);
   if (!b.h16)
      b = f32_to_h(c, b);
   if (a.file == SGX_F_K && b.file == SGX_F_K) {
      int sw;
      return pair_src(c, a, b, &sw);
   }
   /* a constant beside a half (vec2(v.y, 0.5)): its half bits from a
    * register */
   if (a.file == SGX_F_K)
      a = store_h(c, a);
   if (b.file == SGX_F_K)
      b = store_h(c, b);
   unsigned t = new_vreg16(c, 2);
   struct sgx_ins *i = ins_alloc(c, SGX_INS_ALU, SGX_OP_PCK_F16_F16);
   i->nops = 3;
   i->op[0] = href(t, 0);
   i->op[1] = a;
   i->op[2] = b;
   add(c, i);
   return href(t, 0);
}

/* d.pair <- s0 * s1 + s2 on lanes (2p, 2p+1); src[j][lane] */
static void
fmad16(struct sgx_ctx *c, struct sgx_ref dpair, struct sgx_ref s[3][2])
{
   struct sgx_ref(*sp)[2] = s;
   int swz[3];
   struct sgx_ref r[3];
   /* src0 is r/pa only and has no negate: swap the factors, fold the negate */
   if ((!is_rpa(&sp[0][0]) || sp[0][0].neg) && is_rpa(&sp[1][0]) &&
       !sp[1][0].neg) {
      struct sgx_ref t0 = sp[0][0], t1 = sp[0][1];
      sp[0][0] = sp[1][0];
      sp[0][1] = sp[1][1];
      sp[1][0] = t0;
      sp[1][1] = t1;
   }
   /* x * 1 + y with x a constant: y * 1 + x, and x * 1 - y: y * -1 + x
    * (exact either way; src0 takes no constant and no negate) */
   bool one = true;
   for (unsigned l = 0; l < 2; l++)
      one &= sp[1][l].file == SGX_F_K && sp[1][l].h16 && !sp[1][l].neg &&
             !sp[1][l].abs && (sp[1][l].n & 0xffff) == 0x3c00;
   bool neg2 = sp[2][0].neg && sp[2][1].neg && !sp[2][0].abs && !sp[2][1].abs &&
               !sgx_debug(c, SGX_DBG_NO_CONST_SWAP);
   if (one && !is_rpa(&sp[0][0]) && is_rpa(&sp[2][0]) && is_rpa(&sp[2][1]) &&
       ((!sp[2][0].neg && !sp[2][1].neg) || neg2)) {
      struct sgx_ref t0 = sp[0][0], t1 = sp[0][1];
      sp[0][0] = sp[2][0];
      sp[0][1] = sp[2][1];
      sp[2][0] = t0;
      sp[2][1] = t1;
      if (neg2) {
         sp[0][0].neg = sp[0][1].neg = 0;
         sp[1][0].neg = sp[1][1].neg = 1; /* -1: -c45 below */
      }
   }
   bool neg0 = sp[0][0].neg;
   sp[0][0].neg = sp[0][1].neg = 0;
   for (unsigned j = 0; j < 3; j++) {
      if (j && sp[j][0].file == SGX_F_K && sp[j][0].h16 &&
          sp[j][1].file == SGX_F_K && sp[j][1].h16 &&
          ((sp[j][0].n ^ (sp[j][0].neg ? 0x8000 : 0)) & 0xffff) == 0xbc00 &&
          ((sp[j][1].n ^ (sp[j][1].neg ? 0x8000 : 0)) & 0xffff) == 0xbc00) {
         /* (-1, -1): -c45 (no limm) */
         r[j] = cref(45);
         r[j].neg = 1;
         swz[j] = SWZ_LOHI;
         continue;
      }
      r[j] = pair_src(c, sp[j][0], sp[j][1], &swz[j]);
   }
   if (!is_rpa(&r[0])) {
      c->lit_off = true;
      r[0] = pair_reg(c, sp[0][0], sp[0][1]);
      c->lit_off = false;
      swz[0] = SWZ_LOHI;
   }
   if (!is_rpa(&r[0]) && sp[0][0].file == SGX_F_K && sp[0][1].file == SGX_F_K) {
      /* a constant pair with a hardware constant's value (0, 1.0): src0
       * takes registers only, so limm it */
      struct sgx_ref a = sp[0][0], b = sp[0][1];
      uint32_t ha = a.n & 0xffff, hb = b.n & 0xffff;
      if (a.abs)
         ha &= 0x7fff;
      if (a.neg)
         ha ^= 0x8000;
      if (b.abs)
         hb &= 0x7fff;
      if (b.neg)
         hb ^= 0x8000;
      unsigned l = new_vreg16(c, 2);
      struct sgx_ins *m = ins_alloc(c, SGX_INS_ALU, SGX_OP_LIMM);
      m->nops = 2;
      m->op[0] = href(l, 0);
      m->op[1] = ref(SGX_F_IMM, ha | hb << 16);
      add(c, m);
      r[0] = href(l, 0);
      swz[0] = SWZ_LOHI;
   }
   if (neg0)
      r[1].neg ^= 1;
   struct sgx_ins *i = ins_alloc(c, SGX_INS_ALU, SGX_OP_FMAD16);
   i->nops = 4;
   i->op[0] = dpair;
   for (unsigned j = 0; j < 3; j++)
      i->op[1 + j] = r[j];
   fld(i, SGX_FLD_SWZ0, swz[0]);
   fld(i, SGX_FLD_SWZ1, swz[1]);
   fld(i, SGX_FLD_SWZ2, swz[2]);
   add(c, i);
}

static void
set_refs(struct sgx_ctx *c, nir_def *def, const struct sgx_ref *r, unsigned n)
{
   struct sgx_val *v = &c->vals[def->index];
   v->kind = VAL_REFS;
   v->refs = ralloc_array(c, struct sgx_ref, 4);
   for (unsigned k = 0; k < 4; k++)
      v->refs[k] = r[k < n ? k : 0];
}

static void emit_alu(struct sgx_ctx *c, nir_alu_instr *alu);
static struct sgx_ref cond_f32(struct sgx_ctx *c, struct sgx_ref r);

/* a 16-bit op done in f32: the instruction selected as if the def were
 * 32-bit (its F16 sources are format-select operands), then each component
 * rounded to F16 */
static void
alu_as_f32(struct sgx_ctx *c, nir_alu_instr *alu)
{
   unsigned nc = alu->def.num_components;
   alu->def.bit_size = 32;
   struct sgx_val save = c->vals[alu->def.index];
   /* (into the def: a 16-bit register it's stored to gets it by the store's
    * pck, not as f32) */
   c->def_dest = true;
   emit_alu(c, alu);
   c->def_dest = false;
   alu->def.bit_size = 16;
   struct sgx_val *v = &c->vals[alu->def.index];
   struct sgx_ref r[4];
   for (unsigned k = 0; k < nc; k++) {
      nir_legacy_src ls = {.is_ssa = true, .ssa = &alu->def};
      r[k] = f32_to_h(c, src_comp(c, &ls, k));
   }
   (void)save;
   set_refs(c, &alu->def, r, nc);
   (void)v;
}

/* a register holding the F16 pair (x, y) as is: the pair itself, a constant's
 * bits, or a pck.f16.f16 */
static struct sgx_ref
whole_pair(struct sgx_ctx *c, struct sgx_ref x, struct sgx_ref y)
{
   int sw;
   if (x.file == SGX_F_K && y.file == SGX_F_K)
      return pair_src(c, x, y, &sw);
   if (same_reg_pair(&x, &y))
      return x;
   return pair_reg_plain(c, x, y);
}

/* the half (0, 1) a plain F16 register operand names, -1 for anything else */
static int
half_of(const struct sgx_ref *x)
{
   if (!x->h16 || x->neg || x->abs || x->lane ||
       (x->file != SGX_F_V && x->file != SGX_F_PA && x->file != SGX_F_R))
      return -1;
   return (x->file == SGX_F_V ? x->comp : x->n) & 1;
}

/* the whole register holding that half */
static struct sgx_ref
whole_reg(struct sgx_ref x)
{
   if (x.file == SGX_F_V)
      x.comp &= ~1u;
   else
      x.n &= ~1u;
   return x;
}

/* An F16 select on one 32-bit condition for every channel (two-sided
 * lighting's gl_Color = gl_FrontFacing ? gl_FrontColor : gl_BackColor):
 * movc.nz.i32 on whole register pairs, exact and without widening. false: not
 * that shape. */
static bool
csel16(struct sgx_ctx *c, nir_alu_instr *alu, struct sgx_ref s[3][4])
{
   unsigned nc = alu->def.num_components;
   struct sgx_ref cond = s[0][0];
   if (cond.h16 || cond.neg || cond.abs || !is_rpa(&cond))
      return false;
   for (unsigned k = 0; k < nc; k++) {
      if (!ref_same(&s[0][k], &cond))
         return false;
      for (unsigned j = 1; j < 3; j++)
         if (s[j][k].neg || s[j][k].abs)
            return false;
   }
   unsigned t = new_vreg16(c, ALIGN_POT(nc, 2));
   struct sgx_ref r[4] = {0};
   for (unsigned p = 0; 2 * p < nc; p++) {
      unsigned l1 = 2 * p + 1 < nc ? 2 * p + 1 : 2 * p;
      struct sgx_ins *i = ins_alloc(c, SGX_INS_ALU, SGX_OP_MOVC_I32);
      i->nops = 4;
      i->op[0] = href(t, 2 * p);
      i->op[1] = cond;
      int h1 = half_of(&s[1][l1]), h2 = half_of(&s[2][l1]);
      if (l1 == 2 * p && h1 >= 0 && h1 == h2 &&
          !sgx_debug(c, SGX_DBG_NO_CSEL1)) {
         /* one lane, in the same half of both: their registers as they are,
          * the result in that half */
         i->op[2] = whole_reg(s[1][l1]);
         i->op[3] = whole_reg(s[2][l1]);
         r[l1] = href(t, 2 * p + h1);
      } else {
         i->op[2] = whole_pair(c, s[1][2 * p], s[1][l1]);
         i->op[3] = whole_pair(c, s[2][2 * p], s[2][l1]);
         r[2 * p] = href(t, 2 * p);
         r[l1] = href(t, l1);
      }
      fld(i, SGX_FLD_COND, 1);
      add(c, i);
   }
   set_refs(c, &alu->def, r, nc);
   return true;
}

/* Booleans as test masks (0 or 0xffffffff, what testmask.dword writes and
 * movc.nz takes as false / true): a comparison, or an or (fmax) / and
 * (fmul) of two such, every reader of which is a select's condition or
 * another such or / and. They stay masks, the or / and bitwise, instead of
 * 1.0 / 0.0 floats (glamor's gradients: or chains of comparisons) */
static bool mask_bool_def(nir_def *def, unsigned depth);

static bool
mask_bool_src(const nir_alu_instr *a, unsigned depth)
{
   return depth < 8 && mask_bool_def(a->src[0].src.ssa, depth + 1) &&
          mask_bool_def(a->src[1].src.ssa, depth + 1);
}

static bool
mask_bool_def(nir_def *def, unsigned depth)
{
   nir_instr *p = nir_def_instr(def);
   if (p->type != nir_instr_type_alu || def->bit_size != 32)
      return false;
   nir_alu_instr *a = nir_instr_as_alu(p);
   switch (a->op) {
   case nir_op_slt:
   case nir_op_sge:
   case nir_op_seq:
   case nir_op_sne:
      return true;
   case nir_op_fmax:
   case nir_op_fmul:
      return mask_bool_src(a, depth);
   default:
      return false;
   }
}

static bool
mask_bool_uses(nir_def *def, unsigned depth)
{
   if (depth > 8)
      return false;
   nir_foreach_use_including_if (u, def) {
      /* (an if tests the mask bitwise: test.and.eq) */
      if (nir_src_is_if(u))
         continue;
      nir_instr *ui = nir_src_use_instr(u);
      if (ui->type != nir_instr_type_alu)
         return false;
      nir_alu_instr *a = nir_instr_as_alu(ui);
      if ((a->op == nir_op_fcsel || a->op == nir_op_b32csel) &&
          u == &a->src[0].src)
         continue;
      if ((a->op == nir_op_fmax || a->op == nir_op_fmul) &&
          mask_bool_src(a, 0) && mask_bool_uses(&a->def, depth + 1))
         continue;
      return false;
   }
   return true;
}

static bool
mask_bool(nir_alu_instr *alu)
{
   return mask_bool_def(&alu->def, 0) && mask_bool_uses(&alu->def, 0);
}

/* d is held as a test mask, not 1.0 / 0.0 (the comparison and or / and
 * paths of emit_alu decide the same way) */
static bool
held_as_mask(struct sgx_ctx *c, nir_def *d)
{
   nir_instr *p = nir_def_instr(d);
   if (p->type != nir_instr_type_alu || sgx_debug(c, SGX_DBG_NO_CONDMASK) ||
       sgx_debug(c, SGX_DBG_NO_MASK_BOOL))
      return false;
   nir_legacy_alu_dest ld = nir_legacy_chase_alu_dest(d);
   return ld.dest.is_ssa && !ld.fsat && mask_bool(nir_instr_as_alu(p));
}

/* every use of a 32-bit bool is a select's condition */
static bool
cond_only(nir_def *def)
{
   nir_foreach_use_including_if (u, def) {
      nir_instr *ui = nir_src_is_if(u) ? NULL : nir_src_use_instr(u);
      if (!ui || ui->type != nir_instr_type_alu ||
          (nir_instr_as_alu(ui)->op != nir_op_fcsel &&
           nir_instr_as_alu(ui)->op != nir_op_b32csel) ||
          u != &nir_instr_as_alu(ui)->src[0].src)
         return false;
   }
   return true;
}

/* a 32-bit select of values held as F16 halves (mediump varyings through
 * f2f32): csel16's whole-pair movc, the result still F16 halves */
static bool
f16_pairs(struct sgx_ctx *c, nir_alu_instr *alu)
{
   for (unsigned j = 1; j < 3; j++)
      for (unsigned k = 0; k < alu->def.num_components; k++)
         if (!alu_src(c, alu, j, k).h16)
            return false;
   return true;
}

/* the value of a 16-bit def lives in a new 16-bit vreg; pairs of it */
static void
emit_alu16(struct sgx_ctx *c, nir_alu_instr *alu)
{
   unsigned nc = alu->def.num_components,
            nin = nir_op_infos[alu->op].num_inputs;
   struct sgx_ref s[3][4];
   for (unsigned j = 0; j < nin && j < 3; j++)
      for (unsigned k = 0; k < nc; k++)
         s[j][k] = alu_src(c, alu, j, k);
   if ((alu->op == nir_op_fcsel || alu->op == nir_op_b32csel) &&
       csel16(c, alu, s))
      return;
   if (alu->op == nir_op_b2f16 && c->opts->native_integers) {
      /* a boolean is 0 / ~0 with native integers, so the halves it names
       * read as 0xffff (a NaN) or 0: 1.0's 0x3c00 masked out of it */
      struct sgx_ref r[4];
      for (unsigned k = 0; k < nc; k++) {
         if (s[0][k].file == SGX_F_K) {
            r[k] = ref(SGX_F_K, s[0][k].n ? 0x3c00 : 0);
            r[k].h16 = 1;
            continue;
         }
         unsigned t = new_vreg(c, 1);
         emit_bw(c, SGX_OP_AND, vref(t, 0), s[0][k], ref(SGX_F_K, 0x3c00),
                 false);
         r[k] = href(t, 0);
      }
      set_refs(c, &alu->def, r, nc);
      return;
   }
   if (alu->op == nir_op_fmin || alu->op == nir_op_fmax ||
       alu->op == nir_op_fdot2 || alu->op == nir_op_fdot3 ||
       alu->op == nir_op_fdot4 || alu->op == nir_op_fsat ||
       alu->op == nir_op_fcsel || alu->op == nir_op_b32csel ||
       alu->op == nir_op_fsqrt || alu->op == nir_op_fsin_agx) {
      /* no F16 form: the f32 instruction reading the F16 halves (format
       * select), result converted back with fmad16's rounding */
      alu_as_f32(c, alu);
      return;
   }
   if (alu->op == nir_op_mov || alu->op == nir_op_vec2 ||
       alu->op == nir_op_vec3 || alu->op == nir_op_vec4 ||
       alu->op == nir_op_f2f16 || alu->op == nir_op_b2f16) {
      /* an alias of the halves it names (f2f16 of an F16-held 32-bit value is
       * a no-op; of a real f32 value, a rounding fmad16) */
      struct sgx_ref r[4];
      if (alu->op == nir_op_f2f16) {
         /* an f32 uniform read as F16: pck.f16.f32, two halves at a time,
          * truncating (checked on hardware) */
         for (unsigned k = 0; k < nc; k++) {
            r[k] = s[0][k];
            if (r[k].file != SGX_F_U || r[k].h16 || r[k].neg || r[k].abs)
               continue;
            bool two = k + 1 < nc && s[0][k + 1].file == SGX_F_U &&
                       !s[0][k + 1].h16 && !s[0][k + 1].neg && !s[0][k + 1].abs;
            unsigned t = new_vreg16(c, 2);
            struct sgx_ins *pk = ins_alloc(c, SGX_INS_ALU, SGX_OP_PCK_F16_F32);
            pk->nops = 3;
            pk->op[0] = href(t, 0);
            pk->op[1] = s[0][k];
            pk->op[2] = two ? s[0][k + 1] : s[0][k];
            add(c, pk);
            r[k] = href(t, 0);
            if (two)
               r[++k] = href(t, 1);
         }
         for (unsigned k = 0; k < nc; k++) {
            if (r[k].h16)
               continue;
            if (r[k].file == SGX_F_K) {
               r[k].n = _mesa_float_to_half(uif(r[k].n));
               r[k].h16 = 1;
            } else {
               r[k] = f32_to_h(c, r[k]);
            }
         }
         set_refs(c, &alu->def, r, nc);
         return;
      }
      for (unsigned k = 0; k < nc; k++) {
         r[k] = alu->op == nir_op_mov || alu->op == nir_op_f2f16 ||
                      alu->op == nir_op_b2f16
                   ? s[0][k]
                   : alu_src(c, alu, k, 0);
         if (r[k].file == SGX_F_K && !r[k].h16) {
            /* a constant: its F16 bits (round to nearest) */
            r[k].n = _mesa_float_to_half(uif(r[k].n));
            r[k].h16 = 1;
         } else if (!r[k].h16 && alu->op == nir_op_f2f16) {
            r[k] = f32_to_h(c, r[k]);
         }
         /* (a vecN or mov of an f32 value, a fract's: it stays f32; an F16
          * reader converts it, the color packs it from f32) */
      }
      set_refs(c, &alu->def, r, nc);
      return;
   }
   if (alu->op == nir_op_ffract) {
      /* fsubflr's f32 result as is (a U8 pack reads f32); an F16 reader
       * converts where it reads it */
      struct sgx_ref r[4];
      for (unsigned k = 0; k < nc; k++) {
         unsigned f = new_vreg(c, 1);
         struct sgx_ins *i = ins_alloc(c, SGX_INS_ALU, SGX_OP_FSUBFLR);
         i->nops = 3;
         i->op[0] = vref(f, 0);
         i->op[1] = s[0][k];
         i->op[2] = s[0][k];
         emit(c, i);
         r[k] = vref(f, 0);
      }
      set_refs(c, &alu->def, r, nc);
      return;
   }
   unsigned d = new_vreg16(c, ALIGN_POT(nc, 2));
   c->vals[alu->def.index].kind = VAL_V;
   c->vals[alu->def.index].n = d;
   c->vals[alu->def.index].comp = 0;
   for (unsigned p = 0; p < (nc + 1) / 2; p++) {
      unsigned l0 = 2 * p, l1 = MIN2(2 * p + 1, nc - 1);
      struct sgx_ref m[3][2];
      struct sgx_ref dp = href(d, 2 * p);
      switch (alu->op) {
      case nir_op_fmul:
         m[0][0] = s[0][l0];
         m[0][1] = s[0][l1];
         m[1][0] = s[1][l0];
         m[1][1] = s[1][l1];
         m[2][0] = ref(SGX_F_K, 0);
         m[2][0].h16 = 1;
         m[2][1] = m[2][0];
         fmad16(c, dp, m);
         break;
      case nir_op_fadd:
         m[0][0] = s[0][l0];
         m[0][1] = s[0][l1];
         m[1][0] = ref(SGX_F_K, 0x3c00);
         m[1][0].h16 = 1;
         m[1][1] = m[1][0];
         m[2][0] = s[1][l0];
         m[2][1] = s[1][l1];
         fmad16(c, dp, m);
         break;
      case nir_op_fmad:
      case nir_op_ffma:
      case nir_op_ffma_weak:
         for (unsigned j = 0; j < 3; j++) {
            m[j][0] = s[j][l0];
            m[j][1] = s[j][l1];
         }
         fmad16(c, dp, m);
         break;
      case nir_op_fneg:
      case nir_op_fabs:
         m[0][0] = s[0][l0];
         m[0][1] = s[0][l1];
         if (alu->op == nir_op_fneg) {
            m[0][0].neg ^= 1;
            m[0][1].neg ^= 1;
         } else {
            m[0][0].abs = m[0][1].abs = 1;
            m[0][0].neg = m[0][1].neg = 0;
         }
         m[1][0] = ref(SGX_F_K, 0x3c00);
         m[1][0].h16 = 1;
         m[1][1] = m[1][0];
         m[2][0] = ref(SGX_F_K, 0);
         m[2][0].h16 = 1;
         m[2][1] = m[2][0];
         fmad16(c, dp, m);
         break;
      case nir_op_flrp: {
         /* mix: b * t + a, then t * -a + that */
         unsigned t = new_vreg16(c, 2);
         m[0][0] = s[1][l0];
         m[0][1] = s[1][l1];
         m[1][0] = s[2][l0];
         m[1][1] = s[2][l1];
         m[2][0] = s[0][l0];
         m[2][1] = s[0][l1];
         fmad16(c, href(t, 0), m);
         m[0][0] = s[2][l0];
         m[0][1] = s[2][l1];
         m[1][0] = s[0][l0];
         m[1][1] = s[0][l1];
         m[1][0].neg ^= 1;
         m[1][1].neg ^= 1;
         m[2][0] = href(t, 0);
         m[2][1] = href(t, 1);
         fmad16(c, dp, m);
         break;
      }
      case nir_op_ffloor:
      case nir_op_ffract: {
         /* per lane: fract in f32 from the F16 half (fsubflr under format
          * select), then x - fract as fmad16 */
         struct sgx_ref lane[2];
         for (unsigned q = 0; q < 2; q++) {
            unsigned li = q ? l1 : l0;
            unsigned f = new_vreg(c, 1);
            struct sgx_ins *i = ins_alloc(c, SGX_INS_ALU, SGX_OP_FSUBFLR);
            i->nops = 3;
            i->op[0] = vref(f, 0);
            /* hw (hwt_pfs, F16 format select): fsubflr(0, -inf) = +inf,
             * whereas fsubflr(-inf, -inf) is NaN and fmad16 flushes it to
             * 0.0 (dEQP floor.lowp_vertex.scalar). Keep -floor(x) and
             * negate it with a second free source negation. */
            i->op[1] = ref(SGX_F_C, 48);
            i->op[2] = s[0][li];
            emit(c, i);
            unsigned nf = new_vreg(c, 1);
            struct sgx_ins *j = ins_alloc(c, SGX_INS_ALU, SGX_OP_FSUBFLR);
            j->nops = 3;
            j->op[0] = vref(nf, 0);
            j->op[1] = vref(f, 0);
            j->op[1].neg = 1;
            j->op[2] = ref(SGX_F_C, 48);
            emit(c, j);
            /* -floor(x) is -0 for 0 <= x < 1; fmad16 would keep that sign
             * and dEQP's common.floor.* lowp expects +0. movc.z maps -0 to
             * the hardware +0, leaving infinities and NaNs untouched. */
            unsigned zf = new_vreg(c, 1);
            struct fieldset fz = {1, {{SGX_FLD_COND, SGX_ISA_MOVC_COND_Z}}};
            struct sgx_ref zd[4] = {vref(zf, 0)};
            struct sgx_ref zs[3][4] = {{vref(nf, 0)}, {cref(48)}, {vref(nf, 0)}};
            emit_runs(c, SGX_OP_MOVC_F32, 1, zd, 3, zs, &fz, 0);
            unsigned t = new_vreg16(c, 2);
            struct sgx_ref mm[3][2];
            if (alu->op == nir_op_ffloor) {
               mm[0][0] = mm[0][1] = vref(zf, 0);
               mm[1][0] = ref(SGX_F_K, 0x3c00);
               mm[1][0].h16 = 1;
               mm[1][1] = mm[1][0];
               mm[2][0] = mm[2][1] = ref(SGX_F_K, 0);
               mm[2][0].h16 = 1;
               mm[2][1] = mm[2][0];
            } else {
               mm[0][0] = mm[0][1] = vref(f, 0);
               mm[1][0] = ref(SGX_F_K, 0x3c00);
               mm[1][0].h16 = 1;
               mm[1][1] = mm[1][0];
               mm[2][0] = ref(SGX_F_K, 0);
               mm[2][0].h16 = 1;
               mm[2][1] = mm[2][0];
            }
            if (l1 == l0) {
               /* one lane: fmad16 writes both halves of the destination */
               fmad16(c, dp, mm);
               break;
            }
            fmad16(c, href(t, 0), mm);
            lane[q] = href(t, 0);
         }
         if (l1 == l0)
            break;
         struct sgx_ins *i = ins_alloc(c, SGX_INS_ALU, SGX_OP_PCK_F16_F16);
         i->nops = 3;
         i->op[0] = dp;
         i->op[1] = lane[0];
         i->op[2] = lane[1];
         add(c, i);
         break;
      }
      case nir_op_frcp:
      case nir_op_frsq:
      case nir_op_fsqrt:
      case nir_op_fexp2:
      case nir_op_flog2: {
         /* F16 source and destination: the result lands in the source's half
          * of a temporary (the other half zeroed), then packed */
         unsigned form = alu->op == nir_op_frcp    ? SGX_OP_FRCP
                         : alu->op == nir_op_frsq  ? SGX_OP_FRSQ
                         : alu->op == nir_op_fsqrt ? SGX_OP_FSQRT
                         : alu->op == nir_op_fexp2 ? SGX_OP_FEXP2
                                                   : SGX_OP_FLOG2;
         struct sgx_ref lane[2];
         for (unsigned q = 0; q < 2; q++) {
            unsigned li = q ? l1 : l0;
            struct sgx_ref x = s[0][li];
            if (!x.h16 || x.file == SGX_F_K)
               x = f32_to_h(c, x);
            bool hi = x.file == SGX_F_V ? (x.comp & 1) : (x.n & 1);
            unsigned t = new_vreg16(c, 2);
            struct sgx_ins *i = ins_alloc(c, SGX_INS_ALU, form);
            i->nops = 2;
            i->op[0] = href(t, 0);
            i->op[1] = x;
            fld(i, SGX_FLD_F16D, 1);
            emit(c, i);
            lane[q] = href(t, hi);
            if (nc == 1) {
               /* a scalar: the half it landed in is the value */
               c->vals[alu->def.index].n = t;
               c->vals[alu->def.index].comp = hi;
               break;
            }
         }
         if (nc == 1)
            break;
         struct sgx_ins *i = ins_alloc(c, SGX_INS_ALU, SGX_OP_PCK_F16_F16);
         i->nops = 3;
         i->op[0] = dp;
         i->op[1] = lane[0];
         i->op[2] = lane[1];
         add(c, i);
         break;
      }
      default:
         sgx_fail(c, "unsupported 16-bit ALU op %s",
                  nir_op_infos[alu->op].name);
         return;
      }
   }
}

/* ------------------------------------------------------------------------
 * co-issue: a sum of vector * scalar terms (mat4 * v: columns times v's
 * components, plus a translation) as efos, two result lanes per
 * instruction. Per lane pair (l0, l1) and term t:
 *    efo d, M_t[l0], M_t[l1], s_t   m0 = s0*s2, m1 = s1*s2
 * the first with I0/I1 = m0/m1, the others with a0 = m0 + i0, a1 = i1 + m1
 * into I0/I1; the last one's d = a0 is lane l0, and lane l1 is I1, moved out
 * by the next instruction. All but the last efo are nosched (internal
 * registers don't survive a deschedule), and no instruction reads an internal
 * register the same word writes (checked on hardware). */

struct efo_term {
   nir_alu_instr *alu;
   int m, s; /* the vector source, the scalar (-1: the constant 1) */
};

struct efo_chain {
   unsigned n;
   struct efo_term t[8]; /* innermost first */
};

/* the odd lane's fmads: one per product, an addend on the first, any other
 * addend one more */
static unsigned
efo_odd(const struct efo_chain *ch)
{
   unsigned nmul = 0, nadd = 0;
   for (unsigned k = 0; k < ch->n; k++)
      if (ch->t[k].s >= 0)
         nmul++;
      else
         nadd++;
   return nmul + (nadd > 1 ? nadd - 1 : 0);
}

static nir_alu_instr *
alu_def(nir_src *src)
{
   nir_instr *i = nir_def_instr(src->ssa);
   return i->type == nir_instr_type_alu ? nir_instr_as_alu(i) : NULL;
}

/* a source the same component of in every lane */
static bool
efo_splat(nir_alu_instr *alu, unsigned j)
{
   for (unsigned k = 1; k < alu->def.num_components; k++)
      if (alu->src[j].swizzle[k] != alu->src[j].swizzle[0])
         return false;
   return true;
}

/* the next node of a chain below cur: an f32 fmul / ffma / fadd of the same
 * width that only cur reads */
static nir_alu_instr *
efo_node(nir_alu_instr *cur, unsigned j)
{
   nir_alu_instr *a = alu_def(&cur->src[j].src);
   if (!a || a->def.bit_size != 32 ||
       a->def.num_components != cur->def.num_components ||
       !list_is_singular(&a->def.uses))
      return NULL;
   for (unsigned k = 0; k < cur->def.num_components; k++)
      if (cur->src[j].swizzle[k] != k)
         return NULL;
   if (a->op != nir_op_fmul && a->op != nir_op_ffma && a->op != nir_op_fmad &&
       a->op != nir_op_fadd)
      return NULL;
   return a;
}

/* a vector operand that sits in a bank already (a uniform at a constant
 * offset, an attribute, a varying): the efos read every term once per lane
 * pair, so a computed one would stay live in temporaries over all of them */
static bool
efo_banked(nir_alu_instr *alu, unsigned j)
{
   nir_instr *i = nir_def_instr(alu->src[j].src.ssa);
   if (i->type != nir_instr_type_intrinsic)
      return false;
   nir_intrinsic_instr *in = nir_instr_as_intrinsic(i);
   switch (in->intrinsic) {
   case nir_intrinsic_load_uniform:
      return nir_src_is_const(*nir_get_io_offset_src(in));
   case nir_intrinsic_load_input:
   case nir_intrinsic_load_interpolated_input:
      return true;
   default:
      return false;
   }
}

static bool
efo_match(nir_alu_instr *root, struct efo_chain *ch)
{
   struct efo_term rev[8];
   unsigned n = 0;
   nir_alu_instr *cur = root;
   while (cur && n < 8) {
      nir_alu_instr *next = NULL;
      if (cur->op == nir_op_fmul || cur->op == nir_op_ffma ||
          cur->op == nir_op_fmad) {
         int sp = efo_splat(cur, 1) ? 1 : efo_splat(cur, 0) ? 0 : -1;
         if (sp < 0)
            return false;
         rev[n++] = (struct efo_term){cur, 1 - sp, sp};
         if (cur->op != nir_op_fmul) {
            next = efo_node(cur, 2);
            if (!next) {
               if (n >= 8)
                  return false;
               rev[n++] = (struct efo_term){cur, 2, -1}; /* + src2 */
            }
         }
      } else if (cur->op == nir_op_fadd) {
         nir_alu_instr *a = efo_node(cur, 0), *b = efo_node(cur, 1);
         if (a && (a->op == nir_op_fmul || a->op == nir_op_ffma ||
                   a->op == nir_op_fmad)) {
            rev[n++] = (struct efo_term){cur, 1, -1};
            next = a;
         } else if (b && (b->op == nir_op_fmul || b->op == nir_op_ffma ||
                          b->op == nir_op_fmad)) {
            rev[n++] = (struct efo_term){cur, 0, -1};
            next = b;
         } else {
            return false;
         }
      } else {
         return false;
      }
      cur = next;
   }
   if (cur || n < 2)
      return false;
   for (unsigned k = 0; k < n; k++)
      if (!efo_banked(rev[k].alu, rev[k].m))
         return false;
   ch->n = n;
   for (unsigned k = 0; k < n; k++)
      ch->t[k] = rev[n - 1 - k];
   return true;
}

static void
find_efo(struct sgx_ctx *c, nir_function_impl *impl)
{
   nir_foreach_block (b, impl) {
      nir_foreach_instr_reverse (instr, b) {
         if (instr->type != nir_instr_type_alu ||
             _mesa_set_search(c->skip, instr))
            continue;
         nir_alu_instr *root = nir_instr_as_alu(instr);
         if (root->def.bit_size != 32 || root->def.num_components < 2 ||
             (root->op != nir_op_ffma && root->op != nir_op_fmad &&
              root->op != nir_op_fadd))
            continue;
         nir_legacy_alu_dest ld = nir_legacy_chase_alu_dest(&root->def);
         if (!ld.dest.is_ssa || ld.fsat)
            continue;
         struct efo_chain *ch = rzalloc(c, struct efo_chain);
         if (!efo_match(root, ch))
            continue;
         /* only where it saves slots: the fmads it replaces repeat nc times
          * each, the efos take n + 1 per lane pair */
         unsigned nc = root->def.num_components, odd = efo_odd(ch);
         if ((nc / 2) * (ch->n + 1) + (nc & 1) * odd >= odd * nc)
            continue;
         for (unsigned k = 0; k < ch->n; k++)
            if (ch->t[k].alu != root)
               _mesa_set_add(c->skip, &ch->t[k].alu->instr);
         _mesa_hash_table_insert(c->efo, root, ch);
      }
   }
}

/* a term's operand for lane l (its scalar is lane-independent) */
static struct sgx_ref
efo_opd(struct sgx_ctx *c, const struct efo_term *t, bool scalar, unsigned l)
{
   if (scalar && t->s < 0)
      return ref(SGX_F_K, 0x3f800000);
   return const_f32(alu_src(c, t->alu, scalar ? t->s : t->m, scalar ? 0 : l));
}

static bool
emit_efo(struct sgx_ctx *c, nir_alu_instr *root, const struct efo_chain *ch)
{
   unsigned nc = root->def.num_components;
   /* every operand plain f32 (efo's F16 enable is off) */
   for (unsigned k = 0; k < ch->n; k++) {
      for (unsigned l = 0; l < nc; l++) {
         struct sgx_ref a = efo_opd(c, &ch->t[k], false, l),
                        b = efo_opd(c, &ch->t[k], true, l);
         if (a.h16 || b.h16 || a.abs || b.abs || a.neg || b.neg ||
             a.file == SGX_F_K)
            return false;
      }
   }
   unsigned odd = efo_odd(ch), w = new_vreg(c, nc);
   for (unsigned l0 = 0; l0 + 1 < nc; l0 += 2) {
      unsigned l1 = l0 + 1;
      for (unsigned k = 0; k < ch->n; k++) {
         struct sgx_ins *i = ins_alloc(c, SGX_INS_ALU, SGX_OP_EFO);
         i->nops = 4;
         i->op[0] = vref(w, l0);
         i->op[1] = efo_opd(c, &ch->t[k], false, l0);
         i->op[2] = efo_opd(c, &ch->t[k], false, l1);
         i->op[3] = efo_opd(c, &ch->t[k], true, 0);
         fld(i, SGX_FLD_EFO_D, 2);         /* d = a0 */
         fld(i, SGX_FLD_EFO_M, 0);         /* m0 = s0*s2, m1 = s1*s2 */
         fld(i, SGX_FLD_EFO_I, k ? 0 : 2); /* I0/I1 = a0/a1, first m0/m1 */
         fld(i, SGX_FLD_EFO_A, k ? 2 : 3); /* a0 = m0 + i0, a1 = i1 + m1 */
         fld(i, SGX_FLD_WI0, 1);
         fld(i, SGX_FLD_WI1, 1);
         if (k + 1 < ch->n)
            fld(i, SGX_FLD_NOSCHED, 1);
         emit(c, i);
      }
      struct sgx_ins *m = ins_alloc(c, SGX_INS_ALU, SGX_OP_MOV);
      m->nops = 2;
      m->op[0] = vref(w, l1);
      m->op[1] = ref(SGX_F_I, 1);
      emit(c, m);
   }
   if (nc & 1) {
      /* the odd lane: fmads summed in a temporary, the first on an addend */
      unsigned l = nc - 1, t = new_vreg(c, 1), left = odd;
      int first_add = -1;
      for (unsigned k = 0; k < ch->n && first_add < 0; k++)
         if (ch->t[k].s < 0)
            first_add = k;
      struct sgx_ref acc = first_add >= 0
                              ? efo_opd(c, &ch->t[first_add], false, l)
                              : ref(SGX_F_K, 0);
      for (unsigned k = 0; k < ch->n; k++) {
         if ((int)k == first_add)
            continue;
         bool mul = ch->t[k].s >= 0;
         struct sgx_ref d[4] = {--left ? vref(t, 0) : vref(w, l)},
                        s3[3][4] = {{mul ? efo_opd(c, &ch->t[k], true, 0)
                                         : efo_opd(c, &ch->t[k], false, l)},
                                    {mul ? efo_opd(c, &ch->t[k], false, l)
                                         : ref(SGX_F_K, 0x3f800000)},
                                    {acc}};
         emit_runs(c, SGX_OP_FMAD, 1, d, 3, s3, &NOF, 0);
         acc = vref(t, 0);
      }
   }
   c->vals[root->def.index].kind = VAL_V;
   c->vals[root->def.index].n = w;
   c->vals[root->def.index].comp = 0;
   return true;
}

/* every reader takes d negated at no cost: a float add, multiply or fma
 * (source modifiers), or an fneg (the negations cancel) */
static bool
negated_ok(nir_def *d)
{
   nir_foreach_use_including_if (use, d) {
      if (nir_src_is_if(use))
         return false;
      nir_instr *u = nir_src_use_instr(use);
      if (u->type != nir_instr_type_alu)
         return false;
      switch (nir_instr_as_alu(u)->op) {
      case nir_op_fadd:
      case nir_op_fmul:
      case nir_op_ffma:
      case nir_op_fmad:
      case nir_op_fneg:
         break;
      default:
         return false;
      }
   }
   return true;
}

/* ------------------------------------------------------------------------
 * 32-bit integers (native_integers): booleans are 0 / ~0 */

/* a constant for a bitwise op's src2: a 16-bit immediate rotated left, or
 * the same of its inverse with inv (the vendor assembler's compression) */
static bool
bw_imm(uint32_t v, uint32_t *n, unsigned *rot, bool *inv)
{
   for (unsigned i = 0; i < 2; i++) {
      uint32_t x = i ? ~v : v;
      for (unsigned r = 0; r < 32; r++) {
         uint32_t m = r ? (x >> r) | (x << (32 - r)) : x;
         if (m < 0x10000) {
            *n = m;
            *rot = r;
            *inv = i;
            return true;
         }
      }
   }
   return false;
}

/* d = form(a, b) for one component; a constant b of a bitwise op is an
 * immediate where it compresses */
static void
emit_bw(struct sgx_ctx *c, unsigned form, struct sgx_ref d, struct sgx_ref a,
        struct sgx_ref b, bool inv)
{
   struct fieldset fs = {0};
   uint32_t n;
   unsigned rot;
   bool binv;
   if (b.file == SGX_F_K && !b.neg && !b.abs && bw_imm(b.n, &n, &rot, &binv)) {
      b = ref(SGX_F_IMM, n);
      if (rot)
         fs_add(&fs, SGX_FLD_ROT, rot);
      inv ^= binv;
   }
   if (inv)
      fs_add(&fs, SGX_FLD_INV, 1);
   struct sgx_ref dd[4] = {d}, ss[2][4] = {{a}, {b}};
   emit_runs(c, form, 1, dd, 2, ss, &fs, 0);
}

static bool
is_const(const struct sgx_ref *r)
{
   return r->file == SGX_F_K && !r->neg && !r->abs;
}

/* ima32 d, a, b, e: d = a * b + e (low 32 bits); src0 must be a register */
static void
emit_ima32(struct sgx_ctx *c, struct sgx_ref d, struct sgx_ref a,
           struct sgx_ref b, struct sgx_ref e, unsigned hi)
{
   if (is_const(&a) && !is_const(&b)) {
      struct sgx_ref t = a;
      a = b;
      b = t;
   }
   /* small constants: unsigned 7-bit immediates */
   if (is_const(&b) && b.n < 0x80)
      b = ref(SGX_F_IMM, b.n);
   if (is_const(&e) && e.n < 0x80)
      e = ref(SGX_F_IMM, e.n);
   struct fieldset fs = {0};
   if (hi) {
      fs_add(&fs, SGX_FLD_HI, hi);
      fs_add(&fs, SGX_FLD_NOSCHED, 1);
   }
   struct sgx_ref dd[4] = {d}, ss[3][4] = {{a}, {b}, {e}};
   emit_runs(c, SGX_OP_IMA32, 1, dd, 3, ss, &fs, 0);
}

/* a - b (b a register, or a constant negated at compile time) */
static void
emit_isub(struct sgx_ctx *c, struct sgx_ref d, struct sgx_ref a,
          struct sgx_ref b)
{
   if (is_const(&a) && a.n == 0) {
      /* -b: b * ~0, the low word whatever the signedness */
      emit_ima32(c, d, b, cref(56), ref(SGX_F_K, 0), 0);
      return;
   }
   if (is_const(&b)) {
      struct sgx_ref e = ref(SGX_F_K, -b.n);
      if (b.n < 0x80) {
         e = ref(SGX_F_IMM, b.n);
         e.neg = 1;
      }
      emit_ima32(c, d, a, ref(SGX_F_K, 1), e, 0);
      return;
   }
   if (b.file != SGX_F_V && b.file != SGX_F_R && b.file != SGX_F_PA &&
       b.file != SGX_F_U && b.file != SGX_F_SA) {
      struct sgx_ref t = vref(new_vreg(c, 1), 0);
      struct sgx_ref dd[4] = {t}, ss[1][4] = {{b}};
      emit_runs(c, SGX_OP_MOV, 1, dd, 1, ss, &NOF, 0);
      b = t;
   }
   b.neg = 1;
   emit_ima32(c, d, a, ref(SGX_F_K, 1), b, 0);
}

/* a value whose sign bit is a < b, as two operands of an or (the result is
 * the or of *x and *y): signs that differ decide by a's (b's unsigned),
 * equal ones by a - b, so nothing overflows */
static void
lt_parts(struct sgx_ctx *c, struct sgx_ref a, struct sgx_ref b, bool sgn,
         struct sgx_ref *x, struct sgx_ref *y)
{
   struct sgx_ref ab = vref(new_vreg(c, 1), 0), df = vref(new_vreg(c, 1), 0);
   *x = vref(new_vreg(c, 1), 0);
   *y = vref(new_vreg(c, 1), 0);
   emit_bw(c, SGX_OP_XOR, ab, a, b, false);
   emit_isub(c, df, a, b);
   emit_bw(c, SGX_OP_AND, *x, df, ab, true);
   emit_bw(c, SGX_OP_AND, *y, ab, sgn ? a : b, false);
}

/* testmask.<alu>.<cond>.dword d, a, b: ~0 where the test passes, else 0 */
static void
emit_mask(struct sgx_ctx *c, struct sgx_ref d, struct sgx_ref a,
          struct sgx_ref b, int alu, int cond)
{
   struct fieldset tf = {
      3, {{SGX_FLD_ALU, alu}, {SGX_FLD_COND, cond}, {SGX_FLD_TYPE, 2}}};
   struct sgx_ref dd[4] = {d}, ss[2][4] = {{a}, {b}};
   emit_runs(c, SGX_OP_TESTMASK, 1, dd, 2, ss, &tf, 0);
}

/* an integer comparison as a mask */
static void
emit_icmp(struct sgx_ctx *c, nir_op op, struct sgx_ref d, struct sgx_ref a,
          struct sgx_ref b)
{
   bool sgn = op == nir_op_ilt32 || op == nir_op_ige32;
   bool lt = op == nir_op_ilt32 || op == nir_op_ult32;
   if (op == nir_op_ieq32 || op == nir_op_ine32) {
      if (is_const(&a)) {
         struct sgx_ref t = a;
         a = b;
         b = t;
      }
      emit_mask(c, d, a, b, SGX_ISA_TEST_ALU_XOR,
                op == nir_op_ieq32 ? SGX_ISA_TEST_COND_EQ
                                   : SGX_ISA_TEST_COND_NE);
      return;
   }
   if (sgn && is_const(&b) && b.n == 0) {
      /* a < 0, a >= 0: a's sign */
      emit_mask(c, d, a, ref(SGX_F_IMM, 0), SGX_ISA_TEST_ALU_OR,
                lt ? SGX_ISA_TEST_COND_NEG : SGX_ISA_TEST_COND_POS);
      return;
   }
   if (sgn && is_const(&a) && a.n == 0) {
      /* 0 < b, 0 >= b */
      emit_mask(c, d, b, ref(SGX_F_IMM, 0), SGX_ISA_TEST_ALU_OR,
                lt ? SGX_ISA_TEST_COND_GT : SGX_ISA_TEST_COND_LE);
      return;
   }
   struct sgx_ref x, y;
   lt_parts(c, a, b, sgn, &x, &y);
   emit_mask(c, d, x, y, SGX_ISA_TEST_ALU_OR,
             lt ? SGX_ISA_TEST_COND_NEG : SGX_ISA_TEST_COND_POS);
}

/* d = s0 < 0 ? s1 : s2 (whole-word, signed) or s0 != 0 ? s1 : s2 */
static void
emit_movc(struct sgx_ctx *c, unsigned form, int cond, struct sgx_ref d,
          struct sgx_ref s0, struct sgx_ref s1, struct sgx_ref s2)
{
   struct fieldset fs = {1, {{SGX_FLD_COND, cond}}};
   struct sgx_ref dd[4] = {d}, ss[3][4] = {{s0}, {s1}, {s2}};
   emit_runs(c, form, 1, dd, 3, ss, &fs, 0);
}

/* pck.<form> d, a, b with fields */
static void
emit_pck(struct sgx_ctx *c, unsigned form, struct sgx_ref d, struct sgx_ref a,
         struct sgx_ref b, const struct fieldset *fs)
{
   struct sgx_ref dd[4] = {d}, ss[2][4] = {{a}, {b}};
   emit_runs(c, form, 1, dd, 2, ss, fs, 0);
}

static void
emit_fmad(struct sgx_ctx *c, struct sgx_ref d, struct sgx_ref a,
          struct sgx_ref b, struct sgx_ref e)
{
   struct sgx_ref dd[4] = {d}, ss[3][4] = {{a}, {b}, {e}};
   emit_runs(c, SGX_OP_FMAD, 1, dd, 3, ss, &NOF, 0);
}

/* a 32-bit value's 16-bit half for a pck source: .l2 of a register, a
 * constant's own top bits (a constant is placed by value, not by lane) */
static struct sgx_ref
half16(struct sgx_ref x, bool hi)
{
   if (x.file == SGX_F_K)
      return ref(SGX_F_K, hi ? x.n >> 16 : x.n & 0xffff);
   if (hi)
      x.lane = 2;
   return x;
}

/* float(i): the high half (signed or not) * 65536 + the low half, each
 * converted exactly, so the one rounding is the fmad's */
static void
emit_i2f(struct sgx_ctx *c, struct sgx_ref d, struct sgx_ref a, bool sgn)
{
   struct sgx_ref h = vref(new_vreg(c, 1), 0), l = vref(new_vreg(c, 1), 0);
   emit_pck(c, sgn ? SGX_OP_PCK_F32_S16 : SGX_OP_PCK_F32_U16, h,
            half16(a, true), ref(SGX_F_IMM, 0), &NOF);
   emit_pck(c, SGX_OP_PCK_F32_U16, l, half16(a, false), ref(SGX_F_IMM, 0),
            &NOF);
   emit_fmad(c, d, h, ref(SGX_F_K, 0x47800000), l);
}

/* A lowp/mediump whole number travels in one exact F32 dword: only its low
 * 16 bits are meaningful, even when the ALU computed a wider product. */
static void
emit_i2f_narrow(struct sgx_ctx *c, struct sgx_ref d, struct sgx_ref a, bool sgn)
{
   emit_pck(c, sgn ? SGX_OP_PCK_F32_S16 : SGX_OP_PCK_F32_U16, d,
            half16(a, false), ref(SGX_F_IMM, 0), &NOF);
}

/* uint(x) of |trunc(x)|, x = trunc'd value t: the high half floor(|t| /
 * 65536) and the low half |t| - 65536 * high, both exact, packed as u16 */
static void
emit_f2u_abs(struct sgx_ctx *c, struct sgx_ref d, struct sgx_ref t)
{
   struct sgx_ref h = vref(new_vreg(c, 1), 0), hf = vref(new_vreg(c, 1), 0),
                  lo = vref(new_vreg(c, 1), 0), at = t;
   at.abs = 1;
   at.neg = 0;
   /* |t| * 2^-16 */
   emit_fmad(c, h, at, cref(39), ref(SGX_F_K, 0x80000000));
   /* floor: pck.f32.f32 [rint rnd=1] */
   struct fieldset fl = {2, {{SGX_FLD_SCALE, 1}, {SGX_FLD_RND, 1}}};
   emit_pck(c, SGX_OP_PCK_F32_F32, hf, h, ref(SGX_F_IMM, 0), &fl);
   emit_fmad(c, lo, hf, ref(SGX_F_K, 0xc7800000), at);
   emit_pck(c, SGX_OP_PCK_U16_F32, d, lo, hf, &NOF);
}

static void
emit_f2i(struct sgx_ctx *c, struct sgx_ref d, struct sgx_ref x, bool sgn)
{
   struct sgx_ref t = vref(new_vreg(c, 1), 0);
   /* trunc: pck.f32.f32 [rint rnd=3] */
   struct fieldset tr = {2, {{SGX_FLD_SCALE, 1}, {SGX_FLD_RND, 3}}};
   if (x.neg || x.abs) {
      struct sgx_ref m = vref(new_vreg(c, 1), 0);
      struct sgx_ref dd[4] = {m}, ss[2][4] = {{x}, {cref(48)}};
      emit_runs(c, SGX_OP_FSUBFLR, 1, dd, 2, ss, &NOF, 0);
      x = m;
   }
   emit_pck(c, SGX_OP_PCK_F32_F32, t, x, ref(SGX_F_IMM, 0), &tr);
   if (!sgn) {
      emit_f2u_abs(c, d, t);
      return;
   }
   struct sgx_ref u = vref(new_vreg(c, 1), 0), n = vref(new_vreg(c, 1), 0);
   emit_f2u_abs(c, u, t);
   emit_isub(c, n, ref(SGX_F_K, 0), u);
   emit_movc(c, SGX_OP_MOVC_F32, SGX_ISA_MOVC_COND_LTZ, d, t, n, u);
}

static bool
int_op(nir_op op)
{
   switch (op) {
   case nir_op_iadd:
   case nir_op_isub:
   case nir_op_ineg:
   case nir_op_imul:
   case nir_op_umul_high:
   case nir_op_imul_high:
   case nir_op_iabs:
   case nir_op_isign:
   case nir_op_imin:
   case nir_op_imax:
   case nir_op_umin:
   case nir_op_umax:
   case nir_op_iand:
   case nir_op_ior:
   case nir_op_ixor:
   case nir_op_inot:
   case nir_op_ishl:
   case nir_op_ishr:
   case nir_op_ushr:
   case nir_op_ieq32:
   case nir_op_ine32:
   case nir_op_ilt32:
   case nir_op_ige32:
   case nir_op_ult32:
   case nir_op_uge32:
   case nir_op_flt32:
   case nir_op_fge32:
   case nir_op_feq32:
   case nir_op_fneu32:
   case nir_op_b32csel:
   case nir_op_b2f32:
   case nir_op_b2i32:
   case nir_op_i2f32:
   case nir_op_u2f32:
   case nir_op_f2i32:
   case nir_op_f2u32:
      return true;
   default:
      return false;
   }
}

/* one component of an integer ALU op */
static void
emit_int_comp(struct sgx_ctx *c, nir_op op, struct sgx_ref d,
              struct sgx_ref *s)
{
   struct sgx_ref a = s[0], b = s[1];
   switch (op) {
   case nir_op_iadd:
      emit_ima32(c, d, a, ref(SGX_F_K, 1), b, 0);
      break;
   case nir_op_isub:
      emit_isub(c, d, a, b);
      break;
   case nir_op_ineg:
      emit_isub(c, d, ref(SGX_F_K, 0), a);
      break;
   case nir_op_imul:
      emit_ima32(c, d, a, b, ref(SGX_F_K, 0), 0);
      break;
   case nir_op_umul_high:
   case nir_op_imul_high: {
      /* the high word goes to i1, read by the next instruction */
      struct sgx_ref lo = vref(new_vreg(c, 1), 0);
      if (is_const(&a) && !is_const(&b)) {
         struct sgx_ref t = a;
         a = b;
         b = t;
      }
      struct fieldset fs = {2, {{SGX_FLD_HI, 5}, {SGX_FLD_NOSCHED, 1}}};
      if (op == nir_op_imul_high)
         fs_add(&fs, SGX_FLD_SGN, 1);
      struct sgx_ref dd[4] = {lo}, ss[3][4] = {{a}, {b}, {ref(SGX_F_IMM, 0)}};
      emit_runs(c, SGX_OP_IMA32, 1, dd, 3, ss, &fs, 0);
      struct sgx_ref d2[4] = {d}, s2[1][4] = {{ref(SGX_F_I, 1)}};
      emit_runs(c, SGX_OP_MOV, 1, d2, 1, s2, &NOF, 0);
      break;
   }
   case nir_op_iabs: {
      struct sgx_ref n = vref(new_vreg(c, 1), 0);
      emit_isub(c, n, ref(SGX_F_K, 0), a);
      emit_movc(c, SGX_OP_MOVC_I32, SGX_ISA_MOVC_COND_LTZ, d, a, n, a);
      break;
   }
   case nir_op_isign: {
      struct sgx_ref t = vref(new_vreg(c, 1), 0);
      emit_movc(c, SGX_OP_MOVC_I32, SGX_ISA_MOVC_COND_Z, t, a, cref(48),
                ref(SGX_F_K, 1));
      emit_movc(c, SGX_OP_MOVC_I32, SGX_ISA_MOVC_COND_LTZ, d, a, cref(56), t);
      break;
   }
   case nir_op_imin:
   case nir_op_imax:
   case nir_op_umin:
   case nir_op_umax: {
      struct sgx_ref x, y, r = vref(new_vreg(c, 1), 0);
      bool sgn = op == nir_op_imin || op == nir_op_imax;
      bool mn = op == nir_op_imin || op == nir_op_umin;
      if (is_const(&a)) {
         struct sgx_ref t = a;
         a = b;
         b = t;
      }
      if (sgn && is_const(&b) && b.n == 0) {
         /* min(a, 0), max(a, 0): a's sign */
         emit_movc(c, SGX_OP_MOVC_I32, SGX_ISA_MOVC_COND_LTZ, d, a,
                   mn ? a : cref(48), mn ? cref(48) : a);
         break;
      }
      if (op == nir_op_umax && is_const(&b) && b.n == 1) {
         emit_movc(c, SGX_OP_MOVC_I32, SGX_ISA_MOVC_COND_Z, d, a, b, a);
         break;
      }
      lt_parts(c, a, b, sgn, &x, &y);
      emit_bw(c, SGX_OP_OR, r, x, y, false);
      emit_movc(c, SGX_OP_MOVC_I32, SGX_ISA_MOVC_COND_LTZ, d, r, mn ? a : b,
                mn ? b : a);
      break;
   }
   case nir_op_iand:
   case nir_op_ior:
   case nir_op_ixor: {
      unsigned form = op == nir_op_iand  ? SGX_OP_AND
                      : op == nir_op_ior ? SGX_OP_OR
                                         : SGX_OP_XOR;
      if (is_const(&a) && !is_const(&b)) {
         struct sgx_ref t = a;
         a = b;
         b = t;
      }
      emit_bw(c, form, d, a, b, false);
      break;
   }
   case nir_op_inot:
      emit_bw(c, SGX_OP_XOR, d, a, ref(SGX_F_K, 0xffffffff), false);
      break;
   case nir_op_ishl:
   case nir_op_ishr:
   case nir_op_ushr: {
      unsigned form = op == nir_op_ishl   ? SGX_OP_SHL
                      : op == nir_op_ishr ? SGX_OP_ASR
                                          : SGX_OP_SHR;
      if (is_const(&b)) {
         b = ref(SGX_F_K, b.n & 31);
      } else {
         /* NIR's count is mod 32, the hardware's is not (33 gives 0) */
         struct sgx_ref m = vref(new_vreg(c, 1), 0);
         emit_bw(c, SGX_OP_AND, m, b, ref(SGX_F_K, 31), false);
         b = m;
      }
      emit_bw(c, form, d, a, b, false);
      break;
   }
   case nir_op_ieq32:
   case nir_op_ine32:
   case nir_op_ilt32:
   case nir_op_ige32:
   case nir_op_ult32:
   case nir_op_uge32:
      emit_icmp(c, op, d, a, b);
      break;
   case nir_op_flt32:
   case nir_op_fge32:
   case nir_op_feq32:
   case nir_op_fneu32:
      emit_mask(c, d, a, b, SGX_ISA_TEST_ALU_FSUB,
                op == nir_op_flt32   ? SGX_ISA_TEST_COND_LT
                : op == nir_op_fge32 ? SGX_ISA_TEST_COND_GE
                : op == nir_op_feq32 ? SGX_ISA_TEST_COND_EQ
                                     : SGX_ISA_TEST_COND_NE);
      break;
   case nir_op_b32csel:
      emit_movc(c, SGX_OP_MOVC_I32, SGX_ISA_MOVC_COND_NZ, d, cond_f32(c, a),
                b, s[2]);
      break;
   case nir_op_b2f32:
      emit_bw(c, SGX_OP_AND, d, a, ref(SGX_F_K, 0x3f800000), false);
      break;
   case nir_op_b2i32:
      emit_bw(c, SGX_OP_AND, d, a, ref(SGX_F_K, 1), false);
      break;
   case nir_op_i2f32:
   case nir_op_u2f32:
      emit_i2f(c, d, a, op == nir_op_i2f32);
      break;
   case nir_op_f2i32:
   case nir_op_f2u32:
      emit_f2i(c, d, a, op == nir_op_f2i32);
      break;
   default:
      UNREACHABLE("not an integer op");
   }
}

static void
emit_alu(struct sgx_ctx *c, nir_alu_instr *alu)
{
   struct hash_entry *he = _mesa_hash_table_search(c->efo, alu);
   if (he) {
      if (emit_efo(c, alu, he->data))
         return;
      /* not as efos after all: the chain's skipped nodes, innermost first */
      const struct efo_chain *ch = he->data;
      for (unsigned k = 0; k < ch->n; k++)
         if (ch->t[k].alu != alu &&
             (k == 0 || ch->t[k].alu != ch->t[k - 1].alu))
            emit_alu(c, ch->t[k].alu);
   }
   if ((alu->op == nir_op_fneg || alu->op == nir_op_fabs) &&
       nir_legacy_float_mod_folds(alu))
      return;
   /* (the F16 path doesn't take a folded fsat on its destination) */
   if (alu->op == nir_op_fsat && alu->def.bit_size == 32 && !c->def_dest &&
       nir_legacy_fsat_folds(alu))
      return;

   if (alu->def.bit_size == 16) {
      emit_alu16(c, alu);
      return;
   }
   if (alu->op == nir_op_fneg && !c->def_dest) {
      /* the negation of a value readers already take negated (the floor
       * below): the value itself, no instruction */
      nir_legacy_alu_dest nd = nir_legacy_chase_alu_dest(&alu->def);
      struct sgx_ref r[4];
      bool cancel = nd.dest.is_ssa && !nd.fsat;
      for (unsigned k = 0; cancel && k < alu->def.num_components; k++) {
         r[k] = alu_src(c, alu, 0, k);
         cancel &= r[k].neg && !r[k].abs && r[k].file == SGX_F_V;
         r[k].neg = 0;
      }
      if (cancel) {
         set_refs(c, &alu->def, r, alu->def.num_components);
         return;
      }
   }
   if (alu->op == nir_op_f2f32) {
      /* a 32-bit view of F16 halves: the users read them as F16 operands */
      struct sgx_ref r[4];
      for (unsigned k = 0; k < alu->def.num_components; k++)
         r[k] = alu_src(c, alu, 0, k);
      nir_legacy_alu_dest fd = nir_legacy_chase_alu_dest(&alu->def);
      if (!fd.dest.is_ssa && !c->def_dest) {
         /* stored to a 32-bit register (the color, dEQP random
          * trigonometric.72): widen into it, x.f16 - floor(0) */
         unsigned vreg, base;
         def_dest(c, &alu->def, &fd.dest, &vreg, &base);
         struct sgx_ref d[4], ss[2][4];
         for (unsigned k = 0; k < 4; k++) {
            d[k] = vref(vreg, base + k);
            ss[0][k] =
               (fd.write_mask >> k & 1) ? const_f32(r[k]) : ref(SGX_F_C, 48);
            ss[1][k] = ref(SGX_F_C, 48);
         }
         emit_runs(c, SGX_OP_FSUBFLR, fd.write_mask, d, 2, ss, &NOF, 0);
         return;
      }
      set_refs(c, &alu->def, r, alu->def.num_components);
      return;
   }
   nir_legacy_alu_dest ld = nir_legacy_chase_alu_dest(&alu->def);
   if (c->def_dest) {
      /* (an F16 op through f32: its own def, not a chased register or fsat) */
      ld.dest.is_ssa = true;
      ld.dest.ssa = &alu->def;
      ld.write_mask = nir_component_mask(alu->def.num_components);
      ld.fsat = false;
   }
   unsigned vreg, base;
   unsigned nc = alu->def.num_components;
   unsigned wmask = ld.dest.is_ssa ? nir_component_mask(nc) : ld.write_mask;
   unsigned nin = nir_op_infos[alu->op].num_inputs;

   if (alu->op == nir_op_mov && ld.dest.is_ssa && !ld.fsat) {
      /* a swizzle of an SSA value (nir_lower_vec_to_regs' vec4(x)): an
       * alias of its components, not a register copy */
      struct sgx_ref r[4];
      for (unsigned k = 0; k < nc; k++)
         r[k] = alu_src(c, alu, 0, k);
      set_refs(c, &alu->def, r, nc);
      return;
   }
   if (alu->op == nir_op_mov && ld.dest.is_ssa && !ld.fsat) {
      /* a swizzle of F16 halves (a mediump varying's v.yx as a coordinate) is
       * the same 32-bit view */
      struct sgx_ref r[4];
      bool halves = true;
      for (unsigned k = 0; k < nc; k++) {
         r[k] = alu_src(c, alu, 0, k);
         halves &= r[k].h16;
      }
      if (halves) {
         set_refs(c, &alu->def, r, nc);
         return;
      }
   }

   /* dot products: one fdp over all components, result in the last iteration's
    * destination: give it a vreg as wide as the inputs */
   if (alu->op == nir_op_fdot2 || alu->op == nir_op_fdot3 ||
       alu->op == nir_op_fdot4) {
      unsigned n = alu->op == nir_op_fdot2   ? 2
                   : alu->op == nir_op_fdot3 ? 3
                                             : 4;
      unsigned w = new_vreg(c, n);
      struct sgx_ref s[2][4], d[4];
      for (unsigned k = 0; k < n; k++) {
         d[k] = vref(w, k);
         s[0][k] = const_f32(alu_src(c, alu, 0, k));
         s[1][k] = const_f32(alu_src(c, alu, 1, k));
      }
      /* both sources must be one run: copy any that isn't */
      for (unsigned j = 0; j < 2; j++) {
         bool st = true, hd = true;
         for (unsigned k = 1; k < n; k++) {
            st &= ref_next(&s[j][k - 1], &s[j][k]);
            hd &= ref_same(&s[j][k - 1], &s[j][k]);
         }
         /* constants: a run of literals in SA */
         bool kk = c->opts->driver_consts && !st && !hd &&
                   !sgx_debug(c, SGX_DBG_NO_LIT32);
         uint32_t kw[4];
         for (unsigned k = 0; k < n && kk; k++) {
            kk = s[j][k].file == SGX_F_K && !s[j][k].h16;
            kw[k] = s[j][k].n;
            if (s[j][k].abs)
               kw[k] &= 0x7fffffff;
            if (s[j][k].neg)
               kw[k] ^= 0x80000000u;
         }
         int ln = kk ? lit_run(c, kw, n) : -1;
         if (ln >= 0) {
            for (unsigned k = 0; k < n; k++)
               s[j][k] = ref(SGX_F_LIT, ln + k);
            continue;
         }
         if (!st && !hd) {
            unsigned t = new_vreg(c, n);
            struct sgx_ref td[4], ts[1][4];
            for (unsigned k = 0; k < n; k++) {
               td[k] = vref(t, k);
               ts[0][k] = s[j][k];
               ts[0][k].neg = ts[0][k].abs = 0;
            }
            /* keep the modifiers (all components alike in NIR) on the fdp */
            bool ng = s[j][0].neg, ab = s[j][0].abs;
            emit_runs(c, SGX_OP_MOV, nir_component_mask(n), td, 1, ts, &NOF, 0);
            for (unsigned k = 0; k < n; k++) {
               s[j][k] = vref(t, k);
               s[j][k].neg = ng;
               s[j][k].abs = ab;
            }
         }
      }
      emit_runs(c, SGX_OP_FDP, nir_component_mask(n), d, 2, s, &NOF, 0);
      /* fdp writes only the last iteration's destination (checked on
       * hardware): its
       * operand names that register alone, the encoder takes rpt - 1 off,
       * and nothing holds the ones below it */
      unsigned w1 = new_vreg(c, 1);
      struct sgx_ins *dp = list_last_entry(&c->ins, struct sgx_ins, link);
      assert(dp->form == SGX_OP_FDP);
      dp->op[0] = vref(w1, 0);
      dp->op[0].step = 0;
      /* the result (clamped to [0, 1] when NIR folded an fsat into it),
       * moved where NIR wants it */
      struct sgx_ref res = vref(w1, 0);
      if (ld.fsat) {
         unsigned t = new_vreg(c, 1);
         struct sgx_ref td[4] = {vref(t, 0)},
                        ts[3][4] = {{res},
                                    {ref(SGX_F_K, 0)},
                                    {ref(SGX_F_K, 0x3f800000)}};
         emit_clamp(c, 1, td, ts);
         res = vref(t, 0);
      }
      if (ld.dest.is_ssa) {
         /* (the chased def: the fsat's, when one was folded) */
         struct sgx_val *v = &c->vals[ld.dest.ssa->index];
         v->kind = VAL_V;
         v->n = res.n;
         v->comp = res.comp;
         if (nc > 1)
            sgx_fail(c, "vector dot product result");
      } else {
         def_dest(c, &alu->def, &ld.dest, &vreg, &base);
         struct sgx_ref dd[4], ss[1][4];
         for (unsigned k = 0; k < 4; k++) {
            dd[k] = vref(vreg, base + k);
            ss[0][k] = res;
         }
         for (unsigned k = 0; k < 4; k++)
            if (wmask & (1u << k))
               emit_runs(c, SGX_OP_MOV, 1u << k, dd, 1, ss, &NOF, 0);
      }
      return;
   }

   if ((alu->op == nir_op_fmax || alu->op == nir_op_fmul) && ld.dest.is_ssa &&
       !ld.fsat && !c->def_dest && !sgx_debug(c, SGX_DBG_NO_MASK_BOOL) &&
       !sgx_debug(c, SGX_DBG_NO_CONDMASK) && mask_bool(alu)) {
      /* or / and of two test masks, bitwise */
      unsigned t = new_vreg(c, 4);
      struct sgx_ref td[4], ts[2][4];
      for (unsigned k = 0; k < 4; k++) {
         td[k] = vref(t, k);
         for (unsigned j = 0; j < 2; j++)
            ts[j][k] = k < nc ? alu_src(c, alu, j, k) : ref(SGX_F_C, 48);
      }
      emit_runs(c, alu->op == nir_op_fmax ? SGX_OP_OR : SGX_OP_AND,
                nir_component_mask(nc), td, 2, ts, &NOF, 0);
      c->vals[alu->def.index].kind = VAL_V;
      c->vals[alu->def.index].n = t;
      c->vals[alu->def.index].comp = 0;
      return;
   }
   if (alu->op == nir_op_ffloor && ld.dest.is_ssa && !ld.fsat && !c->def_dest &&
       negated_ok(&alu->def)) {
      /* fsubflr t, c48, x = -floor(x), one instruction (ceil is
       * fsubflr d, c48, -x); readers take t negated, and ceil's own
       * negations (lower_fceil: -floor(-x)) cancel into it */
      unsigned t = new_vreg(c, 4);
      struct sgx_ref td[4], ts[2][4], r[4];
      for (unsigned k = 0; k < 4; k++) {
         td[k] = vref(t, k);
         ts[0][k] = ref(SGX_F_C, 48);
         ts[1][k] = k < nc ? const_f32(alu_src(c, alu, 0, k)) : ts[0][k];
         r[k] = vref(t, k);
         r[k].neg = 1;
      }
      emit_runs(c, SGX_OP_FSUBFLR, nir_component_mask(nc), td, 2, ts, &NOF, 0);
      set_refs(c, &alu->def, r, nc);
      return;
   }
   def_dest(c, &alu->def, &ld.dest, &vreg, &base);
   struct sgx_ref d[4], s[3][4];
   for (unsigned k = 0; k < 4; k++) {
      d[k] = vref(vreg, base + k);
      for (unsigned j = 0; j < nin && j < 3; j++)
         s[j][k] = (wmask & (1u << k)) ? const_f32(alu_src(c, alu, j, k))
                                       : ref(SGX_F_C, 48);
   }

   if (c->opts->native_integers && int_op(alu->op)) {
      /* one component at a time: the integer forms don't repeat. Each
       * component is its own instruction, so emit_runs' guard can't see a
       * component reading a register an earlier one wrote (r = r.yzwx in a
       * loop): compute into a temporary, then copy */
      struct sgx_ref od[4];
      for (unsigned k = 0; k < 4; k++)
         od[k] = d[k];
      bool clash = false;
      for (unsigned k = 0; k < 4 && !clash; k++) {
         if (!(wmask & (1u << k)))
            continue;
         for (unsigned m = 0; m < 4; m++)
            for (unsigned j = 0; j < nin && j < 3; j++)
               if (m != k && same_vreg_reg(&d[k], &s[j][m]))
                  clash = true;
      }
      if (clash) {
         unsigned t = new_vreg(c, 4);
         for (unsigned k = 0; k < 4; k++)
            d[k] = vref(t, k);
      }
      for (unsigned k = 0; k < 4; k++) {
         if (!(wmask & (1u << k)))
            continue;
         struct sgx_ref sk[3];
         for (unsigned j = 0; j < nin && j < 3; j++)
            sk[j] = s[j][k];
         emit_int_comp(c, alu->op, d[k], sk);
      }
      assert(!ld.fsat || alu->op == nir_op_b2f32);
      if (ld.fsat) {
         struct sgx_ref ss[3][4];
         for (unsigned k = 0; k < 4; k++) {
            ss[0][k] = d[k];
            ss[1][k] = ref(SGX_F_K, 0);
            ss[2][k] = ref(SGX_F_K, 0x3f800000);
         }
         emit_clamp(c, wmask, d, ss);
      }
      if (clash) {
         struct sgx_ref ts[1][4];
         for (unsigned k = 0; k < 4; k++)
            ts[0][k] = d[k];
         emit_runs(c, SGX_OP_MOV, wmask, od, 1, ts, &NOF, 0);
      }
      return;
   }

   struct sgx_ref ops[3][4];
   struct fieldset fs = {0};
   unsigned form, n = 0;

#define SRC(j, x)                                                              \
   do {                                                                        \
      for (unsigned k = 0; k < 4; k++)                                         \
         ops[j][k] = (x);                                                      \
   } while (0)
   switch (alu->op) {
   case nir_op_mov:
      form = SGX_OP_MOV;
      n = 1;
      SRC(0, s[0][k]);
      /* (mov has no format select: an F16 half widens through fsubflr too) */
      for (unsigned k = 0; k < 4; k++)
         if ((wmask & (1u << k)) && (s[0][k].neg || s[0][k].abs || s[0][k].h16))
            form = SGX_OP_FSUBFLR;
      if (form == SGX_OP_FSUBFLR) {
         n = 2;
         SRC(1, ref(SGX_F_C, 48));
      }
      break;
   case nir_op_fneg:
   case nir_op_fabs:
      form = SGX_OP_FSUBFLR;
      n = 2;
      SRC(0, s[0][k]);
      for (unsigned k = 0; k < 4; k++) {
         if (alu->op == nir_op_fneg)
            ops[0][k].neg ^= 1;
         else
            ops[0][k].abs = 1, ops[0][k].neg = 0;
      }
      SRC(1, ref(SGX_F_C, 48));
      break;
   case nir_op_fadd:
   case nir_op_fmul:
   case nir_op_fmad:
   case nir_op_ffma:
   case nir_op_ffma_weak: {
      /* fmad s0 * s1 + s2; src0 must be r/pa and has no negate */
      struct sgx_ref(*a)[4] = &s[0], (*b)[4] = &s[1];
      if (alu->op == nir_op_fadd) {
         SRC(0, s[0][k]);
         SRC(1, ref(SGX_F_K, 0x3f800000));
         SRC(2, s[1][k]);
         if (!is_rpa(&s[0][ffs(wmask) - 1]) && is_rpa(&s[1][ffs(wmask) - 1])) {
            SRC(0, s[1][k]);
            SRC(2, s[0][k]);
         }
      } else {
         if (!is_rpa(&(*a)[ffs(wmask) - 1]) && is_rpa(&(*b)[ffs(wmask) - 1])) {
            struct sgx_ref(*t)[4] = a;
            a = b;
            b = t;
         }
         SRC(0, (*a)[k]);
         SRC(1, (*b)[k]);
         if (alu->op == nir_op_fmul) {
            SRC(2, ref(SGX_F_K, 0x80000000));
         } else {
            SRC(2, s[2][k]);
         }
      }
      for (unsigned k = 0; k < 4; k++) {
         if (ops[0][k].neg) {
            ops[0][k].neg = 0;
            ops[1][k].neg ^= 1;
         }
      }
      form = SGX_OP_FMAD;
      n = 3;
      break;
   }
   case nir_op_fmin:
   case nir_op_fmax: {
      /* fminmax (a, a, b) = min; fmaxmin (a, b, a) = max */
      struct sgx_ref(*a)[4] = &s[0], (*b)[4] = &s[1];
      unsigned f0 = ffs(wmask) - 1;
      if ((!is_rpa(&(*a)[f0]) || (*a)[f0].neg) && is_rpa(&(*b)[f0]) &&
          !(*b)[f0].neg) {
         a = &s[1];
         b = &s[0];
      }
      if (!c->core->fminmax3) {
         /* sub 1 = max(s1, s2), sub 0 = min(s1, s2) (ISA.md "SGX530") */
         form = alu->op == nir_op_fmin ? SGX_OP_FMAXMIN : SGX_OP_FMINMAX;
         SRC(0, (*a)[k]);
         SRC(1, (*a)[k]);
         SRC(2, (*b)[k]);
      } else if (alu->op == nir_op_fmin) {
         form = SGX_OP_FMINMAX;
         SRC(0, (*a)[k]);
         SRC(1, (*a)[k]);
         SRC(2, (*b)[k]);
      } else {
         form = SGX_OP_FMAXMIN;
         SRC(0, (*a)[k]);
         SRC(1, (*b)[k]);
         SRC(2, (*a)[k]);
      }
      n = 3;
      break;
   }
   case nir_op_fsat:
      form = SGX_OP_FMINMAX;
      SRC(0, s[0][k]);
      SRC(1, ref(SGX_F_K, 0));
      SRC(2, ref(SGX_F_K, 0x3f800000));
      n = 3;
      break;
   case nir_op_frcp:
      form = SGX_OP_FRCP;
      goto scalar;
   case nir_op_frsq:
      form = SGX_OP_FRSQ;
      goto scalar;
   case nir_op_fsqrt:
      form = SGX_OP_FSQRT;
      goto scalar;
   case nir_op_fexp2:
      form = SGX_OP_FEXP2;
      goto scalar;
   case nir_op_flog2:
      form = SGX_OP_FLOG2;
      goto scalar;
   case nir_op_fsin_agx:
      form = SGX_OP_FSIN;
      goto scalar;
   scalar:
      SRC(0, s[0][k]);
      n = 1;
      break;
   case nir_op_ffract:
      form = SGX_OP_FSUBFLR;
      SRC(0, s[0][k]);
      SRC(1, s[0][k]);
      n = 2;
      break;
   case nir_op_ffloor: {
      /* floor(x) = -fsubflr(0, x). The generic x - fract(x) form below
       * computes fsubflr(x, x) = x - floor(x), which is inf - inf = NaN for
       * x = +/-inf. fsubflr(0, x) keeps the infinity; negating the result
       * (free on the fsubflr source) gives floor(inf) = inf. */
      unsigned t = new_vreg(c, 4);
      struct sgx_ref td[4], ts[2][4], nd[4];
      for (unsigned k = 0; k < 4; k++) {
         td[k] = vref(t, k);
         ts[0][k] = ref(SGX_F_C, 48);
         ts[1][k] = s[0][k];
         nd[k] = vref(t, k);
         nd[k].neg = 1;
      }
      emit_runs(c, SGX_OP_FSUBFLR, wmask, td, 2, ts, &NOF, 0);
      /* fsubflr(0, x) is -0 for 0 <= x < 1; negating it would leave -0,
       * which GLSL floor and dEQP's common.floor.* expect to be +0. */
      unsigned z = new_vreg(c, 4);
      struct sgx_ref zd[4], zs[2][4], ms[3][4];
      for (unsigned k = 0; k < 4; k++) {
         zd[k] = vref(z, k);
         zs[0][k] = nd[k];
         zs[1][k] = ref(SGX_F_C, 48);
         ms[0][k] = vref(z, k);
         ms[1][k] = cref(48);
         ms[2][k] = vref(z, k);
      }
      emit_runs(c, SGX_OP_FSUBFLR, wmask, zd, 2, zs, &NOF, 0);
      struct fieldset fz = {1, {{SGX_FLD_COND, SGX_ISA_MOVC_COND_Z}}};
      emit_runs(c, SGX_OP_MOVC_F32, wmask, d, 3, ms, &fz, 0);
      if (ld.fsat) {
         struct sgx_ref ss[3][4];
         for (unsigned k = 0; k < 4; k++) {
            ss[0][k] = d[k];
            ss[1][k] = ref(SGX_F_K, 0);
            ss[2][k] = ref(SGX_F_K, 0x3f800000);
         }
         emit_clamp(c, wmask, d, ss);
      }
      return;
   }
   case nir_op_ftrunc: {
      /* sign(x) * floor(|x|): f = -floor(|x|) from fsubflr(0, |x|), then
       * negate it twice with free source negations instead of subtracting
       * fract(|x|) from |x| (inf - inf = NaN for x = +/-inf). */
      unsigned f = new_vreg(c, 4), a = new_vreg(c, 4), na = new_vreg(c, 4);
      struct sgx_ref fd[4], ad[4], nd[4], ts[2][4], ns[2][4];
      for (unsigned k = 0; k < 4; k++) {
         fd[k] = vref(f, k);
         ad[k] = vref(a, k);
         nd[k] = vref(na, k);
         ts[0][k] = ref(SGX_F_C, 48);
         ts[1][k] = s[0][k];
         ts[1][k].abs = 1;
         ts[1][k].neg = 0;
         ns[0][k] = vref(f, k);
         ns[0][k].neg = 1;
         ns[1][k] = ref(SGX_F_C, 48);
      }
      emit_runs(c, SGX_OP_FSUBFLR, wmask, fd, 2, ts, &NOF, 0);
      emit_runs(c, SGX_OP_FSUBFLR, wmask, ad, 2, ns, &NOF, 0);
      for (unsigned k = 0; k < 4; k++) {
         ns[0][k] = vref(a, k);
         ns[0][k].neg = 1;
      }
      emit_runs(c, SGX_OP_FSUBFLR, wmask, nd, 2, ns, &NOF, 0);
      form = SGX_OP_MOVC_F32;
      fs.n = 1;
      fs.f[0].id = SGX_FLD_COND;
      fs.f[0].v = 2; /* ltz */
      SRC(0, s[0][k]);
      SRC(1, nd[k]);
      SRC(2, ad[k]);
      n = 3;
      break;
   }
   case nir_op_slt:
   case nir_op_sge:
   case nir_op_seq:
   case nir_op_sne: {
      /* testmask.fsub.<cond>.dword m, a, b; movc.nz.i32 d, m, 1.0, 0.0 */
      static const int cond[] = {[nir_op_slt] = 25};
      int cd = alu->op == nir_op_slt   ? 25
               : alu->op == nir_op_sge ? 6
               : alu->op == nir_op_seq ? 20
                                       : 24;
      (void)cond;
      unsigned t = new_vreg(c, 4);
      struct sgx_ref td[4], ts[2][4];
      for (unsigned k = 0; k < 4; k++) {
         td[k] = vref(t, k);
         ts[0][k] = s[0][k];
         ts[1][k] = s[1][k];
      }
      struct fieldset tf = {
         3,
         {{SGX_FLD_ALU, 14}, {SGX_FLD_COND, cd}, {SGX_FLD_TYPE, 2}}};
      emit_runs(c, SGX_OP_TESTMASK, wmask, td, 2, ts, &tf, 0);
      if (ld.dest.is_ssa && !ld.fsat &&
          (cond_only(&alu->def) ||
           (mask_bool(alu) && !sgx_debug(c, SGX_DBG_NO_MASK_BOOL))) &&
          !sgx_debug(c, SGX_DBG_NO_CONDMASK)) {
         /* only selects read it: the mask itself (a passing dword test
          * writes 0xffffffff, which movc.nz takes as true: checked on
          * hardware) */
         c->vals[alu->def.index].kind = VAL_V;
         c->vals[alu->def.index].n = t;
         c->vals[alu->def.index].comp = 0;
         return;
      }
      form = SGX_OP_MOVC_I32;
      fs.n = 1;
      fs.f[0].id = SGX_FLD_COND;
      fs.f[0].v = 1;
      SRC(0, td[k]);
      SRC(1, ref(SGX_F_K, 0x3f800000));
      SRC(2, ref(SGX_F_K, 0));
      n = 3;
      break;
   }
   case nir_op_fcsel:
   case nir_op_b32csel:
      if (ld.dest.is_ssa && !ld.fsat && !sgx_debug(c, SGX_DBG_NO_CSEL32) &&
          f16_pairs(c, alu) && csel16(c, alu, s))
         return;
      form = SGX_OP_MOVC_F32;
      fs.n = 1;
      fs.f[0].id = SGX_FLD_COND;
      fs.f[0].v = 1;
      SRC(0, cond_f32(c, s[0][k]));
      SRC(1, s[1][k]);
      SRC(2, s[2][k]);
      n = 3;
      break;
   default:
      sgx_fail(c, "unsupported ALU op %s", nir_op_infos[alu->op].name);
      return;
   }
#undef SRC
   emit_runs(c, form, wmask, d, n, ops, &fs, 0);
   if (ld.fsat) {
      struct sgx_ref ss[3][4];
      for (unsigned k = 0; k < 4; k++) {
         ss[0][k] = d[k];
         ss[1][k] = ref(SGX_F_K, 0);
         ss[2][k] = ref(SGX_F_K, 0x3f800000);
      }
      emit_clamp(c, wmask, d, ss);
   }
}

/* ------------------------------------------------------------------------
 * intrinsics */

static void
copy_out(struct sgx_ctx *c, struct sgx_ref dst0, nir_src *src, unsigned wmask)
{
   nir_legacy_src ls = nir_legacy_chase_src(src);
   struct sgx_ref d[4], s[1][4];
   for (unsigned k = 0; k < 4; k++) {
      d[k] = dst0;
      if (d[k].file == SGX_F_V)
         d[k].comp += k;
      else
         d[k].n += k;
      s[0][k] = (wmask & (1u << k)) ? src_comp(c, &ls, k) : ref(SGX_F_C, 48);
   }
   emit_runs(c, SGX_OP_MOV, wmask, d, 1, s, &NOF, 0);
}

static struct sgx_ins *
emit_test(struct sgx_ctx *c, unsigned p, struct sgx_ref a, struct sgx_ref b,
          int alu, int cond)
{
   struct sgx_ins *t = ins_alloc(c, SGX_INS_ALU, SGX_OP_TEST);
   t->nops = 3;
   t->ndst = 0;
   t->op[0] = ref(SGX_F_P, p);
   t->op[1] = a;
   t->op[2] = b;
   t->writes_pred = p + 1;
   fld(t, SGX_FLD_ALU, alu);
   fld(t, SGX_FLD_COND, cond);
   return emit(c, t);
}

static void
discard(struct sgx_ctx *c, nir_intrinsic_instr *in, bool cond)
{
   if (cond && c->discard_cmp) {
      /* the only discard, on one comparison: the keep predicate p1 directly
       * (the inverse condition) */
      nir_alu_instr *cmp = c->discard_cmp;
      int inv = cmp->op == nir_op_sge   ? 25
                : cmp->op == nir_op_slt ? 6
                : cmp->op == nir_op_seq ? 24
                                        : 20;
      emit_test(c, 1, alu_src(c, cmp, 0, 0), alu_src(c, cmp, 1, 0), 14, inv);
      c->discards = true;
      c->keep_pred = true;
      return;
   }
   if (c->keep_vreg < 0) {
      c->keep_vreg = new_vreg(c, 1);
      struct sgx_ins *m = ins_alloc(c, SGX_INS_ALU, SGX_OP_MOV);
      m->nops = 2;
      m->op[0] = vref(c->keep_vreg, 0);
      m->op[1] = cref(52);
      list_add(&m->link, &c->ins); /* at the start of the program */
   }
   c->discards = true;
   struct sgx_ref d[4], s[3][4];
   struct fieldset fs = {1, {{SGX_FLD_COND, 1}}};
   d[0] = vref(c->keep_vreg, 0);
   if (cond) {
      nir_legacy_src ls = nir_legacy_chase_src(&in->src[0]);
      s[0][0] = src_comp(c, &ls, 0);
      s[1][0] = ref(SGX_F_K, 0);
      s[2][0] = vref(c->keep_vreg, 0);
      emit_runs(c, SGX_OP_MOVC_F32, 1, d, 3, s, &fs, 0);
   } else {
      s[0][0] = cref(48);
      emit_runs(c, SGX_OP_MOV, 1, d, 1, s, &NOF, 0);
   }
}

/* gl_FrontFacing as 1.0 / 0.0 from the 0 / 1 in t, put in after `after` */
static unsigned
face_float(struct sgx_ctx *c, unsigned t, struct list_head *after)
{
   unsigned f = new_vreg(c, 1);
   struct sgx_ins *m = ins_alloc(c, SGX_INS_ALU, SGX_OP_MOVC_I32);
   m->nops = 4;
   m->op[0] = vref(f, 0);
   m->op[1] = vref(t, 0);
   /* (a boolean is ~0 with native integers) */
   m->op[2] = cref(c->opts->native_integers ? 56 : 52);
   m->op[3] = cref(48);
   fld(m, SGX_FLD_COND, 1);
   list_add(&m->link, after);
   return f;
}

/* A select's condition: the integer face value only movc.i32 reads as such;
 * movc.f32 takes 1 for a denormal, so it gets the float. */
static struct sgx_ref
cond_f32(struct sgx_ctx *c, struct sgx_ref r)
{
   if (c->face_int && r.file == SGX_F_V && r.n == (unsigned)c->face_vreg) {
      if (c->face_f32 < 0)
         c->face_f32 = face_float(c, c->face_vreg, &c->face_and->link);
      r.n = c->face_f32;
      r.comp = 0;
   }
   return r;
}

/* gl_FrontFacing = ((g16 ^ sa[front_sa]) & 1) != 0, once, at program entry:
 * 1.0 / 0.0, or the and's 0 / 1 when only selects read it */
static void
front_face(struct sgx_ctx *c, struct sgx_val *v, nir_def *def)
{
   if (c->face_vreg < 0) {
      bool cond_only = true;
      nir_foreach_use_including_if (u, def) {
         nir_instr *ui = nir_src_is_if(u) ? NULL : nir_src_use_instr(u);
         cond_only &= ui && ui->type == nir_instr_type_alu &&
                      (nir_instr_as_alu(ui)->op == nir_op_fcsel ||
                       nir_instr_as_alu(ui)->op == nir_op_b32csel) &&
                      u == &nir_instr_as_alu(ui)->src[0].src;
      }
      unsigned t = new_vreg(c, 1);
      struct sgx_ins *x = ins_alloc(c, SGX_INS_ALU, SGX_OP_XOR);
      x->nops = 3;
      x->op[0] = vref(t, 0);
      x->op[1] = ref(SGX_F_G, 16);
      x->op[2] = ref(SGX_F_SA, c->opts->front_sa);
      struct sgx_ins *a = ins_alloc(c, SGX_INS_ALU, SGX_OP_AND);
      a->nops = 3;
      a->op[0] = vref(t, 0);
      a->op[1] = vref(t, 0);
      a->op[2] = ref(SGX_F_IMM, 1);
      list_add(&a->link, &c->ins);
      list_add(&x->link, &c->ins);
      c->face_and = a;
      cond_only &= !c->opts->native_integers;
      c->face_int = cond_only;
      c->face_vreg = cond_only ? (int)t : (int)face_float(c, t, &a->link);
   }
   v->kind = VAL_V;
   v->n = c->face_vreg;
   v->comp = 0;
}

/* a unit whose texel is one raw 32-bit word in the first register */
static bool
raw_unit(const struct sgx_ctx *c, unsigned unit)
{
   return unit < 32 && ((c->opts->tex_f32 | c->opts->tex_r32x4 |
                         c->opts->tex_r32x2 | c->opts->tex_srgb16) >>
                            unit &
                         1);
}

/* a plane read of a tex_n16_pds unit: the PDS may make it (plane 1 from
 * the state at unit + SGX_N16_PLANE1_UNIT, below the blend's alpha unit) */
static bool
n16_pds(const struct sgx_ctx *c, const nir_tex_instr *t)
{
   return (t->backend_flags & SGX_TEX_PLANAR) &&
          t->texture_index < SGX_N16_PLANE1_UNIT - 1 &&
          (c->opts->tex_n16_pds >> t->texture_index & 1);
}

/* A vertex attribute in a raw format (opts.vtx_fmt): the components the
 * shader reads, unpacked from PA[4i] into f32; those the format lacks are
 * 0, 0, 1 (an integer 1 for an integer attribute) */
static void
vtx_unpack(struct sgx_ctx *c, nir_intrinsic_instr *in, int r, unsigned fmt)
{
   unsigned base = r & ~3, nc = in->def.num_components;
   unsigned held = fmt == SGX_VF_F32_1                                ? 1
                   : fmt == SGX_VF_F32_2 || fmt == SGX_VF_SSCALED16_2 ? 2
                   : fmt == SGX_VF_F32_3                              ? 3
                                                                      : 4;
   nir_component_mask_t rd = nir_def_components_read(&in->def);
   bool int_attr = nir_alu_type_get_base_type(nir_intrinsic_dest_type(in)) !=
                   nir_type_float;
   unsigned t = fmt >= SGX_VF_UNORM8_4 ? new_vreg(c, nc) : 0;
   struct sgx_ref x[4] = {0};
   for (unsigned k = 0; k < nc; k++) {
      unsigned comp = (r & 3) + k;
      if (comp >= held) {
         x[k] = ref(SGX_F_K, comp != 3 ? 0 : int_attr ? 1 : 0x3f800000);
         continue;
      }
      if (fmt < SGX_VF_UNORM8_4) {
         x[k] = ref(SGX_F_PA, base + comp);
         continue;
      }
      x[k] = vref(t, k);
      if (!(rd >> k & 1))
         continue;
      /* pck.f32.u8 [scale] takes byte n (/255), pck.f32.s16 half n / 2 */
      bool s16 = fmt == SGX_VF_SSCALED16_2 || fmt == SGX_VF_SSCALED16_4;
      struct sgx_ins *p = ins_alloc(
         c, SGX_INS_ALU, s16 ? SGX_OP_PCK_F32_S16 : SGX_OP_PCK_F32_U8);
      p->nops = 3;
      p->op[0] = vref(t, k);
      p->op[1] = ref(SGX_F_PA, base + (s16 ? comp / 2 : 0));
      p->op[1].lane = s16                                    ? 2 * (comp & 1)
                      : fmt == SGX_VF_BGRA8_4 && !(comp & 1) ? 2 - comp
                                                             : comp;
      p->op[2] = ref(SGX_F_IMM, 0);
      if (!s16)
         fld(p, SGX_FLD_SCALE, 1);
      emit(c, p);
   }
   set_refs(c, &in->def, x, nc);
}

/* The vertex color's components the shader reads, from its one register
 * (BGRA8: channel k in byte 2 - k for red and blue) to f32 or F16; b is
 * 4 * pa + the first component */
static void
color_unpack(struct sgx_ctx *c, nir_intrinsic_instr *in, unsigned b)
{
   struct sgx_ref raw = ref(SGX_F_PA, b / 4);
   unsigned k0 = b % 4, nc = in->def.num_components;
   nir_component_mask_t rd = nir_def_components_read(&in->def);
#define COLOR_LANE(k) (!((k) & 1) ? 2 - (k) : (k))
   struct sgx_ref x[4];
   if (in->def.bit_size == 16) {
      unsigned t = new_vreg16(c, ALIGN_POT(nc, 2));
      for (unsigned k = 0; k < nc; k += 2) {
         x[k] = href(t, k);
         if (k + 1 < nc)
            x[k + 1] = href(t, k + 1);
         if (!(rd >> k & 3))
            continue;
         struct sgx_ins *p = ins_alloc(c, SGX_INS_ALU, SGX_OP_PCK_F16_U8);
         p->nops = 3;
         p->op[0] = href(t, k);
         p->op[1] = raw;
         p->op[1].lane = COLOR_LANE(k0 + k);
         p->op[2] = raw;
         p->op[2].lane = COLOR_LANE(MIN2(k0 + k + 1, 3));
         fld(p, SGX_FLD_SCALE, 1);
         emit(c, p);
      }
   } else {
      unsigned t = new_vreg(c, nc);
      for (unsigned k = 0; k < nc; k++) {
         x[k] = vref(t, k);
         if (!(rd >> k & 1))
            continue;
         struct sgx_ins *p = ins_alloc(c, SGX_INS_ALU, SGX_OP_PCK_F32_U8);
         p->nops = 3;
         p->op[0] = vref(t, k);
         p->op[1] = raw;
         p->op[1].lane = COLOR_LANE(k0 + k);
         p->op[2] = ref(SGX_F_IMM, 0);
         fld(p, SGX_FLD_SCALE, 1);
         emit(c, p);
      }
   }
#undef COLOR_LANE
   set_refs(c, &in->def, x, nc);
}

/* User clip plane p's distance into the TA (output select enables plane p):
 * `fdpc o<clip_o + p>, cp<p>, (x, 0), (c52, c53) [rpt=2]`, x * 1 + 0 * 1;
 * fdpc writes only its last iteration's destination, like fdp */
static void
emit_clip_distance(struct sgx_ctx *c, unsigned p, struct sgx_ref x)
{
   if (p >= c->n_clip)
      return;
   unsigned t = new_vreg(c, 2);
   struct sgx_ref td[4] = {vref(t, 0), vref(t, 1)};
   struct sgx_ref ts[1][4] = {{x, ref(SGX_F_K, 0)}};
   emit_runs(c, SGX_OP_MOV, 3, td, 1, ts, &NOF, 0);
   unsigned o = c->clip_o + p;
   struct sgx_ins *f = ins_alloc(c, SGX_INS_ALU, SGX_OP_FDPC);
   f->nops = 3;
   f->rpt = 2;
   f->op[0] = ref(SGX_F_O, o);
   f->op[1] = vref(t, 0);
   f->op[1].step = 1;
   f->op[2] = cref(52);
   f->op[2].step = 1;
   fld(f, SGX_FLD_CP, p);
   emit(c, f);
}

/* nc words into v: ld from base (an address less one word) + 4 * (first +
 * j + 1), then a wait for them */
static void
emit_ld_words(struct sgx_ctx *c, struct sgx_val *v, struct sgx_ref base,
              int first, unsigned nc)
{
   unsigned t = new_vreg(c, nc);
   for (unsigned j = 0; j < nc; j++) {
      struct sgx_ins *ld = ins_alloc(c, SGX_INS_ALU, SGX_OP_LD);
      ld->nops = 3;
      ld->op[0] = vref(t, j);
      ld->op[1] = base;
      ld->op[2] = ref(SGX_F_IMM, first + j);
      emit(c, ld);
   }
   struct sgx_ins *w = ins_alloc(c, SGX_INS_ALU, SGX_OP_WDF);
   w->ndst = 0;
   emit(c, w);
   v->kind = VAL_V;
   v->n = t;
   v->comp = 0;
}

/* A uniform block's words: ld.a.d from its address, which the driver loads
 * as constant ubo_base_k + block. ld.a.d #i reads base + 4 * (i + 1), so a
 * word past the first 128, or at an offset in a register, gets its address
 * (less one word) computed first */
static void
emit_load_ubo(struct sgx_ctx *c, nir_intrinsic_instr *in, struct sgx_val *v)
{
   unsigned nc = in->def.num_components;
   if (!c->opts->ubo_base_k || !nir_src_is_const(in->src[0]) ||
       in->def.bit_size != 32) {
      sgx_fail(c, "uniform block load");
      return;
   }
   unsigned k = c->opts->ubo_base_k + nir_src_as_uint(in->src[0]);
   if (k >= ARRAY_SIZE(c->const_used)) {
      sgx_fail(c, "uniform block %u out of range", k);
      return;
   }
   c->const_used[k] = 1;
   struct sgx_ref base = ref(SGX_F_U, k);
   int first = 0;
   if (nir_src_is_const(in->src[1])) {
      uint32_t off = nir_src_as_uint(in->src[1]);
      first = off / 4 - 1;
      if (first < 0 || first + nc > 128) {
         struct sgx_ref a = vref(new_vreg(c, 1), 0);
         emit_ima32(c, a, base, ref(SGX_F_K, 1), ref(SGX_F_K, off - 4), 0);
         base = a;
         first = 0;
      }
   } else {
      nir_legacy_src ls = nir_legacy_chase_src(&in->src[1]);
      struct sgx_ref a = vref(new_vreg(c, 1), 0), a4 = vref(new_vreg(c, 1), 0);
      emit_ima32(c, a, src_comp(c, &ls, 0), ref(SGX_F_K, 1), base, 0);
      emit_isub(c, a4, a, ref(SGX_F_K, 4));
      base = a4;
   }
   emit_ld_words(c, v, base, first, nc);
}

/* A 32-bit address's words (the driver's buffer textures: an address it
 * loads from a constant, plus the texel's offset): ld from the address less
 * one word */
static void
emit_load_global(struct sgx_ctx *c, nir_intrinsic_instr *in, struct sgx_val *v)
{
   unsigned nc = in->def.num_components;
   if (in->def.bit_size != 32 || in->src[0].ssa->bit_size != 32 ||
       in->src[0].ssa->num_components != 1 || nc > 4) {
      sgx_fail(c, "global load");
      return;
   }
   nir_legacy_src ls = nir_legacy_chase_src(&in->src[0]);
   struct sgx_ref a4 = vref(new_vreg(c, 1), 0);
   emit_isub(c, a4, src_comp(c, &ls, 0), ref(SGX_F_K, 4));
   emit_ld_words(c, v, a4, 0, nc);
}

/* A store to a 32-bit address (the geometry pass's slots: docs/GL3.md
 * "Geometry shaders on the GPU"): st.a.d #i writes the address less one
 * word + 4 * (i + 1), so each written component at #its index */
static void
emit_store_global(struct sgx_ctx *c, nir_intrinsic_instr *in)
{
   unsigned nc = in->src[0].ssa->num_components;
   unsigned wmask = nir_intrinsic_write_mask(in);
   if (in->src[0].ssa->bit_size != 32 || in->src[1].ssa->bit_size != 32 ||
       in->src[1].ssa->num_components != 1 || nc > 4) {
      sgx_fail(c, "global store");
      return;
   }
   nir_legacy_src la = nir_legacy_chase_src(&in->src[1]);
   nir_legacy_src lv = nir_legacy_chase_src(&in->src[0]);
   struct sgx_ref a4 = vref(new_vreg(c, 1), 0);
   emit_isub(c, a4, src_comp(c, &la, 0), ref(SGX_F_K, 4));
   for (unsigned k = 0; k < nc; k++) {
      if (!(wmask & (1u << k)))
         continue;
      struct sgx_ref d[4] = {vref(new_vreg(c, 1), 0)};
      struct sgx_ref ss[1][4] = {{src_comp(c, &lv, k)}};
      emit_runs(c, SGX_OP_MOV, 1, d, 1, ss, &NOF, 0);
      struct sgx_ins *st = ins_alloc(c, SGX_INS_ALU, SGX_OP_ST);
      st->nops = 3;
      st->ndst = 0;
      st->op[0] = a4;
      st->op[1] = ref(SGX_F_IMM, k);
      st->op[2] = d[0];
      emit(c, st);
   }
}

/* transform feedback (docs/GL3.md H4): this output's captured components,
 * each st.a.d'd to its buffer at (its constant: the address - 4) + slot *
 * stride, dword #i of the vertex's record, as a 32-bit word */
/* g17color: what the color word (fragment) or every captured component
 * (vertex) becomes: g17, SGX_COMPILER_GREG's special register; with
 * SGX_COMPILER_GREG=pack, g17 | g21 << 8 | g25 << 16 | g22 << 24; with =k,
 * group_k's word (the slot address - 4) */
static struct sgx_ref
debug_greg(struct sgx_ctx *c)
{
   const char *g = getenv("SGX_COMPILER_GREG");
   if (g && !strcmp(g, "k") && c->opts->group_k) {
      /* the slot address constant itself */
      c->const_used[c->opts->group_k] = 1;
      return ref(SGX_F_U, c->opts->group_k);
   }
   if (!g || strcmp(g, "pack"))
      return ref(SGX_F_G, g ? CLAMP(atoi(g), 0, 45) : 17);
   static const uint8_t reg[4] = {17, 21, 25, 22};
   unsigned w = new_vreg(c, 1), t = new_vreg(c, 1);
   struct list_head *last = c->ins.prev;
   emit_bw(c, SGX_OP_AND, vref(w, 0), ref(SGX_F_G, reg[0]), ref(SGX_F_K, 0xff),
           false);
   for (unsigned i = 1; i < 4; i++) {
      emit_bw(c, SGX_OP_AND, vref(t, 0), ref(SGX_F_G, reg[i]),
              ref(SGX_F_K, 0xff), false);
      emit_bw(c, SGX_OP_SHL, vref(t, 0), vref(t, 0), ref(SGX_F_K, 8 * i),
              false);
      emit_bw(c, SGX_OP_OR, vref(w, 0), vref(w, 0), vref(t, 0), false);
   }
   list_for_each_entry_from (struct sgx_ins, i, last->next, &c->ins, link)
      i->noskip = true;
   return vref(w, 0);
}

static void group_guard(struct sgx_ctx *c);
/* the instance's slot number in vertex programs: g17 << 11 | g21 << 6 |
 * g22 << 2 | g25, each masked to its range, so 0..8191 (ISA.md "Special
 * registers"; SGX_GROUP_BYTES holds 8192 dwords). A group's four (g25 = 0-3)
 * are the aligned four. Into a new vreg */
static unsigned
emit_instance_key(struct sgx_ctx *c)
{
   static const struct {
      uint8_t g, mask, shift;
   } part[4] = {{17, 3, 11}, {21, 31, 6}, {22, 15, 2}, {25, 3, 0}};
   unsigned a = new_vreg(c, 1), t = new_vreg(c, 1);
   for (unsigned i = 0; i < 4; i++) {
      struct sgx_ref d = vref(i ? t : a, 0);
      emit_bw(c, SGX_OP_AND, d, ref(SGX_F_G, part[i].g),
              ref(SGX_F_K, part[i].mask), false);
      if (part[i].shift)
         emit_bw(c, SGX_OP_SHL, d, d, ref(SGX_F_K, part[i].shift), false);
      if (i)
         emit_bw(c, SGX_OP_OR, vref(a, 0), vref(a, 0), d, false);
   }
   return a;
}

/* g17color with SGX_COMPILER_GREG=slot: store token at the instance's slot
 * (emit_instance_key, a dword each past group_k's address), then read back
 * the slot of lane g25 ^ 1. With no
 * slots (the address 0) the result is the token. To test whether that key
 * numbers the instances in flight, and a group's four see each other's
 * stores. */
static struct sgx_ref
debug_slot(struct sgx_ctx *c, struct sgx_ref token)
{
   const struct sgx_compile_options *o = c->opts;
   struct list_head *last = c->ins.prev;
   unsigned t = new_vreg(c, 1), own = new_vreg(c, 1), mate = new_vreg(c, 1),
            r = new_vreg(c, 1);
   if (c->group_k_reg < 0)
      c->group_k_reg = new_vreg(c, 1);
   c->const_used[o->group_k] = 1;
   struct sgx_ref kd[4] = {vref(c->group_k_reg, 0)},
                  ks[1][4] = {{ref(SGX_F_U, o->group_k)}};
   emit_runs(c, SGX_OP_MOV, 1, kd, 1, ks, &NOF, 0);
   unsigned a = emit_instance_key(c);
   emit_bw(c, SGX_OP_SHL, vref(t, 0), vref(a, 0), ref(SGX_F_K, 2), false);
   emit_ima32(c, vref(own, 0), vref(t, 0), ref(SGX_F_K, 1),
              vref(c->group_k_reg, 0), 0);
   emit_bw(c, SGX_OP_XOR, vref(t, 0), vref(a, 0), ref(SGX_F_K, 1), false);
   emit_bw(c, SGX_OP_SHL, vref(t, 0), vref(t, 0), ref(SGX_F_K, 2), false);
   emit_ima32(c, vref(mate, 0), vref(t, 0), ref(SGX_F_K, 1),
              vref(c->group_k_reg, 0), 0);
   struct sgx_ref rd[4] = {vref(r, 0)}, rs[1][4] = {{token}};
   emit_runs(c, SGX_OP_MOV, 1, rd, 1, rs, &NOF, 0);
   group_guard(c);
   struct sgx_ins *st = ins_alloc(c, SGX_INS_ALU, SGX_OP_ST);
   st->nops = 3;
   st->ndst = 0;
   st->pred = 5;
   st->op[0] = vref(own, 0);
   st->op[1] = ref(SGX_F_IMM, 0);
   st->op[2] = vref(r, 0);
   emit(c, st);
   struct sgx_ins *ld = ins_alloc(c, SGX_INS_ALU, SGX_OP_LD);
   ld->nops = 3;
   ld->pred = 5;
   ld->op[0] = vref(r, 0);
   ld->op[1] = vref(mate, 0);
   ld->op[2] = ref(SGX_F_IMM, 0);
   emit(c, ld);
   struct sgx_ins *wdf = ins_alloc(c, SGX_INS_ALU, SGX_OP_WDF);
   wdf->ndst = 0;
   emit(c, wdf);
   list_for_each_entry_from (struct sgx_ins, i, last->next, &c->ins, link)
      i->noskip = true;
   return vref(r, 0);
}

static bool
debug_slot_mode(struct sgx_ctx *c)
{
   const char *g = getenv("SGX_COMPILER_GREG");
   return sgx_debug(c, SGX_DBG_G17_COLOR) && g && !strcmp(g, "slot") &&
          c->opts->group_k;
}

static void
emit_xfb(struct sgx_ctx *c, unsigned slot, unsigned wmask, unsigned comp0,
         nir_legacy_src *ls)
{
   const struct sgx_compile_options *o = c->opts;
   struct sgx_ref base[SGX_MAX_XFB_BUFFERS];
   bool have[SGX_MAX_XFB_BUFFERS] = {false};

   for (unsigned i = 0; i < o->xfb_n; i++) {
      const struct sgx_xfb_out *x = &o->xfb[i];
      unsigned k = x->at % 4, b = x->buffer;

      if (x->at / 4 != slot || !(wmask & (1u << k)) ||
          b >= SGX_MAX_XFB_BUFFERS)
         continue;
      if (!have[b]) {
         c->const_used[o->xfb_k + b] = 1;
         base[b] = vref(new_vreg(c, 1), 0);
         emit_ima32(c, base[b], ref(SGX_F_PA, o->xfb_slot_pa),
                    ref(SGX_F_K, o->xfb_stride[b] * 4u),
                    ref(SGX_F_U, o->xfb_k + b), 0);
         have[b] = true;
      }
      struct sgx_ref d[4] = {vref(new_vreg(c, 1), 0)};
      struct sgx_ref ss[1][4] = {
         {debug_slot_mode(c) ? debug_slot(c, src_comp(c, ls, k - comp0))
          : sgx_debug(c, SGX_DBG_G17_COLOR) ? debug_greg(c)
                                             : src_comp(c, ls, k - comp0)}};
      emit_runs(c, SGX_OP_MOV, 1, d, 1, ss, &NOF, 0);
      struct sgx_ins *st = ins_alloc(c, SGX_INS_ALU, SGX_OP_ST);
      st->nops = 3;
      st->ndst = 0;
      st->op[0] = base[b];
      st->op[1] = ref(SGX_F_IMM, x->dword);
      st->op[2] = d[0];
      emit(c, st);
   }
}

/* ------------------------------------------------------------------------
 * Varyings in memory (sgx_varying.mem, docs/GL3.md "Varyings past the ten
 * sets"): the vertex program stores them at its record, the fragment one
 * loads the provoking vertex's and, smooth, corners A's and B's, and mixes
 * them by sgx_ov's weights. Records hold 32-bit words. */

/* the instructions emitted after mark, moved to the program's start */
static void
move_to_entry(struct sgx_ctx *c, struct list_head *mark)
{
   struct list_head *first = mark->next, *last = c->ins.prev, *h;

   if (first == &c->ins)
      return;
   mark->next = &c->ins;
   c->ins.prev = mark;
   h = c->ins.next;
   c->ins.next = first;
   first->prev = &c->ins;
   last->next = h;
   h->prev = last;
}

/* vertex: this vertex's record address - 4 and sgx_ov, at entry */
static void
emit_spill_vs_entry(struct sgx_ctx *c)
{
   const struct sgx_compile_options *o = c->opts;
   struct sgx_ref a = vref(new_vreg(c, 1), 0);

   c->spill_base = new_vreg(c, 1);
   c->const_used[o->spill_k] = 1;
   emit_ima32(c, a, ref(SGX_F_PA, o->spill_slot_pa),
              ref(SGX_F_K, c->vary->mem_dwords * 4), ref(SGX_F_U, o->spill_k),
              0);
   emit_isub(c, vref(c->spill_base, 0), a, ref(SGX_F_K, 4));
   if (c->spill_ov_out >= 0) {
      struct sgx_ref d[4], ss[1][4];
      for (unsigned j = 0; j < 4; j++) {
         d[j] = ref(SGX_F_O, c->spill_ov_out + j);
         ss[0][j] = ref(SGX_F_PA, o->spill_slot_pa + 1 + j);
      }
      emit_runs(c, SGX_OP_MOV, 7, d, 1, ss, &NOF, 0);
   }
}

/* fragment: the provoking record's address - 4 (floor(sgx_ov.x + 0.5)) and
 * corners A's and B's, at entry */
static bool
spill_fs_entry(struct sgx_ctx *c)
{
   const struct sgx_compile_options *o = c->opts;
   int ov = c->in_reg[SGX_SPILL_OV_AT];

   if (c->spill_base >= 0)
      return true;
   if (ov < 0 || !o->spill_k) {
      sgx_fail(c, "a varying in memory without sgx_ov");
      return false;
   }
   struct list_head *mark = c->ins.prev;
   struct sgx_ref t = vref(new_vreg(c, 1), 0), f = vref(new_vreg(c, 1), 0),
                  p = vref(new_vreg(c, 1), 0), a = vref(new_vreg(c, 1), 0);
   struct fieldset fl = {2, {{SGX_FLD_SCALE, 1}, {SGX_FLD_RND, 1}}};

   c->spill_base = new_vreg(c, 1);
   c->spill_a = new_vreg(c, 1);
   c->spill_b = new_vreg(c, 1);
   for (unsigned k = 0; k < 3; k++)
      c->const_used[o->spill_k + k] = 1;
   emit_fmad(c, t, ref(SGX_F_PA, ov), cref(52), ref(SGX_F_K, 0x3f000000));
   emit_pck(c, SGX_OP_PCK_F32_F32, f, t, ref(SGX_F_IMM, 0), &fl);
   emit_f2u_abs(c, p, f);
   emit_ima32(c, a, p, ref(SGX_F_K, c->vary->mem_dwords * 4),
              ref(SGX_F_U, o->spill_k), 0);
   emit_isub(c, vref(c->spill_base, 0), a, ref(SGX_F_K, 4));
   emit_ima32(c, vref(c->spill_a, 0), vref(c->spill_base, 0), ref(SGX_F_K, 1),
              ref(SGX_F_U, o->spill_k + 1), 0);
   emit_ima32(c, vref(c->spill_b, 0), vref(c->spill_base, 0), ref(SGX_F_K, 1),
              ref(SGX_F_U, o->spill_k + 2), 0);
   move_to_entry(c, mark);
   return true;
}

static void
emit_spill_ld(struct sgx_ctx *c, struct sgx_ref d, int base, unsigned dw)
{
   struct sgx_ins *ld = ins_alloc(c, SGX_INS_ALU, SGX_OP_LD);
   ld->nops = 3;
   ld->op[0] = d;
   ld->op[1] = vref(base, 0);
   ld->op[2] = ref(SGX_F_IMM, dw);
   emit(c, ld);
}

/* fragment: a load of a varying in memory: vP + b0 (vA - vP) + b1 (vB -
 * vP), or vP flat */
static void
emit_spill_load(struct sgx_ctx *c, nir_intrinsic_instr *in, unsigned at,
                struct sgx_val *v)
{
   unsigned nc = in->def.num_components;
   int ov = c->in_reg[SGX_SPILL_OV_AT];

   if (in->def.bit_size != 32 || at + nc > SGX_SPILL_OV_AT) {
      sgx_fail(c, "varying load from memory");
      return;
   }
   for (unsigned j = 0; j < nc; j++) {
      if (c->spill_dw[at + j] < 0) {
         sgx_fail(c, "a varying partly in memory");
         return;
      }
   }
   if (!spill_fs_entry(c))
      return;
   bool smooth = false;
   for (unsigned j = 0; j < nc; j++)
      smooth |= !c->spill_flat[at + j];
   unsigned lp = new_vreg(c, nc), la = smooth ? new_vreg(c, nc) : 0,
            lb = smooth ? new_vreg(c, nc) : 0;
   for (unsigned j = 0; j < nc; j++) {
      unsigned dw = c->spill_dw[at + j];
      emit_spill_ld(c, vref(lp, j), c->spill_base, dw);
      if (c->spill_flat[at + j])
         continue;
      emit_spill_ld(c, vref(la, j), c->spill_a, dw);
      emit_spill_ld(c, vref(lb, j), c->spill_b, dw);
   }
   struct sgx_ins *w = ins_alloc(c, SGX_INS_ALU, SGX_OP_WDF);
   w->ndst = 0;
   emit(c, w);
   v->kind = VAL_V;
   v->n = lp;
   v->comp = 0;
   if (!smooth)
      return;
   unsigned r = new_vreg(c, nc);
   for (unsigned j = 0; j < nc; j++) {
      struct sgx_ref vp = vref(lp, j), np = vp;
      np.neg = 1;
      if (c->spill_flat[at + j]) {
         struct sgx_ref d[4] = {vref(r, j)}, ss[1][4] = {{vp}};
         emit_runs(c, SGX_OP_MOV, 1, d, 1, ss, &NOF, 0);
         continue;
      }
      struct sgx_ref da = vref(new_vreg(c, 1), 0), db = vref(new_vreg(c, 1), 0),
                     t = vref(new_vreg(c, 1), 0);
      emit_fmad(c, da, vref(la, j), cref(52), np);
      emit_fmad(c, db, vref(lb, j), cref(52), np);
      emit_fmad(c, t, ref(SGX_F_PA, ov + 1), da, vp);
      emit_fmad(c, vref(r, j), ref(SGX_F_PA, ov + 2), db, t);
   }
   v->n = r;
}

/* p0 = (the slot address is 0): the memory ops that follow are (!p0) */
static void
group_guard(struct sgx_ctx *c)
{
   struct sgx_ref k = vref(c->group_k_reg, 0);
   emit_test(c, 0, k, k, 0x30, 20);
}

/* the instance's slot and its group's first (group_own, group_base): made
 * once, at the program's start, where every instance clears its own slot,
 * the invalid ones too, so those read 0 */
static void
group_slots(struct sgx_ctx *c)
{
   const struct sgx_compile_options *o = c->opts;

   if (c->group_own >= 0)
      return;
   struct list_head *last = c->ins.prev;
   unsigned s = new_vreg(c, 1), q = new_vreg(c, 1), z = new_vreg(c, 1);
   c->group_own = new_vreg(c, 1);
   c->group_base = new_vreg(c, 1);
   c->group_k_reg = new_vreg(c, 1);
   c->const_used[o->group_k] = 1;
   struct sgx_ref kd[4] = {vref(c->group_k_reg, 0)},
                  ks[1][4] = {{ref(SGX_F_U, o->group_k)}};
   emit_runs(c, SGX_OP_MOV, 1, kd, 1, ks, &NOF, 0);
   emit_bw(c, SGX_OP_SHL, vref(s, 0), vref(emit_instance_key(c), 0),
           ref(SGX_F_K, 2), false);
   emit_bw(c, SGX_OP_AND, vref(q, 0), vref(s, 0), ref(SGX_F_K, ~15u),
           false);
   emit_ima32(c, vref(c->group_own, 0), vref(s, 0), ref(SGX_F_K, 1),
              vref(c->group_k_reg, 0), 0);
   emit_ima32(c, vref(c->group_base, 0), vref(q, 0), ref(SGX_F_K, 1),
              vref(c->group_k_reg, 0), 0);
   struct sgx_ref zd[4] = {vref(z, 0)}, zs[1][4] = {{ref(SGX_F_K, 0)}};
   emit_runs(c, SGX_OP_MOV, 1, zd, 1, zs, &NOF, 0);
   group_guard(c);
   struct sgx_ins *st = ins_alloc(c, SGX_INS_ALU, SGX_OP_ST);
   st->nops = 3;
   st->ndst = 0;
   st->pred = 5;
   st->op[0] = vref(c->group_own, 0);
   st->op[1] = ref(SGX_F_IMM, 0);
   st->op[2] = vref(z, 0);
   emit(c, st);
   /* to the program's start, in order, all on invalid instances too */
   struct list_head moved;
   list_inithead(&moved);
   while (c->ins.prev != last) {
      struct sgx_ins *i = list_last_entry(&c->ins, struct sgx_ins, link);
      i->noskip = true;
      list_del(&i->link);
      list_add(&i->link, &moved);
   }
   list_splice(&moved, &c->ins);
}

/* Whether any of the instance's group of four has its flag (0 / ~0) set:
 * one instance decides each branch for its group (ISA.md "A divergent
 * branch"), so a loop whose instances leave at different trips runs on this
 * (sgx_nir.c quad_loop). Each instance has a dword at group_k's address +
 * 4 * its key (emit_instance_key), and its group's four are the aligned four
 * (ISA.md "Special registers"); the masks keep every access inside the
 * slots. Vertex programs only (#279). At entry every instance clears its own, the invalid ones too,
 * so those read 0; each vote stores the flag of the valid ones and reads the
 * four with skipinv clear, so whichever instance decides has them. With no
 * slots (the address 0) nothing is stored or loaded and the vote is the
 * instance's own flag: the plain break.
 *
 * The instance that decides the group's branches decides this one too: while
 * its own flag is set the answer is yes for all four, so they branch past the
 * memory. It tests a copy that only the valid instances make (skipinv) over a
 * 0 that all make, so a helper or discarded instance that decides reads 0 and
 * takes the memory vote. The copy and the test are noskip from the start, so
 * mark_helpers leaves the flag's own instructions skipinv. A loop whose four
 * run alike then shares flags once, when it ends */
static unsigned new_label(struct sgx_ctx *c);
static void emit_label(struct sgx_ctx *c, unsigned l);
static void emit_br(struct sgx_ctx *c, unsigned l, unsigned pred);

static void
emit_quad_vote_any(struct sgx_ctx *c, nir_intrinsic_instr *in,
                   struct sgx_val *v)
{
   const struct sgx_compile_options *o = c->opts;
   if (!o->group_k) {
      sgx_fail(c, "quad vote without the instance slots");
      return;
   }
   group_slots(c);
   nir_legacy_src ls = nir_legacy_chase_src(&in->src[0]);
   unsigned w = new_vreg(c, 4), t = new_vreg(c, 2), d = new_vreg(c, 1);
   struct sgx_ref f[4] = {vref(w, 0)};
   struct sgx_ref fs[1][4] = {{src_comp(c, &ls, 0)}};
   emit_runs(c, SGX_OP_MOV, 1, f, 1, fs, &NOF, 0);
   int skip = -1;
   if (!sgx_debug(c, SGX_DBG_NO_VOTE_SKIP)) {
      unsigned own = new_vreg(c, 1);
      struct sgx_ref dd[4] = {vref(d, 0)}, ds[1][4] = {{ref(SGX_F_K, ~0u)}};
      struct sgx_ref od[4] = {vref(own, 0)}, oz[1][4] = {{ref(SGX_F_K, 0)}};
      emit_runs(c, SGX_OP_MOV, 1, dd, 1, ds, &NOF, 0);
      emit_runs(c, SGX_OP_MOV, 1, od, 1, oz, &NOF, 0);
      list_last_entry(&c->ins, struct sgx_ins, link)->noskip = true;
      emit_runs(c, SGX_OP_MOV, 1, od, 1, fs, &NOF, 0);
      skip = new_label(c);
      emit_test(c, 0, od[0], od[0], 0x30, 20)->noskip = true;
      emit_br(c, skip, 5);
   }
   struct list_head *last = c->ins.prev;
   group_guard(c);
   struct sgx_ins *st = ins_alloc(c, SGX_INS_ALU, SGX_OP_ST);
   st->nops = 3;
   st->ndst = 0;
   st->pred = 5;
   st->op[0] = vref(c->group_own, 0);
   st->op[1] = ref(SGX_F_IMM, 0);
   st->op[2] = f[0];
   emit(c, st);
   /* without the slots: the own flag (w0), the rest 0 */
   for (unsigned j = 1; j < 4; j++) {
      struct sgx_ref zd[4] = {vref(w, j)}, zs[1][4] = {{ref(SGX_F_K, 0)}};
      emit_runs(c, SGX_OP_MOV, 1, zd, 1, zs, &NOF, 0);
   }
   for (unsigned j = 0; j < 4; j++) {
      struct sgx_ins *ld = ins_alloc(c, SGX_INS_ALU, SGX_OP_LD);
      ld->nops = 3;
      ld->pred = 5;
      ld->op[0] = vref(w, j);
      ld->op[1] = vref(c->group_base, 0);
      ld->op[2] = ref(SGX_F_IMM, j);
      emit(c, ld);
   }
   struct sgx_ins *wdf = ins_alloc(c, SGX_INS_ALU, SGX_OP_WDF);
   wdf->ndst = 0;
   emit(c, wdf);
   emit_bw(c, SGX_OP_OR, vref(t, 0), vref(w, 0), vref(w, 1), false);
   emit_bw(c, SGX_OP_OR, vref(t, 1), vref(w, 2), vref(w, 3), false);
   emit_bw(c, SGX_OP_OR, vref(d, 0), vref(t, 0), vref(t, 1), false);
   /* (but the store: only the valid instances' flags count) */
   list_for_each_entry_from (struct sgx_ins, i, last->next, &c->ins, link)
      i->noskip = i->form != SGX_OP_ST;
   if (skip >= 0)
      emit_label(c, skip);
   v->kind = VAL_V;
   v->n = d;
   v->comp = 0;
}

/* v as instance j of the instance's group of four has it (quad_broadcast,
 * j a constant): each stores its own in its slot and loads the group's j-th,
 * with skipinv clear so the invalid ones read the same.  A vertex program's
 * sample with its state in temporaries reads one instance's state for the
 * group (sgx_program.c lower_tex_array), so its group's four states are
 * made known to all four.  With no slots, the instance's own value */
static void
emit_quad_broadcast(struct sgx_ctx *c, nir_intrinsic_instr *in,
                    struct sgx_val *v)
{
   if (!nir_src_is_const(in->src[1]) || in->def.num_components != 1 ||
       in->def.bit_size != 32) {
      sgx_fail(c, "quad broadcast of other than a 32-bit scalar");
      return;
   }
   unsigned j = nir_src_as_uint(in->src[1]) & 3;
   nir_legacy_src ls = nir_legacy_chase_src(&in->src[0]);
   unsigned d = new_vreg(c, 1);
   struct sgx_ref dd[4] = {vref(d, 0)}, ds[1][4] = {{src_comp(c, &ls, 0)}};
   emit_runs(c, SGX_OP_MOV, 1, dd, 1, ds, &NOF, 0);
   v->kind = VAL_V;
   v->n = d;
   v->comp = 0;
   if (!c->opts->group_k)
      return;
   group_slots(c);
   struct list_head *last = c->ins.prev;
   group_guard(c);
   struct sgx_ins *st = ins_alloc(c, SGX_INS_ALU, SGX_OP_ST);
   st->nops = 3;
   st->ndst = 0;
   st->pred = 5;
   st->op[0] = vref(c->group_own, 0);
   st->op[1] = ref(SGX_F_IMM, 0);
   st->op[2] = vref(d, 0);
   emit(c, st);
   struct sgx_ins *ld = ins_alloc(c, SGX_INS_ALU, SGX_OP_LD);
   ld->nops = 3;
   ld->pred = 5;
   ld->op[0] = vref(d, 0);
   ld->op[1] = vref(c->group_base, 0);
   ld->op[2] = ref(SGX_F_IMM, j);
   emit(c, ld);
   struct sgx_ins *wdf = ins_alloc(c, SGX_INS_ALU, SGX_OP_WDF);
   wdf->ndst = 0;
   emit(c, wdf);
   /* (but the store: only the valid instances' values count) */
   list_for_each_entry_from (struct sgx_ins, i, last->next, &c->ins, link)
      i->noskip = i->form != SGX_OP_ST;
}

static void
emit_intrinsic(struct sgx_ctx *c, nir_intrinsic_instr *in)
{
   struct sgx_val *v = nir_intrinsic_infos[in->intrinsic].has_dest
                          ? &c->vals[in->def.index]
                          : NULL;
   switch (in->intrinsic) {
   case nir_intrinsic_decl_reg: {
      unsigned n = nir_intrinsic_num_components(in) *
                   MAX2(nir_intrinsic_num_array_elems(in), 1);
      v->kind = VAL_V;
      if (_mesa_set_search(c->shadow_regs, in)) {
         v->shadow = ralloc_array(c, struct sgx_ref, 4);
         for (unsigned k = 0; k < 4; k++) {
            v->shadow[k] = ref(SGX_F_K, 0);
            v->shadow[k].h16 = 1;
         }
      }
      v->n = nir_intrinsic_bit_size(in) == 16 ? new_vreg16(c, ALIGN_POT(n, 2))
                                              : new_vreg(c, n);
      return;
   }
   case nir_intrinsic_load_reg:
   case nir_intrinsic_store_reg: {
      if (in->intrinsic == nir_intrinsic_load_reg)
         return; /* chased by the users */
      /* a store whose value no instruction wrote into the register: copy */
      nir_def *val = in->src[0].ssa;
      nir_instr *p = nir_def_instr(val);
      if (val->bit_size == 16) {
         /* F16 halves: pck.f16.f16 per register, writing only the halves the
          * mask names (dmask 3 low, 0xc high: the first enabled half takes
          * src1) */
         struct sgx_val *rv = &c->vals[in->src[1].ssa->index];
         nir_legacy_src ls = nir_legacy_chase_src(&in->src[0]);
         unsigned wm = nir_intrinsic_write_mask(in),
                  base = nir_intrinsic_base(in) * 4;
         if (rv->shadow) {
            for (unsigned k = 0; k < 4; k++)
               if (wm >> k & 1)
                  rv->shadow[k] = src_comp(c, &ls, k);
            return;
         }
         /* the second pair reading the first after it was written (r = r.yzwx
          * in a loop): read the first pair from a copy */
         struct sgx_ref sr[4];
         for (unsigned k = 0; k < 4; k++)
            sr[k] = (wm >> k & 1) ? src_comp(c, &ls, k) : ref(SGX_F_IMM, 0);
         struct sgx_ref first = href(rv->n, base);
         if ((wm & 3) && (wm & 0xc) &&
             (same_vreg_reg(&sr[2], &first) || same_vreg_reg(&sr[3], &first))) {
            unsigned t = new_vreg16(c, 2);
            struct sgx_ins *pk = ins_alloc(c, SGX_INS_ALU, SGX_OP_PCK_F16_F16);
            pk->nops = 3;
            pk->op[0] = href(t, 0);
            pk->op[1] = href(rv->n, base);
            pk->op[2] = href(rv->n, base + 1);
            add(c, pk);
            for (unsigned k = 2; k < 4; k++)
               if (same_vreg_reg(&sr[k], &first))
                  sr[k].n = t, sr[k].comp -= base;
         }
         for (unsigned pr = 0; pr < 2; pr++) {
            unsigned m = wm >> (2 * pr) & 3;
            if (!m)
               continue;
            struct sgx_ins *pk = ins_alloc(c, SGX_INS_ALU, SGX_OP_PCK_F16_F16);
            pk->nops = 3;
            pk->op[0] = href(rv->n, base + 2 * pr);
            struct sgx_ref lo = sr[2 * pr], hi = sr[2 * pr + 1];
            if (m & 1)
               lo = store_h(c, lo);
            if (m & 2)
               hi = store_h(c, hi);
            pk->op[1] = m == 2 ? hi : lo;
            pk->op[2] = m == 3 ? hi : ref(SGX_F_IMM, 0);
            pk->op[1].neg = pk->op[1].abs = pk->op[2].neg = pk->op[2].abs = 0;
            if (m != 3)
               fld(pk, SGX_FLD_DMASK, m == 1 ? 3 : 0xc);
            add(c, pk);
         }
         return;
      }
      if (p->type == nir_instr_type_alu || p->type == nir_instr_type_tex) {
         nir_legacy_dest ld = p->type == nir_instr_type_alu
                                 ? nir_legacy_chase_alu_dest(val).dest
                                 : nir_legacy_chase_dest(val);
         /* (only when it really wrote the register: a texture's unpack and
          * the aliasing paths leave the value somewhere of its own, dEQP
          * random all_features.5's texture2DProj color) */
         if (!ld.is_ssa && c->vals[val->index].kind == VAL_NONE)
            return;
      }
      if (p->type == nir_instr_type_intrinsic &&
          nir_instr_as_intrinsic(p)->intrinsic == nir_intrinsic_load_reg) {
         /* reg to reg */
      }
      struct sgx_val *r = &c->vals[in->src[1].ssa->index];
      copy_out(c, vref(r->n, nir_intrinsic_base(in) * 4), &in->src[0],
               nir_intrinsic_write_mask(in));
      return;
   }
   case nir_intrinsic_load_uniform: {
      if (!nir_src_is_const(in->src[0])) {
         /* a[i]: pck.s16.f32 t, offset; ima16.sgn idx1, t, #1, #<SA of the
          * array>; then each component from sa[idx1 + j] */
         unsigned k = nir_intrinsic_base(in), range = nir_intrinsic_range(in);
         for (unsigned j = 0; j < range && k + j < ARRAY_SIZE(c->const_used);
              j++)
            c->const_used[k + j] = 1;
         unsigned a = 0;
         while (a < c->n_ix_arr && c->ix_arr[a].k != k)
            a++;
         if (a == ARRAY_SIZE(c->ix_arr)) {
            sgx_fail(c, "too many indexed uniform arrays");
            return;
         }
         c->ix_arr[a].k = k;
         c->ix_arr[a].range =
            MAX2(a < c->n_ix_arr ? c->ix_arr[a].range : 0, range);
         c->n_ix_arr = MAX2(c->n_ix_arr, a + 1);
         nir_legacy_src lo = nir_legacy_chase_src(&in->src[0]);
         unsigned t = new_vreg(c, 1);
         struct sgx_ref off = src_comp(c, &lo, 0);
         /* with native integers the offset is an integer (gl_VertexID, an
          * int uniform), not the float nir_lower_int_to_float leaves: to a
          * float first, so the pck below (and mem_index's clamp, which
          * reads the pck's source as a float) see what they always have */
         if (c->opts->native_integers) {
            struct sgx_ref f = vref(new_vreg(c, 1), 0);
            emit_i2f(c, f, off, true);
            off = f;
         }
         struct sgx_ins *pk = ins_alloc(c, SGX_INS_ALU, SGX_OP_PCK_S16_F32);
         pk->nops = 3;
         pk->op[0] = vref(t, 0);
         pk->op[1] = off;
         pk->op[2] = ref(SGX_F_IMM, 0);
         fld(pk, SGX_FLD_DMASK, 3);
         emit(c, pk);
         struct sgx_ins *ix = ins_alloc(c, SGX_INS_ALU, SGX_OP_IMA16);
         ix->nops = 4;
         ix->op[0] = ref(SGX_F_IDX, 1);
         ix->op[1] = vref(t, 0);
         ix->op[2] = ref(SGX_F_IMM, 1);
         ix->op[3] = ref(SGX_F_USLOT, k);
         fld(ix, SGX_FLD_SGN, 1);
         fld(ix, SGX_FLD_F1, 1);
         fld(ix, SGX_FLD_F2, 1);
         add(c, ix);
         unsigned w = new_vreg(c, in->def.num_components);
         for (unsigned j = 0; j < in->def.num_components; j++) {
            struct sgx_ins *m = ins_alloc(c, SGX_INS_ALU, SGX_OP_MOV);
            m->nops = 2;
            m->op[0] = vref(w, j);
            m->op[1] = ref(SGX_F_IXSA, j);
            add(c, m);
         }
         v->kind = VAL_V;
         v->n = w;
         v->comp = 0;
         return;
      }
      v->kind = VAL_U;
      /* (nir_lower_int_to_float has turned the offset into a float) */
      uint32_t off = nir_src_as_uint(in->src[0]);
      if (off >= 0x10000)
         off = (uint32_t)uif(off);
      v->n = nir_intrinsic_base(in) + off;
      if (v->n + in->def.num_components > SGX_MAX_CONST_K) {
         sgx_fail(c, "constant %u past the constant space", v->n);
         return;
      }
      if (v->n < ARRAY_SIZE(c->const_fmt) && c->const_fmt[v->n] == 3) {
         /* C10 in SA (a lowp vector): to F16 with
          * pck.f16.c10 [scale], channel n at bits 10n holds constant
          * k + 2 - n */
         unsigned k = v->n, nc = 0;
         while (nc < in->def.num_components && nc < 3 &&
                c->const_fmt[k + nc] == 3)
            c->const_used[k + nc++] = 1;
         unsigned t = new_vreg16(c, 4);
         struct sgx_ref r[4] = {0};
         for (unsigned p = 0; p < (nc + 1) / 2; p++) {
            struct sgx_ins *i = ins_alloc(c, SGX_INS_ALU, SGX_OP_PCK_F16_C10);
            i->nops = 3;
            i->op[0] = href(t, 2 * p);
            i->op[1] = ref(SGX_F_U, k + 2 * p);
            i->op[1].lane = 2 - 2 * p;
            if (2 * p + 1 < nc) {
               i->op[2] = ref(SGX_F_U, k + 2 * p + 1);
               i->op[2].lane = 1 - 2 * p;
            } else {
               i->op[2] = ref(SGX_F_IMM, 0);
               fld(i, SGX_FLD_DMASK, 3);
            }
            fld(i, SGX_FLD_SCALE, 1);
            add(c, i);
         }
         for (unsigned j = 0; j < in->def.num_components; j++)
            r[j] = j < nc ? href(t, j) : ref(SGX_F_K, 0);
         set_refs(c, &in->def, r, in->def.num_components);
      }
      if (v->n + in->def.num_components > ARRAY_SIZE(c->const_used))
         sgx_fail(c, "uniform constant %u out of range", v->n);
      return;
   }
   case nir_intrinsic_load_input:
   case nir_intrinsic_load_interpolated_input: {
      if (c->stage == MESA_SHADER_FRAGMENT &&
          nir_intrinsic_io_semantics(in).location == VARYING_SLOT_FACE) {
         front_face(c, v, &in->def);
         return;
      }
      nir_src *off =
         &in->src[in->intrinsic == nir_intrinsic_load_input ? 0 : 1];
      if (!nir_src_is_const(*off)) {
         sgx_fail(c, "indirect input load");
         return;
      }
      uint32_t o = nir_src_as_uint(*off);
      unsigned slot = nir_intrinsic_io_semantics(in).location +
                      (o >= 0x10000 ? (uint32_t)uif(o) : o);
      unsigned at = slot * 4 + nir_intrinsic_component(in);
      if (c->stage == MESA_SHADER_FRAGMENT && at < SGX_SPILL_OV_AT &&
          c->spill_dw[at] >= 0) {
         emit_spill_load(c, in, at, v);
         return;
      }
      int r = at < ARRAY_SIZE(c->in_reg) ? c->in_reg[at] : -1;
      for (unsigned j = 1; j < in->def.num_components; j++)
         if (r >= 0 && (at + j >= ARRAY_SIZE(c->in_reg) ||
                        c->in_reg[at + j] != r + (int)j))
            r = -1;
      if (r < 0) {
         sgx_fail(c, "input %u.%u has no register", slot,
                  nir_intrinsic_component(in));
         return;
      }
      if (c->stage == MESA_SHADER_VERTEX &&
          r / 4 < ARRAY_SIZE(c->opts->vtx_fmt) && c->opts->vtx_fmt[r / 4]) {
         vtx_unpack(c, in, r, c->opts->vtx_fmt[r / 4]);
         return;
      }
      bool isgn = false;
      bool ifloat = c->stage == MESA_SHADER_FRAGMENT &&
                    sgx_int_as_float(c->nir,
                                     nir_intrinsic_io_semantics(in).location,
                                     &isgn);
      if (r & SGX_IN_U8) {
         color_unpack(c, in, r & ~SGX_IN_U8);
         return;
      }
      if (c->stage == MESA_SHADER_FRAGMENT && c->in_hi[at] >= 0) {
         /* an integer varying: the halves, rounded and joined */
         unsigned w = new_vreg(c, in->def.num_components);
         for (unsigned j = 0; j < in->def.num_components; j++)
            emit_pck(c, SGX_OP_PCK_U16_F32, vref(w, j),
                     ref(SGX_F_PA, c->in_reg[at + j]),
                     ref(SGX_F_PA, c->in_hi[at + j]), &NOF);
         v->kind = VAL_V;
         v->n = w;
         v->comp = 0;
         return;
      }
      v->kind = VAL_PA;
      v->n = r;
      if (r & SGX_IN_HALF) {
         /* iterated as F16: component j in half (2 * pa + comp) + j */
         struct sgx_ref hr[4] = {0};
         for (unsigned j = 0; j < in->def.num_components; j++) {
            hr[j] = ref(SGX_F_PA, (r & ~SGX_IN_HALF) + j);
            hr[j].h16 = 1;
         }
         set_refs(c, &in->def, hr, in->def.num_components);
      } else if (ifloat) {
         /* the F32 dword holds the whole number exactly: convert once,
          * before any integer ALU reads it */
         unsigned w = new_vreg(c, in->def.num_components);
         for (unsigned j = 0; j < in->def.num_components; j++)
            emit_f2i(c, vref(w, j), ref(SGX_F_PA, r + j), isgn);
         v->kind = VAL_V;
         v->n = w;
         v->comp = 0;
      }
      return;
   }
   case nir_intrinsic_load_front_face:
      front_face(c, v, &in->def);
      return;
   case nir_intrinsic_quad_vote_any:
      emit_quad_vote_any(c, in, v);
      return;
   case nir_intrinsic_quad_broadcast:
      emit_quad_broadcast(c, in, v);
      return;
   case nir_intrinsic_load_ubo:
      emit_load_ubo(c, in, v);
      return;
   case nir_intrinsic_load_global_constant:
   case nir_intrinsic_load_global:
      emit_load_global(c, in, v);
      return;
   case nir_intrinsic_store_global:
      emit_store_global(c, in);
      return;
   case nir_intrinsic_load_output: {
      /* the tile's packed word (rt_packed), for a blend in the program;
       * an F16 pair's two halves as F32 (rt_half) */
      nir_io_semantics sem = nir_intrinsic_io_semantics(in);
      unsigned nc = c->opts->rt_half ? 2 : 1;
      if (c->stage != MESA_SHADER_FRAGMENT || !(c->opts->rt_packed & 1) ||
          (sem.location != FRAG_RESULT_DATA0 &&
           sem.location != FRAG_RESULT_COLOR) ||
          in->def.num_components != nc || in->def.bit_size != 32) {
         sgx_fail(c, "output read");
         return;
      }
      struct sgx_ref r[2] = {ref(SGX_F_O, 0)};
      if (c->opts->rt_half) {
         for (unsigned k = 0; k < 2; k++) {
            r[k] = vref(new_vreg(c, 1), 0);
            emit_pck(c, SGX_OP_PCK_F32_F16, r[k], half16(ref(SGX_F_O, 0), k),
                     ref(SGX_F_IMM, 0), &NOF);
         }
      }
      set_refs(c, &in->def, r, nc);
      return;
   }
   case nir_intrinsic_load_barycentric_pixel:
   case nir_intrinsic_load_barycentric_centroid:
      v->kind = VAL_CONST;
      v->lc = NULL;
      return;
   case nir_intrinsic_store_output: {
      unsigned slot =
         nir_intrinsic_io_semantics(in).location + nir_src_as_uint(in->src[1]);
      unsigned wmask = nir_intrinsic_write_mask(in)
                       << nir_intrinsic_component(in);
      if (c->stage == MESA_SHADER_FRAGMENT) {
         nir_io_semantics sem = nir_intrinsic_io_semantics(in);
         if (sem.location == FRAG_RESULT_DEPTH) {
            nir_legacy_src ls = nir_legacy_chase_src(&in->src[0]);
            c->depth = src_comp(c, &ls, 0);
            c->has_depth = true;
            return;
         }
         if (sem.location != FRAG_RESULT_COLOR &&
             sem.location != FRAG_RESULT_DATA0) {
            sgx_fail(c, "fragment output %u", sem.location);
            return;
         }
         c->has_color = true;
         if (in->src[0].ssa == c->color_end &&
             (c->has_color_raw || c->color_k >= 0)) {
            c->has_color_packed = !c->has_color_raw;
            return;
         }
         nir_legacy_src ls = nir_legacy_chase_src(&in->src[0]);
         for (unsigned k = 0; k < 4; k++)
            if (wmask & (1u << k))
               c->color[k] = src_comp(c, &ls, k - nir_intrinsic_component(in));
         c->color_mask |= wmask & 0xf;
         return;
      }
      /* per component: a varying the fragment shader doesn't read, or the
       * linker's default point size, has no register */
      nir_legacy_src ls = nir_legacy_chase_src(&in->src[0]);
      if (c->opts->xfb_n)
         emit_xfb(c, slot, wmask, nir_intrinsic_component(in), &ls);
      /* a varying in memory: its words to the vertex's record */
      for (unsigned k = 0;
           c->stage == MESA_SHADER_VERTEX && c->spill_base >= 0 && k < 4;
           k++) {
         int dw = slot * 4 + k < SGX_SPILL_OV_AT ? c->spill_dw[slot * 4 + k]
                                                 : -1;
         if (!(wmask & (1u << k)) || dw < 0)
            continue;
         struct sgx_ref d[4] = {vref(new_vreg(c, 1), 0)};
         struct sgx_ref ss[1][4] = {
            {src_comp(c, &ls, k - nir_intrinsic_component(in))}};
         emit_runs(c, SGX_OP_MOV, 1, d, 1, ss, &NOF, 0);
         struct sgx_ins *st = ins_alloc(c, SGX_INS_ALU, SGX_OP_ST);
         st->nops = 3;
         st->ndst = 0;
         st->op[0] = vref(c->spill_base, 0);
         st->op[1] = ref(SGX_F_IMM, dw);
         st->op[2] = d[0];
         emit(c, st);
      }
      struct sgx_ref d[4], ss[1][4];
      unsigned m = 0;
      if (slot == VARYING_SLOT_CLIP_DIST0 || slot == VARYING_SLOT_CLIP_DIST1) {
         for (unsigned k = 0; k < 4; k++)
            if (wmask & (1u << k))
               emit_clip_distance(
                  c, (slot - VARYING_SLOT_CLIP_DIST0) * 4 + k,
                  src_comp(c, &ls, k - nir_intrinsic_component(in)));
         return;
      }
      if (slot == VARYING_SLOT_PSIZ) {
         /* an f32 output, clamped to the largest point size: min(x, 511), a
          * constant at compile time */
         int r = c->out_reg[VARYING_SLOT_PSIZ * 4];
         if (r < 0)
            return;
         const uint32_t max = 0x43ff8000;
         struct sgx_ref x = const_f32(src_comp(c, &ls, 0));
         struct sgx_ref dd[4] = {ref(SGX_F_O, r)};
         if (x.file == SGX_F_K) {
            union {
               uint32_t u;
               float f;
            } v = {.u = x.n};
            struct sgx_ref ks[1][4] = {
               {ref(SGX_F_K, v.f > 511.0f ? max : x.n)}};
            emit_runs(c, SGX_OP_MOV, 1, dd, 1, ks, &NOF, 0);
         } else {
            struct sgx_ref ts[3][4] = {{x}, {x}, {ref(SGX_F_K, max)}};
            emit_clamp(c, 1, dd, ts);
         }
         return;
      }
      bool vsgn = false, vnarrow = false;
      bool ifloat = c->stage == MESA_SHADER_VERTEX &&
                    sgx_int_as_float_ex(c->nir,
                                     nir_intrinsic_io_semantics(in).location,
                                     &vsgn, &vnarrow);
      for (unsigned k = 0; k < 4; k++) {
         d[k] = ss[0][k] = ref(SGX_F_C, 48);
         int r = slot * 4 + k < ARRAY_SIZE(c->out_reg)
                    ? c->out_reg[slot * 4 + k]
                    : -1;
         if (!(wmask & (1u << k)) || r < 0)
            continue;
         struct sgx_ref x = src_comp(c, &ls, k - nir_intrinsic_component(in));
         int h = c->out_hi[slot * 4 + k];
         if (h >= 0) {
            /* an integer varying: its 16-bit halves, as floats */
            emit_pck(c, SGX_OP_PCK_F32_U16, ref(SGX_F_O, r), half16(x, false),
                     ref(SGX_F_IMM, 0), &NOF);
            emit_pck(c, SGX_OP_PCK_F32_U16, ref(SGX_F_O, h), half16(x, true),
                     ref(SGX_F_IMM, 0), &NOF);
            continue;
         }
         if (ifloat) {
            /* transform feedback above captured the original integer: only
             * the iterated o register carries the exact F32 conversion, and
             * a lowp/mediump value is its low 16 bits even after a wider
             * product (dEQP's mediump_mul_vertex) */
            struct sgx_ref f = vref(new_vreg(c, 1), 0);
            /* a highp unsigned fragment output reads the raw bits: a float
             * bitcast computed with integer ALU (unpackHalf2x16) then keeps
             * its high 16 bits instead of the lowp/mediump narrow path */
            if (vnarrow && !(c->vary && sgx_varying_bits(
                                c->vary,
                                nir_intrinsic_io_semantics(in).location)))
               emit_i2f_narrow(c, f, x, vsgn);
            else
               emit_i2f(c, f, x, vsgn);
            x = f;
         }
         d[k] = ref(SGX_F_O, r);
         ss[0][k] = x;
         m |= 1u << k;
      }
      emit_runs(c, SGX_OP_MOV, m, d, 1, ss, &NOF, 0);
      return;
   }
   case nir_intrinsic_ddx:
   case nir_intrinsic_ddx_fine:
   case nir_intrinsic_ddx_coarse:
   case nir_intrinsic_ddy:
   case nir_intrinsic_ddy_fine:
   case nir_intrinsic_ddy_coarse: {
      /* fdsx / fdsy d, x, x per component (st has already flipped dFdy's sign
       * for the target). f32 only: an F16 source is format-selected, the result
       * rounded back */
      bool y = in->intrinsic == nir_intrinsic_ddy ||
               in->intrinsic == nir_intrinsic_ddy_fine ||
               in->intrinsic == nir_intrinsic_ddy_coarse;
      nir_legacy_src ls = nir_legacy_chase_src(&in->src[0]);
      unsigned nc = in->def.num_components, w = new_vreg(c, nc);
      struct sgx_ref r[4] = {0};
      for (unsigned j = 0; j < nc; j++) {
         struct sgx_ref x = src_comp(c, &ls, j);
         struct sgx_ins *d;

         if (x.file == SGX_F_K) {
            /* a constant's derivative is 0 (and an F16 constant has no
             * format select in fdsx) */
            d = ins_alloc(c, SGX_INS_ALU, SGX_OP_MOV);
            d->nops = 2;
            d->op[0] = vref(w, j);
            d->op[1] = ref(SGX_F_K, 0);
         } else {
            d = ins_alloc(c, SGX_INS_ALU, y ? SGX_OP_FDSY : SGX_OP_FDSX);
            d->nops = 3;
            d->op[0] = vref(w, j);
            d->op[1] = d->op[2] = x;
         }
         emit(c, d);
         r[j] = in->def.bit_size == 16 ? f32_to_h(c, vref(w, j)) : vref(w, j);
      }
      if (in->def.bit_size == 16) {
         set_refs(c, &in->def, r, nc);
      } else {
         v->kind = VAL_V;
         v->n = w;
         v->comp = 0;
      }
      return;
   }
   case nir_intrinsic_terminate_if:
   case nir_intrinsic_demote_if:
      discard(c, in, true);
      return;
   case nir_intrinsic_terminate:
   case nir_intrinsic_demote:
      discard(c, in, false);
      return;
   default:
      sgx_fail(c, "unsupported intrinsic %s",
               nir_intrinsic_infos[in->intrinsic].name);
   }
}

/* ------------------------------------------------------------------------
 * control flow */

struct loop_labels {
   unsigned head, exit;
};

static unsigned
new_label(struct sgx_ctx *c)
{
   return c->n_labels++;
}

static void
emit_label(struct sgx_ctx *c, unsigned l)
{
   struct sgx_ins *i = ins_alloc(c, SGX_INS_LABEL, 0);
   i->label = l;
   i->ndst = 0;
   emit(c, i);
}

static void
emit_br(struct sgx_ctx *c, unsigned l, unsigned pred)
{
   struct sgx_ins *i = ins_alloc(c, SGX_INS_BR, SGX_OP_BR);
   i->label = l;
   i->pred = pred;
   i->ndst = 0;
   emit(c, i);
}

static void emit_tex(struct sgx_ctx *c, nir_tex_instr *tex);

/* tex(v.xy * rcp(v.w)) on a whole vec4 varying v: a non-dependent
 * projected read (the PDS iterates v.xy / v.w); the
 * divide isn't emitted.
 * The varying load behind a mov of it (or the load itself), and the swizzle */
static nir_intrinsic_instr *
varying_load(nir_src *src, const uint8_t **swz, nir_alu_instr **mov)
{
   static const uint8_t ident[4] = {0, 1, 2, 3};
   nir_instr *p = nir_def_instr(src->ssa);
   *swz = ident;
   *mov = NULL;
   if (p->type == nir_instr_type_alu && nir_instr_as_alu(p)->op == nir_op_mov) {
      *mov = nir_instr_as_alu(p);
      *swz = (*mov)->src[0].swizzle;
      p = nir_def_instr((*mov)->src[0].src.ssa);
   }
   if (p->type != nir_instr_type_intrinsic)
      return NULL;
   nir_intrinsic_instr *in = nir_instr_as_intrinsic(p);
   /* (load_input: the driver's fragment inputs are lowered without
    * interpolation intrinsics) */
   if ((in->intrinsic != nir_intrinsic_load_interpolated_input &&
        in->intrinsic != nir_intrinsic_load_input) ||
       in->def.num_components != 4 || nir_intrinsic_component(in) != 0)
      return NULL;
   return in;
}

/* a value an input load made: its value's n is the input register even when
 * an F16 iteration turned the value into half references */
static bool
is_input_load(struct sgx_ctx *c, nir_def *d)
{
   nir_instr *p = nir_def_instr(d);

   if (c->vals[d->index].kind == VAL_PA)
      return true;
   if (p->type != nir_instr_type_intrinsic)
      return false;
   nir_intrinsic_op op = nir_instr_as_intrinsic(p)->intrinsic;
   return op == nir_intrinsic_load_input ||
          op == nir_intrinsic_load_interpolated_input;
}

/* the input register a varying's iteration gives its first component: an F16
 * iteration's halves are SGX_IN_HALF | 2 * pa (sgx_nir.c assign_io) */
static unsigned
iter_reg(const struct sgx_iter *it)
{
   return it->color ? (SGX_IN_U8 | 4 * it->pa)
          : it->f16  ? (SGX_IN_HALF | 2 * it->pa)
                     : it->pa;
}

/* the PA registers an iteration fills */
static unsigned
iter_regs(const struct sgx_iter *it)
{
   return it->sample   ? (it->f16 ? 2 : 1)
          : it->color ? 1
          : it->f16    ? (it->comps + 1) / 2
                       : it->comps;
}

/* the PA register of an in_reg entry */
static unsigned
in_reg_pa(int r)
{
   return r & SGX_IN_HALF ? (r & ~SGX_IN_HALF) / 2
          : r & SGX_IN_U8 ? (r & ~SGX_IN_U8) / 4
                          : (unsigned)r;
}

/* pds_samples_alone: a set none of whose varyings anything reads but
 * non-dependent samples (the coordinate as loaded, from the set's first
 * component) needs no plain iteration: the PDS samples from the set itself.
 * Its iteration goes and the later ones move down, before anything is
 * emitted, since iterations fill PA in PDS program order (DOUTI order);
 * c->sample_set maps each such load to its set + 1 for emit_tex. A
 * projected sample (find_projected: xy and w of this load) counts too: the
 * PDS projects as it samples, through a swizzle mov or not. */
static bool
proj_use(struct sgx_ctx *c, nir_intrinsic_instr *ld, nir_src *u)
{
   nir_instr *ui = nir_src_use_instr(u);
   if (ui->type == nir_instr_type_alu) {
      /* a swizzle mov find_projected took out of the program */
      nir_alu_instr *m = nir_instr_as_alu(ui);
      if (m->op != nir_op_mov || !_mesa_set_search(c->skip, &m->instr))
         return false;
      nir_foreach_use_including_if (v, &m->def) {
         if (nir_src_is_if(v) || !proj_use(c, ld, v))
            return false;
      }
      return true;
   }
   if (ui->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *t = nir_instr_as_tex(ui);
   struct hash_entry *he = _mesa_hash_table_search(c->proj, t);
   int ci = nir_tex_instr_src_index(t, nir_tex_src_coord);
   int pi = nir_tex_instr_src_index(t, nir_tex_src_projector);
   return he && he->data == ld &&
          (u == &t->src[ci].src || u == &t->src[pi].src);
}

static bool
sample_only_load(struct sgx_ctx *c, nir_intrinsic_instr *ld, unsigned comps)
{
   bool proj = !sgx_debug(c, SGX_DBG_NO_PROJ_ALONE) && comps == 4 &&
               ld->def.num_components == 4;
   nir_foreach_use_including_if (u, &ld->def) {
      if (nir_src_is_if(u))
         return false;
      if (proj && proj_use(c, ld, u))
         continue;
      nir_instr *ui = nir_src_use_instr(u);
      if (ui->type != nir_instr_type_tex)
         return false;
      nir_tex_instr *t = nir_instr_as_tex(ui);
      int ci = nir_tex_instr_src_index(t, nir_tex_src_coord);
      /* (a sample with its state in temporaries is dependent: emit_tex; so
       * is one whose texel feeds a derivative, and so is a compare, the PDS
       * having no .pcf: its coordinate is read from the registers the plain
       * iteration fills) */
      if (t->op != nir_texop_tex ||
          (t->backend_flags & (SGX_TEX_PCF | SGX_TEX_DERIV)) ||
          ((t->backend_flags & SGX_TEX_PLANAR) && !n16_pds(c, t)) ||
          nir_tex_instr_src_index(t, nir_tex_src_comparator) >= 0 ||
          sgx_tex_own_state(t) ||
          ci < 0 || u != &t->src[ci].src ||
          nir_tex_instr_src_index(t, nir_tex_src_bias) >= 0 ||
          nir_tex_instr_src_index(t, nir_tex_src_projector) >= 0 ||
          _mesa_hash_table_search(c->proj, t) ||
          t->coord_components != ld->def.num_components ||
          t->coord_components > comps)
         return false;
   }
   return !list_is_empty(&ld->def.uses);
}

static int
input_at(nir_intrinsic_instr *in)
{
   nir_src *off = &in->src[in->intrinsic == nir_intrinsic_load_input ? 0 : 1];
   if (!nir_src_is_const(*off))
      return -1;
   uint32_t o = nir_src_as_uint(*off);
   unsigned slot = nir_intrinsic_io_semantics(in).location +
                   (o >= 0x10000 ? (uint32_t)uif(o) : o);
   return slot * 4 + nir_intrinsic_component(in);
}

static void
drop_sample_only_iters(struct sgx_ctx *c, nir_function_impl *impl)
{
   if (!c->opts->pds_samples_alone || c->stage != MESA_SHADER_FRAGMENT ||
       sgx_debug(c, SGX_DBG_KEEP_COORD_ITERS))
      return;
   for (unsigned n = 0; n < c->n_iters;) {
      struct sgx_iter *it = &c->iters[n];
      unsigned regs = iter_regs(it);
      /* (a flat set isn't one: the PDS would interpolate its coordinate) */
      if (it->sample || it->pointcoord || it->flat || it->set >= SGX_MAX_SETS) {
         n++;
         continue;
      }
      /* (sgx_ov's set: read past NIR, by the loads from memory) */
      int ovr = c->in_reg[SGX_SPILL_OV_AT];
      if (ovr >= 0 && (unsigned)ovr >= it->pa && (unsigned)ovr < it->pa + regs) {
         n++;
         continue;
      }
      /* every load of a varying in this set */
      bool ok = true, any = false;
      nir_foreach_block (b, impl) {
         nir_foreach_instr (instr, b) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            if (in->intrinsic != nir_intrinsic_load_interpolated_input &&
                in->intrinsic != nir_intrinsic_load_input)
               continue;
            int at = input_at(in);
            int r =
               at >= 0 && at < (int)ARRAY_SIZE(c->in_reg) ? c->in_reg[at] : -1;
            if (r < 0)
               continue;
            unsigned reg = in_reg_pa(r);
            if (reg < it->pa || reg >= it->pa + regs)
               continue;
            any = true;
            ok &= r == (int)iter_reg(it) && sample_only_load(c, in, it->comps);
         }
      }
      if (!ok || !any) {
         n++;
         continue;
      }
      nir_foreach_block (b, impl) {
         nir_foreach_instr (instr, b) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            if ((in->intrinsic != nir_intrinsic_load_interpolated_input &&
                 in->intrinsic != nir_intrinsic_load_input) ||
                input_at(in) < 0 ||
                c->in_reg[input_at(in)] != (int)iter_reg(it))
               continue;
            _mesa_hash_table_insert(c->sample_set, in,
                                    (void *)(uintptr_t)(it->set + 1));
            _mesa_set_add(c->skip, instr);
         }
      }
      /* the later iterations, and the inputs in them, move down */
      unsigned end = it->pa + regs;
      for (unsigned j = 0; j < ARRAY_SIZE(c->in_reg); j++) {
         int r = c->in_reg[j];
         if (r < 0)
            continue;
         if (r & SGX_IN_HALF) {
            unsigned h = r & ~SGX_IN_HALF;
            if (h / 2 >= end)
               c->in_reg[j] = SGX_IN_HALF | (h - 2 * regs);
            else if (h / 2 >= it->pa)
               c->in_reg[j] = -1;
         } else if (r & SGX_IN_U8) {
            unsigned q = r & ~SGX_IN_U8;
            if (q / 4 >= end)
               c->in_reg[j] = SGX_IN_U8 | (q - 4 * regs);
            else if (q / 4 >= it->pa)
               c->in_reg[j] = -1;
         } else if ((unsigned)r >= end) {
            c->in_reg[j] = r - regs;
         } else if ((unsigned)r >= it->pa) {
            c->in_reg[j] = -1;
         }
      }
      for (unsigned j = n + 1; j < c->n_iters; j++)
         if (c->iters[j].pa >= end)
            c->iters[j].pa -= regs;
      c->n_pa_inputs -= regs;
      memmove(it, it + 1, (c->n_iters - n - 1) * sizeof(*it));
      c->n_iters--;
   }
}

/* PDS samples alone (no coordinate iteration of their own) each placed right
 * after a plain iteration of another set, F16 ones first, so the driver can
 * merge the sample into that DOUTI (`iterate tc0; sample tc1` in one):
 * fewer DOUTIs a pixel. Iterations fill PA in list order, so
 * the input PA registers are renamed to the new order, after allocation. Not
 * when a repeat or a PA vreg would straddle a moved boundary. */
static const struct sgx_sample *
iter_sample(struct sgx_ctx *c, const struct sgx_iter *it)
{
   for (unsigned i = 0; i < c->n_samples; i++)
      if (!c->samples[i]->dependent && c->samples[i]->pa == it->pa)
         return c->samples[i];
   return NULL;
}

static bool
pa_remap_ref(struct sgx_ctx *c, struct sgx_ref *r, unsigned span,
             const int *map, bool apply)
{
   unsigned reg, regs = span;
   if (r->file == SGX_F_PA) {
      reg = r->h16 ? r->n / 2 : r->n;
   } else if (r->file == SGX_F_V) {
      struct sgx_vreg *v = sgx_vreg(c, r->n);
      if (!v->pa || v->phys < 0)
         return true;
      reg = v->phys;
      regs = MAX2(regs, v->half ? (v->size + 1) / 2 : v->size);
   } else {
      return true;
   }
   if (reg >= c->n_pa_inputs)
      return true;
   for (unsigned j = 1; j < regs && reg + j < c->n_pa_inputs; j++)
      if (map[reg + j] != map[reg] + (int)j)
         return false;
   if (!apply)
      return true;
   if (r->file == SGX_F_PA)
      r->n = r->h16 ? 2 * map[reg] + (r->n & 1) : (unsigned)map[reg];
   return true;
}

static void
interleave_samples(struct sgx_ctx *c)
{
   if (!c->opts->pds_samples_alone || c->stage != MESA_SHADER_FRAGMENT ||
       sgx_debug(c, SGX_DBG_NO_INTERLEAVE) || c->n_iters < 2 || c->n_iters > 16)
      return;
   /* partners: plain iterations of a coordinate set no other sample reads */
   int partner[16], order[16], n = 0;
   bool taken[16] = {0}, any = false;
   for (unsigned i = 0; i < c->n_iters; i++)
      partner[i] = -1;
   for (unsigned s = 0; s < c->n_iters; s++) {
      const struct sgx_iter *it = &c->iters[s];
      const struct sgx_sample *sm = it->sample ? iter_sample(c, it) : NULL;
      if (!sm || sm->coord_pa >= 0)
         continue;
      for (int f16 = 1; f16 >= 0 && partner[s] < 0; f16--) {
         for (unsigned p = 0; p < c->n_iters; p++) {
            const struct sgx_iter *pi = &c->iters[p];
            bool busy = taken[p];
            for (unsigned k = 0; k < c->n_samples && !busy; k++)
               busy |= !c->samples[k]->dependent &&
                       c->samples[k]->coord_pa == (int)pi->pa;
            if (pi->sample || pi->pointcoord || pi->color ||
                pi->set >= SGX_MAX_SETS || pi->f16 != (bool)f16 || busy)
               continue;
            partner[s] = p;
            taken[p] = true;
            any = true;
            break;
         }
      }
   }
   if (!any)
      return;
   /* the new order: each partner followed by its sample */
   for (unsigned i = 0; i < c->n_iters; i++) {
      if (c->iters[i].sample && partner[i] >= 0)
         continue;
      order[n++] = i;
      for (unsigned s = 0; s < c->n_iters; s++)
         if (partner[s] == (int)i)
            order[n++] = s;
   }
   int map[128];
   for (unsigned r = 0; r < 128; r++)
      map[r] = r;
   unsigned at = c->iters[0].pa;
   for (unsigned k = 0; k < c->n_iters; k++) {
      const struct sgx_iter *it = &c->iters[order[k]];
      for (unsigned j = 0; j < iter_regs(it) && it->pa + j < 128; j++)
         map[it->pa + j] = at + j;
      at += iter_regs(it);
   }
   /* every PA operand keeps its registers in order, or nothing moves */
   for (int apply = 0; apply < 2; apply++) {
      list_for_each_entry (struct sgx_ins, i, &c->ins, link) {
         for (unsigned k = 0; k < i->nops; k++) {
            unsigned span = i->op[k].step && i->rpt > 1 ? i->rpt : 1;
            if (i->op[k].h16)
               span = (span + 1) / 2;
            if (!pa_remap_ref(c, &i->op[k], span, map, apply))
               return;
         }
      }
      if (!apply)
         continue;
      unsigned nv = util_dynarray_num_elements(&c->vregs, struct sgx_vreg);
      for (unsigned v = 0; v < nv; v++) {
         struct sgx_vreg *r = sgx_vreg(c, v);
         if (r->pa && r->phys >= 0 && (unsigned)r->phys < c->n_pa_inputs)
            r->phys = map[r->phys];
      }
   }
   struct sgx_iter old[16];
   memcpy(old, c->iters, c->n_iters * sizeof(old[0]));
   for (unsigned i = 0; i < c->n_samples; i++) {
      struct sgx_sample *s = c->samples[i];
      if (!s->dependent)
         s->pa = map[s->pa];
      if (s->coord_pa >= 0)
         s->coord_pa = map[s->coord_pa];
   }
   for (unsigned k = 0; k < c->n_iters; k++) {
      c->iters[k] = old[order[k]];
      c->iters[k].pa = map[old[order[k]].pa];
   }
   if (c->color_pa < c->n_pa_inputs)
      c->color_pa = map[c->color_pa];
   if (c->depth_pa < c->n_pa_inputs)
      c->depth_pa = map[c->depth_pa];
}

/* a load from a flat set (sgx_iter.flat) */
static bool
flat_load(struct sgx_ctx *c, nir_intrinsic_instr *in)
{
   int at = input_at(in);
   int r = at >= 0 && at < (int)ARRAY_SIZE(c->in_reg) ? c->in_reg[at] : -1;
   if (r < 0)
      return false;
   unsigned reg = in_reg_pa(r);
   for (unsigned i = 0; i < c->n_iters; i++) {
      const struct sgx_iter *it = &c->iters[i];
      if (!it->sample && reg >= it->pa && reg < it->pa + iter_regs(it))
         return it->flat;
   }
   return false;
}

/* (not a flat varying's: the PDS would interpolate it, so the divide stays
 * in the program) */
static void
find_projected(struct sgx_ctx *c, nir_function_impl *impl)
{
   nir_foreach_block (b, impl) {
      nir_foreach_instr (instr, b) {
         if (instr->type != nir_instr_type_tex)
            continue;
         nir_tex_instr *tex = nir_instr_as_tex(instr);
         int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
         int pi = nir_tex_instr_src_index(tex, nir_tex_src_projector);
         /* (a compare is the program's sample, emit_tex: its coordinate's
          * movs must stay in the program) */
         if (ci < 0 || pi < 0 || tex->coord_components != 2 ||
             tex->op != nir_texop_tex || (tex->backend_flags & SGX_TEX_PCF) ||
             nir_tex_instr_src_index(tex, nir_tex_src_comparator) >= 0 ||
             nir_tex_instr_src_index(tex, nir_tex_src_texture_handle) >= 0 ||
             nir_tex_instr_src_index(tex, nir_tex_src_bias) >= 0)
            continue;
         const uint8_t *cs, *ps;
         nir_alu_instr *cm, *pm;
         nir_intrinsic_instr *l1 = varying_load(&tex->src[ci].src, &cs, &cm);
         nir_intrinsic_instr *l2 = varying_load(&tex->src[pi].src, &ps, &pm);
         if (!l1 || l1 != l2 || cs[0] != 0 || cs[1] != 1 || ps[0] != 3 ||
             flat_load(c, l1))
            continue;
         _mesa_hash_table_insert(c->proj, tex, l1);
         if (cm && list_is_singular(&cm->def.uses))
            _mesa_set_add(c->skip, &cm->instr);
         if (pm && list_is_singular(&pm->def.uses))
            _mesa_set_add(c->skip, &pm->instr);
      }
   }
}

/* the registers a stored value reads, through movs, vecs and load_reg (and
 * what blk stores into those registers) */
static void
regs_read(nir_def *d, nir_block *blk, struct set *regs, unsigned depth)
{
   nir_instr *p = nir_def_instr(d);
   if (depth > 16)
      return;
   if (p->type == nir_instr_type_alu &&
       nir_op_is_vec_or_mov(nir_instr_as_alu(p)->op)) {
      nir_alu_instr *a = nir_instr_as_alu(p);
      for (unsigned s = 0; s < nir_op_infos[a->op].num_inputs; s++)
         regs_read(a->src[s].src.ssa, blk, regs, depth + 1);
      return;
   }
   if (p->type != nir_instr_type_intrinsic ||
       nir_instr_as_intrinsic(p)->intrinsic != nir_intrinsic_load_reg)
      return;
   nir_def *reg = nir_instr_as_intrinsic(p)->src[0].ssa;
   if (_mesa_set_search(regs, reg))
      return;
   _mesa_set_add(regs, reg);
   nir_foreach_instr (i, blk) {
      if (i->type != nir_instr_type_intrinsic)
         continue;
      nir_intrinsic_instr *st = nir_instr_as_intrinsic(i);
      if (st->intrinsic == nir_intrinsic_store_reg && st->src[1].ssa == reg)
         regs_read(st->src[0].ssa, blk, regs, depth + 1);
   }
}

/* 16-bit registers that one block writes component by component and only
 * then reads (a vecN the vec-to-regs lowering made one): the reads become
 * aliases of what was stored, with no pck.f16.f16 into a register. Not when
 * a register the stored value reads is written before the last read (scalar
 * phis' parallel copy, r = r.yzwx: the alias would read the new value) */
static void
find_shadow_regs(struct sgx_ctx *c, nir_function_impl *impl)
{
   nir_foreach_block (b, impl) {
      nir_foreach_instr (instr, b) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *decl = nir_instr_as_intrinsic(instr);
         if (decl->intrinsic != nir_intrinsic_decl_reg ||
             nir_intrinsic_bit_size(decl) != 16 ||
             nir_intrinsic_num_array_elems(decl) ||
             nir_intrinsic_num_components(decl) > 4)
            continue;
         nir_block *blk = NULL;
         bool ok = true;
         nir_foreach_use_including_if (use, &decl->def) {
            nir_instr *u = nir_src_is_if(use) ? NULL : nir_src_use_instr(use);
            if (!u || u->type != nir_instr_type_intrinsic) {
               ok = false;
               break;
            }
            nir_intrinsic_instr *ui = nir_instr_as_intrinsic(u);
            if ((ui->intrinsic != nir_intrinsic_load_reg &&
                 ui->intrinsic != nir_intrinsic_store_reg) ||
                nir_intrinsic_base(ui) != 0 ||
                (ui->intrinsic == nir_intrinsic_store_reg &&
                 nir_intrinsic_legacy_fsat(ui)) ||
                (blk && u->block != blk)) {
               ok = false;
               break;
            }
            blk = u->block;
         }
         if (!ok || !blk)
            continue;
         /* in that block: no store after a load */
         bool loaded = false;
         struct set *srcs = _mesa_pointer_set_create(NULL);
         nir_foreach_instr (i2, blk) {
            if (i2->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *ui = nir_instr_as_intrinsic(i2);
            unsigned r = ui->intrinsic == nir_intrinsic_load_reg ? 0 : 1;
            if ((ui->intrinsic != nir_intrinsic_load_reg &&
                 ui->intrinsic != nir_intrinsic_store_reg) ||
                ui->src[r].ssa != &decl->def)
               continue;
            if (ui->intrinsic == nir_intrinsic_load_reg)
               loaded = true;
            else if (loaded)
               ok = false;
            else
               regs_read(ui->src[0].ssa, blk, srcs, 0);
         }
         /* ... and none of what it was stored from written between its
          * first store and its last load */
         bool stored = false, between = false;
         nir_instr *last_load = NULL;
         nir_foreach_instr (i2, blk) {
            if (i2->type == nir_instr_type_intrinsic &&
                nir_instr_as_intrinsic(i2)->intrinsic ==
                   nir_intrinsic_load_reg &&
                nir_instr_as_intrinsic(i2)->src[0].ssa == &decl->def)
               last_load = i2;
         }
         nir_foreach_instr (i2, blk) {
            if (i2 == last_load)
               break;
            if (i2->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *ui = nir_instr_as_intrinsic(i2);
            if (ui->intrinsic != nir_intrinsic_store_reg)
               continue;
            if (ui->src[1].ssa == &decl->def)
               stored = true;
            else if (stored && _mesa_set_search(srcs, ui->src[1].ssa))
               between = true;
         }
         _mesa_set_destroy(srcs, NULL);
         if (ok && !between)
            _mesa_set_add(c->shadow_regs, decl);
      }
   }
}

/* one terminate_if on one comparison (its only use): p1 from the test */
static void
find_discard(struct sgx_ctx *c, nir_function_impl *impl)
{
   nir_intrinsic_instr *only = NULL;
   unsigned n = 0;
   nir_foreach_block (b, impl) {
      nir_foreach_instr (instr, b) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
         if (in->intrinsic == nir_intrinsic_terminate_if ||
             in->intrinsic == nir_intrinsic_demote_if ||
             in->intrinsic == nir_intrinsic_terminate ||
             in->intrinsic == nir_intrinsic_demote) {
            n++;
            only = in;
         }
      }
   }
   if (n != 1 || (only->intrinsic != nir_intrinsic_terminate_if &&
                  only->intrinsic != nir_intrinsic_demote_if))
      return;
   nir_instr *p = nir_def_instr(only->src[0].ssa);
   if (p->type != nir_instr_type_alu ||
       !list_is_singular(&only->src[0].ssa->uses))
      return;
   nir_alu_instr *cmp = nir_instr_as_alu(p);
   if ((cmp->op != nir_op_sge && cmp->op != nir_op_slt &&
        cmp->op != nir_op_seq && cmp->op != nir_op_sne) ||
       cmp->def.num_components != 1)
      return;
   c->discard_cmp = cmp;
   _mesa_set_add(c->skip, &cmp->instr);
}

static void emit_cf_list(struct sgx_ctx *c, struct exec_list *list,
                         struct loop_labels *loop);

static void
emit_block(struct sgx_ctx *c, nir_block *b, struct loop_labels *loop)
{
   nir_foreach_instr (instr, b) {
      if (c->failed)
         return;
      if (_mesa_set_search(c->skip, instr) ||
          (c->emit_filter && !_mesa_set_search(c->emit_filter, instr)))
         continue;
      switch (instr->type) {
      case nir_instr_type_alu:
         emit_alu(c, nir_instr_as_alu(instr));
         break;
      case nir_instr_type_intrinsic:
         emit_intrinsic(c, nir_instr_as_intrinsic(instr));
         break;
      case nir_instr_type_load_const: {
         nir_load_const_instr *lc = nir_instr_as_load_const(instr);
         c->vals[lc->def.index].kind = VAL_CONST;
         c->vals[lc->def.index].lc = lc;
         break;
      }
      case nir_instr_type_undef: {
         nir_undef_instr *u = nir_instr_as_undef(instr);
         c->vals[u->def.index].kind = VAL_CONST;
         c->vals[u->def.index].lc = NULL;
         break;
      }
      case nir_instr_type_tex:
         emit_tex(c, nir_instr_as_tex(instr));
         break;
      case nir_instr_type_jump: {
         nir_jump_instr *j = nir_instr_as_jump(instr);
         if (!loop) {
            sgx_fail(c, "jump outside a loop");
            break;
         }
         if (j->type == nir_jump_break)
            emit_br(c, loop->exit, 0);
         else if (j->type == nir_jump_continue)
            emit_br(c, loop->head, 0);
         else
            sgx_fail(c, "unsupported jump");
         break;
      }
      default:
         sgx_fail(c, "unsupported instruction type %d", instr->type);
      }
   }
}

/* the inverse test of a comparison an if can branch on directly, -1 none */
static int
if_test_cond(nir_op op)
{
   switch (op) {
   case nir_op_slt:
   case nir_op_flt32:
      return SGX_ISA_TEST_COND_GE;
   case nir_op_sge:
   case nir_op_fge32:
      return SGX_ISA_TEST_COND_LT;
   case nir_op_seq:
   case nir_op_feq32:
   case nir_op_ieq32:
      return SGX_ISA_TEST_COND_NE;
   case nir_op_sne:
   case nir_op_fneu32:
   case nir_op_ine32:
      return SGX_ISA_TEST_COND_EQ;
   default:
      return -1;
   }
}

/* an if on a comparison only it reads, computed last in the block before
 * it: test.fsub.<inverse> p0, a, b, instead of a mask
 * or 1.0 / 0.0 and a test of that */
static void
find_if_compares_cf(struct sgx_ctx *c, struct exec_list *list)
{
   foreach_list_typed (nir_cf_node, node, node, list) {
      if (node->type == nir_cf_node_loop) {
         find_if_compares_cf(c, &nir_cf_node_as_loop(node)->body);
         continue;
      }
      if (node->type != nir_cf_node_if)
         continue;
      nir_if *nif = nir_cf_node_as_if(node);
      find_if_compares_cf(c, &nif->then_list);
      find_if_compares_cf(c, &nif->else_list);
      nir_def *d = nif->condition.ssa;
      nir_instr *p = nir_def_instr(d);
      nir_cf_node *prev = nir_cf_node_prev(node);
      if (p->type != nir_instr_type_alu || !prev ||
          prev->type != nir_cf_node_block ||
          nir_block_last_instr(nir_cf_node_as_block(prev)) != p ||
          !list_is_singular(&d->uses) || d->num_components != 1)
         continue;
      nir_alu_instr *cmp = nir_instr_as_alu(p);
      if (if_test_cond(cmp->op) < 0)
         continue;
      _mesa_set_add(c->skip, p);
      _mesa_hash_table_insert(c->if_cmp, nif, cmp);
   }
}

static void
find_if_compares(struct sgx_ctx *c, nir_function_impl *impl)
{
   find_if_compares_cf(c, &impl->body);
}

/* a jump in this list that leaves (or restarts) the loop around it */
static bool
has_jump(struct exec_list *list)
{
   foreach_list_typed (nir_cf_node, node, node, list) {
      if (node->type == nir_cf_node_block) {
         nir_instr *last = nir_block_last_instr(nir_cf_node_as_block(node));
         if (last && last->type == nir_instr_type_jump)
            return true;
      } else if (node->type == nir_cf_node_if) {
         nir_if *nif = nir_cf_node_as_if(node);
         if (has_jump(&nif->then_list) || has_jump(&nif->else_list))
            return true;
      }
   }
   return false;
}

/* a loop that runs once (GLSL's switch: loop { ...; break; }): its body
 * ends in a break and has no other jump */
static bool
loop_once(nir_loop *nl)
{
   nir_block *last = nir_loop_last_block(nl);
   nir_instr *j = nir_block_last_instr(last);
   if (!j || j->type != nir_instr_type_jump ||
       nir_instr_as_jump(j)->type != nir_jump_break)
      return false;
   nir_instr_remove(j);
   bool once = !has_jump(&nl->body);
   nir_instr_insert_after_block(last, j);
   return once;
}

static void
emit_cf_list(struct sgx_ctx *c, struct exec_list *list,
             struct loop_labels *loop)
{
   foreach_list_typed (nir_cf_node, node, node, list) {
      switch (node->type) {
      case nir_cf_node_block:
         emit_block(c, nir_cf_node_as_block(node), loop);
         break;
      case nir_cf_node_if: {
         nir_if *nif = nir_cf_node_as_if(node);
         nir_legacy_src ls = nir_legacy_chase_src(&nif->condition);
         unsigned l_else = new_label(c), l_end = new_label(c);
         /* p0 = (cond == 0): skip the then-side (a test mask: bitwise) */
         struct hash_entry *he = _mesa_hash_table_search(c->if_cmp, nif);
         if (he) {
            nir_alu_instr *cmp = he->data;
            bool icmp = cmp->op == nir_op_ieq32 || cmp->op == nir_op_ine32;
            emit_test(c, 0, alu_src(c, cmp, 0, 0), alu_src(c, cmp, 1, 0),
                      icmp ? SGX_ISA_TEST_ALU_XOR : SGX_ISA_TEST_ALU_FSUB,
                      if_test_cond(cmp->op));
         } else if (c->opts->native_integers ||
                    (ls.is_ssa && held_as_mask(c, ls.ssa))) {
            struct sgx_ref m = src_comp(c, &ls, 0);
            emit_test(c, 0, m, m, 0x30, 20);
         } else {
            emit_test(c, 0, src_comp(c, &ls, 0), ref(SGX_F_K, 0), 0, 20);
         }
         emit_br(c, l_else, 1);
         emit_cf_list(c, &nif->then_list, loop);
         bool has_else =
            !exec_list_is_empty(&nif->else_list) &&
            !(exec_list_length(&nif->else_list) == 1 &&
              exec_list_is_empty(
                 &nir_cf_node_as_block(
                     exec_node_data(nir_cf_node,
                                    exec_list_get_head(&nif->else_list), node))
                     ->instr_list));
         if (has_else)
            emit_br(c, l_end, 0);
         emit_label(c, l_else);
         if (has_else) {
            emit_cf_list(c, &nif->else_list, loop);
            emit_label(c, l_end);
         }
         break;
      }
      case nir_cf_node_loop: {
         nir_loop *nl = nir_cf_node_as_loop(node);
         if (c->opts->native_integers && loop_once(nl)) {
            nir_instr *brk = nir_block_last_instr(nir_loop_last_block(nl));
            _mesa_set_add(c->skip, brk);
            emit_cf_list(c, &nl->body, loop);
            break;
         }
         struct loop_labels ll = {new_label(c), new_label(c)};
         emit_label(c, ll.head);
         emit_cf_list(c, &nl->body, &ll);
         emit_br(c, ll.head, 0);
         emit_label(c, ll.exit);
         break;
      }
      default:
         sgx_fail(c, "unsupported control flow");
      }
   }
}

/* ------------------------------------------------------------------------
 * textures: a USP sample block; the finalizer writes the smp code */

/* the texel of sample s (raw: its RGBA8 register, or F16 pairs), as tex's
 * value: unpacked, or the color's bytes as they are */
static void
emit_texel(struct sgx_ctx *c, nir_tex_instr *tex, struct sgx_sample *s,
           struct sgx_ref raw)
{
   /* the byte holding channel k (zyxw for a unit in tex_bgra) */
   bool bgra = c->opts->tex_bgra >> s->sampler & 1;
#define TEXEL_LANE(k) (bgra && !((k) & 1) ? 2 - (k) : (k))
   if (tex == c->color_tex && !s->dependent) {
      /* the color is this texel: emit_color moves its bytes, so neither the
       * unpack nor the conversions to the store are emitted */
      c->has_color_raw = true;
      c->color_raw = raw;
      c->color_raw_bgra = bgra;
      for (nir_def *d = &tex->def; d != c->color_end;) {
         nir_instr *u =
            nir_src_use_instr(list_first_entry(&d->uses, nir_src, use_link));
         _mesa_set_add(c->skip, u);
         d = &nir_instr_as_alu(u)->def;
      }
      return;
   }
   if (raw_unit(c, s->sampler) && (c->opts->tex_srgb16 >> s->sampler & 1)) {
      /* a plane of a decoded sRGB copy: two unorm16 halves, each to F32
       * and scaled (sgx_lower_tex made the read 32-bit); a 16-bit norm
       * copy's snorm16 halves sign-extended (sgx_lower_tex clamps -1); an
       * F16 pair's halves to F32 (tex_f16) */
      bool sn = c->opts->tex_n16_snorm >> s->sampler & 1;
      bool f16 = c->opts->tex_f16 >> s->sampler & 1;
      struct sgx_ref r[4];
      for (unsigned k = 0; k < 2; k++) {
         if (f16) {
            r[k] = vref(new_vreg(c, 1), 0);
            emit_pck(c, SGX_OP_PCK_F32_F16, r[k], half16(raw, k),
                     ref(SGX_F_IMM, 0), &NOF);
            continue;
         }
         struct sgx_ref t = vref(new_vreg(c, 1), 0);
         r[k] = vref(new_vreg(c, 1), 0);
         emit_pck(c, sn ? SGX_OP_PCK_F32_S16 : SGX_OP_PCK_F32_U16, t,
                  half16(raw, k), ref(SGX_F_IMM, 0), &NOF);
         emit_fmad(c, r[k], t,
                   ref(SGX_F_K, sn ? 0x38000100   /* 1 / 32767 */
                                   : 0x37800080), /* 1 / 65535 */
                   ref(SGX_F_K, 0));
      }
      r[2] = r[0];
      r[3] = r[1];
      set_refs(c, &tex->def, r, 4);
      return;
   }
   if (s->pcf) {
      /* the compare's result: one F32 in the register, GL's sample being
       * (r, 0, 0, 1) (the driver's lower_shadow_sample expands anything the
       * view's swizzle says differently, before this) */
      struct sgx_ref r[4] = {raw, ref(SGX_F_K, 0), ref(SGX_F_K, 0),
                             ref(SGX_F_K, 0x3f800000)};

      if (tex->def.bit_size == 16) {
         /* (the F32 result to F16, as a raw unit's below) */
         unsigned t = new_vreg16(c, 2);
         struct sgx_ins *pk = ins_alloc(c, SGX_INS_ALU, SGX_OP_PCK_F16_F32);
         pk->nops = 3;
         pk->op[0] = href(t, 0);
         pk->op[1] = raw;
         pk->op[2] = raw;
         emit(c, pk);
         r[0] = href(t, 0);
         for (unsigned k = 1; k < 4; k++) {
            r[k].h16 = 1;
            if (k == 3)
               r[k].n = 0x3c00;
         }
      }
      set_refs(c, &tex->def, r, 4);
      return;
   }
   if (raw_unit(c, s->sampler)) {
      /* one F32 value in the register, read as the first channel alone
       * (lower_f32_texel) */
      struct sgx_ref r[4];
      if (tex->def.bit_size == 32) {
         r[0] = raw;
      } else {
         unsigned t = new_vreg16(c, 2);
         struct sgx_ins *pk = ins_alloc(c, SGX_INS_ALU, SGX_OP_PCK_F16_F32);
         pk->nops = 3;
         pk->op[0] = href(t, 0);
         pk->op[1] = raw;
         pk->op[2] = raw;
         emit(c, pk);
         r[0] = href(t, 0);
      }
      r[1] = r[2] = r[3] = r[0];
      set_refs(c, &tex->def, r, 4);
      return;
   }
   /* only the channels something reads (glamor's glyphs: alpha alone) */
   unsigned read = nir_def_components_read(&tex->def);
   if (s->f16_return) {
      /* returned as F16 pairs in RGBA order, whatever the texel's byte
       * order (the TAG converts by channel, seen with T1 0x0c; checked on
       * hardware for a dependent smp): the channels are the halves
       * themselves */
      struct sgx_ref hr[4];
      for (unsigned k = 0; k < 4; k++) {
         if (s->dependent) {
            hr[k] = raw;
            hr[k].comp = k;
         } else {
            hr[k] = ref(SGX_F_PA, 2 * s->pa + k);
            hr[k].h16 = 1;
         }
      }
      set_refs(c, &tex->def, hr, 4);
      return;
   }
   if (tex->def.bit_size == 16) {
      /* to F16, two channels per instruction: the finalizer's own unpack */
      unsigned w = new_vreg16(c, 4);
      c->vals[tex->def.index].kind = VAL_V;
      c->vals[tex->def.index].n = w;
      c->vals[tex->def.index].comp = 0;
      for (unsigned p = 0; p < 2; p++) {
         if (!(read >> (2 * p) & 3))
            continue;
         struct sgx_ins *pk = ins_alloc(c, SGX_INS_ALU, SGX_OP_PCK_F16_U8);
         pk->nops = 3;
         pk->op[0] = href(w, 2 * p);
         pk->op[1] = raw;
         pk->op[1].lane = TEXEL_LANE(2 * p);
         pk->op[2] = raw;
         pk->op[2].lane = TEXEL_LANE(2 * p + 1);
         fld(pk, SGX_FLD_SCALE, 1);
         emit(c, pk);
      }
      return;
   }
   nir_alu_type base = nir_alu_type_get_base_type(tex->dest_type);
   if (base == nir_type_int || base == nir_type_uint) {
      /* an integer texel (RGBA8UI / RGBA8I): its bytes, zero- or
       * sign-extended */
      unsigned w = new_vreg(c, 4);
      c->vals[tex->def.index].kind = VAL_V;
      c->vals[tex->def.index].n = w;
      c->vals[tex->def.index].comp = 0;
      for (unsigned k = 0; k < 4; k++) {
         if (!(read >> k & 1))
            continue;
         unsigned by = TEXEL_LANE(k);
         struct sgx_ref d = vref(w, k), t = vref(new_vreg(c, 1), 0);
         if (base == nir_type_int) {
            emit_bw(c, SGX_OP_SHL, t, raw, ref(SGX_F_K, 24 - 8 * by), false);
            emit_bw(c, SGX_OP_ASR, d, t, ref(SGX_F_K, 24), false);
         } else if (by == 3) {
            emit_bw(c, SGX_OP_SHR, d, raw, ref(SGX_F_K, 24), false);
         } else {
            if (by)
               emit_bw(c, SGX_OP_SHR, t, raw, ref(SGX_F_K, 8 * by), false);
            emit_bw(c, SGX_OP_AND, d, by ? t : raw, ref(SGX_F_K, 0xff),
                    false);
         }
      }
      return;
   }
   /* the texel: RGBA8, channel n in byte n (swizzle xyzw); to F32 */
   unsigned w = new_vreg(c, 4);
   c->vals[tex->def.index].kind = VAL_V;
   c->vals[tex->def.index].n = w;
   c->vals[tex->def.index].comp = 0;
   for (unsigned k = 0; k < 4; k++) {
      if (!(read >> k & 1))
         continue;
      struct sgx_ins *p = ins_alloc(c, SGX_INS_ALU, SGX_OP_PCK_F32_U8);
      p->nops = 3;
      p->op[0] = vref(w, k);
      p->op[1] = raw;
      p->op[1].lane = TEXEL_LANE(k);
      p->op[2] = ref(SGX_F_IMM, 0);
      fld(p, SGX_FLD_SCALE, 1);
      emit(c, p);
   }
#undef TEXEL_LANE
}

static void
emit_tex(struct sgx_ctx *c, nir_tex_instr *tex)
{
   bool vertex = c->stage == MESA_SHADER_VERTEX;
   if ((!vertex && c->stage != MESA_SHADER_FRAGMENT) ||
       (vertex && !c->opts->native_integers) ||
       c->n_samples >= ARRAY_SIZE(c->samples) ||
       c->n_iters >= ARRAY_SIZE(c->iters)) {
      sgx_fail(c, "texture sampling here is not supported yet");
      return;
   }
   int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   /* a bias or an explicit LOD: smp's lod source */
   int bi = nir_tex_instr_src_index(tex, tex->op == nir_texop_txl
                                            ? nir_tex_src_lod
                                            : nir_tex_src_bias);
   int pi = nir_tex_instr_src_index(tex, nir_tex_src_projector);
   /* gradients: a 2D sample's (sgx_txd_lowered) */
   bool grad = tex->op == nir_texop_txd;
   if ((tex->op != nir_texop_tex && tex->op != nir_texop_txb &&
        tex->op != nir_texop_txl && !grad) ||
       (grad && (vertex || tex->sampler_dim != GLSL_SAMPLER_DIM_2D)) ||
       (vertex && tex->op == nir_texop_txb) || ci < 0) {
      sgx_fail(c, "texture op %d", tex->op);
      return;
   }
   struct hash_entry *seen = _mesa_hash_table_search(c->tex_sample, tex);
   if (seen && !((struct sgx_sample *)seen->data)->dependent) {
      /* phase 1 of a split program: the PDS sampled it once for both */
      struct sgx_sample *ps = seen->data;
      emit_texel(c, tex, ps, ref(SGX_F_PA, ps->pa));
      return;
   }
   /* (a compare sample is the sampler's: smp .pcf, the driver's lower_shadow
    * marking it SGX_TEX_PCF and its reference the coordinate's last
    * component.  Anything else is the driver's to lower) */
   if ((tex->is_shadow ||
        nir_tex_instr_src_index(tex, nir_tex_src_comparator) >= 0) &&
       !(tex->backend_flags & SGX_TEX_PCF)) {
      sgx_fail(c, "shadow sampler not lowered");
      return;
   }
   /* a 2D array sample the driver didn't lower (sgx_program.c
    * lower_tex_array): smp has no layer field and would read the first
    * layer's texels for every layer, so refuse it rather than draw it */
   if (tex->is_array) {
      sgx_fail(c, "array sample not lowered");
      return;
   }
   struct sgx_sample *s = rzalloc(c, struct sgx_sample);
   s->id = c->n_samples;
   /* smp's 3D dimension takes cube maps and volumes, the texture state
    * telling them apart */
   s->dim = tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE ||
                  tex->sampler_dim == GLSL_SAMPLER_DIM_3D
               ? 3
               : 2;
   s->coord_pa = -1;
   s->sampler = tex->texture_index;
   s->fetch = tex->backend_flags & SGX_TEX_FETCH;
   s->pcf = tex->backend_flags & SGX_TEX_PCF;
   /* (a tex_n16_pds plane the PDS may make, as any plain read) */
   bool planar = (tex->backend_flags & SGX_TEX_PLANAR) && !n16_pds(c, tex);
   s->plane = tex->backend_flags >> SGX_TEX_PLANE_SHIFT & 3;
   /* the texture state as a value of the program's (a 2D array layer's
    * address): a dependent sample whose state is in temporaries */
   int hi = nir_tex_instr_src_index(tex, nir_tex_src_texture_handle);
   if (hi >= 0 && (tex->src[hi].src.ssa->num_components != 4 ||
                   tex->src[hi].src.ssa->bit_size != 32)) {
      sgx_fail(c, "texture state source not 4 words");
      return;
   }
   /* non-dependent: the coordinate is (the start of) a varying the PDS
    * iterates, no bias; the PDS then samples and leaves the texel in pa */
   nir_legacy_src ls = nir_legacy_chase_src(&tex->src[ci].src);
   unsigned ncoord = tex->coord_components;
   /* a compare's reference: the coordinate's last component (TEX.md 15: the
    * third of a 2-D sample, r10 for r8-r10), divided by a projector with
    * the rest of it below */
   int mi = s->pcf ? nir_tex_instr_src_index(tex, nir_tex_src_comparator) : -1;
   if (s->pcf && mi < 0) {
      sgx_fail(c, "compare sample without a reference");
      return;
   }
   if (mi >= 0)
      ncoord++;
   s->dependent = true;
   struct hash_entry *he = _mesa_hash_table_search(c->proj, tex);
   struct hash_entry *ss =
      ls.is_ssa ? _mesa_hash_table_search(c->sample_set, nir_def_instr(ls.ssa))
                : NULL;
   if (he && !ss)
      ss = _mesa_hash_table_search(c->sample_set, he->data);
   if (planar || hi >= 0 || (tex->backend_flags & SGX_TEX_DERIV))
      ss = he = NULL;
   /* (a compare sample is the program's: the PDS has no .pcf) */
   if (s->pcf) {
      ss = he = NULL;
      s->dependent = true;
   }
   if (ss) {
      /* a set only samples read: no plain iteration (drop_sample_only_iters) */
      s->dependent = false;
      s->proj = he != NULL;
      s->set = (uintptr_t)ss->data - 1;
   } else if (he) {
      nir_intrinsic_instr *load = he->data;
      unsigned pa = c->vals[load->def.index].n;
      /* (the PDS samples from the set itself, however it is iterated) */
      for (unsigned i = 0; i < c->n_iters; i++) {
         if (!c->iters[i].sample && !c->iters[i].flat &&
             iter_reg(&c->iters[i]) == pa && c->iters[i].comps == 4) {
            s->dependent = false;
            s->proj = true;
            s->set = c->iters[i].set;
            s->coord_pa = c->iters[i].pa;
         }
      }
      if (s->dependent) {
         sgx_fail(c, "projected read of a varying that isn't iterated");
         return;
      }
   } else if (!vertex && bi < 0 && pi < 0 && !planar && !grad && hi < 0 &&
              !s->pcf && !(!c->core->pds_sample_3d && s->dim == 3) &&
              !(tex->backend_flags & SGX_TEX_DERIV) &&
              !c->opts->no_pds_samples) {
      /* (the SGX530's PDS hands a sample two coordinates: a cube or a
       * volume is an smp; a compare is the program's, the PDS has no
       * .pcf) */
      /* (a whole varying, or its first components; directly or through a
       * mov that takes its first components in order) */
      int pa = -1;
      const uint8_t *cs;
      nir_alu_instr *cm;
      nir_intrinsic_instr *l;

      if (ls.is_ssa && is_input_load(c, ls.ssa))
         pa = c->vals[ls.ssa->index].n;
      else if ((l = varying_load(&tex->src[ci].src, &cs, &cm)) &&
               is_input_load(c, &l->def)) {
         bool prefix = true;

         for (unsigned j = 0; j < ncoord; j++)
            prefix &= cs[j] == j;
         if (prefix)
            pa = c->vals[l->def.index].n;
      }
      /* (an F16-iterated varying is matched by its halves' register; a
       * flat one samples from its register: the PDS would interpolate it) */
      for (unsigned i = 0; pa >= 0 && i < c->n_iters; i++) {
         if (!c->iters[i].sample && !c->iters[i].flat &&
             iter_reg(&c->iters[i]) == (unsigned)pa &&
             c->iters[i].comps >= ncoord) {
            s->dependent = false;
            s->set = c->iters[i].set;
            s->coord_pa = c->iters[i].pa;
         }
      }
   }
   c->samples[c->n_samples++] = s;
   _mesa_hash_table_insert(c->tex_sample, tex, s);
   struct sgx_ins *i = ins_alloc(c, SGX_INS_SAMPLE, 0);
   i->smp = s;
   struct sgx_ref raw, st = {0};
   if (!s->dependent) {
      /* a texel read at mediump returns F16 (f16_samples); one that is the
       * color as it is keeps RGBA8 for the byte path */
      s->f16_return = c->opts->f16_samples && tex->def.bit_size == 16 &&
                      !raw_unit(c, tex->texture_index) &&
                      tex != c->color_tex &&
                      !sgx_debug(c, SGX_DBG_NO_F16_SAMPLES);
      struct sgx_iter *it = &c->iters[c->n_iters++];
      it->sample = true;
      it->proj = s->proj;
      it->sampler = s->sampler + (s->plane ? SGX_N16_PLANE1_UNIT : 0);
      it->set = s->set;
      it->comps = 0;
      it->f16 = s->f16_return;
      it->pa = s->pa = c->n_pa_inputs;
      c->n_pa_inputs += s->f16_return ? 2 : 1;
      i->ndst = 0;
      raw = ref(SGX_F_PA, s->pa);
   } else {
      /* the smp the finalizer writes: raw texel -> a temporary; coordinate
       * in consecutive registers of one bank */
      struct sgx_ref cr[4] = {0};
      for (unsigned k = 0; k < tex->coord_components; k++)
         cr[k] = src_comp(c, &ls, k);
      if (mi >= 0) {
         /* the compare's reference, the coordinate's last component */
         nir_legacy_src lm = nir_legacy_chase_src(&tex->src[mi].src);

         cr[ncoord - 1] = src_comp(c, &lm, 0);
      }
      if (pi >= 0) {
         /* projective: no smp bit for it, divide first */
         nir_legacy_src lp = nir_legacy_chase_src(&tex->src[pi].src);
         unsigned q = new_vreg(c, 1), t = new_vreg(c, ncoord);
         struct sgx_ref qd[4] = {vref(q, 0)},
                        qs[1][4] = {{const_f32(src_comp(c, &lp, 0))}};
         emit_runs(c, SGX_OP_FRCP, 1, qd, 1, qs, &NOF, 0);
         struct sgx_ref td[4], ts[3][4];
         for (unsigned k = 0; k < 4; k++) {
            td[k] = vref(t, k);
            ts[0][k] = k < ncoord ? const_f32(cr[k]) : cref(48);
            ts[1][k] = vref(q, 0);
            ts[2][k] = ref(SGX_F_K, 0x80000000);
         }
         emit_runs(c, SGX_OP_FMAD, nir_component_mask(ncoord), td, 3, ts, &NOF,
                   0);
         for (unsigned k = 0; k < ncoord; k++)
            cr[k] = vref(t, k);
      }
      bool h16 = pi < 0 && !s->pcf;
      for (unsigned k = 0; k < ncoord; k++)
         h16 &= cr[k].h16;
      bool run = !cr[0].neg && !cr[0].abs && cr[0].file != SGX_F_K &&
                 cr[0].file != SGX_F_C;
      for (unsigned k = 1; k < ncoord; k++)
         run &= ref_next(&cr[k - 1], &cr[k]);
      if (h16) {
         /* F16 coordinates: smp .f16 (cfmt) reads them two to a
          * register */
         s->f16coord = true;
         run = ncoord <= 2 &&
               (cr[0].file == SGX_F_V || cr[0].file == SGX_F_PA) &&
               (ncoord == 1
                   ? !((cr[0].file == SGX_F_V ? cr[0].comp : cr[0].n) & 1) &&
                        !cr[0].neg && !cr[0].abs
                   : same_reg_pair(&cr[0], &cr[1]) && !cr[0].neg && !cr[0].abs);
         if (!run && ncoord == 2 && !cr[0].neg && !cr[0].abs && !cr[1].neg &&
             !cr[1].abs && (cr[0].file != SGX_F_K || cr[1].file != SGX_F_K)) {
            /* other lanes, no modifiers: packing them is the whole job */
            cr[0] = pair_reg_plain(c, cr[0], cr[1]);
         } else if (!run) {
            unsigned t = new_vreg16(c, 2 * ((ncoord + 1) / 2));
            for (unsigned p = 0; 2 * p < ncoord; p++) {
               /* x * 1 + 0 per pair: takes any lanes, modifiers, constants */
               struct sgx_ref m[3][2] = {
                  {cr[2 * p], 2 * p + 1 < ncoord ? cr[2 * p + 1] : cr[2 * p]}};
               m[1][0] = ref(SGX_F_K, 0x3c00);
               m[1][0].h16 = 1;
               m[1][1] = m[1][0];
               m[2][0] = ref(SGX_F_K, 0);
               m[2][0].h16 = 1;
               m[2][1] = m[2][0];
               fmad16(c, href(t, 2 * p), m);
            }
            cr[0] = href(t, 0);
         }
      } else if (!run) {
         unsigned t = new_vreg(c, ncoord);
         struct sgx_ref td[4], ts[2][4];
         unsigned form = SGX_OP_MOV;
         for (unsigned k = 0; k < 4; k++) {
            td[k] = vref(t, k);
            ts[0][k] = k < ncoord ? const_f32(cr[k]) : ref(SGX_F_C, 48);
            ts[1][k] = cref(48);
            if (ts[0][k].h16)
               form =
                  SGX_OP_FSUBFLR; /* F16 beside f32: widen (format select) */
         }
         emit_runs(c, form, nir_component_mask(ncoord), td,
                   form == SGX_OP_MOV ? 1 : 2, ts, &NOF, 0);
         cr[0] = vref(t, 0);
      }
      /* a mediump texel returned as F16 into two registers (the driver
       * sets the state's T3 for it): when both channel pairs are read, it
       * saves their two unpacks for one more register */
      unsigned rd = nir_def_components_read(&tex->def);
      s->f16_return = c->opts->f16_samples && c->opts->dep_f16_samples &&
                      tex->def.bit_size == 16 && hi < 0 &&
                      !raw_unit(c, tex->texture_index) &&
                      tex != c->color_tex && (rd & 3) && (rd & 12) &&
                      !sgx_debug(c, SGX_DBG_NO_DEP_F16) &&
                      !sgx_debug(c, SGX_DBG_NO_F16_SAMPLES);
      if (s->f16_return) {
         raw = href(new_vreg16(c, 4), 0);
      } else {
         unsigned rv = new_vreg(c, 1);
         raw = vref(rv, 0);
      }
      /* the state's 4 words, in consecutive temporaries */
      if (hi >= 0) {
         nir_legacy_src lh = nir_legacy_chase_src(&tex->src[hi].src);
         unsigned t = new_vreg(c, 4);
         struct sgx_ref td[4], ts[1][4];
         for (unsigned k = 0; k < 4; k++) {
            td[k] = vref(t, k);
            ts[0][k] = src_comp(c, &lh, k);
         }
         emit_runs(c, SGX_OP_MOV, 0xf, td, 1, ts, &NOF, 0);
         st = vref(t, 0);
         s->state_reg = true;
      }
      i->ndst = 1;
      i->nops = 2;
      i->op[0] = raw;
      i->op[1] = cr[0];
      i->rpt = s->f16coord ? (ncoord + 1) / 2
                           : ncoord; /* the coordinate's registers are read */
      if (bi >= 0) {
         nir_legacy_src lb = nir_legacy_chase_src(&tex->src[bi].src);
         s->lod = tex->op == nir_texop_txl ? 2 : 1;
         i->op[2] = const_f32(src_comp(c, &lb, 0));
         i->op[2].step = 0;
         i->nops = 3;
      } else if (grad) {
         /* LOD mode 3: four registers from src2, ds/dx, ds/dy, dt/dx,
          * dt/dy (hardware: hwt_grad, the LOD of each pair's length; which
          * of x and y is first doesn't show in it) */
         int xi = nir_tex_instr_src_index(tex, nir_tex_src_ddx),
             yi = nir_tex_instr_src_index(tex, nir_tex_src_ddy);
         nir_legacy_src lx = nir_legacy_chase_src(&tex->src[xi].src),
                        ly = nir_legacy_chase_src(&tex->src[yi].src);
         unsigned g = new_vreg(c, 4);
         struct sgx_ref gd[4], gs[2][4];
         unsigned form = SGX_OP_MOV;
         for (unsigned k = 0; k < 4; k++) {
            gd[k] = vref(g, k);
            gs[0][k] = const_f32(src_comp(c, k & 1 ? &ly : &lx, k >> 1));
            gs[1][k] = cref(48);
            if (gs[0][k].h16)
               form = SGX_OP_FSUBFLR; /* F16 beside f32: widen */
         }
         emit_runs(c, form, 0xf, gd, form == SGX_OP_MOV ? 1 : 2, gs, &NOF, 0);
         s->lod = 3;
         i->op[2] = vref(g, 0);
         i->op[2].step = 0;
         i->nops = 3;
      } else if (vertex) {
         /* no derivatives: the base level (ISA.md, vertex texture fetch) */
         s->lod = 2;
         i->op[2] = cref(48);
         i->nops = 3;
      }
      s->ins = i;
   }
   emit(c, i);
   /* a cube map's fetch (the seamless filter's taps) with its level in a
    * constant register reads other texels (on hardware: dEQP-GLES2 cube
    * filtering at level 0): the level from a temporary */
   bool lod_reg = (s->fetch || (tex->backend_flags & SGX_TEX_LOD_REG)) &&
                  tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE;
   /* the SGX545's dependent smp of a volume does not take a hardware
    * constant in its LOD slot (textureLod(s, c, 0.0) reads level 1 there; the
    * probe with a uniform LOD reads the right one): a constant explicit LOD
    * on a 3D sample is materialized into a register instead.  A 2D one reads
    * the right level from the constant, so it keeps it (one word less), as
    * does a host-tiled core (the SGX530). */
   bool lod_vol = s->lod == 2 && c->core->vol_lod_no_const &&
                  tex->sampler_dim == GLSL_SAMPLER_DIM_3D;

   if (s->dependent && i->nops == 3 && i->op[2].file == SGX_F_K &&
       hw_const(i->op[2].n) >= 0 && !lod_reg && !lod_vol)
      i->op[2] = cref(hw_const(i->op[2].n));
   /* (the bias is an f32 source: a mediump one widens; gradients are four
    * registers of their own already) */
   if (s->dependent && i->nops == 3 && s->lod != 3 &&
       (i->op[2].h16 || !slot_ok(SGX_OP_SMP, 3, &i->op[2]) ||
        (lod_reg && i->op[2].file != SGX_F_V))) {
      struct sgx_ref m = materialize(c, i, i->op[2], 1);
      i->op[2] = m;
      i->op[2].step = 0;
   }
   /* (op[3]: the state's first temporary, all four read; op[2] the unused
    * LOD's placeholder without one) */
   if (s->state_reg) {
      if (i->nops == 2) {
         i->op[2] = cref(48);
         i->op[2].step = 0;
      }
      i->op[3] = st;
      i->nops = 4;
   }

   emit_texel(c, tex, s, raw);
}

/* ------------------------------------------------------------------------
 * fragment epilogue: color to packed BGRA8, discard feedback */

/* ------------------------------------------------------------------------
 * lowp in C10: a lowp vec4 expression over lowp
 * uniforms that only the color reads runs in the color classes on 10-bit
 * fixed point (sop2, sop3, sopwm). Its leaves are the uniforms
 * as C10 (xyz in one SA slot, w in channel 0 of another). A value goes into
 * an internal register (pck.c10.c10 i, xyz, w [scale]) for sopwm (add, sub,
 * min, max), sop3l (mul, mix) and sop3 (x - y * z); rcp, log2 and exp2 run
 * channel by channel and floor is x - fract(x) through F16. The root writes
 * the U8 color itself. */

static bool
c10_leaf(struct sgx_ctx *c, nir_def *d)
{
   nir_instr *p = nir_def_instr(d);
   if (p->type != nir_instr_type_intrinsic)
      return false;
   nir_intrinsic_instr *in = nir_instr_as_intrinsic(p);
   if (in->intrinsic != nir_intrinsic_load_uniform ||
       !nir_src_is_const(in->src[0]) || nir_src_as_uint(in->src[0]) != 0)
      return false;
   unsigned k = nir_intrinsic_base(in);
   return k + 3 < ARRAY_SIZE(c->const_lowp) && c->const_lowp[k] &&
          d->num_components == 4 && d->bit_size == 16;
}

/* source s of a C10 node: a whole vec4, maybe negated */
static nir_def *
c10_src(nir_alu_instr *alu, unsigned s, bool *neg)
{
   nir_legacy_alu_src ls = nir_legacy_chase_alu_src(&alu->src[s], true);
   if (!ls.src.is_ssa || ls.fabs)
      return NULL;
   for (unsigned j = 0; j < 4; j++)
      if (ls.swizzle[j] != j)
         return NULL;
   *neg = ls.fneg;
   return ls.src.ssa;
}

static nir_alu_instr *
c10_alu(nir_def *d)
{
   nir_instr *p = nir_def_instr(d);
   return p->type == nir_instr_type_alu ? nir_instr_as_alu(p) : NULL;
}

/* fadd(x, -fmul(y, z)) with the product used once: one sop3 */
static nir_alu_instr *
c10_msub(nir_alu_instr *alu, nir_def **x)
{
   bool n0 = false, n1 = false;
   nir_def *a = c10_src(alu, 0, &n0), *b = c10_src(alu, 1, &n1);
   if (alu->op != nir_op_fadd || !a || !b || n0 == n1)
      return NULL;
   nir_alu_instr *m = c10_alu(n1 ? b : a);
   if (!m || m->op != nir_op_fmul || !list_is_singular(&m->def.uses))
      return NULL;
   *x = n1 ? a : b;
   return m;
}

/* the tree under d: every node into `set` (with the fnegs folded into it) */
static bool
c10_tree(struct sgx_ctx *c, nir_def *d, struct set *set)
{
   if (d->bit_size != 16 || d->num_components != 4)
      return false;
   if (c10_leaf(c, d)) {
      _mesa_set_add(set, nir_def_instr(d));
      return true;
   }
   nir_alu_instr *alu = c10_alu(d);
   if (!alu)
      return false;
   switch (alu->op) {
   case nir_op_fadd:
   case nir_op_fmul:
   case nir_op_fmin:
   case nir_op_fmax:
   case nir_op_flrp:
   case nir_op_frcp:
   case nir_op_flog2:
   case nir_op_fexp2:
   case nir_op_ffloor:
   case nir_op_ffma:
   case nir_op_fmad:
      break;
   default:
      return false;
   }
   bool negs = false;
   for (unsigned s = 0; s < nir_op_infos[alu->op].num_inputs; s++) {
      bool neg;
      nir_def *sd = c10_src(alu, s, &neg);
      if (!sd || !c10_tree(c, sd, set))
         return false;
      if (neg) {
         /* fadd: one negated side; ffma: one negated factor */
         if ((alu->op != nir_op_fadd &&
              !((alu->op == nir_op_ffma || alu->op == nir_op_fmad) && s < 2)) ||
             negs)
            return false;
         negs = true;
         _mesa_set_add(set, nir_def_instr(alu->src[s].src.ssa));
      }
   }
   _mesa_set_add(set, &alu->instr);
   return true;
}

/* the color's value as a C10 tree that nothing else reads */
/* the fragment color as a texel or a vec4 uniform as it is: a store of all
 * four channels whose source is one, through value-preserving conversions
 * with no other uses. The texel is then written to the color with byte
 * moves (emit_tex decides: a non-dependent sample only), the uniform from a
 * constant slot the driver packs to BGRA8 (driver_consts) */
static bool
plain_vec4(const nir_alu_instr *a)
{
   if (a->def.num_components != 4)
      return false;
   for (unsigned k = 0; k < 4; k++)
      if (a->src[0].swizzle[k] != k)
         return false;
   return a->op == nir_op_f2f32 || a->op == nir_op_f2f16 ||
          a->op == nir_op_f2fmp || a->op == nir_op_mov;
}

static void
find_color_source(struct sgx_ctx *c, nir_function_impl *impl)
{
   nir_intrinsic_instr *st = NULL;
   unsigned n = 0;
   nir_foreach_block (b, impl) {
      nir_foreach_instr (instr, b) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
         if (in->intrinsic != nir_intrinsic_store_output)
            continue;
         n++;
         st = in;
      }
   }
   if (n != 1 || nir_intrinsic_write_mask(st) != 0xf ||
       nir_intrinsic_component(st) != 0 ||
       (nir_intrinsic_io_semantics(st).location != FRAG_RESULT_COLOR &&
        nir_intrinsic_io_semantics(st).location != FRAG_RESULT_DATA0))
      return;
   nir_def *end = st->src[0].ssa, *d = end;
   nir_alu_instr *conv[4];
   unsigned nconv = 0;
   while (list_is_singular(&d->uses) && !nir_def_used_by_if(d)) {
      nir_instr *p = nir_def_instr(d);
      if (p->type == nir_instr_type_tex) {
         nir_tex_instr *tex = nir_instr_as_tex(p);
         if (tex->op == nir_texop_tex && tex->def.num_components == 4 &&
             !raw_unit(c, tex->texture_index) &&
             !sgx_debug(c, SGX_DBG_NO_TEX_COLOR)) {
            c->color_end = end;
            c->color_tex = tex;
         }
         return;
      }
      if (p->type == nir_instr_type_intrinsic) {
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(p);
         if (in->intrinsic != nir_intrinsic_load_uniform ||
             !nir_src_is_const(in->src[0]) || in->def.num_components != 4 ||
             !c->opts->driver_consts || sgx_debug(c, SGX_DBG_NO_PACKED_COLOR))
            return;
         uint32_t off = nir_src_as_uint(in->src[0]);
         if (off >= 0x10000)
            off = (uint32_t)uif(off);
         unsigned k = nir_intrinsic_base(in) + off;
         if (k + 4 > ARRAY_SIZE(c->const_fmt))
            return;
         for (unsigned j = 0; j < 4; j++)
            if (c->const_fmt[k + j] == 3)
               return; /* (a C10 load emits its own conversion) */
         c->color_end = end;
         c->color_k = k;
         _mesa_set_add(c->skip, p);
         for (unsigned j = 0; j < nconv; j++)
            _mesa_set_add(c->skip, &conv[j]->instr);
         return;
      }
      if (p->type != nir_instr_type_alu || nconv == ARRAY_SIZE(conv))
         return;
      nir_alu_instr *a = nir_instr_as_alu(p);
      if (!plain_vec4(a))
         return;
      conv[nconv++] = a;
      d = a->src[0].src.ssa;
   }
}

static void
find_c10(struct sgx_ctx *c, nir_function_impl *impl)
{
   if (!c->p16)
      return;
   nir_intrinsic_instr *st = NULL;
   nir_foreach_block (b, impl) {
      nir_foreach_instr (instr, b) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
         if (in->intrinsic == nir_intrinsic_store_output) {
            if (st)
               return;
            st = in;
         }
      }
   }
   if (!st || nir_intrinsic_write_mask(st) != 0xf ||
       nir_intrinsic_component(st) != 0)
      return;
   nir_alu_instr *cv = c10_alu(st->src[0].ssa);
   bool neg;
   if (!cv || cv->op != nir_op_f2f32 || !list_is_singular(&cv->def.uses))
      return;
   nir_def *root = c10_src(cv, 0, &neg);
   if (!root || neg || c10_leaf(c, root))
      return;
   struct set *set = _mesa_pointer_set_create(c);
   if (!c10_tree(c, root, set))
      return;
   /* nothing outside reads the tree */
   set_foreach (set, e) {
      nir_instr *instr = (nir_instr *)e->key;
      nir_def *d = instr->type == nir_instr_type_alu
                      ? &nir_instr_as_alu(instr)->def
                      : &nir_instr_as_intrinsic(instr)->def;
      nir_foreach_use_including_if (use, d) {
         if (nir_src_is_if(use))
            return;
         nir_instr *u = nir_src_use_instr(use);
         if (u != &cv->instr && !_mesa_set_search(set, u))
            return;
      }
   }
   set_foreach (set, e)
      _mesa_set_add(c->skip, e->key);
   _mesa_set_add(c->skip, &cv->instr);
   _mesa_set_add(c->skip, &st->instr);
   c->c10_root = root;
   c->has_color = true;
}

struct c10_state {
   unsigned busy; /* internal registers in use */
   struct {
      nir_def *d;
      int i;
      unsigned left;
   } held[3];
   unsigned n_held;
};

/* a C10 value: an internal register, or a uniform's xyz/w slots */
struct c10v {
   int i;
   unsigned k;
   bool held;
};

static int
c10_ialloc(struct sgx_ctx *c, struct c10_state *st)
{
   for (int i = 0; i < 3; i++) {
      if (!(st->busy & 1u << i)) {
         st->busy |= 1u << i;
         return i;
      }
   }
   sgx_fail(c, "lowp expression needs more than three internal registers");
   return 0;
}

static struct sgx_ref
iref(int i, bool c10)
{
   struct sgx_ref r = ref(SGX_F_I, i);
   r.c10 = c10;
   return r;
}

static struct sgx_ref
c10_uref(struct sgx_ctx *c, unsigned k)
{
   c->const_used[k] = 1;
   struct sgx_ref r = ref(SGX_F_U, k);
   r.c10 = 1;
   return r;
}

/* the C10 tree's uses of d */
static unsigned
c10_uses(struct sgx_ctx *c, nir_def *d)
{
   unsigned n = 0;
   nir_foreach_use (use, d) {
      nir_instr *u = nir_src_use_instr(use);
      if (u->type == nir_instr_type_alu &&
          nir_instr_as_alu(u)->op == nir_op_fneg &&
          nir_legacy_float_mod_folds(nir_instr_as_alu(u)))
         n += c10_uses(c, &nir_instr_as_alu(u)->def);
      else
         n++;
   }
   return n;
}

static void
c10_release(struct c10_state *st, struct c10v v)
{
   if (v.i < 0 || v.held)
      return;
   st->busy &= ~(1u << v.i);
}

static void emit_c10(struct sgx_ctx *c, struct c10_state *st, nir_def *d,
                     struct sgx_ref dst);

/* d as a pair (a uniform not packed yet) or in an internal register */
static struct c10v
c10_get(struct sgx_ctx *c, struct c10_state *st, nir_def *d, bool want_i)
{
   for (unsigned h = 0; h < st->n_held; h++) {
      if (st->held[h].d == d) {
         struct c10v v = {st->held[h].i, 0, true};
         if (--st->held[h].left == 0) {
            v.held = false; /* the last use frees it */
            st->held[h] = st->held[--st->n_held];
         }
         return v;
      }
   }
   struct c10v v = {-1, 0, false};
   if (c10_leaf(c, d)) {
      v.k = nir_intrinsic_base(nir_instr_as_intrinsic(nir_def_instr(d)));
      for (unsigned j = 0; j < 4; j++) {
         c->const_fmt[v.k + j] = j == 3 ? 4 : 3;
         c->const_used[v.k + j] = 1; /* list C names every channel */
      }
      if (!want_i)
         return v;
      v.i = c10_ialloc(c, st);
      struct sgx_ins *p = ins_alloc(c, SGX_INS_ALU, SGX_OP_PCK_C10_C10);
      p->nops = 3;
      p->op[0] = iref(v.i, false);
      p->op[1] = c10_uref(c, v.k);
      p->op[2] = c10_uref(c, v.k + 3);
      p->op[1].c10 = p->op[2].c10 = 0;
      fld(p, SGX_FLD_SCALE, 1);
      add(c, p);
      return v; /* packed again for each use */
   }
   emit_c10(c, st, d, ref(SGX_F_NONE, 0));
   v.i = st->held[--st->n_held].i; /* emit_c10 leaves its result on top */
   unsigned uses = c10_uses(c, d);
   if (uses > 1) {
      assert(st->n_held < 3);
      st->held[st->n_held].d = d;
      st->held[st->n_held].i = v.i;
      st->held[st->n_held++].left = uses - 1;
      v.held = true;
   }
   return v;
}

static struct sgx_ref
c10_opd(struct sgx_ctx *c, struct c10v v, bool alpha)
{
   return v.i >= 0 ? iref(v.i, true) : c10_uref(c, v.k + (alpha ? 3 : 0));
}

static void
c10_sop(struct sgx_ctx *c, unsigned form, struct sgx_ref dst,
        const struct sgx_ref *src, unsigned n, const int *f, unsigned nf)
{
   struct sgx_ins *i = ins_alloc(c, SGX_INS_ALU, form);
   i->nops = 1 + n;
   i->op[0] = dst;
   for (unsigned k = 0; k < n; k++)
      i->op[1 + k] = src[k];
   for (unsigned k = 0; k < nf; k++)
      fld(i, f[2 * k], f[2 * k + 1]);
   add(c, i);
}

/* d into dst (the color, U8), or, with dst NONE, into a new internal
 * register left on top of st->held */
static void
emit_c10(struct sgx_ctx *c, struct c10_state *st, nir_def *d,
         struct sgx_ref dst)
{
   nir_alu_instr *alu = c10_alu(d);
   bool to_i = dst.file == SGX_F_NONE;
   bool n0 = false, n1 = false;
   nir_def *a = c10_src(alu, 0, &n0);
   nir_def *b =
      nir_op_infos[alu->op].num_inputs > 1 ? c10_src(alu, 1, &n1) : NULL;
   struct c10v va, vb, vt;
   struct sgx_ref s[3];
   int di = -1;
#define DST() (to_i ? iref(di = c10_ialloc(c, st), true) : dst)
   switch (alu->op) {
   case nir_op_fadd:
   case nir_op_fmin:
   case nir_op_fmax: {
      nir_def *x;
      nir_alu_instr *m = c10_msub(alu, &x);
      if (m) {
         /* x - y * z: sop3 d, z, x, y [cop=sub c1=one c2=s0 a=one aop=sub] */
         bool ny, nz;
         nir_def *y = c10_src(m, 0, &ny), *z = c10_src(m, 1, &nz);
         struct c10v vz = c10_get(c, st, z, true);
         struct c10v vy = c10_get(c, st, y, true);
         struct c10v vx = c10_get(c, st, x, true);
         s[0] = c10_opd(c, vz, false);
         s[1] = c10_opd(c, vx, false);
         s[2] = c10_opd(c, vy, false);
         c10_release(st, vz);
         c10_release(st, vy);
         c10_release(st, vx);
         static const int f[] = {SGX_FLD_COP, 1, SGX_FLD_C1,  8, SGX_FLD_C2, 4,
                                 SGX_FLD_A,   4, SGX_FLD_AOP, 1};
         c10_sop(c, SGX_OP_SOP3, DST(), s, 3, f, 5);
         break;
      }
      if (n0) {
         nir_def *t = a;
         a = b;
         b = t;
         n0 = false;
         n1 = true;
      }
      va = c10_get(c, st, a, true);
      vb = c10_get(c, st, b, true);
      s[0] = c10_opd(c, va, false);
      s[1] = c10_opd(c, vb, false);
      c10_release(st, va);
      c10_release(st, vb);
      int op = alu->op == nir_op_fmin   ? 2
               : alu->op == nir_op_fmax ? 3
               : n1                     ? 1
                                        : 0;
      int f[] = {SGX_FLD_C1,  8,  SGX_FLD_C2,  8,
                 SGX_FLD_COP, op, SGX_FLD_AOP, op};
      c10_sop(c, SGX_OP_SOPWM, DST(), s, 2, f, 4);
      break;
   }
   case nir_op_ffma:
   case nir_op_fmad: {
      bool n2;
      nir_def *cc = c10_src(alu, 2, &n2);
      if (n0 || n1) {
         /* c - a * b: sop3 d, b, c, a [cop=sub c1=one c2=s0 a=one aop=sub] */
         struct c10v vz = c10_get(c, st, b, true);
         struct c10v vy = c10_get(c, st, a, true);
         struct c10v vx = c10_get(c, st, cc, true);
         s[0] = c10_opd(c, vz, false);
         s[1] = c10_opd(c, vx, false);
         s[2] = c10_opd(c, vy, false);
         c10_release(st, vz);
         c10_release(st, vy);
         c10_release(st, vx);
         static const int f[] = {SGX_FLD_COP, 1, SGX_FLD_C1,  8, SGX_FLD_C2, 4,
                                 SGX_FLD_A,   4, SGX_FLD_AOP, 1};
         c10_sop(c, SGX_OP_SOP3, DST(), s, 3, f, 5);
         break;
      }
      /* a * b + c: the product into an internal register (sop3l), then a
       * sopwm add (a lowp mad) */
      nir_def *x = a, *y = b;
      if (!c10_leaf(c, a) && c10_leaf(c, b)) {
         x = b;
         y = a;
      }
      vb = c10_get(c, st, y, true);
      va = c10_get(c, st, x, false);
      s[0] = c10_opd(c, vb, false);
      s[1] = c10_opd(c, va, false);
      s[2] = c10_opd(c, va, true);
      c10_release(st, vb);
      c10_release(st, va);
      static const int fm[] = {SGX_FLD_COP, 0, SGX_FLD_C1, 4, SGX_FLD_C2, 0,
                               SGX_FLD_A1,  0, SGX_FLD_A2, 1};
      int pi = c10_ialloc(c, st);
      c10_sop(c, SGX_OP_SOP3L, iref(pi, true), s, 3, fm, 5);
      struct c10v vp = {pi, 0, false};
      vt = c10_get(c, st, cc, true);
      s[0] = c10_opd(c, vp, false);
      s[1] = c10_opd(c, vt, false);
      c10_release(st, vp);
      c10_release(st, vt);
      static const int fa[] = {SGX_FLD_C1,  8, SGX_FLD_C2,  8,
                               SGX_FLD_COP, 0, SGX_FLD_AOP, 0};
      c10_sop(c, SGX_OP_SOPWM, DST(), s, 2, fa, 4);
      break;
   }
   case nir_op_fmul: {
      /* sop3l d, y, x.xyz, x.w [cop=add c1=s0 c2=zero a1=zero a2=s2a]: x
       * straight from its slots when it is a uniform */
      nir_def *x = a, *y = b;
      if (!c10_leaf(c, a) && c10_leaf(c, b)) {
         x = b;
         y = a;
      }
      vb = c10_get(c, st, y, true);
      va = c10_get(c, st, x, false);
      s[0] = c10_opd(c, vb, false);
      s[1] = c10_opd(c, va, false);
      s[2] = c10_opd(c, va, true);
      c10_release(st, vb);
      c10_release(st, va);
      static const int f[] = {SGX_FLD_COP, 0, SGX_FLD_C1, 4, SGX_FLD_C2, 0,
                              SGX_FLD_A1,  0, SGX_FLD_A2, 1};
      c10_sop(c, SGX_OP_SOP3L, DST(), s, 3, f, 5);
      break;
   }
   case nir_op_flrp: {
      /* sop3l d, t, a, b [cop=add c1=1-s0 c2=s0 a1=s1a a2=s2a] */
      bool nt;
      nir_def *t = c10_src(alu, 2, &nt);
      vt = c10_get(c, st, t, true);
      va = c10_get(c, st, a, true);
      vb = c10_get(c, st, b, true);
      s[0] = c10_opd(c, vt, false);
      s[1] = c10_opd(c, va, false);
      s[2] = c10_opd(c, vb, false);
      c10_release(st, vt);
      c10_release(st, va);
      c10_release(st, vb);
      static const int f[] = {SGX_FLD_COP, 0, SGX_FLD_C1, 12, SGX_FLD_C2, 4,
                              SGX_FLD_A1,  1, SGX_FLD_A2, 1};
      c10_sop(c, SGX_OP_SOP3L, DST(), s, 3, f, 5);
      break;
   }
   case nir_op_frcp:
   case nir_op_flog2:
   case nir_op_fexp2: {
      /* per channel into C10 (f16d): xyz to temporaries, w to an internal
       * register, then two pck.c10.c10 put them together */
      unsigned form = alu->op == nir_op_frcp    ? SGX_OP_FRCP
                      : alu->op == nir_op_flog2 ? SGX_OP_FLOG2
                                                : SGX_OP_FEXP2;
      va = c10_get(c, st, a, true);
      unsigned t[3];
      int wi = va.held ? c10_ialloc(c, st) : va.i;
      /* channel order z, y, x, then w over the source */
      for (unsigned n = 0; n < 4; n++) {
         unsigned ch = n < 3 ? 2 - n : 3;
         struct sgx_ins *i = ins_alloc(c, SGX_INS_ALU, form);
         i->nops = 2;
         if (ch < 3) {
            t[ch] = new_vreg(c, 1);
            i->op[0] = vref(t[ch], 0);
         } else {
            i->op[0] = iref(wi, false);
         }
         i->op[1] = iref(va.i, false);
         i->op[1].abs = alu->op == nir_op_flog2;
         fld(i, SGX_FLD_C10, 1);
         fld(i, SGX_FLD_CHAN, ch);
         fld(i, SGX_FLD_F16D, 1);
         add(c, i);
      }
      int r = c10_ialloc(c, st);
      struct sgx_ins *p = ins_alloc(c, SGX_INS_ALU, SGX_OP_PCK_C10_C10);
      p->nops = 3;
      p->op[0] = iref(r, false);
      p->op[1] = vref(t[1], 0);
      p->op[1].lane = 1;
      p->op[2] = vref(t[2], 0);
      p->op[2].lane = 2;
      fld(p, SGX_FLD_DMASK, 6);
      add(c, p);
      p = ins_alloc(c, SGX_INS_ALU, SGX_OP_PCK_C10_C10);
      p->nops = 3;
      p->op[0] = iref(r, false);
      p->op[1] = vref(t[0], 0);
      p->op[2] = iref(wi, false);
      p->op[2].lane = 3;
      fld(p, SGX_FLD_DMASK, 9);
      add(c, p);
      if (wi != va.i)
         st->busy &= ~(1u << wi);
      c10_release(st, va);
      if (to_i) {
         di = r;
      } else {
         s[0] = iref(r, true);
         s[1] = ref(SGX_F_IMM, 0);
         static const int f[] = {SGX_FLD_C1,  8, SGX_FLD_C2,  0,
                                 SGX_FLD_COP, 0, SGX_FLD_AOP, 0};
         c10_sop(c, SGX_OP_SOPWM, dst, s, 2, f, 4);
         st->busy &= ~(1u << r);
      }
      break;
   }
   case nir_op_ffloor: {
      /* x - fract(x): fract per channel in f32 from F16 (fsubflr), back to
       * C10, then a sopwm subtract */
      va = c10_get(c, st, a, true);
      unsigned fr[4];
      static const uint8_t lanes[2][2] = {{2, 1}, {0, 3}};
      for (unsigned q = 0; q < 2; q++) {
         unsigned h = new_vreg16(c, 2);
         struct sgx_ins *p = ins_alloc(c, SGX_INS_ALU, SGX_OP_PCK_F16_C10);
         p->nops = 3;
         p->op[0] = href(h, 0);
         p->op[1] = iref(va.i, false);
         p->op[1].lane = lanes[q][0];
         p->op[2] = iref(va.i, false);
         p->op[2].lane = lanes[q][1];
         fld(p, SGX_FLD_SCALE, 1);
         add(c, p);
         for (unsigned hh = 0; hh < 2; hh++) {
            unsigned ch = lanes[q][hh];
            fr[ch] = new_vreg(c, 1);
            struct sgx_ins *i = ins_alloc(c, SGX_INS_ALU, SGX_OP_FSUBFLR);
            i->nops = 3;
            i->op[0] = vref(fr[ch], 0);
            i->op[1] = href(h, hh);
            i->op[2] = href(h, hh);
            add(c, i);
         }
      }
      int f = c10_ialloc(c, st);
      for (unsigned q = 0; q < 2; q++) {
         struct sgx_ins *p = ins_alloc(c, SGX_INS_ALU, SGX_OP_PCK_C10_F32);
         p->nops = 3;
         p->op[0] = iref(f, false);
         p->op[1] = vref(fr[q ? 0 : 1], 0);
         p->op[2] = vref(fr[q ? 3 : 2], 0);
         fld(p, SGX_FLD_DMASK, q ? 9 : 6);
         fld(p, SGX_FLD_SCALE, 1);
         add(c, p);
      }
      s[0] = c10_opd(c, va, false);
      s[1] = iref(f, true);
      c10_release(st, va);
      static const int fl[] = {SGX_FLD_C1,  8, SGX_FLD_C2,  8,
                               SGX_FLD_COP, 1, SGX_FLD_AOP, 1};
      if (to_i) {
         di = f;
         c10_sop(c, SGX_OP_SOPWM, iref(f, true), s, 2, fl, 4);
      } else {
         c10_sop(c, SGX_OP_SOPWM, dst, s, 2, fl, 4);
         st->busy &= ~(1u << f);
      }
      break;
   }
   default:
      sgx_fail(c, "C10 %s", nir_op_infos[alu->op].name);
      return;
   }
#undef DST
   if (to_i) {
      assert(st->n_held < 3 && di >= 0);
      st->held[st->n_held].d = d;
      st->held[st->n_held].i = di;
      st->held[st->n_held++].left = 0;
   }
}

static bool
reads_pa0(const struct sgx_ref *r)
{
   return r->file == SGX_F_PA && (r->h16 ? r->n / 2 : r->n) == 0;
}

/* gl_FragDepth clamped to [0, 1] into pa<depth_pa>, before the color:
 * the color may be written over an input the depth reads, so the depth
 * goes past every register the color can take (pa0, an input's,
 * pa<max(inputs, 1)>) */
static void
emit_depth(struct sgx_ctx *c)
{
   if (!c->has_depth || c->depth_done)
      return;
   c->depth_done = true;
   c->depth_pa = MAX2(c->n_pa_inputs, 1) + 1;
   struct sgx_ref d[4] = {ref(SGX_F_PA, c->depth_pa)};
   struct sgx_ref s[3][4] = {{c->depth},
                             {ref(SGX_F_K, 0)},
                             {ref(SGX_F_K, 0x3f800000)}};
   emit_clamp(c, 1, d, s);
}

/* The feedback point (USP labels 4/5), after the color: p1 = keep for a
 * discard, gl_FragDepth clamped to [0, 1] in pa<depth_pa>. The driver puts
 * its atst8, or (p1) depthf pa<depth_pa> for a depth write, in the nop's
 * place. */
static void
emit_feedback(struct sgx_ctx *c)
{
   if (c->phase1)
      return; /* (phase 0 ended in it) */
   if (sgx_debug(c, SGX_DBG_G17_COLOR)) {
      /* for every instance */
      struct sgx_ref x = debug_slot_mode(c)
                            ? debug_slot(c, ref(SGX_F_PA, c->color_pa))
                            : debug_greg(c);
      struct sgx_ins *m = ins_alloc(c, SGX_INS_ALU, SGX_OP_MOV);
      m->nops = 2;
      m->noskip = true;
      m->op[0] = ref(SGX_F_PA, c->color_pa);
      m->op[1] = x;
      emit(c, m);
   }
   if (c->discards && !c->keep_pred)
      emit_test(c, 1, vref(c->keep_vreg, 0), ref(SGX_F_K, 0), 0, 24);
   emit_depth(c);
   if (c->discards || c->has_depth) {
      struct sgx_ins *f = ins_alloc(c, SGX_INS_FEEDBACK, SGX_OP_NOP);
      f->ndst = 0;
      emit(c, f);
   }
}

static void
emit_color(struct sgx_ctx *c)
{
   emit_depth(c);
   if ((c->opts->rt_packed & 1) && c->opts->rt_half) {
      /* an F16-pair plane: channels 0 and 1 as two F16 in one word,
       * pck.f16.f32 straight into pa0 (it truncates: ISA.md) */
      if (c->color_mask & ~3u) {
         sgx_fail(c, "F16-pair render target: output 0 writes mask 0x%x",
                  c->color_mask);
         return;
      }
      struct sgx_ref x[2];
      for (unsigned k = 0; k < 2; k++) {
         x[k] = c->has_color && (c->color_mask >> k & 1) ? c->color[k]
                                                         : ref(SGX_F_K, 0);
         if (x[k].h16) {
            struct sgx_ref w = vref(new_vreg(c, 1), 0);
            emit_pck(c, SGX_OP_PCK_F32_F16, w, x[k], ref(SGX_F_IMM, 0), &NOF);
            x[k] = w;
         }
      }
      c->color_pa = 0;
      struct sgx_ins *pk = ins_alloc(c, SGX_INS_ALU, SGX_OP_PCK_F16_F32);
      struct sgx_ref d = ref(SGX_F_PA, 0);
      d.h16 = 1;
      pk->nops = 3;
      pk->op[0] = d;
      pk->op[1] = x[0];
      pk->op[2] = x[1];
      emit(c, pk);
      emit_feedback(c);
      return;
   }
   if (c->opts->rt_packed & 1) {
      /* the render target's word, packed by the driver */
      if (c->color_mask & ~1u) {
         sgx_fail(c, "packed render target: output 0 writes mask 0x%x, not "
                     "one word",
                  c->color_mask);
         return;
      }
      struct sgx_ref x =
         c->has_color && (c->color_mask & 1) ? c->color[0] : ref(SGX_F_K, 0);
      c->color_pa = 0;
      struct sgx_ref dd[4] = {ref(SGX_F_PA, 0)}, ss[1][4] = {{x}};
      emit_runs(c, SGX_OP_MOV, 1, dd, 1, ss, &NOF, 0);
      emit_feedback(c);
      return;
   }
   if (c->c10_root) {
      struct c10_state st = {0};
      struct list_head *before = c->ins.prev;
      c->color_pa = 0;
      emit_c10(c, &st, c->c10_root, ref(SGX_F_PA, 0));
      /* internal registers don't survive a deschedule: nosched on all but
       * the last two instructions of the sequence (found on hardware) */
      unsigned n = 0;
      for (struct list_head *l = before->next; l != &c->ins; l = l->next)
         n++;
      for (struct list_head *l = before->next; n > 2; l = l->next, n--)
         fld(list_entry(l, struct sgx_ins, link), SGX_FLD_NOSCHED, 1);
      emit_feedback(c);
      return;
   }
   if (c->has_color_raw && c->color_raw_bgra) {
      /* already in the color's byte order: its register is the color */
      c->color_pa = c->color_raw.n;
      emit_feedback(c);
      return;
   }
   if (c->has_color_raw) {
      /* the texel's bytes in BGRA order: (B, G) then (R, A), into a
       * register other than the texel's (the second reads it) */
      unsigned d = c->color_raw.file == SGX_F_PA && c->color_raw.n == 0
                      ? MAX2(c->n_pa_inputs, 1)
                      : 0;
      static const uint8_t lane[2][2] = {{2, 1}, {0, 3}};
      c->color_pa = d;
      for (unsigned h = 0; h < 2; h++) {
         struct sgx_ins *p = ins_alloc(c, SGX_INS_ALU, SGX_OP_PCK_U8_U8);
         p->nops = 3;
         p->op[0] = ref(SGX_F_PA, d);
         for (unsigned j = 0; j < 2; j++) {
            p->op[1 + j] = c->color_raw;
            p->op[1 + j].lane = lane[h][j];
         }
         fld(p, SGX_FLD_DMASK, h ? 12 : 3);
         emit(c, p);
      }
      emit_feedback(c);
      return;
   }
   if (c->has_color_packed && c->n_lits < ARRAY_SIZE(c->lit_bits)) {
      /* the uniform packed to BGRA8 by the driver (const map 0x12) */
      unsigned l = c->n_lits++;
      c->lit_bits[l] = 0;
      c->lit_packed_k[l] = c->color_k;
      c->color_pa = 0;
      struct sgx_ins *m = ins_alloc(c, SGX_INS_ALU, SGX_OP_MOV);
      m->nops = 2;
      m->op[0] = ref(SGX_F_PA, 0);
      m->op[1] = ref(SGX_F_LIT, l);
      emit(c, m);
      emit_feedback(c);
      return;
   }
   if (c->has_color_packed) {
      sgx_fail(c, "no literal slot left for the packed color");
      return;
   }
   struct sgx_ref col[4];
   for (unsigned k = 0; k < 4; k++)
      /* (a channel no store wrote is undefined: 0) */
      col[k] = c->has_color && (c->color_mask >> k & 1) ? c->color[k]
                                                        : ref(SGX_F_K, 0);
   bool h16 = c->has_color;
   for (unsigned k = 0; k < 4; k++)
      h16 &= col[k].h16 || (col[k].file == SGX_F_K &&
                            (col[k].n == 0 || col[k].n == 0x3f800000));
   if (h16) {
      /* pck.u8.f16 D, r, a [dmask=12] then D, b, g [dmask=3]: an F16
       * color */
      struct sgx_ref orig[4];
      memcpy(orig, col, sizeof(orig));
      for (unsigned k = 0; k < 4; k++) {
         if (col[k].file != SGX_F_K && (col[k].neg || col[k].abs)) {
            /* pck has no modifiers: x * 1 + 0 applies them (once per value) */
            unsigned j;
            for (j = 0; j < k && !ref_same(&orig[j], &orig[k]); j++)
               ;
            if (j < k) {
               col[k] = col[j];
               continue;
            }
            unsigned t = new_vreg16(c, 2);
            struct sgx_ref m[3][2] = {{col[k], col[k]}};
            m[1][0] = ref(SGX_F_K, 0x3c00);
            m[1][0].h16 = 1;
            m[1][1] = m[1][0];
            m[2][0] = ref(SGX_F_K, 0);
            m[2][0].h16 = 1;
            m[2][1] = m[2][0];
            fmad16(c, href(t, 0), m);
            col[k] = href(t, 0);
            continue;
         }
         if (col[k].file != SGX_F_K)
            continue;
         uint32_t n = col[k].n;
         if (n == 0 || (!col[k].h16 && n == 0x3f800000) ||
             (col[k].h16 && (n & 0xffff) == 0x3c00)) {
            col[k] = cref(n ? 45 : 48);
            col[k].h16 = 1;
         } else {
            /* another F16 constant (a register alias of it): its halves */
            int sw;
            col[k] = pair_src(c, col[k], col[k], &sw);
            col[k].h16 = 1;
         }
      }
      /* (g, r) [dmask=6] and (b, a) [dmask=9] when r, g share a register and
       * b, a another (a vec4 as it is): each pck reads one register, so the
       * first one's may become the color */
      bool rg = same_reg16(&col[0], &col[1]) && same_reg16(&col[2], &col[3]);
      struct sgx_ref pr[2][2] = {{col[0], col[3]}, {col[2], col[1]}};
      unsigned dm[2] = {12, 3};
      if (rg) {
         pr[0][0] = col[1];
         pr[0][1] = col[0];
         pr[1][0] = col[2];
         pr[1][1] = col[3];
         dm[0] = 6;
         dm[1] = 9;
      }
      bool first = reads_pa0(&pr[0][0]) || reads_pa0(&pr[0][1]);
      bool second = reads_pa0(&pr[1][0]) || reads_pa0(&pr[1][1]);
      unsigned d = second && first ? MAX2(c->n_pa_inputs, 1) : 0;
      bool swap = second && !first;
      c->color_pa = d;
      for (unsigned hh = 0; hh < 2; hh++) {
         unsigned q = (hh == 0) != swap ? 0 : 1;
         struct sgx_ins *p = ins_alloc(c, SGX_INS_ALU, SGX_OP_PCK_U8_F16);
         p->nops = 3;
         p->op[0] = ref(SGX_F_PA, d);
         p->op[1] = pr[q][0];
         p->op[2] = pr[q][1];
         for (unsigned j = 1; j < 3; j++)
            if (p->op[j].file == SGX_F_C)
               p->op[j].lane = 0;
         fld(p, SGX_FLD_DMASK, dm[q]);
         fld(p, SGX_FLD_SCALE, 1);
         add(c, p);
      }
      emit_feedback(c);
      return;
   }
   /* pck.u8.f32 D, g, r [dmask=6] then D, b, a [dmask=9]: the second reads
    * after the first wrote D, so D must not be what it reads */
   unsigned d = 0;
   for (unsigned k = 0; k < 4; k++) {
      if (col[k].h16 && col[k].file == SGX_F_K) {
         /* an F16 constant beside f32 channels */
         col[k] = const_f32(col[k]);
         continue;
      }
      if (col[k].h16 && col[k].file != SGX_F_K) {
         /* F16 -> f32 (format select) */
         unsigned v = new_vreg(c, 1);
         struct sgx_ref dd[4] = {vref(v, 0)},
                        ss[3][4] = {{col[k]}, {cref(52)}, {cref(48)}};
         ss[2][0].neg = 1;
         emit_runs(c, SGX_OP_FMAD, 1, dd, 3, ss, &NOF, 0);
         col[k] = vref(v, 0);
      }
   }
   bool first_reads0 = reads_pa0(&col[1]) || reads_pa0(&col[0]);
   bool second_reads0 = reads_pa0(&col[2]) || reads_pa0(&col[3]);
   bool swap = false;
   if (second_reads0 && first_reads0)
      d = MAX2(c->n_pa_inputs, 1);
   else if (second_reads0)
      swap = true;
   c->color_pa = d;
   for (unsigned h = 0; h < 2; h++) {
      bool lohalf = (h == 0) != swap;
      struct sgx_ins *p = ins_alloc(c, SGX_INS_ALU, SGX_OP_PCK_U8_F32);
      p->nops = 3;
      p->op[0] = ref(SGX_F_PA, d);
      p->op[1] = lohalf ? col[1] : col[2];
      p->op[2] = lohalf ? col[0] : col[3];
      fld(p, SGX_FLD_DMASK, lohalf ? 6 : 9);
      fld(p, SGX_FLD_SCALE, 1);
      emit(c, p);
   }
   emit_feedback(c);
}

/* ------------------------------------------------------------------------
 * peephole: two adjacent instructions whose operands continue each other
 * become one repeat (vertex outputs written varying by varying) */

static bool
continues(const struct sgx_ref *a, unsigned na, const struct sgx_ref *b)
{
   if (a->file != b->file || a->neg != b->neg || a->abs != b->abs || a->h16 ||
       b->h16 || a->lane || b->lane)
      return false;
   if (!a->step)
      return !b->step && ref_same(a, b);
   if (a->file == SGX_F_V)
      return a->n == b->n && a->comp + na == b->comp;
   if (a->file == SGX_F_K)
      return false;
   return a->n + na == b->n;
}

static bool
same_fields(const struct sgx_ins *a, const struct sgx_ins *b)
{
   if (a->nfld != b->nfld)
      return false;
   for (unsigned k = 0; k < a->nfld; k++)
      if (a->fld[k].id != b->fld[k].id || a->fld[k].v != b->fld[k].v)
         return false;
   return true;
}

static void
merge_runs(struct sgx_ctx *c)
{
   list_for_each_entry_safe (struct sgx_ins, b, &c->ins, link) {
      if (b->link.prev == &c->ins)
         continue;
      struct sgx_ins *a = list_entry(b->link.prev, struct sgx_ins, link);
      unsigned cls = form_class(a->form);
      if (a->kind != SGX_INS_ALU || b->kind != SGX_INS_ALU ||
          a->form != b->form || a->pred || b->pred ||
          (cls != CLS_ALL && cls != CLS_INC) ||
          a->rpt + b->rpt > max_rpt(cls) || a->nops != b->nops ||
          a->ndst != 1 || is_fdp(a->form) || !same_fields(a, b) ||
          a->writes_pred || b->writes_pred ||
          /* (a derivative isn't repeated) */
          a->form == SGX_OP_FDSX || a->form == SGX_OP_FDSY)
         continue;
      bool ok = true;
      for (unsigned k = 0; k < a->nops && ok; k++)
         ok = continues(&a->op[k], a->rpt, &b->op[k]) &&
              (k == 0 || a->op[k].step || cls == CLS_INC);
      /* b must not read what a writes */
      for (unsigned k = 1; k < b->nops && ok; k++)
         ok = !(b->op[k].file == a->op[0].file && b->op[k].n == a->op[0].n &&
                (a->op[0].file != SGX_F_V ||
                 b->op[k].comp < a->op[0].comp + a->rpt));
      if (!ok)
         continue;
      a->rpt += b->rpt;
      list_del(&b->link);
   }
}

/* does r (over rpt iterations) touch registers [n, n + len) of file / vreg? */
static bool
ref_hits(const struct sgx_ref *r, unsigned rpt, unsigned file, unsigned v,
         unsigned n, unsigned len)
{
   if (r->file != file || (file == SGX_F_V && r->n != v))
      return false;
   unsigned lo = file == SGX_F_V ? r->comp : r->n;
   if (r->h16)
      lo /= 2;
   unsigned hi = lo + (r->step && rpt > 1 ? rpt - 1 : 0);
   return lo < n + len && hi >= n;
}

static bool
ins_hits(const struct sgx_ins *i, unsigned file, unsigned v, unsigned n,
         unsigned len)
{
   for (unsigned k = 0; k < i->nops; k++)
      if (ref_hits(&i->op[k], i->rpt, file, v, n, len))
         return true;
   return false;
}

/* mov d, t where t's only other reference is the instruction that wrote it:
 * that instruction writes d instead (vertex outputs, copies out of a
 * computation) */
static void
fold_movs(struct sgx_ctx *c)
{
   if (sgx_debug(c, SGX_DBG_NO_FOLD))
      return;
   list_for_each_entry_safe (struct sgx_ins, m, &c->ins, link) {
      if (m->kind != SGX_INS_ALU || m->form != SGX_OP_MOV || m->pred ||
          m->nfld || m->nops != 2)
         continue;
      struct sgx_ref d = m->op[0], s = m->op[1];
      if (s.file != SGX_F_V || s.neg || s.abs || s.h16 || s.lane ||
          (m->rpt > 1 && !s.step) || d.h16 || d.lane || !d.step ||
          (d.file != SGX_F_V && d.file != SGX_F_O) || sgx_vreg(c, s.n)->half ||
          (int)s.n == c->keep_vreg || (int)s.n == c->face_vreg ||
          (int)s.n == c->face_f32 ||
          (d.file == SGX_F_V && sgx_vreg(c, d.n)->half))
         continue;
      unsigned dn = d.file == SGX_F_V ? d.comp : d.n;
      /* the writer: back through this block, nothing between touching d */
      struct sgx_ins *p = NULL;
      bool ok = false;
      for (struct list_head *l = m->link.prev; l != &c->ins; l = l->prev) {
         struct sgx_ins *i = list_entry(l, struct sgx_ins, link);
         if (i->kind != SGX_INS_ALU)
            break;
         bool w = false;
         for (unsigned k = 0; k < i->ndst; k++)
            w |= ref_hits(&i->op[k], i->rpt, SGX_F_V, s.n, s.comp, m->rpt);
         if (w) {
            p = i;
            unsigned cls = form_class(i->form);
            ok = i->ndst == 1 && !i->pred && i->rpt == m->rpt &&
                 i->op[0].file == SGX_F_V && i->op[0].n == s.n &&
                 i->op[0].comp == s.comp && !i->op[0].h16 && i->op[0].step &&
                 (cls == CLS_INC || cls == CLS_ALL) && !is_fdp(i->form) &&
                 slot_ok(i->form, 0, &d);
            for (unsigned k = i->ndst; k < i->nops && ok; k++)
               ok = !ref_hits(&i->op[k], i->rpt, d.file, d.n, dn, m->rpt);
            break;
         }
         if (ins_hits(i, d.file, d.n, dn, m->rpt))
            break;
      }
      if (!p || !ok)
         continue;
      /* t's other references: only before p in this run of instructions,
       * the first of them an unconditional write of all of it */
      struct list_head *start = &p->link;
      while (start->prev != &c->ins &&
             list_entry(start->prev, struct sgx_ins, link)->kind == SGX_INS_ALU)
         start = start->prev;
      bool seen = false, in_run = false;
      list_for_each_entry (struct sgx_ins, i, &c->ins, link) {
         if (&i->link == start)
            in_run = true;
         if (i == p)
            in_run = false;
         if (i == m || i == p || !ins_hits(i, SGX_F_V, s.n, s.comp, m->rpt))
            continue;
         if (!in_run) {
            ok = false;
            break;
         }
         if (!seen) {
            bool rd = false;
            for (unsigned k = i->ndst; k < i->nops; k++)
               rd |= ref_hits(&i->op[k], i->rpt, SGX_F_V, s.n, s.comp, m->rpt);
            if (rd || i->pred || i->ndst != 1 || i->op[0].file != SGX_F_V ||
                i->op[0].n != s.n || i->op[0].comp > s.comp ||
                i->op[0].comp + (i->op[0].step ? i->rpt : 1) <
                   s.comp + m->rpt) {
               ok = false;
               break;
            }
            seen = true;
         }
      }
      if (!ok)
         continue;
      p->op[0] = d;
      list_del(&m->link);
   }
}

/* the register file and number a plain register operand ends up in, after
 * allocation; false for anything else */
static bool
reg_of(const struct sgx_ctx *c, const struct sgx_ref *r, unsigned *file,
       unsigned *n)
{
   if (r->neg || r->abs || r->h16 || r->lane || r->c10)
      return false;
   switch (r->file) {
   case SGX_F_V: {
      const struct sgx_vreg *v = sgx_vreg((struct sgx_ctx *)c, r->n);
      *file = v->pa ? SGX_F_PA : v->o ? SGX_F_O : SGX_F_R;
      *n = v->phys + r->comp;
      return true;
   }
   case SGX_F_R:
   case SGX_F_PA:
   case SGX_F_O:
      *file = r->file;
      *n = r->n;
      return true;
   default:
      return false;
   }
}

/* a mov whose source and destination landed in the same registers (a value
 * placed where its output goes) */
static int32_t
fld_of(const struct sgx_ins *i, enum sgx_field id)
{
   for (unsigned k = 0; k < i->nfld; k++)
      if (i->fld[k].id == id)
         return i->fld[k].v;
   return 0;
}

/* an efo run's internal registers don't survive a deschedule: whatever got
 * put between its efos (an operand's copy, a uniform's load) goes in front of
 * the run, so only nosched efos sit between the first and the last */
static void
efo_runs(struct sgx_ctx *c)
{
   struct list_head *l = c->ins.next;
   while (l != &c->ins) {
      struct sgx_ins *first = list_entry(l, struct sgx_ins, link);
      l = l->next;
      if (first->kind != SGX_INS_ALU || first->form != SGX_OP_EFO ||
          !fld_of(first, SGX_FLD_NOSCHED))
         continue;
      while (l != &c->ins) {
         struct sgx_ins *n = list_entry(l, struct sgx_ins, link);
         l = l->next;
         if (n->kind == SGX_INS_ALU && n->form == SGX_OP_EFO) {
            if (!fld_of(n, SGX_FLD_NOSCHED))
               break;
            continue;
         }
         assert(n->kind == SGX_INS_ALU);
         list_del(&n->link);
         insert_before(first, n);
      }
   }
}

static void
drop_self_moves(struct sgx_ctx *c)
{
   if (sgx_debug(c, SGX_DBG_NO_SELFMOV))
      return;
   list_for_each_entry_safe (struct sgx_ins, i, &c->ins, link) {
      unsigned fd, nd, fs, ns;
      if (i->kind == SGX_INS_ALU && i->form == SGX_OP_MOV && !i->pred &&
          i->nops == 2 && !i->nfld &&
          (i->rpt == 1 || (i->op[0].step && i->op[1].step)) &&
          reg_of(c, &i->op[0], &fd, &nd) && reg_of(c, &i->op[1], &fs, &ns) &&
          fd == fs && nd == ns)
         list_del(&i->link);
   }
}

/* efo chains back to back (mat4 * v, then another): the next chain's first
 * efo stores the previous chain's second lane with d=i1 (the old I1) while
 * it starts its own I0/I1, and the trailing mov goes. The previous chain's last
 * efo becomes nosched so I1 survives. Not when the first efo reads what the mov
 * wrote. */
static void
chain_efos(struct sgx_ctx *c)
{
   if (sgx_debug(c, SGX_DBG_NO_COISSUE) || sgx_debug(c, SGX_DBG_NO_EFO_CHAIN))
      return;
   list_for_each_entry_safe (struct sgx_ins, m, &c->ins, link) {
      if (m->kind != SGX_INS_ALU || m->form != SGX_OP_MOV || m->pred ||
          m->nops != 2 || m->rpt != 1 || m->op[1].file != SGX_F_I ||
          m->op[1].n != 1 || m->link.prev == &c->ins || m->link.next == &c->ins)
         continue;
      struct sgx_ins *p = list_entry(m->link.prev, struct sgx_ins, link);
      struct sgx_ins *e = list_entry(m->link.next, struct sgx_ins, link);
      if (p->kind != SGX_INS_ALU || p->form != SGX_OP_EFO || p->pred ||
          !fld_of(p, SGX_FLD_WI1) || e->kind != SGX_INS_ALU ||
          e->form != SGX_OP_EFO || e->pred || fld_of(e, SGX_FLD_EFO_I) != 2 ||
          !slot_ok(SGX_OP_EFO, 0, &m->op[0]))
         continue;
      unsigned fd, nd, fs, ns;
      if (!reg_of(c, &m->op[0], &fd, &nd))
         continue;
      bool reads = false;
      for (unsigned k = 1; k < e->nops; k++)
         reads |= reg_of(c, &e->op[k], &fs, &ns) && fs == fd && ns == nd;
      if (reads)
         continue;
      e->op[0] = m->op[0];
      fld(e, SGX_FLD_EFO_D, 1); /* d = i1, the previous chain's */
      fld(p, SGX_FLD_NOSCHED, 1);
      list_del(&m->link);
   }
}

/* ------------------------------------------------------------------------
 * helper instances
 *
 * A derivative reads its 2x2 neighbors, and a dependent sample takes its LOD
 * from them, so whatever feeds one runs with skipinv clear: helper instances
 * then hold real values. Flow-
 * insensitive: every writer of a needed register is needed, and with any of
 * them, the branch predicates too. PA isn't tracked: the iterations fill it
 * on every instance, and the program writes it only for its outputs. */

enum { NEED_R = 0, NEED_I = 128, NEED_P = 132, NEED_IDX = 136, NEED_V = 140 };

/* mark (or test) the registers r covers */
static bool
need_ref(BITSET_WORD *nd, const struct sgx_ref *r, unsigned rpt, bool mark)
{
   unsigned base, lim;
   switch (r->file) {
   case SGX_F_V:
      base = NEED_V;
      lim = ~0u;
      break;
   case SGX_F_R:
      base = NEED_R;
      lim = 128;
      break;
   case SGX_F_I:
      base = NEED_I;
      lim = 4;
      break;
   case SGX_F_P:
      base = NEED_P;
      lim = 4;
      break;
   case SGX_F_IDX:
      base = NEED_IDX;
      lim = 4;
      break;
   case SGX_F_IXSA:
      base = NEED_IDX + 1;
      lim = 1;
      break;
   default:
      return false;
   }
   unsigned lo = r->file == SGX_F_IXSA ? 0 : r->n, hi = lo;
   if (r->file != SGX_F_V && r->file != SGX_F_IXSA) {
      hi += r->step && rpt > 1 ? rpt - 1 : 0;
      if (r->h16) {
         lo /= 2;
         hi /= 2;
      }
   }
   bool any = false;
   for (unsigned k = lo; k <= hi && k < lim; k++) {
      any |= BITSET_TEST(nd, base + k);
      if (mark)
         BITSET_SET(nd, base + k);
   }
   return any;
}

static void
mark_helpers(struct sgx_ctx *c)
{
   unsigned nv = util_dynarray_num_elements(&c->vregs, struct sgx_vreg);
   BITSET_WORD *nd = rzalloc_array(c, BITSET_WORD, BITSET_WORDS(NEED_V + nv));
   /* (a quad vote's branch: whichever instance decides it must have its
    * predicate) */
   bool any = c->group_own >= 0;
   list_for_each_entry (struct sgx_ins, i, &c->ins, link) {
      if (i->kind == SGX_INS_ALU &&
          (i->form == SGX_OP_FDSX || i->form == SGX_OP_FDSY)) {
         for (unsigned k = i->ndst; k < i->nops; k++)
            need_ref(nd, &i->op[k], i->rpt, true);
         any = true;
      } else if (i->kind == SGX_INS_SAMPLE && i->smp->dependent) {
         need_ref(nd, &i->op[1], 1, true);
         /* and a gradient sample's gradients: the quad's first instance's
          * may be read */
         if (i->smp->lod == 3)
            need_ref(nd, &i->op[2], 1, true);
         any = true;
      }
   }
   if (!any)
      return;
   list_for_each_entry (struct sgx_ins, i, &c->ins, link)
      if (i->kind == SGX_INS_BR && i->pred)
         BITSET_SET(nd, NEED_P + (i->pred & 3) - 1);
   for (bool progress = true; progress;) {
      progress = false;
      list_for_each_entry (struct sgx_ins, i, &c->ins, link) {
         if (c->core->deriv_samples && i->kind == SGX_INS_SAMPLE &&
             i->smp->dependent && !i->noskip &&
             need_ref(nd, &i->op[0], i->rpt, false)) {
            /* the texel the derivative reads: emit it with skipinv clear
             * and keep its coordinate, LOD/bias, gradients and state live
             * in the helper instances too */
            i->noskip = true;
            progress = true;
            for (unsigned k = 1; k < i->nops; k++)
               need_ref(nd, &i->op[k], i->rpt, true);
            if (i->pred)
               BITSET_SET(nd, NEED_P + (i->pred & 3) - 1);
            continue;
         }
         if (i->kind != SGX_INS_ALU || i->noskip)
            continue;
         bool hit =
            i->writes_pred && BITSET_TEST(nd, NEED_P + i->writes_pred - 1);
         for (unsigned k = 0; k < i->ndst && !hit; k++)
            hit = need_ref(nd, &i->op[k], i->rpt, false);
         if (!hit)
            continue;
         i->noskip = true;
         progress = true;
         for (unsigned k = i->ndst; k < i->nops; k++)
            need_ref(nd, &i->op[k], i->rpt, true);
         if (i->pred)
            BITSET_SET(nd, NEED_P + (i->pred & 3) - 1);
      }
   }
}

/* ------------------------------------------------------------------------
 * liveness and register allocation */

static void
touch(struct sgx_ctx *c, const struct sgx_ref *r, int at, unsigned span)
{
   if (r->file != SGX_F_V)
      return;
   struct sgx_vreg *v = sgx_vreg(c, r->n);
   (void)span;
   if (v->first < 0 || at < v->first)
      v->first = at;
   if (at > v->last)
      v->last = at;
}

/* Temporaries in PA registers the program no longer needs: an input after
 * its last read, any PA register below the count the program has anyway
 * (fragment: iterations and color; vertex: the attributes it reads).
 * Fewer temporaries per instance, more instances resident. */
/* A 32-bit vreg nothing reads or writes as a run (no repeat steps through
 * it) becomes one vreg per component: each is allocated, or placed in PA,
 * for its own live range (a vec4 built a component at a time). */
static void
split_vregs(struct sgx_ctx *c)
{
   if (sgx_debug(c, SGX_DBG_NO_SPLIT))
      return;
   unsigned nv = util_dynarray_num_elements(&c->vregs, struct sgx_vreg);
   bool *run = calloc(nv, sizeof(bool));
   list_for_each_entry (struct sgx_ins, i, &c->ins, link)
      for (unsigned k = 0; k < i->nops; k++)
         if (i->op[k].file == SGX_F_V && i->op[k].n < nv &&
             (i->op[k].h16 || (i->op[k].step && i->rpt > 1) ||
              /* (a gradient sample's four, read from its src2 on) */
              (i->kind == SGX_INS_SAMPLE && k == 2 && i->smp->lod == 3)))
            run[i->op[k].n] = true;
   int *split = malloc(nv * 16 * sizeof(int));
   for (unsigned v = 0; v < nv * 16; v++)
      split[v] = -1;
   list_for_each_entry (struct sgx_ins, i, &c->ins, link) {
      for (unsigned k = 0; k < i->nops; k++) {
         struct sgx_ref *r = &i->op[k];
         if (r->file != SGX_F_V || r->n >= nv || run[r->n])
            continue;
         struct sgx_vreg *x = sgx_vreg(c, r->n);
         if (x->half || x->size < 2 || x->size > 16)
            continue;
         int *slot = &split[r->n * 16 + r->comp];
         if (*slot < 0)
            *slot = new_vreg(c, 1);
         r->n = *slot;
         r->comp = 0;
      }
   }
   free(split);
   free(run);
}

/* A repeat whose source vreg dies here, read at the component its
 * destination writes and stepping with it, writes in place: iteration k
 * reads component k before writing it, and no later iteration reads what an
 * earlier one wrote (fmad pa0, pa0, pa4, pa8 rpt=4). The
 * destination vreg becomes the source's, so a mat4 * v chain needs one
 * register run, not two. */
static void
coalesce_repeats(struct sgx_ctx *c)
{
   if (sgx_debug(c, SGX_DBG_NO_COALESCE))
      return;
   unsigned nv = util_dynarray_num_elements(&c->vregs, struct sgx_vreg);
   list_for_each_entry (struct sgx_ins, i, &c->ins, link) {
      if (i->kind != SGX_INS_ALU || i->rpt < 2 || i->ndst != 1 || i->pred ||
          i->form == SGX_OP_FDSX || i->form == SGX_OP_FDSY || is_fdp(i->form))
         continue;
      struct sgx_ref d = i->op[0];
      if (d.file != SGX_F_V || d.h16 || !d.step || d.n >= nv)
         continue;
      struct sgx_vreg *t1 = sgx_vreg(c, d.n);
      if (t1->half || t1->first != (int)(2 * i->ip) ||
          (int)d.n == c->keep_vreg || (int)d.n == c->face_vreg)
         continue;
      int src = -1;
      for (unsigned k = 1; k < i->nops; k++) {
         const struct sgx_ref *r = &i->op[k];
         if (r->file != SGX_F_V || r->n == d.n || r->h16 || !r->step ||
             r->comp != d.comp)
            continue;
         struct sgx_vreg *t0 = sgx_vreg(c, r->n);
         if (!t0->half && t0->last == (int)(2 * i->ip) &&
             (int)r->n != c->keep_vreg && (int)r->n != c->face_vreg &&
             (int)r->n != c->face_f32)
            src = r->n;
         break;
      }
      if (src < 0)
         continue;
      /* every other operand naming the source reads it the same way */
      bool ok = true;
      for (unsigned k = 1; k < i->nops && ok; k++) {
         const struct sgx_ref *r = &i->op[k];
         if (r->file == SGX_F_V && r->n == (unsigned)src)
            ok = r->comp == d.comp && r->step && !r->h16;
      }
      if (!ok)
         continue;
      struct sgx_vreg *t0 = sgx_vreg(c, src);
      unsigned from = d.n;
      list_for_each_entry (struct sgx_ins, j, &c->ins, link)
         for (unsigned k = 0; k < j->nops; k++)
            if (j->op[k].file == SGX_F_V && j->op[k].n == from)
               j->op[k].n = src;
      t0->last = t1->last;
      t0->size = MAX2(t0->size, t1->size);
      t1->first = t1->last = -1;
   }
}

struct loop_span {
   int head, tail;
};

/* place_in_o's candidates: ok[v], every reference of v can name O;
 * inplace[v], the output register an explicit output write reading v, aligned,
 * where v dies, puts it in (-1: none) */
/* In a vertex program, a value that an instruction with skipinv clear reads
 * or writes stays in r: that instruction runs on the invalid instances too,
 * whose output and attribute registers may not be backed (#279: the group
 * vote's slot addresses in o2-o4 faulted at page 0). Clears ok[] for those */
static void
keep_noskip_in_r(struct sgx_ctx *c, unsigned nv, bool *ok)
{
   if (c->stage != MESA_SHADER_VERTEX && c->group_own < 0)
      return;
   list_for_each_entry (struct sgx_ins, i, &c->ins, link) {
      if (!i->noskip)
         continue;
      for (unsigned k = 0; k < i->nops; k++)
         if (i->op[k].file == SGX_F_V && i->op[k].n < nv)
            ok[i->op[k].n] = false;
   }
}

static void
o_candidates(struct sgx_ctx *c, unsigned nv, int *inplace, bool *ok)
{
   /* the in-place step: an explicit output write reading, aligned, a vreg
    * that dies there */
   for (unsigned v = 0; v < nv; v++)
      inplace[v] = -1;
   list_for_each_entry (struct sgx_ins, i, &c->ins, link) {
      const struct sgx_ref *d = &i->op[0];
      if (i->kind != SGX_INS_ALU || i->ndst != 1 || i->pred ||
          d->file != SGX_F_O || !d->step || i->form == SGX_OP_FDSX ||
          i->form == SGX_OP_FDSY || is_fdp(i->form))
         continue;
      for (unsigned k = 1; k < i->nops; k++) {
         const struct sgx_ref *r = &i->op[k];
         if (r->file != SGX_F_V || r->n >= nv || r->h16 ||
             (i->rpt > 1 && !r->step) || r->comp > d->n ||
             sgx_vreg(c, r->n)->last != (int)(2 * i->ip))
            continue;
         bool good = true;
         for (unsigned j = 1; j < i->nops && good; j++)
            if (j != k && i->op[j].file == SGX_F_V && i->op[j].n == r->n)
               good = i->op[j].comp == r->comp && i->op[j].step == r->step &&
                      !i->op[j].h16;
         if (good)
            inplace[r->n] = d->n - r->comp;
         break;
      }
   }
   for (unsigned v = 0; v < nv; v++) {
      struct sgx_vreg *r = sgx_vreg(c, v);
      ok[v] = r->first >= 0 && !r->pa && !r->half && (int)v != c->keep_vreg &&
              (int)v != c->face_vreg && (int)v != c->face_f32;
   }
   keep_noskip_in_r(c, nv, ok);
   list_for_each_entry (struct sgx_ins, i, &c->ins, link) {
      for (unsigned k = 0; k < i->nops; k++) {
         const struct sgx_ref *r = &i->op[k];
         if (r->file != SGX_F_V || r->n >= nv)
            continue;
         struct sgx_ref x = *r;
         x.file = SGX_F_O;
         if (i->kind != SGX_INS_ALU || r->h16 || !slot_ok(i->form, k, &x))
            ok[r->n] = false;
      }
   }
}

/* Vertex shader: temporaries in output registers before the program's
 * first write of them (a mat4 * v accumulator in the o0-o3 it ends in, in
 * place at the last step, as coalesce_repeats). Outputs are read back like
 * any source; only their final value leaves the shader. */
static void
place_in_o(struct sgx_ctx *c, const BITSET_WORD *six, unsigned nins,
           const struct loop_span *loops, unsigned nloops, const unsigned *minb)
{
   if (sgx_debug(c, SGX_DBG_NO_OUT))
      return;
   unsigned nv = util_dynarray_num_elements(&c->vregs, struct sgx_vreg);
   unsigned end = 2 * nins + 2, no = 0;
   int from[128];
   for (unsigned p = 0; p < 128; p++)
      from[p] = -1;
   list_for_each_entry (struct sgx_ins, i, &c->ins, link) {
      for (unsigned k = 0; k < i->nops; k++) {
         const struct sgx_ref *r = &i->op[k];
         if (r->file != SGX_F_O)
            continue;
         /* (an fdp's or fdpc's destination is its result register alone:
          * counted upward by rpt, plane 7's distance ran one past the last
          * output, and a temporary placed there read back garbage) */
         unsigned n = r->step && i->rpt > 1 &&
                            !(k < i->ndst && is_fdp(i->form))
                         ? i->rpt
                         : 1;
         int at = 2 * i->ip + (k < i->ndst && (i->rpt == 1 || is_fdp(i->form)));
         for (unsigned j = r->n; j < r->n + n && j < 128; j++) {
            if (from[j] < 0 || at < from[j])
               from[j] = at;
            no = MAX2(no, j + 1);
         }
      }
   }
   for (unsigned p = 0; p < no; p++)
      for (unsigned l = 0; l < nloops; l++)
         if (from[p] > loops[l].head && from[p] <= loops[l].tail)
            from[p] = loops[l].head;
   int *inplace = malloc(nv * sizeof(int));
   bool *ok = calloc(nv, sizeof(bool));
   o_candidates(c, nv, inplace, ok);
   /* what the placed vregs hold, per register */
   BITSET_WORD *busy =
      rzalloc_array(c, BITSET_WORD, MAX2(no, 1) * BITSET_WORDS(end));
#define OBUSY(p) (busy + (p) * BITSET_WORDS(end))
   for (unsigned p = 0; p < no; p++)
      if (from[p] >= 0)
         BITSET_SET_RANGE(OBUSY(p), from[p], end - 1);
      else
         BITSET_SET_RANGE(OBUSY(p), 0,
                          end - 1); /* not an output the program writes */
   for (unsigned v = 0; v < nv; v++) {
      struct sgx_vreg *r = sgx_vreg(c, v);
      if (!ok[v])
         continue;
      unsigned lo = r->first, hi = r->last,
               lim = BITSET_TEST(six, v) ? 64 : 128;
      for (unsigned b = minb[v]; b + r->size <= MIN2(no, lim); b++) {
         bool free = true;
         for (unsigned p = b; p < b + r->size && free; p++)
            for (unsigned x = lo; x <= hi && x < end && free; x++)
               free = !BITSET_TEST(OBUSY(p), x) ||
                      ((int)b == inplace[v] && x == hi);
         if (!free)
            continue;
         for (unsigned p = b; p < b + r->size; p++)
            BITSET_SET_RANGE(OBUSY(p), lo, MIN2(hi, end - 1));
         r->o = true;
         r->phys = b;
         break;
      }
   }
#undef OBUSY
   free(ok);
   free(inplace);
}

static void
place_in_pa(struct sgx_ctx *c, const BITSET_WORD *six, unsigned nins,
            const struct loop_span *loops, unsigned nloops,
            const unsigned *minb)
{
   if (sgx_debug(c, SGX_DBG_NO_PA))
      return;
   unsigned nv = util_dynarray_num_elements(&c->vregs, struct sgx_vreg);
   unsigned end = 2 * nins + 2, npa = 0;
   bool input[128] = {0};
   if (c->stage == MESA_SHADER_FRAGMENT) {
      bool real = false;
      for (unsigned i = 0; i < c->n_iters; i++) {
         const struct sgx_iter *it = &c->iters[i];
         npa = MAX2(npa, it->pa + iter_regs(it));
         real |= !it->pointcoord;
      }
      if (!real)
         npa++;
      for (unsigned p = 0; p < npa && p < 128; p++)
         input[p] = true;
      npa = MAX2(npa, c->color_pa + 1);
      if (c->has_depth)
         npa = MAX2(npa, c->depth_pa + 1);
   }
   /* what the program does with PA itself: inputs busy until their last
    * read, a written register (color, depth) from its write to the end */
   int last[128], first_w[128];
   for (unsigned p = 0; p < 128; p++)
      last[p] = first_w[p] = -1;
   list_for_each_entry (struct sgx_ins, i, &c->ins, link) {
      /* a finalizer that samples a non-dependent texture with USSE code
       * reads the coordinate's plain iteration there */
      if (i->kind == SGX_INS_SAMPLE && !i->smp->dependent &&
          i->smp->coord_pa >= 0) {
         for (unsigned n = 0; n < c->n_iters; n++) {
            const struct sgx_iter *it = &c->iters[n];
            if (it->sample || (int)it->pa != i->smp->coord_pa)
               continue;
            for (unsigned j = it->pa; j < it->pa + iter_regs(it) && j < 128;
                 j++)
               last[j] = MAX2(last[j], (int)(2 * i->ip));
         }
      }
      for (unsigned k = 0; k < i->nops; k++) {
         const struct sgx_ref *r = &i->op[k];
         if (r->file != SGX_F_PA)
            continue;
         unsigned lo = r->h16 ? r->n / 2 : r->n;
         unsigned n = r->step && i->rpt > 1 ? i->rpt : 1;
         for (unsigned j = lo; j < lo + n && j < 128; j++) {
            if (k < i->ndst) {
               /* (a single instruction reads before it writes: the color's
                * own sources may sit in the color register) */
               if (first_w[j] < 0)
                  first_w[j] = 2 * i->ip + (i->rpt == 1 || is_fdp(i->form));
            } else {
               last[j] = MAX2(last[j], (int)(2 * i->ip));
               if (c->stage == MESA_SHADER_VERTEX)
                  input[j] = true;
            }
         }
      }
   }
   if (c->stage == MESA_SHADER_VERTEX)
      for (unsigned p = 0; p < 128; p++)
         if (input[p])
            npa = p + 1;
   /* in a loop, the next iteration reads (and writes) it again: busy over
    * the whole loop */
   for (bool changed = true; changed;) {
      changed = false;
      for (unsigned p = 0; p < 128; p++) {
         for (unsigned l = 0; l < nloops; l++) {
            if (last[p] >= loops[l].head && last[p] < loops[l].tail) {
               last[p] = loops[l].tail;
               changed = true;
            }
            if (first_w[p] > loops[l].head && first_w[p] <= loops[l].tail) {
               first_w[p] = loops[l].head;
               changed = true;
            }
         }
      }
   }
   if (!npa)
      return;
   BITSET_WORD *busy = rzalloc_array(c, BITSET_WORD, npa * BITSET_WORDS(end));
#define BUSY(p) (busy + (p) * BITSET_WORDS(end))
   for (unsigned p = 0; p < npa; p++) {
      if (!input[p] && c->stage == MESA_SHADER_VERTEX) {
         BITSET_SET_RANGE(BUSY(p), 0, end - 1);
         continue;
      }
      if (input[p] && last[p] >= 0)
         BITSET_SET_RANGE(BUSY(p), 0, last[p]);
      if (first_w[p] >= 0)
         BITSET_SET_RANGE(BUSY(p), first_w[p], end - 1);
   }
   /* a vreg every reference of which can name PA, but not one an output
    * write would put in place (place_in_o) */
   bool *ok = rzalloc_array(c, bool, nv);
   for (unsigned v = 0; v < nv; v++)
      ok[v] = sgx_vreg(c, v)->first >= 0 && (int)v != c->keep_vreg &&
              (int)v != c->face_vreg && (int)v != c->face_f32;
   keep_noskip_in_r(c, nv, ok);
   if (c->stage == MESA_SHADER_VERTEX && !sgx_debug(c, SGX_DBG_NO_OUT)) {
      int *oin = malloc(nv * sizeof(int));
      bool *ook = calloc(nv, sizeof(bool));
      o_candidates(c, nv, oin, ook);
      for (unsigned v = 0; v < nv; v++)
         if (oin[v] >= 0 && ook[v])
            ok[v] = false;
      free(oin);
      free(ook);
   }
   list_for_each_entry (struct sgx_ins, i, &c->ins, link) {
      for (unsigned k = 0; k < i->nops; k++) {
         const struct sgx_ref *r = &i->op[k];
         if (r->file != SGX_F_V || r->n >= nv)
            continue;
         struct sgx_ref x = *r;
         x.file = SGX_F_PA;
         if (i->kind != SGX_INS_ALU || !slot_ok(i->form, k, &x))
            ok[r->n] = false;
      }
   }
   /* in place: a repeat that reads, at the components it writes and stepping
    * with them, an input for the last time may write over that input
    * (coalesce_repeats' rule). A vreg written by several such repeats (sw
    * a.zxyw * b: 1 + 2 + 1 components) takes those that agree with the
    * first one's base: inplace[v] is that base, ipt the point of each
    * component's in-place write */
   int *inplace = malloc(nv * sizeof(int));
   int *ipt = malloc(nv * 16 * sizeof(int));
   for (unsigned v = 0; v < nv; v++)
      inplace[v] = -1;
   for (unsigned v = 0; v < nv * 16; v++)
      ipt[v] = -1;
   list_for_each_entry (struct sgx_ins, i, &c->ins, link) {
      const struct sgx_ref *d = &i->op[0];
      if (i->kind != SGX_INS_ALU || i->rpt < 2 || i->ndst != 1 || i->pred ||
          d->file != SGX_F_V || d->h16 || !d->step || d->n >= nv ||
          d->comp + i->rpt > 16 || i->form == SGX_OP_FDSX ||
          i->form == SGX_OP_FDSY || is_fdp(i->form))
         continue;
      int base = -1;
      for (unsigned k = 1; k < i->nops && base < 0; k++) {
         const struct sgx_ref *r = &i->op[k];
         if (r->file == SGX_F_PA && r->step && !r->h16 && r->n >= d->comp &&
             r->n + i->rpt <= npa)
            base = r->n - d->comp;
      }
      bool good = base >= 0;
      for (unsigned j = 0; good && j < i->rpt; j++)
         good = last[base + d->comp + j] == (int)(2 * i->ip);
      /* (every operand naming those registers reads them aligned) */
      for (unsigned k = 1; good && k < i->nops; k++) {
         const struct sgx_ref *r = &i->op[k];
         if (r->file == SGX_F_PA &&
             r->n + (r->step ? i->rpt : 1) > (unsigned)base + d->comp &&
             r->n < (unsigned)base + d->comp + i->rpt)
            good = r->step && !r->h16 && r->n == (unsigned)base + d->comp;
      }
      if (!good)
         continue;
      if (inplace[d->n] == -1)
         inplace[d->n] = base;
      else if (inplace[d->n] != base)
         continue; /* (the first one's base stands) */
      for (unsigned j = 0; j < i->rpt; j++)
         ipt[d->n * 16 + d->comp + j] = 2 * i->ip;
   }
   /* each component's own last use (a 32-bit vreg's register k is free
    * once component k is: the color's first pck reads .x, its second .z) */
   int *lastc = malloc(nv * 16 * sizeof(int)),
       *firstc = malloc(nv * 16 * sizeof(int));
   bool *odd = calloc(nv, sizeof(bool));
   for (unsigned v = 0; v < nv * 16; v++) {
      lastc[v] = -1;
      firstc[v] = INT_MAX;
   }
   list_for_each_entry (struct sgx_ins, i, &c->ins, link) {
      for (unsigned k = 0; k < i->nops; k++) {
         const struct sgx_ref *r = &i->op[k];
         if (r->file != SGX_F_V || r->n >= nv)
            continue;
         bool half = sgx_vreg(c, r->n)->half;
         if (r->h16 != half) {
            odd[r->n] = true;
            continue;
         }
         /* (an F16 vreg by register: a repeat steps a register at a time;
          * a dependent F16 sample writes two) */
         unsigned n = r->step && i->rpt > 1 ? i->rpt : 1;
         if (i->kind == SGX_INS_SAMPLE && k < i->ndst && i->smp->f16_return)
            n = 2;
         /* (a gradient sample reads four from its src2; a sample's state in
          * temporaries, all four words) */
         if (i->kind == SGX_INS_SAMPLE &&
             ((k == 2 && i->smp->lod == 3) || (k == 3 && i->smp->state_reg)))
            n = 4;
         unsigned first = half ? r->comp / 2 : r->comp;
         bool early = (i->rpt > 1 && !is_fdp(i->form)) ||
                      i->kind == SGX_INS_SAMPLE ||
                      (i->kind == SGX_INS_ALU &&
                       (i->form == SGX_OP_FDSX || i->form == SGX_OP_FDSY));
         int at = 2 * i->ip + (k < i->ndst && !early);
         for (unsigned j = first; j < first + n && j < 16; j++) {
            lastc[r->n * 16 + j] = MAX2(lastc[r->n * 16 + j], at);
            firstc[r->n * 16 + j] = MIN2(firstc[r->n * 16 + j], at);
         }
      }
   }
   for (unsigned v = 0; v < nv; v++) {
      struct sgx_vreg *r = sgx_vreg(c, v);
      int m = -1, f = INT_MAX;
      for (unsigned j = 0; j < 16; j++) {
         m = MAX2(m, lastc[v * 16 + j]);
         f = MIN2(f, firstc[v * 16 + j]);
      }
      /* (a loop keeps it all: the allocator's range) */
      if ((r->half ? (r->size + 1) / 2 : r->size) > 16 || m < r->last ||
          f > r->first || odd[v]) {
         for (unsigned j = 0; j < 16; j++) {
            lastc[v * 16 + j] = r->last;
            firstc[v * 16 + j] = r->first;
         }
      }
   }
   for (unsigned v = 0; v < nv; v++) {
      struct sgx_vreg *r = sgx_vreg(c, v);
      if (!ok[v])
         continue;
      unsigned regs = r->half ? (r->size + 1) / 2 : r->size;
      unsigned lim = r->half ? 32 : BITSET_TEST(six, v) ? 64 : 128;
      unsigned lo = r->first, hi = r->last;
      for (unsigned b = minb[v]; b + regs <= MIN2(npa, lim); b++) {
         bool free = true;
         for (unsigned p = b; p < b + regs && free; p++) {
            unsigned l = MIN2(MAX2(firstc[v * 16 + p - b], (int)lo), (int)hi);
            unsigned h = (unsigned)MAX2(lastc[v * 16 + p - b], (int)l);
            for (unsigned x = l; x <= h && x < end && free; x++)
               free = !BITSET_TEST(BUSY(p), x) ||
                      ((int)b == inplace[v] && (int)x == ipt[v * 16 + p - b]);
         }
         if (!free)
            continue;
         for (unsigned p = b; p < b + regs; p++) {
            unsigned l = MIN2(MAX2(firstc[v * 16 + p - b], (int)lo), (int)hi);
            unsigned h = (unsigned)MAX2(lastc[v * 16 + p - b], (int)l);
            BITSET_SET_RANGE(BUSY(p), l, MIN2(h, end - 1));
         }
         r->pa = true;
         r->phys = b;
         break;
      }
   }
   free(inplace);
   free(ipt);
   free(lastc);
   free(firstc);
   free(odd);
#undef BUSY
}

static bool
allocate(struct sgx_ctx *c)
{
   split_vregs(c);
   unsigned nv = util_dynarray_num_elements(&c->vregs, struct sgx_vreg);
   int ip = 0;
   struct loop_span loops[64];
   unsigned nloops = 0;
   int label_ip[256];
   for (unsigned i = 0; i < 256; i++)
      label_ip[i] = -1;

   /* uses at 2*ip, writes at 2*ip+1, except that a repeated instruction's
    * destination is live while it reads (iterations interleave; not fdp's,
    * which writes once, after its last read), and so is a derivative's (a
    * neighbor instance reads the source after this one has written) */
   bool *first_is_read = calloc(nv, sizeof(bool));
   list_for_each_entry (struct sgx_ins, i, &c->ins, link) {
      i->ip = ip;
      if (i->kind == SGX_INS_LABEL && i->label < 256)
         label_ip[i->label] = ip;
      if (i->kind == SGX_INS_BR && i->label < 256 && label_ip[i->label] >= 0 &&
          nloops < 64) {
         loops[nloops].head = 2 * label_ip[i->label];
         loops[nloops++].tail = 2 * ip + 1;
      }
      for (unsigned k = i->ndst; k < i->nops; k++) {
         const struct sgx_ref *r = &i->op[k];
         if (r->file == SGX_F_V && sgx_vreg(c, r->n)->first < 0)
            first_is_read[r->n] = true;
         touch(c, r, 2 * ip, 0);
      }
      bool early = (i->rpt > 1 && !is_fdp(i->form)) ||
                   i->kind == SGX_INS_SAMPLE ||
                   (i->kind == SGX_INS_ALU &&
                    (i->form == SGX_OP_FDSX || i->form == SGX_OP_FDSY));
      for (unsigned k = 0; k < i->ndst; k++)
         touch(c, &i->op[k], early ? 2 * ip : 2 * ip + 1, 0);
      /* a predicated write keeps the old value */
      if (i->pred && i->ndst && i->op[0].file == SGX_F_V)
         touch(c, &i->op[0], 2 * ip, 0);
      ip++;
   }
   /* loops: anything live across the back edge lives through the whole loop */
   bool changed = true;
   while (changed) {
      changed = false;
      for (unsigned v = 0; v < nv; v++) {
         struct sgx_vreg *r = sgx_vreg(c, v);
         if (r->first < 0)
            continue;
         for (unsigned l = 0; l < nloops; l++) {
            int h = loops[l].head, t = loops[l].tail;
            bool overlaps = r->first <= t && r->last >= h;
            bool inside = r->first >= h && r->last <= t;
            if (overlaps && (!inside || first_is_read[v])) {
               if (r->first > h) {
                  r->first = h;
                  changed = true;
               }
               if (r->last < t) {
                  r->last = t;
                  changed = true;
               }
            }
         }
      }
   }
   free(first_is_read);
   coalesce_repeats(c);

   /* F16 values in r0-r31: under format select an F16 operand's number
    * counts halves, so only those registers can be named */
   struct ra_regs *regs = ra_alloc_reg_set(c, NUM_TEMPS, true);
   struct ra_class *cls[17] = {0}, *cls_h[17] = {0}, *cls_6[17] = {0};
   struct ra_class *cls_b[4] = {0},
                   *cls_b6[4] = {0}; /* one register from b up */
   for (unsigned b = 1; b < 4; b++) {
      cls_b[b] = ra_alloc_contig_reg_class(regs, 1);
      cls_b6[b] = ra_alloc_contig_reg_class(regs, 1);
      for (unsigned r = b; r < NUM_TEMPS; r++)
         ra_class_add_reg(cls_b[b], r);
      for (unsigned r = b; r < 64; r++)
         ra_class_add_reg(cls_b6[b], r);
   }
   for (unsigned s = 1; s <= 16; s++) {
      cls[s] = ra_alloc_contig_reg_class(regs, s);
      for (unsigned b = 0; b + s <= NUM_TEMPS; b++)
         ra_class_add_reg(cls[s], b);
      cls_h[s] = ra_alloc_contig_reg_class(regs, s);
      for (unsigned b = 0; b + s <= 32; b++)
         ra_class_add_reg(cls_h[s], b);
      cls_6[s] = ra_alloc_contig_reg_class(regs, s);
      for (unsigned b = 0; b + s <= 64; b++)
         ra_class_add_reg(cls_6[s], b);
   }
   ra_set_finalize(regs, NULL);
   /* (an f32 operand beside an F16 one has a 6-bit number too: r0-r63) */
   BITSET_WORD *six = rzalloc_array(c, BITSET_WORD, BITSET_WORDS(nv));
   list_for_each_entry (struct sgx_ins, i, &c->ins, link) {
      bool fmt = false;
      for (unsigned k = 0; k < i->nops; k++)
         fmt |= i->op[k].h16 && i->op[k].file != SGX_F_K &&
                i->form != SGX_OP_FMAD16;
      for (unsigned k = 0; fmt && k < i->nops; k++)
         if (i->op[k].file == SGX_F_V && i->op[k].n < nv)
            BITSET_SET(six, i->op[k].n);
   }
   /* a 32-bit vreg needs only the components something names (a bool's
    * mask vreg of 4 written in .x) */
   unsigned *used = calloc(nv, sizeof(unsigned));
   bool *halfref = calloc(nv, sizeof(bool));
   list_for_each_entry (struct sgx_ins, i, &c->ins, link) {
      for (unsigned k = 0; k < i->nops; k++) {
         const struct sgx_ref *r = &i->op[k];
         if (r->file != SGX_F_V || r->n >= nv)
            continue;
         halfref[r->n] |= r->h16;
         used[r->n] =
            MAX2(used[r->n], r->comp + (r->step && i->rpt > 1 ? i->rpt : 1));
      }
   }
   for (unsigned v = 0; v < nv; v++) {
      struct sgx_vreg *r = sgx_vreg(c, v);
      if (!r->half && !halfref[v] && used[v] && used[v] < r->size)
         r->size = used[v];
   }
   free(used);
   free(halfref);
   /* an fdp's result register sits rpt - 1 above its operand number */
   unsigned *minb = calloc(nv, sizeof(unsigned));
   list_for_each_entry (struct sgx_ins, i, &c->ins, link)
      if (i->kind == SGX_INS_ALU && is_fdp(i->form) &&
          i->op[0].file == SGX_F_V && i->op[0].n < nv)
         minb[i->op[0].n] = MAX2(minb[i->op[0].n], i->rpt - 1u);
   place_in_pa(c, six, ip, loops, nloops, minb);
   if (c->stage == MESA_SHADER_VERTEX)
      place_in_o(c, six, ip, loops, nloops, minb);
   struct ra_graph *g = ra_alloc_interference_graph(regs, nv);
   for (unsigned v = 0; v < nv; v++) {
      struct sgx_vreg *r = sgx_vreg(c, v);
      unsigned regs = r->half ? (r->size + 1) / 2 : r->size;
      if (minb[v] && !r->half && regs <= 1)
         ra_set_node_class(
            g, v, (BITSET_TEST(six, v) ? cls_b6 : cls_b)[MIN2(minb[v], 3)]);
      else
         ra_set_node_class(
            g, v,
            (r->half               ? cls_h
             : BITSET_TEST(six, v) ? cls_6
                                   : cls)[MIN2(MAX2(regs, 1), 16)]);
   }
   for (unsigned a = 0; a < nv; a++) {
      struct sgx_vreg *x = sgx_vreg(c, a);
      if (x->first < 0 || x->pa || x->o)
         continue;
      for (unsigned b = a + 1; b < nv; b++) {
         struct sgx_vreg *y = sgx_vreg(c, b);
         if (y->first >= 0 && !y->pa && !y->o && x->first <= y->last &&
             y->first <= x->last)
            ra_add_node_interference(g, a, b);
      }
   }
   free(minb);
   if (!ra_allocate(g)) {
      sgx_fail(c, "out of temporaries (no spilling yet)");
      return false;
   }
   c->n_temps = 0;
   for (unsigned v = 0; v < nv; v++) {
      struct sgx_vreg *r = sgx_vreg(c, v);
      if (r->first < 0 || r->pa || r->o)
         continue;
      r->phys = ra_get_node_reg(g, v);
      c->n_temps =
         MAX2(c->n_temps, r->phys + (r->half ? (r->size + 1) / 2 : r->size));
   }
   return true;
}

/* ------------------------------------------------------------------------
 * encoding */

/* constants -> SA slots by format: f32 one each; F16 two per slot, by pairs
 * of constant numbers (2m, 2m+1); C10 three per slot, constant k of a
 * 4-aligned group at bits 20 - 10 * (k % 4) */
static void
uniform_layout(struct sgx_ctx *c)
{
   c->n_sa = 0;
   int pair_slot = -1, pair = -1, grp_slot = -1, grp = -1;
   for (unsigned k = 0; k < ARRAY_SIZE(c->const_used); k++) {
      c->const_slot[k] = -1;
      c->const_shift[k] = 0;
      if (!c->const_used[k])
         continue;
      unsigned fmt = c->const_fmt[k] ? c->const_fmt[k] : 1;
      if (fmt == 2 || fmt == 5) {
         if (pair != (int)(k / 2)) {
            pair = k / 2;
            pair_slot = c->n_sa++;
         }
         c->const_slot[k] = pair_slot;
         c->const_shift[k] = (k & 1) * 16;
      } else if (fmt == 4) {
         /* C10 on its own (a lowp vector's w): channel 0 of a slot */
         c->const_slot[k] = c->n_sa++;
      } else if (fmt == 3) {
         if (grp != (int)(k / 4)) {
            grp = k / 4;
            grp_slot = c->n_sa++;
         }
         c->const_slot[k] = grp_slot;
         c->const_shift[k] = 20 - 10 * (k % 4);
      } else {
         c->const_slot[k] = c->n_sa++;
      }
   }
   for (unsigned i = 0; i < c->n_lits; i++)
      c->lit_slot[i] = c->n_sa++;
}

/* the slots an operand reads: first, and how many (a stepping repeat) */
static bool
operand_slots(const struct sgx_ctx *c, const struct sgx_ins *i,
              const struct sgx_ref *r, unsigned *first, unsigned *n)
{
   if (r->file == SGX_F_U)
      *first = c->const_slot[r->n];
   else if (r->file == SGX_F_LIT)
      *first = c->lit_slot[r->n];
   else
      return false;
   unsigned rpt = r->step && i->rpt > 1 ? i->rpt : 1;
   unsigned half = r->h16 && r->file == SGX_F_U ? c->const_shift[r->n] / 16 : 0;
   *n = r->h16 ? (half + rpt + 1) / 2 : rpt;
   return true;
}

/* The dependent samples' texture state blocks: one for each way a unit is
 * read (sampler, F16 return, texelFetch, plane), shared by the samples that
 * read it that way (a blur's taps of one texture use one block, not one
 * each). A sample with its state in registers reads no block, but the driver
 * still binds its unit through one: one block a unit for those. Returns the
 * number of blocks. */
static unsigned
dep_states(struct sgx_ctx *c)
{
   unsigned n = 0;
   for (unsigned i = 0; i < c->n_samples; i++) {
      struct sgx_sample *s = c->samples[i];
      if (!s->dependent)
         continue;
      s->state = n;
      for (unsigned j = 0; j < i; j++) {
         const struct sgx_sample *t = c->samples[j];
         if (t->dependent && t->sampler == s->sampler &&
             t->state_reg == s->state_reg &&
             (s->state_reg || (t->f16_return == s->f16_return &&
                               t->fetch == s->fetch && t->plane == s->plane))) {
            s->state = t->state;
            break;
         }
      }
      if (s->state == n)
         n++;
   }
   return n;
}

/* An instruction names sa0-sa127. The constants go from sa_base, a
 * fragment program's dependent texture state blocks (4 dwords each,
 * dep_states) after them. When the slots don't fit, every slot also gets
 * block word slot + 1 (ld.a.d's offset #i reads base + 4 * (i + 1): iso
 * sanity_st), indexed arrays that fit whole and then the most-used constants
 * stay in SA, and mem_index / mem_uniforms load the rest. */
static void
place_constants(struct sgx_ctx *c)
{
   unsigned deps = c->n_dep_states = dep_states(c);
   unsigned budget = 128 - c->sa_base - MIN2(4 * deps, 128 - c->sa_base);
   c->mem_dwords = c->n_mem_bases = 0;
   for (unsigned s = 0; s < c->n_sa; s++)
      c->slot_sa[s] = s;
   c->n_sa_phys = c->n_sa;
   if (c->n_sa <= budget)
      return;

   unsigned nb = DIV_ROUND_UP(c->n_sa, 128);
   if (nb > SGX_MAX_MEM_BASES) {
      sgx_fail(c, "too many constants for the memory block");
      return;
   }
   unsigned room = budget > nb ? budget - nb : 0, kept = 0;
   unsigned *uses = calloc(c->n_sa, sizeof(*uses));
   bool *keep = calloc(c->n_sa, sizeof(*keep));
   list_for_each_entry (struct sgx_ins, i, &c->ins, link) {
      unsigned s, n;
      for (unsigned k = i->ndst; k < i->nops; k++)
         if (operand_slots(c, i, &i->op[k], &s, &n))
            for (unsigned j = 0; j < n && s + j < c->n_sa; j++)
               uses[s + j]++;
   }
   /* indexed arrays whole (sa[idx1 + n]), smallest first; the others are
    * read from memory (mem_index) */
   bool *done = calloc(c->n_ix_arr, sizeof(*done));
   for (;;) {
      int best = -1;
      for (unsigned a = 0; a < c->n_ix_arr; a++)
         if (!done[a] &&
             (best < 0 || c->ix_arr[a].range < c->ix_arr[best].range))
            best = a;
      if (best < 0)
         break;
      done[best] = true;
      unsigned k = c->ix_arr[best].k, need = 0;
      for (unsigned j = 0; j < c->ix_arr[best].range; j++)
         need += !keep[c->const_slot[k + j]];
      if (kept + need > room)
         continue;
      for (unsigned j = 0; j < c->ix_arr[best].range; j++)
         keep[c->const_slot[k + j]] = true;
      kept += need;
   }
   free(done);
   for (; kept < room; kept++) {
      int best = -1;
      for (unsigned s = 0; s < c->n_sa; s++)
         if (!keep[s] && (best < 0 || uses[s] > uses[best]))
            best = s;
      keep[best] = true;
   }
   unsigned p = 0;
   for (unsigned s = 0; s < c->n_sa; s++)
      c->slot_sa[s] = keep[s] ? (int)p++ : -1;
   c->n_mem_bases = nb;
   for (unsigned j = 0; j < nb; j++)
      c->mem_base_sa[j] = p++;
   c->n_sa_phys = p;
   c->mem_dwords = c->n_sa + 1;
   free(uses);
   free(keep);
}

/* An indexed array in memory: its sa[idx1 + j] sequence (pck.s16.f32 t, x;
 * ima16 idx1, t, #1, #sa; mov d, sa[idx1 + j]) becomes
 *    mov x', x; limm l, #max; fminmax x', x', c48, l   (stay in the block)
 *    pck.s16.f32 t, x'
 *    imae.sgn a, t, #4, sa<base> [t2=u32]              (per base used)
 *    ld.a.d d, a, #((s + j) % 128) ...; wdf */
static bool
array_in_sa(const struct sgx_ctx *c, unsigned k)
{
   for (unsigned a = 0; a < c->n_ix_arr; a++) {
      if (c->ix_arr[a].k != k)
         continue;
      for (unsigned j = 0; j < c->ix_arr[a].range; j++)
         if (c->slot_sa[c->const_slot[k + j]] < 0)
            return false;
   }
   return c->slot_sa[c->const_slot[k]] >= 0;
}

static void
mem_index(struct sgx_ctx *c)
{
   if (!c->mem_dwords)
      return;
   list_for_each_entry_safe (struct sgx_ins, ix, &c->ins, link) {
      if (ix->kind != SGX_INS_ALU || ix->form != SGX_OP_IMA16 ||
          ix->op[0].file != SGX_F_IDX || ix->op[3].file != SGX_F_USLOT ||
          array_in_sa(c, ix->op[3].n))
         continue;
      struct sgx_ins *pk = list_entry(ix->link.prev, struct sgx_ins, link);
      if (&pk->link == &c->ins || pk->form != SGX_OP_PCK_S16_F32 ||
          pk->op[0].file != SGX_F_V || ix->op[1].file != SGX_F_V ||
          pk->op[0].n != ix->op[1].n) {
         sgx_fail(c, "indexed uniform: no pck before ima16");
         return;
      }
      unsigned s = c->const_slot[ix->op[3].n], comps = 0;
      for (struct sgx_ins *m = list_entry(ix->link.next, struct sgx_ins, link);
           &m->link != &c->ins && m->form == SGX_OP_MOV &&
           m->op[1].file == SGX_F_IXSA;
           m = list_entry(m->link.next, struct sgx_ins, link))
         comps = MAX2(comps, m->op[1].n + (m->op[1].step ? m->rpt : 1));

      union {
         float f;
         uint32_t u;
      } max = {.f = (float)MAX2((int)(c->n_sa - s - comps), 0)};
      unsigned x0 = new_vreg(c, 1), lim = new_vreg(c, 1);
      struct sgx_ins *mv = ins_alloc(c, SGX_INS_ALU, SGX_OP_MOV);
      mv->nops = 2;
      mv->op[0] = vref(x0, 0);
      mv->op[1] = pk->op[1];
      insert_before(pk, mv);
      struct sgx_ins *li = ins_alloc(c, SGX_INS_ALU, SGX_OP_LIMM);
      li->nops = 2;
      li->op[0] = vref(lim, 0);
      li->op[1] = ref(SGX_F_IMM, max.u);
      insert_before(pk, li);
      struct sgx_ins *cl = ins_alloc(c, SGX_INS_ALU, SGX_OP_FMINMAX);
      cl->nops = 4;
      cl->op[0] = vref(x0, 0);
      cl->op[1] = vref(x0, 0);
      cl->op[2] = cref(48);
      cl->op[3] = vref(lim, 0);
      if (!c->core->fminmax3) {
         /* two-source there (s0 unused): max(x, 0) (sub 1), then
          * min(., lim) (sub 0) */
         cl->op[2] = vref(x0, 0);
         cl->op[3] = cref(48);
         insert_before(pk, cl);
         cl = ins_alloc(c, SGX_INS_ALU, SGX_OP_FMAXMIN);
         cl->nops = 4;
         cl->op[0] = vref(x0, 0);
         cl->op[1] = vref(x0, 0);
         cl->op[2] = vref(x0, 0);
         cl->op[3] = vref(lim, 0);
      }
      insert_before(pk, cl);
      pk->op[1] = vref(x0, 0);

      int addr[SGX_MAX_MEM_BASES];
      for (unsigned b = 0; b < ARRAY_SIZE(addr); b++)
         addr[b] = -1;
      /* a load can write only a temporary or PA: one whose destination is
       * something else (an output register, once fold_movs has folded the
       * mov to it: an indexed uniform straight into a varying) loads into
       * a temporary, moved there after the wdf */
      struct {
         struct sgx_ref to, from;
         unsigned pred;
      } late[64];
      unsigned n_late = 0;
      struct sgx_ins *m = list_entry(ix->link.next, struct sgx_ins, link);
      while (&m->link != &c->ins && m->form == SGX_OP_MOV &&
             m->op[1].file == SGX_F_IXSA) {
         struct sgx_ins *next = list_entry(m->link.next, struct sgx_ins, link);
         struct sgx_ref d = m->op[0];
         unsigned n = m->op[1].n, rpt = m->rpt, pred = m->pred;
         int tmp = -1;
         if (!slot_ok(SGX_OP_LD, 0, &d)) {
            if (n_late + rpt > ARRAY_SIZE(late)) {
               sgx_fail(c, "indexed uniform: too many loads to move");
               return;
            }
            tmp = new_vreg(c, rpt);
         }
         /* (a repeated mov: one load per iteration) */
         for (unsigned r = 0; r < rpt; r++) {
            unsigned w = s + n + (m->op[1].step ? r : 0), b = w / 128;
            if (addr[b] < 0) {
               addr[b] = new_vreg(c, 1);
               struct sgx_ins *ia = ins_alloc(c, SGX_INS_ALU, SGX_OP_IMAE);
               ia->nops = 4;
               ia->op[0] = vref(addr[b], 0);
               ia->op[1] = ix->op[1];
               ia->op[2] = ref(SGX_F_IMM, 4);
               ia->op[3] = ref(SGX_F_SA, c->sa_base + c->mem_base_sa[b]);
               fld(ia, SGX_FLD_SGN, 1);
               fld(ia, SGX_FLD_T2, 2);
               insert_before(ix, ia);
            }
            struct sgx_ins *ld = r ? ins_alloc(c, SGX_INS_ALU, SGX_OP_LD) : m;
            ld->form = SGX_OP_LD;
            ld->nops = 3;
            ld->nfld = 0;
            ld->rpt = 1;
            ld->pred = pred;
            ld->op[0] = d;
            if (d.step && r) {
               if (d.file == SGX_F_V)
                  ld->op[0].comp += r;
               else
                  ld->op[0].n += r;
            }
            if (tmp >= 0) {
               late[n_late].to = ld->op[0];
               late[n_late].from = vref(tmp, r);
               late[n_late++].pred = pred;
               ld->op[0] = vref(tmp, r);
            }
            ld->op[1] = vref(addr[b], 0);
            ld->op[2] = ref(SGX_F_IMM, w % 128);
            if (r)
               insert_before(next, ld);
         }
         m = next;
      }
      struct sgx_ins *wd = ins_alloc(c, SGX_INS_ALU, SGX_OP_WDF);
      wd->ndst = 0;
      if (&m->link == &c->ins)
         list_addtail(&wd->link, &c->ins);
      else
         insert_before(m, wd);
      for (unsigned j = 0; j < n_late; j++) {
         struct sgx_ins *mv = ins_alloc(c, SGX_INS_ALU, SGX_OP_MOV);
         mv->nops = 2;
         mv->pred = late[j].pred;
         mv->op[0] = late[j].to;
         mv->op[0].step = false;
         mv->op[1] = late[j].from;
         if (&m->link == &c->ins)
            list_addtail(&mv->link, &c->ins);
         else
            insert_before(m, mv);
      }
      list_del(&ix->link);
   }
}

/* Operands on slots not kept in SA: ld.a.d their words into a temporary
 * (drc0), wdf, and read the temporary with the same half / lane / format. */
static void
mem_uniforms(struct sgx_ctx *c)
{
   if (!c->mem_dwords)
      return;
   list_for_each_entry (struct sgx_ins, i, &c->ins, link) {
      bool loaded = false;
      for (unsigned k = i->ndst; k < i->nops; k++) {
         struct sgx_ref *r = &i->op[k];
         unsigned s, n;
         if (!operand_slots(c, i, r, &s, &n))
            continue;
         bool in_sa = true;
         for (unsigned j = 0; j < n; j++)
            in_sa &= s + j < c->n_sa && c->slot_sa[s + j] >= 0;
         if (in_sa)
            continue;
         unsigned half =
            r->h16 && r->file == SGX_F_U ? c->const_shift[r->n] / 16 : 0;
         unsigned t = new_vreg(c, n);
         for (unsigned j = 0; j < n; j++) {
            struct sgx_ins *ld = ins_alloc(c, SGX_INS_ALU, SGX_OP_LD);
            ld->nops = 3;
            ld->op[0] = vref(t, j);
            ld->op[1] =
               ref(SGX_F_SA, c->sa_base + c->mem_base_sa[(s + j) / 128]);
            ld->op[2] = ref(SGX_F_IMM, (s + j) % 128);
            insert_before(i, ld);
         }
         struct sgx_ref v = r->h16 ? href(t, half) : vref(t, 0);
         v.neg = r->neg;
         v.abs = r->abs;
         v.step = r->step;
         v.c10 = r->c10;
         v.lane = r->lane;
         *r = v;
         loaded = true;
      }
      if (loaded) {
         struct sgx_ins *w = ins_alloc(c, SGX_INS_ALU, SGX_OP_WDF);
         w->ndst = 0;
         insert_before(i, w);
      }
   }
}

/* A format-select F16 operand counts halves in 6 bits: it reaches sa0-sa31
 * only. With many uniforms an F16 constant's SA register can be past that
 * (dEQP uniform_api mat4[3]): copy its halves to a temporary first with
 * pck.f16.f16, whose sources are whole registers with a lane. Needs the
 * layout, which only depends on the constants the program uses. */
static void
far_f16_uniforms(struct sgx_ctx *c)
{
   uniform_layout(c);
   place_constants(c);
   list_for_each_entry (struct sgx_ins, i, &c->ins, link) {
      if (i->kind != SGX_INS_ALU || i->form == SGX_OP_FMAD16 ||
          sgx_form_is_scalar(i->form) || i->form == SGX_OP_PCK_U8_F16 ||
          i->form == SGX_OP_PCK_F16_F16 || i->form == SGX_OP_PCK_F32_F16)
         continue;
      bool fmt = false;
      for (unsigned k = 0; k < i->nops; k++)
         fmt |= i->op[k].h16 && i->op[k].file != SGX_F_K;
      for (unsigned k = i->ndst; k < i->nops && fmt; k++) {
         /* an f32 literal beside an F16 operand has a 6-bit number too */
         struct sgx_ref *r = &i->op[k];
         if (r->file != SGX_F_LIT || r->h16 ||
             c->slot_sa[c->lit_slot[r->n]] < 0 || sgx_lit_sa(c, r->n) < 64)
            continue;
         unsigned n = r->step && i->rpt > 1 ? i->rpt : 1;
         unsigned t = new_vreg(c, n);
         struct sgx_ins *m = ins_alloc(c, SGX_INS_ALU, SGX_OP_MOV);
         m->nops = 2;
         m->rpt = n;
         m->op[0] = vref(t, 0);
         m->op[1] = *r;
         m->op[1].neg = m->op[1].abs = 0;
         insert_before(i, m);
         struct sgx_ref v = vref(t, 0);
         v.neg = r->neg;
         v.abs = r->abs;
         v.step = r->step;
         *r = v;
      }
      for (unsigned k = i->ndst; k < i->nops; k++) {
         struct sgx_ref *r = &i->op[k];
         if (r->file != SGX_F_U || !r->h16 || c->const_slot[r->n] < 0 ||
             c->slot_sa[c->const_slot[r->n]] < 0 || sgx_const_sa(c, r->n) < 32)
            continue;
         unsigned n = r->step && i->rpt > 1 ? i->rpt : 1;
         unsigned t = new_vreg16(c, ALIGN_POT(n, 2));
         for (unsigned j = 0; j < n; j += 2) {
            struct sgx_ins *pk = ins_alloc(c, SGX_INS_ALU, SGX_OP_PCK_F16_F16);
            pk->nops = 3;
            pk->op[0] = href(t, j);
            pk->op[1] = ref(SGX_F_U, r->n + j);
            pk->op[1].h16 = 1;
            pk->op[2] = ref(SGX_F_U, r->n + (j + 1 < n ? j + 1 : j));
            pk->op[2].h16 = 1;
            insert_before(i, pk);
         }
         struct sgx_ref v = href(t, 0);
         v.neg = r->neg;
         v.abs = r->abs;
         v.step = r->step;
         *r = v;
      }
   }
}

static struct sgx_isa_src
phys_opd(struct sgx_ctx *c, const struct sgx_ref *r)
{
   struct sgx_isa_src o = {0};
   o.neg = r->neg;
   o.abs = r->abs;
   o.lane = r->lane;
   if (r->h16 && r->file != SGX_F_K && r->file != SGX_F_C) {
      /* an F16 half: register + half */
      switch (r->file) {
      case SGX_F_V:
         o.num = sgx_vreg(c, r->n)->phys + r->comp / 2;
         o.half = r->comp & 1;
         o.file = sgx_vreg(c, r->n)->pa ? SGX_ISA_FILE_PA : SGX_ISA_FILE_R;
         break;
      case SGX_F_U:
         o.num = sgx_const_sa(c, r->n);
         o.half = c->const_shift[r->n] / 16;
         o.file = SGX_ISA_FILE_SA;
         break;
      case SGX_F_LIT:
         o.num = sgx_lit_sa(c, r->n);
         o.file = SGX_ISA_FILE_SA;
         break;
      default:
         o.num = r->n / 2;
         o.half = r->n & 1;
         o.file = r->file == SGX_F_PA   ? SGX_ISA_FILE_PA
                  : r->file == SGX_F_SA ? SGX_ISA_FILE_SA
                  : r->file == SGX_F_O  ? SGX_ISA_FILE_O
                                        : SGX_ISA_FILE_R;
         break;
      }
      return o;
   }
   if (r->c10)
      o.fmt = SGX_ISA_FMT_C10;
   switch (r->file) {
   case SGX_F_V:
      o.file = sgx_vreg(c, r->n)->pa  ? SGX_ISA_FILE_PA
               : sgx_vreg(c, r->n)->o ? SGX_ISA_FILE_O
                                      : SGX_ISA_FILE_R;
      o.num = sgx_vreg(c, r->n)->phys + r->comp;
      break;
   case SGX_F_R:
      o.file = SGX_ISA_FILE_R;
      o.num = r->n;
      break;
   case SGX_F_PA:
      o.file = SGX_ISA_FILE_PA;
      o.num = r->n;
      break;
   case SGX_F_SA:
      o.file = SGX_ISA_FILE_SA;
      o.num = r->n;
      break;
   case SGX_F_G:
      o.file = SGX_ISA_FILE_G;
      o.num = r->n;
      break;
   case SGX_F_U:
      o.file = SGX_ISA_FILE_SA;
      o.num = sgx_const_sa(c, r->n);
      break;
   case SGX_F_O:
      o.file = SGX_ISA_FILE_O;
      o.num = r->n;
      break;
   case SGX_F_C:
      o.file = SGX_ISA_FILE_C;
      o.num = r->n;
      break;
   case SGX_F_I:
      o.file = SGX_ISA_FILE_I;
      o.num = r->n;
      break;
   case SGX_F_IMM:
      o.file = SGX_ISA_FILE_IMM;
      o.num = r->n;
      break;
   case SGX_F_P:
      o.num = r->n;
      break;
   case SGX_F_USLOT:
      o.file = SGX_ISA_FILE_IMM;
      o.num = sgx_const_sa(c, r->n);
      break;
   case SGX_F_LIT:
      o.file = SGX_ISA_FILE_SA;
      o.num = sgx_lit_sa(c, r->n);
      break;
   case SGX_F_IXSA:
      o.file = SGX_ISA_FILE_IX;
      o.ixbank = 3;
      o.ixreg = 1;
      o.num = r->n;
      break;
   case SGX_F_IDX:
      o.file = SGX_ISA_FILE_IDX;
      o.num = r->n;
      break;
   default:
      break;
   }
   return o;
}

static int encode_ins(struct sgx_ctx *c, const struct sgx_ins *i, int lane, uint64_t *w);

int
sgx_encode_ins(struct sgx_ctx *c, const struct sgx_ins *i, uint64_t *w)
{
   return encode_ins(c, i, -1, w);
}

/* The SGX530 steps every operand of a repeat (h21 is a count there): a
 * repeat stepping only some of them is one instruction a lane, each
 * operand that steps offset by the lane (sgx_encode_lane) */
unsigned
sgx_ins_lanes(const struct sgx_ctx *c, const struct sgx_ins *i)
{
   if (!c->core->rpt_steps_all || i->kind != SGX_INS_ALU || i->rpt < 2 ||
       form_class(i->form) != CLS_INC || is_fdp(i->form))
      return 1;
   for (unsigned k = i->ndst; k < i->nops; k++)
      if (!i->op[k].step)
         return i->rpt;
   return 1;
}

int
sgx_encode_lane(struct sgx_ctx *c, const struct sgx_ins *i, unsigned lane, uint64_t *w)
{
   struct sgx_ins t = *i;

   t.rpt = 1;
   return encode_ins(c, &t, lane, w);
}

static int
encode_ins(struct sgx_ctx *c, const struct sgx_ins *i, int lane, uint64_t *w)
{
   unsigned form = i->form;
   struct sgx_isa_instr x;
   bool scalar = sgx_form_is_scalar(form);
   bool pck16 = form == SGX_OP_PCK_U8_F16 || form == SGX_OP_PCK_F16_F16 ||
                form == SGX_OP_PCK_F32_F16 || form == SGX_OP_PCK_F16_U8 ||
                form == SGX_OP_PCK_F16_C10;
   int f16_chan = -1;
   bool fmt = false;

   sgx_form_init(&x, form);
   for (unsigned k = 0; k < i->nops; k++) {
      struct sgx_isa_src o = phys_opd(c, &i->op[k]);
      if (o.file == SGX_ISA_FILE_I &&
          !(sgx_form_slot(form, k)->files & SGX_FILE_BIT(SGX_ISA_FILE_I))) {
         /* sop3's src0 has no internal bank: i<n> is r124+n, six bits
          * under format control */
         o.file = SGX_ISA_FILE_R;
         o.num += 60;
      }
      /* a load's destination is a temporary or PA (#dst1): the encoder has
       * no case for anything else and would write r0 */
      if (form == SGX_OP_LD && k == 0 &&
          !(sgx_form_slot(form, k)->files & SGX_FILE_BIT(o.file))) {
         sgx_fail(c, "ld: destination can't be loaded into");
         return -1;
      }
      if (i->op[k].h16 && i->op[k].file != SGX_F_K &&
          i->op[k].file != SGX_F_C) {
         if (form == SGX_OP_FMAD16) {
            o.half = 0; /* lanes come from the swizzle fields */
         } else if (pck16) {
            if (k >= i->ndst)
               o.lane = o.half * 2; /* 16-bit sources: .l0 low, .l2 high half */
            o.half = 0;
         } else if (scalar && k >= i->ndst) {
            f16_chan = o.half;
            o.half = 0;
         } else if (k >= i->ndst) {
            o.fmt =
               SGX_ISA_FMT_F16; /* format select: the number counts halves */
            fmt = true;
         }
      }
      if (is_fdp(form) && k == 0 && i->rpt > 1) {
         assert(o.num >= i->rpt - 1u);
         o.num -= i->rpt - 1;
      }
      if (lane > 0 && i->op[k].step)
         o.num += lane;
      sgx_form_opd(&x, form, k, &o);
   }
   for (unsigned k = 0; k < i->nfld; k++)
      sgx_form_set(&x, form, i->fld[k].id, i->fld[k].v);
   unsigned cls = form_class(form);
   if (i->kind == SGX_INS_ALU && !i->noskip)
      x.skipinv = true;
   if (i->pred)
      x.pred = i->pred;
   if ((form == SGX_OP_FMAD16 && !c->core->f16) ||
       (form == SGX_OP_EFO && !c->core->efo_coissue) ||
       (form == SGX_OP_FDUAL && !c->core->fdual) ||
       (form == SGX_OP_FSQRT && !c->core->fsqrt) ||
       ((form == SGX_OP_FSIN || form == SGX_OP_FCOS) && !c->core->fsin) ||
       (fmt && !c->core->f16)) {
      sgx_fail(c, "%s: not on the %s yet", sgx_form_name(form), c->core->name);
      return -1;
   }
   if (cls == CLS_INC) {
      x.rpt = i->rpt;
      bool all = true;
      for (unsigned k = i->ndst; k < i->nops; k++)
         all &= i->op[k].step || i->rpt == 1;
      /* the SGX530 reads h21 as a count and steps every operand: a repeat
       * that steps only some has no form there (ISA.md "SGX530") */
      if (c->core->rpt_steps_all && !all) {
         sgx_fail(c, "%s: a repeat stepping only some sources", sgx_form_name(form));
         return -1;
      }
      if (all || c->core->rpt_steps_all) {
         x.moe = true;
      } else {
         for (unsigned k = i->ndst; k < i->nops; k++) {
            if (i->op[k].step)
               x.inc[sgx_form_slot(form, k)->role - SGX_ROLE_SRC0] = true;
         }
      }
   } else if (cls == CLS_ALL) {
      if (i->rpt > 1) {
         x.rcnt = true;
         x.rpt = i->rpt;
      } else {
         x.mask = 1;
      }
   } else if (cls == CLS_TESTMASK) {
      x.mask = (1 << i->rpt) - 1;
   } else if (form == SGX_OP_FMAD16 || form == SGX_OP_EFO ||
              form == SGX_OP_FDUAL) {
      x.rpt = 1;
   }
   if (f16_chan >= 0) {
      sgx_form_set(&x, form, SGX_FLD_F16, 1);
      x.chan = f16_chan;
   }
   if (fmt)
      x.fmt = true;
   const char *hz = sgx_isa_coissue_hazard(&x);
   if (hz) {
      sgx_fail(c, "%s: %s", sgx_form_name(form), hz);
      return -1;
   }
   *w = sgx_isa_encode(&x, NULL);
   return 0;
}

/* ------------------------------------------------------------------------ */

/* ------------------------------------------------------------------------
 * split_phases: the discard's slice in phase 0, the color's in phase 1 */

static void
slice_add(struct set *set, struct util_dynarray *work, nir_instr *instr)
{
   if (!_mesa_set_search(set, instr)) {
      _mesa_set_add(set, instr);
      util_dynarray_append_typed(work, nir_instr *, instr);
   }
}

static bool
slice_src(nir_src *src, void *data)
{
   void **st = data;
   slice_add(st[0], st[1], nir_def_instr(src->ssa));
   return true;
}

/* everything root needs, through registers (a load_reg needs every store to
 * its register) */
static struct set *
slice_of(struct sgx_ctx *c, nir_instr *root)
{
   struct set *set = _mesa_pointer_set_create(c);
   struct util_dynarray work;
   util_dynarray_init(&work, c);
   slice_add(set, &work, root);
   while (util_dynarray_num_elements(&work, nir_instr *)) {
      nir_instr *instr = util_dynarray_pop(&work, nir_instr *);
      void *st[2] = {set, &work};
      nir_foreach_src(instr, slice_src, st);
      if (instr->type == nir_instr_type_intrinsic &&
          nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_load_reg) {
         nir_def *decl = nir_instr_as_intrinsic(instr)->src[0].ssa;
         nir_foreach_use (u, decl) {
            nir_instr *ui = nir_src_use_instr(u);
            if (ui->type == nir_instr_type_intrinsic &&
                nir_instr_as_intrinsic(ui)->intrinsic ==
                   nir_intrinsic_store_reg)
               slice_add(set, &work, ui);
         }
      }
   }
   return set;
}

/* a straight-line fragment program with one discard and a color store, no
 * gl_FrontFacing (made once at entry) or depth: its two slices, else false */
static bool
split_slices(struct sgx_ctx *c, nir_function_impl *impl, struct set **s0,
             struct set **s1)
{
   if (!c->opts->split_phases || c->stage != MESA_SHADER_FRAGMENT ||
       sgx_debug(c, SGX_DBG_NO_PHASES) || c->c10_root ||
       exec_list_length(&impl->body) != 1)
      return false;
   nir_instr *disc = NULL, *color = NULL;
   unsigned nd = 0;
   nir_foreach_block (b, impl) {
      nir_foreach_instr (instr, b) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
         switch (in->intrinsic) {
         case nir_intrinsic_terminate_if:
         case nir_intrinsic_demote_if:
         case nir_intrinsic_terminate:
         case nir_intrinsic_demote:
            nd++;
            disc = instr;
            break;
         case nir_intrinsic_store_output:
            if (nir_intrinsic_io_semantics(in).location == FRAG_RESULT_DEPTH)
               return false;
            if (color)
               return false;
            color = instr;
            break;
         case nir_intrinsic_load_front_face:
            return false;
         case nir_intrinsic_load_input:
         case nir_intrinsic_load_interpolated_input:
            if (nir_intrinsic_io_semantics(in).location == VARYING_SLOT_FACE)
               return false;
            /* (a varying in memory: its addresses are made once at entry) */
            if (input_at(in) >= 0 && input_at(in) < 512 &&
                c->spill_dw[input_at(in)] >= 0)
               return false;
            break;
         default:
            break;
         }
      }
   }
   if (nd != 1 || !color)
      return false;
   *s0 = slice_of(c, disc);
   *s1 = slice_of(c, color);
   /* (register declarations in both: they only name the registers) */
   nir_foreach_block (b, impl)
      nir_foreach_instr (instr, b)
         if (instr->type == nir_instr_type_intrinsic &&
             nir_instr_as_intrinsic(instr)->intrinsic ==
                nir_intrinsic_decl_reg) {
            _mesa_set_add(*s0, instr);
            _mesa_set_add(*s1, instr);
         }
   return true;
}

/* the flat program cut after the feedback nop: phase 1 into code1 */
static void
split_output(struct sgx_shader *out)
{
   int fb = -1;
   for (unsigned b = 0; b < out->n_blocks; b++)
      if (out->blocks[b].kind == SGX_BLOCK_FEEDBACK)
         fb = b;
   if (fb < 0)
      return;
   unsigned cut = out->blocks[fb].at + 1;
   out->n_code1 = out->n_code - cut;
   out->code1 = malloc(MAX2(out->n_code1, 1) * sizeof(uint64_t));
   memcpy(out->code1, out->code + cut, out->n_code1 * sizeof(uint64_t));
   out->n_code = cut;
   out->blocks1 = malloc(MAX2(out->n_blocks, 1) * sizeof(struct sgx_block));
   unsigned n0 = 0;
   for (unsigned b = 0; b < out->n_blocks; b++) {
      struct sgx_block bl = out->blocks[b];
      if ((int)b <= fb) {
         out->blocks[n0++] = bl;
         continue;
      }
      if (bl.kind == SGX_BLOCK_CODE || bl.kind == SGX_BLOCK_BRANCH ||
          bl.kind == SGX_BLOCK_FEEDBACK)
         bl.at -= cut;
      out->blocks1[out->n_blocks1++] = bl;
   }
   out->n_blocks = n0;
   for (unsigned i = 0; i < out->n_samples; i++) {
      struct sgx_sample_info *si = &out->samples[i];
      if (si->dependent && si->at >= cut) {
         si->at -= cut;
         si->phase = 1;
      }
   }
}

static const struct debug_named_value sgx_debug_options[] = {
   {"nopa", SGX_DBG_NO_PA,
    "Don't allocate values straight into primary attribute registers"},
   {"noout", SGX_DBG_NO_OUT,
    "Don't compute vertex outputs in their output registers"},
   {"nocoalesce", SGX_DBG_NO_COALESCE,
    "Don't let a repeat write over the source it reads"},
   {"nosplit", SGX_DBG_NO_SPLIT,
    "Don't split vector registers into one per component"},
   {"nofold", SGX_DBG_NO_FOLD,
    "Don't fold copies into the instruction that wrote the value"},
   {"noselfmov", SGX_DBG_NO_SELFMOV, "Keep moves of a register to itself"},
   {"nolit32", SGX_DBG_NO_LIT32,
    "Load 32-bit literals with limm, not from driver constant slots"},
   {"nonarrow16", SGX_DBG_NO_NARROW16,
    "Don't narrow F16 arithmetic over converted values"},
   {"nomediump", SGX_DBG_NO_MEDIUMP,
    "Compute fragment mediump in F32 (fixed-function programs aside)"},
   {"nominmax32", SGX_DBG_NO_MINMAX32,
    "Don't compute F16 min/max/saturate of F32 values in F32"},
   {"nocondmask", SGX_DBG_NO_CONDMASK,
    "Don't let selects read a comparison's test mask"},
   {"nocsel1", SGX_DBG_NO_CSEL1,
    "Don't select a single F16 lane as a whole register"},
   {"nocsel32", SGX_DBG_NO_CSEL32,
    "Don't select F16 pairs on one 32-bit condition"},
   {"nocoissue", SGX_DBG_NO_COISSUE,
    "Don't co-issue vector-times-scalar sums as efo"},
   {"nof16const", SGX_DBG_NO_F16_CONST,
    "Load mediump uniforms as F32 and convert in the shader"},
   {"nof16iter", SGX_DBG_NO_F16_ITER, "Iterate every varying in F32"},
   {"nomaskbool", SGX_DBG_NO_MASK_BOOL,
    "Keep or / and of comparisons as 1.0 / 0.0 floats, not test masks"},
   {"noiftest", SGX_DBG_NO_IF_TEST,
    "Branch on a comparison's value, not a test straight into p0"},
   {"keepcoorditers", SGX_DBG_KEEP_COORD_ITERS,
    "Keep a sampled varying's plain iteration though nothing reads it"},
   {"noefochain", SGX_DBG_NO_EFO_CHAIN,
    "End every efo chain with its own mov of i1"},
   {"nof16samples", SGX_DBG_NO_F16_SAMPLES,
    "Unpack mediump texels from RGBA8 though the driver can return F16"},
   {"nophases", SGX_DBG_NO_PHASES,
    "Keep a discarding fragment program in one phase"},
   {"flattenuniform", SGX_DBG_FLATTEN_UNIFORM,
    "Flatten ifs on uniform conditions into selects too"},
   {"nointerleave", SGX_DBG_NO_INTERLEAVE,
    "Keep PDS-only samples after the iterations (no cross-set DOUTI merge)"},
   {"nodepf16", SGX_DBG_NO_DEP_F16,
    "Unpack a dependent sample's RGBA8 texel, though the driver can return F16"},
   {"noprojalone", SGX_DBG_NO_PROJ_ALONE,
    "Keep the plain iteration of a varying only projected samples read"},
   {"noconstswap", SGX_DBG_NO_CONST_SWAP,
    "Keep 1 * k - x as is (a limm for src0), not x * -1 + k"},
   {"unrollexits", SGX_DBG_UNROLL_EXITS,
    "Unroll loops that can exit early (into select trees)"},
   {"noquadloops", SGX_DBG_NO_QUAD_LOOPS,
    "Leave loops whose pixels can leave at different trips as they are"},
   {"loops", SGX_DBG_LOOPS,
    "Print each loop with a divergent break and what became of it"},
   {"nopairreuse", SGX_DBG_NO_PAIR_REUSE,
    "USSE2: copy a swizzled or constant operand into a pair for every use, not once a block"},
   {"nopairbcast", SGX_DBG_NO_PAIR_BCAST,
    "USSE2: copy a value every lane of an operand reads into each lane, not one register read as a broadcast"},
   {"nopairlayout", SGX_DBG_NO_PAIR_LAYOUT,
    "USSE2: keep every vector value's components in their own registers, not in the order its readers take them"},
   {"nooutdirect", SGX_DBG_NO_OUT_DIRECT,
    "USSE2: write a vertex output an fma computes to a temporary and move it over, not to the output registers"},
   {"nofalusel", SGX_DBG_NO_FALU_SEL,
    "USSE2: class 0x01 without its lane selects, scalar addend and abs bits: copy the operands instead"},
   {"nofaluspan", SGX_DBG_NO_FALU_SPAN,
    "USSE2: no class 0x01 srcb select reaching the pair after a value's first"},
   {"nofalumask", SGX_DBG_NO_FALU_MASK,
    "USSE2: no class 0x01 write mask: write a part of a pair to a temporary and copy it over"},
   {"nolean", SGX_DBG_NO_LEAN,
    "USSE2: no second selection of a pixel program that holds fewer registers"},
   {"nofmad4", SGX_DBG_NO_FMAD4,
    "USSE2: no class 0x03 multiply-add; a swizzled ffma copies its sources for fma"},
   {"nofmad4reuse", SGX_DBG_NO_FMAD4_REUSE,
    "USSE2: a multiply-add stages its sources again though the internal register holds them"},
   {"pairsa", SGX_DBG_PAIR_SA,
    "USSE2: read uniforms and literals (sa) straight from bank 3 in the pair classes (fails on the tablet: bank 3 is not sa there)"},
   {"iregs", SGX_DBG_IREGS,
    "USSE2: vec4 chains in the internal registers, one four-lane word an operation (on by default; over noiregs)"},
   {"noiregs", SGX_DBG_NO_IREGS,
    "USSE2: no vec4 chains in the internal registers: pair words only"},
   {"g17color", SGX_DBG_G17_COLOR,
    "Write g17 (or SGX_COMPILER_GREG's g register, or =pack) as the fragment color word or each captured vertex output"},
   {"g17color", SGX_DBG_G17_COLOR,
    "Write g17 (or SGX_COMPILER_GREG's g register, or =pack) as the fragment color word or each captured vertex output"},
   {"noanyloops", SGX_DBG_NO_ANY_LOOPS,
    "Leave loops whose pixels can leave at different trips and that have no bound as they are"},
   {"noubocl", SGX_DBG_NO_UBO_CLAMP,
    "Leave a uniform block load's offset in a register unclamped, and an if around it a branch"},
   {"notexcolor", SGX_DBG_NO_TEX_COLOR,
    "Unpack a texel that is the color instead of moving its bytes"},
   {"nopackedcolor", SGX_DBG_NO_PACKED_COLOR,
    "Pack a uniform color in the shader, not at upload"},
   {"nodiscard", SGX_DBG_NO_DISCARD,
    "USSE2: refuse a fragment discard (by default the keep test into p1 and the atst8 kill, two phases)"},
   {"nomovigap", SGX_DBG_NO_MOVI_GAP,
    "USSE2: no nop before a vertex movi, and no held word before an internal write that ends an instruction line (the tablet then loses its value)"},
   {"nodepf32", SGX_DBG_NO_DEP_F32,
    "USSE2: a dependent read returns packed U8 that the program unpacks, not four F32 registers"},
   {"noalphaor", SGX_DBG_NO_ALPHA_OR,
    "USSE2: an opaque color packs its constant alpha like any lane, not by an or of the alpha byte"},
   {"nocolorvec", SGX_DBG_NO_COLOR_VEC,
    "USSE2: the vec4 the color is made of is copied into a vector of its own before the pack"},
   {"nosecsa", SGX_DBG_NO_SEC_SA,
    "USSE2: no sa values of the pixel program's own in the draw's secondary: its literals are limms and nothing is hoisted"},
   {"nohoist", SGX_DBG_NO_HOIST,
    "USSE2: compute uniform-only expressions in the pixel program, not once a draw into the secondary's sa values"},
   {"nocoordvec", SGX_DBG_NO_COORD_VEC,
    "USSE2: build a dependent read's computed coordinate in temporaries before its copy into pa"},
   {"nodephwclamp", SGX_DBG_NO_DEP_HW_CLAMP,
    "USSE2: clamp a dependent read's coordinate to the edge texels in the shader, not by the texture's own clamp-to-edge"},
   {"nocopypa", SGX_DBG_NO_COPY_PA,
    "USSE2: a value copied into pa (a dependent read's coordinate) is made in a temporary first, not written into pa by the instruction that computes it"},
   {"nocopylanes", SGX_DBG_NO_COPY_LANES,
    "USSE2: lanes copied into a pair of their own (a pack's or a pair operand's) are made elsewhere first, not written there by the instructions that compute them"},
   {"nopacopycache", SGX_DBG_NO_PA_COPY_CACHE,
    "USSE2: in a program with dependent reads, copy an iterated pa register again at each read, as before"},
   {"rematevery", SGX_DBG_REMAT_EVERY_USE,
    "USSE2: a cheap value used twice by one instruction (a square) is computed again for each operand, as before"},
   {"nodeptemps", SGX_DBG_NO_DEP_TEMPS,
    "USSE2: a dependent read whose texel returns as F32 takes its coordinate and texel in pa past the iterations, as before, not in a run of four temporaries"},
   {"fsanyloops", SGX_DBG_FS_ANY_LOOPS,
    "Run a fragment loop whose pixels leave at different trips and that has no bound until none of its quad's four does, as in vertex programs (an experiment, #279; SGX_COMPILER_DEBUG2 here, as SGX_COMPILER_DEBUG's 64 bits are taken)"},
   {"novoteskip", SGX_DBG_NO_VOTE_SKIP,
    "Share the group's flags through memory at every quad vote, even when the instance that decides is still running (SGX_COMPILER_DEBUG2 here, as SGX_COMPILER_DEBUG's 64 bits are taken)"},
   DEBUG_NAMED_VALUE_END,
};

DEBUG_GET_ONCE_FLAGS_OPTION(sgx_debug, "SGX_COMPILER_DEBUG", sgx_debug_options,
                            0)

static const struct debug_named_value sgx_debug2_options[] = {
   {"coalcrosslane", SGX_DBG2_COAL_CROSS_LANE,
    "USSE2: fold a copy into the instruction that made its value even when one of its lanes then reads the register the other writes, as before (not measured on hardware)"},
   {"nofallback", SGX_DBG2_NO_FALLBACK,
    "USSE2: a program whose compile fails is not made again without the merged PDS sample and the internal registers: the failure stands, as before"},
   {"failmerged", SGX_DBG2_FAIL_MERGED,
    "USSE2, for the tests: a program planned with a merged PDS sample fails its layout (the fallback's test)"},
   {"noinplace", SGX_DBG2_NO_INPLACE,
    "USSE2: an instruction's destination never takes the pair of an operand it reads for the last time (one pair more at such a word)"},
   {"notexbudget", SGX_DBG2_NO_TEX_BUDGET,
    "USSE2: schedule a program with dependent reads for fewer temporaries only past a window of 28 less its iterated pa, not 24 less all of its pa"},
   {"nodephwwrap", SGX_DBG2_NO_DEP_HW_WRAP,
    "USSE2: wrap a dependent read's repeat or mirror axis in the shader (fract), not by the texture's own wrap"},
   {"nopareuse", SGX_DBG2_NO_PA_REUSE,
    "USSE2: place no temporary in a pa pair whose iterated value is dead, and keep a dependent read's coordinate in its texel's run"},
   {"nov3iregs", SGX_DBG2_NO_VEC3_IREGS,
    "USSE2: no vec3 chains in the internal registers, and the wait's h11 left clear"},
   {"smpnop", SGX_DBG2_SMP_NOP,
    "USSE2: a nop [nosched] before every dependent read's smp, as before"},
   {"nowdfh11", SGX_DBG2_NO_WDF_H11,
    "USSE2: leave the wait's h11 clear, whatever the word after it writes"},
   {"nofourcost", SGX_DBG2_NO_FOUR_COST,
    "USSE2: count a four-lane internal-register word as one word, not two, in choosing between programs"},
   {"oldwindowcost", SGX_DBG2_OLD_WINDOW_COST,
    "USSE2: choose between pixel programs by the old guessed window steps (past 36, past 24 with dependent reads), not the measured rule"},
   {"nouladder", SGX_DBG2_NO_UNIFORM_LADDER,
    "USSE2: a uniform array read at a run-time index is refused, not made a chain of selects over its elements"},
   {"depscale", SGX_DBG2_DEP_F32_SCALE,
    "USSE2: a dependent read's F32 texel comes back as 0-255 (T3 b31 clear) and the program scales it by 1/255, as before"},
   {"iregskeep", SGX_DBG2_IREGS_KEEP,
    "USSE2: keep a pixel program's internal-register form when it compiles, not the better of it and the form without (a probe)"},
   {"c03four", SGX_DBG2_C03_FOUR,
    "USSE2: a four-lane multiply of a run by an internal register as one class 0x03 width-6 word, not class 0x01's form (a probe)"},
   {"noiregsched", SGX_DBG2_NO_IREG_SCHED,
    "USSE2: every internal-register word a scheduling barrier, as before (a probe)"},
   {"noiregnosched", SGX_DBG2_NO_IREG_NOSCHED,
    "USSE2: only the four-lane writes and fmad4 carry h11, not every word over an internal value's life, as before"},
   {"rematalways", SGX_DBG2_REMAT_ALWAYS,
    "USSE2: a cheap value read more than once is computed again at each use, as before, also where the registers do not run short"},
   {"dwordloads", SGX_DBG2_DWORD_LOADS,
    "USSE2: uniform arrays and varyings in memory are loaded a dword a word, not a pair"},
   {"nofdp2", SGX_DBG2_NO_FDP2,
    "USSE2: a vec2 dot product is a movi and an fdp3, not one fdp2 (the default)"},
   {"depnopareuse", SGX_DBG2_DEP_NO_PA_REUSE,
    "USSE2: a pixel program with dependent reads keeps its values out of dead pa (a probe of late pa writes)"},
   {"deplatenopa", SGX_DBG2_DEP_LATE_NO_PA,
    "USSE2: a pixel program with dependent reads keeps the values it first writes after its last one out of dead pa (a probe)"},
   {"depmidnopa", SGX_DBG2_DEP_MID_NO_PA,
    "USSE2: a pixel program with dependent reads keeps the values it first writes after its first one out of dead pa (a probe)"},
   {"deppreonlypa", SGX_DBG2_DEP_PRE_ONLY_PA,
    "USSE2: a pixel program with dependent reads keeps out of dead pa every value it touches at or after its first one (a probe)"},
   {"lodpareuse", SGX_DBG2_LOD_PA_REUSE,
    "USSE2: a pixel program with a dependent read that carries its own level of detail keeps its values in dead pa after its first one, as before, not out of it (the default)"},
   {"noexactge", SGX_DBG2_NO_EXACT_GE,
    "USSE2: a >= b of floats in GL ES 3 programs as the test of a - b, as before, not the exact form by the max of the two (the default)"},
   {"serialatomics", SGX_DBG2_SERIAL_ATOMICS,
    "Vulkan: a dispatch with atomics on buffers runs its workgroups in turn in one pixel, not under the GPU's lock an invocation a pixel"},
   {"membatch", SGX_DBG2_MEM_BATCH,
    "USSE2: the uniform array reads of a block that share an address are next to each other, with one wait, not one after each vec4 (a probe)"},
   {"depwrap", SGX_DBG2_DEP_WRAP,
    "USSE2: every dependent read of a pixel program with two or more unpacked after its wait, each in the pa of the window's first (the depwrap check)"},
   {"iregonelife", SGX_DBG2_IREG_ONE_LIFE,
    "USSE2: a word with no nosched bit is moved out of the one internal value's life it is in, as before, not out of the whole run of lives that meet it"},
   {"nou8const", SGX_DBG2_NO_U8_CONST,
    "USSE2: a dependent read whose texel is the color with constant channels (vec4(t.rgb, 0.6)) returns F32 and the color is packed from it, as before, not packed U8 with the constant bytes masked in"},
   {"nofmavy", SGX_DBG2_NO_FMA_VY,
    "USSE2: an fma writing lane 0 copies a product operand that is a pair's second register into a pair of its own, as before, not read through the operand's lane select"},
   {"novarysum", SGX_DBG2_NO_VARY_SUM,
    "the fragment program reads two float varyings it only adds as they are, as before, not one varying the vertex program writes as their sum"},
   {"nolateagain", SGX_DBG2_NO_LATE_AGAIN,
    "USSE2: no second late order once the copies are coalesced, as before"},
   {"novarylin", SGX_DBG2_NO_VARY_LIN,
    "only sums of two whole varyings are read as one varying, as before, not every linear form of varyings with constant coefficients"},
   {"nocoordset", SGX_DBG2_NO_COORD_SET,
    "USSE2: the packing may put a varying the program samples a texture at as it is in a set with others, as before, not in a set of its own"},
   {"vsvya", SGX_DBG2_VS_VY_A,
    "USSE2: a vertex program's fma reads a pair's second register through srca's lane select too (a probe: wrong on the tablet on an input pa pair)"},
   {"novsvyb", SGX_DBG2_NO_VS_VY_B,
    "USSE2: a vertex program's fma reads no pair's second register through srcb's lane select, as before (pixel programs still do)"},
   {"nofmalanes", SGX_DBG2_NO_FMA_LANES,
    "USSE2: dead-pa reuse counts an fma's source as its whole pair, as before, not only the registers its written lanes read"},
   {"depcoordpa", SGX_DBG2_DEP_COORD_PA,
    "USSE2: a dependent read's coordinate may go to dead pa when its texel comes back in temporaries (slower on the tablet), not only to temporaries"},
   {"slowsched", SGX_DBG2_SLOW_SCHED,
    "USSE2: the scheduler's relocation search places every move from scratch, as before (slower, the same code)"},
   {"alltries", SGX_DBG2_ALL_TRIES,
    "USSE2: every way of selecting a program is run, as before, though an earlier one is known to give the same (slower, the same code)"},
   {"cubepds", SGX_DBG2_CUBE_PDS,
    "USSE2: a cube map read at a varying is sampled by the PDS, as before (wrong mip levels along triangle edges)"},
   {"nohelpers", SGX_DBG2_NO_HELPERS,
    "USSE2: the moves that make a dependent read's coordinate skip a quad's uncovered pixels, as before (wrong mip levels along triangle edges)"},
   {"nolatekill", SGX_DBG2_NO_LATE_KILL,
    "USSE2: a discard whose program does not split into two phases at its test is refused, as before, not killed after its color"},
   {"nodeptwo", SGX_DBG2_NO_DEP_TWO,
    "USSE2: two plain texture reads used in arithmetic stay the PDS's, packed U8, as before, not dependent reads that return F32"},
   {"noschedmemo", SGX_DBG2_NO_SCHED_MEMO,
    "USSE2: every program scheduled, none given the order remembered for the same words before scheduling"},
   {"schedcheck", SGX_DBG2_SCHED_CHECK,
    "USSE2: a program with a remembered order is scheduled anyway, and a remembered order that differs is printed"},
   {"serialtries", SGX_DBG2_SERIAL_TRIES,
    "USSE2: a large pixel program's selections made one after another, as before, not on worker threads (the same code)"},
   {"sincosearly", SGX_DBG2_SINCOS_EARLY,
    "USSE2: lower sin and cos before the optimization loop, as the other cores do, not after it"},
   {"intselect", SGX_DBG2_INT_SELECT,
    "USSE2: keep a select between two floats on a float comparison the integer mask select (nine words), not fma arithmetic on a 1.0 / 0.0 comparison (three)"},
   {"nolane0reuse", SGX_DBG2_NO_LANE0_REUSE,
    "USSE2: copy a test's operand (a constant, a pa value) into lane 0 of a pair at every test, not once a block"},
   {"iregscross", SGX_DBG2_IREGS_CROSS,
    "USSE2: with iregs, keep internal registers across samples and branches (the clobber probe)"},
   {"wdfsink", SGX_DBG2_WDF_SINK,
    "USSE2: move independent words after a dependent read's wdf before it (latency hiding, a measurement)"},
   DEBUG_NAMED_VALUE_END,
};

DEBUG_GET_ONCE_FLAGS_OPTION(sgx_debug2, "SGX_COMPILER_DEBUG2", sgx_debug2_options, 0)

/* SGX_COMPILER_SO: the superoptimizer's rules (enum sgx_so); "no" before a name turns a default rule off */
static const struct debug_named_value sgx_so_options[] = {
   {"cvtsecond", SGX_SO_CVT_SECOND_FLAG, "USSE2: an F16 texel's second register read in place by its conversion moves"},
   {"cvtlane", SGX_SO_CVT_LANE_FLAG, "USSE2: F16 texel channels converted straight into their lanes of one run per sample"},
   {"ident", SGX_SO_IDENTITY_FLAG, "USSE2: x * u with u's value 1.0 and x + u with 0.0 are copies of x (the program is made for those values)"},
   {"packpa", SGX_SO_PACK_PA_FLAG, "USSE2: the color pack and folded copies may read pa"},
   {"coordreuse", SGX_SO_COORD_REUSE_FLAG, "USSE2: a second read with the same coordinate reuses the first read's coordinate copy"},
   {"nocvtsecond", (uint64_t)SGX_SO_CVT_SECOND_FLAG << SGX_SO_OFF_SHIFT, "USSE2: not cvtsecond"},
   {"nocvtlane", (uint64_t)SGX_SO_CVT_LANE_FLAG << SGX_SO_OFF_SHIFT, "USSE2: not cvtlane"},
   {"noident", (uint64_t)SGX_SO_IDENTITY_FLAG << SGX_SO_OFF_SHIFT, "USSE2: not ident"},
   {"nopackpa", (uint64_t)SGX_SO_PACK_PA_FLAG << SGX_SO_OFF_SHIFT, "USSE2: not packpa"},
   {"nocoordreuse", (uint64_t)SGX_SO_COORD_REUSE_FLAG << SGX_SO_OFF_SHIFT, "USSE2: not coordreuse"},
   {"packf16", SGX_SO_PACK_F16_FLAG, "USSE2: a color that is the sample's F16 texel is one pack from its halves"},
   {"nopackf16", (uint64_t)SGX_SO_PACK_F16_FLAG << SGX_SO_OFF_SHIFT, "USSE2: not packf16"},
   {"litreuse", SGX_SO_LIT_REUSE_FLAG, "USSE2: a limm of a literal its register still holds is dropped (after allocation)"},
   {"nolitreuse", (uint64_t)SGX_SO_LIT_REUSE_FLAG << SGX_SO_OFF_SHIFT, "USSE2: not litreuse"},
   {"salit", SGX_SO_SA_LIT_FLAG, "USSE2: up to SGX_SEC_SA_WIDE_MAX secondary sa values where the driver writes that many (more literals in sa)"},
   {"nosalit", (uint64_t)SGX_SO_SA_LIT_FLAG << SGX_SO_OFF_SHIFT, "USSE2: not salit"},
   {"copyfold", SGX_SO_COPY_FOLD_FLAG, "USSE2: a color copied whole into pa0 just before the move to o0 is moved from where it was"},
   {"nocopyfold", (uint64_t)SGX_SO_COPY_FOLD_FLAG << SGX_SO_OFF_SHIFT, "USSE2: not copyfold"},
   {"packend", SGX_SO_PACK_END_FLAG, "USSE2: the color pack writes o0 and ends the program (h18), no move after it"},
   {"nopackend", (uint64_t)SGX_SO_PACK_END_FLAG << SGX_SO_OFF_SHIFT, "USSE2: not packend"},
   {"salitreads", SGX_SO_SA_LIT_READS_FLAG, "USSE2: a literal read more than SGX_SALIT_READS times (4) is a limm, not one of salit's sa registers past 16 values"},
   {"nosalitreads", (uint64_t)SGX_SO_SA_LIT_READS_FLAG << SGX_SO_OFF_SHIFT, "USSE2: not salitreads"},
   {"salitwindow", SGX_SO_SA_LIT_WINDOW_FLAG, "USSE2: past the full-speed window, salit's 16 secondary values, not more (the program selected again)"},
   {"nosalitwindow", (uint64_t)SGX_SO_SA_LIT_WINDOW_FLAG << SGX_SO_OFF_SHIFT, "USSE2: not salitwindow"},
   {"f16mul", SGX_SO_F16_MUL_FLAG, "USSE2: a mediump color of the one F16 texel times a mediump uniform is one four-lane F16 multiply and the pack"},
   {"nof16mul", (uint64_t)SGX_SO_F16_MUL_FLAG << SGX_SO_OFF_SHIFT, "USSE2: not f16mul"},
   {"wdfsink", SGX_SO_WDF_SINK_FLAG, "USSE2: words that need nothing of a dependent read (pa coordinate, sa state) go between its smp and its wdf"},
   {"nowdfsink", (uint64_t)SGX_SO_WDF_SINK_FLAG << SGX_SO_OFF_SHIFT, "USSE2: not wdfsink"},
   {"waitgroup", SGX_SO_WAIT_GROUP_FLAG, "USSE2: reads issued back to back share one wait"},
   {"nowaitgroup", (uint64_t)SGX_SO_WAIT_GROUP_FLAG << SGX_SO_OFF_SHIFT, "USSE2: not waitgroup"},
   {"runneg", SGX_SO_RUN_NEG_FLAG, "USSE2: a four-lane run copied with one negate (or absolute value) on every lane is copied plain, the modifier kept on the run"},
   {"norunneg", (uint64_t)SGX_SO_RUN_NEG_FLAG << SGX_SO_OFF_SHIFT, "USSE2: not runneg"},
   {"litmask", SGX_SO_LIT_MASK_FLAG, "USSE2: litreuse takes a negate's or absolute value's sign mask for a literal, also where a uniform has those bits"},
   {"nolitmask", (uint64_t)SGX_SO_LIT_MASK_FLAG << SGX_SO_OFF_SHIFT, "USSE2: not litmask"},
   {"depquad5", SGX_SO_DEP_QUAD5_FLAG, "USSE2: a fifth dependent read's texture state in sa16-19 from the secondary, not four limms"},
   {"nodepquad5", (uint64_t)SGX_SO_DEP_QUAD5_FLAG << SGX_SO_OFF_SHIFT, "USSE2: not depquad5"},
   {"wdfsinkpa", SGX_SO_WDF_SINK_PA_FLAG, "USSE2: wdfsink also moves words that write pa under a read"},
   {"nowdfsinkpa", (uint64_t)SGX_SO_WDF_SINK_PA_FLAG << SGX_SO_OFF_SHIFT, "USSE2: not wdfsinkpa"},
   {"coordprop", SGX_SO_COORD_PROP_FLAG, "USSE2: a read takes its coordinate from its copies' source"},
   {"nocoordprop", (uint64_t)SGX_SO_COORD_PROP_FLAG << SGX_SO_OFF_SHIFT, "USSE2: not coordprop"},
   {"eagertemps", SGX_SO_EAGER_TEMPS_FLAG, "USSE2: reads past the pa window take temporaries too"},
   {"noeagertemps", (uint64_t)SGX_SO_EAGER_TEMPS_FLAG << SGX_SO_OFF_SHIFT, "USSE2: not eagertemps"},
   {"coordpropx", SGX_SO_COORD_PROP_X_FLAG, "USSE2: coordprop also for a 2D read with a bias"},
   {"nocoordpropx", (uint64_t)SGX_SO_COORD_PROP_X_FLAG << SGX_SO_OFF_SHIFT, "USSE2: not coordpropx"},
   {"selfold", SGX_SO_SEL_FOLD_FLAG, "a chain of nested selects of SGX_SEL_FOLD_MIN or more is made front to back (its values live where they are made)"},
   {"noselfold", (uint64_t)SGX_SO_SEL_FOLD_FLAG << SGX_SO_OFF_SHIFT, "not selfold"},
   {"fmaswap", SGX_SO_FMA_SWAP_FLAG, "USSE2: an fma's factors swapped where that needs fewer copy words"},
   {"nofmaswap", (uint64_t)SGX_SO_FMA_SWAP_FLAG << SGX_SO_OFF_SHIFT, "USSE2: not fmaswap"},
   {"coordpropcube", SGX_SO_COORD_PROP_CUBE_FLAG, "USSE2: coordprop also for an implicit-LOD cube read of a pixel input's pa, at an even word"},
   {"nocoordpropcube", (uint64_t)SGX_SO_COORD_PROP_CUBE_FLAG << SGX_SO_OFF_SHIFT, "USSE2: not coordpropcube"},
   {"none", SGX_SO_NONE_FLAG, "USSE2: every superoptimizer rule off, defaults included"},
   DEBUG_NAMED_VALUE_END,
};

DEBUG_GET_ONCE_FLAGS_OPTION(sgx_so, "SGX_COMPILER_SO", sgx_so_options, 0)

#define SGX_SO_ON_MASK BITFIELD64_MASK(SGX_SO_OFF_SHIFT)

/* the rules in force: the defaults, those named on, less those named off (all off with none) */
uint64_t
sgx_so_env(void)
{
   const uint64_t e = debug_get_option_sgx_so();
   const uint64_t base = e & SGX_SO_NONE_FLAG ? 0 : SGX_SO_DEFAULT_MASK;

   return ((base | e) & ~(e >> SGX_SO_OFF_SHIFT)) & SGX_SO_ON_MASK & ~SGX_SO_NONE_FLAG;
}

/* SGX_COMPILER_DEBUG2 as the environment gives it, for passes that run before sgx_compile */
uint64_t
sgx_debug2_env(void)
{
   return debug_get_option_sgx_debug2();
}

/* what a compile says of its program besides the program */
struct sgx_compile_facts {
   bool merged;    /* planned with a merged PDS sample (sgx_ctx.pds_merged) */
   bool kept_uses; /* a cheap value read more than once was kept (sgx_ctx.kept_uses) */
   bool sel_chain; /* a select chain selfold would fold (sgx_ctx.sel_chain) */
};

static int
sgx_compile_once(nir_shader *nir, const struct sgx_compile_options *opts,
                 const struct sgx_varyings *vary, bool keep_uses, struct sgx_shader *out,
                 struct sgx_compile_facts *facts)
{
   struct sgx_ctx *c = rzalloc(NULL, struct sgx_ctx);
   int ret = -1;
   memset(out, 0, sizeof(*out));
   c->debug = debug_get_option_sgx_debug() | opts->debug;
   c->debug2 = debug_get_option_sgx_debug2() | opts->debug2;
   c->so = sgx_so_env() & ~opts->so_off;
   c->nir = nir;
   c->keep_uses = keep_uses;
   c->start_ns = os_time_get_nano();
   c->opts = opts;
   /* (the compiler's tests name no core) */
   c->core = opts->core ? opts->core : sgx_core_by_name("sgx545");
   c->vary = vary;
   /* USSE2 (the SGX544): a set of an odd number of components is laid out
    * one larger, a whole number of register pairs. The TA's set sizes word
    * has no code for one component (sgx544_ta_sets), and the fragment program
    * iterates pairs (assign_io); the vertex program leaves the last dword
    * unwritten. The copy keeps the caller's layout as it is */
   if (opts->usse2 && vary) {
      struct sgx_varyings *pad = ralloc(c, struct sgx_varyings);

      *pad = *vary;
      for (unsigned k = 0; k < SGX_MAX_SETS; k++)
         pad->set_comps[k] = align(pad->set_comps[k], SGX_USSE2_SET_COMPS_ALIGN);
      c->vary = pad;
   }
   c->stage = nir->info.stage;
   c->keep_vreg = -1;
   c->face_vreg = -1;
   c->group_own = c->group_base = c->group_k_reg = -1;
   c->face_f32 = -1;
   c->color_k = -1;
   memset(c->lit_packed_k, 0xff, sizeof(c->lit_packed_k));
   /* (USSE2 has no F16 forms: mediump and lowp run in F32, as GLSL ES allows) */
   c->p16 = opts->f16 && !opts->usse2;
   c->sa_base = c->stage == MESA_SHADER_FRAGMENT ? 9 : 10;
   util_dynarray_init(&c->vregs, c);
   util_dynarray_init(&c->words, c);
   list_inithead(&c->ins);

   sgx_lower(c);
   if (c->failed) {
      out->stage = c->stage;
      out->log = c->log;
      c->log = NULL;
      *facts = (struct sgx_compile_facts){c->pds_merged, c->kept_uses, c->sel_chain};
      ralloc_free(c);
      return -1;
   }
   if (opts->verbose)
      nir_print_shader(nir, stderr);

   if (opts->usse2) {
      ret = sgx2_compile_lowered(c, out);
      out->px_cost = c->px_cost;
      out->stage = c->stage;
      out->log = c->log;
      c->log = NULL;
      *facts = (struct sgx_compile_facts){c->pds_merged, c->kept_uses, c->sel_chain};
      ralloc_free(c);
      return ret;
   }

   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   c->vals = rzalloc_array(c, struct sgx_val, impl->ssa_alloc + 1);
   c->skip = _mesa_pointer_set_create(c);
   c->proj = _mesa_pointer_hash_table_create(c);
   c->efo = _mesa_pointer_hash_table_create(c);
   c->if_cmp = _mesa_pointer_hash_table_create(c);
   c->sample_set = _mesa_pointer_hash_table_create(c);
   c->tex_sample = _mesa_pointer_hash_table_create(c);
   if (!sgx_debug(c, SGX_DBG_NO_IF_TEST))
      find_if_compares(c, impl);
   /* not in a pixel program: there its efo runs' results vary from run to
    * run unless it has 97 or more temporaries (ISA.md "efo in pixel
    * programs") */
   if (!sgx_debug(c, SGX_DBG_NO_COISSUE) && c->core->efo_coissue &&
       c->stage != MESA_SHADER_FRAGMENT)
      find_efo(c, impl);
   if (c->stage == MESA_SHADER_FRAGMENT) {
      /* (no_pds_samples: a projected read divides in the program; so does
       * a host-tiled core's: ht_finish_fs takes no projected PDS sample) */
      if (!opts->no_pds_samples && !c->core->host_tiled)
         find_projected(c, impl);
      drop_sample_only_iters(c, impl);
      find_discard(c, impl);
      if (!(opts->rt_packed & 1)) {
         if (c->core->c10)
            find_c10(c, impl);
         if (!c->c10_root)
            find_color_source(c, impl);
      }
   }
   c->shadow_regs = _mesa_pointer_set_create(c);
   find_shadow_regs(c, impl);
   if (c->stage == MESA_SHADER_VERTEX && opts->spill_k && vary &&
       vary->mem_dwords)
      emit_spill_vs_entry(c);
   struct set *s0, *s1;
   bool split = split_slices(c, impl, &s0, &s1);
   if (split) {
      /* phase 0: the discard test, then the feedback nop */
      c->emit_filter = s0;
      emit_cf_list(c, &impl->body, NULL);
      if (!c->failed)
         emit_feedback(c);
      /* phase 1: the color, from the inputs again (no value crosses) */
      c->phase1 = true;
      c->emit_filter = s1;
      c->vals = rzalloc_array(c, struct sgx_val, impl->ssa_alloc + 1);
      if (!c->failed)
         emit_cf_list(c, &impl->body, NULL);
      if (!c->failed)
         emit_color(c);
      c->emit_filter = NULL;
   } else {
      emit_cf_list(c, &impl->body, NULL);
      if (!c->failed && c->stage == MESA_SHADER_FRAGMENT)
         emit_color(c);
   }
   if (!c->failed)
      merge_runs(c);
   if (!c->failed)
      fold_movs(c);
   if (!c->failed)
      far_f16_uniforms(c);
   if (!c->failed)
      mem_index(c);
   if (!c->failed)
      mem_uniforms(c);
   if (!c->failed && (c->stage == MESA_SHADER_FRAGMENT || c->group_own >= 0))
      mark_helpers(c);
   if (!c->failed)
      efo_runs(c);
   if (!c->failed)
      allocate(c);
   if (!c->failed)
      drop_self_moves(c);
   if (!c->failed)
      chain_efos(c);
   if (!c->failed)
      interleave_samples(c);
   if (!c->failed) {
      uniform_layout(c);
      ret = sgx_finish_program(c, out);
      if (ret == 0 && split)
         split_output(out);
      /* a program that discards (phase 0 of a split one) ends in its
       * feedback point, where the driver puts the visibility test */
      if (ret == 0 && out->discards &&
          (!out->n_blocks ||
           out->blocks[out->n_blocks - 1].kind != SGX_BLOCK_FEEDBACK ||
           out->blocks[out->n_blocks - 1].at != out->n_code - 1)) {
         sgx_fail(c, "discard: the feedback point isn't the last instruction");
         ret = -1;
      }
   }
   out->px_cost = c->px_cost;
   out->stage = c->stage;
   out->log = c->log;
   c->log = NULL;
   if (c->failed)
      ret = -1;
   ralloc_free(c);
   return ret;
}

/*
 * A cheap value (a comparison of uniforms or inputs, a scaled vector) read more than once is
 * computed once and kept, or computed again at each use (remat_uses_pass): fewer words, or fewer
 * registers. Fewer words are better while the registers do not run short, so the program that
 * keeps them is made first. Only if it fails, or is a pixel program whose window is past the one
 * where a word costs more (past S2_COST_FULL_SPEED_WINDOW_REGS, 48, or at 96, measured on the
 * tablet 2026-12-26: sgx544-timing.md), is the other made too, and the one
 * that costs less by s2_cost kept. A program that discards is always the other (sgx_lower). A caller
 * that makes a program again for other values says what was chosen (sgx_compile_options.remat).
 * SGX_COMPILER_DEBUG2=rematalways: computed again at every use, as before.
 */
static int
sgx_compile_remat(nir_shader *nir, const struct sgx_compile_options *opts,
                  const struct sgx_varyings *vary, struct sgx_shader *out, bool *merged,
                  bool *sel_chain)
{
   const uint64_t debug2 = debug_get_option_sgx_debug2() | opts->debug2;
   const bool choose = opts->usse2 && !(debug2 & SGX_DBG2_REMAT_ALWAYS);
   const bool keep = choose && opts->remat != SGX_REMAT_USES;
   /* (the lowering changes the NIR) */
   nir_shader *copy = choose ? nir_shader_clone(NULL, nir) : NULL;
   struct sgx_compile_facts facts = {0};
   int ret = sgx_compile_once(nir, opts, vary, keep, out, &facts);

   *merged = facts.merged;
   *sel_chain = facts.sel_chain;
   if (choose)
      out->remat = opts->remat;
   if (choose && (keep ? facts.kept_uses : ret != 0) &&
       (ret || (opts->remat == SGX_REMAT_NONE && out->stage == MESA_SHADER_FRAGMENT &&
                sgx2_past_fast_window(debug2, out)))) {
      /* (on the heap: tens of KB, and the caller's stack may be small) */
      struct sgx_shader *again = calloc(1, sizeof(*again));
      const int ret2 =
         again ? sgx_compile_once(copy, opts, vary, !keep, again, &facts) : -1;

      if (again && (ret || (!ret2 && sgx2_better(debug2, again, out)))) {
         sgx_shader_free(out);
         *out = *again;
         out->remat = keep ? SGX_REMAT_USES : SGX_REMAT_KEEPS;
         *merged = facts.merged;
         ret = ret2;
      } else {
         if (again)
            sgx_shader_free(again);
         out->remat = SGX_REMAT_KEEPS;
      }
      free(again);
   }
   ralloc_free(copy);
   return ret;
}

/*
 * An optimization never turns a shader that compiles into one that does not. A USSE2 compile that
 * fails is made again without the optional passes that can fail: first without the merged PDS
 * sample, if the program was planned with one (pds_sample_merge), then also without the
 * internal registers (s2_plan_iregs), if they were on. The lowering changes the NIR, so each
 * later compile is of a copy made first. The first compile's log is kept when every one fails.
 * SGX_COMPILER_DEBUG2=nofallback: the first failure stands, as before.
 */
static int
usse1_compile(nir_shader *nir, const struct sgx_compile_options *opts,
              const struct sgx_varyings *vary, struct sgx_shader *out)
{
   const uint64_t debug = debug_get_option_sgx_debug() | opts->debug;
   const bool iregs = opts->iregs || (debug & SGX_DBG_IREGS) || !(debug & SGX_DBG_NO_IREGS);
   const bool may_fall_back = opts->usse2 &&
                              !((debug_get_option_sgx_debug2() | opts->debug2) & SGX_DBG2_NO_FALLBACK);
   nir_shader *copy = may_fall_back ? nir_shader_clone(NULL, nir) : NULL;
   bool merged = false, sel_chain = false;
   /* (the folded form an earlier compile kept: made at once) */
   struct sgx_compile_options chosen = *opts;

   if (opts->sel_fold_choice == SGX_SEL_FOLD_CHOICE_FOLDED)
      chosen.sel_fold = true;
   opts = &chosen;
   int ret = sgx_compile_remat(nir, opts, vary, out, &merged, &sel_chain);

   out->sel_fold_choice = opts->sel_fold_choice;
   /* selfold: a pixel program past the full-speed window with a select chain is made again with
    * the chain folded front to back, and the one s2_cost puts lower kept (glmark2-like unrolled
    * break loops: c3-lp_brk's window 92 -> 28 for 54 words more, -25% on the S4; under the
    * window the fold is only words, c2-loop_v +39%) */
   if (!ret && copy && sel_chain && !opts->sel_fold &&
       opts->sel_fold_choice != SGX_SEL_FOLD_CHOICE_PLAIN && out->stage == MESA_SHADER_FRAGMENT &&
       sgx2_past_fast_window(debug_get_option_sgx_debug2() | opts->debug2, out)) {
      struct sgx_compile_options folded = *opts;
      nir_shader *fold_nir = nir_shader_clone(NULL, copy);
      struct sgx_shader *again = calloc(1, sizeof(*again));
      bool m2 = false, c2 = false;

      folded.sel_fold = true;
      if (again && fold_nir && !sgx_compile_remat(fold_nir, &folded, vary, again, &m2, &c2) &&
          sgx2_better_fold(debug_get_option_sgx_debug2() | opts->debug2, again, out)) {
         sgx_shader_free(out);
         *out = *again;
         out->sel_fold_choice = SGX_SEL_FOLD_CHOICE_FOLDED;
      } else {
         if (again)
            sgx_shader_free(again);
         out->sel_fold_choice = SGX_SEL_FOLD_CHOICE_PLAIN;
      }
      free(again);
      ralloc_free(fold_nir);
   }
   if (!ret || !copy) {
      ralloc_free(copy);
      return ret;
   }
   struct sgx_compile_options plain = *opts;
   enum sgx_fallback steps[] = {SGX_FALLBACK_NO_MERGE, SGX_FALLBACK_NO_IREGS};

   for (unsigned k = 0; k < ARRAY_SIZE(steps); k++) {
      if (steps[k] == SGX_FALLBACK_NO_MERGE && !merged)
         continue;
      if (steps[k] == SGX_FALLBACK_NO_IREGS && !iregs)
         continue;
      plain.pds_sample_merge = false;
      if (steps[k] == SGX_FALLBACK_NO_IREGS) {
         plain.iregs = false;
         plain.debug = (opts->debug | SGX_DBG_NO_IREGS) & ~(uint64_t)SGX_DBG_IREGS;
      }
      /* (the copy is spent by a compile: the next one needs a copy of its own) */
      nir_shader *again_nir = nir_shader_clone(NULL, copy);
      struct sgx_shader *again = calloc(1, sizeof(*again));
      bool merged_again = false;

      if (again &&
          !sgx_compile_remat(again_nir, &plain, vary, again, &merged_again, &sel_chain)) {
         ralloc_free(again_nir);
         ralloc_free(copy);
         sgx_shader_free(out);
         *out = *again;
         free(again);
         out->fallback = steps[k];
         out->sel_fold_choice = opts->sel_fold_choice;
         return 0;
      }
      ralloc_free(again_nir);
      if (again)
         sgx_shader_free(again);
      free(again);
   }
   ralloc_free(copy);
   return ret;
}

/* USSE2 shares this driver and the NIR lowering for now (opts->usse2):
 * sgx_compile_once hands the lowered NIR to usse2/sgx2_compile.c */
const struct sgx_backend sgx_usse1_backend = {
   .name = "USSE1",
   .compile = usse1_compile,
};
