/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/* Uniform arrays in memory (sgx_umem.h) */

#include <stdlib.h>
#include <string.h>

#include "nir.h"
#include "nir_builder.h"
#include "util/ralloc.h"
#include "util/u_debug.h"
#include "util/u_math.h"

#include "sgx_context.h"
#include "sgx_program.h"
#include "sgx_screen.h"
#include "sgx_umem.h"
#include "compiler/sgx_compiler.h"

#define UMEM_SLOT_WORDS 4u
#define UMEM_SLOT_BYTES 16u

DEBUG_GET_ONCE_NUM_OPTION(sgx_uniform_mem, "SGX_UNIFORM_MEM", SGX_UMEM_DEFAULT)
DEBUG_GET_ONCE_NUM_OPTION(sgx_umem_vertex_kept, "SGX_UMEM_VERTEX_KEPT", SGX_UMEM_SLOTS_KEPT_VERTEX)
/* for a test: how many chunks a context has at most */
DEBUG_GET_ONCE_NUM_OPTION(sgx_umem_chunks, "SGX_UMEM_CHUNKS", SGX_UMEM_CHUNKS_MAX)

int
sgx_umem_mode(void)
{
   return debug_get_option_sgx_uniform_mem();
}

unsigned
sgx_umem_slots_kept(bool fragment)
{
   if (fragment)
      return SGX_UMEM_SLOTS_KEPT_PIXEL;
   return CLAMP(debug_get_option_sgx_umem_vertex_kept(), 0, SGX_UNIFORM_LADDER_SLOTS_MAX);
}

struct umem_move {
   struct sgx_umem *u;
   unsigned max_slots;
   bool overflow;
};

/* the ranges read at an index, those that meet joined (a struct's members have its whole range) */
static bool
umem_find(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   struct umem_move *m = data;
   struct sgx_umem *u = m->u;

   if (in->intrinsic != nir_intrinsic_load_uniform || nir_src_is_const(in->src[0]) ||
       nir_intrinsic_range(in) <= m->max_slots)
      return false;
   unsigned from = nir_intrinsic_base(in), to = from + nir_intrinsic_range(in);

   for (unsigned k = 0; k < u->n;) {
      const unsigned end = u->array[k].slot + u->array[k].slots;

      if (u->array[k].slot >= to || end <= from) {
         k++;
         continue;
      }
      from = MIN2(from, u->array[k].slot);
      to = MAX2(to, end);
      u->array[k] = u->array[--u->n];
      k = 0;
   }
   if (u->n == SGX_UMEM_ARRAYS_MAX || to * UMEM_SLOT_WORDS > SGX_MAX_CONST_K) {
      m->overflow = true;
      return false;
   }
   u->array[u->n].slot = from;
   u->array[u->n++].slots = to - from;
   return false;
}

/* the array slot is in, or -1; *kept: the number the slot has among those that stay */
static int
umem_array(const struct sgx_umem *u, unsigned slot, unsigned *kept)
{
   *kept = slot;
   for (unsigned k = 0; k < u->n; k++) {
      if (slot >= u->array[k].slot + u->array[k].slots)
         *kept -= u->array[k].slots;
      else if (slot >= u->array[k].slot)
         return k;
   }
   return -1;
}

static bool
umem_rewrite(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
   const struct sgx_umem *u = ((struct umem_move *)data)->u;

   if (in->intrinsic != nir_intrinsic_load_uniform)
      return false;
   const bool direct = nir_src_is_const(in->src[0]);
   const unsigned base = nir_intrinsic_base(in);
   const unsigned slot = base + (direct ? nir_src_as_uint(in->src[0]) : 0);
   unsigned kept;
   const int k = umem_array(u, slot, &kept);

   if (k < 0) {
      nir_intrinsic_set_base(in, kept - (slot - base));
      return true;
   }
   b->cursor = nir_before_instr(&in->instr);
   nir_def *at = nir_iadd_imm(b, nir_imul_imm(b, in->src[0].ssa, UMEM_SLOT_BYTES),
                              ((int)base - (int)u->array[k].slot) * (int)UMEM_SLOT_BYTES);

   nir_def_replace(&in->def, nir_load_ubo(b, in->def.num_components, in->def.bit_size,
                                          nir_imm_int(b, k), at, .align_mul = UMEM_SLOT_BYTES,
                                          .range_base = 0,
                                          .range = u->array[k].slots * UMEM_SLOT_BYTES));
   return true;
}

static int
umem_by_slot(const void *a, const void *b)
{
   /* (the slot is an entry's first field) */
   return (int)*(const uint16_t *)a - (int)*(const uint16_t *)b;
}

bool
sgx_umem_indexed(const struct sgx_pipe_shader *so)
{
   struct sgx_umem u = {0};
   struct umem_move m = {.u = &u};

   nir_shader_intrinsics_pass(so->nir, umem_find, nir_metadata_all, &m);
   return u.n || m.overflow;
}

bool
sgx_umem_move(struct sgx_pipe_shader *so, unsigned max_slots)
{
   nir_shader *nir = so->nir;
   struct sgx_umem *u;
   unsigned slots = 0, moved = 0;

   if (so->umem)
      return false;
   u = rzalloc(nir, struct sgx_umem);
   if (!u)
      return false;
   struct umem_move m = {.u = u, .max_slots = max_slots};

   nir_shader_intrinsics_pass(nir, umem_find, nir_metadata_all, &m);
   if (!u->n || m.overflow)
      goto none;
   STATIC_ASSERT(SGX_UNIFORM_MEM_WINDOW_BYTES >= SGX_MAX_CONST_K * sizeof(uint32_t));
   STATIC_ASSERT(offsetof(struct sgx_umem, array[0].slot) == offsetof(struct sgx_umem, array));
   qsort(u->array, u->n, sizeof(u->array[0]), umem_by_slot);
   for (unsigned k = 0; k < u->n; k++) {
      u->array[k].at = u->bytes;
      u->bytes += u->array[k].slots * UMEM_SLOT_BYTES + SGX_UNIFORM_MEM_PAD_BYTES;
      moved += u->array[k].slots;
   }
   nir_foreach_variable_with_modes (var, nir, nir_var_uniform)
      if (!glsl_contains_opaque(var->type))
         slots = MAX2(slots, var->data.driver_location + glsl_count_vec4_slots(var->type, false, false));
   slots = MAX3(slots, nir->num_uniforms, u->array[u->n - 1].slot + u->array[u->n - 1].slots);
   /* (constant 0 would say the program has none: sgx_compile_options.ubo_base_k) */
   u->k = MAX2(slots - moved, 1) * UMEM_SLOT_WORDS;
   if (u->k + u->n > SGX_MAX_CONST_K || u->bytes > SGX_UMEM_CHUNK_BYTES)
      goto none;
   u->words = rzalloc_size(u, u->bytes);
   u->values = rzalloc_array(u, uint32_t, u->k + u->n);
   if (!u->words || !u->values)
      goto none;
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, umem_rewrite, nir_metadata_control_flow, &m);
   /* (the variables that stay keep saying where they are; the arrays' are past everything) */
   nir_foreach_variable_with_modes (var, nir, nir_var_uniform) {
      unsigned kept;

      if (glsl_contains_opaque(var->type))
         continue;
      var->data.driver_location = umem_array(u, var->data.driver_location, &kept) < 0
                                     ? kept
                                     : DIV_ROUND_UP(u->k + u->n, UMEM_SLOT_WORDS);
   }
   so->umem = u;
   return true;
none:
   ralloc_free(u);
   return false;
}

/* room for bytes in a chunk no render reads any more, but not in chunk keep, which the draw's other program
 * reads (screen lock not held) */
static struct sgx_umem_chunk *
umem_room(struct sgx_context *ctx, unsigned bytes, unsigned keep)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   struct sgx_umem_chunks *c = &ctx->umem;
   const unsigned max = CLAMP(debug_get_option_sgx_umem_chunks(), SGX_UMEM_CHUNKS_MIN, SGX_UMEM_CHUNKS_MAX);
   unsigned oldest;

   if (c->n && c->chunk[c->cur].used + bytes <= SGX_UMEM_CHUNK_BYTES)
      return &c->chunk[c->cur];
   simple_mtx_lock(&screen->lock);
   /* (the chunks after the present one were filled longest ago) */
   for (unsigned i = 1; i <= c->n; i++) {
      const unsigned k = (c->cur + i) % c->n;

      if (k != keep && sgxws_seq_done(ctx->hw, c->chunk[k].seq)) {
         c->cur = k;
         goto taken;
      }
   }
   if (c->n < max &&
       !sgxws_bo_alloc(screen->dev, &c->chunk[c->n].bo, SGXWS_MEM_VERTEX,
                       SGX_UMEM_CHUNK_BYTES + SGX_UNIFORM_MEM_WINDOW_BYTES + SGX_UNIFORM_MEM_PAD_BYTES,
                       SGX_UMEM_CHUNK_ALIGN)) {
      c->cur = c->n++;
      goto taken;
   }
   simple_mtx_unlock(&screen->lock);
   if (c->n < SGX_UMEM_CHUNKS_MIN)
      return NULL;
   /* all of it is read by renders that are not done, perhaps by the one being recorded */
   oldest = (c->cur + 1) % c->n;
   if (oldest == keep)
      oldest = (oldest + 1) % c->n;
   if (sgxws_recording(ctx->hw) && c->chunk[oldest].seq == sgxws_next_seq(ctx->hw))
      sgx_flush_frame(ctx);
   ctx->stats.umem_waits++;
   simple_mtx_lock(&screen->lock);
   if (sgxws_wait_seq(ctx->hw, c->chunk[oldest].seq, SGX_UMEM_WAIT_MS)) {
      simple_mtx_unlock(&screen->lock);
      return NULL;
   }
   c->cur = oldest;
taken:
   simple_mtx_unlock(&screen->lock);
   c->chunk[c->cur].used = 0;
   c->chunk[c->cur].gen++;
   return &c->chunk[c->cur];
}

static const uint32_t *
st_constants(struct sgx_context *ctx, const struct sgx_pipe_shader *so, unsigned *avail)
{
   const mesa_shader_stage stage = so->nir->info.stage;
   const uint32_t *cb = (const uint32_t *)sgx_draw_constants(ctx, stage);

   *avail = cb ? MIN2(ctx->constants[stage].buffer_size / sizeof(uint32_t), SGX_MAX_CONST_K) : 0;
   return cb;
}

const uint32_t *
sgx_umem_values(struct sgx_context *ctx, const struct sgx_pipe_shader *so, unsigned *avail)
{
   if (!so->umem)
      return st_constants(ctx, so, avail);
   *avail = so->umem->k + so->umem->n;
   return so->umem->values;
}

const uint32_t *
sgx_umem_constants(struct sgx_context *ctx, struct sgx_pipe_shader *so, unsigned *avail)
{
   unsigned have;
   const uint32_t *cb = st_constants(ctx, so, &have);
   struct sgx_umem *u = so->umem;

   if (!u) {
      *avail = have;
      return cb;
   }
   *avail = u->k + u->n;
   /* the constants between the arrays, closed up */
   memset(u->values, 0, u->k * sizeof(*u->values));
   for (unsigned k = 0, from = 0, to = 0; k <= u->n; k++) {
      const unsigned end = k < u->n ? u->array[k].slot * UMEM_SLOT_WORDS : have;

      if (from < MIN2(end, have))
         memcpy(u->values + to, cb + from,
                MIN2(MIN2(end, have) - from, u->k - to) * sizeof(*u->values));
      if (k == u->n)
         break;
      to += end - from;
      from = end + u->array[k].slots * UMEM_SLOT_WORDS;
   }
   /* the arrays, copied again if they changed or their copy's memory was taken */
   bool same = u->gen && ctx->umem.chunk[u->chunk].gen == u->gen;

   for (unsigned k = 0; k < u->n; k++) {
      uint32_t *w = u->words + u->array[k].at / sizeof(uint32_t);
      const unsigned from = u->array[k].slot * UMEM_SLOT_WORDS;
      const unsigned n = u->array[k].slots * UMEM_SLOT_WORDS;
      const unsigned got = from < have ? MIN2(n, have - from) : 0;

      if (got && memcmp(w, cb + from, got * sizeof(*w))) {
         memcpy(w, cb + from, got * sizeof(*w));
         same = false;
      }
   }
   if (!same) {
      const unsigned other = ctx->umem.read_by[so->nir->info.stage != MESA_SHADER_FRAGMENT];
      struct sgx_umem_chunk *c = umem_room(ctx, u->bytes, other);

      if (!c) {
         u->gen = 0;
         *avail = 0;
         return NULL;
      }
      memcpy((uint8_t *)c->bo.map + c->used, u->words, u->bytes);
      u->va = c->bo.va + c->used;
      u->chunk = c - ctx->umem.chunk;
      u->gen = c->gen;
      c->used += align(u->bytes, SGX_UMEM_ALIGN_BYTES);
      ctx->stats.umem_copies++;
      ctx->stats.umem_bytes += u->bytes;
   }
   ctx->umem.read_by[so->nir->info.stage == MESA_SHADER_FRAGMENT] = u->chunk;
   ctx->umem.chunk[u->chunk].seq = sgxws_next_seq(ctx->hw);
   for (unsigned k = 0; k < u->n; k++)
      u->values[u->k + k] = u->va + u->array[k].at;
   return u->values;
}

void
sgx_umem_drawn(struct sgx_context *ctx, const struct sgx_pipe_shader *so)
{
   if (so->umem && so->umem->gen)
      ctx->umem.chunk[so->umem->chunk].seq = sgxws_next_seq(ctx->hw);
}

void
sgx_umem_fini(struct sgx_context *ctx)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);

   simple_mtx_lock(&screen->lock);
   for (unsigned k = 0; k < ctx->umem.n; k++)
      sgxws_bo_free(screen->dev, &ctx->umem.chunk[k].bo);
   ctx->umem.n = 0;
   simple_mtx_unlock(&screen->lock);
}
