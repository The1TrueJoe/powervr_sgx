/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/* The memory of an SGX544 program's varyings past the sets (sgx_vary_mem544.h) */

#include "util/macros.h"
#include "util/u_math.h"

#include "sgx_context.h"
#include "sgx_screen.h"
#include "sgx_vary_mem544.h"

bool
sgx544_vary_mem_get(struct sgx_context *ctx)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   struct sgx544_vary_mem *m = &ctx->vary_mem544;

   if (sgxws_bo_valid(&m->bo))
      return true;
   simple_mtx_lock(&screen->lock);
   const int e = sgxws_bo_alloc(screen->dev, &m->bo, SGXWS_MEM_VERTEX,
                                SGX2_VARY_MEM_BYTES + SGX2_VARY_MEM_PAD_BYTES, SGX2_VARY_MEM_BYTES);
   simple_mtx_unlock(&screen->lock);
   return !e;
}

unsigned
sgx544_vary_mem_room(struct sgx_context *ctx, unsigned prims, unsigned prim_bytes, uint32_t *va)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   struct sgx544_vary_mem *m = &ctx->vary_mem544;

   if (!sgxws_bo_valid(&m->bo) || prim_bytes > SGX544_VARY_SEGMENT_BYTES)
      return 0;
   if (m->used + prim_bytes > SGX544_VARY_SEGMENT_BYTES) {
      const unsigned next = (m->cur + 1) % SGX544_VARY_SEGMENTS;

      simple_mtx_lock(&screen->lock);
      bool done = !m->seq[next] || sgxws_seq_done(ctx->hw, m->seq[next]);
      simple_mtx_unlock(&screen->lock);
      if (!done) {
         /* (perhaps read by the render being recorded: the whole window is this one's) */
         if (sgxws_recording(ctx->hw) && m->seq[next] == sgxws_next_seq(ctx->hw))
            sgx_flush_frame(ctx);
         ctx->stats.vary_mem_waits++;
         simple_mtx_lock(&screen->lock);
         done = !sgxws_wait_seq(ctx->hw, m->seq[next], SGX544_VARY_WAIT_MS);
         simple_mtx_unlock(&screen->lock);
         if (!done)
            return 0;
      }
      m->cur = next;
      m->used = 0;
   }
   const unsigned n = MIN2(prims, (SGX544_VARY_SEGMENT_BYTES - m->used) / prim_bytes);

   *va = m->bo.va + m->cur * SGX544_VARY_SEGMENT_BYTES + m->used;
   m->used += n * prim_bytes;
   return n;
}

void
sgx544_vary_mem_drawn(struct sgx_context *ctx)
{
   ctx->vary_mem544.seq[ctx->vary_mem544.cur] = sgxws_next_seq(ctx->hw);
}

void
sgx544_vary_mem_fini(struct sgx_context *ctx)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);

   if (!sgxws_bo_valid(&ctx->vary_mem544.bo))
      return;
   simple_mtx_lock(&screen->lock);
   sgxws_bo_free(screen->dev, &ctx->vary_mem544.bo);
   simple_mtx_unlock(&screen->lock);
}
