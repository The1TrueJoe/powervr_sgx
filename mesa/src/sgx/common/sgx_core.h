/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * What a core is: one entry per SGX core, found by the kernel's core id and
 * revision, each in a file of its own (cores/<core>.h).  Everything the
 * driver, the winsys and the compiler need to know about a core and the
 * kernel doesn't report lives here, so adding a core is adding an entry
 * (docs/porting/mesa.md, docs/MESA-LAYOUT.md).  No code tests a core's id.
 *
 * The state words (csbgen) and the instruction sets (isaspec, PDS) are per
 * family, not here: a core of another family needs its own descriptions.
 *
 * Each field says how its value is known: [HW] measured on hardware with the
 * open stack, [D] from the vendor driver's behavior (captures, its limits),
 * [G] a guess that works.
 */
#ifndef SGX_CORE_H
#define SGX_CORE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* the USSE generation: its instruction set and register files */
enum sgx_usse {
   SGX_USSE1 = 1, /* SGX520-545 */
   SGX_USSE2 = 2, /* SGX543, 544, 554 */
};

/* docs/CORES.md's tiers: the winsys refuses a bring-up core unless
 * SGX_DEBUG=bringup, and says once that an experimental one is */
enum sgx_tier {
   SGX_TIER_SUPPORTED,
   SGX_TIER_EXPERIMENTAL,
   SGX_TIER_BRINGUP,
};

struct sgx_core {
   const char *name; /* "SGX545" */
   uint16_t id;      /* EUR_CR_CORE_ID bits 16-31 */
   /* revisions (EUR_CR_CORE_REVISION, major << 16 | minor << 8 | maint) */
   uint32_t rev_min, rev_max;
   enum sgx_usse usse;
   enum sgx_tier tier;
   /* where it has run: the machines whose dEQP-GLES2 mustpass and desktop
    * sessions accepted this entry (docs/porting/mesa.md) */
   const char *verified_on;

   /* ---- limits ---- */
   unsigned max_texture_size; /* texels a side, 2-D and cube [D] */
   unsigned max_cube_levels;  /* [D] */
   unsigned samplers;         /* texture units [D] */
   unsigned vs_inputs;        /* vertex attribute vec4 slots [HW] */
   unsigned vs_outputs;       /* vec4 outputs: position + coordinate sets */
   unsigned fs_inputs;        /* vec4 varyings */
   unsigned gl_max_temps;     /* GL's temporary limit (not the register file) */
   unsigned temps;            /* USSE temporaries r0.. (compiler) [HW] */
   unsigned pa_regs, sa_regs; /* primary, secondary attribute registers [HW] */
   unsigned coord_sets;       /* TSP texture coordinate sets of 4 [HW] */
   unsigned max_iters;        /* PDS iterations of a pixel program [D] */
   unsigned max_samples;      /* texture samples of a pixel program [D] */
   unsigned fragcoord_iter;   /* the PDS iterator of gl_FragCoord [HW] */
   /* render targets, where the kernel doesn't report them (services) */
   unsigned rt_max_width, rt_max_height, rt_max_samples; /* [D] */
   unsigned line_width_max; /* ISPB: width * 16 in 8 bits [D] */
   unsigned point_size_max; /* [D] */

   /* ---- vertex work ---- */
   unsigned vertex_task_dwords; /* vertices per USSE task: this / output
                                   dwords... [HW: half of it hangs] */
   unsigned vertex_task_max;    /* ...and at most this many [D] */
   unsigned dma_chunk_dwords;   /* a PDS DMA moves at most this [HW] */

   /* ---- features ---- */
   bool f16;              /* USSE F16 arithmetic and iteration [HW] */
   bool c10;              /* C10 color arithmetic (sop2/sop3/sopwm) [HW] */
   bool efo_coissue;      /* efo co-issue chains [HW] */
   bool idx_regs;         /* indexed SA access (ima16 into idx1) [HW] */
   bool ld_const_mem;     /* constants past SA from memory (ld.a.d) [HW] */
   bool pds_samples;      /* the PDS samples non-dependent textures [HW] */
   bool f16_sample_return; /* the TAG returns F16 texels (T3 01028800) [HW] */

   /* ---- the instruction set (ISA.md "SGX530") ---- */
   bool fsin;          /* fsin and fcos [HW] */
   bool fsqrt;         /* fsqrt [HW] */
   bool fminmax3;      /* fminmax and fmaxmin take three sources,
                          min(max(s0, s1), s2) [HW] */
   bool fdual;         /* fdual co-issue [HW] */
   bool pds_sample_3d; /* the PDS samples cubes and volumes (three
                          coordinates) [HW] */
   bool deriv_samples; /* a texel a derivative reads is sampled by the
                          program, in the helper instances too [HW] */
   bool src0_abs_negates;   /* fmad, fadm and fmsa read src0's abs bit as a
                               negate [HW] */
   bool rpt_steps_all;      /* h21 is a repeat count and every operand of a
                               repeat steps [HW] */
   bool vol_lod_no_const;   /* a dependent smp of a volume misreads a
                               hardware constant as its LOD [HW] */
   bool exp2_flat_near_one; /* fexp2 is 1.0 for |x| <= 11 * 2^-24
                               (SGX_DEBUG=exactexp) [HW] */

   /* ---- how frames are built ---- */
   bool host_tiled; /* the TA isn't driven: frames are binned on the CPU and run
                       as 3D-only transfers (sgx_frame530.c) */
   bool pbe_bgra_only; /* the PBE stores B, G, R, A bytes only, so RGBA8
                          textures are kept swapped (sgx_frame530.c) */
   bool pbe_rows_only; /* the PBE writes rows only, never twiddled
                          (sgx_frame530.c) */
   bool zls_morton;    /* the ZLS buffer holds depth in 16x16 Morton tiles, so
                          a draw samples it in place; else 32x32 blocks of
                          rows (sgx_resource.c zls_index) */

   /* ---- textures ---- */
   bool twiddle_square_morton; /* a twiddled level's tiles are in Morton order
                                  inside each min(w, h) square, not row by
                                  row [HW] */
   bool tex_shadow_compare;    /* the TPU does shadow compares (T3 b29-31);
                                  else the program does [HW] */
   bool tex_old_layouts;       /* the later texture layouts are not yet
                                  verified on this core (word and depth chains,
                                  flat 3D, cube copies past level 0, sRGB and
                                  N16 copies, per-level selection), so it keeps
                                  the layouts and words it was brought up on,
                                  bit for bit.  A new core leaves it off.  One
                                  flag until hardware data separates them */

   /* ---- what hangs it ---- */
   bool sample_texture_heap_only; /* sampling outside the texture heap hangs
                                     (the sample cache erratum) [D] */
   bool npot_mip_hangs;           /* a mipmapped NPOT texture locks the 3D [HW] */
};

/* The cores this build drives (meson -Dsgx-cores, docs/BUILDING.md): a core
 * left out is refused, and the paths only it takes are built out, as the
 * tests below are constant then. */
#ifndef SGX_WITH_SGX530
#define SGX_WITH_SGX530 1
#endif
#ifndef SGX_WITH_SGX544
#define SGX_WITH_SGX544 1
#endif
#ifndef SGX_WITH_SGX545
#define SGX_WITH_SGX545 1
#endif

/* a USSE2 core (the SGX544) */
static inline bool
sgx_core_usse2(const struct sgx_core *c)
{
   return SGX_WITH_SGX544 && c->usse == SGX_USSE2;
}

/* a core that bins its frames on the CPU (the SGX530) */
static inline bool
sgx_core_host_tiled(const struct sgx_core *c)
{
   return SGX_WITH_SGX530 && c->host_tiled;
}

/* the core with this id and revision, or NULL: not driven, or not in this
 * build */
const struct sgx_core *sgx_core_lookup(uint32_t core_id, uint32_t core_revision);

/* the core with this name ("sgx530", any case), or NULL: for the tools and
 * the drm-shim, which have no kernel to ask (every core, built or not) */
const struct sgx_core *sgx_core_by_name(const char *name);

#ifdef __cplusplus
}
#endif

#endif
