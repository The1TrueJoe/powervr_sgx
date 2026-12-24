/* SPDX-License-Identifier: MIT */
/*
 * wsbm/wsbm_pool.h — libwsbm shim for the psb_video port over vxdu.
 *
 * psb_video only uses libwsbm as a buffer manager: it creates BOs, asks for
 * their device address, waits and synchronizes. Here WsbmBufferObject wraps a
 * vxdu_bo (anonymous memory plus the MSVDX MMU entry vxdu set up) and no
 * kernel side is involved.
 *
 * The implementation is in winsys/psb_ws_vxdu.c
 */
#ifndef WSBM_POOL_H_PORT_
#define WSBM_POOL_H_PORT_

#include <stdint.h>
#include <stddef.h>
#include "vxdu.h"
#include "psb_drm.h"      /* PSB_RELOC_* y flags de placement */

#ifndef WSBM_PL_FLAG_SYSTEM
#define WSBM_PL_FLAG_SYSTEM     0x00000001
#define WSBM_PL_FLAG_TT         0x00000002
#define WSBM_PL_FLAG_VRAM       0x00000004
#define WSBM_PL_FLAG_WC         0x00000008
#define WSBM_PL_FLAG_NO_EVICT   0x00000010
#define WSBM_PL_FLAG_SHARED     0x00000020
#define WSBM_PL_FLAG_CACHED     0x00000040
#define WSBM_PL_FLAG_UNCACHED   0x00000080
#define WSBM_PL_MASK_MEM        0x0000000f
#endif

#define WSBM_SYNCCPU_READ       0x1
#define WSBM_SYNCCPU_WRITE      0x2
#define WSBM_SYNCCPU_DONT_BLOCK 0x4

struct _WsbmBufStorage;
struct _WsbmBufferObject;
struct _WsbmFenceObject;
struct _WsbmFenceMgr;
struct _WsbmThreadFuncs;
struct _WsbmBufferPool;

/* what was the "kernel" part of the BO in the real driver */
struct _WsbmKernelBuf {
    unsigned int  handle;        /* identificador unico (equivale a GEM handle) */
    unsigned int  gpu_offset;    /* VA de dispositivo (== bo.dev) */
    unsigned int  placement;
    unsigned int  fence_type;
};

struct _WsbmBufferObject {
    struct _WsbmKernelBuf kbuf;
    vxdu_bo  bo;                 /* memoria + VA de dispositivo */
    unsigned long size;
    unsigned long alignment;
    unsigned long placement;
    int      refcount;
    int      mapped;
    int      fence;              /* last vxdu fence it was used with */
    int      has_fence;
    int      is_user;            /* user memory (do not free) */
    int      cpu_dirty;          /* the CPU wrote it: flush before the hardware */
    int      stale;              /* the hardware wrote it: invalidate before the CPU reads */
    struct _WsbmBufferPool *pool;
};

/* thread helpers: they do nothing (single-threaded) */
struct _WsbmThreadFuncs {
    unsigned long (*threadInit)(void);
};

struct _WsbmBufferPool {
    struct _WsbmBufferObject *(*createBuffers)(struct _WsbmBufferPool *pool,
                                               size_t size,
                                               size_t alignment,
                                               unsigned placement);
    int  (*destroyBuffers)(struct _WsbmBufferPool *pool);
    int  (*takeDown)(struct _WsbmBufferPool *pool);
    int  fd;
    int  ioctl_offset;
    unsigned num_bos;
};

/* --- init --- */
int  wsbmInit(struct _WsbmThreadFuncs *funcs, void *nodeFuncs);
int  wsbmIsInitialized(void);
void wsbmTakedown(void);
struct _WsbmThreadFuncs *wsbmNullThreadFuncs(void);
struct _WsbmBufferPool *wsbmTTMPoolInit(int fd, unsigned ioctl_offset);

/* --- buffers --- */
int  wsbmGenBuffers(struct _WsbmBufferPool *pool, unsigned num_bufs,
                    struct _WsbmBufferObject **bufs,
                    unsigned long alignment, unsigned long placement);
int  wsbmBOData(struct _WsbmBufferObject *bo, unsigned long size,
                void *user_ptr, void *out_storage, unsigned int flags);
int  wsbmBODataUB(struct _WsbmBufferObject *bo, unsigned long size,
                  void *dummy1, void *dummy2, unsigned int flags,
                  void *user_ptr);
void wsbmBOUnreference(struct _WsbmBufferObject **bo);
unsigned long wsbmBOOffsetHint(struct _WsbmBufferObject *bo);
unsigned long wsbmBOPlacementHint(struct _WsbmBufferObject *bo);
int  wsbmBOSetStatus(struct _WsbmBufferObject *bo, unsigned set, unsigned clr);
int  wsbmBOSetReferenced(struct _WsbmBufferObject *bo, unsigned int kbuf_handle);
void wsbmBOWaitIdle(struct _WsbmBufferObject *bo, unsigned flags);
int  wsbmBOSyncForCpu(struct _WsbmBufferObject *bo, unsigned flags);
int  wsbmBOReleaseFromCpu(struct _WsbmBufferObject *bo, unsigned flags);
void *wsbmBOMap(struct _WsbmBufferObject *bo, unsigned flags);
void wsbmBOUnmap(struct _WsbmBufferObject *bo);

/* --- "kernel buf" --- */
struct _WsbmKernelBuf *wsbmKBuf(struct _WsbmBufferObject *bo);
unsigned int wsbmKBufHandle(struct _WsbmKernelBuf *kbuf);
void wsbmUpdateKBuf(struct _WsbmKernelBuf *kbuf, unsigned long gpu_offset,
                    unsigned placement, unsigned fence_type);
void wsbmWriteLockKernelBO(void);
void wsbmWriteUnlockKernelBO(void);

/* --- fences (the code that uses them is under #if 0; kept for completeness) --- */
struct _WsbmFenceObject *wsbmFenceCreate(struct _WsbmFenceMgr *mgr,
                                         unsigned fence_class, unsigned type,
                                         void *handle, unsigned flags);
int  wsbmFenceFinish(struct _WsbmFenceObject *fence, unsigned type, unsigned flags);
void wsbmFenceUnreference(struct _WsbmFenceObject **fence);
void wsbmFenceMgrTTMTakedown(struct _WsbmFenceMgr *mgr);

/* --- the port's own API (not in libwsbm) --- */
/* Powers the MSVDX up on first use (vxdu_open) and registers the shutdown. */
int  psb_port_hw_open(void);
void psb_port_hw_close(void);
/* Sends the MSVDX the MTX messages starting at <msgs> (msg_size bytes),
 * renumbers the MFLD ids (0x40..0x43 -> 0x82..0x85) as the kernel did,
 * flushes every BO in the list and returns the fence. */
int psb_vxdu_submit(struct _WsbmBufferObject **bos, int nbos,
                    void *msgs, unsigned msg_size);
int psb_vxdu_wait_all(struct _WsbmBufferObject **bos, int nbos, int timeout_ms);

#endif
