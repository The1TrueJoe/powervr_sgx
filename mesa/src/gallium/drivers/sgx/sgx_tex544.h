/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * 2D textures on the SGX544 (docs/porting/cores/sgx544-a31.md, round 45):
 * the memory layout of a texture as the sampler reads it, and the four
 * texture words (T0 to T3) a sample's DOUTT hands the texture unit. Pure
 * functions of sizes, formats and sampler state: no device, no context.
 *
 * Layout. Each side of a level is padded up to a power of two (a 17 x 13
 * level to 32 x 16). The padded image is cut into squares whose side is the
 * shorter padded side; inside a square, the texel index interleaves the
 * coordinate bits with y lowest (index bit 0 = y0, bit 1 = x0, bit 2 = y1,
 * and so on); the squares follow each other along the longer side. Level
 * n + 1 starts right after level n, with no padding, each level twiddled by
 * its own size. The padding texels are never written. An ETC1 block (8
 * bytes) is a texel of that layout, over the block grid.
 */

#ifndef SGX_TEX544_H
#define SGX_TEX544_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "sgx2_isa.h" /* BIT(), GENMASK(), FIELD_PREP(), FIELD_GET() */
#include "sgx/compiler/sgx_compiler.h" /* struct sgx_slices */

#include "pipe/p_defines.h"
#include "util/format/u_formats.h"
#include "pipe/p_state.h"

/* ---- formats (round 45, "Q2": the texture words) ---- */

/* One sampled format: its texel (or block) in memory and the T1 and T3
 * codes that tell the sampler how to read it. */
struct sgx544_tex_fmt {
   uint8_t t1_format;  /* T1 b24-28 */
   uint8_t t3_select;  /* T3 b28-30: the channel routing */
   bool etc1;          /* T0 b31; the unit is a 4 x 4 block */
   bool force_alpha;   /* the X byte of an RGBX texel is stored as 0xff */
   uint8_t unit_bytes; /* bytes of a texel, or of an ETC1 block */
   uint8_t block_w;    /* texels a unit spans along x */
   uint8_t block_h;    /* ... and along y */
   uint8_t snorm8;     /* not 0: the CPU copy's texel is this many signed bytes, each stored here as a half
                        * float (the sampler has no signed 8-bit code) */
   uint8_t srgb_half;  /* not 0: the CPU copy's texel is four sRGB bytes, stored here as four half floats
                        * already decoded, so the sampler filters the linear values (SGX544_SRGB_HALF_*) */
   uint8_t widen8;     /* not 0: the CPU copy's texel is this many bytes, R (then G), stored here as a
                        * B, G, R, A word with blue 0 and alpha opaque (sgx544_tex_rt8) */
   uint8_t halves;     /* not 0: the CPU copy's texel is this many units (RGBA32F: two RG32F), each
                        * half stored as a plane of its own (sgx_tex544_plane_stride), sampled once a
                        * plane (sgx_program.c lower_tex_halves) */
   uint8_t half;       /* the half this copy of the format encodes or decodes */
   uint8_t zf32;       /* not 0: the CPU copy's texel is this many bytes, a float depth (Z32F) and for
                        * 8 a stencil byte after it (Z32F_S8X24), stored as the 24-bit depth's word,
                        * Z24S8's, to be sampled as one (ARB_depth_buffer_float) */
   uint8_t snorm16;    /* not 0: the CPU copy's texel is this many signed 16-bit values, each stored here
                        * as a half float */
};

/* RGBA32F's planes: R, G and B, A, each an F32F32 texture */
#define SGX544_TEX_HALVES_RGBA32F 2u
/* RGBA32I's and RGBA32UI's the same way: their words read as floats come back as written */
#define SGX544_TEX_HALVES_RGBA32 SGX544_TEX_HALVES_RGBA32F
/* RGBA16I's and RGBA16UI's: R, G and B, A, each a UNORM16X2 texture (no four-channel 16-bit code
 * is known), turned back into integers as RG16I's are */
#define SGX544_TEX_HALVES_RGBA16 2u

/* the PBE's format code of a BGRA8888 target (the one every SGX544 target has: STATE.md's side word
 * b0-5, 0 for B, G, R, A bytes) */
#define SGX544_PBE_FORMAT_VAL_BGRA8888 0u

/* srgb_half: the order of the CPU copy's bytes */
#define SGX544_SRGB_HALF_RGBA 1u
#define SGX544_SRGB_HALF_BGRA 2u
#define SGX544_SRGB_HALF_R    3u /* one byte, R8_SRGB: the copy's G and B 0, A 1 */
#define SGX544_SRGB_HALF_RG   4u /* two bytes, R8G8_SRGB: the copy's B 0, A 1 */

/* T1's format codes */
#define SGX544_T1_FORMAT_VAL_L8_A8_OTHER 0x00u /* L8 and A8, told apart by T3 */
#define SGX544_T1_FORMAT_VAL_ARGB4444    0x02u
#define SGX544_T1_FORMAT_VAL_ARGB1555    0x04u /* and ETC1, told apart by T0 b31 */
#define SGX544_T1_FORMAT_VAL_ETC1        0x04u
#define SGX544_T1_FORMAT_VAL_RGB565      0x05u
#define SGX544_T1_FORMAT_VAL_LA88        0x07u
#define SGX544_T1_FORMAT_VAL_RGBA8888    0x0cu
/* half floats (probable: sgx544-a31.md "Spec answers", Q2): one, two or four halves a texel. Read
 * by a dependent read that returns F32 (the PDS's packed texel has no room for them); the sampler
 * filters them (hardware, sgx_fmt544) */
#define SGX544_T1_FORMAT_VAL_F16         0x0bu
#define SGX544_T1_FORMAT_VAL_F16F16      0x11u
#define SGX544_T1_FORMAT_VAL_F16X4       0x1bu
/* the rest of the sweep's codes in use (hardware, sgx544-a31.md "The sweep"), read as F32: the packed ones
 * and half floats filter, the 32-bit floats give the nearest texel */
#define SGX544_T1_FORMAT_VAL_UNORM16     0x09u
#define SGX544_T1_FORMAT_VAL_UNORM10X3_2 0x0eu
#define SGX544_T1_FORMAT_VAL_UNORM16X2   0x0fu
#define SGX544_T1_FORMAT_VAL_F32         0x12u
#define SGX544_T1_FORMAT_VAL_RGB9E5      0x19u
#define SGX544_T1_FORMAT_VAL_R11G11B10F  0x1au
#define SGX544_T1_FORMAT_VAL_F32F32      0x1eu

/* T3 b28-30: what the channels become (the reading is probable; the values
 * are what the sampler was given) */
#define SGX544_T3_SELECT_VAL_RGBA         0u /* 8888: the bytes as they are */
#define SGX544_T3_SELECT_VAL_PACKED16     1u /* 565, 4444 and 5551 */
#define SGX544_T3_SELECT_VAL_AS_STORED    0u /* channel 0 the texel's lowest field; one it lacks isn't written */
#define SGX544_T3_SELECT_VAL_L_TO_RGB_A   2u /* luminance to RGB, and alpha */
#define SGX544_T3_SELECT_VAL_L_TO_RGB_A1  5u /* luminance to RGB, alpha 1 */
#define SGX544_T3_SELECT_VAL_A_ALONE      6u /* alpha alone */

/* The format's description; false if the sampler has no word for it. */
bool sgx544_tex_format(enum pipe_format format, struct sgx544_tex_fmt *out);
/* a texture's format as it is stored: sgx544_tex_format's, but for an sRGB 8888 texture with SGX_ES3 that
 * is never a render target, display or shared buffer, whose texels are kept decoded as half floats */
bool sgx544_tex_res_format(const struct pipe_resource *prsc, struct sgx544_tex_fmt *out);
/* the stored-decoded form of an sRGB 8888 format (four half floats a texel, decoded by the CPU copy);
 * false for any other format */
bool sgx544_tex_srgb_half_format(enum pipe_format format, struct sgx544_tex_fmt *out);
/* whether prsc is stored decoded (sgx544_tex_res_format) */
bool sgx544_tex_srgb_half(const struct pipe_resource *prsc);
/* whether the twiddled copy of an sRGB texture st may render into (its resource kept as the bytes the
 * target's rows are) holds decoded half floats: for a view that decodes (view is sRGB). A view of the
 * linear twin (GL_SKIP_DECODE_EXT, a copy) has the bytes copied */
bool sgx544_tex_copy_half(const struct pipe_resource *prsc, enum pipe_format view);
/* the format of a texture's texels: sgx544_tex_res_format's, or with half (sgx544_tex_copy_half) the
 * half floats' */
bool sgx544_tex_copy_format(const struct pipe_resource *prsc, bool half, struct sgx544_tex_fmt *out);
/* SGX_ES3's switch for the above, set with the screen */
void sgx544_tex_set_srgb_half(bool on);
/* An R8 or RG8 texture the SGX544 may render into, with its ES 3.0 pieces (ARB_texture_rg): stored
 * as B, G, R, A words, blue 0 and alpha opaque, as its BGRA8888 targets are, the draws writing red
 * (and green) alone (sgx_draw.c target_mask); sampled as such a word, whose missing channels then
 * read 0 and 1 as GL's do. Not a shared, displayed or array one */
bool sgx544_tex_rt8(const struct pipe_resource *prsc);
/* SGX_ES3's switch for sgx544_tex_rt8, set with the screen */
void sgx544_tex_set_rt8(bool on);
/* the format a sampler view of prsc reads as stored: an sRGB texture kept decoded reads as half
 * floats, an sgx544_tex_rt8 one as its BGRA8888 word, the rest as the view's own */
enum pipe_format sgx544_tex_view_stored(const struct pipe_resource *prsc, enum pipe_format view);
/* Whether a sample of this format returns channel 0 as blue (and 2 as red), the color output's
 * B, G, R, A order: the 8888 formats st stores as BGRA, and ETC1, whose blocks are uploaded with red
 * and blue traded. RGBA8888 returns red first, and so do 565, 4444 and 5551 through their selector
 * (measured: sgx_gl21_544 packed3d); luminance, luminance-alpha and alpha give their own channels */
bool sgx544_tex_bgr_order(enum pipe_format format);

/* Whether a plain read of this format may move the unit's packed bytes to the color output as
 * they are: the formats that return blue first (the color's own order) and the ones whose
 * channels 0 and 2 are equal (luminance, luminance-alpha, alpha). Any other order is converted
 * channel by channel and packed. The compiler's tex_bgra bit is set for these units */
bool sgx544_tex_raw_is_color(enum pipe_format format);
/* a 24-bit depth format, sampled as its four bytes and put back together in the shader */
bool sgx544_tex_is_z24(enum pipe_format format);
/* whether a program must read the format's texels as F32: the float ones, and 10-bit unorm */
bool sgx544_tex_is_float(enum pipe_format format);
/* a format only OpenGL ES 3.0 asks for, offered with SGX_ES3 alone (sgx_screen.c) */
bool sgx544_tex_is_es3(enum pipe_format format);
/* A render target of 32-bit words, one a channel: the pixel program hands the end-of-tile task the
 * channel's word as it is (the compiler's rt_packed), which it stores unchanged, and a target of
 * two or four channels is drawn a pass a channel into its planes (sgx_tex_raw32's layout,
 * sgx_draw544_vbo). The planes, 1, 2 or 4; 0: not such a format */
unsigned sgx544_rt_words(enum pipe_format format);
/* Such a target whose words are the format's own texels, several channels a word (RGB10_A2, RG16F,
 * R11G11B10F; RGBA16F two words, red and green then blue and alpha), or R16F's F32 word: the program
 * packs them and, for a blend or a color mask, unpacks the tile's (sgx_program.c lower_packed_output544) */
enum sgx544_rt_packing {
   SGX544_RT_PACKING_NONE = 0,
   SGX544_RT_PACKING_UNORM10_2,
   SGX544_RT_PACKING_UINT10_2,
   SGX544_RT_PACKING_F11F11F10,
   SGX544_RT_PACKING_F16F16, /* a word's two channels, the pass's */
   SGX544_RT_PACKING_F32,    /* R16F: rounded to a half float when it leaves the rows */
};
enum sgx544_rt_packing sgx544_rt_packing(enum pipe_format format);
/* An 8-bit integer format a target may be: rows of words of R, G, B, A bytes, R8's and RG8's too, which
 * the program packs (SGX_RT_PACK_BYTES) and the target stores as they are */
bool sgx544_rt_bytes(enum pipe_format format);

/* How a program gets an integer format's texels back: the sampler has no integer format known, so
 * each channel is sampled as unorm (n / max) and turned into its integer in the shader
 * (sgx_program.c lower_int_texel) */
enum sgx544_int_texel {
   SGX544_INT_TEXEL_NONE = 0, /* not an integer format */
   SGX544_INT_TEXEL_U8,
   SGX544_INT_TEXEL_S8,
   SGX544_INT_TEXEL_U16,
   SGX544_INT_TEXEL_S16,
   SGX544_INT_TEXEL_U10_2, /* 10 bits a color channel, 2 of alpha */
   SGX544_INT_TEXEL_W32,   /* 32 bits a channel: the bits of a float */
};
enum sgx544_int_texel sgx544_tex_int_texel(enum pipe_format format);

/* ---- layout ---- */

/* n rounded up to a power of two (1 for 0) */
unsigned sgx544_tex_pad(unsigned n);

/* The index, in units, of unit (x, y) in a padded pw x ph image (both powers
 * of two): the square's index along the longer side, then the interleaved
 * coordinate bits, y lowest. */
size_t sgx544_tex_twiddle(unsigned x, unsigned y, unsigned pw, unsigned ph);

/* its inverse */
void sgx544_tex_untwiddle(size_t index, unsigned pw, unsigned ph, unsigned *x, unsigned *y);

/* the units a w x h level spans along each side (blocks for ETC1) */
unsigned sgx544_tex_units_w(const struct sgx544_tex_fmt *f, unsigned w);
unsigned sgx544_tex_units_h(const struct sgx544_tex_fmt *f, unsigned h);

/* the bytes of a unit in the CPU copy the encoders read: the sampled unit's, but for the
 * formats converted a texel at a time (signed bytes, sRGB halves, widened R8 and RG8, the
 * planes of RGBA32F, float depth) */
unsigned sgx544_tex_src_unit_bytes(const struct sgx544_tex_fmt *f);

/* the bytes of a w x h level in memory: its padded units */
size_t sgx544_tex_level_bytes(const struct sgx544_tex_fmt *f, unsigned w, unsigned h);

/* The units (pw x ph) level `level` of a chain whose level 0 is w0 x h0 has room for, as the sampler
 * walks the chain: level 0 padded to powers of two, then halved per level (at least one texel), not
 * each level padded by its own size. The two differ only for an NPOT side whose level is a power of
 * two before the last level: 17 x 13's level 1 is 8 x 6 in 16 x 8, so its level 2 starts 128 texels
 * on, not 64 (sgx_seam544 2026-12-21: every read of that level 2 came back 0, alpha 0, in every
 * wrap, the memory past the chain). That is where a level starts; inside it the units are twiddled
 * as a texture of the level's own size has them: 57 x 44's level 4, 3 x 2 with room for 4 x 4, is
 * read in the order of a 4 x 2 one (sgx_npotlevels 2026-12-27; the two orders differ only for a
 * level at least twice as wide as high). SGX_NPOT_CHAIN=0 places each level by its own size, as
 * before. */
void sgx544_tex_level_pad(const struct sgx544_tex_fmt *f, unsigned w0, unsigned h0, unsigned level,
                          unsigned *pw, unsigned *ph);
/* the bytes of that level in memory */
size_t sgx544_tex_chain_level_bytes(const struct sgx544_tex_fmt *f, unsigned w0, unsigned h0,
                                    unsigned level);

/* the byte offset of a level of a chain whose level 0 is w0 x h0, and the
 * bytes of the levels 0 to last */
size_t sgx544_tex_level_offset(const struct sgx544_tex_fmt *f, unsigned w0, unsigned h0,
                               unsigned level);
/* whether level is GL's last of a chain whose padded size has one more, which sgx544_tex_encode_level
 * then writes too and sgx544_tex_chain_bytes counts */
bool sgx544_tex_chain_end(unsigned w0, unsigned h0, unsigned level);
size_t sgx544_tex_chain_bytes(const struct sgx544_tex_fmt *f, unsigned w0, unsigned h0,
                              unsigned last_level);

/* ---- cube maps (round 47) ---- */

#define SGX544_CUBE_FACES                6u
/* The faces follow each other in GL's order (+X, -X, +Y, -Y, +Z, -Z), each laid out as a 2D
 * texture of its size. Without mips they are back to back; with them each face carries its
 * own chain. A chain of 0x200 bytes or more starts the next face on the next 2 KiB (the grid the
 * SGX530's cube maps keep, docs/TEX.md section 8: a 32 x 32 RGBA8888 chain, 0x1554 bytes, sits
 * 0x1800 apart); a smaller chain packs, its faces a multiple of 4 bytes apart (a 16 x 16 L8 chain,
 * 0x155 bytes, 0x158 apart; a 1 KiB grid read five of its faces wrong). That the 544 does as the
 * 530 does is probable. */
#define SGX544_CUBE_FACE_CHAIN_ALIGN     2048u
#define SGX544_CUBE_PACK_CHAIN_BYTES     0x200u
#define SGX544_CUBE_PACKED_FACE_ALIGN    4u
/* the bytes from one face's base to the next */
size_t sgx544_tex_face_stride(const struct sgx544_tex_fmt *f, unsigned w0, unsigned h0,
                              unsigned last_level);

/* ---- 2D arrays ---- */

/* No layer field is known in the texture words, so each layer is a 2D texture of its own, its whole
 * chain, and the program moves T2 on to it (sgx_program.c lower_tex_array). The layers start on the
 * grid a cube map's large faces do, a base the sampler is known to take */
#define SGX544_ARRAY_LAYER_ALIGN 2048u
size_t sgx544_tex_layer_stride(const struct sgx544_tex_fmt *f, unsigned w0, unsigned h0,
                               unsigned last_level);

/* Copy the box x0..x1, y0..y1 (texels, clamped to the level; ETC1 takes the
 * blocks it touches) of a level from its linear copy (src, rows src_stride
 * bytes apart, units sgx544_tex_src_unit_bytes wide) into the level's memory
 * (dst, the level's offset already added). */
void sgx544_tex_encode_box(const struct sgx544_tex_fmt *f, unsigned w, unsigned h, uint8_t *dst,
                           const uint8_t *src, size_t src_stride, unsigned x0, unsigned y0,
                           unsigned x1, unsigned y1);

/* the same for a box of level `level` of a chain whose level 0 is w0 x h0, and for the chain's end
 * past the last level (sgx544_tex_chain_end) */
void sgx544_tex_encode_level(const struct sgx544_tex_fmt *f, unsigned w0, unsigned h0, unsigned level,
                             uint8_t *dst, const uint8_t *src, size_t src_stride, unsigned x0,
                             unsigned y0, unsigned x1, unsigned y1);

/* pixels a side of a block of stored depth (one sample), its rows in order */
#define SGX544_DEPTH_BLOCK 32u

/* n depths, the bits of a float32 from 0 to 1 each, as 24 bits (in place too) */
void sgx544_z24_from_f32(uint32_t *z24, const uint32_t *f32, unsigned n);
/* the first w pixels of row y of a stored depth buffer stored_w wide: the depths' bits, and the
 * stencil when stencil (its plane) is not NULL */
void sgx544_depth_row(const uint32_t *depth, const uint8_t *stencil, unsigned stored_w, unsigned y,
                      unsigned w, uint32_t *f32, uint8_t *s8);
/* the whole w x h level, padding included, of a 24-bit depth texture straight from a stored depth
 * buffer stored_w wide, which is as large or larger; its stencil byte is 0. depth NULL: every pixel is
 * flat (a float32's bits). false: too small for it (or no memory), and nothing is written */
bool sgx544_tex_encode_depth(uint8_t *dst, unsigned w, unsigned h, const uint32_t *depth,
                             unsigned stored_w, uint32_t flat);

/* the same texel by texel, as it was first written: what the block encoder is tested against, and
 * in its place with SGX_TEX_ENCODE_REF=1 */
void sgx544_tex_encode_box_ref(const struct sgx544_tex_fmt *f, unsigned w, unsigned h, uint8_t *dst,
                               const uint8_t *src, size_t src_stride, unsigned x0, unsigned y0,
                               unsigned x1, unsigned y1);

/* and back, from the level's memory into the linear copy */
void sgx544_tex_decode_box(const struct sgx544_tex_fmt *f, unsigned w, unsigned h, uint8_t *dst,
                           size_t dst_stride, const uint8_t *src, unsigned x0, unsigned y0,
                           unsigned x1, unsigned y1);
void sgx544_tex_decode_level(const struct sgx544_tex_fmt *f, unsigned w0, unsigned h0, unsigned level,
                             uint8_t *dst, size_t dst_stride, const uint8_t *src, unsigned x0,
                             unsigned y0, unsigned x1, unsigned y1);

/* ---- 3D textures ---- */

/* No volume layout is known, so a 3D texture is a 2D one of its levels' slices (struct
 * sgx_slices), or several where one has no room (its pages). The grid that pads to the fewest texels;
 * false if none fits the sampler's size */
bool sgx544_tex_slice_grid(unsigned w, unsigned h, unsigned d, unsigned levels, struct sgx_slices *s);
/* a page's size, its bytes (the pages' stride) and those of all pages */
unsigned sgx544_tex_slices_w(const struct sgx_slices *s);
unsigned sgx544_tex_slices_h(const struct sgx_slices *s);
size_t sgx544_tex_slices_page_bytes(const struct sgx544_tex_fmt *f, const struct sgx_slices *s);
size_t sgx544_tex_slices_bytes(const struct sgx544_tex_fmt *f, const struct sgx_slices *s);
/* copy the box x0..x1, y0..y1 of level's slice z from its rows (src) into its tile, and what of it is at an
 * edge into the gutter at the opposite one */
void sgx544_tex_encode_slice(const struct sgx544_tex_fmt *f, const struct sgx_slices *s, unsigned level,
                             unsigned z, uint8_t *dst, const uint8_t *src, size_t src_stride, unsigned x0,
                             unsigned y0, unsigned x1, unsigned y1);
/* a sampler's wraps and filters for the pixel program, over a view's levels (s's grid is kept); false for a wrap it does
 * not do (the mirrored clamps). A border is the edge's texel */
bool sgx544_tex_slice_state(const struct pipe_sampler_state *ss, unsigned first, unsigned last,
                            struct sgx_slices *s);
/* the words of the 2D texture at base (after sgx544_tex_slice_state), for a program that wraps the coordinates itself */
bool sgx544_tex_slice_words(const struct sgx544_tex_fmt *f, const struct sgx_slices *s,
                            uint32_t base, uint32_t t[4]);

/* ---- the texture words ---- */

/* T0 */
#define SGX544_T0_WRAP_T_MASK            GENMASK(5, 3)
#define SGX544_T0_WRAP_S_MASK            GENMASK(8, 6)
#define SGX544_T0_WRAP_VAL_REPEAT        0u
#define SGX544_T0_WRAP_VAL_MIRROR        1u
#define SGX544_T0_WRAP_VAL_CLAMP         2u
#define SGX544_T0_MIP_LINEAR_SHIFT       9
#define SGX544_T0_MIP_LINEAR_FLAG        BIT(SGX544_T0_MIP_LINEAR_SHIFT)
#define SGX544_T0_MIN_LINEAR_SHIFT       10
#define SGX544_T0_MIN_LINEAR_FLAG        BIT(SGX544_T0_MIN_LINEAR_SHIFT)
#define SGX544_T0_MAG_LINEAR_SHIFT       12
#define SGX544_T0_MAG_LINEAR_FLAG        BIT(SGX544_T0_MAG_LINEAR_SHIFT)
/* the last level read, counted from T1's (mesa/tests/sgx_lodfield.c, on the tablet: 1 to 7 of an
 * eight-level chain, LINEAR and NEAREST mip filters, 2D and cube; 0 is level 0 alone), or no
 * mipmaps. The levels' places are the whole chain's all the same: they follow from the size */
#define SGX544_T0_LAST_LEVEL_MASK        GENMASK(20, 17)
#define SGX544_T0_LAST_LEVEL_VAL_MAX     12u /* 4096 texels' 1 x 1, and what a whole chain has */
#define SGX544_T0_LAST_LEVEL_VAL_NO_MIPS 15u
/* the level of detail's bias, (this - 63) / 8: 0 down to -7.875 (sgx_lodfield) */
#define SGX544_T0_LOD_BIAS_MASK          GENMASK(26, 21)
#define SGX544_T0_LOD_BIAS_VAL_NONE      63u
#define SGX544_T0_ETC1_SHIFT             31
#define SGX544_T0_ETC1_FLAG              BIT(SGX544_T0_ETC1_SHIFT)

/* T1: the level's real size less one, whatever its padding */
#define SGX544_T1_HEIGHT_MASK            GENMASK(11, 0)
#define SGX544_T1_WIDTH_MASK             GENMASK(23, 12)
#define SGX544_T1_FORMAT_MASK            GENMASK(28, 24)
#define SGX544_T1_LAYOUT_MASK            GENMASK(31, 29)
#define SGX544_T1_LAYOUT_VAL_2D          0u /* twiddled, 2D (NPOT included) */
#define SGX544_T1_LAYOUT_VAL_CUBE        2u /* a cube map: T2 is face 0's base (round 47) */
#define SGX544_T1_SIZE_MAX               4096u /* 12 bits of size less one */

/* A render target's or a shared/imported buffer's own linear memory, sampled where it lies
 * (sgx_tri544 rtsample, 2026-12-16, CONFIRMED on the SGX544: layout 3 and layout 6 both read
 * a rendered image exactly; the twiddled layout 0 does not). T1 layout 3 is linear rows, the
 * pitch derived from the width rounded up to 8 texels (SGX544_LINEAR_PITCH_ROUND_TEXELS);
 * layout 6 is strided, the pitch in T0 as (pitch - 1), its low 3 bits in b9-11 and the rest
 * in b17-26. NEAREST and CLAMP were confirmed there; LINEAR and the shared-buffer path are
 * probed by sgx_tri544 dmabuf. */
#define SGX544_T1_LAYOUT_VAL_LINEAR   3u
#define SGX544_T1_LAYOUT_VAL_STRIDED  6u
#define SGX544_T0_PITCH_LOW_MASK      GENMASK(11, 9)
#define SGX544_T0_PITCH_REST_MASK     GENMASK(26, 17)
#define SGX544_T0_PITCH_LOW_BITS         3u
#define SGX544_LINEAR_PITCH_ROUND_TEXELS     8u
/* layout 6's pitch field: 3 bits in b9-11 and 10 in b17-26, pitch - 1 */
#define SGX544_STRIDED_PITCH_BITS            13u
#define SGX544_STRIDED_PITCH_MAX_TEXELS      (1u << SGX544_STRIDED_PITCH_BITS)
#define SGX544_LAYOUT_OVERRIDE_OFF             (-1)

/* The swizzle a sampler view's texel gets, as the 12-bit view-swizzle code the driver's
 * shaders use (0x8000 | r | g<<3 | b<<6 | a<<9), or false for XYZW.  An X8 color format
 * (4 bytes, no alpha, channel 3 void) reads its X byte as alpha, which GL reads as 1: the
 * X byte is replaced by PIPE_SWIZZLE_1. */
/* a stack of layers: a 2D array, or a 1D one, which is the 2D array a texel high it is sampled as
 * (nir_lower_tex's lower_1d): its layers at sgx_tex544_layer_stride, each a 2D level chain */
static inline bool
sgx544_tex_is_array(enum pipe_texture_target target)
{
   return target == PIPE_TEXTURE_2D_ARRAY || target == PIPE_TEXTURE_1D_ARRAY;
}

/* a target held and sampled as a 2D texture: a rectangle, or a 1D one, which is a texel high */
static inline bool
sgx544_tex_is_2d(enum pipe_texture_target target)
{
   return target == PIPE_TEXTURE_2D || target == PIPE_TEXTURE_RECT || target == PIPE_TEXTURE_1D;
}

bool sgx544_tex_view_swizzle(enum pipe_format format, const uint8_t swz[4], uint16_t *out);

/* a PIPE_TEX_WRAP_* as the sampler has it, for a program that wraps the coordinate itself
 * (SGX_SLICE_WRAP_*); false for the wraps the sampler has no word for */
bool sgx544_tex_wrap(unsigned wrap, unsigned *out);

/* T3 */
#define SGX544_T3_B13_SHIFT              13 /* set in every scene seen */
#define SGX544_T3_B13_FLAG               BIT(SGX544_T3_B13_SHIFT)
#define SGX544_T3_SELECT_MASK            GENMASK(30, 28)

#define SGX544_TEX_WORDS                 4u /* T0, T1, T2 (the base), T3: DOUTT's order */
#define SGX544_TEX_SIZE_WORD             1u /* T1's: its first level's size */
#define SGX544_TEX_BASE_WORD             2u /* T2's place among them: the texture's base address */
/* the least alignment a level of a mipmap is addressed with as a texture of its own. A GUESS: the
 * stock driver gives a texture no base off its own start, and no test has read such a level yet */
#define SGX544_TEX_LEVEL_ALIGN           4u

/* What a sampler asks of a texture: the words need these and the level size. */
struct sgx544_tex_state {
   uint8_t wrap_s, wrap_t; /* enum pipe_tex_wrap */
   uint8_t min_linear, mag_linear, mip_filter; /* enum pipe_tex_filter, enum pipe_tex_mipfilter */
   bool mipmapped; /* the view has more than one level */
   uint8_t last;   /* a mipmapped one's last level, counted from w x h's; 0: the whole chain */
   bool cube;      /* a cube map: T1's layout 2 */
};

/* T0, T1, T3 of the level w x h in format f, its memory at base: false if
 * the size or the state has no word (a border color, a size past T1's
 * 12 bits). */
bool sgx544_tex_words_raw(const struct sgx544_tex_fmt *f, unsigned w, unsigned h,
                          const struct sgx544_tex_state *s, uint32_t base,
                          uint32_t t[SGX544_TEX_WORDS]);

/* The same from gallium's state: the view's first level, its levels and the
 * sampler. base is the device address of the view's first level. */
/* How an ES 3.0 context's cube (st's seamless_cube_map) is filtered seamless on the SGX544:
 * SGX_SEAMLESS=0 within each face (CLAMP_TO_EDGE, as before); 1 in the program
 * (sgx_program.c lower_seamless_cube544, from the TPU's CLAMP_TO_EDGE samples); 2 (the default
 * since gl7g, 2026-12-29) by the TPU itself where it can, a power-of-two cube minified and
 * magnified LINEAR sampled with REPEAT wraps, whose LINEAR taps past a face's edge read the face
 * across it (the emulator's model of the tablet, sgx544_tex.c seam_texel); the rest in the
 * program (a NEAREST tap at a face's edge wraps to the far side under REPEAT, and an NPOT level's
 * LINEAR taps are read wrongly). The two give the same dEQP results case by case over 384
 * GLES3 and 227 GLES2 cube cases on the emulator and the S4, and the same counts on the A31 and
 * the Fire's samples (the `gl7g` build), where a LINEAR textureCube read in the program took
 * ~10x the TPU's time on the S4 (c1-tex_cube 42.4 ms against 4.0 for 8 blended 512 x 512 draws;
 * a 2D read 1.8) */
#define SGX544_SEAMLESS_VAL_OFF     0u
#define SGX544_SEAMLESS_VAL_PROGRAM 1u
#define SGX544_SEAMLESS_VAL_TPU     2u
unsigned sgx544_seamless_mode(void);
/* whether a seamless cube, from first_level, is sampled so by the TPU's REPEAT wraps (SGX544_SEAMLESS_VAL_TPU) */
bool sgx544_seamless_tpu(const struct pipe_resource *prsc, unsigned first_level,
                         const struct pipe_sampler_state *ss);

/* Whether the words hold a sampler's MAX_LOD for this view: no clamp below the view's last level, or one
 * on a 2D texture (a cube's seamless filter picks its levels in the program) that leaves whole levels:
 * any with a NEAREST mip filter, a whole number with a LINEAR one */
bool sgx544_tex_max_lod_fits(const struct pipe_sampler_view *view, const struct pipe_sampler_state *ss);
/* whether the sampler reads the view as one of several levels: false, a cube's faces then lie a level
 * apart (sgx_tex544_cube0) */
bool sgx544_tex_reads_mips(const struct pipe_sampler_view *view, const struct pipe_sampler_state *ss);

bool sgx544_tex_words(const struct pipe_sampler_view *view, const struct pipe_sampler_state *ss,
                      uint32_t base, uint32_t t[SGX544_TEX_WORDS]);
/* the same for a copy of the texture, decoded with half (sgx544_tex_copy_half) */
bool sgx544_tex_copy_words(const struct pipe_sampler_view *view, const struct pipe_sampler_state *ss,
                           bool half, uint32_t base, uint32_t t[SGX544_TEX_WORDS]);

/* The levels of a mipmap the sampler wraps wrongly, for the program to read one at a time (struct
 * sgx_level_reads); false, and 0 levels, for a view and sampler it reads right by itself.
 * Measured (dEQP-GLES3 texture.filtering 2d and 2d_array combinations, 2026-12-20): with REPEAT on
 * an axis whose size is no power of two, a mipmap's LINEAR filter takes the last texel again in
 * place of the first one past the edge, at every level. The same size without mipmaps wraps right
 * (sgx_tri544's 17x13 images), so each level is read as a texture of its own. (Those images had one
 * filter both ways, the failing reads a NEAREST one to magnify: that the mipmap and not the two
 * filters is what matters is a guess.) */
bool sgx544_tex_level_reads(const struct pipe_sampler_view *view, const struct pipe_sampler_state *ss,
                            struct sgx_level_reads *r);

/* Whether a view and sampler need the program's filter along a repeated or mirrored NPOT axis
 * (struct sgx_npot_wrap, sgx_compiler.h), and what it is, but its LOD words: a 2D
 * texture (not an array, a cube, a rectangle or a depth one), an axis whose size is no power of two
 * with REPEAT or MIRRORED_REPEAT, and a LINEAR filter either way; in the program's form form
 * (SGX_NPOT_WRAP_FORM_*, 0 none). Or, past FULL, a mipmap whose LOD the program works out
 * (lod_fix, as lod_mode says: SGX_NPOT_LOD_*). */
bool sgx544_tex_npot_wrap(const struct pipe_sampler_view *view, const struct pipe_sampler_state *ss,
                          unsigned form, unsigned lod_mode, struct sgx_npot_wrap *w);

/* The words a render's background load samples its own target with (sgx_frame544.h
 * sgx544_load_program): the w x h image of format at va, rows pitch texels apart, nearest and
 * clamped, read where it lies in layout 3 (pitch the width rounded up to 8) or 6 (any other
 * pitch). False for a format the SGX544 doesn't sample. */
bool sgx544_tex_target_words(enum pipe_format format, unsigned w, unsigned h, uint32_t va,
                             unsigned pitch, uint32_t t[SGX544_TEX_WORDS]);

/* the words of a level of a render target's or shared buffer's linear memory, from
 * sgx544_tex_words' (filtering as the sampler says, as far as the layout allows): layout,
 * and for the strided one the pitch (in texels) */
void sgx544_tex_set_layout(uint32_t t[SGX544_TEX_WORDS], unsigned layout, unsigned pitch);

/* The layout and pitch a linear 2D surface is sampled with: layout 3 when the pitch is the
 * width rounded up to SGX544_LINEAR_PITCH_ROUND_TEXELS, else layout 6 carrying the pitch.
 * False when the pitch can't be read that way (not a multiple of the round, below the
 * width, or past T0's SGX544_STRIDED_PITCH_BITS). */
bool sgx544_tex_linear_layout(unsigned w, unsigned pitch, unsigned *layout);

struct sgx_context;
/* the buffer of a texture that its words name: its own (bo), the twiddled copy (shadow544) or the
 * level-0 cube copy (cube0); sgx544_unit_words puts it in ctx->read544 */
enum sgx544_read {
   SGX544_READ_BO = 0,
   SGX544_READ_COPY,
   SGX544_READ_CUBE0,
};
/* a view's level count past one, for the one-level checks (sgx_draw544.c view_level) */
#define SGX544_VIEW_LEVELS (~0u)
/* the bytes of a texel whose mipmap levels are rows a level may be sampled in */
#define SGX544_LEVEL_ROWS_BYTES 4u
/* whether each level of a 2D render target is rows of its own (sgx_resource_target) that a view of
 * that level alone may sample where they lie, and that a render into the next level may read: a
 * glGenerateMipmap on the GPU (sgx_state.c sgx_blit_gpu) */
bool sgx544_level_rows(const struct pipe_resource *p);
/* whether the draw reads view through its texture's decoded copy (sgx544_tex_copy_half), not the
 * target's rows where they lie */
bool sgx544_view_half(const struct sgx_context *ctx, const struct pipe_sampler_view *view,
                      const struct pipe_sampler_state *ss);
/* the words of the texture and sampler bound to a unit of the context (sgx_draw544.c), or false
 * with the reason in *why */
bool sgx544_unit_words(struct sgx_context *ctx, unsigned unit, uint32_t t[SGX544_TEX_WORDS],
                       const char **why);
/* ... of a stage's unit: the fragment units or the vertex program's (vertex texture fetch) */
bool sgx544_stage_unit_words(struct sgx_context *ctx, mesa_shader_stage stage, unsigned unit,
                             uint32_t t[SGX544_TEX_WORDS], const char **why);

#endif
