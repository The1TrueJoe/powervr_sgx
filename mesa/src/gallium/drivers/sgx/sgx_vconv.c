/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/* The GPU vertex conversion's core-independent parts (sgx_vconv.h): the vertex ring, the choice of
 * a program variant for the bound elements' raw formats, and its refusal. */

#include <assert.h>
#include <string.h>

#include "util/macros.h"
#include "util/u_debug.h"
#include "util/u_math.h"
#include "sgx_context.h"
#include "sgx_program.h"
#include "sgx_screen.h"
#include "sgx_vconv.h"

DEBUG_GET_ONCE_BOOL_OPTION(sgx_gpu_vconv, SGX_GPU_VCONV_ENV, true)

static_assert(SGX_VRING_CHUNKS_MAX <= sizeof(uint64_t) * 8, "a draw's ring chunks are a bit each");

bool
sgx_vconv_on(const struct sgx_context *ctx)
{
   return ctx->vconv_core && debug_get_option_sgx_gpu_vconv();
}

uint8_t
sgx_vconv_attr_raw(const struct sgx_pipe_shader *vs, unsigned from)
{
   return vs->vconv && from < SGX_VCONV_FMT_ATTRS ? vs->vtx_fmt[from] : 0;
}

struct sgx_pipe_shader *
sgx_vconv_bind(struct sgx_context *ctx, struct sgx_pipe_shader *vs, uint32_t skip_elems)
{
   uint8_t fmt[SGX_VCONV_FMT_ATTRS] = {0};
   bool any = false;

   /* (not with transform feedback: its programs are of their own, and gather) */
   if (!sgx_vconv_on(ctx) || vs->vconv_refused || vs->vconv || vs->kind != SGX_SHADER_COMPILED ||
       !vs->nir || !ctx->velems || ctx->num_so_targets)
      return vs;
   for (unsigned e = 0; e < MIN2(ctx->velems->num_elements, SGX_VCONV_FMT_ATTRS); e++) {
      if (skip_elems >> e & 1)
         continue;
      fmt[e] = ctx->vconv_core->raw_format(ctx->velems->elements[e].src_format);
      any |= fmt[e] != 0;
   }
   if (!any)
      return vs;
   struct sgx_pipe_shader *v = ctx->vconv_core->variant(ctx, vs, fmt);

   return v ? v : vs;
}

void
sgx_vconv_refuse(struct sgx_context *ctx, struct sgx_pipe_shader *bound)
{
   bound->vconv_refused = true;
   ctx->stats.vconv_refusals++;
   SGX_DBG(DRAW, "sgx: a vertex program's raw-format variant was not made: gathered as before\n");
}

/* ---- The vertex ring (SGX_VRING_*, sgx_context.vring) ---- */

/* a chunk with room for bytes: the one being filled, or one no render reads any more, or a new one,
 * or the oldest once its renders are done, but none of keep's (those this draw has copies in); -1
 * when there is none */
static int
vring_room(struct sgx_context *ctx, unsigned bytes, uint64_t keep)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   __typeof__(ctx->vring) *r = &ctx->vring;
   unsigned oldest = 0;
   bool found = false;

   if (r->n && r->chunk[r->cur].used + bytes <= SGX_VRING_CHUNK_BYTES)
      return (int)r->cur;
   simple_mtx_lock(&screen->lock);
   /* (the chunks after the present one were filled longest ago) */
   for (unsigned i = 1; i <= r->n; i++) {
      const unsigned k = (r->cur + i) % r->n;

      if (!(keep >> k & 1) && sgxws_seq_done(ctx->hw, r->chunk[k].seq)) {
         r->cur = k;
         goto taken;
      }
   }
   if (r->n < SGX_VRING_CHUNKS_MAX &&
       !sgxws_bo_alloc(screen->dev, &r->chunk[r->n].bo, SGXWS_MEM_VERTEX,
                       SGX_VRING_CHUNK_BYTES + SGX_VRING_PAD_BYTES, SGX_VRING_CHUNK_ALIGN_BYTES)) {
      r->cur = r->n++;
      goto taken;
   }
   simple_mtx_unlock(&screen->lock);
   /* all of it is read by renders that are not done, perhaps by the one being recorded */
   for (unsigned i = 1; i <= r->n && !found; i++) {
      oldest = (r->cur + i) % r->n;
      found = !(keep >> oldest & 1);
   }
   if (!found)
      return -1;
   if (sgxws_recording(ctx->hw) && r->chunk[oldest].seq == sgxws_next_seq(ctx->hw))
      sgx_flush_frame(ctx);
   ctx->stats.vconv_ring_waits++;
   simple_mtx_lock(&screen->lock);
   if (sgxws_wait_seq(ctx->hw, r->chunk[oldest].seq, SGX_VRING_WAIT_MS)) {
      simple_mtx_unlock(&screen->lock);
      return -1;
   }
   r->cur = oldest;
taken:
   simple_mtx_unlock(&screen->lock);
   r->chunk[r->cur].used = 0;
   return (int)r->cur;
}

/* bytes from src into the ring: their address; false when there is no room. The chunk is marked
 * read by the kick being recorded (and again by sgx_vring_mark after the draw) */
static bool
vring_put(struct sgx_context *ctx, const void *src, unsigned bytes, uint32_t *va, uint64_t *chunks)
{
   const int k = vring_room(ctx, bytes, *chunks);

   if (k < 0)
      return false;
   __typeof__(ctx->vring.chunk[0]) *c = &ctx->vring.chunk[k];

   memcpy((uint8_t *)c->bo.map + c->used, src, bytes);
   *va = c->bo.va + c->used;
   c->used += align(bytes, SGX_VRING_ALIGN_BYTES);
   c->seq = sgxws_next_seq(ctx->hw);
   *chunks |= BITFIELD64_BIT(k);
   ctx->stats.vconv_ring_bytes += bytes;
   return true;
}

bool
sgx_vconv_ring_copies(struct sgx_context *ctx, unsigned n, const uint8_t *user[],
                      const uint32_t bytes[], const void *buf[], unsigned align_bytes,
                      uint32_t va[], uint64_t *chunks)
{
   uint64_t done = 0;

   assert(n <= sizeof(done) * 8);
   for (unsigned i = 0; i < n; i++) {
      if (!user[i] || (done >> i & 1))
         continue;
      const uint8_t *lo = user[i], *hi = user[i] + bytes[i];

      for (unsigned j = i + 1; j < n; j++) {
         if (!user[j] || buf[j] != buf[i])
            continue;
         lo = MIN2(lo, user[j]);
         hi = MAX2(hi, user[j] + bytes[j]);
      }
      if (hi - lo > SGX_VRING_CHUNK_BYTES)
         return false;
      for (unsigned j = i; j < n; j++)
         if (user[j] && buf[j] == buf[i] && (user[j] - lo) % align_bytes)
            return false;
      uint32_t at;

      if (!vring_put(ctx, lo, (unsigned)(hi - lo), &at, chunks))
         return false;
      for (unsigned j = i; j < n; j++) {
         if (user[j] && buf[j] == buf[i]) {
            va[j] = at + (uint32_t)(user[j] - lo);
            done |= BITFIELD64_BIT(j);
         }
      }
   }
   return true;
}

void
sgx_vring_mark(struct sgx_context *ctx, uint64_t chunks)
{
   u_foreach_bit64 (k, chunks)
      ctx->vring.chunk[k].seq = sgxws_next_seq(ctx->hw);
   if (chunks)
      ctx->stats.vconv_ring_draws++;
}

void
sgx_vring_fini(struct sgx_context *ctx)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);

   simple_mtx_lock(&screen->lock);
   for (unsigned k = 0; k < ctx->vring.n; k++)
      sgxws_bo_free(screen->dev, &ctx->vring.chunk[k].bo);
   ctx->vring.n = 0;
   simple_mtx_unlock(&screen->lock);
}
