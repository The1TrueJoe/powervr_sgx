/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * Images and image views. An image lies in its memory in one of three ways
 * (enum sgxv_image_layout): the rows a render target's PBE writes, the
 * sampler's twiddled mip chain for an image that is only sampled and copied
 * to, or the ZLS buffer of a depth attachment. The texture words are the
 * shared SGX544 texture code's (sgx_tex544.c, the gallium driver's), and so is
 * the twiddling a copy into a sampled image does, as the GL driver's texture
 * upload does it.
 */

#include <string.h>

#include "util/format/u_format.h"
#include "util/u_math.h"
#include "vk_format.h"
#include "vk_internal_exts.h"
#include "vk_util.h"

#include "sgx_tex544.h"

#include "sgxv_private.h"

/* the usages a twiddled image takes: sampled, and copied to or from */
#define SGXV_TWIDDLED_USAGE                                                   \
   (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |            \
    VK_IMAGE_USAGE_TRANSFER_SRC_BIT)

static bool
tex_fmt(VkFormat format, struct sgx544_tex_fmt *f)
{
   return sgx544_tex_format(vk_format_to_pipe_format(format), f);
}

/* whether a twiddled image of ci keeps its sRGB texels decoded (sgxv_image srgb_half): an sRGB
 * 8888 format no view may see as another (no MUTABLE_FORMAT) */
static bool
plan_srgb_half(const VkImageCreateInfo *ci)
{
   return !(sgxv_debug & SGXV_DEBUG_NO_SRGB_HALF) &&
          !(ci->flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) &&
          sgx544_tex_srgb_half_format(vk_format_to_pipe_format(ci->format), NULL);
}

/* the texture format of an image's texels as they are stored */
static bool
img_tex_fmt(const struct sgxv_image *img, struct sgx544_tex_fmt *f)
{
   const enum pipe_format pf = vk_format_to_pipe_format(img->vk.format);

   return img->srgb_half ? sgx544_tex_srgb_half_format(pf, f) : sgx544_tex_format(pf, f);
}

/* where an image of ci lies, and its bytes; false when no layout holds it */
static bool
image_plan(const VkImageCreateInfo *ci, enum sgxv_image_layout *layout,
           uint32_t *stride_px, uint32_t *rows, VkDeviceSize *size, bool *srgb_half)
{
   const struct sgxv_format *fmt = sgxv_format(ci->format);
   struct sgx544_tex_fmt f;

   *stride_px = *rows = 0;
   *srgb_half = false;
   if (!fmt)
      return false;
   if (fmt->depth) {
      *layout = SGXV_IMAGE_LAYOUT_ZLS;
      *size = align64((VkDeviceSize)sgxws_zls_pixels(ci->extent.width,
                                                     ci->extent.height, false) *
                         SGXV_ZLS_PIXEL_BYTES,
                      SGXV_IMAGE_ALIGN_BYTES);
      return ci->mipLevels == 1;
   }
   /* (an image shared with another device: linear rows, which it reads) */
   const bool external =
      vk_find_struct_const(ci->pNext, EXTERNAL_MEMORY_IMAGE_CREATE_INFO) != NULL;

   if (fmt->sampled && ci->tiling == VK_IMAGE_TILING_OPTIMAL && !external &&
       !(ci->usage & ~SGXV_TWIDDLED_USAGE) && tex_fmt(ci->format, &f)) {
      *layout = SGXV_IMAGE_LAYOUT_TWIDDLED;
      *srgb_half = plan_srgb_half(ci);
      if (*srgb_half)
         sgx544_tex_srgb_half_format(vk_format_to_pipe_format(ci->format), &f);
      *size = align64(sgx544_tex_chain_bytes(&f, ci->extent.width,
                                             ci->extent.height,
                                             ci->mipLevels - 1),
                      SGXV_IMAGE_ALIGN_BYTES);
      return true;
   }
   /* whole tiles both ways: the PBE stores whole tiles (its stride even) */
   *layout = SGXV_IMAGE_LAYOUT_ROWS;
   *stride_px = sgxv_align_tile(ci->extent.width);
   *rows = sgxv_align_tile(ci->extent.height);
   *size = align64((VkDeviceSize)*stride_px * *rows * fmt->cpp,
                   SGXV_IMAGE_ALIGN_BYTES);
   return ci->mipLevels == 1;
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_CreateImage(VkDevice _device, const VkImageCreateInfo *pCreateInfo,
                 const VkAllocationCallbacks *pAllocator, VkImage *pImage)
{
   VK_FROM_HANDLE(sgxv_device, dev, _device);
   struct sgxv_image *img;
   enum sgxv_image_layout layout;
   uint32_t stride, rows;
   VkDeviceSize size;
   bool srgb_half;

   /* what sgxv_GetPhysicalDeviceImageFormatProperties2 reports */
   if (pCreateInfo->imageType != VK_IMAGE_TYPE_2D ||
       pCreateInfo->arrayLayers != 1 ||
       pCreateInfo->samples != VK_SAMPLE_COUNT_1_BIT ||
       pCreateInfo->extent.width > dev->pdev->info.rt_max_width ||
       pCreateInfo->extent.height > dev->pdev->info.rt_max_height ||
       !image_plan(pCreateInfo, &layout, &stride, &rows, &size, &srgb_half))
      return vk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT,
                       "sgxv: an image of format %d is not run yet",
                       pCreateInfo->format);
   img = vk_image_create(&dev->vk, pCreateInfo, pAllocator, sizeof(*img));
   if (!img)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   img->layout = layout;
   img->stride_px = stride;
   img->rows = rows;
   img->size = size;
   img->srgb_half = srgb_half;
   /* presentable: a swapchain's image (the common WSI's), or one exported as a
    * dma-buf a compositor may put on a plane */
   const struct wsi_image_create_info *wsi_info =
      vk_find_struct_const(pCreateInfo->pNext, WSI_IMAGE_CREATE_INFO_MESA);
   const VkExternalMemoryImageCreateInfo *ext_info = vk_find_struct_const(
      pCreateInfo->pNext, EXTERNAL_MEMORY_IMAGE_CREATE_INFO);
   img->scanout =
      layout == SGXV_IMAGE_LAYOUT_ROWS &&
      ((wsi_info && wsi_info->scanout) ||
       (ext_info && (ext_info->handleTypes &
                     VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT)));
   *pImage = sgxv_image_to_handle(img);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
sgxv_DestroyImage(VkDevice _device, VkImage _image,
                  const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(sgxv_device, dev, _device);
   VK_FROM_HANDLE(sgxv_image, img, _image);

   if (img)
      vk_image_destroy(&dev->vk, pAllocator, &img->vk);
}

VKAPI_ATTR void VKAPI_CALL
sgxv_GetDeviceImageMemoryRequirements(
   VkDevice _device, const VkDeviceImageMemoryRequirements *info,
   VkMemoryRequirements2 *reqs)
{
   enum sgxv_image_layout layout;
   uint32_t stride, rows;
   VkDeviceSize size = 0;
   bool srgb_half;

   image_plan(info->pCreateInfo, &layout, &stride, &rows, &size, &srgb_half);
   reqs->memoryRequirements = (VkMemoryRequirements){
      .size = size,
      .alignment = SGXV_IMAGE_ALIGN_BYTES,
      .memoryTypeBits = SGXV_MEMORY_TYPE_BITS,
   };
}

VKAPI_ATTR void VKAPI_CALL
sgxv_GetImageMemoryRequirements2(VkDevice _device,
                                 const VkImageMemoryRequirementsInfo2 *info,
                                 VkMemoryRequirements2 *reqs)
{
   VK_FROM_HANDLE(sgxv_image, img, info->image);

   reqs->memoryRequirements = (VkMemoryRequirements){
      .size = img->size,
      .alignment = SGXV_IMAGE_ALIGN_BYTES,
      .memoryTypeBits = SGXV_MEMORY_TYPE_BITS,
   };
}

VKAPI_ATTR void VKAPI_CALL
sgxv_GetImageSparseMemoryRequirements2(
   VkDevice device, const VkImageSparseMemoryRequirementsInfo2 *info,
   uint32_t *count, VkSparseImageMemoryRequirements2 *reqs)
{
   *count = 0;
}

VKAPI_ATTR void VKAPI_CALL
sgxv_GetDeviceImageSparseMemoryRequirements(
   VkDevice device, const VkDeviceImageMemoryRequirements *info,
   uint32_t *count, VkSparseImageMemoryRequirements2 *reqs)
{
   *count = 0;
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_BindImageMemory2(VkDevice _device, uint32_t count,
                      const VkBindImageMemoryInfo *infos)
{
   for (uint32_t i = 0; i < count; i++) {
      VK_FROM_HANDLE(sgxv_image, img, infos[i].image);
      const VkBindImageMemorySwapchainInfoKHR *sc =
         vk_find_struct_const(infos[i].pNext, BIND_IMAGE_MEMORY_SWAPCHAIN_INFO_KHR);

      if (sc && sc->swapchain != VK_NULL_HANDLE) {
         /* an image bound to a swapchain's: its memory is the swapchain image's */
         const struct sgxv_image *chain_img =
            sgxv_chain_image(&sgxv_device_from_handle(_device)->vk, sc->swapchain, sc->imageIndex);

         img->mem = chain_img ? chain_img->mem : NULL;
         img->offset = chain_img ? chain_img->offset : 0;
         continue;
      }
      VK_FROM_HANDLE(sgxv_device_memory, mem, infos[i].memory);

      img->mem = mem;
      img->offset = infos[i].memoryOffset;
   }
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
sgxv_GetImageSubresourceLayout2KHR(VkDevice _device, VkImage _image,
                                   const VkImageSubresource2KHR *sub,
                                   VkSubresourceLayout2KHR *layout)
{
   VK_FROM_HANDLE(sgxv_image, img, _image);
   const struct sgxv_format *fmt = sgxv_format(img->vk.format);
   const VkDeviceSize pitch = (VkDeviceSize)img->stride_px * fmt->cpp;

   /* (only a ROWS image is linear: a LINEAR image always is one) */
   layout->subresourceLayout = (VkSubresourceLayout){
      .offset = 0,
      .size = img->size,
      .rowPitch = pitch,
      .arrayPitch = img->size,
      .depthPitch = img->size,
   };
}

VkDeviceSize
sgxv_image_level_offset(const struct sgxv_image *img, uint32_t level)
{
   struct sgx544_tex_fmt f;

   if (img->layout != SGXV_IMAGE_LAYOUT_TWIDDLED || !level || !img_tex_fmt(img, &f))
      return 0;
   return sgx544_tex_level_offset(&f, img->vk.extent.width,
                                  img->vk.extent.height, level);
}

void
sgxv_image_copy_rows(const struct sgxv_image *img, uint32_t level,
                     const VkOffset3D *at, const VkExtent3D *size,
                     uint8_t *rows, uint32_t row_bytes, bool to_image)
{
   const struct sgxv_format *fmt = sgxv_format(img->vk.format);
   uint8_t *base = sgxv_image_map(img);
   struct sgx544_tex_fmt f;

   if (img->layout == SGXV_IMAGE_LAYOUT_TWIDDLED && img_tex_fmt(img, &f)) {
      /* the shared code takes the level's whole linear copy, its texel
       * (0, 0) first: the buffer's rows, moved back by the box's corner */
      const uintptr_t origin = (uintptr_t)rows - (uintptr_t)at->y * row_bytes -
                               (uintptr_t)at->x * fmt->cpp;
      uint8_t *lvl = base + sgxv_image_level_offset(img, level);

      if (to_image)
         sgx544_tex_encode_level(&f, img->vk.extent.width,
                                 img->vk.extent.height, level, lvl,
                                 (const uint8_t *)origin, row_bytes, at->x,
                                 at->y, at->x + size->width,
                                 at->y + size->height);
      else
         sgx544_tex_decode_level(&f, img->vk.extent.width,
                                 img->vk.extent.height, level,
                                 (uint8_t *)origin, row_bytes, lvl, at->x,
                                 at->y, at->x + size->width,
                                 at->y + size->height);
      return;
   }
   const size_t pitch = (size_t)img->stride_px * fmt->cpp;
   uint8_t *texels = base + (size_t)at->y * pitch + (size_t)at->x * fmt->cpp;

   for (uint32_t y = 0; y < size->height; y++) {
      uint8_t *t = texels + (size_t)y * pitch;
      uint8_t *r = rows + (size_t)y * row_bytes;

      if (to_image)
         memcpy(t, r, (size_t)size->width * fmt->cpp);
      else
         memcpy(r, t, (size_t)size->width * fmt->cpp);
   }
}

/* ---- views ---- */

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_CreateImageView(VkDevice _device, const VkImageViewCreateInfo *pCreateInfo,
                     const VkAllocationCallbacks *pAllocator,
                     VkImageView *pView)
{
   VK_FROM_HANDLE(sgxv_device, dev, _device);
   struct sgxv_image_view *view;

   view =
      vk_image_view_create(&dev->vk, pCreateInfo, pAllocator, sizeof(*view));
   if (!view)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   *pView = sgxv_image_view_to_handle(view);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
sgxv_DestroyImageView(VkDevice _device, VkImageView _view,
                      const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(sgxv_device, dev, _device);
   VK_FROM_HANDLE(sgxv_image_view, view, _view);

   if (view)
      vk_image_view_destroy(&dev->vk, pAllocator, &view->vk);
}

static bool
swizzle_is_identity(const VkComponentMapping *m)
{
   return (m->r == VK_COMPONENT_SWIZZLE_IDENTITY ||
           m->r == VK_COMPONENT_SWIZZLE_R) &&
          (m->g == VK_COMPONENT_SWIZZLE_IDENTITY ||
           m->g == VK_COMPONENT_SWIZZLE_G) &&
          (m->b == VK_COMPONENT_SWIZZLE_IDENTITY ||
           m->b == VK_COMPONENT_SWIZZLE_B) &&
          (m->a == VK_COMPONENT_SWIZZLE_IDENTITY ||
           m->a == VK_COMPONENT_SWIZZLE_A);
}

bool
sgxv_view_tex_words(const struct sgxv_image_view *view,
                    const struct sgxv_sampler *sampler, uint32_t t[4],
                    const char **why)
{
   const struct sgxv_image *img =
      container_of(view->vk.image, struct sgxv_image, vk);
   const uint32_t base_level = view->vk.base_mip_level;
   struct sgx544_tex_fmt f;
   struct sgx544_tex_state s;
   unsigned layout;

   if (!sampler) {
      *why = "a combined image sampler with no sampler";
      return false;
   }
   if (sampler->unsupported) {
      *why = sampler->unsupported;
      return false;
   }
   /* (an sRGB-half image's views are of its own format: it has no MUTABLE_FORMAT) */
   if (!img->mem ||
       !(img->srgb_half ? img_tex_fmt(img, &f) : tex_fmt(view->vk.view_format, &f)) ||
       img->layout == SGXV_IMAGE_LAYOUT_ZLS) {
      *why = "a view the texture unit has no format for";
      return false;
   }
   if (!swizzle_is_identity(&view->vk.swizzle)) {
      *why = "a view with a swizzle";
      return false;
   }
   /* a mip chain is implied by its level 0's size (sgx_tex544.h, T0): a view
    * from a later level reads that level alone, where a texture of its own size
    * has it */
   if (base_level &&
       (view->vk.level_count > 1 ||
        !sgx544_tex_level_own(&f, img->vk.extent.width, img->vk.extent.height,
                              base_level))) {
      *why = "a view of a mip chain from other than its first level";
      return false;
   }
   s = (struct sgx544_tex_state){
      .wrap_s = sampler->wrap_s,
      .wrap_t = sampler->wrap_t,
      .min_linear = sampler->min_linear,
      .mag_linear = sampler->mag_linear,
      .mip_filter = sampler->mip_filter,
      .mipmapped = view->vk.level_count > 1,
   };
   if (!sgx544_tex_words_raw(&f, u_minify(img->vk.extent.width, base_level),
                             u_minify(img->vk.extent.height, base_level), &s,
                             sgxv_image_va(img) +
                                (uint32_t)sgxv_image_level_offset(img, base_level),
                             t)) {
      *why = "a sampler or size the texture words don't take";
      return false;
   }
   if (img->layout == SGXV_IMAGE_LAYOUT_ROWS) {
      /* the rows where the PBE wrote them (T1's linear or strided layout) */
      if (!sgx544_tex_linear_layout(img->vk.extent.width, img->stride_px,
                                    &layout)) {
         *why = "rows the sampler can't step";
         return false;
      }
      sgx544_tex_set_layout(t, layout, img->stride_px);
   }
   return true;
}
