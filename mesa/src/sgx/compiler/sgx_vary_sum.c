/*
 * SPDX-License-Identifier: MIT
 * Copyright © 2026 Andrew Haines
 */

/*
 * Varying sums. Iteration is linear: iterating k + a * x + b * y is k + a * (x iterated) +
 * b * (y iterated). So what a fragment shader computes from its varyings with additions,
 * negations and products by constants (glmark2's jellyfish: vAmbient + vDiffuse; vWorld.x / 24
 * and (vWorld.z - vWorld.y) / 48 for its caustics' coordinate) the vertex shader can compute,
 * and the fragment shader reads the results as varyings of their own. The pixel program loses
 * that arithmetic, and the PDS iterates the forms instead of the varyings they read when there
 * are no more of them.
 *
 * The fragment shader decides (it is compiled first and the vertex program follows its
 * layout): every read of a varying it takes part in is either inside such arithmetic or a
 * root, a value the rest of the program reads; each root's linear form becomes a component of
 * a new varying, placed in the slots of the varyings the forms name, which are no longer read.
 * The layout carries the forms (sgx_varyings.sum) to the vertex shader, which writes its
 * outputs to temporaries and stores the forms at the end.
 */
#include <stdio.h>
#include <string.h>

#include "nir.h"
#include "nir_builder.h"
#include "nir_deref.h"
#include "nir_xfb_info.h"

#include "sgx_priv.h"

/* the most fragment inputs looked at: the varying slots there are */
#define VSUM_MAX_VARS 32
/* the deepest arithmetic followed from a root (a bound on a scan of the program) */
#define VSUM_MAX_DEPTH 16
/* the most roots (values the program reads of the forms) */
#define VSUM_MAX_ROOTS 64
/* components of a vector varying */
#define VSUM_VEC4_COMPS 4
/* instr->pass_flags: arithmetic whose every component is a linear form */
#define VSUM_LIN_FLAG 1u
/* instr->pass_flags: and arithmetic (not a vector of components or a move) */
#define VSUM_ARITH_FLAG 2u
/* the most values one walk from a root visits */
#define VSUM_MAX_STEPS 256u

struct vsum_var {
   nir_variable *var;
   bool bad;     /* read some other way than through a load of the whole variable */
   bool touched; /* some read of it goes into the arithmetic */
   int group;    /* its group: varyings the same forms name */
};

/* a linear form: k + the sum of coef * (varying var, component comp) */
struct vsum_form {
   unsigned n;
   struct {
      uint8_t var, comp;
      float coef;
   } t[SGX_MAX_VARY_SUM_TERMS];
   float k;
   /* and coef * uniform component k (a dword of the fragment shader's constants) */
   unsigned nu;
   struct {
      uint16_t k;
      float coef;
   } u[SGX_MAX_VARY_SUM_UNIFORMS];
};

struct vsum_ctx {
   nir_shader *fs;
   struct vsum_var v[VSUM_MAX_VARS];
   unsigned n;
   unsigned steps; /* of the current vsum_lin walk */
   bool uniforms;  /* uniform terms allowed (sgx_nir_fold_varying_sums_u) */
};

/* a load_uniform's offsets count components, a vec4 slot apart for each driver_location */
#define VSUM_UNIFORM_SLOT_COMPS 4u

/* the float uniform (scalar or vector, not an array) whose components hold constant dword k, its
 * component there in *comp; NULL none */
static const nir_variable *
vsum_uniform_var(const nir_shader *s, unsigned k, unsigned *comp)
{
   nir_foreach_variable_with_modes (var, s, nir_var_uniform) {
      const struct glsl_type *t = var->type;
      const unsigned first = var->data.driver_location * VSUM_UNIFORM_SLOT_COMPS;

      if (!glsl_type_is_vector_or_scalar(t) || glsl_get_base_type(t) != GLSL_TYPE_FLOAT ||
          !var->name || strlen(var->name) >= SGX_VARY_SUM_UNIFORM_NAME_MAX)
         continue;
      if (k >= first && k < first + glsl_get_vector_elements(t)) {
         *comp = k - first;
         return var;
      }
   }
   return NULL;
}

static int
vsum_index(struct vsum_ctx *c, const nir_variable *var)
{
   for (unsigned i = 0; i < c->n; i++)
      if (c->v[i].var == var)
         return i;
   return -1;
}

/* a one-row float vector or scalar varying, iterated (not flat), at the start of its slot */
static bool
vsum_candidate(const nir_variable *var)
{
   const struct glsl_type *t = var->type;

   return var->data.location >= VARYING_SLOT_VAR0 && !var->data.location_frac &&
          var->data.location < VARYING_SLOT_VAR0 + VSUM_MAX_VARS &&
          glsl_type_is_vector_or_scalar(t) && glsl_get_base_type(t) == GLSL_TYPE_FLOAT &&
          var->data.interpolation != INTERP_MODE_FLAT && !var->data.per_view &&
          var->name && strncmp(var->name, "gl_", 3);
}

/* the candidate a value loads whole (a load_deref of a deref_var), -1 none */
static int
vsum_load_index(struct vsum_ctx *c, nir_def *def)
{
   nir_instr *p = nir_def_instr(def);

   if (p->type != nir_instr_type_intrinsic)
      return -1;
   nir_intrinsic_instr *in = nir_instr_as_intrinsic(p);
   if (in->intrinsic != nir_intrinsic_load_deref)
      return -1;
   nir_deref_instr *d = nir_src_as_deref(in->src[0]);
   if (d->deref_type != nir_deref_type_var)
      return -1;
   int i = vsum_index(c, d->var);
   return i >= 0 && !c->v[i].bad ? i : -1;
}

static bool
vsum_form_add(struct vsum_form *f, const struct vsum_form *g, float scale)
{
   f->k += scale * g->k;
   for (unsigned j = 0; j < g->n; j++) {
      unsigned at = 0;

      while (at < f->n && (f->t[at].var != g->t[j].var || f->t[at].comp != g->t[j].comp))
         at++;
      if (at == f->n) {
         if (f->n == SGX_MAX_VARY_SUM_TERMS)
            return false;
         f->t[f->n++] = g->t[j];
         f->t[at].coef = 0.0f;
      }
      f->t[at].coef += scale * g->t[j].coef;
   }
   for (unsigned j = 0; j < g->nu; j++) {
      unsigned at = 0;

      while (at < f->nu && f->u[at].k != g->u[j].k)
         at++;
      if (at == f->nu) {
         if (f->nu == SGX_MAX_VARY_SUM_UNIFORMS)
            return false;
         f->u[f->nu++].k = g->u[j].k;
         f->u[at].coef = 0.0f;
      }
      f->u[at].coef += scale * g->u[j].coef;
   }
   return true;
}

/* a component of an ALU source as a constant */
static bool
vsum_const_src(const nir_alu_instr *alu, unsigned s, unsigned comp, float *v)
{
   if (!nir_src_is_const(alu->src[s].src))
      return false;
   *v = nir_src_comp_as_float(alu->src[s].src, alu->src[s].swizzle[comp]);
   return true;
}

static bool vsum_lin(struct vsum_ctx *c, nir_def *def, unsigned comp,
                     struct vsum_form *f, unsigned depth);

static bool
vsum_lin_src(struct vsum_ctx *c, const nir_alu_instr *alu, unsigned s, unsigned comp,
             struct vsum_form *f, unsigned depth)
{
   return vsum_lin(c, alu->src[s].src.ssa, alu->src[s].swizzle[comp], f, depth + 1);
}

/* component comp of def as a linear form of the candidates, through additions, negations and
 * products by constants; false: not one */
static bool
vsum_lin(struct vsum_ctx *c, nir_def *def, unsigned comp, struct vsum_form *f,
         unsigned depth)
{
   memset(f, 0, sizeof(*f));
   if (!depth)
      c->steps = 0;
   if (depth > VSUM_MAX_DEPTH || def->bit_size != 32 || ++c->steps > VSUM_MAX_STEPS)
      return false;
   nir_instr *p = nir_def_instr(def);

   if (p->type == nir_instr_type_load_const) {
      f->k = nir_const_value_as_float(nir_instr_as_load_const(p)->value[comp], 32);
      return true;
   }
   int i = vsum_load_index(c, def);
   if (i >= 0) {
      f->n = 1;
      f->t[0].var = i;
      f->t[0].comp = comp;
      f->t[0].coef = 1.0f;
      return true;
   }
   /* a float uniform's component at a constant offset (the vertex shader reads it by name) */
   if (c->uniforms && p->type == nir_instr_type_intrinsic) {
      nir_intrinsic_instr *in = nir_instr_as_intrinsic(p);
      unsigned at;

      if (in->intrinsic != nir_intrinsic_load_uniform || !nir_src_is_const(in->src[0]))
         return false;
      const unsigned k = nir_intrinsic_base(in) + nir_src_as_uint(in->src[0]) + comp;
      if (!vsum_uniform_var(c->fs, k, &at))
         return false;
      f->nu = 1;
      f->u[0].k = k;
      f->u[0].coef = 1.0f;
      return true;
   }
   if (p->type != nir_instr_type_alu)
      return false;
   nir_alu_instr *alu = nir_instr_as_alu(p);
   struct vsum_form a, b;
   float k;

   switch (alu->op) {
   case nir_op_mov:
      return vsum_lin_src(c, alu, 0, comp, f, depth);
   case nir_op_vec2:
   case nir_op_vec3:
   case nir_op_vec4:
      return vsum_lin_src(c, alu, comp, 0, f, depth);
   case nir_op_fneg:
      return vsum_lin_src(c, alu, 0, comp, &a, depth) && vsum_form_add(f, &a, -1.0f);
   case nir_op_fadd:
   case nir_op_fsub:
      return vsum_lin_src(c, alu, 0, comp, &a, depth) &&
             vsum_lin_src(c, alu, 1, comp, &b, depth) && vsum_form_add(f, &a, 1.0f) &&
             vsum_form_add(f, &b, alu->op == nir_op_fsub ? -1.0f : 1.0f);
   case nir_op_fmul:
      for (unsigned s = 0; s < 2; s++)
         if (vsum_const_src(alu, s, comp, &k))
            return vsum_lin_src(c, alu, 1 - s, comp, &a, depth) && vsum_form_add(f, &a, k);
      return false;
   case nir_op_fdiv:
      /* (by a constant: a product by its reciprocal, as the compiler makes it) */
      return vsum_const_src(alu, 1, comp, &k) && k != 0.0f &&
             vsum_lin_src(c, alu, 0, comp, &a, depth) && vsum_form_add(f, &a, 1.0f / k);
   case nir_op_ffma:
      for (unsigned s = 0; s < 2; s++)
         if (vsum_const_src(alu, s, comp, &k))
            return vsum_lin_src(c, alu, 1 - s, comp, &a, depth) &&
                   vsum_lin_src(c, alu, 2, comp, &b, depth) && vsum_form_add(f, &a, k) &&
                   vsum_form_add(f, &b, 1.0f);
      return false;
   default:
      return false;
   }
}

/* a root: the value a reader (src of instr user, channel chan of what it reads) takes of the
 * forms; split: user is an ffma whose product is the form (the constant times src) and whose
 * addend is not, rewritten as an add of the form and the addend */
struct vsum_root {
   nir_instr *user;
   nir_src *src;
   unsigned chan;
   bool split;
   struct vsum_form form;
   /* the form is scale times what the new component holds (its first term's coefficient 1), so
    * forms that differ by a factor share a component and the product stays the program's, where
    * it fuses with an add as it did (jellyfish: x / 24 + t / 20 is an fma with the uniform
    * part a constant the driver computes) */
   float scale;
   int slot, comp; /* the new varying component, slot -1: a constant */
};

struct vsum_plan {
   struct vsum_root r[VSUM_MAX_ROOTS];
   unsigned n;
   bool full; /* past VSUM_MAX_ROOTS or a term limit: no fold */
};

static bool
vsum_has_terms(const struct vsum_form *f)
{
   for (unsigned j = 0; j < f->n; j++)
      if (f->t[j].coef != 0.0f)
         return true;
   return false;
}

/* a value that carries varyings into its readers: a load of a candidate or linear arithmetic */
static bool
vsum_carrier(struct vsum_ctx *c, nir_def *def)
{
   nir_instr *p = nir_def_instr(def);

   return vsum_load_index(c, def) >= 0 || (p->type == nir_instr_type_alu &&
                                           (p->pass_flags & VSUM_LIN_FLAG));
}

static void
vsum_add_root(struct vsum_ctx *c, struct vsum_plan *pl, nir_instr *user, nir_src *src,
              unsigned chan, nir_def *def, unsigned comp, bool split, float scale)
{
   struct vsum_form f, g;

   if (pl->n == VSUM_MAX_ROOTS || !vsum_lin(c, def, comp, &g, 0)) {
      pl->full = true;
      return;
   }
   memset(&f, 0, sizeof(f));
   if (!vsum_form_add(&f, &g, scale)) {
      pl->full = true;
      return;
   }
   /* (a uniform alone is no varying: left as it is, and so the reader) */
   if (f.nu && !vsum_has_terms(&f)) {
      pl->full = true;
      return;
   }
   float s = 1.0f;
   /* (a texture's coordinate unscaled: the PDS samples with the varying as it is) */
   for (unsigned j = 0; j < f.n && s == 1.0f && user->type != nir_instr_type_tex; j++)
      if (f.t[j].coef != 0.0f)
         s = f.t[j].coef;
   for (unsigned j = 0; j < f.n; j++)
      f.t[j].coef /= s;
   for (unsigned j = 0; j < f.nu; j++)
      f.u[j].coef /= s;
   f.k /= s;
   pl->r[pl->n++] = (struct vsum_root){.user = user, .src = src, .chan = chan, .split = split,
                                       .form = f, .scale = s, .slot = -1};
}

/* the number of channels an ALU reads of source s */
static unsigned
vsum_alu_chans(const nir_alu_instr *alu, unsigned s)
{
   return nir_ssa_alu_instr_src_components(alu, s);
}

/* an ffma with a constant multiplicand, the other a carrier, the addend not linear: the product
 * part a root (vsum_root.split); the constant's source index, -1 not such */
static int
vsum_split_ffma(struct vsum_ctx *c, const nir_alu_instr *alu)
{
   if (alu->op != nir_op_ffma || (alu->instr.pass_flags & VSUM_LIN_FLAG))
      return -1;
   for (unsigned s = 0; s < 2; s++) {
      bool all = nir_src_is_const(alu->src[s].src) && vsum_carrier(c, alu->src[1 - s].src.ssa);

      if (all)
         return s;
   }
   return -1;
}

struct vsum_src_state {
   struct vsum_ctx *c;
   struct vsum_plan *pl;
   nir_instr *instr;
};

static bool
vsum_other_reader(nir_src *src, void *data)
{
   struct vsum_src_state *st = data;

   if (nir_src_is_if(src) || !vsum_carrier(st->c, src->ssa))
      return true;
   /* (a load's own deref source is the variable, not a value) */
   if (st->instr->type == nir_instr_type_intrinsic &&
       nir_instr_as_intrinsic(st->instr)->intrinsic == nir_intrinsic_load_deref)
      return true;
   /* (no code goes before a phi) */
   if (st->instr->type == nir_instr_type_phi) {
      st->pl->full = true;
      return true;
   }
   for (unsigned ch = 0; ch < src->ssa->num_components; ch++)
      vsum_add_root(st->c, st->pl, st->instr, src, ch, src->ssa, ch, false, 1.0f);
   return true;
}

static void
vsum_find_roots(struct vsum_ctx *c, nir_function_impl *impl, struct vsum_plan *pl)
{
   nir_foreach_block (block, impl) {
      nir_foreach_instr (instr, block) {
         if (instr->type == nir_instr_type_alu) {
            nir_alu_instr *alu = nir_instr_as_alu(instr);

            if (instr->pass_flags & VSUM_LIN_FLAG)
               continue;
            int ks = vsum_split_ffma(c, alu);
            for (unsigned s = 0; s < nir_op_infos[alu->op].num_inputs; s++) {
               if (!vsum_carrier(c, alu->src[s].src.ssa))
                  continue;
               if (ks >= 0 && s == 1u - (unsigned)ks)
                  continue; /* the split product, below */
               for (unsigned ch = 0; ch < vsum_alu_chans(alu, s); ch++)
                  vsum_add_root(c, pl, instr, &alu->src[s].src, ch, alu->src[s].src.ssa,
                                alu->src[s].swizzle[ch], false, 1.0f);
            }
            if (ks >= 0) {
               const unsigned m = 1u - (unsigned)ks;

               for (unsigned ch = 0; ch < alu->def.num_components; ch++) {
                  float k = nir_src_comp_as_float(alu->src[ks].src, alu->src[ks].swizzle[ch]);

                  vsum_add_root(c, pl, instr, &alu->src[m].src, ch, alu->src[m].src.ssa,
                                alu->src[m].swizzle[ch], true, k);
               }
            }
            continue;
         }
         /* any other reader: every component of what it reads (a texture coordinate, a store) */
         struct vsum_src_state st = {c, pl, instr};
         nir_foreach_src(instr, vsum_other_reader, &st);
      }
      nir_if *nif = nir_block_get_following_if(block);
      if (nif && vsum_carrier(c, nif->condition.ssa))
         pl->full = true; /* (a branch on a float varying: not followed) */
   }
}

static void
vsum_mark_bad(struct vsum_ctx *c, nir_function_impl *impl)
{
   nir_foreach_block (block, impl) {
      nir_foreach_instr (instr, block) {
         if (instr->type == nir_instr_type_intrinsic) {
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);

            /* a lowered read of the slot: not followed here */
            if (in->intrinsic == nir_intrinsic_load_input ||
                in->intrinsic == nir_intrinsic_load_interpolated_input) {
               unsigned loc = nir_intrinsic_io_semantics(in).location;
               for (unsigned i = 0; i < c->n; i++)
                  c->v[i].bad |= c->v[i].var->data.location == (int)loc;
            }
            continue;
         }
         if (instr->type != nir_instr_type_deref)
            continue;
         nir_deref_instr *d = nir_instr_as_deref(instr);
         nir_variable *var = nir_deref_instr_get_variable(d);
         int i = var ? vsum_index(c, var) : -1;

         if (i < 0)
            continue;
         /* an element, an interpolateAt or a copy */
         if (d->deref_type != nir_deref_type_var) {
            c->v[i].bad = true;
            continue;
         }
         nir_foreach_use_including_if (u, &d->def) {
            if (nir_src_is_if(u) || nir_src_use_instr(u)->type != nir_instr_type_intrinsic ||
                nir_instr_as_intrinsic(nir_src_use_instr(u))->intrinsic !=
                   nir_intrinsic_load_deref)
               c->v[i].bad = true;
         }
      }
   }
}

/* the arithmetic whose every component is a linear form naming some candidate */
static unsigned
vsum_mark_lin(struct vsum_ctx *c, nir_function_impl *impl)
{
   unsigned n_lin = 0;

   nir_foreach_block (block, impl) {
      nir_foreach_instr (instr, block) {
         instr->pass_flags = 0;
         if (instr->type != nir_instr_type_alu)
            continue;
         nir_alu_instr *alu = nir_instr_as_alu(instr);
         bool all = true, any = false;

         for (unsigned ch = 0; all && ch < alu->def.num_components; ch++) {
            struct vsum_form f;

            all = vsum_lin(c, &alu->def, ch, &f, 0);
            any |= all && vsum_has_terms(&f);
         }
         if (all && any) {
            const bool arith = alu->op == nir_op_fadd || alu->op == nir_op_fsub ||
                               alu->op == nir_op_fneg || alu->op == nir_op_fmul ||
                               alu->op == nir_op_ffma || alu->op == nir_op_fdiv;

            instr->pass_flags = VSUM_LIN_FLAG | (arith ? VSUM_ARITH_FLAG : 0);
            n_lin += arith;
         }
      }
   }
   return n_lin;
}

static bool
vsum_same_iteration(const nir_variable *a, const nir_variable *b)
{
   return a->data.interpolation == b->data.interpolation &&
          a->data.centroid == b->data.centroid && a->data.sample == b->data.sample;
}

/* the higher of two GLSL precisions (0 none: high) */
static unsigned
vsum_precision(unsigned a, unsigned b)
{
   if (a == GLSL_PRECISION_NONE || b == GLSL_PRECISION_NONE)
      return GLSL_PRECISION_NONE;
   return MIN2(a, b);
}

static bool
vsum_same_form(const struct vsum_form *a, const struct vsum_form *b)
{
   return !memcmp(a, b, sizeof(*a));
}

/* a pair sum: two whole varyings' same component, each once (the novarylin mode) */
static bool
vsum_pair_form(const struct vsum_form *f)
{
   return f->n == 2 && f->k == 0.0f && f->t[0].coef == 1.0f && f->t[1].coef == 1.0f &&
          f->t[0].var != f->t[1].var && f->t[0].comp == f->t[1].comp;
}

static int
vsum_find(int *parent, int i)
{
   while (parent[i] != i)
      i = parent[i] = parent[parent[i]];
   return i;
}

unsigned
sgx_nir_fold_varying_sums_ex(nir_shader *fs, struct sgx_vary_sum *sums, unsigned max,
                             enum sgx_vary_sum_mode mode)
{
   return sgx_nir_fold_varying_sums_u(fs, sums, max, mode, false);
}

unsigned
sgx_nir_fold_varying_sums_u(nir_shader *fs, struct sgx_vary_sum *sums, unsigned max,
                            enum sgx_vary_sum_mode mode, bool uniforms)
{
   struct vsum_ctx *c;
   struct vsum_plan *pl;
   unsigned n_out = 0;

   if (mode == SGX_VARY_SUM_OFF || fs->info.stage != MESA_SHADER_FRAGMENT ||
       fs->info.separate_shader || !max)
      return 0;
   c = rzalloc(NULL, struct vsum_ctx);
   pl = rzalloc(c, struct vsum_plan);
   c->fs = fs;
   c->uniforms = uniforms && mode == SGX_VARY_SUM_LINEAR;
   nir_foreach_shader_in_variable (var, fs) {
      if (vsum_candidate(var) && c->n < VSUM_MAX_VARS)
         c->v[c->n++] = (struct vsum_var){.var = var, .group = -1};
   }
   nir_function_impl *impl = nir_shader_get_entrypoint(fs);
   if (!c->n)
      goto out;
   vsum_mark_bad(c, impl);
   vsum_mark_lin(c, impl);
   vsum_find_roots(c, impl, pl);
   if (pl->full)
      goto out;

   /* the varyings the arithmetic touches; each root that names none of them is left alone */
   unsigned n_split = 0;
   unsigned n_touch = 0;
   nir_foreach_block (block, impl) {
      nir_foreach_instr (instr, block) {
         if (instr->type != nir_instr_type_alu || !(instr->pass_flags & VSUM_ARITH_FLAG))
            continue;
         nir_alu_instr *alu = nir_instr_as_alu(instr);
         struct vsum_form f[NIR_MAX_VEC_COMPONENTS];
         bool pair = mode != SGX_VARY_SUM_PAIRS || alu->op == nir_op_fadd;

         for (unsigned ch = 0; ch < alu->def.num_components; ch++) {
            vsum_lin(c, &alu->def, ch, &f[ch], 0);
            pair &= mode != SGX_VARY_SUM_PAIRS || vsum_pair_form(&f[ch]);
         }
         /* (the pairs mode: only an add of two whole varyings) */
         if (!pair)
            continue;
         n_touch++;
         for (unsigned ch = 0; ch < alu->def.num_components; ch++)
            for (unsigned j = 0; j < f[ch].n; j++)
               c->v[f[ch].t[j].var].touched = true;
      }
   }
   for (unsigned r = 0; r < pl->n; r++) {
      if (!pl->r[r].split || mode == SGX_VARY_SUM_PAIRS)
         continue;
      n_split++;
      for (unsigned j = 0; j < pl->r[r].form.n; j++)
         c->v[pl->r[r].form.t[j].var].touched = true;
   }
   if (!n_touch && !n_split)
      goto out;

   /* groups: the touched varyings the same forms name, each iterated alike */
   int parent[VSUM_MAX_VARS];
   for (unsigned i = 0; i < c->n; i++)
      parent[i] = i;
   bool keep[VSUM_MAX_ROOTS] = {false};
   for (unsigned r = 0; r < pl->n; r++) {
      const struct vsum_form *f = &pl->r[r].form;
      bool mine = f->n > 0;

      for (unsigned j = 0; j < f->n; j++)
         mine &= c->v[f->t[j].var].touched;
      for (unsigned j = 0; mine && j < f->n; j++) {
         if (!vsum_same_iteration(c->v[f->t[0].var].var, c->v[f->t[j].var].var))
            goto out;
         parent[vsum_find(parent, f->t[j].var)] = vsum_find(parent, f->t[0].var);
      }
      /* (a root that names a touched varying alongside one untouched: no fold) */
      for (unsigned j = 0; !mine && j < f->n; j++)
         if (c->v[f->t[j].var].touched)
            goto out;
      keep[r] = mine;
      if (mine && mode == SGX_VARY_SUM_PAIRS && (!vsum_pair_form(f) || pl->r[r].split))
         goto out;
   }

   /* a reader whose source mixes components of the forms with others it keeps: no fold */
   for (unsigned r = 0; r < pl->n; r++) {
      for (unsigned q = r + 1; q < pl->n && pl->r[q].src == pl->r[r].src; q++)
         if (keep[r] != keep[q] && vsum_has_terms(&pl->r[keep[r] ? q : r].form))
            goto out;
   }

   /* the distinct forms, numbered per group, and the components each group gives up */
   unsigned comps_old[VSUM_MAX_VARS] = {0}, comps_new[VSUM_MAX_VARS] = {0};
   for (unsigned i = 0; i < c->n; i++) {
      if (c->v[i].touched)
         comps_old[vsum_find(parent, i)] +=
            util_last_bit(sgx_frag_input_comps_read(fs, c->v[i].var));
   }
   int first_of[VSUM_MAX_ROOTS];
   for (unsigned r = 0; r < pl->n; r++) {
      first_of[r] = -1;
      if (!keep[r])
         continue;
      for (unsigned q = 0; q < r && first_of[r] < 0; q++)
         if (keep[q] && vsum_same_form(&pl->r[q].form, &pl->r[r].form))
            first_of[r] = first_of[q] >= 0 ? first_of[q] : (int)q;
      if (first_of[r] < 0 && vsum_has_terms(&pl->r[r].form))
         comps_new[vsum_find(parent, pl->r[r].form.t[0].var)]++;
   }
   for (unsigned g = 0; g < c->n; g++)
      if (comps_new[g] > comps_old[g])
         goto out;

   /* each group's new components, four to a varying, in its varyings' slots from the lowest */
   unsigned total = 0;
   for (unsigned r = 0; r < pl->n; r++)
      total += keep[r] && first_of[r] < 0 && vsum_has_terms(&pl->r[r].form);
   if (!total || total > max)
      goto out;
   unsigned next[VSUM_MAX_VARS] = {0};
   for (unsigned r = 0; r < pl->n; r++) {
      struct vsum_root *rt = &pl->r[r];

      if (!keep[r] || !vsum_has_terms(&rt->form))
         continue;
      if (first_of[r] >= 0) {
         rt->slot = pl->r[first_of[r]].slot;
         rt->comp = pl->r[first_of[r]].comp;
         continue;
      }
      const unsigned g = vsum_find(parent, rt->form.t[0].var);
      const unsigned at = next[g]++;
      /* the group's (at / 4)th slot, lowest first */
      unsigned seen = 0;
      int slot = -1;
      for (unsigned s = VARYING_SLOT_VAR0; s < VARYING_SLOT_VAR0 + VSUM_MAX_VARS && slot < 0; s++)
         for (unsigned i = 0; i < c->n; i++)
            if (c->v[i].touched && vsum_find(parent, i) == (int)g &&
                c->v[i].var->data.location == (int)s && seen++ == at / VSUM_VEC4_COMPS)
               slot = s;
      if (slot < 0)
         goto out;
      rt->slot = slot;
      rt->comp = at % VSUM_VEC4_COMPS;
   }

   /* the new varyings: one per slot used, as wide as its last component */
   nir_variable *nv[VSUM_MAX_VARS] = {NULL};
   unsigned width[VSUM_MAX_VARS] = {0}, prec[VSUM_MAX_VARS], interp_of[VSUM_MAX_VARS];
   for (unsigned r = 0; r < pl->n; r++) {
      const struct vsum_root *rt = &pl->r[r];

      if (keep[r] && rt->slot >= 0) {
         const unsigned s = rt->slot - VARYING_SLOT_VAR0;
         width[s] = MAX2(width[s], (unsigned)rt->comp + 1);
         interp_of[s] = rt->form.t[0].var;
      }
   }
   for (unsigned s = 0; s < VSUM_MAX_VARS; s++) {
      if (!width[s])
         continue;
      const nir_variable *like = c->v[interp_of[s]].var;
      prec[s] = like->data.precision;
      for (unsigned i = 0; i < c->n; i++)
         if (c->v[i].touched && vsum_find(parent, i) == vsum_find(parent, interp_of[s]))
            prec[s] = vsum_precision(prec[s], c->v[i].var->data.precision);
      nv[s] = nir_variable_create(fs, nir_var_shader_in,
                                  glsl_vector_type(GLSL_TYPE_FLOAT, width[s]), "sgx_vsum");
      nv[s]->data.location = VARYING_SLOT_VAR0 + s;
      nv[s]->data.interpolation = like->data.interpolation;
      nv[s]->data.centroid = like->data.centroid;
      nv[s]->data.sample = like->data.sample;
      nv[s]->data.precision = prec[s];
      nv[s]->data.driver_location = like->data.driver_location;
   }
   /* the touched varyings go first: their slots are the new ones' */
   for (unsigned i = 0; i < c->n; i++)
      if (c->v[i].touched)
         exec_node_remove(&c->v[i].var->node);

   /* each reader takes its root's component of the new varying, or the constant */
   nir_builder b = nir_builder_create(impl);
   nir_def *loaded[VSUM_MAX_VARS] = {NULL};
   b.cursor = nir_before_impl(impl);
   for (unsigned s = 0; s < VSUM_MAX_VARS; s++)
      if (nv[s])
         loaded[s] = nir_load_var(&b, nv[s]);
   for (unsigned r = 0; r < pl->n; r++) {
      struct vsum_root *rt = &pl->r[r];

      if (r > 0 && pl->r[r - 1].src == rt->src)
         continue;
      bool any = false;
      for (unsigned q = r; q < pl->n && pl->r[q].src == rt->src; q++)
         any |= keep[q];
      if (!any)
         continue;
      /* every channel of this reader's source: its roots are consecutive */
      b.cursor = nir_before_instr(rt->user);
      nir_def *ch[NIR_MAX_VEC_COMPONENTS], *sc[NIR_MAX_VEC_COMPONENTS];
      unsigned nch = 0;
      bool scaled = false;
      for (unsigned q = r; q < pl->n && pl->r[q].src == rt->src; q++) {
         const struct vsum_root *rq = &pl->r[q];

         sc[nch] = nir_imm_float(&b, rq->scale);
         scaled |= rq->scale != 1.0f;
         ch[nch++] = rq->slot >= 0 ? nir_channel(&b, loaded[rq->slot - VARYING_SLOT_VAR0], rq->comp)
                                   : nir_imm_float(&b, rq->form.k);
      }
      nir_def *vec = nir_vec(&b, ch, nch), *svec = nir_vec(&b, sc, nch);
      if (rt->user->type == nir_instr_type_alu) {
         nir_alu_instr *alu = nir_instr_as_alu(rt->user);
         nir_alu_src *as = container_of(rt->src, nir_alu_src, src);

         if (rt->split) {
            /* const * carrier + addend: the new component times its scale + addend */
            nir_def *add = nir_ffma(&b, vec, svec, nir_ssa_for_alu_src(&b, alu, 2));
            nir_def_replace(&alu->def, add);
         } else {
            nir_src_rewrite(rt->src, scaled ? nir_fmul(&b, vec, svec) : vec);
            for (unsigned k = 0; k < NIR_MAX_VEC_COMPONENTS; k++)
               as->swizzle[k] = k < nch ? k : 0;
         }
      } else {
         nir_src_rewrite(rt->src, scaled ? nir_fmul(&b, vec, svec) : vec);
      }
   }

   for (unsigned r = 0; r < pl->n; r++) {
      const struct vsum_root *rt = &pl->r[r];

      if (!keep[r] || first_of[r] >= 0 || rt->slot < 0)
         continue;
      struct sgx_vary_sum *o = &sums[n_out++];
      memset(o, 0, sizeof(*o));
      o->slot = rt->slot;
      o->comp = rt->comp;
      o->k = rt->form.k;
      for (unsigned j = 0; j < rt->form.n; j++) {
         if (rt->form.t[j].coef == 0.0f)
            continue;
         o->term[o->n_terms++] = (struct sgx_vary_sum_term){
            .slot = c->v[rt->form.t[j].var].var->data.location,
            .comp = rt->form.t[j].comp,
            .coef = rt->form.t[j].coef};
      }
      for (unsigned j = 0; j < rt->form.nu; j++) {
         unsigned comp = 0;
         const nir_variable *u = vsum_uniform_var(fs, rt->form.u[j].k, &comp);

         if (rt->form.u[j].coef == 0.0f || !u)
            continue;
         struct sgx_vary_sum_uniform *ou = &o->uniform[o->n_uniforms++];
         snprintf(ou->name, sizeof(ou->name), "%s", u->name);
         ou->comp = comp;
         ou->coef = rt->form.u[j].coef;
      }
   }
   /* a root of a constant (vec3(v * 2.0, 2.0).z) is left as it is, and its vector still reads the
    * varying for channels nothing takes: every channel that is taken had a root above. Those reads are of
    * a variable the shader no longer has */
   nir_foreach_block (block, impl) {
      nir_foreach_instr_safe (instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
         const nir_variable *var = in->intrinsic == nir_intrinsic_load_deref ? nir_intrinsic_get_var(in, 0) : NULL;

         for (unsigned i = 0; var && i < c->n; i++) {
            if (c->v[i].var != var || !c->v[i].touched)
               continue;
            b.cursor = nir_before_instr(instr);
            nir_def_replace(&in->def, nir_imm_zero(&b, in->def.num_components, in->def.bit_size));
            break;
         }
      }
   }
   nir_opt_dce(fs);
   nir_progress(true, impl, nir_metadata_control_flow);
out:
   nir_foreach_block (block, impl)
      nir_foreach_instr (instr, block)
         instr->pass_flags = 0;
   ralloc_free(c);
   return n_out;
}

enum sgx_vary_sum_mode
sgx_vary_sum_mode_env(void)
{
   const uint64_t d2 = sgx_debug2_env();

   return (d2 & SGX_DBG2_NO_VARY_SUM)   ? SGX_VARY_SUM_OFF
          : (d2 & SGX_DBG2_NO_VARY_LIN) ? SGX_VARY_SUM_PAIRS
                                        : SGX_VARY_SUM_LINEAR;
}

unsigned
sgx_nir_fold_varying_sums(nir_shader *fs, struct sgx_vary_sum *sums, unsigned max)
{
   return sgx_nir_fold_varying_sums_ex(fs, sums, max, sgx_vary_sum_mode_env());
}

/* the vertex shader's float uniform of a name, NULL none */
static const nir_variable *
vsum_vs_uniform(const nir_shader *vs, const char *name, const struct glsl_type *type)
{
   nir_foreach_variable_with_modes (var, vs, nir_var_uniform)
      if (var->name && !strcmp(var->name, name) && (!type || var->type == type))
         return var;
   return NULL;
}

bool
sgx_nir_vs_has_fs_uniforms(const nir_shader *vs, const nir_shader *fs)
{
   if (!vs || !fs)
      return false;
   nir_foreach_variable_with_modes (var, fs, nir_var_uniform) {
      const struct glsl_type *t = var->type;

      if (!glsl_type_is_vector_or_scalar(t) || glsl_get_base_type(t) != GLSL_TYPE_FLOAT)
         continue;
      if (!var->name || !vsum_vs_uniform(vs, var->name, t))
         return false;
   }
   return true;
}

static nir_variable *
vsum_output(nir_shader *vs, unsigned loc)
{
   nir_foreach_shader_out_variable (var, vs) {
      if (var->data.location == (int)loc && !var->data.location_frac &&
          glsl_type_is_vector_or_scalar(var->type) &&
          glsl_get_base_type(var->type) == GLSL_TYPE_FLOAT)
         return var;
   }
   return NULL;
}

/* every reference to var through tmp instead */
static void
vsum_retarget(nir_function_impl *impl, nir_variable *var, nir_variable *tmp)
{
   nir_foreach_block (block, impl) {
      nir_foreach_instr (instr, block) {
         if (instr->type != nir_instr_type_deref)
            continue;
         nir_deref_instr *d = nir_instr_as_deref(instr);

         if (d->deref_type == nir_deref_type_var && d->var == var)
            d->var = tmp;
      }
   }
}

/* a varying slot no output uses, for an output transform feedback still captures; 0 none */
static unsigned
vsum_free_slot(nir_shader *vs, uint64_t taken)
{
   uint64_t used = taken;

   nir_foreach_shader_out_variable (var, vs) {
      if (var->data.location < VARYING_SLOT_VAR0)
         continue;
      unsigned rows = glsl_count_vec4_slots(var->type, false, false);
      for (unsigned r = 0; r < rows; r++)
         used |= BITFIELD64_BIT((var->data.location - VARYING_SLOT_VAR0 + r) & 63);
   }
   for (unsigned s = 0; s < VSUM_MAX_VARS; s++)
      if (!(used & BITFIELD64_BIT(s)))
         return VARYING_SLOT_VAR0 + s;
   return 0;
}

static bool
vsum_captured(const nir_shader *vs, unsigned loc)
{
   const nir_xfb_info *x = vs->xfb_info;

   for (unsigned i = 0; x && i < x->output_count; i++)
      if (x->outputs[i].location == loc)
         return true;
   return false;
}

bool
sgx_nir_apply_varying_sums(nir_shader *vs, const struct sgx_varyings *fs_vary)
{
   if (!fs_vary || !fs_vary->n_sum || vs->info.stage != MESA_SHADER_VERTEX)
      return false;

   nir_function_impl *impl = nir_shader_get_entrypoint(vs);
   nir_builder b = nir_builder_create(impl);
   const unsigned n_sum = MIN2(fs_vary->n_sum, SGX_MAX_VARY_SUMS);
   nir_variable *orig[VSUM_MAX_VARS] = {NULL}, *tmp[VSUM_MAX_VARS] = {NULL};
   unsigned width[VSUM_MAX_VARS] = {0};
   uint64_t new_slots = 0;

   /* the outputs the forms name, written to temporaries */
   for (unsigned s = 0; s < n_sum; s++) {
      const struct sgx_vary_sum *f = &fs_vary->sum[s];

      width[f->slot - VARYING_SLOT_VAR0] = MAX2(width[f->slot - VARYING_SLOT_VAR0], f->comp + 1u);
      new_slots |= BITFIELD64_BIT(f->slot - VARYING_SLOT_VAR0);
      /* (and an output in a slot a form takes) */
      for (unsigned j = 0; j <= f->n_terms; j++) {
         const unsigned loc = j < f->n_terms ? f->term[j].slot : f->slot;
         const unsigned i = loc - VARYING_SLOT_VAR0;

         if (i >= VSUM_MAX_VARS || orig[i] || tmp[i])
            continue;
         orig[i] = vsum_output(vs, loc);
         if (!orig[i])
            continue;
         tmp[i] = nir_local_variable_create(impl, orig[i]->type, "vsum");
         vsum_retarget(impl, orig[i], tmp[i]);
      }
   }
   b.cursor = nir_after_impl(impl);
   nir_def *val[VSUM_MAX_VARS] = {NULL};
   for (unsigned i = 0; i < VSUM_MAX_VARS; i++)
      if (tmp[i])
         val[i] = nir_load_var(&b, tmp[i]);
   /* the originals: no longer laid out; one transform feedback captures keeps its value in a
    * slot of its own, where the capture now looks (the compiler captures at each store) */
   for (unsigned i = 0; i < VSUM_MAX_VARS; i++) {
      if (!orig[i])
         continue;
      const unsigned loc = orig[i]->data.location;

      exec_node_remove(&orig[i]->node);
      if (!vsum_captured(vs, loc))
         continue;
      const unsigned free = vsum_free_slot(vs, new_slots);
      if (!free) {
         fprintf(stderr, "sgx: varying sum: no free slot for the captured varying %u\n", loc);
         continue;
      }
      nir_variable *keep = nir_variable_clone(orig[i], vs);
      /* (a variable is no ralloc context) */
      nir_variable_set_namef(vs, keep, "%s#vsum", orig[i]->name ? orig[i]->name : "v");
      keep->data.location = free;
      nir_shader_add_variable(vs, keep);
      nir_store_var(&b, keep, val[i], nir_component_mask(glsl_get_vector_elements(keep->type)));
      vs->info.outputs_written |= BITFIELD64_BIT(free);
      for (unsigned o = 0; o < vs->xfb_info->output_count; o++)
         if (vs->xfb_info->outputs[o].location == loc)
            vs->xfb_info->outputs[o].location = free;
   }
   /* the forms */
   for (unsigned sl = 0; sl < VSUM_MAX_VARS; sl++) {
      if (!width[sl])
         continue;
      nir_def *ch[VSUM_VEC4_COMPS];
      for (unsigned k = 0; k < width[sl]; k++)
         ch[k] = nir_imm_float(&b, 0.0f);
      for (unsigned s = 0; s < n_sum; s++) {
         const struct sgx_vary_sum *f = &fs_vary->sum[s];

         if (f->slot != VARYING_SLOT_VAR0 + sl)
            continue;
         nir_def *v = nir_imm_float(&b, f->k);
         for (unsigned j = 0; j < f->n_terms; j++) {
            const unsigned i = f->term[j].slot - VARYING_SLOT_VAR0;

            /* (an output the shader doesn't write: undefined, as the fragment shader read it) */
            if (i >= VSUM_MAX_VARS || !val[i] || f->term[j].comp >= val[i]->num_components)
               continue;
            v = nir_ffma(&b, nir_channel(&b, val[i], f->term[j].comp),
                         nir_imm_float(&b, f->term[j].coef), v);
         }
         for (unsigned j = 0; j < f->n_uniforms; j++) {
            const struct sgx_vary_sum_uniform *fu = &f->uniform[j];
            const nir_variable *u = vsum_vs_uniform(vs, fu->name, NULL);

            /* (the fragment shader folds them only for a vertex shader that has them all) */
            if (!u || fu->comp >= glsl_get_vector_elements(u->type)) {
               fprintf(stderr, "sgx: varying sum: the vertex shader has no uniform %s\n",
                       fu->name);
               continue;
            }
            nir_def *w = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0),
                                          .base = u->data.driver_location *
                                                     VSUM_UNIFORM_SLOT_COMPS + fu->comp,
                                          .range = VSUM_UNIFORM_SLOT_COMPS,
                                          .dest_type = nir_type_float32);
            v = nir_ffma(&b, w, nir_imm_float(&b, fu->coef), v);
         }
         ch[f->comp] = v;
      }
      nir_variable *out = nir_variable_create(vs, nir_var_shader_out,
                                              glsl_vector_type(GLSL_TYPE_FLOAT, width[sl]),
                                              "sgx_vsum");
      out->data.location = VARYING_SLOT_VAR0 + sl;
      out->data.precision = GLSL_PRECISION_HIGH;
      nir_store_var(&b, out, nir_vec(&b, ch, width[sl]), nir_component_mask(width[sl]));
   }
   nir_fixup_deref_modes(vs);
   nir_split_var_copies(vs);
   nir_lower_var_copies(vs);
   nir_lower_vars_to_ssa(vs);
   nir_progress(true, impl, nir_metadata_none);
   return true;
}

bool
sgx_frag_input_is_coord(nir_shader *nir, const nir_variable *var)
{
   if (nir->info.stage != MESA_SHADER_FRAGMENT)
      return false;
   nir_foreach_function_impl (impl, nir) {
      nir_foreach_block (block, impl) {
         nir_foreach_instr (instr, block) {
            if (instr->type != nir_instr_type_tex)
               continue;
            nir_tex_instr *tex = nir_instr_as_tex(instr);
            int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);

            if (ci < 0 || tex->is_array || tex->is_shadow ||
                (tex->op != nir_texop_tex && tex->op != nir_texop_txb &&
                 tex->op != nir_texop_txl) ||
                (tex->sampler_dim != GLSL_SAMPLER_DIM_2D &&
                 tex->sampler_dim != GLSL_SAMPLER_DIM_CUBE))
               continue;
            nir_def *coord = tex->src[ci].src.ssa;
            nir_instr *p = nir_def_instr(coord);
            if (p->type != nir_instr_type_intrinsic ||
                coord->num_components != tex->coord_components)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(p);
            if (in->intrinsic == nir_intrinsic_load_deref) {
               nir_deref_instr *d = nir_src_as_deref(in->src[0]);

               if (d->deref_type == nir_deref_type_var && d->var == var)
                  return true;
            } else if ((in->intrinsic == nir_intrinsic_load_input ||
                        in->intrinsic == nir_intrinsic_load_interpolated_input) &&
                       nir_intrinsic_io_semantics(in).location == (unsigned)var->data.location &&
                       !nir_intrinsic_component(in)) {
               return true;
            }
         }
      }
   }
   return false;
}
