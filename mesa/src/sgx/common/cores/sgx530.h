/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/* The SGX530's entry in the core table (sgx_core.h says what each field is).
 * Included by sgx_core.c alone. */
#ifndef SGX_CORE_SGX530_H
#define SGX_CORE_SGX530_H

#include <stddef.h>

#include "sgx_core.h"

static const struct sgx_core sgx_core_sgx530 = {
   /* SGX530 revision 1.2.5. Only what host-tiled frames use is known
    * (docs/porting/cores/sgx530.md); the rest is the SGX545's or less,
    * and every feature the core isn't known to have is off. */
   .name = "SGX530",
   .id = 0x0112,
   .rev_min = 0x00010205,
   .rev_max = 0x00010205,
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
   /* not tried yet, so off: deriv_samples, exp2_flat_near_one */
   .src0_abs_negates = true,
   .rpt_steps_all = true,
   .host_tiled = true,
   .pbe_bgra_only = true,
   .pbe_rows_only = true,
   .ht_bg_pdstask = 8,   /* [HW] */
   .ht_obj_ctl = 0x00038000,
   .ht_obj_pdstask = 16, /* [HW] (0x20038000 with b15) */
   .ht_ta_obj_pdstask = 2, /* [C] the TA route: 16 with b15 faults at 0 (2027-01-02) */
   .ht_pbe_side = 0x204, /* always (b9), BGRA8888 (b2) */
   .ht_tile_mask = 0x07f7f800,
   .twiddle_square_morton = true,
   .tex_old_layouts = true,

   .sample_texture_heap_only = true,
};

#endif
