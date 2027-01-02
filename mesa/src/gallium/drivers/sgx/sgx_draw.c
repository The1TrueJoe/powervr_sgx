/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * Draws and clears: gallium state in, sgxws objects out.  The vertices a
 * draw uses are gathered on the CPU (indices resolved, attributes converted
 * to the dwords the vertex program fetches) and copied into the frame's
 * ring; the hardware then draws them through its identity index list.
 */

#include "compiler/nir/nir.h"
#include "util/format/u_format.h"
#include "util/format_srgb.h"
#include "util/half_float.h"
#include "util/hash_table.h"
#include "util/list.h"
#include "util/os_time.h"
#include "util/u_framebuffer.h"
#include "util/u_inlines.h"
#include "util/u_math.h"
#include "util/u_memory.h"
#include "util/u_prim.h"
#include "util/u_prim_restart.h"

#include "sgx_compiler.h"
#include "sgx_context.h"
#include "sgx_core.h"
#include "sgx_fprint.h"
#include "sgx_csb.h"
#include "sgx_program.h"
#include "sgx_resource.h"
#include "sgx_screen.h"
#include "sgx_texture.h"

/* Gives back set j: the last set moves into its place. */
static void
rt_drop(struct sgx_context *ctx, unsigned j)
{
   unsigned last = --ctx->num_rts;

   if (ctx->rts[j]) {
      sgxws_rt_destroy(ctx->hw, ctx->rts[j]); /* waits for its renders */
      p_atomic_dec(&sgx_screen(ctx->base.screen)->rt_sets);
   }
   ctx->rts[j] = ctx->rts[last];
   ctx->rt_va[j] = ctx->rt_va[last];
   ctx->rt_w[j] = ctx->rt_w[last];
   ctx->rt_h[j] = ctx->rt_h[last];
   ctx->rt_samples[j] = ctx->rt_samples[last];
   ctx->rt_used[j] = ctx->rt_used[last];
}

/* The set used longest ago, other than set i. */
static unsigned
rt_oldest(const struct sgx_context *ctx, unsigned i)
{
   unsigned o = i ? 0 : 1;

   for (unsigned j = o + 1; j < ctx->num_rts; j++)
      if (j != i && ctx->rt_used[j] < ctx->rt_used[o])
         o = j;
   return o;
}

/* A target's TA/3D structures, one set per target address while there are
 * few: a target has one render in flight, so the back buffer and fb0 (the
 * swap's copy) need sets of their own to render one after the other without
 * waiting.  Past max_rts targets share by size, and a size none has
 * takes the place of the set used longest ago (never the frame being
 * recorded, which was taken last).  glamor asks for about 25 sizes (#36).
 * The kernel's limit on sets is per file, shared by the screen's contexts:
 * past SGX_MIN_RTS a context takes more only while the screen's contexts
 * could all still have SGX_MIN_RTS, and a set the kernel refuses anyway
 * gives back this context's oldest and tries again (never the newest, the
 * frame being recorded). */
static struct sgxws_rt *
get_rt(struct sgx_context *ctx, uint32_t w, uint32_t h, uint32_t va,
       unsigned samples)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   unsigned i, n = ctx->num_rts;
   bool full;

   if (ctx->stats.on) {
      uint32_t key = w << 16 | h;
      unsigned k;

      ctx->stats.rt_gets++;
      for (k = 0; k < ctx->stats.rt_nsizes; k++)
         if (ctx->stats.rt_sizes[k] == key)
            break;
      if (k == ctx->stats.rt_nsizes && k < SGX_STATS_RT_SIZES)
         ctx->stats.rt_sizes[ctx->stats.rt_nsizes++] = key;
   }
   for (i = 0; i < n; i++)
      if (ctx->rt_w[i] == w && ctx->rt_h[i] == h && ctx->rt_va[i] == va &&
          ctx->rt_samples[i] == samples)
         goto found;
   full = n == ctx->max_rts ||
          (n >= SGX_MIN_RTS &&
           p_atomic_read(&screen->rt_sets) +
                 SGX_MIN_RTS * p_atomic_read(&screen->rt_ctxs) >=
              SGX_FILE_RTS);
   if (full) {
      for (i = 0; i < n; i++)
         if (ctx->rt_w[i] == w && ctx->rt_h[i] == h &&
             ctx->rt_samples[i] == samples)
            goto found;
      i = 0;
      for (unsigned j = 1; j < n; j++)
         if (ctx->rt_used[j] < ctx->rt_used[i])
            i = j;
      sgxws_rt_destroy(ctx->hw, ctx->rts[i]); /* waits for its renders */
      p_atomic_dec(&screen->rt_sets);
      ctx->stats.rt_evicted++;
   } else {
      i = ctx->num_rts++;
   }
   ctx->stats.rt_made++;
   ctx->rts[i] = sgxws_rt_create_samples(ctx->hw, w, h, samples);
   ctx->rt_va[i] = va;
   ctx->rt_w[i] = w;
   ctx->rt_h[i] = h;
   ctx->rt_samples[i] = samples;
   /* (two: the other may be the frame being recorded) */
   while (!ctx->rts[i] && ctx->num_rts > 2) {
      unsigned j = rt_oldest(ctx, i);

      rt_drop(ctx, j);
      ctx->stats.rt_evicted++;
      if (i == ctx->num_rts) /* it was the last: it moved into j */
         i = j;
      ctx->rts[i] = sgxws_rt_create_samples(ctx->hw, w, h, samples);
   }
   if (!ctx->rts[i]) {
      rt_drop(ctx, i); /* none made: the place goes */
      return NULL;
   }
   p_atomic_inc(&screen->rt_sets);
found:
   ctx->rt_used[i] = ++ctx->rt_clock;
   return ctx->rts[i];
}

/* The depth/stencil buffer of a render that starts now, kept across renders
 * (ZLS): its buffer, which the render stores at its end, loaded unless the
 * render starts with a clear of all of it (zs_cleared) or nothing was stored
 * at this size.  A 4x render keeps a depth and a stencil per sample, 4x the
 * bytes, and needs the buffer even with no depth buffer bound: then it's
 * the context's own, never loaded (STATE.md "Multisampling (4x)": the DDK
 * allocates one too). */
static bool
zls_target(struct sgx_context *ctx, struct sgx_resource *zs, uint32_t w,
           uint32_t h, bool zs_cleared, unsigned samples, struct sgxws_target *t)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   /* the SGX544's planes are padded to its 32 x 32 tiles (the winsys's stencil address) */
   uint32_t bytes = align(sgxws_zls_pixels(w, h, screen->core->host_tiled ||
                                                    screen->core->usse == SGX_USSE2) *
                             5 * samples,
                          4096);

   /* (the SGX544 stores depth only when there is a buffer to keep) */
   if (!zs && samples > 1 && screen->core->usse != SGX_USSE2) {
      if (sgxws_bo_valid(&ctx->ms_zls) && ctx->ms_zls_bytes < bytes) {
         sgxws_flush(ctx->hw, 0);
         ctx->recording = NULL;
         sgxws_wait_idle(ctx->hw, 2000);
         sgxws_bo_free(screen->dev, &ctx->ms_zls);
      }
      if (!sgxws_bo_valid(&ctx->ms_zls)) {
         if (sgxws_bo_alloc(screen->dev, &ctx->ms_zls, SGXWS_MEM_ZLS, bytes, 0x1000))
            return false;
         ctx->ms_zls_bytes = bytes;
      }
      t->zls_va = ctx->ms_zls.va;
      t->zls_load = false;
      return true;
   }
   if (!zs || (sgx_drv_debug & SGX_DEBUG_NO_ZLS))
      return true;
   if (sgxws_bo_valid(&zs->zls) && zs->zls_bytes < bytes) {
      /* renders that store into it: the frame being recorded (another
       * target's, which begin_frame hasn't flushed yet) too */
      sgxws_flush(ctx->hw, 0);
      ctx->recording = NULL;
      sgxws_wait_idle(ctx->hw, 2000);
      sgxws_bo_free(screen->dev, &zs->zls);
      zs->zls_w = zs->zls_h = 0;
      zs->zls_samples = 0;
   }
   if (!sgxws_bo_valid(&zs->zls)) {
      if (sgxws_bo_alloc(screen->dev, &zs->zls, SGXWS_MEM_ZLS, bytes, 0x1000))
         return false;
      zs->zls_bytes = bytes;
   }
   t->zls_va = zs->zls.va;
   t->zls_flat = screen->core->usse == SGX_USSE2 && samples <= 1 ? &zs->zls_flat : NULL;
   /* The buffer holds the last render's samples (the depth's store doesn't
    * resolve, TEX.md section 7): a render at another count over the same size
    * rewrites it on the CPU first, so its load reads what was stored.  4 -> 1
    * keeps sample 0, 1 -> 4 replicates the pixel (sgx_resource_zls_recount) */
   if (zs->zls_samples && zs->zls_samples != samples && zs->zls_w == w &&
       zs->zls_h == h) {
      sgxws_wait_idle(ctx->hw, 2000);
      if (sgx_resource_zls_recount(zs, zs->zls_samples, samples, w, h))
         zs->zls_samples = samples;
      else
         zs->zls_w = zs->zls_h = 0; /* nothing to load: depth starts at 1 */
   }
   t->zls_load = !zs_cleared && !zs->zls_invalid && zs->zls_w == w &&
                 zs->zls_h == h && zs->zls_samples == samples;
   SGX_DBG(SYNC, "depth/stencil %s %ux%u: ZLS buffer at %#x, %s\n",
           util_format_short_name(zs->base.format), w, h, t->zls_va,
           t->zls_load ? "load and store" : "store");
   zs->zls_w = w;
   zs->zls_h = h;
   zs->zls_samples = samples;
   return true;
}

unsigned
sgx_ss(const struct sgx_context *ctx)
{
   struct pipe_resource *t = sgx_cbuf(ctx)->texture;

   return t && sgx_resource(t)->ms ? 2 : 1;
}

/* the viewport the TA maps with: the context's, twice as big in a
 * supersampled render into a multisample texture (sgx_ss) */
static void
ss_viewport(const struct sgx_context *ctx, struct pipe_viewport_state *vp)
{
   float f = sgx_ss(ctx);

   *vp = ctx->viewport;
   for (unsigned a = 0; a < 2; a++) {
      vp->scale[a] *= f;
      vp->translate[a] *= f;
   }
}

/* the samples a pixel of the frame begin_frame renders: 1, or 4.  The
 * surface's and the resource's: EXT_multisampled_render_to_texture asks a
 * 1-sample texture for a 4-sample render (the surface) and the PBE resolves
 * each tile into the texture, while a 4x renderbuffer's resource holds 4 */
unsigned
sgx_frame_samples(const struct sgx_context *ctx)
{
   const struct pipe_surface *cbuf = sgx_cbuf(ctx);
   const struct pipe_resource *res = cbuf->texture;

   /* a multisample texture: its samples at one a pixel (sgx_ss) */
   if (sgx_ss(ctx) > 1)
      return 1;
   if (!res && ctx->framebuffer.zsbuf.texture)
      res = ctx->dummy_cb;
   return MAX3(res ? res->nr_samples : 1, cbuf->nr_samples, 1);
}

/* the buffer the next frame renders into, made now if it was left out (sgx_tex544_rows_need): the
 * color buffer's, or with a depth buffer alone the context's own one's (begin_frame). Without memory
 * for it no frame begins, and the draw or clear is left out. Not with the screen's lock held. */
void
sgx_frame_rows_need(struct sgx_context *ctx)
{
   struct pipe_resource *res = sgx_cbuf(ctx)->texture;

   if (!res && ctx->framebuffer.zsbuf.texture)
      res = ctx->dummy_cb;
   if (res)
      sgx_tex544_rows_need(sgx_screen(ctx->base.screen), sgx_resource(res));
}

/*
 * Lazy clears (#72).  A clear of all of a render target no render is being
 * recorded into was a render of its own: it stored the whole target, and the
 * next render into it loaded it back.  Wine's Direct3D clears a target,
 * switches to another and draws into the first later (canteroman's
 * Minecraft Legacy log: 3 of 4 renders a frame held only a clear).  The
 * clear is now held on the resource (sgx_resource.lazy): the next render into
 * the target starts with it and loads nothing it clears (begin_frame), and
 * whatever reads the target, or the depth/stencil buffer cleared with it,
 * makes it a render of its own first (sgx_lazy_apply): sampling, maps,
 * blits and copies, another target's render with that depth buffer, a
 * fence or the end of a frame.
 */
static bool begin_frame(struct sgx_context *ctx, bool zs_cleared);
static unsigned planar_planes(const struct sgx_context *ctx);

/* forget a held clear; with the lock held */
static void
lazy_drop(struct sgx_screen *screen, struct sgx_lazy_clear *l)
{
   for (unsigned i = 0; i < screen->n_lazy; i++) {
      if (screen->lazy[i] == l) {
         screen->lazy[i] = screen->lazy[--screen->n_lazy];
         break;
      }
   }
   l->res->lazy = NULL;
   if (l->zs && l->zs->lazy_owner == l->res)
      l->zs->lazy_owner = NULL;
   free(l);
}

/* a held clear as a render of its own, into the framebuffer it was made
 * with; with the lock held */
static void
lazy_apply(struct sgx_context *ctx, struct sgx_lazy_clear *l)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   struct sgx_lazy_clear c = *l;
   struct pipe_framebuffer_state fb = ctx->framebuffer;
   unsigned rt_index = ctx->rt_index, rt_plane = ctx->rt_plane;

   lazy_drop(screen, l);
   SGX_DBG(SYNC, "held clear of %s %ux%u: a render of its own\n",
           util_format_short_name(c.cformat), c.width, c.height);
   memset(&ctx->framebuffer, 0, sizeof(ctx->framebuffer));
   ctx->framebuffer.width = c.width;
   ctx->framebuffer.height = c.height;
   ctx->framebuffer.nr_cbufs = 1;
   ctx->framebuffer.cbufs[0].texture = &c.res->base;
   ctx->framebuffer.cbufs[0].format = c.cformat;
   if (c.zs) {
      ctx->framebuffer.zsbuf.texture = &c.zs->base;
      ctx->framebuffer.zsbuf.format = c.zformat;
   }
   ctx->rt_index = ctx->rt_plane = 0;
   if (begin_frame(ctx, c.zs != NULL)) {
      unsigned n0 = sgxws_frame_objects(ctx->hw);

      sgxws_clear(ctx->hw, c.rgba, c.depth, c.depth_on, c.wmask, c.stencil);
      ctx->frame_clears += sgxws_frame_objects(ctx->hw) - n0;
   }
   ctx->framebuffer = fb;
   ctx->rt_index = rt_index;
   ctx->rt_plane = rt_plane;
   ctx->stats.lz_alone++;
}

/* res's held clear, or the one that clears it as a depth/stencil buffer, as
 * a render of its own: before res is read */
void
sgx_lazy_apply(struct sgx_context *ctx, struct sgx_resource *res)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);

   if (!res || (!res->lazy && !res->lazy_owner))
      return;
   simple_mtx_lock(&screen->lock);
   if (!res->lazy && res->lazy_owner)
      res = res->lazy_owner;
   if (res->lazy)
      lazy_apply(ctx, res->lazy);
   simple_mtx_unlock(&screen->lock);
}

/* every held clear, at a fence or the end of a frame */
void
sgx_lazy_apply_all(struct sgx_context *ctx)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);

   if (!screen->n_lazy)
      return;
   simple_mtx_lock(&screen->lock);
   while (screen->n_lazy)
      lazy_apply(ctx, screen->lazy[0]);
   simple_mtx_unlock(&screen->lock);
}

/* res is written from the CPU (sgx_texture_subdata), which would land
 * under a held clear of it: the clear is done first, or dropped when the
 * write covers all of what it clears (whole: all of level 0) */
void
sgx_lazy_overwrite(struct sgx_context *ctx, struct sgx_resource *res,
                   bool whole)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);

   if (!res->lazy && !res->lazy_owner)
      return;
   simple_mtx_lock(&screen->lock);
   if (whole && res->lazy_owner) {
      struct sgx_lazy_clear *o = res->lazy_owner->lazy;

      /* as a depth/stencil buffer: the other target's clear keeps its
       * color only */
      if (o && o->zs == res) {
         o->zs = NULL;
         o->depth_on = false;
         o->stencil = -1;
         if (o->res->lazy_dead)
            lazy_drop(screen, o);
      }
      res->lazy_owner = NULL;
   }
   if (whole && res->lazy && !res->lazy->zs) {
      lazy_drop(screen, res->lazy);
      ctx->stats.lz_dropped++;
   }
   if (!res->lazy && res->lazy_owner)
      res = res->lazy_owner;
   if (res->lazy)
      lazy_apply(ctx, res->lazy);
   simple_mtx_unlock(&screen->lock);
}

/* res is being destroyed: its held clear goes (the caller keeps one that
 * clears a depth/stencil buffer: lazy_dead), and a held clear of it as a
 * depth/stencil buffer clears color only; with the lock held */
void
sgx_lazy_forget(struct sgx_screen *screen, struct sgx_resource *res)
{
   if (res->lazy)
      lazy_drop(screen, res->lazy);
   if (res->lazy_owner) {
      struct sgx_lazy_clear *l = res->lazy_owner->lazy;

      if (l && l->zs == res) {
         l->zs = NULL;
         l->depth_on = false;
         l->stencil = -1;
         if (l->res->lazy_dead)
            lazy_drop(screen, l);
      }
      res->lazy_owner = NULL;
   }
}

/* can this clear be held (lazy_hold): all of a plain 2D render target's
 * level 0 color, no render being recorded into it, and of a bound
 * depth/stencil buffer all or nothing (zs_touched); with the lock held */
static bool
lazy_can_hold(struct sgx_context *ctx, bool scissored, unsigned wmask,
              bool zs_cleared, bool zs_touched)
{
   const struct pipe_surface *cbuf = sgx_cbuf(ctx);
   const struct pipe_surface *zsb = &ctx->framebuffer.zsbuf;
   struct sgx_resource *res, *zs;

   if ((sgx_drv_debug & SGX_DEBUG_NO_LAZY_CLEAR) ||
       sgx_screen(ctx->base.screen)->core->host_tiled || scissored ||
       wmask != 0xf || !cbuf->texture || ctx->rt_plane ||
       planar_planes(ctx) || !ctx->framebuffer.width ||
       !ctx->framebuffer.height)
      return false;
   res = sgx_resource(cbuf->texture);
   if ((res->base.target != PIPE_TEXTURE_2D &&
        res->base.target != PIPE_TEXTURE_RECT) ||
       cbuf->level || cbuf->first_layer || cbuf->nr_samples > 1 ||
       res->base.nr_samples > 1 || res->wrapped || res->shared ||
       res->scanout || res->plane_format ||
       (res->base.bind & (PIPE_BIND_SCANOUT | PIPE_BIND_SHARED |
                          PIPE_BIND_DISPLAY_TARGET)) ||
       (sgx_recording(ctx) && ctx->recording == res))
      return false;
   if (!zsb->texture || !zs_touched)
      return true;
   zs = sgx_resource(zsb->texture);
   return zs_cleared && !zsb->level && !zsb->first_layer &&
          (zs->base.target == PIPE_TEXTURE_2D ||
           zs->base.target == PIPE_TEXTURE_RECT) &&
          zs->base.nr_samples <= 1 && !zs->wrapped && !zs->shared;
}

/* hold the clear on the bound render target (lazy_can_hold said it may);
 * false: it wasn't, the caller clears now.  With the lock held. */
static bool
lazy_hold(struct sgx_context *ctx, const float rgba[4], float depth,
          bool depth_on, unsigned wmask, int stencil, bool zs_touched)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   const struct pipe_surface *cbuf = sgx_cbuf(ctx);
   struct sgx_resource *res = sgx_resource(cbuf->texture);
   /* the depth/stencil buffer this clear clears (all of it), if any */
   struct sgx_resource *zs = ctx->framebuffer.zsbuf.texture && zs_touched
                                ? sgx_resource(ctx->framebuffer.zsbuf.texture)
                                : NULL;
   struct sgx_lazy_clear *l = res->lazy;

   /* another target's held clear of this depth/stencil buffer: this one
    * clears all of it again, so that one clears its color only */
   if (zs && zs->lazy_owner && zs->lazy_owner != res && zs->lazy_owner->lazy) {
      struct sgx_lazy_clear *o = zs->lazy_owner->lazy;

      o->zs = NULL;
      o->depth_on = false;
      o->stencil = -1;
      zs->lazy_owner = NULL;
      if (o->res->lazy_dead)
         lazy_drop(screen, o);
   }
   /* held already: cleared again, nothing read it in between.  A held
    * clear of another depth/stencil buffer is done first; one of the same
    * buffer, or color with none bound now, is replaced. */
   if (l && l->zs && zs && l->zs != zs) {
      lazy_apply(ctx, l);
      l = NULL;
   }
   if (l && (l->cformat != cbuf->format || l->width != ctx->framebuffer.width ||
             l->height != ctx->framebuffer.height)) {
      lazy_apply(ctx, l);
      l = NULL;
   }
   if (l) {
      ctx->stats.lz_replaced++;
   } else {
      if (screen->n_lazy == ARRAY_SIZE(screen->lazy))
         lazy_apply(ctx, screen->lazy[0]);
      l = CALLOC_STRUCT(sgx_lazy_clear);
      if (!l)
         return false;
      l->res = res;
      l->stencil = -1;
      res->lazy = l;
      screen->lazy[screen->n_lazy++] = l;
   }
   l->cformat = cbuf->format;
   l->width = ctx->framebuffer.width;
   l->height = ctx->framebuffer.height;
   memcpy(l->rgba, rgba, sizeof(l->rgba));
   l->wmask = wmask;
   if (zs) {
      l->zs = zs;
      l->zformat = ctx->framebuffer.zsbuf.format;
      l->depth = depth;
      l->depth_on = depth_on;
      l->stencil = stencil;
      zs->lazy_owner = res;
   }
   ctx->stats.lz_held++;
   SGX_DBG(SYNC, "clear of %s %ux%u held for its next render\n",
           util_format_short_name(cbuf->format), l->width, l->height);
   return true;
}

/* A frame whose depth/stencil buffer is unbound (Wine's draws with depth
 * off, #72) goes on rather than ending: draws without one neither test nor
 * write depth or stencil (depth_func, build_stencil), so the tiles keep the
 * recorded buffer's, which the render stores, and bound again the frame
 * goes on as before.  Another buffer, or another render target set (the
 * framebuffer's size changed), ends it. */
static bool
keep_zs(const struct sgx_context *ctx, const struct sgx_resource *zs,
        const struct sgxws_rt *rt)
{
   return !(sgx_drv_debug & SGX_DEBUG_NO_ZS_KEEP) &&
          !sgx_screen(ctx->base.screen)->core->host_tiled &&
          rt == ctx->recording_rt && (!zs || zs == ctx->recording_zs);
}

/* A draw into the frame being recorded, into the same image of the same
 * color buffer as the begin_frame before it (ctx->bf), with the same
 * depth/stencil buffer and framebuffer size: that begin_frame's target,
 * render size and samples hold, and the frame goes on.  Only what it
 * marks is marked again; get_rt is still asked, keeping its use order.
 * Not with a held clear to apply or fold or a depth/stencil buffer drawn
 * into after an invalidate: begin_frame weighs those. */
static bool
begin_same(struct sgx_context *ctx, const struct pipe_surface *cbuf)
{
   struct sgx_resource *res = ctx->bf.res, *zs;
   struct sgxws_rt *rt;

   if (!res || cbuf->texture != &res->base ||
       (sgx_drv_debug2 & SGX_DEBUG2_NO_BEGIN_SAME))
      return false;
   zs = ctx->framebuffer.zsbuf.texture
           ? sgx_resource(ctx->framebuffer.zsbuf.texture)
           : NULL;
   if (res->bo.va != ctx->bf.bo_va || cbuf->level != ctx->bf.level ||
       cbuf->first_layer + ctx->rt_layer != ctx->bf.layer ||
       ctx->bf.layer > cbuf->last_layer || ctx->rt_plane != ctx->bf.plane ||
       ctx->framebuffer.width != ctx->bf.fb_w ||
       ctx->framebuffer.height != ctx->bf.fb_h ||
       cbuf->nr_samples != ctx->bf.cbuf_samples || zs != ctx->bound_zs ||
       res->lazy ||
       (zs && (zs->zls_invalid || (zs->lazy_owner && zs->lazy_owner != res &&
                                   zs->lazy_owner->lazy))) ||
       sgx_recording(ctx) != res)
      return false;
   rt = get_rt(ctx, ctx->bf.rw, ctx->bf.rh, ctx->bf.va, ctx->bf.samples);
   if (rt != ctx->recording_rt || !sgxws_goes_on(ctx->hw, rt, ctx->bf.va))
      return false;
   sgx_resource_target_mark(res);
   if (zs) {
      zs->targeted = true;
      zs->content_fprint = SGX_FPRINT_TEX_GPU_WRITTEN;
      zs->cube0_fprint = SGX_FPRINT_TEX_GPU_WRITTEN;
   }
   if (res->texture)
      res->use_seq = sgxws_next_seq(ctx->hw);
   return true;
}

/*
 * Plane lanes (SGX_DEBUG=noplanelanes off): a planar color buffer's planes 1
 * and on record into frames of their own (sgxws_lane_begin), begun with
 * plane 0's and kicked after it, so a draw's pass a plane starts no render
 * and runs the draw's whole depth and stencil test, on a depth and stencil
 * buffer of the lane's own that starts as plane 0's does: cleared alike, or
 * loaded from the copy the lane stored beside plane 0's last store of it.
 */
static bool begin_frame(struct sgx_context *ctx, bool zs_cleared);
static bool stencil_writes(const struct pipe_depth_stencil_alpha_state *dsa);

/* can this framebuffer's planes record in lanes: one sample, no volume, no
 * layered draw, no query counting (the frame's draws count), an SGX545 */
static bool
lanes_for(struct sgx_context *ctx)
{
   const struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   const struct pipe_surface *cbuf = sgx_cbuf(ctx);
   unsigned planes = planar_planes(ctx);
   struct sgx_resource *res;

   if ((sgx_drv_debug2 & SGX_DEBUG2_NO_PLANE_LANES) || planes < 2 ||
       planes > SGXWS_LANES + 1 || screen->core->host_tiled ||
       screen->core->usse == SGX_USSE2 || !cbuf->texture || ctx->rt_layered ||
       ctx->occlusion || sgx_frame_samples(ctx) > 1)
      return false;
   res = sgx_resource(cbuf->texture);
   return !sgx_tex_volume(&res->base) && !res->ms;
}

/* lane rt_plane records this color buffer's plane, beside the frame of its
 * plane 0 */
static bool
lane_ready(struct sgx_context *ctx)
{
   struct sgx_resource *res = ctx->bf.res;

   return ctx->rt_plane && lanes_for(ctx) && res && sgx_recording(ctx) == res &&
          ctx->recording_plane == 0 &&
          res == sgx_resource(sgx_cbuf(ctx)->texture) &&
          sgxws_lane_target(ctx->hw, ctx->rt_plane) ==
             ctx->bf.va + ctx->rt_plane * sgx_tex_plane_stride(&res->base);
}

static void
lane_leave(struct sgx_context *ctx)
{
   if (ctx->rt_in_lane) {
      sgxws_lane(ctx->hw, 0);
      ctx->rt_in_lane = false;
   }
}

/* does this draw write depth or stencil (its passes into planes it doesn't
 * color still keep each lane's depth and stencil plane 0's) */
static bool
zs_writes(const struct sgx_context *ctx)
{
   const struct pipe_depth_stencil_alpha_state *d =
      ctx->dsa ? &ctx->dsa->base : NULL;

   return d && ctx->framebuffer.zsbuf.texture &&
          ((d->depth_enabled && d->depth_writemask) || stencil_writes(d));
}

/* A frame of plane 0 that starts now (its target t, ZLS chosen): can its
 * lanes start beside it?  Each loads the frame's depth and stencil buffer
 * and stores none: they render before the frame, which stores it. */
static bool
lane_zls_ok(const struct sgx_resource *zs, const struct sgxws_target *t)
{
   return !t->zls_va || (zs && t->zls_va == zs->zls.va);
}

/* plane 0's frame began (target t): its lanes begin; a plane whose lane
 * doesn't is a pass of its own, and so are the ones after it */
static void
begin_lanes(struct sgx_context *ctx, const struct sgxws_target *t, uint32_t rw,
            uint32_t rh)
{
   struct sgx_resource *res = sgx_resource(sgx_cbuf(ctx)->texture);
   uint32_t stride = sgx_tex_plane_stride(&res->base);
   unsigned planes = planar_planes(ctx);

   for (unsigned p = 1; p < planes; p++) {
      struct sgxws_target lt = *t;
      struct sgxws_rt *rt;

      lt.va = t->va + p * stride;
      lt.scanout = lt.partial = false;
      lt.zls_flat = NULL;
      rt = get_rt(ctx, rw, rh, lt.va, 1);
      if (!rt || sgxws_lane_begin(ctx->hw, p, rt, &lt))
         return;
   }
}

/* A later plane's pass: into its lane, beside plane 0's frame, which begins
 * first if it isn't recording (and its lanes with it).  1: recording there;
 * 0: nothing to record into; -1: no lane, the pass is a render of its own. */
static int
lane_pass(struct sgx_context *ctx, bool zs_cleared)
{
   unsigned plane = ctx->rt_plane;
   bool ok;

   lane_leave(ctx);
   if (!lanes_for(ctx))
      return -1;
   ctx->rt_plane = 0;
   ok = begin_frame(ctx, zs_cleared);
   ctx->rt_plane = plane;
   if (!ok)
      return 0;
   if (!lane_ready(ctx))
      return -1;
   sgxws_lane(ctx->hw, plane);
   ctx->rt_in_lane = true;
   return 1;
}

/* start (or continue) the frame into color buffer 0; called with the lock
 * held.  zs_cleared: the caller clears all of the depth/stencil buffer, so a
 * render that starts here needn't load it. */
static bool
begin_frame(struct sgx_context *ctx, bool zs_cleared)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   const struct pipe_surface *cbuf = sgx_cbuf(ctx);
   struct sgx_resource *res, *zs;
   struct sgxws_target t;
   struct sgxws_rt *rt;
   uint32_t rw, rh;
   unsigned level = 0, layer = 0;

   if (!ctx->rt_plane) {
      lane_leave(ctx);
   } else {
      int r = lane_pass(ctx, zs_cleared);

      if (r >= 0)
         return r;
   }
   if (begin_same(ctx, cbuf))
      return true;
   ctx->bf.res = NULL;
   if (cbuf->texture) {
      res = sgx_resource(cbuf->texture);
      level = cbuf->level;
      layer = cbuf->first_layer + ctx->rt_layer;
      /* (a layered clear past this attachment's layers) */
      if (layer > cbuf->last_layer)
         return false;
   } else if (ctx->framebuffer.zsbuf.texture && ctx->dummy_cb) {
      /* depth only: the context's own color buffer (set_framebuffer_state) */
      res = sgx_resource(ctx->dummy_cb);
   } else {
      SGX_DBG(DRAW, "no color buffer bound\n");
      return false;
   }
   if (!sgx_resource_target(screen, res, level, layer, &t)) {
      SGX_DBG(DRAW, "color buffer %s %ux%u is not a render target\n",
              util_format_short_name(res->base.format), res->base.width0,
              res->base.height0);
      return false;
   }
   /* depth only: the color buffer is the context's own (set_framebuffer_state), never read */
   t.no_color = !cbuf->texture;
   /* A volume's layer: the PBE writes the volume's 2D stand-in, holding the
    * layer set_framebuffer_state attached (sgx_resource_vol_prepare), and
    * the frame is the stand-in's */
   struct sgx_resource *target_res = res;

   if (sgx_tex_volume(&res->base)) {
      if (ctx->vol_target != &res->base || ctx->vol_level != level ||
          ctx->vol_layer != layer) {
         SGX_DBG(DRAW, "volume %s %ux%ux%u level %u layer %u: not the framebuffer's attached layer\n",
                 util_format_short_name(res->base.format), res->base.width0,
                 res->base.height0, res->base.depth0, level, layer);
         return false;
      }
      target_res = sgx_resource(res->vol_rt);
   }
   /* a multisample texture: its samples' texture (sgx_resource.ms) */
   if (res->ms)
      target_res = sgx_resource(res->ms);
   t.scanout = res->wrapped;
   /* a planar color buffer: this pass's plane */
   t.va += ctx->rt_plane * sgx_tex_plane_stride(&target_res->base);
   /* the render is the framebuffer's size: with attachments of different
    * sizes that is the smallest (st takes their intersection), which may be
    * less than the color buffer's */
   rw = u_minify(res->base.width0, level);
   rh = u_minify(res->base.height0, level);
   if (ctx->framebuffer.width && ctx->framebuffer.height) {
      rw = MIN2(rw, ctx->framebuffer.width);
      rh = MIN2(rh, ctx->framebuffer.height);
   }
   /* a multisample texture: its samples' image, sample s of pixel (x, y) at
    * (2x + (s & 1), 2y + (s >> 1)), rendered at one sample a pixel with the
    * draws scaled to it (sgx_ss: the viewport, scissor, line width, point
    * size, polygon offset slope and the fragment program's lower_ss) */
   rw *= sgx_ss(ctx);
   rh *= sgx_ss(ctx);
   /* 4x: rendered at 2x2 samples a pixel and resolved as the tiles are
    * stored, so the color buffer holds the resolved pixels.  The surface's
    * samples, not only the resource's: EXT_multisampled_render_to_texture
    * renders 4x into the surface of a 1-sample texture (frame_samples) */
   t.samples = sgx_frame_samples(ctx);
   /* a window buffer's EGL_KHR_partial_update damage: the render changes those tiles alone */
   if (res->partial && res->damage && target_res == res && !level && !layer &&
       t.samples <= 1 && !ctx->rt_plane) {
      t.partial = true;
      t.damage = *res->damage;
   }
   /* held clears (lazy_hold): another target's of this depth/stencil buffer
    * is done first; this target's starts the render, which then loads
    * neither the color nor a depth/stencil buffer it clears */
   struct sgx_lazy_clear fold;
   bool folding = false;

   if (screen->n_lazy) {
      struct sgx_resource *z =
         ctx->framebuffer.zsbuf.texture
            ? sgx_resource(ctx->framebuffer.zsbuf.texture)
            : NULL;

      if (z && z->lazy_owner && z->lazy_owner != target_res &&
          z->lazy_owner->lazy)
         lazy_apply(ctx, z->lazy_owner->lazy);
      if (target_res->lazy) {
         struct sgx_lazy_clear *l = target_res->lazy;

         if (!(sgx_recording(ctx) && ctx->recording == target_res) &&
             !level && !layer && !ctx->rt_plane && t.samples == 1 &&
             l->cformat == cbuf->format && l->width == rw &&
             l->height == rh &&
             (!l->zs || (l->zs == z && !ctx->framebuffer.zsbuf.level &&
                         !ctx->framebuffer.zsbuf.first_layer &&
                         ctx->framebuffer.zsbuf.format == l->zformat))) {
            fold = *l;
            folding = true;
            lazy_drop(screen, l);
            zs_cleared |= fold.zs != NULL;
         } else {
            lazy_apply(ctx, l);
         }
      }
   }
   rt = get_rt(ctx, rw, rh, t.va, t.samples);
   if (!rt)
      return false;
   zs = ctx->framebuffer.zsbuf.texture
           ? sgx_resource(ctx->framebuffer.zsbuf.texture)
           : NULL;
   if (zs) {
      zs->targeted = true;
      zs->content_fprint = SGX_FPRINT_TEX_GPU_WRITTEN;
      zs->cube0_fprint = SGX_FPRINT_TEX_GPU_WRITTEN;
   }
   bool clears_only = sgx_recording(ctx) && ctx->frame_clears &&
                      sgxws_frame_objects(ctx->hw) == ctx->frame_clears;
   bool keep = false;

   if (sgx_recording(ctx) &&
       (ctx->recording != target_res ||
        ctx->recording_plane != ctx->rt_plane)) {
      SGX_DBG(SYNC, "target switch: %s %ux%u -> %s %ux%u\n",
              util_format_short_name(ctx->recording->base.format),
              ctx->recording->base.width0, ctx->recording->base.height0,
              util_format_short_name(res->base.format), res->base.width0,
              res->base.height0);
      ctx->recording = NULL; /* sgxws_begin flushes the other frame */
      ctx->stats.fl_switch++;
      ctx->stats.fl_switch_clear += clears_only;
   } else if (sgx_recording(ctx) && ctx->recording_zs != zs &&
              keep_zs(ctx, zs, rt)) {
      /* the frame goes on, its depth and stencil the recorded buffer's */
      if (ctx->bound_zs != zs) {
         SGX_DBG(SYNC, "depth/stencil buffer unbound under %s %ux%u: the frame goes on\n",
                 util_format_short_name(res->base.format), res->base.width0,
                 res->base.height0);
         ctx->stats.zs_kept++;
      }
      keep = true;
   } else if (sgx_recording(ctx) && ctx->recording_zs != zs) {
      SGX_DBG(SYNC, "depth/stencil buffer switch under %s %ux%u\n",
              util_format_short_name(res->base.format), res->base.width0,
              res->base.height0);
      sgxws_flush(ctx->hw, 0);
      ctx->recording = NULL;
      ctx->stats.fl_switch++;
      ctx->stats.fl_switch_clear += clears_only;
   }
   bool lanes = false;

   if (!sgx_recording(ctx)) {
      if (!zls_target(ctx, zs, rw, rh, zs_cleared, t.samples, &t))
         return false;
      ctx->frame_clears = 0;
      lanes = !ctx->rt_plane && lanes_for(ctx) && lane_zls_ok(zs, &t);
   }
   if (sgxws_begin(ctx->hw, rt, &t))
      return false;
   if (target_res == res && cbuf->texture)
      ctx->bf = (struct sgx_begin_key){
         .res = res, .bo_va = res->bo.va, .va = t.va, .rw = rw, .rh = rh,
         .level = level, .layer = layer, .plane = ctx->rt_plane,
         .fb_w = ctx->framebuffer.width, .fb_h = ctx->framebuffer.height,
         .cbuf_samples = cbuf->nr_samples, .samples = t.samples,
      };
   ctx->recording = target_res;
   if (!keep)
      ctx->recording_zs = zs;
   ctx->bound_zs = zs;
   ctx->recording_rt = rt;
   ctx->recording_plane = ctx->rt_plane;
   /* rendered into: stored back into the volume's layer when the
    * framebuffer leaves it or the volume is read (sgx_resource_vol_store) */
   if (target_res != res)
      ctx->vol_dirty = true;
   /* its ZLS buffer is stored into by this render: freeing it flushes and
    * waits (sgx_resource_destroy).  After sgxws_begin, which may have
    * flushed another target's frame: the next kick is this render's. */
   if (zs && sgxws_bo_valid(&zs->zls) && t.zls_va == zs->zls.va) {
      zs->use_seq = zs->zls_seq = sgxws_next_seq(ctx->hw);
      zs->zls_stored = true;
      zs->zls_sampled = false;
      zs->zls_newest = true;
   }
   if (lanes)
      begin_lanes(ctx, &t, rw, rh);
   /* a write to the texture waits for this render, as for one that samples it
    * (and its lanes) */
   if (target_res->texture)
      target_res->use_seq = sgxws_lanes_seq(ctx->hw);
   /* drawn into after an invalidate: the render stores what it now holds.  But a clear that
    * ends the render (draws before it, sgxws_clear_ends_render) first sends the render it
    * ends, which keeps the invalidated depth unstored, and begins the next with its store on
    * (sgxws_544_clear): an FBO app that invalidates its depth, flushes and clears the next
    * frame (no kick at its flush) stored every frame's depth */
   if (zs && zs->zls_invalid) {
      zs->zls_invalid = false;
      if (!(zs_cleared && sgxws_clear_ends_render(ctx->hw)))
         sgxws_zls_nostore(ctx->hw, false);
   }
   if (folding) {
      unsigned n0 = sgxws_frame_objects(ctx->hw);

      sgxws_clear(ctx->hw, fold.rgba, fold.depth, fold.depth_on, fold.wmask,
                  fold.stencil);
      ctx->frame_clears += sgxws_frame_objects(ctx->hw) - n0;
      ctx->stats.lz_folded++;
      SGX_DBG(SYNC, "held clear of %s %ux%u starts its render\n",
              util_format_short_name(fold.cformat), fold.width, fold.height);
   }
   return true;
}

bool
sgx_draw_begin_frame(struct sgx_context *ctx)
{
   return begin_frame(ctx, false);
}

static unsigned target_mask(const struct sgx_context *ctx);

/* GL's color mask as bytes of the word a raw 32-bit color buffer gets:
 * an R32 word, or the plane of channel rt_plane of an RG32 / RGBA32 one, is
 * that one channel, all four bytes or none */
static unsigned
word_mask(const struct sgx_context *ctx, unsigned mask)
{
   /* (an RGB565 target, PBE 3, is a host-tiled core's never) */
   bool rgb565 = sgx_cbuf(ctx)->format == PIPE_FORMAT_B5G6R5_UNORM &&
                 !sgx_screen(ctx->base.screen)->core->host_tiled;

   if (!sgx_cbuf(ctx)->texture ||
       (!sgx_tex_raw32(sgx_cbuf(ctx)->format) && !rgb565))
      return mask;
   if (rgb565)
      return mask ? PIPE_MASK_RGBA : 0;
   /* an F16 pair: channel 2c in bytes 0-1 (B, G), 2c + 1 in 2-3 (R, A) */
   if (sgx_tex_half_pairs(sgx_cbuf(ctx)->format))
      return (mask >> (2 * ctx->rt_plane) & 1 ? PIPE_MASK_B | PIPE_MASK_G : 0) |
             (mask >> (2 * ctx->rt_plane + 1) & 1 ? PIPE_MASK_R | PIPE_MASK_A
                                                  : 0);
   return mask >> ctx->rt_plane & 1 ? PIPE_MASK_RGBA : 0;
}

/* the channels of plane c of a planar color buffer, as a color mask's bits */
static unsigned
plane_channels(const struct sgx_context *ctx, unsigned c)
{
   return sgx_tex_half_pairs(sgx_cbuf(ctx)->format) ? 3u << (2 * c) : 1u << c;
}

/* the planes of a planar color buffer (RG32 2, RGBA32 4; F16 pairs RG16F 1,
 * RGBA16F 2), 0 for others */
static unsigned
planar_planes(const struct sgx_context *ctx)
{
   if (!sgx_cbuf(ctx)->texture)
      return 0;
   unsigned n = sgx_tex_raw32(sgx_cbuf(ctx)->format);
   return n > 1 || sgx_tex_half_pairs(sgx_cbuf(ctx)->format) ? n : 0;
}

/* does the bound fragment shader write color buffer t (gl_FragColor writes
 * them all) */
static bool
fs_writes_target(const struct sgx_context *ctx, unsigned t)
{
   const nir_shader *nir = ctx->fs ? ctx->fs->nir : NULL;

   if (!nir)
      return t == 0;
   return nir->info.outputs_written &
          (BITFIELD64_BIT(FRAG_RESULT_COLOR) |
           BITFIELD64_BIT(FRAG_RESULT_DATA0 + t));
}

/* the bound color mask of the render target being drawn (rt_index) */
static unsigned
color_mask(const struct sgx_context *ctx)
{
   return ctx->blend
             ? ctx->blend->base.rt[sgx_blend_rt(ctx->blend, ctx->rt_index)]
                  .colormask
             : PIPE_MASK_RGBA;
}

static void clear_one(struct pipe_context *pctx, unsigned buffers,
                      uint32_t color_clear_mask, uint8_t stencil_clear_mask,
                      const struct pipe_scissor_state *scissor_state,
                      const union pipe_color_union *color, double depth,
                      unsigned stencil);

/* A planar color buffer is cleared a plane at a time (channel c's value
 * into plane c), depth and stencil with the first */
static void clear_target(struct pipe_context *pctx, unsigned buffers,
                         uint32_t color_clear_mask, uint8_t stencil_clear_mask,
                         const struct pipe_scissor_state *scissor_state,
                         const union pipe_color_union *color, double depth,
                         unsigned stencil);

/* the layers a layered framebuffer's draws and clears go to a pass each
 * (gl_Layer, GL 3.2): 1 when it isn't layered.  A clear clears every
 * attachment's layers (the most); draws stop at the fewest (GL 3.2 9.8) */
static unsigned
fb_layers(const struct sgx_context *ctx, bool fewest)
{
   const struct pipe_framebuffer_state *fb = &ctx->framebuffer;
   unsigned n = util_framebuffer_get_num_layers(fb);

   if (fewest) {
      for (unsigned i = 0; i < fb->nr_cbufs; i++)
         if (fb->cbufs[i].texture)
            n = MIN2(n, fb->cbufs[i].last_layer - fb->cbufs[i].first_layer + 1);
      if (fb->zsbuf.texture)
         n = MIN2(n, fb->zsbuf.last_layer - fb->zsbuf.first_layer + 1);
   }
   return MAX2(n, 1);
}

/* a layered pass's layer l: the depth/stencil buffer's and a volume's own
 * copies (sgx_resource_zls_attach, sgx_resource_vol_prepare) take it, as
 * set_framebuffer_state does a layer; outside the screen lock */
static void
layer_attach(struct sgx_context *ctx, unsigned l)
{
   const struct pipe_surface *z = &ctx->framebuffer.zsbuf;

   ctx->rt_layer = l;
   if (z->texture && z->last_layer > z->first_layer)
      sgx_resource_zls_attach(ctx, sgx_resource(z->texture), z->level,
                              MIN2(z->first_layer + l, z->last_layer));
   for (unsigned i = 0; i < ctx->framebuffer.nr_cbufs; i++) {
      const struct pipe_surface *c = &ctx->framebuffer.cbufs[i];

      if (c->texture && c->texture == ctx->vol_target &&
          c->first_layer + l != ctx->vol_layer &&
          c->first_layer + l <= c->last_layer) {
         sgx_resource_vol_store(ctx);
         pipe_resource_reference(&ctx->vol_target, NULL);
         sgx_resource_vol_prepare(ctx, c->texture, c->level,
                                  c->first_layer + l);
         break;
      }
   }
}

static void clear_layer(struct pipe_context *pctx, unsigned buffers,
                        uint32_t color_clear_mask, uint8_t stencil_clear_mask,
                        const struct pipe_scissor_state *scissor_state,
                        const union pipe_color_union *color, double depth,
                        unsigned stencil);

/* a layered framebuffer: every layer cleared, a pass each */
static void
sgx_clear(struct pipe_context *pctx, unsigned buffers,
          uint32_t color_clear_mask, uint8_t stencil_clear_mask,
          const struct pipe_scissor_state *scissor_state,
          const union pipe_color_union *color, double depth, unsigned stencil)
{
   struct sgx_context *ctx = sgx_context(pctx);
   unsigned layers = fb_layers(ctx, false);

   if (!sgx_render_condition_passes(ctx))
      return;
   if (layers == 1) {
      clear_layer(pctx, buffers, color_clear_mask, stencil_clear_mask,
                  scissor_state, color, depth, stencil);
      return;
   }
   ctx->rt_layered = true;
   for (unsigned l = 0; l < layers; l++) {
      layer_attach(ctx, l);
      clear_layer(pctx, buffers, color_clear_mask, stencil_clear_mask,
                  scissor_state, color, depth, stencil);
   }
   layer_attach(ctx, 0);
   ctx->rt_layered = false;
}

/* MRT: a clear a color buffer (PIPE_CLEAR_COLOR0 << t), depth and stencil
 * with the first */
static void
clear_layer(struct pipe_context *pctx, unsigned buffers,
            uint32_t color_clear_mask, uint8_t stencil_clear_mask,
            const struct pipe_scissor_state *scissor_state,
            const union pipe_color_union *color, double depth, unsigned stencil)
{
   struct sgx_context *ctx = sgx_context(pctx);
   unsigned targets = MAX2(ctx->framebuffer.nr_cbufs, 1);
   unsigned zs = buffers & PIPE_CLEAR_DEPTHSTENCIL;
   bool done = false;

   for (unsigned t = 0; t < targets; t++) {
      bool want_color = buffers & (PIPE_CLEAR_COLOR0 << t);

      ctx->rt_index = t;
      if (!want_color && (done || !zs))
         continue;
      if (targets > 1 && !sgx_cbuf(ctx)->texture && done)
         continue;
      clear_target(pctx, (want_color ? PIPE_CLEAR_COLOR0 : 0) | (done ? 0 : zs),
                   color_clear_mask, stencil_clear_mask, scissor_state, color,
                   depth, stencil);
      done = true;
   }
   ctx->rt_index = 0;
}

/* a clear of the current color buffer (rt_index), a plane at a time for
 * a planar one */
static void
clear_target(struct pipe_context *pctx, unsigned buffers,
             uint32_t color_clear_mask, uint8_t stencil_clear_mask,
             const struct pipe_scissor_state *scissor_state,
             const union pipe_color_union *color, double depth, unsigned stencil)
{
   struct sgx_context *ctx = sgx_context(pctx);
   unsigned planes = planar_planes(ctx);

   if (!planes) {
      clear_one(pctx, buffers, color_clear_mask, stencil_clear_mask,
                scissor_state, color, depth, stencil);
      return;
   }
   bool half = sgx_tex_half_pairs(sgx_cbuf(ctx)->format);
   /* in lanes: each plane's clear clears its lane's depth and stencil too */
   bool lanes = planes > 1 && lanes_for(ctx);

   for (unsigned c = 0; c < planes; c++) {
      union pipe_color_union v = {.ui = {color->ui[c]}};

      /* an F16 pair: its word (clear_one stores it as it is), the mask by
       * byte (word_mask) */
      if (half) {
         v.ui[0] = _mesa_float_to_half(color->f[2 * c]) |
                   (uint32_t)_mesa_float_to_half(color->f[2 * c + 1]) << 16;
         if (!(buffers & PIPE_CLEAR_COLOR0) && c && !lanes)
            break;
         ctx->rt_plane = c;
         clear_one(pctx, c && !lanes ? buffers & PIPE_CLEAR_COLOR0 : buffers,
                   word_mask(ctx, color_clear_mask), stencil_clear_mask,
                   scissor_state, &v, depth, stencil);
         lane_leave(ctx);
         continue;
      }

      /* a unorm one (RGB10_A2, 16-bit): the value its channel holds, as
       * a draw writes it (rt_unorm) */
      if (sgx_tex_unorm_planes(sgx_cbuf(ctx)->format)) {
         float m = (float)((1u << util_format_get_component_bits(
                                     sgx_cbuf(ctx)->format,
                                     UTIL_FORMAT_COLORSPACE_RGB, c)) -
                           1);

         v.f[0] = floorf(CLAMP(color->f[c], 0.0f, 1.0f) * m + 0.5f) / m;
      }
      unsigned b = c && !lanes ? buffers & PIPE_CLEAR_COLOR0 : buffers;

      if (!(buffers & PIPE_CLEAR_COLOR0) && c && !lanes)
         break;
      ctx->rt_plane = c;
      clear_one(pctx, b, color_clear_mask >> c & 1 ? PIPE_MASK_R : 0,
                stencil_clear_mask, scissor_state, &v, depth, stencil);
      lane_leave(ctx);
   }
   ctx->rt_plane = 0;
}

static void
clear_one(struct pipe_context *pctx, unsigned buffers,
          uint32_t color_clear_mask, uint8_t stencil_clear_mask,
          const struct pipe_scissor_state *scissor_state,
          const union pipe_color_union *color, double depth, unsigned stencil)
{
   struct sgx_context *ctx = sgx_context(pctx);
   struct sgx_screen *screen = sgx_screen(pctx->screen);
   bool have_depth = ctx->framebuffer.zsbuf.texture != NULL;

   SGX_DBG(DRAW,
           "clear %#x mask %#x (%.3f %.3f %.3f %.3f) depth %.3f, %u draws in "
           "the frame\n",
           buffers, color_clear_mask, color->f[0], color->f[1], color->f[2],
           color->f[3], depth, ctx->hw ? sgxws_frame_objects(ctx->hw) : 0);
   /* the color bytes written, as the draws' color mask (B b0 G b1 R b2 A
    * b3); a buffer without alpha keeps its X byte written. A color clear
    * with a mask comes here, not as a quad: glColorMask(0, 0, 0, 1) and a
    * clear must not touch RGB. */
   unsigned cm = buffers & PIPE_CLEAR_COLOR0 ? color_clear_mask & 0xf : 0,
            wmask;
   bool clear_stencil = have_depth && (buffers & PIPE_CLEAR_STENCIL) &&
                        util_format_has_stencil(util_format_description(
                           ctx->framebuffer.zsbuf.format));

   if (sgx_cbuf(ctx)->texture &&
       !util_format_has_alpha(sgx_cbuf(ctx)->format) && cm &&
       !sgx_tex_half_pairs(sgx_cbuf(ctx)->format))
      cm |= PIPE_MASK_A;
   /* R8 and RG8 (stored as RGBA8): a clear of all their channels writes
    * every byte with the color they read as, (r, g or 0, 0, 1) */
   unsigned tm = target_mask(ctx);
   bool rg_whole = tm != PIPE_MASK_RGBA && (cm & tm) == tm;

   cm = rg_whole ? PIPE_MASK_RGBA : cm & tm;
   /* an R32 word, or a plane, is one channel: its four bytes or none (an
    * F16 pair's mask is by byte already: clear_target) */
   if (sgx_cbuf(ctx)->texture && sgx_tex_raw32(sgx_cbuf(ctx)->format) &&
       !sgx_tex_half_pairs(sgx_cbuf(ctx)->format))
      cm = cm & PIPE_MASK_R ? PIPE_MASK_RGBA : 0;
   wmask = (cm & PIPE_MASK_B ? 1 : 0) | (cm & PIPE_MASK_G ? 2 : 0) |
           (cm & PIPE_MASK_R ? 4 : 0) | (cm & PIPE_MASK_A ? 8 : 0);
   /* a depth-only clear writes no color (mask 0) */
   if (!wmask && !(have_depth && (buffers & PIPE_CLEAR_DEPTH)) &&
       !clear_stencil)
      return; /* nothing to clear: every color channel masked, no depth or
                 stencil */
   /* all of depth and stencil cleared: a render starting here loads neither */
   bool zs_cleared =
      have_depth && (buffers & PIPE_CLEAR_DEPTH) && !scissor_state &&
      (!util_format_has_stencil(
          util_format_description(ctx->framebuffer.zsbuf.format)) ||
       (clear_stencil && stencil_clear_mask == 0xff));

   /* The SGX544: a color or depth clear after draws whose order matters ends the render, and
    * the next keeps no stencil. With a stencil buffer the clear is a quad in the render instead
    * (sgx544_clear_quad): a color of a plain 8-bit target with alpha, all of it, or none. */
   enum pipe_format cf = sgx_cbuf(ctx)->texture ? sgx_cbuf(ctx)->format : PIPE_FORMAT_NONE;
   bool plain_color = !wmask ||
                       (wmask == SGX544_CLEAR_WMASK_ALL && tm == PIPE_MASK_RGBA &&
                        cf != PIPE_FORMAT_NONE && util_format_has_alpha(cf) &&
                        !util_format_is_srgb(cf) && !util_format_is_pure_integer(cf) &&
                        !sgx_tex_raw32(cf));

   if (screen->core->usse == SGX_USSE2 && have_depth && !scissor_state && plain_color &&
       util_format_has_stencil(util_format_description(ctx->framebuffer.zsbuf.format))) {
      simple_mtx_lock(&screen->lock);
      bool ends = ctx->hw && sgxws_clear_ends_render(ctx->hw);
      simple_mtx_unlock(&screen->lock);
      if (ends) {
         sgx544_clear_quad(ctx, (wmask ? PIPE_CLEAR_COLOR0 : 0) | (buffers & PIPE_CLEAR_DEPTH) |
                                   (clear_stencil ? PIPE_CLEAR_STENCIL : 0),
                           color, depth, stencil);
         return;
      }
   }

   sgx_frame_rows_need(ctx);
   simple_mtx_lock(&screen->lock);
   /* all of a target no render is being recorded into: held (lazy_hold) */
   bool zs_touched =
      have_depth && ((buffers & PIPE_CLEAR_DEPTH) || clear_stencil);
   bool hold = lazy_can_hold(ctx, scissor_state != NULL, wmask, zs_cleared,
                             zs_touched);

   if (hold || begin_frame(ctx, zs_cleared)) {
      static const float black[4];

      /* A render that loads no depth starts at 1.0 (render details +0x40):
       * sgxws_clear skips a 1.0 depth clear there.  A depth-only clear of a
       * stencil format loads the stencil, and the depth with it, so it's
       * drawn (ioquake3 starts every frame so). */
      /* a buffer without alpha reads it as 1 wherever it's sampled: clear the X
       * byte to that */
      float rgba[4] = {color->f[0], color->f[1], color->f[2], color->f[3]};

      if (sgx_cbuf(ctx)->texture &&
          !util_format_has_alpha(sgx_cbuf(ctx)->format))
         rgba[3] = 1.0f;
      /* an sRGB buffer: the clear color encoded, as a draw's is */
      if (sgx_cbuf(ctx)->texture && util_format_is_srgb(sgx_cbuf(ctx)->format))
         for (unsigned c = 0; c < 3; c++)
            rgba[c] =
               util_format_linear_to_srgb_float(CLAMP(rgba[c], 0.0f, 1.0f));
      if (rg_whole) {
         if (!(tm & PIPE_MASK_G))
            rgba[1] = 0.0f;
         rgba[2] = 0.0f;
      }
      /* an integer target: the word's bytes as k / 255, which the clear
       * converts back to exactly k (the color word is B, G, R, A bytes):
       * each channel's low byte for an 8-bit format (1 for a missing
       * alpha), an R32 value's four bytes */
      /* (a float planar one too: its plane's F32 word, color->ui) */
      if (sgx_cbuf(ctx)->texture &&
          (util_format_is_pure_integer(sgx_cbuf(ctx)->format) ||
           sgx_tex_raw32(sgx_cbuf(ctx)->format))) {
         enum pipe_format f = sgx_cbuf(ctx)->format;
         uint32_t v = color->ui[0];

         if (sgx_tex_raw32(f)) {
            rgba[0] = (v >> 16 & 0xff) / 255.0f;
            rgba[1] = (v >> 8 & 0xff) / 255.0f;
            rgba[2] = (v & 0xff) / 255.0f;
            rgba[3] = (v >> 24) / 255.0f;
         } else {
            for (unsigned c = 0; c < 4; c++)
               rgba[c] = (color->ui[c] & 0xff) / 255.0f;
            if (!util_format_has_alpha(f))
               rgba[3] = 1.0f / 255.0f;
            if (rg_whole) {
               if (!(tm & PIPE_MASK_G))
                  rgba[1] = 0.0f;
               rgba[2] = 0.0f;
            }
         }
      }
      /* (GL's stencil clear value is masked to the buffer's bits: gallium
       * hands it sign-extended from glClearStencil's GLint, and a negative
       * one is sgxws_clear's "leave the stencil" -1: dEQP's
       * depth_stencil_clear.depth_stencil clears 0xffff..c0, reads 0) */
      const float *cv = (buffers & PIPE_CLEAR_COLOR0) ? rgba : black;
      bool depth_on = have_depth && (buffers & PIPE_CLEAR_DEPTH);
      int sv = clear_stencil ? (int)(stencil & 0xff) : -1;

      if (!hold ||
          !lazy_hold(ctx, cv, (float)depth, depth_on, wmask, sv, zs_touched)) {
         if (!hold || begin_frame(ctx, zs_cleared)) {
            unsigned n0 = sgxws_frame_objects(ctx->hw);

            sgxws_clear(ctx->hw, cv, (float)depth, depth_on, wmask, sv);
            ctx->frame_clears += sgxws_frame_objects(ctx->hw) - n0;
         }
      }
   }
   simple_mtx_unlock(&screen->lock);
   /* the SGX544's stencil clear: a quad (sgx544_clear_quad), after the background */
   if (clear_stencil && screen->core->usse == SGX_USSE2)
      sgx544_clear_quad(ctx, PIPE_CLEAR_STENCIL, color, 0.0, stencil);
}

/* The channels a target takes: R8 and RG8 are stored as RGBA8 with B = 0
 * and A = 255 (sgx_tex_bpp), which draws and clears leave as they are. */
static unsigned
target_mask(const struct sgx_context *ctx)
{
   if (!sgx_cbuf(ctx)->texture)
      return PIPE_MASK_RGBA;
   switch (sgx_cbuf(ctx)->format) {
   case PIPE_FORMAT_R8_UNORM:
   case PIPE_FORMAT_R8_UINT:
   case PIPE_FORMAT_R8_SINT:
      return PIPE_MASK_R;
   case PIPE_FORMAT_R8G8_UNORM:
   case PIPE_FORMAT_R8G8_UINT:
   case PIPE_FORMAT_R8G8_SINT:
      return PIPE_MASK_R | PIPE_MASK_G;
   default:
      return PIPE_MASK_RGBA;
   }
}

/* the ISPA depth compare is the GL enum's low bits (STATE.md section 3) */
static uint32_t
depth_func(const struct sgx_context *ctx)
{
   const struct pipe_depth_stencil_alpha_state *dsa =
      ctx->dsa ? &ctx->dsa->base : NULL;

   if (!dsa || !dsa->depth_enabled || !ctx->framebuffer.zsbuf.texture)
      return 0;
   return SGXWS_NEVER + dsa->depth_func; /* PIPE_FUNC_* is GL's order */
}

/* the ISPC word of one face (STATE.md "ISPC"; the ops' codes differ from
 * gallium's) */
static uint32_t
stencil_word(const struct pipe_stencil_state *s)
{
   static const uint8_t op[] = {
      [PIPE_STENCIL_OP_KEEP] = SGX_TA_STENCILOP_KEEP,
      [PIPE_STENCIL_OP_ZERO] = SGX_TA_STENCILOP_ZERO,
      [PIPE_STENCIL_OP_REPLACE] = SGX_TA_STENCILOP_REPLACE,
      [PIPE_STENCIL_OP_INCR] = SGX_TA_STENCILOP_INCR,
      [PIPE_STENCIL_OP_DECR] = SGX_TA_STENCILOP_DECR,
      [PIPE_STENCIL_OP_INVERT] = SGX_TA_STENCILOP_INVERT,
      [PIPE_STENCIL_OP_INCR_WRAP] = SGX_TA_STENCILOP_INCR_WRAP,
      [PIPE_STENCIL_OP_DECR_WRAP] = SGX_TA_STENCILOP_DECR_WRAP,
   };
   uint32_t w;

   sgx_pack(&w, TA_STATE_ISPC, ispc)
   {
      ispc.write_mask = s->writemask;
      ispc.compare_mask = s->valuemask;
      ispc.zpass = op[s->zpass_op];
      ispc.zfail = op[s->zfail_op];
      ispc.sfail = op[s->fail_op];
      ispc.func = s->func; /* PIPE_FUNC_* is GL's order */
   }
   return w;
}

/* does the stencil test write stencil (a later plane pass can't test
 * against what the first one wrote) */
static bool
stencil_writes(const struct pipe_depth_stencil_alpha_state *dsa)
{
   for (unsigned i = 0; i < 2; i++) {
      const struct pipe_stencil_state *s = &dsa->stencil[i];

      if (s->enabled && s->writemask &&
          (s->fail_op != PIPE_STENCIL_OP_KEEP ||
           s->zfail_op != PIPE_STENCIL_OP_KEEP ||
           s->zpass_op != PIPE_STENCIL_OP_KEEP))
         return true;
   }
   return false;
}

static void
build_stencil(const struct sgx_context *ctx, struct sgxws_state *st)
{
   const struct pipe_depth_stencil_alpha_state *dsa =
      ctx->dsa ? &ctx->dsa->base : NULL;

   if (!dsa || !dsa->stencil[0].enabled || !ctx->framebuffer.zsbuf.texture ||
       !util_format_has_stencil(
          util_format_description(ctx->framebuffer.zsbuf.format)))
      return;
   st->stencil = true;
   /* the hardware's first group is the back of gallium's front_ccw sense: with
    * it set, gallium's face 1 (A/B against the DDK, windows and pbuffers) */
   unsigned first = dsa->stencil[1].enabled && ctx->rasterizer &&
                          ctx->rasterizer->base.front_ccw
                       ? 1
                       : 0;

   st->ispc[0] = stencil_word(&dsa->stencil[first]);
   st->stencil_ref[0] = ctx->stencil_ref.ref_value[first];
   if (dsa->stencil[1].enabled) {
      st->two_sided = true;
      st->ispc[1] = stencil_word(&dsa->stencil[!first]);
      st->stencil_ref[1] = ctx->stencil_ref.ref_value[!first];
   }
}

static void
build_state(struct sgx_context *ctx, struct sgxws_state *st)
{
   const struct pipe_rasterizer_state *rs =
      ctx->rasterizer ? &ctx->rasterizer->base : NULL;
   unsigned mask = word_mask(ctx, color_mask(ctx) & target_mask(ctx));

   memset(st, 0, sizeof(*st));
   st->depth_func = depth_func(ctx);
   st->depth_write = st->depth_func && ctx->dsa->base.depth_writemask;
   if (rs && rs->cull_face == PIPE_FACE_BACK)
      st->cull = SGXWS_BACK;
   else if (rs && rs->cull_face == PIPE_FACE_FRONT)
      st->cull = SGXWS_FRONT;
   st->front_ccw = rs ? rs->front_ccw : true;
   /* ISPB color mask: R8 G4 B2 A1 */
   st->color_mask = (mask & PIPE_MASK_R ? 8 : 0) |
                    (mask & PIPE_MASK_G ? 4 : 0) |
                    (mask & PIPE_MASK_B ? 2 : 0) | (mask & PIPE_MASK_A ? 1 : 0);
   struct pipe_viewport_state vp;

   ss_viewport(ctx, &vp);
   memcpy(st->vp_scale, vp.scale, sizeof(st->vp_scale));
   memcpy(st->vp_translate, vp.translate, sizeof(st->vp_translate));
   st->line_width = (rs ? rs->line_width : 1.0f) * sgx_ss(ctx);
   build_stencil(ctx, st);
   /* a later pass of a planar color buffer: the fragments the first pass
    * kept, near enough (depth EQUAL where it wrote depth, else its own test
    * again on the depth it left as it was; a stencil test that writes off, a
    * fragment that failed it there passes here when its depth is equal:
    * docs/GL3.md; one that only reads is the same test again), writing
    * neither */
   if (ctx->rt_later_pass && !lane_ready(ctx)) {
      if (st->depth_func && st->depth_write)
         st->depth_func = SGXWS_NEVER + PIPE_FUNC_EQUAL;
      st->depth_write = false;
      if (st->stencil && stencil_writes(&ctx->dsa->base))
         st->stencil = false;
   }
}

/* The pixels a draw reaches, in the target's memory order: the viewport's
 * rectangle (the hardware clips to the guard band, not to the viewport) and
 * the scissor.  False when that is nothing. */
static bool
build_clip(const struct sgx_context *ctx, struct sgxws_rect *clip)
{
   const struct pipe_rasterizer_state *rs =
      ctx->rasterizer ? &ctx->rasterizer->base : NULL;
   struct pipe_viewport_state svp;
   const struct pipe_viewport_state *vp = &svp;
   unsigned f = sgx_ss(ctx);
   unsigned w = ctx->framebuffer.width * f, h = ctx->framebuffer.height * f;

   ss_viewport(ctx, &svp);
   float x0 = vp->translate[0] - fabsf(vp->scale[0]),
         x1 = vp->translate[0] + fabsf(vp->scale[0]);
   float y0 = vp->translate[1] - fabsf(vp->scale[1]),
         y1 = vp->translate[1] + fabsf(vp->scale[1]);

   clip->x0 = x0 > 0 ? MIN2((unsigned)lrintf(x0), w) : 0;
   clip->y0 = y0 > 0 ? MIN2((unsigned)lrintf(y0), h) : 0;
   clip->x1 = x1 > 0 ? MIN2((unsigned)lrintf(x1), w) : 0;
   clip->y1 = y1 > 0 ? MIN2((unsigned)lrintf(y1), h) : 0;
   if (rs && rs->scissor) {
      clip->x0 = MAX2(clip->x0, ctx->scissor.minx * f);
      clip->y0 = MAX2(clip->y0, ctx->scissor.miny * f);
      clip->x1 = MIN2(clip->x1, ctx->scissor.maxx * f);
      clip->y1 = MIN2(clip->y1, ctx->scissor.maxy * f);
   }
   if (ctx->band_on) {
      clip->x0 = MAX2(clip->x0, ctx->band.x0);
      clip->y0 = MAX2(clip->y0, ctx->band.y0);
      clip->x1 = MIN2(clip->x1, ctx->band.x1);
      clip->y1 = MIN2(clip->y1, ctx->band.y1);
   }
   return clip->x0 < clip->x1 && clip->y0 < clip->y1;
}

/* SGX_BAND_MS: a draw whose program takes at least this long over its
 * pixels (px_cost at SGX_BAND_PS picoseconds an instruction and pixel: 1.22
 * ns measured for a 1024-sample cube prefilter on an SGX545) goes as pieces
 * of a quarter of that each, bands of rows, then columns too, a render a
 * piece, so no one render runs past the job timeout (#657).  0: never.
 * Only a draw of a few vertices, no capture and no occlusion query: its
 * vertices go again with each piece */
DEBUG_GET_ONCE_NUM_OPTION(sgx_band_ms, "SGX_BAND_MS", 1000)
DEBUG_GET_ONCE_NUM_OPTION(sgx_band_ps, "SGX_BAND_PS", 1250)

static unsigned
band_count(const struct sgx_context *ctx, const struct sgx_pipe_shader *fs,
           const struct sgxws_rect *clip,
           const struct pipe_draw_start_count_bias *draws, unsigned num_draws)
{
   int64_t ms = debug_get_option_sgx_band_ms();
   unsigned w = clip->x1 - clip->x0, h = clip->y1 - clip->y0;
   unsigned most = (w / 16) * (h / 16);

   if (ms <= 0 || !fs->px_cost || ctx->num_so_targets || ctx->occlusion ||
       num_draws != 1 || draws[0].count > 64 || most < 2)
      return 1;
   double ns =
      (double)w * h * fs->px_cost * debug_get_option_sgx_band_ps() / 1000.0;

   if (ns < ms * 1e6)
      return 1;
   return MIN2((unsigned)ceil(ns / (ms * 1e6 / 4)), most);
}

/* The color epilogue of a draw into the bound color buffer: its blend,
 * then its color mask (sgxws_blend).  False when it needs neither. */
bool
sgx_draw_color_epilogue(const struct sgx_context *ctx, struct sgxws_blend *epi)
{
   bool has_alpha = util_format_has_alpha(sgx_cbuf(ctx)->format);
   unsigned mask = color_mask(ctx) & target_mask(ctx);
   unsigned br = sgx_blend_rt(ctx->blend, ctx->rt_index);

   enum pipe_format cf = sgx_cbuf(ctx)->format;
   /* (a float planar target too: a word a plane, F32, not blended).
    * RGB565 is packed into one word by pack_565_outputs, but it is NOT an
    * integer target: its word keeps the DDK's BGRA byte order and the PBE
    * blends it as RGBA8888, so src_over must stay in hardware. */
   bool int_rt = util_format_is_pure_integer(cf) || sgx_tex_raw32(cf);

   /* an integer target isn't blended (GL); its packed word is masked by
    * byte, an R32 word being all of R.  An sRGB one is blended by the
    * program, in linear (lower_srgb_output) */
   if (ctx->blend && ctx->blend->enable[br] && !int_rt &&
       !util_format_is_srgb(cf))
      *epi = ctx->blend->hw[br][has_alpha];
   if (int_rt && sgx_tex_raw32(cf))
      mask = word_mask(ctx, mask);
   else if (int_rt && !has_alpha)
      mask &= ~PIPE_MASK_A; /* the 1 it was created and cleared with */
   if (!has_alpha && !int_rt)
      mask |= PIPE_MASK_A;
   /* A window's X byte takes whatever alpha came out.  A texture's is read
    * as alpha where it's sampled, so it keeps the 1 it was created and
    * cleared with: the blend's alpha is the tile's (tile * 1 + color * 0) */
   if (!has_alpha && !int_rt &&
       sgx_resource(sgx_cbuf(ctx)->texture)->texture) {
      if (!epi->blend) {
         epi->blend = 1;
         epi->c1 = SGXWS_BS_ZERO | SGXWS_BS_INV;
         epi->c2 = SGXWS_BS_ZERO;
         epi->cop = SGXWS_BOP_ADD;
      }
      epi->aop = SGXWS_BOP_ADD;
      epi->atrade = 0;
      if (epi->constant) {
         epi->fsa = SGXWS_BF_ZERO;
         epi->fda = SGXWS_BF_ONE;
      } else {
         /* with swap the tile is the first source */
         epi->a1 = epi->swap ? SGXWS_BS_ZERO | SGXWS_BS_INV : SGXWS_BS_ZERO;
         epi->a2 = epi->swap ? SGXWS_BS_ZERO : SGXWS_BS_ZERO | SGXWS_BS_INV;
      }
   }
   /* bytes of the packed BGRA8 color */
   epi->wmask = (mask & PIPE_MASK_B ? 1 : 0) | (mask & PIPE_MASK_G ? 2 : 0) |
               (mask & PIPE_MASK_R ? 4 : 0) | (mask & PIPE_MASK_A ? 8 : 0);
   return epi->blend || epi->wmask != 0xf;
}

unsigned
sgx_draw_kept_channels(const struct sgx_context *ctx)
{
   unsigned target = word_mask(ctx, target_mask(ctx));
   unsigned written = word_mask(ctx, color_mask(ctx) & target_mask(ctx));

   return written ? target & ~written : 0;
}

void
sgx_draw_build_state(struct sgx_context *ctx, struct sgxws_state *st)
{
   build_state(ctx, st);
   /* the pixels the draw may reach: a render walks only the tiles its draws' clips reach */
   build_clip(ctx, &st->clip);
}

static const float *
constant_data(struct sgx_context *ctx, mesa_shader_stage stage)
{
   struct pipe_constant_buffer *cb = &ctx->constants[stage];

   if (cb->user_buffer)
      return (const float *)((const uint8_t *)cb->user_buffer +
                             cb->buffer_offset);
   if (cb->buffer)
      return (const float *)((const uint8_t *)sgx_resource(cb->buffer)->data +
                             cb->buffer_offset);
   return NULL;
}

const void *
sgx_draw_constants(struct sgx_context *ctx, mesa_shader_stage stage)
{
   return constant_data(ctx, stage);
}

/* primitives the hardware doesn't have, drawn as lists of triangles or lines
 * (desktop GL's quads, quad strips and polygons too).  The adjacency forms
 * too, without their adjacent vertices, wherever the CPU reads the indices
 * anyway; zc_draw_resident gives the lists' to the VDM as they are */
static bool
expanded_prim(enum mesa_prim mode)
{
   return mode == MESA_PRIM_TRIANGLE_FAN || mode == MESA_PRIM_LINE_STRIP ||
          mode == MESA_PRIM_LINE_LOOP || mode == MESA_PRIM_QUADS ||
          mode == MESA_PRIM_QUAD_STRIP || mode == MESA_PRIM_POLYGON ||
          mode == MESA_PRIM_LINES_ADJACENCY ||
          mode == MESA_PRIM_LINE_STRIP_ADJACENCY ||
          mode == MESA_PRIM_TRIANGLES_ADJACENCY ||
          mode == MESA_PRIM_TRIANGLE_STRIP_ADJACENCY;
}

/* how many vertices the list has (the count already trimmed to whole
 * primitives) */
static unsigned
expanded_count(enum mesa_prim mode, unsigned count)
{
   switch (mode) {
   case MESA_PRIM_TRIANGLE_FAN:
   case MESA_PRIM_POLYGON:
      return (count - 2) * 3;
   case MESA_PRIM_TRIANGLE_STRIP:
      return (count - 2) * 3;
   case MESA_PRIM_LINE_STRIP:
      return 2 * (count - 1);
   case MESA_PRIM_LINE_LOOP:
      return 2 * count;
   case MESA_PRIM_QUADS:
      return count / 4 * 6;
   case MESA_PRIM_QUAD_STRIP:
      return (count / 2 - 1) * 6;
   case MESA_PRIM_LINES_ADJACENCY:
      return count / 4 * 2;
   case MESA_PRIM_LINE_STRIP_ADJACENCY:
      return 2 * (count - 3);
   case MESA_PRIM_TRIANGLES_ADJACENCY:
      return count / 6 * 3;
   case MESA_PRIM_TRIANGLE_STRIP_ADJACENCY:
      return (count - 4) / 2 * 3;
   default:
      return count;
   }
}

/* the list's i-th vertex, as an offset into the draw */
static unsigned
expanded_vertex(enum mesa_prim mode, unsigned i, unsigned out_count)
{
   switch (mode) {
   case MESA_PRIM_TRIANGLE_FAN:
   case MESA_PRIM_POLYGON:
      return i % 3 == 0 ? 0 : i / 3 + i % 3;
   /* a quad's two triangles keep its winding and both end on its last
    * vertex, GL's provoking vertex for quads: 0 1 3, 1 2 3 */
   case MESA_PRIM_QUADS: {
      static const uint8_t quad[6] = {0, 1, 3, 1, 2, 3};
      return i / 6 * 4 + quad[i % 6];
   }
   /* a strip's quad is 2q, 2q+1, 2q+3, 2q+2 around, its last vertex 2q+3:
    * 0 1 3, 2 0 3 */
   case MESA_PRIM_QUAD_STRIP: {
      static const uint8_t quad[6] = {0, 1, 3, 2, 0, 3};
      return i / 6 * 2 + quad[i % 6];
   }
   /* a strip's triangle t is t, t+1, t+2, its odd ones t+1, t, t+2 (GL's
    * order, so every triangle keeps the strip's winding) */
   case MESA_PRIM_TRIANGLE_STRIP: {
      static const uint8_t odd[3] = {1, 0, 2};
      return i / 3 + (i / 3 & 1 ? odd[i % 3] : i % 3);
   }
   case MESA_PRIM_LINE_STRIP:
      return (i + 1) / 2;
   case MESA_PRIM_LINE_LOOP:
      return i == out_count - 1 ? 0 : (i + 1) / 2;
   /* the adjacency forms' own vertices (GL 3.2 §2.6.1): line l is 4l+1,
    * 4l+2 (a strip's l+1, l+2); triangle t 6t, 6t+2, 6t+4; a strip's
    * 2t, 2t+2, 2t+4, its odd ones 2t+2, 2t, 2t+4 */
   case MESA_PRIM_LINES_ADJACENCY:
      return i / 2 * 4 + 1 + i % 2;
   case MESA_PRIM_LINE_STRIP_ADJACENCY:
      return i / 2 + 1 + i % 2;
   case MESA_PRIM_TRIANGLES_ADJACENCY:
      return i / 3 * 6 + i % 3 * 2;
   case MESA_PRIM_TRIANGLE_STRIP_ADJACENCY: {
      static const uint8_t odd[3] = {2, 0, 4};
      return i / 3 * 2 + (i / 3 & 1 ? odd[i % 3] : i % 3 * 2);
   }
   default:
      return i;
   }
}

/* An indexed draw's n indices as 16-bit offsets from the lowest, and the
 * lowest and highest with the bias (false when they span 64K or more): one
 * pass for the range (none when the state tracker found it, bounds) and one
 * to rebase, each for the one index size */
#define REBASE(T)                                                              \
   do {                                                                        \
      const T *s = (const T *)indices + draw->start;                           \
      for (unsigned i = 0; i < n && !bounds; i++) {                            \
         rmin = MIN2(rmin, s[i]);                                              \
         rmax = MAX2(rmax, s[i]);                                              \
      }                                                                        \
      if (rmax - rmin >= 65536)                                                \
         return false;                                                         \
      for (unsigned i = 0; i < n; i++)                                         \
         ix[i] = (uint16_t)(s[i] - rmin);                                      \
   } while (0)

static bool
rebase_indices(const struct pipe_draw_info *info, const void *indices,
               const struct pipe_draw_start_count_bias *draw, unsigned n,
               bool bounds, uint16_t *ix, unsigned *lo, unsigned *hi)
{
   uint32_t rmin, rmax;

   /* (a range of 64K or more given for indices that may span less) */
   bounds = bounds && info->max_index - info->min_index < 65536;
   rmin = bounds ? info->min_index : ~0u;
   rmax = bounds ? info->max_index : 0;

   switch (info->index_size) {
   case 1:
      REBASE(uint8_t);
      break;
   case 2:
      REBASE(uint16_t);
      break;
   default:
      REBASE(uint32_t);
      break;
   }
   *lo = rmin + draw->index_bias;
   *hi = rmax + draw->index_bias;
   return true;
}
#undef REBASE

/* where one vertex element comes from */
struct fetch {
   const uint8_t *base;
   uint32_t stride;
   enum pipe_format format;
   unsigned dwords; /* dwords it fills in the vertex */
   bool defaults;   /* missing components 0, 0, 0, 1 (compiled shaders) */
   /* the bytes as they are, for a vertex shader that unpacks them
    * (zero-copy: sgx_screen.zero_copy, sgx_pipe_shader.vtx_fmt): raw_bytes of
    * them */
   bool raw;
   unsigned raw_bytes;
   /* gl_VertexID (sgx_program.c lower_vertex_id): no buffer, the vertex's
    * index itself, an integer's bits or a float (vertex_id_int) */
   bool vertex_id, vertex_id_int;
   /* transform feedback's slot input: filled by xfb_draw, not fetched */
   bool xfb_slot;
   bool prim_id; /* the primitive's number (flat_draw), else 0 */
   bool prim_id_int;
   /* the spill input: filled by spill_vertex, not fetched */
   bool spill_slot;
   struct sgx_resource *res; /* the buffer, NULL for client memory */
   uint32_t offset;          /* where in it */
   unsigned vb;              /* its vertex buffer binding */
   /* an instanced element: its divisor, and its stride from one instance's
    * value to the next (batch_draw) */
   unsigned divisor;
   uint32_t inst_stride;
};

static bool
setup_fetch(struct sgx_context *ctx, unsigned e, struct fetch *f)
{
   const struct pipe_vertex_element *ve;
   const struct pipe_vertex_buffer *vb;

   if (!ctx->velems || e >= ctx->velems->num_elements)
      return false;
   ve = &ctx->velems->elements[e];
   if (ve->vertex_buffer_index >= ctx->num_vertex_buffers)
      return false;
   vb = &ctx->vertex_buffers[ve->vertex_buffer_index];
   f->vb = ve->vertex_buffer_index;
   f->res = NULL;
   f->raw = false;
   f->vertex_id = false;
   f->xfb_slot = false;
   f->spill_slot = false;
   f->prim_id = false;
   if (vb->is_user_buffer) {
      f->base = vb->buffer.user;
   } else if (vb->buffer.resource) {
      f->res = sgx_resource(vb->buffer.resource);
      f->base = f->res->data;
   } else {
      return false;
   }
   f->offset = vb->buffer_offset + ve->src_offset;
   /* an instanced element is one value for the whole draw, as each instance
    * is a draw of its own (sgx_draw_vbo): GL's element
    * base instance + instance / divisor */
   if (ve->instance_divisor)
      f->offset += (ctx->base_instance + ctx->instance / ve->instance_divisor) *
                   ve->src_stride;
   f->stride = ve->instance_divisor ? 0 : ve->src_stride;
   f->divisor = ve->instance_divisor;
   f->inst_stride = ve->src_stride;
   f->base += f->offset;
   f->format = ve->src_format;
   return true;
}

/* gl_VertexID's input: the index into the buffers, the base vertex in it
 * (each path hands fetch_vertex/fetch_range the buffer index), as (id, 0, 0,
 * 1).  A nonzero stride and no resource: the vertex cache leaves it alone */
static void
setup_vertex_id(struct fetch *f, bool ints)
{
   memset(f, 0, sizeof(*f));
   f->vertex_id = true;
   f->vertex_id_int = ints;
   f->format = PIPE_FORMAT_R32_FLOAT;
   f->stride = 4;
}

/* transform feedback's slot input (sgx_program.c setup_xfb): xfb_draw
 * writes each vertex's number in it */
static void
setup_xfb_slot(struct fetch *f)
{
   memset(f, 0, sizeof(*f));
   f->xfb_slot = true;
   f->format = PIPE_FORMAT_R32_UINT;
   f->stride = 4;
}

/* the spill input (sgx_program.c, sgx_pipe_shader.spill_slot): filled by
 * spill_vertex */
static void
setup_spill_slot(struct fetch *f)
{
   memset(f, 0, sizeof(*f));
   f->spill_slot = true;
   f->format = PIPE_FORMAT_R32G32B32A32_UINT;
   f->stride = 16;
}

/* the fragment shader's gl_PrimitiveID input (sgx_program.c
 * add_primitive_id): flat_draw writes each primitive's number in it */
static void
setup_prim_id(struct fetch *f, bool ints)
{
   memset(f, 0, sizeof(*f));
   f->prim_id = true;
   f->prim_id_int = ints;
   f->format = PIPE_FORMAT_R32_UINT;
   f->stride = 4;
}

/* primitive prim of flat_draw's list, as gl_PrimitiveID counts it: a quad
 * is two of its triangles, a polygon one primitive */
static void
prim_id_input(const struct fetch *f, enum mesa_prim mode, unsigned prim,
              uint32_t *out)
{
   unsigned id = mode == MESA_PRIM_QUADS || mode == MESA_PRIM_QUAD_STRIP
                    ? prim / 2
                 : mode == MESA_PRIM_POLYGON ? 0
                                             : prim;

   out[0] = f->prim_id_int ? id : fui((float)id);
   out[1] = out[2] = 0;
   out[3] = f->prim_id_int ? 1 : fui(1.0f);
}

/* bytes bytes from src to dst, a constant size each for the common ones so
 * the copy is inlined: a libc call a vertex costs more, and its cost moves
 * with where the code lands */
static inline void
copy_bytes(void *dst, const void *src, unsigned bytes)
{
   switch (bytes) {
   case 4:
      memcpy(dst, src, 4);
      break;
   case 8:
      memcpy(dst, src, 8);
      break;
   case 12:
      memcpy(dst, src, 12);
      break;
   case 16:
      memcpy(dst, src, 16);
      break;
   default:
      memcpy(dst, src, bytes);
      break;
   }
}

static void
fetch_vertex(const struct fetch *f, unsigned index, uint32_t *out)
{
   const uint8_t *src = f->base + (size_t)index * f->stride;
   float v[4] = {0, 0, 0, 1};

   if (f->xfb_slot || f->spill_slot || f->prim_id) {
      out[0] = out[1] = out[2] = out[3] = 0;
      return;
   }
   if (f->vertex_id) {
      out[0] = f->vertex_id_int ? index : fui((float)index);
      out[1] = out[2] = 0;
      out[3] = f->vertex_id_int ? 1 : fui(1.0f);
      return;
   }

   if (f->raw) {
      copy_bytes(out, src, f->raw_bytes);
      return;
   }
   if (!f->defaults && (f->format == PIPE_FORMAT_R32G32_FLOAT ||
                        f->format == PIPE_FORMAT_R32G32B32_FLOAT ||
                        f->format == PIPE_FORMAT_R32G32B32A32_FLOAT)) {
      copy_bytes(out, src, f->dwords * 4);
      return;
   }
   if (f->format == PIPE_FORMAT_R32G32B32A32_FLOAT)
      memcpy(v, src, 16);
   else if (f->format == PIPE_FORMAT_R32G32B32_FLOAT)
      memcpy(v, src, 12);
   else if (f->format == PIPE_FORMAT_R32G32_FLOAT)
      memcpy(v, src, 8);
   else if (f->format == PIPE_FORMAT_R32_FLOAT)
      memcpy(v, src, 4);
   else if (f->format == PIPE_FORMAT_B8G8R8A8_UNORM) {
      v[0] = src[2] / 255.0f;
      v[1] = src[1] / 255.0f;
      v[2] = src[0] / 255.0f;
      v[3] = src[3] / 255.0f;
   } else {
      float t[4];
      unsigned n = util_format_get_nr_components(f->format);

      /* a pure integer format unpacks to integers (glVertexAttribIPointer),
       * and its missing w is the integer 1 */
      if (util_format_is_pure_integer(f->format))
         v[3] = uif(1);
      util_format_unpack_rgba(f->format, t, src, 1);
      memcpy(v, t, n * sizeof(float));
   }
   copy_bytes(out, v, f->dwords * 4);
}

static uint32_t
get_index(const struct pipe_draw_info *info, const void *indices, unsigned i)
{
   switch (info->index_size) {
   case 1:
      return ((const uint8_t *)indices)[i];
   case 2:
      return ((const uint16_t *)indices)[i];
   default:
      return ((const uint32_t *)indices)[i];
   }
}

/* element f of vertices first .. first + n - 1 into dst, vertex_dwords
 * apart: the common formats (f32 x 1-4, RGBA8/BGRA8 unorm, s16 x 2 scaled) go
 * without a call per vertex */
static void
fetch_range(const struct fetch *f, unsigned first, unsigned n, uint32_t *dst,
            unsigned vertex_dwords)
{
   static float unorm8[256];
   const uint8_t *src = f->base + (size_t)first * f->stride;
   float *o = (float *)dst;

   if (!f->defaults || f->vertex_id) {
      for (unsigned i = 0; i < n; i++)
         fetch_vertex(f, first + i, dst + i * vertex_dwords);
      return;
   }
   /* the size switch out of the loop (copy_bytes) */
   if (f->raw) {
      switch (f->raw_bytes) {
      case 4:
         for (unsigned i = 0; i < n; i++, src += f->stride, o += vertex_dwords)
            memcpy(o, src, 4);
         return;
      case 8:
         for (unsigned i = 0; i < n; i++, src += f->stride, o += vertex_dwords)
            memcpy(o, src, 8);
         return;
      case 12:
         for (unsigned i = 0; i < n; i++, src += f->stride, o += vertex_dwords)
            memcpy(o, src, 12);
         return;
      case 16:
         for (unsigned i = 0; i < n; i++, src += f->stride, o += vertex_dwords)
            memcpy(o, src, 16);
         return;
      default:
         for (unsigned i = 0; i < n; i++, src += f->stride, o += vertex_dwords)
            memcpy(o, src, f->raw_bytes);
         return;
      }
   }
   switch (f->format) {
   case PIPE_FORMAT_R32G32B32A32_FLOAT:
      for (unsigned i = 0; i < n; i++, src += f->stride, o += vertex_dwords)
         memcpy(o, src, 16);
      return;
   case PIPE_FORMAT_R32G32B32_FLOAT:
      for (unsigned i = 0; i < n; i++, src += f->stride, o += vertex_dwords) {
         memcpy(o, src, 12);
         o[3] = 1.0f;
      }
      return;
   case PIPE_FORMAT_R32G32_FLOAT:
      for (unsigned i = 0; i < n; i++, src += f->stride, o += vertex_dwords) {
         memcpy(o, src, 8);
         o[2] = 0.0f;
         o[3] = 1.0f;
      }
      return;
   case PIPE_FORMAT_R32_FLOAT:
      for (unsigned i = 0; i < n; i++, src += f->stride, o += vertex_dwords) {
         memcpy(o, src, 4);
         o[1] = o[2] = 0.0f;
         o[3] = 1.0f;
      }
      return;
   case PIPE_FORMAT_R8G8B8A8_UNORM:
   case PIPE_FORMAT_B8G8R8A8_UNORM: {
      unsigned r = f->format == PIPE_FORMAT_B8G8R8A8_UNORM ? 2 : 0;

      if (unorm8[255] != 1.0f)
         for (unsigned i = 0; i < 256; i++)
            unorm8[i] = i / 255.0f;
      for (unsigned i = 0; i < n; i++, src += f->stride, o += vertex_dwords) {
         o[0] = unorm8[src[r]];
         o[1] = unorm8[src[1]];
         o[2] = unorm8[src[2 - r]];
         o[3] = unorm8[src[3]];
      }
      return;
   }
   /* glamor's (GL_SHORT and GL_UNSIGNED_SHORT, not normalized) */
   case PIPE_FORMAT_R16G16_SSCALED:
   case PIPE_FORMAT_R16G16B16_SSCALED:
   case PIPE_FORMAT_R16G16B16A16_SSCALED: {
      unsigned nc = util_format_get_nr_components(f->format);

      for (unsigned i = 0; i < n; i++, src += f->stride, o += vertex_dwords) {
         int16_t v[4] = {0, 0, 0, 1};

         memcpy(v, src, nc * 2);
         o[0] = v[0];
         o[1] = v[1];
         o[2] = v[2];
         o[3] = v[3];
      }
      return;
   }
   case PIPE_FORMAT_R16G16_USCALED:
      for (unsigned i = 0; i < n; i++, src += f->stride, o += vertex_dwords) {
         uint16_t v[2];

         memcpy(v, src, 4);
         o[0] = v[0];
         o[1] = v[1];
         o[2] = 0.0f;
         o[3] = 1.0f;
      }
      return;
   default:
      for (unsigned i = 0; i < n; i++)
         fetch_vertex(f, first + i, dst + i * vertex_dwords);
      return;
   }
}

/* every element of vertices first .. first + n - 1, packed */
static void
fetch_vertices(const struct fetch *f, unsigned n_fetch, unsigned first,
               unsigned n, uint32_t *v, unsigned vertex_dwords)
{
   unsigned off = 0;

   for (unsigned e = 0; e < n_fetch; e++) {
      fetch_range(&f[e], first, n, v + off, vertex_dwords);
      off += f[e].dwords;
   }
}

static uint16_t *
index_staging(struct sgx_context *ctx, unsigned n)
{
   if (n > ctx->idx_staging_size) {
      free(ctx->idx_staging);
      ctx->idx_staging_size = MAX2(n, 16384);
      ctx->idx_staging = malloc(ctx->idx_staging_size * 2);
      if (!ctx->idx_staging)
         ctx->idx_staging_size = 0;
   }
   return ctx->idx_staging;
}

static uint32_t *
staging(struct sgx_context *ctx, size_t dwords)
{
   if (dwords * 4 > ctx->staging_size) {
      free(ctx->staging);
      ctx->staging_size = MAX2(dwords * 4, 64 * 1024);
      /* zeroed once: a raw input fills only its bytes of its four words,
       * and the words past them reach the GPU with the vertex */
      ctx->staging = calloc(1, ctx->staging_size);
      if (!ctx->staging)
         ctx->staging_size = 0;
   }
   return ctx->staging;
}

/* uniform block n of a stage for this draw (load_ubo's block n, which st
 * binds as constant buffer 1 + n): where its copy's address goes (sa: an
 * index into the program's constants, -1 none; mem: a word of its memory
 * block, 0 none). An unbound block reads as zeros */
static void
record_ubo(struct sgx_context *ctx, mesa_shader_stage stage, unsigned n,
           int sa, unsigned mem)
{
   static const uint32_t zeros[4];
   const struct pipe_constant_buffer *cb = &ctx->ubos[stage][n];
   struct sgxws_ubo *u;

   if (ctx->n_draw_ubos == SGXWS_MAX_UBOS)
      return;
   u = &ctx->draw_ubos[ctx->n_draw_ubos++];
   memset(u, 0, sizeof(*u));
   u->fs = stage == MESA_SHADER_FRAGMENT;
   u->sa = sa;
   u->mem = mem;
   u->data = zeros;
   u->bytes = sizeof(zeros);
   if (cb->user_buffer) {
      u->data = (const uint8_t *)cb->user_buffer + cb->buffer_offset;
      u->bytes = cb->buffer_size;
   } else if (cb->buffer) {
      struct sgx_resource *res = sgx_resource(cb->buffer);
      unsigned size = cb->buffer->width0;

      if (!res->data || cb->buffer_offset >= size)
         return;
      u->data = (const uint8_t *)res->data + cb->buffer_offset;
      u->bytes = MIN2(cb->buffer_size, size - cb->buffer_offset);
      /* copied once a frame while nothing writes it (gen counts the write
       * maps; one still open may write more) */
      if (!res->write_maps)
         u->key = (uint64_t)res->uid << 32 | res->gen;
   }
   u->bytes = MIN2(u->bytes, (unsigned)SGX_UBO_BYTES);
}

/* a texelFetch reads the texel at an explicit level, whatever the bound
 * sampler filters or wraps (the compiler's sgx_lower_tex puts the coordinate
 * at the texel's center) */
static const struct pipe_sampler_state fetch_sampler = {
   .wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
   .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
   .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
   .min_img_filter = PIPE_TEX_FILTER_NEAREST,
   .mag_img_filter = PIPE_TEX_FILTER_NEAREST,
   .min_mip_filter = PIPE_TEX_MIPFILTER_NEAREST,
   .max_lod = 1000.0f,
};
/* A program's dependent samples' texture state: each block's 4 DOUTT words in
 * SA, block[so->dep_sa[j] - first] (first: the SA register block[0] goes
 * to); the units read into *sampled from bit `bit` (sampled_view). False
 * when a unit has no texture the GPU can sample: the draw is skipped. */
static bool
dep_states(struct sgx_context *ctx, const struct sgx_pipe_shader *so,
           struct pipe_sampler_view *const *views,
           struct pipe_sampler_state *const *samplers, uint32_t *block,
           unsigned first, uint64_t *sampled, unsigned bit)
{
   for (unsigned j = 0; j < so->n_deps; j++) {
      unsigned unit = so->dep_sampler[j];
      struct pipe_sampler_view *view =
         unit < PIPE_MAX_SAMPLERS ? views[unit] : NULL;
      uint32_t *w = &block[so->dep_sa[j] - first];
      /* the color buffer's alpha plane (blend_plane): a view of its level
       * and layer, read with fetch_sampler */
      struct pipe_sampler_view rt_view;

      if (unit == SGX_RT_ALPHA_UNIT && !so->prog.vertex &&
          sgx_cbuf(ctx)->texture) {
         const struct pipe_surface *cb = sgx_cbuf(ctx);

         memset(&rt_view, 0, sizeof(rt_view));
         rt_view.texture = cb->texture;
         rt_view.format = cb->format;
         rt_view.target = PIPE_TEXTURE_2D;
         rt_view.u.tex.first_level = rt_view.u.tex.last_level = cb->level;
         rt_view.u.tex.first_layer = rt_view.u.tex.last_layer =
            cb->first_layer + ctx->rt_layer;
         rt_view.swizzle_r = PIPE_SWIZZLE_X;
         rt_view.swizzle_g = PIPE_SWIZZLE_Y;
         rt_view.swizzle_b = PIPE_SWIZZLE_Z;
         rt_view.swizzle_a = PIPE_SWIZZLE_W;
         view = &rt_view;
      }

      if (!view || !sgx_resource_sampleable(sgx_resource(view->texture))) {
         SGX_DBG(DRAW,
                 "%ssampler %u: no texture the GPU can sample, draw skipped\n",
                 so->prog.vertex ? "vertex " : "", unit);
         return false;
      }
      /* (a texelFetch: fetch_sampler) */
      bool s16 = so->srgb16 >> unit & 1;

      sgx_tex_words(view, so->dep_fetch[j] ? &fetch_sampler : samplers[unit],
                    w, so->srgb_near >> unit & 1, s16);
      /* a read of plane c of an RG32 / RGBA32 texture or a decoded sRGB
       * copy: c planes on (T2 is the address, unshifted) */
      if (so->dep_plane[j])
         w[2] += so->dep_plane[j] *
                 (uint32_t)(s16 ? sgx_tex_srgb16_stride(view->texture)
                                : sgx_tex_plane_stride(view->texture));
      /* an F16 texel: the whole T3, as for a PDS sample's, but a volume's
       * depth */
      if (so->dep_f16[j])
         w[3] = 0x01028800u | (w[3] & SGX_TEX_T3_DEPTH);
      sgx_resource(view->texture)->use_seq = sgxws_next_seq(ctx->hw);
      if (view != &rt_view)
         *sampled |= 1ull << (bit + unit);
      SGX_DBG(
         DRAW,
         "  %sdependent sample %u: unit %u %s %ux%u target %u levels %u, state sa%u %08x %08x %08x %08x\n",
         so->prog.vertex ? "vertex " : "", j, unit,
         util_format_short_name(view->format), view->texture->width0,
         view->texture->height0, view->texture->target,
         view->texture->last_level + 1, so->dep_sa[j], w[0], w[1], w[2], w[3]);
   }
   return true;
}

/* the views bound to a stage's units (the vertex stage's: sgx_vtf) */
static struct pipe_sampler_view **
stage_views(struct sgx_context *ctx, mesa_shader_stage stage)
{
   return stage == MESA_SHADER_VERTEX ? sgx_vtx_views(ctx) : ctx->views;
}

/* a bit of sgx_draw_vbo_impl's sampled mask: its view */
static struct pipe_sampler_view *
sampled_view(struct sgx_context *ctx, unsigned bit)
{
   return bit >= 32 ? ctx->vs_views[bit - 32] : ctx->views[bit];
}

/* a buffer texture's size in texels (textureSize, and lower_tbo's bound) */
static unsigned
tbo_texels(const struct pipe_sampler_view *view)
{
   unsigned bpp = util_format_get_blocksize(view->format);
   unsigned end = view->texture->width0;
   unsigned off = MIN2(view->u.buf.offset, end);

   if (!bpp || !sgx_tbo_format(view->format))
      return 0;
   return MIN2(MIN2(view->u.buf.size, end - off) / bpp, SGX_TBO_MAX_TEXELS);
}

/* a buffer texture's first texel in the buffer's device copy, for lower_tbo
 * (made if need be: without one, tbo_failed skips the draw); the buffer is
 * marked with the kick that reads it once the draw is in (sgx_draw_vbo_impl) */
static uint32_t
tbo_address(struct sgx_context *ctx, const struct pipe_sampler_view *view)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   struct sgx_resource *res;
   bool ok;

   if (!view || view->target != PIPE_BUFFER || !tbo_texels(view))
      return 0;
   res = sgx_resource(view->texture);
   simple_mtx_lock(&screen->lock);
   ok = sgx_buffer_vbo(ctx, res, view->u.buf.offset, view->u.buf.size);
   simple_mtx_unlock(&screen->lock);
   if (!ok || ctx->n_draw_tbos == ARRAY_SIZE(ctx->draw_tbos)) {
      ctx->tbo_failed = true;
      return 0;
   }
   ctx->draw_tbos[ctx->n_draw_tbos++] = res;
   return res->vbo.va + view->u.buf.offset;
}

/* a compiled shader's constants: sa[base + slot] = constant buffer 0 float k */
static void
fill_consts(struct sgx_context *ctx, mesa_shader_stage stage,
            const struct sgx_pipe_shader *so, uint32_t *block, unsigned base,
            uint32_t *mem)
{
   const float *cb = constant_data(ctx, stage);
   unsigned avail = ctx->constants[stage].buffer_size / 4;
   /* a geometry pass: the geometry shader's uniforms after the vertex
    * shader's */
   const float *gcb =
      so->gs_pass ? constant_data(ctx, MESA_SHADER_GEOMETRY) : NULL;
   unsigned gavail =
      so->gs_pass ? ctx->constants[MESA_SHADER_GEOMETRY].buffer_size / 4 : 0;

   /* F16 halves and C10 channels share a slot (or a word of the memory
    * block, filled the same way; mem is mem_dwords long) */
   for (unsigned i = 0; i < so->n_consts; i++) {
      const struct sgx_const *k = &so->consts[i];

      if (k->fmt == 1)
         continue;
      if (k->slot != 0xffff)
         block[base + k->slot] = 0;
      if (k->mem && mem)
         mem[k->mem] = 0;
   }
   for (unsigned i = 0; i < so->n_consts; i++) {
      const struct sgx_const *k = &so->consts[i];
      float v = cb && k->k < avail ? cb[k->k] : 0.0f;
      if (so->gs_pass && k->k >= so->gs_ubase && k->k < SGX_K_COVERAGE)
         v = gcb && k->k - so->gs_ubase < gavail ? gcb[k->k - so->gs_ubase]
                                                 : 0.0f;
      /* the shader's own uniforms (under the driver's constants) skip the
       * driver's: a draw fills every one of them */
      if (k->k < SGX_K_COVERAGE)
         goto uniform;

      /* a texture's size (sgx_program.c lower_txs) */
      if (k->k >= SGX_K_TEXSIZE &&
          k->k < SGX_K_TEXSIZE + 2 * SGX_K_TEXSIZE_UNITS) {
         const struct pipe_sampler_view *view =
            stage_views(ctx, stage)[(k->k - SGX_K_TEXSIZE) / 2];

         v = !view ? 1.0f
             : (k->k - SGX_K_TEXSIZE) & 1
                ? (float)u_minify(view->texture->height0,
                                  view->u.tex.first_level)
                : (float)u_minify(view->texture->width0,
                                  view->u.tex.first_level);
      }
      /* 1 / the color buffer's size (sgx_program.c blend_plane) */
      if (k->k == SGX_K_RT_SIZE || k->k == SGX_K_RT_SIZE + 1) {
         const struct pipe_surface *cb = sgx_cbuf(ctx);

         v = !cb->texture ? 1.0f
             : 1.0f / (k->k == SGX_K_RT_SIZE
                          ? u_minify(cb->texture->width0, cb->level)
                          : u_minify(cb->texture->height0, cb->level));
      }
      /* gl_InstanceID (sgx_program.c lower_instance_id) */
      if (stage == MESA_SHADER_VERTEX && k->k == SGX_K_INSTANCE)
         v = (float)ctx->instance;
        /* the sample coverage's emulated mask, a float a bit of the 2x2 lattice
         * (sgx_program.c lower_coverage), and whether alpha is to coverage */
        if (k->k >= SGX_K_COVERAGE && k->k < SGX_K_COVERAGE + 4) {
           unsigned n = sgx_ss(ctx) > 1 ? 4 : sgx_frame_samples(ctx),
                    all = (1u << n) - 1;

           v = (ctx->sample_mask & all) >> (k->k - SGX_K_COVERAGE) & 1 ? 1.0f
                                                                      : 0.0f;
        }
        if (k->k == SGX_K_COVERAGE + 4)
           v = ctx->blend && ctx->blend->base.alpha_to_coverage ? 1.0f : 0.0f;
        /* the polygon offset's constant term (the compiler's
         * lower_poly_offset) */
        if (k->k == SGX_K_POLYOFF)
           v = ctx->poly_off;
        /* the depth clamp's (sgx_program.c lower_dclamp_vs/_fs): z's
         * viewport scale and translate, then the depth range's min and max */
        if (k->k == SGX_K_DCLAMP || k->k == SGX_K_DCLAMP + 1) {
           float sc = ctx->viewport.scale[2], tr = ctx->viewport.translate[2];
           float n = ctx->rasterizer && ctx->rasterizer->base.clip_halfz
                        ? tr
                        : tr - sc;
           bool hi = k->k == SGX_K_DCLAMP + 1;

           v = stage == MESA_SHADER_VERTEX ? (hi ? tr : sc)
               : hi                        ? MAX2(n, tr + sc)
                                           : MIN2(n, tr + sc);
        }
        /* a line draw's window clamp (sgx_program.c copy_line_inputs, the
         * compiler's lower_line_clamp): the NDC of window 0 and 0.5 on x,
         * then y, by the viewport the TA maps with */
        if (k->k >= SGX_K_LINE && k->k < SGX_K_LINE + 4) {
           unsigned a = (k->k - SGX_K_LINE) / 2;
           struct pipe_viewport_state vp;

           ss_viewport(ctx, &vp);
           float sc = vp.scale[a], tr = vp.translate[a];

           v = sc != 0.0f ? (((k->k - SGX_K_LINE) & 1 ? 0.5f : 0.0f) - tr) / sc
                          : 0.0f;
        }
uniform:;
      /* a 32-bit word as it is: a uniform's bits (an integer's too), or one
       * of the native-integer block's integers; the driver's other
       * constants are the float v */
        bool gsu = so->gs_pass && k->k >= so->gs_ubase && k->k < SGX_K_COVERAGE;
        bool raw =
           gsu ? gcb && k->k - so->gs_ubase < gavail
               : cb && k->k < avail &&
                    !(k->k >= SGX_K_COVERAGE && k->k <= SGX_K_COVERAGE + 4);
        uint32_t word = !raw  ? 0
                        : gsu ? ((const uint32_t *)gcb)[k->k - so->gs_ubase]
                              : ((const uint32_t *)cb)[k->k];

        /* an integer or boolean uniform of a program that runs its integers
         * as floats (sgx_program.c float_ints): st uploads it as an integer
         * word (a boolean's true ~0), the program reads a float, true 1.0 */
        if (k->int_word && raw) {
           v = k->int_word == 2 ? (word ? 1.0f : 0.0f) : (float)(int32_t)word;
           raw = false;
        }
        if (k->k < SGX_K_COVERAGE)
           goto pack;

        /* uniform block n's address: the winsys's copy of it, written in
         * where the constant lives (sgxws_ubo); 0 until then */
        if (k->k >= SGX_K_UBO && k->k < SGX_K_UBO + SGX_MAX_UBOS) {
           /* (a geometry pass's: the geometry shader's from gs_ubo_base) */
           unsigned n = k->k - SGX_K_UBO;
           bool g = so->gs_pass && n >= so->gs_ubo_base;

           record_ubo(ctx, g ? MESA_SHADER_GEOMETRY : stage,
                      g ? n - so->gs_ubo_base : n,
                      k->slot != 0xffff ? (int)(base + k->slot) : -1,
                      mem ? k->mem : 0);
           word = 0;
           raw = true;
        }

      if (k->k >= SGX_K_TEXSTATE &&
          k->k < SGX_K_TEXSTATE + SGX_K_TEXSTATE_N * SGX_K_SIZE_UNITS) {
         /* a 2D array's state (sgx_program.c lower_tex_array): the
          * sampler's words and a texelFetch's for its first layer, the
          * layer stride and the layer count.  Both stages: a vertex
          * shader's sample builds its state from them too */
         unsigned u = (k->k - SGX_K_TEXSTATE) / SGX_K_TEXSTATE_N,
                  w = (k->k - SGX_K_TEXSTATE) % SGX_K_TEXSTATE_N;
         const struct pipe_sampler_view *view = stage_views(ctx, stage)[u];
         const struct pipe_sampler_state *ss = stage == MESA_SHADER_VERTEX
                                                  ? sgx_vtx_samplers(ctx)[u]
                                                  : ctx->samplers[u];
         const struct pipe_resource *t = view ? view->texture : NULL;
         uint32_t tw[4];

         word = 0;
         if (t && w < 8) {
            size_t stride = sgx_tex_offset(t, 0, 1) - sgx_tex_offset(t, 0, 0);

            sgx_tex_words(view, w < 4 ? ss : &fetch_sampler, tw,
                          so->srgb_near >> u & 1, so->srgb16 >> u & 1);
            tw[2] += (uint32_t)(view->u.tex.first_layer * stride);
            word = tw[w & 3];
         } else if (t && w == 8) {
            /* (a planar texture that isn't an array: its plane stride, one
             * layer, for sgx_program.c lower_tex_state_room) */
            word = t->target == PIPE_TEXTURE_2D_ARRAY ||
                         t->target == PIPE_TEXTURE_1D_ARRAY
                      ? (uint32_t)(sgx_tex_offset(t, 0, 1) - sgx_tex_offset(t, 0, 0))
                   : so->srgb16 >> u & 1 ? (uint32_t)sgx_tex_srgb16_stride(t)
                   : sgx_tex_raw32(t->format) > 1
                      ? (uint32_t)sgx_tex_plane_stride(t)
                      : (uint32_t)(sgx_tex_offset(t, 0, 1) - sgx_tex_offset(t, 0, 0));
         } else if (t && w == 9) {
            word = view->u.tex.last_layer - view->u.tex.first_layer + 1;
         }
         raw = true;
      }
      if (k->k >= SGX_K_NPOT &&
          k->k < SGX_K_NPOT + SGX_K_NPOT_N * SGX_K_NPOT_UNITS) {
         /* the levels of a view whose program picks them (sgx_program.c
          * npot_levels) */
         unsigned u = (k->k - SGX_K_NPOT) / SGX_K_NPOT_N,
                  w = (k->k - SGX_K_NPOT) % SGX_K_NPOT_N;
         const struct pipe_sampler_view *view = stage_views(ctx, stage)[u];
         const struct pipe_sampler_state *ss = stage == MESA_SHADER_VERTEX
                                                  ? sgx_vtx_samplers(ctx)[u]
                                                  : ctx->samplers[u];

         word = view && ss && (sgx_tex_level_select(view, ss) ||
                               sgx_tex_npot_cube(view->texture))
                   ? sgx_tex_level_word(view, ss, w, so->srgb_near >> u & 1)
                   : 0;
         raw = true;
      }
      /* a sampler's border color (sgx_program.c lower_border), as st gave
       * it for the view's format: an integer view's raw words.  A depth
       * view's is its depth in every channel (Mesa patch 0019): a compare
       * reads it as that (lower_shadow_border), a plain sample with the
       * view's swizzle on it, as on the texel's depth */
      if (k->k >= SGX_K_BORDER &&
          k->k < SGX_K_BORDER + 4 * SGX_K_BORDER_UNITS) {
         unsigned u = (k->k - SGX_K_BORDER) / 4, c = (k->k - SGX_K_BORDER) % 4;
         const struct pipe_sampler_view *view = stage_views(ctx, stage)[u];
         const struct pipe_sampler_state *ss = stage == MESA_SHADER_VERTEX
                                                  ? sgx_vtx_samplers(ctx)[u]
                                                  : ctx->samplers[u];

         v = ss ? ss->border_color.f[c] : 0.0f;
         word = ss ? ss->border_color.ui[c] : 0;
         raw = view && util_format_is_pure_integer(view->format);
         if (view && ss && util_format_is_depth_or_stencil(view->format) &&
             ss->compare_mode != PIPE_TEX_COMPARE_R_TO_TEXTURE) {
            unsigned sw[4] = {view->swizzle_r, view->swizzle_g,
                              view->swizzle_b, view->swizzle_a};

            if (sw[c] == PIPE_SWIZZLE_0 || sw[c] == PIPE_SWIZZLE_1)
               v = sw[c] == PIPE_SWIZZLE_1 ? 1.0f : 0.0f;
         }
      }
      /* its weights' constants: -w and 0.5 + w / 2 an axis */
      if (k->k >= SGX_K_BORDER_W &&
          k->k < SGX_K_BORDER_W + 4 * SGX_K_BORDER_UNITS) {
         unsigned c = (k->k - SGX_K_BORDER_W) % 4;
         const struct pipe_sampler_view *view =
            stage_views(ctx, stage)[(k->k - SGX_K_BORDER_W) / 4];
         float w = !view ? 1.0f
                   : (float)u_minify(c < 2 ? view->texture->width0
                                           : view->texture->height0,
                                     view->u.tex.first_level);

         v = c & 1 ? 0.5f + 0.5f * w : -w;
      }
      if (k->k >= SGX_K_LEVELS && k->k < SGX_K_LEVELS + SGX_K_SIZE_UNITS) {
         /* a view's level count (sgx_program.c lower_txs, and the level
          * clamp of lower_seamless_cube): a texture of F32 words is sampled
          * at its base level alone (sgx_tex_words), except an NPOT cube,
          * whose atlas holds every level, each read with a state of its own
          * (sgx_lower_npot_cube) */
         const struct pipe_sampler_view *view =
            stage_views(ctx, stage)[k->k - SGX_K_LEVELS];

         word = !view || (sgx_tex_word32(view->format) &&
                          !sgx_tex_word_chain(view->texture) &&
                          !sgx_tex_npot_cube(view->texture))
                   ? 1
                   : view->u.tex.last_level - view->u.tex.first_level + 1;
         raw = true;
      }
      /* a sampler's LOD bias, MIN_LOD and MAX_LOD (sgx_program.c
       * lower_lod_ctl): the clamps no further than the view's last level */
      if (k->k >= SGX_K_LOD && k->k < SGX_K_LOD + 3 * SGX_K_LOD_UNITS) {
         unsigned u = (k->k - SGX_K_LOD) / 3, c = (k->k - SGX_K_LOD) % 3;
         const struct pipe_sampler_view *view = stage_views(ctx, stage)[u];
         const struct pipe_sampler_state *ss = stage == MESA_SHADER_VERTEX
                                                  ? sgx_vtx_samplers(ctx)[u]
                                                  : ctx->samplers[u];
         float top =
            view && view->target != PIPE_BUFFER
               ? (float)(view->u.tex.last_level - view->u.tex.first_level)
               : 0.0f;
         float lo = ss ? CLAMP(ss->min_lod, 0.0f, top) : 0.0f;
         /* a cube's words start at level 0 (sgx_tex_words): its LOD from
          * its base level on */
         float on = view && view->texture->target == PIPE_TEXTURE_CUBE
                       ? (float)view->u.tex.first_level
                       : 0.0f;

         v = !ss      ? 0.0f
             : c == 0 ? ss->lod_bias + on
             : c == 1 ? lo + on
                      : CLAMP(ss->max_lod, lo, top) + on;
      }
      if (k->k >= SGX_K_SIZE && k->k < SGX_K_SIZE + 3 * SGX_K_SIZE_UNITS) {
         /* the base level's width, height, and depth or layers
          * (sgx_program.c lower_txs_int) */
         unsigned u = (k->k - SGX_K_SIZE) / 3, c = (k->k - SGX_K_SIZE) % 3;
         const struct pipe_sampler_view *view = stage_views(ctx, stage)[u];
         const struct pipe_resource *t = view ? view->texture : NULL;

         word = t && view->target == PIPE_BUFFER
                   ? (c ? 1 : tbo_texels(view))
                : !t ? 1
                : c == 0 ? u_minify(t->width0, view->u.tex.first_level)
                : c == 1 ? (t->target == PIPE_TEXTURE_1D_ARRAY
                               ? view->u.tex.last_layer -
                                    view->u.tex.first_layer + 1
                               : u_minify(t->height0, view->u.tex.first_level))
                : t->target == PIPE_TEXTURE_3D
                   ? u_minify(t->depth0, view->u.tex.first_level)
                   : view->u.tex.last_layer - view->u.tex.first_layer + 1;
         raw = true;
      } else if (k->k >= SGX_K_TBO && k->k < SGX_K_TBO + SGX_K_SIZE_UNITS) {
         word =
            stage == MESA_SHADER_VERTEX && ctx->pass_tbo
               ? ctx->pass_tbo[k->k - SGX_K_TBO]
               : tbo_address(ctx, stage_views(ctx, stage)[k->k - SGX_K_TBO]);
         raw = true;
      } else if (stage == MESA_SHADER_VERTEX && k->k == SGX_K_INSTANCE_INT) {
         word = ctx->instance;
         raw = true;
      } else if (k->k == SGX_K_GROUP) {
         /* each stage its own slots, in case the two number their instances
          * apart (st.a.d #i writes base + 4 * (i + 1)) */
         struct sgxws_bo *g = &ctx->group_slots;
         if (!sgxws_bo_valid(g) &&
             sgxws_bo_alloc(sgx_screen(ctx->base.screen)->dev, g,
                            SGXWS_MEM_VERTEX,
                            align(2 * SGX_GROUP_BYTES, 4096), 0x1000))
            memset(g, 0, sizeof(*g));
         word = sgxws_bo_valid(g)
                   ? g->va - 4 +
                        (stage == MESA_SHADER_VERTEX ? 0 : SGX_GROUP_BYTES)
                   : 0;
         raw = true;
      } else if (k->k == SGX_K_SPILL) {
         /* the record block's address: each draw piece's own (spill_ubos) */
         unsigned fs = stage == MESA_SHADER_FRAGMENT;

         ctx->spill_sa[fs] = k->slot != 0xffff ? (int)(base + k->slot) : -1;
         ctx->spill_mem[fs] = mem ? k->mem : 0;
         word = 0;
         raw = true;
      } else if (k->k == SGX_K_SPILL + 1 || k->k == SGX_K_SPILL + 2) {
         /* corners A's and B's bytes from the provoking record
          * (spill_vertex): a triangle's -2 and -1 records, a line's -1 and -1,
          * a point's 0 and 0 */
         int per = ctx->spill_per ? (int)ctx->spill_per : 3;
         int a = 1 - per, b = per == 3 ? -1 : a;
         int bytes = so->vary ? (int)so->vary->mem_dwords * 4 : 0;

         word = (uint32_t)((k->k == SGX_K_SPILL + 1 ? a : b) * bytes);
         raw = true;
      } else if (stage == MESA_SHADER_VERTEX && ctx->gs_copy &&
                 k->k == SGX_K_LAYER) {
         word = ctx->rt_layer;
         raw = true;
      } else if ((so->gs_pass || so->gs_copy_ld) && k->k >= SGX_K_GS &&
                 k->k < SGX_K_GS + 3) {
         word = ctx->gs_words[k->k - SGX_K_GS];
         raw = true;
      } else if (stage == MESA_SHADER_VERTEX && k->k >= SGX_K_XFB &&
                 k->k < SGX_K_XFB + PIPE_MAX_SO_BUFFERS) {
         /* a capture's address - 4: st.a.d #i writes base + 4 * (i + 1) */
         word = ctx->xfb_base[k->k - SGX_K_XFB] - 4;
         raw = true;
      }
pack:;
      uint32_t bits,
         *at[2] = {k->slot != 0xffff ? &block[base + k->slot] : NULL,
                   k->mem && mem ? &mem[k->mem] : NULL};

      if (k->fmt == 2) {
         bits = (uint32_t)sgxws_f16(v) << k->shift;
      } else if (k->fmt == 3 || k->fmt == 0x10) {
         /* C10: round(v * 255), signed 10 bits, the product in double as the
          * DDK has it (0.3f * 255 is 76.500003: 77, where a float product is
          * 76.5 and rounds to even, 76); 0x10 is that value as F16, c / 255
          * rounded to nearest as pck.f16.c10 gives it (c / 255 isn't dyadic,
          * so the float in between can't round the F16 differently) */
         int c =
            CLAMP((int)lrint(CLAMP((double)v, -2.0, 2.0) * 255.0), -512, 511);

         if (k->fmt == 3)
            bits = ((uint32_t)c & 0x3ff) << k->shift;
         else
            bits = (uint32_t)sgxws_f16((float)(c / 255.0)) << k->shift;
      } else if (k->fmt == 0x11) {
         bits = k->value << k->shift;
      } else if (k->fmt == 0x12) {
         /* the vec4 at k as the BGRA8 color output, packed once a draw
          * instead of every pixel (the blend constant's packing, sa2) */
         float c[4];

         for (unsigned j = 0; j < 4; j++)
            c[j] = cb && k->k + j < avail ? cb[k->k + j] : 0.0f;
         bits = (uint32_t)float_to_ubyte(c[3]) << 24 |
                (uint32_t)float_to_ubyte(c[0]) << 16 |
                (uint32_t)float_to_ubyte(c[1]) << 8 | float_to_ubyte(c[2]);
         for (unsigned j = 0; j < 2; j++)
            if (at[j])
               *at[j] = bits;
         continue;
      } else {
         /* F32: the driver's float constants, or the word as it is (no
          * float in between, which could quiet a NaN's payload) */
         if (raw)
            bits = word;
         else
            memcpy(&bits, &v, 4);
         for (unsigned j = 0; j < 2; j++)
            if (at[j])
               *at[j] = bits;
         continue;
      }
      for (unsigned j = 0; j < 2; j++)
         if (at[j])
            *at[j] |= bits;
      SGX_DBG(DRAW, "  %s constant %u -> sa%d mem%u (fmt %u at %u) = %f\n",
              stage == MESA_SHADER_VERTEX ? "vs" : "fs", k->k,
              k->slot != 0xffff ? (int)(base + k->slot) : -1, k->mem, k->fmt,
              k->shift, v);
   }
}

void
sgx_draw_fill_consts(struct sgx_context *ctx, mesa_shader_stage stage,
                     const struct sgx_pipe_shader *so, uint32_t *block, unsigned base)
{
   fill_consts(ctx, stage, so, block, base, NULL);
}

static_assert(ARRAY_SIZE(((struct sgxws_const_mem *)0)->base) ==
                 SGX_MAX_MEM_BASES,
              "a window base for each of the compiler's");

/* a program's constants in memory for this draw (sgxws_const_mem), filled into
 * a buffer of the context's; NULL when it has none */
static void
mem_consts(struct sgx_context *ctx, mesa_shader_stage stage,
           const struct sgx_pipe_shader *so, uint32_t *block, unsigned base,
           struct sgxws_const_mem *m)
{
   memset(m, 0, sizeof(*m));
   if (!so->mem_dwords)
      return;
   uint32_t **buf = &ctx->mem_consts[stage == MESA_SHADER_VERTEX ? 0 : 1];

   if (!*buf && !(*buf = malloc(SGX_MAX_CONST_MAP * 4 + 4)))
      return;
   memset(*buf, 0, so->mem_dwords * 4);
   fill_consts(ctx, stage, so, block, base, *buf);
   m->words = *buf;
   m->dwords = so->mem_dwords;
   m->n_bases = so->n_mem_bases;
   for (unsigned j = 0; j < so->n_mem_bases; j++)
      m->base[j] = base + so->mem_base_slot[j];
}

void
sgx_draw_mem_consts(struct sgx_context *ctx, mesa_shader_stage stage,
                    const struct sgx_pipe_shader *so, uint32_t *block, unsigned base,
                    struct sgxws_const_mem *m)
{
   mem_consts(ctx, stage, so, block, base, m);
}

/* Every set the fragment program iterates or samples with must be one the
 * vertex program outputs, with as many components: iterating a set the vertex
 * program doesn't write locks the GPU up. */
static bool
varyings_match(const struct sgxws_prog *vs, const struct sgxws_prog *fs)
{
   for (unsigned i = 0; i < fs->n_douti; i++) {
      const struct sgx_pds_douti *d = &fs->douti[i];
      unsigned need[2][2] = {{0, 0}}, n = 0;
      /* (with the vertex color in set 0 a set's source is the set itself) */
      unsigned base = vs->color ? 0 : 1;

      /* plain iteration: source set + 1; source 0 (gl_FragCoord) and sources
       * from 0x20 on are not varyings (0x22: the depth plane of a discard) */
      if (d->iterate && d->src > 0 && d->src < 0x20)
         need[n][0] = d->src - base, need[n++][1] = d->comps;
      /* the vertex color (set 0, output select b11) */
      if (d->iterate && d->src == 0x20) {
         if (!vs->color)
            return false;
         need[n][0] = 0, need[n++][1] = 4;
      }
      if (d->dim2 ||
          d->proj) /* sample half: coordinate set + 1, 2-D or projected */
         need[n][0] = d->sample_set - base, need[n++][1] = d->proj ? 3 : 2;
      for (unsigned k = 0; k < n; k++) {
         unsigned size = (vs->tsp_sizes >> (3 * need[k][0])) & 7;

         if (need[k][0] >= 10 || !size || (size == 5 ? 4 : size) < need[k][1])
            return false;
      }
   }
   return true;
}

/* ------------------------------------------------------------- vertex cache */

/*
 * Display lists and static vertex buffers are drawn from buffers that don't
 * change between frames, and every frame the draw gathered, converted and
 * copied the same vertices again.  A
 * draw whose vertices all come from buffers (or are constant) keeps its
 * gathered vertices and rebased 16-bit indices in device memory, found again
 * by what they were made from: the buffers (by id and write count), where in
 * them, the formats, the index range.  An entry the GPU may still read is
 * not freed.  A buffer still mapped for writes isn't cached from: a
 * persistent map's writes reach it with no call that counts them (issue #72,
 * wined3d with GL_ARB_buffer_storage).
 */
#define VCACHE_BUDGET (40u << 20)

struct vcache_key {
   uint32_t n_fetch, mode, index_size, ib_uid, ib_gen, start, count;
   int32_t index_bias;
   struct {
      uint32_t uid, gen, offset, stride, format;
      uint32_t konst[4]; /* a constant element's value (stride 0) */
   } el[PIPE_MAX_ATTRIBS];
};

/* Entries are cut from 2 MB chunks of device memory, not allocated one by
 * one: with hundreds of entries alive, every allocation crawled through the
 * services' segment list (over a third of the render thread in
 * _SegmentListInsert).  A chunk whose entries are all gone is used again. */
#define VCACHE_CHUNK (2u << 20)

struct vcache_chunk {
   struct list_head link;
   struct sgxws_bo bo;
   uint32_t used, live;
};

struct vcache_entry {
   struct vcache_key key; /* first: the hash table's key */
   struct list_head link;
   struct vcache_chunk *chunk;
   uint32_t offset;
   uint32_t verts_va, idx_va, nverts, nidx, last_seq, bytes;
};

static struct vcache_chunk *
vcache_alloc(struct sgx_context *ctx, uint32_t bytes, uint32_t *offset)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   struct vcache_chunk *k = ctx->vcache_cur;

   if (bytes > VCACHE_CHUNK)
      return NULL;
   if (!k || k->used + bytes > VCACHE_CHUNK) {
      /* an emptied chunk, else a new one */
      k = NULL;
      list_for_each_entry (struct vcache_chunk, c, &ctx->vcache_chunks, link) {
         if (!c->live) {
            k = c;
            break;
         }
      }
      if (!k) {
         if (list_length(&ctx->vcache_chunks) >= 48 ||
             !(k = calloc(1, sizeof(*k))))
            return NULL;
         if (sgxws_bo_alloc(screen->dev, &k->bo, SGXWS_MEM_VERTEX, VCACHE_CHUNK,
                            0x1000)) {
            free(k);
            return NULL;
         }
         list_add(&k->link, &ctx->vcache_chunks);
      }
      k->used = 0;
      ctx->vcache_cur = k;
   }
   *offset = k->used;
   k->used += bytes;
   k->live++;
   return k;
}

static uint32_t
vcache_hash(const void *k)
{
   return _mesa_hash_data(k, sizeof(struct vcache_key));
}

static bool
vcache_equal(const void *a, const void *b)
{
   return !memcmp(a, b, sizeof(struct vcache_key));
}

static void
vcache_free(struct sgx_context *ctx, struct vcache_entry *v)
{
   _mesa_hash_table_remove_key(ctx->vcache, &v->key);
   list_del(&v->link);
   ctx->vcache_bytes -= v->bytes;
   v->chunk->live--;
   free(v);
}

/* room for bytes more: the least recently used entries the GPU is done with go */
static bool
vcache_room(struct sgx_context *ctx, uint32_t bytes)
{
   while (ctx->vcache_bytes + bytes > VCACHE_BUDGET &&
          !list_is_empty(&ctx->vcache_lru)) {
      struct vcache_entry *v =
         list_last_entry(&ctx->vcache_lru, struct vcache_entry, link);

      if (!sgxws_seq_done(ctx->hw, v->last_seq))
         return false;
      vcache_free(ctx, v);
   }
   return ctx->vcache_bytes + bytes <= VCACHE_BUDGET;
}

/* Draw draws[n] from the cache, filling it on a miss; false: not cacheable
 * (the caller draws it the usual way).  Called with the lock held, the frame
 * begun and d set up but for its vertices. */
static bool
vcache_draw(struct sgx_context *ctx, const struct pipe_draw_info *info,
            const struct pipe_draw_start_count_bias *draw,
            const struct fetch *f, unsigned n_fetch, unsigned vertex_dwords,
            struct sgxws_draw *d)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   const struct sgx_resource *ib = NULL;
   struct vcache_key key;
   struct hash_entry *he;
   struct vcache_entry *v;
   /* triangle lists, and what is drawn as one: fans, and desktop GL's quads,
    * quad strips and polygons (display lists of quads, drawn every frame) */
   bool expand = expanded_prim(info->mode) &&
                 u_reduced_prim(info->mode) == MESA_PRIM_TRIANGLES;
   unsigned count = draw->count, out_count;
   uint64_t now;

   if (!u_trim_pipe_prim(info->mode, &count))
      return false;
   out_count = expand ? expanded_count(info->mode, count) : count;
   if (!ctx->vcache || out_count < 3 || n_fetch > PIPE_MAX_ATTRIBS ||
       (info->mode != MESA_PRIM_TRIANGLES && !expand))
      return false;
   if (info->index_size) {
      if (info->has_user_indices)
         return false;
      ib = sgx_resource(info->index.resource);
   }
   if (out_count > SGXWS_MAX_INDICES)
      return false;
   /* (the clock only for a draw the cache may take: a call each draw) */
   now = os_time_get_nano();
   if (ib && (ib->write_maps || now - ib->written_ns < 1000000000ull))
      return false;
   memset(&key, 0, sizeof(key));
   key.n_fetch = n_fetch;
   key.mode = info->mode;
   key.index_size = info->index_size;
   key.ib_uid = ib ? ib->uid : 0;
   key.ib_gen = ib ? ib->gen : 0;
   key.start = draw->start;
   key.count = count;
   key.index_bias = info->index_size ? draw->index_bias : 0;
   for (unsigned e = 0; e < n_fetch; e++) {
      if (!f[e].defaults)
         return false;
      key.el[e].format = f[e].format | (f[e].raw ? 0x80000000u : 0);
      key.el[e].stride = f[e].stride;
      if (!f[e].stride) {
         fetch_vertex(&f[e], 0, key.el[e].konst);
      } else {
         /* a buffer rewritten in the last second (the GUI's, the hand's
          * streams) would only churn the cache */
         if (!f[e].res || f[e].res->write_maps ||
             now - f[e].res->written_ns < 1000000000ull)
            return false;
         key.el[e].uid = f[e].res->uid;
         key.el[e].gen = f[e].res->gen;
         key.el[e].offset = f[e].offset;
      }
   }

   he = _mesa_hash_table_search(ctx->vcache, &key);
   if (he) {
      v = he->data;
      ctx->stats.vc_hits++;
   } else {
      /* gather once: the vertices the draw uses, the indices rebased */
      const void *indices = ib ? ib->data : NULL;
      unsigned lo = ~0u, hi = 0, vbytes, ibytes;
      uint32_t *verts;
      uint16_t *ix;

      for (unsigned i = 0; i < out_count; i++) {
         unsigned k = expand ? expanded_vertex(info->mode, i, out_count) : i;
         unsigned index =
            info->index_size
               ? get_index(info, indices, draw->start + k) + draw->index_bias
               : draw->start + k;

         lo = MIN2(lo, index);
         hi = MAX2(hi, index);
      }
      if (hi - lo >= 65536 || hi - lo + 1 > 4 * out_count + 64) {
         ctx->stats.vc_uncacheable++;
         return false;
      }
      vbytes = align((hi - lo + 1) * vertex_dwords * 4, 64);
      ibytes = align(out_count * 2, 16);
      if (!vcache_room(ctx, vbytes + ibytes) || !(v = calloc(1, sizeof(*v)))) {
         ctx->stats.vc_uncacheable++;
         return false;
      }
      verts = staging(ctx, vbytes / 4 + ibytes / 4);
      if (!verts ||
          !(v->chunk = vcache_alloc(ctx, vbytes + ibytes, &v->offset))) {
         free(v);
         ctx->stats.vc_uncacheable++;
         return false;
      }
      /* gathered in cached memory, then copied whole (the chunk is
       * write-combined) */
      fetch_vertices(f, n_fetch, lo, hi - lo + 1, verts, vertex_dwords);
      ix = (uint16_t *)((uint8_t *)verts + vbytes);
      for (unsigned i = 0; i < out_count; i++) {
         unsigned k = expand ? expanded_vertex(info->mode, i, out_count) : i;
         unsigned index =
            info->index_size
               ? get_index(info, indices, draw->start + k) + draw->index_bias
               : draw->start + k;

         ix[i] = (uint16_t)(index - lo);
      }
      memcpy((uint8_t *)v->chunk->bo.map + v->offset, verts,
             vbytes + out_count * 2);
      v->key = key;
      v->verts_va = v->chunk->bo.va + v->offset;
      v->idx_va = v->verts_va + vbytes;
      v->nverts = hi - lo + 1;
      v->nidx = out_count;
      v->bytes = vbytes + ibytes;
      ctx->vcache_bytes += v->bytes;
      list_add(&v->link, &ctx->vcache_lru);
      _mesa_hash_table_insert(ctx->vcache, &v->key, v);
      ctx->stats.vc_misses++;
   }
   /* most recently used first; the frame being recorded reads it */
   list_del(&v->link);
   list_add(&v->link, &ctx->vcache_lru);
   d->verts = NULL;
   d->indices = NULL;
   d->verts_va = v->verts_va;
   d->idx_va = v->idx_va;
   d->count = v->nverts;
   d->n_indices = v->nidx;
   if (sgxws_draw(ctx->hw, d))
      fprintf(stderr, "sgx: draw of %u indices dropped\n", v->nidx);
   /* the kick that reads it, after the draw (zc_draw_resident) */
   v->last_seq = sgxws_next_seq(ctx->hw);
   d->verts_va = d->idx_va = 0;
   return true;
}

/* an input format the compiler unpacks (sgx_compile_options.vtx_fmt), and
 * the bytes a vertex has of it */
static bool
vtx_format(enum pipe_format format, uint8_t *fmt, unsigned *bytes)
{
   switch (format) {
   case PIPE_FORMAT_R32_FLOAT:
      *fmt = SGX_VF_F32_1;
      *bytes = 4;
      return true;
   case PIPE_FORMAT_R32G32_FLOAT:
      *fmt = SGX_VF_F32_2;
      *bytes = 8;
      return true;
   case PIPE_FORMAT_R32G32B32_FLOAT:
      *fmt = SGX_VF_F32_3;
      *bytes = 12;
      return true;
   case PIPE_FORMAT_R32G32B32A32_FLOAT:
      *fmt = SGX_VF_F32_4;
      *bytes = 16;
      return true;
   case PIPE_FORMAT_R8G8B8A8_UNORM:
      *fmt = SGX_VF_UNORM8_4;
      *bytes = 4;
      return true;
   case PIPE_FORMAT_R16G16_SSCALED:
      *fmt = SGX_VF_SSCALED16_2;
      *bytes = 4;
      return true;
   case PIPE_FORMAT_R16G16B16A16_SSCALED:
      *fmt = SGX_VF_SSCALED16_4;
      *bytes = 8;
      return true;
   case PIPE_FORMAT_B8G8R8A8_UNORM:
      *fmt = SGX_VF_BGRA8_4;
      *bytes = 4;
      return true;
   default:
      return false;
   }
}

/* raw inputs DMAed where they are (zero-copy, sgx_screen.zero_copy): a buffer's
 * device copy in place, a client array's bytes copied as they are, one block
 * per binding or run of nearby bytes; the vertex shader unpacks them.  Draws up
 * to the index limit; the rest take the gather, raw too. */
static bool
resident_indexed(const struct pipe_draw_info *info,
                 const struct pipe_draw_start_count_bias *draw,
                 const struct fetch *f, unsigned n_fetch)
{
   if (info->index_size != 2 || info->has_user_indices ||
       (info->mode != MESA_PRIM_TRIANGLES &&
        info->mode != MESA_PRIM_TRIANGLES_ADJACENCY &&
        info->mode != MESA_PRIM_LINES_ADJACENCY) ||
       draw->index_bias || info->primitive_restart)
      return false;
   for (unsigned e = 0; e < n_fetch; e++)
      if (!f[e].res)
         return false;
   return true;
}

/* (zc_draw's: every fetch raw, from a buffer) */
static bool
zc_draw_resident(struct sgx_context *ctx, const struct pipe_draw_info *info,
                 const struct pipe_draw_start_count_bias *draw,
                 const struct fetch *f, unsigned n_fetch, struct sgxws_draw *d,
                 struct sgxws_fetch *zf)
{
   struct sgx_resource *ib = sgx_resource(info->index.resource);
   /* whole primitives in a piece; the adjacency lists' adjacent vertices
    * dropped by the VDM (b24) */
   const unsigned per = info->mode == MESA_PRIM_TRIANGLES_ADJACENCY ? 6
                        : info->mode == MESA_PRIM_LINES_ADJACENCY   ? 4
                                                                    : 3;
   const unsigned piece = SGXWS_MAX_INDICES / per * per;
   unsigned count = draw->count, lo = 0, hi = 0xffff;
   bool mapped = false;

   if (!u_trim_pipe_prim(info->mode, &count) || !count ||
       !sgx_buffer_vbo(ctx, ib, draw->start * 2, count * 2))
      return false;
   /* a buffer still mapped for writes (a persistent map: Source's vertex
    * ring) is copied each draw: only the vertices the indices reach, not
    * the whole buffer (issue #72) */
   for (unsigned e = 0; e < n_fetch; e++)
      mapped |= f[e].res->write_maps != 0;
   if (mapped) {
      const uint16_t *ix = (const uint16_t *)ib->data + draw->start;

      lo = 0xffff, hi = 0;
      for (unsigned i = 0; i < count; i++) {
         lo = MIN2(lo, ix[i]);
         hi = MAX2(hi, ix[i]);
      }
   }
   /* each buffer once, for the bytes all its fetches read (an interleaved
    * vertex: one copy, not one per attribute) */
   struct sgx_resource *res[PIPE_MAX_ATTRIBS];
   uint32_t b0[PIPE_MAX_ATTRIBS], b1[PIPE_MAX_ATTRIBS];
   unsigned n_res = 0, r;

   for (unsigned e = 0; e < n_fetch; e++) {
      uint32_t s = f[e].offset + lo * f[e].stride;
      uint32_t t = mapped ? s + (hi - lo) * f[e].stride + f[e].raw_bytes : ~0u;

      for (r = 0; r < n_res && res[r] != f[e].res; r++)
         ;
      if (r == n_res) {
         res[n_res] = f[e].res;
         b0[n_res] = s;
         b1[n_res++] = t;
      } else {
         b0[r] = MIN2(b0[r], s);
         b1[r] = MAX2(b1[r], t);
      }
   }
   for (r = 0; r < n_res; r++)
      if (!sgx_buffer_vbo(ctx, res[r], b0[r],
                          b1[r] == ~0u ? ~0u : b1[r] - b0[r]))
         return false;
   for (unsigned e = 0; e < n_fetch; e++) {
      zf[e] = (struct sgxws_fetch){.stride = f[e].stride,
                                   .dwords = f[e].raw_bytes / 4,
                                   .reg = 4 * e,
                                   .va = f[e].res->vbo.va + f[e].offset};
      if (zf[e].va & 3)
         return false;
   }
   d->fetch = zf;
   d->n_fetch = n_fetch;
   d->blocks = NULL;
   d->n_blocks = 0;
   d->indices = NULL;
   d->verts = NULL;
   d->verts_va = 0;
   d->count = 0x10000; /* (16-bit indices) */
   d->adjacency = per != 3;
   for (unsigned p0 = 0; p0 < count; p0 += piece) {
      d->idx_va = ib->vbo.va + (draw->start + p0) * 2;
      d->n_indices = MIN2(piece, count - p0);
      if (sgxws_draw(ctx->hw, d))
         fprintf(stderr, "sgx: draw of %u indices dropped\n", d->n_indices);
   }
   /* the kick that reads them: stamped after sgxws_draw, which submits the
    * frame and starts the next when its rings are full (make_room) or the
    * depth bias changes; stamped before, a buffer re-specified after the
    * draw (glBufferData a draw) had its copy freed, and its address given
    * to the next, while that next kick still read it (issue #5) */
   for (unsigned e = 0; e < n_fetch; e++)
      f[e].res->vbo_seq = sgxws_next_seq(ctx->hw);
   ib->vbo_seq = sgxws_next_seq(ctx->hw);
   SGX_DBG(DRAW, "resident indexed draw x%u\n", count);
   ctx->stats.zc_draws++;
   d->fetch = NULL;
   d->n_fetch = 0;
   d->idx_va = 0;
   d->n_indices = 0;
   d->adjacency = false;
   return true;
}

static bool
zc_draw(struct sgx_context *ctx, const struct pipe_draw_info *info,
        const struct pipe_draw_start_count_bias *draw, const void *indices,
        const struct fetch *f, unsigned n_fetch, struct sgxws_draw *d)
{
   struct sgxws_fetch zf[PIPE_MAX_ATTRIBS];
   struct sgxws_block blocks[8];
   const uint8_t *block_lo[8];
   unsigned block_vb[8], n_blocks = 0;
   bool list = expanded_prim(info->mode);
   unsigned count = draw->count, out_count, lo = ~0u, hi = 0;
   uint16_t *ix = NULL;

   if (!u_trim_pipe_prim(info->mode, &count))
      return false;
   if (info->mode == MESA_PRIM_TRIANGLE_STRIP && count > SGXWS_MAX_INDICES)
      return false;
   out_count = list ? expanded_count(info->mode, count) : count;
   /* a vertex program that reads no attribute takes the gather (sgxws_draw
    * tells zero-copy from it by its fetches) */
   if (!out_count || !n_fetch || n_fetch > PIPE_MAX_ATTRIBS)
      return false;
   for (unsigned e = 0; e < n_fetch; e++) {
      if (!f[e].raw || f[e].dwords != 4 || (f[e].stride & 3) ||
          f[e].stride > 0xffff)
         return false;
   }
   /* a list of 16-bit indices in a buffer, every vertex buffer in device
    * memory: the indices as they are, each fetch from vertex 0 (the DDK's
    * draw from a VBO and an IBO: nothing read or copied a draw), in pieces
    * of the index limit */
   if (resident_indexed(info, draw, f, n_fetch))
      return zc_draw_resident(ctx, info, draw, f, n_fetch, d, zf);
   if (out_count > SGXWS_MAX_INDICES)
      return false;
   /* the vertices the draw uses: in order, or through 16-bit indices from lo */
   if (info->index_size && !list) {
      if (!(ix = index_staging(ctx, out_count)) ||
          !rebase_indices(info, indices, draw, out_count,
                          ctx->one_draw && info->index_bounds_valid &&
                             info->min_index <= info->max_index,
                          ix, &lo, &hi))
         return false;
   } else if (list) {
      uint32_t *ix32 = staging(ctx, out_count);

      if (!ix32 || !(ix = index_staging(ctx, out_count)))
         return false;
      for (unsigned i = 0; i < out_count; i++) {
         unsigned k = list ? expanded_vertex(info->mode, i, out_count) : i;

         ix32[i] =
            info->index_size
               ? get_index(info, indices, draw->start + k) + draw->index_bias
               : draw->start + k;
         lo = MIN2(lo, ix32[i]);
         hi = MAX2(hi, ix32[i]);
      }
      if (hi - lo >= 65536)
         return false;
      for (unsigned i = 0; i < out_count; i++)
         ix[i] = (uint16_t)(ix32[i] - lo);
   } else {
      lo = draw->start;
      hi = draw->start + count - 1;
   }
   for (unsigned e = 0; e < n_fetch; e++) {
      unsigned n = f[e].raw_bytes / 4;

      zf[e] =
         (struct sgxws_fetch){.stride = f[e].stride, .dwords = n, .reg = 4 * e};
      if (f[e].res) {
         if (!sgx_buffer_vbo(ctx, f[e].res, f[e].offset + lo * f[e].stride,
                             (hi - lo) * f[e].stride + n * 4))
            return false;
         zf[e].va = f[e].res->vbo.va + f[e].offset + lo * f[e].stride;
         if (zf[e].va & 3)
            return false;
         continue;
      }
      /* a client array: its binding's bytes from vertex lo to the end of vertex
       * hi */
      unsigned b;
      const uint8_t *first = f[e].base + (size_t)lo * f[e].stride;
      const uint8_t *end = f[e].base + (size_t)hi * f[e].stride + n * 4;

      /* into a block of the same binding, or one whose bytes it overlaps or
       * comes within 64 bytes of, its offset in it a multiple of 4: an
       * interleaved vertex, one binding per attribute, goes into the ring once
       * (credit danilolc, #131) */
      for (b = 0; b < n_blocks; b++) {
         uintptr_t blo = (uintptr_t)block_lo[b], bhi = blo + blocks[b].bytes;

         if (block_vb[b] == f[e].vb ||
             ((((uintptr_t)first - blo) & 3) == 0 &&
              (uintptr_t)first <= bhi + 64 && (uintptr_t)end + 64 >= blo))
            break;
      }
      if (b == n_blocks) {
         if (n_blocks == ARRAY_SIZE(blocks))
            return false;
         block_vb[n_blocks] = f[e].vb;
         block_lo[n_blocks] = first;
         blocks[n_blocks].cpu = first;
         blocks[n_blocks++].bytes = end - first;
      } else {
         const uint8_t *bend = (const uint8_t *)blocks[b].cpu + blocks[b].bytes;

         if (first < block_lo[b]) {
            blocks[b].cpu = block_lo[b] = first;
         }
         blocks[b].bytes = MAX2(end, bend) - block_lo[b];
      }
      zf[e].block = b + 1;
   }
   /* offsets into the blocks, now that each block's start is known (a
    * frame's ring part holds 16 MB: blocks past 4 MB take the gather) */
   uint32_t total = 0;

   for (unsigned b = 0; b < n_blocks; b++)
      total += blocks[b].bytes;
   if (total > 4u << 20)
      return false;
   for (unsigned e = 0; e < n_fetch; e++) {
      if (!zf[e].block)
         continue;
      zf[e].va =
         (f[e].base + (size_t)lo * f[e].stride) - block_lo[zf[e].block - 1];
      if (zf[e].va & 3)
         return false;
   }
   d->fetch = zf;
   d->n_fetch = n_fetch;
   d->blocks = blocks;
   d->n_blocks = n_blocks;
   d->indices = ix;
   d->n_indices = ix ? out_count : 0;
   d->count = ix ? hi - lo + 1 : count;
   d->verts = NULL;
   d->verts_va = 0;
   SGX_DBG(DRAW, "zero-copy draw %s x%u (%u vertices, %u blocks)\n",
           u_prim_name(info->mode), out_count, d->count, n_blocks);
   if (sgxws_draw(ctx->hw, d))
      fprintf(stderr, "sgx: zero-copy draw of %u vertices dropped\n",
              out_count);
   /* (after the draw: zc_draw_resident) */
   for (unsigned e = 0; e < n_fetch; e++)
      if (f[e].res)
         f[e].res->vbo_seq = sgxws_next_seq(ctx->hw);
   ctx->stats.zc_draws++;
   d->fetch = NULL;
   d->n_fetch = 0;
   d->blocks = NULL;
   d->n_blocks = 0;
   d->indices = NULL;
   return true;
}

void
sgx_draw_fini(struct sgx_context *ctx)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);

   sgx_draw530_fini(ctx);
   simple_mtx_lock(&screen->lock);
   for (unsigned i = 0; i < ctx->n_gs_mem; i++)
      sgxws_bo_free(screen->dev, &ctx->gs_mem[i].bo);
   ctx->n_gs_mem = 0;
   simple_mtx_unlock(&screen->lock);
   free(ctx->gs_gen);
   ctx->gs_gen = NULL;
   ctx->n_gs_gen = ctx->max_gs_gen = 0;
   if (!ctx->vcache)
      return;
   simple_mtx_lock(&screen->lock);
   list_for_each_entry_safe (struct vcache_entry, v, &ctx->vcache_lru, link)
      vcache_free(ctx, v);
   list_for_each_entry_safe (struct vcache_chunk, k, &ctx->vcache_chunks,
                             link) {
      sgxws_bo_free(screen->dev, &k->bo);
      free(k);
   }
   simple_mtx_unlock(&screen->lock);
   _mesa_hash_table_destroy(ctx->vcache, NULL);
   ctx->vcache = NULL;
}

/* The corner of an expanded primitive (expanded_vertex's order) that is
 * GL's provoking vertex: the last, as listed, for every primitive (a strip's
 * odd triangle t+1, t, t+2 ends on t+2, a line loop's closing line on 0);
 * a polygon's first; the first with flatshade_first (a fan's t+1, a
 * strip's odd triangle t, an adjacency strip's 2t), except a quad's */
static unsigned
provoking_corner(enum mesa_prim mode, unsigned per, unsigned prim, bool first)
{
   if (mode == MESA_PRIM_POLYGON)
      return 0;
   /* (a quad's is its last vertex either way: the screen doesn't say quads
    * follow the provoking vertex convention) */
   if (!first || mode == MESA_PRIM_QUADS || mode == MESA_PRIM_QUAD_STRIP)
      return per - 1;
   if (mode == MESA_PRIM_TRIANGLE_FAN ||
       ((mode == MESA_PRIM_TRIANGLE_STRIP ||
         mode == MESA_PRIM_TRIANGLE_STRIP_ADJACENCY) &&
        (prim & 1)))
      return 1;
   return 0;
}

/* a repeat's stores: as much room as the largest buffer, made once (a
 * larger buffer later repeats fewer primitives) */
static bool
xfb_scratch(struct sgx_context *ctx)
{
   unsigned size = 0;

   if (sgxws_bo_valid(&ctx->xfb_scratch))
      return true;
   for (unsigned b = 0; b < ctx->num_so_targets; b++)
      if (ctx->so_targets[b])
         size = MAX2(size, ctx->so_targets[b]->buffer_size);
   size = align(MAX2(size, 4096), 4096);
   if (sgxws_bo_alloc(sgx_screen(ctx->base.screen)->dev, &ctx->xfb_scratch,
                      SGXWS_MEM_VERTEX, size, 0x1000))
      return false;
   ctx->xfb_scratch_size = size;
   return true;
}

/* Varyings in memory (docs/GL3.md "Varyings past the ten sets"): a
 * piece's vertex i (whole primitives of per vertices, the provoking one at
 * the first place with flatshade_first, else the last) gets its record in
 * the piece, its primitive's provoking record P and its weights: the
 * provoking vertex's record is P = per * p + per - 1, weights (0, 0); the
 * others' per * p and per * p + 1, weights (1, 0) and (0, 1) */
static void
spill_vertex(uint32_t *dst, unsigned i, unsigned per, bool first)
{
   unsigned p = i / per, c = i % per, pc = first ? 0 : per - 1;
   unsigned rec = per * p + per - 1;
   float b0 = 0.0f, b1 = 0.0f;

   if (c != pc) {
      unsigned k = c < pc ? c : c - 1;

      rec = per * p + k;
      b0 = k == 0 ? 1.0f : 0.0f;
      b1 = k == 1 ? 1.0f : 0.0f;
   }
   dst[0] = rec;
   dst[1] = fui((float)(per * p + per - 1));
   dst[2] = fui(b0);
   dst[3] = fui(b1);
}

/* vertices a piece holds: whole points, lines and triangles, its records at
 * most 64 KiB */
static unsigned
spill_piece(const struct sgx_pipe_shader *vs)
{
   unsigned dw = vs->vary ? MAX2(vs->vary->mem_dwords, 1u) : 1;

   return CLAMP(16384 / dw / 6 * 6, 6, 3072);
}

/* the piece's record block, in both programs (sgx_frame.c ubo_copy: the two
 * with the same tag share one), after the draw's uniform blocks */
static void
spill_ubos(struct sgx_context *ctx, struct sgxws_draw *d, unsigned bytes)
{
   static const uint32_t tag;
   unsigned n = 0;

   for (unsigned i = 0; i < d->n_ubos; i++)
      if (!ctx->draw_ubos[i].scratch)
         ctx->draw_ubos[n++] = ctx->draw_ubos[i];
   for (unsigned s = 0; s < 2 && n < SGXWS_MAX_UBOS; s++) {
      struct sgxws_ubo *u = &ctx->draw_ubos[n];

      if (ctx->spill_sa[s] < 0 && !ctx->spill_mem[s])
         continue;
      memset(u, 0, sizeof(*u));
      u->data = &tag;
      u->bytes = MAX2(bytes, 16u);
      u->scratch = true;
      u->fs = s;
      u->sa = ctx->spill_sa[s];
      u->mem = ctx->spill_mem[s];
      n++;
   }
   ctx->n_draw_ubos = n;
   d->ubos = ctx->draw_ubos;
   d->n_ubos = n;
}

/* Transform feedback (sgx_xfb, docs/GL3.md H4): the draw as a list of
 * its primitives' vertices in GL's order (expanded_vertex: a strip's odd
 * triangles t+1, t, t+2, a fan's 0, t+1, t+2), each gathered on its own with
 * its number in the capture in the slot input, so the vertex program runs
 * once for each and stores it at its buffers' address (SGX_K_XFB) + number *
 * stride.  Only whole primitives that fit in every buffer are captured;
 * unless nothing is drawn, the rest follow with their stores in
 * ctx->xfb_scratch, all at slot 0 (GL draws them).  A pass that repeats the
 * draw (MRT, planes: repeat) stores into the scratch too.  Returns the
 * vertices captured. */
static unsigned
xfb_draw(struct sgx_context *ctx, const struct pipe_draw_info *info,
         const struct pipe_draw_start_count_bias *draw, const void *indices,
         const struct fetch *f, unsigned n_fetch, unsigned vertex_dwords,
         struct sgxws_draw *d, struct sgx_pipe_shader *vs, uint32_t *vsc,
         bool repeat)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   enum mesa_prim mode = info->mode;
   unsigned count = draw->count, per, full, out;
   bool list = mode == MESA_PRIM_POINTS || mode == MESA_PRIM_LINES ||
               mode == MESA_PRIM_TRIANGLES;
   bool first = ctx->rasterizer && ctx->rasterizer->base.flatshade_first;

   if (!u_trim_pipe_prim(mode, &count))
      return 0;
   full = out = list ? count : expanded_count(mode, count);
   switch (u_reduced_prim(mode)) {
   case MESA_PRIM_POINTS:
      d->prim = SGXWS_POINTS;
      per = 1;
      break;
   case MESA_PRIM_LINES:
      d->prim = SGXWS_LINES;
      per = 2;
      break;
   default:
      d->prim = SGXWS_TRIANGLES;
      per = 3;
      break;
   }
   if (repeat && !xfb_scratch(ctx))
      return 0;
   for (unsigned b = 0; b < ctx->num_so_targets; b++) {
      struct pipe_stream_output_target *t = ctx->so_targets[b];
      unsigned stride = vs->xfb_stride[b] * 4;

      if (!t || !stride)
         continue;
      struct sgx_so_target *so = sgx_so_target(t);
      unsigned room = repeat ? ctx->xfb_scratch_size
                      : t->buffer_size > so->written ? t->buffer_size - so->written
                                                     : 0;

      out = MIN2(out, room / stride / per * per);
      if (!sgxws_bo_valid(&so->bo) &&
          sgxws_bo_alloc(screen->dev, &so->bo, SGXWS_MEM_VERTEX,
                         align(t->buffer_size, 4096), 0x1000))
         return 0;
      ctx->xfb_base[b] = repeat ? ctx->xfb_scratch.va : so->bo.va + so->written;
      sgxws_use_bo(ctx->hw, repeat ? &ctx->xfb_scratch : &so->bo, true);
   }
   ctx->xfb_prims_generated += repeat ? 0 : full / per;
   /* the primitives past the room: drawn unless nothing is (discard, or
    * the capture pass of a flat draw) */
   unsigned total = out;
   if (out < full && ctx->xfb_pass != SGX_XFB_CAPTURE &&
       !(ctx->rasterizer && ctx->rasterizer->base.rasterizer_discard) &&
       xfb_scratch(ctx))
      total = full;

   /* whole points, lines and triangles */
   const unsigned piece = vs->spill_slot ? spill_piece(vs) : 3072;
   for (unsigned p0 = 0, np; p0 < total; p0 += np) {
      /* the vertex constants again, with these addresses: the buffers', then
       * the scratch's past the room */
      if (p0 == 0 || (p0 == out && !repeat)) {
         if (p0 == out) {
            for (unsigned b = 0; b < PIPE_MAX_SO_BUFFERS; b++)
               ctx->xfb_base[b] = ctx->xfb_scratch.va;
            sgxws_use_bo(ctx->hw, &ctx->xfb_scratch, true);
         }
         ctx->n_draw_ubos = 0;
         if (vs->mem_dwords)
            mem_consts(ctx, MESA_SHADER_VERTEX, vs, vsc, 0, &d->vs_mem);
         else
            fill_consts(ctx, MESA_SHADER_VERTEX, vs, vsc, 0, NULL);
         d->n_ubos = ctx->n_draw_ubos;
         d->vs_consts = vsc;
      }
      np = MIN2(piece, (p0 < out ? out : total) - p0);
      uint32_t *v = staging(ctx, (size_t)np * vertex_dwords);

      if (!v)
         return repeat ? 0 : MIN2(p0, out);
      for (unsigned i = p0; i < p0 + np; i++) {
         unsigned k = i;
         /* a primitive turned so that flat_draw's provoking corner is where
          * a replay as a list finds it (first or last), winding kept */
         if (!list) {
            unsigned prim = i / per, c = i % per,
                     pc = provoking_corner(mode, per, prim, first);

            k = expanded_vertex(mode,
                                prim * per +
                                   (c + pc + 1 + (first ? per - 1 : 0)) % per,
                                full);
         }
         uint32_t index = info->index_size
                             ? get_index(info, indices, draw->start + k) +
                                  draw->index_bias
                             : draw->start + k;
         uint32_t *dst = v + (size_t)(i - p0) * vertex_dwords;

         for (unsigned e = 0; e < n_fetch; e++) {
            fetch_vertex(&f[e], index, dst);
            if (f[e].xfb_slot)
               dst[0] = i < out ? i : 0;
            if (f[e].spill_slot)
               spill_vertex(dst, i - p0, per, first);
            dst += f[e].dwords;
         }
      }
      d->verts = v;
      d->count = np;
      d->indices = NULL;
      if (vs->spill_slot)
         spill_ubos(ctx, d, np * vs->vary->mem_dwords * 4);
      SGX_DBG(DRAW, "xfb draw %s: vertices %u-%u of %u, %u captured%s\n",
              u_prim_name(mode), p0, p0 + np - 1, total, out,
              repeat ? " (repeat)" : "");
      if (sgx_drv_debug & SGX_DEBUG_DRAW) {
         for (unsigned e = 0; e < n_fetch; e++)
            fprintf(stderr, "sgx:   input %u: %s stride %u%s%s%s\n", e,
                    util_format_short_name(f[e].format), f[e].stride,
                    f[e].res ? " buffer" : " client", f[e].xfb_slot ? " slot" : "",
                    f[e].defaults ? " defaults" : "");
         for (unsigned i = 0; i < MIN2(np, 2); i++) {
            fprintf(stderr, "sgx:   vertex %u:", p0 + i);
            for (unsigned w = 0; w < vertex_dwords; w++)
               fprintf(stderr, " %08x", v[i * vertex_dwords + w]);
            fprintf(stderr, "\n");
         }
      }
      if (sgxws_draw(ctx->hw, d))
         fprintf(stderr, "sgx: capture of %u vertices dropped\n", np);
   }
   return repeat ? 0 : out;
}

/* A draw whose programs pass varyings in memory (sgx_pipe_shader.spill_slot):
 * a list of its primitives' vertices, each gathered on its own with its
 * spill input, in pieces of whole primitives, each piece its own record
 * block (spill_ubos).  Turned as xfb_draw turns them, so the provoking
 * vertex is first or last; inputs only flat outputs read (flat_draw's)
 * from it */
static void
spill_draw(struct sgx_context *ctx, const struct pipe_draw_info *info,
           const struct pipe_draw_start_count_bias *draw, const void *indices,
           const struct fetch *f, unsigned n_fetch, unsigned vertex_dwords,
           struct sgxws_draw *d, const struct sgx_pipe_shader *vs,
           uint32_t flat_inputs)
{
   enum mesa_prim mode = info->mode;
   unsigned count = draw->count, per, out;
   bool list = mode == MESA_PRIM_POINTS || mode == MESA_PRIM_LINES ||
               mode == MESA_PRIM_TRIANGLES;
   bool first = ctx->rasterizer && ctx->rasterizer->base.flatshade_first;

   if (!u_trim_pipe_prim(mode, &count))
      return;
   out = list ? count : expanded_count(mode, count);
   switch (u_reduced_prim(mode)) {
   case MESA_PRIM_POINTS:
      d->prim = SGXWS_POINTS;
      per = 1;
      break;
   case MESA_PRIM_LINES:
      d->prim = SGXWS_LINES;
      per = 2;
      break;
   default:
      d->prim = SGXWS_TRIANGLES;
      per = 3;
      break;
   }

   const unsigned piece = spill_piece(vs);
   for (unsigned p0 = 0; p0 < out; p0 += piece) {
      unsigned np = MIN2(piece, out - p0);
      uint32_t *v = staging(ctx, (size_t)np * vertex_dwords);

      if (!v)
         return;
      for (unsigned i = p0; i < p0 + np; i++) {
         unsigned prim = i / per, c = i % per,
                  pc = provoking_corner(mode, per, prim, first);
         unsigned k = i, kp = prim * per + pc;

         if (!list) {
            k = expanded_vertex(
               mode, prim * per + (c + pc + 1 + (first ? per - 1 : 0)) % per,
               out);
            kp = expanded_vertex(mode, kp, out);
         }
         uint32_t index = info->index_size
                             ? get_index(info, indices, draw->start + k) +
                                  draw->index_bias
                             : draw->start + k;
         /* (a line's copies from its other vertex: flat_ends) */
         if (ctx->flat_ends && per == 2) {
            kp = list ? prim * per + (c ^ 1)
                      : expanded_vertex(mode, prim * per + ((c ^ 1) + pc + 1 +
                                                            (first ? per - 1 : 0)) % per,
                                        out);
         }
         uint32_t pindex = info->index_size
                              ? get_index(info, indices, draw->start + kp) +
                                   draw->index_bias
                              : draw->start + kp;
         uint32_t *dst = v + (size_t)(i - p0) * vertex_dwords;

         for (unsigned e = 0; e < n_fetch; e++) {
            fetch_vertex(&f[e], flat_inputs >> e & 1 ? pindex : index, dst);
            if (f[e].spill_slot)
               spill_vertex(dst, i - p0, per, first);
            dst += f[e].dwords;
         }
      }
      d->verts = v;
      d->count = np;
      d->indices = NULL;
      d->n_indices = 0;
      spill_ubos(ctx, d, np * vs->vary->mem_dwords * 4);
      SGX_DBG(DRAW, "spill draw %s: vertices %u-%u of %u, %u words a vertex\n",
              u_prim_name(mode), p0, p0 + np - 1, out, vs->vary->mem_dwords);
      if (sgxws_draw(ctx->hw, d))
         fprintf(stderr, "sgx: draw of %u vertices dropped\n", np);
   }
}

/* flat_draw zero-copy: each primitive's vertices through 16-bit indices
 * packed as (provoking - base) << 8 | (vertex - base), the inputs the flat
 * outputs read DMAed at index >> 8 and the others at index & 0xff, all from
 * vertex base of their buffers.  A piece's vertices are within 256 of one
 * another, and the post-transform cache shares a vertex among the
 * primitives with its provoking vertex, where the gather runs the program
 * for every corner.  Nothing on the CPU but the indices. */

/* the end of a piece that starts at p0: whole primitives while their
 * vertices stay within 256 and the index limit */
static unsigned
flat_zc_piece(const uint32_t *ix32, unsigned p0, unsigned out, unsigned per,
              uint32_t *base)
{
   uint32_t lo = ~0u, hi = 0;
   unsigned p1 = p0;

   while (p1 < out) {
      uint32_t a = ix32[p1], b = ix32[p1];

      for (unsigned c = 1; c < per; c++) {
         a = MIN2(a, ix32[p1 + c]);
         b = MAX2(b, ix32[p1 + c]);
      }
      if (p1 > p0 && (MAX2(hi, b) - MIN2(lo, a) > 255 ||
                      p1 - p0 + per > SGXWS_MAX_INDICES))
         break;
      lo = MIN2(lo, a);
      hi = MAX2(hi, b);
      p1 += per;
   }
   *base = lo;
   return p1;
}

/* False, nothing drawn, to gather: a client array or an instanced input, a
 * primitive across 256 vertices or more, or pieces of fewer than 16
 * primitives on average (more draws than the gather saves) */
static bool
flat_zc(struct sgx_context *ctx, const struct pipe_draw_info *info,
        const struct pipe_draw_start_count_bias *draw, const void *indices,
        const struct fetch *f, unsigned n_fetch, struct sgxws_draw *d,
        uint32_t flat_inputs, unsigned out, unsigned per, bool list, bool first)
{
   enum mesa_prim mode = info->mode;
   struct sgxws_fetch zf[PIPE_MAX_ATTRIBS];
   uint32_t *ix32, lo = ~0u, hi = 0, base;
   uint16_t *ix;
   unsigned pieces = 0;

   if (!sgx_screen(ctx->base.screen)->zero_copy ||
       (sgx_drv_debug & SGX_DEBUG_NO_FLAT_ZC) || ctx->vs->vertex_id_slot ||
       !n_fetch || n_fetch > PIPE_MAX_ATTRIBS || !out)
      return false;
   for (unsigned e = 0; e < n_fetch; e++)
      if (!f[e].raw || !f[e].res || f[e].vertex_id || f[e].xfb_slot ||
          f[e].spill_slot || f[e].prim_id || f[e].divisor || f[e].dwords != 4 ||
          !f[e].raw_bytes || (f[e].raw_bytes & 3) || (f[e].stride & 3) ||
          f[e].stride > 0xffff || (f[e].offset & 3))
         return false;
   if (!(ix32 = staging(ctx, out)))
      return false;
   /* (a primitive across 256 vertices gives up at once: a mesh without
    * locality costs the gather no more than this primitive's indices) */
   for (unsigned i = 0; i < out; i += per) {
      uint32_t a = ~0u, b = 0;

      for (unsigned c = 0; c < per; c++) {
         unsigned k = list ? i + c : expanded_vertex(mode, i + c, out);
         uint32_t x = info->index_size
                         ? get_index(info, indices, draw->start + k) + draw->index_bias
                         : draw->start + k;

         ix32[i + c] = x;
         a = MIN2(a, x);
         b = MAX2(b, x);
      }
      if (b - a > 255)
         return false;
      lo = MIN2(lo, a);
      hi = MAX2(hi, b);
   }
   /* (and as soon as the pieces are too many) */
   for (unsigned p0 = 0; p0 < out; pieces++) {
      if ((size_t)(pieces + 1) * 16 * per > out)
         return false;
      p0 = flat_zc_piece(ix32, p0, out, per, &base);
   }
   for (unsigned e = 0; e < n_fetch; e++)
      if (!sgx_buffer_vbo(ctx, f[e].res, f[e].offset + lo * f[e].stride,
                          (hi - lo) * f[e].stride + f[e].raw_bytes))
         return false;
   if (!(ix = index_staging(ctx, MIN2(out, SGXWS_MAX_INDICES))))
      return false;
   d->fetch = zf;
   d->n_fetch = n_fetch;
   d->blocks = NULL;
   d->n_blocks = 0;
   d->verts = NULL;
   d->verts_va = d->idx_va = 0;
   d->indices = ix;
   d->count = 0x10000; /* (16-bit indices) */
   for (unsigned p0 = 0, p1; p0 < out; p0 = p1) {
      p1 = flat_zc_piece(ix32, p0, out, per, &base);
      for (unsigned i = p0; i < p1; i += per) {
         unsigned pc = provoking_corner(mode, per, i / per, first);

         /* (a line's copies from its other vertex: flat_ends) */
         for (unsigned c = 0; c < per; c++)
            ix[i - p0 + c] = (uint16_t)((ix32[i + (ctx->flat_ends ? c ^ 1 : pc)] - base) << 8 |
                                        (ix32[i + c] - base));
      }
      for (unsigned e = 0; e < n_fetch; e++) {
         bool flat = flat_inputs >> e & 1;

         zf[e] = (struct sgxws_fetch){
            .va = f[e].res->vbo.va + f[e].offset + base * f[e].stride,
            .stride = f[e].stride,
            .dwords = f[e].raw_bytes / 4,
            .reg = 4 * e,
            .idx_op = flat ? SGXWS_IDX_SHR : SGXWS_IDX_AND,
            .idx_arg = flat ? 8 : 0xff};
      }
      d->n_indices = p1 - p0;
      if (sgxws_draw(ctx->hw, d))
         fprintf(stderr, "sgx: draw of %u vertices dropped\n", p1 - p0);
   }
   /* (after the draws: zc_draw_resident) */
   for (unsigned e = 0; e < n_fetch; e++)
      f[e].res->vbo_seq = sgxws_next_seq(ctx->hw);
   SGX_DBG(DRAW, "zero-copy flat draw %s: %u vertices in %u pieces, inputs %#x provoking\n",
           u_prim_name(mode), out, pieces, flat_inputs);
   ctx->stats.zc_draws++;
   d->fetch = NULL;
   d->n_fetch = 0;
   d->indices = NULL;
   d->n_indices = 0;
   return true;
}

/* A draw whose vertex program has flat outputs read from inputs nothing
 * else reads (sgx_pipe_shader.flat_inputs): the PDS iterates only the
 * color source flat, so the draw is a list of its primitives' vertices,
 * each gathered on its own, those inputs from its primitive's provoking
 * vertex.  Every vertex of a primitive then computes the same flat outputs
 * and the plane through them is that value.  Lines and triangles, through
 * flat_zc where it can. */
static void
flat_draw(struct sgx_context *ctx, const struct pipe_draw_info *info,
          const struct pipe_draw_start_count_bias *draw, const void *indices,
          const struct fetch *f, unsigned n_fetch, unsigned vertex_dwords,
          struct sgxws_draw *d, uint32_t flat_inputs)
{
   enum mesa_prim mode = info->mode;
   unsigned count = draw->count, per, out;
   bool list = mode == MESA_PRIM_LINES || mode == MESA_PRIM_TRIANGLES;
   bool first = ctx->rasterizer && ctx->rasterizer->base.flatshade_first;

   if (!u_trim_pipe_prim(mode, &count))
      return;
   out = list ? count : expanded_count(mode, count);
   if (u_reduced_prim(mode) == MESA_PRIM_LINES) {
      d->prim = SGXWS_LINES;
      per = 2;
   } else {
      d->prim = SGXWS_TRIANGLES;
      per = 3;
   }
   if (flat_zc(ctx, info, draw, indices, f, n_fetch, d, flat_inputs, out, per,
               list, first))
      return;

   const unsigned piece = 3072; /* whole lines and triangles */
   for (unsigned p0 = 0; p0 < out; p0 += piece) {
      unsigned np = MIN2(piece, out - p0);
      uint32_t *v = staging(ctx, (size_t)np * vertex_dwords);

      if (!v)
         return;
      /* a primitive at a time (piece and out are whole primitives): its
       * provoking vertex's index read once, no divide a vertex */
      for (unsigned i = p0, prim = p0 / per; i < p0 + np; i += per, prim++) {
         unsigned pc = provoking_corner(mode, per, prim, first);
         unsigned kp = list ? i + pc : expanded_vertex(mode, i + pc, out);
         uint32_t pindex = info->index_size
                              ? get_index(info, indices, draw->start + kp) +
                                   draw->index_bias
                              : draw->start + kp;

         uint32_t ix[3];

         for (unsigned c = 0; c < per; c++) {
            unsigned k = list ? i + c : expanded_vertex(mode, i + c, out);

            ix[c] = c == pc ? pindex
                    : info->index_size
                       ? get_index(info, indices, draw->start + k) + draw->index_bias
                       : draw->start + k;
         }
         for (unsigned c = 0; c < per; c++) {
            /* (a line's copies from its other vertex: flat_ends) */
            uint32_t from = ctx->flat_ends ? ix[c ^ 1] : pindex;
            uint32_t *dst = v + (size_t)(i + c - p0) * vertex_dwords;

            for (unsigned e = 0; e < n_fetch; e++) {
               if (f[e].prim_id)
                  prim_id_input(&f[e], mode, prim, dst);
               else
                  fetch_vertex(&f[e], flat_inputs >> e & 1 ? from : ix[c], dst);
               dst += f[e].dwords;
            }
         }
      }
      d->verts = v;
      d->count = np;
      d->indices = NULL;
      d->n_indices = 0;
      SGX_DBG(DRAW, "flat draw %s: vertices %u-%u of %u, inputs %#x provoking\n",
              u_prim_name(mode), p0, p0 + np - 1, out, flat_inputs);
      if (sgxws_draw(ctx->hw, d))
         fprintf(stderr, "sgx: draw of %u vertices dropped\n", np);
   }
}

/* gl_VertexID's values 0 to SGX_VID_TABLE - 1 for batch_zc's DMA: integers,
 * then floats */
#define SGX_VID_TABLE 8192

static bool
vid_table(struct sgx_context *ctx)
{
   uint32_t *p;

   if (sgxws_bo_valid(&ctx->vid_table))
      return true;
   if (sgxws_bo_alloc(sgx_screen(ctx->base.screen)->dev, &ctx->vid_table,
                      SGXWS_MEM_VERTEX, SGX_VID_TABLE * 8, 0x1000)) {
      memset(&ctx->vid_table, 0, sizeof(ctx->vid_table));
      return false;
   }
   p = ctx->vid_table.map;
   for (unsigned i = 0; i < SGX_VID_TABLE; i++) {
      p[i] = i;
      p[SGX_VID_TABLE + i] = fui((float)i);
   }
   return true;
}

/* batch_draw's instances zero-copy: every input raw in a buffer, instance
 * k's vertices at indices k * P to k * P + count - 1 (P the count's power of
 * two up).  The fetch program (sgxws_fetch.idx_op) takes a vertex's element
 * and gl_VertexID (from vid_table) at index & (P - 1), and an instanced
 * element's value at index >> log2(P * divisor): nothing gathered, the
 * indices all that is written.  False to gather. */
static bool
batch_zc(struct sgx_context *ctx, const struct pipe_draw_info *info,
         const struct pipe_draw_start_count_bias *draw, const struct fetch *f,
         unsigned n_fetch, struct sgxws_draw *d, uint32_t prim)
{
   enum mesa_prim mode = info->mode;
   unsigned count = draw->count, n = ctx->batch_instances;
   bool list = expanded_prim(mode) || mode == MESA_PRIM_TRIANGLE_STRIP;
   bool points = prim == SGXWS_POINTS;
   unsigned out = list ? expanded_count(mode, count) : count;
   unsigned p2 = util_next_power_of_two(MAX2(count, 1)), s = util_logbase2(p2);
   struct sgxws_fetch zf[PIPE_MAX_ATTRIBS];
   uint16_t *ix = NULL;
   unsigned chunk;

   /* (points: the identity list, as the points draw in sgx_draw_vbo_impl) */
   if (!sgx_screen(ctx->base.screen)->zero_copy || info->index_size || !out ||
       !n_fetch || n_fetch > PIPE_MAX_ATTRIBS || (points && p2 != count))
      return false;
   chunk = MIN2(65536 / p2, SGXWS_MAX_INDICES / out);
   if (!chunk)
      return false;
   /* (a power of two: a divisor's instances don't straddle two) */
   chunk = 1u << util_logbase2(chunk);
   for (unsigned e = 0; e < n_fetch; e++) {
      unsigned div = f[e].divisor;
      uint32_t stride = div ? f[e].inst_stride : f[e].stride;

      if (f[e].vertex_id) {
         if (draw->start + count > SGX_VID_TABLE || !vid_table(ctx))
            return false;
         continue;
      }
      if (!f[e].raw || !f[e].res || !f[e].raw_bytes || (f[e].raw_bytes & 3) ||
          (f[e].offset & 3) || (stride & 3) || stride > 0xffff ||
          (div && (!util_is_power_of_two_nonzero(div) || div > chunk)))
         return false;
      /* (its device copy made now: a later chunk's can't fail) */
      if (!sgx_buffer_vbo(ctx, f[e].res, f[e].offset, 0))
         return false;
   }
   if (!points) {
      unsigned c = MIN2(chunk, n);

      if (!(ix = index_staging(ctx, c * out)))
         return false;
      for (unsigned i = 0; i < out; i++)
         ix[i] = list ? expanded_vertex(mode, i, out) : i;
      for (unsigned k = 1; k < c; k++)
         for (unsigned i = 0; i < out; i++)
            ix[k * out + i] = ix[i] + k * p2;
   }
   for (unsigned k0 = 0; k0 < n; k0 += chunk) {
      unsigned c = MIN2(chunk, n - k0);

      for (unsigned e = 0; e < n_fetch; e++) {
         unsigned div = f[e].divisor;
         uint32_t off, bytes;

         zf[e] = (struct sgxws_fetch){.dwords = f[e].raw_bytes / 4,
                                      .reg = 4 * e,
                                      .idx_op = SGXWS_IDX_AND,
                                      .idx_arg = p2 - 1};
         if (f[e].vertex_id) {
            zf[e].va = ctx->vid_table.va +
                       ((f[e].vertex_id_int ? 0 : SGX_VID_TABLE) + draw->start) *
                          4;
            zf[e].stride = 4;
            zf[e].dwords = 1;
            continue;
         }
         if (div) {
            off = f[e].offset + k0 / div * f[e].inst_stride;
            bytes = ((k0 + c - 1) / div - k0 / div) * f[e].inst_stride +
                    f[e].raw_bytes;
            zf[e].stride = f[e].inst_stride;
            zf[e].idx_op = SGXWS_IDX_SHR;
            zf[e].idx_arg = s + util_logbase2(div);
         } else {
            off = f[e].offset + draw->start * f[e].stride;
            bytes = (count - 1) * f[e].stride + f[e].raw_bytes;
            zf[e].stride = f[e].stride;
         }
         sgx_buffer_vbo(ctx, f[e].res, off, bytes);
         zf[e].va = f[e].res->vbo.va + off;
      }
      d->fetch = zf;
      d->n_fetch = n_fetch;
      d->blocks = NULL;
      d->n_blocks = 0;
      d->indices = ix;
      d->n_indices = points ? 0 : c * out;
      d->count = c * p2;
      d->verts = NULL;
      d->verts_va = d->idx_va = 0;
      SGX_DBG(DRAW, "zero-copy batched draw %s x%u, instances %u-%u of %u\n",
              u_prim_name(mode), count, k0, k0 + c - 1, n);
      if (sgxws_draw(ctx->hw, d))
         fprintf(stderr, "sgx: draw of %u instances dropped\n", c);
      /* (after the draw: zc_draw_resident) */
      for (unsigned e = 0; e < n_fetch; e++)
         if (f[e].res)
            f[e].res->vbo_seq = sgxws_next_seq(ctx->hw);
      ctx->stats.zc_draws++;
   }
   d->fetch = NULL;
   d->n_fetch = 0;
   d->indices = NULL;
   d->n_indices = 0;
   return true;
}

/* the elements of instance k of a batched draw: f is instance 0's */
static void
instance_fetch(struct fetch *fk, const struct fetch *f, unsigned n_fetch,
               unsigned k)
{
   for (unsigned e = 0; e < n_fetch; e++) {
      fk[e] = f[e];
      if (f[e].divisor)
         fk[e].base += (size_t)(k / f[e].divisor) * f[e].inst_stride;
   }
}

/* An instanced draw whose vertex shader doesn't read gl_InstanceID, its
 * instances in one draw (sgx_draw_vbo; glamor's text and rectangles are a
 * 4-vertex strip an instance): instance k's vertices gathered after
 * instance k-1's with its instanced elements' values, and its primitives a
 * list of their own into them, as a strip or fan can't run on into the next
 * instance.  gl_VertexID stays the vertex's index in the draw. */
static void
batch_draw(struct sgx_context *ctx, const struct pipe_draw_info *info,
           const struct pipe_draw_start_count_bias *draw, const void *indices,
           const struct fetch *f, unsigned n_fetch, unsigned vertex_dwords,
           struct sgxws_draw *d, uint32_t flat_inputs, uint32_t prim)
{
   enum mesa_prim mode = info->mode;
   unsigned count = draw->count, n = ctx->batch_instances;
   bool list = expanded_prim(mode) || mode == MESA_PRIM_TRIANGLE_STRIP;
   bool points = prim == SGXWS_POINTS;
   unsigned out = list ? expanded_count(mode, count) : count;
   /* instances a draw: its vertices and indices under the index limit */
   unsigned chunk = SGXWS_MAX_INDICES / MAX2(out, count);
   struct fetch fk[PIPE_MAX_ATTRIBS];

   /* flat outputs from inputs of their own: an instance at a time */
   if (flat_inputs) {
      for (unsigned k = 0; k < n; k++) {
         instance_fetch(fk, f, n_fetch, k);
         flat_draw(ctx, info, draw, indices, fk, n_fetch, vertex_dwords, d,
                   flat_inputs);
      }
      return;
   }
   if (!out || !chunk)
      return;
   d->prim = prim == SGXWS_TRIANGLE_STRIP ? SGXWS_TRIANGLES : prim;
   if (batch_zc(ctx, info, draw, f, n_fetch, d, prim))
      return;
   for (unsigned k0 = 0; k0 < n; k0 += chunk) {
      unsigned c = MIN2(chunk, n - k0);
      size_t block_dwords = (size_t)count * vertex_dwords;
      /* the vertices, then an instanced element's values for the chunk's
       * instances (4 dwords each: a compiled vertex shader's) */
      uint32_t *v = staging(ctx, c * block_dwords + (size_t)c * 4);
      /* (points in list order: see the points draw in sgx_draw_vbo_impl) */
      uint16_t *ix = points ? NULL : index_staging(ctx, c * out);

      if (!v || (!points && !ix))
         break;
      /* the first instance's vertices fetched whole; the others copies of
       * them with their instanced elements' values put in, fetched once */
      instance_fetch(fk, f, n_fetch, k0);
      if (!info->index_size) {
         fetch_vertices(fk, n_fetch, draw->start, count, v, vertex_dwords);
      } else {
         for (unsigned i = 0; i < count; i++) {
            uint32_t index = get_index(info, indices, draw->start + i) +
                             draw->index_bias;
            uint32_t *dst = v + (size_t)i * vertex_dwords;

            for (unsigned e = 0; e < n_fetch; e++) {
               fetch_vertex(&fk[e], index, dst);
               dst += fk[e].dwords;
            }
         }
      }
      for (unsigned k = 1; k < c; k++)
         memcpy(v + k * block_dwords, v, block_dwords * 4);
      /* each instanced element's values fetched as one range (fetch_range's
       * loop for its format), then put into its instances' vertices */
      uint32_t *vals = v + c * block_dwords;
      unsigned off = 0;

      for (unsigned e = 0; e < n_fetch; off += f[e].dwords, e++) {
         unsigned div = f[e].divisor, first;
         struct fetch t;

         if (!div)
            continue;
         first = k0 / div;
         assert(f[e].dwords == 4);
         t = f[e];
         t.stride = f[e].inst_stride;
         fetch_range(&t, first, (k0 + c - 1) / div - first + 1, vals, 4);
         for (unsigned k = 1; k < c; k++) {
            const uint32_t *val = vals + ((k0 + k) / div - first) * 4;
            uint32_t *dst = v + k * block_dwords + off;

            for (unsigned i = 0; i < count; i++, dst += vertex_dwords)
               memcpy(dst, val, 16);
         }
      }
      if (!points) {
         for (unsigned i = 0; i < out; i++)
            ix[i] = list ? expanded_vertex(mode, i, out) : i;
         for (unsigned k = 1; k < c; k++)
            for (unsigned i = 0; i < out; i++)
               ix[k * out + i] = ix[i] + k * count;
      }
      d->verts = v;
      d->count = c * count;
      d->indices = ix;
      d->n_indices = points ? 0 : c * out;
      SGX_DBG(DRAW, "batched draw %s x%u, instances %u-%u of %u\n",
              u_prim_name(mode), count, k0, k0 + c - 1, n);
      if (sgxws_draw(ctx->hw, d))
         fprintf(stderr, "sgx: draw of %u instances dropped\n", c);
   }
   d->indices = NULL;
   d->n_indices = 0;
}

/* a draw that records nothing, and why (SGX_DEBUG=draw) */
#define SKIP(why)                                                              \
   do {                                                                        \
      SGX_DBG(DRAW, "draw skipped: %s\n", why);                               \
      return;                                                                  \
   } while (0)

/* Several draws of one primitive type in one call (immediate mode's
 * glBegin/glEnd blocks between state changes, glMultiDrawArrays): one draw
 * of their triangles or lines, each of their vertices fetched once.  A draw
 * costs more on the CPU than its few vertices (GoldSrc's world is a
 * GL_POLYGON a face).  False to draw them one by one: more indices than a
 * draw takes, or vertices too far apart to fetch as one range. */
static bool
merged_draw(struct sgx_context *ctx, const struct pipe_draw_info *info,
            const struct pipe_draw_start_count_bias *draws,
            unsigned num_draws, const void *indices, struct fetch *f,
            unsigned n_fetch, unsigned vertex_dwords, struct sgxws_draw *d)
{
   enum mesa_prim mode = info->mode;
   unsigned total = 0, j = 0, lo = ~0u, hi = 0;
   uint32_t *ix32, *v;
   uint16_t *ix;

   for (unsigned n = 0; n < num_draws; n++) {
      unsigned count = draws[n].count;

      if (u_trim_pipe_prim(mode, &count))
         total += expanded_count(mode, count);
      if (total > SGXWS_MAX_INDICES)
         return false;
   }
   if (!total)
      return true;
   if (!(ix32 = staging(ctx, total)) || !(ix = index_staging(ctx, total)))
      return false;
   for (unsigned n = 0; n < num_draws; n++) {
      unsigned count = draws[n].count, out_count;

      if (!u_trim_pipe_prim(mode, &count))
         continue;
      out_count = expanded_count(mode, count);
      for (unsigned i = 0; i < out_count; i++) {
         unsigned k = draws[n].start + expanded_vertex(mode, i, out_count);
         uint32_t index = info->index_size
                             ? get_index(info, indices, k) + draws[n].index_bias
                             : k;

         ix32[j++] = index;
         lo = MIN2(lo, index);
         hi = MAX2(hi, index);
      }
   }
   if (hi - lo >= 65536 || hi - lo + 1 > 4 * total + 64)
      return false;
   for (unsigned i = 0; i < total; i++)
      ix[i] = (uint16_t)(ix32[i] - lo);
   /* (the indices are copied out of the staging buffer first) */
   if (!(v = staging(ctx, (size_t)(hi - lo + 1) * vertex_dwords)))
      return false;
   fetch_vertices(f, n_fetch, lo, hi - lo + 1, v, vertex_dwords);
   d->prim = u_reduced_prim(mode) == MESA_PRIM_LINES ? SGXWS_LINES
                                                     : SGXWS_TRIANGLES;
   d->verts = v;
   d->count = hi - lo + 1;
   d->indices = ix;
   d->n_indices = total;
   SGX_DBG(DRAW, "draw %s x%u merged (%u indices, %u vertices)\n",
           u_prim_name(mode), num_draws, total, d->count);
   if (sgxws_draw(ctx->hw, d))
      fprintf(stderr, "sgx: draw of %u indices dropped\n", total);
   d->indices = NULL;
   return true;
}

/* The offset's constant term is units * r of window depth (GL 2.0 §3.5.4).
 * r is not one stored step: on the 24-bit target the EQUAL probe of
 * sgx_polyr2 sees origin/dev's ISP put units 8 at 0.5 + 8*2^-24, but one
 * step (2^-24) is not reliably resolvable -- dEQP-GLES2's
 * default_displacement_with_units fails at that scale and passes at four
 * steps.  r = 2^-20 here (and 2^-14 on a Z16 target): at 2^-22 and 2^-21
 * a thin sloped triangle kept pixels equal on Z24X8 and Z32F targets
 * (dEQP-GLES3 fixed24/float32_displacement_with_units). */
static float
depth_unit(const struct sgx_context *ctx)
{
   return ctx->framebuffer.zsbuf.format == PIPE_FORMAT_Z16_UNORM
             ? 1.0f / 16384.0f
             : 1.0f / 1048576.0f;
}

/* a geometry pass piece's count read from its slots (done) */
static void
gs_gen_read(struct sgx_context *ctx, struct sgx_gs_gen *g)
{
   const uint32_t *m = ctx->gs_mem[g->k].bo.map + g->off;
   uint64_t v = 0;

   for (unsigned p = 0; p < g->n; p++)
      v += (uint32_t)uif(m[(size_t)p * g->stride]);
   g->value = v / g->vpp;
   g->read = true;
}

/* chunk k's counts, before it is used again */
static void
gs_gen_fold(struct sgx_context *ctx, unsigned k)
{
   for (unsigned i = 0; i < ctx->n_gs_gen; i++)
      if (!ctx->gs_gen[i].read && ctx->gs_gen[i].k == k)
         gs_gen_read(ctx, &ctx->gs_gen[i]);
}

bool
sgx_gs_gen_sum(struct sgx_context *ctx, uint64_t lo, uint64_t hi, bool wait,
               bool flush, uint64_t *sum)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);

   *sum = 0;
   lo = MAX2(lo, ctx->gs_gen_base);
   hi = MIN2(hi, ctx->gs_gen_base + ctx->n_gs_gen);
   for (uint64_t s = lo; s < hi; s++) {
      struct sgx_gs_gen *g = &ctx->gs_gen[s - ctx->gs_gen_base];

      if (!g->read && !sgxws_seq_done(ctx->hw, g->seq)) {
         if (!wait) {
            if (flush && g->seq == sgxws_next_seq(ctx->hw))
               sgx_flush_frame(ctx);
            return false;
         }
         if (g->seq == sgxws_next_seq(ctx->hw))
            sgx_flush_frame(ctx);
         simple_mtx_lock(&screen->lock);
         if (sgxws_wait_idle(ctx->hw, 2000))
            fprintf(stderr, "sgx: a render did not finish\n");
         simple_mtx_unlock(&screen->lock);
      }
      if (!g->read)
         gs_gen_read(ctx, g);
      *sum += g->value;
   }
   return true;
}

void
sgx_gs_gen_trim(struct sgx_context *ctx, uint64_t lo)
{
   unsigned n = MIN2(lo > ctx->gs_gen_base ? lo - ctx->gs_gen_base : 0,
                     (uint64_t)ctx->n_gs_gen);

   memmove(ctx->gs_gen, ctx->gs_gen + n,
           (ctx->n_gs_gen - n) * sizeof(*ctx->gs_gen));
   ctx->n_gs_gen -= n;
   ctx->gs_gen_base += n;
}

/* a piece's counts while a query counts them: np input primitives from map
 * m, count_vec4 into each one's slots */
static void
gs_gen_add(struct sgx_context *ctx, const struct sgx_gs_variant *v, unsigned k,
           const uint32_t *m, unsigned np, uint32_t seq)
{
   if (ctx->n_gs_gen == ctx->max_gs_gen) {
      unsigned max = MAX2(16, ctx->max_gs_gen * 2);
      struct sgx_gs_gen *g = realloc(ctx->gs_gen, max * sizeof(*g));

      if (!g)
         return;
      ctx->gs_gen = g;
      ctx->max_gs_gen = max;
   }
   ctx->gs_gen[ctx->n_gs_gen++] = (struct sgx_gs_gen){
      .off = (m - ctx->gs_mem[k].bo.map) + v->info.count_vec4 * 4,
      .n = np,
      .stride = v->info.slots * v->info.n_out * 4,
      .seq = seq,
      .k = k,
      .vpp = v->info.prim == MESA_PRIM_POINTS  ? 1
             : v->info.prim == MESA_PRIM_LINES ? 2
                                               : 3,
   };
}

/* Geometry shaders (docs/GL3.md, "Geometry shaders on the GPU"): bytes of
 * device memory for a draw's records or slots, in ctx->gs_mem's chunks; the
 * chunk's index in *k.  False when every chunk is still in use */
static bool
gs_alloc(struct sgx_context *ctx, uint32_t bytes, uint32_t **map, uint32_t *va,
         unsigned *k)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   struct sgx_gs_chunk *c = ctx->n_gs_mem ? &ctx->gs_mem[ctx->gs_cur] : NULL;

   bytes = align(bytes, 64);
   if (!c || c->used + bytes > c->size) {
      int done = -1;

      c = NULL;
      /* (not the current one: the piece's records may be in it) */
      for (unsigned i = 0; i < ctx->n_gs_mem && !c; i++) {
         if (i == ctx->gs_cur || !sgxws_seq_done(ctx->hw, ctx->gs_mem[i].seq))
            continue;
         if (ctx->gs_mem[i].size >= bytes)
            c = &ctx->gs_mem[i];
         else
            done = i;
      }
      if (c)
         gs_gen_fold(ctx, c - ctx->gs_mem);
      if (!c) {
         /* a new chunk, else a done one too small made again */
         if (ctx->n_gs_mem < ARRAY_SIZE(ctx->gs_mem))
            c = &ctx->gs_mem[ctx->n_gs_mem];
         else if (done >= 0) {
            gs_gen_fold(ctx, done);
            sgxws_bo_free(screen->dev, &(c = &ctx->gs_mem[done])->bo);
         } else
            return false;
         uint32_t size = align(MAX2(bytes, 1u << 20), 0x10000);

         if (sgxws_bo_alloc(screen->dev, &c->bo, SGXWS_MEM_VERTEX, size,
                            0x1000)) {
            c->size = 0;
            return false;
         }
         c->size = size;
         c->seq = 0;
         if (c == &ctx->gs_mem[ctx->n_gs_mem])
            ctx->n_gs_mem++;
      }
      c->used = 0;
      ctx->gs_cur = c - ctx->gs_mem;
   }
   *map = c->bo.map + c->used / 4;
   *va = c->bo.va + c->used;
   *k = c - ctx->gs_mem;
   c->used += bytes;
   return true;
}

/* the input primitives of count vertices of mode, as a geometry shader
 * takes them */
static unsigned
gs_prims(enum mesa_prim mode, unsigned count)
{
   switch (mode) {
   case MESA_PRIM_POINTS:
      return count;
   case MESA_PRIM_LINES:
      return count / 2;
   case MESA_PRIM_LINE_STRIP:
      return count >= 2 ? count - 1 : 0;
   case MESA_PRIM_LINE_LOOP:
      return count >= 2 ? count : 0;
   case MESA_PRIM_LINES_ADJACENCY:
      return count / 4;
   case MESA_PRIM_LINE_STRIP_ADJACENCY:
      return count >= 4 ? count - 3 : 0;
   case MESA_PRIM_TRIANGLES:
      return count / 3;
   case MESA_PRIM_TRIANGLE_STRIP:
   case MESA_PRIM_TRIANGLE_FAN:
      return count >= 3 ? count - 2 : 0;
   case MESA_PRIM_TRIANGLES_ADJACENCY:
      return count / 6;
   case MESA_PRIM_TRIANGLE_STRIP_ADJACENCY:
      return count >= 6 ? (count - 4) / 2 : 0;
   default:
      return 0;
   }
}

/* the vertex (of the draw's) at corner c of input primitive p of n: GL's
 * order (provoking first: the strips' odd triangles and fans turned as the
 * draw module turns them); adjacency as gl_in has it, the corners at 0, 2
 * and 4 */
static unsigned
gs_corner(enum mesa_prim mode, unsigned p, unsigned c, unsigned n,
          unsigned count, bool first)
{
   switch (mode) {
   case MESA_PRIM_LINES:
      return 2 * p + c;
   case MESA_PRIM_LINE_STRIP:
   case MESA_PRIM_LINE_STRIP_ADJACENCY:
      return p + c;
   case MESA_PRIM_LINE_LOOP:
      return (p + c) % count;
   case MESA_PRIM_LINES_ADJACENCY:
      return 4 * p + c;
   case MESA_PRIM_TRIANGLES:
      return 3 * p + c;
   case MESA_PRIM_TRIANGLES_ADJACENCY:
      return 6 * p + c;
   case MESA_PRIM_TRIANGLE_STRIP: {
      static const uint8_t odd[2][3] = {{1, 0, 2}, {0, 2, 1}};

      return p + (p & 1 ? odd[first][c] : c);
   }
   case MESA_PRIM_TRIANGLE_FAN: {
      static const uint8_t fan[2][3] = {{0, 1, 2}, {1, 2, 0}};
      unsigned k = fan[first][c];

      return k ? p + k : 0;
   }
   case MESA_PRIM_TRIANGLE_STRIP_ADJACENCY: {
      /* GL 3.2 core, "Triangle strips with adjacency": triangle p's
       * corners and the vertices past its edges 1-2, 2-3 and 3-1 */
      const unsigned i = 2 * p;
      bool last = p + 1 == n;
      unsigned v[6];

      if (n == 1) {
         static const uint8_t only[6] = {0, 1, 2, 5, 4, 3};
         return only[c];
      }
      if (p == 0) {
         static const uint8_t lead[6] = {0, 1, 2, 6, 4, 3};
         return lead[c];
      }
      if (!(p & 1)) {
         v[0] = i, v[1] = i - 2, v[2] = i + 2, v[3] = last ? i + 5 : i + 6,
         v[4] = i + 4, v[5] = i + 3;
      } else {
         v[0] = i + 2, v[1] = i - 2, v[2] = i, v[3] = i + 3, v[4] = i + 4,
         v[5] = last ? i + 5 : i + 6;
      }
      return v[c];
   }
   default:
      return p;
   }
}

/* a geometry shader's input primitive class for a draw's mode */
static enum mesa_prim
gs_input_prim(enum mesa_prim mode)
{
   switch (mode) {
   case MESA_PRIM_LINE_STRIP_ADJACENCY:
      return MESA_PRIM_LINES_ADJACENCY;
   case MESA_PRIM_TRIANGLE_STRIP_ADJACENCY:
      return MESA_PRIM_TRIANGLES_ADJACENCY;
   case MESA_PRIM_LINES_ADJACENCY:
   case MESA_PRIM_TRIANGLES_ADJACENCY:
      return mode;
   default:
      return u_reduced_prim(mode);
   }
}

/* the copy draw's vertices start..start+count from the slots where they
 * are (a DMA each output vec4, nothing gathered) */
static void
gs_copy_draw(struct sgx_context *ctx, struct sgxws_draw *d,
             const struct fetch *f, unsigned n_fetch, unsigned start,
             unsigned count)
{
   struct sgxws_fetch zf[PIPE_MAX_ATTRIBS];

   for (unsigned e = 0; e < n_fetch; e++)
      zf[e] = (struct sgxws_fetch){
         .va = ctx->gs_slots_va + start * f[e].stride + f[e].offset,
         .stride = f[e].stride,
         .dwords = 4,
         .reg = 4 * e};
   d->fetch = zf;
   d->n_fetch = n_fetch;
   d->blocks = NULL;
   d->n_blocks = 0;
   d->indices = NULL;
   d->n_indices = 0;
   d->verts = NULL;
   d->verts_va = 0;
   d->count = count;
   SGX_DBG(DRAW, "geometry copy draw x%u\n", count);
   if (sgxws_draw(ctx->hw, d))
      fprintf(stderr, "sgx: geometry copy draw of %u vertices dropped\n",
              count);
   d->fetch = NULL;
   d->n_fetch = 0;
}

static void sgx_draw_vbo_impl(struct pipe_context *pctx,
                              const struct pipe_draw_info *info,
                              unsigned drawid_offset,
                              const struct pipe_draw_indirect_info *indirect,
                              const struct pipe_draw_start_count_bias *draws,
                              unsigned num_draws);

/* A piece's capture (transform feedback of the geometry shader's outputs):
 * the pass waited for, its counts read, and the filled slots in GL's order
 * drawn as an indexed list through the copy with the capture, capture only
 * (xfb_draw gathers them from the slots on the CPU). The CPU waits: only a
 * draw with a geometry shader and a capture. False: not captured */
static bool
gs_capture(struct sgx_context *ctx, const struct sgx_gs_variant *v,
           unsigned drawid, const uint32_t *smap, uint32_t sva, unsigned np)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   const unsigned slots = v->info.slots, stride = slots * v->info.n_out * 4;
   uint32_t *ix = malloc((size_t)np * slots * 4);
   unsigned ni = 0;

   if (!ix)
      return false;
   sgx_flush_frame(ctx);
   simple_mtx_lock(&screen->lock);
   if (sgxws_wait_idle(ctx->hw, 2000))
      fprintf(stderr, "sgx: a render did not finish\n");
   simple_mtx_unlock(&screen->lock);
   for (unsigned p = 0; p < np; p++) {
      unsigned c =
         MIN2((uint32_t)uif(smap[(size_t)p * stride + v->info.count_vec4 * 4]),
              slots);

      for (unsigned s = 0; s < c; s++)
         ix[ni++] = p * slots + s;
   }
   if (ni) {
      struct pipe_draw_info xi = {
         .mode = v->info.prim,
         .index_size = 4,
         .has_user_indices = true,
         .index.user = ix,
         .instance_count = 1,
         .max_index = np * slots - 1,
      };
      struct pipe_draw_start_count_bias xd = {.start = 0, .count = ni};
      struct sgx_pipe_shader *vs = ctx->vs;

      ctx->vs = v->copy_xfb;
      ctx->gs_copy = v;
      ctx->gs_slots_va = sva;
      ctx->gs_capture = smap;
      ctx->xfb_pass = SGX_XFB_CAPTURE;
      sgx_draw_vbo_impl(&ctx->base, &xi, drawid, NULL, &xd, 1);
      ctx->xfb_pass = SGX_XFB_BOTH;
      ctx->gs_capture = NULL;
      ctx->gs_copy = NULL;
      ctx->vs = vs;
   }
   free(ix);
   return true;
}

/* A stage's sampled units made ready before the draw records anything (it
 * may wait): cube maps sampled without mipmapping from their level-0 copy,
 * the device tail past a view's last level, decoded sRGB copies.  Only the
 * units so samples: a view left bound to another unit is not this draw's.
 * fs: the fragment variant (read only for the fragment stage).  NULL when
 * ready, else why not */
static const char *
units_ready(struct sgx_context *ctx, const struct sgx_pipe_shader *so,
            struct pipe_sampler_view *const *views,
            struct pipe_sampler_state *const *samplers, bool vtx,
            const struct sgx_pipe_shader *fs)
{
   uint32_t used = sgx_fs_textures_used(so);

   for (unsigned unit = 0; unit < PIPE_MAX_SAMPLERS; unit++) {
      struct pipe_sampler_view *view = used >> unit & 1 ? views[unit] : NULL;

      /* (a buffer texture is read by loads: lower_tbo) */
      if (view && view->target == PIPE_BUFFER)
         continue;
      /* an NPOT cube is read by the fragment program's taps alone
       * (sgx_lower_npot_cube): the TPU's own read of one locks the 3D.
       * A unit the shader only takes the size of has no read */
      if (view && sgx_tex_npot_cube(view->texture) &&
          (vtx || !(fs->npot_cube >> unit & 1)) &&
          !(sgx_shader_query_units(so) >> unit & 1)) {
         if (!ctx->warned_cube)
            fprintf(stderr, "sgx: an NPOT cube map sampled where the "
                            "program can't read it, not drawn\n");
         ctx->warned_cube = true;
         return "an NPOT cube map it can't read";
      }
      /* stopgap for the other NPOT cubes (32-bit words, depth): no
       * layout is known for NPOT cube faces, and sampling one of 16
       * texels or more, or its mipmaps, locks the 3D (piglit cubemap
       * npot: a recovery a draw) */
      if (view && view->texture->target == PIPE_TEXTURE_CUBE &&
          !sgx_tex_npot_cube(view->texture) &&
          !(sgx_shader_query_units(so) >> unit & 1) &&
          !util_is_power_of_two_or_zero(view->texture->width0) &&
          (view->texture->width0 >= 16 ||
           (samplers[unit] &&
            samplers[unit]->min_mip_filter != PIPE_TEX_MIPFILTER_NONE &&
            view->u.tex.last_level > view->u.tex.first_level))) {
         if (!ctx->warned_cube)
            fprintf(
               stderr,
               "sgx: NPOT cube maps of 16 texels or more, or mipmapped, not drawn yet\n");
         ctx->warned_cube = true;
         return "an NPOT cube map of 16 texels or more, or mipmapped";
      }
      /* sampled past its last level: the device tail from that level;
       * without mipmaps, the base level its own */
      if (view && samplers[unit] && view->target != PIPE_BUFFER)
         sgx_resource_tail(
            ctx, sgx_resource(view->texture), view->u.tex.first_level,
            view->u.tex.last_level,
            samplers[unit]->min_mip_filter != PIPE_TEX_MIPFILTER_NONE);
      if (view && sgx_tex_uses_cube0(view, samplers[unit]) &&
          !sgx_resource_cube0(ctx, sgx_resource(view->texture),
                              sgx_tex_cube0_level(view)))
         return "no level-0 copy of a cube map";
      /* the decoded copy the program samples, current */
      if (view && !vtx && (fs->srgb16 >> unit & 1) &&
          !sgx_resource_srgb16(ctx, sgx_resource(view->texture)))
         return "no decoded copy of an sRGB texture";
   }
   return NULL;
}

#define GS_SKIP(why)                                                           \
   do {                                                                        \
      if (!ctx->warned_gs)                                                     \
         fprintf(stderr, "sgx: geometry shader draw skipped: %s\n", why);      \
      ctx->warned_gs = true;                                                   \
      return;                                                                  \
   } while (0)

/* A draw with a geometry shader: in pieces of whole input primitives, each
 * corner's vertex shader inputs gathered into records, the pass drawn in
 * the frame's pre-pass (sgxws_pre_draw: its stores ordered before the
 * frame's loads), then the slots drawn in the frame by the copy program */
static void
gs_draw(struct sgx_context *ctx, const struct pipe_draw_info *info,
        unsigned drawid_offset, const struct pipe_draw_start_count_bias *draws,
        unsigned num_draws)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   bool first = ctx->rasterizer && ctx->rasterizer->base.flatshade_first;
   const struct sgx_gs_variant *v;
   const char *why = NULL;

   if (ctx->vs->kind != SGX_SHADER_COMPILED)
      GS_SKIP("a vertex shader that isn't compiled");
   if (!(v = sgx_gs_for(ctx, ctx->vs, ctx->gs, first, &why)))
      GS_SKIP(why ? why : "no geometry pass");
   if (info->instance_count > 1)
      GS_SKIP("instances");
   if (gs_input_prim(info->mode) != ctx->gs->nir->info.gs.input_primitive)
      return; /* (GL's error) */
   if (!v->info.slots)
      return;
   if (!v->pass->vertex_id_slot || v->pass->n_attribs > PIPE_MAX_ATTRIBS)
      GS_SKIP("a geometry pass without its vertex id");
   if (v->copy->spill_slot && !v->copy->gs_copy_ld)
      GS_SKIP("geometry shader outputs past the varying sets");

   /* the pass's units: the vertex shader's, then the geometry shader's from
    * tex_base; its variant for their views (vs_for), and the views ready */
   struct pipe_sampler_view *pviews[PIPE_MAX_SAMPLERS];
   struct pipe_sampler_state *psmp[PIPE_MAX_SAMPLERS];
   const uint32_t pused = sgx_fs_textures_used(v->pass);
   uint32_t ptbo[PIPE_MAX_SAMPLERS] = {0};
   struct sgx_resource *held[PIPE_MAX_SAMPLERS];
   unsigned n_held = 0;

   ctx->n_draw_tbos = 0;
   ctx->tbo_failed = false;
   for (unsigned u = 0; u < PIPE_MAX_SAMPLERS; u++) {
      bool g = u >= v->tex_base;

      pviews[u] = g ? ctx->gs_views[u - v->tex_base] : ctx->vs_views[u];
      psmp[u] = g ? ctx->gs_samplers[u - v->tex_base] : ctx->vs_samplers[u];
      /* a buffer texture's address now (pass_tbo) */
      if ((pused >> u & 1) && pviews[u] && pviews[u]->target == PIPE_BUFFER) {
         ptbo[u] = tbo_address(ctx, pviews[u]);
         if (ctx->tbo_failed)
            GS_SKIP("no device copy of a buffer texture");
         if (ptbo[u])
            held[n_held++] = sgx_resource(pviews[u]->texture);
      }
   }
   ctx->pass_views = pviews;
   ctx->pass_samplers = psmp;
   struct sgx_pipe_shader *pv =
      sgx_vs_for(ctx, v->pass, NULL, NULL, false, false, false, 0);
   const char *uwhy =
      pv ? units_ready(ctx, v->pass, pviews, psmp, true, NULL) : "no variant";
   ctx->pass_views = NULL;
   ctx->pass_samplers = NULL;
   if (uwhy)
      GS_SKIP(uwhy);
   if (!pv->vertex_id_slot || pv->n_attribs > PIPE_MAX_ATTRIBS)
      GS_SKIP("a geometry pass variant without its vertex id");

   const unsigned verts = v->info.verts_in;
   const bool capture =
      ctx->num_so_targets && v->copy_xfb && v->copy_xfb->xfb_slot;
   const unsigned rec = (v->record_vec4s + v->vertex_id) * 4; /* dwords */
   const unsigned slot_bytes = v->info.slots * v->info.n_out * 16;
   const unsigned piece =
      MAX2(MIN2(3072u, SGXWS_MAX_INDICES / v->info.slots), 1u);
   struct fetch f[PIPE_MAX_ATTRIBS];
   const void *indices = NULL;

   if (v->record_vec4s > PIPE_MAX_ATTRIBS)
      GS_SKIP("vertex shader inputs");
   for (unsigned e = 0; e < v->record_vec4s; e++) {
      if (!setup_fetch(ctx, e, &f[e]))
         GS_SKIP("a vertex input it can't fetch");
      f[e].dwords = 4;
      f[e].defaults = true;
      f[e].raw = false;
   }
   if (info->index_size)
      indices = info->has_user_indices
                   ? info->index.user
                   : sgx_resource(info->index.resource)->data;

   for (unsigned n = 0; n < num_draws; n++) {
      const unsigned count = draws[n].count;
      const unsigned prims = gs_prims(info->mode, count);
      const uint32_t base = ctx->gs_restart ? ctx->gs_prim_base : 0;

      if (ctx->gs_restart)
         ctx->gs_prim_base += prims;
      for (unsigned p0 = 0, np; p0 < prims; p0 += np) {
         uint32_t *rmap, *smap, rva, sva, vsc[SGX_MAX_CONSTS] = {0};
         unsigned rk, sk;

         np = MIN2(piece, prims - p0);
         simple_mtx_lock(&screen->lock);
         if (!gs_alloc(ctx, np * verts * rec * 4, &rmap, &rva, &rk) ||
             !gs_alloc(ctx, np * slot_bytes, &smap, &sva, &sk)) {
            simple_mtx_unlock(&screen->lock);
            GS_SKIP("no memory for its slots");
         }
         /* the records: each corner's inputs as the draw fetches them, then
          * its vertex id */
         for (unsigned p = 0; p < np; p++) {
            for (unsigned c = 0; c < verts; c++) {
               unsigned k =
                  gs_corner(info->mode, p0 + p, c, prims, count, first);
               uint32_t index =
                  info->index_size
                     ? get_index(info, indices, draws[n].start + k) +
                          draws[n].index_bias
                     : draws[n].start + k;
               uint32_t *dst = rmap + (size_t)(p * verts + c) * rec;

               for (unsigned e = 0; e < v->record_vec4s; e++)
                  fetch_vertex(&f[e], index, dst + 4 * e);
               if (v->vertex_id)
                  dst[v->record_vec4s * 4] = index;
            }
         }

         /* the pass: np points, its vertex id the primitive in the piece
          * (any other input 0, 0, 0, 1) */
         struct fetch fv = {0};
         const unsigned na = pv->n_attribs;
         uint32_t *vid = staging(ctx, (size_t)np * na * 4);

         if (!vid || !begin_frame(ctx, false)) {
            simple_mtx_unlock(&screen->lock);
            return;
         }
         setup_vertex_id(&fv, pv->vertex_id_int);
         fv.dwords = 4;
         for (unsigned p = 0; p < np; p++) {
            for (unsigned e = 0; e < na; e++) {
               uint32_t *dst = vid + 4 * (p * na + e);

               if (e + 1 == pv->vertex_id_slot) {
                  fetch_vertex(&fv, p, dst);
               } else {
                  dst[0] = dst[1] = dst[2] = 0;
                  dst[3] = fui(1.0f);
               }
            }
         }
         SGX_DBG(DRAW, "geometry pass x%u: %u inputs, vertex id %u\n", np, na,
                 pv->vertex_id_slot - 1);
         ctx->gs_words[0] = rva;
         ctx->gs_words[1] = sva;
         ctx->gs_words[2] = base + p0;
         ctx->n_draw_ubos = 0;
         struct sgxws_const_mem vs_mem = {0};

         uint64_t sampled = 0;

         ctx->pass_views = pviews;
         ctx->pass_samplers = psmp;
         ctx->pass_tbo = ptbo;
         if (pv->mem_dwords)
            mem_consts(ctx, MESA_SHADER_VERTEX, pv, vsc, 0, &vs_mem);
         else
            fill_consts(ctx, MESA_SHADER_VERTEX, pv, vsc, 0, NULL);
         /* its samples' states from sa10, as a vertex program's */
         bool tex_ok = dep_states(ctx, pv, pviews, psmp, vsc, 10, &sampled, 32);
         ctx->pass_views = NULL;
         ctx->pass_samplers = NULL;
         ctx->pass_tbo = NULL;
         if (!tex_ok) {
            simple_mtx_unlock(&screen->lock);
            GS_SKIP("a geometry pass texture the GPU can't sample");
         }

         struct sgxws_state st = {
            .vp_scale = {16, 16, 0.5f},
            .vp_translate = {16, 16, 0.5f},
            .line_width = 1,
         };
         uint32_t fsc[SGXWS_FS_UNIFORM_DWORDS] = {0};
         struct sgxws_draw d = {
            .prim = SGXWS_POINTS,
            .verts = vid,
            .count = np,
            .vs = &pv->prog,
            .fs = &ctx->fs_uniform,
            .state = &st,
            .fs_consts = fsc,
            .vs_consts = vsc,
            .vs_mem = vs_mem,
            .ubos = ctx->draw_ubos,
            .n_ubos = ctx->n_draw_ubos,
         };
         int e = sgxws_pre_draw(ctx->hw, &d);

         if (e == -E2BIG) {
            /* the pre-pass is full: the frame goes, with it */
            sgxws_flush(ctx->hw, 0);
            ctx->recording = NULL;
            ctx->stats.fl_other++;
            e = begin_frame(ctx, false) ? sgxws_pre_draw(ctx->hw, &d) : -EIO;
         }
         simple_mtx_unlock(&screen->lock);
         if (e) {
            if (!ctx->warned_gs)
               fprintf(stderr, "sgx: geometry pass dropped (%d)\n", e);
            ctx->warned_gs = true;
            return;
         }

         /* a capture: the pass waited for, then the filled slots in order
          * through the copy with the capture, nothing drawn (the copy
          * below draws). Its draw counts the generated primitives */
         bool captured =
            capture && gs_capture(ctx, v, drawid_offset + n, smap, sva, np);

         /* the slots, drawn as a list by the copy program */
         struct pipe_draw_info ci = {
            .mode = v->info.prim,
            .instance_count = 1,
            .max_index = ~0u,
         };
         struct pipe_draw_start_count_bias cd = {.start = 0,
                                                 .count = np * v->info.slots};
         struct sgx_pipe_shader *vs = ctx->vs;

         ctx->vs =
            ctx->rt_layered && v->copy_layered ? v->copy_layered : v->copy;
         ctx->gs_copy = v;
         ctx->gs_slots_va = sva;
         sgx_draw_vbo_impl(&ctx->base, &ci, drawid_offset + n, NULL, &cd, 1);
         ctx->gs_copy = NULL;
         ctx->vs = vs;
         /* (after the draw: a full frame may have gone with it) */
         simple_mtx_lock(&screen->lock);
         ctx->gs_mem[rk].seq = ctx->gs_mem[sk].seq = sgxws_next_seq(ctx->hw);
         for (unsigned i = 0; i < n_held; i++)
            held[i]->vbo_seq = ctx->gs_mem[rk].seq;
         simple_mtx_unlock(&screen->lock);
         if (ctx->gen_queries && !captured)
            gs_gen_add(ctx, v, sk, smap, np, ctx->gs_mem[sk].seq);
      }
   }
}

static void
sgx_draw_vbo_impl(struct pipe_context *pctx, const struct pipe_draw_info *info,
                  unsigned drawid_offset,
                  const struct pipe_draw_indirect_info *indirect,
                  const struct pipe_draw_start_count_bias *draws,
                  unsigned num_draws)
{
   struct sgx_context *ctx = sgx_context(pctx);
   struct sgx_screen *screen = sgx_screen(pctx->screen);
   struct sgxws_state st;
   struct sgxws_draw d = {0};
   struct sgxws_blend epi = {0};
   const struct sgxws_blend *blend = NULL;
   uint32_t query_va = 0;
   /* (vsc and fsk zeroed only as far as the winsys reads them: 2 KB a draw
    * otherwise) */
   uint32_t fsc[SGXWS_FS_UNIFORM_DWORDS] = {0}, vsc[SGX_MAX_CONSTS];
   uint32_t fsk[9 + SGX_MAX_CONSTS], tex[PIPE_MAX_SAMPLERS][4];
   const void *indices = NULL;
   struct fetch f[PIPE_MAX_ATTRIBS];
   unsigned n_fetch = 1, vertex_dwords = 0;
   float color[4];
   uint32_t prim;
   /* the sampler units this draw reads: fragment unit u bit u, vertex unit u
    * bit 32 + u (sampled_view) */
   uint64_t sampled = 0;
   bool compiled, raw = false;
   bool points = info->mode == MESA_PRIM_POINTS;
   /* the polygon offset's constant term: emulated in the vertex program */
   bool poly_off = false;
   uint8_t vfmt[16] = {0};
   unsigned raw_bytes[16];
   struct sgx_pipe_shader *cvs = NULL; /* the vertex program's variant */
   /* transform feedback: the bytes of each buffer this call captured */
   uint32_t xfb_from[PIPE_MAX_SO_BUFFERS] = {0}, xfb_to[PIPE_MAX_SO_BUFFERS] = {0};
   bool xfb = false, xfb_captured = false, xfb_idle = false;

   if (indirect || !ctx->vs || !ctx->fs)
      SKIP("indirect, or no vertex or fragment shader");
   if (ctx->gs && !ctx->gs_copy) {
      gs_draw(ctx, info, drawid_offset, draws, num_draws);
      return;
   }
   /* varyings in memory: where the constants put the record block, and the
    * primitive's vertices for the corners (fill_consts) */
   ctx->spill_sa[0] = ctx->spill_sa[1] = -1;
   ctx->spill_mem[0] = ctx->spill_mem[1] = 0;
   ctx->spill_per = u_reduced_prim(info->mode) == MESA_PRIM_POINTS  ? 1
                    : u_reduced_prim(info->mode) == MESA_PRIM_LINES ? 2
                                                                    : 3;
    /* GL_SAMPLE_COVERAGE or GL_SAMPLE_ALPHA_TO_COVERAGE on a 4x target: the
     * fragment program emulates the coverage (lower_coverage) */
    {
       unsigned n = sgx_ss(ctx) > 1 ? 4 : sgx_frame_samples(ctx),
                all = (1u << n) - 1;

       ctx->cov_need = n > 1 &&
                       ((ctx->sample_mask & all) != all ||
                        (ctx->blend && ctx->blend->base.alpha_to_coverage));
    }
    /* The polygon offset of this draw.  Its terms are the ISP's, but the
     * constant one is wrong in a compiled vertex program (the ISP adds
     * units*r to z before its divide by w), so the program adds it
     * (poly_off) */
    bool off = false;
    float off_units = 0.0f, off_factor = 0.0f;
    if (ctx->rasterizer) {
       const struct pipe_rasterizer_state *rs = &ctx->rasterizer->base;
       enum mesa_prim rp = u_reduced_prim(info->mode);

       off = (rp == MESA_PRIM_TRIANGLES ? rs->offset_tri
              : rp == MESA_PRIM_LINES   ? rs->offset_line
                                        : rs->offset_point) &&
             (rs->offset_units != 0.0f || rs->offset_scale != 0.0f);
       off_units = rs->offset_units;
       /* (a supersampled render's depth slope a pixel is half a pixel's) */
       off_factor = rs->offset_scale * sgx_ss(ctx);
    }
    /* Polygon offset is the ISP's job: ISPB b23 plus render details
     * +0x14/+0x18.  The capture in docs/STATE.md:1665 shows no fragment
     * program for it; that keeps early-Z (a fragment program writing the
     * offset depth measured 24.00 vs 1.83 ms/frame for 64 overlapping quads,
     * with the same dEQP results). */
   /* the fragment shader as these textures need it (sRGB decoded) */
   struct sgx_pipe_shader *fs = sgx_fs_for(ctx, ctx->fs, false);
   /* lines can't take a discarding program (drop_discards) */
   if (fs && u_reduced_prim(info->mode) == MESA_PRIM_LINES &&
       fs->discard_pa >= 0)
      fs = sgx_fs_for(ctx, ctx->fs, true);
   if (!fs)
      SKIP("no fragment shader variant");
   /* the fragment units, then the vertex ones (sgx_vtf) */
   for (unsigned stage = 0; stage < 2; stage++) {
      bool vtx = stage == 1;
      const char *why = units_ready(
         ctx, vtx ? ctx->vs : ctx->fs, vtx ? ctx->vs_views : ctx->views,
         vtx ? ctx->vs_samplers : ctx->samplers, vtx, fs);

      if (why)
         SKIP(why);
   }
   build_state(ctx, &st);
   ctx->poly_off = 0.0f;
   if (off) {
      st.depth_bias = true;
      /* The ISP's constant term is units * r added to z before its divide by
       * w, so a pixel gets units * r / w: the vertex program adds it after
       * the divide instead, z += units * r * w (lower_poly_offset, the
       * constant SGX_K_POLYOFF), and the ISP's units go 0.  The fixed
       * programs (a clear, a blit) have no such constant and keep them */
      /* (not in a capture's own pass: a capture stores the program's
       * position, z without the offset, and draws nothing) */
      poly_off = ctx->vs->kind == SGX_SHADER_COMPILED &&
                 lrintf(off_units) != 0 && ctx->xfb_pass != SGX_XFB_CAPTURE;
      st.bias_units = poly_off ? 0 : lrintf(off_units);
      st.bias_factor = off_factor;
      /* The vertex program adds its constant to clip z; after the divide by
       * w and the map to window depth the fragment gets half of it, so the
       * constant put in z is 2*units*r (EQUAL probe: units 8 -> k 32).  The
       * slope term stays the ISP's, as in the DDK. */
      if (off_units != 0.0f)
         ctx->poly_off = 2.0f * lrintf(off_units) * depth_unit(ctx);
   }
   if (!build_clip(ctx, &st.clip))
      SKIP("a zero-area scissor or viewport");
   if (!ctx->band_on) {
      unsigned n = band_count(ctx, fs, &st.clip, draws, num_draws);

      if (n > 1) {
         struct sgxws_rect c = st.clip;
         unsigned w = c.x1 - c.x0, h = c.y1 - c.y0;
         unsigned rows = CLAMP(n, 1, h / 16);
         unsigned cols = CLAMP(DIV_ROUND_UP(n, rows), 1, w / 16);
         /* pieces on 16-pixel boundaries */
         unsigned sy = align(DIV_ROUND_UP(h, rows), 16);
         unsigned sx = align(DIV_ROUND_UP(w, cols), 16);

         SGX_DBG(
            SYNC,
            "huge draw (%u instructions a pixel over %ux%u): %ux%u pieces\n",
            fs->px_cost, w, h, DIV_ROUND_UP(w, sx), DIV_ROUND_UP(h, sy));
         ctx->band_on = true;
         for (unsigned y = c.y0; y < c.y1; y = (y / sy + 1) * sy) {
            for (unsigned x = c.x0; x < c.x1; x = (x / sx + 1) * sx) {
               ctx->band = (struct sgxws_rect){x, y, (x / sx + 1) * sx,
                                               (y / sy + 1) * sy};
               sgx_draw_vbo_impl(pctx, info, drawid_offset, indirect, draws,
                                 num_draws);
               sgx_flush_frame(ctx);
            }
         }
         ctx->band_on = false;
         return;
      }
   }
   /* both faces culled: no triangle survives (lines and points aren't culled) */
   if (ctx->rasterizer &&
       ctx->rasterizer->base.cull_face == PIPE_FACE_FRONT_AND_BACK &&
       u_reduced_prim(info->mode) == MESA_PRIM_TRIANGLES)
      return;
   if (sgx_cbuf(ctx)->texture && sgx_draw_color_epilogue(ctx, &epi))
      blend = &epi;
   /* an occlusion query counting: the program stores to its slot from every
    * pixel it shades (sgx_state.c) */
   query_va = fs->kind == SGX_SHADER_COMPILED ? sgx_query_va(ctx) : 0;
   if (query_va) {
      if (!blend)
         epi.wmask = 0xf;
      epi.visible = 1;
      blend = &epi;
   }
   /* each stage compiled or one of the fixed programs */
   compiled = ctx->vs->kind == SGX_SHADER_COMPILED;
   if (compiled) {
      struct sgx_pipe_shader *vs = ctx->vs;
      const struct sgx_pipe_shader *vfs =
         fs->kind == SGX_SHADER_COMPILED ? fs : NULL;

      /* zero-copy (sgx_screen.zero_copy): inputs the vertex shader unpacks
       * itself, when the compiler knows every format */
      /* (gl_VertexID's input a batched draw's: a dword, from batch_zc's
       * table or gathered) */
      raw = !ctx->gs_copy && sgx_screen(ctx->base.screen)->zero_copy &&
            ctx->velems && (!ctx->vs->vertex_id_slot || ctx->batch_instances) &&
            !ctx->vs->xfb_slot && ctx->vs->n_attribs <= 16;
      for (unsigned e = 0; raw && e < ctx->vs->n_attribs; e++) {
         if (e + 1 == ctx->vs->vertex_id_slot) {
            vfmt[e] = SGX_VF_F32_1;
            raw_bytes[e] = 4;
            continue;
         }
         raw = e < ctx->velems->num_elements &&
               vtx_format(ctx->velems->elements[e].src_format, &vfmt[e],
                          &raw_bytes[e]);
      }
      /* the fragment shader's sets (gl_PointCoord: the vertex shader's
       * varyings move up to leave set 0 free) */
      if (vfs && fs->reads_pointcoord && !ctx->vs->writes_psize)
         SKIP("gl_PointCoord without a point size");
      /* (and one for the views its units are bound to, sgx_vs_for) */
      /* a [0,1] clip depth draws the vertex program that clips z < 0 with a
       * plane of its own (add_halfz_clip_plane) */
      /* (not under a depth clamp, whose z stays inside: lower_dclamp_vs) */
      bool clip_halfz = ctx->rasterizer && ctx->rasterizer->base.clip_halfz &&
                        ctx->rasterizer->base.depth_clip_near;
      /* A line within half a pixel of the target's left or top edge would be
       * dropped whole: a line draw's program moves such a window coordinate
       * out of that strip.  A vertex on its own (SGX_LINE_ALONE, the
       * compiler's lower_line_clamp) at no cost to strips, within GL's
       * allowance for line rules; knowing its line's other end
       * (SGX_LINE_ENDS, sgx_program.c copy_line_inputs), which glcts
       * transform_feedback's 2x2 draw needs, for every line draw of a
       * program with capture outputs: captured or not (begun, paused,
       * ended), its lines draw the same pixels, as dEQP transform_feedback
       * compares.  Not where nothing is drawn, and not in a capture's own
       * pass, which stores the program's position: a capture of lines splits
       * the draw (below).  Not where the CPU bins the frame, not measured */
      bool lines = u_reduced_prim(info->mode) == MESA_PRIM_LINES &&
                   !sgx_screen(ctx->base.screen)->core->host_tiled &&
                   !(sgx_drv_debug & SGX_DEBUG_NO_LINE_CLAMP) &&
                   ctx->xfb_pass != SGX_XFB_CAPTURE &&
                   !(ctx->rasterizer && ctx->rasterizer->base.rasterizer_discard);
      unsigned line_clamp =
         !lines ? 0
         : (sgx_drv_debug & SGX_DEBUG_LINE_ENDS) || ctx->vs->xfb_slot
            ? SGX_LINE_ENDS
            : SGX_LINE_ALONE;

      if (vfs || raw || points || sgx_vtf() || clip_halfz || poly_off ||
          line_clamp) {
         if (raw && !(vs = sgx_vs_for(ctx, ctx->vs, vfs, vfmt, points,
                                      clip_halfz, poly_off, line_clamp)))
            raw = false;
         if (!raw && !(vs = sgx_vs_for(ctx, ctx->vs, vfs, NULL, points,
                                      clip_halfz, poly_off, line_clamp)))
            SKIP("no vertex shader variant");
         /* (varyings in memory: gathered, its spill input past the
          * elements) */
         if (raw && vs->spill_slot) {
            raw = false;
            if (!(vs = sgx_vs_for(ctx, ctx->vs, vfs, NULL, points, clip_halfz,
                                  poly_off, line_clamp)))
               SKIP("no vertex shader variant");
         }
      }
      if (vfs)
         st.sprite = fs->reads_pointcoord && info->mode == MESA_PRIM_POINTS;
      d.vs = &vs->prog;
      ctx->n_draw_ubos = 0;
      d.ubos = ctx->draw_ubos;
      ctx->n_draw_tbos = 0;
      ctx->tbo_failed = false;
      /* a vertex program that captures with no capture on (not begun, or
       * paused): its stores go to the scratch buffer, not to 0 or an old
       * capture's buffer.  Every vertex stores at the same place: the slot
       * input reads 0 outside xfb_draw (fetch_vertex; zero-copy and the
       * vertex cache don't take a slot input) */
      if (ctx->vs->xfb_slot && !ctx->num_so_targets) {
         if (!xfb_scratch(ctx))
            SKIP("no room for a vertex program's stores");
         for (unsigned b = 0; b < PIPE_MAX_SO_BUFFERS; b++)
            ctx->xfb_base[b] = ctx->xfb_scratch.va;
         xfb_idle = true;
      }
      memset(vsc, 0, MIN2(vs->prog.const_dwords, ARRAY_SIZE(vsc)) * 4);
      if (vs->mem_dwords)
         mem_consts(ctx, MESA_SHADER_VERTEX, vs, vsc, 0, &d.vs_mem);
      else
         fill_consts(ctx, MESA_SHADER_VERTEX, vs, vsc, 0, NULL);
      /* vertex texture fetch: the texture states in the vertex program's SA,
       * from sa10 as its constants */
      if (!dep_states(ctx, vs, ctx->vs_views, ctx->vs_samplers, vsc, 10,
                      &sampled, 32))
         return;
      d.n_ubos = ctx->n_draw_ubos;
      if (ctx->tbo_failed)
         SKIP("no device copy of a buffer texture");
      d.vs_consts = vsc;
      /* (the variant's: copy_flat_inputs adds slots) */
      n_fetch = vs->n_attribs;
      cvs = vs;
      xfb = ctx->vs->xfb_slot && ctx->num_so_targets;
   } else if (ctx->vs->kind != SGX_SHADER_VS_POSITION) {
      SKIP("a vertex shader that isn't compiled");
   }
   bool discard = ctx->rasterizer && ctx->rasterizer->base.rasterizer_discard;
   /* A capture with flat outputs from inputs of their own: the capture
    * wants each vertex's own outputs and the raster the provoking vertex's
    * (flat_draw), so the draw goes twice: the capture with nothing drawn,
    * then the flat draw with its stores in the scratch buffer.  A later
    * plane or MRT pass only draws.  A capture of lines, or of a draw whose
    * program adds the polygon offset, too: the capture stores the
    * program's own position, the raster the clamped or offset one
    * (lower_line_clamp, lower_poly_offset). */
   if (xfb && !discard && !ctx->xfb_pass &&
       ((cvs->flat_inputs &&
         u_reduced_prim(info->mode) != MESA_PRIM_POINTS) ||
        cvs->line_clamp || cvs->poly_off)) {
      if (!ctx->rt_later_pass) {
         ctx->xfb_pass = SGX_XFB_CAPTURE;
         sgx_draw_vbo_impl(pctx, info, drawid_offset, indirect, draws,
                           num_draws);
      }
      if (xfb_scratch(ctx)) {
         for (unsigned b = 0; b < PIPE_MAX_SO_BUFFERS; b++)
            ctx->xfb_base[b] = ctx->xfb_scratch.va;
         ctx->xfb_pass = SGX_XFB_DRAW;
         sgx_draw_vbo_impl(pctx, info, drawid_offset, indirect, draws,
                           num_draws);
      }
      ctx->xfb_pass = 0;
      return;
   }
   discard |= ctx->xfb_pass == SGX_XFB_CAPTURE;
   /* GL_RASTERIZER_DISCARD with a capture: the color epilogue writes
    * nothing (the ISPB color mask alone doesn't stop it) and counts no
    * samples for a query */
   if (xfb && discard) {
      epi.wmask = 0;
      epi.visible = 0;
      blend = &epi;
      query_va = 0;
   }
   if (fs->kind == SGX_SHADER_COMPILED) {
      /* a 4x target: a discard's depth plane comes after the sample
       * positions word, one more register (sgxws_fs_feedback) */
      bool ms4 = fs->discard_pa >= 0 && sgx_frame_samples(ctx) > 1;

      const struct sgxws_prog *fsp = &fs->prog;
      struct sgxws_prog *fspc = &ctx->fs_draw;

      /* a query and a blend constant come with a blend */
      if (blend || ms4 || (fs->uses_front_face && fsp->sec_dwords < 9)) {
         /* (copied whole only for another program: the words a draw
          * changes from its own) */
         if (!fs->id || ctx->fs_draw_id != fs->id) {
            *fspc = fs->prog;
            ctx->fs_draw_id = fs->id;
         } else {
            fspc->code = fs->prog.code;
            fspc->pa_dwords = fs->prog.pa_dwords;
            fspc->sec_dwords = fs->prog.sec_dwords;
            fspc->temps = fs->prog.temps;
         }
         fsp = fspc;
      }
      if (blend || ms4) {
         fspc->code = sgx_fs_program(ctx, fs, blend, ms4, NULL);
         if (!fspc->code)
            SKIP("no blend or 4x variant of the fragment program");
      }
      if (ms4)
         fspc->pa_dwords = MAX2(fspc->pa_dwords, (unsigned)fs->discard_pa + 4);
      /* pass type: a blend 1; discard 4, or 2 with a blend; a depthf
       * (gl_FragDepth) 5 (ISA.md, H10).  A program that reads the tile
       * (an sRGB blend) is a blend: o0 holds the tile's color only in a
       * translucent pass */
      bool blends = (blend && blend->blend) || fs->reads_tile;

      st.pass_type = fs->depth_pa >= 0     ? 5
                     : fs->discard_pa >= 0 ? (blends ? 2 : 4)
                     : blends              ? 1
                                           : 0;
      /* counted in submission order, as a translucent object is shaded */
      if (query_va && !st.pass_type)
         st.pass_type = 1;
      d.fs = fsp;
      if (!d.ubos) {
         ctx->n_draw_ubos = 0;
         d.ubos = ctx->draw_ubos;
         ctx->n_draw_tbos = 0;
         ctx->tbo_failed = false;
      }
      /* (the words the winsys reads: sec_dwords, 9 at least below) */
      memset(fsk, 0, MIN2(MAX2(fsp->sec_dwords, 9), ARRAY_SIZE(fsk)) * 4);
      if (fs->mem_dwords)
         mem_consts(ctx, MESA_SHADER_FRAGMENT, fs, fsk, 9, &d.fs_mem);
      else
         fill_consts(ctx, MESA_SHADER_FRAGMENT, fs, fsk, 9, NULL);
      d.n_ubos = ctx->n_draw_ubos;
      if (ctx->tbo_failed)
         SKIP("no device copy of a buffer texture");
      /* a constant-color blend reads the blend color, packed BGRA8, in sa2 */
      if (blend && blend->blend && blend->constant) {
         const float *c = ctx->blend_color.color;

         fsk[SGXWS_BLEND_CONST_SA] =
            float_to_ubyte(c[3]) << 24 | float_to_ubyte(c[0]) << 16 |
            float_to_ubyte(c[1]) << 8 | float_to_ubyte(c[2]);
         fspc->sec_dwords = MAX2(fspc->sec_dwords, 9);
         fspc->temps = MAX2(fspc->temps, 2);
      }
      if (query_va) {
         fsk[SGXWS_VISIBLE_SA] = query_va;
         fspc->sec_dwords = MAX2(fspc->sec_dwords, 9);
      }
      if (fs->uses_front_face) {
         fsk[SGX_SA_FRONT] =
            !(ctx->rasterizer && ctx->rasterizer->base.front_ccw);
         if (fsp->sec_dwords < 9)
            fspc->sec_dwords = 9;
      }
      /* a discard's visibility test (atst8 and pcoeff read sa3, sa4; ISA.md
       * "Phases, visibility feedback and discard"): sa3 = 0xe000 | ISPA's depth
       * compare (7 with the test off) | 8 without depth writes (always 0xe00f,
       * LESS 0xe001, LEQUAL no write 0xe00b); sa4 = 0xee00 [G] */
      if (fs->discard_pa >= 0 || fs->depth_pa >= 0) {
         fsk[3] = 0xe000 | (st.depth_func ? (st.depth_func - 0x200) & 7 : 7) |
                  (st.depth_write ? 0 : 8);
         fsk[4] = 0xee00;
      }
      /* a dependent sample's texture state: the DOUTT words, in SA */
      if (!dep_states(ctx, fs, ctx->views, ctx->samplers, fsk, 0, &sampled, 0))
         return;
      d.fs_consts = fsk;
      if (sgx_drv_debug & SGX_DEBUG_DRAW) {
         fprintf(stderr, "  fs SA block: %u dwords, %u temps:", fsp->sec_dwords,
                 fsp->temps);
         for (unsigned i = 0; i < fsp->sec_dwords; i++)
            fprintf(stderr, " %08x", fsk[i]);
         fprintf(stderr, "\n");
      }
      for (unsigned i = 0; i < d.fs->n_douti; i++) {
         /* slot: the state's; past SGX_N16_PLANE1_UNIT, plane 1 of a
          * tex_n16_pds unit's copy, read with that unit's view */
         unsigned slot = d.fs->douti_tex[i], unit = slot;

         if (unit > SGX_N16_PLANE1_UNIT)
            unit -= SGX_N16_PLANE1_UNIT;
         struct pipe_sampler_view *view = unit ? ctx->views[unit - 1] : NULL;

         if (!unit)
            continue;
         if (!view || !sgx_resource_sampleable(sgx_resource(view->texture))) {
            SGX_DBG(DRAW,
                    "sampler %u: no texture the GPU can sample, draw skipped\n",
                    unit - 1);
            return;
         }
         struct sgx_view *sv = (struct sgx_view *)view;
         struct sgx_resource *tr = sgx_resource(view->texture);
         const struct pipe_sampler_state *smp = ctx->samplers[unit - 1];
         uint32_t sid = smp ? ((const struct sgx_sampler *)smp)->id : 0;

         bool near = fs->srgb_near >> (unit - 1) & 1;

         if (fs->n16_pds >> (unit - 1) & 1) {
            /* the copy's state, as its dependent reads take it */
            sgx_tex_words(view, smp, tex[slot - 1], false, true);
            if (slot != unit)
               tex[slot - 1][2] +=
                  (uint32_t)sgx_tex_srgb16_stride(view->texture);
         } else {
            if (!sv->words_valid || sv->words_sampler != sid ||
                sv->words_va != sgx_resource_tex_va(tr) ||
                sv->words_cube0_va != tr->cube0.va || sv->words_near != near ||
                sv->words_zls != tr->zls_layout) {
               sgx_tex_words(view, smp, sv->words, near, false);
               sv->words_near = near;
               sv->words_zls = tr->zls_layout;
               sv->words_sampler = sid;
               sv->words_va = sgx_resource_tex_va(tr);
               sv->words_cube0_va = tr->cube0.va;
               sv->words_valid = true;
            }
            memcpy(tex[slot - 1], sv->words, sizeof(sv->words));
         }
         tr->use_seq = sgxws_next_seq(ctx->hw);
         sampled |= 1u << (unit - 1);
         SGX_DBG(DRAW,
                 "  sample (PDS) %u: unit %u%s %s %ux%u target %u levels %u-%u, %s, state %08x %08x %08x %08x\n",
                 i, unit - 1, slot != unit ? " plane 1" : "",
                 util_format_short_name(view->format),
                 view->texture->width0, view->texture->height0,
                 view->texture->target, view->u.tex.first_level,
                 view->u.tex.last_level,
                 sgx_resource(view->texture)->texture ? "texture" : "render target",
                 tex[slot - 1][0], tex[slot - 1][1], tex[slot - 1][2],
                 tex[slot - 1][3]);
      }
      d.tex = (const uint32_t (*)[4])tex;
   } else {
      if (blend && !ctx->warned_blend) {
         fprintf(
            stderr,
            "sgx: blending and color masks need a compiled fragment shader\n");
         ctx->warned_blend = true;
      }
      switch (fs->kind) {
      case SGX_SHADER_FS_CONSTANT:
         memcpy(color, fs->color, sizeof(color));
         break;
      case SGX_SHADER_FS_UNIFORM: {
         const uint8_t *cb =
            (const uint8_t *)constant_data(ctx, MESA_SHADER_FRAGMENT);

         if (!cb)
            SKIP("no constant buffer for a uniform color");
         memcpy(color, cb + fs->ubo_offset, sizeof(color));
         break;
      }
      default:
         SKIP("a fragment shader that isn't compiled");
      }
      d.fs = &ctx->fs_uniform;
      fsc[SGXWS_FS_UNIFORM_OFF] = sgxws_f16(color[0]) | sgxws_f16(color[1])
                                                           << 16;
      fsc[SGXWS_FS_UNIFORM_OFF + 1] = sgxws_f16(color[2]) | sgxws_f16(color[3])
                                                               << 16;
      d.fs_consts = fsc;
   }
   switch (info->mode) {
   case MESA_PRIM_TRIANGLES:
      prim = SGXWS_TRIANGLES;
      break;
   case MESA_PRIM_TRIANGLE_STRIP:
      prim = SGXWS_TRIANGLE_STRIP;
      break;
   case MESA_PRIM_TRIANGLE_FAN:
   case MESA_PRIM_QUADS:
   case MESA_PRIM_QUAD_STRIP:
   case MESA_PRIM_POLYGON:
   case MESA_PRIM_TRIANGLES_ADJACENCY:
   case MESA_PRIM_TRIANGLE_STRIP_ADJACENCY:
      prim = SGXWS_TRIANGLES; /* drawn as a list */
      break;
   case MESA_PRIM_LINES:
   case MESA_PRIM_LINE_STRIP: /* drawn as a list: the hardware has no line strip
                               */
   case MESA_PRIM_LINE_LOOP:
   case MESA_PRIM_LINES_ADJACENCY:
   case MESA_PRIM_LINE_STRIP_ADJACENCY:
      prim = SGXWS_LINES;
      break;
   case MESA_PRIM_POINTS:
      /* the size comes from the vertex program; without one the DDK draws
       * nothing too */
      if (!compiled || !ctx->vs->writes_psize)
         return;
      prim = SGXWS_POINTS;
      break;
   default:
      if (!ctx->warned_prim)
         fprintf(stderr, "sgx: %s not drawn yet\n", u_prim_name(info->mode));
      ctx->warned_prim = true;
      return;
   }
   for (unsigned e = 0; e < n_fetch; e++) {
      /* a copy of input src for the flat outputs (copy_flat_inputs): that
       * input again, which flat_draw fetches from the provoking vertex */
      unsigned src = compiled && e < ARRAY_SIZE(cvs->flat_copy) && cvs->flat_copy[e]
                        ? cvs->flat_copy[e] - 1
                        : e;

      if (ctx->gs_copy && compiled && cvs->xfb_slot == e + 1)
         setup_xfb_slot(&f[e]);
      else if (ctx->gs_copy && !ctx->vs->gs_copy_ld)
         f[e] = (struct fetch){
            .base = ctx->gs_capture
                       ? (const uint8_t *)ctx->gs_capture + src * 16
                       : NULL,
            .format = PIPE_FORMAT_R32G32B32A32_UINT,
            .offset = src * 16,
            .stride = ctx->gs_copy->info.n_out * 16};
      else if (compiled && ctx->vs->vertex_id_slot == src + 1)
         setup_vertex_id(&f[e], ctx->vs->vertex_id_int);
      else if (compiled && cvs->xfb_slot == e + 1)
         setup_xfb_slot(&f[e]);
      else if (compiled && cvs->spill_slot == e + 1)
         setup_spill_slot(&f[e]);
      else if (compiled && cvs->prim_id_slot == src + 1)
         setup_prim_id(&f[e], cvs->prim_id_int);
      else if (!setup_fetch(ctx, src, &f[e]))
         SKIP("a vertex input it can't fetch");
      if (compiled) {
         /* (a capture's slots: copied as they are; the primitive's number: no
          * buffer, never zero-copy) */
         bool slot = ctx->gs_capture && !f[e].xfb_slot;
         bool zc = raw && !f[e].prim_id;

         f[e].dwords = 4;
         f[e].defaults = true;
         f[e].raw = zc || slot;
         f[e].raw_bytes = zc ? raw_bytes[src] : slot ? 16 : 0;
      } else {
         /* gl_Position = attribute 0: two components fetched -> (x, y, 0, 1);
          * more -> (x, y, z, 1) */
         f[e].dwords = util_format_get_nr_components(f[e].format) == 2 ? 2 : 3;
         f[e].defaults = false;
         d.vs = f[e].dwords == 2 ? &ctx->vs_xy : &ctx->vs_xyz;
      }
      vertex_dwords += f[e].dwords;
   }
   if (compiled && fs->kind == SGX_SHADER_COMPILED &&
       !varyings_match(d.vs, d.fs)) {
      if (!ctx->warned_varyings)
         fprintf(
            stderr,
            "sgx: the fragment shader iterates a varying the vertex shader doesn't "
            "write (VS sets %#x, FS DOUTI %#x...): draw skipped\n",
            d.vs->tsp_sizes, sgx_pds_douti_w0(&d.fs->douti[0]));
      ctx->warned_varyings = true;
      return;
   }
   /* GL_RASTERIZER_DISCARD: no draw, or only the vertex program's capture
    * (nothing written: no color, depth or stencil) */
   if (discard) {
      if (!xfb)
         return;
      st.color_mask = 0;
      st.depth_write = false;
      st.depth_func = 0;
      st.stencil = false;
   }
   /* an occlusion query's draw (sgx_state.c); the ISP doesn't count the
    * punch-through objects of a program that discards */
   st.vis = ctx->xfb_pass == SGX_XFB_CAPTURE
               ? 0
               : sgx_vis_draw(ctx, st.pass_type == 2 || st.pass_type == 4 ||
                                      st.pass_type == 5);
   d.state = &st;
   d.prim = prim;

   if (info->index_size) {
      if (info->has_user_indices)
         indices = info->index.user;
      else
         indices = sgx_resource(info->index.resource)->data;
   }

   simple_mtx_lock(&screen->lock);
   if (!begin_frame(ctx, false))
      goto out;
   /* every shared texture it samples goes in the render's buffer list: a
    * frame whose list is full is submitted first */
   {
      const struct sgxws_bo *shared[64 + 1]; /* (and the query slots) */
      unsigned n_shared = 0;

      u_foreach_bit64 (unit, sampled) {
         struct sgx_resource *tex =
            sgx_resource(sampled_view(ctx, unit)->texture);

         if (tex->shared)
            shared[n_shared++] = &tex->bo;
      }
      if (query_va)
         shared[n_shared++] = &ctx->query_bo;
      if (!sgxws_use_bo_room(ctx->hw, shared, n_shared)) {
         sgxws_flush(ctx->hw, 0);
         ctx->recording = NULL;
         ctx->stats.fl_other++;
         if (!begin_frame(ctx, false))
            goto out;
      }
   }
   /* The textures it samples were marked used by the next kick before
    * begin_frame, which flushes the previous target's frame when this draw
    * switches targets: mark them again with the frame they're now in (a
    * resource freed after this draw flushes that frame first: glCopyPixels'
    * temporary, sampled into the window and freed at once).  Only those: a
    * texture merely bound would look in flight, and a later upload into it
    * would go to its second copy (dEQP fbo.render.stencil*) */
   u_foreach_bit64 (unit, sampled) {
      struct sgx_resource *tex = sgx_resource(sampled_view(ctx, unit)->texture);

      tex->use_seq = sgxws_next_seq(ctx->hw);
      if (tex->shared)
         sgxws_use_bo(ctx->hw, &tex->bo, false);
   }
   if (ctx->occlusion && !ctx->queries_off)
      sgx_query_drawn(ctx, query_va != 0);
   /* flat outputs from inputs of their own (flat_draw); a capture's draw
    * pass only (its stores in the scratch buffer) */
   /* (a geometry shader's copy: the pass stored the provoking vertex's
    * flat outputs in every corner) */
   uint32_t flat_inputs = compiled && !ctx->gs_copy &&
                                (!xfb || ctx->xfb_pass == SGX_XFB_DRAW) &&
                                prim != SGXWS_POINTS
                             ? cvs->flat_inputs
                             : 0;
   ctx->flat_ends = flat_inputs && cvs->line_ends;
   if (ctx->xfb_pass == SGX_XFB_DRAW || xfb_idle)
      sgxws_use_bo(ctx->hw, &ctx->xfb_scratch, true);
   /* (not a capture: xfb_draw sets the buffers' addresses a draw at a time,
    * and the vertex program's stores went to 0 without them) */
   bool spill = compiled && cvs->spill_slot;
   if (num_draws > 1 && prim != SGXWS_POINTS && !flat_inputs && !spill &&
       !(xfb && ctx->xfb_pass != SGX_XFB_DRAW) &&
       !(sgx_drv_debug & SGX_DEBUG_NO_MERGE) &&
       merged_draw(ctx, info, draws, num_draws, indices, f, n_fetch,
                   vertex_dwords, &d))
      num_draws = 0;
   for (unsigned n = 0; n < num_draws; n++) {
      unsigned count = draws[n].count, start = draws[n].start, out_count;
      bool list = expanded_prim(info->mode);
      uint32_t *v;

      /* only whole primitives: the VDM takes the count as it is */
      if (!u_trim_pipe_prim(info->mode, &count))
         continue;
      if (ctx->gs_copy && !ctx->gs_capture && !ctx->vs->gs_copy_ld) {
         gs_copy_draw(ctx, &d, f, n_fetch, start, count);
         continue;
      }
      if (spill && !(xfb && ctx->xfb_pass != SGX_XFB_DRAW)) {
         /* (batched instances: one at a time, batch_draw's flat way) */
         for (unsigned k = 0; k < MAX2(ctx->batch_instances, 1u); k++) {
            struct fetch fk[PIPE_MAX_ATTRIBS];

            if (ctx->batch_instances)
               instance_fetch(fk, f, n_fetch, k);
            spill_draw(ctx, info, &draws[n], indices,
                       ctx->batch_instances ? fk : f, n_fetch, vertex_dwords,
                       &d, cvs, flat_inputs);
         }
         continue;
      }
      if (ctx->batch_instances) {
         struct pipe_draw_start_count_bias whole = draws[n];

         whole.count = count;
         batch_draw(ctx, info, &whole, indices, f, n_fetch, vertex_dwords, &d,
                    flat_inputs, prim);
         continue;
      }
      /* a strip longer than the index limit is drawn as a list of its
       * triangles, which goes in pieces like any list */
      d.prim = prim;
      if (info->mode == MESA_PRIM_TRIANGLE_STRIP && count > SGXWS_MAX_INDICES) {
         list = true;
         d.prim = SGXWS_TRIANGLES;
      }
      out_count = list ? expanded_count(info->mode, count) : count;
      if (!out_count)
         continue;
      if (xfb && ctx->xfb_pass != SGX_XFB_DRAW) {
         bool repeat = ctx->rt_later_pass;
         unsigned got = xfb_draw(ctx, info, &draws[n], indices, f, n_fetch,
                                 vertex_dwords, &d, cvs, vsc, repeat);

         for (unsigned b = 0; !repeat && b < ctx->num_so_targets; b++) {
            struct sgx_so_target *so =
               ctx->so_targets[b] ? sgx_so_target(ctx->so_targets[b]) : NULL;

            if (!so || !cvs->xfb_stride[b])
               continue;
            if (!xfb_captured || xfb_to[b] == xfb_from[b])
               xfb_from[b] = so->written;
            so->written += got * cvs->xfb_stride[b] * 4;
            so->stride = cvs->xfb_stride[b] * 4;
            xfb_to[b] = so->written;
         }
         if (!repeat) {
            ctx->xfb_prims_written +=
               got / (u_reduced_prim(info->mode) == MESA_PRIM_POINTS  ? 1
                      : u_reduced_prim(info->mode) == MESA_PRIM_LINES ? 2
                                                                      : 3);
            xfb_captured = true;
         }
         continue;
      }
      if (flat_inputs) {
         flat_draw(ctx, info, &draws[n], indices, f, n_fetch, vertex_dwords,
                   &d, flat_inputs);
         continue;
      }
      /* A points draw through a 16-bit index list: the VDM's index list
       * loses the vertex of some of its entries (dEQP's
       * draw_elements.points.*: 5 of 25 points never rasterized, and which
       * ones depends on the index sequence, not on the vertices: the same
       * indices put in ascending order lose none, and the identity list
       * glDrawArrays draws with never loses one).  The vertices are gathered
       * in list order instead, the draw the identity list makes. */
      if (points && info->index_size && !list &&
          out_count <= SGXWS_MAX_INDICES) {
         if (!(v = staging(ctx, (size_t)out_count * vertex_dwords)))
            continue;
         for (unsigned i = 0; i < out_count; i++) {
            unsigned index =
               get_index(info, indices, start + i) + draws[n].index_bias;
            uint32_t *dst = v + (size_t)i * vertex_dwords;

            for (unsigned e = 0; e < n_fetch; e++) {
               fetch_vertex(&f[e], index, dst);
               dst += f[e].dwords;
            }
         }
         d.verts = v;
         d.count = out_count;
         d.indices = NULL;
         d.n_indices = 0;
         SGX_DBG(DRAW, "draw %s x%u gathered in list order\n",
                 u_prim_name(info->mode), out_count);
         if (sgxws_draw(ctx->hw, &d))
            fprintf(stderr, "sgx: draw of %u vertices dropped\n", out_count);
         continue;
      }
      /* the vertex cache first: a display list drawn every frame is one DMA
       * a vertex from its cached gather and its quads' indices expanded
       * once, where zero-copy DMAs each input and expands them every draw
       * (docs/PERF.md) */
      bool zc = compiled && sgx_screen(ctx->base.screen)->zero_copy &&
                !ctx->vs->vertex_id_slot;

      /* (zero-copy's draw from an index buffer as it is goes first: nothing
       * of it is read on the CPU) */
      if (zc && resident_indexed(info, &draws[n], f, n_fetch) &&
          zc_draw(ctx, info, &draws[n], indices, f, n_fetch, &d))
         continue;
      if (compiled && (prim == SGXWS_TRIANGLES) &&
          vcache_draw(ctx, info, &draws[n], f, n_fetch, vertex_dwords, &d))
         continue;
      if (zc && zc_draw(ctx, info, &draws[n], indices, f, n_fetch, &d))
         continue;
      /* glDrawArrays of a list or strip: the vertices in order */
      if (!info->index_size && !list && count <= SGXWS_MAX_INDICES) {
         if (!(v = staging(ctx, (size_t)count * vertex_dwords)))
            continue;
         fetch_vertices(f, n_fetch, start, count, v, vertex_dwords);
         d.verts = v;
         d.count = count;
         d.indices = NULL;
         if (sgxws_draw(ctx->hw, &d))
            fprintf(stderr, "sgx: draw of %u vertices dropped\n", count);
         continue;
      }
      /* indices (and what is drawn as a list): each vertex the draw uses
       * fetched once, the GPU given 16-bit indices into them, as the DDK does.
       * A list longer than the index limit goes in pieces of whole primitives. */
      if (list || prim != SGXWS_TRIANGLE_STRIP ||
          out_count <= SGXWS_MAX_INDICES) {
         unsigned piece = d.prim == SGXWS_TRIANGLES ? SGXWS_MAX_INDICES / 3 * 3
                          : d.prim == SGXWS_LINES   ? SGXWS_MAX_INDICES / 2 * 2
                                                    : SGXWS_MAX_INDICES;

         for (unsigned p0 = 0; p0 < out_count; p0 += piece) {
            unsigned np = MIN2(piece, out_count - p0), lo = ~0u, hi = 0;
            uint32_t *sparse = NULL;
            uint32_t *ix32 =
               staging(ctx, np); /* the piece's indices, before rebasing */
            uint16_t *ix = index_staging(ctx, np);

            if (!ix || !ix32)
               break;
            for (unsigned i = 0; i < np; i++) {
               unsigned k = list
                               ? expanded_vertex(info->mode, p0 + i, out_count)
                               : p0 + i;

               ix32[i] =
                  info->index_size
                     ? get_index(info, indices, start + k) + draws[n].index_bias
                     : start + k;
               lo = MIN2(lo, ix32[i]);
               hi = MAX2(hi, ix32[i]);
            }
            if (hi - lo < 65536 && hi - lo + 1 <= 4 * np + 64) {
               for (unsigned i = 0; i < np; i++)
                  ix[i] = (uint16_t)(ix32[i] - lo);
               /* (the indices are copied out of the staging buffer first) */
               if (!(v = staging(ctx, (size_t)(hi - lo + 1) * vertex_dwords)))
                  break;
               fetch_vertices(f, n_fetch, lo, hi - lo + 1, v, vertex_dwords);
               d.count = hi - lo + 1;
               d.indices = ix;
               d.n_indices = np;
            } else {
               /* a sparse range would fetch vertices nobody draws: this piece
                * expanded, a vertex per index (ix32 is in the staging buffer) */
               if (!(sparse = malloc((size_t)np * vertex_dwords * 4)))
                  break;
               for (unsigned i = 0; i < np; i++) {
                  uint32_t *dst = sparse + i * vertex_dwords;

                  for (unsigned e = 0; e < n_fetch; e++) {
                     fetch_vertex(&f[e], ix32[i], dst);
                     dst += f[e].dwords;
                  }
               }
               v = sparse;
               d.count = np;
               d.indices = NULL;
            }
            d.verts = v;
            SGX_DBG(DRAW, "draw %s x%u (%u vertices)%s\n",
                    u_prim_name(info->mode), np, d.count,
                    compiled ? " (compiled)" : "");
            if (sgxws_draw(ctx->hw, &d))
               fprintf(stderr, "sgx: draw of %u indices dropped\n", np);
            free(sparse);
            sparse = NULL;
         }
         d.indices = NULL;
         continue;
      }
      /* the rest: every index expanded to its own vertex */
      if (!(v = staging(ctx, (size_t)out_count * vertex_dwords)))
         continue;
      for (unsigned i = 0; i < out_count; i++) {
         unsigned k = list ? expanded_vertex(info->mode, i, out_count) : i;
         uint32_t index, *dst = v + i * vertex_dwords;

         index = info->index_size
                    ? get_index(info, indices, start + k) + draws[n].index_bias
                    : start + k;
         for (unsigned e = 0; e < n_fetch; e++) {
            fetch_vertex(&f[e], index, dst);
            dst += f[e].dwords;
         }
      }
      d.verts = v;
      d.count = out_count;
      SGX_DBG(DRAW, "draw %s x%u%s\n", u_prim_name(info->mode), out_count,
              compiled ? " (compiled)" : "");
      if (sgxws_draw(ctx->hw, &d))
         fprintf(stderr, "sgx: draw of %u vertices dropped\n", out_count);
   }
   /* The draws may have gone into a later kick than the one the textures
    * and targets were marked with: sgxws_draw submits the frame and starts
    * the next when its rings are full or the depth bias changes.  Marked
    * again with the kick the last draw is in, so a write to one waits for
    * (or goes around) the kick that really reads it. */
   /* (and the buffers it reads as buffer textures, as zc_draw_resident's) */
   for (unsigned i = 0; i < ctx->n_draw_tbos; i++)
      ctx->draw_tbos[i]->vbo_seq = sgxws_next_seq(ctx->hw);
   if (ctx->recording) {
      uint32_t seq = sgxws_next_seq(ctx->hw);

      u_foreach_bit64 (unit, sampled)
         sgx_resource(sampled_view(ctx, unit)->texture)->use_seq = seq;
      if (ctx->recording->texture)
         ctx->recording->use_seq = seq;
      if (ctx->recording_zs && ctx->recording_zs->zls_stored &&
          sgxws_bo_valid(&ctx->recording_zs->zls))
         ctx->recording_zs->use_seq = ctx->recording_zs->zls_seq = seq;
   }
out:
   simple_mtx_unlock(&screen->lock);
   /* the capture into the buffers' CPU copies, where everything that reads
    * a buffer looks (a draw's gather, a map, a copy): synchronous, the GPU
    * idle first */
   if (xfb_captured) {
      sgx_finish(ctx);
      for (unsigned b = 0; b < ctx->num_so_targets; b++) {
         struct pipe_stream_output_target *t = ctx->so_targets[b];

         if (!t || xfb_to[b] <= xfb_from[b])
            continue;
         struct sgx_so_target *so = sgx_so_target(t);
         struct sgx_resource *res = sgx_resource(t->buffer);

         memcpy((uint8_t *)res->data + t->buffer_offset + xfb_from[b],
                (const uint8_t *)so->bo.map + xfb_from[b],
                xfb_to[b] - xfb_from[b]);
         sgx_buffer_written(ctx, res);
      }
   }
}

/* the depth textures the program reads, of those bound to its stage, ready to be sampled
 * (sgx_resource_zls_for_sampling). Only those: st/mesa leaves the views of the program before bound
 * under one that samples nothing, so a shadow map is still bound while the next one is drawn into it.
 * Taking it for a texture the draw reads ended the render its clear had begun, copied the clear and
 * loaded it back. The pixel program's are read where they were rendered if they can be
 * (ctx->inplace_units, which the draw's program and texture words follow). */
static void
zls_for_used_views(struct sgx_context *ctx, struct sgx_pipe_shader *so,
                   struct pipe_sampler_view *const *views, unsigned n_views)
{
   const uint32_t used = so ? sgx_fs_textures_used(so) : 0;
   const bool fragment = views == ctx->views;

   if (fragment)
      ctx->inplace_units = ctx->inplace_flat = 0;
   for (unsigned i = 0; i < n_views; i++) {
      if ((i < PIPE_MAX_SAMPLERS && !(used >> i & 1)) || !views[i] || !views[i]->texture ||
          views[i]->target == PIPE_BUFFER)
         continue;
      if (fragment && i < SGX_SPEC_TEX_UNITS && sgx_depth_unit_inplace(ctx, so, i)) {
         ctx->inplace_units |= BITFIELD_BIT(i);
         ctx->stats.zinplace++;
         ctx->stats.zinplace_flat += ctx->inplace_flat >> i & 1;
      } else {
         sgx_resource_zls_for_sampling(ctx, sgx_resource(views[i]->texture));
      }
   }
}

/* An instanced draw's instances as one draw (batch_draw): a vertex shader
 * that doesn't read gl_InstanceID, so nothing but the instanced elements
 * differs from one instance to the next; no capture or indirect count, and
 * one draw of a few vertices an instance (glamor's), whose instances' list
 * fits a draw */
static bool
batches_instances(const struct sgx_context *ctx,
                  const struct pipe_draw_info *info,
                  const struct pipe_draw_indirect_info *indirect,
                  const struct pipe_draw_start_count_bias *draws,
                  unsigned num_draws)
{
   return info->instance_count > 1 && !indirect && num_draws == 1 &&
          draws[0].count <= 4096 &&
          !(sgx_drv_debug & SGX_DEBUG_NO_INST_BATCH) && ctx->vs &&
          ctx->vs->kind == SGX_SHADER_COMPILED &&
          !ctx->vs->reads_instance_id && !ctx->vs->xfb_slot &&
          !ctx->num_so_targets;
}

/* the units a shader samples (one that didn't compile draws nothing) */
static uint32_t
sampled_units(const struct sgx_pipe_shader *so)
{
   return so && so->kind != SGX_SHADER_UNSUPPORTED ? sgx_fs_textures_used(so)
                                                   : 0;
}

static void
sgx_draw_vbo(struct pipe_context *pctx, const struct pipe_draw_info *info,
             unsigned drawid_offset,
             const struct pipe_draw_indirect_info *indirect,
             const struct pipe_draw_start_count_bias *draws, unsigned num_draws)
{
   struct sgx_context *ctx = sgx_context(pctx);
   uint64_t t = 0;

   SGX_DBG(DRAW, "draw_vbo %s x%u, %u instances, into %s %ux%u\n",
           u_prim_name(info->mode), num_draws ? draws[0].count : 0,
           info->instance_count,
           ctx->framebuffer.nr_cbufs && ctx->framebuffer.cbufs[0].texture
              ? util_format_short_name(ctx->framebuffer.cbufs[0].format)
              : "-",
           ctx->framebuffer.width, ctx->framebuffer.height);
   if (!info->instance_count || !sgx_render_condition_passes(ctx))
      return;
   /* glDrawTransformFeedback: the vertices the target's last capture
    * stored, known on the CPU (sgx_so_target.written) */
   if (indirect && indirect->count_from_stream_output) {
      struct sgx_so_target *so =
         sgx_so_target(indirect->count_from_stream_output);
      struct pipe_draw_start_count_bias d = {
         .count = so->stride ? so->written / so->stride : 0,
      };

      if (d.count)
         sgx_draw_vbo(pctx, info, drawid_offset, NULL, &d, 1);
      return;
   }
   if (sgx_screen(pctx->screen)->core->host_tiled) {
      sgx_draw530_vbo(ctx, info, drawid_offset, indirect, draws, num_draws);
      return;
   }
   /* Primitive restart, split on the CPU: no restart index is known in the
    * VDM draw words (docs/GL3.md), and the indices are read here anyway.
    * The split comes back here as several draws without restart; the
    * SGX544's draw too, which reads every index as a vertex's */
   if (info->primitive_restart && info->index_size && !indirect) {
      for (unsigned n = 0; n < num_draws; n++) {
         ctx->gs_restart = ctx->gs != NULL;
         ctx->gs_prim_base = 0;
         util_draw_vbo_without_prim_restart(pctx, info, drawid_offset + n,
                                            NULL, &draws[n]);
         ctx->gs_restart = false;
      }
      return;
   }
   if (sgx_screen(pctx->screen)->core->usse == SGX_USSE2) {
      zls_for_used_views(ctx, ctx->fs, ctx->views, ctx->n_views);
      zls_for_used_views(ctx, ctx->vs, ctx->vs_views, ctx->n_vs_views);
      sgx_draw544_vbo(ctx, info, drawid_offset, indirect, draws, num_draws);
      return;
   }
   /* Instancing: one draw per instance.  No instance count is known in the
    * VDM draw words (docs/GL3.md), so each instance gets its own draw, with
    * gl_InstanceID in a vertex constant and its instanced elements' values
    * fetched for it (setup_fetch); without gl_InstanceID, the instances
    * gathered into one draw (batch_draw) */
   /* depth textures renders stored into, before the frame records a draw
    * that samples them (sgx_resource_zls_for_sampling) */
   /* (up to the highest unit bound, not every slot: a draw looked at all
    * 128 of each, 15% of this function's own time in Quake 3) */
   /* and held clears of textures it samples (lazy_hold), first */
   /* Only the units the shaders sample.  u_blitter binds unit 0 alone, so
    * the ZLS copy's own draw found the texture it copies still bound at
    * another unit and copied it again, without end (#646) */
   bool lazy = sgx_screen(pctx->screen)->n_lazy;

   /* the fragment, vertex and geometry stages */
   for (unsigned stage = 0; stage < (ctx->gs ? 3 : 2); stage++) {
      struct pipe_sampler_view **views = stage == 2   ? ctx->gs_views
                                         : stage == 1 ? ctx->vs_views
                                                      : ctx->views;
      const struct sgx_pipe_shader *so = stage == 2   ? ctx->gs
                                         : stage == 1 ? ctx->vs
                                                      : ctx->fs;
      unsigned n = stage == 2   ? ctx->n_gs_views
                   : stage == 1 ? ctx->n_vs_views
                                : ctx->n_views;
      uint32_t used = sampled_units(so) & BITFIELD_MASK(MIN2(n, 32));

      u_foreach_bit (i, used) {
         if (views[i] && views[i]->texture &&
             views[i]->target != PIPE_BUFFER) {
            if (lazy)
               sgx_lazy_apply(ctx, sgx_resource(views[i]->texture));
            sgx_resource_zls_for_sampling(ctx,
                                          sgx_resource(views[i]->texture));
         }
      }
   }
   if (ctx->stats.on)
      t = os_time_get_nano();
   ctx->base_instance = info->start_instance;
   ctx->one_draw = num_draws == 1;
   /* PRIMITIVES_GENERATED counts the draws without a capture too
    * (sgx_xfb; xfb_draw counts its own) */
   if (sgx_xfb() && !ctx->gs &&
       !(ctx->num_so_targets && ctx->vs && ctx->vs->xfb_slot)) {
      for (unsigned n = 0; n < num_draws; n++)
         ctx->xfb_prims_generated +=
            (uint64_t)u_decomposed_prims_for_vertices(info->mode,
                                                      draws[n].count) *
            info->instance_count;
   }
   /* a planar color buffer (RG32, RGBA32): the draw once a channel, into
    * its plane; the first pass the color mask lets through tests and writes
    * depth and stencil, the later ones only test depth (build_state) */
   /* MRT: a pass a color buffer the shader writes (H1: a
    * second PBE emit hangs the GPU), the first pass of all testing and
    * writing depth and stencil */
   unsigned targets = MAX2(ctx->framebuffer.nr_cbufs, 1);
   bool drawn = false;
   bool batch = batches_instances(ctx, info, indirect, draws, num_draws);
   /* a geometry shader's gl_Layer into a layered framebuffer: the draw a
    * layer at a time, each layer's primitives (the layered copy draw) */
   unsigned layers =
      ctx->gs && ctx->gs->nir &&
            (ctx->gs->nir->info.outputs_written & VARYING_BIT_LAYER)
         ? fb_layers(ctx, true)
         : 1;

   ctx->rt_layered = layers > 1;
   for (unsigned l = 0; l < layers; l++) {
      if (ctx->rt_layered) {
         layer_attach(ctx, l);
         drawn = false;
      }
      for (unsigned t = 0; t < targets; t++) {
         ctx->rt_index = t;
         if (targets > 1 &&
             (!sgx_cbuf(ctx)->texture || !fs_writes_target(ctx, t)) &&
             (drawn || t + 1 < targets))
            continue;
         unsigned planes = planar_planes(ctx),
                  cm = planes ? color_mask(ctx) : 1;
         /* (in lanes, a pass a plane keeps each lane's depth and stencil) */
         bool zs_all = planes > 1 && lanes_for(ctx) && zs_writes(ctx);

         for (unsigned c = 0; c < MAX2(planes, 1); c++) {
            if (planes && !(cm & plane_channels(ctx, c)) &&
                (drawn || c + 1 < planes) && !zs_all)
               continue;
            ctx->rt_plane = c;
            ctx->rt_later_pass = drawn;
            if (batch) {
               ctx->instance = 0;
               ctx->batch_instances = info->instance_count;
               sgx_draw_vbo_impl(pctx, info, drawid_offset, indirect, draws,
                                 num_draws);
               ctx->batch_instances = 0;
            } else {
               for (unsigned i = 0; i < info->instance_count; i++) {
                  ctx->instance = i;
                  sgx_draw_vbo_impl(pctx, info, drawid_offset, indirect, draws,
                                    num_draws);
               }
            }
            lane_leave(ctx);
            drawn = true;
         }
      }
   }
   if (ctx->rt_layered)
      layer_attach(ctx, 0);
   ctx->rt_layered = false;
   ctx->rt_index = 0;
   ctx->rt_plane = 0;
   ctx->rt_later_pass = false;
   ctx->instance = ctx->base_instance = 0;
   if (!ctx->stats.on)
      return;
   ctx->stats.draw_ns += os_time_get_nano() - t;
   ctx->stats.draws += num_draws;
   for (unsigned n = 0; n < num_draws; n++)
      ctx->stats.verts += draws[n].count;
}

/* SGX_DEBUG=hosttime: the draw's and the clear's time, into the winsys's host phases */
static void
sgx_draw_vbo_host_timed(struct pipe_context *pctx, const struct pipe_draw_info *info,
                        unsigned drawid_offset, const struct pipe_draw_indirect_info *indirect,
                        const struct pipe_draw_start_count_bias *draws, unsigned num_draws)
{
   struct sgx_context *ctx = sgx_context(pctx);
   uint64_t t = os_time_get_nano();

   sgx_draw_vbo(pctx, info, drawid_offset, indirect, draws, num_draws);
   if (ctx->hw)
      sgxws_host_time_add(ctx->hw, SGXWS_HOST_PHASE_DRAW, os_time_get_nano() - t);
}

static void
sgx_clear_host_timed(struct pipe_context *pctx, unsigned buffers, uint32_t color_clear_mask,
                     uint8_t stencil_clear_mask, const struct pipe_scissor_state *scissor_state,
                     const union pipe_color_union *color, double depth, unsigned stencil)
{
   struct sgx_context *ctx = sgx_context(pctx);
   uint64_t t = os_time_get_nano();

   sgx_clear(pctx, buffers, color_clear_mask, stencil_clear_mask, scissor_state, color, depth,
             stencil);
   if (ctx->hw)
      sgxws_host_time_add(ctx->hw, SGXWS_HOST_PHASE_CLEAR, os_time_get_nano() - t);
}

void
sgx_draw_init(struct sgx_context *ctx)
{
   /* SGX_DEBUG=novcache: no vertex cache */
   if (!(sgx_drv_debug & SGX_DEBUG_NO_VCACHE)) {
      ctx->vcache = _mesa_hash_table_create(NULL, vcache_hash, vcache_equal);
      list_inithead(&ctx->vcache_lru);
      list_inithead(&ctx->vcache_chunks);
   }
   ctx->base.draw_vbo = sgx_draw_vbo;
   ctx->base.clear = sgx_clear;
   if (sgx_drv_debug2 & SGX_DEBUG2_HOST_TIME) {
      ctx->base.draw_vbo = sgx_draw_vbo_host_timed;
      ctx->base.clear = sgx_clear_host_timed;
   }
}
