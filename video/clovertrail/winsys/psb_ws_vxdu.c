/* SPDX-License-Identifier: MIT */
#include <time.h>
/*
 * psb_ws_vxdu.c — the "winsys" layer of the psb_video port, over the vxdu
 * backend.
 *
 * It replaces libwsbm and the DRM ioctls of the "psb" driver:
 *   - every BO is a vxdu_bo (anonymous memory plus an MSVDX MMU entry)
 *   - wsbmBOOffsetHint() returns the device address, so
 *     psb_cmdbuf_add_relocation() resolves relocations in user space and no
 *     kernel side has to apply them
 *   - submit passes the MTX messages and the BO list to msvdx.ko (vxdu_submit)
 *     and stores the fence in every BO so wsbmBOWaitIdle() waits with
 *     vxdu_bo_wait() and invalidates the cache before the CPU reads
 *
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <pthread.h>

#include <wsbm/wsbm_pool.h>
#include "psb_drv_debug.h"

/* One node for the process, shared by every VADisplay that is initialized. */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_displays;
static int g_fd = -1;
static unsigned g_next_handle = 0x1000;
static struct _WsbmBufferPool g_pool;

/* --- stand-ins for the "psb" DRM driver's ioctls (there are none) --- */
int drmCommandWrite(int fd, unsigned long idx, void *data, unsigned long size)
{ (void)fd; (void)idx; (void)data; (void)size; return -1; }
int drmCommandWriteRead(int fd, unsigned long idx, void *data, unsigned long size)
{ (void)fd; (void)idx; (void)data; (void)size; return -1; }
int drmCommandRead(int fd, unsigned long idx, void *data, unsigned long size)
{ (void)fd; (void)idx; (void)data; (void)size; return -1; }

static int port_verbose(void)
{
    static int v = -1;
    if (v < 0)
        v = getenv("PSB_VIDEO_DEBUG") != NULL;
    return v;
}

int psb_port_hw_open(void)
{
    static int registered;
    static int warned;
    int ret;

    pthread_mutex_lock(&g_lock);
    ret = vxdu_open();            /* does nothing if it is open */
    if (ret) {
        if (!warned)    /* every BO allocation tries again; say it once */
            fprintf(stderr, "psb_ws: vxdu_open failed (%d) - is msvdx.ko loaded?\n", ret);
        warned = 1;
    } else if (!registered) {
        registered = atexit(vxdu_close) == 0;   /* the hardware must never point at freed memory */
    }
    pthread_mutex_unlock(&g_lock);
    return ret;
}

/* Another VADisplay may still have BOs and jobs on the node. */
void psb_port_hw_close(void)
{
    pthread_mutex_lock(&g_lock);
    if (g_displays == 0)
        vxdu_close();
    pthread_mutex_unlock(&g_lock);
}

int wsbmIsInitialized(void)
{
    int n;

    pthread_mutex_lock(&g_lock);
    n = g_displays;
    pthread_mutex_unlock(&g_lock);
    return n > 0;
}

struct _WsbmThreadFuncs *wsbmNullThreadFuncs(void)
{
    static struct _WsbmThreadFuncs funcs;
    return &funcs;
}

int wsbmInit(struct _WsbmThreadFuncs *funcs, void *nodeFuncs)
{
    (void)funcs;
    (void)nodeFuncs;
    pthread_mutex_lock(&g_lock);
    g_displays++;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

void wsbmTakedown(void)
{
    pthread_mutex_lock(&g_lock);
    if (g_displays > 0)
        g_displays--;
    pthread_mutex_unlock(&g_lock);
}

struct _WsbmBufferPool *wsbmTTMPoolInit(int fd, unsigned ioctl_offset)
{
    pthread_mutex_lock(&g_lock);
    g_fd = fd;
    g_pool.fd = fd;
    g_pool.ioctl_offset = ioctl_offset;
    g_pool.takeDown = NULL;
    g_pool.num_bos = 0;
    pthread_mutex_unlock(&g_lock);
    return &g_pool;
}

int wsbmGenBuffers(struct _WsbmBufferPool *pool, unsigned num_bufs,
                   struct _WsbmBufferObject **bufs,
                   unsigned long alignment, unsigned long placement)
{
    unsigned i;

    for (i = 0; i < num_bufs; i++) {
        struct _WsbmBufferObject *bo = calloc(1, sizeof(*bo));
        if (!bo)
            return -ENOMEM;
        bo->pool = pool;
        bo->alignment = alignment ? alignment : 4096;
        bo->placement = placement;
        bo->kbuf.handle = __sync_fetch_and_add(&g_next_handle, 1);
        bo->refcount = 1;
        bo->fence = 0;
        bo->has_fence = 0;
        bufs[i] = bo;
    }
    return 0;
}

int wsbmBOData(struct _WsbmBufferObject *bo, unsigned long size,
               void *user_ptr, void *out_storage, unsigned int flags)
{
    (void)user_ptr;
    (void)out_storage;
    (void)flags;

    if (size == 0)
        size = 4096;
    if (vxdu_bo_alloc(&bo->bo, (uint32_t)size)) {
        fprintf(stderr, "psb_ws: vxdu_bo_alloc(%lu) fallo\n", size);
        return -ENOMEM;
    }
    bo->size = bo->bo.size;
    bo->kbuf.gpu_offset = bo->bo.dev;
    bo->kbuf.placement = (unsigned)bo->placement;
    bo->is_user = 0;
    if (port_verbose())
        fprintf(stderr, "psb_ws: BO handle %u size %lu dev %08x\n",
                bo->kbuf.handle, bo->size, bo->bo.dev);
    return 0;
}

/* Buffer over user memory, used for "user buffers" (vaCreateBuffer with a
 * pointer). That memory is not in the MMU, so it is copied into a BO of our
 * own at the first submit (psb_vxdu_submit -> sync_user_bos). */
int wsbmBODataUB(struct _WsbmBufferObject *bo, unsigned long size,
                 void *dummy1, void *dummy2, unsigned int flags, void *user_ptr)
{
    (void)dummy1;
    (void)dummy2;
    (void)flags;
    if (vxdu_bo_alloc(&bo->bo, (uint32_t)size))
        return -ENOMEM;
    bo->size = bo->bo.size;
    bo->kbuf.gpu_offset = bo->bo.dev;
    bo->kbuf.placement = (unsigned)bo->placement;
    bo->is_user = 1;
    bo->mapped = 1;
    if (user_ptr && size)
        memcpy(bo->bo.cpu, user_ptr, size);
    bo->cpu_dirty = 1;
    return 0;
}

void wsbmBOUnreference(struct _WsbmBufferObject **pbo)
{
    struct _WsbmBufferObject *bo = pbo ? *pbo : NULL;

    if (!bo)
        return;
    if (--bo->refcount > 0)
        return;
    /* the kernel keeps the BO mapped until the MSVDX is done with it */
    if (bo->bo.cpu)
        vxdu_bo_free(&bo->bo);
    free(bo);
    *pbo = NULL;
}

unsigned long wsbmBOOffsetHint(struct _WsbmBufferObject *bo)
{
    /* always != 0: relocations are resolved in user space */
    return bo ? (unsigned long)bo->bo.dev : 0;
}

unsigned long wsbmBOPlacementHint(struct _WsbmBufferObject *bo)
{
    return bo ? bo->placement : 0;
}

int wsbmBOSetStatus(struct _WsbmBufferObject *bo, unsigned set, unsigned clr)
{
    if (!bo)
        return -EINVAL;
    bo->placement = (bo->placement & ~clr) | set;
    return 0;
}

int wsbmBOSetReferenced(struct _WsbmBufferObject *bo, unsigned int kbuf_handle)
{
    if (!bo)
        return -EINVAL;
    bo->kbuf.handle = kbuf_handle;
    return 0;
}

/* Before the CPU touches the buffer: wait for the hardware and drop the
 * cache (clflush invalidates the line; the MSVDX wrote the contents). */
void wsbmBOWaitIdle(struct _WsbmBufferObject *bo, unsigned flags)
{
    (void)flags;
    if (!bo || !bo->has_fence)
        return;
    if (vxdu_bo_wait(&bo->bo, 5000) != 0)
        fprintf(stderr, "psb_ws: timeout esperando fence %d (handle %u)\n",
                bo->fence, bo->kbuf.handle);
    bo->has_fence = 0;
    bo->stale = 1;               /* se invalida al mapear (wsbmBOMap) */
}

int wsbmBOSyncForCpu(struct _WsbmBufferObject *bo, unsigned flags)
{
    if (!bo || !bo->has_fence)
        return 0;
    /* non-blocking poll (vaQuerySurfaceStatus) */
    if (flags & WSBM_SYNCCPU_DONT_BLOCK) {
        if (vxdu_bo_wait(&bo->bo, 0) == 0) {
            bo->has_fence = 0;
            bo->stale = 1;
            return 0;
        }
        return -EBUSY;
    }
    wsbmBOWaitIdle(bo, 0);
    return 0;
}

int wsbmBOReleaseFromCpu(struct _WsbmBufferObject *bo, unsigned flags)
{
    (void)bo;
    (void)flags;
    return 0;
}

void *wsbmBOMap(struct _WsbmBufferObject *bo, unsigned flags)
{
    (void)flags;
    if (!bo || !bo->bo.cpu)
        return NULL;
    if (bo->stale) {
        vxdu_flush(bo->bo.cpu, bo->size);
        bo->stale = 0;
    }
    bo->mapped = 1;
    bo->cpu_dirty = 1;
    return bo->bo.cpu;
}

void wsbmBOUnmap(struct _WsbmBufferObject *bo)
{
    if (!bo)
        return;
    bo->mapped = 0;
    if (bo->bo.cpu && bo->cpu_dirty) {
        vxdu_flush(bo->bo.cpu, bo->size);
        bo->cpu_dirty = 0;
    }
}

struct _WsbmKernelBuf *wsbmKBuf(struct _WsbmBufferObject *bo)
{
    return bo ? &bo->kbuf : NULL;
}

unsigned int wsbmKBufHandle(struct _WsbmKernelBuf *kbuf)
{
    return kbuf ? kbuf->handle : 0;
}

void wsbmUpdateKBuf(struct _WsbmKernelBuf *kbuf, unsigned long gpu_offset,
                    unsigned placement, unsigned fence_type)
{
    if (!kbuf)
        return;
    if (gpu_offset)
        kbuf->gpu_offset = (unsigned)gpu_offset;
    kbuf->placement = placement;
    kbuf->fence_type = fence_type;
}

void wsbmWriteLockKernelBO(void) { }
void wsbmWriteUnlockKernelBO(void) { }

struct _WsbmFenceObject {
    int dummy;
};

struct _WsbmFenceObject *wsbmFenceCreate(struct _WsbmFenceMgr *mgr,
                                         unsigned fence_class, unsigned type,
                                         void *handle, unsigned flags)
{
    (void)mgr; (void)fence_class; (void)type; (void)handle; (void)flags;
    return NULL;
}

int wsbmFenceFinish(struct _WsbmFenceObject *fence, unsigned type, unsigned flags)
{
    (void)fence; (void)type; (void)flags;
    return 0;
}

void wsbmFenceUnreference(struct _WsbmFenceObject **fence)
{
    (void)fence;
}

void wsbmFenceMgrTTMTakedown(struct _WsbmFenceMgr *mgr)
{
    (void)mgr;
}

/*
 * Submit: flush every BO, renumber the "MFLD" ids as the psb kernel did
 * (0x40..0x43 -> 0x82..0x85), and hand the messages to msvdx.ko.
 * kernel (0x40..0x43 -> 0x82..0x85, ver psb_msvdx_map_command()) y envio.
 */
int psb_vxdu_submit(struct _WsbmBufferObject **bos, int nbos,
                    void *msgs, unsigned msg_size)
{
    int i, fence;
    uint32_t *m = (uint32_t *)msgs;
    unsigned pos, patched = 0;

    struct timespec ts0, ts1;
    size_t flushed = 0;
    clock_gettime(CLOCK_MONOTONIC, &ts0);
    for (i = 0; i < nbos; i++) {
        /* only what the CPU wrote; the surfaces are written by the hardware */
        if (bos[i] && bos[i]->bo.cpu && bos[i]->cpu_dirty) {
            vxdu_bo_flush(&bos[i]->bo);
            flushed += bos[i]->bo.size;
            bos[i]->cpu_dirty = bos[i]->mapped;   /* mapped ones may be written again */
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &ts1);
    if (getenv("VXDU_STATS"))
        fprintf(stderr, "psb_ws: flush %d bos %zu KB %.2f ms\n", nbos, flushed >> 10,
                (ts1.tv_sec - ts0.tv_sec) * 1e3 + (ts1.tv_nsec - ts0.tv_nsec) / 1e6);

    /* reescritura de ids host-emulados a ids de firmware */
    for (pos = 0; pos + 4 <= msg_size;) {
        uint32_t size = m[pos / 4] & 0xff;
        uint32_t id = (m[pos / 4] >> 8) & 0xff;
        if (size < 4 || pos + size > msg_size)
            break;
        if (id >= 0x40 && id <= 0x43) {
            uint32_t newid = id - 0x40 + 0x82;      /* DEBLOCK..HOST_BE_OPP */
            m[pos / 4] = (m[pos / 4] & 0xffff00ff) | (newid << 8);
            patched++;
        }
        pos += size;
    }

    {
        uint32_t handles[256];
        int nh = 0;
        for (i = 0; i < nbos && nh < 256; i++)
            if (bos[i] && bos[i]->bo.handle)
                handles[nh++] = bos[i]->bo.handle;
        fence = vxdu_submit(handles, nh, (uint32_t *)msgs, msg_size);
    }
    if (port_verbose())
        fprintf(stderr, "psb_ws: submit %u bytes, %d bufs, ids MFLD=%u, fence=%d\n",
                msg_size, nbos, patched, fence);
    if (fence > 0) {
        for (i = 0; i < nbos; i++) {
            if (bos[i]) {
                bos[i]->fence = fence;
                bos[i]->has_fence = 1;
            }
        }
    }
    return fence;
}

int psb_vxdu_wait_all(struct _WsbmBufferObject **bos, int nbos, int timeout_ms)
{
    int ret = 0, i;
    for (i = 0; i < nbos; i++) {
        if (!bos[i] || !bos[i]->has_fence)
            continue;
        if (vxdu_bo_wait(&bos[i]->bo, timeout_ms) != 0)
            ret = -1;
        bos[i]->has_fence = 0;
        if (bos[i]->bo.cpu)
            vxdu_flush(bos[i]->bo.cpu, bos[i]->size);
    }
    return ret;
}
