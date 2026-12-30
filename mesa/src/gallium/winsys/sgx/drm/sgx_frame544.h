/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * SGX544 frames (sgx_frame544.c). A frame is two stages, as the SGX545's
 * render is (sgx_frame.c):
 *
 *  - the TA stage: one VDM stream of every draw (per draw its state
 *    update and the draw), then the terminate frame, and the draws' PDS
 *    programs: one TA kick of the whole stream, then a closing kick of its
 *    terminate frame (sgx544-a31.md round 34). The kernel runs the kicks in
 *    order and writes the parameter buffer and the region array.
 *  - the 3D stage: the background block, the region array, the pixel
 *    event and its end-of-tile and end-of-render tasks.
 *
 * Both go as one render job (DRM_POWERVR_SGX_EXT_SGX544_RENDER) with the
 * TA kicks; a frame of no draws is the 3D stage alone, a render job of no
 * kick, or a transfer (DRM_POWERVR_SGX_EXT_SGX544_TRANSFER_REGIONS) on a
 * kernel without the render extension.
 *
 * The builders are pure: each writes words into a caller's buffer, so
 * sgx_frame544_test.c checks them word for word.
 */
#ifndef SGX_FRAME544_H
#define SGX_FRAME544_H

#include <stdbool.h>
#include <stdint.h>

#include "sgx544_words.h"

struct sgx_core;

/* A frame's draws are all in one draw kick's stream, however many: the
 * caller gives the draws (sgx544_frame.draws) and the stream's room
 * (sgx544_frame.vdm), sized for them (SGX544_TA_STREAM_WORDS). */
/* the draw kick of the whole stream, then the closing kick */
#define SGX544_TA_KICKS_MAX         2u

/* What the kick sends: one render job, or a transfer (sgx_powervr_sgx.c). */
struct sgxws_sgx544_job {
   uint32_t bg_block;
   uint32_t pds_secondary, pds_primary; /* the background's programs */
   uint32_t pixel_event, pixel_event_rows;
   uint32_t region_headers;        /* the extension's region array (core 0's) */
   /* bytes from one core's array to the next's; 0 for one array, the TA on
    * core 0 */
   uint32_t region_core_stride;
   uint32_t last_tile_x, last_tile_y; /* 32-pixel tiles */
   float bg_depth;
   /* the TA kicks' VDM streams, in order: the draws', then the closing
    * one; none for a 3D-only render */
   uint32_t kicks[SGX544_TA_KICKS_MAX];
   unsigned n_kicks;
   uint32_t width, height;
};

/* A vertex of a host-written object, in pixels. */
struct sgx544_vertex {
   float x, y, z;
};

/* Where the USSE pixel code heap is, for DOUTU words. */
struct sgx544_code_heap {
   uint32_t base;          /* the heap's device address */
   unsigned window_log2;   /* each code base's window */
   unsigned base_index;    /* the heap's first code base */
};

#define SGX544_CLEAR_PROGRAM_TAIL_NOPS 16u /* nops after the end, as the blit's */
#define SGX544_CLEAR_PROGRAM_INSTS  3u
#define SGX544_CLEAR_PROGRAM_WORDS  (2u * (SGX544_CLEAR_PROGRAM_INSTS + SGX544_CLEAR_PROGRAM_TAIL_NOPS))
#define SGX544_NOP_TASK_WORDS       4u
#define SGX544_END_TASK_WORDS       2u
#define SGX544_EOT_TASK_WORDS       (2u * (1u + SGX544_EOT_REGS + 1u))
/* an end-of-tile task of several targets (sgx544_eot_task_targets): its emits, each limm r0-r5 and the
 * emit, after the first word pair */
#define SGX544_EOT_TARGETS_TASK_WORDS (2u * (1u + SGX544_EOT_EMITS_MAX * (SGX544_EOT_REGS + 1u)))
#define SGX544_EOR_TASK_WORDS       (2u * (1u + SGX544_EOR_REGS + 1u))
#define SGX544_SECONDARY_DATA_ROWS  1u
#define SGX544_SECONDARY_WORDS      (SGX544_PDS_ROW_WORDS * SGX544_SECONDARY_DATA_ROWS + 2u)
#define SGX544_PRIMARY_DATA_ROWS    3u
#define SGX544_PRIMARY_CODE_WORDS   4u
#define SGX544_PRIMARY_WORDS        (SGX544_PDS_ROW_WORDS * SGX544_PRIMARY_DATA_ROWS + \
                                     SGX544_PRIMARY_CODE_WORDS)
/* an iterating primary: the same data rows, then the DOUTU, a DOUTI a set
 * and HALT */
#define SGX544_PRIMARY_ITERATED_WORDS (SGX544_PDS_ROW_WORDS * SGX544_PRIMARY_DATA_ROWS + \
                                       SGX544_PRIMARY_ITER_DOUTIS_MAX + 2u)
#define SGX544_RGN_WORDS_MAX        (SGX544_RGN_ENTRIES_MAX * SGX544_RGN_ENTRY_WORDS)
/* The TA's background programs' rows in a render job, as the blit's
 * (RJ_PDS_ROWS); the kernel reads the programs from the block. */
#define SGX544_RENDER_BG_PDS_ROWS   3u
/* The background block's bytes the kernel reads (and copies into the
 * parameter buffer's reach) */
#define SGX544_BG_BLOCK_BYTES       0x200u

/* The TA stage's programs. */
#define SGX544_TA_STATE_TASK_WORDS  (2u * (1u + SGX544_TA_BLOCK_WORDS_MAX + 1u))
#define SGX544_TA_TERM_TASK_WORDS   (2u * 3u)
#define SGX544_TA_EMPTY_TASK_WORDS  (2u * 2u)
/* vertex attribute streams, one data row and two code words each (eight
 * ran, sgx544-a31.md round 47) */
#define SGX544_TA_STREAMS_MAX       8u
/* the vec4 attributes one stream of copied vertices can fetch (SGX544_PDS_DOUTD_DWORDS_MAX), and so
 * the most a draw has */
#define SGX544_TA_STREAM_ATTRS_MAX  4u
#define SGX544_TA_ATTRS_MAX         (SGX544_TA_STREAMS_MAX * SGX544_TA_STREAM_ATTRS_MAX)
/* the vertex task registers an attribute takes, whatever dwords it is fetched as */
#define SGX544_VTX_ATTR_REGS        4u
/* the index masks one vertex program's streams may AND their index with (struct
 * sgx544_vertex_stream index_mask): DS1 words after the strides */
#define SGX544_VERTEX_PDS_MASKS_MAX 2u
/* (a masked stream's AND is a third code word) */
#define SGX544_VERTEX_PDS_WORDS_MAX (SGX544_PDS_ROW_WORDS * (SGX544_TA_STREAMS_MAX + 1u) + \
                                     3u * SGX544_TA_STREAMS_MAX + 2u)
/* the terminate frame: the empty update, three updates, the terminate, the
 * end */
#define SGX544_TA_TERM_FRAME_WORDS  (SGX544_VDM_ENTRY_WORDS * \
                                     (2u + SGX544_VDM_UPDATE_INDEX_LAST - \
                                      SGX544_VDM_UPDATE_INDEX_FIRST + 1u) + 1u)
/* a frame's stream: per draw its state update and the draw, then the
 * terminate frame and the stream's end */
#define SGX544_TA_DRAW_HEAD_WORDS   (SGX544_VDM_ENTRY_WORDS + SGX544_VDM_DRAW_WORDS)
#define SGX544_TA_STREAM_WORDS(n)   ((n) * SGX544_TA_DRAW_HEAD_WORDS + SGX544_TA_TERM_FRAME_WORDS + \
                                     1u)

/* One vertex attribute stream the vertex program fetches. */
struct sgx544_vertex_stream {
   uint32_t va;        /* vertex 0's dwords */
   uint32_t stride;    /* bytes from one vertex to the next */
   unsigned dwords;    /* dwords a vertex */
   unsigned reg;       /* the first PA register they land in */
   /* 0: the index as it is; else the index ANDed with it first (a batch of instances whose
    * indices are instance << k | vertex: the vertex's bits, or the instance's with the stride
    * times 2^k) */
   uint32_t index_mask;
};

/* ---- the builders ---- */

uint32_t sgx544_req_base(uint32_t bg_block_va);
uint32_t sgx544_pds_state_word(uint32_t pds_va);
/* a primary program's word: the address and its rows field */
uint32_t sgx544_pds_primary_word(uint32_t pds_va);
/* word 1 with its window field sized for temps temporaries and pa0-pa1, its
 * other bits kept; false past the field's 96 registers */
bool sgx544_pctl_window(uint32_t word1, unsigned temps, uint32_t *out);
/* the pixel control word of a task with temps temporaries */
bool sgx544_pctl(unsigned temps, uint32_t *out);
/* the pixel control word of an iterating task: temps temporaries and pa_regs
 * iterated registers in the window, n_iters DOUTIs, with the bits that go with
 * the window's size (sgx544_words.h); false past the window */
bool sgx544_pctl_iterated(unsigned temps, unsigned pa_regs, unsigned n_iters, uint32_t *out);
/* whether that word's bits below the window field are a guess (a window no run
 * or capture has had them for) */
bool sgx544_pctl_window_provisional(unsigned temps, unsigned pa_regs, unsigned n_iters);
uint32_t sgx544_doutu_w0(const struct sgx544_code_heap *h, uint32_t use_va, unsigned temps);
/* DOUTU src1 row r, the selects of a secondary or primary */
uint32_t sgx544_pds_doutu(unsigned row);

/* a pixel secondary of n values' state word, its data words declared (SGX_PDS_SEC_UNSIZED=1:
 * the address alone, the old word, for A/B runs) */
uint32_t sgx544_pixel_secondary_word(uint32_t pds_va, unsigned n);
void sgx544_bg_block(uint32_t secondary_va, uint32_t pctl, uint32_t primary_va,
                     unsigned w, unsigned h, uint32_t out[SGX544_BG_WORDS]);
/* The tiling of a w x h target (sgx544_words.h, the region array) */
struct sgx544_tiling {
   unsigned split;            /* tiles a side for each 32-pixel unit: 1, or 2 at 4x */
   unsigned tiles_x, tiles_y; /* the target's tiles, whole units */
   unsigned grid;             /* macrotiles a side: 2 or 4 */
   unsigned mt_x, mt_y;       /* a macrotile's tiles a side */
   unsigned pad_x, pad_y;     /* the grid's tiles a side: grid * mt */
   unsigned entries;          /* the array's: pad_x * pad_y */
};
/* false for an empty target or one past SGX544_TARGET_PX_MAX (at 4x, _4X) */
bool sgx544_tiling(unsigned w, unsigned h, unsigned samples, struct sgx544_tiling *t);
/* the number of the macrotile in grid column gx and row gy */
unsigned sgx544_mt_number(unsigned grid, unsigned gx, unsigned gy);
/* the region array of a tiling, t->entries of them: each tile inside the
 * target its stream at stream_base + k * 64, k counting in entry order */
void sgx544_region_array(const struct sgx544_tiling *t, uint32_t stream_base,
                         uint32_t request_base, uint32_t *out);
/*
 * A partial render: the tiles of an array (sgx544_region_array) a render
 * walks, the rest marked outside (b9, no stream) so the 3D neither loads nor
 * stores them and the target keeps what it held there.  keep is a mask of
 * tiles, a bit each, row by row, keep_row_tiles a row (bit ty *
 * keep_row_tiles + tx of word bit / 32); NULL keeps every tile.  Each
 * macrotile's first and last entries inside the target are always walked:
 * the TA writes its marks there (b26, b28, the render's last b31; sgx544-a31.md
 * round 27), and a walk whose mark lands on an outside entry stalls (RT2).
 * Returns the tiles walked.
 */
unsigned sgx544_region_keep(const struct sgx544_tiling *t, const uint32_t *keep,
                            unsigned keep_row_tiles, uint32_t *rgn);
/* The device's cores as the region arrays are sized for: num_cores as the kernel reports
 * it, SGX544_TA_CORES_DEFAULT when it reports 0 (an older kernel) or past
 * SGX544_TA_CORES_MAX. */
unsigned sgx544_dev_cores(unsigned num_cores);
/* The region arrays a frame takes: one a core of the device (sgx544_dev_cores) for a TA
 * pass, each core's TA binning its own tiles into its own array, whatever the target's size
 * (with one array every core's 3D walks it, so every tile is shaded again: a blend applied
 * twice, the cores racing on the tile); one for a 3D-only frame. SGX544_CORES=n, at most
 * the device's, overrides the count. */
unsigned sgx544_region_cores(unsigned num_cores, bool ta);
/* one core's array in bytes, rounded to the stride's alignment */
uint32_t sgx544_region_core_bytes(const struct sgx544_tiling *t);
/* region_headers_core_stride for that many arrays: 0 for one */
uint32_t sgx544_region_core_stride(const struct sgx544_tiling *t, unsigned cores);
/* a tile's stream naming one object whose ISP words are at isp_va */
void sgx544_stream(uint32_t isp_va, uint32_t request_base,
                   uint32_t out[SGX544_STREAM_WORDS]);
/* the ISP A word for a depth compare (SGX544_ISPA_DCMP_VAL_*) and write */
uint32_t sgx544_ispa(unsigned dcmp, bool depth_write);
/* a draw's ISP B word: glPolygonOffset's factor and units, clamped to the fields' range */
uint32_t sgx544_ispb(int factor, int units);
/* the same with the pass type (SGX544_ISPA_PASS_TYPE_VAL_*) in b25-27 */
uint32_t sgx544_ispa_pass(unsigned dcmp, bool depth_write, unsigned pass_type);
/* one triangle, its window sized for temps; false if too many */
bool sgx544_object(const uint32_t pds_words[SGX544_OBJ_PDS_WORDS], unsigned temps,
                   uint32_t color, const struct sgx544_vertex v[SGX544_OBJ_VERTICES],
                   uint32_t out[SGX544_OBJ_WORDS]);
/* the end-of-tile task (render form) writing a w x h target at dst_va, its rows pitch pixels apart
 * (a multiple of 2: the field counts 8-byte units; w for a target whose rows are as wide as it);
 * with 4 samples each pixel's are averaged */
unsigned sgx544_eot_task(uint32_t dst_va, unsigned w, unsigned h, unsigned pitch, unsigned samples,
                         uint32_t out[SGX544_EOT_TASK_WORDS]);
/* a target of an end-of-tile task of several (sgx544_eot_task_targets) */
struct sgx544_eot_target {
   uint32_t va;
   unsigned pitch; /* in pixels, a multiple of 2 */
};
/* the end-of-tile task storing each tile's o0 to n targets of w x h, one PBE emit each (padded with an
 * empty emit to an odd count: SGX544_EMIT_HI_END_FLAG's comment), 1 sample; its words, 0 when n is
 * 0 or the emits pass SGX544_EOT_EMITS_MAX */
unsigned sgx544_eot_task_targets(const struct sgx544_eot_target *t, unsigned n, unsigned w, unsigned h,
                                 uint32_t out[SGX544_EOT_TARGETS_TASK_WORDS]);
/* the end-of-render task */
unsigned sgx544_eor_task(uint32_t out[SGX544_EOR_TASK_WORDS]);

/*
 * A hand-written probe task (SGX544_PROBE_PIXEL, SGX544_PROBE_EOT: sgx544-a31.md "Several color
 * targets"), read from a file of lines, '#' and a blank to the end of a line a comment:
 *   LO HI                   one instruction's two words in hex, low first
 *   limm REG VALUE [FLAGS]  `limm REG, #VALUE FLAGS` (REG r5, o1, pa4, ...); VALUE terms joined
 *                           by '|' or '+': hex numbers and the names RT (the render's target),
 *                           RT2 to RT5 (the targets of the one to four renders before it,
 *                           latest first), EXT (the extents word,
 *                           width - 1 | height - 1 << 12) and HPITCH (the pitch in pixels / 2 - 1)
 *   asm TEXT                one instruction in the assembler's text
 * Its words into out (at most max), or 0 when the file or a line is wrong (said).
 */
#define SGX544_PROBE_PREV_TARGETS 4u
struct sgx544_probe_names {
   uint32_t rt, prev[SGX544_PROBE_PREV_TARGETS], ext, hpitch;
};
#define SGX544_PROBE_TASK_WORDS_MAX 256u
unsigned sgx544_probe_task(const char *path, const struct sgx544_probe_names *v, uint32_t *out,
                           unsigned max);
/* the second store task (SGX544_STORE2_*): the end-of-tile task with r4 = 1 and r5 = 0 */
unsigned sgx544_store2_task(uint32_t dst_va, unsigned w, unsigned h, unsigned pitch,
                            uint32_t out[SGX544_EOT_TASK_WORDS]);
/* the task that only ends: phas.i #0, #0 [end wait=7] */
unsigned sgx544_end_task(uint32_t out[SGX544_END_TASK_WORDS]);
/* the pixel-event program: the two tasks' DOUTU words 0 */
unsigned sgx544_pixel_event(uint32_t eot_w0, uint32_t eor_w0, uint32_t out[SGX544_PE_WORDS]);
/*
 * The pixel-event program's forms (sgx544_words.h, "the render's form"), each adding to
 * the last: the transfer's (what renders used first); word 4 the end task (T1); and word 6
 * 0 with the third path's src2 row 1 (T2); and word 2 the second store task (T3).
 */
#define SGX544_PE_FORM_VAL_TRANSFER        0u
#define SGX544_PE_FORM_VAL_END_TASK        1u
#define SGX544_PE_FORM_VAL_ELSE_ROW1       2u
#define SGX544_PE_FORM_VAL_STORE2          3u
/* the renders' (sgx_frame544_rec.c): the first form with which a punch-through (discard)
 * render finishes on the tablet (2026-12-18, sgx544-observed.md 5; the form before it still timed
 * out); an opaque render is right in each */
#define SGX544_PE_FORM_VAL_RENDER          SGX544_PE_FORM_VAL_ELSE_ROW1
struct sgx544_pe_tasks {
   uint32_t eot_w0, eor_w0; /* every form's */
   uint32_t end_w0;         /* from SGX544_PE_FORM_VAL_END_TASK on */
   uint32_t store2_w0;      /* SGX544_PE_FORM_VAL_STORE2's */
};
/* the program in a form; 0 if the form is unknown */
unsigned sgx544_pixel_event_form(const struct sgx544_pe_tasks *t, unsigned form,
                                 uint32_t out[SGX544_PE_WORDS]);
/* fa440700; nop [end] */
unsigned sgx544_nop_task(uint32_t out[SGX544_NOP_TASK_WORDS]);
/* the clear's pixel task: fa440700; limm r0, #argb [skipinv];
 * or o0, r0, #0 [skipinv end_guess]; nops. The output instruction ends the
 * task: a separate nop [end] after it loses partially covered 8x4 blocks of
 * the next draw (sgx544-a31.md 2026-12-17). */
/* The word o0 must hold for the target to store argb, the BGRA8888 word
 * (0xAARRGGBB, B in byte 0), under end-of-tile channel order chan
 * (SGX544_EOT_R0_CHAN_VAL_*) */
uint32_t sgx544_o0_word(uint32_t argb, unsigned chan);
/* argb: the target's BGRA8888 word */
unsigned sgx544_clear_program(uint32_t argb, uint32_t out[SGX544_CLEAR_PROGRAM_WORDS]);
/* the nops after a pixel program's end (SGX544_CLEAR_PROGRAM_TAIL_NOPS), their word count */
unsigned sgx544_tail_nops(uint32_t out[2u * SGX544_CLEAR_PROGRAM_TAIL_NOPS]);
/* The background load's pixel task, for a render that doesn't start with a color clear: the
 * background's primary iterates the pixel's position (SGX544_LOAD_POS_SET: x, y at pixel
 * centers in the target's row order) into pa0-pa1, and the task reads the target's own memory
 * there with a dependent read (the target's words in sa0-sa3, written by the background's
 * secondary) and moves the texel, packed as it is stored, to o0 unchanged, ending on that
 * move:
 *   fa440700; limm r0-r3 = 1/w, 1/h, 0, 0; fma pa0, pa0, r0, r2 (both lanes: x/w, y/h);
 *   nop [nosched]; smp.2d pa0, pa0, sa0; wdf; or o0, pa0, #0 [skipinv end_guess];
 * then the clear's tail of nops. (The background object's own set 0 iterates to NaN: it
 * carries no texture coordinates as the block is written.) Its words, 0 if it didn't
 * assemble. */
#define SGX544_LOAD_PROGRAM_INSTS   10u
#define SGX544_LOAD_PROGRAM_WORDS   (2u * (SGX544_LOAD_PROGRAM_INSTS + SGX544_CLEAR_PROGRAM_TAIL_NOPS))
#define SGX544_LOAD_TEMPS           4u  /* r0-r3: the scale pair and the zero pair */
#define SGX544_LOAD_SCALE_TEMPS     2u  /* r0-r1: the scale pair alone (SGX544_LOAD_FORM=fmul) */
/* SGX544_LOAD_FORM's values: the scale as an fmul; and without the nop before the sample */
#define SGX544_LOAD_FORM_FMUL       "fmul"
#define SGX544_LOAD_FORM_FMUL_NONOP "fmul-nonop"
unsigned sgx544_load_program(unsigned w, unsigned h, uint32_t out[SGX544_LOAD_PROGRAM_WORDS]);
/* the iterated set that is the pixel's position (the compiler's gl_FragCoord set) */
#define SGX544_LOAD_POS_SET         13u
#define SGX544_LOAD_POS_COMPS       2u
/* the background's secondary: the target's four words into sa0-sa3 */
#define SGX544_LOAD_SA_BASE         0u
#define SGX544_BG_SECONDARY_WORDS_MAX SGX544_PIXEL_SECONDARY_WORDS(SGX544_TEX_WORDS_PER_SAMPLE)
/* the background's secondary program: DOUTU of the task at nop_w0, HALT */
unsigned sgx544_secondary(uint32_t nop_w0, uint32_t out[SGX544_SECONDARY_WORDS]);
/* an untextured primary program: DOUTU of the task at task_w0, HALT */
unsigned sgx544_primary_untextured(uint32_t task_w0, uint32_t out[SGX544_PRIMARY_WORDS]);
/* One iteration of a pixel task: comps F32 components of coordinate set
 * set (the vertex program's outputs from o4 on, in order) into the next
 * pa registers. */
struct sgx544_iter {
   uint8_t set;
   uint8_t comps;
};
/* The DOUTI word iterating comps (1-4) components of set (0-15) with no
 * sample, last for the program's last DOUTI; 0 if out of range */
uint32_t sgx544_douti_word(unsigned set, unsigned comps, bool last);
/* The MOVS handing the DOUTI whose word is primary data word `word` its word, without its
 * registers field (SGX544_PDS_DOUTI_REGS_MASK) */
uint32_t sgx544_douti_movs(unsigned word);
/* The primary program of a task that iterates n sets (1 to
 * SGX544_PRIMARY_ITER_DOUTIS_MAX) into pa0.., each after the last: DOUTU of the
 * task at task_w0, a DOUTI per set, HALT. Its words, 0 if out of range */
unsigned sgx544_primary_iterated(uint32_t task_w0, const struct sgx544_iter *it, unsigned n,
                                 uint32_t out[SGX544_PRIMARY_ITERATED_WORDS]);
/* One sample of a pixel task: the iterated set its coordinate comes from, a
 * projective read, and its texture's words (T0, T1, T2 (the base), T3: DOUTT's
 * order). */
struct sgx544_sample {
   uint8_t set;
   bool proj;
   bool cube; /* a cube map: the coordinate is a vec3 (DOUTI kind 3) */
   /* the sample returns F16 pairs (T3 b31 is set here), two pa registers; with iterate,
    * the one DOUTI also iterates set iter_set (iter_comps components, F16) into the
    * registers before the sample's (probable): one sample only in either case */
   bool f16, iterate;
   /* the sample returns F32 (four pa registers): the second of two beside a varying the first's
    * DOUTI iterates (pds_two_samples; set by the recorder for both) */
   bool f32;
   bool iter_f16; /* with iterate: the varying is F16 (mediump), else F32 and the sample returns F32 */
   uint8_t iter_set, iter_comps;
   uint32_t tex[SGX544_TEX_WORDS_PER_SAMPLE];
};
/* The sampling DOUTI's data word: the coordinate from set (0-15), last for
 * the program's last DOUTI; 0 if the set is out of range */
uint32_t sgx544_douti_sample_word(unsigned set, bool proj, bool last);
/* the same with the coordinate kind named (SGX544_DOUTS_KIND_VAL_*) */
uint32_t sgx544_douti_sample_word_kind(unsigned set, unsigned kind, bool last);
/* the combined DOUTI's data word: set iter_set (1-4 components, F16) iterated, the
 * sample's coordinate from set; 0 if out of range */
uint32_t sgx544_douti_iter_sample_word(unsigned iter_set, unsigned iter_comps, unsigned set);
/* the same, the iterated varying F16 (mediump, 0x2fc00901) or F32 (highp, 0x0fc00901) */
uint32_t sgx544_douti_iter_sample_word_prec(unsigned iter_set, unsigned iter_comps, unsigned set,
                                            bool f16);
/* T3 with the F16 return bit set */
uint32_t sgx544_tex_t3_f16(uint32_t t3);
/* The primary program of a task that samples n 2D textures (1 to
 * SGX544_PDS_SAMPLES_MAX), the texel of each landing in the next pa register,
 * and iterates nothing else: DOUTU of the task at task_w0, a DOUTI and a DOUTT
 * a sample, HALT. Its words, 0 if out of range; *data_words is the data's size
 * (the state word's b27-31 is a quarter of it, sgx544_pds_sized_word) */
unsigned sgx544_primary_sampled(uint32_t task_w0, const struct sgx544_sample *s, unsigned n,
                                uint32_t out[SGX544_PRIMARY_SAMPLED_WORDS_MAX],
                                unsigned *data_words);
/* The primary program of a task that iterates n F32 sets (1 to SGX544_MERGED_PLAIN_MAX) and then
 * one more beside a sample (s->iterate: set s->iter_set iterated F32, the coordinate from s->set,
 * the texel F32): sgx544_words.h, "a sample merged after plain iterations". The texel lands in the
 * four pa registers after every iteration's. Its words, 0 if out of range; *data_words the data's
 * size */
unsigned sgx544_primary_merged(uint32_t task_w0, const struct sgx544_iter *it, unsigned n,
                               const struct sgx544_sample *s,
                               uint32_t out[SGX544_PRIMARY_MERGED_WORDS_MAX],
                               unsigned *data_words);
/* a primary program's state word: the address and its data words over 4 */
uint32_t sgx544_pds_sized_word(uint32_t pds_va, unsigned data_words);
/* the state word of a primary of n_iters plain iterations (sgx544_primary_iterated) */
uint32_t sgx544_pds_iterated_word(uint32_t pds_va, unsigned n_iters);

/* ---- the TA stage's builders ---- */

/* a vertex-side DOUTU word 0 (h: the vertex USSE heap) */
uint32_t sgx544_vtx_doutu_w0(const struct sgx544_code_heap *h, uint32_t use_va, unsigned temps);
/* the TA state block of a draw whose object runs the pixel PDS words pds,
 * through viewport (sgx544_ta_viewport), dropping the cull winding
 * (SGX544_TA_BLOCK_MTE_CULL_VAL_*) */
void sgx544_ta_block(const uint32_t pds[SGX544_OBJ_PDS_WORDS],
                     const float viewport[SGX544_TA_BLOCK_VIEWPORT_WORDS], unsigned cull,
                     uint32_t out[SGX544_TA_BLOCK_WORDS]);
/* the viewport group from gallium's scale and translate (x, y, z) */
void sgx544_ta_viewport(const float scale[3], const float translate[3],
                        float out[SGX544_TA_BLOCK_VIEWPORT_WORDS]);
/* The state block's set sizes word (SGX544_TA_BLOCK_TSP_WORD) for n sets of
 * comps[k] components; false for a size with no code */
bool sgx544_ta_sets(const uint8_t *comps, unsigned n, uint32_t *tsp);
/* A draw's ISP state: its A and B words (the stencil fields of A apart), and with stencil
 * on its C words and references, face 0 the block's first group and face 1 the second,
 * which two_sided sends (sgxws_state's order) */
struct sgx544_isp {
   uint32_t ispa, ispb;
   bool stencil, two_sided;
   uint32_t ispc[2];
   uint8_t ref[2];
};
/* an occlusion query on a draw: isp's A and B words with the query's result word named, index vis - 1;
 * vis 0 is no query and leaves them */
void sgx544_isp_vis(struct sgx544_isp *isp, unsigned vis);
/* The block as the TA takes it: block (sgx544_ta_block's words) with isp's words and
 * groups (SGX544_TA_BLOCK_HDR_ISPC_FLAG and on); its length in words */
unsigned sgx544_ta_block_isp(const uint32_t block[SGX544_TA_BLOCK_WORDS],
                             const struct sgx544_isp *isp,
                             uint32_t out[SGX544_TA_BLOCK_WORDS_MAX]);
/* the PDS group's first word in a block of that header */
unsigned sgx544_ta_block_pds_word(uint32_t hdr);
/* the short block of a draw whose state but its programs is the last
 * draw's: the PDS group of the full block (sgx544_ta_block_isp's) alone */
void sgx544_ta_short_block(const uint32_t *block, uint32_t out[SGX544_TA_SHORT_BLOCK_WORDS]);
/* true when two full blocks (sgx544_ta_block_isp's, words long) differ only in their PDS
 * words */
bool sgx544_ta_block_same_state(const uint32_t *a, unsigned a_words, const uint32_t *b,
                                unsigned b_words);
/* phas.i; limm o0 to o<words - 1> with a block of words words (a full or a
 * short block); the state emit */
unsigned sgx544_ta_state_task(const uint32_t *block, unsigned words,
                              uint32_t out[SGX544_TA_STATE_TASK_WORDS]);
/* phas.i; the move; the state emit */
unsigned sgx544_ta_terminate_task(uint32_t out[SGX544_TA_TERM_TASK_WORDS]);
/* phas.i [end]; nop [end] */
unsigned sgx544_ta_empty_task(uint32_t out[SGX544_TA_EMPTY_TASK_WORDS]);
/* phas.i; the compiled body (n instructions, writing o0 to o<n_out - 1>);
 * limm 0 into the rest of the SGX544_TA_VERTEX_OUT_REGS outputs; the vertex
 * emit; 0 if it doesn't fit max words */
unsigned sgx544_vertex_task(const uint64_t *body, unsigned n, unsigned n_out, uint32_t *out,
                            unsigned max);
/* The visible-bit objects' vertex task (SGX544_VISIBLE_POS_DWORDS): the position moved from
 * pa0-pa3 to o0-o3, wrapped as sgx544_vertex_task; its words, 0 if it doesn't assemble */
#define SGX544_VISIBLE_VTASK_WORDS  (2u * (SGX544_TA_VERTEX_OUT_REGS + 2u))
unsigned sgx544_visible_vertex_task(uint32_t out[SGX544_VISIBLE_VTASK_WORDS]);
/* the working frame's two-DOUTA program */
unsigned sgx544_ta_wk_pds(uint32_t douta0, uint32_t douta1, uint32_t task_w0,
                          uint32_t out[SGX544_TA_WK_PDS_WORDS]);
/* a draw's pixel secondary: n DOUTAs writing vals to sa<first_reg>.., then the nop task at
 * nop_w0, HALT; the words, 0 if n is 0 or past SGX544_SECONDARY_SA_MAX */
unsigned sgx544_pixel_secondary(const uint32_t *vals, unsigned first_reg, unsigned n,
                                uint32_t nop_w0, uint32_t *out);
/* the same with each value's own sa register, regs[k] (sparse: a dependent read's state words
 * and a spilling program's scratch base) */
unsigned sgx544_pixel_secondary_regs(const uint32_t *vals, const uint8_t *regs, unsigned n,
                                     uint32_t nop_w0, uint32_t *out);
/* DOUTU of row 0 (word 1 0), HALT */
unsigned sgx544_ta_doutu_pds(uint32_t task_w0, uint32_t out[SGX544_TA_DOUTU_PDS_WORDS]);
/* the vertex program fetching n streams into the task at task_w0; its data
 * rows in *rows; 0 if the streams don't fit */
unsigned sgx544_vertex_pds(const struct sgx544_vertex_stream *s, unsigned n, uint32_t task_w0,
                           uint32_t out[SGX544_VERTEX_PDS_WORDS_MAX], unsigned *rows);
/* a VDM state entry for the program at pds_va */
void sgx544_vdm_state(unsigned type, uint32_t pds_va, unsigned data_dwords, uint32_t raw,
                      unsigned index, unsigned size, uint32_t out[SGX544_VDM_ENTRY_WORDS]);
/* the draw entry: n_idx 16-bit indices at idx_va, the vertex program at
 * vpds_va with rows data rows, in_dwords a vertex, out_dwords the vertex
 * program's outputs as sets (0: o0-o7 in the color form); the output field
 * and the vertices per task follow from them */
void sgx544_vdm_draw(unsigned n_idx, uint32_t idx_va, uint32_t vpds_va, unsigned rows,
                     unsigned in_dwords, unsigned out_dwords,
                     uint32_t out[SGX544_VDM_DRAW_WORDS]);
/* the same for a primitive's list (SGX544_VDM_DRAW_PRIM_VAL_*: triangles, lines, points) */
void sgx544_vdm_draw_prim(unsigned prim, unsigned n_idx, uint32_t idx_va, uint32_t vpds_va,
                          unsigned rows, unsigned in_dwords, unsigned out_dwords,
                          uint32_t out[SGX544_VDM_DRAW_WORDS]);
/* the terminate frame naming the three fixed programs */
void sgx544_ta_terminate_frame(uint32_t empty_va, uint32_t update_va, uint32_t terminate_va,
                               uint32_t out[SGX544_TA_TERM_FRAME_WORDS]);

/* ---- a frame ---- */

/* Where each of the frame's buffers sits (device addresses). */
struct sgx544_frame_layout {
   uint32_t bg_block, region_headers, streams, object;
   uint32_t pds_secondary, pds_primary, pds_event;
   uint32_t use_nop, use_pixel, use_eot, use_eor;
   /* the end task and the second store task (the pixel event's render forms, the secondary's
    * end form); 0 when not used */
   uint32_t use_end, use_store2;
   uint32_t target;
   /* the TA stage's fixed programs: PDS (vertex heap) and code */
   uint32_t pds_ta_terminate, pds_ta_update, pds_ta_empty;
   uint32_t use_ta_terminate, use_ta_empty;
   uint32_t stream; /* the TA stage's VDM stream */
};

/* One draw of the TA stage: what the caller places, then what
 * sgx544_frame_ta() writes for it. */
struct sgx544_ta_draw {
   /* the caller's */
   struct sgx544_vertex_stream streams[SGX544_TA_STREAMS_MAX];
   unsigned n_streams;
   uint32_t idx_va;      /* 16-bit indices */
   unsigned n_idx;       /* a triangle, line or point list's */
   unsigned prim;        /* SGX544_VDM_DRAW_PRIM_VAL_* */
   uint32_t use_vertex;  /* sgx544_vertex_task()'s code */
   unsigned vs_temps;
   unsigned vs_out;      /* its output dwords as sets, 0 for the color form */
   uint32_t use_state;   /* sgx544_ta_state_task()'s code */
   uint32_t pds_state, pds_vertex; /* where its PDS programs go */
   /* its state block's words: SGX544_TA_BLOCK_WORDS or more (sgx544_ta_block_isp), or the
    * short block (SGX544_TA_SHORT_BLOCK_WORDS) of a draw whose other state is the last
    * draw's */
   unsigned block_words;

   /* sgx544_frame_ta()'s */
   uint32_t state_pds[SGX544_TA_DOUTU_PDS_WORDS];
   uint32_t vertex_pds[SGX544_VERTEX_PDS_WORDS_MAX];
   unsigned n_vertex_pds;
};

/* The inputs of a frame's region array (sgx544_frame_3d), and of its tile streams
 * (sgx544_frame_clear_objects): a frame whose inputs are the last one's reuses its words. */
struct sgx544_rgn_key {
   bool valid;
   unsigned split, tiles_x, tiles_y; /* the tiling follows from them */
   uint32_t stream_off;       /* the streams' address less the request base (a move is
                               * added to the kept entries' offsets) */
   bool ta;                   /* a TA stage's (its first and last marks cleared) */
   unsigned walked_tiles;     /* sgx544_region_keep's count for it */
};

struct sgx544_streams_key {
   bool valid;
   unsigned n_streams;
   uint32_t isp_off; /* the object's ISP words' address less the request base (a move
                      * rewrites each stream's words) */
};

struct sgx544_frame {
   /* the caller's */
   unsigned width, height;
   unsigned samples; /* a pixel: 4, or 1 (0 too) */
   /* the caller's: the device's cores (sgxws_device_info.num_cores; 0, not
    * reported, for SGX544_TA_CORES_DEFAULT) */
   unsigned dev_cores;
   /* the region arrays (sgx544_region_cores), core k's at region_headers +
    * k * the stride; set by sgx544_frame_3d() */
   unsigned region_cores;
   uint32_t clear_argb;
   /* the render keeps the target's color: the background loads it (sgx544_load_program),
    * sampling load_tex (T0-T3: the target's memory, nearest, clamped) instead of clearing */
   bool load;
   uint32_t load_tex[SGX544_TEX_WORDS_PER_SAMPLE];
   /* the target's color is the driver's own and nothing reads it (sgxws_target.no_color):
    * the end-of-tile task writes nothing (the empty write rectangle, SGX_DEPTH_ONLY=2) */
   bool no_color;
   /* the clear's depth, when clear_depth_write: the render's background
    * depth (else 1.0, the far plane) */
   float clear_depth;
   bool clear_depth_write;
   struct sgx544_code_heap code;
   struct sgx544_frame_layout va;
   /* the TA stage's: the vertex code heap, and the draws (n_draws of them, the
    * caller's array) */
   struct sgx544_code_heap vcode;
   struct sgx544_ta_draw *draws;
   unsigned n_draws;
   /* run the TA pass (the terminate frame alone) with no draws too */
   bool ta_pass;
   /* the pixel-event program's form (SGX544_PE_FORM_VAL_*), and the secondary's USSE task:
    * the end task (va.use_end) when sec_end, else fa440700; nop [end] (va.use_nop) */
   unsigned pe_form;
   bool sec_end;
   /* a partial render: the tiles it walks (sgx544_region_keep), NULL for all; walked_tiles
    * the count, set by sgx544_frame_3d() */
   const uint32_t *keep;
   unsigned keep_row_tiles;
   unsigned walked_tiles;
   /* SGX_DEBUG=hosttime: time_region set, sgx544_frame_3d() adds its region array's ns */
   bool time_region;
   uint64_t ns_region;
   /* SGX_DEBUG=norgncache, nostreamcache: off, the region array and the tile streams are
    * built afresh every frame; on, a frame like the last one keeps them (rgn_kept, streams_kept) */
   bool reuse_region, reuse_streams;
   /* a probed render (SGX544_PROBE_FROM): bits set and cleared in the background's pixel control
    * word, and the end-of-tile task's temporaries (0: SGX544_EOT_TEMPS) */
   uint32_t probe_pctl_or, probe_pctl_clear;
   unsigned probe_eot_temps;

   /* what the stages write, for the caller to put at va */
   uint32_t bg[SGX544_BG_WORDS];
   struct sgx544_tiling tiling;
   uint32_t rgn[SGX544_RGN_WORDS_MAX];
   uint32_t streams[SGX544_RGN_ENTRIES_MAX * SGX544_STREAM_STRIDE_WORDS];
   /* what rgn and streams hold, kept from frame to frame (the caller's reset leaves them):
    * the inputs they were built from, valid when they hold the whole build */
   struct sgx544_rgn_key rgn_kept;
   struct sgx544_streams_key streams_kept;
   unsigned n_streams;
   uint32_t object[SGX544_OBJ_WORDS];
   uint32_t secondary[SGX544_BG_SECONDARY_WORDS_MAX]; /* n_secondary words of it */
   unsigned n_secondary;
   /* the clear's untextured primary or the load's iterating one (one DOUTI: its first
    * SGX544_PRIMARY_WORDS hold it, the words written) */
   uint32_t primary[SGX544_PRIMARY_ITERATED_WORDS];
   uint32_t pixel_event[SGX544_PE_WORDS];
   uint32_t nop[SGX544_NOP_TASK_WORDS];
   uint32_t pixel[SGX544_LOAD_PROGRAM_WORDS > SGX544_CLEAR_PROGRAM_WORDS ? SGX544_LOAD_PROGRAM_WORDS
                                                                     : SGX544_CLEAR_PROGRAM_WORDS];
   uint32_t eot[SGX544_EOT_TASK_WORDS];
   uint32_t eor[SGX544_EOR_TASK_WORDS];
   /* the TA stage's fixed PDS programs */
   uint32_t ta_terminate[SGX544_TA_WK_PDS_WORDS];
   uint32_t ta_update[SGX544_TA_WK_PDS_WORDS];
   uint32_t ta_empty[SGX544_TA_DOUTU_PDS_WORDS];
   /* the TA stage's VDM stream, put at va.stream: the caller's room of
    * vdm_words_max words (SGX544_TA_STREAM_WORDS(n_draws) at least), n_vdm
    * written; and the kicks into it */
   uint32_t *vdm;
   unsigned vdm_words_max;
   unsigned n_vdm;
   uint32_t kicks[SGX544_TA_KICKS_MAX];
   unsigned n_kicks;
   struct sgxws_sgx544_job job;
};

/* The TA stage: each draw's PDS programs and VDM stream, the fixed PDS
 * programs, and the kicks (none without draws). Before sgx544_frame_3d(),
 * which puts the kicks in the job. 0 or -errno. */
int sgx544_frame_ta(struct sgx544_frame *f);

/* The 3D stage: the background, the region array (with a TA stage, without
 * the 3D-only render's marks, which the TA writes), the pixel event and
 * the end-of-tile and end-of-render tasks, and the job. 0 or -errno. */
int sgx544_frame_3d(struct sgx544_frame *f);

/* The clear's objects for a 3D-only render (no TA pass): one triangle over
 * the target and a stream per tile naming it, as the tablet's 3D-only
 * render runs them. With a TA pass the TA writes these. 0 or -errno. */
int sgx544_frame_clear_objects(struct sgx544_frame *f);

#endif
