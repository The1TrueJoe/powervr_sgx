/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * Shaders.  The NIR -> USSE backend (src/sgx/compiler) compiles each one
 * to code plus a struct sgx_shader that says what it needs (docs/ISA.md
 * "What a compiler needs"); this file finalizes and uploads the programs and
 * keeps what a draw needs: the constants' places in secondary attributes,
 * the attribute slots, the vertex outputs, the fragment iterators.
 *
 * Varyings get texture coordinate sets in the order of their slots, the same
 * on both sides when the two stages pass the same slots; a vertex shader that
 * writes others is compiled again to its fragment shader's sets
 * (sgx_vs_for).
 *
 * Before the compiler (SGX_DEBUG=novs,nofs still selects this), a shader was
 * matched against the fixed programs the winsys carries (sgx_fixed.c):
 * gl_Position = attribute 0, gl_FragColor = one vec4 uniform or constant.
 */

#include <inttypes.h>

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/nir/nir_builtin_builder.h"
#include "compiler/nir/nir_control_flow.h"
#include "compiler/nir/nir_format_convert.h"
#include "compiler/nir/nir_serialize.h"
#include "compiler/nir/nir_xfb_info.h"
#include "nir/tgsi_to_nir.h"
#include "util/blob.h"
#include "util/format/u_format.h"
#include "util/os_time.h"
#include "util/u_math.h"
#include "util/u_atomic.h"
#include "util/u_debug.h"
#include "util/u_memory.h"
#define XXH_INLINE_ALL
#include "util/xxhash.h"

#include "sgx_compiler.h"
#include "sgx_context.h"
#include "sgx_core.h"
#include "sgx_csb.h"
#include "sgx_disk_cache.h"
#include "sgx_program.h"
#include "sgx_program_usse2.h"
#include "sgx_resource.h"
#include "sgx_screen.h"
#include "sgx_tex544.h"
#include "sgx_texture.h"

const nir_shader_compiler_options *
sgx_get_nir_options(bool host_tiled)
{
   /* the compiler's own, so the frontend builds what the compiler (and sgxc)
    * expect */
   return host_tiled ? sgx_nir_options_ht() : sgx_nir_options();
}

static unsigned
type_size(const struct glsl_type *type, bool bindless)
{
   return glsl_count_attribute_slots(type, false);
}

/* the one store_output of a shader, or NULL */
static nir_intrinsic_instr *
single_output(nir_shader *nir)
{
   nir_intrinsic_instr *out = NULL;

   nir_foreach_function_impl (impl, nir) {
      nir_foreach_block (block, impl) {
         nir_foreach_instr (instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);

            switch (intr->intrinsic) {
            case nir_intrinsic_store_output:
               if (out)
                  return NULL;
               out = intr;
               break;
            case nir_intrinsic_load_input:
            case nir_intrinsic_load_ubo:
            case nir_intrinsic_load_ubo_vec4:
            case nir_intrinsic_load_uniform:
            case nir_intrinsic_load_const_buf_base_addr_lvp:
               break;
            default:
               return NULL;
            }
         }
      }
   }
   return out;
}

/* is component c of the stored value channel `comp` of a load intrinsic of this
 * kind? */
static nir_intrinsic_instr *
source_load(nir_intrinsic_instr *store, unsigned c, unsigned *comp)
{
   nir_scalar s = nir_scalar_chase_movs(nir_get_scalar(store->src[0].ssa, c));

   if (!nir_scalar_is_intrinsic(s))
      return NULL;
   *comp = s.comp;
   return nir_def_as_intrinsic(s.def);
}

static bool
source_const(nir_intrinsic_instr *store, unsigned c, float *v)
{
   nir_scalar s = nir_scalar_chase_movs(nir_get_scalar(store->src[0].ssa, c));

   if (!nir_scalar_is_const(s))
      return false;
   *v = nir_scalar_as_float(s);
   return true;
}

static void
match_vs(struct sgx_pipe_shader *so)
{
   nir_intrinsic_instr *st = single_output(so->nir), *load = NULL;

   if (!st || nir_intrinsic_io_semantics(st).location != VARYING_SLOT_POS ||
       nir_intrinsic_write_mask(st) != 0xf ||
       nir_intrinsic_component(st) != 0 || st->src[0].ssa->num_components != 4)
      return;
   for (unsigned c = 0; c < 4; c++) {
      unsigned comp;
      nir_intrinsic_instr *l = source_load(st, c, &comp);

      if (!l || l->intrinsic != nir_intrinsic_load_input ||
          nir_intrinsic_base(l) != 0 || !nir_src_is_const(l->src[0]) ||
          nir_src_as_uint(l->src[0]) != 0 ||
          nir_intrinsic_component(l) + comp != c || (load && l != load))
         return;
      load = l;
   }
   so->kind = SGX_SHADER_VS_POSITION;
}

/* a host-tiled core: the stored color is one 2D texture's sample, all four
 * components in order, at a varying's x and y, which the PDS samples, or
 * that times a vec4 varying, component by component (sgx_draw530.c) */
static bool
match_tex(struct sgx_pipe_shader *so, nir_intrinsic_instr *st)
{
   nir_tex_instr *tex = NULL;
   nir_intrinsic_instr *load = NULL, *color = NULL;

   for (unsigned c = 0; c < 4; c++) {
      nir_scalar s = nir_scalar_chase_movs(nir_get_scalar(st->src[0].ssa, c));

      /* texel * color, either way round */
      if (nir_scalar_is_alu(s) && nir_scalar_alu_op(s) == nir_op_fmul) {
         nir_scalar a = nir_scalar_chase_movs(nir_scalar_chase_alu_src(s, 0)),
                    b = nir_scalar_chase_movs(nir_scalar_chase_alu_src(s, 1));

         if (nir_def_instr_type(a.def) != nir_instr_type_tex) {
            nir_scalar t = a;
            a = b, b = t;
         }
         if (!nir_scalar_is_intrinsic(b))
            return false;
         nir_intrinsic_instr *l = nir_def_as_intrinsic(b.def);

         if (l->intrinsic != nir_intrinsic_load_input || b.comp + nir_intrinsic_component(l) != c ||
             !nir_src_is_const(l->src[0]) || nir_src_as_uint(l->src[0]) ||
             (color && l != color) || (c && !color))
            return false;
         color = l;
         s = a;
      } else if (color) {
         return false;
      }
      if (s.comp != c || nir_def_instr_type(s.def) != nir_instr_type_tex ||
          (tex && nir_def_as_tex(s.def) != tex))
         return false;
      tex = nir_def_as_tex(s.def);
   }
   if (tex->op != nir_texop_tex || tex->is_array || tex->is_shadow ||
       (tex->sampler_dim != GLSL_SAMPLER_DIM_2D &&
        tex->sampler_dim != GLSL_SAMPLER_DIM_EXTERNAL) ||
       tex->num_srcs != 1 || tex->src[0].src_type != nir_tex_src_coord ||
       tex->coord_components != 2)
      return false;
   for (unsigned c = 0; c < 2; c++) {
      nir_scalar s = nir_scalar_chase_movs(nir_get_scalar(tex->src[0].src.ssa, c));

      if (!nir_scalar_is_intrinsic(s))
         return false;
      nir_intrinsic_instr *l = nir_def_as_intrinsic(s.def);

      if (l->intrinsic != nir_intrinsic_load_input || s.comp + nir_intrinsic_component(l) != c ||
          !nir_src_is_const(l->src[0]) || nir_src_as_uint(l->src[0]) || (load && l != load))
         return false;
      load = l;
   }
   so->varying_loc = nir_intrinsic_io_semantics(load).location;
   so->tex_color_loc = color ? (int)nir_intrinsic_io_semantics(color).location : -1;
   so->tex_unit = tex->texture_index;
   so->kind = SGX_SHADER_FS_TEXTURE;
   return true;
}

static void
match_fs(struct sgx_pipe_shader *so, bool host_tiled)
{
   nir_intrinsic_instr *st = single_output(so->nir), *load = NULL;
   unsigned loc;
   float k[4];
   bool constant = true;

   if (!st)
      return;
   /* (the fixed programs write a float color: an integer one is compiled,
    * packed for its target) */
   nir_alu_type ot = nir_alu_type_get_base_type(nir_intrinsic_src_type(st));
   if (ot == nir_type_int || ot == nir_type_uint)
      return;
   loc = nir_intrinsic_io_semantics(st).location;
   if ((loc != FRAG_RESULT_COLOR && loc != FRAG_RESULT_DATA0) ||
       nir_intrinsic_write_mask(st) != 0xf ||
       st->src[0].ssa->num_components != 4)
      return;
   for (unsigned c = 0; c < 4; c++)
      constant &= source_const(st, c, &k[c]);
   if (constant) {
      memcpy(so->color, k, sizeof(k));
      so->kind = SGX_SHADER_FS_CONSTANT;
      return;
   }
   /* a host-tiled core: a varying, all four components in order, which the
    * draw module hands over per vertex (sgx_draw530.c) */
   if (host_tiled) {
      for (unsigned c = 0; c < 4; c++) {
         unsigned comp;
         nir_intrinsic_instr *l = source_load(st, c, &comp);

         if (!l || l->intrinsic != nir_intrinsic_load_input || comp != c ||
             nir_intrinsic_component(l) || !nir_src_is_const(l->src[0]) ||
             nir_src_as_uint(l->src[0]) || (load && l != load))
            break;
         load = l;
         if (c < 3)
            continue;
         so->varying_loc = nir_intrinsic_io_semantics(l).location;
         nir_foreach_shader_in_variable (var, so->nir)
            if (var->data.location == (int)so->varying_loc)
               so->varying_flat = var->data.interpolation == INTERP_MODE_FLAT;
         so->kind = SGX_SHADER_FS_VARYING;
         return;
      }
      load = NULL;
      if (match_tex(so, st))
         return;
   }
   for (unsigned c = 0; c < 4; c++) {
      unsigned comp;
      nir_intrinsic_instr *l = source_load(st, c, &comp);

      if (!l || comp != c || (load && l != load))
         return;
      /* (a load_ubo is a uniform block's, compiled: st's default uniforms
       * are load_uniform, as nothing lowers them to constant buffer 0) */
      if (l->intrinsic == nir_intrinsic_load_uniform) {
         if (!nir_src_is_const(l->src[0]))
            return;
      } else {
         return;
      }
      load = l;
   }
   /* load_uniform's vec4 slots */
   so->ubo_offset =
      (nir_intrinsic_base(load) + nir_src_as_uint(load->src[0])) * 16;
   so->kind = SGX_SHADER_FS_UNIFORM;
}

/* ---------------------------------------------------------------- compiled
 * shaders */

/* st hands uniforms over as load_uniform in vec4 slots; the compiler numbers
 * constants in components (constant k = constant buffer 0 float k), a
 * dynamic offset (a[i]) too */
static bool
rescale_uniform(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   if (in->intrinsic != nir_intrinsic_load_uniform)
      return false;
   b->cursor = nir_before_instr(&in->instr);
   if (!nir_src_is_const(in->src[0])) {
      nir_def *v = nir_load_uniform(b, in->def.num_components, in->def.bit_size,
                                    nir_imul_imm(b, in->src[0].ssa, 4),
                                    .base = nir_intrinsic_base(in) * 4,
                                    .range = nir_intrinsic_range(in) * 4,
                                    .dest_type = nir_intrinsic_dest_type(in));
      nir_def_replace(&in->def, v);
      return true;
   }
   nir_def *v = nir_load_uniform(
      b, in->def.num_components, in->def.bit_size, nir_imm_int(b, 0),
      .base = (nir_intrinsic_base(in) + nir_src_as_uint(in->src[0])) * 4,
      .range = nir_intrinsic_range(in) * 4,
      .dest_type = nir_intrinsic_dest_type(in));
   nir_def_replace(&in->def, v);
   return true;
}

/* Uses of the integer def by those of f, a float the draw fills: an i2f32 of
 * it takes f itself, anything else f2i32(f).  The integer is whole and well
 * within F32's 24 bits (a size, an instance number), so the conversions are
 * exact. */
static void
rewrite_int_as_float(nir_builder *b, nir_def *def, nir_def *f)
{
   nir_def *i = NULL;

   nir_foreach_use_including_if_safe (use, def) {
      nir_instr *u = nir_src_is_if(use) ? NULL : nir_src_use_instr(use);

      if (u && u->type == nir_instr_type_alu &&
          nir_instr_as_alu(u)->op == nir_op_i2f32) {
         nir_alu_instr *alu = nir_instr_as_alu(u);
         unsigned swz[NIR_MAX_VEC_COMPONENTS];

         for (unsigned c = 0; c < alu->def.num_components; c++)
            swz[c] = alu->src[0].swizzle[c];
         b->cursor = nir_before_instr(u);
         nir_def_rewrite_uses(&alu->def,
                              nir_swizzle(b, f, swz, alu->def.num_components));
         /* (left for DCE: a pass over the instructions may be about to visit it) */
         nir_src_rewrite(use, nir_undef(b, def->num_components, def->bit_size));
      } else {
         if (!i) {
            b->cursor = nir_after_instr(nir_def_instr(f));
            i = nir_f2i32(b, f);
         }
         nir_src_rewrite(use, i);
      }
   }
}

/* textureSize of a program compiled with native integers: the base level's
 * size from driver constants (SGX_K_SIZE + 3u: width, height, depth or
 * layers, raw integers), shifted down to the level asked for; an array's
 * layer count isn't */
static bool
lower_txs_int(nir_builder *b, nir_tex_instr *tex)
{
   int li = nir_tex_instr_src_index(tex, nir_tex_src_lod);
   unsigned n = tex->def.num_components;

   if (tex->texture_index >= SGX_K_SIZE_UNITS || n > 3)
      return false;
   b->cursor = nir_before_instr(&tex->instr);
   nir_def *size = nir_load_uniform(
      b, n, 32, nir_imm_int(b, 0), .base = SGX_K_SIZE + 3 * tex->texture_index,
      .range = n, .dest_type = nir_type_int32);

   if (li >= 0 && !(nir_src_is_const(tex->src[li].src) &&
                    nir_src_as_uint(tex->src[li].src) == 0)) {
      nir_def *lod = tex->src[li].src.ssa;
      nir_def *c[3];
      unsigned mips = n - (tex->is_array ? 1 : 0);

      for (unsigned i = 0; i < n; i++) {
         c[i] = nir_channel(b, size, i);
         if (i < mips)
            c[i] = nir_imax(b, nir_ushr(b, c[i], lod), nir_imm_int(b, 1));
      }
      size = nir_vec(b, c, n);
   }
   nir_def_replace(&tex->def, size);
   return true;
}

/* A multisample texture's samples are a 2D texture (array) twice as wide and
 * high, sample s of texel (x, y) at (2x + (s & 1), 2y + (s >> 1))
 * (sgx_resource.ms; the view is of that texture, rt8_view): texelFetch of
 * sample s is a texelFetch there, and textureSize half its size */
static bool
lower_tex_ms(nir_builder *b, nir_tex_instr *tex, void *data)
{
   if (tex->sampler_dim != GLSL_SAMPLER_DIM_MS)
      return false;
   tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
   if (tex->op == nir_texop_txs) {
      b->cursor = nir_after_instr(&tex->instr);
      nir_def *s = &tex->def, *c[3];

      for (unsigned i = 0; i < s->num_components; i++)
         c[i] = i < 2 ? nir_ushr_imm(b, nir_channel(b, s, i), 1)
                      : nir_channel(b, s, i);
      nir_def *half = nir_vec(b, c, s->num_components);

      nir_def_rewrite_uses_after(s, half);
      return true;
   }
   if (tex->op == nir_texop_samples_identical) {
      b->cursor = nir_before_instr(&tex->instr);
      nir_def_replace(&tex->def, nir_imm_false(b));
      return true;
   }
   if (tex->op != nir_texop_txf_ms)
      return true;
   int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   int si = nir_tex_instr_src_index(tex, nir_tex_src_ms_index);

   b->cursor = nir_before_instr(&tex->instr);
   nir_def *p = tex->src[ci].src.ssa;
   nir_def *s = si >= 0 ? tex->src[si].src.ssa : nir_imm_int(b, 0);
   nir_def *c[3] = {
      nir_iadd(b, nir_ishl_imm(b, nir_channel(b, p, 0), 1),
               nir_iand_imm(b, s, 1)),
      nir_iadd(b, nir_ishl_imm(b, nir_channel(b, p, 1), 1),
               nir_iand_imm(b, nir_ushr_imm(b, s, 1), 1)),
      p->num_components > 2 ? nir_channel(b, p, 2) : NULL,
   };

   nir_src_rewrite(&tex->src[ci].src, nir_vec(b, c, p->num_components));
   if (si >= 0)
      nir_tex_instr_remove_src(tex, si);
   if (nir_tex_instr_src_index(tex, nir_tex_src_lod) < 0)
      nir_tex_instr_add_src(tex, nir_tex_src_lod, nir_imm_int(b, 0));
   tex->op = nir_texop_txf;
   return true;
}

/* A supersampled render into a multisample texture (sgx_ss) runs at twice
 * the width and height: the fragment program sees the pixel's GL window
 * position, gl_FragCoord.xy halved (sample s's position, the ordered grid
 * sgx_get_sample_position reports), derivatives a pixel apart (doubled)
 * and implicit LODs one level up (+1 bias), as a 4x render would have
 * them; the vertex program's gl_PointSize is doubled */
static bool
lower_ss_instr(nir_builder *b, nir_instr *instr, void *data)
{
   bool vertex = b->shader->info.stage == MESA_SHADER_VERTEX;

   if (instr->type == nir_instr_type_tex && !vertex) {
      nir_tex_instr *tex = nir_instr_as_tex(instr);

      if ((tex->op != nir_texop_tex && tex->op != nir_texop_txb) ||
          tex->sampler_dim == GLSL_SAMPLER_DIM_RECT ||
          tex->sampler_dim == GLSL_SAMPLER_DIM_BUF)
         return false;
      b->cursor = nir_before_instr(instr);
      int bi = nir_tex_instr_src_index(tex, nir_tex_src_bias);

      if (bi >= 0) {
         nir_src_rewrite(&tex->src[bi].src,
                         nir_fadd_imm(b, tex->src[bi].src.ssa, 1.0f));
      } else {
         nir_tex_instr_add_src(tex, nir_tex_src_bias, nir_imm_float(b, 1.0f));
         tex->op = nir_texop_txb;
      }
      return true;
   }
   if (instr->type != nir_instr_type_intrinsic)
      return false;
   nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);

   if (vertex) {
      if (in->intrinsic != nir_intrinsic_store_deref)
         return false;
      nir_variable *v =
         nir_deref_instr_get_variable(nir_src_as_deref(in->src[0]));

      if (!v || v->data.mode != nir_var_shader_out ||
          v->data.location != VARYING_SLOT_PSIZ)
         return false;
      b->cursor = nir_before_instr(instr);
      nir_src_rewrite(&in->src[1], nir_fmul_imm(b, in->src[1].ssa, 2.0f));
      return true;
   }
   switch (in->intrinsic) {
   case nir_intrinsic_ddx:
   case nir_intrinsic_ddx_fine:
   case nir_intrinsic_ddx_coarse:
   case nir_intrinsic_ddy:
   case nir_intrinsic_ddy_fine:
   case nir_intrinsic_ddy_coarse: {
      b->cursor = nir_after_instr(instr);
      nir_def *d = nir_fmul_imm(b, &in->def, 2.0f);

      nir_def_rewrite_uses_after(&in->def, d);
      return true;
   }
   case nir_intrinsic_load_frag_coord:
   case nir_intrinsic_load_deref: {
      nir_variable *v =
         in->intrinsic == nir_intrinsic_load_deref
            ? nir_deref_instr_get_variable(nir_src_as_deref(in->src[0]))
            : NULL;

      if (in->intrinsic == nir_intrinsic_load_deref &&
          (!v || v->data.mode != nir_var_shader_in ||
           v->data.location != VARYING_SLOT_POS))
         return false;
      if (in->def.num_components < 2)
         return false;
      b->cursor = nir_after_instr(instr);
      nir_def *c[4];

      for (unsigned i = 0; i < in->def.num_components; i++)
         c[i] = i < 2 ? nir_fmul_imm(b, nir_channel(b, &in->def, i), 0.5f)
                      : nir_channel(b, &in->def, i);
      nir_def_rewrite_uses_after(&in->def,
                                 nir_vec(b, c, in->def.num_components));
      return true;
   }
   default:
      return false;
   }
}

static void
lower_ss(nir_shader *nir)
{
   NIR_PASS(_, nir, nir_shader_instructions_pass, lower_ss_instr,
            nir_metadata_control_flow, NULL);
}

/* a half float's bits (the low 16 of h) as a float's: no instruction
 * converts one, so its sign, exponent and mantissa are moved with integer
 * ops; a denormal is its mantissa * 2^-24 */
static nir_def *
half_to_float(nir_builder *b, nir_def *h)
{
   nir_def *sign = nir_ishl_imm(b, nir_iand_imm(b, h, 0x8000), 16);
   nir_def *e = nir_iand_imm(b, nir_ushr_imm(b, h, 10), 0x1f);
   nir_def *m = nir_iand_imm(b, h, 0x3ff);
   nir_def *normal = nir_ior(b, nir_ishl_imm(b, nir_iadd_imm(b, e, 112), 23),
                             nir_ishl_imm(b, m, 13));
   nir_def *inf = nir_ior_imm(b, nir_ishl_imm(b, m, 13), 0x7f800000);
   nir_def *denorm = nir_fmul_imm(b, nir_u2f32(b, m), 1.0 / (1 << 24));
   nir_def *mag = nir_bcsel(b, nir_ieq_imm(b, e, 0), denorm,
                            nir_bcsel(b, nir_ieq_imm(b, e, 31), inf, normal));

   return nir_ior(b, mag, sign);
}

/* One channel of a buffer texel: its bits from word w (at bit off, a value
 * for a texel smaller than a word), converted as the format says */
static nir_def *
tbo_channel(nir_builder *b, nir_def *w, nir_def *off,
            const struct util_format_channel_description *ch)
{
   const unsigned n = ch->size;
   nir_def *v = w;

   if (n < 32) {
      if (ch->type == UTIL_FORMAT_TYPE_SIGNED)
         v = nir_ishr_imm(b, nir_ishl(b, w, nir_isub_imm(b, 32 - n, off)),
                          32 - n);
      else
         v = nir_iand_imm(b, nir_ushr(b, w, off), (1u << n) - 1);
   }
   switch (ch->type) {
   case UTIL_FORMAT_TYPE_FLOAT:
      return n == 16 ? half_to_float(b, v) : v;
   case UTIL_FORMAT_TYPE_UNSIGNED:
      if (ch->pure_integer)
         return v;
      return nir_fmul_imm(b, nir_u2f32(b, v), 1.0 / (double)u_uintN_max(n));
   case UTIL_FORMAT_TYPE_SIGNED:
      if (ch->pure_integer)
         return v;
      return nir_fmax(
         b, nir_fmul_imm(b, nir_i2f32(b, v), 1.0 / (double)u_intN_max(n)),
         nir_imm_float(b, -1.0f));
   default:
      return nir_imm_int(b, 0);
   }
}

/* texelFetch of a buffer texture (GL_ARB_texture_buffer_object, SGX_DEBUG=
 * tbo): the texel's words are loaded (ld) from the buffer's device copy,
 * whose address the draw puts in constant SGX_K_TBO + u and its size in
 * texels in SGX_K_SIZE + 3u (fill_consts), and unpacked as the view's
 * format says (data: the variant's buf_fmt). A texel past the end reads 0
 * and loads texel 0, so nothing outside the buffer is read; with no buffer
 * bound (PIPE_FORMAT_NONE) every texel reads 0 */
/* lower_tbo's: the variant's buffer formats, and on a USSE2 core the shader whose slots hold each
 * unit's address and texel count (usse2_tbo_words) in place of driver constants */
struct tbo_data {
   const uint16_t *buf_fmt;
   const struct sgx_pipe_shader *usse2_so;
};

static bool
lower_tbo(nir_builder *b, nir_instr *instr, void *data)
{
   const struct tbo_data *td = data;
   const uint16_t *buf_fmt = td->buf_fmt;

   if (instr->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *tex = nir_instr_as_tex(instr);

   if (tex->sampler_dim != GLSL_SAMPLER_DIM_BUF ||
       (tex->op != nir_texop_txf && !(td->usse2_so && tex->op == nir_texop_txs)))
      return false;
   b->cursor = nir_before_instr(instr);
   unsigned u = tex->texture_index;
   nir_def *slot = td->usse2_so ? usse2_tbo_words(b, td->usse2_so, u) : NULL;

   /* (a USSE2 program's textureSize of one: the slot's texel count, 0 when it has no slot) */
   if (tex->op == nir_texop_txs) {
      nir_def *n = slot ? nir_channel(b, slot, 1) : nir_imm_int(b, 0);

      nir_def_replace(&tex->def, nir_pad_vector_imm_int(b, n, 0, tex->def.num_components));
      return true;
   }
   enum pipe_format fmt =
      u < SGX_K_SIZE_UNITS ? (enum pipe_format)buf_fmt[u] : PIPE_FORMAT_NONE;
   if (fmt == PIPE_FORMAT_NONE || (td->usse2_so && !slot)) {
      nir_def_replace(&tex->def, nir_imm_zero(b, tex->def.num_components, 32));
      return true;
   }
   const struct util_format_description *d = util_format_description(fmt);
   const unsigned bpp = d->block.bits / 8;
   int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   nir_def *i = nir_channel(b, tex->src[ci].src.ssa, 0);
   nir_def *size =
      slot ? nir_channel(b, slot, 1)
           : nir_load_uniform(b, 1, 32, nir_imm_int(b, 0), .base = SGX_K_SIZE + 3 * u,
                              .range = 1, .dest_type = nir_type_int32);
   nir_def *base =
      slot ? nir_channel(b, slot, 0)
           : nir_load_uniform(b, 1, 32, nir_imm_int(b, 0), .base = SGX_K_TBO + u,
                              .range = 1, .dest_type = nir_type_int32);
   /* (unsigned: a negative index is past the end too) */
   nir_def *in = nir_ult(b, i, size);
   nir_def *byte = nir_imul_imm(b, nir_bcsel(b, in, i, nir_imm_int(b, 0)), bpp);
   nir_def *words[4], *off = NULL;
   unsigned nw = MAX2(bpp / 4, 1);

   if (bpp < 4) {
      /* the word holding it, and its first bit there */
      off = nir_ishl_imm(b, nir_iand_imm(b, byte, 3), 3);
      byte = nir_iand_imm(b, byte, ~3u);
   }
   /* in the buffer whatever the index, so an if around it can be flattened:
    * a branch around it went wrong for the pixels that skip it but share
    * their group with pixels that don't (arb_texture_buffer_range ranges) */
   nir_def *ld = nir_load_global_constant(b, nw, 32, nir_iadd(b, base, byte),
                                          .align_mul = 4,
                                          .access = ACCESS_CAN_SPECULATE);
   for (unsigned j = 0; j < nw; j++)
      words[j] = nir_channel(b, ld, j);

   nir_def *ch[4];
   for (unsigned c = 0; c < d->nr_channels && c < 4; c++) {
      const struct util_format_channel_description *cd = &d->channel[c];
      nir_def *bit = nir_imm_int(b, cd->shift % 32);

      if (off)
         bit = nir_iadd(b, off, bit);
      ch[c] = cd->type == UTIL_FORMAT_TYPE_VOID
                 ? nir_imm_int(b, 0)
                 : tbo_channel(b, words[cd->shift / 32], bit, cd);
   }
   nir_def *one = util_format_is_pure_integer(fmt) ? nir_imm_int(b, 1)
                                                   : nir_imm_float(b, 1.0f);
   nir_def *out[4];
   for (unsigned c = 0; c < 4; c++) {
      unsigned sw = d->swizzle[c];

      out[c] = sw <= PIPE_SWIZZLE_W ? ch[sw]
               : sw == PIPE_SWIZZLE_1 ? one
                                      : nir_imm_int(b, 0);
      out[c] = nir_bcsel(b, in, out[c], nir_imm_int(b, 0));
   }
   nir_def_replace(&tex->def, nir_vec(b, out, tex->def.num_components));
   return true;
}

/* gl_FragCoord's x and y as the hardware rasterizes them (no window
 * transform: lower_tex_array only needs their parity), declaring the input
 * if the program doesn't read it */
static nir_def *
array_frag_xy(nir_builder *b)
{
   nir_shader *s = b->shader;
   nir_variable *v =
      nir_find_variable_with_location(s, nir_var_shader_in, VARYING_SLOT_POS);

   if (!v) {
      v = nir_variable_create(s, nir_var_shader_in, glsl_vec4_type(),
                              "gl_FragCoord");
      v->data.location = VARYING_SLOT_POS;
      v->data.interpolation = INTERP_MODE_SMOOTH;
   }
   return nir_load_input(b, 2, 32, nir_imm_int(b, 0), .base = 0,
                         .component = 0, .dest_type = nir_type_float32,
                         .io_semantics.location = VARYING_SLOT_POS,
                         .io_semantics.num_slots = 1);
}

/* v as each pixel of a fragment's 2x2 quad has it, for all four: the
 * first pixel's, the one beside it, the one below, and the fourth's as
 * v10 + v01 - v00 (lower_tex_array says how, and when that is exact) */
static void
quad_values(nir_builder *b, nir_def *v, nir_def *vq[4])
{
   nir_def *xy = nir_ffloor(b, array_frag_xy(b));
   nir_def *xo = nir_ffract(b, nir_fmul_imm(b, nir_channel(b, xy, 0), 0.5f));
   nir_def *yo = nir_ffract(b, nir_fmul_imm(b, nir_channel(b, xy, 1), 0.5f));
   nir_def *zero = nir_imm_float(b, 0.0f);
   /* 0.5 for an odd x or y: xo, yo in {0, 0.5} */
   nir_def *r0 = nir_ddx_coarse(b, nir_fmul(b, yo, xo)); /* row0's yo * 0.5 */
   nir_def *row0 = nir_feq(b, nir_fmul_imm(b, yo, 0.5f), r0);
   nir_def *left = nir_feq(b, xo, zero);
   nir_def *rs = nir_ddy_coarse(b, nir_bcsel(b, row0, zero, nir_imm_float(b, 1.0f)));

   vq[0] = nir_fneg(b, nir_ddx_coarse(b, nir_bcsel(b, nir_iand(b, row0, left), v, zero)));
   vq[1] = nir_ddx_coarse(
      b, nir_bcsel(b, nir_iand(b, row0, nir_inot(b, left)), v, zero));
   vq[2] = nir_fdiv(
      b, nir_ddy_coarse(b, nir_bcsel(b, nir_iand(b, nir_inot(b, row0), left), v, zero)),
      rs);
   vq[3] = nir_fsub(b, nir_fadd(b, vq[1], vq[2]), vq[0]);
}

/* whether one channel may differ between pixels: the divergence analysis
 * marks whole vectors, so mediump's vec3(v.xy, 1.0), converted to F16 and
 * back, is divergent in its constant layer too.  Follows movs and
 * per-channel ALU ops down to what the channel is made of. */
static bool
scalar_divergent(nir_scalar s, unsigned depth)
{
   s = nir_scalar_chase_movs(s);
   if (!s.def->divergent)
      return false;
   if (!depth || !nir_scalar_is_alu(s))
      return true;

   const nir_op_info *info = &nir_op_infos[nir_def_as_alu(s.def)->op];

   if (info->output_size)
      return true;
   for (unsigned i = 0; i < info->num_inputs; i++) {
      if (info->input_sizes[i] ||
          scalar_divergent(nir_scalar_chase_alu_src(s, i), depth - 1))
         return true;
   }
   return false;
}

/* layer clamp(floor(z + 0.5), 0, n - 1), and the state with T2, the
 * address, moved on to it */
static nir_def *
array_layer(nir_builder *b, nir_def *z, nir_def *sl)
{
   nir_def *layer = nir_f2i32(b, nir_ffloor(b, nir_fadd_imm(b, z, 0.5f)));

   return nir_imin(b, nir_imax(b, layer, nir_imm_int(b, 0)),
                   nir_iadd_imm(b, nir_channel(b, sl, 1), -1));
}

static nir_def *
array_state(nir_builder *b, nir_def *words, nir_def *sl, nir_def *layer,
            nir_def *plane)
{
   nir_def *stride = nir_channel(b, sl, 0);
   nir_def *at = nir_imul(b, layer, stride);

   /* a planar (32-bit word) array: plane c of layer l sits at
    * (c * layers + l) * stride (sgx_texture.c face_stride_levels and
    * sgx_tex_plane_stride), so the whole plane stack is `plane` layer
    * strides past the unit's; c is the sample's constant. */
   if (plane)
      at = nir_iadd(b, at,
                    nir_imul(b, plane, nir_imul(b, nir_channel(b, sl, 1), stride)));
   nir_def *t2 = nir_iadd(b, nir_channel(b, words, 2), at);

   return nir_vec4(b, nir_channel(b, words, 0), nir_channel(b, words, 1), t2,
                   nir_channel(b, words, 3));
}

static nir_def *npot_state(nir_builder *b, unsigned u, nir_def *l, bool strided,
                           bool volume, nir_def *layer_off);

/* a layer's state (array_state), or with lvl that level's of the layer
 * (npot_state: the unit's level table, as npot_levels reads it) */
static nir_def *
layer_state(nir_builder *b, unsigned u, nir_def *words, nir_def *sl,
            nir_def *layer, nir_def *plane, nir_def *lvl)
{
   if (lvl)
      return npot_state(b, u, lvl, false, false,
                        nir_imul(b, layer, nir_channel(b, sl, 0)));
   return array_state(b, words, sl, layer, plane);
}

/* A sample of a 2D array (docs/GL3.md "texture arrays"): no layer field is
 * known in the texture words, so each layer is a 2D texture of its own at a
 * layer stride (sgx_tex_offset), and the sample is a 2D one whose state the
 * program builds: the unit's words (SGX_K_TEXSTATE, the texelFetch ones for a
 * fetch) with T2, the address, moved on to layer clamp(floor(z + 0.5), 0,
 * n - 1).  The compiler takes the state from the texture_handle source
 * (smp's state operand in temporaries; hardware: hwt_smp, ISA.md).  Needs
 * the native integers.
 *
 * The TPU reads a sample's state once a 2x2 quad, from its first pixel, so
 * with the layer changing inside a quad the other three read the first
 * one's layer.  When z may differ between pixels (divergence analysis) and
 * the sample isn't in divergent flow, the quad's four layers are made
 * known to all four pixels and the sample is made once for each, every pixel
 * keeping the one of its own layer.  The derivatives are coarse (measured:
 * dFdx the first row's difference, dFdy the first column's, for all four), so
 * a derivative of a value kept by one pixel only reads that pixel's: z of the
 * first pixel, of the one beside it and of the one below.  The fourth's is
 * z10 + z01 - z00, exact when z is affine or separable in x and y across the
 * quad (a varying, a uniform, gl_FragCoord math); otherwise that pixel can
 * read a neighbor's layer.  R0, the row parity of the quad's first row,
 * comes from a dFdx (no sign, whatever the target's y direction), and dFdy's
 * sign from a dFdy of a row flag.  An sRGB unit's plane taps
 * (lower_plane_filter, sgx_tex_srgb_levels) are txl's at a level, which the
 * TPU can't walk to in a layer: each reads that level's state.
 *
 * A vertex program's sample does the same in its group of four instances
 * (measured, mesa/tests/sgx_vtxlayer.c: a vertex read the layer of the one
 * before it), and there the four layers come exact from the instance slots
 * (quad_broadcast, the compiler's emit_quad_broadcast; dEQP-GLES3
 * texture.vertex.2d_array).
 *
 * On a USSE2 core (spec: the draw's specialization) the words and the layers are the draw's, so they
 * are immediates, and the compiler takes T2 alone from the state: the others are the unit's. This
 * core reads the state once a quad as well, from the quad's first covered pixel (job-es3c's
 * 2d_array MIRROR images; a read in divergent flow, which keeps each pixel's own state, gets it
 * wrong: spec_npot_wrap keeps an array's NPOT wrap out of a branch).
 * data: a tex_array_data. */
struct tex_array_data {
   const struct sgx_pipe_shader *so;
   bool slots; /* the core has the instance slots (not the SGX530) */
   const struct sgx_usse2_spec *spec; /* a USSE2 core's draw, or NULL */
};

static bool
lower_tex_array(nir_builder *b, nir_tex_instr *tex, void *data)
{
   const struct tex_array_data *d = data;
   const struct sgx_pipe_shader *so = d->so;
   const struct sgx_usse2_spec *spec = d->spec;
   int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);

   if (!tex->is_array || tex->sampler_dim != GLSL_SAMPLER_DIM_2D ||
       nir_tex_instr_is_query(tex) || ci < 0 ||
       tex->texture_index >= SGX_K_SIZE_UNITS ||
       nir_tex_instr_src_index(tex, nir_tex_src_texture_handle) >= 0 ||
       (tex->op != nir_texop_tex && tex->op != nir_texop_txb &&
        tex->op != nir_texop_txl))
      return false;
   nir_def *coord = tex->src[ci].src.ssa;
   /* a vertex program's group of four shares its layers through the
    * instance slots */
   bool vertex = b->shader->info.stage == MESA_SHADER_VERTEX;
   bool per_quad = (b->shader->info.stage == MESA_SHADER_FRAGMENT ||
                    (vertex && d->slots && !spec)) &&
                   scalar_divergent(nir_get_scalar(coord, 2), 8) &&
                   !tex->instr.block->divergent;

   b->cursor = nir_before_instr(&tex->instr);
   unsigned u = tex->texture_index;
   unsigned base = SGX_K_TEXSTATE + SGX_K_TEXSTATE_N * u;
   bool fetch = tex->backend_flags & SGX_TEX_FETCH;
   int li = nir_tex_instr_src_index(tex, nir_tex_src_lod);
   nir_def *lvl = !spec && tex->op == nir_texop_txl && li >= 0 &&
                        ((so->npot & so->plane) >> u & 1)
                     ? nir_f2i32(b, tex->src[li].src.ssa)
                     : NULL;
   nir_def *words, *sl;

   if (spec) {
      const uint32_t *w = spec->tex[u];

      words = nir_imm_ivec4(b, w[0], w[1], w[2], w[3]);
      sl = nir_imm_ivec2(b, spec->array[u].stride, MAX2(spec->array[u].layers, 1));
   } else {
      words = lvl ? NULL
                  : nir_load_uniform(b, 4, 32, nir_imm_int(b, 0),
                                     .base = base + (fetch ? 4 : 0), .range = 4,
                                     .dest_type = nir_type_int32);
      sl = nir_load_uniform(b, 2, 32, nir_imm_int(b, 0), .base = base + 8, .range = 2,
                            .dest_type = nir_type_int32);
   }
   nir_def *z = nir_channel(b, coord, 2);
   nir_def *layer = array_layer(b, z, sl);
   /* (the plane of a tex_r32x4 unit's read: the driver's dep_plane used to
    * move the state it fills itself, and this one the program builds) */
   nir_def *plane = tex->backend_flags & SGX_TEX_PLANAR
                       ? nir_imm_int(b,
                                     tex->backend_flags >> SGX_TEX_PLANE_SHIFT & 3)
                       : NULL;

   nir_src_rewrite(&tex->src[ci].src, nir_trim_vector(b, coord, 2));
   tex->coord_components = 2;
   tex->is_array = false;
   if (!per_quad) {
      nir_tex_instr_add_src(tex, nir_tex_src_texture_handle,
                            layer_state(b, u, words, sl, layer, plane, lvl));
      return true;
   }

   nir_def *zq[4];

   if (!vertex)
      quad_values(b, z, zq);

   /* the four samples: the instruction itself the first, three clones put
    * after it, each in the shader before its sources change; their states
    * are built before the first */
   nir_def *lq[4], *st[4];
   nir_tex_instr *tq[4] = {tex};
   for (unsigned q = 0; q < 4; q++) {
      lq[q] = vertex ? nir_quad_broadcast(b, layer, nir_imm_int(b, q))
                     : array_layer(b, zq[q], sl);
      st[q] = layer_state(b, u, words, sl, lq[q], plane, lvl);
   }
   b->cursor = nir_after_instr(&tex->instr);
   for (unsigned q = 1; q < 4; q++) {
      tq[q] = nir_instr_as_tex(nir_instr_clone(b->shader, &tex->instr));
      nir_builder_instr_insert(b, &tq[q]->instr);
   }
   for (unsigned q = 0; q < 4; q++)
      nir_tex_instr_add_src(tq[q], nir_tex_src_texture_handle, st[q]);
   /* each pixel its own layer's: the fourth when none of the others is */
   nir_def *res = &tq[3]->def;
   for (int q = 2; q >= 0; q--)
      res = nir_bcsel(b, nir_ieq(b, layer, lq[q]), &tq[q]->def, res);
   nir_def_rewrite_uses_after(&tex->def, res);
   return true;
}

/* A USSE2 sample of a planar texel (RGBA32F, stored as two F32F32 planes: sgx544_tex_fmt.halves; no
 * four-channel F32 code is known): two samples, the second of the plane a plane stride on
 * (spec->array[u].plane), T2 moved in the state the compiler takes (the texture_handle source,
 * lower_tex_array's form; the unit's words when the sample has none yet), and R, G of the first with
 * R, G of the second.  After lower_tex_array, so an array's sample has its layer's state already.
 * Two reads for one, each the nearest texel (the TPU does not filter 0x1e, sgx544-a31.md "0x12 and
 * 0x1e return every bit"; NEAREST is all OpenGL ES 3.0 asks of RGBA32F), and of each only the first
 * two channels: the rest hold what was in the registers before. */
static bool
lower_tex_halves(nir_shader *nir, const struct sgx_usse2_spec *spec)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   struct util_dynarray texs;
   bool progress = false;

   util_dynarray_init(&texs, NULL);
   nir_foreach_block (block, impl) {
      nir_foreach_instr (instr, block) {
         if (instr->type != nir_instr_type_tex)
            continue;
         nir_tex_instr *tex = nir_instr_as_tex(instr);

         if (tex->texture_index < SGX_SPEC_TEX_UNITS && spec->array[tex->texture_index].plane &&
             !nir_tex_instr_is_query(tex) && tex->def.num_components == 4)
            util_dynarray_append(&texs, tex);
      }
   }
   util_dynarray_foreach (&texs, nir_tex_instr *, tp) {
      nir_tex_instr *tex = *tp;
      const unsigned u = tex->texture_index;
      nir_builder b = nir_builder_at(nir_before_instr(&tex->instr));
      int hi = nir_tex_instr_src_index(tex, nir_tex_src_texture_handle);
      nir_def *st = hi >= 0 ? tex->src[hi].src.ssa
                            : nir_imm_ivec4(&b, spec->tex[u][0], spec->tex[u][1], spec->tex[u][2],
                                            spec->tex[u][3]);
      nir_def *st1 = nir_vector_insert_imm(
         &b, st, nir_iadd_imm(&b, nir_channel(&b, st, 2), spec->array[u].plane), 2);

      b.cursor = nir_after_instr(&tex->instr);
      nir_tex_instr *t1 = nir_instr_as_tex(nir_instr_clone(nir, &tex->instr));

      nir_builder_instr_insert(&b, &t1->instr);
      if (hi >= 0)
         nir_src_rewrite(&t1->src[hi].src, st1);
      else
         nir_tex_instr_add_src(t1, nir_tex_src_texture_handle, st1);
      nir_def *res = nir_vec4(&b, nir_channel(&b, &tex->def, 0), nir_channel(&b, &tex->def, 1),
                              nir_channel(&b, &t1->def, 0), nir_channel(&b, &t1->def, 1));

      nir_def_rewrite_uses_after(&tex->def, res);
      progress = true;
   }
   util_dynarray_fini(&texs);
   return nir_progress(progress, impl, nir_metadata_control_flow);
}

/* fold_tex_sizes' state: the draw's specialization, and the units asked about */
struct tex_sizes_data {
   const struct sgx_usse2_spec *spec;
   uint32_t units;
};

/* A USSE2 program's texture sizes and level counts (SGX_K_SIZE and SGX_K_LEVELS, which textureSize,
 * texelFetch and the gradients' lowering read, and SGX_K_TEXSIZE, the width and height as floats) and
 * its samplers' LOD bias and clamps (SGX_K_LOD): it has no driver constants to load them from, and is
 * made for a draw, so they are the draw's as immediates. A size is 1 before its first draw */
static bool
fold_tex_sizes(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct tex_sizes_data *d = data;
   nir_def *v[4];

   if (in->intrinsic != nir_intrinsic_load_uniform || !nir_src_is_const(in->src[0]) ||
       in->def.num_components > ARRAY_SIZE(v))
      return false;
   const unsigned k = nir_intrinsic_base(in) + nir_src_as_uint(in->src[0]);
   const bool size = k >= SGX_K_SIZE && k < SGX_K_SIZE + 3 * SGX_K_SIZE_UNITS;
   const bool fsize = k >= SGX_K_TEXSIZE && k < SGX_K_TEXSIZE + 2 * SGX_K_TEXSIZE_UNITS;
   const bool lod = k >= SGX_K_LOD && k < SGX_K_LOD + SGX_SPEC_LOD_WORDS * SGX_K_LOD_UNITS;

   if (!size && !fsize && !lod && !(k >= SGX_K_LEVELS && k < SGX_K_LEVELS + SGX_K_SIZE_UNITS))
      return false;
   b->cursor = nir_before_instr(&in->instr);
   if (fsize || lod) {
      for (unsigned c = 0; c < in->def.num_components; c++) {
         const unsigned i = k + c - (fsize ? SGX_K_TEXSIZE : SGX_K_LOD);

         if (fsize) {
            d->units |= BITFIELD_BIT(i / 2);
            v[c] = nir_imm_float(b, MAX2(d->spec->tex_size[i / 2][i % 2], 1));
         } else {
            /* (in the key whole: spec_lod_words) */
            v[c] = nir_imm_float(
               b, d->spec->lod[i / SGX_SPEC_LOD_WORDS][i % SGX_SPEC_LOD_WORDS]);
         }
      }
      nir_def_replace(&in->def, nir_vec(b, v, in->def.num_components));
      return true;
   }
   for (unsigned c = 0; c < in->def.num_components; c++) {
      const unsigned u = size ? (k + c - SGX_K_SIZE) / 3 : k + c - SGX_K_LEVELS;
      const unsigned w = size ? (k + c - SGX_K_SIZE) % 3 : SGX_SPEC_SIZE_LEVELS;

      d->units |= BITFIELD_BIT(u);
      v[c] = nir_imm_int(b, MAX2(d->spec->tex_size[u][w], 1));
   }
   nir_def_replace(&in->def, nir_vec(b, v, in->def.num_components));
   return true;
}

/* A plane of a planar volume's read whose state the program built
 * (npot_levels, then sgx_lower_tex split it by plane): the state addresses
 * plane 0, so plane c moves on c plane strides (SGX_K_TEXSTATE + 8, the
 * driver's dep_plane for the states it fills). */
static bool
lower_plane_handle(nir_builder *b, nir_tex_instr *tex, void *data)
{
   int hi = nir_tex_instr_src_index(tex, nir_tex_src_texture_handle);
   unsigned plane = tex->backend_flags >> SGX_TEX_PLANE_SHIFT & 3;

   if (!(tex->backend_flags & SGX_TEX_PLANAR) || hi < 0 || !plane ||
       tex->sampler_dim != GLSL_SAMPLER_DIM_3D ||
       tex->texture_index >= SGX_K_SIZE_UNITS)
      return false;
   b->cursor = nir_before_instr(&tex->instr);
   nir_def *st = tex->src[hi].src.ssa;
   nir_def *ps = nir_load_uniform(
      b, 1, 32, nir_imm_int(b, 0),
      .base = SGX_K_TEXSTATE + SGX_K_TEXSTATE_N * tex->texture_index + 8,
      .range = 1, .dest_type = nir_type_int32);
   nir_def *t2 = nir_iadd(b, nir_channel(b, st, 2), nir_imul_imm(b, ps, plane));

   nir_src_rewrite(&tex->src[hi].src,
                   nir_vec4(b, nir_channel(b, st, 0), nir_channel(b, st, 1), t2,
                            nir_channel(b, st, 3)));
   return true;
}

/* A program's dependent samples read their texture state from 4 SA words
 * a block after its constants, a block for each way a unit is read, and a
 * planar (RG32 / RGBA32) unit's planes a block each: 8 RGBA32F vertex
 * textures want 32 blocks, all of SA (piglit bound-resource-limits).  Past
 * SGX_STATE_ROOM blocks the planar 2D samples build their state from the
 * unit's constants instead (SGX_K_TEXSTATE, as lower_tex_array does, plane c
 * one plane stride on: sgx_draw.c fill_consts) and take it in registers,
 * which costs a unit one block (the compiler's dep_states); constants that
 * don't fit in SA go to memory.  A program whose SA still runs past sa127
 * is compiled again with state_spill: its 3D and cube samples, and its
 * planar samples with explicit gradients, then take their state from the
 * constants too (dEQP-GLES3 texture.units.all_units, 16 units with some
 * planar).  A program that fits keeps its code. */
/* the varying-layout dump's switch (a probe tool, compile_shader) */
#define SGX_VARY_DUMP_ENV "SGX_VARY_DUMP"
/*
 * SGX_VS_PROBE=1 (a store) or 2 (a load, then a store): every USSE2 vertex program begins with a
 * probe of memory access from a vertex task, in a buffer of the context's own: a page of guard
 * words, the page the probe uses, a page of guard words. SGX_VS_PROBE=3: each vertex its own dword of
 * that page (gl_VertexID's): what a vertex program with a uniform named VS_PROBE_STORE_NAME writes to
 * its first varying is stored there too (the varyings have lost their own names by then), and an input
 * named VS_PROBE_LOAD_NAME reads it (mesa/tests/sgx_gl21_544.c vsmem).
 */
#define SGX_O1_PROBE_ENV    "SGX_O1_PROBE" /* hex: every pixel program also writes it to o1 */
#define SGX_VS_PROBE_ENV    "SGX_VS_PROBE"
#define VS_PROBE_PAGE_BYTES 0x1000u
#define VS_PROBE_BYTES      (3u * VS_PROBE_PAGE_BYTES)
#define VS_PROBE_DST_BYTES  VS_PROBE_PAGE_BYTES
#define VS_PROBE_SRC_BYTES  (VS_PROBE_PAGE_BYTES + VS_PROBE_PAGE_BYTES / 2u)
#define VS_PROBE_GUARD      0xa5a5a5a5u
#define VS_PROBE_LOADED     0x10ad5eedu /* what the CPU leaves for the load */
#define VS_PROBE_STORE_NAME "vsp_store"
#define VS_PROBE_LOAD_NAME  "vsp_load"
#define VS_PROBE_VERTS      512u /* the page's first half, under VS_PROBE_SRC_BYTES: a power of two */

static unsigned
vs_probe_mode(void)
{
   const char *v = getenv(SGX_VS_PROBE_ENV);

   return v ? (unsigned)atoi(v) : 0;
}

/* the address of the vertex's dword; a vertex past VS_PROBE_VERTS wraps, inside the page */
static nir_def *
vs_probe_addr(nir_builder *b, uint32_t va)
{
   nir_def *id = nir_iand_imm(b, nir_load_vertex_id(b), VS_PROBE_VERTS - 1);

   return nir_iadd_imm(b, nir_imul_imm(b, id, sizeof(uint32_t)), va);
}

/* SGX_VS_PROBE=3 (above), on the program's variables */
static void
vs_probe_each(nir_shader *nir, uint32_t va)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_builder b = nir_builder_create(impl);
   bool stores = false;

   nir_foreach_variable_with_modes (var, nir, nir_var_uniform)
      stores |= var->name && !strcmp(var->name, VS_PROBE_STORE_NAME);
   nir_foreach_block (block, impl) {
      nir_foreach_instr_safe (instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);

         if (in->intrinsic != nir_intrinsic_load_deref && in->intrinsic != nir_intrinsic_store_deref)
            continue;
         const nir_variable *var = nir_intrinsic_get_var(in, 0);

         if (!var)
            continue;
         if (in->intrinsic == nir_intrinsic_store_deref && var->data.mode == nir_var_shader_out &&
             stores && var->data.location == VARYING_SLOT_VAR0) {
            b.cursor = nir_after_instr(instr);
            nir_store_global(&b, nir_channel(&b, in->src[1].ssa, 0), vs_probe_addr(&b, va),
                             .align_mul = sizeof(uint32_t));
         } else if (in->intrinsic == nir_intrinsic_load_deref &&
                    var->data.mode == nir_var_shader_in && var->name &&
                    !strcmp(var->name, VS_PROBE_LOAD_NAME)) {
            b.cursor = nir_before_instr(instr);
            /* (st's attributes are vec4s: the word in the first component) */
            nir_def *word = nir_load_global(&b, 1, 32, vs_probe_addr(&b, va),
                                            .align_mul = sizeof(uint32_t));

            nir_def_replace(&in->def, nir_pad_vector_imm_int(&b, word, 0, in->def.num_components));
         }
      }
   }
}

void
sgx_vs_probe_init(struct sgx_context *ctx)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);

   if (!vs_probe_mode())
      return;
   simple_mtx_lock(&screen->lock);
   int e = sgxws_bo_alloc(screen->dev, &ctx->vs_probe_bo, SGXWS_MEM_VERTEX, VS_PROBE_BYTES,
                          VS_PROBE_PAGE_BYTES);
   simple_mtx_unlock(&screen->lock);
   if (e) {
      fprintf(stderr, SGX_VS_PROBE_ENV ": no buffer (%d)\n", e);
      return;
   }
   for (unsigned k = 0; k < VS_PROBE_BYTES / 4; k++)
      ctx->vs_probe_bo.map[k] = VS_PROBE_GUARD;
   ctx->vs_probe_bo.map[VS_PROBE_SRC_BYTES / 4] = VS_PROBE_LOADED;
   fprintf(stderr, SGX_VS_PROBE_ENV "=%u: buffer at 0x%08x\n", vs_probe_mode(), ctx->vs_probe_bo.va);
}

void
sgx_vs_probe_fini(struct sgx_context *ctx)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   unsigned changed = 0;

   if (!sgxws_bo_valid(&ctx->vs_probe_bo))
      return;
   for (unsigned k = 0; k < VS_PROBE_BYTES / 4; k++) {
      const uint32_t was = k == VS_PROBE_SRC_BYTES / 4 ? VS_PROBE_LOADED : VS_PROBE_GUARD;
      const uint32_t now = ctx->vs_probe_bo.map[k];

      if (now != was) {
         fprintf(stderr, SGX_VS_PROBE_ENV ": +0x%04x 0x%08x -> 0x%08x%s\n", k * 4, was, now,
                 k * 4 == VS_PROBE_DST_BYTES ? " (the store's dword)" : "");
         changed++;
      }
   }
   fprintf(stderr, SGX_VS_PROBE_ENV ": %u dwords changed\n", changed);
   simple_mtx_lock(&screen->lock);
   sgxws_bo_free(screen->dev, &ctx->vs_probe_bo);
   simple_mtx_unlock(&screen->lock);
}

/* SGX_DISCARD=0: the SGX544 compiles no fragment discard */
#define SGX_DISCARD_ENV "SGX_DISCARD"

/* (read once, and again after sgx_usse2_env_reset) */
static int usse2_discard_on = -1;

bool
sgx_usse2_discard_on(void)
{
   if (usse2_discard_on < 0) {
      const char *v = getenv(SGX_DISCARD_ENV);

      usse2_discard_on = !v || atoi(v) != 0;
   }
   return usse2_discard_on;
}

uint32_t sgx_usse2_env_gen;

void
sgx_usse2_env_reset(void)
{
   usse2_discard_on = -1;
   sgx_usse2_env_gen++;
}

/* SGX_PDS_MERGE=0: a plain texture2D(s, v) beside a dependent read (or several varyings) is a
 * dependent read too, as before pds_sample_merge (sgx_compiler.h) */
#define SGX_PDS_MERGE_ENV "SGX_PDS_MERGE"
#define SGX_PDS_TWO_ENV "SGX_PDS_TWO"
#define SGX_SEC_SA_WIDE_ENV "SGX_SEC_SA_WIDE" /* the secondary's sa values with salit (opts.sec_sa_wide) */
#define SGX_STATE_ROOM 16

static bool
state_from_consts(const nir_tex_instr *tex, bool spill)
{
   /* planar 2D, and with spill any 3D or cube */
   bool dim = (tex->sampler_dim == GLSL_SAMPLER_DIM_2D &&
               (tex->backend_flags & SGX_TEX_PLANAR)) ||
              (spill && (tex->sampler_dim == GLSL_SAMPLER_DIM_3D ||
                         tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE));

   return dim &&
          !tex->is_array && tex->texture_index < SGX_K_SIZE_UNITS &&
          nir_tex_instr_src_index(tex, nir_tex_src_texture_handle) < 0 &&
          (tex->op == nir_texop_tex || tex->op == nir_texop_txb ||
           tex->op == nir_texop_txl || (spill && tex->op == nir_texop_txd));
}

static bool
lower_tex_state_room(nir_shader *nir, bool spill)
{
   bool vertex = nir->info.stage == MESA_SHADER_VERTEX;
   /* the blocks: (unit, texelFetch, plane) of the dependent samples (a
    * vertex program's all, a fragment program's planar ones), and a unit's
    * one for those with their state in registers */
   BITSET_DECLARE(blocks, PIPE_MAX_SAMPLERS * 9) = {0};
   unsigned n = 0;

   nir_foreach_function_impl (impl, nir) {
      nir_foreach_block (block, impl) {
         nir_foreach_instr (instr, block) {
            if (instr->type != nir_instr_type_tex)
               continue;
            nir_tex_instr *tex = nir_instr_as_tex(instr);
            unsigned u = tex->texture_index, k;

            if (nir_tex_instr_is_query(tex) || u >= PIPE_MAX_SAMPLERS)
               continue;
            if (nir_tex_instr_src_index(tex, nir_tex_src_texture_handle) >= 0)
               k = u * 9 + 8;
            else if (vertex || (tex->backend_flags & SGX_TEX_PLANAR))
               k = u * 9 + !!(tex->backend_flags & SGX_TEX_FETCH) * 4 +
                   (tex->backend_flags >> SGX_TEX_PLANE_SHIFT & 3);
            else
               continue;
            if (!BITSET_TEST(blocks, k)) {
               BITSET_SET(blocks, k);
               n++;
            }
         }
      }
   }
   if (n <= SGX_STATE_ROOM && !spill)
      return false;

   nir_builder b;
   bool progress = false;

   nir_foreach_function_impl (impl, nir) {
      b = nir_builder_create(impl);
      nir_foreach_block (block, impl) {
         nir_foreach_instr (instr, block) {
            if (instr->type != nir_instr_type_tex)
               continue;
            nir_tex_instr *tex = nir_instr_as_tex(instr);

            if (!state_from_consts(tex, spill))
               continue;
            b.cursor = nir_before_instr(instr);
            unsigned base = SGX_K_TEXSTATE + SGX_K_TEXSTATE_N * tex->texture_index;
            bool fetch = tex->backend_flags & SGX_TEX_FETCH;
            nir_def *words = nir_load_uniform(&b, 4, 32, nir_imm_int(&b, 0),
                                              .base = base + (fetch ? 4 : 0),
                                              .range = 4,
                                              .dest_type = nir_type_int32);
            nir_def *sl = nir_load_uniform(&b, 2, 32, nir_imm_int(&b, 0),
                                           .base = base + 8, .range = 2,
                                           .dest_type = nir_type_int32);
            /* a cube's planes are a face set apart, not the view's 6 layers
             * (array_state's plane step) */
            if (tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE)
               sl = nir_vec2(&b, nir_channel(&b, sl, 0), nir_imm_int(&b, 1));
            nir_def *plane =
               nir_imm_int(&b, tex->backend_flags >> SGX_TEX_PLANE_SHIFT & 3);

            nir_tex_instr_add_src(tex, nir_tex_src_texture_handle,
                                  array_state(&b, words, sl, nir_imm_int(&b, 0), plane));
            progress = true;
         }
      }
      nir_progress(progress, impl, nir_metadata_control_flow);
   }
   return progress;
}

/* With SGX_DEBUG=notex3d a 3D texture is one texel (max_texture_3d_levels
 * = 1), kept as a 1x1 2D texture
 * (sgx_resource), which every (s, t, r) reads whatever the wrap and filter:
 * its samples become 2D ones at (s, t). Sizes and level counts keep the
 * volume's (lower_txs). */
static bool
lower_tex_3d(nir_builder *b, nir_instr *instr, void *data)
{
   if (instr->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *tex = nir_instr_as_tex(instr);

   if (tex->sampler_dim != GLSL_SAMPLER_DIM_3D || tex->op == nir_texop_txs ||
       tex->op == nir_texop_query_levels || tex->op == nir_texop_lod ||
       tex->op == nir_texop_texture_samples)
      return false;
   b->cursor = nir_before_instr(instr);
   for (unsigned i = 0; i < tex->num_srcs; i++) {
      switch (tex->src[i].src_type) {
      case nir_tex_src_coord:
      case nir_tex_src_ddx:
      case nir_tex_src_ddy:
      case nir_tex_src_offset:
         if (tex->src[i].src.ssa->num_components > 2)
            nir_src_rewrite(&tex->src[i].src,
                            nir_trim_vector(b, tex->src[i].src.ssa, 2));
         break;
      default:
         break;
      }
   }
   tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
   tex->coord_components = 2;
   return true;
}

/* textureSize (level 0) of a fragment program, which st's lowering of
 * rectangle lookups asks for (coords / textureSize): the size from driver
 * constants (SGX_K_TEXSIZE) the draw fills, as floats, where the program
 * converts it to float anyway.  With native integers (data), lower_txs_int. */
static bool
lower_txs(nir_builder *b, nir_instr *instr, void *data)
{
   if (instr->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *tex = nir_instr_as_tex(instr);
   int li = nir_tex_instr_src_index(tex, nir_tex_src_lod);

   if (tex->op == nir_texop_txs && *(const bool *)data)
      return lower_txs_int(b, tex);
   /* the view's level count, from the draw (SGX_K_LEVELS) */
   if (tex->op == nir_texop_query_levels && *(const bool *)data &&
       tex->texture_index < SGX_K_SIZE_UNITS) {
      b->cursor = nir_before_instr(instr);
      nir_def_replace(&tex->def,
                      nir_load_uniform(b, 1, 32, nir_imm_int(b, 0),
                                       .base = SGX_K_LEVELS + tex->texture_index,
                                       .range = 1, .dest_type = nir_type_int32));
      return true;
   }
   if (tex->op != nir_texop_txs || tex->def.num_components > 2 ||
       tex->texture_index >= SGX_K_TEXSIZE_UNITS ||
       (li >= 0 && (!nir_src_is_const(tex->src[li].src) ||
                    nir_src_as_uint(tex->src[li].src))))
      return false;
   b->cursor = nir_before_instr(instr);
   nir_def *f = nir_load_uniform(
      b, tex->def.num_components, 32, nir_imm_int(b, 0),
      .base = SGX_K_TEXSIZE + 2 * tex->texture_index,
      .range = tex->def.num_components, .dest_type = nir_type_float32);

   rewrite_int_as_float(b, &tex->def, f);
   nir_instr_remove(instr);
   return true;
}

/* gl_InstanceID of a vertex program: an instanced draw is one draw per
 * instance (sgx_draw_vbo), each with its instance number in a driver
 * constant: SGX_K_INSTANCE as a float, or with native integers (data)
 * SGX_K_INSTANCE_INT as an integer */
static bool
lower_instance_id(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   if (in->intrinsic != nir_intrinsic_load_instance_id)
      return false;
   b->cursor = nir_before_instr(&in->instr);
   if (*(const bool *)data) {
      nir_def_replace(&in->def,
                      nir_load_uniform(b, 1, 32, nir_imm_int(b, 0),
                                       .base = SGX_K_INSTANCE_INT, .range = 1,
                                       .dest_type = nir_type_int32));
      return true;
   }
   nir_def *f =
      nir_load_uniform(b, 1, 32, nir_imm_int(b, 0), .base = SGX_K_INSTANCE,
                       .range = 1, .dest_type = nir_type_float32);

   rewrite_int_as_float(b, &in->def, f);
   nir_instr_remove(&in->instr);
   return true;
}

/* The vertex inputs (bit: attribute slot) only the flat outputs read.  The
 * PDS iterates a texcoord set flat in name only (DOUTI b25-26 does nothing
 * there, docs/GL3.md "Flat varyings"), so the draw gives each primitive's
 * vertices its provoking vertex's values of these inputs (sgx_draw.c
 * flat_draw), and every vertex then computes that vertex's flat outputs.
 * 0 when no flat output reads an input, or one shares an input with
 * another output or the position (copy_flat_inputs).  Conservative: a value
 * takes every input it is computed from, a local variable every value
 * stored in it, and any if's condition counts for everything after it. */
struct src_dep {
   const uint32_t *dep;
   uint32_t m;
};

static bool
src_dep_or(nir_src *src, void *data)
{
   struct src_dep *sd = data;

   sd->m |= sd->dep[src->ssa->index];
   return true;
}

/* Desktop GL's built-in varyings (colors, back colors, fog, texture
 * coordinates; also st's fixed-function shaders and GLES1 translation layers)
 * are in the legacy slots, which the compiler doesn't assign: move them to VAR
 * slots the program's own varyings leave free, each built-in its own whether
 * this stage has it or not, so that two stages with the same varyings (a linked
 * program's) place them alike; named after the built-in, so that a vertex
 * shader compiled to its fragment shader's sets finds them anyway. st's
 * two-sided color reads the back colors in the fragment shader. */
#define SGX_LEGACY_NAME "sgx_legacy"

static const gl_varying_slot legacy_slots[] = {
   VARYING_SLOT_COL0, VARYING_SLOT_COL1, VARYING_SLOT_BFC0,
   VARYING_SLOT_BFC1, VARYING_SLOT_FOGC, VARYING_SLOT_TEX0,
   VARYING_SLOT_TEX1, VARYING_SLOT_TEX2, VARYING_SLOT_TEX3,
   VARYING_SLOT_TEX4, VARYING_SLOT_TEX5, VARYING_SLOT_TEX6,
   VARYING_SLOT_TEX7,
   /* GLSL 1.30's gl_ClipDistance as the fragment shader reads it (planes 0-3,
    * 4-7): the vertex program's distances go to the TA (emit_clip_distance),
    * not to a set, so it writes them again here (copy_clip_distances) */
   VARYING_SLOT_CLIP_DIST0, VARYING_SLOT_CLIP_DIST1,
   /* gl_PrimitiveID: a geometry shader's output, else add_primitive_id's */
   VARYING_SLOT_PRIMITIVE_ID,
};
#define SGX_LEGACY_CLIP   13 /* legacy_slots' CLIP_DIST0 */
#define SGX_LEGACY_PRIMID 15 /* legacy_slots' PRIMITIVE_ID */

/* The fragment shader's input of the slot says flat (assign_varyings'
 * name for it).  Not the vertex output: a GLSL one carries no
 * interpolation, and a TGSI one (u_blitter's, st's) reads flat */
static bool
out_flat(const nir_variable *var, const struct sgx_varyings *fs_vary)
{
   unsigned slot = var->data.location - VARYING_SLOT_VAR0,
            frac = var->data.location_frac;
   char name[32] = "";

   /* (a built-in by the name remap_legacy_varyings gives it) */
   for (unsigned i = 0; i < ARRAY_SIZE(legacy_slots); i++)
      if (var->data.location == (int)legacy_slots[i])
         snprintf(name, sizeof(name), SGX_LEGACY_NAME "%u", i);
   if (!name[0] && var->data.location < VARYING_SLOT_VAR0)
      return false;
   if (!name[0])
      snprintf(name, sizeof(name), frac ? "sgx_v%u_%u" : "sgx_v%u", slot,
               frac);
   /* (one in memory reads the provoking vertex's record itself) */
   for (unsigned i = 0; fs_vary && i < fs_vary->n; i++)
      if (!strcmp(fs_vary->v[i].name, name))
         return fs_vary->v[i].flat && !fs_vary->v[i].mem;
   return false;
}

/* the flat primary color the TA's color source iterates flat itself
 * (assign_varyings_pass, sgx_varyings.color) */
static bool
out_color(const nir_variable *var, const struct sgx_varyings *fs_vary)
{
   return fs_vary && fs_vary->color &&
          var->data.location == VARYING_SLOT_COL0;
}

/* the inputs the flat outputs read (*flat) and those the others and the
 * position read (*smooth); false when it can't tell.  skip_color: the
 * color source's output counts in neither.  pos: the position instead of
 * the flat outputs in *flat */
static bool
out_picked(const nir_variable *var, const struct sgx_varyings *fs_vary, bool pos)
{
   return pos ? var->data.location == VARYING_SLOT_POS : out_flat(var, fs_vary);
}

static bool
flat_deps(nir_shader *nir, const struct sgx_varyings *fs_vary,
          bool skip_color, bool pos, uint32_t *flat_out, uint32_t *smooth_out)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   bool any = false;

   *flat_out = *smooth_out = 0;
   nir_foreach_shader_out_variable (var, nir)
      any |= out_picked(var, fs_vary, pos) && !(skip_color && out_color(var, fs_vary));
   if (!any || !impl)
      return false;
   nir_index_ssa_defs(impl);

   void *mem = ralloc_context(NULL);
   uint32_t *dep = rzalloc_array(mem, uint32_t, impl->ssa_alloc);
   struct hash_table *local = _mesa_pointer_hash_table_create(mem);
   uint32_t cf = 0, flat = 0, smooth = 0;
   bool progress = true, bail = false;

   for (unsigned pass = 0; progress && !bail && pass < 16; pass++) {
      progress = false;
      nir_foreach_block (block, impl) {
         nir_if *nif = nir_block_get_following_if(block);

         nir_foreach_instr (instr, block) {
            uint32_t m = instr->type == nir_instr_type_phi ? cf : 0;

            if (instr->type == nir_instr_type_intrinsic) {
               nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);

               if (in->intrinsic == nir_intrinsic_copy_deref) {
                  bail = true;
                  break;
               }
               if (in->intrinsic == nir_intrinsic_load_deref ||
                   in->intrinsic == nir_intrinsic_store_deref) {
                  nir_deref_instr *d = nir_src_as_deref(in->src[0]);
                  nir_variable *var = nir_deref_instr_get_variable(d);

                  if (!var) {
                     bail = true;
                     break;
                  }
                  /* (an array index's inputs: the deref's own sources) */
                  m |= dep[d->def.index];
                  if (in->intrinsic == nir_intrinsic_load_deref) {
                     if (var->data.mode == nir_var_shader_in) {
                        unsigned n = glsl_count_attribute_slots(var->type, true);

                        m |= BITFIELD_RANGE(var->data.driver_location, n);
                     } else if (var->data.mode != nir_var_uniform &&
                                var->data.mode != nir_var_mem_ubo) {
                        struct hash_entry *e = _mesa_hash_table_search(local, var);

                        m |= e ? (uint32_t)(uintptr_t)e->data : 0;
                     }
                  } else {
                     m |= dep[in->src[1].ssa->index] | cf;
                     if (var->data.mode == nir_var_shader_out) {
                        if (skip_color && out_color(var, fs_vary))
                           ;
                        else if (out_picked(var, fs_vary, pos))
                           flat |= m;
                        else
                           smooth |= m;
                     } else {
                        struct hash_entry *e = _mesa_hash_table_search(local, var);
                        uint32_t old = e ? (uint32_t)(uintptr_t)e->data : 0;

                        if ((old | m) != old) {
                           _mesa_hash_table_insert(local, var,
                                                   (void *)(uintptr_t)(old | m));
                           progress = true;
                        }
                     }
                     continue;
                  }
               } else {
                  for (unsigned i = 0; i < nir_intrinsic_infos[in->intrinsic].num_srcs; i++)
                     m |= dep[in->src[i].ssa->index];
               }
            } else if (instr->type == nir_instr_type_phi) {
               nir_foreach_phi_src (ps, nir_instr_as_phi(instr))
                  m |= dep[ps->src.ssa->index];
            } else {
               struct src_dep sd = {dep, 0};

               nir_foreach_src(instr, src_dep_or, &sd);
               m |= sd.m;
            }
            nir_def *def = nir_instr_def(instr);

            if (def && (dep[def->index] | m) != dep[def->index]) {
               dep[def->index] |= m;
               progress = true;
            }
         }
         if (bail)
            break;
         if (nif && (cf | dep[nif->condition.ssa->index]) != cf) {
            cf |= dep[nif->condition.ssa->index];
            progress = true;
         }
      }
   }
   ralloc_free(mem);
   *flat_out = flat;
   *smooth_out = smooth;
   return !bail && !progress;
}

static uint32_t
flat_only_inputs(nir_shader *nir, const struct sgx_varyings *fs_vary)
{
   uint32_t flat, smooth;

   if (!flat_deps(nir, fs_vary, false, false, &flat, &smooth) || (flat & smooth))
      return 0;
   return flat;
}

/* A vertex program whose flat outputs share inputs with the others or the
 * position (GL3.md "Flat varyings", step 2): the program goes twice, the
 * second copy reading copies of the inputs its flat outputs read (new
 * attribute slots, which the draw fetches from each primitive's provoking
 * vertex: sgx_pipe_shader.flat_copy, flat_draw) and storing only those
 * outputs, which the first copy no longer stores.  Not the color source's
 * output, flat already.  A mixed shader's draws pay the second copy and the
 * CPU gather, where a flat value that doesn't vary per primitive was
 * already right (SGX_DEBUG=noflatmixed: interpolated, as 0.2.x did).  Returns the copies' slots (flat_inputs), 0 when
 * it doesn't apply or fit 16 slots; vtx_fmt (zero-copy) gets the copies'
 * formats. */
/* The program run twice, the second copy reading copies of the inputs in
 * read (new attribute slots after the shader's own, from loc and slot:
 * sgx_pipe_shader.flat_copy, which the draw fetches from another vertex of
 * the primitive) and locals of its own.  first: the first copy's
 * instructions.  Returns the copies' slots; vtx_fmt (zero-copy) gets their
 * formats */
static uint32_t
clone_reading_copies(nir_shader *nir, nir_function_impl *impl, uint32_t read,
                     unsigned loc, unsigned slot, struct sgx_pipe_shader *so,
                     uint8_t *vtx_fmt, struct set *first, void *mem)
{
   struct hash_table *in_copy = _mesa_pointer_hash_table_create(mem);
   struct hash_table *remap = _mesa_pointer_hash_table_create(mem);
   uint32_t copies = 0;

   nir_foreach_shader_in_variable_safe (var, nir) {
      unsigned k = glsl_count_attribute_slots(var->type, true);

      if (!(BITFIELD_RANGE(var->data.driver_location, k) & read))
         continue;
      nir_variable *c = nir_variable_create(nir, nir_var_shader_in, var->type,
                                            NULL);

      c->data = var->data;
      c->data.location = loc;
      c->data.driver_location = slot;
      nir_variable_set_namef(nir, c, "sgx_flat%u", slot);
      nir->info.inputs_read |= BITFIELD64_RANGE(loc, k);
      for (unsigned j = 0; j < k; j++) {
         so->flat_copy[slot + j] = var->data.driver_location + j + 1;
         if (vtx_fmt)
            vtx_fmt[slot + j] = vtx_fmt[var->data.driver_location + j];
      }
      copies |= BITFIELD_RANGE(slot, k);
      _mesa_hash_table_insert(in_copy, var, c);
      loc += k;
      slot += k;
   }
   /* the second copy's own locals */
   nir_foreach_function_temp_variable (var, impl)
      _mesa_hash_table_insert(remap, var, NULL);
   hash_table_foreach (remap, e)
      e->data = nir_local_variable_create(impl, ((nir_variable *)e->key)->type,
                                          ((nir_variable *)e->key)->name);
   nir_foreach_block (block, impl) {
      nir_foreach_instr (instr, block)
         _mesa_set_add(first, instr);
   }

   nir_cf_list body, second;

   nir_cf_extract(&body, nir_before_impl(impl), nir_after_impl(impl));
   nir_cf_list_clone(&second, &body, &impl->cf_node, remap);
   nir_cf_reinsert(&body, nir_after_impl(impl));
   nir_cf_reinsert(&second, nir_after_impl(impl));

   nir_foreach_block (block, impl) {
      nir_foreach_instr (instr, block) {
         if (instr->type != nir_instr_type_deref || _mesa_set_search(first, instr))
            continue;
         nir_deref_instr *d = nir_instr_as_deref(instr);
         struct hash_entry *e = d->deref_type == nir_deref_type_var
                                   ? _mesa_hash_table_search(in_copy, d->var)
                                   : NULL;

         if (e)
            d->var = e->data;
      }
   }
   return copies;
}

/* the slots after the shader's own inputs (*loc, *slot) and how many the
 * inputs in read take; false where copies can't go: globals would carry
 * the first copy's stores into the second */
static bool
copy_room(nir_shader *nir, uint32_t read, unsigned *loc, unsigned *slot,
          unsigned *n)
{
   *loc = VERT_ATTRIB_GENERIC0;
   *slot = *n = 0;
   nir_foreach_variable_with_modes (var, nir, nir_var_shader_temp) {
      (void)var;
      return false;
   }
   nir_foreach_shader_in_variable (var, nir) {
      unsigned k = glsl_count_attribute_slots(var->type, true);

      *loc = MAX2(*loc, var->data.location + k);
      if (var->name)
         *slot = MAX2(*slot, var->data.driver_location + k);
      if (BITFIELD_RANGE(var->data.driver_location, k) & read)
         *n += k;
   }
   return *n && *slot + *n <= 16;
}

static uint32_t
copy_flat_inputs(nir_shader *nir, const struct sgx_varyings *fs_vary,
                 struct sgx_pipe_shader *so, uint8_t *vtx_fmt)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   uint32_t flat, smooth, copies;
   unsigned loc, slot, n;

   if (!impl || exec_list_length(&nir->functions) != 1 ||
       !flat_deps(nir, fs_vary, true, false, &flat, &smooth) || !flat ||
       !(flat & smooth) || !copy_room(nir, flat, &loc, &slot, &n))
      return 0;

   void *mem = ralloc_context(NULL);
   struct set *first = _mesa_pointer_set_create(mem);

   copies = clone_reading_copies(nir, impl, flat, loc, slot, so, vtx_fmt, first, mem);
   nir_foreach_block (block, impl) {
      nir_foreach_instr_safe (instr, block) {
         if (instr->type != nir_instr_type_intrinsic ||
             nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_store_deref)
            continue;
         nir_variable *var = nir_intrinsic_get_var(nir_instr_as_intrinsic(instr), 0);

         if (!var || var->data.mode != nir_var_shader_out)
            continue;
         bool copied = out_flat(var, fs_vary) && !out_color(var, fs_vary);

         if (copied == !!_mesa_set_search(first, instr))
            nir_instr_remove(instr);
      }
   }
   nir_progress(true, impl, nir_metadata_none);
   ralloc_free(mem);
   NIR_PASS(_, nir, nir_opt_dce);
   NIR_PASS(_, nir, nir_opt_dead_cf);
   return copies;
}

/* A line draw's program knowing its line's other end (lower_line_clamp's
 * exact form, sgx_nir.c): the program goes twice, the second copy reading
 * copies of the inputs the position reads, which the draw fetches from the
 * line's other vertex (flat_draw, sgx_pipe_shader.line_ends), and keeping
 * only its position.  Then the line's minor axis is the one its window
 * delta is the smaller in, and a minor coordinate in [0, 0.5) is reflected
 * to 1 - v: the line in row or column 0 still, its pixels' diamonds as wide
 * as before, where the hardware drops it whole; its major coordinates as
 * they are.  k: the NDC of window 0 and 0.5 on x, then y (SGX_K_LINE,
 * fill_consts).  gl_VertexID's input is copied as any other: the draw
 * gathers it at the other vertex's index.  Returns the copies' slots, 0
 * where it can't: more than 16 slots */
static uint32_t
copy_line_inputs(nir_shader *nir, struct sgx_pipe_shader *so, uint8_t *vtx_fmt,
                 unsigned k)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_variable *pos = NULL;
   uint32_t read, other_read, copies;
   unsigned loc, slot, n;

   nir_foreach_shader_out_variable (var, nir)
      if (var->data.location == VARYING_SLOT_POS)
         pos = var;
   if (!impl || exec_list_length(&nir->functions) != 1 || !pos ||
       pos->type != glsl_vec4_type() ||
       !flat_deps(nir, NULL, false, true, &read, &other_read) ||
       !copy_room(nir, read, &loc, &slot, &n))
      return 0;

   void *mem = ralloc_context(NULL);
   struct set *first = _mesa_pointer_set_create(mem);
   nir_variable *mine = nir_local_variable_create(impl, pos->type, "sgx_line_pos");
   nir_variable *other = nir_local_variable_create(impl, pos->type, "sgx_line_other");

   copies = clone_reading_copies(nir, impl, read, loc, slot, so, vtx_fmt, first, mem);
   /* each copy's position into a local; the second copy's other outputs
    * gone */
   nir_foreach_block (block, impl) {
      nir_foreach_instr_safe (instr, block) {
         bool in_first = _mesa_set_search(first, instr);

         if (instr->type == nir_instr_type_deref) {
            nir_deref_instr *d = nir_instr_as_deref(instr);

            if (d->deref_type == nir_deref_type_var && d->var == pos) {
               d->var = in_first ? mine : other;
               d->modes = nir_var_function_temp;
            } else if (d->deref_type != nir_deref_type_var &&
                       d->deref_type != nir_deref_type_cast) {
               d->modes = nir_deref_instr_parent(d)->modes;
            }
            continue;
         }
         if (in_first || instr->type != nir_instr_type_intrinsic ||
             nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_store_deref)
            continue;
         nir_variable *var = nir_intrinsic_get_var(nir_instr_as_intrinsic(instr), 0);

         if (var && var->data.mode == nir_var_shader_out)
            nir_instr_remove(instr);
      }
   }

   nir_builder b = nir_builder_at(nir_after_impl(impl));
   nir_def *p = nir_load_var(&b, mine), *o = nir_load_var(&b, other), *c[4], *kk[4];

   for (unsigned i = 0; i < 4; i++) {
      c[i] = nir_channel(&b, p, i);
      kk[i] = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 0), .base = k + i,
                               .range = 1, .dest_type = nir_type_float32);
   }
   nir_def *ow = nir_channel(&b, o, 3), *zero = nir_imm_float(&b, 0.0f);
   /* (both ends in front: a line crossing w = 0 is clipped first) */
   nir_def *front = nir_iand(&b, nir_flt(&b, zero, c[3]), nir_flt(&b, zero, ow));
   /* the window deltas, in NDC over each axis' (k1 - k0), half a pixel */
   nir_def *dx = nir_fsub(&b, nir_fdiv(&b, c[0], c[3]),
                          nir_fdiv(&b, nir_channel(&b, o, 0), ow));
   nir_def *dy = nir_fsub(&b, nir_fdiv(&b, c[1], c[3]),
                          nir_fdiv(&b, nir_channel(&b, o, 1), ow));
   nir_def *wx = nir_fmul(&b, nir_fabs(&b, dx), nir_fabs(&b, nir_fsub(&b, kk[3], kk[2])));
   nir_def *wy = nir_fmul(&b, nir_fabs(&b, dy), nir_fabs(&b, nir_fsub(&b, kk[1], kk[0])));
   /* a diagonal (a tie) has no minor axis and draws as it is (glcts
    * KHR-GL30.clip_distance.functional's, corner to corner) */
   nir_def *major[2] = {nir_flt(&b, wy, wx), nir_flt(&b, wx, wy)};

   for (unsigned a = 0; a < 2; a++) {
      nir_def *lo = nir_fmul(&b, kk[2 * a], c[3]), *hi = nir_fmul(&b, kk[2 * a + 1], c[3]);
      /* between them, either way round (a flipped y) */
      nir_def *in_strip =
         nir_fge(&b, nir_fmul(&b, nir_fsub(&b, c[a], lo), nir_fsub(&b, hi, c[a])), zero);
      nir_def *minor = major[!a];

      c[a] = nir_bcsel(&b, nir_iand(&b, nir_iand(&b, in_strip, minor), front),
                       nir_fsub(&b, nir_fmul_imm(&b, hi, 2.0), c[a]), c[a]);
   }
   nir_store_var(&b, pos, nir_vec(&b, c, 4), 0xf);
   nir_progress(true, impl, nir_metadata_none);
   ralloc_free(mem);
   NIR_PASS(_, nir, nir_opt_dce);
   NIR_PASS(_, nir, nir_opt_dead_cf);
   return copies;
}

/* gl_VertexID of a vertex program (docs/GL3.md, "Crossing the
 * driver/compiler line"): not the PDS's in0, as the draw rebases or expands
 * the indices it gathers, but an extra vertex input the draw fills with the
 * vertex's own index into the buffers, the base vertex included
 * (sgx_draw.c fetch_vertex), in the attribute slot after the shader's own */
/* a vertex input the draw fills, in the attribute slot after the shader's own */
nir_variable *
add_vertex_input(nir_shader *nir, const struct glsl_type *type, const char *name)
{
   unsigned loc = VERT_ATTRIB_GENERIC0, slot = 0;

   nir_foreach_shader_in_variable (var, nir) {
      const unsigned slots = glsl_count_attribute_slots(var->type, true);

      loc = MAX2(loc, var->data.location + slots);
      if (var->name)
         slot = MAX2(slot, var->data.driver_location + slots);
   }
   nir_variable *v = nir_variable_create(nir, nir_var_shader_in, type, name);

   v->data.location = loc;
   v->data.driver_location = slot;
   nir->info.inputs_read |= BITFIELD64_BIT(loc);
   return v;
}

struct vertex_id_data {
   nir_variable *var;
   bool ints;
   nir_variable *instance; /* USSE2: gl_InstanceID, an input as well */
};

static bool
lower_vertex_id(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct vertex_id_data *d = data;

   if (in->intrinsic != nir_intrinsic_load_vertex_id)
      return false;
   if (!d->var) {
      d->var = add_vertex_input(b->shader, d->ints ? glsl_int_type() : glsl_float_type(),
                                "sgx_vertex_id");
   }
   b->cursor = nir_before_instr(&in->instr);
   nir_def *v = nir_load_var(b, d->var);

   if (d->ints) {
      nir_def_replace(&in->def, v);
      return true;
   }
   rewrite_int_as_float(b, &in->def, v);
   nir_instr_remove(&in->instr);
   return true;
}

/* gl_InstanceID of a USSE2 vertex program: one more input the draw fills, as gl_VertexID, and not
 * a constant: its constants are patched into the program, which would be made again for every
 * instance */
static bool
lower_instance_id_input(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct vertex_id_data *d = data;

   if (in->intrinsic != nir_intrinsic_load_instance_id)
      return false;
   if (!d->instance)
      d->instance = add_vertex_input(b->shader, d->ints ? glsl_int_type() : glsl_float_type(),
                                     "sgx_instance_id");
   b->cursor = nir_before_instr(&in->instr);
   nir_def *v = nir_load_var(b, d->instance);

   if (d->ints) {
      nir_def_replace(&in->def, v);
   } else {
      rewrite_int_as_float(b, &in->def, v);
      nir_instr_remove(&in->instr);
   }
   return true;
}

/* The fragment shader's gl_PrimitiveID with no geometry shader to write it
 * (none, or not a copy program's): an input of the vertex program's own,
 * in the slot after the rest, copied to the output.  Only that flat output
 * reads it, so the draw goes as flat_draw, which fills it with each
 * primitive's number.  NULL when there is none */
static nir_variable *
add_primitive_id(nir_shader *nir, const struct sgx_varyings *fs_vary, bool ints)
{
   char name[32];
   bool read = false;

   snprintf(name, sizeof(name), SGX_LEGACY_NAME "%u", SGX_LEGACY_PRIMID);
   for (unsigned i = 0; fs_vary && i < fs_vary->n; i++)
      read |= !strcmp(fs_vary->v[i].name, name);
   nir_foreach_shader_out_variable (var, nir)
      read &= var->data.location != VARYING_SLOT_PRIMITIVE_ID;
   if (!read)
      return NULL;

   unsigned loc = VERT_ATTRIB_GENERIC0, slot = 0;

   nir_foreach_shader_in_variable (var, nir) {
      loc = MAX2(
         loc, var->data.location + glsl_count_attribute_slots(var->type, true));
      if (var->name)
         slot = MAX2(slot, var->data.driver_location +
                              glsl_count_attribute_slots(var->type, true));
   }
   nir_variable *in = nir_variable_create(
      nir, nir_var_shader_in, ints ? glsl_int_type() : glsl_float_type(),
      "sgx_primid");
   in->data.location = loc;
   in->data.driver_location = slot;
   nir->info.inputs_read |= BITFIELD64_BIT(loc);

   nir_variable *out = nir_variable_create(nir, nir_var_shader_out,
                                           glsl_int_type(), "gl_PrimitiveID");
   out->data.location = VARYING_SLOT_PRIMITIVE_ID;
   out->data.interpolation = INTERP_MODE_FLAT;
   nir->info.outputs_written |= BITFIELD64_BIT(VARYING_SLOT_PRIMITIVE_ID);

   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_builder b = nir_builder_at(nir_after_impl(impl));

   nir_store_var(&b, out, nir_load_var(&b, in), 1);
   nir_progress(true, impl, nir_metadata_control_flow);
   return in;
}

/*
 * varying -> set location - VAR0, the same on both sides.  Entries are named
 * the way the compiler looks varyings up (sgx_nir.c var_names): st names a
 * packed varying "packed:a,b", one name per varying it holds.
 */
/* where remap_legacy_varyings put a vertex output's built-in slot loc (loc
 * itself when it isn't one, or wasn't moved) */
static unsigned
legacy_location(const nir_shader *nir, unsigned loc)
{
   for (unsigned i = 0; i < ARRAY_SIZE(legacy_slots); i++) {
      char name[32];

      if (loc != legacy_slots[i] || i == SGX_LEGACY_CLIP ||
          i == SGX_LEGACY_CLIP + 1)
         continue;
      snprintf(name, sizeof(name), SGX_LEGACY_NAME "%u", i);
      nir_foreach_shader_out_variable (var, nir) {
         if (var->name && !strcmp(var->name, name))
            return var->data.location;
      }
   }
   return loc;
}

/* A clip distance deref: its variable, the vec4 it names (the variable's
 * plane set, CLIP_DIST0 or 1, plus an array index: idx NULL when constant)
 * and the component deref under it, if any. False: not a clip distance */
static bool
clip_deref(nir_deref_instr *d, nir_variable_mode mode, nir_variable **var,
           unsigned *vec, nir_def **idx, nir_deref_instr **comp)
{
   *comp = NULL;
   *idx = NULL;
   *vec = 0;
   if (d->deref_type == nir_deref_type_array &&
       glsl_type_is_vector_or_scalar(nir_deref_instr_parent(d)->type)) {
      *comp = d;
      d = nir_deref_instr_parent(d);
   }
   if (d->deref_type == nir_deref_type_array) {
      if (nir_src_is_const(d->arr.index))
         *vec = nir_src_as_uint(d->arr.index);
      else
         *idx = d->arr.index.ssa;
      d = nir_deref_instr_parent(d);
   }
   if (d->deref_type != nir_deref_type_var || !(d->var->data.mode & mode) ||
       (d->var->data.location != VARYING_SLOT_CLIP_DIST0 &&
        d->var->data.location != VARYING_SLOT_CLIP_DIST1))
      return false;
   *var = d->var;
   *vec += d->var->data.location - VARYING_SLOT_CLIP_DIST0;
   return *vec < 2;
}

/* The fragment shader's gl_ClipDistance (vec4 or vec4[2] by then,
 * nir_lower_clip_cull_distance_to_vec4s) as a vec4 input per plane set at
 * CLIP_DIST0 and 1, for remap_legacy_varyings to place */
static void
split_clip_inputs(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_variable *in[2] = {NULL, NULL};
   bool need[2] = {false, false};

   nir_foreach_shader_in_variable (var, nir) {
      if (var->data.location != VARYING_SLOT_CLIP_DIST0 &&
          var->data.location != VARYING_SLOT_CLIP_DIST1)
         continue;
      unsigned n = glsl_type_is_array(var->type) ? glsl_get_length(var->type)
                                                 : 1;
      for (unsigned k = var->data.location - VARYING_SLOT_CLIP_DIST0;
           k < 2 && n; k++, n--)
         need[k] = true;
   }
   if (!need[0] && !need[1])
      return;
   for (unsigned h = 0; h < 2; h++) {
      if (!need[h])
         continue;
      in[h] = nir_variable_create(nir, nir_var_shader_in, glsl_vec4_type(),
                                  h ? "sgx_clipdist1" : "sgx_clipdist0");
      in[h]->data.location = VARYING_SLOT_CLIP_DIST0 + h;
      in[h]->data.interpolation = INTERP_MODE_SMOOTH;
   }
   nir_builder b = nir_builder_create(impl);
   nir_foreach_block (block, impl) {
      nir_foreach_instr_safe (instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *ld = nir_instr_as_intrinsic(instr);
         nir_variable *var;
         nir_deref_instr *comp;
         nir_def *idx;
         unsigned vec;

         if (ld->intrinsic != nir_intrinsic_load_deref ||
             !clip_deref(nir_src_as_deref(ld->src[0]), nir_var_shader_in,
                         &var, &vec, &idx, &comp) ||
             var == in[0] || var == in[1])
            continue;
         b.cursor = nir_before_instr(instr);
         /* (an index past the array reads planes 0-3, undefined in GLSL) */
         nir_def *v = nir_load_var(&b, in[vec] ? in[vec] : in[!vec]);
         if (idx && vec == 0 && in[1])
            v = nir_bcsel(&b, nir_ieq_imm(&b, idx, 0), v,
                          nir_load_var(&b, in[1]));
         if (comp)
            v = nir_vector_extract(&b, v, comp->arr.index.ssa);
         nir_def_replace(&ld->def, v);
      }
   }
   nir_foreach_shader_in_variable (var, nir) {
      if (var != in[0] && var != in[1] &&
          (var->data.location == VARYING_SLOT_CLIP_DIST0 ||
           var->data.location == VARYING_SLOT_CLIP_DIST1))
         var->data.mode = nir_var_shader_temp;
   }
   nir_fixup_deref_modes(nir);
   nir_progress(true, impl, nir_metadata_none);
   NIR_PASS(_, nir, nir_opt_dce);
   NIR_PASS(_, nir, nir_remove_dead_variables, nir_var_shader_temp, NULL);
}

/* Each store of a clip distance stored again in out[set], the vertex shader's
 * copies of them for a fragment shader that reads gl_ClipDistance */
static void
copy_clip_distances(nir_shader *nir, nir_variable *out[2])
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_builder b = nir_builder_create(impl);

   nir_foreach_block (block, impl) {
      nir_foreach_instr_safe (instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *st = nir_instr_as_intrinsic(instr);
         nir_variable *var;
         nir_deref_instr *comp;
         nir_def *idx;
         unsigned vec;

         if (st->intrinsic != nir_intrinsic_store_deref ||
             !clip_deref(nir_src_as_deref(st->src[0]), nir_var_shader_out,
                         &var, &vec, &idx, &comp) ||
             var == out[0] || var == out[1])
            continue;
         b.cursor = nir_after_instr(instr);
         for (unsigned h = 0; h < 2; h++) {
            if (!out[h] || (!idx && h != vec))
               continue;
            if (idx)
               nir_push_if(&b, nir_ieq_imm(&b, idx, h - vec));
            nir_deref_instr *d = nir_build_deref_var(&b, out[h]);
            if (comp)
               d = nir_build_deref_array(&b, d, comp->arr.index.ssa);
            nir_store_deref(&b, d, st->src[1].ssa,
                            nir_intrinsic_write_mask(st));
            if (idx)
               nir_pop_if(&b, NULL);
         }
      }
   }
   nir_progress(true, impl, nir_metadata_none);
}

/* fs_vary: the fragment shader's sets, for a vertex shader compiled to them */
static void
remap_legacy_varyings(nir_shader *nir, const struct sgx_varyings *fs_vary)
{
   const gl_varying_slot *map = legacy_slots;
   nir_variable_mode mode = nir->info.stage == MESA_SHADER_VERTEX
                               ? nir_var_shader_out
                               : nir_var_shader_in;
   int slot[ARRAY_SIZE(legacy_slots)];
   uint32_t used = 0; /* VAR slots of the program's own varyings */
   bool changed = false;
   bool vertex = nir->info.stage == MESA_SHADER_VERTEX;

   if (!vertex)
      split_clip_inputs(nir);
   nir_foreach_variable_with_modes (var, nir, mode) {
      if (var->data.location >= VARYING_SLOT_VAR0 &&
          var->data.location < VARYING_SLOT_VAR0 + 32) {
         for (unsigned r = 0;
              r < glsl_count_vec4_slots(var->type, false, false); r++)
            used |=
               BITFIELD_BIT((var->data.location - VARYING_SLOT_VAR0 + r) & 31);
      }
   }
   for (unsigned i = 0, s = 0; i < ARRAY_SIZE(legacy_slots); i++) {
      while (s < 32 && (used & BITFIELD_BIT(s)))
         s++;
      slot[i] = s < 32 ? (int)s++ : -1;
   }
   nir_foreach_variable_with_modes (var, nir, mode) {
      for (unsigned i = 0; i < ARRAY_SIZE(legacy_slots); i++) {
         char name[32];

         /* (a vertex shader's clip distances stay for the TA) */
         if (var->data.location != (int)map[i] ||
             (vertex && (i == SGX_LEGACY_CLIP || i == SGX_LEGACY_CLIP + 1)))
            continue;
         if (slot[i] < 0) {
            fprintf(stderr, "sgx: no VAR slot left for a built-in varying\n");
            break;
         }
         var->data.location = VARYING_SLOT_VAR0 + slot[i];
         snprintf(name, sizeof(name), SGX_LEGACY_NAME "%u", i);
         var->name = ralloc_strdup(nir, name);
         changed = true;
         break;
      }
   }
   /* the copies, where the fragment shader reads them */
   nir_variable *clip[2] = {NULL, NULL};
   for (unsigned h = 0; vertex && fs_vary && h < 2; h++) {
      char name[32];

      snprintf(name, sizeof(name), SGX_LEGACY_NAME "%u", SGX_LEGACY_CLIP + h);
      for (unsigned i = 0; i < fs_vary->n; i++) {
         if (strcmp(fs_vary->v[i].name, name) || slot[SGX_LEGACY_CLIP + h] < 0)
            continue;
         clip[h] = nir_variable_create(nir, nir_var_shader_out,
                                       glsl_vec4_type(), name);
         clip[h]->data.location = VARYING_SLOT_VAR0 + slot[SGX_LEGACY_CLIP + h];
         break;
      }
   }
   if (clip[0] || clip[1]) {
      copy_clip_distances(nir, clip);
      changed = true;
   }
   if (changed)
      nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
}

static int
cmp_varying(const void *a, const void *b)
{
   const nir_variable *x = *(nir_variable *const *)a,
                      *y = *(nir_variable *const *)b;

   if (x->data.location != y->data.location)
      return x->data.location - y->data.location;
   return (int)x->data.location_frac - (int)y->data.location_frac;
}

/* Whether a varying keeps two rows: at full width every integer does (all
 * highp there); a narrowing layout goes by a packed slot's own precision
 * (sgx_split_integer_varying_narrowing).  A highp flat float does in
 * both (sgx_split_flat_float), and on a USSE2 core a lowp/mediump one narrower than a vec4
 * too (usse2_split_narrow_flat_float). On a USSE2 core (usse2) the compiler makes and joins the halves
 * with integer ops (sgx_nir.c int_varying_halves), so a flat float splits there only when its
 * programs have the native integers: every program (SGX_NATIVE_INTS=1 or SGX_DEBUG=nativeints),
 * or a GLSL ES 3.00 one, which has them by default (float_ints) and whose other stage is 3.00 as
 * well; otherwise it keeps one F32 row, as before. */
#define SGX_GLSL_ES3_VERSION 300 /* GLSL ES 3.00's nir info.glsl_version */
#define SGX_FLAT_VEC4_COMPS  4   /* a vec4's components: the GLSL linker never packs one */

/* A lowp/mediump flat float of fewer than four components on a USSE2 core. Packed, the GLSL
 * linker put it in an integer slot, split already. The SGX544 keeps its varyings unpacked beside
 * transform feedback (max_unpacked_varyings, mesa/patches/0028), so it is alone in its slot,
 * where one F32 row is not the same word at every pixel (dEQP-GLES3
 * shaders.precision.float.mediump_*: "Inconsistent values"), so it travels as two exact 16-bit
 * rows as a highp one does. A lowp/mediump vec4 or matrix column keeps one row, as the linker
 * leaves it unpacked either way. The other cores keep sgx_split_flat_float's rule as it is */
static bool
usse2_split_narrow_flat_float(const nir_variable *var)
{
   const struct glsl_type *t = glsl_without_array(var->type);

   return glsl_get_base_type(t) == GLSL_TYPE_FLOAT &&
          var->data.interpolation == INTERP_MODE_FLAT &&
          sgx_narrow_precision(var->data.precision) && !glsl_type_is_matrix(t) &&
          glsl_get_vector_elements(t) < SGX_FLAT_VEC4_COMPS;
}

/* flat_floats: a highp flat float splits too (sgx_split_flat_float); not
 * on a host-tiled core, whose draw gives each corner the provoking vertex's
 * value and runs no split set (ht_finish_fs) */
static bool
split_integer(const nir_shader *nir, const nir_variable *var, bool narrow, bool usse2,
              bool flat_floats)
{
   const bool ints = !usse2 || (sgx_drv_debug & SGX_DEBUG_NATIVE_INTS) ||
                     (nir->info.glsl_es && nir->info.glsl_version >= SGX_GLSL_ES3_VERSION);

   return (narrow ? sgx_split_integer_varying_narrowing(var)
                  : sgx_split_integer_varying(var)) ||
          (ints && flat_floats && (sgx_split_flat_float(var) ||
                                   (usse2 && usse2_split_narrow_flat_float(var))));
}

/* The varyings' sets.  sprite: a fragment shader that reads gl_PointCoord
 * (found here), or a vertex shader to go with one: the ISP writes the
 * coordinate into set 0 (STATE.md "Lines and points"), so everything else
 * moves up one set.  legacy_flat: a flat built-in is flat (flat_only_inputs
 * fetches it from the provoking vertex); not on the SGX530, whose draw
 * module handles flat shading itself.  color_set: a flat primary color
 * goes to set 0, which the PDS iterates flat (not on the SGX544: no flat or
 * color DOUTI form is known, and the draw makes the set flat, sgx_draw544.c).
 * narrow: lowp/mediump integers take one F32 dword
 * (sgx_split_integer_varying_narrowing), a packed slot of them too;
 * otherwise every integer keeps its two exact rows.  quiet: no overflow
 * warning (a narrow pass follows). */
/* a fragment input the lowered program loads: its loads name the slot, not
 * the variable, so the variable's uses are the loads in its slots */
bool
frag_input_used(nir_shader *nir, nir_variable *var)
{
   int loc = var->data.location;
   unsigned slots = glsl_count_vec4_slots(var->type, false, false);

   if (loc < 0)
      return false;
   nir_foreach_function_impl (impl, nir) {
      nir_foreach_block (block, impl) {
         nir_foreach_instr (instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);

            if (in->intrinsic == nir_intrinsic_load_input ||
                in->intrinsic == nir_intrinsic_load_interpolated_input) {
               int l = nir_intrinsic_io_semantics(in).location;
               if (l >= loc && l < loc + (int)slots)
                  return true;
            } else if (in->intrinsic == nir_intrinsic_load_deref) {
               if (nir_deref_instr_get_variable(nir_src_as_deref(in->src[0])) == var)
                  return true;
            }
         }
      }
   }
   return false;
}

/* SGX_VARY_TRIM=0: every fragment input keeps its declared width in the sets, as before the
 * trim (USSE2: a varying is laid out, written and iterated only to its last read component) */
#define SGX_VARY_TRIM_ENV "SGX_VARY_TRIM"

static bool
vary_trim_on(void)
{
   const char *v = getenv(SGX_VARY_TRIM_ENV);

   return !v || atoi(v) != 0;
}

/* what a varying's set may be shared with (sgx_varying.kind). A pixel task iterates them all alike (a flat one is
 * equal at a primitive's vertices, a noperspective one is divided by its w), so this only keeps the
 * layout ready for a form of the iterator that doesn't */
#define VARY_KIND_ANY                0u
#define VARY_KIND_VAL_SMOOTH         1u
#define VARY_KIND_VAL_FLAT           2u
#define VARY_KIND_VAL_NOPERSPECTIVE  3u
#define VARY_KIND_CENTROID_FLAG      0x4u

static uint8_t
varying_kind(const nir_variable *var)
{
   const uint8_t kind = var->data.interpolation == INTERP_MODE_FLAT ? VARY_KIND_VAL_FLAT
                        : var->data.interpolation == INTERP_MODE_NOPERSPECTIVE
                           ? VARY_KIND_VAL_NOPERSPECTIVE
                           : VARY_KIND_VAL_SMOOTH;

   return var->data.centroid && kind != VARY_KIND_VAL_FLAT ? kind | VARY_KIND_CENTROID_FLAG : kind;
}

/* fit: the layout that fits a program past the pixel task's sets: the built-ins are as wide as what the
 * pixel program reads of them, not four components each */
static void
assign_varyings_pass(nir_shader *nir, struct sgx_varyings *vary, bool sprite,
                     bool legacy_flat, bool narrow, bool quiet, bool pack_shared,
                     bool color_set, bool fit)
{
   nir_variable_mode mode = nir->info.stage == MESA_SHADER_VERTEX
                               ? nir_var_shader_out
                               : nir_var_shader_in;
   nir_variable *vars[ARRAY_SIZE(vary->v)];
   unsigned n = 0;
   uint64_t rows_used = 0; /* by location - VAR0 */
   bool psize = false;
   static bool warned;

   memset(vary, 0, sizeof(*vary));
   nir_foreach_variable_with_modes (var, nir, mode) {
      if (nir->info.stage == MESA_SHADER_FRAGMENT &&
          var->data.location == VARYING_SLOT_PNTC)
         sprite = true;
      /* the point size is the output dword after the sets */
      if (nir->info.stage == MESA_SHADER_VERTEX &&
          var->data.location == VARYING_SLOT_PSIZ)
         psize = true;
      if (var->data.location < VARYING_SLOT_VAR0 || n == ARRAY_SIZE(vars))
         continue;
      if (nir->info.stage == MESA_SHADER_FRAGMENT &&
          !frag_input_used(nir, var))
         continue;
      vars[n++] = var;
      for (unsigned r = 0; r < glsl_count_vec4_slots(var->type, false, false);
           r++)
         rows_used |=
            BITFIELD64_BIT((var->data.location - VARYING_SLOT_VAR0 + r) & 63);
   }
   /* a set per slot in slot order (after gl_PointCoord's set 0), each
    * variable at its component in the slot; two for a highp integer, or a
    * packed slot: the compiler passes an integer row as its 16-bit halves,
    * exact floats, the low ones in the first set and the high ones in the
    * next (sgx_varying.split). A raw word iterated as an F32 doesn't
    * survive: -1 is a NaN, and small ones are denormals. A lowp/mediump
    * integer is at most 16 bits and travels in one exact F32 dword instead
    * (bits set for a float bitcast) */
   qsort(vars, n, sizeof(vars[0]), cmp_varying);
   uint8_t slot_sets[64] = {0};
   for (unsigned s = 0; s < 64; s++)
      slot_sets[s] = rows_used & BITFIELD64_BIT(s) ? 1 : 0;
   /* (a full-width layout: every integer is highp to the compiler) */
   for (unsigned i = 0; !narrow && i < n; i++)
      if (glsl_base_type_is_integer(
             glsl_get_base_type(glsl_without_array(vars[i]->type))))
         vars[i]->data.precision = GLSL_PRECISION_HIGH;
   /* A split integer always has its high set: one that doesn't fit makes
    * the layout overflow (sgx_pack_varyings), never share another's set */
   for (unsigned i = 0; i < n; i++) {
      unsigned slot = vars[i]->data.location - VARYING_SLOT_VAR0;

      if (!split_integer(nir, vars[i], narrow, pack_shared, legacy_flat))
         continue;
      for (unsigned r = 0;
           r < glsl_count_vec4_slots(vars[i]->type, false, false); r++)
         slot_sets[(slot + r) & 63] = 2;
   }
   unsigned n_sets = 0;
   for (unsigned s = 0; s < 64; s++)
      n_sets += slot_sets[s];
   for (unsigned i = 0; i < n; i++) {
      nir_variable *var = vars[i];
      const struct glsl_type *t = var->type;
      unsigned slot = var->data.location - VARYING_SLOT_VAR0,
               frac = var->data.location_frac;
      unsigned rows = glsl_count_vec4_slots(t, false, false), comps, set;
      struct sgx_varying *v = &vary->v[vary->n++];
      char name[32];

      t = glsl_without_array(t);
      comps = glsl_type_is_matrix(t)
                 ? glsl_get_vector_elements(glsl_get_column_type(t))
                 : glsl_get_vector_elements(t);
      /* a built-in the two stages may declare apart (gl_FogFragCoord a float
       * against fog's vec4): the whole slot, under its own name */
      bool legacy = var->name && !strncmp(var->name, SGX_LEGACY_NAME,
                                          strlen(SGX_LEGACY_NAME));
      /* (gl_PrimitiveID, an int, keeps its one component) */
      if (legacy && !glsl_base_type_is_integer(glsl_get_base_type(t))) {
         frac = 0;
         comps = 4;
      }
      /* USSE2: a one-row float input's width is its last read component's, so the vertex program
       * writes and the PDS iterates no more (jellyfish's vWorld.xyz and vFresnel.r: 10 of 13
       * components; sgx544-a31.md "Iterating fewer components"). The vertex program follows the
       * fragment program's layout (vs_for), so both stages agree */
      if (pack_shared && nir->info.stage == MESA_SHADER_FRAGMENT && (!legacy || fit) && !frac &&
          rows == 1 && !glsl_type_is_array(var->type) && !glsl_type_is_matrix(t) &&
          !glsl_base_type_is_integer(glsl_get_base_type(t)) && vary_trim_on()) {
         nir_component_mask_t read = sgx_frag_input_comps_read(nir, var);

         if (read)
            comps = MIN2(comps, (unsigned)util_last_bit(read));
      }
      set = sprite ? 1 : 0;
      for (unsigned s = 0; s < slot && s < 64; s++)
         set += slot_sets[s];
      /* highp integers travel as two exact 16-bit rows; lowp/mediump ones
       * are converted to a single F32 dword by the compiler (emit_i2f /
       * emit_f2i) and keep their declared precision */
      bool split = split_integer(nir, var, narrow, pack_shared, legacy_flat);
      /* a float sharing an integer's slot (another location_frac) is in the
       * slot's first set; one over several such slots would need every
       * other set, which a varying can't say */
      if (!split && rows > 1)
         for (unsigned r = 0; r < rows; r++)
            if (slot_sets[(slot + r) & 63] == 2 && !warned) {
               fprintf(stderr, "sgx: a float array shares slots with an "
                               "integer varying: not laid out\n");
               warned = true;
            }
      /* The compiler finds a varying's set by name.  st's packed slots are
       * named after what they hold ("packed:a,b"), and a varying split over
       * two slots names both: two vec3 texture coordinates and the fog had
       * the second slot written over the first.
       * Each variable is named after its slot instead, the same in both
       * stages. */
      if (legacy)
         snprintf(name, sizeof(name), "%s", var->name);
      else
         snprintf(name, sizeof(name), frac ? "sgx_v%u_%u" : "sgx_v%u", slot,
                  frac);
      var->name = ralloc_strdup(nir, name);
      snprintf(v->name, sizeof(v->name), "%s", name);
      v->set = set;
      v->comp = frac;
      v->comps = comps;
      v->location = var->data.location;
      v->bits = glsl_base_type_is_integer(glsl_get_base_type(t)) &&
                sgx_bitcast_carrier(nir, var);
      v->coord = nir->info.stage == MESA_SHADER_FRAGMENT && sgx_frag_input_is_coord(nir, var);
      v->precision = var->data.precision;
      v->noperspective =
         var->data.interpolation == INTERP_MODE_NOPERSPECTIVE;
      v->kind = fit ? varying_kind(var) : VARY_KIND_ANY;
      v->flat = (!legacy || legacy_flat) &&
                nir->info.stage == MESA_SHADER_FRAGMENT &&
                var->data.interpolation == INTERP_MODE_FLAT;
      if (split) {
         /* whole numbers to 65535: an F32 iteration; the compiler must not
          * take the F32-dword path for a packed slot that lists more than
          * one varying (one of them may be highp) */
         var->data.precision = GLSL_PRECISION_HIGH;
         v->split = true;
         rows *= 2;
         v->precision = GLSL_PRECISION_HIGH;
      }
      v->rows = rows;
      for (unsigned r = 0; r < rows && set + r < SGX_MAX_SETS; r++)
         vary->set_comps[set + r] =
            MAX2(vary->set_comps[set + r], frac + comps);
   }
   /* noperspective: the compiler's own w varying (SGX_NOPERSPECTIVE_W, one
    * highp component), in the set after the slots', the same in both stages
    * (the vertex program writes v * w and w, the fragment one divides) */
   bool noperspective = false;
   for (unsigned i = 0; i < n; i++)
      noperspective |=
         vars[i]->data.interpolation == INTERP_MODE_NOPERSPECTIVE;
   if (noperspective && vary->n < ARRAY_SIZE(vary->v)) {
      struct sgx_varying *v = &vary->v[vary->n++];
      unsigned set = (sprite ? 1 : 0) + n_sets;

      snprintf(v->name, sizeof(v->name), "%s", SGX_NOPERSPECTIVE_W);
      v->set = set;
      v->comp = 0;
      v->rows = 1;
      v->comps = 1;
      v->precision = GLSL_PRECISION_HIGH;
      v->kind = fit ? VARY_KIND_VAL_NOPERSPECTIVE : VARY_KIND_ANY;
      if (set < SGX_MAX_SETS)
         vary->set_comps[set] = MAX2(vary->set_comps[set], 1);
   }
   /* A flat primary color (glShadeModel(GL_FLAT): st makes it a flat
    * input) goes to set 0 as the TA's vertex color, the one source the PDS
    * iterates flat; the sets before it move up one.  Not with a sprite's
    * coordinate in set 0. */
   for (unsigned i = 0; nir->info.stage == MESA_SHADER_FRAGMENT && !sprite && color_set &&
                        i < n && i < vary->n;
        i++) {
      struct sgx_varying *c = &vary->v[i];

      if (strcmp(c->name, SGX_LEGACY_NAME "0") ||
          vars[i]->data.interpolation != INTERP_MODE_FLAT || c->rows != 1)
         continue;
      for (unsigned j = 0; j < vary->n; j++) {
         if (j != i && vary->v[j].set < c->set)
            vary->v[j].set++;
      }
      c->set = 0;
      memset(vary->set_comps, 0, sizeof(vary->set_comps));
      for (unsigned j = 0; j < vary->n; j++) {
         const struct sgx_varying *v = &vary->v[j];

         for (unsigned r = 0; r < v->rows && v->set + r < SGX_MAX_SETS; r++)
            vary->set_comps[v->set + r] =
               MAX2(vary->set_comps[v->set + r], v->comp + v->comps);
      }
      vary->color = true;
      break;
   }
   /* past ten sets: rows into the free components of earlier sets */
   vary->point_size = sprite;
   if (sprite)
      vary->set_comps[0] = 2;
   vary->overflow = !sgx_pack_varyings(vary, pack_shared);
   if (vary->overflow && !quiet && !warned) {
      fprintf(stderr, "sgx: varyings past ten sets of four components\n");
      warned = true;
   }
   vary->point_size = sprite || psize;
}

/* more than an SGX544 pixel task iterates, gl_FragCoord (frag_coord) one of its iterations */
static bool
past_pixel_sets(const struct sgx_varyings *vary, bool frag_coord)
{
   return vary->overflow || sgx_varying_sets_used(vary) + frag_coord > SGX2_PIXEL_SETS_MAX;
}

/* A USSE2 vertex program on its own: its draws' programs are made for the pixel program's layout, of what that
 * reads. The one made at first only has to compile, so it leaves out the last varyings past the sets */
static void
drop_varyings(struct sgx_varyings *vary)
{
   while (past_pixel_sets(vary, false) && vary->n) {
      unsigned k = vary->n - 1;

      if (k && !strcmp(vary->v[k].name, SGX_NOPERSPECTIVE_W))
         k--;
      memmove(&vary->v[k], &vary->v[k + 1], (vary->n - k - 1) * sizeof(vary->v[0]));
      vary->n--;
      vary->overflow = !sgx_pack_varyings(vary, true);
   }
}

/* The sets of a layout with varyings in memory: set 0 the sprite's or the
 * color's as before, then a set per row while sets remain, then rows into
 * free components (sgx_pack_varyings' order) */
static bool
spill_place(struct sgx_varyings *t, bool sprite)
{
   uint8_t used[SGX_MAX_SETS] = {0};
   unsigned next = 0;

   memset(t->set_comps, 0, sizeof(t->set_comps));
   if (sprite) {
      used[0] = 0xf;
      t->set_comps[0] = 2;
      next = 1;
   }
   for (unsigned i = 0; t->color && !sprite && i < t->n; i++) {
      if (!t->v[i].mem && t->v[i].set == 0 && t->v[i].rows == 1 &&
          !strcmp(t->v[i].name, SGX_LEGACY_NAME "0")) {
         t->v[i].comp = 0;
         used[0] = 0xf;
         t->set_comps[0] = 4;
         next = 1;
      }
   }
   for (unsigned i = 0; i < t->n; i++) {
      struct sgx_varying *v = &t->v[i];
      unsigned mask = (1u << v->comps) - 1;
      bool placed = false;

      if (v->mem) {
         v->set = SGX_MAX_SETS;
         v->comp = 0;
         continue;
      }
      if (t->color && !sprite && v->set == 0 &&
          !strcmp(v->name, SGX_LEGACY_NAME "0"))
         continue;
      if (next + v->rows <= SGX_MAX_SETS) {
         v->set = next;
         v->comp = 0;
         next += v->rows;
         placed = true;
      }
      for (unsigned st = 0; st + v->rows <= next && !placed; st++) {
         for (unsigned c = 0; c + v->comps <= 4 && !placed; c++) {
            bool ok = true;
            for (unsigned r = 0; r < v->rows && ok; r++)
               ok = !(used[st + r] & mask << c);
            if (ok) {
               v->set = st;
               v->comp = c;
               placed = true;
            }
         }
      }
      if (!placed)
         return false;
      for (unsigned r = 0; r < v->rows; r++) {
         used[v->set + r] |= mask << v->comp;
         t->set_comps[v->set + r] =
            MAX2(t->set_comps[v->set + r], v->comp + v->comps);
      }
   }
   return true;
}

/* Past the sets (docs/GL3.md "Varyings past the ten sets"): the flat
 * varyings first, then the smooth ones from the last, go to a record in
 * memory until the rest and sgx_ov fit the sets.  Not the built-ins,
 * noperspective ones, or the flat color.  False: they don't fit even
 * then */
static bool
spill_varyings(struct sgx_varyings *vary, bool sprite)
{
   unsigned order[ARRAY_SIZE(vary->v)], n_order = 0;

   if (vary->n >= ARRAY_SIZE(vary->v))
      return false;
   for (unsigned pass = 0; pass < 2; pass++) {
      for (unsigned k = 0; k < vary->n; k++) {
         unsigned i = pass ? vary->n - 1 - k : k;
         const struct sgx_varying *v = &vary->v[i];
         bool flat = v->flat || v->split;

         if (!strncmp(v->name, SGX_LEGACY_NAME, strlen(SGX_LEGACY_NAME)) ||
             !strcmp(v->name, SGX_NOPERSPECTIVE_W) || v->noperspective ||
             flat != !pass)
            continue;
         order[n_order++] = i;
      }
   }
   for (unsigned k = 1; k <= n_order; k++) {
      struct sgx_varyings t = *vary;
      unsigned dw = 0;

      for (unsigned j = 0; j < k; j++) {
         struct sgx_varying *v = &t.v[order[j]];

         v->mem = true;
         if (v->split) {
            v->rows /= 2;
            v->split = false;
         }
         v->dword = dw;
         dw += v->rows * v->comps;
      }
      if (dw > SGX_MAX_SPILL_DWORDS)
         return false;
      struct sgx_varying *ov = &t.v[t.n++];

      memset(ov, 0, sizeof(*ov));
      snprintf(ov->name, sizeof(ov->name), "%s", SGX_SPILL_OV);
      ov->rows = 1;
      ov->comps = 3;
      ov->precision = GLSL_PRECISION_HIGH;
      t.mem_dwords = dw;
      if (spill_place(&t, sprite)) {
         t.overflow = false;
         *vary = t;
         return true;
      }
   }
   return false;
}

/* The same for an SGX544's eight sets, frag_coord (gl_FragCoord is iterated) one of them, in its packed
 * layout: the flat ones, a load each where a smooth one takes three, then the smooth ones that no sample
 * takes its coordinate from, then those, which its samples then wait for (docs/porting/gles3-sgx544.md
 * "Varyings past the eight sets") */
static bool
spill_varyings544(struct sgx_varyings *vary, bool frag_coord)
{
   unsigned order[ARRAY_SIZE(vary->v)], n_order = 0;

   if (vary->n >= ARRAY_SIZE(vary->v))
      return false;
   for (unsigned pass = 0; pass < 3; pass++) {
      for (unsigned k = 0; k < vary->n; k++) {
         const unsigned i = pass ? vary->n - 1 - k : k;
         const struct sgx_varying *v = &vary->v[i];

         if (!strncmp(v->name, SGX_LEGACY_NAME, strlen(SGX_LEGACY_NAME)) ||
             !strcmp(v->name, SGX_NOPERSPECTIVE_W) || v->noperspective ||
             pass != (v->flat || v->split ? 0 : v->coord ? 2 : 1))
            continue;
         order[n_order++] = i;
      }
   }
   for (unsigned k = 1; k <= n_order; k++) {
      struct sgx_varyings t = *vary;
      unsigned dw = 0;

      for (unsigned j = 0; j < k; j++) {
         struct sgx_varying *v = &t.v[order[j]];

         if (v->split)
            v->rows /= 2;
         v->split = v->coord = false;
         v->mem = true;
         v->set = SGX_MAX_SETS;
         v->comp = 0;
         /* (one of pairs from a pair on, and whole pairs a record: a load takes two) */
         v->dword = v->comps % 2 ? dw : align(dw, 2);
         dw = v->dword + v->rows * v->comps;
      }
      dw = align(dw, 2);
      if (dw > SGX_MAX_SPILL_DWORDS)
         return false;
      struct sgx_varying *ov = &t.v[t.n++];

      memset(ov, 0, sizeof(*ov));
      snprintf(ov->name, sizeof(ov->name), "%s", SGX_SPILL_OV);
      ov->rows = 1;
      ov->comps = SGX2_VARY_MEM_OV_COMPS;
      ov->precision = GLSL_PRECISION_HIGH;
      ov->kind = VARY_KIND_VAL_SMOOTH;
      t.mem_dwords = dw;
      t.overflow = !sgx_pack_varyings(&t, true);
      if (!past_pixel_sets(&t, frag_coord)) {
         *vary = t;
         return true;
      }
   }
   return false;
}

/* Integers at full width first; only if that layout runs past the ten sets
 * do ES lowp/mediump integers narrow to one F32 dword each (ES allows it: a
 * program that would not link otherwise).  full_width: never narrow (a
 * host-tiled core, or a separable program, whose other stage can't be
 * relied on to choose alike). */
static void
assign_varyings(nir_shader *nir, struct sgx_varyings *vary, bool sprite,
                bool legacy_flat, bool full_width, bool pack_shared,
                bool color_set, bool spill544)
{
   nir_variable_mode mode = nir->info.stage == MESA_SHADER_VERTEX
                               ? nir_var_shader_out
                               : nir_var_shader_in;
   struct {
      nir_variable *var;
      char *name;
      unsigned precision;
   } saved[ARRAY_SIZE(vary->v)];
   unsigned n = 0;

   nir_foreach_variable_with_modes (var, nir, mode) {
      if (var->data.location < VARYING_SLOT_VAR0 || n == ARRAY_SIZE(saved))
         continue;
      saved[n].var = var;
      saved[n].name = var->name;
      saved[n].precision = var->data.precision;
      n++;
   }
   const bool own_vertex = pack_shared && nir->info.stage == MESA_SHADER_VERTEX;
   const bool may_fit = pack_shared && nir->info.stage == MESA_SHADER_FRAGMENT;
   nir_variable *pos = may_fit ? nir_find_variable_with_location(nir, mode, VARYING_SLOT_POS) : NULL;
   const bool frag_coord = pos && frag_input_used(nir, pos);
   /* the varyings past the sets may go through memory (spill_varyings): the narrow pass's reasons wait */
   const bool spill = sgx_bigvary() && !pack_shared;

   assign_varyings_pass(nir, vary, sprite, legacy_flat, false, !full_width || pack_shared,
                        pack_shared, color_set, false);
   if (own_vertex)
      drop_varyings(vary);
   if (may_fit ? !past_pixel_sets(vary, frag_coord) : !vary->overflow || full_width)
      return;
   if (may_fit) {
      /* (a two-sided color is chosen as a vec4, whatever is read of the result) */
      bool progress;

      do {
         progress = false;
         NIR_PASS(progress, nir, nir_opt_shrink_vectors, true);
         NIR_PASS(progress, nir, nir_opt_dce);
      } while (progress);
   }
   for (unsigned narrow = may_fit ? 0 : 1; narrow < 2; narrow++) {
      /* (through memory at full width rather than narrowed) */
      if (narrow && (full_width || spill544))
         break;
      for (unsigned i = 0; i < n; i++) {
         saved[i].var->name = saved[i].name;
         saved[i].var->data.precision = saved[i].precision;
      }
      assign_varyings_pass(nir, vary, sprite, legacy_flat, narrow, (!narrow && !full_width) || spill,
                           pack_shared, color_set, may_fit);
      /* (sgx_pack_varyings lets sampled coordinates share a set past eight, not past seven) */
      if (may_fit && !vary->overflow && past_pixel_sets(vary, frag_coord)) {
         for (unsigned i = 0; i < vary->n; i++)
            vary->v[i].coord = false;
         vary->overflow = !sgx_pack_varyings(vary, true) || past_pixel_sets(vary, frag_coord);
      }
      if (!vary->overflow)
         return;
   }
   if (may_fit && spill544) {
      struct sgx_varyings t;

      for (unsigned i = 0; i < n; i++) {
         saved[i].var->name = saved[i].name;
         saved[i].var->data.precision = saved[i].precision;
      }
      assign_varyings_pass(nir, &t, sprite, legacy_flat, false, true, pack_shared, color_set, true);
      if (spill_varyings544(&t, frag_coord))
         *vary = t;
      return;
   }
   /* still past the sets: the full-width layout with varyings in memory */
   if (vary->overflow && spill) {
      bool spr = sprite;
      struct sgx_varyings t;

      nir_foreach_variable_with_modes (var, nir, mode)
         spr |= nir->info.stage == MESA_SHADER_FRAGMENT &&
                var->data.location == VARYING_SLOT_PNTC;
      for (unsigned i = 0; i < n; i++) {
         saved[i].var->name = saved[i].name;
         saved[i].var->data.precision = saved[i].precision;
      }
      assign_varyings_pass(nir, &t, sprite, legacy_flat, false, true, pack_shared, color_set,
                           false);
      if (spill_varyings(&t, spr)) {
         *vary = t;
         return;
      }
      for (unsigned i = 0; i < n; i++) {
         saved[i].var->name = saved[i].name;
         saved[i].var->data.precision = saved[i].precision;
      }
      assign_varyings_pass(nir, vary, sprite, legacy_flat, true, false, pack_shared, color_set,
                           false);
   }
}

/* the same sets for the same varyings (the stages' precisions may differ) */
bool
same_varyings(const struct sgx_varyings *a, const struct sgx_varyings *b)
{
   if (a->n != b->n || a->color != b->color ||
       a->mem_dwords != b->mem_dwords ||
       memcmp(a->set_comps, b->set_comps, sizeof(a->set_comps)) ||
       a->n_sum != b->n_sum || memcmp(a->sum, b->sum, a->n_sum * sizeof(a->sum[0])))
      return false;
   for (unsigned i = 0; i < a->n; i++) {
      const struct sgx_varying *x = &a->v[i], *y = &b->v[i];

      if (strcmp(x->name, y->name) || x->set != y->set || x->comp != y->comp ||
          x->rows != y->rows || x->comps != y->comps ||
          x->noperspective != y->noperspective || x->flat != y->flat ||
          x->mem != y->mem || x->dword != y->dword)
         return false;
   }
   return true;
}

#define SGX_FRAGCOORD_ITER 14

/* what the draw needs from the compiled program besides its code: the
 * dependent samples (where each smp goes in the flat program, its template,
 * sampler and raw texel register) and the branches whose offsets move when
 * the smps go in */
struct prog_info {
   const char *why; /* what read_program refused */
   struct {
      unsigned at, sampler, raw;
      unsigned phase; /* split: at indexes code1 */
      bool f16;       /* the texel returns F16, two registers from raw */
      bool fetch;     /* a texelFetch: state of its own (sgx_draw.c) */
      unsigned plane; /* an RG32 / RGBA32 unit's plane (channel) */
      unsigned state; /* its texture state block */
      /* the program's state, in r<state_r> on (a 2D array layer's) */
      bool state_in_r;
      unsigned state_r;
      bool pre_label; /* before a label at its index: a branch skips it */
      uint64_t smp;
   } deps[SGX_MAX_DEP_SAMPLES];
   unsigned n_deps;
   unsigned n_states; /* texture state blocks (sgx_shader.n_dep_states) */
   unsigned branch_at[64]; /* flat indices of the branches */
   unsigned n_branches;
};

static uint64_t *insert_samples(const uint64_t *code, unsigned count,
                                const struct prog_info *info, const unsigned *sa, unsigned *n);

/* A host-tiled core's fragment program (sgx_draw530.c): its iterations as
 * the TSP's 2D sets, two for each of the compiler's sets (a set holds two
 * components on this core; a DOUTI's USE issue k iterates set k into the
 * next pa registers, 2026-12-07), its pixel size, and its code with the
 * color out and its dependent samples' smps (a cube map's among them).
 * What it doesn't run yet is refused, with the reason. */
static bool
ht_finish_fs(struct sgx_context *ctx, struct sgx_pipe_shader *so, const struct sgx_shader *out,
             const struct prog_info *info, const struct sgx_varyings *vary)
{
   struct sgxws_ht_prog *p = &so->ht_prog;
   uint8_t slot_of_set[SGX_MAX_SETS];
   const char *why = NULL;
   unsigned pa = 0, n = 0, psize;

   memset(p, 0, sizeof(*p));
   memset(slot_of_set, 0xff, sizeof(slot_of_set));
   memset(so->ht_slot, 0xff, sizeof(so->ht_slot));
   so->ht_flat = 0;
   if (out->stage != MESA_SHADER_FRAGMENT)
      why = "a vertex program";
   else if (out->writes_depth || out->n_code1)
      why = "gl_FragDepth";
   else if (vary->color)
      why = "the vertex color";
   for (unsigned j = 0; !why && j < info->n_deps; j++)
      if (info->deps[j].fetch || info->deps[j].f16 || info->deps[j].plane ||
          info->deps[j].state_in_r)
         why = "a texelFetch, a planar texture or a texture state in registers";
   for (unsigned i = 0; !why && i < vary->n; i++) {
      const struct sgx_varying *v = &vary->v[i];
      unsigned slot;

      unsigned b;

      /* a built-in one (gl_Color, gl_TexCoord[]): the draw finds it by its
       * own location in the vertex shader's outputs */
      if (!v->split && sscanf(v->name, SGX_LEGACY_NAME "%u", &b) == 1 &&
          b < SGX_LEGACY_CLIP) {
         slot = SGX_HT_SLOT_BUILTIN | legacy_slots[b];
      } else if (sscanf(v->name, "sgx_v%u", &slot) != 1 || v->split) {
         why = "a built-in varying";
         if (sgx_drv_debug & SGX_DEBUG_NIR)
            fprintf(stderr, "sgx: host-tiled program: varying %s%s not run\n", v->name,
                    v->split ? " (split)" : "");
         break;
      }
      for (unsigned r = 0; r < v->rows && v->set + r < SGX_MAX_SETS; r++)
         slot_of_set[v->set + r] = slot + r;
   }
   int last_iter = -1, last_sample = -1;
   /* gl_FragCoord (the SGX545's position iterator) goes in the first set
    * nothing else iterates: the draw fills it with each vertex's window x,
    * y, z and 1/w, all linear across the window, so iterated affine */
   bool set_used[SGXWS_HT_MAX_SETS / 2] = {false};
   unsigned fc_set = ARRAY_SIZE(set_used);

   for (unsigned i = 0; i < out->n_iters; i++)
      if (out->iters[i].set < ARRAY_SIZE(set_used))
         set_used[out->iters[i].set] = true;
   for (unsigned s = 0; s < ARRAY_SIZE(set_used) && fc_set == ARRAY_SIZE(set_used); s++)
      if (!set_used[s] && slot_of_set[s] == 0xff)
         fc_set = s;

   for (unsigned i = 0; !why && i < out->n_iters; i++) {
      const struct sgx_iter_info *it = &out->iters[i];
      bool fragcoord = it->set == SGX_FRAGCOORD_ITER - 1;
      unsigned set = fragcoord ? fc_set : it->set;

      /* (gl_PointCoord: set 0, its corners the draw's, ht_point) */
      if (it->pointcoord)
         slot_of_set[0] = SGX_HT_SLOT_PNTC;
      if (fragcoord && set < ARRAY_SIZE(set_used))
         slot_of_set[set] = SGX_HT_SLOT_FRAGCOORD;
      if (it->f16 || (it->flat && it->sample) || it->pa != pa ||
          (it->sample ? it->proj || it->regs != 1 : it->regs != it->comps)) {
         why = it->sample ? "a projected texture sample" : "an iteration not plain F32";
         break;
      }
      if (2 * set + 1 >= SGXWS_HT_MAX_SETS || slot_of_set[set] == 0xff ||
          n + 2 > ARRAY_SIZE(p->douti)) {
         why = "more varyings than five sets";
         break;
      }
      /* flat (a flat-shaded gl_Color): iterated as the others, each corner
       * given the provoking vertex's values (sgx_draw530.c) */
      if (it->flat)
         so->ht_flat |= 1u << set;
      if (it->sample) {
         /* a sample of the set's x and y (the TSP's set 2k): the raw texel
          * into one pa register.  DOUTI b0-3 the sample's set, b8 set, b12-15
          * 15 (nothing to the USE), b11 the last sample: the textured draws'
          * 0x0c00f900 (2026-12-04-1900), its set in b0-3 */
         if (p->n_tex == SGXWS_HT_MAX_SAMPLES) {
            why = "more than four texture samples";
            break;
         }
         so->ht_tex_unit[p->n_tex] = it->sampler;
         p->douti_tex[n] = ++p->n_tex;
         last_sample = n;
         p->douti[n++] = 0x0c00f100u | 2 * it->set;
      } else {
         /* DOUTI: b0-3 15 (no sample), b12-15 the USE issue, b22-23 the
          * components less 1, b24 perspective-correct (without it the set
          * is iterated affine, 2026-12-10), b26-27 3 (interpolated), b25 the
          * last */
         for (unsigned h = 0; 2 * h < it->comps; h++) {
            last_iter = n;
            p->douti[n++] = (fragcoord ? 0x0c00000fu : 0x0d00000fu) | (2 * set + h) << 12 |
                            (MIN2(it->comps - 2 * h, 2) - 1) << 22;
         }
      }
      pa += it->regs;
      p->n_sets = MAX2(p->n_sets, 2 * (set + 1));
   }
   /* a discard: the depth plane after the inputs, three registers by USE
    * issue 14 (STATE.md "SGX530 discard"), for the pcoeff at the program's
    * start (which frees them for the code after it); not in pa0 */
   int plane = -1;

   if (!why && out->discards) {
      /* with no input, an unread gl_FragCoord set goes first, so the plane
       * isn't in pa0 */
      if (!pa && fc_set < ARRAY_SIZE(set_used) && n + 2 <= ARRAY_SIZE(p->douti)) {
         slot_of_set[fc_set] = SGX_HT_SLOT_FRAGCOORD;
         last_iter = n;
         p->douti[n++] = 0x0c00000fu | (2 * fc_set) << 12 | 1u << 22;
         pa = 2;
         p->n_sets = MAX2(p->n_sets, 2 * (fc_set + 1));
      }
      if (!pa)
         why = "a discard with no iterated input";
      else if (n + 1 > ARRAY_SIZE(p->douti))
         why = "no DOUTI left for a discard's depth plane";
      else {
         plane = pa;
         last_iter = n;
         p->douti[n++] = 0x0d80e00fu;
         pa += 3;
      }
   }
   /* (b25 on the last iteration, as with the textured draws' color times
    * texel, 2026-12-04-2100) */
   if (last_iter >= 0)
      p->douti[last_iter] |= 1u << 25;
   if (last_sample >= 0)
      p->douti[last_sample] |= 1u << 11;
   p->n_iters = n;
   for (unsigned s = 0; s < p->n_sets / 2; s++)
      so->ht_slot[s] = slot_of_set[s];
   /* the pixel size: the primary attributes and the temporaries together
    * (the core rounds it up to fours, 2026-12-07); over 16 with a smaller
    * PDSTASK (sgx_frame530.c).  At 64 frames reset now and then whatever
    * the PDSTASK (2026-12-07) */
   psize = MAX2(out->n_pa + out->n_temps, 1);
   if (plane >= 0) /* and the depth plane */
      psize = MAX2(psize, pa + out->n_temps);
   if (!why && psize > 48)
      why = "over 48 registers a pixel";
   so->ht_why = why;
   so->ht_plane = plane;
   if (why)
      return false;
   p->psize = psize;
   p->temps = out->n_temps;
   p->sa_base = SGXWS_HT_SA_BASE;
   so->ht_n_sa = MAX2(so->const_dwords, out->sa_slots);
   /* each dependent texture state's three words (T0-T2, the draw's) in SA
    * after the constants, four apart; the smps that share one read it */
   if (SGXWS_HT_SA_BASE + so->ht_n_sa + 4 * info->n_states > 128) {
      so->ht_why = "constants and texture states past sa127";
      return false;
   }
   unsigned sa[SGX_MAX_DEP_SAMPLES];

   for (unsigned k = 0; k < info->n_states; k++)
      so->dep_sa[k] = SGXWS_HT_SA_BASE + so->ht_n_sa + 4 * k;
   for (unsigned j = 0; j < info->n_deps; j++) {
      so->dep_sampler[info->deps[j].state] = info->deps[j].sampler;
      sa[j] = so->dep_sa[info->deps[j].state];
   }
   so->n_deps = info->n_states;
   so->ht_n_sa += 4 * info->n_states;
   so->color_reg = out->color_pa;
   so->temps = out->n_temps;
   /* (kept for its blended and masked variants, sgx_fs_program) */
   free(so->code);
   so->n_code = 0;
   if (info->n_deps) {
      /* each smp with skipinv (h23) clear: a sample whose level it works
       * out (min and mag filters apart) waits on all four pixels of its
       * quad, and with it set the GPU resets (2026-12-07) */
      struct prog_info *pi = malloc(sizeof(*pi));

      if (pi) {
         *pi = *info;
         for (unsigned j = 0; j < pi->n_deps; j++)
            pi->deps[j].smp &= ~(1ull << 55);
         so->code = insert_samples(out->code, out->n_code, pi, sa, &so->n_code);
         free(pi);
      }
   } else if ((so->code = malloc(MAX2(out->n_code, 1) * sizeof(*so->code)))) {
      memcpy(so->code, out->code, out->n_code * sizeof(*so->code));
      so->n_code = out->n_code;
   }
   if (!so->code)
      return false;
   /* the compiler's feedback nop ends a program that discards */
   if (plane >= 0 && (!so->n_code || so->code[so->n_code - 1] != (uint64_t)0xf8000140u << 32)) {
      so->ht_why = "a discard with no feedback point";
      return false;
   }
   p->code = so->prog.code = sgxws_ht_upload_fs(ctx->hw, so->code, so->n_code, out->color_pa,
                                                NULL, plane, &p->doutu1);
   return p->code != 0;
}

/* The flat program with each dependent sample's smp and its wdf put in
 * (ISA.md "The texture-sample sequence"): the template with the raw texel's
 * temporary as destination (l21-27, h7 clear: r) and the sampler's 4 state
 * words, in SA from `sa` on, as the texture state (src1 l7-13, bank l30-31 =
 * 3: sa; h17 clear); then `wdf` on the template's DRC before the compiler's
 * unpack reads the texel. Branch offsets are moved with the code: a branch
 * to an instruction lands on the samples put in before it that come after
 * the label (an else arm or a loop that starts with a sample runs it), past
 * those that end the code before the label (pre_label). NULL on allocation
 * failure; *n is the new length. */
/* probe hooks for a dependent sample's smp (bring-up): bits cleared then
 * set in its low and high words, SGX_HT_SMP_{LO,HI}_{CLR,OR}; and
 * SGX_HT_SMP_DUMP=1 prints the program with its smps put in */
static uint32_t
smp_hook(const char *name)
{
   const char *v = getenv(name);

   return v ? (uint32_t)strtoul(v, NULL, 0) : 0;
}

static uint64_t *
insert_samples(const uint64_t *code, unsigned count,
               const struct prog_info *info, const unsigned *sa, unsigned *n)
{
   unsigned total = count + 2 * info->n_deps, j = 0, k = 0;
   uint64_t *w = malloc(total * sizeof(*w));
   /* map: where code[i] went; to: where a branch to i goes */
   unsigned *map = malloc((count + 1) * sizeof(*map)),
            *to = malloc((count + 1) * sizeof(*to));

   if (!w || !map || !to) {
      free(w);
      free(map);
      free(to);
      return NULL;
   }
   for (unsigned i = 0; i <= count; i++) {
      to[i] = k;
      /* (the list's order: a label's pre_label samples come first) */
      while (j < info->n_deps && info->deps[j].at == i) {
         uint32_t lo = (uint32_t)info->deps[j].smp,
                  hi = info->deps[j].smp >> 32;

         /* (the program's own state: r, bank 0) */
         lo = (lo & ~(0x7fu << 21 | 0x7fu << 7 | 0xc0000000u)) |
              info->deps[j].raw << 21 |
              (info->deps[j].state_in_r ? info->deps[j].state_r << 7
                                        : sa[j] << 7 | 0xc0000000u);
         hi &= ~(0x80u | 1u << 17);
         lo = (lo & ~smp_hook("SGX_HT_SMP_LO_CLR")) | smp_hook("SGX_HT_SMP_LO_OR");
         hi = (hi & ~smp_hook("SGX_HT_SMP_HI_CLR")) | smp_hook("SGX_HT_SMP_HI_OR");
         w[k++] = (uint64_t)hi << 32 | lo;
         w[k++] = (uint64_t)(0xf9200000u | (hi & 1)) << 32; /* wdf drc */
         if (info->deps[j].pre_label)
            to[i] = k;
         j++;
      }
      map[i] = k;
      if (i < count)
         w[k++] = code[i];
   }
   /* the branches' relative offsets (l0-17, signed) */
   for (unsigned b = 0; b < info->n_branches; b++) {
      unsigned i = info->branch_at[b];
      uint32_t lo = (uint32_t)code[i], hi = code[i] >> 32;
      int off = (int)(lo << 14) >> 14, t = (int)i + off;

      if (i >= count || t < 0 || t > (int)count)
         continue;
      off = (int)to[t] - (int)map[i];
      w[map[i]] =
         (uint64_t)hi << 32 | (lo & ~0x3ffffu) | ((uint32_t)off & 0x3ffffu);
   }
   free(map);
   free(to);
   *n = k;
   if (smp_hook("SGX_HT_SMP_DUMP")) {
      for (unsigned i = 0; i < k; i++)
         fprintf(stderr, "smp-prog %08x %08x\n", (unsigned)(w[i] >> 32), (unsigned)w[i]);
   }
   return w;
}

static_assert(SGX_MAX_CONST_MAP == SGX_MAX_CONST_MAP,
              "the driver holds the compiler's whole constant map");

static bool
read_program(const struct sgx_shader *out, struct sgx_pipe_shader *so,
             struct prog_info *info)
{
   /* list C, decoded: kind 1 f32, 2 F16 half, 3 a C10 channel; ours
    * (opts.driver_consts): 0x10 an F16 half of the C10 value, 0x11 a literal,
    * 0x12 a vec4 packed as the BGRA8 color */
   for (unsigned i = 0; i < out->n_consts; i++) {
      const struct sgx_const_map *m = &out->consts[i];
      struct sgx_const *k = &so->consts[so->n_consts];

      if (so->n_consts == SGX_MAX_CONST_MAP)
         return info->why = "too many constants", false;
      k->fmt = m->fmt;
      k->k = m->k;
      k->int_word = m->int_word;
      k->value = m->value;
      k->slot = m->slot;
      k->shift = m->shift;
      k->mem = m->mem;
      if (k->slot != SGX_SLOT_NONE)
         so->const_dwords = MAX2(so->const_dwords, k->slot + 1u);
      so->n_consts++;
   }
   if (out->mem_dwords > SGX_MAX_CONST_MAP + 1)
      return info->why = "constant memory block too large", false;
   so->mem_dwords = out->mem_dwords;
   so->n_mem_bases = MIN2(out->n_mem_bases, ARRAY_SIZE(so->mem_base_slot));
   for (unsigned j = 0; j < so->n_mem_bases; j++) {
      so->mem_base_slot[j] = out->mem_base_slot[j];
      so->const_dwords = MAX2(so->const_dwords, out->mem_base_slot[j] + 1u);
   }
   for (unsigned i = 0; i < out->n_samples; i++) {
      const struct sgx_sample_info *x = &out->samples[i];

      if (!x->dependent)
         continue;
      if (info->n_deps == SGX_MAX_DEP_SAMPLES)
         return info->why = "too many dependent texture samples", false;
      info->deps[info->n_deps].at = x->at;
      info->deps[info->n_deps].sampler = x->sampler;
      info->deps[info->n_deps].raw = x->reg;
      info->deps[info->n_deps].smp = x->smp;
      info->deps[info->n_deps].phase = x->phase;
      info->deps[info->n_deps].f16 = x->f16;
      info->deps[info->n_deps].fetch = x->fetch;
      info->deps[info->n_deps].plane = x->plane;
      info->deps[info->n_deps].state = x->state;
      info->deps[info->n_deps].state_in_r = x->state_in_r;
      info->deps[info->n_deps].state_r = x->state_r;
      info->deps[info->n_deps].pre_label = x->pre_label;
      if (x->state >= out->n_dep_states)
         return info->why = "dependent sample without texture state", false;
      info->n_deps++;
   }
   info->n_states = info->n_deps ? out->n_dep_states : 0;
   if (info->n_states > SGX_MAX_DEP_STATES)
      return info->why = "too many dependent texture states", false;
   for (unsigned i = 0; i < out->n_blocks; i++) {
      if (out->blocks[i].kind != SGX_BLOCK_BRANCH)
         continue;
      if (info->n_branches == ARRAY_SIZE(info->branch_at))
         return info->why = "too many branches", false;
      info->branch_at[info->n_branches++] = out->blocks[i].at;
   }
   return true;
}

/* the compiler's layout: vertex attributes where st put them
 * (driver_location); uniforms and samplers are the compiler's */
static int
layout_place(void *data, enum sgx_layout_kind kind, const char *name)
{
   nir_shader *nir = data;

   if (kind != SGX_LAYOUT_ATTRIB)
      return -1;
   nir_foreach_shader_in_variable (var, nir) {
      if (var->name && !strcmp(var->name, name))
         return var->data.driver_location;
   }
   return -1;
}

static unsigned
layout_first_free(void *data, enum sgx_layout_kind kind)
{
   nir_shader *nir = data;
   unsigned next = 0;

   if (kind == SGX_LAYOUT_ATTRIB) {
      nir_foreach_shader_in_variable (var, nir) {
         if (var->name)
            next = MAX2(next, var->data.driver_location +
                                 glsl_count_attribute_slots(var->type, true));
      }
   }
   return next;
}

/* A rectangle texture's read with gradients: its coordinate, and so its gradients, count texels, which
 * nir_lower_tex's lower_txd would multiply by the size again. Its one level leaves the lod to choose
 * the filter alone. */
static bool
lower_rect_txd(nir_builder *b, nir_tex_instr *tex, void *data)
{
   if (tex->op != nir_texop_txd || tex->sampler_dim != GLSL_SAMPLER_DIM_RECT)
      return false;
   b->cursor = nir_before_instr(&tex->instr);
   nir_def *dx = nir_steal_tex_src(tex, nir_tex_src_ddx);
   nir_def *dy = nir_steal_tex_src(tex, nir_tex_src_ddy);
   nir_def *rho2 = nir_fmax(b, nir_fdot(b, dx, dx), nir_fdot(b, dy, dy));

   /* log2(sqrt(rho2)) */
   nir_tex_instr_add_src(tex, nir_tex_src_lod, nir_fmul_imm(b, nir_flog2(b, rho2), 0.5));
   tex->op = nir_texop_txl;
   return true;
}

/* A projected sample on a unit the shader filters or wraps itself
 * (lower_srgb_filter, lower_word32_wrap): divided by its projector here, as
 * nir_lower_tex's lower_txp does, so those passes see the coordinate GL
 * filters and wraps.  data: the units. */
static bool
lower_unit_txp(nir_builder *b, nir_instr *instr, void *data)
{
   uint32_t units = *(const uint32_t *)data;

   if (instr->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *tex = nir_instr_as_tex(instr);

   if (tex->texture_index >= 32 || !(units >> tex->texture_index & 1) ||
       tex->is_array || nir_tex_instr_src_index(tex, nir_tex_src_projector) < 0)
      return false;
   b->cursor = nir_before_instr(instr);
   nir_def *inv = nir_frcp(b, nir_steal_tex_src(tex, nir_tex_src_projector));

   for (unsigned i = 0; i < tex->num_srcs; i++) {
      if (tex->src[i].src_type == nir_tex_src_coord ||
          tex->src[i].src_type == nir_tex_src_comparator)
         nir_src_rewrite(&tex->src[i].src,
                         nir_fmul(b, tex->src[i].src.ssa, inv));
   }
   return true;
}

/*
 * Linear filtering of an sRGB texture, in the shader: the TPU filters the
 * encoded texels and the decode comes after, where GL decodes first.  The four
 * texels are sampled at their centers (where the TPU's filter returns the
 * texel itself), decoded (nir_lower_tex's lower_srgb, after this) and mixed
 * here.  Only for textures sampled at one level (sgx_fs_for): the level a
 * minified lookup takes isn't known to the shader.  A 2D array's layer isn't
 * filtered: the four taps are of the one layer the sample names.  A cube's
 * taps are on the face GL picks for the direction (cube_face), each turned
 * back into a direction; a tap past the face's edge points into the face
 * beside it, where the sampler finds the texel across the edge.
 * data: the units.
 */

/* A direction's cube face as GL picks it: the face's outward axis n and
 * the axes u, v its s and t run along (s = (d.u / d.n + 1) / 2) */
static void
cube_face(nir_builder *b, nir_def *d, nir_def **n, nir_def **u, nir_def **v)
{
   nir_def *x = nir_channel(b, d, 0), *y = nir_channel(b, d, 1),
           *z = nir_channel(b, d, 2);
   nir_def *ax = nir_fabs(b, x), *ay = nir_fabs(b, y), *az = nir_fabs(b, z);
   nir_def *xm = nir_iand(b, nir_fge(b, ax, ay), nir_fge(b, ax, az));
   nir_def *ym = nir_fge(b, ay, az);
   nir_def *one = nir_imm_float(b, 1.0f), *zero = nir_imm_float(b, 0.0f),
           *neg = nir_imm_float(b, -1.0f);
   nir_def *sx = nir_bcsel(b, nir_fge_imm(b, x, 0.0), one, neg),
           *sy = nir_bcsel(b, nir_fge_imm(b, y, 0.0), one, neg),
           *sz = nir_bcsel(b, nir_fge_imm(b, z, 0.0), one, neg);
   nir_def *xm3 = nir_replicate(b, xm, 3), *ym3 = nir_replicate(b, ym, 3);
   nir_def *down = nir_vec3(b, zero, neg, zero);

   /* +-X: s along -+z, t along -y; +-Y: s along x, t along +-z; +-Z: s along
    * +-x, t along -y */
   *n = nir_bcsel(b, xm3, nir_vec3(b, sx, zero, zero),
                  nir_bcsel(b, ym3, nir_vec3(b, zero, sy, zero),
                            nir_vec3(b, zero, zero, sz)));
   *u = nir_bcsel(b, xm3, nir_vec3(b, zero, zero, nir_fneg(b, sx)),
                  nir_bcsel(b, ym3, nir_vec3(b, one, zero, zero),
                            nir_vec3(b, sz, zero, zero)));
   *v = nir_bcsel(b, xm3, down,
                  nir_bcsel(b, ym3, nir_vec3(b, zero, zero, sy), down));
}

/* a direction's (s, t) on the face GL picks for it, and the face's basis
 * (cube_face); d 32-bit */
static nir_def *
cube_face_st(nir_builder *b, nir_def *d, nir_def **n, nir_def **u,
             nir_def **v)
{
   cube_face(b, d, n, u, v);
   nir_def *ma = nir_frcp(b, nir_fdot(b, d, *n));

   return nir_fadd_imm(
      b,
      nir_fmul_imm(b,
                   nir_vec2(b, nir_fmul(b, nir_fdot(b, d, *u), ma),
                            nir_fmul(b, nir_fdot(b, d, *v), ma)),
                   0.5),
      0.5);
}

/* where filter_taps' four taps read */
struct taps_at {
   nir_def *sz;    /* texels a side (2 floats); NULL: (s, t) in texels */
   nir_def *coord; /* the sample's coordinate (a 2D array's layer) */
   bool array;
   nir_def *fn, *fu, *fv; /* a cube face's basis (cube_face); NULL: no cube */
   /* the taps' level (they become txl, read with NEAREST: SGX_TEX_FETCH);
    * NULL: the sample's own */
   nir_def *lod;
   /* a tap past a cube face's corner reads the mean of the other three, as
    * GL's seamless filtering has it */
   bool corners;
   /* where true, NEAREST: the tap nearest (s, t) alone (its weight rounded) */
   nir_def *nearest;
};

/* LINEAR as four taps of tex at the texel centers around (s, t), mixed
 * here: each tap a copy of tex at its own coordinate.  A cube's taps are
 * turned back into directions: a tap past the face's edge points into the
 * face beside it, where the sampler finds the texel across the edge */
static nir_def *
filter_taps(nir_builder *b, nir_tex_instr *tex, int ci, nir_def *st,
            const struct taps_at *a)
{
   nir_def *u = nir_fadd_imm(b, a->sz ? nir_fmul(b, st, a->sz) : st, -0.5);
   nir_def *i0 = nir_ffloor(b, u);
   nir_def *f = nir_fsub(b, u, i0);
   nir_def *t[4], *corner[4];

   if (a->nearest)
      f = nir_bcsel(b, nir_replicate(b, a->nearest, 2),
                    nir_ffloor(b, nir_fadd_imm(b, f, 0.5)), f);
   unsigned n = tex->def.num_components;

   for (unsigned k = 0; k < 4; k++) {
      nir_tex_instr *tap = nir_instr_as_tex(nir_instr_clone(b->shader, &tex->instr));
      nir_def *c =
         nir_fadd(b, i0, nir_imm_vec2(b, (k & 1) + 0.5f, (k >> 1) + 0.5f));

      /* the coordinate before the tap that reads it */
      if (a->sz)
         c = nir_fdiv(b, c, a->sz);
      if (a->array)
         c = nir_vec3(b, nir_channel(b, c, 0), nir_channel(b, c, 1),
                      nir_channel(b, a->coord, 2));
      corner[k] = NULL;
      /* the tap's direction: n + (2s - 1) u + (2t - 1) v */
      if (a->fn) {
         nir_def *e = nir_fadd_imm(b, nir_fmul_imm(b, c, 2.0), -1.0);

         if (a->corners) {
            nir_def *ae = nir_fabs(b, e);

            nir_def *one = nir_imm_float(b, 1.0f);

            /* past both edges */
            corner[k] = nir_iand(b, nir_flt(b, one, nir_channel(b, ae, 0)),
                                 nir_flt(b, one, nir_channel(b, ae, 1)));
         }
         c = nir_fadd(b, a->fn,
                      nir_fadd(b, nir_fmul(b, a->fu, nir_channel(b, e, 0)),
                               nir_fmul(b, a->fv, nir_channel(b, e, 1))));
         c = nir_f2fN(b, c, tex->src[ci].src.ssa->bit_size);
      }
      nir_builder_instr_insert(b, &tap->instr);
      nir_src_rewrite(&tap->src[ci].src, c);
      if (a->lod) {
         nir_src_rewrite(&tap->src[nir_tex_instr_src_index(tap, nir_tex_src_lod)].src,
                         a->lod);
         tap->backend_flags |= SGX_TEX_FETCH;
      }
      t[k] = &tap->def;
   }
   if (a->corners) {
      nir_def *sum = nir_fadd(b, nir_fadd(b, t[0], t[1]), nir_fadd(b, t[2], t[3]));

      for (unsigned k = 0; k < 4; k++)
         t[k] = nir_bcsel(b, nir_replicate(b, corner[k], n),
                          nir_fmul_imm(b, nir_fsub(b, sum, t[k]), 1.0 / 3.0),
                          t[k]);
   }
   unsigned bits = tex->def.bit_size;
   nir_def *fx = nir_f2fN(b, nir_replicate(b, nir_channel(b, f, 0), n), bits);
   nir_def *fy = nir_f2fN(b, nir_replicate(b, nir_channel(b, f, 1), n), bits);

   return nir_flrp(b, nir_flrp(b, t[0], t[1], fx), nir_flrp(b, t[2], t[3], fx),
                   fy);
}

/* whether lower_srgb_filter takes a sample of one of the units: a plain
 * texture() of a 2D, 2D array, rectangle or cube texture */
static bool
srgb_tap_ok(const nir_tex_instr *tex, uint32_t units)
{
   bool rect = tex->sampler_dim == GLSL_SAMPLER_DIM_RECT;
   bool array = tex->is_array && tex->sampler_dim == GLSL_SAMPLER_DIM_2D;
   bool cube = tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE;

   return tex->op == nir_texop_tex &&
          tex->texture_index < SGX_K_TEXSIZE_UNITS &&
          (units & (1u << tex->texture_index)) && !tex->is_shadow &&
          (!tex->is_array || array) &&
          nir_tex_instr_src_index(tex, nir_tex_src_coord) >= 0 &&
          tex->coord_components == (array || cube ? 3u : 2u) &&
          (tex->sampler_dim == GLSL_SAMPLER_DIM_2D || rect || cube) &&
          nir_tex_instr_src_index(tex, nir_tex_src_projector) < 0 &&
          nir_tex_instr_src_index(tex, nir_tex_src_bias) < 0 &&
          nir_tex_instr_src_index(tex, nir_tex_src_offset) < 0;
}

/* The units with a filtered sample lower_srgb_filter doesn't take
 * (textureOffset, textureLod, a bias, a vertex shader's txl): the TPU
 * filters every sample of those, before the decode */
static uint32_t
srgb_untapped(nir_shader *nir, uint32_t units)
{
   uint32_t out = 0;

   nir_foreach_function_impl(impl, nir) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_tex)
               continue;
            nir_tex_instr *tex = nir_instr_as_tex(instr);

            if ((tex->op == nir_texop_tex || tex->op == nir_texop_txb ||
                 tex->op == nir_texop_txl || tex->op == nir_texop_txd) &&
                tex->texture_index < 32 &&
                (units >> tex->texture_index & 1) && !srgb_tap_ok(tex, units))
               out |= 1u << tex->texture_index;
         }
      }
   }
   return out;
}

static bool
lower_srgb_filter(nir_builder *b, nir_instr *instr, void *data)
{
   uint32_t units = *(const uint32_t *)data;

   if (instr->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *tex = nir_instr_as_tex(instr);

   if (!srgb_tap_ok(tex, units))
      return false;
   int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   bool rect = tex->sampler_dim == GLSL_SAMPLER_DIM_RECT;
   /* a 2D array: s and t are filtered, the layer isn't (a tap keeps the
    * coordinate's third component as it is) */
   bool array = tex->is_array && tex->sampler_dim == GLSL_SAMPLER_DIM_2D;
   bool cube = tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE;

   b->cursor = nir_before_instr(instr);
   /* in texels: a rectangle texture's coordinates already are */
   nir_def *sz =
      rect ? NULL
           : nir_load_uniform(b, 2, 32, nir_imm_int(b, 0),
                              .base = SGX_K_TEXSIZE + 2 * tex->texture_index,
                              .range = 2, .dest_type = nir_type_float32);
   struct taps_at at = {.sz = sz, .coord = tex->src[ci].src.ssa,
                        .array = array};
   nir_def *st = at.coord;

   if (cube) {
      at.coord = nir_f2f32(b, at.coord);
      st = cube_face_st(b, at.coord, &at.fn, &at.fu, &at.fv);
   }
   nir_def_replace(&tex->def, filter_taps(b, tex, ci, st, &at));
   return true;
}

/* A float-plane texture's LINEAR filter at the LOD the shader works out.
 * As lower_srgb_filter it takes the four texels in the shader (the TPU reads
 * F32 words NEAREST), but it also works out the sample's LOD, as
 * lower_dep_lod: log2 of the longer coarse derivative scaled by the base
 * level's size (cube_lod for a cube), the shader's bias (2^bias on the
 * gradients), plus the sampler's bias, clamped to its MIN_LOD / MAX_LOD from
 * SGX_K_LOD + 3u.  A NEAREST mip filter takes floor(lod + 0.5), a LINEAR one
 * floor(lod) and floor(lod) + 1 mixed by lod's fraction; at or below 0
 * (0.5 when the mag filter is LINEAR and the min one NEAREST with a mipmap
 * mode, dEQP's GLES2 reference) the magnification filter at level 0 is used.
 * Every tap is a txl at its level, so the levels aren't the one the sampler
 * would pick for the sample as a whole.  A cube's taps are directions
 * n + (2s - 1)u + (2t - 1)v on the face cube_face picks, so a tap past a
 * face's edge lands in the face beside it: the seamless filtering this
 * driver does for cubes (sgx_cubeplanes) is kept.  2D array taps keep the
 * layer; a rectangle's coordinates are already texels.
 * data: the four plane_filter_data masks.
 */
static nir_def *tex_size_f(nir_builder *b, nir_tex_instr *tex, unsigned c);
static nir_def *cube_lod(nir_builder *b, nir_tex_instr *tex, nir_def *coord,
                         nir_def *dx, nir_def *dy, bool exact);
static nir_def *cube_lod_n(nir_builder *b, nir_tex_instr *tex, nir_def *coord,
                           nir_def *dx, nir_def *dy, nir_def *n);
static nir_def *grad_lod(nir_builder *b, nir_tex_instr *tex, nir_def *dx,
                         nir_def *dy);
static nir_def *npot_state(nir_builder *b, unsigned u, nir_def *l, bool strided,
                           bool volume, nir_def *layer_off);

struct plane_filter_data {
   uint32_t units;   /* float-plane units filtered here */
   uint32_t mag_lin; /* those whose magnification filter is LINEAR */
   uint32_t min_lin; /* those whose minification filter is LINEAR */
   uint32_t mip_lin; /* those whose mip filter is LINEAR */
   uint32_t mipped;  /* those whose min filter has a mipmap mode */
   uint32_t half;    /* ES 2.0's half-level magnification cut-off */
   uint32_t npot;    /* volumes whose levels npot_state addresses */
   uint32_t wrap_rep, wrap_mir; /* its s and t wrap bits (2 per unit) */
   uint32_t wrap_r_rep, wrap_r_mir; /* and the volume axis (1 per unit) */
   bool host_tiled;  /* SGX530: keep its old paths */
   uint32_t srgb;    /* sRGB units (sgx_tex_srgb_levels) */
};

/* one level's texel a NEAREST sample reads at (s, t) (or (s, t, r) for a
 * volume), or the two/four/eight a LINEAR one mixes, as txl taps at that
 * level; off, the texel offset (or NULL), in that level's texels.  A 2D
 * array's taps are (s, t) with the sample's layer, a volume's three axes. */
static nir_def *
plane_texels(nir_builder *b, nir_tex_instr *tex, nir_def *coord, nir_def *fn,
             nir_def *fu, nir_def *fv, nir_def *st, nir_def *sz, nir_def *off,
             bool rect, bool array, bool cube, bool volume, nir_def *level,
             bool linear, const struct plane_filter_data *d)
{
   unsigned nc = volume ? 3 : 2;
   nir_def *size = NULL;

   if (!rect) {
      /* the level's size per axis: a mipmap level is u_minify (floor, and at
       * least one texel), not a plain half here and half there: an NPOT
       * volume's 3x7x5 levels are 3x7x5, 1x3x2 and 1x1x1 */
      nir_def *sc =
         nir_replicate(b, nir_fexp2(b, nir_fmul_imm(b, level, -1.0f)), nc);

      /* u_minify on SGX545 volumes only: 2D samples and the SGX530 keep
       * the plain half (u_minify cost an RGBA16F 2D sample 4%, and no dEQP
       * case covers an NPOT 2D float level) */
      size = d->host_tiled || !volume
                ? nir_fmul(b, sz, sc)
                : nir_fmax(b, nir_ffloor(b, nir_fmul(b, sz, sc)),
                           nir_replicate(b, nir_imm_float(b, 1.0f), nc));
   }
   nir_def *uv = rect ? st : nir_fmul(b, st, size);

   if (off)
      uv = nir_fadd(b, uv, off);
   nir_def *u = nir_fadd_imm(b, uv, -0.5f);
   /* LINEAR mixes the taps around a center, the lower one at
    * floor(s * size - 0.5); a NEAREST tap takes floor(s * size), GL's
    * texel a coordinate selects (half a texel over). */
   nir_def *i0 = nir_ffloor(b, linear ? u : uv);
   nir_def *f = nir_fsub(b, u, i0);
   unsigned ntaps = linear ? (volume ? 8 : 4) : 1;
   nir_def *tap[8];
   unsigned unit = tex->texture_index;

   for (unsigned k = 0; k < ntaps; k++) {
      nir_def *c;

      /* (one vector add: per-channel adds put extra moves in a 2D sample) */
      if (volume)
         c = nir_fadd(b, i0,
                      nir_imm_vec3(b, (k & 1) + 0.5f, ((k >> 1) & 1) + 0.5f,
                                   ((k >> 2) & 1) + 0.5f));
      else
         c = nir_fadd(b, i0,
                      nir_imm_vec2(b, (k & 1) + 0.5f, ((k >> 1) & 1) + 0.5f));

      if (!rect)
         c = nir_fdiv(b, c, size);
      /* a volume's s, t and r: the TPU wraps a plain 3D sample but not
       * these taps (measured: an RGBA16F volume at c > 1 read the neighboring
       * memory).  A 2D array's s and t are wrapped after this, by
       * lower_word32_wrap, which leaves its layer alone. */
      if (volume) {
         nir_def *cc[3];

         for (unsigned a = 0; a < 3; a++) {
            unsigned rep = a < 2 ? d->wrap_rep >> (2 * unit + a) & 1
                                 : d->wrap_r_rep >> unit & 1;
            unsigned mir = a < 2 ? d->wrap_mir >> (2 * unit + a) & 1
                                 : d->wrap_r_mir >> unit & 1;

            cc[a] = nir_channel(b, c, a);
            if (rep) {
               cc[a] = nir_ffract(b, cc[a]);
            } else if (mir) {
               /* m in [0, 2): m below 1, 2 - m from there */
               nir_def *m =
                  nir_fmul_imm(b, nir_ffract(b, nir_fmul_imm(b, cc[a], 0.5)),
                               2.0);

               cc[a] = nir_bcsel(b, nir_flt_imm(b, m, 1.0), m,
                                 nir_fsub_imm(b, 2.0, m));
            }
         }
         c = nir_vec3(b, cc[0], cc[1], cc[2]);
      }
      if (array)
         c = nir_vec3(b, nir_channel(b, c, 0), nir_channel(b, c, 1),
                      nir_channel(b, coord, 2));
      if (cube) {
         /* the tap's direction on the face: n + (2s - 1)u + (2t - 1)v */
         nir_def *e = nir_fadd_imm(b, nir_fmul_imm(b, c, 2.0), -1.0);

         c = nir_fadd(b, fn,
                      nir_fadd(b, nir_fmul(b, fu, nir_channel(b, e, 0)),
                               nir_fmul(b, fv, nir_channel(b, e, 1))));
         c = nir_f2fN(b, c, coord->bit_size);
      }
      /* an NPOT volume's level is its own state (w, h, d and address); it
       * is built before the clone is inserted so it dominates the read */
      nir_def *stt = NULL;

      if (volume && (d->npot >> unit & 1))
         stt = npot_state(b, unit, nir_f2i32(b, level), false, true, NULL);
      nir_tex_instr *tt =
         nir_instr_as_tex(nir_instr_clone(b->shader, &tex->instr));

      /* Insert before touching its sources: nir_instr_clone copies a src's
       * ssa but leaves its use_link empty, and nir_src_rewrite (or
       * nir_tex_instr_remove_src) needs the link nir_instr_insert makes.
       * lower_srgb_filter does the same in the other order. */
      nir_builder_instr_insert(b, &tt->instr);
      static const nir_tex_src_type drop[] = {
         nir_tex_src_lod, nir_tex_src_ddx, nir_tex_src_ddy,
         nir_tex_src_bias, nir_tex_src_min_lod, nir_tex_src_offset};

      for (unsigned i = 0; i < ARRAY_SIZE(drop); i++) {
         int j = nir_tex_instr_src_index(tt, drop[i]);

         if (j >= 0)
            nir_tex_instr_remove_src(tt, j);
      }
      nir_src_rewrite(
         &tt->src[nir_tex_instr_src_index(tt, nir_tex_src_coord)].src, c);
      tt->op = nir_texop_txl;
      nir_tex_instr_add_src(tt, nir_tex_src_lod, level);
      /* (the magnification taps' level 0 is a constant: any plane cube) */
      if (cube)
         tt->backend_flags |= SGX_TEX_LOD_REG;
      if (stt)
         nir_tex_instr_add_src(tt, nir_tex_src_texture_handle, stt);
      tap[k] = &tt->def;
   }
   if (!linear)
      return tap[0];
   unsigned n = tex->def.num_components;
   nir_def *fx = nir_replicate(b, nir_channel(b, f, 0), n);
   nir_def *fy = nir_replicate(b, nir_channel(b, f, 1), n);

   if (volume) {
      nir_def *fz = nir_replicate(b, nir_channel(b, f, 2), n);
      nir_def *z0 = nir_flrp(b, nir_flrp(b, tap[0], tap[1], fx),
                             nir_flrp(b, tap[2], tap[3], fx), fy);
      nir_def *z1 = nir_flrp(b, nir_flrp(b, tap[4], tap[5], fx),
                             nir_flrp(b, tap[6], tap[7], fx), fy);

      return nir_flrp(b, z0, z1, fz);
   }
   return nir_flrp(b, nir_flrp(b, tap[0], tap[1], fx),
                   nir_flrp(b, tap[2], tap[3], fx), fy);
}

/* whether lower_plane_filter_one takes tex: a filtered sample of one of
 * d's units it can work the LOD of */
static bool
plane_takes(const nir_tex_instr *tex, const struct plane_filter_data *d)
{
   unsigned u = tex->texture_index;
   bool rect = tex->sampler_dim == GLSL_SAMPLER_DIM_RECT;
   bool array = tex->is_array && tex->sampler_dim == GLSL_SAMPLER_DIM_2D;
   bool cube = tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE;
   bool volume = tex->sampler_dim == GLSL_SAMPLER_DIM_3D;
   int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);

   if ((volume && d->host_tiled) ||
       (tex->op != nir_texop_tex && tex->op != nir_texop_txb &&
        tex->op != nir_texop_txl && tex->op != nir_texop_txd) ||
       u >= SGX_K_TEXSIZE_UNITS || !(d->units >> u & 1) || tex->is_shadow ||
       (tex->is_array && !array) ||
       (tex->sampler_dim != GLSL_SAMPLER_DIM_2D && !rect && !cube && !volume) ||
       nir_tex_instr_src_index(tex, nir_tex_src_min_lod) >= 0 || ci < 0 ||
       tex->coord_components != (volume ? 3u : (array || cube ? 3u : 2u)) ||
       (d->host_tiled &&
        nir_tex_instr_src_index(tex, nir_tex_src_projector) >= 0) ||
       (tex->op == nir_texop_txl &&
        nir_tex_instr_src_index(tex, nir_tex_src_lod) < 0) ||
       (tex->op == nir_texop_txd &&
        (nir_tex_instr_src_index(tex, nir_tex_src_ddx) < 0 ||
         nir_tex_instr_src_index(tex, nir_tex_src_ddy) < 0)))
      return false;
   return true;
}

/* d's units with a filtered sample lower_plane_filter leaves to the TPU */
static uint32_t
plane_untaken(nir_shader *nir, const struct plane_filter_data *d)
{
   uint32_t out = 0;

   nir_foreach_function_impl (impl, nir) {
      nir_foreach_block (block, impl) {
         nir_foreach_instr (instr, block) {
            if (instr->type != nir_instr_type_tex)
               continue;
            nir_tex_instr *tex = nir_instr_as_tex(instr);

            if ((tex->op == nir_texop_tex || tex->op == nir_texop_txb ||
                 tex->op == nir_texop_txl || tex->op == nir_texop_txd) &&
                tex->texture_index < 32 &&
                (d->units >> tex->texture_index & 1) && !plane_takes(tex, d))
               out |= 1u << tex->texture_index;
         }
      }
   }
   return out;
}

static bool
lower_plane_filter_one(nir_builder *b, nir_tex_instr *tex,
                       const struct plane_filter_data *d)
{
   nir_instr *instr = &tex->instr;
   unsigned u = tex->texture_index;
   bool rect = tex->sampler_dim == GLSL_SAMPLER_DIM_RECT;
   bool array = tex->is_array && tex->sampler_dim == GLSL_SAMPLER_DIM_2D;
   bool cube = tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE;
   bool volume = tex->sampler_dim == GLSL_SAMPLER_DIM_3D;

   if (volume && d->host_tiled)
      return false;
   if ((tex->op != nir_texop_tex && tex->op != nir_texop_txb &&
        tex->op != nir_texop_txl && tex->op != nir_texop_txd) ||
       u >= SGX_K_TEXSIZE_UNITS || !(d->units >> u & 1) || tex->is_shadow ||
       (tex->is_array && !array) ||
       (tex->sampler_dim != GLSL_SAMPLER_DIM_2D && !rect && !cube && !volume) ||
       nir_tex_instr_src_index(tex, nir_tex_src_min_lod) >= 0)
      return false;
   int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);

   if (ci < 0 ||
       tex->coord_components != (volume ? 3u : (array || cube ? 3u : 2u)))
      return false;
   b->cursor = nir_before_instr(instr);
   nir_def *coord = nir_f2f32(b, tex->src[ci].src.ssa);
   /* a projected sample: the coordinate divided here, as lower_lod_ctl's
    * and lower_unit_txp's (an array's layer is not divided); the SGX530
    * keeps its old path */
   int pi = nir_tex_instr_src_index(tex, nir_tex_src_projector);

   if (pi >= 0) {
      if (d->host_tiled)
         return false;
      nir_def *q = nir_frcp(b, nir_f2f32(b, tex->src[pi].src.ssa));
      unsigned nq = tex->coord_components - (array ? 1u : 0u);
      nir_def *comp[4];

      for (unsigned i = 0; i < tex->coord_components; i++)
         comp[i] = i < nq ? nir_fmul(b, nir_channel(b, coord, i), q)
                          : nir_channel(b, coord, i);
      coord = nir_vec(b, comp, tex->coord_components);
      nir_tex_instr_remove_src(tex, pi);
   }
   int oi = nir_tex_instr_src_index(tex, nir_tex_src_offset);
   nir_def *sz = NULL;

   if (!rect) {
      /* s and t from one load, as before; a volume's depth from txs */
      sz = nir_load_uniform(b, 2, 32, nir_imm_int(b, 0),
                            .base = SGX_K_TEXSIZE + 2 * u, .range = 2,
                            .dest_type = nir_type_float32);
      if (volume)
         sz = nir_vec3(b, nir_channel(b, sz, 0), nir_channel(b, sz, 1),
                       tex_size_f(b, tex, 2));
   }
   nir_def *fn = NULL, *fu = NULL, *fv = NULL;
   bool vertex = b->shader->info.stage != MESA_SHADER_FRAGMENT;
   /* (a cube sample has no offset) */
   unsigned nco = volume ? 3u : 2u;
   nir_def *off = oi >= 0 && !cube
                     ? nir_i2f32(b, nir_trim_vector(b, tex->src[oi].src.ssa, nco))
                     : NULL;
   nir_def *st = array && !cube ? nir_trim_vector(b, coord, 2) : coord;

   if (cube) {
      cube_face(b, coord, &fn, &fu, &fv);
      nir_def *ma = nir_frcp(b, nir_fdot(b, coord, fn));

      st = nir_fadd_imm(
         b,
         nir_fmul_imm(b,
                      nir_vec2(b, nir_fmul(b, nir_fdot(b, coord, fu), ma),
                               nir_fmul(b, nir_fdot(b, coord, fv), ma)),
                      0.5),
         0.5);
   }
   /* (the implicit LOD of a vertex sample is 0: it has no derivatives) */
   nir_def *lod;

   if (tex->op == nir_texop_txl) {
      int li = nir_tex_instr_src_index(tex, nir_tex_src_lod);

      if (li < 0)
         return false;
      lod = nir_f2f32(b, tex->src[li].src.ssa);
   } else if (vertex && tex->op != nir_texop_txd) {
      lod = nir_imm_float(b, 0.0f);
   } else {
      /* a 2D array's layer is not part of the LOD (its derivatives are of
       * s and t alone; a layer varying across the quad divides in the
       * sampler, not in the mip choice) */
      bool array2 = array && !d->host_tiled;
      nir_def *lcoord = array2 ? nir_trim_vector(b, coord, 2) : coord;
      nir_def *dx, *dy;

      if (tex->op == nir_texop_txd) {
         int xi = nir_tex_instr_src_index(tex, nir_tex_src_ddx);
         int yi = nir_tex_instr_src_index(tex, nir_tex_src_ddy);

         if (xi < 0 || yi < 0)
            return false;
         dx = nir_f2f32(b, tex->src[xi].src.ssa);
         dy = nir_f2f32(b, tex->src[yi].src.ssa);
         if (array2) {
            dx = nir_trim_vector(b, dx, 2);
            dy = nir_trim_vector(b, dy, 2);
         }
      } else {
         dx = nir_ddx_coarse(b, lcoord);
         dy = nir_ddy_coarse(b, lcoord);
      }
      int bi = nir_tex_instr_src_index(tex, nir_tex_src_bias);

      if (bi >= 0) {
         nir_def *s = nir_fexp2(b, nir_f2f32(b, tex->src[bi].src.ssa));

         dx = nir_fmul(b, dx, s);
         dy = nir_fmul(b, dy, s);
      }
      lod = cube ? cube_lod(b, tex, coord, dx, dy,
                            tex->op == nir_texop_txd || bi >= 0)
                 : grad_lod(b, tex, dx, dy);
      /* the sampler's bias (SGX_K_LOD + 3u, fill_consts) */
      lod = nir_fadd(b, lod,
                     nir_load_uniform(b, 1, 32, nir_imm_int(b, 0),
                                      .base = SGX_K_LOD + 3 * u, .range = 1,
                                      .dest_type = nir_type_float32));
   }
   nir_def *lo_min =
      nir_load_uniform(b, 1, 32, nir_imm_int(b, 0),
                       .base = SGX_K_LOD + 3 * u + 1, .range = 1,
                       .dest_type = nir_type_float32);
   nir_def *lo_max =
      nir_load_uniform(b, 1, 32, nir_imm_int(b, 0),
                       .base = SGX_K_LOD + 3 * u + 2, .range = 1,
                       .dest_type = nir_type_float32);

   lod = nir_fmin(b, nir_fmax(b, lod, lo_min), lo_max);
   bool mag_lin = d->mag_lin >> u & 1, min_lin = d->min_lin >> u & 1;
   bool mip_lin = d->mip_lin >> u & 1, mipped = d->mipped >> u & 1;
   /* ES 2.0's reference magnifies up to half a level when the mag filter is
    * LINEAR and the min filter NEAREST with a mipmap mode; ES 3.0 (the
    * sampler's seamless flag) magnifies at LOD 0 and below (GLES 3.0
    * section 3.8.10) */
   float mag_top = (d->host_tiled ? mag_lin && !min_lin && mipped
                                  : (d->half >> u & 1))
                      ? 0.501f
                      : 0.0f;
   nir_def *l0, *l1 = NULL, *mw = NULL;

   if (!mipped) {
      l0 = nir_imm_float(b, 0.0f);
   } else if (mip_lin) {
      nir_def *fl = nir_ffloor(b, lod);

      /* a level below 0 is level 0, where a magnified sample's taps read */
      l0 = nir_fmax(b, nir_fmax(b, fl, lo_min), nir_imm_float(b, 0.0f));
      l1 = nir_fmax(b, nir_fmin(b, nir_fadd_imm(b, fl, 1.0f), lo_max),
                    nir_imm_float(b, 0.0f));
      mw = nir_fsub(b, lod, fl);
   } else {
      /* a hair over: a level between two rounds up, as floor(lod + 0.5) */
      l0 = nir_ffloor(b, nir_fadd_imm(b, lod, 0.501f));
      l0 = nir_fmax(b, nir_fmax(b, l0, lo_min), nir_imm_float(b, 0.0f));
   }
   nir_def *r = plane_texels(b, tex, coord, fn, fu, fv, st, sz, off, rect,
                             array, cube, volume, l0, min_lin, d);

   /* The second level's weight, and 0 wherever the level-0 filter alone is
    * the answer: a magnified sample (lod at or below the cutoff) and one on
    * a level's texels (fraction 0).  Its taps are read when it isn't 0 --
    * each is a dependent read of four word chains, and the magnification
    * case is the common one (a full-screen quad of a texture smaller than
    * the viewport: dEQP's texture.filtering.*, a model viewer's near
    * geometry).  The mix goes on with this same 0, so a pixel that runs the
    * then-side anyway -- which a branch whose instances disagree may
    * (docs/ISA.md, "a divergent branch") -- is mixed to the level-0 value
    * and the branch can only save reads, not change a value. */
   if (mipped && mip_lin) {
      nir_def *w = nir_bcsel(b, nir_flt(b, nir_imm_float(b, mag_top), lod),
                             mw, nir_imm_float(b, 0.0f));
      /* (not around a 2D array's taps, with or without a level table:
       * lower_tex_array gives each pixel of a quad its own layer only
       * outside divergent flow, and in the branch a quad whose layers
       * differ read one; dEQP-GLES3 filtering.2d_array.formats float
       * *_mipmap_linear) */
      nir_if *nif = array ? NULL
                          : nir_push_if(b, nir_flt(b, nir_imm_float(b, 0.0f), w));
      nir_def *l1r = plane_texels(b, tex, coord, fn, fu, fv, st, sz, off,
                                  rect, array, cube, volume, l1, min_lin, d);
      unsigned n = tex->def.num_components;
      nir_def *blend = nir_flrp(b, r, l1r, nir_replicate(b, w, n));

      if (nif) {
         nir_pop_if(b, nif);
         r = nir_if_phi(b, blend, r);
      } else {
         r = blend;
      }
   }
   if (mag_lin != min_lin) {
      /* (both filters, picked: the two differ, which is the rarer case, and a
       * branch here would hand a minified pixel the magnification filter) */
      nir_def *magr = plane_texels(b, tex, coord, fn, fu, fv, st, sz, off,
                                   rect, array, cube, volume,
                                   nir_imm_float(b, 0.0f), mag_lin, d);

      r = nir_bcsel(b, nir_fge(b, nir_imm_float(b, mag_top), lod), magr, r);
   }
   nir_def_replace(&tex->def, r);
   return true;
}

/* lower_plane_filter_one over a whole shader.  Not a
 * nir_shader_instructions_pass: a lowered sample's work splits its block
 * around the ifs that guard the taps, so the samples are taken first (a
 * lowered one adds tex instructions of its own -- the taps -- and they are
 * not to be lowered again) and then each is done. */
static bool
lower_plane_filter(nir_function_impl *impl, const struct plane_filter_data *d)
{
   bool progress = false;
   unsigned n = 0, max = 0;
   nir_instr **todo = NULL;

   nir_foreach_block (block, impl) {
      nir_foreach_instr (instr, block) {
         if (instr->type != nir_instr_type_tex)
            continue;
         if (n == max) {
            nir_instr **bigger;

            max = max ? max * 2 : 8;
            if (!(bigger = realloc(todo, max * sizeof(*todo)))) {
               free(todo);
               return nir_progress(false, impl, nir_metadata_none);
            }
            todo = bigger;
         }
         todo[n++] = instr;
      }
   }
   nir_builder b = nir_builder_create(impl);

   for (unsigned i = 0; i < n; i++) {
      b.cursor = nir_before_instr(todo[i]);
      progress |= lower_plane_filter_one(&b, nir_instr_as_tex(todo[i]), d);
   }
   free(todo);
   return nir_progress(progress, impl, nir_metadata_none);
}

/* REPEAT and MIRRORED_REPEAT on a texture stored as F32 words
 * (sgx_tex_word32: depth, R32, the RG32 / RGBA32 and float planes): it is
 * read strided (T1 layout 6), and there the TPU doesn't wrap as the T0 codes
 * say (measured: RGBA16F and RGBA32F sampled over [-0.5, 1.5] are wrong in
 * every pixel outside [0, 1]; R32F in one axis), so the coordinate is
 * wrapped here and the TPU clamps (sgx_texture.c).  After
 * lower_srgb_filter, so each of a LINEAR filter's taps is wrapped on its
 * own; exact for the texel a NEAREST read picks.  A projected sample comes
 * here divided (lower_unit_txp), and an offset added in.  1D samples, and
 * units from 16, aren't wrapped: they keep the TPU's clamp.  A 2D array's s and t are; its layer
 * isn't (the coordinate's third component is left alone), as GL wraps the
 * layer's lookup separately (clamped to the layers it has).
 * A fragment sample whose level the program picks (npot_levels) takes it
 * from derivatives of the coordinate before the wrap, as a txd: the
 * wrapped one jumps by a whole texture at each repeat and folds at each
 * mirror, and a quad across either would pick a far level (glcts
 * texture_repeat_mode's depth cases).
 * data: the shader variant (wrap_rep, wrap_mir). */
static bool
lower_word32_wrap(nir_builder *b, nir_instr *instr, void *data)
{
   const struct sgx_pipe_shader *so = data;

   if (instr->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *tex = nir_instr_as_tex(instr);
   int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   unsigned u = tex->texture_index;

   if (u >= 16 || ci < 0 || tex->sampler_dim != GLSL_SAMPLER_DIM_2D ||
       tex->src[ci].src.ssa->num_components < 2 ||
       nir_tex_instr_is_query(tex) || tex->op == nir_texop_txf ||
       tex->op == nir_texop_txf_ms ||
       nir_tex_instr_src_index(tex, nir_tex_src_projector) >= 0 ||
       !((so->wrap_rep | so->wrap_mir) >> (2 * u) & 3))
      return false;
   b->cursor = nir_before_instr(instr);
   nir_def *coord = tex->src[ci].src.ssa;
   nir_def *c[NIR_MAX_VEC_COMPONENTS];

   if (b->shader->info.stage == MESA_SHADER_FRAGMENT && (so->npot >> u & 1) &&
       (tex->op == nir_texop_tex || tex->op == nir_texop_txb)) {
      nir_def *st = nir_trim_vector(b, coord, 2);
      nir_def *dx = nir_ddx_coarse(b, st), *dy = nir_ddy_coarse(b, st);
      int bi = nir_tex_instr_src_index(tex, nir_tex_src_bias);

      if (bi >= 0) {
         nir_def *k = nir_f2fN(b, nir_fexp2(b, nir_f2f32(b, tex->src[bi].src.ssa)),
                               st->bit_size);

         dx = nir_fmul(b, dx, k);
         dy = nir_fmul(b, dy, k);
         nir_tex_instr_remove_src(tex, bi);
      }
      tex->op = nir_texop_txd;
      nir_tex_instr_add_src(tex, nir_tex_src_ddx, dx);
      nir_tex_instr_add_src(tex, nir_tex_src_ddy, dy);
      ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   }
   /* an offset is added before the wrap, in texels of the base level (the
    * TPU would add it after the wrap, to a clamped coordinate) */
   int oi = nir_tex_instr_src_index(tex, nir_tex_src_offset);
   nir_def *off = NULL, *sz = NULL;

   if (oi >= 0) {
      off = nir_i2f32(b, tex->src[oi].src.ssa);
      sz = nir_load_uniform(b, 2, 32, nir_imm_int(b, 0),
                            .base = SGX_K_TEXSIZE + 2 * u, .range = 2,
                            .dest_type = nir_type_float32);
      nir_tex_instr_remove_src(tex, oi);
      ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   }
   for (unsigned i = 0; i < coord->num_components; i++) {
      c[i] = nir_channel(b, coord, i);
      if (i > 1)
         continue;
      if (off)
         c[i] = nir_f2fN(b,
                         nir_fadd(b, nir_f2f32(b, c[i]),
                                  nir_fdiv(b, nir_channel(b, off, i),
                                           nir_channel(b, sz, i))),
                         coord->bit_size);
      if (so->wrap_rep >> (2 * u + i) & 1) {
         c[i] = nir_ffract(b, c[i]);
      } else if (so->wrap_mir >> (2 * u + i) & 1) {
         /* m in [0, 2): m below 1, 2 - m from there (1 itself the last
          * texel: the TPU clamps it) */
         nir_def *m = nir_fmul_imm(b, nir_ffract(b, nir_fmul_imm(b, c[i], 0.5)),
                                   2.0);
         c[i] = nir_bcsel(b, nir_flt_imm(b, m, 1.0), m,
                          nir_fsub_imm(b, 2.0, m));
      }
   }
   nir_src_rewrite(&tex->src[ci].src, nir_vec(b, c, coord->num_components));
   return true;
}

/* CLAMP_TO_BORDER (and GL_CLAMP under LINEAR at one level, gl_clamp): the
 * TPU has no border mode
 * (docs/TEX.md section 13), so it clamps and the program puts the
 * sampler's border color (SGX_K_BORDER + 4u, filled from the view's
 * format: floats, or an integer view's raw words) in place of a sample
 * outside the texture on a border axis: s < 0 or s >= 1 (a rectangle's
 * size).  That is the texel NEAREST picks at any level.  LINEAR at one
 * level mixes the border in by its weight (border_lin), or comes here as
 * lower_srgb_filter's four taps (a 3D texture's r, one filter NEAREST, float
 * planes), each tap past the edge taking the border before the weights mix.  Before
 * nir_lower_tex, whose swizzle goes on the texel alone: the border comes in
 * swizzled by st (texture_border_color_quirk, sgx_screen.c).
 * A projected sample stays projected, so the TPU's read isn't a dependent
 * one: only the tests and weights here divide.  One with an offset, a
 * shadow sample and a cube map keep the clamp.  A border of 0 (GL's
 * default, border_zero) needs no constant: the sample times its weight.
 * In a program whose arithmetic the compiler runs in F16 (fs_mediump) the
 * weight is rounded to F16 once, so that the texel and what it feeds stay
 * F16 (an F32 operand keeps the whole product F32).
 * data: struct border_data. */
struct border_data {
   uint64_t border;                  /* sgx_pipe_shader's */
   uint64_t gl_clamp;                /* sgx_pipe_shader's: GL_CLAMP axes (0 for a USSE2 program) */
   uint32_t border_lin, border_zero;
   bool mediump;
   /* a USSE2 program's: the colors and the sizes are immediates from it, not the driver's
    * constants; NULL for the other cores */
   const struct sgx_usse2_spec *spec;
};

/* a LINEAR filter's border weights of a w x h texture (lower_border's keep), as SGX_K_BORDER_W
 * holds them: per axis -size and 0.5 + size / 2 */
static nir_def *
border_weight_imm(nir_builder *b, const uint16_t size[2])
{
   return nir_imm_vec4(b, -(float)size[0], 0.5f + (float)size[0] / 2.0f, -(float)size[1],
                       0.5f + (float)size[1] / 2.0f);
}

static bool
lower_border(nir_builder *b, nir_instr *instr, void *data)
{
   const struct border_data *bd = data;

   if (instr->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *tex = nir_instr_as_tex(instr);
   int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   unsigned u = tex->texture_index;
   bool rect = tex->sampler_dim == GLSL_SAMPLER_DIM_RECT;

   if (u >= SGX_K_BORDER_UNITS || ci < 0 || !(bd->border >> (3 * u) & 7) ||
       tex->is_shadow || tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE ||
       nir_tex_instr_is_query(tex) || tex->op == nir_texop_txf ||
       tex->op == nir_texop_txf_ms || tex->op == nir_texop_tg4 ||
       nir_tex_instr_src_index(tex, nir_tex_src_offset) >= 0)
      return false;
   b->cursor = nir_before_instr(instr);
   nir_def *coord = nir_f2f32(b, tex->src[ci].src.ssa);
   int pi = nir_tex_instr_src_index(tex, nir_tex_src_projector);

   nir_def *raw = coord, *rq = NULL;

   if (pi >= 0) {
      rq = nir_frcp(b, nir_f2f32(b, tex->src[pi].src.ssa));
      coord = nir_fmul(b, coord, rq);
   }
   unsigned axes = MIN2(tex->coord_components - tex->is_array, 3);
   nir_def *sz =
      !rect ? NULL
      : bd->spec ? nir_imm_vec2(b, bd->spec->border_size[u][0], bd->spec->border_size[u][1])
                 : nir_load_uniform(b, 2, 32, nir_imm_int(b, 0),
                                    .base = SGX_K_TEXSIZE + 2 * u, .range = 2,
                                    .dest_type = nir_type_float32);
   nir_def *out = nir_imm_false(b);

   for (unsigned i = 0; i < axes; i++) {
      if (!(bd->border >> (3 * u + i) & 1) || (bd->gl_clamp >> (3 * u + i) & 1))
         continue;
      nir_def *c = nir_channel(b, coord, i);
      nir_def *hi = rect ? nir_channel(b, sz, i) : nir_imm_float(b, 1.0f);

      out = nir_ior(b, out, nir_ior(b, nir_flt_imm(b, c, 0.0), nir_fge(b, c, hi)));
   }
   /* LINEAR at one level, the TPU clamping to the edge: a texel's weight
    * past the edge is the border's.  Per axis that is 0.5 - x below 0.5
    * texel and x - (w - 0.5) above w - 0.5 (x in texels), so the sample keeps
    * the product of 1 minus each: sat(0.5 + w / 2 - w |s - 0.5|), the
    * constants from SGX_K_BORDER_W and s - 0.5 one fmad of the projected
    * coordinate, or sat(0.5 + w / 2 - |x - w / 2|) for a rectangle.  A
    * GL_CLAMP axis (gl_clamp) takes the coordinate clamped to the texture
    * first, as GL does: at most half the border, at the edge */
   nir_def *keep = NULL;

   if ((bd->border_lin >> u & 1) &&
       (tex->op == nir_texop_tex || tex->op == nir_texop_txb ||
        tex->op == nir_texop_txl || tex->op == nir_texop_txd)) {
      nir_def *wk =
         rect ? NULL
         : bd->spec ? border_weight_imm(b, bd->spec->border_size[u])
                    : nir_load_uniform(b, 4, 32, nir_imm_int(b, 0),
                                       .base = SGX_K_BORDER_W + 4 * u, .range = 4,
                                       .dest_type = nir_type_float32);

      for (unsigned i = 0; i < MIN2(axes, 2); i++) {
         if (!(bd->border >> (3 * u + i) & 1))
            continue;
         nir_def *k;
         bool clamp = bd->gl_clamp >> (3 * u + i) & 1;

         if (rect) {
            nir_def *hw = nir_fmul_imm(b, nir_channel(b, sz, i), 0.5f);
            nir_def *x = nir_channel(b, coord, i);

            if (clamp)
               x = nir_fmin(b, nir_fmax(b, x, nir_imm_float(b, 0.0f)),
                            nir_channel(b, sz, i));
            k = nir_fsub(b, nir_fadd_imm(b, hw, 0.5f),
                         nir_fabs(b, nir_fsub(b, x, hw)));
         } else {
            nir_def *c = nir_channel(b, raw, i);
            nir_def *d = clamp ? nir_fadd_imm(b, nir_fsat(b, rq ? nir_fmul(b, c, rq) : c),
                                              -0.5f)
                         : rq ? nir_ffma(b, c, rq, nir_imm_float(b, -0.5f))
                              : nir_fadd_imm(b, c, -0.5f);

            k = nir_ffma(b, nir_fabs(b, d), nir_channel(b, wk, 2 * i),
                         nir_channel(b, wk, 2 * i + 1));
         }
         k = nir_fsat(b, k);
         keep = keep ? nir_fmul(b, keep, k) : k;
      }
      if (keep && bd->mediump)
         keep = nir_f2f32(b, nir_f2f16(b, keep));
   }
   b->cursor = nir_after_instr(instr);
   nir_alu_type t = nir_alu_type_get_base_type(tex->dest_type);
   unsigned n = tex->def.num_components, bits = tex->def.bit_size;

   if (bd->border_zero >> u & 1) {
      nir_def *v =
         keep ? nir_fmul(b, &tex->def,
                         nir_f2fN(b, nir_replicate(b, keep, n), bits))
              : nir_bcsel(b, out, nir_imm_zero(b, n, bits), &tex->def);

      nir_def_rewrite_uses_after(&tex->def, v);
      return true;
   }
   const float *col = bd->spec ? bd->spec->border_color[u] : NULL;
   nir_def *bc =
      col ? nir_imm_vec4(b, col[0], col[1], col[2], col[3])
          : nir_load_uniform(b, 4, 32, nir_imm_int(b, 0), .base = SGX_K_BORDER + 4 * u,
                             .range = 4,
                             .dest_type = t == nir_type_float ? nir_type_float32
                                                              : nir_type_int32);

   bc = nir_trim_vector(b, bc, n);
   if (t == nir_type_float)
      bc = nir_f2fN(b, bc, bits);
   else if (bits != 32)
      bc = nir_u2uN(b, bc, bits);
   nir_def *v =
      keep ? nir_flrp(b, bc, &tex->def,
                      nir_f2fN(b, nir_replicate(b, keep, n), bits))
           : nir_bcsel(b, out, bc, &tex->def);

   nir_def_rewrite_uses_after(&tex->def, v);
   return true;
}

/* A texel of an snorm texture (sgx_tex_snorm), stored offset binary: the
 * unorm value v the TPU returns (filtered: the map is linear) is
 * (v * 255 - 128) / 127, clamped to -1 as GL clamps -128.  After
 * nir_lower_tex: the view's swizzle then reads the decoded texel, and its 0
 * and 1 are GL's own.  data: the units. */
static bool
lower_snorm_texel(nir_builder *b, nir_instr *instr, void *data)
{
   uint32_t units = *(const uint32_t *)data;

   if (instr->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *tex = nir_instr_as_tex(instr);

   if (tex->texture_index >= 32 || !(units >> tex->texture_index & 1) ||
       nir_tex_instr_is_query(tex) || tex->is_shadow)
      return false;
   b->cursor = nir_after_instr(instr);
   unsigned bits = tex->def.bit_size;
   nir_def *v = nir_fmax(
      b,
      nir_ffma(b, &tex->def, nir_imm_floatN_t(b, 255.0 / 127.0, bits),
               nir_imm_floatN_t(b, -128.0 / 127.0, bits)),
      nir_imm_floatN_t(b, -1.0, bits));

   nir_def_rewrite_uses_after(&tex->def, v);
   return true;
}

/* the units a shader takes shadow samples of */
uint32_t
shadow_units(nir_shader *nir)
{
   uint32_t units = 0;

   nir_foreach_function_impl (impl, nir) {
      nir_foreach_block (block, impl) {
         nir_foreach_instr (instr, block) {
            if (instr->type != nir_instr_type_tex ||
                !nir_instr_as_tex(instr)->is_shadow)
               continue;
            nir_tex_instr *tex = nir_instr_as_tex(instr);
            int d = nir_tex_instr_src_index(tex, nir_tex_src_texture_deref);
            nir_variable *var = d >= 0 ? nir_deref_instr_get_variable(
                                            nir_src_as_deref(tex->src[d].src))
                                       : NULL;
            unsigned unit = var ? var->data.binding : tex->texture_index;

            if (unit < 32)
               units |= 1u << unit;
         }
      }
   }
   return units;
}

/* the shader takes a cube map's shadow sample: smp's 3D compare has no
 * measured form (TEX.md section 15 leaves the cube open), so the program keeps
 * the compare in the shader (lower_shadow_in_shader) rather than sampling a
 * form the hardware may not have -- and rather than leaving the sample
 * unlowered, which the compiler refuses (base draws those cases) */
static bool
has_cube_shadow(nir_shader *nir)
{
   nir_foreach_function_impl (impl, nir) {
      nir_foreach_block (block, impl) {
         nir_foreach_instr (instr, block) {
            if (instr->type != nir_instr_type_tex)
               continue;
            nir_tex_instr *tex = nir_instr_as_tex(instr);

            if (tex->is_shadow && tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE)
               return true;
         }
      }
   }
   return false;
}

/* Clamp the references of the units GL clamps, before Mesa core lowers the
 * rest of the compare.  The core pass takes one flag for every sampler, so
 * it cannot express a shader that samples both a fixed-point and a float
 * depth.  Projected samples clamp r / q, not r: divide here first, as
 * lower_shadow_sample does, and drop the projector so the core pass sees
 * the divided reference. */
static bool
lower_shadow_ref_clamp(nir_builder *b, nir_instr *instr, void *data)
{
   uint32_t ref_clamp = *(const uint32_t *)data;

   if (instr->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *tex = nir_instr_as_tex(instr);
   if (!tex->is_shadow || tex->texture_index >= PIPE_MAX_SAMPLERS ||
       !(ref_clamp >> tex->texture_index & 1))
      return false;
   int mi = nir_tex_instr_src_index(tex, nir_tex_src_comparator);

   if (mi < 0)
      return false;
   b->cursor = nir_before_instr(instr);
   nir_def *q = nir_steal_tex_src(tex, nir_tex_src_projector);

   if (q) {
      nir_def *inv = nir_frcp(b, q);

      for (unsigned i = 0; i < tex->num_srcs; i++) {
         if (tex->src[i].src_type == nir_tex_src_coord ||
             tex->src[i].src_type == nir_tex_src_comparator)
            nir_src_rewrite(&tex->src[i].src,
                            nir_fmul(b, tex->src[i].src.ssa, inv));
      }
      mi = nir_tex_instr_src_index(tex, nir_tex_src_comparator);
   }
   nir_src_rewrite(&tex->src[mi].src, nir_fsat(b, tex->src[mi].src.ssa));
   return true;
}

/* Every shadow sample as a plain sample and a compare of its reference
 * against the texel, the function from the sampler's state (compare_func + 1
 * per unit).  The path of a program that keeps a cube map's compare in the
 * shader, and of every shadow sample on the SGX530.  Only a fixed-point
 * depth's reference is clamped; a float one's (D32F) is not. */
void
lower_shadow_in_shader(nir_shader *nir, const uint8_t *compare,
                       const uint16_t *swz, uint32_t ref_clamp,
                       bool host_tiled)
{
   enum compare_func func[PIPE_MAX_SAMPLERS];
   nir_lower_tex_shadow_swizzle sw[PIPE_MAX_SAMPLERS];

   for (unsigned u = 0; u < PIPE_MAX_SAMPLERS; u++) {
      func[u] = compare && compare[u] ? (enum compare_func)(compare[u] - 1)
                                      : COMPARE_FUNC_LEQUAL;
      sw[u] = (nir_lower_tex_shadow_swizzle){PIPE_SWIZZLE_X, PIPE_SWIZZLE_Y,
                                             PIPE_SWIZZLE_Z, PIPE_SWIZZLE_W};
      if (swz && swz[u])
         sw[u] = (nir_lower_tex_shadow_swizzle){
            swz[u] & 7, swz[u] >> 3 & 7, swz[u] >> 6 & 7, swz[u] >> 9 & 7};
   }
   if (host_tiled) {
      /* the SGX530's historic path, unchanged */
      NIR_PASS(_, nir, nir_lower_tex_shadow, PIPE_MAX_SAMPLERS, func, sw, true);
      return;
   }
   NIR_PASS(_, nir, nir_shader_instructions_pass, lower_shadow_ref_clamp,
            nir_metadata_control_flow, &ref_clamp);
   NIR_PASS(_, nir, nir_lower_tex_shadow, PIPE_MAX_SAMPLERS, func, sw, false);
}

/* A shadow sample: the compare is the sampler's (smp .pcf, TEX.md section 15:
 * the reference is the coordinate's last component, the function the state's
 * T3 b29-31; the variant key still holds compare_func, which
 * lower_shadow_in_shader reads).  What is left to the shader is the sample's
 * mark (SGX_TEX_PCF, so the compiler writes the .pcf form), the reference's
 * clamp -- GL clamps that of a fixed-point depth and not of an F32 one,
 * which dEQP's shadow tests check with references outside [0, 1] on
 * depth_component32f -- and the view's swizzle on the result, which the
 * sampler leaves in the texel's first channel: X the compare, Y and Z 0,
 * W 1, as GL reads a shadow sample.
 * data: the units whose reference is clamped (ref_clamp). */
static bool
lower_shadow_sample(nir_builder *b, nir_tex_instr *tex, void *data)
{
   uint32_t ref_clamp = *(const uint32_t *)data;
   unsigned u = tex->texture_index;
   int mi = nir_tex_instr_src_index(tex, nir_tex_src_comparator);

   if (!tex->is_shadow || mi < 0 || u >= PIPE_MAX_SAMPLERS)
      return false;
   /* A cube map's compare: smp's 3D form with a reference is unmeasured
    * (TEX.md section 15 leaves cube shadow open), so a cube sample stays
    * unlowered and the compiler refuses it rather than sampling a form the
    * hardware may not have */
   if (tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE)
      return false;
   /* (a projector divides the reference too: the compiler divides the whole
    * coordinate, the reference included.  Where the reference is clamped,
    * GL clamps r / q: the divide is done here first, as lower_unit_txp
    * does, and the compiler sees no projector) */
   if (ref_clamp >> u & 1) {
      b->cursor = nir_before_instr(&tex->instr);
      nir_def *q = nir_steal_tex_src(tex, nir_tex_src_projector);

      if (q) {
         nir_def *inv = nir_frcp(b, q);

         for (unsigned i = 0; i < tex->num_srcs; i++) {
            if (tex->src[i].src_type == nir_tex_src_coord ||
                tex->src[i].src_type == nir_tex_src_comparator)
               nir_src_rewrite(&tex->src[i].src,
                               nir_fmul(b, tex->src[i].src.ssa, inv));
         }
         mi = nir_tex_instr_src_index(tex, nir_tex_src_comparator);
      }
      nir_src_rewrite(&tex->src[mi].src, nir_fsat(b, tex->src[mi].src.ssa));
   }
   tex->backend_flags |= SGX_TEX_PCF;
   return true;
}

struct shadow_filter_data {
   uint32_t full;  /* LINEAR in-level minifier: always four taps */
   uint32_t mag;   /* NEAREST minifier, LINEAR magnifier: taps when LOD <= 0 */
   uint32_t mip;   /* mipmapped shadow units: pick the level in the shader */
   uint32_t mip_lin; /* of those, LINEAR between two levels */
};

static nir_def *grad_lod(nir_builder *b, nir_tex_instr *tex, nir_def *dx,
                         nir_def *dy);
static void npot_pick(nir_builder *b, nir_def *lod, nir_def *top, bool lin,
                      nir_def **l0, nir_def **l1, nir_def **f);

/* CLAMP_TO_BORDER on a compare: past the edge on a border axis GL compares
 * the reference with the border's depth (SGX_K_BORDER + 4u, sgx_draw.c),
 * not with the edge texel the TPU clamps to.  After lower_shadow_sample and
 * lower_shadow_filter, so each compare, a tap's too, tests its own
 * coordinate, and before the view's swizzle (lower_shadow_swizzle): the
 * compare is the result's X.  The reference as the sample's (clamped by
 * lower_shadow_sample where GL clamps it), divided where a projector is
 * left.  data: struct shadow_border_data. */
struct shadow_border_data {
   uint64_t border;
   const uint8_t *compare; /* PIPE_FUNC + 1 a unit */
};

static bool
lower_shadow_border(nir_builder *b, nir_tex_instr *tex, void *data)
{
   const struct shadow_border_data *sd = data;
   unsigned u = tex->texture_index;
   int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   int mi = nir_tex_instr_src_index(tex, nir_tex_src_comparator);

   if (!(tex->backend_flags & SGX_TEX_PCF) || u >= SGX_K_BORDER_UNITS ||
       ci < 0 || mi < 0 || !(sd->border >> (3 * u) & 7) || !sd->compare ||
       !sd->compare[u])
      return false;
   b->cursor = nir_before_instr(&tex->instr);
   nir_def *coord = nir_f2f32(b, tex->src[ci].src.ssa);
   nir_def *ref = nir_f2f32(b, tex->src[mi].src.ssa);
   int pi = nir_tex_instr_src_index(tex, nir_tex_src_projector);

   if (pi >= 0) {
      nir_def *rq = nir_frcp(b, nir_f2f32(b, tex->src[pi].src.ssa));

      coord = nir_fmul(b, coord, rq);
      ref = nir_fmul(b, ref, rq);
   }
   unsigned axes = MIN2(tex->coord_components - tex->is_array, 3);
   nir_def *out = nir_imm_false(b);

   for (unsigned i = 0; i < axes; i++) {
      if (!(sd->border >> (3 * u + i) & 1))
         continue;
      nir_def *c = nir_channel(b, coord, i);

      out = nir_ior(b, out,
                    nir_ior(b, nir_flt_imm(b, c, 0.0), nir_fge_imm(b, c, 1.0)));
   }
   nir_def *d = nir_load_uniform(b, 1, 32, nir_imm_int(b, 0),
                                 .base = SGX_K_BORDER + 4 * u, .range = 1,
                                 .dest_type = nir_type_float32);
   nir_def *pass;

   switch (sd->compare[u] - 1) {
   case PIPE_FUNC_NEVER: pass = nir_imm_false(b); break;
   case PIPE_FUNC_LESS: pass = nir_flt(b, ref, d); break;
   case PIPE_FUNC_EQUAL: pass = nir_feq(b, ref, d); break;
   case PIPE_FUNC_LEQUAL: pass = nir_fge(b, d, ref); break;
   case PIPE_FUNC_GREATER: pass = nir_flt(b, d, ref); break;
   case PIPE_FUNC_NOTEQUAL: pass = nir_fneu(b, ref, d); break;
   case PIPE_FUNC_GEQUAL: pass = nir_fge(b, ref, d); break;
   default: pass = nir_imm_true(b); break;
   }
   b->cursor = nir_after_instr(&tex->instr);
   unsigned n = tex->def.num_components, bits = tex->def.bit_size;
   nir_def *r[4];

   for (unsigned c = 0; c < n; c++)
      r[c] = nir_channel(b, &tex->def, c);
   r[0] = nir_bcsel(b, out, nir_b2fN(b, pass, bits), r[0]);
   nir_def_rewrite_uses_after(&tex->def, nir_vec(b, r, n));
   return true;
}

/* The view's swizzle on a shadow sample's result: the compiler reads a
 * marked sample as GL's (r, 0, 0, 1), so only a view that says anything
 * else is expanded (X the compare, Y and Z 0, W 1).  After the taps, so the
 * swizzle goes on their mix.  data: the shader (swz). */
static bool
lower_shadow_swizzle(nir_builder *b, nir_tex_instr *tex, void *data)
{
   const struct sgx_pipe_shader *so = data;
   unsigned u = tex->texture_index;

   const unsigned ident = PIPE_SWIZZLE_X | PIPE_SWIZZLE_Y << 3 |
                          PIPE_SWIZZLE_Z << 6 | PIPE_SWIZZLE_W << 9;

   if (!(tex->backend_flags & SGX_TEX_PCF) || u >= PIPE_MAX_SAMPLERS ||
       !so->swz[u] || (so->swz[u] & 0x7fff) == ident)
      return false;
   b->cursor = nir_after_instr(&tex->instr);
   nir_def *v = nir_channel(b, &tex->def, 0);
   /* (a vec4 constant: the backend materializes 1, 2 and 4 components, and
    * a vec3 of immediates reaches it as one) */
   nir_def *k = nir_imm_vec4(b, 0.0f, 0.0f, 0.0f, 1.0f);
   nir_def *r[4];
   /* (a GLSL 1.30 / ES 3.0 shadow sample's result is one component) */
   unsigned n = tex->def.num_components;

   /* (GL's shadow sample: the compare in X, 0 in Y and Z, 1 in W) */
   for (unsigned c = 0; c < n; c++) {
      unsigned sw = so->swz[u] >> (3 * c) & 7;

      r[c] = sw == PIPE_SWIZZLE_X ? v
             : nir_channel(b, k, (sw == PIPE_SWIZZLE_W ||
                                  sw == PIPE_SWIZZLE_1) ? 3 : 0);
   }
   nir_def_rewrite_uses_after(&tex->def, nir_vec(b, r, n));
   return true;
}

/* A shadow sample of a LINEAR sampler: GL averages four comparisons, the
 * four texels of the bilinear filter, with the filter's own weights.  The
 * TPU filters neither the F32 depth nor the compare's result (TEX.md section
 * 15: a LINEAR mag filter still returns the nearest texel), so the four taps
 * and the mix are the shader's, as for an sRGB-filtered unit
 * (lower_srgb_filter).  After lower_shadow_sample, so each tap is a .pcf.
 * data: the units (shadow_lin). */
/* The four comparisons of one mip level, at that level's texel centers.
 * sz is the level's size (SGX_K_TEXSIZE of the base level scaled by 2^-l),
 * l the level itself (NULL for an unmipped sample), lod the sample's LOD.
 * The clones inherit the sample's explicit LOD, so a level's taps have to
 * carry theirs: the TPU picks the level from the LOD, not from the word it
 * reads at level zero. */
static nir_def *
shadow_filter_level(nir_builder *b, nir_tex_instr *tex, int ci, nir_def *sz,
                    nir_def *l, nir_def *lod, bool mag)
{
   nir_def *coord = tex->src[ci].src.ssa;
   nir_def *st = nir_trim_vector(b, coord, 2);
   nir_def *u = nir_fadd_imm(b, nir_fmul(b, st, sz), -0.5);
   nir_def *i0 = nir_ffloor(b, u);
   nir_def *f = nir_fsub(b, u, i0);
   nir_def *t[4];
   /* the level's LOD is a source of each clone, so it must be defined
    * before the clones are inserted at the same cursor (a def inserted
    * afterwards has no register when the backend schedules the taps) */
   nir_def *lf = l ? nir_i2f32(b, l) : NULL;

   for (unsigned k = 0; k < 4; k++) {
      nir_tex_instr *tap = nir_instr_as_tex(nir_instr_clone(b->shader, &tex->instr));
      nir_def *c = nir_fadd(b, i0,
                            nir_imm_vec2(b, (k & 1) + 0.5f, (k >> 1) + 0.5f));

      c = nir_fdiv(b, c, sz);
      if (coord->num_components > 2)
         c = nir_vec3(b, nir_channel(b, c, 0), nir_channel(b, c, 1),
                      nir_channel(b, coord, 2));
      nir_builder_instr_insert(b, &tap->instr);
      nir_src_rewrite(&tap->src[ci].src, c);
      if (lf) {
         int li = nir_tex_instr_src_index(tap, nir_tex_src_lod);

         if (li >= 0)
            nir_src_rewrite(&tap->src[li].src, lf);
      }
      t[k] = &tap->def;
   }
   unsigned n = tex->def.num_components;
   nir_def *fx = nir_replicate(b, nir_channel(b, f, 0), n);
   nir_def *fy = nir_replicate(b, nir_channel(b, f, 1), n);
   nir_def *r = nir_flrp(b, nir_flrp(b, t[0], t[1], fx),
                         nir_flrp(b, t[2], t[3], fx), fy);

   /* A NEAREST in-level minifier keeps one tap when minified; the LINEAR
    * magnifier's four taps are only for LOD <= 0. */
   if (mag) {
      nir_def *hi = nir_fge_imm(b, f, 0.5f);
      nir_def *sx = nir_channel(b, hi, 0), *sy = nir_channel(b, hi, 1);
      nir_def *one = nir_bcsel(b, sy, nir_bcsel(b, sx, t[3], t[2]),
                                    nir_bcsel(b, sx, t[1], t[0]));
      nir_def *m = lod;

      if (!m) {
         int xi = nir_tex_instr_src_index(tex, nir_tex_src_ddx);
         int yi = nir_tex_instr_src_index(tex, nir_tex_src_ddy);
         int li = nir_tex_instr_src_index(tex, nir_tex_src_lod);

         if (xi >= 0 && yi >= 0)
            m = grad_lod(b, tex, tex->src[xi].src.ssa,
                         tex->src[yi].src.ssa);
         else if (li >= 0) {
            nir_def *x = tex->src[li].src.ssa;

            m = x->bit_size == 32 ? x : nir_f2f32(b, x);
         } else if (!tex->instr.block->divergent)
            m = grad_lod(b, tex, nir_ddx_coarse(b, coord),
                         nir_ddy_coarse(b, coord));
      }
      /* Magnification is LOD <= 0, not LOD < 0: dEQP's lodThreshold is 0
       * and it requires the magnifier's filter at LOD 0 exactly. */
      if (m)
         r = nir_bcsel(b, nir_flt(b, nir_imm_float(b, 0.0f), m), one, r);
   }
   return r;
}

static bool
lower_shadow_filter(nir_builder *b, nir_tex_instr *tex, void *data)
{
   const struct shadow_filter_data *d = data;
   unsigned unit = tex->texture_index;
   int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);

   if (!(tex->backend_flags & SGX_TEX_PCF) || ci < 0 ||
       unit >= SGX_K_TEXSIZE_UNITS || !((d->full | d->mag) >> unit & 1))
      return false;
   b->cursor = nir_before_instr(&tex->instr);
   nir_def *coord = tex->src[ci].src.ssa;
   /* 2-D only: a cube's four taps need the face's frame (a compare of a
    * cube is the sampler's, one texel) */
   if (coord->num_components < 2 || tex->sampler_dim != GLSL_SAMPLER_DIM_2D)
      return false;
   nir_def *sz = nir_load_uniform(
      b, 2, 32, nir_imm_int(b, 0),
      .base = SGX_K_TEXSIZE + 2 * tex->texture_index, .range = 2,
      .dest_type = nir_type_float32);
   nir_def *r;

   if (d->mip >> unit & 1) {
      int li = nir_tex_instr_src_index(tex, nir_tex_src_lod);

      /* A mipmapped depth chain takes lower_lod_ctl: its sample carries the
       * clamped LOD and no derivatives.  The TPU cannot walk the depth chain
       * and the compare's result for two levels has to be blended here. */
      if (li < 0)
         return false;
      nir_def *lod = tex->src[li].src.ssa;

      if (lod->bit_size != 32)
         lod = nir_f2f32(b, lod);
      nir_def *top = nir_f2i32(
         b, nir_fceil(b, nir_load_uniform(
                    b, 1, 32, nir_imm_int(b, 0),
                    .base = SGX_K_LOD + 3 * tex->texture_index + 2,
                    .range = 1, .dest_type = nir_type_float32)));
      nir_def *l0, *l1, *f;

      npot_pick(b, lod, top, (d->mip_lin >> unit & 1) != 0, &l0, &l1, &f);
      nir_def *e0 = nir_fexp2(b, nir_fneg(b, nir_i2f32(b, l0)));
      nir_def *sz0 = nir_fmul(b, sz, nir_replicate(b, e0, 2));

      r = shadow_filter_level(b, tex, ci, sz0, l0, lod,
                              (d->mag >> unit & 1) != 0);
      if (l1) {
         nir_def *e1 = nir_fexp2(b, nir_fneg(b, nir_i2f32(b, l1)));
         nir_def *sz1 = nir_fmul(b, sz, nir_replicate(b, e1, 2));
         nir_def *r1 = shadow_filter_level(b, tex, ci, sz1, l1, lod,
                                           (d->mag >> unit & 1) != 0);

         r = nir_flrp(b, r, r1,
                      nir_f2fN(b, nir_replicate(b, f, r->num_components),
                               r->bit_size));
      }
   } else {
      r = shadow_filter_level(b, tex, ci, sz, NULL, NULL,
                              (d->mag >> unit & 1) != 0);
   }
   /* (the mix is built before the sample: the two-argument rewrite takes
    * the mix's own instruction as "after" and walks back past the block's
    * head, faulting in nir_instr_prev(NULL)) */
   nir_def_rewrite_uses_after_instr(&tex->def, r, &tex->instr);
   return true;
}

/* fs_vary: a vertex shader compiled to a fragment shader's sets; srgb: the
 * samplers whose texels a fragment shader decodes from sRGB, srgb_filter
 * those of them it filters itself (lower_srgb_filter) */
/* An 8-bit integer target's channels clamped to their range, signed or not
 * (GL's conversion: piglit render-integer writes 1000), before pack_word
 * takes their low bytes; the signedness is the target's (rt_sint), since
 * render-integer writes an ivec4 into its UI targets too */
static nir_def *
clamp_bytes(nir_builder *b, nir_def *v, bool sint)
{
   return sint ? nir_imax_imm(b, nir_imin_imm(b, v, 127), -128)
               : nir_umin_imm(b, v, 255);
}

/* An integer (or 565) color buffer's word: the shared packing helper lives
 * in the compiler (sgx_pack_word) so it can be tested there; the DDK's color
 * order is B, G, R, A bytes, which PBE 0/1/3 store as their format needs.
 * The PBE stores the word unchanged (sgx_resource_target; the compiler's
 * rt_packed): for a target of 8 bits a channel, output 0's channels are the
 * color word's B, G, R, A bytes, their low bytes (PBE format 1 stores them
 * R, G, B, A); for R32 the value itself; for plane c of an RG32 or RGBA32
 * one, channel c (kind: the variant's rt_int). */
static nir_def *
pack_word(nir_builder *b, nir_def *v, unsigned wm, unsigned kind)
{
   return sgx_pack_word(b, v, wm, kind);
}

/* An SGX544 8-bit integer target's word (SGX_RT_PACK_BYTES): R in the low byte, a channel the program
 * has not 0, or 1 for alpha. Each step is one ima32 of USSE2, the word so far * 256 + the next byte
 * (the backend's imad with a 16-bit multiplier), where a shift and an or are two. A signed channel's
 * sign bits are masked off; alpha's leave at the top. A value outside the format is undefined in
 * OpenGL ES 3.0: its low byte */
#define PACK544_BYTE_STEP 0x100
#define PACK544_BYTE_MASK 0xff

static nir_def *
pack_bytes544(nir_builder *b, nir_def *v, unsigned wm)
{
   nir_def *word = NULL;

   for (int c = 3; c >= 0; c--) {
      nir_def *ch = (unsigned)c < v->num_components && (wm >> c & 1)
                       ? nir_channel(b, v, c) : nir_imm_int(b, c == 3);

      word = !word ? ch
                   : nir_imad(b, word, nir_imm_int(b, PACK544_BYTE_STEP),
                              nir_iand_imm(b, ch, PACK544_BYTE_MASK));
   }
   return word;
}

/* The program as the compiler takes it still has its outputs as variables
 * (sgx_lower lowers I/O itself): output 0 is brought down to one store of
 * the variable at the end, which is returned (NULL: none) */
static nir_variable *
color_output(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_variable *out = NULL;

   NIR_PASS(_, nir, nir_lower_io_vars_to_temporaries, impl,
            nir_var_shader_out);
   NIR_PASS(_, nir, nir_lower_global_vars_to_local);
   NIR_PASS(_, nir, nir_split_var_copies);
   NIR_PASS(_, nir, nir_lower_var_copies);
   NIR_PASS(_, nir, nir_lower_vars_to_ssa);
   /* after the lowering: it makes the variable that was the output the
    * temporary and the output a new variable */
   nir_foreach_shader_out_variable (var, nir) {
      if (var->data.location == FRAG_RESULT_COLOR ||
          var->data.location == FRAG_RESULT_DATA0)
         out = var;
   }
   return out;
}

static nir_def *blend_factor(nir_builder *b, unsigned f, nir_def *s,
                             nir_def *d, nir_def *k, unsigned c);
static nir_def *blend_func(nir_builder *b, unsigned func, nir_def *s,
                           nir_def *fs, nir_def *d, nir_def *fd);

/* the tile's word (o0) as the compiler reads it: a load_output itself, as
 * a load of the variable would read the temporary
 * nir_lower_io_vars_to_temporaries makes of it, undefined here */
static nir_def *
load_tile(nir_builder *b, const nir_variable *out)
{
   nir_intrinsic_instr *lo =
      nir_intrinsic_instr_create(b->shader, nir_intrinsic_load_output);
   nir_io_semantics sem = {0};

   lo->num_components = 1;
   lo->src[0] = nir_src_for_ssa(nir_imm_int(b, 0));
   sem.location = out->data.location;
   sem.num_slots = 1;
   nir_intrinsic_set_io_semantics(lo, sem);
   nir_def_init(&lo->instr, &lo->def, 1, 32);
   nir_builder_instr_insert(b, &lo->instr);
   return &lo->def;
}

/* A float word or plane target (R32F, a 16F / 32F plane: kind 2, 3 + c)
 * blended: its channel with the tile's F32 word, unclamped (the epilogue
 * blends bytes).  Another plane's channel isn't in the tile: the
 * destination alpha is read from the alpha plane when a factor needs it
 * (rt_dst_alpha), and R, G and B read 1. */
static nir_def *
blend_plane(nir_builder *b, const nir_variable *out, nir_def *v,
            unsigned kind, const struct sgx_pipe_shader *so)
{
   unsigned c = kind == 2 ? 0 : kind - 3, n = v->num_components;
   const struct pipe_rt_blend_state *rb = &so->rt_blend;
   nir_def *sc[4], *dc[4];

   if (c >= n)
      return v;
   for (unsigned i = 0; i < 4; i++) {
      sc[i] = i < n ? nir_channel(b, v, i)
                    : nir_imm_float(b, i == 3 ? 1.0f : 0.0f);
      dc[i] = nir_imm_float(b, 1.0f);
   }
   dc[c] = load_tile(b, out);
   /* the alpha plane at this pixel: its pass is the draw's last, so it
    * holds the previous draw's alpha, stored when this pass began */
   if (so->rt_dst_alpha && c != so->rt_dst_alpha - 1u) {
      nir_def *rs = nir_load_uniform(b, 2, 32, nir_imm_int(b, 0),
                                     .base = SGX_K_RT_SIZE, .range = 2,
                                     .dest_type = nir_type_float32);
      nir_def *uv =
         nir_fmul(b, nir_fadd_imm(b, nir_ffloor(b, array_frag_xy(b)), 0.5f), rs);
      nir_tex_instr *t = nir_tex_instr_create(b->shader, 2);

      t->op = nir_texop_txl;
      t->sampler_dim = GLSL_SAMPLER_DIM_2D;
      t->dest_type = nir_type_float32;
      t->coord_components = 2;
      t->texture_index = t->sampler_index = SGX_RT_ALPHA_UNIT;
      t->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, uv);
      t->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_float(b, 0.0f));
      t->backend_flags = SGX_TEX_FETCH | SGX_TEX_PLANAR |
                         (so->rt_dst_alpha - 1u) << SGX_TEX_PLANE_SHIFT;
      nir_def_init(&t->instr, &t->def, 4, 32);
      nir_builder_instr_insert(b, &t->instr);
      dc[3] = nir_channel(b, &t->def, 0);
   }
   nir_def *s = nir_vec(b, sc, 4), *d = nir_vec(b, dc, 4);
   nir_def *k = nir_imm_vec4(b, so->rt_blend_color[0], so->rt_blend_color[1],
                             so->rt_blend_color[2], so->rt_blend_color[3]);
   bool a = c == 3;
   unsigned func = a ? rb->alpha_func : rb->rgb_func;
   unsigned fsrc = a ? rb->alpha_src_factor : rb->rgb_src_factor;
   unsigned fdst = a ? rb->alpha_dst_factor : rb->rgb_dst_factor;
   nir_def *r = blend_func(b, func, sc[c], blend_factor(b, fsrc, s, d, k, c),
                           dc[c], blend_factor(b, fdst, s, d, k, c));

   return nir_vector_insert_imm(b, v, r, c);
}

/* A unorm target's channels at the step the format holds (RGB10_A2: 10-bit
 * RGB and 2-bit alpha; 16 bits), so a later blend reads back what readback
 * packs: floor(v * max + 0.5) / max, v already in [0, 1] */
static nir_def *
round_unorm(nir_builder *b, nir_def *v, enum pipe_format format)
{
   nir_def *m[4], *r[4];

   for (unsigned i = 0; i < v->num_components; i++) {
      unsigned bits = util_format_get_component_bits(
         format, UTIL_FORMAT_COLORSPACE_RGB, i);
      /* (a channel the format lacks isn't stored) */
      double max = (double)((1u << (bits ? bits : 16)) - 1);

      m[i] = nir_imm_floatN_t(b, max, v->bit_size);
      r[i] = nir_imm_floatN_t(b, 1.0 / max, v->bit_size);
   }
   unsigned n = v->num_components;
   nir_def *k =
      nir_ffloor(b, nir_fadd_imm(b, nir_fmul(b, v, nir_vec(b, m, n)), 0.5));
   return nir_fmul(b, k, nir_vec(b, r, n));
}

/* An F16-pair plane's two channels (2c, 2c + 1), blended when the variant's
 * rt_blend says, with the tile's pair (the compiler's rt_half load_output).
 * RGBA16F's R and G plane reads the destination alpha from plane 1's high
 * half (rt_dst_alpha), RG16F's is 1.  The color mask is the epilogue's, by
 * byte (sgx_draw.c word_mask). */
static nir_def *
half_pair(nir_builder *b, const nir_variable *out, nir_def *v, unsigned c,
          bool blend, const struct sgx_pipe_shader *so)
{
   unsigned n = v->num_components, i0 = 2 * c;
   nir_def *sc[4], *dc[4];

   for (unsigned i = 0; i < 4; i++) {
      sc[i] = i < n ? nir_f2f32(b, nir_channel(b, v, i))
                    : nir_imm_float(b, i == 3 ? 1.0f : 0.0f);
      dc[i] = nir_imm_float(b, 1.0f);
   }
   if (!blend)
      return nir_vec2(b, sc[i0], sc[i0 + 1]);
   nir_intrinsic_instr *lo =
      nir_intrinsic_instr_create(b->shader, nir_intrinsic_load_output);
   nir_io_semantics sem = {0};

   lo->num_components = 2;
   lo->src[0] = nir_src_for_ssa(nir_imm_int(b, 0));
   sem.location = out->data.location;
   sem.num_slots = 1;
   nir_intrinsic_set_io_semantics(lo, sem);
   nir_def_init(&lo->instr, &lo->def, 2, 32);
   nir_builder_instr_insert(b, &lo->instr);
   dc[i0] = nir_channel(b, &lo->def, 0);
   dc[i0 + 1] = nir_channel(b, &lo->def, 1);
   if (so->rt_dst_alpha && i0 + 1 != 3) {
      nir_def *rs =
         nir_load_uniform(b, 2, 32, nir_imm_int(b, 0), .base = SGX_K_RT_SIZE,
                          .range = 2, .dest_type = nir_type_float32);
      nir_def *uv = nir_fmul(
         b, nir_fadd_imm(b, nir_ffloor(b, array_frag_xy(b)), 0.5f), rs);
      nir_tex_instr *t = nir_tex_instr_create(b->shader, 2);

      t->op = nir_texop_txl;
      t->sampler_dim = GLSL_SAMPLER_DIM_2D;
      t->dest_type = nir_type_float32;
      t->coord_components = 2;
      t->texture_index = t->sampler_index = SGX_RT_ALPHA_UNIT;
      t->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, uv);
      t->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_float(b, 0.0f));
      t->backend_flags = SGX_TEX_FETCH | SGX_TEX_PLANAR |
                         (so->rt_dst_alpha - 1u) << SGX_TEX_PLANE_SHIFT;
      nir_def_init(&t->instr, &t->def, 4, 32);
      nir_builder_instr_insert(b, &t->instr);
      dc[3] = nir_channel(b, &t->def, 1);
   }
   nir_def *sv = nir_vec(b, sc, 4), *d = nir_vec(b, dc, 4);
   nir_def *k = nir_imm_vec4(b, so->rt_blend_color[0], so->rt_blend_color[1],
                             so->rt_blend_color[2], so->rt_blend_color[3]);
   const struct pipe_rt_blend_state *rb = &so->rt_blend;
   nir_def *r[2];

   for (unsigned j = 0; j < 2; j++) {
      unsigned ch = i0 + j;
      bool a = ch == 3;
      unsigned func = a ? rb->alpha_func : rb->rgb_func;
      unsigned fsrc = a ? rb->alpha_src_factor : rb->rgb_src_factor;
      unsigned fdst = a ? rb->alpha_dst_factor : rb->rgb_dst_factor;

      r[j] = blend_func(b, func, sc[ch], blend_factor(b, fsrc, sv, d, k, ch),
                        dc[ch], blend_factor(b, fdst, sv, d, k, ch));
   }
   return nir_vec2(b, r[0], r[1]);
}

/* Output 0's store becomes one of the packed word, the variable a uint (the
 * compiler's rt_packed: one word, mask 1).  A float word or plane is
 * blended first when the variant's rt_blend says (blend_plane). */
static bool
pack_int_outputs(nir_shader *nir, unsigned kind,
                 const struct sgx_pipe_shader *so)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_variable *out = color_output(nir);

   if (!out || !glsl_type_is_32bit(glsl_without_array(out->type)))
      return false;
   bool blend = so->rt_blend.blend_enable && kind >= 2 &&
                glsl_get_base_type(glsl_without_array(out->type)) ==
                   GLSL_TYPE_FLOAT;

   nir_builder b = nir_builder_create(impl);
   bool progress = false;

   nir_foreach_block (block, impl) {
      nir_foreach_instr_safe (instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *st = nir_instr_as_intrinsic(instr);

         if (st->intrinsic != nir_intrinsic_store_deref ||
             nir_deref_instr_get_variable(nir_src_as_deref(st->src[0])) != out)
            continue;
         /* a float output (st's and u_blitter's clear shaders) already
          * holds the target's words: not clamped */
         enum glsl_base_type bt =
            glsl_get_base_type(glsl_without_array(out->type));
         if (kind == 1 && (bt == GLSL_TYPE_INT || bt == GLSL_TYPE_UINT)) {
            b.cursor = nir_before_instr(instr);
            nir_src_rewrite(&st->src[1],
                            clamp_bytes(&b, st->src[1].ssa, so->rt_sint));
         }
         /* the new store goes in before the old one goes (the cursor is
          * the old one's place) */
         b.cursor = nir_before_instr(instr);
         nir_def *v = st->src[1].ssa;
         /* an F16-pair plane: its two channels as F32, the compiler packing
          * them (rt_half) */
         if (so->rt_half) {
            nir_def *pair =
               half_pair(&b, out, v, kind == 2 ? 0 : kind - 3, blend, so);
            out->type = glsl_vec_type(2);
            nir_store_deref(&b, nir_build_deref_var(&b, out), pair, 0x3);
            nir_instr_remove(instr);
            progress = true;
            continue;
         }
         if (so->rt_unorm)
            v = nir_fsat(&b, v);
         if (blend)
            v = blend_plane(&b, out, v, kind, so);
         if (so->rt_ufloat)
            v = nir_fmax(&b, v, nir_imm_floatN_t(&b, 0.0, v->bit_size));
         if (so->rt_unorm)
            v = round_unorm(&b, nir_fsat(&b, v), so->rt_unorm);
         nir_def *word = kind == SGX_RT_PACK_BYTES
                            ? pack_bytes544(&b, v, nir_intrinsic_write_mask(st))
                            : pack_word(&b, v, nir_intrinsic_write_mask(st), kind);
         out->type = glsl_uint_type();
         nir_store_deref(&b, nir_build_deref_var(&b, out), word, 0x1);
         nir_instr_remove(instr);
         progress = true;
      }
   }
   if (progress) {
      out->type = so->rt_half ? glsl_vec_type(2) : glsl_uint_type();
      NIR_PASS(_, nir, nir_opt_dce);
   }
   return progress;
}

/* A native RGB565 render target: the DDK's PBE 3 takes the color dword in
 * its B, G, R, A byte order and stores R5G6B5 (TEX.md §4), undithered
 * (sgx_resource_target's raw).  The shader must therefore hand it the 8-bit
 * channels packed exactly like an RGBA8 integer word; unlike a plain float
 * output, PBE 3 gets no 4-channel conversion.  Output 0 becomes one uint
 * word, the compiler's rt_packed. */
static bool
pack_565_outputs(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_variable *out = color_output(nir);

   if (!out || !glsl_type_is_32bit(glsl_without_array(out->type)) ||
       !glsl_type_is_float(glsl_without_array(out->type)))
      return false;

   nir_builder b = nir_builder_create(impl);
   bool progress = false;

   nir_foreach_block (block, impl) {
      nir_foreach_instr_safe (instr, block) {
         nir_intrinsic_instr *st;
         nir_def *v, *word;
         static const unsigned bits[4] = {8, 8, 8, 8};

         if (instr->type != nir_instr_type_intrinsic)
            continue;
         st = nir_instr_as_intrinsic(instr);
         if (st->intrinsic != nir_intrinsic_store_deref ||
             nir_deref_instr_get_variable(nir_src_as_deref(st->src[0])) != out)
            continue;
         b.cursor = nir_before_instr(instr);
         v = nir_format_float_to_unorm(&b, st->src[1].ssa, bits);
         word = pack_word(&b, v, nir_intrinsic_write_mask(st), 1);
         out->type = glsl_uint_type();
         nir_store_deref(&b, nir_build_deref_var(&b, out), word, 0x1);
         nir_instr_remove(instr);
         progress = true;
      }
   }
   if (progress) {
      out->type = glsl_uint_type();
      NIR_PASS(_, nir, nir_opt_dce);
   }
   return progress;
}

/* channel c of a blend factor f (pipe_blendfactor) for source s, the tile's
 * color d and the blend color k, all in linear */
static nir_def *
blend_factor(nir_builder *b, unsigned f, nir_def *s, nir_def *d, nir_def *k,
             unsigned c)
{
   nir_def *v;

   switch (util_blendfactor_without_invert(f)) {
   case PIPE_BLENDFACTOR_SRC_COLOR:
      v = nir_channel(b, s, c);
      break;
   case PIPE_BLENDFACTOR_SRC_ALPHA:
      v = nir_channel(b, s, 3);
      break;
   case PIPE_BLENDFACTOR_DST_ALPHA:
      v = nir_channel(b, d, 3);
      break;
   case PIPE_BLENDFACTOR_DST_COLOR:
      v = nir_channel(b, d, c);
      break;
   case PIPE_BLENDFACTOR_SRC_ALPHA_SATURATE:
      v = c == 3 ? nir_imm_float(b, 1.0f)
                 : nir_fmin(b, nir_channel(b, s, 3),
                            nir_fsub_imm(b, 1.0f, nir_channel(b, d, 3)));
      break;
   case PIPE_BLENDFACTOR_CONST_COLOR:
      v = nir_channel(b, k, c);
      break;
   case PIPE_BLENDFACTOR_CONST_ALPHA:
      v = nir_channel(b, k, 3);
      break;
   default: /* ONE, and ZERO inverted (no dual source: none is exposed) */
      v = nir_imm_float(b, 1.0f);
      break;
   }
   return util_blendfactor_is_inverted(f) ? nir_fsub_imm(b, 1.0f, v) : v;
}

static nir_def *
blend_func(nir_builder *b, unsigned func, nir_def *s, nir_def *fs, nir_def *d,
           nir_def *fd)
{
   switch (func) {
   case PIPE_BLEND_SUBTRACT:
      return nir_fsub(b, nir_fmul(b, s, fs), nir_fmul(b, d, fd));
   case PIPE_BLEND_REVERSE_SUBTRACT:
      return nir_fsub(b, nir_fmul(b, d, fd), nir_fmul(b, s, fs));
   case PIPE_BLEND_MIN:
      return nir_fmin(b, s, d);
   case PIPE_BLEND_MAX:
      return nir_fmax(b, s, d);
   default:
      return nir_fadd(b, nir_fmul(b, s, fs), nir_fmul(b, d, fd));
   }
}

/* An sRGB color buffer (EXT_sRGB, EXT_framebuffer_sRGB; the PBE writes the
 * word it gets, docs/GL3.md): output 0's color encoded from linear before it
 * goes out.  Blended (rt_srgb 2), the blend is done here instead of by the
 * sop2 epilogue, which would mix encoded bytes: the tile's word (o0, a load
 * of the output: the compiler's rt_packed) decoded, blended in linear with
 * the clamped color, encoded and packed B, G, R, A again. */
static bool
lower_srgb_output(nir_shader *nir, const struct sgx_pipe_shader *so, bool blend)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_variable *out = color_output(nir);

   if (!out || !glsl_type_is_32bit(glsl_without_array(out->type)) ||
       glsl_get_base_type(glsl_without_array(out->type)) != GLSL_TYPE_FLOAT)
      return false;

   nir_builder b = nir_builder_create(impl);
   bool progress = false;

   nir_foreach_block (block, impl) {
      nir_foreach_instr_safe (instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *st = nir_instr_as_intrinsic(instr);

         if (st->intrinsic != nir_intrinsic_store_deref ||
             nir_deref_instr_get_variable(nir_src_as_deref(st->src[0])) != out)
            continue;
         b.cursor = nir_before_instr(instr);
         nir_def *v = st->src[1].ssa;
         unsigned n = v->num_components, wm = nir_intrinsic_write_mask(st);
         nir_def *ch[4];

         for (unsigned c = 0; c < 4; c++)
            ch[c] = c < n ? nir_fsat(&b, nir_channel(&b, v, c))
                          : nir_imm_float(&b, c == 3 ? 1.0f : 0.0f);
         if (!blend) {
            /* the color's channels, R, G, B encoded, as the store had them */
            nir_def *rgb =
               nir_format_linear_to_srgb(&b, nir_vec(&b, ch, 3));

            for (unsigned c = 0; c < MIN2(n, 3); c++)
               ch[c] = nir_channel(&b, rgb, c);
            nir_store_deref(&b, nir_build_deref_var(&b, out),
                            nir_vec(&b, ch, n), wm);
            nir_instr_remove(instr);
            progress = true;
            continue;
         }
         nir_def *s = nir_vec(&b, ch, 4);
         out->type = glsl_uint_type();
         nir_def *tile = load_tile(&b, out);
         static const unsigned shift[4] = {16, 8, 0, 24}; /* r, g, b, a */
         nir_def *dc[4];

         for (unsigned c = 0; c < 4; c++)
            dc[c] = nir_fmul_imm(
               &b,
               nir_u2f32(&b, nir_iand_imm(&b, nir_ushr_imm(&b, tile, shift[c]),
                                          0xff)),
               1.0f / 255.0f);
         nir_def *dl = nir_format_srgb_to_linear(&b, nir_vec(&b, dc, 3));
         nir_def *d = nir_vec4(&b, nir_channel(&b, dl, 0),
                               nir_channel(&b, dl, 1), nir_channel(&b, dl, 2),
                               dc[3]);
         nir_def *k = nir_imm_vec4(&b, so->rt_blend_color[0],
                                   so->rt_blend_color[1], so->rt_blend_color[2],
                                   so->rt_blend_color[3]);
         const struct pipe_rt_blend_state *rb = &so->rt_blend;
         nir_def *r[4];

         for (unsigned c = 0; c < 4; c++) {
            bool a = c == 3;
            unsigned func = a ? rb->alpha_func : rb->rgb_func;
            unsigned fsrc = a ? rb->alpha_src_factor : rb->rgb_src_factor;
            unsigned fdst = a ? rb->alpha_dst_factor : rb->rgb_dst_factor;

            r[c] = nir_fsat(&b, blend_func(&b, func, nir_channel(&b, s, c),
                                           blend_factor(&b, fsrc, s, d, k, c),
                                           nir_channel(&b, d, c),
                                           blend_factor(&b, fdst, s, d, k, c)));
         }
         nir_def *rgb = nir_format_linear_to_srgb(&b, nir_vec(&b, r, 3));
         nir_def *enc = nir_vec4(&b, nir_channel(&b, rgb, 0),
                                 nir_channel(&b, rgb, 1),
                                 nir_channel(&b, rgb, 2), r[3]);
         static const unsigned bits[4] = {8, 8, 8, 8};
         nir_def *word =
            pack_word(&b, nir_format_float_to_unorm(&b, enc, bits), 0xf, 1);

         nir_store_deref(&b, nir_build_deref_var(&b, out), word, 0x1);
         nir_instr_remove(instr);
         progress = true;
      }
   }
   if (progress) {
      if (blend)
         out->type = glsl_uint_type();
      NIR_PASS(_, nir, nir_opt_dce);
   }
   return progress;
}

/* the GL factors and equations of the SGX544's (enum sgx2_blend_factor, enum sgx2_blend_func:
 * sgx_program_usse2.c blend_factor544 and blend_func544 the other way) */
static const enum pipe_blendfactor srgb544_factor[SGX2_BLEND_FACTOR_MAX] = {
   [SGX2_BLEND_FACTOR_ZERO] = PIPE_BLENDFACTOR_ZERO,
   [SGX2_BLEND_FACTOR_ONE] = PIPE_BLENDFACTOR_ONE,
   [SGX2_BLEND_FACTOR_SRC_COLOR] = PIPE_BLENDFACTOR_SRC_COLOR,
   [SGX2_BLEND_FACTOR_ONE_MINUS_SRC_COLOR] = PIPE_BLENDFACTOR_INV_SRC_COLOR,
   [SGX2_BLEND_FACTOR_SRC_ALPHA] = PIPE_BLENDFACTOR_SRC_ALPHA,
   [SGX2_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA] = PIPE_BLENDFACTOR_INV_SRC_ALPHA,
   [SGX2_BLEND_FACTOR_DST_COLOR] = PIPE_BLENDFACTOR_DST_COLOR,
   [SGX2_BLEND_FACTOR_ONE_MINUS_DST_COLOR] = PIPE_BLENDFACTOR_INV_DST_COLOR,
   [SGX2_BLEND_FACTOR_DST_ALPHA] = PIPE_BLENDFACTOR_DST_ALPHA,
   [SGX2_BLEND_FACTOR_ONE_MINUS_DST_ALPHA] = PIPE_BLENDFACTOR_INV_DST_ALPHA,
   [SGX2_BLEND_FACTOR_SRC_ALPHA_SATURATE] = PIPE_BLENDFACTOR_SRC_ALPHA_SATURATE,
   [SGX2_BLEND_FACTOR_CONST_COLOR] = PIPE_BLENDFACTOR_CONST_COLOR,
   [SGX2_BLEND_FACTOR_ONE_MINUS_CONST_COLOR] = PIPE_BLENDFACTOR_INV_CONST_COLOR,
   [SGX2_BLEND_FACTOR_CONST_ALPHA] = PIPE_BLENDFACTOR_CONST_ALPHA,
   [SGX2_BLEND_FACTOR_ONE_MINUS_CONST_ALPHA] = PIPE_BLENDFACTOR_INV_CONST_ALPHA,
};
static const enum pipe_blend_func srgb544_func[SGX2_BLEND_FUNC_COUNT] = {
   [SGX2_BLEND_FUNC_ADD] = PIPE_BLEND_ADD,
   [SGX2_BLEND_FUNC_SUBTRACT] = PIPE_BLEND_SUBTRACT,
   [SGX2_BLEND_FUNC_REVERSE_SUBTRACT] = PIPE_BLEND_REVERSE_SUBTRACT,
   [SGX2_BLEND_FUNC_MIN] = PIPE_BLEND_MIN,
   [SGX2_BLEND_FUNC_MAX] = PIPE_BLEND_MAX,
};
/* the blend color's bytes in sgx2_blend color (A, R, G, B from the high byte) */
static const unsigned srgb544_color_shift[4] = {16, 8, 0, 24}; /* r, g, b, a */
#define SRGB544_BYTE_MASK 0xffu
#define SRGB544_BYTE_MAX  255.0f

/* whether an sRGB target's blend is the program's (lower_srgb_blend544): a blend the epilogue
 * would do on the encoded bytes, not a logic op, nor ONE and ZERO (the color as it is, a color
 * mask's kept bytes merged by the epilogue) */
static bool
srgb544_blends(const struct sgx2_blend *bl)
{
   return bl->enable && !bl->logicop && bl->rgb_src < SGX2_BLEND_FACTOR_MAX &&
          bl->rgb_dst < SGX2_BLEND_FACTOR_MAX && bl->alpha_src < SGX2_BLEND_FACTOR_MAX &&
          bl->alpha_dst < SGX2_BLEND_FACTOR_MAX && bl->rgb_func < SGX2_BLEND_FUNC_COUNT &&
          bl->alpha_func < SGX2_BLEND_FUNC_COUNT &&
          !(bl->rgb_func == SGX2_BLEND_FUNC_ADD && bl->alpha_func == SGX2_BLEND_FUNC_ADD &&
            bl->rgb_src == SGX2_BLEND_FACTOR_ONE && bl->alpha_src == SGX2_BLEND_FACTOR_ONE &&
            bl->rgb_dst == SGX2_BLEND_FACTOR_ZERO && bl->alpha_dst == SGX2_BLEND_FACTOR_ZERO);
}

/* USSE2, a blended sRGB 8888 target (EXT_sRGB; the specialization's rt_srgb with a blend): the
 * epilogue's sop2 would mix encoded bytes, so the blend is the program's. The tile's color (o0 in
 * the blended draw's translucent pass: a load of the output, the compiler's) is decoded, blended in
 * linear with the clamped color by bl's factors and equations and the blend color, and encoded
 * again; the epilogue then takes that color as it is (ONE, ZERO), merging a color mask's kept
 * bytes from the tile as for any target. Alpha is linear throughout. */
static bool
lower_srgb_blend544(nir_shader *nir, const struct sgx2_blend *bl)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_variable *out = color_output(nir);

   if (!out || !glsl_type_is_32bit(glsl_without_array(out->type)) ||
       glsl_get_base_type(glsl_without_array(out->type)) != GLSL_TYPE_FLOAT)
      return false;

   nir_builder b = nir_builder_create(impl);
   bool progress = false;

   nir_foreach_block (block, impl) {
      nir_foreach_instr_safe (instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *st = nir_instr_as_intrinsic(instr);

         if (st->intrinsic != nir_intrinsic_store_deref ||
             nir_deref_instr_get_variable(nir_src_as_deref(st->src[0])) != out)
            continue;
         b.cursor = nir_before_instr(instr);
         nir_def *v = st->src[1].ssa;
         const unsigned n = v->num_components;
         nir_def *ch[4], *kc[4], *r[4];

         for (unsigned c = 0; c < 4; c++) {
            ch[c] = c < n ? nir_fsat(&b, nir_channel(&b, v, c))
                          : nir_imm_float(&b, c == 3 ? 1.0f : 0.0f);
            kc[c] = nir_imm_float(&b, (float)(bl->color >> srgb544_color_shift[c] &
                                              SRGB544_BYTE_MASK) /
                                         SRGB544_BYTE_MAX);
         }
         nir_def *s = nir_vec(&b, ch, 4), *k = nir_vec(&b, kc, 4);
         nir_intrinsic_instr *lo = nir_intrinsic_instr_create(b.shader, nir_intrinsic_load_output);
         nir_io_semantics sem = {0};

         lo->num_components = 4;
         lo->src[0] = nir_src_for_ssa(nir_imm_int(&b, 0));
         sem.location = out->data.location;
         sem.num_slots = 1;
         nir_intrinsic_set_io_semantics(lo, sem);
         nir_def_init(&lo->instr, &lo->def, 4, 32);
         nir_builder_instr_insert(&b, &lo->instr);
         nir_def *dl = nir_format_srgb_to_linear(&b, nir_trim_vector(&b, &lo->def, 3));
         nir_def *d = nir_vec4(&b, nir_channel(&b, dl, 0), nir_channel(&b, dl, 1),
                               nir_channel(&b, dl, 2), nir_channel(&b, &lo->def, 3));

         for (unsigned c = 0; c < 4; c++) {
            const bool a = c == 3;
            const unsigned func = srgb544_func[a ? bl->alpha_func : bl->rgb_func];
            const unsigned fsrc = srgb544_factor[a ? bl->alpha_src : bl->rgb_src];
            const unsigned fdst = srgb544_factor[a ? bl->alpha_dst : bl->rgb_dst];

            r[c] = nir_fsat(&b, blend_func(&b, func, nir_channel(&b, s, c),
                                           blend_factor(&b, fsrc, s, d, k, c),
                                           nir_channel(&b, d, c),
                                           blend_factor(&b, fdst, s, d, k, c)));
         }
         nir_def *rgb = nir_format_linear_to_srgb(&b, nir_vec(&b, r, 3));
         nir_def *enc = nir_vec4(&b, nir_channel(&b, rgb, 0), nir_channel(&b, rgb, 1),
                                 nir_channel(&b, rgb, 2), r[3]);

         nir_store_deref(&b, nir_build_deref_var(&b, out), enc, 0xf);
         nir_instr_remove(instr);
         progress = true;
      }
   }
   if (progress)
      NIR_PASS(_, nir, nir_opt_dce);
   return progress;
}

/* A target of packed texels (sgx544_rt_packing), its word's bits a channel */
#define PACKED544_10_STEP  0x400 /* 10 bits */
#define PACKED544_10_MASK  0x3ffu
#define PACKED544_10_BITS  10u
#define PACKED544_10_MAX   1023.0f
#define PACKED544_A2_MASK  0x3u
#define PACKED544_A2_MAX   3.0f

#define PACKED544_F11_STEP 0x800 /* 11 bits */
#define PACKED544_F11_BITS 11u

/* The floats of 5 exponent bits, half floats and the unsigned ones of 11 and 10 bits: an F32's bits
 * once it is multiplied by 2^-112 (the exponents' biases, 127 and 15), its mantissa's low bits shifted
 * out. The F32 is flushed to 0 where that is below a normal one: the small format's denormals are 0 */
#define SMALL_FLOAT_REBIAS     0x1p-112f
#define SMALL_FLOAT_UNREBIAS   0x1p112f
#define SMALL_FLOAT_F16_SHIFT  13u /* 23 mantissa bits - 10 */
#define SMALL_FLOAT_F11_SHIFT  17u
#define SMALL_FLOAT_F10_SHIFT  18u
#define SMALL_FLOAT_F16_BITS   16u
#define SMALL_FLOAT_F16_SIGN   0x8000u
#define SMALL_FLOAT_F16_ABS    0x7fffu
#define SMALL_FLOAT_SIGN_SHIFT (SGX_F32_SIGN_BIT - SMALL_FLOAT_F16_SHIFT - (SMALL_FLOAT_F16_BITS - 1u))
#define SGX_F32_SIGN_BIT       31u
#define SMALL_FLOAT_INF        0x1p16f /* the exponent of the infinity */

/* v's bits in a float of 23 - shift mantissa bits: a half float (is_signed) rounded to the nearest,
 * the unsigned ones rounded down as OpenGL's conversion may (2.1.3), a negative number 0 */
static nir_def *
small_float_bits(nir_builder *b, nir_def *v, unsigned shift, bool is_signed)
{
   nir_def *lim = nir_fmin(b, v, nir_imm_float(b, SMALL_FLOAT_INF));

   lim = nir_fmax(b, lim, nir_imm_float(b, is_signed ? -SMALL_FLOAT_INF : 0.0f));
   nir_def *bits = nir_fmul_imm(b, lim, SMALL_FLOAT_REBIAS);

   if (!is_signed)
      return nir_ushr_imm(b, bits, shift);
   bits = nir_ushr_imm(b, nir_iadd_imm(b, bits, BITFIELD_BIT(shift - 1)), shift);
   return nir_ior(b, nir_iand_imm(b, bits, SMALL_FLOAT_F16_ABS),
                  nir_iand_imm(b, nir_ushr_imm(b, bits, SMALL_FLOAT_SIGN_SHIFT), SMALL_FLOAT_F16_SIGN));
}

/* the other way */
static nir_def *
small_float_value(nir_builder *b, nir_def *bits, unsigned shift, bool is_signed)
{
   if (!is_signed)
      return nir_fmul_imm(b, nir_ishl_imm(b, bits, shift), SMALL_FLOAT_UNREBIAS);
   nir_def *f = nir_ior(b, nir_ishl_imm(b, nir_iand_imm(b, bits, SMALL_FLOAT_F16_ABS), shift),
                        nir_ishl_imm(b, nir_iand_imm(b, bits, SMALL_FLOAT_F16_SIGN), SMALL_FLOAT_F16_BITS));

   return nir_fmul_imm(b, f, SMALL_FLOAT_UNREBIAS);
}

static bool
packed544_is_uint(enum sgx544_rt_packing packing)
{
   return packing == SGX544_RT_PACKING_UINT10_2;
}

/* the channels ch (R, G, B, A) as the target's word; high: RGBA16F's blue and alpha */
static nir_def *
packed544_pack(nir_builder *b, enum sgx544_rt_packing packing, bool high, nir_def *const ch[4])
{
   switch (packing) {
   case SGX544_RT_PACKING_UNORM10_2:
   case SGX544_RT_PACKING_UINT10_2: {
      nir_def *word = NULL;

      /* a multiply and add a channel, alpha in the high bits (as pack_bytes544) */
      for (int c = 3; c >= 0; c--) {
         nir_def *v = packed544_is_uint(packing)
                         ? nir_iand_imm(b, ch[c], c == 3 ? PACKED544_A2_MASK : PACKED544_10_MASK)
                         : nir_f2u32(b, nir_ffloor(b, nir_fadd_imm(b, nir_fmul_imm(b, nir_fsat(b, ch[c]),
                                                                                  c == 3 ? PACKED544_A2_MAX
                                                                                         : PACKED544_10_MAX),
                                                                   0.5f)));

         word = word ? nir_imad(b, word, nir_imm_int(b, PACKED544_10_STEP), v) : v;
      }
      return word;
   }
   case SGX544_RT_PACKING_F11F11F10:
      return nir_imad(b,
                      nir_imad(b, small_float_bits(b, ch[2], SMALL_FLOAT_F10_SHIFT, false),
                               nir_imm_int(b, PACKED544_F11_STEP),
                               small_float_bits(b, ch[1], SMALL_FLOAT_F11_SHIFT, false)),
                      nir_imm_int(b, PACKED544_F11_STEP), small_float_bits(b, ch[0], SMALL_FLOAT_F11_SHIFT, false));
   case SGX544_RT_PACKING_F16F16:
      return nir_ior(b, small_float_bits(b, ch[high ? 2 : 0], SMALL_FLOAT_F16_SHIFT, true),
                     nir_ishl_imm(b, small_float_bits(b, ch[high ? 3 : 1], SMALL_FLOAT_F16_SHIFT, true),
                                  SMALL_FLOAT_F16_BITS));
   default:
      return ch[0];
   }
}

/* the tile's word as its channels; those it has not are 0, and alpha 1 */
static void
packed544_unpack(nir_builder *b, enum sgx544_rt_packing packing, bool high, nir_def *word, nir_def *d[4])
{
   for (unsigned c = 0; c < 4; c++)
      d[c] = packed544_is_uint(packing) ? nir_imm_int(b, c == 3) : nir_imm_float(b, c == 3 ? 1.0f : 0.0f);
   switch (packing) {
   case SGX544_RT_PACKING_UNORM10_2:
   case SGX544_RT_PACKING_UINT10_2:
      for (unsigned c = 0; c < 4; c++) {
         nir_def *u = nir_ushr_imm(b, word, PACKED544_10_BITS * c);

         if (c < 3)
            u = nir_iand_imm(b, u, PACKED544_10_MASK);
         d[c] = packed544_is_uint(packing)
                   ? u
                   : nir_fmul_imm(b, nir_u2f32(b, u), 1.0f / (c == 3 ? PACKED544_A2_MAX : PACKED544_10_MAX));
      }
      break;
   case SGX544_RT_PACKING_F11F11F10:
      d[0] = small_float_value(b, nir_iand_imm(b, word, PACKED544_F11_STEP - 1), SMALL_FLOAT_F11_SHIFT, false);
      d[1] = small_float_value(b, nir_iand_imm(b, nir_ushr_imm(b, word, PACKED544_F11_BITS),
                                               PACKED544_F11_STEP - 1), SMALL_FLOAT_F11_SHIFT, false);
      d[2] = small_float_value(b, nir_ushr_imm(b, word, 2 * PACKED544_F11_BITS), SMALL_FLOAT_F10_SHIFT, false);
      break;
   case SGX544_RT_PACKING_F16F16:
      d[high ? 2 : 0] = small_float_value(b, nir_iand_imm(b, word, BITFIELD_MASK(SMALL_FLOAT_F16_BITS)),
                                          SMALL_FLOAT_F16_SHIFT, true);
      d[high ? 3 : 1] = small_float_value(b, nir_ushr_imm(b, word, SMALL_FLOAT_F16_BITS),
                                          SMALL_FLOAT_F16_SHIFT, true);
      break;
   default:
      d[0] = word;
      break;
   }
}

/* the alpha an earlier pass left in the target's other plane, at this pixel (packed_alpha_unit) */
static nir_def *
packed544_plane_alpha(nir_builder *b, const struct sgx_usse2_spec *spec)
{
   const float size[2] = {1.0f / spec->rt_size[0], 1.0f / spec->rt_size[1]};
   nir_def *uv = nir_fmul(b, nir_fadd_imm(b, nir_ffloor(b, array_frag_xy(b)), 0.5f),
                          nir_imm_vec2(b, size[0], size[1]));
   nir_tex_instr *t = nir_tex_instr_create(b->shader, 2);

   t->op = nir_texop_txl;
   t->sampler_dim = GLSL_SAMPLER_DIM_2D;
   t->dest_type = nir_type_float32;
   t->coord_components = 2;
   t->texture_index = t->sampler_index = spec->rt_alpha_unit - 1;
   t->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, uv);
   t->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_float(b, 0.0f));
   nir_def_init(&t->instr, &t->def, 4, 32);
   nir_builder_instr_insert(b, &t->instr);
   return nir_channel(b, &t->def, 1);
}

/* USSE2, output 0 of a pixel program into a target of packed texels: blended by bl's factors and
 * equations with the tile's (o0, which the blended draw's translucent pass loads), the channels its
 * color mask keeps taken from the tile, and packed, so that the epilogue hands the word over as it is.
 * A float target's colors are not clamped, nor is the blend color */
static bool
lower_packed_output544(nir_shader *nir, const struct sgx_usse2_spec *spec)
{
   const enum sgx544_rt_packing packing = sgx544_rt_pack_packing(spec->rt_pack);
   const bool high = spec->rt_pack & SGX_RT_PACK_HIGH_FLAG;
   const struct sgx2_blend *bl = &spec->blend;
   static const uint8_t keep_flag[4] = {SGX2_BLEND_KEEP_R_FLAG, SGX2_BLEND_KEEP_G_FLAG, SGX2_BLEND_KEEP_B_FLAG,
                                        SGX2_BLEND_KEEP_A_FLAG};
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_variable *out = color_output(nir);

   if (!out || !glsl_type_is_32bit(glsl_without_array(out->type)))
      return false;

   const bool unorm = packing == SGX544_RT_PACKING_UNORM10_2;
   const bool blends = !packed544_is_uint(packing) && srgb544_blends(bl);
   nir_builder b = nir_builder_create(impl);
   bool progress = false;

   nir_foreach_block (block, impl) {
      nir_foreach_instr_safe (instr, block) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *st = nir_instr_as_intrinsic(instr);

         if (st->intrinsic != nir_intrinsic_store_deref ||
             nir_deref_instr_get_variable(nir_src_as_deref(st->src[0])) != out)
            continue;
         b.cursor = nir_before_instr(instr);
         nir_def *v = st->src[1].ssa;
         nir_def *ch[4], *d[4];

         for (unsigned c = 0; c < 4; c++) {
            ch[c] = c < v->num_components ? nir_channel(&b, v, c)
                    : packed544_is_uint(packing) ? nir_imm_int(&b, c == 3)
                                                 : nir_imm_float(&b, c == 3 ? 1.0f : 0.0f);
            if (unorm)
               ch[c] = nir_fsat(&b, ch[c]);
         }
         out->type = glsl_uint_type();
         if (bl->enable)
            packed544_unpack(&b, packing, high, load_tile(&b, out), d);
         if (blends) {
            nir_def *kc[4], *r[4];

            if (spec->rt_alpha_unit)
               d[3] = packed544_plane_alpha(&b, spec);
            for (unsigned c = 0; c < 4; c++)
               kc[c] = nir_imm_float(&b, unorm ? CLAMP(spec->rt_blend_color[c], 0.0f, 1.0f)
                                               : spec->rt_blend_color[c]);
            nir_def *s = nir_vec(&b, ch, 4), *dv = nir_vec(&b, d, 4), *k = nir_vec(&b, kc, 4);

            for (unsigned c = 0; c < 4; c++) {
               const bool a = c == 3;

               r[c] = blend_func(&b, srgb544_func[a ? bl->alpha_func : bl->rgb_func], nir_channel(&b, s, c),
                                 blend_factor(&b, srgb544_factor[a ? bl->alpha_src : bl->rgb_src], s, dv, k, c),
                                 nir_channel(&b, dv, c),
                                 blend_factor(&b, srgb544_factor[a ? bl->alpha_dst : bl->rgb_dst], s, dv, k, c));
            }
            memcpy(ch, r, sizeof(ch));
         }
         for (unsigned c = 0; c < 4 && bl->enable; c++)
            if (bl->keep & keep_flag[c])
               ch[c] = d[c];
         nir_store_deref(&b, nir_build_deref_var(&b, out), packed544_pack(&b, packing, high, ch), 0x1);
         nir_instr_remove(instr);
         progress = true;
      }
   }
   if (progress)
      NIR_PASS(_, nir, nir_opt_dce);
   return progress;
}

/* MRT, a pass a color buffer: the pass for buffer t keeps FRAG_RESULT_DATA0
 * + t as output 0 and drops the other DATA outputs (gl_FragColor stays: it
 * writes every buffer) */
static void
remap_outputs(nir_shader *nir, unsigned t)
{
   bool demoted = false;

   /* gl_FragData is one array variable at FRAG_RESULT_DATA0: an element a
    * variable first, each at its own location */
   NIR_PASS(_, nir, nir_lower_io_array_vars_to_elements_no_indirects, true);

   nir_foreach_shader_out_variable (var, nir) {
      int loc = var->data.location;

      if (loc < FRAG_RESULT_DATA0 || loc >= FRAG_RESULT_DATA0 + 8)
         continue;
      if (loc == FRAG_RESULT_DATA0 + (int)t) {
         var->data.location = FRAG_RESULT_DATA0;
      } else {
         var->data.mode = nir_var_shader_temp;
         demoted = true;
      }
   }
   if (demoted) {
      nir_fixup_deref_modes(nir);
      NIR_PASS(_, nir, nir_lower_vars_to_ssa);
      NIR_PASS(_, nir, nir_opt_dce);
      NIR_PASS(_, nir, nir_remove_dead_variables, nir_var_shader_temp, NULL);
   }
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
}

static bool
drop_discard(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   switch (in->intrinsic) {
   case nir_intrinsic_terminate:
   case nir_intrinsic_terminate_if:
   case nir_intrinsic_demote:
   case nir_intrinsic_demote_if:
      nir_instr_remove(&in->instr);
      return true;
   default:
      return false;
   }
}

/* A line drawn by a discarding program (a discard, st's alpha test) locks
 * the 3D core up, also when the discard is never taken (ISA.md "Phases,
 * visibility feedback and discard"). For lines the program goes without its
 * discards: every pixel of the line kept. gl_FragDepth (depthf) on lines
 * is fine. */
static void
drop_discards(nir_shader *nir)
{
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, drop_discard,
            nir_metadata_control_flow, NULL);
   NIR_PASS(_, nir, nir_opt_dce);
   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));
}

/* GL_SAMPLE_COVERAGE and GL_SAMPLE_ALPHA_TO_COVERAGE on a 4x target.
 *
 * The ISP has no per-fragment sample mask: a 4x render's coverage is the
 * rasterizer's (the TE's 2x2 sample grid, resolved by the PBE at the end of
 * the tile), and no TA or ISP state word picks samples for one fragment
 * (STATE.md "Multisampling (4x)", ISA.md "Phases, visibility feedback and
 * discard").  So the coverage a fragment is owed is emulated with the pixel
 * keeping or dropping all four of its samples: a 2x2 lattice gives a pixel
 * one of the render's four samples' bits from its position (x & 1, y & 1),
 * and the fragment is discarded unless that bit is in st's mask -- the mask
 * GL_SAMPLE_COVERAGE and GL_SAMPLE_ALPHA_TO_COVERAGE make.  A mask of k bits
 * then keeps exactly k/4 of the pixels (each bit of the 2x2 lattice comes up
 * a quarter of the time), coverage 0 kills every fragment and coverage 0xf
 * keeps all, and an inverted mask keeps exactly the pixels its complement
 * dropped: dEQP's multisample.proportionality and .sample_coverage_invert
 * tests measure those three properties, and pass.
 *
 * Alpha to coverage keeps a bit when the fragment's alpha is past the bit's
 * quarter (alpha >= (bit + 0.5) / 4).
 *
 * It is a dither, not sample coverage: a kept pixel keeps all four of its
 * samples (depth and stencil too), the pixels a draw drops show what is
 * under them where the hardware would blend the two inside a pixel, and the
 * pattern is the 2x2 lattice's, not the PBE's sample positions.  The DDK's
 * own ES2 does the mask in the ISP; no state word for it is in the captures,
 * so this cannot do better.  The mask bits and the alpha-to-coverage switch
 * come from the draw (SGX_K_COVERAGE), so the program is the same for every
 * coverage value: only a draw that needs it compiles this variant
 * (sgx_fs_for). */
struct coverage_state {
   bool done;
   uint8_t spec; /* coverage_k */
};

/* one of the coverage emulation's floats (sgx_draw.c fill_consts) */
static nir_def *
load_k(nir_builder *b, unsigned k)
{
   return nir_load_uniform(b, 1, 32, nir_imm_int(b, 0), .base = k, .range = 1,
                           .dest_type = nir_type_float32);
}

/* ... or, on a USSE2 core, whose programs are made for the draw, its value (spec, the draw's
 * sgx_usse2_spec.coverage; 0 for the other cores) */
static nir_def *
coverage_k(nir_builder *b, unsigned i, uint8_t spec)
{
   if (!spec)
      return load_k(b, SGX_K_COVERAGE + i);
   const bool on = i < SGX_COVERAGE_SAMPLES ? spec & BITFIELD_BIT(i) : spec & SGX_COVERAGE_ALPHA_FLAG;

   return nir_imm_float(b, on ? 1.0f : 0.0f);
}

static void emit_coverage_discard(nir_builder *b, nir_def *color, uint8_t spec);

static bool
add_coverage_discard(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct coverage_state *st = data;
   nir_def *color;
   int loc;

   if (st->done)
      return false;
   /* st hands the driver a fragment shader whose output is still its variable
    * (the compiler lowers I/O itself): the store is a store_deref then */
   if (in->intrinsic == nir_intrinsic_store_output) {
      loc = nir_intrinsic_io_semantics(in).location;
      color = in->src[0].ssa;
   } else if (in->intrinsic == nir_intrinsic_store_deref) {
      nir_variable *v =
         nir_deref_instr_get_variable(nir_src_as_deref(in->src[0]));

      if (!v || v->data.mode != nir_var_shader_out)
         return false;
      loc = v->data.location;
      color = in->src[1].ssa;
   } else
      return false;
   if (loc != FRAG_RESULT_COLOR && loc != FRAG_RESULT_DATA0)
      return false;
   st->done = true;
   b->cursor = nir_before_instr(&in->instr);
   emit_coverage_discard(b, color, st->spec);
   return true;
}

/* the discard itself, at b's cursor; color is the fragment's final color
 * (its alpha is alpha to coverage's) */
static void
emit_coverage_discard(nir_builder *b, nir_def *color, uint8_t spec)
{
   /* the pixel's position: list A iterator 14 is source 0 of the PDS
    * (docs/PDS.md); an ES 2.0 fragment shader has no gl_FragCoord, so the
    * input is the driver's own */
   nir_variable *fc = nir_find_variable_with_location(b->shader,
                                                      nir_var_shader_in,
                                                      VARYING_SLOT_POS);

   if (!fc) {
      fc = nir_variable_create(b->shader, nir_var_shader_in,
                               glsl_vec4_type(), "gl_FragCoord");
      fc->data.location = VARYING_SLOT_POS;
      fc->data.interpolation = INTERP_MODE_NONE;
   }
   nir_def *p = b->shader->info.io_lowered
                   ? nir_load_input(b, 4, 32, nir_imm_int(b, 0), .base = 0,
                                    .dest_type = nir_type_float32,
                                    .io_semantics.location = VARYING_SLOT_POS,
                                    .io_semantics.num_slots = 1)
                   : nir_load_var(b, fc);
   /* (the pixel's bit of the 2x2 lattice: x & 1, y & 1, from the position's
    * half-pixel parity) */
   nir_def *px = nir_fge_imm(b, nir_ffract(b, nir_fmul_imm(
                                        b, nir_channel(b, p, 0), 0.5f)),
                             0.5f);
   nir_def *py = nir_fge_imm(b, nir_ffract(b, nir_fmul_imm(
                                        b, nir_channel(b, p, 1), 0.5f)),
                             0.5f);
   nir_def *band = coverage_k(b, SGX_COVERAGE_SAMPLES, spec);
   nir_def *keep;
   nir_def *m01, *m23, *m;
   nir_def *fx = nir_b2f32(b, px), *fy = nir_b2f32(b, py);

   /* the lattice's bit: the mask's four bits, picked by (x & 1, y & 1) */
   m01 = nir_bcsel(b, px, coverage_k(b, 1, spec), coverage_k(b, 0, spec));
   m23 = nir_bcsel(b, px, coverage_k(b, 3, spec), coverage_k(b, 2, spec));
   m = nir_bcsel(b, py, m23, m01);
   /* alpha to coverage: the bit's quarter against the fragment's alpha */
   nir_def *a = color->num_components > 3 ? nir_channel(b, color, 3)
                                          : nir_imm_float(b, 1.0f);

   if (a->bit_size == 16)
      a = nir_f2f32(b, a);
   nir_def *t = nir_ffma(b, fx, nir_imm_float(b, 0.25f),
                         nir_ffma(b, fy, nir_imm_float(b, 0.5f),
                                  nir_imm_float(b, 0.125f)));
   keep = nir_ior(b, nir_flt_imm(b, m, 0.5f),
                  nir_iand(b, nir_fge_imm(b, band, 0.5f),
                              nir_flt(b, a, t)));
   nir_discard_if(b, keep);
   b->shader->info.fs.uses_discard = true;
}

static void
lower_coverage(nir_shader *nir, uint8_t spec)
{
   struct coverage_state st = {.spec = spec};

   /* one store of the color, at the program's end (color_output): the
    * discard before it covers every path, and alpha to coverage reads the
    * final alpha.  (A program with its I/O already lowered is one of st's
    * straight-line builtins: one store.) */
   if (!nir->info.io_lowered)
      color_output(nir);
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, add_coverage_discard,
            nir_metadata_control_flow, &st);
   /* no color output: the mask alone, at the end */
   if (!st.done) {
      nir_function_impl *impl = nir_shader_get_entrypoint(nir);
      nir_builder b = nir_builder_at(nir_after_impl(impl));

      emit_coverage_discard(&b, nir_imm_float(&b, 1.0f), spec);
      nir_progress(true, impl, nir_metadata_none);
   }
}

/* nir_lower_clip_vs stores CLIP_DIST0 (planes 0-3) only when one of them is
 * enabled, CLIP_DIST1 (4-7) only when one of those is.  The compiler counts
 * the planes from the variables (0..n-1, the TA's output select), so with
 * planes 4 and 5 alone it enables 0-5 and planes 0-3 read whatever cp
 * registers held: those distances written 0.0 (inside), as the lowering
 * itself writes a disabled plane below the last one. */
static void
fill_clip_dist0(nir_shader *nir)
{
   bool d0 = false, d1 = false;

   nir_foreach_shader_out_variable (var, nir) {
      d0 |= var->data.location == VARYING_SLOT_CLIP_DIST0;
      d1 |= var->data.location == VARYING_SLOT_CLIP_DIST1;
   }
   if (!d1 || d0)
      return;
   nir_variable *v = nir_variable_create(nir, nir_var_shader_out,
                                         glsl_vec4_type(), "sgx_clipdist0");
   v->data.location = VARYING_SLOT_CLIP_DIST0;
   nir_builder b = nir_builder_at(nir_after_impl(nir_shader_get_entrypoint(nir)));
   nir_store_var(&b, v, nir_imm_vec4(&b, 0, 0, 0, 0), 0xf);
   nir->info.outputs_written |= BITFIELD64_BIT(VARYING_SLOT_CLIP_DIST0);
}

/* GL_EXT_clip_control's [0,1] clip depth: the TA clips z to [-w, w] whichever
 * the mode, so a vertex with z < 0 is not clipped there, reaches the ISP and
 * its depth clamps to 0 instead of the clear's value.  The plane that mode
 * needs is z >= 0, which the TA's user clip planes do: the vertex program
 * writes z as a clip distance of its own and the TA keeps the fragments no
 * plane rejects (the driver enables planes 0..n_clip-1, sgx_compile.c's
 * emit_clip_distance).  Only for a [0,1] draw (rasterizer.clip_halfz): the
 * [-1,1] one clips z < 0 already.  An application's own planes would come
 * first and this only adds one when it has none (ES 2.0 has no
 * gl_ClipDistance), rather than renumbering them. */
static void
add_halfz_clip_plane(nir_shader *nir)
{
   nir_foreach_shader_out_variable (v, nir) {
      if (v->data.location == VARYING_SLOT_CLIP_DIST0 ||
          v->data.location == VARYING_SLOT_CLIP_DIST1)
         return; /* the application's planes */
   }
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_variable *clip = NULL;

   nir_foreach_block (block, impl) {
      nir_foreach_instr_safe (instr, block) {
         nir_intrinsic_instr *st;
         nir_def *pos = NULL;

         if (instr->type != nir_instr_type_intrinsic)
            continue;
         st = nir_instr_as_intrinsic(instr);
         if (st->intrinsic == nir_intrinsic_store_deref) {
            nir_variable *pv =
               nir_deref_instr_get_variable(nir_src_as_deref(st->src[0]));

            if (pv && pv->data.mode == nir_var_shader_out &&
                pv->data.location == VARYING_SLOT_POS)
               pos = st->src[1].ssa;
         } else if (st->intrinsic == nir_intrinsic_store_output &&
                    nir_intrinsic_io_semantics(st).location ==
                       VARYING_SLOT_POS &&
                    nir_src_is_const(st->src[1]) &&
                    nir_src_as_uint(st->src[1]) == 0) {
            pos = st->src[0].ssa;
         }
         if (!pos || pos->num_components < 3)
            continue;
         if (!clip) {
            clip = nir_variable_create(
               nir, nir_var_shader_out,
               glsl_array_type(glsl_float_type(), 1, sizeof(float)),
               "gl_ClipDistance");
            clip->data.location = VARYING_SLOT_CLIP_DIST0;
            clip->data.compact = 1;
            nir->info.outputs_written |= BITFIELD64_BIT(VARYING_SLOT_CLIP_DIST0);
            nir->info.clip_distance_array_size = 1;
         }
         nir_builder b = nir_builder_at(nir_after_instr(instr));
         nir_def *z = nir_channel(&b, pos, 2);

         if (z->bit_size != 32)
            z = nir_f2f32(&b, z);
         nir_deref_instr *d = nir_build_deref_var(&b, clip);

         d = nir_build_deref_array_imm(&b, d, 0);
         nir_store_deref(&b, d, z, 0x1);
      }
   }
}

/* ARB_depth_clamp.  The TA clips z to [-w, w] and no control of that is
 * known (docs/GL3.md), so a clamped draw's vertex program keeps z inside,
 * clamp(z, -w, w), and hands the fragment program its window depth before
 * the divide, z * scale + w * translate (the viewport's, SGX_K_DCLAMP), and
 * w; the fragment program writes their quotient clamped to the depth range
 * as gl_FragDepth (lower_dclamp_fs).  A vec2 varying of its own, matched by
 * name, only for a fragment variant that writes it (a depth buffer bound):
 * without one, z kept inside is all the clamp changes */
#define SGX_DCLAMP_NAME "sgx_dclamp"
#define SGX_DCLAMP_SLOT (VARYING_SLOT_VAR0 + 31)

static void
lower_dclamp_vs(nir_shader *nir, bool varying)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_variable *dv = NULL;

   nir_foreach_block (block, impl) {
      nir_foreach_instr_safe (instr, block) {
         nir_intrinsic_instr *st;
         nir_variable *pv;

         if (instr->type != nir_instr_type_intrinsic)
            continue;
         st = nir_instr_as_intrinsic(instr);
         if (st->intrinsic != nir_intrinsic_store_deref)
            continue;
         pv = nir_deref_instr_get_variable(nir_src_as_deref(st->src[0]));
         if (!pv || pv->data.mode != nir_var_shader_out ||
             pv->data.location != VARYING_SLOT_POS ||
             st->src[1].ssa->num_components != 4 ||
             st->src[1].ssa->bit_size != 32 ||
             (nir_intrinsic_write_mask(st) & 0xf) != 0xf)
            continue;
         if (varying && !dv) {
            dv = nir_variable_create(nir, nir_var_shader_out,
                                     glsl_vec_type(2), SGX_DCLAMP_NAME);
            dv->data.location = SGX_DCLAMP_SLOT;
            dv->data.precision = GLSL_PRECISION_HIGH;
            nir->info.outputs_written |= BITFIELD64_BIT(SGX_DCLAMP_SLOT);
         }
         nir_builder b = nir_builder_at(nir_before_instr(instr));
         nir_def *pos = st->src[1].ssa;
         nir_def *z = nir_channel(&b, pos, 2), *w = nir_channel(&b, pos, 3);
         nir_def *zc = nir_fmin(&b, nir_fmax(&b, z, nir_fneg(&b, w)), w);

         if (dv) {
            nir_def *k = nir_load_uniform(&b, 2, 32, nir_imm_int(&b, 0),
                                          .base = SGX_K_DCLAMP, .range = 2,
                                          .dest_type = nir_type_float32);
            nir_def *d = nir_ffma(&b, z, nir_channel(&b, k, 0),
                                  nir_fmul(&b, w, nir_channel(&b, k, 1)));

            nir_store_var(&b, dv, nir_vec2(&b, d, w), 0x3);
         }
         nir_src_rewrite(&st->src[1],
                         nir_vec4(&b, nir_channel(&b, pos, 0),
                                  nir_channel(&b, pos, 1), zc, w));
      }
   }
   nir_progress(true, impl, nir_metadata_control_flow);
}

/* the fragment half: gl_FragDepth from the varying, or the program's own,
 * clamped to the depth range */
static void
lower_dclamp_fs(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_variable *depth = NULL;
   bool written = false;

   nir_foreach_shader_out_variable (v, nir) {
      if (v->data.location == FRAG_RESULT_DEPTH)
         depth = v;
   }
   nir_foreach_block (block, impl) {
      nir_foreach_instr_safe (instr, block) {
         nir_intrinsic_instr *st;

         if (!depth || instr->type != nir_instr_type_intrinsic)
            continue;
         st = nir_instr_as_intrinsic(instr);
         if (st->intrinsic != nir_intrinsic_store_deref ||
             nir_deref_instr_get_variable(nir_src_as_deref(st->src[0])) !=
                depth ||
             st->src[1].ssa->bit_size != 32)
            continue;
         nir_builder b = nir_builder_at(nir_before_instr(instr));
         nir_def *k = nir_load_uniform(&b, 2, 32, nir_imm_int(&b, 0),
                                       .base = SGX_K_DCLAMP, .range = 2,
                                       .dest_type = nir_type_float32);
         nir_def *d = nir_channel(&b, st->src[1].ssa, 0);

         d = nir_fmin(&b, nir_fmax(&b, d, nir_channel(&b, k, 0)),
                      nir_channel(&b, k, 1));
         nir_src_rewrite(&st->src[1],
                         st->src[1].ssa->num_components == 1
                            ? d
                            : nir_vector_insert_imm(&b, st->src[1].ssa, d, 0));
         written = true;
      }
   }
   if (!written) {
      nir_variable *in = nir_variable_create(nir, nir_var_shader_in,
                                             glsl_vec_type(2), SGX_DCLAMP_NAME);
      nir_builder b = nir_builder_at(nir_after_impl(impl));

      in->data.location = SGX_DCLAMP_SLOT;
      in->data.interpolation = INTERP_MODE_SMOOTH;
      in->data.precision = GLSL_PRECISION_HIGH;
      nir->info.inputs_read |= BITFIELD64_BIT(SGX_DCLAMP_SLOT);
      if (!depth) {
         depth = nir_variable_create(nir, nir_var_shader_out,
                                     glsl_float_type(), "gl_FragDepth");
         depth->data.location = FRAG_RESULT_DEPTH;
         nir->info.outputs_written |= BITFIELD64_BIT(FRAG_RESULT_DEPTH);
      }
      nir_def *v = nir_load_var(&b, in);
      nir_def *k = nir_load_uniform(&b, 2, 32, nir_imm_int(&b, 0),
                                    .base = SGX_K_DCLAMP, .range = 2,
                                    .dest_type = nir_type_float32);
      nir_def *d = nir_fdiv(&b, nir_channel(&b, v, 0), nir_channel(&b, v, 1));

      d = nir_fmin(&b, nir_fmax(&b, d, nir_channel(&b, k, 0)),
                   nir_channel(&b, k, 1));
      nir_store_var(&b, depth, d, 0x1);
   }
   nir_progress(true, impl, nir_metadata_none);
}

/* a plain sample's coordinate, of comps components */
static bool
pds_coord_use(nir_src *u, unsigned comps)
{
   if (nir_src_is_if(u))
      return false;
   nir_instr *ui = nir_src_use_instr(u);
   if (ui->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *t = nir_instr_as_tex(ui);
   int tci = nir_tex_instr_src_index(t, nir_tex_src_coord);
   return t->op == nir_texop_tex && tci >= 0 && u == &t->src[tci].src &&
          nir_tex_instr_src_index(t, nir_tex_src_bias) < 0 &&
          nir_tex_instr_src_index(t, nir_tex_src_projector) < 0 &&
          t->coord_components == comps;
}

/* a mov of a value's first comps components: an ARB program's texcoord[n]
 * read as a 2D coordinate, or GLSL's .xy of a vec4 varying (nir_channels).
 * The compiler shrinks a load used only through it to the load itself. */
static bool
prefix_mov(nir_instr *instr, unsigned comps)
{
   if (instr->type != nir_instr_type_alu)
      return false;
   nir_alu_instr *m = nir_instr_as_alu(instr);
   if (m->op != nir_op_mov || m->def.num_components != comps)
      return false;
   for (unsigned i = 0; i < comps; i++) {
      if (m->src[0].swizzle[i] != i)
         return false;
   }
   return true;
}

/* A non-dependent sample (the PDS samples it, the compiler's
 * sample_only_load): a plain one whose coordinate is a varying as loaded,
 * or its first components (prefix_mov), every use of that load a sample of
 * the same kind.  Otherwise the program samples it (dependent), the TPU
 * taking its LOD from the quad. */
static bool
pds_sample(nir_tex_instr *tex)
{
   int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   unsigned comps = tex->coord_components;

   if (tex->op != nir_texop_tex || tex->is_array || ci < 0 ||
       nir_tex_instr_src_index(tex, nir_tex_src_bias) >= 0 ||
       nir_tex_instr_src_index(tex, nir_tex_src_projector) >= 0)
      return false;
   nir_instr *pi = nir_def_instr(tex->src[ci].src.ssa);
   if (prefix_mov(pi, comps))
      pi = nir_def_instr(nir_instr_as_alu(pi)->src[0].src.ssa);
   if (pi->type != nir_instr_type_intrinsic)
      return false;
   nir_intrinsic_instr *ld = nir_instr_as_intrinsic(pi);
   /* (before nir_lower_io, the compiler's, a varying is a load_deref of an
    * input variable) */
   bool input = ld->intrinsic == nir_intrinsic_load_input ||
                ld->intrinsic == nir_intrinsic_load_interpolated_input;
   if (ld->intrinsic == nir_intrinsic_load_deref) {
      nir_deref_instr *d = nir_src_as_deref(ld->src[0]);
      input = d && d->deref_type == nir_deref_type_var &&
              d->var->data.mode == nir_var_shader_in;
   }
   if (!input || ld->def.num_components < comps)
      return false;
   nir_foreach_use_including_if (u, &ld->def) {
      if (!nir_src_is_if(u) && prefix_mov(nir_src_use_instr(u), comps)) {
         nir_alu_instr *m = nir_instr_as_alu(nir_src_use_instr(u));

         nir_foreach_use_including_if (v, &m->def) {
            if (!pds_coord_use(v, comps))
               return false;
         }
      } else if (ld->def.num_components != comps || !pds_coord_use(u, comps)) {
         return false;
      }
   }
   return true;
}

/* the units a sample may read: its texture_index, or before the samplers
 * are lowered its variable's binding (an array of them indexed by a value:
 * all of its units) */
static uint32_t
tex_units(nir_tex_instr *tex)
{
   int d = nir_tex_instr_src_index(tex, nir_tex_src_texture_deref);

   if (d < 0)
      return tex->texture_index < 32 ? 1u << tex->texture_index : 0;
   nir_deref_instr *deref = nir_src_as_deref(tex->src[d].src);
   nir_variable *var = nir_deref_instr_get_variable(deref);
   if (!var)
      return ~0u;
   unsigned first = var->data.binding, n = 1;
   if (deref->deref_type == nir_deref_type_array) {
      if (nir_src_is_const(deref->arr.index))
         first += nir_src_as_uint(deref->arr.index);
      else
         n = MAX2(glsl_get_aoa_size(var->type), 1);
   }
   return first < 32 ? BITFIELD_RANGE(first, MIN2(n, 32 - first)) : 0;
}

/* a 2D sample the PDS projects (the compiler's find_projected): x and y of
 * a varying over its w */
static bool
pds_projected(nir_tex_instr *tex)
{
   int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   int pi = nir_tex_instr_src_index(tex, nir_tex_src_projector);

   if (tex->sampler_dim != GLSL_SAMPLER_DIM_2D || tex->coord_components != 2 ||
       ci < 0 || pi < 0)
      return false;
   nir_scalar x = nir_scalar_chase_movs(nir_get_scalar(tex->src[ci].src.ssa, 0));
   nir_scalar y = nir_scalar_chase_movs(nir_get_scalar(tex->src[ci].src.ssa, 1));
   nir_scalar w = nir_scalar_chase_movs(nir_get_scalar(tex->src[pi].src.ssa, 0));

   return x.def == y.def && x.def == w.def && x.comp == 0 && y.comp == 1 &&
          w.comp == 3 && nir_def_instr(x.def)->type == nir_instr_type_intrinsic;
}

/* a 2-D shadow compare: smp .pcf has no PDS form, so a sample of one is the
 * program's however its coordinate arrives (sgx_compile.c) */
static bool
shadow_tex(nir_tex_instr *tex)
{
   return tex->sampler_dim == GLSL_SAMPLER_DIM_2D &&
          (tex->is_shadow ||
           nir_tex_instr_src_index(tex, nir_tex_src_comparator) >= 0);
}

/* an implicit-LOD 1D, 2D or cube sample; a projected one with a bias
 * (lower_dep_lod divides it), 1D (nir_lower_tex divides it) or one the PDS
 * doesn't project: a volume's, or a 2D one over another component than w
 * (textureProj with a vec3), whose divide is the program's, so the sample
 * is dependent and its LOD the covered pixels' (piglit tex-miplevel-selection
 * textureProj 2D and 3D read the base level); and a 2D shadow one, which
 * the PDS never projects (shadow_tex): textureProj 2DShadow read the base
 * level too.  The others keep the PDS's projection */
static bool
lod_sample(nir_tex_instr *tex)
{
   return (tex->op == nir_texop_tex || tex->op == nir_texop_txb) &&
          (tex->sampler_dim == GLSL_SAMPLER_DIM_1D ||
           tex->sampler_dim == GLSL_SAMPLER_DIM_2D ||
           ((tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE ||
             tex->sampler_dim == GLSL_SAMPLER_DIM_3D) &&
            !tex->is_array)) &&
          nir_tex_instr_src_index(tex, nir_tex_src_coord) >= 0 &&
          (nir_tex_instr_src_index(tex, nir_tex_src_projector) < 0 ||
           nir_tex_instr_src_index(tex, nir_tex_src_bias) >= 0 ||
           tex->sampler_dim == GLSL_SAMPLER_DIM_1D || shadow_tex(tex) ||
           (!pds_projected(tex) && !tex->is_shadow &&
            nir_tex_instr_src_index(tex, nir_tex_src_comparator) < 0)) &&
          nir_tex_instr_src_index(tex, nir_tex_src_texture_handle) < 0;
}

/* A cube sample the PDS makes takes its LOD from the face coordinates of
 * the quad's pixels: one on another face than its neighbor's (a quad
 * across an edge) takes the jump between the faces' coordinates as the
 * derivative, a level or more too high (measured: piglit
 * tex-miplevel-selection texture() Cube, a 3x3 quad whose third column is
 * on the next face, read level 5 at LOD 4).  With SGX_DEBUG=cubelod its LOD
 * is the program's (cube_lod); off by default for its cost, about 28
 * instructions where the PDS sampled alone.  Not a shadow one: its compare
 * keeps the PDS path */
static bool
pds_cube(nir_tex_instr *tex)
{
   return (sgx_drv_debug & SGX_DEBUG_CUBE_LOD) &&
          tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE && !tex->is_shadow &&
          nir_tex_instr_src_index(tex, nir_tex_src_comparator) < 0;
}

/* one the program makes itself: a 1D one always, a 2D one a texel high
 * whose coordinate lower_1d builds; and a shadow sample (without its LOD
 * from derivatives the TPU reads the base level at every LOD and a mip
 * filter finds nothing, the whole texture.shadow.*_mipmap_nearest group);
 * a cube's LOD (pds_cube) */
static bool
dep_lod_sample(nir_tex_instr *tex, bool no_pds)
{
   return lod_sample(tex) &&
          (tex->sampler_dim == GLSL_SAMPLER_DIM_1D || no_pds ||
           !pds_sample(tex) || shadow_tex(tex) || pds_cube(tex));
}

/* the units a sample with a texel offset reads (textureOffset and the
 * others; texelFetchOffset's is exact as it is: sgx_lower_tex) */
uint32_t
offset_units(nir_shader *nir)
{
   uint32_t units = 0;

   nir_foreach_function_impl (impl, nir) {
      nir_foreach_block (b, impl) {
         nir_foreach_instr (instr, b) {
            if (instr->type != nir_instr_type_tex)
               continue;
            nir_tex_instr *tex = nir_instr_as_tex(instr);
            if (tex->op != nir_texop_txf &&
                nir_tex_instr_src_index(tex, nir_tex_src_offset) >= 0)
               units |= tex_units(tex);
         }
      }
   }
   return units;
}

/* the units only textureSize and the other queries read */
static uint32_t
query_units(nir_shader *nir)
{
   uint32_t query = 0, read = 0;

   nir_foreach_function_impl (impl, nir) {
      nir_foreach_block (b, impl) {
         nir_foreach_instr (instr, b) {
            if (instr->type != nir_instr_type_tex)
               continue;
            nir_tex_instr *tex = nir_instr_as_tex(instr);
            if (nir_tex_instr_is_query(tex) && tex->op != nir_texop_lod)
               query |= tex_units(tex);
            else
               read |= tex_units(tex);
         }
      }
   }
   return query & ~read;
}

struct dep_lod_data {
   uint32_t units;  /* dep_mip */
   uint32_t planar; /* units read a plane at a time: dependent anyway */
   bool no_pds;     /* every sample dependent (no_pds_samples) */
};

/* the units a fragment shader's implicit-LOD dependent samples read */
static uint32_t
dep_lod_units(nir_shader *nir, bool no_pds)
{
   uint32_t units = 0;

   if (nir->info.stage != MESA_SHADER_FRAGMENT)
      return 0;
   nir_foreach_function_impl (impl, nir) {
      nir_foreach_block (b, impl) {
         nir_foreach_instr (instr, b) {
            if (instr->type == nir_instr_type_tex &&
                dep_lod_sample(nir_instr_as_tex(instr), no_pds))
               units |= tex_units(nir_instr_as_tex(instr));
         }
      }
   }
   return units;
}

/* An implicit-LOD dependent sample of a mipmapped texture takes the wrong
 * LOD in a quad its primitive covers only in part: the TPU seems to take it
 * from the covered pixels' coordinates alone (measured: a texture2D(s,
 * uv * one) against texture2D(s, uv), NEAREST_MIPMAP_NEAREST, differs in
 * the 128 pixels of the quads on a quad's diagonal, and nowhere else; the
 * helpers hold the coordinate, dFdx of it is the same everywhere).  With
 * the gradients from fdsx / fdsy (coarse: every pixel of the quad gets the
 * same) it matches the PDS sample: the sample becomes a txd, which smp
 * takes as it is (LOD mode 3, hwt_grad).  A bias scales the gradients by
 * 2^bias.  Not in divergent flow, where derivatives are undefined; only on
 * the units in data (dep_mip).  An RG32 / RGBA32 unit's samples too, plain
 * ones included: the compiler reads each plane dependently (tex_r32x2 / x4;
 * dEQP-GLES3 texture.specification.basic_teximage2d.rg32ui_2d).
 *
 * A cube sample does the same (measured: textureCube(s, d * one) takes
 * level 0 in the quads on the diagonal, mesa/tests/sgx_cubelod.c), but smp
 * takes no cube gradients (ISA.md, hwt_cubegrad: the 3D form returns the
 * last level, the 2D one reads the direction's x and y derivatives
 * unprojected).  So its LOD is computed here and the sample becomes a txl:
 * log2 of the longer derivative of the face coordinates d/|ma| times half
 * the face's width (cube_lod_n).  The direction's own derivative over |ma|
 * (what this took before) leaves out ma's change across the quad: where
 * the direction turns across a face edge it came out 0.5 low, a level
 * below the TPU's there (cubecorner, a probe on a CE5300 board).  A volume's
 * sample also becomes a txl, its LOD from the derivatives scaled by the
 * base level's size (grad_lod): smp takes no 3D gradients. */
/* the base level's size along axis c as a float: the draw's float
 * constant when the unit is known and it has one (txs's would go through an
 * integer and back) */
static nir_def *
tex_size_f(nir_builder *b, nir_tex_instr *tex, unsigned c)
{
   if (c < 2 && tex->texture_index < SGX_K_TEXSIZE_UNITS &&
       nir_tex_instr_src_index(tex, nir_tex_src_texture_deref) < 0)
      return nir_load_uniform(
         b, 1, 32, nir_imm_int(b, 0),
         .base = SGX_K_TEXSIZE + 2 * tex->texture_index + c, .range = 1,
         .dest_type = nir_type_float32);
   return nir_i2f32(b, nir_channel(b, nir_get_texture_size(b, tex), c));
}

/* a cube sample's LOD from the direction's derivatives dx, dy (32-bit):
 * the face coordinates d/|ma| change by (dx - d tx) / |ma|, tx the major
 * axis's change over its value; log2 of the longer change times half the
 * face's width (lower_dep_lod).  rma2: 1 / ma^2 */
static nir_def *
cube_lod_t(nir_builder *b, nir_tex_instr *tex, nir_def *coord, nir_def *dx,
           nir_def *dy, nir_def *tx, nir_def *ty, nir_def *rma2)
{
   nir_def *px = nir_ffma(b, coord, nir_replicate(b, nir_fneg(b, tx), 3), dx);
   nir_def *py = nir_ffma(b, coord, nir_replicate(b, nir_fneg(b, ty), 3), dy);
   nir_def *rho = nir_fmax(b, nir_fdot(b, px, px), nir_fdot(b, py, py));
   nir_def *k = nir_fmul_imm(b, tex_size_f(b, tex, 0), 0.5);

   return nir_fmul_imm(
      b, nir_flog2(b, nir_fmul(b, nir_fmul(b, rho, rma2), nir_fmul(b, k, k))),
      0.5);
}

/* (the major axis as the face's signed axis n, cube_face) */
static nir_def *
cube_lod_n(nir_builder *b, nir_tex_instr *tex, nir_def *coord, nir_def *dx,
           nir_def *dy, nir_def *n)
{
   nir_def *rma = nir_frcp(b, nir_fdot(b, coord, n));

   return cube_lod_t(b, tex, coord, dx, dy,
                     nir_fmul(b, nir_fdot(b, dx, n), rma),
                     nir_fmul(b, nir_fdot(b, dy, n), rma),
                     nir_fmul(b, rma, rma));
}

/* |ma|, a direction's largest magnitude */
static nir_def *
cube_ma(nir_builder *b, nir_def *coord)
{
   nir_def *a = nir_fabs(b, coord);

   return nir_fmax(b, nir_fmax(b, nir_channel(b, a, 0), nir_channel(b, a, 1)),
                   nir_channel(b, a, 2));
}

/* exact: the face coordinates' change, the major axis's share of dx, dy
 * its own at each pixel (dx.g / ma^2, g the direction masked to its largest
 * component).  Otherwise, unless cubelodexact, the direction's change over
 * |ma|: about 24 instructions less, a level low at some pixels where the
 * face coordinates bend (docs/GL3.md) */
static nir_def *
cube_lod(nir_builder *b, nir_tex_instr *tex, nir_def *coord, nir_def *dx,
         nir_def *dy, bool exact)
{
   nir_def *ma = cube_ma(b, coord);

   if (!exact && !(sgx_drv_debug & SGX_DEBUG_CUBE_LOD_EXACT)) {
      nir_def *rho = nir_fmax(b, nir_fdot(b, dx, dx), nir_fdot(b, dy, dy));
      nir_def *k = nir_fmul(b, tex_size_f(b, tex, 0),
                            nir_frcp(b, nir_fmul_imm(b, ma, 2.0)));

      return nir_fmul_imm(b, nir_flog2(b, nir_fmul(b, rho, nir_fmul(b, k, k))),
                          0.5);
   }
   nir_def *m =
      nir_b2f32(b, nir_fge(b, nir_fabs(b, coord), nir_replicate(b, ma, 3)));
   nir_def *g = nir_fmul(b, coord, m);
   nir_def *rma2 = nir_frcp(b, nir_fmul(b, ma, ma));

   return cube_lod_t(b, tex, coord, dx, dy,
                     nir_fmul(b, nir_fdot(b, dx, g), rma2),
                     nir_fmul(b, nir_fdot(b, dy, g), rma2), rma2);
}

/* a 2D or 3D sample's LOD from the coordinate's derivatives dx, dy
 * (32-bit): log2 of the longer one scaled by the base level's size */
static nir_def *
grad_lod(nir_builder *b, nir_tex_instr *tex, nir_def *dx, nir_def *dy)
{
   nir_def *size[3];

   for (unsigned c = 0; c < dx->num_components; c++)
      size[c] = tex_size_f(b, tex, c);
   nir_def *s = nir_vec(b, size, dx->num_components);
   nir_def *sx = nir_fmul(b, dx, s), *sy = nir_fmul(b, dy, s);

   return nir_fmul_imm(
      b, nir_flog2(b, nir_fmax(b, nir_fdot(b, sx, sx), nir_fdot(b, sy, sy))),
      0.5);
}

static bool
lower_dep_lod(nir_builder *b, nir_tex_instr *tex, void *data)
{
   const struct dep_lod_data *d = data;
   uint32_t u = tex_units(tex);

   if (!lod_sample(tex) || !(d->units & u) || tex->instr.block->divergent ||
       (!d->no_pds && pds_sample(tex) && !shadow_tex(tex) &&
        !(d->planar & u) && !pds_cube(tex)))
      return false;
   b->cursor = nir_before_instr(&tex->instr);
   int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   bool cube = tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE;
   bool vol = tex->sampler_dim == GLSL_SAMPLER_DIM_3D;
   nir_def *coord =
      nir_trim_vector(b, tex->src[ci].src.ssa, cube || vol ? 3 : 2);

   /* (a cube's or volume's maths in 32 bits: a mediump direction's would
    * mix 16-bit constants into 32-bit instructions) */
   if ((cube || vol) && coord->bit_size != 32) {
      coord = nir_f2f32(b, coord);
      nir_src_rewrite(&tex->src[ci].src, coord);
   }
   /* A projected sample (texture2DProj with a bias): the LOD is the divided
    * coordinate's, so the GLSL divide happens here, as lower_lod_ctl's, and
    * the sample takes the coordinate as one.  The hardware's own projection
    * is the PDS's (find_projected), which has no bias; left to the sample's
    * dependent path the divide stayed in the program and the LOD came out of
    * the quad's coordinate registers instead (dEQP texture2dproj_vec4_bias:
    * the whole frame at the last level). */
   int pi = nir_tex_instr_src_index(tex, nir_tex_src_projector);
   if (pi >= 0) {
      nir_def *q = nir_frcp(b, nir_f2f32(b, tex->src[pi].src.ssa));
      unsigned nc = coord->num_components;
      nir_def *comp[3];

      for (unsigned i = 0; i < nc; i++)
         comp[i] = nir_fmul(b, nir_f2f32(b, nir_channel(b, coord, i)), q);
      coord = nir_vec(b, comp, nc);
      nir_src_rewrite(&tex->src[ci].src, coord);
      /* (shadow2DProj: the comparison value is divided too) */
      int si = nir_tex_instr_src_index(tex, nir_tex_src_comparator);
      if (si >= 0)
         nir_src_rewrite(&tex->src[si].src,
                         nir_fmul(b, nir_f2f32(b, tex->src[si].src.ssa), q));
      nir_tex_instr_remove_src(tex, pi);
   }
   nir_def *dx = nir_ddx_coarse(b, coord), *dy = nir_ddy_coarse(b, coord);
   int bi = nir_tex_instr_src_index(tex, nir_tex_src_bias);

   if (bi >= 0) {
      nir_def *s = nir_fexp2(b, nir_f2f32(b, tex->src[bi].src.ssa));

      dx = nir_fmul(b, dx, s);
      dy = nir_fmul(b, dy, s);
      nir_tex_instr_remove_src(tex, bi);
   }
   if (cube || vol) {
      tex->op = nir_texop_txl;
      nir_tex_instr_add_src(
         tex, nir_tex_src_lod,
         cube ? cube_lod(b, tex, coord, dx, dy, bi >= 0)
              : grad_lod(b, tex, dx, dy));
      return true;
   }
   tex->op = nir_texop_txd;
   nir_tex_instr_add_src(tex, nir_tex_src_ddx, dx);
   nir_tex_instr_add_src(tex, nir_tex_src_ddy, dy);
   return true;
}

/* A unit whose sampler asks for a LOD bias, MIN_LOD or MAX_LOD the texture
 * words can't give (STATE.md: T0 b21-26 biases down only, and nothing
 * clamps): a mipmapped view (lower_lod_ctl).  Also a 1D, 1D array, cube
 * or volume view whose MAX_LEVEL is short of the chain the TPU takes from
 * the size (2D textures get a tail instead, sgx_resource_tail, but not a
 * depth chain; a 2D array's level is the program's, npot_levels), and a
 * cube view from a later BASE_LEVEL (its words start at level 0:
 * sgx_tex_words) */
bool
lod_ctl_unit(const struct pipe_sampler_view *v,
             const struct pipe_sampler_state *s)
{
   if (!v || !s || s->min_mip_filter == PIPE_TEX_MIPFILTER_NONE ||
       v->target == PIPE_BUFFER)
      return false;
   const struct pipe_resource *t = v->texture;
   bool cube = t->target == PIPE_TEXTURE_CUBE;
   if (cube && v->u.tex.first_level)
      return true;
   /* a depth chain has no tail (fill_tail): past MAX_LEVEL the TPU reads
    * the levels it holds there, or zeroes */
   if (sgx_tex_depth(t->format) && sgx_tex_word_chain(t) &&
       v->u.tex.last_level < util_logbase2(MAX2(t->width0, t->height0)))
      return true;
   if (v->u.tex.last_level <= v->u.tex.first_level)
      return false;
   if (t->target != PIPE_TEXTURE_2D && t->target != PIPE_TEXTURE_2D_ARRAY &&
       v->u.tex.last_level <
          util_logbase2(MAX3(t->width0, t->height0, t->depth0)))
      return true;
   return s->lod_bias != 0.0f || s->min_lod > 0.0f ||
          s->max_lod < (float)(v->u.tex.last_level - v->u.tex.first_level);
}

/* The texture state of level l (an integer, from the view's base) of an
 * npot unit (sgx_tex_level_select): the base level's T0, T1 and T3 with
 * the level's size in T1 (a strided R32 one's pitch in T0, a volume's depth
 * in T3), and the level's address from the unit's table (SGX_K_NPOT) */
static nir_def *
npot_state(nir_builder *b, unsigned u, nir_def *l, bool strided, bool volume,
           nir_def *layer_off)
{
   unsigned base = SGX_K_NPOT + SGX_K_NPOT_N * u;
   nir_def *k = nir_load_uniform(b, 3, 32, nir_imm_int(b, 0), .base = base,
                                 .range = 3, .dest_type = nir_type_int32);
   nir_def *sz =
      nir_load_uniform(b, 3, 32, nir_imm_int(b, 0), .base = SGX_K_SIZE + 3 * u,
                       .range = 3, .dest_type = nir_type_int32);
   nir_def *one = nir_imm_int(b, 1);
   nir_def *w = nir_imax(b, nir_ushr(b, nir_channel(b, sz, 0), l), one);
   nir_def *h = nir_imax(b, nir_ushr(b, nir_channel(b, sz, 1), l), one);
   nir_def *t0 = nir_channel(b, k, 0), *t3 = nir_channel(b, k, 2);
   nir_def *t1 = nir_ior(
      b, nir_iand_imm(b, nir_channel(b, k, 1), 0xff000000u),
      nir_ior(b, nir_ishl_imm(b, nir_iadd_imm(b, w, -1), 12),
              nir_iadd_imm(b, h, -1)));

   if (strided) {
      /* rows of a multiple of 32 words (depth_pitch): the pitch - 1 in
       * b9-11 and b17-26 */
      nir_def *p = nir_iadd_imm(b, nir_iand_imm(b, nir_iadd_imm(b, w, 31), ~31u), -1);

      t0 = nir_ior(b, nir_iand_imm(b, t0, ~(7u << 9 | 0x3ffu << 17)),
                   nir_ior(b, nir_ishl_imm(b, nir_iand_imm(b, p, 7), 9),
                           nir_ishl_imm(b, nir_ushr_imm(b, p, 3), 17)));
   }
   if (volume) {
      nir_def *d = nir_imax(b, nir_ushr(b, nir_channel(b, sz, 2), l), one);

      t3 = nir_ior(b, nir_iand_imm(b, t3, ~SGX_TEX_T3_DEPTH),
                   nir_iadd_imm(b, d, -1));
   }
   nir_def *t2 = NULL;
   for (unsigned i = 0; i < SGX_K_NPOT_LEVELS; i++) {
      nir_def *a = nir_load_uniform(b, 1, 32, nir_imm_int(b, 0),
                                    .base = base + 4 + i, .range = 1,
                                    .dest_type = nir_type_int32);

      t2 = t2 ? nir_bcsel(b, nir_ieq_imm(b, l, i), a, t2) : a;
   }
   /* a 2D array's level table addresses its layer 0: each layer is one more
    * layer stride on (lower_tex_array's SGX_K_TEXSTATE + 8) */
   if (layer_off)
      t2 = nir_iadd(b, t2, layer_off);
   return nir_vec4(b, t0, t1, t2, t3);
}

/* the levels a sample at LOD lod (clamped to the view's) reads: GL's
 * nearest level, or the two LINEAR_MIPMAP_* blends and the weight of the
 * second; as integers from the base */
static void
npot_pick(nir_builder *b, nir_def *lod, nir_def *top, bool lin, nir_def **l0,
          nir_def **l1, nir_def **f)
{
   if (!lin) {
      /* the base level up to 0.5, then ceil(lod + 0.5) - 1 */
      nir_def *n = nir_f2i32(b, nir_fadd_imm(b, nir_fceil(b, nir_fadd_imm(b, lod, 0.5f)), -1.0f));

      *l0 = nir_imin(b, nir_bcsel(b, nir_fle_imm(b, lod, 0.5f), nir_imm_int(b, 0), n), top);
      *l1 = NULL;
      *f = NULL;
      return;
   }
   nir_def *fl = nir_ffloor(b, nir_fmax(b, lod, nir_imm_float(b, 0.0f)));

   *l0 = nir_imin(b, nir_f2i32(b, fl), top);
   *l1 = nir_imin(b, nir_iadd_imm(b, *l0, 1), top);
   *f = nir_fsub(b, nir_fmax(b, lod, nir_imm_float(b, 0.0f)), fl);
}

static nir_def *offset_coord(nir_builder *b, nir_tex_instr *tex,
                             nir_def *coord, nir_def *off, nir_def *l);

/* a copy of txl sample tex reading state st, level l's, put before tex; its
 * texel offset in texels of level l (lower_offset_level) */
static nir_def *
npot_sample(nir_builder *b, nir_tex_instr *tex, nir_def *st, nir_def *l)
{
   nir_tex_instr *t = nir_instr_as_tex(nir_instr_clone(b->shader, &tex->instr));
   int oi = nir_tex_instr_src_index(t, nir_tex_src_offset);

   /* (in the shader before its sources change: their uses go with it) */
   nir_builder_instr_insert(b, &t->instr);
   if (oi >= 0) {
      int ci = nir_tex_instr_src_index(t, nir_tex_src_coord);
      nir_def *off = t->src[oi].src.ssa;

      b->cursor = nir_before_instr(&t->instr);
      nir_src_rewrite(&t->src[ci].src,
                      offset_coord(b, t, t->src[ci].src.ssa, off, l));
      nir_tex_instr_remove_src(t, oi);
      b->cursor = nir_after_instr(&t->instr);
   }
   nir_tex_instr_add_src(t, nir_tex_src_texture_handle, st);
   return &t->def;
}

/* the texel of levels l0 (and l1, weight f) at the sample's LOD */
static nir_def *
npot_texel(nir_builder *b, nir_tex_instr *tex, nir_def *l0, nir_def *l1,
           nir_def *f, bool strided, bool volume, nir_def *layer_off)
{
   unsigned u = tex->texture_index;
   nir_def *a = npot_sample(b, tex, npot_state(b, u, l0, strided, volume, layer_off), l0);

   if (!l1)
      return a;
   nir_def *c = npot_sample(b, tex, npot_state(b, u, l1, strided, volume, layer_off), l1);

   return nir_flrp(b, a, c,
                   nir_f2fN(b, nir_replicate(b, f, a->num_components),
                            a->bit_size));
}

/* A 2D array's sample must keep the layer of its own pixel: as in
 * lower_tex_array, the state is read once a quad, so when the layer may change
 * inside it each of the four is sampled and the pixel keeps its own. */
static nir_def *
npot_layered(nir_builder *b, nir_tex_instr *tex, nir_def *l0, nir_def *l1,
             nir_def *f, bool strided, bool volume, nir_def *layer,
             nir_def *ids[4], nir_def *offs[4], nir_def *off)
{
   /* ids is a pointer to a four-entry array even when every entry is the
    * NULL of a non-array or same-layer-in-quad unit: test the layer itself,
    * or nir_ieq gets a NULL source and the compiler segfaults. */
   if (!layer || !ids[0])
      return npot_texel(b, tex, l0, l1, f, strided, volume, off);
   nir_def *res = NULL;

   for (int i = 3; i >= 0; i--) {
      nir_def *v = npot_texel(b, tex, l0, l1, f, strided, volume, offs[i]);

      res = res ? nir_bcsel(b, nir_ieq(b, layer, ids[i]), v, res) : v;
   }
   return res;
}

/*
 * A mipmapped view the TPU can't mipmap through (sgx_tex_level_select: an
 * NPOT texture, whose linear chain locks the 3D; an NPOT volume; an NPOT
 * R32 texture's strided rows; a 2D array, whose layers are separate 2D
 * textures): the program picks the level from the LOD lower_lod_ctl made,
 * and samples it as a texture of its own, its state built here (smp's state
 * operand in temporaries, as lower_tex_array's) at the same explicit LOD, so
 * the TPU still chooses the minification or the magnification filter.  With a
 * linear mip filter, the two levels the LOD falls between are blended in the
 * shader.  An array's level addresses come from the level table on layer 0:
 * the layer's stride is added to each (as lower_tex_array does at level 0).
 *
 * The TPU reads a sample's state once a quad: a LOD from coarse
 * derivatives is the same in all four pixels, but a shader's own LOD
 * (textureLod, textureGrad, a varying bias) may not be, so then the levels
 * of the quad's four pixels are made known to all of them (quad_values)
 * and each pixel keeps the samples of its own.  The same holds of an
 * array's layer.
 */
static void
npot_levels(nir_builder *b, nir_tex_instr *tex, nir_def *lod, bool quad_same,
            const struct sgx_pipe_shader *so)
{
   unsigned u = tex->texture_index;
   /* (a volume of F32 words keeps layout 1: no pitch) */
   bool volume = tex->sampler_dim == GLSL_SAMPLER_DIM_3D;
   /* (a texelFetch reads the one level) */
   bool lin = (so->npot_lin >> u & 1) && !(tex->backend_flags & SGX_TEX_FETCH),
        strided = (so->depth >> u & 1) && !volume;
   bool float_texel = nir_alu_type_get_base_type(tex->dest_type) == nir_type_float;
   nir_def *top = nir_load_uniform(b, 1, 32, nir_imm_int(b, 0),
                                   .base = SGX_K_NPOT + SGX_K_NPOT_N * u + 3,
                                   .range = 1, .dest_type = nir_type_int32);
   nir_def *l0, *l1, *f;
   /* a 2D array: resolved here before its sample becomes a 2D one, since
    * lower_tex_array runs after this pass and skips a handle it can't make */
   bool array = tex->is_array && tex->sampler_dim == GLSL_SAMPLER_DIM_2D;
   nir_def *layer = NULL, *off = NULL, *ids[4] = {NULL}, *offs[4] = {NULL};
   bool layer_quad = false;

   if (array) {
      int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
      nir_def *sl = nir_load_uniform(b, 2, 32, nir_imm_int(b, 0),
                                     .base = SGX_K_TEXSTATE + SGX_K_TEXSTATE_N * u + 8,
                                     .range = 2, .dest_type = nir_type_int32);
      nir_def *z = nir_channel(b, tex->src[ci].src.ssa, 2),
              *stride = nir_channel(b, sl, 0);

      layer_quad = b->shader->info.stage == MESA_SHADER_FRAGMENT &&
                   scalar_divergent(nir_get_scalar(tex->src[ci].src.ssa, 2),
                                    8) &&
                   !tex->instr.block->divergent;
      layer = array_layer(b, z, sl);
      if (!layer_quad) {
         off = nir_imul(b, layer, stride);
      } else {
         nir_def *zq[4];

         quad_values(b, z, zq);
         for (unsigned i = 0; i < 4; i++) {
            ids[i] = array_layer(b, zq[i], sl);
            offs[i] = nir_imul(b, ids[i], stride);
         }
      }
      nir_src_rewrite(&tex->src[ci].src, nir_trim_vector(b, tex->src[ci].src.ssa, 2));
      tex->coord_components = 2;
      tex->is_array = false;
   }

   /* (an integer texture has no linear mip filter: it isn't complete) */
   lin &= float_texel;
   npot_pick(b, lod, top, lin, &l0, &l1, &f);
   if (quad_same || b->shader->info.stage != MESA_SHADER_FRAGMENT ||
       tex->instr.block->divergent) {
      nir_def_replace(&tex->def,
                      npot_layered(b, tex, l0, l1, f, strided, volume,
                                   layer, ids, offs, off));
      return;
   }
   nir_def *lq[4], *res = NULL;

   quad_values(b, lod, lq);
   for (unsigned q = 0; q < 4; q++) {
      nir_def *m0, *m1, *g;

      npot_pick(b, lq[q], top, lin, &m0, &m1, &g);
      nir_def *a = npot_layered(b, tex, m0, NULL, NULL, strided, volume,
                                layer, ids, offs, off);
      nir_def *c =
         m1 ? npot_layered(b, tex, m1, NULL, NULL, strided, volume,
                           layer, ids, offs, off) : NULL;
      nir_def *mine = nir_ieq(b, m0, l0);

      if (c) {
         /* (l1 is l0 + 1 or the top: a quad's levels a's or c's) */
         nir_def *v = nir_flrp(
            b, a, c, nir_f2fN(b, nir_replicate(b, f, a->num_components), a->bit_size));

         mine = nir_iand(b, mine, nir_ieq(b, m1, l1));
         a = v;
      }
      res = res ? nir_bcsel(b, mine, a, res) : a;
   }
   nir_def_replace(&tex->def, res);
}

/* an F32's exponent field */
#define OFS_F32_EXP_BIAS  127
#define OFS_F32_EXP_SHIFT 23

/* tex's coordinate with its texel offset at level l (an integer): offset /
 * max(floor(size >> l), 1) added to each axis but an array's layer.  2^-l is made
 * from its bits: an fexp2 a little short of it made the size one texel less */
static nir_def *
offset_coord(nir_builder *b, nir_tex_instr *tex, nir_def *coord, nir_def *off,
             nir_def *l)
{
   unsigned n = tex->coord_components - tex->is_array;
   nir_def *k = nir_ishl_imm(b, nir_isub_imm(b, OFS_F32_EXP_BIAS, l), OFS_F32_EXP_SHIFT);
   nir_def *comp[4];

   for (unsigned c = 0; c < tex->coord_components; c++) {
      comp[c] = nir_channel(b, coord, c);
      if (c >= n)
         continue;
      nir_def *w = nir_fmax(
         b, nir_ffloor(b, nir_fmul(b, tex_size_f(b, tex, c), k)),
         nir_imm_float(b, 1.0f));
      nir_def *d = nir_fdiv(b, nir_i2f32(b, nir_channel(b, off, c)), w);

      comp[c] = nir_fadd(b, comp[c], nir_f2fN(b, d, coord->bit_size));
   }
   return nir_vec(b, comp, tex->coord_components);
}

/*
 * A texel offset is in texels of the level the sample reads (GL 4.6 section
 * 8.14.2), where nir_lower_tex's lower_offset divides it by the base level's
 * size.  On a mipmapped unit (tex_key.ofs) the sample has lower_lod_ctl's
 * LOD lod by now: the level is picked from it as npot_levels does, and the
 * offset divided by that level's size.  A NEAREST mip filter reads the one
 * level the LOD picks; a LINEAR one (lin) reads two, each sampled at its
 * own LOD with its own offset and blended here.
 */
static void
lower_offset_level(nir_builder *b, nir_tex_instr *tex, nir_def *lod, bool lin)
{
   int oi = nir_tex_instr_src_index(tex, nir_tex_src_offset);
   int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);

   if (oi < 0 || ci < 0)
      return;
   nir_def *off = tex->src[oi].src.ssa, *coord = tex->src[ci].src.ssa;
   /* the top level: MAX_LOD's, which is no further than the view's last
    * level (fill_consts), rounded up */
   nir_def *top = nir_f2i32(
      b, nir_fceil(b, nir_load_uniform(
                         b, 1, 32, nir_imm_int(b, 0),
                         .base = SGX_K_LOD + 3 * tex->texture_index + 2,
                         .range = 1, .dest_type = nir_type_float32)));
   nir_def *l0, *l1, *f;

   lin &= nir_alu_type_get_base_type(tex->dest_type) == nir_type_float;
   npot_pick(b, lod, top, lin, &l0, &l1, &f);
   nir_tex_instr_remove_src(tex, oi);
   ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   if (!l1) {
      /* (the TPU picks the same level from the LOD) */
      nir_src_rewrite(&tex->src[ci].src, offset_coord(b, tex, coord, off, l0));
      return;
   }
   int li = nir_tex_instr_src_index(tex, nir_tex_src_lod);
   tex->backend_flags |= SGX_TEX_WHOLE_LOD;
   nir_tex_instr *t =
      nir_instr_as_tex(nir_instr_clone(b->shader, &tex->instr));

   nir_builder_instr_insert(b, &t->instr);
   nir_src_rewrite(&t->src[ci].src, offset_coord(b, tex, coord, off, l1));
   nir_src_rewrite(&t->src[li].src, nir_i2f32(b, l1));
   nir_src_rewrite(&tex->src[ci].src, offset_coord(b, tex, coord, off, l0));
   nir_src_rewrite(&tex->src[li].src, nir_i2f32(b, l0));
   b->cursor = nir_after_instr(&tex->instr);
   nir_def *v = nir_flrp(
      b, &tex->def, &t->def,
      nir_f2fN(b, nir_replicate(b, f, tex->def.num_components),
               tex->def.bit_size));
   nir_def_rewrite_uses_after(&tex->def, v);
}

/* A sample on a lod_ctl_unit takes an explicit LOD (smp's LOD mode 2): the
 * shader's (textureLod), else log2 of the longer of the coordinate's coarse
 * derivatives scaled by the base level's size (as lower_dep_lod), plus the
 * shader's bias; then the sampler's bias, clamped to [MIN_LOD, MAX_LOD]
 * from SGX_K_LOD + 3u (fill_consts; MAX_LOD no further than the view's last
 * level, all three a cube view's BASE_LEVEL on).  A vertex sample's implicit
 * LOD is 0. */
/* lower_lod_ctl's units (compile_shader's mask, without the float planes'
 * units), those with a texel offset (lower_offset_level) and the shader (npot_levels) */
struct lod_ctl_data {
   uint32_t lod_ctl, ofs, ofs_lin;
   const struct sgx_pipe_shader *so;
   const struct sgx_level_reads *level_reads; /* a USSE2 program's units (sgx_lower_level_reads), or NULL */
};

/* a txd's derivatives a quad's coarse ones (lower_word32_wrap's) */
static bool
coarse_grad(const nir_tex_instr *tex)
{
   int xi = nir_tex_instr_src_index(tex, nir_tex_src_ddx),
       yi = nir_tex_instr_src_index(tex, nir_tex_src_ddy);
   nir_instr *x = xi < 0 ? NULL : nir_def_instr(tex->src[xi].src.ssa),
             *y = yi < 0 ? NULL : nir_def_instr(tex->src[yi].src.ssa);

   return x && y && x->type == nir_instr_type_intrinsic &&
          y->type == nir_instr_type_intrinsic &&
          nir_instr_as_intrinsic(x)->intrinsic == nir_intrinsic_ddx_coarse &&
          nir_instr_as_intrinsic(y)->intrinsic == nir_intrinsic_ddy_coarse;
}

static bool
lower_lod_ctl(nir_builder *b, nir_tex_instr *tex, void *data)
{
   const struct lod_ctl_data *lcd = data;
   const struct sgx_pipe_shader *so = lcd->so;
   uint32_t units = lcd->lod_ctl;
   bool vertex = b->shader->info.stage == MESA_SHADER_VERTEX;
   int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);

   if ((tex->op != nir_texop_tex && tex->op != nir_texop_txb &&
        tex->op != nir_texop_txl && tex->op != nir_texop_txd) ||
       ci < 0 || tex->texture_index >= SGX_K_LOD_UNITS ||
       !(units >> tex->texture_index & 1) ||
       nir_tex_instr_src_index(tex, nir_tex_src_texture_deref) >= 0 ||
       nir_tex_instr_src_index(tex, nir_tex_src_texture_offset) >= 0 ||
       nir_tex_instr_src_index(tex, nir_tex_src_texture_handle) >= 0 ||
       tex->sampler_dim == GLSL_SAMPLER_DIM_BUF ||
       tex->sampler_dim == GLSL_SAMPLER_DIM_MS ||
       tex->sampler_dim == GLSL_SAMPLER_DIM_RECT)
      return false;
   /* (implicit derivatives are undefined in divergent flow) */
   bool implicit = tex->op == nir_texop_tex || tex->op == nir_texop_txb;
   if (implicit && !vertex && tex->instr.block->divergent)
      return false;
   b->cursor = nir_before_instr(&tex->instr);

   /* (an explicit LOD makes the sample dependent, and a dependent one has
    * no projection: the divide here) */
   int pi = nir_tex_instr_src_index(tex, nir_tex_src_projector);
   if (pi >= 0) {
      nir_def *q = nir_frcp(b, tex->src[pi].src.ssa);
      unsigned n = tex->coord_components - tex->is_array;
      nir_def *c = tex->src[ci].src.ssa, *comp[4];

      for (unsigned i = 0; i < tex->coord_components; i++)
         comp[i] =
            i < n ? nir_fmul(b, nir_channel(b, c, i), q) : nir_channel(b, c, i);
      nir_src_rewrite(&tex->src[ci].src, nir_vec(b, comp, c->num_components));
      int si = nir_tex_instr_src_index(tex, nir_tex_src_comparator);
      if (si >= 0)
         nir_src_rewrite(&tex->src[si].src,
                         nir_fmul(b, tex->src[si].src.ssa, q));
      nir_tex_instr_remove_src(tex, pi);
      ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   }

   bool cube = tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE;
   unsigned n = cube ? 3 : tex->coord_components - tex->is_array;
   nir_def *lod;
   int li = nir_tex_instr_src_index(tex, nir_tex_src_lod);

   if (tex->op == nir_texop_txl) {
      lod = nir_f2fN(b, tex->src[li].src.ssa, 32);
   } else if (vertex && implicit) {
      lod = nir_imm_float(b, 0.0f);
   } else {
      nir_def *coord =
         nir_f2fN(b, nir_trim_vector(b, tex->src[ci].src.ssa, MIN2(n, 3)), 32);
      nir_def *dx, *dy;

      if (tex->op == nir_texop_txd) {
         int xi = nir_tex_instr_src_index(tex, nir_tex_src_ddx),
             yi = nir_tex_instr_src_index(tex, nir_tex_src_ddy);

         dx = nir_f2fN(b, tex->src[xi].src.ssa, 32);
         dy = nir_f2fN(b, tex->src[yi].src.ssa, 32);
      } else {
         dx = nir_ddx_coarse(b, coord);
         dy = nir_ddy_coarse(b, coord);
      }
      int bi = nir_tex_instr_src_index(tex, nir_tex_src_bias);
      lod = cube ? cube_lod(b, tex, coord, dx, dy,
                            tex->op == nir_texop_txd || bi >= 0)
                 : grad_lod(b, tex, dx, dy);
      if (bi >= 0)
         lod = nir_fadd(b, lod, nir_f2fN(b, tex->src[bi].src.ssa, 32));
   }
   /* the LOD the same in a quad's four pixels: coarse derivatives and a
    * bias that is (npot_levels) */
   int bi = nir_tex_instr_src_index(tex, nir_tex_src_bias);
   bool quad_same = (implicit && (bi < 0 || !tex->src[bi].src.ssa->divergent)) ||
                    (tex->op == nir_texop_txd && coarse_grad(tex)) ||
                    (tex->op == nir_texop_txl && !tex->src[li].src.ssa->divergent);
   nir_def *k[3];
   for (unsigned i = 0; i < 3; i++)
      k[i] = nir_load_uniform(b, 1, 32, nir_imm_int(b, 0),
                              .base = SGX_K_LOD + 3 * tex->texture_index + i,
                              .range = 1, .dest_type = nir_type_float32);
   lod = nir_fmax(b, nir_fadd(b, lod, k[0]), k[1]);
   /* (an NPOT cube's MAX_LOD is lower_seamless_cube's, after it picks the
    * filter: GL picks it before the clamp to the view's levels) */
   if (!(so->npot_cube >> tex->texture_index & 1))
      lod = nir_fmin(b, lod, k[2]);
   /* an NPOT cube's level is in the state the TPU reads once a quad
    * (sgx_lower_npot_cube): the quad's first pixel's LOD for all four, as a
    * coarse LOD (a cube's varies with |ma| inside a quad) */
   if ((so->npot_cube >> tex->texture_index & 1) && !vertex &&
       !tex->instr.block->divergent) {
      nir_def *lq[4];

      quad_values(b, lod, lq);
      lod = lq[0];
   }

   nir_tex_src_type drop[] = {nir_tex_src_bias, nir_tex_src_ddx,
                              nir_tex_src_ddy, nir_tex_src_lod,
                              nir_tex_src_min_lod};
   for (unsigned i = 0; i < ARRAY_SIZE(drop); i++) {
      int j = nir_tex_instr_src_index(tex, drop[i]);
      if (j >= 0)
         nir_tex_instr_remove_src(tex, j);
   }
   tex->op = nir_texop_txl;
   nir_tex_instr_add_src(tex, nir_tex_src_lod, lod);
   /* (the state is taken once a quad, so a LOD that changes inside one is left to the sampler: the
    * wrapped edge is then as the sampler reads it) */
   if (lcd->level_reads && lcd->level_reads[tex->texture_index].levels && (vertex || quad_same))
      tex->backend_flags |= SGX_TEX_LEVEL_READ;
   if (so->npot >> tex->texture_index & 1)
      npot_levels(b, tex, lod, quad_same, so);
   else if (lcd->ofs >> tex->texture_index & 1)
      lower_offset_level(b, tex, lod, lcd->ofs_lin >> tex->texture_index & 1);
   return true;
}

/* A USSE2 program has no driver constants. Those of its textures are the draw's, as immediates: the
 * first level's size (SGX_K_TEXSIZE: a rectangle texture's coordinates are divided by it, and a
 * gradient's level of detail follows from it), from the T1 word that is in the program's key, and the
 * sampler's bias and clamps (SGX_K_LOD) of the units read a level at a time. (A program tried at its
 * creation has no textures yet: a size of 1) */
static bool
fold_tex_consts(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   const struct sgx_usse2_spec *spec = data;
   nir_def *v[NIR_MAX_VEC_COMPONENTS];

   if (in->intrinsic != nir_intrinsic_load_uniform || !nir_src_is_const(in->src[0]) ||
       in->def.bit_size != 32)
      return false;
   const unsigned k = nir_intrinsic_base(in) + nir_src_as_uint(in->src[0]);
   const bool size = k >= SGX_K_TEXSIZE && k < SGX_K_TEXSIZE + 2 * SGX_K_TEXSIZE_UNITS;
   const bool lod = k >= SGX_K_LOD && k < SGX_K_LOD + SGX_SPEC_LOD_WORDS * SGX_K_LOD_UNITS;
   const unsigned first = size ? (k - SGX_K_TEXSIZE) / 2 : (k - SGX_K_LOD) / SGX_SPEC_LOD_WORDS;

   if ((!size && !lod) || (lod && !spec->level_reads[first].levels) ||
       (size && spec->specialized && !(spec->tex_mask >> first & 1)))
      return false;
   b->cursor = nir_before_instr(&in->instr);
   for (unsigned c = 0; c < in->def.num_components; c++) {
      const unsigned i = k + c - (size ? SGX_K_TEXSIZE : SGX_K_LOD);

      if (size) {
         const uint32_t t1 = spec->tex[i / 2][SGX544_TEX_SIZE_WORD];

         v[c] = nir_imm_float(b, (i % 2 ? FIELD_GET(SGX544_T1_HEIGHT_MASK, t1)
                                        : FIELD_GET(SGX544_T1_WIDTH_MASK, t1)) + 1.0f);
      } else {
         v[c] = nir_imm_float(b, spec->lod[i / SGX_SPEC_LOD_WORDS][i % SGX_SPEC_LOD_WORDS]);
      }
   }
   nir_def_replace(&in->def, nir_vec(b, v, in->def.num_components));
   return true;
}

/* A texelFetch of a unit whose levels the program picks (npot_levels: an
 * NPOT volume, a 2D array, a linear 2D texture): the TPU's chain isn't the
 * layout, so the level is picked here too.  A txl at the texel's center
 * (sgx_txf_to_txl) at its level, nearest; no bias or clamp, which
 * texelFetch doesn't take.  Divergence is taken again after the
 * conversion, for npot_levels' per-quad paths */
static bool
lower_fetch_levels(nir_shader *nir, const struct sgx_pipe_shader *so)
{
   struct util_dynarray fetches;
   bool progress = false;

   util_dynarray_init(&fetches, NULL);
   nir_foreach_function_impl (impl, nir) {
      nir_builder b = nir_builder_create(impl);

      nir_foreach_block (block, impl) {
         nir_foreach_instr_safe (instr, block) {
            if (instr->type != nir_instr_type_tex)
               continue;
            nir_tex_instr *tex = nir_instr_as_tex(instr);
            unsigned u = tex->texture_index;

            if (tex->op != nir_texop_txf || u >= SGX_K_NPOT_UNITS ||
                !(so->npot >> u & 1) ||
                nir_tex_instr_src_index(tex, nir_tex_src_texture_deref) >= 0 ||
                nir_tex_instr_src_index(tex, nir_tex_src_texture_offset) >= 0 ||
                nir_tex_instr_src_index(tex, nir_tex_src_texture_handle) >= 0)
               continue;
            b.cursor = nir_before_instr(instr);
            /* (texelFetchOffset: the offset is in texels of the level read) */
            int oi = nir_tex_instr_src_index(tex, nir_tex_src_offset);
            if (oi >= 0) {
               int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
               nir_def *c = tex->src[ci].src.ssa;

               nir_src_rewrite(&tex->src[ci].src,
                               nir_iadd(&b, c,
                                        nir_pad_vector_imm_int(
                                           &b, tex->src[oi].src.ssa, 0,
                                           c->num_components)));
               nir_tex_instr_remove_src(tex, oi);
            }
            if (sgx_txf_to_txl(&b, tex))
               util_dynarray_append(&fetches, tex);
         }
      }
   }
   if (util_dynarray_num_elements(&fetches, nir_tex_instr *)) {
      nir_divergence_analysis(nir);
      util_dynarray_foreach (&fetches, nir_tex_instr *, t) {
         nir_tex_instr *tex = *t;
         nir_def *lod =
            tex->src[nir_tex_instr_src_index(tex, nir_tex_src_lod)].src.ssa;
         nir_builder b = nir_builder_at(nir_before_instr(&tex->instr));

         npot_levels(&b, tex, lod, !lod->divergent, so);
      }
      progress = true;
   }
   util_dynarray_fini(&fetches);
   nir_foreach_function_impl (impl, nir)
      nir_progress(progress, impl, nir_metadata_control_flow);
   return progress;
}

/* a seamless unit's filters (tex_key.seam_filt): mag and min LINEAR, and
 * the mip filter */
#define SGX_SEAM_MAG_LINEAR 1
#define SGX_SEAM_MIN_LINEAR 2
#define SGX_SEAM_MIP_SHIFT  2 /* 0 none, 1 nearest, 2 linear */
#define SGX_SEAM_MIP_VAL_LINEAR 2u

/* SGX_SHADOW_CUBE_PCF=1: a compared depth cube filtered as four compared taps (lower_seamless_cube's
 * shadow run), GL's PCF; off by default (see compile_shader_out_mode) */
DEBUG_GET_ONCE_BOOL_OPTION(sgx_shadow_cube_pcf, "SGX_SHADOW_CUBE_PCF", false)

static bool
sgx_shadow_cube_pcf(void)
{
   return debug_get_option_sgx_shadow_cube_pcf();
}

struct seamless_data {
   uint32_t units;
   const uint8_t *filt;
   uint32_t npot_cube;
   uint32_t base;    /* views from a later BASE_LEVEL (tex_key.seam_base) */
   uint32_t lod_ctl; /* lower_lod_ctl's units: their LOD has the base added */
   bool exp2_short;  /* exp2 of some negative integers is short (USSE2) */
   /* only the shadow samples, as four compared taps (an SGX544 program's, before its depth is
    * unpacked: lower_z24_samples) */
   bool shadow;
};

/* 2^-l is raised by this before a level's size is floored (level_size) */
#define LEVEL_EXP2_ROOM (1.0f + 0x1p-20f)

/* level l's size, max(floor(size0 * 2^-l), 1), for an integer level l as a
 * float.  A program's exp2 of some negative integers can be a hair short of
 * the power of two (on the SGX544 2^-3, 2^-5, 2^-6 and 2^-7, not 2^-1, 2^-2
 * or 2^-4: job-es3e), which makes the size one texel less; LEVEL_EXP2_ROOM
 * puts it back above, on a USSE2 core only (exp2_short: a USSE1 program keeps
 * the plain product, 3.7% faster in trilinear textureLod).  The fraction of
 * size0 * 2^-l is a multiple of 2^-l, and with size0 at most 4096 texels the
 * room adds at most 2^-8 of that */
static nir_def *
level_size(nir_builder *b, nir_def *size0, nir_def *l, bool exp2_short)
{
   nir_def *k = nir_fexp2(b, nir_fneg(b, l));

   if (exp2_short)
      k = nir_fmul_imm(b, k, LEVEL_EXP2_ROOM);

   return nir_fmax(b, nir_ffloor(b, nir_fmul(b, size0, k)), nir_imm_float(b, 1.0f));
}

/* tex at level lod (an integer as a float), filtered LINEAR across the
 * faces (filter_taps with the corners) or NEAREST (one tap) */
static nir_def *
seam_level(nir_builder *b, nir_tex_instr *tex, int ci, nir_def *dir,
           nir_def *fn, nir_def *fu, nir_def *fv, nir_def *st, nir_def *size0,
           nir_def *lod, nir_def *on, bool linear, nir_def *nearest,
           bool exp2_short)
{
   /* (the taps read the chain from level 0: the base level on) */
   nir_def *tl = on ? nir_fadd(b, lod, on) : lod;

   if (!linear) {
      nir_tex_instr *tap =
         nir_instr_as_tex(nir_instr_clone(b->shader, &tex->instr));

      nir_builder_instr_insert(b, &tap->instr);
      nir_src_rewrite(&tap->src[nir_tex_instr_src_index(tap, nir_tex_src_lod)].src,
                      tl);
      tap->backend_flags |= SGX_TEX_FETCH;
      return &tap->def;
   }
   /* the level's size: the base level's halved lod times, at least 1 */
   nir_def *sz = level_size(b, size0, lod, exp2_short);
   struct taps_at at = {.sz = nir_vec2(b, sz, sz), .coord = dir, .fn = fn,
                        .fu = fu, .fv = fv, .lod = tl, .corners = true,
                        .nearest = nearest};

   return filter_taps(b, tex, ci, st, &at);
}

/*
 * Seamless cube maps (ES 3.0, and ARB_seamless_cube_map: the sampler's
 * seamless_cube_map): a LINEAR sample takes texels across a face's edge,
 * and a corner's missing one is the mean of the three beside it.  The TPU
 * filters within a face (docs/GL3.md H8), so a sample on such a unit
 * (data) is filtered here: the LOD from the direction's derivatives
 * (cube_lod) or the sample's, clamped to the view's levels; each level GL's
 * filters read is four taps turned back into directions (filter_taps), read
 * NEAREST at their level (SGX_TEX_FETCH); LINEAR_MIPMAP_LINEAR mixes two
 * levels.  A mipmapped LINEAR_MIPMAP_LINEAR sample is eight taps.  A view
 * from a later BASE_LEVEL (d->base): the taps read the chain from level 0
 * (the texelFetch words), so its base level, log2 of their T1's width over
 * the base level's, goes on each tap's level, and off lower_lod_ctl's LOD.
 */
static bool
lower_seamless_cube(nir_builder *b, nir_tex_instr *tex, void *data)
{
   const struct seamless_data *d = data;
   unsigned unit = tex->texture_index;
   bool vertex = b->shader->info.stage == MESA_SHADER_VERTEX;
   int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);

   if (tex->sampler_dim != GLSL_SAMPLER_DIM_CUBE || tex->is_array ||
       tex->is_shadow != d->shadow || unit >= SGX_K_TEXSIZE_UNITS || !(d->units >> unit & 1) ||
       ci < 0 || tex->coord_components != 3 ||
       (tex->op != nir_texop_tex && tex->op != nir_texop_txb &&
        tex->op != nir_texop_txl) ||
       nir_tex_instr_src_index(tex, nir_tex_src_texture_deref) >= 0 ||
       nir_tex_instr_src_index(tex, nir_tex_src_texture_offset) >= 0 ||
       nir_tex_instr_src_index(tex, nir_tex_src_texture_handle) >= 0 ||
       nir_tex_instr_src_index(tex, nir_tex_src_projector) >= 0)
      return false;
   /* (implicit derivatives are undefined in divergent flow) */
   bool implicit = tex->op != nir_texop_txl;
   if (implicit && !vertex && tex->instr.block->divergent)
      return false;
   b->cursor = nir_before_instr(&tex->instr);

   nir_def *dir = nir_f2f32(b, tex->src[ci].src.ssa);
   nir_def *lod;
   int li = nir_tex_instr_src_index(tex, nir_tex_src_lod);
   int bi = nir_tex_instr_src_index(tex, nir_tex_src_bias);

   /* Fast path: a pixel whose quad is on one face and whose filter stays
    * inside it, at the level its derivatives pick, reads what the TPU's own
    * sample of the face gives, LOD included (the TPU's is wrong only in a
    * quad across an edge).  So the sample as it was (the PDS's, for a
    * varying) is kept, and the taps below run in a branch for the others.
    * The test, in direction units with e the L1 sum of both derivatives: a
    * minor axis at least 4e + ma / size0 short of the major one; 2e keeps
    * the quad's other pixels on the face, 2e and ma / size0 the filter's
    * half texel at the coarser level a minified sample reads (with a level
    * to spare for the TPU's own LOD) and at level 0.
    * A plain sample only: a bias, MIN_LOD, MAX_LOD or BASE_LEVEL moves the
    * level off the derivatives', and an NPOT cube has no TPU sample.
    * A fragment textureLod has one too, at its own LOD: the filter's half
    * texel at the coarser level it reads, ma * 2^(lod + 1) / size0 with the
    * LOD clamped at 0, inside the face */
   /* (a shadow sample has no fast path: the TPU's sample would be compared after its filter) */
   bool plain = !((d->base | d->lod_ctl | d->npot_cube) >> unit & 1) && !d->shadow;
   bool fast =
      implicit && !vertex && tex->op == nir_texop_tex && bi < 0 && plain;
   bool fast_lod = !implicit && !vertex && plain;
   nir_def *hw = NULL, *dx = NULL, *dy = NULL;
   nir_def *fn, *fu, *fv;
   nir_if *nif = NULL;
   if (fast || fast_lod) {
      nir_tex_instr *t =
         nir_instr_as_tex(nir_instr_clone(b->shader, &tex->instr));

      nir_builder_instr_insert(b, &t->instr);
      hw = &t->def;
      if (fast) {
         dx = nir_ddx_coarse(b, dir);
         dy = nir_ddy_coarse(b, dir);
      }
      nir_def *a = nir_fabs(b, dir);
      nir_def *ax = nir_channel(b, a, 0), *ay = nir_channel(b, a, 1),
              *az = nir_channel(b, a, 2);
      nir_def *mxy = nir_fmax(b, ax, ay);
      nir_def *ma = nir_fmax(b, mxy, az);
      nir_def *mid = nir_fmax(b, nir_fmin(b, ax, ay), nir_fmin(b, mxy, az));
      nir_def *inside;

      if (fast) {
         nir_def *g = nir_fadd(b, nir_fabs(b, dx), nir_fabs(b, dy));
         nir_def *e =
            nir_fadd(b, nir_fadd(b, nir_channel(b, g, 0), nir_channel(b, g, 1)),
                     nir_channel(b, g, 2));
         nir_def *room =
            nir_ffma(b, e, nir_imm_float(b, -4.0f), nir_fsub(b, ma, mid));

         inside = nir_flt(b, ma, nir_fmul(b, room, tex_size_f(b, tex, 0)));
      } else {
         nir_def *l = nir_fmax(b, nir_f2f32(b, tex->src[li].src.ssa),
                               nir_imm_float(b, 0.0f));
         nir_def *reach =
            nir_fmul(b, ma, nir_fexp2(b, nir_fadd_imm(b, l, 1.0f)));

         inside = nir_flt(
            b, reach, nir_fmul(b, nir_fsub(b, ma, mid), tex_size_f(b, tex, 0)));
      }
      nif = nir_push_if(b, nir_inot(b, inside));
   }

   if (!implicit) {
      lod = nir_f2f32(b, tex->src[li].src.ssa);
   } else if (vertex) {
      lod = nir_imm_float(b, 0.0f);
   } else {
      nir_def *ldx = dx ? dx : nir_ddx_coarse(b, dir),
              *ldy = dy ? dy : nir_ddy_coarse(b, dir);

      cube_face(b, dir, &fn, &fu, &fv);
      lod = bi >= 0 || (sgx_drv_debug & SGX_DEBUG_CUBE_LOD_EXACT)
               ? cube_lod_n(b, tex, dir, ldx, ldy, fn)
               : cube_lod(b, tex, dir, ldx, ldy, false);
      if (bi >= 0)
         lod = nir_fadd(b, lod, nir_f2f32(b, tex->src[bi].src.ssa));
   }
   /* the taps are copies of a txl */
   if (bi >= 0)
      nir_tex_instr_remove_src(tex, bi);
   if (implicit) {
      tex->op = nir_texop_txl;
      nir_tex_instr_add_src(tex, nir_tex_src_lod, nir_imm_float(b, 0.0f));
   }
   /* (the sources moved) */
   ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);

   nir_def *on = NULL;
   if (d->base >> unit & 1) {
      nir_def *t1 = nir_load_uniform(
         b, 1, 32, nir_imm_int(b, 0),
         .base = SGX_K_TEXSTATE + SGX_K_TEXSTATE_N * unit + 5, .range = 1,
         .dest_type = nir_type_int32);
      nir_def *w0 = nir_i2f32(
         b, nir_iadd_imm(b, nir_iand_imm(b, nir_ushr_imm(b, t1, 12), 0xfff), 1));

      nir_def *ratio = nir_fmul(b, w0, nir_frcp(b, tex_size_f(b, tex, 0)));

      /* (a power of two: rounded) */
      on = nir_ffloor(b, nir_fadd_imm(b, nir_flog2(b, ratio), 0.5f));
      if (d->lod_ctl >> unit & 1)
         lod = nir_fsub(b, lod, on);
   }
   unsigned f = d->filt[unit], mip = f >> SGX_SEAM_MIP_SHIFT;
   bool mag = f & SGX_SEAM_MAG_LINEAR, min = f & SGX_SEAM_MIN_LINEAR;
   nir_def *last = nir_fadd_imm(
      b,
      nir_i2f32(b, nir_load_uniform(b, 1, 32, nir_imm_int(b, 0),
                                    .base = SGX_K_LEVELS + unit, .range = 1,
                                    .dest_type = nir_type_int32)),
      -1.0);
   /* (log2 of no derivative comes back a NaN, which fmax keeps: compared
    * instead, so it counts as 0, magnification) */
   nir_def *minify = nir_flt(b, nir_imm_float(b, 0.0f), lod);
   /* an NPOT cube's LOD comes unclamped above (lower_lod_ctl), so the
    * filter is picked from it; then MAX_LOD, which is no further than the
    * view's last level (SGX_K_LOD + 3u + 2) */
   nir_def *top = last;
   if (d->npot_cube >> unit & 1)
      top = nir_load_uniform(b, 1, 32, nir_imm_int(b, 0),
                             .base = SGX_K_LOD + 3 * unit + 2, .range = 1,
                             .dest_type = nir_type_float32);
   nir_def *lc =
      nir_bcsel(b, minify, nir_fmin(b, lod, top), nir_imm_float(b, 0.0f));
   nir_def *st = cube_face_st(b, dir, &fn, &fu, &fv);
   nir_def *size0 = tex_size_f(b, tex, 0);
   nir_def *zero = nir_imm_float(b, 0.0f), *r;

   /* Magnification (LOD 0 or less) by the mag filter.  With mag NEAREST and
    * min LINEAR, the level-0 taps' weights rounded there (a minified sample
    * at LOD 0 reads level 0 alone); with mag LINEAR and min NEAREST, the
    * level-0 taps selected */
   nir_def *near0 = !mag && min ? nir_inot(b, minify) : NULL;
#define LEVEL(l, lin, nr)                                                      \
   seam_level(b, tex, ci, dir, fn, fu, fv, st, size0, l, on, lin, nr,          \
              d->exp2_short)
   if (!mip) {
      r = LEVEL(zero, min, near0);
   } else if (mip == 1) {
      r = LEVEL(nir_fmin(b, nir_ffloor(b, nir_fadd_imm(b, lc, 0.5)), last), min,
                near0);
   } else {
      nir_def *l0 = nir_ffloor(b, lc);
      nir_def *l1 = nir_fmin(b, nir_fadd_imm(b, l0, 1.0), last);
      nir_def *w = nir_f2fN(b, nir_replicate(b, nir_fsub(b, lc, l0),
                                             tex->def.num_components),
                            tex->def.bit_size);

      r = nir_flrp(b, LEVEL(l0, min, near0), LEVEL(l1, min, NULL), w);
   }
   if (mag && !min)
      r = nir_bcsel(b, nir_replicate(b, minify, tex->def.num_components), r,
                    LEVEL(zero, true, NULL));
#undef LEVEL
   if (nif) {
      nir_pop_if(b, nif);
      r = nir_if_phi(b, r, hw);
   }
   nir_def_replace(&tex->def, r);
   return true;
}

/* lower_seamless_cube over impl's samples, gathered first: its fast path's
 * branch splits the block a sample is in */
static bool
lower_seamless_cubes(nir_function_impl *impl, const struct seamless_data *d)
{
   struct util_dynarray todo;
   bool progress = false;

   util_dynarray_init(&todo, NULL);
   nir_foreach_block (block, impl) {
      nir_foreach_instr (instr, block) {
         if (instr->type == nir_instr_type_tex)
            util_dynarray_append(&todo, nir_instr_as_tex(instr));
      }
   }
   nir_builder b = nir_builder_create(impl);

   util_dynarray_foreach (&todo, nir_tex_instr *, t)
      progress |= lower_seamless_cube(&b, *t, (void *)d);
   util_dynarray_fini(&todo);
   return nir_progress(progress, impl, nir_metadata_none);
}

/*
 * USSE2 (the SGX544): seamless cube filtering with the TPU's own LINEAR filter.  Its sample of a
 * cube is filtered within the face, CLAMP_TO_EDGE (an ES 3.0 context's cube state), so in the half
 * texel along a face's edge it takes the edge column twice where GL takes the column across the
 * edge, from the face beside, for a weight f (0 to 1/2, how far into the band).  That column is
 * the TPU's own sample of the face beside at its edge: the direction with the minor axis that
 * edge is on pushed out a little past the major one's magnitude (SEAM544_EDGE_PUSH_LOG2), so that the
 * face beside is picked, its across coordinate in its edge texel and its along coordinate the
 * same as here.  So a level is three samples: A at the direction, B
 * across the first minor axis's edge, C across the second's; mixed by the two bands' weights fu,
 * fv, and at a corner (both) the texel past both is the mean of the other three, as GL has it:
 *   A (1 - fu)(1 - fv) + B fu (1 - fv) + C (1 - fu) fv + (A + B + C) fu fv / 3.
 * Away from the edges fu = fv = 0 and that is A.  Each sample is a txl at its level: a whole
 * number, so a LINEAR mip filter reads that level alone; the levels are mixed here.
 */
/* how much further out than the major axis a pushed axis goes: 2^-12, so the face beside's across
 * coordinate is in its edge texel's clamped half up to 4,096 texels a side, and its along coordinate
 * within half a texel there (1/32 at 256). The sampler picks the face from magnitudes too coarse
 * for 2^-16 (job-es3c: e3cube 48 of 50 on the tablet at 2^-12, 47 at 2^-10, 2 at 2^-16; the
 * emulator's model since the `emu-cube` build) */
#define SEAM544_EDGE_PUSH_LOG2 12
/* SGX_SEAM_PUSH=n: 2^-n past instead (a tablet probe of the sampler's face pick) */
DEBUG_GET_ONCE_NUM_OPTION(sgx_seam_push, "SGX_SEAM_PUSH", SEAM544_EDGE_PUSH_LOG2)
/* a minified level's LOD where the mag and min filters differ: the level plus this, which a
 * NEAREST mip filter rounds to the level and which is past 0, so the TPU takes the min filter */
#define SEAM544_MIN_LOD_PAST 0.25f
/* and a magnified one's (level 0, the mag filter) */
#define SEAM544_MAG_LOD (-1.0f)
/* the share of each of the other three a corner's missing texel takes */
#define SEAM544_CORNER_SHARE (1.0f / 3.0f)
/* the mip filter a seamless read's state has cleared where the level is the program's (the
 * compiler's SGX_TEX_NO_MIP_LINEAR) */
static_assert(SGX_T0_MIP_LINEAR_FLAG == SGX544_T0_MIP_LINEAR_FLAG, "the compiler's T0 mip filter bit");

/* the direction's three samples' directions and what the weights need */
struct seam544 {
   nir_def *d, *db, *dc; /* A's, B's and C's directions (32-bit) */
   nir_def *a, *rma;     /* |d| and 1 / its major component */
   nir_def *mx, *mz;     /* 1.0 where the major axis is x (z), else 0.0 */
};

static void
seam544_dirs(nir_builder *b, nir_def *d, struct seam544 *o)
{
   nir_def *a = nir_fabs(b, d);
   nir_def *ax = nir_channel(b, a, 0), *ay = nir_channel(b, a, 1), *az = nir_channel(b, a, 2);
   nir_def *one = nir_imm_float(b, 1.0f), *zero = nir_imm_float(b, 0.0f);
   /* (cube_face's choice: x on a tie with either, then y on a tie with z) */
   nir_def *mx = nir_b2f32(b, nir_fge(b, ax, nir_fmax(b, ay, az)));
   nir_def *mz = nir_fmul(b, nir_fsub(b, one, mx), nir_b2f32(b, nir_flt(b, ay, az)));
   nir_def *ma = nir_fmax(b, nir_fmax(b, ax, ay), az);
   nir_def *out = nir_fmul_imm(b, ma, 1.0f + exp2f(-(float)debug_get_option_sgx_seam_push()));
   /* each axis pushed out past ma, its sign kept: (2 [d >= 0] - 1) out, less d */
   nir_def *push = nir_fsub(b, nir_ffma(b, nir_b2f32(b, nir_fge_imm(b, d, 0.0)),
                                        nir_replicate(b, nir_fmul_imm(b, out, 2.0f), 3),
                                        nir_replicate(b, nir_fneg(b, out), 3)),
                            d);
   /* the minor axes: the first is x but where x is major (then y); the second z but where z is */
   nir_def *m1 = nir_vec3(b, nir_fsub(b, one, mx), mx, zero);
   nir_def *m2 = nir_vec3(b, zero, mz, nir_fsub(b, one, mz));

   o->d = d;
   o->db = nir_ffma(b, m1, push, d);
   o->dc = nir_ffma(b, m2, push, d);
   o->a = a;
   o->rma = nir_frcp(b, ma);
   o->mx = mx;
   o->mz = mz;
}

/* one sample of tex (a txl by now) at direction d and LOD lod, with the state words st (NULL:
 * the unit's) */
static nir_def *
seam544_read(nir_builder *b, nir_tex_instr *tex, int ci, nir_def *d, nir_def *lod, bool no_mip,
             nir_def *st)
{
   nir_tex_instr *t = nir_instr_as_tex(nir_instr_clone(b->shader, &tex->instr));

   nir_builder_instr_insert(b, &t->instr);
   nir_src_rewrite(&t->src[ci].src, nir_f2fN(b, d, tex->src[ci].src.ssa->bit_size));
   nir_src_rewrite(&t->src[nir_tex_instr_src_index(t, nir_tex_src_lod)].src, lod);
   if (st)
      nir_tex_instr_add_src(t, nir_tex_src_texture_handle, st);
   else if (no_mip)
      t->backend_flags |= SGX_TEX_NO_MIP_LINEAR;
   return &t->def;
}

/* level k's filtered texel (sz its size, a float): the three samples at LOD lod, mixed by the
 * bands' weights, times lin (NULL: 1; 0 where the level's filter is NEAREST) */
static nir_def *
seam544_level(nir_builder *b, nir_tex_instr *tex, int ci, const struct seam544 *o, nir_def *sz,
              nir_def *lod, nir_def *lin, bool no_mip, nir_def *st)
{
   /* the bands: in texels past the last texel's center, (|q| - 1) sz / 2 + 1/2 for q = d / ma */
   nir_def *h = nir_fmul_imm(b, sz, 0.5);
   nir_def *f = nir_fmax(b, nir_ffma(b, o->a, nir_replicate(b, nir_fmul(b, h, o->rma), 3),
                                     nir_replicate(b, nir_fsub(b, nir_imm_float(b, 0.5f), h), 3)),
                         nir_imm_float(b, 0.0f));
   nir_def *fx = nir_channel(b, f, 0), *fy = nir_channel(b, f, 1), *fz = nir_channel(b, f, 2);
   nir_def *fu = nir_ffma(b, o->mx, nir_fsub(b, fy, fx), fx);
   nir_def *fv = nir_ffma(b, o->mz, nir_fsub(b, fy, fz), fz);

   if (lin) {
      fu = nir_fmul(b, fu, lin);
      fv = nir_fmul(b, fv, lin);
   }
   nir_def *k = nir_fmul_imm(b, nir_fmul(b, fu, fv), SEAM544_CORNER_SHARE);
   nir_def *wb = nir_ffma(b, k, nir_imm_float(b, -2.0f), fu);
   nir_def *wc = nir_ffma(b, k, nir_imm_float(b, -2.0f), fv);
   nir_def *wa = nir_ffma(b, k, nir_imm_float(b, 4.0f), nir_fsub(b, nir_fsub(b, nir_imm_float(b, 1.0f), fu), fv));
   const unsigned n = tex->def.num_components, bits = tex->def.bit_size;
#define W(w) nir_f2fN(b, nir_replicate(b, w, n), bits)
   nir_def *r = nir_fmul(b, seam544_read(b, tex, ci, o->d, lod, no_mip, st), W(wa));

   r = nir_ffma(b, seam544_read(b, tex, ci, o->db, lod, no_mip, st), W(wb), r);
   r = nir_ffma(b, seam544_read(b, tex, ci, o->dc, lod, no_mip, st), W(wc), r);
#undef W
   return r;
}

/* lower_seamless_cube for a USSE2 program (d: its units and filters, spec its draw's words) */
struct seam544_data {
   const struct seamless_data *d;
   const struct sgx_usse2_spec *spec;
   bool ints; /* the program has native integers (not float_ints') */
};

static bool
lower_seamless_cube544(nir_builder *b, nir_tex_instr *tex, const struct seam544_data *sd)
{
   const struct seamless_data *d = sd->d;
   unsigned unit = tex->texture_index;
   bool vertex = b->shader->info.stage == MESA_SHADER_VERTEX;
   int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);

   /* (a tap of lower_seamless_cube's shadow run, SGX_TEX_FETCH, is not filtered again) */
   if (tex->sampler_dim != GLSL_SAMPLER_DIM_CUBE || tex->is_array || tex->is_shadow ||
       (tex->backend_flags & SGX_TEX_FETCH) ||
       unit >= SGX_SPEC_TEX_UNITS || !(d->units >> unit & 1) || ci < 0 ||
       tex->coord_components != 3 ||
       (tex->op != nir_texop_tex && tex->op != nir_texop_txb && tex->op != nir_texop_txl) ||
       nir_tex_instr_src_index(tex, nir_tex_src_texture_deref) >= 0 ||
       nir_tex_instr_src_index(tex, nir_tex_src_texture_offset) >= 0 ||
       nir_tex_instr_src_index(tex, nir_tex_src_texture_handle) >= 0 ||
       nir_tex_instr_src_index(tex, nir_tex_src_projector) >= 0)
      return false;
   bool implicit = tex->op != nir_texop_txl;
   if (implicit && !vertex && tex->instr.block->divergent)
      return false;
   b->cursor = nir_before_instr(&tex->instr);

   nir_def *dir = nir_f2f32(b, tex->src[ci].src.ssa);
   int li = nir_tex_instr_src_index(tex, nir_tex_src_lod);
   int bi = nir_tex_instr_src_index(tex, nir_tex_src_bias);
   /* the fast path as lower_seamless_cube's: a quad on one face, its filter inside it, keeps the
    * TPU's sample */
   bool fast = implicit && !vertex && tex->op == nir_texop_tex && bi < 0;
   nir_def *hw = NULL, *dx = NULL, *dy = NULL, *lod;
   nir_if *nif = NULL;
   if (fast) {
      nir_tex_instr *t = nir_instr_as_tex(nir_instr_clone(b->shader, &tex->instr));

      nir_builder_instr_insert(b, &t->instr);
      hw = &t->def;
      dx = nir_ddx_coarse(b, dir);
      dy = nir_ddy_coarse(b, dir);
      nir_def *a = nir_fabs(b, dir);
      nir_def *ax = nir_channel(b, a, 0), *ay = nir_channel(b, a, 1), *az = nir_channel(b, a, 2);
      nir_def *mxy = nir_fmax(b, ax, ay);
      nir_def *ma = nir_fmax(b, mxy, az);
      nir_def *mid = nir_fmax(b, nir_fmin(b, ax, ay), nir_fmin(b, mxy, az));
      nir_def *g = nir_fadd(b, nir_fabs(b, dx), nir_fabs(b, dy));
      nir_def *e = nir_fadd(b, nir_fadd(b, nir_channel(b, g, 0), nir_channel(b, g, 1)),
                            nir_channel(b, g, 2));
      nir_def *room = nir_ffma(b, e, nir_imm_float(b, -4.0f), nir_fsub(b, ma, mid));
      nir_def *inside = nir_flt(b, ma, nir_fmul(b, room, tex_size_f(b, tex, 0)));

      nif = nir_push_if(b, nir_inot(b, inside));
   }
   if (!implicit) {
      lod = nir_f2f32(b, tex->src[li].src.ssa);
   } else if (vertex) {
      lod = nir_imm_float(b, 0.0f);
   } else {
      lod = cube_lod(b, tex, dir, dx ? dx : nir_ddx_coarse(b, dir), dy ? dy : nir_ddy_coarse(b, dir),
                     false);
      if (bi >= 0)
         lod = nir_fadd(b, lod, nir_f2f32(b, tex->src[bi].src.ssa));
   }
   if (bi >= 0)
      nir_tex_instr_remove_src(tex, bi);
   if (implicit) {
      tex->op = nir_texop_txl;
      nir_tex_instr_add_src(tex, nir_tex_src_lod, nir_imm_float(b, 0.0f));
   }
   ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);

   const unsigned f = d->filt[unit], mip = f >> SGX_SEAM_MIP_SHIFT;
   const bool mag = f & SGX_SEAM_MAG_LINEAR, min = f & SGX_SEAM_MIN_LINEAR;
   nir_def *last = nir_fadd_imm(
      b,
      nir_i2f32(b, nir_load_uniform(b, 1, 32, nir_imm_int(b, 0), .base = SGX_K_LEVELS + unit,
                                    .range = 1, .dest_type = nir_type_int32)),
      -1.0);
   /* (a NaN LOD, of no derivatives, compares as magnification) */
   nir_def *minify = nir_flt(b, nir_imm_float(b, 0.0f), lod);
   nir_def *lc = nir_bcsel(b, minify, nir_fmin(b, lod, last), nir_imm_float(b, 0.0f));
   /* mag and min filters alike: a level's LOD is its number; else the filter the LOD picks, by
    * its sign (SEAM544_MIN_LOD_PAST, SEAM544_MAG_LOD), and only a LINEAR one has the bands */
   const bool alike = mag == min;
   nir_def *lin = alike ? NULL : nir_b2f32(b, min ? minify : nir_inot(b, minify));
   /* where the LOD is past 0 but the mip filter LINEAR, the level is the program's to pick: the
    * unit's state with its mip filter cleared, the program's own (integers in a texture handle)
    * or, in a program whose integers are floats', which would make it floats' (job-es3w tex50p),
    * the compiler's (SGX_TEX_NO_MIP_LINEAR). (The compiler's in a GLSL ES 3.00 vertex program
    * read garbage on the emulator: GLES3 vertex.cube.filtering.linear_mipmap_linear_nearest_*) */
   const bool no_mip = !alike && mip == SGX_SEAM_MIP_VAL_LINEAR;
   nir_def *st = NULL;
   if (no_mip && sd->ints && (sd->spec->tex_mask >> unit & 1)) {
      const uint32_t *w = sd->spec->tex[unit];

      st = nir_imm_ivec4(b, w[0] & ~SGX544_T0_MIP_LINEAR_FLAG, w[1], w[2], w[3]);
   }
   struct seam544 o;
   seam544_dirs(b, dir, &o);
   nir_def *size0 = tex_size_f(b, tex, 0);
#define LEVEL_LOD(l)                                                                               \
   (alike ? (l) : nir_bcsel(b, minify, nir_fadd_imm(b, (l), SEAM544_MIN_LOD_PAST),                 \
                            nir_imm_float(b, SEAM544_MAG_LOD)))
   nir_def *r;
   if (!mip) {
      r = seam544_level(b, tex, ci, &o, size0, LEVEL_LOD(nir_imm_float(b, 0.0f)), lin, no_mip, st);
   } else if (mip == 1) {
      nir_def *l = nir_fmin(b, nir_ffloor(b, nir_fadd_imm(b, lc, 0.5)), last);

      r = seam544_level(b, tex, ci, &o, level_size(b, size0, l, true), LEVEL_LOD(l), lin, no_mip, st);
   } else {
      nir_def *l0 = nir_ffloor(b, lc);
      nir_def *l1 = nir_fmin(b, nir_fadd_imm(b, l0, 1.0), last);
      nir_def *w = nir_f2fN(b, nir_replicate(b, nir_fsub(b, lc, l0), tex->def.num_components),
                            tex->def.bit_size);

      r = nir_flrp(b, seam544_level(b, tex, ci, &o, level_size(b, size0, l0, true), LEVEL_LOD(l0), lin, no_mip, st),
                   seam544_level(b, tex, ci, &o, level_size(b, size0, l1, true), LEVEL_LOD(l1), lin, no_mip, st), w);
   }
#undef LEVEL_LOD
   if (nif) {
      nir_pop_if(b, nif);
      r = nir_if_phi(b, r, hw);
   }
   nir_def_replace(&tex->def, r);
   return true;
}

/* lower_seamless_cube544 over impl's samples, gathered first (the fast path splits a block) */
static bool
lower_seamless_cubes544(nir_function_impl *impl, const struct seam544_data *sd)
{
   struct util_dynarray todo;
   bool progress = false;

   util_dynarray_init(&todo, NULL);
   nir_foreach_block (block, impl) {
      nir_foreach_instr (instr, block) {
         if (instr->type == nir_instr_type_tex)
            util_dynarray_append(&todo, nir_instr_as_tex(instr));
      }
   }
   nir_builder b = nir_builder_create(impl);

   util_dynarray_foreach (&todo, nir_tex_instr *, t)
      progress |= lower_seamless_cube544(&b, *t, sd);
   util_dynarray_fini(&todo);
   return nir_progress(progress, impl, nir_metadata_none);
}

/* the face a cube_face axis n names, in GL's order (+X, -X, +Y, -Y, +Z, -Z) */
static nir_def *
cube_face_index(nir_builder *b, nir_def *n)
{
   nir_def *x = nir_channel(b, n, 0), *y = nir_channel(b, n, 1),
           *z = nir_channel(b, n, 2);
   nir_def *zf = nir_bcsel(b, nir_flt_imm(b, z, 0.0), nir_imm_int(b, 5),
                           nir_imm_int(b, 4));
   nir_def *yf = nir_bcsel(b, nir_flt_imm(b, y, 0.0), nir_imm_int(b, 3),
                           nir_imm_int(b, 2));
   nir_def *xf = nir_bcsel(b, nir_flt_imm(b, x, 0.0), nir_imm_int(b, 1),
                           nir_imm_int(b, 0));

   return nir_bcsel(b, nir_fneu_imm(b, x, 0.0), xf,
                    nir_bcsel(b, nir_fneu_imm(b, y, 0.0), yf, zf));
}

/*
 * An NPOT cube's samples (sgx_tex_npot_cube), which lower_seamless_cube
 * made into taps: each tap reads one texel of its level's atlas, the six
 * faces one under the other as a linear 2D texture (sgx_tex_level_word,
 * NEAREST), at (s, (face + t) / 6), so the TPU never reads the cube itself.
 * The face is in the coordinate, each pixel's own; the level is in the
 * state (npot_state, its height six faces), which the TPU reads once a
 * quad: the taps' level is the same in a quad, from coarse derivatives, but
 * a shader's own LOD varying inside one reads the first pixel's level.  A
 * sample the seamless filter left (divergent flow) reads level 0.
 */
bool
sgx_lower_npot_cube(nir_builder *b, nir_tex_instr *tex, void *data)
{
   const struct sgx_pipe_shader *so = data;
   unsigned u = tex->texture_index;
   int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);

   if (tex->sampler_dim != GLSL_SAMPLER_DIM_CUBE || ci < 0 ||
       u >= SGX_K_NPOT_UNITS || !(so->npot_cube >> u & 1) ||
       (tex->op != nir_texop_tex && tex->op != nir_texop_txb &&
        tex->op != nir_texop_txl && tex->op != nir_texop_txd) ||
       nir_tex_instr_src_index(tex, nir_tex_src_texture_handle) >= 0)
      return false;
   b->cursor = nir_before_instr(&tex->instr);

   nir_def *dir = nir_f2f32(b, nir_trim_vector(b, tex->src[ci].src.ssa, 3));
   int li = nir_tex_instr_src_index(tex, nir_tex_src_lod);
   nir_def *top = nir_load_uniform(b, 1, 32, nir_imm_int(b, 0),
                                   .base = SGX_K_NPOT + SGX_K_NPOT_N * u + 3,
                                   .range = 1, .dest_type = nir_type_int32);
   nir_def *l = nir_imm_int(b, 0);

   /* The level lives in the sample state (npot_state), so a sample with a
    * LOD puts it there.  The seamless taps (SGX_TEX_FETCH) carry their level;
    * anything else (a shadow sample) carries lower_lod_ctl's LOD, so pick the
    * level as the sampler's mip filter does: none reads the base level,
    * NEAREST rounds and LINEAR takes the lower of its two levels.  Clamp to
    * the chain's top: the atlas has no level past it. */
   unsigned mip = so->seam_filt[u] >> SGX_SEAM_MIP_SHIFT;

   if (li >= 0 && ((tex->backend_flags & SGX_TEX_FETCH) || mip)) {
      nir_def *lod = nir_f2f32(b, tex->src[li].src.ssa);

      if (!(tex->backend_flags & SGX_TEX_FETCH) && mip == 1)
         lod = nir_fadd_imm(b, lod, 0.5);
      /* (truncation is floor here: a negative LOD clamps to 0) */
      l = nir_imin(b, nir_imax(b, nir_f2i32(b, lod), nir_imm_int(b, 0)), top);
   }
   nir_def *fn, *fu, *fv;
   nir_def *st = cube_face_st(b, dir, &fn, &fu, &fv);
   nir_def *face = nir_i2f32(b, cube_face_index(b, fn));
   nir_def *sz = nir_load_uniform(b, 1, 32, nir_imm_int(b, 0),
                                  .base = SGX_K_SIZE + 3 * u + 1, .range = 1,
                                  .dest_type = nir_type_int32);
   nir_def *h = nir_imax(b, nir_ushr(b, sz, l), nir_imm_int(b, 1));
   /* t kept on the face's texel centers: t = 1 (a direction on an edge)
    * would read the next face's first row */
   nir_def *e = nir_frcp(b, nir_fmul_imm(b, nir_i2f32(b, h), 2.0));
   nir_def *t = nir_fmin(b, nir_fmax(b, nir_channel(b, st, 1), e),
                         nir_fsub_imm(b, 1.0, e));
   nir_def *at = nir_vec2(b, nir_channel(b, st, 0),
                          nir_fmul_imm(b, nir_fadd(b, face, t), 1.0 / 6.0));

   /* the level's state with its height the atlas's: six faces.  A depth
    * cube's atlas is strided at depth_pitch, so npot_state puts the level's
    * pitch in T0; a word-chain cube's is linear at the 8-texel pitch. */
   nir_def *state = npot_state(b, u, l, so->cube_strided >> u & 1, false, NULL);
   nir_def *t1 = nir_ior(b, nir_iand_imm(b, nir_channel(b, state, 1), ~0xfffu),
                         nir_iadd_imm(b, nir_imul_imm(b, h, 6), -1));
   state = nir_vector_insert_imm(b, state, t1, 1);

   /* a 2D read of the atlas, its level the state's */
   nir_tex_src_type drop[] = {nir_tex_src_bias, nir_tex_src_ddx,
                              nir_tex_src_ddy, nir_tex_src_lod,
                              nir_tex_src_min_lod};
   for (unsigned i = 0; i < ARRAY_SIZE(drop); i++) {
      int j = nir_tex_instr_src_index(tex, drop[i]);
      if (j >= 0)
         nir_tex_instr_remove_src(tex, j);
   }
   /* (32-bit: a mediump t can't tell 2048 rows apart) */
   ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   nir_src_rewrite(&tex->src[ci].src, at);
   tex->coord_components = 2;
   tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
   tex->op = nir_texop_txl;
   tex->backend_flags &= ~SGX_TEX_FETCH;
   nir_tex_instr_add_src(tex, nir_tex_src_lod, nir_imm_float(b, 0.0f));
   nir_tex_instr_add_src(tex, nir_tex_src_texture_handle, state);

   /* A planar (RG32 / RGBA32) cube's sample is split by the compiler into
    * one R32 read per channel, with this state (r32_instr).  A cube's planes
    * are whole atlases (sgx_tex_plane_stride), not faces of one, so split
    * them here, where the plane is known, and give each read a state of its
    * own: plane c's atlas is c plane strides on.  Reads already tagged
    * planar are left alone by r32_instr. */
   /* (an F16-pair one's planes: two channels each, tex_f16) */
   bool f16 = so->f16x2 >> u & 1;
   unsigned np = (so->r32x4 >> u & 1)   ? 4
                 : (so->r32x2 >> u & 1) ? 2
                 : f16                  ? ((so->f16_one >> u & 1) ? 1 : 2)
                                        : 0;

   if (np) {
      nir_def *ps =
         nir_load_uniform(b, 1, 32, nir_imm_int(b, 0),
                          .base = SGX_K_TEXSTATE + SGX_K_TEXSTATE_N * u + 8,
                          .range = 1, .dest_type = nir_type_int32);
      nir_def *res[4];
      int hi = nir_tex_instr_src_index(tex, nir_tex_src_texture_handle);
      nir_def *st[4];

      /* nir_builder_instr_insert moves the cursor past what it inserts, so a
       * plane's state built after its own clone would not dominate the read:
       * the compiler emits the clone first, finds its state's SSA with no
       * register and fails ("use of a value with no register").  Build all the
       * states first, as lower_tex_array does before its four clones. */
      b->cursor = nir_after_instr(&tex->instr);
      st[0] = tex->src[hi].src.ssa;
      for (unsigned c = 1; c < np; c++) {
         nir_def *t2 = nir_iadd(b, nir_channel(b, st[0], 2),
                                nir_imul(b, nir_imm_int(b, c), ps));

         st[c] = nir_vector_insert_imm(b, st[0], t2, 2);
      }
      for (unsigned c = 0; c < np; c++) {
         nir_tex_instr *pt =
            nir_instr_as_tex(nir_instr_clone(b->shader, &tex->instr));

         nir_builder_instr_insert(b, &pt->instr);
         pt->backend_flags |= SGX_TEX_PLANAR | c << SGX_TEX_PLANE_SHIFT;
         nir_src_rewrite(&pt->src[hi].src, st[c]);
         if (f16) {
            pt->def.bit_size = 32;
            pt->dest_type = nir_type_float32;
            for (unsigned i = 0; i < 2; i++)
               res[2 * c + i] =
                  nir_f2fN(b, nir_channel(b, &pt->def, i), tex->def.bit_size);
            continue;
         }
         res[c] = nir_channel(b, &pt->def, 0);
      }
      if (f16 && np == 1) {
         res[2] = nir_imm_floatN_t(b, 0, tex->def.bit_size);
         res[3] = nir_imm_floatN_t(b, 1, tex->def.bit_size);
      }
      for (unsigned c = f16 ? 4 : np; c < 3; c++)
         res[c] = nir_imm_intN_t(b, 0, tex->def.bit_size);
      /* (an RGBA32 cube's alpha is its plane 3) */
      if (tex->def.num_components > 3 && np < 4 && !f16)
         res[3] = nir_alu_type_get_base_type(tex->dest_type) == nir_type_float
                     ? nir_imm_floatN_t(b, 1, tex->def.bit_size)
                     : nir_imm_intN_t(b, 1, tex->def.bit_size);
      nir_def_replace(&tex->def, nir_vec(b, res, tex->def.num_components));
   }
   return true;
}

/*
 * The same on a host-tiled core, without the native integers (the SGX530's
 * GLSL ES 1.00): an NPOT cube there is sampled at level 0 alone (GLES 2.0
 * has no NPOT mipmaps), whose atlas (sgx_tex_npot_cube) the draw binds as a
 * linear 2D texture (sgx_draw530.c ht_texture).  A sample reads it at (s, (face + t) / 6), t kept half a texel
 * inside the face so no filter reads the next face's rows; the TPU filters
 * within the face, as a cube's non-seamless sample does.  Float ops only.
 */
static bool
lower_npot_cube_ht(nir_builder *b, nir_tex_instr *tex, void *data)
{
   const struct sgx_pipe_shader *so = data;
   unsigned u = tex->texture_index;
   int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);

   if (tex->sampler_dim != GLSL_SAMPLER_DIM_CUBE || tex->is_array || tex->is_shadow ||
       ci < 0 || u >= SGX_K_TEXSIZE_UNITS || !(so->npot_cube >> u & 1) ||
       (tex->op != nir_texop_tex && tex->op != nir_texop_txb &&
        tex->op != nir_texop_txl))
      return false;
   b->cursor = nir_before_instr(&tex->instr);

   nir_def *dir = nir_f2f32(b, nir_trim_vector(b, tex->src[ci].src.ssa, 3));
   nir_def *fn, *fu, *fv;
   nir_def *st = cube_face_st(b, dir, &fn, &fu, &fv);
   /* the face in GL's order (+X, -X, +Y, -Y, +Z, -Z), as a float */
   nir_def *x = nir_channel(b, fn, 0), *y = nir_channel(b, fn, 1),
           *z = nir_channel(b, fn, 2);
   nir_def *face = nir_bcsel(
      b, nir_fneu_imm(b, x, 0.0),
      nir_bcsel(b, nir_flt_imm(b, x, 0.0), nir_imm_float(b, 1.0f), nir_imm_float(b, 0.0f)),
      nir_bcsel(b, nir_fneu_imm(b, y, 0.0),
                nir_bcsel(b, nir_flt_imm(b, y, 0.0), nir_imm_float(b, 3.0f),
                          nir_imm_float(b, 2.0f)),
                nir_bcsel(b, nir_flt_imm(b, z, 0.0), nir_imm_float(b, 5.0f),
                          nir_imm_float(b, 4.0f))));
   nir_def *h = nir_load_uniform(b, 1, 32, nir_imm_int(b, 0),
                                 .base = SGX_K_TEXSIZE + 2 * u + 1, .range = 1,
                                 .dest_type = nir_type_float32);
   nir_def *e = nir_frcp(b, nir_fmul_imm(b, h, 2.0));
   nir_def *t = nir_fmin(b, nir_fmax(b, nir_channel(b, st, 1), e),
                         nir_fsub_imm(b, 1.0, e));
   /* (32-bit: a mediump t can't tell 2048 rows apart) */
   nir_def *at = nir_vec2(b, nir_channel(b, st, 0),
                          nir_fmul_imm(b, nir_fadd(b, face, t), 1.0 / 6.0));

   /* The LOD is explicit, from the direction's derivatives (cube_lod), not
    * the TPU's from the atlas coordinate: at an image's first or last line
    * the quad's helper pixel lies past the face's edge, on another face, and
    * its jump in (face, s, t) tips a magnified sample to the min filter */
   if (tex->op != nir_texop_txl) {
      nir_def *lod = cube_lod(b, tex, dir, nir_ddx_coarse(b, dir),
                              nir_ddy_coarse(b, dir), false);
      int bi = nir_tex_instr_src_index(tex, nir_tex_src_bias);

      if (bi >= 0) {
         lod = nir_fadd(b, lod, nir_f2f32(b, tex->src[bi].src.ssa));
         nir_tex_instr_remove_src(tex, bi);
      }
      tex->op = nir_texop_txl;
      nir_tex_instr_add_src(tex, nir_tex_src_lod, lod);
   }
   nir_src_rewrite(&tex->src[ci].src, at);
   tex->coord_components = 2;
   tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
   return true;
}

/* the capture fits the compiler's table and each store's 7-bit dword offset
 * (the caps keep a GL program inside both, sgx_screen.c) */
static bool
xfb_fits(const nir_shader *nir)
{
   const nir_xfb_info *x = nir->xfb_info;
   unsigned n = 0;

   for (unsigned i = 0; x && i < x->output_count; i++) {
      unsigned c = util_bitcount(x->outputs[i].component_mask);

      n += c;
      if (x->outputs[i].offset / 4 + c > 128)
         return false;
   }
   return n <= SGX_MAX_XFB_COMPONENTS;
}


/* transform feedback (sgx_xfb, docs/GL3.md H4): the compiler stores
 * each captured component from the vertex program (sgx_compile.c emit_xfb)
 * at its buffer's address (SGX_K_XFB + b) + slot * stride, slot an input in
 * the attribute slot after the shader's own that the draw fills with the
 * vertex's number in the capture (sgx_draw.c).  A built-in varying's
 * capture follows it to the VAR slot remap_legacy_varyings gave it.  False:
 * a capture that doesn't fit (xfb_fits), which fails the compile rather than
 * drop outputs */
static bool
setup_xfb(const nir_shader *nir, struct sgx_compile_options *opts,
          struct sgx_pipe_shader *so)
{
   const nir_xfb_info *x = nir->xfb_info;

   so->xfb_slot = 0;
   if (!sgx_xfb() || !x || !x->output_count)
      return true;
   if (!xfb_fits(nir))
      return false;
   for (unsigned i = 0; i < x->output_count; i++) {
      const nir_xfb_output_info *o = &x->outputs[i];
      unsigned dw = o->offset / 4;

      u_foreach_bit (j, o->component_mask) {
         opts->xfb[opts->xfb_n++] = (struct sgx_xfb_out){
            .at = legacy_location(nir, o->location) * 4 + j,
            .buffer = o->buffer, .dword = dw++};
      }
   }
   for (unsigned b = 0; b < PIPE_MAX_SO_BUFFERS; b++)
      opts->xfb_stride[b] = so->xfb_stride[b] = nir->info.xfb_stride[b];
   opts->xfb_slot_pa = 4 * so->n_attribs;
   opts->xfb_k = SGX_K_XFB;
   so->xfb_slot = ++so->n_attribs;
   return true;
}

/* dEQP's GLES2 reference magnifies a sample whose LOD is at most 0.5 when the
 * sampler's magnification filter is LINEAR and its minification filter is
 * NEAREST with a mipmap mode (framework/common/tcuTexture.cpp,
 * sampleLevelArray2DOffset: "es2 && magFilter == LINEAR && (minFilter ==
 * NEAREST_MIPMAP_NEAREST || NEAREST_MIPMAP_LINEAR) => magnified = lod <=
 * 0.5").  GLES 2.0 3.7.7 keeps the level-0 footprint of that range on the
 * magnification filter, and the reference is what dEQP compares against.
 * The TPU magnifies only below 0, so a level-0 LOD between 0 and 0.5 takes
 * the minification filter here and the magnification one there:
 * dEQP-GLES2.functional.texture.vertex.cube.filtering.{nearest_mipmap_nearest,
 * nearest_mipmap_linear}_linear_{clamp,repeat,mirror} read a nearest texel
 * where the reference has the filtered one (a vertex shader's explicit LOD is
 * the only one that lands in the range: a fragment sample's LOD of 0.19 or
 * less comes with a footprint the size of a texel, and the 2D twin's is 0.85).
 * A LOD in that range becomes one at most -0.5, which the TPU magnifies
 * (level 0, the magnification filter; the magnified result doesn't depend
 * on the LOD).  Only a txl: an implicit vertex sample's LOD is 0, which
 * already magnifies. */
static bool
lower_es2_mag(nir_builder *b, nir_tex_instr *tex, void *data)
{
   uint32_t units = *(const uint32_t *)data;
   int li = nir_tex_instr_src_index(tex, nir_tex_src_lod);

   if (tex->op != nir_texop_txl || li < 0 ||
       tex->texture_index >= 32 || !(units >> tex->texture_index & 1))
      return false;
   b->cursor = nir_before_instr(&tex->instr);
   nir_def *lod = nir_f2fN(b, tex->src[li].src.ssa, 32);
   /* (lod <= 0.5: nir_fge the other way round, this tree has no nir_fle).
    * GLES 2.0 3.7.7 magnifies at lod <= c, 0.5 itself included, so the
    * whole range goes to min(lod, 0) - 0.5, at most -0.5 */
   nir_def *mag = nir_fge(b, nir_imm_float(b, 0.5f), lod);
   nir_def *neg = nir_fadd_imm(b, nir_fmin(b, lod, nir_imm_float(b, 0.0f)),
                               -0.5f);

   nir_src_rewrite(&tex->src[li].src, nir_bcsel(b, mag, neg, lod));
   return true;
}


/* A flat mediump integer written straight into an unsigned output is
 * carrying a bit pattern, not a number: dEQP's float precision cases pass a
 * flat mediump float through floatBitsToUint() and st lowers that to a flat
 * mediump int varying.  The one-exact-F32-dword path converts the bits as a
 * number, so mark only these variables highp: they keep the two exact 16-bit
 * rows.  Ordinary flat mediump integers keep the cheaper F32 path.
 *
 * Only the scalar form is safe to split.  A vector's second row is iterated
 * from the neighboring vertices (the hardware flattens only the color
 * source), so its high 16 bits are another vertex's: dEQP's
 * builtin_functions.precision.{cos,exp,exp2}.*_vertex cases then assembled a
 * float out of two different values and got NaN.  Vectors keep the one-dword
 * path they had before, scalars keep the exact two rows. */
static bool
mark_bitcast_varyings(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   bool progress = false;

   nir_foreach_block (block, impl) {
      nir_foreach_instr (instr, block) {
         nir_intrinsic_instr *st;
         nir_intrinsic_instr *ld;
         nir_deref_instr *deref;
         nir_variable *out, *var;
         nir_def *v;

         if (instr->type != nir_instr_type_intrinsic)
            continue;
         st = nir_instr_as_intrinsic(instr);
         if (st->intrinsic != nir_intrinsic_store_deref)
            continue;
         deref = nir_src_as_deref(st->src[0]);
         if (!deref)
            continue;
         out = nir_deref_instr_get_variable(deref);
         if (!out || glsl_get_base_type(glsl_without_array(out->type)) !=
                        GLSL_TYPE_UINT ||
             glsl_get_vector_elements(glsl_without_array(out->type)) != 1 ||
             out->data.precision != GLSL_PRECISION_HIGH)
            continue;
         v = st->src[1].ssa;
         if (nir_def_instr_type(v) != nir_instr_type_intrinsic)
            continue;
         ld = nir_instr_as_intrinsic(nir_def_instr(v));
         if (ld->intrinsic != nir_intrinsic_load_deref)
            continue;
         deref = nir_src_as_deref(ld->src[0]);
         var = deref ? nir_deref_instr_get_variable(deref) : NULL;
         if (!var || var->data.mode != nir_var_shader_in ||
             var->data.interpolation != INTERP_MODE_FLAT ||
             glsl_get_base_type(glsl_without_array(var->type)) != GLSL_TYPE_INT ||
             glsl_get_vector_elements(glsl_without_array(var->type)) != 1 ||
             var->data.precision == GLSL_PRECISION_HIGH)
            continue;
         var->data.precision = GLSL_PRECISION_HIGH;
         progress = true;
      }
   }
   return progress;
}

/* An integer op the compiler runs as float arithmetic (sgx_nir.c
 * int_to_float_takes, and its constant shifts) */
static bool
float_int_op(const nir_alu_instr *alu)
{
   switch (alu->op) {
   case nir_op_mov:
   case nir_op_vec2:
   case nir_op_vec3:
   case nir_op_vec4:
   case nir_op_bcsel:
   case nir_op_b2i32:
   case nir_op_f2i32:
   case nir_op_f2u32:
   case nir_op_iadd:
   case nir_op_isub:
   case nir_op_imul:
   case nir_op_idiv:
   case nir_op_iabs:
   case nir_op_ineg:
   case nir_op_imax:
   case nir_op_imin:
   case nir_op_umax:
   case nir_op_umin:
   case nir_op_i32csel_gt:
   case nir_op_i32csel_ge:
      return true;
   case nir_op_ishl:
   case nir_op_ishr:
   case nir_op_ushr:
      return nir_src_is_const(alu->src[1].src) &&
             (nir_alu_src_as_uint(alu->src[1]) & 31) <= 23;
   default:
      return false;
   }
}

/* GLSL before 1.30 and GLSL ES 1.00 promise their integers a float's range
 * alone: such a program runs its integers as floats, as 0.2 did, where
 * integer arithmetic costs more (#336: a loop counter's ige32 and iadd).
 * Not one that uses what only integers do -- integer inputs, outputs or
 * texels, uniform blocks, ops the float path has no form for -- nor a
 * variant whose texture lowering is the native integers' (sgx_lower_tex
 * and the program-side filtering, addressing and compares: float planes,
 * sRGB filtering, wraps, borders, NPOT levels, LOD control, a vertex
 * program's samples), nor one whose color buffer takes its output packed
 * with integer ops (pack_int_outputs, pack_565_outputs, a blended sRGB
 * buffer's lower_srgb_output).  A USSE2 core has none of those variants (its
 * texture lowering works on the float path too), and its programs with no
 * GLSL version (st's fixed function and blits) run as floats as well. */
bool
float_ints(const nir_shader *nir, const struct sgx_pipe_shader *so, bool usse2)
{
   unsigned v = nir->info.glsl_version;

   if ((!v && !usse2) || v >= (nir->info.glsl_es ? 300 : 130) ||
       (sgx_drv_debug & SGX_DEBUG_NATIVE_INTS))
      return false;
   if (nir->info.num_ubos || nir->info.num_ssbos || nir->info.num_images)
      return false;
   if (!usse2 &&
      (so->seamless || so->npot_cube || so->npot || so->plane ||
       so->srgb_filter || so->srgb16 || so->r32x4 || so->r32x2 || so->f16x2 ||
       so->depth || so->snorm || so->wrap_rep || so->wrap_mir ||
       so->border_lin || so->border_zero || so->ref_clamp || so->dep_mip ||
       so->lod_ctl || so->offset_units || so->es2_mag || so->rt_int ||
       so->rt_565 || so->rt_srgb == 2 ||
       (nir->info.stage == MESA_SHADER_VERTEX &&
        !BITSET_IS_EMPTY(nir->info.textures_used))))
      return false;
   nir_foreach_variable_with_modes (var, nir,
                                    nir_var_shader_in | nir_var_shader_out) {
      enum glsl_base_type t = glsl_get_base_type(glsl_without_array(var->type));

      if (t == GLSL_TYPE_INT || t == GLSL_TYPE_UINT)
         return false;
   }
   nir_foreach_function_impl (impl, nir) {
      nir_foreach_block (block, impl) {
         nir_foreach_instr (instr, block) {
            if (instr->type == nir_instr_type_tex) {
               const nir_tex_instr *tex = nir_instr_as_tex(instr);

               if (nir_alu_type_get_base_type(tex->dest_type) != nir_type_float ||
                   tex->op == nir_texop_txf || tex->op == nir_texop_txs ||
                   tex->op == nir_texop_query_levels)
                  return false;
               /* a USSE2 cube sample: an ES 3.0 context (every ES 2.0 request is one since the
                * SGX544 reports 3.0) filters it seamless in the program (lower_seamless_cube544),
                * whose reads faulted with the integers as floats: GLES2
                * texture.filtering.cube.*_mipmap_linear_* and mipmap.cube.*.linear_linear read
                * garbage, and pass with native integers, as GLSL ES 3.00's cube programs do */
               if (usse2 && tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE)
                  return false;
            } else if (instr->type == nir_instr_type_alu) {
               const nir_alu_instr *alu = nir_instr_as_alu(instr);
               nir_alu_type t =
                  nir_alu_type_get_base_type(nir_op_infos[alu->op].output_type);

               if (alu->def.bit_size != 1 &&
                   (t == nir_type_int || t == nir_type_uint) &&
                   !float_int_op(alu))
                  return false;
            }
         }
      }
   }
   return true;
}

/* SGX_DEBUG=nicheck: which native-integer mode one compile uses */
enum sgx_ints_mode {
   SGX_INTS_SCREEN = -1, /* the screen's, as the driver runs it */
   SGX_INTS_OFF = 0,
   SGX_INTS_ON = 1,
};

/* SGX_DEBUG=nicheck: what one compile produced, to compare the two modes */
struct sgx_ints_result {
   bool ok; /* sgx_compile succeeded and the program is usable */
   unsigned n_code, n_code1;
   uint64_t words_hash;
};

/* FNV-1a over a shader's serialized NIR and over its machine words */
#define SGX_NICHECK_HASH_OFFSET 0xcbf29ce484222325ull
#define SGX_NICHECK_HASH_PRIME 0x100000001b3ull
#define SGX_NICHECK_HASH_BITS_PER_BYTE 8
#define SGX_NICHECK_HASH_BYTE_MASK 0xffu

static uint64_t
nicheck_hash_bytes(uint64_t hash, const void *data, size_t size)
{
   const uint8_t *p = data;

   for (size_t i = 0; i < size; i++) {
      hash ^= p[i];
      hash *= SGX_NICHECK_HASH_PRIME;
   }
   return hash;
}

static uint64_t
nicheck_hash_words(uint64_t hash, const uint64_t *code, unsigned n)
{
   for (unsigned i = 0; i < n; i++) {
      uint32_t lo = (uint32_t)code[i];
      uint32_t hi = (uint32_t)(code[i] >> 32);

      /* least-significant byte first, whatever the host's endianness */
      for (unsigned b = 0; b < sizeof(lo); b++) {
         hash ^= (lo >> (b * SGX_NICHECK_HASH_BITS_PER_BYTE)) &
                 SGX_NICHECK_HASH_BYTE_MASK;
         hash *= SGX_NICHECK_HASH_PRIME;
      }
      for (unsigned b = 0; b < sizeof(hi); b++) {
         hash ^= (hi >> (b * SGX_NICHECK_HASH_BITS_PER_BYTE)) &
                 SGX_NICHECK_HASH_BYTE_MASK;
         hash *= SGX_NICHECK_HASH_PRIME;
      }
   }
   return hash;
}

static uint64_t
nicheck_nir_hash(const nir_shader *nir)
{
   struct blob blob;
   uint64_t hash = SGX_NICHECK_HASH_OFFSET;

   blob_init(&blob);
   nir_serialize(&blob, nir, true);
   hash = nicheck_hash_bytes(hash, blob.data, blob.size);
   blob_finish(&blob);
   return hash;
}

/* a probe (sgx_compiler.h dep_temps_reg): the lowest register of a dependent read's temporaries */
#define SGX_DEP_TEMPS_REG_ENV "SGX_DEP_TEMPS_REG"
/* probes (sgx_compiler.h dep_color_pa1, dep_color_nops): the pa a dependent-read program's
 * color is packed into, and nops before that pack */
#define SGX_DEP_COLOR_PA_ENV "SGX_DEP_COLOR_PA"
#define SGX_DEP_COLOR_NOPS_ENV "SGX_DEP_COLOR_NOPS"
#define SGX_DEP_COLOR_ALSO_PA_ENV "SGX_DEP_COLOR_ALSO_PA"
#define SGX_DEP_COLOR_ALSO_AT_ENV "SGX_DEP_COLOR_ALSO_AT"
/* a probe (sgx_compiler.h cube_smp_even): every cube read at an even word index */
#define SGX_CUBE_SMP_EVEN_ENV "SGX_CUBE_SMP_EVEN"

/* a vertex program's position epilogues (compile_shader's pos_epi): the
 * polygon offset's constant term (lower_poly_offset), a line draw's window
 * clamp, a vertex alone (lower_line_clamp) or knowing its line's other end
 * (copy_line_inputs) */
#define SGX_POS_POLY_OFF   1u
#define SGX_POS_LINE_CLAMP 2u
#define SGX_POS_LINE_ENDS  4u /* (copy_line_inputs where it can) */

static bool
compile_shader_out_mode(struct sgx_context *ctx, struct sgx_pipe_shader *so,
                        nir_shader *orig, const struct sgx_varyings *fs_vary,
                        unsigned srgb, uint32_t srgb_filter, const uint16_t *swz,
                        uint32_t not_bgra, const uint8_t *vtx_fmt, bool points,
                        uint32_t depth, const uint8_t *compare, uint32_t ref_clamp,
                        uint32_t shadow_lin, uint32_t dep_mip,
                        uint32_t es2_mag, bool cov, unsigned pos_epi,
                        bool as_floats, bool upload, int native_ints,
                        struct sgx_ints_result *res, struct sgx_shader *out)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   nir_shader *nir = nir_shader_clone(NULL, orig);
   struct sgx_compile_options opts = {0};

   /* a supersampled render into a multisample texture: first, before the
    * passes below make derivatives and LODs of their own (sgx_ss) */
   if (so->ss)
      lower_ss(nir);

   so->sa_overflow = false;
   struct sgx_varyings vary = {0}; /* (whole: its bytes are in the disk cache's key) */
   struct prog_info info = {0};
   bool vertex = nir->info.stage == MESA_SHADER_VERTEX;
   if (vertex && vs_probe_mode() == SGX_VS_PROBE_EACH && sgxws_bo_valid(&ctx->vs_probe_bo))
      vs_probe_each(nir, ctx->vs_probe_bo.va + VS_PROBE_DST_BYTES);
   /* the other way round (SGX_DEBUG=nicheck): no diagnostics or dumps */
   bool quiet = native_ints != SGX_INTS_SCREEN;
   bool screen_ints = screen->base.shader_caps[nir->info.stage].integers != 0;
   bool ints = native_ints == SGX_INTS_SCREEN ? screen_ints
                                              : native_ints == SGX_INTS_ON;
   /* the units the LOD passes below still have to handle: a float plane's
    * filter works its LOD out here instead (see lower_plane_filter) */
   uint32_t lod_ctl = so->lod_ctl;

   if (res)
      memset(res, 0, sizeof(*res));
   opts.core = screen->core;
   opts.verbose = !quiet && (sgx_drv_debug & SGX_DEBUG_NIR) != 0;
   opts.exact_exp2 = (sgx_drv_debug & SGX_DEBUG_EXACT_EXP2) != 0;
   /* The point size (st gives every vertex program one) is an output only
    * for points: elsewhere it costs a dword a vertex in the parameter buffer
    * and rounds the vertex up to the next four (the DDK's triangles carry
    * none).  Unless transform feedback captures it: its store is where the
    * capture is written (sgx_compile.c emit_xfb) */
   bool xfb_psize = false;

   for (unsigned i = 0; vertex && nir->xfb_info && i < nir->xfb_info->output_count;
        i++)
      xfb_psize |= nir->xfb_info->outputs[i].location == VARYING_SLOT_PSIZ;
   if (vertex && !points && !xfb_psize) {
      bool demoted = false;

      nir_foreach_shader_out_variable (var, nir) {
         if (var->data.location == VARYING_SLOT_PSIZ) {
            var->data.mode = nir_var_shader_temp;
            demoted = true;
         }
      }
      if (demoted) {
         nir_fixup_deref_modes(nir);
         NIR_PASS(_, nir, nir_lower_vars_to_ssa);
         NIR_PASS(_, nir, nir_opt_dce);
         NIR_PASS(_, nir, nir_remove_dead_variables, nir_var_shader_temp, NULL);
      }
   }
   opts.f16 = ctx->base.screen->shader_caps[nir->info.stage].fp16;
   /* list C kinds 0x10 and 0x11 (fill_consts): lowp colors pre-converted to
    * F16 and literals in SA, where the stock compiler converts in a secondary program */
   opts.driver_consts = true;
   opts.poly_offset = pos_epi & SGX_POS_POLY_OFF ? SGX_K_POLYOFF : 0;
   opts.line_clamp = pos_epi & (SGX_POS_LINE_CLAMP | SGX_POS_LINE_ENDS) ? SGX_K_LINE : 0;
   /* GLSL 1.30's integers, once the screen has them; a program whose
    * integers are floats' (float_ints) without them.  Its integer and
    * boolean uniforms still arrive as the screen's integer words */
   opts.int_uniform_words = ints;
   opts.native_integers = so->native_integers = ints && !as_floats;
   /* (usse2 is set early: the texture lowering of a USSE2 core divides a projective read's
    * coordinate, which makes it a dependent read) */
   opts.usse2 = screen->core->usse == SGX_USSE2;
   /* uniform block n's address in constant SGX_K_UBO + n (fill_consts) */
   if (nir->info.num_ubos)
      opts.ubo_base_k = SGX_K_UBO;
   if (so->umem)
      opts.ubo_base_k = so->umem->k;
   if (vtx_fmt) {
      memcpy(opts.vtx_fmt, vtx_fmt, sizeof(opts.vtx_fmt));
      memcpy(so->vtx_fmt, vtx_fmt, sizeof(so->vtx_fmt));
   }
   /* st's fixed-function fragment programs only owe the framebuffer's
    * precision: mediump (texture coordinates stay F32); dEQP-GLES2 mustpass
    * and piglit unchanged with it and F16 samples (CE5310 board, 2026-11-10) */
   /* the units sampling 8888 texels get them B, G, R, A ordered
    * (sgx_tex_format): all of them unless the variant says otherwise */
   /* the SGX544's 24-bit depth units: sampled as bytes, put back together and compared here,
    * the draw's (ctx->usse2_spec, set while a USSE2 program is made for a draw) */
   uint16_t z24_swz[PIPE_MAX_SAMPLERS];

   uint32_t depth_units = ctx->usse2_spec.zunpack;

   for (unsigned u = 0; u < SGX_SPEC_TEX_UNITS; u++)
      if (ctx->usse2_spec.inplace[u].size[0])
         depth_units |= BITFIELD_BIT(u);
   /* a seamless unit's shadow cube samples (sgx_seamless_unit: a compared depth cube): filtered
    * here, before the depth is unpacked and compared, so each tap is compared (GL's PCF) and the
    * TPU never mixes the packed depth's bytes */
   /* (opt-in, SGX_SHADOW_CUBE_PCF=1: the emulator passes all 144 texture.shadow.cube cases this
    * way, but the Fire and the S4 fail the 36 LINEAR ones of a 48-case sample on one or two
    * isolated pixels a face, where the TPU's form was a low-quality pass: gl6g, round 5) */
   const uint32_t shadow_seam =
      opts.usse2 && sgx_shadow_cube_pcf() ? ctx->usse2_spec.seamless & shadow_units(nir) : 0;
   uint32_t shadow_seam_sizes = 0; /* the units whose sizes were folded there (size_units544) */
   if (shadow_seam && !(lod_ctl & shadow_seam) && has_cube_shadow(nir)) {
      struct seamless_data ssd = {shadow_seam & ~so->npot, ctx->usse2_spec.seam_filt,
                                  so->npot_cube, so->seam_base, lod_ctl, .exp2_short = true,
                                  .shadow = true};

      if (!vertex)
         nir_divergence_analysis(nir);
      nir_foreach_function_impl (impl, nir)
         lower_seamless_cubes(impl, &ssd);
      /* (its sizes and level counts are the draw's immediates now: its loads are in components,
       * and rescale_uniform, below, would take them for vec4 slots) */
      struct tex_sizes_data tsd = {.spec = &ctx->usse2_spec};

      NIR_PASS(_, nir, nir_shader_intrinsics_pass, fold_tex_sizes, nir_metadata_control_flow, &tsd);
      shadow_seam_sizes = tsd.units;
   }
   if (opts.usse2 && depth_units) {
      struct depth_taps_data taps = {.size = ctx->usse2_spec.depth_taps, .inplace = ctx->usse2_spec.inplace,
                                     .mode = sgx_depth_taps_mode(), .mip = ctx->usse2_spec.depth_mip};

      NIR_PASS(_, nir, nir_shader_tex_pass, lower_depth_taps, nir_metadata_control_flow, &taps);
      lower_z24_samples(nir, depth_units, ctx->usse2_spec.inplace, ctx->usse2_spec.compare, swz, z24_swz);
      swz = z24_swz;
   } else if (opts.usse2 && !ctx->usse2_spec.specialized) {
      /* the program before its first draw (no views known): a compare unit's texture can
       * only be Z24 here, so it is unpacked and compared LEQUAL; the draw's variant has the
       * unit's own function (sgx544_tex_flags) */
      const uint32_t cmp_units = shadow_units(nir);
      uint8_t cmp[SGX_SPEC_TEX_UNITS] = {0};

      for (unsigned u = 0; u < SGX_SPEC_TEX_UNITS; u++)
         if (cmp_units >> u & 1)
            cmp[u] = PIPE_FUNC_LEQUAL + 1;
      if (cmp_units & BITFIELD_MASK(SGX_SPEC_TEX_UNITS)) {
         lower_z24_samples(nir, cmp_units & BITFIELD_MASK(SGX_SPEC_TEX_UNITS), NULL, cmp, swz,
                           z24_swz);
         swz = z24_swz;
      }
   }
   /* the units whose LINEAR filter the program does along a repeated or mirrored NPOT axis
    * (sgx_lower_npot_wrap): before the other texture lowering, the reads still the shader's */
   if (opts.usse2 && !vertex && npot_wrap_units(&ctx->usse2_spec)) {
      nir_divergence_analysis(nir);
      NIR_PASS(_, nir, sgx_lower_npot_wrap, ctx->usse2_spec.npot_wrap, SGX_SPEC_TEX_UNITS);
   }
   uint16_t int_swz[PIPE_MAX_SAMPLERS];

   if (opts.usse2) {
      lower_int_samples(nir, ctx->usse2_spec.specialized ? ctx->usse2_spec.int_texel : NULL, swz,
                        int_swz);
      swz = int_swz;
   }
   /* a unit sampled for a compare holds a depth texture */
   uint32_t shadow = shadow_units(nir);
   /* (a vertex program's samples too, sgx_vtf: its units' variant from
    * sgx_vs_for) */
   opts.tex_bgra = ~not_bgra & ~(depth | shadow);
   opts.tex_f32 = depth | shadow;
   /* RGBA32 and RG32: a read of each channel's R32 plane (each read's
    * plane in its sample info, sgx_draw.c adds it to the address) */
   opts.tex_r32x4 = so->r32x4;
   /* the color buffer's alpha plane (blend_plane): one F32 plane read
    * raw, as a tex_r32x4 unit's (the read is tagged with its plane) */
   if (!vertex && so->rt_dst_alpha) {
      opts.tex_bgra &= ~(1u << SGX_RT_ALPHA_UNIT);
      if (!so->rt_half)
         opts.tex_r32x4 |= 1u << SGX_RT_ALPHA_UNIT;
   }
   opts.tex_r32x2 = so->r32x2;
   /* F16-pair planes: the decoded copies' path, the halves F16 */
   opts.tex_srgb16 = so->srgb16 | so->f16x2;
   opts.tex_n16_one = so->n16_one | so->f16_one;
   opts.tex_f16 = so->f16x2;
   /* (an F16-pair color buffer's alpha plane: its high half) */
   if (!vertex && so->rt_dst_alpha && so->rt_half) {
      opts.tex_srgb16 |= 1u << SGX_RT_ALPHA_UNIT;
      opts.tex_f16 |= 1u << SGX_RT_ALPHA_UNIT;
   }
   opts.tex_n16_snorm = so->n16_snorm;
   opts.tex_n16_pds = so->n16_pds;
   if (nir->info.stage == MESA_SHADER_FRAGMENT) {
      /* a coordinate only samples read: the PDS samples from the set
       * itself (a pure-sample DOUTI, source 0x24, below) */
      opts.pds_samples_alone = screen->core->pds_samples && !so->no_pds_samples;
      opts.no_pds_samples = so->no_pds_samples;
   }
   /* texels a mediump read takes come back F16 (the sample's T3, below) */
   opts.f16_samples = opts.f16 && nir->info.stage == MESA_SHADER_FRAGMENT &&
                      screen->core->f16_sample_return &&
                      !(sgx_drv_debug & SGX_DEBUG_NO_F16_SAMPLES);
   /* and those of dependent samples (sgx_draw.c sets their T3) */
   opts.dep_f16_samples =
      opts.f16_samples && !(sgx_drv_debug & SGX_DEBUG_NO_DEP_F16_SAMPLES);
   opts.fs_mediump = opts.f16 && nir->info.stage == MESA_SHADER_FRAGMENT &&
                     nir->info.name && !strcmp(nir->info.name, "ff-fs") &&
                     !(sgx_drv_debug & SGX_DEBUG_NO_FF_MEDIUMP);
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, rescale_uniform,
            nir_metadata_control_flow, NULL);
   {
      /* a read with gradients (GL_ARB_shader_texture_lod): a USSE2 smp has no known form for one, so
       * its lod is worked out from them, before the passes below ask for the lod */
      if (opts.usse2) {
         const nir_lower_tex_options txd = {.lower_txd = true};

         NIR_PASS(_, nir, nir_shader_tex_pass, lower_rect_txd, nir_metadata_control_flow, NULL);
         NIR_PASS(_, nir, nir_lower_tex, &txd);
      }
      /* a 1D texture is a 2D one a texel high (sgx_resource): its samples
       * become 2D ones on that row, dependent, so a projected one is divided
       * here and takes its LOD from lower_dep_lod; a rectangle texture's
       * coordinates are divided by its size (lower_txs), which st's
       * fixed-function programs leave to the driver (TFP's rectangle
       * binding: xfwm4's compositor) */
      nir_lower_tex_options tex = {.lower_1d = true,
                                   .lower_txp = 1u << GLSL_SAMPLER_DIM_1D,
                                   .lower_srgb = srgb,
                                   .lower_rect = true};

      /* a sampler view's swizzle, as the texel comes out (sgx_fs_for); a
       * shadow sample's goes on its result (lower_shadow_sample, below, once
       * an array sample is a 2D one).  The SGX530 compares in the shader:
       * smp .pcf and T3's compare bits are measured on the SGX545 alone */
      if (shadow && screen->core->host_tiled)
         lower_shadow_in_shader(nir, compare, swz, ref_clamp, true);
      for (unsigned u = 0; swz && u < PIPE_MAX_SAMPLERS; u++) {
         if (!swz[u] || (shadow >> u & 1))
            continue;
         tex.swizzle_result |= 1u << u;
         for (unsigned c = 0; c < 4; c++)
            tex.swizzles[u][c] = swz[u] >> (3 * c) & 7;
      }
      /* buffer textures' texelFetch: loads, before anything else sees a
       * sample of them */
      if (sgx_tbo()) {
         /* (a USSE2 program's formats are its draw's: sgx_usse2_spec.buf_fmt) */
         const struct tbo_data td = {opts.usse2 ? ctx->usse2_spec.buf_fmt : so->buf_fmt,
                                     opts.usse2 ? so : NULL};

         NIR_PASS(_, nir, nir_shader_instructions_pass, lower_tbo,
                  nir_metadata_control_flow, (void *)&td);
      }
      uint32_t txp_units = srgb_filter | so->plane;

      for (unsigned u = 0; u < 16; u++) {
         if ((so->wrap_rep | so->wrap_mir) >> (2 * u) & 3)
            txp_units |= 1u << u;
      }
      if (txp_units)
         NIR_PASS(_, nir, nir_shader_instructions_pass, lower_unit_txp,
                  nir_metadata_control_flow, &txp_units);
      /* an sRGB unit with a sample the taps don't take is left to the TPU
       * whole; the others' TPU reads NEAREST (sgx_tex_words) */
      srgb_filter &= ~srgb_untapped(nir, srgb_filter & srgb);
      so->srgb_near = srgb_filter & srgb;
      if (srgb_filter)
         NIR_PASS(_, nir, nir_shader_instructions_pass, lower_srgb_filter,
                  nir_metadata_control_flow, &srgb_filter);
      /* a planar texture's LINEAR filter, at the LOD worked out here: the
       * taps are txl's, so the LOD passes below have nothing left to do on
       * those units (their bias and clamps were folded in above) */
      if (so->plane) {
         struct plane_filter_data pd = {
            so->plane,        so->plane_mag, so->plane_min, so->plane_mip,
            so->plane_mipped, so->plane_half, so->npot,
            so->wrap_rep,     so->wrap_mir,   so->wrap_r_rep, so->wrap_r_mir,
            screen->core->host_tiled, so->plane & srgb};

         /* an sRGB unit's taps (sgx_tex_srgb_levels): NEAREST from the TPU
          * when they are every sample of it */
         so->srgb_near |= so->plane & srgb & ~plane_untaken(nir, &pd);
         nir_foreach_function_impl (impl, nir)
            lower_plane_filter(impl, &pd);
         /* the plane filter takes every sample of those units (a volume's
          * too, with its levels' states where npot_state addresses them);
          * the lower_lod_ctl / npot_levels pass has nothing left to do */
         lod_ctl &= ~(so->plane & BITFIELD_MASK(SGX_K_LOD_UNITS));
         dep_mip &= ~so->plane;
      }
      /* (a USSE2 program's border state is its draw's, sgx544_border) */
      const struct sgx_usse2_spec *bspec = opts.usse2 && !vertex ? &ctx->usse2_spec : NULL;

      if (bspec ? bspec->border : so->border) {
         /* (compile_shader's fs_mediump, below) */
         struct border_data bd = {
            .border = bspec ? bspec->border : so->border,
            .border_lin = bspec ? bspec->border_lin : so->border_lin,
            .border_zero = bspec ? 0 : so->border_zero,
            .gl_clamp = bspec ? 0 : so->gl_clamp,
            .spec = bspec,
            .mediump = opts.f16 && !vertex && !screen->core->host_tiled &&
                   nir->info.name && !strcmp(nir->info.name, "ff-fs") &&
                   !(sgx_drv_debug & SGX_DEBUG_NO_FF_MEDIUMP)};

         NIR_PASS(_, nir, nir_shader_instructions_pass, lower_border,
                  nir_metadata_control_flow, &bd);
      }
      if (so->wrap_rep | so->wrap_mir)
         NIR_PASS(_, nir, nir_shader_instructions_pass, lower_word32_wrap,
                  nir_metadata_control_flow, so);
      if (!sgx_tex3d())
         NIR_PASS(_, nir, nir_shader_instructions_pass, lower_tex_3d,
                  nir_metadata_control_flow, NULL);
      if (opts.usse2)
         NIR_PASS(_, nir, sgx_lower_slices, ctx->usse2_spec.slices, SGX_SPEC_TEX_UNITS);
      NIR_PASS(_, nir, nir_lower_tex, &tex);
      /* after it: the swizzle's uses of the texel become the decoded one's,
       * its 0 and 1 stay GL's */
      if (so->snorm)
         NIR_PASS(_, nir, nir_shader_instructions_pass, lower_snorm_texel,
                  nir_metadata_control_flow, &so->snorm);
   }
   /* the ES2 magnification rule at a level-0 explicit LOD (lower_es2_mag);
    * before lower_lod_ctl, whose clamps keep their own meaning */
   /* (a USSE2 program's, from its specialization: sgx_usse2_spec.es2_mag) */
   if (opts.usse2 && vertex)
      es2_mag |= ctx->usse2_spec.es2_mag;
   if (es2_mag && vertex)
      NIR_PASS(_, nir, nir_shader_tex_pass, lower_es2_mag,
               nir_metadata_control_flow, &es2_mag);
   /* texelFetch on the units whose levels the program picks */
   if (so->npot && opts.native_integers)
      NIR_PASS(_, nir, lower_fetch_levels, so);
   /* a sampler's LOD bias and clamps, and on the other units the dependent
    * samples' LOD from derivatives */
   if (opts.usse2) {
      /* (a USSE2 program's are its draw's: spec_lod_ctl) */
      const struct sgx_usse2_spec *spec = &ctx->usse2_spec;
      struct lod_ctl_data lcd = {spec->lod_ctl, spec->ofs, spec->ofs_lin, so, spec->level_reads};

      if (lcd.lod_ctl) {
         nir_divergence_analysis(nir);
         NIR_PASS(_, nir, nir_shader_tex_pass, lower_lod_ctl, nir_metadata_control_flow, &lcd);
      }
   } else if (lod_ctl) {
      struct lod_ctl_data lcd = {lod_ctl, so->ofs, so->ofs_lin, so, NULL};

      nir_divergence_analysis(nir);
      NIR_PASS(_, nir, nir_shader_tex_pass, lower_lod_ctl,
               nir_metadata_control_flow, &lcd);
   }
   /* seamless cube units (lower_seamless_cube), with the integer level
    * count it clamps the LOD to */
   /* (a USSE2 program's are its draw's, sgx_seamless_unit: on the float path too, its levels and
    * sizes the draw's immediates, fold_tex_sizes) */
   const uint32_t seam_units = opts.usse2 ? ctx->usse2_spec.seamless : so->seamless;
   if (seam_units && (opts.native_integers || opts.usse2)) {
      /* (an NPOT unit's levels are npot_levels') */
      struct seamless_data sd = {seam_units & ~so->npot,
                                 opts.usse2 ? ctx->usse2_spec.seam_filt : so->seam_filt,
                                 so->npot_cube, so->seam_base, lod_ctl,
                                 screen->core->usse == SGX_USSE2};

      if (!vertex)
         nir_divergence_analysis(nir);
      struct seam544_data sd544 = {&sd, &ctx->usse2_spec, opts.native_integers};

      nir_foreach_function_impl (impl, nir) {
         if (opts.usse2)
            lower_seamless_cubes544(impl, &sd544);
         else
            lower_seamless_cubes(impl, &sd);
      }
      dep_mip &= ~so->seamless;
   }
   /* the NPOT cubes' taps, each a read of its level's atlas */
   if (so->npot_cube && opts.native_integers && !vertex) {
      NIR_PASS(_, nir, nir_shader_tex_pass, sgx_lower_npot_cube,
               nir_metadata_control_flow, (void *)so);
   } else if (so->npot_cube && !vertex && screen->core->host_tiled) {
      NIR_PASS(_, nir, nir_shader_tex_pass, lower_npot_cube_ht,
               nir_metadata_control_flow, (void *)so);
   }
   dep_mip &= ~lod_ctl;
   if (dep_mip && !vertex) {
      nir_lower_tex_options txd = {.lower_txd_cb = sgx_txd_lowered,
                                   .lower_txd_clamp = true};

      struct dep_lod_data d = {
         dep_mip,
         so->r32x4 | so->r32x2 | so->f16x2 | (so->srgb16 & ~so->n16_pds),
         so->no_pds_samples};

      nir_divergence_analysis(nir);
      NIR_PASS(_, nir, nir_shader_tex_pass, lower_dep_lod,
               nir_metadata_control_flow, &d);
      /* (sgx_lower_tex lowers the others with native integers) */
      if (!opts.native_integers)
         NIR_PASS(_, nir, nir_lower_tex, &txd);
   }
   /* a projective read on a USSE2 core: the coordinate divided in the shader (so a dependent read),
    * with or without the native integers the rest of the texture lowering needs */
   if (opts.usse2) {
      nir_lower_tex_options txp = {.lower_txp = ~0u};

      NIR_PASS(_, nir, nir_lower_tex, &txp);
   }
   /* textureGrad, the Offset variants and texelFetch as smp can do them;
    * the sizes they ask for are lower_txs's */
   if (opts.native_integers) {
      NIR_PASS(_, nir, sgx_lower_tex, &opts);
      if (so->npot & (so->r32x4 | so->r32x2 | so->f16x2))
         NIR_PASS(_, nir, nir_shader_tex_pass, lower_plane_handle,
                  nir_metadata_control_flow, NULL);
      /* (after it: a texelFetch of an array is a txl at the texel's center
       * by then, its layer the coordinate's z).  In the vertex stage too,
       * where a layer that differs between vertices goes through the
       * instance slots (the SGX545's: the compiler's group_k below) */
      struct tex_array_data tad = {so, !screen->core->host_tiled,
                                   opts.usse2 ? &ctx->usse2_spec : NULL};

      nir_divergence_analysis(nir);
      NIR_PASS(_, nir, nir_shader_tex_pass, lower_tex_array,
               nir_metadata_control_flow, &tad);
      NIR_PASS(_, nir, lower_tex_state_room, so->state_spill);
   }
   /* (after it: an array's layer is in the sample's state by then) */
   if (opts.usse2)
      NIR_PASS(_, nir, sgx_lower_level_reads, ctx->usse2_spec.level_reads, SGX_SPEC_TEX_UNITS);
   /* (and after that: each of its reads split by plane) */
   if (opts.usse2)
      NIR_PASS(_, nir, lower_tex_halves, &ctx->usse2_spec);
   /* a shadow compare is the sampler's: the sample marked SGX_TEX_PCF (the
    * compiler's .pcf), its reference clamped where GL clamps it, the view's
    * swizzle on the result; then a LINEAR sampler's four taps.  After
    * lower_tex_array: a 2D array's sample is a 2D one by now, its layer in
    * the state, so its coordinate is (s, t) and the reference follows. */
   if (shadow && !screen->core->host_tiled) {
      /* (a program with a cube map's shadow sample keeps the shader's
       * compare: smp's 3D form with a reference is unmeasured, and the
       * compiler refuses an unlowered shadow sample, so the base's path --
       * every shadow sample as a plain sample plus its compare -- is what
       * draws those cases) */
      if (has_cube_shadow(nir)) {
         lower_shadow_in_shader(nir, compare, swz, ref_clamp, false);
      } else {
         NIR_PASS(_, nir, nir_shader_tex_pass, lower_shadow_sample,
                  nir_metadata_control_flow, &ref_clamp);
         /* (the taps clone the marked sample; the view's swizzle then goes on
          * their mix) */
         if (shadow_lin || so->shadow_lin_mag) {
            struct shadow_filter_data sf = {shadow_lin, so->shadow_lin_mag,
                                            so->shadow_mip, so->shadow_mip_lin};

            NIR_PASS(_, nir, nir_shader_tex_pass, lower_shadow_filter,
                     nir_metadata_control_flow, &sf);
         }
         if (so->border) {
            struct shadow_border_data sbd = {so->border, compare};

            NIR_PASS(_, nir, nir_shader_tex_pass, lower_shadow_border,
                     nir_metadata_control_flow, &sbd);
         }
         NIR_PASS(_, nir, nir_shader_tex_pass, lower_shadow_swizzle,
                  nir_metadata_control_flow, so);
      }
   }
   /* (a vertex program's sizes from its own units, fill_consts) */
   NIR_PASS(_, nir, nir_shader_instructions_pass, lower_txs,
            nir_metadata_control_flow, &opts.native_integers);
   if (opts.usse2)
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, fold_tex_consts, nir_metadata_control_flow,
               (void *)&ctx->usse2_spec);
   if (vertex) {
      struct vertex_id_data vid = {.ints = opts.native_integers};
      bool instance_id = false;

      if (opts.usse2)
         NIR_PASS(instance_id, nir, nir_shader_intrinsics_pass, lower_instance_id_input,
                  nir_metadata_control_flow, &vid);
      else
         NIR_PASS(instance_id, nir, nir_shader_intrinsics_pass, lower_instance_id,
                  nir_metadata_control_flow, &opts.native_integers);
      so->reads_instance_id |= instance_id;
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, lower_vertex_id,
               nir_metadata_control_flow, &vid);
      so->vertex_id_slot = vid.var ? vid.var->data.driver_location + 1 : 0;
      so->instance_id_slot544 = vid.instance ? vid.instance->data.driver_location + 1 : 0;
      so->vertex_id_int = vid.ints;
      /* (after gl_VertexID's: the draw finds that one where the shader
       * compiled with no fragment shader had it) */
      nir_variable *pid =
         so->gs_copy ? NULL : add_primitive_id(nir, fs_vary, vid.ints);

      so->prim_id_slot = pid ? pid->data.driver_location + 1 : 0;
      so->prim_id_int = vid.ints;
   }
   if (opts.usse2) {
      struct tex_sizes_data sd = {.spec = &ctx->usse2_spec};

      NIR_PASS(_, nir, nir_shader_intrinsics_pass, fold_tex_sizes, nir_metadata_control_flow, &sd);
      so->size_units544 = sd.units | shadow_seam_sizes;
   }
   NIR_PASS(_, nir, nir_opt_dce);
   if (opts.usse2 && !vertex) {
      /* GL_COORD_REPLACE: the texture coordinate sets the point coordinate stands in for */
      if (ctx->usse2_spec.point_replace) {
         NIR_PASS(_, nir, nir_lower_texcoord_replace, ctx->usse2_spec.point_replace, false, false);
         NIR_PASS(_, nir, nir_opt_constant_folding);
         NIR_PASS(_, nir, nir_opt_algebraic);
         NIR_PASS(_, nir, nir_opt_dce);
      }
      so->point_coord544 = lower_point_coord_fs(nir, ctx->usse2_spec.point_lower_left);
      if (sgx_lower_clip_fs(nir, ctx->usse2_spec.clip_planes))
         move_clip_distances(nir, nir_var_shader_in);
      if (ctx->usse2_spec.stipple)
         sgx_lower_stipple_fs(nir, ctx->usse2_spec.stipple_rows);
      so->line_stipple544 = ctx->usse2_spec.line_stipple &&
                            lower_line_stipple_fs(nir, ctx->usse2_spec.line_stipple);
   } else if (opts.usse2) {
      if (ctx->usse2_spec.point_coord)
         lower_point_coord_vs(nir, ctx->usse2_spec.point_vp, screen->core->point_size_max);
      so->line_start_slot544 =
         ctx->usse2_spec.line_start ? lower_line_start_vs(nir, ctx->usse2_spec.point_vp) : 0;
      if (ctx->usse2_spec.halfz)
         add_halfz_distance(nir);
      /* (left as they are, they are refused: usse2_unsupported) */
      move_clip_distances(nir, nir_var_shader_out);
   }
   /* varying sums: the fragment program decides which two varyings it reads only as their sum
    * (sgx_vary_sum.c), and its layout carries them to the vertex program, which writes the sum */
   struct sgx_vary_sum sums[SGX_MAX_VARY_SUMS];
   unsigned n_sum = 0;
   /* ARB_depth_clamp: the depth through a varying of its own */
   if (so->dclamp) {
      if (vertex)
         lower_dclamp_vs(nir, so->dclamp == 2);
      else
         lower_dclamp_fs(nir);
   }
   if (vertex)
      sgx_nir_apply_varying_sums(nir, fs_vary);
   else if (!screen->core->host_tiled && screen->core->usse == SGX_USSE2)
      n_sum = sgx_nir_fold_varying_sums_u(nir, sums, ARRAY_SIZE(sums), sgx_vary_sum_mode_env(),
                                          ctx->usse2_spec.vs_uniforms);
   if (vertex) {
      memset(so->flat_copy, 0, sizeof(so->flat_copy));
      so->flat_inputs = flat_only_inputs(nir, fs_vary);
      if (!so->flat_inputs && fs_vary && !screen->core->host_tiled &&
          !(sgx_drv_debug & SGX_DEBUG_NO_FLAT_MIXED))
         so->flat_inputs =
            copy_flat_inputs(nir, fs_vary, so, vtx_fmt ? opts.vtx_fmt : NULL);
      /* a line draw's clamp knowing its line's other end where the program
       * takes it (copy_line_inputs), else a vertex alone (lower_line_clamp):
       * not with flat copies, which come from the provoking vertex */
      so->line_ends = false;
      if ((pos_epi & SGX_POS_LINE_ENDS) && !so->flat_inputs &&
          (so->flat_inputs = copy_line_inputs(nir, so, vtx_fmt ? opts.vtx_fmt : NULL,
                                              SGX_K_LINE))) {
         so->line_ends = true;
         opts.line_clamp = 0;
      }
   }
   remap_legacy_varyings(nir, fs_vary);
   demote_sample_noperspective(nir);
   if (getenv(DEP_CLAMP_ENV) && nir->info.stage == MESA_SHADER_FRAGMENT)
      nir_shader_instructions_pass(nir, clamp_dep_coord, nir_metadata_control_flow, NULL);
   /* A scalar flat int read into a highp uint keeps two exact rows: that is
    * a layout decision, made here from the fragment consumer.  The NaN guard
    * is not: it runs in the VS, where the float origin is still known. */
   if (!vertex && !screen->core->host_tiled)
      mark_bitcast_varyings(nir);
   if (vertex && !screen->core->host_tiled)
      sgx_nir_sanitize_nan_varyings(nir);
   /* (names the variables the way the list does) */
   /* (no color set on a host-tiled core: its draw makes a set flat) */
   assign_varyings(nir, &vary, false, !screen->core->host_tiled,
                   screen->core->host_tiled || nir->info.separate_shader,
                   screen->core->usse == SGX_USSE2,
                   screen->core->usse != SGX_USSE2 && !screen->core->host_tiled,
                   screen->core->usse == SGX_USSE2 && sgx_vary_mem(screen->core));
   vary.n_sum = n_sum;
   memcpy(vary.sum, sums, n_sum * sizeof(sums[0]));
   bool sprite = fs_vary && fs_vary->point_size;
   if (fs_vary) {
      bool psize = vary.point_size;

      vary = *fs_vary;
      vary.point_size = sprite || psize;
      /* Interpolation is the fragment shader's to say: a TGSI vertex
       * shader's outputs (u_blitter's, st's) carry none, and one left
       * perspective under a noperspective input never wrote the w the
       * fragment shader divides by, so every pixel read the same texel (a
       * blit from an FBO to the window one color: OpenArena's
       * renderer_opengl2, issue #5) */
      nir_foreach_shader_out_variable (var, nir) {
         for (unsigned i = 0; var->name && i < fs_vary->n; i++)
            if (fs_vary->v[i].noperspective &&
                !strcmp(var->name, fs_vary->v[i].name))
               var->data.interpolation = INTERP_MODE_NOPERSPECTIVE;
      }
      /* an integer's width is the fragment layout's: two rows, or one
       * F32 dword (lowp/mediump narrowed when the sets ran out) */
      nir_foreach_shader_out_variable (var, nir) {
         if (!glsl_base_type_is_integer(
                glsl_get_base_type(glsl_without_array(var->type))))
            continue;
         for (unsigned i = 0; var->name && i < fs_vary->n; i++) {
            if (strcmp(var->name, fs_vary->v[i].name) || fs_vary->v[i].mem)
               continue;
            if (fs_vary->v[i].split)
               var->data.precision = GLSL_PRECISION_HIGH;
            else if (!sgx_narrow_precision(var->data.precision))
               var->data.precision = GLSL_PRECISION_MEDIUM;
         }
      }
   }
   so->reads_pointcoord =
      nir->info.stage == MESA_SHADER_FRAGMENT && vary.point_size;
   if (!so->vary)
      so->vary = MALLOC_STRUCT(sgx_varyings);
   if (so->vary)
      *so->vary = fs_vary ? *fs_vary : vary;
   struct sgx_layout layout = {layout_place, layout_first_free, nir};

   /* gl_FrontFacing against the winding gallium calls front, sgx_draw.c writes
    * it */
   opts.front_sa = SGX_SA_FRONT;

   opts.layout = &layout;
   if (vertex) {
      /* a matrix attribute arrives as a variable per column, all with the
       * matrix's name: name the later columns apart so each one gets its own
       * slot */
      nir_foreach_shader_in_variable (var, nir) {
         nir_foreach_shader_in_variable (prev, nir) {
            if (prev == var)
               break;
            if (var->name && prev->name && !strcmp(var->name, prev->name)) {
               /* (a variable isn't a ralloc context: nir_variable_create
                * takes it from the shader's gc allocator; set_namef frees
                * the old name first, so it's copied out) */
               char name[256];

               snprintf(name, sizeof(name), "%s", var->name);
               nir_variable_set_namef(nir, var, "%s#%d", name,
                                      var->data.driver_location);
               break;
            }
         }
      }
      /* (from scratch: a recompile of this variant adds the slot again) */
      so->n_attribs = 0;
      nir_foreach_shader_in_variable (var, nir) {
         if (var->name)
            so->n_attribs = MAX2(
               so->n_attribs, var->data.driver_location +
                                 glsl_count_attribute_slots(var->type, true));
      }
      if (!setup_xfb(nir, &opts, so)) {
         if (!quiet)
            fprintf(stderr, "sgx: vertex shader: more transform feedback "
                            "components than the capture holds\n");
         ralloc_free(nir);
         return false;
      }
      /* varyings in memory: the spill input in the slot after the rest
       * (gathered vertices only, so past the 16 elements as xfb's is) */
      so->spill_slot = 0;
      if (vary.mem_dwords) {
         if (so->n_attribs >= (screen->core->usse == SGX_USSE2 ? PIPE_MAX_ATTRIBS : 18)) {
            fprintf(stderr, "sgx: vertex shader: no attribute slot left for "
                            "the varyings past the sets\n");
            ralloc_free(nir);
            return false;
         }
         opts.spill_k = SGX_K_SPILL;
         opts.spill_slot_pa = 4 * so->n_attribs;
         so->spill_slot = ++so->n_attribs;
      }
   } else if (vary.mem_dwords) {
      opts.spill_k = SGX_K_SPILL;
      if (screen->core->usse == SGX_USSE2) {
         if (!sgx544_vary_mem_get(ctx)) {
            ralloc_free(nir);
            return false;
         }
         opts.vary_mem_va = ctx->vary_mem544.bo.va;
         opts.vary_mem_corners = ctx->usse2_spec.vary_corners ? ctx->usse2_spec.vary_corners
                                                              : SGX2_VARY_MEM_CORNERS_MAX;
      }
   }
   if (!quiet && (sgx_drv_debug & SGX_DEBUG_NIR))
      nir_print_shader(nir, stderr);
   /* a discarding fragment program in two phases, as the DDK runs its
    * alpha-tested ones: the test before the visibility feedback, the color
    * after it for the pixels that pass (out->code1); the compiler decides */
   opts.split_phases = !vertex && !(sgx_drv_debug & SGX_DEBUG_NO_PHASE_SPLIT);
   if (vertex) {
      fill_clip_dist0(nir);
      /* (a [0,1] clip depth: z >= 0 as a plane of its own) */
      if (so->clip_halfz)
         add_halfz_clip_plane(nir);
   }
   /* MRT: this variant's color buffer's output as output 0 */
   if (!vertex && so->rt_target)
      remap_outputs(nir, so->rt_target - 1);
   if (!vertex && so->no_discard)
      drop_discards(nir);
   /* the sample coverage's dither (lower_coverage), this variant's */
   if (!vertex && cov)
      lower_coverage(nir, 0);
   else if (!vertex && opts.usse2 && ctx->usse2_spec.coverage)
      lower_coverage(nir, ctx->usse2_spec.coverage);
   /* an integer color buffer: output 0 packed for it, as one word */
   if (!vertex && so->rt_int) {
      unsigned kind = so->rt_int;

      if (pack_int_outputs(nir, kind, so)) {
         opts.rt_packed = 1;
         opts.rt_half = so->rt_half;
         so->reads_tile = so->rt_blend.blend_enable && kind >= 2;
      }
      if (!quiet && (sgx_drv_debug & SGX_DEBUG_NIR)) {
         fprintf(stderr, "sgx: after pack_int_outputs (kind %u):\n", kind);
         nir_print_shader(nir, stderr);
      }
   }
   /* USSE2, a target of 32-bit words (sgx544_rt_words): output 0 as the channel's word, which
    * the backend hands over as it is */
   bool program_blends544 = false;

   if (!vertex && !so->rt_int && screen->core->usse == SGX_USSE2 && ctx->usse2_spec.rt_pack) {
      if (!sgx544_rt_pack_packing(ctx->usse2_spec.rt_pack)) {
         if (pack_int_outputs(nir, ctx->usse2_spec.rt_pack, so))
            opts.rt_packed = 1;
      } else if (lower_packed_output544(nir, &ctx->usse2_spec)) {
         opts.rt_packed = 1;
         program_blends544 = true;
      }
   }
   /* USSE2, an sRGB 8888 target: the color encoded, then packed as any; blended, the blend is
    * the program's, in linear (lower_srgb_blend544), and the epilogue takes its color as it is */
   if (!vertex && screen->core->usse == SGX_USSE2 && ctx->usse2_spec.rt_srgb) {
      if (srgb544_blends(&ctx->usse2_spec.blend))
         program_blends544 = lower_srgb_blend544(nir, &ctx->usse2_spec.blend);
      else
         lower_srgb_output(nir, so, false);
   }
   /* a program that reads the tile's color (caps fbfetch: st's lowering of an advanced blend
    * equation, which blends in the program): the translucent pass has it in o0. With an advanced
    * equation st blends nothing else, and the epilogue takes the program's color as it is; with
    * another (the program's own blend then off), the epilogue's blend is that one */
   const bool fetches_tile544 = !vertex && screen->core->usse == SGX_USSE2 &&
                                nir->info.fs.uses_fbfetch_output && !program_blends544;
   if (!vertex && so->rt_565) {
      if (pack_565_outputs(nir))
         opts.rt_packed = 1;
      if (!quiet && (sgx_drv_debug & SGX_DEBUG_NIR)) {
         fprintf(stderr, "sgx: after pack_565_outputs:\n");
         nir_print_shader(nir, stderr);
      }
   }
   /* an sRGB color buffer: output 0 encoded, or blended and packed */
   if (!vertex && so->rt_srgb) {
      so->reads_tile = lower_srgb_output(nir, so, so->rt_srgb == 2) && so->rt_srgb == 2;
      if (so->reads_tile)
         opts.rt_packed = 1;
      if (!quiet && (sgx_drv_debug & SGX_DEBUG_NIR)) {
         fprintf(stderr, "sgx: after lower_srgb_output (%u):\n", so->rt_srgb);
         nir_print_shader(nir, stderr);
      }
   }
   /* a host-tiled core (the SGX530): its instruction subset, no F16, one
    * phase (sgx_compiler.h, ht_finish_fs) */
   /* a loop whose instances leave at different trips and that has no bound
    * runs until none of its group's four does, through SGX_K_GROUP's
    * memory (the instance slots are known on the SGX545 only) */
   if (opts.native_integers && !screen->core->host_tiled &&
       screen->core->usse != SGX_USSE2)
      opts.group_k = SGX_K_GROUP;
   if (screen->core->host_tiled) {
      opts.f16 = opts.fs_mediump = false;
      opts.f16_samples = opts.dep_f16_samples = false;
      opts.pds_samples_alone = false;
      opts.split_phases = false;
   }
   /* a USSE2 core (the SGX544): the compiler's USSE2 backend, with no F16
    * forms and one phase */
   if (screen->core->usse == SGX_USSE2) {
      opts.usse2 = true;
      /* a discard is the two-phase kill (usse2-isa.md "discard"); with SGX_DISCARD=0 its program
       * is refused. (It was off at first for a GPU page fault at 0x40 or 0x50 in glmark2's ideas
       * scene. That was the driver's: a program whose compile for the draw failed was drawn at the
       * next draw as it was first compiled, with texture state words of 0. usse2_specialize) */
      opts.no_discard = !sgx_usse2_discard_on();
      if (getenv(SGX_O1_PROBE_ENV)) {
         opts.o1_probe = true;
         opts.o1_probe_value = (uint32_t)strtoul(getenv(SGX_O1_PROBE_ENV), NULL, 16);
      }
      if (sgxws_bo_valid(&ctx->vs_probe_bo)) {
         opts.vs_probe = vs_probe_mode();
         opts.vs_probe_va = ctx->vs_probe_bo.va + VS_PROBE_DST_BYTES;
         opts.vs_probe_src_va = ctx->vs_probe_bo.va + VS_PROBE_SRC_BYTES;
      }
      /* the draw's uniform values as immediates (usse2_spec) */
      opts.uniform_immediates = true;
      opts.uniform_values = ctx->usse2_spec.values;
      opts.uniform_dwords = ctx->usse2_spec.n_values;
      opts.no_uniform_fold = ctx->usse2_spec.no_uniform_fold;
      opts.uniform_distinct = ctx->usse2_spec.uniform_distinct;
      /* (made again for other values: what the first such compile chose, not the choice again) */
      if (opts.uniform_values)
         opts.remat = so->spec.remat[opts.no_uniform_fold];
      /* a compositor's colors the cheap way (sgx_compile_options.cheap_color): an RGBX
       * texel ORed with the alpha byte, a solid color packed here; SGX_CHEAP_COLOR=0 packs
       * them in the shader as before */
      opts.cheap_color = !getenv("SGX_CHEAP_COLOR") || atoi(getenv("SGX_CHEAP_COLOR")) != 0;
      /* the PDS samples a plain read beside the dependent ones, merged into the last iteration's
       * DOUTI (sgx_compiler.h pds_sample_merge; sgx544_primary_merged) */
      opts.pds_sample_merge = nir->info.stage == MESA_SHADER_FRAGMENT &&
                              (!getenv(SGX_PDS_MERGE_ENV) || atoi(getenv(SGX_PDS_MERGE_ENV)) != 0);
      /* and a second plain read beside one F32 varying (sgx_compiler.h pds_two_samples;
       * sgx544_primary_sampled); SGX_PDS_TWO=0 leaves it dependent */
      opts.pds_two_samples = opts.pds_sample_merge &&
                             (!getenv(SGX_PDS_TWO_ENV) || atoi(getenv(SGX_PDS_TWO_ENV)) != 0);
      /* the pixel program's literals, and its uniform-only expressions worked out once a draw,
       * are sa values of the draw's secondary, read from bank 3 by the pair classes (sgx_compiler.h
       * sec_sa, hoist_uniforms; SGX_COMPILER_DEBUG=nosecsa or nohoist turns them off) */
      opts.sec_sa = opts.hoist_uniforms = nir->info.stage == MESA_SHADER_FRAGMENT;
      /* its secondary can write up to SGXWS_544_SA_MAX of them (sgx_compiler.h sec_sa_wide), in
       * sa0-sa31; salit takes them all (SGX_SEC_SA_WIDE=n: n, 0 the narrow SGX_SEC_SA_MAX). The
       * failures past 16 of superopt4 were a secondary past its PDS data (more than 23 values) and
       * literals in sa32 and up (superopt5 2026-12-28) */
      opts.sec_sa_wide = !opts.sec_sa                   ? 0
                         : getenv(SGX_SEC_SA_WIDE_ENV) ? (unsigned)atoi(getenv(SGX_SEC_SA_WIDE_ENV))
                                                       : SGX_SEC_SA_WIDE_DEFAULT;
      /* a fragment program past its window spills pairs to the context's scratch, its base
       * written by the draw's secondary (docs/porting/sgx2-spilling.md); SGX_SPILL=0: not,
       * the program refused as before. Vertex programs don't spill: their window takes far
       * more temporaries (64 registers) and the vertex task has no scratch wiring yet */
      opts.spill = nir->info.stage == MESA_SHADER_FRAGMENT &&
                   (!getenv("SGX_SPILL") || atoi(getenv("SGX_SPILL")) != 0);
      /* SGX_SPILL_MODE=a SGX_SPILL_KEY="g:shift,...": the `a`-mode debug form, keyed (e.g.
       * 23:9,24:4,18:0,45:0) */
      if (opts.spill && spill_mode_a_key())
         spill_key_parse(&opts);
      /* the pixel window: the field's 96 registers; SGX_FS_WINDOW_MAX=N a smaller one (e.g.
       * 28, as before b30-31), a fragment program spilling past it */
      if (getenv("SGX_FS_WINDOW_MAX"))
         opts.pixel_window_regs = MIN2((unsigned)atoi(getenv("SGX_FS_WINDOW_MAX")), SPILL_KNOB_REGS_MAX);
      /* a spilling program of one iterated set ran once the window's pixel control bits were
       * set, so it is no longer padded. A/B knobs: SGX_SPILL_PAD_ONE_SET=1 gives it a second
       * iteration as before (sgx2-spilling.md, "Tenth round"); SGX_SPILL_MIN_PA=N pads its pa
       * to N with a second iteration; SGX_SPILL_MAX_TEMPS=N spills until its temporaries are
       * at most N */
      opts.spill_pad_one_set = opts.spill && getenv("SGX_SPILL_PAD_ONE_SET") &&
                               atoi(getenv("SGX_SPILL_PAD_ONE_SET")) != 0;
      if (opts.spill && getenv("SGX_SPILL_MIN_PA"))
         opts.spill_min_pa = MIN2((unsigned)atoi(getenv("SGX_SPILL_MIN_PA")), SPILL_KNOB_REGS_MAX);
      if (opts.spill && getenv("SGX_SPILL_MAX_TEMPS"))
         opts.spill_max_temps = MIN2((unsigned)atoi(getenv("SGX_SPILL_MAX_TEMPS")), SPILL_KNOB_REGS_MAX);
      /* (no words at all: a trial program, made again for the draw's textures) */
      if (ctx->usse2_spec.specialized) {
         const char *cc = getenv("SGX_DEP_COORD"); /* "u,v": the probe, a constant coordinate */
         float cu, cv;

         const char *sx = getenv("SGX_DEP_SMP_XOR"); /* hex: bits flipped in the smp words */

         /* on unless SGX_DEP_PA0=0 */
         /* every 2D read dependent, wrapped in the shader (the wrap tests' probe) */
         opts.dep_force = getenv("SGX_DEP_FORCE") && atoi(getenv("SGX_DEP_FORCE")) != 0;
         if (getenv("SGX_DEP_RAW")) {
            opts.dep_raw_on = true;
            opts.dep_raw_k = (unsigned)atoi(getenv("SGX_DEP_RAW"));
         }
         if (getenv("SGX_DEP_SMP_MASK"))
            opts.dep_smp_mask = (unsigned)strtoul(getenv("SGX_DEP_SMP_MASK"), NULL, 0);
         if (getenv("SGX_DEP_RAW_WDF"))
            opts.dep_wdf_or = strtoull(getenv("SGX_DEP_RAW_WDF"), NULL, 16);
         opts.dep_texf32 = getenv("SGX_DEP_TEXF32") && atoi(getenv("SGX_DEP_TEXF32")) != 0;
         if (getenv("SGX_DEP_U8_MAP") && strlen(getenv("SGX_DEP_U8_MAP")) == 4) /* e.g. 0123, 2103 */
            memcpy(opts.dep_u8_map, getenv("SGX_DEP_U8_MAP"), 4);
         opts.dep_wrap_off = getenv("SGX_DEP_WRAP") && atoi(getenv("SGX_DEP_WRAP")) == 0;
         opts.dep_pa0 = !getenv("SGX_DEP_PA0") || atoi(getenv("SGX_DEP_PA0")) != 0;
         if (getenv(SGX_DEP_COLOR_PA_ENV))
            opts.dep_color_pa1 = (unsigned)atoi(getenv(SGX_DEP_COLOR_PA_ENV)) + 1;
         if (getenv(SGX_DEP_COLOR_NOPS_ENV))
            opts.dep_color_nops = (unsigned)atoi(getenv(SGX_DEP_COLOR_NOPS_ENV));
         if (getenv(SGX_DEP_COLOR_ALSO_PA_ENV))
            opts.dep_color_also_pa1 = (unsigned)atoi(getenv(SGX_DEP_COLOR_ALSO_PA_ENV)) + 1;
         if (getenv(SGX_DEP_COLOR_ALSO_AT_ENV))
            opts.dep_color_also_at = (unsigned)atoi(getenv(SGX_DEP_COLOR_ALSO_AT_ENV));
         opts.cube_smp_even = getenv(SGX_CUBE_SMP_EVEN_ENV) && atoi(getenv(SGX_CUBE_SMP_EVEN_ENV)) != 0;
         /* the state words go to sa through the draw's secondary program unless SGX_DEP_STATE_SA=0
          * (then four limms into temporaries, the old form, kept for A/B runs) */
         opts.dep_state_sa = !getenv("SGX_DEP_STATE_SA") || atoi(getenv("SGX_DEP_STATE_SA")) != 0;
         opts.dep_state_sa_base = getenv("SGX_DEP_SA_BASE") ? (unsigned)atoi(getenv("SGX_DEP_SA_BASE")) : 0;
         /* the state limms first, so the quad is not the coordinate arithmetic's registers (the
          * right column of the 2-core run sampled correctly with it; SGX_DEP_VARIANT=0 is the
          * old order) */
         opts.dep_variant = SGX_DEP_VARIANT_STATE_FIRST;
         if (getenv("SGX_DEP_STATE_REG"))
            opts.dep_state_reg = (unsigned)atoi(getenv("SGX_DEP_STATE_REG"));
         if (getenv(SGX_DEP_TEMPS_REG_ENV))
            opts.dep_temps_reg = (unsigned)atoi(getenv(SGX_DEP_TEMPS_REG_ENV));
         if (getenv("SGX_DEP_STATE_PA")) {
            opts.dep_state_in_pa = true;
            opts.dep_state_pa = (unsigned)atoi(getenv("SGX_DEP_STATE_PA"));
         }
         if (getenv("SGX_DEP_VARIANT"))
            opts.dep_variant = (unsigned)strtoul(getenv("SGX_DEP_VARIANT"), NULL, 16);
         if (sx)
            opts.dep_smp_xor = strtoull(sx, NULL, 16);
         if (cc && sscanf(cc, "%f,%f", &cu, &cv) == 2) {
            opts.dep_coord_const = true;
            opts.dep_coord_const_val[0] = cu;
            opts.dep_coord_const_val[1] = cv;
         }
         opts.dep_tex_mask = ctx->usse2_spec.tex_mask;
         opts.dep_tex_words = (const uint32_t(*)[SGX_DEP_TEX_WORDS])ctx->usse2_spec.tex;
         opts.level_reads = ctx->usse2_spec.level_reads;
      }
      opts.f16 = opts.fs_mediump = false;
      opts.f16_samples = opts.dep_f16_samples = false;
      opts.pds_samples_alone = false;
      opts.split_phases = false;
      if (nir->info.stage == MESA_SHADER_FRAGMENT) {
         opts.blend = ctx->usse2_spec.blend;
         opts.discard_keeps_tile = ctx->usse2_spec.discard_keeps_tile;
         if (fetches_tile544 && !opts.blend.enable) {
            opts.blend.enable = true;
            opts.blend.rgb_func = opts.blend.alpha_func = SGX2_BLEND_FUNC_ADD;
            opts.blend.rgb_src = opts.blend.alpha_src = SGX2_BLEND_FACTOR_ONE;
            opts.blend.rgb_dst = opts.blend.alpha_dst = SGX2_BLEND_FACTOR_ZERO;
            opts.blend.color = 0;
         }
         if (program_blends544) {
            /* the program blended (lower_srgb_blend544, lower_packed_output544): the epilogue
             * keeps its color, still in the translucent pass that has the tile in o0 */
            if (opts.rt_packed)
               opts.blend.keep = 0; /* (nor are a packed texel's channels bytes) */

            opts.blend.rgb_func = opts.blend.alpha_func = SGX2_BLEND_FUNC_ADD;
            opts.blend.rgb_src = opts.blend.alpha_src = SGX2_BLEND_FACTOR_ONE;
            opts.blend.rgb_dst = opts.blend.alpha_dst = SGX2_BLEND_FACTOR_ZERO;
            opts.blend.color = 0;
         }
      }
      opts.tex_float = ctx->usse2_spec.tex_float;
      for (unsigned u = 0; u < SGX_SPEC_TEX_UNITS; u++)
         if (ctx->usse2_spec.int_texel[u] == SGX544_INT_TEXEL_W32)
            opts.tex_raw_words |= BITFIELD_BIT(u);
      opts.front_face_invert = ctx->usse2_spec.face_invert;
   }
   /* a texture's address is not the program's: it is compiled, and kept on disk, for textures at
    * address 0, and the draw's are written in below. (A program of the disk cache is then found
    * wherever the textures lie this time) */
   uint32_t tex_at_0[SGX_DEP_TEX_UNITS][SGX_DEP_TEX_WORDS];
   const uint32_t(*tex_words)[SGX_DEP_TEX_WORDS] = opts.dep_tex_words;
   const bool fill_bases = opts.usse2 && tex_words && !(sgx_drv_debug2 & SGX_DEBUG2_NO_BASE_PATCH);

   if (fill_bases) {
      STATIC_ASSERT(sizeof(tex_at_0) == sizeof(ctx->usse2_spec.tex));
      memcpy(tex_at_0, tex_words, sizeof(tex_at_0));
      for (unsigned u = 0; u < SGX_DEP_TEX_UNITS; u++)
         tex_at_0[u][SGX544_TEX_BASE_WORD] = 0;
      opts.dep_tex_words = (const uint32_t(*)[SGX_DEP_TEX_WORDS])tex_at_0;
   }
   /* (not for a program compiled again for each change of its values: a new entry each) */
   cache_key key;
   const bool cached = !so->spec.spec_given_up &&
                       sgx_disk_cache_key(screen->disk_cache, nir, &opts, &vary, key);
   const bool hit = cached && sgx_disk_cache_load(screen, key, out);

   if (!hit && sgx_compile(nir, &opts, &vary, out)) {
      if (!quiet && !so->umem_may_help)
         fprintf(stderr, "sgx: %s shader did not compile:\n%s\n",
                 vertex ? "vertex" : "fragment", out->log ? out->log : "");
      sgx_shader_free(out);
      ralloc_free(nir);
      return false;
   }
   if (cached && !hit)
      sgx_disk_cache_store(screen, key, out);
   if (opts.usse2 && opts.uniform_values)
      so->spec.remat[opts.no_uniform_fold] = out->remat;
   if (fill_bases && !tex_bases_fill(out, tex_words)) {
      if (!quiet)
         fprintf(stderr, "sgx: %s shader: a texture's address has no known place in its program\n",
                 vertex ? "vertex" : "fragment");
      sgx_shader_free(out);
      ralloc_free(nir);
      return false;
   }
   if (res) {
      res->ok = true;
      res->n_code = out->n_code;
      res->n_code1 = out->n_code1;
      res->words_hash =
         nicheck_hash_words(nicheck_hash_words(SGX_NICHECK_HASH_OFFSET,
                                               out->code, out->n_code),
                            out->code1, out->n_code1);
   }
   /* SGX_VARY_DUMP (a probe tool): the stage's varying layout and what the
    * program reads or writes of it */
   if (!quiet && opts.usse2 && getenv(SGX_VARY_DUMP_ENV)) {
      fprintf(stderr, "sgx vary: %s, %u varyings, color %d point_size %d\n",
              vertex ? "vertex" : "fragment", vary.n, vary.color, vary.point_size);
      for (unsigned i = 0; i < vary.n; i++)
         fprintf(stderr, "sgx vary:   %s set %u comp %u rows %u comps %u split %d\n",
                 vary.v[i].name, vary.v[i].set, vary.v[i].comp, vary.v[i].rows,
                 vary.v[i].comps, vary.v[i].split);
      fprintf(stderr, "sgx vary:   layout set_comps");
      for (unsigned k = 0; k < SGX_MAX_SETS; k++)
         fprintf(stderr, " %u", vary.set_comps[k]);
      fprintf(stderr, "\nsgx vary:   program set_comps");
      for (unsigned k = 0; k < SGX_MAX_SETS; k++)
         fprintf(stderr, " %u", out->set_comps[k]);
      fprintf(stderr, ", n_out_regs %u, %u iterations\n", out->n_out_regs, out->n_iters);
      for (unsigned k = 0; k < out->n_iters; k++)
         fprintf(stderr, "sgx vary:   iter %u: set %u comps %u pa %u regs %u f16 %u flat %u\n", k,
                 out->iters[k].set, out->iters[k].comps, out->iters[k].pa, out->iters[k].regs,
                 out->iters[k].f16, out->iters[k].flat);
   }
   if (!quiet && sgx_dump_code_dir()) {
      static unsigned seq;
      char path[512];
      FILE *fp;

      /* "hi lo" hex per instruction, as sgxc's .code (dis.py -x reads the
       * pairs) */
      snprintf(path, sizeof(path), "%s/%s-%u.code", sgx_dump_code_dir(),
               vertex ? "vs" : "fs", seq);
      if ((fp = fopen(path, "w"))) {
         for (unsigned i = 0; i < out->n_code; i++)
            fprintf(fp, "%08x %08x\n", (unsigned)(out->code[i] >> 32),
                    (unsigned)out->code[i]);
         fclose(fp);
      }
      /* a split program's phase 1, as sgxc -P names it */
      snprintf(path, sizeof(path), "%s/fs-%u.code1", sgx_dump_code_dir(), seq);
      if (out->n_code1 && (fp = fopen(path, "w"))) {
         for (unsigned i = 0; i < out->n_code1; i++)
            fprintf(fp, "%08x %08x\n", (unsigned)(out->code1[i] >> 32),
                    (unsigned)out->code1[i]);
         fclose(fp);
      }
      /* a USSE2 program's constant map, for tools/usc/usse_sim.py --compare: its sa base, then
       * "k sa format value" a constant, the secondary's own values as literals */
      snprintf(path, sizeof(path), "%s/%s-%u.code.consts", sgx_dump_code_dir(),
               vertex ? "vs" : "fs", seq);
      if (opts.usse2 && (fp = fopen(path, "w"))) {
         fprintf(fp, "base 0\n");
         for (unsigned i = 0; i < out->n_consts; i++)
            if (out->consts[i].slot != SGX_SLOT_NONE)
               fprintf(fp, "%u %u %u %u\n", out->consts[i].k, out->sa_base + out->consts[i].slot,
                       out->consts[i].fmt, out->consts[i].value);
         for (unsigned i = 0; i < out->n_sec_sa; i++)
            fprintf(fp, "%u %u %u %u\n", DUMP_LITERAL_K, out->sec_sa_reg[i], DUMP_FMT_LITERAL,
                    out->sec_sa[i]);
         fclose(fp);
      }
      seq++;
   }
   if (!upload) {
      if (res && opts.usse2 && usse2_unsupported(out, vertex))
         res->ok = false;
      sgx_shader_free(out);
      ralloc_free(nir);
      return true;
   }
   /* A USSE2 program (the SGX544): loaded as it is, its PDS programs and
    * TA state the winsys's (sgx_frame544_rec.c); read_program() reads USSE1
    * words, so not through it */
   if (opts.usse2) {
      bool ok = usse2_finish(ctx, so, out, vertex);

      if (res)
         res->ok = ok;
      sgx_shader_free(out);
      ralloc_free(nir);
      return ok;
   }
   /* phase 1 is straight-line (the compiler splits only such programs): no
    * branch offsets to move there */
   for (unsigned i = 0; i < out->n_blocks1; i++) {
      if (out->blocks1[i].kind == SGX_BLOCK_BRANCH) {
         info.why = "a branch in phase 1";
         out->n_code1 = 0;
         break;
      }
   }
   if (info.why || !read_program(out, so, &info)) {
      so->sa_overflow = info.why && !strcmp(info.why, "too many dependent texture states");
      fprintf(stderr, "sgx: %s shader: not handled yet (%s)\n",
              vertex ? "vertex" : "fragment", info.why);
      sgx_shader_free(out);
      ralloc_free(nir);
      return false;
   }
   so->px_cost = out->px_cost;

   {
      /* An instruction names an SA register in 7 bits: a program's constants
       * (from sa9, sa10 in a vertex program) and the texture state of its
       * dependent samples (after them) end at sa127.  Past it the numbers wrap,
       * onto registers the program never loaded, and the 3D locks up (piglit
       * glsl-uniform-interstage-limits).  The compiler moves constants that
       * don't fit to memory (mem_dwords), so this only catches a program
       * whose SA use still runs past (a guard, not drawn). */
      unsigned end = (vertex ? 10 : 9) + MAX2(so->const_dwords, out->sa_slots) +
                     4 * info.n_states;

      if (end > 128) {
         /* (compile_shader tries once more with state_spill first) */
         so->sa_overflow = true;
         if (so->state_spill)
            fprintf(
               stderr,
               "sgx: %s shader needs SA registers up to sa%u (sa127 is the last): not drawn\n",
               vertex ? "vertex" : "fragment", end - 1);
         sgx_shader_free(out);
         ralloc_free(nir);
         return false;
      }
   }

   uint32_t old_code = so->prog.code;

   memset(&so->prog, 0, sizeof(so->prog));
   simple_mtx_lock(&screen->lock);
   sgxws_code_free(ctx->hw, old_code);
   if (screen->core->host_tiled) {
      bool ok = ht_finish_fs(ctx, so, out, &info, &vary);

      so->uses_front_face = out->uses_front_face; /* (sa5, sgx_draw530.c) */

      simple_mtx_unlock(&screen->lock);
      if (sgx_drv_debug & SGX_DEBUG_NIR)
         fprintf(
            stderr,
            "sgx: compiled fragment shader for a host-tiled core: %u instructions, "
            "%u temps, %u pa, %u iterations, pixel size %u, %u SA words\n",
            out->n_code, out->n_temps, out->n_pa, so->ht_prog.n_iters,
            so->ht_prog.psize, so->ht_n_sa);
      so->kind = ok ? SGX_SHADER_COMPILED : SGX_SHADER_UNSUPPORTED;
      sgx_shader_free(out);
      ralloc_free(nir);
      return ok;
   }
   if (vertex) {
      unsigned dwords = 4, tsp[SGX_MAX_SETS] = {0};

      so->prog.vertex = true;
      if (info.n_deps) {
         /* vertex texture fetch: each texture state's 4 words in SA after
          * every register the program uses, as a fragment program's (the
          * draw writes them, sgx_draw.c), and the smps put in */
         unsigned sa[SGX_MAX_DEP_SAMPLES], n;
         uint64_t *code;

         so->const_dwords = MAX2(so->const_dwords, out->sa_slots);
         for (unsigned k = 0; k < info.n_states; k++)
            so->dep_sa[k] = 10 + so->const_dwords + 4 * k;
         for (unsigned j = 0; j < info.n_deps; j++) {
            unsigned k = info.deps[j].state;

            so->dep_sampler[k] = info.deps[j].sampler;
            so->dep_f16[k] = info.deps[j].f16;
            so->dep_fetch[k] = info.deps[j].fetch;
            so->dep_plane[k] = info.deps[j].plane;
            sa[j] = so->dep_sa[k];
         }
         so->n_deps = info.n_states;
         so->const_dwords += 4 * info.n_states;
         code = insert_samples(out->code, out->n_code, &info, sa, &n);
         so->prog.code =
            code ? sgxws_upload_vs(ctx->hw, code, n, out->n_temps) : 0;
         free(code);
      } else {
         so->prog.code =
            sgxws_upload_vs(ctx->hw, out->code, out->n_code, out->n_temps);
      }
      so->prog.in_dwords = so->prog.attr_dwords = 4 * MAX2(so->n_attribs, 1);
      for (unsigned s = 0; s < SGX_MAX_SETS; s++) {
         unsigned n = vary.set_comps[s];

         if (!n)
            continue;
         dwords += n;
         /* TSP word 0: 1, 2, 3, or 5 for 4 components (STATE.md section 3) */
         tsp[s] = n == 4 ? 5 : n;
      }
      STATIC_ASSERT(SGX_MAX_SETS == 10);
      sgx_pack(&so->prog.tsp_sizes, TA_STATE_TSP0, t0)
      {
         t0.set0 = tsp[0];
         t0.set1 = tsp[1];
         t0.set2 = tsp[2];
         t0.set3 = tsp[3];
         t0.set4 = tsp[4];
         t0.set5 = tsp[5];
         t0.set6 = tsp[6];
         t0.set7 = tsp[7];
         t0.set8 = tsp[8];
         t0.set9 = tsp[9];
      }
      so->prog.point_size = vary.point_size;
      so->prog.color = vary.color;
      /* TSP word 1 stays 0, as the DDK's for a sampled set: with a set's bit
       * in it, the TPU samples at a constant coordinate; the DDK's for a
       * sprite's coordinate set (`sprite`) is 1 */
      sgx_pack(&so->prog.tsp_prec, TA_STATE_TSP1, t1) t1.f16 = sprite ? 1 : 0;
      /* user clip planes 0..n_clip-1 (st's clip distances, up to 8 with
       * GLSL 1.30), their results after the sets, before the point size */
      so->prog.clip_planes = BITFIELD_MASK(out->n_clip);
      so->prog.out_dwords = dwords + (vary.point_size ? 1 : 0) + out->n_clip;
      so->prog.const_dwords = so->const_dwords;
   } else {
      /* dependent samples: their state words go in SA after the constants */
      if (info.n_deps) {
         unsigned sa[SGX_MAX_DEP_SAMPLES], n;

         if (MAX2(so->const_dwords, out->sa_slots) + 4 * info.n_states >
             SGX_MAX_CONSTS) {
            so->sa_overflow = true;
            if (so->state_spill)
               fprintf(
                  stderr,
                  "sgx: %u SA slots and %u dependent texture states: not drawn\n",
                  out->sa_slots, info.n_states);
            simple_mtx_unlock(&screen->lock);
            sgx_shader_free(out);
            ralloc_free(nir);
            return false;
         }
         /* after every SA register the program uses: its constants (list C)
          * and the slots the compiler keeps for itself */
         if (out->sa_slots > so->const_dwords)
            SGX_DBG(NIR, "fragment program: %u SA slots, %u in list C\n",
                    out->sa_slots, so->const_dwords);
         so->const_dwords = MAX2(so->const_dwords, out->sa_slots);
         /* one block of 4 words per texture state, the dependent samples
          * that share it reading the same registers */
         for (unsigned k = 0; k < info.n_states; k++)
            so->dep_sa[k] = 9 + so->const_dwords + 4 * k;
         for (unsigned j = 0; j < info.n_deps; j++) {
            unsigned k = info.deps[j].state;

            so->dep_sampler[k] = info.deps[j].sampler;
            so->dep_f16[k] = info.deps[j].f16;
            so->dep_fetch[k] = info.deps[j].fetch;
            so->dep_plane[k] = info.deps[j].plane;
            sa[j] = so->dep_sa[k];
         }
         so->n_deps = info.n_states;
         so->const_dwords += 4 * info.n_states;
         if (out->n_code1) {
            /* each phase's dependent samples into its own block */
            struct prog_info i0 = info, i1 = info;
            unsigned sa0[SGX_MAX_DEP_SAMPLES], sa1[SGX_MAX_DEP_SAMPLES], n1;

            i0.n_deps = i1.n_deps = 0;
            i1.n_branches = 0;
            for (unsigned j = 0; j < info.n_deps; j++) {
               struct prog_info *pi = info.deps[j].phase ? &i1 : &i0;
               unsigned *ps = info.deps[j].phase ? sa1 : sa0;

               ps[pi->n_deps] = sa[j];
               pi->deps[pi->n_deps++] = info.deps[j];
            }
            so->code = insert_samples(out->code, out->n_code, &i0, sa0, &n);
            so->code1 = insert_samples(out->code1, out->n_code1, &i1, sa1, &n1);
            if (!so->code || !so->code1) {
               free(so->code);
               free(so->code1);
               so->code = so->code1 = NULL;
            }
            so->n_code1 = so->code1 ? n1 : 0;
         } else {
            so->code = insert_samples(out->code, out->n_code, &info, sa, &n);
         }
         so->n_code = so->code ? n : 0;
      } else if (out->n_code1) {
         /* phase 0's code as the program's (it ends at the feedback nop, so
          * the discard handling below applies), phase 1's after the feedback */
         so->code = malloc(out->n_code * sizeof(*so->code));
         so->code1 = malloc(out->n_code1 * sizeof(*so->code1));
         if (so->code && so->code1) {
            memcpy(so->code, out->code, out->n_code * sizeof(*so->code));
            memcpy(so->code1, out->code1, out->n_code1 * sizeof(*so->code1));
            so->n_code = out->n_code;
            so->n_code1 = out->n_code1;
         } else {
            free(so->code);
            free(so->code1);
            so->code = so->code1 = NULL;
         }
      } else {
         so->code = malloc(MAX2(out->n_code, 1) * sizeof(*so->code));
         if (so->code) {
            memcpy(so->code, out->code, out->n_code * sizeof(*so->code));
            so->n_code = out->n_code;
         }
      }
      /* a program that discards: its feedback nop is the last instruction
       * (the compiler's layout); the depth plane goes in after the iterated
       * inputs, by one more PDS iteration. The compiled program's discards,
       * not the shader's: a sampler view's swizzle can fold one away (an RGB
       * texture's alpha is 1) */
      so->discard_pa = -1;
      so->depth_pa = -1;
      if (out->discards) {
         if (!so->n_code || so->code[so->n_code - 1] != (uint64_t)0xf8000140u
                                                           << 32) {
            fprintf(
               stderr,
               "sgx: fragment shader with discard: no feedback point, not drawn\n");
            free(so->code);
            free(so->code1);
            so->code = so->code1 = NULL;
         }
      }
      /* gl_FragDepth waits in pa<depth_pa> at the feedback nop for a depthf
       * there (ISA.md, test H10) */
      if (out->writes_depth && so->code && so->n_code &&
          so->code[so->n_code - 1] == (uint64_t)0xf8000140u << 32) {
         so->depth_pa = out->depth_pa;
      } else if (out->writes_depth && !ctx->warned_frag_depth) {
         fprintf(stderr, "sgx: gl_FragDepth with no feedback point: the "
                         "triangle's depth is used\n");
         ctx->warned_frag_depth = true;
      }
      so->uses_front_face = out->uses_front_face;
      so->color_reg = out->color_pa;
      so->temps = out->n_temps;
      so->prog.temps = out->n_temps;
      so->prog.pa_dwords = out->n_pa;
      so->prog.sec_dwords = so->const_dwords ? 9 + so->const_dwords : 0;
      /* One DOUTI per iteration, in PA order (docs/PDS.md "DOUTI"): a
       * varying's iterator is its set + 1, or, with the vertex color in set
       * 0, the set itself (the PDS numbers the sets after the color from 1:
       * seen for a sample, an iteration assumed alike).
       * The DDK's driver also iterates a
       * placeholder color (source 0x20) in a shader without varyings; that
       * hangs the GPU when the vertex program outputs no color, and ours
       * never do, so there is none. */
      int last_plain = -1, last_sample = -1;

      /* (more than the table holds: douti_overflow, below) */
      so->douti_overflow = false;
      for (unsigned i = 0; i < out->n_iters; i++) {
         unsigned it = out->iters[i].set + 1;
         unsigned tc = out->iters[i].set + (vary.color ? 0 : 1);

         if (out->iters[i].sample) {
            /* sample half: coordinate set + 1, 2-D or projected (docs/PDS.md).
             * The sample half is independent of the iterate half, so a sample
             * is merged into the previous DOUTI when that one is a plain
             * iteration of a coordinate set, of this set or another, as the
             * DDK's generator does: its texel lands after that iteration, where
             * a DOUTI of its own would put it.  Not into gl_FragCoord's or a
             * point coordinate's (its w1 bits are the sample half's), nor a
             * flat one's (b25-26 2 may take the sample's coordinate too).
             * Otherwise a pure sample (source 0x24). */
            bool proj = out->iters[i].proj;
            unsigned prev = so->prog.n_douti - 1;
            struct sgx_pds_douti *d =
               so->prog.n_douti ? &so->prog.douti[prev] : NULL;
            bool other_set = !(sgx_drv_debug & SGX_DEBUG_NO_PDS_MERGE);

            if (d && !so->prog.douti_tex[prev] && !d->sample_set && !d->dim2 &&
                !d->proj && d->iterate && !d->w1 && d->b25_26 == 3 &&
                (d->src == tc ||
                 (other_set && d->src >= 1 && d->src <= SGX_MAX_SETS))) {
               d->sample_set = tc;
               d->dim2 = !proj;
               d->proj = proj;
               so->prog.douti_tex[prev] = out->iters[i].sampler + 1;
               last_sample = prev;
            } else if (so->prog.n_douti == SGXWS_MAX_DOUTI) {
               so->douti_overflow = true;
               break;
            } else {
               last_sample = so->prog.n_douti;
               so->prog.douti_tex[so->prog.n_douti] = out->iters[i].sampler + 1;
               so->prog.douti[so->prog.n_douti++] = (struct sgx_pds_douti){
                  .sample_set = tc,
                  .dim2 = !proj,
                  .proj = proj,
                  .src = 0x24,
                  .b25_26 = 3,
               };
            }
            /* returned F16, two registers (opts.f16_samples): the DDK's T3
             * for a sample its program does math on, as a whole word but a
             * volume's depth */
            if (out->iters[i].f16) {
               so->prog.douti_t3_clr[last_sample] = ~SGX_TEX_T3_DEPTH;
               so->prog.douti_t3_set[last_sample] = 0x01028800u;
            }
            continue;
         }
         /* gl_FragCoord (the compiler's set 13) is source 0: x and y at pixel
          * centers in the target's memory order, z, 1/w (docs/PDS.md "DOUTI") */
         if (it == SGX_FRAGCOORD_ITER)
            tc = 0;
         if (so->prog.n_douti == SGXWS_MAX_DOUTI) {
            so->douti_overflow = true;
            break;
         }
         /* set 0 as the vertex color: source 0x20, four components into
          * one register as BGRA8 */
         bool color =
            vary.color && out->iters[i].set == 0 && !out->iters[i].pointcoord;

         last_plain = so->prog.n_douti;
         so->prog.douti[so->prog.n_douti++] = (struct sgx_pds_douti){
            .src = color ? 0x20 : tc,
            .comps = color ? 4 : out->iters[i].comps,
            .iterate = true,
            /* 2: the provoking (last) vertex's value, 3 interpolated; only
             * the color source iterates flat */
            .b25_26 = out->iters[i].flat ? 2 : 3,
            .prec1 = out->iters[i].f16,
            .w1 = out->iters[i].pointcoord ? 0x10 : 0,
         };
      }
      if (so->code && out->discards && !so->douti_overflow) {
         /* the triangle's depth plane (source 0x22, 3 components) after the
          * inputs: pa<n> on, n = the registers the iterations above fill (an
          * F32 component 1, an F16 pair 1, a sampled texel or the vertex
          * color 1). On a 4x target the PDS puts the sample positions word
          * in pa<n> and the plane after it, 4 registers (the draw's
          * pa_dwords, sgx_fs_program) */
         unsigned pa = 0;

         for (unsigned i = 0; i < so->prog.n_douti; i++) {
            const struct sgx_pds_douti *d = &so->prog.douti[i];

            if (d->iterate)
               pa += d->src == 0x20 ? 1
                     : d->prec1     ? (d->comps + 1) / 2
                                    : d->comps;
            if (d->dim2 || d->proj)
               pa++;
         }
         /* (an F16 sample fills two) */
         for (unsigned i = 0; i < out->n_iters; i++)
            pa = MAX2(pa, (unsigned)out->iters[i].pa + out->iters[i].regs);
         if (so->prog.n_douti == SGXWS_MAX_DOUTI) {
            so->douti_overflow = true;
         } else {
            last_plain = so->prog.n_douti;
            so->prog.douti[so->prog.n_douti++] = (struct sgx_pds_douti){
               .src = 0x22,
               .comps = 3,
               .iterate = true,
               .b25_26 = 3,
            };
            so->discard_pa = pa;
            so->prog.pa_dwords = MAX2(so->prog.pa_dwords, pa + 3);
            /* the visibility test's words in sa3, sa4 come with the secondary
             * DMA */
            so->prog.sec_dwords = 9 + so->const_dwords;
         }
      }
      if (so->code && so->depth_pa >= 0) {
         /* depthf reads its depth, and the depth words in sa3, sa4 */
         so->prog.pa_dwords = MAX2(so->prog.pa_dwords, so->depth_pa + 1);
         so->prog.sec_dwords = 9 + so->const_dwords;
      }
      so->pa_overflow = !so->douti_overflow && so->code &&
                        so->prog.pa_dwords > SGXWS_MAX_PA;
      /* more than the table holds, or more pa than has drawn: no program,
       * rather than one whose last inputs never arrive or that times out
       * (the caller compiles again with the samples dependent, or fails
       * the link) */
      if (so->douti_overflow || so->pa_overflow) {
         free(so->code);
         free(so->code1);
         so->code = so->code1 = NULL;
         so->n_code = so->n_code1 = 0;
      }
      struct sgxws_fs_feedback fb = {so->discard_pa, so->depth_pa};
      so->prog.code =
         !so->code ? 0
         : so->code1 && so->discard_pa >= 0
            ? sgxws_upload_fs_split(ctx->hw, so->code, so->n_code, so->code1,
                                    so->n_code1, so->color_reg, NULL, &fb,
                                    so->temps)
            : sgxws_upload_fs(ctx->hw, so->code, so->n_code, so->color_reg,
                              NULL, &fb, so->temps);
      if (last_plain >= 0)
         so->prog.douti[last_plain].last_iter = true;
      if (last_sample >= 0)
         so->prog.douti[last_sample].last_sample = true;
   }
   simple_mtx_unlock(&screen->lock);
   if (sgx_drv_debug & SGX_DEBUG_NIR)
      fprintf(
         stderr,
         "sgx: compiled %s shader: %u instructions, %u temps, %u constants, %u iterators\n",
         vertex ? "vertex" : "fragment", out->n_code, out->n_temps,
         so->n_consts, out->n_iters);
   so->kind = so->prog.code ? SGX_SHADER_COMPILED : SGX_SHADER_UNSUPPORTED;
   sgx_shader_free(out);
   ralloc_free(nir);
   return so->kind == SGX_SHADER_COMPILED;
}

/* (the program on the heap: a struct sgx_shader is tens of KB, and an app's
 * thread compiling it may have a small stack) */
static bool
compile_shader_ints_mode(struct sgx_context *ctx, struct sgx_pipe_shader *so,
                         nir_shader *orig, const struct sgx_varyings *fs_vary,
                         unsigned srgb, uint32_t srgb_filter, const uint16_t *swz,
                         uint32_t not_bgra, const uint8_t *vtx_fmt, bool points,
                         uint32_t depth, const uint8_t *compare, uint32_t ref_clamp,
                         uint32_t shadow_lin, uint32_t dep_mip,
                         uint32_t es2_mag, bool cov, unsigned pos_epi,
                         bool as_floats, bool upload, int native_ints,
                         struct sgx_ints_result *res)
{
   struct sgx_shader *out = calloc(1, sizeof(*out));
   bool ok;

   if (!out) {
      if (res)
         memset(res, 0, sizeof(*res));
      return false;
   }
   ok = compile_shader_out_mode(ctx, so, orig, fs_vary, srgb, srgb_filter, swz, not_bgra,
                                vtx_fmt, points, depth, compare, ref_clamp, shadow_lin,
                                dep_mip, es2_mag, cov, pos_epi, as_floats, upload,
                                native_ints, res, out);
   free(out);
   return ok;
}

/* SGX_DEBUG=nicheck: compile the shader as usual, then compile it the other
 * way (native integers on vs off) on the CPU alone, in a scratch copy of the
 * shader with no upload, and print one line per shader: whether the machine
 * words are the same, differ, or one mode was refused. */
static bool
compile_shader_ints(struct sgx_context *ctx, struct sgx_pipe_shader *so,
                    nir_shader *orig, const struct sgx_varyings *fs_vary,
                    unsigned srgb, uint32_t srgb_filter, const uint16_t *swz,
                    uint32_t not_bgra, const uint8_t *vtx_fmt, bool points,
                    uint32_t depth, const uint8_t *compare, uint32_t ref_clamp,
                    uint32_t shadow_lin, uint32_t dep_mip,
                    uint32_t es2_mag, bool cov, unsigned pos_epi,
                    bool as_floats, bool upload)
{
   struct sgx_ints_result active = {0};
   bool ok = compile_shader_ints_mode(ctx, so, orig, fs_vary, srgb,
                                      srgb_filter, swz, not_bgra, vtx_fmt,
                                      points, depth, compare, ref_clamp,
                                      shadow_lin, dep_mip, es2_mag, cov,
                                      pos_epi, as_floats, upload,
                                      SGX_INTS_SCREEN, &active);
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);

   if (!(sgx_drv_debug2 & SGX_DEBUG2_NI_CHECK) ||
       screen->core->usse != SGX_USSE2)
      return ok;

   bool active_on = so->native_integers;
   struct sgx_pipe_shader scratch = *so;
   struct sgx_ints_result other = {0};

   /* the second compile owns nothing the first one does: its varyings are
    * its own to free, and its program and specialization are unused */
   memset(&scratch.prog, 0, sizeof(scratch.prog));
   memset(&scratch.spec, 0, sizeof(scratch.spec));
   scratch.vary = NULL;
   compile_shader_ints_mode(ctx, &scratch, orig, fs_vary, srgb, srgb_filter,
                            swz, not_bgra, vtx_fmt, points, depth, compare,
                            ref_clamp, shadow_lin, dep_mip, es2_mag, cov,
                            pos_epi, false, false,
                            active_on ? SGX_INTS_OFF : SGX_INTS_ON, &other);
   free(scratch.vary);

   const char *verdict;
   if (active.ok && other.ok)
      verdict = active.n_code == other.n_code &&
                   active.n_code1 == other.n_code1 &&
                   active.words_hash == other.words_hash
                   ? "same"
                   : "differs";
   else if (!active.ok && !other.ok)
      verdict = "same"; /* neither mode makes a program */
   else {
      bool on_ok = active_on ? active.ok : other.ok;

      verdict = on_ok ? "refused-off" : "refused-on";
   }
   fprintf(stderr, "sgx: nicheck %s %016" PRIx64 " %s\n",
           orig->info.stage == MESA_SHADER_VERTEX ? "vertex" : "fragment",
           nicheck_nir_hash(orig), verdict);
   return ok;
}

/* A program float_ints picks compiled with its integers as floats, and
 * with the native integers if that fails (an op the float path has no form
 * for, found once the lowering has run) */
bool
compile_shader(struct sgx_context *ctx, struct sgx_pipe_shader *so,
               nir_shader *orig, const struct sgx_varyings *fs_vary,
               unsigned srgb, uint32_t srgb_filter, const uint16_t *swz,
               uint32_t not_bgra, const uint8_t *vtx_fmt, bool points,
               uint32_t depth, const uint8_t *compare, uint32_t ref_clamp,
               uint32_t shadow_lin, uint32_t dep_mip,
               uint32_t es2_mag, bool cov, unsigned pos_epi)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);

   /* a program whose SA runs past sa127 once more, its texture states from
    * the constants (state_spill); one that fits is compiled as before */
   for (unsigned spill = so->state_spill; spill < 2; spill++) {
      so->state_spill = spill;
      /* (a USSE2 program's integers were settled when the shader was made, usse2_settle_ints:
       * its constants go with it) */
      if (screen->core->usse == SGX_USSE2) {
         if (compile_shader_ints(ctx, so, orig, fs_vary, srgb, srgb_filter, swz,
                                 not_bgra, vtx_fmt, points, depth, compare,
                                 ref_clamp, shadow_lin, dep_mip, es2_mag, cov,
                                 pos_epi, so->float_ints544, true))
            return true;
      } else {
         if (screen->base.shader_caps[orig->info.stage].integers &&
             float_ints(orig, so, false) &&
             compile_shader_ints(ctx, so, orig, fs_vary, srgb, srgb_filter, swz,
                                 not_bgra, vtx_fmt, points, depth, compare,
                                 ref_clamp, shadow_lin, dep_mip, es2_mag, cov,
                                 pos_epi, true, true))
            return true;
         if (compile_shader_ints(ctx, so, orig, fs_vary, srgb, srgb_filter, swz,
                                 not_bgra, vtx_fmt, points, depth, compare,
                                 ref_clamp, shadow_lin, dep_mip, es2_mag, cov,
                                 pos_epi, false, true))
            return true;
      }
      if (!so->sa_overflow)
         break;
   }
   so->state_spill = false;
   return false;
}

bool
sgx_program_compile_nir(struct sgx_context *ctx, struct sgx_pipe_shader *so,
                        nir_shader *orig)
{
   return compile_shader_ints(ctx, so, orig, NULL, 0, 0, NULL, 0, NULL,
                              false, 0, NULL, 0, 0, 0, 0, false, false,
                              false, false);
}

bool
sgx_program_compile_nir_draw(struct sgx_context *ctx, struct sgx_pipe_shader *so,
                             nir_shader *orig,
                             const struct sgx_varyings *fs_vary)
{
   return compile_shader_ints(ctx, so, orig, fs_vary, 0, 0, NULL, 0, NULL,
                              false, 0, NULL, 0, 0, 0, 0, false, false,
                              false, false);
}


static uint32_t sgx_shader_ids;

static void *
sgx_create_shader_state(struct pipe_context *pctx,
                        const struct pipe_shader_state *cso)
{
   struct sgx_context *ctx = sgx_context(pctx);
   struct sgx_pipe_shader *so = CALLOC_STRUCT(sgx_pipe_shader);
   nir_shader *nir;

   if (!so)
      return NULL;
   so->id = p_atomic_inc_return(&sgx_shader_ids);
   so->discard_pa = -1;
   so->depth_pa = -1;
   if (cso->type == PIPE_SHADER_IR_NIR)
      nir = cso->ir.nir;
   else
      nir = tgsi_to_nir(cso->tokens, pctx->screen, false);
   so->nir = nir;
   /* multisample textures' samples, before anything looks at a sample */
   NIR_PASS(_, nir, nir_shader_tex_pass, lower_tex_ms,
            nir_metadata_control_flow, NULL);
   nir_foreach_shader_out_variable (var, nir)
      so->writes_psize |= var->data.location == VARYING_SLOT_PSIZ;
   /* (and compile_shader's lower_instance_id, should the info miss it) */
   so->reads_instance_id =
      nir->info.stage == MESA_SHADER_VERTEX &&
      BITSET_TEST(nir->info.system_values_read, SYSTEM_VALUE_INSTANCE_ID);

   /* a host-tiled core: the draw module runs the vertex shader on the CPU,
    * and the pixel program is a fixed one (sgx_draw530.c) */
   bool host_tiled = sgx_screen(pctx->screen)->core->host_tiled;
   const bool usse2 = sgx_screen(pctx->screen)->core->usse == SGX_USSE2;

   if (host_tiled && nir->info.stage == MESA_SHADER_VERTEX) {
      so->ht_nir = nir_shader_clone(NULL, nir);
      return so;
   }
   /* and its fragment shader is compiled (ht_finish_fs), from st's NIR as the
    * other cores' are: the program when no fixed one draws it, and for a
    * fixed one's draws that blend or mask the color */
   nir_shader *ht_fs = host_tiled && nir->info.stage == MESA_SHADER_FRAGMENT &&
                             !nir->info.io_lowered
                          ? nir_shader_clone(NULL, nir)
                          : NULL;
   if (!nir->info.io_lowered && !host_tiled) {
      uint64_t t = os_time_get_nano();
      /* a shader for several color buffers (gl_FragData[1..]): the base is
       * the first buffer's variant (remap_outputs), so that a draw into one
       * buffer has a program and a draw into several gets a variant each */
      if (nir->info.stage == MESA_SHADER_FRAGMENT &&
          (nir->info.outputs_written &
           BITFIELD64_RANGE(FRAG_RESULT_DATA1, 7))) {
         /* (USSE2: the other buffers' shaders are made of st's NIR as it came, when a draw
          * needs them, sgx_usse2_mrt_variant) */
         so->rt_target = usse2 && ctx->mrt_target_next544 ? ctx->mrt_target_next544 : 1;
         if (usse2 && !ctx->mrt_target_next544)
            so->mrt_nir544 = nir_shader_clone(NULL, nir);
      }
      so->dep_lod_units = dep_lod_units(nir, false);
      /* (the SGX545 only: the SGX530 keeps nir_lower_tex's offsets) */
      so->offset_units = host_tiled ? 0 : offset_units(nir);
      so->query_units = query_units(nir);
      /* a capture past what the vertex program can store (xfb_fits): the
       * link fails, with the reason, rather than the capture dropping
       * outputs */
      if (nir->info.stage == MESA_SHADER_VERTEX && sgx_xfb() &&
          !xfb_fits(nir) && cso->report_compile_error) {
         char msg[160];

         snprintf(msg, sizeof(msg),
                  "too many transform feedback components for the SGX545: "
                  "its vertex program stores %u at most",
                  SGX_MAX_XFB_COMPONENTS);
         /* (st frees it) */
         ((struct pipe_shader_state *)cso)->error_message = strdup(msg);
         sgx_delete_shader_state(pctx, so);
         return NULL;
      }
      if (usse2) {
         if (nir->info.stage == MESA_SHADER_VERTEX && nir->xfb_info && nir->xfb_info->output_count &&
             sgx_es3_544(sgx_screen(pctx->screen)->core)) {
            so->capture_nir544 = nir_shader_clone(NULL, nir);
            for (unsigned b = 0; b < PIPE_MAX_SO_BUFFERS; b++)
               so->xfb_stride[b] = nir->info.xfb_stride[b];
            /* the program that draws captures nothing */
            nir->xfb_info = NULL;
         }
         /* (a capture's stores have integer addresses) */
         usse2_settle_ints(pctx->screen, so, !nir->info.writes_memory);
         usse2_push_blocks(so);
         usse2_push_tbos(so);
      }
      /* (uniform arrays in memory, compile_with_arrays, are not tried for a program whose
       * constants usse2_constants makes: blocks, buffer textures, or integers as floats) */
      const bool arrays = usse2 && sgx_umem_mode() != SGX_UMEM_NEVER && !so->n_ubo_slots544 &&
                          !so->tbo_units544;
      bool ok = arrays && !so->float_ints544
                   ? compile_with_arrays(ctx, so)
                   : compile_shader(ctx, so, nir, NULL, 0, 0, NULL, 0, NULL, false,
                                    0, NULL, 0, 0, 0, 0, false, false);

      nir = so->nir;
      /* an op the float path has no form for, found once the lowering has run */
      if (!ok && so->float_ints544) {
         usse2_settle_ints(pctx->screen, so, false);
         ok = arrays ? compile_with_arrays(ctx, so)
                     : compile_shader(ctx, so, nir, NULL, 0, 0, NULL, 0, NULL, false,
                                      0, NULL, 0, 0, 0, 0, false, false);
         nir = so->nir;
      }

      /* more inputs than the pixel program's DOUTIs: the samples dependent
       * (the program samples them; no DOUTI each), the variants too */
      if (!ok && (so->douti_overflow || so->pa_overflow)) {
         so->no_pds_samples = true;
         so->dep_lod_units = dep_lod_units(nir, true);
         ok = compile_shader(ctx, so, nir, NULL, 0, 0, NULL, 0, NULL, false, 0,
                             NULL, 0, 0, 0, 0, false, false);
      }

      ctx->stats.compile_ns += os_time_get_nano() - t;
      /* More varyings than the ten sets of four hold (sgx_bigvary reports
       * ES 3.0's 60 components): the link fails, with the reason, rather
       * than the draws drawing nothing.  Only with bigvary, so nobigvary
       * links what 0.2 linked */
      if (sgx_bigvary() &&
          nir->info.stage == MESA_SHADER_FRAGMENT && so->vary &&
          so->vary->overflow && cso->report_compile_error) {
         unsigned comps = 0;
         char msg[160];

         for (unsigned i = 0; i < so->vary->n; i++)
            comps += so->vary->v[i].rows * so->vary->v[i].comps;
         snprintf(msg, sizeof(msg),
                  "too many varyings for the SGX545: %u components as it lays "
                  "them out (a full-width integer's take two), where its ten texture "
                  "coordinate sets hold 40", comps);
         /* (st frees it) */
         ((struct pipe_shader_state *)cso)->error_message = strdup(msg);
         sgx_delete_shader_state(pctx, so);
         return NULL;
      }
      /* USSE2: a program the linker let through for its built-ins (SGX_BUILTIN_VARYING_SLOTS) that needs
       * more sets than there are */
      const unsigned slots = util_bitcount64(nir->info.inputs_read &
                                             ~(VARYING_BIT_POS | VARYING_BIT_FACE | VARYING_BIT_PNTC));
      if (!ok && usse2 && nir->info.stage == MESA_SHADER_FRAGMENT && slots > SGX2_PIXEL_SETS_MAX &&
          so->vary && cso->report_compile_error &&
          past_pixel_sets(so->vary, nir->info.inputs_read & VARYING_BIT_POS)) {
         char msg[160];

         snprintf(msg, sizeof(msg),
                  "too many varyings for the SGX544: %u sets of four components as it lays them out, "
                  "where its pixel program iterates %u, gl_FragCoord's among them",
                  sgx_varying_sets_used(so->vary), SGX2_PIXEL_SETS_MAX);
         ((struct pipe_shader_state *)cso)->error_message = strdup(msg);
         sgx_delete_shader_state(pctx, so);
         return NULL;
      }
      /* still too many: the varying sets, gl_FragCoord and a discard's
       * depth plane alone.  The link fails, with the reason, rather than
       * the draws drawing without the last inputs (or nothing) */
      if (!ok && (so->douti_overflow || so->pa_overflow) &&
          cso->report_compile_error) {
         char msg[160];

         if (so->douti_overflow)
            snprintf(msg, sizeof(msg),
                     "too many fragment shader inputs for the SGX545: its "
                     "pixel program iterates %d (each varying set, "
                     "gl_FragCoord and a discard's depth plane one)",
                     SGXWS_MAX_DOUTI);
         else
            snprintf(msg, sizeof(msg),
                     "too many fragment shader inputs for the SGX545: they "
                     "take %u registers, where %d is the most that has drawn",
                     so->prog.pa_dwords, SGXWS_MAX_PA);
         ((struct pipe_shader_state *)cso)->error_message = strdup(msg);
         sgx_delete_shader_state(pctx, so);
         return NULL;
      }
      if (ok)
         return so;
   }

   if (!nir->info.io_lowered)
      NIR_PASS(_, nir, nir_lower_io, nir_var_shader_in | nir_var_shader_out,
               type_size, 0);
   NIR_PASS(_, nir, nir_lower_vars_to_ssa);
   NIR_PASS(_, nir, nir_opt_constant_folding);
   NIR_PASS(_, nir, nir_opt_copy_prop);
   NIR_PASS(_, nir, nir_opt_dce);

   if (nir->info.stage == MESA_SHADER_VERTEX)
      match_vs(so);
   else if (nir->info.stage == MESA_SHADER_FRAGMENT)
      match_fs(so, host_tiled);
   if (ht_fs) {
      enum sgx_shader_kind fixed = so->kind;
      uint64_t t = os_time_get_nano();

      so->ht_compiled =
         compile_shader(ctx, so, ht_fs, NULL, 0, 0, NULL, 0, NULL, false, 0,
                        NULL, 0, 0, 0, 0, false, false);
      ctx->stats.compile_ns += os_time_get_nano() - t;
      if (!so->ht_compiled || (fixed && !(sgx_drv_debug & SGX_DEBUG_HT_COMPILE)))
         so->kind = fixed;
      if (!fixed && so->ht_why)
         fprintf(stderr, "sgx: fragment shader: not run on this core yet (%s)\n",
                 so->ht_why);
      /* (kept for an NPOT cube's variant, sgx_fs_for_ht) */
      bool cube = false;

      nir_foreach_uniform_variable (var, ht_fs)
         cube |= glsl_type_is_sampler(glsl_without_array(var->type)) &&
                 glsl_get_sampler_dim(glsl_without_array(var->type)) ==
                    GLSL_SAMPLER_DIM_CUBE;
      if (cube)
         so->ht_nir = ht_fs;
      else
         ralloc_free(ht_fs);
   }

   if ((sgx_drv_debug & SGX_DEBUG_NIR) || (!so->kind && !ctx->warned_shader)) {
      if (!so->kind)
         fprintf(stderr,
                 "sgx: no program for this %s shader yet (drawn as nothing):\n",
                 mesa_shader_stage_name(nir->info.stage));
      else
         fprintf(stderr, "sgx: %s shader -> fixed program %d\n",
                 mesa_shader_stage_name(nir->info.stage), so->kind);
      if (!so->kind || (sgx_drv_debug & SGX_DEBUG_NIR))
         nir_print_shader(nir, stderr);
      if (!so->kind)
         ctx->warned_shader = !(sgx_drv_debug & SGX_DEBUG_NIR);
   }
   return so;
}

/* MRT on a USSE2 core, a pass a color buffer: the shader that draws buffer t of a shader for
 * several (gl_FragData[1..]), made of st's NIR when a draw first needs it, with output t as
 * output 0 (compile_shader's remap_outputs). The shader itself for buffer 0 or a shader for one
 * buffer; NULL when none could be made */
struct sgx_pipe_shader *
sgx_usse2_mrt_variant(struct sgx_context *ctx, struct sgx_pipe_shader *so, unsigned t)
{
   if (!t || !so->mrt_nir544)
      return so;
   if (t >= ARRAY_SIZE(so->mrt544))
      return NULL;
   if (!so->mrt544[t]) {
      struct pipe_shader_state cso = {
         .type = PIPE_SHADER_IR_NIR,
         .ir.nir = nir_shader_clone(NULL, so->mrt_nir544),
      };

      ctx->mrt_target_next544 = t + 1;
      so->mrt544[t] = sgx_create_shader_state(&ctx->base, &cso);
      ctx->mrt_target_next544 = 0;
   }
   return so->mrt544[t];
}

static void
sgx_bind_vs_state(struct pipe_context *pctx, void *hwcso)
{
   /* (st binds the same again) */
   if ((void *)sgx_context(pctx)->vs != hwcso)
      sgx_spec_dirty(sgx_context(pctx));
   sgx_context(pctx)->vs = hwcso;
}

static void
sgx_bind_fs_state(struct pipe_context *pctx, void *hwcso)
{
   /* (st binds the same again) */
   if ((void *)sgx_context(pctx)->fs != hwcso)
      sgx_spec_dirty(sgx_context(pctx));
   sgx_context(pctx)->fs = hwcso;
}

/* a shader's programs (its blend variants too) go: the winsys frees their
 * code once no render runs it */
static void
free_programs(struct sgx_context *ctx, struct sgx_pipe_shader *so)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);

   if (!ctx->hw)
      return;
   simple_mtx_lock(&screen->lock);
   sgxws_code_free(ctx->hw, so->prog.code);
   for (unsigned i = 0; i < so->n_variants; i++)
      sgxws_code_free(ctx->hw, so->variants[i].code);
   simple_mtx_unlock(&screen->lock);
}

/* a variant (sgx_vs_for, sgx_fs_for) */
void
destroy_variant(struct sgx_context *ctx, struct sgx_pipe_shader *v)
{
   if (!v)
      return;
   /* (no memoized answer outlives it) */
   ctx->fs_gen++;
   ctx->vs_gen++;
   sgx_spec_dirty(ctx);
   free(v->spec_memo);
   free_programs(ctx, v);
   free(v->code);
   free(v->spec.key);
   free(v->spec.dyn);
   sgx_spec_patch_cache_free(&v->spec_patch);
   free(v->code1);
   free(v->hoist544);
   free(v->words544);
   FREE(v->vary);
   FREE(v);
}

void
sgx_delete_shader_state(struct pipe_context *pctx, void *hwcso)
{
   struct sgx_context *ctx = sgx_context(pctx);
   struct sgx_pipe_shader *so = hwcso;

   for (unsigned i = 0; i < ARRAY_SIZE(so->variants_vs); i++)
      destroy_variant(ctx, so->variants_vs[i]);
   for (unsigned i = 0; i < ARRAY_SIZE(so->variants_srgb); i++)
      destroy_variant(ctx, so->variants_srgb[i]);
   for (unsigned i = 0; i < ARRAY_SIZE(so->spec_variants); i++)
      destroy_variant(ctx, so->spec_variants[i]);
   if (so->capture544)
      sgx_delete_shader_state(pctx, so->capture544);
   if (so->capture_next544)
      sgx_delete_shader_state(pctx, so->capture_next544);
   ralloc_free(so->capture_nir544);
   for (unsigned t = 0; t < ARRAY_SIZE(so->mrt544); t++)
      if (so->mrt544[t])
         sgx_delete_shader_state(pctx, so->mrt544[t]);
   ralloc_free(so->mrt_nir544);
   sgx_draw530_shader_deleted(ctx, so);
   ralloc_free(so->nir);
   so->nir = NULL;
   destroy_variant(ctx, so);
}

/* how a shader's texture units are read, from the views and samplers bound
 * to them: what its variants are compiled for (sgx_fs_for, sgx_vs_for) */
DEBUG_GET_ONCE_BOOL_OPTION(sgx_no_n16_pds, "SGX_NO_N16_PDS", false)

struct tex_key {
   unsigned srgb;
   uint32_t srgb_filter;
   uint32_t plane, plane_mag, plane_min, plane_mip, plane_mipped, plane_half;
   uint16_t swz[PIPE_MAX_SAMPLERS];
   uint32_t not_bgra, depth;
   uint32_t r32x4, r32x2;
   uint32_t srgb16;
   uint32_t snorm;
   uint32_t wrap_rep, wrap_mir, wrap_r_rep, wrap_r_mir;
   uint64_t border, gl_clamp;
   uint32_t border_lin, border_zero;
   /* the compare functions of a unit's shadow sampler (compare_func + 1,
    * 0 or NULL LEQUAL): a cube's compare stays in the shader, so its
    * function is still a program variant */
   uint8_t compare[PIPE_MAX_SAMPLERS];
   /* and the shadow state the sampler now owns: fixed-point reference clamps
    * and the units whose LINEAR comparisons are four taps in the shader */
   uint32_t ref_clamp, shadow_lin, shadow_lin_mag;
   uint32_t shadow_mip, shadow_mip_lin;
   uint32_t dep_mip, lod_ctl, es2_mag, npot, npot_lin, ofs, ofs_lin;
   /* the vertex stage's: a program adding the polygon offset's constant term
    * (lower_poly_offset), the draw's rasterizer state */
   bool poly_off;
   /* a line draw's window clamp: 1 a vertex alone, 2 knowing its line's
    * other end (SGX_LINE_*) */
   uint8_t line_clamp;
   uint16_t buf_fmt[PIPE_MAX_SAMPLERS];
   uint32_t seamless;
   uint8_t seam_filt[SGX_K_TEXSIZE_UNITS];
   uint32_t seam_base;
   uint32_t npot_cube;
   uint32_t cube_strided;
   uint32_t n16_one, n16_snorm, n16_pds;
   uint32_t f16x2, f16_one;
};

/* a seamless unit's filters (SGX_SEAM_*) */
static uint8_t
seam_filt_of(const struct pipe_sampler_view *v,
             const struct pipe_sampler_state *s)
{
   unsigned mip = s->min_mip_filter == PIPE_TEX_MIPFILTER_NONE ||
                        v->u.tex.last_level == v->u.tex.first_level
                     ? 0
                  : s->min_mip_filter == PIPE_TEX_MIPFILTER_NEAREST ? 1
                                                                     : 2;

   return (s->mag_img_filter == PIPE_TEX_FILTER_LINEAR ? SGX_SEAM_MAG_LINEAR
                                                       : 0) |
          (s->min_img_filter == PIPE_TEX_FILTER_LINEAR ? SGX_SEAM_MIN_LINEAR
                                                       : 0) |
          mip << SGX_SEAM_MIP_SHIFT;
}

/* An SGX544 unit filtered seamless in its program: an ES 3.0 context's (st's seamless_cube_map)
 * cube from its base level, sampled LINEAR, of a texel format the TPU filters (an sRGB view is
 * decoded after the read, a depth one compared, a planar one read by plane) */
/* (SGX_SEAMLESS: sgx_tex544.h sgx544_seamless_mode; an NPOT cube is filtered here in the TPU's
 * mode too) */
bool
sgx_seamless_unit(const struct pipe_sampler_view *v, const struct pipe_sampler_state *s,
                  unsigned unit, bool ints, uint8_t *filt)
{
   if (sgx544_seamless_mode() == SGX544_SEAMLESS_VAL_OFF || !v || !v->texture || !s ||
       !s->seamless_cube_map || v->target != PIPE_TEXTURE_CUBE || unit >= SGX_SPEC_TEX_UNITS ||
       sgx544_seamless_tpu(v->texture, v->u.tex.first_level, s) ||
       (s->mag_img_filter != PIPE_TEX_FILTER_LINEAR && s->min_img_filter != PIPE_TEX_FILTER_LINEAR) ||
       /* (a depth cube only compared: its taps' compares mixed, GL's PCF; a plain read of one
        * keeps the TPU's filter) */
       (util_format_is_depth_or_stencil(v->format) &&
        (s->compare_mode != PIPE_TEX_COMPARE_R_TO_TEXTURE || !sgx_shadow_cube_pcf())) ||
       sgx_tex544_plane_stride(v->texture) ||
       /* (an sRGB cube's filter reads its decoded texels: sgx544_tex_copy_half) */
       (util_format_is_srgb(v->format) && !sgx544_tex_srgb_half(v->texture) &&
        !sgx544_tex_copy_half(v->texture, v->format)))
      return false;
   /* (ints no longer matters: a LINEAR mip filter beside unlike min and mag filters reads its
    * levels through a state the compiler makes, SGX_TEX_NO_MIP_LINEAR) */
   (void)ints;
   *filt = seam_filt_of(v, s);
   return true;
}

/* a vertex unit whose explicit LOD up to 0.5 magnifies (lower_es2_mag): a LINEAR magnifier beside
 * a NEAREST in-level minifier with a mipmap mode, in an ES 2.0 context (st's seamless_cube_map
 * marks an ES 3.0 one, whose cut is 0, where the TPU's is) */
bool
sgx_es2_mag_unit(const struct pipe_sampler_state *s)
{
   return s && !s->seamless_cube_map && s->mag_img_filter == PIPE_TEX_FILTER_LINEAR &&
          s->min_img_filter == PIPE_TEX_FILTER_NEAREST && s->min_mip_filter != PIPE_TEX_MIPFILTER_NONE;
}

/* false when every unit reads as a variant-free program does; dep_lod the
 * units an implicit-LOD dependent sample reads (dep_lod_units) */
static bool
tex_key_of(const nir_shader *nir, uint32_t dep_lod, uint32_t ofs_units, bool ints,
           struct pipe_sampler_view *const *views,
           struct pipe_sampler_state *const *samplers, struct tex_key *k)
{
   bool any_swz = false, any_buf = false, any_cmp = false, host_tiled = false;
   bool any_compare = false;
   unsigned unit;

   memset(k, 0, sizeof(*k));
   BITSET_FOREACH_SET (unit, nir->info.textures_used, PIPE_MAX_SAMPLERS) {
      const struct pipe_sampler_view *v = views[unit];

      if (!v)
         continue;
      /* a buffer texture: its format, which texelFetch unpacks (lower_tbo) */
      if (v->target == PIPE_BUFFER) {
         if (sgx_tbo_format(v->format))
            k->buf_fmt[unit] = v->format;
         any_buf = true;
         continue;
      }
      /* dev never took a volume through the plane paths on the host-tiled
       * core; read it directly (the local host_tiled is only assigned in
       * the depth block) as bgr565_swap does */
      bool host = sgx_screen(v->texture->screen)->core->host_tiled;
      /* an sRGB unit the TPU filters from its decoded copy: no decode in
       * the program, two planes read dependently (tex_srgb16) */
      bool s16 = nir->info.stage == MESA_SHADER_FRAGMENT &&
                 sgx_tex_srgb16(v, samplers[unit]);
      if (s16)
         k->srgb16 |= 1u << unit;
      /* a 16-bit norm texture's copy: the TPU filters it, so none of the F32
       * planes' paths (one plane for R16 and RG16; snorm16 halves) */
      bool n16 = s16 && sgx_tex_n16_planes(v->texture->format);
      if (n16 && sgx_tex_n16_planes(v->texture->format) == 1)
         k->n16_one |= 1u << unit;
      if (n16 && util_format_is_snorm(v->texture->format))
         k->n16_snorm |= 1u << unit;
      /* its planes the PDS's when a varying is the coordinate (tex_n16_pds;
       * SGX_NO_N16_PDS=1: the program's, dependent) */
      if (n16 && !host && unit < SGX_N16_PLANE1_UNIT - 1 &&
          !debug_get_option_sgx_no_n16_pds())
         k->n16_pds |= 1u << unit;
      /* mipmapped: lower_dep_lod's units, and an RG32 / RGBA32 one, whose
       * planes are read dependently (tex_r32x2 / x4), or a decoded copy's.
       * A 2D array's without a mip filter too when MIN and MAG differ: the
       * LOD still picks the filter, and the TPU's from a partly covered
       * quad picks MAG where the pixel is minified (dEQP-GLES3
       * 2d_array.combinations linear_nearest_* and nearest_linear_*).  Only
       * a 2D array's: the cases measured */
      const struct pipe_sampler_state *ds = samplers[unit];
      bool half = sgx_tex_half_pairs(v->texture->format);
      if (((dep_lod >> unit & 1) || sgx_tex_raw32(v->format) > 1 || s16 ||
           half) &&
          ds &&
          ((ds->min_mip_filter != PIPE_TEX_MIPFILTER_NONE &&
            v->u.tex.last_level > v->u.tex.first_level) ||
           (v->target == PIPE_TEXTURE_2D_ARRAY &&
            ds->min_img_filter != ds->mag_img_filter)))
         k->dep_mip |= 1u << unit;
      /* a LOD bias or clamp: lower_lod_ctl's units */
      if (unit < SGX_K_LOD_UNITS && lod_ctl_unit(v, samplers[unit]))
         k->lod_ctl |= 1u << unit;
      /* a texel offset in a mipmapped view: in texels of the level read,
       * which the program picks from lower_lod_ctl's LOD (lower_offset_level) */
      if (ints && (ofs_units >> unit & 1) && unit < SGX_K_LOD_UNITS &&
          samplers[unit] &&
          samplers[unit]->min_mip_filter != PIPE_TEX_MIPFILTER_NONE &&
          v->u.tex.last_level > v->u.tex.first_level) {
         k->lod_ctl |= 1u << unit;
         k->ofs |= 1u << unit;
         if (samplers[unit]->min_mip_filter == PIPE_TEX_MIPFILTER_LINEAR)
            k->ofs_lin |= 1u << unit;
      }
      /* a LINEAR magnifier with a NEAREST in-level minifier and a mipmap
       * mode: a level-0 explicit LOD magnifies (lower_es2_mag).  ES 2.0 only:
       * ES 3.0 takes the minification filter at that LOD (GLES 3.0 section
       * 3.8.10), and dEQP's reference uses lodThreshold = 0 there rather
       * than 0.5.  st copies ctx->Texture.CubeMapSeamless, which Mesa sets
       * from _mesa_is_gles3(), into every pipe sampler's seamless_cube_map,
       * so the driver has the context's API without a core-Mesa change (a
       * desktop context with GL_TEXTURE_CUBE_MAP_SEAMLESS on reads as
       * ES 3.0 here). */
      if (nir->info.stage == MESA_SHADER_VERTEX && sgx_es2_mag_unit(samplers[unit]))
         k->es2_mag |= 1u << unit;
      /* a seamless cube sampled LINEAR: filtered across the faces in the
       * program (lower_seamless_cube); a view of a texel format the TPU
       * samples (the planar, sRGB and depth ones have their own paths).
       * One from a later BASE_LEVEL works out its base level from the
       * state words (integers) */
      const struct pipe_sampler_state *seam = samplers[unit];
      if (seam && seam->seamless_cube_map && v->target == PIPE_TEXTURE_CUBE &&
          unit < SGX_K_TEXSIZE_UNITS &&
          (!v->u.tex.first_level || (ints && unit < SGX_K_SIZE_UNITS)) &&
          (seam->mag_img_filter == PIPE_TEX_FILTER_LINEAR ||
           seam->min_img_filter == PIPE_TEX_FILTER_LINEAR) &&
          !sgx_tex_raw32(v->format) && !util_format_is_srgb(v->format) &&
          !util_format_is_depth_or_stencil(v->format)) {
         k->seamless |= 1u << unit;
         k->seam_filt[unit] = seam_filt_of(v, seam);
         if (v->u.tex.first_level)
            k->seam_base |= 1u << unit;
      }
      /* an NPOT cube (sgx_tex_npot_cube), any filter: the seamless filter's
       * taps at lower_lod_ctl's LOD, each then a read of its level's atlas
       * (sgx_lower_npot_cube).  The fragment program only (the draw skips the
       * rest), a level-0 view.  sRGB decoded after the read (nir_lower_tex's
       * lower_srgb), but not one filtered in four taps (lower_srgb_filter) */
      if (ints && nir->info.stage == MESA_SHADER_FRAGMENT && seam &&
          v->target == PIPE_TEXTURE_CUBE && sgx_tex_npot_cube(v->texture) &&
          !v->u.tex.first_level && !sgx_tex_srgb_taps(v, seam) &&
          unit < SGX_K_NPOT_UNITS && unit < SGX_K_LOD_UNITS &&
          unit < SGX_K_TEXSIZE_UNITS && unit < SGX_K_SIZE_UNITS) {
         k->npot_cube |= 1u << unit;
         if (sgx_tex_word32(v->format) && !sgx_tex_word_chain(v->texture))
            k->cube_strided |= 1u << unit;
         k->lod_ctl |= 1u << unit;
         k->seamless |= 1u << unit;
         k->seam_filt[unit] = seam_filt_of(v, seam);
      }
      /* levels the program picks (npot_levels, after lower_lod_ctl's LOD;
       * its state in temporaries needs the native integers).  An array's
       * layer state lives in the fragment program only: a vertex sample
       * keeps the old path (a mipmapped array sampled there already fails,
       * and building its state here crashes the compiler). */
      if (ints && unit < SGX_K_NPOT_UNITS && unit < SGX_K_LOD_UNITS &&
          !(v->texture->target == PIPE_TEXTURE_2D_ARRAY &&
            nir->info.stage != MESA_SHADER_FRAGMENT) &&
          sgx_tex_level_select(v, samplers[unit])) {
         k->lod_ctl |= 1u << unit;
         k->npot |= 1u << unit;
         if (samplers[unit]->min_mip_filter == PIPE_TEX_MIPFILTER_LINEAR)
            k->npot_lin |= 1u << unit;
      }
      if (util_format_is_srgb(v->format) && !s16) {
         const struct pipe_sampler_state *ss = samplers[unit];

         k->srgb |= 1u << unit;
         /* filtered at one level: decoded before it's filtered */
         if (sgx_tex_srgb_taps(v, ss))
            k->srgb_filter |= 1u << unit;
         /* a volume, or a mipmapped array or cube: the float planes' taps
          * at the program's LOD (lower_plane_filter), each decoded before
          * the mix (lower_srgb, after it); an array's levels from its
          * level table (npot, lower_tex_array) */
         if (nir->info.stage == MESA_SHADER_FRAGMENT &&
             unit < SGX_K_TEXSIZE_UNITS && sgx_tex_srgb_levels(v, ss) &&
             (v->target != PIPE_TEXTURE_2D_ARRAY || (k->npot >> unit & 1))) {
            bool mipped = ss->min_mip_filter != PIPE_TEX_MIPFILTER_NONE &&
                          v->u.tex.last_level > v->u.tex.first_level;
            bool mag = ss->mag_img_filter == PIPE_TEX_FILTER_LINEAR;

            k->plane |= 1u << unit;
            if (mag)
               k->plane_mag |= 1u << unit;
            if (ss->min_img_filter == PIPE_TEX_FILTER_LINEAR)
               k->plane_min |= 1u << unit;
            if (mipped) {
               k->plane_mipped |= 1u << unit;
               if (ss->min_mip_filter == PIPE_TEX_MIPFILTER_LINEAR)
                  k->plane_mip |= 1u << unit;
               if (mag && ss->min_img_filter != PIPE_TEX_FILTER_LINEAR &&
                   !ss->seamless_cube_map)
                  k->plane_half |= 1u << unit;
            }
         }
      }
      unsigned plane = sgx_tex_plane_format(v->texture);

      /* F32 words the TPU doesn't filter: a LINEAR sample's texels are
       * taken in the shader (lower_plane_filter), on 2D, rectangle, cube,
       * 2D array and 3D volumes.  A volume with one level took the
       * one-level path before (lower_srgb_filter), which has no 3D taps;
       * it takes the same exponent now.  A texture sampled at a single
       * level with no mipmap mode keeps the one-level path: a mipped one
       * needs the LOD worked out to pick its levels. */

      /* T1 0x05 hands the compiler's unpack B, G, R, A: on the SGX545 every
       * 565 sample needs its even channels swapped, plain 2D ones too, not
       * only layered, cube or npot_levels samples.  Clearing not_bgra sets
       * the compiler's tex_bgra bit, whose TEXEL_LANE maps lanes 0 and 2 to
       * each other.  A host-tiled core reads a plain 2D 565 sample right,
       * so it keeps the old key: only its layered, volume and NPOT samples
       * swap, not its cubes (the cube's swap is measured on the SGX545
       * only). */
      bool bgr565_swap =
         v->format == PIPE_FORMAT_B5G6R5_UNORM &&
         (!sgx_screen(v->texture->screen)->core->host_tiled ||
          v->texture->target == PIPE_TEXTURE_2D_ARRAY ||
          v->texture->target == PIPE_TEXTURE_3D ||
          (k->npot & (1u << unit)));

      if (sgx_screen(v->texture->screen)->core->usse == SGX_USSE2) {
         /* the SGX544: channel 0 of the unit's texel is blue for the color formats
          * (sgx544_tex_bgr_order), and the compiler reads channels by that. The bit is set
          * for luminance and alpha too, whose channels 0 and 2 are equal, so a plain read
          * of them is still the one move; a unit in the other order is converted and packed */
         if (!sgx544_tex_raw_is_color(sgx544_tex_view_stored(v->texture, v->format)))
            k->not_bgra |= 1u << unit;
      } else if ((!sgx_tex_bgra(v->format) && !bgr565_swap) || plane) {
         k->not_bgra |= 1u << unit;
      }
      if (sgx_tex_snorm(v->format))
         k->snorm |= 1u << unit;
      /* a strided F32 texture's REPEAT / MIRRORED_REPEAT axes
       * (lower_word32_wrap) */
      if (sgx_tex_word32(v->texture->format) && !n16 &&
          !sgx_tex_word_chain(v->texture) && samplers[unit] && unit < 16) {
         const struct pipe_sampler_state *ss = samplers[unit];
         unsigned w[2] = {ss->wrap_s, ss->wrap_t};

         for (unsigned i = 0; i < 2; i++) {
            if (w[i] == PIPE_TEX_WRAP_REPEAT)
               k->wrap_rep |= 1u << (2 * unit + i);
            else if (w[i] == PIPE_TEX_WRAP_MIRROR_REPEAT)
               k->wrap_mir |= 1u << (2 * unit + i);
         }
         if (v->texture->target == PIPE_TEXTURE_3D && !host) {
            if (ss->wrap_r == PIPE_TEX_WRAP_REPEAT)
               k->wrap_r_rep |= 1u << unit;
            else if (ss->wrap_r == PIPE_TEX_WRAP_MIRROR_REPEAT)
               k->wrap_r_mir |= 1u << unit;
         }
      }
      /* CLAMP_TO_BORDER, and GL_CLAMP under LINEAR: the border color in
       * the program (lower_border), LINEAR at one level mixed in by weight
       * or as four taps (lower_srgb_filter).  A depth unit's is its depth
       * (sgx_draw.c): a plain sample's LINEAR mixes it in by weight (the
       * TPU's texel there is the edge's), or else takes the edge texel up
       * to the edge; a compare's is lower_shadow_border's, which needs the
       * function (compare[], kept below).  Not for a cube (no border), a
       * stencil view, or a view decoded after the sample (sRGB, snorm), nor
       * with SGX_DEBUG=noborder (the TPU's edge clamp) */
      const struct pipe_sampler_state *bs = samplers[unit];
      bool zs = util_format_is_depth_or_stencil(v->format);
      bool zb = zs && util_format_has_depth(util_format_description(v->format));

      if (bs && unit < SGX_K_BORDER_UNITS &&
          !(sgx_drv_debug & SGX_DEBUG_NO_BORDER) &&
          v->target != PIPE_TEXTURE_CUBE &&
          v->target != PIPE_TEXTURE_CUBE_ARRAY &&
          !util_format_is_srgb(v->format) && !sgx_tex_snorm(v->format) &&
          (!zs || zb)) {
         bool cmp = zb && bs->compare_mode == PIPE_TEX_COMPARE_R_TO_TEXTURE;
         bool lin = !util_format_is_pure_integer(v->format) && !cmp &&
                    (bs->mag_img_filter == PIPE_TEX_FILTER_LINEAR ||
                     bs->min_img_filter == PIPE_TEX_FILTER_LINEAR);
         unsigned w[3] = {bs->wrap_s, bs->wrap_t, bs->wrap_r};
         /* the texture's own axes: a 2D texture's r wrap (GL_CLAMP sets all
          * three) would keep it off the weights (border_lin) and on the
          * taps, which don't take GL_CLAMP's saturated sample (a txd) */
         unsigned dims = v->target == PIPE_TEXTURE_3D ? 3
                         : v->target == PIPE_TEXTURE_1D ||
                                 v->target == PIPE_TEXTURE_1D_ARRAY
                            ? 1
                            : 2;

         /* GL_CLAMP (Gallium's default gl_clamp: st passes it on) under
          * LINEAR at one level: the weights, from the clamped coordinate.
          * NEAREST, and the rest, keep the TPU's edge clamp, which is
          * GL_CLAMP's there */
         bool one_lin = lin && unit < SGX_K_TEXSIZE_UNITS && dims < 3 &&
                        bs->mag_img_filter == PIPE_TEX_FILTER_LINEAR &&
                        bs->min_img_filter == PIPE_TEX_FILTER_LINEAR &&
                        (bs->min_mip_filter == PIPE_TEX_MIPFILTER_NONE ||
                         v->u.tex.first_level == v->u.tex.last_level);

         for (unsigned i = 0; i < dims; i++) {
            if (w[i] == PIPE_TEX_WRAP_CLAMP_TO_BORDER)
               k->border |= 1ull << (3 * unit + i);
            if (w[i] == PIPE_TEX_WRAP_CLAMP && one_lin) {
               k->border |= 1ull << (3 * unit + i);
               k->gl_clamp |= 1ull << (3 * unit + i);
            }
         }
         /* (a depth view's 0 border is the swizzle's 0 and 1: a constant) */
         if ((k->border >> (3 * unit) & 7) && !zb && !bs->border_color.ui[0] &&
             !bs->border_color.ui[1] && !bs->border_color.ui[2] &&
             !bs->border_color.ui[3])
            k->border_zero |= 1u << unit;
         if ((k->border >> (3 * unit) & 7) && lin &&
             (bs->min_mip_filter == PIPE_TEX_MIPFILTER_NONE ||
              v->u.tex.first_level == v->u.tex.last_level)) {
            /* s and t only, LINEAR both ways: the TPU's own filter */
            if (bs->mag_img_filter == PIPE_TEX_FILTER_LINEAR &&
                bs->min_img_filter == PIPE_TEX_FILTER_LINEAR &&
                !(k->border >> (3 * unit + 2) & 1) &&
                v->target != PIPE_TEXTURE_3D && unit < SGX_K_TEXSIZE_UNITS)
               k->border_lin |= 1u << unit;
            else if (!zb)
               k->srgb_filter |= 1u << unit;
         }
      }
      /* float planes, which the TPU doesn't filter: a LINEAR filter's texels
       * are taken in the shader.  The LOD-aware path (lower_plane_filter)
       * needs levels to choose between; on a texture sampled at a single
       * level it moves the taps to txl's at a shader-worked LOD and filters
       * the wrong texels (dEQP-GLES3 filtering.2d.formats.*_linear: 900-1900
       * invalid pixels).  Those units keep the one-level path
       * (lower_srgb_filter), which was correct before LOD lowering; a volume
       * has no one-level taps there, so it takes lower_plane_filter (one
       * level, LOD 0) even when its view has a single level. */
      if (sgx_tex_float_planes(v->format) && !n16) {
         const struct pipe_sampler_state *ss = samplers[unit];
         bool mag = ss && ss->mag_img_filter == PIPE_TEX_FILTER_LINEAR;
         bool min = ss && ss->min_img_filter == PIPE_TEX_FILTER_LINEAR;
         bool mip = ss && ss->min_mip_filter == PIPE_TEX_MIPFILTER_LINEAR;
         bool mipped = ss && ss->min_mip_filter != PIPE_TEX_MIPFILTER_NONE &&
                       v->u.tex.last_level > v->u.tex.first_level;
         bool vol = v->texture->target == PIPE_TEXTURE_3D;
         bool vol_ok = vol && !host;

         if (((mipped && !vol) || vol_ok) && (mag || min || mip)) {
            k->plane |= 1u << unit;
            if (mag)
               k->plane_mag |= 1u << unit;
            if (min)
               k->plane_min |= 1u << unit;
            if (mipped) {
               k->plane_mipped |= 1u << unit;
               if (mip)
                  k->plane_mip |= 1u << unit;
               /* GLES 2.0's reference cuts magnification at half a level;
                * GLES 3.0's at 0 (the sampler's seamless flag, as for
                * lower_es2_mag) */
               if (mag && !min && !ss->seamless_cube_map)
                  k->plane_half |= 1u << unit;
            }
         } else if (!mipped && (mag || min) && (!vol || host)) {
            k->srgb_filter |= 1u << unit;
         }
      }
      /* one F32 word a texel (tex_f32): depth, and R32 (raw); RG32 and
       * RGBA32 a read a plane (tex_r32x2 / x4) */
      /* F16 pairs: a read a plane, two channels each (tex_f16) */
      if (half) {
         k->f16x2 |= 1u << unit;
         if (sgx_tex_raw32(v->texture->format) == 1)
            k->f16_one |= 1u << unit;
      } else if (sgx_tex_raw32(v->format) == 1 && !n16) {
         k->depth |= 1u << unit;
      }
      if (sgx_tex_raw32(v->format) == 4 && !n16 && !half)
         k->r32x4 |= 1u << unit;
      else if (sgx_tex_raw32(v->format) == 2 && !n16 && !half)
         k->r32x2 |= 1u << unit;
      if (sgx_tex_depth(v->format)) {
         const struct pipe_sampler_state *ss = samplers[unit];

         k->depth |= 1u << unit;
         host_tiled = sgx_screen(v->texture->screen)->core->host_tiled;
         /* the compare function, for a program that keeps its compares in
          * the shader (a cube's shadow sample, or any on the SGX530:
          * lower_shadow_in_shader): PIPE_FUNC + 1, 0 LEQUAL.  Every shadow
          * unit's, as that program compares its 2D samples there too;
          * cleared below where the compares are the sampler's */
         if (ss && ss->compare_mode == PIPE_TEX_COMPARE_R_TO_TEXTURE) {
            k->compare[unit] = ss->compare_func + 1;
            any_compare = true;
         }
         /* a shadow sample: a fixed-point depth's reference is clamped (an
          * F32 one's isn't), and a LINEAR sampler's four comparisons are the
          * shader's (lower_shadow_sample, lower_shadow_filter) */
         if (ss && ss->compare_mode == PIPE_TEX_COMPARE_R_TO_TEXTURE) {
            /* (a cube's compare stays in the shader: compare[] is what
             * that program compiles with) */
            if (v->target == PIPE_TEXTURE_CUBE)
               any_cmp = true;
            if (!util_format_is_float(v->format))
               k->ref_clamp |= 1u << unit;
            /* The TPU does not filter the F32 depth nor the compare's
             * result: a LINEAR sampler's four comparisons and their mix
             * are the shader's (lower_shadow_filter).  With a NEAREST
             * in-level minifier and a LINEAR magnifier the four taps are
             * only for magnification; a minified sample keeps one compare
             * (lower_shadow_filter decides it from the LOD).  SGX530 keeps
             * every compare in the shader (host_tiled) and never takes
             * either path.  The taps cost about 4x one compare, so they
             * are opt-in (SGX_DEBUG=shadowpcf, driconf sgx_shadow_pcf):
             * by default a LINEAR compare is the nearest texel's. */
            if (!host_tiled && (sgx_drv_debug & SGX_DEBUG_SHADOW_PCF) &&
                ss->mag_img_filter == PIPE_TEX_FILTER_LINEAR) {
               if (ss->min_img_filter == PIPE_TEX_FILTER_LINEAR)
                  k->shadow_lin |= 1u << unit;
               else
                  k->shadow_lin_mag |= 1u << unit;
               /* The TPU walks neither a depth chain nor the four compares
                * of two levels: the program picks the level from the LOD
                * and blends the compares of the two levels a LINEAR mip
                * filter uses.  An explicit LOD makes that possible on a full
                * chain too, where lod_ctl_unit() alone would leave it to the
                * TPU.  Only along with the four taps: without them the
                * single compare stays the sampler's, as dev. */
               if (!host_tiled && unit < SGX_K_LOD_UNITS &&
                   unit < SGX_K_TEXSIZE_UNITS &&
                   ss->min_mip_filter != PIPE_TEX_MIPFILTER_NONE &&
                   v->u.tex.last_level > v->u.tex.first_level) {
                  k->shadow_mip |= 1u << unit;
                  if (ss->min_mip_filter == PIPE_TEX_MIPFILTER_LINEAR)
                     k->shadow_mip_lin |= 1u << unit;
                  k->lod_ctl |= 1u << unit;
               }
            }
         }
      }
      /* An X8 color format is sampled as its alpha twin (sgx_tex_format), so
       * the X byte would come back as alpha: GL reads it as 1.  The state
       * tracker's views say so in their swizzle, u_blitter's source views
       * don't (a CopyTexSubImage from an XRGB window drawn on the GPU took
       * the X byte, 0, as alpha: Minecraft's title-screen panorama) */
      unsigned sw[4] = {v->swizzle_r, v->swizzle_g, v->swizzle_b, v->swizzle_a};

      if (util_format_get_blocksize(v->format) == 4 &&
          !util_format_has_alpha(v->format) &&
          !util_format_is_depth_or_stencil(v->format) &&
          util_format_description(v->format)->channel[3].type ==
             UTIL_FORMAT_TYPE_VOID) {
         for (unsigned c = 0; c < 4; c++)
            if (sw[c] == PIPE_SWIZZLE_W)
               sw[c] = PIPE_SWIZZLE_1;
      }
      /* An imported video plane comes back as L8 (L, L, L, 1) or LA88
       * (L, L, L, A): GL's R8 is (r, 0, 0, 1) and RG8 (r, g, 0, 1), g being
       * the second byte, A */
      if (plane) {
         static const uint8_t r8[4] = {PIPE_SWIZZLE_X, PIPE_SWIZZLE_0,
                                       PIPE_SWIZZLE_0, PIPE_SWIZZLE_1};
         static const uint8_t rg8[4] = {PIPE_SWIZZLE_X, PIPE_SWIZZLE_W,
                                        PIPE_SWIZZLE_0, PIPE_SWIZZLE_1};
         const uint8_t *m =
            plane == SGX_TEXSTATE_FORMAT_L8 ? r8 : rg8;

         for (unsigned c = 0; c < 4; c++)
            if (sw[c] <= PIPE_SWIZZLE_W)
               sw[c] = m[sw[c]];
      }
      /* XYZW: none, 0 */
      if (sw[0] != PIPE_SWIZZLE_X || sw[1] != PIPE_SWIZZLE_Y ||
          sw[2] != PIPE_SWIZZLE_Z || sw[3] != PIPE_SWIZZLE_W) {
         /* b15 marks one: XXXX packs to 0 */
         k->swz[unit] = 0x8000 | sw[0] | sw[1] << 3 | sw[2] << 6 | sw[3] << 9;
         any_swz = true;
      }
   }
   /* a unit filtered in the program (float planes) takes the border a tap;
    * its GL_CLAMP axes keep the edge clamp (the taps would put the border
    * in past the edge) */
   k->border_lin &= ~k->srgb_filter;
   /* (each pass below only clears: with nothing to clear it is skipped) */
   for (unsigned u = 0; k->gl_clamp && u < SGX_K_BORDER_UNITS; u++) {
      if (!(k->border_lin >> u & 1)) {
         k->border &= ~(k->gl_clamp & (7ull << (3 * u)));
         k->gl_clamp &= ~(7ull << (3 * u));
      }
   }
   /* (depth alone, as before: a depth unit is not B, G, R, A either) */
   /* (a .pcf compare's function is T3's: no variant a function, but where
    * the program compares with the border, lower_shadow_border) */
   if (any_compare && !any_cmp && !host_tiled) {
      for (unsigned u = 0; u < PIPE_MAX_SAMPLERS; u++) {
         if (u >= SGX_K_BORDER_UNITS || !(k->border >> (3 * u) & 7))
            k->compare[u] = 0;
      }
   }
   return k->srgb || k->srgb_filter || k->plane || any_swz || k->not_bgra ||
          k->r32x4 || k->r32x2 || k->srgb16 || k->snorm || k->wrap_rep ||
          k->wrap_mir || k->wrap_r_rep || k->wrap_r_mir || k->border ||
          k->dep_mip || k->lod_ctl || k->es2_mag || k->seamless || any_buf ||
          k->f16x2 ||
          (!host_tiled && (any_cmp || k->ref_clamp ||
                           k->shadow_lin || k->shadow_lin_mag));
}

static bool
tex_key_is(const struct sgx_pipe_shader *v, const struct tex_key *k)
{
   return v->srgb == k->srgb && v->srgb_filter == k->srgb_filter &&
          v->plane == k->plane && v->plane_mag == k->plane_mag &&
          v->plane_min == k->plane_min && v->plane_mip == k->plane_mip &&
          v->plane_mipped == k->plane_mipped &&
          v->plane_half == k->plane_half && v->not_bgra == k->not_bgra &&
          v->depth == k->depth && v->r32x4 == k->r32x4 &&
          v->r32x2 == k->r32x2 && v->srgb16 == k->srgb16 &&
          v->n16_one == k->n16_one && v->n16_snorm == k->n16_snorm &&
          v->n16_pds == k->n16_pds && v->f16x2 == k->f16x2 &&
          v->f16_one == k->f16_one && v->snorm == k->snorm &&
          v->wrap_rep == k->wrap_rep && v->wrap_mir == k->wrap_mir &&
          v->wrap_r_rep == k->wrap_r_rep && v->wrap_r_mir == k->wrap_r_mir &&
          v->border == k->border && v->gl_clamp == k->gl_clamp &&
          v->border_lin == k->border_lin && v->border_zero == k->border_zero &&
          !memcmp(v->compare, k->compare, sizeof(k->compare)) &&
          v->ref_clamp == k->ref_clamp && v->shadow_lin == k->shadow_lin &&
          v->shadow_lin_mag == k->shadow_lin_mag &&
          v->shadow_mip == k->shadow_mip &&
          v->shadow_mip_lin == k->shadow_mip_lin &&
          !memcmp(v->swz, k->swz, sizeof(k->swz)) && v->dep_mip == k->dep_mip &&
          v->lod_ctl == k->lod_ctl && v->es2_mag == k->es2_mag &&
          v->seamless == k->seamless && v->seam_base == k->seam_base &&
          !memcmp(v->seam_filt, k->seam_filt, sizeof(k->seam_filt)) &&
          v->npot == k->npot && v->npot_lin == k->npot_lin &&
          v->npot_cube == k->npot_cube && v->cube_strided == k->cube_strided &&
          v->poly_off == k->poly_off && v->line_clamp == k->line_clamp &&
          v->ofs == k->ofs && v->ofs_lin == k->ofs_lin &&
          !memcmp(v->buf_fmt, k->buf_fmt, sizeof(k->buf_fmt));
}

static void
tex_key_set(struct sgx_pipe_shader *v, const struct tex_key *k)
{
   v->srgb = k->srgb;
   v->srgb_filter = k->srgb_filter;
   v->plane = k->plane;
   v->plane_mag = k->plane_mag;
   v->plane_min = k->plane_min;
   v->plane_mip = k->plane_mip;
   v->plane_mipped = k->plane_mipped;
   v->plane_half = k->plane_half;
   memcpy(v->swz, k->swz, sizeof(k->swz));
   v->not_bgra = k->not_bgra;
   v->depth = k->depth;
   v->r32x4 = k->r32x4;
   v->r32x2 = k->r32x2;
   v->srgb16 = k->srgb16;
   v->n16_one = k->n16_one;
   v->n16_snorm = k->n16_snorm;
   v->n16_pds = k->n16_pds;
   v->f16x2 = k->f16x2;
   v->f16_one = k->f16_one;
   v->snorm = k->snorm;
   v->wrap_rep = k->wrap_rep;
   v->wrap_mir = k->wrap_mir;
   v->wrap_r_rep = k->wrap_r_rep;
   v->wrap_r_mir = k->wrap_r_mir;
   v->border = k->border;
   v->gl_clamp = k->gl_clamp;
   v->border_lin = k->border_lin;
   v->border_zero = k->border_zero;
   memcpy(v->compare, k->compare, sizeof(k->compare));
   v->ref_clamp = k->ref_clamp;
   v->shadow_lin = k->shadow_lin;
   v->shadow_lin_mag = k->shadow_lin_mag;
   v->shadow_mip = k->shadow_mip;
   v->shadow_mip_lin = k->shadow_mip_lin;
   v->dep_mip = k->dep_mip;
   v->lod_ctl = k->lod_ctl;
   v->es2_mag = k->es2_mag;
   v->seamless = k->seamless;
   v->seam_base = k->seam_base;
   memcpy(v->seam_filt, k->seam_filt, sizeof(k->seam_filt));
   v->npot = k->npot;
   v->npot_lin = k->npot_lin;
   v->npot_cube = k->npot_cube;
   v->cube_strided = k->cube_strided;
   v->ofs = k->ofs;
   v->ofs_lin = k->ofs_lin;
   v->poly_off = k->poly_off;
   v->line_clamp = k->line_clamp;
   memcpy(v->buf_fmt, k->buf_fmt, sizeof(k->buf_fmt));
}

/* vs_for: the vertex shader for fs's sets (NULL: its own), these input
 * formats and points; and with vertex texture fetch, for the views and
 * samplers bound to its units (tex_key) */
static struct sgx_pipe_shader *
vs_for(struct sgx_context *ctx, struct sgx_pipe_shader *vs,
       const struct sgx_pipe_shader *fs, const uint8_t *vtx_fmt, bool points,
        bool clip_halfz, bool poly_off, unsigned line_clamp)
{
   static const uint8_t f32x4[16];
   const struct sgx_varyings *vary = fs && fs->vary ? fs->vary : vs->vary;
   struct sgx_pipe_shader **slot;
   struct tex_key k;
   bool tex =
      vs->nir &&
      tex_key_of(vs->nir, 0, vs->offset_units,
                 ctx->base.screen->shader_caps[MESA_SHADER_VERTEX].integers,
                 sgx_vtx_views(ctx), sgx_vtx_samplers(ctx), &k);

   /* the depth clamp: z kept inside, and the fragment variant's varying
    * (lower_dclamp_vs) */
   uint8_t dclamp =
      !ctx->rasterizer || ctx->rasterizer->base.depth_clip_near ? 0
      : fs && fs->dclamp                                         ? 2
                                                                 : 1;

   if (!vtx_fmt)
      vtx_fmt = f32x4;
   points = points && vs->writes_psize;
   /* points in a supersampled render: twice the size (lower_ss) */
   bool ss = points && sgx_ss(ctx) > 1;
   if ((!vs->vary || !vary || same_varyings(vs->vary, vary)) &&
        !memcmp(vtx_fmt, f32x4, sizeof(f32x4)) && !points && !tex &&
        !clip_halfz && !poly_off && !line_clamp && !dclamp)
      return vs;
   if (!tex)
      memset(&k, 0, sizeof(k));
   k.poly_off = poly_off;
   k.line_clamp = line_clamp;
   for (unsigned i = 0; i < ARRAY_SIZE(vs->variants_vs); i++) {
      struct sgx_pipe_shader *v = vs->variants_vs[i];

      if (v && v->points == points && v->ss == ss &&
          v->clip_halfz == clip_halfz && v->dclamp == dclamp &&
          (!vary || (same_varyings(v->vary, vary) &&
                     v->vary->point_size == vary->point_size)) &&
          !memcmp(v->vtx_fmt, vtx_fmt, sizeof(v->vtx_fmt)) && tex_key_is(v, &k))
         return v;
   }
   if (!vs->nir)
      return NULL;
   /* the oldest goes */
   slot = &vs->variants_vs[vs->next_variant_vs++ % ARRAY_SIZE(vs->variants_vs)];
   destroy_variant(ctx, *slot);
   if (!(*slot = CALLOC_STRUCT(sgx_pipe_shader)))
      return NULL;
   (*slot)->discard_pa = -1;
   (*slot)->depth_pa = -1;
   (*slot)->points = points;
   (*slot)->ss = ss;
   (*slot)->clip_halfz = clip_halfz;
   (*slot)->dclamp = dclamp;
   (*slot)->gs_pass = vs->gs_pass;
   (*slot)->gs_ubase = vs->gs_ubase;
   (*slot)->gs_ubo_base = vs->gs_ubo_base;
   (*slot)->gs_copy = vs->gs_copy;
   (*slot)->gs_copy_ld = vs->gs_copy_ld;
   tex_key_set(*slot, &k);
   if (!compile_shader(ctx, *slot, vs->nir, fs ? fs->vary : NULL, k.srgb,
                       k.srgb_filter, k.swz, k.not_bgra, vtx_fmt, points,
                       k.depth, k.compare, k.ref_clamp, k.shadow_lin, 0,
                       k.es2_mag, false,
                       (poly_off ? SGX_POS_POLY_OFF : 0) |
                          (line_clamp == SGX_LINE_ENDS   ? SGX_POS_LINE_ENDS
                           : line_clamp == SGX_LINE_ALONE ? SGX_POS_LINE_CLAMP
                                                          : 0)) ||
       !(*slot)->prog.code) {
      FREE((*slot)->vary);
      FREE(*slot);
      *slot = NULL;
   }
   return *slot;
}

/* the texture units a shader samples (all, when it isn't known) */
uint32_t
sgx_fs_textures_used(const struct sgx_pipe_shader *fs)
{
   uint32_t mask = 0;
   unsigned unit;

   if (fs->kind != SGX_SHADER_COMPILED || !fs->nir)
      return ~0u;
   BITSET_FOREACH_SET (unit, fs->nir->info.textures_used, PIPE_MAX_SAMPLERS)
      mask |= 1u << unit;
   return mask;
}

uint32_t
sgx_shader_query_units(const struct sgx_pipe_shader *so)
{
   return so ? so->query_units : 0;
}

static struct sgx_pipe_shader *
fs_for(struct sgx_context *ctx, struct sgx_pipe_shader *fs, bool lines)
{
   struct sgx_pipe_shader **slot;
   struct tex_key k;
   uint8_t rt_int = 0, rt_srgb = 0;
   struct pipe_rt_blend_state rt_blend;
   float rt_blend_color[4] = {0};
   /* MRT: a variant a color buffer (remap_outputs) */
   uint8_t rt_target =
      ctx->framebuffer.nr_cbufs > 1 ? ctx->rt_index + 1 : 0;

   /* the sample coverage's dither (sgx_draw_vbo): only a draw that needs it
    * compiles this variant */
   bool cov = ctx->cov_need && !lines;
   /* a supersampled render into a multisample texture (lower_ss): a compiled
    * program's variant; st's builtins read no position, derivative or LOD */
   bool ss = sgx_ss(ctx) > 1 && fs->kind == SGX_SHADER_COMPILED;
   /* ARB_depth_clamp: the depth written clamped (lower_dclamp_fs), where a
    * depth buffer sees it (st's PBO draws clamp, into color alone) */
   bool dclamp = ctx->rasterizer && !ctx->rasterizer->base.depth_clip_near &&
                 ctx->framebuffer.zsbuf.texture &&
                 util_format_has_depth(
                    util_format_description(ctx->framebuffer.zsbuf.format));
   /* st's fixed color programs send a vec4 float to the builtin fragment
    * program; PBE 3 needs the packed word, so even they take a variant.
    * (a host-tiled core renders no RGB565: sgx_resource_target) */
   bool rt_565 = sgx_cbuf(ctx)->texture &&
                 sgx_cbuf(ctx)->format == PIPE_FORMAT_B5G6R5_UNORM &&
                 !sgx_screen(ctx->base.screen)->core->host_tiled;

   if (!fs->nir)
      return fs;
   /* st's fixed color programs (FS_CONSTANT, FS_UNIFORM) draw with a builtin
    * that can't discard: the coverage compiles the shader's own NIR instead */
   if (fs->kind != SGX_SHADER_COMPILED && !cov && !rt_565 && !dclamp)
      return fs;
   /* an integer color buffer takes its own packing (pack_int_outputs), and
    * a float planar one its channel's F32 word a plane */
   if (sgx_cbuf(ctx)->texture &&
       (util_format_is_pure_integer(sgx_cbuf(ctx)->format) ||
        sgx_tex_raw32(sgx_cbuf(ctx)->format)))
      rt_int = sgx_tex_raw32(sgx_cbuf(ctx)->format) > 1
                  ? 3 + ctx->rt_plane /* a plane: channel rt_plane */
               : sgx_tex_raw32(sgx_cbuf(ctx)->format) ? 2
                                                                 : 1;
   bool rt_ufloat =
      rt_int && sgx_cbuf(ctx)->format == PIPE_FORMAT_R11G11B10_FLOAT;
   bool rt_half = rt_int && sgx_tex_half_pairs(sgx_cbuf(ctx)->format);
   bool rt_sint =
      rt_int == 1 && util_format_is_pure_sint(sgx_cbuf(ctx)->format);
   enum pipe_format rt_unorm =
      rt_int && sgx_tex_unorm_planes(sgx_cbuf(ctx)->format)
         ? sgx_cbuf(ctx)->format
         : PIPE_FORMAT_NONE;
   uint8_t rt_dst_alpha = 0;
   /* an sRGB color buffer: encoded, and blended in the program
    * (lower_srgb_output), with the blend the variant's */
   memset(&rt_blend, 0, sizeof(rt_blend));
   bool srgb =
      sgx_cbuf(ctx)->texture && util_format_is_srgb(sgx_cbuf(ctx)->format);
   /* a float word or plane: blended in the program too (blend_plane), with
    * the color unclamped */
   bool fblend =
      rt_int >= 2 && !util_format_is_pure_integer(sgx_cbuf(ctx)->format);
   if (srgb || fblend) {
      unsigned br = sgx_blend_rt(ctx->blend, ctx->rt_index);

      rt_srgb = srgb ? 1 : 0;
      if (ctx->blend && ctx->blend->base.rt[br].blend_enable) {
         const struct pipe_rt_blend_state *rb = &ctx->blend->base.rt[br];
         unsigned f[4] = {rb->rgb_src_factor, rb->rgb_dst_factor,
                          rb->alpha_src_factor, rb->alpha_dst_factor};

         rt_srgb = srgb ? 2 : 0;
         rt_blend.blend_enable = 1;
         rt_blend.rgb_func = rb->rgb_func;
         rt_blend.rgb_src_factor = rb->rgb_src_factor;
         rt_blend.rgb_dst_factor = rb->rgb_dst_factor;
         rt_blend.alpha_func = rb->alpha_func;
         rt_blend.alpha_src_factor = rb->alpha_src_factor;
         rt_blend.alpha_dst_factor = rb->alpha_dst_factor;
         /* an R, G or B plane whose factors read the destination alpha:
          * the format's alpha plane */
         const struct util_format_description *fd =
            util_format_description(sgx_cbuf(ctx)->format);
         unsigned ap = fd->swizzle[3];

         /* (an F16-pair one's alpha is in plane ap / 2) */
         unsigned apl = rt_half ? ap / 2 : ap;
         if (rt_int >= 3 && ap <= PIPE_SWIZZLE_W && rt_int - 3u != apl) {
            for (unsigned i = 0; i < 2; i++) {
               if (f[i] == PIPE_BLENDFACTOR_SRC_ALPHA_SATURATE ||
                   util_blendfactor_without_invert(f[i]) ==
                      PIPE_BLENDFACTOR_DST_ALPHA)
                  rt_dst_alpha = 1 + apl;
            }
         }
         /* the blend color, clamped for sRGB and RGB10_A2 (fixed point),
          * only when read */
         for (unsigned i = 0; i < 4; i++) {
            unsigned u = util_blendfactor_without_invert(f[i]);

            if (u == PIPE_BLENDFACTOR_CONST_COLOR ||
                u == PIPE_BLENDFACTOR_CONST_ALPHA) {
               for (unsigned c = 0; c < 4; c++)
                  rt_blend_color[c] =
                     srgb || rt_unorm
                        ? CLAMP(ctx->blend_color.color[c], 0.0f, 1.0f)
                          : ctx->blend_color.color[c];
            }
         }
      }
   }
   if (!tex_key_of(fs->nir, fs->dep_lod_units, fs->offset_units,
                   ctx->base.screen->shader_caps[MESA_SHADER_FRAGMENT].integers,
                   ctx->views, ctx->samplers, &k) &&
       !rt_int && !rt_565 && !rt_target && !rt_srgb && !lines && !cov &&
       !dclamp && !ss)
      return fs;
   for (unsigned i = 0; i < ARRAY_SIZE(fs->variants_srgb); i++) {
      if (fs->variants_srgb[i] && tex_key_is(fs->variants_srgb[i], &k) &&
          fs->variants_srgb[i]->rt_int == rt_int &&
          fs->variants_srgb[i]->rt_ufloat == rt_ufloat &&
          fs->variants_srgb[i]->rt_half == rt_half &&
          fs->variants_srgb[i]->rt_sint == rt_sint &&
          fs->variants_srgb[i]->rt_565 == rt_565 &&
          fs->variants_srgb[i]->rt_unorm == rt_unorm &&
          fs->variants_srgb[i]->rt_dst_alpha == rt_dst_alpha &&
          fs->variants_srgb[i]->rt_target == rt_target &&
          fs->variants_srgb[i]->rt_srgb == rt_srgb &&
          fs->variants_srgb[i]->no_discard == lines &&
          fs->variants_srgb[i]->cov == cov && fs->variants_srgb[i]->ss == ss &&
          fs->variants_srgb[i]->dclamp == dclamp &&
          !memcmp(&fs->variants_srgb[i]->rt_blend, &rt_blend,
                  sizeof(rt_blend)) &&
          !memcmp(fs->variants_srgb[i]->rt_blend_color, rt_blend_color,
                  sizeof(rt_blend_color))) {
         if (fs->variants_srgb[i]->failed)
            return fs->kind != SGX_SHADER_COMPILED ? fs : NULL;
         return fs->variants_srgb[i];
      }
   }
   /* the oldest goes */
   slot = &fs->variants_srgb[fs->next_variant_srgb++ %
                             ARRAY_SIZE(fs->variants_srgb)];
   destroy_variant(ctx, *slot);
   if (!(*slot = CALLOC_STRUCT(sgx_pipe_shader)))
      return NULL;
   (*slot)->discard_pa = -1;
   (*slot)->depth_pa = -1;
   tex_key_set(*slot, &k);
   (*slot)->rt_int = rt_int;
   (*slot)->rt_ufloat = rt_ufloat;
   (*slot)->rt_half = rt_half;
   (*slot)->rt_sint = rt_sint;
   (*slot)->rt_565 = rt_565;
   (*slot)->rt_unorm = rt_unorm;
   (*slot)->rt_dst_alpha = rt_dst_alpha;
   (*slot)->rt_target = rt_target;
   (*slot)->rt_srgb = rt_srgb;
   (*slot)->no_discard = lines;
   (*slot)->cov = cov;
   (*slot)->ss = ss;
   (*slot)->dclamp = dclamp;
   memcpy(&(*slot)->rt_blend, &rt_blend, sizeof(rt_blend));
   memcpy((*slot)->rt_blend_color, rt_blend_color, sizeof(rt_blend_color));
   if (k.plane)
      SGX_DBG(DRAW,
              "fragment variant: units %#x filter float planes in the shader "
              "at the LOD from derivatives (lower_plane_filter)\n",
              k.plane);
   if (k.lod_ctl)
      SGX_DBG(
         DRAW,
         "fragment variant: units %#x take an explicit LOD for their sampler's bias and clamps (lower_lod_ctl)\n",
         k.lod_ctl);
   if (k.dep_mip)
      SGX_DBG(DRAW,
              "fragment variant: units %#x take their LOD from derivatives (lower_dep_lod)\n",
              k.dep_mip);
   (*slot)->no_pds_samples = fs->no_pds_samples;

   /* A float-plane filter that doesn't fit the temporaries (no spilling
    * yet) gives up a step at a time so the draw still renders: the blend
    * between levels (the nearer level's taps), then the filter (the TPU's
    * own unfiltered sample).  The variant keeps the key it was asked for;
    * one that still doesn't compile is kept as failed. */
   /* (a copy on the heap: tens of KB, and the app's thread compiling it may
    * have a small stack) */
   struct sgx_pipe_shader *asked = malloc(sizeof(*asked));

   if (!asked) {
      (*slot)->failed = true;
      return fs->kind != SGX_SHADER_COMPILED ? fs : NULL;
   }
   *asked = **slot;

   for (unsigned step = 0;; step++) {
      if (compile_shader(ctx, *slot, fs->nir, NULL, k.srgb, k.srgb_filter,
                         k.swz, k.not_bgra, NULL, false, k.depth, k.compare,
                         k.ref_clamp, k.shadow_lin, k.dep_mip, k.es2_mag, cov,
                         false) &&
          (*slot)->code)
         break;
      free((*slot)->code);
      free((*slot)->code1);
      FREE((*slot)->vary);
      **slot = *asked;
      if (step == 0 && asked->plane_mip) {
         (*slot)->plane_mip = 0;
         fprintf(stderr,
                 "sgx: units %#x filter one level only (out of "
                 "temporaries)\n",
                 asked->plane_mip);
      } else if (step < 2 && asked->plane) {
         (*slot)->plane = (*slot)->plane_mag = (*slot)->plane_min = 0;
         (*slot)->plane_mip = (*slot)->plane_mipped = 0;
         (*slot)->plane_half = 0;
         fprintf(stderr,
                 "sgx: units %#x sampled unfiltered (out of "
                 "temporaries)\n",
                 asked->plane);
         step = 1;
      } else {
         (*slot)->failed = true;
         break;
      }
   }
   if (!(*slot)->failed) {
      (*slot)->plane = asked->plane;
      (*slot)->plane_mag = asked->plane_mag;
      (*slot)->plane_min = asked->plane_min;
      (*slot)->plane_mip = asked->plane_mip;
      (*slot)->plane_mipped = asked->plane_mipped;
      (*slot)->plane_half = asked->plane_half;
      free(asked);
      return *slot;
   }
   free(asked);
   /* (a fixed program the dither couldn't compile: drawn as it was) */
   return fs->kind != SGX_SHADER_COMPILED ? fs : NULL;
}

struct sgx_pipe_shader *
sgx_vs_for(struct sgx_context *ctx, struct sgx_pipe_shader *vs,
           const struct sgx_pipe_shader *fs, const uint8_t *vtx_fmt,
            bool points, bool clip_halfz, bool poly_off, unsigned line_clamp)
{
   static const uint8_t f32x4[16];
   const uint8_t *fmt = vtx_fmt ? vtx_fmt : f32x4;
   struct sgx_pipe_shader *v;

   if (ctx->vs_memo.out && ctx->vs_memo.gen == ctx->vs_gen &&
       ctx->vs_memo.vs == vs && ctx->vs_memo.fs == fs &&
        ctx->vs_memo.points == points && ctx->vs_memo.clip_halfz == clip_halfz &&
        ctx->vs_memo.poly_off == poly_off &&
        ctx->vs_memo.line_clamp == line_clamp &&
        !memcmp(ctx->vs_memo.vtx_fmt, fmt, sizeof(ctx->vs_memo.vtx_fmt)))
       return ctx->vs_memo.out;
   v = vs_for(ctx, vs, fs, vtx_fmt, points, clip_halfz, poly_off, line_clamp);
   /* (the counter after the lookup: a variant it compiled may have ended
    * another) */
   ctx->vs_memo.gen = ctx->vs_gen;
   ctx->vs_memo.vs = vs;
   ctx->vs_memo.fs = fs;
   ctx->vs_memo.points = points;
   ctx->vs_memo.clip_halfz = clip_halfz;
   ctx->vs_memo.poly_off = poly_off;
   ctx->vs_memo.line_clamp = line_clamp;
   memcpy(ctx->vs_memo.vtx_fmt, fmt, sizeof(ctx->vs_memo.vtx_fmt));
   ctx->vs_memo.out = v;
   return v;
}

struct sgx_pipe_shader *
sgx_fs_for(struct sgx_context *ctx, struct sgx_pipe_shader *fs, bool lines)
{
   struct sgx_pipe_shader *v;

   if (ctx->fs_memo.out && ctx->fs_memo.gen == ctx->fs_gen &&
       ctx->fs_memo.fs == fs && ctx->fs_memo.rt_index == ctx->rt_index &&
       ctx->fs_memo.rt_plane == ctx->rt_plane && ctx->fs_memo.lines == lines)
      return ctx->fs_memo.out;
   v = fs_for(ctx, fs, lines);
   ctx->fs_memo.gen = ctx->fs_gen;
   ctx->fs_memo.fs = fs;
   ctx->fs_memo.rt_index = ctx->rt_index;
   ctx->fs_memo.rt_plane = ctx->rt_plane;
   ctx->fs_memo.lines = lines;
   ctx->fs_memo.out = v;
   return v;
}

struct sgx_pipe_shader *
sgx_fs_for_ht(struct sgx_context *ctx, struct sgx_pipe_shader *fs)
{
   struct sgx_pipe_shader **slot;
   uint32_t m = 0;
   unsigned unit;

   if (!fs->ht_nir)
      return fs;
   BITSET_FOREACH_SET (unit, fs->ht_nir->info.textures_used, SGX_K_TEXSIZE_UNITS) {
      const struct pipe_sampler_view *v = ctx->views[unit];

      if (v && v->target == PIPE_TEXTURE_CUBE && sgx_tex_npot_cube(v->texture))
         m |= 1u << unit;
   }
   if (!m)
      return fs;
   for (unsigned i = 0; i < ARRAY_SIZE(fs->variants_srgb); i++) {
      if (fs->variants_srgb[i] && !fs->variants_srgb[i]->failed &&
          fs->variants_srgb[i]->npot_cube == m)
         return fs->variants_srgb[i];
   }
   slot = &fs->variants_srgb[fs->next_variant_srgb++ % ARRAY_SIZE(fs->variants_srgb)];
   destroy_variant(ctx, *slot);
   if (!(*slot = CALLOC_STRUCT(sgx_pipe_shader)))
      return NULL;
   (*slot)->discard_pa = -1;
   (*slot)->depth_pa = -1;
   (*slot)->npot_cube = m;
   (*slot)->ht_compiled = compile_shader(ctx, *slot, fs->ht_nir, NULL, 0, 0, NULL, 0, NULL,
                                         false, 0, NULL, 0, 0, 0, 0, false, false);
   if (!(*slot)->ht_compiled) {
      destroy_variant(ctx, *slot);
      *slot = NULL;
   }
   return *slot;
}

/* the compiled fragment shader's program with its color blended (b), or
 * without (NULL), for a 4x target (ms4) or not; 0 when there is none */

uint32_t
sgx_fs_program(struct sgx_context *ctx, struct sgx_pipe_shader *so,
               const struct sgxws_blend *b, bool ms4, uint32_t *doutu1)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   /* a host-tiled discard: each variant its own DOUTU word 1 (phase 1's
    * entry, sgxws_ht_upload_fs) */
   int plane = screen->core->host_tiled && so->ht_prog.doutu1 ? so->ht_plane : -1;
   uint32_t va, d1 = 0, dummy;

   if (!doutu1)
      doutu1 = &dummy;
   /* only a discard's program differs on a 4x target */
   ms4 = ms4 && so->discard_pa >= 0;
   if (!b && !ms4) {
      *doutu1 = so->ht_prog.doutu1;
      return so->prog.code;
   }
   for (unsigned i = 0; i < so->n_variants; i++) {
      if (so->variants[i].blended == !!b && so->variants[i].ms4 == ms4 &&
          (!b || !memcmp(&so->variants[i].key, b, sizeof(*b)))) {
         *doutu1 = so->variants[i].doutu1;
         return so->variants[i].code;
      }
   }
   if (!so->code)
      return 0;
   simple_mtx_lock(&screen->lock);
   struct sgxws_fs_feedback fb = {so->discard_pa, so->depth_pa, ms4};
   va = screen->core->host_tiled
           ? sgxws_ht_upload_fs(ctx->hw, so->code, so->n_code, so->color_reg, b, plane,
                                plane >= 0 ? &d1 : NULL)
        : so->code1 && so->discard_pa >= 0
           ? sgxws_upload_fs_split(ctx->hw, so->code, so->n_code, so->code1,
                                   so->n_code1, so->color_reg, b, &fb,
                                   so->temps)
           : sgxws_upload_fs(ctx->hw, so->code, so->n_code, so->color_reg, b,
                             &fb, so->temps);
   /* past the table's size, the slots are reused in turn, their programs
    * freed (dEQP's fragment_ops.interaction draws one shader with dozens of
    * blends) */
   if (va) {
      unsigned i = so->n_variants < ARRAY_SIZE(so->variants)
                      ? so->n_variants++
                      : so->next_variant++ % ARRAY_SIZE(so->variants);

      sgxws_code_free(ctx->hw, so->variants[i].code); /* 0: a new slot */
      so->variants[i].key = b ? *b : (struct sgxws_blend){0};
      so->variants[i].blended = b;
      so->variants[i].ms4 = ms4;
      so->variants[i].code = va;
      so->variants[i].doutu1 = d1;
   }
   *doutu1 = d1;
   simple_mtx_unlock(&screen->lock);
   return va;
}

/* ------------------------------------------------------------ geometry */

static void *
sgx_create_gs_state(struct pipe_context *pctx,
                    const struct pipe_shader_state *cso)
{
   struct sgx_pipe_shader *so = CALLOC_STRUCT(sgx_pipe_shader);

   if (!so)
      return NULL;
   so->id = p_atomic_inc_return(&sgx_shader_ids);
   so->nir = cso->type == PIPE_SHADER_IR_NIR
                ? cso->ir.nir
                : tgsi_to_nir(cso->tokens, pctx->screen, false);
   return so;
}

static void
sgx_bind_gs_state(struct pipe_context *pctx, void *hwcso)
{
   /* (st binds the same again) */
   if ((void *)sgx_context(pctx)->gs != hwcso)
      sgx_spec_dirty(sgx_context(pctx));
   sgx_context(pctx)->gs = hwcso;
}

static void
sgx_delete_gs_state(struct pipe_context *pctx, void *hwcso)
{
   struct sgx_pipe_shader *so = hwcso;

   for (unsigned i = 0; i < so->n_gs_variants; i++) {
      sgx_delete_shader_state(pctx, so->gs_variants[i].pass);
      sgx_delete_shader_state(pctx, so->gs_variants[i].copy);
      if (so->gs_variants[i].copy_xfb)
         sgx_delete_shader_state(pctx, so->gs_variants[i].copy_xfb);
      if (so->gs_variants[i].copy_layered)
         sgx_delete_shader_state(pctx, so->gs_variants[i].copy_layered);
   }
   FREE(so->gs_variants);
   ralloc_free(so->nir);
   FREE(so);
}

/* the vec4 slots of uniforms a shader reads: st's load_uniform, in slots
 * until sgx_create_shader_state rescales them (rescale_uniform) */
static unsigned
uniform_slots(const nir_shader *nir)
{
   unsigned n = 0;

   nir_foreach_function_impl (impl, nir) {
      nir_foreach_block (block, impl) {
         nir_foreach_instr (instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            if (in->intrinsic != nir_intrinsic_load_uniform)
               continue;
            unsigned end =
               nir_src_is_const(in->src[0])
                  ? nir_intrinsic_base(in) + nir_src_as_uint(in->src[0]) +
                       DIV_ROUND_UP(in->def.num_components, 4)
                  : nir_intrinsic_base(in) + MAX2(nir_intrinsic_range(in), 1);
            n = MAX2(n, end);
         }
      }
   }
   return n;
}

/* a compiled vertex program from a pass's NIR (NULL if it didn't compile) */
static struct sgx_pipe_shader *
gs_program(struct pipe_context *pctx, nir_shader *nir)
{
   struct pipe_shader_state cso = {.type = PIPE_SHADER_IR_NIR, .ir.nir = nir};
   struct sgx_pipe_shader *so = sgx_create_shader_state(pctx, &cso);

   if (so && so->kind != SGX_SHADER_COMPILED) {
      sgx_delete_shader_state(pctx, so);
      so = NULL;
   }
   return so;
}

const struct sgx_gs_variant *
sgx_gs_for(struct sgx_context *ctx, struct sgx_pipe_shader *vs,
           struct sgx_pipe_shader *gs, bool flatshade_first, const char **why)
{
   *why = NULL;
   for (unsigned i = 0; i < gs->n_gs_variants; i++) {
      const struct sgx_gs_variant *v = &gs->gs_variants[i];

      if (v->vs_id == vs->id && v->flatshade_first == flatshade_first)
         return v;
   }
   if (!vs->nir || vs->nir->info.stage != MESA_SHADER_VERTEX) {
      *why = "a vertex shader the pass can't read";
      return NULL;
   }

   struct sgx_gs_variant v = {.vs_id = vs->id,
                              .flatshade_first = flatshade_first};
   unsigned vec4s = 0;

   nir_foreach_shader_in_variable (var, vs->nir)
      vec4s = MAX2(vec4s, var->data.driver_location +
                             glsl_count_attribute_slots(var->type, true));
   v.record_vec4s = vec4s;
   v.vertex_id =
      BITSET_TEST(vs->nir->info.system_values_read, SYSTEM_VALUE_VERTEX_ID) ||
      BITSET_TEST(vs->nir->info.system_values_read,
                  SYSTEM_VALUE_VERTEX_ID_ZERO_BASE);

   /* the geometry shader's uniforms after the vertex shader's (the key in
    * the NIR's vec4 slots, the constants in words) */
   unsigned base = uniform_slots(vs->nir);
   if ((base + uniform_slots(gs->nir)) * 4 > SGX_K_COVERAGE) {
      *why = "the two shaders' uniforms";
      return NULL;
   }
   /* the geometry shader's texture units after the vertex shader's, all
    * within the vertex stage's (SGX_K_SIZE_UNITS: their sizes' constants) */
   const unsigned tex_base = MAX2(BITSET_LAST_BIT(vs->nir->info.textures_used),
                                  BITSET_LAST_BIT(vs->nir->info.samplers_used));
   if (tex_base + MAX2(BITSET_LAST_BIT(gs->nir->info.textures_used),
                       BITSET_LAST_BIT(gs->nir->info.samplers_used)) >
       SGX_K_SIZE_UNITS) {
      *why = "the two shaders' textures";
      return NULL;
   }
   v.tex_base = tex_base;
   /* and its uniform blocks after the vertex shader's */
   const unsigned ubo_base = vs->nir->info.num_ubos;
   if (ubo_base + gs->nir->info.num_ubos > SGX_MAX_UBOS) {
      *why = "the two shaders' uniform blocks";
      return NULL;
   }
   struct sgx_gs_pass_key key = {.k = SGX_K_GS / 4,
                                 .uniform_base = base,
                                 .tex_base = tex_base,
                                 .ubo_base = ubo_base,
                                 .record_vec4s = v.record_vec4s,
                                 .vertex_id = v.vertex_id,
                                 .flatshade_first = flatshade_first};
   nir_shader *pass = sgx_nir_gs_pass(vs->nir, gs->nir, &key, &v.info, why);

   if (!pass)
      return NULL;
   struct sgx_gs_copy_opts all = {.layer_k = -1},
                           layered = {.layer_k = SGX_K_GS / 4};
   nir_shader *copy = sgx_nir_gs_copy(gs->nir, &v.info, &all);
   v.pass = gs_program(&ctx->base, pass);
   v.copy = gs_program(&ctx->base, copy);
   /* outputs past the varying sets: a copy that loads its slots (the spill
    * input needs gathered vertices, not the slots' DMA) */
   if (v.pass && v.copy && v.copy->spill_slot) {
      sgx_delete_shader_state(&ctx->base, v.copy);
      all.load = layered.load = true;
      all.k = layered.k = SGX_K_GS / 4;
      v.copy = gs_program(&ctx->base, sgx_nir_gs_copy(gs->nir, &v.info, &all));
   }
   /* (a layered draw without its own copy draws every layer's primitives
    * into each layer) */
   if (v.pass && v.copy && (gs->nir->info.outputs_written & VARYING_BIT_LAYER))
      v.copy_layered =
         gs_program(&ctx->base, sgx_nir_gs_copy(gs->nir, &v.info, &layered));
   if (!v.pass || !v.copy) {
      if (v.pass)
         sgx_delete_shader_state(&ctx->base, v.pass);
      if (v.copy)
         sgx_delete_shader_state(&ctx->base, v.copy);
      if (v.copy_layered)
         sgx_delete_shader_state(&ctx->base, v.copy_layered);
      *why = "a geometry pass that didn't compile";
      return NULL;
   }
   v.pass->gs_pass = true;
   v.pass->gs_ubase = base * 4;
   v.pass->gs_ubo_base = ubo_base;
   v.copy->gs_copy = true;
   v.copy->gs_copy_ld = all.load;
   if (v.copy_layered) {
      v.copy_layered->gs_copy = true;
      v.copy_layered->gs_copy_ld = all.load;
   }
   /* a capture: the copy again, storing the captured outputs (setup_xfb;
    * its slots gathered on the CPU, so never the loading copy) */
   const nir_xfb_info *x = gs->nir->xfb_info;
   if (sgx_xfb() && x && x->output_count) {
      const struct sgx_gs_copy_opts fetched = {.layer_k = -1};
      nir_shader *cx = sgx_nir_gs_copy(gs->nir, &v.info, &fetched);
      size_t sz = nir_xfb_info_size(x->output_count);

      cx->xfb_info = ralloc_size(cx, sz);
      memcpy(cx->xfb_info, x, sz);
      memcpy(cx->info.xfb_stride, gs->nir->info.xfb_stride,
             sizeof(cx->info.xfb_stride));
      v.copy_xfb = gs_program(&ctx->base, cx);
      if (v.copy_xfb)
         v.copy_xfb->gs_copy = true;
   }

   struct sgx_gs_variant *a =
      REALLOC(gs->gs_variants, gs->n_gs_variants * sizeof(*a),
              (gs->n_gs_variants + 1) * sizeof(*a));
   if (!a) {
      sgx_delete_shader_state(&ctx->base, v.pass);
      sgx_delete_shader_state(&ctx->base, v.copy);
      if (v.copy_xfb)
         sgx_delete_shader_state(&ctx->base, v.copy_xfb);
      if (v.copy_layered)
         sgx_delete_shader_state(&ctx->base, v.copy_layered);
      *why = "memory";
      return NULL;
   }
   gs->gs_variants = a;
   a[gs->n_gs_variants] = v;
   return &a[gs->n_gs_variants++];
}

void
sgx_program_init(struct sgx_context *ctx)
{
   ctx->base.create_vs_state = sgx_create_shader_state;
   ctx->base.bind_vs_state = sgx_bind_vs_state;
   ctx->base.delete_vs_state = sgx_delete_shader_state;
   ctx->base.create_fs_state = sgx_create_shader_state;
   ctx->base.bind_fs_state = sgx_bind_fs_state;
   ctx->base.delete_fs_state = sgx_delete_shader_state;
   ctx->base.create_gs_state = sgx_create_gs_state;
   ctx->base.bind_gs_state = sgx_bind_gs_state;
   ctx->base.delete_gs_state = sgx_delete_gs_state;
}
