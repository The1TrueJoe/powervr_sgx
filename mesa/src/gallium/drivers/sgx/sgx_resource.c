/*
 * Copyright © 2026 Joseph Telaak
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>
#include <stdint.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "drm-uapi/drm_fourcc.h"
#include "frontend/winsys_handle.h"
#include "renderonly/renderonly.h"
#include "util/format/u_format.h"
#include "util/os_time.h"
#include "util/box.h"
#include "util/u_debug.h"
#include "util/u_atomic.h"
#include "util/u_inlines.h"
#include "util/u_math.h"
#include "util/u_memory.h"
#include "util/u_surface.h"
#include "util/u_transfer.h"

#include "sgx_context.h"
#include "sgx_core.h"
#include "sgx_fprint.h"
#include "sgx_csb.h"
#include "sgx_damage.h"
#include "sgx_resource.h"
#include "sgx_scanout.h"
#include "sgx_screen.h"
#include "sgx_tex544.h"
#include "sgx_texture.h"

/* What a window or pbuffer is, and the color buffers in a format that isn't
 * a texture format: rows of a multiple of 32 pixels (STATE.md section 4), read
 * in place.  Anything in a texture format is laid out as a texture even when it
 * is rendered to: the PBE writes that layout (TEX.md sections 4, 11). */
static bool
is_render_target(const struct pipe_resource *templ)
{
   if (templ->target == PIPE_BUFFER)
      return false;
   if (templ->bind &
       (PIPE_BIND_DISPLAY_TARGET | PIPE_BIND_SCANOUT | PIPE_BIND_SHARED))
      return true;
   return (templ->bind & PIPE_BIND_RENDER_TARGET) &&
          !sgx_tex_format(templ->format);
}

/* A shared buffer is a linear render target as is_render_target makes them:
 * BGRA/RGBA8, rows of a multiple of 32 pixels (STATE.md section 4), one level. */
static bool
shareable(const struct pipe_resource *templ)
{
   return templ->target == PIPE_TEXTURE_2D && templ->last_level == 0 &&
          templ->array_size == 1 &&
          util_format_get_blocksize(templ->format) == 4 &&
          templ->nr_samples <= 1;
}

/*
 * A plane of a video frame the decoder wrote (NV12 imported as R8 and GR88):
 * the TPU samples its bytes as they are, L8 and LA88 (docs/TEX.md "Texel
 * formats"), strided.  The texture format it reads as, or 0.
 */
static unsigned
import_plane(const struct pipe_resource *templ)
{
   if (templ->target != PIPE_TEXTURE_2D || templ->last_level ||
       templ->array_size != 1 || templ->nr_samples > 1)
      return 0;
   switch (templ->format) {
   case PIPE_FORMAT_R8_UNORM:
      return SGX_TEXSTATE_FORMAT_L8;
   case PIPE_FORMAT_R8G8_UNORM:
      return SGX_TEXSTATE_FORMAT_LA88;
   default:
      return 0;
   }
}

/* A resource's CPU copy, 64-byte aligned; zeroed for a depth or stencil
 * format, whose copy the CPU never writes and zls_write copies whole, so no
 * bytes nobody set reach the ZLS buffer. Others stay unzeroed: a texture
 * made each frame would pay a memset (sgx_perfmicro upload-new, 8%). The
 * block malloc returned sits in the word before. */
static void *
cpu_copy_alloc(size_t size, bool zero)
{
   size_t n = size + 64 + sizeof(void *);
   uint8_t *raw = zero ? calloc(1, n) : malloc(n);
   uint8_t *p;

   if (!raw)
      return NULL;
   p = (uint8_t *)(((uintptr_t)raw + sizeof(void *) + 63) & ~(uintptr_t)63);
   ((void **)p)[-1] = raw;
   return p;
}

static void
cpu_copy_free(void *p)
{
   if (p)
      free(((void **)p)[-1]);
}

static size_t
texture_size(struct pipe_resource *prsc, uint32_t stride)
{
   size_t size = 0;

   for (unsigned l = 0; l <= prsc->last_level; l++) {
      unsigned w = u_minify(prsc->width0, l), h = u_minify(prsc->height0, l);

      size += (size_t)(l ? util_format_get_stride(prsc->format, w) : stride) *
              util_format_get_nblocksy(prsc->format, h) *
              u_minify(prsc->depth0, l) * prsc->array_size;
   }
   return size;
}

static size_t
level_offset(struct pipe_resource *prsc, uint32_t stride, unsigned level)
{
   size_t off = 0;

   for (unsigned l = 0; l < level; l++) {
      unsigned w = u_minify(prsc->width0, l), h = u_minify(prsc->height0, l);

      off += (size_t)(l ? util_format_get_stride(prsc->format, w) : stride) *
             util_format_get_nblocksy(prsc->format, h) *
             u_minify(prsc->depth0, l) * prsc->array_size;
   }
   return off;
}

/* kmsro with a display device whose scanout buffers are its own dumb
 * buffers, imported: simpledrm's (the CPU copies each frame out) or gma500's
 * and the CE5300's (scanned out as they are) */
static bool
dumb_display(const struct sgx_screen *screen)
{
   return screen->ro && screen->ro->create_for_resource ==
                           renderonly_create_kms_dumb_buffer_for_resource;
}

/* A scanout buffer on such a display (dumb_later) when a KMS handle is asked
 * for: the display device's own dumb buffer, cached, imported, with the
 * contents so far (the kernel flushes the CPU caches around every job that
 * lists it, which the winsys does for the frame's target).  A buffer already
 * exported keeps its pages: the display device imports it instead. */
static void
make_scanout(struct sgx_screen *screen, struct sgx_resource *res)
{
   struct pipe_resource tmpl = res->base;
   struct winsys_handle handle = {0};
   struct sgxws_bo bo = {0};
   int e;

   res->dumb_later = false;
   if (res->shared) {
      res->scanout = renderonly_create_gpu_import_for_resource(
         &res->base, screen->ro, NULL);
      return;
   }
   tmpl.width0 = sgx_scanout_pitch_px(tmpl.width0); /* rows of whole tiles */
   res->scanout = renderonly_scanout_for_resource(&tmpl, screen->ro, &handle);
   if (!res->scanout)
      return;
   simple_mtx_lock(&screen->lock);
   e = !sgx_scanout_dumb_stride_ok(handle.stride, res->base.width0,
                                   util_format_get_blocksize(res->base.format))
          ? -EINVAL
          : sgxws_bo_import(screen->dev, &bo, (int)handle.handle,
                            handle.stride * res->base.height0);
   if (!e) {
      /* the frame recording into it goes, and its renders are waited for */
      if (screen->hw && sgxws_target_bo(screen->hw) == &res->bo)
         sgxws_flush(screen->hw, 0);
      if (screen->hw)
         sgxws_wait_idle(screen->hw, 2000);
      memcpy(bo.map, res->bo.map, (size_t)res->stride * res->base.height0);
      sgxws_bo_prepare_target(screen->dev, &bo);
      sgxws_bo_free(screen->dev, &res->bo);
      res->bo = bo;
      res->shared = true;
      res->content_fprint = SGX_FPRINT_TEX_IMPORTED;
      res->cube0_fprint = SGX_FPRINT_TEX_IMPORTED;
   }
   simple_mtx_unlock(&screen->lock);
   close(handle.handle);
   if (e) {
      renderonly_scanout_destroy(res->scanout, screen->ro);
      res->scanout = renderonly_create_gpu_import_for_resource(
         &res->base, screen->ro, NULL);
   }
}

/* what a texture's new device buffer holds before anything is written to it */
static void
tex_start_fill(struct sgx_resource *res)
{
   const struct pipe_resource *prsc = &res->base;

   /* the X byte of a format without alpha is read as alpha: 1 from the
    * start, for a texture rendered into before anything is uploaded */
   if (!util_format_has_alpha(prsc->format) &&
       util_format_get_blocksize(prsc->format) == 4 &&
       !sgx_tex_word32(prsc->format))
      memset(res->bo.map, 0xff, sgx_tex_size(prsc));
   /* R8 and RG8 as RGBA8 (sgx_tex_bpp): (0, 0, 0, 255) until written, the
    * B and A a render into them leaves alone */
   if (sgx_tex_bpp(prsc->format) != util_format_get_blocksize(prsc->format) &&
       !sgx_tex_word32(prsc->format)) {
      /* (the size and the word once: X makes these per glyph mask, #36) */
      size_t n = sgx_tex_size(prsc) / 4;
      uint32_t a = util_format_is_pure_integer(prsc->format) ? 0x01000000
                                                             : 0xff000000;

      for (size_t i = 0; i < n; i++)
         res->bo.map[i] = a;
   }
}

/* a texture's own device buffer, as it is before anything is written to it */
static bool
tex_bo_make(struct sgx_screen *screen, struct sgx_resource *res)
{
   const uint32_t bytes = align(MAX2(sgx_tex_size(&res->base), 1), 4096);
   const bool rows544 = sgx_tex544_shadowed(&res->base);
   const uint64_t t0 = rows544 && (sgx_drv_debug & SGX_DEBUG_STATS) ? os_time_get_nano() : 0;
   int e;

   simple_mtx_lock(&screen->lock);
   e = sgxws_bo_alloc(screen->dev, &res->bo, SGXWS_MEM_TEXTURE, bytes, 0x1000);
   simple_mtx_unlock(&screen->lock);
   if (e) {
      memset(&res->bo, 0, sizeof(res->bo));
      return false;
   }
   tex_start_fill(res);
   if (rows544)
      p_atomic_add(&screen->rows544_bytes, (int64_t)bytes);
   if (t0)
      p_atomic_add(&screen->rows544_alloc_ns, os_time_get_nano() - t0);
   return true;
}

bool
sgx_tex544_rows_need(struct sgx_screen *screen, struct sgx_resource *res)
{
   static bool said;

   if (!res->texture || sgxws_bo_valid(&res->bo))
      return true;
   /* (SGX_ROWS544_FAIL: a test's lack of memory, for textures of that width) */
   if (debug_get_num_option("SGX_ROWS544_FAIL", 0) == (int64_t)res->base.width0 ||
        !tex_bo_make(screen, res)) {
      if (!said)
         fprintf(stderr, "sgx: no memory for the own buffer of a %ux%u texture\n",
                 res->base.width0, res->base.height0);
      said = true;
      return false;
   }
   /* (nothing written yet: the CPU copy holds nothing either) */
   if (res->write_gen544)
      for (unsigned l = 0; l <= res->base.last_level; l++)
         sgx_tex_encode_level(res, l);
   return true;
}

bool
sgx_ms_texture_format(const struct sgx_screen *screen, enum pipe_format format)
{
   return sgx_tex_format(format) && !util_format_is_depth_or_stencil(format) &&
          !util_format_is_pure_integer(format) && !sgx_tex_raw32(format) &&
          !sgx_rt8_format(screen, format) && util_format_get_blocksize(format) <= 4;
}

bool
sgx_ms_float_rb_format(const struct sgx_screen *screen, enum pipe_format format)
{
   return screen->core->usse == SGX_USSE2 && sgx_es3_544(screen->core) &&
          (format == PIPE_FORMAT_R16_FLOAT || format == PIPE_FORMAT_R16G16_FLOAT ||
           format == PIPE_FORMAT_R11G11B10_FLOAT || format == PIPE_FORMAT_R16G16B16A16_FLOAT ||
           format == PIPE_FORMAT_R32_FLOAT || format == PIPE_FORMAT_R32G32_FLOAT ||
           format == PIPE_FORMAT_R32G32B32A32_FLOAT);
}

bool
sgx_ms_texture(const struct pipe_resource *t)
{
   if (t->nr_samples > 1 && t->target == PIPE_TEXTURE_2D &&
       !(t->flags & PIPE_RESOURCE_FLAG_TEXTURING_MORE_LIKELY) &&
       sgx_ms_float_rb_format(sgx_screen(t->screen), t->format))
      return true;
   return t->nr_samples > 1 &&
          (t->flags & PIPE_RESOURCE_FLAG_TEXTURING_MORE_LIKELY) &&
          (t->target == PIPE_TEXTURE_2D ||
           t->target == PIPE_TEXTURE_2D_ARRAY) &&
          sgx_ms_texture_format(sgx_screen(t->screen), t->format);
}

static struct pipe_resource *
sgx_resource_create(struct pipe_screen *pscreen,
                    const struct pipe_resource *templ)
{
   struct sgx_screen *screen = sgx_screen(pscreen);
   struct sgx_resource *res = CALLOC_STRUCT(sgx_resource);
   struct pipe_resource *prsc;

   if (!res)
      return NULL;
   prsc = &res->base;
   *prsc = *templ;
   pipe_reference_init(&prsc->reference, 1);
   prsc->screen = pscreen;
   /* the SGX544's sRGB R8 and RG8 are never targets (sgx_is_format_supported), whatever st binds
    * them as: sampled from texels kept decoded (sgx544_tex_srgb_half) */
   if (screen->core->usse == SGX_USSE2 &&
       (templ->format == PIPE_FORMAT_R8_SRGB || templ->format == PIPE_FORMAT_R8G8_SRGB))
      prsc->bind &= ~PIPE_BIND_RENDER_TARGET;

   /* a multisample texture: its samples are a texture of their own */
   if (sgx_ms_texture(prsc)) {
      struct pipe_resource t = *templ;

      t.width0 = 2 * templ->width0;
      t.height0 = 2 * templ->height0;
      t.last_level = 0;
      t.nr_samples = t.nr_storage_samples = 0;
      t.bind |= PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW;
      /* (a float renderbuffer's: a texture as its 1-sample twin is, F32 planes a pass each) */
      if (!sgx_ms_float_rb_format(screen, templ->format))
         t.flags |= SGX_RESOURCE_LINEAR;
      res->ms = sgx_resource_create(pscreen, &t);
      if (!res->ms)
         goto fail;
      return prsc;
   }
   if (templ->target == PIPE_BUFFER) {
      static uint32_t next_uid;

      res->uid = p_atomic_inc_return(&next_uid);
      res->stride = templ->width0;
      res->data = cpu_copy_alloc(MAX2(templ->width0, 1), false);
      if (!res->data)
         goto fail;
      return prsc;
   }

   /* the SGX544's 4x render has been built for a smaller target than its 1x one */
   if (templ->nr_samples > 1 && screen->core->usse == SGX_USSE2 &&
       MAX2(templ->width0, templ->height0) > SGXWS_SGX544_4X_PX_MAX)
      goto fail;

   if (is_render_target(templ)) {
      int e;

      res->pitch = sgx_scanout_pitch_px(templ->width0);
      /* On the SGX544, a scanout buffer of a screen without the display device (a Wayland
       * client on the render node, whose compositor may put it on a plane): contiguous
       * memory, which a display without an IOMMU imports */
      bool contig = screen->core->usse == SGX_USSE2 && !screen->ro &&
                    (templ->bind & PIPE_BIND_SCANOUT) && shareable(templ) &&
                    !(sgx_drv_debug2 & SGX_DEBUG2_NO_PLANES);

      res->stride = res->pitch * util_format_get_blocksize(templ->format);
      simple_mtx_lock(&screen->lock);
      e = sgxws_bo_alloc(screen->dev, &res->bo,
                         contig ? SGXWS_MEM_SCANOUT : SGXWS_MEM_RENDER_TARGET,
                         align(res->stride * templ->height0, 4096), 0x1000);
      simple_mtx_unlock(&screen->lock);
      if (e)
         goto fail;
      res->content_fprint = SGX_FPRINT_TEX_GPU_WRITTEN;
      res->cube0_fprint = SGX_FPRINT_TEX_GPU_WRITTEN;
      SGX_DBG(SYNC, "render target %ux%u %s at %#x: bind %#x, %s memory%s\n",
              templ->width0, templ->height0, util_format_short_name(templ->format),
              res->bo.va, templ->bind, contig ? "contiguous" : "ordinary",
              screen->ro ? ", a display device's screen" : "");
      /* kmsro with a dumb-buffer display (dumb_display): ours until a KMS
       * handle is asked for (sgx_resource_get_handle), then the display's,
       * rendered into from then on.  Every DRI3 back buffer is asked for as
       * scanout and X only copies from it; a dumb buffer would be flushed
       * around every render into it (and be contiguous memory on the
       * CE5300) */
      if (screen->ro && (templ->bind & PIPE_BIND_SCANOUT) && shareable(templ) &&
          dumb_display(screen)) {
         res->dumb_later = true;
         if (sgx_drv_debug & SGX_DEBUG_NO_LAZY_SCANOUT)
            make_scanout(screen, res);
         return prsc;
      }
      /* kmsro otherwise: exported to the display device, which scans it out */
      if (screen->ro && (templ->bind & PIPE_BIND_SCANOUT) && shareable(templ)) {
         res->scanout = renderonly_scanout_for_resource(prsc, screen->ro, NULL);
         if (!res->scanout) {
            simple_mtx_lock(&screen->lock);
            sgxws_bo_free(screen->dev, &res->bo);
            simple_mtx_unlock(&screen->lock);
            goto fail;
         }
      }
      return prsc;
   }

   /* Everything else has a linear CPU copy; a texture the GPU can sample
    * also has its device copy in the texture heap, laid out as docs/TEX.md
    * says, rewritten from the CPU copy whenever a level is written. */
   res->stride = util_format_get_stride(templ->format, templ->width0);
   for (unsigned l = 0;
        l <= templ->last_level && l < ARRAY_SIZE(res->level_offset); l++)
      res->level_offset[l] = level_offset(prsc, res->stride, l);
   res->data = cpu_copy_alloc(MAX2(texture_size(prsc, res->stride), 1),
                              util_format_is_depth_or_stencil(templ->format));
   if (!res->data)
      goto fail;
   /* (a depth buffer that isn't sampled has none: the ISP keeps depth) */
   /* (a 3D texture of one slice is laid out as a 2D one, a deeper one as a
    * volume: sgx_tex_volume) */
   struct sgx_slices slices;

   if ((sgx_tex_format(templ->format) || sgx_tex544_layout(prsc) ||
        sgx_tex544_slices(prsc, &slices)) &&
       templ->last_level < ARRAY_SIZE(res->level_offset) &&
       (!sgx_tex_depth(templ->format) ||
        (templ->bind & PIPE_BIND_SAMPLER_VIEW))) {
      res->texture = true;
      res->tail_from = templ->last_level;
      if (((sgx_drv_debug2 & SGX_DEBUG2_NO_LAZY_ROWS) || !sgx_tex544_shadowed(prsc)) &&
          !tex_bo_make(screen, res)) {
         cpu_copy_free(res->data);
         goto fail;
      }
      sgx_tex_update_fprint(res);
      res->cube0_fprint = res->content_fprint;
   }
   return prsc;

fail:
   FREE(res);
   return NULL;
}

static struct pipe_resource *
sgx_resource_from_user_memory(struct pipe_screen *pscreen,
                              const struct pipe_resource *templ,
                              void *user_memory)
{
   struct sgx_screen *screen = sgx_screen(pscreen);
   struct sgx_resource *res;
   uint32_t size;
   int e;

   /* only what the fbdev EGL platform hands in: a page-aligned BGRA mapping */
   if (templ->target != PIPE_TEXTURE_2D || ((uintptr_t)user_memory & 4095) ||
       util_format_get_blocksize(templ->format) != 4)
      return NULL;
   res = CALLOC_STRUCT(sgx_resource);
   if (!res)
      return NULL;
   res->base = *templ;
   pipe_reference_init(&res->base.reference, 1);
   res->base.screen = pscreen;
   res->pitch = sgx_scanout_pitch_px(templ->width0);
   res->stride = res->pitch * 4;
   size = align(res->stride * templ->height0, 4096);

   simple_mtx_lock(&screen->lock);
   e = sgxws_bo_wrap(screen->dev, &res->bo, user_memory, size);
   simple_mtx_unlock(&screen->lock);
   if (e) {
      FREE(res);
      return NULL;
   }
   res->wrapped = true;
   res->content_fprint = SGX_FPRINT_TEX_IMPORTED;
   res->cube0_fprint = SGX_FPRINT_TEX_IMPORTED;
   return &res->base;
}

static struct pipe_resource *
sgx_resource_from_handle(struct pipe_screen *pscreen,
                         const struct pipe_resource *templ,
                         struct winsys_handle *whandle, unsigned usage)
{
   struct sgx_screen *screen = sgx_screen(pscreen);
   struct sgx_resource *res;
   int e;

   unsigned plane = import_plane(templ);

   if (whandle->type != WINSYS_HANDLE_TYPE_FD ||
       (!plane && !shareable(templ)) ||
       (templ->bind & PIPE_BIND_DEPTH_STENCIL) ||
       (whandle->offset && !plane) || whandle->offset % 4 ||
       (whandle->modifier != DRM_FORMAT_MOD_LINEAR &&
        whandle->modifier != DRM_FORMAT_MOD_INVALID) ||
       !sgx_scanout_import_stride_ok(whandle->stride, templ->width0,
                                     util_format_get_blocksize(templ->format)))
      return NULL;
   res = CALLOC_STRUCT(sgx_resource);
   if (!res)
      return NULL;
   res->base = *templ;
   pipe_reference_init(&res->base.reference, 1);
   res->base.screen = pscreen;
   res->stride = whandle->stride;
   res->pitch = whandle->stride / 4;
   res->shared = true;
   res->plane_format = plane;
   res->plane_offset = whandle->offset;

   simple_mtx_lock(&screen->lock);
   e = sgxws_bo_import(screen->dev, &res->bo, (int)whandle->handle,
                       whandle->offset + res->stride * templ->height0);
   if (!e)
      sgxws_bo_prepare_target(screen->dev, &res->bo);
   simple_mtx_unlock(&screen->lock);
   if (e) {
      SGX_DBG(SYNC, "dma-buf import of %ux%u failed: %d\n", templ->width0,
              templ->height0, e);
      FREE(res);
      return NULL;
   }
   res->content_fprint = SGX_FPRINT_TEX_IMPORTED;
   res->cube0_fprint = SGX_FPRINT_TEX_IMPORTED;
   /* kmsro: a handle of it on the display device, for renderonly_get_handle */
   if (screen->ro)
      res->scanout = renderonly_create_gpu_import_for_resource(
         &res->base, screen->ro, NULL);
   return &res->base;
}

static bool
sgx_resource_get_handle(struct pipe_screen *pscreen, struct pipe_context *pctx,
                        struct pipe_resource *prsc,
                        struct winsys_handle *whandle, unsigned usage)
{
   struct sgx_screen *screen = sgx_screen(pscreen);
   struct sgx_resource *res = sgx_resource(prsc);
   int e, fd;

   /* only linear render targets: a texture's device copy is twiddled or
    * re-encoded from its CPU copy */
   if (!sgxws_bo_valid(&res->bo) || res->texture || res->wrapped ||
       !res->pitch || !shareable(prsc))
      return false;
   /* a held clear (sgx_draw.c), before another process reads it */
   if (pctx)
      sgx_lazy_apply(sgx_context(pctx), res);
   whandle->stride = res->stride;
   whandle->offset = 0;
   whandle->modifier = DRM_FORMAT_MOD_LINEAR;
   switch (whandle->type) {
   case WINSYS_HANDLE_TYPE_KMS:
      /* kmsro: the display device's handle */
      if (screen->ro) {
         if (res->dumb_later)
            make_scanout(screen, res);
         return res->scanout && renderonly_get_handle(res->scanout, whandle);
      }
      if (sgxws_bo_kms_handle(&res->bo, &whandle->handle))
         return false;
      res->shared = true;
      res->content_fprint = SGX_FPRINT_TEX_IMPORTED;
      res->cube0_fprint = SGX_FPRINT_TEX_IMPORTED;
      return true;
   case WINSYS_HANDLE_TYPE_FD:
      /* a scanout buffer a compositor may put on a plane: the display device's own buffer
       * first, which it can scan out (a display without an IOMMU reads contiguous memory alone) */
      if (res->dumb_later && screen->display_planes)
         make_scanout(screen, res);
      simple_mtx_lock(&screen->lock);
      e = sgxws_bo_export(screen->dev, &res->bo, &fd);
      simple_mtx_unlock(&screen->lock);
      if (e)
         return false;
      whandle->handle = (unsigned)fd;
      res->shared = true;
      res->content_fprint = SGX_FPRINT_TEX_IMPORTED;
      res->cube0_fprint = SGX_FPRINT_TEX_IMPORTED;
      return true;
   default:
      return false;
   }
}

static bool
sgx_resource_get_param(struct pipe_screen *pscreen, struct pipe_context *pctx,
                       struct pipe_resource *prsc, unsigned plane,
                       unsigned layer, unsigned level,
                       enum pipe_resource_param param, unsigned usage,
                       uint64_t *value)
{
   struct sgx_resource *res = sgx_resource(prsc);
   struct winsys_handle whandle = {0};

   switch (param) {
   case PIPE_RESOURCE_PARAM_NPLANES:
      *value = 1;
      return true;
   case PIPE_RESOURCE_PARAM_STRIDE:
      *value = res->stride;
      return true;
   case PIPE_RESOURCE_PARAM_OFFSET:
      *value = 0;
      return true;
   case PIPE_RESOURCE_PARAM_MODIFIER:
      *value = DRM_FORMAT_MOD_LINEAR;
      return true;
   case PIPE_RESOURCE_PARAM_HANDLE_TYPE_KMS:
   case PIPE_RESOURCE_PARAM_HANDLE_TYPE_FD:
      whandle.type = param == PIPE_RESOURCE_PARAM_HANDLE_TYPE_KMS
                        ? WINSYS_HANDLE_TYPE_KMS
                        : WINSYS_HANDLE_TYPE_FD;
      if (!sgx_resource_get_handle(pscreen, pctx, prsc, &whandle, usage))
         return false;
      *value = whandle.handle;
      return true;
   default:
      return false;
   }
}

/* A buffer's device copy that renders may still read: freed once they are
 * done, the ones already done now (screen lock held).  A full list waits for
 * the GPU. */
static void
vbo_retire(struct sgx_screen *screen, struct sgxws_bo *bo, uint32_t seq)
{
   uint32_t done;

   if (!sgxws_bo_valid(bo))
      return;
   done = screen->hw ? sgxws_done_seq(screen->hw) : seq;
   for (unsigned i = 0; i < screen->n_retired;) {
      if (!sgxws_seq_after(screen->retired[i].seq, done)) {
         sgxws_bo_free(screen->dev, &screen->retired[i].bo);
         screen->retired[i] = screen->retired[--screen->n_retired];
      } else {
         i++;
      }
   }
   if (sgxws_seq_after(seq, done) &&
       screen->n_retired == ARRAY_SIZE(screen->retired)) {
      sgxws_flush(screen->hw, 0);
      sgxws_wait_idle(screen->hw, 2000);
      for (unsigned i = 0; i < screen->n_retired; i++)
         sgxws_bo_free(screen->dev, &screen->retired[i].bo);
      screen->n_retired = 0;
      done = seq;
   }
   if (sgxws_seq_after(seq, done)) {
      screen->retired[screen->n_retired].bo = *bo;
      screen->retired[screen->n_retired++].seq = seq;
      memset(bo, 0, sizeof(*bo));
   } else {
      sgxws_bo_free(screen->dev, bo);
   }
}

/*
 * Small buffers' device copies come from slabs (sgx_screen.vbo_slabs), one
 * BO cut into entries of a power-of-two size, 64 bytes to 64 KiB.  Past an
 * entry's end is the next entry, or the slab's spare page past its last:
 * mapped, for the vertex DMA's and the VDM's reads past the end.  An entry
 * freed goes back once the GPU is done with the kick that last read it.
 */
#define VBO_SLAB_MIN_ORDER 6
#define VBO_SLAB_MAX_ORDER 16
#define VBO_SLAB_BYTES     (128u << 10)

struct sgx_vbo_entry {
   struct pb_slab_entry base;
   uint32_t offset; /* in the slab's BO */
   uint32_t seq;    /* the last kick that reads it, once freed */
};

struct sgx_vbo_slab {
   struct pb_slab base;
   struct sgxws_bo bo;
   struct sgx_vbo_entry *entries;
};

static bool
vbo_can_reclaim(void *priv, struct pb_slab_entry *entry)
{
   struct sgx_screen *screen = priv;
   const struct sgx_vbo_entry *e = (const struct sgx_vbo_entry *)entry;

   return !screen->hw || sgxws_seq_done(screen->hw, e->seq);
}

/* (called with the screen lock held: from pb_slab_alloc and pb_slab_free) */
static struct pb_slab *
vbo_slab_alloc(void *priv, unsigned heap, unsigned entry_size,
               unsigned group_index)
{
   struct sgx_screen *screen = priv;
   struct sgx_vbo_slab *slab = CALLOC_STRUCT(sgx_vbo_slab);
   unsigned n = MAX2(VBO_SLAB_BYTES / entry_size, 4);

   if (!slab)
      return NULL;
   slab->entries = calloc(n, sizeof(*slab->entries));
   if (!slab->entries ||
       sgxws_bo_alloc(screen->dev, &slab->bo, SGXWS_MEM_VERTEX,
                      n * entry_size + 4096, 0x1000)) {
      free(slab->entries);
      FREE(slab);
      return NULL;
   }
   slab->base.num_entries = slab->base.num_free = n;
   slab->base.group_index = group_index;
   slab->base.entry_size = entry_size;
   list_inithead(&slab->base.free);
   for (unsigned i = 0; i < n; i++) {
      slab->entries[i].base.slab = &slab->base;
      slab->entries[i].offset = i * entry_size;
      list_addtail(&slab->entries[i].base.head, &slab->base.free);
   }
   return &slab->base;
}

/* (every entry is back: the GPU is done with them) */
static void
vbo_slab_free(void *priv, struct pb_slab *pslab)
{
   struct sgx_screen *screen = priv;
   struct sgx_vbo_slab *slab = (struct sgx_vbo_slab *)pslab;

   sgxws_bo_free(screen->dev, &slab->bo);
   free(slab->entries);
   FREE(slab);
}

static void doomed_reap(struct sgx_screen *screen, bool all);

void
sgx_resource_screen_fini(struct sgx_screen *screen)
{
   doomed_reap(screen, true);
   free(screen->doomed);
   screen->doomed = NULL;
   screen->n_doomed = screen->max_doomed = 0;
   simple_mtx_lock(&screen->lock);
   sgx_tex544_retired_reap(screen, true);
   simple_mtx_unlock(&screen->lock);
   if (!screen->vbo_slabs_ok)
      return;
   simple_mtx_lock(&screen->lock);
   if (screen->hw)
      sgxws_wait_idle(screen->hw, 2000);
   pb_slabs_deinit(&screen->vbo_slabs);
   screen->vbo_slabs_ok = false;
   simple_mtx_unlock(&screen->lock);
}

/* A buffer's device copy that renders may still read goes: a slab entry
 * back to its slab (used again once they're done), a BO of its own to
 * vbo_retire (screen lock held) */
static void
vbo_release(struct sgx_screen *screen, struct sgx_resource *res)
{
   if (res->vbo_entry) {
      res->vbo_entry->seq = res->vbo_seq;
      pb_slab_free(&screen->vbo_slabs, &res->vbo_entry->base);
      res->vbo_entry = NULL;
      memset(&res->vbo, 0, sizeof(res->vbo));
      return;
   }
   vbo_retire(screen, &res->vbo, res->vbo_seq);
}

/* A buffer's CPU copy written outside a map (transform feedback's capture
 * copied in, with the GPU idle): the vertex cache's copies and the device
 * copy are stale */
void
sgx_buffer_written(struct sgx_context *ctx, struct sgx_resource *res)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);

   res->gen++;
   res->written_ns = os_time_get_nano();
   simple_mtx_lock(&screen->lock);
   if (sgxws_bo_valid(&res->vbo))
      vbo_release(screen, res);
   simple_mtx_unlock(&screen->lock);
}

/* The CPU wrote bytes [lo, hi) of a buffer: its device copy takes them when a
 * draw reads them (sgx_buffer_vbo), not all at the unmap (a stream buffer
 * mapped whole for a few vertices, issue #417) */
static void
buffer_dirty(struct sgx_context *ctx, struct sgx_resource *res, uint32_t lo,
             uint32_t hi)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);

   hi = MIN2(hi, res->base.width0);
   if (lo >= hi)
      return;
   simple_mtx_lock(&screen->lock);
   if (sgxws_bo_valid(&res->vbo)) {
      if (res->dirty_lo >= res->dirty_hi) {
         res->dirty_lo = lo;
         res->dirty_hi = hi;
      } else {
         res->dirty_lo = MIN2(res->dirty_lo, lo);
         res->dirty_hi = MAX2(res->dirty_hi, hi);
      }
   }
   simple_mtx_unlock(&screen->lock);
}

/* The buffer's device copy for a draw that reads bytes [off, off + size) of
 * it (screen lock held).  The part of it in the buffer's dirty range (what
 * unmaps and flushes wrote) is copied in; all of it while the buffer is
 * mapped for writes still (a stream uploader writes more into its mapped
 * buffer), into the same copy.  Such a map is unsynchronized (a synchronized
 * one retires a copy renders may read: sgx_transfer_map), whose writes
 * promise to leave alone what renders still read.  (Replacing a busy copy
 * here instead freed one that a draw of the frame being recorded still read:
 * two inputs from one buffer, an MMU fault.) */
bool
sgx_buffer_vbo(struct sgx_context *ctx, struct sgx_resource *res, uint32_t off,
               uint32_t size)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);

   off = MIN2(off, res->base.width0);
   size = MIN2(size, res->base.width0 - off);
   /* the range renders read: anew once the last kick that read it is done */
   if (size) {
      if (!screen->hw || !sgxws_bo_valid(&res->vbo) ||
          res->vbo_rd_lo >= res->vbo_rd_hi ||
          sgxws_seq_known_done(screen->hw, res->vbo_seq)) {
         res->vbo_rd_lo = off;
         res->vbo_rd_hi = off + size;
      } else {
         res->vbo_rd_lo = MIN2(res->vbo_rd_lo, off);
         res->vbo_rd_hi = MAX2(res->vbo_rd_hi, off + size);
      }
   }
   if (sgxws_bo_valid(&res->vbo)) {
      uint32_t lo = off, hi = off + size;

      /* a buffer mapped still: all the draw reads; else the written part */
      if (!res->write_maps) {
         lo = MAX2(lo, res->dirty_lo);
         hi = MIN2(hi, res->dirty_hi);
      }
      if (lo < hi) {
         memcpy((uint8_t *)res->vbo.map + lo, (const uint8_t *)res->data + lo,
                hi - lo);
         ctx->stats.zc_mapped_bytes += hi - lo;
         /* one range: it shrinks only from an end */
         if (lo <= res->dirty_lo && hi > res->dirty_lo)
            res->dirty_lo = MIN2(hi, res->dirty_hi);
         if (hi >= res->dirty_hi && lo < res->dirty_hi)
            res->dirty_hi = MAX2(lo, res->dirty_lo);
      }
      return true;
   }
   res->dirty_lo = res->dirty_hi = 0; /* a new copy takes it all */
   /* a small one from a slab */
   if (screen->vbo_slabs_ok &&
       res->base.width0 <= (1u << VBO_SLAB_MAX_ORDER)) {
      struct pb_slab_entry *pe;

      pe = pb_slab_alloc(&screen->vbo_slabs, MAX2(res->base.width0, 16), 0);
      if (pe) {
         struct sgx_vbo_entry *e = (struct sgx_vbo_entry *)pe;
         struct sgx_vbo_slab *slab = (struct sgx_vbo_slab *)pe->slab;

         res->vbo_entry = e;
         res->vbo = slab->bo;
         res->vbo.va += e->offset;
         res->vbo.map = (uint32_t *)((uint8_t *)slab->bo.map + e->offset);
         memcpy(res->vbo.map, res->data, res->base.width0);
         return true;
      }
   }
   /* past the end, a page the vertex DMA and the VDM's index reads may run
    * into */
   if (sgxws_bo_alloc(screen->dev, &res->vbo, SGXWS_MEM_VERTEX,
                      align(MAX2(res->base.width0, 16), 4096) + 4096, 0x1000)) {
      memset(&res->vbo, 0, sizeof(res->vbo));
      return false;
   }
   memcpy(res->vbo.map, res->data, res->base.width0);
   return true;
}

/* every spare lacks the texture's device contents (a render into it, a new
 * tail) */
static void
spares_stale(struct sgx_resource *res)
{
   for (unsigned i = 0; i < res->n_spares; i++)
      res->spare[i].n_dirty = SGX_ALT_ALL;
}

/* the box is a 2D level's every texel */
static bool
whole_level(const struct sgx_resource *res, unsigned level,
            const struct pipe_box *box)
{
   return !box->x && !box->y &&
          box->width == (int)u_minify(res->base.width0, level) &&
          box->height == (int)u_minify(res->base.height0, level);
}

/* the stale levels in mask back into the CPU copy from the device copy
 * that is current (a direct write's: sgx_texture_subdata) */
static void
stale_catch_up(struct sgx_resource *res, uint32_t mask)
{
   u_foreach_bit (l, res->stale & mask)
      sgx_tex_decode_level(res, l);
   res->stale &= ~mask;
}

/* a stale level's box ex0..ey1 back into the CPU copy, but for the box
 * x0..y1 inside it (none when empty) */
static void
decode_around(struct sgx_resource *res, unsigned l, unsigned layer,
              unsigned ex0, unsigned ey0, unsigned ex1, unsigned ey1,
              unsigned x0, unsigned y0, unsigned x1, unsigned y1)
{
   ex1 = MIN2(ex1, u_minify(res->base.width0, l));
   ey1 = MIN2(ey1, u_minify(res->base.height0, l));
   if (x0 >= x1 || y0 >= y1 || x1 <= ex0 || x0 >= ex1 || y1 <= ey0 ||
       y0 >= ey1) {
      sgx_tex_decode_box(res, l, layer, ex0, ey0, ex1, ey1);
      return;
   }
   /* above, below, then left and right of it */
   sgx_tex_decode_box(res, l, layer, ex0, ey0, ex1, MAX2(y0, ey0));
   sgx_tex_decode_box(res, l, layer, ex0, MIN2(y1, ey1), ex1, ey1);
   sgx_tex_decode_box(res, l, layer, ex0, MAX2(y0, ey0), MAX2(x0, ex0),
                      MIN2(y1, ey1));
   sgx_tex_decode_box(res, l, layer, MIN2(x1, ex1), MAX2(y0, ey0), ex1,
                      MIN2(y1, ey1));
}

/* a spare sampled by the frame being recorded */
static bool
spare_in_frame(struct sgx_screen *screen, struct sgx_resource *res)
{
   for (unsigned i = 0; i < res->n_spares; i++)
      if (res->spare[i].use_seq == sgxws_next_seq(screen->hw))
         return true;
   return false;
}

/* a texture the frame being recorded samples, directly or through a spare */
static bool
in_frame(struct sgx_screen *screen, struct sgx_resource *res)
{
   /* (a texture's copies can be read when its own buffer isn't there) */
   return screen->hw && (res->texture || sgxws_bo_valid(&res->bo)) &&
          (res->use_seq == sgxws_next_seq(screen->hw) ||
           res->shadow544_seq == sgxws_next_seq(screen->hw) ||
           res->cube0_seq == sgxws_next_seq(screen->hw) || spare_in_frame(screen, res));
}

static void
resource_free(struct sgx_screen *screen, struct sgx_resource *res)
{
   const bool had_bo = sgxws_bo_valid(&res->bo);

   /* (a borrowed BO is another's: sgx_zls_copy_gpu's view) */
   if ((res->texture || had_bo) && !res->borrowed) {
      simple_mtx_lock(&screen->lock);
      /* The frame recording into it goes now; one that samples it was
       * submitted before this (sgx_resource_destroy), or goes now at
       * teardown.  The winsys keeps the BO's address and handle until the
       * renders submitted so far are done. */
      if (screen->hw && (sgxws_target_bo(screen->hw) == &res->bo ||
                         in_frame(screen, res)))
         sgxws_flush(screen->hw, 0);
      sgxws_bo_free(screen->dev, &res->bo);
      for (unsigned i = 0; i < res->n_spares; i++)
         sgxws_bo_free(screen->dev, &res->spare[i].bo);
      if (res->n_spares)
         p_atomic_add(&screen->spare_bytes,
                      -(int64_t)res->n_spares *
                         (int64_t)align(MAX2(sgx_tex_size(&res->base), 1), 4096));
      free(res->spare);
      sgxws_bo_free(screen->dev, &res->cube0);
      sgxws_bo_free(screen->dev, &res->shadow544);
      sgxws_bo_free(screen->dev, &res->srgb16);
      simple_mtx_unlock(&screen->lock);
      if (had_bo && res->texture && sgx_tex544_shadowed(&res->base)) {
         const int64_t bytes = align(MAX2(sgx_tex_size(&res->base), 1), 4096);

         p_atomic_add(&screen->rows544_bytes, -bytes);
         if (res->rows544_used)
            p_atomic_add(&screen->rows544_used_bytes, -bytes);
      }
   }
   if (sgxws_bo_valid(&res->zls)) {
      /* a depth/stencil buffer: the frame storing into it goes now, and the
       * renders that do are waited for */
      simple_mtx_lock(&screen->lock);
      if (screen->hw && res->use_seq == sgxws_next_seq(screen->hw))
         sgxws_flush(screen->hw, 0);
      if (screen->hw)
         sgxws_wait_idle(screen->hw, 2000);
      sgxws_bo_free(screen->dev, &res->zls);
      simple_mtx_unlock(&screen->lock);
   }
   if (sgxws_bo_valid(&res->vbo)) {
      simple_mtx_lock(&screen->lock);
      vbo_release(screen, res);
      simple_mtx_unlock(&screen->lock);
   }
   if (res->scanout)
      renderonly_scanout_destroy(res->scanout, screen->ro);
   pipe_resource_reference(&res->vol_rt, NULL);
   pipe_resource_reference(&res->rt8, NULL);
   pipe_resource_reference(&res->ms, NULL);
   cpu_copy_free(res->data);
   FREE(res->damage);
   FREE(res);
}

/* SGX544: the words the render's background load samples the target with, when it is one the
 * load reads (rows, not twiddled); else none, and a render that doesn't clear starts from 0 */
static void
target_load544(const struct sgx_screen *screen, const struct sgx_resource *res, unsigned w,
               unsigned h, struct sgxws_target *t)
{
   /* (an R8 or RG8 target's words are BGRA8888 ones: sgx544_tex_rt8; a target drawn a plane a
    * channel is loaded a plane at a time, whatever its texel is: sgx544_rt_words) */
   const enum pipe_format format = sgx544_tex_rt8(&res->base) ||
                                         sgx544_rt_bytes(res->base.format)
                                      ? PIPE_FORMAT_B8G8R8A8_UNORM
                                   : sgx544_rt_words(res->base.format) ? PIPE_FORMAT_R32_FLOAT
                                                                        : res->base.format;

   if (screen->core->usse != SGX_USSE2 || !t->t1_layout ||
       !sgx544_tex_target_words(format, w, h, t->va, t->stride, t->tex544))
      memset(t->tex544, 0, sizeof(t->tex544));
}

/* the device copies a doomed texture holds, its spares too */
static uint64_t
doomed_size(struct sgx_resource *res)
{
   return (uint64_t)(1 + res->n_spares) *
          align(MAX2(sgx_tex_size(&res->base), 1), 4096);
}

/* past this, a texture destroyed in the frame submits the frame instead of
 * joining the doomed (piglit's streaming-texture-leak: 4 MB a draw, one
 * frame, out of memory).  Half the winsys's 32 MiB buffer cache, so what
 * the frame frees is cached and made again from there: at 64 MiB half of
 * the test's textures were new GEM objects and it took 220 s. */
#define SGX_DOOMED_MAX (16u << 20)

/* res joins the doomed; with the lock held */
static bool
doom(struct sgx_screen *screen, struct sgx_resource *res)
{
   if (screen->n_doomed == screen->max_doomed) {
      unsigned max = screen->max_doomed ? 2 * screen->max_doomed : 64;
      struct sgx_resource **d = realloc(screen->doomed, max * sizeof(*d));

      if (!d)
         return false;
      screen->doomed = d;
      screen->max_doomed = max;
   }
   screen->doomed[screen->n_doomed++] = res;
   screen->doomed_bytes += doomed_size(res);
   return true;
}

/* the destroyed resources whose frame has been submitted go, and whose
 * held clear is done (lazy_dead); all of them (all, at teardown) */
static void
doomed_reap(struct sgx_screen *screen, bool all)
{
   struct sgx_resource *done[64];
   unsigned n;

   do {
      n = 0;
      simple_mtx_lock(&screen->lock);
      for (unsigned i = 0; i < screen->n_doomed && n < ARRAY_SIZE(done);) {
         struct sgx_resource *res = screen->doomed[i];

         if (all && res->lazy) {
            res->lazy_dead = false;
            sgx_lazy_forget(screen, res);
         }
         if (all || (!in_frame(screen, res) && !res->lazy)) {
            done[n++] = res;
            screen->doomed_bytes -= doomed_size(res);
            screen->doomed[i] = screen->doomed[--screen->n_doomed];
         } else {
            i++;
         }
      }
      simple_mtx_unlock(&screen->lock);
      for (unsigned i = 0; i < n; i++)
         resource_free(screen, done[i]);
   } while (n == ARRAY_SIZE(done));
}

static void
sgx_resource_destroy(struct pipe_screen *pscreen, struct pipe_resource *prsc)
{
   struct sgx_screen *screen = sgx_screen(pscreen);
   struct sgx_resource *res = sgx_resource(prsc);

   if (screen->n_doomed)
      doomed_reap(screen, false);
   /* A texture the frame being recorded samples waits for that frame's
    * submission, which keeps what the frame points at, instead of cutting the
    * frame short and waiting for the GPU to go idle (glamor frees a texture
    * or two a draw). */
   simple_mtx_lock(&screen->lock);
   /* a render target whose held clear clears a depth/stencil buffer that
    * lives on: kept until the clear is done (sgx_draw.c) */
   if (res->lazy && res->lazy->zs && doom(screen, res)) {
      res->lazy_dead = true;
      simple_mtx_unlock(&screen->lock);
      return;
   }
   sgx_lazy_forget(screen, res);
   if (in_frame(screen, res) && sgxws_target_bo(screen->hw) != &res->bo &&
       screen->doomed_bytes + doomed_size(res) <= SGX_DOOMED_MAX &&
       doom(screen, res)) {
      /* (the GPU reads only the device copy) */
      cpu_copy_free(res->data);
      res->data = NULL;
      simple_mtx_unlock(&screen->lock);
      return;
   }
   simple_mtx_unlock(&screen->lock);
   resource_free(screen, res);
   /* the frame it submitted, if it did, frees the doomed */
   if (screen->n_doomed)
      doomed_reap(screen, false);
}

/* rendered into: its contents are the GPU's (or still the importer's) */
void
sgx_resource_target_mark(struct sgx_resource *res)
{
   res->targeted = true;
   res->content_fprint = res->shared || res->wrapped ? SGX_FPRINT_TEX_IMPORTED
                                                     : SGX_FPRINT_TEX_GPU_WRITTEN;
   res->cube0_fprint = res->content_fprint;
}

bool
sgx_resource_target(struct sgx_screen *screen, struct sgx_resource *res,
                    unsigned level, unsigned layer, struct sgxws_target *t)
{
   memset(t, 0, sizeof(*t));
   sgx_resource_target_mark(res);
   t->tex_fprint = res->content_fprint;
   t->bo = &res->bo;
   /* an imported video plane is sampled only: a render would store at the
    * dma-buf's start, not at plane_offset, over the other plane */
   if (res->plane_format)
      return false;
   /* A volume's slice is Morton-interleaved in the texture heap, not a 2D
    * image the PBE can write (TEX.md section 14): the render goes to the
    * volume's 2D stand-in, which set_framebuffer_state filled with the layer
    * and the context stores back into it (sgx_resource_vol_store).  A
    * host-tiled core (SGX530) has no volumes and keeps the refusal. */
   if (sgx_tex_layer_rt(&res->base)) {
      if (screen->core->host_tiled || !res->vol_rt)
         return false;
      res->targeted = true;
      return sgx_resource_target(screen, sgx_resource(res->vol_rt), 0, 0, t);
   }
   /* a multisample texture: its samples' texture, rendered at one sample a
    * pixel (sgx_ss) */
   if (res->ms)
      return sgx_resource_target(screen, sgx_resource(res->ms), 0, layer, t);
   /* an sRGB texture renders as its linear format: the PBE stores the word
    * as it is, the program having encoded it (lower_srgb_output) */
   switch (util_format_linear(res->base.format)) {
   case PIPE_FORMAT_B8G8R8A8_UNORM:
   case PIPE_FORMAT_B8G8R8X8_UNORM:
      t->pbe_format = 0;
      t->t1_format = 0x0c;
      break;
   /* the DDK's native RGB565 FBO: PBE 3 stores R5G6B5, twiddled with the
    * target's layout; T1 0x05 samples the same texel.  The shader
    * supplies the color dword in B, G, R, A byte order, as the DDK's clear
    * does for all of formats 0/1/3/4/5 (STATE.md §4, TEX.md §4) */
   case PIPE_FORMAT_B5G6R5_UNORM:
      /* (a PBE that stores BGRA8888 only: not a target) */
      if (screen->core->pbe_bgra_only)
         return false;
      t->pbe_format = 3;
      t->t1_format = 0x05;
      /* PBE 3 also stores the BGRA word as R5G6B5, but its dither moves a
       * channel by one 565 step: the array/MRT fragment_out cases compare
       * against an exact fixed-point reference (threshold 1/63 in G) and
       * dither put them one step over.  A render target must store the
       * value the shader wrote; dither belongs to scanout, not to FBOs
       * (sgx_frame.c's dither = !raw). */
      t->raw = true;
      break;
   case PIPE_FORMAT_R8_UNORM:   /* stored as RGBA8 (sgx_tex_bpp); the draws */
   case PIPE_FORMAT_R8G8_UNORM: /* write R (and G) alone (sgx_target_mask) */
      /* the SGX544's: B, G, R, A bytes, as its BGRA8888 targets (sgx544_tex_rt8) */
      if (sgx544_tex_rt8(&res->base)) {
         t->pbe_format = SGX544_PBE_FORMAT_VAL_BGRA8888;
         t->t1_format = SGX544_T1_FORMAT_VAL_RGBA8888;
         break;
      }
      FALLTHROUGH;
   case PIPE_FORMAT_R8G8B8A8_UNORM:
   case PIPE_FORMAT_R8G8B8X8_UNORM:
      t->pbe_format = 1;
      /* (0x0d swaps R and B against 0x0c: the PBE's order back; a
       * host-tiled core's are stored B, G, R, A: sgx_tex_rb_swap) */
      t->t1_format = sgx_tex_rb_swap(&res->base) ? 0x0c : 0x0d;
      break;
   /* integer: the program packs the word (rt_packed, sgx_program.c
    * pack_int_outputs), B, G, R, A bytes, which format 1 stores R, G, B, A;
    * written unchanged (no dither) */
   case PIPE_FORMAT_R8G8B8A8_UINT:
   case PIPE_FORMAT_R8G8B8A8_SINT:
   case PIPE_FORMAT_R8_UINT:
   case PIPE_FORMAT_R8_SINT:
   case PIPE_FORMAT_R8G8_UINT:
   case PIPE_FORMAT_R8G8_SINT:
      /* (the SGX544's program packs R, G, B, A bytes, stored as they are: sgx544_rt_bytes) */
      t->pbe_format = screen->core->usse == SGX_USSE2 ? SGX544_PBE_FORMAT_VAL_BGRA8888 : 1;
      t->t1_format = screen->core->usse == SGX_USSE2 ? SGX544_T1_FORMAT_VAL_RGBA8888 : 0x0d;
      t->raw = true;
      break;
   /* R32: the program's word is the value, which format 0 stores as it is;
    * RG32 and RGBA32 a plane a pass (the draw's rt_plane, begin_frame);
    * 16- and 10-bit integers the same, a word a channel
    * (sgx_tex_int_conv) */
   case PIPE_FORMAT_R16_UINT:
   case PIPE_FORMAT_R16_SINT:
   case PIPE_FORMAT_R16G16_UINT:
   case PIPE_FORMAT_R16G16_SINT:
   case PIPE_FORMAT_R16G16B16A16_UINT:
   case PIPE_FORMAT_R16G16B16A16_SINT:
   case PIPE_FORMAT_R10G10B10A2_UINT:
   case PIPE_FORMAT_R32_UINT:
   case PIPE_FORMAT_R32_SINT:
   case PIPE_FORMAT_R32G32_UINT:
   case PIPE_FORMAT_R32G32_SINT:
   case PIPE_FORMAT_R32G32B32A32_UINT:
   case PIPE_FORMAT_R32G32B32A32_SINT:
   case PIPE_FORMAT_R11G11B10_FLOAT: /* F32 planes (sgx_tex_f32_conv) */
   case PIPE_FORMAT_R10G10B10A2_UNORM:
   case PIPE_FORMAT_R16_UNORM:
   case PIPE_FORMAT_R16G16_UNORM:
   case PIPE_FORMAT_R16G16B16A16_UNORM:
   case PIPE_FORMAT_R32_FLOAT:
   case PIPE_FORMAT_R16_FLOAT:
   case PIPE_FORMAT_R32G32_FLOAT:
   case PIPE_FORMAT_R16G16_FLOAT:
   case PIPE_FORMAT_R32G32B32A32_FLOAT:
   case PIPE_FORMAT_R16G16B16A16_FLOAT:
   /* a depth texture's sampled copy, F32 words, which only the ZLS copy
    * renders into (sgx_zls_copy_gpu): GL never binds one as a color buffer */
   case PIPE_FORMAT_Z16_UNORM:
   case PIPE_FORMAT_Z24X8_UNORM:
   case PIPE_FORMAT_Z24_UNORM_S8_UINT:
   case PIPE_FORMAT_Z32_FLOAT:
   case PIPE_FORMAT_Z32_FLOAT_S8X24_UINT:
      t->pbe_format = 0;
      t->t1_format = SGX_TEXSTATE_FORMAT_F32;
      t->raw = true;
      break;
   default:
      return false;
   }
   /* (its samples leave the decoded copy for good: sgx_tex_srgb16) */
   res->targeted = true;
   if (res->texture && !sgxws_bo_valid(&res->bo))
      return false; /* no memory for it (sgx_tex544_rows_need) */
   if (res->texture) {
      unsigned w = u_minify(res->base.width0, level),
               h = u_minify(res->base.height0, level);
      /* A twiddled level one texel high (a 1D texture) is a plain row in
       * the sampler's layout (TEX.md section 1: the tiles are min(w, h)
       * square), but the PBE twiddles a destination by its clip width
       * (section 10) and would spread the row over a 16-high tile: it is
       * rendered linear instead, the same bytes for one row.  Other levels
       * with a side below 16 can't be rendered in the sampler's layout
       * either way (docs/GL3.md). */
      bool twiddled = sgx_tex_twiddled(&res->base, w, h) && h > 1;

      t->va = res->bo.va + sgx_tex_offset(&res->base, level, layer);
      t->stride = twiddled ? w : sgx_tex_target_pitch(&res->base, w, h);
      t->t1_layout = twiddled ? 0 : 3;
      /* a flat chain's level: rows of an even pitch, which the PBE takes
       * (pitch / 2 - 1) and the background object reads back strided */
      if (!twiddled && sgx_tex_flat_chain(&res->base))
         t->t1_layout = SGX_TEXSTATE_LAYOUT_STRIDED;
      /* F32 words (an R32 texture): rows of 32, strided, as it's sampled
       * (sgx_tex_words); a word chain's level as an RGBA8 one's, its words
       * loaded back through 0x0c (sgx_tex_word_chain) */
      if (sgx_tex_word_chain(&res->base))
         t->t1_format = 0x0c;
      else if (sgx_tex_word32(res->base.format))
         t->t1_layout = SGX_TEXSTATE_LAYOUT_STRIDED;
      sgxws_bo_prepare_target(screen->dev,
                              &res->bo); /* (the caller holds the lock) */
      res->rendered |= 1u << level;
      res->render_gen544++;
      sgx_tex544_rows_used(res);
      spares_stale(res); /* the render isn't in the spares */
      if (level == res->cube0_level)
         res->level0_gen++;
      target_load544(screen, res, w, h, t);
      return true;
   }
   if (!res->bo.va || !res->pitch || level || layer ||
       util_format_get_blocksize(res->base.format) != 4)
      return false;
   t->va = res->bo.va;
   t->stride = res->pitch;
   t->t1_layout = 6;
   target_load544(screen, res, res->base.width0, res->base.height0, t);
   return true;
}

/* ---------------------------------------------------------------- transfers */

/* Depth and stencil between the ZLS buffer, where renders keep them, and the
 * CPU copy, which maps, copies and blits see (docs/TEX.md section 7, "The
 * order of the stored depth").
 *
 * zls_index: where sample s of pixel (x, y) (the render's rows, top first)
 * of a render of w x h keeps its float32 depth, in words from the buffer's
 * start.  Tiles of 32 x 16 words, row-major over the padded width.  At 1
 * sample a tile is 32 x 16 pixels, word bits y0 x0 y1 x1 y2 x2 y3 x3 x4.  At
 * 4 the samples form one surface twice as wide and high (X = 2x + sx,
 * Y = 2y + sy, 2 * align(w, 32) wide), with tile bits y0 x1 y1 x2 y2 x3 y3
 * x0 x4.  Its stencil byte is at the same index, after the last depth
 * (sgxws_zls_pixels(w, h) * samples * 4 bytes in); FBOs and 16-bit depth
 * (stored as float32) use the same order (TEX.md section 7, H9).  A
 * host-tiled core (ht, one sample) keeps 32 x 32 blocks, row-major over the
 * padded width, each its rows in order (sgx530-host-tiling.md), and so does
 * the SGX544 (read on the tablet with tests/sgx_zls_layout.c: 24- and 16-bit
 * depth and the stencil, every pixel). Its order at 4x has not been read: a
 * guess, the samples as one surface in the same blocks. */
#define ZLS_HT_BLOCK 32u /* pixels a side */

static uint32_t
zls_index(bool ht, uint32_t w, uint32_t h, unsigned samples, uint32_t x,
          uint32_t y, unsigned s)
{
   uint32_t X = x, Y = y, across = align(w, 32) / 32, t;

   (void)h;
   if (samples > 1) {
      X = 2 * x + (s & 1);
      Y = 2 * y + (s >> 1);
      across *= 2;
   }
   if (ht)
      return ((Y / ZLS_HT_BLOCK) * across + X / ZLS_HT_BLOCK) * ZLS_HT_BLOCK * ZLS_HT_BLOCK +
             Y % ZLS_HT_BLOCK * ZLS_HT_BLOCK + X % ZLS_HT_BLOCK;
   t = ((Y >> 4) * across + (X >> 5)) * 512;
   uint32_t ix = X & 31, iy = Y & 15;
   uint32_t xlo = samples > 1 ? (ix >> 1 & 1) | (ix >> 2 & 1) << 1 |
                                   (ix >> 3 & 1) << 2
                              : (ix & 1) | (ix >> 1 & 1) << 1 |
                                   (ix >> 2 & 1) << 2;
   uint32_t x3 = samples > 1 ? ix & 1 : ix >> 3 & 1;

   return t | (iy & 1) | (xlo & 1) << 1 | (iy >> 1 & 1) << 2 |
          (xlo >> 1 & 1) << 3 | (iy >> 2 & 1) << 4 | (xlo >> 2 & 1) << 5 |
          (iy >> 3 & 1) << 6 | x3 << 7 | (ix >> 4 & 1) << 8;
}

/* the resource's ZLS buffer is in 32x32 blocks of rows, not Morton tiles
 * (zls_index) */
static bool
zls_ht(const struct sgx_resource *res)
{
   return !sgx_screen(res->base.screen)->core->zls_morton;
}

/* the pixels of a plane of the resource's ZLS buffer for a render of w x h: the SGX544 pads its rows
 * to 32 as a host-tiled core does (zls_target, sgx544_zls_setup), the SGX545 to 16 */
static uint32_t
zls_plane_pixels(const struct sgx_resource *res, uint32_t w, uint32_t h)
{
   return sgxws_zls_pixels(w, h, zls_ht(res));
}

/* before the CPU reads the ZLS buffer, which is idle: what a render left out of it because it was
 * one value all over (sgxws_zls_flat) */
void
sgx_resource_zls_unflatten(struct sgx_resource *res)
{
   size_t n = (size_t)zls_plane_pixels(res, res->zls_w, res->zls_h) * MAX2(res->zls_samples, 1);
   float *depth = (float *)res->zls.map;

   if (!res->zls_flat.on || !depth)
      return;
   for (size_t i = 0; i < n; i++)
      depth[i] = res->zls_flat.depth;
   memset(depth + n, 0, n);
   res->zls_flat.on = false;
}

/* SGX_DEPTH_COPY: how a rendered depth texture gets to be sampled on the SGX544, at one sample */
#define DEPTH_COPY_VAL_PIXELS 0 /* pixel by pixel, through the CPU copy */
#define DEPTH_COPY_VAL_ROWS   1 /* rows of blocks at a time, through the CPU copy */
#define DEPTH_COPY_VAL_DIRECT 2 /* straight from the ZLS buffer where that can be; ROWS otherwise */
DEBUG_GET_ONCE_NUM_OPTION(sgx_depth_copy, "SGX_DEPTH_COPY", DEPTH_COPY_VAL_DIRECT)

/* zls_read a row of a 32-pixel block at a time. The buffer is write-combined, so a load from it costs a
 * trip to the DRAM whatever its size */
static bool
zls_read_rows(struct sgx_resource *res, uint32_t w, uint32_t h)
{
   enum pipe_format f = res->base.format;
   const struct util_format_description *d = util_format_description(f);
   const bool has_z = util_format_has_depth(d), has_s = util_format_has_stencil(d);
   /* (a float depth, which the sampler has as such a word, is a float in the CPU copy) */
   const bool z24 = f == PIPE_FORMAT_Z24X8_UNORM || f == PIPE_FORMAT_Z24_UNORM_S8_UINT;
   const uint32_t *depth = (const uint32_t *)res->zls.map;
   const uint8_t *st = (const uint8_t *)res->zls.map +
                       (size_t)zls_plane_pixels(res, res->zls_w, res->zls_h) * sizeof(*depth);
   uint32_t *zr = malloc(w * sizeof(*zr));
   uint8_t *sr = malloc(w);

   if (!zr || !sr) {
      free(zr);
      free(sr);
      return false;
   }
   for (uint32_t y = 0; y < h; y++) {
      uint8_t *row = (uint8_t *)res->data + y * res->stride;

      sgx544_depth_row(depth, has_s ? st : NULL, res->zls_w, y, w, zr, sr);
      if (z24) {
         sgx544_z24_from_f32((uint32_t *)row, zr, w); /* (the stencil byte 0, written next) */
      } else if (has_z) {
         util_format_pack_z_float(f, row, (const float *)zr, w);
      }
      if (has_s)
         util_format_pack_s_8uint(f, row, sr, w);
   }
   free(zr);
   free(sr);
   return true;
}

/* the rows of a level's layer in the CPU copy and their stride */
static uint8_t *
zls_rows(struct sgx_resource *res, unsigned level, unsigned layer,
         size_t *stride)
{
   enum pipe_format f = res->base.format;

   *stride = level ? util_format_get_stride(f,
                                            u_minify(res->base.width0, level))
                   : res->stride;
   return (uint8_t *)res->data + res->level_offset[level] +
          (size_t)layer * *stride *
             util_format_get_nblocksy(f, u_minify(res->base.height0, level));
}

/* the CPU copy of the attached level and layer from the ZLS buffer, sample 0
 * (a 4x buffer's resolve: GL lets a depth/stencil resolve take any one
 * sample) */
static void
zls_read(struct sgx_resource *res)
{
   bool ht = zls_ht(res);
   enum pipe_format f = res->base.format;
   const struct util_format_description *d = util_format_description(f);
   /* the layout the render stored with, which is the surface's: a 4x render
    * over a 1-sample texture stored four samples a pixel and its resolve is
    * sample 0 (a depth resolve takes any one) */
   unsigned samples = res->zls_samples ? res->zls_samples
                                       : MAX2(res->base.nr_samples, 1);
   unsigned l = res->zls_level;
   uint32_t w = MIN2(res->zls_w, u_minify(res->base.width0, l)),
            h = MIN2(res->zls_h, u_minify(res->base.height0, l));
   size_t stride;
   uint8_t *rows = zls_rows(res, res->zls_level, res->zls_layer, &stride);
   size_t n = (size_t)zls_plane_pixels(res, res->zls_w, res->zls_h) * samples;
   bool hz = util_format_has_depth(d), hs = util_format_has_stencil(d);
   float *depth = NULL;
   uint8_t *st = NULL;
   float *zr = malloc(sizeof(float) * w);
   uint8_t *sr = malloc(w);

   sgx_resource_zls_unflatten(res);
   /* SGX544: level 0's rows straight from the buffer's words (zls_read_rows) */
   if (samples == 1 && sgx_screen(res->base.screen)->core->usse == SGX_USSE2 && !l &&
       !res->zls_layer && debug_get_option_sgx_depth_copy() != DEPTH_COPY_VAL_PIXELS &&
       zls_read_rows(res, w, h))
      goto out;
   /* The ZLS buffer is write-combined, so every CPU read of it is a bus
    * read of its own: each plane the format has is copied out in one go
    * (16 bytes a read) and decoded from there, not a word at a time. */
   depth = hz ? malloc(n * 4) : NULL;
   st = hs ? malloc(n) : NULL;
   if ((hz && !depth) || (hs && !st) || !zr || !sr)
      goto out;
   if (hz)
      memcpy(depth, res->zls.map, n * 4);
   if (hs)
      memcpy(st, (const uint8_t *)res->zls.map + n * 4, n);
   for (uint32_t y = 0; y < h; y++) {
      uint8_t *row = rows + y * stride;

      for (uint32_t x = 0; x < w; x++) {
         uint32_t i = zls_index(ht, res->zls_w, res->zls_h, samples, x, y, 0);

         if (hz)
            zr[x] = depth[i];
         if (hs)
            sr[x] = st[i];
      }
      if (hz)
         util_format_pack_z_float(f, row, zr, w);
      if (hs)
         util_format_pack_s_8uint(f, row, sr, w);
   }
out:
   free(depth);
   free(st);
   free(zr);
   free(sr);
}

/* the ZLS buffer from the CPU copy of the attached level and layer, every
 * sample, laid out for a render of the level's size, which then loads it
 * (zls_target).  box: the part the CPU wrote, alone, into a buffer already in
 * that layout: the rest keeps the render's float32 depth, which a Z16 or Z24
 * copy would round (a blit's 0.5 read back as 32768 / 65535 passed a later
 * GL_LESS at 0.5) */
static int
zls_write(struct sgx_context *ctx, struct sgx_resource *res,
          const struct pipe_box *box)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   enum pipe_format f = res->base.format;
   const struct util_format_description *d = util_format_description(f);
   unsigned samples = MAX2(res->base.nr_samples, 1);
   uint32_t w = u_minify(res->base.width0, res->zls_level),
            h = u_minify(res->base.height0, res->zls_level);
   size_t stride;
   const uint8_t *rows =
      zls_rows(res, res->zls_level, res->zls_layer, &stride);
   bool ht = zls_ht(res);
   uint32_t bytes = align(zls_plane_pixels(res, w, h) * 5 * samples, 4096);
   bool fresh = false;

   simple_mtx_lock(&screen->lock);
   /* the renders that load or store it are done first */
   if (screen->hw && res->use_seq == sgxws_next_seq(screen->hw))
      sgxws_flush(screen->hw, 0);
   if (screen->hw)
      sgxws_wait_idle(screen->hw, 2000);
   if (sgxws_bo_valid(&res->zls) && res->zls_bytes < bytes)
      sgxws_bo_free(screen->dev, &res->zls);
   if (!sgxws_bo_valid(&res->zls)) {
      if (sgxws_bo_alloc(screen->dev, &res->zls, SGXWS_MEM_ZLS, bytes,
                         0x1000)) {
         simple_mtx_unlock(&screen->lock);
         return -ENOMEM;
      }
      res->zls_bytes = bytes;
      fresh = true;
   }
   simple_mtx_unlock(&screen->lock);

   bool part = box && !fresh && res->zls_w == w && res->zls_h == h &&
               res->zls_samples == samples && !res->zls_invalid;
   /* (a write to another layer leaves the attached one as it is) */
   bool none = part && ((int)res->zls_layer < box->z ||
                        (int)res->zls_layer >= box->z + box->depth);
   uint32_t x0 = part ? MIN2((uint32_t)MAX2(box->x, 0), w) : 0,
            y0 = part ? MIN2((uint32_t)MAX2(box->y, 0), h) : 0,
            x1 = part ? MIN2((uint32_t)MAX2(box->x + box->width, 0), w) : w,
            y1 = part ? MIN2((uint32_t)MAX2(box->y + box->height, 0), h) : h;
   uint32_t n = x1 > x0 && !none ? x1 - x0 : 0;
   /* a part over a buffer a render left one value all over: the rest written out first */
   if (part && !none)
      sgx_resource_zls_unflatten(res);
   float *depth = (float *)res->zls.map;
   uint8_t *st = (uint8_t *)res->zls.map + zls_plane_pixels(res, w, h) * samples * 4;
   float *zr = malloc(sizeof(float) * MAX2(n, 1));
   uint8_t *sr = malloc(MAX2(n, 1));

   for (uint32_t y = y0; y < y1 && n && zr && sr; y++) {
      const uint8_t *row = rows + y * stride + util_format_get_stride(f, x0);

      if (util_format_has_depth(d))
         util_format_unpack_z_float(f, zr, row, n);
      else
         for (uint32_t x = 0; x < n; x++)
            zr[x] = 1.0f;
      if (util_format_has_stencil(d))
         util_format_unpack_s_8uint(f, sr, row, n);
      else
         memset(sr, 0, n);
      for (unsigned s = 0; s < samples; s++)
         for (uint32_t x = 0; x < n; x++) {
            uint32_t i = zls_index(ht, w, h, samples, x0 + x, y, s);

            depth[i] = zr[x];
            st[i] = sr[x];
         }
   }
   free(zr);
   free(sr);
   res->zls_w = w;
   res->zls_h = h;
   res->zls_samples = samples;
   res->zls_stored = false;
   res->zls_sampled = false;
   res->zls_flat.on = false;
   /* (a part leaves the rest as new as it was) */
   if (!part)
      res->zls_newest = true;
   return 0;
}

/* The ZLS buffer a render stored, laid out for another sample count: what a
 * render at that count loads then reads.  The PBE resolves color, not depth,
 * so a 4x render over a 1-sample depth texture leaves four samples a pixel in
 * the buffer while the texture keeps one: 4 -> 1 writes sample 0 (a depth
 * resolve takes any one sample) and 1 -> 4 replicates the pixel to its four.
 * The caller has the buffer idle; false leaves it as it was. */
bool
sgx_resource_zls_recount(struct sgx_resource *res, unsigned from, unsigned to,
                         uint32_t w, uint32_t h)
{
   bool ht = zls_ht(res);
   uint32_t px = zls_plane_pixels(res, w, h);
   size_t bytes = (size_t)px * 5 * to;
   const float *depth = (const float *)res->zls.map;
   const uint8_t *st = (const uint8_t *)res->zls.map + (size_t)px * from * 4;
   uint8_t *buf;

   if (!res->zls.map || from == to || !w || !h)
      return false;
   if (!(buf = malloc(bytes)))
      return false;
   sgx_resource_zls_unflatten(res);
   for (uint32_t i = 0; i < px * to; i++)
      ((float *)buf)[i] = 1.0f; /* the padding: far */
   memset(buf + (size_t)px * to * 4, 0, (size_t)px * to);
   for (uint32_t y = 0; y < h; y++)
      for (uint32_t x = 0; x < w; x++) {
         uint32_t i = zls_index(ht, w, h, from, x, y, 0);

         for (unsigned s = 0; s < to; s++) {
            uint32_t j = zls_index(ht, w, h, to, x, y, s);

            memcpy(buf + 4 * (size_t)j, depth + i, 4);
            buf[(size_t)px * to * 4 + j] = st[i];
         }
      }
   memcpy(res->zls.map, buf, bytes);
   free(buf);
   return true;
}

/* a 24-bit depth texture of the SGX544's that renders store into too (SGX_DEPTH_RT_TEXTURE) */
static bool
sgx544_depth_target_sampled(const struct sgx_resource *res)
{
   return sgx_screen(res->base.screen)->core->usse == SGX_USSE2 && res->texture &&
          (res->base.bind & PIPE_BIND_DEPTH_STENCIL) && sgx544_tex_is_z24(res->base.format);
}

/* SGX_DEPTH_RAW: 0 off, or the width in texels of the image a depth texture's ZLS buffer is sampled as */
#define DEPTH_RAW_VAL_OFF         0
#define DEPTH_RAW_WIDTH_ONE_BLOCK 1024u /* a block of 32 x 32 a row */
#define DEPTH_RAW_WIDTH_TWO       2048u /* two of them */
#define DEPTH_RAW_WIDTH_FOUR      4096u /* four: a target past 2048 x 2048 (3072 x 3072 is 4608 rows of two) */
DEBUG_GET_ONCE_NUM_OPTION(sgx_depth_raw, "SGX_DEPTH_RAW", DEPTH_RAW_VAL_OFF)
/* SGX_DEPTH_RAW_DUMP: a file the CPU's view of that image is written to when a map reads the depth */
DEBUG_GET_ONCE_OPTION(sgx_depth_raw_dump, "SGX_DEPTH_RAW_DUMP", NULL)

bool
sgx_resource_zls_image(const struct sgx_resource *res, struct sgx_zls_image *img)
{
   const unsigned width = debug_get_option_sgx_depth_raw();

   if (width != DEPTH_RAW_WIDTH_ONE_BLOCK && width != DEPTH_RAW_WIDTH_TWO && width != DEPTH_RAW_WIDTH_FOUR)
      return false;
   if (!sgx544_depth_target_sampled(res) || !sgxws_bo_valid(&res->zls) || !res->zls_w ||
       res->zls_samples > 1 || res->base.target != PIPE_TEXTURE_2D || res->base.array_size > 1)
      return false;
   img->va = res->zls.va;
   img->w = width;
   img->h = DIV_ROUND_UP(zls_plane_pixels(res, res->zls_w, res->zls_h), width);
   return true;
}

/* SGX_DEPTH_INPLACE: a pixel program reads a rendered depth texture where the render stored it */
#define DEPTH_INPLACE_VAL_OFF 0 /* from the sampled copy (SGX_DEPTH_COPY), as before */
#define DEPTH_INPLACE_VAL_ON  1
#define DEPTH_INPLACE_VAL_TWO 2 /* a test's: the image two blocks a row whatever its height */
DEBUG_GET_ONCE_NUM_OPTION(sgx_depth_inplace, "SGX_DEPTH_INPLACE", DEPTH_INPLACE_VAL_ON)
/* SGX_DEPTH_PCF: LINEAR depth textures are filtered (SGX_DEPTH_PCF_VAL_*), by default in the shared form (GL
 * asks a LINEAR depth read to be filtered; job-pcf: right on the hardware, 22% cheaper than TAPS). At 0 a LINEAR one gives its
 * nearest texel, as the sampled copy's bytes always did */
DEBUG_GET_ONCE_NUM_OPTION(sgx_depth_pcf, "SGX_DEPTH_PCF", SGX_DEPTH_PCF_VAL_DEFAULT)

unsigned
sgx_depth_taps_mode(void)
{
   const int64_t v = debug_get_option_sgx_depth_pcf();

   return v < SGX_DEPTH_PCF_VAL_OFF || v > SGX_DEPTH_PCF_VAL_SHARED ? SGX_DEPTH_PCF_VAL_TAPS : (unsigned)v;
}

bool
sgx_depth_taps_on(void)
{
   return sgx_depth_taps_mode() != SGX_DEPTH_PCF_VAL_OFF;
}

static void
zls_image_dump(struct sgx_resource *res)
{
   const char *name = debug_get_option_sgx_depth_raw_dump();
   struct sgx_zls_image img;
   FILE *f;

   if (!name || !sgx_resource_zls_image(res, &img))
      return;
   sgx_resource_zls_unflatten(res);
   if (!(f = fopen(name, "wb")))
      return;
   fwrite(res->zls.map, sizeof(uint32_t), (size_t)img.w * img.h, f);
   fclose(f);
}

/* the frame that stores into the ZLS buffer is submitted */
static void
zls_kick(struct sgx_context *ctx, struct sgx_resource *res)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);

   if (ctx->recording_zs == res && sgx_recording(ctx))
      sgx_flush_frame(ctx);
   simple_mtx_lock(&screen->lock);
   /* (not use_seq: a frame that only reads the buffer goes on) */
   if (screen->hw && res->zls_seq == sgxws_next_seq(screen->hw))
      sgxws_flush(screen->hw, 0);
   simple_mtx_unlock(&screen->lock);
}

/* the address of an image that is depth 0 or 1 all over (SGX_DEPTH_FLAT_SIDE), 0 without memory for it */
static uint32_t
flat_depth_va(struct sgx_context *ctx, bool far)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   const uint32_t bytes = SGX_DEPTH_FLAT_WORDS * sizeof(float);

   if (!sgxws_bo_valid(&ctx->flat_depth)) {
      simple_mtx_lock(&screen->lock);
      const int e = sgxws_bo_alloc(screen->dev, &ctx->flat_depth, SGXWS_MEM_TEXTURE, 2 * bytes, 0x1000);

      simple_mtx_unlock(&screen->lock);
      if (e || !ctx->flat_depth.map) {
         memset(&ctx->flat_depth, 0, sizeof(ctx->flat_depth));
         return 0;
      }
      for (unsigned i = 0; i < 2 * SGX_DEPTH_FLAT_WORDS; i++)
         ((float *)ctx->flat_depth.map)[i] = i < SGX_DEPTH_FLAT_WORDS ? 0.0f : 1.0f;
   }
   return ctx->flat_depth.va + (far ? bytes : 0);
}

/* Not in place, but from the sampled copy: a texture whose copy has the newest depth already (an uploaded
 * one), a 4x render's samples, levels, a depth buffer that the framebuffer drawn into writes (its tiles are
 * stored while others are still shaded), and one value all over that is neither 0 nor 1. */
bool
sgx_resource_depth_inplace(struct sgx_context *ctx, struct sgx_resource *res, struct sgx_depth_inplace *d,
                           uint32_t *va, bool *flat)
{
   const long on = debug_get_option_sgx_depth_inplace();
   const uint32_t w = res->base.width0, h = res->base.height0;
   unsigned width = on == DEPTH_INPLACE_VAL_TWO ? DEPTH_RAW_WIDTH_TWO : DEPTH_RAW_WIDTH_ONE_BLOCK;

   if (on == DEPTH_INPLACE_VAL_OFF || debug_get_option_sgx_depth_raw() != DEPTH_RAW_VAL_OFF ||
       !sgx544_depth_target_sampled(res) || !sgxws_bo_valid(&res->zls) || res->zls_w < w || res->zls_h < h ||
       res->zls_samples > 1 || res->base.target != PIPE_TEXTURE_2D || res->base.array_size > 1 ||
       res->base.last_level || ctx->framebuffer.zsbuf.texture == &res->base ||
       !((res->zls_stored && !res->zls_sampled) || res->zls_unsampled))
      return false;
   const uint32_t pixels = zls_plane_pixels(res, res->zls_w, res->zls_h);

   /* as narrow as the texture word's height lets it be */
   if (DIV_ROUND_UP(pixels, width) > SGX544_T1_SIZE_MAX)
      width = DEPTH_RAW_WIDTH_TWO;
   if (DIV_ROUND_UP(pixels, width) > SGX544_T1_SIZE_MAX)
      width = DEPTH_RAW_WIDTH_FOUR;
   if (DIV_ROUND_UP(pixels, width) > SGX544_T1_SIZE_MAX)
      return false;
   zls_kick(ctx, res);
   *d = (struct sgx_depth_inplace){
      .size = {w, h},
      .across = DIV_ROUND_UP(res->zls_w, ZLS_HT_BLOCK),
      .image = {width, DIV_ROUND_UP(pixels, width)},
   };
   *flat = res->zls_flat.on; /* (known once the render is submitted) */
   if (*flat && res->zls_flat.depth != 0.0f && res->zls_flat.depth != 1.0f)
      return false;
   *va = *flat ? flat_depth_va(ctx, res->zls_flat.depth != 0.0f) : res->zls.va;
   return *va != 0;
}

/* the renders that store into the ZLS buffer are done */
static void
zls_settle(struct sgx_context *ctx, struct sgx_resource *res)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);

   if (ctx->recording_zs == res && sgx_recording(ctx))
      sgx_flush_frame(ctx);
   simple_mtx_lock(&screen->lock);
   if (screen->hw && res->use_seq == sgxws_next_seq(screen->hw))
      sgxws_flush(screen->hw, 0);
   if (screen->hw)
      sgxws_wait_idle(screen->hw, 2000);
   simple_mtx_unlock(&screen->lock);
}

/* before a map of a depth/stencil buffer: what renders stored is brought
 * into the CPU copy */
static void
zls_sync_for_map(struct sgx_context *ctx, struct sgx_resource *res)
{
   if (!res->zls_stored || !res->zls.map || !res->data || !res->zls_w)
      return;
   zls_settle(ctx, res);
   zls_image_dump(res);
   zls_read(res);
   res->zls_stored = false;
   /* (a GPU copy already gave the sampled copy what the CPU copy now has) */
   res->zls_unsampled = res->texture && !res->zls_sampled;
   res->zls_sampled = false;
}

/* The CPU about to read res's texels where they are (the CPU copy, or a
 * render target's own rows): what renders wrote into it, there first (as a
 * map's write brings it up).  The SGX530's vertex textures (sgx_draw530.c) */
void
sgx_resource_cpu_current(struct sgx_context *ctx, struct sgx_resource *res)
{
   struct pipe_resource *prsc = &res->base;

   if (prsc->target == PIPE_BUFFER)
      return;
   if (ctx->vol_target == prsc)
      sgx_resource_vol_store(ctx);
   if (res->bo.va && !res->texture) {
      sgx_flush_resource_writes(ctx, res);
      if (sgxws_bo_wait(&res->bo, 2000))
         fprintf(stderr, "sgx: a render into a sampled buffer did not finish\n");
   }
   if (res->texture && res->rendered) {
      sgx_flush_resource_writes(ctx, res);
      if (sgxws_bo_wait(&res->bo, 2000))
         fprintf(stderr, "sgx: a render into a sampled texture did not finish\n");
      res->stale &= ~res->rendered;
      u_foreach_bit (l, res->rendered)
         sgx_tex_decode_level(res, l);
      res->rendered = 0;
   }
   /* and the levels a direct write put on the device alone */
   if (res->texture && res->stale)
      stale_catch_up(res, res->stale);
   if (util_format_is_depth_or_stencil(prsc->format))
      zls_sync_for_map(ctx, res);
}

static void *
sgx_transfer_map(struct pipe_context *pctx, struct pipe_resource *prsc,
                 unsigned level, unsigned usage, const struct pipe_box *box,
                 struct pipe_transfer **out)
{
   struct sgx_context *ctx = sgx_context(pctx);
   struct sgx_resource *res = sgx_resource(prsc);
   struct sgx_transfer *trans;
   struct pipe_transfer *ptrans;
   uint8_t *base;
   uint32_t stride;

   /* a held clear of it (sgx_draw.c), or of it as a depth/stencil buffer */
   if (prsc->target != PIPE_BUFFER)
      sgx_lazy_apply(ctx, res);
   /* a volume whose layer the framebuffer renders into: what was rendered
    * there goes into the layer first */
   if (ctx->vol_target == prsc && !(usage & PIPE_MAP_UNSYNCHRONIZED))
      sgx_resource_vol_store(ctx);
   /* A render target the frame being recorded writes: the CPU sees it once
    * the render is done.  Everything else is either CPU memory or idle (the
    * driver waits for every render). */
   if (res->bo.va && !res->texture && !(usage & PIPE_MAP_UNSYNCHRONIZED)) {
      uint64_t t;

      ctx->stats.fl_read += ctx->recording == res;
      if (ctx->recording == res)
         SGX_DBG(
            SYNC,
            "readback ends the render into %s %ux%u (map usage %#x, box %d,%d %dx%d)\n",
            util_format_short_name(prsc->format), prsc->width0, prsc->height0,
            usage, box->x, box->y, box->width, box->height);
      t = ctx->stats.on ? os_time_get_nano() : 0;
      sgx_flush_resource_writes(ctx, res);
      /* and the renders already submitted into it */
      if (sgxws_bo_wait(&res->bo, 2000))
         fprintf(stderr, "sgx: a render into a mapped buffer did not finish\n");
      if (ctx->stats.on)
         ctx->stats.rtmap_ns += os_time_get_nano() - t;
   }
   /* A texture the GPU rendered into: the CPU copy catches up first.  A read
    * (piglit's probes, glReadPixels) brings up only the box it covers and the
    * level stays rendered; a write brings up every level rendered into, as
    * the unmap and the second copy work from the CPU copy. */
   if (res->texture && res->rendered && !(usage & PIPE_MAP_UNSYNCHRONIZED) &&
       ((usage & PIPE_MAP_WRITE) || (res->rendered & 1u << level))) {
      uint64_t t;

      ctx->stats.fl_read += ctx->recording == res;
      if (ctx->recording == res)
         SGX_DBG(
            SYNC,
            "readback ends the render into %s %ux%u (map usage %#x, box %d,%d %dx%d)\n",
            util_format_short_name(prsc->format), prsc->width0, prsc->height0,
            usage, box->x, box->y, box->width, box->height);
      sgx_flush_resource_writes(ctx, res);
      {
         uint64_t w0 = (sgx_drv_debug & SGX_DEBUG_SYNC) ? os_time_get_nano() : 0;
         int we = sgxws_bo_wait(&res->bo, 2000);

         if (we)
            fprintf(stderr,
                    "sgx: a render into a mapped texture did not finish\n");
         SGX_DBG(SYNC,
                 "texture readback %s %ux%u level %u box %d,%d %dx%d: bo va %#x, rendered %#x, recording %s, waited %.3f ms (rc %d)\n",
                 util_format_short_name(prsc->format), prsc->width0,
                 prsc->height0, level, box->x, box->y, box->width,
                 box->height, (unsigned)res->bo.va, res->rendered,
                 sgx_recording(ctx) == res ? "this" : "other",
                 (os_time_get_nano() - w0) / 1e6, we);
      }
      t = ctx->stats.on ? os_time_get_nano() : 0;
      if (usage & PIPE_MAP_WRITE) {
         res->stale &= ~res->rendered;
         u_foreach_bit (l, res->rendered) {
            sgx_tex_decode_level(res, l);
            ctx->stats.rb_bytes += (uint64_t)util_format_get_stride(
                                      prsc->format, u_minify(prsc->width0, l)) *
                                   u_minify(prsc->height0, l) *
                                   prsc->array_size;
         }
         res->rendered = 0;
      } else {
         for (int z = box->z; z < box->z + box->depth; z++)
            sgx_tex_decode_box(res, level, z, box->x, box->y,
                               box->x + box->width, box->y + box->height);
         ctx->stats.rb_bytes +=
            (uint64_t)util_format_get_stride(prsc->format, box->width) *
            box->height * box->depth;
         /* all of the level: the CPU copy has it now, so the write map of
          * the mipmap level made from it doesn't read it again (#699) */
         if (whole_level(res, level, box) && !box->z &&
             box->depth == (int)util_num_layers(prsc, level)) {
            res->rendered &= ~(1u << level);
            res->stale &= ~(1u << level);
         }
      }
      if (ctx->stats.on)
         ctx->stats.rb_ns += os_time_get_nano() - t;
   }
   /* A level a direct write left on the device alone: the box comes back
    * into the CPU copy, unless the map is to overwrite it */
   if (res->texture && (res->stale >> level & 1) &&
       !(res->rendered >> level & 1) &&
       !((usage & PIPE_MAP_WRITE) && !(usage & PIPE_MAP_READ) &&
         (usage & (PIPE_MAP_DISCARD_RANGE | PIPE_MAP_DISCARD_WHOLE_RESOURCE)))) {
      uint64_t t = ctx->stats.on ? os_time_get_nano() : 0;

      sgx_tex_decode_box(res, level, 0, box->x, box->y, box->x + box->width,
                         box->y + box->height);
      if (whole_level(res, level, box))
         res->stale &= ~(1u << level);
      if (ctx->stats.on) {
         ctx->stats.rb_ns += os_time_get_nano() - t;
         ctx->stats.rb_bytes += (uint64_t)box->width * box->height * 4;
      }
   }
   /* A depth/stencil buffer's renders keep their results in its ZLS buffer:
    * the CPU copy catches up from it (the attached level's) */
   if (util_format_is_depth_or_stencil(prsc->format) &&
       level == res->zls_level && prsc->target != PIPE_BUFFER &&
       !(usage & PIPE_MAP_UNSYNCHRONIZED) &&
       !(usage & PIPE_MAP_DISCARD_WHOLE_RESOURCE))
      zls_sync_for_map(ctx, res);
   /* A texture write lands in the CPU copy; the unmap puts it on the device
    * copy, or on a second one when a render may still sample the first
    * (tex_write) */

   trans = slab_zalloc(&ctx->transfer_pool);
   if (!trans)
      return NULL;
   ptrans = &trans->base;
   pipe_resource_reference(&ptrans->resource, prsc);
   ptrans->level = level;
   ptrans->usage = usage;
   ptrans->box = *box;

   if (prsc->target == PIPE_BUFFER) {
      if (usage & PIPE_MAP_WRITE) {
         res->gen++; /* the vertex cache's copies of it are stale */
         res->write_maps++;
         res->written_ns = os_time_get_nano();
         /* a device copy a render may still read is left to it; the next
          * draw makes another (an unsynchronized write promises to miss
          * what renders read, and goes in at the unmap). Not polled: a
          * slab entry costs less than asking the kernel */
         if (sgxws_bo_valid(&res->vbo) && !(usage & PIPE_MAP_UNSYNCHRONIZED)) {
            struct sgx_screen *screen = sgx_screen(pctx->screen);

            /* bytes no kick still reads stay in it: glBufferSubData of a
             * vertex ring's next stretch copied all of the buffer anew
             * every call (#72) */
            simple_mtx_lock(&screen->lock);
            if (screen->hw && !sgxws_seq_known_done(screen->hw, res->vbo_seq) &&
                ((usage & PIPE_MAP_DISCARD_WHOLE_RESOURCE) ||
                 (sgx_drv_debug & SGX_DEBUG_NO_SUBDATA_KEEP) ||
                 ((uint32_t)box->x < res->vbo_rd_hi &&
                  (uint32_t)(box->x + box->width) > res->vbo_rd_lo)))
               vbo_release(screen, res);
            simple_mtx_unlock(&screen->lock);
         }
      }
      ptrans->stride = 0;
      ptrans->layer_stride = 0;
      *out = ptrans;
      if (sgx_nosubmit() && ((usage & PIPE_MAP_READ) || !(usage & PIPE_MAP_WRITE)))
         memset((uint8_t *)res->data + box->x, 0, box->width);
      return (uint8_t *)res->data + box->x;
   }

   stride = level ? util_format_get_stride(prsc->format,
                                           u_minify(prsc->width0, level))
                  : res->stride;
   base = res->bo.map && !res->texture ? (uint8_t *)res->bo.map
                                       : (uint8_t *)res->data;
   /* an imported video plane starts plane_offset bytes into its dma-buf */
   if (res->bo.map && !res->texture)
      base += res->plane_offset;
   base += level_offset(prsc, res->stride, level);
   ptrans->stride = stride;
   ptrans->layer_stride =
      (uintptr_t)stride *
      util_format_get_nblocksy(prsc->format, u_minify(prsc->height0, level));
   *out = ptrans;
   uint8_t *ptr = base + box->z * ptrans->layer_stride +
                  util_format_get_nblocksy(prsc->format, box->y) * stride +
                  util_format_get_stride(prsc->format, box->x);

   if (sgx_nosubmit() && ((usage & PIPE_MAP_READ) || !(usage & PIPE_MAP_WRITE))) {
      unsigned row_bytes = util_format_get_stride(prsc->format, box->width);
      unsigned rows = util_format_get_nblocksy(prsc->format, box->height);

      for (int z = 0; z < box->depth; z++)
         for (unsigned r = 0; r < rows; r++)
            memset(ptr + z * ptrans->layer_stride + (size_t)r * stride, 0, row_bytes);
   }
   return ptr;
}

static void
spare_dirty_add(struct sgx_tex_copy *sp, unsigned level, unsigned layer,
                unsigned x0, unsigned y0, unsigned x1, unsigned y1)
{
   if (sp->n_dirty == SGX_ALT_ALL)
      return;
   /* a box it already owes, or one inside it (a lightmap page updated at
    * the same place every draw), costs nothing more */
   for (unsigned i = 0; i < sp->n_dirty; i++)
      if (sp->dirty[i].level == level && sp->dirty[i].layer == layer &&
          sp->dirty[i].x0 <= x0 && sp->dirty[i].y0 <= y0 &&
          sp->dirty[i].x1 >= MIN2(x1, 0xffff) && sp->dirty[i].y1 >= MIN2(y1, 0xffff))
         return;
   if (sp->n_dirty == ARRAY_SIZE(sp->dirty)) {
      sp->n_dirty = SGX_ALT_ALL;
      return;
   }
   sp->dirty[sp->n_dirty].level = level;
   sp->dirty[sp->n_dirty].layer = layer;
   sp->dirty[sp->n_dirty].x0 = x0;
   sp->dirty[sp->n_dirty].y0 = y0;
   sp->dirty[sp->n_dirty].x1 = MIN2(x1, 0xffff);
   sp->dirty[sp->n_dirty].y1 = MIN2(y1, 0xffff);
   sp->n_dirty++;
}

/* A texture's spares stay within 8 MiB: 15 for a lightmap page, 8 for a
 * 1 MiB atlas updated 8 times a frame (a version each draw samples); one
 * for a texture of 2 MiB or more, as a second cost a 4 MiB video's frames
 * 3% (sgx_perfmicro busy-video); and all textures' within
 * SGX_SPARE_BYTES_MAX */
#define SGX_SPARE_BYTES_MAX (64ull << 20)

static unsigned
sgx_tex_spares_max(struct sgx_resource *res)
{
   size_t size = align(MAX2(sgx_tex_size(&res->base), 1), 4096);

   if (size >= (2u << 20))
      return 1;
   return CLAMP((8u << 20) / size, 1, SGX_TEX_SPARES_MAX);
}

/* an idle spare, a new one, or none (all busy and no room for another) */
static struct sgx_tex_copy *
spare_get(struct sgx_context *ctx, struct sgx_resource *res, uint32_t done)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   struct sgx_tex_copy *sp;

   /* a shared buffer is one BO another device holds (and D6's flags are on
    * it): never swapped for a spare (none is a texture today) */
   if (res->shared)
      return NULL;
   /* a texture rendered into and not read back (an unsynchronized map
    * skips the catch-up): its device copy has what the CPU copy lacks, and
    * the frame recording into it holds &res->bo (sgxws_target_bo) */
   if (res->rendered || sgx_recording(ctx) == res)
      return NULL;
   for (unsigned i = 0; i < res->n_spares; i++)
      if (!sgxws_seq_after(res->spare[i].use_seq, done))
         return &res->spare[i];
   if (res->n_spares == sgx_tex_spares_max(res) ||
       (res->n_spares &&
        p_atomic_read(&screen->spare_bytes) +
              align(MAX2(sgx_tex_size(&res->base), 1), 4096) >
           SGX_SPARE_BYTES_MAX))
      return NULL;
   if (!res->spare) {
      res->spare = calloc(SGX_TEX_SPARES_MAX, sizeof(*res->spare));
      if (!res->spare)
         return NULL;
   }
   sp = &res->spare[res->n_spares];
   simple_mtx_lock(&screen->lock);
   if (sgxws_bo_alloc(screen->dev, &sp->bo, SGXWS_MEM_TEXTURE,
                      align(MAX2(sgx_tex_size(&res->base), 1), 4096), 0x1000)) {
      memset(&sp->bo, 0, sizeof(sp->bo));
      simple_mtx_unlock(&screen->lock);
      return NULL;
   }
   simple_mtx_unlock(&screen->lock);
   p_atomic_add(&screen->spare_bytes,
                (int64_t)align(MAX2(sgx_tex_size(&res->base), 1), 4096));
   sp->use_seq = 0;
   sp->n_dirty = SGX_ALT_ALL;
   res->n_spares++;
   return sp;
}

/* the box x0..x1, y0..y1 of a level and layer holds all of the dirty box d */
static bool
box_covers(const struct sgx_tex_box *d, unsigned level, unsigned layer, unsigned x0, unsigned y0,
           unsigned x1, unsigned y1)
{
   return d->level == level && d->layer == layer && x0 <= d->x0 && y0 <= d->y0 &&
          x1 >= d->x1 && y1 >= d->y1;
}

/* the box is all there is of the texture */
static bool
box_is_texture(const struct sgx_resource *res, unsigned x0, unsigned y0, unsigned x1, unsigned y1)
{
   const struct pipe_resource *prsc = &res->base;

   return !prsc->last_level && prsc->target == PIPE_TEXTURE_2D && prsc->depth0 == 1 &&
          prsc->array_size == 1 && !x0 && !y0 && x1 >= prsc->width0 && y1 >= prsc->height0;
}

/* the sampled copy can be made straight from the ZLS buffer: a 24-bit depth texture of one level that a
 * render of its size, or a larger one, stored at one sample */
static bool
zls_direct_ok(const struct sgx_resource *res)
{
   const uint32_t w = res->base.width0, h = res->base.height0;

   return debug_get_option_sgx_depth_copy() == DEPTH_COPY_VAL_DIRECT && res->zls_stored &&
          sgx_tex544_layout(&res->base) && sgx544_tex_is_z24(res->base.format) &&
          box_is_texture(res, 0, 0, w, h) && MIN2(w, h) >= SGX544_DEPTH_BLOCK && res->zls_samples <= 1 &&
          res->zls_w >= w && res->zls_h >= h && sgxws_bo_valid(&res->bo) && !res->rendered &&
          !res->shared && !(sgx_drv_debug2 & (SGX_DEBUG2_NO_ROWS_COPIES | SGX_DEBUG2_TEX_COPY_INPLACE));
}

static bool
zls_encode(struct sgx_resource *res)
{
   uint32_t flat;

   memcpy(&flat, &res->zls_flat.depth, sizeof(flat));
   return sgx544_tex_encode_depth((uint8_t *)res->bo.map, res->base.width0, res->base.height0,
                                  res->zls_flat.on ? NULL : (const uint32_t *)res->zls.map, res->zls_w, flat);
}

/* every copy busy: the spare the GPU frees first, once it has (the frame
 * being recorded sent first when it samples that one), rather than every
 * render waited for; NULL when the texture takes no spares */
static struct sgx_tex_copy *
spare_wait(struct sgx_context *ctx, struct sgx_resource *res)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);
   struct sgx_tex_copy *sp = NULL;
   int e;

   if (res->shared || res->rendered || sgx_recording(ctx) == res)
      return NULL;
   for (unsigned i = 0; i < res->n_spares; i++)
      if (!sp || sgxws_seq_after(sp->use_seq, res->spare[i].use_seq))
         sp = &res->spare[i];
   if (!sp)
      return NULL;
   if (sp->use_seq == sgxws_next_seq(ctx->hw))
      sgx_flush_frame(ctx);
   simple_mtx_lock(&screen->lock);
   e = sgxws_wait_seq(ctx->hw, sp->use_seq, 2000);
   simple_mtx_unlock(&screen->lock);
   if (e) {
      fprintf(stderr, "sgx: a render sampling a texture did not finish\n");
      return NULL;
   }
   return sp;
}

/*
 * A write to a texture's level box (already in the CPU copy, or rows stride
 * bytes apart: sgx_texture_subdata) onto the device copy.  An application
 * that animates sprites of a texture atlas updates it while the frames
 * before still sample it, and a GL1 game updates a lightmap page between
 * the draws of one frame: writing under a render in flight
 * would show half-updated sprites or lightmaps, and waiting for the GPU at
 * every update threw the CPU/GPU overlap away.  So a busy copy is left to
 * its renders and an idle spare takes over, brought up to date from the CPU
 * copy first; only with every copy busy and no room for another does the
 * write wait; on the SGX544 the list of copies renders read (copy_writable)
 * has another, encoded whole.
 *
 * from_zls: the box is the whole texture, and it comes from the ZLS buffer, not from the CPU copy
 * (zls_direct_ok).
 */
static void
tex_write_from(struct sgx_context *ctx, struct sgx_resource *res, unsigned level, unsigned layer,
               unsigned x0, unsigned y0, unsigned x1, unsigned y1, bool from_zls,
               const void *rows, size_t stride)
{
   uint32_t done = ctx->hw ? sgxws_done_seq(ctx->hw) : 0;
   const bool listed = sgx_screen(ctx->base.screen)->core->usse == SGX_USSE2 &&
                       !(sgx_drv_debug2 & (SGX_DEBUG2_NO_ROWS_COPIES | SGX_DEBUG2_TEX_COPY_INPLACE));
   const bool whole = listed && box_is_texture(res, x0, y0, x1, y1);

   if (!sgxws_bo_valid(&res->bo)) {
      /* its own buffer is made when it is needed (sgx_tex544_rows_need) */
      res->write_gen544++;
      if (!level)
         res->level0_gen++;
      return;
   }

   res->tex_written = true;
   /* the sampled copy is the newer now (sgx_resource_zls_direct) */
   if (!level)
      res->zls_newest = res->zls_sampled = false;
   if (ctx->hw && sgxws_seq_after(res->use_seq, done)) {
      struct sgx_tex_copy *sp = spare_get(ctx, res, done);

      /* a render may sample the decoded copy: the next draw rebuilds it */
      res->srgb16_ok = false;

      if (!sp && listed && !res->shared && !res->rendered && sgx_recording(ctx) != res) {
         if (sgx_tex544_bo_writable(ctx, res) && !whole)
            for (unsigned l = 0; l <= res->base.last_level; l++)
               sgx_tex_encode_level(res, l);
      } else if (!sp) {
         ctx->stats.tex_flushes += ctx->stats.on;
         sp = spare_wait(ctx, res);
         /* no spare to take: wait for the renders, then write in place */
         if (!sp)
            sgx_finish(ctx);
      }
      if (sp) {
         struct sgxws_bo b;
         uint32_t u = res->use_seq;
         unsigned w = u_minify(res->base.width0, level),
                  h = u_minify(res->base.height0, level);
         /* what this write covers needs no catching up (a video's frames,
          * each a whole level, encoded once each, not twice) */
         bool all = !x0 && !y0 && x1 >= w && y1 >= h &&
                    res->base.array_size == 1 && !sgx_tex_volume(&res->base);
         uint64_t owed = 0;

         /* the spare catches up from the CPU copy: what direct writes left
          * there stale first comes back from the copy that has it, but for
          * this write's box (already in the CPU copy, or coming from rows) */
         if (sp->n_dirty == SGX_ALT_ALL) {
            u_foreach_bit (l, res->stale) {
               if (l == level && all)
                  continue;
               if (l == level)
                  decode_around(res, l, 0, 0, 0, ~0u, ~0u, x0, y0, x1, y1);
               else
                  sgx_tex_decode_level(res, l);
               if (l != level || !rows)
                  res->stale &= ~(1u << l);
            }
         } else {
            for (unsigned i = 0; i < sp->n_dirty; i++) {
               unsigned l = sp->dirty[i].level;
               bool here = l == level && sp->dirty[i].layer == layer;

               if (here && sp->dirty[i].x0 >= x0 && sp->dirty[i].y0 >= y0 &&
                   MIN2(sp->dirty[i].x1, w) <= x1 &&
                   MIN2(sp->dirty[i].y1, h) <= y1)
                  continue;
               owed |= 1ull << i;
               if (res->stale >> l & 1)
                  decode_around(res, l, sp->dirty[i].layer, sp->dirty[i].x0,
                                sp->dirty[i].y0, sp->dirty[i].x1,
                                sp->dirty[i].y1, here ? x0 : 0, here ? y0 : 0,
                                here ? x1 : 0, here ? y1 : 0);
            }
         }
         b = res->bo;
         res->bo = sp->bo, res->use_seq = sp->use_seq;
         if (whole) {
            /* (all of it is written below) */
         } else if (sp->n_dirty == SGX_ALT_ALL) {
            for (unsigned l = 0; l <= res->base.last_level; l++)
               if (!all || l != level)
                  sgx_tex_encode_level(res, l);
         } else {
            u_foreach_bit64 (i, owed)
               sgx_tex_encode_box(res, sp->dirty[i].level, sp->dirty[i].layer,
                                  sp->dirty[i].x0, sp->dirty[i].y0,
                                  sp->dirty[i].x1, sp->dirty[i].y1);
         }
         /* the copy that was current is up to date */
         sp->bo = b, sp->use_seq = u, sp->n_dirty = 0;
      }
   }
   if (!from_zls || !zls_encode(res)) {
      if (from_zls)
         zls_read(res); /* (no memory for the padding's row) */
      if (rows)
         sgx_tex_encode_rows(res, level, rows, stride, x0, y0, x1, y1);
      else
         sgx_tex_encode_box(res, level, layer, x0, y0, x1, y1);
   }
   sgx_tex_update_fprint(res);
   res->write_gen544++;
   for (unsigned i = 0; i < res->n_spares; i++)
      spare_dirty_add(&res->spare[i], level, layer, x0, y0, x1, y1);
   if (level == res->cube0_level)
      res->level0_gen++;
}

static void
tex_write(struct sgx_context *ctx, struct sgx_resource *res, unsigned level, unsigned layer, unsigned x0,
          unsigned y0, unsigned x1, unsigned y1, const void *rows, size_t stride)
{
   tex_write_from(ctx, res, level, layer, x0, y0, x1, y1, false, rows, stride);
}

/* the rows of a layer of a volume's level in its CPU copy, laid out as
 * sgx_tex_decode_box writes them */
static uint8_t *
vol_layer_rows(struct sgx_resource *res, unsigned level, unsigned layer,
               size_t *stride)
{
   unsigned w = u_minify(res->base.width0, level),
            h = u_minify(res->base.height0, level);

   *stride = util_format_get_stride(res->base.format, w);
   return (uint8_t *)res->data + res->level_offset[level] +
          (size_t)layer * *stride * h;
}

/* the format prsc is rendered as: its rt8's, or its own */
static enum pipe_format
sgx_target_format(const struct pipe_resource *prsc)
{
   const enum pipe_format f = sgx_rt8_format(sgx_screen(prsc->screen), prsc->format);

   return f ? f : prsc->format;
}

void
sgx_resource_vol_prepare(struct sgx_context *ctx, struct pipe_resource *prsc,
                         unsigned level, unsigned layer)
{
   struct pipe_screen *pscreen = ctx->base.screen;
   struct sgx_resource *res = sgx_resource(prsc), *rt;
   unsigned w = u_minify(prsc->width0, level), h = u_minify(prsc->height0, level);
   size_t src_stride, dst_stride;
   const uint8_t *src;

   if (!res->texture || !res->data)
      return;
   /* made here, without the screen lock: begin_frame runs with it held */
   if (!res->vol_rt) {
      struct pipe_resource templ = {
         .target = PIPE_TEXTURE_2D,
         .format = sgx_target_format(prsc),
         .width0 = prsc->width0,
         .height0 = prsc->height0,
         .depth0 = 1,
         .array_size = 1,
         .bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW,
      };

      res->vol_rt = pscreen->resource_create(pscreen, &templ);
      if (!res->vol_rt)
         return;
   }
   rt = sgx_resource(res->vol_rt);
   if (!rt->texture || !rt->data || !sgx_tex544_rows_need(sgx_screen(pscreen), rt))
      return;
   /* the render into it for an earlier layer was stored (vol_store waits
    * for it): the stand-in is idle, and takes this layer as the tiles'
    * load reads it back (a draw covering part of the layer keeps the rest) */
   if (sgxws_bo_wait(&rt->bo, 2000))
      fprintf(stderr, "sgx: a render into a volume's layer did not finish\n");
   src = vol_layer_rows(res, level, layer, &src_stride);
   dst_stride = util_format_get_stride(rt->base.format, prsc->width0);
   util_format_translate(rt->base.format, rt->data, dst_stride, 0, 0, prsc->format, src, src_stride, 0, 0, w,
                         h);
   sgx_tex_encode_box(rt, 0, 0, 0, 0, w, h);
   sgx_tex_update_fprint(rt);
   rt->rendered = 0;
   pipe_resource_reference(&ctx->vol_target, prsc);
   ctx->vol_level = level;
   ctx->vol_layer = layer;
   ctx->vol_dirty = false;
}

void
sgx_resource_vol_store(struct sgx_context *ctx)
{
   struct sgx_resource *res = sgx_resource(ctx->vol_target), *rt;
   unsigned level = ctx->vol_level, layer = ctx->vol_layer, w, h;
   size_t src_stride, dst_stride;
   uint8_t *dst;

   if (!res || !ctx->vol_dirty || !res->vol_rt)
      return;
   rt = sgx_resource(res->vol_rt);
   w = u_minify(res->base.width0, level);
   h = u_minify(res->base.height0, level);
   /* the frame recording into the stand-in goes, and is waited for */
   sgx_flush_resource_writes(ctx, rt);
   if (sgxws_bo_wait(&rt->bo, 2000))
      fprintf(stderr, "sgx: a render into a volume's layer did not finish\n");
   sgx_tex_decode_box(rt, 0, 0, 0, 0, w, h);
   src_stride = util_format_get_stride(rt->base.format, res->base.width0);
   dst = vol_layer_rows(res, level, layer, &dst_stride);
   util_format_translate(res->base.format, dst, dst_stride, 0, 0, rt->base.format, rt->data, src_stride, 0,
                         0, w, h);
   /* into the volume's interleaved slices, past the renders sampling it */
   tex_write(ctx, res, level, layer, 0, 0, w, h, NULL, 0);
   ctx->vol_dirty = false;
}

/* a 1D, 2D, rectangle or cube depth texture, or an array of 1D or 2D ones:
 * its ZLS buffer holds one level's layer (a cube's face) at a time.  A
 * render into a rectangle's or a cube face's depth never reached the
 * sampled copy before (piglit tex-miplevel-selection 2DRectShadow and
 * CubeShadow compared with stale depth) */
static bool
zls_texture(const struct sgx_resource *res)
{
   enum pipe_texture_target t = res->base.target;

   return res->data && sgx_tex_depth(res->base.format) &&
          (t == PIPE_TEXTURE_1D || t == PIPE_TEXTURE_1D_ARRAY ||
           t == PIPE_TEXTURE_2D || t == PIPE_TEXTURE_2D_ARRAY ||
           t == PIPE_TEXTURE_RECT || t == PIPE_TEXTURE_CUBE);
}

/* A depth texture a render stored into: the depth is in its ZLS buffer
 * only, so before a draw samples it, the ZLS buffer is read into the CPU
 * copy and the attached level's sampled copy is rewritten from it
 * (fbo-depthtex), also when a map (glReadPixels) already brought the CPU
 * copy up. */
/* A depth texture whose ZLS buffer it can be sampled in (sgx_tex_zls_shape)
 * and holds its newest depth at its size, one sample a pixel: a draw samples
 * it there, F32 as the render stored it, instead of waiting for the render
 * and re-encoding the CPU copy into the sampled copy */
bool
sgx_resource_zls_direct(const struct sgx_resource *res)
{
   return res->zls_newest && sgxws_bo_valid(&res->zls) && !res->zls_invalid &&
          !res->zls_level && !res->zls_layer && res->zls_samples <= 1 &&
          res->zls_w == res->base.width0 && res->zls_h == res->base.height0 &&
          sgx_tex_zls_shape(&res->base);
}

/* where a draw samples the texture's level 0 from */
uint32_t
sgx_resource_tex_va(const struct sgx_resource *res)
{
   return sgx_resource_zls_direct(res) ? res->zls.va : res->bo.va;
}

void
sgx_resource_zls_for_sampling(struct sgx_context *ctx, struct sgx_resource *res)
{
   struct sgx_zls_image img;

   /* sampled where it lies: submitted, not waited for, as a render target sampled in place is */
   if (sgx_resource_zls_image(res, &img)) {
      zls_kick(ctx, res);
      if (res->zls_flat.on) {
         zls_settle(ctx, res);
         sgx_resource_zls_unflatten(res);
      }
      return;
   }
   if (!(res->zls_stored || res->zls_unsampled) || !res->zls.map ||
       !res->zls_w ||
       (sgx_screen(ctx->base.screen)->core->usse == SGX_USSE2
           ? !res->data ||
                !(sgx_tex_depth(res->base.format) || sgx544_depth_target_sampled(res)) ||
                !sgx544_tex_is_2d(res->base.target) || res->base.array_size > 1
           : !zls_texture(res)))
      return;
   if (sgx_resource_zls_direct(res)) {
      /* sampled in place: only the render that stores it goes first, which
       * the 3D runs before this draw's */
      if (ctx->recording_zs == res && sgx_recording(ctx))
         sgx_flush_frame(ctx);
      ctx->stats.zls_direct += ctx->stats.on;
      return;
   }
   /* the sampled copy has it already (a GPU copy since the last store, or the SGX544's straight
    * from the ZLS buffer: zls_direct_ok) */
   if (res->zls_sampled)
      return;
   /* or gets it from the GPU: a render from the ZLS buffer into it, which
    * the 3D runs before this draw's, without the wait and the re-encode */
   if (sgx_zls_copy_gpu(ctx, res)) {
      ctx->stats.zls_gpu += ctx->stats.on;
      return;
   }

   const bool direct = zls_direct_ok(res);
   uint64_t t;

   ctx->stats.zls_copied += ctx->stats.on;
   if (res->zls_stored)
      zls_settle(ctx, res);
   t = ctx->stats.on ? os_time_get_nano() : 0;
   if (!direct)
      zls_sync_for_map(ctx, res);
   tex_write_from(ctx, res, res->zls_level, res->zls_layer, 0, 0, ~0u, ~0u, direct, NULL, 0);
   res->zls_unsampled = false;
   res->zls_sampled = direct;
   if (ctx->stats.on) {
      ctx->stats.zcopy_ns += os_time_get_nano() - t;
      ctx->stats.zcopy_px += (uint64_t)res->base.width0 * res->base.height0;
      ctx->stats.zcopies++;
      ctx->stats.zcopies_direct += direct;
   }
}

/* A depth texture that fits the ZLS layout (sgx_tex_zls_fits), attached
 * for the first time, leaves its strided rows for the twiddled order its ZLS
 * buffer can stand in for: what was written goes into its sampled copy in
 * that order, once.  One only uploaded and sampled keeps the rows, which an
 * upload writes in one pass. */
static void
zls_layout_switch(struct sgx_context *ctx, struct sgx_resource *res)
{
   if (res->zls_layout || !res->texture || !sgx_tex_zls_fits(&res->base))
      return;
   /* what direct writes left on the device comes back while it is rows */
   stale_catch_up(res, ~0u);
   res->zls_layout = true;
   spares_stale(res);
   if (res->tex_written)
      tex_write(ctx, res, 0, 0, 0, 0, ~0u, ~0u, NULL, 0);
}

void
sgx_resource_zls_attach(struct sgx_context *ctx, struct sgx_resource *res,
                        unsigned level, unsigned layer)
{
   zls_layout_switch(ctx, res);
   if ((level == res->zls_level && layer == res->zls_layer) ||
       !zls_texture(res))
      return;
   sgx_lazy_apply(ctx, res);
   /* what was rendered into the other level or layer goes into the
    * texture, then the buffer takes this one's depth for the next render
    * to load (tex-miplevel-selection's shadow samplers) */
   sgx_resource_zls_for_sampling(ctx, res);
   res->zls_level = level;
   res->zls_layer = layer;
   res->zls_w = res->zls_h = 0;
   zls_write(ctx, res, NULL);
}

bool
sgx_resource_cube0(struct sgx_context *ctx, struct sgx_resource *res,
                   unsigned level)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);

   if (!res->cube0.va) {
      simple_mtx_lock(&screen->lock);
      if (sgxws_bo_alloc(screen->dev, &res->cube0, SGXWS_MEM_TEXTURE,
                         align(sgx_tex_cube0_size(&res->base), 4096), 0x1000)) {
         memset(&res->cube0, 0, sizeof(res->cube0));
         simple_mtx_unlock(&screen->lock);
         return false;
      }
      simple_mtx_unlock(&screen->lock);
      res->cube0_gen = res->level0_gen - 1;
   }
   if (res->cube0_level != level) {
      res->cube0_level = level;
      res->cube0_gen = res->level0_gen - 1;
   }
   if (res->cube0_gen == res->level0_gen)
      return true;
   /* the level rendered into: the CPU copy catches up, as for a map */
   if (res->rendered >> level & 1) {
      sgx_flush_resource_writes(ctx, res);
      if (sgxws_bo_wait(&res->bo, 2000))
         fprintf(stderr,
                 "sgx: a render into a sampled cube map did not finish\n");
      sgx_tex_decode_level(res, level);
      res->rendered &= ~(1u << level);
   }
   /* (rare: a render in flight may still sample the old copy) */
   if (ctx->hw && !sgxws_seq_done(ctx->hw, res->use_seq))
      sgx_finish(ctx);
   sgx_tex_encode_cube0(res, level);
   sgx_tex_update_cube0_fprint(res, sgx_tex_cube0_size(&res->base));
   res->cube0_gen = res->level0_gen;
   return true;
}

/* An sRGB or 16-bit norm texture's decoded copy (sgx_tex_srgb16), current:
 * built from the CPU copy when a write under a render left it behind
 * (tex_write) */
bool
sgx_resource_srgb16(struct sgx_context *ctx, struct sgx_resource *res)
{
   struct sgx_screen *screen = sgx_screen(ctx->base.screen);

   if (!res->srgb16.va) {
      simple_mtx_lock(&screen->lock);
      if (sgxws_bo_alloc(screen->dev, &res->srgb16, SGXWS_MEM_TEXTURE,
                         sgx_tex_s16_planes(&res->base) *
                            align(sgx_tex_srgb16_stride(&res->base), 4096),
                         0x1000)) {
         memset(&res->srgb16, 0, sizeof(res->srgb16));
         simple_mtx_unlock(&screen->lock);
         return false;
      }
      simple_mtx_unlock(&screen->lock);
      res->srgb16_ok = false;
   }
   if (res->srgb16_ok)
      return true;
   /* (a render in flight may still sample the old copy) */
   if (ctx->hw && sgxws_seq_after(res->use_seq, sgxws_done_seq(ctx->hw)))
      sgx_finish(ctx);
   sgx_tex_encode_srgb16(res);
   res->srgb16_ok = true;
   return true;
}

/* The device tail of a 2D texture for a sampler view of levels first to
 * last (sgx_tex_set_tail): mipmapped, from last; without mipmaps, first
 * must be its own texels, not an earlier tail's.  Rare, when
 * GL_TEXTURE_MAX_LEVEL changes (a tail from level 4 left level 5 of a
 * 32x32 texture level 4's color for a later BASE_LEVEL 5: piglit
 * tex-miplevel-selection) */
void
sgx_resource_tail(struct sgx_context *ctx, struct sgx_resource *res,
                  unsigned first, unsigned last, bool mips)
{
   /* (a depth texture has no tail: fill_tail) */
   if (!res->texture || res->base.target != PIPE_TEXTURE_2D ||
       util_format_is_depth_or_stencil(res->base.format))
      return;
   last = MIN2(last, res->base.last_level);
   if (!mips) {
      if (first <= res->tail_from)
         return;
      last = MAX2(first, last);
   }
   if (last == res->tail_from)
      return;
   /* levels rendered into: the CPU copy catches up, as for a map */
   if (res->rendered) {
      sgx_flush_resource_writes(ctx, res);
      if (sgxws_bo_wait(&res->bo, 2000))
         fprintf(stderr,
                 "sgx: a render into a sampled texture did not finish\n");
      for (unsigned l = 0; l <= res->base.last_level; l++)
         if (res->rendered & 1u << l)
            sgx_tex_decode_level(res, l);
      res->stale &= ~res->rendered;
      res->rendered = 0;
   }
   /* and levels written past it, before the tail moves over them */
   stale_catch_up(res, res->stale);
   if (ctx->hw && !sgxws_seq_done(ctx->hw, res->use_seq))
      sgx_finish(ctx);
   if (!sgxws_bo_valid(&res->bo)) {
      res->tail_from = last;
      return;
   }
   sgx_tex_set_tail(res, last);
   sgx_tex_update_fprint(res);
   spares_stale(res); /* the spares have the old tail */
}

/* glFlushMappedBufferRange: box is in the mapped range */
static void
sgx_transfer_flush_region(struct pipe_context *pctx,
                          struct pipe_transfer *ptrans,
                          const struct pipe_box *box)
{
   if (ptrans->resource->target == PIPE_BUFFER &&
       (ptrans->usage & PIPE_MAP_WRITE))
      buffer_dirty(sgx_context(pctx), sgx_resource(ptrans->resource),
                   ptrans->box.x + box->x,
                   ptrans->box.x + box->x + box->width);
}

static void
sgx_transfer_unmap(struct pipe_context *pctx, struct pipe_transfer *ptrans)
{
   struct sgx_context *ctx = sgx_context(pctx);
   struct sgx_resource *res = sgx_resource(ptrans->resource);

   /* only what the transfer covers: 16x16 updates of a 1024x512 atlas
    * re-encoding the whole level each time were far too slow */
   if (res->texture && (ptrans->usage & PIPE_MAP_WRITE)) {
      uint64_t t = ctx->stats.on ? os_time_get_nano() : 0;

      for (int z = ptrans->box.z; z < ptrans->box.z + ptrans->box.depth; z++)
         tex_write(ctx, res, ptrans->level, z, ptrans->box.x, ptrans->box.y,
                   ptrans->box.x + ptrans->box.width,
                   ptrans->box.y + ptrans->box.height, NULL, 0);
      /* (all of a stale level written: the CPU copy has it again) */
      if (whole_level(res, ptrans->level, &ptrans->box))
         res->stale &= ~(1u << ptrans->level);
      if (ctx->stats.on) {
         t = os_time_get_nano() - t;
         ctx->stats.tex_ns += t;
         if (sgx_tex544_shadowed(&res->base))
            p_atomic_add(&sgx_screen(pctx->screen)->rows544_write_ns, t);
         ctx->stats.tex_writes++;
      }
      /* the layer a framebuffer renders into: its stand-in takes the write */
      if (ctx->vol_target == ptrans->resource)
         sgx_resource_vol_prepare(ctx, ptrans->resource, ctx->vol_level,
                                  ctx->vol_layer);
   }

   /* and a write to a depth/stencil buffer goes into its ZLS buffer, which
    * the next render of its size loads (DrawPixels, CopyPixels, blits) */
   if (util_format_is_depth_or_stencil(ptrans->resource->format) &&
       ptrans->level == res->zls_level &&
       ptrans->resource->target != PIPE_BUFFER &&
       (ptrans->usage & PIPE_MAP_WRITE) && res->data)
      zls_write(ctx, res, &ptrans->box);
   /* the CPU wrote a buffer another device shares: the next job flushes it */
   if (res->shared && (ptrans->usage & PIPE_MAP_WRITE))
      sgxws_bo_cpu_written(&res->bo);

   if (ptrans->resource->target == PIPE_BUFFER &&
       (ptrans->usage & PIPE_MAP_WRITE)) {
      /* an explicit-flush map wrote only what it flushed */
      if (!(ptrans->usage & PIPE_MAP_FLUSH_EXPLICIT))
         buffer_dirty(ctx, res, ptrans->box.x,
                      ptrans->box.x + ptrans->box.width);
      if (res->write_maps)
         res->write_maps--;
   }
   pipe_resource_reference(&ptrans->resource, NULL);
   slab_free(&ctx->transfer_pool, ptrans);
}

/* Shared and scanout buffers are linear, so LINEAR (or "any", INVALID) is the
 * one modifier: GBM's create_with_modifiers (mpv, wlroots) asks for it with
 * the list a KMS plane advertises, simpledrm's being just LINEAR.  The buffer
 * is made shared, which is what makes it linear (is_render_target); a template
 * shareable() refuses can't be linear, so it gets no buffer. */
static struct pipe_resource *
sgx_resource_create_with_modifiers(struct pipe_screen *pscreen,
                                   const struct pipe_resource *templ,
                                   const uint64_t *modifiers, int count)
{
   struct pipe_resource linear;

   if (!shareable(templ))
      return NULL;
   for (int i = 0; i < count; i++)
      if (modifiers[i] == DRM_FORMAT_MOD_LINEAR ||
          modifiers[i] == DRM_FORMAT_MOD_INVALID) {
         linear = *templ;
         linear.bind |= PIPE_BIND_SHARED;
         return sgx_resource_create(pscreen, &linear);
      }
   return NULL;
}

/* LINEAR only for the color formats a shared buffer is rendered in: RGBA
 * and BGRA of 8 bits a channel (shareable(), is_render_target).  Other
 * 4-byte formats (depth, R32F, RG16) would pass shareable() but are never
 * buffers to share.  And the 8- and 16-bit planes of a video frame,
 * imported only (import_plane). */
static bool
format_shareable(enum pipe_format format)
{
   switch (format) {
   case PIPE_FORMAT_B8G8R8A8_UNORM:
   case PIPE_FORMAT_B8G8R8X8_UNORM:
   case PIPE_FORMAT_R8G8B8A8_UNORM:
   case PIPE_FORMAT_R8G8B8X8_UNORM:
   case PIPE_FORMAT_R8_UNORM:
   case PIPE_FORMAT_R8G8_UNORM:
      return true;
   default:
      return false;
   }
}

static void
sgx_query_dmabuf_modifiers(struct pipe_screen *pscreen, enum pipe_format format,
                           int max, uint64_t *modifiers,
                           unsigned int *external_only, int *count)
{
   *count = format_shareable(format) ? 1 : 0;
   if (!*count || max < 1)
      return;
   modifiers[0] = DRM_FORMAT_MOD_LINEAR;
   if (external_only)
      external_only[0] = 0;
}

static bool
sgx_is_dmabuf_modifier_supported(struct pipe_screen *pscreen, uint64_t modifier,
                                 enum pipe_format format, bool *external_only)
{
   if (external_only)
      *external_only = false;
   return modifier == DRM_FORMAT_MOD_LINEAR && format_shareable(format);
}

/*
 * EGL_KHR_partial_update: the window buffer's damage for the frame about to
 * be drawn (no rectangles: the whole buffer).  Kept as the tiles a render
 * into the buffer may change (begin_frame), so a compositor that redraws
 * only its damage pays for those tiles alone.  A buffer that can't take a
 * partial render (multisampled, a volume, past the mask) keeps every tile.
 */
static void
sgx_resource_set_damage_region(struct pipe_screen *pscreen, struct pipe_resource *prsc,
                               unsigned int nrects, const struct pipe_box *rects)
{
   struct sgx_screen *screen = sgx_screen(pscreen);
   struct sgx_resource *res = sgx_resource(prsc);
   bool ok = prsc->target == PIPE_TEXTURE_2D && prsc->nr_samples <= 1 && nrects;

   simple_mtx_lock(&screen->lock);
   if (ok && !res->damage)
      res->damage = CALLOC_STRUCT(sgxws_tile_mask);
   res->partial = ok && res->damage &&
                  sgx_damage_tiles(prsc->width0, prsc->height0, rects, nrects, res->damage);
   simple_mtx_unlock(&screen->lock);
}

/* Planes on the display device past one primary a CRTC: overlays a compositor can put a
 * client's buffer on.  Without the universal-planes cap only overlays are listed, with it
 * the primaries too: either way more planes than CRTCs. */
static bool
display_has_planes(const struct renderonly *ro)
{
   drmModeResPtr res;
   drmModePlaneResPtr planes;
   bool more = false;

   if (!ro || ro->kms_fd < 0)
      return false;
   res = drmModeGetResources(ro->kms_fd);
   planes = drmModeGetPlaneResources(ro->kms_fd);
   if (res && planes)
      more = planes->count_planes > (uint32_t)res->count_crtcs;
   drmModeFreePlaneResources(planes);
   drmModeFreeResources(res);
   return more;
}

void
sgx_resource_screen_init(struct sgx_screen *screen)
{
   /* the SGX544's displays (no IOMMU); other cores keep their buffers until measured */
   screen->display_planes = screen->core->usse == SGX_USSE2 &&
      !(sgx_drv_debug2 & SGX_DEBUG2_NO_PLANES) && display_has_planes(screen->ro);
   screen->base.resource_create = sgx_resource_create;
   /* partial renders are the SGX544's (its region array's tiles) */
   if (screen->core->usse == SGX_USSE2 && !(sgx_drv_debug2 & SGX_DEBUG2_NO_PARTIAL))
      screen->base.set_damage_region = sgx_resource_set_damage_region;
   screen->base.resource_from_user_memory = sgx_resource_from_user_memory;
   screen->base.resource_destroy = sgx_resource_destroy;
   screen->vbo_slabs_ok =
      !(sgx_drv_debug & SGX_DEBUG_NO_VBO_SLABS) &&
      pb_slabs_init(&screen->vbo_slabs, VBO_SLAB_MIN_ORDER, VBO_SLAB_MAX_ORDER,
                    1, false, screen, vbo_can_reclaim, vbo_slab_alloc,
                    vbo_slab_free);
   if (sgxws_dev_has_dmabuf(screen->dev)) {
      screen->base.resource_create_with_modifiers =
         sgx_resource_create_with_modifiers;
      screen->base.query_dmabuf_modifiers = sgx_query_dmabuf_modifiers;
      screen->base.is_dmabuf_modifier_supported =
         sgx_is_dmabuf_modifier_supported;
      screen->base.resource_from_handle = sgx_resource_from_handle;
      screen->base.resource_get_handle = sgx_resource_get_handle;
      screen->base.resource_get_param = sgx_resource_get_param;
   }
}

/* clears of a surface outside glClear (st's copy and clear paths), on the
 * CPU through a map: rare, and the map already decodes what a render left */
static void
sgx_clear_render_target(struct pipe_context *pctx, struct pipe_surface *dst,
                        const union pipe_color_union *color, unsigned x,
                        unsigned y, unsigned w, unsigned h,
                        bool render_condition_enabled)
{
   if (render_condition_enabled &&
       !sgx_render_condition_passes(sgx_context(pctx)))
      return;
   util_clear_render_target(pctx, dst, color, x, y, w, h);
}

static void
sgx_clear_depth_stencil(struct pipe_context *pctx, struct pipe_surface *dst,
                        unsigned flags, double depth, unsigned stencil,
                        unsigned x, unsigned y, unsigned w, unsigned h,
                        bool render_condition_enabled)
{
   if (render_condition_enabled &&
       !sgx_render_condition_passes(sgx_context(pctx)))
      return;
   util_clear_depth_stencil(pctx, dst, flags, depth, stencil, x, y, w, h);
}

static void *sgx_texture_map(struct pipe_context *pctx, struct pipe_resource *prsc, unsigned level,
                             unsigned usage, const struct pipe_box *box,
                             struct pipe_transfer **out);

/* SGX_DEBUG=hosttime: a map's time (its wait and readback), into the winsys's host phases */
static void *
sgx_transfer_map_host_timed(struct pipe_context *pctx, struct pipe_resource *prsc,
                            unsigned level, unsigned usage, const struct pipe_box *box,
                            struct pipe_transfer **out)
{
   struct sgx_context *ctx = sgx_context(pctx);
   uint64_t t = os_time_get_nano();
   void *p = prsc->target == PIPE_BUFFER ? sgx_transfer_map(pctx, prsc, level, usage, box, out)
                                         : sgx_texture_map(pctx, prsc, level, usage, box, out);

   if (ctx->hw)
      sgxws_host_time_add(ctx->hw, SGXWS_HOST_PHASE_MAP, os_time_get_nano() - t);
   return p;
}

/* 16-bit unorm render targets at 8 bits (sgx_resource.rt8); SGX_NO_RT8=1:
 * in their F32 planes, a pass a channel. And on the SGX544, whose end-of-tile task stores BGRA8888
 * words alone, OpenGL ES 3.0's other renderable formats of 8 bits a channel or less: st keeps a
 * GL_RGB565, GL_RGB5_A1 or GL_SRGB8_ALPHA8 texture as those, not knowing it will be a target */
DEBUG_GET_ONCE_BOOL_OPTION(sgx_no_rt8, "SGX_NO_RT8", false)

enum pipe_format
sgx_rt8_format(const struct sgx_screen *screen, enum pipe_format format)
{
   /* (as sgx_is_format_supported offers them there) */
   if (screen->core->usse == SGX_USSE2) {
      if (!sgx_es3_544(screen->core))
         return PIPE_FORMAT_NONE;
      switch (format) {
      case PIPE_FORMAT_B5G6R5_UNORM:
         return PIPE_FORMAT_B8G8R8X8_UNORM;
      case PIPE_FORMAT_B5G5R5A1_UNORM:
      case PIPE_FORMAT_B4G4R4A4_UNORM:
         return PIPE_FORMAT_B8G8R8A8_UNORM;
      case PIPE_FORMAT_R8G8B8A8_SRGB:
         return PIPE_FORMAT_B8G8R8A8_SRGB;
      default:
         return PIPE_FORMAT_NONE;
      }
   }
   /* R16 and RG16 at RGBX8, not R8 or RG8: those write their channels
    * alone, a read-modify-write of the tile that makes them slower; X keeps
    * the alpha a DST_ALPHA blend reads at 1.  The channels they lack are
    * left to the views' swizzles (rt8_view) */
   switch (format) {
   case PIPE_FORMAT_R16G16B16A16_UNORM:
      return PIPE_FORMAT_R8G8B8A8_UNORM;
   case PIPE_FORMAT_R16_UNORM:
   case PIPE_FORMAT_R16G16_UNORM:
   case PIPE_FORMAT_R16G16B16X16_UNORM:
      return PIPE_FORMAT_R8G8B8X8_UNORM;
   default:
      return PIPE_FORMAT_NONE;
   }
}

/* box's texels from one resource's map to the other's, converted */
static void
rt8_carry(struct pipe_context *pctx, struct pipe_resource *from,
          struct pipe_resource *to, unsigned level, const struct pipe_box *box,
          unsigned from_usage, void *to_ptr, const struct pipe_transfer *to_t)
{
   struct pipe_transfer *ft, *tt = NULL;
   uint8_t *f = pctx->texture_map(pctx, from, level, from_usage, box, &ft);
   uint8_t *t = to_ptr;

   if (!f)
      return;
   if (!t) {
      t = pctx->texture_map(pctx, to, level, PIPE_MAP_WRITE, box, &tt);
      to_t = tt;
   }
   if (t)
      util_format_translate_3d(to->format, t, to_t->stride, to_t->layer_stride,
                               0, 0, 0, from->format, f, ft->stride,
                               ft->layer_stride, 0, 0, 0, box->width,
                               box->height, box->depth);
   if (tt)
      pctx->texture_unmap(pctx, tt);
   pctx->texture_unmap(pctx, ft);
}

struct pipe_resource *
sgx_resource_rt8(struct pipe_context *pctx, struct sgx_resource *res)
{
   enum pipe_format f = sgx_rt8_format(sgx_screen(pctx->screen), res->base.format);

   /* (an SGX544 texture drawn into through a stand-in: that is of format f, sgx_resource_vol_prepare) */
   if (sgx_tex_layer_rt(&res->base) && sgx_screen(pctx->screen)->core->usse == SGX_USSE2)
      return NULL;
   if (res->rt8 || !f || res->shared || res->wrapped || res->plane_format ||
       debug_get_option_sgx_no_rt8())
      return res->rt8;

   struct pipe_resource templ = {
      .target = res->base.target,
      .format = f,
      .width0 = res->base.width0,
      .height0 = res->base.height0,
      .depth0 = res->base.depth0,
      .array_size = res->base.array_size,
      .last_level = res->base.last_level,
      .nr_samples = res->base.nr_samples,
      .nr_storage_samples = res->base.nr_storage_samples,
      .usage = res->base.usage,
      .bind = res->base.bind | PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW,
      .flags = res->base.flags,
   };
   struct pipe_resource *h = pctx->screen->resource_create(pctx->screen, &templ);

   if (!h)
      return NULL;
   /* what it holds so far (a multisampled one: nothing a map can read) */
   for (unsigned l = 0; l <= res->base.last_level && res->base.nr_samples <= 1;
        l++) {
      unsigned d = res->base.target == PIPE_TEXTURE_3D
                      ? u_minify(res->base.depth0, l)
                      : res->base.array_size;

      for (unsigned z = 0; z < d; z++) {
         struct pipe_box box;

         u_box_3d(0, 0, z, u_minify(res->base.width0, l),
                  u_minify(res->base.height0, l), 1, &box);
         rt8_carry(pctx, &res->base, h, l, &box, PIPE_MAP_READ, NULL, NULL);
      }
   }
   res->rt8 = h;
   return h;
}

/* a resource with an rt8: a map holds its texels (unless discarded) and an
 * unmap after a write puts them back */
static void *
sgx_texture_map(struct pipe_context *pctx, struct pipe_resource *prsc,
                unsigned level, unsigned usage, const struct pipe_box *box,
                struct pipe_transfer **out)
{
   struct sgx_resource *res = sgx_resource(prsc);
   void *p = sgx_transfer_map(pctx, prsc, level, usage, box, out);

   if (!p || !res->rt8)
      return p;
   ((struct sgx_transfer *)*out)->ptr = p;
   if (!(usage & (PIPE_MAP_DISCARD_RANGE | PIPE_MAP_DISCARD_WHOLE_RESOURCE)))
      rt8_carry(pctx, res->rt8, prsc, level, box,
                PIPE_MAP_READ | (usage & PIPE_MAP_UNSYNCHRONIZED), p, *out);
   return p;
}

static void
sgx_texture_unmap(struct pipe_context *pctx, struct pipe_transfer *ptrans)
{
   struct sgx_resource *res = sgx_resource(ptrans->resource);

   if (res->rt8 && (ptrans->usage & PIPE_MAP_WRITE)) {
      struct sgx_transfer *t = (struct sgx_transfer *)ptrans;

      if (t->ptr) {
         struct pipe_transfer *ht;
         uint8_t *h = pctx->texture_map(pctx, res->rt8, ptrans->level,
                                        PIPE_MAP_WRITE, &ptrans->box, &ht);

         if (h) {
            util_format_translate_3d(res->rt8->format, h, ht->stride,
                                     ht->layer_stride, 0, 0, 0,
                                     ptrans->resource->format, t->ptr,
                                     ptrans->stride, ptrans->layer_stride, 0,
                                     0, 0, ptrans->box.width,
                                     ptrans->box.height, ptrans->box.depth);
            pctx->texture_unmap(pctx, ht);
         }
      }
   }
   sgx_transfer_unmap(pctx, ptrans);
}

/* glTexImage / glTexSubImage from client memory: a write sgx_tex_direct_ok
 * allows goes onto the device from the application's rows in one pass, the
 * CPU copy left stale (decoded back when a map or a spare needs it); the
 * rest through a map of the CPU copy */
static void
sgx_texture_subdata(struct pipe_context *pctx, struct pipe_resource *prsc,
                    unsigned level, unsigned usage, const struct pipe_box *box,
                    const void *data, unsigned stride, uintptr_t layer_stride)
{
   struct sgx_context *ctx = sgx_context(pctx);
   struct sgx_resource *res = sgx_resource(prsc);
   uint64_t t = ctx->stats.on ? os_time_get_nano() : 0;
   bool direct;

   /* a held clear of it (sgx_draw.c) first: the direct write below doesn't
    * map, so nothing else would */
   sgx_lazy_overwrite(ctx, res, !level && !box->z && box->depth == 1 &&
                                   whole_level(res, 0, box));
   /* a part of a level only on an idle texture without spares: a spare's
    * catch-up would read it back from the device (a hot atlas, a lightmap) */
   direct = !(sgx_drv_debug & SGX_DEBUG_NO_DIRECT_UPLOAD) &&
                 sgx_tex_direct_ok(res, level, box) && !res->rendered &&
                 sgx_recording(ctx) != res && ctx->vol_target != prsc &&
                 stride >= (unsigned)box->width * 4 &&
                 (whole_level(res, level, box) ||
                  (!res->n_spares &&
                   !(ctx->hw && sgxws_seq_after(res->use_seq,
                                                sgxws_done_seq(ctx->hw)))));

   if (direct) {
      tex_write(ctx, res, level, 0, box->x, box->y, box->x + box->width,
                box->y + box->height, data, stride);
      res->stale |= 1u << level;
      if (ctx->stats.on) {
         ctx->stats.tex_ns += os_time_get_nano() - t;
         ctx->stats.tex_writes++;
      }
   } else {
      u_default_texture_subdata(pctx, prsc, level, usage, box, data, stride,
                                layer_stride);
   }
   if (ctx->stats.on) {
      ctx->stats.up_ns += os_time_get_nano() - t;
      ctx->stats.up_n++;
      ctx->stats.up_direct += direct;
      ctx->stats.up_bytes += (uint64_t)box->width * box->height * box->depth *
                             util_format_get_blocksize(prsc->format);
   }
}

void
sgx_resource_context_init(struct sgx_context *ctx)
{
   ctx->base.buffer_map = sgx_transfer_map;
   ctx->base.texture_map = sgx_texture_map;
   if (sgx_drv_debug2 & SGX_DEBUG2_HOST_TIME) {
      ctx->base.buffer_map = sgx_transfer_map_host_timed;
      ctx->base.texture_map = sgx_transfer_map_host_timed;
   }
   ctx->base.buffer_unmap = sgx_transfer_unmap;
   ctx->base.texture_unmap = sgx_texture_unmap;
   ctx->base.transfer_flush_region = sgx_transfer_flush_region;
   ctx->base.buffer_subdata = u_default_buffer_subdata;
   ctx->base.texture_subdata = sgx_texture_subdata;
   ctx->base.clear_render_target = sgx_clear_render_target;
   ctx->base.clear_depth_stencil = sgx_clear_depth_stencil;
   ctx->base.clear_texture = u_default_clear_texture;
}
