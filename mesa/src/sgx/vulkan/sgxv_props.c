/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * The physical device's properties and features, from the core description
 * (sgx_core.h), the kernel's report (sgxws_device_info) and the core's path
 * in this driver (sgxv_path). A limit is what the core has *and* this driver
 * runs today: a descriptor type or a stage the driver doesn't run yet is
 * reported as 0, not as the hardware's number, so an application never
 * relies on something that isn't there. docs/porting/vulkan-sgx544.md lists
 * what each becomes.
 */

#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <vulkan/vulkan_core.h>

#include "util/macros.h"
#include "vk_physical_device_features.h"
#include "vk_physical_device_properties.h"
#include "vk_util.h"

#include "sgxv_private.h"

/* the DMAs an attribute takes at most: one, and the defaults' for fewer than
 * four components */
#define SGXV_ATTR_DMAS_MAX 2u
/* two queue priorities, low and high (Vulkan's floor) */
#define SGXV_QUEUE_PRIORITIES 2u
/* the floors the driver reports where nothing is measured (Vulkan's minimums) */
#define SGXV_SUBPIXEL_BITS            4u
#define SGXV_SUBTEXEL_BITS            4u
#define SGXV_MIPMAP_BITS              4u
#define SGXV_VIEWPORT_SUBPIXEL_BITS   0u
#define SGXV_MEMORY_ALLOCATIONS_MAX   4096u
#define SGXV_SAMPLER_ALLOCATIONS_MAX  4000u
#define SGXV_BUFFER_GRANULARITY_BYTES 4096u
#define SGXV_MAP_ALIGN_BYTES          4096u
#define SGXV_ATOM_BYTES               64u
#define SGXV_TEXEL_OFFSET_ALIGN       16u
#define SGXV_UBO_OFFSET_ALIGN         16u
#define SGXV_SSBO_OFFSET_ALIGN        16u
#define SGXV_COPY_OFFSET_ALIGN        4u
#define SGXV_COPY_PITCH_ALIGN         4u
/* the attribute offset and binding stride the vertex DMA multiplies by: 16 bits
 */
#define SGXV_VERTEX_STRIDE_MAX 0xffffu
/* a draw's vertices and indices: the VDM's 16-bit index (sgxws.h) */
#define SGXV_DRAW_INDEX_MAX  SGXWS_MAX_INDICES
#define SGXV_VEC4_COMPONENTS 4u
/* the viewport bounds: twice the largest target either side, the guard band
 * the hardware clips to (Vulkan's floor) */
#define SGXV_VIEWPORT_BOUNDS_SCALE 2u
/* the device's UUIDs: the driver's build and the core */
#define SGXV_UUID_DRIVER_TAG "sgxv"

void
sgxv_props_fill(const struct sgx_core *core,
                const struct sgxws_device_info *info,
                const struct sgxv_path *path, struct vk_properties *p)
{
   /* the smaller of the kernel's render-target size and the core's (as
    * gallium's screen) */
   const uint32_t rt_w = info && info->rt_max_width
                            ? MIN2(info->rt_max_width, core->rt_max_width)
                            : core->rt_max_width;
   const uint32_t rt_h = info && info->rt_max_height
                            ? MIN2(info->rt_max_height, core->rt_max_height)
                            : core->rt_max_height;
   const uint32_t rt_max = MAX2(rt_w, rt_h);
   /* the vertex attributes a pipeline may fetch: each takes one DMA, or two
    * when it has fewer than four components (the defaults' DMA) */
   const unsigned attrs = MIN2(
      core->vs_inputs, path ? path->vertex_fetches / SGXV_ATTR_DMAS_MAX : 0);

   memset(p, 0, sizeof(*p));
   p->apiVersion = VK_MAKE_API_VERSION(0, 1, 0, VK_HEADER_VERSION);
   p->driverVersion = vk_get_driver_version();
   p->vendorID = info && info->pci_vendor ? info->pci_vendor : SGXV_VENDOR_ID;
   p->deviceID = info && info->pci_device ? info->pci_device : core->id;
   p->deviceType = VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
   snprintf(p->deviceName, sizeof(p->deviceName), "PowerVR %s", core->name);

   /* an image is a color or depth attachment or a sampled one in the same
    * memory (sgxv_image.c): the render-target size bounds it below the core's
    * texture size */
   p->maxImageDimension1D = MIN2(core->max_texture_size, rt_max);
   p->maxImageDimension2D = MIN2(core->max_texture_size, rt_max);
   p->maxImageDimension3D = 0;   /* no 3D images yet */
   p->maxImageDimensionCube = 0; /* no cube images yet */
   p->maxImageArrayLayers = 1;
   p->maxTexelBufferElements = 0;
   /* descriptors: uniform buffers, combined image samplers and push constants
    * (sgxv_descriptor.c), no storage buffers or images yet */
   p->maxUniformBufferRange = SGXV_UBO_RANGE_MAX;
   p->maxStorageBufferRange = 0;
   p->maxPushConstantsSize = SGXV_PUSH_BYTES_MAX;
   p->maxMemoryAllocationCount = SGXV_MEMORY_ALLOCATIONS_MAX;
   p->maxSamplerAllocationCount = SGXV_SAMPLER_ALLOCATIONS_MAX;
   p->bufferImageGranularity = SGXV_BUFFER_GRANULARITY_BYTES;
   p->sparseAddressSpaceSize = 0;
   p->maxBoundDescriptorSets = SGXV_SETS_MAX;
   /* a pipeline's, both stages together (the programs number them all) */
   p->maxPerStageDescriptorSamplers = SGXV_TEX_UNITS_MAX;
   p->maxPerStageDescriptorUniformBuffers = SGXV_UBOS_MAX;
   p->maxPerStageDescriptorSampledImages = SGXV_TEX_UNITS_MAX;
   p->maxPerStageResources = SGXV_UBOS_MAX + SGXV_TEX_UNITS_MAX + 1;
   p->maxDescriptorSetSamplers = SGXV_TEX_UNITS_MAX;
   p->maxDescriptorSetUniformBuffers = SGXV_UBOS_MAX;
   p->maxDescriptorSetUniformBuffersDynamic = SGXV_DYNAMIC_BUFFERS_MAX;
   p->maxDescriptorSetSampledImages = SGXV_TEX_UNITS_MAX;

   p->maxVertexInputAttributes = attrs;
   p->maxVertexInputBindings = attrs;
   p->maxVertexInputAttributeOffset = SGXV_VERTEX_STRIDE_MAX;
   p->maxVertexInputBindingStride = SGXV_VERTEX_STRIDE_MAX;
   /* the coordinate sets a pixel task iterates, four components each */
   p->maxVertexOutputComponents = core->fs_inputs * SGXV_VEC4_COMPONENTS;
   p->maxFragmentInputComponents = core->fs_inputs * SGXV_VEC4_COMPONENTS;
   /* one 32-bit output per pixel (docs/porting/vulkan-sgx544.md, blocker 3) */
   p->maxFragmentOutputAttachments = 1;
   p->maxFragmentDualSrcAttachments = 0;
   p->maxFragmentCombinedOutputResources = 1;
   /* no compute unit (blocker 1), no geometry or tessellation (blocker 2) */

   p->subPixelPrecisionBits = SGXV_SUBPIXEL_BITS;
   p->subTexelPrecisionBits = SGXV_SUBTEXEL_BITS;
   p->mipmapPrecisionBits = SGXV_MIPMAP_BITS;
   p->maxDrawIndexedIndexValue = SGXV_DRAW_INDEX_MAX;
   p->maxDrawIndirectCount = 0;
   p->maxSamplerLodBias = 0.0f;
   p->maxSamplerAnisotropy = 1.0f;
   p->maxViewports = 1;
   p->maxViewportDimensions[0] = rt_w;
   p->maxViewportDimensions[1] = rt_h;
   p->viewportBoundsRange[0] = -(float)(SGXV_VIEWPORT_BOUNDS_SCALE * rt_max);
   p->viewportBoundsRange[1] = (float)(SGXV_VIEWPORT_BOUNDS_SCALE * rt_max - 1);
   p->viewportSubPixelBits = SGXV_VIEWPORT_SUBPIXEL_BITS;
   p->minMemoryMapAlignment = SGXV_MAP_ALIGN_BYTES;
   p->minTexelBufferOffsetAlignment = SGXV_TEXEL_OFFSET_ALIGN;
   p->minUniformBufferOffsetAlignment = SGXV_UBO_OFFSET_ALIGN;
   p->minStorageBufferOffsetAlignment = SGXV_SSBO_OFFSET_ALIGN;

   p->maxFramebufferWidth = rt_w;
   p->maxFramebufferHeight = rt_h;
   p->maxFramebufferLayers = 1;
   p->framebufferColorSampleCounts = VK_SAMPLE_COUNT_1_BIT;
   p->framebufferDepthSampleCounts = VK_SAMPLE_COUNT_1_BIT;
   p->framebufferStencilSampleCounts = 0;
   p->framebufferNoAttachmentsSampleCounts = 0;
   p->maxColorAttachments = 1;
   p->sampledImageColorSampleCounts = VK_SAMPLE_COUNT_1_BIT;
   p->sampledImageIntegerSampleCounts = 0;
   p->sampledImageDepthSampleCounts = 0;
   p->sampledImageStencilSampleCounts = 0;
   p->storageImageSampleCounts = 0;
   p->maxSampleMaskWords = 1;
   p->timestampComputeAndGraphics = false;
   p->timestampPeriod = 0.0f;
   p->maxClipDistances = 0;
   p->maxCullDistances = 0;
   p->maxCombinedClipAndCullDistances = 0;
   p->discreteQueuePriorities = SGXV_QUEUE_PRIORITIES;
   p->pointSizeRange[0] = 1.0f;
   p->pointSizeRange[1] = (float)core->point_size_max;
   p->lineWidthRange[0] = 1.0f;
   p->lineWidthRange[1] = (float)core->line_width_max;
   p->pointSizeGranularity = 1.0f;
   p->lineWidthGranularity = core->line_width_max > 1 ? 1.0f : 0.0f;
   p->strictLines = false;
   p->standardSampleLocations = false;
   p->optimalBufferCopyOffsetAlignment = SGXV_COPY_OFFSET_ALIGN;
   p->optimalBufferCopyRowPitchAlignment = SGXV_COPY_PITCH_ALIGN;
   p->nonCoherentAtomSize = SGXV_ATOM_BYTES;

   /* sparse: none (docs/porting/vulkan-sgx544.md) */
   p->sparseResidencyStandard2DBlockShape = false;

   /* the UUIDs: this build of the driver, and this core */
   static_assert(VK_UUID_SIZE >= sizeof(SGXV_UUID_DRIVER_TAG), "uuid");
   memcpy(p->driverUUID, SGXV_UUID_DRIVER_TAG, sizeof(SGXV_UUID_DRIVER_TAG));
   memcpy(p->pipelineCacheUUID, SGXV_UUID_DRIVER_TAG,
          sizeof(SGXV_UUID_DRIVER_TAG));
   memcpy(p->deviceUUID, &core->id, sizeof(core->id));
   if (info)
      memcpy(p->deviceUUID + sizeof(core->id), &info->core_revision,
             sizeof(info->core_revision));
}

void
sgxv_features_fill(const struct sgx_core *core, struct vk_features *f)
{
   /* Everything Vulkan 1.0 leaves optional is off, and so is the one feature it
    * requires: robustBufferAccess, since the MMU faults where the spec wants a
    * discarded access (docs/porting/vulkan-sgx544.md, blocker 7). The driver is not
    * conformant. */
   (void)core;
   memset(f, 0, sizeof(*f));
   /* VK_EXT_swapchain_maintenance1: the common WSI's */
   f->swapchainMaintenance1 = true;
}
