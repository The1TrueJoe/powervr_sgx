/*
 * SPDX-License-Identifier: MIT
 * Copyright © 2026 Andrew Haines
 *
 * Compute without a compute unit: a dispatch is a render that keeps no color, and its programs are pixel
 * programs, whose loads and stores reach any memory (docs/porting/cores/usse2-isa.md "Loads and stores
 * from a pixel task"). Three forms (struct sgxv_compute):
 *
 *  - a pixel an invocation: the dispatch laid out in the plane, a workgroup local.x wide and
 *    local.y * local.z high, a rectangle for each z of the workgroups;
 *  - a pixel a workgroup (per_group), of a program with barriers or shared variables: the pixel's program
 *    runs the invocations in turn, up to each barrier. Shared variables, and what an invocation keeps
 *    across a barrier, lie in the pixel's part of the device's scratch buffer;
 *  - one pixel, the workgroups in turn too (serial), of a program with atomics on buffers or images: there
 *    is no atomic instruction, and pixels run beside each other. Only with SGX_COMPILER_DEBUG2=serialatomics:
 *    a program with atomics keeps its form by default (locked), and each
 *    atomic takes the GPU's lock (lock and release, usse2-isa.md), which a task's four instances, the
 *    2 x 2 of pixels, hold together, and then reads, changes and writes the word for each of the four
 *    in turn (sgxv_locked_atomic): 7 times faster on the A31 (atombench, 65536 adds to one word). An
 *    image's atomic is its texel word's, the same way (lower_image).
 *
 * The numbers a program starts from are varyings, so no program is made for a dispatch's size.
 */

#include "nir_builder.h"
#include "nir_control_flow.h"
#include "nir_deref.h"
#include "sgx_compiler.h"
#include "sgx_priv.h"
#include "sgxv_private.h"

/* what a pixel starts from (struct sgxv_compute_vertex), floats that are integers at every pixel's
 * center; the rasterizer steps the first two from pixel to pixel */
enum input {
   IN_X, /* the pixel in its rectangle */
   IN_Y,
   IN_Z,    /* the workgroup's z */
   IN_SLOT, /* per_group: the rectangle's first part of the scratch */
   IN_GROUPS_X, /* the dispatch's */
   IN_GROUPS_Y,
   IN_GROUPS_Z,
   IN_COUNT,  /* serial: the groups to run; else the rectangle's pixels a row */
   IN_BASE_X, /* the rectangle's first pixel in the dispatch: an invocation, or a workgroup */
   IN_BASE_Y,
   IN_GROUP_BASE_X, /* vkCmdDispatchBase's first workgroup (its z is in IN_Z) */
   IN_GROUP_BASE_Y,
   INPUTS,
};
#define INPUT_VARYINGS 3u
/* at 2^23 a float's last mantissa bit is 1: added to a number below it, the mantissa is the number, rounded
 * (a float to integer conversion is some twenty instructions) */
#define INPUT_BIAS_F32      8388608.0
#define INPUT_MANTISSA_BITS 0x7fffffu
#define PIXEL_CENTRE        0.5f
/* added to every number: the iterated value comes a little under or over it, and the add of the bias
 * drops what is past the mantissa (on the tablet a dispatch's 0.99.. became 0): a quarter over, the
 * number is the same rounded or cut */
#define INPUT_MARGIN 0.25f

/* the pixels a side of one render, and of a rectangle; a number past 2^24 is no float's */
#define RENDER_SIDE_MAX 1024u
/* a render's size is a multiple of this, so that few sizes are met (sgxv_queue_rt) */
#define RENDER_SIDE_STEP 128u
/* the invocations one render of a serial program runs, so that it ends soon */
#define SERIAL_INVOCATIONS_MAX 4096u
#define SCRATCH_ALIGN_BYTES    16u
#define AXES                   3u
/* the barriers of a program (after its loops are unrolled), and one */
#define PARTS_MAX 64u

/* ---- the programs ---- */

static bool
is_atomic(nir_intrinsic_op op)
{
   switch (op) {
   case nir_intrinsic_deref_atomic:
   case nir_intrinsic_deref_atomic_swap:
   case nir_intrinsic_image_deref_atomic:
   case nir_intrinsic_image_deref_atomic_swap:
      return true;
   default:
      return false;
   }
}

static bool
is_barrier(const nir_instr *instr)
{
   return instr->type == nir_instr_type_intrinsic &&
          nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_barrier;
}

/* (a barrier that orders memory alone does nothing: a program's own loads and stores are in order) */
static bool
drop_barrier(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   const bool *keep = data;

   if (in->intrinsic != nir_intrinsic_barrier ||
       (*keep && nir_intrinsic_execution_scope(in) >= SCOPE_WORKGROUP))
      return false;
   nir_instr_remove(&in->instr);
   return true;
}

void
sgxv_compute_prepare(nir_shader *nir, struct sgxv_compute *cs)
{
   bool barriers = false;
   unsigned count = 1;
   bool locked = false;

   for (unsigned k = 0; k < AXES; k++) {
      cs->local[k] = MAX2(nir->info.workgroup_size[k], 1);
      count *= cs->local[k];
   }
   nir_foreach_function_impl (impl, nir) {
      nir_foreach_block (block, impl) {
         nir_foreach_instr (instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);

            /* (an image's atomic is a word's, the same way: lower_image) */
            if (is_atomic(in->intrinsic) && !nir_deref_mode_is(nir_src_as_deref(in->src[0]), nir_var_mem_shared))
               locked = true;
            barriers |= in->intrinsic == nir_intrinsic_barrier &&
                        nir_intrinsic_execution_scope(in) >= SCOPE_WORKGROUP;
         }
      }
   }
   /* (the option off: in turn) */
   if (locked && !cs->serial && !(sgx_debug2_env() & SGX_DBG2_SERIAL_ATOMICS))
      cs->locked = true;
   else
      cs->serial |= locked;
   barriers &= count > 1;
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, drop_barrier, nir_metadata_control_flow, &barriers);
   nir_foreach_variable_with_modes (var, nir, nir_var_mem_shared)
      cs->per_group = true;
   cs->per_group |= barriers || cs->serial;
   cs->barriers = barriers;
   if (!nir->info.shared_memory_explicit_layout)
      NIR_PASS(_, nir, nir_lower_vars_to_explicit_types, nir_var_mem_shared, glsl_get_natural_size_align_bytes);
   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_shared, nir_address_format_32bit_offset);
   cs->shared_bytes = ALIGN_POT(nir->info.shared_size, SCRATCH_ALIGN_BYTES);
}

void
sgxv_compute_sysvals(nir_shader *nir, const struct sgxv_compute *cs)
{
   /* (the loop over the invocations counts their index; a pixel that is one has its id) */
   const nir_lower_compute_system_values_options opts = {
      .lower_cs_local_id_to_index = cs->per_group,
      .lower_local_invocation_index = !cs->per_group,
      .global_id_is_32bit = true,
   };

   NIR_PASS(_, nir, nir_lower_compute_system_values, &opts);
}

struct wrap {
   const struct sgxv_compute *cs;
   nir_variable *index;   /* the invocation of its group */
   nir_variable *group;   /* serial: the workgroup's id */
   nir_def *local_id, *group_id, *groups;
   nir_def *group_base; /* added to the workgroup's id: vkCmdDispatchBase's, in x and y */
   nir_def *memory;       /* the group's scratch: shared variables, then each invocation's */
};

static nir_def *
input(nir_builder *b, enum input in)
{
   const unsigned slot = VARYING_SLOT_VAR0 + in / SGXV_VEC4_COMPS;
   nir_variable *var = nir_find_variable_with_location(b->shader, nir_var_shader_in, slot);

   if (!var) {
      var = nir_variable_create(b->shader, nir_var_shader_in, glsl_vec4_type(), "dispatch");
      var->data.location = slot;
   }
   nir_def *v = nir_channel(b, nir_load_var(b, var), in % SGXV_VEC4_COMPS);
   const unsigned math = b->fp_math_ctrl;

   b->fp_math_ctrl = nir_fp_exact;
   v = nir_fadd_imm(b, v, INPUT_BIAS_F32);
   b->fp_math_ctrl = math;
   return nir_iand_imm(b, v, INPUT_MANTISSA_BITS);
}

nir_def *
sgxv_compute_leads(nir_builder *b)
{
   return nir_ieq_imm(b, nir_iand_imm(b, nir_ior(b, input(b, IN_X), input(b, IN_Y)), 1), 0);
}

/* the address of an invocation's scratch, or of the group's shared variables */
static nir_def *
scratch_at(nir_builder *b, const struct wrap *w, bool shared, nir_def *off, unsigned base)
{
   nir_def *at = nir_iadd(b, w->memory, off);

   if (!shared) {
      at = nir_iadd(b, at, nir_imul_imm(b, nir_load_var(b, w->index), w->cs->spill_bytes));
      base += w->cs->shared_bytes;
   }
   return nir_iadd_imm(b, at, base);
}

nir_def *
sgxv_atomic(nir_builder *b, unsigned op, nir_def *old, nir_def *a, nir_def *swap)
{
   if (op == nir_atomic_op_xchg)
      return a;
   if (op == nir_atomic_op_cmpxchg)
      return nir_bcsel(b, nir_ieq(b, old, a), swap, old);
   return nir_build_alu2(b, nir_atomic_op_to_alu((nir_atomic_op)op), old, a);
}

/* A pixel's place in its 2 x 2 (0-3): the rectangles of a locked dispatch start at even pixels (plan_rect),
 * so the parity of its place in its rectangle is that of the target's */
static nir_def *
quad_place(nir_builder *b)
{
   /* (a pixel program's 2 x 2 is its tile's, tiles starting at even pixels) */
   if (b->shader->info.stage == MESA_SHADER_FRAGMENT) {
      /* (gl_FragCoord as sgxv_pipeline.c's lower_fragment_values has it, which has run) */
      nir_variable *pos = nir_get_variable_with_location(b->shader, nir_var_shader_in, VARYING_SLOT_POS,
                                                         glsl_vec4_type());
      nir_def *xy;

      pos->data.interpolation = INTERP_MODE_SMOOTH;
      xy = nir_f2u32(b, nir_trim_vector(b, nir_load_var(b, pos), 2));

      return nir_ior(b, nir_iand_imm(b, nir_channel(b, xy, 0), 1), nir_ishl_imm(b, nir_iand_imm(b, nir_channel(b, xy, 1), 1), 1));
   }
   return nir_ior(b, nir_iand_imm(b, input(b, IN_X), 1), nir_ishl_imm(b, nir_iand_imm(b, input(b, IN_Y), 1), 1));
}

/* The four instances of a task hold the lock together and read the same word at once, so under it each in
 * turn reads (skipping the nearer cache), changes and writes (with a wait) the word; the instance whose
 * turn it is not reads and writes the device's sink (sgxv_flow.c flattens the ifs). One lock for all:
 * a task holds it only here, between no other lock */
#define LOCKED_TURNS 4u
nir_def *
sgxv_locked_atomic(nir_builder *b, nir_def *at, unsigned op, nir_def *a, nir_def *swap)
{
   nir_def *place = quad_place(b), *res = nir_imm_int(b, 0);

   nir_begin_invocation_interlock(b);
   for (unsigned k = 0; k < LOCKED_TURNS; k++) {
      nir_push_if(b, nir_ieq_imm(b, place, k));
      nir_def *old = nir_load_global(b, 1, 32, at, .align_mul = SGXV_DWORD_BYTES, .access = ACCESS_COHERENT);

      nir_store_global(b, sgxv_atomic(b, op, old, a, swap), at, .align_mul = SGXV_DWORD_BYTES,
                       .access = ACCESS_COHERENT);
      nir_push_else(b, NULL);
      nir_pop_if(b, NULL);
      res = nir_if_phi(b, old, res);
   }
   nir_end_invocation_interlock(b);
   return res;
}

static bool
lower_values(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   const struct wrap *w = data;
   nir_def *v;

   b->cursor = nir_before_instr(&in->instr);
   switch (in->intrinsic) {
   case nir_intrinsic_load_workgroup_id:
      v = nir_iadd(b, w->group ? nir_load_var(b, w->group) : w->group_id, w->group_base);
      break;
   case nir_intrinsic_load_num_workgroups:
      v = w->groups;
      break;
   case nir_intrinsic_load_local_invocation_id:
      v = w->local_id;
      break;
   case nir_intrinsic_load_local_invocation_index:
      v = nir_load_var(b, w->index);
      break;
   case nir_intrinsic_load_shared:
   case nir_intrinsic_load_scratch: {
      const bool shared = in->intrinsic == nir_intrinsic_load_shared;

      v = nir_load_global(b, in->def.num_components, in->def.bit_size,
                          scratch_at(b, w, shared, in->src[0].ssa, shared ? nir_intrinsic_base(in) : 0),
                          .align_mul = SGXV_DWORD_BYTES);
      break;
   }
   case nir_intrinsic_store_shared:
   case nir_intrinsic_store_scratch: {
      const bool shared = in->intrinsic == nir_intrinsic_store_shared;

      nir_store_global(b, in->src[0].ssa,
                       scratch_at(b, w, shared, in->src[1].ssa, shared ? nir_intrinsic_base(in) : 0),
                       .write_mask = nir_intrinsic_write_mask(in), .align_mul = SGXV_DWORD_BYTES);
      nir_instr_remove(&in->instr);
      return true;
   }
   case nir_intrinsic_shared_atomic:
   case nir_intrinsic_shared_atomic_swap: {
      nir_def *at = scratch_at(b, w, true, in->src[0].ssa, nir_intrinsic_base(in));

      v = nir_load_global(b, 1, 32, at, .align_mul = SGXV_DWORD_BYTES);
      nir_store_global(b,
                       sgxv_atomic(b, nir_intrinsic_atomic_op(in), v, in->src[1].ssa,
                                   in->intrinsic == nir_intrinsic_shared_atomic_swap ? in->src[2].ssa : NULL),
                       at, .align_mul = SGXV_DWORD_BYTES);
      break;
   }
   default:
      return false;
   }
   nir_def_replace(&in->def, v);
   return true;
}

/* ---- what lives across a barrier ---- */

/* the part (0 on, a barrier between two) each def is of, by its index */
struct parts {
   uint32_t *of;
   struct sgxv_compute *cs;
};

struct cross_use {
   nir_src *src;
   uint32_t part;
};

static bool
src_part(nir_src *src, void *data)
{
   struct { const struct parts *p; struct util_dynarray *uses; uint32_t part; } *c = data;

   if (c->p->of[src->ssa->index] != c->part)
      util_dynarray_append(c->uses, ((struct cross_use){src, c->part}));
   return true;
}

static bool
def_part(nir_def *def, void *data)
{
   struct { uint32_t *of; uint32_t part; } *c = data;

   c->of[def->index] = c->part;
   return true;
}

/* A value one part makes and another reads goes through the invocation's scratch, a constant is made
 * again; false when a barrier is inside control flow */
static bool
spill_across(nir_shader *nir, struct sgxv_compute *cs)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   struct parts p = {.cs = cs};
   struct util_dynarray uses;
   uint32_t part = 0;
   nir_builder b = nir_builder_create(impl);

   nir_index_ssa_defs(impl);
   p.of = calloc(impl->ssa_alloc + 1, sizeof(*p.of));
   if (!p.of)
      return false;
   util_dynarray_init(&uses, NULL);
   /* the parts, in the order of the blocks: a top-level block's barriers begin the next */
   for (unsigned pass = 0; pass < 2; pass++) {
      part = 0;
      nir_foreach_block (block, impl) {
         struct { uint32_t *of; uint32_t part; } dp = {p.of, part};
         struct { const struct parts *p; struct util_dynarray *uses; uint32_t part; } sp = {&p, &uses, part};

         nir_foreach_instr (instr, block) {
            if (is_barrier(instr)) {
               if (block->cf_node.parent->type != nir_cf_node_function) {
                  free(p.of);
                  util_dynarray_fini(&uses);
                  return false;
               }
               part++;
               dp.part = sp.part = part;
               continue;
            }
            if (!pass)
               nir_foreach_def(instr, def_part, &dp);
            else
               nir_foreach_src(instr, src_part, &sp);
         }
         nir_if *nif = pass ? nir_block_get_following_if(block) : NULL;

         if (nif)
            src_part(&nif->condition, &sp);
      }
   }
   /* (a def's place in the scratch, by its index: 1 + the bytes from the start) */
   uint32_t *at = calloc(impl->ssa_alloc + 1, sizeof(*at));
   uint32_t bytes = cs->spill_bytes;

   util_dynarray_foreach (&uses, struct cross_use, u) {
      nir_def *def = u->src->ssa;
      nir_instr *made = nir_def_instr(def);
      const unsigned first = def->index;

      b.cursor = nir_before_src(u->src);
      if (made->type == nir_instr_type_load_const || made->type == nir_instr_type_undef) {
         nir_instr *again = nir_instr_clone(nir, made);

         nir_builder_instr_insert(&b, again);
         nir_src_rewrite(u->src, nir_instr_def(again));
         continue;
      }
      if (!at[first]) {
         nir_builder s = nir_builder_at(nir_after_instr_and_phis(made));

         at[first] = 1 + bytes;
         nir_store_scratch(&s, def->bit_size == 1 ? nir_b2i32(&s, def) : def, nir_imm_int(&s, (int)bytes),
                           .align_mul = SGXV_DWORD_BYTES);
         bytes += def->num_components * SGXV_DWORD_BYTES;
      }
      nir_def *v = nir_load_scratch(&b, def->num_components, 32, nir_imm_int(&b, (int)(at[first] - 1)),
                                    .align_mul = SGXV_DWORD_BYTES);

      nir_src_rewrite(u->src, def->bit_size == 1 ? nir_i2b(&b, v) : v);
   }
   cs->spill_bytes = ALIGN_POT(bytes, SCRATCH_ALIGN_BYTES);
   free(at);
   free(p.of);
   util_dynarray_fini(&uses);
   nir_progress(true, impl, nir_metadata_none);
   return true;
}

/* the first barrier of the program's top level; NULL none */
static nir_instr *
first_barrier(nir_function_impl *impl)
{
   nir_foreach_block (block, impl)
      nir_foreach_instr (instr, block)
         if (is_barrier(instr))
            return instr;
   return NULL;
}

const char *
sgxv_compute_wrap(nir_shader *nir, struct sgxv_compute *cs)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   const uint32_t lx = cs->local[0], ly = cs->local[1], lz = cs->local[2], count = lx * ly * lz;
   struct wrap w = {.cs = cs};
   nir_cf_list parts[PARTS_MAX];
   unsigned n_parts = 0;
   nir_builder b;

   if (cs->barriers) {
      /* (a variable that stayed one is each invocation's) */
      NIR_PASS(_, nir, nir_lower_vars_to_explicit_types, nir_var_function_temp, glsl_get_natural_size_align_bytes);
      NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_function_temp, nir_address_format_32bit_offset);
      cs->spill_bytes = ALIGN_POT(nir->scratch_size, SCRATCH_ALIGN_BYTES);
      NIR_PASS(_, nir, nir_opt_dce);
      if (!spill_across(nir, cs))
         return "a barrier inside a branch or a loop";
      nir->scratch_size = 0;
   }
   cs->stride = cs->shared_bytes + (cs->barriers ? cs->spill_bytes * count : 0);
   if (cs->stride > SGXV_SCRATCH_BYTES)
      return "more shared memory than the scratch has";

   /* the program so far, taken apart at its barriers, and put back into the loops */
   for (nir_instr *bar; (bar = first_barrier(impl)); nir_instr_remove(bar)) {
      if (n_parts == PARTS_MAX - 1)
         return "more barriers than are run";
      nir_cf_extract(&parts[n_parts++], nir_before_impl(impl), nir_before_instr(bar));
   }
   nir_cf_extract(&parts[n_parts++], nir_before_impl(impl), nir_after_impl(impl));
   b = nir_builder_at(nir_after_impl(impl));

   nir_def *quad = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = SGXV_QUAD_K, .range = 1,
                                    .dest_type = nir_type_uint32);
   nir_def *in_x = nir_ushr(&b, input(&b, IN_X), quad), *in_y = nir_ushr(&b, input(&b, IN_Y), quad);
   nir_def *x = nir_iadd(&b, in_x, input(&b, IN_BASE_X)), *y = nir_iadd(&b, in_y, input(&b, IN_BASE_Y));
   nir_def *z = input(&b, IN_Z), *n = input(&b, IN_COUNT);

   w.groups = nir_vec3(&b, input(&b, IN_GROUPS_X), input(&b, IN_GROUPS_Y), input(&b, IN_GROUPS_Z));
   w.group_base = nir_vec3(&b, input(&b, IN_GROUP_BASE_X), input(&b, IN_GROUP_BASE_Y), nir_imm_int(&b, 0));
   if (cs->stride) {
      nir_def *slot = nir_iadd(&b, input(&b, IN_SLOT), in_x);

      if (!cs->serial)
         slot = nir_iadd(&b, slot, nir_imul(&b, in_y, n));
      w.memory = nir_iadd(&b,
                          nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = SGXV_SCRATCH_K, .range = 1,
                                           .dest_type = nir_type_uint32),
                          nir_imul_imm(&b, slot, cs->stride));
   }
   if (!cs->per_group) {
      nir_def *gx = nir_udiv_imm(&b, x, lx), *gy = nir_udiv_imm(&b, y, ly * lz);
      nir_def *row = nir_isub(&b, y, nir_imul_imm(&b, gy, ly * lz));
      nir_def *iz = nir_udiv_imm(&b, row, ly);

      w.group_id = nir_vec3(&b, gx, gy, z);
      w.local_id = nir_vec3(&b, nir_isub(&b, x, nir_imul_imm(&b, gx, lx)),
                            nir_isub(&b, row, nir_imul_imm(&b, iz, ly)), iz);
      nir_cf_reinsert(&parts[0], b.cursor);
   } else {
      nir_variable *todo = NULL;

      w.index = nir_local_variable_create(impl, glsl_uint_type(), "index");
      w.group_id = nir_vec3(&b, x, y, z);
      if (cs->serial) {
         w.group = nir_local_variable_create(impl, glsl_vector_type(GLSL_TYPE_UINT, AXES), "group");
         todo = nir_local_variable_create(impl, glsl_uint_type(), "todo");
         nir_store_var(&b, w.group, w.group_id, BITFIELD_MASK(AXES));
         nir_store_var(&b, todo, n, 1);
         nir_push_loop(&b);
         nir_break_if(&b, nir_ieq_imm(&b, nir_load_var(&b, todo), 0));
      }
      for (unsigned k = 0; k < n_parts; k++) {
         nir_store_var(&b, w.index, nir_imm_int(&b, 0), 1);
         nir_push_loop(&b);
         nir_break_if(&b, nir_uge_imm(&b, nir_load_var(&b, w.index), count));
         b.cursor = nir_cf_reinsert(&parts[k], b.cursor);
         nir_store_var(&b, w.index, nir_iadd_imm(&b, nir_load_var(&b, w.index), 1), 1);
         nir_pop_loop(&b, NULL);
      }
      if (cs->serial) {
         /* the next group: x, then y, then z */
         nir_def *g = nir_load_var(&b, w.group), *next[AXES], *carry = nir_imm_true(&b);

         for (unsigned k = 0; k < AXES; k++) {
            nir_def *up = nir_iadd(&b, nir_channel(&b, g, k), nir_b2i32(&b, carry));
            nir_def *over = nir_uge(&b, up, nir_channel(&b, w.groups, k));

            next[k] = k == AXES - 1 ? up : nir_bcsel(&b, over, nir_imm_int(&b, 0), up);
            carry = nir_iand(&b, carry, over);
         }
         nir_store_var(&b, w.group, nir_vec(&b, next, AXES), BITFIELD_MASK(AXES));
         nir_store_var(&b, todo, nir_iadd_imm(&b, nir_load_var(&b, todo), -1), 1);
         nir_pop_loop(&b, NULL);
      }
   }
   nir_progress(true, impl, nir_metadata_none);
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_values, nir_metadata_none, &w);
   NIR_PASS(_, nir, nir_lower_vars_to_ssa);
   NIR_PASS(_, nir, nir_opt_dce);
   NIR_PASS(_, nir, nir_remove_dead_variables, nir_var_function_temp | nir_var_mem_shared | nir_var_shader_in,
            NULL);
   /* a pixel program from here on */
   nir->info.stage = MESA_SHADER_FRAGMENT;
   memset(&nir->info.fs, 0, sizeof(nir->info.fs));
   nir->info.shared_size = 0;
   return NULL;
}

/* ---- storage images ---- */

struct image_lower {
   const struct sgxv_image_unit *units;
   bool locked; /* atomics under the GPU's lock (struct sgxv_compute) */
};

static bool
lower_image(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   const struct image_lower *lock = data;
   const struct sgxv_image_unit *units = lock->units, *u;
   nir_def *c[AXES], *v = NULL, *inside, *at;

   switch (in->intrinsic) {
   case nir_intrinsic_image_load:
   case nir_intrinsic_image_store:
   case nir_intrinsic_image_atomic:
   case nir_intrinsic_image_atomic_swap:
   case nir_intrinsic_image_size:
   case nir_intrinsic_image_samples:
      break;
   default:
      return false;
   }
   const enum glsl_sampler_dim dim = nir_intrinsic_image_dim(in);
   const bool array = nir_intrinsic_image_array(in), cube = dim == GLSL_SAMPLER_DIM_CUBE;
   const unsigned axes = dim == GLSL_SAMPLER_DIM_3D                                  ? 3
                         : dim == GLSL_SAMPLER_DIM_1D || dim == GLSL_SAMPLER_DIM_BUF ? 1
                                                                                     : 2;

   u = &units[nir_src_as_uint(in->src[0])];
   b->cursor = nir_before_instr(&in->instr);
   if (in->intrinsic == nir_intrinsic_image_samples) {
      nir_def_replace(&in->def, nir_imm_int(b, 1));
      return true;
   }
   if (in->intrinsic == nir_intrinsic_image_size) {
      const uint32_t size[AXES] = {u->w, u->h, u->d};
      nir_def *s[SGXV_VEC4_COMPS];
      unsigned n = 0;

      for (unsigned k = 0; k < axes; k++)
         s[n++] = nir_imm_int(b, size[k]);
      if (array)
         s[n++] = nir_imm_int(b, cube ? u->d / 6 : u->d);
      while (n < in->def.num_components)
         s[n++] = nir_imm_int(b, 0);
      nir_def_replace(&in->def, nir_vec(b, s, in->def.num_components));
      return true;
   }
   c[0] = nir_channel(b, in->src[1].ssa, 0);
   c[1] = axes > 1 ? nir_channel(b, in->src[1].ssa, 1) : nir_imm_int(b, 0);
   c[2] = array || cube || axes == 3 ? nir_channel(b, in->src[1].ssa, axes == 3 ? 2 : axes) : nir_imm_int(b, 0);
   inside = nir_iand(b, nir_ult_imm(b, c[0], u->w),
                     nir_iand(b, nir_ult_imm(b, c[1], u->h), nir_ult_imm(b, c[2], u->d)));

   const enum pipe_format f = (enum pipe_format)(u->format ? u->format : PIPE_FORMAT_R32_UINT);
   const unsigned words = util_format_get_blocksize(f) / SGXV_DWORD_BYTES;
   /* (a PLANES color's texel is a word in each plane: a word's step along a row) */
   const unsigned bytes = u->plane_stride ? SGXV_DWORD_BYTES : util_format_get_blocksize(f);

   at = nir_iadd(b, nir_imul_imm(b, c[0], bytes),
                 nir_iadd(b, nir_imul_imm(b, c[1], u->stride), nir_imul_imm(b, c[2], u->slice_stride)));
   at = nir_iadd_imm(b, at, u->va);
   nir_push_if(b, inside);
   if (in->intrinsic == nir_intrinsic_image_store) {
      nir_def *w = sgxv_pack_rgba(b, nir_trim_vector(b, in->src[3].ssa, SGXV_VEC4_COMPS), f);

      for (unsigned k = 0; u->plane_stride && k < words; k++)
         nir_store_global(b, nir_channel(b, w, k), nir_iadd_imm(b, at, k * u->plane_stride),
                          .align_mul = SGXV_DWORD_BYTES);
      if (!u->plane_stride)
         nir_store_global(b, w, at, .align_mul = SGXV_DWORD_BYTES);
      nir_pop_if(b, NULL);
      nir_instr_remove(&in->instr);
      return true;
   }
   if (in->intrinsic == nir_intrinsic_image_load) {
      nir_def *w[SGXV_PLANES_MAX];

      for (unsigned k = 0; u->plane_stride && k < words; k++)
         w[k] = nir_load_global(b, 1, 32, nir_iadd_imm(b, at, k * u->plane_stride), .align_mul = SGXV_DWORD_BYTES);
      v = u->plane_stride ? nir_vec(b, w, words) : nir_load_global(b, words, 32, at, .align_mul = SGXV_DWORD_BYTES);
      v = nir_trim_vector(b, sgxv_unpack_rgba(b, v, f), in->def.num_components);
   } else if (lock->locked) {
      /* (under the GPU's lock, an instance at a time, as a buffer's: the flattened if's other side
       * works on the sink) */
      v = sgxv_locked_atomic(b, at, nir_intrinsic_atomic_op(in), in->src[3].ssa,
                             in->intrinsic == nir_intrinsic_image_atomic_swap ? in->src[4].ssa : NULL);
   } else {
      v = nir_load_global(b, 1, 32, at, .align_mul = SGXV_DWORD_BYTES);
      nir_store_global(b,
                       sgxv_atomic(b, nir_intrinsic_atomic_op(in), v, in->src[3].ssa,
                                   in->intrinsic == nir_intrinsic_image_atomic_swap ? in->src[4].ssa : NULL),
                       at, .align_mul = SGXV_DWORD_BYTES);
   }
   nir_push_else(b, NULL);
   nir_def *none = nir_imm_zero(b, v->num_components, 32);

   nir_pop_if(b, NULL);
   nir_def_replace(&in->def, nir_if_phi(b, v, none));
   return true;
}

bool
sgxv_lower_images(nir_shader *nir, const struct sgxv_image_unit units[SGXV_IMAGES_MAX], bool locked)
{
   struct image_lower lock = {.units = units, .locked = locked};

   return nir_shader_intrinsics_pass(nir, lower_image, nir_metadata_none, &lock);
}

/* the vertex program: the position, and the pixel's numbers */
nir_shader *
sgxv_compute_vs(void)
{
   nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, sgx_nir_options(), "sgxv dispatch vs");

   for (unsigned k = 0; k < 1 + INPUT_VARYINGS; k++) {
      nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "in");
      nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "out");

      in->data.location = VERT_ATTRIB_GENERIC0 + k;
      out->data.location = k ? VARYING_SLOT_VAR0 + k - 1 : VARYING_SLOT_POS;
      nir_store_var(&b, out, nir_load_var(&b, in), BITFIELD_MASK(SGXV_VEC4_COMPS));
   }
   return b.shader;
}

/* ---- a dispatch, replayed ---- */

struct vertex {
   float pos[SGXV_VEC4_COMPS];
   float in[INPUT_VARYINGS * SGXV_VEC4_COMPS];
};
static_assert(sizeof(struct vertex) == SGXV_COMPUTE_VERTEX_BYTES, "the pipeline's vertex input");

#define RECT_VERTICES 6u /* two triangles */
#define LOCKED_ALIGN_PX 2u /* a 2 x 2 */

/* the rectangles of one render, in rows as they come */
struct plan {
   struct sgxv_queue *q;
   const struct sgxv_cmd_dispatch *d;
   uint32_t groups[AXES];
   struct util_dynarray verts; /* struct vertex */
   uint32_t x, y, row_h; /* where the next goes */
   uint32_t w, h;        /* what the render has so far */
   uint32_t slots;       /* the parts of the scratch taken */
   VkResult r;
};

static void
plan_run(struct plan *p)
{
   struct sgxv_cmd_draw dr = p->d->draw;
   const uint32_t n = util_dynarray_num_elements(&p->verts, struct vertex);
   const uint32_t w = align(p->w, RENDER_SIDE_STEP), h = align(p->h, RENDER_SIDE_STEP);

   if (n && p->r == VK_SUCCESS) {
      util_dynarray_foreach (&p->verts, struct vertex, v) {
         v->pos[0] = v->pos[0] * 2.0f / (float)RENDER_SIDE_MAX - 1.0f;
         v->pos[1] = v->pos[1] * 2.0f / (float)RENDER_SIDE_MAX - 1.0f;
      }
      dr.vb[0] = (struct sgxv_draw_vb){
         .map = util_dynarray_begin(&p->verts), .stride = sizeof(struct vertex), .bytes = p->verts.size,
      };
      dr.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
      dr.params = (struct sgxv_draw_params){.count = n, .instances = 1};
      dr.state.color_mask = SGXV_ISPB_COLOR_MASK_ALL; /* (or the pixels wouldn't run) */
      dr.state.line_width = 1.0f;
      dr.state.vp_scale[0] = dr.state.vp_translate[0] = RENDER_SIDE_MAX / 2;
      dr.state.vp_scale[1] = dr.state.vp_translate[1] = RENDER_SIDE_MAX / 2;
      dr.state.vp_scale[2] = dr.state.vp_translate[2] = 0.5f;
      dr.state.clip.x1 = w;
      dr.state.clip.y1 = h;
      p->r = sgxv_side_render(p->q, w, h, &dr);
   }
   util_dynarray_clear(&p->verts);
   p->x = p->y = p->row_h = p->w = p->h = p->slots = 0;
}

/* w x h pixels (cs.quad: 2 x 2s) from (bx, by) of the dispatch on, of the groups at z; count: IN_COUNT */
static void
plan_rect(struct plan *p, uint32_t w, uint32_t h, uint32_t bx, uint32_t by, uint32_t z, uint32_t count)
{
   const uint32_t slots = w * h;

   if (p->d->draw.p->cs.quad) {
      w *= 2;
      h *= 2;
   }
   const uint32_t stride = p->d->draw.p->cs.stride;
   const uint32_t slots_max = stride ? SGXV_SCRATCH_BYTES / stride : UINT32_MAX;

   /* (a locked dispatch's rectangles at even pixels: sgxv_locked_atomic) */
   if (p->d->draw.p->cs.locked) {
      p->x = align(p->x, LOCKED_ALIGN_PX);
      p->row_h = align(p->row_h, LOCKED_ALIGN_PX);
   }
   if (p->x + w > RENDER_SIDE_MAX) {
      p->x = 0;
      p->y += p->row_h;
      p->row_h = 0;
   }
   if (p->y + h > RENDER_SIDE_MAX || (stride && p->slots + slots > slots_max))
      plan_run(p);

   const float in[INPUTS] = {
      [IN_Z] = (float)(z + p->d->base[2]), [IN_SLOT] = (float)p->slots, [IN_GROUPS_X] = (float)p->groups[0],
      [IN_GROUPS_Y] = (float)p->groups[1], [IN_GROUPS_Z] = (float)p->groups[2], [IN_COUNT] = (float)count,
      [IN_BASE_X] = (float)bx, [IN_BASE_Y] = (float)by,
      [IN_GROUP_BASE_X] = (float)p->d->base[0], [IN_GROUP_BASE_Y] = (float)p->d->base[1],
   };
   struct vertex *v = util_dynarray_grow(&p->verts, struct vertex, RECT_VERTICES);

   if (!v) {
      p->r = VK_ERROR_OUT_OF_HOST_MEMORY;
      return;
   }
   for (unsigned k = 0; k < RECT_VERTICES; k++) {
      static const uint8_t cx[RECT_VERTICES] = {0, 1, 0, 0, 1, 1}, cy[RECT_VERTICES] = {0, 0, 1, 1, 0, 1};
      const float x = (float)(cx[k] * w), y = (float)(cy[k] * h);

      v[k] = (struct vertex){.pos = {(float)p->x + x, (float)p->y + y, 0.0f, 1.0f}};
      memcpy(v[k].in, in, sizeof(in));
      v[k].in[IN_X] = x - PIXEL_CENTRE;
      v[k].in[IN_Y] = y - PIXEL_CENTRE;
      for (unsigned j = 0; j < INPUTS; j++)
         v[k].in[j] += INPUT_MARGIN;
   }
   p->x += w;
   p->row_h = MAX2(p->row_h, h);
   p->w = MAX2(p->w, p->x);
   p->h = MAX2(p->h, p->y + h);
   p->slots += slots;
}

VkResult
sgxv_dispatch_replay(struct sgxv_queue *q, const struct sgxv_cmd_dispatch *d)
{
   const struct sgxv_compute *cs = &d->draw.p->cs;
   struct plan p = {.q = q, .d = d, .r = VK_SUCCESS};

   memcpy(p.groups, d->groups, sizeof(p.groups));
   if (d->indirect) {
      p.r = sgxv_cpu_wait(q);
      if (p.r != VK_SUCCESS)
         return p.r;
      memcpy(p.groups, d->indirect, sizeof(p.groups));
   }
   const uint64_t total = (uint64_t)p.groups[0] * p.groups[1] * p.groups[2];

   if (!total)
      return VK_SUCCESS;
   util_dynarray_init(&p.verts, NULL);
   if (cs->serial) {
      const uint32_t per = MAX2(SERIAL_INVOCATIONS_MAX / (cs->local[0] * cs->local[1] * cs->local[2]), 1);

      /* (a render each: they run one after another) */
      for (uint64_t at = 0; at < total && p.r == VK_SUCCESS; at += per) {
         plan_rect(&p, 1, 1, (uint32_t)(at % p.groups[0]), (uint32_t)(at / p.groups[0] % p.groups[1]),
                   (uint32_t)(at / p.groups[0] / p.groups[1]), (uint32_t)MIN2(per, total - at));
         plan_run(&p);
      }
   } else {
      const uint32_t w = p.groups[0] * (cs->per_group ? 1 : cs->local[0]);
      const uint32_t h = p.groups[1] * (cs->per_group ? 1 : cs->local[1] * cs->local[2]);
      /* a rectangle's own scratch fits */
      const uint32_t slots = cs->stride ? SGXV_SCRATCH_BYTES / cs->stride : RENDER_SIDE_MAX * RENDER_SIDE_MAX;
      const uint32_t side = cs->quad ? RENDER_SIDE_MAX / 2 : RENDER_SIDE_MAX;
      const uint32_t w_max = MIN2(side, slots);
      const uint32_t h_max = MIN2(side, slots / MIN2(w, w_max));

      for (uint32_t z = 0; z < p.groups[2]; z++)
         for (uint32_t y = 0; y < h; y += h_max)
            for (uint32_t x = 0; x < w && p.r == VK_SUCCESS; x += w_max) {
               const uint32_t rw = MIN2(w_max, w - x);

               plan_rect(&p, rw, MIN2(h_max, h - y), x, y, z, rw);
            }
      plan_run(&p);
   }
   util_dynarray_fini(&p.verts);
   return p.r;
}
