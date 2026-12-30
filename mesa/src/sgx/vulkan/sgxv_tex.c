/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * Texture units: what a view and a sampler are to a program (struct sgxv_tex_unit, in the program's
 * key), and a program's texture instructions made into the reads the SGX544's texture unit has: a 2D
 * texture's or a cube map's texel, of a level picked by the derivatives or given, returned as four
 * floats.
 *
 * What the texture unit does by itself is left to it: the filters, the wraps and the walk down a mipmap
 * of a 2D image or a cube map. The program does the rest, in one of two forms:
 *  - the sampler's: the level of detail worked out where the sampler or the view limits it, an array's
 *    layer by its address (each is a texture of its own), a 3D image's slices as tiles of a 2D one, the
 *    channels put in order, an integer format's texels made integers again;
 *  - the program's own filter (sgxv_tex_unit.own), for what the texture unit has no word for: every
 *    texel of the filter read at its middle and mixed here. A border color, a compare before the
 *    filter, a repeated axis whose size is no power of two (the texture unit clamps its last tap).
 */

#include <math.h>
#include <string.h>

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/nir/nir_format_convert.h"
#include "util/format/u_format.h"
#include "util/half_float.h"
#include "util/u_math.h"
#include "vk_format.h"

#include "sgxv_private.h"

#define TEX_CENTER 0.5f
/* a cube's faces, and the components of a direction */
#define CUBE_FACES 6u
#define CUBE_AXES  3u
/* how far past a face's edge the tap beside it is read, in texels: enough to be on the next face,
 * and too little to move the other coordinate to another texel */
#define CUBE_EDGE_TEXELS 0.25f
/* the squared length, in texels, a derivative is at least: a level of detail of -32 */
#define RHO2_MIN 0x1p-64f
/* the operations scalar_divergent looks through */
#define DIVERGENT_DEPTH 8u

/* ---- a unit from its view and sampler ---- */

static uint8_t
swizzle_chan(VkComponentSwizzle s, unsigned c)
{
   switch (s) {
   case VK_COMPONENT_SWIZZLE_ZERO:
      return PIPE_SWIZZLE_0;
   case VK_COMPONENT_SWIZZLE_ONE:
      return PIPE_SWIZZLE_1;
   case VK_COMPONENT_SWIZZLE_IDENTITY:
      return PIPE_SWIZZLE_X + c;
   default:
      return PIPE_SWIZZLE_X + (s - VK_COMPONENT_SWIZZLE_R);
   }
}

/* the bits of the border's channel c, in the program's type for the format */
static uint32_t
border_bits(const struct sgxv_sampler *s, enum pipe_format f, unsigned c)
{
   const struct util_format_description *d = util_format_description(f);
   const bool integer = util_format_is_pure_integer(f);
   const unsigned sw = util_format_is_depth_or_stencil(f) ? (c ? PIPE_SWIZZLE_0 : PIPE_SWIZZLE_X)
                                                          : d->swizzle[c];

   /* (a channel the format lacks is the format's, not the border's) */
   if (sw > PIPE_SWIZZLE_W)
      return c != SGXV_ALPHA_CHANNEL ? 0 : integer ? 1 : fui(1.0f);
   switch (s->border) {
   case VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE:
      return fui(1.0f);
   case VK_BORDER_COLOR_INT_OPAQUE_WHITE:
      return 1;
   case VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK:
      return c == SGXV_ALPHA_CHANNEL ? fui(1.0f) : 0;
   case VK_BORDER_COLOR_INT_OPAQUE_BLACK:
      return c == SGXV_ALPHA_CHANNEL;
   default:
      return 0;
   }
}

/* whether the program has to do the filter of a unit itself */
static bool
own_filter(const struct sgxv_tex_unit *u, const struct sgxv_sampler *s, bool npot)
{
   const bool linear = u->min_linear || u->mag_linear;
   const unsigned axes = u->kind == SGXV_TEX_3D ? 3 : 2;

   if (u->compare && linear)
      return true;
   if (u->kind == SGXV_TEX_CUBE)
      /* (the texture unit reads across a face's edge with a REPEAT wrap and a LINEAR filter alone) */
      return linear && (npot || u->min_linear != u->mag_linear);
   for (unsigned k = 0; k < axes; k++) {
      if (u->wrap[k] >= SGXV_WRAP_BORDER)
         return true;
      if (u->kind != SGXV_TEX_3D && u->wrap[k] != SGXV_WRAP_CLAMP && linear &&
          !util_is_power_of_two_nonzero(k ? u->h : u->w))
         return true;
   }
   /* (the filter is picked at the level of detail 0 of the view, which is level 0 to the texture unit) */
   return u->min_linear != u->mag_linear && u->levels > 1 && u->base_level;
}

bool
sgxv_tex_unit_fill(const struct sgxv_image_view *view, const struct sgxv_sampler *sampler,
                   struct sgxv_tex_unit *u, const char **why)
{
   static const struct sgxv_sampler fetch = {
      .wrap = {SGXV_WRAP_CLAMP, SGXV_WRAP_CLAMP, SGXV_WRAP_CLAMP},
      .max_lod = VK_LOD_CLAMP_NONE,
   };
   const struct sgxv_image *img = container_of(view->vk.image, struct sgxv_image, vk);
   /* (a view of the stencil aspect: the image's stencil chain, R8_UINT texels) */
   const bool stencil = (view->vk.aspects & VK_IMAGE_ASPECT_STENCIL_BIT) && img->stencil_tex;
   struct sgxv_image stencil_img;

   if (stencil) {
      sgxv_image_stencil_chain(img, &stencil_img);
      img = &stencil_img;
   }
   const struct sgxv_format *vf = sgxv_format(stencil ? VK_FORMAT_R8_UINT : view->vk.view_format);
   const struct sgxv_sampler *s = sampler ? sampler : &fetch;
   struct sgx544_tex_fmt f = img->tex_f;
   enum pipe_format stored;
   unsigned layout;

   if (!img->mem || !vf || ((view->vk.aspects & VK_IMAGE_ASPECT_STENCIL_BIT) && !stencil) ||
       (!img->tex && !sgx544_tex_format(img->rows_format, &f)) ||
       (img->tex && !img->srgb_half && view->vk.view_format != img->vk.format &&
        !sgx544_tex_format(vf->tex, &f))) {
      *why = "a view the texture unit has no format for";
      return false;
   }
   stored = !img->tex ? img->rows_format : img->srgb_half ? PIPE_FORMAT_R16G16B16A16_FLOAT : vf->tex;
   if (!img->tex && view->vk.view_format != img->vk.format)
      stored = vf->tex;
   u->kind = img->vk.image_type == VK_IMAGE_TYPE_3D ? SGXV_TEX_3D
             : view->vk.view_type == VK_IMAGE_VIEW_TYPE_CUBE ||
                   view->vk.view_type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY
                ? SGXV_TEX_CUBE
                : SGXV_TEX_2D;
   u->w = img->vk.extent.width;
   u->h = img->vk.extent.height;
   u->d = img->vk.extent.depth;
   u->image_levels = img->vk.mip_levels;
   u->base_level = view->vk.base_mip_level;
   u->levels = view->vk.level_count;
   u->samples = view->vk.image->samples;
   u->layers = view->vk.layer_count;
   u->bgra = sgx544_tex_raw_is_color(stored);
   u->is_float = sgx544_tex_is_float(stored) || stored == PIPE_FORMAT_R16G16B16A16_FLOAT;
   u->srgb = vf->srgb && !img->srgb_half;
   u->int_texel = sgx544_tex_int_texel(stored);
   u->integer = util_format_is_pure_integer(vf->api);
   u->unorm_depth = vf->depth && !util_format_is_float(vf->api);

   /* the channels as the sampler gives them, then as the view has them */
   static const uint8_t identity[SGXV_VEC4_COMPS] = {PIPE_SWIZZLE_X, PIPE_SWIZZLE_Y, PIPE_SWIZZLE_Z,
                                                     PIPE_SWIZZLE_W};
   const VkComponentSwizzle sw[SGXV_VEC4_COMPS] = {view->vk.swizzle.r, view->vk.swizzle.g,
                                                   view->vk.swizzle.b, view->vk.swizzle.a};
   uint16_t code;

   for (unsigned c = 0; c < SGXV_VEC4_COMPS; c++) {
      u->texel[c] = identity[c];
      u->swizzle[c] = swizzle_chan(sw[c], c);
   }
   if (sgx544_tex_view_swizzle(stored, identity, &code))
      for (unsigned c = 0; c < SGXV_VEC4_COMPS; c++)
         u->texel[c] = code >> (3 * c) & 0x7;

   /* the sampler */
   for (unsigned k = 0; k < SGXV_TEX_AXES; k++)
      u->wrap[k] = s->wrap[k];
   if (img->vk.image_type == VK_IMAGE_TYPE_1D)
      u->wrap[1] = SGXV_WRAP_CLAMP;
   u->min_linear = s->min_linear;
   u->mag_linear = s->mag_linear;
   u->mip_linear = s->mip_linear;
   u->compare = s->compare;
   u->unnormalized = s->unnormalized;
   /* (what can't be told apart is the same unit, and the same program) */
   if (s->max_lod <= 0.0f)
      u->min_linear = u->mag_linear;
   if (!vf->filter && !(vf->depth && u->compare))
      u->min_linear = u->mag_linear = false;
   if (u->min_linear != u->mag_linear || u->levels > 1) {
      u->bias = s->bias;
      u->min_lod = MAX2(s->min_lod, 0.0f);
      u->max_lod = MIN2(s->max_lod, (float)SGXV_MIP_LEVELS_MAX);
   }
   for (unsigned k = 0; k < SGXV_TEX_AXES; k++)
      if (u->wrap[k] == SGXV_WRAP_BORDER)
         for (unsigned c = 0; c < SGXV_VEC4_COMPS; c++)
            u->border[c] = border_bits(s, vf->api, c);

   const bool npot = !util_is_power_of_two_nonzero(u->w) || !util_is_power_of_two_nonzero(u->h);
   const unsigned chain = util_logbase2(MAX2(u->w, u->h)) + 1;

   u->own = own_filter(u, s, npot);
   /* The texture unit works a level of detail out by itself, and walks to the end of the chain the size
    * implies: right for a whole mipmap whose sides are powers of two, within the sampler's limits */
   u->own_lod = u->levels > 1 && (npot || u->base_level || u->levels != chain || u->bias != 0.0f ||
                                  u->min_lod > 0.0f || u->max_lod < u->levels - 1.0f);
   /* (one level, two filters: the level of detail picks) */
   if (u->levels == 1 && u->min_linear != u->mag_linear &&
       (u->bias != 0.0f || u->min_lod > 0.0f || npot))
      u->own = true;

   uint32_t base = sgxv_image_va(img) + (uint32_t)(img->tex ? img->tex_at : 0);
   struct sgx544_tex_state st = {
      .wrap_s = u->own || u->kind == SGXV_TEX_3D ? PIPE_TEX_WRAP_CLAMP_TO_EDGE : sgxv_pipe_wrap(u->wrap[0]),
      .wrap_t = u->own || u->kind == SGXV_TEX_3D ? PIPE_TEX_WRAP_CLAMP_TO_EDGE : sgxv_pipe_wrap(u->wrap[1]),
      .min_linear = !u->own && u->min_linear,
      .mag_linear = !u->own && u->mag_linear,
      .mip_filter = !u->own && u->mip_linear ? PIPE_TEX_MIPFILTER_LINEAR : PIPE_TEX_MIPFILTER_NEAREST,
      .mipmapped = u->levels > 1,
      .cube = u->kind == SGXV_TEX_CUBE,
   };

   if (u->kind == SGXV_TEX_3D) {
      u->cols = img->slices.cols;
      u->rows = img->slices.rows;
      /* (both filters are the program's between slices: a NEAREST one rounds to the texel's middle) */
      st.min_linear = st.mag_linear = !u->own && (u->min_linear || u->mag_linear);
      st.mipmapped = false;
      if (!sgx544_tex_words_raw(&f, sgx_slices_image_w(&img->slices), sgx_slices_image_h(&img->slices),
                                &st, base, u->t)) {
         *why = "a 3D image the texture words don't take";
         return false;
      }
      u->half_stride = f.halves ? (uint32_t)img->tex_half_stride : 0;
      return true;
   }
   if (st.cube && !u->own)
      /* (the wrap that reads the next face past an edge) */
      st.wrap_s = st.wrap_t = st.min_linear ? PIPE_TEX_WRAP_REPEAT : PIPE_TEX_WRAP_CLAMP_TO_EDGE;
   /* A view of one level is that level's texture. A mipmap's chain is implied by its first level's size:
    * a view of some of it reads the image's, the level counted from the image's first */
   unsigned w = u->w, h = u->h;

   if (img->tex) {
      base += view->vk.base_array_layer * (uint32_t)img->tex_layer_stride;
      u->layer_stride = (uint32_t)img->tex_layer_stride * (st.cube ? CUBE_FACES : 1);
      u->half_stride = f.halves ? (uint32_t)img->tex_half_stride : 0;
      if (st.cube)
         u->layers /= CUBE_FACES;
      /* (a cube map's faces are a chain apart: its levels can't be addressed alone) */
      if (u->levels == 1 && !st.cube) {
         base += (uint32_t)sgx544_tex_level_offset(&f, w, h, u->base_level);
         w = u_minify(w, u->base_level);
         h = u_minify(h, u->base_level);
      } else if (st.cube && u->image_levels > 1) {
         st.mipmapped = true;
         u->own_lod |= u->levels == 1;
      }
      u->mipmapped = st.mipmapped;
   } else {
      base += (uint32_t)sgxv_image_slice_at(img, u->base_level, view->vk.base_array_layer);
   }
   if (!sgx544_tex_words_raw(&f, w, h, &st, base, u->t)) {
      *why = "a sampler or size the texture words don't take";
      return false;
   }
   if (!img->tex) {
      /* the rows where the PBE wrote them (T1's linear or strided layout) */
      if (!sgx544_tex_linear_layout(w, img->level[0].stride_px, &layout)) {
         *why = "rows the sampler can't step";
         return false;
      }
      sgx544_tex_set_layout(u->t, layout, img->level[0].stride_px);
   }
   return true;
}

/* ---- the texture instructions ---- */

struct tex_ctx {
   const struct sgxv_tex_unit *units;
};

/* a texture instruction on its way: its unit, and the layer its reads take */
struct tex_read {
   const struct sgxv_tex_unit *u;
   unsigned unit;
   nir_def *at;    /* bytes past the unit's base (NULL: none) */
   nir_def *layer; /* ... and with a layer that changes inside a quad, which it is */
   nir_def *layer_q[4];
};

/* gl_FragCoord's x and y */
static nir_def *
frag_xy(nir_builder *b)
{
   nir_variable *v = nir_get_variable_with_location(b->shader, nir_var_shader_in, VARYING_SLOT_POS,
                                                    glsl_vec4_type());

   v->data.interpolation = INTERP_MODE_SMOOTH;
   return nir_trim_vector(b, nir_load_var(b, v), 2);
}

/* v as each pixel of a fragment's 2 x 2 quad has it, for all four, by coarse derivatives: the GL driver's
 * (sgx_program.c quad_values, lower_tex_array says how, and when the fourth is exact) */
static void
quad_values(nir_builder *b, nir_def *v, nir_def *vq[4])
{
   nir_def *xy = nir_ffloor(b, frag_xy(b));
   nir_def *xo = nir_ffract(b, nir_fmul_imm(b, nir_channel(b, xy, 0), 0.5f));
   nir_def *yo = nir_ffract(b, nir_fmul_imm(b, nir_channel(b, xy, 1), 0.5f));
   nir_def *zero = nir_imm_float(b, 0.0f);
   nir_def *r0 = nir_ddx_coarse(b, nir_fmul(b, yo, xo));
   nir_def *row0 = nir_feq(b, nir_fmul_imm(b, yo, 0.5f), r0);
   nir_def *left = nir_feq(b, xo, zero);
   nir_def *rs = nir_ddy_coarse(b, nir_bcsel(b, row0, zero, nir_imm_float(b, 1.0f)));

   vq[0] = nir_fneg(b, nir_ddx_coarse(b, nir_bcsel(b, nir_iand(b, row0, left), v, zero)));
   vq[1] = nir_ddx_coarse(b, nir_bcsel(b, nir_iand(b, row0, nir_inot(b, left)), v, zero));
   vq[2] = nir_fdiv(b, nir_ddy_coarse(b, nir_bcsel(b, nir_iand(b, nir_inot(b, row0), left), v, zero)), rs);
   vq[3] = nir_fsub(b, nir_fadd(b, vq[1], vq[2]), vq[0]);
}

/* whether a channel may differ between pixels (sgx_program.c scalar_divergent) */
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
   for (unsigned i = 0; i < info->num_inputs; i++)
      if (info->input_sizes[i] || scalar_divergent(nir_scalar_chase_alu_src(s, i), depth - 1))
         return true;
   return false;
}

/* the layer z (a float, or a texelFetch's integer) picks, as an integer */
static nir_def *
layer_index(nir_builder *b, const struct sgxv_tex_unit *u, nir_def *z, bool integer)
{
   nir_def *l = integer ? z : nir_f2i32(b, nir_ffloor(b, nir_fadd_imm(b, z, 0.5f)));

   return nir_imin(b, nir_imax(b, l, nir_imm_int(b, 0)), nir_imm_int(b, MAX2(u->layers, 1) - 1));
}

/* a texel of the unit, as the sampler gives it: at c, of the level lod (NULL: the derivatives', with
 * bias if any), at bytes past the base */
static nir_def *
hw_read(nir_builder *b, const struct tex_read *r, nir_def *c, nir_def *lod, nir_def *bias, nir_def *at)
{
   const uint32_t *t = r->u->t;
   nir_def *res[2];
   const unsigned halves = r->u->half_stride ? 2 : 1;

   for (unsigned h = 0; h < halves; h++) {
      nir_def *off = h ? nir_iadd_imm(b, at ? at : nir_imm_int(b, 0), r->u->half_stride) : at;
      nir_tex_instr *tex = nir_tex_instr_create(b->shader, 1 + (lod || bias) + (off != NULL));
      unsigned n = 0;

      tex->op = lod ? nir_texop_txl : bias ? nir_texop_txb : nir_texop_tex;
      tex->sampler_dim = r->u->kind == SGXV_TEX_CUBE ? GLSL_SAMPLER_DIM_CUBE : GLSL_SAMPLER_DIM_2D;
      tex->coord_components = c->num_components;
      tex->dest_type = nir_type_float32;
      tex->texture_index = tex->sampler_index = r->unit;
      tex->src[n++] = nir_tex_src_for_ssa(nir_tex_src_coord, c);
      if (lod || bias)
         tex->src[n++] = nir_tex_src_for_ssa(lod ? nir_tex_src_lod : nir_tex_src_bias, lod ? lod : bias);
      if (off)
         tex->src[n++] = nir_tex_src_for_ssa(
            nir_tex_src_texture_handle,
            nir_vec4(b, nir_imm_int(b, t[0]), nir_imm_int(b, t[1]),
                     nir_iadd_imm(b, off, t[SGX544_TEX_BASE_WORD]), nir_imm_int(b, t[3])));
      nir_def_init(&tex->instr, &tex->def, SGXV_VEC4_COMPS, 32);
      nir_builder_instr_insert(b, &tex->instr);
      res[h] = &tex->def;
   }
   if (halves == 1)
      return res[0];
   return nir_vec4(b, nir_channel(b, res[0], 0), nir_channel(b, res[0], 1), nir_channel(b, res[1], 0),
                   nir_channel(b, res[1], 1));
}

/* the same in the read's layer. The texture unit takes a read's state once a quad: with a layer that
 * changes inside one, each of the four is read by all and every pixel keeps its own */
static nir_def *
layer_read(nir_builder *b, const struct tex_read *r, nir_def *c, nir_def *lod, nir_def *bias)
{
   nir_def *res;

   if (!r->layer)
      return hw_read(b, r, c, lod, bias, r->at);
   res = hw_read(b, r, c, lod, bias, nir_imul_imm(b, r->layer_q[3], r->u->layer_stride));
   for (int q = 2; q >= 0; q--)
      res = nir_bcsel(b, nir_ieq(b, r->layer, r->layer_q[q]),
                      hw_read(b, r, c, lod, bias, nir_imul_imm(b, r->layer_q[q], r->u->layer_stride)),
                      res);
   return res;
}

/* An integer texel's channel back from the unorm it was read as (the GL driver's sequences and their
 * measured costs: sgx_program_usse2.c lower_int_texel): one fma to where a float's low bits are the
 * integer, and those bits */
#define INT_2P23             8388608.0f
#define INT_ROOM             (1.0f + 0x1p-18f)
#define INT_HALF_SCALE_LOG2  2u
#define INT_HALF_MIDDLE      2.0f
#define INT_10_BITS          10u
#define INT_2_BITS           2u

static nir_def *
int_channel(nir_builder *b, nir_def *v, enum sgx544_int_texel kind, unsigned c)
{
   const bool is_signed = kind == SGX544_INT_TEXEL_S8 || kind == SGX544_INT_TEXEL_S16;
   unsigned bits;

   if (kind == SGX544_INT_TEXEL_W32)
      return v;
   if (kind == SGX544_INT_TEXEL_U10_2) {
      bits = c == SGXV_ALPHA_CHANNEL ? INT_2_BITS : INT_10_BITS;
      v = nir_fadd_imm(b, nir_fmul_imm(b, v, (float)(BITFIELD_MASK(bits) << INT_HALF_SCALE_LOG2)),
                       INT_2P23 + INT_HALF_MIDDLE);
      return nir_iand_imm(b, nir_ushr_imm(b, v, INT_HALF_SCALE_LOG2), BITFIELD_MASK(bits));
   }
   bits = kind == SGX544_INT_TEXEL_U16 || kind == SGX544_INT_TEXEL_S16 ? 16 : 8;
   v = nir_fadd_imm(b, nir_fmul_imm(b, v, (float)BITFIELD_MASK(bits) * INT_ROOM), INT_2P23);
   return is_signed ? nir_ishr_imm(b, nir_ishl_imm(b, v, 32 - bits), 32 - bits)
                    : nir_iand_imm(b, v, BITFIELD_MASK(bits));
}

/*
 * An sRGB texture's texels decoded after the read, its rgb only: c / 12.92 at or under the
 * knee, ((c + 0.055) / 1.055)^2.4 over it (the format's transfer function). Mesa's
 * nir_format_srgb_to_linear is the same curve with a saturate after it, which costs a max and
 * a min a channel here (the USSE2 has no clamp); a texel is in [0, 1] and so is its decode, so
 * this leaves it out, and its add and multiply are one fma.
 */
#define SRGB_KNEE   0.04045f
#define SRGB_LINEAR 12.92f
#define SRGB_OFFSET 0.055f
#define SRGB_SCALE  1.055f
#define SRGB_GAMMA  2.4f
#define RGB_CHANNELS 3u

static nir_def *
srgb_decode(nir_builder *b, nir_def *v)
{
   nir_def *c = nir_trim_vector(b, v, RGB_CHANNELS);
   nir_def *linear = nir_fmul_imm(b, c, 1.0f / SRGB_LINEAR);
   nir_def *base = nir_ffma(b, c, nir_imm_float(b, 1.0f / SRGB_SCALE), nir_imm_float(b, SRGB_OFFSET / SRGB_SCALE));
   nir_def *curved = nir_fexp2(b, nir_fmul_imm(b, nir_flog2(b, base), SRGB_GAMMA));
   nir_def *rgb = nir_bcsel(b, nir_fle_imm(b, c, SRGB_KNEE), linear, curved);

   return nir_vec4(b, nir_channel(b, rgb, 0), nir_channel(b, rgb, 1), nir_channel(b, rgb, 2),
                   nir_channel(b, v, SGXV_ALPHA_CHANNEL));
}

/* the channels sw picks of v; 0 and 1 in the unit's type */
static nir_def *
swizzle(nir_builder *b, const struct sgxv_tex_unit *u, nir_def *v, const uint8_t sw[SGXV_VEC4_COMPS])
{
   nir_def *c[SGXV_VEC4_COMPS];
   bool same = true;

   for (unsigned k = 0; k < SGXV_VEC4_COMPS; k++)
      same &= sw[k] == PIPE_SWIZZLE_X + k;
   if (same)
      return v;
   for (unsigned k = 0; k < SGXV_VEC4_COMPS; k++)
      c[k] = sw[k] <= PIPE_SWIZZLE_W   ? nir_channel(b, v, sw[k] - PIPE_SWIZZLE_X)
             : sw[k] != PIPE_SWIZZLE_1 ? nir_imm_int(b, 0)
             : u->integer              ? nir_imm_int(b, 1)
                                       : nir_imm_float(b, 1.0f);
   return nir_vec(b, c, SGXV_VEC4_COMPS);
}

/* a texel as the format has it: R, G, B, A, decoded */
static nir_def *
decode(nir_builder *b, const struct sgxv_tex_unit *u, nir_def *v)
{
   if (u->integer) {
      nir_def *c[SGXV_VEC4_COMPS];

      for (unsigned k = 0; k < SGXV_VEC4_COMPS; k++)
         c[k] = int_channel(b, nir_channel(b, v, k), u->int_texel, k);
      v = nir_vec(b, c, SGXV_VEC4_COMPS);
   }
   v = swizzle(b, u, v, u->texel);
   return u->srgb ? srgb_decode(b, v) : v;
}

/* 1.0 where the reference passes the unit's compare with the texel, else 0.0, as a texel */
static nir_def *
compare(nir_builder *b, const struct sgxv_tex_unit *u, nir_def *v, nir_def *ref)
{
   nir_def *zero = nir_imm_float(b, 0.0f), *one = nir_imm_float(b, 1.0f);
   nir_def *pass, *t = nir_channel(b, v, 0);

   switch ((VkCompareOp)(u->compare - 1)) {
   case VK_COMPARE_OP_NEVER:
      return nir_vec4(b, zero, zero, zero, one);
   case VK_COMPARE_OP_LESS:
      pass = nir_flt(b, ref, t);
      break;
   case VK_COMPARE_OP_EQUAL:
      pass = nir_feq(b, ref, t);
      break;
   case VK_COMPARE_OP_LESS_OR_EQUAL:
      pass = nir_fge(b, t, ref);
      break;
   case VK_COMPARE_OP_GREATER:
      pass = nir_flt(b, t, ref);
      break;
   case VK_COMPARE_OP_NOT_EQUAL:
      pass = nir_fneu(b, ref, t);
      break;
   case VK_COMPARE_OP_GREATER_OR_EQUAL:
      pass = nir_fge(b, ref, t);
      break;
   default: /* (always; and a sampler with no compare) */
      return nir_vec4(b, one, zero, zero, one);
   }
   return nir_vec4(b, nir_bcsel(b, pass, one, zero), zero, zero, one);
}

/* ---- the sizes and the level of detail ---- */

/* the axes a unit's coordinate has, in texels: a cube's are its face's */
static unsigned
unit_axes(const struct sgxv_tex_unit *u)
{
   return u->kind == SGXV_TEX_3D ? 3 : 2;
}

static unsigned
unit_size(const struct sgxv_tex_unit *u, unsigned axis)
{
   const unsigned size[SGXV_TEX_AXES] = {u->w, u->h, u->d};

   return u_minify(MAX2(size[axis], 1), u->base_level);
}

/* the unit's sides at level (from the view's first, a whole number; NULL: 0), floats */
static void
level_size(nir_builder *b, const struct sgxv_tex_unit *u, nir_def *level, nir_def *size[SGXV_TEX_AXES])
{
   nir_def *l = level && u->levels > 1 ? nir_f2i32(b, level) : NULL;

   for (unsigned k = 0; k < unit_axes(u); k++) {
      size[k] = l ? nir_u2f32(b, nir_umax(b, nir_ushr(b, nir_imm_int(b, unit_size(u, k)), l), nir_imm_int(b, 1)))
                  : nir_imm_float(b, unit_size(u, k));
      if (u->kind == SGXV_TEX_CUBE) {
         size[1] = size[0];
         break;
      }
   }
}

/* A direction's face: which axis is the longest (x, y, else z) and its sign, and the coordinates across it,
 * in its own length */
struct cube_face {
   nir_def *is_x, *is_y, *sign, *major;
   nir_def *sc, *tc;
};

/* v's coordinates on f's face: of the direction itself, and of its derivatives */
static void
face_coords(nir_builder *b, const struct cube_face *f, nir_def *v, nir_def **sc, nir_def **tc, nir_def **ma)
{
   nir_def *x = nir_channel(b, v, 0), *y = nir_channel(b, v, 1), *z = nir_channel(b, v, 2);

   /* +x: -z, -y; -x: z, -y; +y: x, z; -y: x, -z; +z: x, -y; -z: -x, -y */
   *sc = nir_bcsel(b, f->is_x, nir_fneg(b, nir_fmul(b, z, f->sign)),
                   nir_bcsel(b, f->is_y, x, nir_fmul(b, x, f->sign)));
   *tc = nir_bcsel(b, f->is_y, nir_fmul(b, z, f->sign), nir_fneg(b, y));
   *ma = nir_fmul(b, nir_bcsel(b, f->is_x, x, nir_bcsel(b, f->is_y, y, z)), f->sign);
}

static struct cube_face
cube_face(nir_builder *b, nir_def *dir)
{
   nir_def *a = nir_fabs(b, dir);
   nir_def *ax = nir_channel(b, a, 0), *ay = nir_channel(b, a, 1), *az = nir_channel(b, a, 2);
   struct cube_face f;

   f.is_y = nir_iand(b, nir_fge(b, ay, ax), nir_flt(b, az, ay));
   f.is_x = nir_iand(b, nir_inot(b, f.is_y), nir_flt(b, az, ax));
   f.major = nir_bcsel(b, f.is_x, nir_channel(b, dir, 0),
                       nir_bcsel(b, f.is_y, nir_channel(b, dir, 1), nir_channel(b, dir, 2)));
   f.sign = nir_bcsel(b, nir_flt_imm(b, f.major, 0.0f), nir_imm_float(b, -1.0f), nir_imm_float(b, 1.0f));
   face_coords(b, &f, dir, &f.sc, &f.tc, &f.major);
   return f;
}

/* the direction of s, t (-1 to 1 across the face, past them on the face beside it) of f's face */
static nir_def *
face_direction(nir_builder *b, const struct cube_face *f, nir_def *s, nir_def *t)
{
   nir_def *nt = nir_fneg(b, t), *ss = nir_fmul(b, f->sign, s);

   return nir_vec3(b, nir_bcsel(b, f->is_x, f->sign, nir_bcsel(b, f->is_y, s, ss)),
                   nir_bcsel(b, f->is_y, f->sign, nt),
                   nir_bcsel(b, f->is_x, nir_fneg(b, ss), nir_bcsel(b, f->is_y, nir_fmul(b, f->sign, t), f->sign)));
}

/* the level of detail of the derivatives of c, from the view's first level */
static nir_def *
derivative_lod(nir_builder *b, const struct sgxv_tex_unit *u, nir_def *c, nir_def *dx, nir_def *dy,
               const struct cube_face *f)
{
   nir_def *d[2] = {dx, dy}, *size[SGXV_TEX_AXES], *rho2;

   level_size(b, u, NULL, size);
   for (unsigned i = 0; i < ARRAY_SIZE(d); i++) {
      if (f) {
         /* a face's coordinate is sc / ma / 2 + 1/2 */
         nir_def *ds, *dt, *dm, *inv = nir_frcp(b, f->major);
         nir_def *s = nir_fmul(b, f->sc, inv), *t = nir_fmul(b, f->tc, inv);

         face_coords(b, f, d[i], &ds, &dt, &dm);
         d[i] = nir_vec2(b, nir_fsub(b, ds, nir_fmul(b, s, dm)), nir_fsub(b, dt, nir_fmul(b, t, dm)));
         d[i] = nir_fmul(b, d[i], nir_fmul(b, nir_fmul_imm(b, inv, TEX_CENTER), size[0]));
      } else if (!u->unnormalized) {
         d[i] = nir_fmul(b, nir_trim_vector(b, d[i], unit_axes(u)), nir_vec(b, size, unit_axes(u)));
      }
      d[i] = nir_fdot(b, d[i], d[i]);
   }
   rho2 = nir_fmax(b, nir_fmax(b, d[0], d[1]), nir_imm_float(b, RHO2_MIN));
   return nir_fmul_imm(b, nir_flog2(b, rho2), 0.5f);
}

/* a texture instruction's sources */
struct tex_srcs {
   nir_def *coord, *layer, *lod, *bias, *ddx, *ddy, *ref, *offset;
};

/* the level of detail of a sample before the sampler's limits */
static nir_def *
sample_lod(nir_builder *b, const struct sgxv_tex_unit *u, const struct tex_srcs *s, const struct cube_face *f)
{
   nir_def *lod;

   if (s->lod)
      lod = s->lod;
   else if (s->ddx)
      lod = derivative_lod(b, u, s->coord, s->ddx, s->ddy, f);
   else if (b->shader->info.stage != MESA_SHADER_FRAGMENT || u->unnormalized)
      lod = nir_imm_float(b, 0.0f);
   else
      lod = derivative_lod(b, u, s->coord, nir_ddx(b, s->coord), nir_ddy(b, s->coord), f);
   if (s->bias)
      lod = nir_fadd(b, lod, s->bias);
   if (u->bias != 0.0f)
      lod = nir_fadd_imm(b, lod, u->bias);
   return lod;
}

/* ... and within them (0 and under is magnified) */
static nir_def *
clamp_lod(nir_builder *b, const struct sgxv_tex_unit *u, nir_def *lod)
{
   if (u->min_lod > 0.0f)
      lod = nir_fmax(b, lod, nir_imm_float(b, u->min_lod));
   if (u->max_lod < SGXV_MIP_LEVELS_MAX)
      lod = nir_fmin(b, lod, nir_imm_float(b, u->max_lod));
   return lod;
}

/* ---- a level's texel ---- */

/* the unit's level as the reads give it: from the image's first level; NULL where it has one alone */
static nir_def *
image_level(nir_builder *b, const struct sgxv_tex_unit *u, nir_def *level)
{
   if (!u->mipmapped)
      return NULL;
   return nir_fadd_imm(b, level ? level : nir_imm_float(b, 0.0f), u->base_level);
}

static void
unit_slices(const struct sgxv_tex_unit *u, struct sgx_slices *s)
{
   *s = (struct sgx_slices){
      .size = {MAX2(u->w, 1), MAX2(u->h, 1), MAX2(u->d, 1)},
      .cols = MAX2(u->cols, 1),
      .rows = MAX2(u->rows, 1),
      .levels = MAX2(u->image_levels, 1),
      .first = u->base_level,
      .sampled = MAX2(u->levels, 1),
   };
}

/* the texel at i (whole numbers, inside the level) of size's level */
static nir_def *
texel_read(nir_builder *b, const struct tex_read *r, nir_def *const i[SGXV_TEX_AXES],
           nir_def *const size[SGXV_TEX_AXES], nir_def *level, const struct cube_face *f)
{
   const struct sgxv_tex_unit *u = r->u;
   nir_def *c[SGXV_TEX_AXES];

   if (f) {
      /* the taps past an edge a little way on to the next face */
      nir_def *st[2], *inv = nir_frcp(b, size[0]);

      for (unsigned k = 0; k < 2; k++) {
         nir_def *edge = nir_ffma(b, inv, nir_imm_float(b, 2.0f * CUBE_EDGE_TEXELS), nir_imm_float(b, 1.0f));

         st[k] = nir_fadd_imm(b, nir_fmul(b, nir_fadd_imm(b, i[k], TEX_CENTER), nir_fmul_imm(b, inv, 2.0f)), -1.0f);
         st[k] = nir_fmin(b, nir_fmax(b, st[k], nir_fneg(b, edge)), edge);
      }
      return decode(b, u, layer_read(b, r, face_direction(b, f, st[0], st[1]), image_level(b, u, level), NULL));
   }
   for (unsigned k = 0; k < unit_axes(u); k++)
      c[k] = nir_fmul(b, nir_fadd_imm(b, i[k], TEX_CENTER), nir_frcp(b, size[k]));
   if (u->kind == SGXV_TEX_3D) {
      struct sgx_slices s;
      nir_def *at[2], *weight;

      unit_slices(u, &s);
      sgx_slice_coords(b, nir_vec(b, c, unit_axes(u)), &s, level ? nir_fadd_imm(b, level, s.first) : NULL,
                       NULL, at, &weight);
      return decode(b, u, hw_read(b, r, at[0], NULL, NULL, NULL));
   }
   return decode(b, u, layer_read(b, r, nir_vec(b, c, unit_axes(u)), image_level(b, u, level), NULL));
}

/* i wrapped into 0 to n - 1; *out: whether it was past the border */
static nir_def *
wrap_index(nir_builder *b, nir_def *i, nir_def *n, enum sgxv_wrap wrap, nir_def **out)
{
   nir_def *zero = nir_imm_float(b, 0.0f), *last = nir_fadd_imm(b, n, -1.0f);

   *out = NULL;
   switch (wrap) {
   case SGXV_WRAP_REPEAT:
   case SGXV_WRAP_MIRROR: {
      const bool mirror = wrap == SGXV_WRAP_MIRROR;
      nir_def *period = mirror ? nir_fmul_imm(b, n, 2.0f) : n;
      /* (the half keeps the quotient off the whole numbers a rounded reciprocal would miss) */
      nir_def *q = nir_ffloor(b, nir_fmul(b, nir_fadd_imm(b, i, TEX_CENTER), nir_frcp(b, period)));

      i = nir_fsub(b, i, nir_fmul(b, q, period));
      return mirror ? nir_fmin(b, i, nir_fsub(b, nir_fadd_imm(b, period, -1.0f), i)) : i;
   }
   case SGXV_WRAP_MIRROR_CLAMP:
      return nir_fmin(b, nir_fmax(b, i, nir_fsub_imm(b, -1.0f, i)), last);
   case SGXV_WRAP_BORDER:
      *out = nir_ior(b, nir_flt(b, i, zero), nir_flt(b, last, i));
      FALLTHROUGH;
   default:
      return nir_fmin(b, nir_fmax(b, i, zero), last);
   }
}

/* The program's own filter of a level, by lod's side of 0 where the filters differ. gather: not the mix
 * but the four texels' channel (textureGather), in GL's order */
static nir_def *
own_level(nir_builder *b, const struct tex_read *r, const struct tex_srcs *s, nir_def *lod, nir_def *level,
          const struct cube_face *f, int gather)
{
   const struct sgxv_tex_unit *u = r->u;
   const unsigned axes = unit_axes(u);
   const bool linear = u->min_linear || u->mag_linear || gather >= 0;
   nir_def *size[SGXV_TEX_AXES], *i[SGXV_TEX_AXES][2], *out[SGXV_TEX_AXES][2] = {{NULL}}, *w[SGXV_TEX_AXES];
   nir_def *near = u->min_linear == u->mag_linear || gather >= 0 ? NULL
                   : u->mag_linear                               ? nir_fgt_imm(b, lod, 0.0f)
                                                                 : nir_fle_imm(b, lod, 0.0f);
   nir_def *v[8];

   level_size(b, u, level, size);
   for (unsigned k = 0; k < axes; k++) {
      nir_def *p;

      if (f) {
         p = nir_fmul(b, k ? f->tc : f->sc, nir_frcp(b, f->major));
         p = nir_fmul(b, nir_fadd_imm(b, nir_fmul_imm(b, p, TEX_CENTER), TEX_CENTER), size[k]);
      } else {
         p = nir_channel(b, s->coord, k);
         if (!u->unnormalized)
            p = nir_fmul(b, p, size[k]);
      }
      if (s->offset)
         p = nir_fadd(b, p, nir_channel(b, s->offset, k));
      if (linear) {
         nir_def *q = nir_fadd_imm(b, p, -TEX_CENTER);

         i[k][0] = nir_ffloor(b, q);
         w[k] = nir_fsub(b, q, i[k][0]);
         if (near) {
            i[k][0] = nir_bcsel(b, near, nir_ffloor(b, p), i[k][0]);
            w[k] = nir_bcsel(b, near, nir_imm_float(b, 0.0f), w[k]);
         }
         i[k][1] = nir_fadd_imm(b, i[k][0], 1.0f);
      } else {
         i[k][0] = nir_ffloor(b, p);
      }
      for (unsigned j = 0; j < 1 + linear && !f; j++)
         i[k][j] = wrap_index(b, i[k][j], size[k], (enum sgxv_wrap)u->wrap[k], &out[k][j]);
   }
   for (unsigned t = 0; t < (linear ? 1u << axes : 1); t++) {
      nir_def *at[SGXV_TEX_AXES], *past = NULL;

      for (unsigned k = 0; k < axes; k++) {
         const unsigned j = t >> k & 1;

         at[k] = i[k][j];
         if (out[k][j])
            past = past ? nir_ior(b, past, out[k][j]) : out[k][j];
      }
      v[t] = texel_read(b, r, at, size, level, f);
      if (past)
         v[t] = nir_bcsel(b, past, nir_imm_ivec4(b, u->border[0], u->border[1], u->border[2], u->border[3]), v[t]);
      if (s->ref)
         v[t] = compare(b, u, v[t], s->ref);
   }
   if (gather >= 0) {
      /* (i0, j1), (i1, j1), (i1, j0), (i0, j0) */
      static const unsigned order[SGXV_VEC4_COMPS] = {2, 3, 1, 0};
      nir_def *c[SGXV_VEC4_COMPS];

      for (unsigned k = 0; k < SGXV_VEC4_COMPS; k++)
         c[k] = nir_channel(b, s->ref ? v[order[k]] : swizzle(b, u, v[order[k]], u->swizzle), gather);
      return nir_vec(b, c, SGXV_VEC4_COMPS);
   }
   for (unsigned k = axes; linear && k-- > 0;)
      for (unsigned t = 0; t < 1u << k; t++)
         v[t] = nir_flrp(b, v[t], v[t + (1u << k)], nir_replicate(b, w[k], SGXV_VEC4_COMPS));
   return v[0];
}

/* a level by the sampler's filter: of a 3D image, or at a texel offset */
static nir_def *
sampler_level(nir_builder *b, const struct tex_read *r, const struct tex_srcs *s, nir_def *lod, nir_def *level)
{
   const struct sgxv_tex_unit *u = r->u;
   nir_def *c = s->coord, *v;

   if (s->offset || u->unnormalized) {
      nir_def *size[SGXV_TEX_AXES], *inv[SGXV_TEX_AXES];

      level_size(b, u, level, size);
      for (unsigned k = 0; k < unit_axes(u); k++)
         inv[k] = nir_frcp(b, size[k]);
      if (u->unnormalized) {
         c = s->offset ? nir_fadd(b, c, s->offset) : c;
         c = nir_fmul(b, c, nir_vec(b, inv, unit_axes(u)));
      } else {
         c = nir_ffma(b, s->offset, nir_vec(b, inv, unit_axes(u)), c);
      }
   }
   if (u->kind == SGXV_TEX_3D) {
      static const uint8_t wraps[] = {
         [SGXV_WRAP_REPEAT] = SGX_SLICE_WRAP_REPEAT,
         [SGXV_WRAP_MIRROR] = SGX_SLICE_WRAP_MIRROR,
         [SGXV_WRAP_CLAMP] = SGX_SLICE_WRAP_CLAMP,
      };
      nir_def *at[2], *weight, *snap = NULL;
      struct sgx_slices sl;

      unit_slices(u, &sl);
      for (unsigned k = 0; k < SGXV_TEX_AXES; k++)
         sl.wrap[k] = wraps[u->wrap[k]];
      sl.linear = u->min_linear || u->mag_linear;
      if (u->min_linear != u->mag_linear)
         snap = u->mag_linear ? nir_fgt_imm(b, lod, 0.0f) : nir_fle_imm(b, lod, 0.0f);
      const bool two = sgx_slice_coords(b, c, &sl, level ? nir_fadd_imm(b, level, sl.first) : NULL, snap, at,
                                        &weight);

      v = hw_read(b, r, at[0], NULL, NULL, NULL);
      if (two)
         v = nir_flrp(b, v, hw_read(b, r, at[1], NULL, NULL, NULL), nir_replicate(b, weight, SGXV_VEC4_COMPS));
   } else {
      v = layer_read(b, r, c, image_level(b, u, level), NULL);
   }
   v = decode(b, u, v);
   return s->ref ? compare(b, u, v, s->ref) : v;
}

/* a sample's texel */
static nir_def *
sample(nir_builder *b, const struct tex_read *r, const struct tex_srcs *s, const struct cube_face *f)
{
   const struct sgxv_tex_unit *u = r->u;
   const bool mips = u->levels > 1;
   /* the sampler's own level of detail: the instruction is the read */
   const bool plain = !u->own && u->kind != SGXV_TEX_3D && !u->own_lod && !s->ddx && !s->offset &&
                      !u->unnormalized;
   nir_def *lod, *level, *next, *mix, *v[2];
   const float top = MAX2(u->levels, 1) - 1.0f;

   if (plain) {
      nir_def *l = s->lod, *bias = s->bias;

      /* (one level: its level of detail picks the filter alone) */
      if (!mips && u->min_linear == u->mag_linear)
         l = bias = NULL;
      if (l && bias)
         l = nir_fadd(b, l, bias), bias = NULL;
      if (!l && b->shader->info.stage != MESA_SHADER_FRAGMENT)
         l = nir_imm_float(b, 0.0f), bias = NULL;
      if (!mips && l && b->shader->info.stage != MESA_SHADER_FRAGMENT)
         l = NULL;
      nir_def *t = decode(b, u, layer_read(b, r, s->coord, l, bias));

      return s->ref ? compare(b, u, t, s->ref) : t;
   }
   if (!mips && u->min_linear == u->mag_linear)
      return u->own ? own_level(b, r, s, NULL, NULL, f, -1) : sampler_level(b, r, s, NULL, NULL);
   lod = clamp_lod(b, u, sample_lod(b, u, s, f));
   if (!mips)
      return u->own ? own_level(b, r, s, lod, NULL, f, -1) : sampler_level(b, r, s, lod, NULL);
   level = nir_fmin(b, nir_fmax(b, lod, nir_imm_float(b, 0.0f)), nir_imm_float(b, top));
   /* a mipmap the texture unit walks, at the program's level of detail */
   if (!u->own && u->kind != SGXV_TEX_3D && !s->offset) {
      /* (under 0 it magnifies) */
      nir_def *l = nir_fmin(b, lod, nir_imm_float(b, top));
      nir_def *t = decode(b, u, layer_read(b, r, s->coord, u->base_level ? image_level(b, u, level) : l, NULL));

      return s->ref ? compare(b, u, t, s->ref) : t;
   }
   if (!u->mip_linear) {
      level = nir_ffloor(b, nir_fadd_imm(b, level, 0.5f));
      return u->own ? own_level(b, r, s, lod, level, f, -1) : sampler_level(b, r, s, lod, level);
   }
   mix = level;
   level = nir_ffloor(b, level);
   mix = nir_fsub(b, mix, level);
   next = nir_fmin(b, nir_fadd_imm(b, level, 1.0f), nir_imm_float(b, top));
   v[0] = u->own ? own_level(b, r, s, lod, level, f, -1) : sampler_level(b, r, s, lod, level);
   v[1] = u->own ? own_level(b, r, s, lod, next, f, -1) : sampler_level(b, r, s, lod, next);
   return nir_flrp(b, v[0], v[1], nir_replicate(b, mix, SGXV_VEC4_COMPS));
}

/* ---- buffers ---- */

/* a texel buffer's texel: its words loaded from memory and unpacked; past the end, 0 */
static nir_def *
buffer_fetch(nir_builder *b, const struct sgxv_tex_unit *u, nir_def *i)
{
   const enum pipe_format f = (enum pipe_format)u->buffer_format;
   const unsigned bytes = f ? util_format_get_blocksize(f) : 0;
   const unsigned words = DIV_ROUND_UP(bytes, sizeof(uint32_t));
   nir_def *in, *at, *v;

   if (!bytes)
      return nir_imm_ivec4(b, 0, 0, 0, 0);
   in = nir_ult(b, i, nir_imm_int(b, u->elements));
   at = nir_imul_imm(b, nir_bcsel(b, in, i, nir_imm_int(b, 0)), bytes);
   at = nir_iadd_imm(b, at, u->t[SGX544_TEX_BASE_WORD]);
   /* (in the buffer whatever the index, so a branch around it can be flattened) */
   v = sgxv_load_words(b, words, bytes < sizeof(uint32_t) ? nir_iand_imm(b, at, ~3u) : at, NULL, 0);
   if (bytes < sizeof(uint32_t))
      v = nir_ushr(b, v, nir_ishl_imm(b, nir_iand_imm(b, at, 3u), 3));
   v = sgxv_unpack_rgba(b, v, f);
   return nir_bcsel(b, in, v, nir_imm_ivec4(b, 0, 0, 0, 0));
}

/* ---- the pass ---- */

static nir_def *
query(nir_builder *b, const struct sgxv_tex_unit *u, const nir_tex_instr *tex, nir_def *lod)
{
   nir_def *c[SGXV_VEC4_COMPS], *size[SGXV_TEX_AXES];
   unsigned n = 0;

   if (tex->sampler_dim == GLSL_SAMPLER_DIM_BUF)
      return nir_imm_int(b, u->elements);
   if (tex->op == nir_texop_query_levels)
      return nir_imm_int(b, MAX2(u->levels, 1));
   if (tex->op != nir_texop_txs)
      return nir_imm_int(b, MAX2(u->samples, 1)); /* (texture_samples) */
   level_size(b, u, lod ? nir_i2f32(b, lod) : NULL, size);
   for (unsigned k = 0; k < tex->def.num_components - tex->is_array; k++)
      c[n++] = nir_f2i32(b, size[k]);
   if (tex->is_array)
      c[n++] = nir_imm_int(b, MAX2(u->layers, 1));
   return nir_vec(b, c, n);
}

static bool
lower_tex_instr(nir_builder *b, nir_tex_instr *tex, void *data)
{
   const struct tex_ctx *ctx = data;
   const struct sgxv_tex_unit *u = &ctx->units[tex->texture_index];
   struct tex_read r = {.u = u, .unit = tex->texture_index};
   struct tex_srcs s = {0};
   nir_def *res, *proj = NULL, *min_lod = NULL;
   struct cube_face face, *f = NULL;

   b->cursor = nir_before_instr(&tex->instr);
   for (unsigned k = 0; k < tex->num_srcs; k++) {
      nir_def *v = tex->src[k].src.ssa;

      switch (tex->src[k].src_type) {
      case nir_tex_src_coord:
         s.coord = v;
         break;
      case nir_tex_src_projector:
         proj = v;
         break;
      case nir_tex_src_comparator:
         s.ref = v;
         break;
      case nir_tex_src_offset:
         s.offset = nir_i2f32(b, v);
         break;
      case nir_tex_src_bias:
         s.bias = v;
         break;
      case nir_tex_src_lod:
         s.lod = v;
         break;
      case nir_tex_src_ddx:
         s.ddx = v;
         break;
      case nir_tex_src_ddy:
         s.ddy = v;
         break;
      case nir_tex_src_min_lod:
         min_lod = v;
         break;
      default:
         break;
      }
   }
   if (tex->op == nir_texop_txs || tex->op == nir_texop_query_levels || tex->op == nir_texop_texture_samples) {
      nir_def_replace(&tex->def, query(b, u, tex, s.lod));
      return true;
   }
   if (tex->sampler_dim == GLSL_SAMPLER_DIM_BUF) {
      nir_def_replace(&tex->def, nir_trim_vector(b, buffer_fetch(b, u, nir_channel(b, s.coord, 0)), tex->def.num_components));
      return true;
   }

   /* (a multisampled image's texel, of whichever sample: SGXV_SAMPLES) */
   const bool fetch = tex->op == nir_texop_txf || tex->op == nir_texop_txf_ms;
   /* the instruction's own axes: a 1D image is a texel high, a cube's coordinate a direction */
   const unsigned n = tex->sampler_dim == GLSL_SAMPLER_DIM_1D ? 1 : tex->sampler_dim == GLSL_SAMPLER_DIM_3D ||
                      tex->sampler_dim == GLSL_SAMPLER_DIM_CUBE ? 3 : 2;

   /* (a layer the view has one of alone needs none; a level query's coordinate has no layer) */
   if (tex->is_array && u->layers > 1 && tex->op != nir_texop_lod && s.coord->num_components > n) {
      nir_def *z = nir_channel(b, s.coord, n), *l = layer_index(b, u, z, fetch);

      if (b->shader->info.stage == MESA_SHADER_FRAGMENT && !tex->instr.block->divergent &&
          scalar_divergent(nir_get_scalar(s.coord, n), DIVERGENT_DEPTH)) {
         nir_def *zq[4];

         quad_values(b, fetch ? nir_i2f32(b, l) : z, zq);
         r.layer = l;
         for (unsigned q = 0; q < ARRAY_SIZE(zq); q++)
            r.layer_q[q] = layer_index(b, u, zq[q], false);
      } else {
         r.at = nir_imul_imm(b, l, u->layer_stride);
      }
   }
   s.coord = nir_trim_vector(b, s.coord, n);
   if (proj) {
      nir_def *inv = nir_frcp(b, proj);

      s.coord = nir_fmul(b, s.coord, nir_replicate(b, inv, n));
      if (s.ref)
         s.ref = nir_fmul(b, s.ref, inv);
   }
   if (n == 1) {
      nir_def *zero = nir_imm_float(b, 0.0f);

      s.coord = nir_vec2(b, s.coord, fetch ? nir_imm_int(b, 0) : nir_imm_float(b, TEX_CENTER));
      if (s.offset)
         s.offset = nir_vec2(b, s.offset, zero);
      if (s.ddx) {
         s.ddx = nir_vec2(b, s.ddx, zero);
         s.ddy = nir_vec2(b, s.ddy, zero);
      }
   }
   if (s.ref && u->unorm_depth)
      s.ref = nir_fmin(b, nir_fmax(b, s.ref, nir_imm_float(b, 0.0f)), nir_imm_float(b, 1.0f));
   /* (a sample's MinLod: below the image's first level it does nothing) */
   if (min_lod && (u->levels <= 1 || tex->op == nir_texop_lod))
      min_lod = NULL;
   if (u->kind == SGXV_TEX_CUBE && (u->own || u->own_lod || s.ddx || min_lod || tex->op == nir_texop_lod ||
                                    tex->op == nir_texop_tg4)) {
      face = cube_face(b, s.coord);
      f = &face;
   }
   /* A sample's MinLod (SPIR-V's operand): the level of detail worked out here, no lower than it, read as
    * an explicit one (the sampler's bias taken off, as sample_lod adds it again; its limits then apply) */
   if (min_lod && !fetch) {
      nir_def *lod = nir_fmax(b, sample_lod(b, u, &s, f), min_lod);

      s.lod = u->bias != 0.0f ? nir_fadd_imm(b, lod, -u->bias) : lod;
      s.bias = s.ddx = s.ddy = NULL;
   }

   if (fetch) {
      nir_def *i[SGXV_TEX_AXES], *size[SGXV_TEX_AXES];
      nir_def *level = s.lod && u->levels > 1 ? nir_i2f32(b, s.lod) : NULL;
      nir_def *c = nir_i2f32(b, s.coord);

      if (s.offset)
         c = nir_fadd(b, c, s.offset);
      level_size(b, u, level, size);
      for (unsigned k = 0; k < unit_axes(u); k++)
         i[k] = k < c->num_components ? nir_channel(b, c, k) : nir_imm_float(b, 0.0f);
      res = swizzle(b, u, texel_read(b, &r, i, size, level, NULL), u->swizzle);
   } else if (tex->op == nir_texop_lod) {
      nir_def *lod = sample_lod(b, u, &s, f);
      nir_def *level = nir_fmin(b, nir_fmax(b, clamp_lod(b, u, lod), nir_imm_float(b, 0.0f)),
                                nir_imm_float(b, MAX2(u->levels, 1) - 1.0f));

      if (!u->mip_linear)
         level = nir_ffloor(b, nir_fadd_imm(b, level, 0.5f));
      res = nir_vec4(b, level, lod, level, lod);
   } else if (tex->op == nir_texop_tg4) {
      res = own_level(b, &r, &s, NULL, NULL, f, s.ref ? 0 : tex->component);
   } else {
      res = sample(b, &r, &s, f);
      if (!s.ref)
         res = swizzle(b, u, res, u->swizzle);
   }
   nir_def_replace(&tex->def, nir_trim_vector(b, res, tex->def.num_components));
   return true;
}

bool
sgxv_lower_tex(nir_shader *nir, const struct sgxv_tex_unit units[SGXV_TEX_UNITS_MAX])
{
   struct tex_ctx ctx = {.units = units};
   bool progress = false, arrays = false;

   nir_foreach_function_impl (impl, nir)
      nir_foreach_block (block, impl)
         nir_foreach_instr (instr, block)
            arrays |= instr->type == nir_instr_type_tex && nir_instr_as_tex(instr)->is_array;
   if (arrays)
      nir_divergence_analysis(nir);
   NIR_PASS(progress, nir, nir_shader_tex_pass, lower_tex_instr, nir_metadata_control_flow, &ctx);
   return progress;
}
