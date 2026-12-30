/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

#ifndef SGX_TEXTURE_H
#define SGX_TEXTURE_H

#include <stdbool.h>
#include <stdint.h>

#include "pipe/p_state.h"

struct sgx_context;
struct sgx_resource;

/* T1 format code for a sampled gallium format, or 0 (docs/TEX.md section 1) */
unsigned sgx_tex_format(enum pipe_format format);
unsigned sgx_tex_bpp(enum pipe_format format);
unsigned sgx_tex_plane_format(const struct pipe_resource *prsc);
bool sgx_tex_bgra(enum pipe_format format);
bool sgx_tex_rb_swap(const struct pipe_resource *prsc);
bool sgx_tex_depth(enum pipe_format format);
unsigned sgx_tex_raw32(enum pipe_format format);
unsigned sgx_tex_planes(const struct pipe_resource *prsc);
/* whether a layer is rendered into through a 2D stand-in (sgx_resource.vol_rt): a volume's, and on the
 * SGX544, whose 3D textures and 2D arrays are in the sampler's order, those, and the R8 and RG8 cube maps,
 * whose faces hold their own bytes and not a target's BGRA8888 (sgx544_tex_rt8) */
bool sgx_tex_layer_rt(const struct pipe_resource *prsc);
bool sgx_tex_half_pairs(enum pipe_format format);
bool sgx_tex_word32(enum pipe_format format);
bool sgx_tex_word_chain(const struct pipe_resource *prsc);
bool sgx_tex_zls_shape(const struct pipe_resource *prsc);
bool sgx_tex_zls_fits(const struct pipe_resource *prsc);
bool sgx_tex_f32_conv(enum pipe_format format);
bool sgx_tex_int_conv(enum pipe_format format);
bool sgx_tex_float_planes(enum pipe_format format);
bool sgx_tex_snorm(enum pipe_format format);
bool sgx_tex_unorm_planes(enum pipe_format format);
unsigned sgx_tex_dev_last(const struct pipe_resource *prsc);
bool sgx_tex_volume(const struct pipe_resource *prsc);
bool sgx_tex_twiddled(const struct pipe_resource *prsc, unsigned w, unsigned h);
/* a 2D texture the SGX544 samples, laid out as sgx_tex544.h says */
bool sgx_tex544_layout(const struct pipe_resource *prsc);
/* the bytes from one layer (or cube face) of such a texture to the next */
size_t sgx_tex544_layer_stride(const struct pipe_resource *prsc);
size_t sgx_tex544_plane_stride(const struct pipe_resource *prsc);
/* a 3D texture the SGX544 samples as a 2D one of its slices: its grid (sgx_tex544.h) */
struct sgx_slices;
bool sgx_tex544_slices(const struct pipe_resource *prsc, struct sgx_slices *s);

/* a 2D texture the SGX544 samples from a twiddled copy of its CPU data, because it is
 * also a render target (its own copy is laid out for the PBE) */
bool sgx_tex544_shadowed(const struct pipe_resource *prsc);
struct sgx_resource;
/* that copy's device address, made or brought up to date; 0, with a reason in *why */
uint32_t sgx_tex544_shadow(struct sgx_context *ctx, struct sgx_resource *res, bool half,
                           const char **why);
/* a shared/imported linear buffer's twiddled sampled copy, made from its mapped
 * dma-buf (through the transfer map: waits for the GPU and its dma-buf fences) */
uint32_t sgx_tex544_shared_shadow(struct sgx_context *ctx, struct sgx_resource *res,
                                  const char **why);
/* a cube map with levels, sampled without mipmapping: its level-0 faces alone (SGX544) */
uint32_t sgx_tex544_cube0(struct sgx_context *ctx, struct sgx_resource *res, unsigned first, unsigned last, bool half,
                          const char **why);
struct sgx_screen;
/* res->bo made safe to write though renders read it (copy_writable): true if it is now another
 * buffer, whose contents are not the texture's yet */
bool sgx_tex544_bo_writable(struct sgx_context *ctx, struct sgx_resource *res);
/* a texture's own buffer, made now from the CPU copy if it was left out (not with SGX_DEBUG=nolazyrows);
 * false without memory. Not with screen->lock held */
bool sgx_tex544_rows_need(struct sgx_screen *screen, struct sgx_resource *res);
/* a shadowed texture's own buffer is used by a render or a sampler (SGX_DEBUG=stats) */
void sgx_tex544_rows_used(struct sgx_resource *res);
/* the sampled copies queued renders read after newer ones replaced them: those idle for long
 * go, or all (at teardown). Called with the screen's lock held */
void sgx_tex544_retired_reap(struct sgx_screen *screen, bool all);
void sgx_tex_set_tail(struct sgx_resource *res, unsigned l);

/* a buffer texture's format (GL_ARB_texture_buffer_object): a plain one of
 * 8-, 16- or 32-bit channels that the shader unpacks from the texel's words
 * (sgx_program.c lower_tbo); and a buffer texture's size limit in texels */
bool sgx_tbo_format(enum pipe_format format);
#define SGX_TBO_MAX_TEXELS (1u << 27)
/* the SGX544's: its buffer textures are device copies, made whole (sgx_buffer_vbo), and a buffer the size
 * 2^27 texels make is past the A31's 256 MiB of CMA (arb_texture_buffer_object max-size: CREATE_BO
 * -ENOMEM, the draw dropped). 2^22 texels of the largest format (16 bytes) is 64 MiB; GL asks 65536 */
#define SGX544_TBO_MAX_TEXELS (1u << 22)

/* the device layout of a texture: size in bytes, and each level and face's
 * offset */
size_t sgx_tex_size(const struct pipe_resource *prsc);
size_t sgx_tex_plane_stride(const struct pipe_resource *prsc);
size_t sgx_tex_offset(const struct pipe_resource *prsc, unsigned level,
                      unsigned layer);

/* lay a level out in device memory from the resource's linear CPU copy */
/* SGX_DEBUG=fprint: refresh the content hash of the sampled device copy
 * (res->bo, or cube0 for its copy) after a CPU write, or mark it GPU-written
 * / imported */
void sgx_tex_update_fprint(struct sgx_resource *res);
void sgx_tex_update_cube0_fprint(struct sgx_resource *res, size_t bytes);
/* a CPU copy/blit from a GPU-written or imported source keeps the marker */
void sgx_tex_fprint_inherit(struct sgx_resource *dst, const struct sgx_resource *src);
void sgx_tex_encode_level(struct sgx_resource *res, unsigned level);
void sgx_tex_encode_box(struct sgx_resource *res, unsigned level,
                        unsigned layer, unsigned x0, unsigned y0, unsigned x1,
                        unsigned y1);
/* or straight from the application's rows (sgx_texture_subdata) */
bool sgx_tex_direct_ok(const struct sgx_resource *res, unsigned level,
                       const struct pipe_box *box);
void sgx_tex_encode_rows(struct sgx_resource *res, unsigned level,
                         const void *src, size_t stride, unsigned x0,
                         unsigned y0, unsigned x1, unsigned y1);
/* and back, after the GPU rendered into a level (or a direct write) */
void sgx_tex_decode_level(struct sgx_resource *res, unsigned level);
void sgx_tex_decode_box(struct sgx_resource *res, unsigned level,
                        unsigned layer, unsigned x0, unsigned y0, unsigned x1,
                        unsigned y1);

/* a cube map's six level-0 faces alone (res->cube0), and whether a sampler
 * reads that copy: no mipmapping on a cube map that has levels */
size_t sgx_tex_cube0_size(const struct pipe_resource *prsc);
bool sgx_tex_flat_chain(const struct pipe_resource *prsc);
bool sgx_tex_npot_cube(const struct pipe_resource *prsc);
unsigned sgx_tex_target_pitch(const struct pipe_resource *prsc, unsigned w, unsigned h);
unsigned sgx_tex_row_align(const struct pipe_screen *pscreen);
unsigned sgx_tex_row_pitch(const struct pipe_resource *prsc, unsigned w,
                           unsigned h);
bool sgx_tex_level_select(const struct pipe_sampler_view *view,
                          const struct pipe_sampler_state *sampler);
uint32_t sgx_tex_level_word(const struct pipe_sampler_view *view,
                            const struct pipe_sampler_state *sampler,
                            unsigned w, bool near);
void sgx_tex_encode_cube0(struct sgx_resource *res, unsigned level);
bool sgx_tex_uses_cube0(const struct pipe_sampler_view *view,
                        const struct pipe_sampler_state *sampler);
unsigned sgx_tex_cube0_level(const struct pipe_sampler_view *view);

/* T3's volume depth - 1 (TEX.md section 14), which a sample's own T3 keeps */
#define SGX_TEX_T3_DEPTH 0x7ffu

bool sgx_tex_srgb_taps(const struct pipe_sampler_view *view,
                       const struct pipe_sampler_state *ss);
bool sgx_tex_srgb_levels(const struct pipe_sampler_view *view,
                         const struct pipe_sampler_state *ss);
/* An sRGB texture's decoded copy (res->srgb16): two planes of unorm16
 * pairs, R and G then B and A, each laid out as the texture is.  A 16-bit
 * norm texture's copy the same, its own texels (sgx_tex_n16_planes), laid
 * out as an RGBA8 texture of its shape */
bool sgx_tex_srgb16(const struct pipe_sampler_view *view,
                    const struct pipe_sampler_state *ss);
unsigned sgx_tex_n16_planes(enum pipe_format format);
unsigned sgx_tex_s16_planes(const struct pipe_resource *prsc);
size_t sgx_tex_srgb16_stride(const struct pipe_resource *prsc);
void sgx_tex_encode_srgb16(struct sgx_resource *res);
/* the four DOUTT words for a view and sampler (docs/STATE.md section 5);
 * near: the program filters every sample of the unit (srgb_near); s16:
 * plane 0 of the decoded copy (sgx_tex_srgb16) */
void sgx_tex_words(const struct pipe_sampler_view *view,
                   const struct pipe_sampler_state *sampler, uint32_t t[4],
                   bool near, bool s16);

#endif
