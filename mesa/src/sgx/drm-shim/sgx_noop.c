/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

/*
 * powervr_sgx answered from plain memory, for CI: the gallium driver runs
 * with no GPU (after Mesa's src/imagination/drm-shim). Every job is done as
 * soon as it is submitted, and nothing draws.
 *
 *   SGX_CORE=core            the core the kernel says it is: sgx545 (the
 *                            default), sgx530, sgx531 or sgx535
 *   SGX_DUMP_JOBS=file       every job written there, with a digest of every
 *                            buffer its VM maps (mesa/tests/driver-diff)
 *
 * The answers are the kernel's for each core (drm/powervr_sgx/pvrsgx_core.c,
 * pvrsgx_drv.c), with the SGX530 and SGX531 transfers enabled as with
 * allow_unisolated=1 (the SGX535 has them with multiple contexts).
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "drm-shim/drm_shim.h"
#include "drm-uapi/powervr_sgx_drm.h"
#include "util/macros.h"
#include "util/u_debug.h"

#define HEAPS DRM_POWERVR_SGX_HEAP_COUNT

struct shim_core {
   const char *name;
   uint32_t core_id, core_rev;
   uint32_t max_samples, va_bits, caps, pb_max_pages;
   uint32_t usse_window_log2;
   uint64_t heap[HEAPS][2]; /* base, end */
   uint64_t render_exts, ta_kick_exts, transfer_exts;
};

#define EXT(n) BITFIELD64_BIT(DRM_POWERVR_SGX_EXT_##n)

static const struct shim_core cores[] = {
   {
      .name = "sgx545",
      .core_id = 0x01150000,
      .core_rev = 0x0001000e,
      .max_samples = 4,
      .va_bits = 32,
      .caps = DRM_POWERVR_SGX_CAP_BACKWARD_BLITS,
      .pb_max_pages = 0x8000,
      .usse_window_log2 = 19,
      .heap = {
         [DRM_POWERVR_SGX_HEAP_GENERAL] = {0x3e000000, 0xf0000000},
         [DRM_POWERVR_SGX_HEAP_PDS_PIXEL] = {0x2e000000, 0x30000000},
         [DRM_POWERVR_SGX_HEAP_PDS_VERTEX] = {0x30400000, 0x32000000},
         [DRM_POWERVR_SGX_HEAP_USSE_PIXEL] = {0x37000000, 0x37500000},
         [DRM_POWERVR_SGX_HEAP_USSE_VERTEX] = {0x3c000000, 0x3c200000},
         [DRM_POWERVR_SGX_HEAP_TEXTURE] = {0xf0000000, 0x100000000ull},
      },
      /* with a microkernel that collects occlusion results */
      .render_exts = EXT(SGX545_RENDER) | EXT(VIS_RESULTS),
      .ta_kick_exts = EXT(SGX545_TA_KICK),
   },
   {
      .name = "sgx530",
      .core_id = 0x01120000,
      .core_rev = 0x00010205,
      .max_samples = 1,
      .va_bits = 28,
      .caps = DRM_POWERVR_SGX_CAP_BACKWARD_BLITS |
              DRM_POWERVR_SGX_CAP_DOUTU_OFFSET_BYTES,
      .pb_max_pages = 0x2000,
      .usse_window_log2 = 15,
      .heap = {
         [DRM_POWERVR_SGX_HEAP_GENERAL] = {0x01800000, 0x05000000},
         [DRM_POWERVR_SGX_HEAP_PDS_PIXEL] = {0x0d800000, 0x0e000000},
         [DRM_POWERVR_SGX_HEAP_PDS_VERTEX] = {0x0e000000, 0x0e800000},
         [DRM_POWERVR_SGX_HEAP_USSE_PIXEL] = {0x0f400000, 0x0f900000},
         [DRM_POWERVR_SGX_HEAP_USSE_VERTEX] = {0x0fc00000, 0x0fe00000},
         [DRM_POWERVR_SGX_HEAP_TEXTURE] = {0x05000000, 0x08400000},
      },
      .render_exts = EXT(SGX545_RENDER),
      .ta_kick_exts = EXT(SGX545_TA_KICK),
      /* with a microkernel that programs ZLS */
      .transfer_exts = EXT(SGX530_TRANSFER) | EXT(SGX530_ZLS),
   },
   {
      .name = "sgx531",
      .core_id = 0x01160000,
      .core_rev = 0x00010100,
      .max_samples = 1,
      .va_bits = 28,
      .caps = DRM_POWERVR_SGX_CAP_BACKWARD_BLITS |
              DRM_POWERVR_SGX_CAP_DOUTU_OFFSET_BYTES,
      .pb_max_pages = 0x2000,
      .usse_window_log2 = 15,
      .heap = {
         [DRM_POWERVR_SGX_HEAP_GENERAL] = {0x01800000, 0x05000000},
         [DRM_POWERVR_SGX_HEAP_PDS_PIXEL] = {0x0d800000, 0x0e000000},
         [DRM_POWERVR_SGX_HEAP_PDS_VERTEX] = {0x0e000000, 0x0e800000},
         [DRM_POWERVR_SGX_HEAP_USSE_PIXEL] = {0x0f400000, 0x0f900000},
         [DRM_POWERVR_SGX_HEAP_USSE_VERTEX] = {0x0fc00000, 0x0fe00000},
         [DRM_POWERVR_SGX_HEAP_TEXTURE] = {0x05000000, 0x08400000},
      },
      .render_exts = EXT(SGX545_RENDER),
      .ta_kick_exts = EXT(SGX545_TA_KICK),
      /* with a microkernel that programs ZLS */
      .transfer_exts = EXT(SGX530_TRANSFER) | EXT(SGX530_ZLS),
   },
   {
      /* the SGX545's heaps and commands, the SGX530's transfer */
      .name = "sgx535",
      .core_id = 0x01130000,
      .core_rev = 0x00010201,
      .max_samples = 1,
      .va_bits = 32,
      .caps = DRM_POWERVR_SGX_CAP_BACKWARD_BLITS |
              DRM_POWERVR_SGX_CAP_DOUTU_OFFSET_BYTES,
      .pb_max_pages = 0x8000,
      .usse_window_log2 = 15, /* a DOUTU reaches 32 KiB, as on the SGX530 */
      .heap = {
         [DRM_POWERVR_SGX_HEAP_GENERAL] = {0x3e000000, 0xf0000000},
         [DRM_POWERVR_SGX_HEAP_PDS_PIXEL] = {0x2e000000, 0x30000000},
         [DRM_POWERVR_SGX_HEAP_PDS_VERTEX] = {0x30400000, 0x32000000},
         [DRM_POWERVR_SGX_HEAP_USSE_PIXEL] = {0x37000000, 0x37500000},
         [DRM_POWERVR_SGX_HEAP_USSE_VERTEX] = {0x3c000000, 0x3c200000},
         [DRM_POWERVR_SGX_HEAP_TEXTURE] = {0xf0000000, 0x100000000ull},
      },
      .render_exts = EXT(SGX545_RENDER),
      .ta_kick_exts = EXT(SGX545_TA_KICK),
      .transfer_exts = EXT(SGX530_TRANSFER) | EXT(SGX530_ZLS),
   },
};

static const struct shim_core *core = &cores[0];

/* a VM_BIND mapping */
struct mapping {
   uint32_t vm;
   uint64_t va, size, bo_offset;
   struct shim_bo *bo;
};

static struct {
   mtx_t lock;
   struct mapping *maps; /* by VA */
   unsigned n_maps, max_maps;
   uint32_t next_vm, next_ctx, next_rt;
   bool rendered;
   FILE *dump;
   uint64_t jobs;
} s;

static int
fail(int e)
{
   errno = e;
   return -1;
}

/* the kernel's query_put(): min of both sizes out, its own size back */
static int
query_put(struct drm_powervr_sgx_ioctl_dev_query_args *a, const void *v,
          uint32_t len)
{
   if (a->pointer)
      memcpy((void *)(uintptr_t)a->pointer, v, MIN2(a->size, len));
   a->size = a->pointer ? MIN2(a->size, len) : len;
   return 0;
}

static int
query_heaps(struct drm_powervr_sgx_ioctl_dev_query_args *a)
{
   struct drm_powervr_sgx_dev_query_heap_info info = {0};
   struct drm_powervr_sgx_heap heaps[HEAPS] = {0};

   if (!a->pointer) {
      a->size = sizeof(info);
      return 0;
   }
   memcpy(&info, (void *)(uintptr_t)a->pointer, MIN2(a->size, sizeof(info)));
   for (unsigned i = 0; i < HEAPS; i++) {
      bool usse = i == DRM_POWERVR_SGX_HEAP_USSE_PIXEL ||
                  i == DRM_POWERVR_SGX_HEAP_USSE_VERTEX;

      heaps[i].base = core->heap[i][0];
      heaps[i].size = core->heap[i][1] - core->heap[i][0];
      heaps[i].page_size_log2 = 12;
      heaps[i].usse_base_index = i == DRM_POWERVR_SGX_HEAP_USSE_VERTEX ? 10 : 0;
      heaps[i].usse_window_log2 = usse ? core->usse_window_log2 : 0;
   }
   if (info.heaps.array) {
      uint32_t len = MIN2(info.heaps.stride, sizeof(heaps[0]));
      uint8_t *dst = (uint8_t *)(uintptr_t)info.heaps.array;

      if (!info.heaps.stride)
         return fail(EINVAL);
      for (unsigned i = 0; i < MIN2(info.heaps.count, HEAPS); i++) {
         memcpy(dst + i * info.heaps.stride, &heaps[i], len);
         memset(dst + i * info.heaps.stride + len, 0, info.heaps.stride - len);
      }
   }
   info.heaps.stride = sizeof(heaps[0]);
   info.heaps.count = HEAPS;
   return query_put(a, &info, sizeof(info));
}

static int
sgx_ioctl_dev_query(UNUSED int fd, UNUSED unsigned long request, void *arg)
{
   struct drm_powervr_sgx_ioctl_dev_query_args *a = arg;

   switch (a->type) {
   case DRM_POWERVR_SGX_DEV_QUERY_GPU_INFO_GET: {
      struct drm_powervr_sgx_dev_query_gpu_info gi = {
         .core_id = core->core_id,
         .core_revision = core->core_rev,
         .fw_interface_version = DRM_POWERVR_SGX_FW_IF_V1,
      };

      return query_put(a, &gi, sizeof(gi));
   }
   case DRM_POWERVR_SGX_DEV_QUERY_LIMITS_GET: {
      struct drm_powervr_sgx_dev_query_limits li = {
         .rt_max_width = 2048,
         .rt_max_height = 2048,
         .rt_max_samples = core->max_samples,
         .pb_min_pages = 0x100,
         .pb_default_pages = MIN2(0x1000, core->pb_max_pages),
         .pb_max_pages = core->pb_max_pages,
         .max_ta_kicks = 2,
         .va_bits = core->va_bits,
         .caps = core->caps,
         .max_layers = 1,
      };

      return query_put(a, &li, sizeof(li));
   }
   case DRM_POWERVR_SGX_DEV_QUERY_QUIRKS_GET: {
      struct drm_powervr_sgx_dev_query_quirks q = {0};

      return query_put(a, &q, sizeof(q));
   }
   case DRM_POWERVR_SGX_DEV_QUERY_HEAP_INFO_GET:
      return query_heaps(a);
   case DRM_POWERVR_SGX_DEV_QUERY_COMMANDS_GET: {
      struct drm_powervr_sgx_dev_query_commands c = {
         .job_types = BITFIELD_BIT(DRM_POWERVR_SGX_JOB_TYPE_NULL) |
                      BITFIELD_BIT(DRM_POWERVR_SGX_JOB_TYPE_RENDER) |
                      BITFIELD_BIT(DRM_POWERVR_SGX_JOB_TYPE_TRANSFER),
         .render_exts = core->render_exts,
         .ta_kick_exts = core->ta_kick_exts,
         .transfer_exts = core->transfer_exts,
      };

      return query_put(a, &c, sizeof(c));
   }
   case DRM_POWERVR_SGX_DEV_QUERY_STATE_GET: {
      struct drm_powervr_sgx_dev_query_state st = {
         .flags = s.rendered ? DRM_POWERVR_SGX_STATE_RENDERED : 0,
      };

      return query_put(a, &st, sizeof(st));
   }
   default:
      return fail(EINVAL);
   }
}

static int
sgx_ioctl_create_bo(int fd, UNUSED unsigned long request, void *arg)
{
   struct drm_powervr_sgx_ioctl_create_bo_args *a = arg;
   struct shim_fd *shim_fd = drm_shim_fd_lookup(fd);
   struct shim_bo *bo = calloc(1, sizeof(*bo));

   if (!bo || !a->size || a->size > UINT32_MAX ||
       drm_shim_bo_init(bo, a->size)) {
      free(bo);
      return fail(ENOMEM);
   }
   /* zero, as the kernel's are: the shim's memory is reused */
   fallocate(shim_device.mem_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
             bo->mem_addr, bo->size);
   a->handle = drm_shim_bo_get_handle(shim_fd, bo);
   drm_shim_bo_put(bo);
   return 0;
}

static int
sgx_ioctl_get_bo_mmap_offset(int fd, UNUSED unsigned long request, void *arg)
{
   struct drm_powervr_sgx_ioctl_get_bo_mmap_offset_args *a = arg;
   struct shim_fd *shim_fd = drm_shim_fd_lookup(fd);
   struct shim_bo *bo = drm_shim_bo_lookup(shim_fd, a->handle);

   if (!bo)
      return fail(ENOENT);
   a->offset = drm_shim_bo_get_mmap_offset(shim_fd, bo);
   drm_shim_bo_put(bo);
   return 0;
}

static int
sgx_ioctl_create_vm_context(UNUSED int fd, UNUSED unsigned long request,
                            void *arg)
{
   struct drm_powervr_sgx_ioctl_create_vm_context_args *a = arg;

   mtx_lock(&s.lock);
   a->handle = ++s.next_vm;
   mtx_unlock(&s.lock);
   return 0;
}

/* [va, va + size) of vm unmapped: whole mappings dropped, partial ones cut
 * (s.lock held) */
static void
unmap_range(uint32_t vm, uint64_t va, uint64_t size)
{
   uint64_t end = va + size;

   for (unsigned i = 0; i < s.n_maps;) {
      struct mapping *m = &s.maps[i];
      uint64_t m_end = m->va + m->size;

      if (m->vm != vm || m_end <= va || m->va >= end) {
         i++;
         continue;
      }
      if (m->va < va && m_end > end) {
         /* the middle: two mappings left */
         struct mapping tail = *m;

         if (s.n_maps == s.max_maps) {
            s.max_maps = MAX2(16, s.max_maps * 2);
            s.maps = realloc(s.maps, s.max_maps * sizeof(*s.maps));
            m = &s.maps[i];
         }
         tail.bo_offset += end - m->va;
         tail.va = end;
         tail.size = m_end - end;
         drm_shim_bo_get(tail.bo);
         m->size = va - m->va;
         memmove(&s.maps[i + 2], &s.maps[i + 1],
                 (s.n_maps - i - 1) * sizeof(*s.maps));
         s.maps[i + 1] = tail;
         s.n_maps++;
         return;
      }
      if (m->va < va) {
         m->size = va - m->va;
         i++;
      } else if (m_end > end) {
         m->bo_offset += end - m->va;
         m->size = m_end - end;
         m->va = end;
         i++;
      } else {
         drm_shim_bo_put(m->bo);
         memmove(m, m + 1, (s.n_maps - i - 1) * sizeof(*s.maps));
         s.n_maps--;
      }
   }
}

static void
map_range(uint32_t vm, struct shim_bo *bo, uint64_t va, uint64_t size,
          uint64_t bo_offset)
{
   unsigned i = 0;

   unmap_range(vm, va, size);
   while (i < s.n_maps && s.maps[i].va < va)
      i++;
   if (s.n_maps == s.max_maps) {
      s.max_maps = MAX2(16, s.max_maps * 2);
      s.maps = realloc(s.maps, s.max_maps * sizeof(*s.maps));
   }
   memmove(&s.maps[i + 1], &s.maps[i], (s.n_maps - i) * sizeof(*s.maps));
   s.maps[i] = (struct mapping){vm, va, size, bo_offset, bo};
   s.n_maps++;
}

static int
sgx_ioctl_destroy_vm_context(UNUSED int fd, UNUSED unsigned long request,
                             void *arg)
{
   struct drm_powervr_sgx_ioctl_destroy_vm_context_args *a = arg;

   mtx_lock(&s.lock);
   unmap_range(a->handle, 0, UINT64_MAX);
   mtx_unlock(&s.lock);
   return 0;
}

static int
sgx_ioctl_vm_bind(int fd, UNUSED unsigned long request, void *arg)
{
   struct drm_powervr_sgx_ioctl_vm_bind_args *a = arg;
   struct shim_fd *shim_fd = drm_shim_fd_lookup(fd);
   const uint8_t *ops = (const uint8_t *)(uintptr_t)a->ops.array;
   int ret = 0;

   mtx_lock(&s.lock);
   for (unsigned i = 0; i < a->ops.count; i++) {
      struct drm_powervr_sgx_vm_bind_op op = {0};

      memcpy(&op, ops + i * a->ops.stride, MIN2(a->ops.stride, sizeof(op)));
      if (op.op == DRM_POWERVR_SGX_VM_BIND_OP_UNMAP) {
         unmap_range(a->vm_context_handle, op.device_addr, op.size);
      } else {
         struct shim_bo *bo = drm_shim_bo_lookup(shim_fd, op.handle);

         if (!bo) {
            ret = fail(ENOENT);
            break;
         }
         map_range(a->vm_context_handle, bo, op.device_addr, op.size,
                   op.bo_offset);
      }
   }
   mtx_unlock(&s.lock);
   return ret;
}

static int
sgx_ioctl_create_context(UNUSED int fd, UNUSED unsigned long request, void *arg)
{
   struct drm_powervr_sgx_ioctl_create_context_args *a = arg;

   mtx_lock(&s.lock);
   a->handle = ++s.next_ctx;
   mtx_unlock(&s.lock);
   return 0;
}

static int
sgx_ioctl_get_context_state(UNUSED int fd, UNUSED unsigned long request,
                            void *arg)
{
   struct drm_powervr_sgx_ioctl_get_context_state_args *a = arg;

   a->state = DRM_POWERVR_SGX_CONTEXT_STATE_OK;
   a->reset_count = 0;
   return 0;
}

static int
sgx_ioctl_create_rt_dataset(UNUSED int fd, UNUSED unsigned long request,
                            void *arg)
{
   struct drm_powervr_sgx_ioctl_create_rt_dataset_args *a = arg;

   mtx_lock(&s.lock);
   a->handle = ++s.next_rt;
   mtx_unlock(&s.lock);
   return 0;
}

static int
sgx_ioctl_upload_code(int fd, UNUSED unsigned long request, void *arg)
{
   struct drm_powervr_sgx_ioctl_upload_code_args *a = arg;
   struct shim_fd *shim_fd = drm_shim_fd_lookup(fd);
   struct shim_bo *bo = drm_shim_bo_lookup(shim_fd, a->handle);
   int ret = 0;

   if (!bo)
      return fail(ENOENT);
   a->bad_offset = ~0ull;
   if (!a->size || (a->offset | a->size) & 7 || a->offset + a->size > bo->size ||
       pwrite(shim_device.mem_fd, (const void *)(uintptr_t)a->pointer, a->size,
              bo->mem_addr + a->offset) != (ssize_t)a->size)
      ret = fail(EINVAL);
   drm_shim_bo_put(bo);
   return ret;
}

/* ------------------------------------------------------------------ dump */

static void
dump_hex(const char *what, const void *p, size_t len)
{
   const uint8_t *b = p;

   fprintf(s.dump, "  %s", what);
   for (size_t i = 0; i < len; i++)
      fprintf(s.dump, "%s%02x", i % 4 ? "" : " ", b[i]);
   fputc('\n', s.dump);
}

static size_t
ext_size(uint32_t name)
{
   switch (name) {
   case DRM_POWERVR_SGX_EXT_SGX545_RENDER:
      return sizeof(struct drm_powervr_sgx_ext_sgx545_render);
   case DRM_POWERVR_SGX_EXT_SGX545_TA_KICK:
      return sizeof(struct drm_powervr_sgx_ext_sgx545_ta_kick);
   case DRM_POWERVR_SGX_EXT_SGX530_TRANSFER:
      return sizeof(struct drm_powervr_sgx_ext_sgx530_transfer);
   case DRM_POWERVR_SGX_EXT_VIS_RESULTS:
      return sizeof(struct drm_powervr_sgx_ext_vis_results);
   case DRM_POWERVR_SGX_EXT_SGX530_ZLS:
      return sizeof(struct drm_powervr_sgx_ext_sgx530_zls);
   default:
      return sizeof(struct drm_powervr_sgx_ext);
   }
}

/* a command and its extensions, user pointers written as 0 */
static void
dump_cmd(const char *what, const void *cmd)
{
   struct drm_powervr_sgx_cmd_head head;
   uint64_t next;
   uint8_t buf[256];

   if (!cmd)
      return;
   memcpy(&head, cmd, sizeof(head));
   memcpy(buf, cmd, MIN2(head.size, sizeof(buf)));
   memset(buf + offsetof(struct drm_powervr_sgx_cmd_head, extensions), 0,
          sizeof(head.extensions));
   dump_hex(what, buf, MIN2(head.size, sizeof(buf)));
   for (next = head.extensions; next;) {
      struct drm_powervr_sgx_ext ext;
      size_t len;

      memcpy(&ext, (const void *)(uintptr_t)next, sizeof(ext));
      len = MIN2(ext_size(ext.name), sizeof(buf));
      memcpy(buf, (const void *)(uintptr_t)next, len);
      memset(buf + offsetof(struct drm_powervr_sgx_ext, next), 0, sizeof(ext.next));
      dump_hex("ext", buf, len);
      next = ext.next;
   }
}

static void
dump_array(const char *what, const struct drm_powervr_sgx_obj_array *a)
{
   for (unsigned i = 0; i < a->count; i++)
      dump_hex(what, (const uint8_t *)(uintptr_t)a->array + i * a->stride,
               a->stride);
}

/* FNV-1a over the bytes a mapping shows */
static uint64_t
digest(const struct mapping *m)
{
   uint64_t h = 0xcbf29ce484222325ull;
   uint8_t buf[65536];

   for (uint64_t off = 0; off < m->size;) {
      size_t len = MIN2(sizeof(buf), m->size - off);
      ssize_t got = pread(shim_device.mem_fd, buf, len,
                          m->bo->mem_addr + m->bo_offset + off);

      if (got <= 0)
         break;
      for (ssize_t i = 0; i < got; i++)
         h = (h ^ buf[i]) * 0x100000001b3ull;
      off += got;
   }
   return h;
}

static void
dump_job(const struct drm_powervr_sgx_job *j, uint32_t vm)
{
   fprintf(s.dump, "job %" PRIu64 " type %u ctx %u flags %#x rt %u\n", s.jobs,
           j->type, j->context_handle, j->flags, j->rt_dataset_handle);
   dump_cmd("cmd", (const void *)(uintptr_t)j->cmd);
   for (unsigned i = 0; i < j->ta_kicks.count; i++)
      dump_cmd("kick", (const uint8_t *)(uintptr_t)j->ta_kicks.array +
                          i * j->ta_kicks.stride);
   dump_array("sync", &j->sync_ops);
   dump_array("range", &j->cache_ranges);
   for (unsigned i = 0; i < s.n_maps; i++) {
      const struct mapping *m = &s.maps[i];

      if (m->vm == vm)
         fprintf(s.dump, "  map %#010" PRIx64 " %#" PRIx64 " %016" PRIx64 "\n",
                 m->va, m->size, digest(m));
   }
}

static int
sgx_ioctl_submit_jobs(UNUSED int fd, UNUSED unsigned long request, void *arg)
{
   struct drm_powervr_sgx_ioctl_submit_jobs_args *a = arg;
   const char *path = debug_get_option("SGX_DUMP_JOBS", NULL);

   mtx_lock(&s.lock);
   if (path && !s.dump)
      s.dump = fopen(path, "w");
   for (unsigned i = 0; i < a->jobs.count; i++) {
      struct drm_powervr_sgx_job j = {0};

      memcpy(&j, (const uint8_t *)(uintptr_t)a->jobs.array + i * a->jobs.stride,
             MIN2(a->jobs.stride, sizeof(j)));
      if (j.type == DRM_POWERVR_SGX_JOB_TYPE_RENDER)
         s.rendered = true;
      /* one VM a process, as the winsys makes */
      if (s.dump)
         dump_job(&j, s.next_vm);
      s.jobs++;
   }
   if (s.dump)
      fflush(s.dump);
   mtx_unlock(&s.lock);
   a->failed_index = ~0u;
   return 0;
}

static int
sgx_ioctl_noop(UNUSED int fd, UNUSED unsigned long request, UNUSED void *arg)
{
   return 0;
}

#define SGX_IOC_NR(n) (_IOC_NR(DRM_IOCTL_POWERVR_SGX_##n) - DRM_COMMAND_BASE)

static ioctl_fn_t driver_ioctls[] = {
   [SGX_IOC_NR(DEV_QUERY)] = sgx_ioctl_dev_query,
   [SGX_IOC_NR(CREATE_BO)] = sgx_ioctl_create_bo,
   [SGX_IOC_NR(GET_BO_MMAP_OFFSET)] = sgx_ioctl_get_bo_mmap_offset,
   [SGX_IOC_NR(CREATE_VM_CONTEXT)] = sgx_ioctl_create_vm_context,
   [SGX_IOC_NR(DESTROY_VM_CONTEXT)] = sgx_ioctl_destroy_vm_context,
   [SGX_IOC_NR(VM_BIND)] = sgx_ioctl_vm_bind,
   [SGX_IOC_NR(CREATE_CONTEXT)] = sgx_ioctl_create_context,
   [SGX_IOC_NR(DESTROY_CONTEXT)] = sgx_ioctl_noop,
   [SGX_IOC_NR(GET_CONTEXT_STATE)] = sgx_ioctl_get_context_state,
   [SGX_IOC_NR(CREATE_RT_DATASET)] = sgx_ioctl_create_rt_dataset,
   [SGX_IOC_NR(DESTROY_RT_DATASET)] = sgx_ioctl_noop,
   [SGX_IOC_NR(UPLOAD_CODE)] = sgx_ioctl_upload_code,
   [SGX_IOC_NR(SUBMIT_JOBS)] = sgx_ioctl_submit_jobs,
};

static void
driver_fini(void)
{
   if (s.dump)
      fclose(s.dump);
}

void
drm_shim_driver_init(void)
{
   const char *name = debug_get_option("SGX_CORE", "sgx545");

   core = NULL;
   for (unsigned i = 0; i < ARRAY_SIZE(cores); i++) {
      if (!strcasecmp(name, cores[i].name))
         core = &cores[i];
   }
   if (!core) {
      fprintf(stderr, "sgx-drm-shim: no core %s; sgx545 instead\n", name);
      core = &cores[0];
   }
   mtx_init(&s.lock, mtx_plain);

   shim_device.driver_ioctls = driver_ioctls;
   shim_device.driver_ioctl_count = ARRAY_SIZE(driver_ioctls);
   shim_device.version_major = 1;
   shim_device.version_minor = 0;
   shim_device.version_patchlevel = 0;

   /* the loader picks sgx for an Intel device under powervr_sgx (both cores) */
   drm_shim_pci_device_setup(0x8086, 0x089b, "0000:00:0d.0", "powervr_sgx");
   atexit(driver_fini);
}
