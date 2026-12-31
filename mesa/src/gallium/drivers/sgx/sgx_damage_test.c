/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * EGL_KHR_partial_update's rectangles as the tiles a render may change
 * (sgx_damage.h), on the CPU alone.
 */
#include <stdio.h>

#include "sgx_damage.h"

#define T_PANEL_W_PX  2048u
#define T_PANEL_H_PX  1536u
#define T_PANEL_TILES_X (T_PANEL_W_PX / SGXWS_TILE_MASK_TILE_PX)
#define T_PANEL_TILES_Y (T_PANEL_H_PX / SGXWS_TILE_MASK_TILE_PX)
#define T_TOO_WIDE_PX (SGXWS_TILE_MASK_ROW_TILES * SGXWS_TILE_MASK_TILE_PX + 1u)

static int failures;

static void
check(const char *what, long got, long want)
{
   if (got != want) {
      printf("FAIL %s: %ld, want %ld\n", what, got, want);
      failures++;
   } else {
      printf("ok   %s\n", what);
   }
}

static unsigned
count(const struct sgxws_tile_mask *m)
{
   unsigned n = 0;

   for (unsigned ty = 0; ty < SGXWS_TILE_MASK_ROWS; ty++)
      for (unsigned tx = 0; tx < SGXWS_TILE_MASK_ROW_TILES; tx++)
         n += sgxws_tile_mask_test(m, tx, ty);
   return n;
}

static struct pipe_box
box(int x, int y, int w, int h)
{
   struct pipe_box b;

   u_box_2d(x, y, w, h, &b);
   return b;
}

int
main(void)
{
   struct sgxws_tile_mask m;
   struct pipe_box r[2];

   /* no rectangles: the region's reset, every tile */
   check("no rectangles: not partial", sgx_damage_tiles(T_PANEL_W_PX, T_PANEL_H_PX, NULL, 0, &m),
         false);
   check("no rectangles: mask empty", count(&m), 0);

   /* the whole buffer, among others: every tile */
   r[0] = box(10, 10, 20, 20);
   r[1] = box(0, 0, T_PANEL_W_PX, T_PANEL_H_PX);
   check("whole buffer: not partial", sgx_damage_tiles(T_PANEL_W_PX, T_PANEL_H_PX, r, 2, &m),
         false);

   /* one pixel at EGL's bottom left is the last row's first tile */
   r[0] = box(0, 0, 1, 1);
   check("bottom-left pixel: partial", sgx_damage_tiles(T_PANEL_W_PX, T_PANEL_H_PX, r, 1, &m),
         true);
   check("bottom-left pixel: one tile", count(&m), 1);
   check("bottom-left pixel: the last row", sgxws_tile_mask_test(&m, 0, T_PANEL_TILES_Y - 1), 1);

   /* an 800x600 window at (624, 468) from the top: EGL y 1536 - 468 - 600 = 468 */
   r[0] = box(624, 468, 800, 600);
   check("window: partial", sgx_damage_tiles(T_PANEL_W_PX, T_PANEL_H_PX, r, 1, &m), true);
   /* x 624..1423: tiles 19..44; y 468..1067: tiles 14..33 */
   check("window: tiles", count(&m), (44 - 19 + 1) * (33 - 14 + 1));
   check("window: first tile", sgxws_tile_mask_test(&m, 19, 14), 1);
   check("window: last tile", sgxws_tile_mask_test(&m, 44, 33), 1);
   check("window: before it", sgxws_tile_mask_test(&m, 18, 14), 0);
   check("window: above it", sgxws_tile_mask_test(&m, 19, 13), 0);

   /* tile-aligned edges stay in their tiles */
   r[0] = box(32, T_PANEL_H_PX - 64, 32, 32);
   sgx_damage_tiles(T_PANEL_W_PX, T_PANEL_H_PX, r, 1, &m);
   check("aligned 32x32: one tile", count(&m), 1);
   check("aligned 32x32: tile (1,1)", sgxws_tile_mask_test(&m, 1, 1), 1);

   /* two rectangles: a cursor and a clock */
   r[0] = box(0, T_PANEL_H_PX - 32, 32, 32);
   r[1] = box(T_PANEL_W_PX - 64, 0, 64, 32);
   check("two rects: partial", sgx_damage_tiles(T_PANEL_W_PX, T_PANEL_H_PX, r, 2, &m), true);
   check("two rects: tiles", count(&m), 3);
   check("two rects: the clock's", sgxws_tile_mask_test(&m, T_PANEL_TILES_X - 1,
                                                         T_PANEL_TILES_Y - 1), 1);

   /* clipped to the buffer; one off it entirely changes nothing */
   r[0] = box(-100, -100, 132, 132);
   r[1] = box(T_PANEL_W_PX + 10, 0, 50, 50);
   check("clipped: partial", sgx_damage_tiles(T_PANEL_W_PX, T_PANEL_H_PX, r, 2, &m), true);
   check("clipped: one tile", count(&m), 1);
   r[0] = box(T_PANEL_W_PX, T_PANEL_H_PX, 10, 10);
   check("off the buffer: partial", sgx_damage_tiles(T_PANEL_W_PX, T_PANEL_H_PX, r, 1, &m),
         true);
   check("off the buffer: nothing", count(&m), 0);

   /* a buffer past the mask takes every tile */
   r[0] = box(0, 0, 1, 1);
   check("too wide: not partial", sgx_damage_tiles(T_TOO_WIDE_PX, T_PANEL_H_PX, r, 1, &m), false);

   if (failures)
      printf("%d failed\n", failures);
   else
      printf("all passed\n");
   return failures ? 1 : 0;
}
