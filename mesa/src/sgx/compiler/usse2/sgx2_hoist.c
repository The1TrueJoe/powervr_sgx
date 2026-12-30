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

/* the component a uniform load the hoist may take reads first, or -1: a float's (hoist_uniform_k), or with
 * hoist_int_uniforms an integer's word read as it is */
static int
hoist_load_k(const struct hoist *h, const nir_intrinsic_instr *in)
{
   const int k = hoist_uniform_k(in);

   if (k >= 0 || !h->c->opts->hoist_int_uniforms || !h->c->opts->native_integers ||
       in->intrinsic != nir_intrinsic_load_uniform || in->def.bit_size != 32 || !nir_src_is_const(in->src[0]))
      return k;
   const unsigned kk = nir_intrinsic_base(in) + nir_src_as_uint(in->src[0]);

   return kk + in->def.num_components > SGX_MAX_CONST_K ? -1 : (int)kk;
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

            if (hoist_load_k(h, in) >= 0)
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

   return u->type == nir_instr_type_alu && nir_instr_as_alu(u) != h->c->f16_mul &&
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
      int k = hoist_load_k(h, nir_instr_as_intrinsic(p));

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
   /* (an integer's word stays one: hoist_int_uniforms) */
   nir_instr *from = nir_def_instr(def);
   const bool word = from->type == nir_instr_type_intrinsic &&
                     nir_instr_as_intrinsic(from)->intrinsic == nir_intrinsic_load_uniform &&
                     nir_alu_type_get_base_type(nir_intrinsic_dest_type(nir_instr_as_intrinsic(from))) != nir_type_float;
   const nir_alu_type type = word ? nir_intrinsic_dest_type(nir_instr_as_intrinsic(from)) : nir_type_float32;
   nir_def *l = nir_load_uniform(&b, n, 32, nir_imm_int(&b, 0), .base = SGX_HOIST_K_BASE + first,
                                 .range = n, .dest_type = type);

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

/*
 * SGX_SO_IDENTITY_FLAG (a superoptimizer prototype, the superopt run of 2026-12-27): in a program made for
 * its uniform values (not no_uniform_fold), fmul(x, u) with every component of u that the multiply
 * reads of value 1.0, or fadd(x, u) with 0.0, is x (Weston's view_alpha, 1.0 outside fades). Done on
 * the NIR before the uniforms are hoisted, so that the multiply never reaches the program; the
 * program is then folded (sgx_shader.uniform_folded), and the driver makes it again, or keeps the
 * arithmetic, when the value changes. Returns whether anything was folded.
 */
#define SO_F32_ONE_BITS  0x3f800000u
#define SO_F32_ZERO_BITS 0x00000000u

static bool
so_uniform_is(const struct sgx_ctx *c, const nir_alu_instr *alu, unsigned src, uint32_t bits)
{
   const struct sgx_compile_options *o = c->opts;
   nir_instr *pi = nir_def_instr(alu->src[src].src.ssa);

   if (pi->type != nir_instr_type_intrinsic || alu->src[src].src.ssa->bit_size != 32)
      return false;
   int k = hoist_uniform_k(nir_instr_as_intrinsic(pi));
   if (k < 0)
      return false;
   for (unsigned i = 0; i < alu->def.num_components; i++) {
      unsigned kk = (unsigned)k + alu->src[src].swizzle[i];
      if (kk >= o->uniform_dwords || o->uniform_values[kk] != bits)
         return false;
   }
   return true;
}

/* the components a fold of src took the values of go in the program's key (uniform_dwords_baked):
 * the fold removes their read, and a program whose key has not got them is kept for a draw with
 * other values (a uniform changed between two draws read with its first value, 2026-12-28) */
static void
so_bake_uniform(struct sgx_ctx *c, const nir_alu_instr *alu, unsigned src)
{
   const int k = hoist_uniform_k(nir_instr_as_intrinsic(nir_def_instr(alu->src[src].src.ssa)));

   for (unsigned i = 0; i < alu->def.num_components; i++)
      c->uniform_dwords_baked =
         MAX2(c->uniform_dwords_baked, (unsigned)k + alu->src[src].swizzle[i] + 1);
}

/* whether def varies per pixel: some leaf of its tree (to SO_VARIES_DEPTH) is not a uniform load or a
 * constant. A uniform-only operand is left alone: its whole expression is the hoist's or a constant
 * color's, which a fold to a move of it would only get in the way of */
#define SO_VARIES_DEPTH 8u

static bool
so_varies(nir_def *def, unsigned depth)
{
   nir_instr *p = nir_def_instr(def);

   if (p->type == nir_instr_type_load_const)
      return false;
   if (p->type == nir_instr_type_intrinsic)
      return hoist_uniform_k(nir_instr_as_intrinsic(p)) < 0;
   if (p->type != nir_instr_type_alu || !depth)
      return true;
   nir_alu_instr *alu = nir_instr_as_alu(p);
   for (unsigned i = 0; i < nir_op_infos[alu->op].num_inputs; i++)
      if (so_varies(alu->src[i].src.ssa, depth - 1))
         return true;
   return false;
}

/* whether def is an iterated input itself: a fold to it would leave a pa register where the word
 * wrote a temporary, and without SGX_SO_PACK_PA_FLAG the color pack does not read pa (four copies
 * instead of the one add, c2's u_add) */
static bool
so_is_input(nir_def *def)
{
   nir_instr *p = nir_def_instr(def);

   if (p->type != nir_instr_type_intrinsic)
      return false;
   nir_intrinsic_op op = nir_instr_as_intrinsic(p)->intrinsic;
   return op == nir_intrinsic_load_input || op == nir_intrinsic_load_interpolated_input;
}

bool
sgx2_so_identity(struct sgx_ctx *c)
{
   const struct sgx_compile_options *o = c->opts;
   bool folded = false;

   if (!sgx_so(c, SGX_SO_IDENTITY_FLAG) || !o->uniform_immediates || o->no_uniform_fold ||
       !o->uniform_values)
      return false;
   nir_function_impl *impl = nir_shader_get_entrypoint(c->nir);
   nir_builder b = nir_builder_create(impl);

   nir_foreach_block (block, impl) {
      nir_foreach_instr_safe (instr, block) {
         if (instr->type != nir_instr_type_alu)
            continue;
         nir_alu_instr *alu = nir_instr_as_alu(instr);
         uint32_t bits;

         if (alu->op == nir_op_fmul)
            bits = SO_F32_ONE_BITS;
         else if (alu->op == nir_op_fadd)
            bits = SO_F32_ZERO_BITS;
         else
            continue;
         for (unsigned s = 0; s < 2; s++) {
            if (!so_uniform_is(c, alu, s, bits) || !so_varies(alu->src[1 - s].src.ssa, SO_VARIES_DEPTH) ||
                (so_is_input(alu->src[1 - s].src.ssa) && !sgx_so(c, SGX_SO_PACK_PA_FLAG)))
               continue;
            so_bake_uniform(c, alu, s);
            b.cursor = nir_before_instr(instr);
            nir_def *x = nir_mov_alu(&b, alu->src[1 - s], alu->def.num_components);
            nir_def_replace(&alu->def, x);
            folded = true;
            break;
         }
      }
   }
   if (folded)
      nir_progress(true, impl, nir_metadata_control_flow);
   return folded;
}

/*
 * SGX_SO_F16_MUL_FLAG: the color that is the program's one texel times a uniform, at mediump. The
 * multiply's uses are all color stores, the texel's its one use and read whole in order (the
 * four-lane multiply writes over the texel's own pair), the other operand one uniform load, and
 * the uniform's components and the sampler not highp (the GLSL operation's precision is its
 * operands' highest). Returns the multiply and which source is the uniform, or NULL.
 */
#define F16_MUL_SRCS 2u

static const struct glsl_type *
f16_mul_sampler_type(const struct sgx_ctx *c, unsigned unit, unsigned *prec)
{
   nir_foreach_variable_with_modes (var, c->nir, nir_var_uniform) {
      const struct glsl_type *t = glsl_without_array(var->type);

      if (!glsl_type_is_sampler(t))
         continue;
      const unsigned n = glsl_type_is_array(var->type) ? glsl_get_length(var->type) : 1;

      if (unit >= (unsigned)var->data.binding && unit < (unsigned)var->data.binding + n) {
         *prec = var->data.precision;
         return t;
      }
   }
   return NULL;
}

static bool
f16_mul_mediump(unsigned prec)
{
   return prec == GLSL_PRECISION_MEDIUM || prec == GLSL_PRECISION_LOW;
}

static nir_alu_instr *
f16_mul_find(struct sgx_ctx *c, unsigned *u_src, nir_tex_instr **texp)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(c->nir);
   nir_tex_instr *tex = NULL;
   unsigned n_tex = 0;

   if (c->stage != MESA_SHADER_FRAGMENT || !sgx_so(c, SGX_SO_F16_MUL_FLAG))
      return NULL;
   nir_foreach_block (blk, impl)
      nir_foreach_instr (instr, blk)
         if (instr->type == nir_instr_type_tex) {
            tex = nir_instr_as_tex(instr);
            n_tex++;
         }
   if (n_tex != 1 || tex->op != nir_texop_tex || tex->def.num_components != SGX_F16_MUL_LANES ||
       tex->def.bit_size != 32 || list_length(&tex->def.uses) != 1)
      return NULL;
   unsigned sprec = 0;

   if (!f16_mul_sampler_type(c, tex->texture_index, &sprec) || !f16_mul_mediump(sprec))
      return NULL;
   nir_src *use = list_first_entry(&tex->def.uses, nir_src, use_link);

   if (nir_src_is_if(use) || nir_src_use_instr(use)->type != nir_instr_type_alu)
      return NULL;
   nir_alu_instr *alu = nir_instr_as_alu(nir_src_use_instr(use));

   if (alu->op != nir_op_fmul || alu->def.num_components != SGX_F16_MUL_LANES ||
       alu->def.bit_size != 32)
      return NULL;
   nir_foreach_use_including_if (src, &alu->def)
      if (nir_src_is_if(src) || nir_src_use_instr(src)->type != nir_instr_type_intrinsic ||
          nir_instr_as_intrinsic(nir_src_use_instr(src))->intrinsic != nir_intrinsic_store_output)
         return NULL;
   const unsigned t = alu->src[0].src.ssa == &tex->def ? 0 : 1, u = 1 - t;

   if (alu->src[t].src.ssa != &tex->def || alu->src[u].src.ssa == &tex->def)
      return NULL;
   for (unsigned k = 0; k < SGX_F16_MUL_LANES; k++)
      if (alu->src[t].swizzle[k] != k)
         return NULL;
   nir_instr *ui = nir_def_instr(alu->src[u].src.ssa);

   if (ui->type != nir_instr_type_intrinsic)
      return NULL;
   const int uk = hoist_uniform_k(nir_instr_as_intrinsic(ui));

   if (uk < 0)
      return NULL;
   for (unsigned k = 0; k < SGX_F16_MUL_LANES; k++)
      if (!f16_mul_mediump(sgx_uniform_prec(c, (unsigned)uk + alu->src[u].swizzle[k])))
         return NULL;
   *u_src = u;
   *texp = tex;
   return alu;
}

/* the channel of a texel's lane: a unit that returns blue first has the shader's red in lane 2 */
static const uint8_t f16_mul_bgr_channel[SGX_F16_MUL_LANES] = {2, 1, 0, 3};
/* B's lane selects (sgx2.xml #f16-bsel): x y z w name the pair's four halves */
#define F16_MUL_SEL_HALVES_PER_REG 2u

/*
 * The F16 halves of the multiply's uniform as hoisted values: lane k of the multiply reads the
 * uniform component of the shader channel its texel lane holds. One value when every lane reads
 * the same component (opacity * texel: lane selects x x x x), else two (x y z w over the pair).
 * The number of sa values taken.
 */
static unsigned
f16_mul_hoist(struct hoist *h, unsigned first, unsigned room, unsigned *reg)
{
   struct sgx_ctx *c = h->c;
   unsigned u_src = 0;
   nir_tex_instr *tex = NULL;
   nir_alu_instr *alu = f16_mul_find(c, &u_src, &tex);

   c->f16_mul = NULL;
   if (!alu)
      return 0;
   const int uk = hoist_uniform_k(nir_instr_as_intrinsic(nir_def_instr(alu->src[u_src].src.ssa)));
   const bool bgr = c->opts->tex_bgra >> tex->texture_index & 1;
   unsigned comp[SGX_F16_MUL_LANES];
   bool same = true;

   for (unsigned l = 0; l < SGX_F16_MUL_LANES; l++) {
      comp[l] = (unsigned)uk + alu->src[u_src].swizzle[bgr ? f16_mul_bgr_channel[l] : l];
      same &= comp[l] == comp[0];
   }
   const unsigned n = same ? 1 : SGX_F16_MUL_LANES / F16_MUL_SEL_HALVES_PER_REG;

   if (n > room || h->n_nodes + n > SGX_HOIST_NODES_MAX)
      return 0;
   *reg = ALIGN_POT(*reg, HOIST_REG_ALIGN);
   for (unsigned j = 0; j < n; j++) {
      const unsigned lo = same ? comp[0] : comp[F16_MUL_SEL_HALVES_PER_REG * j];
      const unsigned hi = same ? comp[0] : comp[F16_MUL_SEL_HALVES_PER_REG * j + 1];

      h->nodes[h->n_nodes] = (struct sgx_hoist_node){
         .op = nir_op_pack_half_2x16_split,
         .n_src = 2,
         .src = {{.kind = SGX_HOIST_SRC_UNIFORM, .index = (uint16_t)lo},
                 {.kind = SGX_HOIST_SRC_UNIFORM, .index = (uint16_t)hi}},
      };
      c->hoist_node[first + j] = (int16_t)h->n_nodes++;
      c->hoist_reg[first + j] = (uint8_t)(*reg)++;
   }
   c->f16_mul = alu;
   c->f16_mul_reg = c->hoist_reg[first];
   for (unsigned l = 0; l < SGX_F16_MUL_LANES; l++)
      c->f16_mul_sel[l] = same ? 0 : l;
   return n;
}

unsigned
sgx2_hoist_uniforms(struct sgx_ctx *c, unsigned base, unsigned budget, unsigned *next_reg)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(c->nir);
   struct hoist *h = rzalloc(c, struct hoist);
   unsigned n = 0, reg = base;

   *next_reg = base;
   budget = MIN2(budget, SGX_SEC_SA_WIDE_MAX);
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
   /* (SGX_SO_F16_MUL_FLAG: its uniform's F16 halves first; the multiply's own read of the
    * uniform is then the backend's to drop, hoist_use_takes) */
   n += f16_mul_hoist(h, n, budget, &reg);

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
