/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * Geometry shaders as a vertex-program pass (docs/GL3.md, "Geometry shaders
 * on the GPU"). The SGX545 has no geometry stage, so a draw with one runs
 * twice:
 *
 * 1. The pass (sgx_nir_gs_pass): one vertex-program invocation per input
 *    primitive, drawn as points. It loads its primitive's corners from the
 *    records the driver gathered (one vec4 per vertex shader input, then the
 *    vertex id), runs the vertex shader on each, then the geometry shader.
 *    Every EmitVertex that completes a primitive stores that whole primitive
 *    (strips unrolled, flat outputs from the provoking vertex in every
 *    corner) into the input primitive's fixed slots; the slots it doesn't
 *    fill get a position outside the clip volume. Its own vertex is outside
 *    the clip volume too. One instance decides each branch for its group of
 *    four (ISA.md, "A divergent branch"), so the stores are branch-free: one
 *    that doesn't land goes to a spare primitive after the slots, which the
 *    fill puts outside the clip volume at the end.
 * 2. The draw (sgx_nir_gs_copy): a vertex program that copies a slot's
 *    vec4s to the geometry shader's outputs, the slots drawn as a list.
 *    Each vec4 an attribute DMA'd from the slots; with outputs past the
 *    varying sets, loaded by gl_VertexID instead.
 */
#include <string.h>

#include "util/hash_table.h"
#include "nir.h"
#include "nir_builder.h"
#include "nir_xfb_info.h"

#include "sgx_compiler.h"

/* where an unused slot or the pass's own vertex goes: behind the eye */
static const float sgx_gs_nowhere[4] = {0.0f, 0.0f, 0.0f, -1.0f};

static unsigned
vec4_slots(const struct glsl_type *type, bool bindless)
{
   return glsl_count_attribute_slots(type, false);
}

static unsigned
verts_in(enum mesa_prim prim)
{
   switch (prim) {
   case MESA_PRIM_POINTS:
      return 1;
   case MESA_PRIM_LINES:
      return 2;
   case MESA_PRIM_LINES_ADJACENCY:
      return 4;
   case MESA_PRIM_TRIANGLES:
      return 3;
   case MESA_PRIM_TRIANGLES_ADJACENCY:
      return 6;
   default:
      return 0;
   }
}

/* the vec4 of a varying slot, or -1 */
static int
find_loc(const uint8_t *loc, unsigned n, unsigned slot)
{
   for (unsigned j = 0; j < n; j++)
      if (loc[j] == slot)
         return j;
   return -1;
}

/* a variable's vec4s, in order; false past max */
static bool
add_locs(nir_shader *s, nir_variable_mode mode, uint8_t *loc, unsigned *n,
         unsigned max)
{
   nir_foreach_variable_with_modes (var, s, mode) {
      unsigned k = var->data.compact
                      ? DIV_ROUND_UP(glsl_get_length(var->type), 4)
                      : vec4_slots(var->type, false);

      for (unsigned i = 0; i < k; i++) {
         if (find_loc(loc, *n, var->data.location + i) >= 0)
            continue;
         if (*n == max)
            return false;
         loc[(*n)++] = var->data.location + i;
      }
   }
   return true;
}

/* a vec4 with v at component c, the rest undefined */
static nir_def *
at_component(nir_builder *b, nir_def *v, unsigned c)
{
   nir_def *ch[4];
   nir_def *u = nir_undef(b, 1, 32);

   for (unsigned i = 0; i < 4; i++)
      ch[i] =
         i >= c && i < c + v->num_components ? nir_channel(b, v, i - c) : u;
   return nir_vec(b, ch, 4);
}

/* io_semantics.location + the offset source: the vec4 an intrinsic reaches,
 * as an SSA index into loc[] (base j of its location) */
static nir_def *
io_index(nir_builder *b, nir_intrinsic_instr *in, nir_src *offset,
         const uint8_t *loc, unsigned n, bool *ok)
{
   int j = find_loc(loc, n, nir_intrinsic_io_semantics(in).location);

   if (j < 0) {
      *ok = false;
      return NULL;
   }
   *ok = true;
   return nir_iadd_imm(b, offset->ssa, j);
}

/* ------------------------------------------------------------------ VS */

struct vs_state {
   nir_variable *out; /* uvec4[n] */
   const uint8_t *loc;
   unsigned n;
   const struct sgx_gs_pass_key *key;
};

/* the vertex shader's inputs from its corner's record (param 0: the record's
 * address), its outputs to vs.out */
static bool
lower_vs_io(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct vs_state *s = data;

   b->cursor = nir_before_instr(&in->instr);
   switch (in->intrinsic) {
   case nir_intrinsic_load_input: {
      /* (32-bit words: the record holds the fetched values) */
      nir_def *off = nir_iadd_imm(
         b, nir_imul_imm(b, in->src[0].ssa, 16),
         (nir_intrinsic_base(in) * 4 + nir_intrinsic_component(in)) * 4);
      nir_def *v = nir_load_global(b, in->def.num_components, 32,
                                   nir_iadd(b, nir_load_param(b, 0), off),
                                   .align_mul = 4);
      nir_def_replace(&in->def, v);
      return true;
   }
   case nir_intrinsic_load_vertex_id:
   case nir_intrinsic_load_vertex_id_zero_base: {
      nir_def *v = nir_load_global(
         b, 1, 32,
         nir_iadd_imm(b, nir_load_param(b, 0), s->key->record_vec4s * 16),
         .align_mul = 4);
      nir_def_replace(&in->def, v);
      return true;
   }
   case nir_intrinsic_store_output: {
      bool ok;
      nir_def *j = io_index(b, in, &in->src[1], s->loc, s->n, &ok);

      if (ok) {
         nir_deref_instr *d =
            nir_build_deref_array(b, nir_build_deref_var(b, s->out), j);
         nir_store_deref(
            b, d, at_component(b, in->src[0].ssa, nir_intrinsic_component(in)),
            nir_intrinsic_write_mask(in) << nir_intrinsic_component(in));
      }
      nir_instr_remove(&in->instr);
      return true;
   }
   default:
      return false;
   }
}

/* ------------------------------------------------------------------ GS */

struct gs_state {
   const struct sgx_gs_pass_key *key;
   struct sgx_gs_pass_info *info;
   nir_variable *in;      /* uvec4[verts * MAX2(n_vs, 1)], vertex-major */
   const uint8_t *vs_loc; /* the vertex shader's vec4s */
   unsigned n_vs;
   nir_variable *cur, *p1, *p2; /* uvec4[n_out]: this vertex, the last two */
   nir_variable *cnt, *emitted, *slot;
   uint32_t flat; /* the output vec4s that are flat */
   unsigned max_vertices;
   unsigned spare; /* the spare primitive's first slot */
};

/* vertices an output primitive */
static unsigned
prim_verts(enum mesa_prim prim)
{
   return prim == MESA_PRIM_TRIANGLES ? 3 : prim == MESA_PRIM_LINES ? 2 : 1;
}

static void
load_vec4s(nir_builder *b, nir_variable *v, unsigned n, nir_def **w)
{
   for (unsigned j = 0; j < n; j++)
      w[j] = nir_load_deref(
         b, nir_build_deref_array_imm(b, nir_build_deref_var(b, v), j));
}

/* if c, w into v; else v as it is */
static void
store_vec4s_if(nir_builder *b, nir_variable *v, unsigned n, nir_def *c,
               nir_def **w, nir_def **old)
{
   for (unsigned j = 0; j < n; j++) {
      nir_deref_instr *d =
         nir_build_deref_array_imm(b, nir_build_deref_var(b, v), j);
      nir_store_deref(b, d, nir_bcsel(b, c, w[j], old[j]), 0xf);
   }
}

/* the corner's vec4s at slot at (param 0: the primitive's first slot) */
static void
store_corner(nir_builder *b, struct gs_state *s, nir_def *at, nir_def **src,
             nir_def **flat_src)
{
   const struct sgx_gs_pass_info *info = s->info;

   for (unsigned j = 0; j < info->stride; j++) {
      nir_def *w = j >= info->n_out        ? src[info->raw_of[j - info->n_out]]
                   : (s->flat & (1u << j)) ? flat_src[j]
                                           : src[j];
      nir_def *a = nir_iadd(
         b, nir_load_param(b, 0),
         nir_iadd_imm(b, nir_imul_imm(b, at, info->stride * 16), j * 16));
      nir_store_global(b, w, a, .write_mask = 0xf, .align_mul = 16);
   }
}

/* whether cf node n is in list l */
static bool
in_list(nir_cf_node *n, struct exec_list *l)
{
   foreach_list_typed (nir_cf_node, m, node, l)
      if (m == n)
         return true;
   return false;
}

/* whether the shader's own ifs around instr take it there, up to the
 * function or a loop: an instance the branch would skip may run it anyway,
 * so emits hold off by themselves (and flatten_stores drops the ifs) */
static nir_def *
path(nir_builder *b, nir_instr *instr)
{
   nir_def *c = nir_imm_true(b);
   nir_cf_node *n = &instr->block->cf_node;

   for (nir_cf_node *p = n->parent; p && p->type == nir_cf_node_if;
        n = p, p = p->parent) {
      nir_if *f = nir_cf_node_as_if(p);
      nir_def *x = f->condition.ssa;

      c = nir_iand(b, c, in_list(n, &f->then_list) ? x : nir_inot(b, x));
   }
   return c;
}

/* EmitVertex: the primitive this vertex completes, whole, at the next
 * slots (or the spare one); GL's order and provoking vertex (a strip's odd
 * triangle i is i+1, i, i+2, its first vertex i). No branches; on:
 * whether the shader's own ifs take it there. */
static void
emit(nir_builder *b, struct gs_state *s, nir_def *on)
{
   const unsigned n_out = s->info->n_out;
   const enum mesa_prim prim = s->info->prim;
   const unsigned vpp = prim_verts(prim);
   const bool first = s->key->flatshade_first;
   nir_def *n = nir_load_var(b, s->emitted);
   nir_def *cnt = nir_load_var(b, s->cnt);
   nir_def *slot = nir_load_var(b, s->slot);
   nir_def *live = nir_iand(b, on, nir_ult_imm(b, n, s->max_vertices));
   nir_def *done = nir_iand(b, live, nir_uge_imm(b, cnt, vpp - 1));
   nir_def *at = nir_bcsel(b, done, slot, nir_imm_int(b, s->spare));
   nir_def *cur[SGX_GS_MAX_OUT], *p1[SGX_GS_MAX_OUT], *p2[SGX_GS_MAX_OUT];

   load_vec4s(b, s->cur, n_out, cur);
   if (prim != MESA_PRIM_POINTS)
      load_vec4s(b, s->p1, n_out, p1);
   if (prim == MESA_PRIM_TRIANGLES) {
      nir_def *odd = nir_i2b(b, nir_iand_imm(b, cnt, 1));
      nir_def *c0[SGX_GS_MAX_OUT], *c1[SGX_GS_MAX_OUT];

      load_vec4s(b, s->p2, n_out, p2);
      for (unsigned j = 0; j < n_out; j++) {
         c0[j] = nir_bcsel(b, odd, p1[j], p2[j]);
         c1[j] = nir_bcsel(b, odd, p2[j], p1[j]);
      }
      nir_def **pv = first ? p2 : cur;
      store_corner(b, s, at, c0, pv);
      store_corner(b, s, nir_iadd_imm(b, at, 1), c1, pv);
      store_corner(b, s, nir_iadd_imm(b, at, 2), cur, pv);
      store_vec4s_if(b, s->p2, n_out, live, p1, p2);
   } else if (prim == MESA_PRIM_LINES) {
      nir_def **pv = first ? p1 : cur;
      store_corner(b, s, at, p1, pv);
      store_corner(b, s, nir_iadd_imm(b, at, 1), cur, pv);
   } else {
      store_corner(b, s, at, cur, cur);
   }
   if (prim != MESA_PRIM_POINTS)
      store_vec4s_if(b, s->p1, n_out, live, cur, p1);
   nir_def *step = nir_bcsel(b, done, nir_imm_int(b, vpp), nir_imm_int(b, 0));
   nir_store_var(b, s->slot, nir_iadd(b, slot, step), 1);
   nir_store_var(b, s->cnt, nir_iadd(b, cnt, nir_b2i32(b, live)), 1);
   nir_store_var(b, s->emitted, nir_iadd(b, n, nir_b2i32(b, live)), 1);
}

static bool
lower_gs_io(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct gs_state *s = data;

   b->cursor = nir_before_instr(&in->instr);
   switch (in->intrinsic) {
   case nir_intrinsic_load_per_vertex_input: {
      int j =
         find_loc(s->vs_loc, s->n_vs, nir_intrinsic_io_semantics(in).location);
      nir_def *v;

      if (j < 0) {
         /* (no vertex shader output there: undefined) */
         v = nir_imm_zero(b, in->def.num_components, in->def.bit_size);
      } else {
         /* (one dimension: the backend's temp arrays are vec4 lists) */
         nir_def *at =
            nir_iadd(b, nir_imul_imm(b, in->src[0].ssa, MAX2(s->n_vs, 1)),
                     nir_iadd_imm(b, in->src[1].ssa, j));
         nir_deref_instr *d =
            nir_build_deref_array(b, nir_build_deref_var(b, s->in), at);
         v = nir_channels(b, nir_load_deref(b, d),
                          BITFIELD_MASK(in->def.num_components)
                             << nir_intrinsic_component(in));
      }
      nir_def_replace(&in->def, v);
      return true;
   }
   case nir_intrinsic_store_output: {
      bool ok;
      nir_def *j =
         io_index(b, in, &in->src[1], s->info->loc, s->info->n_out, &ok);

      if (ok) {
         nir_deref_instr *d =
            nir_build_deref_array(b, nir_build_deref_var(b, s->cur), j);
         nir_store_deref(
            b, d, at_component(b, in->src[0].ssa, nir_intrinsic_component(in)),
            nir_intrinsic_write_mask(in) << nir_intrinsic_component(in));
      }
      nir_instr_remove(&in->instr);
      return true;
   }
   case nir_intrinsic_emit_vertex:
      if (nir_intrinsic_stream_id(in) == 0)
         emit(b, s, path(b, &in->instr));
      nir_instr_remove(&in->instr);
      return true;
   case nir_intrinsic_end_primitive:
      if (nir_intrinsic_stream_id(in) == 0)
         nir_store_var(b, s->cnt,
                       nir_bcsel(b, path(b, &in->instr), nir_imm_int(b, 0),
                                 nir_load_var(b, s->cnt)),
                       1);
      nir_instr_remove(&in->instr);
      return true;
   case nir_intrinsic_load_primitive_id:
      nir_def_replace(&in->def, nir_load_param(b, 1));
      return true;
   case nir_intrinsic_load_invocation_id:
      nir_def_replace(&in->def, nir_imm_int(b, 0));
      return true;
   case nir_intrinsic_load_uniform:
      /* (the geometry shader's constants follow the vertex shader's) */
      nir_intrinsic_set_base(in, nir_intrinsic_base(in) + s->key->uniform_base);
      return true;
   case nir_intrinsic_load_ubo:
      /* (and its blocks the vertex shader's) */
      if (!s->key->ubo_base)
         return false;
      nir_src_rewrite(&in->src[0],
                      nir_iadd_imm(b, in->src[0].ssa, s->key->ubo_base));
      return true;
   default:
      return false;
   }
}

/* -------------------------------------------------- divergent emits */

/* whether flatten_if may run instr where its if wouldn't; stores: an emit's */
static bool
can_flatten(nir_instr *instr, bool *stores)
{
   switch (instr->type) {
   case nir_instr_type_alu:
   case nir_instr_type_load_const:
   case nir_instr_type_undef:
   case nir_instr_type_deref:
      return true;
   case nir_instr_type_intrinsic: {
      nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);

      switch (in->intrinsic) {
      case nir_intrinsic_store_global:
         /* (held off by path() already) */
         *stores = true;
         return true;
      case nir_intrinsic_load_deref:
         return true;
      case nir_intrinsic_store_deref: {
         /* (kept as it was where the branch wouldn't go) */
         nir_deref_instr *d = nir_src_as_deref(in->src[0]);

         return nir_deref_mode_is(d, nir_var_function_temp) &&
                in->src[1].ssa->num_components ==
                   glsl_get_vector_elements(d->type);
      }
      default:
         return nir_intrinsic_infos[in->intrinsic].flags &
                NIR_INTRINSIC_CAN_REORDER;
      }
   }
   default:
      return false;
   }
}

/* a divergent if with an emit in it, its sides one block each: both sides
 * run, then, and the phis after it select */
static bool
flatten_if(nir_builder *b, nir_if *f)
{
   nir_block *t = nir_if_first_then_block(f), *e = nir_if_first_else_block(f);
   bool stores = false;

   if (!nir_src_is_divergent(&f->condition) || t != nir_if_last_then_block(f) ||
       e != nir_if_last_else_block(f))
      return false;
   nir_foreach_instr (instr, t)
      if (!can_flatten(instr, &stores))
         return false;
   nir_foreach_instr (instr, e)
      if (!can_flatten(instr, &stores))
         return false;
   if (!stores)
      return false;

   nir_block *prev = nir_cf_node_as_block(nir_cf_node_prev(&f->cf_node));
   nir_block *next = nir_cf_node_as_block(nir_cf_node_next(&f->cf_node));
   nir_def *c = f->condition.ssa;

   for (unsigned side = 0; side < 2; side++) {
      nir_foreach_instr_safe (instr, side ? e : t) {
         nir_instr_move(nir_after_block(prev), instr);
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
         if (in->intrinsic != nir_intrinsic_store_deref)
            continue;
         b->cursor = nir_before_instr(instr);
         nir_def *old = nir_load_deref(b, nir_src_as_deref(in->src[0]));
         nir_def *v = in->src[1].ssa;
         nir_src_rewrite(&in->src[1], side ? nir_bcsel(b, c, old, v)
                                           : nir_bcsel(b, c, v, old));
      }
   }
   b->cursor = nir_after_block(prev);
   nir_foreach_phi_safe (phi, next) {
      nir_def *v = nir_bcsel(b, c, nir_phi_get_src_from_block(phi, t)->src.ssa,
                             nir_phi_get_src_from_block(phi, e)->src.ssa);
      nir_def_replace(&phi->def, v);
   }
   nir_cf_node_remove(&f->cf_node);
   return true;
}

/* the first if (innermost first) flatten_if takes; the walk stops there,
 * as removing the if joins the blocks around it */
static bool
flatten_one(nir_builder *b, struct exec_list *l)
{
   foreach_list_typed (nir_cf_node, node, node, l) {
      if (node->type == nir_cf_node_if) {
         nir_if *f = nir_cf_node_as_if(node);

         if (flatten_one(b, &f->then_list) || flatten_one(b, &f->else_list) ||
             flatten_if(b, f))
            return true;
      } else if (node->type == nir_cf_node_loop) {
         if (flatten_one(b, &nir_cf_node_as_loop(node)->body))
            return true;
      }
   }
   return false;
}

/* the shader's own divergent ifs around its emits, dropped: one instance
 * decides each branch for its group of four (ISA.md, "A divergent
 * branch"), and peephole_select keeps stores in theirs */
static bool
flatten_stores(nir_shader *s)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(s);
   nir_builder b = nir_builder_create(impl);
   bool progress = false;

   nir_divergence_analysis(s);
   while (flatten_one(&b, &impl->body))
      progress = true;
   return nir_progress(progress, impl, nir_metadata_none);
}

static nir_variable *
uvec4_array(nir_shader *s, nir_variable_mode mode, unsigned n, const char *name)
{
   return nir_variable_create(s, mode, glsl_array_type(glsl_uvec4_type(), n, 0),
                              name);
}

static void
set_params(nir_function *f, unsigned n)
{
   f->num_params = n;
   f->params = rzalloc_array(f->shader, nir_parameter, n);
   for (unsigned i = 0; i < n; i++) {
      f->params[i].num_components = 1;
      f->params[i].bit_size = 32;
   }
}

/* the shader's own clone: io as intrinsics, returns and calls gone */
static nir_shader *
prepare(const nir_shader *src)
{
   nir_shader *s = nir_shader_clone(NULL, src);

   NIR_PASS(_, s, nir_lower_returns);
   NIR_PASS(_, s, nir_inline_functions);
   nir_remove_non_entrypoints(s);
   NIR_PASS(_, s, nir_lower_io, nir_var_shader_in | nir_var_shader_out,
            vec4_slots, 0);
   return s;
}

/* the geometry shader's samplers in the pass, their units moved by base
 * (the inlining clones the vertex shader's as they are) */
static void
move_samplers(nir_shader *s, nir_shader *src, struct hash_table *map,
              unsigned base)
{
   nir_foreach_variable_with_modes (var, src, nir_var_uniform) {
      const struct glsl_type *t = glsl_without_array(var->type);

      if (!glsl_type_is_sampler(t) && !glsl_type_is_texture(t))
         continue;
      nir_variable *c = nir_variable_clone(var, s);

      c->data.binding += base;
      nir_shader_add_variable(s, c);
      _mesa_hash_table_insert(map, var, c);
   }
}

/* src's units in s's masks, moved by base (st filled them when it lowered
 * the samplers; gather_info doesn't) */
static void
add_units(nir_shader *s, const nir_shader *src, unsigned base)
{
   const unsigned nt = sizeof(src->info.textures_used) * 8,
                  ns = sizeof(src->info.samplers_used) * 8;
   unsigned i;

   BITSET_FOREACH_SET (i, src->info.textures_used, nt) {
      if (i + base < nt)
         BITSET_SET(s->info.textures_used, i + base);
   }
   BITSET_FOREACH_SET (i, src->info.textures_used_by_txf, nt) {
      if (i + base < nt)
         BITSET_SET(s->info.textures_used_by_txf, i + base);
   }
   BITSET_FOREACH_SET (i, src->info.samplers_used, ns) {
      if (i + base < ns)
         BITSET_SET(s->info.samplers_used, i + base);
   }
}

nir_shader *
sgx_nir_gs_pass(const nir_shader *vs_src, const nir_shader *gs_src,
                const struct sgx_gs_pass_key *key,
                struct sgx_gs_pass_info *info, const char **why)
{
   const struct shader_info *gi = &gs_src->info;
   unsigned verts = verts_in(gi->gs.input_primitive);
   unsigned maxv = gi->gs.vertices_out;
   uint8_t vs_loc[SGX_GS_MAX_OUT];
   unsigned n_vs = 0;

   memset(info, 0, sizeof(*info));
   *why = NULL;
   if (!verts || gi->gs.invocations > 1 || !maxv) {
      *why = "a geometry shader's input primitive or invocations";
      return NULL;
   }
   switch (gi->gs.output_primitive) {
   case MESA_PRIM_POINTS:
      info->prim = MESA_PRIM_POINTS;
      info->slots = maxv;
      break;
   case MESA_PRIM_LINE_STRIP:
      info->prim = MESA_PRIM_LINES;
      info->slots = (maxv - 1) * 2;
      break;
   case MESA_PRIM_TRIANGLE_STRIP:
      info->prim = MESA_PRIM_TRIANGLES;
      info->slots = maxv >= 2 ? (maxv - 2) * 3 : 0;
      break;
   default:
      *why = "a geometry shader's output primitive";
      return NULL;
   }
   info->verts_in = verts;
   /* and the spare primitive */
   const unsigned spare = info->slots;
   if (info->slots)
      info->slots += prim_verts(info->prim);

   nir_shader *vs = prepare(vs_src), *gs = prepare(gs_src);

   /* (their own variables still list the vec4s) */
   nir_shader *vsv = nir_shader_clone(NULL, vs_src),
              *gsv = nir_shader_clone(NULL, gs_src);
   unsigned n_out = 0;
   bool fits =
      add_locs(vsv, nir_var_shader_out, vs_loc, &n_vs, SGX_GS_MAX_OUT) &&
      add_locs(gsv, nir_var_shader_out, info->loc, &n_out, SGX_GS_MAX_OUT);

   info->n_out = n_out;
   uint32_t flat = 0;

   nir_foreach_shader_out_variable (var, gsv) {
      const struct glsl_type *t = glsl_without_array_or_matrix(var->type);

      if (var->data.interpolation != INTERP_MODE_FLAT &&
          !glsl_base_type_is_integer(glsl_get_base_type(t)) &&
          var->data.location != VARYING_SLOT_PRIMITIVE_ID &&
          var->data.location != VARYING_SLOT_LAYER &&
          var->data.location != VARYING_SLOT_VIEWPORT)
         continue;
      unsigned k = var->data.compact
                      ? DIV_ROUND_UP(glsl_get_length(var->type), 4)
                      : vec4_slots(var->type, false);
      for (unsigned i = 0; i < k; i++) {
         int j = find_loc(info->loc, info->n_out, var->data.location + i);
         if (j >= 0)
            flat |= 1u << j;
      }
   }
   ralloc_free(vsv);
   ralloc_free(gsv);
   if (!fits) {
      *why = "a geometry shader's outputs";
      ralloc_free(vs);
      ralloc_free(gs);
      return NULL;
   }
   int pos = find_loc(info->loc, info->n_out, VARYING_SLOT_POS);
   info->pos = pos < 0 ? 0xff : pos;
   info->n_raw = 0;
   for (unsigned i = 0; gs_src->xfb_info && i < gs_src->xfb_info->output_count;
        i++) {
      int j = find_loc(info->loc, info->n_out,
                       gs_src->xfb_info->outputs[i].location);

      if (j >= 0 && (flat >> j & 1) &&
          info->n_out + info->n_raw < SGX_GS_MAX_OUT &&
          !memchr(info->raw_of, j, info->n_raw))
         info->raw_of[info->n_raw++] = j;
   }
   info->stride = info->n_out + info->n_raw;

   nir_builder b =
      nir_builder_init_simple_shader(MESA_SHADER_VERTEX, vs->options, "sgx_gs");
   nir_shader *s = b.shader;
   nir_variable *vs_out =
      uvec4_array(s, nir_var_shader_temp, MAX2(n_vs, 1), "sgx_vs_out");
   nir_variable *gs_in = nir_variable_create(
      s, nir_var_shader_temp,
      glsl_array_type(glsl_uvec4_type(), verts * MAX2(n_vs, 1), 0),
      "sgx_gs_in");

   /* the vertex shader: param 0 its corner's record */
   struct vs_state vst = {.loc = vs_loc, .n = n_vs, .key = key};
   vst.out = uvec4_array(vs, nir_var_shader_temp, MAX2(n_vs, 1), "out");
   nir_function_impl *vimpl = nir_shader_get_entrypoint(vs);
   /* (a function to inline now, not an entry point) */
   vimpl->function->is_entrypoint = false;
   set_params(vimpl->function, 1);
   NIR_PASS(_, vs, nir_shader_intrinsics_pass, lower_vs_io, nir_metadata_none,
            &vst);

   /* the geometry shader: param 0 its first slot's address, 1 its primitive
    * number */
   struct gs_state gst = {.key = key,
                          .info = info,
                          .vs_loc = vs_loc,
                          .n_vs = n_vs,
                          .flat = flat,
                          .max_vertices = maxv,
                          .spare = spare};
   nir_function_impl *gimpl = nir_shader_get_entrypoint(gs);
   gimpl->function->is_entrypoint = false;
   set_params(gimpl->function, 2);
   gst.in = nir_variable_create(gs, nir_var_shader_temp, gs_in->type, "in");
   gst.cur = uvec4_array(gs, nir_var_shader_temp, info->n_out, "cur");
   gst.p1 = uvec4_array(gs, nir_var_shader_temp, info->n_out, "p1");
   gst.p2 = uvec4_array(gs, nir_var_shader_temp, info->n_out, "p2");
   gst.cnt =
      nir_variable_create(gs, nir_var_shader_temp, glsl_uint_type(), "cnt");
   gst.emitted =
      nir_variable_create(gs, nir_var_shader_temp, glsl_uint_type(), "emitted");
   gst.slot =
      nir_variable_create(gs, nir_var_shader_temp, glsl_uint_type(), "slot");
   {
      nir_builder gb = nir_builder_at(nir_before_impl(gimpl));

      nir_store_var(&gb, gst.cnt, nir_imm_int(&gb, 0), 1);
      nir_store_var(&gb, gst.emitted, nir_imm_int(&gb, 0), 1);
      nir_store_var(&gb, gst.slot, nir_imm_int(&gb, 0), 1);
   }
   NIR_PASS(_, gs, nir_shader_intrinsics_pass, lower_gs_io, nir_metadata_none,
            &gst);
   /* the slots it didn't fill and the spare: their positions outside the
    * clip volume (every instance the same trips; the filled ones store into
    * the spare instead) */
   if (pos >= 0 && info->slots) {
      nir_builder gb = nir_builder_at(nir_after_impl(gimpl));
      nir_variable *j = nir_local_variable_create(gimpl, glsl_uint_type(), "j");

      nir_store_var(&gb, j, nir_imm_int(&gb, 0), 1);
      nir_push_loop(&gb);
      {
         nir_def *jv = nir_load_var(&gb, j);

         nir_break_if(&gb, nir_uge_imm(&gb, jv, info->slots));
         nir_def *filled = nir_ult(&gb, jv, nir_load_var(&gb, gst.slot));
         nir_def *at = nir_bcsel(&gb, filled, nir_imm_int(&gb, spare), jv);
         nir_def *a =
            nir_iadd(&gb, nir_load_param(&gb, 0),
                     nir_iadd_imm(&gb, nir_imul_imm(&gb, at, info->stride * 16),
                                  pos * 16));
         nir_store_global(
            &gb,
            nir_imm_vec4(&gb, sgx_gs_nowhere[0], sgx_gs_nowhere[1],
                         sgx_gs_nowhere[2], sgx_gs_nowhere[3]),
            a, .write_mask = 0xf, .align_mul = 16);
         nir_store_var(&gb, j, nir_iadd_imm(&gb, jv, 1), 1);
      }
      nir_pop_loop(&gb, NULL);
   }
   /* the vertices of the primitives it emitted: x of the spare's first
    * position (w still behind the eye), read only by a query */
   info->count_vec4 = spare * info->stride + (pos >= 0 ? pos : 0);
   if (info->slots) {
      nir_builder gb = nir_builder_at(nir_after_impl(gimpl));
      nir_def *z = nir_imm_float(&gb, 0.0f);
      nir_def *n = nir_u2f32(&gb, nir_load_var(&gb, gst.slot));

      nir_store_global(
         &gb, nir_vec4(&gb, n, z, z, nir_imm_float(&gb, -1.0f)),
         nir_iadd_imm(&gb, nir_load_param(&gb, 0), info->count_vec4 * 16),
         .write_mask = 0xf, .align_mul = 16);
   }

   /* the pass: its invocation is primitive p of the piece */
   struct hash_table *vmap = _mesa_pointer_hash_table_create(NULL);
   struct hash_table *gmap = _mesa_pointer_hash_table_create(NULL);
   _mesa_hash_table_insert(vmap, vst.out, vs_out);
   _mesa_hash_table_insert(gmap, gst.in, gs_in);
   move_samplers(s, gs, gmap, key->tex_base);

   nir_def *p = nir_load_vertex_id(&b);
   /* (in the key's units, as the shaders' own uniforms) */
   nir_def *k =
      nir_load_uniform(&b, 3, 32, nir_imm_int(&b, 0), .base = key->k,
                       .range = 1, .dest_type = nir_type_int32);
   nir_def *in_base = nir_channel(&b, k, 0);
   unsigned rec = (key->record_vec4s + key->vertex_id) * 16;

   for (unsigned c = 0; c < verts; c++) {
      nir_def *at =
         nir_iadd(&b, in_base,
                  nir_imul_imm(
                     &b, nir_iadd_imm(&b, nir_imul_imm(&b, p, verts), c), rec));
      nir_inline_function_impl(&b, vimpl, &at, vmap);
      /* (the copy's defs keep the vertex shader's numbers) */
      nir_index_ssa_defs(b.impl);
      for (unsigned j = 0; j < n_vs; j++)
         nir_store_deref(
            &b,
            nir_build_deref_array_imm(&b, nir_build_deref_var(&b, gs_in),
                                      c * MAX2(n_vs, 1) + j),
            nir_load_deref(&b, nir_build_deref_array_imm(
                                  &b, nir_build_deref_var(&b, vs_out), j)),
            0xf);
   }
   nir_def *out_base =
      nir_iadd(&b, nir_channel(&b, k, 1),
               nir_imul_imm(&b, p, info->slots * info->stride * 16));
   nir_def *prim = nir_iadd(&b, p, nir_channel(&b, k, 2));
   nir_def *params[2] = {out_base, prim};
   nir_inline_function_impl(&b, gimpl, params, gmap);
   nir_index_ssa_defs(b.impl);
   _mesa_hash_table_destroy(vmap, NULL);
   _mesa_hash_table_destroy(gmap, NULL);
   ralloc_free(vs);
   ralloc_free(gs);

   /* its own vertex: a point outside the clip volume */
   nir_variable *opos = nir_variable_create(s, nir_var_shader_out,
                                            glsl_vec4_type(), "gl_Position");
   opos->data.location = VARYING_SLOT_POS;
   nir_variable *psz = nir_variable_create(s, nir_var_shader_out,
                                           glsl_float_type(), "gl_PointSize");
   psz->data.location = VARYING_SLOT_PSIZ;
   nir_store_var(&b, opos,
                 nir_imm_vec4(&b, sgx_gs_nowhere[0], sgx_gs_nowhere[1],
                              sgx_gs_nowhere[2], sgx_gs_nowhere[3]),
                 0xf);
   nir_store_var(&b, psz, nir_imm_float(&b, 1.0f), 1);

   /* (the array indices folded first, so constant ones go to SSA) */
   NIR_PASS(_, s, nir_lower_global_vars_to_local);
   bool progress;
   do {
      progress = false;
      NIR_PASS(progress, s, nir_opt_copy_prop);
      NIR_PASS(progress, s, nir_opt_constant_folding);
      NIR_PASS(progress, s, nir_lower_vars_to_ssa);
      NIR_PASS(progress, s, nir_opt_dce);
      NIR_PASS(progress, s, flatten_stores);
   } while (progress);
   /* the two shaders' inputs and outputs the inlining brought in, read and
    * written through memory now: only its own position and point size are
    * left (the driver numbered the others as attributes and varyings) */
   NIR_PASS(_, s, nir_remove_dead_variables,
            nir_var_shader_in | nir_var_shader_out, NULL);
   nir_shader_gather_info(s, nir_shader_get_entrypoint(s));
   /* (its blocks: no variables came along) */
   s->info.num_ubos =
      MAX2(vs_src->info.num_ubos, key->ubo_base + gs_src->info.num_ubos);
   /* (the driver keys its variants and readies its units by these) */
   add_units(s, vs_src, 0);
   add_units(s, gs_src, key->tex_base);
   return s;
}

nir_shader *
sgx_nir_gs_copy(const nir_shader *gs_src, const struct sgx_gs_pass_info *info,
                const struct sgx_gs_copy_opts *opts)
{
   nir_builder b = nir_builder_init_simple_shader(
      MESA_SHADER_VERTEX, gs_src->options, "sgx_gs_copy");
   nir_shader *s = b.shader;
   nir_def *a[SGX_GS_MAX_OUT];

   if (opts->load) {
      nir_def *k =
         nir_load_uniform(&b, 4, 32, nir_imm_int(&b, 0), .base = opts->k,
                          .range = 1, .dest_type = nir_type_int32);
      nir_def *at =
         nir_iadd(&b, nir_channel(&b, k, 1),
                  nir_imul_imm(&b, nir_load_vertex_id(&b), info->stride * 16));

      for (unsigned j = 0; j < info->n_out; j++)
         a[j] = nir_load_global(&b, 4, 32, nir_iadd_imm(&b, at, j * 16),
                                .align_mul = 16);
   }
   for (unsigned j = 0; !opts->load && j < info->n_out; j++) {
      nir_variable *in =
         nir_variable_create(s, nir_var_shader_in, glsl_uvec4_type(), "slot");
      in->data.location = VERT_ATTRIB_GENERIC0 + j;
      in->data.driver_location = j;
      a[j] = nir_load_var(&b, in);
   }
   for (unsigned k = 0; opts->raw && k < info->n_raw; k++) {
      nir_variable *in =
         nir_variable_create(s, nir_var_shader_in, glsl_uvec4_type(), "raw");
      in->data.location = VERT_ATTRIB_GENERIC0 + info->n_out + k;
      in->data.driver_location = info->n_out + k;
      a[info->raw_of[k]] = nir_load_var(&b, in);
   }
   /* a layered framebuffer's layer at a time: a primitive of another layer
    * goes nowhere (its layer is the provoking vertex's in every corner) */
   int lj = find_loc(info->loc, info->n_out, VARYING_SLOT_LAYER);

   if (opts->layer_k >= 0 && lj >= 0 && info->pos != 0xff) {
      nir_def *k =
         nir_load_uniform(&b, 4, 32, nir_imm_int(&b, 0), .base = opts->layer_k,
                          .range = 1, .dest_type = nir_type_int32);
      nir_def *nowhere = nir_imm_vec4(&b, sgx_gs_nowhere[0], sgx_gs_nowhere[1],
                                      sgx_gs_nowhere[2], sgx_gs_nowhere[3]);

      a[info->pos] = nir_bcsel(
         &b, nir_ieq(&b, nir_channel(&b, a[lj], 0), nir_channel(&b, k, 3)),
         a[info->pos], nowhere);
   }
   nir_foreach_shader_out_variable (src, gs_src) {
      nir_variable *var = nir_variable_clone(src, s);
      int j0 = find_loc(info->loc, info->n_out, var->data.location);

      var->data.stream = 0;
      nir_shader_add_variable(s, var);
      if (j0 < 0)
         continue;
      if (var->data.compact) {
         for (unsigned i = 0; i < glsl_get_length(var->type); i++)
            nir_store_deref(
               &b,
               nir_build_deref_array_imm(&b, nir_build_deref_var(&b, var), i),
               nir_channel(&b, a[j0 + i / 4], i % 4), 1);
         continue;
      }
      const struct glsl_type *t = var->type;
      unsigned n = vec4_slots(t, false);

      if (glsl_type_is_struct_or_ifc(glsl_without_array(t)))
         continue; /* (structs: not drawn) */

      if (n == 1) {
         unsigned nc = glsl_get_vector_elements(t);
         nir_store_var(&b, var, nir_trim_vector(&b, a[j0], nc),
                       BITFIELD_MASK(nc));
         continue;
      }
      /* an array or a matrix: an element (a column) a vec4 */
      const struct glsl_type *e = glsl_type_is_matrix(t)
                                     ? glsl_get_column_type(t)
                                     : glsl_get_array_element(t);
      unsigned nc = glsl_get_vector_elements(e);

      if (vec4_slots(e, false) != 1)
         continue; /* (arrays of matrices: not drawn) */
      for (unsigned i = 0; i < n; i++)
         nir_store_deref(
            &b, nir_build_deref_array_imm(&b, nir_build_deref_var(&b, var), i),
            nir_trim_vector(&b, a[j0 + i], nc), BITFIELD_MASK(nc));
   }
   nir_shader_gather_info(s, nir_shader_get_entrypoint(s));
   return s;
}
