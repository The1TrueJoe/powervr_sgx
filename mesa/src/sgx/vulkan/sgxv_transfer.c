/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * Copies, fills, clears of images and blits: all on the CPU, at their place in the replay, once the
 * renders before them are done (sgxv_cmd_host). Buffers and images are host-coherent memory the
 * driver has mapped for their life, and every copy of an image goes through sgxv_image_copy_box, which
 * knows how each kind of image lies.
 */

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "util/format/u_format.h"
#include "util/u_math.h"
#include "vk_format.h"
#include "vk_util.h"

#include "sgxv_private.h"

static uint8_t *
buffer_map(const struct sgxv_buffer *buf, VkDeviceSize offset)
{
   return (uint8_t *)buf->mem->bo.map + buf->offset + offset;
}

/* ---- buffers ---- */

struct buffer_copy {
   void *dst;
   const void *src;
   size_t bytes;
};

static void
run_buffer_copy(struct sgxv_queue *q, const void *args)
{
   const struct buffer_copy *c = args;

   memmove(c->dst, c->src, c->bytes);
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdCopyBuffer2(VkCommandBuffer commandBuffer, const VkCopyBufferInfo2 *info)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(sgxv_buffer, src, info->srcBuffer);
   VK_FROM_HANDLE(sgxv_buffer, dst, info->dstBuffer);

   for (uint32_t i = 0; i < info->regionCount; i++) {
      const struct buffer_copy c = {
         .dst = buffer_map(dst, info->pRegions[i].dstOffset),
         .src = buffer_map(src, info->pRegions[i].srcOffset),
         .bytes = (size_t)info->pRegions[i].size,
      };

      sgxv_cmd_host(cmd, run_buffer_copy, &c, sizeof(c), 0);
   }
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdUpdateBuffer(VkCommandBuffer commandBuffer, VkBuffer dstBuffer, VkDeviceSize dstOffset,
                     VkDeviceSize size, const void *data)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(sgxv_buffer, dst, dstBuffer);
   struct buffer_copy c = {.dst = buffer_map(dst, dstOffset), .bytes = (size_t)size};
   struct buffer_copy *kept = sgxv_cmd_host(cmd, run_buffer_copy, &c, sizeof(c), (size_t)size);

   /* the bytes are kept with the command */
   if (kept) {
      memcpy(kept + 1, data, (size_t)size);
      kept->src = kept + 1;
   }
}

struct buffer_fill {
   uint32_t *dst;
   size_t dwords;
   uint32_t value;
};

static void
run_buffer_fill(struct sgxv_queue *q, const void *args)
{
   const struct buffer_fill *f = args;

   for (size_t i = 0; i < f->dwords; i++)
      f->dst[i] = f->value;
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdFillBuffer(VkCommandBuffer commandBuffer, VkBuffer dstBuffer, VkDeviceSize dstOffset,
                   VkDeviceSize size, uint32_t data)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(sgxv_buffer, dst, dstBuffer);
   const struct buffer_fill f = {
      .dst = (uint32_t *)buffer_map(dst, dstOffset),
      .dwords = (size_t)(vk_buffer_range(&dst->vk, dstOffset, size) / sizeof(uint32_t)),
      .value = data,
   };

   sgxv_cmd_host(cmd, run_buffer_fill, &f, sizeof(f), 0);
}

/* ---- between a buffer and an image ---- */

/* the first slice a subresource and offset name, and how many: a 3D image's depths, or layers */
static void
slices_of(const struct sgxv_image *img, const VkImageSubresourceLayers *sub, int32_t z, uint32_t depth,
          uint32_t *first, uint32_t *count)
{
   if (img->vk.image_type == VK_IMAGE_TYPE_3D) {
      *first = (uint32_t)z;
      *count = depth;
   } else {
      *first = sub->baseArrayLayer;
      *count = vk_image_subresource_layer_count(&img->vk, sub);
   }
}

struct buffer_image_copy {
   struct sgxv_image *img;
   struct sgxv_image_box box; /* of the first slice */
   uint32_t slices;
   uint8_t *rows;
   size_t row_bytes, slice_bytes;
   bool to_image;
};

static void
run_buffer_image_copy(struct sgxv_queue *q, const void *args)
{
   const struct buffer_image_copy *c = args;

   for (uint32_t s = 0; s < c->slices; s++) {
      struct sgxv_image_box box = c->box;

      box.slice += s;
      sgxv_image_copy_box(c->img, &box, c->rows + s * c->slice_bytes, c->row_bytes, c->to_image);
   }
}

static void
buffer_image_copy(struct sgxv_cmd_buffer *cmd, struct sgxv_image *img, const struct sgxv_buffer *buf,
                  const VkBufferImageCopy2 *r, bool to_image)
{
   const VkImageAspectFlagBits aspect = r->imageSubresource.aspectMask;
   const uint32_t cpp = util_format_get_blocksize(sgxv_aspect_format(img, aspect));
   const uint32_t row_texels = r->bufferRowLength ? r->bufferRowLength : r->imageExtent.width;
   const uint32_t rows = r->bufferImageHeight ? r->bufferImageHeight : r->imageExtent.height;
   struct buffer_image_copy c = {
      .img = img,
      .box = {.aspect = aspect,
              .level = r->imageSubresource.mipLevel,
              .x = r->imageOffset.x,
              .y = r->imageOffset.y,
              .w = r->imageExtent.width,
              .h = r->imageExtent.height},
      .rows = buffer_map(buf, r->bufferOffset),
      .row_bytes = (size_t)row_texels * cpp,
      .slice_bytes = (size_t)row_texels * cpp * rows,
      .to_image = to_image,
   };

   slices_of(img, &r->imageSubresource, r->imageOffset.z, r->imageExtent.depth, &c.box.slice,
             &c.slices);
   sgxv_cmd_host(cmd, run_buffer_image_copy, &c, sizeof(c), 0);
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdCopyImageToBuffer2(VkCommandBuffer commandBuffer, const VkCopyImageToBufferInfo2 *info)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(sgxv_image, img, info->srcImage);
   VK_FROM_HANDLE(sgxv_buffer, buf, info->dstBuffer);

   for (uint32_t i = 0; i < info->regionCount; i++)
      buffer_image_copy(cmd, img, buf, &info->pRegions[i], false);
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdCopyBufferToImage2(VkCommandBuffer commandBuffer, const VkCopyBufferToImageInfo2 *info)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(sgxv_buffer, buf, info->srcBuffer);
   VK_FROM_HANDLE(sgxv_image, img, info->dstImage);

   for (uint32_t i = 0; i < info->regionCount; i++)
      buffer_image_copy(cmd, img, buf, &info->pRegions[i], true);
}

/* ---- between images ---- */

struct image_copy {
   struct sgxv_image *src, *dst;
   struct sgxv_image_box from, to; /* of the first slices */
   uint32_t slices;
};

static void
run_image_copy(struct sgxv_queue *q, const void *args)
{
   const struct image_copy *c = args;
   const size_t row_bytes =
      (size_t)c->from.w * util_format_get_blocksize(sgxv_aspect_format(c->src, c->from.aspect));
   uint8_t *rows = malloc(row_bytes * c->from.h);

   for (uint32_t s = 0; rows && s < c->slices; s++) {
      struct sgxv_image_box from = c->from, to = c->to;

      from.slice += s;
      to.slice += s;
      sgxv_image_copy_box(c->src, &from, rows, row_bytes, false);
      sgxv_image_copy_box(c->dst, &to, rows, row_bytes, true);
   }
   free(rows);
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdCopyImage2(VkCommandBuffer commandBuffer, const VkCopyImageInfo2 *info)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(sgxv_image, src, info->srcImage);
   VK_FROM_HANDLE(sgxv_image, dst, info->dstImage);

   for (uint32_t i = 0; i < info->regionCount; i++) {
      const VkImageCopy2 *r = &info->pRegions[i];

      u_foreach_bit (a, r->srcSubresource.aspectMask) {
         struct image_copy c = {
            .src = src,
            .dst = dst,
            .from = {.aspect = BITFIELD_BIT(a),
                     .level = r->srcSubresource.mipLevel,
                     .x = r->srcOffset.x,
                     .y = r->srcOffset.y,
                     .w = r->extent.width,
                     .h = r->extent.height},
            /* (VK_KHR_maintenance8: depth or stencil to color or back, the texels' bits as they are, one
             * aspect each side) */
            .to = {.aspect = r->dstSubresource.aspectMask == r->srcSubresource.aspectMask
                                ? BITFIELD_BIT(a)
                                : (VkImageAspectFlagBits)r->dstSubresource.aspectMask,
                   .level = r->dstSubresource.mipLevel,
                   .x = r->dstOffset.x,
                   .y = r->dstOffset.y,
                   .w = r->extent.width,
                   .h = r->extent.height},
         };
         uint32_t n;

         slices_of(src, &r->srcSubresource, r->srcOffset.z, r->extent.depth, &c.from.slice,
                   &c.slices);
         slices_of(dst, &r->dstSubresource, r->dstOffset.z, r->extent.depth, &c.to.slice, &n);
         /* (a 3D image's depths to or from an array's layers: as many as the 3D side names) */
         c.slices = MAX2(c.slices, n);
         sgxv_cmd_host(cmd, run_image_copy, &c, sizeof(c), 0);
      }
   }
}

/* ---- depth/stencil resolves ---- */

struct zs_resolve {
   struct sgxv_attachment from, to;
   VkRect2D area;
   uint32_t layers;
   VkResolveModeFlagBits depth, stencil;
};

/* the resolved depth of a pixel's samples by the mode */
static float
resolve_depth(const float *z, uint32_t n, VkResolveModeFlagBits mode)
{
   float r = z[0];

   for (uint32_t s = 1; s < n; s++) {
      if (mode == VK_RESOLVE_MODE_MIN_BIT)
         r = MIN2(r, z[s]);
      else if (mode == VK_RESOLVE_MODE_MAX_BIT)
         r = MAX2(r, z[s]);
      else if (mode == VK_RESOLVE_MODE_AVERAGE_BIT)
         r += z[s];
   }
   return mode == VK_RESOLVE_MODE_AVERAGE_BIT ? r / (float)n : r;
}

static uint8_t
resolve_stencil(const uint8_t *st, uint32_t n, VkResolveModeFlagBits mode)
{
   uint8_t r = st[0];

   for (uint32_t s = 1; s < n; s++) {
      if (mode == VK_RESOLVE_MODE_MIN_BIT)
         r = MIN2(r, st[s]);
      else if (mode == VK_RESOLVE_MODE_MAX_BIT)
         r = MAX2(r, st[s]);
   }
   return r;
}

/* each pixel of the area from the source's samples into the destination's, both ZLS buffers (a
 * destination of one sample is written once, one of four every sample alike) */
static void
run_zs_resolve(struct sgxv_queue *q, const void *args)
{
   const struct zs_resolve *c = args;
   const uint32_t n = MAX2(c->from.img->vk.samples, VK_SAMPLE_COUNT_1_BIT);
   const uint32_t out = MAX2(c->to.img->vk.samples, VK_SAMPLE_COUNT_1_BIT);

   for (uint32_t l = 0; l < c->layers; l++) {
      uint8_t *src = (uint8_t *)sgxv_image_map(c->from.img) +
                     sgxv_image_slice_at(c->from.img, c->from.level, c->from.slice + l);
      uint8_t *dst = (uint8_t *)sgxv_image_map(c->to.img) +
                     sgxv_image_slice_at(c->to.img, c->to.level, c->to.slice + l);

      for (uint32_t y = c->area.offset.y; y < c->area.offset.y + c->area.extent.height; y++) {
         for (uint32_t x = c->area.offset.x; x < c->area.offset.x + c->area.extent.width; x++) {
            float z[SGXV_SAMPLES];
            uint8_t st[SGXV_SAMPLES];
            float *zp, *zo;
            uint8_t *sp, *so;

            for (uint32_t s = 0; s < n; s++) {
               sgxv_zls_sample(c->from.img, c->from.level, src, x, y, s, &zp, &sp);
               z[s] = *zp;
               st[s] = *sp;
            }
            for (uint32_t s = 0; s < out; s++) {
               sgxv_zls_sample(c->to.img, c->to.level, dst, x, y, s, &zo, &so);
               if (c->depth)
                  *zo = resolve_depth(z, n, c->depth);
               if (c->stencil)
                  *so = resolve_stencil(st, n, c->stencil);
            }
         }
      }
   }
   c->to.img->tex_stale = c->to.img->tex;
}

void
sgxv_cmd_zs_resolve(struct sgxv_cmd_buffer *cmd, const struct sgxv_attachment *from,
                    const struct sgxv_attachment *to, const VkRect2D *area, uint32_t layers,
                    VkResolveModeFlagBits depth, VkResolveModeFlagBits stencil)
{
   const struct zs_resolve c = {*from, *to, *area, layers, depth, stencil};

   if (to->img->layout != SGXV_IMAGE_LAYOUT_ZLS || from->img->layout != SGXV_IMAGE_LAYOUT_ZLS) {
      sgxv_cmd_refuse(cmd, "a depth/stencil resolve to or from an image that is not a depth attachment");
      return;
   }
   sgxv_cmd_host(cmd, run_zs_resolve, &c, sizeof(c), 0);
}

/* ---- blits ---- */

/* a texel's four channels: floats, or a pure integer format's words */
#define TEXEL_CHANNELS 4u
/* the rows of source texels kept unpacked: a LINEAR filter's two */
#define BLIT_ROWS 2u

struct blit {
   struct sgxv_image *src, *dst;
   VkImageAspectFlagBits aspect;
   uint32_t src_level, dst_level;
   uint32_t src_layer, dst_layer, layers;
   VkOffset3D s[2], d[2];
   bool linear;
};

/* the source texels a blit reads of one slice, and the rows of it unpacked */
struct blit_slice {
   enum pipe_format format;
   uint32_t x0, y0, w, h;
   uint8_t *texels;
   uint32_t *row[BLIT_ROWS];
   int64_t row_y[BLIT_ROWS];
   int64_t slice; /* -1: none read yet */
};

static bool
is_int(enum pipe_format f)
{
   return util_format_is_pure_integer(f);
}

static void
unpack_row(enum pipe_format f, uint32_t *out, const uint8_t *texels, uint32_t n, bool stencil)
{
   if (stencil) {
      memset(out, 0, (size_t)n * TEXEL_CHANNELS * sizeof(*out));
      for (uint32_t i = 0; i < n; i++)
         out[i * TEXEL_CHANNELS] = texels[i];
   } else if (util_format_is_depth_or_stencil(f)) {
      float *o = (float *)out;

      for (uint32_t i = 0; i < n; i++)
         util_format_unpack_z_float(f, o + i * TEXEL_CHANNELS,
                                    texels + (size_t)i * util_format_get_blocksize(f), 1);
   } else {
      util_format_unpack_rgba(f, out, texels, n);
   }
}

static void
pack_row(enum pipe_format f, uint8_t *texels, const uint32_t *in, uint32_t n, bool stencil)
{
   if (stencil) {
      for (uint32_t i = 0; i < n; i++)
         texels[i] = (uint8_t)in[i * TEXEL_CHANNELS];
   } else if (util_format_is_depth_or_stencil(f)) {
      for (uint32_t i = 0; i < n; i++)
         util_format_pack_z_float(f, texels + (size_t)i * util_format_get_blocksize(f),
                                  (const float *)in + i * TEXEL_CHANNELS, 1);
   } else {
      util_format_pack_rgba(f, texels, in, n);
   }
}

/* row y of the slice, unpacked, in one of its places: the one of its parity (two rows of a filter
 * are neighbors) */
static const uint32_t *
blit_row(struct blit_slice *b, int64_t y, bool stencil)
{
   const unsigned k = (unsigned)(y % BLIT_ROWS);

   if (b->row_y[k] != y) {
      unpack_row(b->format, b->row[k],
                 b->texels + (size_t)(y - b->y0) * b->w * util_format_get_blocksize(b->format), b->w,
                 stencil);
      b->row_y[k] = y;
   }
   return b->row[k];
}

/* a destination coordinate's place in the source */
static float
blit_coord(int32_t d, int32_t d0, int32_t d1, int32_t s0, int32_t s1)
{
   return ((float)d + 0.5f - (float)d0) * ((float)(s1 - s0) / (float)(d1 - d0)) + (float)s0;
}

/* the texels a coordinate reads, clamped to the source's n, and how far it is to the second */
static void
blit_taps(float u, uint32_t n, bool linear, uint32_t tap[2], float *frac)
{
   const float at = linear ? u - 0.5f : u;
   const float lo = floorf(at);

   *frac = linear ? at - lo : 0.0f;
   tap[0] = (uint32_t)CLAMP(lo, 0.0f, (float)(n - 1));
   tap[1] = linear ? (uint32_t)CLAMP(lo + 1.0f, 0.0f, (float)(n - 1)) : tap[0];
}

/* the source range [lo, lo + n) of an axis a blit's region reads, its filter's taps with it */
static void
blit_range(int32_t a, int32_t b, uint32_t size, uint32_t *lo, uint32_t *n)
{
   const int32_t from = MAX2(MIN2(a, b) - 1, 0), to = MIN2(MAX2(a, b) + 1, (int32_t)size);

   *lo = (uint32_t)from;
   *n = (uint32_t)MAX2(to - from, 1);
}

/* the source slice z read into b */
static void
blit_read_slice(const struct blit *c, struct blit_slice *b, uint32_t slice)
{
   const struct sgxv_image_box box = {c->aspect, c->src_level, slice, b->x0, b->y0, b->w, b->h};

   if (b->slice == slice)
      return;
   sgxv_image_copy_box(c->src, &box, b->texels, (size_t)b->w * util_format_get_blocksize(b->format),
                       false);
   b->slice = slice;
   for (unsigned k = 0; k < BLIT_ROWS; k++)
      b->row_y[k] = -1;
}

static void
run_blit(struct sgxv_queue *q, const void *args)
{
   const struct blit *c = args;
   const bool stencil = c->aspect == VK_IMAGE_ASPECT_STENCIL_BIT;
   const enum pipe_format sf = sgxv_aspect_format(c->src, c->aspect);
   const enum pipe_format df = sgxv_aspect_format(c->dst, c->aspect);
   const bool volume = c->src->vk.image_type == VK_IMAGE_TYPE_3D;
   const bool dvolume = c->dst->vk.image_type == VK_IMAGE_TYPE_3D;
   const bool linear = c->linear && !is_int(sf) && !stencil;
   const uint32_t sw = u_minify(c->src->vk.extent.width, c->src_level);
   const uint32_t sh = u_minify(c->src->vk.extent.height, c->src_level);
   const uint32_t sd = volume ? u_minify(c->src->vk.extent.depth, c->src_level) : 1;
   const int32_t dx0 = MIN2(c->d[0].x, c->d[1].x), dx1 = MAX2(c->d[0].x, c->d[1].x);
   const int32_t dy0 = MIN2(c->d[0].y, c->d[1].y), dy1 = MAX2(c->d[0].y, c->d[1].y);
   const int32_t dz0 = MIN2(c->d[0].z, c->d[1].z), dz1 = MAX2(c->d[0].z, c->d[1].z);
   const uint32_t w = (uint32_t)(dx1 - dx0), h = (uint32_t)(dy1 - dy0);
   const uint32_t n_z = dvolume ? (uint32_t)(dz1 - dz0) : 1;
   const size_t dst_row = (size_t)w * util_format_get_blocksize(df);
   struct blit_slice b[2] = {0};
   uint8_t *out = NULL;
   uint32_t *texels = NULL;
   bool ok;

   if (!w || !h || !n_z)
      return;
   for (unsigned k = 0; k < ARRAY_SIZE(b); k++) {
      b[k].format = sf;
      b[k].slice = -1;
      blit_range(c->s[0].x, c->s[1].x, sw, &b[k].x0, &b[k].w);
      blit_range(c->s[0].y, c->s[1].y, sh, &b[k].y0, &b[k].h);
      /* (a second slice: a LINEAR filter's between two depths alone) */
      if (k && !(volume && linear))
         continue;
      b[k].texels = malloc((size_t)b[k].w * b[k].h * util_format_get_blocksize(sf));
      for (unsigned r = 0; r < BLIT_ROWS; r++)
         b[k].row[r] = malloc((size_t)b[k].w * TEXEL_CHANNELS * sizeof(uint32_t));
   }
   out = malloc(dst_row * h);
   texels = malloc((size_t)w * TEXEL_CHANNELS * sizeof(*texels));
   ok = out && texels && b[0].texels && b[0].row[0] && b[0].row[1] &&
        (!(volume && linear) || (b[1].texels && b[1].row[0] && b[1].row[1]));
   for (uint32_t layer = 0; ok && layer < c->layers; layer++) {
      for (uint32_t z = 0; z < n_z; z++) {
         uint32_t zt[2] = {c->src_layer + layer, c->src_layer + layer};
         float zf = 0.0f;

         if (volume)
            blit_taps(dvolume ? blit_coord(dz0 + z, c->d[0].z, c->d[1].z, c->s[0].z, c->s[1].z)
                              : (float)c->s[0].z + 0.5f,
                      sd, linear, zt, &zf);
         const unsigned n_slices = volume && linear && zf > 0.0f ? 2 : 1;

         for (unsigned k = 0; k < n_slices; k++)
            blit_read_slice(c, &b[k], zt[k]);
         for (uint32_t y = 0; y < h; y++) {
            uint32_t yt[2];
            float yf;

            blit_taps(blit_coord(dy0 + y, c->d[0].y, c->d[1].y, c->s[0].y, c->s[1].y), sh, linear, yt,
                      &yf);
            for (uint32_t x = 0; x < w; x++) {
               uint32_t *t = texels + (size_t)x * TEXEL_CHANNELS;
               uint32_t xt[2];
               float xf;

               blit_taps(blit_coord(dx0 + x, c->d[0].x, c->d[1].x, c->s[0].x, c->s[1].x), sw, linear,
                         xt, &xf);
               /* (the region's texels, whatever the clamp to the image left: a filter's taps past
                * the range are its edge's) */
               for (unsigned k = 0; k < 2; k++)
                  xt[k] = CLAMP(xt[k], b[0].x0, b[0].x0 + b[0].w - 1) - b[0].x0;
               const uint32_t y_at[2] = {CLAMP(yt[0], b[0].y0, b[0].y0 + b[0].h - 1),
                                         CLAMP(yt[1], b[0].y0, b[0].y0 + b[0].h - 1)};

               if (!linear) {
                  memcpy(t, blit_row(&b[0], y_at[0], stencil) + (size_t)xt[0] * TEXEL_CHANNELS,
                         TEXEL_CHANNELS * sizeof(*t));
                  continue;
               }
               float sum[TEXEL_CHANNELS] = {0};

               for (unsigned k = 0; k < n_slices; k++) {
                  const float zw = n_slices == 1 ? 1.0f : k ? zf : 1.0f - zf;

                  for (unsigned j = 0; j < 2; j++) {
                     const float *row = (const float *)blit_row(&b[k], y_at[j], stencil);
                     const float yw = zw * (j ? yf : 1.0f - yf);

                     for (unsigned i = 0; i < 2; i++)
                        for (unsigned ch = 0; ch < TEXEL_CHANNELS; ch++)
                           sum[ch] += yw * (i ? xf : 1.0f - xf) *
                                      row[(size_t)xt[i] * TEXEL_CHANNELS + ch];
                  }
               }
               memcpy(t, sum, sizeof(sum));
            }
            pack_row(df, out + y * dst_row, texels, w, stencil);
         }
         const struct sgxv_image_box to = {
            c->aspect, c->dst_level, dvolume ? (uint32_t)dz0 + z : c->dst_layer + layer,
            (uint32_t)dx0, (uint32_t)dy0, w, h};

         sgxv_image_copy_box(c->dst, &to, out, dst_row, true);
      }
   }
   for (unsigned k = 0; k < ARRAY_SIZE(b); k++) {
      free(b[k].texels);
      for (unsigned r = 0; r < BLIT_ROWS; r++)
         free(b[k].row[r]);
   }
   free(texels);
   free(out);
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdBlitImage2(VkCommandBuffer commandBuffer, const VkBlitImageInfo2 *info)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(sgxv_image, src, info->srcImage);
   VK_FROM_HANDLE(sgxv_image, dst, info->dstImage);

   for (uint32_t i = 0; i < info->regionCount; i++) {
      const VkImageBlit2 *r = &info->pRegions[i];

      u_foreach_bit (a, r->srcSubresource.aspectMask) {
         const struct blit c = {
            .src = src,
            .dst = dst,
            .aspect = BITFIELD_BIT(a),
            .src_level = r->srcSubresource.mipLevel,
            .dst_level = r->dstSubresource.mipLevel,
            .src_layer = r->srcSubresource.baseArrayLayer,
            .dst_layer = r->dstSubresource.baseArrayLayer,
            .layers = vk_image_subresource_layer_count(&src->vk, &r->srcSubresource),
            .s = {r->srcOffsets[0], r->srcOffsets[1]},
            .d = {r->dstOffsets[0], r->dstOffsets[1]},
            .linear = info->filter == VK_FILTER_LINEAR,
         };

         sgxv_cmd_host(cmd, run_blit, &c, sizeof(c), 0);
      }
   }
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdResolveImage2(VkCommandBuffer commandBuffer, const VkResolveImageInfo2 *info)
{
   /* (the back end averaged the samples as it stored them: SGXV_SAMPLES) */
   for (uint32_t i = 0; i < info->regionCount; i++) {
      const VkImageResolve2 *r = &info->pRegions[i];
      const VkImageCopy2 region = {
         .sType = VK_STRUCTURE_TYPE_IMAGE_COPY_2,
         .srcSubresource = r->srcSubresource,
         .srcOffset = r->srcOffset,
         .dstSubresource = r->dstSubresource,
         .dstOffset = r->dstOffset,
         .extent = r->extent,
      };
      const VkCopyImageInfo2 copy = {
         .sType = VK_STRUCTURE_TYPE_COPY_IMAGE_INFO_2,
         .srcImage = info->srcImage,
         .srcImageLayout = info->srcImageLayout,
         .dstImage = info->dstImage,
         .dstImageLayout = info->dstImageLayout,
         .regionCount = 1,
         .pRegions = &region,
      };

      sgxv_CmdCopyImage2(commandBuffer, &copy);
   }
}

/* ---- clears of whole images ---- */

/* the most bytes of a texel */
#define TEXEL_BYTES_MAX 16u

struct image_clear {
   struct sgxv_image *img;
   VkImageAspectFlagBits aspect;
   uint32_t level0, levels, slice0, slices; /* (slices 0: every one a level has) */
   uint8_t texel[TEXEL_BYTES_MAX];
};

static void
run_image_clear(struct sgxv_queue *q, const void *args)
{
   const struct image_clear *c = args;
   const uint32_t cpp = util_format_get_blocksize(sgxv_aspect_format(c->img, c->aspect));
   const VkExtent3D *e = &c->img->vk.extent;
   uint8_t *row = malloc((size_t)e->width * cpp);

   for (uint32_t x = 0; row && x < e->width; x++)
      memcpy(row + (size_t)x * cpp, c->texel, cpp);
   for (uint32_t k = c->level0; row && k < c->level0 + c->levels; k++) {
      const uint32_t n = c->slices ? c->slices : u_minify(e->depth, k);

      /* (every row the same one: 0 bytes to the next) */
      for (uint32_t s = 0; s < n; s++) {
         const struct sgxv_image_box box = {
            c->aspect, k, c->slice0 + s, 0, 0, u_minify(e->width, k), u_minify(e->height, k)};

         sgxv_image_copy_box(c->img, &box, row, 0, true);
      }
   }
   free(row);
}

static void
image_clear(struct sgxv_cmd_buffer *cmd, struct sgxv_image *img, VkImageAspectFlagBits aspect,
            const VkImageSubresourceRange *r, const uint8_t texel[TEXEL_BYTES_MAX])
{
   struct image_clear c = {
      .img = img,
      .aspect = aspect,
      .level0 = r->baseMipLevel,
      .levels = vk_image_subresource_level_count(&img->vk, r),
   };

   if (img->vk.image_type != VK_IMAGE_TYPE_3D) {
      c.slice0 = r->baseArrayLayer;
      c.slices = vk_image_subresource_layer_count(&img->vk, r);
   }
   memcpy(c.texel, texel, sizeof(c.texel));
   sgxv_cmd_host(cmd, run_image_clear, &c, sizeof(c), 0);
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdClearColorImage(VkCommandBuffer commandBuffer, VkImage image, VkImageLayout layout,
                        const VkClearColorValue *color, uint32_t rangeCount,
                        const VkImageSubresourceRange *ranges)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(sgxv_image, img, image);
   uint8_t texel[TEXEL_BYTES_MAX] = {0};

   util_format_pack_rgba(sgxv_format(img->vk.format)->api, texel, color, 1);
   for (uint32_t i = 0; i < rangeCount; i++)
      image_clear(cmd, img, VK_IMAGE_ASPECT_COLOR_BIT, &ranges[i], texel);
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdClearDepthStencilImage(VkCommandBuffer commandBuffer, VkImage image, VkImageLayout layout,
                               const VkClearDepthStencilValue *value, uint32_t rangeCount,
                               const VkImageSubresourceRange *ranges)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(sgxv_image, img, image);

   for (uint32_t i = 0; i < rangeCount; i++) {
      u_foreach_bit (a, ranges[i].aspectMask) {
         uint8_t texel[TEXEL_BYTES_MAX] = {0};

         if (BITFIELD_BIT(a) == VK_IMAGE_ASPECT_STENCIL_BIT)
            texel[0] = (uint8_t)value->stencil;
         else
            util_format_pack_z_float(sgxv_aspect_format(img, VK_IMAGE_ASPECT_DEPTH_BIT), texel,
                                     &value->depth, 1);
         image_clear(cmd, img, BITFIELD_BIT(a), &ranges[i], texel);
      }
   }
}
