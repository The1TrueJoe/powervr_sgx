/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/* The SGX531's entry in the core table (sgx_core.h says what each field is).
 * Included by sgx_core.c alone. */
#ifndef SGX_CORE_SGX531_H
#define SGX_CORE_SGX531_H

#include <stddef.h>

#include "sgx_core.h"

static const struct sgx_core sgx_core_sgx531 = {
   /* MediaTek MT8377, on the SGX530's host-tiled path
    * (docs/porting/cores/sgx531.md).  Its limits, instruction-set
    * properties and texture layouts are the SGX530's [G] unless marked. */
   .name = "SGX531",
   .id = 0x0116,
   .rev_min = 0x00010100,
   .rev_max = 0x00010100,
   .usse = SGX_USSE1,
   .tier = SGX_TIER_BRINGUP,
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
   /* not tried yet, so off: deriv_samples, exp2_flat_near_one */
   .src0_abs_negates = true,
   .rpt_steps_all = true,

   /* 16x16 tiles, the end-of-tile program and the PBE words as the
    * SGX530's [HW]; the PDS data as the SGX545's [HW] */
   .host_tiled = true,
   .zls_negative = true,
   .pds_interleave_2dwords = true,
   .pbe_bgra_only = true,
   .pbe_rows_only = true,
   .ht_bg_pdstask = 8,   /* [HW] */
   .ht_obj_ctl = 0x00030000, /* [HW] b15 prevents the secondary load */
   .ht_obj_pdstask = 16, /* [HW] */
   .ht_pbe_side = 0x204, /* [HW] */
   /* all of TILEY, b19 too [HW] */
   .ht_tile_mask = 0x07fff800,
   /* the count in DOUTU words 1 and 2, as the SGX535 [HW] */
   .ht_doutu1_temps = true,
   .ht_exact_temps = true, /* [HW] */
   .ht_lod_bias = 31, /* an explicit LOD gains 1/8 [HW] */
   .twiddle_square_morton = true,
   .tex_old_layouts = true,

   .sample_texture_heap_only = true,
};

#endif
