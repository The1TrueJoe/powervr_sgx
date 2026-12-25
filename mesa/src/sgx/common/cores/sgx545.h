/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/* The SGX545's entry in the core table (sgx_core.h says what each field is).
 * Included by sgx_core.c alone. */
#ifndef SGX_CORE_SGX545_H
#define SGX_CORE_SGX545_H

#include <stddef.h>

#include "sgx_core.h"

static const struct sgx_core sgx_core_sgx545 = {
   /* Intel CE5300 (revision 1.0.14) and Cedarview (1.0.13) */
   .name = "SGX545",
   .id = 0x0115,
   .rev_min = 0x0001000d,
   .rev_max = 0x0001000e,
   .usse = SGX_USSE1,
   .tier = SGX_TIER_SUPPORTED,
   .verified_on = "Intel CE5300, Intel Cedarview (N2600)",

   .max_texture_size = 2048,
   .max_cube_levels = 12,
   /* fragment units: each sample brings its own state words, so the
    * count is the SA left for them (ISA.md "Texture units"); 16 as
    * Direct3D 9, whose ports bind them without asking */
   .samplers = 16,
   .vs_inputs = 16,
   .vs_outputs = 11,
   .fs_inputs = 10,
   .gl_max_temps = 64,
   .temps = 124,
   .pa_regs = 128,
   .sa_regs = 128,
   .coord_sets = 10,
   .max_iters = 16,
   .max_samples = 16,
   .fragcoord_iter = 14,
   .rt_max_width = 2048,
   .rt_max_height = 2048,
   .rt_max_samples = 1,
   /* ISPB b8-15 is width * 16 truncated at 0xff (docs/STATE.md, "Lines and
    * points"), so 15.9375 is the largest width the field takes and a
    * 15.9375-wide line rasterizes 15 pixels across (mesa/tests/
    * sgx_linewidth: width 16 -> 15 columns, 15 -> 15): the range stops at
    * the widest one that comes out as it says */
   .line_width_max = 15,
   .point_size_max = 511,

   .vertex_task_dwords = 128,
   .vertex_task_max = 16,
   .dma_chunk_dwords = 16,

   .f16 = true,
   .c10 = true,
   .efo_coissue = true,
   .idx_regs = true,
   .ld_const_mem = true,
   .pds_samples = true,
   .f16_sample_return = true,

   .fsin = true,
   .fsqrt = true,
   .fminmax3 = true,
   .fdual = true,
   .pds_sample_3d = true,
   .deriv_samples = true,
   .vol_lod_no_const = true,
   .exp2_flat_near_one = true,

   .zls_morton = true,
   .tex_shadow_compare = true,

   .sample_texture_heap_only = true,
   .npot_mip_hangs = true,
};

#endif
