/*
 * Copyright © 2026 servidorjarvis1-svg
 * SPDX-License-Identifier: MIT
 */

/*
 * The decision that sends a 32-bit-word texture through strided rows
 * instead of its own T1 layout, shared by sgx_texture.c and the native
 * test (mesa/tests/sgx_depth_cube_layout.c).
 */
#ifndef SGX_TEX_LAYOUT_H
#define SGX_TEX_LAYOUT_H

#include <stdbool.h>
#include "pipe/p_defines.h"

static inline bool
sgx_tex_word_strided(bool cube, bool chain, bool volume, bool old_layouts)
{
   /* A cube's faces live face_stride() bytes apart; a strided T1 has no
    * face offset, so a depth cube (the word32 format with no chain the
    * sampler can walk) must keep layout 2.  A core on the old layouts
    * (tex_old_layouts) keeps the old words, bit for bit, including for
    * cubes. */
   return !chain && !volume && (!cube || old_layouts);
}

/* A full power-of-two chain of a depth texture is twiddled F32 (format
 * 0x12) on the SGX545, now also for a cube: the sampler walks the chain
 * and its faces on the same grid.  A 1D one is a 2D one a texel high: its
 * rows would read the base level at every LOD.  A cube always: its words
 * keep the cube layout (sgx_tex_word_strided), which the sampler reads
 * twiddled, so the rows of one level or a short chain read in Morton order
 * (dEQP-GLES3 texture.format.sized.cube.depth*_pot, one 64x64 level).
 * Cores on the old layouts (tex_old_layouts) keep the old rows. */
static inline bool
sgx_tex_depth_chain(enum pipe_texture_target target, bool full_chain,
                    bool twiddled, bool old_layouts)
{
   return !old_layouts && (full_chain || target == PIPE_TEXTURE_CUBE) &&
          twiddled &&
          (target == PIPE_TEXTURE_1D || target == PIPE_TEXTURE_1D_ARRAY ||
           target == PIPE_TEXTURE_2D || target == PIPE_TEXTURE_2D_ARRAY ||
           target == PIPE_TEXTURE_CUBE);
}

/* The levels count as that chain: all of them down to 1x1, or a cube's base
 * level alone, which has no other form its faces read as (no strided cube:
 * sgx_tex_word_strided) */
static inline bool
sgx_tex_depth_full_chain(enum pipe_texture_target target, unsigned last_level,
                         unsigned top_level)
{
   return last_level ? last_level == top_level : target == PIPE_TEXTURE_CUBE;
}

#endif /* SGX_TEX_LAYOUT_H */
