/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * The instance, the physical device, the device and its queue, memory,
 * buffers, images and image views.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <xf86drm.h>

#include "util/libsync.h"
#include "util/log.h"
#include "util/os_misc.h"
#include "util/os_time.h"
#include "util/u_debug.h"
#include "util/u_math.h"

#include "vk_alloc.h"
#include "vk_common_entrypoints.h"
#include "vk_drm_syncobj.h"
#include "vk_physical_device_features.h"
#include "vk_physical_device_properties.h"
#include "vk_util.h"
#include "wsi_common_entrypoints.h"

#include "sgxv_private.h"

uint32_t sgxv_debug;

static const struct debug_named_value sgxv_debug_options[] = {
   {"nir", SGXV_DEBUG_NIR, "print the NIR given to the compiler"},
   {"fprint", SGXV_DEBUG_FPRINT,
    "one fprint line per job (the winsys's SGX_DEBUG=fprint)"},
   {"nosubmit", SGXV_DEBUG_NOSUBMIT, "build every frame, never kick it"},
   {"cmd", SGXV_DEBUG_CMD, "print each command a submit replays"},
   {"sync", SGXV_DEBUG_SYNC, "every submit waits for its renders (no frames in flight)"},
   {"frametime", SGXV_DEBUG_FRAMETIME,
    "one line a presented frame: where its host time went, and the winsys's counters"},
   {"hosttime", SGXV_DEBUG_HOSTTIME, "the winsys's host phases (its SGX_DEBUG=hosttime)"},
   {"stamp", SGXV_DEBUG_STAMP,
    "a clear's red is the frame's number (SGXV_STAMP_BASE + n % SGXV_STAMP_MOD), for a scanout grab"},
   {"nodraw", SGXV_DEBUG_NODRAW, "skip every draw: the renders clear and store only"},
   {"nosrgbhalf", SGXV_DEBUG_NO_SRGB_HALF,
    "keep a sampled sRGB image's bytes as they are and decode them in the shader, not as half floats"},
   {"nomrtclear", SGXV_DEBUG_NO_MRT_CLEAR,
    "a clear of several color attachments to one color is a render for each, not one with a PBE emit each"},
   DEBUG_NAMED_VALUE_END,
};

/* the kernel driver this driver runs on */
#define SGXV_KERNEL_DRIVER_NAME "powervr_sgx"
/* the memory a device may use: this share of the system's (a GPU on the system
 * bus) */
#define SGXV_HEAP_SHARE_NUM 1u
#define SGXV_HEAP_SHARE_DEN 2u
/* a buffer's memory: dword-aligned for the vertex DMA, in cache lines */
#define SGXV_BUFFER_ALIGN_BYTES 64u
#define SGXV_BUFFER_SIZE_ALIGN  4u

static const struct vk_instance_extension_table instance_extensions = {
   .KHR_get_physical_device_properties2 = true,
   .KHR_device_group_creation = true,
   .EXT_debug_report = true,
   .EXT_debug_utils = true,
   /* the external memory, semaphore and fence queries (the runtime's for
    * semaphores and fences, from the syncobj type) */
   .KHR_external_memory_capabilities = true,
   .KHR_external_semaphore_capabilities = true,
   .KHR_external_fence_capabilities = true,
   /* presentation: Mesa's common WSI (sgxv_wsi.c) */
   .KHR_surface = true,
   .KHR_get_surface_capabilities2 = true,
   .EXT_surface_maintenance1 = true,
   .KHR_surface_maintenance1 = true,
   .EXT_swapchain_colorspace = true,
   .EXT_headless_surface = true,
#ifdef VK_USE_PLATFORM_WAYLAND_KHR
   .KHR_wayland_surface = true,
#endif
#ifdef VK_USE_PLATFORM_DISPLAY_KHR
   .KHR_display = true,
   .KHR_get_display_properties2 = true,
   .EXT_direct_mode_display = true,
#endif
};

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_EnumerateInstanceVersion(uint32_t *pApiVersion)
{
   *pApiVersion = SGXV_API_VERSION;
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_EnumerateInstanceExtensionProperties(const char *pLayerName,
                                          uint32_t *pPropertyCount,
                                          VkExtensionProperties *pProperties)
{
   if (pLayerName)
      return vk_error(NULL, VK_ERROR_LAYER_NOT_PRESENT);
   return vk_enumerate_instance_extension_properties(
      &instance_extensions, pPropertyCount, pProperties);
}

/* ---- the physical device ---- */

static void
physical_device_destroy(struct vk_physical_device *vk)
{
   struct sgxv_physical_device *pdev =
      container_of(vk, struct sgxv_physical_device, vk);

   sgxv_wsi_finish(pdev);
   vk_physical_device_finish(&pdev->vk);
   if (pdev->ws)
      sgxws_dev_destroy(pdev->ws);
   simple_mtx_destroy(&pdev->ws_lock);
   if (pdev->display_fd >= 0)
      close(pdev->display_fd);
   if (pdev->fd >= 0)
      close(pdev->fd);
   vk_free(&pdev->vk.instance->alloc, pdev);
}

static bool
is_sgx(int fd)
{
   drmVersionPtr v = drmGetVersion(fd);
   bool yes = v && v->name && !strcmp(v->name, SGXV_KERNEL_DRIVER_NAME);

   drmFreeVersion(v);
   return yes;
}

static VkResult
try_create_for_drm(struct vk_instance *vk_instance, struct _drmDevice *drm,
                   struct vk_physical_device **out)
{
   struct sgxv_instance *instance =
      container_of(vk_instance, struct sgxv_instance, vk);
   const char *node;
   struct sgxv_physical_device *pdev;
   struct vk_physical_device_dispatch_table dispatch;
   const struct vk_device_extension_table exts = {
      /* the 1.1 entry points the driver has (the runtime's 1.0 ones call
       * them) */
      .KHR_bind_memory2 = true,
      .KHR_get_memory_requirements2 = true,
      .KHR_dedicated_allocation = true,
      /* the "2" forms the driver has, the 1.0 ones the runtime's over them (sgxv_transfer.c, sgxv_device.c),
       * and VkFormatProperties3 (sgxv_formats.c). (Not VK_KHR_separate_depth_stencil_layouts, though the
       * driver uses no layouts: it needs VK_KHR_create_renderpass2, which needs VK_KHR_multiview.) */
      /* VK_KHR_maintenance1: negative viewport heights (the viewport's scale as it is), trimming a pool
       * (the runtime's), the transfer feature bits; VK_KHR_maintenance2: view usage, input attachment
       * aspects and the read-only depth/stencil layouts, which the driver doesn't read (it keeps no
       * layouts), and point clipping by every plane (the TA's, a point's position) */
      .KHR_maintenance1 = true,
      .KHR_maintenance2 = true,
      /* views: a render replayed for each (sgxv_cmd.c "Views"); render passes 2, the runtime's over
       * dynamic rendering, which needs it */
      .KHR_multiview = true,
      .KHR_create_renderpass2 = true,
      /* a depth/stencil attachment's samples resolved by the CPU at the render's end (sgxv_transfer.c) */
      .KHR_depth_stencil_resolve = true,
      /* rendering without render passes: the driver's renders are the runtime's dynamic ones already, and a
       * suspended render is ended and resumed with its attachments stored and loaded (sgxv_cmd.c) */
      .KHR_dynamic_rendering = true,
      /* (Vulkan 1.1's: one device in the group, the runtime's entry points and sgxv_CmdDispatchBase;
       * any block layout SPIR-V gives, offsets explicit) */
      .KHR_maintenance3 = true,
      .KHR_device_group = true,
      .KHR_relaxed_block_layout = true,
      /* VK_KHR_maintenance6: the "2" binds and pushes (a stage mask in place of a bind point, sgxv_cmd.c),
       * a bind's own result (VkBindMemoryStatus), and no index buffer (its indices read 0) */
      .KHR_maintenance6 = true,
      /* VK_KHR_maintenance5: an index buffer's size, an image's layout from its create info, the "2" usage
       * and pipeline flags (the runtime's), a pipeline's inline shader modules (the runtime's) */
      .KHR_maintenance5 = true,
      /* VK_KHR_maintenance8: copies between depth or stencil and color (the CPU's), a texture offset
       * that isn't constant (the coordinate's add, sgxv_tex.c) */
      .KHR_maintenance8 = true,
      .KHR_copy_commands2 = true,
      .KHR_map_memory2 = true,
      .KHR_format_feature_flags2 = true,
      /* sets the command buffer owns and templates (sgxv_descriptor.c) */
      .KHR_push_descriptor = true,
      .KHR_descriptor_update_template = true,
      /* OpTerminateInvocation: the compiler's discard */
      .KHR_shader_terminate_invocation = true,
      /* buffer blocks laid out as std430 or scalar: the programs load and store at the offsets NIR gives */
      .KHR_uniform_buffer_standard_layout = true,
      .EXT_scalar_block_layout = true,
      /* the state draws take from the runtime's dynamic state (sgxv_cmd.c) */
      .EXT_extended_dynamic_state = true,
      /* dma-bufs (the winsys's import and export) and syncobjs */
      .KHR_external_memory = true,
      .KHR_external_memory_fd = true,
      .EXT_external_memory_dma_buf = true,
      .KHR_external_semaphore = true,
      .KHR_external_semaphore_fd = true,
      .KHR_external_fence = true,
      .KHR_external_fence_fd = true,
      .EXT_host_query_reset = true,
      /* 8- and 16-bit values in buffers and push constants (sgxv_narrow.c); SPIR-V's StorageBuffer class,
       * which they need, is nir_lower_explicit_io's ssbo */
      .KHR_storage_buffer_storage_class = true,
      .KHR_8bit_storage = true,
      .KHR_16bit_storage = true,
      /* presentation (sgxv_wsi.c) */
      .KHR_swapchain = true,
      .KHR_incremental_present = true,
      .EXT_swapchain_maintenance1 = true,
      .KHR_swapchain_maintenance1 = true,
   };
   struct vk_features features;
   struct vk_properties props;
   const struct sgxws_dev_options wsopts = {
      .dry_run = -1,
      .fprint = (sgxv_debug & SGXV_DEBUG_FPRINT) != 0,
      .nosubmit = (sgxv_debug & SGXV_DEBUG_NOSUBMIT) != 0,
      .host_time = (sgxv_debug & SGXV_DEBUG_HOSTTIME) != 0,
   };
   VkResult r;
   int fd;

   if (!(drm->available_nodes & (1 << DRM_NODE_RENDER)))
      return VK_ERROR_INCOMPATIBLE_DRIVER;
   node = drm->nodes[DRM_NODE_RENDER];
   fd = open(node, O_RDWR | O_CLOEXEC);
   if (fd < 0)
      return VK_ERROR_INCOMPATIBLE_DRIVER;
   if (!is_sgx(fd)) {
      close(fd);
      return VK_ERROR_INCOMPATIBLE_DRIVER;
   }
   pdev = vk_zalloc(&instance->vk.alloc, sizeof(*pdev), SGXV_ALLOC_ALIGN_BYTES,
                    VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE);
   if (!pdev) {
      close(fd);
      return vk_error(instance, VK_ERROR_OUT_OF_HOST_MEMORY);
   }
   pdev->fd = fd;
   pdev->display_fd = -1;
   simple_mtx_init(&pdev->ws_lock, mtx_plain);
   snprintf(pdev->path, sizeof(pdev->path), "%s", node);
   pdev->ws = sgxws_dev_create(fd, &wsopts);
   if (!pdev->ws) {
      r = vk_errorf(instance, VK_ERROR_INCOMPATIBLE_DRIVER,
                    "%s: the sgx winsys took no device there", node);
      goto fail;
   }
   pdev->info = *sgxws_dev_info(pdev->ws);
   pdev->core = sgx_core_lookup(pdev->info.core_id, pdev->info.core_revision);
   if (!pdev->core) {
      r = vk_errorf(instance, VK_ERROR_INCOMPATIBLE_DRIVER,
                    "%s: core id %#x revision %#x has no description", node,
                    pdev->info.core_id, pdev->info.core_revision);
      goto fail;
   }
   /* the render-target size: the smaller of the kernel's and the core's
    * (sgxv_props_fill) */
   pdev->info.rt_max_width =
      pdev->info.rt_max_width
         ? MIN2(pdev->info.rt_max_width, pdev->core->rt_max_width)
         : pdev->core->rt_max_width;
   pdev->info.rt_max_height =
      pdev->info.rt_max_height
         ? MIN2(pdev->info.rt_max_height, pdev->core->rt_max_height)
         : pdev->core->rt_max_height;
   pdev->sgx_path = sgxv_path_for(pdev->core);
   if (pdev->sgx_path->not_yet) {
      /* (a known core this driver doesn't draw on yet: said once, then left
       * out) */
      mesa_logw("sgxv: %s (%s): not driven yet: %s", pdev->core->name,
                pdev->sgx_path->name, pdev->sgx_path->not_yet);
      r = VK_ERROR_INCOMPATIBLE_DRIVER;
      goto fail;
   }
   pdev->syncobj_type = vk_drm_syncobj_get_type(fd);
   if (!(pdev->syncobj_type.features & VK_SYNC_FEATURE_CPU_WAIT)) {
      r = vk_errorf(instance, VK_ERROR_INCOMPATIBLE_DRIVER,
                    "%s: no syncobj waits", node);
      goto fail;
   }
   pdev->sync_types[0] = &pdev->syncobj_type;
   pdev->sync_types[1] = NULL;

   sgxv_props_fill(pdev->core, &pdev->info, pdev->sgx_path, &props);
   sgxv_features_fill(pdev->core, &features);
   vk_physical_device_dispatch_table_from_entrypoints(
      &dispatch, &sgxv_physical_device_entrypoints, true);
   vk_physical_device_dispatch_table_from_entrypoints(
      &dispatch, &vk_common_physical_device_entrypoints, false);
   vk_physical_device_dispatch_table_from_entrypoints(
      &dispatch, &wsi_physical_device_entrypoints, false);
   r = vk_physical_device_init(&pdev->vk, &instance->vk, &exts, &features,
                               &props, &dispatch);
   if (r != VK_SUCCESS)
      goto fail;
   pdev->vk.supported_sync_types = pdev->sync_types;
   pdev->display_fd = sgxv_wsi_open_display(&instance->vk);
   r = sgxv_wsi_init(pdev);
   if (r != VK_SUCCESS) {
      vk_physical_device_finish(&pdev->vk);
      goto fail;
   }
   *out = &pdev->vk;
   return VK_SUCCESS;

fail:
   if (pdev->display_fd >= 0)
      close(pdev->display_fd);
   if (pdev->ws)
      sgxws_dev_destroy(pdev->ws);
   simple_mtx_destroy(&pdev->ws_lock);
   close(fd);
   vk_free(&instance->vk.alloc, pdev);
   return r;
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_CreateInstance(const VkInstanceCreateInfo *pCreateInfo,
                    const VkAllocationCallbacks *pAllocator,
                    VkInstance *pInstance)
{
   struct sgxv_instance *instance;
   struct vk_instance_dispatch_table dispatch;
   VkResult r;

   if (!pAllocator)
      pAllocator = vk_default_allocator();
   instance = vk_zalloc(pAllocator, sizeof(*instance), SGXV_ALLOC_ALIGN_BYTES,
                        VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE);
   if (!instance)
      return vk_error(NULL, VK_ERROR_OUT_OF_HOST_MEMORY);
   sgxv_debug = debug_get_flags_option("SGXV_DEBUG", sgxv_debug_options, 0);
   vk_instance_dispatch_table_from_entrypoints(
      &dispatch, &sgxv_instance_entrypoints, true);
   vk_instance_dispatch_table_from_entrypoints(
      &dispatch, &vk_common_instance_entrypoints, false);
   vk_instance_dispatch_table_from_entrypoints(
      &dispatch, &wsi_instance_entrypoints, false);
   r = vk_instance_init(&instance->vk, &instance_extensions, &dispatch,
                        pCreateInfo, pAllocator);
   if (r != VK_SUCCESS) {
      vk_free(pAllocator, instance);
      return r;
   }
   instance->vk.physical_devices.try_create_for_drm = try_create_for_drm;
   instance->vk.physical_devices.destroy = physical_device_destroy;
   *pInstance = sgxv_instance_to_handle(instance);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
sgxv_DestroyInstance(VkInstance _instance,
                     const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(sgxv_instance, instance, _instance);

   if (!instance)
      return;
   vk_instance_finish(&instance->vk);
   vk_free(&instance->vk.alloc, instance);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
sgxv_GetInstanceProcAddr(VkInstance _instance, const char *pName)
{
   VK_FROM_HANDLE(sgxv_instance, instance, _instance);

   return vk_instance_get_proc_addr(instance ? &instance->vk : NULL,
                                    &sgxv_instance_entrypoints, pName);
}

/* the loader's entry points (the ICD interface) */
PUBLIC VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vk_icdGetInstanceProcAddr(VkInstance instance, const char *pName);

PUBLIC VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vk_icdGetInstanceProcAddr(VkInstance instance, const char *pName)
{
   return sgxv_GetInstanceProcAddr(instance, pName);
}

/* (vk_icdGetPhysicalDeviceProcAddr is the runtime's, vk_instance.c) */

/* one graphics queue: the render context's TA and 3D (transfers are graphics
 * work) */
static const VkQueueFamilyProperties queue_family = {
   .queueFlags = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT,
   .queueCount = 1,
   .timestampValidBits = 0,
   .minImageTransferGranularity = {1, 1, 1},
};

VKAPI_ATTR void VKAPI_CALL
sgxv_GetPhysicalDeviceQueueFamilyProperties2(VkPhysicalDevice physicalDevice,
                                             uint32_t *count,
                                             VkQueueFamilyProperties2 *props)
{
   VK_OUTARRAY_MAKE_TYPED(VkQueueFamilyProperties2, out, props, count);

   vk_outarray_append_typed(VkQueueFamilyProperties2, &out, p)
   {
      p->queueFamilyProperties = queue_family;
   }
}

static VkDeviceSize
heap_bytes(void)
{
   uint64_t total = 0;

   if (!os_get_total_physical_memory(&total))
      return 0;
   return total * SGXV_HEAP_SHARE_NUM / SGXV_HEAP_SHARE_DEN;
}

VKAPI_ATTR void VKAPI_CALL
sgxv_GetPhysicalDeviceMemoryProperties2(
   VkPhysicalDevice physicalDevice, VkPhysicalDeviceMemoryProperties2 *props)
{
   /* The GPU shares the system's memory. One heap, and one type: the CPU maps
    * every buffer, its mapping write-combined, and the kernel cleans and
    * invalidates the GPU's caches around each job (docs/porting/vulkan-sgx544.md,
    * "host-coherent types") */
   props->memoryProperties = (VkPhysicalDeviceMemoryProperties){
      .memoryTypeCount = 1,
      .memoryTypes[0] =
         {
            .propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                             VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            .heapIndex = 0,
         },
      .memoryHeapCount = 1,
      .memoryHeaps[0] = {.size = heap_bytes(),
                         .flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT},
   };
}

/* ---- the device and its queue ---- */

struct sgxws_rt *
sgxv_queue_rt(struct sgxv_queue *q, uint32_t w, uint32_t h, uint32_t samples)
{
   for (unsigned k = 0; k < q->n_rts; k++)
      if (q->rts[k].w == w && q->rts[k].h == h && q->rts[k].samples == samples)
         return q->rts[k].rt;
   /* a size more than the cache holds: the oldest goes, once the renders in flight are done */
   if (q->n_rts == SGXV_RTS_MAX) {
      sgxws_wait_idle(q->ctx, SGXV_RENDER_WAIT_MS);
      sgxws_rt_destroy(q->ctx, q->rts[0].rt);
      memmove(&q->rts[0], &q->rts[1], (SGXV_RTS_MAX - 1) * sizeof(q->rts[0]));
      q->n_rts--;
   }
   struct sgxws_rt *rt = sgxws_rt_create_samples(q->ctx, w, h, samples);

   if (rt)
      q->rts[q->n_rts++] = (struct sgxv_rt){w, h, samples, rt};
   return rt;
}

/*
 * A submit's order and its signals. The waits become dependencies of the
 * submit's first kick in the kernel (sgxws_ctx_wait_fence), so the CPU goes on
 * to the replay and the GPU's queue keeps its TA beside the 3D before it; a CPU
 * command in the replay, or a submit that kicks nothing, waits for them on the
 * CPU first. A wait that is no syncobj with a fence (an acquired image's
 * semaphore, signaled already) is waited for on the CPU, as with
 * SGXV_DEBUG=sync. Then every command buffer is replayed: its renders are
 * kicked and not waited for (SGXV_DEBUG=sync: each is), a CPU command waiting
 * for the renders before it (sgxv_cmd.c). The signals then follow the queue's
 * last kick: each fence or semaphore gets the kick's point of the winsys's
 * timeline syncobj, so a wait on it is a wait for the GPU, and up to the
 * winsys's slots of frames are in flight. A submit with no command buffers (a
 * present's) waits for nothing on the CPU: its signals get the merge of its
 * waits' fences and the last kick's. Anything that can't be followed that way
 * (no kick outstanding, a sync that is no syncobj) is waited for and signaled
 * on the CPU, as before.
 */
static inline uint64_t
now_ns(void)
{
   return os_time_get_nano();
}

/* the queue's last kick as a sync file (-1: none outstanding, or no syncobjs) */
static int
last_kick_sync_file(struct sgxv_queue *q, int fd)
{
   uint32_t timeline;
   uint64_t point;
   int sf = -1;

   if (sgxws_seq_syncobj(q->ctx, sgxws_next_seq(q->ctx) - 1, &timeline, &point))
      return -1;
   if (!q->tmp_syncobj && drmSyncobjCreate(fd, 0, &q->tmp_syncobj))
      return -1;
   if (drmSyncobjTransfer(fd, q->tmp_syncobj, 0, timeline, point, 0) ||
       drmSyncobjExportSyncFile(fd, q->tmp_syncobj, &sf))
      return -1;
   return sf;
}

/* signal follows the sync file sf (consumed by none: the caller closes it) */
static bool
signal_from_sync_file(struct sgxv_queue *q, int fd, const struct vk_sync_signal *s, int sf)
{
   struct vk_drm_syncobj *so = vk_sync_as_drm_syncobj(s->sync);

   if (!so)
      return false;
   if (!(s->sync->flags & VK_SYNC_IS_TIMELINE))
      return !drmSyncobjImportSyncFile(fd, so->syncobj, sf);
   if (!q->tmp_syncobj && drmSyncobjCreate(fd, 0, &q->tmp_syncobj))
      return false;
   return !drmSyncobjImportSyncFile(fd, q->tmp_syncobj, sf) &&
          !drmSyncobjTransfer(fd, so->syncobj, s->signal_value, q->tmp_syncobj, 0, 0);
}

/* a wait's fence as a sync file (-1: no syncobj, or no fence yet: the caller
 * waits on the CPU) */
static int
wait_sync_file(struct sgxv_queue *q, int fd, const struct vk_sync_wait *w)
{
   struct vk_drm_syncobj *so = vk_sync_as_drm_syncobj(w->sync);
   int sf = -1;

   if (!so)
      return -1;
   if (!(w->sync->flags & VK_SYNC_IS_TIMELINE))
      return drmSyncobjExportSyncFile(fd, so->syncobj, &sf) ? -1 : sf;
   if (!q->tmp_syncobj && drmSyncobjCreate(fd, 0, &q->tmp_syncobj))
      return -1;
   if (drmSyncobjTransfer(fd, q->tmp_syncobj, 0, so->syncobj, w->wait_value,
                          0) ||
       drmSyncobjExportSyncFile(fd, q->tmp_syncobj, &sf))
      return -1;
   return sf;
}

/* the submit's waits: as dependencies of the next kick (async), else on the CPU
 */
static VkResult
queue_waits(struct sgxv_queue *q, struct sgxv_device *dev,
            struct vk_queue_submit *submit, bool async)
{
   const int fd = dev->pdev->fd;

   for (uint32_t i = 0; i < submit->wait_count; i++) {
      const struct vk_sync_wait *w = &submit->waits[i];
      int sf = async ? wait_sync_file(q, fd, w) : -1;
      int e = -1;

      if (sf >= 0) {
         simple_mtx_lock(&dev->pdev->ws_lock);
         e = sgxws_ctx_wait_fence(q->ctx, sf);
         simple_mtx_unlock(&dev->pdev->ws_lock);
         close(sf);
         if (!e)
            q->ft.deps++;
      }
      if (e) {
         VkResult r = vk_sync_wait(&dev->vk, w->sync, w->wait_value,
                                   VK_SYNC_WAIT_COMPLETE, UINT64_MAX);

         if (r != VK_SUCCESS)
            return r;
      }
   }
   return VK_SUCCESS;
}

/* a submit with no command buffers: its signals follow its waits and the last kick, nothing
 * waited for on the CPU; false when that can't be done (the caller waits instead) */
static bool
submit_follow(struct sgxv_queue *q, struct sgxv_device *dev, struct vk_queue_submit *submit)
{
   const int fd = dev->pdev->fd;
   int sf = last_kick_sync_file(q, fd);
   bool ok = true;

   for (uint32_t i = 0; i < submit->wait_count && ok; i++) {
      const struct vk_sync_wait *w = &submit->waits[i];
      int wf = -1;

      if ((w->sync->flags & VK_SYNC_IS_TIMELINE) ||
          vk_sync_export_sync_file(&dev->vk, w->sync, &wf) != VK_SUCCESS) {
         ok = false;
         break;
      }
      if (sf < 0) {
         sf = wf;
      } else {
         ok = !sync_accumulate("sgxv", &sf, wf);
         close(wf);
      }
   }
   if (ok && sf < 0)
      ok = false; /* nothing to follow: the CPU signals */
   for (uint32_t i = 0; i < submit->signal_count && ok; i++)
      ok = signal_from_sync_file(q, fd, &submit->signals[i], sf);
   if (sf >= 0)
      close(sf);
   return ok;
}

/* the signals follow the last kick; false when there is none outstanding or a sync isn't a
 * syncobj (the caller waits and signals on the CPU) */
static bool
signal_follow(struct sgxv_queue *q, struct sgxv_device *dev, struct vk_queue_submit *submit)
{
   uint32_t timeline;
   uint64_t point;

   if (!submit->signal_count ||
       sgxws_seq_syncobj(q->ctx, sgxws_next_seq(q->ctx) - 1, &timeline, &point))
      return false;
   for (uint32_t i = 0; i < submit->signal_count; i++)
      if (!vk_sync_as_drm_syncobj(submit->signals[i].sync))
         return false;
   for (uint32_t i = 0; i < submit->signal_count; i++) {
      const struct vk_sync_signal *s = &submit->signals[i];
      const bool tl = (s->sync->flags & VK_SYNC_IS_TIMELINE) != 0;

      if (drmSyncobjTransfer(dev->pdev->fd, vk_sync_as_drm_syncobj(s->sync)->syncobj,
                             tl ? s->signal_value : 0, timeline, point, 0))
         return false;
   }
   return true;
}

static VkResult
queue_submit(struct vk_queue *vk, struct vk_queue_submit *submit)
{
   struct sgxv_queue *q = container_of(vk, struct sgxv_queue, vk);
   struct sgxv_device *dev =
      container_of(vk->base.device, struct sgxv_device, vk);
   const bool async = !(sgxv_debug & SGXV_DEBUG_SYNC);
   const uint64_t t0 = now_ns();
   uint64_t t1;
   VkResult r = VK_SUCCESS;
   bool followed = false;

   if (async && !submit->command_buffer_count && submit->signal_count) {
      simple_mtx_lock(&dev->pdev->ws_lock);
      followed = submit_follow(q, dev, submit);
      simple_mtx_unlock(&dev->pdev->ws_lock);
      if (followed) {
         q->ft.submit_ns += now_ns() - t0;
         return VK_SUCCESS;
      }
   }
   if (submit->wait_count) {
      r = queue_waits(q, dev, submit, async);
      if (r != VK_SUCCESS)
         return r;
   }
   t1 = now_ns();
   q->ft.wait_ns += t1 - t0;
   simple_mtx_lock(&dev->pdev->ws_lock);
   for (uint32_t i = 0; i < submit->command_buffer_count && r == VK_SUCCESS;
        i++)
      r = sgxv_cmd_buffer_replay(q, container_of(submit->command_buffers[i],
                                                 struct sgxv_cmd_buffer, vk));
   if (r == VK_SUCCESS)
      r = sgxv_stores_flush(q);
   /* waits no kick took (nothing to kick): on the CPU, before the signals */
   if (r == VK_SUCCESS && sgxws_ctx_fence_wait(q->ctx))
      r = VK_ERROR_DEVICE_LOST;
   if (r == VK_SUCCESS && async)
      followed = signal_follow(q, dev, submit);
   if (r == VK_SUCCESS && !followed && submit->signal_count)
      r = sgxws_wait_idle(q->ctx, SGXV_RENDER_WAIT_MS) ? VK_ERROR_DEVICE_LOST : VK_SUCCESS;
   /* (a replay that failed part way leaves a frame that is never kicked: the code freed after it
    * would wait for it for good) */
   if (r != VK_SUCCESS)
      sgxws_drop_frame(q->ctx);
   simple_mtx_unlock(&dev->pdev->ws_lock);
   q->ft.replay_ns += now_ns() - t1;
   q->ft.submits++;
   if (r != VK_SUCCESS)
      return vk_device_set_lost(&dev->vk, "a submit's replay failed: %s",
                                vk_Result_to_str(r));
   for (uint32_t i = 0; i < submit->signal_count && !followed; i++) {
      r = vk_sync_signal(&dev->vk, submit->signals[i].sync,
                         submit->signals[i].signal_value);
      if (r != VK_SUCCESS)
         return r;
   }
   q->ft.submit_ns += now_ns() - t0;
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_CreateDevice(VkPhysicalDevice physicalDevice,
                  const VkDeviceCreateInfo *pCreateInfo,
                  const VkAllocationCallbacks *pAllocator, VkDevice *pDevice)
{
   VK_FROM_HANDLE(sgxv_physical_device, pdev, physicalDevice);
   struct vk_device_dispatch_table dispatch;
   struct sgxv_device *dev;
   VkResult r;

   dev = vk_zalloc2(&pdev->vk.instance->alloc, pAllocator, sizeof(*dev),
                    SGXV_ALLOC_ALIGN_BYTES, VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (!dev)
      return vk_error(pdev, VK_ERROR_OUT_OF_HOST_MEMORY);
   vk_device_dispatch_table_from_entrypoints(&dispatch,
                                             &sgxv_device_entrypoints, true);
   vk_device_dispatch_table_from_entrypoints(&dispatch,
                                             &wsi_device_entrypoints, false);
   vk_device_dispatch_table_from_entrypoints(
      &dispatch, &vk_common_device_entrypoints, false);
   r = vk_device_init(&dev->vk, &pdev->vk, &dispatch, pCreateInfo, pAllocator);
   if (r != VK_SUCCESS) {
      vk_free(&dev->vk.alloc, dev);
      return r;
   }
   dev->pdev = pdev;
   dev->vk.command_buffer_ops = &sgxv_cmd_buffer_ops;
   vk_device_set_drm_fd(&dev->vk, pdev->fd);
   /* (submits are the caller's until there is an event: sgxv_query.c) */
   vk_device_enable_threaded_submit(&dev->vk);

   /* the one queue (vk_queue_init checks its family and index) */
   for (uint32_t i = 0; i < pCreateInfo->queueCreateInfoCount; i++) {
      const VkDeviceQueueCreateInfo *qi = &pCreateInfo->pQueueCreateInfos[i];

      if (qi->queueCount != 1 || qi->queueFamilyIndex != 0) {
         r = vk_error(dev, VK_ERROR_INITIALIZATION_FAILED);
         goto fail_device;
      }
      r = vk_queue_init(&dev->queue.vk, &dev->vk, qi, 0);
      if (r != VK_SUCCESS)
         goto fail_device;
      dev->queue.vk.driver_submit = queue_submit;
      util_dynarray_init(&dev->queue.query.pending, NULL);
      simple_mtx_lock(&pdev->ws_lock);
      dev->queue.ctx = sgxws_ctx_create(pdev->ws, 0);
      simple_mtx_unlock(&pdev->ws_lock);
      if (!dev->queue.ctx) {
         vk_queue_finish(&dev->queue.vk);
         r = vk_error(dev, VK_ERROR_INITIALIZATION_FAILED);
         goto fail_device;
      }
   }
   /* programs go to the queue's context (no queue: a context of their own) */
   if (!dev->queue.ctx) {
      simple_mtx_lock(&pdev->ws_lock);
      dev->code_ctx = sgxws_ctx_create(pdev->ws, 0);
      simple_mtx_unlock(&pdev->ws_lock);
      if (!dev->code_ctx) {
         r = vk_error(dev, VK_ERROR_INITIALIZATION_FAILED);
         goto fail_device;
      }
   } else {
      dev->code_ctx = dev->queue.ctx;
   }
   /* gl_VertexIndex's table: entry i holds i (a 32-bit integer, the programs' native
    * integers), for the vertex DMA to fetch from a draw's first vertex on (sgxv_cmd.c) */
   simple_mtx_lock(&pdev->ws_lock);
   int e = sgxws_bo_alloc(pdev->ws, &dev->vertex_id, SGXWS_MEM_RENDER_TARGET,
                          SGXV_VERTEX_ID_BYTES, SGXV_IMAGE_ALIGN_BYTES);
   simple_mtx_unlock(&pdev->ws_lock);
   if (e) {
      r = vk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);
      goto fail_ctx;
   }
   for (uint32_t i = 0; i < SGXV_VERTEX_ID_ENTRIES; i++)
      ((uint32_t *)dev->vertex_id.map)[i] = i;
   simple_mtx_init(&dev->meta.lock, mtx_plain);
   *pDevice = sgxv_device_to_handle(dev);
   return VK_SUCCESS;

fail_ctx:
   simple_mtx_lock(&pdev->ws_lock);
   if (dev->queue.ctx) {
      sgxws_ctx_destroy(dev->queue.ctx);
      vk_queue_finish(&dev->queue.vk);
   } else {
      sgxws_ctx_destroy(dev->code_ctx);
   }
   simple_mtx_unlock(&pdev->ws_lock);
fail_device:
   vk_device_finish(&dev->vk);
   vk_free(&dev->vk.alloc, dev);
   return r;
}

/* SGXV_VERTEX_SPILL_SCAN (sgxv_device.vertex_spill_scan): each region of the scratch whose words are not
 * all the guard, its written dwords and slots (S bytes each), on stderr */
static void
vertex_spill_scan_print(const struct sgxv_device *dev)
{
   const uint32_t bytes = sgxv_vertex_spill_bytes(dev) * dev->vertex_spill_scan;
   const uint32_t s = dev->vertex_spill_s ? dev->vertex_spill_s : SGX_VERTEX_SPILL_SLOT_BYTES_MAX;
   const uint32_t region = SGX_SPILL_LOCAL_REGION_SLOTS * s;
   const uint32_t *w = dev->vertex_spill.map;

   fprintf(stderr, "sgxv: vertex spill scan: %u bytes, S %u, %u regions of %u bytes (%u keyed)\n", bytes, s,
           bytes / region, region, sgx_core_spill_local_regions(dev->pdev->core));
   for (uint32_t r = 0; r < bytes / region; r++) {
      uint32_t dwords = 0, slots = 0;

      for (uint32_t k = 0; k < SGX_SPILL_LOCAL_REGION_SLOTS; k++) {
         uint32_t n = 0;

         for (uint32_t d = 0; d < s / sizeof(uint32_t); d++)
            n += w[(r * region + k * s) / sizeof(uint32_t) + d] != SGXV_VERTEX_SPILL_GUARD;
         dwords += n;
         slots += n != 0;
      }
      if (dwords)
         fprintf(stderr, "sgxv: vertex spill scan: region %u: %u dwords in %u slots\n", r, dwords, slots);
   }
   if (!getenv(SGXV_VS_SLOT_PROBE_ENV))
      return;
   /* the slot probe's: each slot written, its ldr value and g registers (SGX_VS_PROBE_SLOT) */
   const uint32_t *pw = w + sgxv_vs_slot_probe_offset(dev) / sizeof(uint32_t);
   const uint32_t dw = SGX_VS_PROBE_SLOT_BYTES / sizeof(uint32_t);

   for (uint32_t r = 0; r < sgx_core_spill_local_regions(dev->pdev->core); r++)
      for (uint32_t k = 0; k < SGX_SPILL_LOCAL_REGION_SLOTS; k++) {
         const uint32_t *v = pw + (r * SGX_SPILL_LOCAL_REGION_SLOTS + k) * dw;

         if (v[0] != SGXV_VERTEX_SPILL_GUARD || v[1] != SGXV_VERTEX_SPILL_GUARD)
            fprintf(stderr, "sgxv: vs slot probe: region %u slot %u: ldr 0x%08x g21 0x%x g22 0x%x g24 0x%x\n",
                    r, k, v[0], v[1], v[2], v[3]);
      }
}

VKAPI_ATTR void VKAPI_CALL
sgxv_DestroyDevice(VkDevice _device, const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(sgxv_device, dev, _device);

   if (!dev)
      return;
   sgxv_meta_finish(dev);
   /* (its thread, if it has one, first: it takes the lock) */
   if (dev->queue.ctx)
      vk_queue_finish(&dev->queue.vk);
   simple_mtx_lock(&dev->pdev->ws_lock);
   if (dev->queue.ctx) {
      sgxws_wait_idle(dev->queue.ctx, SGXV_RENDER_WAIT_MS);
      for (unsigned k = 0; k < dev->queue.n_rts; k++)
         sgxws_rt_destroy(dev->queue.ctx, dev->queue.rts[k].rt);
      if (dev->queue.tmp_syncobj)
         drmSyncobjDestroy(dev->pdev->fd, dev->queue.tmp_syncobj);
      sgxws_ctx_destroy(dev->queue.ctx);
      if (sgxws_bo_valid(&dev->queue.no_color))
         sgxws_bo_free(dev->pdev->ws, &dev->queue.no_color);
      if (sgxws_bo_valid(&dev->queue.mrt_zls))
         sgxws_bo_free(dev->pdev->ws, &dev->queue.mrt_zls);
      util_dynarray_fini(&dev->queue.query.pending);
   } else if (dev->code_ctx) {
      sgxws_ctx_destroy(dev->code_ctx);
   }
   /* (after the renders that read it) */
   sgxws_bo_free(dev->pdev->ws, &dev->vertex_id);
   if (sgxws_bo_valid(&dev->scratch))
      sgxws_bo_free(dev->pdev->ws, &dev->scratch);
   if (sgxws_bo_valid(&dev->vertex_spill)) {
      if (dev->vertex_spill_scan)
         vertex_spill_scan_print(dev);
      sgxws_bo_free(dev->pdev->ws, &dev->vertex_spill);
   }
   if (sgxws_bo_valid(&dev->sink))
      sgxws_bo_free(dev->pdev->ws, &dev->sink);
   if (sgxws_bo_valid(&dev->unwritten))
      sgxws_bo_free(dev->pdev->ws, &dev->unwritten);
   for (unsigned s = 0; s < SGXV_BATCH_INDEX_BITS; s++)
      if (sgxws_bo_valid(&dev->vertex_id_shifted[s]))
         sgxws_bo_free(dev->pdev->ws, &dev->vertex_id_shifted[s]);
   simple_mtx_unlock(&dev->pdev->ws_lock);
   vk_device_finish(&dev->vk);
   vk_free(&dev->vk.alloc, dev);
}

/* (the replay's: the winsys is locked) */
uint32_t
sgxv_vertex_id_shifted(struct sgxv_device *dev, unsigned shift)
{
   struct sgxws_bo *bo = &dev->vertex_id_shifted[shift];
   uint32_t va = 0;

   if (shift >= SGXV_BATCH_INDEX_BITS)
      return 0;
   if (!sgxws_bo_valid(bo) &&
       !sgxws_bo_alloc(dev->pdev->ws, bo, SGXWS_MEM_RENDER_TARGET,
                       SGXV_BATCH_INDICES * sizeof(uint32_t), SGXV_IMAGE_ALIGN_BYTES)) {
      for (uint32_t j = 0; j < SGXV_BATCH_INDICES; j++)
         ((uint32_t *)bo->map)[j] = j >> shift;
   }
   if (sgxws_bo_valid(bo))
      va = bo->va;
   return va;
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_EnumerateDeviceExtensionProperties(VkPhysicalDevice physicalDevice,
                                        const char *pLayerName,
                                        uint32_t *pPropertyCount,
                                        VkExtensionProperties *pProperties)
{
   VK_FROM_HANDLE(sgxv_physical_device, pdev, physicalDevice);

   if (pLayerName)
      return vk_error(pdev, VK_ERROR_LAYER_NOT_PRESENT);
   return vk_common_EnumerateDeviceExtensionProperties(
      physicalDevice, pLayerName, pPropertyCount, pProperties);
}

/* ---- memory ---- */

/* the external memory a dma-buf is (VK_EXT_external_memory_dma_buf; the
 * opaque fd is the same dma-buf) */
#define SGXV_EXTERNAL_MEMORY_TYPES                                            \
   (VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT |                          \
    VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT)

const VkExternalMemoryProperties sgxv_external_memory_props = {
   .externalMemoryFeatures = VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT |
                             VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT,
   .exportFromImportedHandleTypes = SGXV_EXTERNAL_MEMORY_TYPES,
   .compatibleHandleTypes = SGXV_EXTERNAL_MEMORY_TYPES,
};

VKAPI_ATTR void VKAPI_CALL
sgxv_GetPhysicalDeviceExternalBufferProperties(
   VkPhysicalDevice physicalDevice,
   const VkPhysicalDeviceExternalBufferInfo *info,
   VkExternalBufferProperties *props)
{
   if (info->handleType & SGXV_EXTERNAL_MEMORY_TYPES)
      props->externalMemoryProperties = sgxv_external_memory_props;
   else
      props->externalMemoryProperties = (VkExternalMemoryProperties){
         .compatibleHandleTypes = info->handleType,
      };
}

/* a dma-buf's memory: the GPU's view of the buffer it already is */
static VkResult
import_memory(struct sgxv_device *dev, struct sgxv_device_memory *mem,
              const VkImportMemoryFdInfoKHR *fd_info, VkDeviceSize size)
{
   int e;

   if (!(fd_info->handleType & SGXV_EXTERNAL_MEMORY_TYPES))
      return vk_error(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE);
   simple_mtx_lock(&dev->pdev->ws_lock);
   e = sgxws_bo_import(dev->pdev->ws, &mem->bo, fd_info->fd, (uint32_t)size);
   simple_mtx_unlock(&dev->pdev->ws_lock);
   if (e)
      return vk_errorf(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE,
                       "sgxv: a dma-buf's import failed: %d", e);
   /* the buffer keeps its own reference (the winsys's dup) */
   close(fd_info->fd);
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_AllocateMemory(VkDevice _device, const VkMemoryAllocateInfo *pAllocateInfo,
                    const VkAllocationCallbacks *pAllocator,
                    VkDeviceMemory *pMem)
{
   VK_FROM_HANDLE(sgxv_device, dev, _device);
   const VkImportMemoryFdInfoKHR *fd_info =
      vk_find_struct_const(pAllocateInfo->pNext, IMPORT_MEMORY_FD_INFO_KHR);
   const VkMemoryDedicatedAllocateInfo *dedicated = vk_find_struct_const(
      pAllocateInfo->pNext, MEMORY_DEDICATED_ALLOCATE_INFO);
   struct sgxv_device_memory *mem;
   enum sgxws_mem kind = SGXWS_MEM_RENDER_TARGET;
   VkResult r;
   int e;

   /* (the size and its tail and alignment are one uint32) */
   if (pAllocateInfo->allocationSize >
          UINT32_MAX - SGXV_MEM_TAIL_BYTES - SGXV_IMAGE_ALIGN_BYTES ||
       pAllocateInfo->memoryTypeIndex)
      return vk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);
   mem = vk_device_memory_create(&dev->vk, pAllocateInfo, pAllocator,
                                 sizeof(*mem));
   if (!mem)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   if (fd_info && fd_info->handleType) {
      r = import_memory(dev, mem, fd_info, pAllocateInfo->allocationSize);
      if (r != VK_SUCCESS) {
         vk_device_memory_destroy(&dev->vk, pAllocator, &mem->vk);
         return r;
      }
      *pMem = sgxv_device_memory_to_handle(mem);
      return VK_SUCCESS;
   }
   /* a presentable image's: contiguous, for a display without an IOMMU (the
    * GL driver's scanout buffers, sgx_resource.c) */
   if (dedicated && dedicated->image != VK_NULL_HANDLE &&
       sgxv_image_from_handle(dedicated->image)->scanout)
      kind = SGXWS_MEM_SCANOUT;
   /* Every other allocation is a render target's kind of buffer: the GPU reads
    * and writes it, the CPU maps it. Which heap that is follows the core
    * (sgx_frame.c sgxws_bo_alloc: the texture heap on a core that samples only
    * from there). Past its end, the window a uniform buffer's read at a computed
    * offset may reach (SGXV_MEM_TAIL_BYTES) */
   simple_mtx_lock(&dev->pdev->ws_lock);
   e = sgxws_bo_alloc(dev->pdev->ws, &mem->bo, kind,
                      (uint32_t)align64(pAllocateInfo->allocationSize + SGXV_MEM_TAIL_BYTES,
                                        SGXV_IMAGE_ALIGN_BYTES),
                      SGXV_IMAGE_ALIGN_BYTES);
   simple_mtx_unlock(&dev->pdev->ws_lock);
   if (e) {
      vk_device_memory_destroy(&dev->vk, pAllocator, &mem->vk);
      return vk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);
   }
   *pMem = sgxv_device_memory_to_handle(mem);
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_GetMemoryFdKHR(VkDevice _device, const VkMemoryGetFdInfoKHR *info,
                    int *pFd)
{
   VK_FROM_HANDLE(sgxv_device, dev, _device);
   VK_FROM_HANDLE(sgxv_device_memory, mem, info->memory);
   int e;

   if (!(info->handleType & SGXV_EXTERNAL_MEMORY_TYPES))
      return vk_error(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE);
   /* (renders into a buffer exported are ordered through its dma-buf's
    * fences from then on: the winsys's) */
   simple_mtx_lock(&dev->pdev->ws_lock);
   e = sgxws_bo_export(dev->pdev->ws, &mem->bo, pFd);
   simple_mtx_unlock(&dev->pdev->ws_lock);
   if (e)
      return vk_errorf(dev, VK_ERROR_TOO_MANY_OBJECTS,
                       "sgxv: a buffer's export failed: %d", e);
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_GetMemoryFdPropertiesKHR(VkDevice _device,
                              VkExternalMemoryHandleTypeFlagBits handleType,
                              int fd, VkMemoryFdPropertiesKHR *props)
{
   VK_FROM_HANDLE(sgxv_device, dev, _device);

   if (!(handleType & SGXV_EXTERNAL_MEMORY_TYPES))
      return vk_error(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE);
   props->memoryTypeBits = SGXV_MEMORY_TYPE_BITS;
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
sgxv_FreeMemory(VkDevice _device, VkDeviceMemory _mem,
                const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(sgxv_device, dev, _device);
   VK_FROM_HANDLE(sgxv_device_memory, mem, _mem);

   if (!mem)
      return;
   /* (every submit has waited for its renders: nothing reads it now) */
   simple_mtx_lock(&dev->pdev->ws_lock);
   sgxws_bo_free(dev->pdev->ws, &mem->bo);
   simple_mtx_unlock(&dev->pdev->ws_lock);
   vk_device_memory_destroy(&dev->vk, pAllocator, &mem->vk);
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_MapMemory2KHR(VkDevice _device, const VkMemoryMapInfoKHR *info,
                   void **ppData)
{
   VK_FROM_HANDLE(sgxv_device_memory, mem, info->memory);

   if (!mem->bo.map)
      return vk_error(mem, VK_ERROR_MEMORY_MAP_FAILED);
   *ppData = (uint8_t *)mem->bo.map + info->offset;
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_UnmapMemory2KHR(VkDevice _device, const VkMemoryUnmapInfoKHR *info)
{
   /* (the mapping is the buffer's for its life) */
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_FlushMappedMemoryRanges(VkDevice _device, uint32_t count,
                             const VkMappedMemoryRange *ranges)
{
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_InvalidateMappedMemoryRanges(VkDevice _device, uint32_t count,
                                  const VkMappedMemoryRange *ranges)
{
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
sgxv_GetDeviceMemoryCommitment(VkDevice device, VkDeviceMemory memory,
                               VkDeviceSize *bytes)
{
   VK_FROM_HANDLE(sgxv_device_memory, mem, memory);

   *bytes = mem->vk.size;
}

/* ---- buffers ---- */

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_CreateBuffer(VkDevice _device, const VkBufferCreateInfo *pCreateInfo,
                  const VkAllocationCallbacks *pAllocator, VkBuffer *pBuffer)
{
   VK_FROM_HANDLE(sgxv_device, dev, _device);
   struct sgxv_buffer *buf;

   if (pCreateInfo->flags & VK_BUFFER_CREATE_SPARSE_BINDING_BIT)
      return vk_error(dev, VK_ERROR_FEATURE_NOT_PRESENT);
   buf = vk_buffer_create(&dev->vk, pCreateInfo, pAllocator, sizeof(*buf));
   if (!buf)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   *pBuffer = sgxv_buffer_to_handle(buf);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
sgxv_DestroyBuffer(VkDevice _device, VkBuffer _buffer,
                   const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(sgxv_device, dev, _device);
   VK_FROM_HANDLE(sgxv_buffer, buf, _buffer);

   if (buf)
      vk_buffer_destroy(&dev->vk, pAllocator, &buf->vk);
}

VKAPI_ATTR void VKAPI_CALL
sgxv_GetDeviceBufferMemoryRequirements(
   VkDevice _device, const VkDeviceBufferMemoryRequirements *info,
   VkMemoryRequirements2 *reqs)
{
   reqs->memoryRequirements = (VkMemoryRequirements){
      .size = align64(info->pCreateInfo->size, SGXV_BUFFER_SIZE_ALIGN),
      .alignment = SGXV_BUFFER_ALIGN_BYTES,
      .memoryTypeBits = SGXV_MEMORY_TYPE_BITS,
   };
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_BindBufferMemory2(VkDevice _device, uint32_t count,
                       const VkBindBufferMemoryInfo *infos)
{
   for (uint32_t i = 0; i < count; i++) {
      VK_FROM_HANDLE(sgxv_buffer, buf, infos[i].buffer);
      VK_FROM_HANDLE(sgxv_device_memory, mem, infos[i].memory);

      const VkBindMemoryStatus *status = vk_find_struct_const(infos[i].pNext, BIND_MEMORY_STATUS);

      buf->mem = mem;
      buf->offset = infos[i].memoryOffset;
      if (status)
         *status->pResult = VK_SUCCESS;
   }
   return VK_SUCCESS;
}
