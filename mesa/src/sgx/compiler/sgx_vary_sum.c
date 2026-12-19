/*
 * SPDX-License-Identifier: MIT
 * Copyright © 2026 Andrew Haines
 */

/*
 * Varying sums. A fragment shader that reads two float varyings only to add them to each other
 * (glmark2's jellyfish: vAmbient + vDiffuse) reads one varying instead, the vertex shader
 * writing the sum. Iteration is linear, so iterating a + b is iterating a plus iterating b:
 * the pixel program loses the adds (one a pair of components) and the second varying's
 * registers, and the PDS one iteration. The fragment shader decides (it is compiled first and
 * the vertex program follows its layout); the layout carries the sums to the vertex shader.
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

struct vsum_var {
   nir_variable *var;
   bool bad;           /* read some other way than as a plain sum's addend */
   int partner;        /* the other addend's index, -1 none yet */
};

static int
vsum_index(const struct vsum_var *vs, unsigned n, const nir_variable *var)
{
   for (unsigned i = 0; i < n; i++)
      if (vs[i].var == var)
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

/* the variable a load reads directly (a load_deref of a deref_var), or NULL */
static nir_variable *
vsum_load_var(nir_def *def)
{
   nir_instr *p = nir_def_instr(def);

   if (p->type != nir_instr_type_intrinsic)
      return NULL;
   nir_intrinsic_instr *in = nir_instr_as_intrinsic(p);
   if (in->intrinsic != nir_intrinsic_load_deref)
      return NULL;
   nir_deref_instr *d = nir_src_as_deref(in->src[0]);
   return d->deref_type == nir_deref_type_var ? d->var : NULL;
}

/* fadd of a load of one candidate and a load of another, the same component of each per
 * channel: the index of the operand that is not var (-1: not such an add) */
static int
vsum_other_src(const nir_alu_instr *alu, const nir_variable *var)
{
   if (alu->op != nir_op_fadd || alu->def.bit_size != 32)
      return -1;
   for (unsigned c = 0; c < alu->def.num_components; c++)
      if (alu->src[0].swizzle[c] != alu->src[1].swizzle[c])
         return -1;
   nir_variable *a = vsum_load_var(alu->src[0].src.ssa), *b = vsum_load_var(alu->src[1].src.ssa);
   if (a == var && b && b != var)
      return 1;
   if (b == var && a && a != var)
      return 0;
   return -1;
}

static bool
vsum_same_iteration(const nir_variable *a, const nir_variable *b)
{
   return glsl_get_vector_elements(a->type) == glsl_get_vector_elements(b->type) &&
          a->data.interpolation == b->data.interpolation &&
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

unsigned
sgx_nir_fold_varying_sums_ex(nir_shader *fs, struct sgx_vary_sum *sums, unsigned max, bool on)
{
   struct vsum_var vs[VSUM_MAX_VARS];
   unsigned n = 0, n_sum = 0;

   if (!on || fs->info.stage != MESA_SHADER_FRAGMENT || fs->info.separate_shader || !max)
      return 0;
   nir_foreach_shader_in_variable (var, fs) {
      if (vsum_candidate(var) && n < VSUM_MAX_VARS)
         vs[n++] = (struct vsum_var){.var = var, .partner = -1};
   }
   if (n < 2)
      return 0;

   nir_function_impl *impl = nir_shader_get_entrypoint(fs);
   nir_foreach_block (block, impl) {
      nir_foreach_instr (instr, block) {
         if (instr->type == nir_instr_type_intrinsic) {
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);

            /* a lowered read of the slot: not followed here */
            if (in->intrinsic == nir_intrinsic_load_input ||
                in->intrinsic == nir_intrinsic_load_interpolated_input) {
               unsigned loc = nir_intrinsic_io_semantics(in).location;
               for (unsigned i = 0; i < n; i++)
                  vs[i].bad |= vs[i].var->data.location == (int)loc;
            }
            continue;
         }
         if (instr->type != nir_instr_type_deref)
            continue;
         nir_deref_instr *d = nir_instr_as_deref(instr);
         nir_variable *var = nir_deref_instr_get_variable(d);
         int i = var ? vsum_index(vs, n, var) : -1;

         if (i < 0)
            continue;
         /* an element, an interpolateAt or a copy */
         if (d->deref_type != nir_deref_type_var) {
            vs[i].bad = true;
            continue;
         }
         nir_foreach_use_including_if (u, &d->def) {
            if (nir_src_is_if(u) || nir_src_use_instr(u)->type != nir_instr_type_intrinsic ||
                nir_instr_as_intrinsic(nir_src_use_instr(u))->intrinsic !=
                   nir_intrinsic_load_deref) {
               vs[i].bad = true;
               continue;
            }
            nir_intrinsic_instr *ld = nir_instr_as_intrinsic(nir_src_use_instr(u));
            /* each use of the load: an add of it and a load of the partner */
            nir_foreach_use_including_if (lu, &ld->def) {
               if (nir_src_is_if(lu) || nir_src_use_instr(lu)->type != nir_instr_type_alu) {
                  vs[i].bad = true;
                  continue;
               }
               nir_alu_instr *alu = nir_instr_as_alu(nir_src_use_instr(lu));
               int o = vsum_other_src(alu, var);
               int j = o < 0 ? -1 : vsum_index(vs, n, vsum_load_var(alu->src[o].src.ssa));

               if (j < 0 || (vs[i].partner >= 0 && vs[i].partner != j))
                  vs[i].bad = true;
               else
                  vs[i].partner = j;
            }
         }
      }
   }

   nir_builder b = nir_builder_create(impl);
   bool changed = false;

   for (unsigned i = 0; i < n && n_sum < max; i++) {
      int j = vs[i].partner;

      if (vs[i].bad || j < 0 || (unsigned)j <= i || vs[j].bad || vs[j].partner != (int)i ||
          !vsum_same_iteration(vs[i].var, vs[j].var))
         continue;
      /* into: the lower slot, so both stages agree on which is which */
      nir_variable *into = vs[i].var, *from = vs[j].var;
      if (from->data.location < into->data.location) {
         into = vs[j].var;
         from = vs[i].var;
      }
      /* every add of the two: the load of into alone */
      nir_foreach_block (block, impl) {
         nir_foreach_instr_safe (instr, block) {
            if (instr->type != nir_instr_type_alu)
               continue;
            nir_alu_instr *alu = nir_instr_as_alu(instr);
            int o = vsum_other_src(alu, from);

            if (o < 0 || vsum_load_var(alu->src[o].src.ssa) != into)
               continue;
            b.cursor = nir_before_instr(instr);
            nir_def *m = nir_mov_alu(&b, alu->src[o], alu->def.num_components);
            nir_def_replace(&alu->def, m);
         }
      }
      into->data.precision = vsum_precision(into->data.precision, from->data.precision);
      sums[n_sum++] = (struct sgx_vary_sum){.into = into->data.location,
                                            .from = from->data.location};
      changed = true;
   }
   if (!changed)
      return 0;
   nir_opt_dce(fs);
   /* the second addends: no longer read, not laid out */
   for (unsigned s = 0; s < n_sum; s++) {
      nir_foreach_shader_in_variable_safe (var, fs) {
         if (var->data.location == sums[s].from && !var->data.location_frac)
            exec_node_remove(&var->node);
      }
   }
   nir_progress(true, impl, nir_metadata_control_flow);
   return n_sum;
}

unsigned
sgx_nir_fold_varying_sums(nir_shader *fs, struct sgx_vary_sum *sums, unsigned max)
{
   return sgx_nir_fold_varying_sums_ex(fs, sums, max,
                                       !(sgx_debug2_env() & SGX_DBG2_NO_VARY_SUM));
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
vsum_free_slot(nir_shader *vs)
{
   uint64_t used = 0;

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
   bool changed = false;

   for (unsigned s = 0; s < fs_vary->n_sum && s < SGX_MAX_VARY_SUMS; s++) {
      nir_variable *into = vsum_output(vs, fs_vary->sum[s].into);
      nir_variable *from = vsum_output(vs, fs_vary->sum[s].from);

      /* (a vertex shader that writes neither has nothing to add; one that writes only one of
       * them leaves the other undefined, as the fragment shader would have read it) */
      if (!into || !from)
         continue;
      if (glsl_get_vector_elements(into->type) != glsl_get_vector_elements(from->type)) {
         fprintf(stderr, "sgx: varying sum: slots %u and %u differ in width in the vertex "
                         "shader\n", fs_vary->sum[s].into, fs_vary->sum[s].from);
         continue;
      }
      /* both written to temporaries; at the end, the sum to into and from as it was (from
       * isn't laid out: only transform feedback can still want it) */
      nir_variable *ti = nir_local_variable_create(impl, into->type, "vsum_into");
      nir_variable *tf = nir_local_variable_create(impl, from->type, "vsum_from");
      vsum_retarget(impl, into, ti);
      vsum_retarget(impl, from, tf);
      b.cursor = nir_after_impl(impl);
      nir_def *vi = nir_load_var(&b, ti), *vf = nir_load_var(&b, tf);
      unsigned all = nir_component_mask(glsl_get_vector_elements(into->type));

      nir_store_var(&b, into, nir_fadd(&b, vi, vf), all);
      nir_store_var(&b, from, vf, all);
      /* transform feedback captures into as the shader wrote it: that goes to a slot of its
       * own, where the capture now looks (the compiler captures at each store to a slot) */
      if (vsum_captured(vs, into->data.location)) {
         unsigned free = vsum_free_slot(vs);

         if (!free) {
            fprintf(stderr, "sgx: varying sum: no free slot for the captured varying %u\n",
                    into->data.location);
         } else {
            nir_variable *keep = nir_variable_clone(into, vs);

            keep->name = ralloc_asprintf(keep, "%s#vsum", into->name ? into->name : "v");
            keep->data.location = free;
            nir_shader_add_variable(vs, keep);
            nir_store_var(&b, keep, vi, all);
            vs->info.outputs_written |= BITFIELD64_BIT(free);
            for (unsigned i = 0; i < vs->xfb_info->output_count; i++)
               if (vs->xfb_info->outputs[i].location == into->data.location)
                  vs->xfb_info->outputs[i].location = free;
         }
      }
      changed = true;
   }
   if (!changed)
      return false;
   nir_fixup_deref_modes(vs);
   nir_lower_vars_to_ssa(vs);
   nir_progress(true, impl, nir_metadata_none);
   return true;
}
