/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 *
 * Control flow for a core that branches a group at a time.
 *
 * A predicated branch is decided once for a 2 x 2 of pixels, by its even x, even y one, and for the four
 * vertices of a task by the first (docs/ISA.md "A divergent branch"); the others follow whatever their own
 * condition says. So an if whose condition differs in a group can't stay one: both its sides run in every
 * instance, its results are selected, and a load or a store of the side an instance isn't on goes to the
 * device's sink, memory that nobody reads for what it holds.
 *
 * A loop that instances leave at different trips stays (the compiler runs a bounded one without memory
 * writes to its bound, sgx_nir.c quad_loops). A dispatch has a way out: an invocation a 2 x 2 of its own
 * (sgxv_compute.c, SGXV_QUAD_K), so that nobody in a group disagrees.
 */

#include "nir_builder.h"
#include "nir_control_flow.h"
#include "nir_deref.h"
#include "sgxv_private.h"

/* the source a global access has its address in, or -1: another instruction */
static int
address_src(const nir_intrinsic_instr *in)
{
   switch (in->intrinsic) {
   case nir_intrinsic_load_global:
   case nir_intrinsic_load_global_constant:
   case nir_intrinsic_load_global_constant_offset:
      return 0;
   case nir_intrinsic_store_global:
      return 1;
   default:
      return -1;
   }
}

/* in's address, the sink's where cond is not on */
static void
gate_address(nir_builder *b, nir_intrinsic_instr *in, unsigned s, nir_def *cond, bool on, uint32_t sink)
{
   nir_def *at = in->src[s].ssa, *away = nir_imm_int(b, (int)sink);

   nir_src_rewrite(&in->src[s], on ? nir_bcsel(b, cond, at, away) : nir_bcsel(b, cond, away, at));
}

static bool
flattens(nir_block *block)
{
   nir_foreach_instr (instr, block) {
      switch (instr->type) {
      case nir_instr_type_alu:
      case nir_instr_type_deref:
      case nir_instr_type_load_const:
      case nir_instr_type_undef:
      case nir_instr_type_tex:
         break;
      case nir_instr_type_intrinsic: {
         const nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);

         switch (in->intrinsic) {
         case nir_intrinsic_terminate:
         case nir_intrinsic_terminate_if:
         case nir_intrinsic_demote:
         case nir_intrinsic_demote_if:
         case nir_intrinsic_store_deref:
         /* (a locked atomic's lock and release: the task's, whatever side its instances are on) */
         case nir_intrinsic_begin_invocation_interlock:
         case nir_intrinsic_end_invocation_interlock:
            break;
         default:
            if (address_src(in) < 0 &&
                !(nir_intrinsic_infos[in->intrinsic].flags & NIR_INTRINSIC_CAN_ELIMINATE))
               return false;
         }
         break;
      }
      default:
         return false;
      }
   }
   return true;
}

/* in, moved out of the side of an if taken where cond is on */
static void
gate(nir_builder *b, nir_intrinsic_instr *in, nir_def *cond, bool on, uint32_t sink)
{
   const int s = address_src(in);

   b->cursor = nir_before_instr(&in->instr);
   if (s >= 0) {
      gate_address(b, in, (unsigned)s, cond, on, sink);
      return;
   }
   switch (in->intrinsic) {
   case nir_intrinsic_terminate:
   case nir_intrinsic_terminate_if:
   case nir_intrinsic_demote:
   case nir_intrinsic_demote_if: {
      const bool demote = in->intrinsic == nir_intrinsic_demote || in->intrinsic == nir_intrinsic_demote_if;
      nir_def *c = on ? cond : nir_inot(b, cond);

      if (in->intrinsic == nir_intrinsic_terminate_if || in->intrinsic == nir_intrinsic_demote_if)
         c = nir_iand(b, c, in->src[0].ssa);
      if (demote)
         nir_demote_if(b, c);
      else
         nir_terminate_if(b, c);
      nir_instr_remove(&in->instr);
      break;
   }
   case nir_intrinsic_store_deref: {
      nir_def *was = nir_load_deref(b, nir_src_as_deref(in->src[0])), *v = in->src[1].ssa;

      nir_src_rewrite(&in->src[1], on ? nir_bcsel(b, cond, v, was) : nir_bcsel(b, cond, was, v));
      break;
   }
   default:
      break;
   }
}

/* an if of one block a side, its instructions before it and selects in place of its phis */
static bool
flatten_if(nir_builder *b, nir_if *nif, uint32_t sink)
{
   nir_block *side[2] = {nir_if_first_then_block(nif), nir_if_first_else_block(nif)};
   nir_block *before = nir_cf_node_as_block(nir_cf_node_prev(&nif->cf_node));
   nir_block *after = nir_cf_node_as_block(nir_cf_node_next(&nif->cf_node));
   nir_def *cond = nif->condition.ssa;

   if (nir_if_last_then_block(nif) != side[0] || nir_if_last_else_block(nif) != side[1] ||
       !flattens(side[0]) || !flattens(side[1]))
      return false;
   nir_foreach_phi_safe (phi, after) {
      nir_def *v[2];

      for (unsigned k = 0; k < 2; k++)
         v[k] = nir_phi_get_src_from_block(phi, side[k])->src.ssa;
      b->cursor = nir_after_phis(after);
      nir_def_rewrite_uses(&phi->def, nir_bcsel(b, cond, v[0], v[1]));
      nir_instr_remove(&phi->instr);
   }
   for (unsigned k = 0; k < 2; k++) {
      nir_foreach_instr_safe (instr, side[k]) {
         exec_node_remove(&instr->node);
         instr->block = before;
         exec_list_push_tail(&before->instr_list, &instr->node);
         if (instr->type == nir_instr_type_intrinsic)
            gate(b, nir_instr_as_intrinsic(instr), cond, !k, sink);
      }
   }
   nir_cf_node_remove(&nif->cf_node);
   return true;
}

/* the ifs of a list, the innermost first; all: those on a condition the group shares too. True when one
 * went: the list isn't what it was */
static bool
flatten_list(nir_builder *b, struct exec_list *list, bool all, uint32_t sink)
{
   foreach_list_typed (nir_cf_node, node, node, list) {
      if (node->type == nir_cf_node_loop) {
         if (flatten_list(b, &nir_cf_node_as_loop(node)->body, all, sink))
            return true;
      } else if (node->type == nir_cf_node_if) {
         nir_if *nif = nir_cf_node_as_if(node);
         const bool flat = all || nir_src_is_divergent(&nif->condition);

         if (flatten_list(b, &nif->then_list, flat, sink) || flatten_list(b, &nif->else_list, flat, sink) ||
             (flat && flatten_if(b, nif, sink)))
            return true;
      }
   }
   return false;
}

/* whether instances of a group may part in the list */
static bool
parts(struct exec_list *list)
{
   foreach_list_typed (nir_cf_node, node, node, list) {
      if (node->type == nir_cf_node_loop) {
         nir_loop *loop = nir_cf_node_as_loop(node);

         if (nir_loop_is_divergent(loop) || parts(&loop->body))
            return true;
      } else if (node->type == nir_cf_node_if) {
         nir_if *nif = nir_cf_node_as_if(node);

         if (nir_src_is_divergent(&nif->condition) || parts(&nif->then_list) || parts(&nif->else_list))
            return true;
      }
   }
   return false;
}

bool
sgxv_flatten(nir_shader *nir, uint32_t sink)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_builder b = nir_builder_create(impl);
   bool any = false;

   NIR_PASS(_, nir, nir_lower_vars_to_ssa);
   NIR_PASS(_, nir, nir_opt_dce);
   NIR_PASS(_, nir, nir_opt_dead_cf);
   nir_divergence_analysis(nir);
   while (flatten_list(&b, &impl->body, false, sink))
      any = true;
   if (any) {
      nir_progress(true, impl, nir_metadata_none);
      NIR_PASS(_, nir, nir_opt_dce);
      nir_divergence_analysis(nir);
   }
   return !parts(&impl->body);
}

/* a store of an instance that is not the group's one with cond goes nowhere */
static bool
gate_store(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   const struct { nir_def *cond; uint32_t sink; } *g = data;

   if (in->intrinsic != nir_intrinsic_store_global)
      return false;
   b->cursor = nir_before_instr(&in->instr);
   gate_address(b, in, 1, g->cond, true, g->sink);
   return true;
}

void
sgxv_gate_stores(nir_shader *nir, nir_def *cond, uint32_t sink)
{
   struct { nir_def *cond; uint32_t sink; } g = {cond, sink};

   NIR_PASS(_, nir, nir_shader_intrinsics_pass, gate_store, nir_metadata_control_flow, &g);
}

/* a memory write or atomic taken out (an atomic's result an undefined value) */
static bool
drop_store(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   switch (in->intrinsic) {
   case nir_intrinsic_store_global:
   case nir_intrinsic_store_ssbo:
   case nir_intrinsic_image_store:
   case nir_intrinsic_image_deref_store:
   case nir_intrinsic_bindless_image_store:
      break;
   case nir_intrinsic_global_atomic:
   case nir_intrinsic_global_atomic_swap:
   case nir_intrinsic_ssbo_atomic:
   case nir_intrinsic_ssbo_atomic_swap:
   case nir_intrinsic_image_atomic:
   case nir_intrinsic_image_atomic_swap:
   case nir_intrinsic_image_deref_atomic:
   case nir_intrinsic_image_deref_atomic_swap:
      b->cursor = nir_before_instr(&in->instr);
      nir_def_replace(&in->def, nir_undef(b, in->def.num_components, in->def.bit_size));
      return true;
   default:
      return false;
   }
   nir_instr_remove(&in->instr);
   return true;
}

bool
sgxv_drop_stores(nir_shader *nir)
{
   return nir_shader_intrinsics_pass(nir, drop_store, nir_metadata_control_flow, NULL);
}

/* a write of gl_FragDepth taken out */
static bool
drop_depth(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   if (in->intrinsic == nir_intrinsic_store_output) {
      if (nir_intrinsic_io_semantics(in).location != FRAG_RESULT_DEPTH)
         return false;
   } else if (in->intrinsic == nir_intrinsic_store_deref) {
      nir_variable *v = nir_intrinsic_get_var(in, 0);

      if (!v || v->data.mode != nir_var_shader_out || v->data.location != FRAG_RESULT_DEPTH)
         return false;
   } else {
      return false;
   }
   nir_instr_remove(&in->instr);
   return true;
}

bool
sgxv_drop_depth_output(nir_shader *nir)
{
   bool any = nir_shader_intrinsics_pass(nir, drop_depth, nir_metadata_control_flow, NULL);

   if (any) {
      /* (its derefs, then the variable, unused now) */
      NIR_PASS(_, nir, nir_opt_dce);
      NIR_PASS(_, nir, nir_remove_dead_variables, nir_var_shader_out, NULL);
   }
   return any;
}
