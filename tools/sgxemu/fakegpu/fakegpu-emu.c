// SPDX-License-Identifier: MIT
/* Copyright © 2026 Andrew Haines */

/*
 * libfakegpu-emu: tools/usc/fakegpu/fakegpu.c's interface, with libsgxemu
 * drawing the pixels. A real GLES or Vulkan client (the real EGL or Vulkan
 * loader, compiler, state tracker and driver) runs on a PC over a powervr_sgx
 * device whose jobs the emulated SGX544 runs as they are submitted: a render
 * target read back holds what the model drew.
 *
 *   make -C tools/sgxemu fakegpu        (build/libfakegpu-emu.so)
 *   LD_PRELOAD=build/libfakegpu-emu.so SGXV_ICD=.../libvulkan_sgx.so sgx_vk544 clear
 *
 * Environment:
 *   SGXEMU_PROFILE=name   the emulated part (default a31-mp2; sgxemu_profile_find())
 *   SGXEMU_TRACE=flags    libsgxemu's trace flags (SGXEMU_TRACE_*), the log on stderr
 *   SGXEMU_DUMP=dir       each render's target as dir/render-NNNN.ppm
 *   SGXEMU_QUIET=1        no per-job notes on stderr
 *
 * In place of the kernel and the microkernel this file does what they do for
 * a job, by register: it maps the client's buffers in a GPU page table of its
 * own (the memory is a memfd, its offsets the GPU's physical addresses), sets
 * the code bases as pvrsgx_fw.c does, writes the registers a 3D-only render's
 * command programs (ukernel/cores/sgx544/core.usasm's T3_CMD table with the words
 * pvrsgx_transfer_job_build() and pvrsgx_transfer_sgx544_setup() give) and
 * kicks the 3D. Every job is done when its submit returns, so every syncobj
 * is signaled, as libfakegpu's are. What the model can't run yet is said
 * once on stderr.
 */
#define _GNU_SOURCE
#include <pthread.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <xf86drm.h>

#include "powervr_sgx_drm.h"
#include "sgxemu.h"
#include "../src/sgxemu_hw.h"

#define FAKE_DRIVER_NAME   "powervr_sgx"
#define FAKE_UAPI_MAJOR    1
#define FAKE_RT_MAX        4096u
#define FAKE_VA_BITS       32u
#define FAKE_PB_PAGES      1024u
#define FAKE_MAX_TA_KICKS  64u
/* SGXEMU_RT_SAMPLES=4: the limits say the kernel makes 4x renders, as the A31's powervr_sgx does with
 * sgx544_msaa=1, so Mesa offers 4 samples (desktop GL 3.0 asks GL_MAX_SAMPLES >= 4); unset, 1 sample a pixel,
 * as before. A 4x render's sample positions go in 0x04c8 as the kernel writes them (sgx544_3d.c models 4x) */
#define FAKE_RT_SAMPLES_ENV "SGXEMU_RT_SAMPLES"
#define FAKE_RT_SAMPLES_4X  4u
#define FAKE_PAGE_LOG2     12u
#define FAKE_PAGE_BYTES    (1u << FAKE_PAGE_LOG2)
#define FAKE_WINDOW_LOG2   19u
#define FAKE_VTX_BASE      10u
#define FAKE_BOS_MAX       65536u
#define FAKE_NODE_CAP      64
#define FAKE_TIMELINE_DONE (UINT64_MAX / 2)
#define FAKE_DEFAULT_PROFILE "a31-mp2"

/*
 * The GPU's physical memory: the memfd, its first pages the page directory and
 * tables. The PTEs hold 32-bit addresses (pvrsgx_hw.h SGX_MMU_*), so it is
 * under 4 GiB; on a 32-bit host 1 GiB.
 */
#if UINTPTR_MAX > 0xffffffffu
#define EMU_PHYS_BYTES     0xfffff000ull
#else
#define EMU_PHYS_BYTES     0x40000000ull
#endif
/* (page 0 stays unused: a directory list base of 0 is none) */
#define EMU_PD_ENTRIES     1024u
#define EMU_PT_ENTRIES     1024u
#define EMU_PT_BYTES       (EMU_PD_ENTRIES * FAKE_PAGE_BYTES)
/* a VM context's directory page, then its 1024 tables */
#define EMU_VM_BYTES       (FAKE_PAGE_BYTES + EMU_PT_BYTES)
#define EMU_VMS_MAX        64u
#define EMU_PRIV_PA        FAKE_PAGE_BYTES	/* this file's own page */
/*
 * the occlusion-query results' page (pvrsgx_transfer.c sgx544_vis_setup): every render's
 * SGX544_CR_VIS_RESULTS_BASE, cleared before it; room for all the ISP B word's indices
 */
#define EMU_VIS_PA         (EMU_PRIV_PA + FAKE_PAGE_BYTES)
#define EMU_VIS_INDICES    4096u
#define EMU_VIS_BYTES      (EMU_VIS_INDICES * (uint32_t)sizeof(uint32_t))
#define EMU_BO_PA_FIRST    (EMU_VIS_PA + EMU_VIS_BYTES)
#define EMU_PTE_VALID_SHIFT 0
#define EMU_PTE_VALID_FLAG (1u << EMU_PTE_VALID_SHIFT)
#define EMU_PD_INDEX_SHIFT 22
#define EMU_PT_INDEX_SHIFT FAKE_PAGE_LOG2
#define EMU_PT_INDEX_MASK  (EMU_PT_ENTRIES - 1u)
/* this file's own page, mapped at a device address no heap holds: the empty region array */
#define EMU_PRIV_VA        0x01000000u
#define EMU_VIS_VA         (EMU_PRIV_VA + FAKE_PAGE_BYTES)
/* what a render gives the client (DRM_POWERVR_SGX_EXT_VIS_RESULTS): the first words, aligned */
#define EMU_VIS_COUNTERS   8u	/* PVRSGX_VIS_COUNTERS */
#define EMU_VIS_RESULT_BYTES (EMU_VIS_COUNTERS * (uint32_t)sizeof(uint32_t))

/* the 3D-only render's command words (pvrsgx_transfer.c, pvrsgx_fwif.h) */
#define XFER_BG_OBJECT_MARK_SHIFT	25
#define XFER_BG_OBJECT_MARK_FLAG	(1u << XFER_BG_OBJECT_MARK_SHIFT)
#define XFER_BG_OBJECT_ON_VAL		0x300u
#define XFER_IPFMISC_PASS_SHIFT		16
#define XFER_IPFMISC_PASS_VAL_LAST	0xfu
#define XFER_REQ_BASE_ALIGN		0x100000u
#define XFER_TILE_X_SHIFT		0
#define XFER_TILE_Y_SHIFT		16
/* an empty region array: one entry outside the target, first and last (pvrsgx_transfer.c) */
#define RGN_EMPTY_W0_RAW		(RGN_W0_OUTSIDE_FLAG | RGN_W0_FIRST_FLAG | RGN_W0_B28_FLAG | RGN_W0_B31_FLAG)
/* the master's clock writes (sgx544-a31.md "Core clocks before the first core access") */
#define CLOCK_4000_RAW			0x1u
#define CLOCK_4020_RAW			0x2aau
#define CLOCK_4004_RAW			0xau
#define SGX544_CR_MASTER_CLK_4020	0x4020
#define SGX544_CR_MASTER_CLK_4004	0x4004
/* USE_CODE_BASE's value: the address in 64-byte units, the data master above (pvrsgx_fw.c) */
#define CODE_BASE_ADDR_SHIFT		6
#define CODE_BASE_DM_SHIFT		26
#define CODE_BASE_DM_VAL_PIXEL		1u
#define CODE_BASE_PIXEL_BASES		10u
#define CODE_BASE_SPARE			14u
#define CODE_BASE_VERTEX_BASES		4u
/* the PPM dump: the target's B8G8R8A8 words */
#define DUMP_PATH_BYTES			512
#define DUMP_SHIFT_R			16
#define DUMP_SHIFT_G			8
#define DUMP_SHIFT_B			0
#define DUMP_CHANNEL_MASK		0xffu
#define RUN_BUDGET_INSNS		(1ull << 32)
/* the TA's registers for a scene (pvrsgx_ta.c): 32-pixel tiles, the sample positions */
#define TILE_PX				32u
#define SAMPLE_POS_1X_RAW		0x00000088u
#define SAMPLE_POS_4X_RAW		0xeaa26e26u
/* the empty region array's marks */
#define RGN_W0_OUTSIDE_SHIFT		9
#define RGN_W0_OUTSIDE_FLAG		(1u << RGN_W0_OUTSIDE_SHIFT)
#define RGN_W0_FIRST_SHIFT		26
#define RGN_W0_FIRST_FLAG		(1u << RGN_W0_FIRST_SHIFT)
#define RGN_W0_B28_SHIFT		28
#define RGN_W0_B28_FLAG			(1u << RGN_W0_B28_SHIFT)
#define RGN_W0_B31_SHIFT		31
#define RGN_W0_B31_FLAG			(1u << RGN_W0_B31_SHIFT)
#define FAKE_RTS_MAX			1024u

#define FAKE_HEAP(b, s) {.base = (b), .size = (s), .page_size_log2 = FAKE_PAGE_LOG2}
/* the kernel's (sgx544_heaps, drm/powervr_sgx/pvrsgx_core.c), as libfakegpu's */
static const struct drm_powervr_sgx_heap fake_heaps[DRM_POWERVR_SGX_HEAP_COUNT] = {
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
static uint8_t *fake_mem;
static char fake_node[FAKE_NODE_CAP];
static char *fake_nodes[DRM_NODE_MAX] = {fake_node, fake_node, fake_node};
static drmDevice fake_device;
static uint64_t fake_bo_offset[FAKE_BOS_MAX], fake_bo_size[FAKE_BOS_MAX];
static uint64_t fake_next_offset = EMU_BO_PA_FIRST;
static uint32_t fake_next_handle = 1;
static struct sgxemu *emu;
static const struct sgxemu_profile *emu_profile;
static unsigned int emu_renders;
static int emu_quiet;
/* the RT datasets' sizes, by handle: the TA's tile range */
static struct { uint32_t handle, width, height, samples; } fake_rts[FAKE_RTS_MAX];
static unsigned int fake_n_rts;

static void
emu_note(const char *what)
{
   static char said[16][96];
   static unsigned n;

   for (unsigned i = 0; i < n; i++)
      if (!strcmp(said[i], what))
         return;
   if (n < 16)
      snprintf(said[n++], sizeof(said[0]), "%s", what);
   fprintf(stderr, "fakegpu-emu: %s\n", what);
}

/* ---- the GPU's memory ---- */

static int
emu_dma_read(void *opaque, uint64_t pa, void *buf, size_t len)
{
   (void)opaque;
   if (pa >= EMU_PHYS_BYTES || len > EMU_PHYS_BYTES - pa)
      return -1;
   memcpy(buf, fake_mem + pa, len);
   return 0;
}

static int
emu_dma_write(void *opaque, uint64_t pa, const void *buf, size_t len)
{
   (void)opaque;
   if (pa >= EMU_PHYS_BYTES || len > EMU_PHYS_BYTES - pa)
      return -1;
   memcpy(fake_mem + pa, buf, len);
   return 0;
}

static void
emu_log(void *opaque, const char *line)
{
   (void)opaque;
   fprintf(stderr, "sgxemu: %s\n", line);
}

static void
emu_w32(uint64_t pa, uint32_t v)
{
   memcpy(fake_mem + pa, &v, sizeof(v));
}

/* The VM contexts, an address space each as the kernel's: the directory's address (0: none yet)
 * and the handle (0: free, its directory and tables all 0) */
static struct { uint64_t pd; uint32_t handle; } emu_vms[EMU_VMS_MAX];
static uint32_t emu_ctx_vm[FAKE_BOS_MAX]; /* a context's VM context, by handle */

/* the directory of the VM context handle, 0 if there is none */
static uint64_t
emu_vm_pd(uint32_t handle)
{
   for (unsigned i = 0; handle && i < EMU_VMS_MAX; i++)
      if (emu_vms[i].handle == handle)
         return emu_vms[i].pd;
   return 0;
}

/* One page of the address space of the directory at dir: va to pa, or unmapped (pa 0, valid false). */
static void
emu_map_page(uint64_t dir, uint32_t va, uint64_t pa, bool valid)
{
   uint32_t pd = va >> EMU_PD_INDEX_SHIFT, pt = (va >> EMU_PT_INDEX_SHIFT) & EMU_PT_INDEX_MASK;
   uint64_t table = dir + FAKE_PAGE_BYTES + (uint64_t)pd * FAKE_PAGE_BYTES;

   emu_w32(dir + 4u * pd, (uint32_t)table | EMU_PTE_VALID_FLAG);
   emu_w32(table + 4u * pt, valid ? ((uint32_t)pa | EMU_PTE_VALID_FLAG) : 0);
}

static int
emu_vm_create(uint32_t *handle)
{
   for (unsigned i = 0; i < EMU_VMS_MAX; i++) {
      if (emu_vms[i].handle)
         continue;
      if (!emu_vms[i].pd) {
         if (fake_next_offset + EMU_VM_BYTES > EMU_PHYS_BYTES)
            return ENOMEM;
         emu_vms[i].pd = fake_next_offset;
         fake_next_offset += EMU_VM_BYTES;
      }
      *handle = emu_vms[i].handle = fake_next_handle++;
      emu_map_page(emu_vms[i].pd, EMU_PRIV_VA, EMU_PRIV_PA, true);
      for (uint32_t off = 0; off < EMU_VIS_BYTES; off += FAKE_PAGE_BYTES)
         emu_map_page(emu_vms[i].pd, EMU_VIS_VA + off, EMU_VIS_PA + off, true);
      return 0;
   }
   return ENOMEM;
}

static void
emu_vm_destroy(uint32_t handle)
{
   for (unsigned i = 0; handle && i < EMU_VMS_MAX; i++) {
      if (emu_vms[i].handle != handle)
         continue;
      fallocate(fake_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)emu_vms[i].pd,
                (off_t)EMU_VM_BYTES);
      emu_vms[i].handle = 0;
   }
}

static uint32_t
code_base_val(uint32_t addr, uint32_t dm)
{
   return addr >> CODE_BASE_ADDR_SHIFT | dm << CODE_BASE_DM_SHIFT;
}

/* What the kernel and the microkernel set before any job: clocks, the MMU, the code bases. */
static void
emu_setup(void)
{
   const struct drm_powervr_sgx_heap *px = &fake_heaps[DRM_POWERVR_SGX_HEAP_USSE_PIXEL];
   const struct drm_powervr_sgx_heap *vx = &fake_heaps[DRM_POWERVR_SGX_HEAP_USSE_VERTEX];

   if (sgxemu_profile_window_bytes(emu_profile) > SGX_MASTER_BANK_OFF) {
      sgxemu_write(emu, SGX544_CR_MASTER_CORE, CLOCK_4000_RAW);
      sgxemu_write(emu, SGX544_CR_MASTER_CLK_4020, CLOCK_4020_RAW);
      sgxemu_write(emu, SGX544_CR_MASTER_CLK_4004, CLOCK_4004_RAW);
   }
   sgxemu_write(emu, SGX_CR_BIF_CTRL, 0);
   sgxemu_write(emu, SGX_CR_BIF_BANK0, 0);
   for (uint32_t i = 0; i < CODE_BASE_PIXEL_BASES; i++)
      sgxemu_write(emu, SGX_CR_USE_CODE_BASE_0 + 4 * i,
                   code_base_val(px->base + (i << px->usse_window_log2), CODE_BASE_DM_VAL_PIXEL));
   sgxemu_write(emu, SGX_CR_USE_CODE_BASE_0 + 4 * CODE_BASE_SPARE,
                code_base_val(px->base, CODE_BASE_DM_VAL_PIXEL));
   for (uint32_t i = 0; i < CODE_BASE_VERTEX_BASES; i++)
      sgxemu_write(emu, SGX_CR_USE_CODE_BASE_0 + 4 * (vx->usse_base_index + i),
                   code_base_val(vx->base + (i << vx->usse_window_log2), 0));
   /* the empty region array core 1 walks on a one-array render */
   emu_w32(EMU_PRIV_PA, RGN_EMPTY_W0_RAW);
}

__attribute__((constructor)) static void
fake_open(void)
{
   const char *name = getenv("SGXEMU_PROFILE");
   const char *trace = getenv("SGXEMU_TRACE");
   const char *quiet = getenv("SGXEMU_QUIET");
   struct sgxemu_host host = {
      .dma_read = emu_dma_read,
      .dma_write = emu_dma_write,
      .log = emu_log,
   };

   emu_quiet = quiet && atoi(quiet);
   fake_fd = memfd_create(FAKE_DRIVER_NAME, MFD_CLOEXEC);
   if (fake_fd < 0 || ftruncate(fake_fd, (off_t)EMU_PHYS_BYTES)) {
      perror("fakegpu-emu: memfd");
      exit(EXIT_FAILURE);
   }
   fake_mem = mmap(NULL, EMU_PHYS_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE,
                   fake_fd, 0);
   if (fake_mem == MAP_FAILED) {
      perror("fakegpu-emu: mmap");
      exit(EXIT_FAILURE);
   }
   emu_profile = sgxemu_profile_find(name ? name : FAKE_DEFAULT_PROFILE);
   if (!emu_profile) {
      fprintf(stderr, "fakegpu-emu: no profile \"%s\"\n", name);
      exit(EXIT_FAILURE);
   }
   emu = sgxemu_create(emu_profile, &host);
   if (!emu) {
      fprintf(stderr, "fakegpu-emu: out of memory\n");
      exit(EXIT_FAILURE);
   }
   if (trace)
      sgxemu_set_trace(emu, (uint32_t)strtoul(trace, NULL, 0));
   emu_setup();
   snprintf(fake_node, sizeof(fake_node), "/proc/self/fd/%d", fake_fd);
   fake_device.nodes = fake_nodes;
   fake_device.available_nodes = 1 << DRM_NODE_PRIMARY | 1 << DRM_NODE_RENDER;
   fake_device.bustype = DRM_BUS_PLATFORM;
}

/* ---- the device (libfakegpu's) ---- */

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

/* ---- syncobjs: every job is done when its submit returns, so a timeline's points are all reached;
 * a binary syncobj is unsignaled until the client signals it (a Vulkan fence's wait, from another
 * thread than the submit's) ---- */

#define FAKE_SYNCOBJS_MAX  65536u /* handles past this many read as signaled */
#define FAKE_NSEC_PER_SEC  1000000000ll

static bool fake_unsignaled[FAKE_SYNCOBJS_MAX];
static pthread_mutex_t fake_sync_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t fake_sync_cond;
static pthread_once_t fake_sync_once = PTHREAD_ONCE_INIT;

static void
fake_sync_init(void)
{
   pthread_condattr_t a;

   pthread_condattr_init(&a);
   pthread_condattr_setclock(&a, CLOCK_MONOTONIC); /* (the timeouts' clock) */
   pthread_cond_init(&fake_sync_cond, &a);
   pthread_condattr_destroy(&a);
}

static void
fake_sync_set(const uint32_t *handles, uint32_t n, bool unsignaled)
{
   pthread_once(&fake_sync_once, fake_sync_init);
   pthread_mutex_lock(&fake_sync_lock);
   for (uint32_t i = 0; i < n; i++)
      if (handles[i] < FAKE_SYNCOBJS_MAX)
         fake_unsignaled[handles[i]] = unsignaled;
   pthread_cond_broadcast(&fake_sync_cond);
   pthread_mutex_unlock(&fake_sync_lock);
}

int
drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle)
{
   (void)fd;
   *handle = fake_next_handle++;
   fake_sync_set(handle, 1, !(flags & DRM_SYNCOBJ_CREATE_SIGNALED));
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
drmSyncobjTimelineSignal(int fd, const uint32_t *handles, uint64_t *points, uint32_t handle_count)
{
   (void)fd;
   (void)handles;
   (void)points;
   (void)handle_count;
   return 0;
}

int
drmSyncobjWait(int fd, uint32_t *handles, unsigned num_handles, int64_t timeout_nsec,
               unsigned flags, uint32_t *first_signaled)
{
   const struct timespec until = {
      .tv_sec = timeout_nsec > 0 ? timeout_nsec / FAKE_NSEC_PER_SEC : 0,
      .tv_nsec = timeout_nsec > 0 ? timeout_nsec % FAKE_NSEC_PER_SEC : 0,
   };
   int e = 0;

   (void)fd;
   pthread_once(&fake_sync_once, fake_sync_init);
   pthread_mutex_lock(&fake_sync_lock);
   for (;;) {
      unsigned n = 0, first = 0;

      for (unsigned i = num_handles; i-- > 0;)
         if (handles[i] >= FAKE_SYNCOBJS_MAX || !fake_unsignaled[handles[i]])
            n++, first = i;
      if (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL ? n == num_handles : n) {
         if (first_signaled)
            *first_signaled = first;
         e = 0;
         break;
      }
      if (e)
         break;
      /* (one more look after the time is up) */
      if (pthread_cond_timedwait(&fake_sync_cond, &fake_sync_lock, &until) == ETIMEDOUT)
         e = -ETIME;
   }
   pthread_mutex_unlock(&fake_sync_lock);
   if (e)
      errno = ETIME;
   return e;
}

/* (point 0 of a binary syncobj: Mesa's wait for a semaphore's signal to be submitted) */
int
drmSyncobjTimelineWait(int fd, uint32_t *handles, uint64_t *points, unsigned num_handles,
                       int64_t timeout_nsec, unsigned flags, uint32_t *first_signaled)
{
   bool binary = true;

   for (unsigned i = 0; i < num_handles; i++)
      binary = binary && !points[i];
   if (binary)
      return drmSyncobjWait(fd, handles, num_handles, timeout_nsec, flags, first_signaled);
   if (first_signaled)
      *first_signaled = 0;
   return 0;
}

int
drmSyncobjReset(int fd, const uint32_t *handles, uint32_t handle_count)
{
   (void)fd;
   fake_sync_set(handles, handle_count, true);
   return 0;
}

int
drmSyncobjSignal(int fd, const uint32_t *handles, uint32_t handle_count)
{
   (void)fd;
   fake_sync_set(handles, handle_count, false);
   return 0;
}

int
drmSyncobjQuery(int fd, uint32_t *handles, uint64_t *points, uint32_t handle_count)
{
   (void)fd;
   (void)handles;
   for (uint32_t i = 0; i < handle_count; i++)
      points[i] = FAKE_TIMELINE_DONE;
   return 0;
}

/* ---- jobs ---- */

/* The extension named @name in a command's chain, or NULL. */
static const void *
ext_find(uint64_t first, uint32_t name)
{
   for (const struct drm_powervr_sgx_ext *x = (const void *)(uintptr_t)first; x;
        x = (const void *)(uintptr_t)x->next)
      if (x->name == name)
         return x;
   return NULL;
}

static void
emu_run(void)
{
   sgxemu_run(emu, RUN_BUDGET_INSNS);
   if (sgxemu_last_error(emu)[0])
      emu_note(sgxemu_last_error(emu));
}

/* the words pvrsgx_transfer_job_build() and the microkernel's k_transfer leave in the 3D */
struct emu_3d {
   uint32_t bg_block, bg_depth, render_type, rgn, ipfmisc;
   uint32_t pe_addr, pe_rows, first_tile, last_tile;
};

static void
emu_kick_3d(const struct emu_3d *k)
{
   uint32_t base = k->bg_block & ~(XFER_REQ_BASE_ALIGN - 1);

   sgxemu_write(emu, SGX_CR_BIF_3D_REQ_BASE, base);
   sgxemu_write(emu, SGX544_CR_ISP_BG_OBJECT,
                XFER_BG_OBJECT_MARK_FLAG | (k->bg_block - base) / SGX544_BG_OBJECT_BLOCK_UNIT_BYTES);
   sgxemu_write(emu, SGX544_CR_ISP_BGOBJ, XFER_BG_OBJECT_ON_VAL);
   sgxemu_write(emu, SGX544_CR_ISP_BG_DEPTH, k->bg_depth);
   sgxemu_write(emu, SGX544_CR_3D_RENDER_TYPE, k->render_type);
   sgxemu_write(emu, SGX544_CR_ISP_RGN_BASE, k->rgn);
   sgxemu_write(emu, SGX544_CR_ISP_IPFMISC, k->ipfmisc);
   sgxemu_write(emu, SGX544_CR_PIXEL_EVENT_PDS, k->pe_addr);
   sgxemu_write(emu, SGX544_CR_PIXEL_EVENT_ROWS, k->pe_rows);
   sgxemu_write(emu, SGX544_CR_3D_FIRST_TILE, k->first_tile);
   sgxemu_write(emu, SGX544_CR_3D_LAST_TILE, k->last_tile);
   /* every render has its page of results, cleared, as 0x04c0 would name the last one's */
   memset(fake_mem + EMU_VIS_PA, 0, EMU_VIS_BYTES);
   sgxemu_write(emu, SGX544_CR_VIS_RESULTS_BASE, EMU_VIS_VA);
   /* one array: core 1 walks the empty one (pvrsgx_transfer_sgx544_setup) */
   if (sgxemu_profile_window_bytes(emu_profile) > SGX_MASTER_BANK_OFF)
      sgxemu_write(emu, SGX_MASTER_BANK_OFF + SGX544_CR_RGN_WALK, EMU_PRIV_VA);
   sgxemu_write(emu, SGX544_CR_3D_KICK, SGX544_CR_3D_KICK_START_FLAG);
   emu_run();
   emu_renders++;
}

static void
emu_ta_kicks(const struct drm_powervr_sgx_job *j, const struct drm_powervr_sgx_ext_sgx544_render *r)
{
   const uint8_t *kick = (const uint8_t *)(uintptr_t)j->ta_kicks.array;
   uint32_t w = 0, h = 0, samples = 1;

   for (unsigned i = 0; i < fake_n_rts; i++)
      if (fake_rts[i].handle == j->rt_dataset_handle)
         w = fake_rts[i].width, h = fake_rts[i].height, samples = fake_rts[i].samples;
   if (!w || !h) {
      emu_note("a render with TA kicks and no RT dataset's size: not run");
      return;
   }
   /*
    * what pvrsgx_ta.c sets for a scene: the request base, the region headers, the last tile,
    * the size. The kernel's base is its parameter buffer's; here the region entries' stream
    * offsets are from the client's (sgx544_req_base, as emu_kick_3d's)
    */
   sgxemu_write(emu, SGX_CR_BIF_TA_REQ_BASE, (uint32_t)r->bg_block_addr & ~(XFER_REQ_BASE_ALIGN - 1));
   sgxemu_write(emu, SGX544_CR_TA_RGN, (uint32_t)r->region_headers_addr);
   sgxemu_write(emu, SGX544_CR_TA_LAST_TILE,
                FIELD_PREP(SGX544_TA_LAST_TILE_X_MASK, (w + TILE_PX - 1) / TILE_PX - 1) |
                FIELD_PREP(SGX544_TA_LAST_TILE_Y_MASK, (h + TILE_PX - 1) / TILE_PX - 1));
   sgxemu_write(emu, SGX544_CR_TA_SCREEN,
                FIELD_PREP(SGX544_TA_SCREEN_WIDTH_MASK, w - 1) |
                FIELD_PREP(SGX544_TA_SCREEN_HEIGHT_MASK, h - 1));
   sgxemu_write(emu, SGX544_CR_TA_SAMPLES, samples > 1 ? SAMPLE_POS_4X_RAW : SAMPLE_POS_1X_RAW);
   for (uint32_t i = 0; i < j->ta_kicks.count; i++) {
      const struct drm_powervr_sgx_cmd_ta_kick *k =
         (const void *)(kick + (uint64_t)i * j->ta_kicks.stride);

      sgxemu_write(emu, SGX544_CR_TA_VDM, (uint32_t)k->vdm_base);
      sgxemu_write(emu, SGX544_CR_TA_KICK, SGX544_TA_KICK_RUN_FLAG);
      emu_run();
   }
}

/* The ZLS registers as the kernel writes them (pvrsgx_transfer.c sgx544_zls_setup), or ZLS off. */
#define EMU_ZLS_BASE_MASK 0xfff00000u /* the planes' base: 1 MiB aligned */
#define EMU_MS_SPLIT      2u          /* a 4x target's planes: twice as wide (PVRSGX_SGX544_MS_SPLIT) */
static void
emu_zls(const struct drm_powervr_sgx_job *j, const struct drm_powervr_sgx_cmd_render *c,
        const struct drm_powervr_sgx_ext_sgx544_zls *z)
{
   uint32_t w = 0, samples = 1, base, ctl, depth = (uint32_t)c->depth_addr, sten = (uint32_t)c->stencil_addr;

   for (unsigned i = 0; i < fake_n_rts; i++)
      if (fake_rts[i].handle == j->rt_dataset_handle)
         w = fake_rts[i].width, samples = fake_rts[i].samples;
   if (samples > 1)
      w *= EMU_MS_SPLIT;
   if (!z || !depth || !sten || !w) {
      sgxemu_write(emu, SGX544_CR_ZLS_CTL, 0);
      return;
   }
   base = (depth < sten ? depth : sten) & EMU_ZLS_BASE_MASK;
   ctl = SGX544_ZLS_CTL_FORCE_STORE_FLAG | SGX544_ZLS_CTL_STENCIL_STORE_FLAG |
         SGX544_ZLS_CTL_DEPTH_STORE_FLAG |
         FIELD_PREP(SGX544_ZLS_CTL_STRIDE_MASK, (w + TILE_PX - 1) / TILE_PX - 1);
   if (z->flags & DRM_POWERVR_SGX_EXT_SGX544_ZLS_LOAD_FLAG)
      ctl |= SGX544_ZLS_CTL_FORCE_LOAD_FLAG | SGX544_ZLS_CTL_STENCIL_LOAD_FLAG |
             SGX544_ZLS_CTL_DEPTH_LOAD_FLAG;
   sgxemu_write(emu, SGX_CR_BIF_ZLS_REQ_BASE, base);
   sgxemu_write(emu, SGX544_CR_ZLS_DEPTH_LOAD, depth - base);
   sgxemu_write(emu, SGX544_CR_ZLS_DEPTH_STORE, depth - base);
   sgxemu_write(emu, SGX544_CR_ZLS_STENCIL_LOAD, (sten - base) | SGX544_ZLS_STENCIL_B0_FLAG);
   sgxemu_write(emu, SGX544_CR_ZLS_STENCIL_STORE, (sten - base) | SGX544_ZLS_STENCIL_B0_FLAG);
   sgxemu_write(emu, SGX544_CR_ZLS_CTL, ctl);
}

/*
 * The render's occlusion-query results (pvrsgx_render_vis_init, pvrsgx_render_job_done): the
 * client's buffer checked at submit, and the first EMU_VIS_COUNTERS result words copied to it
 * once the render is done. 0 with none asked for.
 */
static int
emu_vis_check(const struct drm_powervr_sgx_ext_vis_results *v)
{
   if (!v || !v->results_handle)
      return 0;
   if (v->results_handle >= FAKE_BOS_MAX || !fake_bo_size[v->results_handle] ||
       v->results_offset % EMU_VIS_RESULT_BYTES ||
       (uint64_t)v->results_offset + EMU_VIS_RESULT_BYTES > fake_bo_size[v->results_handle])
      return EINVAL;
   return 0;
}

static void
emu_vis_done(const struct drm_powervr_sgx_ext_vis_results *v)
{
   if (v && v->results_handle)
      memcpy(fake_mem + fake_bo_offset[v->results_handle] + v->results_offset,
             fake_mem + EMU_VIS_PA, EMU_VIS_RESULT_BYTES);
}

static int
emu_render(const struct drm_powervr_sgx_job *j)
{
   const struct drm_powervr_sgx_cmd_render *c = (const void *)(uintptr_t)j->cmd;
   const struct drm_powervr_sgx_ext_sgx544_render *r;
   const struct drm_powervr_sgx_ext_vis_results *vis;
   const struct drm_powervr_sgx_ext_sgx544_depth_bias *dbias;
   struct emu_3d k = {0};

   if (!c)
      return EINVAL;
   r = ext_find(c->head.extensions, DRM_POWERVR_SGX_EXT_SGX544_RENDER);
   if (!r) {
      emu_note("a render without DRM_POWERVR_SGX_EXT_SGX544_RENDER: not run");
      return 0;
   }
   vis = ext_find(c->head.extensions, DRM_POWERVR_SGX_EXT_VIS_RESULTS);
   if (emu_vis_check(vis))
      return EINVAL;
   if (j->ta_kicks.count)
      emu_ta_kicks(j, r);
   emu_zls(j, c, ext_find(c->head.extensions, DRM_POWERVR_SGX_EXT_SGX544_ZLS));
   /* as the kernel, every render: its sample positions (pvrsgx_transfer.c, 0x04c8) */
   {
      uint32_t samples = 1;

      for (unsigned i = 0; i < fake_n_rts; i++)
         if (fake_rts[i].handle == j->rt_dataset_handle)
            samples = fake_rts[i].samples;
      sgxemu_write(emu, SGX544_CR_3D_SAMPLE_POS, samples > 1 ? SGX544_SAMPLE_POS_4X_VAL : SGX544_SAMPLE_POS_1X_VAL);
   }
   /* as the kernel, every render: the render's polygon-offset unit (DRM_POWERVR_SGX_EXT_SGX544_DEPTH_BIAS),
    * else its default */
   dbias = ext_find(c->head.extensions, DRM_POWERVR_SGX_EXT_SGX544_DEPTH_BIAS);
   if (dbias && (dbias->unit_log2 < INT8_MIN || dbias->unit_log2 > INT8_MAX))
      return EINVAL;
   sgxemu_write(emu, SGX544_CR_DEPTH_BIAS,
                dbias ? (uint32_t)dbias->unit_log2 & SGX544_DEPTH_BIAS_LOG2_MASK : SGX544_DEPTH_BIAS_OURS);
   k.bg_block = (uint32_t)r->bg_block_addr;
   k.bg_depth = c->bg_depth_f32;
   k.render_type = SGX544_RENDER_TYPE_VAL_REGIONS;
   k.rgn = (uint32_t)r->region_headers_addr;
   k.ipfmisc = XFER_IPFMISC_PASS_VAL_LAST << XFER_IPFMISC_PASS_SHIFT |
               SGX544_IPFMISC_PROCESS_EMPTY_FLAG;
   k.pe_addr = (uint32_t)c->pixel_event_pds_addr;
   k.pe_rows = c->pixel_event_pds_rows;
   emu_kick_3d(&k);
   emu_vis_done(vis);
   return 0;
}

static int
emu_transfer(const struct drm_powervr_sgx_job *j)
{
   const struct drm_powervr_sgx_cmd_transfer *c = (const void *)(uintptr_t)j->cmd;
   const struct drm_powervr_sgx_ext_sgx544_transfer_regions *rg;
   struct emu_3d k = {0};

   if (!c)
      return EINVAL;
   if (ext_find(c->head.extensions, DRM_POWERVR_SGX_EXT_SGX544_TA)) {
      emu_note("a transfer with a TA pass: the TA is not modeled yet, the job draws nothing");
      return 0;
   }
   rg = ext_find(c->head.extensions, DRM_POWERVR_SGX_EXT_SGX544_TRANSFER_REGIONS);
   k.bg_block = (uint32_t)c->bg_block_addr;
   k.bg_depth = c->bg_depth_f32;
   k.pe_addr = (uint32_t)c->pixel_event_pds_addr;
   k.pe_rows = c->pixel_event_pds_rows;
   if (rg) {
      k.render_type = SGX544_RENDER_TYPE_VAL_REGIONS;
      k.rgn = (uint32_t)rg->region_headers_addr;
      k.ipfmisc = XFER_IPFMISC_PASS_VAL_LAST << XFER_IPFMISC_PASS_SHIFT |
                  SGX544_IPFMISC_PROCESS_EMPTY_FLAG;
   } else {
      k.render_type = SGX544_RENDER_TYPE_VAL_TRANSFER;
      k.ipfmisc = SGX544_IPFMISC_PROCESS_EMPTY_FLAG;
      k.first_tile = c->first_tile_x << XFER_TILE_X_SHIFT | c->first_tile_y << XFER_TILE_Y_SHIFT;
      k.last_tile = c->last_tile_x << XFER_TILE_X_SHIFT | c->last_tile_y << XFER_TILE_Y_SHIFT;
   }
   sgxemu_write(emu, SGX544_CR_ZLS_CTL, 0); /* a transfer writes 0x0480 = 0 */
   sgxemu_write(emu, SGX544_CR_3D_SAMPLE_POS, SGX544_SAMPLE_POS_1X_VAL);
   emu_kick_3d(&k);
   return 0;
}

static void
emu_dump(void)
{
   const char *dir = getenv("SGXEMU_DUMP");
   uint32_t va, w, h, pitch;
   char path[DUMP_PATH_BYTES];
   FILE *f;

   if (!dir || !sgxemu_last_store(emu, &va, &w, &h, &pitch))
      return;
   snprintf(path, sizeof(path), "%s/render-%04u.ppm", dir, emu_renders);
   f = fopen(path, "wb");
   if (!f)
      return;
   fprintf(f, "P6\n%u %u\n255\n", w, h);
   for (uint32_t y = 0; y < h; y++)
      for (uint32_t x = 0; x < w; x++) {
         uint32_t v = 0;
         uint8_t rgb[3];

         sgxemu_gpu_read(emu, va + (y * pitch + x) * 4, &v, sizeof(v));
         rgb[0] = (uint8_t)(v >> DUMP_SHIFT_R & DUMP_CHANNEL_MASK);
         rgb[1] = (uint8_t)(v >> DUMP_SHIFT_G & DUMP_CHANNEL_MASK);
         rgb[2] = (uint8_t)(v >> DUMP_SHIFT_B & DUMP_CHANNEL_MASK);
         fwrite(rgb, 1, sizeof(rgb), f);
      }
   fclose(f);
}

static int
emu_submit(const struct drm_powervr_sgx_ioctl_submit_jobs_args *a)
{
   for (uint32_t i = 0; i < a->jobs.count; i++) {
      const struct drm_powervr_sgx_job *j =
         (const void *)(uintptr_t)(a->jobs.array + (uint64_t)i * a->jobs.stride);
      const uint64_t pd = j->context_handle < FAKE_BOS_MAX ? emu_vm_pd(emu_ctx_vm[j->context_handle]) : 0;
      int e = 0;

      if (j->type != DRM_POWERVR_SGX_JOB_TYPE_NULL) {
         if (!pd)
            return EINVAL;
         sgxemu_write(emu, SGX_CR_BIF_DIR_LIST_BASE0, (uint32_t)pd);
      }
      switch (j->type) {
      case DRM_POWERVR_SGX_JOB_TYPE_RENDER:
         e = emu_render(j);
         break;
      case DRM_POWERVR_SGX_JOB_TYPE_TRANSFER:
         e = emu_transfer(j);
         break;
      case DRM_POWERVR_SGX_JOB_TYPE_NULL:
         break;
      default:
         e = EINVAL;
      }
      if (e)
         return e;
      if (j->type != DRM_POWERVR_SGX_JOB_TYPE_NULL)
         emu_dump();
   }
   return 0;
}

static int
emu_bind(const struct drm_powervr_sgx_ioctl_vm_bind_args *a)
{
   const uint64_t pd = emu_vm_pd(a->vm_context_handle);

   if (!pd)
      return EINVAL;
   for (uint32_t i = 0; i < a->ops.count; i++) {
      const struct drm_powervr_sgx_vm_bind_op *op =
         (const void *)(uintptr_t)(a->ops.array + (uint64_t)i * a->ops.stride);
      bool map = op->op == DRM_POWERVR_SGX_VM_BIND_OP_MAP;

      if (map && (op->handle >= FAKE_BOS_MAX || op->bo_offset + op->size > fake_bo_size[op->handle]))
         return EINVAL;
      for (uint64_t off = 0; off < op->size; off += FAKE_PAGE_BYTES)
         emu_map_page(pd, (uint32_t)(op->device_addr + off),
                      map ? fake_bo_offset[op->handle] + op->bo_offset + off : 0, map);
   }
   return 0;
}

static int
fake_query(struct drm_powervr_sgx_ioctl_dev_query_args *q)
{
   void *out = (void *)(uintptr_t)q->pointer;

   switch (q->type) {
   case DRM_POWERVR_SGX_DEV_QUERY_GPU_INFO_GET:
      *(struct drm_powervr_sgx_dev_query_gpu_info *)out = (struct drm_powervr_sgx_dev_query_gpu_info){
         .core_id = sgxemu_read(emu, SGX544_CR_CORE_ID),
         .core_revision = sgxemu_read(emu, SGX544_CR_CORE_REVISION),
         .fw_interface_version = DRM_POWERVR_SGX_FW_IF_V1,
      };
      return 0;
   case DRM_POWERVR_SGX_DEV_QUERY_LIMITS_GET:
      *(struct drm_powervr_sgx_dev_query_limits *)out = (struct drm_powervr_sgx_dev_query_limits){
         .rt_max_width = FAKE_RT_MAX,
         .rt_max_height = FAKE_RT_MAX,
         .rt_max_samples = getenv(FAKE_RT_SAMPLES_ENV) && atoi(getenv(FAKE_RT_SAMPLES_ENV)) == FAKE_RT_SAMPLES_4X
                              ? FAKE_RT_SAMPLES_4X
                              : 1,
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
      *(struct drm_powervr_sgx_dev_query_commands *)out = (struct drm_powervr_sgx_dev_query_commands){
         .job_types = 1u << DRM_POWERVR_SGX_JOB_TYPE_RENDER | 1u << DRM_POWERVR_SGX_JOB_TYPE_TRANSFER,
         .render_exts = 1ull << DRM_POWERVR_SGX_EXT_SGX544_RENDER |
                        1ull << DRM_POWERVR_SGX_EXT_VIS_RESULTS |
                        1ull << DRM_POWERVR_SGX_EXT_SGX544_ZLS |
                        1ull << DRM_POWERVR_SGX_EXT_SGX544_DEPTH_BIAS |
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
   uint64_t size = (a->size + FAKE_PAGE_BYTES - 1) & ~(uint64_t)(FAKE_PAGE_BYTES - 1);

   if (h >= FAKE_BOS_MAX || fake_next_offset + size > EMU_PHYS_BYTES)
      return ENOMEM;
   fake_bo_offset[h] = fake_next_offset;
   fake_bo_size[h] = a->size;
   fake_next_offset += size;
   a->handle = h;
   return 0;
}

/* With SGXEMU_DUMP, each USSE upload as DIR/code-PID-NNNN.raw (sgx2-disasm reads it) */
static void
emu_dump_code(const struct drm_powervr_sgx_ioctl_upload_code_args *a)
{
   static unsigned int n;
   const char *dir = getenv("SGXEMU_DUMP");
   char path[DUMP_PATH_BYTES];
   FILE *f;

   if (!dir)
      return;
   snprintf(path, sizeof(path), "%s/code-%d-%04u.raw", dir, (int)getpid(), n++);
   f = fopen(path, "wb");
   if (!f)
      return;
   fwrite((const void *)(uintptr_t)a->pointer, 1, a->size, f);
   fclose(f);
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
      return emu_vm_create(&((struct drm_powervr_sgx_ioctl_create_vm_context_args *)arg)->handle);
   case DRM_IOCTL_POWERVR_SGX_CREATE_CONTEXT: {
      struct drm_powervr_sgx_ioctl_create_context_args *a = arg;

      a->handle = fake_next_handle++;
      if (a->handle >= FAKE_BOS_MAX)
         return ENOMEM;
      emu_ctx_vm[a->handle] = a->vm_context_handle;
      return 0;
   }
   case DRM_IOCTL_POWERVR_SGX_CREATE_RT_DATASET: {
      struct drm_powervr_sgx_ioctl_create_rt_dataset_args *a = arg;

      a->handle = fake_next_handle++;
      if (fake_n_rts < FAKE_RTS_MAX) {
         fake_rts[fake_n_rts].handle = a->handle;
         fake_rts[fake_n_rts].width = a->width;
         fake_rts[fake_n_rts].height = a->height;
         fake_rts[fake_n_rts].samples = a->samples;
         fake_n_rts++;
      }
      return 0;
   }
   case DRM_IOCTL_POWERVR_SGX_GET_CONTEXT_STATE: {
      struct drm_powervr_sgx_ioctl_get_context_state_args *a = arg;

      a->state = 0;
      a->reset_count = 0;
      return 0;
   }
   case DRM_IOCTL_POWERVR_SGX_UPLOAD_CODE: {
      struct drm_powervr_sgx_ioctl_upload_code_args *a = arg;

      if (a->handle >= FAKE_BOS_MAX || a->offset + a->size > fake_bo_size[a->handle])
         return EINVAL;
      memcpy(fake_mem + fake_bo_offset[a->handle] + a->offset, (const void *)(uintptr_t)a->pointer,
             a->size);
      emu_dump_code(a);
      a->bad_offset = UINT64_MAX;
      return 0;
   }
   case DRM_IOCTL_POWERVR_SGX_VM_BIND:
      return emu_bind(arg);
   case DRM_IOCTL_POWERVR_SGX_SUBMIT_JOBS:
      return emu_submit(arg);
   case DRM_IOCTL_POWERVR_SGX_DESTROY_VM_CONTEXT:
      emu_vm_destroy(((struct drm_powervr_sgx_ioctl_destroy_vm_context_args *)arg)->handle);
      return 0;
   case DRM_IOCTL_POWERVR_SGX_DESTROY_CONTEXT:
   case DRM_IOCTL_POWERVR_SGX_DESTROY_RT_DATASET:
      return 0;
   default:
      fprintf(stderr, "fakegpu-emu: ioctl %#lx\n", request);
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

__attribute__((destructor)) static void
fake_close(void)
{
   struct sgxemu_stats s;

   if (!emu)
      return;
   sgxemu_get_stats(emu, &s);
   if (!emu_quiet)
      fprintf(stderr,
              "fakegpu-emu: %llu renders, %llu tiles, %llu pixel tasks, %llu instructions, "
              "%llu faults, %llu stalled tasks; TA: %llu kicks, %llu tasks, %llu triangles\n",
              (unsigned long long)s.renders, (unsigned long long)s.tiles,
              (unsigned long long)s.pixel_tasks, (unsigned long long)s.insns,
              (unsigned long long)s.mmu_faults, (unsigned long long)s.stalled_tasks,
              (unsigned long long)s.ta_kicks, (unsigned long long)s.vertex_tasks,
              (unsigned long long)s.ta_triangles);
   sgxemu_destroy(emu);
   emu = NULL;
}
