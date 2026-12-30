/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * 2D textures on the SGX544: layout and texture words (sgx_tex544.h).
 * sgx544-a31.md round 45 has every layout rule and word below from texel-by-texel
 * reads of the stock driver's textures and frames that sampled right.
 */
#include <string.h>

#include "util/format/u_format.h"
#include "util/format_srgb.h"
#include "util/half_float.h"
#include "util/u_debug.h"
#include "util/u_math.h"

#include "sgx_tex544.h"

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

/* the texel-by-texel encoder in place of the block one */
#define TEX_ENCODE_REF_ENV "SGX_TEX_ENCODE_REF"
DEBUG_GET_ONCE_BOOL_OPTION(sgx_tex_encode_ref, TEX_ENCODE_REF_ENV, false)

/* SGX_NPOT_CHAIN=0: each level of a chain padded by its own size, as before (sgx544_tex_level_pad) */
#define TEX_NPOT_CHAIN_ENV "SGX_NPOT_CHAIN"
DEBUG_GET_ONCE_BOOL_OPTION(sgx_npot_chain, TEX_NPOT_CHAIN_ENV, true)
/* SGX_NPOT_CHAIN_END=0: an NPOT chain ends with GL's 1 x 1 level (sgx544_tex_chain_end) */
#define TEX_NPOT_CHAIN_END_ENV "SGX_NPOT_CHAIN_END"
DEBUG_GET_ONCE_BOOL_OPTION(sgx_npot_chain_end, TEX_NPOT_CHAIN_END_ENV, true)

/* the twiddle's interleave: each coordinate bit takes two index bits, y the
 * lower one (round 45, "Q3") */
#define TWIDDLE_STEP_BITS      2u
#define TWIDDLE_Y_BIT          0u
#define TWIDDLE_X_BIT          1u
#define BIT_VAL_ONE            1u

/* the fields of a texel's or a block's bytes */
#define RGBA_ALPHA_BYTE        3u    /* the X byte of an RGBX texel */
#define BGRA_BLUE_BYTE         0u    /* a B, G, R, A word's bytes */
#define BGRA_GREEN_BYTE        1u
#define BGRA_RED_BYTE          2u
#define WIDEN8_RED_BYTE        0u    /* an R8 or RG8 texel's bytes (widen8) */
#define WIDEN8_GREEN_BYTE      1u
#define ZF32_DEPTH_BYTES         4u /* a Z32F texel */
#define ZF32_DEPTH_STENCIL_BYTES 8u /* a Z32F_S8X24 texel: the float, then the stencil's byte */
#define ZF32_STENCIL_BYTE        4u
#define Z24_DEPTH_MAX            0xffffffu /* Z24S8's depth, b0-23 */
#define Z24_STENCIL_SHIFT        24u
#define RGBA_ALPHA_VAL_OPAQUE  0xffu
#define ETC1_HALF_BYTES        4u    /* an ETC1 block's two 32-bit halves */
#define ETC1_HALVES            2u
#define ETC1_HDR_R_BYTE        0u    /* the header bytes holding the red and blue base colors */
#define ETC1_HDR_B_BYTE        2u
#define ETC1_BLOCK_TEXELS      4u    /* a block spans 4 x 4 texels */

/* the formats the sampler has a word for (round 45, "Q2"); 4444 and 5551 are
 * the ushort rotated, ARGB4444 and ARGB1555, as gallium's B4G4R4A4 and
 * B5G5R5A1 already hold them */
static const struct {
   enum pipe_format format;
   struct sgx544_tex_fmt f;
} formats[] = {
   {PIPE_FORMAT_R8G8B8A8_UNORM,
    {SGX544_T1_FORMAT_VAL_RGBA8888, SGX544_T3_SELECT_VAL_RGBA, false, false, 4, 1, 1}},
   /* an sRGB format is its linear twin here: the fragment program decodes
    * what it samples (nir_lower_tex's lower_srgb, sgx_usse2_specialize's key) */
   {PIPE_FORMAT_R8G8B8A8_SRGB,
    {SGX544_T1_FORMAT_VAL_RGBA8888, SGX544_T3_SELECT_VAL_RGBA, false, false, 4, 1, 1}},
   /* the bytes as they are: a B, G, R, A texture reads back in the color output's own order */
   {PIPE_FORMAT_B8G8R8A8_UNORM,
    {SGX544_T1_FORMAT_VAL_RGBA8888, SGX544_T3_SELECT_VAL_RGBA, false, false, 4, 1, 1}},
   {PIPE_FORMAT_B8G8R8A8_SRGB,
    {SGX544_T1_FORMAT_VAL_RGBA8888, SGX544_T3_SELECT_VAL_RGBA, false, false, 4, 1, 1}},
   {PIPE_FORMAT_B8G8R8X8_UNORM,
    {SGX544_T1_FORMAT_VAL_RGBA8888, SGX544_T3_SELECT_VAL_RGBA, false, true, 4, 1, 1}},
   {PIPE_FORMAT_B8G8R8X8_SRGB,
    {SGX544_T1_FORMAT_VAL_RGBA8888, SGX544_T3_SELECT_VAL_RGBA, false, true, 4, 1, 1}},
   {PIPE_FORMAT_R8G8B8X8_UNORM,
    {SGX544_T1_FORMAT_VAL_RGBA8888, SGX544_T3_SELECT_VAL_RGBA, false, true, 4, 1, 1}},
   {PIPE_FORMAT_R8G8B8X8_SRGB,
    {SGX544_T1_FORMAT_VAL_RGBA8888, SGX544_T3_SELECT_VAL_RGBA, false, true, 4, 1, 1}},
   {PIPE_FORMAT_B5G6R5_UNORM,
    {SGX544_T1_FORMAT_VAL_RGB565, SGX544_T3_SELECT_VAL_PACKED16, false, false, 2, 1, 1}},
   {PIPE_FORMAT_B4G4R4A4_UNORM,
    {SGX544_T1_FORMAT_VAL_ARGB4444, SGX544_T3_SELECT_VAL_PACKED16, false, false, 2, 1, 1}},
   {PIPE_FORMAT_B5G5R5A1_UNORM,
    {SGX544_T1_FORMAT_VAL_ARGB1555, SGX544_T3_SELECT_VAL_PACKED16, false, false, 2, 1, 1}},
   {PIPE_FORMAT_L8A8_UNORM,
    {SGX544_T1_FORMAT_VAL_LA88, SGX544_T3_SELECT_VAL_L_TO_RGB_A, false, false, 2, 1, 1}},
   {PIPE_FORMAT_L8A8_SRGB,
    {SGX544_T1_FORMAT_VAL_LA88, SGX544_T3_SELECT_VAL_L_TO_RGB_A, false, false, 2, 1, 1}},
   {PIPE_FORMAT_L8_UNORM,
    {SGX544_T1_FORMAT_VAL_L8_A8_OTHER, SGX544_T3_SELECT_VAL_L_TO_RGB_A1, false, false, 1, 1, 1}},
   {PIPE_FORMAT_L8_SRGB,
    {SGX544_T1_FORMAT_VAL_L8_A8_OTHER, SGX544_T3_SELECT_VAL_L_TO_RGB_A1, false, false, 1, 1, 1}},
   {PIPE_FORMAT_A8_UNORM,
    {SGX544_T1_FORMAT_VAL_L8_A8_OTHER, SGX544_T3_SELECT_VAL_A_ALONE, false, false, 1, 1, 1}},
   /* a 24-bit depth texture (sampled, not drawn into): its four bytes as an 8888 texel, the
    * depth's high byte where the color has red, put back together and compared in the
    * fragment program (sgx_program.c lower_z24_unpack); the sampler has no depth format */
   {PIPE_FORMAT_Z24X8_UNORM,
    {SGX544_T1_FORMAT_VAL_RGBA8888, SGX544_T3_SELECT_VAL_RGBA, false, false, 4, 1, 1}},
   {PIPE_FORMAT_Z24_UNORM_S8_UINT,
    {SGX544_T1_FORMAT_VAL_RGBA8888, SGX544_T3_SELECT_VAL_RGBA, false, false, 4, 1, 1}},
   /* a float depth texture the same way, its depth at 24 bits (the ISP and the ZLS keep float32
    * depth whatever the format, sgx544-a31.md Q1's DF32: only the sampled copy narrows it) */
   {PIPE_FORMAT_Z32_FLOAT,
    {SGX544_T1_FORMAT_VAL_RGBA8888, SGX544_T3_SELECT_VAL_RGBA, false, false, 4, 1, 1, 0, 0, 0, 0, 0,
     ZF32_DEPTH_BYTES}},
   {PIPE_FORMAT_Z32_FLOAT_S8X24_UINT,
    {SGX544_T1_FORMAT_VAL_RGBA8888, SGX544_T3_SELECT_VAL_RGBA, false, false, 4, 1, 1, 0, 0, 0, 0, 0,
     ZF32_DEPTH_STENCIL_BYTES}},
   {PIPE_FORMAT_R16G16B16A16_FLOAT,
    {SGX544_T1_FORMAT_VAL_F16X4, SGX544_T3_SELECT_VAL_RGBA, false, false, 8, 1, 1}},
   {PIPE_FORMAT_L16A16_FLOAT,
    {SGX544_T1_FORMAT_VAL_F16F16, SGX544_T3_SELECT_VAL_L_TO_RGB_A, false, false, 4, 1, 1}},
   {PIPE_FORMAT_L16_FLOAT,
    {SGX544_T1_FORMAT_VAL_F16, SGX544_T3_SELECT_VAL_L_TO_RGB_A1, false, false, 2, 1, 1}},
   {PIPE_FORMAT_A16_FLOAT,
    {SGX544_T1_FORMAT_VAL_F16, SGX544_T3_SELECT_VAL_A_ALONE, false, false, 2, 1, 1}},
   /* OpenGL ES 3.0's (sgx544_tex_is_es3). R8 and RG8 read as luminance and alpha, and the rest
    * as they are stored: sgx544_tex_view_swizzle puts the channels right */
   {PIPE_FORMAT_R8_UNORM,
    {SGX544_T1_FORMAT_VAL_L8_A8_OTHER, SGX544_T3_SELECT_VAL_L_TO_RGB_A1, false, false, 1, 1, 1}},
   {PIPE_FORMAT_R8G8_UNORM,
    {SGX544_T1_FORMAT_VAL_LA88, SGX544_T3_SELECT_VAL_L_TO_RGB_A, false, false, 2, 1, 1}},
   /* EXT_texture_sRGB_R8 and _RG8: the same bytes as their linear twins, decoded by the fragment
    * program after the view's swizzle has put the channels right (nir_lower_tex's lower_srgb) */
   {PIPE_FORMAT_R8_SRGB,
    {SGX544_T1_FORMAT_VAL_L8_A8_OTHER, SGX544_T3_SELECT_VAL_L_TO_RGB_A1, false, false, 1, 1, 1}},
   {PIPE_FORMAT_R8G8_SRGB,
    {SGX544_T1_FORMAT_VAL_LA88, SGX544_T3_SELECT_VAL_L_TO_RGB_A, false, false, 2, 1, 1}},
   {PIPE_FORMAT_R16_FLOAT,
    {SGX544_T1_FORMAT_VAL_F16, SGX544_T3_SELECT_VAL_AS_STORED, false, false, 2, 1, 1}},
   {PIPE_FORMAT_R16G16_FLOAT,
    {SGX544_T1_FORMAT_VAL_F16F16, SGX544_T3_SELECT_VAL_AS_STORED, false, false, 4, 1, 1}},
   {PIPE_FORMAT_R16G16B16X16_FLOAT,
    {SGX544_T1_FORMAT_VAL_F16X4, SGX544_T3_SELECT_VAL_AS_STORED, false, false, 8, 1, 1}},
   {PIPE_FORMAT_R32_FLOAT,
    {SGX544_T1_FORMAT_VAL_F32, SGX544_T3_SELECT_VAL_AS_STORED, false, false, 4, 1, 1}},
   {PIPE_FORMAT_R32G32_FLOAT,
    {SGX544_T1_FORMAT_VAL_F32F32, SGX544_T3_SELECT_VAL_AS_STORED, false, false, 8, 1, 1}},
   /* no four-channel F32 code is known: two F32F32 planes, R, G then B, A (OES_texture_float) */
   {PIPE_FORMAT_R32G32B32A32_FLOAT,
    {SGX544_T1_FORMAT_VAL_F32F32, SGX544_T3_SELECT_VAL_AS_STORED, false, false, 8, 1, 1, 0, 0, 0,
     SGX544_TEX_HALVES_RGBA32F}},
   {PIPE_FORMAT_R11G11B10_FLOAT,
    {SGX544_T1_FORMAT_VAL_R11G11B10F, SGX544_T3_SELECT_VAL_AS_STORED, false, false, 4, 1, 1}},
   {PIPE_FORMAT_R9G9B9E5_FLOAT,
    {SGX544_T1_FORMAT_VAL_RGB9E5, SGX544_T3_SELECT_VAL_AS_STORED, false, false, 4, 1, 1}},
   {PIPE_FORMAT_R10G10B10A2_UNORM,
    {SGX544_T1_FORMAT_VAL_UNORM10X3_2, SGX544_T3_SELECT_VAL_AS_STORED, false, false, 4, 1, 1}},
   /* its signed bytes become half floats (put_snorm8) */
   {PIPE_FORMAT_R8_SNORM,
    {SGX544_T1_FORMAT_VAL_F16, SGX544_T3_SELECT_VAL_AS_STORED, false, false, 2, 1, 1, 1}},
   {PIPE_FORMAT_R8G8_SNORM,
    {SGX544_T1_FORMAT_VAL_F16F16, SGX544_T3_SELECT_VAL_AS_STORED, false, false, 4, 1, 1, 2}},
   {PIPE_FORMAT_R8G8B8A8_SNORM,
    {SGX544_T1_FORMAT_VAL_F16X4, SGX544_T3_SELECT_VAL_AS_STORED, false, false, 8, 1, 1, 4}},
   /* 16-bit norm: what st keeps EAC R11 and RG11 as, without asking. No signed 16-bit code is known,
    * so signed ones become half floats too, whose 11 bits hold EAC's (put_snorm16) */
   {PIPE_FORMAT_R16_UNORM,
    {SGX544_T1_FORMAT_VAL_UNORM16, SGX544_T3_SELECT_VAL_AS_STORED, false, false, 2, 1, 1}},
   {PIPE_FORMAT_R16G16_UNORM,
    {SGX544_T1_FORMAT_VAL_UNORM16X2, SGX544_T3_SELECT_VAL_AS_STORED, false, false, 4, 1, 1}},
   {PIPE_FORMAT_R16_SNORM,
    {.t1_format = SGX544_T1_FORMAT_VAL_F16, .t3_select = SGX544_T3_SELECT_VAL_AS_STORED, .unit_bytes = 2,
     .block_w = 1, .block_h = 1, .snorm16 = 1}},
   {PIPE_FORMAT_R16G16_SNORM,
    {.t1_format = SGX544_T1_FORMAT_VAL_F16F16, .t3_select = SGX544_T3_SELECT_VAL_AS_STORED, .unit_bytes = 4,
     .block_w = 1, .block_h = 1, .snorm16 = 2}},
   /* integers, sampled as unorm (sgx544_tex_int_texel) */
   {PIPE_FORMAT_R8_UINT,
    {SGX544_T1_FORMAT_VAL_L8_A8_OTHER, SGX544_T3_SELECT_VAL_L_TO_RGB_A1, false, false, 1, 1, 1}},
   {PIPE_FORMAT_R8_SINT,
    {SGX544_T1_FORMAT_VAL_L8_A8_OTHER, SGX544_T3_SELECT_VAL_L_TO_RGB_A1, false, false, 1, 1, 1}},
   {PIPE_FORMAT_R8G8_UINT,
    {SGX544_T1_FORMAT_VAL_LA88, SGX544_T3_SELECT_VAL_L_TO_RGB_A, false, false, 2, 1, 1}},
   {PIPE_FORMAT_R8G8_SINT,
    {SGX544_T1_FORMAT_VAL_LA88, SGX544_T3_SELECT_VAL_L_TO_RGB_A, false, false, 2, 1, 1}},
   {PIPE_FORMAT_R8G8B8A8_UINT,
    {SGX544_T1_FORMAT_VAL_RGBA8888, SGX544_T3_SELECT_VAL_RGBA, false, false, 4, 1, 1}},
   {PIPE_FORMAT_R8G8B8A8_SINT,
    {SGX544_T1_FORMAT_VAL_RGBA8888, SGX544_T3_SELECT_VAL_RGBA, false, false, 4, 1, 1}},
   {PIPE_FORMAT_R16_UINT,
    {SGX544_T1_FORMAT_VAL_UNORM16, SGX544_T3_SELECT_VAL_AS_STORED, false, false, 2, 1, 1}},
   {PIPE_FORMAT_R16_SINT,
    {SGX544_T1_FORMAT_VAL_UNORM16, SGX544_T3_SELECT_VAL_AS_STORED, false, false, 2, 1, 1}},
   {PIPE_FORMAT_R16G16_UINT,
    {SGX544_T1_FORMAT_VAL_UNORM16X2, SGX544_T3_SELECT_VAL_AS_STORED, false, false, 4, 1, 1}},
   {PIPE_FORMAT_R16G16_SINT,
    {SGX544_T1_FORMAT_VAL_UNORM16X2, SGX544_T3_SELECT_VAL_AS_STORED, false, false, 4, 1, 1}},
   {PIPE_FORMAT_R16G16B16A16_UINT,
    {SGX544_T1_FORMAT_VAL_UNORM16X2, SGX544_T3_SELECT_VAL_AS_STORED, false, false, 4, 1, 1, 0, 0, 0,
     SGX544_TEX_HALVES_RGBA16}},
   {PIPE_FORMAT_R16G16B16A16_SINT,
    {SGX544_T1_FORMAT_VAL_UNORM16X2, SGX544_T3_SELECT_VAL_AS_STORED, false, false, 4, 1, 1, 0, 0, 0,
     SGX544_TEX_HALVES_RGBA16}},
   {PIPE_FORMAT_R10G10B10A2_UINT,
    {SGX544_T1_FORMAT_VAL_UNORM10X3_2, SGX544_T3_SELECT_VAL_AS_STORED, false, false, 4, 1, 1}},
   /* 32-bit integers as the float codes: 0x12 and 0x1e return every bit of a NEAREST texel, NaN,
    * denormal and all-ones patterns too (sgx544-a31.md, sgx_gl21_544 texbits), so the program takes
    * the words as they come (SGX544_INT_TEXEL_W32); RGBA32 as RGBA32F is, two F32F32 planes */
   {PIPE_FORMAT_R32_UINT,
    {SGX544_T1_FORMAT_VAL_F32, SGX544_T3_SELECT_VAL_AS_STORED, false, false, 4, 1, 1}},
   {PIPE_FORMAT_R32_SINT,
    {SGX544_T1_FORMAT_VAL_F32, SGX544_T3_SELECT_VAL_AS_STORED, false, false, 4, 1, 1}},
   {PIPE_FORMAT_R32G32_UINT,
    {SGX544_T1_FORMAT_VAL_F32F32, SGX544_T3_SELECT_VAL_AS_STORED, false, false, 8, 1, 1}},
   {PIPE_FORMAT_R32G32_SINT,
    {SGX544_T1_FORMAT_VAL_F32F32, SGX544_T3_SELECT_VAL_AS_STORED, false, false, 8, 1, 1}},
   {PIPE_FORMAT_R32G32B32A32_UINT,
    {SGX544_T1_FORMAT_VAL_F32F32, SGX544_T3_SELECT_VAL_AS_STORED, false, false, 8, 1, 1, 0, 0, 0,
     SGX544_TEX_HALVES_RGBA32}},
   {PIPE_FORMAT_R32G32B32A32_SINT,
    {SGX544_T1_FORMAT_VAL_F32F32, SGX544_T3_SELECT_VAL_AS_STORED, false, false, 8, 1, 1, 0, 0, 0,
     SGX544_TEX_HALVES_RGBA32}},
   {PIPE_FORMAT_ETC1_RGB8,
    {SGX544_T1_FORMAT_VAL_ETC1, SGX544_T3_SELECT_VAL_RGBA, true, false, 8, ETC1_BLOCK_TEXELS,
     ETC1_BLOCK_TEXELS}},
};

bool
sgx544_tex_format(enum pipe_format format, struct sgx544_tex_fmt *out)
{
   for (unsigned i = 0; i < sizeof(formats) / sizeof(formats[0]); i++) {
      if (formats[i].format == format) {
         if (out)
            *out = formats[i].f;
         return true;
      }
   }
   return false;
}

/* an sRGB texel kept decoded: four bytes become four half floats */
#define SRGB_HALF_SRC_BYTES  4u
#define SRGB_HALF_UNIT_BYTES 8u
#define SRGB_HALF_R_SRC_BYTES  1u /* R8_SRGB */
#define SRGB_HALF_RG_SRC_BYTES 2u /* R8G8_SRGB */
#define SRGB_CHANNELS        3u /* (alpha is linear) */

static bool srgb_half_on;

void
sgx544_tex_set_srgb_half(bool on)
{
   srgb_half_on = on;
}

static bool
srgb_8888(const struct pipe_resource *prsc)
{
   if (!srgb_half_on || !prsc ||
       (prsc->bind & (PIPE_BIND_DISPLAY_TARGET | PIPE_BIND_SCANOUT | PIPE_BIND_SHARED)))
      return false;
   switch (prsc->format) {
   case PIPE_FORMAT_R8G8B8A8_SRGB:
   case PIPE_FORMAT_R8G8B8X8_SRGB:
   case PIPE_FORMAT_B8G8R8A8_SRGB:
   case PIPE_FORMAT_B8G8R8X8_SRGB:
   /* EXT_texture_sRGB_R8 and _RG8: one or two bytes become four half floats, R, G, 0, 1 (never
    * targets: sgx_resource_create) */
   case PIPE_FORMAT_R8_SRGB:
   case PIPE_FORMAT_R8G8_SRGB:
      return true;
   default:
      return false;
   }
}

/* (an array is never drawn into, whatever st binds it as: sgx_tex544_layout) */
static bool
srgb_target(const struct pipe_resource *prsc)
{
   return !sgx544_tex_is_array(prsc->target) && (prsc->bind & PIPE_BIND_RENDER_TARGET);
}

bool
sgx544_tex_srgb_half(const struct pipe_resource *prsc)
{
   return srgb_8888(prsc) && !srgb_target(prsc);
}

bool
sgx544_tex_copy_half(const struct pipe_resource *prsc, enum pipe_format view)
{
   return srgb_8888(prsc) && srgb_target(prsc) && util_format_is_srgb(view);
}

static bool rt8_on;

void
sgx544_tex_set_rt8(bool on)
{
   rt8_on = on;
}

bool
sgx544_tex_rt8(const struct pipe_resource *prsc)
{
   return rt8_on && prsc &&
          (prsc->format == PIPE_FORMAT_R8_UNORM || prsc->format == PIPE_FORMAT_R8G8_UNORM) &&
          (prsc->bind & PIPE_BIND_RENDER_TARGET) &&
          !(prsc->bind & (PIPE_BIND_DISPLAY_TARGET | PIPE_BIND_SCANOUT | PIPE_BIND_SHARED)) &&
          (prsc->target == PIPE_TEXTURE_2D || prsc->target == PIPE_TEXTURE_RECT) &&
          prsc->array_size == 1 && prsc->nr_samples <= 1;
}

enum pipe_format
sgx544_tex_view_stored(const struct pipe_resource *prsc, enum pipe_format view)
{
   if (sgx544_tex_srgb_half(prsc))
      return PIPE_FORMAT_R16G16B16A16_FLOAT;
   if (sgx544_tex_rt8(prsc))
      return PIPE_FORMAT_B8G8R8A8_UNORM;
   return view;
}

static void
srgb_half_format(enum pipe_format fo, struct sgx544_tex_fmt *out)
{
   *out = (struct sgx544_tex_fmt){
      .t1_format = SGX544_T1_FORMAT_VAL_F16X4,
      .t3_select = SGX544_T3_SELECT_VAL_RGBA,
      .force_alpha = fo == PIPE_FORMAT_R8G8B8X8_SRGB || fo == PIPE_FORMAT_B8G8R8X8_SRGB,
      .unit_bytes = SRGB_HALF_UNIT_BYTES,
      .block_w = 1,
      .block_h = 1,
      .srgb_half = fo == PIPE_FORMAT_R8_SRGB     ? SGX544_SRGB_HALF_R
                   : fo == PIPE_FORMAT_R8G8_SRGB ? SGX544_SRGB_HALF_RG
                   : sgx544_tex_bgr_order(fo)    ? SGX544_SRGB_HALF_BGRA
                                                 : SGX544_SRGB_HALF_RGBA,
   };
}

bool
sgx544_tex_srgb_half_format(enum pipe_format fo, struct sgx544_tex_fmt *out)
{
   switch (fo) {
   case PIPE_FORMAT_R8G8B8A8_SRGB:
   case PIPE_FORMAT_R8G8B8X8_SRGB:
   case PIPE_FORMAT_B8G8R8A8_SRGB:
   case PIPE_FORMAT_B8G8R8X8_SRGB:
   case PIPE_FORMAT_R8_SRGB:
   case PIPE_FORMAT_R8G8_SRGB:
      break;
   default:
      return false;
   }
   if (out)
      srgb_half_format(fo, out);
   return true;
}

bool
sgx544_tex_res_format(const struct pipe_resource *prsc, struct sgx544_tex_fmt *out)
{
   if (sgx544_tex_rt8(prsc)) {
      if (!sgx544_tex_format(PIPE_FORMAT_B8G8R8A8_UNORM, out))
         return false;
      if (out)
         out->widen8 = util_format_get_blocksize(prsc->format);
      return true;
   }
   if (!sgx544_tex_srgb_half(prsc))
      return sgx544_tex_format(prsc->format, out);
   if (out)
      srgb_half_format(prsc->format, out);
   return true;
}

bool
sgx544_tex_copy_format(const struct pipe_resource *prsc, bool half, struct sgx544_tex_fmt *out)
{
   if (!half)
      return sgx544_tex_res_format(prsc, out);
   srgb_half_format(prsc->format, out);
   return true;
}

bool
sgx544_tex_bgr_order(enum pipe_format format)
{
   switch (format) {
   case PIPE_FORMAT_B8G8R8A8_UNORM:
   case PIPE_FORMAT_B8G8R8A8_SRGB:
   case PIPE_FORMAT_B8G8R8X8_UNORM:
   case PIPE_FORMAT_B8G8R8X8_SRGB:
   /* (not 565, 4444 and 5551: T3's SELECT_VAL_PACKED16 returns red first) */
   case PIPE_FORMAT_ETC1_RGB8:
   /* (a 24-bit depth word read as B, G, R, A: the depth's bytes from low to high) */
   case PIPE_FORMAT_Z24X8_UNORM:
   case PIPE_FORMAT_Z24_UNORM_S8_UINT:
   /* (and a float depth, stored as that word: sgx544_tex_fmt.zf32) */
   case PIPE_FORMAT_Z32_FLOAT:
   case PIPE_FORMAT_Z32_FLOAT_S8X24_UINT:
      return true;
   /* (565, 4444 and 5551 come back R, G, B, A, though blue is in their low bits: the tablet,
    * packed and as F32, sgx_gl21_544 packed3d, 2026-12-21. Only volumes have such texels, st keeps
    * 2D textures and cube maps of these formats as 8888) */
   default:
      return false;
   }
}

bool
sgx544_tex_is_z24(enum pipe_format format)
{
   /* (and the float depths stored as one: sgx544_tex_fmt.zf32) */
   return format == PIPE_FORMAT_Z24X8_UNORM || format == PIPE_FORMAT_Z24_UNORM_S8_UINT ||
          format == PIPE_FORMAT_Z32_FLOAT || format == PIPE_FORMAT_Z32_FLOAT_S8X24_UINT;
}

bool
sgx544_tex_is_float(enum pipe_format format)
{
   switch (format) {
   case PIPE_FORMAT_R16G16B16A16_FLOAT:
   case PIPE_FORMAT_L16A16_FLOAT:
   case PIPE_FORMAT_L16_FLOAT:
   case PIPE_FORMAT_A16_FLOAT:
      return true;
   case PIPE_FORMAT_R8_UNORM:
   case PIPE_FORMAT_R8G8_UNORM:
   case PIPE_FORMAT_R8_SRGB:
   case PIPE_FORMAT_R8G8_SRGB:
      return false;
   default:
      return sgx544_tex_is_es3(format);
   }
}

#define SGX544_RT_WORDS_FOUR 4u /* (sgx_tex_raw32's four planes) */

bool
sgx544_rt_bytes(enum pipe_format format)
{
   switch (format) {
   case PIPE_FORMAT_R8_UINT:
   case PIPE_FORMAT_R8_SINT:
   case PIPE_FORMAT_R8G8_UINT:
   case PIPE_FORMAT_R8G8_SINT:
   case PIPE_FORMAT_R8G8B8A8_UINT:
   case PIPE_FORMAT_R8G8B8A8_SINT:
      return true;
   default:
      return false;
   }
}

unsigned
sgx544_rt_words(enum pipe_format format)
{
   switch (format) {
   case PIPE_FORMAT_R32_UINT:
   case PIPE_FORMAT_R32_SINT:
   case PIPE_FORMAT_R32_FLOAT:
   case PIPE_FORMAT_R32G32_UINT:
   case PIPE_FORMAT_R32G32_SINT:
   case PIPE_FORMAT_R32G32_FLOAT:
   case PIPE_FORMAT_R32G32B32A32_UINT:
   case PIPE_FORMAT_R32G32B32A32_SINT:
   case PIPE_FORMAT_R32G32B32A32_FLOAT:
      /* (the layout sgx_texture.c's sgx_tex_raw32 gives them) */
      return util_format_get_nr_components(format);
   /* OpenGL ES 3.0's 16-bit integers: their rows are a 32-bit plane a channel as well
    * (sgx_tex_raw32, 32-bit integers), converted to the format on the CPU when they are read back */
   case PIPE_FORMAT_R16_UINT:
   case PIPE_FORMAT_R16_SINT:
      return 1;
   case PIPE_FORMAT_R16G16_UINT:
   case PIPE_FORMAT_R16G16_SINT:
      return 2;
   case PIPE_FORMAT_R16G16B16A16_UINT:
   case PIPE_FORMAT_R16G16B16A16_SINT:
      return SGX544_RT_WORDS_FOUR;
   /* texels of one or two words, as they are (sgx544_rt_packing), and R16F as an F32 word */
   case PIPE_FORMAT_R10G10B10A2_UNORM:
   case PIPE_FORMAT_R10G10B10A2_UINT:
   case PIPE_FORMAT_R11G11B10_FLOAT:
   case PIPE_FORMAT_R16_FLOAT:
   case PIPE_FORMAT_R16G16_FLOAT:
      return 1;
   case PIPE_FORMAT_R16G16B16A16_FLOAT:
      return 2;
   default:
      return 0;
   }
}

enum sgx544_rt_packing
sgx544_rt_packing(enum pipe_format format)
{
   switch (format) {
   case PIPE_FORMAT_R10G10B10A2_UNORM:
      return SGX544_RT_PACKING_UNORM10_2;
   case PIPE_FORMAT_R10G10B10A2_UINT:
      return SGX544_RT_PACKING_UINT10_2;
   case PIPE_FORMAT_R11G11B10_FLOAT:
      return SGX544_RT_PACKING_F11F11F10;
   case PIPE_FORMAT_R16G16_FLOAT:
   case PIPE_FORMAT_R16G16B16A16_FLOAT:
      return SGX544_RT_PACKING_F16F16;
   case PIPE_FORMAT_R16_FLOAT:
      return SGX544_RT_PACKING_F32;
   default:
      return SGX544_RT_PACKING_NONE;
   }
}

bool
sgx544_tex_is_es3(enum pipe_format format)
{
   switch (format) {
   case PIPE_FORMAT_R8_UNORM:
   case PIPE_FORMAT_R8G8_UNORM:
   case PIPE_FORMAT_R8_SRGB:
   case PIPE_FORMAT_R8G8_SRGB:
   case PIPE_FORMAT_R16_FLOAT:
   case PIPE_FORMAT_R16G16_FLOAT:
   case PIPE_FORMAT_R16G16B16X16_FLOAT:
   case PIPE_FORMAT_R32_FLOAT:
   case PIPE_FORMAT_R32G32_FLOAT:
   case PIPE_FORMAT_R32G32B32A32_FLOAT:
   case PIPE_FORMAT_R11G11B10_FLOAT:
   case PIPE_FORMAT_R9G9B9E5_FLOAT:
   case PIPE_FORMAT_R10G10B10A2_UNORM:
   case PIPE_FORMAT_R8_SNORM:
   case PIPE_FORMAT_R8G8_SNORM:
   case PIPE_FORMAT_R8G8B8A8_SNORM:
   case PIPE_FORMAT_R16_UNORM:
   case PIPE_FORMAT_R16G16_UNORM:
   case PIPE_FORMAT_R16_SNORM:
   case PIPE_FORMAT_R16G16_SNORM:
      return true;
   default:
      return sgx544_tex_int_texel(format) != SGX544_INT_TEXEL_NONE;
   }
}

enum sgx544_int_texel
sgx544_tex_int_texel(enum pipe_format format)
{
   switch (format) {
   case PIPE_FORMAT_R8_UINT:
   case PIPE_FORMAT_R8G8_UINT:
   case PIPE_FORMAT_R8G8B8A8_UINT:
      return SGX544_INT_TEXEL_U8;
   case PIPE_FORMAT_R8_SINT:
   case PIPE_FORMAT_R8G8_SINT:
   case PIPE_FORMAT_R8G8B8A8_SINT:
      return SGX544_INT_TEXEL_S8;
   case PIPE_FORMAT_R16_UINT:
   case PIPE_FORMAT_R16G16_UINT:
   case PIPE_FORMAT_R16G16B16A16_UINT:
      return SGX544_INT_TEXEL_U16;
   case PIPE_FORMAT_R16_SINT:
   case PIPE_FORMAT_R16G16_SINT:
   case PIPE_FORMAT_R16G16B16A16_SINT:
      return SGX544_INT_TEXEL_S16;
   case PIPE_FORMAT_R10G10B10A2_UINT:
      return SGX544_INT_TEXEL_U10_2;
   case PIPE_FORMAT_R32_UINT:
   case PIPE_FORMAT_R32_SINT:
   case PIPE_FORMAT_R32G32_UINT:
   case PIPE_FORMAT_R32G32_SINT:
   case PIPE_FORMAT_R32G32B32A32_UINT:
   case PIPE_FORMAT_R32G32B32A32_SINT:
      return SGX544_INT_TEXEL_W32;
   default:
      return SGX544_INT_TEXEL_NONE;
   }
}

bool
sgx544_tex_raw_is_color(enum pipe_format format)
{
   switch (format) {
   case PIPE_FORMAT_L8A8_UNORM:
   case PIPE_FORMAT_L8A8_SRGB:
   case PIPE_FORMAT_L8_UNORM:
   case PIPE_FORMAT_L8_SRGB:
   case PIPE_FORMAT_A8_UNORM:
      /* the channels 0 and 2 hold the same value, so either order is the color's */
      return true;
   default:
      return sgx544_tex_bgr_order(format);
   }
}

/* ---- layout ---- */

unsigned
sgx544_tex_pad(unsigned n)
{
   unsigned p = 1;

   while (p < n)
      p *= 2;
   return p;
}

/* the log2 of a power of two */
static unsigned
log2_pot(unsigned n)
{
   return __builtin_ctz(n);
}

/* one bit of a coordinate */
#define BIT_AT(v, b) (((v) >> (b)) & BIT_VAL_ONE)

size_t
sgx544_tex_twiddle(unsigned x, unsigned y, unsigned pw, unsigned ph)
{
   unsigned n = log2_pot(pw < ph ? pw : ph);
   size_t inner = 0;

   for (unsigned b = 0; b < n; b++)
      inner |= (size_t)BIT_AT(y, b) << (TWIDDLE_STEP_BITS * b + TWIDDLE_Y_BIT) |
               (size_t)BIT_AT(x, b) << (TWIDDLE_STEP_BITS * b + TWIDDLE_X_BIT);
   /* the squares along the longer side; a square image has the one */
   return ((size_t)(pw >= ph ? x >> n : y >> n) << (TWIDDLE_STEP_BITS * n)) | inner;
}

void
sgx544_tex_untwiddle(size_t index, unsigned pw, unsigned ph, unsigned *x, unsigned *y)
{
   unsigned n = log2_pot(pw < ph ? pw : ph), ux = 0, uy = 0;
   size_t square = index >> (TWIDDLE_STEP_BITS * n);

   for (unsigned b = 0; b < n; b++) {
      uy |= (unsigned)BIT_AT(index, TWIDDLE_STEP_BITS * b + TWIDDLE_Y_BIT) << b;
      ux |= (unsigned)BIT_AT(index, TWIDDLE_STEP_BITS * b + TWIDDLE_X_BIT) << b;
   }
   if (pw >= ph)
      ux |= (unsigned)square << n;
   else
      uy |= (unsigned)square << n;
   *x = ux;
   *y = uy;
}

unsigned
sgx544_tex_units_w(const struct sgx544_tex_fmt *f, unsigned w)
{
   return (w + f->block_w - 1) / f->block_w;
}

unsigned
sgx544_tex_units_h(const struct sgx544_tex_fmt *f, unsigned h)
{
   return (h + f->block_h - 1) / f->block_h;
}

size_t
sgx544_tex_level_bytes(const struct sgx544_tex_fmt *f, unsigned w, unsigned h)
{
   return (size_t)sgx544_tex_pad(sgx544_tex_units_w(f, w)) *
          sgx544_tex_pad(sgx544_tex_units_h(f, h)) * f->unit_bytes;
}

/* the size of level l of a chain from w0 x h0, never below one */
static unsigned
minify(unsigned n, unsigned l)
{
   n >>= l;
   return n ? n : 1;
}

void
sgx544_tex_level_pad(const struct sgx544_tex_fmt *f, unsigned w0, unsigned h0, unsigned level,
                     unsigned *pw, unsigned *ph)
{
   if (!debug_get_option_sgx_npot_chain()) {
      *pw = sgx544_tex_pad(sgx544_tex_units_w(f, minify(w0, level)));
      *ph = sgx544_tex_pad(sgx544_tex_units_h(f, minify(h0, level)));
      return;
   }
   *pw = sgx544_tex_units_w(f, minify(sgx544_tex_pad(w0), level));
   *ph = sgx544_tex_units_h(f, minify(sgx544_tex_pad(h0), level));
}

size_t
sgx544_tex_chain_level_bytes(const struct sgx544_tex_fmt *f, unsigned w0, unsigned h0, unsigned level)
{
   unsigned pw, ph;

   sgx544_tex_level_pad(f, w0, h0, level, &pw, &ph);
   return (size_t)pw * ph * f->unit_bytes;
}

size_t
sgx544_tex_level_offset(const struct sgx544_tex_fmt *f, unsigned w0, unsigned h0, unsigned level)
{
   size_t off = 0;

   for (unsigned l = 0; l < level; l++)
      off += sgx544_tex_chain_level_bytes(f, w0, h0, l);
   return off;
}

size_t
sgx544_tex_chain_bytes(const struct sgx544_tex_fmt *f, unsigned w0, unsigned h0,
                       unsigned last_level)
{
   return sgx544_tex_level_offset(f, w0, h0, last_level + 1 +
                                                sgx544_tex_chain_end(w0, h0, last_level));
}

/* The sampler walks the padded size's chain down to its own 1 x 1 level. 117 x 97 is padded to
 * 128 x 128, eight levels, and has seven in GL: the last of them, 1 x 1, is 2 x 2 in the chain, and
 * a LOD that rounds past it reads the eighth. That level is a copy of GL's last. */
bool
sgx544_tex_chain_end(unsigned w0, unsigned h0, unsigned level)
{
   const unsigned side = MAX2(w0, h0);

   return level && debug_get_option_sgx_npot_chain() && debug_get_option_sgx_npot_chain_end() &&
          level == util_logbase2(side) && util_logbase2(sgx544_tex_pad(side)) > level;
}

size_t
sgx544_tex_face_stride(const struct sgx544_tex_fmt *f, unsigned w0, unsigned h0,
                       unsigned last_level)
{
   /* (a chain that stops short is spaced as the whole one: the sampler goes by the size alone, whatever
    * T0's last level; dEQP-GLES3 texstorage2d.size.cube_57x57_2_levels) */
   const unsigned last = last_level ? MAX2(last_level, util_logbase2(sgx544_tex_pad(MAX2(w0, h0)))) : 0;
   size_t bytes = sgx544_tex_chain_bytes(f, w0, h0, last);

   if (!last)
      return bytes;
   if (bytes < SGX544_CUBE_PACK_CHAIN_BYTES)
      return ALIGN_POT(bytes, SGX544_CUBE_PACKED_FACE_ALIGN);
   return (bytes + SGX544_CUBE_FACE_CHAIN_ALIGN - 1) / SGX544_CUBE_FACE_CHAIN_ALIGN *
          SGX544_CUBE_FACE_CHAIN_ALIGN;
}

size_t
sgx544_tex_layer_stride(const struct sgx544_tex_fmt *f, unsigned w0, unsigned h0,
                        unsigned last_level)
{
   return ALIGN_POT(sgx544_tex_chain_bytes(f, w0, h0, last_level), (size_t)SGX544_ARRAY_LAYER_ALIGN);
}

/* the CPU copy's bytes of a texel kept decoded (sgx544_tex_fmt.srgb_half) */
static unsigned
srgb_half_src_bytes(unsigned order)
{
   return order == SGX544_SRGB_HALF_R ? SRGB_HALF_R_SRC_BYTES
          : order == SGX544_SRGB_HALF_RG ? SRGB_HALF_RG_SRC_BYTES
                                         : SRGB_HALF_SRC_BYTES;
}

/* the bytes of a unit in the CPU copy: the sampled one's, but for the signed bytes, the sRGB half
 * floats, the widened bytes, a planar texel's halves and a float depth (with its stencil) */
unsigned
sgx544_tex_src_unit_bytes(const struct sgx544_tex_fmt *f)
{
   if (f->srgb_half)
      return srgb_half_src_bytes(f->srgb_half);
   if (f->widen8)
      return f->widen8;
   if (f->halves)
      return f->halves * f->unit_bytes;
   if (f->zf32)
      return f->zf32;
   return f->snorm8 ? f->snorm8 : f->unit_bytes;
}

#define SNORM8_MAX 127.0f /* (GL reads -128 as -1, too) */

/* n signed bytes as half floats, n / 127 */
static void
put_snorm8(uint8_t *to, const uint8_t *from, unsigned n)
{
   uint16_t half[4];

   for (unsigned c = 0; c < n; c++)
      half[c] = _mesa_float_to_half(MAX2((int8_t)from[c] / SNORM8_MAX, -1.0f));
   memcpy(to, half, n * sizeof(half[0]));
}

#define SNORM16_MAX 32767.0f /* (and -32768 as -1) */

/* n signed 16-bit values as half floats, n / 32767, and back */
static void
put_snorm16(uint8_t *to, const uint8_t *from, unsigned n)
{
   uint16_t half[2];
   int16_t v[2];

   assert(n <= ARRAY_SIZE(v));
   memcpy(v, from, n * sizeof(v[0]));
   for (unsigned c = 0; c < n; c++)
      half[c] = _mesa_float_to_half(MAX2(v[c] / SNORM16_MAX, -1.0f));
   memcpy(to, half, n * sizeof(half[0]));
}

static void
get_snorm16(uint8_t *to, const uint8_t *from, unsigned n)
{
   uint16_t half[2];
   int16_t v[2];

   assert(n <= ARRAY_SIZE(v));
   memcpy(half, from, n * sizeof(half[0]));
   for (unsigned c = 0; c < n; c++)
      v[c] = (int16_t)lroundf(CLAMP(_mesa_half_to_float(half[c]), -1.0f, 1.0f) * SNORM16_MAX);
   memcpy(to, v, n * sizeof(v[0]));
}

/* four sRGB bytes (B first for SGX544_SRGB_HALF_BGRA) as four half floats in R, G, B, A order, the
 * color decoded; alpha 1 for an X format */
static void
put_srgb_half(uint8_t *to, const uint8_t *from, unsigned order, bool force_alpha)
{
   static uint16_t table[256];
   static bool made;
   uint16_t half[4];

   if (!made) {
      for (unsigned i = 0; i < 256; i++)
         table[i] = _mesa_float_to_half(util_format_srgb_8unorm_to_linear_float(i));
      made = true;
   }
   if (order == SGX544_SRGB_HALF_R || order == SGX544_SRGB_HALF_RG) {
      const unsigned n = srgb_half_src_bytes(order);

      /* (GL's 0 for the missing green and blue, and 1 for alpha) */
      for (unsigned c = 0; c < SRGB_CHANNELS; c++)
         half[c] = c < n ? table[from[c]] : _mesa_float_to_half(0.0f);
      half[SRGB_CHANNELS] = _mesa_float_to_half(1.0f);
      memcpy(to, half, sizeof(half));
      return;
   }
   for (unsigned c = 0; c < SRGB_CHANNELS; c++)
      half[c] = table[from[order == SGX544_SRGB_HALF_BGRA ? SRGB_CHANNELS - 1 - c : c]];
   half[SRGB_CHANNELS] = _mesa_float_to_half(force_alpha ? 1.0f : from[SRGB_CHANNELS] / 255.0f);
   memcpy(to, half, sizeof(half));
}

/* and back */
static void
get_srgb_half(uint8_t *to, const uint8_t *from, unsigned order)
{
   uint16_t half[4];

   memcpy(half, from, sizeof(half));
   if (order == SGX544_SRGB_HALF_R || order == SGX544_SRGB_HALF_RG) {
      for (unsigned c = 0; c < srgb_half_src_bytes(order); c++)
         to[c] = util_format_linear_float_to_srgb_8unorm(_mesa_half_to_float(half[c]));
      return;
   }
   for (unsigned c = 0; c < SRGB_CHANNELS; c++)
      to[order == SGX544_SRGB_HALF_BGRA ? SRGB_CHANNELS - 1 - c : c] =
         util_format_linear_float_to_srgb_8unorm(_mesa_half_to_float(half[c]));
   to[SRGB_CHANNELS] = float_to_ubyte(_mesa_half_to_float(half[SRGB_CHANNELS]));
}

/* one unit from the linear copy to its place: an RGBX texel's X byte opaque,
 * an ETC1 block's halves each byte-swapped */
static void
put_unit(const struct sgx544_tex_fmt *f, uint8_t *to, const uint8_t *from)
{
   if (f->etc1) {
      uint8_t blk[ETC1_HALVES * ETC1_HALF_BYTES];

      /* the block's red and blue base colors trade places (header bytes 0 and 2, in
       * both its modes): the sample reads out in the memory order of the texel, R, G, B,
       * and the color output is B, G, R, A like the 8888 textures' bytes */
      memcpy(blk, from, sizeof(blk));
      blk[ETC1_HDR_R_BYTE] = from[ETC1_HDR_B_BYTE];
      blk[ETC1_HDR_B_BYTE] = from[ETC1_HDR_R_BYTE];
      for (unsigned h = 0; h < ETC1_HALVES; h++)
         for (unsigned i = 0; i < ETC1_HALF_BYTES; i++)
            to[h * ETC1_HALF_BYTES + i] = blk[h * ETC1_HALF_BYTES + ETC1_HALF_BYTES - 1 - i];
      return;
   }
   if (f->snorm8) {
      put_snorm8(to, from, f->snorm8);
      return;
   }
   if (f->snorm16) {
      put_snorm16(to, from, f->snorm16);
      return;
   }
   if (f->srgb_half) {
      put_srgb_half(to, from, f->srgb_half, f->force_alpha);
      return;
   }
   if (f->widen8) {
      to[BGRA_BLUE_BYTE] = 0;
      to[BGRA_GREEN_BYTE] = f->widen8 > WIDEN8_GREEN_BYTE ? from[WIDEN8_GREEN_BYTE] : 0;
      to[BGRA_RED_BYTE] = from[WIDEN8_RED_BYTE];
      to[RGBA_ALPHA_BYTE] = RGBA_ALPHA_VAL_OPAQUE;
      return;
   }
   if (f->halves) {
      memcpy(to, from + f->half * f->unit_bytes, f->unit_bytes);
      return;
   }
   if (f->zf32) {
      float z;
      uint32_t w;

      memcpy(&z, from, sizeof(z));
      /* (a NaN as 0) */
      w = (uint32_t)lroundf((z > 0.0f ? MIN2(z, 1.0f) : 0.0f) * (float)Z24_DEPTH_MAX);
      if (f->zf32 == ZF32_DEPTH_STENCIL_BYTES)
         w |= (uint32_t)from[ZF32_STENCIL_BYTE] << Z24_STENCIL_SHIFT;
      memcpy(to, &w, sizeof(w));
      return;
   }
   memcpy(to, from, f->unit_bytes);
   if (f->force_alpha)
      to[RGBA_ALPHA_BYTE] = RGBA_ALPHA_VAL_OPAQUE;
}

/* and back; the X byte stays as stored, the swap is its own inverse */
static void
get_unit(const struct sgx544_tex_fmt *f, uint8_t *to, const uint8_t *from)
{
   if (f->srgb_half) {
      get_srgb_half(to, from, f->srgb_half);
      return;
   }
   if (f->snorm16) {
      get_snorm16(to, from, f->snorm16);
      return;
   }
   if (f->widen8) {
      to[WIDEN8_RED_BYTE] = from[BGRA_RED_BYTE];
      if (f->widen8 > WIDEN8_GREEN_BYTE)
         to[WIDEN8_GREEN_BYTE] = from[BGRA_GREEN_BYTE];
      return;
   }
   if (f->etc1) {
      uint8_t blk[ETC1_HALVES * ETC1_HALF_BYTES];

      for (unsigned h = 0; h < ETC1_HALVES; h++)
         for (unsigned i = 0; i < ETC1_HALF_BYTES; i++)
            blk[h * ETC1_HALF_BYTES + i] = from[h * ETC1_HALF_BYTES + ETC1_HALF_BYTES - 1 - i];
      memcpy(to, blk, sizeof(blk));
      to[ETC1_HDR_R_BYTE] = blk[ETC1_HDR_B_BYTE];
      to[ETC1_HDR_B_BYTE] = blk[ETC1_HDR_R_BYTE];
      return;
   }
   if (f->halves) {
      memcpy(to + f->half * f->unit_bytes, from, f->unit_bytes);
      return;
   }
   if (f->zf32) {
      uint32_t w;
      float z;

      memcpy(&w, from, sizeof(w));
      z = (float)(w & Z24_DEPTH_MAX) / (float)Z24_DEPTH_MAX;
      memcpy(to, &z, sizeof(z));
      if (f->zf32 == ZF32_DEPTH_STENCIL_BYTES)
         to[ZF32_STENCIL_BYTE] = w >> Z24_STENCIL_SHIFT;
      return;
   }
   memcpy(to, from, f->unit_bytes);
}

/* the units a box covers, clamped to the level's */
struct unit_box {
   unsigned ux, uy, ux0, uy0, ux1, uy1, pw, ph;
};

static void
unit_box(const struct sgx544_tex_fmt *f, unsigned w, unsigned h, unsigned x0, unsigned y0,
         unsigned x1, unsigned y1, struct unit_box *b)
{
   b->ux = sgx544_tex_units_w(f, w);
   b->uy = sgx544_tex_units_h(f, h);
   b->pw = sgx544_tex_pad(b->ux);
   b->ph = sgx544_tex_pad(b->uy);
   x1 = x1 > w ? w : x1;
   y1 = y1 > h ? h : y1;
   b->ux0 = x0 / f->block_w;
   b->uy0 = y0 / f->block_h;
   b->ux1 = (x1 + f->block_w - 1) / f->block_w;
   b->uy1 = (y1 + f->block_h - 1) / f->block_h;
}

static void
encode_box_ref(const struct sgx544_tex_fmt *f, const struct unit_box *bp, uint8_t *dst,
               const uint8_t *src, size_t src_stride)
{
   const struct unit_box b = *bp;

   for (unsigned y = b.uy0; y < b.uy1; y++)
      for (unsigned x = b.ux0; x < b.ux1; x++)
         put_unit(f, dst + sgx544_tex_twiddle(x, y, b.pw, b.ph) * f->unit_bytes,
                  src + y * src_stride + (size_t)x * sgx544_tex_src_unit_bytes(f));
   /* The padding up to the power of two is never written by a CPU upload, and a tap past the
    * real edge (a clamped or mirrored linear one, or a clamp past the edge) may read it:
    * the last column and row are copied into it, which is what clamp-to-edge and the mirror's
    * edge both want. A repeat tap wraps at the real size (round 45) and does not read it */
   if (b.ux1 == b.ux && b.pw > b.ux)
      for (unsigned y = b.uy0; y < b.uy1; y++)
         for (unsigned x = b.ux; x < b.pw; x++)
            memcpy(dst + sgx544_tex_twiddle(x, y, b.pw, b.ph) * f->unit_bytes,
                   dst + sgx544_tex_twiddle(b.ux - 1, y, b.pw, b.ph) * f->unit_bytes,
                   f->unit_bytes);
   if (b.uy1 == b.uy && b.ph > b.uy)
      for (unsigned y = b.uy; y < b.ph; y++)
         for (unsigned x = b.ux0; x < (b.ux1 == b.ux ? b.pw : b.ux1); x++)
            memcpy(dst + sgx544_tex_twiddle(x, y, b.pw, b.ph) * f->unit_bytes,
                   dst + sgx544_tex_twiddle(x, b.uy - 1, b.pw, b.ph) * f->unit_bytes,
                   f->unit_bytes);
}

void
sgx544_tex_encode_box_ref(const struct sgx544_tex_fmt *f, unsigned w, unsigned h, uint8_t *dst,
                          const uint8_t *src, size_t src_stride, unsigned x0, unsigned y0,
                          unsigned x1, unsigned y1)
{
   struct unit_box b;

   unit_box(f, w, h, x0, y0, x1, y1, &b);
   encode_box_ref(f, &b, dst, src, src_stride);
}

/* ---- the encoder ----
 *
 * A unit's twiddled index is the sum of a part from x alone and a part from y alone, each in
 * index bits of its own, so stepping a coordinate is an addition that carries through the other's
 * bits. In a padded image of 4 units or more a side, each aligned 4 x 4 block of units is 16 units
 * in a row (y0 x0 y1 x1 from the lowest bit), so whole blocks are written in order: the device
 * mapping is write-combined, and nothing is read from it. */
#define BLOCK_UNITS            4u
#define BLOCK_AREA             (BLOCK_UNITS * BLOCK_UNITS)
#define RGBA_OPAQUE_MASK       0xff000000u /* RGBA_ALPHA_BYTE of a little-endian texel */
/* a float32 depth's fields; its value is the mantissa * 2^(exponent - F32_UNIT_EXPONENT) */
#define F32_MANTISSA_MASK      0x007fffffu
#define F32_MANTISSA_ONE       0x00800000u
#define F32_EXPONENT_SHIFT     23
#define F32_UNIT_EXPONENT      150
#define Z24_BITS               24
#define U64_SHIFT_MAX          63
#define WC_BURST_WORDS         16u /* 64 bytes */
#define DEPTH_BLOCK_SQUARES    (SGX544_DEPTH_BLOCK * SGX544_DEPTH_BLOCK / BLOCK_AREA)

/* the index bits x takes in a padded pw x ph image; y has the others */
static uint32_t
twiddle_x_mask(unsigned pw, unsigned ph)
{
   return (uint32_t)sgx544_tex_twiddle(pw - 1, 0, pw, ph);
}

/* the next value of the part in mask's bits; past the last it wraps to 0 */
static inline uint32_t
twiddle_step(uint32_t part, uint32_t mask)
{
   return ((part | ~mask) + 1) & mask;
}

/* put_unit with the sizes known when compiled */
static ALWAYS_INLINE void
put_unit_fixed(uint8_t *to, const uint8_t *from, unsigned unit_bytes, bool force_alpha, bool etc1)
{
   if (etc1) {
      const struct sgx544_tex_fmt f = {.etc1 = true, .unit_bytes = unit_bytes};

      put_unit(&f, to, from);
   } else if (force_alpha) {
      uint32_t v;

      memcpy(&v, from, sizeof(v));
      v |= RGBA_OPAQUE_MASK;
      memcpy(to, &v, sizeof(v));
   } else {
      memcpy(to, from, unit_bytes);
   }
}

/* the aligned block of 16 units whose first is at from, to its place */
static ALWAYS_INLINE void
put_block(uint8_t *to, const uint8_t *from, size_t stride, unsigned unit_bytes, bool force_alpha,
          bool etc1)
{
#if defined(__ARM_NEON)
   if (unit_bytes == 4) {
      /* rows 0 and 1 interleaved, then rows 2 and 3: y0 is the lowest bit, x0 the next */
      uint32x4x2_t a = vzipq_u32(vreinterpretq_u32_u8(vld1q_u8(from)),
                                 vreinterpretq_u32_u8(vld1q_u8(from + stride)));
      uint32x4x2_t b = vzipq_u32(vreinterpretq_u32_u8(vld1q_u8(from + 2 * stride)),
                                 vreinterpretq_u32_u8(vld1q_u8(from + 3 * stride)));
      uint32x4_t alpha = vdupq_n_u32(force_alpha ? RGBA_OPAQUE_MASK : 0);

      vst1q_u8(to, vreinterpretq_u8_u32(vorrq_u32(a.val[0], alpha)));
      vst1q_u8(to + 16, vreinterpretq_u8_u32(vorrq_u32(b.val[0], alpha)));
      vst1q_u8(to + 32, vreinterpretq_u8_u32(vorrq_u32(a.val[1], alpha)));
      vst1q_u8(to + 48, vreinterpretq_u8_u32(vorrq_u32(b.val[1], alpha)));
      return;
   }
   if (unit_bytes == 2) {
      uint16x4x2_t a = vzip_u16(vreinterpret_u16_u8(vld1_u8(from)),
                                vreinterpret_u16_u8(vld1_u8(from + stride)));
      uint16x4x2_t b = vzip_u16(vreinterpret_u16_u8(vld1_u8(from + 2 * stride)),
                                vreinterpret_u16_u8(vld1_u8(from + 3 * stride)));

      vst1_u8(to, vreinterpret_u8_u16(a.val[0]));
      vst1_u8(to + 8, vreinterpret_u8_u16(b.val[0]));
      vst1_u8(to + 16, vreinterpret_u8_u16(a.val[1]));
      vst1_u8(to + 24, vreinterpret_u8_u16(b.val[1]));
      return;
   }
#endif
   for (unsigned x = 0; x < BLOCK_UNITS; x += 2)
      for (unsigned y = 0; y < BLOCK_UNITS; y += 2) {
         const uint8_t *row0 = from + y * stride + x * unit_bytes, *row1 = row0 + stride;
         uint8_t *quad = to + (2 * x + y) * 2 * unit_bytes;

         put_unit_fixed(quad, row0, unit_bytes, force_alpha, etc1);
         put_unit_fixed(quad + unit_bytes, row1, unit_bytes, force_alpha, etc1);
         put_unit_fixed(quad + 2 * unit_bytes, row0 + unit_bytes, unit_bytes, force_alpha, etc1);
         put_unit_fixed(quad + 3 * unit_bytes, row1 + unit_bytes, unit_bytes, force_alpha, etc1);
      }
}

/* the units x0..x1, y0..y1 one at a time. Past the level's ux x uy units (its padding) they are
 * the last column's and row's */
static ALWAYS_INLINE void
encode_units(uint8_t *dst, const uint8_t *src, size_t stride, const struct unit_box *b, unsigned x0,
             unsigned y0, unsigned x1, unsigned y1, unsigned unit_bytes, bool force_alpha,
             bool etc1)
{
   const uint32_t xm = twiddle_x_mask(b->pw, b->ph), ym = b->pw * b->ph - 1 - xm;
   uint32_t xi0, yi;

   if (x0 >= x1 || y0 >= y1)
      return;
   xi0 = (uint32_t)sgx544_tex_twiddle(x0, 0, b->pw, b->ph);
   yi = (uint32_t)sgx544_tex_twiddle(0, y0, b->pw, b->ph);
   for (unsigned y = y0; y < y1; y++, yi = twiddle_step(yi, ym)) {
      const uint8_t *row = src + (size_t)MIN2(y, b->uy - 1) * stride;
      uint32_t xi = xi0;

      for (unsigned x = x0; x < x1; x++, xi = twiddle_step(xi, xm))
         put_unit_fixed(dst + (size_t)(xi + yi) * unit_bytes,
                        row + (size_t)MIN2(x, b->ux - 1) * unit_bytes, unit_bytes, force_alpha,
                        etc1);
   }
}

static ALWAYS_INLINE void
encode_box(uint8_t *dst, const uint8_t *src, size_t stride, const struct unit_box *b,
           unsigned unit_bytes, bool force_alpha, bool etc1)
{
   /* the last column and row go on into the padding (see the reference encoder) */
   const unsigned x1 = b->ux1 == b->ux ? b->pw : b->ux1, y1 = b->uy1 == b->uy ? b->ph : b->uy1;
   /* the whole aligned blocks of the box, none of them of padding */
   const unsigned bx0 = ALIGN_POT(b->ux0, BLOCK_UNITS), by0 = ALIGN_POT(b->uy0, BLOCK_UNITS);
   const unsigned bx1 = ROUND_DOWN_TO(b->ux1, BLOCK_UNITS), by1 = ROUND_DOWN_TO(b->uy1, BLOCK_UNITS);

   if (b->pw < BLOCK_UNITS || b->ph < BLOCK_UNITS || bx0 >= bx1 || by0 >= by1) {
      encode_units(dst, src, stride, b, b->ux0, b->uy0, x1, y1, unit_bytes, force_alpha, etc1);
      return;
   }

   /* a block's place steps as a unit's, its two low bits a side left out */
   const uint32_t xm = twiddle_x_mask(b->pw, b->ph) / BLOCK_AREA;
   const uint32_t ym = b->pw * b->ph / BLOCK_AREA - 1 - xm;
   const uint32_t xi0 = (uint32_t)sgx544_tex_twiddle(bx0, 0, b->pw, b->ph) / BLOCK_AREA;
   uint32_t yi = (uint32_t)sgx544_tex_twiddle(0, by0, b->pw, b->ph) / BLOCK_AREA;

   for (unsigned y = by0; y < by1; y += BLOCK_UNITS, yi = twiddle_step(yi, ym)) {
      const uint8_t *row = src + (size_t)y * stride;
      uint32_t xi = xi0;

      for (unsigned x = bx0; x < bx1; x += BLOCK_UNITS, xi = twiddle_step(xi, xm))
         put_block(dst + (size_t)(xi + yi) * BLOCK_AREA * unit_bytes, row + (size_t)x * unit_bytes,
                   stride, unit_bytes, force_alpha, etc1);
   }
   /* what is left above, below, and on the two sides */
   encode_units(dst, src, stride, b, b->ux0, b->uy0, x1, by0, unit_bytes, force_alpha, etc1);
   encode_units(dst, src, stride, b, b->ux0, by1, x1, y1, unit_bytes, force_alpha, etc1);
   encode_units(dst, src, stride, b, b->ux0, by0, bx0, by1, unit_bytes, force_alpha, etc1);
   encode_units(dst, src, stride, b, bx1, by0, x1, by1, unit_bytes, force_alpha, etc1);
}

static void
encode_any(const struct sgx544_tex_fmt *f, const struct unit_box *bp, uint8_t *dst, const uint8_t *src,
           size_t src_stride)
{
   const struct unit_box b = *bp;

   if (debug_get_option_sgx_tex_encode_ref()) {
      encode_box_ref(f, &b, dst, src, src_stride);
      return;
   }
   if (b.ux0 >= b.ux1 || b.uy0 >= b.uy1)
      return;
   if (f->snorm8 || f->snorm16 || f->srgb_half || f->widen8 || f->halves || f->zf32) { /* (converted a texel at a time) */
      encode_box_ref(f, &b, dst, src, src_stride);
      return;
   }
   /* a copy of the loops for each unit, so that a unit is a load and a store */
   if (f->etc1)
      encode_box(dst, src, src_stride, &b, 8, false, true);
   else if (f->unit_bytes == 8) /* (RGBA half floats) */
      encode_box(dst, src, src_stride, &b, 8, false, false);
   else if (f->unit_bytes == 4 && f->force_alpha)
      encode_box(dst, src, src_stride, &b, 4, true, false);
   else if (f->unit_bytes == 4)
      encode_box(dst, src, src_stride, &b, 4, false, false);
   else if (f->unit_bytes == 2)
      encode_box(dst, src, src_stride, &b, 2, false, false);
   else if (f->unit_bytes == 1)
      encode_box(dst, src, src_stride, &b, 1, false, false);
   else
      encode_box_ref(f, &b, dst, src, src_stride);
}

void
sgx544_tex_encode_box(const struct sgx544_tex_fmt *f, unsigned w, unsigned h, uint8_t *dst,
                      const uint8_t *src, size_t src_stride, unsigned x0, unsigned y0,
                      unsigned x1, unsigned y1)
{
   struct unit_box b;

   unit_box(f, w, h, x0, y0, x1, y1, &b);
   encode_any(f, &b, dst, src, src_stride);
}

/* a level's box: twiddled as a texture of the level's own size, whatever room its chain gives it
 * (sgx544_tex_level_pad) */
static void
level_box(const struct sgx544_tex_fmt *f, unsigned w0, unsigned h0, unsigned level, unsigned x0,
          unsigned y0, unsigned x1, unsigned y1, struct unit_box *b)
{
   unit_box(f, minify(w0, level), minify(h0, level), x0, y0, x1, y1, b);
}

void
sgx544_tex_encode_level(const struct sgx544_tex_fmt *f, unsigned w0, unsigned h0, unsigned level,
                        uint8_t *dst, const uint8_t *src, size_t src_stride, unsigned x0, unsigned y0,
                        unsigned x1, unsigned y1)
{
   struct unit_box b;

   level_box(f, w0, h0, level, x0, y0, x1, y1, &b);
   encode_any(f, &b, dst, src, src_stride);
   if (sgx544_tex_chain_end(w0, h0, level)) {
      level_box(f, w0, h0, level + 1, x0, y0, x1, y1, &b);
      encode_any(f, &b, dst + sgx544_tex_chain_level_bytes(f, w0, h0, level), src, src_stride);
   }
}

/* ---- the sampled copy of a rendered depth buffer ----
 *
 * A render at 1 sample stores its depth as float32 in blocks of 32 x 32 pixels, each block's rows in
 * order (docs/TEX.md section 7), in write-combined memory: every load there is a trip to the DRAM, so
 * it is read in bursts of a row of a block. */

/* n words of a write-combined mapping, n a multiple of 16 and both sides aligned to 4 bytes */
static ALWAYS_INLINE void
burst_read(uint32_t *to, const uint32_t *from, unsigned n)
{
#if defined(__ARM_NEON) && !defined(__aarch64__)
   for (; n; n -= WC_BURST_WORDS)
      __asm__ volatile("vldmia %0!, {d0-d7}\n\t"
                       "vstmia %1!, {d0-d7}\n\t"
                       : "+r"(from), "+r"(to)
                       :
                       : "d0", "d1", "d2", "d3", "d4", "d5", "d6", "d7", "memory");
#else
   memcpy(to, from, n * sizeof(*to));
#endif
}

/* a depth of 0 to 1 as 24 bits: depth * 0xffffff cut off, as util_format packs it, in integers. The
 * product of the mantissa and 0xffffff has 48 bits at most, so nothing is lost before the cut */
static ALWAYS_INLINE uint32_t
z24_from_f32_bits(uint32_t bits)
{
   const uint64_t m = (bits & F32_MANTISSA_MASK) | F32_MANTISSA_ONE;
   const unsigned shift = F32_UNIT_EXPONENT - (bits >> F32_EXPONENT_SHIFT);

   return (uint32_t)(((m << Z24_BITS) - m) >> MIN2(shift, U64_SHIFT_MAX));
}

void
sgx544_z24_from_f32(uint32_t *z24, const uint32_t *f32, unsigned n)
{
   unsigned i = 0;

#if defined(__ARM_NEON)
   for (; i + 4 <= n; i += 4) {
      const uint32x4_t b = vld1q_u32(f32 + i);
      const uint32x4_t m = vorrq_u32(vandq_u32(b, vdupq_n_u32(F32_MANTISSA_MASK)),
                                     vdupq_n_u32(F32_MANTISSA_ONE));
      /* (a negative count shifts right) */
      const int32x4_t s = vmaxq_s32(vsubq_s32(vreinterpretq_s32_u32(vshrq_n_u32(b, F32_EXPONENT_SHIFT)),
                                              vdupq_n_s32(F32_UNIT_EXPONENT)),
                                    vdupq_n_s32(-U64_SHIFT_MAX));
      const uint64x2_t lo = vsubw_u32(vshll_n_u32(vget_low_u32(m), Z24_BITS), vget_low_u32(m));
      const uint64x2_t hi = vsubw_u32(vshll_n_u32(vget_high_u32(m), Z24_BITS), vget_high_u32(m));

      vst1q_u32(z24 + i, vcombine_u32(vmovn_u64(vshlq_u64(lo, vmovl_s32(vget_low_s32(s)))),
                                      vmovn_u64(vshlq_u64(hi, vmovl_s32(vget_high_s32(s))))));
   }
#endif
   for (; i < n; i++)
      z24[i] = z24_from_f32_bits(f32[i]);
}

void
sgx544_depth_row(const uint32_t *depth, const uint8_t *stencil, unsigned stored_w, unsigned y,
                 unsigned w, uint32_t *f32, uint8_t *s8)
{
   const unsigned across = ALIGN_POT(stored_w, SGX544_DEPTH_BLOCK) / SGX544_DEPTH_BLOCK;
   size_t at = ((size_t)(y / SGX544_DEPTH_BLOCK) * across * SGX544_DEPTH_BLOCK +
                y % SGX544_DEPTH_BLOCK) * SGX544_DEPTH_BLOCK;

   for (unsigned x = 0; x < w; x += SGX544_DEPTH_BLOCK, at += SGX544_DEPTH_BLOCK * SGX544_DEPTH_BLOCK) {
      uint32_t run[SGX544_DEPTH_BLOCK];
      const unsigned n = MIN2(w - x, SGX544_DEPTH_BLOCK);

      burst_read(run, depth + at, SGX544_DEPTH_BLOCK);
      memcpy(f32 + x, run, n * sizeof(*run));
      if (stencil) {
         /* (32 bytes: half a burst, as words) */
         memcpy(run, __builtin_assume_aligned(stencil + at, sizeof(uint64_t)), SGX544_DEPTH_BLOCK);
         memcpy(s8 + x, run, n);
      }
   }
}

bool
sgx544_tex_encode_depth(uint8_t *dst, unsigned w, unsigned h, const uint32_t *depth, unsigned stored_w,
                        uint32_t flat)
{
   const unsigned pw = sgx544_tex_pad(w), ph = sgx544_tex_pad(h);
   const unsigned across = ALIGN_POT(stored_w, SGX544_DEPTH_BLOCK) / SGX544_DEPTH_BLOCK;
   const size_t stride = SGX544_DEPTH_BLOCK * sizeof(uint32_t);
   uint32_t block[SGX544_DEPTH_BLOCK * SGX544_DEPTH_BLOCK], *last_row = NULL;
   uint8_t place[DEPTH_BLOCK_SQUARES][2];

   /* (in a smaller image a block is not a run of the twiddled order) */
   if (pw < SGX544_DEPTH_BLOCK || ph < SGX544_DEPTH_BLOCK)
      return false;
   if (!depth) {
      sgx544_z24_from_f32(block, &flat, 1);
      for (unsigned i = 1; i < ARRAY_SIZE(block); i++)
         block[i] = block[0];
      for (size_t at = 0; at < (size_t)pw * ph; at += ARRAY_SIZE(block))
         memcpy(dst + at * sizeof(*block), block, sizeof(block));
      return true;
   }
   if (ph > h && !(last_row = malloc(pw * sizeof(*last_row))))
      return false;
   for (unsigned i = 0; i < DEPTH_BLOCK_SQUARES; i++) {
      unsigned x, y;

      sgx544_tex_untwiddle(i, SGX544_DEPTH_BLOCK / BLOCK_UNITS, SGX544_DEPTH_BLOCK / BLOCK_UNITS, &x, &y);
      place[i][0] = x * BLOCK_UNITS;
      place[i][1] = y * BLOCK_UNITS;
   }
   for (unsigned y = 0; y < ph; y += SGX544_DEPTH_BLOCK) {
      const unsigned rows = y < h ? MIN2(h - y, SGX544_DEPTH_BLOCK) : 0;
      uint32_t last_col[SGX544_DEPTH_BLOCK];

      for (unsigned x = 0; x < pw; x += SGX544_DEPTH_BLOCK) {
         const unsigned cols = x < w ? MIN2(w - x, SGX544_DEPTH_BLOCK) : 0;
         uint8_t *to = dst + sgx544_tex_twiddle(x, y, pw, ph) * sizeof(uint32_t);

         /* the last column and row go on into the padding (see the reference encoder) */
         if (rows && cols) {
            const uint32_t *from = depth + ((size_t)(y / SGX544_DEPTH_BLOCK) * across +
                                            x / SGX544_DEPTH_BLOCK) * ARRAY_SIZE(block);

            burst_read(block, from, rows * SGX544_DEPTH_BLOCK);
            sgx544_z24_from_f32(block, block, rows * SGX544_DEPTH_BLOCK);
            for (unsigned r = 0; r < rows; r++) {
               uint32_t *row = block + r * SGX544_DEPTH_BLOCK;

               for (unsigned c = cols; c < SGX544_DEPTH_BLOCK; c++)
                  row[c] = row[cols - 1];
               last_col[r] = row[SGX544_DEPTH_BLOCK - 1];
            }
         } else if (rows) {
            for (unsigned r = 0; r < rows; r++)
               for (unsigned c = 0; c < SGX544_DEPTH_BLOCK; c++)
                  block[r * SGX544_DEPTH_BLOCK + c] = last_col[r];
         } else {
            for (unsigned r = 0; r < SGX544_DEPTH_BLOCK; r++)
               memcpy(block + r * SGX544_DEPTH_BLOCK, last_row + x, stride);
         }
         if (rows && y + rows == h && last_row) {
            const uint32_t *row = block + (rows - 1) * SGX544_DEPTH_BLOCK;

            for (unsigned r = rows; r < SGX544_DEPTH_BLOCK; r++)
               memcpy(block + r * SGX544_DEPTH_BLOCK, row, stride);
            memcpy(last_row + x, row, stride);
         }
         for (unsigned i = 0; i < DEPTH_BLOCK_SQUARES; i++)
            put_block(to + i * BLOCK_AREA * sizeof(uint32_t),
                      (const uint8_t *)(block + place[i][1] * SGX544_DEPTH_BLOCK + place[i][0]), stride,
                      sizeof(uint32_t), false, false);
      }
   }
   free(last_row);
   return true;
}

static void
decode_any(const struct sgx544_tex_fmt *f, const struct unit_box *b, uint8_t *dst, size_t dst_stride,
           const uint8_t *src)
{
   for (unsigned y = b->uy0; y < b->uy1; y++)
      for (unsigned x = b->ux0; x < b->ux1; x++)
         get_unit(f, dst + y * dst_stride + (size_t)x * sgx544_tex_src_unit_bytes(f),
                  src + sgx544_tex_twiddle(x, y, b->pw, b->ph) * f->unit_bytes);
}

void
sgx544_tex_decode_box(const struct sgx544_tex_fmt *f, unsigned w, unsigned h, uint8_t *dst,
                      size_t dst_stride, const uint8_t *src, unsigned x0, unsigned y0,
                      unsigned x1, unsigned y1)
{
   struct unit_box b;

   unit_box(f, w, h, x0, y0, x1, y1, &b);
   decode_any(f, &b, dst, dst_stride, src);
}

void
sgx544_tex_decode_level(const struct sgx544_tex_fmt *f, unsigned w0, unsigned h0, unsigned level,
                        uint8_t *dst, size_t dst_stride, const uint8_t *src, unsigned x0, unsigned y0,
                        unsigned x1, unsigned y1)
{
   struct unit_box b;

   level_box(f, w0, h0, level, x0, y0, x1, y1, &b);
   decode_any(f, &b, dst, dst_stride, src);
}

/* ---- the texture words ---- */

static bool
wrap_value(unsigned wrap, unsigned *out)
{
   switch (wrap) {
   case PIPE_TEX_WRAP_REPEAT:
      *out = SGX544_T0_WRAP_VAL_REPEAT;
      return true;
   case PIPE_TEX_WRAP_MIRROR_REPEAT:
      *out = SGX544_T0_WRAP_VAL_MIRROR;
      return true;
   case PIPE_TEX_WRAP_CLAMP_TO_EDGE:
   case PIPE_TEX_WRAP_CLAMP:
   case PIPE_TEX_WRAP_CLAMP_TO_BORDER: /* (the pixel program puts the border in: sgx544_border) */
      *out = SGX544_T0_WRAP_VAL_CLAMP;
      return true;
   default:
      return false; /* the mirrored clamps: no word known */
   }
}

bool
sgx544_tex_words_raw(const struct sgx544_tex_fmt *f, unsigned w, unsigned h,
                     const struct sgx544_tex_state *s, uint32_t base,
                     uint32_t t[SGX544_TEX_WORDS])
{
   unsigned wrap_s, wrap_t;
   bool mips = s->mipmapped && s->mip_filter != PIPE_TEX_MIPFILTER_NONE;
   uint32_t t0;

   if (!w || !h || w > SGX544_T1_SIZE_MAX || h > SGX544_T1_SIZE_MAX ||
       !wrap_value(s->wrap_s, &wrap_s) || !wrap_value(s->wrap_t, &wrap_t))
      return false;
   t0 = FIELD_PREP(SGX544_T0_WRAP_S_MASK, wrap_s) | FIELD_PREP(SGX544_T0_WRAP_T_MASK, wrap_t) |
        FIELD_PREP(SGX544_T0_LOD_BIAS_MASK, SGX544_T0_LOD_BIAS_VAL_NONE) |
        FIELD_PREP(SGX544_T0_LAST_LEVEL_MASK, !mips     ? SGX544_T0_LAST_LEVEL_VAL_NO_MIPS
                                              : s->last ? MIN2(s->last, SGX544_T0_LAST_LEVEL_VAL_MAX)
                                                        : SGX544_T0_LAST_LEVEL_VAL_MAX);
   if (s->min_linear)
      t0 |= SGX544_T0_MIN_LINEAR_FLAG;
   if (s->mag_linear)
      t0 |= SGX544_T0_MAG_LINEAR_FLAG;
   if (mips && s->mip_filter == PIPE_TEX_MIPFILTER_LINEAR)
      t0 |= SGX544_T0_MIP_LINEAR_FLAG;
   if (f->etc1)
      t0 |= SGX544_T0_ETC1_FLAG;
   t[0] = t0;
   t[1] = FIELD_PREP(SGX544_T1_HEIGHT_MASK, h - 1) | FIELD_PREP(SGX544_T1_WIDTH_MASK, w - 1) |
          FIELD_PREP(SGX544_T1_FORMAT_MASK, f->t1_format) |
          FIELD_PREP(SGX544_T1_LAYOUT_MASK, s->cube ? SGX544_T1_LAYOUT_VAL_CUBE
                                                    : SGX544_T1_LAYOUT_VAL_2D);
   t[2] = base;
   t[3] = SGX544_T3_B13_FLAG | FIELD_PREP(SGX544_T3_SELECT_MASK, f->t3_select);
   return true;
}

DEBUG_GET_ONCE_NUM_OPTION(sgx544_seamless, "SGX_SEAMLESS", SGX544_SEAMLESS_VAL_TPU)

unsigned
sgx544_seamless_mode(void)
{
   return (unsigned)debug_get_option_sgx544_seamless();
}

bool
sgx544_seamless_tpu(const struct pipe_resource *prsc, unsigned first_level,
                    const struct pipe_sampler_state *ss)
{
   /* a REPEAT wrap reads an NPOT level's LINEAR taps wrongly in a mipmap (seam_axis) */
   return sgx544_seamless_mode() == SGX544_SEAMLESS_VAL_TPU && ss->seamless_cube_map &&
          prsc->target == PIPE_TEXTURE_CUBE && ss->min_img_filter == PIPE_TEX_FILTER_LINEAR &&
          ss->mag_img_filter == PIPE_TEX_FILTER_LINEAR && !sgx544_tex_is_z24(prsc->format) &&
          !util_format_is_depth_or_stencil(prsc->format) &&
          util_is_power_of_two_nonzero(minify(prsc->width0, first_level));
}

bool
sgx544_tex_reads_mips(const struct pipe_sampler_view *view, const struct pipe_sampler_state *ss)
{
   return ss->min_mip_filter != PIPE_TEX_MIPFILTER_NONE && view->u.tex.last_level > view->u.tex.first_level;
}

bool
sgx544_tex_max_lod_fits(const struct pipe_sampler_view *view, const struct pipe_sampler_state *ss)
{
   if (!sgx544_tex_reads_mips(view, ss) ||
       ss->max_lod >= (float)(view->u.tex.last_level - view->u.tex.first_level))
      return true;
   return sgx544_tex_is_2d(view->target) &&
          (ss->min_mip_filter == PIPE_TEX_MIPFILTER_NEAREST || ss->max_lod <= 0.0f ||
           ss->max_lod == floorf(ss->max_lod));
}

/* the last level MAX_LOD leaves of a view of top + 1 levels, for a sampler whose clamp the words hold
 * (the level of a NEAREST mip filter: ES 3.0 3.8.10, ceil(lod + 1/2) - 1) */
static unsigned
max_lod_level(const struct pipe_sampler_state *ss, unsigned top)
{
   if (ss->max_lod >= (float)top)
      return top;
   if (ss->max_lod <= 0.0f)
      return 0;
   return ss->min_mip_filter == PIPE_TEX_MIPFILTER_NEAREST ? (unsigned)ceilf(ss->max_lod + 0.5f) - 1
                                                           : (unsigned)ss->max_lod;
}

bool
sgx544_tex_words(const struct pipe_sampler_view *view, const struct pipe_sampler_state *ss,
                 uint32_t base, uint32_t t[SGX544_TEX_WORDS])
{
   return sgx544_tex_copy_words(view, ss, false, base, t);
}

bool
sgx544_tex_copy_words(const struct pipe_sampler_view *view, const struct pipe_sampler_state *ss,
                      bool half, uint32_t base, uint32_t t[SGX544_TEX_WORDS])
{
   const struct pipe_resource *prsc = view->texture;
   struct sgx544_tex_fmt f;
   struct sgx544_tex_state s;
   unsigned first = view->u.tex.first_level;

   if (!sgx544_tex_copy_format(prsc, half, &f))
      return false;
   /* a texture at address 0 is page 0: the texture unit faults there (BIF requestor b1). The
    * unit is refused instead, as one with no texture word */
   if (!base) {
      assert(!"a texture state of base 0");
      return false;
   }
   s = (struct sgx544_tex_state){
      .wrap_s = ss->wrap_s,
      .wrap_t = ss->wrap_t,
      .min_linear = ss->min_img_filter == PIPE_TEX_FILTER_LINEAR,
      .mag_linear = ss->mag_img_filter == PIPE_TEX_FILTER_LINEAR,
      .mip_filter = ss->min_mip_filter,
      .mipmapped = view->u.tex.last_level > first,
      .cube = prsc->target == PIPE_TEXTURE_CUBE,
   };
   if (sgx544_tex_reads_mips(view, ss)) {
      const unsigned w = minify(prsc->width0, first), h = minify(prsc->height0, first);
      const unsigned top = view->u.tex.last_level - first;
      const unsigned last = !s.cube && sgx544_tex_max_lod_fits(view, ss) ? max_lod_level(ss, top) : top;

      if (last < util_logbase2(MAX2(w, h)))
         s.last = last;
      if (!last) {
         /* level 0 alone, and magnified where MAX_LOD is 0 or less */
         s.mipmapped = false;
         if (ss->max_lod <= 0.0f)
            s.min_linear = s.mag_linear;
      }
   }
   /* the TPU's own seamless filter: a REPEAT tap past a face's edge reads the face across it */
   if (sgx544_seamless_tpu(prsc, first, ss))
      s.wrap_s = s.wrap_t = PIPE_TEX_WRAP_REPEAT;
   /* a depth texture's bytes are not filtered: the depth is put back together from one texel */
   if (sgx544_tex_is_z24(prsc->format)) {
      s.min_linear = s.mag_linear = false;
      if (s.mip_filter == PIPE_TEX_MIPFILTER_LINEAR)
         s.mip_filter = PIPE_TEX_MIPFILTER_NEAREST;
   }
   return sgx544_tex_words_raw(&f, minify(prsc->width0, first), minify(prsc->height0, first), &s,
                               base, t);
}

/* whether the magnification of a LINEAR filter beside a NEAREST_MIPMAP one goes up to a level of
 * detail of 0.5 (OpenGL 2.1 3.8.9, ES 2.0 3.7.8), not to 0 (OpenGL ES 3.0 3.8.10, whose contexts the
 * state tracker marks by their seamless cube maps) */
static bool
magnifies_to_half(const struct pipe_sampler_state *ss)
{
   return ss->min_mip_filter != PIPE_TEX_MIPFILTER_NONE && !ss->seamless_cube_map;
}

/* a size of the wrap's axis the sampler reads its LINEAR taps wrongly over, in a mipmap */
static bool
seam_axis(enum pipe_tex_wrap wrap, unsigned n)
{
   return wrap == PIPE_TEX_WRAP_REPEAT && !util_is_power_of_two_nonzero(n);
}

bool
sgx544_tex_level_reads(const struct pipe_sampler_view *view, const struct pipe_sampler_state *ss,
                       struct sgx_level_reads *r)
{
   const struct pipe_resource *prsc = view->texture;
   const unsigned first = view->u.tex.first_level;
   const unsigned levels = view->u.tex.last_level - first + 1;
   const bool min_linear = ss->min_img_filter == PIPE_TEX_FILTER_LINEAR;
   const bool mag_linear = ss->mag_img_filter == PIPE_TEX_FILTER_LINEAR;
   const unsigned w = minify(prsc->width0, first), h = minify(prsc->height0, first);
   struct sgx544_tex_fmt f;

   *r = (struct sgx_level_reads){0};
   if ((!sgx544_tex_is_2d(view->target) && !sgx544_tex_is_array(view->target)) || levels < 2 ||
       levels > SGX_LEVEL_READS_MAX || ss->min_mip_filter == PIPE_TEX_MIPFILTER_NONE ||
       (!min_linear && !mag_linear) || (!seam_axis(ss->wrap_s, w) && !seam_axis(ss->wrap_t, h)) ||
       sgx544_tex_is_z24(prsc->format) || !sgx544_tex_res_format(prsc, &f))
      return false;
   struct sgx544_tex_state s = {.wrap_s = ss->wrap_s,
                                .wrap_t = ss->wrap_t,
                                .mip_filter = PIPE_TEX_MIPFILTER_NONE};

   for (unsigned l = 0; l < levels; l++) {
      const size_t at = sgx544_tex_level_offset(&f, w, h, l);
      uint32_t t[SGX544_TEX_WORDS];

      /* (one filter for both ways: the program knows which one the LOD asks for) */
      s.min_linear = s.mag_linear = min_linear;
      if (at % SGX544_TEX_LEVEL_ALIGN || !sgx544_tex_words_raw(&f, minify(w, l), minify(h, l), &s, 0, t))
         return false;
      r->t0_min = t[0];
      r->t1[l] = t[1];
      r->at[l] = at;
      s.min_linear = s.mag_linear = mag_linear;
      if (!sgx544_tex_words_raw(&f, minify(w, l), minify(h, l), &s, 0, t))
         return false;
      r->t0_mag = t[0];
   }
   r->levels = levels;
   r->mip_linear = ss->min_mip_filter == PIPE_TEX_MIPFILTER_LINEAR;
   r->mag_half = mag_linear && !min_linear && magnifies_to_half(ss);
   return true;
}

/* an axis of n texels whose LINEAR taps the sampler takes wrongly at the wrap */
static bool
npot_wrap_axis(enum pipe_tex_wrap wrap, unsigned n)
{
   return (wrap == PIPE_TEX_WRAP_REPEAT || wrap == PIPE_TEX_WRAP_MIRROR_REPEAT) &&
          !util_is_power_of_two_nonzero(n);
}

bool
sgx544_tex_npot_wrap(const struct pipe_sampler_view *view, const struct pipe_sampler_state *ss, unsigned form,
                     unsigned lod_mode, struct sgx_npot_wrap *w)
{
   const struct pipe_resource *prsc = view->texture;
   const unsigned first = view->u.tex.first_level;
   const bool linear = ss->min_img_filter == PIPE_TEX_FILTER_LINEAR || ss->mag_img_filter == PIPE_TEX_FILTER_LINEAR;
   struct sgx544_tex_fmt f;

   *w = (struct sgx_npot_wrap){0};
   /* (a 2D array's layers alike: the program's reads keep the layer, sgx_lower_npot_wrap) */
   const bool flat = (view->target == PIPE_TEXTURE_2D && prsc->target == PIPE_TEXTURE_2D) ||
                     (sgx544_tex_is_array(view->target) && prsc->target == view->target);

   if (!form || !flat ||
       view->u.tex.last_level < first || !sgx544_tex_format(prsc->format, &f) ||
       sgx544_tex_is_z24(prsc->format) || util_format_is_pure_integer(view->format))
      return false;
   const unsigned size[SGX_NPOT_WRAP_AXES] = {minify(prsc->width0, first), minify(prsc->height0, first)};
   const enum pipe_tex_wrap wrap[SGX_NPOT_WRAP_AXES] = {ss->wrap_s, ss->wrap_t};
   bool npot = false, npot_wrap = false;

   for (unsigned a = 0; a < SGX_NPOT_WRAP_AXES; a++) {
      npot |= !util_is_power_of_two_nonzero(size[a]);
      if (!npot_wrap_axis(wrap[a], size[a]))
         continue;
      npot_wrap = true;
      if (!linear)
         continue;
      w->axes |= BITFIELD_BIT(a);
      if (wrap[a] == PIPE_TEX_WRAP_MIRROR_REPEAT)
         w->mirror |= BITFIELD_BIT(a);
   }
   w->top = view->u.tex.last_level - first;
   w->mip = !w->top                                          ? SGX_NPOT_WRAP_MIP_NONE
            : ss->min_mip_filter == PIPE_TEX_MIPFILTER_LINEAR  ? SGX_NPOT_WRAP_MIP_LINEAR
            : ss->min_mip_filter == PIPE_TEX_MIPFILTER_NEAREST ? SGX_NPOT_WRAP_MIP_NEAREST
                                                               : SGX_NPOT_WRAP_MIP_NONE;
   w->mag_linear = ss->mag_img_filter == PIPE_TEX_FILTER_LINEAR;
   w->min_linear = ss->min_img_filter == PIPE_TEX_FILTER_LINEAR;
   w->mag_half = w->mip != SGX_NPOT_WRAP_MIP_NONE && w->mag_linear && !w->min_linear &&
                 magnifies_to_half(ss);
   /* the sampler's LOD of an NPOT mipmap (sgx_compiler.h SGX_NPOT_LOD_*): BAND's and FLAT's read takes
    * the program's */
   w->lod_fix = form != SGX_NPOT_WRAP_FORM_FULL && w->mip != SGX_NPOT_WRAP_MIP_NONE && npot &&
                (lod_mode == SGX_NPOT_LOD_ALL || (lod_mode == SGX_NPOT_LOD_WRAP && npot_wrap));
   if (!w->axes && !w->lod_fix) {
      *w = (struct sgx_npot_wrap){0};
      return false;
   }
   w->form = form;
   if (w->mip == SGX_NPOT_WRAP_MIP_NONE)
      w->top = 0;
   w->size[0] = size[0];
   w->size[1] = size[1];
   return true;
}

/* the best grid on so many pages into *s, if it is better than *best texels (0: none yet) */
static void
slice_grid_pages(struct sgx_slices *s, unsigned pages, size_t *best, unsigned *best_side)
{
   const unsigned tile_w = s->size[0] + 2 * SGX_SLICE_GUTTER, d = s->size[2];

   for (unsigned cols = 1; cols <= d && cols * tile_w <= SGX544_T1_SIZE_MAX; cols++) {
      struct sgx_slices at = *s;

      at.cols = cols;
      at.rows = DIV_ROUND_UP(d, cols);
      at.pages = pages;
      const unsigned tiles_h = sgx544_tex_slices_h(&at);
      const size_t texels = (size_t)sgx544_tex_pad(cols * tile_w) * sgx544_tex_pad(tiles_h) * pages;

      /* of grids of the same size, the squarest: the sampler keeps 15 bits of a coordinate's
       * mantissa, so a read's error grows with its distance from the atlas's origin (a tablet run,
       * 2026-12-24: 3/64 of a texel at y 3836) */
      const unsigned side = MAX2(cols * tile_w, tiles_h);

      if (tiles_h > SGX544_T1_SIZE_MAX ||
          (*best && (texels > *best || (texels == *best && side >= *best_side))))
         continue;
      *best = texels;
      *best_side = side;
      *s = at;
   }
}

bool
sgx544_tex_slice_grid(unsigned w, unsigned h, unsigned d, unsigned levels, struct sgx_slices *s)
{
   size_t best = 0;
   unsigned best_side = 0;

   *s = (struct sgx_slices){.size = {w, h, d}, .levels = levels};
   if (!w || !h || !d || levels > SGX_SLICE_LEVELS_MAX)
      return false;
   /* (a read is one of each page, so as few as have the room) */
   for (unsigned pages = 1; !best && pages <= SGX_SLICE_PAGES_MAX; pages++)
      slice_grid_pages(s, pages, &best, &best_side);
   return best != 0;
}

unsigned
sgx544_tex_slices_w(const struct sgx_slices *s)
{
   return s->cols * (s->size[0] + 2 * SGX_SLICE_GUTTER);
}

unsigned
sgx544_tex_slices_h(const struct sgx_slices *s)
{
   return sgx_slices_level_y(s, MAX2(s->levels, 1));
}

size_t
sgx544_tex_slices_page_bytes(const struct sgx544_tex_fmt *f, const struct sgx_slices *s)
{
   const size_t bytes = sgx544_tex_level_bytes(f, sgx544_tex_slices_w(s), sgx544_tex_slices_h(s));

   return s->pages > 1 ? ALIGN_POT(bytes, (size_t)SGX544_ARRAY_LAYER_ALIGN) : bytes;
}

size_t
sgx544_tex_slices_bytes(const struct sgx544_tex_fmt *f, const struct sgx_slices *s)
{
   return MAX2(s->pages, 1) * sgx544_tex_slices_page_bytes(f, s);
}

/* the places of texel i of n along a tile's side: its own and, at an edge, the opposite gutter's */
static unsigned
slice_places(unsigned i, unsigned n, unsigned at[3])
{
   unsigned k = 0;

   at[k++] = i + SGX_SLICE_GUTTER;
   if (i == 0)
      at[k++] = n + SGX_SLICE_GUTTER;
   if (i == n - 1)
      at[k++] = 0;
   return k;
}

void
sgx544_tex_encode_slice(const struct sgx544_tex_fmt *f, const struct sgx_slices *s, unsigned level,
                        unsigned z, uint8_t *dst, const uint8_t *src, size_t src_stride, unsigned x0,
                        unsigned y0, unsigned x1, unsigned y1)
{
   const unsigned w = u_minify(s->size[0], level), h = u_minify(s->size[1], level);
   const unsigned pw = sgx544_tex_pad(sgx544_tex_slices_w(s));
   const unsigned ph = sgx544_tex_pad(sgx544_tex_slices_h(s));
   const unsigned tx = z % s->cols * (w + 2 * SGX_SLICE_GUTTER);
   const unsigned row = z / s->cols, rows = sgx_slices_level_rows(s, level);
   const unsigned ty = sgx_slices_level_y(s, level) + row % rows * (h + 2 * SGX_SLICE_GUTTER);

   if (level >= MAX2(s->levels, 1) || z >= u_minify(s->size[2], level))
      return;
   dst += row / rows * sgx544_tex_slices_page_bytes(f, s);
   for (unsigned y = y0; y < MIN2(y1, h); y++) {
      unsigned ys[3], ny = slice_places(y, h, ys);

      for (unsigned x = x0; x < MIN2(x1, w); x++) {
         unsigned xs[3], nx = slice_places(x, w, xs);

         for (unsigned j = 0; j < ny; j++)
            for (unsigned i = 0; i < nx; i++)
               put_unit(f, dst + sgx544_tex_twiddle(tx + xs[i], ty + ys[j], pw, ph) * f->unit_bytes,
                        src + y * src_stride + (size_t)x * sgx544_tex_src_unit_bytes(f));
      }
   }
}

bool
sgx544_tex_wrap(unsigned wrap, unsigned *out)
{
   unsigned word;

   if (!wrap_value(wrap, &word))
      return false;
   *out = word == SGX544_T0_WRAP_VAL_REPEAT   ? SGX_SLICE_WRAP_REPEAT
          : word == SGX544_T0_WRAP_VAL_MIRROR ? SGX_SLICE_WRAP_MIRROR
                                              : SGX_SLICE_WRAP_CLAMP;
   return true;
}

bool
sgx544_tex_slice_state(const struct pipe_sampler_state *ss, unsigned first, unsigned last,
                       struct sgx_slices *s)
{
   const bool min_linear = ss->min_img_filter == PIPE_TEX_FILTER_LINEAR;
   const bool mag_linear = ss->mag_img_filter == PIPE_TEX_FILTER_LINEAR;
   const unsigned wrap[SGX_SLICE_AXES] = {ss->wrap_s, ss->wrap_t, ss->wrap_r};

   for (unsigned i = 0; i < SGX_SLICE_AXES; i++) {
      unsigned w;

      if (!sgx544_tex_wrap(wrap[i], &w))
         return false;
      s->wrap[i] = w;
   }
   /* (with a filter each way the slices are mixed for both, and the NEAREST one rounds) */
   s->linear = min_linear || mag_linear;
   s->snap = min_linear == mag_linear ? SGX_SLICE_SNAP_NONE
             : mag_linear             ? SGX_SLICE_SNAP_MIN
                                      : SGX_SLICE_SNAP_MAG;
   s->first = first;
   s->sampled = 1;
   s->fetched = last - first + 1;
   if (ss->min_mip_filter != PIPE_TEX_MIPFILTER_NONE && last > first) {
      s->sampled = last - first + 1;
      s->mip = ss->min_mip_filter == PIPE_TEX_MIPFILTER_LINEAR ? SGX_SLICE_MIP_LINEAR
                                                               : SGX_SLICE_MIP_NEAREST;
   }
   s->mag_half = s->snap == SGX_SLICE_SNAP_MIN && magnifies_to_half(ss);
   if (s->mip || s->snap) {
      s->bias = ss->lod_bias;
      s->min_lod = MAX2(ss->min_lod, 0.0f);
      s->max_lod = MIN2(ss->max_lod, (float)SGX_SLICE_LEVELS_MAX);
   }
   return true;
}

bool
sgx544_tex_slice_words(const struct sgx544_tex_fmt *f, const struct sgx_slices *s,
                       uint32_t base, uint32_t t[4])
{
   const struct sgx544_tex_state st = {
      .wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
      .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
      .min_linear = s->linear,
      .mag_linear = s->linear,
      .mip_filter = PIPE_TEX_MIPFILTER_NONE,
   };

   return sgx544_tex_words_raw(f, sgx_slices_image_w(s), sgx_slices_image_h(s), &st, base, t);
}

bool
sgx544_tex_view_swizzle(enum pipe_format format, const uint8_t swz[4], uint16_t *out)
{
   unsigned sw[4] = {swz[0], swz[1], swz[2], swz[3]};

   if (sgx544_tex_is_es3(format)) {
      /* GL's 0, 0, 1 for the channels the texel lacks; RG8's green comes back as alpha */
      const unsigned n = util_format_get_nr_components(format);

      for (unsigned c = 0; c < 4; c++) {
         if (sw[c] > PIPE_SWIZZLE_W)
            continue;
         if (sw[c] >= n || (sw[c] == PIPE_SWIZZLE_W && !util_format_has_alpha(format)))
            sw[c] = sw[c] == PIPE_SWIZZLE_W ? PIPE_SWIZZLE_1 : PIPE_SWIZZLE_0;
         else if ((format == PIPE_FORMAT_R8G8_UNORM || format == PIPE_FORMAT_R8G8_SRGB ||
                   format == PIPE_FORMAT_R8G8_UINT ||
                   format == PIPE_FORMAT_R8G8_SINT) && sw[c] == PIPE_SWIZZLE_Y)
            sw[c] = PIPE_SWIZZLE_W;
      }
   }
   if (util_format_get_blocksize(format) == 4 && !util_format_has_alpha(format) &&
       !util_format_is_depth_or_stencil(format) &&
       util_format_description(format)->channel[3].type == UTIL_FORMAT_TYPE_VOID)
      for (unsigned c = 0; c < 4; c++)
         if (sw[c] == PIPE_SWIZZLE_W)
            sw[c] = PIPE_SWIZZLE_1;
   if (sw[0] == PIPE_SWIZZLE_X && sw[1] == PIPE_SWIZZLE_Y && sw[2] == PIPE_SWIZZLE_Z &&
       sw[3] == PIPE_SWIZZLE_W)
      return false;
   *out = 0x8000u | sw[0] | sw[1] << 3 | sw[2] << 6 | sw[3] << 9;
   return true;
}

bool
sgx544_tex_linear_layout(unsigned w, unsigned pitch, unsigned *layout)
{
   if (!w || !pitch || pitch < w || pitch > SGX544_STRIDED_PITCH_MAX_TEXELS ||
       pitch % SGX544_LINEAR_PITCH_ROUND_TEXELS)
      return false;
   *layout = pitch == align(w, SGX544_LINEAR_PITCH_ROUND_TEXELS)
                ? SGX544_T1_LAYOUT_VAL_LINEAR
                : SGX544_T1_LAYOUT_VAL_STRIDED;
   return true;
}

bool
sgx544_tex_target_words(enum pipe_format format, unsigned w, unsigned h, uint32_t va,
                        unsigned pitch, uint32_t t[SGX544_TEX_WORDS])
{
   const struct sgx544_tex_state s = {
      .wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
      .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
      .mip_filter = PIPE_TEX_MIPFILTER_NONE,
   };
   struct sgx544_tex_fmt f;
   unsigned layout;

   if (!sgx544_tex_format(format, &f) || f.etc1 || !sgx544_tex_words_raw(&f, w, h, &s, va, t) ||
       !sgx544_tex_linear_layout(w, pitch, &layout))
      return false;
   sgx544_tex_set_layout(t, layout, pitch);
   return true;
}

void
sgx544_tex_set_layout(uint32_t t[SGX544_TEX_WORDS], unsigned layout, unsigned pitch)
{
   t[1] = (t[1] & ~SGX544_T1_LAYOUT_MASK) | FIELD_PREP(SGX544_T1_LAYOUT_MASK, layout);
   if (layout == SGX544_T1_LAYOUT_VAL_STRIDED) {
      unsigned m1 = pitch - 1;

      t[0] &= ~(SGX544_T0_PITCH_LOW_MASK | SGX544_T0_PITCH_REST_MASK);
      t[0] |= FIELD_PREP(SGX544_T0_PITCH_LOW_MASK, m1 & BITFIELD_MASK(SGX544_T0_PITCH_LOW_BITS)) |
              FIELD_PREP(SGX544_T0_PITCH_REST_MASK, m1 >> SGX544_T0_PITCH_LOW_BITS);
   }
}
