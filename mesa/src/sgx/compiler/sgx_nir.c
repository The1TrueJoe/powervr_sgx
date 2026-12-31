/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * SGX545 compiler: NIR options, varying set allocation, I/O assignment and
 * the NIR lowering pipeline that runs before instruction selection.
 */
#include <assert.h>
#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "nir.h"
#include "nir_intrinsics.h"
#include "nir_builder.h"
#include "nir_builtin_builder.h"
#include "nir_deref.h"
#include "nir_legacy.h"
#include "nir_range_analysis.h"
#include "util/log.h"
#include "util/u_call_once.h"

#include "sgx_priv.h"

/* A packed color word from a shader's output: kind 0/1 places the 8-bit
 * channels as B, G, R, A bytes (the DDK's color order: PBE 0 writes them
 * unchanged, PBE 1/3 stores them as it does for RGBA8888/RGB565); kind 2 is
 * R32 and kind 3+c a channel c of an RG32/RGBA32 plane.
 * Exported so the driver and the compiler tests use the very same lanes. */
nir_def *
sgx_pack_word(nir_builder *b, nir_def *v, unsigned wm, unsigned kind)
{
   unsigned n = v->num_components;

   if (kind >= 2) {
      unsigned c = kind == 2 ? 0 : kind - 3;
      return c < n ? nir_channel(b, v, c) : nir_imm_int(b, 0);
   }
   static const unsigned shift[4] = {16, 8, 0, 24}; /* r, g, b, a */
   nir_def *word = nir_imm_int(b, 0);

   for (unsigned c = 0; c < n; c++) {
      if (!(wm >> c & 1))
         continue;
      word = nir_ior(b, word,
                     nir_ishl_imm(b, nir_iand_imm(b, nir_channel(b, v, c), 0xff),
                                  shift[c]));
   }
   return word;
}

static int place(const struct sgx_compile_options *o, enum sgx_layout_kind k,
                 const char *name);
static unsigned first_free(const struct sgx_compile_options *o,
                           enum sgx_layout_kind k);

static const nir_shader_compiler_options options = {
   .lower_fdiv = true,
   .lower_flrp32 = true,
   .lower_fpow = true,
   .lower_fmod = true,
   .lower_fsign = true,
   /* (integers are floats by then: a clamp to [-1, 1] stays imin/imax,
    * which nir_lower_int_to_float takes, not isign, which it doesn't) */
   .lower_isign = true,
   .lower_fceil = true,
   .lower_ftrunc = true,
   .lower_fround_even = true,
   .lower_fdph = true,
   .lower_bitops = true,
   /* SGX545: ima32's high word goes through internal I1, read by the next
    * mov; I1 does not survive a deschedule and the hand-off is unreliable.
    * Do the 16x16 partial products in NIR instead. */
   .lower_mul_high = true,
   /* no bit reverse instruction: shifts and masks (nir_lower_alu), and
    * nir_opt_algebraic leaves an open-coded one as it is */
   .lower_bitfield_reverse = true,
   .lower_extract_byte = true,
   .lower_extract_word = true,
   .lower_insert_byte = true,
   .lower_insert_word = true,
   /* fmad: the product is rounded before the add (not fused: checked on
      hardware) */
   .float_mul_add32 =
      nir_float_muladd_support_has_fmad | nir_float_muladd_support_fuse,
   /* fmad16: a mediump a * b + c, one rounding (checked on hardware) */
   .float_mul_add16 =
      nir_float_muladd_support_has_fmad | nir_float_muladd_support_fuse,
   .no_integers = true,
   /* 16: a loop over a sampler array as long as the 16 texture units must
    * unroll, or GLSL 1.10 refuses its indexing at link
    * (force_indirect_unrolling_sampler); 8 on the host-tiled core
    * (sgx_nir_options_ht) */
   .max_unroll_iterations = 16,
   .lower_int64_options = ~0,
   /* (not lower_doubles_options = ~0: GLSL ES has no doubles, and with it
    * 144 dEQP fragment loops came out wrong on hardware) */
   .force_indirect_unrolling = nir_var_all,
   .force_indirect_unrolling_sampler = true,
   /* the PDS reads a texture with a varying in a whole vec4 slot from
    * component 0: the linker mustn't pack another varying in front of it */
   .io_options = nir_io_dont_optimize_varyings,
};

const nir_shader_compiler_options *
sgx_nir_options(void)
{
   return &options;
}

/* the host-tiled core: as above, unrolling up to 8 trips */
static nir_shader_compiler_options options_ht;

static void
init_options_ht(void)
{
   options_ht = options;
   options_ht.max_unroll_iterations = 8;
}

/* USSE2: as above, but ftrunc stays one op. lower_ftrunc makes it
 * floor(|x|) picked by the sign of x with a select, which the USSE2 backend
 * has no operands for (class 0x05); usse2_ftrunc_instr lowers it with the
 * sign as a clamp instead */
static nir_shader_compiler_options options_usse2;

static void
init_options_usse2(void)
{
   options_usse2 = options;
   options_usse2.lower_ftrunc = false;
}

static const nir_shader_compiler_options *
usse2_nir_options(void)
{
   static util_once_flag once = UTIL_ONCE_FLAG_INIT;
   util_call_once(&once, init_options_usse2);
   return &options_usse2;
}

/* Native integers: the hardware has 32-bit shifts and masks, so the
 * power-of-two and bitwise rules in nir_opt_algebraic may run, and isign
 * stays one op for the backend. The float path keeps the options above. */
static nir_shader_compiler_options options_native, options_usse2_native;

static void
init_options_native(void)
{
   options_native = options;
   options_native.lower_bitops = false;
   options_native.lower_isign = false;
   options_native.lower_uadd_sat = true;
   options_usse2_native = options_native;
   options_usse2_native.lower_ftrunc = false;
}

static const nir_shader_compiler_options *
native_nir_options(bool usse2)
{
   static util_once_flag once = UTIL_ONCE_FLAG_INIT;
   util_call_once(&once, init_options_native);
   return usse2 ? &options_usse2_native : &options_native;
}

const nir_shader_compiler_options *
sgx_nir_options_ht(void)
{
   static util_once_flag once = UTIL_ONCE_FLAG_INIT;
   util_call_once(&once, init_options_ht);
   return &options_ht;
}

/* ------------------------------------------------------------------------
 * varyings -> texture coordinate sets: by type mat4, mat2, vec4,
 * mat3, vec3, vec2, float; within a type the largest array first, then
 * declaration order; one set per row while sets last.
 */
static int
type_rank(const struct glsl_type *t)
{
   t = glsl_without_array(t);
   unsigned c = glsl_get_vector_elements(t), m = glsl_get_matrix_columns(t);
   if (m > 1)
      return m == 4 ? 0 : m == 2 ? 1 : 3;
   return c == 4 ? 2 : c == 3 ? 4 : c == 2 ? 5 : 6;
}

/* is the variable read (or written) anywhere? Works on deref and on
 * lowered I/O (Mesa's GLSL compiler hands over either) */
static bool
var_used(nir_shader *nir, nir_variable *var, bool store)
{
   unsigned slots = glsl_count_vec4_slots(var->type, false, false);
   nir_foreach_function_impl (impl, nir) {
      nir_foreach_block (block, impl) {
         nir_foreach_instr (instr, block) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            switch (in->intrinsic) {
            case nir_intrinsic_store_deref:
            case nir_intrinsic_load_deref:
            case nir_intrinsic_interp_deref_at_centroid:
               if ((in->intrinsic == nir_intrinsic_store_deref) == store &&
                   nir_deref_instr_get_variable(nir_src_as_deref(in->src[0])) ==
                      var)
                  return true;
               break;
            case nir_intrinsic_copy_deref:
               if (nir_deref_instr_get_variable(
                      nir_src_as_deref(in->src[store ? 0 : 1])) == var)
                  return true;
               break;
            case nir_intrinsic_store_output:
            case nir_intrinsic_load_input:
            case nir_intrinsic_load_interpolated_input: {
               if ((in->intrinsic == nir_intrinsic_store_output) != store)
                  break;
               int loc = nir_intrinsic_io_semantics(in).location;
               if (loc >= var->data.location &&
                   loc < var->data.location + (int)slots)
                  return true;
               break;
            }
            default:
               break;
            }
         }
      }
   }
   return false;
}

/* A fragment input the program uses. The noperspective w varying is added
 * before assign_io but its loads only appear in lower_noperspective, after
 * assign_io, so it counts as used even before they exist. */
static bool
frag_var_used(nir_shader *nir, nir_variable *var)
{
   if (var->name && !strcmp(var->name, SGX_NOPERSPECTIVE_W))
      return true;
   return var_used(nir, var, false);
}

bool
sgx_lower_clip_fs(nir_shader *fs, unsigned ucp_enables)
{
   ucp_enables &= 0xff;
   if (fs->info.stage != MESA_SHADER_FRAGMENT || !ucp_enables)
      return false;
   nir_variable *in[2] = {NULL, NULL};
   for (unsigned h = 0; h < 2; h++) {
      if (!(ucp_enables & (0xfu << (4 * h))))
         continue;
      gl_varying_slot slot = VARYING_SLOT_CLIP_DIST0 + h;
      in[h] = nir_find_variable_with_location(fs, nir_var_shader_in, slot);
      if (!in[h]) {
         char name[16];
         snprintf(name, sizeof(name), "clipdist_%u", h);
         in[h] =
            nir_variable_create(fs, nir_var_shader_in, glsl_vec4_type(), name);
         in[h]->data.location = slot;
         in[h]->data.interpolation = INTERP_MODE_NONE;
      }
   }
   nir_function_impl *impl = nir_shader_get_entrypoint(fs);
   nir_builder b = nir_builder_at(nir_before_impl(impl));
   nir_def *d[2] = {NULL, NULL}, *out = NULL;
   for (unsigned h = 0; h < 2; h++)
      if (in[h])
         d[h] = nir_load_var(&b, in[h]);
   u_foreach_bit (p, ucp_enables) {
      nir_def *neg = nir_flt_imm(&b, nir_channel(&b, d[p / 4], p % 4), 0.0);
      out = out ? nir_ior(&b, out, neg) : neg;
   }
   nir_discard_if(&b, out);
   fs->info.fs.uses_discard = true;
   return nir_progress(true, impl, nir_metadata_none);
}

/* a stipple row is read as two halves, each a whole number a float holds exactly */
#define STIPPLE_HALF_BITS 16u
#define STIPPLE_HALF_MASK 0xffffu
/* the bits of a column's number within a half */
#define STIPPLE_HALF_COLUMN_BITS 4u

/* bit k of a pixel's column or row, from its center (n + 0.5): n's bits below k and the half never
 * carry into it, and the product is exact, so no integer instruction is needed (a GLSL 1.20
 * program has none on USSE2) */
static nir_def *
stipple_pos_bit(nir_builder *b, nir_def *at, unsigned k)
{
   return nir_fge_imm(b, nir_ffract(b, nir_fmul_imm(b, at, 1.0 / (2u << k))), 0.5);
}

/* the n rows' half (shift: where it starts) for y: a select on each of y's bits, none where both
 * halves of the rows are alike (a pattern of a shorter period) */
static nir_def *
stipple_row(nir_builder *b, nir_def *const *y_bit, const uint32_t *rows, unsigned n, unsigned shift)
{
   if (n == 1)
      return nir_imm_float(b, (float)(rows[0] >> shift & STIPPLE_HALF_MASK));
   const unsigned half = n / 2;
   bool alike = true;

   for (unsigned i = 0; i < half; i++)
      alike &= !((rows[i] ^ rows[half + i]) >> shift & STIPPLE_HALF_MASK);
   nir_def *low = stipple_row(b, y_bit, rows, half, shift);

   return alike ? low
                : nir_bcsel(b, y_bit[util_logbase2(half)],
                            stipple_row(b, y_bit, rows + half, half, shift), low);
}

nir_def *
sgx_stipple_bit(nir_builder *b, nir_def *x, nir_def *y, const uint32_t rows[SGX_STIPPLE_SIZE])
{
   nir_def *y_bit[STIPPLE_HALF_COLUMN_BITS + 1];
   bool alike = true;

   for (unsigned k = 0; k < ARRAY_SIZE(y_bit); k++)
      y_bit[k] = stipple_pos_bit(b, y, k);
   for (unsigned i = 0; i < SGX_STIPPLE_SIZE; i++)
      alike &= rows[i] >> STIPPLE_HALF_BITS == (rows[i] & STIPPLE_HALF_MASK);
   /* the left half is the high one */
   nir_def *row = stipple_row(b, y_bit, rows, SGX_STIPPLE_SIZE, STIPPLE_HALF_BITS);

   if (!alike)
      row = nir_bcsel(b, stipple_pos_bit(b, x, STIPPLE_HALF_COLUMN_BITS),
                      stipple_row(b, y_bit, rows, SGX_STIPPLE_SIZE, 0), row);
   /* shifted left by the column in the half, the pixel's bit is the fraction's highest */
   row = nir_fmul_imm(b, row, 1.0 / (1u << STIPPLE_HALF_BITS));
   for (unsigned k = 0; k < STIPPLE_HALF_COLUMN_BITS; k++)
      row = nir_fmul(b, row, nir_bcsel(b, stipple_pos_bit(b, x, k),
                                       nir_imm_float(b, (float)(1u << (1u << k))),
                                       nir_imm_float(b, 1.0f)));
   return nir_fge_imm(b, nir_ffract(b, row), 0.5);
}

bool
sgx_lower_stipple_fs(nir_shader *fs, const uint32_t rows[SGX_STIPPLE_SIZE])
{
   if (fs->info.stage != MESA_SHADER_FRAGMENT)
      return false;
   nir_variable *pos =
      nir_get_variable_with_location(fs, nir_var_shader_in, VARYING_SLOT_POS, glsl_vec4_type());
   nir_function_impl *impl = nir_shader_get_entrypoint(fs);
   nir_builder b = nir_builder_at(nir_before_impl(impl));
   nir_def *at = nir_load_var(&b, pos);

   nir_discard_if(&b, nir_inot(&b, sgx_stipple_bit(&b, nir_channel(&b, at, 0),
                                                   nir_channel(&b, at, 1), rows)));
   fs->info.fs.uses_discard = true;
   return nir_progress(true, impl, nir_metadata_none);
}

/* one level's tiles, as floats */
struct slice_level {
   nir_def *size[SGX_SLICE_AXES];
   nir_def *y; /* the row of the image where they begin */
};

/* what levels from s->first on have of a value, v[l] level l's, picked by level (a whole number) */
static nir_def *
slice_pick(nir_builder *b, const struct sgx_slices *s, nir_def *level, const float *v)
{
   nir_def *r = nir_imm_float(b, v[s->first]);

   for (unsigned l = s->first + 1; l < (unsigned)s->first + s->sampled; l++)
      r = nir_bcsel(b, nir_fge_imm(b, level, l - 0.5), nir_imm_float(b, v[l]), r);
   return r;
}

static struct slice_level
slice_level(nir_builder *b, const struct sgx_slices *s, nir_def *level)
{
   struct slice_level r;

   if (!level || s->sampled <= 1) {
      for (unsigned i = 0; i < SGX_SLICE_AXES; i++)
         r.size[i] = nir_imm_float(b, u_minify(s->size[i], s->first));
      r.y = nir_imm_float(b, sgx_slices_level_y(s, s->first));
      return r;
   }
   float part[SGX_SLICE_LEVELS_MAX], y[SGX_SLICE_LEVELS_MAX];

   assert(s->first + s->sampled <= SGX_SLICE_LEVELS_MAX);
   for (unsigned l = 0; l < SGX_SLICE_LEVELS_MAX; l++) {
      part[l] = 1.0f / (float)BITFIELD_BIT(l);
      y[l] = sgx_slices_level_y(s, l);
   }
   nir_def *of = slice_pick(b, s, level, part);

   for (unsigned i = 0; i < SGX_SLICE_AXES; i++) {
      r.size[i] = nir_fmul_imm(b, of, s->size[i]);
      if (!util_is_power_of_two_nonzero(s->size[i]))
         r.size[i] = nir_ffloor(b, r.size[i]);
      if (s->size[i] >> (s->first + s->sampled - 1) == 0)
         r.size[i] = nir_fmax(b, r.size[i], nir_imm_float(b, 1.0f));
   }
   r.y = slice_pick(b, s, level, y);
   return r;
}

/* a wrapped coordinate in texels, 0 to size; clamped ones stay half a texel inside, so that a
 * LINEAR filter does not reach the gutter */
static nir_def *
slice_wrap(nir_builder *b, nir_def *c, enum sgx_slice_wrap wrap, nir_def *size)
{
   if (wrap == SGX_SLICE_WRAP_REPEAT)
      return nir_fmul(b, nir_ffract(b, c), size);
   if (wrap == SGX_SLICE_WRAP_MIRROR) {
      /* m in [0, 2), and 2 - m from 1 on */
      nir_def *m = nir_fmul_imm(b, nir_ffract(b, nir_fmul_imm(b, c, 0.5)), 2.0);

      c = nir_fmin(b, m, nir_fsub_imm(b, 2.0, m));
   }
   return nir_fmin(b, nir_fmax(b, nir_fmul(b, c, size), nir_imm_float(b, 0.5f)),
                   nir_fadd_imm(b, size, -0.5));
}

/* the tiles' normalized coordinate of texel position st of slice k (a whole number) of level l */
static nir_def *
slice_tile(nir_builder *b, nir_def *const st[2], nir_def *k, const struct sgx_slices *s,
           const struct slice_level *l)
{
   nir_def *tile_w = nir_fadd_imm(b, l->size[0], 2 * SGX_SLICE_GUTTER);
   nir_def *tile_h = nir_fadd_imm(b, l->size[1], 2 * SGX_SLICE_GUTTER);
   const unsigned w = sgx_slices_image_w(s), h = sgx_slices_image_h(s);
   /* (the half keeps the quotient off the whole numbers a rounded reciprocal would miss) */
   nir_def *row = nir_ffloor(b, nir_fmul_imm(b, nir_fadd_imm(b, k, 0.5), 1.0 / s->cols));
   nir_def *col = nir_fsub(b, k, nir_fmul_imm(b, row, s->cols));
   nir_def *x = nir_fadd(b, nir_fmul(b, col, tile_w),
                         nir_fadd_imm(b, st[0], SGX_SLICE_GUTTER + SGX_SLICE_READ_BIAS));
   nir_def *y = nir_fadd(b, nir_fmul(b, row, tile_h),
                         nir_fadd_imm(b, st[1], SGX_SLICE_GUTTER + SGX_SLICE_READ_BIAS));

   return nir_vec2(b, nir_fmul_imm(b, x, 1.0 / w), nir_fmul_imm(b, nir_fadd(b, y, l->y), 1.0 / h));
}

bool
sgx_slice_coords(nir_builder *b, nir_def *str, const struct sgx_slices *s, nir_def *level,
                 nir_def *snap, nir_def *at[2], nir_def **weight)
{
   const struct slice_level l = slice_level(b, s, level);
   nir_def *last = nir_fadd_imm(b, l.size[2], -1.0), *c[SGX_SLICE_AXES];

   for (unsigned i = 0; i < SGX_SLICE_AXES; i++) {
      c[i] = slice_wrap(b, nir_channel(b, str, i), s->wrap[i], l.size[i]);
      if (snap)
         c[i] = nir_bcsel(b, snap, nir_fadd_imm(b, nir_ffloor(b, c[i]), 0.5), c[i]);
   }
   if (!s->linear || u_minify(s->size[2], s->first) == 1) {
      /* (a fraction that rounds to 1 is the last slice) */
      at[0] = slice_tile(b, c, nir_fmin(b, nir_ffloor(b, c[2]), last), s, &l);
      return false;
   }
   nir_def *p = nir_fadd_imm(b, c[2], -0.5), *k0 = nir_ffloor(b, p), *k1 = nir_fadd_imm(b, k0, 1.0);
   const bool repeat = s->wrap[2] == SGX_SLICE_WRAP_REPEAT;

   *weight = nir_fsub(b, p, k0);
   if (repeat)
      k0 = nir_bcsel(b, nir_flt_imm(b, k0, 0.0), last, k0);
   if (snap) /* (as above) */
      k0 = nir_fmin(b, k0, last);
   k1 = nir_bcsel(b, nir_fge(b, k1, l.size[2]), repeat ? nir_imm_float(b, 0.0f) : last, k1);
   at[0] = slice_tile(b, c, k0, s, &l);
   at[1] = slice_tile(b, c, k1, s, &l);
   return true;
}

struct slices_data {
   const struct sgx_slices *units;
   unsigned n;
};

/* one slice's read: the sample's texel at its 2D coordinate */
static nir_def *
slice_read(nir_builder *b, const nir_tex_instr *tex, nir_def *at)
{
   nir_tex_instr *t = nir_tex_instr_create(b->shader, 1);

   t->op = nir_texop_tex;
   t->sampler_dim = GLSL_SAMPLER_DIM_2D;
   t->coord_components = 2;
   t->dest_type = tex->dest_type;
   t->texture_index = tex->texture_index;
   t->sampler_index = tex->sampler_index;
   t->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, at);
   nir_def_init(&t->instr, &t->def, tex->def.num_components, tex->def.bit_size);
   nir_builder_instr_insert(b, &t->instr);
   return &t->def;
}

/* the sample's level of detail from s->first: its own, or of the coordinate's derivatives
 * (OpenGL 2.1 3.8.8, the longer of the two in texels), with the biases and the sampler's limits */
static nir_def *
slice_lod(nir_builder *b, const nir_tex_instr *tex, nir_def *str, const struct sgx_slices *s)
{
   const int li = nir_tex_instr_src_index(tex, nir_tex_src_lod);
   const int bi = nir_tex_instr_src_index(tex, nir_tex_src_bias);
   nir_def *lod;

   if (li >= 0) {
      lod = nir_f2f32(b, tex->src[li].src.ssa);
   } else {
      const int xi = nir_tex_instr_src_index(tex, nir_tex_src_ddx);
      const int yi = nir_tex_instr_src_index(tex, nir_tex_src_ddy);
      nir_def *d[2] = {
         xi >= 0 ? nir_f2f32(b, tex->src[xi].src.ssa) : nir_ddx(b, str),
         yi >= 0 ? nir_f2f32(b, tex->src[yi].src.ssa) : nir_ddy(b, str),
      };
      nir_def *size = nir_imm_vec3(b, u_minify(s->size[0], s->first), u_minify(s->size[1], s->first),
                                   u_minify(s->size[2], s->first));

      for (unsigned i = 0; i < ARRAY_SIZE(d); i++) {
         d[i] = nir_fmul(b, d[i], size);
         d[i] = nir_fdot(b, d[i], d[i]);
      }
      /* (the smallest keeps the logarithm of a constant coordinate finite) */
      lod = nir_fmul_imm(b, nir_flog2(b, nir_fmax(b, nir_fmax(b, d[0], d[1]),
                                                  nir_imm_float(b, SGX_SLICE_RHO2_MIN))), 0.5);
   }
   if (bi >= 0)
      lod = nir_fadd(b, lod, nir_f2f32(b, tex->src[bi].src.ssa));
   if (s->bias != 0.0f)
      lod = nir_fadd_imm(b, lod, s->bias);
   /* (below 0 is no more than magnified, and past the last level is the last) */
   if (s->min_lod > 0.0f)
      lod = nir_fmax(b, lod, nir_imm_float(b, s->min_lod));
   if (s->max_lod < SGX_SLICE_LEVELS_MAX)
      lod = nir_fmin(b, lod, nir_imm_float(b, s->max_lod));
   return lod;
}

/* a level's texel: a slice, or two mixed */
static nir_def *
slice_sample(nir_builder *b, const nir_tex_instr *tex, nir_def *str, const struct sgx_slices *s,
             nir_def *level, nir_def *snap)
{
   nir_def *at[2], *weight = NULL;
   const bool two = sgx_slice_coords(b, str, s, level, snap, at, &weight);
   nir_def *texel = slice_read(b, tex, at[0]);

   if (two)
      texel = nir_flrp(b, texel, slice_read(b, tex, at[1]),
                       nir_f2fN(b, nir_replicate(b, weight, texel->num_components),
                                texel->bit_size));
   return texel;
}

static bool
lower_slices(nir_builder *b, nir_tex_instr *tex, void *data)
{
   const struct slices_data *sd = data;
   static const struct sgx_slices none = {.size = {1, 1, 1}, .cols = 1, .rows = 1};
   const unsigned u = tex->texture_index;
   const int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   const int pi = nir_tex_instr_src_index(tex, nir_tex_src_projector);

   if (tex->sampler_dim != GLSL_SAMPLER_DIM_3D || ci < 0 ||
       (tex->op != nir_texop_tex && tex->op != nir_texop_txb && tex->op != nir_texop_txl &&
        tex->op != nir_texop_txd) ||
       nir_tex_instr_src_index(tex, nir_tex_src_offset) >= 0 ||
       nir_tex_instr_src_index(tex, nir_tex_src_texture_deref) >= 0 ||
       nir_tex_instr_src_index(tex, nir_tex_src_texture_handle) >= 0)
      return false;
   /* (a program made before its first draw has no texture known) */
   const struct sgx_slices *s = u < sd->n && sd->units[u].size[0] ? &sd->units[u] : &none;

   b->cursor = nir_before_instr(&tex->instr);
   nir_def *str = nir_f2f32(b, tex->src[ci].src.ssa), *texel, *level = NULL, *snap = NULL;

   if (pi >= 0)
      str = nir_fmul(b, str, nir_frcp(b, nir_f2f32(b, tex->src[pi].src.ssa)));
   const bool mips = s->mip != SGX_SLICE_MIP_NONE && s->sampled > 1;
   nir_def *lod = mips || s->snap ? slice_lod(b, tex, str, s) : NULL;
   const float magnified = s->mag_half ? 0.5f : 0.0f;

   if (s->snap == SGX_SLICE_SNAP_MIN)
      snap = nir_fgt_imm(b, lod, magnified);
   else if (s->snap)
      snap = nir_fle_imm(b, lod, magnified);
   if (!mips) {
      nir_def_replace(&tex->def, slice_sample(b, tex, str, s, NULL, snap));
      return true;
   }
   const float top = s->sampled - 1.0f;

   lod = nir_fmin(b, nir_fmax(b, lod, nir_imm_float(b, 0.0f)), nir_imm_float(b, top));
   if (s->mip == SGX_SLICE_MIP_NEAREST) {
      level = nir_ffloor(b, nir_fadd_imm(b, lod, 0.5));
      texel = slice_sample(b, tex, str, s, nir_fadd_imm(b, level, s->first), snap);
   } else {
      /* (magnified up to 0.5: level 0 alone) */
      if (s->mag_half)
         lod = nir_bcsel(b, nir_fgt_imm(b, lod, magnified), lod, nir_imm_float(b, 0.0f));
      level = nir_ffloor(b, lod);
      nir_def *next = nir_fmin(b, nir_fadd_imm(b, level, 1.0), nir_imm_float(b, top));
      nir_def *near = slice_sample(b, tex, str, s, nir_fadd_imm(b, level, s->first), snap);
      nir_def *far = slice_sample(b, tex, str, s, nir_fadd_imm(b, next, s->first), snap);

      texel = nir_flrp(b, near, far,
                       nir_f2fN(b, nir_replicate(b, nir_fsub(b, lod, level), near->num_components),
                                near->bit_size));
   }
   nir_def_replace(&tex->def, texel);
   return true;
}

bool
sgx_lower_slices_fs(nir_shader *fs, const struct sgx_slices *units, unsigned n)
{
   struct slices_data sd = {units, n};

   return nir_shader_tex_pass(fs, lower_slices, nir_metadata_control_flow, &sd);
}

struct level_reads_data {
   const struct sgx_level_reads *units;
   unsigned n;
};

/* the texel of the level lod picks (SGX_TEX_LEVEL_STATE and how), or of a layer's at st */
static nir_def *
level_texel(nir_builder *b, const nir_tex_instr *tex, nir_def *lod, uint32_t how, nir_def *st)
{
   nir_tex_instr *t = nir_tex_instr_create(b->shader, st ? 3 : 2);

   t->op = nir_texop_tex;
   t->sampler_dim = GLSL_SAMPLER_DIM_2D;
   t->coord_components = 2;
   t->dest_type = tex->dest_type;
   t->texture_index = tex->texture_index;
   t->sampler_index = tex->sampler_index;
   t->backend_flags = SGX_TEX_LEVEL_STATE | how;
   t->src[0] = nir_tex_src_for_ssa(
      nir_tex_src_coord, tex->src[nir_tex_instr_src_index(tex, nir_tex_src_coord)].src.ssa);
   t->src[1] = nir_tex_src_for_ssa(nir_tex_src_min_lod, lod);
   if (st)
      t->src[2] = nir_tex_src_for_ssa(nir_tex_src_texture_handle, st);
   nir_def_init(&t->instr, &t->def, tex->def.num_components, tex->def.bit_size);
   nir_builder_instr_insert(b, &t->instr);
   return &t->def;
}

static bool
lower_level_read(nir_builder *b, nir_tex_instr *tex, void *data)
{
   const struct level_reads_data *d = data;
   const unsigned u = tex->texture_index;
   const int li = nir_tex_instr_src_index(tex, nir_tex_src_lod);
   const int si = nir_tex_instr_src_index(tex, nir_tex_src_texture_handle);

   if (!(tex->backend_flags & SGX_TEX_LEVEL_READ) || tex->op != nir_texop_txl || u >= d->n ||
       !d->units[u].levels || tex->sampler_dim != GLSL_SAMPLER_DIM_2D || tex->is_array ||
       tex->is_shadow || tex->coord_components != 2 || li < 0 || tex->num_srcs != (si < 0 ? 2 : 3))
      return false;
   const struct sgx_level_reads *r = &d->units[u];
   const bool two = r->mip_linear && !(tex->backend_flags & SGX_TEX_WHOLE_LOD) && r->levels > 1;
   nir_def *st = si < 0 ? NULL : tex->src[si].src.ssa;

   b->cursor = nir_before_instr(&tex->instr);
   nir_def *lod = nir_f2f32(b, tex->src[li].src.ssa);

   /* (magnified up to 0.5: level 0 alone) */
   if (two && r->mag_half)
      lod = nir_bcsel(b, nir_flt(b, nir_imm_float(b, SGX_LEVEL_MAG_HALF), lod), lod,
                      nir_imm_float(b, 0.0f));
   nir_def *texel = level_texel(b, tex, lod, two ? SGX_TEX_LEVEL_FLOOR : 0, st);

   if (two)
      texel = nir_flrp(b, texel, level_texel(b, tex, lod, SGX_TEX_LEVEL_FLOOR | SGX_TEX_LEVEL_NEXT, st),
                       nir_f2fN(b, nir_replicate(b, nir_ffract(b, lod), texel->num_components),
                                texel->bit_size));
   nir_def_replace(&tex->def, texel);
   return true;
}

bool
sgx_lower_level_reads(nir_shader *s, const struct sgx_level_reads *units, unsigned n)
{
   struct level_reads_data d = {units, n};

   return nir_shader_tex_pass(s, lower_level_read, nir_metadata_control_flow, &d);
}

/*
 * A repeated or mirrored NPOT axis read LINEAR (struct sgx_npot_wrap, sgx_compiler.h): the program does the filter along those axes. Per axis, at a level n texels
 * wide, x = s * n - 0.5 gives GL's two texels floor(x) and floor(x) + 1 and the weight fract(x);
 * each index is wrapped here (REPEAT: modulo n; MIRRORED_REPEAT: modulo 2n, then folded) and read at
 * its center in the first period, (j + 0.5 + SGX_NPOT_WRAP_NUDGE) / n, where the sampler's own filter
 * gives that texel alone; the other axis keeps the read's own coordinate and the sampler's filter.
 * One axis is two reads mixed by its weight, two axes four. Without mipmaps and with one filter the
 * reads keep the sample's own form; otherwise the LOD is worked out here (lower_lod_ctl's way: the
 * coordinate's coarse derivatives, a textureLod's or textureGrad's own, plus the bias, clamped), the
 * reads take its level explicitly, a LINEAR mip filter mixing two levels' four or eight, and where the
 * LOD asks for a NEAREST filter the sample stays the sampler's. A projected sample is divided first.
 * That is FULL (SGX_NPOT_WRAP_FORM_FULL). BAND keeps one read of the sampler's own, at the program's
 * LOD for a mipmap (lod_fix: the sampler's LOD of an NPOT mipmap is off), and does the filter above
 * only in a branch taken near a period's edge (npot_wrap_band; the 2 x 2's band, since one of its
 * pixels takes the branch for all four); FLAT works both out and picks one, and is BAND's form in
 * divergent flow. A unit with lod_fix and no axis (no LINEAR filter, or a CLAMP one with SGX_NPOT_LOD=2)
 * is that read alone.
 * Before nir_lower_tex: the view's swizzle goes onto each read. Not a sample with an offset, a
 * compare, or in divergent flow when its LOD is implicit.
 */
#define NPOT_WRAP_HALF     0.5f
/* BAND's band widened by the 2 x 2's reach on both sides (npot_wrap_band) */
#define NPOT_WRAP_REACH_SIDES 2.0f
/* one-sided: half of twice the 2 x 2's reach ahead of the deciding pixel (npot_wrap_ahead) */
#define NPOT_WRAP_AHEAD_HALF 0.5f

struct npot_wrap_data {
   const struct sgx_npot_wrap *units;
   unsigned n;
};

nir_def *
sgx_npot_wrap_axis(nir_builder *b, nir_def *x, nir_def *sz, nir_def *inv, bool mirror, nir_def *c[2])
{
   nir_def *p = nir_ffma(b, x, sz, nir_imm_float(b, -NPOT_WRAP_HALF));
   nir_def *i = nir_ffloor(b, p);
   /* the period: n texels, or 2n mirrored */
   nir_def *period = mirror ? nir_fmul_imm(b, sz, 2.0) : sz;
   nir_def *per_inv = mirror ? nir_fmul_imm(b, inv, NPOT_WRAP_HALF) : inv;

   for (unsigned k = 0; k < 2; k++) {
      nir_def *ik = k ? nir_fadd_imm(b, i, 1.0) : i;
      /* (the index plus a half over the period is never a whole number: floor is exact) */
      nir_def *q = nir_ffloor(b, nir_fmul(b, nir_fadd_imm(b, ik, NPOT_WRAP_HALF), per_inv));
      nir_def *m = nir_ffma(b, nir_fneg(b, period), q, ik);

      if (mirror)
         m = nir_fmin(b, m, nir_fsub(b, nir_fadd_imm(b, period, -1.0), m));
      c[k] = nir_fmul(b, nir_fadd_imm(b, m, NPOT_WRAP_HALF + SGX_NPOT_WRAP_NUDGE), inv);
   }
   return nir_fsub(b, p, i);
}

/* a 2D array read's coordinate: s, t and the layer, which the program's reads keep */
#define NPOT_WRAP_ARRAY_COORDS  3u
#define NPOT_WRAP_LAYER_CHANNEL 2u

/* a read like tex's at coord (s and t; an array's layer kept from tex), at level lod (an integer as
 * a float) when not NULL */
static nir_def *
npot_wrap_read(nir_builder *b, nir_tex_instr *tex, nir_def *coord, nir_def *lod)
{
   nir_tex_instr *t = nir_instr_as_tex(nir_instr_clone(b->shader, &tex->instr));
   const int ci = nir_tex_instr_src_index(t, nir_tex_src_coord);

   if (tex->is_array) {
      nir_def *orig = tex->src[nir_tex_instr_src_index(tex, nir_tex_src_coord)].src.ssa;
      nir_def *s_coord = nir_channel(b, coord, 0);
      nir_def *t_coord = nir_channel(b, coord, 1);
      nir_def *layer = nir_channel(b, orig, NPOT_WRAP_LAYER_CHANNEL);

      coord = nir_vec3(b, s_coord, t_coord, layer);
   }
   nir_builder_instr_insert(b, &t->instr);
   nir_src_rewrite(&t->src[ci].src, coord);
   if (lod) {
      static const nir_tex_src_type drop[] = {nir_tex_src_bias, nir_tex_src_ddx, nir_tex_src_ddy,
                                              nir_tex_src_lod, nir_tex_src_min_lod};

      for (unsigned k = 0; k < ARRAY_SIZE(drop); k++) {
         const int j = nir_tex_instr_src_index(t, drop[k]);

         if (j >= 0)
            nir_tex_instr_remove_src(t, j);
      }
      t->op = nir_texop_txl;
      nir_tex_instr_add_src(t, nir_tex_src_lod, lod);
   }
   return &t->def;
}

/* GL's filter along the unit's axes at one level (sz its size, inv 1 / sz; lod NULL: the read's
 * own form) */
static nir_def *
npot_wrap_level(nir_builder *b, nir_tex_instr *tex, const struct sgx_npot_wrap *nw, nir_def *st,
                nir_def *sz, nir_def *inv, nir_def *lod)
{
   nir_def *c[SGX_NPOT_WRAP_AXES][2], *f[SGX_NPOT_WRAP_AXES];

   for (unsigned a = 0; a < SGX_NPOT_WRAP_AXES; a++) {
      if (!(nw->axes & BITFIELD_BIT(a))) {
         c[a][0] = c[a][1] = nir_channel(b, st, a);
         f[a] = NULL;
         continue;
      }
      f[a] = sgx_npot_wrap_axis(b, nir_channel(b, st, a), nir_channel(b, sz, a), nir_channel(b, inv, a),
                            nw->mirror & BITFIELD_BIT(a), c[a]);
   }
   const unsigned n = tex->def.num_components, bits = tex->def.bit_size;
   nir_def *row[2];

   /* (row by row, each mixed before the next is read: fewer texels live at once) */
   for (unsigned y = 0; y < (f[1] ? 2u : 1u); y++) {
      nir_def *t0 = npot_wrap_read(b, tex, nir_vec2(b, c[0][0], c[1][y]), lod);

      row[y] = f[0] ? nir_flrp(b, t0, npot_wrap_read(b, tex, nir_vec2(b, c[0][1], c[1][y]), lod),
                               nir_f2fN(b, nir_replicate(b, f[0], n), bits))
                    : t0;
   }
   return f[1] ? nir_flrp(b, row[0], row[1], nir_f2fN(b, nir_replicate(b, f[1], n), bits)) : row[0];
}

/* the program's filter of a unit's read: the levels' reads at st, mixed, at the LOD lod (NULL without
 * one); without mipmaps and with one filter its reads at level0_lod (NULL: the sample's own form) */
static nir_def *
npot_wrap_full(nir_builder *b, nir_tex_instr *tex, const struct sgx_npot_wrap *nw, nir_def *st, nir_def *lod,
               nir_def *level0_lod)
{
   const bool mips = nw->mip != SGX_NPOT_WRAP_MIP_NONE;
   const bool mixed = nw->mag_linear != nw->min_linear;
   nir_def *size0 = nir_imm_vec2(b, nw->size[0], nw->size[1]);
   nir_def *inv0 = nir_imm_vec2(b, 1.0f / nw->size[0], 1.0f / nw->size[1]);

   if (!mips || !nw->min_linear) {
      /* one level: the first (no mipmaps, or LINEAR only to magnify). Its reads take the LOD the
       * filter is picked by when there are two filters, so that the sampler's filter along the
       * other axis is the one picked here, not one from the wrapped coordinate's derivatives */
      return npot_wrap_level(b, tex, nw, st, size0, inv0,
                             mips ? nir_imm_float(b, 0.0f) : mixed ? lod : level0_lod);
   }
   const float top = nw->top;
   nir_def *l0, *l1 = NULL, *fl = NULL;

   if (nw->mip == SGX_NPOT_WRAP_MIP_NEAREST) {
      /* GL: 0 up to a LOD of 0.5, then ceil(lod + 0.5) - 1 */
      l0 = nir_fmin(b, nir_fmax(b, nir_fceil(b, nir_fadd_imm(b, lod, -NPOT_WRAP_HALF)), nir_imm_float(b, 0.0f)),
                    nir_imm_float(b, top));
   } else {
      nir_def *lp = nir_fmax(b, lod, nir_imm_float(b, 0.0f));
      nir_def *fi = nir_ffloor(b, lp);

      l0 = nir_fmin(b, fi, nir_imm_float(b, top));
      l1 = nir_fmin(b, nir_fadd_imm(b, fi, 1.0), nir_imm_float(b, top));
      fl = nir_fsub(b, lp, fi);
   }
   nir_def *lv[2] = {l0, l1};
   nir_def *v[2];

   for (unsigned k = 0; k < (l1 ? 2u : 1u); k++) {
      /* the level's size: the first one's halved, at least 1 */
      nir_def *sz = nir_fmax(b, nir_ffloor(b, nir_fmul(b, size0, nir_fexp2(b, nir_fneg(b, lv[k])))),
                             nir_imm_vec2(b, 1.0f, 1.0f));

      v[k] = npot_wrap_level(b, tex, nw, st, sz, nir_frcp(b, sz), lv[k]);
   }
   return l1 ? nir_flrp(b, v[0], v[1], nir_f2fN(b, nir_replicate(b, fl, tex->def.num_components), tex->def.bit_size))
             : v[0];
}

/* whether the LOD picks the LINEAR filter of a unit with two (where it picks the NEAREST one, the
 * sampler's own read is right) */
static nir_def *
npot_wrap_linear(nir_builder *b, const struct sgx_npot_wrap *nw, nir_def *lod)
{
   nir_def *mag = nir_fge(b, nir_imm_float(b, nw->mag_half ? SGX_NPOT_WRAP_MAG_HALF : 0.0f), lod);

   return nw->mag_linear ? mag : nir_inot(b, mag);
}

/* a copy of tex with its own sources */
static nir_def *
npot_wrap_same_read(nir_builder *b, nir_tex_instr *tex)
{
   nir_tex_instr *t = nir_instr_as_tex(nir_instr_clone(b->shader, &tex->instr));

   nir_builder_instr_insert(b, &t->instr);
   return &t->def;
}

/* BAND's and FLAT's fast read (lower_npot_wrap): the sampler's own, at the program's LOD for a mipmap
 * with lod_fix (in the magnification range one that magnifies, past it no further than the last
 * level) */
static nir_def *
npot_wrap_fast(nir_builder *b, nir_tex_instr *tex, const struct sgx_npot_wrap *nw, nir_def *st, nir_def *lod)
{
   if (nw->mip == SGX_NPOT_WRAP_MIP_NONE || !nw->lod_fix)
      return npot_wrap_same_read(b, tex);
   const float mag_to = nw->mag_half ? SGX_NPOT_WRAP_MAG_HALF : 0.0f;
   /* (with one filter both ways the first level's magnification is its minification) */
   nir_def *at = nir_fmin(b, lod, nir_imm_float(b, nw->top));

   if (nw->mag_linear != nw->min_linear)
      at = nir_bcsel(b, nir_fge(b, nir_imm_float(b, mag_to), lod), nir_imm_float(b, SGX_NPOT_WRAP_MAG_LOD), at);
   return npot_wrap_read(b, tex, st, at);
}

/* the band's start and width before a REPEAT or MIRRORED_REPEAT edge, in texels of the level */
static float
npot_wrap_lead(bool mirror)
{
   return mirror ? NPOT_WRAP_HALF + SGX_NPOT_WRAP_BAND_GUARD : NPOT_WRAP_HALF;
}

static float
npot_wrap_width(bool mirror)
{
   return mirror ? 2.0f * (NPOT_WRAP_HALF + SGX_NPOT_WRAP_BAND_GUARD) : NPOT_WRAP_HALF + SGX_NPOT_WRAP_BAND_GUARD;
}

/* BAND and FLAT: whether s is in the band of an axis whose coarsest level read has 1 / r texels (r is
 * 1 / n): REPEAT from half a texel before a period's end to the guard past it, MIRRORED_REPEAT half a
 * texel and the guard either side of it. fract(s + lead r) < width r; with reach (BAND; NULL for FLAT)
 * the band widened by it either side: whether any pixel of the 2 x 2, whose coordinates are within
 * reach of this one's (npot_wrap_reach), is in it. With ahead too (a one-sided band, npot_wrap_ahead:
 * twice how far the 2 x 2 reaches past this pixel's coordinate) the 2 x 2's coordinates are from
 * s + (ahead - 2 reach) / 2 to s + ahead / 2: the band widened by reach on that side alone */
static nir_def *
npot_wrap_band(nir_builder *b, nir_def *s, nir_def *r, bool mirror, nir_def *reach, nir_def *ahead)
{
   nir_def *from = nir_ffma(b, r, nir_imm_float(b, npot_wrap_lead(mirror)), s);
   nir_def *span = nir_fmul_imm(b, r, npot_wrap_width(mirror));

   if (ahead) {
      from = nir_ffma(b, ahead, nir_imm_float(b, NPOT_WRAP_AHEAD_HALF), from);
      span = nir_fadd(b, span, reach);
   } else if (reach) {
      from = nir_fadd(b, from, reach);
      span = nir_ffma(b, reach, nir_imm_float(b, NPOT_WRAP_REACH_SIDES), span);
   }
   return nir_flt(b, nir_ffract(b, from), span);
}

/* the same for every axis of nw at once (SGX_NPOT_LEAN): st, r, reach and ahead of those axes alone;
 * without mipmaps r is the first level's, and the band's start and width constants */
static nir_def *
npot_wrap_band_lean(nir_builder *b, const struct sgx_npot_wrap *nw, nir_def *st, nir_def *r, nir_def *reach,
                    nir_def *ahead)
{
   const bool mips = nw->mip != SGX_NPOT_WRAP_MIP_NONE;
   float lead[SGX_NPOT_WRAP_AXES], width[SGX_NPOT_WRAP_AXES];
   unsigned n = 0;

   for (unsigned a = 0; a < SGX_NPOT_WRAP_AXES; a++) {
      if (!(nw->axes & BITFIELD_BIT(a)))
         continue;
      const bool mirror = nw->mirror & BITFIELD_BIT(a);
      const float inv = mips ? 1.0f : 1.0f / nw->size[a];

      lead[n] = npot_wrap_lead(mirror) * inv;
      width[n] = npot_wrap_width(mirror) * inv;
      n++;
   }
   nir_def *lv = nir_build_imm(b, n, 32, (nir_const_value[]){nir_const_value_for_float(lead[0], 32),
                                                            nir_const_value_for_float(lead[n - 1], 32)});
   nir_def *wv = nir_build_imm(b, n, 32, (nir_const_value[]){nir_const_value_for_float(width[0], 32),
                                                            nir_const_value_for_float(width[n - 1], 32)});
   nir_def *from = mips ? nir_ffma(b, r, lv, st) : nir_fadd(b, st, lv);
   nir_def *span = mips ? nir_fmul(b, r, wv) : wv;

   if (ahead) {
      from = nir_ffma(b, ahead, nir_replicate(b, nir_imm_float(b, NPOT_WRAP_AHEAD_HALF), n), from);
      span = nir_fadd(b, span, reach);
   } else {
      from = nir_fadd(b, from, reach);
      span = nir_ffma(b, reach, nir_replicate(b, nir_imm_float(b, NPOT_WRAP_REACH_SIDES), n), span);
   }
   if (n == 1)
      return nir_flt(b, nir_ffract(b, from), span);
   /* in either axis's band: the least of the two distances into it below 0 (one test, no masks
    * joined) */
   nir_def *d = nir_fsub(b, nir_ffract(b, from), span);

   return nir_flt(b, nir_fmin(b, nir_channel(b, d, 0), nir_channel(b, d, 1)), nir_imm_float(b, 0.0f));
}

/* a one-sided band's (SGX_NPOT_BAND_ONE_SIDED + corner) twice how far the 2 x 2's coordinates reach past
 * the deciding pixel's, per axis: the other three at +-dx, +-dy and their sum, so reach plus the signed
 * pair, |dx| + |dy| + (+-dx) + (+-dy) */
static nir_def *
npot_wrap_ahead(nir_builder *b, nir_def *dx, nir_def *dy, nir_def *reach, unsigned band)
{
   const unsigned corner = band - SGX_NPOT_BAND_ONE_SIDED;
   nir_def *x = corner & SGX_NPOT_BAND_CORNER_NEG_X_FLAG ? nir_fneg(b, dx) : dx;
   nir_def *y = corner & SGX_NPOT_BAND_CORNER_NEG_Y_FLAG ? nir_fneg(b, dy) : dy;

   return nir_fadd(b, reach, nir_fadd(b, x, y));
}

/* how far the coordinates of the 2 x 2 reach from this pixel's, per axis: |d/dx| + |d/dy|. A branch
 * is taken or not by one pixel of a 2 x 2 for all four (ISA.md "A divergent branch"), so BAND's
 * test asks whether any of them is in the band */
static nir_def *
npot_wrap_reach(nir_builder *b, nir_def *dx, nir_def *dy)
{
   return nir_fadd(b, nir_fabs(b, dx), nir_fabs(b, dy));
}

/* BAND and FLAT: a bound of 1 / n of the coarsest level a LOD reads, per axis (n0 the first level's
 * size): level l = min(ceil(max(lod, 0)), top) with a LINEAR mip filter, GL's NEAREST one's (0 up to a
 * LOD of 0.5, then ceil(lod - 0.5)) otherwise. n = floor(n0 / 2^l) is at least (n0 + 1) / 2^l - 1, so
 * 1 / max((n0 + 1) 2^-l - 1, 1) bounds it, exact at level 0 (and at n = 1). -l is
 * floor(min(-lod, 0)), at least -top */
static nir_def *
npot_wrap_coarsest(nir_builder *b, const struct sgx_npot_wrap *nw, nir_def *lod)
{
   nir_def *l = nw->mip == SGX_NPOT_WRAP_MIP_LINEAR ? lod : nir_fadd_imm(b, lod, -NPOT_WRAP_HALF);
   nir_def *neg_l = nir_fmax(b, nir_ffloor(b, nir_fmin(b, nir_fneg(b, l), nir_imm_float(b, 0.0f))),
                             nir_imm_float(b, -(float)nw->top));
   nir_def *q = nir_fexp2(b, neg_l);

   return nir_frcp(b, nir_fmax(b, nir_ffma(b, nir_imm_vec2(b, nw->size[0] + 1.0f, nw->size[1] + 1.0f), q,
                                           nir_imm_vec2(b, -1.0f, -1.0f)),
                               nir_imm_vec2(b, 1.0f, 1.0f)));
}

static bool
lower_npot_wrap(nir_builder *b, nir_tex_instr *tex, const struct npot_wrap_data *d, bool divergent)
{
   const unsigned u = tex->texture_index;

   if (u >= d->n || (!d->units[u].axes && !d->units[u].lod_fix) || tex->sampler_dim != GLSL_SAMPLER_DIM_2D ||
       (tex->is_array && tex->coord_components != NPOT_WRAP_ARRAY_COORDS) || tex->is_shadow ||
       nir_alu_type_get_base_type(tex->dest_type) != nir_type_float ||
       (tex->op != nir_texop_tex && tex->op != nir_texop_txb && tex->op != nir_texop_txl &&
        tex->op != nir_texop_txd) ||
       nir_tex_instr_src_index(tex, nir_tex_src_coord) < 0 ||
       nir_tex_instr_src_index(tex, nir_tex_src_offset) >= 0 ||
       nir_tex_instr_src_index(tex, nir_tex_src_texture_deref) >= 0 ||
       nir_tex_instr_src_index(tex, nir_tex_src_texture_handle) >= 0)
      return false;
   const struct sgx_npot_wrap *nw = &d->units[u];
   const bool mips = nw->mip != SGX_NPOT_WRAP_MIP_NONE;
   const bool mixed = nw->mag_linear != nw->min_linear;
   const bool implicit = tex->op == nir_texop_tex || tex->op == nir_texop_txb;
   /* the LOD is needed for the levels or to pick the filter */
   const bool need_lod = mips || mixed;

   if (need_lod && implicit && divergent)
      return false;
   /* BAND's test needs the 2 x 2's coordinates, which flow that some of its pixels skip has not: FLAT
    * there */
   const uint8_t form = nw->form == SGX_NPOT_WRAP_FORM_BAND && divergent ? SGX_NPOT_WRAP_FORM_FLAT : nw->form;
   b->cursor = nir_before_instr(&tex->instr);
   nir_def *q = nir_steal_tex_src(tex, nir_tex_src_projector);
   int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);

   if (q)
      nir_src_rewrite(&tex->src[ci].src, nir_fmul(b, tex->src[ci].src.ssa, nir_frcp(b, q)));
   nir_def *st = nir_f2f32(b, nir_trim_vector(b, tex->src[ci].src.ssa, 2));
   nir_def *lod = NULL;
   /* the coordinate's derivatives: for an implicit LOD, and BAND's reach */
   nir_def *sdx = NULL, *sdy = NULL;

   if ((need_lod && implicit) || (form == SGX_NPOT_WRAP_FORM_BAND && nw->axes)) {
      sdx = nir_ddx_coarse(b, st);
      sdy = nir_ddy_coarse(b, st);
   }
   if (need_lod) {
      if (tex->op == nir_texop_txl) {
         lod = nir_f2f32(b, tex->src[nir_tex_instr_src_index(tex, nir_tex_src_lod)].src.ssa);
      } else {
         nir_def *size0 = nir_imm_vec2(b, nw->size[0], nw->size[1]);
         nir_def *dx, *dy;

         if (tex->op == nir_texop_txd) {
            dx = nir_f2f32(b, nir_trim_vector(b, tex->src[nir_tex_instr_src_index(tex, nir_tex_src_ddx)].src.ssa, 2));
            dy = nir_f2f32(b, nir_trim_vector(b, tex->src[nir_tex_instr_src_index(tex, nir_tex_src_ddy)].src.ssa, 2));
         } else {
            dx = sdx;
            dy = sdy;
         }
         nir_def *sx = nir_fmul(b, dx, size0), *sy = nir_fmul(b, dy, size0);

         lod = nir_fmul_imm(b, nir_flog2(b, nir_fmax(b, nir_fdot(b, sx, sx), nir_fdot(b, sy, sy))),
                            NPOT_WRAP_HALF);
         const int bi = nir_tex_instr_src_index(tex, nir_tex_src_bias);

         if (bi >= 0)
            lod = nir_fadd(b, lod, nir_f2f32(b, tex->src[bi].src.ssa));
      }
      if (form == SGX_NPOT_WRAP_FORM_FULL) {
         lod = nir_fmin(b, nir_fmax(b, nir_fadd_imm(b, lod, nw->lod[0]), nir_imm_float(b, nw->lod[1])),
                        nir_imm_float(b, nw->lod[2]));
      } else {
         /* (a least LOD at or below 0 and a most at or past the last level change nothing BAND reads: its
          * levels and its filter are picked from 0 up, its levels clamped to the last) */
         if (nw->lod[0] != 0.0f)
            lod = nir_fadd_imm(b, lod, nw->lod[0]);
         if (nw->lod[1] > 0.0f)
            lod = nir_fmax(b, lod, nir_imm_float(b, nw->lod[1]));
         if (nw->lod[2] < (float)nw->top)
            lod = nir_fmin(b, lod, nir_imm_float(b, nw->lod[2]));
      }
   }
   if (form == SGX_NPOT_WRAP_FORM_FULL) {
      nir_def *e = npot_wrap_full(b, tex, nw, st, lod, NULL);

      if (!mixed) {
         nir_def_replace(&tex->def, e);
         return true;
      }
      b->cursor = nir_after_instr(&tex->instr);
      nir_def_rewrite_uses_after(&tex->def, nir_bcsel(b, npot_wrap_linear(b, nw, lod), e, &tex->def));
      return true;
   }
   /* BAND and FLAT. The fast read: the sampler's own (a copy, the read itself goes), at the program's
    * LOD for a mipmap with lod_fix (in the magnification range one that magnifies, past it no further
    * than the last level). Lean BAND reads it in its branch's else, where its LOD is explicit or not
    * needed: an implicit one there would miss the later lowering of a read in uniform flow */
   const bool lean = form == SGX_NPOT_WRAP_FORM_BAND && nw->lean && nw->axes;
   const bool fast_else = lean && (mips ? nw->lod_fix : !mixed);
   nir_def *fast = fast_else ? NULL : npot_wrap_fast(b, tex, nw, st, lod);

   if (!nw->axes) {
      nir_def_replace(&tex->def, fast);
      return true;
   }
   /* the band: of the coarsest level the LOD reads (npot_wrap_coarsest), which holds the finer one's.
    * In BAND, of the 2 x 2 (npot_wrap_reach), one-sided toward the other three pixels with a
    * SGX_NPOT_BAND_ONE_SIDED + corner band (npot_wrap_ahead) */
   nir_def *r = mips ? npot_wrap_coarsest(b, nw, lod) : nir_imm_vec2(b, 1.0f / nw->size[0], 1.0f / nw->size[1]);
   nir_def *reach = form == SGX_NPOT_WRAP_FORM_BAND ? npot_wrap_reach(b, sdx, sdy) : NULL;
   const bool one_sided = reach && nw->band >= SGX_NPOT_BAND_ONE_SIDED &&
                          nw->band < SGX_NPOT_BAND_ONE_SIDED + SGX_NPOT_BAND_CORNERS;
   nir_def *ahead = one_sided ? npot_wrap_ahead(b, sdx, sdy, reach, nw->band) : NULL;
   nir_def *band = NULL;

   if (lean) {
      const unsigned mask = nw->axes & BITFIELD_MASK(SGX_NPOT_WRAP_AXES);

      band = npot_wrap_band_lean(b, nw, nir_channels(b, st, mask), mips ? nir_channels(b, r, mask) : NULL,
                                 nir_channels(b, reach, mask), ahead ? nir_channels(b, ahead, mask) : NULL);
   } else {
      for (unsigned a = 0; a < SGX_NPOT_WRAP_AXES; a++) {
         if (!(nw->axes & BITFIELD_BIT(a)))
            continue;
         nir_def *in = npot_wrap_band(b, nir_channel(b, st, a), nir_channel(b, r, a), nw->mirror & BITFIELD_BIT(a),
                                      reach ? nir_channel(b, reach, a) : NULL,
                                      ahead ? nir_channel(b, ahead, a) : NULL);
         band = band ? nir_ior(b, band, in) : in;
      }
   }
   /* (a NEAREST filter has no seam: only where the LOD picks the LINEAR one) */
   if (mixed)
      band = nir_iand(b, band, npot_wrap_linear(b, nw, lod));
   /* the program's filter: its reads at explicit LODs (the first level's at 0), none implicit in a branch */
   nir_def *v;

   if (form == SGX_NPOT_WRAP_FORM_BAND) {
      nir_push_if(b, band);
      nir_def *e = npot_wrap_full(b, tex, nw, st, lod, nir_imm_float(b, 0.0f));
      if (fast_else) {
         nir_push_else(b, NULL);
         fast = npot_wrap_fast(b, tex, nw, st, lod);
      }
      nir_pop_if(b, NULL);
      v = nir_if_phi(b, e, fast);
   } else {
      v = nir_bcsel(b, band, npot_wrap_full(b, tex, nw, st, lod, nir_imm_float(b, 0.0f)), fast);
   }
   nir_def_replace(&tex->def, v);
   return true;
}

/* a read and whether its flow was divergent before the pass */
struct npot_wrap_site {
   nir_tex_instr *tex;
   bool divergent;
};

bool
sgx_lower_npot_wrap(nir_shader *s, const struct sgx_npot_wrap *units, unsigned n)
{
   struct npot_wrap_data d = {units, n};
   bool progress = false;

   nir_foreach_function_impl (impl, s) {
      /* the reads first, with their flow's divergence: BAND adds branches, which split the blocks */
      struct util_dynarray sites;
      bool any = false;

      util_dynarray_init(&sites, NULL);
      nir_foreach_block (blk, impl)
         nir_foreach_instr (in, blk)
            if (in->type == nir_instr_type_tex)
               util_dynarray_append(&sites, ((struct npot_wrap_site){nir_instr_as_tex(in), blk->divergent}));
      nir_builder b = nir_builder_create(impl);

      util_dynarray_foreach (&sites, struct npot_wrap_site, site)
         any |= lower_npot_wrap(&b, site->tex, &d, site->divergent);
      util_dynarray_fini(&sites);
      nir_progress(any, impl, nir_metadata_none);
      progress |= any;
   }
   return progress;
}

static bool
has_noperspective(nir_shader *nir, bool vertex)
{
   nir_foreach_variable_with_modes (
      var, nir, vertex ? nir_var_shader_out : nir_var_shader_in)
      /* (before linking, user varyings have no location yet) */
      if (var->data.interpolation == INTERP_MODE_NOPERSPECTIVE &&
          (var->data.location < 0 || var->data.location >= VARYING_SLOT_VAR0) &&
          var_used(nir, var, vertex))
         return true;
   return false;
}

/* Whether a varying travels as two exact 16-bit rows.  Only an ES lowp or
 * mediump integer may narrow to one F32 dword: highp, and desktop GLSL's
 * (no precision), keep 32 bits.  A packed slot whose name lists several
 * contributors keeps both halves: a highp one among them would lose its
 * upper bits (fragment_out.random.9/.18).  The narrowing layout's rule is
 * sgx_split_integer_varying_narrowing. */
bool
sgx_narrow_precision(unsigned precision)
{
   return precision == GLSL_PRECISION_MEDIUM ||
          precision == GLSL_PRECISION_LOW;
}

bool
sgx_split_integer_varying(const struct nir_variable *var)
{
   const struct glsl_type *t = glsl_without_array(var->type);

   if (!glsl_base_type_is_integer(glsl_get_base_type(t)))
      return false;
   if (!sgx_narrow_precision(var->data.precision))
      return true;
   return var->name && !strncmp(var->name, "packed:", 7) &&
          strchr(var->name + 7, ',');
}

/* A highp flat float (every desktop one: st's inputs and outputs are
 * highp) travels as two exact 16-bit rows too: the iteration of three equal
 * infinities is NaN (inf - inf in the plane), and one F32 row loses NaN
 * payloads and denormals (piglit isinf-and-isnan vs_fbo).  A flat float GLSL
 * packs (a scalar, vec2 or vec3) is in an integer slot, split already; this
 * is the unpacked vec4 or matrix column.  lowp/mediump ones keep one row. */
bool
sgx_split_flat_float(const struct nir_variable *var)
{
   return glsl_get_base_type(glsl_without_array(var->type)) ==
             GLSL_TYPE_FLOAT &&
          var->data.interpolation == INTERP_MODE_FLAT &&
          !sgx_narrow_precision(var->data.precision);
}

bool
sgx_split_integer_varying_narrowing(const struct nir_variable *var)
{
   const struct glsl_type *t = glsl_without_array(var->type);

   /* a packed slot's precision is the widest it holds (mesa/patches/0014);
    * one carrying a flat float's bits ("~f" in its name, 0015) keeps both
    * rows: i2f/f2i would round the payload */
   return glsl_base_type_is_integer(glsl_get_base_type(t)) &&
          (!sgx_narrow_precision(var->data.precision) ||
           (var->name && strstr(var->name, "~f")));
}

void
sgx_assign_varyings(nir_shader *nir, bool vertex, struct sgx_varyings *out)
{
   nir_variable *vars[32];
   unsigned n = 0;
   nir_variable_mode mode = vertex ? nir_var_shader_out : nir_var_shader_in;

   memset(out, 0, sizeof(*out));
   nir_foreach_variable_with_modes (var, nir, mode) {
      /* (before linking, user varyings have no location yet) */
      bool builtin =
         !strncmp(var->name, "gl_", 3) ||
         (var->data.location >= 0 && var->data.location < VARYING_SLOT_VAR0);
      if (vertex && builtin &&
          (var->data.location == VARYING_SLOT_PSIZ ||
           !strcmp(var->name, "gl_PointSize")) &&
          var_used(nir, var, true))
         out->point_size = true;
      /* the point-sprite coordinate is iterated from set 0, the set a vertex
       * shader that writes gl_PointSize reserves (gl_PointCoord = list A
       * iterator 1) */
      if (!vertex && builtin &&
          (var->data.location == VARYING_SLOT_PNTC ||
           !strcmp(var->name, "gl_PointCoord")) &&
          var_used(nir, var, false))
         out->point_size = true;
      if (builtin || n >= 32)
         continue;
      if (!var_used(nir, var, vertex))
         continue;
      vars[n++] = var;
   }
   /* stable sort: rank, then larger arrays first */
   for (unsigned i = 1; i < n; i++) {
      for (unsigned j = i; j > 0; j--) {
         nir_variable *a = vars[j - 1], *b = vars[j];
         int ra = type_rank(a->type), rb = type_rank(b->type);
         unsigned la =
            glsl_type_is_array(a->type) ? glsl_get_length(a->type) : 1;
         unsigned lb =
            glsl_type_is_array(b->type) ? glsl_get_length(b->type) : 1;
         if (ra < rb || (ra == rb && la >= lb))
            break;
         vars[j - 1] = b;
         vars[j] = a;
      }
   }
   unsigned set = 0;
   if (out->point_size) {
      out->set_comps[0] = 2;
      set = 1;
   }
   for (unsigned i = 0; i < n; i++) {
      nir_variable *var = vars[i];
      const struct glsl_type *e = glsl_without_array(var->type);
      unsigned len =
         glsl_type_is_array(var->type) ? glsl_get_length(var->type) : 1;
      unsigned cols = glsl_get_matrix_columns(e);
      struct sgx_varying *v = &out->v[out->n++];
      snprintf(v->name, sizeof v->name, "%s", var->name);
      v->location = var->data.location;
      v->bits = glsl_base_type_is_integer(glsl_get_base_type(e)) &&
                sgx_bitcast_carrier(nir, var);
      v->rows = len * cols;
      v->coord = !vertex && sgx_frag_input_is_coord(nir, var);
      v->comps = glsl_get_vector_elements(e);
      v->precision = var->data.precision;
      if ((glsl_base_type_is_integer(glsl_get_base_type(e)) &&
           sgx_split_integer_varying(var)) ||
          sgx_split_flat_float(var)) {
         var->data.precision = GLSL_PRECISION_HIGH;
         v->precision = GLSL_PRECISION_HIGH;
         v->split = true;
         v->rows *= 2;
      }
      v->set = set;
      for (unsigned r = 0; r < v->rows; r++, set++)
         if (set < SGX_MAX_SETS)
            out->set_comps[set] = v->comps;
   }
   if (has_noperspective(nir, vertex) && out->n < ARRAY_SIZE(out->v)) {
      struct sgx_varying *v = &out->v[out->n++];
      snprintf(v->name, sizeof v->name, "%s", SGX_NOPERSPECTIVE_W);
      v->rows = v->comps = 1;
      v->precision = GLSL_PRECISION_HIGH;
      v->set = set;
      if (set < SGX_MAX_SETS)
         out->set_comps[set] = 1;
   }
   sgx_pack_varyings(out, false);
}

/* the components a set's used mask reaches, rounded to the pairs USSE2
 * iterates */
static unsigned
vary_set_cost(uint8_t mask)
{
   unsigned hi = 0;

   for (unsigned b = 4; b-- > 0;)
      if (mask & (1u << b)) {
         hi = b + 1;
         break;
      }
   return ALIGN_POT(hi, 2);
}

uint8_t
sgx_frag_input_comps_read(nir_shader *nir, nir_variable *var)
{
   const nir_component_mask_t all =
      nir_component_mask(glsl_get_vector_elements(glsl_without_array(var->type)));
   nir_component_mask_t mask = 0;
   int loc = var->data.location;

   nir_foreach_function_impl (impl, nir) {
      nir_foreach_block (block, impl) {
         nir_foreach_instr (instr, block) {
            if (instr->type == nir_instr_type_deref) {
               nir_deref_instr *d = nir_instr_as_deref(instr);

               /* (anything but the variable itself: an element, a cast) */
               if (d->deref_type != nir_deref_type_var && nir_deref_instr_get_variable(d) == var)
                  return all;
               continue;
            }
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);

            if (in->intrinsic == nir_intrinsic_load_input ||
                in->intrinsic == nir_intrinsic_load_interpolated_input) {
               if (nir_intrinsic_io_semantics(in).location == loc)
                  mask |= nir_def_components_read(&in->def) << nir_intrinsic_component(in);
               continue;
            }
            for (unsigned s = 0; s < nir_intrinsic_infos[in->intrinsic].num_srcs; s++) {
               nir_deref_instr *d = nir_src_as_deref(in->src[s]);

               if (!d || nir_deref_instr_get_variable(d) != var)
                  continue;
               if (in->intrinsic != nir_intrinsic_load_deref || d->deref_type != nir_deref_type_var)
                  return all;
               mask |= nir_def_components_read(&in->def);
            }
         }
      }
   }
   return mask & all;
}
/* The packing below as a search, for a layout the first fit leaves no room
 * in though its components fit (dEQP-GLES3 transform_feedback.random*: 36
 * and 39 of the 40).  Largest varying first, each tried at every set and
 * component; a set holds flat varyings or interpolated ones, not both (a
 * mixed set is iterated, sgx_iter.flat), unless no layout keeps them apart.
 * At most PACK_STEPS placements: a program that needs more fails to link. */
#define PACK_STEPS 100000

struct pack_state {
   struct sgx_varyings *out;
   uint8_t order[ARRAY_SIZE(((struct sgx_varyings *)0)->v)];
   uint8_t used[SGX_MAX_SETS], kind[SGX_MAX_SETS];
   unsigned steps, left;
   bool kinds;
};

static bool
pack_place(struct pack_state *p, unsigned k)
{
   if (k == p->out->n)
      return true;
   struct sgx_varying *v = &p->out->v[p->order[k]];
   unsigned mask = (1u << v->comps) - 1, room = 0, need = v->rows * v->comps;
   uint8_t kind = v->flat ? 1 : 2;

   for (unsigned st = 0; st < SGX_MAX_SETS; st++)
      room += 4 - util_bitcount(p->used[st]);
   if (room < p->left)
      return false;
   for (unsigned st = 0; st + v->rows <= SGX_MAX_SETS; st++) {
      for (unsigned c = 0; c + v->comps <= 4; c++) {
         uint8_t kinds[SGX_MAX_SETS];
         bool ok = true;

         for (unsigned r = 0; r < v->rows && ok; r++) {
            ok = !(p->used[st + r] & mask << c) &&
                 (!p->kinds || !p->kind[st + r] || p->kind[st + r] == kind);
         }
         if (!ok)
            continue;
         if (++p->steps > PACK_STEPS)
            return false;
         memcpy(kinds, p->kind, sizeof(kinds));
         for (unsigned r = 0; r < v->rows; r++) {
            p->used[st + r] |= mask << c;
            p->kind[st + r] = kind;
         }
         v->set = st;
         v->comp = c;
         p->left -= need;
         if (pack_place(p, k + 1))
            return true;
         p->left += need;
         for (unsigned r = 0; r < v->rows; r++)
            p->used[st + r] &= ~(mask << c);
         memcpy(p->kind, kinds, sizeof(kinds));
      }
   }
   return false;
}

static bool
pack_search(struct sgx_varyings *out)
{
   struct pack_state p = {.out = out};

   for (unsigned i = 0; i < out->n; i++) {
      unsigned j = i, sz = out->v[i].rows * out->v[i].comps;

      /* (stable: rows * comps, then rows, falling) */
      while (j && (out->v[p.order[j - 1]].rows * out->v[p.order[j - 1]].comps < sz ||
                   (out->v[p.order[j - 1]].rows * out->v[p.order[j - 1]].comps == sz &&
                    out->v[p.order[j - 1]].rows < out->v[i].rows))) {
         p.order[j] = p.order[j - 1];
         j--;
      }
      p.order[j] = i;
   }
   for (int kinds = 1; kinds >= 0; kinds--) {
      memset(p.used, 0, sizeof(p.used));
      memset(p.kind, 0, sizeof(p.kind));
      if (out->point_size) {
         p.used[0] = 0xf;
         p.kind[0] = 3;
      }
      p.left = 0;
      for (unsigned i = 0; i < out->n; i++)
         p.left += out->v[i].rows * out->v[i].comps;
      p.steps = 0;
      p.kinds = kinds;
      if (!pack_place(&p, 0))
         continue;
      memset(out->set_comps, 0, sizeof(out->set_comps));
      if (out->point_size)
         out->set_comps[0] = 2;
      for (unsigned i = 0; i < out->n; i++)
         for (unsigned r = 0; r < out->v[i].rows; r++)
            out->set_comps[out->v[i].set + r] =
               MAX2(out->set_comps[out->v[i].set + r],
                    out->v[i].comp + out->v[i].comps);
      return true;
   }
   return false;
}


static bool
pack_varyings_once(struct sgx_varyings *out, bool pack_shared, bool coord_sets)
{
   bool fits = true;
   for (unsigned i = 0; i < out->n; i++)
      fits &= out->v[i].mem ||
              (out->v[i].set + out->v[i].rows <= SGX_MAX_SETS &&
               out->v[i].comp + out->v[i].comps <= 4);
   if (fits && !pack_shared)
      return true;

   if (pack_shared) {
      /* USSE2: pack the varyings into as few set components as they take
       * (a float varying of its own is a pair of registers, two of them in
       * one set are still one pair). Larger rows and widths first, then
       * each into the placement that adds the fewest iterated registers.
       * Deterministic in the list, so both stages agree. */
      uint8_t used[SGX_MAX_SETS] = {0};
      unsigned idx[ARRAY_SIZE(out->v)];
      /* a set a sampled coordinate has to itself (sgx_varying.coord) */
      bool alone[SGX_MAX_SETS] = {false};
      uint8_t kind[SGX_MAX_SETS] = {0}; /* sgx_varying.kind of what is in the set */
      unsigned n = out->n;

      for (unsigned i = 0; i < n; i++)
         idx[i] = i;
      for (unsigned i = 1; i < n; i++) {
         for (unsigned j = i; j > 0; j--) {
            struct sgx_varying *a = &out->v[idx[j - 1]], *b = &out->v[idx[j]];
            bool swap = a->comps < b->comps ||
                        (a->comps == b->comps && a->rows < b->rows);
            if (!swap)
               break;
            unsigned t = idx[j - 1];
            idx[j - 1] = idx[j];
            idx[j] = t;
         }
      }
      if (out->point_size || out->color)
         used[0] = 0xf;
      for (unsigned i = 0; i < n; i++) {
         struct sgx_varying *v = &out->v[i];

         if (out->color && v->set == 0 && v->comp == 0) {
            used[0] |= ((1u << v->comps) - 1);
            continue;
         }
      }
      for (unsigned ii = 0; ii < n; ii++) {
         struct sgx_varying *v = &out->v[idx[ii]];
         unsigned mask = (1u << v->comps) - 1;
         int best_s = -1, best_c = -1;
         unsigned best_delta = ~0u;

         /* (one in memory has no set: sgx_varying.mem) */
         if (v->mem || (out->color && v->set == 0 && v->comp == 0))
            continue;
         for (unsigned s = 0; s + v->rows <= SGX_MAX_SETS; s++) {
            for (unsigned c = 0; c + v->comps <= 4; c++) {
               bool ok = true;
               unsigned delta = 0;
               for (unsigned r = 0; r < v->rows && ok; r++) {
                  uint8_t before = used[s + r];
                  ok = !(before & (mask << c));
                  ok &= !v->kind || !kind[s + r] || kind[s + r] == v->kind;
                  if (coord_sets)
                     ok &= !alone[s + r] && (!v->coord || (!before && !c));
                  delta += vary_set_cost(before | (mask << c)) -
                           vary_set_cost(before);
               }
               if (!ok)
                  continue;
               if (delta < best_delta ||
                   (delta == best_delta &&
                    (best_s < 0 || s < (unsigned)best_s ||
                     (s == (unsigned)best_s && c < (unsigned)best_c)))) {
                  best_delta = delta;
                  best_s = (int)s;
                  best_c = (int)c;
               }
            }
         }
         if (best_s < 0)
            return false;
         v->set = (unsigned)best_s;
         v->comp = (unsigned)best_c;
         for (unsigned r = 0; r < v->rows; r++) {
            used[v->set + r] |= mask << v->comp;
            alone[v->set + r] |= coord_sets && v->coord;
            kind[v->set + r] = v->kind ? v->kind : kind[v->set + r];
         }
      }
      memset(out->set_comps, 0, sizeof(out->set_comps));
      for (unsigned k = 0; k < SGX_MAX_SETS; k++) {
         unsigned hi = 0;

         for (unsigned b = 4; b-- > 0;)
            if (used[k] & (1u << b)) {
               hi = b + 1;
               break;
            }
         if (hi)
            out->set_comps[k] = hi;
      }
      if (out->point_size && !out->color)
         out->set_comps[0] = MAX2(out->set_comps[0], 2);
      return true;
   }

   /* a set per row while sets remain, then rows into free components of
    * earlier sets. It packs by
    * precision too, but a varying's precision may differ between the stages,
    * each placed on its own, so not here (a mixed set is iterated in f32). A
    * sprite's set 0 is the point coordinate's alone. */
   uint8_t used[SGX_MAX_SETS] = {0};
   unsigned next = out->point_size ? 1 : 0;
   memset(out->set_comps, 0, sizeof(out->set_comps));
   if (out->point_size) {
      used[0] = 0xf;
      out->set_comps[0] = 2;
   }
   for (unsigned i = 0; i < out->n; i++) {
      struct sgx_varying *v = &out->v[i];
      unsigned mask = (1u << v->comps) - 1;
      bool placed = false;
      if (v->mem)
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
         return pack_search(out);
      for (unsigned r = 0; r < v->rows; r++) {
         used[v->set + r] |= mask << v->comp;
         out->set_comps[v->set + r] =
            MAX2(out->set_comps[v->set + r], v->comp + v->comps);
      }
   }
   return true;
}

unsigned
sgx_varying_sets_used(const struct sgx_varyings *v)
{
   unsigned n = 0;

   for (unsigned k = 0; k < SGX_MAX_SETS; k++)
      n += v->set_comps[k] != 0;
   return n;
}

/* A sampled coordinate gets a set of its own (sgx_varying.coord) only while the layout still fits:
 * when it does not, or takes more sets than an SGX544 pixel task iterates, the varyings are packed
 * again without that rule (nine vec2 coordinates, each a set, are five sets packed two to a set) */
bool
sgx_pack_varyings(struct sgx_varyings *out, bool pack_shared)
{
   const bool coord_sets = pack_shared && !(sgx_debug2_env() & SGX_DBG2_NO_COORD_SET);
   struct sgx_varyings *in = coord_sets ? malloc(sizeof(*in)) : NULL;

   if (!in)
      return pack_varyings_once(out, pack_shared, false);
   *in = *out;
   bool ok = pack_varyings_once(out, true, true);

   if (!ok || sgx_varying_sets_used(out) > SGX2_PIXEL_SETS_MAX) {
      *out = *in;
      ok = pack_varyings_once(out, true, false);
   }
   free(in);
   return ok;
}

/* x % (2^n - 1), x unsigned 32-bit: as 2^n = 1 mod 2^n - 1, x's n-bit
 * digits summed, (x & d) + (x >> n) until the sum is at most 2^n, then d
 * itself to 0.  Ands, shifts and adds: 7 for 0x7fffffff, 10 for 0xffff,
 * where nir_lower_idiv's umul_high costs 31 (issue #354).  Not where the
 * folds would cost as much (a small n). */
static bool
mersenne_umod_instr(nir_builder *b, nir_alu_instr *alu, void *data)
{
   uint64_t d, bound = 0xffffffff;
   unsigned n, folds = 0;

   if (alu->op != nir_op_umod || alu->def.bit_size != 32 ||
       !nir_src_is_const(alu->src[1].src))
      return false;
   d = nir_src_comp_as_uint(alu->src[1].src, alu->src[1].swizzle[0]);
   for (unsigned i = 1; i < alu->def.num_components; i++)
      if (nir_src_comp_as_uint(alu->src[1].src, alu->src[1].swizzle[i]) != d)
         return false;
   if (d < 3 || d >= 0xffffffff || (d & (d + 1)))
      return false;
   n = util_logbase2(d + 1);
   for (uint64_t k = bound; k > d + 1; k = d + (k >> n))
      folds++;
   if (3 * folds + 4 > 16)
      return false;
   b->cursor = nir_before_instr(&alu->instr);
   nir_def *x = nir_ssa_for_alu_src(b, alu, 0);
   for (; bound > d + 1; bound = d + (bound >> n))
      x = nir_iadd(b, nir_iand_imm(b, x, d), nir_ushr_imm(b, x, n));
   x = nir_iand_imm(b, nir_iadd(b, x, nir_ushr_imm(b, nir_iadd_imm(b, x, 1), n)),
                    d);
   nir_def_replace(&alu->def, x);
   return true;
}

/* ------------------------------------------------------------------------
 * sin/cos: the hardware's fsin/fcos take quarter turns and are accurate
 * only on [-2, 2) (measured), so reduce: t = 4 * fract(x / 2pi + c) - 2, and
 * sin(x) = fsin(t) for c = 0.5, cos(x) = fsin(t) for c = 0.75.
 * fsin_agx is NIR's sin(t * pi / 2).
 */
static bool
lower_sincos_instr(nir_builder *b, nir_alu_instr *alu, void *data)
{
   if (alu->op != nir_op_fsin && alu->op != nir_op_fcos)
      return false;
   b->cursor = nir_before_instr(&alu->instr);
   nir_def *x = nir_ssa_for_alu_src(b, alu, 0);
   /* (a mediump argument reduced in f32: F16 would keep few bits of the
    * fraction of a larger angle) */
   if (x->bit_size == 16)
      x = nir_f2f32(b, x);
   double c = alu->op == nir_op_fsin ? 0.5 : 0.75;
   nir_def *u = nir_ffract(
      b, nir_fmad(b, x, nir_imm_float(b, 0.5 / M_PI), nir_imm_float(b, c)));
   nir_def *t = nir_fmad(b, u, nir_imm_float(b, 4.0), nir_imm_float(b, -2.0));
   nir_def *r;
   if (*(const bool *)data) {
      /* no fsin (the SGX530, ISA.md "SGX530"): fold t onto [-1, 1]
       * (sin(t * pi/2) = sin((2 - t) * pi/2)), then sin's odd Taylor
       * polynomial to f^11, within 2e-7 there */
      static const float k[] = {-3.598843235e-06f, 1.604411848e-04f, -4.681754135e-03f,
                                7.969262625e-02f, -6.459640975e-01f, 1.570796327f};
      nir_def *f = nir_fmad(
         b, nir_fmin(b, nir_fmax(b, t, nir_imm_float(b, -1.0)), nir_imm_float(b, 1.0)),
         nir_imm_float(b, 2.0), nir_fneg(b, t));
      nir_def *g = nir_fmul(b, f, f);
      r = nir_imm_float(b, k[0]);
      for (unsigned i = 1; i < ARRAY_SIZE(k); i++)
         r = nir_fmad(b, r, g, nir_imm_float(b, k[i]));
      r = nir_fmul(b, r, f);
   } else {
      r = nir_fsin_agx(b, t);
   }
   if (alu->def.bit_size == 16)
      r = nir_f2f16(b, r);
   nir_def_replace(&alu->def, r);
   return true;
}

static bool
lower_sincos(nir_shader *s, bool no_fsin)
{
   return nir_shader_alu_pass(s, lower_sincos_instr, nir_metadata_control_flow,
                              &no_fsin);
}

/* USSE2: sin and cos lowered after the optimization loop, not before it as on the other cores:
 * glmark2's jellyfish vertex program, 162 instructions either way, needs 28 temporaries so and 38
 * before (SGX_COMPILER_DEBUG2=sincosearly: before it) */
static bool
sgx2_sincos_late(const struct sgx_ctx *c)
{
   return c->opts->usse2 && !sgx_debug2(c, SGX_DBG2_SINCOS_EARLY);
}

/* fexp2 flushes its mantissa for small arguments: on the SGX545 the result
 * is exactly 1.0 for every |x| <= 11 * 2^-24 (measured on the hardware), and
 * only starts moving in one-ulp steps above that.  exp, pow, sinh and tanh
 * all lower to exp2, so this single fix covers the whole family.  Recover
 * exp2(x) = 1 + x * ln2 in that range: the quadratic term is far below an
 * ulp of 1.  Only 32-bit arguments are touched: mediump is lowered to F16
 * earlier, where there is no mantissa to recover.  The SGX530 keeps its
 * own lowering (its scalar-function set differs).  Opt-in: it costs four
 * instructions an exp2, and a specular pow() is one, for a value within
 * 4 ulps of 1.0. */
static bool
lower_near_exp2_instr(nir_builder *b, nir_alu_instr *alu, void *data)
{
   if (alu->op != nir_op_fexp2 || alu->def.bit_size != 32)
      return false;

   b->cursor = nir_after_instr(&alu->instr);
   nir_def *x = nir_ssa_for_alu_src(b, alu, 0);
   nir_def *lin = nir_fmad(b, x, nir_imm_float(b, 0.6931471805599453f),
                           nir_imm_float(b, 1.0f));
   nir_def *r = nir_bcsel(b, nir_flt_imm(b, nir_fabs(b, x), 0x1p-20f), lin,
                          &alu->def);

   nir_def_rewrite_uses_after(&alu->def, r);
   return true;
}

static bool
lower_near_exp2(nir_shader *s)
{
   return nir_shader_alu_pass(s, lower_near_exp2_instr,
                              nir_metadata_control_flow, NULL);
}

/* sampler derefs -> texture/sampler indices: the caller's unit for the
 * sampler, else its binding */
struct tex_ctx {
   struct sgx_ctx *c;
};

static unsigned
sampler_number(struct tex_ctx *t, nir_variable *var)
{
   int pinned = place(t->c->opts, SGX_LAYOUT_SAMPLER, var->name);
   return pinned >= 0 ? (unsigned)pinned : var->data.binding;
}

static bool
lower_tex_derefs_instr(nir_builder *b, nir_instr *instr, void *data)
{
   struct tex_ctx *tc = data;
   if (instr->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *tex = nir_instr_as_tex(instr);
   bool progress = false;
   for (int i = tex->num_srcs - 1; i >= 0; i--) {
      nir_tex_src_type t = tex->src[i].src_type;
      if (t != nir_tex_src_texture_deref && t != nir_tex_src_sampler_deref)
         continue;
      nir_variable *var =
         nir_deref_instr_get_variable(nir_src_as_deref(tex->src[i].src));
      unsigned unit = var ? sampler_number(tc, var) : 0;
      if (t == nir_tex_src_texture_deref)
         tex->texture_index = unit;
      else
         tex->sampler_index = unit;
      nir_tex_instr_remove_src(tex, i);
      progress = true;
   }
   return progress;
}

static bool
lower_tex_derefs(nir_shader *s, struct sgx_ctx *c)
{
   struct tex_ctx t = {.c = c};
   return nir_shader_instructions_pass(s, lower_tex_derefs_instr,
                                       nir_metadata_control_flow, &t);
}

/*
 * Wrap modes of a dependent read. The texture words' own wrap applies to an smp at a computed
 * coordinate as it does to the PDS's sample (hardware 2026-12-18, usse2-isa.md "0x1c on hardware:
 * the texture's wrap"): sgx_tri544 op=dep with the in-shader wrap off read every pixel right for
 * clamp to edge (nearest and linear, 64x64 and 17x13, coordinates from -100 to 100), repeat and
 * mirror, with no fault. So a clamp-to-edge axis is left to the texture unit (dep_hw_clamp in
 * sgx_ctx; SGX_COMPILER_DEBUG=nodephwclamp clamps in the shader as before), and so are repeat and
 * mirror (SGX_COMPILER_DEBUG2=nodephwwrap wraps them in the shader as before: a computed or
 * partial coordinate brought into [0, 1) first). Left to the unit, the caustics read of glmark2's
 * jellyfish (repeat, linear) lost its two fract words: 3D phase 63.8 to 56.3 ms at 2048x1536
 * (2026-12-18), and its center pixel became the stock driver's. Clamp to
 * edge in the shader: into [0.5 / size, 1 - 0.5 / size], the centers of the edge texels, where a
 * linear tap and a nearest one both read the edge texel as GL clamps. Repeat: the fraction.
 * Mirror: the folded position, 1 - |2 fract(c / 2) - 1|, held just under 1. The texture's own wrap words stay in force for the
 * taps beside the edge of a repeat or mirror read. The modes and sizes come from the draw's
 * texture words (T0 b3-5 wrap t, b6-8 wrap s: 0 repeat, 1 mirror, 2 clamp; T1 b0-11 height - 1
 * and b12-23 width - 1; gallium/drivers/sgx/sgx_tex544.h). A coordinate that is the start of a
 * varying, whole, is the PDS's, and its wrap is the sampler's.
 */
#define DEP_T0_WRAP_T_SHIFT    3u
#define DEP_T0_WRAP_S_SHIFT    6u
#define DEP_T0_WRAP_MASK       7u
#define DEP_WRAP_VAL_REPEAT    0u
#define DEP_WRAP_VAL_MIRROR    1u
#define DEP_WRAP_VAL_CLAMP     2u
#define DEP_T1_HEIGHT_MASK     0xfffu
#define DEP_T1_WIDTH_SHIFT     12u
#define DEP_T1_WIDTH_MASK      0xfffu
#define DEP_COORD_TOP          (1.0f - 1.0f / 16384.0f)
#define DEP_COORD_HALF         0.5f
#define DEP_MIRROR_PERIOD      2.0f

/* the coordinate's components are the leading ones of one varying read, in order */
static bool
coord_is_whole_varying(nir_def *coord)
{
   nir_scalar first = nir_scalar_resolved(coord, 0);

   if (!nir_scalar_is_intrinsic(first))
      return false;
   if (nir_scalar_intrinsic_op(first) != nir_intrinsic_load_input &&
       nir_scalar_intrinsic_op(first) != nir_intrinsic_load_interpolated_input)
      return false;
   for (unsigned k = 0; k < coord->num_components; k++) {
      nir_scalar s = nir_scalar_resolved(coord, k);

      if (s.def != first.def || s.comp != k)
         return false;
   }
   return true;
}

static nir_def *
dep_wrap_axis(nir_builder *b, nir_def *c, unsigned mode, unsigned size)
{
   switch (mode) {
   case DEP_WRAP_VAL_REPEAT:
      return nir_fsub(b, c, nir_ffloor(b, c));
   case DEP_WRAP_VAL_MIRROR: {
      nir_def *h = nir_fmul_imm(b, c, 1.0f / DEP_MIRROR_PERIOD);
      nir_def *t = nir_fmul_imm(b, nir_fsub(b, h, nir_ffloor(b, h)), DEP_MIRROR_PERIOD);
      nir_def *m = nir_fsub(b, nir_imm_float(b, 1.0f), nir_fabs(b, nir_fadd_imm(b, t, -1.0f)));

      return nir_fmin(b, m, nir_imm_float(b, DEP_COORD_TOP));
   }
   default: {
      float lo = DEP_COORD_HALF / (float)size;

      return nir_fmin(b, nir_fmax(b, c, nir_imm_float(b, lo)), nir_imm_float(b, 1.0f - lo));
   }
   }
}

struct dep_wrap_data {
   const struct sgx_compile_options *o;
   struct sgx_ctx *c;
   bool hw_clamp; /* a clamp-to-edge axis is the texture unit's (not SGX_COMPILER_DEBUG=nodephwclamp) */
   bool hw_wrap;  /* a repeat or mirror axis is the texture unit's (not SGX_COMPILER_DEBUG2=nodephwwrap) */
   bool all; /* the program has a computed coordinate (or the probe): every 2D read is dependent */
   const nir_tex_instr *pds; /* the read the PDS samples (pds_sample_merge): not clamped */
};

/* the texture unit wraps an axis of this mode itself (lower_dep_wrap's comment above) */
static bool
dep_axis_hw(const struct dep_wrap_data *d, unsigned mode)
{
   return mode == DEP_WRAP_VAL_CLAMP ? d->hw_clamp
                                     : (mode == DEP_WRAP_VAL_REPEAT || mode == DEP_WRAP_VAL_MIRROR) && d->hw_wrap;
}

static bool
lower_dep_wrap_instr(nir_builder *b, nir_instr *instr, void *data)
{
   struct dep_wrap_data *d = data;
   const struct sgx_compile_options *o = d->o;

   if (instr->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *tex = nir_instr_as_tex(instr);
   int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);

   if (tex == d->pds || ci < 0 || (tex->op != nir_texop_tex && tex->op != nir_texop_txb && tex->op != nir_texop_txl) ||
       tex->sampler_dim != GLSL_SAMPLER_DIM_2D ||
       tex->is_array || tex->is_shadow || tex->coord_components != 2 ||
       tex->texture_index >= SGX_DEP_TEX_UNITS || !(o->dep_tex_mask >> tex->texture_index & 1) ||
       (!d->all && coord_is_whole_varying(tex->src[ci].src.ssa)))
      return false;
   const uint32_t *w = o->dep_tex_words[tex->texture_index];
   unsigned width = ((w[1] >> DEP_T1_WIDTH_SHIFT) & DEP_T1_WIDTH_MASK) + 1,
            height = (w[1] & DEP_T1_HEIGHT_MASK) + 1;
   unsigned wrap_s = (w[0] >> DEP_T0_WRAP_S_SHIFT) & DEP_T0_WRAP_MASK,
            wrap_t = (w[0] >> DEP_T0_WRAP_T_SHIFT) & DEP_T0_WRAP_MASK;
   /* an axis the texture unit wraps (clamp to edge; repeat and mirror): its coordinate goes to
    * the read as it is */
   const bool hw_s = dep_axis_hw(d, wrap_s), hw_t = dep_axis_hw(d, wrap_t);

   if (hw_s || hw_t)
      d->c->dep_hw_clamp |= BITFIELD_BIT(tex->texture_index);
   if (hw_s && hw_t)
      return false;
   b->cursor = nir_before_instr(instr);
   nir_def *c = tex->src[ci].src.ssa;
   nir_def *s = nir_channel(b, c, 0), *t = nir_channel(b, c, 1);
   /* (s first, then t: not left to the C compiler's argument order) */
   nir_def *ws = hw_s ? s : dep_wrap_axis(b, s, wrap_s, width);
   nir_def *wt = hw_t ? t : dep_wrap_axis(b, t, wrap_t, height);

   nir_src_rewrite(&tex->src[ci].src, nir_vec2(b, ws, wt));
   return true;
}

/* (the dependent reads of a draw whose texture words are known) */
static bool
lower_dep_wrap(nir_shader *s, struct sgx_ctx *c)
{
   const struct sgx_compile_options *o = c->opts;
   struct dep_wrap_data d = {.o = o, .c = c, .all = o->dep_force || o->tex_float ||
                                    sgx2_two_reads_in_arithmetic(c, nir_shader_get_entrypoint(s)) ||
                                    sgx2_reads_a_cube(c, nir_shader_get_entrypoint(s)) ||
                                    sgx2_reads_by_state(nir_shader_get_entrypoint(s)) ||
                                    sgx2_sample_beside_varyings(c, nir_shader_get_entrypoint(s)),
                             .hw_clamp = !sgx_debug(c, SGX_DBG_NO_DEP_HW_CLAMP),
                             .hw_wrap = !sgx_debug2(c, SGX_DBG2_NO_DEP_HW_WRAP)};
   struct sgx2_pds_merge m = {0};

   /* the read the PDS samples keeps its coordinate as it is: the texture unit wraps it */
   d.pds = sgx2_pds_merge_pick(c, nir_shader_get_entrypoint(s), &m);
   c->pds_merge_unit = d.pds ? d.pds->texture_index + 1 : 0;
   c->pds_merged |= d.pds != NULL;

   nir_foreach_function_impl (impl, s) {
      nir_foreach_block (blk, impl) {
         nir_foreach_instr (instr, blk) {
            if (instr->type != nir_instr_type_tex)
               continue;
            nir_tex_instr *tex = nir_instr_as_tex(instr);
            int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);

            if (ci >= 0 && (tex->op == nir_texop_txb || tex->op == nir_texop_txl))
               d.all = true; /* a bias and an lod are smp reads */
            if (ci >= 0 && tex->op == nir_texop_tex &&
                (tex->sampler_dim == GLSL_SAMPLER_DIM_2D || tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE) &&
                !coord_is_whole_varying(tex->src[ci].src.ssa))
               d.all = true;
         }
      }
   }
   return nir_shader_instructions_pass(s, lower_dep_wrap_instr, nir_metadata_control_flow, &d);
}

/* a texel of a tex_f32 unit: its first component, the rest (0, 0, 1),
 * an integer 1 for an integer sampler */
static bool
lower_f32_texel(nir_builder *b, nir_instr *instr, void *data)
{
   uint32_t units = *(const uint32_t *)data;
   if (instr->type != nir_instr_type_tex)
      return false;
   nir_tex_instr *tex = nir_instr_as_tex(instr);
   if (tex->texture_index >= 32 || !(units >> tex->texture_index & 1) ||
       tex->def.num_components != 4 || nir_tex_instr_is_query(tex))
      return false;
   unsigned bits = tex->def.bit_size;
   nir_alu_type base = nir_alu_type_get_base_type(tex->dest_type);
   b->cursor = nir_after_instr(instr);
   nir_def *one = base == nir_type_float ? nir_imm_floatN_t(b, 1, bits)
                                         : nir_imm_intN_t(b, 1, bits);
   nir_def *v = nir_vec4(b, nir_channel(b, &tex->def, 0),
                         nir_imm_intN_t(b, 0, bits), nir_imm_intN_t(b, 0, bits),
                         one);
   nir_def_rewrite_uses_after(&tex->def, v);
   return true;
}

/* gl_FrontFacing as the constant true (see sgx_compile_options.front_sa) */
static bool
front_true_instr(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   if ((in->intrinsic != nir_intrinsic_load_input &&
        in->intrinsic != nir_intrinsic_load_front_face) ||
       (in->intrinsic == nir_intrinsic_load_input &&
        nir_intrinsic_io_semantics(in).location != VARYING_SLOT_FACE))
      return false;
   b->cursor = nir_before_instr(&in->instr);
   nir_def_replace(&in->def, nir_imm_intN_t(b, ~0ull, in->def.bit_size));
   return true;
}

/* The 32-bit value of component comp of a 16-bit integer that a conversion
 * made (f2i16(x), i2i16(y), b2i16(c), a constant), through moves and vectors;
 * NULL when it isn't one */
static nir_def *
int16_as_32(nir_builder *b, nir_def *d, unsigned comp)
{
   if (nir_def_is_const(d) && d->bit_size == 16)
      return nir_imm_int(b, nir_src_comp_as_int(nir_src_for_ssa(d), comp));
   nir_alu_instr *p = nir_def_as_alu_or_null(d);
   if (!p)
      return NULL;
   if (nir_op_is_vec(p->op))
      return int16_as_32(b, p->src[comp].src.ssa, p->src[comp].swizzle[0]);
   nir_def *x = p->src[0].src.ssa;
   unsigned xc = p->src[0].swizzle[comp];
   switch (p->op) {
   case nir_op_mov:
      return int16_as_32(b, x, xc);
   case nir_op_f2i16:
   case nir_op_f2u16: {
      nir_def *f = nir_channel(b, x, xc);
      if (f->bit_size != 32)
         f = nir_f2f32(b, f);
      return p->op == nir_op_f2i16 ? nir_f2i32(b, f) : nir_f2u32(b, f);
   }
   case nir_op_i2i16:
   case nir_op_u2u16:
      return x->bit_size == 32 ? nir_channel(b, x, xc) : int16_as_32(b, x, xc);
   case nir_op_b2i16:
      return nir_b2i32(b, nir_channel(b, x, xc));
   case nir_op_bcsel: {
      nir_def *t = int16_as_32(b, p->src[1].src.ssa, p->src[1].swizzle[comp]);
      nir_def *e = int16_as_32(b, p->src[2].src.ssa, p->src[2].swizzle[comp]);
      return t && e ? nir_bcsel(b, nir_channel(b, x, xc), t, e) : NULL;
   }
   default:
      return NULL;
   }
}

/* What nir_lower_bit_size leaves of 16-bit integers (mediump int in F16
 * mode) are conversions at the edges: read them from the 32-bit value */
static bool
int16_conv_instr(nir_builder *b, nir_alu_instr *alu, void *data)
{
   if ((alu->op == nir_op_i2i32 || alu->op == nir_op_u2u32) &&
       nir_src_bit_size(alu->src[0].src) == 32) {
      /* (what's left of a 16-bit round trip) */
      b->cursor = nir_before_instr(&alu->instr);
      nir_def_replace(&alu->def, nir_ssa_for_alu_src(b, alu, 0));
      return true;
   }
   if (nir_op_infos[alu->op].num_inputs != 1 ||
       nir_src_bit_size(alu->src[0].src) != 16)
      return false;
   if (alu->op != nir_op_i2i32 && alu->op != nir_op_u2u32 &&
       alu->op != nir_op_i2f32 && alu->op != nir_op_u2f32 &&
       alu->op != nir_op_i2f16 && alu->op != nir_op_u2f16)
      return false;
   b->cursor = nir_before_instr(&alu->instr);
   nir_def *xs[NIR_MAX_VEC_COMPONENTS];
   for (unsigned k = 0; k < alu->def.num_components; k++) {
      xs[k] = int16_as_32(b, alu->src[0].src.ssa, alu->src[0].swizzle[k]);
      if (!xs[k])
         return false;
   }
   nir_def *x = nir_vec(b, xs, alu->def.num_components);
   nir_def *r = x;
   if (alu->op == nir_op_i2f32 || alu->op == nir_op_i2f16)
      r = nir_i2f32(b, x);
   else if (alu->op == nir_op_u2f32 || alu->op == nir_op_u2f16)
      r = nir_u2f32(b, x);
   if (alu->def.bit_size == 16)
      r = nir_f2f16(b, r);
   nir_def_replace(&alu->def, r);
   return true;
}

/* float(i) for a mediump result: nir_lower_int_to_float only takes 32-bit
 * conversions, so the i2f32 it turns into a move, then f2f16 */
static bool
i2f16_instr(nir_builder *b, nir_alu_instr *alu, void *data)
{
   if ((alu->op != nir_op_i2f16 && alu->op != nir_op_u2f16) ||
       nir_src_bit_size(alu->src[0].src) != 32)
      return false;
   b->cursor = nir_before_instr(&alu->instr);
   nir_def *x = nir_ssa_for_alu_src(b, alu, 0);
   nir_def_replace(&alu->def,
                   nir_f2f16(b, alu->op == nir_op_i2f16 ? nir_i2f32(b, x)
                                                        : nir_u2f32(b, x)));
   return true;
}

static bool
csel16_instr(nir_builder *b, nir_alu_instr *alu, void *data)
{
   if (alu->op != nir_op_bcsel || alu->def.bit_size != 16)
      return false;
   b->cursor = nir_before_instr(&alu->instr);
   nir_def *cond = nir_b2f32(b, nir_ssa_for_alu_src(b, alu, 0));
   nir_def_replace(&alu->def,
                   nir_b32csel(b, cond, nir_ssa_for_alu_src(b, alu, 1),
                               nir_ssa_for_alu_src(b, alu, 2)));
   return true;
}

/* An f32 op exact under rounding (select, min, max, saturate, negate, abs,
 * move, vec) that only f2f16 reads, over values that are F16 underneath: done
 * in F16, so chains (if / return selects of mediump values) and the uniforms
 * under them stay F16 instead of widening and narrowing again. */
static bool
narrow16_op(nir_op op)
{
   return op == nir_op_bcsel || op == nir_op_fmin || op == nir_op_fmax ||
          op == nir_op_fsat || op == nir_op_fneg || op == nir_op_fabs ||
          nir_op_is_vec_or_mov(op);
}

/* an f32 value whose F16 costs nothing: the f2f32 of one, a constant, a
 * uniform (an F16 constant then), or such an op over them */
static bool
f16_free(nir_def *d, unsigned depth)
{
   nir_instr *p = nir_def_instr(d);
   if (p->type == nir_instr_type_load_const)
      return true;
   if (p->type == nir_instr_type_intrinsic)
      return nir_instr_as_intrinsic(p)->intrinsic == nir_intrinsic_load_uniform;
   if (p->type != nir_instr_type_alu || depth > 8)
      return false;
   nir_alu_instr *a = nir_instr_as_alu(p);
   if (a->op == nir_op_f2f32)
      return nir_src_bit_size(a->src[0].src) == 16;
   if (!narrow16_op(a->op))
      return false;
   for (unsigned j = a->op == nir_op_bcsel ? 1 : 0;
        j < nir_op_infos[a->op].num_inputs; j++)
      if (!f16_free(a->src[j].src.ssa, depth + 1))
         return false;
   return true;
}

static bool
narrow16_instr(nir_builder *b, nir_alu_instr *alu, void *data)
{
   nir_op op = alu->op;
   if (alu->def.bit_size != 32 || !narrow16_op(op))
      return false;
   for (unsigned j = op == nir_op_bcsel ? 1 : 0;
        j < nir_op_infos[op].num_inputs; j++)
      if (!f16_free(alu->src[j].src.ssa, 0))
         return false;
   if (list_is_empty(&alu->def.uses))
      return false;
   nir_foreach_use_including_if (use, &alu->def) {
      nir_instr *u = nir_src_is_if(use) ? NULL : nir_src_use_instr(use);
      if (!u || u->type != nir_instr_type_alu ||
          (nir_instr_as_alu(u)->op != nir_op_f2f16 &&
           nir_instr_as_alu(u)->op != nir_op_f2fmp))
         return false;
   }
   b->cursor = nir_before_instr(&alu->instr);
   unsigned n = nir_op_infos[op].num_inputs;
   /* (each source's f2f16 takes its swizzle: no new 32-bit move to narrow) */
   nir_alu_instr *h = nir_alu_instr_create(b->shader, op);
   for (unsigned j = 0; j < n; j++) {
      if (op == nir_op_bcsel && j == 0) {
         nir_alu_src_copy(&h->src[0], &alu->src[0]);
         continue;
      }
      nir_alu_instr *cv = nir_alu_instr_create(b->shader, nir_op_f2f16);
      nir_alu_src_copy(&cv->src[0], &alu->src[j]);
      nir_def_init(&cv->instr, &cv->def,
                   nir_ssa_alu_instr_src_components(alu, j), 16);
      nir_builder_instr_insert(b, &cv->instr);
      h->src[j].src = nir_src_for_ssa(&cv->def);
      for (unsigned k = 0; k < NIR_MAX_VEC_COMPONENTS; k++)
         h->src[j].swizzle[k] = k;
   }
   nir_def_init(&h->instr, &h->def, alu->def.num_components, 16);
   nir_builder_instr_insert(b, &h->instr);
   nir_foreach_use_safe (use, &alu->def) {
      nir_alu_instr *cv = nir_instr_as_alu(nir_src_use_instr(use));
      b->cursor = nir_before_instr(&cv->instr);
      unsigned swz[NIR_MAX_VEC_COMPONENTS];
      for (unsigned j = 0; j < cv->def.num_components; j++)
         swz[j] = cv->src[0].swizzle[j];
      nir_def_rewrite_uses(
         &cv->def, nir_swizzle(b, &h->def, swz, cv->def.num_components));
   }
   return true;
}

static bool
narrow16(nir_shader *s)
{
   bool progress = false, p = true;
   for (unsigned round = 0; p && round < 64; round++) {
      p = false;
      NIR_PASS(p, s, nir_shader_alu_pass, narrow16_instr,
               nir_metadata_control_flow, NULL);
      if (p) {
         NIR_PASS(_, s, nir_opt_algebraic);
         NIR_PASS(_, s, nir_opt_constant_folding);
         NIR_PASS(_, s, nir_opt_dce);
      }
      progress |= p;
   }
   return progress;
}

static nir_alu_instr *
alu_of(nir_src s)
{
   nir_instr *i = nir_def_instr(s.ssa);
   return i->type == nir_instr_type_alu ? nir_instr_as_alu(i) : NULL;
}

/* The color is packed to U8 with pck's saturation: a clamp to [0, 1] of
 * what is stored there is the pack's own */
static bool
color_sat_instr(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   if (in->intrinsic != nir_intrinsic_store_output)
      return false;
   unsigned loc = nir_intrinsic_io_semantics(in).location;
   if (loc != FRAG_RESULT_COLOR && loc != FRAG_RESULT_DATA0)
      return false;
   nir_alu_instr *a = alu_of(in->src[0]);
   nir_alu_instr *cv = NULL;
   if (a && a->op == nir_op_f2f32) {
      cv = a;
      a = alu_of(a->src[0].src);
   }
   if (!a || a->op != nir_op_fsat)
      return false;
   b->cursor = nir_before_instr(&in->instr);
   nir_def *x = nir_ssa_for_alu_src(b, a, 0);
   if (cv) {
      nir_alu_instr *w = nir_alu_instr_create(b->shader, nir_op_f2f32);
      w->src[0].src = nir_src_for_ssa(x);
      for (unsigned k = 0; k < NIR_MAX_VEC_COMPONENTS; k++)
         w->src[0].swizzle[k] = cv->src[0].swizzle[k];
      nir_def_init(&w->instr, &w->def, cv->def.num_components, 32);
      nir_builder_instr_insert(b, &w->instr);
      x = &w->def;
   }
   nir_src_rewrite(&in->src[0], x);
   return true;
}

/* ------------------------------------------------------------------------
 * fs_mediump: inputs, texels and uniforms that no texture coordinate needs
 * become F16, then every float op over F16 values is rebuilt in F16 (what
 * Mesa's precision lowering does for mediump GLSL), until nothing changes. */

/* true if an ALU ancestor of d is an ffract: lower_word32_wrap's chain
 * (REPEAT and MIRRORED_REPEAT on a strided F32 texture's coordinate) is
 * built around one, and the cube-NPOT lowering's face and projection maths
 * is not */
static bool
alu_ancestor_fract(nir_def *d, struct set *seen)
{
   nir_alu_instr *alu = nir_def_as_alu_or_null(d);

   if (!alu || _mesa_set_search(seen, &alu->instr))
      return false;
   _mesa_set_add(seen, &alu->instr);
   if (alu->op == nir_op_ffract)
      return true;
   for (unsigned j = 0; j < nir_op_infos[alu->op].num_inputs; j++)
      if (!nir_src_is_const(alu->src[j].src) &&
          alu_ancestor_fract(alu->src[j].src.ssa, seen))
         return true;
   return false;
}

/* add the ALU feeding d, and d itself, to out */
static void
collect_coord_alu(struct set *out, nir_def *d)
{
   nir_alu_instr *alu = nir_def_as_alu_or_null(d);
   if (!alu || _mesa_set_search(out, &alu->instr))
      return;
   _mesa_set_add(out, &alu->instr);
   for (unsigned j = 0; j < nir_op_infos[alu->op].num_inputs; j++)
      if (!nir_src_is_const(alu->src[j].src))
         collect_coord_alu(out, alu->src[j].src.ssa);
}

static bool
feeds_coord(nir_def *d, unsigned depth, const struct set *coord_ops)
{
   nir_foreach_use_including_if (use, d) {
      if (nir_src_is_if(use))
         continue;
      nir_instr *u = nir_src_use_instr(use);
      if (u->type == nir_instr_type_tex)
         return true;
      /* moves and vectors the frontend folds into a coordinate, and the
       * wrap chain lower_word32_wrap fuses into a strided F32 texture's
       * coordinate (fmul, ffract, fsub, bcsel), with the arithmetic that
       * feeds it.  Other ALU is not traced: the cube-NPOT lowering in the
       * driver computes a face and its projection before the sample and
       * those must keep their mediump F16 (its coordinates stay F32) */
      if (u->type == nir_instr_type_alu && depth < 8) {
         nir_alu_instr *alu = nir_instr_as_alu(u);

         if ((nir_op_is_vec_or_mov(alu->op) ||
              (coord_ops && _mesa_set_search(coord_ops, u))) &&
             feeds_coord(&alu->def, depth + 1, coord_ops))
            return true;
      }
   }
   return false;
}

/* The load's value, through the moves and vectors the frontend puts between
 * it and its reader, ends in a conversion to an integer: int(v) or uint(v)
 * of a varying. Those can't be iterated in F16: the truncation is exact on
 * the float, so a pixel whose interpolated value is an F16 ULP on the other
 * side of an integer boundary gives the neighboring integer (dEQP's
 * lowp/mediump ivec division: 24 / int(-3.001) = -8, 24 / int(-2.999) = -12,
 * and 24 is no special case -- any small quotient above it) */
static bool
feeds_int_conv(nir_def *d, unsigned depth)
{
   if (!d || depth > 8)
      return false;
   nir_foreach_use_including_if (u, d) {
      if (nir_src_is_if(u))
         continue;
      nir_instr *ui = nir_src_use_instr(u);
      if (ui->type != nir_instr_type_alu)
         continue;
      nir_alu_instr *a = nir_instr_as_alu(ui);
      switch (a->op) {
      case nir_op_f2i32:
      case nir_op_f2u32:
      case nir_op_f2i16:
      case nir_op_f2u16:
         return true;
      case nir_op_mov:
      case nir_op_vec2:
      case nir_op_vec3:
      case nir_op_vec4:
         if (feeds_int_conv(&a->def, depth + 1))
            return true;
         break;
      default:
         break;
      }
   }
   return false;
}

static bool
demote_op(nir_op op)
{
   switch (op) {
   case nir_op_fadd:
   case nir_op_fmul:
   case nir_op_ffma:
   case nir_op_flrp:
   case nir_op_fneg:
   case nir_op_fabs:
   case nir_op_fsat:
   case nir_op_fmin:
   case nir_op_fmax:
   case nir_op_frcp:
   case nir_op_frsq:
   case nir_op_fsqrt:
   case nir_op_fexp2:
   case nir_op_flog2:
   case nir_op_ffloor:
   case nir_op_ffract:
   case nir_op_fdot2:
   case nir_op_fdot3:
   case nir_op_fdot4:
   case nir_op_bcsel:
   case nir_op_mov:
   case nir_op_vec2:
   case nir_op_vec3:
   case nir_op_vec4:
      return true;
   default:
      return false;
   }
}

/* the F16 value an op source is underneath (the f2f32 of one, a constant),
 * through the source's swizzle; NULL if it isn't one */
static nir_def *
src16(nir_builder *b, nir_alu_instr *alu, unsigned j)
{
   unsigned nc = nir_ssa_alu_instr_src_components(alu, j);
   unsigned swz[NIR_MAX_VEC_COMPONENTS];
   for (unsigned k = 0; k < nc; k++)
      swz[k] = alu->src[j].swizzle[k];
   if (nir_src_is_const(alu->src[j].src)) {
      /* (the f2f16 takes the swizzle: a 32-bit move of it would be
       * demoted again, forever) */
      nir_alu_instr *cv = nir_alu_instr_create(b->shader, nir_op_f2f16);
      nir_alu_src_copy(&cv->src[0], &alu->src[j]);
      nir_def_init(&cv->instr, &cv->def, nc, 16);
      nir_builder_instr_insert(b, &cv->instr);
      return &cv->def;
   }
   nir_alu_instr *p = alu_of(alu->src[j].src);
   if (!p || p->op != nir_op_f2f32 || nir_src_bit_size(p->src[0].src) != 16)
      return NULL;
   for (unsigned k = 0; k < nc; k++)
      swz[k] = p->src[0].swizzle[swz[k]];
   return nir_swizzle(b, p->src[0].src.ssa, swz, nc);
}

/* every use reads d as a float (through moves, vecs and selects) */
static bool
float_uses(nir_def *d, unsigned depth)
{
   nir_foreach_use_including_if (use, d) {
      if (nir_src_is_if(use))
         return false;
      nir_instr *u = nir_src_use_instr(use);
      if (u->type == nir_instr_type_intrinsic) {
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(u);
         if (in->intrinsic == nir_intrinsic_store_output &&
             nir_alu_type_get_base_type(nir_intrinsic_src_type(in)) ==
                nir_type_float)
            continue;
         return false;
      }
      if (u->type != nir_instr_type_alu)
         return false;
      nir_alu_instr *a = nir_instr_as_alu(u);
      unsigned j = container_of(use, nir_alu_src, src) - a->src;
      if (nir_op_is_vec_or_mov(a->op) || (a->op == nir_op_bcsel && j > 0)) {
         if (depth >= 4 || !float_uses(&a->def, depth + 1))
            return false;
      } else if (nir_alu_type_get_base_type(
                    nir_op_infos[a->op].input_types[j]) != nir_type_float) {
         return false;
      }
   }
   return true;
}

/* every constant operand (bcsel's condition aside) is an F16 value exactly */
static bool
consts_f16_exact(nir_alu_instr *alu)
{
   for (unsigned j = 0; j < nir_op_infos[alu->op].num_inputs; j++) {
      if ((alu->op == nir_op_bcsel && j == 0) ||
          !nir_src_is_const(alu->src[j].src))
         continue;
      for (unsigned k = 0; k < nir_ssa_alu_instr_src_components(alu, j); k++) {
         float f =
            nir_src_comp_as_float(alu->src[j].src, alu->src[j].swizzle[k]);
         if (_mesa_half_to_float(_mesa_float_to_half(f)) != f)
            return false;
      }
   }
   return true;
}

/* an f32 value d is F16 from here on: its float users read f2f32(f2f16(d)) */
static void
seed16(nir_builder *b, nir_def *d)
{
   b->cursor = nir_after_instr(nir_def_instr(d));
   nir_def *w = nir_f2f32(b, nir_f2f16(b, d));
   nir_def_rewrite_uses_after(d, w);
}

static bool
is_fdot(nir_op op)
{
   return op == nir_op_fdot2 || op == nir_op_fdot3 || op == nir_op_fdot4;
}

/* every operand of alu F16 underneath (an f2f32 of a 16-bit value) or a
 * constant, and at least one of them F16 */
static bool
operands_f16(nir_alu_instr *alu)
{
   unsigned f16 = 0;

   for (unsigned j = 0; j < nir_op_infos[alu->op].num_inputs; j++) {
      nir_alu_instr *p = alu_of(alu->src[j].src);
      if (p && p->op == nir_op_f2f32 && nir_src_bit_size(p->src[0].src) == 16)
         f16++;
      else if (!nir_src_is_const(alu->src[j].src))
         return false;
   }
   return f16 > 0;
}

/* d is used only by square roots (normalize, length, distance) */
static bool
only_roots(nir_def *d)
{
   if (list_is_empty(&d->uses))
      return false;
   nir_foreach_use_including_if (src, d) {
      if (nir_src_is_if(src) ||
          nir_src_use_instr(src)->type != nir_instr_type_alu)
         return false;
      nir_op op = nir_instr_as_alu(nir_src_use_instr(src))->op;
      if (op != nir_op_frsq && op != nir_op_fsqrt)
         return false;
   }
   return true;
}

/* normalize(v) and length(v) of a mediump v: |v|^2 overflows F16 once |v|
 * passes 256 (65504), and a world-space vector (ioquake3's view and light
 * directions) is that long; the overflow made far surfaces white.  The dot
 * product a square root is taken of stays f32 (an F16 one is computed in
 * f32 and rounded), and so does its root, which goes back to F16 for its
 * users: 1 / |v| and |v| themselves fit. */
static bool
root_of_dot_instr(nir_builder *b, nir_alu_instr *alu)
{
   if (alu->op != nir_op_frsq && alu->op != nir_op_fsqrt)
      return false;
   nir_alu_instr *dot = alu_of(alu->src[0].src);
   if (!dot || !is_fdot(dot->op) || dot->def.bit_size != 32 ||
       !operands_f16(dot) || !only_roots(&dot->def))
      return false;
   /* (once: its users read it through f2f16 already) */
   if (list_is_singular(&alu->def.uses)) {
      nir_src *u = list_first_entry(&alu->def.uses, nir_src, use_link);
      if (!nir_src_is_if(u) &&
          nir_src_use_instr(u)->type == nir_instr_type_alu &&
          nir_instr_as_alu(nir_src_use_instr(u))->op == nir_op_f2f16)
         return false;
   }
   seed16(b, &alu->def);
   return true;
}

static bool
demote_instr(nir_builder *b, nir_alu_instr *alu, void *data)
{
   const struct set *coord_ops = data;
   nir_op op = alu->op;
   if (alu->def.bit_size != 32 || !demote_op(op) ||
       feeds_coord(&alu->def, 0, coord_ops))
      return false;
   if (is_fdot(op) && only_roots(&alu->def))
      return false;
   if (root_of_dot_instr(b, alu))
      return true;
   /* at least one operand F16 underneath, or constants that are F16 values
    * read as floats: constants alone don't say the value is a float
    * (bcsel(b, 3, 0) over ints, a 32-bit loop bound), nor that F16 holds
    * them (a highp atan's -pi/2) */
   unsigned n = nir_op_infos[op].num_inputs, f16 = 0;
   for (unsigned j = 0; j < n; j++) {
      if (op == nir_op_bcsel && j == 0)
         continue;
      nir_alu_instr *p = alu_of(alu->src[j].src);
      if (p && p->op == nir_op_f2f32 && nir_src_bit_size(p->src[0].src) == 16)
         f16++;
      else if (!nir_src_is_const(alu->src[j].src))
         return false;
   }
   if (!f16 && !(consts_f16_exact(alu) && float_uses(&alu->def, 0)))
      return false;
   b->cursor = nir_before_instr(&alu->instr);
   nir_def *x[NIR_MAX_VEC_COMPONENTS];
   for (unsigned j = 0; j < n; j++)
      x[j] = op == nir_op_bcsel && j == 0 ? nir_ssa_for_alu_src(b, alu, 0)
                                          : src16(b, alu, j);
   nir_def *h = nir_build_alu_src_arr(b, op, x);
   nir_def_replace(&alu->def, nir_f2f32(b, h));
   return true;
}


static bool
low_prec(unsigned p)
{
   return p == GLSL_PRECISION_MEDIUM || p == GLSL_PRECISION_LOW;
}

/* the precision a texel has: its sampler's */
static unsigned
tex_prec(nir_tex_instr *t)
{
   int i = nir_tex_instr_src_index(t, nir_tex_src_texture_deref);
   if (i < 0)
      return 0;
   nir_variable *v =
      nir_deref_instr_get_variable(nir_src_as_deref(t->src[i].src));
   return v ? v->data.precision : 0;
}

/* a load or texel that is a float (an int or bool uniform or input, 32 bits
 * as st hands them over, must not go through F16) */
static bool
float_value(nir_instr *instr)
{
   if (instr->type == nir_instr_type_tex)
      return nir_alu_type_get_base_type(nir_instr_as_tex(instr)->dest_type) ==
             nir_type_float;
   nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
   if (in->intrinsic == nir_intrinsic_load_deref) {
      const struct glsl_type *t =
         glsl_without_array_or_matrix(nir_src_as_deref(in->src[0])->type);
      return glsl_get_base_type(t) == GLSL_TYPE_FLOAT ||
             glsl_get_base_type(t) == GLSL_TYPE_FLOAT16;
   }
   return nir_intrinsic_has_dest_type(in) &&
          nir_alu_type_get_base_type(nir_intrinsic_dest_type(in)) ==
             nir_type_float;
}

struct mediump_ctx {
   bool all;
   struct set *coord; /* input variables a texture coordinate reads */
   const struct set *coord_ops; /* ALU a coordinate reads (wrap chain) */
};

/* a load or texel mediump makes F16: f2f16 at its definition */
static bool
mediump_seed_instr(nir_builder *b, nir_instr *instr, void *data)
{
   const struct mediump_ctx *m = data;
   bool progress = false;
   nir_def *d = NULL;
   if (instr->type == nir_instr_type_tex) {
      nir_tex_instr *t = nir_instr_as_tex(instr);
      if ((t->op == nir_texop_tex || t->op == nir_texop_txb ||
           t->op == nir_texop_txl) &&
          (m->all || low_prec(tex_prec(t))))
         d = &t->def;
   } else if (instr->type == nir_instr_type_intrinsic) {
      nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
      if (in->intrinsic == nir_intrinsic_load_deref) {
         nir_variable *v =
            nir_deref_instr_get_variable(nir_src_as_deref(in->src[0]));
         if (v && v->data.mode == nir_var_shader_in &&
             v->data.location >= VARYING_SLOT_VAR0 &&
             (m->all ? !_mesa_set_search(m->coord, v)
                     : low_prec(v->data.precision)))
            d = &in->def;
         else if (v && v->data.mode == nir_var_uniform &&
                  (m->all || low_prec(v->data.precision)))
            d = &in->def;
      } else if ((in->intrinsic == nir_intrinsic_load_interpolated_input ||
                  in->intrinsic == nir_intrinsic_load_input) &&
                 nir_intrinsic_io_semantics(in).location >= VARYING_SLOT_VAR0) {
         nir_io_semantics sem = nir_intrinsic_io_semantics(in);
         if (m->all && !feeds_coord(&in->def, 0, m->coord_ops) &&
             !sem.medium_precision) {
            sem.medium_precision = 1;
            nir_intrinsic_set_io_semantics(in, sem);
            progress = true;
         }
         if (sem.medium_precision)
            d = &in->def;
      } else if (in->intrinsic == nir_intrinsic_load_uniform && m->all) {
         d = &in->def;
      }
   }
   if (d && d->bit_size == 32 && !list_is_empty(&d->uses) &&
       float_value(instr) &&
       (instr->type != nir_instr_type_tex ||
        !feeds_coord(d, 0, m->coord_ops)) &&
       !feeds_int_conv(d, 0)) {
      seed16(b, d);
      progress = true;
   }
   return progress;
}

/* all: fs_mediump, every input, texel and uniform no coordinate needs (and
 * their variables become mediump); otherwise those the program declares
 * mediump or lowp. Ops whose operands are all F16 then run in F16: GLSL ES
 * gives an operation its operands' highest precision. */
static bool
lower_mediump(nir_shader *s, bool all)
{
   struct set *coord_ops = _mesa_pointer_set_create(NULL);
   /* the ALU of every coordinate the wrap pass wraps with ffract */
   nir_foreach_function_impl (impl, s) {
      nir_foreach_block (blk, impl) {
         nir_foreach_instr (instr, blk) {
            if (instr->type != nir_instr_type_tex)
               continue;
            nir_tex_instr *tex = nir_instr_as_tex(instr);
            int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);

            if (ci < 0)
               continue;
            struct set *seen = _mesa_pointer_set_create(NULL);

            if (alu_ancestor_fract(tex->src[ci].src.ssa, seen))
               collect_coord_alu(coord_ops, tex->src[ci].src.ssa);
            _mesa_set_destroy(seen, NULL);
         }
      }
   }
   struct mediump_ctx m = {.all = all,
                           .coord = _mesa_pointer_set_create(NULL),
                           .coord_ops = coord_ops};
   if (all) {
      /* inputs: a variable none of whose loads is a coordinate is mediump */
      nir_foreach_function_impl (impl, s) {
         nir_foreach_block (blk, impl) {
            nir_foreach_instr (instr, blk) {
               if (instr->type != nir_instr_type_intrinsic)
                  continue;
               nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
               if (in->intrinsic == nir_intrinsic_load_deref) {
                  nir_variable *v =
                     nir_deref_instr_get_variable(nir_src_as_deref(in->src[0]));
                  if (v && v->data.mode == nir_var_shader_in &&
                      feeds_coord(&in->def, 0, coord_ops))
                     _mesa_set_add(m.coord, v);
               }
            }
         }
      }
      nir_foreach_shader_in_variable (var, s)
         if (var->data.location >= VARYING_SLOT_VAR0 &&
             !_mesa_set_search(m.coord, var))
            var->data.precision = GLSL_PRECISION_MEDIUM;
      nir_foreach_variable_with_modes (var, s, nir_var_uniform)
         if (!glsl_type_is_sampler(glsl_without_array(var->type)))
            var->data.precision = GLSL_PRECISION_MEDIUM;
   }
   bool progress = false;
   NIR_PASS(progress, s, nir_shader_instructions_pass, mediump_seed_instr,
            nir_metadata_control_flow, &m);
   _mesa_set_destroy(m.coord, NULL);
   bool p = true;
   for (unsigned round = 0; p && round < 64; round++) {
      p = false;
      NIR_PASS(p, s, nir_shader_alu_pass, demote_instr,
               nir_metadata_control_flow, coord_ops);
      progress |= p;
   }
   NIR_PASS(progress, s, nir_opt_constant_folding);
   NIR_PASS(progress, s, nir_opt_dce);
   _mesa_set_destroy(coord_ops, NULL);
   return progress;
}

/* The same for a program Mesa's GLSL front end already lowered to 16 bits
 * (fp16 cap): rsq16 / sqrt16 of a 16-bit dot product becomes the root of an
 * f32 dot product of the same operands, rounded to F16 once.  (ioquake3's ES
 * renderer, r_PreferOpenglES 1: far walls and the sky white) */
static bool
root_of_dot16_instr(nir_builder *b, nir_alu_instr *alu, void *data)
{
   if ((alu->op != nir_op_frsq && alu->op != nir_op_fsqrt) ||
       alu->def.bit_size != 16)
      return false;
   nir_alu_instr *dot = alu_of(alu->src[0].src);
   if (!dot || !is_fdot(dot->op) || dot->def.bit_size != 16)
      return false;
   b->cursor = nir_before_instr(&alu->instr);
   nir_def *x = nir_f2f32(b, nir_ssa_for_alu_src(b, dot, 0));
   nir_def *y = nir_f2f32(b, nir_ssa_for_alu_src(b, dot, 1));
   nir_def *d = nir_build_alu2(b, dot->op, x, y);
   nir_def *r = nir_build_alu1(b, alu->op, d);
   nir_def_replace(&alu->def, nir_f2f16(b, r));
   return true;
}

/* A 16-bit min / max / saturate of values that are f32 underneath (an f2f16,
 * or a dot product, which has no F16 form and is computed in f32): done in
 * f32 and rounded once. Rounding commutes with them, so the result is the
 * same, one conversion fewer (max(dot(n, l), 0.0)). */
static nir_def *
f32_of(nir_builder *b, nir_alu_instr *alu, unsigned j)
{
   unsigned nc = alu->def.num_components;
   nir_alu_instr *p = alu_of(alu->src[j].src);
   if (nir_src_is_const(alu->src[j].src))
      return nir_f2f32(b, nir_ssa_for_alu_src(b, alu, j));
   if (!p || !list_is_singular(&p->def.uses))
      return NULL;
   if ((p->op == nir_op_f2f16 || p->op == nir_op_f2fmp) &&
       nir_src_bit_size(p->src[0].src) == 32) {
      unsigned swz[NIR_MAX_VEC_COMPONENTS];
      for (unsigned k = 0; k < nc; k++)
         swz[k] = p->src[0].swizzle[alu->src[j].swizzle[k]];
      return nir_swizzle(b, p->src[0].src.ssa, swz, nc);
   }
   if ((p->op == nir_op_fdot2 || p->op == nir_op_fdot3 ||
        p->op == nir_op_fdot4) &&
       nc == 1) {
      nir_def *a = nir_f2f32(b, nir_ssa_for_alu_src(b, p, 0));
      nir_def *c = nir_f2f32(b, nir_ssa_for_alu_src(b, p, 1));
      return nir_build_alu2(b, p->op, a, c);
   }
   return NULL;
}

static bool
minmax32_instr(nir_builder *b, nir_alu_instr *alu, void *data)
{
   if ((alu->op != nir_op_fmin && alu->op != nir_op_fmax &&
        alu->op != nir_op_fsat) ||
       alu->def.bit_size != 16)
      return false;
   unsigned n = nir_op_infos[alu->op].num_inputs;
   bool any = false;
   for (unsigned j = 0; j < n; j++) {
      nir_alu_instr *p = alu_of(alu->src[j].src);
      any |= p && !nir_src_is_const(alu->src[j].src);
   }
   if (!any)
      return false;
   b->cursor = nir_before_instr(&alu->instr);
   nir_def *x[2] = {NULL, NULL};
   for (unsigned j = 0; j < n; j++) {
      /* (checked before anything is built) */
      nir_alu_instr *p = alu_of(alu->src[j].src);
      if (!nir_src_is_const(alu->src[j].src) &&
          !(p && list_is_singular(&p->def.uses) &&
            (((p->op == nir_op_f2f16 || p->op == nir_op_f2fmp) &&
              nir_src_bit_size(p->src[0].src) == 32) ||
             ((p->op == nir_op_fdot2 || p->op == nir_op_fdot3 ||
               p->op == nir_op_fdot4) &&
              alu->def.num_components == 1))))
         return false;
   }
   for (unsigned j = 0; j < n; j++)
      x[j] = f32_of(b, alu, j);
   nir_def *r = n == 1 ? nir_build_alu1(b, alu->op, x[0])
                       : nir_build_alu2(b, alu->op, x[0], x[1]);
   nir_def_replace(&alu->def, nir_f2f16(b, r));
   return true;
}

/* ------------------------------------------------------------------------
 * float16 (mediump, from Mesa's precision lowering): comparisons of 16-bit
 * values become comparisons of their f2f32 (the backend reads the F16
 * halves directly as format-select operands), so booleans stay 32-bit */
static bool
widen_cmp16_instr(nir_builder *b, nir_alu_instr *alu, void *data)
{
   /* (float compares only: an integer one is widened as an integer, by
    * int16_to_32) */
   if (!nir_alu_instr_is_comparison(alu) ||
       nir_src_bit_size(alu->src[0].src) != 16 ||
       nir_alu_type_get_base_type(nir_op_infos[alu->op].input_types[0]) !=
          nir_type_float)
      return false;
   b->cursor = nir_before_instr(&alu->instr);
   for (unsigned i = 0; i < nir_op_infos[alu->op].num_inputs; i++) {
      nir_def *w = nir_f2f32(b, nir_ssa_for_alu_src(b, alu, i));
      nir_src_rewrite(&alu->src[i].src, w);
      for (unsigned c = 0; c < NIR_MAX_VEC_COMPONENTS; c++)
         alu->src[i].swizzle[c] = c < w->num_components ? c : 0;
   }
   return true;
}

/* 16-bit integer ALU (mediump ints) back to 32-bit: GLES2 ints become floats */
static unsigned
int16_to_32(const nir_instr *instr, void *data)
{
   if (instr->type == nir_instr_type_phi) {
      /* a 16-bit integer phi (a mediump loop counter): an integer op feeds
       * it */
      nir_phi_instr *phi = nir_instr_as_phi((nir_instr *)instr);
      if (phi->def.bit_size != 16)
         return 0;
      nir_foreach_phi_src (src, phi) {
         nir_alu_instr *p = nir_def_as_alu_or_null(src->src.ssa);
         if (p && p->op != nir_op_mov && !nir_op_is_vec(p->op) &&
             p->op != nir_op_bcsel) {
            nir_alu_type t =
               nir_alu_type_get_base_type(nir_op_infos[p->op].output_type);
            if (t == nir_type_int || t == nir_type_uint)
               return 32;
         }
      }
      return 0;
   }
   if (instr->type != nir_instr_type_alu)
      return 0;
   const nir_alu_instr *alu = nir_instr_as_alu(instr);
   const nir_op_info *info = &nir_op_infos[alu->op];
   /* moves, vectors and selects carry data of any type; a conversion from
    * or to 32 bits (f2i16 of an f32) changes the size itself */
   if (alu->op == nir_op_mov || nir_op_is_vec(alu->op) ||
       alu->op == nir_op_bcsel)
      return 0;
   for (unsigned i = 0; i < info->num_inputs; i++)
      if (!nir_alu_type_get_type_size(info->input_types[i]) &&
          nir_src_bit_size(alu->src[i].src) >= 32)
         return 0;
   bool int16 = alu->def.bit_size == 16 &&
                nir_alu_type_get_base_type(info->output_type) != nir_type_float;
   for (unsigned i = 0; i < info->num_inputs; i++)
      int16 |=
         nir_src_bit_size(alu->src[i].src) == 16 &&
         nir_alu_type_get_base_type(info->input_types[i]) != nir_type_float;
   return int16 ? 32 : 0;
}

static bool
vec_cmp_instr(const nir_instr *instr, const void *data)
{
   if (instr->type != nir_instr_type_alu)
      return false;
   switch (nir_instr_as_alu(instr)->op) {
   case nir_op_ball_fequal2:
   case nir_op_ball_fequal3:
   case nir_op_ball_fequal4:
   case nir_op_ball_iequal2:
   case nir_op_ball_iequal3:
   case nir_op_ball_iequal4:
   case nir_op_bany_fnequal2:
   case nir_op_bany_fnequal3:
   case nir_op_bany_fnequal4:
   case nir_op_bany_inequal2:
   case nir_op_bany_inequal3:
   case nir_op_bany_inequal4:
      return true;
   default:
      return false;
   }
}

static bool
vec_to_regs_32(const nir_instr *instr, unsigned wrmask, const void *data)
{
   return nir_instr_as_alu(instr)->def.bit_size == 32;
}

/* ------------------------------------------------------------------------
 * uniforms -> load_uniform with base = the constant number of the first
 * component. Each deref step adds vec4-aligned offsets (array elements,
 * struct members, matrix columns), unless the caller numbered that member
 * itself (sgx_compile_options.layout can pin a struct's members one by
 * one). */

static unsigned
slots4(const struct glsl_type *t)
{
   return 4 * glsl_count_vec4_slots(t, false, false);
}

struct unif_ctx {
   struct sgx_ctx *c;
   bool failed;
};

static bool
lower_uniform_instr(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct unif_ctx *u = data;
   if (in->intrinsic != nir_intrinsic_load_deref)
      return false;
   nir_deref_instr *d = nir_src_as_deref(in->src[0]);
   if (!nir_deref_mode_is(d, nir_var_uniform))
      return false;
   nir_deref_path path;
   nir_deref_path_init(&path, d, NULL);
   nir_variable *var = path.path[0]->var;
   if (glsl_type_is_sampler(glsl_without_array(var->type))) {
      nir_deref_path_finish(&path);
      return false;
   }
   char name[256];
   snprintf(name, sizeof name, "%s", var->name);
   unsigned k = var->data.driver_location;
   nir_def *dyn = NULL; /* a dynamic offset in components (one level) */
   unsigned dyn_range = 0, dyn_stride = 0;
   b->cursor = nir_before_instr(&in->instr);
   unsigned prec = var->data.precision;
   const struct glsl_type *t = var->type;
   for (unsigned i = 1; path.path[i]; i++) {
      nir_deref_instr *p = path.path[i];
      if (p->deref_type == nir_deref_type_struct) {
         prec = glsl_get_struct_field_data(t, p->strct.index)->precision;
         for (unsigned f = 0; f < p->strct.index; f++)
            k += slots4(glsl_get_struct_field(t, f));
         size_t l = strlen(name);
         snprintf(name + l, sizeof name - l, ".%s",
                  glsl_get_struct_elem_name(t, p->strct.index));
         int pinned = place(u->c->opts, SGX_LAYOUT_UNIFORM, name);
         if (pinned >= 0)
            k = pinned;
         t = glsl_get_struct_field(t, p->strct.index);
      } else if (p->deref_type == nir_deref_type_array &&
                 nir_src_is_const(p->arr.index)) {
         const struct glsl_type *e = glsl_type_is_matrix(t)
                                        ? glsl_get_column_type(t)
                                        : glsl_get_array_element(t);
         k += nir_src_as_uint(p->arr.index) * slots4(e);
         size_t l = strlen(name);
         snprintf(name + l, sizeof name - l, "[%u]",
                  (unsigned)nir_src_as_uint(p->arr.index));
         int pinned = place(u->c->opts, SGX_LAYOUT_UNIFORM, name);
         if (pinned >= 0)
            k = pinned;
         t = e;
      } else if (p->deref_type == nir_deref_type_array && !dyn) {
         /* a[i]: the offset is computed at run time; the whole array is
          * laid out (f32, contiguous) and read through an index register */
         const struct glsl_type *e = glsl_type_is_matrix(t)
                                        ? glsl_get_column_type(t)
                                        : glsl_get_array_element(t);
         unsigned len = glsl_type_is_matrix(t) ? glsl_get_matrix_columns(t)
                                               : glsl_get_length(t);
         nir_def *i = nir_u2u32(b, p->arr.index.ssa);
         dyn = nir_imul_imm(b, i, slots4(e));
         dyn_range = len * slots4(e);
         dyn_stride = slots4(e);
         t = e;
      } else {
         u->failed = true;
         nir_deref_path_finish(&path);
         return false;
      }
   }
   nir_deref_path_finish(&path);
   /* an integer or boolean the program reads as a float: its words marked
    * for the driver to convert (int_uniform_words) */
   enum glsl_base_type bt = glsl_get_base_type(glsl_without_array(t));
   if (!u->c->opts->native_integers && u->c->opts->int_uniform_words &&
       (bt == GLSL_TYPE_INT || bt == GLSL_TYPE_UINT || bt == GLSL_TYPE_BOOL)) {
      /* this leaf's words alone, in every element a[i] may read */
      unsigned elems = dyn ? dyn_range / dyn_stride : 1;
      for (unsigned e = 0; e < elems; e++)
         for (unsigned j = 0; j < in->def.num_components; j++) {
            unsigned w = k + e * dyn_stride + j;
            if (w < ARRAY_SIZE(u->c->const_int))
               u->c->const_int[w] = bt == GLSL_TYPE_BOOL ? 2 : 1;
         }
   }
   if (dyn) {
      unsigned n = in->def.num_components;
      for (unsigned j = 0; j < dyn_range && k + j < ARRAY_SIZE(u->c->const_fmt);
           j++)
         u->c->const_fmt[k + j] = 1;
      nir_def *v =
         nir_load_uniform(b, n, 32, dyn, .base = k, .range = dyn_range,
                          .dest_type = nir_type_float32);
      if (in->def.bit_size == 16)
         v = nir_f2f16(b, v);
      nir_def_replace(&in->def, v);
      return true;
   }
   /* the constants' format in SA: F16 pairs for
    * mediump (16-bit loads), C10 for lowp vectors used as F16, else f32 */
   unsigned n = in->def.num_components, fmt = in->def.bit_size == 16 ? 2 : 1;
   if (u->c->opts->verbose)
      fprintf(stderr, "uniform %s: constant %u, %u x %u bits, precision %u\n",
              name, k, n, in->def.bit_size, prec);
   if (fmt == 1 && u->c->p16 && prec == GLSL_PRECISION_LOW && !(k & 3) &&
       !u->c->opts->driver_consts) {
      /* every use an f2f16, and what those are read for at most xyz */
      bool all16 = true;
      unsigned read = 0;
      nir_foreach_use_including_if (use, &in->def) {
         nir_instr *ui = nir_src_is_if(use) ? NULL : nir_src_use_instr(use);
         if (!ui || ui->type != nir_instr_type_alu ||
             (nir_instr_as_alu(ui)->op != nir_op_f2f16 &&
              nir_instr_as_alu(ui)->op != nir_op_f2fmp)) {
            all16 = false;
            break;
         }
         nir_alu_instr *cv = nir_instr_as_alu(ui);
         unsigned r16 = nir_def_components_read(&cv->def);
         for (unsigned j = 0; j < cv->def.num_components; j++)
            if (r16 >> j & 1)
               read |= 1u << cv->src[0].swizzle[j];
      }
      if (all16 && !(read & ~7u))
         fmt = 3;
   }
   if (fmt == 2 && u->c->p16 && prec == GLSL_PRECISION_LOW && !(k & 3) &&
       n >= 3 && !(nir_def_components_read(&in->def) & ~7u)) {
      /* a lowp vector loaded 16-bit (a frontend that lowers precision) and
       * read for xyz: C10 as loaded, then to F16 where read; or with
       * driver_consts the F16 of its C10 value from the upload */
      fmt = u->c->opts->driver_consts ? 5 : 3;
   }
   for (unsigned j = 0; j < n && k + j < ARRAY_SIZE(u->c->const_fmt); j++)
      u->c->const_fmt[k + j] = fmt == 3 && j == 3   ? 1
                               : fmt == 5 && j == 3 ? 2
                                                    : fmt;
   for (unsigned j = 0; j < n && k + j < ARRAY_SIZE(u->c->const_prec); j++)
      u->c->const_prec[k + j] = prec;
   if (fmt == 2 && prec == GLSL_PRECISION_LOW && n == 4 && !(k & 3) &&
       k + 3 < ARRAY_SIZE(u->c->const_lowp))
      u->c->const_lowp[k] = 1;
   /* (a bool is a 32-bit value, true when nonzero) */
   unsigned bits = in->def.bit_size == 1 ? 32 : in->def.bit_size;
   nir_def *v = nir_load_uniform(
      b, n, bits, nir_imm_int(b, 0), .base = k, .range = n,
      .dest_type = bits == 16 ? nir_type_float16 : nir_type_float32);
   if (in->def.bit_size == 1)
      v = nir_ine_imm(b, v, 0);
   nir_def_replace(&in->def, v);
   return true;
}

/* an integer or boolean leaf's words of a uniform laid out a vec4 slot a
 * vector (type_size_vec4), from word k */
void
sgx_mark_int_words(const struct glsl_type *t, unsigned k, uint8_t *marks, unsigned n_marks)
{
   if (glsl_type_is_struct_or_ifc(t)) {
      for (unsigned f = 0; f < glsl_get_length(t); f++) {
         const struct glsl_type *ft = glsl_get_struct_field(t, f);
         sgx_mark_int_words(ft, k, marks, n_marks);
         k += 4 * glsl_count_vec4_slots(ft, false, false);
      }
   } else if (glsl_type_is_array(t)) {
      const struct glsl_type *e = glsl_get_array_element(t);
      unsigned n = 4 * glsl_count_vec4_slots(e, false, false);
      for (unsigned i = 0; i < glsl_get_length(t); i++)
         sgx_mark_int_words(e, k + i * n, marks, n_marks);
   } else {
      enum glsl_base_type bt = glsl_get_base_type(t);
      if (bt != GLSL_TYPE_INT && bt != GLSL_TYPE_UINT && bt != GLSL_TYPE_BOOL)
         return;
      for (unsigned j = 0; j < glsl_get_vector_elements(t); j++)
         if (k + j < n_marks)
            marks[k + j] = bt == GLSL_TYPE_BOOL ? SGX_INT_WORD_BOOL : SGX_INT_WORD_INT;
   }
}

/* the same for a load_uniform the driver hands over already lowered (st's,
 * typed from the variable).  An indirect one's range may mix types (s[i] of
 * a struct): its words are marked from the variable's own type */
static bool
mark_int_uniform_instr(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct sgx_ctx *c = data;
   if (in->intrinsic != nir_intrinsic_load_uniform)
      return false;
   nir_alu_type t = nir_alu_type_get_base_type(nir_intrinsic_dest_type(in));
   if (t != nir_type_int && t != nir_type_uint && t != nir_type_bool)
      return false;
   unsigned k = nir_intrinsic_base(in);
   if (!nir_src_is_const(in->src[0])) {
      nir_foreach_variable_with_modes (var, b->shader, nir_var_uniform) {
         unsigned base = var->data.driver_location;
         if (k >= base &&
             k < base + 4 * glsl_count_vec4_slots(var->type, false, false))
            sgx_mark_int_words(var->type, base, c->const_int, ARRAY_SIZE(c->const_int));
      }
      return false;
   }
   k += nir_src_as_uint(in->src[0]);
   for (unsigned j = 0; j < in->def.num_components; j++)
      if (k + j < ARRAY_SIZE(c->const_int))
         c->const_int[k + j] = t == nir_type_bool ? 2 : 1;
   return false;
}

static bool
lower_uniforms(nir_shader *s, struct sgx_ctx *c)
{
   struct unif_ctx u = {c, false};
   bool p = nir_shader_intrinsics_pass(s, lower_uniform_instr,
                                       nir_metadata_control_flow, &u);
   if (u.failed)
      sgx_fail(c, "indirectly indexed uniform (not supported yet)");
   return p;
}

/* the precision of the uniform component at comp, from the variables (for a
 * driver that hands over load_uniform already lowered; assign_uniforms has
 * numbered them in components, the numbering such a driver's loads use) */
static unsigned
type_prec_at(const struct glsl_type *t, unsigned prec, unsigned comp)
{
   if (glsl_type_is_struct(t)) {
      for (unsigned f = 0; f < glsl_get_length(t); f++) {
         const struct glsl_type *ft = glsl_get_struct_field(t, f);
         unsigned n = 4 * glsl_count_vec4_slots(ft, false, false);
         if (comp < n) {
            unsigned fp = glsl_get_struct_field_data(t, f)->precision;
            return type_prec_at(ft, fp ? fp : prec, comp);
         }
         comp -= n;
      }
      return 0;
   }
   if (glsl_type_is_array(t)) {
      const struct glsl_type *e = glsl_get_array_element(t);
      unsigned n = 4 * glsl_count_vec4_slots(e, false, false);
      return n ? type_prec_at(e, prec, comp % n) : 0;
   }
   return prec;
}

static unsigned
uniform_prec(struct sgx_ctx *c, unsigned k)
{
   if (c->opts->fs_mediump && c->nir->info.stage == MESA_SHADER_FRAGMENT)
      return GLSL_PRECISION_MEDIUM;
   if (k < ARRAY_SIZE(c->const_prec) && c->const_prec[k])
      return c->const_prec[k];
   nir_foreach_variable_with_modes (var, c->nir, nir_var_uniform) {
      if (glsl_type_is_sampler(glsl_without_array(var->type)))
         continue;
      unsigned base = var->data.driver_location,
               n = 4 * glsl_count_vec4_slots(var->type, false, false);
      if (k >= base && k < base + n)
         return type_prec_at(var->type, var->data.precision, k - base);
   }
   return 0;
}

/* f32 uniforms that F16 math reads (every use an f2f16), in the format the
 * driver loads such a constant in: mediump as F16 constants (list C kind 2,
 * rounded at upload), a lowp vector's xyz as C10 (kind 3), highp left f32
 * (converted where read with pck.f16.f32, which truncates). A frontend
 * that lowers precision loads mediump uniforms 16-bit already; the gallium
 * driver's arrive as f32 load_uniform. */
static bool
uniform_format_instr(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct sgx_ctx *c = data;
   bool no_const = sgx_debug(c, SGX_DBG_NO_F16_CONST);
   if (in->intrinsic == nir_intrinsic_load_uniform && in->def.bit_size == 16 &&
       no_const) {
      /* (nof16const: an f32 load converted in the shader) */
      b->cursor = nir_before_instr(&in->instr);
      nir_def *v = nir_load_uniform(
         b, in->def.num_components, 32, in->src[0].ssa,
         .base = nir_intrinsic_base(in), .range = nir_intrinsic_range(in),
         .dest_type = nir_type_float32);
      unsigned k = nir_intrinsic_base(in);
      unsigned range = nir_src_is_const(in->src[0]) ? in->def.num_components
                                                    : nir_intrinsic_range(in);
      for (unsigned j = 0; j < range && k + j < ARRAY_SIZE(c->const_fmt); j++)
         c->const_fmt[k + j] = 1;
      nir_def_replace(&in->def, nir_f2f16(b, v));
      return true;
   }
   if (in->intrinsic == nir_intrinsic_load_uniform && in->def.bit_size == 16) {
      /* a 16-bit load the frontend made (a driver with 16-bit loads):
       * F16 constants */
      unsigned k = nir_intrinsic_base(in);
      unsigned range = nir_src_is_const(in->src[0]) ? in->def.num_components
                                                    : nir_intrinsic_range(in);
      for (unsigned j = 0; j < range && k + j < ARRAY_SIZE(c->const_fmt); j++)
         if (!c->const_fmt[k + j])
            c->const_fmt[k + j] = 2;
      return false;
   }
   if (no_const || in->intrinsic != nir_intrinsic_load_uniform ||
       in->def.bit_size != 32 || !nir_src_is_const(in->src[0]) ||
       nir_src_as_uint(in->src[0]) != 0 ||
       nir_alu_type_get_base_type(nir_intrinsic_dest_type(in)) !=
          nir_type_float)
      return false;
   unsigned k = nir_intrinsic_base(in), n = in->def.num_components;
   if (k + n > ARRAY_SIZE(c->const_fmt))
      return false;
   bool ok = true;
   unsigned read = 0;
   for (unsigned j = 0; j < n; j++)
      ok &= c->const_fmt[k + j] <= 1;
   nir_foreach_use_including_if (use, &in->def) {
      nir_instr *u = nir_src_is_if(use) ? NULL : nir_src_use_instr(use);
      if (!u || u->type != nir_instr_type_alu ||
          (nir_instr_as_alu(u)->op != nir_op_f2f16 &&
           nir_instr_as_alu(u)->op != nir_op_f2fmp)) {
         ok = false;
         break;
      }
      nir_alu_instr *cv = nir_instr_as_alu(u);
      unsigned r16 = nir_def_components_read(&cv->def);
      for (unsigned j = 0; j < cv->def.num_components; j++)
         if (r16 >> j & 1)
            read |= 1u << cv->src[0].swizzle[j];
   }
   if (!ok)
      return false;
   unsigned prec = uniform_prec(c, k);
   bool c10 = prec == GLSL_PRECISION_LOW && !(k & 3) && !(read & ~7u);
   if (c10 && !c->opts->driver_consts) {
      for (unsigned j = 0; j < n; j++)
         c->const_fmt[k + j] = j == 3 ? 1 : 3;
      return false;
   }
   if (prec != GLSL_PRECISION_MEDIUM && prec != GLSL_PRECISION_LOW)
      return false;
   /* F16 constants; a C10 vector's xyz as the F16 of its C10 value (the
    * driver converts at upload) */
   b->cursor = nir_after_instr(&in->instr);
   nir_def *h = nir_load_uniform(b, n, 16, in->src[0].ssa, .base = k,
                                 .range = n, .dest_type = nir_type_float16);
   nir_foreach_use_safe (use, &in->def) {
      nir_alu_instr *cv = nir_instr_as_alu(nir_src_use_instr(use));
      b->cursor = nir_before_instr(&cv->instr);
      unsigned swz[NIR_MAX_VEC_COMPONENTS];
      for (unsigned j = 0; j < cv->def.num_components; j++)
         swz[j] = cv->src[0].swizzle[j];
      nir_def_rewrite_uses(&cv->def,
                           nir_swizzle(b, h, swz, cv->def.num_components));
   }
   for (unsigned j = 0; j < n; j++)
      c->const_fmt[k + j] = c10 && j < 3 ? 5 : 2;
   /* a whole lowp vec4: a C10 expression may read it (find_c10) */
   if (prec == GLSL_PRECISION_LOW && n == 4 && !(k & 3))
      c->const_lowp[k] = 1;
   return true;
}

static bool
uniform_formats(nir_shader *s, struct sgx_ctx *c)
{
   return nir_shader_intrinsics_pass(s, uniform_format_instr,
                                     nir_metadata_control_flow, c);
}

/* ------------------------------------------------------------------------ */

static unsigned
type_size_vec4(const struct glsl_type *type, bool bindless)
{
   return glsl_count_vec4_slots(type, false, bindless);
}

/* uniforms: offsets in components, every vec4 slot 4 components */
static unsigned
type_size_comps(const struct glsl_type *type, bool bindless)
{
   return 4 * glsl_count_vec4_slots(type, false, bindless);
}

/* the caller's layout (sgx_compile_options.layout), if it has one */
static int
place(const struct sgx_compile_options *o, enum sgx_layout_kind k,
      const char *name)
{
   return o->layout && o->layout->place
             ? o->layout->place(o->layout->data, k, name)
             : -1;
}

static unsigned
first_free(const struct sgx_compile_options *o, enum sgx_layout_kind k)
{
   return o->layout && o->layout->first_free
             ? o->layout->first_free(o->layout->data, k)
             : 0;
}

/* A loop that can leave early (a break besides its trip count, or one the
 * frontend merged into it, so the trip count isn't exact) stays a loop:
 * unrolled, its exits become a select tree that holds every
 * iteration's value to the end (eight vec4 sums with a break: 31 temporaries,
 * 4 as a loop). Loops that index arrays are still unrolled. */
static bool
keep_early_exit_loops_cf(struct exec_list *list)
{
   bool progress = false;
   foreach_list_typed (nir_cf_node, node, node, list) {
      switch (node->type) {
      case nir_cf_node_if: {
         nir_if *nif = nir_cf_node_as_if(node);
         progress |= keep_early_exit_loops_cf(&nif->then_list);
         progress |= keep_early_exit_loops_cf(&nif->else_list);
         break;
      }
      case nir_cf_node_loop: {
         nir_loop *loop = nir_cf_node_as_loop(node);
         progress |= keep_early_exit_loops_cf(&loop->body);
         if (loop->control == nir_loop_control_none && loop->info &&
             !loop->info->force_unroll &&
             (list_length(&loop->info->loop_terminator_list) > 1 ||
              !loop->info->exact_trip_count_known)) {
            loop->control = nir_loop_control_dont_unroll;
            progress = true;
         }
         break;
      }
      default:
         break;
      }
   }
   return progress;
}

/* A value computed from uniforms, constants and inputs alone is cheap to
 * compute again; each select over an indexed array wants its own index test
 * (a comparison of the uniform), and the tests held to the last read take a
 * register pair each (a whole program of them past the window). A vector
 * comparison held to a late use is the same: recomputed at the use, its
 * input is still there and the vector's registers are free between. */
#define REMAT_DEPTH_MAX 4
#define REMAT_USES_MIN 2

/* sd's only uses are by a and (if not NULL) b, at most once in each */
static bool
remat_single_use(nir_def *sd, nir_instr *a, nir_instr *b)
{
   unsigned na = 0, nb = 0;

   nir_foreach_use_including_if (u, sd) {
      if (nir_src_is_if(u))
         return false;
      nir_instr *user = nir_src_use_instr(u);
      if (user == a)
         na++;
      else if (b && user == b)
         nb++;
      else
         return false;
   }
   return na <= 1 && nb <= 1;
}

/* a source that may stay where it is when the value using it is copied:
 * an SSA ALU result (fixed once computed) or a load that names no register
 * variable (a register load may have been stored to before the copy) */
static bool
remat_source_ok(nir_def *sd)
{
   nir_instr *si = nir_def_instr(sd);

   if (si->type == nir_instr_type_alu || si->type == nir_instr_type_load_const)
      return true;
   if (si->type != nir_instr_type_intrinsic)
      return false;
   nir_intrinsic_instr *in = nir_instr_as_intrinsic(si);

   switch (in->intrinsic) {
   case nir_intrinsic_load_uniform:
      return nir_src_is_const(in->src[0]);
   case nir_intrinsic_load_input:
   case nir_intrinsic_load_interpolated_input:
   case nir_intrinsic_load_barycentric_pixel:
   case nir_intrinsic_load_barycentric_centroid:
      return true;
   default:
      return false;
   }
}

static bool
remat_cheap(nir_def *d, unsigned depth)
{
   nir_instr *i = nir_def_instr(d);

   if (depth > REMAT_DEPTH_MAX)
      return false;
   if (i->type == nir_instr_type_load_const)
      return true;
   if (i->type == nir_instr_type_intrinsic) {
      nir_intrinsic_instr *in = nir_instr_as_intrinsic(i);

      switch (in->intrinsic) {
      case nir_intrinsic_load_uniform:
         return nir_src_is_const(in->src[0]);
      case nir_intrinsic_load_input:
      case nir_intrinsic_load_interpolated_input:
         return true;
      default:
         return false;
      }
   }
   if (i->type != nir_instr_type_alu)
      return false;
   nir_alu_instr *a = nir_instr_as_alu(i);
   for (unsigned k = 0; k < nir_op_infos[a->op].num_inputs; k++) {
      nir_def *sd = a->src[k].src.ssa;
      /* a source used elsewhere is live anyway: the copy may read it, as
       * long as it is an SSA result or a load with no register behind it */
      if (remat_single_use(sd, i, NULL)) {
         if (!remat_cheap(sd, depth + 1))
            return false;
      } else if (!remat_source_ok(sd)) {
         return false;
      }
   }
   return true;
}

static bool
remat_vec_cheap(nir_def *d, unsigned depth)
{
   nir_instr *i = nir_def_instr(d);

   if (depth > REMAT_DEPTH_MAX)
      return false;
   if (i->type == nir_instr_type_load_const)
      return true;
   if (i->type == nir_instr_type_intrinsic) {
      nir_intrinsic_instr *in = nir_instr_as_intrinsic(i);

      switch (in->intrinsic) {
      case nir_intrinsic_load_uniform:
         return nir_src_is_const(in->src[0]);
      case nir_intrinsic_load_input:
      case nir_intrinsic_load_interpolated_input:
      case nir_intrinsic_load_barycentric_pixel:
      case nir_intrinsic_load_barycentric_centroid:
         return true;
      default:
         return false;
      }
   }
   if (i->type != nir_instr_type_alu)
      return false;
   nir_alu_instr *a = nir_instr_as_alu(i);

   switch (a->op) {
   case nir_op_mov:
   case nir_op_vec2:
   case nir_op_vec3:
   case nir_op_vec4:
   case nir_op_fabs:
   case nir_op_fneg:
   case nir_op_fmin:
   case nir_op_fmax:
   case nir_op_feq:
   case nir_op_fneu:
   case nir_op_flt:
   case nir_op_fge:
   case nir_op_slt:
   case nir_op_sge:
   case nir_op_seq:
   case nir_op_sne:
      break;
   default:
      return false;
   }
   for (unsigned k = 0; k < nir_op_infos[a->op].num_inputs; k++) {
      nir_def *sd = a->src[k].src.ssa;
      nir_instr *si = nir_def_instr(sd);

      if (!remat_single_use(sd, i, NULL)) {
         /* a source read elsewhere stays; it must be a load or constant,
          * or the value would be held live by the copy instead */
         if (!remat_source_ok(sd) || si->type == nir_instr_type_alu)
            return false;
         continue;
      }
      if (!remat_vec_cheap(sd, depth + 1))
         return false;
   }
   return true;
}

static nir_def *
remat_clone(nir_builder *b, nir_def *d)
{
   nir_instr *orig = nir_def_instr(d);
   nir_instr *c = nir_instr_clone(b->shader, orig);
   /* in first, so that its sources have their uses to rewrite; the copies of
    * what it reads go before it */
   nir_builder_instr_insert(b, c);
   if (c->type == nir_instr_type_alu) {
      nir_alu_instr *a = nir_instr_as_alu(c);
      for (unsigned k = 0; k < nir_op_infos[a->op].num_inputs; k++) {
         nir_def *sd = a->src[k].src.ssa;
         nir_instr *si = nir_def_instr(sd);
         bool cheap = sd->num_components > 1 ? remat_vec_cheap(sd, 0)
                                             : remat_cheap(sd, 0);
         /* only a cheap value this instruction alone uses is copied: one
          * that is also read elsewhere stays where it is */
         if (si->type != nir_instr_type_alu || !cheap ||
             !remat_single_use(sd, orig, c))
            continue;
         nir_builder sb = nir_builder_at(nir_before_instr(c));
         nir_def *src = remat_clone(&sb, sd);
         nir_src_rewrite(&a->src[k].src, src);
      }
   }
   return nir_instr_def(c);
}

static bool
remat_vec_op(nir_op op)
{
   switch (op) {
   case nir_op_feq:
   case nir_op_fneu:
   case nir_op_flt:
   case nir_op_fge:
   case nir_op_slt:
   case nir_op_sge:
   case nir_op_seq:
   case nir_op_sne:
      return true;
   default:
      return false;
   }
}

struct remat_uses {
   bool every_use; /* SGX_DBG_REMAT_EVERY_USE */
   bool keep;      /* make no copies, only find out whether there would be any */
   bool found;
};

static bool
remat_uses_pass(nir_builder *b, nir_alu_instr *a, void *data)
{
   struct remat_uses *o = data;
   nir_def *d = &a->def;
   unsigned n = 0;
   nir_instr *first_user = NULL;
   bool other_user = false;
   bool progress = false;

   /* a vector scaled by a constant: the vector is live anyway (a scaled copy
    * of each of an array's elements lasted to the last read) */
   bool scaled = d->num_components > 1 && a->op == nir_op_fmul &&
                 nir_src_is_const(a->src[1].src) &&
                 a->src[0].src.ssa->num_components == d->num_components;
   /* a vector is only copied for a comparison: a comparison of an input held
    * to a late select takes its registers for the whole expression */
   if (d->num_components > 1 && !scaled && !remat_vec_op(a->op))
      return false;
   if (!scaled &&
       (nir_op_infos[a->op].num_inputs == 0 ||
        !(d->num_components > 1 ? remat_vec_cheap(d, 0) : remat_cheap(d, 0))))
      return false;
   nir_foreach_use_including_if (u, d) {
      /* a phi source must stay in its predecessor: a copy placed before the
       * phi (in its block) would break the phi group, and an if condition
       * has no instruction to place a copy before */
      if (nir_src_is_if(u) || nir_src_use_instr(u)->type == nir_instr_type_phi)
         return false;
      if (!first_user)
         first_user = nir_src_use_instr(u);
      else if (nir_src_use_instr(u) != first_user)
         other_user = true;
      n++;
   }
   if (n < REMAT_USES_MIN)
      return false;
   /* uses all by one instruction (a square, t * t): the value is live to that
    * instruction anyway, and a copy per operand doubles at each step of a
    * chain of them (t = t * t + c four times was 15 fma, not 4) */
   if (!other_user && !o->every_use)
      return false;
   o->found = true;
   if (o->keep)
      return false;
   /* each ALU use gets a copy right before it (the original goes dead) */
   nir_foreach_use_safe (u, d) {
      nir_instr *user = nir_src_use_instr(u);

      b->cursor = nir_before_instr(user);
      nir_def *c = remat_clone(b, d);
      nir_src_rewrite(u, c);
      progress = true;
   }
   return progress;
}


static bool
keep_early_exit_loops(nir_shader *s)
{
   bool progress = false;
   nir_foreach_function_impl (impl, s) {
      nir_metadata_require(impl, nir_metadata_loop_analysis,
                           s->options->force_indirect_unrolling,
                           (int)s->options->force_indirect_unrolling_sampler);
      progress |= keep_early_exit_loops_cf(&impl->body);
      nir_progress(true, impl, nir_metadata_all);
   }
   return progress;
}

/* A branch is decided once per 2x2 quad, by one pixel of it (ISA.md, "A
 * divergent branch"), so a loop whose pixels leave it at different trips
 * runs that pixel's count for all four. A loop with a known bound that a
 * pixel can leave early runs to its bound for the whole quad instead: a
 * break on a divergent condition clears the pixel's "running" flag, the
 * loop's values stop changing for a pixel once it is clear, and a value
 * the loop hands out is the one it had when the pixel left. Breaks on
 * uniform conditions stay breaks. */

/* the side of nif that is one block ending in a break, the other side
 * empty, or NULL */
static nir_jump_instr *
quad_site(nir_if *nif, bool *in_then)
{
   for (int side = 0; side < 2; side++) {
      struct exec_list *l = side ? &nif->else_list : &nif->then_list;
      struct exec_list *o = side ? &nif->then_list : &nif->else_list;
      if (!exec_list_is_singular(l) || !exec_list_is_singular(o))
         continue;
      nir_block *b = nir_cf_node_as_block(
         exec_node_data(nir_cf_node, exec_list_get_head(l), node));
      nir_block *ob = nir_cf_node_as_block(
         exec_node_data(nir_cf_node, exec_list_get_head(o), node));
      if (!nir_block_ends_in_break(b) || !exec_list_is_empty(&ob->instr_list))
         continue;
      nir_foreach_instr (i, b) {
         if (i->type != nir_instr_type_alu &&
             i->type != nir_instr_type_load_const &&
             i->type != nir_instr_type_undef &&
             i->type != nir_instr_type_jump)
            return NULL;
      }
      *in_then = !side;
      return nir_instr_as_jump(nir_block_last_instr(b));
   }
   return NULL;
}

static bool
quad_kill(nir_instr *i)
{
   if (i->type != nir_instr_type_intrinsic)
      return false;
   nir_intrinsic_op op = nir_instr_as_intrinsic(i)->intrinsic;
   return op == nir_intrinsic_terminate_if || op == nir_intrinsic_demote_if;
}

static bool
quad_side_effect(nir_instr *i)
{
   return i->type == nir_instr_type_intrinsic &&
          !nir_intrinsic_has_semantic(nir_instr_as_intrinsic(i),
                                      NIR_INTRINSIC_CAN_ELIMINATE);
}

static nir_loop *
quad_innermost(nir_block *blk)
{
   for (nir_cf_node *p = blk->cf_node.parent; p; p = p->parent) {
      if (p->type == nir_cf_node_loop)
         return nir_cf_node_as_loop(p);
   }
   return NULL;
}

/* how the loop runs to its bound: header passes, and whether it needs a
 * trip counter of its own (its limit is divergent); or, with no bound, any:
 * until none of the group's instances runs */
struct quad_plan {
   unsigned trips;
   bool counted, any;
   unsigned every; /* any: the group votes every this many trips (2^n) */
};

/* a counter from a constant up by a constant step: its start and step */
static bool
quad_counter(nir_loop *loop, nir_def *d, int64_t *k0, int64_t *step)
{
   nir_block *header = nir_loop_first_block(loop);
   nir_block *cont = nir_loop_last_block(loop);
   if (d->num_components != 1 || d->bit_size != 32 ||
       nir_def_instr(d)->type != nir_instr_type_phi ||
       nir_def_block(d) != header)
      return false;
   nir_phi_instr *phi = nir_def_as_phi(d);
   nir_phi_src *in = NULL, *back = NULL;
   nir_foreach_phi_src (ps, phi) {
      if (ps->pred == cont)
         back = ps;
      else
         in = ps;
   }
   if (!in || !back || !nir_src_is_const(in->src))
      return false;
   nir_def *u = back->src.ssa;
   if (nir_def_instr(u)->type != nir_instr_type_alu)
      return false;
   nir_alu_instr *add = nir_def_as_alu(u);
   if (add->op != nir_op_iadd)
      return false;
   for (unsigned i = 0; i < 2; i++) {
      if (add->src[i].src.ssa == d && add->src[i].swizzle[0] == 0 &&
          nir_src_is_const(add->src[!i].src)) {
         *k0 = nir_src_as_int(in->src);
         *step = nir_src_comp_as_int(add->src[!i].src, add->src[!i].swizzle[0]);
         return *k0 >= 0 && *step > 0;
      }
   }
   return false;
}

/* NIR's analysis bounds `i < n` by n's range, but not a break on
 * `i >= n` (`for (i < n)` once it is lowered): a counter against a limit
 * whose range is known */
static bool
quad_range_bound(nir_shader *s, nir_loop *loop, struct quad_plan *plan)
{
   bool found = false;
   struct hash_table *ht = _mesa_pointer_hash_table_create(NULL);
   list_for_each_entry (nir_loop_terminator, t,
                        &loop->info->loop_terminator_list,
                        loop_terminator_link) {
      nir_def *c = t->nif->condition.ssa;
      if (nir_def_instr(c)->type != nir_instr_type_alu)
         continue;
      nir_alu_instr *cmp = nir_def_as_alu(c);
      /* it breaks once x >= n */
      if (!((cmp->op == nir_op_ige && !t->continue_from_then) ||
            (cmp->op == nir_op_ilt && t->continue_from_then)))
         continue;
      nir_scalar x = nir_scalar_resolved(cmp->src[0].src.ssa,
                                         cmp->src[0].swizzle[0]);
      nir_scalar n = nir_scalar_resolved(cmp->src[1].src.ssa,
                                         cmp->src[1].swizzle[0]);
      if (x.def->num_components != 1)
         continue;
      /* x is the counter, or the counter plus its step */
      int64_t k0, step;
      nir_def *ctr = x.def;
      if (!quad_counter(loop, ctr, &k0, &step)) {
         if (nir_def_instr(ctr)->type != nir_instr_type_alu)
            continue;
         nir_alu_instr *add = nir_def_as_alu(ctr);
         if (add->op != nir_op_iadd || add->src[0].swizzle[0] != 0 ||
             !quad_counter(loop, add->src[0].src.ssa, &k0, &step) ||
             !nir_src_is_const(add->src[1].src) ||
             nir_src_comp_as_int(add->src[1].src, add->src[1].swizzle[0]) != step)
            continue;
      }
      uint32_t u = nir_unsigned_upper_bound(s, ht, n);
      if ((int32_t)u < 0)
         continue;
      /* x reaches u within (u - k0) / step steps; one pass more */
      unsigned trips =
         (u > k0 ? (unsigned)((u - k0 + step - 1) / step) : 0) + 2;
      if (!found || trips < plan->trips) {
         plan->trips = trips;
         plan->counted = nir_src_is_divergent(&t->nif->condition);
         found = true;
      }
   }
   _mesa_hash_table_destroy(ht, NULL);
   return found;
}

/* a loop's longest run longer than this runs as it does without the
 * pass: as long as its first pixel's */
#define QUAD_MAX_TRIPS 256
/* a loop run until none of its group's four runs stops here all the same: a
 * vote gone wrong can't run it away (a GPU timeout) */
#define QUAD_ANY_TRIPS 65536
/* a loop run until none of its group's four runs votes on that every this
 * many trips, not each one: a vote is a store, a load and a wait, which
 * cost a short body more than the trips a done group runs on (held) till the
 * next one.  SGX_COMPILER_VOTE_EVERY sets it (a power of two, 1 to 64) */
#define QUAD_ANY_EVERY 4

/* why the loop can't run to its bound for the whole quad, or NULL; with
 * any_ok, a loop without one runs until none of its group's four does */
static const char *
quad_why(nir_shader *s, nir_loop *loop, unsigned *n_sites,
         struct quad_plan *plan, bool any_ok)
{
   const char *unbound = NULL;

   *n_sites = 0;
   if (loop->divergent_continue || nir_loop_has_continue_construct(loop))
      return "a continue";
   if (!loop->info) {
      unbound = "no bound";
   } else if (loop->info->limiting_terminator) {
      plan->trips = loop->info->max_trip_count + 1;
      plan->counted = nir_src_is_divergent(
         &loop->info->limiting_terminator->nif->condition);
   } else if (!quad_range_bound(s, loop, plan)) {
      unbound = "no bound";
   }
   if (!unbound && plan->trips > QUAD_MAX_TRIPS)
      unbound = "a bound past 256";
   if (unbound) {
      if (!any_ok)
         return unbound;
      *plan = (struct quad_plan){.any = true};
   }
   foreach_list_typed (nir_cf_node, node, node, &loop->body) {
      bool t;
      switch (node->type) {
      case nir_cf_node_block: {
         nir_block *blk = nir_cf_node_as_block(node);
         if (nir_block_ends_in_jump(blk))
            return "a jump";
         nir_foreach_instr (i, blk) {
            if (quad_side_effect(i) && !quad_kill(i))
               return "a side effect";
         }
         break;
      }
      case nir_cf_node_if:
         if (quad_site(nir_cf_node_as_if(node), &t)) {
            (*n_sites)++;
            break;
         }
         FALLTHROUGH;
      case nir_cf_node_loop:
         /* a jump in an if leaves this loop; a nested loop's are its own */
         nir_foreach_block_in_cf_node (blk, node) {
            nir_foreach_instr (i, blk) {
               if (quad_side_effect(i))
                  return "a side effect";
               if (i->type == nir_instr_type_jump &&
                   quad_innermost(blk) == loop)
                  return "a jump in an if";
            }
         }
         break;
      default:
         return "unknown control flow";
      }
   }
   return *n_sites ? NULL : "no break";
}

static nir_phi_instr *
quad_phi(nir_builder *b, nir_block *header, unsigned comps, unsigned bits)
{
   nir_phi_instr *phi = nir_phi_instr_create(b->shader);
   nir_def_init(&phi->instr, &phi->def, comps, bits);
   nir_instr_insert(nir_before_block(header), &phi->instr);
   return phi;
}

/* a source of a phi already in the shader */
static void
quad_add_src(nir_phi_instr *phi, nir_block *pred, nir_def *d)
{
   nir_phi_src *ps = nir_phi_instr_add_src(phi, pred, d);
   list_addtail(&ps->src.use_link, &d->uses);
}

static bool
quad_loop(nir_loop *loop, const struct quad_plan *plan)
{
   bool counted = plan->counted;
   unsigned trips = plan->trips;

   nir_convert_loop_to_lcssa(loop);
   nir_builder b =
      nir_builder_create(nir_cf_node_get_function(&loop->cf_node));
   nir_block *pre = nir_cf_node_as_block(nir_cf_node_prev(&loop->cf_node));
   nir_block *header = nir_loop_first_block(loop);
   nir_block *exit = nir_cf_node_as_block(nir_cf_node_next(&loop->cf_node));
   nir_block *cont = nir_loop_last_block(loop);

   unsigned n_own = 0, n_out = 0;
   nir_foreach_phi (phi, header)
      n_own++;
   nir_foreach_phi (phi, exit)
      n_out++;
   nir_phi_instr **own = malloc(sizeof(*own) * (n_own + 1));
   nir_phi_instr **outs = malloc(sizeof(*outs) * (n_out + 1));
   nir_phi_instr **keep = malloc(sizeof(*keep) * (n_out + 1));
   nir_def **held = malloc(sizeof(*held) * (n_out + 1));
   n_own = n_out = 0;
   nir_foreach_phi (phi, header)
      own[n_own++] = phi;
   nir_foreach_phi (phi, exit)
      outs[n_out++] = phi;

   nir_phi_instr *live = quad_phi(&b, header, 1, 1);
   bool tripped = counted || plan->any;
   nir_phi_instr *trip = tripped ? quad_phi(&b, header, 1, 32) : NULL;
   for (unsigned i = 0; i < n_out; i++) {
      keep[i] = quad_phi(&b, header, outs[i]->def.num_components,
                         outs[i]->def.bit_size);
      held[i] = &keep[i]->def;
   }

   /* the body in order: the flag as it stands at each point */
   nir_def *run = &live->def;
   foreach_list_typed_safe (nir_cf_node, node, node, &loop->body) {
      if (node->type == nir_cf_node_block) {
         nir_foreach_instr (i, nir_cf_node_as_block(node)) {
            if (!quad_kill(i))
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(i);
            b.cursor = nir_before_instr(i);
            nir_src_rewrite(&in->src[0], nir_iand(&b, in->src[0].ssa, run));
         }
         continue;
      }
      bool in_then;
      nir_jump_instr *brk = node->type == nir_cf_node_if
                               ? quad_site(nir_cf_node_as_if(node), &in_then)
                               : NULL;
      if (!brk)
         continue;
      nir_if *nif = nir_cf_node_as_if(node);
      nir_block *bb = brk->instr.block;
      /* what the break's block computes, ahead of the if */
      nir_foreach_instr_safe (i, bb) {
         if (i->type != nir_instr_type_jump)
            nir_instr_move(nir_before_cf_node(&nif->cf_node), i);
      }
      b.cursor = nir_before_cf_node(&nif->cf_node);
      if (!nir_src_is_divergent(&nif->condition)) {
         /* every pixel leaves here: those still running with this trip's
          * values */
         for (unsigned i = 0; i < n_out; i++) {
            nir_phi_src *ps = nir_phi_get_src_from_block(outs[i], bb);
            nir_src_rewrite(&ps->src,
                            nir_bcsel(&b, run, ps->src.ssa, held[i]));
         }
         continue;
      }
      nir_def *c = nif->condition.ssa;
      if (!in_then)
         c = nir_inot(&b, c);
      nir_def *leave = nir_iand(&b, run, c);
      for (unsigned i = 0; i < n_out; i++) {
         nir_phi_src *ps = nir_phi_get_src_from_block(outs[i], bb);
         held[i] = nir_bcsel(&b, leave, ps->src.ssa, held[i]);
      }
      run = nir_iand(&b, run, nir_inot(&b, c));
      nir_instr_remove(&brk->instr);
   }

   /* a pixel that has left keeps its values */
   b.cursor = nir_after_block(cont);
   for (unsigned i = 0; i < n_own; i++) {
      if (!own[i]->def.divergent)
         continue;
      nir_phi_src *ps = nir_phi_get_src_from_block(own[i], cont);
      nir_src_rewrite(&ps->src,
                      nir_bcsel(&b, run, ps->src.ssa, &own[i]->def));
   }
   nir_def *next = tripped ? nir_iadd_imm(&b, &trip->def, 1) : NULL;

   b.cursor = nir_after_block_before_jump(pre);
   quad_add_src(live, pre, nir_imm_true(&b));
   quad_add_src(live, cont, run);
   for (unsigned i = 0; i < n_out; i++) {
      quad_add_src(keep[i], pre,
                            nir_undef(&b, outs[i]->def.num_components,
                                      outs[i]->def.bit_size));
      quad_add_src(keep[i], cont, held[i]);
   }
   if (tripped) {
      quad_add_src(trip, pre, nir_imm_int(&b, 0));
      quad_add_src(trip, cont, next);
   }
   if (counted) {
      /* the bound, for every pixel at once: each has left by then */
      b.cursor = nir_after_phis(header);
      nir_push_if(&b, nir_uge_imm(&b, &trip->def, trips));
      nir_jump(&b, nir_jump_break);
      nir_block *last = nir_cursor_current_block(b.cursor);
      nir_pop_if(&b, NULL);
      for (unsigned i = 0; i < n_out; i++)
         quad_add_src(outs[i], last, &keep[i]->def);
   }
   if (plan->any) {
      /* until none of the group runs: one instance decides each branch for
       * its group's four, so they share their flags first (quad_vote_any,
       * through the group's slots in memory).  Only every plan->every
       * trips, and not before the first (every flag is set then): the trip
       * count is the group's own, so the test is the same for its four */
      b.cursor = nir_after_phis(header);
      nir_def *at = nir_ine_imm(&b, &trip->def, 0);

      if (plan->every > 1)
         at = nir_iand(&b, at,
                       nir_ieq_imm(&b, nir_iand_imm(&b, &trip->def,
                                                    plan->every - 1),
                                   0));
      nir_push_if(&b, nir_ior(&b, at, nir_uge_imm(&b, &trip->def,
                                                   QUAD_ANY_TRIPS)));
      nir_push_if(&b, nir_ior(&b, nir_inot(&b, nir_quad_vote_any(&b, 1, &live->def)),
                              nir_uge_imm(&b, &trip->def, QUAD_ANY_TRIPS)));
      nir_jump(&b, nir_jump_break);
      nir_block *last = nir_cursor_current_block(b.cursor);
      nir_pop_if(&b, NULL);
      nir_pop_if(&b, NULL);
      for (unsigned i = 0; i < n_out; i++)
         quad_add_src(outs[i], last, &keep[i]->def);
   }
   free(own);
   free(outs);
   free(keep);
   free(held);
   return true;
}

static void
quad_report(nir_shader *s, const struct quad_plan *plan, const char *why)
{
   const uint8_t *h = s->info.source_blake3;
   mesa_logi("sgx: %s %02x%02x%02x%02x loop, divergent break, %d passes%s: %s",
             _mesa_shader_stage_to_abbrev(s->info.stage), h[0], h[1], h[2],
             h[3], plan->trips ? (int)plan->trips : -1,
             plan->counted ? ", counted" : "",
             why          ? why
             : plan->any ? "runs until none of its group's four does"
                          : "runs to its bound for the whole quad");
}

/* the innermost loop with a divergent break that quad_loop applies to and
 * hasn't yet (done); with report, none: each such loop left is printed with
 * the reason */
static nir_loop *
quad_find(nir_shader *s, struct exec_list *list, bool report, bool any_ok,
          struct set *done, struct quad_plan *plan)
{
   foreach_list_typed (nir_cf_node, node, node, list) {
      nir_loop *found = NULL;
      if (node->type == nir_cf_node_if) {
         nir_if *nif = nir_cf_node_as_if(node);
         found = quad_find(s, &nif->then_list, report, any_ok, done, plan);
         if (!found)
            found = quad_find(s, &nif->else_list, report, any_ok, done, plan);
      } else if (node->type == nir_cf_node_loop) {
         nir_loop *l = nir_cf_node_as_loop(node);
         found = quad_find(s, &l->body, report, any_ok, done, plan);
         /* (a loop quad_loop ran: its exit on the group's flags counts as
          * divergent too) */
         if (!found && l->divergent_break && !_mesa_set_search(done, l)) {
            unsigned n;
            *plan = (struct quad_plan){0};
            const char *why = quad_why(s, l, &n, plan, any_ok);
            if (report)
               quad_report(s, plan, why);
            else if (!why)
               found = l;
         }
      }
      if (found)
         return found;
   }
   return NULL;
}

static void
quad_analyze(nir_shader *s, nir_function_impl *impl)
{
   nir_metadata_require(impl, nir_metadata_loop_analysis,
                        s->options->force_indirect_unrolling,
                        (int)s->options->force_indirect_unrolling_sampler);
   nir_divergence_analysis_impl(impl, s->options->divergence_analysis_options);
}

static bool
quad_loops(nir_shader *s, bool report, bool any_ok, unsigned every)
{
   bool progress = false;
   struct set *done = _mesa_pointer_set_create(NULL);
   nir_foreach_function_impl (impl, s) {
      for (;;) {
         quad_analyze(s, impl);
         struct quad_plan plan;
         nir_loop *l = quad_find(s, &impl->body, false, any_ok, done, &plan);
         if (!l)
            break;
         plan.every = every;
         if (report)
            quad_report(s, &plan, NULL);
         quad_loop(l, &plan);
         _mesa_set_add(done, l);
         nir_progress(true, impl, nir_metadata_none);
         progress = true;
      }
      if (report) {
         struct quad_plan plan;
         quad_find(s, &impl->body, true, any_ok, done, &plan);
      }
   }
   _mesa_set_destroy(done, NULL);
   return progress;
}

/* An if on a uniform condition takes one way for every instance of a draw:
 * a branch over the side not taken costs a test and a br, where flattening
 * computes both sides on every pixel (glamor's composite programs branch on
 * their repeat-mode uniforms: 100-200 instructions as selects). So such ifs,
 * with more than a few instructions inside, stay branches. */
static unsigned
cf_size(struct exec_list *list)
{
   unsigned n = 0;
   foreach_list_typed (nir_cf_node, node, node, list) {
      switch (node->type) {
      case nir_cf_node_block:
         nir_foreach_instr (i, nir_cf_node_as_block(node))
            n++;
         break;
      case nir_cf_node_if: {
         nir_if *f = nir_cf_node_as_if(node);
         n += 1 + cf_size(&f->then_list) + cf_size(&f->else_list);
         break;
      }
      case nir_cf_node_loop:
         n += 16 * cf_size(&nir_cf_node_as_loop(node)->body);
         break;
      default:
         break;
      }
   }
   return n;
}

static bool
keep_uniform_ifs_cf(struct exec_list *list)
{
   bool progress = false;
   foreach_list_typed (nir_cf_node, node, node, list) {
      if (node->type == nir_cf_node_if) {
         nir_if *f = nir_cf_node_as_if(node);
         if (!nir_src_is_divergent(&f->condition) &&
             f->control == nir_selection_control_none &&
             cf_size(&f->then_list) + cf_size(&f->else_list) > 4) {
            f->control = nir_selection_control_dont_flatten;
            progress = true;
         }
         progress |= keep_uniform_ifs_cf(&f->then_list);
         progress |= keep_uniform_ifs_cf(&f->else_list);
      } else if (node->type == nir_cf_node_loop) {
         progress |= keep_uniform_ifs_cf(&nir_cf_node_as_loop(node)->body);
      }
   }
   return progress;
}

static bool
keep_uniform_ifs(nir_shader *s)
{
   bool progress = false;
   nir_divergence_analysis(s);
   nir_foreach_function_impl (impl, s) {
      bool p = keep_uniform_ifs_cf(&impl->body);
      nir_progress(p, impl, nir_metadata_all);
      progress |= p;
   }
   return progress;
}

/* A derivative of a value that is the same for every pixel (a uniform, or
 * math over uniforms and constants) is 0: no fds on it */
static bool
uniform_derivative_instr(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   switch (in->intrinsic) {
   case nir_intrinsic_ddx:
   case nir_intrinsic_ddx_fine:
   case nir_intrinsic_ddx_coarse:
   case nir_intrinsic_ddy:
   case nir_intrinsic_ddy_fine:
   case nir_intrinsic_ddy_coarse:
      break;
   default:
      return false;
   }
   if (nir_src_is_divergent(&in->src[0]))
      return false;
   b->cursor = nir_before_instr(&in->instr);
   nir_def_replace(&in->def,
                   nir_imm_zero(b, in->def.num_components, in->def.bit_size));
   return true;
}

static bool
uniform_derivatives(nir_shader *s)
{
   if (s->info.stage != MESA_SHADER_FRAGMENT)
      return false;
   nir_divergence_analysis(s);
   return nir_shader_intrinsics_pass(s, uniform_derivative_instr,
                                     nir_metadata_control_flow, NULL);
}

/* A derivative reads its 2x2 neighbors. If its value came from a texture,
 * the sample has to be dependent and run on helper instances, or the neighbor
 * holds a stale/wrong texel. Walk backwards from the derivative's source and
 * flag the tex instructions it comes from. Run this after uniform_derivatives
 * (a derivative of a uniform is 0: nothing to mark) and after all the texture
 * lowering, so the flag lands on the instruction the backend will emit.
 * Stop at anything that isn't ALU: a phi/load/if doesn't have one texel per
 * quad the backend could mark. */
#define SGX_DERIV_TEX_DEPTH 64

struct deriv_tex_walk {
   /* the shallowest depth each def was walked at (UINT8_MAX: never): a def
    * is walked again only from nearer the derivative, so a shared
    * subexpression costs at most SGX_DERIV_TEX_DEPTH walks, not one per path */
   uint8_t *seen;
};

static bool
deriv_tex_def(struct deriv_tex_walk *w, nir_def *d, unsigned depth);

struct deriv_tex_state {
   struct deriv_tex_walk *w;
   unsigned depth;
   bool progress;
};

static bool
deriv_tex_src(nir_src *src, void *data)
{
   struct deriv_tex_state *st = data;
   if (src->ssa)
      st->progress |= deriv_tex_def(st->w, src->ssa, st->depth + 1);
   return false;
}

static bool
deriv_tex_def(struct deriv_tex_walk *w, nir_def *d, unsigned depth)
{
   if (!d || depth > SGX_DERIV_TEX_DEPTH || depth >= w->seen[d->index])
      return false;
   w->seen[d->index] = depth;
   nir_instr *ins = nir_def_instr(d);
   if (!ins)
      return false;
   if (ins->type == nir_instr_type_tex) {
      nir_tex_instr *tex = nir_instr_as_tex(ins);
      if (tex->backend_flags & SGX_TEX_DERIV)
         return false;
      tex->backend_flags |= SGX_TEX_DERIV;
      return true;
   }
   if (ins->type != nir_instr_type_alu)
      return false;
   struct deriv_tex_state st = { .w = w, .depth = depth };
   nir_foreach_src(ins, deriv_tex_src, &st);
   return st.progress;
}

static bool
deriv_tex_instr(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   switch (in->intrinsic) {
   case nir_intrinsic_ddx:
   case nir_intrinsic_ddx_fine:
   case nir_intrinsic_ddx_coarse:
   case nir_intrinsic_ddy:
   case nir_intrinsic_ddy_fine:
   case nir_intrinsic_ddy_coarse:
      return deriv_tex_def(data, in->src[0].ssa, 0);
   default:
      return false;
   }
}

static bool
derivative_tex(nir_shader *s)
{
   if (s->info.stage != MESA_SHADER_FRAGMENT)
      return false;
   nir_function_impl *impl = nir_shader_get_entrypoint(s);
   nir_index_ssa_defs(impl);
   struct deriv_tex_walk w = {
      .seen = malloc(MAX2(impl->ssa_alloc, 1)),
   };
   if (!w.seen)
      return false;
   memset(w.seen, UINT8_MAX, MAX2(impl->ssa_alloc, 1));
   bool progress = nir_shader_intrinsics_pass(s, deriv_tex_instr,
                                              nir_metadata_control_flow, &w);
   free(w.seen);
   return progress;
}

static void
optimize(nir_shader *s)
{
   bool progress;
   do {
      progress = false;
      NIR_PASS(progress, s, nir_lower_vars_to_ssa);
      NIR_PASS(progress, s, nir_opt_copy_prop_vars);
      NIR_PASS(progress, s, nir_opt_dead_write_vars);
      NIR_PASS(progress, s, nir_opt_copy_prop);
      NIR_PASS(progress, s, nir_opt_remove_phis);
      NIR_PASS(progress, s, nir_opt_dce);
      NIR_PASS(progress, s, nir_opt_dead_cf);
      NIR_PASS(progress, s, nir_opt_cse);
      /* components nothing reads (mat4 * v of which only .z is used); not a
       * load's leading ones: their offset would be added in bytes, ours count
       * components */
      NIR_PASS(progress, s, nir_opt_shrink_vectors, false);
      NIR_PASS(progress, s, nir_opt_peephole_select,
               &(nir_opt_peephole_select_options){.limit = 200,
                                                  .indirect_load_ok = true,
                                                  .expensive_alu_ok = true,
                                                  .discard_ok = true});
      NIR_PASS(progress, s, nir_opt_algebraic);
      NIR_PASS(progress, s, nir_opt_constant_folding);
      NIR_PASS(progress, s, nir_opt_undef);
      NIR_PASS(progress, s, nir_opt_loop_unroll);
      NIR_PASS(progress, s, nir_opt_if, nir_opt_if_optimize_phi_true_false);
   } while (progress);
}

static void
optimize_late(nir_shader *s)
{
   bool progress;
   do {
      progress = false;
      NIR_PASS(progress, s, nir_opt_algebraic_late);
      if (progress) {
         NIR_PASS(_, s, nir_opt_constant_folding);
         NIR_PASS(_, s, nir_opt_copy_prop);
         NIR_PASS(_, s, nir_opt_dce);
         NIR_PASS(_, s, nir_opt_cse);
      }
   } while (progress);
}

static bool
is_discard(const nir_instr *instr)
{
   if (instr->type != nir_instr_type_intrinsic)
      return false;
   switch (nir_instr_as_intrinsic(instr)->intrinsic) {
   case nir_intrinsic_terminate:
   case nir_intrinsic_terminate_if:
   case nir_intrinsic_demote:
   case nir_intrinsic_demote_if:
      return true;
   default:
      return false;
   }
}

/*
 * USSE2: the kill is one word that ends the first of two phases, so a program has one discard, past
 * its branches and loops. Several, or one inside an if or a loop, become a boolean that each sets
 * and one discard of it in the last block. A discard also leaves its loop (which may have no other
 * exit); elsewhere the pixel runs on to the kill.
 */
static bool
merge_discards(nir_shader *s)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(s);
   nir_block *last = nir_impl_last_block(impl);
   unsigned n = 0, n_last = 0;

   nir_foreach_block (blk, impl) {
      nir_foreach_instr (instr, blk) {
         n += is_discard(instr);
         n_last += blk == last && is_discard(instr);
      }
   }
   if (!n || (n == 1 && n_last == 1))
      return nir_no_progress(impl);

   bool moved;

   do {
      moved = false;
      NIR_PASS(moved, s, nir_lower_discard_if, nir_move_terminate_out_of_loops);
   } while (moved);

   nir_builder b = nir_builder_at(nir_before_impl(impl));
   nir_variable *killed = nir_local_variable_create(impl, glsl_bool_type(), "killed");
   nir_instr *last_store = NULL;

   nir_store_var(&b, killed, nir_imm_false(&b), 1);
   last = nir_impl_last_block(impl);
   nir_foreach_block (blk, impl) {
      nir_foreach_instr_safe (instr, blk) {
         if (!is_discard(instr))
            continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
         const bool cond = nir_intrinsic_infos[in->intrinsic].num_srcs > 0;

         b.cursor = nir_before_instr(instr);
         nir_store_var(&b, killed,
                       cond ? nir_ior(&b, nir_load_var(&b, killed), in->src[0].ssa)
                            : nir_imm_true(&b),
                       1);
         if (blk == last)
            last_store = nir_instr_prev(instr);
         nir_instr_remove(instr);
      }
   }
   b.cursor = last_store ? nir_after_instr(last_store) : nir_after_phis(last);
   nir_terminate_if(&b, nir_load_var(&b, killed));
   return nir_progress(true, impl, nir_metadata_none);
}

/* the varyings a (possibly linker-packed) variable holds: "packed:a,b" */
static unsigned
var_names(nir_variable *var, char names[][64], unsigned max)
{
   const char *n = var->name;
   unsigned k = 0;
   if (!strncmp(n, "packed:", 7))
      n += 7;
   while (*n && k < max) {
      const char *e = strchr(n, ',');
      size_t len = e ? (size_t)(e - n) : strlen(n);
      snprintf(names[k++], 64, "%.*s", (int)MIN2(len, 63), n);
      n += len + (e ? 1 : 0);
   }
   return k;
}

static const struct sgx_varying *
find_varying(const struct sgx_varyings *v, const char *name)
{
   for (unsigned i = 0; i < v->n; i++)
      if (!strcmp(v->v[i].name, name))
         return &v->v[i];
   return NULL;
}

/* the varying is read by the program as it stands (after the lowering's
 * dead-code elimination: an overwritten gl_FragColor's inputs are not).
 * One no variable names is the layout's own (sgx_ov, read by the backend):
 * used */
static bool
varying_used(nir_shader *s, const struct sgx_varying *vy)
{
   nir_foreach_shader_in_variable (var, s) {
      if (var->name && !strcmp(var->name, vy->name))
         return frag_var_used(s, var);
      char names[8][64];
      unsigned n = var_names(var, names, 8);
      for (unsigned i = 0; i < n; i++)
         if (!strcmp(names[i], vy->name))
            return frag_var_used(s, var);
   }
   return true;
}

/* Did the VS compute this integer varying with ALU (a mediump product can
 * overflow 16 bits), rather than just pass a value through?  Only the former
 * needs narrowing when it is carried in one F32 dword.  quad_loops wraps a
 * loop's computed value in bcsel/phi after the ALU was made, so follow those
 * wrappers too: the top-level operation is then a select, not an iadd.
 * nir_opt_algebraic may have folded a trip's ALU into constants by then; a
 * constant reached through a wrapper is a computed trip, not a passthrough. */
static bool
computed_def(const nir_def *v, unsigned depth);

static bool
computed_src(const nir_def *v, unsigned depth)
{
   const nir_instr *instr = v ? nir_def_instr(v) : NULL;

   return (instr && instr->type == nir_instr_type_load_const) ||
          computed_def(v, depth);
}

static bool
computed_def(const nir_def *v, unsigned depth)
{
   const nir_instr *instr;
   const nir_alu_instr *alu;

   if (!v || depth > 8)
      return false;
   instr = nir_def_instr(v);
   if (!instr)
      return false;
   if (instr->type == nir_instr_type_phi) {
      nir_foreach_phi_src (src, nir_instr_as_phi(instr))
         if (computed_src(src->src.ssa, depth + 1))
            return true;
      return false;
   }
   if (instr->type != nir_instr_type_alu)
      return false;
   alu = nir_instr_as_alu(instr);
   if (alu->op == nir_op_mov)
      return computed_def(alu->src[0].src.ssa, depth + 1);
   if (alu->op == nir_op_bcsel)
      return computed_src(alu->src[1].src.ssa, depth + 1) ||
             computed_src(alu->src[2].src.ssa, depth + 1);
   switch (alu->op) {
   case nir_op_iadd:
   case nir_op_isub:
   case nir_op_imul:
   case nir_op_idiv:
   case nir_op_imod:
   case nir_op_irem:
   case nir_op_ineg:
   case nir_op_inot:
   case nir_op_iand:
   case nir_op_ior:
   case nir_op_ixor:
   case nir_op_ishl:
   case nir_op_ishr:
   case nir_op_ushr:
      return true;
   default:
      return false;
   }
}

static bool
computed_int_varying(const nir_shader *s, unsigned loc)
{
   nir_foreach_block (block, nir_shader_get_entrypoint(s)) {
      nir_foreach_instr (instr, block) {
         nir_intrinsic_instr *st;
         nir_def *v;

         if (instr->type != nir_instr_type_intrinsic)
            continue;
         st = nir_instr_as_intrinsic(instr);
         if (st->intrinsic == nir_intrinsic_store_deref) {
            nir_deref_instr *d = nir_src_as_deref(st->src[0]);
            nir_variable *var = d ? nir_deref_instr_get_variable(d) : NULL;

            if (!var || var->data.location != (int)loc ||
                var->data.mode != nir_var_shader_out)
               continue;
            v = st->src[1].ssa;
         } else if (st->intrinsic == nir_intrinsic_store_output) {
            if (nir_intrinsic_io_semantics(st).location != loc)
               continue;
            v = st->src[0].ssa;
         } else {
            continue;
         }
         if (computed_def(v, 0))
            return true;
      }
   }
   return false;
}

/* The value of a float-bit carrier is a bit pattern, not a number.  st folds
 * floatBitsToUint(v) into the IO store: the store asks for int32 while the
 * value is still a float-typed ALU result.  pack/unpackHalf2x16 is a carrier
 * too.  Knowing this in the VS is what lets the guard ignore an ordinary
 * integer that happens to look like a NaN. */
static bool
def_float_bits(const nir_def *v, unsigned depth)
{
   const nir_instr *instr;
   const nir_alu_instr *alu;

   if (!v || depth > 8)
      return false;
   instr = nir_def_instr(v);
   if (!instr)
      return false;
   if (instr->type == nir_instr_type_phi) {
      nir_foreach_phi_src (src, nir_instr_as_phi(instr))
         if (def_float_bits(src->src.ssa, depth + 1))
            return true;
      return false;
   }
   if (instr->type != nir_instr_type_alu)
      return false;
   alu = nir_instr_as_alu(instr);
   switch (alu->op) {
   case nir_op_f2i32:
   case nir_op_f2u32:
   case nir_op_i2f32:
   case nir_op_u2f32:
      return false;
   case nir_op_mov:
      return def_float_bits(alu->src[0].src.ssa, depth + 1);
   case nir_op_bcsel:
      return def_float_bits(alu->src[1].src.ssa, depth + 1) ||
             def_float_bits(alu->src[2].src.ssa, depth + 1);
   case nir_op_unpack_half_2x16:
   case nir_op_pack_half_2x16:
   case nir_op_pack_half_2x16_split:
   case nir_op_pack_half_2x16_rtz_split:
      return true;
   default:
      return nir_alu_type_get_base_type(
                nir_op_infos[alu->op].output_type) == nir_type_float;
   }
}

/* The old one-exact-F32-dword path packed NaN/Inf bit patterns through
 * i2f/f2i, which turned a NaN into zero.  dEQP's builtin-precision vertex
 * cases rely on that: with the exact two rows a NaN from sqrt/log2/... of an
 * out-of-domain input reaches the framebuffer and the case becomes Fail.
 * Zero those patterns in the VS, where the float origin is still visible,
 * and only on scalar outputs: a vector's two rows come from neighboring
 * vertices and must keep the halves it computed.  Transform feedback reads
 * the value through this same store, so it captures the sanitized zero as
 * well.  An integer number with a NaN-shaped value is never touched, nor a
 * highp or desktop output: those keep every bit. */
bool
sgx_nir_sanitize_nan_varyings(nir_shader *nir)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   bool progress = false;

   nir_foreach_block (block, impl) {
      nir_foreach_instr_safe (instr, block) {
         nir_intrinsic_instr *st;
         nir_deref_instr *deref;
         nir_variable *var;
         nir_def *v, *exp, *mant, *is_nan, *safe;
         nir_builder b;

         if (instr->type != nir_instr_type_intrinsic)
            continue;
         st = nir_instr_as_intrinsic(instr);
         if (st->intrinsic != nir_intrinsic_store_deref)
            continue;
         deref = nir_src_as_deref(st->src[0]);
         var = deref ? nir_deref_instr_get_variable(deref) : NULL;
         if (!var || var->data.mode != nir_var_shader_out ||
             !sgx_narrow_precision(var->data.precision) ||
             glsl_get_base_type(glsl_without_array(var->type)) !=
                        GLSL_TYPE_INT ||
             glsl_get_vector_elements(glsl_without_array(var->type)) != 1)
            continue;
         v = st->src[1].ssa;
         if (!def_float_bits(v, 0))
            continue;

         b = nir_builder_at(nir_before_instr(instr));
         exp = nir_iand_imm(&b, v, 0x7f800000u);
         mant = nir_iand_imm(&b, v, 0x007fffffu);
         is_nan = nir_iand(&b, nir_ieq_imm(&b, exp, 0x7f800000u),
                              nir_ine_imm(&b, mant, 0));
         safe = nir_bcsel(&b, is_nan, nir_imm_int(&b, 0), v);
         nir_src_rewrite(&st->src[1], safe);
         progress = true;
      }
   }
   return progress;
}

/* A flat integer varying read straight into a *highp* unsigned output is a
 * bit pattern: st lowers floatBitsToUint and dEQP compares the raw bits.  A
 * mediump output instead asks for the integer value at its declared
 * precision, so it must not be bit-guarded or carried without narrowing. */
bool
sgx_bitcast_carrier(const struct nir_shader *s, const nir_variable *var)
{
   bool bits = false;

   nir_foreach_block (block, nir_shader_get_entrypoint(s)) {
      nir_foreach_instr (instr, block) {
         nir_intrinsic_instr *st, *ld;
         nir_deref_instr *deref;
         nir_variable *out, *in;
         nir_def *v;

         if (instr->type != nir_instr_type_intrinsic)
            continue;
         st = nir_instr_as_intrinsic(instr);
         if (st->intrinsic != nir_intrinsic_store_deref)
            continue;
         deref = nir_src_as_deref(st->src[0]);
         out = deref ? nir_deref_instr_get_variable(deref) : NULL;
         if (!out || glsl_get_base_type(glsl_without_array(out->type)) !=
                        GLSL_TYPE_UINT ||
             out->data.precision != GLSL_PRECISION_HIGH)
            continue;
         v = st->src[1].ssa;
         if (nir_def_instr_type(v) != nir_instr_type_intrinsic)
            continue;
         ld = nir_instr_as_intrinsic(nir_def_instr(v));
         if (ld->intrinsic != nir_intrinsic_load_deref)
            continue;
         deref = nir_src_as_deref(ld->src[0]);
         in = deref ? nir_deref_instr_get_variable(deref) : NULL;
         if (in == var)
            bits = true;
      }
   }
   return bits;
}

bool
sgx_varying_bits(const struct sgx_varyings *vary, unsigned loc)
{
   for (unsigned i = 0; i < vary->n; i++)
      if (vary->v[i].bits && vary->v[i].location == loc)
         return true;
   return false;
}

/* A lowp/mediump integer varying travels as one exact F32 dword.  The VS
 * converts with emit_i2f before the o register (transform feedback captures
 * the original integer from the NIR source), the FS with emit_f2i after pa. */
bool
sgx_int_as_float_ex(const nir_shader *s, unsigned loc, bool *sgn, bool *narrow)
{
   nir_variable_mode mode = s->info.stage == MESA_SHADER_VERTEX
                               ? nir_var_shader_out
                               : nir_var_shader_in;

   nir_foreach_variable_with_modes (var, s, mode) {
      if (var->data.location != loc)
         continue;
      const struct glsl_type *t = glsl_without_array(var->type);
      enum glsl_base_type bt = glsl_get_base_type(t);

      if (!glsl_base_type_is_integer(bt) ||
          !sgx_narrow_precision(var->data.precision))
         return false;
      *sgn = bt == GLSL_TYPE_INT;
      if (narrow)
         *narrow = computed_int_varying(s, loc);
      return true;
   }
   return false;
}

bool
sgx_int_as_float(const nir_shader *s, unsigned loc, bool *sgn)
{
   return sgx_int_as_float_ex(s, loc, sgn, NULL);
}
/* per component of a varying variable, the register: base[set] + the
 * varying's component in the set */
static bool
map_varying(int *tab, int *hi, nir_variable *var,
            const struct sgx_varyings *vary, const int *set_base, bool native)
{
   bool ok = true;
   char names[8][64];
   unsigned n = var_names(var, names, 8);
   unsigned comp = var->data.location_frac;
   for (unsigned i = 0; i < n; i++) {
      const struct sgx_varying *vy = find_varying(vary, names[i]);
      if (!vy)
         continue;
      if (vy->mem) {
         comp += vy->rows == 1 ? vy->comps : 0;
         continue;
      }
      /* an unsplit integer is a lowp/mediump one carried in an exact F32
       * dword, converted at the o/pa boundary by the backend; any other
       * raw integer word iterated as an F32 isn't kept exact (NaNs) */
      if (native && !vy->split && !sgx_narrow_precision(var->data.precision) &&
          glsl_base_type_is_integer(
             glsl_get_base_type(glsl_without_array(var->type))))
         ok = false;
      unsigned step = vy->split ? 2 : 1;
      for (unsigned r = 0; r < vy->rows / step; r++) {
         unsigned set = vy->set + step * r;
         if (set + step - 1 >= SGX_MAX_SETS || set_base[set] < 0 ||
             set_base[set + step - 1] < 0)
            continue;
         for (unsigned j = 0; j < vy->comps && comp + j < 4; j++) {
            unsigned at = (var->data.location + r) * 4 + comp + j;
            if (at >= 512)
               continue;
            tab[at] = set_base[set] + vy->comp + j;
            if (vy->split)
               hi[at] = set_base[set + 1] + vy->comp + j;
         }
      }
      comp += vy->rows == step ? vy->comps : 0;
   }
   return ok;
}

/* per component of a varying in memory, its record word (and flatness) */
static void
map_spill(struct sgx_ctx *c, nir_variable *var)
{
   char names[8][64];
   unsigned n = var_names(var, names, 8);
   unsigned comp = var->data.location_frac;
   for (unsigned i = 0; i < n; i++) {
      const struct sgx_varying *vy = find_varying(c->vary, names[i]);
      if (!vy)
         continue;
      for (unsigned r = 0; vy->mem && r < vy->rows; r++) {
         for (unsigned j = 0; j < vy->comps && comp + j < 4; j++) {
            unsigned at = (var->data.location + r) * 4 + comp + j;
            if (at >= SGX_SPILL_OV_AT)
               continue;
            c->spill_dw[at] = vy->dword + r * vy->comps + j;
            c->spill_flat[at] =
               vy->flat || var->data.interpolation == INTERP_MODE_FLAT;
         }
      }
      comp += vy->rows == 1 ? vy->comps : 0;
   }
}

static const struct sgx_varying *
spill_ov(const struct sgx_varyings *vary)
{
   return vary && vary->mem_dwords ? find_varying(vary, SGX_SPILL_OV) : NULL;
}

/* Assign I/O registers (c->in_reg / c->out_reg, per component). */
static void
assign_io(struct sgx_ctx *c)
{
   nir_shader *s = c->nir;
   const struct sgx_compile_options *o = c->opts;

   for (unsigned i = 0; i < 512; i++) {
      c->in_reg[i] = c->out_reg[i] = c->in_hi[i] = c->out_hi[i] = -1;
      c->spill_dw[i] = -1;
      c->spill_flat[i] = false;
   }
   c->spill_ov_out = c->spill_base = c->spill_a = c->spill_b = -1;
   const struct sgx_varying *ov = spill_ov(c->vary);
   if (s->info.stage == MESA_SHADER_VERTEX) {
      unsigned next_attr = first_free(o, SGX_LAYOUT_ATTRIB);
      nir_foreach_shader_in_variable (var, s) {
         int a = place(o, SGX_LAYOUT_ATTRIB, var->name);
         unsigned rows = type_size_vec4(var->type, false);
         /* st splits a matrix attribute into one variable per column, all
          * with the matrix's name: a column goes after the earlier ones */
         if (a >= 0 && var->name) {
            nir_foreach_shader_in_variable (prev, s) {
               if (prev == var)
                  break;
               if (prev->name && !strcmp(prev->name, var->name))
                  a += type_size_vec4(prev->type, false);
            }
         }
         if (a < 0) {
            a = next_attr;
            next_attr += rows;
         }
         for (unsigned r = 0; r < rows; r++)
            for (unsigned j = 0; j < 4; j++)
               if ((var->data.location + r) * 4 + j < 512)
                  c->in_reg[(var->data.location + r) * 4 + j] = 4 * (a + r) + j;
      }
      /* outputs: o0-o3 position, then the sets, then the point size */
      int obase[SGX_MAX_SETS];
      unsigned k = 4;
      for (unsigned i = 0; i < SGX_MAX_SETS; i++) {
         obase[i] = c->vary->set_comps[i] ? (int)k : -1;
         k += c->vary->set_comps[i];
      }
      for (unsigned j = 0; j < 4; j++)
         c->out_reg[VARYING_SLOT_POS * 4 + j] = j;
      /* the clip distances (nir_lower_clip_vs: planes 0..n-1, a disabled one
       * below the last 0.0) after the sets, one o register each */
      unsigned nclip = 0;
      nir_foreach_shader_out_variable (var, s) {
         if (var->data.location == VARYING_SLOT_CLIP_DIST0 ||
             var->data.location == VARYING_SLOT_CLIP_DIST1) {
            const struct glsl_type *e = glsl_without_array(var->type);
            unsigned n = glsl_get_aoa_size(var->type);
            n = (n ? n : 1) * glsl_get_vector_elements(e);
            nclip =
               MAX2(nclip,
                    MIN2((var->data.location - VARYING_SLOT_CLIP_DIST0) * 4 + n,
                         8u));
         }
      }
      if (s->info.clip_distance_array_size)
         nclip = MIN2(nclip, s->info.clip_distance_array_size);
      c->n_clip = nclip;
      c->clip_o = k;
      for (unsigned p = 0; p < nclip; p++)
         c->out_reg[VARYING_SLOT_CLIP_DIST0 * 4 + p] = c->clip_o + p;
      /* then the point size: the TA takes the last output dword as it */
      c->psize_reg = k + nclip;
      c->n_out_regs = c->psize_reg + (c->vary->point_size ? 1 : 0);
      if (c->vary->point_size)
         c->out_reg[VARYING_SLOT_PSIZ * 4] = c->psize_reg;
      nir_foreach_shader_out_variable (var, s)
         if (var->data.location >= VARYING_SLOT_VAR0)
            if (!map_varying(c->out_reg, c->out_hi, var, c->vary, obase,
                             o->native_integers))
               sgx_fail(c, "integer varying %s not split", var->name);
      if (ov && o->spill_k) {
         nir_foreach_shader_out_variable (var, s)
            if (var->data.location >= VARYING_SLOT_VAR0)
               map_spill(c, var);
         if (ov->set < SGX_MAX_SETS && obase[ov->set] >= 0)
            c->spill_ov_out = obase[ov->set] + ov->comp;
      }
   } else {
      /* in F16 mode, a varying every load of which is mediump is iterated as
       * F16 (list A format 2: two components per register) */
      bool hp[128] = {0}, mp[128] = {0};
      nir_foreach_function_impl (impl, s) {
         nir_foreach_block (b, impl) {
            nir_foreach_instr (instr, b) {
               /* (lowered inputs are interpolated loads; the gallium
                * driver's are still derefs here, before nir_lower_io: their
                * variable's precision says) */
               if (instr->type == nir_instr_type_intrinsic &&
                   nir_instr_as_intrinsic(instr)->intrinsic ==
                      nir_intrinsic_load_deref) {
                  nir_intrinsic_instr *li = nir_instr_as_intrinsic(instr);
                  nir_deref_instr *d =
                     nir_src_as_deref(nir_instr_as_intrinsic(instr)->src[0]);
                  nir_variable *v = nir_deref_instr_get_variable(d);

                  /* (noperspective: v * w, iterated in F32; and int(v)):
                   * the truncation of an F16 value is not the truncation of
                   * the float, one ULP either side of an integer) */
                  bool sgn = false;
                  bool asf32 = v && v->data.mode == nir_var_shader_in &&
                               sgx_int_as_float(s, v->data.location, &sgn);
                  if (v && v->data.mode == nir_var_shader_in &&
                      v->data.location >= 0 && v->data.location < 128)
                     ((v->data.precision == GLSL_PRECISION_MEDIUM ||
                       v->data.precision == GLSL_PRECISION_LOW) &&
                           v->data.interpolation != INTERP_MODE_NOPERSPECTIVE &&
                           !feeds_int_conv(&li->def, 0) && !asf32
                        ? mp
                        : hp)[v->data.location] = true;
                  continue;
               }
               if (instr->type != nir_instr_type_intrinsic ||
                   (nir_instr_as_intrinsic(instr)->intrinsic !=
                       nir_intrinsic_load_interpolated_input &&
                    nir_instr_as_intrinsic(instr)->intrinsic !=
                       nir_intrinsic_load_input))
                  continue;
               nir_intrinsic_instr *li = nir_instr_as_intrinsic(instr);
               nir_io_semantics sem = nir_intrinsic_io_semantics(li);
               nir_intrinsic_instr *bary =
                  li->intrinsic == nir_intrinsic_load_interpolated_input
                     ? nir_src_as_intrinsic(li->src[0])
                     : NULL;
               bool np = bary && nir_intrinsic_has_interp_mode(bary) &&
                         nir_intrinsic_interp_mode(bary) ==
                            INTERP_MODE_NOPERSPECTIVE;
               bool sgn = false;
               bool asf32 = sem.location < 128 &&
                            sgx_int_as_float(s, sem.location, &sgn);
               if (sem.location < 128)
                  (sem.medium_precision && !np && asf32 == false &&
                          !feeds_int_conv(&li->def, 0)
                      ? mp
                      : hp)[sem.location] = true;
            }
         }
      }
      /* (a set is F16 when every varying in it is) */
      bool set16[SGX_MAX_SETS] = {0}, not16[SGX_MAX_SETS] = {0};
      /* (nof16iter: every varying iterated in F32, F16 math kept) */
      if (c->p16 && !sgx_debug(c, SGX_DBG_NO_F16_ITER)) {
         nir_foreach_shader_in_variable (var, s) {
            char names[8][64];
            unsigned l = var->data.location, n = var_names(var, names, 8);
            if (l < VARYING_SLOT_VAR0 || l >= 128 ||
                !frag_var_used(s, var))
               continue;
            for (unsigned i = 0; i < n; i++) {
               const struct sgx_varying *vy = find_varying(c->vary, names[i]);
               if (!vy)
                  continue;
               bool ok = mp[l] && !hp[l] && n == 1 && vy->rows == 1;
               for (unsigned r = 0; r < vy->rows && vy->set + r < SGX_MAX_SETS;
                    r++)
                  (ok ? set16 : not16)[vy->set + r] = true;
            }
         }
         /* (sgx_ov: whole numbers past F16's) */
         if (ov && ov->set < SGX_MAX_SETS)
            not16[ov->set] = true;
         for (unsigned set = 0; set < SGX_MAX_SETS; set++)
            set16[set] &= !not16[set];
      }
      /* (a set is flat when every varying in it is: the linker packs flat
       * ones apart) */
      bool flat[SGX_MAX_SETS] = {0}, smooth[SGX_MAX_SETS] = {0};
      nir_foreach_shader_in_variable (var, s) {
         char names[8][64];
         unsigned l = var->data.location, n = var_names(var, names, 8);
         if (l < VARYING_SLOT_VAR0 || l >= 128 ||
             !frag_var_used(s, var))
            continue;
         bool f = var->data.interpolation == INTERP_MODE_FLAT;
         for (unsigned i = 0; i < n; i++) {
            const struct sgx_varying *vy = find_varying(c->vary, names[i]);
            if (!vy)
               continue;
            for (unsigned r = 0; r < vy->rows && vy->set + r < SGX_MAX_SETS;
                 r++)
               (f ? flat : smooth)[vy->set + r] = true;
         }
      }
      if (ov && ov->set < SGX_MAX_SETS)
         smooth[ov->set] = true;
      /* gl_FragCoord first (list A iterator 14, F32),
       * then the sets in order; gl_PointCoord is set 0 */
      int pbase[SGX_MAX_SETS];
      unsigned pa = 0;
      bool fragcoord = false, pointcoord = false;
      nir_foreach_shader_in_variable (var, s) {
         if (!frag_var_used(s, var))
            continue;
         fragcoord |= var->data.location == VARYING_SLOT_POS;
         pointcoord |= var->data.location == VARYING_SLOT_PNTC;
      }
      if (fragcoord) {
         struct sgx_iter *it = &c->iters[c->n_iters++];
         it->set = SGX_ITER_FRAGCOORD - 1;
         it->comps = 4;
         it->pa = pa;
         for (unsigned j = 0; j < 4; j++)
            c->in_reg[VARYING_SLOT_POS * 4 + j] = pa + j;
         pa += 4;
      }
      for (unsigned set = 0; set < SGX_MAX_SETS; set++) {
         pbase[set] = -1;
         if (set == 0 && pointcoord && c->vary->point_size) {
            struct sgx_iter *it = &c->iters[c->n_iters++];
            it->set = 0;
            it->comps = 2;
            it->pa = pa;
            it->f16 = c->p16;
            it->pointcoord = true;
            for (unsigned j = 0; j < 2; j++)
               c->in_reg[VARYING_SLOT_PNTC * 4 + j] =
                  it->f16 ? (int)(SGX_IN_HALF | (2 * pa + j)) : (int)(pa + j);
            pa += it->f16 ? 1 : 2;
            continue;
         }
         /* one iteration per set, of every varying in it */
         unsigned comps = 0;
         for (unsigned v = 0; v < c->vary->n; v++) {
            const struct sgx_varying *vy = &c->vary->v[v];
            if (set >= vy->set && set < vy->set + vy->rows &&
                varying_used(s, vy))
               comps = MAX2(comps, vy->comp + vy->comps);
         }
         if (!comps)
            continue;
         struct sgx_iter *it = &c->iters[c->n_iters++];
         it->set = set;
         /* (the color source: four components packed BGRA8 in one
          * register) */
         it->color = c->vary->color && set == 0;
         it->comps = it->color ? 4 : MIN2(comps, 4);
         /* (USSE2: a whole number of pairs, the set laid out so in
          * sgx_compile; a DOUTI after an odd count lands a register early) */
         if (c->opts->usse2 && !it->color &&
             align(it->comps, SGX_USSE2_SET_COMPS_ALIGN) <= c->vary->set_comps[set])
            it->comps = align(it->comps, SGX_USSE2_SET_COMPS_ALIGN);
         it->pa = pa;
         it->f16 = set16[set] && !it->color;
         it->flat = flat[set] && !smooth[set];
         /* F16: in_reg holds SGX_IN_HALF | the half index */
         pbase[set] = it->color ? (int)(SGX_IN_U8 | 4 * pa)
                      : it->f16  ? (int)(SGX_IN_HALF | 2 * pa)
                                 : (int)pa;
         pa += it->color ? 1 : it->f16 ? (it->comps + 1) / 2 : it->comps;
      }
      c->n_pa_inputs = pa;
      nir_foreach_shader_in_variable (var, s)
         if (var->data.location >= VARYING_SLOT_VAR0 &&
             frag_var_used(s, var))
            if (!map_varying(c->in_reg, c->in_hi, var, c->vary, pbase,
                             o->native_integers))
               sgx_fail(c, "integer varying %s not split", var->name);
      if (ov && o->spill_k) {
         nir_foreach_shader_in_variable (var, s)
            if (var->data.location >= VARYING_SLOT_VAR0)
               map_spill(c, var);
         if (ov->set < SGX_MAX_SETS && pbase[ov->set] >= 0 &&
             !(pbase[ov->set] & (SGX_IN_HALF | SGX_IN_U8)))
            for (unsigned j = 0; j < 3; j++)
               c->in_reg[SGX_SPILL_OV_AT + j] = pbase[ov->set] + ov->comp + j;
      }
   }

   /* uniforms: constant numbers */
   unsigned next = ALIGN_POT(first_free(o, SGX_LAYOUT_UNIFORM), 4);
   nir_foreach_uniform_variable (var, s) {
      if (glsl_type_is_sampler(glsl_without_array(var->type)))
         continue; /* lower_tex_derefs */
      int k = place(o, SGX_LAYOUT_UNIFORM, var->name);
      if (k < 0) {
         /* an array or matrix pinned element by element: its base */
         char e0[80];
         snprintf(e0, sizeof e0, "%s[0]", var->name);
         k = place(o, SGX_LAYOUT_UNIFORM, e0);
      }
      if (k < 0) {
         k = next;
         next += ALIGN_POT(type_size_comps(var->type, false), 4);
      }
      var->data.driver_location = k;
   }
}

/* ior source s is x & mask with a constant mask: the iand and x's index */
static nir_alu_instr *
masked(nir_alu_instr *ior, unsigned s, uint32_t mask, unsigned *xi)
{
   nir_alu_instr *a = nir_src_as_alu(ior->src[s].src);
   if (!a || a->op != nir_op_iand)
      return NULL;
   for (unsigned j = 0; j < 2; j++) {
      nir_alu_src *m = &a->src[j];
      if (!nir_src_is_const(m->src))
         continue;
      bool all = true;
      for (unsigned k = 0; k < a->def.num_components; k++)
         all &= nir_src_comp_as_uint(m->src, m->swizzle[k]) == mask;
      if (all) {
         *xi = 1 - j;
         return a;
      }
   }
   return NULL;
}

/* the float x of ior source s = x & mask, in the ior's components */
static nir_def *
masked_x(nir_builder *b, nir_alu_instr *ior, unsigned s, nir_alu_instr *a,
         unsigned xi)
{
   unsigned sw[NIR_MAX_VEC_COMPONENTS];
   for (unsigned k = 0; k < ior->def.num_components; k++)
      sw[k] = a->src[xi].swizzle[ior->src[s].swizzle[k]];
   return nir_swizzle(b, a->src[xi].src.ssa, sw, ior->def.num_components);
}

/* copysign as the GLSL frontend builds it for a driver with integers
 * ((a & 0x7fffffff) | (b & 0x80000000), atan's result; 0x7fff / 0x8000 in
 * mediump): the float form
 * nir_copysign uses without them */
static bool
copysign_instr(nir_builder *b, nir_alu_instr *alu, void *data)
{
   unsigned bits = alu->def.bit_size;
   if (alu->op != nir_op_ior || (bits != 32 && bits != 16))
      return false;
   uint32_t sign = 1u << (bits - 1);
   for (unsigned s = 0; s < 2; s++) {
      unsigned mi, si;
      nir_alu_instr *m = masked(alu, s, sign - 1, &mi),
                    *g = masked(alu, 1 - s, sign, &si);
      if (!m || !g)
         continue;
      b->cursor = nir_before_instr(&alu->instr);
      nir_def *abs = nir_fabs(b, masked_x(b, alu, s, m, mi));
      nir_def *neg = nir_flt_imm(b, masked_x(b, alu, 1 - s, g, si), 0.0);
      nir_def_replace(&alu->def, nir_bcsel(b, neg, nir_fneg(b, abs), abs));
      return true;
   }
   return false;
}

/* A shift by a constant as the integer arithmetic nir_lower_int_to_float
 * takes (GLSL before 1.30 has no shifts: they come from the front end's
 * lowering, e.g. a division by a power of two as a shift of iabs): ishl a
 * multiply, ushr a division, ishr a division rounded down. */
static bool
lower_int_shift(nir_builder *b, nir_alu_instr *alu, void *data)
{
   if ((alu->op != nir_op_ishl && alu->op != nir_op_ushr &&
        alu->op != nir_op_ishr) ||
       alu->def.bit_size != 32 || !nir_src_is_const(alu->src[1].src))
      return false;
   unsigned n = nir_alu_src_as_uint(alu->src[1]) & 31;
   if (n > 23)
      return false; /* past F32's exact integers */
   b->cursor = nir_before_instr(&alu->instr);
   nir_def *x = nir_ssa_for_alu_src(b, alu, 0);
   nir_def *p = nir_imm_int(b, 1 << n), *r;
   if (alu->op == nir_op_ishl) {
      r = nir_imul(b, x, p);
   } else if (alu->op == nir_op_ushr) {
      r = nir_idiv(b, x, p);
   } else {
      /* (x + (x < 0 ? 1 - 2^n : 0)) / 2^n, truncated: floor(x / 2^n) */
      nir_def *adj = nir_bcsel(b, nir_ilt_imm(b, x, 0),
                               nir_imm_int(b, 1 - (1 << n)), nir_imm_int(b, 0));
      r = nir_idiv(b, nir_iadd(b, x, adj), p);
   }
   nir_def_replace(&alu->def, r);
   return true;
}

/* an integer op nir_lower_int_to_float has no float for (it asserts) */
static bool
int_to_float_takes(nir_op op)
{
   switch (op) {
   case nir_op_mov:
   case nir_op_vec2:
   case nir_op_vec3:
   case nir_op_vec4:
   case nir_op_bcsel:
   case nir_op_b2i32:
   case nir_op_i2f32:
   case nir_op_u2f32:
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
   default:
      return false;
   }
}

static bool
check_int_ops(struct sgx_ctx *c, nir_shader *s)
{
   nir_foreach_function_impl (impl, s) {
      nir_foreach_block (block, impl) {
         nir_foreach_instr (instr, block) {
            if (instr->type != nir_instr_type_alu)
               continue;
            nir_alu_instr *alu = nir_instr_as_alu(instr);
            nir_alu_type t = nir_op_infos[alu->op].output_type;
            if (alu->def.bit_size == 1 || int_to_float_takes(alu->op) ||
                (nir_alu_type_get_base_type(t) != nir_type_int &&
                 nir_alu_type_get_base_type(t) != nir_type_uint))
               continue;
            sgx_fail(c, "unsupported integer op %s",
                     nir_op_infos[alu->op].name);
            return false;
         }
      }
   }
   return true;
}

static bool
all_offsets(const nir_instr *instr, const void *data)
{
   return true;
}

/* texelFetch as an explicit-LOD read at the texel's center,
 * (i + 0.5) / max(size >> lod, 1): smp has no integer coordinates.  Its
 * offset already in the coordinate (lower_txf_offset) */
bool
sgx_txf_to_txl(nir_builder *b, nir_tex_instr *tex)
{
   if (tex->op != nir_texop_txf || tex->sampler_dim == GLSL_SAMPLER_DIM_BUF ||
       tex->sampler_dim == GLSL_SAMPLER_DIM_MS ||
       nir_tex_instr_src_index(tex, nir_tex_src_offset) >= 0)
      return false;
   b->cursor = nir_before_instr(&tex->instr);
   int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
   int li = nir_tex_instr_src_index(tex, nir_tex_src_lod);
   nir_def *coord = tex->src[ci].src.ssa;
   nir_def *lod = li >= 0 ? tex->src[li].src.ssa : nir_imm_int(b, 0);
   unsigned n = tex->coord_components - tex->is_array;
   nir_def *size = nir_channels(b, nir_get_texture_size(b, tex),
                                nir_component_mask(n));
   size = nir_umax(b, nir_ushr(b, size, lod), nir_imm_int(b, 1));
   nir_def *uv = nir_fmul(
      b, nir_fadd_imm(b, nir_i2f32(b, nir_channels(b, coord, nir_component_mask(n))),
                      0.5),
      nir_frcp(b, nir_u2f32(b, size)));
   if (tex->is_array) {
      /* (uv's components, then the layer) */
      nir_def *cc[4];
      for (unsigned k = 0; k < n; k++)
         cc[k] = nir_channel(b, uv, k);
      cc[n] = nir_i2f32(b, nir_channel(b, coord, n));
      uv = nir_vec(b, cc, n + 1);
   }
   nir_src_rewrite(&tex->src[ci].src, uv);
   if (li >= 0)
      nir_src_rewrite(&tex->src[li].src, nir_i2f32(b, lod));
   else
      nir_tex_instr_add_src(tex, nir_tex_src_lod, nir_imm_float(b, 0.0));
   tex->op = nir_texop_txl;
   tex->sampler_index = tex->texture_index;
   int ti = nir_tex_instr_src_index(tex, nir_tex_src_texture_deref);
   if (ti >= 0 && nir_tex_instr_src_index(tex, nir_tex_src_sampler_deref) < 0)
      nir_tex_instr_add_src(tex, nir_tex_src_sampler_deref,
                            tex->src[ti].src.ssa);
   tex->backend_flags |= SGX_TEX_FETCH;
   return true;
}

static bool
txf_to_txl_instr(nir_builder *b, nir_tex_instr *tex, void *data)
{
   return sgx_txf_to_txl(b, tex);
}

/* a texel of a tex_r32x4 / tex_r32x2 unit: N planes, each an R32 texture
 * (or cube map) of the texel's size, channel c in plane c. One read per
 * plane at the read's own coordinate and LOD, a cube's face chosen by the
 * sampler as for any cube, tagged with its plane (sgx_sample_info.plane);
 * the driver points each at its plane */
static bool
r32_instr(nir_builder *b, nir_tex_instr *tex, void *data)
{
   const struct sgx_compile_options *o = data;
   unsigned u = tex->texture_index;
   if (!o || u >= 32 || nir_tex_instr_is_query(tex) ||
       (tex->backend_flags & SGX_TEX_PLANAR) ||
       tex->sampler_dim == GLSL_SAMPLER_DIM_BUF ||
       tex->sampler_dim == GLSL_SAMPLER_DIM_MS ||
       (tex->op != nir_texop_tex && tex->op != nir_texop_txb &&
        tex->op != nir_texop_txl && tex->op != nir_texop_txd &&
        tex->op != nir_texop_txf))
      return false;
   bool s16 = o->tex_srgb16 >> u & 1;
   unsigned n = o->tex_r32x4 >> u & 1   ? 4
                : o->tex_r32x2 >> u & 1 ? 2
                : s16                   ? 2
                                        : 0;
   if (!n)
      return false;
   b->cursor = nir_before_instr(&tex->instr);
   /* (a dependent read has no projection: the divide here) */
   int pi = nir_tex_instr_src_index(tex, nir_tex_src_projector);
   if (pi >= 0) {
      int ci = nir_tex_instr_src_index(tex, nir_tex_src_coord);
      nir_def *q = nir_frcp(b, tex->src[pi].src.ssa);
      nir_src_rewrite(&tex->src[ci].src, nir_fmul(b, tex->src[ci].src.ssa, q));
      nir_tex_instr_remove_src(tex, pi);
   }
   unsigned bits = tex->def.bit_size;
   nir_def *res[4];
   /* a decoded sRGB copy's plane k: channels 2k and 2k + 1, as F32 (the
    * compiler unpacks the two halves, emit_texel); a 16-bit norm copy's the
    * same, one plane for R16 and RG16 (B 0, A 1), snorm clamped to -1 */
   if (s16) {
      bool one = o->tex_n16_one >> u & 1, sn = o->tex_n16_snorm >> u & 1;

      for (unsigned k = 0; k < 2; k++) {
         if (one && k) {
            res[2] = nir_imm_floatN_t(b, 0.0, bits);
            res[3] = nir_imm_floatN_t(b, 1.0, bits);
            break;
         }
         nir_tex_instr *t =
            nir_instr_as_tex(nir_instr_clone(b->shader, &tex->instr));
         t->backend_flags |= SGX_TEX_PLANAR | k << SGX_TEX_PLANE_SHIFT;
         t->def.bit_size = 32;
         t->dest_type = nir_type_float32;
         nir_builder_instr_insert(b, &t->instr);
         for (unsigned i = 0; i < 2; i++) {
            nir_def *c = nir_channel(b, &t->def, i);

            if (sn)
               c = nir_fmax(b, c, nir_imm_float(b, -1.0f));
            res[2 * k + i] = nir_f2fN(b, c, bits);
         }
      }
      nir_def_replace(&tex->def, nir_vec(b, res, tex->def.num_components));
      return true;
   }
   for (unsigned k = 0; k < 4; k++) {
      if (k < n) {
         nir_tex_instr *t =
            nir_instr_as_tex(nir_instr_clone(b->shader, &tex->instr));
         t->backend_flags |= SGX_TEX_PLANAR | k << SGX_TEX_PLANE_SHIFT;
         nir_builder_instr_insert(b, &t->instr);
         res[k] = nir_channel(b, &t->def, 0);
      } else if (k < 3) {
         res[k] = nir_imm_intN_t(b, 0, bits);
      } else {
         res[k] = nir_alu_type_get_base_type(tex->dest_type) == nir_type_float
                     ? nir_imm_floatN_t(b, 1, bits)
                     : nir_imm_intN_t(b, 1, bits);
      }
   }
   nir_def_replace(&tex->def, nir_vec(b, res, tex->def.num_components));
   return true;
}

/* A gradient sample smp takes as it is (LOD mode 3, the gradients in four
 * registers, ISA.md "LOD mode"): a 2D one in a fragment shader.  The others
 * become an explicit LOD (nir_lower_tex's lower_gradient), a vertex
 * shader's too (data: the stage is a vertex one). */
bool
sgx_txd_lowered(const nir_tex_instr *tex, const void *data)
{
   bool vertex = data && *(const bool *)data;

   return vertex || tex->sampler_dim != GLSL_SAMPLER_DIM_2D || tex->is_array ||
          tex->is_shadow;
}

/* A projected sample with an offset: divided by its projector first, as
 * nir_lower_tex's lower_offset adds the offset to the coordinate it is
 * given, and the projector would then divide the offset too */
static bool
project_offset_instr(nir_builder *b, nir_tex_instr *tex, void *data)
{
   if (nir_tex_instr_src_index(tex, nir_tex_src_offset) < 0 ||
       nir_tex_instr_src_index(tex, nir_tex_src_projector) < 0)
      return false;
   b->cursor = nir_before_instr(&tex->instr);
   nir_def *inv = nir_frcp(b, nir_steal_tex_src(tex, nir_tex_src_projector));

   for (unsigned i = 0; i < tex->num_srcs; i++) {
      if (tex->src[i].src_type == nir_tex_src_coord ||
          tex->src[i].src_type == nir_tex_src_comparator)
         nir_src_rewrite(&tex->src[i].src,
                         nir_fmul(b, tex->src[i].src.ssa, inv));
   }
   return true;
}

bool
sgx_lower_tex(nir_shader *s, const struct sgx_compile_options *opts)
{
   /* (a vertex program's gradient samples: see sgx_txd_lowered; the SGX544's smp has no gradient
    * form known) */
   bool vertex = s->info.stage == MESA_SHADER_VERTEX || (opts && opts->usse2);
   nir_lower_tex_options to = {
      .lower_txd_cb = sgx_txd_lowered,
      .lower_txd_data = &vertex,
      .lower_txd_clamp = true,
      .lower_txf_offset = true,
      .lower_rect_offset = true,
      .lower_rect = true,
      .lower_1d = true,
      /* (a projective read divides its coordinate first: a computed one, a dependent read on the
       * SGX544) */
      .lower_txp = opts && opts->usse2 ? ~0u : 0,
      .lower_offset_filter = all_offsets,
   };
   bool progress = false;
   NIR_PASS(progress, s, nir_shader_tex_pass, project_offset_instr,
               nir_metadata_control_flow, NULL);
   NIR_PASS(progress, s, nir_lower_tex, &to);
   NIR_PASS(progress, s, nir_shader_tex_pass, r32_instr,
            nir_metadata_control_flow, (void *)opts);
   NIR_PASS(progress, s, nir_shader_tex_pass, txf_to_txl_instr,
            nir_metadata_control_flow, NULL);
   return progress;
}

/* src i of alu is the constant k in every component it reads */
static bool
alu_src_is_k(nir_alu_instr *alu, unsigned i, int64_t k)
{
   if (!nir_src_is_const(alu->src[i].src))
      return false;
   for (unsigned c = 0; c < alu->def.num_components; c++)
      if (nir_src_comp_as_int(alu->src[i].src, alu->src[i].swizzle[c]) != k)
         return false;
   return true;
}

/* x == ±inf and x != ±inf (GLSL's isinf is abs(x) == inf): an integer
 * compare of the bits.  The float compare is a test of a - b, and
 * inf - inf is NaN, so it never finds an infinity equal.  For the same
 * reason x != x (isnan) is true of an infinity: a NaN's magnitude bits are
 * above inf's */
static bool
inf_cmp_instr(nir_builder *b, nir_alu_instr *alu, void *data)
{
   if ((alu->op != nir_op_feq && alu->op != nir_op_fneu) ||
       nir_src_bit_size(alu->src[0].src) != 32)
      return false;
   if (nir_alu_srcs_equal(alu, alu, 0, 1)) {
      b->cursor = nir_before_instr(&alu->instr);
      nir_def *mag = nir_iand_imm(b, nir_ssa_for_alu_src(b, alu, 0),
                                  0x7fffffff);
      nir_def *inf = nir_imm_int(b, 0x7f800000);
      nir_def_replace(&alu->def, alu->op == nir_op_fneu ? nir_ult(b, inf, mag)
                                                        : nir_uge(b, inf, mag));
      return true;
   }
   for (unsigned i = 0; i < 2; i++) {
      if (!nir_src_is_const(alu->src[i].src))
         continue;
      bool inf = true;
      for (unsigned c = 0; c < alu->def.num_components; c++)
         inf &= isinf(nir_src_comp_as_float(alu->src[i].src,
                                            alu->src[i].swizzle[c]));
      if (!inf)
         continue;
      b->cursor = nir_before_instr(&alu->instr);
      nir_def *x = nir_ssa_for_alu_src(b, alu, 1 - i);
      nir_def *k = nir_ssa_for_alu_src(b, alu, i);
      nir_def_replace(&alu->def, alu->op == nir_op_feq ? nir_ieq(b, x, k)
                                                       : nir_ine(b, x, k));
      return true;
   }
   return false;
}

/* imin(imax(x, -1), 1) (lower_isign's, for the float path) back to isign:
 * the integer units' isign is two movc */
static bool
isign_clamp_instr(nir_builder *b, nir_alu_instr *alu, void *data)
{
   nir_op in_op;
   int64_t ko, ki;
   if (alu->op == nir_op_imin) {
      in_op = nir_op_imax, ko = 1, ki = -1;
   } else if (alu->op == nir_op_imax) {
      in_op = nir_op_imin, ko = -1, ki = 1;
   } else {
      return false;
   }
   for (unsigned o = 0; o < 2; o++) {
      if (!alu_src_is_k(alu, 1 - o, ko))
         continue;
      nir_alu_instr *in = nir_def_as_alu_or_null(alu->src[o].src.ssa);
      if (!in || in->op != in_op ||
          in->def.num_components != alu->def.num_components)
         continue;
      bool ident = true;
      for (unsigned c = 0; c < alu->def.num_components; c++)
         ident &= alu->src[o].swizzle[c] == c;
      if (!ident)
         continue;
      for (unsigned i = 0; i < 2; i++) {
         if (!alu_src_is_k(in, 1 - i, ki))
            continue;
         b->cursor = nir_before_instr(&alu->instr);
         nir_def_replace(&alu->def, nir_isign(b, nir_ssa_for_alu_src(b, in, i)));
         return true;
      }
   }
   return false;
}

/* the w varying of SGX_NOPERSPECTIVE_W at a free slot, when the stage has a
 * noperspective varying */
static nir_variable *
add_noperspective_w(nir_shader *s)
{
   bool vs = s->info.stage == MESA_SHADER_VERTEX;
   if (s->info.stage != MESA_SHADER_FRAGMENT && !vs)
      return NULL;
   nir_variable_mode mode = vs ? nir_var_shader_out : nir_var_shader_in;
   bool any = false;
   uint64_t used = 0;
   nir_foreach_variable_with_modes (var, s, mode) {
      if (var->data.location < VARYING_SLOT_VAR0)
         continue;
      any |= var->data.interpolation == INTERP_MODE_NOPERSPECTIVE;
      unsigned n = glsl_count_vec4_slots(var->type, false, false);
      for (unsigned r = 0; r < n; r++)
         used |= BITFIELD64_BIT((var->data.location - VARYING_SLOT_VAR0 + r) & 63);
   }
   if (!any || used == ~0ull)
      return NULL;
   nir_variable *w =
      nir_variable_create(s, mode, glsl_float_type(), SGX_NOPERSPECTIVE_W);
   w->data.location = VARYING_SLOT_VAR0 + ffsll(~used) - 1;
   w->data.interpolation = INTERP_MODE_SMOOTH;
   w->data.precision = GLSL_PRECISION_HIGH;
   return w;
}

static bool
noperspective_slot(nir_shader *s, nir_variable_mode mode, unsigned loc)
{
   nir_foreach_variable_with_modes (var, s, mode) {
      unsigned n = glsl_count_vec4_slots(var->type, false, false);
      if (var->data.interpolation == INTERP_MODE_NOPERSPECTIVE &&
          var->data.location >= VARYING_SLOT_VAR0 &&
          loc >= (unsigned)var->data.location && loc < var->data.location + n)
         return true;
   }
   return false;
}

/* noperspective (SGX_NOPERSPECTIVE_W) on lowered I/O. The vertex shader's
 * noperspective outputs and gl_Position.w go through temporaries, stored
 * at the end of the program; the fragment shader's loads are divided by w */
static bool
lower_noperspective(nir_shader *s, nir_variable *wv)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(s);
   nir_builder b = nir_builder_at(nir_before_impl(impl));
   bool progress = false;
   if (s->info.stage == MESA_SHADER_FRAGMENT) {
      nir_foreach_block (blk, impl) {
         nir_foreach_instr_safe (instr, blk) {
            if (instr->type != nir_instr_type_intrinsic)
               continue;
            nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
            bool interp = in->intrinsic == nir_intrinsic_load_interpolated_input;
            if ((!interp && in->intrinsic != nir_intrinsic_load_input) ||
                !nir_src_is_const(in->src[interp]))
               continue;
            unsigned loc = nir_intrinsic_io_semantics(in).location +
                           nir_src_as_uint(in->src[interp]);
            nir_intrinsic_instr *bary =
               interp ? nir_src_as_intrinsic(in->src[0]) : NULL;
            if (!noperspective_slot(s, nir_var_shader_in, loc) &&
                !(bary && nir_intrinsic_has_interp_mode(bary) &&
                  nir_intrinsic_interp_mode(bary) == INTERP_MODE_NOPERSPECTIVE))
               continue;
            b.cursor = nir_before_instr(instr);
            nir_def *w =
               interp ? nir_load_interpolated_input(
                           &b, 1, 32, in->src[0].ssa, nir_imm_int(&b, 0),
                           .base = wv->data.driver_location, .component = 0,
                           .dest_type = nir_type_float32,
                           .io_semantics.location = wv->data.location,
                           .io_semantics.num_slots = 1)
                      : nir_load_input(
                           &b, 1, 32, nir_imm_int(&b, 0),
                           .base = wv->data.driver_location, .component = 0,
                           .dest_type = nir_type_float32,
                           .io_semantics.location = wv->data.location,
                           .io_semantics.num_slots = 1);
            b.cursor = nir_after_instr(instr);
            nir_def *r = nir_frcp(&b, w);
            if (in->def.bit_size == 16)
               r = nir_f2f16(&b, r);
            nir_def *q = nir_fmul(&b, &in->def, r);
            nir_def_rewrite_uses_after(&in->def, q);
            progress = true;
         }
      }
      return progress;
   }

   nir_variable *wt = nir_local_variable_create(impl, glsl_float_type(), "w");
   nir_variable *tv[32] = {0};
   nir_intrinsic_instr *tmpl[32] = {0};
   unsigned mask[32] = {0};
   nir_store_var(&b, wt, nir_imm_float(&b, 1.0), 1);
   nir_foreach_block (blk, impl) {
      nir_foreach_instr_safe (instr, blk) {
         if (instr->type != nir_instr_type_intrinsic)
            continue;
         nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
         if (in->intrinsic != nir_intrinsic_store_output ||
             !nir_src_is_const(in->src[1]))
            continue;
         unsigned loc = nir_intrinsic_io_semantics(in).location +
                        nir_src_as_uint(in->src[1]);
         unsigned comp = nir_intrinsic_component(in);
         unsigned wm = nir_intrinsic_write_mask(in) << comp;
         nir_def *v = in->src[0].ssa;
         b.cursor = nir_before_instr(instr);
         if (loc == VARYING_SLOT_POS) {
            if (wm & 8)
               nir_store_var(&b, wt, nir_channel(&b, v, 3 - comp), 1);
            continue;
         }
         if (loc < VARYING_SLOT_VAR0 || loc >= VARYING_SLOT_VAR0 + 32 ||
             !noperspective_slot(s, nir_var_shader_out, loc) || v->bit_size != 32)
            continue;
         unsigned i = loc - VARYING_SLOT_VAR0;
         if (!tv[i]) {
            tv[i] = nir_local_variable_create(impl, glsl_vec4_type(), "np");
            tmpl[i] = in;
         }
         nir_def *ch[4];
         for (unsigned k = 0; k < 4; k++)
            ch[k] = k >= comp && k - comp < v->num_components
                       ? nir_channel(&b, v, k - comp)
                       : nir_undef(&b, 1, 32);
         nir_store_var(&b, tv[i], nir_vec(&b, ch, 4), wm);
         mask[i] |= wm;
         if (tmpl[i] != in)
            nir_instr_remove(instr);
         progress = true;
      }
   }
   if (!progress)
      return false;
   b.cursor = nir_after_impl(impl);
   nir_def *w = nir_load_var(&b, wt);
   for (unsigned i = 0; i < 32; i++) {
      if (!tv[i])
         continue;
      nir_io_semantics sem = nir_intrinsic_io_semantics(tmpl[i]);
      sem.location = VARYING_SLOT_VAR0 + i;
      sem.num_slots = 1;
      nir_store_output(&b, nir_fmul(&b, nir_load_var(&b, tv[i]), w),
                       nir_imm_int(&b, 0), .base = nir_intrinsic_base(tmpl[i]),
                       .component = 0, .write_mask = mask[i],
                       .src_type = nir_type_float32, .io_semantics = sem);
      nir_instr_remove(&tmpl[i]->instr);
   }
   nir_store_output(&b, w, nir_imm_int(&b, 0), .base = wv->data.driver_location,
                    .component = 0, .write_mask = 1,
                    .src_type = nir_type_float32,
                    .io_semantics.location = wv->data.location,
                    .io_semantics.num_slots = 1);
   return true;
}

/* A core without fsqrt or the three-source clamp (the SGX530, ISA.md
 * "SGX530"): sqrt(x) = rcp(rsq(x)) (0 -> rcp(inf) = 0), fsat(x) =
 * min(max(x, 0), 1).
 * After the last algebraic pass, which would fold the clamp back. A
 * negative sqrt input is undefined in GLSL ES; clamping it to 0 makes
 * rcp(rsq(x)) 0 there, not NaN, so a guarded sqrt whose result is thrown
 * away (refract's k < 0 arm) stays finite for anything that combines both
 * arms arithmetically. An fsqrt whose input is known not to be negative
 * (dot(v, v) under length, normalize and distance; x * x) keeps no fmax:
 * data's set is the one find_nonneg_sqrts made. */
struct lower_sqrt_sat_data {
   const struct sgx_core *core;
   bool all; /* both, whatever the core (USSE2) */
   struct set *nonneg;
};

static bool
lower_sqrt_sat_instr(nir_builder *b, nir_alu_instr *alu, void *data)
{
   const struct lower_sqrt_sat_data *d = data;

   if (!(alu->op == nir_op_fsqrt && (d->all || !d->core->fsqrt)) &&
       !(alu->op == nir_op_fsat && (d->all || !d->core->fminmax3)))
      return false;
   b->cursor = nir_before_instr(&alu->instr);
   nir_def *x = nir_ssa_for_alu_src(b, alu, 0);
   const struct set *nonneg = d->nonneg;
   nir_def *r = alu->op == nir_op_fsqrt
                   ? nir_frcp(b, nir_frsq(b, _mesa_set_search(nonneg, alu)
                                               ? x
                                               : nir_fmax(b, x, nir_imm_floatN_t(b, 0.0, x->bit_size))))
                   : nir_fmin(b, nir_fmax(b, x, nir_imm_floatN_t(b, 0.0, x->bit_size)),
                              nir_imm_floatN_t(b, 1.0, x->bit_size));
   nir_def_replace(&alu->def, r);
   return true;
}

/* The SGX545 drops a whole 1-pixel line whose minor axis is within half a
 * pixel of the target's left or top edge (window x or y in [0, 0.5), the
 * hardware's frame): its band would cross 0, and the right and bottom edges,
 * diagonals and a line running past an edge lengthwise draw (sgx_lineprobe on
 * a CE5300 board; glcts KHR-GL30 transform_feedback.capture_vertex_* lose
 * their bottom and left lines at 1/16).  Every point of such a line is in
 * row or column 0, so a window coordinate in [0, 0.5] moves to 0.5: the
 * line stays in its row or column, now drawn.  This is the form for a
 * vertex alone, the driver's copy_line_inputs knowing the line's other end
 * where the program allows: a vertex can't tell whether its coordinate in
 * the strip is the line's minor one, and a major one moved shortens the line
 * by up to half a pixel.  A sloped line from the strip moves at most half a
 * pixel near that end, within GL's allowance for other line rules (each
 * fragment within 1, the count within 1: sgx_lineprobe M, 200 lines).  k:
 * the NDC of window 0 and 0.5 for x, then y, floats (sgx_draw.c
 * fill_consts); a coordinate between them, w > 0, goes to the second, in
 * clip space.  Only line draws compile it, and a capture stores the
 * program's own position (sgx_draw.c splits the draw). */
static bool
lower_line_clamp(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   unsigned k = *(const unsigned *)data;
   nir_def *p, *c[4];

   if (in->intrinsic != nir_intrinsic_store_output ||
       nir_intrinsic_io_semantics(in).location != VARYING_SLOT_POS ||
       nir_intrinsic_write_mask(in) != 0xf ||
       in->src[0].ssa->num_components != 4)
      return false;
   p = in->src[0].ssa;
   b->cursor = nir_before_instr(&in->instr);
   for (unsigned i = 0; i < 4; i++)
      c[i] = nir_channel(b, p, i);
   nir_def *front = nir_flt(b, nir_imm_float(b, 0.0f), c[3]);
   nir_def *in_strip[2], *hi[2];
   for (unsigned a = 0; a < 2; a++) {
      nir_def *kk[2];

      for (unsigned i = 0; i < 2; i++)
         kk[i] = nir_load_uniform(b, 1, 32, nir_imm_int(b, 0), .base = k + 2 * a + i,
                                  .range = 1, .dest_type = nir_type_float32);
      nir_def *lo = nir_fmul(b, kk[0], c[3]);
      hi[a] = nir_fmul(b, kk[1], c[3]);
      /* between them, either way round (a flipped y), ends included: at hi
       * the move changes nothing */
      in_strip[a] = nir_fge(b, nir_fmul(b, nir_fsub(b, c[a], lo), nir_fsub(b, hi[a], c[a])),
                            nir_imm_float(b, 0.0f));
   }
   /* Not in the corner, in both strips: a diagonal from there draws (glcts
    * KHR-GL30.clip_distance.functional's, from window 0,0, lit every pixel
    * as drawn and lost its first moved to 0.5,0.5), and a vertex can't tell
    * it from a line of another slope, which stays lost as before */
   front = nir_iand(b, front, nir_inot(b, nir_iand(b, in_strip[0], in_strip[1])));
   for (unsigned a = 0; a < 2; a++)
      c[a] = nir_bcsel(b, nir_iand(b, in_strip[a], front), hi[a], c[a]);
   nir_src_rewrite(&in->src[0], nir_vec(b, c, 4));
   return true;
}

/* The fsqrts of one impl whose input the range analysis shows is never
 * negative (lower_sqrt_sat_instr then leaves out their fmax): run before any of them
 * is lowered, so the analysis sees the program as it was. NaN is allowed, as
 * in nir_opt_algebraic's is_not_negative: GLSL ES leaves sqrt of NaN
 * undefined. */
static void
find_nonneg_sqrts(nir_function_impl *impl, struct set *nonneg)
{
   nir_fp_analysis_state fp = nir_create_fp_analysis_state(impl);

   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         if (instr->type != nir_instr_type_alu)
            continue;
         nir_alu_instr *alu = nir_instr_as_alu(instr);
         if (alu->op == nir_op_fsqrt &&
             !(nir_analyze_fp_class(&fp, alu->src[0].src.ssa) & FP_CLASS_ANY_NEG))
            _mesa_set_add(nonneg, alu);
      }
   }
   nir_free_fp_analysis_state(&fp);
}

static bool
lower_sqrt_sat(nir_shader *s, const struct sgx_core *core, bool all)
{
   struct lower_sqrt_sat_data d = {core, all, _mesa_pointer_set_create(NULL)};

   nir_foreach_function_impl(impl, s)
      find_nonneg_sqrts(impl, d.nonneg);
   bool progress = nir_shader_alu_pass(s, lower_sqrt_sat_instr,
                                       nir_metadata_control_flow, &d);
   _mesa_set_destroy(d.nonneg, NULL);
   return progress;
}

/* The magnitude that makes a float's sign a clamp's whole range: any x with
 * |x| >= 1 times it is past +-1 (an overflow to infinity clamps as well) */
#define USSE2_TRUNC_SIGN_SCALE 0x1p64f

/* ftrunc for USSE2, which has no select to pick floor(x) or -floor(-x) by
 * sign (the page, "0x05: select": its value operands are not known).
 * nir_lower_int_to_float makes it of every float -> int conversion and of
 * every integer division. trunc(x) = floor(|x|) * s, with s the sign of x as
 * a clamp: fmin(fmax(x * 2^64, -1), 1). For |x| < 1 the floor is 0 whatever
 * s is, so the product is a zero. */
static bool
usse2_ftrunc_instr(nir_builder *b, nir_alu_instr *alu, void *data)
{
   if (alu->op != nir_op_ftrunc || alu->def.bit_size != 32)
      return false;
   b->cursor = nir_before_instr(&alu->instr);
   nir_def *x = nir_ssa_for_alu_src(b, alu, 0);
   nir_def *mag = nir_ffloor(b, nir_fabs(b, x));
   nir_def *s = nir_fmin(b, nir_fmax(b, nir_fmul_imm(b, x, USSE2_TRUNC_SIGN_SCALE),
                                     nir_imm_float(b, -1.0f)),
                         nir_imm_float(b, 1.0f));
   nir_def_replace(&alu->def, nir_fmul(b, mag, s));
   return true;
}

/* a float boolean's two values (the testmask writes exactly these) */
#define USSE2_BOOL_TRUE_F  1.0f
#define USSE2_BOOL_FALSE_F 0.0f

/* USSE2: a select on a float boolean as arithmetic, c * a + (1 - c) * b, with
 * c made exactly 1.0 or 0.0 first (sne against zero: the testmask's 1.0 /
 * 0.0, usse2-isa.md). It is exact for finite a and b: c = 1 gives a + 0 * b,
 * c = 0 gives 0 * a + b; an infinite arm is clamped (usse2_finite_arm), and a
 * NaN leaks into the other. The backend has no select yet (the class 0x05 and 0x07 selects' writes are
 * not decoded, usse2-isa.md). */
/* a float boolean the backend already makes exactly 1.0 or 0.0: a
 * comparison's result (testmask) */
static bool
usse2_bool_exact(nir_def *d)
{
   nir_instr *i = nir_def_instr(d);

   if (i->type != nir_instr_type_alu)
      return false;
   switch (nir_instr_as_alu(i)->op) {
   case nir_op_feq:
   case nir_op_fneu:
   case nir_op_flt:
   case nir_op_fge:
   case nir_op_slt:
   case nir_op_sge:
   case nir_op_seq:
   case nir_op_sne:
      return true;
   default:
      return false;
   }
}

/* fabs(fneg(x)) and fabs(fabs(x)) are fabs(x): the truncation's fabs lands on a converted
 * boolean's fneg after the last algebraic pass, and the backend reads one modifier on a source,
 * not a modifier of a modifier */
static bool
usse2_abs_of_mod_instr(nir_builder *b, nir_alu_instr *alu, void *data)
{
   if (alu->op != nir_op_fabs)
      return false;
   nir_instr *i = nir_def_instr(alu->src[0].src.ssa);
   if (i->type != nir_instr_type_alu ||
       (nir_instr_as_alu(i)->op != nir_op_fneg && nir_instr_as_alu(i)->op != nir_op_fabs))
      return false;
   nir_alu_instr *in = nir_instr_as_alu(i);
   b->cursor = nir_before_instr(&alu->instr);
   nir_def *x = nir_ssa_for_alu_src(b, in, 0);
   unsigned swiz[NIR_MAX_VEC_COMPONENTS];
   for (unsigned k = 0; k < alu->def.num_components; k++)
      swiz[k] = alu->src[0].swizzle[k];
   nir_def_replace(&alu->def, nir_fabs(b, nir_swizzle(b, x, swiz, alu->def.num_components)));
   return true;
}

/* how far back usse2_may_be_inf() looks */
#define USSE2_INF_DEPTH 6u

/* whether a value may be infinite because a reciprocal, a reciprocal square root or a logarithm
 * of 0.0 went into it. (A reciprocal of one of those is 0, and so is the exponential of the
 * logarithm's: pow(0.0, y).) */
static bool
usse2_may_be_inf(nir_def *d, unsigned depth)
{
   nir_instr *i = nir_def_instr(d);

   if (!depth || i->type != nir_instr_type_alu)
      return false;
   nir_alu_instr *a = nir_instr_as_alu(i);
   switch (a->op) {
   case nir_op_frcp:
   case nir_op_frsq:
   case nir_op_flog2:
      return !nir_src_is_const(a->src[0].src) &&
             !(a->op == nir_op_frcp && usse2_may_be_inf(a->src[0].src.ssa, 1));
   case nir_op_mov:
   case nir_op_vec2:
   case nir_op_vec3:
   case nir_op_vec4:
   case nir_op_fneg:
   case nir_op_fabs:
   case nir_op_fadd:
   case nir_op_fsub:
   case nir_op_fmul:
   case nir_op_ffma:
   case nir_op_fmad:
   case nir_op_fmin:
   case nir_op_fmax:
      for (unsigned k = 0; k < nir_op_infos[a->op].num_inputs; k++)
         if (usse2_may_be_inf(a->src[k].src.ssa, depth - 1))
            return true;
      return false;
   default:
      return false;
   }
}

/* an arm of the arithmetic select, held to the largest finite values when it may be infinite:
 * 0.0 times an infinity is NaN, so atan(0.0), a select between x and 1 / x, was NaN */
static nir_def *
usse2_finite_arm(nir_builder *b, nir_def *v)
{
   if (!usse2_may_be_inf(v, USSE2_INF_DEPTH))
      return v;
   return nir_fmin(b, nir_fmax(b, v, nir_imm_float(b, -FLT_MAX)), nir_imm_float(b, FLT_MAX));
}

static bool
usse2_fcsel_instr(nir_builder *b, nir_alu_instr *alu, void *data)
{
   if (alu->op != nir_op_fcsel || alu->def.bit_size != 32)
      return false;
   b->cursor = nir_before_instr(&alu->instr);
   /* one condition for every component (a scalar test broadcast over a
    * vector select): the test and its complement are a scalar each, read
    * with a broadcast swizzle, not a vector of copies (an arm of three took
    * four registers for each) */
   bool same = true;
   for (unsigned k = 1; k < alu->def.num_components; k++)
      same &= alu->src[0].swizzle[k] == alu->src[0].swizzle[0];
   nir_def *c0 = same ? nir_channel(b, alu->src[0].src.ssa, alu->src[0].swizzle[0])
                      : nir_ssa_for_alu_src(b, alu, 0);
   nir_def *c = usse2_bool_exact(alu->src[0].src.ssa)
                   ? c0
                   : nir_sne(b, c0, nir_imm_float(b, USSE2_BOOL_FALSE_F));
   nir_def *x = usse2_finite_arm(b, nir_ssa_for_alu_src(b, alu, 1));
   nir_def *y = usse2_finite_arm(b, nir_ssa_for_alu_src(b, alu, 2));
   nir_def *rest = nir_fmul(b, nir_fsub(b, nir_imm_float(b, USSE2_BOOL_TRUE_F), c), y);
   nir_def_replace(&alu->def, nir_ffma(b, c, x, rest));
   return true;
}

/* The constant term of the polygon offset, added after the divide by w (GL
 * 2.0 §3.5.4): the ISP adds units * r to z before its own divide by w, so a
 * pixel got units * r / w — nothing at w = 1 for one unit, thousands of
 * pixels at w = 1.5 (measured on the SGX545, g2cprobe polyw2).  The program
 * adds 2*units*r*w to z instead, units*r of window depth whatever the w
 * (dEQP-GLES2 functional.polygon_offset.*_displacement_with_units).  k, twice
 * the draw's units*r, is a constant the driver fills (opts.poly_offset,
 * sgx_draw.c fill_consts); the slope-scaled term stays the ISP's. */
static bool
lower_poly_offset(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   unsigned k = *(const unsigned *)data;
   nir_def *p;

   if (in->intrinsic != nir_intrinsic_store_output ||
       nir_intrinsic_io_semantics(in).location != VARYING_SLOT_POS ||
       !(nir_intrinsic_write_mask(in) & 0x4) ||
       in->src[0].ssa->num_components != 4)
      return false;
   p = in->src[0].ssa;
   b->cursor = nir_before_instr(&in->instr);
   nir_def *u = nir_load_uniform(b, 1, 32, nir_imm_int(b, 0), .base = k,
                                 .range = 1, .dest_type = nir_type_float32);
   nir_def *w = nir_channel(b, p, 3);
   nir_def *z0 = nir_channel(b, p, 2);
   nir_def *z = nir_fadd(b, z0, nir_fmul(b, u, w));

   /* The offset's result is clamped to the depth range (GL 2.0 §3.5.4, after
    * the offset the depth is clamped to [0, 1]): in clip space that is the
    * clip volume's z, [-w, w].  Without it a primitive on the near or far
    * plane, offset to z = w + units*r*w, leaves the clip volume and the TA
    * throws the whole primitive away, where GL clamps the fragment's depth
    * and draws it (dEQP polygon_offset.*_result_depth_clamp: a quad on the
    * far plane, 40000 px with no offset, 0 with 8 units before this).  A
    * vertex already outside keeps its z: GL clips such a primitive before
    * the offset, and the clamp must not drag it back into the volume. */
   nir_def *inside = nir_fge(b, w, nir_fabs(b, z0));
   nir_def *clamped = nir_fmin(b, nir_fmax(b, z, nir_fneg(b, w)), w);

   z = nir_bcsel(b, inside, clamped, z);

   nir_src_rewrite(&in->src[0],
                   nir_vec4(b, nir_channel(b, p, 0), nir_channel(b, p, 1), z,
                            w));
   return true;
}

/* A uniform block load at an offset in a register reads the array it
 * indexes, which NIR gives as range_base and range: the offset is clamped to
 * its last element (umin, so a negative index clamps too).  A read past the
 * array would leave the draw's copy of the block, sized to the bound range
 * (sgxws ubo_copy), and could reach an unmapped page; a pixel that has left
 * a loop quad_loops runs on keeps stepping its index (#279).  A load that
 * stays in its range (clamped, or at a constant offset inside it) can then
 * be read by every pixel: it is marked speculatable, so an if around it is
 * flattened rather than kept as a branch, which follows one pixel of the
 * quad (ISA.md, "A divergent branch") */
static bool
clamp_ubo_instr(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   if (in->intrinsic != nir_intrinsic_load_ubo ||
       nir_intrinsic_range(in) == ~0u)
      return false;
   unsigned bytes = in->def.num_components * in->def.bit_size / 8;
   unsigned end = nir_intrinsic_range_base(in) + nir_intrinsic_range(in);

   if (end < bytes)
      return false;
   if (nir_src_is_const(in->src[1])) {
      if (nir_src_as_uint(in->src[1]) > end - bytes)
         return false;
   } else {
      b->cursor = nir_before_instr(&in->instr);
      nir_src_rewrite(&in->src[1],
                      nir_umin(b, in->src[1].ssa,
                               nir_imm_intN_t(b, end - bytes,
                                              in->src[1].ssa->bit_size)));
   }
   nir_intrinsic_set_access(in, nir_intrinsic_access(in) | ACCESS_CAN_SPECULATE);
   return true;
}

/* an undef a phi takes: a loop-carried value with no value before its loop */
static bool
undef_feeds_phi(nir_undef_instr *u)
{
   nir_foreach_use (src, &u->def)
      if (nir_src_use_instr(src)->type == nir_instr_type_phi)
         return true;
   return false;
}

/* USSE2: a uniform read at an index known only at run time (u[i], s[i].m, m[i] of a matrix, and
 * a constant array GLSL moved into uniforms): one read of each element of the range and a chain
 * of selects on the index, the last element for an index past the end. The program's uniforms
 * are immediates patched into its words (specpatch), not sa registers, so the indexed sa operand
 * (usse2-isa.md "Indexed addressing") has nothing to index yet: an interim until uniforms live in
 * sa or memory. SGX_COMPILER_DEBUG2=nouladder leaves the read to the backend (which refuses it) */
#define USSE2_UNIFORM_SLOT_COMPS     4u  /* a load_uniform offset counts components, vec4 slots apart */

static bool
uniform_ladder_instr(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   if (in->intrinsic != nir_intrinsic_load_uniform || nir_src_is_const(in->src[0]))
      return false;
   /* (sgx_program.c rescale_uniform: base, range and offset in components) */
   const unsigned slots = DIV_ROUND_UP(nir_intrinsic_range(in), USSE2_UNIFORM_SLOT_COMPS);
   if (!slots || slots > SGX_UNIFORM_LADDER_SLOTS_MAX)
      return false;
   b->cursor = nir_before_instr(&in->instr);
   nir_def *off = in->src[0].ssa, *res = NULL;
   /* an offset that is an element number times the slot (rescale_uniform's imul) is compared as
    * the element number: one product fewer at each select */
   unsigned step = USSE2_UNIFORM_SLOT_COMPS;
   nir_instr *p = nir_def_instr(off);
   if (p->type == nir_instr_type_alu && nir_instr_as_alu(p)->op == nir_op_imul) {
      nir_alu_instr *m = nir_instr_as_alu(p);
      for (unsigned k = 0; k < 2 && step != 1; k++) {
         if (nir_src_is_const(m->src[k].src) &&
             nir_src_comp_as_uint(m->src[k].src, m->src[k].swizzle[0]) ==
                USSE2_UNIFORM_SLOT_COMPS) {
            off = nir_ssa_for_alu_src(b, m, 1 - k);
            step = 1;
         }
      }
   }
   for (unsigned j = slots; j-- > 0;) {
      const unsigned at = j * USSE2_UNIFORM_SLOT_COMPS;
      nir_def *v = nir_load_uniform(b, in->def.num_components, in->def.bit_size,
                                    nir_imm_int(b, 0), .base = nir_intrinsic_base(in) + at,
                                    .range = in->def.num_components,
                                    .dest_type = nir_intrinsic_dest_type(in));
      res = res ? nir_bcsel(b, nir_ieq_imm(b, off, j * step), v, res) : v;
   }
   nir_def_replace(&in->def, res);
   return true;
}

/* USSE2: uniform arrays the driver keeps in memory (sgx_umem.h): load_ubo of block n reads the array whose
 * address is constant ubo_base_k + n, at an offset in bytes. The addressing is made in two steps. While
 * the offset is still arithmetic on integers, uniform_mem_split takes the elements' stride out of it: of
 * i * stride + k the k goes into range_base, so that the rows of an element share an address and each load
 * has its own k. After the lowering of integers to floats uniform_mem_instr makes the address: the offset
 * bounded, plus the constant. An index past the array reads its last element. One below 0 reads
 * something of the driver's window (SGX_UNIFORM_MEM_WINDOW_BYTES). A split offset is bounded by the last
 * whole stride, so a row of the last element can be past the array by less than a stride: the driver's
 * copy has SGX_UNIFORM_MEM_PAD_BYTES more */
#define USSE2_MEM_SLOT_BYTES   16u
#define USSE2_MEM_ALIGN_BYTES  4u
/* a load's immediate has 7 bits of dwords; a vec4 at this offset has its last in reach */
#define USSE2_MEM_IMM_BYTES_MAX 496u
#define USSE2_MEM_FLOAT_INT_BIAS 8388608.0 /* 2^23 */
/* a constant offset at or past this is a float's bits (nir_lower_int_to_float) */
#define USSE2_MEM_FLOAT_OFFSET_MIN 0x10000u

/* the constant x is a multiple of, by its last operation; 0 for none */
static uint32_t
uniform_mem_stride(nir_scalar x)
{
   const nir_op op = nir_scalar_is_alu(x) ? nir_scalar_alu_op(x) : nir_op_mov;

   for (unsigned j = op == nir_op_ishl; (op == nir_op_ishl || op == nir_op_imul) && j < 2; j++) {
      const nir_scalar f = nir_scalar_chase_alu_src(x, j);

      if (nir_scalar_is_const(f))
         return op == nir_op_imul ? nir_scalar_as_uint(f) : BITFIELD_BIT(nir_scalar_as_uint(f) % 32);
   }
   return 0;
}

static bool
uniform_mem_split(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   if (in->intrinsic != nir_intrinsic_load_ubo || nir_src_is_const(in->src[1]))
      return false;
   nir_scalar x = nir_scalar_resolved(in->src[1].ssa, 0);
   uint32_t rest = 0;

   for (unsigned k = 0; k < 2 && !rest && nir_scalar_is_alu(x) && nir_scalar_alu_op(x) == nir_op_iadd;
        k++) {
      const nir_scalar f = nir_scalar_chase_alu_src(x, k);

      if (nir_scalar_is_const(f)) {
         rest = nir_scalar_as_uint(f);
         x = nir_scalar_chase_alu_src(x, 1 - k);
      }
   }
   const uint32_t stride = uniform_mem_stride(x);

   if (rest >= stride || stride > SGX_UNIFORM_MEM_PAD_BYTES || nir_intrinsic_range(in) < stride)
      return false;
   b->cursor = nir_before_instr(&in->instr);
   nir_src_rewrite(&in->src[1], nir_channel(b, x.def, x.comp));
   nir_intrinsic_set_range_base(in, nir_intrinsic_range_base(in) + rest);
   /* (the largest offset left is range less a slot) */
   nir_intrinsic_set_range(in, (nir_intrinsic_range(in) - 1) / stride * stride + USSE2_MEM_SLOT_BYTES);
   return true;
}

static bool
uniform_mem_instr(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   const struct sgx_ctx *c = data;

   if (in->intrinsic != nir_intrinsic_load_ubo || !nir_src_is_const(in->src[0]))
      return false;
   uint32_t block = nir_src_as_uint(in->src[0]);
   const uint32_t last = nir_intrinsic_range(in) - USSE2_MEM_SLOT_BYTES;

   if (!c->opts->native_integers && block >= USSE2_MEM_FLOAT_OFFSET_MIN)
      block = (uint32_t)uif(block);
   b->cursor = nir_before_instr(&in->instr);
   nir_def *off = NULL;
   uint32_t at_byte = nir_intrinsic_range_base(in);

   if (nir_src_is_const(in->src[1])) {
      uint32_t at = nir_src_as_uint(in->src[1]);

      if (!c->opts->native_integers && at >= USSE2_MEM_FLOAT_OFFSET_MIN) {
         const float f = uif(at);

         at = f >= 0.0f && f <= (float)last ? (uint32_t)f : last;
      }
      at_byte += MIN2(at, last);
      if (at_byte > USSE2_MEM_IMM_BYTES_MAX) {
         off = nir_imm_int(b, at_byte);
         at_byte = 0;
      }
   } else {
      off = in->src[1].ssa;
      if (c->opts->native_integers) {
         off = nir_umin(b, off, nir_imm_int(b, last));
      } else {
         /* a whole number under 2^23 plus 2^23 has the number in its low bits. Those the mask leaves
          * are inside the window the driver's copy is at the start of, whatever the index was, one
          * below 0 or not a number too */
         off = nir_fadd_imm(b, nir_fmin(b, off, nir_imm_float(b, last)), USSE2_MEM_FLOAT_INT_BIAS);
         off = nir_iand_imm(b, off, SGX_UNIFORM_MEM_WINDOW_BYTES - USSE2_MEM_SLOT_BYTES);
      }
   }
   nir_def *va = nir_load_uniform(b, 1, 32, nir_imm_int(b, 0), .base = c->opts->ubo_base_k + block,
                                  .range = 1, .dest_type = nir_type_uint32);

   nir_def_replace(&in->def,
                   nir_load_global_constant_offset(b, in->def.num_components, in->def.bit_size,
                                                   off ? nir_iadd(b, off, va) : va,
                                                   nir_imm_int(b, at_byte),
                                                   .access = ACCESS_CAN_REORDER,
                                                   .align_mul = USSE2_MEM_ALIGN_BYTES));
   return true;
}

/* SGX_COMPILER_DEBUG2=membatch: the loads of a block from one address next to each other, so that one wait
 * serves them (sgx2_compile.c s2_emit_load_global) */
static bool
uniform_mem_group(nir_function_impl *impl)
{
   bool progress = false;

   nir_foreach_block(block, impl) {
      nir_foreach_instr(instr, block) {
         nir_instr *last = instr;

         if (!sgx_is_uniform_mem(instr))
            continue;
         for (nir_instr *i = nir_instr_next(instr), *next; i; i = next) {
            next = nir_instr_next(i);
            if (!sgx_is_uniform_mem(i) ||
                nir_instr_as_intrinsic(i)->src[0].ssa != nir_instr_as_intrinsic(instr)->src[0].ssa)
               continue;
            /* (its constant offset, made again where it dominates) */
            nir_builder b = nir_builder_at(nir_before_instr(instr));
            nir_src *offset = &nir_instr_as_intrinsic(i)->src[1];

            nir_src_rewrite(offset, nir_imm_int(&b, nir_src_as_uint(*offset)));
            nir_instr_move(nir_after_instr(last), i);
            last = i;
            progress = true;
         }
      }
   }
   return nir_progress(progress, impl, nir_metadata_control_flow);
}

/* USSE2's split varyings. The PDS iterates floats alone, so a varying the layout split
 * (sgx_varying.split: a highp integer, or a highp flat float whose bits must come through,
 * sgx_split_flat_float) crosses as its two 16-bit halves, each an exact float: the low one in
 * the varying's own registers, the high one in its second row's (out_hi and in_hi; marked
 * high_16bits here). An integer the layout kept in one row (a lowp or mediump one) crosses as
 * its value converted to a float. The GL 2.1 work's intvary test (sgx_gl21_544) passed on the
 * tablet with values past 24 bits and ones that are NaNs as floats. */
#define INT_VARY_HALF_BITS  16u                                /* each half of a 32-bit word */
#define INT_VARY_HALF_ONES  BITFIELD_MASK(INT_VARY_HALF_BITS)  /* the low half's bits */
#define INT_VARY_ROUND      0.5f /* an iterated whole number may come out a little off */
/* 2^23: a half ORed into its bits is the float 2^23 + half; 2^23 + an iterated half, rounded by
 * the addition, has the half in its low bits */
#define INT_VARY_BIAS       8388608.0f
#define INT_VARY_BIAS_BITS  0x4b000000u
#define INT_VARY_SLOT_COMPS 4u /* an io location's components */

/* a number below 2^16 as a float */
static nir_def *
int_vary_half_float(nir_builder *b, nir_def *half)
{
   return nir_fsub(b, nir_ior_imm(b, half, INT_VARY_BIAS_BITS), nir_imm_float(b, INT_VARY_BIAS));
}

static bool
int_varying_halves(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   const struct sgx_ctx *c = data;
   const bool store = in->intrinsic == nir_intrinsic_store_output;

   if (store ? b->shader->info.stage != MESA_SHADER_VERTEX
             : in->intrinsic != nir_intrinsic_load_input ||
                  b->shader->info.stage != MESA_SHADER_FRAGMENT)
      return false;
   const nir_alu_type type = store ? nir_intrinsic_src_type(in) : nir_intrinsic_dest_type(in);
   const nir_alu_type base = nir_alu_type_get_base_type(type);
   nir_io_semantics sem = nir_intrinsic_io_semantics(in);
   nir_src *off = nir_get_io_offset_src(in);

   if (sem.location < VARYING_SLOT_VAR0 || sem.high_16bits || !nir_src_is_const(*off) ||
       nir_alu_type_get_type_size(type) != 32)
      return false;
   const unsigned at = (sem.location + nir_src_as_uint(*off)) * INT_VARY_SLOT_COMPS +
                       nir_intrinsic_component(in);
   const int *hi = store ? c->out_hi : c->in_hi;

   if (at >= ARRAY_SIZE(c->in_hi))
      return false;
   const bool split = hi[at] >= 0;

   /* a float in one row is iterated as it is */
   if (!split && base != nir_type_int && base != nir_type_uint)
      return false;
   if (store) {
      nir_def *v = in->src[0].ssa;

      b->cursor = nir_before_instr(&in->instr);
      if (split) {
         nir_intrinsic_instr *high =
            nir_instr_as_intrinsic(nir_instr_clone(b->shader, &in->instr));

         sem.high_16bits = 1;
         nir_intrinsic_set_io_semantics(high, sem);
         nir_intrinsic_set_src_type(high, nir_type_float32);
         nir_builder_instr_insert(b, &high->instr);
         b->cursor = nir_before_instr(&high->instr);
         nir_src_rewrite(&high->src[0],
                         int_vary_half_float(b, nir_ushr_imm(b, v, INT_VARY_HALF_BITS)));
         b->cursor = nir_before_instr(&in->instr);
         nir_src_rewrite(&in->src[0],
                         int_vary_half_float(b, nir_iand_imm(b, v, INT_VARY_HALF_ONES)));
      } else {
         nir_src_rewrite(&in->src[0], base == nir_type_int ? nir_i2f32(b, v) : nir_u2f32(b, v));
      }
      nir_intrinsic_set_src_type(in, nir_type_float32);
      return true;
   }

   b->cursor = nir_after_instr(&in->instr);
   nir_intrinsic_set_dest_type(in, nir_type_float32);
   nir_def *v;
   if (split) {
      nir_intrinsic_instr *high = nir_instr_as_intrinsic(nir_instr_clone(b->shader, &in->instr));

      sem.high_16bits = 1;
      nir_intrinsic_set_io_semantics(high, sem);
      nir_builder_instr_insert(b, &high->instr);
      v = nir_ior(b,
                  nir_iand_imm(b, nir_fadd_imm(b, &in->def, INT_VARY_BIAS), INT_VARY_HALF_ONES),
                  nir_ishl_imm(b, nir_fadd_imm(b, &high->def, INT_VARY_BIAS),
                               INT_VARY_HALF_BITS));
   } else {
      nir_def *whole = nir_ffloor(b, nir_fadd_imm(b, &in->def, INT_VARY_ROUND));

      v = base == nir_type_int ? nir_f2i32(b, whole) : nir_f2u32(b, whole);
   }
   nir_def_rewrite_uses_after(&in->def, v);
   return true;
}

/* USSE2's two-lane dot is its three-lane fdp with the third A select zero, whose product is
 * still 0 times a B lane: with that lane infinite the sum is NaN (a tablet run, 2026-12-24:
 * dot(vec2(inf, 1.5)) is NaN on the tablet, and normalize() of it NaN where GL wants a y). A
 * multiply and a fused add cost what the fdp and its B movi do. */
static bool
split_dot2_instr(nir_builder *b, nir_alu_instr *alu, void *data)
{
   if (alu->op != nir_op_fdot2 || alu->def.bit_size != 32)
      return false;

   b->cursor = nir_before_instr(&alu->instr);
   nir_def *x = nir_ssa_for_alu_src(b, alu, 0), *y = nir_ssa_for_alu_src(b, alu, 1);
   nir_def *r = nir_ffma(b, nir_channel(b, x, 1), nir_channel(b, y, 1),
                         nir_fmul(b, nir_channel(b, x, 0), nir_channel(b, y, 0)));

   nir_def_replace(&alu->def, r);
   return true;
}

/* A lower bound of a list's instructions a run: a loop's body times its
 * exact trip count (once when unknown), an if its cheaper side, a texture
 * read four */
static double
cf_cost(struct exec_list *list)
{
   double n = 0;

   foreach_list_typed (nir_cf_node, node, node, list) {
      switch (node->type) {
      case nir_cf_node_block:
         nir_foreach_instr (instr, nir_cf_node_as_block(node)) {
            if (instr->type == nir_instr_type_alu ||
                instr->type == nir_instr_type_intrinsic)
               n += 1;
            else if (instr->type == nir_instr_type_tex)
               n += 4;
         }
         break;
      case nir_cf_node_if: {
         nir_if *nif = nir_cf_node_as_if(node);

         n += MIN2(cf_cost(&nif->then_list), cf_cost(&nif->else_list));
         break;
      }
      case nir_cf_node_loop: {
         nir_loop *loop = nir_cf_node_as_loop(node);
         double body = cf_cost(&loop->body);

         n += loop->info && loop->info->exact_trip_count_known
                 ? body * MAX2(loop->info->max_trip_count, 1)
                 : body;
         break;
      }
      default:
         break;
      }
   }
   return n;
}

/* At least this many instructions a pixel (sgx_shader.px_cost) */
static uint32_t
px_cost(nir_shader *s)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(s);

   nir_metadata_require(impl, nir_metadata_loop_analysis,
                        s->options->force_indirect_unrolling,
                        (int)s->options->force_indirect_unrolling_sampler);
   return (uint32_t)MIN2(cf_cost(&impl->body), (double)UINT32_MAX);
}

void
sgx_lower(struct sgx_ctx *c)
{
   nir_shader *s = c->nir;

   /* the caller creates the shader with sgx_nir_options() */
   assert(s->options == &options);
   if (c->opts->native_integers)
      s->options = native_nir_options(c->opts->usse2);
   else if (c->opts->usse2)
      s->options = usse2_nir_options();
   NIR_PASS(_, s, nir_shader_alu_pass, copysign_instr,
            nir_metadata_control_flow, NULL);
   if (c->p16 && s->info.stage == MESA_SHADER_FRAGMENT &&
       (c->opts->fs_mediump || !sgx_debug(c, SGX_DBG_NO_MEDIUMP)))
      NIR_PASS(_, s, lower_mediump, c->opts->fs_mediump);
   nir_variable *w = add_noperspective_w(s);
   if (s->info.stage == MESA_SHADER_VERTEX)
      assign_io(c);
   NIR_PASS(_, s, nir_lower_io_vars_to_temporaries,
            nir_shader_get_entrypoint(s), nir_var_shader_out);
   NIR_PASS(_, s, nir_lower_global_vars_to_local);
   NIR_PASS(_, s, nir_split_var_copies);
   NIR_PASS(_, s, nir_lower_var_copies);
   NIR_PASS(_, s, nir_lower_vars_to_ssa);
   /* a loop's continue construct is folded into its body: the backend has
    * one back edge */
   if (c->opts->usse2)
      NIR_PASS(_, s, nir_lower_continue_constructs);
   if (!sgx_debug(c, SGX_DBG_UNROLL_EXITS))
      NIR_PASS(_, s, keep_early_exit_loops);
   if (!sgx_debug(c, SGX_DBG_FLATTEN_UNIFORM)) {
      NIR_PASS(_, s, nir_opt_copy_prop);
      NIR_PASS(_, s, keep_uniform_ifs);
   }
   if (!c->opts->usse2 && !sgx_debug(c, SGX_DBG_NO_UBO_CLAMP))
      NIR_PASS(_, s, nir_shader_intrinsics_pass, clamp_ubo_instr,
               nir_metadata_control_flow, NULL);
   NIR_PASS(_, s, uniform_derivatives);
   /* (a core without deriv_samples keeps its PDS samples) */
   if (c->core->deriv_samples)
      NIR_PASS(_, s, derivative_tex);
   optimize(s);
   if (c->opts->native_integers && !sgx_debug(c, SGX_DBG_NO_QUAD_LOOPS)) {
      bool q = false;
      /* (vertex programs only: no fragment program has stored to memory
       * yet without faulting; #279.  A USSE2 vertex task is one invocation
       * per vertex and has no group slots, so it keeps the plain break and
       * never asks for a quad vote. fsanyloops tries them in fragment
       * programs) */
      const char *ev = getenv("SGX_COMPILER_VOTE_EVERY");
      unsigned every = ev ? (unsigned)atoi(ev) : QUAD_ANY_EVERY;

      if (!every || every > 64 || (every & (every - 1)))
         every = QUAD_ANY_EVERY;
      NIR_PASS(q, s, quad_loops, sgx_debug(c, SGX_DBG_LOOPS),
               c->opts->group_k && !c->opts->usse2 &&
                  (s->info.stage == MESA_SHADER_VERTEX ||
                   sgx_debug(c, SGX_DBG_FS_ANY_LOOPS)) &&
                  !sgx_debug(c, SGX_DBG_NO_ANY_LOOPS),
               every);
      if (q)
         optimize(s);
   }
   if (s->info.stage == MESA_SHADER_FRAGMENT &&
       nir_shader_intrinsics_pass(s, color_sat_instr,
                                  nir_metadata_control_flow, NULL))
      optimize(s);
   /* indexing of temporaries that unrolling didn't remove (a loop bounded by
    * a uniform): if / else trees over the elements */
   bool ind = false;
   if (c->opts->usse2 && !sgx_debug2(c, SGX_DBG2_NO_UNIFORM_LADDER))
      NIR_PASS(ind, s, nir_shader_intrinsics_pass, uniform_ladder_instr,
               nir_metadata_control_flow, NULL);
   if (c->opts->usse2 && c->opts->ubo_base_k)
      NIR_PASS(_, s, nir_shader_intrinsics_pass, uniform_mem_split,
               nir_metadata_control_flow, NULL);
   NIR_PASS(ind, s, nir_lower_indirect_derefs_to_if_else_trees,
            nir_var_function_temp, UINT32_MAX);
   if (ind) {
      NIR_PASS(_, s, nir_lower_vars_to_ssa);
      optimize(s);
   }
   if (c->opts->usse2 && !c->opts->no_discard && s->info.stage == MESA_SHADER_FRAGMENT) {
      bool merged = false;

      NIR_PASS(merged, s, merge_discards);
      if (merged)
         optimize(s);
   }
   /* USSE2: a loop-carried value GLSL left undefined (tmp[i] = x of a vector written in a loop)
    * starts as 0.0. Out of SSA its register would hold whatever an earlier task left there, and
    * a select made arithmetic ((1 - c) * b + c * a, usse2_fcsel_instr) turns a NaN or infinity
    * in b into NaN whatever c picks */
   if (c->opts->usse2)
      NIR_PASS(_, s, nir_lower_undef_to_zero, undef_feeds_phi);
   /* (Mesa's GLSL linker hands over I/O already lowered: keep the
    * variables, they name the varyings) */
   NIR_PASS(_, s, nir_remove_dead_variables, nir_var_function_temp, NULL);
   /* st's lowering sets flrp_lowered, which makes this a no-op: a flrp the
    * driver adds after it (a filter in the shader) would reach the backend */
   s->info.flrp_lowered = false;
   NIR_PASS(_, s, nir_lower_flrp, 32, false);
   if (c->opts->usse2)
      NIR_PASS(_, s, nir_shader_alu_pass, split_dot2_instr, nir_metadata_control_flow, NULL);
   NIR_PASS(_, s, lower_tex_derefs, c);
   if (c->opts->tex_f32)
      NIR_PASS(_, s, nir_shader_instructions_pass, lower_f32_texel,
               nir_metadata_control_flow, (void *)&c->opts->tex_f32);
   if (s->info.stage == MESA_SHADER_FRAGMENT && !c->opts->front_sa)
      NIR_PASS(_, s, nir_shader_intrinsics_pass, front_true_instr,
               nir_metadata_control_flow, NULL);

   if (s->info.stage != MESA_SHADER_VERTEX)
      assign_io(c);
   NIR_PASS(_, s, nir_lower_io, nir_var_shader_in | nir_var_shader_out,
            type_size_vec4, 0);
   /* (the halves are integer ops: only with the native integers, which a split varying needs) */
   if (c->opts->usse2 && c->opts->native_integers)
      NIR_PASS(_, s, nir_shader_intrinsics_pass, int_varying_halves, nir_metadata_control_flow,
               c);
   if (c->opts->usse2 && c->opts->dep_tex_words && !c->opts->dep_wrap_off &&
       s->info.stage == MESA_SHADER_FRAGMENT)
      NIR_PASS(_, s, lower_dep_wrap, c);
   if (c->opts->poly_offset)
      NIR_PASS(_, s, nir_shader_intrinsics_pass, lower_poly_offset,
               nir_metadata_control_flow, (void *)&c->opts->poly_offset);
   if (c->opts->line_clamp)
      NIR_PASS(_, s, nir_shader_intrinsics_pass, lower_line_clamp,
               nir_metadata_control_flow, (void *)&c->opts->line_clamp);
   if (w && lower_noperspective(s, w))
      NIR_PASS(_, s, nir_lower_vars_to_ssa);
   NIR_PASS(_, s, lower_uniforms, c);
   if (!c->opts->native_integers && c->opts->int_uniform_words)
      nir_shader_intrinsics_pass(s, mark_int_uniform_instr, nir_metadata_all, c);
   if (c->p16 && s->info.stage == MESA_SHADER_FRAGMENT) {
      /* a mediump read of a texel: the texture's result in F16 (the
       * finalizer's unpack, pck.f16.u8), not f32 then converted */
      nir_opt_16bit_tex_image_options t16 = {
         .rounding_mode = nir_rounding_mode_undef,
         .opt_tex_dest_types = nir_type_float,
      };
      NIR_PASS(_, s, nir_opt_16bit_tex_image, &t16);
      if (!sgx_debug(c, SGX_DBG_NO_NARROW16))
         NIR_PASS(_, s, narrow16);
      NIR_PASS(_, s, uniform_formats, c);
   }
   NIR_PASS(_, s, nir_opt_dce);
   if (c->opts->exact_exp2 && c->core->exp2_flat_near_one)
      NIR_PASS(_, s, lower_near_exp2);
   /* before the loop: after it, the polynomial stays as written and the
    * SGX545's fragment programs with sin/cos grow (dEQP-GLES2
    * shaders.random.trigonometric.fragment, 20 programs: 908 -> 1025
    * instructions). USSE2 lowers them after the loop (sgx2_sincos_late) */
   const bool sincos_late = sgx2_sincos_late(c);
   const bool sincos_poly = !c->core->fsin || c->opts->usse2;

   if (!sincos_late)
      NIR_PASS(_, s, lower_sincos, sincos_poly);
   optimize(s);
   if (sincos_late)
      NIR_PASS(_, s, lower_sincos, sincos_poly);
   if (c->opts->native_integers) {
      bool idiv = false;
      NIR_PASS(_, s, nir_shader_alu_pass, mersenne_umod_instr,
               nir_metadata_control_flow, NULL);
      NIR_PASS(idiv, s, nir_opt_idiv_const, 32);
      if (idiv)
         optimize(s);
      /* no integer divide: a reciprocal and a fix-up */
      idiv = false;
      NIR_PASS(idiv, s, nir_lower_idiv,
               &(nir_lower_idiv_options){.allow_fp16 = false});
      if (idiv)
         optimize(s);
   }

   /* nir_lower_idiv emits umul_high; lower it here, after idiv, so the
    * backend never sees the ima32 [hi=i1] + mov hand-off. */
   NIR_PASS(_, s, nir_lower_alu);

   optimize_late(s);
   /* the late rules make f2f32(flrp16(f2fmp(a), ..)) a flrp32 (mediump mix
    * of flat inputs), which the backend doesn't take */
   s->info.flrp_lowered = false;
   NIR_PASS(_, s, nir_lower_flrp, 32, false);

   if (c->p16 && s->info.stage == MESA_SHADER_FRAGMENT &&
       nir_shader_alu_pass(s, root_of_dot16_instr, nir_metadata_control_flow,
                           NULL))
      NIR_PASS(_, s, nir_opt_dce);
   if (c->p16 && !sgx_debug(c, SGX_DBG_NO_MINMAX32)) {
      NIR_PASS(_, s, nir_shader_alu_pass, minmax32_instr,
               nir_metadata_control_flow, NULL);
      NIR_PASS(_, s, nir_opt_dce);
   }
   /* all() / any() of vector compares (dEQP's isOk): scalar compares and
    * iand / ior, which the bool lowering takes */
   NIR_PASS(_, s, nir_lower_alu_to_scalar, vec_cmp_instr, NULL);
   NIR_PASS(_, s, nir_shader_alu_pass, widen_cmp16_instr,
            nir_metadata_control_flow, NULL);
   NIR_PASS(_, s, nir_lower_bit_size, int16_to_32, NULL);
   NIR_PASS(_, s, nir_opt_constant_folding);
   NIR_PASS(_, s, nir_opt_dce);
   /* before the bool lowering: loop analysis needs a boolean break */
   if (s->info.stage == MESA_SHADER_FRAGMENT)
      c->px_cost = px_cost(s);
   if (c->opts->native_integers) {
      NIR_PASS(_, s, nir_shader_alu_pass, inf_cmp_instr,
               nir_metadata_control_flow, NULL);
      /* integers stay integers; booleans are 0 / ~0 (testmask's dword) */
      NIR_PASS(_, s, nir_lower_bool_to_int32);
      /* int -> mediump float: i2f16 in a 16-bit program is f2f16 of the
       * 32-bit conversion (the backend's 16-bit ALU has no i2f16) */
      NIR_PASS(_, s, nir_shader_alu_pass, i2f16_instr,
               nir_metadata_control_flow, NULL);
      NIR_PASS(_, s, nir_shader_alu_pass, isign_clamp_instr,
               nir_metadata_control_flow, NULL);
   } else {
      NIR_PASS(_, s, nir_shader_alu_pass, int16_conv_instr,
               nir_metadata_control_flow, NULL);
      NIR_PASS(_, s, nir_shader_alu_pass, i2f16_instr,
               nir_metadata_control_flow, NULL);
      NIR_PASS(_, s, nir_shader_alu_pass, lower_int_shift,
               nir_metadata_control_flow, NULL);
      NIR_PASS(_, s, nir_opt_dce);
      if (!check_int_ops(c, s))
         return;
      NIR_PASS(_, s, nir_lower_int_to_float);
      NIR_PASS(_, s, nir_opt_copy_prop);
      /* (a 16-bit bcsel would become fcsel, an f32-only opcode: b32csel
       * takes any size, on the condition as a float) */
      NIR_PASS(_, s, nir_shader_alu_pass, csel16_instr,
               nir_metadata_control_flow, NULL);
      NIR_PASS(_, s, nir_lower_bool_to_float, true);
   }
   if (c->opts->usse2 && c->opts->ubo_base_k)
      NIR_PASS(_, s, nir_shader_intrinsics_pass, uniform_mem_instr,
               nir_metadata_control_flow, c);
   NIR_PASS(_, s, nir_opt_copy_prop);
   NIR_PASS(_, s, nir_opt_constant_folding);
   NIR_PASS(_, s, nir_opt_cse);
   NIR_PASS(_, s, nir_opt_dce);
   if (c->opts->ubo_base_k && sgx_debug2(c, SGX_DBG2_MEM_BATCH))
      nir_foreach_function_impl(impl, s)
         uniform_mem_group(impl);

   /* the USSE2 backend has no clamp or sqrt form yet either */
   if (!c->core->fsqrt || !c->core->fminmax3 || c->opts->usse2)
      NIR_PASS(_, s, lower_sqrt_sat, c->core, c->opts->usse2);
   if (c->opts->usse2)
      NIR_PASS(_, s, nir_shader_alu_pass, usse2_ftrunc_instr,
               nir_metadata_control_flow, NULL);
   if (c->opts->usse2)
      NIR_PASS(_, s, nir_shader_alu_pass, usse2_abs_of_mod_instr,
               nir_metadata_control_flow, NULL);
   /* (after the bool lowering: bcsel is fcsel on a 1.0 / 0.0 float there) */
   if (c->opts->usse2)
      NIR_PASS(_, s, nir_shader_alu_pass, usse2_fcsel_instr,
               nir_metadata_control_flow, NULL);

   if (c->opts->usse2) {
      NIR_PASS(_, s, nir_opt_constant_folding);
      NIR_PASS(_, s, nir_opt_cse);
      NIR_PASS(_, s, nir_opt_dce);
   }
   if (c->opts->usse2) {
      bool rm = false;
      struct remat_uses o = {
         .every_use = sgx_debug(c, SGX_DBG_REMAT_EVERY_USE),
         /* (a test the discard and the color share, kept, crosses from the kill's phase to the
          * color's: the kill then has to come after the color) */
         .keep = c->keep_uses && !sgx2_any_discard(nir_shader_get_entrypoint(s)),
      };
      NIR_PASS(rm, s, nir_shader_alu_pass, remat_uses_pass,
               nir_metadata_control_flow, &o);
      c->kept_uses = o.keep && o.found;
      if (rm)
         NIR_PASS(_, s, nir_opt_dce);
   }
   NIR_PASS(_, s, nir_convert_from_ssa, true, false);
   /* 16-bit vectors stay vecN: the backend packs F16 halves itself; the
    * USSE2 backend takes vecN too */
   if (!c->opts->usse2)
      NIR_PASS(_, s, nir_lower_vec_to_regs, vec_to_regs_32, NULL);
   NIR_PASS(_, s, nir_opt_dce);
   NIR_PASS(_, s, nir_legacy_trivialize, true);
   nir_index_ssa_defs(nir_shader_get_entrypoint(s));
}
