/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * USSE2 (SGX544) pixel programs: uniform-only expressions out of the program.
 *
 * A pixel program whose uniforms are the draw's immediates (uniform_immediates) computes an
 * expression of uniforms and constants alone for every pixel, the same value each time
 * (glmark2's jellyfish: uCurrentTime / 20.0 and / 40.0 in its caustics coordinate). The
 * reference compiler moves such work to a per-draw secondary program. Here the value becomes one
 * of the sa values the draw's secondary writes (sec_sa): the driver works it out once a draw from
 * the uniform values (sgx_hoist_eval, the NIR op's own constant evaluation) and the program
 * reads it from sa. A plain uniform an expression of the pixel's reads takes is moved the same
 * way, so that the pair classes read it from bank 3 instead of a limm.
 *
 * The NIR is rewritten before the backend sees it: a hoisted value is a load_uniform of the
 * component SGX_HOIST_K_BASE + j (sa value j), which the backend reads as sa; the expression it
 * replaces is left to dead-code removal.
 */

#include "nir.h"
#include "nir_builder.h"
#include "nir_constant_expressions.h"

#include "sgx_priv.h"

/* a uniform load's offset at or past this is a float's bits (nir_lower_int_to_float) */
#define HOIST_UNIFORM_FLOAT_OFFSET_MIN 0x10000u
/* how deep a hoisted expression's tree may go */
#define HOIST_DEPTH_MAX 32u
/* the per-def classification */
#define HOIST_DEF_U_FLAG    BITFIELD_BIT(0) /* of uniforms and constants alone */
#define HOIST_DEF_UNI_FLAG  BITFIELD_BIT(1) /* ... reads a uniform */
#define HOIST_DEF_MATH_FLAG BITFIELD_BIT(2) /* ... computes something (not a move or a vector) */
#define HOIST_DEF_LOAD_FLAG BITFIELD_BIT(3) /* ... is a uniform load */
/* a component's node not built yet (memo) */
#define HOIST_MEMO_NONE (-1)
/* a value's first sa register is even */
#define HOIST_REG_ALIGN 2u

struct hoist {
   struct sgx_ctx *c;
   nir_function_impl *impl;
   uint8_t *cls;  /* per def: HOIST_DEF_*_FLAG */
   int16_t *memo; /* per def component: the node computing it */
   unsigned n_defs; /* the defs there were before any load was added (memo and cls cover them) */
   unsigned n_nodes;
   struct sgx_hoist_node nodes[SGX_HOIST_NODES_MAX];
};

/* the uniform component a 32-bit load_uniform with a constant offset reads first, or -1 */
static int
hoist_uniform_k(const nir_intrinsic_instr *in)
{
   if (in->intrinsic != nir_intrinsic_load_uniform || in->def.bit_size != 32 ||
       !nir_src_is_const(in->src[0]))
      return -1;
   /* an int or bool uniform: the program reads it as a float (nir_lower_int_to_float), the
    * draw's immediates are converted for it (int_uniform_words), but sgx_hoist_eval takes the
    * constant buffer's words as they are: an int's bits as a float (a loop bound of 4 read as
    * 5.6e-45) */
   if (nir_alu_type_get_base_type(nir_intrinsic_dest_type(in)) != nir_type_float)
      return -1;
   uint32_t off = nir_src_as_uint(in->src[0]);

   if (off >= HOIST_UNIFORM_FLOAT_OFFSET_MIN)
      off = (uint32_t)uif(off);
   unsigned k = nir_intrinsic_base(in) + off;

   if (k + in->def.num_components > SGX_MAX_CONST_K)
      return -1;
   return (int)k;
}

/* an op a node may be: one per component, of floats (the value the hardware computes is the
 * float the evaluation gives, within its precision), or a move or a vector */
static bool
hoist_op_ok(const nir_alu_instr *alu)
{
   const nir_op_info *info = &nir_op_infos[alu->op];

   if (alu->def.bit_size != 32 || alu->def.num_components > NIR_MAX_VEC_COMPONENTS)
      return false;
   if (alu->op == nir_op_mov || nir_op_is_vec(alu->op))
      return true;
   if (info->output_size || nir_alu_type_get_base_type(info->output_type) != nir_type_float)
      return false;
   for (unsigned i = 0; i < info->num_inputs; i++)
      if (info->input_sizes[i] ||
          nir_alu_type_get_base_type(info->input_types[i]) != nir_type_float ||
          alu->src[i].src.ssa->bit_size != 32)
         return false;
   return info->num_inputs <= SGX_HOIST_SRCS_MAX;
}

static void
hoist_classify(struct hoist *h)
{
   nir_foreach_block (blk, h->impl) {
      nir_foreach_instr (instr, blk) {
         switch (instr->type) {
         case nir_instr_type_load_const: {
            nir_load_const_instr *lc = nir_instr_as_load_const(instr);

            if (lc->def.bit_size == 32)
               h->cls[lc->def.index] = HOIST_DEF_U_FLAG;
            break;
         }
         case nir_instr_type_intrinsic: {
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);

            if (hoist_uniform_k(in) >= 0)
               h->cls[in->def.index] = HOIST_DEF_U_FLAG | HOIST_DEF_UNI_FLAG | HOIST_DEF_LOAD_FLAG;
            break;
         }
         case nir_instr_type_alu: {
            nir_alu_instr *alu = nir_instr_as_alu(instr);
            uint8_t f = HOIST_DEF_U_FLAG;

            if (!hoist_op_ok(alu))
               break;
            for (unsigned i = 0; i < nir_op_infos[alu->op].num_inputs; i++) {
               uint8_t s = h->cls[alu->src[i].src.ssa->index];

               if (!(s & HOIST_DEF_U_FLAG)) {
                  f = 0;
                  break;
               }
               f |= s & (HOIST_DEF_UNI_FLAG | HOIST_DEF_MATH_FLAG);
            }
            if (f && alu->op != nir_op_mov && !nir_op_is_vec(alu->op))
               f |= HOIST_DEF_MATH_FLAG;
            h->cls[alu->def.index] = f;
            break;
         }
         default:
            break;
         }
      }
   }
}

/* a use the hoisted value can take: an ALU instruction that is not itself of uniforms alone */
static bool
hoist_use_takes(const struct hoist *h, const nir_src *src)
{
   if (nir_src_is_if(src))
      return false;
   nir_instr *u = nir_src_use_instr(src);

   return u->type == nir_instr_type_alu &&
          !(h->cls[nir_instr_as_alu(u)->def.index] & HOIST_DEF_U_FLAG);
}

/* the memo marks of the nodes from n0 on dropped (their nodes are). Over the defs there were
 * at the start only: a load hoist_value adds takes a new index past the memo array */
static void
hoist_forget(struct hoist *h, unsigned n0)
{
   for (unsigned k = 0; k < (h->n_defs + 1) * NIR_MAX_VEC_COMPONENTS; k++)
      if (h->memo[k] >= (int16_t)n0)
         h->memo[k] = HOIST_MEMO_NONE;
}

/* the node (or constant or uniform) that computes component comp of def */
static bool
hoist_build(struct hoist *h, nir_def *def, unsigned comp, unsigned depth, struct sgx_hoist_src *out)
{
   if (depth > HOIST_DEPTH_MAX)
      return false;
   nir_instr *p = nir_def_instr(def);

   if (p->type == nir_instr_type_load_const) {
      *out = (struct sgx_hoist_src){.kind = SGX_HOIST_SRC_CONST,
                                    .bits = nir_instr_as_load_const(p)->value[comp].u32};
      return true;
   }
   if (p->type == nir_instr_type_intrinsic) {
      int k = hoist_uniform_k(nir_instr_as_intrinsic(p));

      if (k < 0)
         return false;
      *out = (struct sgx_hoist_src){.kind = SGX_HOIST_SRC_UNIFORM, .index = (uint16_t)(k + comp)};
      return true;
   }
   if (p->type != nir_instr_type_alu)
      return false;
   nir_alu_instr *alu = nir_instr_as_alu(p);

   if (alu->op == nir_op_mov)
      return hoist_build(h, alu->src[0].src.ssa, alu->src[0].swizzle[comp], depth + 1, out);
   if (nir_op_is_vec(alu->op))
      return hoist_build(h, alu->src[comp].src.ssa, alu->src[comp].swizzle[0], depth + 1, out);
   if (def->index >= h->n_defs)
      return false; /* (a def added after the memo array was made) */
   int16_t *m = &h->memo[def->index * NIR_MAX_VEC_COMPONENTS + comp];

   if (*m != HOIST_MEMO_NONE) {
      *out = (struct sgx_hoist_src){.kind = SGX_HOIST_SRC_NODE, .index = (uint16_t)*m};
      return true;
   }
   struct sgx_hoist_node n = {.op = (uint16_t)alu->op,
                              .n_src = (uint8_t)nir_op_infos[alu->op].num_inputs};

   for (unsigned i = 0; i < n.n_src; i++)
      if (!hoist_build(h, alu->src[i].src.ssa, alu->src[i].swizzle[comp], depth + 1, &n.src[i]))
         return false;
   if (h->n_nodes == SGX_HOIST_NODES_MAX)
      return false;
   *m = (int16_t)h->n_nodes;
   h->nodes[h->n_nodes++] = n;
   *out = (struct sgx_hoist_src){.kind = SGX_HOIST_SRC_NODE, .index = (uint16_t)*m};
   return true;
}

/* the node of a whole value: a constant or a uniform read as it is gets a move of its own */
static bool
hoist_value_node(struct hoist *h, nir_def *def, unsigned comp, int16_t *node)
{
   unsigned n0 = h->n_nodes;
   struct sgx_hoist_src src;

   if (!hoist_build(h, def, comp, 0, &src)) {
      /* (the nodes it made are dropped, and their memo marks) */
      hoist_forget(h, n0);
      h->n_nodes = n0;
      return false;
   }
   if (src.kind == SGX_HOIST_SRC_NODE) {
      *node = (int16_t)src.index;
      return true;
   }
   if (h->n_nodes == SGX_HOIST_NODES_MAX)
      return false;
   h->nodes[h->n_nodes] = (struct sgx_hoist_node){.op = nir_op_mov, .n_src = 1, .src = {src}};
   *node = (int16_t)h->n_nodes++;
   return true;
}

/*
 * One value hoisted: each component an ALU use reads gets an sa value (packed, in the order of
 * the components), the uses read a load of them with their swizzles mapped. The number of sa
 * values it took (0: none, the value stays as it was).
 */
static unsigned
hoist_value(struct hoist *h, nir_def *def, unsigned first, unsigned room, unsigned *reg)
{
   struct sgx_ctx *c = h->c;
   nir_component_mask_t read = 0;
   uint8_t packed[NIR_MAX_VEC_COMPONENTS];
   unsigned n = 0;

   nir_foreach_use_including_if (src, def)
      if (hoist_use_takes(h, src))
         read |= nir_src_components_read(src);
   if (!read)
      return 0;
   for (unsigned ch = 0; ch < def->num_components; ch++)
      if (read & BITFIELD_BIT(ch))
         packed[ch] = (uint8_t)n++;
   if (n > room)
      return 0;
   unsigned n0 = h->n_nodes;
   int16_t nodes[NIR_MAX_VEC_COMPONENTS];

   for (unsigned ch = 0; ch < def->num_components; ch++) {
      if (!(read & BITFIELD_BIT(ch)))
         continue;
      if (!hoist_value_node(h, def, ch, &nodes[packed[ch]])) {
         hoist_forget(h, n0);
         h->n_nodes = n0;
         return 0;
      }
   }
   /* (from an even register: a pair's lane x reads the value as a broadcast, a run reads the
    * components as pairs) */
   *reg = ALIGN_POT(*reg, HOIST_REG_ALIGN);
   for (unsigned j = 0; j < n; j++) {
      c->hoist_node[first + j] = nodes[j];
      c->hoist_reg[first + j] = (uint8_t)(*reg)++;
   }

   nir_builder b = nir_builder_at(nir_after_instr(nir_def_instr(def)));
   /* (after the uniform loads' block start: a load of a constant offset reads nothing before it) */
   nir_def *l = nir_load_uniform(&b, n, 32, nir_imm_int(&b, 0), .base = SGX_HOIST_K_BASE + first,
                                 .range = n, .dest_type = nir_type_float32);

   nir_foreach_use_including_if_safe (src, def) {
      if (!hoist_use_takes(h, src))
         continue;
      nir_alu_src *as = container_of(src, nir_alu_src, src);

      for (unsigned ch = 0; ch < NIR_MAX_VEC_COMPONENTS; ch++)
         if (as->swizzle[ch] < def->num_components && (read & BITFIELD_BIT(as->swizzle[ch])))
            as->swizzle[ch] = packed[as->swizzle[ch]];
         else
            as->swizzle[ch] = 0;
      nir_src_rewrite(src, l);
   }
   return n;
}

unsigned
sgx2_hoist_uniforms(struct sgx_ctx *c, unsigned base, unsigned budget, unsigned *next_reg)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(c->nir);
   struct hoist *h = rzalloc(c, struct hoist);
   unsigned n = 0, reg = base;

   *next_reg = base;
   budget = MIN2(budget, SGX_SEC_SA_MAX);
   nir_index_ssa_defs(impl);
   const unsigned n_defs = impl->ssa_alloc;
   h->c = c;
   h->impl = impl;
   h->n_defs = n_defs;
   h->cls = rzalloc_array(h, uint8_t, impl->ssa_alloc + 1);
   h->memo = ralloc_array(h, int16_t, (impl->ssa_alloc + 1) * NIR_MAX_VEC_COMPONENTS);
   for (unsigned k = 0; k < (impl->ssa_alloc + 1) * NIR_MAX_VEC_COMPONENTS; k++)
      h->memo[k] = HOIST_MEMO_NONE;
   hoist_classify(h);

   /* the values that compute something first (each saves its words), then plain uniforms */
   for (unsigned pass = 0; pass < 2 && n < budget; pass++) {
      nir_foreach_block (blk, impl) {
         nir_foreach_instr_safe (instr, blk) {
            nir_def *def = nir_instr_def(instr);

            if (!def || def->index >= n_defs || n >= budget)
               continue;
            uint8_t f = h->cls[def->index];

            if (!(f & HOIST_DEF_U_FLAG) || !(f & HOIST_DEF_UNI_FLAG))
               continue;
            if (pass == 0 ? !(f & HOIST_DEF_MATH_FLAG) : !(f & HOIST_DEF_LOAD_FLAG))
               continue;
            n += hoist_value(h, def, n, budget - n, &reg);
         }
      }
   }
   memcpy(c->hoist, h->nodes, h->n_nodes * sizeof(h->nodes[0]));
   c->n_hoist = h->n_nodes;
   ralloc_free(h);
   if (!n)
      return 0;
   *next_reg = reg;
   /* the expressions the loads replaced, gone */
   nir_progress(true, impl, nir_metadata_control_flow);
   nir_opt_dce(c->nir);
   nir_index_ssa_defs(impl);

   /* their values for the compile's uniforms (zeros in a trial compile) */
   uint32_t vals[SGX_HOIST_NODES_MAX];
   const struct sgx_compile_options *o = c->opts;

   sgx_hoist_eval(c->hoist, c->n_hoist, o->uniform_values,
                  o->uniform_values ? o->uniform_dwords : 0, vals);
   for (unsigned j = 0; j < n; j++)
      c->hoist_val[j] = vals[c->hoist_node[j]];
   return n;
}

bool
sgx_hoist_eval(const struct sgx_hoist_node *nodes, unsigned n, const uint32_t *cb, unsigned n_cb,
               uint32_t *vals)
{
   bool ok = true;

   for (unsigned k = 0; k < n; k++) {
      const struct sgx_hoist_node *nd = &nodes[k];
      nir_const_value srcv[SGX_HOIST_SRCS_MAX] = {{0}}, dst = {0};
      nir_const_value *srcp[SGX_HOIST_SRCS_MAX];

      vals[k] = 0;
      if (nd->op >= nir_num_opcodes || nd->n_src != nir_op_infos[nd->op].num_inputs ||
          nd->n_src > SGX_HOIST_SRCS_MAX) {
         ok = false;
         continue;
      }
      for (unsigned i = 0; i < nd->n_src; i++) {
         const struct sgx_hoist_src *s = &nd->src[i];

         srcv[i].u32 = s->kind == SGX_HOIST_SRC_CONST                    ? s->bits
                       : s->kind == SGX_HOIST_SRC_UNIFORM                 ? (cb && s->index < n_cb ? cb[s->index] : 0)
                       : s->kind == SGX_HOIST_SRC_NODE && s->index < k   ? vals[s->index]
                                                                          : 0;
         ok &= s->kind != SGX_HOIST_SRC_NODE || s->index < k;
         srcp[i] = &srcv[i];
      }
      nir_eval_const_opcode((nir_op)nd->op, &dst, NULL, 1, 32, srcp, 0);
      vals[k] = dst.u32;
   }
   return ok;
}
