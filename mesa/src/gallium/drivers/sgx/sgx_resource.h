/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

#ifndef SGX_RESOURCE_H
#define SGX_RESOURCE_H

#include "pipe/p_state.h"

#include "sgxws.h"

struct sgx_context;
struct sgx_screen;

/* a box of one layer of a level */
struct sgx_tex_box {
   uint16_t level, layer, x0, y0, x1, y1;
};

/* A spare device copy of a texture: it lacks what was written since it was
 * current, the dirty boxes or everything (SGX_ALT_ALL) */
struct sgx_tex_copy {
   struct sgxws_bo bo;
   uint32_t use_seq;
   unsigned n_dirty;
   struct sgx_tex_box dirty[32];
};

#define SGX_TEX_SPARES_MAX 15

struct sgx_vbo_entry;

/* A sampled copy (shadow544, cube0) that a newer one replaced while queued renders could still
 * read it: copy_writable (sgx_texture.c) */
struct sgx_tex544_retired {
   struct sgxws_bo bo;
   uint32_t bytes;
   uint32_t seq;         /* the last kick that samples it */
   uint32_t retired_seq; /* the kick being recorded when it was replaced */
};

/* A clear of all of a render target held back (sgx_draw.c, lazy clears):
 * the next render into it starts with it, or it is a render of its own
 * before anything else reads the target or its depth/stencil buffer. */
struct sgx_lazy_clear {
   struct sgx_resource *res, *zs; /* zs: cleared with it, all of it */
   enum pipe_format cformat, zformat;
   uint16_t width, height; /* the framebuffer's */
   float rgba[4];          /* as sgxws_clear takes them */
   unsigned wmask;
   float depth;
   bool depth_on;
   int stencil; /* -1: not cleared */
};

struct sgx_resource {
   struct pipe_resource base;

   struct sgx_lazy_clear *lazy;      /* held for this render target */
   struct sgx_resource *lazy_owner;  /* the render target whose held clear
                                        clears this depth/stencil buffer */
   bool lazy_dead; /* destroyed, kept (doomed) for its held clear of a
                      depth/stencil buffer */

   /*
    * Buffers (vertex, index, constant) live in CPU memory: the draw path
    * reads them and copies what the GPU needs into the frame's rings.
    * Textures and render targets are device memory.
    */
   void *data;
   struct sgxws_bo bo;
   bool wrapped; /* resource_from_user_memory: an fbdev mapping */
   bool borrowed; /* bo is another's (sgx_zls_copy_gpu's view): not freed */
   bool shared;  /* imported or exported dma-buf: its frames name it
                    (sgxws_use_bo) */
   struct renderonly_scanout
      *scanout;     /* kmsro: its buffer on the display device */
   bool dumb_later; /* kmsro with a dumb-buffer display: made the display's
                       dumb buffer when a KMS handle is asked for */

   uint32_t uid, gen; /* buffers: an id never reused, and a count of writes
                         (vertex cache) */
   /* buffers (SGX_DEBUG=zerocopy): a device copy of data that draws DMA
    * from, made at the first draw that reads it, kept up to date by writes;
    * vbo_seq is the last kick that reads it */
   struct sgxws_bo vbo;
   uint32_t vbo_seq;
   /* bytes [vbo_rd_lo, vbo_rd_hi) of vbo: what the kicks up to vbo_seq may
    * read (sgx_buffer_vbo), which a synchronized write must not change */
   uint32_t vbo_rd_lo, vbo_rd_hi;
   /* vbo is this slab entry's (sgx_screen.vbo_slabs), not a BO of its own */
   struct sgx_vbo_entry *vbo_entry;
   /* write maps open (a stream uploader keeps its buffer mapped while it
    * writes more into it: sgx_buffer_vbo) */
   unsigned write_maps;
   /* buffers: bytes [dirty_lo, dirty_hi) the CPU wrote since the device copy
    * last took them: unmaps and explicit flushes add to it, and
    * sgx_buffer_vbo copies the part a draw reads (screen lock) */
   uint32_t dirty_lo, dirty_hi;
   uint64_t written_ns;     /* buffers: when last written */
   /* index buffers: a draw's index range and its smallest and largest index after the bias
    * (sgx_draw544.c index_bounds), kept while gen is as it was; read and written
    * with the screen's lock held */
   struct sgx_index_bounds {
      uint32_t gen, start, count;
      int bias;
      unsigned index_size;
      unsigned lo, hi;
      bool valid;
   } index_bounds;
   uint32_t stride;         /* bytes per row of level 0 */
   size_t level_offset[16]; /* each level in the linear CPU copy */
   bool texture;      /* data is the CPU copy of bo (texture heap, laid out by
                         sgx_texture.c) */
   /* SGX_DEBUG=fprint: the hash of the final device bytes the sampler reads
    * from bo / cube0, or a marker when the GPU or another device writes them */
   uint64_t content_fprint, cube0_fprint;
   uint32_t rendered; /* a texture's levels rendered into since data was last
                         brought up to date */
   uint32_t stale;    /* levels a direct write (sgx_texture_subdata) left
                         behind in data: the device copy has them */
   uint32_t pitch;    /* pixels per row of a render target (a multiple of 32) */
   /* An imported 8- or 16-bit plane (a video decoder's NV12 as R8 + GR88,
    * EGL_EXT_image_dma_buf_import): sampled where it is, strided, as L8 or
    * LA88 (plane_format), plane_offset bytes into the dma-buf; pitch is
    * then the row in 32-bit words.  0 for every other resource. */
   uint8_t plane_format;
   uint32_t plane_offset;

   /* A texture written while a render may still sample it: the write goes to
    * a spare copy, which takes over (the DDK's ghosting).  A frame that
    * updates one texture between draws needs a copy per update in flight,
    * so a texture has up to sgx_tex_spares_max spares (sgx_resource.c). */
   uint32_t use_seq; /* the last kick that samples bo */
   struct sgx_tex_copy *spare; /* SGX_TEX_SPARES_MAX, on the first spare */
   unsigned n_spares;

   /* A cube map with mip levels sampled without mipmapping: the TPU then
    * spaces the faces by level 0 alone, so it samples a copy of the six
    * level-0 faces laid out that way (docs/TEX.md: 0x1800 bytes for a 16x16
    * RGBA cube with 5 levels, 0x3000 with mipmapping).
    * level0_gen counts the writes to cube0_level, the level cube0 copies
    * (the view's base level: sgx_tex_cube0_level); cube0_gen is the one
    * cube0 has. */
   struct sgxws_bo cube0;
   bool rows544_used; /* SGX544: bo was rendered into or sampled (rows544_used_bytes) */
   uint32_t cube0_seq; /* SGX544: the last kick that sampled cube0 */
   /* SGX544: a texture that is also a render target keeps its legacy copy (bo),
    * and is sampled from this twiddled one (sgx_tex544_shadow), made again when
    * write_gen544 has moved on from shadow544_gen.  A shared/imported buffer
    * has no CPU copy: its twiddled sampled copy (sgx_tex544_shared_shadow) is
    * made here from the mapped BO when the linear layout can't serve the sampler. */
   struct sgxws_bo shadow544;
   bool shadow544_half, cube0_half; /* decoded from sRGB (sgx544_tex_copy_half) */
   uint32_t shadow544_gen, write_gen544;
   uint32_t shadow544_seq; /* the last kick that sampled shadow544 */
   /* SGX544: renders into bo (sgx_resource_target), and a shadow544 the GPU made from bo's rows
    * at that count (sgx_state.c sgx_tex544_gpu_shadow): sampled as it is, the CPU copy left behind;
    * shadow544_bytes: its size, for the GPU's rows that run past the chain */
   uint32_t render_gen544, shadow544_render_gen;
   bool shadow544_gpu;
   uint32_t shadow544_bytes;
   uint8_t sample544_path; /* the last SGX544 sampling path logged for this resource */
   uint32_t level0_gen, cube0_gen;
   unsigned cube0_level;
   unsigned cube0_last; /* SGX544: the last level cube0 holds, a chain from cube0_level (sgx_tex544_cube0) */

   /* A volume's slice isn't a 2D image the PBE can write: renders into one
    * of its layers go to this 2D texture of the same format, made the first
    * time a framebuffer attaches a layer (sgx_resource_vol_prepare). */
   struct pipe_resource *vol_rt;

   /* An sRGB texture's decoded copy (sgx_tex_srgb16), which the TPU filters
    * after the decode; a 16-bit norm one's texels as unorm16 / snorm16
    * pairs, which it filters where the F32 planes can't be.  Writes keep it current while srgb16_ok; one under a
    * render that may sample it clears srgb16_ok, and the next draw rebuilds
    * it.  targeted: ever a render target, so sampled the old way. */
   struct sgxws_bo srgb16;
   bool srgb16_ok, targeted;

   /* A mipmapped 2D texture's device chain runs to 1x1 (sgx_tex_dev_last);
    * its levels past tail_from are box-filtered from that level, so sampling
    * past GL_TEXTURE_MAX_LEVEL reads (a smaller copy of) the last level a
    * sampler view allows.  The CPU copy keeps those levels' own texels. */
   uint8_t tail_from;

   /* A depth/stencil buffer's contents between renders: the ZLS buffer its
    * renders store and load (sgxws_target), and the render size they were
    * last stored at (0: nothing stored yet, so nothing to load). */
   struct sgxws_bo zls;
   uint32_t zls_bytes, zls_w, zls_h;
   /* the samples its last store kept (1 or 4): the layout of the buffer, and
    * the count a load has to match (zls_target converts it, the PBE doesn't
    * resolve depth) */
   uint8_t zls_samples;
   /* the level and layer of a depth texture the ZLS buffer holds: the one
    * the framebuffer attaches (sgx_resource_zls_attach) */
   uint8_t zls_level;
   uint16_t zls_layer;
   /* a render stored into zls after the CPU copy (data) was last brought
    * up from it: a map reads it back first (sgx_transfer_map) */
   bool zls_stored;
   /* a depth texture's CPU copy brought up from zls by a map, which its
    * sampled copy doesn't have yet (sgx_resource_zls_for_sampling) */
   bool zls_unsampled;
   /* the sampled copy holds what zls does: a GPU copy wrote it (sgx_zls_copy_gpu), or on the SGX544
    * it was made straight from zls (SGX_DEPTH_COPY); the CPU copy may still be behind (zls_stored) */
   bool zls_sampled;
   /* the kick that stores into zls (use_seq is also that of one that only reads it) */
   uint32_t zls_seq;
   /* zls holds the texture's newest depth (a render stored it, or the CPU
    * copy was written into it), which a draw then samples in place
    * (sgx_resource_zls_direct); a write of the sampled copy alone clears it */
   bool zls_newest;
   /* a depth texture that fits the ZLS layout (sgx_tex_zls_fits) and that a
    * framebuffer has attached: its sampled copy is twiddled from then on.
    * Until then it is strided rows, the same bytes, which an upload writes
    * in one pass (sgx_resource_zls_attach) */
   bool zls_layout;
   /* tex_write has written the sampled copy */
   bool tex_written;
   /* its depth and stencil are undefined since the last render into it
    * (invalidate_resource): the next render loads neither, and the one being
    * recorded, if nothing more is drawn, doesn't store them */
   bool zls_invalid;
   /* it holds one depth and stencil 0, not in zls's memory (sgx_resource_zls_unflatten) */
   struct sgxws_zls_flat zls_flat;

   /* a window buffer's EGL_KHR_partial_update damage (sgx_damage_tiles), made at its
    * first set_damage_region: partial, only damage's tiles of a render into it may
    * change; false (or none), any tile */
   bool partial;
   struct sgxws_tile_mask *damage;

   /* A 16-bit unorm resource once bound as a color buffer: its texels from
    * then on, at 8 bits (RGBA8 or RGBX8, sgx_resource_rt8), rendered in
    * one pass where the F32 planes take a pass a channel.  Framebuffers,
    * views and blits use it in its place; maps carry texels across. */
   struct pipe_resource *rt8;
   /* A multisample texture (ARB_texture_multisample): its 4 samples a texel
    * are this 2D texture (array) twice as wide and high, sample s of texel
    * (x, y) at (2x + (s & 1), 2y + (s >> 1)), linear (SGX_RESOURCE_LINEAR).
    * A render into it is supersampled, every sample shaded (sgx_ss: no
    * unresolved 4x store is known, issue #696), views read it
    * (sgx_program.c lower_tex_ms) and a resolve filters it (sgx_state.c
    * ms_blit).  The resource itself has no memory. */
   struct pipe_resource *ms;
};

/* a texture kept linear at any size (a multisample texture's samples,
 * sgx_resource.ms) */
#define SGX_RESOURCE_LINEAR PIPE_RESOURCE_FLAG_DRV_PRIV

static inline struct sgx_resource *
sgx_resource(struct pipe_resource *p)
{
   return (struct sgx_resource *)p;
}

/* what the TPU can sample: a texture in the texture heap, or a 32-bit
 * render target read in place as a strided texture (TEX.md sections 3, 11) */
static inline bool
sgx_resource_sampleable(const struct sgx_resource *res)
{
   if (res->texture)
      return true;
   return res->bo.va && res->pitch && res->base.last_level == 0 &&
          (res->plane_format ||
           res->base.format == PIPE_FORMAT_B8G8R8A8_UNORM ||
           res->base.format == PIPE_FORMAT_B8G8R8X8_UNORM ||
           res->base.format == PIPE_FORMAT_R8G8B8A8_UNORM ||
           res->base.format == PIPE_FORMAT_R8G8B8X8_UNORM);
}

#define SGX_ALT_ALL (~0u)

struct sgx_transfer {
   struct pipe_transfer base;
   void *ptr; /* a map of a resource with an rt8: its texels */
};

void sgx_resource_screen_init(struct sgx_screen *screen);
void sgx_resource_screen_fini(struct sgx_screen *screen);
/* with the screen lock held: a buffer's device copy, made if need be */
bool sgx_buffer_vbo(struct sgx_context *ctx, struct sgx_resource *res,
                    uint32_t off, uint32_t size);
void sgx_resource_context_init(struct sgx_context *ctx);

/* the target a render into this level and layer of the resource writes; with
 * the screen lock held */
void sgx_resource_target_mark(struct sgx_resource *res);
bool sgx_resource_target(struct sgx_screen *screen, struct sgx_resource *res,
                         unsigned level, unsigned layer,
                         struct sgxws_target *t);

/* A layer of a volume as a color buffer (TEX.md section 14), without the
 * screen lock: vol_prepare makes the volume's 2D stand-in hold the layer and
 * makes it the context's vol_target; vol_store ends the render into the
 * stand-in and writes it back into the layer, if anything was rendered. */
void sgx_resource_vol_prepare(struct sgx_context *ctx,
                              struct pipe_resource *prsc, unsigned level,
                              unsigned layer);
void sgx_resource_vol_store(struct sgx_context *ctx);

/* the ZLS buffer laid out from one sample count to another (1 <-> 4), with
 * the buffer idle; a render at the new count then loads what was stored */
void sgx_resource_zls_unflatten(struct sgx_resource *res);
bool sgx_resource_zls_recount(struct sgx_resource *res, unsigned from,
                              unsigned to, uint32_t w, uint32_t h);

/* a depth texture's level and layer the framebuffer attaches: the ZLS buffer
 * holding another goes into the texture first, and then holds this one;
 * without the screen lock (set_framebuffer_state) */
void sgx_resource_zls_attach(struct sgx_context *ctx,
                             struct sgx_resource *res, unsigned level,
                             unsigned layer);

/* before a draw samples res: a depth texture's stored depth (ZLS) into its
 * sampled copy */
bool sgx_resource_zls_direct(const struct sgx_resource *res);
uint32_t sgx_resource_tex_va(const struct sgx_resource *res);
bool sgx_zls_copy_gpu(struct sgx_context *ctx, struct sgx_resource *res);
void sgx_resource_zls_for_sampling(struct sgx_context *ctx,
                                   struct sgx_resource *res);

/* SGX_DEPTH_RAW, a probe: the ZLS buffer of a depth texture as the linear 8888 image it is, for a
 * program that works the address of a pixel's depth out itself. A block of 32 x 32 pixels is 1024
 * words in a row, so the image is 1024, 2048 or 4096 texels wide (SGX_DEPTH_RAW's value). False with the
 * switch off, or for a texture that has no such buffer. */
struct sgx_zls_image {
   uint32_t va;
   unsigned w, h; /* texels; the rows follow each other without a gap */
};
bool sgx_resource_zls_image(const struct sgx_resource *res, struct sgx_zls_image *img);

/* whether the depth res holds is newest in its ZLS buffer, and its image can be read: *d but for the
 * wraps, *va; *flat: it is one value all over, at *va. The render that stores it is submitted. */
bool sgx_resource_depth_inplace(struct sgx_context *ctx, struct sgx_resource *res,
                                struct sgx_depth_inplace *d, uint32_t *va, bool *flat);
/* SGX_DEPTH_PCF: a LINEAR depth texture is filtered, a compared one as four compares (sgx_program.c
 * lower_depth_taps). Its values: */
#define SGX_DEPTH_PCF_VAL_OFF    0u /* the nearest texel */
#define SGX_DEPTH_PCF_VAL_TAPS   1u /* four taps, each worked out and read as a sample of its own */
#define SGX_DEPTH_PCF_VAL_SHARED 2u /* the four taps' texels worked out together, two a side, and a unit read
                                     * in place reads its words at addresses made from them */
bool sgx_depth_taps_on(void);
#define SGX_DEPTH_PCF_VAL_DEFAULT SGX_DEPTH_PCF_VAL_SHARED /* SGX_DEPTH_PCF unset */
unsigned sgx_depth_taps_mode(void); /* SGX_DEPTH_PCF_VAL_*; any other value is TAPS */

/* before the CPU reads res's texels in place: what renders wrote, there */
void sgx_resource_cpu_current(struct sgx_context *ctx, struct sgx_resource *res);

/* brings res->cube0 up to date with a level (sgx_tex_words samples it) */
bool sgx_resource_cube0(struct sgx_context *ctx, struct sgx_resource *res,
                        unsigned level);
bool sgx_resource_srgb16(struct sgx_context *ctx, struct sgx_resource *res);

void sgx_resource_tail(struct sgx_context *ctx, struct sgx_resource *res,
                       unsigned first, unsigned last, bool mips);

/* a multisample texture's format (sgx_resource.ms): a color format of a
 * word or less a texel that renders in one pass and that the TPU samples as
 * it is stored, not integer (no 4x integer targets) */
bool sgx_ms_texture_format(const struct sgx_screen *screen, enum pipe_format format);
/* t is a multisample texture (ARB_texture_multisample): 4 samples, made by
 * st as a texture (TEXTURING_MORE_LIKELY: renderbuffers aren't), in a
 * format above.  Its samples live in sgx_resource.ms */
bool sgx_ms_texture(const struct pipe_resource *t);
/* a 4x renderbuffer of a float format (EXT_color_buffer_float's: R16F, RG16F and R11F_G11F_B10F
 * must have every sample count, RGBA16F and the 32-bit ones may), which the SGX544 renders as F32
 * words or planes: the PBE's 4x resolve averages bytes, so its samples are a supersampled texture
 * too (sgx_resource.ms, rendered at one sample a pixel), resolved by a blit that averages each
 * pixel's four */
bool sgx_ms_float_rb_format(const struct sgx_screen *screen, enum pipe_format format);

/* the 8-bit format a 16-bit unorm one renders as (sgx_resource.rt8), or
 * PIPE_FORMAT_NONE */
enum pipe_format sgx_rt8_format(const struct sgx_screen *screen, enum pipe_format format);
/* res's rt8, made from its texels the first time (NULL: res keeps rendering
 * into its F32 planes: SGX_NO_RT8, shared, or out of memory) */
struct pipe_resource *sgx_resource_rt8(struct pipe_context *pctx,
                                       struct sgx_resource *res);

#endif
