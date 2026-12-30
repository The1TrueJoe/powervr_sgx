/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * The formats this driver runs, and what it reports of them. A color
 * attachment is a linear image the PBE stores (TEX.md sections 4 and 11): the
 * program packs B, G, R, A bytes, and PBE format 0 stores them as they are
 * (B8G8R8A8), format 1 as R, G, B, A (R8G8B8A8). A vertex format is one the
 * vertex DMA reads where it is: F32 components. A sampled format is one the
 * texture unit reads (sgx544_tex_format); a depth format is a depth attachment,
 * the ZLS buffer's float32 whatever its bits. Everything else is refused until
 * its path runs.
 */

#include "util/macros.h"
#include "util/u_math.h"
#include "vk_enum_defines.h"
#include "vk_format.h"
#include "vk_util.h"

#include "sgxv_private.h"

/* sgxws_target's PBE and T1 formats (sgx_resource.c's for the same formats) */
#define SGXV_PBE_FORMAT_VAL_BGRA8888 0u
#define SGXV_PBE_FORMAT_VAL_RGBA8888 1u
#define SGXV_T1_FORMAT_VAL_BGRA8888  0x0cu
#define SGXV_T1_FORMAT_VAL_RGBA8888  0x0du
#define SGXV_F32_BYTES               4u
#define SGXV_RGBA8_BYTES             4u
/* a mip chain's bytes over its first level's, at most (4/3, rounded up) */
#define SGXV_MIP_CHAIN_FACTOR 2u

static const struct sgxv_format formats[] = {
   [VK_FORMAT_B8G8R8A8_UNORM] = {.color = true,
                                 .sampled = true,
                                 .pbe_format = SGXV_PBE_FORMAT_VAL_BGRA8888,
                                 .t1_format = SGXV_T1_FORMAT_VAL_BGRA8888,
                                 .cpp = SGXV_RGBA8_BYTES},
   [VK_FORMAT_R8G8B8A8_UNORM] = {.color = true,
                                 .sampled = true,
                                 .pbe_format = SGXV_PBE_FORMAT_VAL_RGBA8888,
                                 .t1_format = SGXV_T1_FORMAT_VAL_RGBA8888,
                                 .cpp = SGXV_RGBA8_BYTES},
   /* sampled only: the shader decodes the texel after the read (exact for a
    * NEAREST filter; a LINEAR one blends the encoded values) */
   [VK_FORMAT_B8G8R8A8_SRGB] = {.sampled = true,
                                .srgb = true,
                                .cpp = SGXV_RGBA8_BYTES},
   [VK_FORMAT_R8G8B8A8_SRGB] = {.sampled = true,
                                .srgb = true,
                                .cpp = SGXV_RGBA8_BYTES},
   /* depth attachments: the render's depth is a float32 whatever the format
    * (sgxws_target.zls_va), so each of them holds at least its precision */
   [VK_FORMAT_D16_UNORM] = {.depth = true, .cpp = SGXV_ZLS_PIXEL_BYTES},
   [VK_FORMAT_X8_D24_UNORM_PACK32] = {.depth = true,
                                      .cpp = SGXV_ZLS_PIXEL_BYTES},
   [VK_FORMAT_D32_SFLOAT] = {.depth = true, .cpp = SGXV_ZLS_PIXEL_BYTES},
   [VK_FORMAT_R32_SFLOAT] = {.vertex_f32s = 1, .cpp = SGXV_F32_BYTES},
   [VK_FORMAT_R32G32_SFLOAT] = {.vertex_f32s = 2, .cpp = 2 * SGXV_F32_BYTES},
   [VK_FORMAT_R32G32B32_SFLOAT] = {.vertex_f32s = 3, .cpp = 3 * SGXV_F32_BYTES},
   [VK_FORMAT_R32G32B32A32_SFLOAT] = {.vertex_f32s = 4,
                                      .cpp = 4 * SGXV_F32_BYTES},
   /* the 32-bit integers, fetched as they are (the programs' native integers; a missing
    * component reads the float defaults' bits, so a w the format lacks is not 1) */
   [VK_FORMAT_R32_UINT] = {.vertex_f32s = 1, .cpp = SGXV_F32_BYTES},
   [VK_FORMAT_R32G32_UINT] = {.vertex_f32s = 2, .cpp = 2 * SGXV_F32_BYTES},
   [VK_FORMAT_R32G32B32_UINT] = {.vertex_f32s = 3, .cpp = 3 * SGXV_F32_BYTES},
   [VK_FORMAT_R32G32B32A32_UINT] = {.vertex_f32s = 4, .cpp = 4 * SGXV_F32_BYTES},
   [VK_FORMAT_R32_SINT] = {.vertex_f32s = 1, .cpp = SGXV_F32_BYTES},
   [VK_FORMAT_R32G32_SINT] = {.vertex_f32s = 2, .cpp = 2 * SGXV_F32_BYTES},
   [VK_FORMAT_R32G32B32_SINT] = {.vertex_f32s = 3, .cpp = 3 * SGXV_F32_BYTES},
   [VK_FORMAT_R32G32B32A32_SINT] = {.vertex_f32s = 4, .cpp = 4 * SGXV_F32_BYTES},
};

const struct sgxv_format *
sgxv_format(VkFormat f)
{
   if ((unsigned)f >= ARRAY_SIZE(formats) || !formats[f].cpp)
      return NULL;
   return &formats[f];
}

static VkFormatFeatureFlags2
image_features(const struct sgxv_format *fmt, bool optimal)
{
   VkFormatFeatureFlags2 f = 0;

   if (!fmt)
      return 0;
   /* rendered into (blended by the pixel program's epilogue), copied to and from a buffer */
   if (fmt->color)
      f |= VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT |
           VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BLEND_BIT |
           VK_FORMAT_FEATURE_2_TRANSFER_SRC_BIT |
           VK_FORMAT_FEATURE_2_TRANSFER_DST_BIT;
   /* (an sRGB format sampled with optimal tiling only: there its texels are kept decoded, sgxv_image
    * srgb_half, and an application that would sample linear rows copies into an optimal image) */
   if (fmt->sampled && (optimal || !fmt->srgb))
      f |= VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT |
           VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
           VK_FORMAT_FEATURE_2_TRANSFER_SRC_BIT |
           VK_FORMAT_FEATURE_2_TRANSFER_DST_BIT;
   /* a depth attachment is the ZLS buffer, never linear */
   if (fmt->depth && optimal)
      f |= VK_FORMAT_FEATURE_2_DEPTH_STENCIL_ATTACHMENT_BIT;
   return f;
}

VKAPI_ATTR void VKAPI_CALL
sgxv_GetPhysicalDeviceFormatProperties2(VkPhysicalDevice physicalDevice,
                                        VkFormat format,
                                        VkFormatProperties2 *props)
{
   const struct sgxv_format *fmt = sgxv_format(format);
   VkFormatFeatureFlags2 linear = image_features(fmt, false);
   VkFormatFeatureFlags2 optimal = image_features(fmt, true);
   VkFormatFeatureFlags2 buffer =
      fmt && fmt->vertex_f32s ? VK_FORMAT_FEATURE_2_VERTEX_BUFFER_BIT : 0;

   props->formatProperties = (VkFormatProperties){
      .linearTilingFeatures = vk_format_features2_to_features(linear),
      .optimalTilingFeatures = vk_format_features2_to_features(optimal),
      .bufferFeatures = vk_format_features2_to_features(buffer),
   };
   vk_foreach_struct (ext, props->pNext) {
      if (ext->sType == VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3) {
         VkFormatProperties3 *p3 = (void *)ext;

         p3->linearTilingFeatures = linear;
         p3->optimalTilingFeatures = optimal;
         p3->bufferFeatures = buffer;
      }
   }
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_GetPhysicalDeviceImageFormatProperties2(
   VkPhysicalDevice physicalDevice,
   const VkPhysicalDeviceImageFormatInfo2 *info,
   VkImageFormatProperties2 *props)
{
   VK_FROM_HANDLE(sgxv_physical_device, pdev, physicalDevice);
   const struct sgxv_format *fmt = sgxv_format(info->format);
   const bool optimal = info->tiling == VK_IMAGE_TILING_OPTIMAL;
   const VkPhysicalDeviceExternalImageFormatInfo *ext_info =
      vk_find_struct_const(info->pNext, PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO);
   const bool external = ext_info && ext_info->handleType;
   VkImageUsageFlags ok_usage = 0;
   uint32_t levels = 1;

   props->imageFormatProperties = (VkImageFormatProperties){0};
   if (fmt && fmt->color)
      ok_usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                  VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                  VK_IMAGE_USAGE_TRANSFER_DST_BIT;
   if (fmt && fmt->sampled)
      ok_usage |= ((optimal || !fmt->srgb) ? VK_IMAGE_USAGE_SAMPLED_BIT : 0) |
                  VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
   if (fmt && fmt->depth && optimal)
      ok_usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
   if (!fmt || !ok_usage || info->type != VK_IMAGE_TYPE_2D ||
       (info->usage & ~ok_usage) ||
       (info->tiling != VK_IMAGE_TILING_OPTIMAL &&
        info->tiling != VK_IMAGE_TILING_LINEAR) ||
       (info->flags & ~VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT))
      return VK_ERROR_FORMAT_NOT_SUPPORTED;
   /* a dma-buf: linear rows (sgxv_image.c), the one layout another device
    * reads */
   if (external &&
       !(ext_info->handleType & sgxv_external_memory_props.compatibleHandleTypes))
      return VK_ERROR_FORMAT_NOT_SUPPORTED;
   /* a mip chain: an image only sampled and copied, twiddled (sgxv_image.c) */
   if (fmt->sampled && optimal && !external &&
       !(info->usage & ~(VK_IMAGE_USAGE_SAMPLED_BIT |
                         VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                         VK_IMAGE_USAGE_TRANSFER_DST_BIT)))
      levels = util_logbase2(MAX2(pdev->info.rt_max_width,
                                  pdev->info.rt_max_height)) + 1;
   props->imageFormatProperties = (VkImageFormatProperties){
      /* the kernel's render-target size */
      .maxExtent = {pdev->info.rt_max_width, pdev->info.rt_max_height, 1},
      .maxMipLevels = levels,
      .maxArrayLayers = 1,
      .sampleCounts = VK_SAMPLE_COUNT_1_BIT,
      .maxResourceSize = (VkDeviceSize)pdev->info.rt_max_width *
                         pdev->info.rt_max_height * fmt->cpp *
                         SGXV_MIP_CHAIN_FACTOR,
   };
   vk_foreach_struct (ext, props->pNext) {
      if (ext->sType == VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES) {
         VkExternalImageFormatProperties *p = (void *)ext;

         p->externalMemoryProperties =
            external ? sgxv_external_memory_props
                     : (VkExternalMemoryProperties){0};
      }
   }
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
sgxv_GetPhysicalDeviceSparseImageFormatProperties2(
   VkPhysicalDevice physicalDevice,
   const VkPhysicalDeviceSparseImageFormatInfo2 *info, uint32_t *count,
   VkSparseImageFormatProperties2 *props)
{
   /* no sparse memory (docs/porting/vulkan-sgx544.md) */
   *count = 0;
}
