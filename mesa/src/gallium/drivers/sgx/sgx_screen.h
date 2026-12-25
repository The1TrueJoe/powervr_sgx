/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

#ifndef SGX_SCREEN_H
#define SGX_SCREEN_H

#include "pipe/p_screen.h"
#include "util/simple_mtx.h"
#include "util/pb_slab.h"
#include "util/slab.h"

#include "sgxws.h"

/* SGX_DEBUG=flag,flag... (sgx_drv_debug_options in sgx_screen.c) */
#define SGX_DEBUG_FRAME              (1 << 0)
#define SGX_DEBUG_NIR                (1 << 1)
#define SGX_DEBUG_DRAW               (1 << 2)
#define SGX_DEBUG_SYNC               (1 << 3)
#define SGX_DEBUG_STATS              (1 << 4)
#define SGX_DEBUG_SERIAL             (1 << 5)
#define SGX_DEBUG_HANG_ABORT         (1 << 6)
#define SGX_DEBUG_FLUSH_ALL          (1 << 7)
#define SGX_DEBUG_NO_VCACHE          (1 << 8)
#define SGX_DEBUG_NO_F16             (1 << 9)
#define SGX_DEBUG_FLUSH_RT           (1 << 10)
#define SGX_DEBUG_NO_FF_MEDIUMP      (1 << 11)
#define SGX_DEBUG_NO_ZLS             (1 << 12)
#define SGX_DEBUG_NO_ZERO_COPY       (1 << 13)
#define SGX_DEBUG_NO_LAZY_SCANOUT    (1 << 14)
#define SGX_DEBUG_NO_PHASE_SPLIT     (1 << 15)
#define SGX_DEBUG_NO_F16_SAMPLES     (1 << 16)
#define SGX_DEBUG_NO_PDS_MERGE       (1 << 17)
#define SGX_DEBUG_NO_DEP_F16_SAMPLES (1 << 18)
#define SGX_DEBUG_ZLS_DUMP           (1 << 19)
#define SGX_DEBUG_NO_GLSL130         (1 << 20)
#define SGX_DEBUG_NO_MRT             (1 << 21)
#define SGX_DEBUG_NO_UBO             (1 << 22)
#define SGX_DEBUG_NO_VBO_SLABS       (1 << 23)
#define SGX_DEBUG_NO_TEX_BLITS       (1 << 24)
#define SGX_DEBUG_NO_MERGE           (1 << 25)
#define SGX_DEBUG_NO_VTF             (1 << 26)
#define SGX_DEBUG_NO_TEX3D           (1 << 27)
#define SGX_DEBUG_NO_OCCLUSION       (1 << 28)
#define SGX_DEBUG_CPU_RESOLVE        (1 << 29)
#define SGX_DEBUG_NO_XFB             (1 << 30)
#define SGX_DEBUG_NO_BIGVARY         (1ull << 31)
#define SGX_DEBUG_NO_TBO             (1ull << 32)
#define SGX_DEBUG_NO_CBF             (1ull << 33)
#define SGX_DEBUG_NO_COUNTERS        (1ull << 34)
#define SGX_DEBUG_HT_COMPILE         (1ull << 35)
#define SGX_DEBUG_NATIVE_INTS        (1ull << 36)
#define SGX_DEBUG_NO_BORDER          (1ull << 37)
#define SGX_DEBUG_NO_GROW_RINGS      (1ull << 38)
#define SGX_DEBUG_EXACT_EXP2         (1ull << 39)
#define SGX_DEBUG_SHADOW_PCF         (1ull << 40)
#define SGX_DEBUG_NO_INST_BATCH      (1ull << 41)
#define SGX_DEBUG_NO_NORM16          (1ull << 42)
#define SGX_DEBUG_NO_FLAT_MIXED      (1ull << 43)
#define SGX_DEBUG_NO_ZS_KEEP         (1ull << 44)
#define SGX_DEBUG_NO_SUBDATA_KEEP    (1ull << 45)
#define SGX_DEBUG_NO_DIRECT_UPLOAD   (1ull << 46)
#define SGX_DEBUG_CUBE_LOD           (1ull << 47)
#define SGX_DEBUG_NO_LAZY_CLEAR      (1ull << 48)
#define SGX_DEBUG_NO_ZLS_SAMPLE      (1ull << 49)
#define SGX_DEBUG_NO_FLAT_ZC         (1ull << 50)
#define SGX_DEBUG_VIS_SPLIT          (1ull << 51)
#define SGX_DEBUG_VIS_SPILL          (1ull << 52)
#define SGX_DEBUG_NO_LINE_CLAMP      (1ull << 53)
#define SGX_DEBUG_LINE_ENDS          (1ull << 54)
#define SGX_DEBUG_CUBE_LOD_EXACT     (1ull << 55)
#define SGX_DEBUG_NO_VBUF            (1ull << 56)
#define SGX_DEBUG_VTF                (1ull << 57)
/* from the top, clear of the bits dev adds in order */
#define SGX_DEBUG_NO_EXPORT_FENCE    (1ull << 63)
#define SGX_DEBUG_BRINGUP            (1ull << 62)
#define SGX_DEBUG_GS                 (1ull << 61)

extern uint64_t sgx_drv_debug;
struct sgx_screen;
/* whether occlusion queries count in the ISP's visibility counters (the
 * kernel and microkernel collect them, and SGX_DEBUG=nocounters doesn't ask
 * for #52's store instead): sgx_state.c's q->vis, and the screen name */
bool sgx_vis_counters(const struct sgx_screen *screen);

/* The ES 3.0 pieces, on unless SGX_DEBUG turns them off: GLSL 1.30 and the
 * compiler's native integers (noglsl130), and with them uniform blocks
 * (noubo), vertex texture fetch (novtf), transform feedback (noxfb) and
 * ES 3.0's varying limits (nobigvary); 3D textures in the volume layout
 * (notex3d) */
static inline bool
sgx_glsl130(void)
{
   return !(sgx_drv_debug & SGX_DEBUG_NO_GLSL130);
}

static inline bool
sgx_tex3d(void)
{
   return !(sgx_drv_debug & SGX_DEBUG_NO_TEX3D);
}

static inline bool
sgx_xfb(void)
{
   return sgx_glsl130() && !(sgx_drv_debug & SGX_DEBUG_NO_XFB);
}

static inline bool
sgx_bigvary(void)
{
   return sgx_glsl130() && !(sgx_drv_debug & SGX_DEBUG_NO_BIGVARY);
}

/* 16-bit norm textures kept at 16 bits (F32 planes, sampled from a copy the
 * TPU filters: sgx_tex_srgb16), unless nonorm16 */
static inline bool
sgx_norm16(void)
{
   return sgx_glsl130() && !(sgx_drv_debug & SGX_DEBUG_NO_NORM16);
}
bool sgx_vtf(void);
bool sgx_tbo(void);
bool sgx_gs(void);
/* SGX_DUMP_CODE=dir: every compiled program's instructions written there */
const char *sgx_dump_code_dir(void);

#define SGX_DBG(flag, ...)                                                     \
   do {                                                                        \
      if (sgx_drv_debug & SGX_DEBUG_##flag)                                    \
         fprintf(stderr, "sgx: " __VA_ARGS__);                                 \
   } while (0)

struct sgx_core;

struct sgx_screen {
   struct pipe_screen base;
   int fd;     /* the fd the screen was created on (its key) */
   int dev_fd; /* the fd the services connection lives on */

   /* the services connection; one per screen, used under lock */
   struct sgxws_dev *dev;
   simple_mtx_t lock;
   /* clears held back (sgx_resource.lazy), under lock */
   struct sgx_lazy_clear *lazy[16];
   unsigned n_lazy;
   uint64_t spare_bytes; /* textures' spare copies (p_atomic) */
   /* render-target sets of all its contexts, and its contexts (p_atomic):
    * the kernel's limit on sets is the file's (sgx_draw.c) */
   int rt_sets, rt_ctxs;
   /* The one hardware render context (CCB, parameter buffer) of the process,
    * shared by every pipe context and serialized by the lock, as the DDK runs a
    * GL client on one render context: a second render context with a parameter
    * buffer of its own makes the microkernel's renders slow and then lock up
    * (an application with two GL contexts).  A frame being
    * recorded is flushed when another target or context starts one
    * (sgxws_begin). */
   struct sgxws_ctx *hw;

   struct slab_parent_pool transfer_pool;

   /* buffers' device copies a render may still read: freed once it's done */
   struct {
      struct sgxws_bo bo;
      uint32_t seq;
   } retired[32];
   unsigned n_retired;

   /* resources destroyed while the frame being recorded uses them: freed once
    * that frame is submitted (sgx_resource_destroy) */
   struct sgx_resource **doomed;
   unsigned n_doomed, max_doomed;
   uint64_t doomed_bytes; /* their device copies (under lock) */

   /* Small buffers' device copies, cut from slabs of device memory
    * (sgx_buffer_vbo): a game that re-specifies its vertex buffer every draw
    * (glBufferData, GL_STREAM_DRAW) made and freed a BO each, thousands a
    * second (issue #5).  An entry freed is used again once the kick it was
    * last read by is done */
   struct pb_slabs vbo_slabs;
   bool vbo_slabs_ok;

   /* the screen's first context is made: it drew the warm-up render if one
    * was due (sgx_context.c warm_up); under lock */
   bool warmed;

   /* kmsro: the display device scanout buffers are allocated on */
   bool zero_copy; /* sgxws_device_info.zero_copy, unless SGX_DEBUG=nozerocopy */
   struct renderonly *ro;

   /* the core: what the kernel reports, and what its entry adds */
   const struct sgxws_device_info *info;
   const struct sgx_core *core; /* sgx_core.h */
   char name[48];
};

static inline struct sgx_screen *
sgx_screen(struct pipe_screen *pscreen)
{
   return (struct sgx_screen *)pscreen;
}

struct renderonly;

/* ro: a KMS-only display device that scanout buffers come from (kmsro), or NULL
 */
struct pipe_screen *sgx_screen_create(int fd,
                                      const struct pipe_screen_config *config,
                                      struct renderonly *ro);
void sgx_fence_screen_init(struct sgx_screen *screen);

#endif
