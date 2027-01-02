/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * sgxws over the powervr_sgx DRM driver (docs/UAPI.md).
 *
 * The kernel owns every structure the microkernel reads: the HW render
 * context and PB (CREATE_CONTEXT), the RT data and render details
 * (CREATE_RT_DATASET), the TA command.  The client keeps what the hardware
 * reads as data, in its own VM: VDM streams, TA state, PDS and USSE programs,
 * vertices, textures, surfaces.  A frame is one SUBMIT_JOBS render job whose
 * client parts are the render and TA kick command structs of the uAPI header
 * (docs/UAPI.md section 3), with the SGX545 extension for the ZLS words.
 *
 * Addresses: the client picks every mapping's address in the heaps
 * DEV_QUERY returns.  USSE code lives in code objects, which have no CPU
 * mapping: the rings keep a copy, and what was written since the last kick
 * is uploaded (UPLOAD_CODE) before it, only ever past what was uploaded
 * before (D12).
 *
 * Completion: every job signals the next point of one timeline syncobj per
 * device.  A context's kick waits on the point its job got; a buffer's CPU
 * wait on the point of the last job that wrote it.  The kernel does no
 * implicit sync: for a shared (imported or exported) buffer the job waits on
 * its dma-buf's fences (DMA_BUF_IOCTL_EXPORT_SYNC_FILE), and its own fence is
 * added to them after the submit (DMA_BUF_IOCTL_IMPORT_SYNC_FILE), so the
 * buffer's other users (X, the display, other clients) order against it.
 */

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>

#include <xf86drm.h>

#include "drm-uapi/dma-buf.h"
#include "drm-uapi/powervr_sgx_drm.h"
#include "util/libsync.h"
#include "util/macros.h"
#include "util/simple_mtx.h"
#include "util/u_atomic.h"
#include "util/u_math.h"
#include "util/vma.h"

#include "sgx_frame.h"

/* A scene as two TA kicks: the frame's stream, then one with only the
 * terminate words (what the powervr_sgx tests run: drm/tests) */
#define TA_KICKS 2

/* client heaps, by the uAPI's heap index */
static const enum sgx_heap heap_ids[DRM_POWERVR_SGX_HEAP_COUNT] = {
   [DRM_POWERVR_SGX_HEAP_GENERAL] = SGX_HEAP_GENERAL,
   [DRM_POWERVR_SGX_HEAP_PDS_PIXEL] = SGX_HEAP_PDSPIXEL,
   [DRM_POWERVR_SGX_HEAP_PDS_VERTEX] = SGX_HEAP_PDSVERTEX,
   [DRM_POWERVR_SGX_HEAP_USSE_PIXEL] = SGX_HEAP_PIXSHADER,
   [DRM_POWERVR_SGX_HEAP_USSE_VERTEX] = SGX_HEAP_VTXSHADER,
   [DRM_POWERVR_SGX_HEAP_TEXTURE] = SGX_HEAP_TEXTURE,
};

/* a buffer freed while jobs submitted before may still use it: unmapped
 * once the timeline passes point */
struct zombie {
   uint32_t handle;
   uint64_t va, size;
   enum sgx_heap heap;
   uint64_t point;
};

/* Freed buffers kept for reuse.  glamor makes and frees pixmaps all the
 * time, and a new buffer's first map allocates its pages and makes them
 * write-combined: a cache flush, and a TLB flush on every CPU.  Never a buffer
 * another device or process has seen; handed out again only once the
 * timeline is past every job submitted before it was freed. */
#define PSGX_CACHE_BYTES (32u << 20)
#define PSGX_CACHE_MAX_BO (PSGX_CACHE_BYTES / 4)
#define PSGX_CACHE_NS 1000000000ull /* idle for longer: released */

struct cached_bo {
   struct psgx_bo *bo;
   uint64_t point;    /* the last job that may still use it */
   uint64_t freed_ns;
};

/* the uAPI this backend speaks: the driver's DRM major version */
#define PSGX_UAPI_MAJOR 1

struct psgx_bo;

/* a shared buffer a job uses (dma-buf fences) */
struct shared_use {
   struct psgx_bo *bo;
   bool write;
};

struct psgx_dev {
   struct sgxws_dev base;
   int fd;
   uint64_t render_exts; /* the render extensions this core accepts */
   uint64_t transfer_exts; /* and the transfer's */
   bool lost;         /* -EIO: the GPU couldn't be recovered; nothing is sent */
   bool export_fence; /* export_pending_writes (off: SGX_DEBUG=noexportfence) */
   unsigned pb_pages; /* the parameter buffer's size (0: the kernel's) */
   uint32_t vm;       /* VM context */
   uint32_t timeline; /* syncobj: every job signals the next point */
   /* binary syncobjs: a job's wait on its shared buffers' dma-buf fences,
    * and its fence for them */
   uint32_t in_sync, out_sync;
   simple_mtx_t lock; /* the address space, the timeline's points, the zombies */
   struct util_vma_heap vma[16]; /* by heap id */
   bool has_heap[16];
   uint64_t pds_heap_size;  /* the PDS-pixel heap's span, for its alias window */
   bool pds_alias_reserved; /* that window taken out of the general heap */
   uint64_t point; /* the last point a job was given */
   struct zombie *zombies;
   unsigned n_zombies, max_zombies;
   struct psgx_bo **imports; /* imported buffers, to share one GEM handle */
   unsigned n_imports, max_imports;
   struct cached_bo *cache; /* oldest first */
   unsigned n_cache, max_cache;
   uint64_t cache_bytes;
   uint64_t done; /* the timeline's value when last read */
   /* a host-tiled core's last transfers, to submit again when a reset loses
    * them (ht_resubmit): each frame redraws its target whole */
   struct ht_saved {
      uint64_t point; /* 0: none */
      struct sgxws_ctx *c;
      unsigned slot; /* its kick_point() */
      uint32_t gen;  /* the context it went to (psgx_ctx.gen) */
      struct drm_powervr_sgx_cmd_transfer xfer;
      struct drm_powervr_sgx_ext_sgx530_transfer ext;
      unsigned n_parts;     /* its transfers (ht_submit) */
      uint32_t part_stride;
      struct drm_powervr_sgx_cache_range ranges[4];
      unsigned n_ranges, n_sh;
      struct shared_use sh[2];
      struct psgx_bo *target, *pb; /* a free of either drops the entry */
   } ht_saved[8];
   unsigned ht_next;
};

struct psgx_bo {
   struct sgxws_bo_impl base;
   struct psgx_dev *dev;
   uint32_t handle;
   uint32_t va;
   enum sgx_heap heap;
   bool code;     /* a code object: map is a copy */
   bool shared;   /* imported or exported: synced through its dma-buf */
   bool seen;     /* its handle went outside the winsys: never cached */
   bool contig;   /* asked for contiguous memory (a scanout buffer): never cached, the
                     memory goes back to the kernel's contiguous area */
   int dmabuf_fd; /* shared: the dma-buf, for its fences; else -1 */
   unsigned refs; /* imports of the same dma-buf */
   void *map;
   uint64_t write_point; /* the last job that writes it */
};

/* kicks in flight: c->slots frames of a pre-pass, the frame and its lanes
 * each (a power of two, so the kick number's wrap keeps the order) */
#define PSGX_POINTS 64
static_assert(SGXWS_MAX_SLOTS * (2 + SGXWS_LANES) <= PSGX_POINTS, "kicks");

static inline unsigned
kick_point(uint32_t seq)
{
   return seq % PSGX_POINTS;
}

struct psgx_ctx {
   uint32_t handle;
   uint32_t xhandle;            /* the TA route's transfer context, for the frames
                                   its TA doesn't take (0: none) */
   uint64_t last[2];            /* the TA route's last point on handle, xhandle */
   uint32_t gen;                /* kernel contexts made after resets */
   uint64_t point[PSGX_POINTS]; /* by kick_point() */
};

static const struct sgxws_kif psgx_kif;

static struct psgx_dev *
ddev(struct sgxws_dev *d)
{
   return (struct psgx_dev *)d;
}

static struct psgx_bo *
dbo(const struct sgxws_bo *bo)
{
   return (struct psgx_bo *)bo->impl;
}

static int
xioctl(int fd, unsigned long req, void *arg)
{
   return drmIoctl(fd, req, arg) ? -errno : 0;
}

/* ------------------------------------------------------------------ timeline */

/* 0 once the timeline has reached point; timeout 0 polls */
static int
timeline_wait(struct psgx_dev *dd, uint64_t point, unsigned timeout_ms)
{
   int64_t abs = timeout_ms
                    ? (int64_t)(sgxws_now_ns() + (uint64_t)timeout_ms * 1000000)
                    : 0;
   int e;

   if (!point)
      return 0;
   e = drmSyncobjTimelineWait(dd->fd, &dd->timeline, &point, 1, abs, 0, NULL);
   return e == -ETIME ? -ETIMEDOUT : e;
}

/* A host-tiled core's hung transfer is reset by the kernel once its job
 * timeout (2 s by default) runs out.  A wait that gives up first lets the
 * next frame go to the hung GPU, and the reset loses it too: wait for the
 * reset instead. */
#define HT_RESET_WAIT_MS 3000

static uint64_t ht_resubmit(struct psgx_dev *dd, uint64_t point);
static uint64_t timeline_value(struct psgx_dev *dd);

/* longer than the kernel lets a job run (five 2 s job timeouts) and reset */
#define WAIT_STALL_MS 12000

/* wait for a job's point.  On a host-tiled core a wait outlasts the reset
 * of a hung job, and a job the reset lost goes again (at most twice): the
 * wait is then for its new point, and *point is updated to it. */
static int
frame_wait(struct psgx_dev *dd, uint64_t *point, unsigned timeout_ms)
{
   int e = timeline_wait(dd, *point, timeout_ms);

   if (!timeout_ms)
      return e;
   /* The kernel signals every job's point: done, at its timeout with an
    * error, or with -ENODEV once the GPU is lost.  A render still drawing
    * gets up to five 2 s timeouts (pvrsgx_job.c), so a queue can take far
    * longer than timeout_ms and still finish, and a map read before then
    * gets stale texels: the wait goes on in timeout_ms steps, and gives up
    * only after WAIT_STALL_MS in which no job finished. */
   if (!dd->base.core->host_tiled) {
      uint64_t seen = timeline_value(dd);
      unsigned still = timeout_ms;

      while (e == -ETIMEDOUT && still < WAIT_STALL_MS) {
         uint64_t v;

         e = timeline_wait(dd, *point, timeout_ms);
         v = timeline_value(dd);
         still = v == seen ? still + timeout_ms : 0;
         seen = v;
      }
      return e;
   }
   for (int tries = 0;; tries++) {
      uint64_t again;

      if (e == -ETIMEDOUT)
         e = timeline_wait(dd, *point, HT_RESET_WAIT_MS);
      if (e || tries == 2)
         return e;
      simple_mtx_lock(&dd->lock);
      again = ht_resubmit(dd, *point);
      simple_mtx_unlock(&dd->lock);
      if (!again)
         return 0;
      *point = again;
      e = timeline_wait(dd, again, timeout_ms);
   }
}

static uint64_t
timeline_value(struct psgx_dev *dd)
{
   uint64_t v = 0;

   drmSyncobjQuery(dd->fd, &dd->timeline, &v, 1);
   return v;
}

/* ------------------------------------------------------------------ memory */

/* VM_BIND: ops applied in order, all or nothing; synchronous */
static int
vm_bind(struct psgx_dev *dd, struct drm_powervr_sgx_vm_bind_op *ops, unsigned n)
{
   struct drm_powervr_sgx_ioctl_vm_bind_args a = {
      .vm_context_handle = dd->vm,
      .flags = DRM_POWERVR_SGX_VM_BIND_FLAG_SYNC,
      .ops = {.stride = sizeof(*ops), .count = n, .array = (uintptr_t)ops},
   };

   return xioctl(dd->fd, DRM_IOCTL_POWERVR_SGX_VM_BIND, &a);
}

static struct drm_powervr_sgx_vm_bind_op
unmap_op(uint64_t va, uint64_t size)
{
   return (struct drm_powervr_sgx_vm_bind_op){
      .op = DRM_POWERVR_SGX_VM_BIND_OP_UNMAP,
      .device_addr = va,
      .size = size,
   };
}

static void
vm_unmap(struct psgx_dev *dd, uint64_t va, uint64_t size)
{
   struct drm_powervr_sgx_vm_bind_op op = unmap_op(va, size);
   int e = vm_bind(dd, &op, 1);

   if (e)
      mesa_loge("sgx: VM unmap %#llx +%#llx failed: %d", (unsigned long long)va,
                (unsigned long long)size, e);
}

/* a GEM object made or opened (an import), and closed: SGX_STATS counts
 * them (with or without the lock) */
static void
gem_made(struct psgx_dev *dd, uint64_t size)
{
   p_atomic_inc(&dd->base.gem_live);
   p_atomic_inc(&dd->base.gem_made);
   p_atomic_add(&dd->base.gem_bytes, size);
}

static void
gem_close(struct psgx_dev *dd, uint32_t handle, uint64_t size)
{
   struct drm_gem_close a = {.handle = handle};

   xioctl(dd->fd, DRM_IOCTL_GEM_CLOSE, &a);
   p_atomic_dec(&dd->base.gem_live);
   p_atomic_inc(&dd->base.gem_closed);
   p_atomic_add(&dd->base.gem_bytes, -(int64_t)size);
}

/*
 * A USSE2 core's PDS fetches some pixel programs at their address | b31: a
 * pixel control word with b13 or b14 (every working one has b13) makes the
 * PDS read the secondary's or the primary's program there, from the general
 * heap (sgx544-a31.md, "Background word 1"; the blit's -3). So each PDS-pixel
 * buffer is mapped a second time at that alias, and the general heap keeps
 * the PDS-pixel heap's alias window free for it.
 */
#define PDS_ALIAS_FLAG 0x80000000u

static bool
pds_aliased(const struct psgx_dev *dd, enum sgx_heap heap)
{
   return heap == SGX_HEAP_PDSPIXEL && dd->base.core &&
          dd->base.core->usse == SGX_USSE2;
}

/* unmap and close the zombies the GPU is done with; with the lock held */
static void
reap(struct psgx_dev *dd, bool all)
{
   uint64_t done;
   unsigned n = 0;

   if (!dd->n_zombies)
      return;
   if (all)
      timeline_wait(dd, dd->point, 5000);
   done = timeline_value(dd);
   /* the done ones' unmaps in as few VM_BINDs as the kernel takes */
   {
      struct drm_powervr_sgx_vm_bind_op ops[256];
      unsigned nops = 0;

      for (unsigned i = 0; i < dd->n_zombies; i++) {
         struct zombie *z = &dd->zombies[i];

         if (z->point > done && !all)
            continue;
         ops[nops++] = unmap_op(z->va, z->size);
         if (pds_aliased(dd, z->heap))
            ops[nops++] = unmap_op(z->va | PDS_ALIAS_FLAG, z->size);
         if (nops >= ARRAY_SIZE(ops) - 1) {
            if (vm_bind(dd, ops, nops))
               mesa_loge("sgx: VM unmap of %u buffers failed", nops);
            nops = 0;
         }
      }
      if (nops && vm_bind(dd, ops, nops))
         mesa_loge("sgx: VM unmap of %u buffers failed", nops);
   }
   for (unsigned i = 0; i < dd->n_zombies; i++) {
      struct zombie *z = &dd->zombies[i];

      if (z->point > done && !all) {
         dd->zombies[n++] = *z;
         continue;
      }
      gem_close(dd, z->handle, z->size);
      dd->base.zombie_bytes -= z->size;
      util_vma_heap_free(&dd->vma[z->heap], z->va, z->size);
   }
   dd->n_zombies = n;
   dd->base.zombies = n;
}

/* a buffer's handle, address and mapping go; with the lock held.  Its unmap
 * and close wait for the jobs up to point. */
static void
bo_release(struct psgx_dev *dd, struct psgx_bo *impl, uint64_t point)
{
   if (dd->n_zombies == dd->max_zombies) {
      unsigned max = dd->max_zombies ? 2 * dd->max_zombies : 64;
      struct zombie *z = realloc(dd->zombies, max * sizeof(*z));

      if (!z) {
         /* nowhere to keep it: wait for the GPU instead */
         reap(dd, true);
         timeline_wait(dd, dd->point, 5000);
      } else {
         dd->zombies = z;
         dd->max_zombies = max;
      }
   }
   if (dd->n_zombies < dd->max_zombies) {
      dd->zombies[dd->n_zombies++] = (struct zombie){
         impl->handle, impl->va, impl->base.size, impl->heap, point,
      };
      dd->base.zombies = dd->n_zombies;
      dd->base.zombie_bytes += impl->base.size;
   } else {
      vm_unmap(dd, impl->va, impl->base.size);
      if (pds_aliased(dd, impl->heap))
         vm_unmap(dd, impl->va | PDS_ALIAS_FLAG, impl->base.size);
      gem_close(dd, impl->handle, impl->base.size);
      util_vma_heap_free(&dd->vma[impl->heap], impl->va, impl->base.size);
   }
   if (impl->code)
      free(impl->map);
   else if (impl->map)
      munmap(impl->map, impl->base.size);
   if (impl->dmabuf_fd >= 0)
      close(impl->dmabuf_fd);
   free(impl);
}

/* the cached buffers idle for too long go, and the oldest while over keep
 * bytes; with the lock held */
static void
cache_trim(struct psgx_dev *dd, uint64_t keep)
{
   uint64_t now = sgxws_now_ns();
   unsigned n = 0;

   while (n < dd->n_cache &&
          (dd->cache_bytes > keep ||
           now - dd->cache[n].freed_ns > PSGX_CACHE_NS)) {
      dd->cache_bytes -= dd->cache[n].bo->base.size;
      bo_release(dd, dd->cache[n].bo, dd->cache[n].point);
      n++;
   }
   if (n) {
      memmove(dd->cache, dd->cache + n, (dd->n_cache - n) * sizeof(*dd->cache));
      dd->n_cache -= n;
   }
   dd->base.cached = dd->n_cache;
   dd->base.cached_bytes = dd->cache_bytes;
}

/* allocation sizes above 16 KiB in quarter steps of a power of two, so a
 * freed buffer fits the next one of about its size (25% at most to spare) */
static uint64_t
bucket_size(uint64_t bytes)
{
   if (bytes <= 0x4000)
      return bytes;
   return ALIGN_POT(bytes, 1ull << (util_logbase2_64(bytes) - 2));
}

/* a cached buffer of exactly this heap, size and alignment that no job uses
 * any more, newest first; with the lock held */
static struct psgx_bo *
cache_take(struct psgx_dev *dd, enum sgx_heap heap, uint64_t bytes,
           uint64_t align)
{
   bool read = false;

   cache_trim(dd, PSGX_CACHE_BYTES);
   for (unsigned i = dd->n_cache; i-- > 0;) {
      struct cached_bo *c = &dd->cache[i];
      struct psgx_bo *impl = c->bo;

      if (impl->heap != heap || impl->base.size != bytes ||
          (impl->va & (align - 1)))
         continue;
      /* idle by the timeline, not by assumption */
      if (c->point > dd->done && !read) {
         dd->done = timeline_value(dd);
         read = true;
      }
      if (c->point > dd->done) {
         dd->base.bo_busy++;
         continue;
      }
      dd->cache_bytes -= bytes;
      memmove(c, c + 1, (dd->n_cache - i - 1) * sizeof(*c));
      dd->n_cache--;
      dd->base.cached = dd->n_cache;
      dd->base.cached_bytes = dd->cache_bytes;
      return impl;
   }
   return NULL;
}

/* a freed buffer into the cache, or false; with the lock held */
static bool
cache_put(struct psgx_dev *dd, struct psgx_bo *impl)
{
   if (impl->seen || impl->shared || impl->dmabuf_fd >= 0 || impl->code || impl->contig ||
       impl->base.size > PSGX_CACHE_MAX_BO)
      return false;
   if (dd->n_cache == dd->max_cache) {
      unsigned max = dd->max_cache ? 2 * dd->max_cache : 64;
      struct cached_bo *c = realloc(dd->cache, max * sizeof(*c));

      if (!c)
         return false;
      dd->cache = c;
      dd->max_cache = max;
   }
   dd->cache[dd->n_cache++] = (struct cached_bo){
      impl, dd->point, sgxws_now_ns(),
   };
   dd->cache_bytes += impl->base.size;
   dd->base.cached = dd->n_cache;
   dd->base.cached_bytes = dd->cache_bytes;
   cache_trim(dd, PSGX_CACHE_BYTES);
   return true;
}

/* an address for size bytes in a heap; with the lock held */
static uint64_t
va_alloc(struct psgx_dev *dd, enum sgx_heap heap, uint64_t size, uint64_t align)
{
   uint64_t va;

   reap(dd, false);
   va = util_vma_heap_alloc(&dd->vma[heap], size, align);
   if (!va && (dd->n_zombies || dd->n_cache)) {
      cache_trim(dd, 0); /* memory pressure: the cache goes */
      reap(dd, true);
      va = util_vma_heap_alloc(&dd->vma[heap], size, align);
   }
   return va;
}

static int
vm_map(struct psgx_dev *dd, uint32_t handle, uint64_t va, uint64_t size)
{
   struct drm_powervr_sgx_vm_bind_op op = {
      .op = DRM_POWERVR_SGX_VM_BIND_OP_MAP,
      .handle = handle,
      .device_addr = va,
      .size = size,
   };

   return vm_bind(dd, &op, 1);
}

/* the alias window out of the general heap, once; with the lock held */
static bool
pds_alias_reserve(struct psgx_dev *dd)
{
   uint64_t lo = dd->base.heap_base[SGX_HEAP_PDSPIXEL];

   if (dd->pds_alias_reserved)
      return true;
   if (!util_vma_heap_alloc_addr(&dd->vma[SGX_HEAP_GENERAL], lo | PDS_ALIAS_FLAG,
                                 dd->pds_heap_size))
      return false;
   dd->pds_alias_reserved = true;
   return true;
}

/* A buffer object; contig: its memory one contiguous range when the kernel can (a scanout
 * buffer), else an ordinary one (a kernel before DRM_POWERVR_SGX_BO_CONTIGUOUS refuses the flag) */
static int
create_bo(struct psgx_dev *dd, uint64_t size, bool code, bool contig, uint32_t *handle)
{
   struct drm_powervr_sgx_ioctl_create_bo_args a = {
      .size = size,
      .flags = code     ? DRM_POWERVR_SGX_BO_CODE
               : contig ? DRM_POWERVR_SGX_BO_ALLOW_CPU_ACCESS | DRM_POWERVR_SGX_BO_CONTIGUOUS
                        : DRM_POWERVR_SGX_BO_ALLOW_CPU_ACCESS,
   };
   int e = xioctl(dd->fd, DRM_IOCTL_POWERVR_SGX_CREATE_BO, &a);

   if (e == -EINVAL && contig) {
      a.flags = DRM_POWERVR_SGX_BO_ALLOW_CPU_ACCESS;
      e = xioctl(dd->fd, DRM_IOCTL_POWERVR_SGX_CREATE_BO, &a);
   }

   *handle = a.handle;
   if (!e)
      gem_made(dd, size);
   return e;
}

static int
psgx_bo_alloc(struct sgxws_dev *d, struct sgxws_bo *bo, enum sgx_heap heap,
              uint32_t attribs, uint32_t size, uint32_t align)
{
   struct psgx_dev *dd = ddev(d);
   struct psgx_bo *impl;
   uint64_t bytes = ((uint64_t)size + 0xfff) & ~0xfffull, va;
   bool code = heap == SGX_HEAP_PIXSHADER || heap == SGX_HEAP_VTXSHADER;
   /* a scanout buffer: never one from the cache, whose memory isn't contiguous */
   bool contig = !code && (attribs & SGXWS_ATTRIBS_CONTIGUOUS_FLAG);
   int e;

   /* textures go to the general heap when there is no texture heap (TEX.md:
    * convention only) */
   if (heap == SGX_HEAP_TEXTURE && !dd->has_heap[heap])
      heap = SGX_HEAP_GENERAL;
   if (heap >= 16 || !dd->has_heap[heap])
      return -EINVAL;
   d->bo_allocs++;
   /* Only reusable allocations need a size class. Larger buffers
    * never enter cache_put and padding them costs contiguous GPU VA. */
   if (!code && !contig && bytes <= PSGX_CACHE_MAX_BO) {
      bytes = bucket_size(bytes);
      simple_mtx_lock(&dd->lock);
      impl = cache_take(dd, heap, bytes, align > 0x1000 ? align : 0x1000);
      simple_mtx_unlock(&dd->lock);
      if (impl) {
         d->bo_cached++;
         /* its free took the last reference: one again, or the next free
          * takes it below zero and the buffer is never freed (each buffer
          * the cache gave out leaked, until the process exited) */
         impl->refs = 1;
         impl->write_point = 0;
         impl->base.cpu_dirty = false;
         /* zero as new pages are, but textures: their contents are
          * undefined until written, and they are the big ones */
         if (heap != SGX_HEAP_TEXTURE)
            memset(impl->map, 0, bytes);
         bo->impl = &impl->base;
         bo->va = impl->va;
         bo->map = impl->map;
         return 0;
      }
   }
   if (!(impl = calloc(1, sizeof(*impl))))
      return -ENOMEM;
   impl->base.kif = &psgx_kif;
   impl->base.size = (uint32_t)bytes;
   impl->dev = dd;
   impl->heap = heap;
   impl->code = code;
   impl->contig = contig;
   impl->dmabuf_fd = -1;
   impl->refs = 1;
   e = create_bo(dd, bytes, code, contig, &impl->handle);
   if (e && dd->n_cache) {
      /* memory pressure: the cache goes */
      simple_mtx_lock(&dd->lock);
      cache_trim(dd, 0);
      reap(dd, true);
      simple_mtx_unlock(&dd->lock);
      e = create_bo(dd, bytes, code, contig, &impl->handle);
   }
   if (e) {
      mesa_loge("sgx: CREATE_BO %#llx failed: %d", (unsigned long long)bytes,
                e);
      free(impl);
      return e;
   }
   d->bo_new_bytes += bytes;
   d->bo_new_max = MAX2(d->bo_new_max, (uint32_t)bytes);
   if (code) {
      impl->map = calloc(1, bytes);
      e = impl->map ? 0 : -ENOMEM;
   } else {
      struct drm_powervr_sgx_ioctl_get_bo_mmap_offset_args mo = {
         .handle = impl->handle};

      if (!(e =
               xioctl(dd->fd, DRM_IOCTL_POWERVR_SGX_GET_BO_MMAP_OFFSET, &mo))) {
         impl->map = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED,
                          dd->fd, mo.offset);
         if (impl->map == MAP_FAILED) {
            impl->map = NULL;
            e = -errno;
         }
      }
   }
   if (e)
      goto fail_bo;

   simple_mtx_lock(&dd->lock);
   /* Keep aligned per-slot scratch out of the middle of the resource
    * range. The heap lock covers placement as well as the allocation. */
   dd->vma[heap].alloc_high = attribs & SGXWS_ALLOC_HIGH;
   va = va_alloc(dd, heap, bytes, align > 0x1000 ? align : 0x1000);
   dd->vma[heap].alloc_high = false;
   simple_mtx_unlock(&dd->lock);
   if (!va) {
      /* (a full texture heap is the caller's to fall back from, and a full code heap to empty) */
      if (heap != SGX_HEAP_TEXTURE && !code && !(attribs & SGXWS_ALLOC_RECOVERS))
         mesa_loge("sgx: heap %u has no room for %#llx bytes", heap,
                   (unsigned long long)bytes);
      e = -ENOMEM;
      goto fail_map;
   }
   if ((e = vm_map(dd, impl->handle, va, bytes))) {
      mesa_loge("sgx: VM_BIND map of heap %u at %#llx +%#llx failed: %d", heap,
                (unsigned long long)va, (unsigned long long)bytes, e);
      simple_mtx_lock(&dd->lock);
      util_vma_heap_free(&dd->vma[heap], va, bytes);
      simple_mtx_unlock(&dd->lock);
      goto fail_map;
   }
   if (pds_aliased(dd, heap)) {
      simple_mtx_lock(&dd->lock);
      e = pds_alias_reserve(dd) ? 0 : -ENOSPC;
      simple_mtx_unlock(&dd->lock);
      if (!e)
         e = vm_map(dd, impl->handle, va | PDS_ALIAS_FLAG, bytes);
      if (e) {
         mesa_loge("sgx: the PDS alias at %#llx failed: %d",
                   (unsigned long long)(va | PDS_ALIAS_FLAG), e);
         vm_unmap(dd, va, bytes);
         simple_mtx_lock(&dd->lock);
         util_vma_heap_free(&dd->vma[heap], va, bytes);
         simple_mtx_unlock(&dd->lock);
         goto fail_map;
      }
   }
   impl->va = (uint32_t)va;
   bo->impl = &impl->base;
   bo->va = impl->va;
   bo->map = impl->map;
   if (d->verbose)
      mesa_logi("sgx: heap %2u %#010x +%#x%s", heap, bo->va, size,
                code ? " (code)" : "");
   return 0;

fail_map:
   if (code)
      free(impl->map);
   else if (impl->map)
      munmap(impl->map, bytes);
fail_bo:
   gem_close(dd, impl->handle, bytes);
   free(impl);
   return e;
}

static void
psgx_bo_free(struct sgxws_dev *d, struct sgxws_bo *bo)
{
   struct psgx_dev *dd = ddev(d);
   struct psgx_bo *impl = dbo(bo);

   simple_mtx_lock(&dd->lock);
   assert(impl->refs);
   if (--impl->refs) {
      simple_mtx_unlock(&dd->lock);
      return;
   }
   /* a host-tiled frame kept to go again after a reset (ht_resubmit) that
    * uses it: nothing to redo */
   for (unsigned i = 0; dd->base.core->host_tiled && i < ARRAY_SIZE(dd->ht_saved);
        i++) {
      struct ht_saved *sv = &dd->ht_saved[i];
      bool uses = sv->target == impl || sv->pb == impl;

      for (unsigned k = 0; k < sv->n_sh; k++)
         uses |= sv->sh[k].bo == impl;
      if (uses)
         *sv = (struct ht_saved){0};
   }
   if (impl->dmabuf_fd >= 0) {
      for (unsigned i = 0; i < dd->n_imports; i++) {
         if (dd->imports[i] == impl) {
            dd->imports[i] = dd->imports[--dd->n_imports];
            break;
         }
      }
   }
   if (!cache_put(dd, impl))
      bo_release(dd, impl, dd->point);
   reap(dd, false);
   simple_mtx_unlock(&dd->lock);
}

static int
psgx_bo_import(struct sgxws_dev *d, struct sgxws_bo *bo, int fd, uint32_t size)
{
   struct psgx_dev *dd = ddev(d);
   struct psgx_bo *impl;
   uint32_t handle;
   off_t bytes = lseek(fd, 0, SEEK_END);
   uint64_t va;
   int e;

   if (bytes <= 0 || (uint64_t)size > (uint64_t)bytes || bytes > 0x40000000)
      return -EINVAL;
   if (drmPrimeFDToHandle(dd->fd, fd, &handle))
      return -errno;

   simple_mtx_lock(&dd->lock);
   /* the same dma-buf again: the same GEM handle, so the same buffer */
   for (unsigned i = 0; i < dd->n_imports; i++) {
      if (dd->imports[i]->handle == handle) {
         impl = dd->imports[i];
         impl->refs++;
         simple_mtx_unlock(&dd->lock);
         bo->impl = &impl->base;
         bo->va = impl->va;
         bo->map = impl->map;
         return 0;
      }
   }
   simple_mtx_unlock(&dd->lock);

   gem_made(dd, bytes);
   if (!(impl = calloc(1, sizeof(*impl)))) {
      gem_close(dd, handle, bytes);
      return -ENOMEM;
   }
   impl->base.kif = &psgx_kif;
   impl->base.size = (uint32_t)bytes;
   impl->dev = dd;
   impl->handle = handle;
   /* an imported buffer may be sampled (a pixmap): the texture heap, as
    * sgxws_bo_alloc's buffers */
   impl->heap =
      dd->has_heap[SGX_HEAP_TEXTURE] ? SGX_HEAP_TEXTURE : SGX_HEAP_GENERAL;
   impl->shared = true;
   impl->refs = 1;
   impl->base.cpu_dirty = true; /* the CPU's lines before it was ours */
   impl->dmabuf_fd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
   impl->map = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
   if (impl->map == MAP_FAILED) {
      e = -errno;
      mesa_loge("sgx: mmap of an imported dma-buf failed: %d", e);
      goto fail;
   }
   simple_mtx_lock(&dd->lock);
   va = va_alloc(dd, impl->heap, bytes, 0x1000);
   if (!va && impl->heap != SGX_HEAP_GENERAL) {
      impl->heap = SGX_HEAP_GENERAL;
      va = va_alloc(dd, impl->heap, bytes, 0x1000);
   }
   simple_mtx_unlock(&dd->lock);
   if (!va) {
      e = -ENOMEM;
      goto fail_map;
   }
   if ((e = vm_map(dd, handle, va, bytes))) {
      mesa_loge("sgx: VM_BIND map of an imported dma-buf failed: %d", e);
      simple_mtx_lock(&dd->lock);
      util_vma_heap_free(&dd->vma[impl->heap], va, bytes);
      simple_mtx_unlock(&dd->lock);
      goto fail_map;
   }
   impl->va = (uint32_t)va;
   simple_mtx_lock(&dd->lock);
   if (dd->n_imports == dd->max_imports) {
      unsigned max = dd->max_imports ? 2 * dd->max_imports : 16;
      struct psgx_bo **p = realloc(dd->imports, max * sizeof(*p));

      if (p) {
         dd->imports = p;
         dd->max_imports = max;
      }
   }
   if (dd->n_imports < dd->max_imports)
      dd->imports[dd->n_imports++] = impl;
   simple_mtx_unlock(&dd->lock);
   bo->impl = &impl->base;
   bo->va = impl->va;
   bo->map = impl->map;
   return 0;

fail_map:
   munmap(impl->map, bytes);
fail:
   if (impl->dmabuf_fd >= 0)
      close(impl->dmabuf_fd);
   gem_close(dd, handle, bytes);
   free(impl);
   return e;
}

/*
 * A buffer exported after renders into it were submitted: they went while it wasn't shared,
 * so they put no fence on its dma-buf, and its first other user would not wait for them.  A
 * Wayland window's buffer is exported at its first swap, after the flush that submits the
 * frame drawn into it (platform_wayland.c), so the compositor sampled it, or the display
 * scanned it out, while the 3D was still writing it: the early frames' stale tiles.  The last
 * of those renders (point, its write_point) goes onto the dma-buf as a write fence.
 */
static void
export_pending_writes(struct psgx_dev *dd, struct psgx_bo *impl, uint64_t point)
{
   uint32_t tmp = 0;
   int fd = -1;

   /* done already (timeline_wait polls: 0 once reached) */
   if (!point || !timeline_wait(dd, point, 0))
      return;
   if (drmSyncobjCreate(dd->fd, 0, &tmp)) {
      mesa_loge("sgx: a syncobj for an exported buffer's renders: %d", -errno);
      return;
   }
   if (drmSyncobjTransfer(dd->fd, tmp, 0, dd->timeline, point, 0) ||
       drmSyncobjExportSyncFile(dd->fd, tmp, &fd)) {
      mesa_loge("sgx: an exported buffer's renders as a sync file: %d", -errno);
   } else {
      struct dma_buf_import_sync_file x = {
         .flags = DMA_BUF_SYNC_WRITE,
         .fd = fd,
      };

      if (drmIoctl(impl->dmabuf_fd, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &x))
         mesa_loge("sgx: IMPORT_SYNC_FILE at export failed: %d", -errno);
      close(fd);
   }
   drmSyncobjDestroy(dd->fd, tmp);
}

static int
psgx_bo_export(struct sgxws_dev *d, const struct sgxws_bo *bo, int *fd)
{
   struct psgx_bo *impl = dbo(bo);
   struct psgx_dev *dd = ddev(d);
   uint64_t pending = 0;

   if (impl->code)
      return -EINVAL;
   simple_mtx_lock(&dd->lock);
   impl->seen = true;
   simple_mtx_unlock(&dd->lock);
   if (drmPrimeHandleToFD(dd->fd, impl->handle, DRM_CLOEXEC | DRM_RDWR, fd))
      return -errno;
   simple_mtx_lock(&dd->lock);
   /* its renders so far fenced nothing on the dma-buf: the last one, to add below */
   if (!impl->shared && dd->export_fence)
      pending = impl->write_point;
   if (impl->dmabuf_fd < 0)
      impl->dmabuf_fd = fcntl(*fd, F_DUPFD_CLOEXEC, 3);
   impl->shared = impl->dmabuf_fd >= 0;
   simple_mtx_unlock(&dd->lock);
   if (!impl->shared)
      return -errno;
   export_pending_writes(dd, impl, pending);
   return 0;
}

static int
psgx_bo_kms_handle(const struct sgxws_bo *bo, uint32_t *handle)
{
   struct psgx_bo *impl = dbo(bo);

   /* the display device holds it now: never cached */
   simple_mtx_lock(&impl->dev->lock);
   impl->seen = true;
   simple_mtx_unlock(&impl->dev->lock);
   *handle = impl->handle;
   return 0;
}

static int
psgx_bo_wait(const struct sgxws_bo *bo, unsigned timeout_ms)
{
   struct psgx_bo *impl = dbo(bo);
   int e;

   if (impl->dev->base.nosubmit)
      return 0;
   e = frame_wait(impl->dev, &impl->write_point, timeout_ms);

   /* and whoever else writes an imported buffer: its dma-buf's write fences */
   if (!e && impl->dmabuf_fd >= 0) {
      struct pollfd p = {.fd = impl->dmabuf_fd, .events = POLLIN};

      if (poll(&p, 1, (int)timeout_ms) == 0)
         e = -ETIMEDOUT;
   }
   return e;
}

static int
psgx_code_upload(struct sgxws_dev *d, struct sgxws_bo *bo, uint32_t off,
                 uint32_t size)
{
   struct psgx_bo *impl = dbo(bo);
   struct drm_powervr_sgx_ioctl_upload_code_args a = {
      .handle = impl->handle,
      .offset = off,
      .size = size,
      .pointer = (uintptr_t)((uint8_t *)impl->map + off),
   };
   int e = xioctl(ddev(d)->fd, DRM_IOCTL_POWERVR_SGX_UPLOAD_CODE, &a);

   if (e)
      mesa_loge(
         "sgx: UPLOAD_CODE at %#x +%#x: %d, first refused instruction at %#x: %08x %08x",
         impl->va + off, size, e, impl->va + (uint32_t)a.bad_offset,
         ((uint32_t *)impl->map)[a.bad_offset / 4 + 1],
         ((uint32_t *)impl->map)[a.bad_offset / 4]);
   return e;
}

/* A new code object at the same address: the old one may only be appended to
 * while it is mapped.  The caller made sure no job runs code from it. */
static int
psgx_code_reset(struct sgxws_dev *d, struct sgxws_bo *bo)
{
   struct psgx_dev *dd = ddev(d);
   struct psgx_bo *impl = dbo(bo);
   uint32_t handle;
   int e;

   if ((e = create_bo(dd, impl->base.size, true, false, &handle)))
      return e;
   vm_unmap(dd, impl->va, impl->base.size);
   gem_close(dd, impl->handle, impl->base.size);
   impl->handle = handle;
   dd->base.code_resets++;
   return vm_map(dd, handle, impl->va, impl->base.size);
}

/* ------------------------------------------------------------------ context */

/* a host-tiled core's frames are transfers: a transfer context (no PB) */
static int
create_context(struct psgx_dev *dd, int priority, bool transfer, uint32_t *handle)
{
   struct drm_powervr_sgx_ioctl_create_context_args a = {
      .type = transfer ? DRM_POWERVR_SGX_CTX_TYPE_TRANSFER : DRM_POWERVR_SGX_CTX_TYPE_RENDER,
      .priority = priority > 0   ? DRM_POWERVR_SGX_CTX_PRIORITY_HIGH
                  : priority < 0 ? DRM_POWERVR_SGX_CTX_PRIORITY_LOW
                                 : DRM_POWERVR_SGX_CTX_PRIORITY_NORMAL,
      .vm_context_handle = dd->vm,
      .param_buffer_pages = transfer ? 0 : dd->pb_pages,
   };
   int e = xioctl(dd->fd, DRM_IOCTL_POWERVR_SGX_CREATE_CONTEXT, &a);

   /* high priority needs CAP_SYS_NICE: without it, normal */
   if ((e == -EACCES || e == -EPERM) && priority > 0)
      return create_context(dd, 0, transfer, handle);
   if (e)
      mesa_loge("sgx: CREATE_CONTEXT failed: %d", e);
   *handle = a.handle;
   return e;
}

/* Whether the kernel runs an SGX544 frame as a render job
 * (DRM_POWERVR_SGX_EXT_SGX544_RENDER: the TA kicks and the 3D) */
static bool
sgx544_render_jobs(const struct psgx_dev *dd)
{
   return dd->base.core->usse == SGX_USSE2 &&
          (dd->render_exts & BITFIELD64_BIT(DRM_POWERVR_SGX_EXT_SGX544_RENDER));
}

/* Whether a core's frames are transfer jobs with no RT dataset: a
 * host-tiled core's (sgx_frame530.c) unless its TA bins them, and the SGX544's on a kernel without
 * its render job (sgx_frame544.c: the 3D stage alone) */
static bool
transfer_frames(const struct psgx_dev *dd)
{
   return (dd->base.core->host_tiled && !dd->base.native_ta) ||
          (dd->base.core->usse == SGX_USSE2 && !sgx544_render_jobs(dd));
}

/* Whether a context's host-tiled frames split between a render context (TA
 * frames) and a transfer context (the rest) */
static bool
ta_route(const struct psgx_dev *dd)
{
   return dd->base.core->host_tiled && dd->base.native_ta;
}

/* the context a host-tiled transfer frame goes to */
static uint32_t
ht_handle(const struct psgx_ctx *k)
{
   return k->xhandle ? k->xhandle : k->handle;
}

/* On the TA route, a wait for the context's last job on its other kernel
 * context (frames run in order across the two); records this one's point */
static void
ta_route_order(struct psgx_ctx *k, struct psgx_dev *dd, bool xfer, uint64_t point,
               struct drm_powervr_sgx_sync_op *ops, unsigned *n_ops)
{
   if (!k->xhandle)
      return;
   if (k->last[!xfer])
      ops[(*n_ops)++] = (struct drm_powervr_sgx_sync_op){
         .handle = dd->timeline,
         .flags = DRM_POWERVR_SGX_SYNC_OP_FLAG_HANDLE_TYPE_TIMELINE_SYNCOBJ |
                  DRM_POWERVR_SGX_SYNC_OP_FLAG_WAIT,
         .value = k->last[!xfer],
      };
   k->last[xfer] = point;
}

static int
psgx_ctx_init(struct sgxws_ctx *c)
{
   struct psgx_dev *dd = ddev(c->dev);
   struct psgx_ctx *k = calloc(1, sizeof(*k));
   int e;

   if (!k)
      return -ENOMEM;
   if ((e = create_context(dd, c->priority, transfer_frames(dd), &k->handle))) {
      free(k);
      return e;
   }
   if (ta_route(dd) && (e = create_context(dd, c->priority, true, &k->xhandle))) {
      struct drm_powervr_sgx_ioctl_destroy_context_args d = {.handle = k->handle};

      xioctl(dd->fd, DRM_IOCTL_POWERVR_SGX_DESTROY_CONTEXT, &d);
      free(k);
      return e;
   }
   c->k = k;
   return 0;
}

/* A context a reset made unusable (its submissions fail with -ECANCELED):
 * what the reset was to it, then a new kernel context in its place, whose
 * RT datasets are made again at their next render (UAPI.md,
 * GET_CONTEXT_STATE).  Called with dd->lock held. */
static void
replace_context(struct sgxws_ctx *c)
{
   struct psgx_dev *dd = ddev(c->dev);
   struct psgx_ctx *k = c->k;
   struct drm_powervr_sgx_ioctl_get_context_state_args st = {.handle =
                                                                k->handle};
   struct drm_powervr_sgx_ioctl_destroy_context_args d = {.handle = k->handle};
   uint32_t handle;

   if (!xioctl(dd->fd, DRM_IOCTL_POWERVR_SGX_GET_CONTEXT_STATE, &st) &&
       st.state == DRM_POWERVR_SGX_CONTEXT_STATE_INNOCENT) {
      if (c->reset != SGXWS_RESET_GUILTY)
         c->reset = SGXWS_RESET_INNOCENT;
   } else {
      c->reset = SGXWS_RESET_GUILTY;
   }
   mesa_loge(
      "sgx: GPU reset (%s): a new context; the frames in flight are lost",
      c->reset == SGXWS_RESET_GUILTY ? "this context's job"
                                     : "another context's job");
   xioctl(dd->fd, DRM_IOCTL_POWERVR_SGX_DESTROY_CONTEXT, &d);
   if (create_context(dd, c->priority, transfer_frames(ddev(c->dev)), &handle)) {
      dd->lost = true;
      c->reset = SGXWS_RESET_LOST;
      return;
   }
   k->handle = handle;
   if (k->xhandle) {
      d.handle = k->xhandle;
      xioctl(dd->fd, DRM_IOCTL_POWERVR_SGX_DESTROY_CONTEXT, &d);
      if (create_context(dd, c->priority, true, &k->xhandle)) {
         k->xhandle = 0;
         dd->lost = true;
         c->reset = SGXWS_RESET_LOST;
         return;
      }
   }
   k->gen++;
}

/* A reset the context's submissions haven't met yet: a render that hung or
 * faulted after its frame was submitted, waited for and read back.  The
 * kernel marks the context at the reset; without this the application hears
 * of it only at the next frame's SUBMIT_JOBS, and a status asked for between
 * (after a glFinish and a read back) says none.  A host-tiled core's lost
 * frames go again (ht_resubmit), so only the other cores ask. */
static void
psgx_reset_probe(struct sgxws_ctx *c)
{
   struct psgx_dev *dd = ddev(c->dev);
   struct psgx_ctx *k = c->k;
   struct drm_powervr_sgx_ioctl_get_context_state_args st = {.handle =
                                                                k->handle};

   if (dd->base.core->host_tiled || dd->lost ||
       xioctl(dd->fd, DRM_IOCTL_POWERVR_SGX_GET_CONTEXT_STATE, &st) ||
       st.state == DRM_POWERVR_SGX_CONTEXT_STATE_OK)
      return;
   simple_mtx_lock(&dd->lock);
   replace_context(c);
   simple_mtx_unlock(&dd->lock);
}

static void
psgx_ctx_fini(struct sgxws_ctx *c)
{
   struct psgx_dev *dd = ddev(c->dev);
   struct psgx_ctx *k = c->k;

   if (dd->base.core->host_tiled) {
      simple_mtx_lock(&dd->lock);
      for (unsigned i = 0; i < ARRAY_SIZE(dd->ht_saved); i++)
         if (dd->ht_saved[i].c == c)
            dd->ht_saved[i] = (struct ht_saved){0};
      simple_mtx_unlock(&dd->lock);
   }
   struct drm_powervr_sgx_ioctl_destroy_context_args a = {.handle = k->handle};
   int e = xioctl(ddev(c->dev)->fd, DRM_IOCTL_POWERVR_SGX_DESTROY_CONTEXT, &a);

   if (e)
      mesa_loge("sgx: DESTROY_CONTEXT failed: %d", e);
   if (k->xhandle) {
      a.handle = k->xhandle;
      if ((e = xioctl(ddev(c->dev)->fd, DRM_IOCTL_POWERVR_SGX_DESTROY_CONTEXT, &a)))
         mesa_loge("sgx: DESTROY_CONTEXT failed: %d", e);
   }
   free(k);
}

static int
psgx_rt_init(struct sgxws_ctx *c, struct sgxws_rt *rt)
{
   struct psgx_ctx *k = c->k;

   if (transfer_frames(ddev(c->dev))) { /* no RT dataset */
      rt->ctx_gen = k->gen;
      return 0;
   }
   struct drm_powervr_sgx_ioctl_create_rt_dataset_args a = {
      .context_handle = k->handle,
      .width = rt->w,
      .height = rt->h,
      .samples = rt->samples ? rt->samples : 1,
   };
   int e =
      xioctl(ddev(c->dev)->fd, DRM_IOCTL_POWERVR_SGX_CREATE_RT_DATASET, &a);

   if (e) {
      mesa_loge("sgx: CREATE_RT_DATASET %ux%u failed: %d", rt->w, rt->h, e);
      return e;
   }
   rt->k = (void *)(uintptr_t)a.handle;
   rt->ctx_gen = k->gen;
   return 0;
}

static void
psgx_rt_fini(struct sgxws_ctx *c, struct sgxws_rt *rt)
{
   if (transfer_frames(ddev(c->dev)))
      return;
   struct drm_powervr_sgx_ioctl_destroy_rt_dataset_args a = {
      .handle = (uint32_t)(uintptr_t)rt->k};
   int e =
      xioctl(ddev(c->dev)->fd, DRM_IOCTL_POWERVR_SGX_DESTROY_RT_DATASET, &a);

   /* one of a context a reset replaced went with it */
   if (e && rt->ctx_gen == ((struct psgx_ctx *)c->k)->gen)
      mesa_loge("sgx: DESTROY_RT_DATASET failed: %d", e);
}

/* ------------------------------------------------------------------ submission
 */

static void
add_shared(struct shared_use *sh, unsigned *n, const struct sgxws_bo *bo,
           bool write)
{
   struct psgx_bo *impl = dbo(bo);

   if (!impl || !impl->shared)
      return;
   for (unsigned i = 0; i < *n; i++) {
      if (sh[i].bo == impl) {
         sh[i].write |= write;
         return;
      }
   }
   sh[(*n)++] = (struct shared_use){impl, write};
}

/* the fences a job must wait for on its shared buffers, in dd->in_sync:
 * writers for a read, everyone for a write.  False when there are none. */
static bool
shared_wait(struct psgx_dev *dd, const struct shared_use *sh, unsigned n)
{
   int fd = -1;

   for (unsigned i = 0; i < n; i++) {
      struct dma_buf_export_sync_file x = {
         .flags = sh[i].write ? DMA_BUF_SYNC_RW : DMA_BUF_SYNC_READ,
         .fd = -1,
      };

      if (drmIoctl(sh[i].bo->dmabuf_fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &x))
         continue;
      sync_accumulate("sgx", &fd, x.fd);
      close(x.fd);
   }
   if (fd < 0)
      return false;
   if (drmSyncobjImportSyncFile(dd->fd, dd->in_sync, fd)) {
      close(fd);
      return false;
   }
   close(fd);
   return true;
}

/* the job's fence (dd->out_sync) onto its shared buffers */
static void
shared_signal(struct psgx_dev *dd, const struct shared_use *sh, unsigned n)
{
   int fd = -1;

   if (!n || drmSyncobjExportSyncFile(dd->fd, dd->out_sync, &fd))
      return;
   for (unsigned i = 0; i < n; i++) {
      struct dma_buf_import_sync_file x = {
         .flags = sh[i].write ? DMA_BUF_SYNC_WRITE : DMA_BUF_SYNC_READ,
         .fd = fd,
      };

      if (drmIoctl(sh[i].bo->dmabuf_fd, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &x))
         mesa_loge("sgx: IMPORT_SYNC_FILE failed: %d", -errno);
   }
   close(fd);
}

/* The bytes of shared buffers the kernel keeps coherent with the CPU around
 * the job (UAPI.md D6): the frame's damage of a linear target, which it writes;
 * the whole of any other buffer it writes, or of one the CPU wrote since a job
 * last flushed it.  A buffer the job only reads, clean, needs nothing: the GPU
 * reads memory.  The render rewrites the target's other tiles as it loaded
 * them, which needs no flush either. */
static unsigned
cache_ranges(struct sgxws_ctx *c, const struct shared_use *sh, unsigned n_sh,
             struct drm_powervr_sgx_cache_range *r)
{
   const struct psgx_bo *target = c->target.bo ? dbo(c->target.bo) : NULL;
   const struct sgxws_rect *d = &c->damage;
   unsigned n = 0;

   for (unsigned i = 0; i < n_sh; i++) {
      struct psgx_bo *bo = sh[i].bo;
      uint32_t whole = 0;

      if (bo->base.cpu_dirty)
         whole |= DRM_POWERVR_SGX_CACHE_RANGE_FLAG_READ;
      if (bo == target && !sgxws_target_twiddled(&c->target)) {
         uint32_t pitch = c->target.stride * 4,
                  x1 = MIN2(d->x1, c->rt->w), y1 = MIN2(d->y1, c->rt->h);

         if (c->draws && x1 > d->x0 && y1 > d->y0)
            r[n++] = (struct drm_powervr_sgx_cache_range){
               .handle = bo->handle,
               .flags = DRM_POWERVR_SGX_CACHE_RANGE_FLAG_WRITE,
               .offset = (uint64_t)(c->target.va - bo->va) +
                         (uint64_t)d->y0 * pitch + d->x0 * 4,
               .size = (x1 - d->x0) * 4,
               .stride = pitch,
               .rows = y1 - d->y0,
            };
      } else if (sh[i].write) {
         whole |= DRM_POWERVR_SGX_CACHE_RANGE_FLAG_WRITE;
      }
      if (whole)
         r[n++] = (struct drm_powervr_sgx_cache_range){
            .handle = bo->handle,
            .flags = whole,
            .size = bo->base.size,
         };
      bo->base.cpu_dirty = false;
   }
   return n;
}

/* A host-tiled frame's transfers, n_parts of them: part k reads the region
 * headers at ext's address + k * stride (sgx_frame530.c builds one part
 * for the whole frame).  They go in batches the kernel takes; the waits go on
 * the first, the signals on the last, so the frame's point is its last
 * part's.  One part submits ops as they are. */
#define HT_JOBS_PER_SUBMIT 64

static int
ht_submit(struct psgx_dev *dd, uint32_t ctx, const struct drm_powervr_sgx_cmd_transfer *xfer,
          const struct drm_powervr_sgx_ext_sgx530_transfer *ext, unsigned n_parts,
          uint32_t stride, const struct drm_powervr_sgx_sync_op *ops, unsigned n_ops,
          const struct drm_powervr_sgx_cache_range *ranges, unsigned n_ranges)
{
   struct drm_powervr_sgx_cmd_transfer x[HT_JOBS_PER_SUBMIT];
   struct drm_powervr_sgx_ext_sgx530_transfer t[HT_JOBS_PER_SUBMIT];
   struct drm_powervr_sgx_job jobs[HT_JOBS_PER_SUBMIT];
   struct drm_powervr_sgx_sync_op waits[3], signals[3];
   unsigned n_waits = 0, n_signals = 0;
   int e = 0;

   for (unsigned i = 0; i < n_ops && i < 3; i++) {
      if (ops[i].flags & DRM_POWERVR_SGX_SYNC_OP_FLAG_SIGNAL)
         signals[n_signals++] = ops[i];
      else
         waits[n_waits++] = ops[i];
   }
   for (unsigned p = 0; !e && p < n_parts; p += HT_JOBS_PER_SUBMIT) {
      unsigned n = MIN2(n_parts - p, HT_JOBS_PER_SUBMIT);
      struct drm_powervr_sgx_ioctl_submit_jobs_args sj = {
         .jobs = {.stride = sizeof(jobs[0]), .count = n, .array = (uintptr_t)jobs},
      };

      for (unsigned i = 0; i < n; i++) {
         t[i] = *ext;
         t[i].region_headers_addr += (p + i) * stride;
         x[i] = *xfer;
         x[i].head.extensions = (uintptr_t)&t[i];
         /* the cache ranges on the first part (the CPU's writes reach
          * memory before any) and the last (what the parts wrote, after
          * all): the CPU doesn't touch the target between them */
         bool ends = p + i == 0 || p + i == n_parts - 1;

         jobs[i] = (struct drm_powervr_sgx_job){
            .type = DRM_POWERVR_SGX_JOB_TYPE_TRANSFER,
            .context_handle = ctx,
            .cmd = (uintptr_t)&x[i],
            .cache_ranges = {.stride = sizeof(ranges[0]),
                             .count = ends ? n_ranges : 0,
                             .array = (uintptr_t)ranges},
         };
      }
      if (n_parts == 1) {
         jobs[0].sync_ops = (struct drm_powervr_sgx_obj_array){
            .stride = sizeof(ops[0]), .count = n_ops, .array = (uintptr_t)ops};
      } else {
         if (p == 0)
            jobs[0].sync_ops = (struct drm_powervr_sgx_obj_array){
               .stride = sizeof(waits[0]), .count = n_waits, .array = (uintptr_t)waits};
         if (p + n == n_parts)
            jobs[n - 1].sync_ops = (struct drm_powervr_sgx_obj_array){
               .stride = sizeof(signals[0]), .count = n_signals, .array = (uintptr_t)signals};
      }
      e = xioctl(dd->fd, DRM_IOCTL_POWERVR_SGX_SUBMIT_JOBS, &sj);
   }
   return e;
}

/* A host-tiled core's frame (sgx_core.host_tiled, sgx_frame530.c): a 3D-only
 * transfer over the parameter buffer the CPU wrote, through
 * DRM_POWERVR_SGX_EXT_SGX530_TRANSFER */
static int
psgx_kick_transfer(struct sgxws_ctx *c, uint32_t seq)
{
   struct psgx_dev *dd = ddev(c->dev);

   if (c->dev->nosubmit)
      return 0;
   struct psgx_ctx *k = c->k;
   const struct sgxws_ht_job *j = &c->ht_job;
   struct drm_powervr_sgx_ext_sgx530_zls zls = {
      .base.name = DRM_POWERVR_SGX_EXT_SGX530_ZLS,
   };
   struct drm_powervr_sgx_ext_sgx530_transfer ext = {
      .base.name = DRM_POWERVR_SGX_EXT_SGX530_TRANSFER,
      .flags = DRM_POWERVR_SGX_EXT_SGX530_TRANSFER_HOST_TILED,
      .region_headers_addr = j->region_headers,
   };
   struct drm_powervr_sgx_cmd_transfer xfer = {
      .head.size = sizeof(xfer),
      .head.extensions = (uintptr_t)&ext,
      .bg_block_addr = j->bg_block,
      .pixel_event_pds_addr = j->pixel_event,
      .pixel_event_pds_rows = j->pixel_event_rows,
      .last_tile_x = j->last_tile_x,
      .last_tile_y = j->last_tile_y,
      .bg_depth_f32 = sgxws_f32(j->bg_depth),
   };
   struct shared_use sh[ARRAY_SIZE(c->use) + 2];
   struct drm_powervr_sgx_cache_range ranges[ARRAY_SIZE(sh) + 1];
   struct drm_powervr_sgx_sync_op ops[4];
   unsigned n_sh = 0, n_ops = 0, n_ranges;
   uint64_t point;
   int e = 0;

   if (!(dd->transfer_exts &
         BITFIELD64_BIT(DRM_POWERVR_SGX_EXT_SGX530_TRANSFER))) {
      mesa_loge("sgx: the kernel takes no host-tiled frame (allow_unisolated?)");
      return -ENOTSUP;
   }
   /* depth and stencil kept across frames: the target's ZLS buffer, depth
    * then stencil in 32 x 32 blocks (sgxws_zls_pixels).  Without the
    * extension (an older kernel or microkernel) they live in the frame */
   if (c->target.zls_va && !c->target.zls_nostore &&
       (dd->transfer_exts & BITFIELD64_BIT(DRM_POWERVR_SGX_EXT_SGX530_ZLS))) {
      zls.depth_addr = c->target.zls_va;
      zls.stencil_addr =
         c->target.zls_va + (uint64_t)sgxws_zls_pixels(c->rt->w, c->rt->h, true) * 4;
      zls.flags = c->target.zls_load ? DRM_POWERVR_SGX_EXT_SGX530_ZLS_LOAD : 0;
      ext.base.next = (uintptr_t)&zls;
   }
   if (c->target.bo)
      add_shared(sh, &n_sh, c->target.bo, true);
   if (j->pb)
      add_shared(sh, &n_sh, j->pb, false);
   n_ranges = cache_ranges(c, sh, n_sh, ranges);

   simple_mtx_lock(&dd->lock);
   point = ++dd->point;
   ops[n_ops++] = (struct drm_powervr_sgx_sync_op){
      .handle = dd->timeline,
      .flags = DRM_POWERVR_SGX_SYNC_OP_FLAG_HANDLE_TYPE_TIMELINE_SYNCOBJ |
               DRM_POWERVR_SGX_SYNC_OP_FLAG_SIGNAL,
      .value = point,
   };
   if (n_sh) {
      if (shared_wait(dd, sh, n_sh))
         ops[n_ops++] = (struct drm_powervr_sgx_sync_op){
            .handle = dd->in_sync,
            .flags = DRM_POWERVR_SGX_SYNC_OP_FLAG_HANDLE_TYPE_SYNCOBJ |
                     DRM_POWERVR_SGX_SYNC_OP_FLAG_WAIT,
         };
      ops[n_ops++] = (struct drm_powervr_sgx_sync_op){
         .handle = dd->out_sync,
         .flags = DRM_POWERVR_SGX_SYNC_OP_FLAG_HANDLE_TYPE_SYNCOBJ |
                  DRM_POWERVR_SGX_SYNC_OP_FLAG_SIGNAL,
      };
   }
   ta_route_order(k, dd, true, point, ops, &n_ops);
   if (dd->lost) {
      e = -EIO;
   } else if ((e = ht_submit(dd, ht_handle(k), &xfer, &ext, j->n_parts, j->part_stride, ops,
                             n_ops, ranges, n_ranges))) {
      if (e == -ECANCELED) {
         /* the context was reset: this frame never ran whole, so it goes
          * again on a new one (each frame redraws its target whole) */
         replace_context(c);
         if (!dd->lost)
            e = ht_submit(dd, ht_handle(k), &xfer, &ext, j->n_parts, j->part_stride, ops,
                          n_ops, ranges, n_ranges);
      }
      if (!e || e == -ECANCELED) {
      } else if (e == -EIO) {
         mesa_loge("sgx: the GPU is lost: nothing more is rendered");
         dd->lost = true;
         c->reset = SGXWS_RESET_LOST;
      } else {
         mesa_loge("sgx: SUBMIT_JOBS (transfer) failed: %d", e);
      }
   }
   if (e) {
      drmSyncobjTimelineSignal(dd->fd, &dd->timeline, &point, 1);
   } else {
      struct ht_saved *sv = &dd->ht_saved[dd->ht_next++ % ARRAY_SIZE(dd->ht_saved)];

      shared_signal(dd, sh, n_sh);
      *sv = (struct ht_saved){
         .point = point, .c = c, .slot = kick_point(seq), .gen = k->gen, .xfer = xfer,
         .ext = ext, .n_parts = j->n_parts, .part_stride = j->part_stride,
         .n_ranges = MIN2(n_ranges, ARRAY_SIZE(sv->ranges)),
         .n_sh = MIN2(n_sh, ARRAY_SIZE(sv->sh)),
         .target = c->target.bo && c->target.bo->impl ? dbo(c->target.bo) : NULL,
         .pb = j->pb && j->pb->impl ? dbo(j->pb) : NULL,
      };
      memcpy(sv->ranges, ranges, sv->n_ranges * sizeof(ranges[0]));
      memcpy(sv->sh, sh, sv->n_sh * sizeof(sh[0]));
   }
   simple_mtx_unlock(&dd->lock);

   k->point[kick_point(seq)] = point;
   if (c->target.bo && c->target.bo->impl)
      dbo(c->target.bo)->write_point = point;
   return e == -ECANCELED || e == -EIO ? 0 : e;
}

/* An SGX544 frame (sgx_frame544.c): a render job of the scene's TA kicks
 * (the draws', then the closing one) and the 3D over the region array
 * (DRM_POWERVR_SGX_EXT_SGX544_RENDER), none for a frame without draws; or,
 * on a kernel without it, the 3D stage alone as a transfer job
 * (DRM_POWERVR_SGX_EXT_SGX544_TRANSFER_REGIONS). */
static int
psgx_kick_sgx544(struct sgxws_ctx *c, uint32_t seq)
{
   struct psgx_dev *dd = ddev(c->dev);

   if (c->dev->nosubmit)
      return 0;
   struct psgx_ctx *k = c->k;
   const struct sgxws_sgx544_job *j = &c->sgx544_job;
   struct drm_powervr_sgx_ext_sgx544_transfer_regions rgn = {
      .base.name = DRM_POWERVR_SGX_EXT_SGX544_TRANSFER_REGIONS,
      .region_headers_addr = j->region_headers,
   };
   struct drm_powervr_sgx_cmd_transfer xfer = {
      .head.size = sizeof(xfer),
      .head.extensions = (uintptr_t)&rgn,
      .bg_block_addr = j->bg_block,
      .pixel_event_pds_addr = j->pixel_event,
      .pixel_event_pds_rows = j->pixel_event_rows,
      .last_tile_x = j->last_tile_x,
      .last_tile_y = j->last_tile_y,
      .bg_depth_f32 = sgxws_f32(j->bg_depth),
   };
   struct drm_powervr_sgx_ext_sgx544_render ext = {
      .base.name = DRM_POWERVR_SGX_EXT_SGX544_RENDER,
      /* 0: one array, the TA on core 0; else each core's (sgx544_region_cores) */
      .region_headers_core_stride = j->region_core_stride,
      .bg_block_addr = j->bg_block,
      .region_headers_addr = j->region_headers,
   };
   struct drm_powervr_sgx_cmd_render render = {
      .head.size = sizeof(render),
      .head.extensions = (uintptr_t)&ext,
      .pixel_event_pds_addr = j->pixel_event,
      .pixel_event_pds_rows = j->pixel_event_rows,
      .bg_pds_secondary_addr = j->pds_secondary,
      .bg_pds_secondary_rows = SGX544_RENDER_BG_PDS_ROWS,
      .bg_pds_primary_addr = j->pds_primary,
      .bg_pds_primary_rows = SGX544_RENDER_BG_PDS_ROWS,
      .bg_depth_f32 = sgxws_f32(j->bg_depth),
   };
   struct drm_powervr_sgx_cmd_ta_kick kicks[SGX544_TA_KICKS_MAX];
   bool rj = sgx544_render_jobs(dd);
   struct shared_use sh[ARRAY_SIZE(c->use) + 1];
   struct drm_powervr_sgx_cache_range ranges[ARRAY_SIZE(sh) + 1];
   struct drm_powervr_sgx_sync_op ops[3];
   struct drm_powervr_sgx_job job;
   struct drm_powervr_sgx_ioctl_submit_jobs_args sj = {
      .jobs = {.stride = sizeof(job), .count = 1, .array = (uintptr_t)&job},
   };
   unsigned n_sh = 0, n_ops = 0, n_ranges;
   uint64_t point;
   int e = 0;

   if (!rj && (j->n_kicks || !(dd->transfer_exts &
                               BITFIELD64_BIT(DRM_POWERVR_SGX_EXT_SGX544_TRANSFER_REGIONS)))) {
      mesa_loge("sgx: the kernel takes no SGX544 %s",
                j->n_kicks ? "render job (TA kicks)" : "region render");
      return -ENOTSUP;
   }
   if (j->n_kicks > ARRAY_SIZE(kicks))
      return -E2BIG;
   for (unsigned i = 0; i < j->n_kicks; i++)
      kicks[i] = (struct drm_powervr_sgx_cmd_ta_kick){
         .head.size = sizeof(kicks[i]),
         .vdm_base = j->kicks[i],
      };
   /* an RT dataset of the context a reset replaced: made again */
   if (rj && c->rt->ctx_gen != k->gen && !dd->lost) {
      struct drm_powervr_sgx_ioctl_destroy_rt_dataset_args d = {
         .handle = (uint32_t)(uintptr_t)c->rt->k};

      xioctl(dd->fd, DRM_IOCTL_POWERVR_SGX_DESTROY_RT_DATASET, &d);
      if ((e = psgx_rt_init(c, c->rt)))
         dd->lost = true;
   }
   if (c->target.bo)
      add_shared(sh, &n_sh, c->target.bo, true);
   for (unsigned i = 0; i < c->n_use; i++)
      add_shared(sh, &n_sh, c->use[i].bo, c->use[i].write);
   n_ranges = cache_ranges(c, sh, n_sh, ranges);

   simple_mtx_lock(&dd->lock);
   point = ++dd->point;
   ops[n_ops++] = (struct drm_powervr_sgx_sync_op){
      .handle = dd->timeline,
      .flags = DRM_POWERVR_SGX_SYNC_OP_FLAG_HANDLE_TYPE_TIMELINE_SYNCOBJ |
               DRM_POWERVR_SGX_SYNC_OP_FLAG_SIGNAL,
      .value = point,
   };
   if (n_sh) {
      if (shared_wait(dd, sh, n_sh))
         ops[n_ops++] = (struct drm_powervr_sgx_sync_op){
            .handle = dd->in_sync,
            .flags = DRM_POWERVR_SGX_SYNC_OP_FLAG_HANDLE_TYPE_SYNCOBJ |
                     DRM_POWERVR_SGX_SYNC_OP_FLAG_WAIT,
         };
      ops[n_ops++] = (struct drm_powervr_sgx_sync_op){
         .handle = dd->out_sync,
         .flags = DRM_POWERVR_SGX_SYNC_OP_FLAG_HANDLE_TYPE_SYNCOBJ |
                  DRM_POWERVR_SGX_SYNC_OP_FLAG_SIGNAL,
      };
   }
   job = (struct drm_powervr_sgx_job){
      .type = DRM_POWERVR_SGX_JOB_TYPE_TRANSFER,
      .context_handle = k->handle,
      .flags = c->target.bo && sgxws_target_twiddled(&c->target) ?
                  DRM_POWERVR_SGX_SUBMIT_JOB_TRANSFER_DST_TWIDDLED : 0,
      .cmd = (uintptr_t)&xfer,
      .sync_ops = {.stride = sizeof(ops[0]), .count = n_ops, .array = (uintptr_t)ops},
      .cache_ranges = {.stride = sizeof(ranges[0]), .count = n_ranges,
                       .array = (uintptr_t)ranges},
   };
   /* depth and stencil kept across renders (ZLS): the target's buffer, depth then stencil over
    * the 32 x 32-tile padded size (at 4x four samples a pixel), stored at the render's end and loaded with zls_load */
   struct drm_powervr_sgx_ext_sgx544_zls zls = {
      .base.name = DRM_POWERVR_SGX_EXT_SGX544_ZLS,
      .flags = c->target.zls_load ? DRM_POWERVR_SGX_EXT_SGX544_ZLS_LOAD_FLAG : 0,
   };
   if (rj && c->target.zls_va && !c->target.zls_nostore &&
       (dd->render_exts & BITFIELD64_BIT(DRM_POWERVR_SGX_EXT_SGX544_ZLS))) {
      render.depth_addr = c->target.zls_va;
      render.stencil_addr =
         c->target.zls_va + (uint64_t)sgxws_zls_pixels(c->rt->w, c->rt->h, true) *
                               MAX2(c->target.samples, 1) * sizeof(float);
      ext.base.next = (uintptr_t)&zls;
   }
   /* occlusion queries: the render's result words to the frame's slot */
   struct drm_powervr_sgx_ext_vis_results vis = {
      .base.name = DRM_POWERVR_SGX_EXT_VIS_RESULTS,
   };
   if (rj && c->vis_slot >= 0 && c->vis_bo.impl &&
       (dd->render_exts & BITFIELD64_BIT(DRM_POWERVR_SGX_EXT_VIS_RESULTS))) {
      vis.results_handle = ((struct psgx_bo *)c->vis_bo.impl)->handle;
      vis.results_offset = 32 * c->vis_slot;
      vis.base.next = ext.base.next;
      ext.base.next = (uintptr_t)&vis;
   }
   if (rj) {
      job.type = DRM_POWERVR_SGX_JOB_TYPE_RENDER;
      job.flags = 0;
      job.cmd = (uintptr_t)&render;
      job.ta_kicks = (struct drm_powervr_sgx_obj_array){
         .stride = sizeof(kicks[0]), .count = j->n_kicks, .array = (uintptr_t)kicks};
      job.rt_dataset_handle = (uint32_t)(uintptr_t)c->rt->k;
   }
   if (dd->lost)
      e = -EIO;
   else if (c->dev->dry_run >= 0 && c->frames >= (unsigned)c->dev->dry_run)
      e = -ECANCELED; /* built, not sent */
   else if ((e = xioctl(dd->fd, DRM_IOCTL_POWERVR_SGX_SUBMIT_JOBS, &sj))) {
      if (e == -ECANCELED) {
         replace_context(c);
      } else if (e == -EIO) {
         mesa_loge("sgx: the GPU is lost: nothing more is rendered");
         dd->lost = true;
         c->reset = SGXWS_RESET_LOST;
      } else {
         mesa_loge("sgx: SUBMIT_JOBS (SGX544 %s, %u TA kicks) failed: %d",
                   rj ? "render" : "transfer", j->n_kicks, e);
      }
   }
   if (e)
      drmSyncobjTimelineSignal(dd->fd, &dd->timeline, &point, 1);
   else
      shared_signal(dd, sh, n_sh);
   simple_mtx_unlock(&dd->lock);

   k->point[kick_point(seq)] = point;
   if (c->target.bo && c->target.bo->impl)
      dbo(c->target.bo)->write_point = point;
   for (unsigned i = 0; i < c->n_use; i++)
      if (c->use[i].write)
         dbo(c->use[i].bo)->write_point = point;
   return e == -ECANCELED || e == -EIO ? 0 : e;
}

/* After a wait that outlasted the kernel's reset (frame_wait): if the job at
 * point belonged to a context the reset marked, that job and the context's
 * later ones were lost.  Submit them again, oldest first, on a new context.
 * Returns the new point for point's job, or 0.  dd->lock held. */
static uint64_t
ht_resubmit(struct psgx_dev *dd, uint64_t point)
{
   struct ht_saved *first = NULL;
   uint64_t again = 0;

   /* (an unused entry is zeroes: a wait for point 0, nothing submitted,
    * mustn't find one) */
   for (unsigned i = 0; i < ARRAY_SIZE(dd->ht_saved); i++)
      if (dd->ht_saved[i].c && dd->ht_saved[i].point == point)
         first = &dd->ht_saved[i];
   if (!first || dd->lost)
      return 0;

   struct sgxws_ctx *c = first->c;
   struct psgx_ctx *k = c->k;
   struct drm_powervr_sgx_ioctl_get_context_state_args st = {.handle = ht_handle(k)};

   /* lost: its context was reset, now or already (a later frame's submit
    * replaced it) */
   if (xioctl(dd->fd, DRM_IOCTL_POWERVR_SGX_GET_CONTEXT_STATE, &st))
      return 0;
   if (st.state != DRM_POWERVR_SGX_CONTEXT_STATE_OK)
      replace_context(c);
   else if (first->gen == k->gen)
      return 0;
   if (dd->lost)
      return 0;
   for (uint64_t p = point, end = dd->point; p <= end; p++) {
      for (unsigned i = 0; i < ARRAY_SIZE(dd->ht_saved); i++) {
         struct ht_saved *sv = &dd->ht_saved[i];
         uint64_t np = dd->point + 1;
         struct drm_powervr_sgx_sync_op ops[3] = {{
            .handle = dd->timeline,
            .flags = DRM_POWERVR_SGX_SYNC_OP_FLAG_HANDLE_TYPE_TIMELINE_SYNCOBJ |
                     DRM_POWERVR_SGX_SYNC_OP_FLAG_SIGNAL,
            .value = np,
         }};
         unsigned n_ops = 1;

         if (sv->point != p || sv->c != c)
            continue;
         sv->gen = k->gen;
         /* as the first submit: its shared buffers' fences */
         if (sv->n_sh) {
            if (shared_wait(dd, sv->sh, sv->n_sh))
               ops[n_ops++] = (struct drm_powervr_sgx_sync_op){
                  .handle = dd->in_sync,
                  .flags = DRM_POWERVR_SGX_SYNC_OP_FLAG_HANDLE_TYPE_SYNCOBJ |
                           DRM_POWERVR_SGX_SYNC_OP_FLAG_WAIT,
               };
            ops[n_ops++] = (struct drm_powervr_sgx_sync_op){
               .handle = dd->out_sync,
               .flags = DRM_POWERVR_SGX_SYNC_OP_FLAG_HANDLE_TYPE_SYNCOBJ |
                        DRM_POWERVR_SGX_SYNC_OP_FLAG_SIGNAL,
            };
         }
         dd->point = np;
         if (ht_submit(dd, ht_handle(k), &sv->xfer, &sv->ext, sv->n_parts, sv->part_stride, ops,
                       n_ops, sv->ranges, sv->n_ranges)) {
            drmSyncobjTimelineSignal(dd->fd, &dd->timeline, &np, 1);
            mesa_loge("sgx: a frame lost to the reset couldn't go again");
            continue;
         }
         shared_signal(dd, sv->sh, sv->n_sh);
         mesa_logw("sgx: a frame lost to the reset went again");
         sv->point = np;
         k->point[sv->slot] = np;
         if (sv->target && sv->target->write_point == p)
            sv->target->write_point = np;
         if (p == point)
            again = np;
      }
   }
   return again;
}

static int
psgx_kick(struct sgxws_ctx *c, uint32_t seq)
{
   struct psgx_dev *dd = ddev(c->dev);

   if (c->dev->nosubmit)
      return 0;
   struct psgx_ctx *k = c->k;
   uint32_t pds = c->dev->heap_base[SGX_HEAP_PDSPIXEL];
   struct drm_powervr_sgx_cmd_render render = {
      .head.size = sizeof(render),
      .pixel_event_pds_addr = c->pixev,
      .pixel_event_pds_rows = c->pixev_rows,
      .bg_pds_secondary_addr = pds + ((c->bg_pds[0] & 0x3ffffff) << 4),
      .bg_pds_secondary_rows = c->bg_pds[0] >> 26,
      .bg_pds_primary_addr = pds + ((c->bg_pds[2] & 0x3ffffff) << 4),
      .bg_pds_primary_rows = c->bg_pds[2] >> 26,
      .bg_depth_f32 = sgxws_f32(1.0f),
      .depth_bias_units = c->bias_units,
      .depth_bias_factor_f32 = sgxws_f32(c->bias_factor),
   };
   struct drm_powervr_sgx_ext_sgx545_render zls = {
      .base.name = DRM_POWERVR_SGX_EXT_SGX545_RENDER,
   };
   /* the ZLS buffer's depths: a float each, per sample (4x: 4 a pixel) */
   uint32_t pad = sgxws_zls_pixels(c->rt->w, c->rt->h, false) *
                  (c->rt->samples ? c->rt->samples : 1);
   struct drm_powervr_sgx_cmd_ta_kick kicks[TA_KICKS];
   struct shared_use sh[ARRAY_SIZE(c->use) + 1];
   struct drm_powervr_sgx_cache_range ranges[ARRAY_SIZE(sh) + 1];
   struct drm_powervr_sgx_sync_op ops[4];
   struct drm_powervr_sgx_job job;
   struct drm_powervr_sgx_ioctl_submit_jobs_args sj = {
      .jobs = {.stride = sizeof(job), .count = 1, .array = (uintptr_t)&job},
   };
   unsigned n_sh = 0, n_ops = 0, n_ranges;
   uint64_t point, t0;
   int e = 0;

   if (c->dev->core->host_tiled && !c->ht_job.ta)
      return psgx_kick_transfer(c, seq);
   if (c->dev->core->usse == SGX_USSE2)
      return psgx_kick_sgx544(c, seq);

   /* a 4x render keeps a depth and a stencil per sample: the kernel refuses
    * one without its ZLS buffer (sgxws_target.samples) */
   if (c->rt->samples > 1 &&
       (!c->target.zls_va ||
        !(dd->render_exts & BITFIELD64_BIT(DRM_POWERVR_SGX_EXT_SGX545_RENDER)))) {
      mesa_loge("sgx: a 4x render without its ZLS buffer, not kicked");
      return -EINVAL;
   }
   /* an RT dataset of the context a reset replaced: made again (the old one
    * went with its context) */
   if (c->rt->ctx_gen != k->gen && !dd->lost) {
      struct drm_powervr_sgx_ioctl_destroy_rt_dataset_args d = {
         .handle = (uint32_t)(uintptr_t)c->rt->k};

      xioctl(dd->fd, DRM_IOCTL_POWERVR_SGX_DESTROY_RT_DATASET, &d);
      if ((e = psgx_rt_init(c, c->rt)))
         dd->lost = true;
   }

   /* the scene's VDM stream (it ends with the terminate words), then one of
    * the terminate words alone */
   /* (a frame the TA bins for a host-tiled core: one kick of its stream) */
   const unsigned n_kicks = c->ht_job.ta ? 1 : TA_KICKS;

   for (unsigned i = 0; i < n_kicks; i++) {
      kicks[i] = (struct drm_powervr_sgx_cmd_ta_kick){
         .head.size = sizeof(kicks[i]),
         .vdm_base = c->ht_job.ta ? c->ht_job.vdm_base : c->vdm_start,
      };
      if (i) {
         kicks[i].vdm_base = c->vdm.bo.va + ((c->vdm.used + 3) & ~3u);
         sgxws_vdm_end(c);
      }
   }
   if (c->target.zls_va && !c->target.zls_nostore &&
       (c->target.zls_load || !c->target.zls_load_only) &&
       (dd->render_exts & BITFIELD64_BIT(DRM_POWERVR_SGX_EXT_SGX545_RENDER))) {
      /* the kernel adds the tile count and the ZLS base */
      render.depth_addr = c->target.zls_va;
      render.stencil_addr = c->target.zls_va + pad * 4;
      zls.zls_control = SGXWS_ZLS_BASE |
                        (c->target.zls_load_only ? 0 : SGXWS_ZLS_STORE) |
                        (c->target.zls_load ? SGXWS_ZLS_LOAD : 0);
      /* the 3D flags of a render with a depth buffer (kick b19-20) [D] */
      zls.flags_3d = 0x180;
      render.head.extensions = (uintptr_t)&zls;
   }

   /* occlusion queries: the counters to the frame's result slot */
   struct drm_powervr_sgx_ext_vis_results vis = {
      .base.name = DRM_POWERVR_SGX_EXT_VIS_RESULTS,
   };
   if (c->vis_slot >= 0 && c->vis_bo.impl &&
       (dd->render_exts & BITFIELD64_BIT(DRM_POWERVR_SGX_EXT_VIS_RESULTS))) {
      vis.results_handle = ((struct psgx_bo *)c->vis_bo.impl)->handle;
      vis.results_offset = 32 * c->vis_slot;
      vis.base.next = render.head.extensions;
      render.head.extensions = (uintptr_t)&vis;
   }

   if (c->target.bo)
      add_shared(sh, &n_sh, c->target.bo, true);
   for (unsigned i = 0; i < c->n_use; i++)
      add_shared(sh, &n_sh, c->use[i].bo, c->use[i].write);

   n_ranges = cache_ranges(c, sh, n_sh, ranges);

   simple_mtx_lock(&dd->lock);
   point = ++dd->point;
   ops[n_ops++] = (struct drm_powervr_sgx_sync_op){
      .handle = dd->timeline,
      .flags = DRM_POWERVR_SGX_SYNC_OP_FLAG_HANDLE_TYPE_TIMELINE_SYNCOBJ |
               DRM_POWERVR_SGX_SYNC_OP_FLAG_SIGNAL,
      .value = point,
   };
   if (n_sh) {
      if (shared_wait(dd, sh, n_sh))
         ops[n_ops++] = (struct drm_powervr_sgx_sync_op){
            .handle = dd->in_sync,
            .flags = DRM_POWERVR_SGX_SYNC_OP_FLAG_HANDLE_TYPE_SYNCOBJ |
                     DRM_POWERVR_SGX_SYNC_OP_FLAG_WAIT,
         };
      ops[n_ops++] = (struct drm_powervr_sgx_sync_op){
         .handle = dd->out_sync,
         .flags = DRM_POWERVR_SGX_SYNC_OP_FLAG_HANDLE_TYPE_SYNCOBJ |
                  DRM_POWERVR_SGX_SYNC_OP_FLAG_SIGNAL,
      };
   }
   ta_route_order(k, dd, false, point, ops, &n_ops);
   job = (struct drm_powervr_sgx_job){
      .type = DRM_POWERVR_SGX_JOB_TYPE_RENDER,
      .context_handle = k->handle,
      .cmd = (uintptr_t)&render,
      .sync_ops = {.stride = sizeof(ops[0]),
                   .count = n_ops,
                   .array = (uintptr_t)ops},
      .cache_ranges = {.stride = sizeof(ranges[0]),
                       .count = n_ranges,
                       .array = (uintptr_t)ranges},
      .ta_kicks = {.stride = sizeof(kicks[0]),
                   .count = n_kicks,
                   .array = (uintptr_t)kicks},
      .rt_dataset_handle = (uint32_t)(uintptr_t)c->rt->k,
   };
   t0 = sgxws_now_ns();
   if (dd->lost) {
      e = -EIO; /* nothing reaches a lost device */
   } else if (c->dev->dry_run >= 0 && c->frames >= (unsigned)c->dev->dry_run) {
      e = -ECANCELED; /* built, not sent */
   } else if ((e = xioctl(dd->fd, DRM_IOCTL_POWERVR_SGX_SUBMIT_JOBS, &sj))) {
      if (e == -ECANCELED) {
         replace_context(c);
      } else if (e == -EIO) {
         mesa_loge("sgx: the GPU is lost: nothing more is rendered");
         dd->lost = true;
         c->reset = SGXWS_RESET_LOST;
      } else {
         mesa_loge("sgx: SUBMIT_JOBS failed: %d", e);
      }
   }
   c->ns_kick += sgxws_now_ns() - t0;
   /* a job that never ran still gets its point, so waits on it end */
   if (e)
      drmSyncobjTimelineSignal(dd->fd, &dd->timeline, &point, 1);
   else
      shared_signal(dd, sh, n_sh);
   simple_mtx_unlock(&dd->lock);

   k->point[kick_point(seq)] = point;
   if (c->target.bo && c->target.bo->impl)
      dbo(c->target.bo)->write_point = point;
   for (unsigned i = 0; i < c->n_use; i++)
      if (c->use[i].write)
         dbo(c->use[i].bo)->write_point = point;
   /* a lost frame isn't an error to the caller: the reset is reported
    * through sgxws_reset_status */
   return e == -ECANCELED || e == -EIO ? 0 : e;
}

static int
psgx_wait_seq(struct sgxws_ctx *c, uint32_t seq, unsigned timeout_ms)
{
   struct psgx_ctx *k = c->k;

   if (c->dev->nosubmit)
      return 0;
   return frame_wait(ddev(c->dev), &k->point[kick_point(seq)], timeout_ms);
}

static int
psgx_seq_syncobj(struct sgxws_ctx *c, uint32_t seq, uint32_t *syncobj, uint64_t *point)
{
   struct psgx_ctx *k = c->k;
   const uint64_t p = k->point[kick_point(seq)];

   if (!p)
      return -ENOENT;
   *syncobj = ddev(c->dev)->timeline;
   *point = p;
   return 0;
}

/* ------------------------------------------------------------------ device */

static void
psgx_dev_destroy(struct sgxws_dev *d)
{
   struct psgx_dev *dd = ddev(d);
   struct drm_powervr_sgx_ioctl_destroy_vm_context_args a = {.handle = dd->vm};

   simple_mtx_lock(&dd->lock);
   cache_trim(dd, 0);
   reap(dd, true);
   simple_mtx_unlock(&dd->lock);
   xioctl(dd->fd, DRM_IOCTL_POWERVR_SGX_DESTROY_VM_CONTEXT, &a);
   drmSyncobjDestroy(dd->fd, dd->timeline);
   drmSyncobjDestroy(dd->fd, dd->in_sync);
   drmSyncobjDestroy(dd->fd, dd->out_sync);
   for (unsigned i = 0; i < 16; i++)
      if (dd->has_heap[i])
         util_vma_heap_finish(&dd->vma[i]);
   simple_mtx_destroy(&dd->lock);
   free(dd->zombies);
   free(dd->imports);
   free(dd->cache);
   free(dd);
}

static bool
psgx_vis_ok(struct sgxws_dev *d)
{
   return ddev(d)->render_exts &
          BITFIELD64_BIT(DRM_POWERVR_SGX_EXT_VIS_RESULTS);
}

static int
psgx_rendered(struct sgxws_dev *d)
{
   struct drm_powervr_sgx_dev_query_state st = {0};
   struct drm_powervr_sgx_ioctl_dev_query_args q = {
      .type = DRM_POWERVR_SGX_DEV_QUERY_STATE_GET,
      .size = sizeof(st),
      .pointer = (uintptr_t)&st,
   };

   /* (a kernel without the query: -EINVAL) */
   if (xioctl(ddev(d)->fd, DRM_IOCTL_POWERVR_SGX_DEV_QUERY, &q))
      return -1;
   return !!(st.flags & DRM_POWERVR_SGX_STATE_RENDERED);
}

static const struct sgxws_kif psgx_kif = {
   .name = "powervr_sgx",
   .dev_destroy = psgx_dev_destroy,
   .bo_alloc = psgx_bo_alloc,
   .bo_free = psgx_bo_free,
   .bo_import = psgx_bo_import,
   .bo_export = psgx_bo_export,
   .bo_kms_handle = psgx_bo_kms_handle,
   .bo_wait = psgx_bo_wait,
   .code_upload = psgx_code_upload,
   .code_reset = psgx_code_reset,
   .ctx_init = psgx_ctx_init,
   .ctx_fini = psgx_ctx_fini,
   .rt_init = psgx_rt_init,
   .rt_fini = psgx_rt_fini,
   .kick = psgx_kick,
   .wait_seq = psgx_wait_seq,
   .seq_syncobj = psgx_seq_syncobj,
   .vis_ok = psgx_vis_ok,
   .reset_probe = psgx_reset_probe,
   .rendered = psgx_rendered,
};

static int
dev_query(int fd, uint32_t type, void *out, uint32_t size)
{
   struct drm_powervr_sgx_ioctl_dev_query_args q = {.type = type,
                                                    .size = size,
                                                    .pointer = (uintptr_t)out};

   return xioctl(fd, DRM_IOCTL_POWERVR_SGX_DEV_QUERY, &q);
}

int
sgxws_powervr_sgx_dev_create(int fd, const struct sgxws_dev_options *opts,
                             struct sgxws_dev **out)
{
   struct drm_powervr_sgx_heap heaps[DRM_POWERVR_SGX_HEAP_COUNT] = {0};
   struct drm_powervr_sgx_dev_query_heap_info hi = {
      .heaps = {.stride = sizeof(heaps[0]),
                .count = DRM_POWERVR_SGX_HEAP_COUNT,
                .array = (uintptr_t)heaps},
   };
   struct drm_powervr_sgx_dev_query_gpu_info gi = {0};
   struct drm_powervr_sgx_dev_query_limits li = {0};
   struct drm_powervr_sgx_dev_query_commands cq = {0};
   struct drm_powervr_sgx_ioctl_create_vm_context_args vm = {0};
   drmVersionPtr ver;
   struct psgx_dev *dd = calloc(1, sizeof(*dd));
   struct sgxws_dev *d = &dd->base;
   uint64_t cap = 0;
   int e;

   if (!dd)
      return -ENOMEM;
   d->kif = &psgx_kif;
   dd->fd = fd;
   dd->pb_pages = opts->pb_pages;
   dd->export_fence = !opts->no_export_fence;
   if (opts->trace)
      mesa_logw("sgx: SGX_TRACE is for the services driver; ignored");
   ver = drmGetVersion(fd);
   if (!ver || ver->version_major != PSGX_UAPI_MAJOR) {
      mesa_loge("sgx: powervr_sgx uAPI %d.%d, this Mesa speaks %d.x",
                ver ? ver->version_major : -1, ver ? ver->version_minor : -1,
                PSGX_UAPI_MAJOR);
      drmFreeVersion(ver);
      e = -ENODEV;
      goto fail;
   }
   drmFreeVersion(ver);
   if (drmGetCap(fd, DRM_CAP_SYNCOBJ_TIMELINE, &cap) || !cap) {
      mesa_loge("sgx: powervr_sgx without timeline syncobjs");
      e = -ENODEV;
      goto fail;
   }
   if ((e = dev_query(fd, DRM_POWERVR_SGX_DEV_QUERY_GPU_INFO_GET, &gi,
                      sizeof(gi))) ||
       (e = dev_query(fd, DRM_POWERVR_SGX_DEV_QUERY_LIMITS_GET, &li,
                      sizeof(li))) ||
       (e = dev_query(fd, DRM_POWERVR_SGX_DEV_QUERY_HEAP_INFO_GET, &hi,
                      sizeof(hi))) ||
       (e = dev_query(fd, DRM_POWERVR_SGX_DEV_QUERY_COMMANDS_GET, &cq,
                      sizeof(cq)))) {
      mesa_loge("sgx: DEV_QUERY failed: %d", e);
      goto fail;
   }
   /* render jobs, or (the SGX544) transfer jobs that render over a region
    * array (sgx_frame544.c): the core's frames are transfer jobs */
   if (!(cq.job_types & BITFIELD_BIT(DRM_POWERVR_SGX_JOB_TYPE_RENDER)) &&
       !((cq.job_types & BITFIELD_BIT(DRM_POWERVR_SGX_JOB_TYPE_TRANSFER)) &&
         (cq.transfer_exts &
          BITFIELD64_BIT(DRM_POWERVR_SGX_EXT_SGX544_TRANSFER_REGIONS)))) {
      mesa_loge("sgx: powervr_sgx offers neither render jobs nor region transfers "
                "on core %#x", gi.core_id);
      e = -ENODEV;
      goto fail;
   }
   dd->render_exts = cq.render_exts;
   dd->transfer_exts = cq.transfer_exts;
   if (!(dd->render_exts & (BITFIELD64_BIT(DRM_POWERVR_SGX_EXT_SGX545_RENDER) |
                            BITFIELD64_BIT(DRM_POWERVR_SGX_EXT_SGX544_ZLS))))
      mesa_logw("sgx: no SGX545 render or SGX544 ZLS extension: depth and stencil aren't stored");
   d->info.core_id = gi.core_id;
   d->info.core_revision = gi.core_revision;
   d->info.num_cores = gi.num_cores;
   d->info.zero_copy = true;
   d->info.priorities = true;
   d->info.rt_max_width = li.rt_max_width;
   d->info.rt_max_height = li.rt_max_height;
   d->info.rt_max_samples = li.rt_max_samples;
   for (unsigned i = 0; i < DRM_POWERVR_SGX_HEAP_COUNT && i < hi.heaps.count;
        i++) {
      enum sgx_heap id = heap_ids[i];
      uint64_t lo = heaps[i].base, hi_ = heaps[i].base + heaps[i].size;

      if (!heaps[i].size || hi_ > 1ull << 32)
         continue;
      d->heap_base[id] = (uint32_t)lo;
      if (id == SGX_HEAP_PDSPIXEL)
         dd->pds_heap_size = heaps[i].size;
      /* nothing at a heap's first page: a PDS state word or DOUTU word of 0
       * would name it */
      util_vma_heap_init(&dd->vma[id], lo + 0x1000, heaps[i].size - 0x1000);
      dd->vma[id].alloc_high = false;
      dd->has_heap[id] = true;
   }
   if (!dd->has_heap[SGX_HEAP_GENERAL] || !dd->has_heap[SGX_HEAP_PDSPIXEL] ||
       !dd->has_heap[SGX_HEAP_PDSVERTEX] || !dd->has_heap[SGX_HEAP_PIXSHADER] ||
       !dd->has_heap[SGX_HEAP_VTXSHADER]) {
      mesa_loge("sgx: powervr_sgx lacks a heap the winsys needs");
      e = -ENODEV;
      goto fail_heaps;
   }
   d->usse_base_index[0] =
      (uint8_t)heaps[DRM_POWERVR_SGX_HEAP_USSE_PIXEL].usse_base_index;
   d->usse_base_index[1] =
      (uint8_t)heaps[DRM_POWERVR_SGX_HEAP_USSE_VERTEX].usse_base_index;
   d->usse_window_log2 =
      (uint8_t)heaps[DRM_POWERVR_SGX_HEAP_USSE_PIXEL].usse_window_log2;
   d->doutu_offset_bytes = !!(li.caps & DRM_POWERVR_SGX_CAP_DOUTU_OFFSET_BYTES);
   /* SGX_NATIVE_TA=1: a host-tiled core's frames go through its TA when the
    * kernel runs the SGX531 stream (the SGX535's sgx535_native; sgx_frame.c
    * drops it for any other core) */
   d->native_ta = (li.caps & DRM_POWERVR_SGX_CAP_NATIVE_TA) && getenv("SGX_NATIVE_TA") &&
                  atoi(getenv("SGX_NATIVE_TA"));
   if ((e = xioctl(fd, DRM_IOCTL_POWERVR_SGX_CREATE_VM_CONTEXT, &vm))) {
      mesa_loge("sgx: CREATE_VM_CONTEXT failed: %d", e);
      goto fail_heaps;
   }
   dd->vm = vm.handle;
   if (drmSyncobjCreate(fd, 0, &dd->timeline) ||
       drmSyncobjCreate(fd, 0, &dd->in_sync) ||
       drmSyncobjCreate(fd, 0, &dd->out_sync)) {
      e = -errno;
      if (dd->timeline)
         drmSyncobjDestroy(fd, dd->timeline);
      if (dd->in_sync)
         drmSyncobjDestroy(fd, dd->in_sync);
      goto fail_vm;
   }
   simple_mtx_init(&dd->lock, mtx_plain);
   if (opts->verbose)
      mesa_logi("sgx: powervr_sgx: core %#x rev %#x, firmware interface %u",
                gi.core_id, gi.core_revision, gi.fw_interface_version);
   *out = d;
   return 0;

fail_vm: {
   struct drm_powervr_sgx_ioctl_destroy_vm_context_args a = {.handle = dd->vm};

   xioctl(fd, DRM_IOCTL_POWERVR_SGX_DESTROY_VM_CONTEXT, &a);
}
fail_heaps:
   for (unsigned i = 0; i < 16; i++)
      if (dd->has_heap[i])
         util_vma_heap_finish(&dd->vma[i]);
fail:
   free(dd);
   return e;
}
