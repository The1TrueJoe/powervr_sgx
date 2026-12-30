/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * Images and image views. An image lies in its memory in one of three ways
 * (enum sgxv_image_layout): the rows a render target's PBE writes, the
 * sampler's twiddled mip chain for an image that is only sampled and copied
 * to, or the ZLS buffer of a depth attachment. One that is drawn into and sampled has its rows (or
 * its ZLS buffers) and, unless the sampler can read those as they are, the sampler's chain too. The
 * texture words are the shared SGX544 texture code's (sgx_tex544.c, the gallium driver's), and so is
 * the twiddling a copy into a sampled image does, as the GL driver's texture upload does it.
 */

#include <stdlib.h>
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
/* the usages a shader reads the image through */
#define SGXV_READ_USAGE (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT)
/* the rows of a level converted at a time on their way (a bound on the memory a copy takes) */
#define SGXV_CONVERT_ROWS 32u

/* whether an image of ci's twiddled chain keeps its sRGB texels decoded (sgxv_image srgb_half): an
 * sRGB 8888 format no view may see as another (no MUTABLE_FORMAT) */
static bool
plan_srgb_half(const VkImageCreateInfo *ci)
{
   return !(sgxv_debug & SGXV_DEBUG_NO_SRGB_HALF) &&
          !(ci->flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) &&
          sgx544_tex_srgb_half_format(vk_format_to_pipe_format(ci->format), NULL);
}

/* the depth slices or layers of a level */
static uint32_t
level_slices(const VkImageCreateInfo *ci, uint32_t level)
{
   return ci->imageType == VK_IMAGE_TYPE_3D ? u_minify(ci->extent.depth, level) : ci->arrayLayers;
}

/* the rows or ZLS buffers of the image's levels and layers; the bytes of them all */
static VkDeviceSize
plan_levels(const VkImageCreateInfo *ci, struct sgxv_image *img)
{
   const bool volume = ci->imageType == VK_IMAGE_TYPE_3D;
   VkDeviceSize at = 0;

   const VkDeviceSize zls_samples = MAX2(ci->samples, VK_SAMPLE_COUNT_1_BIT);

   for (uint32_t k = 0; k < ci->mipLevels; k++) {
      const uint32_t w = u_minify(ci->extent.width, k), h = u_minify(ci->extent.height, k);
      struct sgxv_image_level *l = &img->level[k];

      /* whole tiles both ways: the PBE stores whole tiles (its stride even) */
      l->at = at;
      l->stride_px = sgxv_align_tile(w);
      l->rows = sgxv_align_tile(h);
      l->slice_bytes =
         align64(img->layout == SGXV_IMAGE_LAYOUT_ZLS
                    ? zls_samples * sgxws_zls_pixels(w, h, true) * SGXV_ZLS_PIXEL_BYTES
                    : (VkDeviceSize)l->stride_px * l->rows *
                         util_format_get_blocksize(img->rows_format),
                 SGXV_IMAGE_ALIGN_BYTES);
      /* (a PLANES color's slice is its planes, one after another) */
      l->plane_bytes = l->slice_bytes;
      l->slice_bytes *= MAX2(img->planes, 1);
      at += l->slice_bytes * (volume ? level_slices(ci, k) : 1);
   }
   img->layer_stride = at;
   return at * (volume ? 1 : ci->arrayLayers);
}

/* the sampler's chain of the image: its bytes, 0 when the sampler has no such texture */
static VkDeviceSize
plan_tex(const VkImageCreateInfo *ci, const struct sgxv_format *fmt, struct sgxv_image *img)
{
   const uint32_t w = ci->extent.width, h = ci->extent.height;
   VkDeviceSize bytes;

   if (fmt->tex == PIPE_FORMAT_NONE)
      return 0;
   img->tex_format = fmt->tex;
   img->srgb_half = plan_srgb_half(ci);
   if (img->srgb_half)
      sgx544_tex_srgb_half_format(fmt->tex, &img->tex_f);
   else if (!sgx544_tex_format(fmt->tex, &img->tex_f))
      return 0;
   if (ci->imageType == VK_IMAGE_TYPE_3D) {
      if (!sgx544_tex_slice_grid(w, h, ci->extent.depth, ci->mipLevels, &img->slices))
         return 0;
      bytes = align64(sgx544_tex_slices_bytes(&img->tex_f, &img->slices), SGX544_ARRAY_LAYER_ALIGN);
   } else {
      img->tex_layer_stride =
         ci->flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT
            ? sgx544_tex_face_stride(&img->tex_f, w, h, ci->mipLevels - 1)
            : sgx544_tex_layer_stride(&img->tex_f, w, h, ci->mipLevels - 1);
      /* (a cube array's cubes start on the grid too: its faces may be packed) */
      if (ci->arrayLayers > SGX544_CUBE_FACES)
         img->tex_layer_stride = align64(img->tex_layer_stride, SGX544_TEX_LEVEL_ALIGN);
      bytes = align64(img->tex_layer_stride * ci->arrayLayers, SGX544_ARRAY_LAYER_ALIGN);
   }
   img->tex_half_stride = bytes;
   img->tex = true;
   return bytes * MAX2(img->tex_f.halves, 1);
}

/* where an image of ci lies in its memory (every field of img but the runtime's and the memory's);
 * false when no layout holds it */
static bool
image_plan(const VkImageCreateInfo *ci, struct sgxv_image *img)
{
   const struct sgxv_format *fmt = sgxv_format(ci->format);
   const bool reads = ci->usage & SGXV_READ_USAGE;
   const bool volume = ci->imageType == VK_IMAGE_TYPE_3D;
   VkDeviceSize bytes;

   if (!fmt || ci->mipLevels > SGXV_MIP_LEVELS_MAX)
      return false;
   /* (an image shared with another device: linear rows, which it reads) */
   const bool linear =
      ci->tiling != VK_IMAGE_TILING_OPTIMAL ||
      vk_find_struct_const(ci->pNext, EXTERNAL_MEMORY_IMAGE_CREATE_INFO) != NULL;

   if (!fmt->depth && !linear && !volume && reads && ci->samples <= VK_SAMPLE_COUNT_1_BIT && !(ci->usage & ~SGXV_TWIDDLED_USAGE)) {
      img->layout = SGXV_IMAGE_LAYOUT_TWIDDLED;
      img->size = align64(plan_tex(ci, fmt, img), SGXV_IMAGE_ALIGN_BYTES);
      return img->tex;
   }
   img->layout = fmt->depth ? SGXV_IMAGE_LAYOUT_ZLS : SGXV_IMAGE_LAYOUT_ROWS;
   img->rows_format = sgxv_rows_format(fmt, ci->usage);
   img->planes = fmt->color == SGXV_COLOR_KIND_PLANES && img->rows_format == fmt->rows ? fmt->planes : 1;
   bytes = plan_levels(ci, img);
   /* the sampler reads one level of one layer of 32-bit color where it lies (sgxv_tex_unit_fill) */
   if (reads && (fmt->depth || volume || ci->mipLevels > 1 || ci->arrayLayers > 1 || img->planes > 1 ||
                 util_format_get_blocksize(img->rows_format) != sizeof(uint32_t) ||
                 !sgx544_tex_format(img->rows_format, NULL))) {
      img->tex_at = bytes;
      const VkDeviceSize tex = plan_tex(ci, fmt, img);

      if (!tex)
         return false;
      bytes += align64(tex, SGXV_IMAGE_ALIGN_BYTES);
      /* (and the stencil's, of a 2D image of one sample) */
      if (vk_format_has_stencil(ci->format) && ci->samples <= VK_SAMPLE_COUNT_1_BIT && !volume &&
          sgx544_tex_format(PIPE_FORMAT_R8_UINT, &img->stencil_f)) {
         const uint32_t w = ci->extent.width, h = ci->extent.height;

         img->stencil_layer_stride =
            ci->flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT
               ? sgx544_tex_face_stride(&img->stencil_f, w, h, ci->mipLevels - 1)
               : sgx544_tex_layer_stride(&img->stencil_f, w, h, ci->mipLevels - 1);
         if (ci->arrayLayers > SGX544_CUBE_FACES)
            img->stencil_layer_stride = align64(img->stencil_layer_stride, SGX544_TEX_LEVEL_ALIGN);
         img->stencil_at = bytes;
         img->stencil_tex = true;
         bytes += align64(img->stencil_layer_stride * ci->arrayLayers, SGXV_IMAGE_ALIGN_BYTES);
      }
   }
   img->size = bytes;
   return true;
}

void
sgxv_image_stencil_chain(const struct sgxv_image *img, struct sgxv_image *out)
{
   *out = *img;
   out->tex_at = img->stencil_at;
   out->tex_format = PIPE_FORMAT_R8_UINT;
   out->tex_f = img->stencil_f;
   out->tex_layer_stride = img->stencil_layer_stride;
   out->tex_half_stride = 0;
   out->srgb_half = false;
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_CreateImage(VkDevice _device, const VkImageCreateInfo *pCreateInfo,
                 const VkAllocationCallbacks *pAllocator, VkImage *pImage)
{
   VK_FROM_HANDLE(sgxv_device, dev, _device);
   struct sgxv_image *img = vk_image_create(&dev->vk, pCreateInfo, pAllocator, sizeof(*img));

   if (!img)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   /* what sgxv_GetPhysicalDeviceImageFormatProperties2 reports */
   const char *why = NULL;
   if (!(sgxv_image_samples(dev->pdev, sgxv_format(pCreateInfo->format), pCreateInfo->imageType, pCreateInfo->tiling,
                            pCreateInfo->usage, pCreateInfo->flags) & pCreateInfo->samples))
      why = "its sample count";
   else if (pCreateInfo->flags & VK_IMAGE_CREATE_SPARSE_BINDING_BIT)
      why = "sparse binding";
   else if (pCreateInfo->extent.width > dev->pdev->info.rt_max_width ||
            pCreateInfo->extent.height > dev->pdev->info.rt_max_height)
      why = "its size";
   else if (!image_plan(pCreateInfo, img))
      why = "no layout holds it";
   if (why) {
      vk_image_destroy(&dev->vk, pAllocator, &img->vk);
      return vk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT,
                       "sgxv: an image of format %d (%ux%u, %u samples, usage 0x%x, flags 0x%x) is not run yet: %s",
                       pCreateInfo->format, pCreateInfo->extent.width, pCreateInfo->extent.height,
                       pCreateInfo->samples, pCreateInfo->usage, pCreateInfo->flags, why);
   }
   /* presentable: a swapchain's image (the common WSI's), or one exported as a
    * dma-buf a compositor may put on a plane */
   const struct wsi_image_create_info *wsi_info =
      vk_find_struct_const(pCreateInfo->pNext, WSI_IMAGE_CREATE_INFO_MESA);
   const VkExternalMemoryImageCreateInfo *ext_info = vk_find_struct_const(
      pCreateInfo->pNext, EXTERNAL_MEMORY_IMAGE_CREATE_INFO);
   img->scanout =
      img->layout == SGXV_IMAGE_LAYOUT_ROWS &&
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
   struct sgxv_image img = {0};

   image_plan(info->pCreateInfo, &img);
   reqs->memoryRequirements = (VkMemoryRequirements){
      .size = img.size,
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
      VK_FROM_HANDLE(sgxv_device_memory, mem, infos[i].memory);

      const VkBindMemoryStatus *status = vk_find_struct_const(infos[i].pNext, BIND_MEMORY_STATUS);

      img->mem = mem;
      img->offset = infos[i].memoryOffset;
      if (status)
         *status->pResult = VK_SUCCESS;
   }
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
sgxv_GetImageSubresourceLayout2KHR(VkDevice _device, VkImage _image,
                                   const VkImageSubresource2KHR *sub,
                                   VkSubresourceLayout2KHR *layout)
{
   VK_FROM_HANDLE(sgxv_image, img, _image);
   const struct sgxv_image_level *l = &img->level[sub->imageSubresource.mipLevel];

   /* (only a ROWS image is linear: a LINEAR image always is one) */
   layout->subresourceLayout = (VkSubresourceLayout){
      .offset = sgxv_image_slice_at(img, sub->imageSubresource.mipLevel,
                                    sub->imageSubresource.arrayLayer),
      .size = l->slice_bytes,
      .rowPitch = (VkDeviceSize)l->stride_px * util_format_get_blocksize(img->rows_format),
      .arrayPitch = img->layer_stride,
      .depthPitch = l->slice_bytes,
   };
}

/* VK_KHR_maintenance5: the layout an image of the create info would have, from a plan of it */
VKAPI_ATTR void VKAPI_CALL
sgxv_GetDeviceImageSubresourceLayoutKHR(VkDevice _device, const VkDeviceImageSubresourceInfoKHR *info,
                                        VkSubresourceLayout2KHR *layout)
{
   VkImage img;

   memset(&layout->subresourceLayout, 0, sizeof(layout->subresourceLayout));
   if (sgxv_CreateImage(_device, info->pCreateInfo, NULL, &img) != VK_SUCCESS)
      return;
   sgxv_GetImageSubresourceLayout2KHR(_device, img, info->pSubresource, layout);
   sgxv_DestroyImage(_device, img, NULL);
}

/* ---- the CPU's copies ---- */

enum pipe_format
sgxv_aspect_format(const struct sgxv_image *img, VkImageAspectFlagBits aspect)
{
   if (img->layout != SGXV_IMAGE_LAYOUT_ZLS)
      return sgxv_format(img->vk.format)->api;
   return vk_format_to_pipe_format(vk_format_get_aspect_format(img->vk.format, aspect));
}

/* n texels of a row from one format to another of the same channels */
static void
convert_row(enum pipe_format to, uint8_t *dst, enum pipe_format from, const uint8_t *src, uint32_t n)
{
   if (to == from)
      memcpy(dst, src, (size_t)n * util_format_get_blocksize(to));
   else
      util_format_translate(to, dst, 0, 0, 0, from, src, 0, 0, 0, n, 1);
}

/* A 4x ZLS buffer is the one-sample buffer of a twice as wide and tall target, each pixel's samples
 * the 2 x 2 at (2x, 2y): sample s at (2x + s % 2, 2y + s / 2), in Vulkan's order of the standard
 * positions (top, right, left, bottom; sgx544-a31.md "The 4x ZLS buffer") */
#define SGXV_ZLS_SAMPLES_ACROSS 2u

/* the index of a sample's depth (and stencil byte) in a ZLS buffer whose (one-sample) target is w x h:
 * the pixels lie in blocks SGX544_DEPTH_BLOCK a side, each block's rows in order (TEX.md section 7) */
static size_t
zls_index(uint32_t w, uint32_t x, uint32_t y)
{
   const uint32_t across = DIV_ROUND_UP(w, SGX544_DEPTH_BLOCK);

   return ((size_t)(y / SGX544_DEPTH_BLOCK) * across + x / SGX544_DEPTH_BLOCK) * SGX544_DEPTH_BLOCK *
             SGX544_DEPTH_BLOCK +
          y % SGX544_DEPTH_BLOCK * SGX544_DEPTH_BLOCK + x % SGX544_DEPTH_BLOCK;
}

void
sgxv_zls_sample(const struct sgxv_image *img, uint32_t level, uint8_t *zls, uint32_t x, uint32_t y,
                uint32_t sample, float **depth, uint8_t **stencil)
{
   const uint32_t k = img->vk.samples > VK_SAMPLE_COUNT_1_BIT ? SGXV_ZLS_SAMPLES_ACROSS : 1;
   const uint32_t w0 = u_minify(img->vk.extent.width, level) * k;
   const uint32_t h0 = u_minify(img->vk.extent.height, level) * k;
   const size_t at = zls_index(w0, x * k + (k > 1 ? sample % k : 0), y * k + (k > 1 ? sample / k : 0));

   *depth = (float *)zls + at;
   *stencil = zls + (size_t)sgxws_zls_pixels(w0, h0, true) * SGXV_ZLS_DEPTH_BYTES + at;
}

/* a 24-bit unorm depth's largest value, and a float depth packed to one rounded to the nearest (Vulkan's
 * conversion to normalized fixed point; util_format's Z24 pack truncates) */
#define SGXV_Z24_UNORM_MAX 0xffffffu

static void
pack_z(enum pipe_format format, uint8_t *t, const float *z, uint32_t n)
{
   if (format != PIPE_FORMAT_Z24X8_UNORM && format != PIPE_FORMAT_Z24_UNORM_S8_UINT) {
      util_format_pack_z_float(format, t, z, n);
      return;
   }
   for (uint32_t i = 0; i < n; i++) {
      const double c = CLAMP(z[i], 0.0f, 1.0f);
      uint32_t w;

      memcpy(&w, t + i * sizeof(w), sizeof(w));
      /* (the stencil byte above the depth kept as it was) */
      w = (w & ~SGXV_Z24_UNORM_MAX) | ((uint32_t)(c * SGXV_Z24_UNORM_MAX + 0.5) & SGXV_Z24_UNORM_MAX);
      memcpy(t + i * sizeof(w), &w, sizeof(w));
   }
}

/* a row of the box of a ZLS buffer: depths as float32s, or stencil bytes, from or to the texels of
 * the aspect, the stencil bytes in the same order after all the depths. Of a 4x image the row is
 * sample 0's, and a write is every sample's */
static void
zls_row(const struct sgxv_image *img, const struct sgxv_image_box *box, uint8_t *zls, uint32_t row,
        enum pipe_format format, uint8_t *texels, bool to_image)
{
   const uint32_t y = box->y + row, bpp = util_format_get_blocksize(format);
   const uint32_t samples = to_image ? MAX2(img->vk.samples, VK_SAMPLE_COUNT_1_BIT) : 1;

   /* (one sample a pixel: a block's run of the row at once) */
   if (img->vk.samples <= VK_SAMPLE_COUNT_1_BIT) {
      for (uint32_t done = 0; done < box->w;) {
         const uint32_t x = box->x + done;
         const uint32_t n = MIN2(SGX544_DEPTH_BLOCK - x % SGX544_DEPTH_BLOCK, box->w - done);
         uint8_t *t = texels + (size_t)done * bpp, *st;
         float *z;

         sgxv_zls_sample(img, box->level, zls, x, y, 0, &z, &st);
         if (box->aspect == VK_IMAGE_ASPECT_STENCIL_BIT)
            memcpy(to_image ? st : t, to_image ? t : st, n);
         else if (to_image)
            util_format_unpack_z_float(format, z, t, n);
         else
            pack_z(format, t, z, n);
         done += n;
      }
      return;
   }
   for (uint32_t i = 0; i < box->w; i++) {
      uint8_t *t = texels + (size_t)i * bpp;

      for (uint32_t s = 0; s < samples; s++) {
         float *z;
         uint8_t *st;

         sgxv_zls_sample(img, box->level, zls, box->x + i, y, s, &z, &st);
         if (box->aspect == VK_IMAGE_ASPECT_STENCIL_BIT) {
            if (to_image)
               *st = *t;
            else
               *t = *st;
         } else if (to_image) {
            util_format_unpack_z_float(format, z, t, 1);
         } else {
            pack_z(format, t, z, 1);
         }
      }
   }
}

/* n texels of a row (x, y on) of a PLANES color's slice at base, from or to texels of format: each
 * 32-bit word of a texel is its plane's */
static void
planes_row(const struct sgxv_image *img, uint32_t level, uint8_t *base, uint32_t x, uint32_t y, uint32_t n,
           enum pipe_format format, uint8_t *texels, bool to_image)
{
   const struct sgxv_image_level *l = &img->level[level];
   const uint32_t cpp = util_format_get_blocksize(format);

   assert(cpp == img->planes * SGXV_DWORD_BYTES);
   for (unsigned c = 0; c < img->planes; c++) {
      uint32_t *w = (uint32_t *)(base + c * l->plane_bytes + ((size_t)y * l->stride_px + x) * SGXV_DWORD_BYTES);

      for (uint32_t i = 0; i < n; i++) {
         uint8_t *t = texels + (size_t)i * cpp + c * SGXV_DWORD_BYTES;

         if (to_image)
            memcpy(&w[i], t, SGXV_DWORD_BYTES);
         else
            memcpy(t, &w[i], SGXV_DWORD_BYTES);
      }
   }
}

/* rows y0 to y1 of the box into the sampler's chain (or back), whose texels are in from: the rows
 * themselves when the chain's copy has them so, else converted SGXV_CONVERT_ROWS at a time */
static void
tex_copy(const struct sgxv_image *img, const struct sgxv_image_box *box, enum pipe_format from,
         uint8_t *rows, size_t row_bytes, bool to_image)
{
   const uint32_t w0 = img->vk.extent.width, h0 = img->vk.extent.height;
   const uint32_t bpp = util_format_get_blocksize(img->tex_format);
   const bool volume = img->vk.image_type == VK_IMAGE_TYPE_3D;
   const size_t tmp_bytes = (size_t)box->w * bpp;
   uint8_t *base = (uint8_t *)sgxv_image_map(img) + img->tex_at;
   uint8_t *tmp = NULL;

   if (from != img->tex_format && !(tmp = malloc(tmp_bytes * SGXV_CONVERT_ROWS)))
      return;
   if (!volume)
      base += box->slice * img->tex_layer_stride +
              sgx544_tex_level_offset(&img->tex_f, w0, h0, box->level);
   for (uint32_t y = 0; y < box->h;) {
      const uint32_t n = tmp ? MIN2(SGXV_CONVERT_ROWS, box->h - y) : box->h;
      const uint32_t y0 = box->y + y, x1 = box->x + box->w;
      const size_t pitch = tmp ? tmp_bytes : row_bytes;
      uint8_t *lin = tmp ? tmp : rows;
      /* the shared code takes the level's whole linear copy, its texel (0, 0) first: these rows,
       * moved back by the box's corner */
      const uintptr_t origin =
         (uintptr_t)lin - (uintptr_t)y0 * pitch - (uintptr_t)box->x * bpp;

      for (uint32_t r = 0; tmp && to_image && r < n; r++)
         convert_row(img->tex_format, tmp + r * tmp_bytes, from, rows + (y + r) * row_bytes, box->w);
      for (unsigned half = 0; half < MAX2(img->tex_f.halves, 1); half++) {
         struct sgx544_tex_fmt f = img->tex_f;
         uint8_t *at = base + half * img->tex_half_stride;

         f.half = half;
         if (volume)
            sgx544_tex_encode_slice(&f, &img->slices, box->level, box->slice, at,
                                    (const uint8_t *)origin, pitch, box->x, y0, x1, y0 + n);
         else if (to_image)
            sgx544_tex_encode_level(&f, w0, h0, box->level, at, (const uint8_t *)origin, pitch,
                                    box->x, y0, x1, y0 + n);
         else
            sgx544_tex_decode_level(&f, w0, h0, box->level, (uint8_t *)origin, pitch, at, box->x, y0,
                                    x1, y0 + n);
      }
      for (uint32_t r = 0; tmp && !to_image && r < n; r++)
         convert_row(from, rows + (y + r) * row_bytes, img->tex_format, tmp + r * tmp_bytes, box->w);
      y += n;
   }
   free(tmp);
}

void
sgxv_image_copy_box(struct sgxv_image *img, const struct sgxv_image_box *box, uint8_t *rows,
                    size_t row_bytes, bool to_image)
{
   const enum pipe_format format = sgxv_aspect_format(img, box->aspect);

   if (img->layout == SGXV_IMAGE_LAYOUT_TWIDDLED) {
      tex_copy(img, box, format, rows, row_bytes, to_image);
      return;
   }
   uint8_t *base = (uint8_t *)sgxv_image_map(img) + sgxv_image_slice_at(img, box->level, box->slice);
   const uint32_t bpp =
      img->layout == SGXV_IMAGE_LAYOUT_ROWS ? util_format_get_blocksize(img->rows_format) : 0;
   const size_t pitch = (size_t)img->level[box->level].stride_px * bpp;

   for (uint32_t y = 0; y < box->h; y++) {
      uint8_t *r = rows + y * row_bytes;

      if (img->layout == SGXV_IMAGE_LAYOUT_ZLS) {
         zls_row(img, box, base, y, format, r, to_image);
         continue;
      }
      if (img->planes > 1) {
         planes_row(img, box->level, base, box->x, box->y + y, box->w, format, r, to_image);
         continue;
      }
      uint8_t *t = base + (box->y + y) * pitch + (size_t)box->x * bpp;

      if (to_image)
         convert_row(img->rows_format, t, format, r, box->w);
      else
         convert_row(format, r, img->rows_format, t, box->w);
   }
   if (to_image)
      img->tex_stale = img->tex;
}

void
sgxv_image_refresh_tex(struct sgxv_image *img)
{
   const bool zls = img->layout == SGXV_IMAGE_LAYOUT_ZLS, planar = img->planes > 1;
   const enum pipe_format from = zls      ? img->tex_format
                                 : planar ? sgxv_format(img->vk.format)->api
                                          : img->rows_format;
   const uint32_t bpp = util_format_get_blocksize(from);
   uint8_t *tmp = NULL;

   if (!img->tex_stale || img->layout == SGXV_IMAGE_LAYOUT_TWIDDLED)
      return;
   if ((zls || planar) && !(tmp = malloc((size_t)img->vk.extent.width * bpp * SGXV_CONVERT_ROWS)))
      return;
   for (uint32_t k = 0; k < img->vk.mip_levels; k++) {
      const uint32_t w = u_minify(img->vk.extent.width, k), h = u_minify(img->vk.extent.height, k);
      const uint32_t slices = img->vk.image_type == VK_IMAGE_TYPE_3D
                                 ? u_minify(img->vk.extent.depth, k)
                                 : img->vk.array_layers;

      for (uint32_t s = 0; s < slices; s++) {
         uint8_t *base = (uint8_t *)sgxv_image_map(img) + sgxv_image_slice_at(img, k, s);

         /* (a PLANES color's texels gathered a few rows at a time) */
         for (uint32_t y = 0; planar && y < h; y += SGXV_CONVERT_ROWS) {
            const struct sgxv_image_box box = {VK_IMAGE_ASPECT_COLOR_BIT, k, s, 0, y, w, MIN2(SGXV_CONVERT_ROWS, h - y)};

            for (uint32_t r = 0; r < box.h; r++)
               planes_row(img, k, base, 0, y + r, w, from, tmp + (size_t)r * w * bpp, false);
            tex_copy(img, &box, from, tmp, (size_t)w * bpp, true);
         }
         if (planar)
            continue;
         if (!zls) {
            const struct sgxv_image_box box = {VK_IMAGE_ASPECT_COLOR_BIT, k, s, 0, 0, w, h};

            tex_copy(img, &box, from, base, (size_t)img->level[k].stride_px * bpp, true);
            continue;
         }
         /* the depths, out of the ZLS buffer's blocks a few rows at a time */
         for (uint32_t y = 0; y < h; y += SGXV_CONVERT_ROWS) {
            const struct sgxv_image_box box = {
               VK_IMAGE_ASPECT_DEPTH_BIT, k, s, 0, y, w, MIN2(SGXV_CONVERT_ROWS, h - y)};

            for (uint32_t r = 0; r < box.h; r++)
               zls_row(img, &box, base, r, PIPE_FORMAT_Z32_FLOAT, tmp + (size_t)r * w * bpp, false);
            tex_copy(img, &box, from, tmp, (size_t)w * bpp, true);
         }
         /* the stencil bytes the same way (one a texel, fewer than a depth's) */
         if (img->stencil_tex) {
            struct sgxv_image st;

            sgxv_image_stencil_chain(img, &st);
            for (uint32_t y = 0; y < h; y += SGXV_CONVERT_ROWS) {
               const struct sgxv_image_box box = {
                  VK_IMAGE_ASPECT_STENCIL_BIT, k, s, 0, y, w, MIN2(SGXV_CONVERT_ROWS, h - y)};

               for (uint32_t r = 0; r < box.h; r++)
                  zls_row(img, &box, base, r, PIPE_FORMAT_S8_UINT, tmp + (size_t)r * w, false);
               tex_copy(&st, &box, PIPE_FORMAT_R8_UINT, tmp, w, true);
            }
         }
      }
   }
   free(tmp);
   img->tex_stale = false;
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
