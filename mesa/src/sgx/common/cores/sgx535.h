/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/* The SGX535's entry in the core table (sgx_core.h says what each field is).
 * Included by sgx_core.c alone. */
#ifndef SGX_CORE_SGX535_H
#define SGX_CORE_SGX535_H

#include <stddef.h>

#include "sgx_core.h"

static const struct sgx_core sgx_core_sgx535 = {
   /* Intel CE4100 (revision 1.2.1), on the SGX530's host-tiled path
    * (docs/porting/cores/sgx535.md, the board runs of 2026-12-25/26).  Its
    * limits, instruction-set properties and texture layouts are the
    * SGX530's [G]: none is measured on this core yet. */
   .name = "SGX535",
   .id = 0x0113,
   .rev_min = 0x00010201,
   .rev_max = 0x00010201,
   .usse = SGX_USSE1,
   .tier = SGX_TIER_EXPERIMENTAL,
   .verified_on = NULL,

   .max_texture_size = 2048,
   .max_cube_levels = 12,
   .samplers = 8,
   .vs_inputs = 16,
   .vs_outputs = 8,
   .fs_inputs = 8,
   .gl_max_temps = 64,
   .temps = 64,
   .pa_regs = 128,
   .sa_regs = 128,
   .coord_sets = 8,
   .max_iters = 8,
   .max_samples = 8,
   .fragcoord_iter = 14,
   .rt_max_width = 2048,
   .rt_max_height = 2048,
   .rt_max_samples = 1,
   .line_width_max = 16,
   .point_size_max = 511,

   .vertex_task_dwords = 128,
   .vertex_task_max = 16,
   .dma_chunk_dwords = 16,

   .pds_samples = true,
   /* mov writes only with mask=1, as on the SGX530 (ISA.md "SGX535 event
    * task"); the two quirks below are the SGX530's, untried here */
   .src0_abs_negates = true,
   .rpt_steps_all = true,

   /* 16x16 tiles, 8-word PDS data, the end-of-tile program as the
    * SGX530's [HW] */
   .host_tiled = true,
   .pbe_bgra_only = true,
   .pbe_rows_only = true,
   /* the sampler's linear rows: 16 and 64 misread widths 39 to 65 [HW] */
   .linear_row_align = 32,
   .pbe_words_545 = true, /* [HW] */
   /* 0x04030001; 0, 1, 3, 4 and 8 stall [HW] */
   .ht_bg_pdstask = 2,
   /* the objects' is unmeasured: the background's [G] */
   .ht_obj_pdstask = 2,
   /* b9 does nothing here: BGRA8888 alone [HW] */
   .ht_pbe_side = 0x004,
   /* all of TILEY, b19 too [HW] */
   .ht_tile_mask = 0x07fff800,
   .ht_one_tile_ends = true,
   /* without them a pixel task's temporaries drop every write [HW] */
   .ht_doutu1_temps = true,
   /* the next level 1/8 early, biased or not (dEQP texture2d_bias) [HW] */
   .ht_lod_down = 1,
   /* T1 0x12 reads 8-bit channels, not F32 (2026-12-30) [HW] */
   .ht_depth_bytes = false,
   .twiddle_square_morton = true,
   .tex_old_layouts = true,

   .sample_texture_heap_only = true,
};

#endif
