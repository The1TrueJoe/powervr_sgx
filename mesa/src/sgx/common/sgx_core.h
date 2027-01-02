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
   unsigned linear_row_align; /* a linear level's rows: its width rounded up to
                                 this many texels, a power of two (0: 8) */
   bool zls_negative; /* the stored float is the negative of window depth [HW] */
   bool zls_morton;    /* the ZLS buffer holds depth in 16x16 Morton tiles, so
                          a draw samples it in place; else 32x32 blocks of
                          rows (sgx_resource.c zls_index) */
   /* a host-tiled frame's words (sgx_frame530.c); unread on other cores */
   bool pds_interleave_2dwords; /* the PDS data store's rows are DS0 DS0 DS1
                               DS1 (docs/uapi/pvrsgx_pds_interleave.h); else
                               blocks of eight words of each [HW] */
   bool pbe_words_545;      /* the PBE words in the SGX545's form (16-bit
                               extents, the pitch in word 2); else the
                               SGX530's (12-bit extents, the pitch in a
                               fifth word) [HW] */
   unsigned ht_bg_pdstask;  /* the background object's PDS task size (its
                               pixel control word, b25-29): other sizes
                               stall the 3D [HW] */
   uint32_t ht_obj_ctl;     /* fixed object control bits, including b15 on
                               cores that need it for split blocks [HW] */
   unsigned ht_obj_pdstask; /* an object's, at most: a program's pixel size
                               may lower it */
   unsigned ht_ta_obj_pdstask; /* an object's on the TA route (sgxws_dev.native_ta),
                               * 0: ht_obj_pdstask [HW] */
   bool ta_vdm_pds_abs;     /* the VDM takes a PDS program's address absolute,
                               else from the PDS pixel heap [HW] */
   uint32_t ht_pbe_side;    /* the end-of-tile emit's PBE sideband for
                               BGRA8888 [HW] */
   uint32_t ht_tile_mask;   /* the end-of-tile tile word's mask of
                               in0 << 11, the tile's x and y [HW] */
   bool ht_one_tile_ends;   /* the last-tile bit (in1 b2) isn't set on a
                               frame's only tile, so a one-tile frame's tile
                               word ends the render itself [HW] */
   bool ht_explicit_lod_cut; /* an smp's explicit LOD, unlike an implicit
                               one, comes 1/8 of a level early and is cut,
                               not rounded, to a level [HW] */
   bool ht_doutu1_temps;    /* a pixel task's temporaries are granted by
                               its DOUTU words, the count's b0-4 in word 1
                               b27-31 and b5 in word 2 b0 [HW]; else (the
                               SGX530's) by the object's pixel size */
   unsigned ht_lod_down;    /* eighths of a level each sample's LOD is
                               lowered by (T0 b21-26 below 32): the TPU's
                               level boundaries come that much early [HW] */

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

/* the core with this id and revision, or NULL: not driven */
const struct sgx_core *sgx_core_lookup(uint32_t core_id, uint32_t core_revision);

/* the core with this name ("sgx530", any case), or NULL: for the tools and
 * the drm-shim, which have no kernel to ask */
const struct sgx_core *sgx_core_by_name(const char *name);

#ifdef __cplusplus
}
#endif

#endif
