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
/* an index of a draw (Vulkan's floor): past the VDM's 16 bits the CPU gathers the vertices
 * (sgxv_draw.c) */
#define SGXV_DRAW_INDEX_MAX  ((1u << 24) - 1u)
/* texel buffers and storage buffers are loads from memory at any index; texel offsets are added to the
 * coordinate in floats: Vulkan's floors */
#define SGXV_TEXEL_BUFFER_MAX       65536u
#define SGXV_STORAGE_BUFFER_MAX     (1u << 27)
#define SGXV_TEXEL_OFFSET_MIN       (-8)
#define SGXV_TEXEL_OFFSET_MAX       7u
/* a gather's offsets: its four reads are the program's (sgxv_tex.c), any offset works; the
 * widest that the CTS's implementation-offset cases ask for */
#define SGXV_GATHER_OFFSET_MIN      (-32)
#define SGXV_GATHER_OFFSET_MAX      31u
#define SGXV_LOD_BIAS_MAX           2.0f
#define SGXV_STAGE_INPUTS           4u
#define SGXV_STAGE_RESOURCES        128u
/* what a set may hold: any number (sgxv_pipeline.c numbers those a pipeline reads); Vulkan's floors */
#define SGXV_SET_SAMPLERS           96u
#define SGXV_SET_UNIFORM_BUFFERS    72u
#define SGXV_SET_STORAGE_BUFFERS    24u
#define SGXV_SET_STORAGE_DYNAMIC    4u
#define SGXV_SET_STORAGE_IMAGES     24u
/* a compute program's workgroups, run by pixels (sgxv_compute.c): Vulkan's floors */
#define SGXV_SHARED_BYTES           16384u
#define SGXV_GROUPS_MAX             65535u
#define SGXV_GROUP_INVOCATIONS      128u
#define SGXV_GROUP_SIZE_Z           64u
#define SGXV_VEC4_COMPONENTS 4u
/* the viewport bounds: twice the largest target either side, the guard band
 * the hardware clips to (Vulkan's floor) */
#define SGXV_VIEWPORT_BOUNDS_SCALE 2u
/* maxPerSetDescriptors and maxMemoryAllocationSize: Vulkan 1.1's floors */
#define SGXV_SET_DESCRIPTORS_MAX 1024u
#define SGXV_MEMORY_ALLOCATION_MAX (1ull << 30)
/* maxCombinedImageSamplerDescriptorCount: a combined image sampler's descriptors (one: no multi-planar formats) */
#define SGXV_COMBINED_SAMPLER_DESCRIPTORS 1u
/* maxMultiviewInstanceIndex: Vulkan's floor */
#define SGXV_MULTIVIEW_INSTANCE_INDEX_MAX ((1u << 27) - 1u)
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
   /* the vertex attributes a pipeline may have (more than the vertex DMAs are gathered into one:
    * sgxv_draw.c) */
   const unsigned attrs = path && path->vertex_fetches ? SGXV_VERTEX_ATTRS_MAX : 0;

   memset(p, 0, sizeof(*p));
   p->apiVersion = SGXV_API_VERSION;
   /* (VK_KHR_maintenance2: a point is clipped by its position, as any primitive's vertex) */
   p->pointClippingBehavior = VK_POINT_CLIPPING_BEHAVIOR_ALL_CLIP_PLANES;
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
   /* (3D: slices in a 2D image, short of Vulkan's floor of 256: sgxv_private.h) */
   p->maxImageDimension3D = SGXV_IMAGE_3D_MAX;
   p->maxImageDimensionCube = MIN2(core->max_texture_size, MIN2(rt_w, rt_h));
   p->maxImageArrayLayers = SGXV_IMAGE_LAYERS_MAX;
   p->maxTexelBufferElements = SGXV_TEXEL_BUFFER_MAX;
   p->maxUniformBufferRange = SGXV_UBO_RANGE_MAX;
   p->maxStorageBufferRange = SGXV_STORAGE_BUFFER_MAX;
   p->maxPushConstantsSize = SGXV_PUSH_BYTES_MAX;
   p->maxMemoryAllocationCount = SGXV_MEMORY_ALLOCATIONS_MAX;
   p->maxSamplerAllocationCount = SGXV_SAMPLER_ALLOCATIONS_MAX;
   p->bufferImageGranularity = SGXV_BUFFER_GRANULARITY_BYTES;
   p->sparseAddressSpaceSize = 0;
   p->maxBoundDescriptorSets = SGXV_SETS_MAX;
   p->maxPushDescriptors = SGXV_PUSH_DESCRIPTORS_MAX;
   /* (those a pipeline reads are numbered over both stages together) */
   p->maxPerStageDescriptorSamplers = SGXV_TEX_UNITS_MAX;
   p->maxPerStageDescriptorUniformBuffers = SGXV_STAGE_UBOS;
   p->maxPerStageDescriptorStorageBuffers = SGXV_STAGE_SSBOS;
   p->maxPerStageDescriptorSampledImages = SGXV_TEX_UNITS_MAX;
   p->maxPerStageDescriptorStorageImages = SGXV_IMAGES_MAX;
   p->maxPerStageDescriptorInputAttachments = SGXV_STAGE_INPUTS;
   p->maxPerStageResources = SGXV_STAGE_RESOURCES;
   p->maxDescriptorSetSamplers = SGXV_SET_SAMPLERS;
   p->maxDescriptorSetUniformBuffers = SGXV_SET_UNIFORM_BUFFERS;
   p->maxDescriptorSetUniformBuffersDynamic = SGXV_DYNAMIC_BUFFERS_MAX - SGXV_SET_STORAGE_DYNAMIC;
   p->maxDescriptorSetStorageBuffers = SGXV_SET_STORAGE_BUFFERS;
   p->maxDescriptorSetStorageBuffersDynamic = SGXV_SET_STORAGE_DYNAMIC;
   p->maxDescriptorSetSampledImages = SGXV_SET_SAMPLERS;
   p->maxDescriptorSetStorageImages = SGXV_SET_STORAGE_IMAGES;
   p->maxDescriptorSetInputAttachments = SGXV_STAGE_INPUTS;

   p->maxVertexInputAttributes = attrs;
   p->maxVertexInputBindings = attrs;
   p->maxVertexInputAttributeOffset = SGXV_VERTEX_STRIDE_MAX;
   p->maxVertexInputBindingStride = SGXV_VERTEX_STRIDE_MAX;
   /* the coordinate sets a pixel task iterates, four components each */
   p->maxVertexOutputComponents = core->fs_inputs * SGXV_VEC4_COMPONENTS;
   p->maxFragmentInputComponents = core->fs_inputs * SGXV_VEC4_COMPONENTS;
   /* one 32-bit output per pixel: a render for each color attachment (SGXV_COLOR_ATTACHMENTS_MAX) */
   p->maxFragmentOutputAttachments = SGXV_COLOR_ATTACHMENTS_MAX;
   /* (the second color is blended by the program: sgxv_lower_color) */
   p->maxFragmentDualSrcAttachments = SGXV_DUAL_SRC_ATTACHMENTS_MAX;
   p->maxFragmentCombinedOutputResources = SGXV_COLOR_ATTACHMENTS_MAX;
   /* no geometry or tessellation (blocker 2) */
   p->maxComputeSharedMemorySize = SGXV_SHARED_BYTES;
   for (unsigned k = 0; k < 3; k++)
      p->maxComputeWorkGroupCount[k] = SGXV_GROUPS_MAX;
   p->maxComputeWorkGroupInvocations = SGXV_GROUP_INVOCATIONS;
   p->maxComputeWorkGroupSize[0] = p->maxComputeWorkGroupSize[1] = SGXV_GROUP_INVOCATIONS;
   p->maxComputeWorkGroupSize[2] = SGXV_GROUP_SIZE_Z;

   p->subPixelPrecisionBits = SGXV_SUBPIXEL_BITS;
   p->subTexelPrecisionBits = SGXV_SUBTEXEL_BITS;
   p->mipmapPrecisionBits = SGXV_MIPMAP_BITS;
   p->maxDrawIndexedIndexValue = SGXV_DRAW_INDEX_MAX;
   p->maxDrawIndirectCount = UINT32_MAX;
   p->maxSamplerLodBias = SGXV_LOD_BIAS_MAX;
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

   p->minTexelOffset = SGXV_TEXEL_OFFSET_MIN;
   p->maxTexelOffset = SGXV_TEXEL_OFFSET_MAX;
   p->minTexelGatherOffset = SGXV_GATHER_OFFSET_MIN;
   p->maxTexelGatherOffset = SGXV_GATHER_OFFSET_MAX;

   p->maxFramebufferWidth = rt_w;
   p->maxFramebufferHeight = rt_h;
   p->maxFramebufferLayers = SGXV_IMAGE_LAYERS_MAX;
   /* (of every color format, sgxv_image_samples: a word format's 4x render is drawn one sample a pixel) */
   const VkSampleCountFlags samples =
      VK_SAMPLE_COUNT_1_BIT | (info->rt_max_samples >= SGXV_SAMPLES ? VK_SAMPLE_COUNT_4_BIT : 0);

   p->framebufferColorSampleCounts = samples;
   p->framebufferDepthSampleCounts = samples;
   p->framebufferStencilSampleCounts = samples;
   p->framebufferNoAttachmentsSampleCounts = samples;
   p->maxColorAttachments = SGXV_COLOR_ATTACHMENTS_MAX;
   p->sampledImageColorSampleCounts = samples;
   p->sampledImageIntegerSampleCounts = samples;
   p->sampledImageDepthSampleCounts = VK_SAMPLE_COUNT_1_BIT;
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

   /* views: a replay of the render each (sgxv_cmd.c "Views"); an instance's index is the draw's own count
    * (Vulkan's floor of 2^27 - 1) */
   p->maxMultiviewViewCount = SGXV_VIEWS_MAX;
   p->maxMultiviewInstanceIndex = SGXV_MULTIVIEW_INSTANCE_INDEX_MAX;

   /* subgroups (Vulkan 1.1's floor): of one invocation, the basic operations, in compute programs
    * (sgxv_pipeline.c lower_subgroup) */
   p->subgroupSize = SGXV_SUBGROUP_SIZE;
   p->subgroupSupportedStages = VK_SHADER_STAGE_COMPUTE_BIT;
   p->subgroupSupportedOperations = VK_SUBGROUP_FEATURE_BASIC_BIT;
   p->subgroupQuadOperationsInAllStages = false;

   /* VK_KHR_maintenance3: a set's descriptors are host memory (sgxv_descriptor.c), and an allocation
    * is pages in the GPU's general heap (about 2.8 GiB of addresses), so Vulkan's floors; a larger one
    * may still fail for want of memory */
   p->maxPerSetDescriptors = SGXV_SET_DESCRIPTORS_MAX;
   p->maxMemoryAllocationSize = SGXV_MEMORY_ALLOCATION_MAX;
   p->protectedNoFault = false;
   /* VK_KHR_depth_stencil_resolve: the CPU's, any mode of each aspect, either aspect alone */
   p->supportedDepthResolveModes = SGXV_DEPTH_RESOLVE_MODES;
   p->supportedStencilResolveModes = SGXV_STENCIL_RESOLVE_MODES;
   p->independentResolveNone = true;
   p->independentResolve = true;

   /* VK_KHR_maintenance5: lines of any width are the ISP's x- or y-major parallelograms (sgx544-a31.md
    * "Wide lines"); a point's size is its program's; the early tests' sample counting not claimed either
    * way, nor a depth view's swizzle to one */
   p->earlyFragmentMultisampleCoverageAfterSampleCounting = false;
   p->earlyFragmentSampleMaskTestBeforeSampleCounting = false;
   p->depthStencilSwizzleOneSupport = false;
   p->polygonModePointSize = true;
   p->nonStrictSinglePixelWideLinesUseParallelogram = true;
   p->nonStrictWideLinesUseParallelogram = true;

   /* VK_KHR_maintenance6: no block-compressed views of several layers, a combined image sampler is one
    * descriptor (no multi-planar sampling), no fragment shading rate */
   p->blockTexelViewCompatibleMultipleLayers = false;
   p->maxCombinedImageSamplerDescriptorCount = SGXV_COMBINED_SAMPLER_DESCRIPTORS;
   p->fragmentShadingRateClampCombinerInputs = false;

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
   /* Most of what Vulkan 1.0 leaves optional is off. The driver is not
    * conformant. */
   memset(f, 0, sizeof(*f));
   /* a line's width in whole pixels, 1 to the core's line_width_max (the SGX544's ISP A b28-31: the
    * winsys's s544_prim_isp), as lineWidthRange says */
   f->wideLines = core->line_width_max > 1;
   /* (the MMU faults past a buffer: the programs keep inside a range, sgxv_pipeline.c lower_buffer, and the
    * replay a draw's vertices, sgxv_draw.c steps_in_buffers) */
   f->robustBufferAccess = true;
   f->hostQueryReset = true;
   /* the options that are the driver's own code */
   f->imageCubeArray = true;
   /* (a gather is the program's own four reads, sgxv_tex.c: any offset, four of them too) */
   f->shaderImageGatherExtended = true;
   /* each color attachment's render has its own epilogue (sgxv_cmd.c "Several color attachments") */
   f->independentBlend = true;
   /* dual-source blends and logic ops: the program's, after its color (sgxv_lower_color), or the
    * epilogue's for a logic op on four unorm bytes */
   f->dualSrcBlend = true;
   f->logicOp = true;
   f->multiDrawIndirect = true;
   f->drawIndirectFirstInstance = true;
   f->shaderUniformBufferArrayDynamicIndexing = true;
   f->shaderSampledImageArrayDynamicIndexing = true;
   f->shaderStorageBufferArrayDynamicIndexing = true;
   f->shaderStorageImageArrayDynamicIndexing = true;
   /* a storage image's format is its view's, known when its program is made (sgxv_compute.c) */
   f->shaderStorageImageExtendedFormats = true;
   f->shaderStorageImageReadWithoutFormat = true;
   f->shaderStorageImageWriteWithoutFormat = true;
   /* narrow values in buffers and push constants on 32 bits, stored by the byte and halfword st
    * (sgxv_narrow.c) */
   f->storageBuffer8BitAccess = true;
   f->uniformAndStorageBuffer8BitAccess = true;
   f->storagePushConstant8 = true;
   f->storageBuffer16BitAccess = true;
   f->uniformAndStorageBuffer16BitAccess = true;
   f->storagePushConstant16 = true;
   /* (16-bit inputs and outputs are 32-bit ones: sgxv_narrow.c sgxv_widen_io) */
   f->storageInputOutput16 = true;
   f->shaderTerminateInvocation = true;
   f->uniformBufferStandardLayout = true;
   f->scalarBlockLayout = true;
   /* stores and atomics from the fragment program: its draw and the render's later ones translucent, so
    * no later triangle hides its pixels (sgxv_cmd.c render_stores), and an atomic under the GPU's lock, the pixels of a 2 x 2 in turn
    * (sgxv_locked_atomic). (Not the vertex program's: which of its task's four instances a vertex is has
    * no input to take turns by) */
   f->fragmentStoresAndAtomics = true;
   /* a sample's MinLod: its level of detail worked out in the program (sgxv_tex.c) */
   f->shaderResourceMinLod = true;
   f->extendedDynamicState = true;
   /* a render of views replayed once a view (sgxv_cmd.c "Views"); no geometry or tessellation programs */
   f->multiview = true;
   f->maintenance5 = true;
   f->maintenance6 = true;
   f->maintenance8 = true;
   f->dynamicRendering = true;
      /* VK_EXT_swapchain_maintenance1: the common WSI's */
   f->swapchainMaintenance1 = true;
}
