/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * The USSE2 cores' NIR passes (the SGX544; the SGX543 and SGX554 to
 * follow): the lowering sgx_nir.c's pipeline runs for a USSE2 program only.
 * Line stipple, texture slices, level reads and the NPOT wrap
 * (sgx_lower_stipple_fs, sgx_lower_slices, sgx_lower_level_reads,
 * sgx_lower_npot_wrap, run by the gallium driver), a dependent read's wrap
 * (lower_dep_wrap), the rematerialization of cheap values at their uses
 * (remat_uses_pass), merged discards (merge_discards), ftrunc, fabs of a
 * modifier and fcsel in the forms the backend has (usse2_*_instr), and
 * uniform arrays and blocks in memory (uniform_ladder_instr,
 * uniform_mem_*), integer varyings in halves (int_varying_halves). Each is
 * called from sgx_nir.c behind opts->usse2.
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
#include "util/log.h"

#include "sgx_priv.h"
#include "sgx_nir_usse2.h"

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
   nir_def *rows, *per_row; /* a page's rows of them, and one over that; with several pages */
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
      r.rows = nir_imm_float(b, sgx_slices_level_rows(s, s->first));
      r.per_row = nir_imm_float(b, 1.0f / sgx_slices_level_rows(s, s->first));
      return r;
   }
   float part[SGX_SLICE_LEVELS_MAX], y[SGX_SLICE_LEVELS_MAX];
   float rows[SGX_SLICE_LEVELS_MAX], per_row[SGX_SLICE_LEVELS_MAX];

   assert(s->first + s->sampled <= SGX_SLICE_LEVELS_MAX);
   for (unsigned l = 0; l < SGX_SLICE_LEVELS_MAX; l++) {
      part[l] = 1.0f / (float)BITFIELD_BIT(l);
      y[l] = sgx_slices_level_y(s, l);
      rows[l] = sgx_slices_level_rows(s, l);
      per_row[l] = 1.0f / rows[l];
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
   r.rows = r.per_row = NULL;
   if (s->pages > 1) {
      r.rows = slice_pick(b, s, level, rows);
      r.per_row = slice_pick(b, s, level, per_row);
   }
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

/* the tiles' normalized coordinate of texel position st of slice k (a whole number) of level l, and
 * the page where there are several */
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
   nir_def *page = NULL;

   if (s->pages > 1) {
      page = nir_ffloor(b, nir_fmul(b, nir_fadd_imm(b, row, 0.5), l->per_row));
      row = nir_fsub(b, row, nir_fmul(b, page, l->rows));
   }
   nir_def *x = nir_fadd(b, nir_fmul(b, col, tile_w),
                         nir_fadd_imm(b, st[0], SGX_SLICE_GUTTER + SGX_SLICE_READ_BIAS));
   nir_def *y = nir_fadd(b, nir_fmul(b, row, tile_h),
                         nir_fadd_imm(b, st[1], SGX_SLICE_GUTTER + SGX_SLICE_READ_BIAS));

   x = nir_fmul_imm(b, x, 1.0 / w);
   y = nir_fmul_imm(b, nir_fadd(b, y, l->y), 1.0 / h);
   return page ? nir_vec3(b, x, y, page) : nir_vec2(b, x, y);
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

/* the sample's texel at a tiles' coordinate, on a page (of several) or the one there is */
static nir_def *
slice_page_read(nir_builder *b, const nir_tex_instr *tex, nir_def *at, bool paged, unsigned page)
{
   nir_tex_instr *t = nir_tex_instr_create(b->shader, 1);
   nir_def *xy = nir_trim_vector(b, at, 2);

   t->op = nir_texop_tex;
   t->sampler_dim = GLSL_SAMPLER_DIM_2D;
   t->is_array = paged;
   t->coord_components = paged ? 3 : 2;
   t->dest_type = tex->dest_type;
   t->texture_index = tex->texture_index;
   t->sampler_index = tex->sampler_index;
   t->src[0] = nir_tex_src_for_ssa(
      nir_tex_src_coord,
      paged ? nir_vec3(b, nir_channel(b, xy, 0), nir_channel(b, xy, 1), nir_imm_float(b, page)) : xy);
   nir_def_init(&t->instr, &t->def, tex->def.num_components, tex->def.bit_size);
   nir_builder_instr_insert(b, &t->instr);
   return &t->def;
}

/* one slice's read, at slice_tile's coordinate */
static nir_def *
slice_read(nir_builder *b, const nir_tex_instr *tex, nir_def *at)
{
   const bool paged = at->num_components > 2;
   nir_def *texel = slice_page_read(b, tex, at, paged, 0);

   static_assert(SGX_SLICE_PAGES_MAX == 2, "a read picks one of two pages");
   if (paged)
      texel = nir_bcsel(b, nir_flt_imm(b, nir_channel(b, at, 2), 0.5), texel,
                        slice_page_read(b, tex, at, paged, 1));
   return texel;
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
   } else if (b->shader->info.stage != MESA_SHADER_FRAGMENT) {
      /* (no derivatives: the base level) */
      lod = nir_imm_float(b, 0.0f);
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

/* a level's texel: a slice, or two mixed. offset (or NULL): the Offset lookups' three texels, as
 * floats, of the level read */
static nir_def *
slice_sample(nir_builder *b, const nir_tex_instr *tex, nir_def *str, const struct sgx_slices *s,
             nir_def *level, nir_def *snap, nir_def *offset)
{
   nir_def *at[2], *weight = NULL;

   if (offset) {
      struct slice_level l = slice_level(b, s, level);

      str = nir_fadd(b, str, nir_fmul(b, offset, nir_frcp(b, nir_vec(b, l.size, SGX_SLICE_AXES))));
   }
   const bool two = sgx_slice_coords(b, str, s, level, snap, at, &weight);
   nir_def *texel = slice_read(b, tex, at[0]);

   if (two)
      texel = nir_flrp(b, texel, slice_read(b, tex, at[1]),
                       nir_f2fN(b, nir_replicate(b, weight, texel->num_components),
                                texel->bit_size));
   return texel;
}

/* texelFetch: the texel's middle in its slice's tile, of the level asked for. The sampler's wraps
 * and mip filter are not looked at: every level of the view can be read */
static void
lower_slice_fetch(nir_builder *b, nir_tex_instr *tex, const struct sgx_slices *s)
{
   const int li = nir_tex_instr_src_index(tex, nir_tex_src_lod);
   const int oi = nir_tex_instr_src_index(tex, nir_tex_src_offset);
   struct sgx_slices f = *s;
   nir_def *p = tex->src[nir_tex_instr_src_index(tex, nir_tex_src_coord)].src.ssa, *level = NULL;

   f.sampled = MAX2(s->fetched, 1);
   if (oi >= 0)
      p = nir_iadd(b, p, tex->src[oi].src.ssa);
   p = nir_i2f32(b, p);
   if (li >= 0 && f.sampled > 1)
      level = nir_fadd_imm(b, nir_i2f32(b, tex->src[li].src.ssa), f.first);
   const struct slice_level l = slice_level(b, &f, level);
   nir_def *st[2] = {nir_fadd_imm(b, nir_channel(b, p, 0), 0.5),
                     nir_fadd_imm(b, nir_channel(b, p, 1), 0.5)};

   nir_def_replace(&tex->def, slice_read(b, tex, slice_tile(b, st, nir_channel(b, p, 2), &f, &l)));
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
        tex->op != nir_texop_txd && tex->op != nir_texop_txf) ||
       nir_tex_instr_src_index(tex, nir_tex_src_texture_deref) >= 0 ||
       nir_tex_instr_src_index(tex, nir_tex_src_texture_handle) >= 0)
      return false;
   /* (a program made before its first draw has no texture known) */
   const struct sgx_slices *s = u < sd->n && sd->units[u].size[0] ? &sd->units[u] : &none;

   b->cursor = nir_before_instr(&tex->instr);
   if (tex->op == nir_texop_txf) {
      lower_slice_fetch(b, tex, s);
      return true;
   }
   nir_def *str = nir_f2f32(b, tex->src[ci].src.ssa), *texel, *level = NULL, *snap = NULL;
   const int oi = nir_tex_instr_src_index(tex, nir_tex_src_offset);
   nir_def *offset = oi >= 0 ? nir_i2f32(b, tex->src[oi].src.ssa) : NULL;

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
      nir_def_replace(&tex->def, slice_sample(b, tex, str, s, NULL, snap, offset));
      return true;
   }
   const float top = s->sampled - 1.0f;

   lod = nir_fmin(b, nir_fmax(b, lod, nir_imm_float(b, 0.0f)), nir_imm_float(b, top));
   if (s->mip == SGX_SLICE_MIP_NEAREST) {
      level = nir_ffloor(b, nir_fadd_imm(b, lod, 0.5));
      texel = slice_sample(b, tex, str, s, nir_fadd_imm(b, level, s->first), snap, offset);
   } else {
      /* (magnified up to 0.5: level 0 alone) */
      if (s->mag_half)
         lod = nir_bcsel(b, nir_fgt_imm(b, lod, magnified), lod, nir_imm_float(b, 0.0f));
      level = nir_ffloor(b, lod);
      nir_def *next = nir_fmin(b, nir_fadd_imm(b, level, 1.0), nir_imm_float(b, top));
      nir_def *near = slice_sample(b, tex, str, s, nir_fadd_imm(b, level, s->first), snap, offset);
      nir_def *far = slice_sample(b, tex, str, s, nir_fadd_imm(b, next, s->first), snap, offset);

      texel = nir_flrp(b, near, far,
                       nir_f2fN(b, nir_replicate(b, nir_fsub(b, lod, level), near->num_components),
                                near->bit_size));
   }
   nir_def_replace(&tex->def, texel);
   return true;
}

bool
sgx_lower_slices(nir_shader *nir, const struct sgx_slices *units, unsigned n)
{
   struct slices_data sd = {units, n};

   return nir_shader_tex_pass(nir, lower_slices, nir_metadata_control_flow, &sd);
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
/* what a level's LOD is raised by to have the minification's filter at level 0 too: a LINEAR mip filter
 * then mixes this much of the next level in, less than one step of 8 bits */
#define NPOT_WRAP_MIN_LOD_PAST (1.0f / 256.0f)
/* 2^-l is raised by this before a level's size is floored: the fraction of size * 2^-l is a multiple of
 * 2^-l, and with a size of at most 4096 texels the room adds at most 2^-8 of that */
#define NPOT_WRAP_EXP2_ROOM (1.0f + 0x1p-20f)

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
   /* (level 0 minified beside a NEAREST magnification: past a LOD of 0, or the sampler's filter along
    * the other axis is the magnification's) */
   nir_def *past = mixed ? nir_imm_float(b, NPOT_WRAP_MIN_LOD_PAST) : NULL;

   for (unsigned k = 0; k < (l1 ? 2u : 1u); k++) {
      /* the level's size: the first one's halved, at least 1 (2^-l raised by NPOT_WRAP_EXP2_ROOM first:
       * the SGX544's exp2 of -3, -5, -6 and -7 is a hair short of the power of two, which made the size
       * of a level of a side that is a multiple of 8 a texel less) */
      nir_def *k2 = nir_fmul_imm(b, nir_fexp2(b, nir_fneg(b, lv[k])), NPOT_WRAP_EXP2_ROOM);
      nir_def *sz = nir_fmax(b, nir_ffloor(b, nir_fmul(b, size0, k2)), nir_imm_vec2(b, 1.0f, 1.0f));

      v[k] = npot_wrap_level(b, tex, nw, st, sz, nir_frcp(b, sz), past ? nir_fadd(b, lv[k], past) : lv[k]);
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
   const nir_tex_instr *pds2; /* the second (pds_two_samples): not clamped either */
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

   if (tex == d->pds || (d->pds2 && tex == d->pds2) || ci < 0 || (tex->op != nir_texop_tex && tex->op != nir_texop_txb && tex->op != nir_texop_txl) ||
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
bool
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
   d.pds2 = m.tex2;
   c->pds_merge_unit = d.pds ? d.pds->texture_index + 1 : 0;
   c->pds_merge_unit2 = m.tex2 ? m.tex2->texture_index + 1 : 0;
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

/* the address of a varying in memory (mem_varying_access) */
static bool
mem_vary_address_use(nir_src *use)
{
   nir_instr *user = nir_src_use_instr(use);

   if (user->type != nir_instr_type_intrinsic)
      return false;
   nir_intrinsic_instr *in = nir_instr_as_intrinsic(user);

   return use == &in->src[in->intrinsic == nir_intrinsic_store_global_offset ? 1 : 0] &&
          (in->intrinsic == nir_intrinsic_store_global_offset ||
           (in->intrinsic == nir_intrinsic_load_global_constant_offset &&
            (nir_intrinsic_access(in) & ACCESS_CAN_SPECULATE)));
}

bool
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
      /* (one register for eight words before each of a program's loads of varyings) */
      if (mem_vary_address_use(u))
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
bool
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

/* The magnitude that makes a float's sign a clamp's whole range: any x with
 * |x| >= 1 times it is past +-1 (an overflow to infinity clamps as well) */
#define USSE2_TRUNC_SIGN_SCALE 0x1p64f

/* ftrunc for USSE2, which has no select to pick floor(x) or -floor(-x) by
 * sign (the page, "0x05: select": its value operands are not known).
 * nir_lower_int_to_float makes it of every float -> int conversion and of
 * every integer division. trunc(x) = floor(|x|) * s, with s the sign of x as
 * a clamp: fmin(fmax(x * 2^64, -1), 1). For |x| < 1 the floor is 0 whatever
 * s is, so the product is a zero. */
bool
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

/* how far past x roundEven(x) never goes */
#define USSE2_ROUND_HALF 0.5f

/* roundEven for USSE2: NIR's late lowering (floor(x) plus a pick on fract(x)) is NaN for an
 * infinity, fract(inf) being NaN (usse2-isa.md "Special values") and the arithmetic pick
 * multiplying it by zero: dEQP-GLES3 builtin_functions.precision.round and roundeven failed
 * +-inf on the S4. The result r is never above x + 0.5 (rounded either way, as r is a whole
 * number), and min(x + 0.5, NaN) is x + 0.5, as floor's min(x, x - fract(x)) has it; so
 * min(x + 0.5, r) is r, and +-inf for +-inf. One word more each. */
bool
usse2_fround_even_instr(nir_builder *b, nir_alu_instr *alu, void *data)
{
   if (alu->op != nir_op_fround_even || alu->def.bit_size != 32)
      return false;
   b->cursor = nir_after_instr(&alu->instr);
   nir_def *x = nir_ssa_for_alu_src(b, alu, 0);
   nir_def *m = nir_fmin(b, nir_fadd_imm(b, x, USSE2_ROUND_HALF), &alu->def);
   nir_def_rewrite_uses_after(&alu->def, m);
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
bool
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
   /* a select's arms (not its condition): a mask select (b32csel, exact_inf_equal's) passes an
    * infinity through unchanged, so atan2(0.0, x < 0) was NaN again */
   case nir_op_b32csel:
   case nir_op_bcsel:
   case nir_op_fcsel:
      return usse2_may_be_inf(a->src[1].src.ssa, depth - 1) ||
             usse2_may_be_inf(a->src[2].src.ssa, depth - 1);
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

/* the factor of the condition in a sign pick: v * (1 - 2c) */
#define USSE2_SIGN_PICK_SCALE 2.0f

/* whether a is fneg(v) of v itself, read whole and in order */
static bool
usse2_neg_of(nir_def *a, nir_def *v)
{
   nir_instr *i = nir_def_instr(a);

   if (i->type != nir_instr_type_alu || a->num_components != v->num_components)
      return false;
   nir_alu_instr *n = nir_instr_as_alu(i);
   if (n->op != nir_op_fneg || n->src[0].src.ssa != v)
      return false;
   for (unsigned k = 0; k < a->num_components; k++)
      if (n->src[0].swizzle[k] != k)
         return false;
   return true;
}

/* how far back usse2_reads_guarded_sqrt() looks into a select's arm */
#define USSE2_GUARDED_SQRT_DEPTH 8u

/* whether v reads a square root (lower_sqrt_sat's rcp(rsq(max(k, 0)))) or reciprocal square root
 * of k, a value the select's condition compares: refract's k < 0 ? 0 : eta * I - (eta * dot(N, I)
 * + sqrt(k)) * N. Such an arm is NaN for the inputs the guard is there for (an infinite eta: k is
 * -inf and the arm inf - inf), not just an infinity, which the arm clamp's min and max are not
 * known to keep finite (usse2-isa.md "An infinity through the arithmetic select") */
static bool
usse2_reads_guarded_sqrt(nir_def *v, nir_def *k, unsigned depth)
{
   nir_alu_instr *a = nir_def_as_alu_or_null(v);

   if (!a || !depth)
      return false;
   if (a->op == nir_op_frsq || a->op == nir_op_fsqrt) {
      nir_def *x = a->src[0].src.ssa;
      nir_alu_instr *m = nir_def_as_alu_or_null(x);
      if (x == k || (m && m->op == nir_op_fmax &&
                     (m->src[0].src.ssa == k || m->src[1].src.ssa == k)))
         return true;
   }
   for (unsigned s = 0; s < nir_op_infos[a->op].num_inputs; s++)
      if (usse2_reads_guarded_sqrt(a->src[s].src.ssa, k, depth - 1))
         return true;
   return false;
}

/* whether a select's arm reads a guarded square root of a value its condition (a comparison:
 * flt32 and the rest, or their slt float forms after the bool lowering) compares */
static bool
usse2_select_guards_sqrt(nir_alu_instr *alu)
{
   nir_alu_instr *cmp = nir_def_as_alu_or_null(alu->src[0].src.ssa);

   if (!cmp || nir_op_infos[cmp->op].num_inputs != 2)
      return false;
   for (unsigned s = 0; s < 2; s++)
      for (unsigned arm = 1; arm <= 2; arm++)
         if (usse2_reads_guarded_sqrt(alu->src[arm].src.ssa, cmp->src[s].src.ssa,
                                      USSE2_GUARDED_SQRT_DEPTH))
            return true;
   return false;
}

bool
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
   nir_def *ax = nir_ssa_for_alu_src(b, alu, 1), *ay = nir_ssa_for_alu_src(b, alu, 2);
   /* a sign pick, c ? -v : v (GLSL's trunc, lowered with the screen's options before ours), is
    * v times 1 - 2c: an infinite v (trunc(+-inf)) stays infinite, where c * -v + (1 - c) * v is
    * 0 * inf, NaN, and the arm clamp below cannot see an infinity that came in by a varying */
   int neg = usse2_neg_of(ax, ay) ? 1 : usse2_neg_of(ay, ax) ? -1 : 0;
   if (neg) {
      nir_def *sgn = nir_ffma(b, c, nir_imm_float(b, -USSE2_SIGN_PICK_SCALE * neg), nir_imm_float(b, (float)neg));
      nir_def_replace(&alu->def, nir_fmul(b, neg > 0 ? ay : ax, sgn));
      return true;
   }
   nir_def *x = usse2_finite_arm(b, ax);
   nir_def *y = usse2_finite_arm(b, ay);
   nir_def *rest = nir_fmul(b, nir_fsub(b, nir_imm_float(b, USSE2_BOOL_TRUE_F), c), y);
   nir_def_replace(&alu->def, nir_ffma(b, c, x, rest));
   return true;
}

/* how far back usse2_float_valued() looks through moves and vectors */
#define USSE2_FLOAT_VALUED_DEPTH 4u

/* whether every bit of a 32-bit value is a float the arithmetic select passes through unchanged:
 * a float op's result, or a constant that is a normal float or zero (an integer's bits, a NaN,
 * an infinity or a denormal could come out of a multiply by 1.0 changed) */
static bool
usse2_float_valued(nir_def *d, unsigned depth)
{
   nir_instr *i = nir_def_instr(d);

   if (d->bit_size != 32 || !depth)
      return false;
   if (i->type == nir_instr_type_load_const) {
      nir_load_const_instr *lc = nir_instr_as_load_const(i);

      for (unsigned k = 0; k < lc->def.num_components; k++) {
         const float f = lc->value[k].f32;

         if (f != 0.0f && fpclassify(f) != FP_NORMAL)
            return false;
      }
      return true;
   }
   if (i->type != nir_instr_type_alu)
      return false;
   nir_alu_instr *a = nir_instr_as_alu(i);

   switch (a->op) {
   case nir_op_mov:
   case nir_op_vec2:
   case nir_op_vec3:
   case nir_op_vec4:
   case nir_op_b32csel:
      for (unsigned k = a->op == nir_op_b32csel ? 1 : 0; k < nir_op_infos[a->op].num_inputs; k++)
         if (!usse2_float_valued(a->src[k].src.ssa, depth - 1))
            return false;
      return true;
   default:
      return nir_alu_type_get_base_type(nir_op_infos[a->op].output_type) == nir_type_float;
   }
}

/*
 * A select between two floats on a float comparison, b32csel(fge32(a, b), x, y), made float
 * arithmetic: the comparison as a 1.0 / 0.0 float (sge, one testmask), then
 * fma(c, x, fma(-c, y, y)), exact for c 1.0 or 0.0 (y - y is 0.0, y - 0.0 * y is y). The
 * integer form is a testmask, the mask's sign spread over the word (a subtract and a shift, each
 * with its constant loaded) and three bitwise words: nine words against three. A -0.0 picked
 * comes out +0.0. SGX_COMPILER_DEBUG2=intselect keeps the integer form.
 */
bool
usse2_float_select_instr(nir_builder *b, nir_alu_instr *alu, void *data)
{
   if (alu->op != nir_op_b32csel || alu->def.bit_size != 32)
      return false;
   nir_alu_instr *cmp = nir_def_as_alu_or_null(alu->src[0].src.ssa);
   nir_op fop;

   if (!cmp || cmp->src[0].src.ssa->bit_size != 32)
      return false;
   switch (cmp->op) {
   case nir_op_flt32:
      fop = nir_op_slt;
      break;
   case nir_op_fge32:
      fop = nir_op_sge;
      break;
   case nir_op_feq32:
      fop = nir_op_seq;
      break;
   case nir_op_fneu32:
      fop = nir_op_sne;
      break;
   default:
      return false;
   }
   if (!usse2_float_valued(alu->src[1].src.ssa, USSE2_FLOAT_VALUED_DEPTH) ||
       !usse2_float_valued(alu->src[2].src.ssa, USSE2_FLOAT_VALUED_DEPTH))
      return false;
   /* a guarded square root (refract's): the integer select, exact whatever the arm not picked
    * holds; refract(I, N, +-inf) was NaN where GL has 0.0 (dEQP-GLES3 precision.refract) */
   if (usse2_select_guards_sqrt(alu))
      return false;
   b->cursor = nir_before_instr(&alu->instr);
   /* the comparison at the select's components: its sources through the select's swizzle of
    * the comparison's result */
   const unsigned n = alu->def.num_components;
   unsigned swiz[NIR_MAX_VEC_COMPONENTS];
   nir_def *src[2];

   for (unsigned s = 0; s < 2; s++) {
      for (unsigned k = 0; k < n; k++)
         swiz[k] = cmp->src[s].swizzle[alu->src[0].swizzle[k]];
      src[s] = nir_swizzle(b, cmp->src[s].src.ssa, swiz, n);
   }
   nir_def *c = nir_build_alu2(b, fop, src[0], src[1]);
   nir_def *ax = nir_ssa_for_alu_src(b, alu, 1), *ay = nir_ssa_for_alu_src(b, alu, 2);
   /* a sign pick, c ? -v : v (GLSL's trunc, lowered with the screen's options before ours), is
    * v times 1 - 2c: an infinite v (trunc(+-inf)) stays infinite, where c * -v + (1 - c) * v is
    * 0 * inf, NaN, and the arm clamp below cannot see an infinity that came in by a varying */
   int neg = usse2_neg_of(ax, ay) ? 1 : usse2_neg_of(ay, ax) ? -1 : 0;
   if (neg) {
      nir_def *sgn = nir_ffma(b, c, nir_imm_float(b, -USSE2_SIGN_PICK_SCALE * neg), nir_imm_float(b, (float)neg));
      nir_def_replace(&alu->def, nir_fmul(b, neg > 0 ? ay : ax, sgn));
      return true;
   }
   nir_def *x = usse2_finite_arm(b, ax);
   nir_def *y = usse2_finite_arm(b, ay);

   nir_def_replace(&alu->def, nir_ffma(b, c, x, nir_ffma(b, nir_fneg(b, c), y, y)));
   return true;
}

/* an undef a phi takes: a loop-carried value with no value before its loop */
bool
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

bool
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

bool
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

bool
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
bool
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

/* USSE2's varyings in memory (sgx_varying.mem, docs/porting/gles3-sgx544.md "Varyings past the eight
 * sets"). The vertex program stores them in its record. The pixel program iterates sgx_ov: the place of
 * its primitive's records in the window, in units, and the weights of corners 1 and 2; it loads the
 * records' values and mixes them, or takes the provoking vertex's (corner 0) for a flat one.
 *
 * In two steps, as the uniform arrays'. mem_varying_access makes the loads, the stores and the mixing
 * right after the I/O is lowered, so that a texture coordinate from memory is a computed one to all that
 * follows. Their address is an input of a slot that no variable has (the vertex program's too), which
 * mem_varying_address turns into a number when no integer becomes a float any more */
#define MEM_VARY_SLOT        (SGX_SPILL_OV_AT / MEM_VARY_SLOT_COMPS)
#define MEM_VARY_SLOT_COMPS  4u
/* sgx_ov's components: the place, whose low digit is the first and high one the last, and the weights of
 * corners 1 and 2 between them. In one component a place past a few thousand came out one too high or
 * low where a line runs far out of the view (hardware 2026-12-27) */
#define MEM_VARY_OV_COMPS    SGX2_VARY_MEM_OV_COMPS
#define MEM_VARY_OV_WEIGHTS  1u
#define MEM_VARY_OV_HIGH     3u
#define MEM_VARY_DIGIT_BITS  8u
#define MEM_VARY_DIGIT_MASK  BITFIELD_MASK(MEM_VARY_DIGIT_BITS)
#define MEM_VARY_DWORD_BYTES 4u
/* what a load of two dwords reaches with its immediate; what is past it is in the address */
#define MEM_VARY_IMM_BYTES   128u
#define MEM_VARY_FLOAT_INT_BIAS      8388608.0f /* 2^23, and its bits */
#define MEM_VARY_FLOAT_INT_BIAS_BITS 0x4b000000u

static nir_def *
mem_vary_input(nir_builder *b, unsigned comp, unsigned n)
{
   return nir_load_input(b, n, 32, nir_imm_int(b, 0), .component = comp,
                         .dest_type = nir_type_float32,
                         .io_semantics = {.location = MEM_VARY_SLOT, .num_slots = 1});
}

struct mem_vary {
   struct sgx_ctx *c;
   nir_def *at, *weights;
};

/* record dword of an access's component k, -1 for none in memory */
static int
mem_vary_dword(const struct sgx_ctx *c, nir_intrinsic_instr *in, unsigned k)
{
   const nir_src *off = nir_get_io_offset_src(in);

   if (!nir_src_is_const(*off))
      return -1;
   const unsigned at = (nir_intrinsic_io_semantics(in).location + nir_src_as_uint(*off)) *
                          MEM_VARY_SLOT_COMPS + nir_intrinsic_component(in) + k;

   return at < SGX_SPILL_OV_AT ? c->spill_dw[at] : -1;
}

static bool
mem_vary_store(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   const struct mem_vary *m = data;
   unsigned mem = 0;

   if (in->intrinsic != nir_intrinsic_store_output)
      return false;
   const unsigned mask = nir_intrinsic_write_mask(in);
   u_foreach_bit (k, mask)
      mem |= mem_vary_dword(m->c, in, k) >= 0 ? BITFIELD_BIT(k) : 0;
   if (!mem)
      return false;
   b->cursor = nir_before_instr(&in->instr);
   /* (a row's components are consecutive in the record) */
   const unsigned first = ffs(mem) - 1;

   nir_store_global_offset(b, nir_channels(b, in->src[0].ssa, mem), m->at, nir_imm_int(b, 0),
                           .base = mem_vary_dword(m->c, in, first) * MEM_VARY_DWORD_BYTES,
                           .align_mul = MEM_VARY_DWORD_BYTES);
   if (mem == mask)
      nir_instr_remove(&in->instr);
   else
      nir_intrinsic_set_write_mask(in, mask & ~mem);
   return true;
}

static bool
mem_vary_load(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   const struct mem_vary *m = data;
   const struct sgx_ctx *c = m->c;

   if (in->intrinsic != nir_intrinsic_load_input &&
       in->intrinsic != nir_intrinsic_load_interpolated_input)
      return false;
   const unsigned n = in->def.num_components;
   const int dw = mem_vary_dword(c, in, 0);

   if (dw < 0 || in->def.bit_size != 32)
      return false;
   const unsigned at = (nir_intrinsic_io_semantics(in).location +
                        nir_src_as_uint(*nir_get_io_offset_src(in))) * MEM_VARY_SLOT_COMPS +
                       nir_intrinsic_component(in);
   const unsigned corners = c->spill_flat[at] ? 1 : c->opts->vary_mem_corners;
   nir_def *off[SGX2_VARY_MEM_CORNERS_MAX], *v[SGX2_VARY_MEM_CORNERS_MAX];

   b->cursor = nir_before_instr(&in->instr);
   for (unsigned k = 0; k < corners; k++)
      off[k] = nir_imm_int(b, (k * c->vary->mem_dwords + dw) * MEM_VARY_DWORD_BYTES);
   for (unsigned k = 0; k < corners; k++)
      v[k] = nir_load_global_constant_offset(b, n, 32, m->at, off[k],
                                             .access = ACCESS_CAN_REORDER | ACCESS_CAN_SPECULATE,
                                             .align_mul = MEM_VARY_DWORD_BYTES);
   nir_def *r = v[0];

   for (unsigned k = 1; k < corners; k++)
      r = nir_ffma(b, nir_replicate(b, nir_channel(b, m->weights, k - 1), n), nir_fsub(b, v[k], v[0]), r);
   nir_def_replace(&in->def, r);
   return true;
}

bool
mem_varying_access(nir_shader *s, struct sgx_ctx *c)
{
   nir_function_impl *impl = nir_shader_get_entrypoint(s);
   nir_builder b = nir_builder_at(nir_before_impl(impl));
   const bool vertex = s->info.stage == MESA_SHADER_VERTEX;
   struct mem_vary m = {.c = c, .at = mem_vary_input(&b, 0, 1)};

   if (vertex)
      nir_store_output(&b, nir_replicate(&b, m.at, MEM_VARY_OV_COMPS), nir_imm_int(&b, 0),
                       .src_type = nir_type_float32,
                       .io_semantics = {.location = MEM_VARY_SLOT, .num_slots = 1});
   else
      m.weights = mem_vary_input(&b, MEM_VARY_OV_WEIGHTS, SGX2_VARY_MEM_CORNERS_MAX - 1);
   nir_progress(true, impl, nir_metadata_control_flow);
   nir_shader_intrinsics_pass(s, vertex ? mem_vary_store : mem_vary_load, nir_metadata_control_flow,
                              &m);
   return true;
}

/* A whole number that is iterated comes out a little off, on either side, and the pixel program's add of
 * 2^23 cuts the fraction off (hardware 2026-12-27: of a 5 it made a 4, usse2-isa.md "The add's
 * rounding"): this much above it is safe with that and with a rounding to nearest */
#define ITERATED_WHOLE_MARGIN 0.375f

/* a whole number under 2^23 as a float */
static nir_def *
mem_vary_float(nir_builder *b, nir_def *x)
{
   return nir_fsub(b, nir_ior_imm(b, x, MEM_VARY_FLOAT_INT_BIAS_BITS),
                   nir_imm_float(b, MEM_VARY_FLOAT_INT_BIAS));
}

/* one as a float to iterate. (Exact: the margin is lost in 2^23, and nir_opt_algebraic would join them) */
static nir_def *
iterated_whole(nir_builder *b, nir_def *x)
{
   const uint32_t math = b->fp_math_ctrl;

   b->fp_math_ctrl |= nir_fp_exact;
   nir_def *f = nir_fadd_imm(b, mem_vary_float(b, x), ITERATED_WHOLE_MARGIN);
   b->fp_math_ctrl = math;
   return f;
}

/* a digit of the place from its iterated value */
static nir_def *
mem_vary_digit(nir_builder *b, nir_def *x)
{
   return nir_iand_imm(b, nir_fadd_imm(b, x, MEM_VARY_FLOAT_INT_BIAS), MEM_VARY_DIGIT_MASK);
}

bool
mem_varying_address(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   const struct sgx_ctx *c = data;
   const uint32_t record = c->vary->mem_dwords * MEM_VARY_DWORD_BYTES;

   if (in->intrinsic == nir_intrinsic_load_global_constant_offset &&
       (nir_intrinsic_access(in) & ACCESS_CAN_SPECULATE)) {
      uint32_t off = nir_src_as_uint(in->src[1]);

      if (off >= USSE2_MEM_FLOAT_OFFSET_MIN)
         off = (uint32_t)uif(off);
      /* an address a corner, or a stretch of it the immediates reach: the same for all its values */
      const uint32_t in_record = off % record, imm = in_record % MEM_VARY_IMM_BYTES;

      if (off == imm)
         return false;
      b->cursor = nir_before_instr(&in->instr);
      nir_src_rewrite(&in->src[0], nir_iadd_imm(b, in->src[0].ssa, off - imm));
      nir_src_rewrite(&in->src[1], nir_imm_int(b, imm));
      return true;
   }
   if (in->intrinsic != nir_intrinsic_load_input || nir_intrinsic_component(in) ||
       nir_intrinsic_io_semantics(in).location != MEM_VARY_SLOT)
      return false;
   b->cursor = nir_after_instr(&in->instr);
   if (b->shader->info.stage != MESA_SHADER_VERTEX) {
      STATIC_ASSERT(SGX2_VARY_MEM_BYTES >> SGX2_VARY_MEM_UNIT_SHIFT ==
                    1u << (2 * MEM_VARY_DIGIT_BITS));
      nir_def *high = mem_vary_input(b, MEM_VARY_OV_HIGH, 1);
      nir_def *units = nir_ior(b, mem_vary_digit(b, &in->def),
                               nir_ishl_imm(b, mem_vary_digit(b, high), MEM_VARY_DIGIT_BITS));
      nir_def *va = nir_ior_imm(b, nir_ishl_imm(b, units, SGX2_VARY_MEM_UNIT_SHIFT),
                                c->opts->vary_mem_va);

      nir_def_rewrite_uses_after(&in->def, va);
      return true;
   }
   /* the record's address for the stores; for sgx_ov the primitive's place and the corner's weights */
   nir_def *corner = nir_iand_imm(b, &in->def, SGX2_VARY_MEM_CORNER_MASK);
   nir_def *va = nir_isub(b, &in->def, corner);
   nir_def *second = nir_ushr_imm(b, corner, 1);
   nir_def *first = nir_iand_imm(b, corner, 1);
   nir_def *before = nir_ior(b, nir_iand_imm(b, nir_ineg(b, first), record),
                             nir_iand_imm(b, nir_ineg(b, second), 2 * record));
   nir_def *place = nir_iand_imm(b, nir_isub(b, va, before), SGX2_VARY_MEM_BYTES - 1);
   nir_def *low = nir_iand_imm(b, nir_ushr_imm(b, place, SGX2_VARY_MEM_UNIT_SHIFT), MEM_VARY_DIGIT_MASK);
   nir_def *high = nir_ushr_imm(b, place, SGX2_VARY_MEM_UNIT_SHIFT + MEM_VARY_DIGIT_BITS);
   nir_def *ov = nir_vec4(b, iterated_whole(b, low),
                          mem_vary_float(b, first), mem_vary_float(b, second),
                          iterated_whole(b, high));

   nir_foreach_use_safe(use, &in->def) {
      nir_instr *user = nir_src_use_instr(use);

      if (user->type == nir_instr_type_intrinsic &&
          nir_instr_as_intrinsic(user)->intrinsic == nir_intrinsic_store_global_offset)
         nir_src_rewrite(use, va);
   }
   nir_foreach_block(block, b->impl)
      nir_foreach_instr(instr, block)
         if (instr->type == nir_instr_type_intrinsic &&
             nir_instr_as_intrinsic(instr)->intrinsic == nir_intrinsic_store_output &&
             nir_intrinsic_io_semantics(nir_instr_as_intrinsic(instr)).location == MEM_VARY_SLOT)
            nir_src_rewrite(&nir_instr_as_intrinsic(instr)->src[0], ov);
   return true;
}

/* USSE2's split varyings. The PDS iterates floats alone, so a varying the layout split
 * (sgx_varying.split: a highp integer, or a highp flat float whose bits must come through,
 * sgx_split_flat_float) crosses as its two 16-bit halves, each an exact float: the low one in
 * the varying's own registers, the high one in its second row's (out_hi and in_hi; marked
 * high_16bits here). An integer the layout kept in one row (a lowp or mediump one) crosses as
 * its value converted to a float. Ported from the ES 3 integer-varying work, whose sgx_gl21_544 intvary
 * passed on the tablet with values past 24 bits and ones that are NaNs as floats. */
#define INT_VARY_HALF_BITS  16u                                /* each half of a 32-bit word */
#define INT_VARY_HALF_ONES  BITFIELD_MASK(INT_VARY_HALF_BITS)  /* the low half's bits */
#define INT_VARY_ROUND      0.5f /* an iterated whole number may come out a little off */
/* 2^23: added to an iterated half (iterated_whole), the half is in the sum's low bits */
#define INT_VARY_BIAS       8388608.0f
#define INT_VARY_SLOT_COMPS 4u /* an io location's components */

bool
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
                         iterated_whole(b, nir_ushr_imm(b, v, INT_VARY_HALF_BITS)));
         b->cursor = nir_before_instr(&in->instr);
         nir_src_rewrite(&in->src[0],
                         iterated_whole(b, nir_iand_imm(b, v, INT_VARY_HALF_ONES)));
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
