/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * Textures in the SGX545's texture heap, as docs/TEX.md measured them (and
 * the textures session's tools/tex/sgxtex.c checks): power-of-two levels
 * twiddled (square tiles of min(w, h, 16), Morton order with y in the lowest
 * bit; on the SGX530 the tiles in Morton order too, tile_at), anything else
 * linear with the pitch rounded up to 8 texels; mip level n+1 right after
 * level n.
 */

#include <stdlib.h>
#include <string.h>
#ifdef __SSE2__
#include <emmintrin.h>
#endif

#include "util/format/u_format.h"
#include "util/format_srgb.h"
#include "util/u_atomic.h"
#include "util/u_call_once.h"
#include "util/u_debug.h"
#include "util/u_math.h"

#include "sgx_context.h"
#include "sgx_core.h"
#include "sgx_csb.h"
#include "sgx_resource.h"
#include "sgx_screen.h"
#include "sgx_fprint.h"
#include "sgx_tex544.h"
#include "sgx_tex_layout.h"
#include "sgx_texture.h"

#define TILE 16u
/* how long a sampled copy waits for a submitted render that sampled the old one */
#define SGX_TEX544_COPY_WAIT_MS 2000u
/* the most memory kept in sampled copies that newer ones replaced, a process: past it a write
 * waits for the renders (at 4 frames in flight, 1024x1024 RGBA changed each frame keeps 16 MiB) */
#define SGX_TEX544_RETIRED_MAX_BYTES (32u << 20)
/* kicks after its replacement that an idle copy is kept for the next write's use */
#define SGX_TEX544_RETIRED_KEEP_KICKS 16u
#define SGX_TEX544_RETIRED_FIRST 16u /* entries the list starts with */
#define SGX_TEX544_COPY_ALIGN 4096u

bool
sgx_tbo_format(enum pipe_format format)
{
   const struct util_format_description *d = util_format_description(format);
   unsigned bits = 0;

   if (!d || d->layout != UTIL_FORMAT_LAYOUT_PLAIN || d->is_mixed ||
       util_format_is_depth_or_stencil(format) || d->block.width != 1 ||
       d->block.height != 1)
      return false;
   /* a texel of 1, 2, 4, 8, 12 or 16 bytes, a channel inside one word */
   if (d->block.bits != 8 && d->block.bits != 16 && d->block.bits % 32)
      return false;
   if (d->block.bits > 128)
      return false;
   for (unsigned c = 0; c < d->nr_channels; c++) {
      const struct util_format_channel_description *ch = &d->channel[c];

      if (ch->type == UTIL_FORMAT_TYPE_VOID)
         continue;
      if ((ch->size != 8 && ch->size != 16 && ch->size != 32) ||
          ch->shift % ch->size)
         return false;
      /* fixed point and scaled integers aren't buffer formats */
      if (ch->type == UTIL_FORMAT_TYPE_FIXED ||
          (ch->type == UTIL_FORMAT_TYPE_FLOAT && ch->size == 8) ||
          (ch->type != UTIL_FORMAT_TYPE_FLOAT && !ch->normalized &&
           !ch->pure_integer))
         return false;
      bits += ch->size;
   }
   return bits && !util_format_is_srgb(format);
}

unsigned
sgx_tex_format(enum pipe_format format)
{
   switch (format) {
   /* an sRGB format is its linear twin here: the fragment shader decodes
    * what it samples (lower_srgb, sgx_fs_for) */
   /* The 8888 formats are sampled so the texel arrives in the color
    * output's byte order, B, G, R, A, as the DDK binds them: the compiler
    * unpacks those units zyxw (sgx_compile_options.tex_bgra, sgx_tex_bgra), and
    * a texel that is the color as it is takes no instruction.  R, G, B, A
    * bytes in memory are 0x0d, B, G, R, A bytes 0x0c (docs/TEX.md §1). */
   case PIPE_FORMAT_R8G8B8A8_UNORM:
   case PIPE_FORMAT_R8G8B8X8_UNORM:
   case PIPE_FORMAT_R8G8B8A8_SRGB:
   case PIPE_FORMAT_R8G8B8X8_SRGB:
   case PIPE_FORMAT_R8_UNORM: /* stored as RGBA8 (sgx_tex_bpp) */
   case PIPE_FORMAT_R8G8_UNORM:
   /* the sRGB R and RG texels: the same bytes, decoded in the shader
    * (lower_srgb), and rendered into as their linear twin */
   case PIPE_FORMAT_R8_SRGB:
   case PIPE_FORMAT_R8G8_SRGB:
   /* integer bytes, NEAREST: the compiler unpacks them (zero- or
    * sign-extended) from the RGBA8 texel */
   case PIPE_FORMAT_R8G8B8A8_UINT:
   case PIPE_FORMAT_R8G8B8A8_SINT:
   case PIPE_FORMAT_R8_UINT:
   case PIPE_FORMAT_R8_SINT:
   case PIPE_FORMAT_R8G8_UINT:
   case PIPE_FORMAT_R8G8_SINT:
   /* snorm bytes stored offset binary (sgx_tex_snorm): an unsigned byte the
    * TPU filters, the shader taking 128 off */
   case PIPE_FORMAT_R8G8B8A8_SNORM:
   case PIPE_FORMAT_R8_SNORM:
   case PIPE_FORMAT_R8G8_SNORM:
      return 0x0d;
   case PIPE_FORMAT_B8G8R8A8_UNORM:
   case PIPE_FORMAT_B8G8R8X8_UNORM:
   case PIPE_FORMAT_B8G8R8A8_SRGB:
   case PIPE_FORMAT_B8G8R8X8_SRGB:
      return 0x0c;
   case PIPE_FORMAT_B5G6R5_UNORM:
      return 0x05;
   case PIPE_FORMAT_A8_UNORM:
      return 0x19;
   case PIPE_FORMAT_L8_UNORM:
   case PIPE_FORMAT_L8_SRGB:
      return 0x1a;
   case PIPE_FORMAT_L8A8_UNORM:
   case PIPE_FORMAT_L8A8_SRGB:
      return 0x1b;
   /* depths as F32 (sgx_tex_depth) */
   case PIPE_FORMAT_Z16_UNORM:
   case PIPE_FORMAT_Z24X8_UNORM:
   case PIPE_FORMAT_Z24_UNORM_S8_UINT:
   case PIPE_FORMAT_Z32_FLOAT:
   case PIPE_FORMAT_Z32_FLOAT_S8X24_UINT:
   /* 32-bit words returned unchanged (docs/GL3.md, H2): R32 one a texel;
    * RG32 and RGBA32 as an R32 plane a channel (sgx_tex_raw32), the
    * compiler reading each */
   case PIPE_FORMAT_R32_UINT:
   case PIPE_FORMAT_R32_SINT:
   case PIPE_FORMAT_R32_FLOAT:
   case PIPE_FORMAT_R32G32_UINT:
   case PIPE_FORMAT_R32G32_SINT:
   case PIPE_FORMAT_R32G32B32A32_UINT:
   case PIPE_FORMAT_R32G32B32A32_SINT:
   /* float: F32 planes as for RGBA32, those that aren't F32 already
    * converted on upload (sgx_tex_f32_conv) */
   case PIPE_FORMAT_R32G32_FLOAT:
   case PIPE_FORMAT_R32G32B32A32_FLOAT:
   case PIPE_FORMAT_R16_FLOAT:
   case PIPE_FORMAT_R16G16_FLOAT:
   case PIPE_FORMAT_R16G16B16A16_FLOAT:
   case PIPE_FORMAT_R11G11B10_FLOAT:
   case PIPE_FORMAT_R9G9B9E5_FLOAT:
   case PIPE_FORMAT_R10G10B10A2_UNORM:
   /* 16-bit and 10-bit integers: a word a channel, widened on upload */
   case PIPE_FORMAT_R16_UINT:
   case PIPE_FORMAT_R16_SINT:
   case PIPE_FORMAT_R16G16_UINT:
   case PIPE_FORMAT_R16G16_SINT:
   case PIPE_FORMAT_R16G16B16A16_UINT:
   case PIPE_FORMAT_R16G16B16A16_SINT:
   case PIPE_FORMAT_R10G10B10A2_UINT:
      return 0x12;
   /* 16-bit norm: one F32 plane a channel, as the 16-bit floats are
    * (GL 3.0's R16, RG16, RGBA16; GL 3.1's snorm ones; st's ETC2 EAC
    * stand-ins, st_format.c) */
   case PIPE_FORMAT_R16_UNORM:
   case PIPE_FORMAT_R16G16_UNORM:
   case PIPE_FORMAT_R16G16B16A16_UNORM:
   case PIPE_FORMAT_R16_SNORM:
   case PIPE_FORMAT_R16G16_SNORM:
   case PIPE_FORMAT_R16G16B16A16_SNORM:
      return 0x12;
   default:
      return 0;
   }
}

DEBUG_GET_ONCE_BOOL_OPTION(sgx_no_f16x2, "SGX_NO_F16X2", false)

/* RG16F and RGBA16F as planes of F16 pairs, R | G << 16 then B | A << 16:
 * one pass a pair renders them, a read a pair samples them.  SGX_NO_F16X2=1:
 * F32 planes, one a channel */
bool
sgx_tex_half_pairs(enum pipe_format format)
{
   return (format == PIPE_FORMAT_R16G16_FLOAT ||
           format == PIPE_FORMAT_R16G16B16A16_FLOAT) &&
          !debug_get_option_sgx_no_f16x2();
}

/* The 32-bit words of a texel of an R32, RG32 or RGBA32 format (1, 2, 4);
 * RG32 and RGBA32 are stored planar, one R32 texture a channel at
 * sgx_tex_plane_stride apart, so that a pass per channel can render into
 * them (the PBE writes 32 bits a pixel) and a read per channel sample them;
 * F16 pairs a word a pair (sgx_tex_half_pairs); 0 for other formats */
unsigned
sgx_tex_raw32(enum pipe_format format)
{
   if (sgx_tex_half_pairs(format))
      return util_format_get_blocksize(format) / 4;
   switch (format) {
   case PIPE_FORMAT_R32_UINT:
   case PIPE_FORMAT_R32_SINT:
   case PIPE_FORMAT_R32_FLOAT:
   case PIPE_FORMAT_R16_FLOAT:
   case PIPE_FORMAT_R16_UINT:
   case PIPE_FORMAT_R16_SINT:
   case PIPE_FORMAT_R16_UNORM:
   case PIPE_FORMAT_R16_SNORM:
      return 1;
   case PIPE_FORMAT_R32G32_UINT:
   case PIPE_FORMAT_R32G32_SINT:
   case PIPE_FORMAT_R32G32_FLOAT:
   case PIPE_FORMAT_R16G16_FLOAT:
   case PIPE_FORMAT_R16G16_UINT:
   case PIPE_FORMAT_R16G16_SINT:
   case PIPE_FORMAT_R16G16_UNORM:
   case PIPE_FORMAT_R16G16_SNORM:
      return 2;
   case PIPE_FORMAT_R32G32B32A32_UINT:
   case PIPE_FORMAT_R32G32B32A32_SINT:
   case PIPE_FORMAT_R32G32B32A32_FLOAT:
   case PIPE_FORMAT_R16G16B16A16_FLOAT:
   case PIPE_FORMAT_R11G11B10_FLOAT:
   case PIPE_FORMAT_R9G9B9E5_FLOAT:
   case PIPE_FORMAT_R10G10B10A2_UNORM:
   case PIPE_FORMAT_R16G16B16A16_UINT:
   case PIPE_FORMAT_R16G16B16A16_SINT:
   case PIPE_FORMAT_R10G10B10A2_UINT:
   case PIPE_FORMAT_R16G16B16A16_UNORM:
   case PIPE_FORMAT_R16G16B16A16_SNORM:
      return 4;
   default:
      return 0;
   }
}

/* the same of a resource's rows: an SGX544 render target's texels of one or two words are kept as
 * they are (sgx544_rt_words) */
unsigned
sgx_tex_planes(const struct pipe_resource *prsc)
{
   const unsigned n = sgx_screen(prsc->screen)->core->usse == SGX_USSE2 ? sgx544_rt_words(prsc->format) : 0;

   return n ? n : sgx_tex_raw32(prsc->format);
}

/* whether those words are not the format's own */
static bool
words_converted(const struct pipe_resource *prsc)
{
   const unsigned n = sgx_tex_planes(prsc);

   return n && util_format_get_blocksize(prsc->format) != n * 4;
}

/* A float (or 10-bit) format no sampler format is known for (docs/GL3.md,
 * H2): stored as the F32 planes of its channels, converted from the CPU
 * copy's format on upload and back on readback.  A 16- or 10-bit integer
 * one the same way, its channels as 32-bit integers (unpack_rgba gives
 * them so).  The TPU doesn't filter F32:
 * LINEAR is four taps in the shader (lower_srgb_filter) */
bool
sgx_tex_f32_conv(enum pipe_format format)
{
   unsigned n = sgx_tex_raw32(format);

   return n && util_format_get_blocksize(format) != n * 4;
}

/* a 16- or 10-bit integer format stored a 32-bit word a channel */
bool
sgx_tex_int_conv(enum pipe_format format)
{
   return sgx_tex_f32_conv(format) && util_format_is_pure_integer(format);
}

/* float texels of a planar format, filtered in the shader when LINEAR */
bool
sgx_tex_float_planes(enum pipe_format format)
{
   return sgx_tex_raw32(format) && !util_format_is_pure_integer(format) &&
          !util_format_is_depth_or_stencil(format);
}

/* A unorm format stored as F32 planes, rendered at its own steps: RGB10_A2
 * and the 16-bit ones (the program's rt_unorm) */
bool
sgx_tex_unorm_planes(enum pipe_format format)
{
   return format == PIPE_FORMAT_R10G10B10A2_UNORM ||
          format == PIPE_FORMAT_R16_UNORM ||
          format == PIPE_FORMAT_R16G16_UNORM ||
          format == PIPE_FORMAT_R16G16B16A16_UNORM;
}

/* An snorm format, stored offset binary (each byte XOR 0x80, so -1..1 is
 * 1..255 and the TPU's filter, linear in the byte, stays right); the shader
 * maps the unorm value back: max(v * 255 / 127 - 128 / 127, -1) */
bool
sgx_tex_snorm(enum pipe_format format)
{
   return format == PIPE_FORMAT_R8G8B8A8_SNORM ||
          format == PIPE_FORMAT_R8_SNORM || format == PIPE_FORMAT_R8G8_SNORM;
}

/* stored as F32 words, sampled as T1 0x12 (sgx_tex_depth, sgx_tex_raw32) */
bool
sgx_tex_word32(enum pipe_format format)
{
   return sgx_tex_format(format) == SGX_TEXSTATE_FORMAT_F32;
}

/* a level's width in device texels (a plane's, for a planar format) */
static unsigned
dev_width(enum pipe_format format, unsigned w)
{
   (void)format;
   return w;
}

/* A core whose PBE stores B, G, R, A bytes only (pbe_bgra_only), so
 * its textures of R, G, B, A bytes (T1 0x0d: RGBA8, and R8 and RG8 widened
 * to it) are kept as B, G, R, A bytes and sampled as 0x0c, which delivers
 * the same texel; encode_rect and decode_box swap R and B.  The SGX544's R8
 * and RG8 targets the same way: its pixel program writes the BGRA8888 word
 * alone (sgx544_tex_rt8) */
bool
sgx_tex_rb_swap(const struct pipe_resource *prsc)
{
   const struct sgx_resource *res = (const struct sgx_resource *)prsc;

   return res->texture && !res->plane_format &&
          sgx_tex_format(prsc->format) == 0x0d &&
          (sgx_screen(prsc->screen)->core->pbe_bgra_only || sgx544_tex_rt8(prsc));
}

static inline void
swap_rb(uint8_t *t)
{
   uint8_t r = t[0];

   t[0] = t[2];
   t[2] = r;
}

/* sampled B, G, R, A ordered (sgx_tex_format): the compiler unpacks zyxw */
bool
sgx_tex_bgra(enum pipe_format format)
{
   unsigned f = sgx_tex_format(format);

   return f == 0x0c || f == 0x0d;
}

/* A depth texture is F32 on the device whatever its format, in rows of a
 * multiple of 32 texels read strided (T1 layout 6); the CPU copy keeps its
 * own format.  The TPU doesn't filter it. */
bool
sgx_tex_depth(enum pipe_format format)
{
   return util_format_is_depth_or_stencil(format) && sgx_tex_word32(format);
}

/* A single-level power-of-two 2D depth texture at least 32 x 16: twiddled
 * F32 (a word chain of one level), which is the order of its ZLS buffer's
 * depth, 16 x 16 Morton tiles row-major over the width (sgx_resource.c
 * zls_index), so a draw can sample what a render stored there in place
 * (sgx_resource_zls_direct).  Only where the ZLS buffer is in that order
 * (zls_morton); otherwise it keeps 32 x 32 blocks of rows.  Such a texture
 * starts as strided rows and takes this layout when a framebuffer first
 * attaches it (zls_layout). */
bool
sgx_tex_zls_fits(const struct pipe_resource *prsc)
{
   return sgx_tex_depth(prsc->format) && prsc->target == PIPE_TEXTURE_2D &&
          !prsc->last_level && prsc->array_size <= 1 &&
          prsc->nr_samples <= 1 && prsc->width0 >= 32 &&
          prsc->height0 >= 16 &&
          util_is_power_of_two_nonzero(prsc->width0) &&
          util_is_power_of_two_nonzero(prsc->height0) &&
          !(sgx_drv_debug & SGX_DEBUG_NO_ZLS_SAMPLE) &&
          sgx_screen(prsc->screen)->core->zls_morton &&
          sgx_screen(prsc->screen)->core->usse != SGX_USSE2;
}

bool
sgx_tex_zls_shape(const struct pipe_resource *prsc)
{
   return sgx_tex_zls_fits(prsc) &&
          ((const struct sgx_resource *)prsc)->zls_layout;
}

static unsigned
depth_pitch(unsigned w)
{
   return align(w, 32);
}

/* Bytes per texel on the device.  R8 and RG8 (and their integer twins) are
 * stored as RGBA8: R, G (or 0), 0, 255 (1 for an integer format), which
 * the PBE can render into (it writes no 8- or 16-bit format) and the TPU
 * samples as GL's (r, g, 0, 1); the CPU copy keeps their own format, and
 * encode_box/decode_box convert. */
unsigned
sgx_tex_bpp(enum pipe_format format)
{
   if ((sgx_tex_format(format) == 0x0d &&
        util_format_get_blocksize(format) < 4) ||
       sgx_tex_word32(format))
      return 4;
   return util_format_get_blocksize(format);
}

/* An NPOT cube map: each level is an atlas, its six faces one under the
 * other, a w x 6h 2D texture the program reads (sgx_program.c
 * sgx_lower_npot_cube).  Layout 2 has no NPOT form we know of, and sampling one
 * locks the 3D (TEX.md section 8), so every format takes this path, including
 * the 32-bit words and depth: word planes and depth
 * are stored as F32 rows, linear at the 8-texel pitch for the word-chain
 * formats or strided at depth_pitch for depth (docs/TEX.md).  The atlas fits
 * T1's height up to faces of 341 texels.  Only where the program can read it:
 * the native integers (its state in temporaries), or a core on the old
 * layouts (tex_old_layouts), whose program reads level 0's atlas as a 2D
 * texture without them (lower_npot_cube_ht) */
bool
sgx_tex_npot_cube(const struct pipe_resource *prsc)
{
   return prsc->target == PIPE_TEXTURE_CUBE &&
          /* the SGX530 has no native integers and its level-0 path
           * (lower_npot_cube_ht) has no plane offset: keep the word formats
           * on its old stopgap (tex_old_layouts).  On the SGX545 they take the
           * atlas. */
          sgx_screen(prsc->screen)->core->usse != SGX_USSE2 &&
          (sgx_screen(prsc->screen)->core->tex_old_layouts
              ? !sgx_tex_word32(prsc->format)
              : prsc->screen->shader_caps[MESA_SHADER_FRAGMENT].integers) &&
          !util_is_power_of_two_nonzero(prsc->width0) &&
          prsc->height0 * 6 <= 2048;
}

/* a texture the SGX544 may render into */
static bool
rows544(const struct pipe_resource *prsc)
{
   return (prsc->bind & PIPE_BIND_RENDER_TARGET) &&
          sgx_screen(prsc->screen)->core->usse == SGX_USSE2;
}

/* Power-of-two levels are twiddled, except in a texture something may render
 * into whose level 0 is under a 16x16 tile on a side and more than a row: the
 * sampler's tiles are min(w, h) square, but the PBE twiddles a destination in
 * tiles 16 high (TEX.md sections 1 and 10), so a render into a 16x2 or 8x8
 * twiddled texture lands scrambled (X's glamor draws 16x2 window-border pieces
 * into pixmaps, issue #13).  Those are linear, as an NPOT texture is.  (A row,
 * one texel high, is the same bytes either way.) */
bool
sgx_tex_twiddled(const struct pipe_resource *prsc, unsigned w, unsigned h)
{
   /* (a volume's slice is converted as a linear one, then scattered into
    * the volume's order: encode_volume_slice) */
   if (!util_is_power_of_two_nonzero(w) || !util_is_power_of_two_nonzero(h) ||
       sgx_tex_volume(prsc) || (prsc->flags & SGX_RESOURCE_LINEAR))
      return false;
   /* an NPOT texture's levels are linear all the way down, a 2x2 one too:
    * each is sampled alone, its T1 made from its size (npot_levels) */
   if ((prsc->target != PIPE_TEXTURE_CUBE || sgx_tex_npot_cube(prsc)) &&
       (!util_is_power_of_two_nonzero(prsc->width0) ||
        !util_is_power_of_two_nonzero(prsc->height0)))
      return false;
   /* the SGX544's end-of-tile task writes rows only (sgx_frame544.c): every level of every face of
    * what it may render into is rows. The sampler reads the twiddled copy (sgx_tex544_shadow) */
   if (rows544(prsc))
      return false;
   /* a PBE that writes rows only (pbe_rows_only); a cube map
    * has no linear form, so it stays twiddled and isn't rendered to, and so
    * does a mipmapped 2D texture, whose chain the sampler reads twiddled */
   if ((prsc->bind & PIPE_BIND_RENDER_TARGET) && prsc->target != PIPE_TEXTURE_CUBE &&
       sgx_screen(prsc->screen)->core->pbe_rows_only)
      return prsc->target == PIPE_TEXTURE_2D && prsc->last_level;
   /* (a 2D array's layers are rendered into as 2D textures) */
   return !((prsc->target == PIPE_TEXTURE_2D ||
             prsc->target == PIPE_TEXTURE_2D_ARRAY) &&
            (prsc->bind & PIPE_BIND_RENDER_TARGET) && prsc->height0 > 1 &&
            MIN2(prsc->width0, prsc->height0) < TILE);
}

#define twiddled(w, h) sgx_tex_twiddled(prsc, w, h)

/* A 1D texture or array of 32-bit words: laid out as the 2D texture or
 * array a texel high it is sampled as (lower_1d), the TPU's chain with it,
 * so a level past the base reads its own texels.  As strided rows it had
 * no chain (texelFetch read the base level at every LOD), and a planar 1D
 * array had no layer stack. */
static bool
word_1d(const struct pipe_resource *prsc)
{
   return (prsc->target == PIPE_TEXTURE_1D ||
           prsc->target == PIPE_TEXTURE_1D_ARRAY) &&
          sgx_tex_planes(prsc) &&
          !sgx_screen(prsc->screen)->core->tex_old_layouts;
}

/* A 3D texture one slice deep: not a volume (sgx_tex_volume), its levels a
 * 2D texture's chain, which the sampler walks as a 2D one's (a flat or word
 * chain); as strided rows a level past the base read the base level */
static bool
flat_3d(const struct pipe_resource *prsc)
{
   return prsc->target == PIPE_TEXTURE_3D && prsc->depth0 == 1 &&
          !sgx_screen(prsc->screen)->core->tex_old_layouts;
}

/* a 2D array, or a word_1d array */
static bool
layer_stack(const struct pipe_resource *prsc)
{
   return prsc->target == PIPE_TEXTURE_2D_ARRAY ||
          (prsc->target == PIPE_TEXTURE_1D_ARRAY && word_1d(prsc));
}

/* An R32, RG32 or RGBA32 2D texture (the 32-bit word formats but depth)
 * whose levels are twiddled, or a cube map of one: each plane is laid out as
 * an RGBA8 texture is (a twiddled chain to 1x1; a cube's six faces, each a
 * chain, linear faces when NPOT), sampled as 0x0c, which returns the word
 * unchanged (docs/GL3.md H2), NEAREST, so the sampler picks the level and
 * the face.  The other word textures are strided rows (sgx_tex_words),
 * which have no chain: a mipmapped one reads its base level at every LOD. */
bool
sgx_tex_word_chain(const struct pipe_resource *prsc)
{
   /* a single level its ZLS buffer's depth can stand in for, in its order */
   if (sgx_tex_zls_shape(prsc))
      return true;
   /* A mipmapped depth 1D or 2D texture or array whose levels reach 1x1,
    * and a POT depth cube of any levels, is a
    * twiddled F32 chain sampled as 0x12 (T1 layout 0, T0's mip bits), so a
    * mip filter reads the level the LOD picks; the strided rows read the
    * base level at every LOD.  A render into it goes to its ZLS buffer and
    * is re-encoded before sampling (sgx_resource_zls_for_sampling).  A short
    * chain keeps the rows, its tail can't be filtered (fill_tail); so does a
    * core on the old layouts (tex_old_layouts), untested there. */
   if (sgx_tex_depth(prsc->format) &&
       sgx_tex_depth_chain(
          prsc->target,
          sgx_tex_depth_full_chain(
             prsc->target, prsc->last_level,
             util_logbase2(MAX2(prsc->width0, prsc->height0))),
          sgx_tex_twiddled(prsc, prsc->width0, prsc->height0),
          sgx_screen(prsc->screen)->core->tex_old_layouts))
      return true;
   /* a 2D array's layers each such a chain, at the layer stride */
   return sgx_tex_planes(prsc) &&
          (((prsc->target == PIPE_TEXTURE_2D ||
             prsc->target == PIPE_TEXTURE_2D_ARRAY || word_1d(prsc) ||
             flat_3d(prsc)) &&
            (sgx_tex_twiddled(prsc, prsc->width0, prsc->height0) ||
             sgx_tex_flat_chain(prsc))) ||
           prsc->target == PIPE_TEXTURE_CUBE);
}

/*
 * A mipmapped linear 2D texture of 32-bit texels (NPOT, or small and
 * rendered into: sgx_tex_twiddled) as the sampler mipmaps one: a volume
 * (T1 layout 1) one slice deep, whose levels are plain rows of their width
 * and height each rounded up to even when both are over 1, one level
 * straight after the other (TEX.md section 1, "NPOT mipmaps": hwt_npot2d,
 * every level of 12 sizes, wrap, LINEAR and the mip filter).  A linear
 * (layout 3) chain locks the 3D instead.  Measured with RGBA8888 texels;
 * 8- and 16-bit ones pick their level in the program (npot_levels).
 */
bool
sgx_tex_flat_chain(const struct pipe_resource *prsc)
{
   /* (a 2D array of word texels: each layer one; other arrays' levels are
    * the program's, sgx_tex_level_select) */
   return (prsc->target == PIPE_TEXTURE_2D ||
           (prsc->target == PIPE_TEXTURE_2D_ARRAY &&
            sgx_tex_planes(prsc)) ||
           word_1d(prsc) || flat_3d(prsc)) &&
          prsc->last_level > 0 &&
          sgx_tex_bpp(prsc->format) == 4 &&
          !util_format_is_depth_or_stencil(prsc->format) &&
          !sgx_tex_twiddled(prsc, prsc->width0, prsc->height0) &&
          sgx_screen(prsc->screen)->core->npot_mip_hangs;
}

static unsigned
flat_even(unsigned n, unsigned other)
{
   return n > 1 && other > 1 ? align(n, 2) : n;
}

/* the step a linear level's rows are rounded up to, in texels: the core's
 * (linear_row_align), else 8 (TEX.md section 1) */
unsigned
sgx_tex_row_align(const struct pipe_screen *pscreen)
{
   const unsigned a = sgx_screen((struct pipe_screen *)pscreen)->core->linear_row_align;

   return a ? a : 8;
}

/* a linear level's row pitch in texels: a flat chain's (sgx_tex_flat_chain),
 * otherwise the width on the core's step (sgx_tex_row_align) */
unsigned
sgx_tex_row_pitch(const struct pipe_resource *prsc, unsigned w, unsigned h)
{
   return sgx_tex_flat_chain(prsc) ? flat_even(w, h)
                                   : align(w, sgx_tex_row_align(prsc->screen));
}

/* the row pitch, in texels, a level's rows are rendered at: F32 words' on 32 (word_index) */
unsigned
sgx_tex_target_pitch(const struct pipe_resource *prsc, unsigned w, unsigned h)
{
   return sgx_tex_word32(prsc->format) && !sgx_tex_word_chain(prsc) ? depth_pitch(w)
                                                                    : sgx_tex_row_pitch(prsc, w, h);
}

/* a linear level's rows on the device */
static unsigned
row_count(const struct pipe_resource *prsc, unsigned w, unsigned h)
{
   return sgx_tex_flat_chain(prsc) ? flat_even(h, w) : h;
}

/* tile (tx, ty)'s place among a twiddled w x h level's tiles of 2^n texels
 * square: row by row; with twiddle_square_morton (the SGX530) the tiles of
 * each min(w, h) square in Morton order (y in bit 0), the squares row by
 * row, so the square is one Morton order (a 64x64 cube's faces, 2026-12-07) */
static size_t
tile_at(const struct pipe_resource *prsc, unsigned w, unsigned h, unsigned n,
        unsigned tx, unsigned ty)
{
   if (!sgx_screen(prsc->screen)->core->twiddle_square_morton)
      return (size_t)ty * (w >> n) + tx;

   unsigned q = util_logbase2(MIN2(w, h)) - n, m = 0;

   for (unsigned b = 0; b < q; b++)
      m |= (ty >> b & 1) << (2 * b) | (tx >> b & 1) << (2 * b + 1);
   return (((size_t)(ty >> q) * (w >> n >> q) + (tx >> q)) << 2 * q) + m;
}

/* texel (x, y)'s index in a twiddled w x h level: tiles of min(w, h, 16)
 * square, Morton order inside (y in bit 0), the tiles in tile_at's order */
static size_t
twiddle_index(const struct pipe_resource *prsc, unsigned w, unsigned h,
              unsigned x, unsigned y)
{
   unsigned n = MIN3(util_logbase2(w), util_logbase2(h), util_logbase2(TILE));
   unsigned t = 1u << n, m = 0;

   for (unsigned b = 0; b < n; b++)
      m |= (y >> b & 1) << (2 * b) | (x >> b & 1) << (2 * b + 1);
   return tile_at(prsc, w, h, n, x >> n, y >> n) * t * t + m;
}

/* the word of texel (x, y) of a w x h level in a plane of a word format */
static size_t
word_index(const struct pipe_resource *prsc, unsigned w, unsigned h, unsigned x,
           unsigned y)
{
   if (sgx_tex_word_chain(prsc))
      return twiddled(w, h) ? twiddle_index(prsc, w, h, x, y)
                            : (size_t)y * sgx_tex_row_pitch(prsc, w, h) + x;
   return (size_t)y * depth_pitch(dev_width(prsc->format, w)) + x;
}

static size_t
level_bytes(const struct pipe_resource *prsc, unsigned w, unsigned h,
            unsigned bpp)
{
   if (twiddled(w, h))
      return (size_t)w * h * bpp;
   return (size_t)sgx_tex_row_pitch(prsc, w, h) * row_count(prsc, w, h) * bpp;
}

/* An NPOT texture's levels, which the sampler never walks as a chain: each
 * is sampled alone (npot_levels), and starts on 64 bytes */
#define LEVEL_ALIGN 64
/* where the levels and the faces of a texture the SGX544 may render into start: every render on the
 * tablet stored to a whole page. A finer grid may do; none has been tried */
#define ROWS544_ALIGN 4096

static bool
npot_base(const struct pipe_resource *prsc)
{
   return prsc->target != PIPE_TEXTURE_CUBE &&
          (!util_is_power_of_two_nonzero(prsc->width0) ||
           !util_is_power_of_two_nonzero(prsc->height0));
}

/* a level within its mip chain */
static size_t
chain_offset(const struct pipe_resource *prsc, unsigned level)
{
   unsigned bpp = sgx_tex_bpp(prsc->format);
   bool word32 = sgx_tex_word32(prsc->format);
   bool apart = npot_base(prsc) && !sgx_tex_flat_chain(prsc);
   size_t off = 0;

   for (unsigned l = 0; l < level; l++) {
      unsigned w = u_minify(prsc->width0, l), h = u_minify(prsc->height0, l);

      off += word32 && !sgx_tex_word_chain(prsc)
                ? (size_t)depth_pitch(dev_width(prsc->format, w)) * h * 4
                : level_bytes(prsc, w, h, bpp);
      if (rows544(prsc))
         off = align64(off, ROWS544_ALIGN);
      else if (apart)
         off = align64(off, LEVEL_ALIGN);
   }
   return off;
}

/* Cube faces follow one another, each a complete chain of the levels the
 * sampler sees: a small chain packed face after face, a large one on 0x800
 * bytes whatever the format (docs/TEX.md: L8 16/32/64 0x800/0x800/0x1800 a
 * face, LA88 and RGBA4444 0x800/0x1000/0x3000, RGBA8888
 * 0x800/0x1800/0x5800; the DDK's grid, not what the sampler packs); level 0
 * alone on a tile's bytes (RGBA8888 16x16: 0x400; the other formats
 * unmeasured, [G]) */
static size_t
face_stride_levels(const struct pipe_resource *prsc, unsigned levels)
{
   size_t chain = chain_offset(prsc, levels);
   size_t st;

   /* A cube's face is packed on its chain when the chain fits in 0x200
    * bytes: the sampler puts face f at f * align(chain, 4), the level
    * offsets inside the face the chain's own (measured on a 16x16 L8 cube
    * with five levels, chain 0x155: every face and level reads its own
    * texels at a 0x158 face stride, the level 0..4 bytes at 0, 0x100, 0x140,
    * 0x150 and 0x154; 0x155 moves face f by 3 * f and levels 2..4 of the
    * later faces read the next face's level 0.  An 8x8 L8 cube with four
    * levels, chain 0x55, wants 0x58 the same way, an 8x8 RGBA8 one, 0x154,
    * and an 8x8 LA88 one, 0xac.)  Over it the sampler keeps the 0x800 grid,
    * in every format: a 16x16 LA88 cube with five levels, chain 0x2aa,
    * reads its faces from 0x800 apart (0x2aa, 0x2ac, 0x2b0, 0x300 and 0x400
    * all slide the later faces, 0x2ac by two bytes a face and the rest
    * further), and so do a 16x16 RGBA8 cube (chain 0x554) and a 32x32 L8 one
    * (0x555).  dEQP-GLES2 texture.size.cube.16x16_l8_mipmap read five of its
    * six faces black on the 0x800 grid and read the wrong texels at level 1
    * on the chain. */
   if (rows544(prsc))
      return align64(chain, ROWS544_ALIGN);
   if (prsc->target == PIPE_TEXTURE_CUBE && levels > 1 && chain < 0x200)
      return align64(chain, 4);
   if (prsc->width0 < TILE)
      st = chain;
   else
      st = align64(chain,
                   levels > 1 ? 0x800 : TILE * TILE * sgx_tex_bpp(prsc->format));
   /* A planar (32-bit word) 2D array's layers carry a plane stack each
    * (sgx_tex_plane_stride): a layer 4 KiB-aligned keeps plane c of layer l
    * at (c * layers + l) * face_stride, the offset the shader builds from
    * the layer stride and the layer count it has (sgx_program.c
    * lower_tex_array), so the planes need no constant of their own. */
   if (layer_stack(prsc) && sgx_tex_planes(prsc) > 1)
      st = align64(st, 4096);
   return st;
}

static size_t
face_stride(const struct pipe_resource *prsc)
{
   /* (an array's layers carry the levels the sampler reads, the tail
    * sgx_tex_dev_last fills included: no layer reads into the next) */
   return face_stride_levels(prsc, sgx_tex_dev_last(prsc) + 1);
}

/* (a planar cube's level-0 copy has its planes sgx_tex_plane_stride apart,
 * as the cube's: a plane read adds the same offset to either) */
size_t
sgx_tex_cube0_size(const struct pipe_resource *prsc)
{
   if (sgx_tex_planes(prsc) > 1)
      return sgx_tex_planes(prsc) * sgx_tex_plane_stride(prsc);
   return prsc->array_size * face_stride_levels(prsc, 1);
}

/*
 * A volume: a 3D texture of more than one slice (with SGX_DEBUG=notex3d
 * a 3D texture is one texel, laid out as a 2D one).  T1 layout 1, T3's low
 * bits the depth - 1, T0 b0-2 wrap R (TEX.md section 14, hwt_vol4/5).  A
 * level is cubes of side t = min(w, h, d, 16), each side rounded up to a
 * power of two, in Morton order with y first (index bits y0 x0 z0 y1 x1 z1
 * ...); the cubes follow one another x first, then y, then z.  A
 * power-of-two level is w * h * d texels and the next level follows it,
 * which is the chain the sampler mipmaps through.  The sampler puts an NPOT
 * level's successor w * h * d texels on too, inside its rounded-up cubes:
 * NPOT levels are stored apart instead, each sampled alone.
 */
bool
sgx_tex_volume(const struct pipe_resource *prsc)
{
   return prsc->target == PIPE_TEXTURE_3D && prsc->depth0 > 1;
}

bool
sgx_tex_layer_rt(const struct pipe_resource *prsc)
{
   return sgx_tex_volume(prsc) ||
          (sgx_screen(prsc->screen)->core->usse == SGX_USSE2 &&
           (prsc->target == PIPE_TEXTURE_3D || sgx544_tex_is_array(prsc->target) ||
            (prsc->target == PIPE_TEXTURE_CUBE &&
             (prsc->format == PIPE_FORMAT_R8_UNORM || prsc->format == PIPE_FORMAT_R8G8_UNORM))));
}

static bool
vol_pot(const struct pipe_resource *prsc)
{
   return util_is_power_of_two_nonzero(prsc->width0) &&
          util_is_power_of_two_nonzero(prsc->height0) &&
          util_is_power_of_two_nonzero(prsc->depth0);
}

static unsigned
vol_side(unsigned w, unsigned h, unsigned d)
{
   return MIN2(util_next_power_of_two(MIN3(w, h, d)), 16);
}

/* A side of 1 (t is 1): rows, a side over 1 even when another is over 1;
 * one slice deep, the 2D rule (TEX.md section 1, "NPOT mipmaps", and
 * section 14) */
static unsigned
vol_even(unsigned n, unsigned a, unsigned b)
{
   return n > 1 && (a > 1 || b > 1) ? align(n, 2) : n;
}

/* a w x h x d level's texels, its cubes whole */
static size_t
vol_span(unsigned w, unsigned h, unsigned d)
{
   unsigned t = vol_side(w, h, d);

   if (t == 1)
      return (size_t)vol_even(w, h, d) * vol_even(h, w, d) * d;
   return (size_t)DIV_ROUND_UP(w, t) * DIV_ROUND_UP(h, t) *
          DIV_ROUND_UP(d, t) * t * t * t;
}

/* each x, y and z's part of a texel's index in a w x h x d level */
static void
vol_tables(unsigned w, unsigned h, unsigned d, uint32_t *tx, uint32_t *ty,
           uint32_t *tz)
{
   unsigned t = vol_side(w, h, d), n = util_logbase2(t);
   uint32_t cube = t * t * t;
   /* (t 1: rows and slices of the even sides, vol_span) */
   const uint32_t step[3] = {
      cube, t == 1 ? vol_even(w, h, d) : DIV_ROUND_UP(w, t) * cube,
      t == 1 ? vol_even(w, h, d) * vol_even(h, w, d)
             : DIV_ROUND_UP(w, t) * DIV_ROUND_UP(h, t) * cube};
   const unsigned size[3] = {w, h, d};
   const unsigned slot[3] = {1, 0, 2}; /* x, y, z: Morton bit 3b + slot */
   uint32_t *tab[3] = {tx, ty, tz};

   for (unsigned a = 0; a < 3; a++)
      for (unsigned v = 0; v < size[a]; v++) {
         uint32_t m = 0;

         for (unsigned b = 0; b < n; b++)
            m |= (v >> b & 1) << (3 * b + slot[a]);
         tab[a][v] = m + (v >> n) * step[a];
      }
}

static size_t
vol_offset(const struct pipe_resource *prsc, unsigned level)
{
   unsigned bpp = sgx_tex_bpp(prsc->format);
   size_t off = 0;

   for (unsigned l = 0; l < level; l++) {
      off += vol_span(u_minify(prsc->width0, l), u_minify(prsc->height0, l),
                      u_minify(prsc->depth0, l)) *
             bpp;
      /* (an NPOT volume's levels are apart: each sampled alone) */
      if (!vol_pot(prsc))
         off = align64(off, LEVEL_ALIGN);
   }
   return off;
}

/* The levels on the device: a power-of-two volume's whole chain, as the
 * TPU takes the level count from the size (a mipmapped one with fewer
 * levels reads past them, as fill_tail's 2D case, into zeroes here) */
static unsigned
vol_levels(const struct pipe_resource *prsc)
{
   return vol_pot(prsc) ? util_logbase2(MAX3(prsc->width0, prsc->height0,
                                             prsc->depth0)) +
                             1
                        : prsc->last_level + 1;
}

/* an NPOT cube's level: the atlas of its faces (sgx_tex_npot_cube), the
 * levels on 64 bytes, as an NPOT texture's (LEVEL_ALIGN).  A depth cube's
 * face is strided rows of depth_pitch words (word_index, tex_words), so its
 * atlas is a strided w x 6h surface; a word-chain cube's faces are linear
 * rows at the 8-texel pitch. */
static size_t
atlas_bytes(const struct pipe_resource *prsc, unsigned level)
{
   unsigned w = u_minify(prsc->width0, level),
            h = u_minify(prsc->height0, level);
   unsigned bpp = sgx_tex_bpp(prsc->format);

   if (sgx_tex_word32(prsc->format) && !sgx_tex_word_chain(prsc))
      return (size_t)depth_pitch(dev_width(prsc->format, w)) * h * 4;
   return level_bytes(prsc, w, h, bpp);
}

static size_t
atlas_offset(const struct pipe_resource *prsc, unsigned level)
{
   size_t off = 0;

   for (unsigned l = 0; l < level; l++)
      off = align64(off + 6 * atlas_bytes(prsc, l), LEVEL_ALIGN);
   return off;
}

/* A 2D texture or a cube map the SGX544 samples (sgx_tex544.h): a USSE2 core, a format
 * with a texture word there, not a render target (those are rows, sgx_frame544.c).
 * Its device layout is the padded twiddle, not the code below's; a cube's six faces
 * each follow it (sgx544_tex_face_stride), and a 2D array's layers (sgx544_tex_layer_stride). */
bool
sgx_tex544_layout(const struct pipe_resource *prsc)
{
   /* (st binds a BGRA8 array as a target though sgx_is_format_supported refuses one: no layer is
    * drawn into, so its layout is the sampler's all the same) */
   const unsigned target = sgx544_tex_is_array(prsc->target) ? 0 : PIPE_BIND_RENDER_TARGET;

   return sgx_screen(prsc->screen)->core->usse == SGX_USSE2 &&
          ((sgx544_tex_is_2d(prsc->target) && prsc->array_size == 1) ||
           (prsc->target == PIPE_TEXTURE_CUBE && prsc->array_size == SGX544_CUBE_FACES) ||
           sgx544_tex_is_array(prsc->target)) &&
          !(prsc->bind & (target | PIPE_BIND_DISPLAY_TARGET | PIPE_BIND_SCANOUT | PIPE_BIND_SHARED)) &&
          sgx544_tex_res_format(prsc, NULL);
}

size_t
sgx_tex544_layer_stride(const struct pipe_resource *prsc)
{
   struct sgx544_tex_fmt f;

   if (!sgx544_tex_res_format(prsc, &f))
      return 0;
   return sgx544_tex_is_array(prsc->target)
             ? sgx544_tex_layer_stride(&f, prsc->width0, prsc->height0, prsc->last_level)
             : sgx544_tex_face_stride(&f, prsc->width0, prsc->height0, prsc->last_level);
}

/* A texture whose texel is stored as planes (sgx544_tex_fmt.halves: RGBA32F as two RG32F): plane h
 * of layer l (or face) at h * this + l * the layer stride, every layer of plane 0 first; a 3D
 * texture's slices (sgx_tex544_slices) a whole tile image a plane; 0 for a texture of one plane */
size_t
sgx_tex544_plane_stride(const struct pipe_resource *prsc)
{
   struct sgx544_tex_fmt f;
   struct sgx_slices s;

   if (!sgx544_tex_res_format(prsc, &f) || f.halves < 2)
      return 0;
   if (sgx_tex544_slices(prsc, &s))
      return ALIGN_POT(sgx544_tex_slices_bytes(&f, &s), (size_t)SGX544_ARRAY_LAYER_ALIGN);
   return (size_t)MAX2(prsc->array_size, 1) * sgx_tex544_layer_stride(prsc);
}

bool
sgx_tex544_slices(const struct pipe_resource *prsc, struct sgx_slices *s)
{
   return sgx_screen(prsc->screen)->core->usse == SGX_USSE2 && prsc->target == PIPE_TEXTURE_3D &&
          sgx544_tex_res_format(prsc, NULL) &&
          sgx544_tex_slice_grid(prsc->width0, prsc->height0, prsc->depth0, prsc->last_level + 1, s);
}


bool
sgx_tex544_shadowed(const struct pipe_resource *prsc)
{
   return sgx_screen(prsc->screen)->core->usse == SGX_USSE2 &&
          ((sgx544_tex_is_2d(prsc->target) && prsc->array_size == 1) ||
           (prsc->target == PIPE_TEXTURE_CUBE && prsc->array_size == SGX544_CUBE_FACES)) &&
          prsc->nr_samples <= 1 &&
          (prsc->bind & PIPE_BIND_RENDER_TARGET) &&
          !(prsc->bind & (PIPE_BIND_DISPLAY_TARGET | PIPE_BIND_SCANOUT | PIPE_BIND_SHARED)) &&
          sgx544_tex_res_format(prsc, NULL);
}

/* the hash of a device copy's bytes, for SGX_DEBUG=fprint and nosubmit, which alone read it: it is
 * a multiplication a byte, from a write-combined mapping, at every write to the texture */
static uint64_t
tex_fprint_bytes(const struct sgxws_bo *bo, size_t bytes)
{
   if (!bo->map || !(sgx_drv_debug2 & (SGX_DEBUG2_FPRINT | SGX_DEBUG2_NOSUBMIT)))
      return 0;
   return sgx_fprint_bytes(sgx_fprint_init(), bo->map, bytes);
}

/* SGX_DEBUG=fprint: a texture the GPU or another device writes gets a marker
 * in the draw hash, not a hash of its bytes */
static bool
tex_fprint_is_gpu(const struct sgx_resource *res)
{
   return res->shared || res->wrapped || res->targeted ||
          (res->base.bind & PIPE_BIND_RENDER_TARGET) ||
          /* (its slices are written one by one: the whole is not hashed for each) */
          res->base.target == PIPE_TEXTURE_3D;
}

void
sgx_tex_update_fprint(struct sgx_resource *res)
{
   if (!res->texture)
      return;
   if (res->shared || res->wrapped || res->content_fprint == SGX_FPRINT_TEX_IMPORTED)
      res->content_fprint = SGX_FPRINT_TEX_IMPORTED;
   else if (tex_fprint_is_gpu(res) || res->content_fprint == SGX_FPRINT_TEX_GPU_WRITTEN)
      res->content_fprint = SGX_FPRINT_TEX_GPU_WRITTEN;
   else
      res->content_fprint = tex_fprint_bytes(&res->bo, sgx_tex_size(&res->base));
}

void
sgx_tex_update_cube0_fprint(struct sgx_resource *res, size_t bytes)
{
   if (res->shared || res->wrapped || res->cube0_fprint == SGX_FPRINT_TEX_IMPORTED)
      res->cube0_fprint = SGX_FPRINT_TEX_IMPORTED;
   else if (tex_fprint_is_gpu(res) || res->cube0_fprint == SGX_FPRINT_TEX_GPU_WRITTEN)
      res->cube0_fprint = SGX_FPRINT_TEX_GPU_WRITTEN;
   else
      res->cube0_fprint = tex_fprint_bytes(&res->cube0, bytes);
}

void
sgx_tex_fprint_inherit(struct sgx_resource *dst, const struct sgx_resource *src)
{
   if (src->content_fprint != SGX_FPRINT_TEX_GPU_WRITTEN &&
       src->content_fprint != SGX_FPRINT_TEX_IMPORTED)
      return;
   dst->content_fprint = src->content_fprint;
   dst->cube0_fprint = src->content_fprint;
}

void
sgx_tex544_rows_used(struct sgx_resource *res)
{
   if (res->rows544_used || !res->texture || !sgx_tex544_shadowed(&res->base))
      return;
   res->rows544_used = true;
   p_atomic_add(&sgx_screen(res->base.screen)->rows544_used_bytes,
                (int64_t)align(MAX2(sgx_tex_size(&res->base), 1), 4096));
}

static void
retired_drop(struct sgx_screen *screen, unsigned i)
{
   screen->tex544_retired_bytes -= screen->tex544_retired[i].bytes;
   screen->tex544_retired[i] = screen->tex544_retired[--screen->n_tex544_retired];
}

void
sgx_tex544_retired_reap(struct sgx_screen *screen, bool all)
{
   if (!screen->n_tex544_retired)
      return;
   const uint32_t next = screen->hw ? sgxws_next_seq(screen->hw) : 0;

   for (unsigned i = 0; i < screen->n_tex544_retired;) {
      struct sgx_tex544_retired *r = &screen->tex544_retired[i];

      if (all || !screen->hw ||
          (next - r->retired_seq > SGX_TEX544_RETIRED_KEEP_KICKS &&
           sgxws_seq_done(screen->hw, r->seq))) {
         sgxws_bo_free(screen->dev, &r->bo);
         retired_drop(screen, i);
      } else {
         i++;
      }
   }
   if (all) {
      free(screen->tex544_retired);
      screen->tex544_retired = NULL;
      screen->max_tex544_retired = 0;
   }
}

/* room in the list for a copy of bytes: idle ones go first when the limit is in the way */
static bool
retired_room(struct sgx_screen *screen, uint32_t bytes)
{
   for (unsigned i = 0; i < screen->n_tex544_retired &&
                        screen->tex544_retired_bytes + bytes > SGX_TEX544_RETIRED_MAX_BYTES;) {
      struct sgx_tex544_retired *r = &screen->tex544_retired[i];

      if (sgxws_seq_done(screen->hw, r->seq)) {
         sgxws_bo_free(screen->dev, &r->bo);
         retired_drop(screen, i);
      } else {
         i++;
      }
   }
   if (screen->tex544_retired_bytes + bytes > SGX_TEX544_RETIRED_MAX_BYTES)
      return false;
   if (screen->n_tex544_retired == screen->max_tex544_retired) {
      unsigned max = MAX2(2 * screen->max_tex544_retired, SGX_TEX544_RETIRED_FIRST);
      struct sgx_tex544_retired *list = realloc(screen->tex544_retired, max * sizeof(*list));

      if (!list)
         return false;
      screen->tex544_retired = list;
      screen->max_tex544_retired = max;
   }
   return true;
}

/* A sampled copy (bo, bytes of it, last read by kick *seq) is about to be written again from
 * the texture's new contents. Renders queued, or the one being recorded, that read the old ones
 * keep them: the copy goes to the screen's list, and an idle one from there or new memory takes
 * its place, so that nothing waits. Only past SGX_TEX544_RETIRED_MAX_BYTES (or without memory)
 * are the renders waited for, and the copy written in place. */
static void
copy_writable(struct sgx_context *ctx, struct sgxws_bo *bo, uint32_t bytes, uint32_t *seq)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   struct sgxws_bo fresh = {0};
   bool idle;

   if (!ctx->hw || !*seq || (sgx_drv_debug2 & SGX_DEBUG2_TEX_COPY_INPLACE))
      return;
   simple_mtx_lock(&screen->lock);
   /* (seq is in the frame being recorded until that has been submitted) */
   idle = *seq != sgxws_next_seq(ctx->hw) && sgxws_seq_done(ctx->hw, *seq);
   if (!idle) {
      for (unsigned i = 0; i < screen->n_tex544_retired; i++) {
         struct sgx_tex544_retired *r = &screen->tex544_retired[i];

         if (r->bytes == bytes && r->seq != sgxws_next_seq(ctx->hw) &&
             sgxws_seq_done(ctx->hw, r->seq)) {
            fresh = r->bo;
            retired_drop(screen, i);
            ctx->stats.tex_copy_reused++;
            break;
         }
      }
      if (!retired_room(screen, bytes)) {
         if (sgxws_bo_valid(&fresh))
            sgxws_bo_free(screen->dev, &fresh);
         memset(&fresh, 0, sizeof(fresh));
      } else if (!sgxws_bo_valid(&fresh)) {
         if (sgxws_bo_alloc(screen->dev, &fresh, SGXWS_MEM_TEXTURE, bytes, SGX_TEX544_COPY_ALIGN))
            memset(&fresh, 0, sizeof(fresh));
         else
            ctx->stats.tex_copy_fresh++;
      }
      if (sgxws_bo_valid(&fresh)) {
         screen->tex544_retired[screen->n_tex544_retired++] = (struct sgx_tex544_retired){
            .bo = *bo, .bytes = bytes, .seq = *seq, .retired_seq = sgxws_next_seq(ctx->hw)};
         screen->tex544_retired_bytes += bytes;
         screen->tex544_retired_peak =
            MAX2(screen->tex544_retired_peak, screen->tex544_retired_bytes);
         *bo = fresh;
         idle = true;
      }
   }
   simple_mtx_unlock(&screen->lock);
   if (!idle) {
      ctx->stats.tex_copy_waits++;
      /* (a frame another context recorded goes too: sgxws_flush is the process's) */
      sgx_flush_frame(ctx);
      simple_mtx_lock(&screen->lock);
      if (*seq == sgxws_next_seq(ctx->hw))
         sgxws_flush(ctx->hw, 0);
      if (sgxws_wait_seq(ctx->hw, *seq, SGX_TEX544_COPY_WAIT_MS))
         fprintf(stderr, "sgx: a render sampling a texture's copy did not finish\n");
      simple_mtx_unlock(&screen->lock);
   }
   *seq = 0;
}

bool
sgx_tex544_bo_writable(struct sgx_context *ctx, struct sgx_resource *res)
{
   const uint32_t va = res->bo.va;

   copy_writable(ctx, &res->bo, align(MAX2(sgx_tex_size(&res->base), 1), SGX_TEX544_COPY_ALIGN),
                 &res->use_seq);
   return res->bo.va != va;
}

/* A copy of an sRGB texture has room for either form (sgx544_tex_copy_half), so the other one is
 * written over it: what a copy of this form's bytes is multiplied by */
#define COPY_HALF_PER_BYTES 2u /* the decoded form's four half floats to the four bytes */

static unsigned
copy_forms_scale(const struct sgx_resource *res, bool half)
{
   return !half && sgx544_tex_copy_half(&res->base, res->base.format) ? COPY_HALF_PER_BYTES : 1u;
}

uint32_t
sgx_tex544_shadow(struct sgx_context *ctx, struct sgx_resource *res, bool half, const char **why)
{
   struct sgx_screen *screen = sgx_screen(res->base.screen);
   struct sgx544_tex_fmt f;
   size_t bytes;

   /* (made by the GPU from the rows as they are: sgx_state.c sgx_tex544_gpu_shadow) */
   if (sgx_tex544_gpu_shadow_current(res, half))
      return res->shadow544.va;
   if (!sgx544_tex_copy_format(&res->base, half, &f) || !res->data || !res->texture) {
      *why = "it has no CPU copy to make the sampled layout from";
      return 0;
   }
   if (res->rendered) {
      *why = "it was rendered into, and is mipmapped or of a format whose rows are not sampled where they lie (only a plain level 0 of a color format is)";
      return 0;
   }
   unsigned faces = res->base.target == PIPE_TEXTURE_CUBE ? SGX544_CUBE_FACES : 1;
   size_t face_stride = sgx544_tex_face_stride(&f, res->base.width0, res->base.height0,
                                               res->base.last_level);

   const unsigned halves = MAX2(f.halves, 1);

   /* (a planar texel's planes, each after the last face: sgx_tex544_plane_stride) */
   bytes = faces * face_stride * halves * copy_forms_scale(res, half);
   if (!res->shadow544.va) {
      int e;

      simple_mtx_lock(&screen->lock);
      e = sgxws_bo_alloc(screen->dev, &res->shadow544, SGXWS_MEM_TEXTURE,
                         align(MAX2(bytes, 1), 4096), 0x1000);
      simple_mtx_unlock(&screen->lock);
      if (e) {
         *why = "the sampled copy could not be allocated";
         return 0;
      }
      res->shadow544_gen = res->write_gen544 - 1;
      res->shadow544_bytes = align(MAX2(bytes, 1), 4096);
   }
   if (res->shadow544_gen != res->write_gen544 || res->shadow544_half != half || res->shadow544_gpu) {
      copy_writable(ctx, &res->shadow544, align(MAX2(bytes, 1), SGX_TEX544_COPY_ALIGN),
                    &res->shadow544_seq);
      /* (a fresh one has the copy's size; the old one is at least that) */
      res->shadow544_bytes = MIN2(res->shadow544_bytes, align(MAX2(bytes, 1), SGX_TEX544_COPY_ALIGN));
      res->shadow544_gpu = false;
      for (unsigned p = 0; p < halves * faces; p++) {
         const unsigned face = p % faces;

         f.half = p / faces;
         for (unsigned l = 0; l <= res->base.last_level; l++) {
            unsigned w = u_minify(res->base.width0, l), h = u_minify(res->base.height0, l);
            size_t stride = util_format_get_stride(res->base.format, w);

            sgx544_tex_encode_level(&f, res->base.width0, res->base.height0, l,
                                    (uint8_t *)res->shadow544.map + p * face_stride +
                                       sgx544_tex_level_offset(&f, res->base.width0, res->base.height0, l),
                                    (const uint8_t *)res->data + res->level_offset[l] +
                                       face * stride * util_format_get_nblocksy(res->base.format, h),
                                    stride, 0, 0, ~0u, ~0u);
         }
      }
      res->shadow544_gen = res->write_gen544;
      res->shadow544_half = half;
   }
   if (tex_fprint_is_gpu(res))
      res->content_fprint = SGX_FPRINT_TEX_GPU_WRITTEN;
   return res->shadow544.va;
}

/* A shared/imported linear buffer's twiddled sampled copy (res->shadow544): the linear layout
 * can't serve every sampler (repeat wrap, or a pitch its T0 field can't carry), and the
 * SGX544's PBE writes no twiddled target for a GPU copy.  The rows are copied through the
 * transfer map from the mapped dma-buf, which waits for the renders that wrote it and its
 * dma-buf fences; the copy is made again each time, as another process may write the buffer. */
uint32_t
sgx_tex544_shared_shadow(struct sgx_context *ctx, struct sgx_resource *res, const char **why)
{
   struct sgx_screen *screen = sgx_screen(res->base.screen);
   struct sgx544_tex_fmt f;
   const struct pipe_resource *p = &res->base;
   unsigned w = p->width0, h = p->height0;
   size_t bytes;

   if (!sgx544_tex_res_format(p, &f) || f.etc1 || f.unit_bytes != 4 ||
       !sgx544_tex_is_2d(p->target) || p->array_size != 1 || p->last_level ||
       p->nr_samples > 1 || res->plane_format || !res->bo.map || !res->bo.va ||
       !res->pitch || w > SGX544_T1_SIZE_MAX || h > SGX544_T1_SIZE_MAX) {
      *why = "its format or size has no twiddled sampled copy";
      return 0;
   }
   bytes = sgx544_tex_face_stride(&f, w, h, 0);
   if (!res->shadow544.va) {
      int e;

      simple_mtx_lock(&screen->lock);
      e = sgxws_bo_alloc(screen->dev, &res->shadow544, SGXWS_MEM_TEXTURE,
                         align(MAX2(bytes, 1), 4096), 0x1000);
      simple_mtx_unlock(&screen->lock);
      if (e) {
         memset(&res->shadow544, 0, sizeof(res->shadow544));
         *why = "the sampled copy could not be allocated";
         return 0;
      }
   }
   /* a submitted render may still sample the old copy. One made for the frame being recorded is
    * written again in place: the buffer's contents are the same, unless another device or process
    * writes it meanwhile, and a copy a draw would be many */
   if (ctx->hw && res->shadow544_seq != sgxws_next_seq(ctx->hw))
      copy_writable(ctx, &res->shadow544, align(MAX2(bytes, 1), SGX_TEX544_COPY_ALIGN),
                    &res->shadow544_seq);
   {
      struct pipe_box box = {.width = w, .height = h, .depth = 1};
      struct pipe_transfer *trans = NULL;
      const uint8_t *src =
         ctx->base.texture_map(&ctx->base, &res->base, 0, PIPE_MAP_READ, &box, &trans);

      if (!src) {
         *why = "its dma-buf could not be mapped for a sampled copy";
         return 0;
      }
      sgx544_tex_encode_box(&f, w, h, (uint8_t *)res->shadow544.map, src, trans->stride, 0, 0,
                            ~0u, ~0u);
      ctx->base.texture_unmap(&ctx->base, trans);
   }
   return res->shadow544.va;
}

/* A cube map with mip levels, sampled without mipmapping (SGX544): the sampler then spaces the
 * faces by level 0 alone (docs/TEX.md "Mip levels sampled without mipmapping"), so it samples
 * a copy of the six level-0 faces, back to back, in res->cube0 (the same copy the SGX530's path
 * keeps, there in its own layout). A planar texel's (sgx544_tex_fmt.halves: RGBA32F, RGBA32I and
 * RGBA32UI as two F32F32 planes) has plane h's six faces at h times the cube's own plane stride
 * (sgx_tex544_plane_stride), since the program's second read adds that stride to whichever base
 * it is given (lower_tex_halves); the copy was once plane 0's faces alone, and that read went past
 * its end into an unmapped page (the GPU's page faults in dEQP-GLES3 texture.units).
 * A view from a later BASE_LEVEL is the same: the faces' stride follows from T1's size, so it samples
 * a copy of its levels, first to last, laid out as a cube of level first's size.
 * Made again when one of its levels has been written, or for another view's levels. 0 and a reason if
 * it cannot be made. */
uint32_t
sgx_tex544_cube0(struct sgx_context *ctx, struct sgx_resource *res, unsigned first, unsigned last, bool half,
                 const char **why)
{
   struct sgx_screen *screen = sgx_screen(res->base.screen);
   struct sgx544_tex_fmt f;

   if (!sgx544_tex_copy_format(&res->base, half, &f) || !res->data || !res->texture) {
      *why = "it has no CPU copy to make the level-0 faces from";
      return 0;
   }
   if (res->rendered) {
      *why = "it was rendered into, and a cube map's level 0 is not sampled where it lies";
      return 0;
   }
   const unsigned w0 = u_minify(res->base.width0, first), h0 = u_minify(res->base.height0, first);
   const size_t face_stride = sgx544_tex_face_stride(&f, w0, h0, last - first);
   /* (level0_gen counts cube0_level's writes alone) */
   const uint32_t gen = last > first ? res->write_gen544 : res->level0_gen;
   const unsigned planes = MAX2(f.halves, 1);
   const size_t plane_stride = planes > 1 ? sgx_tex544_plane_stride(&res->base) : 0;
   /* room for the largest copy a view can ask for, so that another view's is written over it: level 0's
    * faces, or for a small cube level 1's chain, whose faces are 2 KiB apart */
   const size_t most = MAX2(sgx544_tex_face_stride(&f, res->base.width0, res->base.height0, 0),
                            sgx544_tex_face_stride(&f, u_minify(res->base.width0, 1),
                                                   u_minify(res->base.height0, 1), 1));
   const size_t bytes = ((planes - 1) * plane_stride + SGX544_CUBE_FACES * most) * copy_forms_scale(res, half);
   if (!res->cube0.va) {
      int e;

      simple_mtx_lock(&screen->lock);
      e = sgxws_bo_alloc(screen->dev, &res->cube0, SGXWS_MEM_TEXTURE,
                         align(MAX2(bytes, 1), 4096), 0x1000);
      simple_mtx_unlock(&screen->lock);
      if (e) {
         memset(&res->cube0, 0, sizeof(res->cube0));
         *why = "the level-0 copy could not be allocated";
         return 0;
      }
      res->cube0_gen = gen - 1;
   }
   if (res->cube0_gen != gen || res->cube0_half != half || res->cube0_level != first || res->cube0_last != last) {
      copy_writable(ctx, &res->cube0, align(MAX2(bytes, 1), SGX_TEX544_COPY_ALIGN),
                    &res->cube0_seq);
      for (unsigned p = 0; p < planes * SGX544_CUBE_FACES; p++) {
         const unsigned face = p % SGX544_CUBE_FACES;

         f.half = p / SGX544_CUBE_FACES;
         for (unsigned l = first; l <= last; l++) {
            const unsigned w = u_minify(res->base.width0, l), h = u_minify(res->base.height0, l);
            const size_t stride = util_format_get_stride(res->base.format, w);

            sgx544_tex_encode_level(&f, w0, h0, l - first,
                                    (uint8_t *)res->cube0.map + f.half * plane_stride + face * face_stride +
                                       sgx544_tex_level_offset(&f, w0, h0, l - first),
                                    (const uint8_t *)res->data + res->level_offset[l] +
                                       face * stride * util_format_get_nblocksy(res->base.format, h),
                                    stride, 0, 0, ~0u, ~0u);
         }
      }
      f.half = 0;
      res->cube0_gen = gen;
      res->cube0_half = half;
      res->cube0_level = first;
      res->cube0_last = last;
      sgx_tex_update_cube0_fprint(res, bytes);
   }
   return res->cube0.va;
}

size_t
sgx_tex_offset(const struct pipe_resource *prsc, unsigned level, unsigned layer)
{
   struct sgx544_tex_fmt f544;
   struct sgx_slices s544;

   if (sgx_tex544_slices(prsc, &s544))
      return 0; /* (tiles of one image: sgx_tex_encode_box) */
   if (sgx_tex544_layout(prsc) && sgx544_tex_res_format(prsc, &f544))
      return layer * sgx_tex544_layer_stride(prsc) +
             sgx544_tex_level_offset(&f544, prsc->width0, prsc->height0, level);
   if (sgx_tex_volume(prsc))
      return vol_offset(prsc, level);
   if (sgx_tex_npot_cube(prsc))
      return atlas_offset(prsc, level) + layer * atlas_bytes(prsc, level);
   return layer * face_stride(prsc) + chain_offset(prsc, level);
}

/* The last level of a texture's chain on the device.  The TPU takes the
 * level count from the size, so a mipmapped texture with fewer levels than
 * its size has (GL_TEXTURE_MAX_LEVEL below the last: an atlas with a few mip
 * levels) gets the rest, filled from a level (fill_tail); otherwise far-away
 * draws read past the chain.  A 2D array's layers are chains of their own
 * (face_stride), so each of them gets the tail: a layer with the levels its
 * view has and no more reads far-away draws into the layer after it. */
unsigned
sgx_tex_dev_last(const struct pipe_resource *prsc)
{
   bool array = prsc->target == PIPE_TEXTURE_2D_ARRAY;

   if ((prsc->target != PIPE_TEXTURE_2D && !array && !flat_3d(prsc)) ||
       !prsc->last_level ||
       (!twiddled(prsc->width0, prsc->height0) && !sgx_tex_flat_chain(prsc)) ||
       (sgx_tex_word32(prsc->format) && !sgx_tex_word_chain(prsc)))
      return prsc->last_level;
   return util_logbase2(MAX2(prsc->width0, prsc->height0));
}

/* the bytes from one channel's plane of an RG32 or RGBA32 texture to the
 * next (a whole R32 chain, or a cube's six faces, or a volume, on 4 KiB); 0
 * for other formats */
size_t
sgx_tex_plane_stride(const struct pipe_resource *prsc)
{
   if (sgx_tex_planes(prsc) < 2)
      return 0;
   /* an NPOT cube's planes are whole atlases (six faces, all levels), not
    * the face chains a power-of-two cube has; the program adds plane c's
    * stride to the atlas state's address (sgx_lower_npot_cube) */
   if (sgx_tex_npot_cube(prsc))
      return align64(atlas_offset(prsc, prsc->last_level + 1), 4096);
   if (prsc->target == PIPE_TEXTURE_CUBE)
      return align64(prsc->array_size * face_stride(prsc), 4096);
   /* a 2D array's plane is the whole layer stack (a layer's face_stride is
    * 4 KiB-aligned for a planar format: face_stride_levels) */
   if (layer_stack(prsc))
      return (size_t)prsc->array_size * face_stride(prsc);
   /* a volume's plane is the whole volume */
   if (sgx_tex_volume(prsc))
      return align64(vol_offset(prsc, vol_levels(prsc)), 4096);
   return align64(chain_offset(prsc, sgx_tex_dev_last(prsc) + 1), 4096);
}

size_t
sgx_tex_size(const struct pipe_resource *prsc)
{
   struct sgx544_tex_fmt f544;
   struct sgx_slices s544;

   if (sgx_tex544_slices(prsc, &s544) && sgx544_tex_res_format(prsc, &f544))
      return (MAX2(f544.halves, 1) - 1) * sgx_tex544_plane_stride(prsc) +
             sgx544_tex_slices_bytes(&f544, &s544);
   if (sgx_tex544_layout(prsc) && sgx544_tex_res_format(prsc, &f544))
      return (size_t)prsc->array_size * sgx_tex544_layer_stride(prsc) * MAX2(f544.halves, 1);
   if (sgx_tex_volume(prsc))
      return sgx_tex_planes(prsc) > 1
                ? (size_t)sgx_tex_planes(prsc) *
                     sgx_tex_plane_stride(prsc)
                : vol_offset(prsc, vol_levels(prsc));
   /* a planar NPOT cube's planes are whole atlases: its size is the plane
    * stack, not the face chains the power-of-two cube has */
   if (sgx_tex_npot_cube(prsc))
      return sgx_tex_planes(prsc) > 1
                ? (size_t)sgx_tex_planes(prsc) *
                     sgx_tex_plane_stride(prsc)
                : atlas_offset(prsc, prsc->last_level + 1);
   if (sgx_tex_planes(prsc) > 1)
      return sgx_tex_planes(prsc) * sgx_tex_plane_stride(prsc);
   return prsc->array_size > 1 ? prsc->array_size * face_stride(prsc)
                               : chain_offset(prsc, sgx_tex_dev_last(prsc) + 1);
}

/* an R8 or RG8 texel (cbpp bytes) as the device stores it; alpha 0xff, or
 * 1 for an integer format */
static inline void
widen_texel(uint8_t *o, const uint8_t *s, unsigned cbpp, uint8_t alpha)
{
   o[0] = s[0];
   o[1] = cbpp > 1 ? s[1] : 0;
   o[2] = 0;
   o[3] = alpha;
}

/* A whole 16x16 tile of 32-bit texels (rows `stride` bytes apart from s)
 * into its Morton order at d, (v | set) ^ flip each, R and B swapped if
 * rbs.  Written front to back, so straight into the write-combined heap: the
 * tile's 4x4 blocks in Morton order, each 64 bytes, four 2x2 quads of rows
 * y and y + 1 interleaved (y in bit 0, x in bit 1). */
static void
tile16_words(uint8_t *d, const uint8_t *s, size_t stride, uint32_t set,
             uint32_t flip, bool rbs)
{
#ifdef __SSE2__
   const __m128i vs = _mm_set1_epi32((int)set), vf = _mm_set1_epi32((int)flip),
                 ag = _mm_set1_epi32((int)0xff00ff00u),
                 lo = _mm_set1_epi32(0xff);
#endif

   for (unsigned b = 0; b < 16; b++, d += 64) {
      unsigned bx = (b >> 1 & 1) | (b >> 2 & 2), by = (b & 1) | (b >> 1 & 2);
      const uint8_t *p = s + (size_t)by * 4 * stride + bx * 16;
#ifdef __SSE2__
      __m128i r[4];

      for (unsigned i = 0; i < 4; i++) {
         __m128i v = _mm_loadu_si128((const __m128i *)(p + i * stride));

         v = _mm_xor_si128(_mm_or_si128(v, vs), vf);
         if (rbs)
            v = _mm_or_si128(
               _mm_and_si128(v, ag),
               _mm_or_si128(_mm_and_si128(_mm_srli_epi32(v, 16), lo),
                            _mm_slli_epi32(_mm_and_si128(v, lo), 16)));
         r[i] = v;
      }
      _mm_storeu_si128((__m128i *)d, _mm_unpacklo_epi32(r[0], r[1]));
      _mm_storeu_si128((__m128i *)(d + 16), _mm_unpacklo_epi32(r[2], r[3]));
      _mm_storeu_si128((__m128i *)(d + 32), _mm_unpackhi_epi32(r[0], r[1]));
      _mm_storeu_si128((__m128i *)(d + 48), _mm_unpackhi_epi32(r[2], r[3]));
#else
      uint32_t r[4][4], o[16];

      for (unsigned i = 0; i < 4; i++) {
         memcpy(r[i], p + i * stride, 16);
         for (unsigned x = 0; x < 4; x++) {
            uint32_t v = (r[i][x] | set) ^ flip;

            if (rbs)
               v = (v & 0xff00ff00u) | (v >> 16 & 0xffu) | (v & 0xffu) << 16;
            r[i][x] = v;
         }
      }
      for (unsigned q = 0; q < 4; q++) {
         /* quad q: x 2(q >> 1), y 2(q & 1) */
         unsigned x = 2 * (q >> 1), y = 2 * (q & 1);

         o[4 * q] = r[y][x];
         o[4 * q + 1] = r[y + 1][x];
         o[4 * q + 2] = r[y][x + 1];
         o[4 * q + 3] = r[y + 1][x + 1];
      }
      memcpy(d, o, 64);
#endif
   }
}

/* A depth chain's level (sgx_tex_word_chain), one F32 a texel: unpacked t rows
 * at a time, and a twiddled tile the box covers whole written into the
 * write-combined heap in its own order (a texel at a time, scattered, was
 * five times slower) */
static void
depth_chain_rect(const struct pipe_resource *prsc, unsigned w, unsigned h,
                 const uint8_t *src, size_t src_stride, unsigned cbpp,
                 uint8_t *dst, unsigned x0, unsigned y0, unsigned x1,
                 unsigned y1)
{
   if (!twiddled(w, h)) {
      size_t pitch = (size_t)sgx_tex_row_pitch(prsc, w, h) * 4;

      for (unsigned y = y0; y < y1; y++)
         util_format_unpack_z_float(
            prsc->format, (float *)(dst + y * pitch) + x0,
            src + y * src_stride + (size_t)x0 * cbpp, x1 - x0);
      return;
   }

   unsigned n = MIN3(util_logbase2(w), util_logbase2(h), util_logbase2(TILE)),
            t = 1u << n;
   uint32_t spread[TILE];
   /* t rows of up to BAND_TILES tiles across, unpacked a row a call; a
    * whole tile is read from it in the heap's order (off: the band word of
    * each tile word, for a band bw wide) and written straight in */
#define BAND_TILES 16u
   float band[TILE * BAND_TILES * TILE];
   uint32_t off[TILE * TILE];
   unsigned off_bw = 0;

   for (unsigned i = 0; i < t; i++) {
      spread[i] = 0;
      for (unsigned b = 0; b < n; b++)
         spread[i] |= (i >> b & 1) << (2 * b);
   }
   for (unsigned ty = y0 >> n; ty <= (y1 - 1) >> n; ty++) {
      unsigned by = ty << n, ya = MAX2(by, y0), yb = MIN2(by + t, y1);

      for (unsigned cx = x0, ce; cx < x1; cx = ce) {
         unsigned bw;

         ce = MIN2(((cx >> n) + BAND_TILES) << n, x1);
         bw = ce - cx;
         if (bw != off_bw) {
            for (unsigned i = 0; i < t * t; i++) {
               unsigned dx = 0, dy = 0;

               for (unsigned b = 0; b < n; b++) {
                  dy |= (i >> (2 * b) & 1) << b;
                  dx |= (i >> (2 * b + 1) & 1) << b;
               }
               off[i] = dy * bw + dx;
            }
            off_bw = bw;
         }
         for (unsigned y = ya; y < yb; y++)
            util_format_unpack_z_float(prsc->format, band + (y - by) * bw,
                                       src + y * src_stride + (size_t)cx * cbpp,
                                       bw);
         for (unsigned tx = cx >> n; tx <= (ce - 1) >> n; tx++) {
            unsigned bx = tx << n;
            float *d =
               (float *)(dst + tile_at(prsc, w, h, n, tx, ty) * t * t * 4);
            bool whole = bx >= x0 && by >= y0 && bx + t <= x1 && by + t <= y1;
            unsigned xa = MAX2(bx, cx), xb = MIN2(bx + t, ce);

            if (whole) {
               const float *bp = band + (bx - cx);

               for (unsigned i = 0; i < t * t; i++)
                  d[i] = bp[off[i]];
               continue;
            }
            for (unsigned y = ya; y < yb; y++) {
               const float *r = band + (y - by) * bw;
               uint32_t sy = spread[y - by];

               for (unsigned x = xa; x < xb; x++)
                  d[sy | spread[x - bx] << 1] = r[x - cx];
            }
         }
      }
   }
#undef BAND_TILES
}

/* Copy the box x0..x1, y0..y1 of a level from the CPU copy into the texture
 * heap.  The heap is write-combined: a twiddled tile the box covers whole is
 * put together on the stack and written in one go, only partly covered tiles
 * at the box's edges are written texel by texel.  `plane` >= 0 encodes only
 * that channel of a planar format, into a `dst` that already points at its
 * plane (a volume's slice, whose planes are whole volumes apart); -1 writes
 * every channel at its plane (sgx_tex_plane_stride). */
static void
copy_rect_s(struct sgx_resource *res, unsigned level, int plane,
            const uint8_t *src, size_t stride, uint8_t *dst, unsigned x0,
            unsigned y0, unsigned x1, unsigned y1)
{
   struct pipe_resource *prsc = &res->base;
   unsigned w = u_minify(prsc->width0, level),
            h = u_minify(prsc->height0, level);
   unsigned bpp = sgx_tex_bpp(prsc->format),
            cbpp = util_format_get_blocksize(prsc->format);
   /* 0: the CPU copy's rows */
   size_t src_stride = stride ? stride : util_format_get_stride(prsc->format, w);
   bool rgbx = prsc->format == PIPE_FORMAT_R8G8B8X8_UNORM;
   bool rbs = sgx_tex_rb_swap(prsc);
   bool widen = cbpp != bpp; /* R8, RG8: the texel made RGBA8 */
   uint8_t alpha = util_format_is_pure_integer(prsc->format) ? 1 : 0xff;
   /* snorm: offset binary, the channels it has and the missing (0) ones; a
    * missing alpha stays 0xff, read as 1 */
   uint32_t flip = !sgx_tex_snorm(prsc->format) ? 0
                   : widen                       ? 0x00808080u
                                                 : 0x80808080u;

   x1 = MIN2(x1, w);
   y1 = MIN2(y1, h);
   if (x0 >= x1 || y0 >= y1)
      return;
   if (sgx_tex_depth(prsc->format)) {
      if (sgx_tex_word_chain(prsc)) {
         depth_chain_rect(prsc, w, h, src, src_stride, cbpp, dst, x0, y0, x1,
                          y1);
      } else {
         size_t pitch = (size_t)depth_pitch(w) * 4;

         for (unsigned y = y0; y < y1; y++)
            util_format_unpack_z_float(
               prsc->format, (float *)(dst + y * pitch) + x0,
               src + y * src_stride + (size_t)x0 * cbpp, x1 - x0);
      }
      return;
   }
   if (sgx_tex_planes(prsc)) {
      /* word c of each texel into plane c, an R32 row each or a twiddled
       * level (sgx_tex_word_chain); a single plane, into a dst that points
       * at it */
      size_t ps = sgx_tex_plane_stride(prsc);
      unsigned n = sgx_tex_planes(prsc);
      unsigned c0 = plane >= 0 ? (unsigned)plane : 0,
               c1 = plane >= 0 ? (unsigned)plane + 1 : n;
      bool conv = words_converted(prsc);
      bool twid = sgx_tex_word_chain(prsc) && twiddled(w, h);
      /* strided rows: word (x, y) at y * pitch + x (word_index) */
      size_t pitch = twid ? 0 : word_index(prsc, w, h, 0, 1);
      unsigned tn = 0, tt = 1;
      uint32_t spread[TILE];

      if (twid) {
         tn = MIN3(util_logbase2(w), util_logbase2(h), util_logbase2(TILE));
         tt = 1u << tn;
         for (unsigned i = 0; i < tt; i++) {
            spread[i] = 0;
            for (unsigned b = 0; b < tn; b++)
               spread[i] |= (i >> b & 1) << (2 * b);
         }
      }
      /* a run of up to 64 texels of a row at a time (within a tile when
       * twiddled), unpacked together when converted: word c of each texel
       * into plane c, a row a memcpy for one plane of rows */
      for (unsigned y = y0; y < y1; y++) {
         for (unsigned xa = x0; xa < x1;) {
            unsigned xb = MIN2(x1, xa + 64);
            const uint8_t *s = src + y * src_stride + (size_t)xa * cbpp;
            unsigned step = cbpp;
            float f[64][4];
            size_t base;

            if (twid) {
               xb = MIN2(xb, ((xa >> tn) + 1) << tn);
               base = tile_at(prsc, w, h, tn, xa >> tn, y >> tn) * tt * tt +
                      spread[y & (tt - 1)];
            } else {
               base = (size_t)y * pitch;
            }
            /* channels as F32s */
            if (conv) {
               util_format_unpack_rgba(prsc->format, f, s, xb - xa);
               s = (const uint8_t *)f;
               step = sizeof(f[0]);
            }
            for (unsigned c = c0; c < c1; c++) {
               uint8_t *d = dst + (c - c0) * ps;
               const uint8_t *t = s + 4 * c;

               if (twid) {
                  for (unsigned x = xa; x < xb; x++, t += step)
                     memcpy(d + (base + (spread[x & (tt - 1)] << 1)) * 4, t,
                            4);
               } else if (step == 4) {
                  memcpy(d + (base + xa) * 4, t, (size_t)(xb - xa) * 4);
               } else {
                  for (unsigned x = xa; x < xb; x++, t += step)
                     memcpy(d + (base + x) * 4, t, 4);
               }
            }
            xa = xb;
         }
      }
      return;
   }
   if (!twiddled(w, h)) {
      size_t pitch = (size_t)sgx_tex_row_pitch(prsc, w, h) * bpp;

      for (unsigned y = y0; y < y1; y++) {
         if (widen) {
            for (unsigned x = x0; x < x1; x++)
               widen_texel(dst + y * pitch + (size_t)x * 4,
                           src + y * src_stride + (size_t)x * cbpp, cbpp,
                           alpha);
         } else {
            memcpy(dst + y * pitch + (size_t)x0 * bpp,
                   src + y * src_stride + (size_t)x0 * bpp,
                   (size_t)(x1 - x0) * bpp);
         }
         if (rgbx)
            for (unsigned x = x0; x < x1; x++)
               dst[y * pitch + x * 4 + 3] = 0xff;
         if (rbs)
            for (unsigned x = x0; x < x1; x++)
               swap_rb(dst + y * pitch + (size_t)x * 4);
         if (flip)
            for (unsigned x = x0; x < x1; x++) {
               uint32_t v;

               memcpy(&v, dst + y * pitch + (size_t)x * 4, 4);
               v ^= flip;
               memcpy(dst + y * pitch + (size_t)x * 4, &v, 4);
            }
      }
      return;
   }

   /* a tile is t x t texels, Morton order inside (y in bit 0), tiles row by row
    */
   unsigned n = MIN3(util_logbase2(w), util_logbase2(h), util_logbase2(TILE)),
            t = 1u << n;
   uint32_t spread[TILE];
   uint8_t tile[TILE * TILE * 4];

   for (unsigned i = 0; i < t; i++) {
      spread[i] = 0;
      for (unsigned b = 0; b < n; b++)
         spread[i] |= (i >> b & 1) << (2 * b);
   }
   for (unsigned ty = y0 >> n; ty <= (y1 - 1) >> n; ty++) {
      for (unsigned tx = x0 >> n; tx <= (x1 - 1) >> n; tx++) {
         unsigned bx = tx << n, by = ty << n;
         uint8_t *d = dst + tile_at(prsc, w, h, n, tx, ty) * t * t * bpp;
         bool whole = bx >= x0 && by >= y0 && bx + t <= x1 && by + t <= y1;
         unsigned xa = MAX2(bx, x0), xb = MIN2(bx + t, x1), ya = MAX2(by, y0),
                  yb = MIN2(by + t, y1);
         uint8_t *out = whole ? tile : d;

         if (bpp == 4 && !widen) {
            /* RGBA8 and its kin, most textures: a word a texel, copied
             * inline (a memcpy call of a run-time size a texel was most of
             * a lightmap update's time: issue #5, QuakeSpasm) */
            const uint32_t set = rgbx ? 0xff000000u : 0;

            /* a whole 16x16 tile: by blocks, written straight into the
             * heap (tile16_words; sgx_perfmicro's upload scenes) */
            if (whole && n == 4) {
               tile16_words(d, src + by * src_stride + (size_t)bx * 4,
                            src_stride, set, flip, rbs);
               continue;
            }
            for (unsigned y = ya; y < yb; y++) {
               const uint8_t *s = src + y * src_stride + (size_t)xa * 4;
               uint32_t sy = spread[y - by];

               for (unsigned x = xa; x < xb; x++, s += 4) {
                  uint32_t v;

                  memcpy(&v, s, 4);
                  v = (v | set) ^ flip;
                  if (rbs)
                     v = (v & 0xff00ff00u) | (v >> 16 & 0xffu) | (v & 0xffu) << 16;
                  memcpy(out + (size_t)(sy | spread[x - bx] << 1) * 4, &v, 4);
               }
            }
            if (whole)
               memcpy(d, tile, (size_t)t * t * 4);
            continue;
         }
         for (unsigned y = ya; y < yb; y++) {
            const uint8_t *s = src + y * src_stride;

            for (unsigned x = xa; x < xb; x++) {
               uint8_t *o =
                  out + (size_t)(spread[y - by] | spread[x - bx] << 1) * bpp;

               if (widen)
                  widen_texel(o, s + (size_t)x * cbpp, cbpp, alpha);
               else
                  memcpy(o, s + (size_t)x * bpp, bpp);
               if (rgbx)
                  o[3] = 0xff;
               if (rbs)
                  swap_rb(o);
               if (flip) {
                  uint32_t v;

                  memcpy(&v, o, 4);
                  v ^= flip;
                  memcpy(o, &v, 4);
               }
            }
         }
         if (whole)
            memcpy(d, tile, (size_t)t * t * bpp);
      }
   }
}

static void
copy_rect(struct sgx_resource *res, unsigned level, int plane,
          const uint8_t *src, uint8_t *dst, unsigned x0, unsigned y0,
          unsigned x1, unsigned y1)
{
   copy_rect_s(res, level, plane, src, 0, dst, x0, y0, x1, y1);
}

/* an sRGB8 value as linear unorm16 */
static uint16_t srgb16_lut[256];

static void
srgb16_lut_init(void)
{
   for (unsigned i = 0; i < 256; i++)
      srgb16_lut[i] =
         (uint16_t)(util_format_srgb_8unorm_to_linear_float(i) * 65535.0f +
                    0.5f);
}

/* A 16-bit norm format's copy (sgx_tex_srgb16): its texels' words as
 * planes, R | G << 16 then B | A << 16, which T1 0x0f filters as unorm16
 * pairs and 0x10 as snorm16 ones (docs/GL3.md H2); 0 for other formats */
unsigned
sgx_tex_n16_planes(enum pipe_format format)
{
   switch (format) {
   case PIPE_FORMAT_R16_UNORM:
   case PIPE_FORMAT_R16_SNORM:
   case PIPE_FORMAT_R16G16_UNORM:
   case PIPE_FORMAT_R16G16_SNORM:
      return 1;
   case PIPE_FORMAT_R16G16B16A16_UNORM:
   case PIPE_FORMAT_R16G16B16A16_SNORM:
      return 2;
   default:
      return 0;
   }
}

/* the decoded copy's planes: an sRGB one's two, a 16-bit norm one's own */
unsigned
sgx_tex_s16_planes(const struct pipe_resource *prsc)
{
   unsigned n = sgx_tex_n16_planes(prsc->format);

   return n ? n : 2;
}

/* The decoded copy's layout: an sRGB texture's own (RGBA8 texels); for a
 * 16-bit norm one, whose own is F32 planes, an RGBA8 texture's of its
 * shape, in tmp */
static const struct sgx_resource *
s16_layout(const struct sgx_resource *res, struct sgx_resource *tmp)
{
   if (!sgx_tex_n16_planes(res->base.format))
      return res;
   *tmp = *res;
   tmp->base.format = PIPE_FORMAT_R8G8B8A8_UNORM;
   return tmp;
}

/* The box of an sRGB level (src, the CPU copy's) into the decoded copy at
 * off, as copy_rect lays the texture out: plane 0 R | G << 16, plane 1
 * B | A << 16, each a word a texel (sgx_tex_srgb16); a 16-bit norm level's
 * words as they are */
static void
encode_srgb16_rect(struct sgx_resource *res, unsigned level,
                   const uint8_t *src, size_t off, unsigned x0, unsigned y0,
                   unsigned x1, unsigned y1)
{
   struct pipe_resource *prsc = &res->base;
   unsigned w = u_minify(prsc->width0, level),
            h = u_minify(prsc->height0, level);
   size_t src_stride = util_format_get_stride(prsc->format, w);
   unsigned cbpp = util_format_get_blocksize(prsc->format);
   size_t stride = (size_t)sgx_tex_bpp(prsc->format) * w;
   size_t ps = sgx_tex_srgb16_stride(prsc);
   bool rgbx = prsc->format == PIPE_FORMAT_R8G8B8X8_SRGB;
   bool n16 = sgx_tex_n16_planes(prsc->format) != 0;
   unsigned planes = sgx_tex_s16_planes(prsc);
   static util_once_flag once = UTIL_ONCE_FLAG_INIT;
   uint8_t *tmp;
   /* the decoded copy is two planes of words, one word a texel even when
    * the CPU copy widens R8 / RG8 to RGBA8: copy the staging rows as RGBA8 */
   struct sgx_resource rgbares = *res;

   rgbares.base.format = PIPE_FORMAT_R8G8B8A8_UNORM;

   x1 = MIN2(x1, w);
   y1 = MIN2(y1, h);
   if (x0 >= x1 || y0 >= y1)
      return;
   util_call_once(&once, srgb16_lut_init);
   tmp = malloc((y1 - y0) * stride);
   if (!tmp)
      return;
   for (unsigned p = 0; p < planes; p++) {
      for (unsigned y = y0; y < y1; y++) {
         const uint8_t *t = src + y * src_stride + (size_t)x0 * cbpp;
         uint32_t *o = (uint32_t *)(tmp + (y - y0) * stride) + x0;

         /* (R16: G 0) */
         if (n16) {
            for (unsigned x = x0; x < x1; x++, t += cbpp) {
               uint32_t v[2] = {0, 0};

               memcpy(v, t, cbpp);
               *o++ = v[p];
            }
            continue;
         }
         if (cbpp == 4) {
            for (unsigned x = x0; x < x1; x++, t += 4)
               *o++ = p ? srgb16_lut[t[2]] | (rgbx ? 0xffffu : t[3] * 257u) << 16
                        : srgb16_lut[t[0]] | (uint32_t)srgb16_lut[t[1]] << 16;
            continue;
         }
         /* R8, RG8: G and B 0, A 1 */
         for (unsigned x = x0; x < x1; x++, t += cbpp)
            *o++ = p ? srgb16_lut[0] | 0xffffu << 16
                     : srgb16_lut[t[0]] |
                          (uint32_t)srgb16_lut[cbpp > 1 ? t[1] : 0] << 16;
      }
      /* (rows from y0: copy_rect reads row y at y * stride) */
      copy_rect(&rgbares, level, -1, tmp - (ptrdiff_t)y0 * stride,
                (uint8_t *)res->srgb16.map + p * ps + off, x0, y0, x1, y1);
   }
   free(tmp);
}

/* A box of a level onto the device: the texture's copy at dst, and its
 * decoded one too when dst is in the texture's buffer and that is current
 * (not a cube0 copy's) */
static void
encode_rect(struct sgx_resource *res, unsigned level, int plane,
            const uint8_t *src, uint8_t *dst, unsigned x0, unsigned y0,
            unsigned x1, unsigned y1)
{
   uint8_t *bo = (uint8_t *)res->bo.map;

   copy_rect(res, level, plane, src, dst, x0, y0, x1, y1);
   if (res->srgb16_ok && res->srgb16.map && bo && dst >= bo &&
       dst < bo + sgx_tex_size(&res->base)) {
      struct sgx_resource tmp;
      /* (a 16-bit norm copy: a 2D texture's, at its own layout's offset) */
      size_t off = sgx_tex_n16_planes(res->base.format)
                      ? sgx_tex_offset(&s16_layout(res, &tmp)->base, level, 0)
                      : (size_t)(dst - bo);

      encode_srgb16_rect(res, level, src, off, x0, y0, x1, y1);
   }
}

/* a box of a level of the CPU copy (plane: one channel of a planar format
 * into a dst that points at its plane, -1 every channel) */
static void
encode_box(struct sgx_resource *res, unsigned level, unsigned layer, int plane,
           uint8_t *dst, unsigned x0, unsigned y0, unsigned x1, unsigned y1)
{
   const struct pipe_resource *prsc = &res->base;
   unsigned w = u_minify(prsc->width0, level),
            h = u_minify(prsc->height0, level);
   unsigned stride = util_format_get_stride(prsc->format, w);

   encode_rect(res, level, plane,
               (const uint8_t *)res->data + res->level_offset[level] +
                  (size_t)layer * stride * h,
               dst, x0, y0, x1, y1);
}

/* Slice z of a volume's level, the box x0..x1, y0..y1: converted from the CPU
 * copy as a linear slice is (encode_rect), then each texel put at its index
 * (vol_tables) */
static void
encode_volume_slice(struct sgx_resource *res, unsigned level, unsigned z,
                    unsigned x0, unsigned y0, unsigned x1, unsigned y1)
{
   const struct pipe_resource *prsc = &res->base;
   unsigned w = u_minify(prsc->width0, level),
            h = u_minify(prsc->height0, level),
            d = u_minify(prsc->depth0, level);
   unsigned bpp = sgx_tex_bpp(prsc->format);
   /* a planar (32-bit word) volume: a whole volume a channel, its slice
    * encoded on its own into the plane's copy (sgx_tex_plane_stride) */
   unsigned n = sgx_tex_planes(prsc), nplane = MAX2(n, 1);
   size_t ps = sgx_tex_plane_stride(prsc);
   /* the temp holds one slice on the rows encode_rect writes it on: a word
    * format's are the plane's (word_index: a volume isn't a twiddled chain,
    * so depth_pitch's 32-texel rows), not a linear level's (sgx_tex_row_pitch
    * on 8), and a volume's every level goes through here: an RGBA32F one's
    * mip chain wrote this temp four rows deep into the next level's
    * (sampler3d_float_fragment aborted with a corrupted heap) */
   bool word32 = sgx_tex_planes(prsc);
   size_t pitch = word32 ? (size_t)depth_pitch(dev_width(prsc->format, w)) * 4
                         : (size_t)sgx_tex_row_pitch(prsc, w, h) * bpp;
   uint32_t tx[256], ty[256], tz[256];
   uint8_t *tmp, *base;

   x1 = MIN2(x1, w);
   y1 = MIN2(y1, h);
   if (z >= d || x0 >= x1 || y0 >= y1 || MAX3(w, h, d) > ARRAY_SIZE(tx))
      return;
   tmp = malloc(pitch * h);
   if (!tmp)
      return;
   vol_tables(w, h, d, tx, ty, tz);
   base = (uint8_t *)res->bo.map + vol_offset(prsc, level);
   for (unsigned c = 0; c < nplane; c++) {
      uint8_t *dst = base + c * ps;

      encode_box(res, level, z, n > 1 ? (int)c : -1, tmp, x0, y0, x1, y1);
      for (unsigned y = y0; y < y1; y++) {
         const uint8_t *s = tmp + y * pitch;
         uint32_t i = ty[y] + tz[z];

         if (bpp == 4) {
            for (unsigned x = x0; x < x1; x++)
               memcpy(dst + (size_t)(i + tx[x]) * 4, s + (size_t)x * 4, 4);
         } else {
            for (unsigned x = x0; x < x1; x++)
               memcpy(dst + (size_t)(i + tx[x]) * bpp, s + (size_t)x * bpp,
                      bpp);
         }
      }
   }
   free(tmp);
}

/* The device levels past tail_from, of one layer: each a 2x2 box filter of
 * the one before, from tail_from's CPU copy. */
static void
fill_tail_layer(struct sgx_resource *res, unsigned layer, unsigned last,
                unsigned end, float *a, float *b, uint8_t *row, bool s16)
{
   const struct pipe_resource *prsc = &res->base;
   enum pipe_format f = prsc->format;
   unsigned w = u_minify(prsc->width0, last), h = u_minify(prsc->height0, last);
   unsigned stride = util_format_get_stride(f, w);
   unsigned cbpp = util_format_get_blocksize(f);
   const uint8_t *src = (const uint8_t *)res->data + res->level_offset[last] +
                        (size_t)layer * stride * h;

   for (unsigned y = 0; y < h; y++)
      util_format_unpack_rgba(f, a + (size_t)y * w * 4,
                              src + (size_t)y * stride, w);
   for (unsigned l = last + 1; l <= end; l++) {
      unsigned nw = MAX2(w / 2, 1), nh = MAX2(h / 2, 1);
      float *t;

      for (unsigned y = 0; y < nh; y++) {
         for (unsigned x = 0; x < nw; x++) {
            unsigned x0 = MIN2(2 * x, w - 1), x1 = MIN2(2 * x + 1, w - 1),
                     y0 = MIN2(2 * y, h - 1), y1 = MIN2(2 * y + 1, h - 1);

            /* (an integer format's words decimated: they aren't floats) */
            for (unsigned c = 0; c < 4; c++)
               b[((size_t)y * nw + x) * 4 + c] =
                  util_format_is_pure_integer(f)
                     ? a[((size_t)y0 * w + x0) * 4 + c]
                     : (a[((size_t)y0 * w + x0) * 4 + c] +
                        a[((size_t)y0 * w + x1) * 4 + c] +
                        a[((size_t)y1 * w + x0) * 4 + c] +
                        a[((size_t)y1 * w + x1) * 4 + c]) *
                          0.25f;
         }
      }
      for (unsigned y = 0; y < nh; y++)
         util_format_pack_rgba(f, row + (size_t)y * nw * cbpp,
                               b + (size_t)y * nw * 4, nw);
      if (s16) {
         struct sgx_resource tmp;

         encode_srgb16_rect(
            res, l, row,
            sgx_tex_offset(&s16_layout(res, &tmp)->base, l, layer), 0, 0, nw,
            nh);
      } else {
         encode_rect(res, l, -1, row,
                     (uint8_t *)res->bo.map + sgx_tex_offset(prsc, l, layer),
                     0, 0, nw, nh);
      }
      t = a, a = b, b = t;
      w = nw, h = nh;
   }
}

/* the tail of the texture, of every layer an array has (s16: into the
 * decoded copy alone) */
static void
fill_tail_s16(struct sgx_resource *res, bool s16)
{
   const struct pipe_resource *prsc = &res->base;
   unsigned last = res->tail_from, end = sgx_tex_dev_last(prsc);
   unsigned w = u_minify(prsc->width0, last), h = u_minify(prsc->height0, last);
   unsigned cbpp = util_format_get_blocksize(prsc->format);
   unsigned layers = prsc->target == PIPE_TEXTURE_2D_ARRAY ? prsc->array_size : 1;
   float *a, *b;
   uint8_t *row;

   /* (no RGBA unpack for depth or stencil: its levels keep their own texels) */
   if (end == last || util_format_is_depth_or_stencil(prsc->format))
      return;
   a = malloc((size_t)w * h * 4 * sizeof(float));
   b = malloc((size_t)w * h * 4 * sizeof(float));
   row = malloc((size_t)w * h * cbpp);
   if (!a || !b || !row)
      goto out;
   for (unsigned layer = 0; layer < layers; layer++)
      fill_tail_layer(res, layer, last, end, a, b, row, s16);
out:
   free(a);
   free(b);
   free(row);
}

static void
fill_tail(struct sgx_resource *res)
{
   fill_tail_s16(res, false);
}

void
sgx_tex_encode_box(struct sgx_resource *res, unsigned level, unsigned layer,
                   unsigned x0, unsigned y0, unsigned x1, unsigned y1)
{
   struct sgx544_tex_fmt f544;
   struct sgx_slices s544;

   if (sgx_tex544_slices(&res->base, &s544) && sgx544_tex_res_format(&res->base, &f544)) {
      const size_t stride =
         util_format_get_stride(res->base.format, u_minify(res->base.width0, level));

      const size_t plane = sgx_tex544_plane_stride(&res->base);

      /* (each plane of a planar texel a tile image of its own: sgx_tex544_plane_stride) */
      for (f544.half = 0; f544.half < MAX2(f544.halves, 1); f544.half++)
         sgx544_tex_encode_slice(&f544, &s544, level, layer,
                                 (uint8_t *)res->bo.map + f544.half * plane,
                                 (const uint8_t *)res->data + res->level_offset[level] +
                                    (size_t)layer * stride * u_minify(res->base.height0, level),
                                 stride, x0, y0, x1, y1);
      return;
   }
   if (sgx_tex544_layout(&res->base) && sgx544_tex_res_format(&res->base, &f544)) {
      unsigned w = u_minify(res->base.width0, level), h = u_minify(res->base.height0, level);
      const size_t plane = sgx_tex544_plane_stride(&res->base);

      /* (each plane of a planar texel: sgx_tex544_plane_stride) */
      for (f544.half = 0; f544.half < MAX2(f544.halves, 1); f544.half++)
         sgx544_tex_encode_level(&f544, res->base.width0, res->base.height0, level,
                                 (uint8_t *)res->bo.map + sgx_tex_offset(&res->base, level, layer) +
                                    f544.half * plane,
                                 (const uint8_t *)res->data + res->level_offset[level] +
                                    (size_t)layer * util_format_get_stride(res->base.format, w) *
                                       util_format_get_nblocksy(res->base.format, h),
                                 util_format_get_stride(res->base.format, w), x0, y0, x1, y1);
      return;
   }
   if (sgx_tex_volume(&res->base)) {
      encode_volume_slice(res, level, layer, x0, y0, x1, y1);
      return;
   }
   /* past tail_from the device holds the filtered tail instead (no level of
    * the CPU copy is there to encode: an array's layers too) */
   if (level > res->tail_from && (res->base.target == PIPE_TEXTURE_2D ||
                                  res->base.target == PIPE_TEXTURE_2D_ARRAY ||
                                  flat_3d(&res->base)))
      return;
   encode_box(res, level, layer, -1,
              (uint8_t *)res->bo.map + sgx_tex_offset(&res->base, level, layer),
              x0, y0, x1, y1);
   if (level == res->tail_from)
      fill_tail(res);
}

/* Whether a write of the box can go onto the device from the
 * application's rows, past the CPU copy (sgx_texture_subdata): an RGBA8 or
 * BGRA8 2D level, sgx_tex_decode_box's exact inverse, that has no tail
 * filtered from it, the whole level or whole 16x16 tiles of it */
bool
sgx_tex_direct_ok(const struct sgx_resource *res, unsigned level,
                  const struct pipe_box *box)
{
   const struct pipe_resource *prsc = &res->base;
   unsigned w = u_minify(prsc->width0, level),
            h = u_minify(prsc->height0, level);

   /* (not the SGX544's: sgx_tex_encode_rows writes the other cores' layout, not sgx544_tex_encode_level's) */
   if (sgx_screen(prsc->screen)->core->usse == SGX_USSE2)
      return false;
   if ((prsc->format != PIPE_FORMAT_R8G8B8A8_UNORM &&
        prsc->format != PIPE_FORMAT_B8G8R8A8_UNORM) ||
       (prsc->target != PIPE_TEXTURE_2D && prsc->target != PIPE_TEXTURE_RECT) ||
       !res->texture || !res->data || !res->bo.map || res->shared ||
       res->plane_format || level > res->tail_from ||
       (level == res->tail_from && sgx_tex_dev_last(prsc) > level) ||
       box->z || box->depth != 1 || box->x < 0 || box->y < 0)
      return false;
   if (!box->x && !box->y && box->width == (int)w && box->height == (int)h)
      return true;
   return twiddled(w, h) && w >= TILE && h >= TILE &&
          !(box->x % TILE) && !(box->y % TILE) && !(box->width % TILE) &&
          !(box->height % TILE) && box->x + box->width <= (int)w &&
          box->y + box->height <= (int)h;
}

/* the box of a level from rows stride bytes apart, its first texel at src
 * (a write sgx_tex_direct_ok allowed) */
void
sgx_tex_encode_rows(struct sgx_resource *res, unsigned level, const void *src,
                    size_t stride, unsigned x0, unsigned y0, unsigned x1,
                    unsigned y1)
{
   /* (copy_rect reads row y at y * stride, texel x at x * 4) */
   copy_rect_s(res, level, -1,
               (const uint8_t *)src - (ptrdiff_t)(y0 * stride + x0 * 4),
               stride,
               (uint8_t *)res->bo.map + sgx_tex_offset(&res->base, level, 0),
               x0, y0, x1, y1);
}

/* The tail from level l instead: the levels it covered back from the CPU
 * copy up to l, then the tail past l (the caller saw to renders that read
 * the device copy) */
void
sgx_tex_set_tail(struct sgx_resource *res, unsigned l)
{
   unsigned old = res->tail_from;

   struct sgx_slices s544;

   /* (the SGX544's chain is read as it is: no tail) */
   if (sgx_tex544_layout(&res->base) || sgx_tex544_slices(&res->base, &s544))
      return;

   res->tail_from = l;
   for (unsigned k = old + 1; k <= MIN2(l, res->base.last_level); k++)
      encode_box(res, k, 0, -1,
                 (uint8_t *)res->bo.map + sgx_tex_offset(&res->base, k, 0), 0,
                 0, ~0u, ~0u);
   fill_tail(res);
}

/* a level's six faces as a cube of that size without levels (no larger
 * than level 0's: sgx_tex_cube0_size) */
void
sgx_tex_encode_cube0(struct sgx_resource *res, unsigned level)
{
   struct pipe_resource sub = res->base;

   sub.width0 = u_minify(sub.width0, level);
   sub.height0 = u_minify(sub.height0, level);
   sub.last_level = 0;
   size_t stride = face_stride_levels(&sub, 1);

   for (unsigned layer = 0; layer < res->base.array_size; layer++)
      encode_box(res, level, layer, -1,
                 (uint8_t *)res->cube0.map + layer * stride, 0, 0, ~0u, ~0u);
}

/* the decoded copy from the CPU copy, every level and layer the device
 * has (sgx_tex_encode_box's), the tail too */
void
sgx_tex_encode_srgb16(struct sgx_resource *res)
{
   const struct pipe_resource *prsc = &res->base;
   struct sgx_resource tmp;
   const struct pipe_resource *lay = &s16_layout(res, &tmp)->base;
   bool tail = prsc->target == PIPE_TEXTURE_2D ||
               prsc->target == PIPE_TEXTURE_2D_ARRAY;
   unsigned last = tail ? MIN2(res->tail_from, prsc->last_level)
                        : prsc->last_level;

   for (unsigned l = 0; l <= last; l++) {
      unsigned w = u_minify(prsc->width0, l), h = u_minify(prsc->height0, l);
      size_t bytes = util_format_get_stride(prsc->format, w) * h;

      for (unsigned layer = 0; layer < prsc->array_size; layer++)
         encode_srgb16_rect(res, l,
                            (const uint8_t *)res->data + res->level_offset[l] +
                               layer * bytes,
                            sgx_tex_offset(lay, l, layer), 0, 0, ~0u, ~0u);
   }
   if (tail)
      fill_tail_s16(res, true);
}

/* a plane of the decoded copy to the next: a whole texture (a 2D array's
 * layer stack, as lower_tex_array's array_state takes it) */
size_t
sgx_tex_srgb16_stride(const struct pipe_resource *prsc)
{
   struct sgx_resource tmp;

   prsc = &s16_layout((const struct sgx_resource *)prsc, &tmp)->base;
   return prsc->target == PIPE_TEXTURE_2D_ARRAY
             ? sgx_tex_size(prsc)
             : align64(sgx_tex_size(prsc), 4096);
}

/* A mipmapped cube sampled without mipmapping reads its level-0 copy: the
 * sampler then spaces the faces by level 0 alone (TEX.md section 8).  A
 * sampler without a mip filter, and on the SGX545 a view of level 0 only
 * (MAX_LEVEL 0: sgx_tex_words leaves the mipmaps off whatever the sampler;
 * piglit tex-miplevel-selection Cube read the wrong faces) */
bool
sgx_tex_uses_cube0(const struct pipe_sampler_view *view,
                   const struct pipe_sampler_state *sampler)
{
   const struct pipe_resource *prsc = view->texture;

   return prsc->target == PIPE_TEXTURE_CUBE && prsc->last_level > 0 &&
          !sgx_tex_npot_cube(prsc) &&
          ((const struct sgx_resource *)prsc)->texture &&
          (!(sampler && sampler->min_mip_filter != PIPE_TEX_MIPFILTER_NONE) ||
           (!view->u.tex.last_level &&
            !sgx_screen(prsc->screen)->core->tex_old_layouts));
}

/* The level that copy holds: the view's base level (without mipmapping the
 * sampler reads the copy's one level; piglit tex-miplevel-selection Cube
 * at BASE_LEVEL 1 read level 0).  Level 0 on the old layouts
 * (tex_old_layouts) and for the strided 32-bit words, as before. */
unsigned
sgx_tex_cube0_level(const struct pipe_sampler_view *view)
{
   const struct pipe_resource *prsc = view->texture;

   return sgx_screen(prsc->screen)->core->tex_old_layouts ||
                (sgx_tex_word32(prsc->format) && !sgx_tex_word_chain(prsc))
             ? 0
             : MIN2(view->u.tex.first_level, prsc->last_level);
}

void
sgx_tex_encode_level(struct sgx_resource *res, unsigned level)
{
   unsigned n = sgx_tex_volume(&res->base)
                   ? u_minify(res->base.depth0, level)
                   : res->base.array_size;

   for (unsigned layer = 0; layer < n; layer++)
      sgx_tex_encode_box(res, level, layer, 0, 0, ~0u, ~0u);
}

/* a device texel's first cbpp bytes into the CPU copy, R and B back in
 * place (sgx_tex_rb_swap) */
static inline void
decode_texel(uint8_t *o, const uint8_t *d, unsigned cbpp, bool rbs)
{
   uint8_t t[4];

   if (!rbs) {
      memcpy(o, d, cbpp);
      return;
   }
   memcpy(t, d, 4);
   swap_rb(t);
   memcpy(o, t, cbpp);
}

/* what a render left in a box of a level, into the CPU copy (the heap is read
 * across the bus: only for a transfer of a texture rendered into, and only
 * what it covers) */
void
sgx_tex_decode_box(struct sgx_resource *res, unsigned level, unsigned layer,
                   unsigned x0, unsigned y0, unsigned x1, unsigned y1)
{
   struct pipe_resource *prsc = &res->base;
   unsigned w = u_minify(prsc->width0, level),
            h = u_minify(prsc->height0, level);
   struct sgx544_tex_fmt f544;
   struct sgx_slices s544;

   if (sgx_tex544_slices(prsc, &s544))
      return; /* (the CPU copy is current) */
   if (sgx_tex544_layout(prsc) && sgx544_tex_res_format(prsc, &f544)) {
      const size_t plane = sgx_tex544_plane_stride(prsc);

      for (f544.half = 0; f544.half < MAX2(f544.halves, 1); f544.half++)
         sgx544_tex_decode_level(&f544, prsc->width0, prsc->height0, level,
                                 (uint8_t *)res->data + res->level_offset[level] +
                                    (size_t)layer * util_format_get_stride(prsc->format, w) *
                                       util_format_get_nblocksy(prsc->format, h),
                                 util_format_get_stride(prsc->format, w),
                                 (const uint8_t *)res->bo.map + sgx_tex_offset(prsc, level, layer) +
                                    f544.half * plane,
                                 x0, y0, x1, y1);
      return;
   }
   unsigned bpp = sgx_tex_bpp(prsc->format),
            cbpp = util_format_get_blocksize(prsc->format);
   unsigned stride = util_format_get_stride(prsc->format, w);
   uint8_t *dst = (uint8_t *)res->data + res->level_offset[level] +
                  (size_t)layer * stride * h;
   const uint8_t *src =
      (const uint8_t *)res->bo.map + sgx_tex_offset(prsc, level, layer);
   bool rbs = sgx_tex_rb_swap(prsc);

   x1 = MIN2(x1, w);
   y1 = MIN2(y1, h);
   /* (nothing renders into a depth texture or a volume: the CPU copy is
    * current) */
   if (x0 >= x1 || y0 >= y1 || sgx_tex_depth(prsc->format) ||
       sgx_tex_volume(prsc))
      return;
   if (sgx_tex_planes(prsc)) {
      size_t ps = sgx_tex_plane_stride(prsc);
      unsigned n = sgx_tex_planes(prsc);
      bool conv = words_converted(prsc);

      for (unsigned y = y0; y < y1; y++)
         for (unsigned x = x0; x < x1; x++) {
            uint8_t *t = dst + y * stride + (size_t)x * cbpp;
            size_t at = word_index(prsc, w, h, x, y) * 4;
            float f[4] = {0, 0, 0, 1};

            for (unsigned c = 0; c < n; c++)
               memcpy(conv ? (uint8_t *)&f[c] : t + 4 * c, src + c * ps + at,
                      4);
            if (conv)
               util_format_pack_rgba(prsc->format, t, f, 1);
         }
      return;
   }
   if (!twiddled(w, h)) {
      size_t pitch = (size_t)sgx_tex_row_pitch(prsc, w, h) * bpp;

      for (unsigned y = y0; y < y1; y++) {
         if (cbpp != bpp || rbs) {
            for (unsigned x = x0; x < x1; x++)
               decode_texel(dst + y * stride + (size_t)x * cbpp,
                            src + y * pitch + (size_t)x * bpp, cbpp, rbs);
            continue;
         }
         memcpy(dst + y * stride + (size_t)x0 * bpp,
                src + y * pitch + (size_t)x0 * bpp, (size_t)(x1 - x0) * bpp);
      }
      return;
   }
   /* a row of tiles in one sequential copy, then reordered in cached memory
    * (a texel at a time from the heap is a bus read each); tiles in Morton
    * order (tile_at) a texel at a time */
   unsigned n = MIN3(util_logbase2(w), util_logbase2(h), util_logbase2(TILE)),
            t = 1u << n;
   unsigned tx0 = x0 >> n, tx1 = (x1 - 1) >> n;
   size_t tile_bytes = (size_t)t * t * bpp, span = (tx1 - tx0 + 1) * tile_bytes;
   uint32_t spread[TILE];
   bool rows = tile_at(prsc, w, h, n, 1, 0) == 1;
   uint8_t *tmp = rows ? malloc(span) : NULL;

   for (unsigned i = 0; i < t; i++) {
      spread[i] = 0;
      for (unsigned b = 0; b < n; b++)
         spread[i] |= (i >> b & 1) << (2 * b);
   }
   for (unsigned ty = y0 >> n; ty <= (y1 - 1) >> n; ty++) {
      const uint8_t *s = src + ((size_t)ty * (w >> n) + tx0) * tile_bytes;

      if (tmp) {
         memcpy(tmp, s, span);
         s = tmp;
      }
      for (unsigned y = MAX2(ty << n, y0); y < MIN2((ty + 1) << n, y1); y++) {
         for (unsigned x = x0; x < x1; x++) {
            size_t in = (size_t)(spread[y & (t - 1)] | spread[x & (t - 1)] << 1) * bpp;

            if (rows)
               decode_texel(dst + y * stride + (size_t)x * cbpp,
                            s + ((x >> n) - tx0) * tile_bytes + in, cbpp, rbs);
            else
               decode_texel(dst + y * stride + (size_t)x * cbpp,
                            src + tile_at(prsc, w, h, n, x >> n, ty) * tile_bytes + in,
                            cbpp, rbs);
         }
      }
   }
   free(tmp);
}

void
sgx_tex_decode_level(struct sgx_resource *res, unsigned level)
{
   for (unsigned layer = 0; layer < res->base.array_size; layer++)
      sgx_tex_decode_box(res, level, layer, 0, 0, ~0u, ~0u);
}

static unsigned
wrap(enum pipe_tex_wrap w)
{
   switch (w) {
   case PIPE_TEX_WRAP_MIRROR_REPEAT:
      return 1;
   case PIPE_TEX_WRAP_CLAMP:
   case PIPE_TEX_WRAP_CLAMP_TO_EDGE:
   case PIPE_TEX_WRAP_CLAMP_TO_BORDER:
      return 2;
   default:
      return 0;
   }
}

/* The texture format an imported video plane is sampled as (L8, LA88), or 0
 * (sgx_resource.plane_format) */
unsigned
sgx_tex_plane_format(const struct pipe_resource *prsc)
{
   return prsc ? ((const struct sgx_resource *)prsc)->plane_format : 0;
}

/* sRGB LINEAR at one level, but not a volume: the shader samples the four
 * texels at their centers, decodes each and mixes them (lower_srgb_filter).
 * The program key's srgb_filter follows this, and the TPU's NEAREST too when
 * the program takes every sample of the unit (srgb_near). */
bool
sgx_tex_srgb_taps(const struct pipe_sampler_view *view,
                  const struct pipe_sampler_state *ss)
{
   return util_format_is_srgb(view->format) && ss &&
          view->target != PIPE_TEXTURE_3D &&
          (ss->mag_img_filter == PIPE_TEX_FILTER_LINEAR ||
           ss->min_img_filter == PIPE_TEX_FILTER_LINEAR) &&
          (ss->min_mip_filter == PIPE_TEX_MIPFILTER_NONE ||
           view->u.tex.first_level == view->u.tex.last_level);
}

/* sRGB LINEAR the decoded copy and the one-level taps don't take: a volume,
 * or a mipmapped 2D array or cube.  The program filters it at the LOD it
 * works out (lower_plane_filter), each tap a NEAREST texel decoded before
 * the mix; the TPU reads NEAREST when the program takes every sample of the
 * unit (srgb_near).  Not an NPOT cube (its own path) */
bool
sgx_tex_srgb_levels(const struct pipe_sampler_view *view,
                    const struct pipe_sampler_state *ss)
{
   const struct pipe_resource *prsc = view->texture;

   if (!ss || !util_format_is_srgb(view->format) ||
       sgx_screen(prsc->screen)->core->tex_old_layouts)
      return false;
   bool mipped = ss->min_mip_filter != PIPE_TEX_MIPFILTER_NONE &&
                 view->u.tex.last_level > view->u.tex.first_level;

   if (ss->mag_img_filter != PIPE_TEX_FILTER_LINEAR &&
       ss->min_img_filter != PIPE_TEX_FILTER_LINEAR &&
       !(mipped && ss->min_mip_filter == PIPE_TEX_MIPFILTER_LINEAR))
      return false;
   return view->target == PIPE_TEXTURE_3D ||
          (mipped && (view->target == PIPE_TEXTURE_2D_ARRAY ||
                      (view->target == PIPE_TEXTURE_CUBE &&
                       !sgx_tex_npot_cube(prsc))));
}

/* An sRGB texture sampled with a LINEAR filter from its decoded copy
 * (res->srgb16): T1 0x0f filters each 16-bit half of a word as unorm16
 * (docs/GL3.md H2), so the TPU filters after the decode, as GL asks, and
 * the program reads two planes.  A 2D texture, array or cube the CPU copy
 * holds, never rendered into; not a cube0, NPOT cube or program-picked
 * level (their own copies and paths) */
DEBUG_GET_ONCE_BOOL_OPTION(sgx_no_srgb16, "SGX_NO_SRGB16", false)
DEBUG_GET_ONCE_BOOL_OPTION(sgx_no_n16, "SGX_NO_N16", false)

static bool
n16_wrap(unsigned w, bool pot)
{
   return w == PIPE_TEX_WRAP_CLAMP_TO_EDGE ||
          (pot && (w == PIPE_TEX_WRAP_REPEAT ||
                   w == PIPE_TEX_WRAP_MIRROR_REPEAT));
}

/* A 16-bit norm texture read from its copy, which the TPU filters (one or
 * two reads, not a read a channel and four taps each on the F32 planes): a
 * 2D texture the CPU copy holds, never rendered into, at the levels the
 * sampler walks.  Not CLAMP_TO_BORDER (the program's, on F32 texels), nor
 * an NPOT one REPEAT or MIRRORED_REPEAT (0x0f's seam, below) */
static bool
n16_copy(const struct pipe_sampler_view *view,
         const struct pipe_sampler_state *ss)
{
   const struct pipe_resource *prsc = view->texture;
   const struct sgx_resource *res = (const struct sgx_resource *)prsc;
   bool pot = util_is_power_of_two_or_zero(prsc->width0) &&
              util_is_power_of_two_or_zero(prsc->height0);
   struct pipe_sampler_view tv = *view;
   struct sgx_resource tmp;

   if (debug_get_option_sgx_no_n16() || !ss ||
       sgx_screen(prsc->screen)->core->tex_old_layouts ||
       view->format != prsc->format || prsc->target != PIPE_TEXTURE_2D ||
       view->target != PIPE_TEXTURE_2D || !res->texture || !res->data ||
       res->shared || res->targeted || res->plane_format ||
       !n16_wrap(ss->wrap_s, pot) || !n16_wrap(ss->wrap_t, pot))
      return false;
   tv.texture = (struct pipe_resource *)&s16_layout(res, &tmp)->base;
   tv.format = tv.texture->format;
   return !sgx_tex_level_select(view, ss) && !sgx_tex_level_select(&tv, ss);
}

bool
sgx_tex_srgb16(const struct pipe_sampler_view *view,
               const struct pipe_sampler_state *ss)
{
   const struct pipe_resource *prsc = view->texture;
   const struct sgx_resource *res = (const struct sgx_resource *)prsc;

   if (sgx_tex_n16_planes(prsc->format))
      return n16_copy(view, ss);
   if (debug_get_option_sgx_no_srgb16() || !ss ||
       sgx_screen(prsc->screen)->core->tex_old_layouts ||
       view->format != prsc->format ||
       (prsc->format != PIPE_FORMAT_R8G8B8A8_SRGB &&
        prsc->format != PIPE_FORMAT_R8G8B8X8_SRGB &&
        prsc->format != PIPE_FORMAT_R8_SRGB &&
        prsc->format != PIPE_FORMAT_R8G8_SRGB) ||
       !res->texture || !res->data || res->shared || res->targeted ||
       res->plane_format ||
       (prsc->target != PIPE_TEXTURE_2D &&
        prsc->target != PIPE_TEXTURE_2D_ARRAY &&
        prsc->target != PIPE_TEXTURE_CUBE) ||
       sgx_tex_npot_cube(prsc) || sgx_tex_srgb_levels(view, ss))
      return false;
   bool mipped = ss->min_mip_filter != PIPE_TEX_MIPFILTER_NONE &&
                 view->u.tex.last_level > view->u.tex.first_level;
   if (ss->mag_img_filter != PIPE_TEX_FILTER_LINEAR &&
       ss->min_img_filter != PIPE_TEX_FILTER_LINEAR &&
       !(mipped && ss->min_mip_filter == PIPE_TEX_MIPFILTER_LINEAR))
      return false;
   /* an NPOT one REPEAT or MIRRORED_REPEAT: 0x0f filters the wrong texels
    * across the seam (dEQP-GLES3 texture.wrap.astc_*_srgb.*repeat*_linear,
    * which pass as RGBA8 through 0x0d), so the old path's taps wrap */
   if ((!util_is_power_of_two_or_zero(prsc->width0) ||
        !util_is_power_of_two_or_zero(prsc->height0)) &&
       (ss->wrap_s == PIPE_TEX_WRAP_REPEAT ||
        ss->wrap_s == PIPE_TEX_WRAP_MIRROR_REPEAT ||
        ss->wrap_t == PIPE_TEX_WRAP_REPEAT ||
        ss->wrap_t == PIPE_TEX_WRAP_MIRROR_REPEAT))
      return false;
   return !sgx_tex_uses_cube0(view, ss) && !sgx_tex_level_select(view, ss);
}

/* taps: the shader filters (sgx_tex_srgb_taps), so the TPU reads NEAREST;
 * s16: the decoded copy's plane 0 (sgx_tex_srgb16), read as that T1 code */
static void
tex_words(const struct pipe_sampler_view *view,
          const struct pipe_sampler_state *sampler, uint32_t t[4], bool taps,
          unsigned s16)
{
   const struct pipe_resource *prsc = view->texture;
   const struct sgx_resource *res = (const struct sgx_resource *)prsc;
   /* a word chain's words come back unchanged through 0x0c, never filtered
    * (sgx_tex_word_chain) */
   bool chain = sgx_tex_word_chain(prsc);
   /* 0x0c returns a word unchanged through B, G, R, A; a depth chain keeps
    * its own 0x12, one F32 a texel.  A pbe_bgra_only core's B/G/R/A swap
    * (sgx_tex_rb_swap) still takes 0x0c on its own. */
   bool dchain = chain && sgx_tex_depth(prsc->format);
   unsigned fmt =
      s16 ? s16
      : (chain && !dchain) || sgx_tex_rb_swap(prsc)
         ? 0x0c
         : sgx_tex_format(prsc->format);
   /* A view from a later base level (GL_TEXTURE_BASE_LEVEL) of a 2D texture
    * starts at that level: the levels after it follow it as they follow
    * level 0 (TEX.md "Mipmaps"), so it reads as a texture of that size */
   /* (a cube's level-0 copy holds the view's base level alone) */
   bool cube0 = !s16 && sgx_tex_uses_cube0(view, sampler) && res->cube0.va;
   unsigned base = prsc->target != PIPE_TEXTURE_CUBE && res->texture
                      ? view->u.tex.first_level
                   : cube0 ? sgx_tex_cube0_level(view)
                           : 0;
   unsigned w = u_minify(prsc->width0, base), h = u_minify(prsc->height0, base);
   bool volume = sgx_tex_volume(prsc);
   /* a linear (NPOT) texture's levels aren't a chain the sampler knows (the
    * DDK's GLES2 has no NPOT mipmaps), and sampling one with mipmapping
    * locks the 3D (piglit fbo-generatemipmap-formats NPOT): its base level;
    * an NPOT volume's levels are stored apart (sgx_tex_volume) */
   bool flat = sgx_tex_flat_chain(prsc);
   /* an NPOT cube reads as its base level's first face, a linear 2D
    * texture (sgx_tex_npot_cube) */
   bool npot_cube = sgx_tex_npot_cube(prsc);
   bool cube = prsc->target == PIPE_TEXTURE_CUBE && !npot_cube;
   bool mips = sampler && sampler->min_mip_filter != PIPE_TEX_MIPFILTER_NONE &&
               view->u.tex.last_level > base && !npot_cube &&
               (volume ? vol_pot(prsc)
                       : cube || twiddled(w, h) ||
                            flat ||
                            !sgx_screen(prsc->screen)->core->npot_mip_hangs);
   /* the shader filters: the TPU must return the texel at each tap */
   bool shader_filter = taps;

   sgx_pack(&t[0], TEXSTATE_WORD0, t0)
   {
      t0.no_mipmaps = !mips;
      t0.unknown_30 = fmt == SGX_TEXSTATE_FORMAT_A8 ||
                      fmt == SGX_TEXSTATE_FORMAT_L8 ||
                      fmt == SGX_TEXSTATE_FORMAT_LA88;
      if (sampler) {
         if (volume)
            t0.wrap_r = wrap(sampler->wrap_r);
         t0.wrap_t = wrap(npot_cube ? PIPE_TEX_WRAP_CLAMP_TO_EDGE
                                    : sampler->wrap_t);
         t0.wrap_s = wrap(npot_cube ? PIPE_TEX_WRAP_CLAMP_TO_EDGE
                                    : sampler->wrap_s);
         t0.mip_linear = mips && !chain &&
                         sampler->min_mip_filter == PIPE_TEX_MIPFILTER_LINEAR;
         t0.min_linear =
            !chain && !shader_filter &&
            sampler->min_img_filter == PIPE_TEX_FILTER_LINEAR;
         t0.mag_linear =
            !chain && !shader_filter &&
            sampler->mag_img_filter == PIPE_TEX_FILTER_LINEAR;
      }
   }
   /* T1: a cube map's layout from a DDK capture */
   sgx_pack(&t[1], TEXSTATE_WORD1, t1)
   {
      t1.layout = cube ? SGX_TEXSTATE_LAYOUT_CUBE
                  : volume || flat ? SGX_TEXSTATE_LAYOUT_VOLUME
                  : twiddled(w, h) ? SGX_TEXSTATE_LAYOUT_TWIDDLED
                                   : SGX_TEXSTATE_LAYOUT_LINEAR;
      t1.format = fmt;
      t1.width = w - 1;
      t1.height = h - 1;
   }
   /* (the draw brought the level-0 copy up to date: sgx_resource_cube0) */
   sgx_pack(&t[2], TEXSTATE_WORD2, t2)
   {
      t2.address =
         SGX_DEV_ADDR(s16 ? res->srgb16.va + sgx_tex_offset(prsc, base, 0)
                      : cube0 ? res->cube0.va
                              : sgx_resource_tex_va(res) +
                                   sgx_tex_offset(prsc, base, 0));
   }
   if (!res->texture) {
      /* A render target, read where it is: strided (T1 layout 6), the pitch
       * - 1 in T0 b9-11 and b17-26 in place of the mipmap and min filter
       * bits, as the DDK's swap blit reads its back buffer (TEX.md section
       * 3), in the format sgx_tex_format gives it. */
      unsigned p = res->pitch - 1;
      bool bgra = prsc->format == PIPE_FORMAT_B8G8R8A8_UNORM ||
                  prsc->format == PIPE_FORMAT_B8G8R8X8_UNORM;

      sgx_pack(&t[0], TEXSTATE_STRIDED_WORD0, t0)
      {
         t0.pitch_lo = p & 7;
         t0.pitch_hi = p >> 3;
         /* an imported video plane is L8 or LA88 (plane_format) */
         t0.unknown_30 = res->plane_format != 0;
         if (sampler) {
            t0.wrap_t = wrap(sampler->wrap_t);
            t0.wrap_s = wrap(sampler->wrap_s);
            t0.mag_linear = sampler->mag_img_filter == PIPE_TEX_FILTER_LINEAR;
         }
      }
      sgx_pack(&t[1], TEXSTATE_WORD1, t1)
      {
         t1.layout = SGX_TEXSTATE_LAYOUT_STRIDED;
         t1.format = res->plane_format ? res->plane_format : bgra ? 0x0c : 0x0d;
         t1.width = prsc->width0 - 1;
         t1.height = prsc->height0 - 1;
      }
      if (res->plane_format) {
         /* an imported video plane (sgx_resource.plane_format): its bytes
          * at plane_offset, the pitch as for any strided surface */
         sgx_pack(&t[2], TEXSTATE_WORD2, t2)
            t2.address = SGX_DEV_ADDR(res->bo.va + res->plane_offset);
      }
   }
   /* A depth cube keeps the cube layout: its six faces are face_stride()
    * bytes apart (sgx_tex_offset, sgx_tex_encode_cube0), and a strided T1
    * has no face offset at all, so every face would read face 0.  Its F32
    * texels are stored on the cube's chain grid (TEX.md section 8), which
    * the sampler walks from the cube words.  A core on the old layouts
    * (tex_old_layouts) keeps its old words bit for bit. */
   if (sgx_tex_word32(prsc->format) &&
       sgx_tex_word_strided(cube, chain, volume,
                            sgx_screen(prsc->screen)->core->tex_old_layouts)) {
      /* rows of depth_pitch texels, strided as a render target is read
       * (16x16: T0 00060e00, T1 d200f00f), base level only; an RG32 or
       * RGBA32 texture's plane 0 (a read of channel c adds c planes,
       * sgx_tex_plane_stride).  A volume keeps layout 1 and its depth
       * (T3), its plane 0 per channel likewise: the volume's texels are
       * the cubes' order whatever the word's format.  A depth NPOT cube's
       * atlas is this strided surface six faces tall (sgx_lower_npot_cube), so
       * its words carry the pitch the program's level state needs. */
      unsigned dw = dev_width(prsc->format, w);
      unsigned p = depth_pitch(dw) - 1;

      sgx_pack(&t[0], TEXSTATE_STRIDED_WORD0, t0)
      {
         t0.pitch_lo = p & 7;
         t0.pitch_hi = p >> 3;
         /* clamped: a fragment program wraps the coordinate itself
          * (sgx_program.c lower_word32_wrap), the TPU doesn't here */
         if (sampler) {
            t0.wrap_t = wrap(PIPE_TEX_WRAP_CLAMP_TO_EDGE);
            t0.wrap_s = wrap(PIPE_TEX_WRAP_CLAMP_TO_EDGE);
         }
      }
      sgx_pack(&t[1], TEXSTATE_WORD1, t1)
      {
         t1.layout = SGX_TEXSTATE_LAYOUT_STRIDED;
         t1.format = SGX_TEXSTATE_FORMAT_F32;
         t1.width = dw - 1;
         t1.height = h - 1;
      }
   }
   /* T3: the sample instruction's half; 00800800 for a single 2-D sample [D];
    * a volume's depth - 1 in the low bits; a shadow compare's function in
    * b29-31 (TEX.md section 15: measured on a CE5300, in GL's ref OP texel
    * order, which is not the pipe enum's; the SGX530 compares in the shader) */
   sgx_pack(&t[3], TEXSTATE_WORD3, t3)
   {
      t3.unknown_11 = true;
      if (volume)
         t3.depth = u_minify(prsc->depth0, base) - 1;
      /* (the view's format: a stencil view of a depth-stencil texture
       * compares nothing; a cube's compare is the shader's) */
      if (sampler && sgx_tex_depth(view->format) &&
          sampler->compare_mode == PIPE_TEX_COMPARE_R_TO_TEXTURE &&
          view->target != PIPE_TEXTURE_CUBE &&
          view->target != PIPE_TEXTURE_CUBE_ARRAY &&
          sgx_screen(prsc->screen)->core->tex_shadow_compare) {
         /* 0 NEVER, 1 GREATER, 2 EQUAL, 3 GEQUAL, 4 LESS, 5 LEQUAL,
          * 6 NOTEQUAL, 7 ALWAYS */
         static const uint8_t code[PIPE_FUNC_ALWAYS + 1] = {0, 4, 2, 5, 1,
                                                            6, 3, 7};
         unsigned f = MIN2((unsigned)sampler->compare_func,
                           (unsigned)PIPE_FUNC_ALWAYS);

         t3.compare = code[f];
      }
   }
}

void
sgx_tex_words(const struct pipe_sampler_view *view,
              const struct pipe_sampler_state *sampler, uint32_t t[4],
              bool near, bool s16)
{
   if (s16 && sgx_tex_n16_planes(view->texture->format)) {
      /* a 16-bit norm copy: an RGBA8 texture's layout, snorm16 pairs 0x10 */
      struct pipe_sampler_view tv = *view;
      struct sgx_resource tmp;
      bool sn = util_format_is_snorm(view->texture->format);

      tv.texture = (struct pipe_resource *)&s16_layout(
                      (const struct sgx_resource *)view->texture, &tmp)
                      ->base;
      tv.format = tv.texture->format;
      tex_words(&tv, sampler, t, false, sn ? 0x10 : 0x0f);
      return;
   }
   tex_words(view, sampler, t,
             !s16 && near &&
                (sgx_tex_srgb_taps(view, sampler) ||
                 sgx_tex_srgb_levels(view, sampler)),
             s16 ? 0x0f : 0);
}

/* A mipmapped view the TPU can't mipmap through, whose program picks the
 * level itself (sgx_program.c npot_levels) and samples each as a texture of
 * its own: a linear 2D one (an NPOT texture, or a small one something
 * renders into), whose chain locks the 3D on cores with npot_mip_hangs; an
 * NPOT volume, whose levels the sampler would overlap (sgx_tex_volume); and
 * an NPOT R32 or R32F texture, read as strided rows (sgx_tex_word_chain),
 * and a depth one alike (dEQP-GLES3 texture.specification.*depth*_2d /
 * _2d_array, and with a compare glcts texture_repeat_mode's depth cases,
 * read the base level at every LOD): each level's state carries the
 * compare (T3), so the TPU still compares.  Not a depth chain, a compare
 * whose levels shadowpcf's taps pick (lower_shadow_filter), or the planar
 * RG32 / RGBA32 2D and 2D array ones
 * (the compiler splits their reads by plane: tex_r32x2 / x4); a planar
 * volume's planes are moved in the program (lower_plane_handle). */
bool
sgx_tex_level_select(const struct pipe_sampler_view *view,
                     const struct pipe_sampler_state *sampler)
{
   const struct pipe_resource *prsc = view->texture;
   unsigned base = view->u.tex.first_level;

   if (!sampler || sampler->min_mip_filter == PIPE_TEX_MIPFILTER_NONE ||
       view->target == PIPE_BUFFER || view->u.tex.last_level <= base ||
       !((const struct sgx_resource *)prsc)->texture ||
       view->u.tex.last_level - base >= SGX_K_NPOT_LEVELS)
      return false;
   /* a depth view's strided rows, as an R32 texture's */
   bool depth = sgx_tex_depth(view->format) && !sgx_tex_word_chain(prsc) &&
                (sampler->compare_mode == PIPE_TEX_COMPARE_NONE ||
                 !(sgx_drv_debug & SGX_DEBUG_SHADOW_PCF) ||
                 sampler->mag_img_filter != PIPE_TEX_FILTER_LINEAR) &&
                !sgx_screen(prsc->screen)->core->tex_old_layouts;

   if (util_format_is_depth_or_stencil(prsc->format) && !depth)
      return false;
   /* (a planar one's planes: sgx_program.c lower_plane_handle) */
   if (sgx_tex_volume(prsc))
      return !vol_pot(prsc);
   /* A 2D array is a set of layers, each a 2D texture of its own at a layer
    * stride: the sampler has no chain across the layers to walk (it reads T3's
    * depth as 0 here), so a mipmapped view needs the program's level pick as
    * an NPOT 2D one does, whether the sides are powers of two or not.  The
    * program adds the layer's offset to each level's address (npot_levels).
    * The planar word formats need their planes moved too: leave them out. */
   if (prsc->target == PIPE_TEXTURE_2D_ARRAY)
      return !sgx_tex_word32(prsc->format) || depth;
   /* (a 3D texture one slice deep isn't a volume: its levels are a 2D
    * texture's, sgx_tex_offset) */
   if (prsc->target != PIPE_TEXTURE_2D && prsc->target != PIPE_TEXTURE_3D)
      return false;
   /* (RG16F's one plane is a pair: planar, as RG32's) */
   if (sgx_tex_word32(prsc->format))
      return ((sgx_tex_planes(prsc) == 1 &&
               !sgx_tex_half_pairs(prsc->format)) ||
              depth) &&
             !sgx_tex_word_chain(prsc);
   return !twiddled(u_minify(prsc->width0, base),
                    u_minify(prsc->height0, base)) &&
          !sgx_tex_flat_chain(prsc) &&
          sgx_screen(prsc->screen)->core->npot_mip_hangs;
}

/* sgx_tex_level_select's constants: T0, T1 and T3 of the view's base level
 * sampled alone, its last level counted from the base, and the address of
 * each level from the base on (SGX_K_NPOT) */
uint32_t
sgx_tex_level_word(const struct pipe_sampler_view *view,
                   const struct pipe_sampler_state *sampler, unsigned w,
                   bool near)
{
   const struct pipe_resource *prsc = view->texture;
   const struct sgx_resource *res = (const struct sgx_resource *)prsc;
   unsigned base = view->u.tex.first_level,
            top = view->u.tex.last_level - base;

   if (w == 3)
      return top;
   if (w >= 4) {
      unsigned l = base + MIN2(w - 4, top);

      return (uint32_t)(sgx_resource_tex_va(res) + sgx_tex_offset(prsc, l, 0));
   }
   struct pipe_sampler_view one = *view;
   struct pipe_sampler_state alone = *sampler;
   uint32_t t[4];

   one.u.tex.last_level = base;
   alone.min_mip_filter = PIPE_TEX_MIPFILTER_NONE;
   /* an NPOT cube's reads are the program's taps, each a texel */
   if (sgx_tex_npot_cube(prsc))
      alone.min_img_filter = alone.mag_img_filter = PIPE_TEX_FILTER_NEAREST;
   /* (the view itself is mipmapped: the shader filters it only as an sRGB
    * one's taps, sgx_tex_srgb_levels) */
   tex_words(&one, &alone, t, near && sgx_tex_srgb_levels(view, sampler), 0);
   return t[w == 2 ? 3 : w];
}
