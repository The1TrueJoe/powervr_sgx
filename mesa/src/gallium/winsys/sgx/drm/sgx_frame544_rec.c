/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * The SGX544's frames in the winsys (sgx_frame544.h): what sgx_frame.c's
 * entry points record on this core, and the frame the flush builds from
 * it. A frame is the clear's color and any number of triangle-list draws
 * of compiled USSE2 programs, all in one draw kick's VDM stream. Each draw
 * places its vertices, indices and PDS programs in the frame rings as it is
 * recorded; the flush places the frame's own words and the stream, runs the
 * builders and puts their words there; the backend's kick sends the job
 * (sgx_powervr_sgx.c).
 *
 * A draw is recorded only once the frame rings have room for it and for
 * everything the flush still places (s544_room): the rings grow (sgx_frame.c,
 * growing rings) up to their cap. A frame past that is split, loudly: the
 * draws so far are rendered, and the rest start a render whose background
 * loads the target's color (depth is not kept across the split yet). No draw
 * is dropped without an error saying so.
 *
 * What it doesn't do yet (each logged when met): a frame's background is
 * the clear or, with none, a load of the target's pixels (a masked clear
 * clears every channel); twiddled, 4x and non-BGRA8888
 * targets, fragment programs of more than four varying sets, and anything
 * but triangle lists are not drawn; face culling is not applied (both faces
 * are drawn). Depth is tested within the render only: the tile's depth starts
 * at the frame's depth clear (else 1.0) and is never stored or loaded. The
 * stencil too: a stencil clear is a draw (sgx544_clear_stencil), and a render
 * that does not clear it starts from a stencil no probe has read. A
 * vertex program maps its position to window pixels itself
 * (sgx_compile_options viewport): the TA takes it so.
 */
#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "util/log.h"
#include "util/macros.h"
#include "util/u_math.h"

#include "sgx_fprint.h"
#include "sgx_frame.h"
#include "sgx_tskip.h"

/* the frame rings, as sgx_frame.c names them for sgxws_frame_alloc */
#define ALIGN_PDS   64u /* as sgxws_pds_pix_alloc */
#define ALIGN_BLOCK 64u /* the streams' 64-byte slots */
#define ALIGN_DMA   32u /* a DMA source */
/* a frame's draw arrays: room for this many at first, doubled when full */
#define S544_DRAWS_FIRST_CAP 64u
/* the draw's varying words to stderr (a probe tool, SGX_VARY_DUMP set) */
#define SGX544_VARY_DUMP_ENV "SGX_VARY_DUMP"

/* SGX_FS_PCTL_OR=0x... (a probe tool): bits ORed into every fragment program's pixel control
 * word, e.g. b22/b24 (0x01400000) or b25 on a one-DOUTI program (sgx2-spilling.md, "Tenth
 * round"), to try a window's bits before they go in the table (sgx_frame544.c) */
#define SGX544_PCTL_OR_ENV    "SGX_FS_PCTL_OR"
/* SGX_FS_PCTL_B25=auto|to28|on|off (an A/B knob): b25 of a task with two or more DOUTIs as the
 * table has it (auto: to a window of 8, SGX544_PCTL_B25_WINDOW_REGS_MAX), to 28 (to28, as
 * before the jg2 A/B), always (on, as before the bigwin A/B) or never (off) */
#define SGX544_PCTL_B25_ENV   "SGX_FS_PCTL_B25"
/* SGX_FS_PCTL_CLEAR=0x... (a probe tool): bits cleared from it first, e.g. b25 (0x02000000)
 * on a two-DOUTI program past 28, where the table's b25 is a guess */
#define SGX544_PCTL_CLEAR_ENV "SGX_FS_PCTL_CLEAR"
/* SGX_FS_DOUTU_TEMPS_EXTRA=N and SGX_FS_WINDOW_EXTRA=N (probes): the DOUTU word's temporaries
 * count, or the pctl window, gets N registers more than the program needs, to show which of
 * the two the hardware allocates by */
#define SGX544_DOUTU_TEMPS_EXTRA_ENV "SGX_FS_DOUTU_TEMPS_EXTRA"
#define SGX544_WINDOW_EXTRA_ENV      "SGX_FS_WINDOW_EXTRA"
/* SGX_FS_TEMPS_EXTRA (read by the gallium driver, sgx_program_usse2.c): a probe that pads the
 * compiler's count; set, the window is not stepped over 32 and 64 either (below) */
#define SGX544_TEMPS_EXTRA_ENV       "SGX_FS_TEMPS_EXTRA"
/*
 * A pixel window that is a multiple of 32 registers runs about 1.65 times as long as its
 * neighbors (32, 64 and 96: sgx544-timing.md "The window", C 2026-12-26), while 36 runs as
 * fast as 8 and 68 as fast as 60. So a window of 32 or 64 is declared one four larger: 36 and
 * 68, the same pctl row's bits (sgx544_pctl_window_rows: 29-36 and 57-68), only the window
 * field one more. 96 is the field's top and stays. 48, the last full-speed window, is no
 * multiple of 32, so no window crosses from full speed to the slow step this way. The
 * compiler counts the same (sgx2_compile.c, s2_window_of).
 * SGX_FS_WINDOW_BANK_PAD=0 (an A/B knob): the window as the program needs it, as before. The
 * probes' SGX_FS_WINDOW_EXTRA and SGX_FS_TEMPS_EXTRA turn it off too, so their windows stay
 * exact.
 */
#define SGX544_WINDOW_BANK_PAD_ENV        "SGX_FS_WINDOW_BANK_PAD"
#define SGX544_WINDOW_BANK_REGS           32u
#define SGX544_WINDOW_BANK_PAD_REGS       4u  /* one window unit */
#define SGX544_WINDOW_BANK_PAD_MAX_REGS   64u /* the last multiple of 32 below the field's top */
/* SGX_FS_PCTL_B25's settings */
enum s544_pctl_b25_mode {
   S544_PCTL_B25_MODE_TABLE,  /* auto, unset or any other value */
   S544_PCTL_B25_MODE_TO28,   /* to28 */
   S544_PCTL_B25_MODE_ALWAYS, /* on */
   S544_PCTL_B25_MODE_NEVER,  /* off */
};

/* sgxws_target.pbe_format of a BGRA8888 target (sgx_resource_target): the
 * one the SGX544's frames store, the programs' word as it is
 * (SGX544_EOT_R0_CHAN_VAL_TARGET) */
#define S544_PBE_FORMAT_VAL_BGRA8888 0u

/* Code made per frame contents (the clear's color, the target, a state
 * block): kept by its key, the oldest freed when the cache is full. */
#define CODE_CACHE        32u
#define CODE_KEY_WORDS    SGX544_TA_BLOCK_WORDS_MAX
/* the load's pixel task, by the render's size: a key of its own length (the clear's is 1
 * word, the end-of-tile task's 4) */
#define CODE_KEY_LOAD       0x10adu
#define CODE_KEY_LOAD_WORDS 3u
/* SGX_NO_LOAD=1: a render that doesn't clear starts from color 0 (the old background) */
#define SGX544_NO_LOAD_ENV   "SGX_NO_LOAD"
/* SGX_DEPTH_ONLY: a framebuffer with a depth buffer alone (a shadow map) renders into the
 * driver's own color buffer (sgxws_target.no_color), which nothing reads.  0: as before,
 * the background loads its color and the end-of-tile task stores it; 1: the
 * background clears it (no load); 2: the end-of-tile task writes nothing either (the empty
 * write rectangle, r4 1 and r5 0; the default, on the tablet: glmark2 shadow 38 to 55 FPS) */
#define SGX544_DEPTH_ONLY_ENV          "SGX_DEPTH_ONLY"
#define SGX544_DEPTH_ONLY_OFF          0u
#define SGX544_DEPTH_ONLY_NO_LOAD      1u
#define SGX544_DEPTH_ONLY_NO_STORE     2u
#define SGX544_DEPTH_ONLY_DEFAULT      SGX544_DEPTH_ONLY_NO_STORE
/* SGX_LOAD_LOG=1: each render says whether its background loads or clears */
#define SGX544_LOAD_LOG_ENV  "SGX_LOAD_LOG"
/* SGX_REGION_KEEP=1: a render walks only the tiles its draws and its target's damage reach
 * (sgx544_region_keep); else all of them.  Off by default: after a TA pass the 3D still loads
 * and stores the tiles marked outside, so the marks save nothing as used (a capture of the
 * original driver's partial render is pending) */
#define SGX544_REGION_KEEP_ENV "SGX_REGION_KEEP"
/* SGX544_DRAW_ISPA=<hex>: a debug override of every draw's ISP A word */
#define SGX544_DRAW_ISPA_ENV "SGX544_DRAW_ISPA"
/* SGX544_DRAW_ISPB=<hex>: a debug override of every draw's ISP B word */
#define SGX544_DRAW_ISPB_ENV "SGX544_DRAW_ISPB"
/* Probe tools for a line or point draw (sgx544-a31.md "Points and lines"):
 * SGX544_DRAW_OBJTYPE=<n> its ISP A object type, SGX544_DRAW_VDM_PRIM=<n> its VDM primitive,
 * SGX544_DRAW_OUTSEL_PSIZE=<hex> the output select bits that say the point size follows */
#define SGX544_DRAW_OBJTYPE_ENV      "SGX544_DRAW_OBJTYPE"
#define SGX544_DRAW_VDM_PRIM_ENV     "SGX544_DRAW_VDM_PRIM"
#define SGX544_DRAW_OUTSEL_PSIZE_ENV "SGX544_DRAW_OUTSEL_PSIZE"
#define SGX544_DRAW_BLOCK_ENV        "SGX544_DRAW_BLOCK"
/* SGX544_PE_FORM=<0-3>: the render's pixel-event program form (SGX544_PE_FORM_VAL_*: 0 the
 * transfer's, 3 the stock render's; by default SGX544_PE_FORM_VAL_RENDER) */
#define SGX544_PE_FORM_ENV   "SGX544_PE_FORM"
/* SGX544_SEC_END=1: every secondary's USSE task is the end task (phas.i #0, #0 [end wait=7]),
 * as the stock driver's; 0, fa440700; nop [end] */
#define SGX544_SEC_END_ENV   "SGX544_SEC_END"

/*
 * Probe tools for several color targets (sgx544-a31.md "Several color targets"), on the renders
 * from the SGX544_PROBE_FROM'th (counting from 0) on; unset, no render is probed:
 *   SGX544_PROBE_COUNT=<n>      that many renders probed (default 1)
 *   SGX544_PROBE_PIXEL=<file>   a render that clears runs this pixel task (sgx544_probe_task)
 *                               on every pixel in place of the clear's
 *   SGX544_PROBE_EOT=<file>     the end-of-tile task; RT2 in it is the target of the render
 *                               before this one
 *   SGX544_PROBE_EOT_TEMPS=<n>  its temporaries (default SGX544_EOT_TEMPS)
 *   SGX544_PROBE_PCTL_OR, SGX544_PROBE_PCTL_CLEAR=<hex>  bits set and cleared in the
 *                               background's pixel control word
 * Each probed render logs its target, RT2 and the tasks' words.
 */
#define SGX544_PROBE_FROM_ENV       "SGX544_PROBE_FROM"
#define SGX544_PROBE_COUNT_ENV      "SGX544_PROBE_COUNT"
#define SGX544_PROBE_COUNT_DEFAULT  1u
#define SGX544_PROBE_PIXEL_ENV      "SGX544_PROBE_PIXEL"
#define SGX544_PROBE_EOT_ENV        "SGX544_PROBE_EOT"
#define SGX544_PROBE_EOT_TEMPS_ENV  "SGX544_PROBE_EOT_TEMPS"
#define SGX544_PROBE_PCTL_OR_ENV    "SGX544_PROBE_PCTL_OR"
#define SGX544_PROBE_PCTL_CLEAR_ENV "SGX544_PROBE_PCTL_CLEAR"
/* SGX544_PROBE_DISCARD_PASS=<n>: every draw of a discarding program (its kill's two-phase form) in
 * ISP pass type n, for a hand-written program in its place (SGX_FS_WORDS) that writes depth */
#define SGX544_PROBE_DISCARD_PASS_ENV "SGX544_PROBE_DISCARD_PASS"
/* a probe task's cache key: its own first word, then the names it was built with */
#define CODE_KEY_PROBE_PIXEL        0x9e0b0001u
#define CODE_KEY_PROBE_EOT          0x9e0b0002u
#define CODE_KEY_PROBE_WORDS        (5u + SGX544_PROBE_PREV_TARGETS - 1u)

/* The debug and probe knobs a draw or a frame reads (the *_ENV variables above), read once when
 * the context's SGX544 state is made (sgxws_544_init): a getenv walks the whole environment,
 * and a draw read a dozen of them */
struct s544_knobs {
   uint32_t pctl_or, pctl_clear;   /* SGX_FS_PCTL_OR, SGX_FS_PCTL_CLEAR (0: unset) */
   enum s544_pctl_b25_mode pctl_b25;
   unsigned doutu_temps_extra;     /* SGX_FS_DOUTU_TEMPS_EXTRA (0: unset) */
   bool window_extra_set;          /* SGX_FS_WINDOW_EXTRA set, and its value */
   unsigned window_extra;
   bool window_bank_pad;           /* windows of 32 and 64 declared 36 and 68 (SGX_FS_WINDOW_BANK_PAD) */
   bool vary_dump;                 /* SGX_VARY_DUMP set */
   bool no_load;                   /* SGX_NO_LOAD set */
   unsigned depth_only;            /* SGX_DEPTH_ONLY's value (SGX544_DEPTH_ONLY_*) */
   bool load_log;                  /* SGX_LOAD_LOG set */
   bool region_keep;               /* SGX_REGION_KEEP set */
   bool ispa_set, ispb_set;        /* SGX544_DRAW_ISPA, SGX544_DRAW_ISPB set, and their values */
   uint32_t ispa, ispb;
   /* SGX544_DRAW_OBJTYPE, SGX544_DRAW_VDM_PRIM, SGX544_DRAW_OUTSEL_PSIZE set, and their values */
   bool objtype_set, vdm_prim_set, outsel_psize_set;
   uint32_t objtype, vdm_prim, outsel_psize;
   const char *draw_block;         /* SGX544_DRAW_BLOCK's text, parsed by each line or point draw */
   bool probe_set;                 /* SGX544_PROBE_FROM set, and the probe knobs */
   unsigned probe_from, probe_count;
   const char *probe_pixel, *probe_eot;
   unsigned probe_eot_temps;
   uint32_t probe_pctl_or, probe_pctl_clear;
   bool probe_discard_pass_set;
   uint32_t probe_discard_pass;
};

/* an env knob's hex value, and whether it is set */
static bool
s544_env_hex_read(const char *name, uint32_t *v)
{
   const char *e = getenv(name);

   *v = e ? (uint32_t)strtoul(e, NULL, 16) : 0;
   return e != NULL;
}

static void
s544_knobs_read(struct s544_knobs *k)
{
   const char *e = getenv(SGX544_PCTL_OR_ENV);

   k->pctl_or = e ? (uint32_t)strtoul(e, NULL, 0) : 0;
   e = getenv(SGX544_PCTL_CLEAR_ENV);
   k->pctl_clear = e ? (uint32_t)strtoul(e, NULL, 0) : 0;
   e = getenv(SGX544_PCTL_B25_ENV);
   k->pctl_b25 = e && !strcmp(e, "on")     ? S544_PCTL_B25_MODE_ALWAYS
                 : e && !strcmp(e, "off")  ? S544_PCTL_B25_MODE_NEVER
                 : e && !strcmp(e, "to28") ? S544_PCTL_B25_MODE_TO28
                                           : S544_PCTL_B25_MODE_TABLE;
   e = getenv(SGX544_DOUTU_TEMPS_EXTRA_ENV);
   k->doutu_temps_extra = e ? (unsigned)atoi(e) : 0;
   e = getenv(SGX544_WINDOW_EXTRA_ENV);
   k->window_extra_set = e != NULL;
   k->window_extra = e ? (unsigned)atoi(e) : 0;
   e = getenv(SGX544_WINDOW_BANK_PAD_ENV);
   k->window_bank_pad = !(e && !strcmp(e, "0")) && !k->window_extra_set &&
                        !getenv(SGX544_TEMPS_EXTRA_ENV);
   k->vary_dump = getenv(SGX544_VARY_DUMP_ENV) != NULL;
   k->no_load = getenv(SGX544_NO_LOAD_ENV) != NULL;
   e = getenv(SGX544_DEPTH_ONLY_ENV);
   k->depth_only = e ? (unsigned)atoi(e) : SGX544_DEPTH_ONLY_DEFAULT;
   k->load_log = getenv(SGX544_LOAD_LOG_ENV) != NULL;
   k->region_keep = getenv(SGX544_REGION_KEEP_ENV) != NULL;
   k->ispa_set = s544_env_hex_read(SGX544_DRAW_ISPA_ENV, &k->ispa);
   k->ispb_set = s544_env_hex_read(SGX544_DRAW_ISPB_ENV, &k->ispb);
   k->objtype_set = s544_env_hex_read(SGX544_DRAW_OBJTYPE_ENV, &k->objtype);
   k->vdm_prim_set = s544_env_hex_read(SGX544_DRAW_VDM_PRIM_ENV, &k->vdm_prim);
   k->outsel_psize_set = s544_env_hex_read(SGX544_DRAW_OUTSEL_PSIZE_ENV, &k->outsel_psize);
   k->draw_block = getenv(SGX544_DRAW_BLOCK_ENV);
   e = getenv(SGX544_PROBE_FROM_ENV);
   k->probe_set = e != NULL;
   k->probe_from = e ? (unsigned)atoi(e) : 0;
   e = getenv(SGX544_PROBE_COUNT_ENV);
   k->probe_count = e ? (unsigned)atoi(e) : SGX544_PROBE_COUNT_DEFAULT;
   k->probe_pixel = getenv(SGX544_PROBE_PIXEL_ENV);
   k->probe_eot = getenv(SGX544_PROBE_EOT_ENV);
   e = getenv(SGX544_PROBE_EOT_TEMPS_ENV);
   k->probe_eot_temps = e ? (unsigned)atoi(e) : 0;
   s544_env_hex_read(SGX544_PROBE_PCTL_OR_ENV, &k->probe_pctl_or);
   s544_env_hex_read(SGX544_PROBE_PCTL_CLEAR_ENV, &k->probe_pctl_clear);
   k->probe_discard_pass_set = s544_env_hex_read(SGX544_PROBE_DISCARD_PASS_ENV,
                                                 &k->probe_discard_pass);
}

/* the temporaries a pixel task's window is sized for: the program's, with SGX_FS_WINDOW_EXTRA
 * more (never past the window the field reaches), or one four more where the window would be
 * 32 or 64 (SGX544_WINDOW_BANK_PAD_ENV) */
static unsigned
s544_window_temps(const struct s544_knobs *k, unsigned fs_temps, unsigned pa_regs)
{
   const unsigned room = SGX544_PCTL_WINDOW_UNITS_MAX * SGX544_PCTL_WINDOW_REGS_PER_UNIT;
   const unsigned used = fs_temps + MAX2(pa_regs, SGX544_PIXEL_TASK_PA_REGS);

   if (k->window_extra_set)
      return fs_temps + MIN2(k->window_extra, room > used ? room - used : 0);
   const unsigned window = ALIGN_POT(used, SGX544_PCTL_WINDOW_REGS_PER_UNIT);

   if (k->window_bank_pad && window % SGX544_WINDOW_BANK_REGS == 0 &&
       window <= SGX544_WINDOW_BANK_PAD_MAX_REGS)
      return fs_temps + (window - used) + SGX544_WINDOW_BANK_PAD_REGS;
   return fs_temps;
}

/* SGX_FS_PCTL_B25 on the pixel control word of a task of n_iters DOUTIs */
static uint32_t
s544_pctl_b25(const struct s544_knobs *k, uint32_t pctl, unsigned n_iters)
{
   if (n_iters < 2)
      return pctl;
   switch (k->pctl_b25) {
   case S544_PCTL_B25_MODE_ALWAYS:
      return pctl | SGX544_PCTL_B25_FLAG;
   case S544_PCTL_B25_MODE_NEVER:
      return pctl & ~SGX544_PCTL_B25_FLAG;
   case S544_PCTL_B25_MODE_TO28:
      return FIELD_GET(SGX544_PCTL_WINDOW_MASK, pctl) * SGX544_PCTL_WINDOW_REGS_PER_UNIT <=
                   SGX544_PCTL_TWO_ITERS_WINDOW_REGS
                ? pctl | SGX544_PCTL_B25_FLAG
                : pctl;
   default:
      return pctl;
   }
}
/* the second store task's key (the end-of-tile task's is 4 words) */
#define CODE_KEY_STORE2       0x5702u
#define CODE_KEY_STORE2_WORDS 5u
/* the depth-only target's end-of-tile task (the empty write rectangle): its own key */
#define CODE_KEY_EOT_NO_COLOR 0x5703u
/* the end-of-tile task's: its target's address (no CODE_KEY_*), size and stride, and the samples */
#define CODE_KEY_EOT_WORDS    5u
/* the end-of-tile task of several targets (sgxws_target.also_va): this, the size, then each target's
 * address and stride */
#define CODE_KEY_EOT_TARGETS       0x5704u
#define CODE_KEY_EOT_TARGETS_WORDS (3u + 2u * (1u + SGXWS_TARGETS_ALSO_MAX))
static_assert(CODE_KEY_EOT_TARGETS_WORDS <= CODE_KEY_WORDS, "an end-of-tile task's key of several targets fits");
/* the four dwords of a vertex stream's vec4 attribute */
#define S544_ATTR_DWORDS 4u
/* a list's vertices a primitive */
#define S544_TRIANGLE_VERTICES 3u
#define S544_LINE_VERTICES     2u
#define S544_POINT_VERTICES    1u
/* s544_visible: the times its two objects are recorded when they split the frame */
#define S544_VISIBLE_TRIES 2u
/*
 * The fetch buffer (a draw's DMAs from the vertex buffers, sgxws_draw.fetch): what an
 * attribute of n < 4 components leaves out of its vec4, at n x 16 bytes (each 16-byte
 * aligned): 0 0 1, 0 1, 1; then 0 to SGXWS_MAX_INDICES as 16-bit indices, the in-order
 * draw's
 */
#define S544_FETCH_DEFAULTS_BYTES   64u
#define S544_FETCH_DEFAULT_STEP_BYTES 16u
#define S544_FETCH_IDENT_OFFSET     S544_FETCH_DEFAULTS_BYTES
#define S544_FETCH_IDENT_COUNT      (SGXWS_MAX_INDICES + 1u)
#define S544_FETCH_BO_BYTES \
   (S544_FETCH_IDENT_OFFSET + S544_FETCH_IDENT_COUNT * SGX544_INDEX_BYTES)
#define S544_FETCH_BO_ALIGN_BYTES   4096u
#define S544_F32_ONE_BITS           0x3f800000u

struct code_entry {
   uint32_t key[CODE_KEY_WORDS];
   unsigned n_key;
   bool vertex;
   uint32_t va;
   unsigned age;
};

struct s544_draw {
   uint32_t use_vertex, use_fs;
   unsigned vs_temps, fs_temps;
   uint32_t verts_va, stride;
   unsigned attrs; /* vec4 attributes a vertex, in registers 4k to 4k + 3 */
   /* the vertex DMAs: attribute k's vec4 from the copied vertices (verts_va), or a draw's
    * fetches and their defaults (sgxws_draw.fetch), whose addresses are known when recorded */
   struct sgx544_vertex_stream streams[SGX544_TA_STREAMS_MAX];
   unsigned n_streams;
   bool fetched;
   unsigned vs_out; /* the vertex program's output dwords */
   struct sgx544_iter iters[SGXWS_544_ITERS_MAX]; /* the fragment program's */
   struct sgx544_sample samples[SGX544_PDS_SAMPLES_MAX]; /* or its samples, no iterations */
   unsigned n_samples;
   unsigned sample_regs; /* the pa registers of all their texels */
   unsigned pa_used; /* the program's pa registers when more than its iterations fill */
   uint32_t sa[SGX544_SECONDARY_SA_MAX]; /* the pixel secondary's sa values */
   uint8_t sa_reg[SGX544_SECONDARY_SA_MAX]; /* and the sa register of each */
   unsigned n_sa;
   unsigned n_iters;
   uint8_t set_comps[SGXWS_544_ITERS_MAX]; /* the vertex program's sets */
   unsigned n_sets;
   uint32_t idx_va;
   unsigned n_idx;
   unsigned prim; /* its list's primitive: SGX544_VDM_DRAW_PRIM_VAL_* */
   /* a point draw's vertex program hands the TA the point size, its last output dword (the
    * output select's PSIZE bits, s544_outsel) */
   bool psize;
   /* the draw's TA state: the ISP A word (its depth test), the cull, the
    * viewport group */
   struct sgx544_isp isp;
   unsigned cull; /* SGX544_TA_BLOCK_MTE_CULL_VAL_* */
   float viewport[SGX544_TA_BLOCK_VIEWPORT_WORDS];
   /* SGX_DEBUG=fprint: the draw's job hash, logged when the frame is built */
   uint64_t fprint;
   /* placed when recorded (s544_place_draw): its state task, its state
    * block's size, and where its TA PDS programs go, whose words the flush
    * writes (n_vertex_pds of the vertex program's) */
   uint32_t use_state;
   unsigned block_words;
   uint32_t pds_state, pds_vertex;
   uint32_t *pds_state_cpu, *pds_vertex_cpu;
   unsigned n_vertex_pds;
   /* its objects' PDS words (secondary, pixel control, primary): SGX_TSKIP's marker */
   uint32_t tskip_pds[SGX544_OBJ_PDS_WORDS];
};

/* The frame's own PDS programs, placed with its first draw (whose object
 * names the background's secondary) or at the flush: where each goes. */
struct s544_fixed_pds {
   uint32_t secondary, primary, event;
   uint32_t ta_terminate, ta_update, ta_empty;
   uint32_t *secondary_cpu, *primary_cpu, *event_cpu;
   uint32_t *ta_terminate_cpu, *ta_update_cpu, *ta_empty_cpu;
};

/* A pixel program the frame has placed already, for a draw that runs the same
 * words (the same program with the same inputs): its address again. */
struct s544_last_pds {
   uint32_t w[SGX544_PIXEL_SECONDARY_WORDS_MAX > SGX544_PRIMARY_SAMPLED_WORDS_MAX
                 ? SGX544_PIXEL_SECONDARY_WORDS_MAX
                 : SGX544_PRIMARY_SAMPLED_WORDS_MAX];
   unsigned n;
   uint32_t va;
};

struct sgxws_544 {
   /* the renders built so far, and the last one's target (the probe's RT2) */
   unsigned probe_renders;
   uint32_t probe_prev_target[SGX544_PROBE_PREV_TARGETS];
   /* fixed code */
   uint32_t use_nop, use_eor, use_ta_terminate, use_ta_empty;
   uint32_t use_end;
   /* the pixel event's form (SGX544_PE_FORM_VAL_*), the secondary's end form */
   unsigned pe_form;
   bool sec_end;
   /* the debug and probe knobs, read once */
   struct s544_knobs knobs;
   struct code_entry cache[CODE_CACHE];
   unsigned age;
   /* the frame being recorded */
   uint32_t argb;
   bool color_cleared; /* the frame starts from a color clear: else its background loads the target */
   bool clear_recorded; /* a clear was recorded in this frame */
   float depth;      /* the clear's depth, when depth_write */
   bool depth_write;
   /* the frame's draws (draws_cap of room in both arrays): as recorded, and
    * the flush's TA draws */
   unsigned n_draws, draws_cap;
   struct s544_draw *draws;
   struct sgx544_ta_draw *ta_draws;
   /* the frame's own PDS programs, once placed */
   bool fixed_placed;
   struct s544_fixed_pds fixed;
   /* the last draw's state block (its first draw sends the whole block), and
    * its pixel programs */
   uint32_t last_block[SGX544_TA_BLOCK_WORDS_MAX];
   unsigned last_block_words;
   struct s544_last_pds last_pri, last_sec;
   /* a draw of the frame tests or writes depth, which a split doesn't keep */
   bool depth_used;
   /* a draw of the frame writes color or tests or writes depth: a clear after it starts a
    * render (the frame's other draws, stencil-only ones, may go after the background) */
   bool draws_ordered;
   /* a draw of the frame may write depth or stencil: the target's buffer is stored into */
   bool zs_written;
   /* the code heaps the frame's DOUTU words name */
   struct sgx544_code_heap code, vcode;
   /* the pixels the frame's draws reach (their clips), or every pixel (drawn_all: a draw with
    * no state, or a clear); the tiles a partial render walks, the flush's */
   struct sgxws_rect drawn;
   bool drawn_all;
   struct sgxws_tile_mask keep;
   /* the visible bits (s544_visible): the rectangle they are set over in this render, or every
    * pixel (vis_all, as a render starts); the objects' programs, made once
    * (sgxws_544_init) */
   struct sgxws_rect vis;
   bool vis_all;
   unsigned renders; /* sgxws_544_begin's count: an object or a draw that split the frame */
   struct sgxws_prog vis_vs, vis_fs;
   /* the fetch buffer (S544_FETCH_*), made at the first draw with fetches */
   struct sgxws_bo fetch_bo;
   bool told_target, told_split, told_split_depth, told_split_no_load;
   struct sgx544_frame f; /* the flush's */
   /* SGX_TSKIP: the change tracking (sgx_tskip.h), or NULL */
   struct sgxws_tskip *tskip;
};

/* whether n words are the same: a word at a time (a draw compares its words with the last draw's and the
 * code cache's; the C library's memcmp may go a byte at a time) */
static inline bool
words_equal(const uint32_t *a, const uint32_t *b, unsigned n)
{
   for (unsigned i = 0; i < n; i++)
      if (a[i] != b[i])
         return false;
   return true;
}

static uint32_t
upload(struct sgxws_ctx *c, bool vertex, const uint32_t *w, unsigned words)
{
   return words ? sgxws_usse_upload(c, vertex, w, words / 2, NULL, 0) : 0;
}

/* the cached code for key, or 0 (its words are made only when it isn't cached: cached_code) */
static uint32_t
cached_find(struct sgxws_ctx *c, bool vertex, const uint32_t *key, unsigned n_key)
{
   struct sgxws_544 *s = c->s544;

   for (unsigned i = 0; i < CODE_CACHE; i++) {
      struct code_entry *e = &s->cache[i];

      if (e->va && e->vertex == vertex && e->n_key == n_key && words_equal(e->key, key, n_key)) {
         e->age = ++s->age;
         return e->va;
      }
   }
   return 0;
}

/* the code for key, uploaded from w (words) when not cached */
static uint32_t
cached_code(struct sgxws_ctx *c, bool vertex, const uint32_t *key, unsigned n_key,
            const uint32_t *w, unsigned words)
{
   struct sgxws_544 *s = c->s544;
   struct code_entry *e, *old = &s->cache[0];

   for (unsigned i = 0; i < CODE_CACHE; i++) {
      e = &s->cache[i];
      if (e->va && e->vertex == vertex && e->n_key == n_key && words_equal(e->key, key, n_key)) {
         e->age = ++s->age;
         return e->va;
      }
      if (!e->va || (old->va && e->age < old->age))
         old = e;
   }
   /* (a render in flight may still run the old code: freed after it) */
   sgxws_code_free(c, old->va);
   memset(old, 0, sizeof(*old));
   old->va = upload(c, vertex, w, words);
   if (!old->va)
      return 0;
   memcpy(old->key, key, n_key * sizeof(*key));
   old->n_key = n_key;
   old->vertex = vertex;
   old->age = ++s->age;
   return old->va;
}

/* the cached tasks of a heap freed: each keeps its chunk of the heap from being emptied */
static void
cached_code_drop(struct sgxws_ctx *c, bool vertex)
{
   struct sgxws_544 *s = c->s544;

   for (unsigned i = 0; i < CODE_CACHE; i++) {
      if (s->cache[i].va && s->cache[i].vertex == vertex) {
         sgxws_code_free(c, s->cache[i].va);
         memset(&s->cache[i], 0, sizeof(s->cache[i]));
      }
   }
}

bool
sgxws_544_has_draws(const struct sgxws_ctx *c)
{
   return c->s544->n_draws != 0;
}

static int s544_split(struct sgxws_ctx *c);

/* the pixel code a flush uploads for the frame itself (sgxws_544_build): the load or clear program, the
 * end-of-tile task and the second store, none longer than the first, each starting on USSE_ALIGN */
#define S544_FLUSH_CODE_PROGRAMS 3u
#define S544_FLUSH_CODE_BYTES                                                                         \
   (S544_FLUSH_CODE_PROGRAMS *                                                                        \
    (USSE_ALIGN + ALIGN_POT(MAX2(SGX544_LOAD_PROGRAM_WORDS, SGX544_CLEAR_PROGRAM_WORDS) *              \
                               (uint32_t)sizeof(uint32_t), USSE_ALIGN)))

/*
 * Room for a program of bytes that the driver uploads between two draws. The heaps are small (2 MiB
 * for vertex code) and a frame's own code stays until its render is done, so when waiting for the frames
 * before it isn't enough, the frame so far is rendered. A pixel program leaves room for what that flush
 * uploads.
 */
static void
s544_code_room(struct sgxws_ctx *c, bool vertex, uint32_t bytes)
{
   if (!vertex)
      bytes += S544_FLUSH_CODE_BYTES;
   if (sgxws_code_ready(c, vertex, bytes))
      return;
   if (sgxws_recording(c) && c->s544->n_draws && (s544_split(c) || sgxws_code_ready(c, vertex, bytes)))
      return;
   cached_code_drop(c, vertex);
   sgxws_code_ready(c, vertex, bytes);
}

int
sgxws_544_init(struct sgxws_ctx *c)
{
   uint32_t w[SGX544_EOR_TASK_WORDS > SGX544_TA_TERM_TASK_WORDS ? SGX544_EOR_TASK_WORDS
                                                                : SGX544_TA_TERM_TASK_WORDS];
   struct sgxws_544 *s = calloc(1, sizeof(*s));

   if (!s)
      return -ENOMEM;
   c->s544 = s;
   s544_knobs_read(&s->knobs);
   s->use_nop = upload(c, false, w, sgx544_nop_task(w));
   s->use_eor = upload(c, false, w, sgx544_eor_task(w));
   s->use_end = upload(c, false, w, sgx544_end_task(w));
   s->use_ta_terminate = upload(c, true, w, sgx544_ta_terminate_task(w));
   s->use_ta_empty = upload(c, true, w, sgx544_ta_empty_task(w));
   {
      /* the visible-bit objects' programs: the position as given (clip coordinates through
       * the full target's viewport); a pixel program that writes nothing, which a
       * pass-type-3 object doesn't run */
      uint32_t vt[SGX544_VISIBLE_VTASK_WORDS];
      unsigned n = sgx544_visible_vertex_task(vt);

      s->vis_vs = (struct sgxws_prog){
         .vertex = true,
         .code = n ? upload(c, true, vt, n) : 0,
         .out_dwords = SGX544_VISIBLE_POS_DWORDS,
         .attr_dwords = SGX544_VISIBLE_POS_DWORDS,
         .in_dwords = SGX544_VISIBLE_POS_DWORDS,
      };
      s->vis_fs = (struct sgxws_prog){.code = s->use_nop};
   }
   if (!s->use_nop || !s->use_eor || !s->use_end || !s->use_ta_terminate || !s->use_ta_empty ||
       !s->vis_vs.code) {
      mesa_loge("sgx: SGX544: the frame's fixed tasks didn't assemble or load");
      return -ENOMEM;
   }
   {
      const char *e = getenv(SGX544_PE_FORM_ENV);

      s->pe_form = e ? (unsigned)atoi(e) : SGX544_PE_FORM_VAL_RENDER;
      if (s->pe_form > SGX544_PE_FORM_VAL_STORE2)
         s->pe_form = SGX544_PE_FORM_VAL_RENDER;
      e = getenv(SGX544_SEC_END_ENV);
      s->sec_end = e && atoi(e) != 0;
      if (getenv(SGX544_PE_FORM_ENV) || e)
         mesa_logi("sgx: SGX544: pixel-event form %u, secondary task %s", s->pe_form,
                   s->sec_end ? "phas.i [end]" : "fa440700; nop [end]");
   }
   s->code = (struct sgx544_code_heap){
      .base = c->dev->heap_base[SGX_HEAP_PIXSHADER],
      .window_log2 = c->dev->usse_window_log2,
      .base_index = c->dev->usse_base_index[0],
   };
   s->vcode = (struct sgx544_code_heap){
      .base = c->dev->heap_base[SGX_HEAP_VTXSHADER],
      .window_log2 = c->dev->usse_window_log2,
      .base_index = c->dev->usse_base_index[1],
   };
   s->tskip = sgxws_tskip_create();
   return 0;
}

void
sgxws_544_fini(struct sgxws_ctx *c)
{
   if (c->s544) {
      sgxws_tskip_destroy(c->s544->tskip);
      free(c->s544->draws);
      free(c->s544->ta_draws);
      sgxws_bo_free(c->dev, &c->s544->fetch_bo);
   }
   free(c->s544);
   c->s544 = NULL;
}

void
sgxws_544_begin(struct sgxws_ctx *c)
{
   struct sgxws_544 *s = c->s544;

   s->argb = 0;
   s->color_cleared = false;
   /* a depth-only framebuffer's color buffer is the driver's own and nothing reads it:
    * the background clears it instead of loading it (SGX_DEPTH_ONLY) */
   if (c->target.no_color && s->knobs.depth_only != SGX544_DEPTH_ONLY_OFF)
      s->color_cleared = true;
   s->clear_recorded = false;
   s->depth = 0.0f;
   s->depth_write = false;
   s->n_draws = 0;
   s->fixed_placed = false;
   s->depth_used = false;
   s->draws_ordered = false;
   s->zs_written = false;
   /* a buffer of one depth and stencil 0 starts the render without a load */
   if (c->target.zls_load && c->target.zls_flat && c->target.zls_flat->on) {
      c->target.zls_load = false;
      s->depth = c->target.zls_flat->depth;
      s->depth_write = true;
   }
   s->last_pri.n = s->last_sec.n = 0;
   s->drawn = (struct sgxws_rect){0, 0, 0, 0};
   s->drawn_all = false;
   s->vis_all = true;
   s->renders++;
}

bool
sgxws_544_clear_ends_render(const struct sgxws_ctx *c)
{
   return c->s544 && c->s544->n_draws && c->s544->draws_ordered;
}

int
sgxws_544_clear(struct sgxws_ctx *c, uint32_t argb, unsigned wmask, bool write_depth,
                float depth)
{
   struct sgxws_544 *s = c->s544;

   /* the clear is the frame's background: after draws, it starts a frame (but after draws
    * that only test and write stencil, as a stencil clear's, which no background changes) */
   if (s->n_draws && s->draws_ordered) {
      struct sgxws_rt *rt = c->rt;
      struct sgxws_target t = c->target;
      int e;

      /* the next render starts from the depth this one stores, unless the clear replaces it:
       * the first may have started with a clear of its own and loaded nothing (dEQP's
       * fbo.render.recreate_colorbuffer.no_rebind_*_depth_component16) */
      t.zls_load = t.zls_va != 0 && !write_depth;
      /* the render this ends keeps its own (an invalidated depth unstored); the next stores
       * what it holds until it is invalidated in turn (sgx_invalidate_resource) */
      t.zls_nostore = false;
      if ((e = sgxws_flush(c, 0)) || (e = sgxws_begin(c, rt, &t)))
         return e;
   }
   if (wmask && wmask != 0xf)
      mesa_logw("sgx: SGX544: a masked clear clears every channel (the background "
                "either loads or clears)");
   /* a depth-only clear keeps the color clear the frame has, or its load of the target */
   if (wmask)
      s->argb = argb, s->color_cleared = true;
   if (write_depth)
      s->depth = depth, s->depth_write = true;
   if (wmask || write_depth)
      s->clear_recorded = s->drawn_all = true;
   return 0;
}

uint32_t
sgxws_upload_usse2(struct sgxws_ctx *c, bool vertex, const uint64_t *code, unsigned n,
                   unsigned n_out, unsigned phase1, uint64_t *fprint)
{
   unsigned max = 2 * (n + 2 + MAX2(SGX544_CLEAR_PROGRAM_TAIL_NOPS, SGX544_TA_VERTEX_OUT_REGS)),
            words = 0;
   uint32_t *w = malloc(max * sizeof(*w)), va = 0;

   if (fprint)
      *fprint = 0;
   if (!w)
      return 0;
   if (vertex) {
      /* phas.i, the body, the unwritten outputs' limms, the vertex emit */
      words = sgx544_vertex_task(code, n, n_out, w, max);
   } else {
      /* the program as compiled (fa440700 first, nop [end] last), then
       * nops after the end, as the clear's */
      const unsigned tail = 2 * SGX544_CLEAR_PROGRAM_TAIL_NOPS;

      for (unsigned i = 0; i < n; i++) {
         w[2 * i] = (uint32_t)code[i];
         w[2 * i + 1] = (uint32_t)(code[i] >> 32);
      }
      /* the clear program's tail of nops */
      if (sgx544_tail_nops(w + 2 * n) == tail)
         words = 2 * n + tail;
   }
   if (words) {
      s544_code_room(c, vertex, words * sizeof(*w));
      if (!vertex && phase1) {
         /* a discarding program: word 0's phas.i names phase 1 from the code base window */
         static const uint8_t reloc[] = {0};
         unsigned win = c->dev->usse_window_log2 ? c->dev->usse_window_log2
                                                 : SGX544_USSE_WINDOW_LOG2_DEFAULT;

         va = sgxws_usse_upload_win(c, false, w, words / 2, reloc, ARRAY_SIZE(reloc), win,
                                    SGX544_PHAS_LO_PC_MASK);
      } else {
         va = upload(c, vertex, w, words);
      }
      if (fprint && va)
         *fprint = sgx_fprint_words(sgx_fprint_init(), w, words);
   }
   free(w);
   return va;
}

/* half the default depth range [0, 1]: z's scale and offset */
#define DEPTH_RANGE_HALF 0.5f

/*
 * The MTE cull field of a draw (sgx544-a31.md rounds 36 and 38): the
 * winding to drop as the target's memory has it, y down the rows.
 * Gallium's front_ccw counts the winding the same way, after the viewport
 * and with y down, so the state tracker has already folded the target's y
 * direction in (a GL CCW front is front_ccw false on a texture, y scale
 * positive, and true on a window, y scale negative).
 */
static unsigned
mte_cull(const struct sgxws_state *st)
{
   if (st->cull == SGXWS_BACK)
      return st->front_ccw ? SGX544_TA_BLOCK_MTE_CULL_VAL_CW : SGX544_TA_BLOCK_MTE_CULL_VAL_CCW;
   if (st->cull == SGXWS_FRONT)
      return st->front_ccw ? SGX544_TA_BLOCK_MTE_CULL_VAL_CCW : SGX544_TA_BLOCK_MTE_CULL_VAL_CW;
   return SGX544_TA_BLOCK_MTE_CULL_VAL_NONE;
}

/* SGX_DEBUG has "draw" (the driver's option, read here too) */
static bool
s544_debug_draw(void)
{
   static int on = -1;

   if (on < 0) {
      const char *e = getenv("SGX_DEBUG");

      on = e && strstr(e, "draw");
   }
   return on;
}

/* a hex knob's value when it is set (s544_knobs), or dflt */
static uint32_t
s544_knob_hex(bool set, uint32_t v, uint32_t dflt)
{
   return set ? v : dflt;
}

/* The vertex program's outputs go to the TA as sets (sized by the set sizes word, the point
 * size after them), not in the color form (o0-o7, o4-o7 one packed color): when the pixel
 * program iterates or samples, or a point draw hands over its size */
static bool
s544_sets_form(const struct s544_draw *r)
{
   return r->n_iters || r->n_samples || r->psize;
}

/* the output select of the sets form: the dwords (the point size counted), and the PSIZE bits
 * when the last one is the point size */
static uint32_t
s544_outsel(const struct s544_knobs *k, const struct s544_draw *r)
{
   return FIELD_PREP(SGX544_TA_BLOCK_OUTSEL_DWORDS_MASK, r->vs_out) |
          SGX544_TA_BLOCK_OUTSEL_RAW_SETS |
          (r->psize ? s544_knob_hex(k->outsel_psize_set, k->outsel_psize,
                                    SGX544_TA_BLOCK_OUTSEL_PSIZE_FLAG)
                    : 0);
}

/* The ISP A object type of a draw of the gallium-side primitive prim (SGXWS_*), and a line's
 * width (ISP A b28-31, sgx544-a31.md "Points and lines": 1 to 16 pixels, sgx_core.c
 * line_width_max) */
static void
s544_prim_isp(const struct s544_knobs *k, unsigned prim, float line_width, struct sgx544_isp *isp)
{
   unsigned type = prim == SGXWS_LINES    ? SGX544_ISPA_OBJTYPE_VAL_LINE
                   : prim == SGXWS_POINTS ? SGX544_ISPA_OBJTYPE_VAL_POINT
                                          : SGX544_ISPA_OBJTYPE_VAL_TRIANGLE;

   if (prim != SGXWS_TRIANGLES)
      type = s544_knob_hex(k->objtype_set, k->objtype, type);
   isp->ispa = (isp->ispa & ~SGX544_ISPA_OBJTYPE_MASK) |
               FIELD_PREP(SGX544_ISPA_OBJTYPE_MASK, type);
   /* (it would move a point off the pixel the same point outside the query draws) */
   if (prim == SGXWS_POINTS)
      isp->ispa &= ~SGX544_ISPA_VIS_SET_FLAG;
   /* a line's width, rounded to whole pixels (GL's non-antialiased wide line) */
   if (prim == SGXWS_LINES) {
      const unsigned w = CLAMP((unsigned)(line_width + 0.5f), 1u, SGX544_ISPA_SIZE_MAX);

      isp->ispa = (isp->ispa & ~SGX544_ISPA_SIZE_MASK) |
                  FIELD_PREP(SGX544_ISPA_SIZE_MASK, w - SGX544_ISPA_SIZE_BIAS);
   }
}

/* ------------------------------------------------------------ fingerprints */

/*
 * SGX_DEBUG=fprint: a 64-bit FNV-1a hash of everything the GPU sees that
 * determines a job's result.  Every device address is a field the recorder
 * already knows: code and buffer addresses are not hashed (the final
 * program words are hashed with the DOUTU base/offset and texture T2
 * fields zeroed, and the vertex/index bytes are hashed instead of their
 * addresses).  Texture image contents are not hashed: the texture words
 * (format, size, layout, filters and wrap, T2 excluded) are.
 */

/* A DOUTU word 0 with only its temporaries field: the code address fields
 * (base, offset) are skipped, so where the program landed doesn't matter. */
static uint32_t
fprint_doutu_temps(unsigned temps)
{
   return FIELD_PREP(SGX544_DOUTU_W0_TEMPS_MASK,
                     (temps + SGX544_DOUTU_TEMPS_PER_UNIT - 1) / SGX544_DOUTU_TEMPS_PER_UNIT);
}

/* T0, T1, the content hash (in place of T2, the base address) and T3. */
static uint64_t
fprint_tex_words(uint64_t h, const uint32_t t[SGX544_TEX_WORDS_PER_SAMPLE],
                 uint64_t content)
{
   for (unsigned k = 0; k < SGX544_TEX_WORDS_PER_SAMPLE; k++) {
      if (k == SGX544_TEX_T2_INDEX)
         h = sgx_fprint_u64(h, content);
      else
         h = sgx_fprint_u32(h, t[k]);
   }
   return h;
}

static uint64_t
fprint_state(uint64_t h, const struct sgxws_state *st)
{
   h = sgx_fprint_u32(h, st->depth_func);
   h = sgx_fprint_u32(h, st->depth_write);
   h = sgx_fprint_u32(h, st->cull);
   h = sgx_fprint_u32(h, st->front_ccw);
   h = sgx_fprint_u32(h, st->color_mask);
   h = sgx_fprint_u32(h, st->pass_type);
   for (unsigned k = 0; k < 3; k++) {
      h = sgx_fprint_f32(h, st->vp_scale[k]);
      h = sgx_fprint_f32(h, st->vp_translate[k]);
   }
   h = sgx_fprint_u32(h, st->clip.x0);
   h = sgx_fprint_u32(h, st->clip.y0);
   h = sgx_fprint_u32(h, st->clip.x1);
   h = sgx_fprint_u32(h, st->clip.y1);
   h = sgx_fprint_f32(h, st->line_width);
   h = sgx_fprint_u32(h, st->sprite);
   h = sgx_fprint_u32(h, st->stencil);
   h = sgx_fprint_u32(h, st->two_sided);
   h = sgx_fprint_u32(h, st->ispc[0]);
   h = sgx_fprint_u32(h, st->ispc[1]);
   h = sgx_fprint_u32(h, st->stencil_ref[0]);
   h = sgx_fprint_u32(h, st->stencil_ref[1]);
   h = sgx_fprint_u32(h, st->depth_bias);
   h = sgx_fprint_u32(h, (uint32_t)st->bias_units);
   h = sgx_fprint_f32(h, st->bias_factor);
   h = sgx_fprint_u32(h, st->bias_unit);
   h = sgx_fprint_u32(h, (uint32_t)st->bias_unit_log2);
   h = sgx_fprint_u32(h, st->vis);
   return h;
}

/* The frame's target, background and internal programs, with every address
 * field known and skipped. */
static uint64_t
fprint_frame_context(uint64_t h, const struct sgxws_ctx *c, const struct sgxws_544 *s,
                     bool ta_pass)
{
   const struct sgxws_target *t = &c->target;
   const struct sgxws_rt *rt = c->rt;
   struct sgx544_tiling tl;
   uint32_t pixel[SGX544_LOAD_PROGRAM_WORDS > SGX544_CLEAR_PROGRAM_WORDS
                       ? SGX544_LOAD_PROGRAM_WORDS
                       : SGX544_CLEAR_PROGRAM_WORDS];
   uint32_t nop[SGX544_NOP_TASK_WORDS], eor[SGX544_EOR_TASK_WORDS];
   uint32_t eot[SGX544_EOT_TASK_WORDS], pe[SGX544_PE_WORDS];
   uint32_t sec[SGX544_BG_SECONDARY_WORDS_MAX], pri[SGX544_PRIMARY_ITERATED_WORDS];
   uint32_t bg[SGX544_BG_WORDS], obj[SGX544_OBJ_WORDS], stream[SGX544_STREAM_WORDS];
   /* (the region array on the heap: 108 KiB at 3072 x 3072, past a musl thread's stack) */
   uint32_t *rgn;
   uint32_t ta_term[SGX544_TA_WK_PDS_WORDS], ta_update[SGX544_TA_WK_PDS_WORDS];
   uint32_t ta_empty[SGX544_TA_DOUTU_PDS_WORDS];
   uint32_t tt[SGX544_TA_TERM_TASK_WORDS], te[SGX544_TA_EMPTY_TASK_WORDS];
   uint32_t tframe[SGX544_TA_TERM_FRAME_WORDS];
   bool load = !s->color_cleared && t->tex544[SGX544_TEX_T2_INDEX] && !t->split_load_only &&
               !s->knobs.no_load;
   const bool no_color = t->no_color && s->knobs.depth_only >= SGX544_DEPTH_ONLY_NO_STORE;
   uint32_t pctl = 0, bound, n;

   h = sgx_fprint_u32(h, rt->w);
   h = sgx_fprint_u32(h, rt->h);
   h = sgx_fprint_u32(h, t->stride);
   h = sgx_fprint_u32(h, t->pbe_format);
   h = sgx_fprint_u32(h, t->t1_format);
   h = sgx_fprint_u32(h, t->t1_layout);
   h = sgx_fprint_u32(h, t->raw);
   h = sgx_fprint_u32(h, t->samples);
   h = sgx_fprint_u32(h, t->zls_load);
   h = sgx_fprint_u32(h, t->zls_nostore);
   for (unsigned k = 0; k < t->n_also && k < SGXWS_TARGETS_ALSO_MAX; k++) {
      h = sgx_fprint_u32(h, t->also_va[k]);
      h = sgx_fprint_u32(h, t->also_stride[k]);
   }
   h = sgx_fprint_u32(h, s->color_cleared);
   h = sgx_fprint_u32(h, s->argb);
   h = sgx_fprint_u32(h, s->depth_write);
   h = sgx_fprint_f32(h, s->depth_write ? s->depth : 0.0f);
   h = sgx_fprint_u32(h, load);
   h = sgx_fprint_u32(h, no_color);
   h = fprint_tex_words(h, t->tex544, t->tex_fprint);
   h = sgx_fprint_u32(h, ta_pass);

   if (!sgx544_tiling(rt->w, rt->h, t->samples, &tl)) {
      h = sgx_fprint_u32(h, 0);
      return h;
   }
   h = sgx_fprint_u32(h, tl.tiles_x);
   h = sgx_fprint_u32(h, tl.tiles_y);
   h = sgx_fprint_u32(h, tl.grid);
   h = sgx_fprint_u32(h, tl.mt_x);
   h = sgx_fprint_u32(h, tl.mt_y);
   h = sgx_fprint_u32(h, tl.pad_x);
   h = sgx_fprint_u32(h, tl.pad_y);
   h = sgx_fprint_u32(h, tl.entries);

   /* fixed tasks */
   n = sgx544_nop_task(nop);
   h = sgx_fprint_words(h, nop, n);
   n = sgx544_eor_task(eor);
   h = sgx_fprint_words(h, eor, n);
   n = no_color ? sgx544_store2_task(0, rt->w, rt->h, rt->w, eot)
                 : sgx544_eot_task(0, rt->w, rt->h, rt->w, t->samples, eot);
   h = sgx_fprint_words(h, eot, n);
   n = sgx544_pixel_event(fprint_doutu_temps(SGX544_EOT_TEMPS),
                          fprint_doutu_temps(SGX544_EOR_REGS), pe);
   h = sgx_fprint_words(h, pe, n);
   h = sgx_fprint_u32(h, s->pe_form);
   h = sgx_fprint_u32(h, s->sec_end);

   /* background programs */
   if (load) {
      const struct sgx544_iter pos = {SGX544_LOAD_POS_SET, SGX544_LOAD_POS_COMPS};
      uint32_t load_tex[SGX544_TEX_WORDS_PER_SAMPLE];

      memcpy(load_tex, t->tex544, sizeof(load_tex));
      load_tex[SGX544_TEX_T2_INDEX] = 0;
      n = sgx544_load_program(rt->w, rt->h, pixel);
      h = sgx_fprint_words(h, pixel, n);
      n = sgx544_pixel_secondary(load_tex, SGX544_LOAD_SA_BASE,
                                 SGX544_TEX_WORDS_PER_SAMPLE,
                                 fprint_doutu_temps(0), sec);
      h = sgx_fprint_words(h, sec, n);
      n = sgx544_primary_iterated(fprint_doutu_temps(SGX544_LOAD_TEMPS), &pos, 1, pri);
      h = sgx_fprint_words(h, pri, n);
      if (!sgx544_pctl_iterated(SGX544_LOAD_TEMPS, SGX544_LOAD_POS_COMPS, 1, &pctl))
         pctl = 0;
      pctl |= SGX544_PCTL_SECONDARY_FLAG;
   } else {
      n = sgx544_clear_program(s->argb, pixel);
      h = sgx_fprint_words(h, pixel, n);
      n = sgx544_secondary(fprint_doutu_temps(0), sec);
      h = sgx_fprint_words(h, sec, n);
      n = sgx544_primary_untextured(fprint_doutu_temps(0), pri);
      h = sgx_fprint_words(h, pri, n);
      if (!sgx544_pctl(0, &pctl))
         pctl = 0;
   }
   h = sgx_fprint_u32(h, pctl);
   sgx544_bg_block(0, pctl, 0, rt->w, rt->h, bg);
   if (load)
      bg[SGX544_BG_SECONDARY_WORD] =
         sgx544_pixel_secondary_word(0, SGX544_TEX_WORDS_PER_SAMPLE);
   h = sgx_fprint_words(h, bg, SGX544_BG_WORDS);

   /* the clear's object and the tile streams (addresses zeroed) */
   {
      const struct sgx544_vertex tri[SGX544_OBJ_VERTICES] = {
         {0, 0, SGX544_BG_DEPTH},
         {SGX544_OBJ_CLEAR_TRI_PX, 0, SGX544_BG_DEPTH},
         {0, SGX544_OBJ_CLEAR_TRI_PX, SGX544_BG_DEPTH},
      };

      if (!sgx544_object(bg, 0, s->argb, tri, obj))
         h = sgx_fprint_u32(h, 0);
      else
         h = sgx_fprint_words(h, obj, SGX544_OBJ_WORDS);
   }
   sgx544_stream(0, 0, stream);
   h = sgx_fprint_words(h, stream, SGX544_STREAM_WORDS);
   rgn = malloc(tl.entries * SGX544_RGN_ENTRY_WORDS * sizeof(*rgn));
   if (rgn) {
      sgx544_region_array(&tl, 0, 0, rgn);
      if (ta_pass)
         for (unsigned i = 0; i < tl.entries; i++)
            rgn[SGX544_RGN_ENTRY_WORDS * i] &=
               ~(SGX544_RGN_W0_FIRST_FLAG | SGX544_RGN_W0_B28_FLAG | SGX544_RGN_W0_B31_FLAG);
      h = sgx_fprint_words(h, rgn, tl.entries * SGX544_RGN_ENTRY_WORDS);
      free(rgn);
   } else {
      h = sgx_fprint_u32(h, 0);
   }

   /* the TA's fixed programs (DOUTU code addresses masked) */
   bound = FIELD_PREP(SGX544_TA_BOUND_X_MASK, tl.tiles_x / tl.split - 1) |
           FIELD_PREP(SGX544_TA_BOUND_Y_MASK, tl.tiles_y / tl.split - 1);
   n = sgx544_ta_wk_pds(SGX544_TA_TERM_RAW_PA0, bound, fprint_doutu_temps(0), ta_term);
   h = sgx_fprint_words(h, ta_term, n);
   n = sgx544_ta_wk_pds(SGX544_TA_UPDATE_RAW_PA0, 0, fprint_doutu_temps(0), ta_update);
   h = sgx_fprint_words(h, ta_update, n);
   n = sgx544_ta_doutu_pds(fprint_doutu_temps(0), ta_empty);
   h = sgx_fprint_words(h, ta_empty, n);
   n = sgx544_ta_terminate_task(tt);
   h = sgx_fprint_words(h, tt, n);
   n = sgx544_ta_empty_task(te);
   h = sgx_fprint_words(h, te, n);
   sgx544_ta_terminate_frame(0, 0, 0, tframe);
   h = sgx_fprint_words(h, tframe, SGX544_TA_TERM_FRAME_WORDS);

   /* the job's non-address fields */
   h = sgx_fprint_f32(h, s->depth_write ? s->depth : SGX544_BG_DEPTH);
   h = sgx_fprint_u32(h, tl.tiles_x - 1);
   h = sgx_fprint_u32(h, tl.tiles_y - 1);
   h = sgx_fprint_u32(h, sgx544_region_cores(c->dev->info.num_cores, ta_pass));
   h = sgx_fprint_u32(h, sgx544_region_core_stride(&tl,
                        sgx544_region_cores(c->dev->info.num_cores, ta_pass)));
   h = sgx_fprint_u32(h, rt->w);
   h = sgx_fprint_u32(h, rt->h);
   return h;
}

/* two F32 samples beside one F32 varying the first sample's DOUTI iterates (pds_two_samples,
 * sgx544_primary_sampled) */
static bool
s544_two_samples(const struct sgxws_prog *fs)
{
   return fs->n_iter544 == 1 && !fs->iter544[0].f16 && fs->n_sample544 == SGX544_PDS_SAMPLES_MAX &&
          fs->sample544[0].regs == SGX544_SAMPLE_F32_REGS &&
          fs->sample544[1].regs == SGX544_SAMPLE_F32_REGS;
}

static uint64_t
fprint_draw(struct sgxws_ctx *c, const struct sgxws_544 *s, const struct sgxws_draw *d,
            const struct s544_draw *r)
{
   const struct sgxws_prog *vs = d->vs, *fs = d->fs;
   const struct sgxws_state *st = d->state;
   struct sgx544_iter iters[SGXWS_544_ITERS_MAX];
   struct sgx544_sample samples[SGX544_PDS_SAMPLES_MAX];
   unsigned n_iters = fs->n_iter544, n_samples = 0, sample_regs = 0;
   uint32_t pri[SGX544_PRIMARY_SAMPLED_WORDS_MAX], sw[SGX544_PIXEL_SECONDARY_WORDS_MAX];
   uint32_t block[SGX544_TA_BLOCK_WORDS], task[SGX544_TA_STATE_TASK_WORDS];
   uint32_t state_pds[SGX544_TA_DOUTU_PDS_WORDS];
   uint32_t vpds[SGX544_VERTEX_PDS_WORDS_MAX], vstate[SGX544_VDM_ENTRY_WORDS];
   uint32_t vdraw[SGX544_VDM_DRAW_WORDS];
   uint32_t pds[SGX544_OBJ_PDS_WORDS], pctl = 0, pri_data_words = 0;
   unsigned n_dep_sa = MIN2(fs->n_sa544, SGXWS_544_SA_MAX);
   uint32_t sa_norm[SGX544_SECONDARY_SA_MAX];
   uint64_t h = sgx_fprint_init();

   h = fprint_frame_context(h, c, s, true);

   /* what the draw is */
   h = sgx_fprint_u32(h, d->prim);
   h = sgx_fprint_u32(h, d->count);
   h = sgx_fprint_u32(h, r->n_idx);
   h = sgx_fprint_u32(h, r->attrs);
   h = sgx_fprint_u32(h, r->vs_out);
   h = sgx_fprint_u32(h, r->stride);
   h = sgx_fprint_u32(h, r->n_sets);
   for (unsigned k = 0; k < r->n_sets; k++)
      h = sgx_fprint_u32(h, r->set_comps[k]);
   h = sgx_fprint_u32(h, r->isp.ispa);
   h = sgx_fprint_u32(h, r->isp.ispb);
   h = sgx_fprint_u32(h, r->isp.stencil);
   h = sgx_fprint_u32(h, r->isp.two_sided);
   for (unsigned f = 0; f < 2; f++) {
      h = sgx_fprint_u32(h, r->isp.ispc[f]);
      h = sgx_fprint_u32(h, r->isp.ref[f]);
   }
   h = sgx_fprint_u32(h, r->cull);
   for (unsigned k = 0; k < SGX544_TA_BLOCK_VIEWPORT_WORDS; k++)
      h = sgx_fprint_f32(h, r->viewport[k]);

   /* the vertex and index data the GPU is given, not where they sit (fetched vertices: the
    * DMAs' shapes, not the buffers' contents) */
   if (r->fetched)
      for (unsigned k = 0; k < r->n_streams; k++) {
         h = sgx_fprint_u32(h, r->streams[k].stride);
         h = sgx_fprint_u32(h, r->streams[k].dwords);
         h = sgx_fprint_u32(h, r->streams[k].reg);
      }
   else
      h = sgx_fprint_words(h, d->verts,
                           (unsigned)((size_t)d->count * r->stride / sizeof(uint32_t)));
   h = sgx_fprint_u32(h, d->indices != NULL);
   for (unsigned i = 0; i < r->n_idx; i++)
      h = sgx_fprint_u32(h, d->indices ? d->indices[i] : (uint16_t)i);

   /* the final vertex and fragment programs, and what the PDS reads of them */
   h = sgx_fprint_u64(h, vs->code_fprint);
   h = sgx_fprint_u32(h, vs->temps);
   h = sgx_fprint_u32(h, vs->attr_dwords);
   h = sgx_fprint_u32(h, vs->out_dwords);
   for (unsigned k = 0; k < SGXWS_544_ITERS_MAX; k++)
      h = sgx_fprint_u32(h, vs->set_comps544[k]);
   h = sgx_fprint_u64(h, fs->code_fprint);
   h = sgx_fprint_u32(h, fs->temps);
   h = sgx_fprint_u32(h, fs->n_iter544);
   for (unsigned k = 0; k < n_iters && k < SGXWS_544_ITERS_MAX; k++) {
      iters[k] = (struct sgx544_iter){fs->iter544[k].set, fs->iter544[k].comps};
      h = sgx_fprint_u32(h, iters[k].set);
      h = sgx_fprint_u32(h, iters[k].comps);
      h = sgx_fprint_u32(h, fs->iter544[k].f16);
   }
   h = sgx_fprint_u32(h, fs->n_sample544);
   for (unsigned k = 0; k < fs->n_sample544 && k < SGX544_PDS_SAMPLES_MAX; k++) {
      const struct sgxws_sample544 *sp = &fs->sample544[k];

      h = sgx_fprint_u32(h, sp->set);
      h = sgx_fprint_u32(h, sp->unit);
      h = sgx_fprint_u32(h, sp->proj);
      h = sgx_fprint_u32(h, sp->cube);
      h = sgx_fprint_u32(h, sp->regs);
      if (d->tex)
         h = fprint_tex_words(h, d->tex[k], d->tex_fprint ? d->tex_fprint[k] : 0);
      else
         h = sgx_fprint_u32(h, 0);
   }
   h = sgx_fprint_u32(h, fs->pa544);
   h = sgx_fprint_u32(h, fs->spill_sa544);
   h = sgx_fprint_u32(h, fs->spill_dwords544);
   h = sgx_fprint_u32(h, fs->spill_slot_bytes544);
   h = sgx_fprint_u32(h, fs->spill_keys544);
   h = sgx_fprint_u32(h, r->n_sa);
   for (unsigned k = 0; k < r->n_sa; k++) {
      h = sgx_fprint_u32(h, r->sa_reg[k]);
      if (k < n_dep_sa) {
         unsigned group = k / SGX544_TEX_WORDS_PER_SAMPLE;

         sa_norm[k] = r->sa[k];
         if (k % SGX544_TEX_WORDS_PER_SAMPLE == SGX544_TEX_T2_INDEX) {
            sa_norm[k] = 0; /* a dependent read's T2 base address */
            h = sgx_fprint_u64(h, d->sa_fprint && group < SGXWS_544_SA_READS_MAX
                                      ? d->sa_fprint[group]
                                      : 0);
         } else {
            h = sgx_fprint_u32(h, sa_norm[k]);
         }
      } else if (k < n_dep_sa + fs->n_xsa544) {
         /* the program's own values (its literals, hoisted uniform expressions) */
         sa_norm[k] = r->sa[k];
         h = sgx_fprint_u32(h, sa_norm[k]);
      } else {
         /* a discard's two constant test words (kill544), or the spill scratch base: the
          * spill's form and slot size are in the
          * program words and spill fields; the address is skipped */
         sa_norm[k] = 0;
         h = sgx_fprint_u32(h, sa_norm[k]);
      }
   }
   if (d->fs_consts)
      h = sgx_fprint_words(h, d->fs_consts, fs->sec_dwords);
   else
      h = sgx_fprint_u32(h, 0);
   if (d->vs_consts)
      h = sgx_fprint_words(h, d->vs_consts, vs->const_dwords);
   else
      h = sgx_fprint_u32(h, 0);
   if (d->vs_mem.words)
      h = sgx_fprint_words(h, d->vs_mem.words, d->vs_mem.dwords);
   else
      h = sgx_fprint_u32(h, 0);
   if (d->fs_mem.words)
      h = sgx_fprint_words(h, d->fs_mem.words, d->fs_mem.dwords);
   else
      h = sgx_fprint_u32(h, 0);
   h = sgx_fprint_u32(h, d->n_ubos);
   for (unsigned i = 0; i < d->n_ubos && i < SGXWS_MAX_UBOS; i++) {
      const struct sgxws_ubo *u = &d->ubos[i];

      h = sgx_fprint_u32(h, u->bytes);
      h = sgx_fprint_u32(h, u->fs);
      h = sgx_fprint_u32(h, (uint32_t)(int32_t)u->sa);
      h = sgx_fprint_u32(h, u->mem);
      if (u->data)
         h = sgx_fprint_bytes(h, u->data, u->bytes);
   }
   if (st)
      h = fprint_state(h, st);
   else
      h = sgx_fprint_u32(h, 0);

   /* the draw's pixel programs: samples as the recorder builds them */
   if (fs->n_sample544) {
      bool mixed = fs->n_iter544 >= 1 && fs->n_iter544 <= SGX544_PRIMARY_DOUTIS_MAX &&
                   (fs->n_sample544 == 1 || s544_two_samples(fs));

      for (unsigned k = 0; k < fs->n_sample544 && k < SGX544_PDS_SAMPLES_MAX; k++) {
         const struct sgxws_sample544 *sp = &fs->sample544[k];

         samples[k] = (struct sgx544_sample){
            .set = sp->set,
            .proj = sp->proj,
            .cube = sp->cube,
            .f16 = sp->regs == SGX544_SAMPLE_F16_REGS,
            .f32 = sp->regs == SGX544_SAMPLE_F32_REGS,
         };
         if (d->tex) {
            memcpy(samples[k].tex, d->tex[k], sizeof(samples[k].tex));
            samples[k].tex[SGX544_TEX_T2_INDEX] = 0;
         }
         sample_regs += sp->regs ? sp->regs : 1;
      }
      n_samples = fs->n_sample544;
      if (mixed) {
         const struct sgxws_iter544 *it = &fs->iter544[fs->n_iter544 - 1];

         samples[0].iterate = true;
         samples[0].iter_f16 = it->f16;
         samples[0].iter_set = it->set;
         samples[0].iter_comps = it->comps;
         for (unsigned k = 0; k < fs->n_iter544; k++)
            sample_regs += fs->iter544[k].f16 ? fs->iter544[k].comps / 2 : fs->iter544[k].comps;
      }
   }
   unsigned pa_regs = 0;

   for (unsigned k = 0; k < n_iters; k++)
      pa_regs += iters[k].comps;
   if (!n_samples && r->pa_used > pa_regs)
      pa_regs = r->pa_used;
   if (n_samples)
      pa_regs = MAX2(sample_regs, r->pa_used);
   unsigned fs_temps = r->fs_temps;
   unsigned task_temps = fs_temps + s->knobs.doutu_temps_extra;
   uint32_t task_w0 = fprint_doutu_temps(task_temps);

   if (n_samples && n_iters > 1) {
      unsigned words = sgx544_primary_merged(task_w0, iters, n_iters - 1, &samples[0], pri,
                                             &pri_data_words);

      h = sgx_fprint_words(h, pri, words);
   } else if (n_samples) {
      unsigned words = sgx544_primary_sampled(task_w0, samples, n_samples, pri,
                                              &pri_data_words);

      h = sgx_fprint_words(h, pri, words);
   } else if (n_iters) {
      unsigned words = sgx544_primary_iterated(task_w0, iters, n_iters, pri);

      h = sgx_fprint_words(h, pri, words);
   } else {
      unsigned words = sgx544_primary_untextured(task_w0, pri);

      h = sgx_fprint_words(h, pri, words);
   }
   if (r->n_sa) {
      unsigned words = sgx544_pixel_secondary_regs(sa_norm, r->sa_reg, r->n_sa,
                                                   fprint_doutu_temps(0), sw);

      h = sgx_fprint_words(h, sw, words);
   } else {
      h = sgx_fprint_u32(h, 0);
   }
   unsigned win_temps = s544_window_temps(&s->knobs, fs_temps, pa_regs);
   unsigned pctl_iters = n_samples && n_iters > 1 ? n_iters + 1
                         : n_samples ? (samples[0].iterate && !samples[0].iter_f16 ? 2 : 1)
                                     : n_iters;

   if (!sgx544_pctl_iterated(win_temps, pa_regs, pctl_iters, &pctl))
      pctl = 0;
   else
      pctl = s544_pctl_b25(&s->knobs, pctl, pctl_iters);
   if (r->n_sa)
      pctl |= SGX544_PCTL_SECONDARY_FLAG;
   pctl = (pctl & ~s->knobs.pctl_clear) | s->knobs.pctl_or;
   h = sgx_fprint_u32(h, pctl);

   /* the draw's TA state block and state task, addresses zeroed */
   pds[SGX544_OBJ_SECONDARY_WORD] =
      r->n_sa ? sgx544_pixel_secondary_word(0, r->n_sa) : sgx544_pds_state_word(0);
   pds[SGX544_OBJ_PCTL_WORD] = pctl;
   pds[SGX544_OBJ_PRIMARY_WORD] =
      n_samples ? sgx544_pds_sized_word(0, pri_data_words)
                : sgx544_pds_iterated_word(0, n_iters);
   sgx544_ta_block(pds, r->viewport, r->cull, block);
   block[SGX544_TA_BLOCK_ISPA_WORD] = r->isp.ispa;
   if (s544_sets_form(r)) {
      uint32_t tsp = 0;

      block[SGX544_TA_BLOCK_OUTSEL_WORD] = s544_outsel(&s->knobs, r);
      if (!sgx544_ta_sets(r->set_comps, r->n_sets, &tsp))
         tsp = 0;
      block[SGX544_TA_BLOCK_TSP_WORD] = tsp;
   }
   uint32_t isp_block[SGX544_TA_BLOCK_WORDS_MAX];
   unsigned block_words = sgx544_ta_block_isp(block, &r->isp, isp_block);

   h = sgx_fprint_words(h, isp_block, block_words);
   unsigned n_task = sgx544_ta_state_task(isp_block, block_words, task);

   h = sgx_fprint_words(h, task, n_task);

   /* the draw's vertex PDS program (stream addresses zeroed) */
   {
      struct sgx544_vertex_stream streams[SGX544_TA_STREAMS_MAX];
      unsigned rows = 0, words;
      unsigned n_state_pds;

      for (unsigned k = 0; k < r->n_streams; k++) {
         streams[k] = r->streams[k];
         streams[k].va = 0;
      }
      words = sgx544_vertex_pds(streams, r->n_streams, fprint_doutu_temps(r->vs_temps), vpds,
                                &rows);
      h = sgx_fprint_words(h, vpds, words);
      h = sgx_fprint_u32(h, rows);
      n_state_pds = sgx544_ta_doutu_pds(fprint_doutu_temps(0), state_pds);
      h = sgx_fprint_words(h, state_pds, n_state_pds);
   }

   /* the VDM entries the TA walks (index and PDS addresses zeroed) */
   {
      unsigned dwords = SGX544_PDS_ROW_WORDS * SGX544_TA_DOUTU_PDS_DATA_ROWS;
      unsigned size = DIV_ROUND_UP(block_words, SGX544_VDM_STATE_SIZE_UNIT_DWORDS);
      unsigned in = r->attrs * S544_ATTR_DWORDS +
                    (r->vs_temps + SGX544_DOUTU_TEMPS_PER_UNIT - 1) /
                       SGX544_DOUTU_TEMPS_PER_UNIT * SGX544_DOUTU_TEMPS_PER_UNIT;
      unsigned vs_out = s544_sets_form(r) ? r->vs_out : 0;

      sgx544_vdm_state(SGX544_VDM_TYPE_VAL_STATE, 0, dwords,
                       SGX544_VDM_STATE_RAW_TA_BLOCK, SGX544_VDM_STATE_INDEX_VAL_BLOCK,
                       size, vstate);
      h = sgx_fprint_words(h, vstate, SGX544_VDM_ENTRY_WORDS);
      h = sgx_fprint_u32(h, in);
      /* rows from the vertex PDS builder: 4 data rows per stream + the task row */
      sgx544_vdm_draw_prim(r->prim, r->n_idx, 0, 0, r->n_streams + 1, in, vs_out, vdraw);
      h = sgx_fprint_words(h, vdraw, SGX544_VDM_DRAW_WORDS);
   }
   return h;
}

static void
fprint_log(struct sgxws_ctx *c, uint64_t hash)
{
   c->last_fprint = hash;
   c->n_fprints++;
   fprintf(stderr, "sgx: fprint %016" PRIx64 "\n", hash);
}

/* ------------------------------------------------------------ placing */

/* words placed in a frame ring: the address, 0 if it's full */
static uint32_t
place(struct sgxws_ctx *c, enum sgxws_frame_mem m, const uint32_t *w, unsigned words,
      unsigned min_bytes, uint32_t align)
{
   unsigned bytes = MAX2(words * 4, min_bytes);
   uint32_t *p, va = sgxws_frame_alloc(c, m, bytes, align, &p);

   if (va) {
      memset(p, 0, bytes);
      memcpy(p, w, words * 4);
   }
   return va;
}

/* room for words to be put there later, through *cpu (a growing ring's
 * earlier chunk is not the ring's current one: the pointer, not the address,
 * finds it) */
static uint32_t
reserve(struct sgxws_ctx *c, enum sgxws_frame_mem m, unsigned bytes, uint32_t align,
        uint32_t **cpu)
{
   return sgxws_frame_alloc(c, m, bytes, align, cpu);
}

/* the background's PDS programs' room in a render job, as the blit's
 * (RJ_PDS_ROWS): the kernel reads that many rows */
#define S544_BG_PDS_BYTES (SGX544_RENDER_BG_PDS_ROWS * SGX544_PDS_ROW_WORDS * 4u)
/* what the frame's own PDS programs take of each PDS ring (s544_place_fixed),
 * each at most its bytes and its alignment */
#define S544_FIXED_PDS_PIX_BYTES                                                       \
   (MAX2(SGX544_BG_SECONDARY_WORDS_MAX * 4u, S544_BG_PDS_BYTES) +                      \
    MAX2(SGX544_PRIMARY_WORDS * 4u, S544_BG_PDS_BYTES) + SGX544_PE_WORDS * 4u +        \
    3u * ALIGN_PDS)
#define S544_FIXED_PDS_VTX_BYTES                                                       \
   (2u * SGX544_TA_WK_PDS_WORDS * 4u + SGX544_TA_DOUTU_PDS_WORDS * 4u + 3u * ALIGN_PDS)

/* what the flush places in the general ring for a target of tiling tl: the
 * background block, every core's region array, the tile streams and the
 * object, each at most its bytes and its alignment */
static uint32_t
s544_gen_fixed_bytes(const struct sgxws_ctx *c, const struct sgx544_tiling *tl)
{
   return SGX544_BG_BLOCK_BYTES +
          sgx544_dev_cores(c->dev->info.num_cores) * sgx544_region_core_bytes(tl) +
          tl->tiles_x * tl->tiles_y * SGX544_STREAM_STRIDE_BYTES + SGX544_OBJ_WORDS * 4u +
          4u * ALIGN_BLOCK;
}

/* the frame's own PDS programs' places (s544_fixed_pds); 0 or -ENOMEM */
static int
s544_place_fixed(struct sgxws_ctx *c)
{
   struct sgxws_544 *s = c->s544;
   struct s544_fixed_pds *x = &s->fixed;

   x->secondary = reserve(c, SGXWS_FRAME_PDS_PIX,
                          MAX2(SGX544_BG_SECONDARY_WORDS_MAX * 4, S544_BG_PDS_BYTES), ALIGN_PDS,
                          &x->secondary_cpu);
   x->primary = reserve(c, SGXWS_FRAME_PDS_PIX, MAX2(SGX544_PRIMARY_WORDS * 4, S544_BG_PDS_BYTES),
                        ALIGN_PDS, &x->primary_cpu);
   x->event = reserve(c, SGXWS_FRAME_PDS_PIX, SGX544_PE_WORDS * 4, ALIGN_PDS, &x->event_cpu);
   x->ta_terminate = reserve(c, SGXWS_FRAME_PDS_VTX, SGX544_TA_WK_PDS_WORDS * 4, ALIGN_PDS,
                             &x->ta_terminate_cpu);
   x->ta_update = reserve(c, SGXWS_FRAME_PDS_VTX, SGX544_TA_WK_PDS_WORDS * 4, ALIGN_PDS,
                          &x->ta_update_cpu);
   x->ta_empty = reserve(c, SGXWS_FRAME_PDS_VTX, SGX544_TA_DOUTU_PDS_WORDS * 4, ALIGN_PDS,
                         &x->ta_empty_cpu);
   if (!x->secondary || !x->primary || !x->event || !x->ta_terminate || !x->ta_update ||
       !x->ta_empty)
      return -ENOMEM;
   s->fixed_placed = true;
   return 0;
}

/* What a draw places in each frame ring (an allocation of n bytes at
 * alignment a takes at most n + a: sgxws_frame_alloc), and the words of its
 * pixel programs and state that the placing uses. */
struct s544_draw_bytes {
   uint32_t gen, pds_pix, pds_vtx;
   uint32_t pri[SGX544_PRIMARY_SAMPLED_WORDS_MAX];
   unsigned n_pri, pri_data;
   uint32_t sec[SGX544_PIXEL_SECONDARY_WORDS_MAX];
   unsigned n_sec;
   uint32_t pctl;
   uint32_t tsp; /* the state block's set sizes word, with iterations or samples */
   unsigned n_vertex_pds;
};

/*
 * Room in the frame rings for what a draw places (b; NULL for the flush's
 * own) and for everything the flush places after the draws: the frame's own
 * PDS programs (if not placed yet), its general-ring words, and the stream of
 * n_draws draws, which is one piece. 0, or -ENOSPC when a ring has no more
 * for this frame.
 */
static int
s544_room(struct sgxws_ctx *c, const struct s544_draw_bytes *b, unsigned n_draws)
{
   struct sgxws_544 *s = c->s544;
   struct sgx544_tiling tl;
   uint32_t gen = b ? b->gen : 0, pix = b ? b->pds_pix : 0, vtx = b ? b->pds_vtx : 0;
   uint32_t vdm = SGX544_TA_STREAM_WORDS(n_draws) * 4 + ALIGN_BLOCK;

   /* (a target past the tiling is refused, loudly, by the flush) */
   if (sgx544_tiling(c->rt->w, c->rt->h, c->target.samples, &tl))
      gen += s544_gen_fixed_bytes(c, &tl);
   if (!s->fixed_placed) {
      pix += S544_FIXED_PDS_PIX_BYTES;
      vtx += S544_FIXED_PDS_VTX_BYTES;
   }
   if (sgxws_frame_room(c, SGXWS_FRAME_GEN, gen) || sgxws_frame_room(c, SGXWS_FRAME_PDS_PIX, pix) ||
       sgxws_frame_room(c, SGXWS_FRAME_PDS_VTX, vtx) || sgxws_frame_room(c, SGXWS_FRAME_VDM, vdm))
      return -ENOSPC;
   return 0;
}

/*
 * A frame past its rings' room: the draws so far are rendered, and the rest
 * go on in a new frame of the same target, whose background loads the
 * target's color. The draw being recorded keeps the frame's shared buffers.
 * Depth is not kept: the new render starts from the frame's depth clear, if
 * it had one. 0 or -errno.
 */
static int
s544_split(struct sgxws_ctx *c)
{
   struct sgxws_544 *s = c->s544;
   struct sgxws_rt *rt = c->rt;
   struct sgxws_target t = c->target;
   unsigned n_use = c->n_use;
   char use[sizeof(c->use)];
   float depth = s->depth;
   bool depth_write = s->depth_write;
   int e;

   if (!s->told_split)
      mesa_logw("sgx: SGX544: a frame of %u draws is past what its rings or the code heaps hold: it "
                "is split, the draws so far rendered and the rest in a render that loads the target's "
                "color",
                s->n_draws);
   s->told_split = true;
   /* the depth so far is stored and loaded back, where the target has a buffer for it */
   const bool keeps_depth = t.zls_va != 0;

   if (!keeps_depth && s->depth_used && !s->told_split_depth)
      mesa_loge("sgx: SGX544: a split frame's depth is NOT KEPT: the draws after the split are "
                "tested against the depth clear alone");
   s->told_split_depth |= !keeps_depth && s->depth_used;
   if ((!t.tex544[SGX544_TEX_T2_INDEX] || s->knobs.no_load) && !s->told_split_no_load) {
      mesa_loge("sgx: SGX544: a split frame's target can't be loaded back: the draws before the "
                "split are NOT KEPT");
      s->told_split_no_load = true;
   }
   c->room_flushes++;
   /* (freed now, their places are free once this render is done) */
   cached_code_drop(c, true);
   memcpy(use, c->use, sizeof(use));
   t.zls_load = keeps_depth;
   t.split_load_only = false;
   if ((e = sgxws_flush(c, 0)) || (e = sgxws_begin(c, rt, &t)))
      return e;
   memcpy(c->use, use, sizeof(use));
   c->n_use = n_use;
   if (!keeps_depth) {
      s->depth = depth;
      s->depth_write = depth_write;
   }
   return 0;
}

/* room in the frame's draw arrays for one more draw */
static bool
s544_draws_room(struct sgxws_544 *s)
{
   unsigned cap = s->draws_cap ? s->draws_cap * 2 : S544_DRAWS_FIRST_CAP;
   struct s544_draw *d;
   struct sgx544_ta_draw *t;

   if (s->n_draws < s->draws_cap)
      return true;
   if (!(d = realloc(s->draws, cap * sizeof(*d))))
      return false;
   s->draws = d;
   if (!(t = realloc(s->ta_draws, cap * sizeof(*t))))
      return false;
   s->ta_draws = t;
   s->draws_cap = cap;
   return true;
}

/* a draw that had room made for it, yet didn't get it: a bug, said */
static int
s544_not_drawn(struct sgxws_ctx *c, const char *what)
{
   mesa_loge("sgx: SGX544: no room in the frame rings for %s, though room was made for it: "
             "the draw is NOT DRAWN", what);
   return -ENOMEM;
}

/* a pixel program's words placed, or the address of the frame's last one of
 * the same words */
static uint32_t
s544_place_pixel(struct sgxws_ctx *c, struct s544_last_pds *last, const uint32_t *w, unsigned n)
{
   uint32_t va;

   if (last->n == n && words_equal(last->w, w, n))
      return last->va;
   va = place(c, SGXWS_FRAME_PDS_PIX, w, n, 0, ALIGN_PDS);
   if (va) {
      memcpy(last->w, w, n * sizeof(*w));
      last->n = n;
      last->va = va;
   }
   return va;
}

/*
 * What draw r places, and the words of its pixel programs and its window:
 * the primary, the secondary of its sa values, the pixel control word and the
 * set sizes; its TA PDS programs' sizes. count vertices. 0, or -errno for a
 * draw this core doesn't draw (logged).
 */
static int
s544_draw_bytes(struct sgxws_ctx *c, const struct s544_draw *r, unsigned count,
                struct s544_draw_bytes *b)
{
   struct sgxws_544 *s = c->s544;
   const unsigned i = s->n_draws; /* the draw's number, for the logs */
   uint32_t task_w0 = sgx544_doutu_w0(&s->code, r->use_fs,
                                      r->fs_temps + s->knobs.doutu_temps_extra);
   struct sgx544_vertex_stream streams[SGX544_TA_STREAMS_MAX];
   uint32_t vpds[SGX544_VERTEX_PDS_WORDS_MAX];
   unsigned pa_regs = 0, rows, in;

   memset(b, 0, sizeof(*b));
   b->n_pri = SGX544_PRIMARY_WORDS;
   b->pri_data = SGX544_PRIMARY_DATA_ROWS * SGX544_PDS_ROW_WORDS;
   for (unsigned k = 0; k < r->n_iters; k++)
      pa_regs += r->iters[k].comps;
   if (!r->n_samples && r->pa_used > pa_regs)
      pa_regs = r->pa_used;
   if (r->n_samples && r->n_iters > 1) {
      /* plain iterations, then the last one's DOUTI with the sample, the texel F32 after them;
       * a dependent read's pairs past it (pa_used) */
      pa_regs = MAX2(r->sample_regs, r->pa_used);
      b->n_pri = sgx544_primary_merged(task_w0, r->iters, r->n_iters - 1, &r->samples[0], b->pri,
                                       &b->pri_data);
      if (!b->n_pri) {
         mesa_loge("sgx: SGX544: a fragment program's %u iterations beside a sample are out of "
                   "range: not drawn", r->n_iters);
         return -EINVAL;
      }
   } else if (r->n_samples) {
      /* a sample's texel is one pa register (packed U8) */
      pa_regs = MAX2(r->sample_regs, r->pa_used);
      b->n_pri = sgx544_primary_sampled(task_w0, r->samples, r->n_samples, b->pri, &b->pri_data);
      if (!b->n_pri) {
         mesa_loge("sgx: SGX544: a fragment program's %u samples are out of range: not drawn",
                   r->n_samples);
         return -EINVAL;
      }
   } else if (r->n_iters) {
      /* a DOUTI a set, each landing after the last, no sample */
      b->n_pri = sgx544_primary_iterated(task_w0, r->iters, r->n_iters, b->pri);
      if (!b->n_pri) {
         mesa_loge("sgx: SGX544: a fragment program's %u iterations are out of range "
                   "(at most %u sets): not drawn", r->n_iters, SGX544_PRIMARY_ITER_DOUTIS_MAX);
         return -EINVAL;
      }
   } else {
      sgx544_primary_untextured(task_w0, b->pri);
   }
   if (r->n_sa) {
      /* the draw's own secondary: its values into sa, then the nop task (b17 of the pixel
       * control says there is one) */
      b->n_sec = sgx544_pixel_secondary_regs(r->sa, r->sa_reg, r->n_sa,
                                             sgx544_doutu_w0(&s->code,
                                                             s->sec_end ? s->use_end : s->use_nop,
                                                             0),
                                             b->sec);
      if (!b->n_sec) {
         mesa_loge("sgx: SGX544: a pixel secondary of %u values: not drawn", r->n_sa);
         return -EINVAL;
      }
   }

   unsigned win_temps = s544_window_temps(&s->knobs, r->fs_temps, pa_regs);
   unsigned pctl_iters = r->n_samples && r->n_iters > 1 ? r->n_iters + 1
                         : r->n_samples ? (r->samples[0].iterate && !r->samples[0].iter_f16 ? 2 : 1)
                                        : r->n_iters;

   if (!sgx544_pctl_iterated(win_temps, pa_regs, pctl_iters, &b->pctl)) {
      mesa_loge("sgx: SGX544: a fragment program of %u temporaries and %u iterated "
                "registers is past the pixel task's window: not drawn", r->fs_temps, pa_regs);
      return -E2BIG;
   }
   b->pctl = s544_pctl_b25(&s->knobs, b->pctl, pctl_iters);
   if (r->n_sa)
      b->pctl |= SGX544_PCTL_SECONDARY_FLAG;
   if (s544_debug_draw())
      /* SGX_DEBUG=draw: the window and its word, and whether its low bits are a guess */
      mesa_logi("sgx: SGX544: draw %u pixel window %u registers (%u temporaries, %u pa, %u "
                "DOUTIs), control word 0x%08x%s",
                i, (unsigned)FIELD_GET(SGX544_PCTL_WINDOW_MASK, b->pctl) *
                      SGX544_PCTL_WINDOW_REGS_PER_UNIT,
                r->fs_temps, pa_regs, pctl_iters, b->pctl,
                sgx544_pctl_window_provisional(win_temps, pa_regs, pctl_iters) ? " (provisional)"
                                                                               : "");
   if (s->knobs.pctl_or || s->knobs.pctl_clear) {
      b->pctl = (b->pctl & ~s->knobs.pctl_clear) | s->knobs.pctl_or;
      mesa_logi("sgx: SGX544: pixel control word 0x%08x (SGX_FS_PCTL_OR, SGX_FS_PCTL_CLEAR)",
                b->pctl);
   }
   if (s544_sets_form(r) && !sgx544_ta_sets(r->set_comps, r->n_sets, &b->tsp)) {
      mesa_loge("sgx: SGX544: a vertex program set size with no TA code: not drawn");
      return -EINVAL;
   }

   /* the vertex PDS program's size (its words don't change it), and the vertex task's window,
    * as the TA stage refuses them (sgx544_frame_ta) */
   for (unsigned k = 0; k < r->n_streams; k++)
      streams[k] = r->streams[k];
   b->n_vertex_pds = sgx544_vertex_pds(streams, r->n_streams, 0, vpds, &rows);
   in = r->attrs * S544_ATTR_DWORDS +
        DIV_ROUND_UP(r->vs_temps, SGX544_DOUTU_TEMPS_PER_UNIT) * SGX544_DOUTU_TEMPS_PER_UNIT;
   if (!b->n_vertex_pds || in > SGX544_VDM_DRAW_WINDOW_REGS_MAX ||
       r->n_idx > SGX544_VDM_DRAW_W0_COUNT_MASK) {
      mesa_loge("sgx: SGX544: a draw of %u attributes, %u vertex temporaries (a window of %u "
                "registers, at most %u) and %u indices: not drawn",
                r->attrs, r->vs_temps, in, SGX544_VDM_DRAW_WINDOW_REGS_MAX, r->n_idx);
      return -E2BIG;
   }

   /* (fetched: nothing copied but the indices a draw hands over) */
   b->gen = (r->fetched ? 0 : count * r->stride + ALIGN_DMA) +
            (r->idx_va ? 0 : r->n_idx * SGX544_INDEX_BYTES + ALIGN_DMA);
   b->pds_pix = b->n_pri * 4 + ALIGN_PDS + (b->n_sec ? b->n_sec * 4 + ALIGN_PDS : 0);
   b->pds_vtx = SGX544_TA_DOUTU_PDS_WORDS * 4 + ALIGN_PDS + b->n_vertex_pds * 4 + ALIGN_PDS;
   return 0;
}

/* Draw r's programs and state, placed (s544_draw_bytes made b, s544_room the
 * room): its pixel programs, its state block's task, its TA PDS programs'
 * places. i is its number in the frame. 0 or -errno (logged). */
static int
s544_place_draw(struct sgxws_ctx *c, struct s544_draw *r, const struct s544_draw_bytes *b,
                unsigned i)
{
   struct sgxws_544 *s = c->s544;
   uint32_t pds[SGX544_OBJ_PDS_WORDS], block[SGX544_TA_BLOCK_WORDS];
   uint32_t task[SGX544_TA_STATE_TASK_WORDS], pri_va;
   unsigned n;

   pri_va = s544_place_pixel(c, &s->last_pri, b->pri, b->n_pri);
   if (!pri_va)
      return s544_not_drawn(c, "its pixel program");
   pds[SGX544_OBJ_SECONDARY_WORD] = sgx544_pds_state_word(s->fixed.secondary);
   if (b->n_sec) {
      uint32_t sva = s544_place_pixel(c, &s->last_sec, b->sec, b->n_sec);

      if (!sva)
         return s544_not_drawn(c, "its pixel secondary");
      pds[SGX544_OBJ_SECONDARY_WORD] = sgx544_pixel_secondary_word(sva, r->n_sa);
      if (s544_debug_draw()) {
         /* SGX_DEBUG=draw: the secondary, where it went and what it loads */
         mesa_logi("sgx: SGX544: draw %u pixel secondary at 0x%08x (state word 0x%08x), %u words:",
                   i, sva, pds[SGX544_OBJ_SECONDARY_WORD], b->n_sec);
         for (unsigned k = 0; k < b->n_sec; k++)
            mesa_logi("sgx: SGX544:   %3u: %08x", k, b->sec[k]);
         for (unsigned k = 0; k < r->n_sa; k++)
            mesa_logi("sgx: SGX544:   sa%u = 0x%08x", r->sa_reg[k], r->sa[k]);
         if (c->spill_bo.impl)
            mesa_logi("sgx: SGX544:   spill scratch at 0x%08x, %u bytes", c->spill_bo.va, c->spill_bytes);
      }
   }
   pds[SGX544_OBJ_PCTL_WORD] = b->pctl;
   pds[SGX544_OBJ_PRIMARY_WORD] = r->n_samples ? sgx544_pds_sized_word(pri_va, b->pri_data)
                                               : sgx544_pds_iterated_word(pri_va, r->n_iters);
   memcpy(r->tskip_pds, pds, sizeof(r->tskip_pds));
   sgx544_ta_block(pds, r->viewport, r->cull, block);
   block[SGX544_TA_BLOCK_ISPA_WORD] = r->isp.ispa;
   if (s544_sets_form(r)) {
      /* the vertex program's sets go through as they are, sized by the set sizes word (and a
       * point draw's size after them) */
      block[SGX544_TA_BLOCK_OUTSEL_WORD] = s544_outsel(&s->knobs, r);
      block[SGX544_TA_BLOCK_TSP_WORD] = b->tsp;
      if (s->knobs.vary_dump) {
         fprintf(stderr, "sgx vary: draw %u: vs_out %u, %u sets (", i, r->vs_out, r->n_sets);
         for (unsigned k = 0; k < r->n_sets; k++)
            fprintf(stderr, " %u", r->set_comps[k]);
         fprintf(stderr, " ), TA set sizes 0x%08x, outsel 0x%08x; primary",
                 block[SGX544_TA_BLOCK_TSP_WORD], block[SGX544_TA_BLOCK_OUTSEL_WORD]);
         for (unsigned k = 0; k < b->n_pri; k++)
            fprintf(stderr, " %08x", b->pri[k]);
         fprintf(stderr, "\n");
      }
   }
   /* SGX544_DRAW_BLOCK=<word>:<hex>[,<word>+<hex>...] (a probe tool): those words of a line or
    * point draw's block (SGX544_TA_BLOCK_* numbering) replaced (:) or ORed with the value (+) */
   if (r->prim != SGX544_VDM_DRAW_PRIM_VAL_TRIANGLES && s->knobs.draw_block) {
      const char *p = s->knobs.draw_block;

      while (p && *p) {
         char *end;
         unsigned w = (unsigned)strtoul(p, &end, 10);
         char op = *end;

         if (op != ':' && op != '+')
            break;
         uint32_t v = (uint32_t)strtoul(end + 1, &end, 16);

         if (w < SGX544_TA_BLOCK_WORDS)
            block[w] = op == '+' ? block[w] | v : v;
         p = *end == ',' ? end + 1 : NULL;
      }
   }
   /* the block as the TA takes it: the stencil groups in (sgx544_ta_block_isp) */
   uint32_t isp_block[SGX544_TA_BLOCK_WORDS_MAX];
   unsigned isp_words = sgx544_ta_block_isp(block, &r->isp, isp_block);

   /* a draw whose state but its programs is the last draw's sends the PDS group alone
    * (round 34); the frame's first draw the whole block */
   if (i && sgx544_ta_block_same_state(isp_block, isp_words, s->last_block,
                                       s->last_block_words)) {
      uint32_t short_block[SGX544_TA_SHORT_BLOCK_WORDS];

      sgx544_ta_short_block(isp_block, short_block);
      r->block_words = SGX544_TA_SHORT_BLOCK_WORDS;
      /* (the task's words assembled only when the cache hasn't it) */
      if (!(r->use_state = cached_find(c, true, short_block, r->block_words))) {
         n = sgx544_ta_state_task(short_block, r->block_words, task);
         r->use_state = cached_code(c, true, short_block, r->block_words, task, n);
      }
   } else {
      r->block_words = isp_words;
      if (!(r->use_state = cached_find(c, true, isp_block, r->block_words))) {
         n = sgx544_ta_state_task(isp_block, r->block_words, task);
         r->use_state = cached_code(c, true, isp_block, r->block_words, task, n);
      }
   }
   if (!r->use_state) {
      mesa_loge("sgx: SGX544: a draw's state task didn't assemble or load: NOT DRAWN");
      return -ENOMEM;
   }
   r->pds_state = reserve(c, SGXWS_FRAME_PDS_VTX, SGX544_TA_DOUTU_PDS_WORDS * 4, ALIGN_PDS,
                          &r->pds_state_cpu);
   r->pds_vertex = reserve(c, SGXWS_FRAME_PDS_VTX, b->n_vertex_pds * 4, ALIGN_PDS,
                           &r->pds_vertex_cpu);
   if (!r->pds_state || !r->pds_vertex)
      return s544_not_drawn(c, "its vertex programs");
   r->n_vertex_pds = b->n_vertex_pds;
   memcpy(s->last_block, isp_block, isp_words * sizeof(*isp_block));
   s->last_block_words = isp_words;
   return 0;
}

/* a draw's pixels into the frame's extent: its clip (the scissor and the viewport's rectangle;
 * GL draws nothing past them), or every pixel without its state */
static void
s544_add_drawn(struct sgxws_544 *s, const struct sgxws_state *st)
{
   struct sgxws_rect *d = &s->drawn;

   if (!st) {
      s->drawn_all = true;
      return;
   }
   if (d->x1 <= d->x0 || d->y1 <= d->y0) {
      *d = st->clip;
      return;
   }
   d->x0 = MIN2(d->x0, st->clip.x0);
   d->y0 = MIN2(d->y0, st->clip.y0);
   d->x1 = MAX2(d->x1, st->clip.x1);
   d->y1 = MAX2(d->y1, st->clip.y1);
}

static_assert(SGXWS_SGX544_4X_PX_MAX == SGX544_TARGET_PX_MAX_4X, "the driver refuses what the tiling does");
static_assert(SGXWS_TILE_MASK_TILE_PX == SGX544_TILE_PX, "a tile mask's bit is a render tile");
static_assert(SGX544_OBJ_PDS_WORDS == SGXWS_TSKIP_PDS_WORDS &&
                 SGX544_OBJ_SECONDARY_WORD == SGXWS_TSKIP_PDS_SECONDARY &&
                 SGX544_OBJ_PCTL_WORD == SGXWS_TSKIP_PDS_PCTL &&
                 SGX544_OBJ_PRIMARY_WORD == SGXWS_TSKIP_PDS_PRIMARY,
              "SGX_TSKIP takes an object's PDS words in their order");

/*
 * The tiles a render walks into *m: those its draws reach (all, when the frame clears or its
 * background doesn't load the target), within the target's damage when it has one.  False
 * when that is every tile.
 */
static bool
s544_keep(struct sgxws_ctx *c, bool load, struct sgxws_tile_mask *m)
{
   struct sgxws_544 *s = c->s544;
   bool all = s->drawn_all || !load;

   if (!s->knobs.region_keep ||
       c->rt->w > SGXWS_TILE_MASK_ROW_TILES * SGXWS_TILE_MASK_TILE_PX ||
       c->rt->h > SGXWS_TILE_MASK_ROWS * SGXWS_TILE_MASK_TILE_PX || (all && !c->target.partial))
      return false;
   if (all) {
      *m = c->target.damage;
      return true;
   }
   memset(m, 0, sizeof(*m));
   sgxws_tile_mask_add_rect(m, s->drawn.x0, s->drawn.y0, s->drawn.x1, s->drawn.y1);
   if (c->target.partial)
      for (unsigned i = 0; i < SGXWS_TILE_MASK_WORDS; i++)
         m->words[i] &= c->target.damage.words[i];
   return true;
}

/* the fetch buffer: its defaults and its in-order indices (S544_FETCH_*), made once */
static bool
s544_fetch_bo(struct sgxws_ctx *c)
{
   struct sgxws_544 *s = c->s544;
   uint16_t *ident;

   if (s->fetch_bo.impl)
      return true;
   if (sgxws_bo_alloc(c->dev, &s->fetch_bo, SGXWS_MEM_VERTEX, S544_FETCH_BO_BYTES,
                      S544_FETCH_BO_ALIGN_BYTES)) {
      memset(&s->fetch_bo, 0, sizeof(s->fetch_bo));
      return false;
   }
   memset(s->fetch_bo.map, 0, S544_FETCH_DEFAULTS_BYTES);
   /* n components fetched: the rest (4 - n of them) from n x 16 bytes, its last one 1 */
   for (unsigned n = 0; n < S544_ATTR_DWORDS; n++)
      s->fetch_bo.map[(n * S544_FETCH_DEFAULT_STEP_BYTES) / sizeof(uint32_t) +
                      (S544_ATTR_DWORDS - 1 - n)] = S544_F32_ONE_BITS;
   ident = (uint16_t *)((uint8_t *)s->fetch_bo.map + S544_FETCH_IDENT_OFFSET);
   for (unsigned i = 0; i < S544_FETCH_IDENT_COUNT; i++)
      ident[i] = (uint16_t)i;
   return true;
}

/* A draw's fetches (each a buffer's bytes in device memory) as r's vertex DMAs: a fetch whose
 * last vec4 has fewer than 4 components, with defaults, gets a second DMA of the rest from the
 * fetch buffer.
 * Its indices: where they are (idx_va), the draw's own (copied when placed), or the fetch
 * buffer's in-order ones. 0 or -errno. */
static int
s544_fetch_streams(struct sgxws_ctx *c, const struct sgxws_draw *d, struct s544_draw *r)
{
   struct sgxws_544 *s = c->s544;
   unsigned n = 0;

   if (d->n_blocks || !s544_fetch_bo(c)) {
      mesa_loge("sgx: SGX544: a draw's fetches %s: not drawn",
                d->n_blocks ? "from copied blocks" : "without the fetch buffer");
      return -EINVAL;
   }
   for (unsigned i = 0; i < d->n_fetch; i++) {
      const struct sgxws_fetch *f = &d->fetch[i];
      /* (a fetch of several attributes, each a whole vec4 but the last: its rest the defaults) */
      const unsigned rem = f->dwords % S544_ATTR_DWORDS;
      bool pad = f->defaults && rem;

      if (f->block || !f->dwords || f->dwords > SGX544_PDS_DOUTD_DWORDS_MAX ||
          n + 1 + pad > SGX544_TA_STREAMS_MAX) {
         mesa_loge("sgx: SGX544: a draw of %u fetches (fetch %u: %u dwords): not drawn",
                   d->n_fetch, i, f->dwords);
         return -E2BIG;
      }
      /* an index op: the AND (the shift has no form on this core yet) */
      if (f->idx_op != SGXWS_IDX && (f->idx_op != SGXWS_IDX_AND || !f->idx_arg)) {
         mesa_loge("sgx: SGX544: a fetch with index op %u: not drawn", f->idx_op);
         return -EINVAL;
      }
      r->streams[n++] = (struct sgx544_vertex_stream){
         .va = f->va, .stride = f->stride, .dwords = f->dwords, .reg = f->reg,
         .index_mask = f->idx_op == SGXWS_IDX_AND ? f->idx_arg : 0,
      };
      if (pad)
         r->streams[n++] = (struct sgx544_vertex_stream){
            .va = s->fetch_bo.va + rem * S544_FETCH_DEFAULT_STEP_BYTES,
            .stride = 0,
            .dwords = S544_ATTR_DWORDS - rem,
            .reg = f->reg + f->dwords,
         };
   }
   r->n_streams = n;
   r->fetched = true;
   if (d->idx_va)
      r->idx_va = d->idx_va;
   else if (!d->indices)
      r->idx_va = s->fetch_bo.va + S544_FETCH_IDENT_OFFSET;
   return 0;
}

static int s544_record(struct sgxws_ctx *c, const struct sgxws_draw *d, bool object);

/* the rectangle a draw of state st reaches is the whole target (no state: the whole target) */
static bool
s544_clip_all(const struct sgxws_ctx *c, const struct sgxws_state *st)
{
   return !st || (!st->clip.x0 && !st->clip.y0 && st->clip.x1 >= c->rt->w &&
                  st->clip.y1 >= c->rt->h);
}

/* the render's visible bits are set over the pixels a draw of state st reaches, and only there */
static bool
s544_vis_is(const struct sgxws_ctx *c, const struct sgxws_state *st)
{
   const struct sgxws_544 *s = c->s544;

   if (s544_clip_all(c, st))
      return s->vis_all;
   return !s->vis_all && !memcmp(&s->vis, &st->clip, sizeof(s->vis));
}

/*
 * One pass-type-3 object over the target's pixels [x0, x1) x [y0, y1) (SGX544_ISPC_FUNC_VAL_
 * VISIBLE_*: set or reset the visible bits there). Its vertices are clip coordinates through
 * the full target's viewport, two triangles; it writes no color, depth or stencil. The
 * frame's extent (s544_add_drawn) takes clip, the pixels of the draw it is made for.
 */
static int
s544_visible_object(struct sgxws_ctx *c, unsigned func, float x0, float y0, float x1, float y1,
                    const struct sgxws_rect *clip)
{
   struct sgxws_544 *s = c->s544;
   const float w = (float)c->rt->w, h = (float)c->rt->h;
   /* x and y in clip coordinates: the viewport below maps them back to these pixels */
   const float cx0 = 2.0f * x0 / w - 1.0f, cx1 = 2.0f * x1 / w - 1.0f;
   const float cy0 = 2.0f * y0 / h - 1.0f, cy1 = 2.0f * y1 / h - 1.0f;
   const float verts[SGX544_VISIBLE_OBJ_VERTICES][SGX544_VISIBLE_POS_DWORDS] = {
      {cx0, cy0, 0.0f, 1.0f}, {cx1, cy0, 0.0f, 1.0f}, {cx0, cy1, 0.0f, 1.0f},
      {cx1, cy0, 0.0f, 1.0f}, {cx1, cy1, 0.0f, 1.0f}, {cx0, cy1, 0.0f, 1.0f},
   };
   struct sgxws_state st = {
      .pass_type = SGX544_ISPA_PASS_TYPE_VAL_VIEWPORT_GENERATE,
      .vp_scale = {w / 2.0f, h / 2.0f, DEPTH_RANGE_HALF},
      .vp_translate = {w / 2.0f, h / 2.0f, DEPTH_RANGE_HALF},
      .clip = *clip,
      .stencil = true,
      .ispc = {FIELD_PREP(SGX544_ISPC_FUNC_MASK, func)},
   };
   struct sgxws_draw d = {
      .prim = SGXWS_TRIANGLES,
      .count = SGX544_VISIBLE_OBJ_VERTICES,
      .verts = (const uint32_t *)verts,
      .vs = &s->vis_vs,
      .fs = &s->vis_fs,
      .state = &st,
   };

   return s544_record(c, &d, true);
}

/*
 * Make the render's visible bits the pixels a draw of state st reaches (STATE.md "Scissor and
 * partial viewports"; sgx544-a31.md "Partial viewports and the scissor"): reset over the whole
 * target, then set over the rectangle; back to the whole target, one set over it. A frame
 * split between the objects starts a render with every bit set, so both go again there.
 */
static int
s544_visible(struct sgxws_ctx *c, const struct sgxws_state *st)
{
   struct sgxws_544 *s = c->s544;
   const struct sgxws_rect all = {0, 0, c->rt->w, c->rt->h};
   const struct sgxws_rect *r = s544_clip_all(c, st) ? &all : &st->clip;
   int e = 0;

   for (unsigned tries = 0; tries < S544_VISIBLE_TRIES; tries++) {
      unsigned renders = s->renders;

      if (r != &all &&
          (e = s544_visible_object(c, SGX544_ISPC_FUNC_VAL_VISIBLE_RESET, 0.0f, 0.0f,
                                   (float)all.x1, (float)all.y1, r)))
         return e;
      if ((e = s544_visible_object(c, SGX544_ISPC_FUNC_VAL_VISIBLE_SET, (float)r->x0,
                                   (float)r->y0, (float)r->x1, (float)r->y1, r)))
         return e;
      if (s->renders == renders) {
         s->vis_all = r == &all;
         s->vis = *r;
         return 0;
      }
   }
   mesa_loge("sgx: SGX544: the visible-bit objects split the frame again: the draw may reach "
             "pixels outside its viewport or scissor");
   return 0;
}

int
sgxws_544_draw(struct sgxws_ctx *c, const struct sgxws_draw *d)
{
   int e;

   if ((e = sgxws_544_bias_unit(c, d->state)))
      return e;
   if (!s544_vis_is(c, d->state) && (e = s544_visible(c, d->state)))
      return e;
   return s544_record(c, d, false);
}

/* a draw recorded (object: one of s544_visible's, which keeps the visible bits as they are) */
static int
s544_record(struct sgxws_ctx *c, const struct sgxws_draw *d, bool object)
{
   struct sgxws_544 *s = c->s544;
   const struct sgxws_prog *vs = d->vs, *fs = d->fs;
   struct s544_draw rd, *r = &rd;
   unsigned attrs, n_idx;
   int e;

   if (!vs || !fs || !vs->code || !fs->code ||
       (d->prim != SGXWS_TRIANGLES && d->prim != SGXWS_LINES && d->prim != SGXWS_POINTS) ||
       (!d->verts && !d->n_fetch) || !vs->attr_dwords || vs->attr_dwords % 4) {
      mesa_loge("sgx: SGX544: only triangle, line and point lists of compiled programs from "
                "vertices in memory are drawn");
      return 0;
   }
   /* the list's vertices a primitive */
   const unsigned per_prim = d->prim == SGXWS_TRIANGLES ? S544_TRIANGLE_VERTICES
                             : d->prim == SGXWS_LINES   ? S544_LINE_VERTICES
                                                        : S544_POINT_VERTICES;

   attrs = vs->attr_dwords / 4;
   n_idx = d->indices || d->idx_va ? d->n_indices : d->count;
   if (attrs > SGX544_TA_ATTRS_MAX || n_idx < per_prim || n_idx % per_prim) {
      mesa_loge("sgx: SGX544: a draw of %u attributes, %u indices: not drawn", attrs, n_idx);
      return 0;
   }
   *r = (struct s544_draw){
      .use_vertex = vs->code, .use_fs = fs->code,
      .vs_temps = vs->temps, .fs_temps = fs->temps,
      .stride = vs->attr_dwords * 4, .attrs = attrs, .n_idx = n_idx,
      .vs_out = vs->out_dwords, .n_iters = fs->n_iter544,
      .prim = d->prim == SGXWS_LINES    ? SGX544_VDM_DRAW_PRIM_VAL_LINES
              : d->prim == SGXWS_POINTS ? SGX544_VDM_DRAW_PRIM_VAL_POINTS
                                        : SGX544_VDM_DRAW_PRIM_VAL_TRIANGLES,
      .psize = d->prim == SGXWS_POINTS && vs->point_size,
   };
   if (d->prim != SGXWS_TRIANGLES)
      r->prim = s544_knob_hex(s->knobs.vdm_prim_set, s->knobs.vdm_prim, r->prim);
   if (d->prim == SGXWS_POINTS && !vs->point_size) {
      /* (st gives every point draw's vertex program a size: sgx_usse2_specialize) */
      mesa_loge("sgx: SGX544: a point draw whose vertex program writes no point size: not drawn");
      return 0;
   }
   if (d->n_fetch) {
      /* each fetch where it is, then what its vec4 leaves out (the fetch buffer's defaults) */
      if ((e = s544_fetch_streams(c, d, r)))
         return e;
   } else {
      /* an attribute a stream; more attributes than streams: their vertices are copied side by
       * side, so each stream fetches as many as it takes */
      const unsigned per = DIV_ROUND_UP(attrs, SGX544_TA_STREAMS_MAX);

      for (unsigned k = 0; k < attrs; k += per)
         r->streams[r->n_streams++] = (struct sgx544_vertex_stream){
            .stride = r->stride,
            .dwords = S544_ATTR_DWORDS * MIN2(per, attrs - k),
            .reg = S544_ATTR_DWORDS * k,
         };
   }
   /* the depth test, the cull and the viewport; a draw with no state has
    * none and the target's whole viewport */
   r->isp = (struct sgx544_isp){
      .ispa = sgx544_ispa(SGX544_ISPA_DCMP_VAL_ALWAYS, false),
      .ispb = SGX544_OBJ_ISP_RAW_B_CLEAR,
   };
   if (d->state) {
      const struct sgxws_state *st = d->state;

      if (st->depth_func)
         r->isp.ispa = sgx544_ispa(st->depth_func - SGXWS_NEVER, st->depth_write);
      if (st->pass_type)
         r->isp.ispa = (r->isp.ispa & ~SGX544_ISPA_PASS_TYPE_MASK) |
                   FIELD_PREP(SGX544_ISPA_PASS_TYPE_MASK, st->pass_type);
      /* a color mask of 0 (a stencil or depth only pass): no color write. A partial mask
       * is not applied yet. (Not a program that writes its depth: with b21 the hardware runs
       * no pixel task for it, so its depthf never writes, sgx544-a31.md "No color write and
       * a depth feedback program") */
      if (!st->color_mask && !fs->depth544)
         r->isp.ispa |= SGX544_ISPA_NO_COLOR_FLAG;
      /* the stencil test (sgx_draw.c build_stencil: the words, the faces' order) */
      if (st->stencil) {
         r->isp.stencil = true;
         r->isp.two_sided = st->two_sided;
         for (unsigned f = 0; f < (st->two_sided ? 2u : 1u); f++) {
            r->isp.ispc[f] = st->ispc[f];
            r->isp.ref[f] = st->stencil_ref[f];
         }
      }
      if (st->depth_bias)
         r->isp.ispb = sgx544_ispb((int)st->bias_factor, st->bias_units);
      sgx544_isp_vis(&r->isp, st->vis);
      /* (lines and points are not culled) */
      r->cull = d->prim == SGXWS_TRIANGLES ? mte_cull(st) : SGX544_TA_BLOCK_MTE_CULL_VAL_NONE;
      sgx544_ta_viewport(st->vp_scale, st->vp_translate, r->viewport);
   } else {
      const float scale[3] = {c->rt->w / 2.0f, c->rt->h / 2.0f, DEPTH_RANGE_HALF};
      const float translate[3] = {c->rt->w / 2.0f, c->rt->h / 2.0f, DEPTH_RANGE_HALF};

      sgx544_ta_viewport(scale, translate, r->viewport);
   }
   /* the object type (a line's or a point's) */
   s544_prim_isp(&s->knobs, d->prim, d->state ? d->state->line_width : 1.0f, &r->isp);
   /* SGX544_DRAW_ISPA, SGX544_DRAW_ISPB: debug overrides of the draw's ISP A word (pass type,
    * depth compare and write) and its ISP B word (a probe tool) */
   if (s->knobs.ispa_set)
      r->isp.ispa = s->knobs.ispa;
   /* SGX544_PROBE_DISCARD_PASS: a discarding program's draw in that pass type (the depthf probe) */
   if (s->knobs.probe_discard_pass_set && fs->kill544)
      r->isp.ispa = (r->isp.ispa & ~SGX544_ISPA_PASS_TYPE_MASK) |
                    FIELD_PREP(SGX544_ISPA_PASS_TYPE_MASK, s->knobs.probe_discard_pass);
   if (s->knobs.ispb_set)
      r->isp.ispb = s->knobs.ispb;
   if (fs->n_iter544 > SGXWS_544_ITERS_MAX) {
      mesa_loge("sgx: SGX544: a fragment program of %u iterations: not drawn", fs->n_iter544);
      return 0;
   }
   if (fs->n_sample544) {
      /* a program that samples iterates nothing else, but for varyings beside one sample: the
       * last one's DOUTI also samples (round 47), the others are plain DOUTIs before it
       * (sgx544_primary_merged) */
      bool mixed = fs->n_iter544 >= 1 && fs->n_iter544 <= SGX544_PRIMARY_DOUTIS_MAX &&
                   (fs->n_sample544 == 1 || s544_two_samples(fs));

      if ((fs->n_iter544 && !mixed) || fs->n_sample544 > SGX544_PDS_SAMPLES_MAX || !d->tex) {
         mesa_loge("sgx: SGX544: a fragment program of %u samples and %u iterations: not drawn",
                   fs->n_sample544, fs->n_iter544);
         return 0;
      }
      r->n_samples = fs->n_sample544;
      for (unsigned k = 0; k < r->n_samples; k++) {
         r->samples[k].set = fs->sample544[k].set;
         r->samples[k].proj = fs->sample544[k].proj;
         r->samples[k].cube = fs->sample544[k].cube;
         r->samples[k].f16 = fs->sample544[k].regs == SGX544_SAMPLE_F16_REGS;
         r->samples[k].f32 = fs->sample544[k].regs == SGX544_SAMPLE_F32_REGS;
         r->sample_regs += fs->sample544[k].regs ? fs->sample544[k].regs : 1;
         memcpy(r->samples[k].tex, d->tex[k], sizeof(r->samples[k].tex));
      }
      if (mixed) {
         const struct sgxws_iter544 *it = &fs->iter544[fs->n_iter544 - 1];

         r->samples[0].iterate = true;
         r->samples[0].iter_f16 = it->f16;
         r->samples[0].iter_set = it->set;
         r->samples[0].iter_comps = it->comps;
         for (unsigned k = 0; k < fs->n_iter544; k++)
            r->sample_regs += fs->iter544[k].f16 ? fs->iter544[k].comps / 2 : fs->iter544[k].comps;
      }
   }
   for (unsigned k = 0; k < fs->n_iter544; k++)
      r->iters[k] = (struct sgx544_iter){fs->iter544[k].set, fs->iter544[k].comps};
   r->pa_used = fs->pa544;
   r->n_sa = MIN2(fs->n_sa544, SGXWS_544_SA_MAX);
   for (unsigned k = 0; k < r->n_sa; k++) {
      r->sa[k] = fs->sa544[k];
      r->sa_reg[k] = fs->sa544_base + k;
   }
   /* the program's own values: its literals and hoisted uniform expressions */
   if (r->n_sa + fs->n_xsa544 > SGX544_SECONDARY_SA_MAX) {
      mesa_loge("sgx: SGX544: a pixel program with %u sa values of its own beside %u: not drawn",
                fs->n_xsa544, r->n_sa);
      return 0;
   }
   for (unsigned k = 0; k < fs->n_xsa544; k++) {
      r->sa[r->n_sa] = d->fs_xsa ? d->fs_xsa[k] : fs->xsa544[k];
      r->sa_reg[r->n_sa++] = fs->xsa544_reg[k];
   }
   if (fs->kill544) {
      /* a discarding program: its kill's two test words, the stock driver's values */
      static const uint32_t kill_words[SGX544_KILL_SA_WORDS] = {SGX544_KILL_SA_DEPTH_RAW,
                                                               SGX544_KILL_SA_ALPHA_RAW};

      if (r->n_sa + SGX544_KILL_SA_WORDS > SGX544_SECONDARY_SA_MAX) {
         mesa_loge("sgx: SGX544: a discarding program with %u sa values of its own: not drawn",
                   r->n_sa);
         return 0;
      }
      for (unsigned k = 0; k < SGX544_KILL_SA_WORDS; k++) {
         r->sa[r->n_sa] = kill_words[k];
         r->sa_reg[r->n_sa++] = fs->kill_sa544 + k;
      }
   }
   if (fs->spill_dwords544) {
      /* a spilling program: the context's scratch, its address in the sa the compiler named */
      /* keyed: every key's slot; not: the one slot every instance shares */
      uint64_t bytes = fs->spill_keys544 ? (uint64_t)fs->spill_keys544 * fs->spill_slot_bytes544
                                         : (uint64_t)fs->spill_dwords544 * SGXWS_544_SPILL_DWORD_BYTES;

      if (r->n_sa == SGX544_SECONDARY_SA_MAX) {
         mesa_loge("sgx: SGX544: a spilling program with %u sa values of its own: not drawn", r->n_sa);
         return 0;
      }
      /* one buffer of the largest size, made at the first spilling draw: never moved, so no
       * frame in flight is left with a freed one */
      if (bytes > SGXWS_544_SPILL_BYTES) {
         mesa_loge("sgx: SGX544: a program spilling %u dwords an instance (%u keys of %u bytes), past "
                   "the scratch's %u bytes: not drawn",
                   fs->spill_dwords544, fs->spill_keys544, fs->spill_slot_bytes544, SGXWS_544_SPILL_BYTES);
         return 0;
      }
      if (!c->spill_bo.impl) {
         if (sgxws_bo_alloc(c->dev, &c->spill_bo, SGXWS_MEM_VERTEX, SGXWS_544_SPILL_BYTES,
                            SGXWS_544_SPILL_ALIGN_BYTES)) {
            mesa_loge("sgx: SGX544: no %u bytes of spill scratch: not drawn", SGXWS_544_SPILL_BYTES);
            return 0;
         }
         c->spill_bytes = SGXWS_544_SPILL_BYTES;
      }
      r->sa[r->n_sa] = c->spill_bo.va;
      r->sa_reg[r->n_sa++] = fs->spill_sa544;
   }
   for (unsigned k = 0; k < SGXWS_544_ITERS_MAX && vs->set_comps544[k]; k++)
      r->set_comps[r->n_sets++] = vs->set_comps544[k];

   /* what the draw places, then the room for it and for what the flush still
    * places; a frame past its rings' room is split first */
   struct s544_draw_bytes b;

   if ((e = s544_draw_bytes(c, r, d->count, &b)))
      return e;
   e = s544_room(c, &b, s->n_draws + 1);
   /* and for its state task's code; after a split, or in a frame of no draws, the upload waits for it */
   if (!e && !sgxws_code_ready(c, true, SGX544_TA_STATE_TASK_WORDS * sizeof(uint32_t))) {
      if (s->n_draws)
         e = -ENOSPC;
      else
         cached_code_drop(c, true);
   }
   if (e && s->n_draws) {
      if ((e = s544_split(c)))
         return e;
      e = s544_room(c, &b, s->n_draws + 1);
      /* the new render's visible bits are all set: the draw's own come first again */
      if (!e && !object && !s544_vis_is(c, d->state)) {
         if ((e = s544_visible(c, d->state)))
            return e;
         e = s544_room(c, &b, s->n_draws + 1);
      }
   }
   if (e) {
      mesa_loge("sgx: SGX544: a draw of %u vertices (%u bytes) and %u indices is past what a "
                "frame's rings hold: NOT DRAWN", d->count, d->count * r->stride, n_idx);
      return -E2BIG;
   }
   if (!s544_draws_room(s)) {
      mesa_loge("sgx: SGX544: no memory for a frame of %u draws: the draw is NOT DRAWN",
                s->n_draws + 1);
      return -ENOMEM;
   }

   /* the vertices and 16-bit indices, in this frame's general ring (fetched: the vertices
    * where they are, and the indices too when they are in device memory) */
   uint32_t *p;

   if (!r->fetched) {
      r->verts_va = sgxws_frame_alloc(c, SGXWS_FRAME_GEN, d->count * r->stride, ALIGN_DMA, &p);
      if (!r->verts_va)
         return s544_not_drawn(c, "its vertices");
      memcpy(p, d->verts, d->count * r->stride);
      for (unsigned k = 0; k < r->n_streams; k++)
         r->streams[k].va = r->verts_va + r->streams[k].reg * sizeof(uint32_t);
   }
   if (!r->idx_va) {
      r->idx_va = sgxws_frame_alloc(c, SGXWS_FRAME_GEN, n_idx * SGX544_INDEX_BYTES, ALIGN_DMA, &p);
      if (!r->idx_va)
         return s544_not_drawn(c, "its indices");
      if (d->indices)
         memcpy(p, d->indices, n_idx * SGX544_INDEX_BYTES);
      else
         for (unsigned i = 0; i < n_idx; i++)
            ((uint16_t *)p)[i] = (uint16_t)i;
   }
   /* its programs and its state */
   if (!s->fixed_placed && (e = s544_place_fixed(c)))
      return s544_not_drawn(c, "the frame's own programs");
   if ((e = s544_place_draw(c, r, &b, s->n_draws)))
      return e;
   if (c->dev->fprint)
      r->fprint = fprint_draw(c, s, d, r);
   if (d->state && d->state->depth_func &&
       (d->state->depth_func != SGXWS_ALWAYS || d->state->depth_write))
      s->depth_used = true;
   /* a draw that writes color or tests or writes depth keeps its place before a later clear */
   if (!(r->isp.ispa & SGX544_ISPA_NO_COLOR_FLAG) ||
       FIELD_GET(SGX544_ISPA_DCMP_MASK, r->isp.ispa) != SGX544_ISPA_DCMP_VAL_ALWAYS ||
       !(r->isp.ispa & SGX544_ISPA_DWRITE_OFF_FLAG))
      s->draws_ordered = true;
   if (!(r->isp.ispa & SGX544_ISPA_DWRITE_OFF_FLAG) || r->isp.stencil)
      s->zs_written = true;
   /* an occlusion query's draw: the render it is in has a result slot (after any split) */
   if (d->state && d->state->vis)
      sgxws_vis_slot(c);
   s->draws[s->n_draws++] = *r;
   if (s->tskip) {
      /* a draw of the winsys's own (a visible-bit object) has no signature from the driver:
       * its state is all it draws from */
      uint32_t own[1 + DIV_ROUND_UP(sizeof(struct sgxws_state), sizeof(uint32_t))];
      const uint32_t *sig = d->tskip_sig;
      unsigned words = d->tskip_words;

      if (!sig && object && d->state) {
         memset(own, 0, sizeof(own));
         memcpy(own + 1, d->state, sizeof(*d->state));
         sig = own;
         words = ARRAY_SIZE(own);
      }
      sgxws_tskip_draw(s->tskip, s->n_draws - 1, sig, words, d->tskip_ns, r->tskip_pds);
   }
   s544_add_drawn(s, d->state);
   c->draws++;
   return 0;
}

bool
sgxws_544_last_fetch(const struct sgxws_ctx *c, struct sgx544_vertex_stream *streams,
                     unsigned *n, uint32_t *idx_va, unsigned *n_idx)
{
   const struct sgxws_544 *s = c->s544;
   const struct s544_draw *r;

   if (!s || !s->n_draws)
      return false;
   r = &s->draws[s->n_draws - 1];
   memcpy(streams, r->streams, r->n_streams * sizeof(*streams));
   *n = r->n_streams;
   *idx_va = r->idx_va;
   *n_idx = r->n_idx;
   return true;
}

/* the words where their room was made */
static void
put(uint32_t *cpu, const uint32_t *w, unsigned words)
{
   memcpy(cpu, w, words * 4);
}

/* a probed render's tasks and knobs (SGX544_PROBE_*): 0, or -1 when a task didn't load */
static int
s544_probe(struct sgxws_ctx *c, struct sgx544_frame *f)
{
   struct sgxws_544 *s = c->s544;
   const struct s544_knobs *k = &s->knobs;
   static uint32_t w[SGX544_PROBE_TASK_WORDS_MAX];
   struct sgx544_probe_names v = {
      .rt = f->va.target,
      .ext = FIELD_PREP(SGX544_EOT_R5_WIDTH_MASK, f->width - 1) |
             FIELD_PREP(SGX544_EOT_R5_HEIGHT_MASK, f->height - 1),
      .hpitch = FIELD_PREP(SGX544_EOT_R2_HALF_PITCH_MASK, c->target.stride / 2 - 1),
   };
   uint32_t key[CODE_KEY_PROBE_WORDS] = {0, v.rt, 0, v.ext, v.hpitch};
   unsigned n;

   /* (an end-of-tile task that names RT2 with no render before it would store to 0) */
   memcpy(v.prev, s->probe_prev_target, sizeof(v.prev));
   key[2] = v.prev[0];
   for (unsigned i = 1; i < SGX544_PROBE_PREV_TARGETS; i++)
      key[4 + i] = v.prev[i];
   if (!v.prev[0]) {
      mesa_loge("sgx: SGX544 probe: render %u has no render before it: not probed",
                s->probe_renders);
      return 0;
   }
   f->probe_pctl_or = k->probe_pctl_or;
   f->probe_pctl_clear = k->probe_pctl_clear;
   f->probe_eot_temps = k->probe_eot_temps;
   mesa_logi("sgx: SGX544 probe: render %u %ux%u RT %08x RT2-5 %08x %08x %08x %08x EXT %08x "
             "HPITCH %08x pctl |%08x &~%08x eot temps %u", s->probe_renders, f->width,
             f->height, v.rt, v.prev[0], v.prev[1], v.prev[2], v.prev[3], v.ext, v.hpitch,
             k->probe_pctl_or, k->probe_pctl_clear, k->probe_eot_temps);
   for (unsigned t = 0; t < 2; t++) {
      const char *path = t ? k->probe_eot : k->probe_pixel;

      /* (a render that loads its target keeps the load's pixel task) */
      if (!path || (!t && f->load))
         continue;
      n = sgx544_probe_task(path, &v, w, ARRAY_SIZE(w));
      if (!n)
         return -1;
      for (unsigned i = 0; i < n; i += 2)
         mesa_logi("sgx: SGX544 probe: %s %2u %08x %08x", t ? "eot" : "pixel", i / 2, w[i],
                   w[i + 1]);
      /* (the file may change between runs, not within one: its words are part of the key) */
      key[0] = t ? CODE_KEY_PROBE_EOT : CODE_KEY_PROBE_PIXEL;
      const uint32_t va = cached_code(c, false, key, CODE_KEY_PROBE_WORDS, w, n);

      if (!va)
         return -1;
      if (t)
         f->va.use_eot = va;
      else
         f->va.use_pixel = va;
   }
   return 0;
}

/* a frame's flush that went wrong: its draws are not rendered, said */
static int
s544_build_failed(struct sgxws_ctx *c, const char *what, int e)
{
   mesa_loge("sgx: SGX544: %s: the frame's %u draws are NOT DRAWN (%d)", what, c->s544->n_draws,
             e);
   return e;
}

int
sgxws_544_build(struct sgxws_ctx *c)
{
   struct sgxws_544 *s = c->s544;
   struct sgx544_frame *f = &s->f;
   uint32_t w[SGX544_LOAD_PROGRAM_WORDS > SGX544_CLEAR_PROGRAM_WORDS ? SGX544_LOAD_PROGRAM_WORDS
                                                                     : SGX544_CLEAR_PROGRAM_WORDS],
      key[CODE_KEY_STORE2_WORDS];
   uint32_t *bg_cpu, *rgn_cpu, *streams_cpu, *object_cpu, *vdm_cpu;
   struct sgx544_tiling tl;
   unsigned n;
   int e;
   uint64_t ht = sgxws_host_t0(c);

   if (sgxws_target_twiddled(&c->target)) {
      if (!s->told_target)
         mesa_loge("sgx: SGX544: the end-of-tile task writes rows: a twiddled target is not "
                   "rendered");
      s->told_target = true;
      return -ENOTSUP;
   }
   if (c->target.pbe_format != S544_PBE_FORMAT_VAL_BGRA8888) {
      mesa_loge("sgx: SGX544: a target of PBE format %u is not rendered (the "
                "programs write BGRA8888, stored as it is)", c->target.pbe_format);
      return -ENOTSUP;
   }
   /* the rows are stride pixels apart (an NPOT target's is its width rounded up to 8): the
    * end-of-tile task's pitch field, 8-byte units less one (sgx544-a31.md round 15), so an even
    * stride and one at least as wide as the render */
   if (c->target.stride < c->rt->w || c->target.stride % 2) {
      mesa_loge("sgx: SGX544: a target of pitch %u for a render %u wide is not rendered "
                "(the end-of-tile task's pitch is an even number of pixels, at least the width)", c->target.stride, c->rt->w);
      return -ENOTSUP;
   }
   /* the frame afresh, but for its region array and tile streams (300 KiB for the largest
    * target), which their builders write as far as the frame uses them (sgx544_frame_3d,
    * sgx544_frame_clear_objects) */
   memset(f, 0, offsetof(struct sgx544_frame, rgn));
   memset(&f->n_streams, 0,
          sizeof(*f) - offsetof(struct sgx544_frame, n_streams));
   f->width = c->rt->w;
   f->height = c->rt->h;
   f->samples = MAX2(c->target.samples, 1);
   f->clear_argb = s->argb;
   /* a render that keeps the target's color loads it as its background (SGX_NO_LOAD=1: the
    * clear to color 0 instead, as before the load) */
   f->load = !s->color_cleared && c->target.tex544[SGX544_TEX_T2_INDEX] && !c->target.split_load_only &&
             !s->knobs.no_load;
   /* a depth-only target whose color nothing reads: the end-of-tile task writes nothing */
   f->no_color = c->target.no_color && s->knobs.depth_only >= SGX544_DEPTH_ONLY_NO_STORE;
   memcpy(f->load_tex, c->target.tex544, sizeof(f->load_tex));
   if (s->knobs.load_log)
      mesa_logi("sgx: SGX544: render %ux%u at %08x: %s (color cleared %d), T0-T3 %08x %08x %08x %08x",
                f->width, f->height, c->target.va, f->load ? "the background loads the target" : "the background clears",
                s->color_cleared, f->load_tex[0], f->load_tex[1], f->load_tex[2], f->load_tex[3]);
   /* a partial render: only the tiles its draws and the target's damage reach */
   if (f->samples == 1 && s544_keep(c, f->load, &s->keep)) {
      f->keep = s->keep.words;
      f->keep_row_tiles = SGXWS_TILE_MASK_ROW_TILES;
   }
   f->clear_depth = s->depth;
   f->clear_depth_write = s->depth_write;
   /* depth and stencil as the render started, at one value without a load: noted, not stored */
   if (c->target.zls_va && c->target.zls_flat && !c->target.zls_nostore) {
      struct sgxws_zls_flat *flat = c->target.zls_flat;

      flat->on = !c->target.zls_load && !s->zs_written;
      flat->depth = s->depth_write ? s->depth : SGX544_BG_DEPTH;
      c->target.zls_nostore = flat->on;
   }
   f->code = s->code;
   f->vcode = s->vcode;
   if (!sgx544_tiling(f->width, f->height, f->samples, &tl)) {
      mesa_loge("sgx: SGX544: a %ux%u target of %u samples is past the %u pixels a side run",
                f->width, f->height, f->samples,
                f->samples > 1 ? SGX544_TARGET_PX_MAX_4X : SGX544_TARGET_PX_MAX);
      return s544_build_failed(c, "the target is too large", -E2BIG);
   }

   /* the code: the fixed tasks, the clear's by color, the end-of-tile
    * task's by target */
   f->va.target = c->target.va;
   f->va.use_nop = s->use_nop;
   f->va.use_eor = s->use_eor;
   f->va.use_end = s->use_end;
   f->va.use_store2 = 0;
   f->pe_form = s->pe_form;
   f->sec_end = s->sec_end;
   f->va.use_ta_terminate = s->use_ta_terminate;
   f->va.use_ta_empty = s->use_ta_empty;
   if (f->load) {
      key[0] = CODE_KEY_LOAD, key[1] = f->width, key[2] = f->height;
      n = sgx544_load_program(f->width, f->height, w);
      f->va.use_pixel = cached_code(c, false, key, CODE_KEY_LOAD_WORDS, w, n);
   } else {
      key[0] = f->clear_argb;
      n = sgx544_clear_program(f->clear_argb, w);
      f->va.use_pixel = cached_code(c, false, key, 1, w, n);
   }
   /* (a depth-only target's end-of-tile task is the empty-rectangle one, its own key) */
   key[0] = f->no_color ? CODE_KEY_EOT_NO_COLOR : f->va.target;
   key[1] = f->width, key[2] = f->height, key[3] = c->target.stride;
   key[4] = f->samples;
   if (c->target.n_also && !f->no_color && f->samples == 1) {
      /* one color to several targets: a PBE emit each */
      struct sgx544_eot_target to[1 + SGXWS_TARGETS_ALSO_MAX] = {{f->va.target, c->target.stride}};
      uint32_t tw[SGX544_EOT_TARGETS_TASK_WORDS], tkey[CODE_KEY_EOT_TARGETS_WORDS] = {
         CODE_KEY_EOT_TARGETS, f->width, f->height, f->va.target, c->target.stride};
      const unsigned na = MIN2(c->target.n_also, SGXWS_TARGETS_ALSO_MAX);

      for (unsigned k = 0; k < na; k++) {
         to[1 + k] = (struct sgx544_eot_target){c->target.also_va[k], c->target.also_stride[k]};
         tkey[5 + 2 * k] = c->target.also_va[k];
         tkey[6 + 2 * k] = c->target.also_stride[k];
      }
      n = sgx544_eot_task_targets(to, 1 + na, f->width, f->height, tw);
      f->va.use_eot = n ? cached_code(c, false, tkey, CODE_KEY_EOT_TARGETS_WORDS, tw, n) : 0;
   } else {
      n = f->no_color ? sgx544_store2_task(f->va.target, f->width, f->height, c->target.stride, w)
                       : sgx544_eot_task(f->va.target, f->width, f->height, c->target.stride, f->samples, w);
      f->va.use_eot = cached_code(c, false, key, CODE_KEY_EOT_WORDS, w, n);
   }
   if (s->knobs.probe_set)
      mesa_logi("sgx: SGX544 probe: render %u target %08x %ux%u%s", s->probe_renders,
                f->va.target, f->width, f->height,
                s->probe_renders >= s->knobs.probe_from &&
                      s->probe_renders < s->knobs.probe_from + s->knobs.probe_count
                   ? " (probed)"
                   : "");
   if (s->knobs.probe_set && s->probe_renders >= s->knobs.probe_from &&
       s->probe_renders < s->knobs.probe_from + s->knobs.probe_count && s544_probe(c, f) < 0)
      return s544_build_failed(c, "the probe's tasks didn't load", -EINVAL);
   memmove(s->probe_prev_target + 1, s->probe_prev_target,
           sizeof(s->probe_prev_target) - sizeof(s->probe_prev_target[0]));
   s->probe_prev_target[0] = f->va.target;
   s->probe_renders++;
   if (s->pe_form >= SGX544_PE_FORM_VAL_STORE2) {
      key[0] = CODE_KEY_STORE2, key[1] = f->va.target, key[2] = f->width, key[3] = f->height;
      key[4] = c->target.stride;
      n = sgx544_store2_task(f->va.target, f->width, f->height, c->target.stride, w);
      f->va.use_store2 = cached_code(c, false, key, CODE_KEY_STORE2_WORDS, w, n);
      if (!f->va.use_store2)
         return s544_build_failed(c, "the frame's second store task didn't load", -ENOMEM);
   }
   if (!f->va.use_pixel || !f->va.use_eot)
      return s544_build_failed(c, "the frame's background or end-of-tile task didn't load",
                               -ENOMEM);
   ht = sgxws_host_lap(c, SGXWS_HOST_PHASE_BUILD_CODE, ht);

   /* the frame's own PDS programs, placed with its first draw (a frame of
    * none places them now), and room for the rest, which each draw made */
   if (s544_room(c, NULL, s->n_draws) || (!s->fixed_placed && s544_place_fixed(c)))
      return s544_build_failed(c, "no room in the frame rings for the frame's own words",
                               -ENOSPC);
   f->va.pds_secondary = s->fixed.secondary;
   f->va.pds_primary = s->fixed.primary;
   f->va.pds_event = s->fixed.event;
   f->va.pds_ta_terminate = s->fixed.ta_terminate;
   f->va.pds_ta_update = s->fixed.ta_update;
   f->va.pds_ta_empty = s->fixed.ta_empty;
   /* the places: the background block first, the region array, streams
    * and object above it in the same chunk (offsets from its 1 MiB) */
   f->va.bg_block = reserve(c, SGXWS_FRAME_GEN, SGX544_BG_BLOCK_BYTES, ALIGN_BLOCK, &bg_cpu);
   /* room for every core's array (sgx544_region_cores) */
   f->dev_cores = c->dev->info.num_cores;
   f->va.region_headers = reserve(c, SGXWS_FRAME_GEN,
                                  sgx544_dev_cores(f->dev_cores) * sgx544_region_core_bytes(&tl),
                                  ALIGN_BLOCK, &rgn_cpu);
   f->va.streams = reserve(c, SGXWS_FRAME_GEN,
                           tl.tiles_x * tl.tiles_y * SGX544_STREAM_STRIDE_BYTES, ALIGN_BLOCK,
                           &streams_cpu);
   f->va.object = reserve(c, SGXWS_FRAME_GEN, SGX544_OBJ_WORDS * 4, ALIGN_BLOCK, &object_cpu);
   /* every frame runs the TA pass, the terminate frame alone when there
    * is no draw: a render with no TA pass (our region array and streams)
    * times out from 512 x 512 (16 x 16 tiles) on, 64 x 64 is right, and
    * a frame with the pass is right at 2048 x 1536 (sgx544-a31.md round
    * 37). Its stream is one piece, every draw in it. */
   f->ta_pass = true;
   f->va.stream = reserve(c, SGXWS_FRAME_VDM, SGX544_TA_STREAM_WORDS(s->n_draws) * 4 +
                                 (s->tskip ? SGXWS_TSKIP_TRAILER_WORDS(s->n_draws) * sizeof(uint32_t) : 0), ALIGN_BLOCK,
                          &vdm_cpu);
   if (!f->va.bg_block || !f->va.region_headers || !f->va.streams || !f->va.object ||
       !f->va.stream)
      return s544_build_failed(c, "no room in the frame rings, though room was made", -ENOMEM);
   f->vdm = vdm_cpu;
   f->vdm_words_max = SGX544_TA_STREAM_WORDS(s->n_draws);

   /* the TA stage's draws, as each was placed when recorded */
   f->draws = s->ta_draws;
   f->n_draws = s->n_draws;
   ht = sgxws_host_lap(c, SGXWS_HOST_PHASE_BUILD_ROOM, ht);
   for (unsigned i = 0; i < s->n_draws; i++) {
      const struct s544_draw *r = &s->draws[i];
      struct sgx544_ta_draw *d = &f->draws[i];

      *d = (struct sgx544_ta_draw){
         .n_streams = r->n_streams,
         .idx_va = r->idx_va,
         .n_idx = r->n_idx,
         .use_vertex = r->use_vertex,
         .vs_temps = r->vs_temps,
         .vs_out = s544_sets_form(r) ? r->vs_out : 0,
         .prim = r->prim,
         .use_state = r->use_state,
         .pds_state = r->pds_state,
         .pds_vertex = r->pds_vertex,
         .block_words = r->block_words,
      };
      for (unsigned k = 0; k < r->n_streams; k++)
         d->streams[k] = r->streams[k];
   }

   e = sgx544_frame_ta(f);
   ht = sgxws_host_lap(c, SGXWS_HOST_PHASE_BUILD_TA, ht);
   if (!e && s->tskip) {
      /* the draws against the target's last frame; the trailer past the stream's end word */
      struct sgxws_tskip_frame_key key = {
         .target = c->target.va,
         .width = f->width,
         .height = f->height,
         .stride = c->target.stride,
         .load = f->load,
         .clear_argb = f->clear_argb,
         .clear_depth_bits = fui(s->depth),
         .depth_write = s->depth_write,
      };

      sgxws_tskip_frame(s->tskip, &key, f->n_draws, f->vdm + f->n_vdm, NULL);
   }
   if (!e) {
      /* the region array's time is sgx544_frame_3d's own count (f->ns_region) */
      f->ns_region = 0;
      f->time_region = c->dev->host_time;
      f->reuse_region = !c->dev->no_region_reuse;
      f->reuse_streams = !c->dev->no_streams_reuse;
      e = sgx544_frame_3d(f);
      ht = sgxws_host_lap(c, SGXWS_HOST_PHASE_BUILD_3D, ht);
      c->ns_host[SGXWS_HOST_PHASE_BUILD_3D] -= f->ns_region;
      c->ns_host[SGXWS_HOST_PHASE_BUILD_REGION] += f->ns_region;
   }
   if (!e) {
      e = sgx544_frame_clear_objects(f);
      ht = sgxws_host_lap(c, SGXWS_HOST_PHASE_BUILD_STREAMS, ht);
   }
   if (e)
      return s544_build_failed(c, "the frame's words didn't build", e);
   if (s->knobs.load_log)
      mesa_logi("sgx: SGX544: render %ux%u walks %u of %u tiles (%s)", f->width, f->height,
                f->walked_tiles, f->tiling.tiles_x * f->tiling.tiles_y,
                !f->keep ? "all" : c->target.partial ? "draws and damage" : "draws");

   /* the words where they go */
   put(bg_cpu, f->bg, SGX544_BG_WORDS);
   for (unsigned k = 0; k < f->region_cores; k++)
      put(rgn_cpu + k * f->job.region_core_stride / 4, f->rgn,
          f->tiling.entries * SGX544_RGN_ENTRY_WORDS);
   ht = sgxws_host_lap(c, SGXWS_HOST_PHASE_PUT_REGION, ht);
   put(streams_cpu, f->streams, f->n_streams * SGX544_STREAM_STRIDE_WORDS);
   ht = sgxws_host_lap(c, SGXWS_HOST_PHASE_PUT_STREAMS, ht);
   put(object_cpu, f->object, SGX544_OBJ_WORDS);
   put(s->fixed.secondary_cpu, f->secondary, f->n_secondary);
   put(s->fixed.primary_cpu, f->primary, SGX544_PRIMARY_WORDS);
   put(s->fixed.event_cpu, f->pixel_event, SGX544_PE_WORDS);
   put(s->fixed.ta_terminate_cpu, f->ta_terminate, SGX544_TA_WK_PDS_WORDS);
   put(s->fixed.ta_update_cpu, f->ta_update, SGX544_TA_WK_PDS_WORDS);
   put(s->fixed.ta_empty_cpu, f->ta_empty, SGX544_TA_DOUTU_PDS_WORDS);
   for (unsigned i = 0; i < f->n_draws; i++) {
      const struct sgx544_ta_draw *d = &f->draws[i];
      const struct s544_draw *r = &s->draws[i];

      /* the vertex program as placed: the same streams, so the same size */
      if (d->n_vertex_pds > r->n_vertex_pds)
         return s544_build_failed(c, "a vertex PDS program outgrew its place", -E2BIG);
      put(r->pds_state_cpu, d->state_pds, SGX544_TA_DOUTU_PDS_WORDS);
      put(r->pds_vertex_cpu, d->vertex_pds, d->n_vertex_pds);
   }
   sgxws_host_lap(c, SGXWS_HOST_PHASE_PUT_OTHER, ht);
   c->sgx544_job = f->job;
   if (c->dev->fprint) {
      if (s->clear_recorded || s->n_draws == 0)
         fprint_log(c, fprint_frame_context(sgx_fprint_init(), c, s, f->ta_pass));
      for (unsigned i = 0; i < s->n_draws; i++)
         fprint_log(c, s->draws[i].fprint);
   }
   return 0;
}
