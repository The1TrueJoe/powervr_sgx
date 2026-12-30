/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * The SGX544's state words: the background block, the pixel control word,
 * the region array, the control streams and the object the 3D walks, the
 * end-of-tile task's registers, and the PDS instructions the frame's own
 * programs use. Every field is named per docs/NAMING.md; a word whose bits
 * are not understood is a _RAW_ value with a comment saying what is known.
 *
 * Sources: docs/porting/cores/sgx544-a31.md (the hardware runs), the blit
 * (drm/tests/powervr_sgx_blit.c), which builds each of these words for the
 * 3D-only render that writes 4096/4096 pixels on the tablet, and
 * tools/tex/sgxtex.c for the background block.
 */
#ifndef SGX544_WORDS_H
#define SGX544_WORDS_H

/* BIT(), GENMASK(), FIELD_PREP(), FIELD_GET() */
#include "sgx2_isa.h"

/* The core the winsys's own USSE2 programs (sgx_frame544.c: the state, clear,
 * pixel-event and end-of-tile words it assembles from text) and the driver's
 * patched literals (sgx_spec_patch.c) are encoded for: sgx2.xml's SGX544
 * (SGX2_ISA_CORE_SGX544). A USSE2 core whose sgx_core.isa_core is another is
 * refused at open until these programs take the core's. */
#define SGXWS_544_ISA_CORE SGX2_ISA_CORE_SGX544

/* ---- addresses ---------------------------------------------------------- */

/*
 * The 3D request base: the background block's address rounded down to
 * 1 MiB. Stream offsets in the region array and object pointers in the
 * streams count from it.
 */
#define SGX544_REQ_BASE_ALIGN_BYTES        0x100000u

/* A PDS state word (background or object words 0 and 2): the program's
 * device address in 16-byte units, no rows field (sgx544-a31.md, "First
 * transfers"). */
#define SGX544_PDS_STATE_ADDR_MASK         GENMASK(27, 0)
#define SGX544_PDS_STATE_ADDR_UNIT_BYTES   16u
/* b28-31 of a primary program's word: 1 for its 12 data words, the code at
 * +0x30 (the blit's -b rows28, in every working run: background 0x12e00300,
 * object 0x12e00320). A secondary's (4 data words, code at +0x10) is 0.
 * Set to match them; on its own it did not make sgx_tri544's clear finish
 * (C 2026-12-15). */
#define SGX544_PDS_STATE_ROWS_MASK         GENMASK(31, 28)
#define SGX544_PDS_STATE_ROWS_VAL_PRIMARY  1u

/* ---- the pixel control word (background word 1, object word 1) ---------- */

/*
 * b27-31: the pixel task's register window in units of four registers, to 24
 * units (96 registers, the stock driver's limit). Temporaries count up from
 * r0, the two primary attributes take the top (pa0 at the window less two).
 * Writes past the window are lost. A drawn object's task takes its window
 * from the object's own word 1, not the background's (sgx544-a31.md, "The
 * drawn object's register window"). b27-29 ran to 28 (sgx544-a31.md "The
 * pixel window past 16"); b30-31 as the stock's 10, 14 and 18 at 40, 56 and
 * 72, and our window of 72 kept r69 (the regwin round 2, 2026-12-17).
 */
#define SGX544_PCTL_WINDOW_MASK            GENMASK(31, 27)
#define SGX544_PCTL_WINDOW_REGS_PER_UNIT   4u
#define SGX544_PCTL_WINDOW_UNITS_MAX       24u /* 96 registers */
#define SGX544_PIXEL_TASK_PA_REGS          2u  /* pa0-pa1 at the window's top */
/*
 * The bits below the field that go with the window's size. Not understood:
 * the stock's words by window (b17, the secondary flag, apart) are
 *   24: b24, b13-16    40: b23, b13 b14 b16    56 and 72: b22, b13-15
 * and its window of 4 with one DOUTI has b13-16 only, its window of 8 with
 * two DOUTIs b22 b24 b25 b13-16. A window past 28 with b13-16 and none of
 * b22-24 hung (regwin round 2: 0x9001e000 at 72), 0x9040e000 ran; a spilling
 * program at a window of 28 with one DOUTI hung with b13-16 alone and ran with
 * b22 and b24 added (the SGX_FS_PCTL_OR runs, 2026-12-17).
 *
 * b22-24 read as a field (the stock's 4, 2, 1 as the window grows, our small
 * windows' 0 with one DOUTI and 5 with two); b13-16 as another (0xf, 0xb, 0x7).
 */
#define SGX544_PCTL_B22_24_MASK            GENMASK(24, 22)
#define SGX544_PCTL_B22_24_VAL_SMALL       0u  /* windows to 20, one DOUTI */
#define SGX544_PCTL_B22_24_VAL_TWO_ITERS   5u  /* b22 b24: windows to 28, two DOUTIs */
#define SGX544_PCTL_B22_24_VAL_W24         4u  /* b24 */
#define SGX544_PCTL_B22_24_VAL_W40         2u  /* b23 */
#define SGX544_PCTL_B22_24_VAL_W56         1u  /* b22, also the stock's 72 */
#define SGX544_PCTL_B13_16_MASK            GENMASK(16, 13)
#define SGX544_PCTL_B13_16_VAL_W24         0xfu /* b13-16, every window to 24 */
#define SGX544_PCTL_B13_16_VAL_W40         0xbu /* b13 b14 b16 */
#define SGX544_PCTL_B13_16_VAL_W56         0x7u /* b13-15, also the stock's 72 */
/* b25: with a second DOUTI in the stock's window of 8 (0x1341e000 against one DOUTI's
 * 0x0801e000, whatever the sets' sizes); not in its words at 40-72. Set with two or more
 * DOUTIs to 28 only: past it two DOUTIs with b25 hung at 40, 52 and 56 and ran without it
 * (the bigwin A/B, 2026-12-17), though 32 and 36 ran with it. Copied, not understood.
 * The stock's jellyfish task (four DOUTIs, a window of 20) has none of it: 0x2943e000
 * (sgx544-observed.md 1). sm_jelly without it ran its 3D in 46.0 ms against 48.3 at
 * 2048x1536, 9.70 against 9.84 at 800x600, the same pixels (jg2, 2026-12-19). So it is set
 * only to the one window the stock was seen setting it at (SGX544_PCTL_B25_WINDOW_REGS_MAX);
 * SGX_FS_PCTL_B25=to28 sets it to 28 as before */
#define SGX544_PCTL_B25_SHIFT              25
#define SGX544_PCTL_B25_FLAG               BITFIELD_BIT(SGX544_PCTL_B25_SHIFT)
#define SGX544_PCTL_B25_WINDOW_REGS_MAX    8u
/* the largest window that keeps the small windows' bits with one DOUTI (b13-16 ran to 20) */
#define SGX544_PCTL_SMALL_WINDOW_REGS      20u
/* the largest window whose two-DOUTI word is the small windows' (0x3b41e000 at 28 ran) */
#define SGX544_PCTL_TWO_ITERS_WINDOW_REGS  28u

/* ---- the background block ----------------------------------------------- */

/*
 * 24 words (tools/tex/sgxtex.c sgxtex_blit_bg()): 0 the secondary PDS
 * program, 1 the pixel control word, 2 the primary PDS program, then the
 * rest of the background object as the transfer has it.
 */
#define SGX544_BG_WORDS                    24u
#define SGX544_BG_SECONDARY_WORD           0u
#define SGX544_BG_PCTL_WORD                1u
#define SGX544_BG_PRIMARY_WORD             2u
#define SGX544_BG_ONE_A_WORD               5u  /* 1.0f */
#define SGX544_BG_ONE_B_WORD               8u  /* 1.0f */
#define SGX544_BG_W10_WORD                 10u
#define SGX544_BG_W10_RAW                  0x00000202u /* copied, not understood */
#define SGX544_BG_W15_WORD                 15u
#define SGX544_BG_W15_RAW                  0x00100000u /* copied, not understood */
#define SGX544_BG_W16_WORD                 16u
#define SGX544_BG_W16_RAW                  0x00001000u /* copied, not understood */
#define SGX544_BG_W21_WORD                 21u
#define SGX544_BG_W21_RAW                  0x00001000u /* copied, not understood */
/*
 * Words 18 and 20 carry the target's size: word 18 is
 * ((w + 0x1000) * 0x100) << 8 | 0x10, word 20 (h + 0x1000) * 0x100. Read as
 * fields: b16-31 of word 18 and b8-23 of word 20 hold the size biased by
 * 0x1000, and b4 of word 18 is set (G: the formula is the blit's).
 */
#define SGX544_BG_WIDTH_WORD               18u
#define SGX544_BG_WIDTH_MASK               GENMASK(31, 16)
#define SGX544_BG_WIDTH_B4_SHIFT           4
#define SGX544_BG_WIDTH_B4_FLAG            BIT(SGX544_BG_WIDTH_B4_SHIFT)
#define SGX544_BG_HEIGHT_WORD              20u
#define SGX544_BG_HEIGHT_MASK              GENMASK(23, 8)
#define SGX544_BG_SIZE_BIAS_PX             0x1000u
#define SGX544_F32_RAW_ONE                 0x3f800000u /* 1.0f */

/* ---- the region array (the region headers the 3D walks) ----------------- */

/*
 * The tiles are 32 x 32 pixels. The tiling splits the target into a grid of
 * macrotiles, 2 x 2 or 4 x 4, each of mt_x x mt_y tiles. The array holds one
 * entry of 12 bytes per tile of the whole grid (grid * mt_x by grid * mt_y
 * tiles, past the target's edge too), macrotile by macrotile, and each
 * macrotile's entries row by row, x fastest. Macrotile m covers grid column
 * and row given by its number's bits (SGX544_RGN_W0_MT_*). A macrotile's side
 * in tiles is ((tiles + 1) / 2 + 3) & ~3 in the 2 x 2 grid and
 * ((tiles + 3) / 4 + 3) & ~3 in the 4 x 4 one. The TA rewrites the first and
 * last marks itself; a 3D-only render needs them set (sgx544-a31.md, RT15
 * and rounds 15, 25 and 32).
 */
#define SGX544_RGN_ENTRY_WORDS             3u
#define SGX544_TILE_PX                     32u /* the render's tiles */
#define SGX544_MT_GRID_SMALL               2u  /* macrotiles a side */
#define SGX544_MT_GRID_LARGE               4u
#define SGX544_MT_SIDE_ALIGN               4u  /* a macrotile's side, in tiles */
/* At 4x a tile covers 16 x 16 pixels: this many a side for each 32-pixel unit (sgx544-a31.md,
 * "Multisampling (4x)"). The same rules then give the array in tiles; the registers and the
 * region bound stay in 32-pixel units. The order of the entries in a macrotile of more than 4 x 4
 * tiles and the 4 x 4 grid's start are 1x's (renders of 64, 256 and 1024 pixels a side are right in
 * every pixel, tablet 2026-12-19, sgx_gl21_544 msaa64 to msaa1024) */
#define SGX544_MS_TILE_SPLIT               2u
/* a macrotile's tiles go in blocks of this many a side (round 32) */
#define SGX544_MT_BLOCK_TILES              SGX544_MT_SIDE_ALIGN
/* The 4 x 4 grid from this many target tiles (640 x 480 pixels and up) */
#define SGX544_MT_GRID_LARGE_MIN_TILES     300u
/* The largest target: 3072 pixels a side, where the TA's window range ends (its vertices are 16ths
 * of a pixel biased by 1024 pixels, SGX544_OBJ_VTX_*): it clips there, and a wider target's pixels
 * past 3072 are never drawn. 3072 x 3072 renders exactly on the A31 (sgx544-a31.md, "Render targets
 * past 2048"); 2048 before */
#define SGX544_TARGET_PX_MAX               3072u
/* The same at 4x: its array of 1024 x 1024 is the largest one of 1x */
#define SGX544_TARGET_PX_MAX_4X            1024u
#define SGX544_TARGET_TILES_MAX            (SGX544_TARGET_PX_MAX / SGX544_TILE_PX)
/* The array's entries at most: the largest grid at the largest target */
#define SGX544_RGN_MT_SIDE_MAX \
   ((((SGX544_TARGET_TILES_MAX + SGX544_MT_GRID_LARGE - 1u) / SGX544_MT_GRID_LARGE) + \
     SGX544_MT_SIDE_ALIGN - 1u) / SGX544_MT_SIDE_ALIGN * SGX544_MT_SIDE_ALIGN)
#define SGX544_RGN_ENTRIES_MAX \
   (SGX544_MT_GRID_LARGE * SGX544_RGN_MT_SIDE_MAX * SGX544_MT_GRID_LARGE * SGX544_RGN_MT_SIDE_MAX)
/*
 * Per-core arrays (region_headers_core_stride, sgx544-a31.md, "Twenty-
 * seventh round"): the TA runs on every core of an MP part, each marking
 * its own array, which starts as a copy of core 0's; the stride a multiple
 * of 16, at most 0x40000. The count is the device query's num_cores; a
 * kernel that predates it reports 0, and gets the A31's SGX544MP2's two.
 * At most the kernel's PVRSGX_SGX544_MAX_CORES, the family's sixteen (the
 * kernel runs more than three only with its mp_max_cores).
 */
#define SGX544_TA_CORES_DEFAULT            2u
#define SGX544_TA_CORES_MAX                16u
#define SGX544_RGN_CORE_ALIGN              16u
#define SGX544_RGN_CORE_STRIDE_MAX         0x40000u
#define SGX544_RGN_COORD_PX                16u /* the coordinates' unit */

/* Word 0. The coordinates' widths are inferred: wide enough for the largest
 * target run. */
#define SGX544_RGN_W0_Y_MASK               GENMASK(7, 0)   /* row, 16-pixel units */
#define SGX544_RGN_W0_OUTSIDE_SHIFT        9   /* no stream: outside the target */
#define SGX544_RGN_W0_OUTSIDE_FLAG         BIT(SGX544_RGN_W0_OUTSIDE_SHIFT)
/* The macrotile's number: in the 2 x 2 grid b12 its row and b13 its column */
#define SGX544_RGN_W0_MT_MASK              GENMASK(15, 12)
#define SGX544_RGN_W0_X_MASK               GENMASK(23, 16) /* column, 16-pixel units */
#define SGX544_RGN_W0_FIRST_SHIFT          26  /* the first entry */
#define SGX544_RGN_W0_FIRST_FLAG           BIT(SGX544_RGN_W0_FIRST_SHIFT)
/* The last entry with a stream carries b28 and b31 together; what each
 * does alone is not known. */
#define SGX544_RGN_W0_B28_SHIFT            28
#define SGX544_RGN_W0_B28_FLAG             BIT(SGX544_RGN_W0_B28_SHIFT)
#define SGX544_RGN_W0_B31_SHIFT            31
#define SGX544_RGN_W0_B31_FLAG             BIT(SGX544_RGN_W0_B31_SHIFT)
/* Word 1: the tile's control stream, in bytes from the request base.
 * Word 2: 0. */
#define SGX544_RGN_W1_WORD                 1u

/* ---- the control streams ------------------------------------------------ */

/* One stream per tile inside the target, 64 bytes apart (sgx544-a31.md,
 * RT9-RT12). */
#define SGX544_STREAM_STRIDE_BYTES         64u
#define SGX544_STREAM_STRIDE_WORDS         16u
#define SGX544_STREAM_WORDS                4u
/* The first word of every working stream. Not understood. */
#define SGX544_STREAM_RAW_HEAD             0x80000002u
/* The object entry of the clear's one triangle. Not understood; other
 * triangle counts are not known. */
#define SGX544_STREAM_RAW_OBJ_ENTRY        0x4488ffffu
/* The object pointer: b26 set, the object's ISP words' offset in dwords
 * from the request base below it (the field's width is inferred). */
#define SGX544_STREAM_PTR_B26_SHIFT        26
#define SGX544_STREAM_PTR_B26_FLAG         BIT(SGX544_STREAM_PTR_B26_SHIFT)
#define SGX544_STREAM_PTR_DWORDS_MASK      GENMASK(25, 0)
/* The stream's end. */
#define SGX544_STREAM_RAW_TERMINATE        0xc0000000u

/* ---- the object (one triangle, host-written for the 3D-only render) ----- */

/*
 * The PDS state words (3: secondary, pixel control, primary), the TSP words
 * per vertex, the ISP words, the vertex format, the sets word, then x/y and
 * z per vertex.
 */
#define SGX544_OBJ_PDS_WORDS               3u
#define SGX544_OBJ_SECONDARY_WORD          0u
#define SGX544_OBJ_PCTL_WORD               1u
#define SGX544_OBJ_PRIMARY_WORD            2u
#define SGX544_OBJ_VERTICES                3u
#define SGX544_OBJ_TSP_WORDS               2u  /* 1/w, then the packed color */
#define SGX544_OBJ_ISP_WORDS               3u
#define SGX544_OBJ_VTX_WORDS               2u  /* x/y, z */
/* the render's ISP background depth when no clear writes depth: the far
 * plane */
#define SGX544_BG_DEPTH                    1.0f
#define SGX544_OBJ_WORDS                   (SGX544_OBJ_PDS_WORDS + \
                                            SGX544_OBJ_TSP_WORDS * SGX544_OBJ_VERTICES + \
                                            SGX544_OBJ_ISP_WORDS + 2u + \
                                            SGX544_OBJ_VTX_WORDS * SGX544_OBJ_VERTICES)
#define SGX544_OBJ_ISP_FIRST_WORD          (SGX544_OBJ_PDS_WORDS + \
                                            SGX544_OBJ_TSP_WORDS * SGX544_OBJ_VERTICES)
/* The clear's ISP words: the only depth and stencil state known. */
#define SGX544_OBJ_ISP_RAW_A_CLEAR         0x01d00200u
#define SGX544_OBJ_ISP_RAW_B_CLEAR         0x0000f000u
/* The ISP B word of a draw (sgx544_ispb): glPolygonOffset's units and factor, signed whole numbers
 * of 5 bits, 0 and 0 for no offset (there is no enable). A unit is one
 * step of a float32 at that depth while the kernel writes 0xe9 to the depth-bias register
 * (SGX544_CR_DEPTH_BIAS), the factor's the slope a pixel along x. The low bits name an occlusion
 * query's result word, with SGX544_ISPA_VIS_*; b12-15 are set in every draw. The TA keeps the
 * word for the draws after it, so one with no offset has to send it again (sgx544-a31.md "Spec answers", Q3) */
/* 8 to 4095 each wrote their own word of the results and no other (tablet 2026-12-20,
 * sgx_gl21_544 visindex with the module's probe_vis_log) */
#define SGX544_ISPB_VIS_INDEX_MASK         GENMASK(11, 0)
#define SGX544_ISPB_UNITS_MASK             GENMASK(20, 16)
#define SGX544_ISPB_FACTOR_MASK            GENMASK(25, 21)
#define SGX544_ISPB_OFFSET_VAL_MASK        GENMASK(4, 0) /* a value's bits, two's complement */
#define SGX544_ISPB_OFFSET_VAL_MIN         (-16)
#define SGX544_ISPB_OFFSET_VAL_MAX         15
#define SGX544_OBJ_ISP_RAW_C_CLEAR         0x4a304a30u
/*
 * The ISP A word's depth fields (STATE.md "ISPA"; sgx544-a31.md round 34):
 * b22-24 the depth compare in GL's order (NEVER 0 to ALWAYS 7), b20 set
 * when depth writes are off. The clear's word is ALWAYS with no write (a
 * depth clear sets the render's background depth instead: round 35).
 */
#define SGX544_ISPA_PASS_TYPE_MASK         GENMASK(27, 25)
#define SGX544_ISPA_PASS_TYPE_VAL_OPAQUE   0u
#define SGX544_ISPA_PASS_TYPE_VAL_TRANSLUCENT 1u
#define SGX544_ISPA_DCMP_MASK              GENMASK(24, 22)
#define SGX544_ISPA_DCMP_VAL_LESS          1u
#define SGX544_ISPA_DCMP_VAL_LEQUAL        3u
#define SGX544_ISPA_DCMP_VAL_ALWAYS        7u
#define SGX544_ISPA_DWRITE_OFF_SHIFT       20
#define SGX544_ISPA_DWRITE_OFF_FLAG        BIT(SGX544_ISPA_DWRITE_OFF_SHIFT)
/*
 * The stencil fields, the SGX545's and the SGX530's layout (STATE.md "ISPA" and "ISPC"):
 * b0-7 the stencil reference, b8 an ISP C word follows the B word (stencil on), b11
 * two-sided (both faces' groups follow; set in both faces' A words). b21 no color write
 * (a color mask of 0).
 */
/* A draw of an occlusion query: both set, and the query's result word's index in its ISP B word. The
 * word gets 1 when a sample passes, never a count. The first alone does that too (points, lines and
 * triangles, on the tablet). The second moves a point of one pixel whose position is exactly a pixel's
 * corner: it draws the pixel right of and below the corner, and without it the one left of and above */
#define SGX544_ISPA_VIS_TEST_SHIFT         14
#define SGX544_ISPA_VIS_TEST_FLAG          BIT(SGX544_ISPA_VIS_TEST_SHIFT)
#define SGX544_ISPA_VIS_SET_SHIFT          18
#define SGX544_ISPA_VIS_SET_FLAG           BIT(SGX544_ISPA_VIS_SET_SHIFT)
#define SGX544_ISPA_SREF_MASK              GENMASK(7, 0)
#define SGX544_ISPA_ISPC_SHIFT             8
#define SGX544_ISPA_ISPC_FLAG              BIT(SGX544_ISPA_ISPC_SHIFT)
#define SGX544_ISPA_TWO_SIDED_SHIFT        11
#define SGX544_ISPA_TWO_SIDED_FLAG         BIT(SGX544_ISPA_TWO_SIDED_SHIFT)
#define SGX544_ISPA_NO_COLOR_SHIFT        21
#define SGX544_ISPA_NO_COLOR_FLAG         BIT(SGX544_ISPA_NO_COLOR_SHIFT)
/*
 * The object type, the SGX545's field (STATE.md "Lines and points"; sgx544-a31.md "Points and
 * lines"): b15-18, 0 triangles, 1 lines, 3 points. A line list as type 0 or 3, or a point
 * list as type 0, draws nothing. Type 4 (the SGX545's sprite) draws the points as 3 does, but
 * no gl_PointCoord reaches set 0 (types 5-7 draw nothing); no line width field is known (ISP B
 * at b0-7, b8-15, b16-23 and b24-31 changes nothing).
 */
#define SGX544_ISPA_OBJTYPE_MASK           GENMASK(17, 15)
#define SGX544_ISPA_OBJTYPE_VAL_TRIANGLE   0u
#define SGX544_ISPA_OBJTYPE_VAL_LINE       1u
#define SGX544_ISPA_OBJTYPE_VAL_POINT      3u
/*
 * b28-31: a line's width in whole pixels, less one (1 to 16); the stock sets a point's size here
 * too (sgx544-a31.md "Stock captures: depth bias...", "Smaller items"). Measured on our lines
 * (2026-12-28, sgx_pl544 ln=4: 3 here gives a line 4 pixels across, horizontal and vertical);
 * a point's size comes from its vertex program and does not need it.
 */
#define SGX544_ISPA_SIZE_MASK              GENMASK(31, 28)
#define SGX544_ISPA_SIZE_BIAS              1u
#define SGX544_ISPA_SIZE_MAX               16u
/*
 * The ISP C word (stencil), the SGX545's layout (STATE.md "ISPC"): b0-7 the write mask,
 * b8-15 the compare mask, b16-18 the zpass op, b19-21 the zfail op, b22-24 the sfail op,
 * b25-27 the compare in GL's order (NEVER 0 to ALWAYS 7). The ops: 0 keep, 1 zero,
 * 2 replace, 3 incr, 4 decr, 5 invert, 6 incr_wrap, 7 decr_wrap.
 */
#define SGX544_ISPC_WMASK_MASK             GENMASK(7, 0)
#define SGX544_ISPC_CMASK_MASK             GENMASK(15, 8)
#define SGX544_ISPC_ZPASS_MASK             GENMASK(18, 16)
#define SGX544_ISPC_ZFAIL_MASK             GENMASK(21, 19)
#define SGX544_ISPC_SFAIL_MASK             GENMASK(24, 22)
#define SGX544_ISPC_FUNC_MASK              GENMASK(27, 25)
#define SGX544_ISPC_OP_VAL_KEEP            0u
#define SGX544_ISPC_OP_VAL_ZERO            1u
#define SGX544_ISPC_OP_VAL_REPLACE         2u
#define SGX544_ISPC_OP_VAL_INCR            3u
#define SGX544_ISPC_OP_VAL_DECR            4u
#define SGX544_ISPC_OP_VAL_INVERT          5u
#define SGX544_ISPC_OP_VAL_INCR_WRAP       6u
#define SGX544_ISPC_OP_VAL_DECR_WRAP       7u
#define SGX544_ISPC_FUNC_VAL_ALWAYS        7u
/*
 * The visible bits (STATE.md "Scissor and partial viewports"; sgx544-a31.md "Partial
 * viewports and the scissor"): the TA clips to the guard band, not to the viewport, so a
 * draw reaches pixels outside a partial viewport (or the scissor) unless the ISP's visible
 * bit there is clear. A pass-type-3 ("viewport generate") object writes the bit under it and
 * nothing else: ISP C b25-27 (the compare field) 1 sets it, 0 resets it. Every bit is set
 * when a render starts.
 */
#define SGX544_ISPA_PASS_TYPE_VAL_VIEWPORT_GENERATE 3u
#define SGX544_ISPC_FUNC_VAL_VISIBLE_RESET 0u
#define SGX544_ISPC_FUNC_VAL_VISIBLE_SET   1u
/* The objects' vertex program: or o<k>, pa<k>, #0 for the position's four dwords (the clip
 * coordinates the driver gives, through the full-target viewport), then the vertex emit */
#define SGX544_VISIBLE_POS_DWORDS          4u
/* each object is two triangles over its rectangle, not indexed */
#define SGX544_VISIBLE_OBJ_VERTICES        6u
/* The vertex format: b6 a 1/w first, the TSP word count below. */
#define SGX544_OBJ_FMT_RHW_SHIFT           6
#define SGX544_OBJ_FMT_RHW_FLAG            BIT(SGX544_OBJ_FMT_RHW_SHIFT)
#define SGX544_OBJ_FMT_WORDS_MASK          GENMASK(5, 0)
/* The sets word: b30 a packed color after 1/w. */
#define SGX544_OBJ_SETS_COLOR_SHIFT       30
#define SGX544_OBJ_SETS_COLOR_FLAG        BIT(SGX544_OBJ_SETS_COLOR_SHIFT)
/* A vertex's position: x << 16 | y, in 16ths of a pixel biased by 0x4000. */
#define SGX544_OBJ_VTX_X_MASK              GENMASK(31, 16)
#define SGX544_OBJ_VTX_Y_MASK              GENMASK(15, 0)
#define SGX544_OBJ_VTX_BIAS                0x4000u
#define SGX544_OBJ_VTX_SUBPIXELS           16u
/* The clear's triangle: (0,0) (128,0) (0,128), twice the 64x64 target. */
#define SGX544_OBJ_CLEAR_TRI_PX            128u

/* ---- PDS instructions (docs/PDS.md, the SGX544's MOVS) ------------------ */

#define SGX544_PDS_OP_MASK                 GENMASK(31, 28)
#define SGX544_PDS_OP_VAL_MOVS             0x0u
#define SGX544_PDS_OP_VAL_CMOV             0x1u  /* if p0: dst = src1 */
#define SGX544_PDS_OP_VAL_TEST             0x8u
#define SGX544_PDS_OP_VAL_BRA              0x9u
#define SGX544_PDS_OP_VAL_LOGIC            0xcu
#define SGX544_PDS_CC_MASK                 GENMASK(26, 24)
#define SGX544_PDS_CC_VAL_ALWAYS           7u
/* MOVS: the src2 row is b12-17 on the SGX544, so SW0 is b11 alone. */
#define SGX544_PDS_MOVS_SRC1_MASK          GENMASK(23, 18)
#define SGX544_PDS_MOVS_SRC2_MASK          GENMASK(17, 12)
#define SGX544_PDS_MOVS_SEL0_SHIFT         11
#define SGX544_PDS_MOVS_SEL0_FLAG          BIT(SGX544_PDS_MOVS_SEL0_SHIFT)
#define SGX544_PDS_MOVS_SEL1_MASK          GENMASK(10, 9)
#define SGX544_PDS_MOVS_SEL2_MASK          GENMASK(8, 7)
#define SGX544_PDS_MOVS_SEL3_MASK          GENMASK(6, 5)
#define SGX544_PDS_MOVS_DEST_MASK          GENMASK(4, 0)
#define SGX544_PDS_MOVS_DEST_VAL_DOUTU     5u
#define SGX544_PDS_MOVS_DEST_VAL_DOUTA     6u
/* MOVS src2 row 32: the input registers (the end-of-tile DOUTU must take
 * its third word from there, or the PBE holds after its first strip). */
#define SGX544_PDS_MOVS_SRC2_VAL_INPUTS    32u
/* The DOUTU selects that deliver their words: (0, 0, 3, 1) for a
 * secondary or primary, (0, 0, 3, 0) in the pixel event. */
#define SGX544_PDS_DOUTU_SEL2_VAL          3u
#define SGX544_PDS_DOUTU_SEL3_VAL_PRIMARY  1u
/* LOGIC (op 0xc): b27 and (1) or or (0); src1 in 16-bit halves, src2. */
#define SGX544_PDS_LOGIC_AND_SHIFT         27
#define SGX544_PDS_LOGIC_AND_FLAG          BIT(SGX544_PDS_LOGIC_AND_SHIFT)
#define SGX544_PDS_ALU_SRC1_MASK           GENMASK(23, 16)
#define SGX544_PDS_ALU_SRC2_MASK           GENMASK(15, 9)
#define SGX544_PDS_ALU_DST_MASK            GENMASK(8, 0)
/* BRA: b23 inverts the condition; the target counts code words from the
 * first. */
#define SGX544_PDS_BRA_INV_SHIFT           23
#define SGX544_PDS_BRA_INV_FLAG            BIT(SGX544_PDS_BRA_INV_SHIFT)
#define SGX544_PDS_BRA_TARGET_MASK         GENMASK(22, 0)
#define SGX544_PDS_BRA_CC_VAL_PE_A         3u  /* the pixel event's first test */
#define SGX544_PDS_BRA_CC_VAL_PE_B         4u  /* its second */
#define SGX544_PDS_RAW_HALT                0xaf000000u

/* PDS data in 2-dword rows: row r is DS0 words 4r, 4r+1, DS1 4r+2, 4r+3. */
#define SGX544_PDS_ROW_WORDS               4u

/* DOUTU word 0: temporaries in fours, the code base, the offset in its
 * window in instructions (8 bytes) on this core: the kernel does not report
 * DRM_POWERVR_SGX_CAP_DOUTU_OFFSET_BYTES for the SGX544 (only the SGX530 takes
 * bytes), and the blit's working tasks at 0x37001200 carry 0x2400 (C
 * 2026-12-15: with this, the emit word and DOUTU word 1 below, sgx_tri544's
 * render job finishes; each change alone is untested). */
#define SGX544_DOUTU_W0_TEMPS_MASK         GENMASK(31, 24)
#define SGX544_DOUTU_W0_OFFSET_MASK        GENMASK(22, 4)
#define SGX544_DOUTU_W0_BASE_MASK          GENMASK(3, 0)
#define SGX544_DOUTU_TEMPS_PER_UNIT        4u
#define SGX544_DOUTU_OFFSET_UNIT_BYTES     8u
/* DOUTU word 1 of an untextured pixel task (the secondary's and the
 * clear's): 0x2, the blit's secondary value (its textured primary has 0xa,
 * b3 more). With 0x4, the SGX545's, sgx_tri544's render job never
 * finished; patching 0x2 into the job, on top of the DOUTU unit and the emit word,
 * made it finish (C 2026-12-15). */
#define SGX544_DOUTU_W1_RAW_PIXEL          0x00000002u

/* ---- iterating varyings (sgx544-a31.md round 34) ---------------------------
 *
 * A pixel task iterates its varyings with no sample and no DOUTT: the primary
 * is a DOUTU, one DOUTI per iterated set, HALT. Each DOUTI's iteration lands
 * in the pa registers after the previous one's. DOUTU word 1 needs b2 for an
 * iterating task (0x2, the untextured value, writes nothing). */
#define SGX544_DOUTU_W1_RAW_ITERATED       0x00000006u
/* The DOUTI's data word. b0-3 = 15: no sample (b11, the sample of set 0,
 * clear); the set at b12-15, the components less 1 at b22-23. b25 marks the
 * last DOUTI of the program: any DOUTI after one with b25 is dropped, and a
 * word with none of b24-27 (or b24 alone) times out. b24, b26 and b27 are set
 * on every DOUTI of a working program; b25 alone iterates too. */
#define SGX544_DOUTI_SAMPLE_MASK           GENMASK(3, 0)
#define SGX544_DOUTI_SAMPLE_VAL_NONE       15u
#define SGX544_DOUTI_SET_MASK              GENMASK(15, 12)  /* the iterated set */
#define SGX544_DOUTI_COMPS_MASK            GENMASK(23, 22)  /* components - 1 */
#define SGX544_DOUTI_B24_SHIFT             24  /* on every working word; not needed alone */
#define SGX544_DOUTI_B24_FLAG              BIT(SGX544_DOUTI_B24_SHIFT)
#define SGX544_DOUTI_LAST_SHIFT            25
#define SGX544_DOUTI_LAST_FLAG             BIT(SGX544_DOUTI_LAST_SHIFT)
#define SGX544_DOUTI_B26_SHIFT             26  /* as b24 */
#define SGX544_DOUTI_B26_FLAG              BIT(SGX544_DOUTI_B26_SHIFT)
#define SGX544_DOUTI_B27_SHIFT             27  /* as b24 */
#define SGX544_DOUTI_B27_FLAG              BIT(SGX544_DOUTI_B27_SHIFT)
#define SGX544_DOUTI_COMPS_MAX             4u
#define SGX544_DOUTI_SETS_MAX              16u
/* DOUTIs a primary carries: one a set, the data words consecutive from
 * SGX544_PRIMARY_DOUTI_FIRST_WORD (four seen, sgx544-a31.md round 47) */
#define SGX544_PRIMARY_DOUTIS_MAX          4u
/* The primary's code after its DOUTU (0x07000185: selects 0, 0, 3, 0, the
 * form every iterating replay ran): a MOVS per DOUTI, then HALT. The first
 * DOUTI's MOVS sends data word 3 (DS1 of row 0, its high word), the second's
 * data word 4 (DS0 of row 1, its low word; b8 set as it ran, not
 * understood). b4-5 of each is its iteration's registers less 1. */
#define SGX544_PDS_RAW_DOUTU_ITERATED      0x07000185u
#define SGX544_PDS_RAW_DOUTI_FIRST         0x07040c02u
#define SGX544_PDS_RAW_DOUTI_SECOND        0x07041102u
/* the third and fourth DOUTIs' MOVS, data words 5 and 6 (round 47) */
#define SGX544_PDS_RAW_DOUTI_THIRD         0x07041602u
#define SGX544_PDS_RAW_DOUTI_FOURTH        0x07081b02u
#define SGX544_PDS_DOUTI_REGS_MASK         GENMASK(5, 4)
/* The MOVS that hands a DOUTI its data word, read from the four known ones (words 3-6 above)
 * and the second sample's DOUTI of round 47 (0x07082102, word 8): it sends a pair of data words,
 * the DOUTI's own and the next. src2 is the row of the DOUTI's word and src1 the row its next
 * word is in for a word in DS1 (the word's own row for one in DS0); the first select is the
 * word's place in its row (DS0 low, DS0 high, DS1 low, DS1 high), the second the next place.
 * b0-3 the destination, b4-5 the iteration's registers less one (SGX544_PDS_DOUTI_REGS_MASK).
 * Words 7-10 by this rule are **probable**: dEQP cases of five to eight sets draw right with
 * them (a tablet run, 2026-12-19). */
#define SGX544_PDS_DOUTI_MOVS_SRC1_ROW_MASK   GENMASK(23, 18)
#define SGX544_PDS_DOUTI_MOVS_SRC2_ROW_MASK   GENMASK(17, 12)
#define SGX544_PDS_DOUTI_MOVS_WORD_SEL_MASK   GENMASK(11, 10)
#define SGX544_PDS_DOUTI_MOVS_NEXT_SEL_MASK   GENMASK(9, 8)
#define SGX544_PDS_DOUTI_MOVS_DEST_MASK       GENMASK(3, 0)
#define SGX544_PDS_DOUTI_MOVS_DEST_VAL_DOUTI  2u
#define SGX544_PDS_ROW_DS0_WORDS              2u  /* a row's first two words are DS0's */
/* Plain iterations a primary carries: a DOUTI word each at data words 3-10 of its three rows
 * (SGX544_PRIMARY_DOUTIS_MAX is the merged and sampled forms', whose texture words follow) */
#define SGX544_PRIMARY_ITER_DOUTIS_MAX     8u
/* the primary's data words: DOUTU words 0 and 1, then the DOUTI words */
#define SGX544_PRIMARY_DOUTU_W1_WORD       1u
#define SGX544_PRIMARY_DOUTI_FIRST_WORD    3u
#define SGX544_PRIMARY_CODE_WORD           12u
/* (the pixel control word of a task with two DOUTIs: to 28, SGX544_PCTL_B25_FLAG and
 * SGX544_PCTL_B22_24_VAL_TWO_ITERS; past it the window's bits alone, above) */

/* ---- sampling textures (sgx544-a31.md round 45) ----------------------------
 *
 * A pixel task that samples a 2D texture whose coordinate is a varying runs a
 * primary program of DOUTU, then for each sample a DOUTI and a DOUTT, then
 * HALT. The PDS iterates the coordinate and samples; the program gets the
 * texel packed U8 in the next pa register (one a sample), and iterates
 * nothing else.
 *
 * Data words: 0-2 the DOUTU, 3 the first DOUTI word, 4-7 the first texture's
 * T0 to T3. A second sample goes in the next 8: its DOUTI word at 8 (then a
 * zero), its texture at 10-13. So 8 data words for one sample and 16 for two.
 */
#define SGX544_PDS_SAMPLES_MAX             2u
/* DOUTU word 1 of a task that samples (the iterate-only 0x6 above has b3
 * clear) */
#define SGX544_DOUTU_W1_RAW_SAMPLED        0x0000000au
/* The sampling DOUTI's data word, as the stock driver's samples ran it:
 * b0-3 the iterated set the coordinate comes from, b11 the last DOUTI of the
 * program, b12-15 15 (as the iterate-only word has b0-3 at 15: the two
 * fields swap their jobs), b26 and b27 on every one. b8-9 is the coordinate kind: 1 a 2D
 * read (0x0c00f100), 2 a projective one (0x0c00fa00), 3 a cube map's vec3
 * (0x0c00fb00; sgx544-a31.md round 47, which replaces round 45's "b8 always set, b9
 * projective" reading). */
#define SGX544_DOUTS_COORD_SET_MASK        GENMASK(3, 0)
#define SGX544_DOUTS_KIND_MASK             GENMASK(9, 8)
#define SGX544_DOUTS_KIND_VAL_PLAIN        1u
#define SGX544_DOUTS_KIND_VAL_PROJECTIVE   2u
#define SGX544_DOUTS_KIND_VAL_CUBE         3u
#define SGX544_DOUTS_LAST_SHIFT            11
#define SGX544_DOUTS_LAST_FLAG             BIT(SGX544_DOUTS_LAST_SHIFT)
#define SGX544_DOUTS_ITER_MASK             GENMASK(15, 12)
#define SGX544_DOUTS_ITER_VAL_ALL          15u
#define SGX544_DOUTS_B26_SHIFT             26
#define SGX544_DOUTS_B26_FLAG              BIT(SGX544_DOUTS_B26_SHIFT)
#define SGX544_DOUTS_B27_SHIFT             27
#define SGX544_DOUTS_B27_FLAG              BIT(SGX544_DOUTS_B27_SHIFT)
/* the MOVS words of a sampling program, whole (docs/PDS.md for the
 * fields known; the rest are values found to work on the hardware): the
 * DOUTU's reads data words 0-2; a DOUTI's the word at its place; a DOUTT's
 * the four texture words */
#define SGX544_PDS_RAW_DOUTU_SAMPLED       0x070001b5u
#define SGX544_PDS_RAW_DOUTI_SAMPLE_FIRST  0x07040c02u /* data word 3 */
#define SGX544_PDS_RAW_DOUTT_FIRST         0x07041004u /* data words 4-7 */
#define SGX544_PDS_RAW_DOUTI_SAMPLE_SECOND 0x07082102u /* data word 8 */
#define SGX544_PDS_RAW_DOUTT_SECOND        0x070c2804u /* data words 10-13 */
/* a sample that returns F16 pairs (texel arithmetic, sgx544-a31.md round 46): the
 * DOUTI's MOVS has b4-5 = 1 and the DOUTT's b4-5 = 2 (0x07041024; round 47 corrects round
 * 46's reading of the DOUTT's as 1), two pa registers a texel */
#define SGX544_PDS_RAW_DOUTI_SAMPLE_FIRST_F16 0x07040c52u
#define SGX544_PDS_RAW_DOUTT_FIRST_F16     0x07041024u
#define SGX544_TEX_T2_INDEX                2u /* T2: the base address */
#define SGX544_TEX_T3_INDEX                3u /* T3: the state's last word */
#define SGX544_T3_RETURN_F16_SHIFT         31 /* the sample returns F16 pairs, not packed U8 */
#define SGX544_T3_RETURN_F16_FLAG          BIT(SGX544_T3_RETURN_F16_SHIFT)
#define SGX544_SAMPLE_F16_REGS             2u /* pa0 = R, G; pa1 = B, A (low half first) */
/* the DOUTI that iterates a set and samples with another's coordinate, in one word
 * (0x2fc00901: set 0 iterated as four F16 components, set 1 sampled): the iterated set
 * is b12-15, its components less one b22-23, F16 b29, and b24-27 are all set */
#define SGX544_DOUTS_ITER_COMPS_MASK       GENMASK(23, 22)
#define SGX544_DOUTS_B24_SHIFT             24
#define SGX544_DOUTS_B24_FLAG              BIT(SGX544_DOUTS_B24_SHIFT)
#define SGX544_DOUTS_B25_SHIFT             25
#define SGX544_DOUTS_B25_FLAG              BIT(SGX544_DOUTS_B25_SHIFT)
#define SGX544_DOUTS_ITER_F16_SHIFT        29
#define SGX544_DOUTS_ITER_F16_FLAG         BIT(SGX544_DOUTS_ITER_F16_SHIFT)
#define SGX544_DOUTU_W1_RAW_SAMPLED_ITERATED 0x0000000eu /* b1-3: a varying iterated too */
/* A highp varying iterated beside the sample (round 47): the DOUTI word has no b29 (0x0fc00901),
 * the MOVS words have b4-7 = 3 for the DOUTI and b4-5 = 3 for the DOUTT, T3's b31 is still set,
 * and the sample comes back as F32 in four registers after the varying's four (probable). The
 * pixel control word is the two-iteration one (0x1341e000) */
#define SGX544_PDS_RAW_DOUTI_SAMPLE_FIRST_F32 0x07040cf2u
#define SGX544_PDS_RAW_DOUTT_FIRST_F32     0x07041034u
#define SGX544_SAMPLE_F32_REGS             4u
/* where each sample's words sit in the data */
#define SGX544_SAMPLE_DOUTI_WORD_FIRST     SGX544_PRIMARY_DOUTI_FIRST_WORD
#define SGX544_SAMPLE_TEX_WORD_FIRST       4u
#define SGX544_SAMPLE_DOUTI_WORD_SECOND    8u
#define SGX544_SAMPLE_TEX_WORD_SECOND      10u
#define SGX544_TEX_WORDS_PER_SAMPLE        4u
/* data words of a sampling primary: one sample 8, two 16 (the state word's
 * b27-31 is this over 4) */
#define SGX544_SAMPLE_DATA_WORDS           8u /* a sample's share of the data */
#define SGX544_SAMPLED_DATA_WORDS(n)       ((n) * SGX544_SAMPLE_DATA_WORDS)
/* code words: the DOUTU, a DOUTI and a DOUTT a sample, HALT */
#define SGX544_SAMPLED_CODE_PER_SAMPLE     2u
#define SGX544_SAMPLED_CODE_FIXED          2u
#define SGX544_SAMPLED_CODE_WORDS(n)       (SGX544_SAMPLED_CODE_PER_SAMPLE * (n) + SGX544_SAMPLED_CODE_FIXED)
#define SGX544_PRIMARY_SAMPLED_WORDS_MAX \
   (SGX544_SAMPLED_DATA_WORDS(SGX544_PDS_SAMPLES_MAX) + \
    SGX544_SAMPLED_CODE_WORDS(SGX544_PDS_SAMPLES_MAX))
/* b27-31 of a primary program's state word: its data words over 4 (the
 * address is the low 27 bits; 0x17000802 for 8 data words, 0x27000802 for 16) */
#define SGX544_PDS_STATE_DATA_MASK         GENMASK(31, 27)
#define SGX544_PDS_STATE_DATA_UNIT_WORDS   4u
/* SGX544_PDS_STATE_ROWS_VAL_PRIMARY is 8 data words in this field: the DOUTI words 3-7 of a primary
 * of up to five iterations. The sixth's (word 8) is past it and would run as code, so a primary of
 * more says its whole 12 */
#define SGX544_PRIMARY_ITERS_IN_ROWS_VAL   5u

/* ---- a sample merged after plain iterations (sgx544_primary_merged) ------
 *
 * A pixel task that iterates several F32 sets and samples one texture at another set's
 * coordinate (sm_jelly's jellyfish: four F32 varyings and the color map; the stock list is
 * four F32 entries, then a plain sample of four registers): the plain sets' DOUTIs as an
 * iterating primary's (data words 3 on, their MOVS words), the last set's DOUTI the
 * iterate-and-sample word of round 47 (its F32 form, MOVS b4-5 the set's registers less one,
 * b6-7 the texel's), then a DOUTT of the texture's four words from data word 8 (src1 row 2,
 * then src2 row 2: DS0 words 4, 5 and DS1 words 4, 5, as the first DOUTT reads row 1's), its
 * b4-5 the F32 return. The texel lands in the four pa registers after every iteration's.
 */
#define SGX544_MERGED_PLAIN_MAX            (SGX544_PRIMARY_DOUTIS_MAX - 1u)
#define SGX544_MERGED_TEX_WORD             8u
#define SGX544_MERGED_DATA_WORDS           12u
#define SGX544_MERGED_CODE_FIXED           4u  /* the DOUTU, the merged DOUTI, the DOUTT, HALT */
#define SGX544_PRIMARY_MERGED_WORDS_MAX \
   (SGX544_MERGED_DATA_WORDS + SGX544_MERGED_CODE_FIXED + SGX544_MERGED_PLAIN_MAX)
#define SGX544_PDS_RAW_DOUTT_ROW2          0x07082004u /* data words 8-11 */
#define SGX544_PDS_DOUTI_TEXEL_REGS_MASK   GENMASK(7, 6) /* the merged DOUTI: texel registers - 1 */
#define SGX544_PDS_DOUTT_RETURN_MASK       GENMASK(5, 4)
#define SGX544_PDS_DOUTT_RETURN_VAL_F32    3u

/* ---- the pixel-event program -------------------------------------------- */

/*
 * 12 data words (3 rows) then 13 code words: words 0 and 4 the end-of-tile
 * task's DOUTU word 0, word 2 the end-of-render task's, words 6-11 the in0
 * path's constants (the blit's copy_words[]).
 */
#define SGX544_PE_DATA_WORDS               12u
#define SGX544_PE_CODE_WORDS               13u
#define SGX544_PE_WORDS                    (SGX544_PE_DATA_WORDS + SGX544_PE_CODE_WORDS)
#define SGX544_PE_ROWS                     3u
#define SGX544_PE_EOT_WORD                 0u
#define SGX544_PE_EOR_WORD                 2u
#define SGX544_PE_EOT_AGAIN_WORD           4u
#define SGX544_PE_W6_WORD                  6u
#define SGX544_PE_W6_RAW                   0x00020000u /* not read by the program */
#define SGX544_PE_IN0_MASK_WORD            7u
#define SGX544_PE_IN0_RAW_MASK             0xfffeffffu /* in0 with b16 clear */
#define SGX544_PE_IN1_TEST_WORD            8u
#define SGX544_PE_IN1_RAW_TEST             0x00000100u /* in1's b8, tested */
#define SGX544_PE_W9_WORD                  9u
#define SGX544_PE_W9_RAW                   0x00030000u /* not read by the program */
#define SGX544_PE_IN0_OR_WORD              10u
#define SGX544_PE_IN0_RAW_OR               0x00020000u /* ORed into in0's word */
/*
 * The render's form of the program (sgx544-observed.md 5: the render's data against the
 * transfer's, which ours used for both). Word 4, the third path's
 * task (neither cc3 nor cc4), names a task that only ends (sgx544_end_task: 0 temporaries,
 * `phas.i #0, #0 [end wait=7]`) in place of a second end-of-tile store; word 6 is 0; the
 * third path's DOUTU takes its third word from src2 row 1, not row 0; word 2 names a second
 * store task, the end-of-tile task with r4 = 1 and r5 = 0 and 4 temporaries
 * (sgx544_store2_task).
 */
#define SGX544_PE_W6_RAW_RENDER            0x00000000u
#define SGX544_PDS_MOVS_SRC2_VAL_ROW0      0u
#define SGX544_PDS_MOVS_SRC2_VAL_ROW1      1u

/* ---- the end-of-tile task ----------------------------------------------- */

/*
 * fa440700, then limm r0-r5 [skipinv], then the emit to the PBE that ends
 * the task. r0 the control word, r1 the destination, r2 0x1f, r3 0, r4 0,
 * r5 the extents.
 */
#define SGX544_EOT_REGS                    6u
#define SGX544_EOT_TEMPS                   SGX544_EOT_REGS
/*
 * r0: b20-23 the channel order the emit writes o0 in. The render form's other
 * bits are 0x00010000.
 *  - 0 stores o0 as it is: a pack of B, G, R, A into bytes 0-3 landed as
 *    0xAARRGGBB (sgx544-a31.md, "Sixteenth round", run c9, r0 0x00010000).
 *  - 3 stores o0 rotated left by 8 bits: the same pack landed a byte
 *    rotated (run c8), and limm o0, #0x12345678 stored 0x34567812
 *    ("Twenty-first round", g29). It suits the sampled copy, whose texel
 *    arrives a byte rotated.
 * A frame's programs write the target's BGRA8888 word (the clear's limm, the
 * compiler's pack), so its end-of-tile order is 0 (SGX544_EOT_R0_CHAN_VAL_
 * TARGET); sgx544_o0_word() is the word o0 needs for a stored word.
 */
#define SGX544_EOT_R0_CHAN_MASK            GENMASK(23, 20)
#define SGX544_EOT_R0_CHAN_VAL_DIRECT      0u
#define SGX544_EOT_R0_CHAN_VAL_ROTL8       3u
#define SGX544_EOT_R0_CHAN_VAL_TARGET      SGX544_EOT_R0_CHAN_VAL_DIRECT
#define SGX544_EOT_CHAN_ROTL8_BITS         8u
#define SGX544_EOT_R0_RAW_RENDER_LAYOUT    0x00010000u /* not understood */
/* r2: the destination's pitch, pixels / 2 - 1 (0x1f for 64, 0x3f for 128:
 * sgx544-a31.md, "Fifteenth round"; the field's width inferred) */
#define SGX544_EOT_R2_HALF_PITCH_MASK      GENMASK(15, 0)
#define SGX544_EOT_R5_WIDTH_MASK           GENMASK(11, 0)  /* width - 1 */
#define SGX544_EOT_R5_HEIGHT_MASK          GENMASK(23, 12) /* height - 1 */
/*
 * The emit: the event task's emit (00c00082 fb20b108) with l21-25 = 25,
 * l16-20 clear, and its high word's low half 0x0002.
 */
#define SGX544_EMIT_LO_RAW_EVENT           0x00c00082u
#define SGX544_EMIT_HI_RAW_EVENT           0xfb20b108u
#define SGX544_EMIT_LO_L_MASK              GENMASK(25, 21)
#define SGX544_EMIT_LO_L_VAL_PBE           25u
/* b22, in that field: the store averages each pixel's four samples */
#define SGX544_EMIT_LO_RESOLVE_SHIFT       22
#define SGX544_EMIT_LO_RESOLVE_FLAG        BIT(SGX544_EMIT_LO_RESOLVE_SHIFT)
#define SGX544_EMIT_LO_RPT_MASK            GENMASK(20, 16)
/* The end-of-tile emit's high word: 0xfb240000, the copy's per-tile
 * emit and every working TA render of the blit (hia=0xfb240000). The
 * event's high half with low half 0x0002 (0xfb200002) is a --copy run's
 * (C 2026-12-15; the change alone untested). */
#define SGX544_EMIT_HI_RAW_PBE             0xfb240000u

/*
 * Several targets from one end-of-tile task (sgx544-a31.md "Several color targets on the A31",
 * settled 2026-12-27): every PBE emit stores the pixel program's o0, each in its own r0 format,
 * r1 base, r2 pitch and r5 extents. Every emit but the last has r5 b31 set and its high word's
 * end bit (b18) clear; an even count of emits a tile never completes, so an even count of
 * targets is padded with an empty emit (r4 1, r5 0: SGX544_STORE2_*) that ends the task. Five
 * emits a tile completed; six (even) did not and seven are not run, so at most five.
 */
#define SGX544_EMIT_HI_END_SHIFT           18
#define SGX544_EMIT_HI_END_FLAG            BIT(SGX544_EMIT_HI_END_SHIFT)
#define SGX544_EOT_R5_MORE_SHIFT           31
#define SGX544_EOT_R5_MORE_FLAG            BIT(SGX544_EOT_R5_MORE_SHIFT)
#define SGX544_EOT_EMITS_MAX               5u

/*
 * The end-of-render task (the pixel event's second path): limm r0 and r1
 * to 0, then this emit. Not understood; the copy that completes runs it.
 */
#define SGX544_EOR_REGS                    2u
#define SGX544_EOR_EMIT_LO_RAW             0x81200000u
#define SGX544_EOR_EMIT_HI_RAW             0xfb260000u

/*
 * The second store task (the stock render's pixel-event word 2): the end-of-tile
 * task's words with r4 = 1 and r5 = 0, started with 4 temporaries. What r4 and r5
 * mean here is not known.
 */
#define SGX544_STORE2_R4_RAW               0x00000001u
#define SGX544_STORE2_R5_RAW               0x00000000u
#define SGX544_STORE2_TEMPS                4u

/* ---- the TA stage: the VDM stream -------------------------------------- */

/*
 * Sources: the blit's --ta draw=1 render (ta_build(), ta_draw_stream(),
 * ta_wk_pds(), ta_draw_vpds(), ta_draw_vtask(), ta_draw_stask(), ta_task())
 * that bins and renders one triangle, 1326 pixels, as a render job of a
 * draw kick and a closing kick (sgx544-a31.md, "TA bring-up", rounds 12
 * and 14), and STATE.md section 2 for the SGX545's VDM words.
 *
 * An entry's first word: its type, and for an entry that names a PDS
 * program the program's address in 16-byte units.
 */
#define SGX544_VDM_TYPE_MASK               GENMASK(31, 28)
#define SGX544_VDM_TYPE_VAL_STATE          4u
#define SGX544_VDM_TYPE_VAL_TERMINATE      6u
#define SGX544_VDM_TYPE_VAL_END            0xcu
#define SGX544_VDM_PDS_ADDR_MASK           GENMASK(27, 0)
#define SGX544_VDM_PDS_ADDR_UNIT_BYTES     16u
/*
 * A state or terminate entry's second word: the program's data in 2-dword
 * rows (b26-31), the TA state buffer's index (b13-15), and the state
 * block's size in 4-dword units (b0 on: 1 for 4 words, 3 for 12 and 5 for 18,
 * sgx544-a31.md round 34; its width is inferred).
 */
#define SGX544_VDM_STATE_ROWS_MASK         GENMASK(31, 26)
#define SGX544_VDM_STATE_ROW_DWORDS        2u
#define SGX544_VDM_STATE_INDEX_MASK        GENMASK(15, 13)
#define SGX544_VDM_STATE_SIZE_MASK         GENMASK(3, 0)
#define SGX544_VDM_STATE_SIZE_UNIT_DWORDS  4u
/* b9, b17 and b25 of every working entry that updates the TA's state. Not
 * understood. */
#define SGX544_VDM_STATE_RAW_TA_BLOCK      0x02020200u
/* b8 of the working frame's empty update. Not understood. */
#define SGX544_VDM_STATE_RAW_EMPTY         0x00000100u
#define SGX544_VDM_STATE_INDEX_VAL_BLOCK   1u  /* a draw's block, the terminate */
#define SGX544_VDM_STATE_INDEX_VAL_EMPTY   7u
/* The terminate frame's three updates name indices 2 to 4, size 1, as the
 * working frame's do. */
#define SGX544_VDM_UPDATE_INDEX_FIRST      2u
#define SGX544_VDM_UPDATE_INDEX_LAST       4u
#define SGX544_VDM_WK_SIZE_VAL             1u
#define SGX544_VDM_ENTRY_WORDS             2u
#define SGX544_VDM_RAW_END                 0xc0000000u

/*
 * The draw entry (six words). Word 0: the working draw's triangle list
 * bits, then the index count (its width is the SGX545's INDEX_LIST0
 * count, inferred). Word 1: the index list's address; b24 of word 2 clear
 * reads 16-bit indices (the SGX545's index_32bit; inferred). Word 2: the
 * batch, (vertices - 1) << 28. Word 3: the largest index. Word 4: vertices
 * per vertex task - 1, then the vertex PDS program's address in 16-byte
 * units. Word 5: the vertex program's data rows (16 bytes each), the
 * vertex task's register window (the IN field: its size in registers,
 * which is the attribute dwords per vertex plus the program's temporaries,
 * not the input count alone; with too small a window the temporaries are
 * lost or alias the attributes; sgx544-a31.md round 30), b22-23, and the
 * output field.
 */
/* The window above this is refused. 32 ran (kmscube's lit vertex
 * program: 12 attribute dwords + 20 temporaries, sgx544-a31.md round 37);
 * 36/40 confirmed on hardware (dEQP draws of 36 and 40 registers draw right),
 * and 52, 56, 60 and 64 by sgx_tri544 window=10..13 (8 attribute dwords + 44,
 * 48, 52 and 56 temporaries, every one live at once, the color rebuilt from
 * all of them). */
#define SGX544_VDM_DRAW_WINDOW_REGS_MAX    64u

#define SGX544_VDM_DRAW_WORDS              6u
#define SGX544_VDM_DRAW_W0_RAW_TRIANGLES   0x81c00000u
#define SGX544_VDM_DRAW_W0_COUNT_MASK      GENMASK(21, 0)
/* The primitive, the SGX545's INDEX_LIST0 field (STATE.md "Lines and points"): b26-27, 0 a
 * triangle list, 1 a line list, 2 a point list (sgx544-a31.md "Points and lines"). A point
 * list sent as prim 0 with a point's state times the GPU out */
#define SGX544_VDM_DRAW_W0_PRIM_MASK       GENMASK(27, 26)
#define SGX544_VDM_DRAW_PRIM_VAL_TRIANGLES 0u
#define SGX544_VDM_DRAW_PRIM_VAL_LINES     1u
#define SGX544_VDM_DRAW_PRIM_VAL_POINTS    2u
#define SGX544_VDM_DRAW_W2_BATCH_MASK      GENMASK(31, 28)
#define SGX544_VDM_DRAW_BATCH_VERTICES     8u
#define SGX544_VDM_DRAW_W3_RAW_MAX_INDEX   0x003fffffu
#define SGX544_VDM_DRAW_W4_VPT_MASK        GENMASK(31, 28)
#define SGX544_VDM_DRAW_VERTICES_PER_TASK  8u
#define SGX544_VDM_DRAW_INFO_ROWS_MASK     GENMASK(6, 0)
#define SGX544_VDM_DRAW_INFO_IN_MASK       GENMASK(21, 7)
#define SGX544_VDM_DRAW_INFO_B22_MASK      GENMASK(23, 22)
#define SGX544_VDM_DRAW_INFO_B22_VAL       2u  /* the working draw's; not understood */
#define SGX544_VDM_DRAW_INFO_OUT_MASK      GENMASK(31, 24)
/* The working draw's output field for o0-o7 under the output select
 * SGX544_TA_BLOCK_OUTSEL_RAW_POS_COLOR: 5 (8, the dword count, also
 * works). With the outputs as sets it is twice the output dwords in fours,
 * plus 1: 3 for 4 dwords, 5 for 6 or 8, 7 for 10 or 12 (sgx544-a31.md round
 * 34; round 33's 6 for 12 dwords also ran; 12, the dword count, gave the
 * second vertex its neighbor's outputs). */
#define SGX544_VDM_DRAW_INFO_OUT_VAL_POS_COLOR 5u
#define SGX544_VDM_DRAW_INFO_OUT_DWORDS_PER_UNIT 4u
#define SGX544_VDM_DRAW_INFO_OUT_UNITS_SCALE 2u
#define SGX544_VDM_DRAW_INFO_OUT_UNITS_BIAS 1u
/* Vertices per vertex task with the outputs as sets: this many output
 * dwords' worth over the outputs in fours, at most 16 (10 at 10-12 dwords,
 * 16 at 4-8: round 34). The color form keeps the working draw's 8. */
#define SGX544_VDM_DRAW_VPT_DWORDS_BUDGET  128u
#define SGX544_VDM_DRAW_VPT_MAX            16u
#define SGX544_INDEX_BYTES                 2u

/* ---- the TA stage: the state block a draw's state task emits ---------- */

/*
 * Eighteen words, the groups in the header's bit order (STATE.md section
 * 3; sgx544-a31.md round 36, the draws' block, header 0xdf43): the header,
 * ISP words A and B, the object's three PDS words (secondary, pixel control,
 * primary), the viewport (six f32: x offset, x scale, y offset, y scale,
 * z offset, z scale), one zero word, the output select, the W clamp, the
 * MTE control and two TSP words. The vertex program hands the TA clip
 * coordinates; the TA divides by w and applies the viewport.
 */
#define SGX544_TA_BLOCK_WORDS              18u
#define SGX544_TA_BLOCK_HDR_WORD           0u
#define SGX544_TA_BLOCK_RAW_HDR            0x0000df43u
/*
 * The header names the groups that follow (STATE.md section 3): b6 the PDS
 * group alone is the short block a later draw of a frame sends when only its
 * programs differ from the last draw's; the TA keeps the other groups from
 * the earlier block (sgx544-a31.md round 34: header 0x0040, 4 words).
 */
#define SGX544_TA_BLOCK_HDR_PDS_SHIFT      6
#define SGX544_TA_BLOCK_HDR_PDS_FLAG       BIT(SGX544_TA_BLOCK_HDR_PDS_SHIFT)
/*
 * The stencil groups (STATE.md section 3, the SGX545's order): b2 the ISP C word after A and
 * B; b3-5 the second face's A, B and C words after it (two-sided stencil). With them the
 * block grows by one word or four, and every later group moves down: the block as built
 * (SGX544_TA_BLOCK_WORDS, the word numbers below) goes out through sgx544_ta_block_isp.
 */
#define SGX544_TA_BLOCK_HDR_ISPC_SHIFT     2
#define SGX544_TA_BLOCK_HDR_ISPC_FLAG      BIT(SGX544_TA_BLOCK_HDR_ISPC_SHIFT)
#define SGX544_TA_BLOCK_HDR_ISPA2_SHIFT    3
#define SGX544_TA_BLOCK_HDR_ISPA2_FLAG     BIT(SGX544_TA_BLOCK_HDR_ISPA2_SHIFT)
#define SGX544_TA_BLOCK_HDR_ISPB2_SHIFT    4
#define SGX544_TA_BLOCK_HDR_ISPB2_FLAG     BIT(SGX544_TA_BLOCK_HDR_ISPB2_SHIFT)
#define SGX544_TA_BLOCK_HDR_ISPC2_SHIFT    5
#define SGX544_TA_BLOCK_HDR_ISPC2_FLAG     BIT(SGX544_TA_BLOCK_HDR_ISPC2_SHIFT)
/* the groups before the PDS group: header b0-5 */
#define SGX544_TA_BLOCK_HDR_ISP_MASK       GENMASK(5, 0)
#define SGX544_TA_BLOCK_STENCIL_WORDS      1u  /* the ISP C word */
#define SGX544_TA_BLOCK_FACE2_WORDS        3u  /* the second face's A, B and C */
#define SGX544_TA_BLOCK_WORDS_MAX          (SGX544_TA_BLOCK_WORDS + SGX544_TA_BLOCK_STENCIL_WORDS + \
                                            SGX544_TA_BLOCK_FACE2_WORDS)
#define SGX544_TA_SHORT_BLOCK_WORDS        4u  /* the header, the 3 PDS words */
#define SGX544_TA_BLOCK_ISPA_WORD          1u
#define SGX544_TA_BLOCK_ISPB_WORD          2u
#define SGX544_TA_BLOCK_PDS_WORD           3u  /* the object's PDS words, 3 */
#define SGX544_TA_BLOCK_VIEWPORT_WORD      6u  /* six words */
#define SGX544_TA_BLOCK_VIEWPORT_WORDS     6u
#define SGX544_TA_BLOCK_ZERO_WORD          12u /* 0 in every draw seen */
#define SGX544_TA_BLOCK_OUTSEL_WORD        13u
/* The working output select: o0-o3 the position, b11 o4-o7 packed into one
 * color dword (the object's format 0x42). Copied, not understood. */
#define SGX544_TA_BLOCK_OUTSEL_RAW_POS_COLOR 0x08001800u
/* The same select with b11 clear: o4-o7 are set 0, four f32 a vertex (the
 * object's format 0x45: 1/w, then the set), which a DOUTI iterates (sgx544-a31.md
 * round 13, c4-fset and c7-pa0: pa0 interpolated). */
#define SGX544_TA_BLOCK_OUTSEL_RAW_POS_SET0 0x08001000u
/* The select of a vertex program's outputs as sets: the output dwords at
 * b24-31, b12 as every working select has it; o4 on are the sets in order,
 * each as wide as the set sizes word says, not padded (round 34: 4, 6, 8, 10
 * and 12 dwords) */
#define SGX544_TA_BLOCK_OUTSEL_DWORDS_MASK GENMASK(31, 24)
#define SGX544_TA_BLOCK_OUTSEL_RAW_SETS    0x00001000u
/* b8: the last output dword is the point size (f32), counted in the dwords; the SGX545's bit
 * (sgx544-a31.md "Points and lines") */
#define SGX544_TA_BLOCK_OUTSEL_PSIZE_SHIFT 8
#define SGX544_TA_BLOCK_OUTSEL_PSIZE_FLAG  BIT(SGX544_TA_BLOCK_OUTSEL_PSIZE_SHIFT)
/* the output registers that select reads, o0-o7; the blit's working vertex
 * task writes every one */
#define SGX544_TA_VERTEX_OUT_REGS          8u
/*
 * Word 16: each coordinate set's size, 3 bits a set from set 0 at b0. The
 * TA writes the object's sets word from it (2 bits a set), and a DOUTI
 * iterating more components than the set has reads 0 for z and 1 for w.
 * Run on set 0 (sgx544-a31.md round 33): 3 three components (sets word 1),
 * 7 four (3); 5 a z of 0 (2). Two sets of four, 0x3f (sets word 0xf). Two
 * components are 1 (round 34: vec2 1, vec4 + vec2 0xf; round 33's 4 and 6
 * also gave two, sets word 0).
 */
#define SGX544_TA_BLOCK_TSP_WORD           16u
#define SGX544_TA_BLOCK_TSP_SET_BITS       3u
#define SGX544_TA_BLOCK_TSP_SET_MASK       GENMASK(2, 0)
#define SGX544_TA_BLOCK_TSP_VAL_2          1u
#define SGX544_TA_BLOCK_TSP_VAL_3          3u
#define SGX544_TA_BLOCK_TSP_VAL_4          7u
/* the W clamp: w below it is taken as it (about 1e-5, every draw's) */
#define SGX544_TA_BLOCK_WCLAMP_WORD        14u
#define SGX544_TA_BLOCK_WCLAMP_RAW         0x3727c5acu
/*
 * The MTE control. 0x00088000 is every draw's (round 36). b0-1 the cull:
 * the winding the TA drops as the target's memory has it (y down the
 * rows, after the viewport), 1 the clockwise triangles, 2 the
 * counter-clockwise ones (rounds 36 and 38).
 * b16, the clear object's mode, passes positions through as window
 * coordinates and culls nothing; with b16 the viewport group is not used
 * (rounds 35-36).
 */
#define SGX544_TA_BLOCK_MTE_WORD           15u
#define SGX544_TA_BLOCK_MTE_RAW            0x00088000u
#define SGX544_TA_BLOCK_MTE_CULL_MASK      GENMASK(1, 0)
#define SGX544_TA_BLOCK_MTE_CULL_VAL_NONE  0u
#define SGX544_TA_BLOCK_MTE_CULL_VAL_CW    1u
#define SGX544_TA_BLOCK_MTE_CULL_VAL_CCW   2u

/* ---- the TA stage: its PDS programs ------------------------------------ */

/*
 * The working frame's terminate and state-update programs (16 words): two
 * DOUTAs and a DOUTU, data rows 0 (DOUTA 0's value and control), 1 (DOUTA
 * 1's) and 2 (the task's DOUTU word 0), code from word 12.
 */
#define SGX544_TA_WK_PDS_DATA_ROWS         3u
#define SGX544_TA_WK_PDS_CODE_WORDS        4u
#define SGX544_TA_WK_PDS_WORDS             (SGX544_PDS_ROW_WORDS * SGX544_TA_WK_PDS_DATA_ROWS + \
                                            SGX544_TA_WK_PDS_CODE_WORDS)
#define SGX544_TA_WK_DOUTA0_ROW            0u
#define SGX544_TA_WK_DOUTA1_ROW            1u
#define SGX544_TA_WK_TASK_ROW              2u
/* The terminate's DOUTA values: pa0 0x2000 (not understood), pa1 the
 * region bound, the last tile's column << 16 | its row. */
#define SGX544_TA_TERM_RAW_PA0             0x00002000u
#define SGX544_TA_BOUND_X_MASK             GENMASK(31, 16)
#define SGX544_TA_BOUND_Y_MASK             GENMASK(15, 0)
/* The state update's first DOUTA value. Not understood. */
#define SGX544_TA_UPDATE_RAW_PA0           0x00000800u
/* The second DOUTA's control word, both programs. Not understood. */
#define SGX544_TA_DOUTA_RAW_CTL            0x00000100u
/* The working DOUTAs' src2 field. */
#define SGX544_PDS_MOVS_SRC2_VAL_DOUTA     24u
/* A one-row program: DOUTU of row 0, HALT (the empty update, a draw's
 * state update). */
#define SGX544_TA_DOUTU_PDS_DATA_ROWS      1u
#define SGX544_TA_DOUTU_PDS_WORDS          (SGX544_PDS_ROW_WORDS * SGX544_TA_DOUTU_PDS_DATA_ROWS + 2u)

/*
 * The vertex program: per attribute stream k, DS0 row k = (the stream's
 * address, the DMA control), DS1 word k = its stride; then the vertex
 * task's DOUTU word 0 in DS0 row n. Code, per stream: MUL16 of in0 (the
 * index) by the stride into DS1 word 0x32 + 2k, then the .x2 DOUTD of row
 * k, which adds src2's first word (that product) to the address; then the
 * closing DOUTU, HALT. Source rows are 2 dwords of a bank on this core
 * (sgx544-a31.md, "Twelfth round"). Every stream is the same words again,
 * one data row and two code words each (eight seen, round 47).
 */
#define SGX544_PDS_OP_VAL_MUL16            0x6u
#define SGX544_PDS_ALU_SRC1_VAL_IN0_LO     0x80u  /* in0's low half */
#define SGX544_PDS_ALU_DST_VAL_DS1         0x40u  /* + n: DS1 word n */
#define SGX544_PDS_SRC_ROW_DWORDS          2u
#define SGX544_PDS_VTX_DS1_TMP_FIRST       0x32u
#define SGX544_PDS_VTX_DS1_TMP_STRIDE      2u
/* the products' DS1 words, reused in turn: stream k writes word
 * TMP_FIRST + TMP_STRIDE * (k % TMPS), its DOUTD reading it at once */
#define SGX544_PDS_VTX_DS1_TMPS            4u
/* A masked stream's index (sgx544_vertex_stream index_mask): LOGIC AND of in0 (S1, as the
 * pixel-event program reads it) with the mask's DS1 word into DS0 word 0x30, which the MUL16
 * then reads as S1 0x60 (its low half): the pixel-event program's operand forms. */
#define SGX544_PDS_VTX_INDEX_TMP_DST       0x30u /* U: ds0[0x30] */
#define SGX544_PDS_VTX_INDEX_TMP_S1        0x60u /* S1: ds0[0x30]'s low half */
#define SGX544_PDS_MOVS_DEST_VAL_DOUTD     3u
/* The .x2 MOVS: b24-27 set and op 2. */
#define SGX544_PDS_MOVS_OPCC_MASK          GENMASK(31, 24)
#define SGX544_PDS_MOVS_RAW_X2             0x2f000000u
#define SGX544_PDS_DOUTD_SEL3_VAL          1u
/* The closing vertex DOUTU: condition 3, selects (0, 0, 3, 3), b4 of the
 * destination set (the hardware's working draw's form). */
#define SGX544_PDS_DOUTU_CC_VAL_VERTEX     3u
#define SGX544_PDS_DOUTU_SEL3_VAL_VERTEX   3u
#define SGX544_PDS_MOVS_DEST_B4_SHIFT      4
#define SGX544_PDS_MOVS_DEST_B4_FLAG       BIT(SGX544_PDS_MOVS_DEST_B4_SHIFT)
/* The DMA control: dwords - 1, the first PA register (widths inferred). */
#define SGX544_PDS_DOUTD_CTL_DWORDS_MASK   GENMASK(7, 0)
#define SGX544_PDS_DOUTD_CTL_REG_MASK      GENMASK(15, 8)
#define SGX544_PDS_DOUTD_DWORDS_MAX        16u /* 4 and 8 run */

/* A vertex-side DOUTU word 0: the code offset in 8-byte units, b4-23 (the
 * pixel side's is in bytes). */
#define SGX544_VTX_DOUTU_W0_OFFSET_MASK    GENMASK(23, 4)
#define SGX544_VTX_DOUTU_OFFSET_UNIT_BYTES 8u

/* ---- the TA stage: its USSE2 tasks ------------------------------------- */

/* phas.i's [end] (high word b19): the empty update's task, alone. */
#define SGX544_PHAS_HI_END_SHIFT           19
#define SGX544_PHAS_HI_END_FLAG            BIT(SGX544_PHAS_HI_END_SHIFT)
/* phas.i's next-phase pc (low word b0-17), in instructions from the task's code base window
 * (a discarding pixel program's phase 1, sgxws_upload_usse2) */
#define SGX544_PHAS_LO_PC_MASK             GENMASK(17, 0)
/* the code base window when the kernel names none: 512 KiB */
#define SGX544_USSE_WINDOW_LOG2_DEFAULT    19u
/* the kill's two sa test words in a discarding draw (usse2-isa.md "discard"): values
 * found to work on the hardware. As the SGX545's depth and alpha words they test nothing that works
 * (always-pass would be 0xe00f and 0xee00), and every pixel with p1 true survives, so only the
 * predicate kills (sgx544-observed.md 4) */
#define SGX544_KILL_SA_DEPTH_RAW           0x0000e008u
#define SGX544_KILL_SA_ALPHA_RAW           0x00000000u
#define SGX544_KILL_SA_WORDS               2u
/* The TA emits assemble from sgx2.xml's emit form: the state task ends
 * with emit.t1 o0, #0, #0 [end f3_20], the vertex task with
 * emit.t1 r0, #0, #0 [end f12 f3_20] (sgx_frame544.c). */
/* The terminate task's one move: or o0, pa0, #0 with a repeat and b21,
 * b23 of the high word set (the working task's; sgx2.xml's or [rpt=2]
 * leaves those two bits clear, so the word is copied). */
#define SGX544_TA_TERM_MOVE_LO_RAW         0xa0000000u
#define SGX544_TA_TERM_MOVE_HI_RAW         0x50a11009u


/* ---- a draw's pixel secondary program: values into sa registers ------------------------- */

/*
 * One DOUTA row per sa register (word 0 the value, word 1 the control: the register number <<
 * 8), then the DOUTU row of the nop task (word 1 the pixel value, 2), then one MOVS to DOUTA per
 * row, one to DOUTU and HALT (sgx544-a31.md, the sa probes of 2026-12-16: sa0 and sa1 confirmed
 * on both cores). The object's pixel control word needs b17 or the values never arrive. A
 * DOUTD (DMA) form faults and is not used.
 */
/* up to 16 ran from 2026-12-16. The limit is the PDS data: the DOUTU row may be row 23 at most
 * (96 data words); with it at row 24 the A31 hung, whatever the number of DOUTAs before it (the
 * padded secondaries of superopt5, 2026-12-28; the vertex PDS's temporaries start in that row,
 * DS0 word 0x30). So 23 values. The registers they name stop at sa31 (SGX_SEC_SA_LAST_REG): a
 * DOUTA to sa32 or past it is not seen by the pixel task, and does not wrap to sa0 */
#define SGX544_SECONDARY_SA_MAX            23u
#define SGX544_DOUTA_CTL_REG_SHIFT         8u
#define SGX544_PCTL_SECONDARY_FLAG         BITFIELD_BIT(17)
#define SGX544_PIXEL_SECONDARY_WORDS(n)    (SGX544_PDS_ROW_WORDS * ((n) + 1u) + (n) + 2u)
#define SGX544_PIXEL_SECONDARY_WORDS_MAX   SGX544_PIXEL_SECONDARY_WORDS(SGX544_SECONDARY_SA_MAX)
/* its data words (the DOUTA rows and the DOUTU row), which its state word must declare
 * (b27-31, sgx544_pds_sized_word): left 0, a program of more than one row faulted in the PDS
 * at an address made from its second row (mat4_fragment, the blit's --probe-page-sa,
 * 2026-12-17), as the PDS ran past the data it was told of. The stock frames' state words
 * carry the size for 4, 8 and 16 data words. */
#define SGX544_PIXEL_SECONDARY_DATA_WORDS(n) (SGX544_PDS_ROW_WORDS * ((n) + 1u))

#endif
