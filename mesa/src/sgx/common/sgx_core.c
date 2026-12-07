/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

#include <stddef.h>

#include "sgx_core.h"

static const struct sgx_core sgx_cores[] = {
   {
      /* Intel CE5300 (revision 1.0.14) and Cedarview (1.0.13) */
      .name = "SGX545",
      .id = 0x0115,
      .rev_min = 0x0001000d,
      .rev_max = 0x0001000e,
      .usse = SGX_USSE1,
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

      .sample_texture_heap_only = true,
      .npot_mip_hangs = true,
   },
   {
      /* SGX530 revision 1.2.5. Only what host-tiled frames use is known
       * (docs/porting/cores/sgx530.md); the rest is the SGX545's or less,
       * and every feature the core isn't known to have is off. */
      .name = "SGX530",
      .id = 0x0112,
      .rev_min = 0x00010205,
      .rev_max = 0x00010205,
      .usse = SGX_USSE1,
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
      .host_tiled = true,
      .sample_texture_heap_only = true,
   },
};

const struct sgx_core *
sgx_core_lookup(uint32_t core_id, uint32_t core_revision)
{
   for (size_t i = 0; i < sizeof(sgx_cores) / sizeof(sgx_cores[0]); i++) {
      const struct sgx_core *c = &sgx_cores[i];

      if (c->id == core_id >> 16 && core_revision >= c->rev_min &&
          core_revision <= c->rev_max)
         return c;
   }
   return NULL;
}
