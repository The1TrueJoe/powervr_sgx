/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * The end of a fragment program: its color as the attachment stores it. An attachment of four unorm
 * bytes is the compiler's epilogue's work (it packs, and blends the bytes: sgx2_blend), so its color
 * is only put in the order of the bytes. Any other format is a word the program packs, and a blend
 * or a write mask there reads the tile's word first (load_output: o0 in a translucent pass).
 */

#include "compiler/nir/nir_builder.h"
#include "compiler/nir/nir_format_convert.h"
#include "util/format/u_format.h"
#include "util/u_call_once.h"

#include "sgx_compiler.h"
#include "sgxv_private.h"

#define ALPHA 3u

/* ---- integer functions ---- */

static nir_shader_compiler_options options;

static void
options_init(void)
{
   nir_shader_compiler_options *o = &options;

   *o = *sgx_nir_options();
   o->no_integers = false;
   o->lower_bitops = false;
   o->lower_isign = false;
   o->lower_bit_count = true;
   o->lower_bitfield_extract = true;
   o->lower_bitfield_insert = true;
   o->lower_uadd_carry = true;
   o->lower_usub_borrow = true;
   o->lower_mul_2x32_64 = true;
   o->lower_pack_unorm_2x16 = o->lower_pack_snorm_2x16 = true;
   o->lower_pack_unorm_4x8 = o->lower_pack_snorm_4x8 = true;
   o->lower_unpack_unorm_2x16 = o->lower_unpack_snorm_2x16 = true;
   o->lower_unpack_unorm_4x8 = o->lower_unpack_snorm_4x8 = true;
}

/* the compiler's options, with the functions it has no selection for lowered */
const nir_shader_compiler_options *
sgxv_nir_options(void)
{
   static util_once_flag once = UTIL_ONCE_FLAG_INIT;

   util_call_once(&once, options_init);
   return &options;
}

#define F32_EXPONENT_SHIFT 23
#define F32_EXPONENT_BIAS  127

/* the highest set bit's number, -1 for 0: a float's exponent. The bit below it is cleared first, so that the
 * conversion's rounding never reaches the next power of two */
static nir_def *
high_bit(nir_builder *b, nir_def *x)
{
   nir_def *f = nir_u2f32(b, nir_iand(b, x, nir_inot(b, nir_ushr_imm(b, x, 1))));
   nir_def *e = nir_iadd_imm(b, nir_ushr_imm(b, f, F32_EXPONENT_SHIFT), -F32_EXPONENT_BIAS);

   return nir_bcsel(b, nir_ieq_imm(b, x, 0), nir_imm_int(b, -1), e);
}

/* ---- half floats ---- */

#define HALF_SIGN_BIT           0x8000u
#define HALF_INF_BITS           0x7c00u
#define HALF_NAN_BITS           0x7e00u
#define HALF_NORMAL_MIN_BITS    0x0400u /* the least that is no denormal */
#define HALF_TO_F32_SHIFT       13
#define HALF_ROUND_BITS         0x0fffu /* the bits shifted out, a half less one */
#define HALF_SIGN_SHIFT         16
#define HALF_DENORMAL_ONE       (1.0 / 16777216.0) /* 2^-24, a denormal's last bit */
#define F32_HALF_EXPONENT_BITS  0x38000000u        /* the biases' difference, 112, as an exponent */
#define F32_HALF_NORMAL_MIN     0x38800000u        /* 2^-14 */
#define F32_INF_BITS            0x7f800000u
#define F32_MAGNITUDE_BITS      0x7fffffffu
/* a float of 2^23 to 2^24 holds an integer in its mantissa: an integer below 2^23 or'd in, or a float below it
 * added and so rounded to even */
#define F32_INTEGER_BITS        0x4b000000u
#define F32_INTEGER_ONE         8388608.0
#define F32_MANTISSA_BITS       0x007fffffu

/* (no denormal is ever a source: the hardware takes one as 0) */
nir_def *
sgxv_half_to_f32(nir_builder *b, nir_def *h)
{
   nir_def *mag = nir_iand_imm(b, h, SGXV_HALF_MAGNITUDE_BITS);
   nir_def *sign = nir_ishl_imm(b, nir_iand_imm(b, h, HALF_SIGN_BIT), HALF_SIGN_SHIFT);
   nir_def *bits = nir_ishl_imm(b, mag, HALF_TO_F32_SHIFT);
   const unsigned math = b->fp_math_ctrl;

   b->fp_math_ctrl = nir_fp_exact;
   nir_def *small = nir_fadd_imm(b, nir_ior_imm(b, mag, F32_INTEGER_BITS), -F32_INTEGER_ONE);
   small = nir_fmul_imm(b, small, HALF_DENORMAL_ONE);
   b->fp_math_ctrl = math;

   nir_def *v = nir_iadd_imm(b, bits, F32_HALF_EXPONENT_BITS);

   v = nir_bcsel(b, nir_uge_imm(b, mag, HALF_INF_BITS), nir_ior_imm(b, bits, F32_INF_BITS), v);
   v = nir_bcsel(b, nir_ult_imm(b, mag, HALF_NORMAL_MIN_BITS), small, v);
   return nir_ior(b, v, sign);
}

/* the half float nearest to v, in 16 bits */
nir_def *
sgxv_f32_to_half(nir_builder *b, nir_def *v)
{
   nir_def *mag = nir_iand_imm(b, v, F32_MAGNITUDE_BITS);
   nir_def *sign = nir_iand_imm(b, nir_ushr_imm(b, v, HALF_SIGN_SHIFT), HALF_SIGN_BIT);
   const unsigned math = b->fp_math_ctrl;

   b->fp_math_ctrl = nir_fp_exact;
   nir_def *small = nir_fmul_imm(b, mag, 1.0 / HALF_DENORMAL_ONE);
   small = nir_iand_imm(b, nir_fadd_imm(b, small, F32_INTEGER_ONE), F32_MANTISSA_BITS);
   b->fp_math_ctrl = math;

   nir_def *odd = nir_iand_imm(b, nir_ushr_imm(b, mag, HALF_TO_F32_SHIFT), 1);
   nir_def *h = nir_iadd(b, nir_iadd_imm(b, mag, HALF_ROUND_BITS - F32_HALF_EXPONENT_BITS), odd);

   h = nir_umin_imm(b, nir_ushr_imm(b, h, HALF_TO_F32_SHIFT), HALF_INF_BITS);
   h = nir_bcsel(b, nir_ult_imm(b, mag, F32_HALF_NORMAL_MIN), small, h);
   h = nir_bcsel(b, nir_ult_imm(b, mag, F32_INF_BITS + 1), h, nir_imm_int(b, HALF_NAN_BITS));
   return nir_ior(b, h, sign);
}

#define HALF_FINITE_MAX_BITS 0x7bffu

/* the half float of v toward zero, in 16 bits (SPIR-V's FPRoundingMode RTZ): past the largest, the largest */
nir_def *
sgxv_f32_to_half_rtz(nir_builder *b, nir_def *v)
{
   nir_def *mag = nir_iand_imm(b, v, F32_MAGNITUDE_BITS);
   nir_def *sign = nir_iand_imm(b, nir_ushr_imm(b, v, HALF_SIGN_SHIFT), HALF_SIGN_BIT);
   const unsigned math = b->fp_math_ctrl;

   b->fp_math_ctrl = nir_fp_exact;
   nir_def *small = nir_f2u32(b, nir_fmul_imm(b, mag, 1.0 / HALF_DENORMAL_ONE));
   b->fp_math_ctrl = math;

   nir_def *h = nir_umin_imm(b, nir_ushr_imm(b, nir_iadd_imm(b, mag, -(int64_t)F32_HALF_EXPONENT_BITS), HALF_TO_F32_SHIFT),
                             HALF_FINITE_MAX_BITS);

   h = nir_bcsel(b, nir_ult_imm(b, mag, F32_HALF_NORMAL_MIN), small, h);
   h = nir_bcsel(b, nir_ieq_imm(b, mag, F32_INF_BITS), nir_imm_int(b, HALF_INF_BITS), h);
   h = nir_bcsel(b, nir_ult_imm(b, mag, F32_INF_BITS + 1), h, nir_imm_int(b, HALF_NAN_BITS));
   return nir_ior(b, h, sign);
}

static nir_def *
pack_halves(nir_builder *b, nir_def *x, nir_def *y)
{
   return nir_ior(b, sgxv_f32_to_half(b, x), nir_ishl_imm(b, sgxv_f32_to_half(b, y), 16));
}

static bool
lower_integer(nir_builder *b, nir_alu_instr *alu, void *data)
{
   nir_def *x, *v;

   (void)data;
   b->cursor = nir_before_instr(&alu->instr);
   switch (alu->op) {
   case nir_op_ufind_msb:
   case nir_op_ifind_msb:
   case nir_op_find_lsb:
      break;
   case nir_op_pack_half_2x16:
      x = nir_ssa_for_alu_src(b, alu, 0);
      nir_def_replace(&alu->def, pack_halves(b, nir_channel(b, x, 0), nir_channel(b, x, 1)));
      return true;
   case nir_op_pack_half_2x16_split:
      nir_def_replace(&alu->def, pack_halves(b, nir_ssa_for_alu_src(b, alu, 0), nir_ssa_for_alu_src(b, alu, 1)));
      return true;
   case nir_op_pack_uvec4_to_uint:
   case nir_op_pack_uvec2_to_uint: {
      const unsigned n = alu->op == nir_op_pack_uvec4_to_uint ? 4 : 2, bits = 32 / n;

      x = nir_ssa_for_alu_src(b, alu, 0);
      v = nir_iand_imm(b, nir_channel(b, x, 0), BITFIELD_MASK(bits));
      for (unsigned k = 1; k < n; k++)
         v = nir_ior(b, v, nir_ishl_imm(b, k == n - 1 ? nir_channel(b, x, k)
                                                      : nir_iand_imm(b, nir_channel(b, x, k), BITFIELD_MASK(bits)),
                                        k * bits));
      nir_def_replace(&alu->def, v);
      return true;
   }
   case nir_op_unpack_half_2x16:
      x = nir_ssa_for_alu_src(b, alu, 0);
      nir_def_replace(&alu->def, nir_vec2(b, sgxv_half_to_f32(b, x), sgxv_half_to_f32(b, nir_ushr_imm(b, x, 16))));
      return true;
   default:
      return false;
   }
   x = nir_ssa_for_alu_src(b, alu, 0);
   if (alu->op == nir_op_ifind_msb)
      x = nir_ixor(b, x, nir_ishr_imm(b, x, 31));
   else if (alu->op == nir_op_find_lsb)
      x = nir_iand(b, x, nir_ineg(b, x));
   v = high_bit(b, x);
   nir_def_replace(&alu->def, v);
   return true;
}

void
sgxv_lower_integers(nir_shader *nir)
{
   nir->options = sgxv_nir_options();
   for (bool again = true; again;) {
      again = false;
      NIR_PASS(again, nir, nir_opt_algebraic);
   }
   NIR_PASS(_, nir, nir_shader_alu_pass, lower_integer, nir_metadata_control_flow, NULL);
   NIR_PASS(_, nir, nir_lower_alu);
   nir->options = sgx_nir_options(); /* (the compiler's own from here: sgx_lower) */
}

/* ---- blending in the program ---- */

/* one channel of a blend factor (enum sgx2_blend_factor, or SGXV_BLEND_FACTOR_SRC1_*); s, d, k, s1:
 * the source, the tile's, the blend constants, the second source (dual-source blending) */
static nir_def *
factor(nir_builder *b, unsigned f, nir_def *s, nir_def *d, nir_def *k, nir_def *s1, unsigned c)
{
   nir_def *v;

   switch (f) {
   case SGXV_BLEND_FACTOR_SRC1_COLOR:
   case SGXV_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR:
      v = nir_channel(b, s1, c);
      break;
   case SGXV_BLEND_FACTOR_SRC1_ALPHA:
   case SGXV_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA:
      v = nir_channel(b, s1, ALPHA);
      break;
   case SGX2_BLEND_FACTOR_ZERO:
      return nir_imm_float(b, 0.0f);
   case SGX2_BLEND_FACTOR_ONE:
      return nir_imm_float(b, 1.0f);
   case SGX2_BLEND_FACTOR_SRC_COLOR:
   case SGX2_BLEND_FACTOR_ONE_MINUS_SRC_COLOR:
      v = nir_channel(b, s, c);
      break;
   case SGX2_BLEND_FACTOR_DST_COLOR:
   case SGX2_BLEND_FACTOR_ONE_MINUS_DST_COLOR:
      v = nir_channel(b, d, c);
      break;
   case SGX2_BLEND_FACTOR_SRC_ALPHA:
   case SGX2_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA:
      v = nir_channel(b, s, ALPHA);
      break;
   case SGX2_BLEND_FACTOR_DST_ALPHA:
   case SGX2_BLEND_FACTOR_ONE_MINUS_DST_ALPHA:
      v = nir_channel(b, d, ALPHA);
      break;
   case SGX2_BLEND_FACTOR_CONST_COLOR:
   case SGX2_BLEND_FACTOR_ONE_MINUS_CONST_COLOR:
      v = nir_channel(b, k, c);
      break;
   case SGX2_BLEND_FACTOR_CONST_ALPHA:
   case SGX2_BLEND_FACTOR_ONE_MINUS_CONST_ALPHA:
      v = nir_channel(b, k, ALPHA);
      break;
   case SGX2_BLEND_FACTOR_SRC_ALPHA_SATURATE:
      return c == ALPHA ? nir_imm_float(b, 1.0f)
                        : nir_fmin(b, nir_channel(b, s, ALPHA),
                                   nir_fsub_imm(b, 1.0, nir_channel(b, d, ALPHA)));
   default:
      return nir_imm_float(b, 0.0f);
   }
   switch (f) {
   case SGX2_BLEND_FACTOR_ONE_MINUS_SRC_COLOR:
   case SGX2_BLEND_FACTOR_ONE_MINUS_DST_COLOR:
   case SGX2_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA:
   case SGX2_BLEND_FACTOR_ONE_MINUS_DST_ALPHA:
   case SGX2_BLEND_FACTOR_ONE_MINUS_CONST_COLOR:
   case SGX2_BLEND_FACTOR_ONE_MINUS_CONST_ALPHA:
   case SGXV_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR:
   case SGXV_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA:
      return nir_fsub_imm(b, 1.0, v);
   default:
      return v;
   }
}

static nir_def *
blend(nir_builder *b, const struct sgx2_blend *bl, nir_def *s, nir_def *d, nir_def *k, nir_def *s1)
{
   nir_def *out[SGXV_VEC4_COMPS];

   for (unsigned c = 0; c < SGXV_VEC4_COMPS; c++) {
      const bool a = c == ALPHA;
      nir_def *sc = nir_channel(b, s, c), *dc = nir_channel(b, d, c);
      const unsigned func = a ? bl->alpha_func : bl->rgb_func;

      if (func == SGX2_BLEND_FUNC_MIN || func == SGX2_BLEND_FUNC_MAX) {
         out[c] = func == SGX2_BLEND_FUNC_MIN ? nir_fmin(b, sc, dc) : nir_fmax(b, sc, dc);
         continue;
      }
      nir_def *sf = nir_fmul(b, sc, factor(b, a ? bl->alpha_src : bl->rgb_src, s, d, k, s1, c));
      nir_def *df = nir_fmul(b, dc, factor(b, a ? bl->alpha_dst : bl->rgb_dst, s, d, k, s1, c));

      out[c] = func == SGX2_BLEND_FUNC_SUBTRACT           ? nir_fsub(b, sf, df)
               : func == SGX2_BLEND_FUNC_REVERSE_SUBTRACT ? nir_fsub(b, df, sf)
                                                          : nir_fadd(b, sf, df);
   }
   return nir_vec(b, out, SGXV_VEC4_COMPS);
}

/* a logic op (enum pipe_logicop's number, its own truth table over the source's and the tile's
 * bits: bit 3 both set, bit 2 the source's alone, bit 1 the tile's alone, bit 0 neither) of two words */
#define LOGICOP_BOTH_BIT    3u
#define LOGICOP_SOURCE_BIT  2u
#define LOGICOP_TILE_BIT    1u
#define LOGICOP_NEITHER_BIT 0u

static nir_def *
logic_op(nir_builder *b, unsigned op, nir_def *s, nir_def *d)
{
   nir_def *ns = nir_inot(b, s), *nd = nir_inot(b, d);
   nir_def *terms[] = {
      [LOGICOP_BOTH_BIT] = nir_iand(b, s, d),
      [LOGICOP_SOURCE_BIT] = nir_iand(b, s, nd),
      [LOGICOP_TILE_BIT] = nir_iand(b, ns, d),
      [LOGICOP_NEITHER_BIT] = nir_iand(b, ns, nd),
   };
   nir_def *v = nir_imm_int(b, 0);

   for (unsigned t = 0; t < ARRAY_SIZE(terms); t++)
      if (op >> t & 1)
         v = nir_ior(b, v, terms[t]);
   return v;
}

/* ---- the output ---- */

/* the tile's word */
static nir_def *
load_tile(nir_builder *b, const nir_variable *out)
{
   nir_intrinsic_instr *lo = nir_intrinsic_instr_create(b->shader, nir_intrinsic_load_output);
   const nir_io_semantics sem = {.location = out->data.location, .num_slots = 1};

   lo->num_components = 1;
   lo->src[0] = nir_src_for_ssa(nir_imm_int(b, 0));
   nir_intrinsic_set_io_semantics(lo, sem);
   nir_def_init(&lo->instr, &lo->def, 1, 32);
   nir_builder_instr_insert(b, &lo->instr);
   return &lo->def;
}

/* whether the epilogue's blend is more than a write mask's */
static bool
is_blend(const struct sgx2_blend *b)
{
   return b->enable && !b->logicop &&
          (b->rgb_func != SGX2_BLEND_FUNC_ADD || b->alpha_func != SGX2_BLEND_FUNC_ADD ||
           b->rgb_src != SGX2_BLEND_FACTOR_ONE || b->alpha_src != SGX2_BLEND_FACTOR_ONE ||
           b->rgb_dst != SGX2_BLEND_FACTOR_ZERO || b->alpha_dst != SGX2_BLEND_FACTOR_ZERO);
}

/* the bits of a word of format that hold the channels (a bit each) */
static uint32_t
channel_bits(enum pipe_format format, unsigned channels)
{
   const struct util_format_description *d = util_format_description(format);
   uint32_t bits = 0;

   for (unsigned c = 0; c < SGXV_VEC4_COMPS; c++)
      if (channels & BITFIELD_BIT(c) && d->swizzle[c] <= PIPE_SWIZZLE_W)
         bits |= BITFIELD_RANGE(d->channel[d->swizzle[c]].shift, d->channel[d->swizzle[c]].size);
   return bits;
}

static unsigned
kept_channels(const struct sgx2_blend *b)
{
   return (b->keep & SGX2_BLEND_KEEP_R_FLAG ? BITFIELD_BIT(0) : 0) |
          (b->keep & SGX2_BLEND_KEEP_G_FLAG ? BITFIELD_BIT(1) : 0) |
          (b->keep & SGX2_BLEND_KEEP_B_FLAG ? BITFIELD_BIT(2) : 0) |
          (b->keep & SGX2_BLEND_KEEP_A_FLAG ? BITFIELD_BIT(ALPHA) : 0);
}

/* the program's one store of the whole color (sgxv_pipeline.c lower_color_output), and its variable */
static nir_intrinsic_instr *
color_store(nir_function_impl *impl, nir_variable **out)
{
   nir_intrinsic_instr *st = NULL;

   nir_foreach_block (block, impl) {
      nir_foreach_instr (instr, block) {
         nir_intrinsic_instr *in =
            instr->type == nir_instr_type_intrinsic ? nir_instr_as_intrinsic(instr) : NULL;

         if (in && in->intrinsic == nir_intrinsic_store_deref &&
             nir_deref_mode_is(nir_src_as_deref(in->src[0]), nir_var_shader_out)) {
            nir_variable *var = nir_deref_instr_get_variable(nir_src_as_deref(in->src[0]));

            if ((var->data.location == FRAG_RESULT_COLOR || var->data.location == FRAG_RESULT_DATA0) &&
                !var->data.index) {
               st = in;
               *out = var;
            }
         }
      }
   }
   return st;
}

void
sgxv_select_plane(nir_shader *nir, const struct sgxv_format *fmt, unsigned plane)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   const unsigned per = util_format_get_nr_components(fmt->api) / fmt->planes;
   nir_variable *out = NULL;
   nir_intrinsic_instr *st = color_store(impl, &out);
   unsigned swz[SGXV_VEC4_COMPS];

   if (!st || st->src[1].ssa->num_components != SGXV_VEC4_COMPS)
      return;
   /* (the plane's channels first; the rest the plane's format fills in, sgxv_lower_color) */
   for (unsigned i = 0; i < SGXV_VEC4_COMPS; i++)
      swz[i] = plane * per + i % per;
   nir_builder b = nir_builder_at(nir_before_instr(&st->instr));
   nir_src_rewrite(&st->src[1], nir_swizzle(&b, st->src[1].ssa, swz, SGXV_VEC4_COMPS));
   nir_progress(true, impl, nir_metadata_control_flow);
}

/* the second color's store (dual-source blending, lower_color_output's), taken out with its variable:
 * its value, NULL when there is none */
static nir_def *
take_src1(nir_function_impl *impl)
{
   nir_def *v = NULL;

   nir_foreach_block (block, impl) {
      nir_foreach_instr_safe (instr, block) {
         nir_intrinsic_instr *in =
            instr->type == nir_instr_type_intrinsic ? nir_instr_as_intrinsic(instr) : NULL;

         if (!in || in->intrinsic != nir_intrinsic_store_deref ||
             !nir_deref_mode_is(nir_src_as_deref(in->src[0]), nir_var_shader_out))
            continue;
         nir_variable *var = nir_deref_instr_get_variable(nir_src_as_deref(in->src[0]));

         if (var->data.index) {
            v = in->src[1].ssa;
            nir_instr_remove(instr);
         }
      }
   }
   nir_foreach_shader_out_variable_safe (var, impl->function->shader)
      if (var->data.index)
         exec_node_remove(&var->node);
   nir_remove_dead_derefs_impl(impl);
   return v;
}

/* the program's discards as a flag it keeps (a demote: the program goes on, which a program without
 * memory writes can't tell): the flag's value at the end, NULL when there are none */
static nir_def *
discards_as_flag(nir_builder *b, nir_function_impl *impl)
{
   nir_variable *flag = NULL;

   nir_foreach_block (block, impl) {
      nir_foreach_instr_safe (instr, block) {
         nir_intrinsic_instr *in =
            instr->type == nir_instr_type_intrinsic ? nir_instr_as_intrinsic(instr) : NULL;
         const bool cond = in && (in->intrinsic == nir_intrinsic_terminate_if ||
                                  in->intrinsic == nir_intrinsic_demote_if);

         if (!in || (!cond && in->intrinsic != nir_intrinsic_terminate &&
                     in->intrinsic != nir_intrinsic_demote))
            continue;
         if (!flag) {
            nir_builder s = nir_builder_at(nir_before_impl(impl));

            flag = nir_local_variable_create(impl, glsl_bool_type(), "sgxv_discarded");
            nir_store_var(&s, flag, nir_imm_false(&s), 1);
         }
         nir_builder at = nir_builder_at(nir_before_instr(instr));

         nir_store_var(&at, flag, cond ? nir_ior(&at, nir_load_var(&at, flag), in->src[0].ssa) : nir_imm_true(&at),
                       1);
         nir_instr_remove(instr);
      }
   }
   return flag ? nir_load_var(b, flag) : NULL;
}

bool
sgxv_lower_color(nir_shader *nir, const struct sgxv_format *fmt, const struct sgx2_blend *bl,
                 const float constants[SGXV_VEC4_COMPS], bool keeps_tile)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   const bool packs = sgxv_color_packs(fmt, bl);
   nir_def *s1 = take_src1(impl);
   nir_variable *out = NULL;
   /* (its one store of the whole color: sgxv_pipeline.c lower_color_output) */
   nir_intrinsic_instr *st = color_store(impl, &out);

   if (!st || st->src[1].ssa->num_components != SGXV_VEC4_COMPS)
      return false;
   /* (a blend that reads the second color: after its value too, both stored at the end) */
   nir_builder b = nir_builder_at(s1 && packs ? nir_after_impl(impl) : nir_before_instr(&st->instr));
   nir_def *v = st->src[1].ssa, *c[SGXV_VEC4_COMPS];
   const bool ints = util_format_is_pure_integer(fmt->api);
   nir_def *tile = packs && bl->enable ? load_tile(&b, out) : NULL;

   if (packs && is_blend(bl)) {
      nir_def *k = nir_imm_vec4(&b, constants[0], constants[1], constants[2], constants[ALPHA]);

      if (!s1)
         s1 = nir_imm_vec4(&b, 0.0f, 0.0f, 0.0f, 0.0f);
      else if (s1->num_components < SGXV_VEC4_COMPS)
         s1 = nir_pad_vector_imm_int(&b, s1, 0, SGXV_VEC4_COMPS);
      if (util_format_is_unorm(fmt->rows) || fmt->srgb) {
         v = nir_fsat(&b, v);
         k = nir_fsat(&b, k);
         s1 = nir_fsat(&b, s1);
      }
      v = blend(&b, bl, v, sgxv_unpack_rgba(&b, tile, fmt->rows), k, s1);
   }
   /* a channel the format doesn't have, but the attachment's wider texel does: 0, alpha 1, as a
    * sample of it gives (a blend of bytes keeps the tile's: sgxv_cmd.c draw_blend) */
   for (unsigned i = 0; i < SGXV_VEC4_COMPS; i++) {
      const bool has = util_format_get_component_bits(fmt->api, UTIL_FORMAT_COLORSPACE_RGB, i) != 0;

      c[i] = has || (!packs && kept_channels(bl) & BITFIELD_BIT(i)) ? nir_channel(&b, v, i)
             : ints ? nir_imm_int(&b, i == ALPHA)
                    : nir_imm_float(&b, i == ALPHA ? 1.0f : 0.0f);
   }
   if (!packs) {
      v = fmt->red_first ? nir_vec4(&b, c[2], c[1], c[0], c[ALPHA]) : nir_vec(&b, c, SGXV_VEC4_COMPS);
      nir_src_rewrite(&st->src[1], v);
      nir_progress(true, impl, nir_metadata_control_flow);
      return false;
   }
   nir_def *word = sgxv_pack_rgba(&b, nir_vec(&b, c, SGXV_VEC4_COMPS), fmt->rows);
   const uint32_t kept = bl->enable ? channel_bits(fmt->rows, kept_channels(bl)) : 0;

   if (bl->enable && bl->logicop)
      word = logic_op(&b, bl->logicop - SGX2_LOGICOP_BIAS, word, tile);
   nir_def *discarded = keeps_tile && tile ? discards_as_flag(&b, impl) : NULL;

   if (discarded)
      word = nir_bcsel(&b, discarded, tile, word);

   if (kept)
      word = nir_ior(&b, nir_iand_imm(&b, word, ~kept), nir_iand_imm(&b, tile, kept));
   out->type = glsl_uint_type();
   nir_store_deref(&b, nir_build_deref_var(&b, out), word, 1);
   nir_instr_remove(&st->instr);
   nir_progress(true, impl, nir_metadata_control_flow);
   NIR_PASS(_, nir, nir_opt_dce);
   sgxv_lower_integers(nir); /* (what the unpack and pack are made of) */
   return true;
}
