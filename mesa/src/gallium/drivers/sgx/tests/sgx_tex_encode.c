/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * The device bytes sgx_tex_encode_box writes for 32-bit texels in a twiddled
 * level, against a reference built here from the layout alone (tiles of
 * min(w, h, 16) square, Morton order inside with y in bit 0; the tiles row
 * by row, or in Morton order on a host-tiled core), for whole levels and
 * partial boxes, so the block-wise tile path stays byte-identical to the
 * per-texel one.
 */
#include "gallium/drivers/sgx/sgx_context.h"
#include "gallium/drivers/sgx/sgx_resource.h"
#include "gallium/drivers/sgx/sgx_screen.h"
#include "gallium/drivers/sgx/sgx_texture.h"
#include "pipe/p_state.h"
#include "sgx_core.h"
#include "util/format/u_format.h"
#include "util/macros.h"
#include "util/u_math.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct sgx_screen screen;
static struct sgx_core core;
static int fails;

static uint32_t
morton(unsigned x, unsigned y, unsigned bits)
{
   uint32_t m = 0;

   for (unsigned b = 0; b < bits; b++)
      m |= (y >> b & 1) << (2 * b) | (x >> b & 1) << (2 * b + 1);
   return m;
}

static size_t
ref_index(unsigned w, unsigned h, unsigned x, unsigned y)
{
   unsigned n = MIN3(util_logbase2(w), util_logbase2(h), 4), t = 1u << n;
   unsigned tx = x >> n, ty = y >> n;
   size_t tile;

   if (!core.host_tiled) {
      tile = (size_t)ty * (w >> n) + tx;
   } else {
      unsigned q = util_logbase2(MIN2(w, h)) - n;

      tile = (((size_t)(ty >> q) * (w >> n >> q) + (tx >> q)) << 2 * q) +
             morton(tx, ty, q);
   }
   return tile * t * t + morton(x & (t - 1), y & (t - 1), n);
}

static uint32_t
ref_texel(const struct pipe_resource *r, uint32_t v)
{
   if (r->format == PIPE_FORMAT_R8G8B8X8_UNORM)
      v |= 0xff000000u;
   if (r->format == PIPE_FORMAT_R8G8B8A8_SNORM)
      v ^= 0x80808080u;
   if (sgx_tex_rb_swap(r))
      v = (v & 0xff00ff00u) | (v >> 16 & 0xffu) | (v & 0xffu) << 16;
   return v;
}

static void
check(bool host_tiled, enum pipe_format format, unsigned w, unsigned h,
      unsigned x0, unsigned y0, unsigned x1, unsigned y1)
{
   struct sgx_resource *res = calloc(1, sizeof(*res));
   struct pipe_resource *r = &res->base;
   uint32_t *src, *dev;
   size_t size;
   unsigned bad = 0;

   memset(&core, 0, sizeof(core));
   core.host_tiled = host_tiled;
   screen.core = &core;
   r->screen = &screen.base;
   r->target = PIPE_TEXTURE_2D;
   r->format = format;
   r->width0 = w;
   r->height0 = h;
   r->depth0 = 1;
   r->array_size = 1;
   r->bind = PIPE_BIND_SAMPLER_VIEW;
   res->texture = true;
   if (!sgx_tex_twiddled(r, w, h)) {
      fprintf(stderr, "FAIL %ux%u isn't twiddled\n", w, h);
      fails++;
      free(res);
      return;
   }
   size = sgx_tex_size(r);
   src = malloc((size_t)w * h * 4);
   dev = malloc(size);
   for (size_t i = 0; i < (size_t)w * h; i++)
      src[i] = (uint32_t)(i * 2654435761u) ^ (uint32_t)(i >> 7);
   memset(dev, 0x5a, size);
   res->data = src;
   res->bo.map = dev;
   sgx_tex_encode_box(res, 0, 0, x0, y0, x1, y1);

   for (unsigned y = 0; y < h; y++)
      for (unsigned x = 0; x < w; x++) {
         bool in = x >= x0 && x < x1 && y >= y0 && y < y1;
         uint32_t want = in ? ref_texel(r, src[(size_t)y * w + x]) : 0x5a5a5a5au;
         uint32_t got = dev[ref_index(w, h, x, y)];

         if (got != want && bad++ < 4)
            fprintf(stderr,
                    "FAIL %s %ux%u box %u,%u-%u,%u%s: texel %u,%u 0x%08x, want 0x%08x\n",
                    util_format_short_name(format), w, h, x0, y0, x1, y1,
                    host_tiled ? " host-tiled" : "", x, y, got, want);
      }
   fails += bad != 0;
   free(src);
   free(dev);
   free(res);
}

int
main(void)
{
   static const enum pipe_format formats[] = {
      PIPE_FORMAT_R8G8B8A8_UNORM, PIPE_FORMAT_B8G8R8A8_UNORM,
      PIPE_FORMAT_R8G8B8X8_UNORM, PIPE_FORMAT_R8G8B8A8_SNORM,
   };
   static const unsigned sizes[][2] = {
      {1024, 1024}, {256, 16}, {16, 256}, {64, 32}, {32, 64}, {16, 16}, {8, 8},
   };

   for (unsigned ht = 0; ht < 2; ht++)
      for (unsigned f = 0; f < ARRAY_SIZE(formats); f++)
         for (unsigned s = 0; s < ARRAY_SIZE(sizes); s++) {
            unsigned w = sizes[s][0], h = sizes[s][1];

            check(ht, formats[f], w, h, 0, 0, w, h);
            check(ht, formats[f], w, h, 3, 5, w - 3, h - 2);
            check(ht, formats[f], w, h, 0, 0, MIN2(w, 32), MIN2(h, 16));
            if (w >= 48 && h >= 32)
               check(ht, formats[f], w, h, 16, 16, 48, 32);
         }

   if (fails)
      fprintf(stderr, "%d case(s) failed\n", fails);
   else
      printf("sgx_tex_encode: all cases passed\n");
   return fails != 0;
}
