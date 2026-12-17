/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * The layout of a colour buffer the display scans out (kmsro): the rows a
 * render target has, and which display dumb buffers the GPU can render into
 * or read as they are.  Pure arithmetic, so a unit test checks it
 * (sgx_scanout_test.c).
 */
#ifndef SGX_SCANOUT_H
#define SGX_SCANOUT_H

#include <stdbool.h>
#include <stdint.h>

/* A render target's rows are a multiple of this many pixels (STATE.md
 * section 4: whole tiles) */
#define SGX_SCANOUT_PITCH_ALIGN_PX 32

/* A buffer imported from another device has rows of a multiple of this many
 * bytes (the PBE and the end-of-tile task step by it) */
#define SGX_SCANOUT_STRIDE_ALIGN_BYTES 128

/* The pixels in a render target's row: the width up to whole tiles */
static inline uint32_t
sgx_scanout_pitch_px(uint32_t width_px)
{
   return (width_px + SGX_SCANOUT_PITCH_ALIGN_PX - 1) &
          ~(uint32_t)(SGX_SCANOUT_PITCH_ALIGN_PX - 1);
}

/* The bytes in a render target's row (pixels of pixel_bytes each) */
static inline uint32_t
sgx_scanout_stride_bytes(uint32_t width_px, uint32_t pixel_bytes)
{
   return sgx_scanout_pitch_px(width_px) * pixel_bytes;
}

/* An imported buffer's row: whole of the alignment, and holding the width */
static inline bool
sgx_scanout_import_stride_ok(uint32_t stride_bytes, uint32_t width_px,
                             uint32_t pixel_bytes)
{
   return stride_bytes % SGX_SCANOUT_STRIDE_ALIGN_BYTES == 0 &&
          stride_bytes >= width_px * pixel_bytes;
}

/* A dumb buffer the display made for a width_px render target (its width
 * taken up to whole tiles) is the render target's own layout: the GPU
 * renders into it with its pitch.  A display that rounds the row up further
 * makes one it can't use that way. */
static inline bool
sgx_scanout_dumb_stride_ok(uint32_t display_stride_bytes, uint32_t width_px,
                           uint32_t pixel_bytes)
{
   return display_stride_bytes == sgx_scanout_stride_bytes(width_px, pixel_bytes);
}

#endif
