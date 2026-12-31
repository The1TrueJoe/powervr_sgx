/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * fakegpu: an SGX544 that draws nothing, for running a real GLES client on a
 * PC: the real EGL, GLSL compiler, state tracker, driver and shader compiler
 * over a powervr_sgx device whose jobs are done as soon as they are
 * submitted.  It is for what the CPU does (shader compiles, above all): no
 * pixel is drawn, a read of the render target gives zeros.  With FAKEGPU_LAZY=1
 * a job is done only once something waits for it, the latest a job can be.
 *
 *   cc -O2 -Wall -shared -fPIC $(pkg-config --cflags libdrm) -I UAPI_DIR \
 *      fakegpu.c -o libfakegpu.so
 *   LD_PRELOAD=./libfakegpu.so EGL_PLATFORM=surfaceless \
 *      LD_LIBRARY_PATH=BUILD/src/egl:... SGX_STATS=1 client
 *
 * The device node is a sparse memfd: a buffer is a range of it, so the
 * driver's own mmap works.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <xf86drm.h>

#include "powervr_sgx_drm.h"

#define FAKE_DRIVER_NAME   "powervr_sgx"
#define FAKE_UAPI_MAJOR    1
#define FAKE_CORE_ID       0x01191201u /* the A31's SGX544MP2 */
#define FAKE_CORE_REVISION 0x00010105u
#define FAKE_NUM_CORES     2u          /* its two cores */
#define FAKE_RT_MAX        4096u
#define FAKE_VA_BITS       32u
#define FAKE_PB_PAGES      1024u
#define FAKE_MAX_TA_KICKS  64u
#define FAKE_PAGE_LOG2     12u
#define FAKE_WINDOW_LOG2   19u
#define FAKE_VTX_BASE      10u
#define FAKE_BOS_MAX       65536u
#define FAKE_FILE_BYTES    (1ull << 38) /* sparse */
#define FAKE_NODE_CAP      64
/* every job's point is reached already */
#define FAKE_TIMELINE_DONE (UINT64_MAX / 2)

#define FAKE_HEAP(b, s) {.base = (b), .size = (s), .page_size_log2 = FAKE_PAGE_LOG2}
/* the kernel's (sgx544_heaps, drm/powervr_sgx/pvrsgx_core.c) */
static const struct drm_powervr_sgx_heap fake_heaps[DRM_POWERVR_SGX_HEAP_COUNT] = {
   /* (it holds the PDS heaps' alias, 0x80000000 above them) */
   [DRM_POWERVR_SGX_HEAP_GENERAL] = FAKE_HEAP(0x3e000000u, 0xb2000000u),
   [DRM_POWERVR_SGX_HEAP_PDS_PIXEL] = FAKE_HEAP(0x2e000000u, 0x02000000u),
   [DRM_POWERVR_SGX_HEAP_PDS_VERTEX] = FAKE_HEAP(0x30400000u, 0x01c00000u),
   [DRM_POWERVR_SGX_HEAP_USSE_PIXEL] = {.base = 0x37000000u, .size = 0x00500000u,
                                        .page_size_log2 = FAKE_PAGE_LOG2,
                                        .usse_window_log2 = FAKE_WINDOW_LOG2},
   [DRM_POWERVR_SGX_HEAP_USSE_VERTEX] = {.base = 0x3c000000u, .size = 0x00200000u,
                                         .page_size_log2 = FAKE_PAGE_LOG2,
                                         .usse_base_index = FAKE_VTX_BASE,
                                         .usse_window_log2 = FAKE_WINDOW_LOG2},
   [DRM_POWERVR_SGX_HEAP_TEXTURE] = FAKE_HEAP(0xf0000000u, 0x10000000u),
};

static int fake_fd = -1;
static char fake_node[FAKE_NODE_CAP];
static char *fake_nodes[DRM_NODE_MAX] = {fake_node, fake_node, fake_node};
static drmDevice fake_device;
static uint64_t fake_bo_offset[FAKE_BOS_MAX], fake_bo_size[FAKE_BOS_MAX];
static uint64_t fake_next_offset;
static uint32_t fake_next_handle = 1;

__attribute__((constructor)) static void
fake_open(void)
{
   fake_fd = memfd_create(FAKE_DRIVER_NAME, MFD_CLOEXEC);
   if (fake_fd < 0 || ftruncate(fake_fd, (off_t)FAKE_FILE_BYTES)) {
      perror("fakegpu: memfd");
      exit(EXIT_FAILURE);
   }
   snprintf(fake_node, sizeof(fake_node), "/proc/self/fd/%d", fake_fd);
   fake_device.nodes = fake_nodes;
   fake_device.available_nodes = 1 << DRM_NODE_PRIMARY | 1 << DRM_NODE_RENDER;
   fake_device.bustype = DRM_BUS_PLATFORM;
}

/* ---- the device ---- */

int
drmGetDevices2(uint32_t flags, drmDevicePtr devices[], int max_devices)
{
   (void)flags;
   if (devices && max_devices > 0)
      devices[0] = &fake_device;
   return 1;
}

int
drmGetDevice2(int fd, uint32_t flags, drmDevicePtr *device)
{
   (void)fd;
   (void)flags;
   *device = &fake_device;
   return 0;
}

void
drmFreeDevice(drmDevicePtr *device)
{
   if (device)
      *device = NULL;
}

void
drmFreeDevices(drmDevicePtr devices[], int count)
{
   for (int i = 0; devices && i < count; i++)
      devices[i] = NULL;
}

int
drmDevicesEqual(drmDevicePtr a, drmDevicePtr b)
{
   return a == b;
}

int
drmGetNodeTypeFromFd(int fd)
{
   (void)fd;
   return DRM_NODE_RENDER;
}

char *
drmGetRenderDeviceNameFromFd(int fd)
{
   (void)fd;
   return strdup(fake_node);
}

char *
drmGetDeviceNameFromFd2(int fd)
{
   (void)fd;
   return strdup(fake_node);
}

drmVersionPtr
drmGetVersion(int fd)
{
   drmVersionPtr v = calloc(1, sizeof(*v));

   (void)fd;
   if (v) {
      v->version_major = FAKE_UAPI_MAJOR;
      v->name = strdup(FAKE_DRIVER_NAME);
      v->name_len = (int)strlen(FAKE_DRIVER_NAME);
   }
   return v;
}

void
drmFreeVersion(drmVersionPtr v)
{
   if (v)
      free(v->name);
   free(v);
}

int
drmGetCap(int fd, uint64_t capability, uint64_t *value)
{
   (void)fd;
   (void)capability;
   *value = 1;
   return 0;
}

/* ---- fences: every one is done, or with FAKEGPU_LAZY=1 those up to the last one waited for ---- */

static uint64_t fake_waited;

static int
fake_lazy(void)
{
   static int lazy = -1;

   if (lazy < 0) {
      const char *e = getenv("FAKEGPU_LAZY");

      lazy = e && atoi(e) != 0;
   }
   return lazy;
}

int
drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle)
{
   (void)fd;
   (void)flags;
   *handle = fake_next_handle++;
   return 0;
}

int
drmSyncobjDestroy(int fd, uint32_t handle)
{
   (void)fd;
   (void)handle;
   return 0;
}

int
drmSyncobjTimelineWait(int fd, uint32_t *handles, uint64_t *points, unsigned num_handles,
                       int64_t timeout_nsec, unsigned flags, uint32_t *first_signaled)
{
   (void)fd;
   (void)handles;
   (void)flags;
   for (unsigned i = 0; fake_lazy() && i < num_handles; i++) {
      if (points[i] <= fake_waited)
         continue;
      if (!timeout_nsec)
         return -ETIME;
      fake_waited = points[i];
   }
   if (first_signaled)
      *first_signaled = 0;
   return 0;
}

int
drmSyncobjTimelineSignal(int fd, const uint32_t *handles, uint64_t *points,
                         uint32_t handle_count)
{
   (void)fd;
   (void)handles;
   (void)points;
   (void)handle_count;
   return 0;
}

/* binary syncobjs (the Vulkan runtime's fences and semaphores): every one is
 * signaled, for every job is done */
int
drmSyncobjWait(int fd, uint32_t *handles, unsigned num_handles, int64_t timeout_nsec,
               unsigned flags, uint32_t *first_signaled)
{
   (void)fd;
   (void)handles;
   (void)num_handles;
   (void)timeout_nsec;
   (void)flags;
   if (first_signaled)
      *first_signaled = 0;
   return 0;
}

int
drmSyncobjReset(int fd, const uint32_t *handles, uint32_t handle_count)
{
   (void)fd;
   (void)handles;
   (void)handle_count;
   return 0;
}

int
drmSyncobjSignal(int fd, const uint32_t *handles, uint32_t handle_count)
{
   (void)fd;
   (void)handles;
   (void)handle_count;
   return 0;
}

int
drmSyncobjQuery(int fd, uint32_t *handles, uint64_t *points, uint32_t handle_count)
{
   (void)fd;
   (void)handles;
   for (uint32_t i = 0; i < handle_count; i++)
      points[i] = fake_lazy() ? fake_waited : FAKE_TIMELINE_DONE;
   return 0;
}

/* ---- the ioctls ---- */

static int
fake_query(struct drm_powervr_sgx_ioctl_dev_query_args *q)
{
   void *out = (void *)(uintptr_t)q->pointer;

   switch (q->type) {
   case DRM_POWERVR_SGX_DEV_QUERY_GPU_INFO_GET:
      *(struct drm_powervr_sgx_dev_query_gpu_info *)out =
         (struct drm_powervr_sgx_dev_query_gpu_info){
            .core_id = FAKE_CORE_ID,
            .core_revision = FAKE_CORE_REVISION,
            .fw_interface_version = DRM_POWERVR_SGX_FW_IF_V1,
            .num_cores = FAKE_NUM_CORES,
         };
      return 0;
   case DRM_POWERVR_SGX_DEV_QUERY_LIMITS_GET:
      *(struct drm_powervr_sgx_dev_query_limits *)out = (struct drm_powervr_sgx_dev_query_limits){
         .rt_max_width = FAKE_RT_MAX,
         .rt_max_height = FAKE_RT_MAX,
         .rt_max_samples = 1,
         .pb_min_pages = 1,
         .pb_default_pages = FAKE_PB_PAGES,
         .pb_max_pages = FAKE_PB_PAGES,
         .max_ta_kicks = FAKE_MAX_TA_KICKS,
         .va_bits = FAKE_VA_BITS,
         .max_layers = 1,
      };
      return 0;
   case DRM_POWERVR_SGX_DEV_QUERY_HEAP_INFO_GET: {
      struct drm_powervr_sgx_dev_query_heap_info *hi = out;

      hi->heaps.count = DRM_POWERVR_SGX_HEAP_COUNT;
      memcpy((void *)(uintptr_t)hi->heaps.array, fake_heaps, sizeof(fake_heaps));
      return 0;
   }
   case DRM_POWERVR_SGX_DEV_QUERY_COMMANDS_GET:
      *(struct drm_powervr_sgx_dev_query_commands *)out =
         (struct drm_powervr_sgx_dev_query_commands){
            .job_types = 1u << DRM_POWERVR_SGX_JOB_TYPE_RENDER |
                         1u << DRM_POWERVR_SGX_JOB_TYPE_TRANSFER,
            .render_exts = 1ull << DRM_POWERVR_SGX_EXT_SGX544_RENDER |
                           1ull << DRM_POWERVR_SGX_EXT_SGX544_ZLS |
                           1ull << DRM_POWERVR_SGX_EXT_SGX544_TRANSFER_REGIONS,
            .ta_kick_exts = 1ull << DRM_POWERVR_SGX_EXT_SGX544_TA,
            .transfer_exts = 1ull << DRM_POWERVR_SGX_EXT_SGX544_TRANSFER_REGIONS |
                             1ull << DRM_POWERVR_SGX_EXT_SGX544_TA,
         };
      return 0;
   default:
      return EINVAL;
   }
}

static int
fake_create_bo(struct drm_powervr_sgx_ioctl_create_bo_args *a)
{
   uint32_t h = fake_next_handle++;

   if (h >= FAKE_BOS_MAX || fake_next_offset + a->size > FAKE_FILE_BYTES)
      return ENOMEM;
   fake_bo_offset[h] = fake_next_offset;
   fake_bo_size[h] = a->size;
   fake_next_offset += a->size;
   a->handle = h;
   return 0;
}

static int
fake_ioctl(unsigned long request, void *arg)
{
   switch (request) {
   case DRM_IOCTL_POWERVR_SGX_DEV_QUERY:
      return fake_query(arg);
   case DRM_IOCTL_POWERVR_SGX_CREATE_BO:
      return fake_create_bo(arg);
   case DRM_IOCTL_POWERVR_SGX_GET_BO_MMAP_OFFSET: {
      struct drm_powervr_sgx_ioctl_get_bo_mmap_offset_args *a = arg;

      a->offset = fake_bo_offset[a->handle];
      return 0;
   }
   case DRM_IOCTL_GEM_CLOSE: {
      struct drm_gem_close *a = arg;

      /* (its pages go back; the range isn't used again) */
      if (a->handle < FAKE_BOS_MAX && fake_bo_size[a->handle])
         fallocate(fake_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                   (off_t)fake_bo_offset[a->handle], (off_t)fake_bo_size[a->handle]);
      return 0;
   }
   case DRM_IOCTL_POWERVR_SGX_CREATE_VM_CONTEXT:
      ((struct drm_powervr_sgx_ioctl_create_vm_context_args *)arg)->handle = fake_next_handle++;
      return 0;
   case DRM_IOCTL_POWERVR_SGX_CREATE_CONTEXT:
      ((struct drm_powervr_sgx_ioctl_create_context_args *)arg)->handle = fake_next_handle++;
      return 0;
   case DRM_IOCTL_POWERVR_SGX_CREATE_RT_DATASET:
      ((struct drm_powervr_sgx_ioctl_create_rt_dataset_args *)arg)->handle = fake_next_handle++;
      return 0;
   case DRM_IOCTL_POWERVR_SGX_GET_CONTEXT_STATE: {
      struct drm_powervr_sgx_ioctl_get_context_state_args *a = arg;

      a->state = 0;
      a->reset_count = 0;
      return 0;
   }
   case DRM_IOCTL_POWERVR_SGX_UPLOAD_CODE:
      ((struct drm_powervr_sgx_ioctl_upload_code_args *)arg)->bad_offset = UINT64_MAX;
      return 0;
   case DRM_IOCTL_POWERVR_SGX_DESTROY_VM_CONTEXT:
   case DRM_IOCTL_POWERVR_SGX_DESTROY_CONTEXT:
   case DRM_IOCTL_POWERVR_SGX_DESTROY_RT_DATASET:
   case DRM_IOCTL_POWERVR_SGX_VM_BIND:
   case DRM_IOCTL_POWERVR_SGX_SUBMIT_JOBS:
      return 0;
   default:
      fprintf(stderr, "fakegpu: ioctl %#lx\n", request);
      return EINVAL;
   }
}

int
drmIoctl(int fd, unsigned long request, void *arg)
{
   int e = fake_ioctl(request, arg);

   (void)fd;
   if (!e)
      return 0;
   errno = e;
   return -1;
}
