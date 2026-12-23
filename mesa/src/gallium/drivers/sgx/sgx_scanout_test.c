/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_scanout.h's row arithmetic: the tablet's 2048x1536 mode, widths that
 * aren't whole tiles, and display dumb buffers whose rows are the render
 * target's or rounded further.
 */
#include <stdio.h>
#include <stdint.h>

#include "sgx_scanout.h"

#define PIXEL_BYTES_BGRA8888 4

/* the tablet's mode and widths around a tile */
#define MODE_WIDTH_PX 2048
#define ODD_WIDTH_PX 1000
#define TILE_PX SGX_SCANOUT_PITCH_ALIGN_PX

static int failures;

static void
check(const char *what, uint64_t got, uint64_t want)
{
   if (got != want) {
      printf("FAIL %s: got %llu, want %llu\n", what, (unsigned long long)got,
             (unsigned long long)want);
      failures++;
   }
}

int
main(void)
{
   check("pitch of the mode", sgx_scanout_pitch_px(MODE_WIDTH_PX), MODE_WIDTH_PX);
   check("pitch of one pixel", sgx_scanout_pitch_px(1), TILE_PX);
   check("pitch of one tile", sgx_scanout_pitch_px(TILE_PX), TILE_PX);
   check("pitch of a tile and one", sgx_scanout_pitch_px(TILE_PX + 1), 2 * TILE_PX);
   check("pitch of an odd width", sgx_scanout_pitch_px(ODD_WIDTH_PX), 1024);
   check("stride of the mode",
         sgx_scanout_stride_bytes(MODE_WIDTH_PX, PIXEL_BYTES_BGRA8888), 8192);
   check("stride of an odd width",
         sgx_scanout_stride_bytes(ODD_WIDTH_PX, PIXEL_BYTES_BGRA8888), 4096);
   /* every render target's stride is an importable one */
   for (uint32_t w = 1; w <= MODE_WIDTH_PX; w++)
      if (!sgx_scanout_import_stride_ok(
             sgx_scanout_stride_bytes(w, PIXEL_BYTES_BGRA8888), w,
             PIXEL_BYTES_BGRA8888)) {
         printf("FAIL width %u: its own stride is not importable\n", w);
         failures++;
         break;
      }

   check("import: the mode's row",
         sgx_scanout_import_stride_ok(8192, MODE_WIDTH_PX, PIXEL_BYTES_BGRA8888), 1);
   check("import: a wider row",
         sgx_scanout_import_stride_ok(8192 + SGX_SCANOUT_STRIDE_ALIGN_BYTES,
                                      MODE_WIDTH_PX, PIXEL_BYTES_BGRA8888), 1);
   check("import: a row of 4 bytes less than the mode's",
         sgx_scanout_import_stride_ok(8192 - 4, MODE_WIDTH_PX, PIXEL_BYTES_BGRA8888), 0);
   check("import: a row short of the width",
         sgx_scanout_import_stride_ok(4096, MODE_WIDTH_PX, PIXEL_BYTES_BGRA8888), 0);
   check("import: a row off the alignment",
         sgx_scanout_import_stride_ok(8192 + 64, MODE_WIDTH_PX, PIXEL_BYTES_BGRA8888), 0);

   check("dumb: the mode's row",
         sgx_scanout_dumb_stride_ok(8192, MODE_WIDTH_PX, PIXEL_BYTES_BGRA8888), 1);
   /* a display rounding an odd width's row to its own bytes, not ours: the
    * width is taken up to whole tiles first, so it gets the same row */
   check("dumb: the odd width's row",
         sgx_scanout_dumb_stride_ok(4096, ODD_WIDTH_PX, PIXEL_BYTES_BGRA8888), 1);
   check("dumb: the odd width's row unrounded",
         sgx_scanout_dumb_stride_ok(4000, ODD_WIDTH_PX, PIXEL_BYTES_BGRA8888), 0);
   check("dumb: a row rounded up to 256 bytes at 1056 px",
         sgx_scanout_dumb_stride_ok(4352, 1056, PIXEL_BYTES_BGRA8888), 0);

   printf(failures ? "sgx_scanout: %d failures\n" : "sgx_scanout: ok\n", failures);
   return failures != 0;
}
