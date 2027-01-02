/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * sgxws: SGX545 frames from GL-level parameters.
 *
 * This is tools/gen/sgxgen.c as library code under the gallium driver: every
 * word comes from the formulas in docs/STATE.md, docs/PDS.md and
 * docs/ISA.md (docs/GEN.md maps each buffer to its source).  What it
 * adds to sgxgen:
 *
 *  - color buffers are the caller's (a pipe_resource, a wrapped fbdev
 *    mapping, an imported dma-buf); a render target (sgxws_rt) is only the
 *    TA/3D structures for one size;
 *  - any number of frames per context and per render target, one kick per
 *    frame;
 *  - the per-frame rings are reset once a frame's render has finished, so a
 *    context runs forever in fixed memory.
 *
 * Nothing here is gallium: the driver in src/gallium/drivers/sgx turns
 * pipe state into the calls in sgxws.h.  This header is the winsys's own.
 *
 * The frames are recorded here, the same for every kernel driver.  How
 * memory is allocated and a recorded frame reaches the GPU is a backend's
 * (struct sgxws_kif):
 *
 *  - sgx_powervr_sgx.c: the powervr_sgx DRM driver (docs/UAPI.md).  The
 *    kernel owns every structure the microkernel reads; a frame is one
 *    SUBMIT_JOBS render job.
 */

#ifndef SGX_FRAME_H
#define SGX_FRAME_H

#include <stdbool.h>
#include <stdint.h>

#include "util/log.h"

#include "sgx_core.h"
#include "sgx_fixed.h"
#include "sgx_frame544.h"
#include "sgxws.h"

/* where a buffer lives: the SGX heap ids (the low byte of a services heap
 * ID), which index sgxws_dev.heap_base */
enum sgx_heap {
   SGX_HEAP_GENERAL = 0,
   SGX_HEAP_TADATA = 1,
   SGX_HEAP_KDATA = 3,
   SGX_HEAP_PIXSHADER = 4,
   SGX_HEAP_VTXSHADER = 5,
   SGX_HEAP_PDSPIXEL = 6,
   SGX_HEAP_PDSVERTEX = 7,
   SGX_HEAP_SYNC = 8,
   SGX_HEAP_3DPARAMS = 10,
   SGX_HEAP_TEXTURE = 14, /* 0xf0000000 */
};

#ifdef __cplusplus
extern "C" {
#endif

struct sgxws_kif;

/* the connection to the kernel driver; a backend's device embeds it first */
struct sgxws_dev {
   const struct sgxws_kif *kif;
   const struct sgx_core *core; /* the core info describes (sgx_core.h) */
   struct sgxws_device_info info; /* filled by the backend; PCI ids by
                                     sgxws_dev_create */
   uint32_t heap_base[16];        /* device address of each heap, by heap id */
   uint8_t usse_base_index[2];    /* the first code base register of the pixel,
                                     vertex USSE heap */
   uint8_t usse_window_log2;      /* each code base's window (the pixel heap's) */
   bool doutu_offset_bytes;       /* a DOUTU's code offset is in bytes */
   bool native_ta;                /* host-tiled frames binned by the TA, on the
                                   * SGX531 stream (SGX_NATIVE_TA, experimental) */
   int verbose;
   struct sgxws_ctx *ht_ctx; /* the host-tiled context, whose idle parameter buffers
                              * sgxws_bo_alloc_heap may release */
   bool flush_rt; /* sgxws_dev_options */
   unsigned frame_gap_us;
   bool state_always; /* every draw its own programs and TA state */
   bool grow_rings;
   bool no_ring_cap; /* SGX_DEBUG=noringcap (RING_SLOTS_CAP_BYTES) */
   bool no_sec_reuse; /* SGX_DEBUG=nosecreuse */
   unsigned slots;
   int dry_run;
   bool fprint;   /* SGX_DEBUG=fprint: log a fingerprint per job */
   bool nosubmit; /* SGX_DEBUG=nosubmit: build frames, never kick them */
   bool host_time; /* SGX_DEBUG=hosttime: time the frame's host phases (ctx->ns_host) */
   /* SGX_DEBUG=norgncache, nostreamcache: an SGX544 frame like the last builds its region
    * array, its tile streams afresh (sgx544_frame.reuse_region, reuse_streams) */
   bool no_region_reuse, no_streams_reuse;
   unsigned ta_split; /* sgxws_dev_options */
   /* buffers allocated; of those, the backend's cache gave; and cached ones
    * of the size passed over, still in use (SGX_STATS) */
   unsigned bo_allocs, bo_cached, bo_busy;
   /* of those, the ones made anew: their bytes, and the largest */
   uint64_t bo_new_bytes;
   uint32_t bo_new_max;
   /* the backend's GEM objects (SGX_STATS): live, and their bytes; made and
    * closed since the last report; of those made, code chunks emptied */
   unsigned gem_live, gem_made, gem_closed, code_resets;
   uint64_t gem_bytes;
   /* freed buffers the backend holds: for the GPU to finish, and cached */
   unsigned zombies, cached;
   uint64_t zombie_bytes, cached_bytes;
};

/* the PBE writes the target twiddled, not in rows */
bool sgxws_target_twiddled(const struct sgxws_target *t);

/* a buffer's backend side; a backend's buffer embeds it first */
struct sgxws_bo_impl {
   const struct sgxws_kif *kif;
   uint32_t size;
   /* the CPU may have written it since a job last flushed it (shared buffers:
    * the kernel then flushes it for the next job that uses it) */
   bool cpu_dirty;
};

/* A ring: the persistent part up to mark, then one equal part per frame in
 * flight (the context's slots); a frame records into the part [lo, hi).  A ring
 * of USSE code may have no CPU mapping (the kernel scans what it runs): map
 * is then a copy the backend uploads, [0, uploaded) on the GPU already. */
#define SGXWS_MAX_SLOTS 8

/* A growing ring's slot: the chunks its frame recorded into, the last one
 * current (sgx_frame.c, ring_chunk) */
struct sgxws_ring_slot {
   struct sgxws_bo *bo;
   unsigned n, cap;
   uint32_t bytes; /* their sizes together */
};

struct sgxws_ring {
   struct sgxws_bo bo;
   uint32_t size;
   uint32_t used, mark;
   uint32_t part, hi, parts;
   uint32_t uploaded;
   uint32_t last_seq; /* the last kick that runs code from it (code pools) */
   /* PDS rings: the slot's last programs, for a draw that needs one again
    * (NULL: not kept) */
   struct sgxws_pds_memo *memo;
   /* growing (SGXWS_MAX_SLOTS of slot): bo is the persistent part alone until
    * the mark, then a copy of the slot's current chunk */
   enum sgx_heap heap;
   struct sgxws_bo base;
   struct sgxws_ring_slot *slot; /* NULL: parts of bo */
   uint32_t want, cap; /* a slot's first chunk; the most a frame takes */
};

/* USSE program code: chunks, each only appended to (powervr_sgx checks code
 * as it is uploaded), emptied for reuse once every program in it is freed and
 * no render can run it.  Fixed programs keep the first chunk. */
#define SGXWS_CODE_CHUNK 0x10000u
/* where a program starts in one */
#define USSE_ALIGN 0x80
struct sgxws_code_chunk {
   struct sgxws_ring r;
   unsigned live;     /* programs in it not freed */
   uint32_t free_seq; /* the last kick that may run one of them */
};
struct sgxws_code {
   enum sgx_heap heap;
   struct sgxws_code_chunk **chunk;
   unsigned n, cur;
};

struct sgxws_rt_numbers {
   uint32_t xt, yt, mode, mx, my, padx, pady;
   uint32_t mtile1, mtile2, te_screen, mt_tiles, region_bytes, tailptr_bytes;
};

/* the TA/3D structures for one w x h target */
struct sgxws_rt {
   uint32_t w, h;
   uint8_t samples; /* 1, or 4: 2x2 a pixel (STATE.md "Multisampling (4x)") */
   uint32_t ctx_gen; /* the backend's context it was made in (a reset makes
                        another) */
   struct sgxws_rt_numbers n;
   uint32_t frames;   /* frames rendered into it */
   uint32_t seq;      /* its last render's kick number */
   unsigned seq_slot; /* and the ring slot that render used */
   void *k;           /* the backend's */
};

/* end-of-tile programs, by target (they hold its PBE words) */
#define SGXWS_EOT_CACHE 64

struct sgxws_eot {
   uint32_t va, stride, w, h;
   uint8_t pbe_format, t1_layout, samples;
   bool raw; /* sgxws_target.raw: no dither */
   uint32_t code;
};

struct sgxws_ctx {
   struct sgxws_dev *dev;
   void *k; /* the backend's */
   int priority; /* sgxws_ctx_create's */
   /* program code, pixel [0] and vertex [1] (sgxws_usse_upload) */
   struct sgxws_code usse[2];
   struct sgxws_bo code_hold[2]; /* SGX_CODE_WINDOW's space below the code */
   struct sgx_fixed_progs fixed; /* the fixed programs, assembled */
   struct sgxws_ring pds_pix, pds_vtx, gen, vdm;
   /* the end-of-tile programs: two code pools used in turn, each emptied
    * once no render runs code from it */
   struct sgxws_ring eot_pool[2];
   unsigned eot_cur, n_eot;
   struct sgxws_eot eot[SGXWS_EOT_CACHE];
   /* a hardware test's own end-of-tile program (sgxws_hwt_eot) */
   uint32_t eot_override[SGXWS_EOT_OVERRIDE_WORDS];
   unsigned n_eot_override;
   /* a hardware test's change to its own draw's words (sgxws_hwt_vdm) */
   struct sgxws_hwt_vdm hwt_vdm;
   /* fixed programs */
   uint32_t empty_v, empty_p, copy_fs, clear_vs, vpgen_vs, pe_ptoff, pe_emit,
      state_emit[33];
   uint32_t sec_wait; /* pixel secondary task: wait for the constants' DMA */
   uint32_t empty_state, terminate; /* VDM state programs (PDS vertex heap) */
   uint32_t pds_empty_p;            /* pixel PDS program: run the empty task */
   uint32_t clear_pds; /* pixel PDS program: iterate color, copy_fs */
   uint32_t
      clear_pds_masked[16]; /* the same with a color mask (by byte mask) */
   uint32_t idx;            /* identity 16-bit index buffer */
   uint32_t defaults;       /* what a fetch leaves out (vdm_fetch) */
   uint32_t idx_count;
   uint32_t vdm_counter; /* the rotating TA-state buffer index */
   /* the frame being recorded */
   struct sgxws_rt *rt;
   struct sgxws_target target;
   uint32_t vdm_start;
   uint32_t bg_pds[3];
   uint32_t pixev, pixev_rows; /* its pixel event program */
   unsigned draws;             /* objects recorded in this frame */
   /* a host-tiled core (sgx_core.host_tiled): its frame state, and the
    * transfer the flush submits (sgx_frame530.c) */
   struct sgxws_ht *ht;
   struct sgxws_ht_job {
      uint32_t bg_block, pixel_event, pixel_event_rows;
      /* n_parts transfers: part k's region headers at region_headers + k *
       * part_stride */
      uint32_t region_headers, n_parts, part_stride;
      uint32_t last_tile_x, last_tile_y;
      float bg_depth;
      const struct sgxws_bo *pb;
      /* binned by the TA (sgxws_dev.native_ta): a render job of one TA kick
       * of the VDM stream at vdm_base, with c->pixev and c->bg_pds */
      bool ta;
      uint32_t vdm_base;
   } ht_job;
   /* an SGX544 frame's job (sgx_frame544.c): one transfer job with the
    * region extension, and the TA extension once the TA stage runs */
   struct sgxws_sgx544_job sgx544_job;
   struct sgxws_544 *s544; /* its recorder (sgx_frame544_rec.c) */
   /* kick_ta: the TA kicks of this frame's scene so far, and the objects
    * since the last one */
   unsigned ta_kicks, seg_draws;
   /* the TA state block the MTE has (0 words: none yet in this kick), and the
    * frame's last fragment constant block, for draws that repeat them */
   uint32_t last_blk[32];
   unsigned last_blk_n;
   uint32_t *last_u, last_u_cap, last_u_dwords, last_u_va;
   /* that block's DMA program (for the task word it was built with), and
    * the frame's last vertex secondary block with its program */
   uint32_t last_u_task, last_u_sec, last_u_rows;
   uint32_t *last_v, last_v_cap, last_v_dwords, last_v_va, last_v_task, last_v_sec, last_v_rows;
   /* the uniform blocks the frame has copied, by key (sgxws_ubo) */
   struct {
      uint64_t key;
      const void *data;
      uint32_t bytes, va;
   } ubo_copy[16]; /* a ring of them, ubo_copy_next the oldest */
   unsigned n_ubo_copy, ubo_copy_next;
   /* the frame's depth bias (render details +0x14, +0x18), once a draw
    * with it is recorded */
   bool bias_set;
   int32_t bias_units;
   float bias_factor;
   struct sgxws_rect
      clip; /* what the visible bits and the region clip are now */
   /* what the frame's draws and clears may change: the union of their clips
    * (empty: x1 <= x0) */
   struct sgxws_rect damage;
   /* shared buffers it reads or writes (sgxws_use_bo) */
   unsigned n_use;
   struct {
      const struct sgxws_bo *bo;
      bool write;
   } use[32];
   unsigned room_flushes; /* frames submitted early because a ring filled */
   /* The pre-pass lane (sgxws_pre_draw): draws whose stores the frame's own
    * draws read, recorded into a VDM stream of their own on a small target of
    * their own and kicked as a job ahead of the frame's (one TA kick doesn't
    * order a store before a later draw's load; the kernel's job order does).
    * While one lane records, the other's frame state (rt up to here) and VDM
    * ring wait in pre_frame and pre_vdm. */
   struct sgxws_ring pre_vdm;
   void *pre_frame;
   bool in_pre;
   struct sgxws_rt *pre_rt;
   struct sgxws_bo pre_color;
   unsigned pre_kicks; /* stats */
   /* The plane lanes (sgxws_lane_begin): a planar color buffer's planes 1 to
    * SGXWS_LANES, each a frame of its own recorded beside the frame's (plane
    * 0) and kicked after it in the same flush, so each of a draw's plane
    * passes needs no render of its own.  lane: the one recording now (0: the
    * frame); a lane's frame state and VDM ring wait in lanes[n - 1] while
    * another records, as the pre-pass lane's do. */
   unsigned lane;
   struct {
      void *frame;
      struct sgxws_ring vdm;
   } lanes[SGXWS_LANES];
   unsigned lane_kicks; /* stats */
   /* frames in flight: the ring slot recording now, and the kicks that last
    * used each slot (first to seq: a pre-pass, the frame, its lanes) */
   unsigned slot, slots;
   struct {
      uint32_t first, seq;
      uint64_t kicked_ns;
      bool scanout;
   } slot_kick[SGXWS_MAX_SLOTS];
   uint32_t kicks, done_seq; /* kicks submitted, the last one known done */
   /* SGX_DEBUG=fprint: the last job's hash and how many were logged (tests) */
   uint64_t last_fprint;
   unsigned n_fprints;
   uint64_t ns_kick, ns_target_wait,
      ns_slot_wait;        /* where sgxws_flush's time goes (stats) */
   uint64_t ns_fence_wait; /* fences waited for (sgxws_wait_seq) */
   uint64_t ns_flush, ns_cmd, ns_sync_wait; /* all of sgxws_flush; the command;
                                               a synchronous flush's wait */
   /* SGX_DEBUG=hosttime: each phase's ns, over host_frames flushes since the last report */
   uint64_t ns_host[SGXWS_HOST_PHASES];
   unsigned host_frames;
   uint64_t ns_latency;
   unsigned n_latency; /* kick to done, renders a wait saw end */
   uint64_t ns_latency_scanout;
   unsigned n_latency_scanout; /* of those, the ones into the scanout buffer */
   unsigned frames;
   enum sgxws_reset reset; /* since sgxws_reset_status last asked */
   uint64_t gpu_indices,
      gpu_verts; /* stats: the VDM's indices and the vertices behind them */
   unsigned state_sent, state_skipped; /* stats: draws' TA state blocks */
   /* stats: USSE programs copied into the code heaps, and their bytes ([0] pixel, [1] vertex) */
   unsigned usse_uploads[2];
   uint64_t usse_upload_bytes[2];
   /* occlusion-query results: SGXWS_VIS_SLOTS of 32 bytes the kernel writes
    * a frame's counters to; the recording frame's slot (-1: none) */
   struct sgxws_bo vis_bo;
   /* the scratch a spilling SGX544 pixel program stores to (sgx_frame544_rec.c) */
   struct sgxws_bo spill_bo;
   uint32_t spill_bytes;
   int vis_slot;
   unsigned vis_next;
   uint32_t vis_seq[SGXWS_VIS_SLOTS]; /* the kick each slot's frame was */
};

/*
 * A backend.  Kick numbers are the context's: 1 for its first kick, then
 * one more each; renders finish in kick order.  At most c->slots kicks of a
 * context are unfinished at a time, so seq % c->slots names one.
 */
struct sgxws_kif {
   const char *name;
   /* the target's previous render must be done before the next is kicked
    * (the client writes the target's render details) */
   bool rt_one_in_flight;
   void (*dev_destroy)(struct sgxws_dev *d);

   /* a buffer in a heap; in a USSE heap, a code buffer whose map may be a copy */
   int (*bo_alloc)(struct sgxws_dev *d, struct sgxws_bo *bo, enum sgx_heap heap,
                   uint32_t attribs, uint32_t size, uint32_t align);
   void (*bo_free)(struct sgxws_dev *d, struct sgxws_bo *bo);
   int (*bo_wrap)(struct sgxws_dev *d, struct sgxws_bo *bo, void *cpu,
                  uint32_t size);
   int (*bo_import)(struct sgxws_dev *d, struct sgxws_bo *bo, int fd,
                    uint32_t size);
   int (*bo_export)(struct sgxws_dev *d, const struct sgxws_bo *bo, int *fd);
   int (*bo_kms_handle)(const struct sgxws_bo *bo, uint32_t *handle);
   void (*bo_prepare_target)(struct sgxws_dev *d, struct sgxws_bo *bo);
   int (*bo_wait)(const struct sgxws_bo *bo, unsigned timeout_ms);
   /* code: bytes [off, off + size) of the copy to the GPU (NULL: the map is
    * the buffer); the buffer emptied, at the same address, while no render
    * runs code from it */
   int (*code_upload)(struct sgxws_dev *d, struct sgxws_bo *bo, uint32_t off,
                      uint32_t size);
   int (*code_reset)(struct sgxws_dev *d, struct sgxws_bo *bo);

   int (*ctx_init)(struct sgxws_ctx *c);
   void (*ctx_fini)(struct sgxws_ctx *c);
   int (*rt_init)(struct sgxws_ctx *c, struct sgxws_rt *rt);
   void (*rt_fini)(struct sgxws_ctx *c, struct sgxws_rt *rt);
   /* submit the recorded frame (c->rt, c->target, c->vdm_start ...: its VDM
    * stream ends with vdm_end's words) as kick seq.  A failed kick counts
    * as done. */
   int (*kick)(struct sgxws_ctx *c, uint32_t seq);
   /* optional: a TA kick of the frame recorded so far (c->vdm_start to
    * vdm_end's words), the scene going on in later kicks; the last is kick,
    * with c->ta_kicks > 0 */
   int (*kick_ta)(struct sgxws_ctx *c);
   /* kicks the backend's command ring holds unread (0: no bound) */
   unsigned ring_kicks;
   /* 0 once kick seq is done; timeout 0 polls */
   int (*wait_seq)(struct sgxws_ctx *c, uint32_t seq, unsigned timeout_ms);
   /* optional: the syncobj and point kick seq signals (sgxws_seq_syncobj) */
   int (*seq_syncobj)(struct sgxws_ctx *c, uint32_t seq, uint32_t *syncobj, uint64_t *point);
   /* the frame line SGX_DEBUG=frame prints, the backend's part */
   void (*frame_info)(struct sgxws_ctx *c, char *buf, unsigned size);
   /* optional: the kernel writes a frame's visibility counters
    * (sgxws_vis_slot) */
   bool (*vis_ok)(struct sgxws_dev *d);
   /* optional: ask the kernel whether a reset hit the context since its last
    * submit, and set c->reset if one did */
   void (*reset_probe)(struct sgxws_ctx *c);
   /* optional: sgxws_rendered's answer */
   int (*rendered)(struct sgxws_dev *d);
};

/* the backends: 0 and *d, or -ENODEV when fd isn't their kernel driver */
int sgxws_powervr_sgx_dev_create(int fd, const struct sgxws_dev_options *opts,
                                 struct sgxws_dev **d);

/* a buffer in a given heap with given attributes (sgxws_bo_alloc picks them by
 * use) */
int sgxws_bo_alloc_heap(struct sgxws_dev *d, struct sgxws_bo *bo,
                        enum sgx_heap heap, uint32_t attribs, uint32_t size,
                        uint32_t align);
/* the attributes of a color buffer the GPU renders to [D] */
#define SGXWS_ATTRIBS_COLOR 0x10000003
/* with the attributes: the buffer's memory is one contiguous range, as a display without
 * an IOMMU scans out (SGXWS_MEM_SCANOUT); the winsys's own bit, not the hardware's */
#define SGXWS_ATTRIBS_CONTIGUOUS_FLAG (1u << 30)
/* Allocate from the top of the VA range. The host tiler's aligned
 * parameter buffers grow from the opposite end to ordinary resources. */
#define SGXWS_ALLOC_HIGH (1u << 29)
/* a full heap the caller recovers from: not logged */
#define SGXWS_ALLOC_RECOVERS (1u << 31)

/* Upload a USSE program to the code heaps (phas.i targets in reloc[] are
 * relocated to where it lands, within its 512 KiB code base window).
 * Returns its device address. */
uint32_t sgxws_usse_upload(struct sgxws_ctx *c, bool vertex, const uint32_t *w,
                           unsigned n, const uint8_t *reloc, unsigned nreloc);
/* the same, its phas.i targets counted from the start of a 1 << window_log2 byte window and
 * none past pc_max (0 when one would be) */
uint32_t sgxws_usse_upload_win(struct sgxws_ctx *c, bool vertex, const uint32_t *w, unsigned n,
                               const uint8_t *reloc, unsigned nreloc, unsigned window_log2,
                               uint32_t pc_max);
/* room for bytes more of code, waiting for the frames before this one if it has to; false: the
 * heap is full of programs in use or of this frame's own, which its submission frees */
bool sgxws_code_ready(struct sgxws_ctx *c, bool vertex, uint32_t bytes);
/* bytes of the PDS pixel ring for this frame: the device address, the CPU's in *cpu */
uint32_t sgxws_pds_pix_alloc(struct sgxws_ctx *c, uint32_t bytes, uint32_t **cpu);


/* host-tiled frames (sgx_frame530.c) */
int sgxws_ht_init(struct sgxws_ctx *c);
void sgxws_ht_fini(struct sgxws_ctx *c);
void sgxws_ht_begin(struct sgxws_ctx *c);
bool sgxws_ht_trim(struct sgxws_ctx *c);
void sgxws_ht_clear(struct sgxws_ctx *c, uint32_t argb, float depth, bool color,
                    bool write_depth, int stencil);
int sgxws_ht_build(struct sgxws_ctx *c, struct sgxws_ht_job *j);

/* The frame rings, for a core's own recorder: bytes of this frame's part
 * (0 when it is full), and the CPU's pointer to an address in it. */
enum sgxws_frame_mem {
   SGXWS_FRAME_PDS_PIX,
   SGXWS_FRAME_PDS_VTX,
   SGXWS_FRAME_GEN,
   SGXWS_FRAME_VDM,
};
uint32_t sgxws_frame_alloc(struct sgxws_ctx *c, enum sgxws_frame_mem m, uint32_t bytes,
                           uint32_t align, uint32_t **cpu);
uint32_t *sgxws_frame_ptr(struct sgxws_ctx *c, enum sgxws_frame_mem m, uint32_t va);
/* Room for bytes more of this frame's part, in one piece: a growing ring
 * takes a chunk of its own for them when the current one is short (what the
 * frame placed before stays where it is). 0, or -ENOSPC when the frame's
 * part or the ring's cap has no more. An allocation of n bytes at alignment
 * a takes at most n + a of it (sgxws_frame_alloc). */
int sgxws_frame_room(struct sgxws_ctx *c, enum sgxws_frame_mem m, uint32_t bytes);

/* SGX544 frames (sgx_frame544_rec.c); build fills c->sgx544_job */
int sgxws_544_init(struct sgxws_ctx *c);
void sgxws_544_fini(struct sgxws_ctx *c);
void sgxws_544_begin(struct sgxws_ctx *c);
int sgxws_544_clear(struct sgxws_ctx *c, uint32_t argb, unsigned wmask, bool write_depth,
                    float depth);
/* whether a clear now ends the render and starts another (sgxws_544_clear) */
bool sgxws_544_clear_ends_render(const struct sgxws_ctx *c);
int sgxws_544_draw(struct sgxws_ctx *c, const struct sgxws_draw *d);
/* whether the frame being recorded has a draw, whose programs its kick will run */
bool sgxws_544_has_draws(const struct sgxws_ctx *c);
/* the frame's last recorded draw's vertex DMAs (*n of them) and its indices (tests): false
 * with none */
bool sgxws_544_last_fetch(const struct sgxws_ctx *c, struct sgx544_vertex_stream *streams,
                          unsigned *n, uint32_t *idx_va, unsigned *n_idx);
int sgxws_544_build(struct sgxws_ctx *c);

/* the words every VDM stream ends with */
void sgxws_vdm_end(struct sgxws_ctx *c);

uint64_t sgxws_now_ns(void);
/* SGX_DEBUG=hosttime: the time now when it is on, else 0; the time since t0 added to phase p */
static inline uint64_t
sgxws_host_t0(const struct sgxws_ctx *c)
{
   return c->dev->host_time ? sgxws_now_ns() : 0;
}

static inline uint64_t
sgxws_host_lap(struct sgxws_ctx *c, enum sgxws_host_phase p, uint64_t t0)
{
   uint64_t now;

   if (!c->dev->host_time)
      return 0;
   now = sgxws_now_ns();
   c->ns_host[p] += now - t0;
   return now;
}
uint32_t sgxws_f32(float x);

#ifdef __cplusplus
}
#endif

#endif
