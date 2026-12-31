/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "util/os_misc.h"
#include "util/os_time.h"
#include "util/u_debug.h"
#include "util/u_debug_cb.h"
#include "util/format/u_format.h"
#include "util/u_framebuffer.h"
#include "util/u_inlines.h"
#include "util/u_memory.h"
#include "util/u_upload_mgr.h"

#include "util/u_atomic.h"
#include "sgx_context.h"
#include "sgx_program.h"
#include "sgx_core.h"
#include "sgx_disk_cache.h"
#include "sgx_resource.h"
#include "sgx_screen.h"
#include "sgx_texture.h"

/* A fence: the renders submitted before it, up to its kick number (renders
 * finish in order).  Waiting for idle here made the swap's throttle (DRI
 * waits on the previous frame's fence) wait for the frame just submitted, so
 * CPU and GPU took turns every frame. */
struct sgx_fence {
   struct pipe_reference reference;
   uint32_t seq;
};

static void
sgx_fence_reference(struct pipe_screen *pscreen, struct pipe_fence_handle **ptr,
                    struct pipe_fence_handle *fence)
{
   if (pipe_reference((struct pipe_reference *)*ptr,
                      (struct pipe_reference *)fence))
      FREE(*ptr);
   *ptr = fence;
}

static bool
sgx_fence_finish(struct pipe_screen *pscreen, struct pipe_context *pctx,
                 struct pipe_fence_handle *fence, uint64_t timeout)
{
   struct sgx_screen *screen = sgx_screen(pscreen);
   bool done;
   uint64_t t = (sgx_drv_debug2 & SGX_DEBUG2_HOST_TIME) ? os_time_get_nano() : 0;

   simple_mtx_lock(&screen->lock);
   done = !screen->hw ||
          !sgxws_wait_seq(screen->hw, ((struct sgx_fence *)fence)->seq,
                          timeout ? 2000 : 0);
   if (t && screen->hw)
      sgxws_host_time_add(screen->hw, SGXWS_HOST_PHASE_FINISH_WAIT, os_time_get_nano() - t);
   simple_mtx_unlock(&screen->lock);
   return done;
}

struct sgx_resource *
sgx_recording(struct sgx_context *ctx)
{
   if (ctx->recording &&
       (!ctx->hw || sgxws_target_bo(ctx->hw) != &ctx->recording->bo))
      ctx->recording = NULL;
   return ctx->recording;
}

/* SGX_DEBUG=zlsdump: the ZLS buffer the render just flushed stored into,
 * once it is done, as it lies in memory (5 bytes per padded pixel and
 * sample: the depths, then the stencils).  Called with the lock held. */
static void
dump_zls(struct sgx_context *ctx)
{
   static unsigned n;
   struct sgx_resource *zs = ctx->recording_zs;
   char name[128];
   FILE *f;

   if (!zs || !sgxws_bo_valid(&zs->zls) || !zs->zls.map)
      return;
   sgxws_wait_idle(ctx->hw, 2000);
   sgx_resource_zls_unflatten(zs);
   snprintf(name, sizeof(name), "/tmp/sgx-zls-%03u-%ux%u-%s-s%u.bin", n++,
            zs->zls_w, zs->zls_h, util_format_short_name(zs->base.format),
            zs->zls_samples ? zs->zls_samples
                            : MAX2(zs->base.nr_samples, 1));
   f = fopen(name, "wb");
   if (!f)
      return;
   fwrite(zs->zls.map, 1, zs->zls_bytes, f);
   fclose(f);
   fprintf(stderr, "sgx: ZLS buffer (%u bytes) written to %s\n", zs->zls_bytes,
           name);
}

void
sgx_flush_frame(struct sgx_context *ctx)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   int e;

   uint64_t t;

   sgx_disk_cache_frame(screen);
   if (!sgx_recording(ctx))
      return;
   t = ctx->stats.on || (sgx_drv_debug2 & SGX_DEBUG2_HOST_TIME) ? os_time_get_nano() : 0;
   simple_mtx_lock(&screen->lock);
   /* SGX_DEBUG=serial: wait for every frame's render (as before frames
    * overlapped) */
   e = sgxws_flush(ctx->hw, (sgx_drv_debug & SGX_DEBUG_SERIAL) ? 2000 : 0);
   sgx_tex544_retired_reap(screen, false);
   sgx_check_reset(ctx, false);
   if (sgx_drv_debug & SGX_DEBUG_ZLS_DUMP)
      dump_zls(ctx);
   if (sgx_drv_debug2 & SGX_DEBUG2_HOST_TIME)
      sgxws_host_time_add(ctx->hw, SGXWS_HOST_PHASE_FLUSH, os_time_get_nano() - t);
   simple_mtx_unlock(&screen->lock);
   if (ctx->stats.on) {
      ctx->stats.flush_ns += os_time_get_nano() - t;
      ctx->stats.flushes++;
      sgx_stats_report(ctx);
   }
   if (e) {
      fprintf(stderr, "sgx: frame did not finish: %d\n", e);
      /* SGX_DEBUG=hangabort: stop the client at the first hang, before
       * the recovery loop wedges the GPU (debugging on a shared box) */
      if (sgx_drv_debug & SGX_DEBUG_HANG_ABORT)
         abort();
   }
   ctx->recording = NULL;
}

void
sgx_finish(struct sgx_context *ctx)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   uint64_t t;

   sgx_flush_frame(ctx);
   simple_mtx_lock(&screen->lock);
   t = (sgx_drv_debug2 & SGX_DEBUG2_HOST_TIME) ? os_time_get_nano() : 0;
   if (ctx->hw && sgxws_wait_idle(ctx->hw, 2000))
      fprintf(stderr, "sgx: a render did not finish\n");
   if (t && ctx->hw)
      sgxws_host_time_add(ctx->hw, SGXWS_HOST_PHASE_FINISH_WAIT, os_time_get_nano() - t);
   simple_mtx_unlock(&screen->lock);
}

static void
stats_report(struct sgx_context *ctx, bool last)
{
   uint64_t now = os_time_get_nano(), dt = now - ctx->stats.t0, cpu;
   double ms = 1e-6;
   struct sgxws_stats ws = {0};
   struct timespec ts;

   if (dt < 2000000000ull && !last)
      return;
   /* the thread's own CPU time: the rest of the window it waited */
   clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
   cpu = (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
   if (ctx->hw)
      sgxws_get_stats(ctx->hw, &ws, true);
   fprintf(
      stderr,
      "sgx stats: thread CPU %.0f ms of %.0f; flush %.0f: TA command %.0f, kick %.0f, target wait %.0f, "
      "slot wait %.0f, sync wait %.0f ms\n",
      (cpu - ctx->stats.cpu0) * ms, dt * ms, ws.ns_flush * ms, ws.ns_cmd * ms,
      ws.ns_kick * ms, ws.ns_target_wait * ms, ws.ns_slot_wait * ms,
      ws.ns_sync_wait * ms);
   fprintf(
      stderr,
      "sgx stats: renders by cause: end of frame %u, other flush %u, target switch %u "
      "(%u of clears only), readback %u, deferred %u; depth/stencil unbound in a frame %u; clears held %u: %u started a render, %u cleared again, %u a render of their own, %u written over by an upload; rendered depth textures sampled in place %u, copied on the GPU %u, on the CPU %u; zero-copy draws %u (%llu KB copied from mapped buffers); vertex cache %u hits, %u misses, %u not cacheable, %u KB; fence waits %.0f ms; render latency (kick to done, renders a wait saw end) %.1f ms over %u, into scanout %.1f ms over %u\n",
      ctx->stats.fl_eof, ctx->stats.fl_other, ctx->stats.fl_switch,
      ctx->stats.fl_switch_clear, ctx->stats.fl_read, ctx->stats.fl_deferred,
      ctx->stats.zs_kept, ctx->stats.lz_held, ctx->stats.lz_folded,
      ctx->stats.lz_replaced, ctx->stats.lz_alone, ctx->stats.lz_dropped,
      ctx->stats.zls_direct,
      ctx->stats.zls_gpu, ctx->stats.zls_copied,
      ctx->stats.zc_draws,
      (unsigned long long)(ctx->stats.zc_mapped_bytes >> 10), ctx->stats.vc_hits, ctx->stats.vc_misses,
      ctx->stats.vc_uncacheable, (unsigned)(ctx->vcache_bytes >> 10),
      ws.ns_fence_wait * ms,
      ws.n_latency ? ws.ns_latency * ms / ws.n_latency : 0, ws.n_latency,
      ws.n_latency_scanout ? ws.ns_latency_scanout * ms / ws.n_latency_scanout
                           : 0,
      ws.n_latency_scanout);
   fprintf(stderr,
           "sgx stats: render-target sets: %u taken, %u made (%u by evicting one), %u%s sizes asked for\n",
           ctx->stats.rt_gets, ctx->stats.rt_made, ctx->stats.rt_evicted,
           ctx->stats.rt_nsizes,
           ctx->stats.rt_nsizes == SGX_STATS_RT_SIZES ? "+" : "");
   fprintf(
      stderr,
      "sgx stats: blits: GPU %u, copy %u, CPU %u (%llu px, %.0f ms); textures read back %.0f ms (%llu KB); "
      "uploads %u (%u straight from the application's rows) %.0f ms (%llu KB); render-target maps waited %.0f ms\n",
      ctx->stats.blit_gpu, ctx->stats.blit_copy, ctx->stats.blit_cpu,
      (unsigned long long)ctx->stats.blit_cpu_px, ctx->stats.blit_cpu_ns * ms,
      ctx->stats.rb_ns * ms, (unsigned long long)(ctx->stats.rb_bytes >> 10),
      ctx->stats.up_n, ctx->stats.up_direct, ctx->stats.up_ns * ms,
      (unsigned long long)(ctx->stats.up_bytes >> 10),
      ctx->stats.rtmap_ns * ms);
   fprintf(
      stderr,
      "sgx stats: GPU draws were given %llu indices into %llu vertices (%.0f / %.0f a frame); TA state blocks %u sent, %u skipped; "
      "buffers %u allocated, %u from the cache (%u cached still in use; %llu KiB made anew, the largest %u KiB)\n",
      (unsigned long long)ws.gpu_indices, (unsigned long long)ws.gpu_verts,
      ctx->stats.frames ? (double)ws.gpu_indices / ctx->stats.frames : 0.0,
      ctx->stats.frames ? (double)ws.gpu_verts / ctx->stats.frames : 0.0,
      ws.state_sent, ws.state_skipped, ws.bo_allocs, ws.bo_cached, ws.bo_busy,
      (unsigned long long)(ws.bo_new_bytes >> 10), ws.bo_new_max >> 10);
   fprintf(stderr,
           "sgx stats: GEM objects %u live (%llu KiB): %u made, %u closed, %u code chunks emptied; freed and held: %u for the GPU (%llu KiB), %u cached (%llu KiB)\n",
           ws.gem_live, (unsigned long long)(ws.gem_bytes >> 10), ws.gem_made,
           ws.gem_closed, ws.code_resets, ws.zombies,
           (unsigned long long)(ws.zombie_bytes >> 10), ws.cached,
           (unsigned long long)(ws.cached_bytes >> 10));
   fprintf(
      stderr,
      "sgx stats %.1f s: %.1f FPS, %u flushes (%u for texture writes, %u rings full), %u draws, "
      "%u vertices, %u texture writes (spare copies %llu KiB); ms: draw %.0f, flush+wait %.0f, texture %.0f, sampled copies %.0f, compile %.0f\n",
      dt * 1e-9, ctx->stats.frames / (dt * 1e-9), ctx->stats.flushes,
      ctx->stats.tex_flushes, ws.room_flushes, ctx->stats.draws,
      ctx->stats.verts, ctx->stats.tex_writes,
      (unsigned long long)(p_atomic_read(&sgx_screen(ctx->base.screen)->spare_bytes) >> 10),
      ctx->stats.draw_ns * ms,
      ctx->stats.flush_ns * ms, ctx->stats.tex_ns * ms, ctx->stats.tex_copy_ns * ms,
      ctx->stats.compile_ns * ms);
   if (p_atomic_read(&sgx_screen(ctx->base.screen)->rows544_bytes)) {
      struct sgx_screen *screen = sgx_screen(ctx->base.screen);

      fprintf(stderr,
              "sgx stats: own buffers of textures sampled from copies: %llu KiB, %llu KiB of them used "
              "by a render or sampler; so far %.1f ms allocating, %.1f ms writing\n",
              (unsigned long long)(p_atomic_read(&screen->rows544_bytes) >> 10),
              (unsigned long long)(p_atomic_read(&screen->rows544_used_bytes) >> 10),
              p_atomic_read(&screen->rows544_alloc_ns) * ms,
              p_atomic_read(&screen->rows544_write_ns) * ms);
   }
   if (ctx->stats.tex_copy_fresh || ctx->stats.tex_copy_reused || ctx->stats.tex_copy_waits)
      fprintf(stderr,
              "sgx stats: copies queued renders read: %u replaced by new memory, %u by idle copies, "
              "%u waited for; held %u KiB, at most %u KiB\n",
              ctx->stats.tex_copy_fresh, ctx->stats.tex_copy_reused, ctx->stats.tex_copy_waits,
              (unsigned)(sgx_screen(ctx->base.screen)->tex544_retired_bytes >> 10),
              (unsigned)(sgx_screen(ctx->base.screen)->tex544_retired_peak >> 10));
   fprintf(stderr,
           "sgx stats: USSE2 programs made again for new uniform values: %u compiled (%.1f ms), "
           "%u patched (%.1f ms), %u probe compiles (%.1f ms), %u check failures, %u made for "
           "a template of moving values\n",
           ctx->stats.spec_compiles, ctx->stats.spec_compile_ns * ms, ctx->stats.spec_patches,
           ctx->stats.spec_patch_ns * ms, ctx->stats.spec_probes, ctx->stats.spec_probe_ns * ms,
           ctx->stats.spec_check_fails, ctx->stats.spec_adopts);
   fprintf(stderr,
           "sgx stats: USSE2 programs kept for new values: %u texture bases written to sa, "
           "%u programs made unfolded, %u gave up on templates, %u failed programs not "
           "compiled again, %u variants for another shape, %u patched for new texture addresses (%.1f ms)\n",
           ctx->stats.spec_rebases, ctx->stats.spec_unfolded, ctx->stats.spec_give_ups,
           ctx->stats.spec_failed_kept, ctx->stats.spec_variants, ctx->stats.base_patches,
           ctx->stats.base_patch_ns * ms);
   if (ctx->stats.zcopies)
      fprintf(stderr,
              "sgx stats: rendered depth textures copied to be sampled: %u (%u straight), %llu Kpixels, %.1f ms each\n",
              ctx->stats.zcopies, ctx->stats.zcopies_direct,
              (unsigned long long)(ctx->stats.zcopy_px >> 10), ctx->stats.zcopy_ns * ms / ctx->stats.zcopies);
   if (ctx->stats.zinplace)
      fprintf(stderr,
              "sgx stats: rendered depth textures read in place: %u by a draw (%u of one value), %u programs made for it (%.1f ms)\n",
              ctx->stats.zinplace, ctx->stats.zinplace_flat, ctx->stats.zinplace_programs,
              ctx->stats.zinplace_program_ns * ms);
   if (ctx->stats.umem_copies)
      fprintf(stderr, "sgx stats: uniform arrays copied to memory: %u (%llu KiB), %u waits for room\n",
              ctx->stats.umem_copies, (unsigned long long)(ctx->stats.umem_bytes >> 10),
              ctx->stats.umem_waits);
   if (ctx->stats.vconv_ring_draws || ctx->stats.vconv_gathers || ctx->stats.vconv_variants)
      fprintf(stderr, "sgx stats: GPU vertex conversion: %u draws' client arrays in the ring (%llu KiB, "
                      "%u waits for room), %u draws gathered on the CPU; %u raw-format vertex program "
                      "variants, %u refused\n",
              ctx->stats.vconv_ring_draws, (unsigned long long)(ctx->stats.vconv_ring_bytes >> 10),
              ctx->stats.vconv_ring_waits, ctx->stats.vconv_gathers, ctx->stats.vconv_variants,
              ctx->stats.vconv_refusals);
   fprintf(stderr,
           "sgx stats: USSE programs copied to the code heaps: %u pixel (%llu KiB), %u vertex "
           "(%llu KiB); %.1f / %.1f a frame\n",
           ws.usse_uploads[0], (unsigned long long)(ws.usse_upload_bytes[0] >> 10),
           ws.usse_uploads[1], (unsigned long long)(ws.usse_upload_bytes[1] >> 10),
           ctx->stats.frames ? (double)ws.usse_uploads[0] / ctx->stats.frames : 0.0,
           ctx->stats.frames ? (double)ws.usse_uploads[1] / ctx->stats.frames : 0.0);
   memset(&ctx->stats, 0, sizeof(ctx->stats));
   ctx->stats.on = true;
   ctx->stats.t0 = now;
   ctx->stats.cpu0 = cpu;
}

/* every 2 s, at a flush */
void
sgx_stats_report(struct sgx_context *ctx)
{
   stats_report(ctx, false);
}

void
sgx_flush_resource_writes(struct sgx_context *ctx, struct sgx_resource *res)
{
   /* (a multisample texture's render is its samples') */
   if (res->ms)
      res = sgx_resource(res->ms);
   if (sgx_recording(ctx) == res)
      sgx_flush_frame(ctx);
}

static void
sgx_flush(struct pipe_context *pctx, struct pipe_fence_handle **fence,
          unsigned flags)
{
   struct sgx_context *ctx = sgx_context(pctx);

   if (flags & PIPE_FLUSH_END_OF_FRAME)
      ctx->stats.frames++;
   /* held clears (sgx_draw.c) are done by a fence or the end of a frame:
    * what another context or process reads after it */
   if (fence || (flags & PIPE_FLUSH_END_OF_FRAME))
      sgx_lazy_apply_all(ctx);
   /* A plain flush (glFlush) of an off-screen frame is deferred, as GL
    * allows: submitting it split the frame, and the draws after it into the
    * same target (an application that flushes, then draws an overlay) waited
    * for the whole render.  The frame still goes at a fence, a
    * readback, another target or the end of the frame; renders into the
    * scanout buffer (the swap's copy) or a shared one (a dma-buf another
    * process or device reads: Xorg's glamor flushes its screen pixmap so)
    * go now. */
   if (sgx_recording(ctx) && !fence && !(flags & PIPE_FLUSH_END_OF_FRAME) &&
       !ctx->recording->wrapped && !ctx->recording->shared &&
       !(sgx_drv_debug & SGX_DEBUG_FLUSH_ALL)) {
      ctx->stats.fl_deferred++;
      return;
   }
   if (ctx->recording) {
      if (flags & PIPE_FLUSH_END_OF_FRAME)
         ctx->stats.fl_eof++;
      else
         ctx->stats.fl_other++;
   }
   sgx_flush_frame(ctx);
   if (fence) {
      struct sgx_fence *f = CALLOC_STRUCT(sgx_fence);

      pipe_reference_init(&f->reference, 1);
      f->seq = ctx->hw ? sgxws_next_seq(ctx->hw) - 1 : 0;
      *fence = NULL;
      sgx_fence_reference(pctx->screen, fence, (struct pipe_fence_handle *)f);
      sgx_fence_reference(pctx->screen, (struct pipe_fence_handle **)&f, NULL);
   }
}

static void
sgx_flush_resource(struct pipe_context *pctx, struct pipe_resource *prsc)
{
   sgx_lazy_apply(sgx_context(pctx), sgx_resource(prsc));
   sgx_flush_resource_writes(sgx_context(pctx), sgx_resource(prsc));
}

/* The resource's contents are undefined from here (a window's depth/stencil
 * at a swap, glInvalidateFramebuffer).  A depth/stencil's live in its ZLS
 * buffer across renders: the next render starts at the clear values without
 * a load, and the frame being recorded into it doesn't store them unless
 * something more is drawn into it (begin_frame).  Nothing else to do for
 * the rest. */
static void
sgx_invalidate_resource(struct pipe_context *pctx, struct pipe_resource *prsc)
{
   struct sgx_context *ctx = sgx_context(pctx);
   struct sgx_screen *screen = sgx_screen(pctx->screen);
   struct sgx_resource *res = sgx_resource(prsc);

   if (prsc->target == PIPE_BUFFER ||
       !util_format_is_depth_or_stencil(prsc->format))
      return;
   simple_mtx_lock(&screen->lock);
   res->zls_invalid = true;
   if (sgx_recording(ctx) && ctx->recording_zs == res)
      sgxws_zls_nostore(ctx->hw, true);
   simple_mtx_unlock(&screen->lock);
}

static void
sgx_context_destroy(struct pipe_context *pctx)
{
   struct sgx_context *ctx = sgx_context(pctx);
   struct sgx_screen *screen = sgx_screen(pctx->screen);

   sgx_lazy_apply_all(ctx);
   sgx_finish(ctx);
   if (ctx->capture_fs544)
      pctx->delete_fs_state(pctx, ctx->capture_fs544);
   sgx_umem_fini(ctx);
   sgx_vring_fini(ctx);
   /* the last window's, however short (a test that runs under 2 s) */
   if (ctx->stats.on)
      stats_report(ctx, true);
   sgx_draw_fini(ctx);
   for (unsigned i = 0; i < ARRAY_SIZE(ctx->zls_fs); i++)
      if (ctx->zls_fs[i].fs)
         ctx->base.delete_fs_state(&ctx->base, ctx->zls_fs[i].fs);
   if (ctx->blitter)
      util_blitter_destroy(ctx->blitter);
   util_unreference_framebuffer_state(&ctx->framebuffer);
   for (unsigned i = 0; i < ctx->num_vertex_buffers; i++)
      pipe_vertex_buffer_unreference(&ctx->vertex_buffers[i]);
   for (unsigned i = 0; i < MESA_SHADER_STAGES; i++) {
      pipe_resource_reference(&ctx->constants[i].buffer, NULL);
      for (unsigned n = 0; n < SGX_MAX_UBOS; n++)
         pipe_resource_reference(&ctx->ubos[i][n].buffer, NULL);
   }
   for (unsigned i = 0; i < PIPE_MAX_SHADER_SAMPLER_VIEWS; i++) {
      pipe_sampler_view_reference(&ctx->views[i], NULL);
      pipe_sampler_view_reference(&ctx->vs_views[i], NULL);
      pipe_sampler_view_reference(&ctx->gs_views[i], NULL);
   }
   for (unsigned i = 0; i < PIPE_MAX_SO_BUFFERS; i++)
      pipe_so_target_reference(&ctx->so_targets[i], NULL);
   if (sgxws_bo_valid(&ctx->xfb_scratch))
      sgxws_bo_free(screen->dev, &ctx->xfb_scratch);
   if (sgxws_bo_valid(&ctx->vid_table))
      sgxws_bo_free(screen->dev, &ctx->vid_table);
   if (sgxws_bo_valid(&ctx->group_slots))
      sgxws_bo_free(screen->dev, &ctx->group_slots);
   if (pctx->stream_uploader)
      u_upload_destroy(pctx->stream_uploader);

   pipe_resource_reference(&ctx->dummy_cb, NULL);
   pipe_resource_reference(&ctx->vol_target, NULL);
   simple_mtx_lock(&screen->lock);
   if (sgxws_bo_valid(&ctx->query_bo))
      sgxws_bo_free(screen->dev, &ctx->query_bo); /* (finished above) */
   free(ctx->query_seq);
   p_atomic_dec(&screen->rt_ctxs);
   p_atomic_add(&screen->rt_sets, -(int)ctx->num_rts);
   if (ctx->hw) {
      for (unsigned i = 0; i < ctx->num_rts; i++)
         sgxws_rt_destroy(ctx->hw,
                          ctx->rts[i]); /* flushes this context's frame */
      if (sgxws_bo_valid(&ctx->ms_zls) || sgxws_bo_valid(&ctx->flat_depth))
         sgxws_wait_idle(ctx->hw, 2000);
      if (sgxws_bo_valid(&ctx->ms_zls))
         sgxws_bo_free(screen->dev, &ctx->ms_zls);
      for (unsigned n = 0; n < SGXWS_LANES; n++)
         if (sgxws_bo_valid(&ctx->lane[n].zls)) {
            sgxws_wait_idle(ctx->hw, 2000);
            sgxws_bo_free(screen->dev, &ctx->lane[n].zls);
         }
      if (sgxws_bo_valid(&ctx->flat_depth))
         sgxws_bo_free(screen->dev, &ctx->flat_depth);
   }
   simple_mtx_unlock(&screen->lock);

   slab_destroy_child(&ctx->transfer_pool);
   free(ctx->staging);
   free(ctx->idx_staging);
   free(ctx->mem_consts[0]);
   free(ctx->mem_consts[1]);
   FREE(ctx);
}

/* A GPU reset the winsys saw (GL_ARB_robustness).  It went on with a new
 * kernel context, so a context that didn't ask about resets keeps rendering
 * (the frames in flight were lost); one made to lose itself on a reset gets
 * st's callback, which makes it refuse every call until the application
 * makes another.  ask: the kernel too, for a reset no submit has met yet
 * (a frame waited for and read back, #406).  Called with the screen lock
 * held. */
void
sgx_check_reset(struct sgx_context *ctx, bool ask)
{
   enum pipe_reset_status status;

   switch (sgxws_reset_status(ctx->hw, ask)) {
   case SGXWS_RESET_GUILTY:
      status = PIPE_GUILTY_CONTEXT_RESET;
      break;
   case SGXWS_RESET_INNOCENT:
      status = PIPE_INNOCENT_CONTEXT_RESET;
      break;
   case SGXWS_RESET_LOST:
      status = PIPE_UNKNOWN_CONTEXT_RESET;
      break;
   default:
      return;
   }
   if (ctx->reset == PIPE_NO_RESET || status == PIPE_GUILTY_CONTEXT_RESET)
      ctx->reset = status;
   if (ctx->reset_cb.reset)
      ctx->reset_cb.reset(ctx->reset_cb.data, status);
}

static enum pipe_reset_status
sgx_get_device_reset_status(struct pipe_context *pctx)
{
   struct sgx_context *ctx = sgx_context(pctx);
   struct sgx_screen *screen = sgx_screen(pctx->screen);
   enum pipe_reset_status status;

   simple_mtx_lock(&screen->lock);
   /* the application asked: the kernel too (#406) */
   sgx_check_reset(ctx, true);
   status = ctx->reset;
   ctx->reset = PIPE_NO_RESET;
   simple_mtx_unlock(&screen->lock);
   return status;
}

static void
sgx_set_device_reset_callback(struct pipe_context *pctx,
                              const struct pipe_device_reset_callback *cb)
{
   struct sgx_context *ctx = sgx_context(pctx);

   if (cb)
      ctx->reset_cb = *cb;
   else
      memset(&ctx->reset_cb, 0, sizeof(ctx->reset_cb));
}

/* The SGX545's first render after a power-up interpolates the varyings of
 * its first primitive or two wrong: the first tiles a quad covers come out
 * with other planes (measured on a CE5300 board, mesa/tests/sgx_firstdraw.c;
 * a reload of the kernel module doesn't bring it back, a reboot does).  Any
 * render before it puts that right, so a screen's first context draws one,
 * a clear of a 32x32 target waited for, while the kernel says none has
 * finished since the GPU powered up (or can't say).  Two processes that
 * start then both draw one, and the first render is a warm-up either way. */
static void
warm_up(struct sgx_context *ctx)
{
   struct pipe_context *pctx = &ctx->base;
   struct pipe_screen *ps = pctx->screen;
   const struct pipe_resource templ = {
      .target = PIPE_TEXTURE_2D,
      .format = PIPE_FORMAT_B8G8R8A8_UNORM,
      .width0 = 32,
      .height0 = 32,
      .depth0 = 1,
      .array_size = 1,
      .bind = PIPE_BIND_RENDER_TARGET,
   };
   struct pipe_resource *rt = ps->resource_create(ps, &templ);
   struct pipe_framebuffer_state fb = {
      .width = 32,
      .height = 32,
      .layers = 1,
      .nr_cbufs = 1,
   };
   static const union pipe_color_union black;
   struct pipe_fence_handle *fence = NULL;

   if (!rt)
      return;
   fb.cbufs[0].texture = rt;
   fb.cbufs[0].format = templ.format;
   pctx->set_framebuffer_state(pctx, &fb);
   pctx->clear(pctx, PIPE_CLEAR_COLOR0, 0xf, 0, NULL, &black, 0.0, 0);
   pctx->flush(pctx, &fence, 0);
   if (fence) {
      ps->fence_finish(ps, pctx, fence, OS_TIMEOUT_INFINITE);
      ps->fence_reference(ps, &fence, NULL);
   }
   memset(&fb, 0, sizeof(fb));
   pctx->set_framebuffer_state(pctx, &fb);
   pipe_resource_reference(&rt, NULL);
}

struct pipe_context *
sgx_context_create(struct pipe_screen *pscreen, void *priv, unsigned flags)
{
   struct sgx_screen *screen = sgx_screen(pscreen);
   struct sgx_context *ctx = CALLOC_STRUCT(sgx_context);

   if (!ctx)
      return NULL;

   simple_mtx_lock(&screen->lock);
   if (!screen->hw) {
      /* the screen's one hardware context takes its first context's priority;
       * SGX_CTX_PRIORITY=high|normal|low overrides it (an X server that
       * doesn't ask) */
      const char *env = os_get_option("SGX_CTX_PRIORITY");
      int prio = flags & PIPE_CONTEXT_HIGH_PRIORITY  ? 1
                 : flags & PIPE_CONTEXT_LOW_PRIORITY ? -1
                                                     : 0;

      if (env)
         prio = !strcmp(env, "high") ? 1 : !strcmp(env, "low") ? -1 : 0;
      screen->hw = sgxws_ctx_create(screen->dev, prio);
   }
   ctx->hw = screen->hw;
   /* (the SGX530's isn't measured) */
   bool warm = ctx->hw && !screen->warmed && !screen->core->host_tiled &&
               sgxws_rendered(screen->dev) != 1;

   screen->warmed |= ctx->hw != NULL;
   ctx->sample_mask = ~0u; /* every sample, GL_SAMPLE_COVERAGE off */
   /* the GPU vertex conversion (sgx_vconv.h): the SGX544's hooks; no other core has its own yet */
   ctx->vconv_core = screen->core->usse == SGX_USSE2 ? &sgx_vconv_usse2 : NULL;
   if (ctx->hw) {
      sgxws_prog_builtin(ctx->hw, SGXWS_VS_XY, &ctx->vs_xy);
      sgxws_prog_builtin(ctx->hw, SGXWS_VS_XYZ, &ctx->vs_xyz);
      sgxws_prog_builtin(ctx->hw, SGXWS_FS_UNIFORM, &ctx->fs_uniform);
   }
   simple_mtx_unlock(&screen->lock);
   if (!ctx->hw) {
      FREE(ctx);
      return NULL;
   }

   ctx->base.screen = pscreen;
   ctx->base.priv = priv;
   ctx->base.destroy = sgx_context_destroy;
   ctx->base.flush = sgx_flush;
   ctx->base.flush_resource = sgx_flush_resource;
   ctx->base.invalidate_resource = sgx_invalidate_resource;
   ctx->base.get_device_reset_status = sgx_get_device_reset_status;
   ctx->base.set_device_reset_callback = sgx_set_device_reset_callback;
   ctx->base.set_debug_callback = u_default_set_debug_callback;

   slab_create_child(&ctx->transfer_pool, &screen->transfer_pool);
   ctx->stats.on = (sgx_drv_debug & SGX_DEBUG_STATS) != 0;
   ctx->stats.t0 = os_time_get_nano();
   ctx->max_rts = screen->core->host_tiled ? SGX_MAX_RTS_HOST_TILED : SGX_MAX_RTS;
   p_atomic_inc(&screen->rt_ctxs);
   sgx_resource_context_init(ctx);
   sgx_state_init(ctx);
   sgx_draw_init(ctx);
   sgx_program_init(ctx);
   sgx_dep_knobs_read(&ctx->knobs);
   sgx544_rt_knobs_read(&ctx->knobs);

   ctx->base.stream_uploader = u_upload_create_default(&ctx->base);
   if (!ctx->base.stream_uploader) {
      sgx_context_destroy(&ctx->base);
      return NULL;
   }
   ctx->base.const_uploader = ctx->base.stream_uploader;
   /* after every hook it creates state through */
   ctx->blitter = util_blitter_create(&ctx->base);
   if (warm)
      warm_up(ctx);
   return &ctx->base;
}

void
sgx_fence_screen_init(struct sgx_screen *screen)
{
   screen->base.fence_reference = sgx_fence_reference;
   screen->base.fence_finish = sgx_fence_finish;
}
