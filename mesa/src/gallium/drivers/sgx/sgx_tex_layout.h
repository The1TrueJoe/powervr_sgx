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
sgx_tex_word_strided(bool cube, bool chain, bool volume, bool host_tiled)
{
   /* A cube's faces live face_stride() bytes apart; a strided T1 has no
    * face offset, so a depth cube (the word32 format with no chain the
    * sampler can walk) must keep layout 2.  A host-tiled core keeps the
    * old words, bit for bit, including for cubes. */
   return !chain && !volume && (!cube || host_tiled);
}

/* A full power-of-two chain of a depth texture is twiddled F32 (format
 * 0x12) on the SGX545, now also for a cube: the sampler walks the chain
 * and its faces on the same grid.  Host-tiled cores keep the old rows. */
static inline bool
sgx_tex_depth_chain(enum pipe_texture_target target, bool full_chain,
                    bool twiddled, bool host_tiled)
{
   return !host_tiled && full_chain && twiddled &&
          (target == PIPE_TEXTURE_2D || target == PIPE_TEXTURE_2D_ARRAY ||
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
