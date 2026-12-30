/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/* The SGX544's entry in the core table (sgx_core.h says what each field is).
 * Included by sgx_core.c alone. */
#ifndef SGX_CORE_SGX544_H
#define SGX_CORE_SGX544_H

#include <stddef.h>

#include "sgx_core.h"

static const struct sgx_core sgx_core_sgx544 = {
   /* Allwinner A31's SGX544MP2, revision 1.1.5 (the kernel reads CORE_ID
    * 0x01191201). Frames take the full hardware path: the TA runs the vertex
    * programs, then the 3D (sgx_frame544.c). The core count comes from the
    * kernel. Limits are what has run, not what the core has
    * (docs/porting/cores/sgx544-a31.md). */
   .name = "SGX544",
   .id = 0x0119,                /* [HW] */
   /* 1.1.2 is the OMAP4470's single core (the kernel's num_cores, 1) */
   .rev_min = 0x00010102,
   .rev_max = 0x00010105,       /* [HW] */
   .usse = SGX_USSE2,           /* [HW] */
   .tier = SGX_TIER_EXPERIMENTAL,
   .verified_on = NULL,

   .max_texture_size = 4096,    /* [HW] T1 holds each side less one in 12 bits;
                                 * sampled only: a render target stops at
                                 * rt_max_width */
   .max_cube_levels = 12,       /* [HW] */
   .samplers = 16,              /* the PDS samples one, further units are dependent reads (smp) */
   .vs_inputs = 16,             /* [G] */
   .vs_outputs = 10,            /* position, eight sets and the point size */
   .fs_inputs = 8,              /* [HW] the sets a pixel task iterates (SGXWS_544_ITERS_MAX) */
   .gl_max_temps = 64,          /* the compiler allocates and spills its own */
   .temps = 14,                 /* [HW] */
   .pa_regs = 16,               /* [HW] the window, 4 units of 4 */
   .sa_regs = 0,                /* [HW] no secondary load known */
   .coord_sets = 1,             /* [HW] */
   .max_iters = 1,              /* [HW] */
   .max_samples = 1,            /* [HW] */
   .fragcoord_iter = 14,        /* [D] */
   .rt_max_width = 2048,        /* [HW] 2048 x 2048 targets on both cores */
   .rt_max_height = 2048,
   .rt_max_samples = 1,
   /* no line width field is known on the SGX544: every line is one pixel wide
    * (sgx544-a31.md "Points and lines") */
   .line_width_max = 1,         /* [HW] */
   .usse_pipes = SGX_USSE2_PIPES_DEFAULT, /* [HW] four: g17 reads 0-3 (docs/porting/sgx2-spilling.md) */
   .isa_core = SGX_USSE2_ISA_CORE_DEFAULT, /* sgx2.xml's SGX2_ISA_CORE_SGX544 */
   .point_size_max = 511,       /* [HW] the vertex program clamps the size to 511 */

   .vertex_task_dwords = 128,   /* [G] the SGX545's */
   .vertex_task_max = 16,       /* [G] */
   .dma_chunk_dwords = 16,      /* [G] */

   .pds_samples = true,         /* [HW] DOUTI + DOUTT put the texel in pa */
   /* The shared compile steps the USSE2 backend was written and tested with
    * are the SGX545's (its tests name no core): its color analysis (sop2 and
    * sopwm are the USSE2 blend's too), the efo search of vertex programs, the
    * derivative's samples and exactexp's pass. The USSE1 forms these fields
    * also allow are never emitted for a USSE2 core. */
   .c10 = true,
   .efo_coissue = true,
   .fminmax3 = true,
   .pds_sample_3d = true,
   .deriv_samples = true,
   .vol_lod_no_const = true,
   .exp2_flat_near_one = true,
   /* the TA path */
   .host_tiled = false,
};

#endif
