/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * sgx_frame544.c's words against the reference client's, for a 64x64 clear
 * (2 x 2 tiles of 32). Every golden array is what a code path of
 * drm/tests/powervr_sgx_blit.c (the blit) builds for the same frame, with
 * tools/tex/sgxtex.c where the blit calls it; each array names its path.
 * The blit line they come from, piece by piece:
 *
 *   powervr_sgx_blit -c -b pctl --ta=wk=1,r3d=1,arr=2,st=2,notA=1 \
 *       --copy --pe3=r0a=0x310000,r4a=0,loa=0x03200082,hia=0xfb240000
 *
 * (the 3D-only render; the pixel event and its end-of-render task are
 * --copy's, the end-of-tile task the render form), with the clear's pixel
 * task and primary program from `-c -t 0 --pix=8`, the blit's limm o0
 * clear, in place of --copy's sampled one.
 *
 * The TA stage (test_ta) mirrors the blit's render job that draws one
 * triangle, 1326 pixels on the tablet (sgx544-a31.md, round 14, j1-draw):
 *
 *   powervr_sgx_blit --ta=wk=1,r3d=1,arr=1,st=2,draw=1,vtask=0,vdoutu=1, \
 *       vx2=1,vfmt=1,vz=1.0,sb8=0x08001800,sb9=0x00010000,sb10=0,sb11=0, \
 *       tri=8:8:60:8:8:60,opri=1,rj=2
 *
 * its words from ta_build() (the terminate frame, the fixed programs),
 * ta_draw_stream(), ta_draw_vpds(), ta_draw_vtask() and ta_draw_stask(),
 * laid out as the blit lays them: the TA task object (terminate task at
 * +0, empty task +0x200, vertex task +0x400, state task +0x600), the TA
 * PDS object (terminate +0x200, state update +0x240, empty update +0x280,
 * the draw's state program +0x300, its vertex program +0x340), the stream
 * at the block + 0x2000, the index list at the vertex buffer + 0x100.
 *
 * A word that holds a device address depends on where the buffers land, so
 * it is compared under a mask (0 in the golden array, its bit clear in the
 * mask array), and checked apart against the blit's formula for the
 * addresses the test chose.
 */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "util/macros.h"

#include "sgx_frame544.h"
#include "sgx2_isa.h"

static int failures;

#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

/* The words of got against want, skipping the words whose skip bit is set. */
static void
compare(const char *what, const uint32_t *got, unsigned n_got, const uint32_t *want,
        unsigned n_want, const uint64_t *skip)
{
   if (n_got != n_want) {
      printf("FAIL %s: %u words, want %u\n", what, n_got, n_want);
      failures++;
      return;
   }
   for (unsigned i = 0; i < n_want; i++) {
      if (skip && (skip[i / 64] >> (i % 64) & 1))
         continue;
      if (got[i] != want[i]) {
         printf("FAIL %s: word %u is %08x, want %08x\n", what, i, got[i], want[i]);
         failures++;
         return;
      }
   }
   printf("ok   %s (%u words)\n", what, n_want);
}

static void
check(const char *what, uint32_t got, uint32_t want)
{
   if (got != want) {
      printf("FAIL %s: %08x, want %08x\n", what, got, want);
      failures++;
   } else {
      printf("ok   %s\n", what);
   }
}

/* ---- the addresses the test places the frame at (only masked words and
 * the formula checks depend on them) ---- */

#define T_BG_BLOCK      0x10123000u
#define T_BLOCK         0x10140000u /* the blit's ta_blk: headers at +0 */
#define T_STREAMS       (T_BLOCK + 0x3800u)
#define T_OBJECT        (T_BLOCK + 0x4800u)
#define T_PDS_SEC       0x2e001000u
#define T_PDS_EVENT     0x2e001040u
#define T_PDS_PRI       0x2e002000u
#define T_USE_HEAP      0x37000000u
#define T_USE_NOP       0x370000c0u
#define T_USE_PIXEL     0x37021000u
#define T_USE_EOT       0x37000200u
#define T_USE_EOR       0x37000300u
#define T_TARGET        0x10200000u
#define T_COLOR        0xff00ff00u /* the blit's CLEAR_COLOR */
/* blue as the BGRA8888 word (0xAARRGGBB), and that word rotated right 8 */
#define T_BLUE_BGRA     0xff0000ffu
#define T_BLUE_ROTR8    0xffff0000u
/* sgx544-a31.md round 21, g29: the limm o0 value and the word stored */
#define T_G29_LIMM      0x12345678u
#define T_G29_STORED    0x34567812u
#define T_SIZE_PX       64u
#define T_WINDOW_LOG2   19u

static const struct sgx544_code_heap t_code = {
   .base = T_USE_HEAP, .window_log2 = T_WINDOW_LOG2, .base_index = 0,
};

/* ---- golden words ---- */

/* sgxtex_blit_bg() under the blit's set_core() for the SGX544 with
 * -b pctl (word 1 0x0801e000, which pctl_window_sized() leaves as it is for
 * a task of no temporaries); words 0 and 2 are addresses. */
static const uint32_t gold_bg[SGX544_BG_WORDS] = {
   0x00000000, 0x0801e000, 0x00000000, 0x00000000,
   0x00000000, 0x3f800000, 0x00000000, 0x00000000,
   0x3f800000, 0x00000000, 0x00000202, 0x00000000,
   0x00000000, 0x00000000, 0x00000000, 0x00100000,
   0x00001000, 0x00000000, 0x10400010, 0x00000000,
   0x00104000, 0x00001000, 0x00000000, 0x00000000,
};
static const uint64_t skip_bg[1] = {0x5};

/* programs() and secondary(): sgxtex_xctx_secondary() laid out in one
 * 2-dword row; word 0 the nop task's DOUTU word 0. */
static const uint32_t gold_secondary[SGX544_SECONDARY_WORDS] = {
   0x00000000, 0x00000002, 0x00000000, 0x00000000,
   0x070001a5, 0xaf000000,
};
static const uint64_t skip_word0[1] = {0x1};

/* submit() with clr and primary(): sgxtex_clear_pixel_program_temps(use, 0)
 * laid out in three rows, its four code words after. */
static const uint32_t gold_primary[SGX544_PRIMARY_WORDS] = {
   0x00000000, 0x00000002, 0x00000000, 0x00000000,
   0x00000000, 0x00000000, 0x00000000, 0x00000000,
   0x00000000, 0x00000000, 0x00000000, 0x00000000,
   0x070001a5, 0xaf000000, 0x00000000, 0x00000000,
};

/* programs(): the nop task, sgxtex_usse2_nop(w, 1) (no -N). */
static const uint32_t gold_nop[SGX544_NOP_TASK_WORDS] = {
   0x00000000, 0xfa440700, 0x00000000, 0xf8040140,
};

/* The clear's pixel task: fa440700; limm r0, #0xff00ff00 [skipinv];
 * or o0, r0, #0 [skipinv end_guess]; then its 16 nops. */
static const uint32_t gold_clear[SGX544_CLEAR_PROGRAM_WORDS] = {
   0x00000000, 0xfa440700, 0x0000ff00, 0xfca3f180,
   0x20000000, 0x50850009,
   0x00000000, 0xf8000140, 0x00000000, 0xf8000140,
   0x00000000, 0xf8000140, 0x00000000, 0xf8000140,
   0x00000000, 0xf8000140, 0x00000000, 0xf8000140,
   0x00000000, 0xf8000140, 0x00000000, 0xf8000140,
   0x00000000, 0xf8000140, 0x00000000, 0xf8000140,
   0x00000000, 0xf8000140, 0x00000000, 0xf8000140,
   0x00000000, 0xf8000140, 0x00000000, 0xf8000140,
   0x00000000, 0xf8000140, 0x00000000, 0xf8000140,
};

/* eot_emit_words() (-5) with its defaults for a 64x64 target, the same
 * words as pe3_task() for --pe3's task A with bare=1 and the keys above:
 * r0 EOT_R0_RENDER, r1 the destination (an address: words 4-5), r2 0x1f,
 * r3 0, r4 0, r5 63 | 63 << 12, then eot_emit_word(); except r0, which is
 * 0x00010000 (channel order 0, sgx544-a31.md round 16's c9 run) where the
 * blit's is 0x00310000. */
static const uint32_t gold_eot[SGX544_EOT_TASK_WORDS] = {
   0x00000000, 0xfa440700, 0x00010000, 0xfca00000,
   0x00000000, 0x00000000, 0x0040001f, 0xfca00000,
   0x00600000, 0xfca00000, 0x00800000, 0xfca00000,
   0x00a3f03f, 0xfca00000, 0x03200082, 0xfb240000,
};
static const uint64_t skip_eot[1] = {0x30};

/* pe3_task() for task B with copy_defaults()' COPY_TASKS_KEYS: bare=1,
 * r0b=0, r1b=0, nrb=2, lob=0x81200000, hib=0xfb260000. */
static const uint32_t gold_eor[SGX544_EOR_TASK_WORDS] = {
   0x00000000, 0xfa440700, 0x00000000, 0xfca00000,
   0x00200000, 0xfca00000, 0x81200000, 0xfb260000,
};

/* copy_words[]: words 0 and 4 (COPY_A) the end-of-tile task's DOUTU word 0,
 * word 2 (COPY_B) the end-of-render task's, both addresses. */
static const uint32_t gold_pixel_event[SGX544_PE_WORDS] = {
   0x00000000, 0x00000000, 0x00000000, 0x00000000,
   0x00000000, 0x00000000, 0x00020000, 0xfffeffff,
   0x00000100, 0x00030000, 0x00020000, 0x00000000,
   0x93800003, 0x07020185, 0xaf000000, 0x94000006,
   0x07040185, 0xaf000000, 0xcf088230, 0x87600000,
   0xcf800630, 0xc7600830, 0x10000a60, 0x07600b05,
   0xaf000000,
};
static const uint64_t skip_pixel_event[1] = {0x15};

/* ta_build() with arr=2 (the first and last marks), st=2 (one stream per
 * inside tile, 64 bytes apart), nx = ny = 2. Word 1 of each inside entry
 * (entries 0, 1, 4, 5) is its stream's offset from the request base. */
#define T_RGN_WORDS_64 (64u * SGX544_RGN_ENTRY_WORDS) /* 64 x 64: 8 x 8 entries */
static const uint32_t gold_rgn[T_RGN_WORDS_64] = {
   0x04000000, 0x00000000, 0x00000000, 0x00020000, 0x00000000, 0x00000000,
   0x00040200, 0x00000000, 0x00000000, 0x00060200, 0x00000000, 0x00000000,
   0x00000002, 0x00000000, 0x00000000, 0x90020002, 0x00000000, 0x00000000,
   0x00040202, 0x00000000, 0x00000000, 0x00060202, 0x00000000, 0x00000000,
   0x00000204, 0x00000000, 0x00000000, 0x00020204, 0x00000000, 0x00000000,
   0x00040204, 0x00000000, 0x00000000, 0x00060204, 0x00000000, 0x00000000,
   0x00000206, 0x00000000, 0x00000000, 0x00020206, 0x00000000, 0x00000000,
   0x00040206, 0x00000000, 0x00000000, 0x00060206, 0x00000000, 0x00000000,
   0x00001208, 0x00000000, 0x00000000, 0x00021208, 0x00000000, 0x00000000,
   0x00041208, 0x00000000, 0x00000000, 0x00061208, 0x00000000, 0x00000000,
   0x0000120a, 0x00000000, 0x00000000, 0x0002120a, 0x00000000, 0x00000000,
   0x0004120a, 0x00000000, 0x00000000, 0x0006120a, 0x00000000, 0x00000000,
   0x0000120c, 0x00000000, 0x00000000, 0x0002120c, 0x00000000, 0x00000000,
   0x0004120c, 0x00000000, 0x00000000, 0x0006120c, 0x00000000, 0x00000000,
   0x0000120e, 0x00000000, 0x00000000, 0x0002120e, 0x00000000, 0x00000000,
   0x0004120e, 0x00000000, 0x00000000, 0x0006120e, 0x00000000, 0x00000000,
   0x00082200, 0x00000000, 0x00000000, 0x000a2200, 0x00000000, 0x00000000,
   0x000c2200, 0x00000000, 0x00000000, 0x000e2200, 0x00000000, 0x00000000,
   0x00082202, 0x00000000, 0x00000000, 0x000a2202, 0x00000000, 0x00000000,
   0x000c2202, 0x00000000, 0x00000000, 0x000e2202, 0x00000000, 0x00000000,
   0x00082204, 0x00000000, 0x00000000, 0x000a2204, 0x00000000, 0x00000000,
   0x000c2204, 0x00000000, 0x00000000, 0x000e2204, 0x00000000, 0x00000000,
   0x00082206, 0x00000000, 0x00000000, 0x000a2206, 0x00000000, 0x00000000,
   0x000c2206, 0x00000000, 0x00000000, 0x000e2206, 0x00000000, 0x00000000,
   0x00083208, 0x00000000, 0x00000000, 0x000a3208, 0x00000000, 0x00000000,
   0x000c3208, 0x00000000, 0x00000000, 0x000e3208, 0x00000000, 0x00000000,
   0x0008320a, 0x00000000, 0x00000000, 0x000a320a, 0x00000000, 0x00000000,
   0x000c320a, 0x00000000, 0x00000000, 0x000e320a, 0x00000000, 0x00000000,
   0x0008320c, 0x00000000, 0x00000000, 0x000a320c, 0x00000000, 0x00000000,
   0x000c320c, 0x00000000, 0x00000000, 0x000e320c, 0x00000000, 0x00000000,
   0x0008320e, 0x00000000, 0x00000000, 0x000a320e, 0x00000000, 0x00000000,
   0x000c320e, 0x00000000, 0x00000000, 0x000e320e, 0x00000000, 0x00000000,
};
/* word 1 of entries 0, 1, 4 and 5: words 1, 4, 13, 16 */
static const uint64_t skip_rgn[3] = {(1ull << 1) | (1ull << 4) | (1ull << 13) | (1ull << 16)};
static const unsigned rgn_inside[] = {0, 1, 4, 5};

/* submit() with --ta st=2: the stream; word 2 names the object's ISP words. */
static const uint32_t gold_stream[SGX544_STREAM_WORDS] = {
   0x80000002, 0x4488ffff, 0x00000000, 0xc0000000,
};
static const uint64_t skip_stream[1] = {0x4};

/* submit() with --ta st=2: the object, defaults (two TSP words per vertex,
 * 1.0 and the color 0xff4080bf; the clear's ISP words; format 0x42; sets
 * 0x40000000; (0,0) (128,0) (0,128) at z 1.0). Words 0 and 2 are the
 * block's PDS addresses; word 1 the block's 0x0801e000. */
static const uint32_t gold_object[SGX544_OBJ_WORDS] = {
   0x00000000, 0x0801e000, 0x00000000, 0x3f800000,
   0xff4080bf, 0x3f800000, 0xff4080bf, 0x3f800000,
   0xff4080bf, 0x01d00200, 0x0000f000, 0x4a304a30,
   0x00000042, 0x40000000, 0x40004000, 0x3f800000,
   0x48004000, 0x3f800000, 0x40004800, 0x3f800000,
};
#define OBJ_TSP_COLOR_DEFAULT 0xff4080bfu /* the blit's OBJ_TSP_COLOR_RAW_DEFAULT */

/* ---- the TA stage's places (the blit's ta_use, ta_pds, ta_vb) ---- */

#define T_VUSE_HEAP     0x38000000u /* the USSE vertex heap */
#define T_VUSE_INDEX    10u         /* its first code base (the blit's 10) */
#define T_VWINDOW_LOG2  23u         /* the SGX544's code window */
#define T_TA_USE        0x38001000u /* ta_use */
#define T_TA_PDS        0x2f001000u /* ta_pds */
#define T_TA_P          (T_TA_PDS + 0x200u)
#define T_TA_SP         (T_TA_PDS + 0x300u)
#define T_TA_VP         (T_TA_PDS + 0x340u)
#define T_TA_STREAM     (T_BLOCK + 0x2000u)
#define T_TA_VB         0x10150000u
#define T_TA_IB         (T_TA_VB + 0x100u)
#define T_OBJ_PRI       (T_PDS_PRI + 0x200u) /* opri=1: the object's primary */

static const struct sgx544_code_heap t_vcode = {
   .base = T_VUSE_HEAP, .window_log2 = T_VWINDOW_LOG2, .base_index = T_VUSE_INDEX,
};

/* ta_draw_stream() with draw=1, then ta_build()'s wk=1 part: the state
 * update (rows 2, the block's 12 words in 3 units), the draw (3 indices,
 * batch 8, vertices per task 8, vfmt=1's info word), the empty update, the
 * three state updates (index 2-4), the terminate, the two ends. Words 0, 3,
 * 6, 8, 10, 12, 14 and 16 are addresses. */
static const uint32_t gold_ta_stream[SGX544_TA_STREAM_WORDS(1)] = {
   0x00000000, 0x0a022205, 0x81c00003, 0x00000000, 0x70000000, 0x003fffff,
   0x00000000, 0x05800202, 0x00000000, 0x0800e100, 0x00000000, 0x1a024201,
   0x00000000, 0x1a026201, 0x00000000, 0x1a028201, 0x00000000, 0x1a022201,
   0xc0000000, 0xc0000000,
};
static const uint64_t skip_ta_stream[1] = {(1u << 0) | (1u << 3) | (1u << 6) | (1u << 8) |
                                           (1u << 10) | (1u << 12) | (1u << 14) | (1u << 16)};

/* ta_wk_pds(p, ta_pa0, 0, ta_pa1, 0x100, task): pa1 (nx - 1) << 16 |
 * (ny - 1); word 8 the terminate task's DOUTU word 0 */
static const uint32_t gold_ta_terminate[SGX544_TA_WK_PDS_WORDS] = {
   0x00002000, 0x00000000, 0x00000000, 0x00000000,
   0x00010001, 0x00000100, 0x00000000, 0x00000000,
   0x00000000, 0x00000000, 0x00000000, 0x00000000,
   0x070181a6, 0x070581a6, 0x070801a5, 0xaf000000,
};
/* ta_wk_pds(p + 0x40, 0x800, 0, 0, 0x100, task) */
static const uint32_t gold_ta_update[SGX544_TA_WK_PDS_WORDS] = {
   0x00000800, 0x00000000, 0x00000000, 0x00000000,
   0x00000000, 0x00000100, 0x00000000, 0x00000000,
   0x00000000, 0x00000000, 0x00000000, 0x00000000,
   0x070181a6, 0x070581a6, 0x070801a5, 0xaf000000,
};
static const uint64_t skip_word8[1] = {0x100};
/* ta_wk_pds(p + 0x80, 0, 0, 0, 0, the empty task), and ta_draw_stream()'s
 * state program: DOUTU of row 0, HALT; word 0 the task */
static const uint32_t gold_ta_doutu_pds[SGX544_TA_DOUTU_PDS_WORDS] = {
   0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x070001a5, 0xaf000000,
};
/* ta_draw_vpds() with vfmt=1, vx2=1, vdoutu=1: words 0 (the vertex buffer)
 * and 4 (the vertex task's DOUTU word 0) are addresses */
static const uint32_t gold_ta_vpds[] = {
   0x00000000, 0x00000003, 0x00000010, 0x00000000,
   0x00000000, 0x00000000, 0x00000000, 0x00000000,
   0x67800072, 0x2f0191a3, 0x030401f5, 0xaf000000,
};
static const uint64_t skip_ta_vpds[1] = {0x11};
/* ta_task() with wk=1 (tgt=1, emit=3): phas.i, the working move, the
 * state emit */
static const uint32_t gold_ta_term_task[SGX544_TA_TERM_TASK_WORDS] = {
   0x00000000, 0xfa440700, 0xa0000000, 0x50a11009, 0xa0200000, 0xfb2f4000,
};
/* ta_build()'s wk_task: phas.i [end], nop [end] */
static const uint32_t gold_ta_empty_task[SGX544_TA_EMPTY_TASK_WORDS] = {
   0x00000000, 0xfa4c0700, 0x00000000, 0xf8040140,
};
/* ta_draw_stask(): the draws' block (round 36): words 3 and 5 the object's
 * PDS addresses, word 4 the background's 0x0801e000; the 64 x 64
 * viewport (32, 32, 32, 32, 0.5, 0.5), the zero word, the color output
 * select, the W clamp, the MTE word, the TSP words */
static const uint32_t gold_ta_block[SGX544_TA_BLOCK_WORDS] = {
   0x0000df43, 0x01d00200, 0x0000f000, 0x00000000, 0x0801e000, 0x00000000,
   0x42000000, 0x42000000, 0x42000000, 0x42000000, 0x3f000000, 0x3f000000,
   0x00000000, 0x08001800, 0x3727c5ac, 0x00088000, 0x00000000, 0x00000000,
};
static const uint64_t skip_ta_block[1] = {0x28};
/* the 64 x 64 target's viewport group: x offset, x scale, y offset, y
 * scale, z offset, z scale */
static const float t_viewport[SGX544_TA_BLOCK_VIEWPORT_WORDS] = {32, 32, 32, 32, 0.5f, 0.5f};
/* the state task of a 12-word block (the blit's, sb8-sb11; the region clip
 * for 2 x 2 tiles) */
#define T_BLOCK12_WORDS 12u
static const uint32_t t_block12[T_BLOCK12_WORDS] = {
   0x0000d4c3, 0x01d00200, 0x0000f000, 0x00000000, 0x0801e000, 0x00000000,
   0x80000001, 0x00000001, 0x08001800, 0x00010000, 0x00000000, 0x00000000,
};
/* and its task: phas.i, limm o0-o11 (sgxtex_usse2_limm | the o bank), the
 * state emit; words 8-9 and 12-13 the limms of the addresses */
static const uint32_t gold_ta_state_task[2u * (1u + T_BLOCK12_WORDS + 1u)] = {
   0x00000000, 0xfa440700, 0x0000d4c3, 0xfc200001, 0x00300200, 0xfc2000e1,
   0x0040f000, 0xfc200001, 0x00000000, 0x00000000, 0x0081e000, 0xfc202001,
   0x00000000, 0x00000000, 0x00c00001, 0xfc220001, 0x00e00001, 0xfc200001,
   0x01001800, 0xfc202001, 0x01210000, 0xfc200001, 0x01400000, 0xfc200001,
   0x01600000, 0xfc200001, 0xa0200000, 0xfb2f4000,
};
static const uint64_t skip_ta_state_task[1] = {0x3300};
/* ta_draw_vtask() with vtask=0, vfmt=1: phas.i; or o0-o2, pa0-pa2; limm
 * o3 1.0 and o4-o7 the color (0.25, 0.5, 0.75, 1.0); the vertex emit */
static const uint32_t gold_ta_vtask[] = {
   0x00000000, 0xfa440700, 0xa0000000, 0x50010009, 0xa0200080, 0x50010009,
   0xa0400100, 0x50010009, 0x00600000, 0xfc20f1c1, 0x00800000, 0xfc20f141,
   0x00a00000, 0xfc20f181, 0x00c00000, 0xfc20f1a1, 0x00e00000, 0xfc20f1c1,
   0xa0200000, 0xfb275000,
};
/* the body the vertex task wraps: gold_ta_vtask's words 2-17 */
#define T_VTASK_BODY_FIRST 2u
#define T_VTASK_BODY_INSTRS 8u
/* its moves and limm of the position, o0-o3 */
#define T_VTASK_POS_INSTRS 4u

/* a float's bits */
static uint32_t
f32_bits_t(float v)
{
   uint32_t u;

   memcpy(&u, &v, sizeof(u));
   return u;
}

/* ---- the blit's address formulas ---- */

/* sgxtex_doutu() without doutu_offset_bytes, the SGX544's: in instructions */
static uint32_t
blit_doutu(uint32_t use, unsigned temps)
{
   uint32_t off = use - T_USE_HEAP, in = off & ((1u << T_WINDOW_LOG2) - 1);

   return ((temps + 3) >> 2) << 24 | off >> T_WINDOW_LOG2 | (in >> 3) << 4;
}

/* ta_build()'s and ta_draw_stream()'s vertex-side DOUTU word 0 */
static uint32_t
blit_vdoutu(uint32_t use, unsigned temps)
{
   uint32_t off = use - T_VUSE_HEAP;

   return ((temps + 3) >> 2) << 24 | (T_VUSE_INDEX + (off >> 23)) | ((off & 0x7fffff) >> 3) << 4;
}

/* sgxtex_usse2_limm(w, reg, imm) with the o bank (U2_LIMM_OBANK_FLAG) */
static void
blit_limm_o(unsigned reg, uint32_t imm, uint32_t w[2])
{
   w[0] = (imm & 0x1fffff) | (reg & 0x7f) << 21;
   w[1] = 0xfc200000u | ((imm >> 21) & 0x1f) << 4 | (imm >> 26) << 12 | 1u;
}

/* ---- one test per builder ---- */

/* The iterated varyings' words (sgx544-a31.md round 34): the DOUTI words of
 * the working programs (a vec4, a vec2, vec4 + vec2, vec4 + vec4), the
 * no-sample primary in our 12-data-word layout as the replays ran it (s3r1,
 * s3t1), the set sizes and the output select. */
static void
test_iterated(void)
{
   uint32_t w[SGX544_PRIMARY_ITERATED_WORDS];
   static const uint32_t gold4[] = {
      0x07001234, 0x00000006, 0x00000000, 0x0fc0000f,
      0x00000000, 0x00000000, 0x00000000, 0x00000000,
      0x00000000, 0x00000000, 0x00000000, 0x00000000,
      0x07000185, 0x07040c32, 0xaf000000,
   };
   static const uint32_t gold44[] = {
      0x07001234, 0x00000006, 0x00000000, 0x0dc0000f,
      0x0fc0100f, 0x00000000, 0x00000000, 0x00000000,
      0x00000000, 0x00000000, 0x00000000, 0x00000000,
      0x07000185, 0x07040c32, 0x07041132, 0xaf000000,
   };
   static const uint32_t gold24[] = {
      0x07001234, 0x00000006, 0x00000000, 0x0d40100f,
      0x0fc0000f, 0x00000000, 0x00000000, 0x00000000,
      0x00000000, 0x00000000, 0x00000000, 0x00000000,
      0x07000185, 0x07040c12, 0x07041132, 0xaf000000,
   };
   static const uint32_t gold4444[] = {
      0x07001234, 0x00000006, 0x00000000, 0x0dc0000f,
      0x0dc0100f, 0x0dc0200f, 0x0fc0300f, 0x00000000,
      0x00000000, 0x00000000, 0x00000000, 0x00000000,
      0x07000185, 0x07040c32, 0x07041132, 0x07041632,
      0x07081b32, 0xaf000000,
   };
   uint32_t base[SGX544_TA_BLOCK_WORDS] = {0};
   unsigned n;

   check("douti vec4, last", sgx544_douti_word(0, 4, true), 0x0fc0000f);
   check("douti vec2, last", sgx544_douti_word(0, 2, true), 0x0f40000f);
   check("douti vec4 set 0, not last", sgx544_douti_word(0, 4, false), 0x0dc0000f);
   check("douti vec2 set 1, not last", sgx544_douti_word(1, 2, false), 0x0d40100f);
   check("douti vec4 set 1, last", sgx544_douti_word(1, 4, true), 0x0fc0100f);
   check("douti set 16 refused", sgx544_douti_word(16, 2, true), 0);
   check("douti 5 comps refused", sgx544_douti_word(0, 5, true), 0);
   n = sgx544_primary_iterated(0x07001234, (const struct sgx544_iter[]){{0, 4}}, 1, w);
   compare("primary, a vec4", w, n, gold4, ARRAY_LEN(gold4), NULL);
   n = sgx544_primary_iterated(0x07001234, (const struct sgx544_iter[]){{0, 4}, {1, 4}}, 2, w);
   compare("primary, vec4 + vec4", w, n, gold44, ARRAY_LEN(gold44), NULL);
   n = sgx544_primary_iterated(0x07001234, (const struct sgx544_iter[]){{1, 2}, {0, 4}}, 2, w);
   compare("primary, vec2 then vec4", w, n, gold24, ARRAY_LEN(gold24), NULL);
   /* four vec4 sets: round 47's data words and MOVS */
   n = sgx544_primary_iterated(0x07001234,
                               (const struct sgx544_iter[]){{0, 4}, {1, 4}, {2, 4}, {3, 4}}, 4, w);
   compare("primary, four vec4s", w, n, gold4444, ARRAY_LEN(gold4444), NULL);
   /* the DOUTI MOVS rule against every DOUTI MOVS that ran: words 3-6 (round 47's four sets)
    * and word 8 (round 47's second sample) */
   check("douti movs, word 3", sgx544_douti_movs(3), SGX544_PDS_RAW_DOUTI_FIRST);
   check("douti movs, word 4", sgx544_douti_movs(4), SGX544_PDS_RAW_DOUTI_SECOND);
   check("douti movs, word 5", sgx544_douti_movs(5), SGX544_PDS_RAW_DOUTI_THIRD);
   check("douti movs, word 6", sgx544_douti_movs(6), SGX544_PDS_RAW_DOUTI_FOURTH);
   check("douti movs, word 8", sgx544_douti_movs(8), 0x07082102);
   /* eight vec2 sets: data words 3-10, the MOVS by the rule */
   {
      static const uint32_t gold8[] = {
         0x07001234, 0x00000006, 0x00000000, 0x0d40000f,
         0x0d40100f, 0x0d40200f, 0x0d40300f, 0x0d40400f,
         0x0d40500f, 0x0d40600f, 0x0f40700f, 0x00000000,
         0x07000185, 0x07040c12, 0x07041112, 0x07041612,
         0x07081b12, 0x07081c12, 0x07082112, 0x07082612,
         0x070c2b12, 0xaf000000,
      };
      struct sgx544_iter it8[SGX544_PRIMARY_ITER_DOUTIS_MAX + 1];

      for (unsigned k = 0; k <= SGX544_PRIMARY_ITER_DOUTIS_MAX; k++)
         it8[k] = (struct sgx544_iter){k, 2};
      n = sgx544_primary_iterated(0x07001234, it8, SGX544_PRIMARY_ITER_DOUTIS_MAX, w);
      compare("primary, eight vec2s", w, n, gold8, ARRAY_LEN(gold8), NULL);
      check("primary, nine sets refused",
            sgx544_primary_iterated(0x07001234, it8, SGX544_PRIMARY_ITER_DOUTIS_MAX + 1, w), 0);
   }
   /* eight attribute streams (round 47): a data row each, then the DOUTU's;
    * stream 7's product reuses stream 3's DS1 word; a ninth is refused */
   {
      struct sgx544_vertex_stream vs[SGX544_TA_STREAMS_MAX + 1];
      uint32_t vp[SGX544_VERTEX_PDS_WORDS_MAX];
      unsigned rows = 0, vn;

      for (unsigned k = 0; k <= SGX544_TA_STREAMS_MAX; k++)
         vs[k] = (struct sgx544_vertex_stream){
            .va = 0x1000 * (k + 1), .stride = 128, .dwords = 4, .reg = 4 * k};
      vn = sgx544_vertex_pds(vs, SGX544_TA_STREAMS_MAX, 0x07001234, vp, &rows);
      check("vertex PDS, 8 streams: rows", rows, SGX544_TA_STREAMS_MAX + 1);
      check("vertex PDS, 8 streams: words", vn, 4 * 9 + 2 * 8 + 2);
      check("vertex PDS, stream 7 address", vp[4 * 7], 0x8000);
      check("vertex PDS, stream 7 DMA word", vp[4 * 7 + 1], 0x00001c03);
      check("vertex PDS, stream 7 product into stream 3's DS1 word",
            vp[4 * 9 + 2 * 7] & 0x1ff, vp[4 * 9 + 2 * 3] & 0x1ff);
      check("vertex PDS, 9 streams refused",
            sgx544_vertex_pds(vs, SGX544_TA_STREAMS_MAX + 1, 0x07001234, vp, &rows), 0);
      /* masked indices: streams 1 and 2 AND in0 with masks in DS1 words 3 and 4, into ds0[0x30],
       * which their MUL16 reads; a third mask is refused */
      vs[1].index_mask = 0x0007;
      vs[2].index_mask = 0xfff8;
      vn = sgx544_vertex_pds(vs, 3, 0x07001234, vp, &rows);
      check("vertex PDS, masks: rows", rows, 4);
      check("vertex PDS, masks: words", vn, 4 * 4 + 2 + 3 + 3 + 2);
      check("vertex PDS, mask 0 in DS1 word 3", vp[4 * 1 + 3], 0x0007);
      check("vertex PDS, mask 1 in DS1 word 4", vp[4 * 2 + 2], 0xfff8);
      check("vertex PDS, stream 1's AND", vp[4 * 4 + 2], 0xcf800630);
      check("vertex PDS, stream 1's MUL16 of ds0[0x30]", vp[4 * 4 + 3] & 0xffff0000, 0x67600000);
      check("vertex PDS, stream 2's AND", vp[4 * 4 + 5], 0xcf800830);
      vs[3].index_mask = 0x00ff;
      check("vertex PDS, three masks refused",
            sgx544_vertex_pds(vs, 4, 0x07001234, vp, &rows), 0);
   }
   check("primary, 0 components refused",
         sgx544_primary_iterated(0x07001234, (const struct sgx544_iter[]){{0, 0}}, 1, w), 0);
   /* the pixel control word: one varying 0x0801e000, two 0x1341e000 */
   {
      uint32_t pctl = 0;

      check("pctl, a vec4", sgx544_pctl_iterated(0, 4, 1, &pctl) ? pctl : ~0u, 0x0801e000);
      check("pctl, vec4 + vec4", sgx544_pctl_iterated(0, 8, 2, &pctl) ? pctl : ~0u, 0x1341e000);
      check("pctl, vec4 + vec2", sgx544_pctl_iterated(0, 6, 2, &pctl) ? pctl : ~0u, 0x1341e000);
      check("pctl, 4 temps and a vec4",
            sgx544_pctl_iterated(4, 4, 1, &pctl) ? pctl : ~0u, 0x1001e000);
      check("pctl, 12 temps and two vec4s (20): the stock jellyfish's word less b17, no b25",
            sgx544_pctl_iterated(12, 8, 2, &pctl) ? pctl : ~0u, 0x2941e000);
      check("pctl, 20 temps and two vec4s (28): no b25 past 8",
            sgx544_pctl_iterated(20, 8, 2, &pctl) ? pctl : ~0u, 0x3941e000);
      check("pctl, 30 temps and two vec4s (40): the window's bits, no b25",
            sgx544_pctl_iterated(30, 8, 2, &pctl) ? pctl : ~0u, 0x50816000);
      check("pctl, 24 temps and two vec4s (32): no b25 past 28",
            sgx544_pctl_iterated(24, 8, 2, &pctl) ? pctl : ~0u, 0x40816000);
      check("pctl, 46 temps and two vec4s (56): the stock's 56, no b25",
            sgx544_pctl_iterated(46, 8, 2, &pctl) ? pctl : ~0u, 0x7040e000);
      check("pctl, two DOUTIs to 28 not provisional", sgx544_pctl_window_provisional(20, 8, 2), 0);
      check("pctl, two DOUTIs past 28 provisional", sgx544_pctl_window_provisional(30, 8, 2), 1);
      check("pctl, past the window", sgx544_pctl_iterated(89, 8, 2, &pctl), 0);
   }
   /* the state block's output select, the color form: b11 */
   sgx544_ta_block((const uint32_t[SGX544_OBJ_PDS_WORDS]){0}, t_viewport, 0, base);
   compare("output select, color", &base[SGX544_TA_BLOCK_OUTSEL_WORD], 1,
           &(uint32_t){0x08001800}, 1, NULL);
   compare("output select, set 0", &(uint32_t){SGX544_TA_BLOCK_OUTSEL_RAW_POS_SET0}, 1,
           &(uint32_t){0x08001000}, 1, NULL);
   /* the set sizes word: 4 components 7, 3 3, 2 1, 3 bits a set (rounds 33
    * and 34: a vec4 7, a vec2 1, vec4 + vec2 0xf, two vec4s 0x3f) */
   {
      uint32_t tsp = ~0u;

      check("set sizes, one of 4", sgx544_ta_sets((const uint8_t[]){4}, 1, &tsp) ? tsp : ~0u, 7);
      check("set sizes, one of 2", sgx544_ta_sets((const uint8_t[]){2}, 1, &tsp) ? tsp : ~0u, 1);
      check("set sizes, 4 then 2",
            sgx544_ta_sets((const uint8_t[]){4, 2}, 2, &tsp) ? tsp : ~0u, 0xf);
      check("set sizes, two of 4",
            sgx544_ta_sets((const uint8_t[]){4, 4}, 2, &tsp) ? tsp : ~0u, 0x3f);
      check("set sizes, 2, 3, 4",
            sgx544_ta_sets((const uint8_t[]){2, 3, 4}, 3, &tsp) ? tsp : ~0u, 0x1d9);
      check("set sizes, one component refused",
            sgx544_ta_sets((const uint8_t[]){1}, 1, &tsp), 0);
      check("set sizes, none", sgx544_ta_sets(NULL, 0, &tsp) ? tsp : ~0u, 0);
   }
}

/* an entry's word 0 without the marks: coordinates and macrotile only */
#define T_RGN_W0_PLACE (SGX544_RGN_W0_X_MASK | SGX544_RGN_W0_Y_MASK | SGX544_RGN_W0_MT_MASK)

/*
 * Targets past one macrotile (round 32): the TA's own layout of a 512 x 512
 * array, read back after a pass on the tablet, and the panel's 2048 x 1536.
 */
static void
test_tiling_large(uint32_t *w)
{
   static const struct {
      unsigned entry;
      uint32_t w0;
   } gold_512[] = {
      {0, 0x00000000},   /* macrotile 0, block 0 */
      {1, 0x00020000},   /* x 1 */
      {4, 0x00000002},   /* y 1: a block's rows are 4 tiles */
      {16, 0x00080000},  /* block 1: x 4 */
      {32, 0x00000008},  /* block 2: y 4 */
      {48, 0x00080008},  /* block 3 */
      {64, 0x00001010},  /* macrotile 1: x 0, y 8, down the first column */
      {128, 0x00102000}, /* macrotile 2: x 8, y 0 */
      {255, 0x001e301e}, /* macrotile 3's last: x 15, y 15 */
   };
   struct sgx544_tiling tl;

   check("macrotile number, 2 x 2: (1, 0)", sgx544_mt_number(SGX544_MT_GRID_SMALL, 1, 0), 2);
   check("macrotile number, 4 x 4: (1, 2)", sgx544_mt_number(SGX544_MT_GRID_LARGE, 1, 2), 6);

   check("tiling, 512 x 512", sgx544_tiling(512, 512, 1, &tl), 1);
   check("tiling, 512 x 512: grid", tl.grid, SGX544_MT_GRID_SMALL);
   check("tiling, 512 x 512: macrotile side", tl.mt_x, 8);
   check("tiling, 512 x 512: entries", tl.entries, 256);
   sgx544_region_array(&tl, T_STREAMS, T_STREAMS, w);
   for (unsigned k = 0; k < ARRAY_LEN(gold_512); k++)
      check("region entry, 512 x 512",
            w[SGX544_RGN_ENTRY_WORDS * gold_512[k].entry] & T_RGN_W0_PLACE, gold_512[k].w0);

   check("tiling, 640 x 480", sgx544_tiling(640, 480, 1, &tl), 1);
   check("tiling, 640 x 480: the large grid from 300 tiles", tl.grid, SGX544_MT_GRID_LARGE);
   check("tiling, 640 x 480: macrotile across", tl.mt_x, 8);
   check("tiling, 640 x 480: macrotile down", tl.mt_y, 4);

   /* 4x: 16-pixel tiles, the array's coordinates a step of 1 */
   check("tiling, 64 x 64 at 4x", sgx544_tiling(64, 64, 4, &tl), 1);
   check("tiling, 64 x 64 at 4x: macrotile side", tl.mt_x, 4);
   check("tiling, 64 x 64 at 4x: entries", tl.entries, 64);
   sgx544_region_array(&tl, T_STREAMS, T_STREAMS, w);
   check("region entry 1, 64 x 64 at 4x", w[SGX544_RGN_ENTRY_WORDS] & T_RGN_W0_PLACE, 0x00010000);
   check("region entry 15, 64 x 64 at 4x", w[SGX544_RGN_ENTRY_WORDS * 15] & T_RGN_W0_PLACE,
         0x00030003);
   check("tiling, 256 x 256 at 4x", sgx544_tiling(256, 256, 4, &tl), 1);
   check("tiling, 256 x 256 at 4x: macrotile side", tl.mt_x, 8);
   check("tiling, 256 x 256 at 4x: entries", tl.entries, 256);
   check("tiling, 1024 x 1024 at 4x", sgx544_tiling(1024, 1024, 4, &tl), 1);
   check("tiling, 1025 x 4 at 4x is refused", sgx544_tiling(1025, 4, 4, &tl), 0);

   check("tiling, 2048 x 1536", sgx544_tiling(2048, 1536, 1, &tl), 1);
   check("tiling, 2048 x 1536: grid", tl.grid, SGX544_MT_GRID_LARGE);
   check("tiling, 2048 x 1536: macrotile across", tl.mt_x, 16);
   check("tiling, 2048 x 1536: macrotile down", tl.mt_y, 12);
   check("tiling, 2048 x 1536: entries", tl.entries, 3072);
   sgx544_region_array(&tl, T_STREAMS, T_STREAMS, w);
   check("2048 x 1536: macrotile 1 starts at y 12",
         w[SGX544_RGN_ENTRY_WORDS * 192] & T_RGN_W0_PLACE, 0x00001018);
   check("2048 x 1536: the last entry, x 63 y 47, macrotile 15",
         w[SGX544_RGN_ENTRY_WORDS * 3071] & T_RGN_W0_PLACE, 0x007ef05e);
   check("2048 x 1536: the last entry marked last",
         !!(w[SGX544_RGN_ENTRY_WORDS * 3071] & SGX544_RGN_W0_B31_FLAG), 1);
}

static void
test_words(void)
{
   static uint32_t w[SGX544_RGN_WORDS_MAX];
   uint32_t pctl;
   struct sgx544_tiling tl;
   const struct sgx544_vertex tri[3] = {{0, 0, 1}, {128, 0, 1}, {0, 128, 1}};
   uint32_t base = sgx544_req_base(T_BG_BLOCK);
   unsigned n;

   check("request base: the block's 1 MiB", base, T_BG_BLOCK & 0xfff00000u);
   check("PDS state word: address >> 4", sgx544_pds_state_word(T_PDS_PRI), T_PDS_PRI >> 4);
   check("DOUTU word 0 (sgxtex_doutu)", sgx544_doutu_w0(&t_code, T_USE_PIXEL, 0),
         blit_doutu(T_USE_PIXEL, 0));
   check("DOUTU word 0, 8 temps", sgx544_doutu_w0(&t_code, T_USE_EOT, 8),
         blit_doutu(T_USE_EOT, 8));
   check("DOUTU src1 row 0 (sgxtex_doutu_movs)", sgx544_pds_doutu(0), 0x070001a5);

   /* pctl_window_sized() */
   check("pctl, no temps", sgx544_pctl(0, &pctl) ? pctl : 0, 0x0801e000);
   check("pctl, 8 temps (the probe's 0x1801e000)", sgx544_pctl(8, &pctl) ? pctl : 0, 0x1801e000);
   check("pctl, 18 temps (20)", sgx544_pctl(18, &pctl) ? pctl : 0, 0x2801e000);
   /* past 20 the window's bits (sgx544_words.h): the stock's at 24, 40, 56 and 72 (b17, the
    * secondary, apart), the nearest captured window's elsewhere */
   check("pctl, 22 temps (24): b24", sgx544_pctl(22, &pctl) ? pctl : 0, 0x3101e000);
   check("pctl, 26 temps (28): 24's", sgx544_pctl(26, &pctl) ? pctl : 0, 0x3901e000);
   check("pctl, 28 provisional", sgx544_pctl_window_provisional(26, 0, 1), 1);
   check("pctl, 24 not provisional", sgx544_pctl_window_provisional(22, 0, 1), 0);
   check("pctl, 27 temps (32): 40's", sgx544_pctl(27, &pctl) ? pctl : 0, 0x40816000);
   check("pctl, 38 temps (40): b23, b13 b14 b16", sgx544_pctl(38, &pctl) ? pctl : 0, 0x50816000);
   check("pctl, 40 not provisional", sgx544_pctl_window_provisional(38, 0, 1), 0);
   check("pctl, 54 temps (56): b22, b13-15", sgx544_pctl(54, &pctl) ? pctl : 0, 0x7040e000);
   check("pctl, 70 temps (72): the word that ran", sgx544_pctl(70, &pctl) ? pctl : 0, 0x9040e000);
   check("pctl, 94 temps (96): 72's", sgx544_pctl(94, &pctl) ? pctl : 0, 0xc040e000);
   check("pctl, 96 provisional", sgx544_pctl_window_provisional(94, 0, 1), 1);
   check("pctl, 95 temps refused", sgx544_pctl(95, &pctl), 0);
   check("pctl window, 70 temps (72) keeps the other bits",
         sgx544_pctl_window(0x0001e000, 70, &pctl) ? pctl : 0, 0x9001e000);

   sgx544_bg_block(T_PDS_SEC, 0x0801e000, T_PDS_PRI, T_SIZE_PX, T_SIZE_PX, w);
   compare("background block", w, SGX544_BG_WORDS, gold_bg, ARRAY_LEN(gold_bg), skip_bg);
   check("background word 0", w[0], T_PDS_SEC >> 4);
   check("background word 2", w[2], sgx544_pds_primary_word(T_PDS_PRI));
   check("primary word: rows field 1", sgx544_pds_primary_word(T_PDS_PRI) >> 28, 1);

   n = sgx544_secondary(blit_doutu(T_USE_NOP, 0), w);
   compare("secondary", w, n, gold_secondary, ARRAY_LEN(gold_secondary), skip_word0);
   n = sgx544_primary_untextured(blit_doutu(T_USE_PIXEL, 0), w);
   compare("primary", w, n, gold_primary, ARRAY_LEN(gold_primary), skip_word0);
   check("primary word 0", w[0], blit_doutu(T_USE_PIXEL, 0));

   n = sgx544_nop_task(w);
   compare("nop task", w, n, gold_nop, ARRAY_LEN(gold_nop), NULL);
   n = sgx544_clear_program(T_COLOR, w);
   compare("clear program", w, n, gold_clear, ARRAY_LEN(gold_clear), NULL);

   /* o0's word for a stored BGRA8888 word: order 0 as it is; order 3 the
    * word that limm o0 stored rotated left 8 bits (round 21, g29: limm o0,
    * #0x12345678 stored 0x34567812) */
   check("o0 word, order 0, blue", sgx544_o0_word(T_BLUE_BGRA, SGX544_EOT_R0_CHAN_VAL_DIRECT),
         T_BLUE_BGRA);
   check("o0 word, order 3, g29", sgx544_o0_word(T_G29_STORED, SGX544_EOT_R0_CHAN_VAL_ROTL8),
         T_G29_LIMM);
   check("o0 word, order 3, blue", sgx544_o0_word(T_BLUE_BGRA, SGX544_EOT_R0_CHAN_VAL_ROTL8),
         T_BLUE_ROTR8);
   check("end-of-tile order: the target's word as it is",
         sgx544_o0_word(T_G29_LIMM, SGX544_EOT_R0_CHAN_VAL_TARGET), T_G29_LIMM);
   /* sgx_tri544's blue clear: the limm carries the BGRA8888 word (bytes ff
    * 00 00 ff), not round 21's 0xff0000ff stored as 0x0000ffff */
   sgx544_clear_program(T_BLUE_BGRA, w);
   check("clear program limm r0 blue, low", w[2], T_BLUE_BGRA & 0x1fffffu);
   check("clear program limm r0 blue, high", w[3], 0xfca3f180u);

   n = sgx544_eot_task(T_TARGET, T_SIZE_PX, T_SIZE_PX, T_SIZE_PX, 1, w);
   compare("end-of-tile task", w, n, gold_eot, ARRAY_LEN(gold_eot), skip_eot);
   /* sgxtex_usse2_limm(r1, dst) | skipinv */
   check("end-of-tile r1 low", w[4], (T_TARGET & 0x1fffff) | 1u << 21);
   check("end-of-tile r1 high",
         w[5], 0xfca00000u | ((T_TARGET >> 21) & 0x1f) << 4 | (T_TARGET >> 26) << 12);
   /* 4x: the same but for the emit's resolve bit */
   {
      uint32_t w4[SGX544_EOT_TASK_WORDS];
      unsigned n4 = sgx544_eot_task(T_TARGET, T_SIZE_PX, T_SIZE_PX, T_SIZE_PX, 4, w4), diff = 0,
               bits = 0;

      for (unsigned i = 0; i < n; i++)
         diff += w[i] != w4[i], bits |= w[i] ^ w4[i];
      check("end-of-tile task at 4x: its words", n4, n);
      check("end-of-tile task at 4x: words that differ", diff, 1);
      check("end-of-tile task at 4x: the bit", bits, SGX544_EMIT_LO_RESOLVE_FLAG);
   }
   /* a 128-pixel target: r2 0x3f (blit r2a=p, round 15), limm r2 low word */
   sgx544_eot_task(T_TARGET, 2 * T_SIZE_PX, 2 * T_SIZE_PX, 2 * T_SIZE_PX, 1, w);
   check("end-of-tile r2 for 128 (0x3f)", w[6], 0x3fu | 2u << 21);
   /* a 111-wide render into rows of 112 (an NPOT target's stride): r2 from the pitch, r5 the extents */
   sgx544_eot_task(T_TARGET, 111, 99, 112, 1, w);
   check("end-of-tile r2 for pitch 112 (0x37)", w[6], 0x37u | 2u << 21);
   sgx544_eot_task(T_TARGET, 99, 99, 104, 1, w);
   check("end-of-tile r2 for pitch 104 (0x33)", w[6], 0x33u | 2u << 21);
   /* several targets (sgx544-a31.md "Several color targets on the A31"): one target is the
    * end-of-tile task; two get the pad emit (r4 1, r5 0) at the end, the second target's emit
    * not ending and with r5 b31; the first target's limm words are the single task's */
   {
      const struct sgx544_eot_target to[2] = {{T_TARGET, T_SIZE_PX}, {T_TARGET + T_SIZE_PX, T_SIZE_PX}};
      const unsigned emit_words = 2u * (SGX544_EOT_REGS + 1u);
      uint32_t wt[SGX544_EOT_TARGETS_TASK_WORDS], w1[SGX544_EOT_TASK_WORDS];
      unsigned nt = sgx544_eot_task_targets(to, 1, T_SIZE_PX, T_SIZE_PX, wt),
               n1 = sgx544_eot_task(T_TARGET, T_SIZE_PX, T_SIZE_PX, T_SIZE_PX, 1, w1);

      check("one target: the end-of-tile task's words", nt, n1);
      check("one target: the same words", !memcmp(wt, w1, n1 * sizeof(*w1)), 1);
      nt = sgx544_eot_task_targets(to, 2, T_SIZE_PX, T_SIZE_PX, wt);
      check("two targets: three emits", nt, 2u + 3u * emit_words);
      check("two targets: the first emit doesn't end", wt[2 + emit_words - 1],
            SGX544_EMIT_HI_RAW_PBE & ~SGX544_EMIT_HI_END_FLAG);
      check("two targets: the second doesn't end", wt[2 + 2 * emit_words - 1],
            SGX544_EMIT_HI_RAW_PBE & ~SGX544_EMIT_HI_END_FLAG);
      check("two targets: the pad ends", wt[nt - 1], SGX544_EMIT_HI_RAW_PBE);
      check("two targets: the first's r1 is the first's", wt[4], w1[4]);
      check("six emits are refused", sgx544_eot_task_targets(to, SGX544_EOT_EMITS_MAX + 1, T_SIZE_PX,
                                                            T_SIZE_PX, wt), 0);
   }
   n = sgx544_eor_task(w);
   compare("end-of-render task", w, n, gold_eor, ARRAY_LEN(gold_eor), NULL);

   n = sgx544_pixel_event(blit_doutu(T_USE_EOT, 8), blit_doutu(T_USE_EOR, 8), w);
   compare("pixel event", w, n, gold_pixel_event, ARRAY_LEN(gold_pixel_event),
           skip_pixel_event);
   check("pixel event word 0", w[0], blit_doutu(T_USE_EOT, 8));
   check("pixel event word 2", w[2], blit_doutu(T_USE_EOR, 8));
   check("pixel event word 4", w[4], blit_doutu(T_USE_EOT, 8));
   {
      /* the render's forms (sgx544-observed.md 5): word 4 the end task, then word
       * 6 0 and the third path's src2 row 1 (code word 4, b12-17), then word 2 the second
       * store task */
      const struct sgx544_pe_tasks pt = {
         .eot_w0 = blit_doutu(T_USE_EOT, 8),
         .eor_w0 = blit_doutu(T_USE_EOR, 8),
         .end_w0 = blit_doutu(T_USE_EOR + 0x100u, 0),
         .store2_w0 = blit_doutu(T_USE_EOT + 0x100u, 4),
      };
      uint32_t f[SGX544_PE_WORDS], tw[SGX544_EOT_TASK_WORDS];

      check("pe form 0 is the transfer's", sgx544_pixel_event_form(&pt, 0, f), SGX544_PE_WORDS);
      check("pe form 0 = sgx544_pixel_event", memcmp(f, w, sizeof(f)) == 0, 1);
      sgx544_pixel_event_form(&pt, SGX544_PE_FORM_VAL_END_TASK, f);
      check("pe T1 word 4: the end task", f[4], pt.end_w0);
      check("pe T1 word 6", f[6], 0x00020000u);
      check("pe T1 word 2", f[2], pt.eor_w0);
      check("pe T1 code 4: src2 row 0", FIELD_GET(SGX544_PDS_MOVS_SRC2_MASK, f[SGX544_PE_DATA_WORDS + 4]), 0);
      sgx544_pixel_event_form(&pt, SGX544_PE_FORM_VAL_ELSE_ROW1, f);
      check("pe T2 word 6", f[6], 0);
      check("pe T2 code 4: src2 row 1", FIELD_GET(SGX544_PDS_MOVS_SRC2_MASK, f[SGX544_PE_DATA_WORDS + 4]), 1);
      check("pe T2 code 4: the rest as T1",
            f[SGX544_PE_DATA_WORDS + 4] & ~SGX544_PDS_MOVS_SRC2_MASK, w[SGX544_PE_DATA_WORDS + 4]);
      sgx544_pixel_event_form(&pt, SGX544_PE_FORM_VAL_STORE2, f);
      check("pe T3 word 2: the second store task", f[2], pt.store2_w0);
      check("pe T3 word 4", f[4], pt.end_w0);
      check("pe form 4 refused", sgx544_pixel_event_form(&pt, 4, f), 0);
      check("end task: one instruction", sgx544_end_task(tw), 2);
      check("end task lo (phas.i #0, #0 [end wait=7])", tw[0], 0x00000000u);
      check("end task hi", tw[1], 0xfa4c0700u);
      sgx544_store2_task(T_TARGET, T_SIZE_PX, T_SIZE_PX, T_SIZE_PX, tw);
      sgx544_eot_task(T_TARGET, T_SIZE_PX, T_SIZE_PX, T_SIZE_PX, 1, w);
      check("second store task: r0-r3 and the emit as the end-of-tile task's",
            memcmp(tw, w, 10 * sizeof(*w)) == 0 && tw[14] == w[14] && tw[15] == w[15], 1);
      check("second store task: r4 differs", tw[10] != w[10], 1);
      check("second store task: r5 differs", tw[12] != w[12], 1);
   }
   n = sgx544_pixel_event(blit_doutu(T_USE_EOT, 8), blit_doutu(T_USE_EOR, 8), w);

   check("tiling, 64 x 64", sgx544_tiling(T_SIZE_PX, T_SIZE_PX, 1, &tl), 1);
   check("tiling, 64 x 64: 64 entries", tl.entries, 64);
   sgx544_region_array(&tl, T_STREAMS, base, w);
   compare("region array", w, T_RGN_WORDS_64, gold_rgn, ARRAY_LEN(gold_rgn), skip_rgn);
   for (unsigned k = 0; k < ARRAY_LEN(rgn_inside); k++)
      check("region entry's stream (block + 0x3800 + 64k - base)",
            w[SGX544_RGN_ENTRY_WORDS * rgn_inside[k] + 1], T_STREAMS + 64 * k - base);
   check("tiling, past the largest target refused",
         sgx544_tiling(SGX544_TARGET_PX_MAX + 1, 1, 1, &tl), 0);
   test_tiling_large(w);

   sgx544_stream(T_OBJECT + SGX544_OBJ_ISP_FIRST_WORD * 4, base, w);
   compare("stream", w, SGX544_STREAM_WORDS, gold_stream, ARRAY_LEN(gold_stream), skip_stream);
   /* 0x04000000 | (ta_blk + 0x4800 + isp_at * 4 - base) / 4, isp_at 9 */
   check("stream word 2", w[2], 0x04000000u | (T_OBJECT + 9 * 4 - base) / 4);

   {
      const uint32_t pds[3] = {T_PDS_SEC >> 4, 0x0801e000, T_PDS_PRI >> 4};
      uint64_t skip_obj = 0x5;

      check("object", sgx544_object(pds, 0, OBJ_TSP_COLOR_DEFAULT, tri, w), 1);
      compare("object words", w, SGX544_OBJ_WORDS, gold_object, ARRAY_LEN(gold_object),
              &skip_obj);
      check("object word 0", w[0], pds[0]);
      check("object word 2", w[2], pds[2]);
   }
}

/* ---- the whole frame ---- */

static void
test_frame(void)
{
   struct sgx544_frame f = {
      .width = T_SIZE_PX, .height = T_SIZE_PX, .clear_argb = T_COLOR, .code = t_code,
      .va = {
         .bg_block = T_BG_BLOCK, .region_headers = T_BLOCK, .streams = T_STREAMS,
         .object = T_OBJECT, .pds_secondary = T_PDS_SEC, .pds_primary = T_PDS_PRI,
         .pds_event = T_PDS_EVENT, .use_nop = T_USE_NOP, .use_pixel = T_USE_PIXEL,
         .use_eot = T_USE_EOT, .use_eor = T_USE_EOR, .target = T_TARGET,
      },
   };
   uint32_t base = T_BG_BLOCK & 0xfff00000u;
   uint64_t skip_obj = 0x5;
   uint32_t obj[SGX544_OBJ_WORDS];

   check("frame: no draws, no TA stage", sgx544_frame_ta(&f), 0);
   check("frame: the 3D stage", sgx544_frame_3d(&f), 0);
   check("frame: clear objects", sgx544_frame_clear_objects(&f), 0);
   compare("frame background", f.bg, SGX544_BG_WORDS, gold_bg, ARRAY_LEN(gold_bg), skip_bg);
   check("frame background word 0", f.bg[0], T_PDS_SEC >> 4);
   check("frame background word 2", f.bg[2], sgx544_pds_primary_word(T_PDS_PRI));
   compare("frame secondary", f.secondary, SGX544_SECONDARY_WORDS, gold_secondary,
           ARRAY_LEN(gold_secondary), skip_word0);
   check("frame secondary word 0", f.secondary[0], blit_doutu(T_USE_NOP, 0));
   compare("frame primary", f.primary, SGX544_PRIMARY_WORDS, gold_primary,
           ARRAY_LEN(gold_primary), skip_word0);
   check("frame primary word 0", f.primary[0], blit_doutu(T_USE_PIXEL, 0));
   compare("frame nop task", f.nop, SGX544_NOP_TASK_WORDS, gold_nop, ARRAY_LEN(gold_nop), NULL);
   compare("frame clear program", f.pixel, SGX544_CLEAR_PROGRAM_WORDS, gold_clear,
           ARRAY_LEN(gold_clear), NULL);
   compare("frame end-of-tile task", f.eot, SGX544_EOT_TASK_WORDS, gold_eot,
           ARRAY_LEN(gold_eot), skip_eot);
   compare("frame end-of-render task", f.eor, SGX544_EOR_TASK_WORDS, gold_eor,
           ARRAY_LEN(gold_eor), NULL);
   compare("frame pixel event", f.pixel_event, SGX544_PE_WORDS, gold_pixel_event,
           ARRAY_LEN(gold_pixel_event), skip_pixel_event);
   /* the tasks' temporaries: 6 (r0-r5) and 2 (r0-r1), where the blit's
    * --pe3 gives each 8 */
   check("frame pixel event word 0", f.pixel_event[0], blit_doutu(T_USE_EOT, 6));
   check("frame pixel event word 2", f.pixel_event[2], blit_doutu(T_USE_EOR, 2));
   compare("frame region array", f.rgn, T_RGN_WORDS_64, gold_rgn, ARRAY_LEN(gold_rgn),
           skip_rgn);
   for (unsigned k = 0; k < ARRAY_LEN(rgn_inside); k++)
      check("frame region entry's stream", f.rgn[SGX544_RGN_ENTRY_WORDS * rgn_inside[k] + 1],
            T_STREAMS + 64 * k - base);
   check("frame streams", f.n_streams, 4);
   for (unsigned k = 0; k < f.n_streams; k++) {
      compare("frame stream", f.streams + k * SGX544_STREAM_STRIDE_WORDS, SGX544_STREAM_WORDS,
              gold_stream, ARRAY_LEN(gold_stream), skip_stream);
      check("frame stream word 2", f.streams[k * SGX544_STREAM_STRIDE_WORDS + 2],
            0x04000000u | (T_OBJECT + 9 * 4 - base) / 4);
   }
   /* the object's color is the frame's; the blit's default otherwise */
   memcpy(obj, gold_object, sizeof(obj));
   for (unsigned v = 0; v < SGX544_OBJ_VERTICES; v++)
      obj[SGX544_OBJ_PDS_WORDS + v * SGX544_OBJ_TSP_WORDS + 1] = T_COLOR;
   compare("frame object", f.object, SGX544_OBJ_WORDS, obj, ARRAY_LEN(obj), &skip_obj);
   check("frame object word 0", f.object[0], f.bg[0]);
   check("frame object word 2", f.object[2], f.bg[2]);

   /* the job: the blit's submit() with r3d and -b tile32 */
   check("job background", f.job.bg_block, T_BG_BLOCK);
   check("job pixel event", f.job.pixel_event, T_PDS_EVENT);
   check("job pixel event rows (--pe3's 3)", f.job.pixel_event_rows, 3);
   check("job region headers", f.job.region_headers, T_BLOCK);
   check("job last tile x", f.job.last_tile_x, 1);
   check("job last tile y", f.job.last_tile_y, 1);
   check("job no TA kick", f.job.n_kicks, 0);
   check("job width", f.job.width, T_SIZE_PX);
}

/* ---- the TA stage: one triangle ---- */
/* a draw's pixel secondary: two values are the working two-DOUTA program with the pixel task's
 * word 1; each further row is a DOUTA, its register number << 8 in word 1 */
static void
test_pixel_secondary(void)
{
   const uint32_t vals[4] = {0x11, 0x22, 0x33, 0x44};
   uint32_t two[SGX544_PIXEL_SECONDARY_WORDS_MAX], wk[SGX544_TA_WK_PDS_WORDS];
   uint32_t four[SGX544_PIXEL_SECONDARY_WORDS_MAX];
   unsigned n2 = sgx544_pixel_secondary(vals, 0, 2, 0x1234, two);
   unsigned n4 = sgx544_pixel_secondary(vals, 4, 4, 0x1234, four);
   unsigned bad = 0;

   check("pixel secondary of two: words", n2, SGX544_TA_WK_PDS_WORDS);
   sgx544_ta_wk_pds(0x11, 0x22, 0x1234, wk);
   wk[SGX544_PDS_ROW_WORDS * SGX544_TA_WK_TASK_ROW + 1] = SGX544_DOUTU_W1_RAW_PIXEL;
   for (unsigned k = 0; k < n2; k++)
      bad += two[k] != wk[k];
   check("pixel secondary of two: the working program's words", bad, 0);
   check("pixel secondary of four: words", n4, SGX544_PIXEL_SECONDARY_WORDS(4));
   check("pixel secondary of four: value 3", four[SGX544_PDS_ROW_WORDS * 2], 0x33);
   check("pixel secondary of four: control 3 (sa6)", four[SGX544_PDS_ROW_WORDS * 2 + 1], 6u << 8);
   check("pixel secondary of four: the task row", four[SGX544_PDS_ROW_WORDS * 4], 0x1234);
   check("pixel secondary of four: ends in HALT", four[n4 - 1], SGX544_PDS_RAW_HALT);
   check("pixel secondary of none", sgx544_pixel_secondary(vals, 0, 0, 0, four), 0);
   check("pixel secondary of too many",
         sgx544_pixel_secondary(vals, 0, SGX544_SECONDARY_SA_MAX + 1, 0, four), 0);

   /* one value (a spilling program's scratch base): the two-row form, field by field */
   {
      const uint8_t reg = 10;
      const uint32_t va = 0x2e0012c0u, base = 0x3e800000u, nop = 0x00020200u;
      uint32_t one[SGX544_PIXEL_SECONDARY_WORDS_MAX];
      unsigned n1 = sgx544_pixel_secondary_regs(&base, &reg, 1, nop, one);
      const unsigned code = SGX544_PIXEL_SECONDARY_DATA_WORDS(1);
      uint32_t douta = one[code], doutu = one[code + 1], sw = sgx544_pixel_secondary_word(va, 1);

      check("one-value secondary: words", n1, code + 3);
      check("one-value secondary: row 0 the value", one[0], base);
      check("one-value secondary: row 0 the control (sa10)", one[1], (uint32_t)reg << SGX544_DOUTA_CTL_REG_SHIFT);
      check("one-value secondary: row 1 the task", one[SGX544_PDS_ROW_WORDS], nop);
      check("one-value secondary: row 1 word 1", one[SGX544_PDS_ROW_WORDS + 1], SGX544_DOUTU_W1_RAW_PIXEL);
      check("one-value secondary: DOUTA op", FIELD_GET(SGX544_PDS_OP_MASK, douta), SGX544_PDS_OP_VAL_MOVS);
      check("one-value secondary: DOUTA always", FIELD_GET(SGX544_PDS_CC_MASK, douta), SGX544_PDS_CC_VAL_ALWAYS);
      check("one-value secondary: DOUTA src1 row 0", FIELD_GET(SGX544_PDS_MOVS_SRC1_MASK, douta), 0);
      check("one-value secondary: DOUTA src2", FIELD_GET(SGX544_PDS_MOVS_SRC2_MASK, douta), SGX544_PDS_MOVS_SRC2_VAL_DOUTA);
      check("one-value secondary: DOUTA dest", FIELD_GET(SGX544_PDS_MOVS_DEST_MASK, douta), SGX544_PDS_MOVS_DEST_VAL_DOUTA);
      check("one-value secondary: DOUTU src1 row 1", FIELD_GET(SGX544_PDS_MOVS_SRC1_MASK, doutu), 1);
      check("one-value secondary: DOUTU src2 row 0", FIELD_GET(SGX544_PDS_MOVS_SRC2_MASK, doutu), 0);
      check("one-value secondary: DOUTU selects 2", FIELD_GET(SGX544_PDS_MOVS_SEL2_MASK, doutu), SGX544_PDS_DOUTU_SEL2_VAL);
      check("one-value secondary: DOUTU selects 3", FIELD_GET(SGX544_PDS_MOVS_SEL3_MASK, doutu), SGX544_PDS_DOUTU_SEL3_VAL_PRIMARY);
      check("one-value secondary: DOUTU dest", FIELD_GET(SGX544_PDS_MOVS_DEST_MASK, doutu), SGX544_PDS_MOVS_DEST_VAL_DOUTU);
      check("one-value secondary: DOUTU as the one-row form's, row 1", doutu, sgx544_pds_doutu(1));
      check("one-value secondary: HALT", one[code + 2], SGX544_PDS_RAW_HALT);
      check("one-value secondary: state word address", FIELD_GET(SGX544_PDS_STATE_ADDR_MASK & ~SGX544_PDS_STATE_DATA_MASK, sw),
            va / SGX544_PDS_STATE_ADDR_UNIT_BYTES);
      check("one-value secondary: state word declares 8 data words", FIELD_GET(SGX544_PDS_STATE_DATA_MASK, sw),
            code / SGX544_PDS_STATE_DATA_UNIT_WORDS);
      check("pixel secondary of SGX544_SECONDARY_SA_MAX: data words fit the state word",
            SGX544_PIXEL_SECONDARY_DATA_WORDS(SGX544_SECONDARY_SA_MAX) / SGX544_PDS_STATE_DATA_UNIT_WORDS <=
               FIELD_GET(SGX544_PDS_STATE_DATA_MASK, SGX544_PDS_STATE_DATA_MASK), 1);
   }
}


/* the TA stage's draws and stream room a test frame is given (sgx544_frame.draws, .vdm) */
#define T_TA_DRAWS 3u
static struct sgx544_ta_draw t_ta_draws[T_TA_DRAWS];
static uint32_t t_ta_vdm[SGX544_TA_STREAM_WORDS(T_TA_DRAWS)];

static void
test_ta(void)
{
   const uint32_t obj_pds[SGX544_OBJ_PDS_WORDS] = {T_PDS_SEC >> 4, 0x0801e000, T_OBJ_PRI >> 4};
   uint64_t body[T_VTASK_BODY_INSTRS];
   uint32_t w[64], limm[2];
   unsigned n;

   check("vertex DOUTU word 0 (ta_build's)", sgx544_vtx_doutu_w0(&t_vcode, T_TA_USE + 0x400, 0),
         blit_vdoutu(T_TA_USE + 0x400, 0));
   check("vertex DOUTU word 0, 5 temps", sgx544_vtx_doutu_w0(&t_vcode, T_TA_USE + 0x608, 5),
         blit_vdoutu(T_TA_USE + 0x608, 5));

   n = sgx544_ta_terminate_task(w);
   compare("TA terminate task", w, n, gold_ta_term_task, ARRAY_LEN(gold_ta_term_task), NULL);
   n = sgx544_ta_empty_task(w);
   compare("TA empty task", w, n, gold_ta_empty_task, ARRAY_LEN(gold_ta_empty_task), NULL);

   sgx544_ta_block(obj_pds, t_viewport, SGX544_TA_BLOCK_MTE_CULL_VAL_NONE, w);
   compare("TA state block", w, SGX544_TA_BLOCK_WORDS, gold_ta_block, ARRAY_LEN(gold_ta_block),
           skip_ta_block);
   check("TA state block word 3 (bg[0])", w[3], T_PDS_SEC >> 4);
   check("TA state block word 5 (bg[2] + 0x20)", w[5], (T_PDS_PRI >> 4) + 0x20);
   {
      uint32_t blk[SGX544_TA_BLOCK_WORDS];

      memcpy(blk, t_block12, sizeof(t_block12));
      blk[3] = w[3], blk[5] = w[5];
      n = sgx544_ta_state_task(blk, T_BLOCK12_WORDS, w);
      compare("TA state task", w, n, gold_ta_state_task, ARRAY_LEN(gold_ta_state_task),
              skip_ta_state_task);
      blit_limm_o(3, blk[3], limm);
      check("TA state task limm o3 low", w[8], limm[0]);
      check("TA state task limm o3 high", w[9], limm[1]);
      blit_limm_o(5, blk[5], limm);
      check("TA state task limm o5 low", w[12], limm[0]);
      check("TA state task limm o5 high", w[13], limm[1]);
   }

   for (unsigned i = 0; i < T_VTASK_BODY_INSTRS; i++)
      body[i] = gold_ta_vtask[T_VTASK_BODY_FIRST + 2 * i] |
                (uint64_t)gold_ta_vtask[T_VTASK_BODY_FIRST + 2 * i + 1] << 32;
   n = sgx544_vertex_task(body, T_VTASK_BODY_INSTRS, SGX544_TA_VERTEX_OUT_REGS, w,
                          ARRAY_LEN(w));
   compare("vertex task", w, n, gold_ta_vtask, ARRAY_LEN(gold_ta_vtask), NULL);
   check("vertex task too big refused",
         sgx544_vertex_task(body, T_VTASK_BODY_INSTRS, SGX544_TA_VERTEX_OUT_REGS, w, 8), 0);
   /* a body that writes the position alone (its first four moves, o0-o3):
    * o4-o7 are set to 0 by limm, the emit last */
   n = sgx544_vertex_task(body, T_VTASK_POS_INSTRS, T_VTASK_POS_INSTRS, w, ARRAY_LEN(w));
   check("vertex task, position only: words", n, ARRAY_LEN(gold_ta_vtask));
   for (unsigned k = T_VTASK_POS_INSTRS; k < SGX544_TA_VERTEX_OUT_REGS; k++) {
      uint32_t limm[2];

      blit_limm_o(k, 0, limm);
      check("vertex task, position only: limm o<k>, #0 low", w[2 + 2 * k], limm[0]);
      check("vertex task, position only: limm o<k>, #0 high", w[3 + 2 * k], limm[1]);
   }
   check("vertex task, position only: emit low", w[n - 2], gold_ta_vtask[n - 2]);
   check("vertex task, position only: emit high", w[n - 1], gold_ta_vtask[n - 1]);

   /* the whole stage */
   struct sgx544_frame f = {
      .width = T_SIZE_PX, .height = T_SIZE_PX, .clear_argb = T_COLOR, .code = t_code,
      .vcode = t_vcode,
      .va = {
         .bg_block = T_BG_BLOCK, .region_headers = T_BLOCK, .streams = T_STREAMS,
         .object = T_OBJECT, .pds_secondary = T_PDS_SEC, .pds_primary = T_PDS_PRI,
         .pds_event = T_PDS_EVENT, .use_nop = T_USE_NOP, .use_pixel = T_USE_PIXEL,
         .use_eot = T_USE_EOT, .use_eor = T_USE_EOR, .target = T_TARGET,
         .pds_ta_terminate = T_TA_P, .pds_ta_update = T_TA_P + 0x40,
         .pds_ta_empty = T_TA_P + 0x80, .use_ta_terminate = T_TA_USE,
         .use_ta_empty = T_TA_USE + 0x200, .stream = T_TA_STREAM,
      },
      .n_draws = 1,
      .draws = t_ta_draws, .vdm = t_ta_vdm, .vdm_words_max = ARRAY_LEN(t_ta_vdm),
   };
   struct sgx544_ta_draw *d = &f.draws[0];

   *d = (struct sgx544_ta_draw){
      /* vfmt=1: x, y, z and the color, 16 bytes a vertex, to pa0 */
      .streams = {{.va = T_TA_VB, .stride = 16, .dwords = 4, .reg = 0}},
      .n_streams = 1,
      .idx_va = T_TA_IB,
      .n_idx = 3,
      .use_vertex = T_TA_USE + 0x400,
      .use_state = T_TA_USE + 0x600,
      .pds_state = T_TA_SP,
      .pds_vertex = T_TA_VP,
      .block_words = SGX544_TA_BLOCK_WORDS,
   };
   check("TA stage", sgx544_frame_ta(&f), 0);
   compare("TA stream", f.vdm, f.n_vdm, gold_ta_stream,
           ARRAY_LEN(gold_ta_stream), skip_ta_stream);
   check("TA stream word 0 (4 << 28 | sp >> 4)", f.vdm[0], 4u << 28 | T_TA_SP >> 4);
   check("TA stream word 3 (the index list)", f.vdm[3], T_TA_IB);
   check("TA stream word 6 (7 << 28 | vp >> 4)", f.vdm[6], 7u << 28 | T_TA_VP >> 4);
   check("TA stream word 8 (the empty update)", f.vdm[8], 4u << 28 | (T_TA_P + 0x80) >> 4);
   for (unsigned i = 0; i < 3; i++)
      check("TA stream state update", f.vdm[10 + 2 * i], 4u << 28 | (T_TA_P + 0x40) >> 4);
   check("TA stream word 16 (the terminate)", f.vdm[16], 6u << 28 | T_TA_P >> 4);

   compare("TA terminate program", f.ta_terminate, SGX544_TA_WK_PDS_WORDS, gold_ta_terminate,
           ARRAY_LEN(gold_ta_terminate), skip_word8);
   check("TA terminate program word 8", f.ta_terminate[8], blit_vdoutu(T_TA_USE, 0));
   compare("TA state-update program", f.ta_update, SGX544_TA_WK_PDS_WORDS, gold_ta_update,
           ARRAY_LEN(gold_ta_update), skip_word8);
   check("TA state-update program word 8", f.ta_update[8], blit_vdoutu(T_TA_USE, 0));
   compare("TA empty-update program", f.ta_empty, SGX544_TA_DOUTU_PDS_WORDS, gold_ta_doutu_pds,
           ARRAY_LEN(gold_ta_doutu_pds), skip_word0);
   check("TA empty-update program word 0", f.ta_empty[0], blit_vdoutu(T_TA_USE + 0x200, 0));
   compare("draw's state program", d->state_pds, SGX544_TA_DOUTU_PDS_WORDS, gold_ta_doutu_pds,
           ARRAY_LEN(gold_ta_doutu_pds), skip_word0);
   check("draw's state program word 0", d->state_pds[0], blit_vdoutu(T_TA_USE + 0x600, 0));
   compare("draw's vertex program", d->vertex_pds, d->n_vertex_pds, gold_ta_vpds,
           ARRAY_LEN(gold_ta_vpds), skip_ta_vpds);
   check("draw's vertex program word 0", d->vertex_pds[0], T_TA_VB);
   check("draw's vertex program word 4", d->vertex_pds[4], blit_vdoutu(T_TA_USE + 0x400, 0));

   /* the kicks (rj=2): the stream, then its terminate frame (rjclose 0x20) */
   check("TA kicks", f.n_kicks, 2);
   check("TA draw kick", f.kicks[0], T_TA_STREAM);
   check("TA closing kick (+0x20)", f.kicks[1], T_TA_STREAM + 0x20);

   /* the 3D stage under it: the job carries the kicks; the region array
    * has no marks (arr=1) */
   check("frame: the 3D stage", sgx544_frame_3d(&f), 0);
   check("job kicks", f.job.n_kicks, 2);
   check("job closing kick", f.job.kicks[1], T_TA_STREAM + 0x20);
   check("job background secondary", f.job.pds_secondary, T_PDS_SEC);
   check("job background primary", f.job.pds_primary, T_PDS_PRI);
   check("region array: no first mark", f.rgn[0], gold_rgn[0] & ~0x04000000u);
   check("region array: no last mark", f.rgn[15], gold_rgn[15] & ~0x90000000u);

   /* the vertex task's window: 4 attribute dwords alone (above, word 7 is
    * 0x05800202), then with 8 temporaries (IN = 12) */
   d->vs_temps = 8;
   check("TA stage, 8 vertex temps", sgx544_frame_ta(&f), 0);
   check("TA stream word 7, 4 attributes + 8 temps (IN = 12)", f.vdm[7], 0x05800602);
   d->vs_temps = SGX544_VDM_DRAW_WINDOW_REGS_MAX - 4;
   check("TA stage, window at the limit", sgx544_frame_ta(&f), 0);
   d->vs_temps = SGX544_VDM_DRAW_WINDOW_REGS_MAX - 4 + 1;
   check("TA stage, window over the limit refused", sgx544_frame_ta(&f) < 0, 1);
   d->vs_temps = 0;
   /* temporaries count in fours: 10 take 12 (IN = 16) */
   d->vs_temps = 10;
   check("TA stage, 10 vertex temps", sgx544_frame_ta(&f), 0);
   check("TA stream word 7, 4 attributes + 10 temps (IN = 16)", f.vdm[7], 0x05800802);
   d->vs_temps = 0;
   /* the outputs as sets (round 34): the output field 2 x the dwords in fours
    * + 1, vertices per task 128 / the dwords in fours, at most 16 */
   d->vs_out = SGX544_TA_VERTEX_OUT_REGS;
   check("TA stage, 8 output dwords", sgx544_frame_ta(&f), 0);
   check("TA stream word 7, 8 output dwords (OUT = 5)", f.vdm[7], 0x05800202);
   check("TA stream word 6, 8 output dwords (16 a task)", f.vdm[6], 0xfu << 28 | T_TA_VP >> 4);
   d->vs_out = 4;
   check("TA stage, 4 output dwords", sgx544_frame_ta(&f), 0);
   check("TA stream word 7, 4 output dwords (OUT = 3)", f.vdm[7], 0x03800202);
   d->vs_out = 10;
   check("TA stage, 10 output dwords", sgx544_frame_ta(&f), 0);
   check("TA stream word 7, 10 output dwords (OUT = 7)", f.vdm[7], 0x07800202);
   check("TA stream word 6, 10 output dwords (10 a task)", f.vdm[6], 9u << 28 | T_TA_VP >> 4);
   d->vs_out = 12;
   check("TA stage, 12 output dwords", sgx544_frame_ta(&f), 0);
   check("TA stream word 7, 12 output dwords (OUT = 7)", f.vdm[7], 0x07800202);
   check("TA stream word 6, 12 output dwords (10 a task)", f.vdm[6], 9u << 28 | T_TA_VP >> 4);
   d->vs_out = 0;


   /* many draws in one stream (round 34): per draw the state update and the
    * draw, the first with the whole block (size 3), a later one with the
    * same state the short block (size 1), then one terminate frame; the
    * draw kick the stream's start, the closing kick its terminate frame */
   {
      const unsigned head = SGX544_TA_DRAW_HEAD_WORDS;

      f.n_draws = 3;
      for (unsigned i = 1; i < f.n_draws; i++) {
         f.draws[i] = f.draws[0];
         f.draws[i].pds_state = T_TA_SP + 0x80 * i;
         f.draws[i].pds_vertex = T_TA_VP + 0x100 * i;
      }
      f.draws[1].block_words = SGX544_TA_SHORT_BLOCK_WORDS;
      check("TA stage, 3 draws", sgx544_frame_ta(&f), 0);
      check("3 draws: stream words", f.n_vdm, 3 * head + SGX544_TA_TERM_FRAME_WORDS + 1);
      for (unsigned i = 0; i < f.n_draws; i++) {
         check("3 draws: state entry", f.vdm[head * i], 4u << 28 | (T_TA_SP + 0x80 * i) >> 4);
         check("3 draws: state entry info", f.vdm[head * i + 1], i == 1 ? 0x0a022201 : 0x0a022205);
         check("3 draws: draw", f.vdm[head * i + 2], 0x81c00003);
         check("3 draws: vertex program", f.vdm[head * i + 6] & 0x0fffffffu,
               (T_TA_VP + 0x100 * i) >> 4);
      }
      compare("3 draws: the terminate frame", f.vdm + 3 * head, SGX544_TA_TERM_FRAME_WORDS + 1,
              gold_ta_stream + head, SGX544_TA_TERM_FRAME_WORDS + 1,
              (const uint64_t[1]){skip_ta_stream[0] >> SGX544_TA_DRAW_HEAD_WORDS});
      check("3 draws: kicks", f.n_kicks, 2);
      check("3 draws: draw kick", f.kicks[0], T_TA_STREAM);
      check("3 draws: closing kick", f.kicks[1], T_TA_STREAM + 3 * head * 4);
      f.draws[0].block_words = SGX544_TA_SHORT_BLOCK_WORDS;
      check("TA stage: a first short block refused", sgx544_frame_ta(&f) < 0, 1);
      f.draws[0].block_words = SGX544_TA_BLOCK_WORDS;
      f.n_draws = 1;
   }
   /* the short block: the PDS group alone, header 0x0040; the same state
    * whatever the PDS words */
   {
      uint32_t a[SGX544_TA_BLOCK_WORDS], b[SGX544_TA_BLOCK_WORDS];
      uint32_t s[SGX544_TA_SHORT_BLOCK_WORDS];
      const uint32_t want[SGX544_TA_SHORT_BLOCK_WORDS] = {0x40, 0x11, 0x0801e000, 0x13};

      sgx544_ta_block((const uint32_t[SGX544_OBJ_PDS_WORDS]){0x11, 0x0801e000, 0x13}, t_viewport, 0, a);
      sgx544_ta_block((const uint32_t[SGX544_OBJ_PDS_WORDS]){0x21, 0x1001e000, 0x23}, t_viewport, 0, b);
      sgx544_ta_short_block(a, s);
      compare("short block", s, SGX544_TA_SHORT_BLOCK_WORDS, want, ARRAY_LEN(want), NULL);
      check("same state, other programs",
            sgx544_ta_block_same_state(a, SGX544_TA_BLOCK_WORDS, b, SGX544_TA_BLOCK_WORDS), 1);
      b[SGX544_TA_BLOCK_ISPA_WORD] ^= 1;
      check("other ISP state",
            sgx544_ta_block_same_state(a, SGX544_TA_BLOCK_WORDS, b, SGX544_TA_BLOCK_WORDS), 0);
      n = sgx544_ta_state_task(s, SGX544_TA_SHORT_BLOCK_WORDS, w);
      check("short block's state task: words", n, 2 * (1 + SGX544_TA_SHORT_BLOCK_WORDS + 1));
   }
   /* the stencil groups (STATE.md section 3): one-sided, header 0xdf47 and the C word after
    * B; two-sided, 0xdf7f and the second face's A, B, C after it; the PDS group moved down */
   {
      uint32_t a[SGX544_TA_BLOCK_WORDS], o[SGX544_TA_BLOCK_WORDS_MAX], o2[SGX544_TA_BLOCK_WORDS_MAX];
      uint32_t s[SGX544_TA_SHORT_BLOCK_WORDS];
      const uint32_t want_s[SGX544_TA_SHORT_BLOCK_WORDS] = {0x40, 0x11, 0x0801e000, 0x13};
      struct sgx544_isp isp = {
         .ispa = 0x01d00200, .ispb = 0xf000, .stencil = true,
         .ispc = {0x0453f0ff, 0x0e0200ff}, .ref = {0x55, 0x5a},
      };
      unsigned k;

      sgx544_ta_block((const uint32_t[SGX544_OBJ_PDS_WORDS]){0x11, 0x0801e000, 0x13}, t_viewport, 0, a);
      k = sgx544_ta_block_isp(a, &isp, o);
      check("one-sided block: words", k, SGX544_TA_BLOCK_WORDS + 1);
      check("one-sided block: header", o[0], 0xdf47);
      check("one-sided block: ISP A", o[1], 0x01d00355);
      check("one-sided block: ISP C", o[3], 0x0453f0ff);
      check("one-sided block: PDS word", o[4], 0x11);
      check("one-sided block: TSP word", o[k - 2], a[SGX544_TA_BLOCK_TSP_WORD]);
      sgx544_ta_short_block(o, s);
      compare("one-sided short block", s, SGX544_TA_SHORT_BLOCK_WORDS, want_s, ARRAY_LEN(want_s),
              NULL);
      isp.two_sided = true;
      k = sgx544_ta_block_isp(a, &isp, o2);
      check("two-sided block: words", k, SGX544_TA_BLOCK_WORDS_MAX);
      check("two-sided block: header", o2[0], 0xdf7f);
      check("two-sided block: face 0 A", o2[1], 0x01d00b55);
      check("two-sided block: face 1 A", o2[4], 0x01d00b5a);
      check("two-sided block: face 1 B", o2[5], 0xf000);
      check("two-sided block: face 1 C", o2[6], 0x0e0200ff);
      check("two-sided block: PDS word", o2[7], 0x11);
      check("one- and two-sided differ",
            sgx544_ta_block_same_state(o, SGX544_TA_BLOCK_WORDS + 1, o2, k), 0);
      n = sgx544_ta_state_task(o2, k, w);
      check("two-sided block's state task: words", n, 2 * (1 + SGX544_TA_BLOCK_WORDS_MAX + 1));
      isp.stencil = false;
      k = sgx544_ta_block_isp(a, &isp, o);
      check("no stencil: the block as built", k, SGX544_TA_BLOCK_WORDS);
      check("no stencil: header", o[0], SGX544_TA_BLOCK_RAW_HDR);
   }

   /* no draw, the TA pass kept: the terminate frame alone, both kicks at it */
   f.n_draws = 0;
   f.ta_pass = true;
   check("TA stage, no draw", sgx544_frame_ta(&f), 0);
   check("no draw: stream words", f.n_vdm, SGX544_TA_TERM_FRAME_WORDS + 1);
   compare("no draw: the terminate frame", f.vdm, f.n_vdm, gold_ta_stream + SGX544_TA_DRAW_HEAD_WORDS,
           SGX544_TA_TERM_FRAME_WORDS + 1,
           (const uint64_t[1]){skip_ta_stream[0] >> SGX544_TA_DRAW_HEAD_WORDS});
   check("no draw: kicks", f.n_kicks, 2);
   check("no draw: draw kick", f.kicks[0], T_TA_STREAM);
   check("no draw: closing kick", f.kicks[1], T_TA_STREAM);
   f.ta_pass = false;
   f.n_draws = 1;
   /* a stream with no room for every draw's words is refused, never cut short */
   f.vdm_words_max = SGX544_TA_STREAM_WORDS(f.n_draws) - 1;
   check("TA stage: a stream past its room refused", sgx544_frame_ta(&f) < 0, 1);
   f.vdm_words_max = ARRAY_LEN(t_ta_vdm);
}


/* ---- many draws: past the old 128, in one draw kick's stream ---- */

/* the draws of the test: past the 128 a frame once held, and past what one
 * 64 KiB stream slot held */
#define T_MANY_DRAWS         4096u
/* each draw's PDS programs and indices, this far after the last's */
#define T_MANY_PDS_STEP_BYTES 0x80u
#define T_MANY_IDX_STEP_BYTES 0x10u

static void
test_ta_many(void)
{
   const unsigned head = SGX544_TA_DRAW_HEAD_WORDS;
   const unsigned words = SGX544_TA_STREAM_WORDS(T_MANY_DRAWS);
   struct sgx544_ta_draw *draws = calloc(T_MANY_DRAWS, sizeof(*draws));
   uint32_t *vdm = calloc(words, sizeof(*vdm));
   struct sgx544_frame f = {
      .width = T_SIZE_PX, .height = T_SIZE_PX, .clear_argb = T_COLOR, .code = t_code,
      .vcode = t_vcode,
      .va = {
         .pds_ta_terminate = T_TA_P, .pds_ta_update = T_TA_P + 0x40,
         .pds_ta_empty = T_TA_P + 0x80, .use_ta_terminate = T_TA_USE,
         .use_ta_empty = T_TA_USE + 0x200, .stream = T_TA_STREAM,
      },
      .draws = draws, .n_draws = T_MANY_DRAWS, .vdm = vdm, .vdm_words_max = words,
   };
   unsigned bad_state = 0, bad_draw = 0, bad_idx = 0;

   if (!draws || !vdm) {
      check("many draws: test memory", 0, 1);
      free(draws);
      free(vdm);
      return;
   }
   for (unsigned i = 0; i < T_MANY_DRAWS; i++)
      draws[i] = (struct sgx544_ta_draw){
         .streams = {{.va = T_TA_VB, .stride = 16, .dwords = 4, .reg = 0}},
         .n_streams = 1, .idx_va = T_TA_IB + T_MANY_IDX_STEP_BYTES * i, .n_idx = 3,
         .use_vertex = T_TA_USE + 0x400, .use_state = T_TA_USE + 0x600,
         .pds_state = T_TA_SP + T_MANY_PDS_STEP_BYTES * i,
         .pds_vertex = T_TA_VP + T_MANY_PDS_STEP_BYTES * i,
         .block_words = i ? SGX544_TA_SHORT_BLOCK_WORDS : SGX544_TA_BLOCK_WORDS,
      };
   check("many draws: TA stage", sgx544_frame_ta(&f), 0);
   check("many draws: stream words", f.n_vdm, words);
   /* every draw in order: its state update, its draw of its own indices */
   for (unsigned i = 0; i < T_MANY_DRAWS; i++) {
      const uint32_t *e = vdm + head * i;

      bad_state += e[0] != (4u << 28 | (T_TA_SP + T_MANY_PDS_STEP_BYTES * i) >> 4);
      bad_draw += e[SGX544_VDM_ENTRY_WORDS] != 0x81c00003;
      bad_idx += e[SGX544_VDM_ENTRY_WORDS + 1] != T_TA_IB + T_MANY_IDX_STEP_BYTES * i;
   }
   check("many draws: state entries in order", bad_state, 0);
   check("many draws: draw entries", bad_draw, 0);
   check("many draws: each draw's indices", bad_idx, 0);
   compare("many draws: the terminate frame", vdm + T_MANY_DRAWS * head,
           SGX544_TA_TERM_FRAME_WORDS + 1, gold_ta_stream + head, SGX544_TA_TERM_FRAME_WORDS + 1,
           (const uint64_t[1]){skip_ta_stream[0] >> SGX544_TA_DRAW_HEAD_WORDS});
   check("many draws: the stream's last word", vdm[words - 1], SGX544_VDM_RAW_END);
   /* still one draw kick and the closing kick */
   check("many draws: kicks", f.n_kicks, 2);
   check("many draws: draw kick", f.kicks[0], T_TA_STREAM);
   check("many draws: closing kick", f.kicks[1], T_TA_STREAM + T_MANY_DRAWS * head * 4);
   /* one word short of the room: refused, not cut */
   f.vdm_words_max = words - 1;
   check("many draws: a stream past its room refused", sgx544_frame_ta(&f) < 0, 1);
   free(draws);
   free(vdm);
}
/* ---- target sizes: 64, 128 (one macrotile), 256 (four) ---- */

/* What follows the target in each, by the blit's runs at px=64/128/256
 * (sgx544-a31.md rounds 15, 25 and 27): the tiles a side; the region arrays
 * (two cores' with a TA pass at any size: one array is walked by both); the last entry with a stream (entry order
 * macrotile by macrotile); the end-of-tile r2 (pitch / 2 - 1). */
struct t_size {
   unsigned px, tiles, cores, last_entry;
   uint32_t stride, r2;
};
static const struct t_size t_sizes[] = {
   {64, 2, 2, 5, 0x300, 0x1f},
   {128, 4, 2, 15, 0x300, 0x3f},
   {256, 8, 2, 63, 0x300, 0x7f},
};
#define T_EOT_R2_WORD   6u  /* limm r2's low word in the end-of-tile task */
#define T_EOT_R5_WORD   12u /* limm r5's */
#define T_LIMM_REG_SHIFT 21 /* a limm's register in its low word */
#define T_LIMM_IMM_MASK 0x1fffffu
#define T_RGN_LAST_MARKS 0x90000000u /* b31 | b28 */

static void
test_sizes(void)
{
   for (unsigned z = 0; z < ARRAY_LEN(t_sizes); z++) {
      const struct t_size *t = &t_sizes[z];
      char what[96];
      uint32_t w[SGX544_TA_BLOCK_WORDS], obj_pds[SGX544_OBJ_PDS_WORDS] = {0};
      struct sgx544_frame f = {
         .width = t->px, .height = t->px, .clear_argb = T_COLOR, .code = t_code,
         .vcode = t_vcode,
         .va = {
            .bg_block = T_BG_BLOCK, .region_headers = T_BLOCK, .streams = T_STREAMS,
            .object = T_OBJECT, .pds_secondary = T_PDS_SEC, .pds_primary = T_PDS_PRI,
            .pds_event = T_PDS_EVENT, .use_nop = T_USE_NOP, .use_pixel = T_USE_PIXEL,
            .use_eot = T_USE_EOT, .use_eor = T_USE_EOR, .target = T_TARGET,
            .pds_ta_terminate = T_TA_P, .pds_ta_update = T_TA_P + 0x40,
            .pds_ta_empty = T_TA_P + 0x80, .use_ta_terminate = T_TA_USE,
            .use_ta_empty = T_TA_USE + 0x200, .stream = T_TA_STREAM,
         },
         .n_draws = 1,
         .draws = t_ta_draws, .vdm = t_ta_vdm, .vdm_words_max = ARRAY_LEN(t_ta_vdm),
      };
      f.draws[0] = (struct sgx544_ta_draw){
         .streams = {{.va = T_TA_VB, .stride = 16, .dwords = 4, .reg = 0}},
         .n_streams = 1, .idx_va = T_TA_IB, .n_idx = 3,
         .use_vertex = T_TA_USE + 0x400, .use_state = T_TA_USE + 0x600,
         .pds_state = T_TA_SP, .pds_vertex = T_TA_VP, .block_words = SGX544_TA_BLOCK_WORDS,
      };

#define AT(fmt) (snprintf(what, sizeof(what), "%u: " fmt, t->px), what)
      check(AT("TA stage"), sgx544_frame_ta(&f), 0);
      check(AT("the terminate's region bound (pa1)"),
            f.ta_terminate[SGX544_PDS_ROW_WORDS * SGX544_TA_WK_DOUTA1_ROW],
            (t->tiles - 1) << 16 | (t->tiles - 1));
      check(AT("the 3D stage"), sgx544_frame_3d(&f), 0);
      check(AT("region arrays"), f.region_cores, t->cores);
      check(AT("region_headers_core_stride"), f.job.region_core_stride, t->stride);
      check(AT("job last tile x"), f.job.last_tile_x, t->tiles - 1);
      check(AT("job last tile y"), f.job.last_tile_y, t->tiles - 1);
      check(AT("job size"), f.job.width == t->px && f.job.height == t->px, 1);
      check(AT("end-of-tile r2 (pitch / 2 - 1)"), f.eot[T_EOT_R2_WORD],
            t->r2 | 2u << T_LIMM_REG_SHIFT);
      check(AT("end-of-tile r5 (extents)"), f.eot[T_EOT_R5_WORD],
            (((t->px - 1) | (t->px - 1) << 12) & T_LIMM_IMM_MASK) | 5u << T_LIMM_REG_SHIFT);

      /* the 3D alone: one array, the marks set on the last tile's entry */
      f.n_kicks = 0;
      check(AT("3D-only: the 3D stage"), sgx544_frame_3d(&f), 0);
      check(AT("3D-only: one array"), f.region_cores, 1);
      check(AT("3D-only: stride 0"), f.job.region_core_stride, 0);
      check(AT("3D-only: last mark"),
            f.rgn[SGX544_RGN_ENTRY_WORDS * t->last_entry] & T_RGN_LAST_MARKS, T_RGN_LAST_MARKS);
      unsigned streams = 0;
      for (unsigned i = 0; i < f.tiling.entries; i++)
         streams += !(f.rgn[SGX544_RGN_ENTRY_WORDS * i] & SGX544_RGN_W0_OUTSIDE_FLAG);
      check(AT("3D-only: entries with a stream"), streams, t->tiles * t->tiles);

      /* the TA block's viewport group and cull */
      {
         const float scale[3] = {t->px / 2.0f, t->px / 2.0f, 0.5f};
         const float translate[3] = {t->px / 2.0f, t->px / 2.0f, 0.5f};
         float vp[SGX544_TA_BLOCK_VIEWPORT_WORDS];

         sgx544_ta_viewport(scale, translate, vp);
         sgx544_ta_block(obj_pds, vp, SGX544_TA_BLOCK_MTE_CULL_VAL_CCW, w);
         check(AT("TA block x offset"), w[SGX544_TA_BLOCK_VIEWPORT_WORD], f32_bits_t(t->px / 2.0f));
         check(AT("TA block y scale"), w[SGX544_TA_BLOCK_VIEWPORT_WORD + 3],
               f32_bits_t(t->px / 2.0f));
         check(AT("TA block z offset"), w[SGX544_TA_BLOCK_VIEWPORT_WORD + 4], 0x3f000000);
         check(AT("TA block MTE, cull CCW"), w[SGX544_TA_BLOCK_MTE_WORD], 0x00088002);
      }
#undef AT
   }
   /* past the largest target: refused */
   static struct sgx544_frame big = {.width = SGX544_TARGET_PX_MAX + SGX544_TILE_PX, .height = 64};
   check("past the largest target: refused", sgx544_frame_3d(&big) < 0, 1);
}

/* the ISP A word's depth fields (round 34's words) and a depth clear: the
 * render's background depth (round 35) */
static void
test_depth(void)
{
   struct sgx544_frame f = {
      .width = T_SIZE_PX, .height = T_SIZE_PX, .clear_argb = T_COLOR, .code = t_code,
      .va = {
         .bg_block = T_BG_BLOCK, .region_headers = T_BLOCK, .streams = T_STREAMS,
         .object = T_OBJECT, .pds_secondary = T_PDS_SEC, .pds_primary = T_PDS_PRI,
         .pds_event = T_PDS_EVENT, .use_nop = T_USE_NOP, .use_pixel = T_USE_PIXEL,
         .use_eot = T_USE_EOT, .use_eor = T_USE_EOR, .target = T_TARGET,
      },
      .clear_depth = 0.5f,
   };

   check("ISPA: no depth test", sgx544_ispa(SGX544_ISPA_DCMP_VAL_ALWAYS, false), 0x01d00200);
   check("ISPB: no offset", sgx544_ispb(0, 0), 0x0000f000);
   check("ISPB: factor 4", sgx544_ispb(4, 0), 0x0080f000);
   check("ISPB: units 1", sgx544_ispb(0, 1), 0x0001f000);
   check("ISPB: factor -1, units -2", sgx544_ispb(-1, -2), 0x03fef000);
   {
      struct sgx544_isp q = {.ispa = 0x00400200, .ispb = sgx544_ispb(-1, -2)};

      sgx544_isp_vis(&q, 0);
      check("no query: ISPA", q.ispa, 0x00400200);
      check("no query: ISPB", q.ispb, 0x03fef000);
      sgx544_isp_vis(&q, 8);
      check("query 7: ISPA", q.ispa, 0x00444200);
      check("query 7: ISPB keeps the offset", q.ispb, 0x03fef007);
   }
   check("ISPB: past the range", sgx544_ispb(100, -100), 0x01f0f000);
   {
      /* an offset draw's block, then one without: the word is in both and the second is not the
       * short block that keeps the first's state */
      uint32_t a[SGX544_TA_BLOCK_WORDS], o[2][SGX544_TA_BLOCK_WORDS_MAX];
      struct sgx544_isp isp = {.ispa = 0x01d00200, .ispb = sgx544_ispb(-1, -2)};

      sgx544_ta_block((const uint32_t[SGX544_OBJ_PDS_WORDS]){0x11, 0x0801e000, 0x13}, t_viewport, 0, a);
      sgx544_ta_block_isp(a, &isp, o[0]);
      isp.ispb = sgx544_ispb(0, 0);
      sgx544_ta_block_isp(a, &isp, o[1]);
      check("offset block: header names ISP B", o[0][0], 0xdf43);
      check("offset block: ISP B", o[0][SGX544_TA_BLOCK_ISPB_WORD], 0x03fef000);
      check("block after it: ISP B", o[1][SGX544_TA_BLOCK_ISPB_WORD], 0x0000f000);
      check("block after it: whole",
            sgx544_ta_block_same_state(o[0], SGX544_TA_BLOCK_WORDS, o[1], SGX544_TA_BLOCK_WORDS), 0);
   }
   check("ISPA: LESS, write", sgx544_ispa(SGX544_ISPA_DCMP_VAL_LESS, true), 0x00400200);
   check("ISPA: LEQUAL, no write", sgx544_ispa(SGX544_ISPA_DCMP_VAL_LEQUAL, false), 0x00d00200);
   check("ISPA: always, write", sgx544_ispa(SGX544_ISPA_DCMP_VAL_ALWAYS, true), 0x01c00200);
   check("ISPA: opaque pass", sgx544_ispa_pass(SGX544_ISPA_DCMP_VAL_ALWAYS, false,
                                               SGX544_ISPA_PASS_TYPE_VAL_OPAQUE), 0x01d00200);
   check("ISPA: translucent pass", sgx544_ispa_pass(SGX544_ISPA_DCMP_VAL_ALWAYS, false,
                                                    SGX544_ISPA_PASS_TYPE_VAL_TRANSLUCENT), 0x03d00200);
   check("ISPA: translucent pass, depth write", sgx544_ispa_pass(SGX544_ISPA_DCMP_VAL_ALWAYS, true,
                                                                 SGX544_ISPA_PASS_TYPE_VAL_TRANSLUCENT), 0x03c00200);
   check("3D stage", sgx544_frame_3d(&f), 0);
   check("no depth clear: background depth 1.0", f.job.bg_depth == 1.0f, 1);
   f.clear_depth_write = true;
   check("3D stage, depth clear", sgx544_frame_3d(&f), 0);
   check("depth clear: background depth 0.5", f.job.bg_depth == 0.5f, 1);
}

/* A render that keeps the target's color: the background's secondary puts the target's
 * words in sa0-sa3, its primary iterates the pixel's position into pa0-pa1 (one DOUTI, after
 * the load's four temporaries), and the pixel task reads the target there and moves the texel
 * to o0 unchanged, the compiler's raw move (or o0, pa0, #0 [skipinv]: a0000000 50810009, the
 * dependent-read probe's last word before the end) */
#define T_LOAD_T0 0x07fe0090u
#define T_LOAD_T1 0x6c03f03fu
#define T_LOAD_T3 0x2000u
#define T_OR_O0_PA0_LO 0xa0000000u
#define T_OR_O0_PA0_HI 0x50850009u /* or o0, pa0, #0 [skipinv end_guess] */
static void
test_load(void)
{
   struct sgx544_frame f = {
      .width = T_SIZE_PX, .height = T_SIZE_PX, .code = t_code, .load = true,
      .load_tex = {T_LOAD_T0, T_LOAD_T1, T_TARGET, T_LOAD_T3},
      .va = {
         .bg_block = T_BG_BLOCK, .region_headers = T_BLOCK, .streams = T_STREAMS,
         .object = T_OBJECT, .pds_secondary = T_PDS_SEC, .pds_primary = T_PDS_PRI,
         .pds_event = T_PDS_EVENT, .use_nop = T_USE_NOP, .use_pixel = T_USE_PIXEL,
         .use_eot = T_USE_EOT, .use_eor = T_USE_EOR, .target = T_TARGET,
      },
   };
   uint32_t w[SGX544_LOAD_PROGRAM_WORDS], pctl;
   const unsigned move = 2 * (1 + SGX544_LOAD_TEMPS + 4); /* after fa440700, the limms, fma, nop, smp, wdf */

   check("load program", sgx544_load_program(T_SIZE_PX, T_SIZE_PX, w), SGX544_LOAD_PROGRAM_WORDS);
   check("load program: the move, low", w[move], T_OR_O0_PA0_LO);
   check("load program: the move, high", w[move + 1], T_OR_O0_PA0_HI);
   check("load program: no size", sgx544_load_program(0, T_SIZE_PX, w), 0);
   {
      /* SGX544_LOAD_FORM=fmul-nonop: two limms and the fmul, then the sample: the same size,
       * the move two limms and the nop sooner */
      const unsigned short_move = 2 * (1 + SGX544_LOAD_SCALE_TEMPS + 3);

      setenv("SGX544_LOAD_FORM", SGX544_LOAD_FORM_FMUL_NONOP, 1);
      check("load program, fmul-nonop", sgx544_load_program(T_SIZE_PX, T_SIZE_PX, w),
            SGX544_LOAD_PROGRAM_WORDS);
      check("load program, fmul-nonop: the move, low", w[short_move], T_OR_O0_PA0_LO);
      check("load program, fmul-nonop: the move, high", w[short_move + 1], T_OR_O0_PA0_HI);
      unsetenv("SGX544_LOAD_FORM");
      sgx544_load_program(T_SIZE_PX, T_SIZE_PX, w);
   }
   check("3D stage, load", sgx544_frame_3d(&f), 0);
   check("load: DOUTU word 0", f.primary[0], sgx544_doutu_w0(&t_code, T_USE_PIXEL, SGX544_LOAD_TEMPS));
   check("load: the secondary's words", f.n_secondary, SGX544_PIXEL_SECONDARY_WORDS(SGX544_TEX_WORDS_PER_SAMPLE));
   check("load: sa2 the target", f.secondary[SGX544_PDS_ROW_WORDS * SGX544_TEX_T2_INDEX], T_TARGET);
   check("load: background word 2", f.bg[SGX544_BG_PRIMARY_WORD], sgx544_pds_primary_word(T_PDS_PRI));
   sgx544_pctl_iterated(SGX544_LOAD_TEMPS, SGX544_LOAD_POS_COMPS, 1, &pctl);
   check("load: background word 1", f.bg[SGX544_BG_PCTL_WORD], pctl | SGX544_PCTL_SECONDARY_FLAG);
   f.load = false;
   check("3D stage, clear", sgx544_frame_3d(&f), 0);
   check("clear: background word 2", f.bg[SGX544_BG_PRIMARY_WORD], sgx544_pds_primary_word(T_PDS_PRI));
}

/* The sampling primary programs of round 45: one texture (the base scene), two
 * (the second's DOUTI at data word 8 and its texture at 10-13), the same two
 * with the coordinates swapped between the textures, and a projective read.
 * The DOUTI words and MOVS words are the stock driver's; the texture words are
 * the base scene's T0 to T3 (0x07fe0090, 0x0c00f00f, the base, 0x2000). */
static void
test_sampled(void)
{
   uint32_t w[SGX544_PRIMARY_SAMPLED_WORDS_MAX];
   unsigned n, data;
   const uint32_t task = 0x07001234u;
   struct sgx544_sample one = {.set = 0, .tex = {0x07fe0090, 0x0c00f00f, 0x1009c000, 0x00002000}};
   struct sgx544_sample two[2] = {
      {.set = 0, .tex = {0x07fe0090, 0x0c00f00f, 0x1009c000, 0x00002000}},
      {.set = 1, .tex = {0x07fe0090, 0x0c00f00f, 0x1009c400, 0x00002000}},
   };
   static const uint32_t gold1[] = {
      0x07001234, 0x0000000a, 0x00000000, 0x0c00f900,
      0x07fe0090, 0x0c00f00f, 0x1009c000, 0x00002000,
      0x070001b5, 0x07040c02, 0x07041004, 0xaf000000,
   };
   static const uint32_t gold2[] = {
      0x07001234, 0x0000000a, 0x00000000, 0x0c00f100,
      0x07fe0090, 0x0c00f00f, 0x1009c000, 0x00002000,
      0x0c00f901, 0x00000000, 0x07fe0090, 0x0c00f00f,
      0x1009c400, 0x00002000, 0x00000000, 0x00000000,
      0x070001b5, 0x07040c02, 0x07041004, 0x07082102, 0x070c2804, 0xaf000000,
   };

   n = sgx544_primary_sampled(task, &one, 1, w, &data);
   compare("sampled primary, one texture", w, n, gold1, ARRAY_LEN(gold1), NULL);
   check("one sample's data words", data, 8);
   n = sgx544_primary_sampled(task, two, 2, w, &data);
   compare("sampled primary, two textures", w, n, gold2, ARRAY_LEN(gold2), NULL);
   check("two samples' data words", data, 16);
   /* the DOUTI words alone */
   check("DOUTI one sample, set 0", sgx544_douti_sample_word(0, false, true), 0x0c00f900);
   check("DOUTI first of two, set 0", sgx544_douti_sample_word(0, false, false), 0x0c00f100);
   check("DOUTI last of two, set 1", sgx544_douti_sample_word(1, false, true), 0x0c00f901);
   check("DOUTI swapped, first set 1", sgx544_douti_sample_word(1, false, false), 0x0c00f101);
   check("DOUTI swapped, last set 0", sgx544_douti_sample_word(0, false, true), 0x0c00f900);
   check("DOUTI projective", sgx544_douti_sample_word(0, true, true), 0x0c00fa00);
   check("DOUTI cube map (round 47)", sgx544_douti_sample_word_kind(0, SGX544_DOUTS_KIND_VAL_CUBE, true), 0x0c00fb00);
   check("DOUTI set past the sets", sgx544_douti_sample_word(16, false, true), 0);
   /* round 46: a sample that returns F16, and one DOUTI that iterates and samples */
   check("DOUTI iterate set 0 (4 comps) and sample set 1", sgx544_douti_iter_sample_word(0, 4, 1),
         0x2fc00901);
   check("T3 F16 RGBA8888", sgx544_tex_t3_f16(0x00002000), 0x80002000);
   check("T3 F16 565", sgx544_tex_t3_f16(0x10002000), 0x90002000);
   {
      struct sgx544_sample f = {.set = 0, .f16 = true, .tex = {0x07fe0000, 0x0c03f03f, 0x80100000, 0x00002000}};
      struct sgx544_sample it = {.set = 1, .iterate = true, .iter_f16 = true, .iter_set = 0, .iter_comps = 4,
                                 .tex = {0x07fe0000, 0x0c03f03f, 0x80100000, 0x00002000}};
      uint32_t o[SGX544_PRIMARY_SAMPLED_WORDS_MAX];
      unsigned dw = 0;

      check("F16 primary words", sgx544_primary_sampled(0, &f, 1, o, &dw), 12);
      check("F16 DOUTU word 1", o[1], 0xa);
      check("F16 DOUTI data", o[3], 0x0c00f900);
      check("F16 T3 in place", o[7], 0x80002000);
      check("F16 DOUTI MOVS", o[9], 0x07040c52);
      check("F16 DOUTT MOVS", o[10], 0x07041024);
      check("F16 data words", dw, 8);
      check("combined primary words", sgx544_primary_sampled(0, &it, 1, o, &dw), 12);
      check("combined DOUTU word 1", o[1], 0xe);
      check("combined DOUTI data", o[3], 0x2fc00901);
      check("combined T3 in place", o[7], 0x80002000);
      {
         /* round 47: a highp varying beside the sample, F32 back */
         struct sgx544_sample hp = it;

         hp.iter_f16 = false;
         check("highp DOUTI data (no b29)", sgx544_douti_iter_sample_word_prec(0, 4, 1, false), 0x0fc00901);
         check("highp primary words", sgx544_primary_sampled(0, &hp, 1, o, &dw), 12);
         check("highp DOUTU word 1", o[1], 0xe);
         check("highp DOUTI data in place", o[3], 0x0fc00901);
         check("highp T3 in place", o[7], 0x80002000);
         check("highp DOUTI MOVS", o[9], 0x07040cf2);
         check("highp DOUTT MOVS", o[10], 0x07041034);
         /* a highp vec2 beside the sample: two registers in the MOVS's b4-5, the texel after them */
         hp.iter_comps = 2;
         check("highp vec2 primary words", sgx544_primary_sampled(0, &hp, 1, o, &dw), 12);
         check("highp vec2 DOUTI MOVS", o[9], 0x07040cd2);
         check("highp data words", dw, 8);
      }
      {
         struct sgx544_sample two[2] = {f, f};

         check("two F16 samples are refused", sgx544_primary_sampled(0, two, 2, o, &dw), 0);
      }
   }
   /* the state words: the data words over 4 in b27-31, over the address in 16-byte
    * units: the stock programs at 0x70008020 had 0x0f000802 for 4 data words */
   check("state word, 8 data words", sgx544_pds_sized_word(0x70008020, 8), 0x17000802);
   check("state word, five iterations", sgx544_pds_iterated_word(0x70008020, 5),
         sgx544_pds_primary_word(0x70008020));
   check("state word, six iterations", sgx544_pds_iterated_word(0x70008020, 6),
         sgx544_pds_sized_word(0x70008020, 12));
   check("state word, 16 data words", sgx544_pds_sized_word(0x70008020, 16), 0x27000802);
   /* none or too many: no program */
   check("no samples", sgx544_primary_sampled(task, &one, 0, w, &data), 0);
   check("three samples", sgx544_primary_sampled(task, two, 3, w, &data), 0);
}

/* ---- the pixel control words known to hang the 3D ----
 *
 * Observed on hardware, not understood: the combinations of the window field
 * and the bits below it that hung the pixel task (a 3D job time-out, no BIF
 * fault), against the same programs' words that ran. The bits' meaning is
 * unknown, so these are rules from runs (sgx544-a31.md "A window of 28 needs
 * b24", "b25 past 28" and "The pixel window to 96"; sgx2-spilling.md, the
 * eleventh round):
 *  - a window of 28 with one DOUTI and a secondary (b17) needs b24:
 *    0x3803e000 hung (fragment.74, and the spilling M and N), 0x3903e000 ran.
 *    0x3801e000 (no secondary, a probe with no sample) ran, so the secondary
 *    is part of the rule; whether it is the cause is not separated;
 *  - past 28, two or more DOUTIs with b25 hung at 40, 52 and 56 (0x52836000,
 *    0x6a40e000, 0x7240e000) and ran without it. 32 and 36 ran with it
 *    (0x42816000, 0x4a816000) for reasons unknown; the rule flags b25 at every
 *    window past 28, as the driver no longer sets it there;
 *  - past 28 with none of b22-24 hung at 40, 56 and 72 (0x5001e000,
 *    0x7001e000, 0x9001e000, one DOUTI).
 */
#define T_PCTL_B24_SHIFT                  24
#define T_PCTL_B24_FLAG                   BITFIELD_BIT(T_PCTL_B24_SHIFT)
/* the window at which one DOUTI with a secondary needs b24 */
#define T_PCTL_NEEDS_B24_WINDOW_REGS      28u
/* the largest window b25 ran at in every run with two DOUTIs */
#define T_PCTL_B25_WINDOW_REGS_MAX        28u
/* the largest window a word with none of b22-24 ran at (b13-16 alone ran to 28) */
#define T_PCTL_NO_B22_24_WINDOW_REGS_MAX  28u
/* the sweep over what sgx544_pctl_iterated() may be asked for */
#define T_PCTL_SWEEP_TEMPS_MAX            96u
#define T_PCTL_SWEEP_PA_REGS_MAX          32u
#define T_PCTL_SWEEP_ITERS_MAX            4u

/* why word w would hang a task with n_iters DOUTIs, or NULL if no run says so */
static const char *
pctl_known_hang(uint32_t w, unsigned n_iters)
{
   unsigned regs = FIELD_GET(SGX544_PCTL_WINDOW_MASK, w) * SGX544_PCTL_WINDOW_REGS_PER_UNIT;

   if (regs == T_PCTL_NEEDS_B24_WINDOW_REGS && n_iters == 1 &&
       (w & SGX544_PCTL_SECONDARY_FLAG) && !(w & T_PCTL_B24_FLAG))
      return "a window of 28 with one DOUTI and a secondary, no b24";
   if (regs > T_PCTL_B25_WINDOW_REGS_MAX && n_iters > 1 && (w & SGX544_PCTL_B25_FLAG))
      return "b25 past a window of 28 with two or more DOUTIs";
   if (regs > T_PCTL_NO_B22_24_WINDOW_REGS_MAX && !FIELD_GET(SGX544_PCTL_B22_24_MASK, w))
      return "none of b22-24 past a window of 28";
   return NULL;
}

/* The hang rules against the hardware's words, then every word the winsys
 * builds, with a secondary and without, against the rules. */
static void
test_pctl_hangs(void)
{
   static const struct {
      uint32_t word;
      unsigned n_iters;
      bool hangs;
   } runs[] = {
      {0x3803e000, 1, true},  {0x3903e000, 1, false}, {0x3801e000, 1, false},
      {0x52836000, 2, true},  {0x6a40e000, 2, true},  {0x7240e000, 2, true},
      {0x6840e000, 2, false}, {0x7040e000, 2, false},
      {0x5001e000, 1, true},  {0x7001e000, 1, true},  {0x9001e000, 1, true},
      {0x7042e000, 1, false}, {0x9042e000, 1, false}, {0x9040e000, 1, false},
      {0x0801e000, 1, false}, {0x1341e000, 2, false}, {0x3b41e000, 2, false},
      {0x1003e000, 1, false}, {0x1801e000, 1, false},
      /* ran on hardware, but b25 past 28: flagged by the rule */
      {0x42816000, 2, true},  {0x4a816000, 2, true},
   };
   char what[96];
   unsigned bad = 0, words = 0;

   for (unsigned i = 0; i < ARRAY_LEN(runs); i++) {
      snprintf(what, sizeof(what), "pctl hang rule, 0x%08x with %u DOUTI%s", runs[i].word,
               runs[i].n_iters, runs[i].n_iters > 1 ? "s" : "");
      check(what, pctl_known_hang(runs[i].word, runs[i].n_iters) != NULL, runs[i].hangs);
   }
   for (unsigned temps = 0; temps <= T_PCTL_SWEEP_TEMPS_MAX; temps++) {
      for (unsigned pa = 0; pa <= T_PCTL_SWEEP_PA_REGS_MAX; pa++) {
         for (unsigned it = 1; it <= T_PCTL_SWEEP_ITERS_MAX; it++) {
            uint32_t w;

            if (!sgx544_pctl_iterated(temps, pa, it, &w))
               continue;
            words++;
            for (unsigned sec = 0; sec < 2; sec++) {
               uint32_t ws = sec ? w | SGX544_PCTL_SECONDARY_FLAG : w;
               const char *why = pctl_known_hang(ws, it);

               if (why && bad++ < 4)
                  printf("FAIL pctl %u temps, %u pa, %u DOUTIs: 0x%08x would hang (%s)\n",
                         temps, pa, it, ws, why);
            }
         }
      }
   }
   snprintf(what, sizeof(what), "pctl: none of the winsys's %u words is a known hang", words);
   check(what, bad, 0);
}

/* The state task's limms, now set in a parsed instruction (usse2_limm), against the text
 * assembler's words for the same lines: blocks of varied values */
#define T_LIMM_BLOCKS     64u
#define T_LIMM_SEED       0x9e3779b9u
#define T_LIMM_LCG_MUL    1664525u
#define T_LIMM_LCG_ADD    1013904223u

static void
test_limm_memo(void)
{
   uint32_t v = T_LIMM_SEED;
   unsigned bad = 0;

   for (unsigned b = 0; b < T_LIMM_BLOCKS; b++) {
      uint32_t block[SGX544_TA_BLOCK_WORDS], w[SGX544_TA_STATE_TASK_WORDS];
      unsigned n;

      for (unsigned i = 0; i < SGX544_TA_BLOCK_WORDS; i++) {
         v = v * T_LIMM_LCG_MUL + T_LIMM_LCG_ADD;
         /* every few blocks the edges: 0 and all ones */
         block[i] = b % 4 == 1 ? 0 : b % 4 == 2 ? ~0u : v;
      }
      n = sgx544_ta_state_task(block, SGX544_TA_BLOCK_WORDS, w);
      check("state task words", n, 2u * (SGX544_TA_BLOCK_WORDS + 2));
      for (unsigned i = 0; i < SGX544_TA_BLOCK_WORDS && n; i++) {
         struct sgx2_isa_instr in;
         char line[64], err[128];
         uint64_t want;

         snprintf(line, sizeof(line), "limm o%u, #%u", i, block[i]);
         if (!sgx2_isa_asm_line(line, &in, err, sizeof(err))) {
            printf("FAIL \"%s\": %s\n", line, err);
            failures++;
            continue;
         }
         want = sgx2_isa_encode(&in, SGX2_ISA_CORE_SGX544);
         if (w[2 + 2 * i] != (uint32_t)want || w[3 + 2 * i] != (uint32_t)(want >> 32))
            bad++;
      }
   }
   check("state task limms that differ from the text assembler's", bad, 0);
   if (!bad)
      printf("ok   state task limms: %u blocks match the text assembler\n", T_LIMM_BLOCKS);
}

/* ---- a partial render's region array (sgx544_region_keep) ---- */

#define T_KEEP_ROW_TILES 64u /* the keep mask's row, as sgxws_tile_mask's */
#define T_KEEP_WORD_BITS 32u
#define T_PANEL_W_PX     2048u
#define T_PANEL_H_PX     1536u
#define T_WINDOW_W_PX    800u
#define T_WINDOW_H_PX    600u
#define T_SMALL_PX       256u

static void
keep_set(uint32_t *keep, unsigned tx, unsigned ty)
{
   unsigned b = ty * T_KEEP_ROW_TILES + tx;

   keep[b / T_KEEP_WORD_BITS] |= 1u << (b % T_KEEP_WORD_BITS);
}

/* the entries of a macrotile walked (not outside) and, of them, the ones in keep or the pins */
static void
keep_check(const char *what, unsigned w, unsigned h, unsigned x0, unsigned y0, unsigned x1,
           unsigned y1)
{
   static uint32_t full[SGX544_RGN_WORDS_MAX], rgn[SGX544_RGN_WORDS_MAX];
   uint32_t keep[T_KEEP_ROW_TILES * T_KEEP_ROW_TILES / T_KEEP_WORD_BITS] = {0};
   const unsigned coord = SGX544_TILE_PX / SGX544_RGN_COORD_PX;
   struct sgx544_tiling tl;
   unsigned in_rect = 0, pins_out = 0, bad = 0, walked;
   char line[128];

   sgx544_tiling(w, h, 1, &tl);
   sgx544_region_array(&tl, T_STREAMS, sgx544_req_base(T_BG_BLOCK), full);
   for (unsigned ty = y0; ty < y1; ty++)
      for (unsigned tx = x0; tx < x1; tx++)
         keep_set(keep, tx, ty), in_rect++;
   /* NULL: every tile, the array unchanged */
   memcpy(rgn, full, tl.entries * SGX544_RGN_ENTRY_WORDS * 4);
   snprintf(line, sizeof(line), "%s: no mask walks every tile", what);
   check(line, sgx544_region_keep(&tl, NULL, 0, rgn), tl.tiles_x * tl.tiles_y);
   snprintf(line, sizeof(line), "%s: no mask, array unchanged", what);
   check(line, memcmp(rgn, full, tl.entries * SGX544_RGN_ENTRY_WORDS * 4), 0);

   walked = sgx544_region_keep(&tl, keep, T_KEEP_ROW_TILES, rgn);
   for (unsigned m = 0; m < tl.grid * tl.grid; m++) {
      unsigned mt = tl.mt_x * tl.mt_y;
      int first = -1, last = -1;

      for (unsigned j = 0; j < mt; j++)
         if (!(full[SGX544_RGN_ENTRY_WORDS * (m * mt + j)] & SGX544_RGN_W0_OUTSIDE_FLAG)) {
            if (first < 0)
               first = j;
            last = j;
         }
      for (unsigned j = 0; j < mt; j++) {
         const uint32_t *f = full + SGX544_RGN_ENTRY_WORDS * (m * mt + j);
         const uint32_t *e = rgn + SGX544_RGN_ENTRY_WORDS * (m * mt + j);
         unsigned tx = FIELD_GET(SGX544_RGN_W0_X_MASK, f[0]) / coord,
                  ty = FIELD_GET(SGX544_RGN_W0_Y_MASK, f[0]) / coord;
         bool inside = !(f[0] & SGX544_RGN_W0_OUTSIDE_FLAG);
         bool kept = inside && tx >= x0 && tx < x1 && ty >= y0 && ty < y1;
         bool pin = (int)j == first || (int)j == last;

         if (pin && !kept)
            pins_out++;
         if (!inside || kept || pin) {
            /* unchanged */
            bad += memcmp(e, f, SGX544_RGN_ENTRY_WORDS * 4) != 0;
         } else {
            /* outside now, no stream, its coordinates and macrotile kept */
            bad += e[0] != (f[0] | SGX544_RGN_W0_OUTSIDE_FLAG) || e[SGX544_RGN_W1_WORD] != 0 ||
                   e[2] != f[2];
         }
      }
   }
   snprintf(line, sizeof(line), "%s: entries other than the mask's", what);
   check(line, bad, 0);
   snprintf(line, sizeof(line), "%s: tiles walked (%u in the rect, %u pins outside it)", what,
            in_rect, pins_out);
   check(line, walked, in_rect + pins_out);
}

static void
test_region_keep(void)
{
   /* the panel, an 800x600 window in its middle: 25 x 19 tiles at (19,14) */
   keep_check("keep, 2048 x 1536 window", T_PANEL_W_PX, T_PANEL_H_PX, 19, 14, 45, 34);
   /* a cursor's two tiles */
   keep_check("keep, 2048 x 1536 cursor", T_PANEL_W_PX, T_PANEL_H_PX, 40, 20, 42, 21);
   /* nothing: the pins alone (16 macrotiles' first and last) */
   keep_check("keep, 2048 x 1536 empty", T_PANEL_W_PX, T_PANEL_H_PX, 0, 0, 0, 0);
   /* a target with outside entries (25 x 19 tiles in a 32 x 32 grid) */
   keep_check("keep, 800 x 600 corner", T_WINDOW_W_PX, T_WINDOW_H_PX, 20, 15, 25, 19);
   /* the 2 x 2 grid */
   keep_check("keep, 256 x 256 middle", T_SMALL_PX, T_SMALL_PX, 3, 3, 5, 5);
}

/* ---- a frame like the last keeps its region array and tile streams ---- */

/* sizes past the 300-tile switch to the 4 x 4 macrotile grid and under it, the panel, a window */
#define T_GRID_LARGE_W_PX 640u /* 20 x 15 tiles: 300, the 4 x 4 grid */
#define T_GRID_SMALL_W_PX 608u /* 19 x 15 tiles: 285, the 2 x 2 grid */
#define T_GRID_H_PX       480u
#define T_REUSE_TA_KICKS  2u
/* a second place for the streams and the object (another frame's ring layout) */
#define T_MOVED_BYTES     0x100u
/* the one tile a partial render keeps */
#define T_PARTIAL_TILE_X  3u
#define T_PARTIAL_TILE_Y  4u

struct reuse_in {
   unsigned w, h;
   uint32_t streams, object;
   unsigned n_kicks;
   const uint32_t *keep;
};

/* frame f as sgxws_544_build() leaves it for a new frame: all but its region array and tile
 * streams (and what they hold) cleared, then in's inputs */
static void
reuse_frame(struct sgx544_frame *f, const struct reuse_in *in, bool reuse)
{
   memset(f, 0, offsetof(struct sgx544_frame, rgn));
   memset(&f->n_streams, 0, sizeof(*f) - offsetof(struct sgx544_frame, n_streams));
   f->width = in->w;
   f->height = in->h;
   f->clear_argb = T_COLOR;
   f->code = t_code;
   f->va = (struct sgx544_frame_layout){
      .bg_block = T_BG_BLOCK, .region_headers = T_BLOCK, .streams = in->streams,
      .object = in->object, .pds_secondary = T_PDS_SEC, .pds_primary = T_PDS_PRI,
      .pds_event = T_PDS_EVENT, .use_nop = T_USE_NOP, .use_pixel = T_USE_PIXEL,
      .use_eot = T_USE_EOT, .use_eor = T_USE_EOR, .target = T_TARGET,
   };
   f->n_kicks = in->n_kicks;
   f->keep = in->keep;
   f->keep_row_tiles = T_KEEP_ROW_TILES;
   f->reuse_region = f->reuse_streams = reuse;
}

/* one frame of the kept one against a fresh one built from the same inputs */
static void
reuse_check(const char *what, struct sgx544_frame *kept, struct sgx544_frame *fresh,
            const struct reuse_in *in)
{
   char line[128];

   reuse_frame(kept, in, true);
   reuse_frame(fresh, in, false);
   fresh->rgn_kept.valid = fresh->streams_kept.valid = false;
   if (sgx544_frame_3d(kept) || sgx544_frame_clear_objects(kept) || sgx544_frame_3d(fresh) ||
       sgx544_frame_clear_objects(fresh)) {
      printf("FAIL %s: a frame didn't build\n", what);
      failures++;
      return;
   }
   snprintf(line, sizeof(line), "%s: the region array", what);
   check(line, memcmp(kept->rgn, fresh->rgn,
                      fresh->tiling.entries * SGX544_RGN_ENTRY_WORDS * sizeof(uint32_t)), 0);
   snprintf(line, sizeof(line), "%s: tiles walked", what);
   check(line, kept->walked_tiles, fresh->walked_tiles);
   snprintf(line, sizeof(line), "%s: the tile streams", what);
   check(line, kept->n_streams == fresh->n_streams &&
                  !memcmp(kept->streams, fresh->streams,
                          fresh->n_streams * SGX544_STREAM_STRIDE_WORDS * sizeof(uint32_t)), 1);
}

static void
test_reuse(void)
{
   static struct sgx544_frame kept, fresh;
   static uint32_t keep[T_KEEP_ROW_TILES * T_KEEP_ROW_TILES / T_KEEP_WORD_BITS];
   const struct reuse_in window = {T_WINDOW_W_PX, T_WINDOW_H_PX, T_STREAMS, T_OBJECT,
                                   T_REUSE_TA_KICKS, NULL};
   struct reuse_in in = window;

   keep_set(keep, T_PARTIAL_TILE_X, T_PARTIAL_TILE_Y);
   reuse_check("reuse, the first frame", &kept, &fresh, &in);
   reuse_check("reuse, the same frame again", &kept, &fresh, &in);
   check("reuse, the same frame again: kept", kept.rgn_kept.valid && kept.streams_kept.valid, 1);
   in.w = T_PANEL_W_PX, in.h = T_PANEL_H_PX;
   reuse_check("reuse, the target resized up", &kept, &fresh, &in);
   in = window;
   reuse_check("reuse, the target resized back", &kept, &fresh, &in);
   in.w = T_WINDOW_W_PX - SGX544_TILE_PX;
   reuse_check("reuse, a tile column fewer", &kept, &fresh, &in);
   in.w = T_GRID_LARGE_W_PX, in.h = T_GRID_H_PX;
   reuse_check("reuse, the 4 x 4 grid at 300 tiles", &kept, &fresh, &in);
   in.w = T_GRID_SMALL_W_PX;
   reuse_check("reuse, the 2 x 2 grid under it", &kept, &fresh, &in);
   in = window;
   in.streams += T_MOVED_BYTES;
   reuse_check("reuse, the streams moved", &kept, &fresh, &in);
   in.object += T_MOVED_BYTES;
   reuse_check("reuse, the object moved", &kept, &fresh, &in);
   /* the next ring slot's layout, then this one's again */
   in.streams = T_STREAMS, in.object = T_OBJECT;
   reuse_check("reuse, the streams and object back", &kept, &fresh, &in);
   in.streams += T_MOVED_BYTES, in.object += T_MOVED_BYTES;
   reuse_check("reuse, the streams and object moved together", &kept, &fresh, &in);
   in.streams = T_STREAMS, in.object = T_OBJECT;
   in.n_kicks = 0;
   reuse_check("reuse, 3D only (the marks set)", &kept, &fresh, &in);
   in.n_kicks = T_REUSE_TA_KICKS;
   reuse_check("reuse, the TA stage again (the marks cleared)", &kept, &fresh, &in);
   in.keep = keep;
   reuse_check("reuse, a partial render", &kept, &fresh, &in);
   check("reuse, a partial render: not kept", kept.rgn_kept.valid, 0);
   in.keep = NULL;
   reuse_check("reuse, every tile after the partial render", &kept, &fresh, &in);
   /* (a 4x target is never rendered on this core: sgxws_544_build refuses it, so the
    * sample count is no input of the array) */
}


/* A sample merged after plain iterations (sgx544_words.h, "a sample merged after plain
 * iterations"): jellyfish's shape, three F32 vec4 sets as round 47's group 4 iterates them
 * (their DOUTI and MOVS words), the fourth set's DOUTI the round-47 iterate-and-sample word at
 * data word 6, the texture at 8-11 with T3's return bit, the DOUTT reading rows 2 for F32.
 * Provisional words: the tablet runs decide them (2026-12-18). */
static void
test_merged(void)
{
   uint32_t w[SGX544_PRIMARY_MERGED_WORDS_MAX];
   unsigned n, data = 0;
   const uint32_t task = 0x07001234u;
   const struct sgx544_iter plain[3] = {{0, 4}, {1, 4}, {2, 4}};
   struct sgx544_sample s = {.set = 4, .iterate = true, .iter_set = 3, .iter_comps = 4,
                             .tex = {0x07fe0090, 0x4c03f03f, 0x00200000, 0x00002000}};
   static const uint32_t gold[] = {
      0x07001234, 0x0000000e, 0x00000000, 0x0dc0000f,
      0x0dc0100f, 0x0dc0200f, 0x0fc03904, 0x00000000,
      0x07fe0090, 0x4c03f03f, 0x00200000, 0x80002000,
      0x070001b5, 0x07040c32, 0x07041132, 0x07041632, 0x07081bf2, 0x07082034, 0xaf000000,
   };

   n = sgx544_primary_merged(task, plain, 3, &s, w, &data);
   compare("merged primary, three sets and a sampling fourth", w, n, gold, ARRAY_LEN(gold), NULL);
   check("merged data words", data, SGX544_MERGED_DATA_WORDS);
   n = sgx544_primary_merged(task, plain, 1, &s, w, &data);
   check("merged, one plain set: words", n, SGX544_MERGED_DATA_WORDS + SGX544_MERGED_CODE_FIXED + 1);
   check("merged, one plain set: the merged DOUTI at word 4", w[4], 0x0fc03904);
   check("merged, one plain set: its MOVS", w[SGX544_MERGED_DATA_WORDS + 2], 0x07041132 | 0xc0);
   check("merged, no plain set: refused (sgx544_primary_sampled's)", sgx544_primary_merged(task, plain, 0, &s, w, &data), 0);
   check("merged, four plain sets: refused", sgx544_primary_merged(task, plain, 4, &s, w, &data), 0);
   s.iter_f16 = true;
   check("merged, an F16 set: refused", sgx544_primary_merged(task, plain, 3, &s, w, &data), 0);
}
/* The device's cores as the arrays are laid out for: the kernel's count up to the family's
 * sixteen, the A31's two for an older kernel's 0 or a count past sixteen */
static void
test_dev_cores(void)
{
   check("dev cores: 0 (an older kernel)", sgx544_dev_cores(0), SGX544_TA_CORES_DEFAULT);
   check("dev cores: one", sgx544_dev_cores(1), 1);
   check("dev cores: the A31's two", sgx544_dev_cores(2), 2);
   check("dev cores: the Exynos 5410's three", sgx544_dev_cores(3), 3);
   check("dev cores: eight", sgx544_dev_cores(8), 8);
   check("dev cores: sixteen", sgx544_dev_cores(SGX544_TA_CORES_MAX), SGX544_TA_CORES_MAX);
   check("dev cores: past sixteen", sgx544_dev_cores(SGX544_TA_CORES_MAX + 1), SGX544_TA_CORES_DEFAULT);
   check("region cores: sixteen, a TA pass", sgx544_region_cores(SGX544_TA_CORES_MAX, true),
         SGX544_TA_CORES_MAX);
   check("region cores: sixteen, the 3D alone", sgx544_region_cores(SGX544_TA_CORES_MAX, false), 1);
}
int
main(void)
{
   test_dev_cores();
   test_words();
   test_limm_memo();
   test_iterated();
   test_sampled();
   test_merged();
   test_depth();
   test_load();
   test_frame();
   test_pixel_secondary();
   test_ta();
   test_ta_many();
   test_sizes();
   test_pctl_hangs();
   test_region_keep();
   test_reuse();
   if (failures)
      printf("%d failed\n", failures);
   else
      printf("all passed\n");
   return failures ? 1 : 0;
}
