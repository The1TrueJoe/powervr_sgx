/* SPDX-License-Identifier: MIT */

/* SGX531, single-phase USSE1. See docs/porting/cores/sgx531.md,
 * "Native render jobs" and "Bringing the same stream to Mesa". */

#include <errno.h>
#include <string.h>

#include "util/u_math.h"
#include "sgx_frame.h"
#include "sgx_frame531.h"

/* DOUTU for a vertex task. The address inside the window counts bytes. */
static uint32_t
vertex_task(const struct sgxws_ctx *c, uint32_t va)
{
   const struct sgxws_dev *d = c->dev;
   uint32_t off = va - d->heap_base[SGX_HEAP_VTXSHADER];
   unsigned shift = d->usse_window_log2;

   return ((off & ((1u << shift) - 1)) << 4) |
          ((off >> shift) + d->usse_base_index[1]);
}

int
sgx531_init(struct sgxws_ctx *c, struct sgx531_programs *progs)
{
   static const uint32_t nop[] = {0, 0xf8040140};
   static const uint32_t close[] = {
      0xa0000000, 0x28a11001, /* mov o0, pa0 [skipinv rcnt rpt=2] */
      0xa0200100, 0xfb2f4000  /* emit.t1 o0, #2, #0 [end f3_20] */
   };
   c->empty_v = sgxws_usse_upload(c, true, nop, 1, NULL, 0);
   c->state_emit[2] = sgxws_usse_upload(c, true, close, 2, NULL, 0);
   if (!c->empty_v || !c->state_emit[2])
      return -ENOMEM;

   for (unsigned n = 12; n <= 13; n++) {
      uint32_t state[] = {
         0xa0000000, 0x28210001 | (n - 1) << 12, /* mov o0, pa0 [rcnt rpt=n] */
         0xa0200000 | n << 7, 0xfb2f4000 /* emit.t1 o0, #n, #0 [end f3_20] */
      };
      c->state_emit[n] = sgxws_usse_upload(c, true, state, 2, NULL, 0);
      if (!c->state_emit[n])
         return -ENOMEM;
   }

   /* Window coordinates and interpolants are already in output order. */
   for (unsigned n = 4; n <= SGX531_MAX_OUTPUTS; n += 2) {
      uint32_t code[6];
      unsigned i = 0;

      code[i++] = 0xa0000000;
      code[i++] = 0x28210001 | (MIN2(n, 16) - 1) << 12;
      if (n > 16) {
         code[i++] = 0xa2000800; /* mov o16, pa16 [rcnt] */
         code[i++] = 0x28210001 | (n - 17) << 12;
      }
      code[i++] = 0xa0200000; /* emit.t1 r0, #0, #0 [end f12 f3_20] */
      code[i++] = 0xfb275000;
      progs->passthrough[n] = sgxws_usse_upload(c, true, code, i / 2, NULL, 0);
      if (!progs->passthrough[n])
         return -ENOMEM;
   }

   uint32_t *idx;
   c->idx_count = 65535;
   c->idx = sgxws_frame_alloc(c, SGXWS_FRAME_GEN,
                              align(c->idx_count / 3 * 8, 16), 16, &idx);
   if (!c->idx)
      return -ENOSPC;
   /* Three 16-bit indices and one padding halfword per packet. */
   for (unsigned i = 0; i < c->idx_count; i += 3) {
      *idx++ = i | (i + 1) << 16;
      *idx++ = i + 2;
   }
   return 0;
}

/* Return the VDM address, in 16-byte units relative to PDS_EXEC_BASE.
 * A row holds DS0[2i], DS0[2i+1], DS1[2i], DS1[2i+1]. */
static uint32_t
put_pds(struct sgxws_ctx *c, const uint32_t *data, unsigned words)
{
   uint32_t *p;
   uint32_t va = sgxws_frame_alloc(c, SGXWS_FRAME_PDS_VTX, 4 * words, 64, &p);

   if (!va)
      return 0;
   memcpy(p, data, 4 * words);
   return (va - c->dev->heap_base[SGX_HEAP_PDSPIXEL]) >> 4;
}

#define HALT 0xaf000000u

static int
emit_draw(struct sgxws_ctx *c, const struct sgx531_programs *progs,
          struct sgx531_batch *b)
{
   if (!b->count)
      return 0;
   unsigned n = b->n_state, outputs = b->outputs;
   /* A 30-index packet stopped the VDM at the first mesh draw.
    * Share the state and vertex program, and issue one packet per triangle. */
   unsigned packets = b->count / 3;
   uint32_t *state, *vdm;
   uint32_t va = sgxws_frame_alloc(c, SGXWS_FRAME_GEN, 4 * n, 16, &state);
   if (!va || !sgxws_frame_alloc(c, SGXWS_FRAME_VDM, 8 + packets * 24, 4, &vdm))
      return -ENOSPC;
   memcpy(state, b->state, 4 * n);
   const uint32_t update[] = {
      [0] = va,
      [1] = (n - 1) << 21 | (n - 1),
      [4] = vertex_task(c, c->state_emit[n]) | 0x00200000,
      [8] = 0x07000203, /* DOUTD */
      [9] = 0x07040305, /* DOUTU */
      [10] = HALT,
   };
   uint32_t vb = b->base + 4 * b->first;
   unsigned rows = outputs > 16 ? 3 : 2;
   uint32_t fetch[3 * 4 + 5] = {
      [0] = vb,
      [1] = MIN2(outputs, 16) - 1,
      [2] = 4 * outputs,
      [4] = vertex_task(c, progs->passthrough[outputs]),
   };
   if (rows == 3) {
      /* First sixteen words go to pa0..15, then the rest to pa16. */
      fetch[8] = vb + 64;
      fetch[9] = 16 << 8 | (outputs - 17);
   }
   unsigned at = rows * 4;
   fetch[at++] = 0x67800070; /* mul16 ds1[48], in0, ds1[0] */
   fetch[at++] = 0x2f030343; /* DOUTD with ds1[48] added to the address */
   if (rows == 3)
      fetch[at++] = 0x2f0b0343; /* second burst to pa16 */
   fetch[at++] = 0x03040385;    /* DOUTU */
   fetch[at++] = HALT;

   uint32_t up = put_pds(c, update, ARRAY_SIZE(update));
   uint32_t vs = put_pds(c, fetch, at);
   if (!up || !vs)
      return -ENOSPC;

   unsigned groups = DIV_ROUND_UP(outputs, 4);
   vdm[0] = 0x40000000 | up;
   vdm[1] = 0x0a022200 | DIV_ROUND_UP(n, 4);
   vdm += 2;
   for (unsigned i = 0; i < packets; i++, vdm += 6) {
      vdm[0] = 0x81c00003;
      vdm[1] = c->idx + 8 * i;
      vdm[2] = 0x70000000;
      vdm[3] = 0x003fffff;
      vdm[4] = vs;
      vdm[5] = groups << 25 | 3 << 23 | MAX2(groups, 2) << 7 | rows;
   }
   b->draws += packets;
   b->count = 0;
   return 0;
}

int
sgx531_triangle(struct sgxws_ctx *c, const struct sgx531_programs *progs,
                struct sgx531_batch *b, const uint32_t pds[3],
                const struct sgxws_ht_isp *isp, const uint16_t win[4],
                const uint32_t xy[3], const float z[3], const float rhw[3],
                const uint32_t *argb, unsigned pairs, const float *sets)
{
   bool stencil = isp->a & (1u << 8);
   unsigned outputs = 4 + (argb ? 4 : 0) + 2 * pairs;
   unsigned n = 0;
   uint32_t state[13];
   if (pairs > SGXWS_HT_MAX_SETS || outputs > SGX531_MAX_OUTPUTS)
      return -E2BIG;
   if (b->used > b->capacity || 3 * outputs > b->capacity - b->used)
      return -ENOSPC;
   if (pairs && !sets)
      return -EINVAL;

   state[n++] = stencil ? 0xd4c7 : 0xd4c3;
   state[n++] = isp->a;
   state[n++] = isp->b;
   if (stencil)
      state[n++] = isp->c;
   state[n++] = pds[0];
   state[n++] = pds[1];
   state[n++] = pds[2];
   state[n++] = 0x80000000u | (uint32_t)win[0] << 16 | win[2];
   state[n++] = (uint32_t)win[1] << 16 | win[3];
   state[n++] = outputs << 24 | (argb ? 0x1800 : 0x1000);
   state[n++] = 0x10000;
   state[n++] = ((1u << (3 * pairs)) - 1) / 7; /* one bit per XY set */
   state[n++] = 0;                             /* full precision */

   if (b->n_state != n || b->count == c->idx_count ||
       memcmp(state, b->state, 4 * n)) {
      int e = emit_draw(c, progs, b);
      if (e)
         return e;
      memcpy(b->state, state, 4 * n);
      b->n_state = n;
      b->outputs = outputs;
      b->first = b->used;
   }
   uint32_t *p = b->vertices + b->used;
   for (unsigned i = 0; i < 3; i++) {
      *p++ = fui(((int)(xy[i] >> 16) - 0x4000) / 16.0f);
      *p++ = fui(((int)(xy[i] & 0xffff) - 0x4000) / 16.0f);
      *p++ = fui(z[i]);
      *p++ = fui(rhw[i]);
      if (argb) {
         *p++ = fui(((argb[i] >> 16) & 255) / 255.0f);
         *p++ = fui(((argb[i] >> 8) & 255) / 255.0f);
         *p++ = fui((argb[i] & 255) / 255.0f);
         *p++ = fui((argb[i] >> 24) / 255.0f);
      }
      for (unsigned j = 0; j < 2 * pairs; j++)
         *p++ = fui(*sets++);
   }
   b->used += 3 * outputs;
   b->count += 3;
   b->triangles++;
   return 0;
}

int
sgx531_end(struct sgxws_ctx *c, const struct sgx531_programs *progs,
           struct sgx531_batch *b)
{
   int e = emit_draw(c, progs, b);
   if (e)
      return e;

   uint32_t *end;
   if (!sgxws_frame_alloc(c, SGXWS_FRAME_VDM, 7 * 4, 4, &end))
      return -ENOSPC;
   const uint32_t empty[] = {
      [0] = vertex_task(c, c->empty_v),
      [4] = 0x07000345, /* DOUTU */
      [5] = HALT,
   };
   uint32_t va = put_pds(c, empty, ARRAY_SIZE(empty));
   if (!va)
      return -ENOSPC;
   end[0] = 0x40000000 | va;
   end[1] = 0x0400e100;
   uint32_t extent = ((c->rt->w - 1) >> 4) << 16 | ((c->rt->h - 1) >> 4);
   for (unsigned i = 0; i < 2; i++) {
      const uint32_t close[] = {
         [0] = vertex_task(c, c->state_emit[2]),
         [4] = i ? 0x2000 : 0x800,
         [8] = i ? extent : 0,
         [9] = 0x100,
         [12] = 0x07040206, /* DOUTA */
         [13] = 0x07080206, /* DOUTA */
         [14] = 0x07000305, /* DOUTU */
         [15] = HALT,
      };
      va = put_pds(c, close, ARRAY_SIZE(close));
      if (!va)
         return -ENOSPC;
      end[2 + 2 * i] = (i ? 0x60000000 : 0x40000000) | va;
      end[3 + 2 * i] = i ? 0x0e022201 : 0x0e024201;
   }
   end[6] = 0xc0000000;
   if (c->dev->verbose)
      mesa_logi(
         "sgx: SGX531 TA %ux%u, %u triangles, %u draws, VDM %#x, vertices %#x",
         c->rt->w, c->rt->h, b->triangles, b->draws, c->vdm_start, b->base);
   return 0;
}
