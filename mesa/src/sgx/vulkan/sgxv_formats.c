/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * The formats this driver runs, and what it reports of them, worked out from Mesa's descriptions the
 * first time one is asked for (formats_init). A color attachment is linear rows the PBE stores, 32 bits
 * a pixel whatever the format (TEX.md sections 4 and 11): four unorm bytes the epilogue packs and
 * blends (SGXV_COLOR_KIND_BYTES), or a word the program packs (SGXV_COLOR_KIND_WORD); a format of
 * fewer bits is kept in a wider one, which the copies to and from its image convert. A sampled format is
 * one the texture unit reads (sgx544_tex_format); a depth format is a depth attachment, the ZLS
 * buffer's float32 whatever its bits. A pixel has one 32-bit output, so a color of 64 or 128 bits
 * (SGXV_COLOR_KIND_PLANES) keeps each 32-bit word of its texel in a plane of its own, which a render
 * of its own writes as a WORD color (as the GL driver's sgx544_rt_words); its copies gather the
 * words and scatter them. Everything else is refused.
 */

#include "util/format/u_format.h"
#include "util/macros.h"
#include "util/u_call_once.h"
#include "util/u_math.h"
#include "vk_enum_defines.h"
#include "vk_format.h"
#include "vk_util.h"

#include "sgxv_private.h"

#define SGXV_F32_BYTES 4u
/* a mip chain's bytes over its first level's, at most (4/3, rounded up) */
#define SGXV_MIP_CHAIN_FACTOR 2u
/* Vulkan 1.0's formats: numbered from 0 to the last ASTC one */
#define SGXV_FORMATS (VK_FORMAT_ASTC_12x12_SRGB_BLOCK + 1)
/* the bits of a color attachment's pixel */
#define SGXV_COLOR_BITS 32u

static struct sgxv_format formats[SGXV_FORMATS];

/* the color attachments a program writes as a word, and the format of that word */
static const struct {
   VkFormat format;
   enum pipe_format rows;
} words[] = {
   {VK_FORMAT_R8_UINT, PIPE_FORMAT_R8G8B8A8_UINT},
   {VK_FORMAT_R8_SINT, PIPE_FORMAT_R8G8B8A8_SINT},
   {VK_FORMAT_R8G8_UINT, PIPE_FORMAT_R8G8B8A8_UINT},
   {VK_FORMAT_R8G8_SINT, PIPE_FORMAT_R8G8B8A8_SINT},
   {VK_FORMAT_R8G8B8A8_UINT, PIPE_FORMAT_R8G8B8A8_UINT},
   {VK_FORMAT_R8G8B8A8_SINT, PIPE_FORMAT_R8G8B8A8_SINT},
   {VK_FORMAT_A8B8G8R8_UINT_PACK32, PIPE_FORMAT_R8G8B8A8_UINT},
   {VK_FORMAT_A8B8G8R8_SINT_PACK32, PIPE_FORMAT_R8G8B8A8_SINT},
   {VK_FORMAT_A2B10G10R10_UNORM_PACK32, PIPE_FORMAT_R10G10B10A2_UNORM},
   {VK_FORMAT_A2B10G10R10_UINT_PACK32, PIPE_FORMAT_R10G10B10A2_UINT},
   {VK_FORMAT_R16_UINT, PIPE_FORMAT_R16G16_UINT},
   {VK_FORMAT_R16_SINT, PIPE_FORMAT_R16G16_SINT},
   {VK_FORMAT_R16_SFLOAT, PIPE_FORMAT_R16G16_FLOAT},
   {VK_FORMAT_R16G16_UINT, PIPE_FORMAT_R16G16_UINT},
   {VK_FORMAT_R16G16_SINT, PIPE_FORMAT_R16G16_SINT},
   {VK_FORMAT_R16G16_SFLOAT, PIPE_FORMAT_R16G16_FLOAT},
   {VK_FORMAT_R32_UINT, PIPE_FORMAT_R32_UINT},
   {VK_FORMAT_R32_SINT, PIPE_FORMAT_R32_SINT},
   {VK_FORMAT_R32_SFLOAT, PIPE_FORMAT_R32_FLOAT},
};

/* the color attachments of 64 and 128 bits, and the WORD format of a plane (a 32-bit word of the
 * texel) */
static const struct {
   VkFormat format;
   VkFormat plane;
} planes[] = {
   {VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_R32_SFLOAT},
   {VK_FORMAT_R32G32B32A32_UINT, VK_FORMAT_R32_UINT},
   {VK_FORMAT_R32G32B32A32_SINT, VK_FORMAT_R32_SINT},
   {VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_R32_SFLOAT},
   {VK_FORMAT_R32G32_UINT, VK_FORMAT_R32_UINT},
   {VK_FORMAT_R32G32_SINT, VK_FORMAT_R32_SINT},
   {VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16_SFLOAT},
   {VK_FORMAT_R16G16B16A16_UINT, VK_FORMAT_R16G16_UINT},
   {VK_FORMAT_R16G16B16A16_SINT, VK_FORMAT_R16G16_SINT},
};

/* the color attachments that are four unorm bytes */
static const struct {
   VkFormat format;
   enum pipe_format rows;
} bytes[] = {
   {VK_FORMAT_B8G8R8A8_UNORM, PIPE_FORMAT_B8G8R8A8_UNORM},
   {VK_FORMAT_R8G8B8A8_UNORM, PIPE_FORMAT_R8G8B8A8_UNORM},
   {VK_FORMAT_A8B8G8R8_UNORM_PACK32, PIPE_FORMAT_R8G8B8A8_UNORM},
   {VK_FORMAT_R8_UNORM, PIPE_FORMAT_B8G8R8A8_UNORM},
   {VK_FORMAT_R8G8_UNORM, PIPE_FORMAT_B8G8R8A8_UNORM},
   {VK_FORMAT_R5G6B5_UNORM_PACK16, PIPE_FORMAT_B8G8R8A8_UNORM},
   {VK_FORMAT_A1R5G5B5_UNORM_PACK16, PIPE_FORMAT_B8G8R8A8_UNORM},
   {VK_FORMAT_B4G4R4A4_UNORM_PACK16, PIPE_FORMAT_B8G8R8A8_UNORM},
   {VK_FORMAT_B8G8R8A8_SRGB, PIPE_FORMAT_B8G8R8A8_SRGB},
   {VK_FORMAT_R8G8B8A8_SRGB, PIPE_FORMAT_R8G8B8A8_SRGB},
   {VK_FORMAT_A8B8G8R8_SRGB_PACK32, PIPE_FORMAT_R8G8B8A8_SRGB},
};

/* the format the sampler's chain keeps a texel of api in: itself, or one of the same channels */
static enum pipe_format
sampled_as(enum pipe_format api)
{
   if (api == PIPE_FORMAT_A4R4G4B4_UNORM)
      return PIPE_FORMAT_B4G4R4A4_UNORM;
   return sgx544_tex_format(api, NULL) ? api : PIPE_FORMAT_NONE;
}

/* whether the sampler filters a format (a 32-bit float or an integer gives its nearest texel) */
static bool
filters(enum pipe_format f)
{
   return !util_format_is_pure_integer(f) &&
          util_format_get_component_bits(f, UTIL_FORMAT_COLORSPACE_RGB, 0) < 32;
}

/* whether a vertex program unpacks a texel of the format (nir_format_unpack_rgba): channels of a
 * size each of the first's, or any of 32 bits together, of 32 bits at most each */
static bool
vertex_reads(const struct util_format_description *d)
{
   if (d->format == PIPE_FORMAT_R11G11B10_FLOAT)
      return true;
   if (d->layout != UTIL_FORMAT_LAYOUT_PLAIN)
      return false;
   for (unsigned c = 0; c < d->nr_channels; c++)
      if (d->channel[c].size > 32 || d->channel[c].type == UTIL_FORMAT_TYPE_FIXED ||
          d->channel[c].type == UTIL_FORMAT_TYPE_VOID ||
          (d->block.bits > 32 && d->channel[c].size != d->channel[0].size) ||
          (d->channel[c].type == UTIL_FORMAT_TYPE_FLOAT && d->channel[c].size < 16))
         return false;
   return true;
}

/* whether a program can load and store texels of a format its vertex_reads takes: in one word, or whole
 * words, and no integer that reads as a float */
static bool
texel_words(const struct util_format_description *d)
{
   return util_is_power_of_two_nonzero(d->block.bits) &&
          (d->channel[0].type == UTIL_FORMAT_TYPE_FLOAT || d->channel[0].normalized ||
           d->channel[0].pure_integer);
}

/* the 32-bit format with the channels of a narrower one, and more */
static enum pipe_format
widened(const struct util_format_description *d)
{
   const bool sign = d->channel[0].type == UTIL_FORMAT_TYPE_SIGNED, ints = d->channel[0].pure_integer;

   if (d->channel[0].size == 8)
      return ints ? (sign ? PIPE_FORMAT_R8G8B8A8_SINT : PIPE_FORMAT_R8G8B8A8_UINT)
                  : (sign ? PIPE_FORMAT_R8G8B8A8_SNORM : PIPE_FORMAT_R8G8B8A8_UNORM);
   if (d->channel[0].type == UTIL_FORMAT_TYPE_FLOAT)
      return PIPE_FORMAT_R16G16_FLOAT;
   if (d->channel[0].size == 16)
      return ints ? (sign ? PIPE_FORMAT_R16G16_SINT : PIPE_FORMAT_R16G16_UINT)
                  : (sign ? PIPE_FORMAT_R16G16_SNORM : PIPE_FORMAT_R16G16_UNORM);
   return PIPE_FORMAT_NONE;
}

static void
formats_init(void)
{
   for (unsigned v = VK_FORMAT_UNDEFINED + 1; v < SGXV_FORMATS; v++) {
      const enum pipe_format pf = vk_format_to_pipe_format((VkFormat)v);
      struct sgxv_format *f = &formats[v];

      if (pf == PIPE_FORMAT_NONE || util_format_is_compressed(pf))
         continue;
      const struct util_format_description *d = util_format_description(pf);

      if (util_format_is_depth_or_stencil(pf)) {
         if (!util_format_has_depth(d))
            continue;
         f->depth = true;
         f->stencil = util_format_has_stencil(d);
         f->tex = PIPE_FORMAT_R32_FLOAT;
      } else {
         f->tex = sampled_as(pf);
         f->filter = f->tex != PIPE_FORMAT_NONE && filters(pf);
         f->srgb = util_format_is_srgb(pf);
         if (!f->srgb && d->colorspace == UTIL_FORMAT_COLORSPACE_RGB && vertex_reads(d)) {
            f->vertex_bytes = util_format_get_blocksize(pf);
            f->vertex_raw = d->channel[0].size == 32;
            f->words = texel_words(d);
            f->storage = !f->words ? PIPE_FORMAT_NONE : f->vertex_bytes < SGXV_DWORD_BYTES ? widened(d) : pf;
         }
      }
      if (!f->depth && f->tex == PIPE_FORMAT_NONE && !f->vertex_bytes)
         continue;
      f->api = pf;
      f->cpp = util_format_get_blocksize(pf);
   }
   for (unsigned k = 0; k < ARRAY_SIZE(words); k++) {
      formats[words[k].format].color = SGXV_COLOR_KIND_WORD;
      formats[words[k].format].rows = words[k].rows;
      /* (the program blends) */
      formats[words[k].format].blend = !util_format_is_pure_integer(words[k].rows);
   }
   /* (no blend: a factor of the destination's alpha would read another plane) */
   for (unsigned k = 0; k < ARRAY_SIZE(planes); k++) {
      struct sgxv_format *f = &formats[planes[k].format];

      if (f->api == PIPE_FORMAT_NONE)
         continue;
      f->color = SGXV_COLOR_KIND_PLANES;
      f->rows = formats[planes[k].plane].rows;
      f->planes = f->cpp / SGXV_F32_BYTES;
      f->plane_format = planes[k].plane;
   }
   for (unsigned k = 0; k < ARRAY_SIZE(bytes); k++) {
      struct sgxv_format *f = &formats[bytes[k].format];

      f->color = SGXV_COLOR_KIND_BYTES;
      f->rows = bytes[k].rows;
      f->blend = true;
      f->red_first = f->rows == PIPE_FORMAT_R8G8B8A8_UNORM || f->rows == PIPE_FORMAT_R8G8B8A8_SRGB;
   }
}

const struct sgxv_format *
sgxv_format(VkFormat f)
{
   static util_once_flag once = UTIL_ONCE_FLAG_INIT;

   util_call_once(&once, formats_init);
   if ((unsigned)f >= SGXV_FORMATS || formats[f].api == PIPE_FORMAT_NONE)
      return NULL;
   return &formats[f];
}

/* a texel an atomic is of */
static bool
is_word(const struct sgxv_format *fmt)
{
   return fmt->api == PIPE_FORMAT_R32_UINT || fmt->api == PIPE_FORMAT_R32_SINT;
}

static VkFormatFeatureFlags2
buffer_features(const struct sgxv_format *fmt)
{
   VkFormatFeatureFlags2 f = 0;

   if (fmt && fmt->vertex_bytes)
      f |= VK_FORMAT_FEATURE_2_VERTEX_BUFFER_BIT;
   if (fmt && fmt->words)
      f |= VK_FORMAT_FEATURE_2_UNIFORM_TEXEL_BUFFER_BIT;
   if (fmt && fmt->words && fmt->cpp >= SGXV_DWORD_BYTES)
      f |= VK_FORMAT_FEATURE_2_STORAGE_TEXEL_BUFFER_BIT |
           VK_FORMAT_FEATURE_2_STORAGE_READ_WITHOUT_FORMAT_BIT |
           VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT |
           (is_word(fmt) ? VK_FORMAT_FEATURE_2_STORAGE_TEXEL_BUFFER_ATOMIC_BIT : 0);
   return f;
}

static VkFormatFeatureFlags2
image_features(const struct sgxv_format *fmt, bool optimal)
{
   VkFormatFeatureFlags2 f = 0;

   if (!fmt)
      return 0;
   /* linear rows an application or another device reads: the pixel's 32 bits are the format's own */
   const bool color = fmt->color != SGXV_COLOR_KIND_NONE && (optimal || fmt->rows == fmt->api);

   if (color)
      f |= VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT;
   if (color && fmt->blend)
      f |= VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BLEND_BIT;
   /* (an sRGB format sampled with optimal tiling only: there its texels are kept decoded, sgxv_image
    * srgb_half, and an application that would sample linear rows copies into an optimal image) */
   if (fmt->tex != PIPE_FORMAT_NONE && (optimal || (color && !fmt->srgb))) {
      f |= VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT;
      if (fmt->filter)
         f |= VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
      /* a sampler's compare is the program's, after the read (sgxv_tex.c compare) */
      if (fmt->depth)
         f |= VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_DEPTH_COMPARISON_BIT;
   }
   /* a depth attachment is the ZLS buffer, never linear */
   if (fmt->depth && optimal)
      f |= VK_FORMAT_FEATURE_2_DEPTH_STENCIL_ATTACHMENT_BIT;
   if (fmt->storage != PIPE_FORMAT_NONE && optimal)
      f |= VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_2_STORAGE_READ_WITHOUT_FORMAT_BIT |
           VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT |
           (is_word(fmt) ? VK_FORMAT_FEATURE_2_STORAGE_IMAGE_ATOMIC_BIT : 0);
   /* the copies and blits are the CPU's (sgxv_transfer.c): any format it reads */
   if (f)
      f |= VK_FORMAT_FEATURE_2_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_2_TRANSFER_DST_BIT |
           VK_FORMAT_FEATURE_2_BLIT_SRC_BIT;
   if (color)
      f |= VK_FORMAT_FEATURE_2_BLIT_DST_BIT;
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
   VkFormatFeatureFlags2 buffer = buffer_features(fmt);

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

/* The sample counts of an image: 4 as a color attachment (a word format's render is drawn one sample a
 * pixel: SGXV_SAMPLES_WORD_RENDER), or as a depth attachment, whose samples nothing but a render and the
 * CPU's copies read. */
bool
sgxv_format_logic_op(const struct sgxv_format *fmt)
{
   const struct util_format_description *d = fmt ? util_format_description(fmt->api) : NULL;
   const int c = d ? util_format_get_first_non_void_channel(fmt->api) : -1;

   return c >= 0 && !fmt->srgb && !fmt->depth &&
          (d->channel[c].type == UTIL_FORMAT_TYPE_UNSIGNED || d->channel[c].type == UTIL_FORMAT_TYPE_SIGNED);
}

VkSampleCountFlags
sgxv_image_samples(const struct sgxv_physical_device *pdev, const struct sgxv_format *fmt, VkImageType type,
                   VkImageTiling tiling, VkImageUsageFlags usage, VkImageCreateFlags flags)
{
   /* (a 4x depth image's copies are the CPU's, sample by sample: sgxv_image.c sgxv_zls_sample) */
   const VkImageUsageFlags depth_usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                                         VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT |
                                         VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

   if (pdev->info.rt_max_samples < SGXV_SAMPLES || !fmt || type != VK_IMAGE_TYPE_2D ||
       tiling != VK_IMAGE_TILING_OPTIMAL || (usage & VK_IMAGE_USAGE_STORAGE_BIT) ||
       (flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) ||
       (fmt->depth ? (usage & ~depth_usage) != 0 : fmt->color == SGXV_COLOR_KIND_NONE))
      return VK_SAMPLE_COUNT_1_BIT;
   return VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT;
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
   const VkFormatFeatureFlags2 features = image_features(fmt, optimal);
   const VkPhysicalDeviceExternalImageFormatInfo *ext_info =
      vk_find_struct_const(info->pNext, PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO);
   const bool external = ext_info && ext_info->handleType;
   const uint32_t side = MIN2(pdev->info.rt_max_width, pdev->info.rt_max_height);
   const bool volume = info->type == VK_IMAGE_TYPE_3D;
   VkImageUsageFlags ok_usage = 0;
   VkExtent3D extent = {pdev->info.rt_max_width, pdev->info.rt_max_height, 1};

   props->imageFormatProperties = (VkImageFormatProperties){0};
   if (features & VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT)
      ok_usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
   if (features & VK_FORMAT_FEATURE_2_DEPTH_STENCIL_ATTACHMENT_BIT)
      ok_usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
   if (features & VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT)
      ok_usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
   if (features & VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT)
      ok_usage |= VK_IMAGE_USAGE_STORAGE_BIT;
   if (ok_usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))
      ok_usage |= VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
   if (features & VK_FORMAT_FEATURE_2_TRANSFER_SRC_BIT)
      ok_usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
   if (!ok_usage || (info->usage & ~ok_usage) ||
       (info->tiling != VK_IMAGE_TILING_OPTIMAL && info->tiling != VK_IMAGE_TILING_LINEAR) ||
       (info->flags & ~(VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT)) ||
       ((info->flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) && info->type != VK_IMAGE_TYPE_2D) ||
       (!optimal && info->type != VK_IMAGE_TYPE_2D) || (volume && fmt->depth))
      return VK_ERROR_FORMAT_NOT_SUPPORTED;
   /* a dma-buf: linear rows (sgxv_image.c), the one layout another device
    * reads */
   if (external &&
       (!(ext_info->handleType & sgxv_external_memory_props.compatibleHandleTypes) ||
        fmt->rows != fmt->api || info->type != VK_IMAGE_TYPE_2D))
      return VK_ERROR_FORMAT_NOT_SUPPORTED;
   if (info->type == VK_IMAGE_TYPE_1D)
      extent.height = 1;
   else if (volume)
      extent = (VkExtent3D){SGXV_IMAGE_3D_MAX, SGXV_IMAGE_3D_MAX, SGXV_IMAGE_3D_MAX};
   else if (info->flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT)
      extent.width = extent.height = side;
   const bool one = !optimal || external;
   const VkSampleCountFlags samples =
      external ? VK_SAMPLE_COUNT_1_BIT
               : sgxv_image_samples(pdev, fmt, info->type, info->tiling, info->usage, info->flags);

   props->imageFormatProperties = (VkImageFormatProperties){
      /* the kernel's render-target size */
      .maxExtent = extent,
      .maxMipLevels = one ? 1 : util_logbase2(MAX2(extent.width, extent.height)) + 1,
      .maxArrayLayers = one || volume ? 1 : SGXV_IMAGE_LAYERS_MAX,
      .sampleCounts = samples,
      .maxResourceSize = MAX2((VkDeviceSize)extent.width * extent.height * extent.depth * fmt->cpp *
                                 SGXV_MIP_CHAIN_FACTOR,
                              SGXV_RESOURCE_BYTES_MAX),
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
