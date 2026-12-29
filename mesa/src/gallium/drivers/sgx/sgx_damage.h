/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * EGL_KHR_partial_update's damage as the tiles a render may change
 * (sgxws_tile_mask): pipe_screen::set_damage_region hands a window buffer's
 * damage rectangles, bottom-left origin, before the frame's draws; the
 * render then walks only those tiles and the others keep the buffer's
 * contents (the extension leaves what is drawn outside the damage
 * undefined).  Pure, for sgx_damage_test.c.
 */

#ifndef SGX_DAMAGE_H
#define SGX_DAMAGE_H

#include <stdbool.h>
#include <string.h>

#include "pipe/p_state.h"
#include "sgxws.h"

/*
 * The damage of a w x h buffer from n rectangles (EGL's: origin at the
 * bottom left): into *mask in the buffer's memory order (top row first).
 * False when every tile may change: no rectangles (the region reset), one
 * covering the whole buffer, or a buffer past the mask; *mask is then
 * cleared.  True with an empty mask when the rectangles miss the buffer.
 */
static inline bool
sgx_damage_tiles(unsigned w, unsigned h, const struct pipe_box *rects, unsigned n,
                 struct sgxws_tile_mask *mask)
{
   memset(mask, 0, sizeof(*mask));
   if (!n || !w || !h || w > SGXWS_TILE_MASK_ROW_TILES * SGXWS_TILE_MASK_TILE_PX ||
       h > SGXWS_TILE_MASK_ROWS * SGXWS_TILE_MASK_TILE_PX)
      return false;
   for (unsigned i = 0; i < n; i++) {
      const struct pipe_box *r = &rects[i];
      int64_t x0 = r->x, x1 = (int64_t)r->x + r->width;
      /* bottom-left origin to the buffer's rows */
      int64_t y0 = (int64_t)h - ((int64_t)r->y + r->height), y1 = (int64_t)h - r->y;

      if (x0 <= 0 && y0 <= 0 && x1 >= (int64_t)w && y1 >= (int64_t)h) {
         memset(mask, 0, sizeof(*mask));
         return false;
      }
      x0 = x0 < 0 ? 0 : x0;
      y0 = y0 < 0 ? 0 : y0;
      x1 = x1 > (int64_t)w ? (int64_t)w : x1;
      y1 = y1 > (int64_t)h ? (int64_t)h : y1;
      if (x0 < x1 && y0 < y1)
         sgxws_tile_mask_add_rect(mask, (uint32_t)x0, (uint32_t)y0, (uint32_t)x1,
                                  (uint32_t)y1);
   }
   return true;
}

#endif
