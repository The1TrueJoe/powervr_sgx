/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * Command buffers. Recording keeps a list of commands with everything they
 * read resolved (addresses, the draw's state, its programs); a queue submit
 * replays the list into the queue's render context: vkCmdBeginRendering begins
 * a frame into the attachments (sgxws_begin, then sgxws_clear for a clear load
 * op), each draw becomes sgxws_draws (sgxv_draw.c), and vkCmdEndRendering kicks the
 * frame without waiting for it (SGXV_DEBUG=sync: waiting). The GPU runs a context's
 * renders in kick order, so a render sees what the renders before it wrote; a
 * copy, a fill, an event and a query's result are the CPU's (sgxv_cmd_host), at their
 * place in the list, once the renders in flight are done. Barriers have nothing to do.
 *
 * A draw's programs are the pipeline's variants for the draw's values (the
 * SGX544's uniforms are immediates, sgxv_pipeline.c): the push constants and
 * the uniform buffers' addresses as they are when the draw is recorded, and for
 * the pixel program the texture words of its units. A uniform buffer's
 * contents are read by the GPU when the draw runs.
 */

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "util/format/u_format.h"
#include "util/os_time.h"
#include "util/u_math.h"
#include "vk_alloc.h"
#include "vk_blend.h"
#include "vk_buffer.h"
#include "vk_common_entrypoints.h"
#include "vk_format.h"
#include "vk_render_pass.h"
#include "vk_util.h"

#include "sgx_csb.h"
#include "sgx_tex544.h"

#include "sgxv_private.h"

#define SGXV_STENCIL_MASK_ALL    0xffu
/* past every target's side: a clip's bound before the target is known */
#define SGXV_CLIP_MAX 65536.0f
/* sgxws_state.depth_func: GL's compare functions, in VkCompareOp's order */
#define SGXV_DEPTH_FUNC_BASE SGXWS_NEVER
/* ---- the command buffer ---- */

static VkResult
cmd_buffer_create(struct vk_command_pool *pool, VkCommandBufferLevel level,
                  struct vk_command_buffer **out)
{
   struct sgxv_device *dev =
      container_of(pool->base.device, struct sgxv_device, vk);
   struct sgxv_cmd_buffer *cmd;
   VkResult r;

   cmd = vk_zalloc(&pool->alloc, sizeof(*cmd), SGXV_ALLOC_ALIGN_BYTES,
                   VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (!cmd)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   r = vk_command_buffer_init(pool, &cmd->vk, &sgxv_cmd_buffer_ops, level);
   if (r != VK_SUCCESS) {
      vk_free(&pool->alloc, cmd);
      return r;
   }
   util_dynarray_init(&cmd->cmds, NULL);
   util_dynarray_init(&cmd->keep, NULL);
   util_dynarray_init(&cmd->clear_bos, NULL);
   cmd->clear_bo = SGXV_CMD_SPACE_NONE;
   util_dynarray_init(&cmd->host_chunks, NULL);
   cmd->host_chunk = SGXV_CMD_SPACE_NONE;
   util_dynarray_init(&cmd->layer_clears, NULL);
   cmd->layers = 1;
   *out = &cmd->vk;
   return VK_SUCCESS;
}

static void
keep_free(struct sgxv_cmd_buffer *cmd)
{
   util_dynarray_foreach (&cmd->keep, void *, k)
      vk_free(&cmd->vk.pool->alloc, *k);
   util_dynarray_clear(&cmd->keep);
}

static void clear_bos_free(struct sgxv_cmd_buffer *cmd);
static void clear_bos_rewind(struct sgxv_cmd_buffer *cmd);

/* the recorded commands, and the programs its draws hold */
static void
cmds_free(struct sgxv_cmd_buffer *cmd)
{
   struct sgxv_device *dev = container_of(cmd->vk.base.device, struct sgxv_device, vk);

   util_dynarray_foreach (&cmd->cmds, struct sgxv_cmd, c) {
      const struct sgxv_cmd_draw *dr = c->type == SGXV_CMD_DRAW       ? &c->draw
                                       : c->type == SGXV_CMD_DISPATCH ? &c->dispatch.draw
                                                                      : NULL;

      if (!dr)
         continue;
      sgxv_variant_unref(dev, dr->vs);
      sgxv_variant_unref(dev, dr->fs);
      for (unsigned k = 1; dr->att && k < dr->n_att; k++)
         sgxv_variant_unref(dev, dr->att[k].fs);
   }
   util_dynarray_clear(&cmd->cmds);
}

static void
cmd_buffer_reset(struct vk_command_buffer *vk, VkCommandBufferResetFlags flags)
{
   struct sgxv_cmd_buffer *cmd = container_of(vk, struct sgxv_cmd_buffer, vk);

   /* (the draws first: their attachments' programs are in kept memory) */
   cmds_free(cmd);
   keep_free(cmd);
   /* (a reset command buffer isn't pending: the GPU reads none of its memory, which is kept unless
    * the application asks for it back) */
   if (flags & VK_COMMAND_BUFFER_RESET_RELEASE_RESOURCES_BIT) {
      clear_bos_free(cmd);
      util_dynarray_foreach (&cmd->host_chunks, void *, h)
         free(*h);
      util_dynarray_clear(&cmd->host_chunks);
   } else {
      clear_bos_rewind(cmd);
   }
   cmd->host_chunk = SGXV_CMD_SPACE_NONE;
   cmd->host_used = 0;
   vk_command_buffer_reset(&cmd->vk);
   cmd->pipeline = cmd->compute = NULL;
   memset(cmd->compute_sets, 0, sizeof(cmd->compute_sets));
   memset(cmd->vbs, 0, sizeof(cmd->vbs));
   memset(&cmd->ib, 0, sizeof(cmd->ib));
   memset(cmd->sets, 0, sizeof(cmd->sets));
   memset(cmd->push, 0, sizeof(cmd->push));
   cmd->rendering = false;
   cmd->layers = 1;
   cmd->view_mask = 0;
   cmd->view = 0;
   cmd->draw_view = SGXV_VIEW_ALL;
   util_dynarray_clear(&cmd->layer_clears);
   memset(&cmd->resolve, 0, sizeof(cmd->resolve));
   cmd->color = NULL;
   memset(cmd->colors, 0, sizeof(cmd->colors));
   cmd->n_colors = 0;
   cmd->has_depth = cmd->has_stencil = false;
   cmd->depth_format = VK_FORMAT_UNDEFINED;
}

static void
cmd_buffer_destroy(struct vk_command_buffer *vk)
{
   struct sgxv_cmd_buffer *cmd = container_of(vk, struct sgxv_cmd_buffer, vk);

   cmds_free(cmd);
   keep_free(cmd);
   clear_bos_free(cmd);
   util_dynarray_fini(&cmd->clear_bos);
   util_dynarray_foreach (&cmd->host_chunks, void *, h)
      free(*h);
   util_dynarray_fini(&cmd->host_chunks);
   util_dynarray_fini(&cmd->keep);
   util_dynarray_fini(&cmd->cmds);
   util_dynarray_fini(&cmd->layer_clears);
   vk_command_buffer_finish(&cmd->vk);
   vk_free(&cmd->vk.pool->alloc, cmd);
}

const struct vk_command_buffer_ops sgxv_cmd_buffer_ops = {
   .create = cmd_buffer_create,
   .reset = cmd_buffer_reset,
   .destroy = cmd_buffer_destroy,
};

struct sgxv_cmd *
sgxv_cmd_add(struct sgxv_cmd_buffer *cmd, enum sgxv_cmd_type type)
{
   struct sgxv_cmd *c = util_dynarray_grow(&cmd->cmds, struct sgxv_cmd, 1);

   if (!c) {
      vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      return NULL;
   }
   memset(c, 0, sizeof(*c));
   c->type = type;
   return c;
}

void
sgxv_cmd_refuse(struct sgxv_cmd_buffer *cmd, const char *what)
{
   vk_errorf(cmd, VK_ERROR_FEATURE_NOT_PRESENT, "sgxv: %s is not run yet",
             what);
   vk_command_buffer_set_error(&cmd->vk, VK_ERROR_FEATURE_NOT_PRESENT);
}

/* host memory the command buffer keeps until it is reset (NULL, and the error set, when there is none) */
void *
sgxv_cmd_keep(struct sgxv_cmd_buffer *cmd, size_t bytes)
{
   void *keep = vk_alloc(&cmd->vk.pool->alloc, bytes, SGXV_ALLOC_ALIGN_BYTES, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);

   if (!keep) {
      vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      return NULL;
   }
   util_dynarray_append(&cmd->keep, keep);
   return keep;
}

void *
sgxv_cmd_host(struct sgxv_cmd_buffer *cmd, void (*run)(struct sgxv_queue *q, const void *args),
              const void *args, size_t bytes, size_t extra)
{
   void *keep = vk_alloc(&cmd->vk.pool->alloc, bytes + extra, SGXV_ALLOC_ALIGN_BYTES,
                         VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   struct sgxv_cmd *c = keep ? sgxv_cmd_add(cmd, SGXV_CMD_HOST) : NULL;

   if (!c) {
      vk_free(&cmd->vk.pool->alloc, keep);
      vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      return NULL;
   }
   memcpy(keep, args, bytes);
   util_dynarray_append(&cmd->keep, keep);
   c->host = (struct sgxv_cmd_host){.run = run, .args = keep};
   return keep;
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_BeginCommandBuffer(VkCommandBuffer commandBuffer,
                        const VkCommandBufferBeginInfo *info)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);
   const VkCommandBufferInheritanceRenderingInfo *in;

   cmd_buffer_reset(&cmd->vk, 0);
   vk_command_buffer_begin(&cmd->vk, info);
   /* a secondary of a render: its draws are for attachments of these formats */
   in = info->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT
           ? vk_get_command_buffer_inheritance_rendering_info(cmd->vk.level, info)
           : NULL;
   if (in) {
      cmd->rendering = true;
      cmd->render_stores = false;
      cmd->n_colors = (uint8_t)MIN2(in->colorAttachmentCount, SGXV_COLOR_ATTACHMENTS_MAX);
      for (unsigned k = 0; k < cmd->n_colors; k++)
         cmd->colors[k] = in->pColorAttachmentFormats[k] != VK_FORMAT_UNDEFINED
                             ? sgxv_format(in->pColorAttachmentFormats[k])
                             : NULL;
      cmd->color = cmd->colors[0];
      cmd->has_depth = in->depthAttachmentFormat != VK_FORMAT_UNDEFINED;
      cmd->depth_format = in->depthAttachmentFormat;
      cmd->has_stencil = in->stencilAttachmentFormat != VK_FORMAT_UNDEFINED;
      cmd->view_mask = in->viewMask;
      cmd->draw_view = SGXV_VIEW_ALL;
   }
   return vk_command_buffer_get_record_result(&cmd->vk);
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_EndCommandBuffer(VkCommandBuffer commandBuffer)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);

   return vk_command_buffer_end(&cmd->vk);
}

/* ---- clears of part of an attachment: the clear pipeline's draw (sgxv_meta.c) ---- */

/* a command buffer's clear vertices: BOs of this size, each a run of clears' */
#define SGXV_CLEAR_BO_BYTES      4096u
#define SGXV_CLEAR_VERTICES      3u
#define SGXV_CLEAR_BYTES         (SGXV_CLEAR_VERTICES * SGXV_CLEAR_VERTEX_BYTES)
/* the triangle over the whole target (clip x and y of its corners; the scissor cuts the
 * rectangle out of it) */
#define SGXV_CLEAR_TRI_FAR       3.0f

static void
clear_bos_free(struct sgxv_cmd_buffer *cmd)
{
   struct sgxv_device *dev = container_of(cmd->vk.base.device, struct sgxv_device, vk);

   if (!util_dynarray_num_elements(&cmd->clear_bos, struct sgxws_bo))
      return;
   simple_mtx_lock(&dev->pdev->ws_lock);
   util_dynarray_foreach (&cmd->clear_bos, struct sgxws_bo, bo)
      sgxws_bo_free(dev->pdev->ws, bo);
   simple_mtx_unlock(&dev->pdev->ws_lock);
   util_dynarray_clear(&cmd->clear_bos);
   clear_bos_rewind(cmd);
}

/* the command buffer's memory used from its first BO again (the BOs kept: a frame recorded again
 * allocates none, sgx_apibench544 draws) */
static void
clear_bos_rewind(struct sgxv_cmd_buffer *cmd)
{
   cmd->clear_bo = SGXV_CMD_SPACE_NONE;
   cmd->clear_used = 0;
   cmd->last_values_n = 0;
   cmd->last_values_va = 0;
}

/* room for bytes (at most SGXV_CLEAR_BO_BYTES, a multiple of SGXV_CMD_SPACE_ALIGN_BYTES) the GPU reads
 * while the command buffer is kept: its CPU map and device address; NULL when there is none */
#define SGXV_CMD_SPACE_ALIGN_BYTES 16u
static void *
cmd_space(struct sgxv_cmd_buffer *cmd, uint32_t bytes, uint32_t *va)
{
   struct sgxv_device *dev = container_of(cmd->vk.base.device, struct sgxv_device, vk);
   const unsigned n_bos = util_dynarray_num_elements(&cmd->clear_bos, struct sgxws_bo);
   struct sgxws_bo *bo = cmd->clear_bo != SGXV_CMD_SPACE_NONE
                            ? util_dynarray_element(&cmd->clear_bos, struct sgxws_bo, cmd->clear_bo)
                            : NULL;

   bytes = ALIGN_POT(bytes, SGXV_CMD_SPACE_ALIGN_BYTES);
   if (bo && cmd->clear_used + bytes > SGXV_CLEAR_BO_BYTES)
      bo = NULL;
   if (!bo && cmd->clear_bo + 1u < n_bos) {
      /* the next one kept from before the reset (SGXV_CMD_SPACE_NONE + 1 is 0) */
      cmd->clear_bo++;
      bo = util_dynarray_element(&cmd->clear_bos, struct sgxws_bo, cmd->clear_bo);
      cmd->clear_used = 0;
   }
   if (!bo) {
      struct sgxws_bo nb;

      simple_mtx_lock(&dev->pdev->ws_lock);
      int e = sgxws_bo_alloc(dev->pdev->ws, &nb, SGXWS_MEM_RENDER_TARGET, SGXV_CLEAR_BO_BYTES,
                             SGXV_IMAGE_ALIGN_BYTES);
      simple_mtx_unlock(&dev->pdev->ws_lock);
      struct sgxws_bo *slot = e ? NULL : util_dynarray_grow(&cmd->clear_bos, struct sgxws_bo, 1);

      if (slot)
         *slot = nb;
      if (!slot) {
         if (!e) {
            simple_mtx_lock(&dev->pdev->ws_lock);
            sgxws_bo_free(dev->pdev->ws, &nb);
            simple_mtx_unlock(&dev->pdev->ws_lock);
         }
         return NULL;
      }
      bo = util_dynarray_top_ptr(&cmd->clear_bos, struct sgxws_bo);
      cmd->clear_bo = n_bos;
      cmd->clear_used = 0;
   }
   *va = bo->va + cmd->clear_used;
   void *v = (uint8_t *)bo->map + cmd->clear_used;

   cmd->clear_used += bytes;
   return v;
}

/* host memory of bytes (at most SGXV_CMD_HOST_CHUNK_BYTES) a draw keeps while the command buffer is
 * recorded: what is in the draw only when it's used (its fetched values, its sa values); NULL when there
 * is none */
#define SGXV_CMD_HOST_CHUNK_BYTES 16384u
#define SGXV_CMD_HOST_ALIGN_BYTES 8u
static void *
cmd_host(struct sgxv_cmd_buffer *cmd, uint32_t bytes)
{
   const unsigned n = util_dynarray_num_elements(&cmd->host_chunks, void *);

   bytes = ALIGN_POT(bytes, SGXV_CMD_HOST_ALIGN_BYTES);
   if (cmd->host_chunk == SGXV_CMD_SPACE_NONE || cmd->host_used + bytes > SGXV_CMD_HOST_CHUNK_BYTES) {
      if (cmd->host_chunk + 1u >= n) {
         void *h = malloc(SGXV_CMD_HOST_CHUNK_BYTES);

         if (!h || !util_dynarray_grow(&cmd->host_chunks, void *, 1)) {
            free(h);
            vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
            return NULL;
         }
         *util_dynarray_top_ptr(&cmd->host_chunks, void *) = h;
      }
      cmd->host_chunk++;
      cmd->host_used = 0;
   }
   void *at = (uint8_t *)*util_dynarray_element(&cmd->host_chunks, void *, cmd->host_chunk) + cmd->host_used;

   cmd->host_used += bytes;
   return at;
}

/* room for one clear's vertices */
static float *
clear_vertices(struct sgxv_cmd_buffer *cmd, uint32_t *va)
{
   return cmd_space(cmd, SGXV_CLEAR_BYTES, va);
}

/* a color as the render's attachment stores it: a word whatever its format, a word a plane of a PLANES
 * one (the texel's words in order) */
static void
stored_words(const struct sgxv_format *fmt, const VkClearColorValue *color, uint32_t words[SGXV_PLANES_MAX])
{
   uint32_t texel[SGXV_PLANES_MAX] = {0};

   memset(words, 0, SGXV_PLANES_MAX * sizeof(words[0]));
   /* (by way of a texel of the format: a channel it doesn't have is 0, alpha 1) */
   util_format_pack_rgba(fmt->api, texel, color, 1);
   if (fmt->color == SGXV_COLOR_KIND_PLANES)
      memcpy(words, texel, fmt->planes * sizeof(words[0]));
   else
      util_format_translate(fmt->rows, &words[0], 0, 0, 0, fmt->api, texel, 0, 0, 0, 1, 1);
}

/* the planes a color attachment of the format renders: a target each (sgxv_target) */
static unsigned
color_planes(const struct sgxv_format *fmt)
{
   return fmt && fmt->color == SGXV_COLOR_KIND_PLANES ? fmt->planes : 1;
}

/* the word as the color a program or a clear of a B, G, R, A attachment would write it with */
static void
word_rgba(uint32_t word, float rgba[SGXV_VEC4_COMPS])
{
   util_format_unpack_rgba(PIPE_FORMAT_B8G8R8A8_UNORM, rgba, &word, 1);
}

/* what a clear of a rectangle sets: each if it has its aspect */
struct rect_clear {
   VkImageAspectFlags aspects;
   uint32_t words[SGXV_PLANES_MAX]; /* the color's (stored_words) */
   uint8_t att, planes; /* ... color attachment's, and its planes (color_planes) */
   VkClearDepthStencilValue zs;
};

static void clear_rect_plane(struct sgxv_cmd_buffer *cmd, const struct rect_clear *rc, const VkRect2D *rect,
                             unsigned plane);

/* the render's attachments set over the rectangle (in the target), whatever the bound pipeline and
 * dynamic state are: a draw of its own, a draw a plane of a PLANES color (the first one's sets depth
 * and stencil) */
static void
clear_rect(struct sgxv_cmd_buffer *cmd, const struct rect_clear *rc, const VkRect2D *rect)
{
   struct rect_clear one = *rc;

   clear_rect_plane(cmd, rc, rect, 0);
   one.aspects &= VK_IMAGE_ASPECT_COLOR_BIT;
   for (unsigned c = 1; c < rc->planes; c++)
      clear_rect_plane(cmd, &one, rect, c);
}

static void
clear_rect_plane(struct sgxv_cmd_buffer *cmd, const struct rect_clear *rc, const VkRect2D *rect,
                 unsigned plane)
{
   struct sgxv_device *dev = container_of(cmd->vk.base.device, struct sgxv_device, vk);
   static const struct sgxv_key zero_key;
   static const float corners[SGXV_CLEAR_VERTICES][2] = {
      {-1.0f, -1.0f}, {SGXV_CLEAR_TRI_FAR, -1.0f}, {-1.0f, SGXV_CLEAR_TRI_FAR},
   };
   struct sgxv_pipeline *p = sgxv_meta_clear_pipeline(dev);
   const float w = (float)rect->extent.width, h = (float)rect->extent.height;
   const bool depth = rc->aspects & VK_IMAGE_ASPECT_DEPTH_BIT;
   uint32_t va;
   float *v;

   if (!rc->aspects || !rect->extent.width || !rect->extent.height)
      return;
   if (!p) {
      sgxv_cmd_refuse(cmd, "a clear of part of an attachment (no clear pipeline)");
      return;
   }
   const struct sgxws_prog *vs = sgxv_pipeline_variant(dev, p, true, &zero_key);
   const struct sgxws_prog *fs = sgxv_pipeline_variant(dev, p, false, &zero_key);

   if (!vs || !fs || !(v = clear_vertices(cmd, &va))) {
      sgxv_variant_unref(dev, vs);
      sgxv_variant_unref(dev, fs);
      sgxv_cmd_refuse(cmd, "a clear of part of an attachment (its draw not made)");
      return;
   }
   for (unsigned i = 0; i < SGXV_CLEAR_VERTICES; i++) {
      float *o = v + i * (SGXV_CLEAR_VERTEX_BYTES / sizeof(float));

      o[0] = corners[i][0];
      o[1] = corners[i][1];
      o[2] = depth ? rc->zs.depth : 0.0f;
      o[3] = 1.0f;
      word_rgba(rc->words[plane], o + SGXV_VEC4_COMPS);
   }
   struct sgxv_cmd *c = sgxv_cmd_add(cmd, SGXV_CMD_DRAW);

   if (!c) {
      sgxv_variant_unref(dev, vs);
      sgxv_variant_unref(dev, fs);
      return;
   }
   c->draw.p = p;
   c->draw.vs = vs;
   c->draw.fs = fs;
   /* (in a render of views: drawn in each view's replay, its own layer) */
   c->draw.view = SGXV_VIEW_ALL;
   c->draw.clear_att = (uint8_t)sgxv_target(rc->att, plane);
   c->draw.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
   c->draw.fetches_max = dev->pdev->sgx_path->vertex_fetches;
   c->draw.params = (struct sgxv_draw_params){.count = SGXV_CLEAR_VERTICES, .instances = 1};
   c->draw.vb[0] = (struct sgxv_draw_vb){
      .map = (const uint8_t *)v, .va = va, .stride = SGXV_CLEAR_VERTEX_BYTES, .bytes = SGXV_CLEAR_BYTES};
   /* the viewport the rectangle, which the triangle covers, and so are the pixels reached */
   struct sgxws_state *st = &c->draw.state;

   st->color_mask = rc->aspects & VK_IMAGE_ASPECT_COLOR_BIT ? SGXV_ISPB_COLOR_MASK_ALL : 0;
   st->line_width = 1.0f;
   st->vp_scale[0] = w / 2.0f;
   st->vp_scale[1] = h / 2.0f;
   st->vp_scale[2] = 0.5f;
   st->vp_translate[0] = (float)rect->offset.x + w / 2.0f;
   st->vp_translate[1] = (float)rect->offset.y + h / 2.0f;
   st->vp_translate[2] = 0.5f;
   st->clip.x0 = (uint32_t)MAX2(rect->offset.x, 0);
   st->clip.y0 = (uint32_t)MAX2(rect->offset.y, 0);
   st->clip.x1 = (uint32_t)MAX2((int64_t)rect->offset.x + rect->extent.width, 0);
   st->clip.y1 = (uint32_t)MAX2((int64_t)rect->offset.y + rect->extent.height, 0);
   if (depth) {
      st->depth_func = SGXWS_NEVER + VK_COMPARE_OP_ALWAYS;
      st->depth_write = true;
   }
   if (rc->aspects & VK_IMAGE_ASPECT_STENCIL_BIT) {
      st->stencil = true;
      st->stencil_ref[0] = (uint8_t)rc->zs.stencil;
      sgx_pack(&st->ispc[0], TA_STATE_ISPC, ispc)
      {
         ispc.write_mask = SGXV_STENCIL_MASK_ALL;
         ispc.compare_mask = SGXV_STENCIL_MASK_ALL;
         ispc.zpass = ispc.zfail = ispc.sfail = SGX_TA_STENCILOP_REPLACE;
         ispc.func = VK_COMPARE_OP_ALWAYS;
      }
   }
}

/* a clear of layers past the first, for render_layer */
struct layer_clear {
   struct rect_clear rc;
   VkRect2D rect;
   uint32_t first, count;
};

static void
layer_clear(struct sgxv_cmd_buffer *cmd, const struct rect_clear *rc, const VkRect2D *rect, uint32_t first,
            uint32_t count)
{
   const struct layer_clear c = {*rc, *rect, first, count};

   if (rc->aspects)
      util_dynarray_append(&cmd->layer_clears, c);
}

/* one more layer of the render that ends: what its beginning and its clears do to it */
static void
render_layer(struct sgxv_cmd_buffer *cmd, uint32_t layer)
{
   bool any = cmd->layer_begin.color_clear || cmd->layer_begin.depth_clear;
   struct sgxv_cmd *c;

   util_dynarray_foreach (&cmd->layer_clears, struct layer_clear, l)
      any |= layer - l->first < l->count;
   if (!any || !(c = sgxv_cmd_add(cmd, SGXV_CMD_BEGIN_RENDERING)))
      return;
   c->begin = cmd->layer_begin;
   c->begin.color.slice += layer;
   c->begin.zs.slice += layer;
   for (unsigned k = 0; k < c->begin.n_colors; k++)
      c->begin.colors[k].att.slice += layer;
   util_dynarray_foreach (&cmd->layer_clears, struct layer_clear, l)
      if (layer - l->first < l->count)
         clear_rect(cmd, &l->rc, &l->rect);
   sgxv_cmd_add(cmd, SGXV_CMD_END_RENDERING);
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdClearAttachments(VkCommandBuffer commandBuffer, uint32_t attachmentCount,
                         const VkClearAttachment *pAttachments, uint32_t rectCount,
                         const VkClearRect *pRects)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);

   if (!cmd->rendering) {
      sgxv_cmd_refuse(cmd, "a clear of attachments outside a render");
      return;
   }
   for (uint32_t i = 0; i < attachmentCount; i++) {
      const VkClearAttachment *a = &pAttachments[i];
      struct rect_clear rc = {.aspects = a->aspectMask};
      const struct sgxv_format *fmt =
         a->colorAttachment < MAX2(cmd->n_colors, 1) ? cmd->colors[a->colorAttachment] : NULL;

      if (a->colorAttachment == 0)
         fmt = cmd->color;
      if (!fmt)
         rc.aspects &= ~VK_IMAGE_ASPECT_COLOR_BIT;
      if (!cmd->has_depth)
         rc.aspects &= ~VK_IMAGE_ASPECT_DEPTH_BIT;
      if (!cmd->has_stencil)
         rc.aspects &= ~VK_IMAGE_ASPECT_STENCIL_BIT;
      if (rc.aspects & VK_IMAGE_ASPECT_COLOR_BIT) {
         stored_words(fmt, &a->clearValue.color, rc.words);
         rc.att = (uint8_t)a->colorAttachment;
         rc.planes = (uint8_t)color_planes(fmt);
      } else
         rc.zs = a->clearValue.depthStencil;
      for (uint32_t r = 0; r < rectCount; r++) {
         const uint32_t first = pRects[r].baseArrayLayer, n = pRects[r].layerCount;

         if (first + n > cmd->layers) {
            /* (a secondary command buffer isn't told the layers) */
            sgxv_cmd_refuse(cmd, "a clear of layers in a secondary command buffer");
            return;
         }
         if (!first && n)
            clear_rect(cmd, &rc, &pRects[r].rect);
         if (first + n > 1)
            layer_clear(cmd, &rc, &pRects[r].rect, MAX2(first, 1), first + n - MAX2(first, 1));
      }
   }
}

/* ---- rendering ---- */

/* a render pass's begin: the runtime's (as dynamic rendering), with VK_KHR_device_group's area for the one
 * device, when one is given, as the render's (the runtime doesn't pass it on) */
VKAPI_ATTR void VKAPI_CALL
sgxv_CmdBeginRenderPass2(VkCommandBuffer commandBuffer, const VkRenderPassBeginInfo *begin,
                         const VkSubpassBeginInfo *subpass)
{
   const VkDeviceGroupRenderPassBeginInfo *group = vk_find_struct_const(begin->pNext, DEVICE_GROUP_RENDER_PASS_BEGIN_INFO);
   VkRenderPassBeginInfo grouped;

   if (group && group->deviceRenderAreaCount) {
      grouped = *begin;
      grouped.renderArea = group->pDeviceRenderAreas[0];
      begin = &grouped;
   }
   vk_common_CmdBeginRenderPass2(commandBuffer, begin, subpass);
}

static bool
area_is_whole(const VkRect2D *a, uint32_t w, uint32_t h)
{
   return !a->offset.x && !a->offset.y && a->extent.width == w &&
          a->extent.height == h;
}

/* the attachment a view names, and its size */
static struct sgxv_attachment
attachment(const struct sgxv_image_view *view, uint32_t *w, uint32_t *h)
{
   struct sgxv_image *img = container_of(view->vk.image, struct sgxv_image, vk);

   *w = u_minify(img->vk.extent.width, view->vk.base_mip_level);
   *h = u_minify(img->vk.extent.height, view->vk.base_mip_level);
   /* (a 3D image's 2D view: the runtime has its slice in base_array_layer) */
   return (struct sgxv_attachment){img, view->vk.base_mip_level, view->vk.base_array_layer};
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdBeginRendering(VkCommandBuffer commandBuffer,
                       const VkRenderingInfo *info)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);
   /* (VK_KHR_device_group: the one device's area, when one is given, is the render's) */
   const VkDeviceGroupRenderPassBeginInfo *group = vk_find_struct_const(info->pNext, DEVICE_GROUP_RENDER_PASS_BEGIN_INFO);
   VkRenderingInfo grouped;

   if (group && group->deviceRenderAreaCount) {
      grouped = *info;
      grouped.renderArea = group->pDeviceRenderAreas[0];
      info = &grouped;
   }
   /* A suspended render is ended and a resumed one begun (VK_KHR_dynamic_rendering): a suspending render
    * stores every attachment and resolves none, a resuming one loads them, so the renders are the one
    * render the application recorded, in parts. The last part resolves. */
   VkRenderingInfo parts;
   VkRenderingAttachmentInfo part_colors[SGXV_COLOR_ATTACHMENTS_MAX], part_depth, part_stencil;
   const VkRenderingFlags part_flags = VK_RENDERING_SUSPENDING_BIT | VK_RENDERING_RESUMING_BIT;

   if ((info->flags & part_flags) && info->colorAttachmentCount <= SGXV_COLOR_ATTACHMENTS_MAX) {
      const bool suspend = info->flags & VK_RENDERING_SUSPENDING_BIT, resume = info->flags & VK_RENDERING_RESUMING_BIT;
      VkRenderingAttachmentInfo *all[SGXV_COLOR_ATTACHMENTS_MAX + 2];
      unsigned n = 0;

      parts = *info;
      for (uint32_t k = 0; k < info->colorAttachmentCount; k++) {
         part_colors[k] = info->pColorAttachments[k];
         all[n++] = &part_colors[k];
      }
      parts.pColorAttachments = part_colors;
      if (info->pDepthAttachment) {
         part_depth = *info->pDepthAttachment;
         parts.pDepthAttachment = &part_depth;
         all[n++] = &part_depth;
      }
      if (info->pStencilAttachment) {
         part_stencil = *info->pStencilAttachment;
         parts.pStencilAttachment = &part_stencil;
         all[n++] = &part_stencil;
      }
      for (unsigned k = 0; k < n; k++) {
         if (resume)
            all[k]->loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
         if (suspend) {
            all[k]->storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            all[k]->resolveMode = VK_RESOLVE_MODE_NONE;
         }
      }
      info = &parts;
   }
   const VkRenderingAttachmentInfo *ca =
      info->colorAttachmentCount && info->pColorAttachments[0].imageView ? &info->pColorAttachments[0]
                                                                         : NULL;
   const VkRenderingAttachmentInfo *da =
      info->pDepthAttachment && info->pDepthAttachment->imageView ? info->pDepthAttachment : NULL;
   const VkRenderingAttachmentInfo *sa =
      info->pStencilAttachment && info->pStencilAttachment->imageView ? info->pStencilAttachment : NULL;
   const VkRenderingAttachmentInfo *za = da ? da : sa;
   struct sgxv_cmd *c;
   struct rect_clear rc = {0}, crc[SGXV_COLOR_ATTACHMENTS_MAX] = {0};

   if (info->colorAttachmentCount > SGXV_COLOR_ATTACHMENTS_MAX) {
      sgxv_cmd_refuse(cmd, "rendering to more color attachments than maxColorAttachments");
      return;
   }
   if (da && sa && da->imageView != sa->imageView) {
      sgxv_cmd_refuse(cmd, "rendering with a stencil image of its own");
      return;
   }
   /* (a depth/stencil resolve: each aspect's mode, to one image) */
   const VkRenderingAttachmentInfo *dr = da && da->resolveMode && da->resolveImageView ? da : NULL;
   const VkRenderingAttachmentInfo *sr = sa && sa->resolveMode && sa->resolveImageView ? sa : NULL;
   if (dr && sr && dr->resolveImageView != sr->resolveImageView) {
      sgxv_cmd_refuse(cmd, "a depth and a stencil resolve to images of their own");
      return;
   }
   if (info->viewMask >> SGXV_VIEWS_MAX) {
      sgxv_cmd_refuse(cmd, "rendering to views past maxMultiviewViewCount");
      return;
   }
   c = sgxv_cmd_add(cmd, SGXV_CMD_BEGIN_RENDERING);
   if (!c)
      return;
   struct sgxv_cmd_begin_rendering *b = &c->begin;
   uint32_t cw = 0, ch = 0, zw = 0, zh = 0, samples = 0;
   bool same_size = true; /* the color attachments are all of one size */

   cmd->color = NULL;
   memset(cmd->colors, 0, sizeof(cmd->colors));
   cmd->n_colors = (uint8_t)info->colorAttachmentCount;
   b->n_colors = (uint8_t)info->colorAttachmentCount;
   memset(&cmd->resolve, 0, sizeof(cmd->resolve));
   /* (several color attachments: a render each, sgxv_cmd_buffer_replay; each of the render's size) */
   for (uint32_t k = 0; k < info->colorAttachmentCount; k++) {
      const VkRenderingAttachmentInfo *a = &info->pColorAttachments[k];

      if (!a->imageView)
         continue;
      VK_FROM_HANDLE(sgxv_image_view, view, a->imageView);
      uint32_t w, h;
      const struct sgxv_attachment at = attachment(view, &w, &h);
      const struct sgxv_format *fmt = sgxv_format(view->vk.format);

      if (at.img->layout != SGXV_IMAGE_LAYOUT_ROWS || !fmt || fmt->color == SGXV_COLOR_KIND_NONE ||
          (fmt->color == SGXV_COLOR_KIND_PLANES && at.img->planes != fmt->planes)) {
         sgxv_cmd_refuse(cmd, "rendering to an image that is not a color attachment");
         return;
      }
      if (samples && at.img->vk.samples != samples) {
         sgxv_cmd_refuse(cmd, "color attachments of different sample counts");
         return;
      }
      /* (attachments of different sizes: the render is the smallest's, each attachment's rows of its
       * own stride; the tiles past it in a larger one are loaded and stored back as they were) */
      same_size &= !cw || (w == cw && h == ch);
      cw = cw ? MIN2(cw, w) : w, ch = ch ? MIN2(ch, h) : h, samples = at.img->vk.samples;
      cmd->colors[k] = fmt;
      b->colors[k].att = at;
      /* The store is the resolve: a color image that is resolved and not kept, nor loaded, has the render
       * store to the resolve's image at once. Any other resolve is a copy of what was stored. */
      if (a->resolveMode != VK_RESOLVE_MODE_NONE && a->resolveImageView) {
         VK_FROM_HANDLE(sgxv_image_view, rview, a->resolveImageView);
         uint32_t rw, rh;
         const struct sgxv_attachment to = attachment(rview, &rw, &rh);

         if (a->storeOp != VK_ATTACHMENT_STORE_OP_STORE && a->loadOp != VK_ATTACHMENT_LOAD_OP_LOAD &&
             rw == w && rh == h && to.img->layout == SGXV_IMAGE_LAYOUT_ROWS && sgxv_format(rview->vk.format) == fmt) {
            b->colors[k].att = to;
         } else {
            cmd->resolve[k].from = at;
            cmd->resolve[k].to = to;
            cmd->resolve[k].area = info->renderArea;
         }
      }
   }
   cmd->color = cmd->colors[0];
   b->color = b->colors[0].att;
   if (za) {
      VK_FROM_HANDLE(sgxv_image_view, view, za->imageView);

      b->zs = attachment(view, &zw, &zh);
      if (b->zs.img->layout != SGXV_IMAGE_LAYOUT_ZLS) {
         sgxv_cmd_refuse(cmd, "a depth attachment of a color format");
         return;
      }
   }
   b->samples = samples ? samples : b->zs.img ? b->zs.img->vk.samples : 1;
   if (samples && b->zs.img && samples != b->zs.img->vk.samples) {
      sgxv_cmd_refuse(cmd, "attachments of different sample counts");
      return;
   }
   /* (a 4x color of a word format: the render is drawn one sample a pixel, SGXV_SAMPLES_WORD_RENDER) */
   for (uint32_t k = 0; k < info->colorAttachmentCount && b->samples > SGXV_SAMPLES_WORD_RENDER; k++)
      if (cmd->colors[k] && cmd->colors[k]->color != SGXV_COLOR_KIND_BYTES)
         b->samples = SGXV_SAMPLES_WORD_RENDER;
   /* the ZLS buffer is of the render's tile-padded size, the color's rows have a stride of their
    * own: the render is the depth attachment's size, which must be within the color's */
   b->w = za ? zw : cw ? cw : info->renderArea.offset.x + info->renderArea.extent.width;
   b->h = za ? zh : cw ? ch : info->renderArea.offset.y + info->renderArea.extent.height;
   if (cw && za && (sgxv_align_tile(zw) > sgxv_align_tile(cw) || sgxv_align_tile(zh) > sgxv_align_tile(ch))) {
      sgxv_cmd_refuse(cmd, "a depth attachment larger than the color one");
      return;
   }
   /* a clear of the whole target is the render's (sgxws_clear); of less, the target is
    * loaded and the area drawn over (clear_rect) */
   const bool whole = area_is_whole(&info->renderArea, b->w, b->h) && (!za || !cw || (zw >= cw && zh >= ch)) &&
                      same_size;

   for (uint32_t k = 0; k < info->colorAttachmentCount; k++) {
      const VkRenderingAttachmentInfo *a = &info->pColorAttachments[k];
      struct sgxv_color_begin *cb = &b->colors[k];

      if (!cb->att.img)
         continue;
      const bool clear = a->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR;

      stored_words(cmd->colors[k], &a->clearValue.color, cb->clear_words);
      cb->clear = clear && whole;
      cb->load = !cb->clear && !(whole && a->loadOp == VK_ATTACHMENT_LOAD_OP_DONT_CARE);
      if (clear && !whole) {
         crc[k].aspects = VK_IMAGE_ASPECT_COLOR_BIT;
         memcpy(crc[k].words, cb->clear_words, sizeof(crc[k].words));
         crc[k].att = (uint8_t)k;
         crc[k].planes = (uint8_t)color_planes(cmd->colors[k]);
      }
   }
   if (ca) {
      b->color_clear = b->colors[0].clear;
      b->clear_word = b->colors[0].clear_words[0];
      b->color_load = b->colors[0].load;
      rc = crc[0];
   }
   cmd->has_depth = da != NULL;
   cmd->has_stencil = sa != NULL;
   cmd->depth_format = da ? b->zs.img->vk.format : VK_FORMAT_UNDEFINED;
   if (za) {
      const bool d_clear = da && da->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR;
      const bool s_clear = sa && sa->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR;
      const struct sgxv_format *zf = sgxv_format(b->zs.img->vk.format);
      /* what the buffer has that must be there after: an aspect that is loaded, or that this render
       * doesn't have (the image's stencil beside its depth), or any outside the area */
      const bool d_keep = !whole || !da || (!d_clear && da->loadOp != VK_ATTACHMENT_LOAD_OP_DONT_CARE);
      const bool s_keep = zf->stencil && (!whole || !sa || (!s_clear && sa->loadOp !=
                                                                          VK_ATTACHMENT_LOAD_OP_DONT_CARE));

      b->zs_load = d_keep || s_keep;
      /* (a resolve reads the stored samples) */
      b->zs_store = b->zs_load || (da && da->storeOp == VK_ATTACHMENT_STORE_OP_STORE) ||
                    (sa && sa->storeOp == VK_ATTACHMENT_STORE_OP_STORE) || dr || sr;
      /* (a stencil clear is always a draw: the background sets depth alone) */
      b->depth_clear = d_clear && whole && !b->zs_load;
      if (d_clear && !b->depth_clear)
         rc.aspects |= VK_IMAGE_ASPECT_DEPTH_BIT;
      if (s_clear)
         rc.aspects |= VK_IMAGE_ASPECT_STENCIL_BIT;
      b->clear_depth = rc.zs.depth = d_clear ? da->clearValue.depthStencil.depth : 1.0f;
      rc.zs.stencil = s_clear ? sa->clearValue.depthStencil.stencil : 0;
   }
   memset(&cmd->zs_resolve, 0, sizeof(cmd->zs_resolve));
   if (dr || sr) {
      VK_FROM_HANDLE(sgxv_image_view, rview, (dr ? dr : sr)->resolveImageView);
      uint32_t rw, rh;

      cmd->zs_resolve.from = b->zs;
      cmd->zs_resolve.to = attachment(rview, &rw, &rh);
      cmd->zs_resolve.area = info->renderArea;
      cmd->zs_resolve.depth = dr ? dr->resolveMode : VK_RESOLVE_MODE_NONE;
      cmd->zs_resolve.stencil = sr ? sr->resolveMode : VK_RESOLVE_MODE_NONE;
   }
   cmd->rendering = true;
   cmd->render_stores = false;
   /* (views: layerCount is not used, the replay renders a layer a view) */
   b->view_mask = info->viewMask;
   cmd->view_mask = info->viewMask;
   cmd->draw_view = SGXV_VIEW_ALL;
   cmd->layers = info->viewMask ? 1 : MAX2(info->layerCount, 1);
   cmd->layer_begin = *b;
   if (cmd->layers > 1) {
      layer_clear(cmd, &rc, &info->renderArea, 1, cmd->layers - 1);
      for (uint32_t k = 1; k < info->colorAttachmentCount; k++)
         layer_clear(cmd, &crc[k], &info->renderArea, 1, cmd->layers - 1);
   }
   clear_rect(cmd, &rc, &info->renderArea);
   for (uint32_t k = 1; k < info->colorAttachmentCount; k++)
      clear_rect(cmd, &crc[k], &info->renderArea);
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdEndRendering(VkCommandBuffer commandBuffer)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);

   sgxv_cmd_add(cmd, SGXV_CMD_END_RENDERING);
   for (uint32_t layer = 1; layer < cmd->layers; layer++)
      render_layer(cmd, layer);
   util_dynarray_clear(&cmd->layer_clears);
   const uint32_t layers = cmd->layers;
   /* (the layers resolved: the views' (a region each), or the first layers) */
   const uint32_t views = cmd->view_mask ? cmd->view_mask : BITFIELD_BIT(0);

   cmd->layers = 1;
   cmd->rendering = false;
   cmd->view_mask = 0;
   cmd->view = 0;
   for (unsigned k = 0; k < SGXV_COLOR_ATTACHMENTS_MAX; k++) {
      if (!cmd->resolve[k].from.img)
         continue;
      const struct sgxv_attachment *f = &cmd->resolve[k].from, *t = &cmd->resolve[k].to;
      const VkRect2D *a = &cmd->resolve[k].area;
      VkImageCopy2 regions[SGXV_VIEWS_MAX];
      uint32_t n = 0;

      u_foreach_bit (v, views)
         regions[n++] = (VkImageCopy2){
            .sType = VK_STRUCTURE_TYPE_IMAGE_COPY_2,
            .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, f->level, f->slice + v, views == 1 ? layers : 1},
            .srcOffset = {a->offset.x, a->offset.y, 0},
            .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, t->level, t->slice + v, views == 1 ? layers : 1},
            .dstOffset = {a->offset.x, a->offset.y, 0},
            .extent = {a->extent.width, a->extent.height, 1},
         };
      const VkCopyImageInfo2 copy = {
         .sType = VK_STRUCTURE_TYPE_COPY_IMAGE_INFO_2,
         .srcImage = sgxv_image_to_handle(f->img),
         .dstImage = sgxv_image_to_handle(t->img),
         .regionCount = n,
         .pRegions = regions,
      };

      cmd->resolve[k].from.img = NULL;
      sgxv_CmdCopyImage2(commandBuffer, &copy);
   }
   if (cmd->zs_resolve.to.img) {
      u_foreach_bit (v, views) {
         struct sgxv_attachment f = cmd->zs_resolve.from, t = cmd->zs_resolve.to;

         f.slice += v;
         t.slice += v;
         sgxv_cmd_zs_resolve(cmd, &f, &t, &cmd->zs_resolve.area, views == 1 ? layers : 1,
                             cmd->zs_resolve.depth, cmd->zs_resolve.stencil);
      }
      cmd->zs_resolve.to.img = NULL;
   }
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdBindPipeline(VkCommandBuffer commandBuffer,
                     VkPipelineBindPoint bindPoint, VkPipeline _pipeline)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(sgxv_pipeline, p, _pipeline);

   if (!p || p->compute != (bindPoint == VK_PIPELINE_BIND_POINT_COMPUTE)) {
      sgxv_cmd_refuse(cmd, "no pipeline, or one of another bind point");
      return;
   }
   if (p->compute) {
      cmd->compute = p;
      return;
   }
   cmd->pipeline = p;
   vk_cmd_set_dynamic_graphics_state(&cmd->vk, &p->dynamic);
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdBindVertexBuffers2(VkCommandBuffer commandBuffer, uint32_t first,
                           uint32_t count, const VkBuffer *buffers,
                           const VkDeviceSize *offsets,
                           const VkDeviceSize *sizes,
                           const VkDeviceSize *strides)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);

   if (strides)
      vk_cmd_set_vertex_binding_strides(&cmd->vk, first, count, strides);
   for (uint32_t i = 0; i < count && first + i < SGXV_VERTEX_BINDINGS_MAX;
        i++) {
      cmd->vbs[first + i].buffer = sgxv_buffer_from_handle(buffers[i]);
      cmd->vbs[first + i].offset = offsets[i];
   }
}

/* VK_KHR_maintenance5: the indices past size read as past the buffer's end (0) */
VKAPI_ATTR void VKAPI_CALL
sgxv_CmdBindIndexBuffer2KHR(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset,
                            VkDeviceSize size, VkIndexType indexType)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);

   cmd->ib.buffer = sgxv_buffer_from_handle(buffer);
   cmd->ib.offset = offset;
   cmd->ib.size = size;
   cmd->ib.type = indexType;
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdBindIndexBuffer(VkCommandBuffer commandBuffer, VkBuffer buffer,
                        VkDeviceSize offset, VkIndexType indexType)
{
   sgxv_CmdBindIndexBuffer2KHR(commandBuffer, buffer, offset, VK_WHOLE_SIZE, indexType);
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdBindDescriptorSets(VkCommandBuffer commandBuffer,
                           VkPipelineBindPoint bindPoint,
                           VkPipelineLayout layout, uint32_t firstSet,
                           uint32_t count, const VkDescriptorSet *sets,
                           uint32_t dynamicOffsetCount,
                           const uint32_t *dynamicOffsets)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);
   struct sgxv_bound_set *bound = bindPoint == VK_PIPELINE_BIND_POINT_COMPUTE ? cmd->compute_sets : cmd->sets;
   uint32_t d = 0;

   for (uint32_t i = 0; i < count; i++) {
      VK_FROM_HANDLE(sgxv_descriptor_set, set, sets[i]);
      const uint32_t s = firstSet + i;

      if (s >= SGXV_SETS_MAX) {
         sgxv_cmd_refuse(cmd, "a descriptor set past the fourth");
         return;
      }
      bound[s].set = set;
      bound[s].pushed = false;
      memset(bound[s].dyn, 0, sizeof(bound[s].dyn));
      for (uint32_t k = 0; set && k < set->layout->n_dyn; k++) {
         const uint32_t off = d < dynamicOffsetCount ? dynamicOffsets[d++] : 0;

         if (k < ARRAY_SIZE(bound[s].dyn))
            bound[s].dyn[k] = off;
      }
   }
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdPushConstants(VkCommandBuffer commandBuffer, VkPipelineLayout layout,
                      VkShaderStageFlags stages, uint32_t offset, uint32_t size,
                      const void *values)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);

   if (offset + size > sizeof(cmd->push)) {
      sgxv_cmd_refuse(cmd, "push constants past 128 bytes");
      return;
   }
   memcpy((uint8_t *)cmd->push + offset, values, size);
}

/* VK_KHR_maintenance6: the binds and pushes of a stage mask, each bind point's the same as the first form */
VKAPI_ATTR void VKAPI_CALL
sgxv_CmdBindDescriptorSets2KHR(VkCommandBuffer commandBuffer, const VkBindDescriptorSetsInfoKHR *info)
{
   if (info->stageFlags & VK_SHADER_STAGE_COMPUTE_BIT)
      sgxv_CmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, info->layout, info->firstSet,
                                 info->descriptorSetCount, info->pDescriptorSets, info->dynamicOffsetCount,
                                 info->pDynamicOffsets);
   if (info->stageFlags & VK_SHADER_STAGE_ALL_GRAPHICS)
      sgxv_CmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, info->layout, info->firstSet,
                                 info->descriptorSetCount, info->pDescriptorSets, info->dynamicOffsetCount,
                                 info->pDynamicOffsets);
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdPushConstants2KHR(VkCommandBuffer commandBuffer, const VkPushConstantsInfoKHR *info)
{
   sgxv_CmdPushConstants(commandBuffer, info->layout, info->stageFlags, info->offset, info->size, info->pValues);
}

/* the ISPC word of one face (as the gallium driver's, sgx_draw.c stencil_word) */
static uint32_t
stencil_word(const struct vk_stencil_test_face_state *f, bool write)
{
   static const uint8_t op[] = {
      [VK_STENCIL_OP_KEEP] = SGX_TA_STENCILOP_KEEP,
      [VK_STENCIL_OP_ZERO] = SGX_TA_STENCILOP_ZERO,
      [VK_STENCIL_OP_REPLACE] = SGX_TA_STENCILOP_REPLACE,
      [VK_STENCIL_OP_INCREMENT_AND_CLAMP] = SGX_TA_STENCILOP_INCR,
      [VK_STENCIL_OP_DECREMENT_AND_CLAMP] = SGX_TA_STENCILOP_DECR,
      [VK_STENCIL_OP_INVERT] = SGX_TA_STENCILOP_INVERT,
      [VK_STENCIL_OP_INCREMENT_AND_WRAP] = SGX_TA_STENCILOP_INCR_WRAP,
      [VK_STENCIL_OP_DECREMENT_AND_WRAP] = SGX_TA_STENCILOP_DECR_WRAP,
   };
   uint32_t w;

   sgx_pack(&w, TA_STATE_ISPC, ispc)
   {
      ispc.write_mask = write ? f->write_mask : 0;
      ispc.compare_mask = f->compare_mask;
      ispc.zpass = op[f->op.pass];
      ispc.zfail = op[f->op.depth_fail];
      ispc.sfail = op[f->op.fail];
      ispc.func = f->op.compare; /* (VkCompareOp's order is GL's) */
   }
   return w;
}

static bool
is_triangles(VkPrimitiveTopology t)
{
   return t >= VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

/*
 * A draw's depth bias on the SGX544 (sgx544-a31.md "Spec answers", Q3): whole units and a whole
 * slope factor, -16 to 15, in the draw's ISP words, and a unit for the render (0x0424) of
 * 2^(unit_log2 + 23) float32 steps at the depth. That is Vulkan's unit r for D32_SFLOAT at
 * unit_log2 -23; the constant is then whole units of a power of two of r, the most the field
 * holds, which keeps a constant past 15 and a fraction both, and a render takes one unit (a draw
 * with another ends it: sgxws_544_bias_unit). For a d-bit unorm buffer r is 2^-d at every depth,
 * which no power of the depth's step is (on the A31 the unit's exponent is the pixel's, or near
 * it: no fixed unit_log2 gave r or 2r over 0.3 to 0.5 and 0.17 both), so the constant is added to
 * the viewport's depth offset instead: exact, after clipping as Vulkan's is. Without a kernel that
 * takes the unit, a float buffer's constant is whole units of the kernel's.
 */
#define SGXV_BIAS_UNITS_MAX       15
#define SGXV_BIAS_UNITS_MIN       (-16)
#define SGXV_BIAS_LOG2_F32        (-23) /* one float32 step */
#define SGXV_BIAS_LOG2_MIN        (-128)
#define SGXV_BIAS_LOG2_MAX        127

static void
depth_bias(const struct sgxv_cmd_buffer *cmd, float constant, float slope, struct sgxws_state *st)
{
   struct sgxv_device *dev = container_of(cmd->vk.base.device, struct sgxv_device, vk);
   const enum pipe_format zf = vk_format_to_pipe_format(cmd->depth_format);
   const struct util_format_description *desc = util_format_description(zf);
   const int depth_ch = desc ? util_format_get_first_non_void_channel(zf) : -1;
   int k = 0;

   st->depth_bias = true;
   st->bias_factor = slope;
   st->bias_units = (int32_t)lroundf(constant);
   /* a unorm buffer's fixed step: the viewport's offset (the hardware's units only for the slope) */
   if (depth_ch >= 0 && desc->channel[depth_ch].type == UTIL_FORMAT_TYPE_UNSIGNED &&
       desc->channel[depth_ch].normalized) {
      st->vp_translate[2] += ldexpf(constant, -(int)desc->channel[depth_ch].size);
      st->bias_units = 0;
      return;
   }
   if (!sgxws_bias_unit_ok(dev->pdev->ws))
      return;
   /* the constant as units of 2^k r, the most of them the field holds */
   if (constant != 0.0f)
      k = (int)ceilf(log2f(fabsf(constant) / SGXV_BIAS_UNITS_MAX));
   st->bias_units = CLAMP((int32_t)lroundf(ldexpf(constant, -k)), SGXV_BIAS_UNITS_MIN, SGXV_BIAS_UNITS_MAX);
   st->bias_unit = true;
   st->bias_unit_log2 = (int8_t)CLAMP(SGXV_BIAS_LOG2_F32 + k, SGXV_BIAS_LOG2_MIN, SGXV_BIAS_LOG2_MAX);
}

/* the draw's state from the pipeline and the dynamic state; false when it draws nothing */
static bool
draw_state(struct sgxv_cmd_buffer *cmd, struct sgxws_state *st)
{
   const struct vk_dynamic_graphics_state *dyn = &cmd->vk.dynamic_graphics_state;
   const VkViewport *vp = &dyn->vp.viewports[0];
   const VkRect2D *sc = &dyn->vp.scissors[0];
   const bool triangles = is_triangles(dyn->ia.primitive_topology);
   float x0, x1, y0, y1;

   if (dyn->rs.rasterizer_discard_enable ||
       (triangles && dyn->rs.cull_mode == VK_CULL_MODE_FRONT_AND_BACK))
      return false;
   memset(st, 0, sizeof(*st));
   st->cull = !triangles                                   ? 0
              : dyn->rs.cull_mode == VK_CULL_MODE_BACK_BIT  ? SGXWS_BACK
              : dyn->rs.cull_mode == VK_CULL_MODE_FRONT_BIT ? SGXWS_FRONT
                                                            : 0;
   /* (the same sense as Vulkan's: sgxv_pipeline.c, the top) */
   st->front_ccw = dyn->rs.front_face == VK_FRONT_FACE_COUNTER_CLOCKWISE;
   /* (the color mask is the program's attachment's: draw_fs) */
   st->line_width = dyn->rs.line.width;
   /* depth: the attachment's test and write (a render without one has none) */
   if (cmd->has_depth && dyn->ds.depth.test_enable) {
      st->depth_func = SGXV_DEPTH_FUNC_BASE + dyn->ds.depth.compare_op;
      st->depth_write = dyn->ds.depth.write_enable;
   }
   if (cmd->has_stencil && dyn->ds.stencil.test_enable) {
      const struct vk_stencil_test_face_state *f = &dyn->ds.stencil.front, *b = &dyn->ds.stencil.back;

      /* the hardware's first group is the back faces' with front_ccw set (sgx_draw.c build_stencil);
       * a line's or a point's is the front's alone */
      st->stencil = true;
      if (triangles && st->front_ccw) {
         f = &dyn->ds.stencil.back;
         b = &dyn->ds.stencil.front;
      }
      st->two_sided = triangles;
      st->ispc[0] = stencil_word(f, dyn->ds.stencil.write_enable);
      st->ispc[1] = stencil_word(b, dyn->ds.stencil.write_enable);
      st->stencil_ref[0] = f->reference;
      st->stencil_ref[1] = b->reference;
   }
   /* the viewport as GL's for a framebuffer object (sgxv_pipeline.c): NDC -1 at
    * the first row in memory, depth -1 to 1 onto minDepth to maxDepth */
   st->vp_scale[0] = vp->width / 2.0f;
   st->vp_scale[1] = vp->height / 2.0f;
   st->vp_scale[2] = (vp->maxDepth - vp->minDepth) / 2.0f;
   st->vp_translate[0] = vp->x + vp->width / 2.0f;
   st->vp_translate[1] = vp->y + vp->height / 2.0f;
   st->vp_translate[2] = (vp->maxDepth + vp->minDepth) / 2.0f;
   if (triangles && dyn->rs.depth_bias.enable && st->depth_func)
      depth_bias(cmd, dyn->rs.depth_bias.constant_factor, dyn->rs.depth_bias.slope_factor, st);
   /* the pixels it reaches: the viewport's rectangle and the scissor (the target's size bounds
    * them at the replay, sgxv_draw.c) */
   x0 = MIN2(vp->x, vp->x + vp->width);
   x1 = MAX2(vp->x, vp->x + vp->width);
   y0 = MIN2(vp->y, vp->y + vp->height);
   y1 = MAX2(vp->y, vp->y + vp->height);
   st->clip.x0 = (uint32_t)CLAMP(MAX2(x0, (float)sc->offset.x), 0.0f, SGXV_CLIP_MAX);
   st->clip.y0 = (uint32_t)CLAMP(MAX2(y0, (float)sc->offset.y), 0.0f, SGXV_CLIP_MAX);
   st->clip.x1 = (uint32_t)CLAMP(ceilf(MIN2(x1, (float)sc->offset.x + sc->extent.width)), 0.0f,
                                 SGXV_CLIP_MAX);
   st->clip.y1 = (uint32_t)CLAMP(ceilf(MIN2(y1, (float)sc->offset.y + sc->extent.height)), 0.0f,
                                 SGXV_CLIP_MAX);
   return st->clip.x0 < st->clip.x1 && st->clip.y0 < st->clip.y1;
}

/* VkBlendFactor's as the blend epilogue's (enum sgx2_blend_factor, GL's order); the dual-source
 * ones the program's own (SGXV_BLEND_FACTOR_SRC1_*, sgxv_lower_color) */
static const uint8_t blend_factor[] = {
   [VK_BLEND_FACTOR_ZERO] = SGX2_BLEND_FACTOR_ZERO,
   [VK_BLEND_FACTOR_ONE] = SGX2_BLEND_FACTOR_ONE,
   [VK_BLEND_FACTOR_SRC_COLOR] = SGX2_BLEND_FACTOR_SRC_COLOR,
   [VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR] = SGX2_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
   [VK_BLEND_FACTOR_DST_COLOR] = SGX2_BLEND_FACTOR_DST_COLOR,
   [VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR] = SGX2_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
   [VK_BLEND_FACTOR_SRC_ALPHA] = SGX2_BLEND_FACTOR_SRC_ALPHA,
   [VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA] = SGX2_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
   [VK_BLEND_FACTOR_DST_ALPHA] = SGX2_BLEND_FACTOR_DST_ALPHA,
   [VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA] = SGX2_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
   [VK_BLEND_FACTOR_CONSTANT_COLOR] = SGX2_BLEND_FACTOR_CONST_COLOR,
   [VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR] = SGX2_BLEND_FACTOR_ONE_MINUS_CONST_COLOR,
   [VK_BLEND_FACTOR_CONSTANT_ALPHA] = SGX2_BLEND_FACTOR_CONST_ALPHA,
   [VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA] = SGX2_BLEND_FACTOR_ONE_MINUS_CONST_ALPHA,
   [VK_BLEND_FACTOR_SRC_ALPHA_SATURATE] = SGX2_BLEND_FACTOR_SRC_ALPHA_SATURATE,
   [VK_BLEND_FACTOR_SRC1_COLOR] = SGXV_BLEND_FACTOR_SRC1_COLOR,
   [VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR] = SGXV_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR,
   [VK_BLEND_FACTOR_SRC1_ALPHA] = SGXV_BLEND_FACTOR_SRC1_ALPHA,
   [VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA] = SGXV_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA,
};

static bool
blend_reads_src1(VkBlendFactor f)
{
   return f >= VK_BLEND_FACTOR_SRC1_COLOR && f <= VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
}

static bool
blend_reads_constant(VkBlendFactor f)
{
   return f >= VK_BLEND_FACTOR_CONSTANT_COLOR && f <= VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
}

/* the blend constants packed BGRA8, as the epilogue takes them (sgx2_blend.color) */
#define SGXV_BLEND_COLOR_A_SHIFT 24
#define SGXV_BLEND_COLOR_R_SHIFT 16
#define SGXV_BLEND_COLOR_G_SHIFT 8
#define SGXV_BLEND_COLOR_B_SHIFT 0

/* color attachment att's blend (VkBlendOp's order is the epilogue's, enum sgx2_blend_func), the
 * blend constants only when a factor reads them (one variant for every other color), and the
 * channels its write mask keeps */
static void
draw_blend(const struct vk_dynamic_graphics_state *dyn, unsigned att, const struct sgxv_format *fmt,
           struct sgxv_key *key)
{
   const struct vk_color_blend_attachment_state *a = &dyn->cb.attachments[att];
   struct sgx2_blend *b = &key->blend;
   uint8_t channels = 0; /* those the format has */

   if (!fmt || dyn->cb.attachment_count <= att || !a->write_mask)
      return;
   /* (a logic op takes blending's place, on the formats of integers and normalized integers; the
    * others' colors go through as they are) */
   const bool logic = dyn->cb.logic_op_enable && sgxv_format_logic_op(fmt);
   const bool dual = !dyn->cb.logic_op_enable && a->blend_enable &&
                     (blend_reads_src1(a->src_color_blend_factor) || blend_reads_src1(a->dst_color_blend_factor) ||
                      blend_reads_src1(a->src_alpha_blend_factor) || blend_reads_src1(a->dst_alpha_blend_factor));
   const bool packs = sgxv_program_packs(fmt) || dual;
   const bool red_first = fmt->red_first && !packs;
   const bool blends = a->blend_enable && !dyn->cb.logic_op_enable;

   for (unsigned c = 0; c < SGXV_VEC4_COMPS; c++)
      if (util_format_get_component_bits(fmt->api, UTIL_FORMAT_COLORSPACE_RGB, c))
         channels |= BITFIELD_BIT(c);
   /* (a blend's alpha is the format's even if it has none: the channels it lacks are left as the
    * attachment has them, 0 and 1) */
   const uint8_t kept = (blends ? BITFIELD_MASK(SGXV_VEC4_COMPS) : channels) &
                        ~(a->write_mask & channels);

   b->keep = (kept & VK_COLOR_COMPONENT_R_BIT ? (red_first ? SGX2_BLEND_KEEP_B_FLAG : SGX2_BLEND_KEEP_R_FLAG) : 0) |
             (kept & VK_COLOR_COMPONENT_G_BIT ? SGX2_BLEND_KEEP_G_FLAG : 0) |
             (kept & VK_COLOR_COMPONENT_B_BIT ? (red_first ? SGX2_BLEND_KEEP_R_FLAG : SGX2_BLEND_KEEP_B_FLAG) : 0) |
             (kept & VK_COLOR_COMPONENT_A_BIT ? SGX2_BLEND_KEEP_A_FLAG : 0);
   if (logic && dyn->cb.logic_op != VK_LOGIC_OP_COPY) {
      b->enable = true;
      b->logicop = (uint8_t)(vk_logic_op_to_pipe(dyn->cb.logic_op) + SGX2_LOGICOP_BIAS);
      return;
   }
   if (!blends) {
      if (!b->keep)
         return;
      b->enable = true;
      b->rgb_func = b->alpha_func = SGX2_BLEND_FUNC_ADD;
      b->rgb_src = b->alpha_src = SGX2_BLEND_FACTOR_ONE;
      b->rgb_dst = b->alpha_dst = SGX2_BLEND_FACTOR_ZERO;
      return;
   }
   b->enable = true;
   b->rgb_func = (uint8_t)a->color_blend_op;
   b->alpha_func = (uint8_t)a->alpha_blend_op;
   b->rgb_src = blend_factor[a->src_color_blend_factor];
   b->rgb_dst = blend_factor[a->dst_color_blend_factor];
   b->alpha_src = blend_factor[a->src_alpha_blend_factor];
   b->alpha_dst = blend_factor[a->dst_alpha_blend_factor];
   if (!blend_reads_constant(a->src_color_blend_factor) &&
       !blend_reads_constant(a->dst_color_blend_factor) &&
       !blend_reads_constant(a->src_alpha_blend_factor) &&
       !blend_reads_constant(a->dst_alpha_blend_factor))
      return;
   const float *k = dyn->cb.blend_constants;

   if (packs)
      memcpy(key->blend_constants, k, sizeof(key->blend_constants));
   else
      b->color = (uint32_t)float_to_ubyte(k[3]) << SGXV_BLEND_COLOR_A_SHIFT |
                  (uint32_t)float_to_ubyte(k[red_first ? 2 : 0]) << SGXV_BLEND_COLOR_R_SHIFT |
                  (uint32_t)float_to_ubyte(k[1]) << SGXV_BLEND_COLOR_G_SHIFT |
                  (uint32_t)float_to_ubyte(k[red_first ? 0 : 2]) << SGXV_BLEND_COLOR_B_SHIFT;
}

const struct sgxv_descriptor *
sgxv_cmd_descriptor(const struct sgxv_cmd_buffer *cmd, const struct sgxv_desc_ref *ref, uint32_t *dyn)
{
   const struct sgxv_descriptor_set *set = ref->set < SGXV_SETS_MAX ? cmd->sets[ref->set].set : NULL;
   const struct sgxv_binding_layout *bl =
      set && ref->binding < set->layout->n_bindings ? &set->layout->bindings[ref->binding] : NULL;

   if (!bl || ref->elem >= bl->count)
      return NULL;
   if (dyn)
      *dyn = (bl->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC ||
              bl->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) &&
                   bl->dyn + ref->elem < SGXV_DYNAMIC_BUFFERS_MAX
                ? cmd->sets[ref->set].dyn[bl->dyn + ref->elem]
                : 0;
   return &set->descs[bl->desc + ref->elem];
}

/* a texture unit of the draw's; false with *why set when it can't be read */
static bool
draw_tex_unit(struct sgxv_cmd_buffer *cmd, const struct sgxv_pipeline *p, unsigned unit,
              struct sgxv_tex_unit *u, struct sgxv_cmd_draw *dr, const char **why)
{
   const struct sgxv_descriptor *d = sgxv_cmd_descriptor(cmd, &p->tex[unit], NULL);
   const struct sgxv_descriptor *s =
      p->tex_sampled & BITFIELD_BIT(unit) ? sgxv_cmd_descriptor(cmd, &p->tex_sampler[unit], NULL) : NULL;

   if (d && d->texels) {
      const struct sgxv_buffer *buf = container_of(d->texels->buffer, struct sgxv_buffer, vk);
      const struct sgxv_format *fmt = sgxv_format(d->texels->format);

      if (!buf->mem || !fmt)
         return true; /* (every texel 0) */
      u->buffer_format = fmt->api;
      u->elements = (uint32_t)d->texels->elements;
      u->t[SGX544_TEX_BASE_WORD] = buf->mem->bo.va + (uint32_t)(buf->offset + d->texels->offset);
      return true;
   }
   if (!d || !d->view || (p->tex_sampled & BITFIELD_BIT(unit) && (!s || !s->sampler))) {
      *why = "a draw sampling an image or a sampler that isn't written";
      return false;
   }
   if (!sgxv_tex_unit_fill(d->view, s ? s->sampler : NULL, u, why))
      return false;
   struct sgxv_image *img = container_of(d->view->vk.image, struct sgxv_image, vk);

   if (img->tex)
      dr->images[dr->n_images++] = img;
   return true;
}

/* a storage image or texel buffer as the program has it, and the image */
static struct sgxv_image *
image_unit(const struct sgxv_descriptor *d, struct sgxv_image_unit *u)
{
   if (d && d->texels) {
      const struct sgxv_buffer *buf = container_of(d->texels->buffer, struct sgxv_buffer, vk);
      const struct sgxv_format *fmt = sgxv_format(d->texels->format);

      if (buf->mem && fmt)
         *u = (struct sgxv_image_unit){.va = buf->mem->bo.va + (uint32_t)(buf->offset + d->texels->offset),
                                       .w = (uint32_t)d->texels->elements, .h = 1, .d = 1,
                                       .format = fmt->api};
      return NULL;
   }
   if (!d || !d->view)
      return NULL;
   const struct vk_image_view *v = &d->view->vk;
   struct sgxv_image *img = container_of(v->image, struct sgxv_image, vk);
   const struct sgxv_format *fmt = sgxv_format(v->format);
   const uint32_t level = v->base_mip_level;
   const bool volume = img->vk.image_type == VK_IMAGE_TYPE_3D;

   if (!img->mem || !fmt)
      return NULL;
   *u = (struct sgxv_image_unit){
      .va = sgxv_image_va(img) + (uint32_t)sgxv_image_slice_at(img, level, volume ? 0 : v->base_array_layer),
      .stride = img->level[level].stride_px * util_format_get_blocksize(img->rows_format),
      .slice_stride = volume ? (uint32_t)img->level[level].slice_bytes : (uint32_t)img->layer_stride,
      .w = u_minify(img->vk.extent.width, level),
      .h = u_minify(img->vk.extent.height, level),
      .d = volume ? u_minify(img->vk.extent.depth, level) : v->layer_count,
      .format = img->planes > 1 ? fmt->api : sgxv_rows_format(fmt, img->vk.usage),
      .plane_stride = img->planes > 1 ? (uint32_t)img->level[level].plane_bytes : 0,
   };
   return img;
}

static void
key_clear(struct sgxv_key *k)
{
   memset(k->values, 0, sizeof(k->values));
   memset((uint8_t *)k + SGXV_KEY_TAIL_OFFSET, 0, sizeof(*k) - SGXV_KEY_TAIL_OFFSET);
}

enum draw_pass {
   DRAW_ALL,       /* the draw as it is */
   DRAW_EFFECTS,   /* late tests: the program's side effects alone, no test, nothing else written */
   DRAW_NO_STORES, /* late tests: the draw, its program's memory writes left out */
};

/* the draw's values and texture units from the bound sets and push constants: of the fragment program,
 * and the vertex program's; false with *why set when a descriptor can't be read */
static bool
draw_keys(struct sgxv_cmd_buffer *cmd, struct sgxv_key *key, struct sgxv_key *vkey, struct sgxv_cmd_draw *dr,
          const char **why)
{
   const struct sgxv_device *dev = container_of(cmd->vk.base.device, struct sgxv_device, vk);
   const struct sgxv_pipeline *p = cmd->pipeline;

   /* (what a variant is made from and found by, sgxv_pipeline.c key_words: the values, the texture units
    * of each stage's and the images, all written below, and the fields past them; the units a stage
    * doesn't sample are left as they are, never read) */
   key_clear(key);
   key_clear(vkey);
   key->front_invert = p->reads_front_face && cmd->vk.dynamic_graphics_state.rs.front_face ==
                                                 VK_FRONT_FACE_CLOCKWISE;
   memcpy(key->values, cmd->push,
          MIN2(p->push_dwords, SGXV_PUSH_DWORDS_MAX) * sizeof(uint32_t));
   for (unsigned k = 0; k < p->n_ubos; k++) {
      uint32_t dyn = 0;
      const struct sgxv_descriptor *d = sgxv_cmd_descriptor(cmd, &p->ubo[k], &dyn);

      /* (one never written is only wrong if it is read) */
      key->values[SGXV_UBO_BASE_K + k] = d && d->va ? d->va + dyn : dev->unwritten.va;
      key->values[SGXV_BUFFER_SIZE_K + k] = d ? d->range : 0;
   }
   key->values[SGXV_SCRATCH_K] = dev->scratch.va;
   key->values[SGXV_QUAD_K] = p->cs.quad;
   key->values[SGXV_VIEW_INDEX_K] = cmd->view;
   if (p->point_coord) {
      const VkViewport *v = &cmd->vk.dynamic_graphics_state.vp.viewports[0];
      const float vp[SGXV_VIEWPORT_DWORDS] = {v->width * 0.5f, v->height * 0.5f, v->x + v->width * 0.5f,
                                              v->y + v->height * 0.5f};

      memcpy(&key->values[SGXV_VIEWPORT_K], vp, sizeof(vp));
   }
   /* the values the vertex program fetches (sgxv_pipeline.values_reg), in the command buffer's memory */
   if (p->n_fetched) {
      /* (only the slots the DMAs read; the last draw's place when they are its values) */
      const unsigned n = SGXV_FETCHED_SLOTS(p->n_fetched) * SGXV_VEC4_COMPS;
      uint32_t values[SGXV_FETCHED_VALUES_MAX] = {0};

      for (unsigned j = 0; j < p->n_fetched; j++)
         values[j] = key->values[p->fetched[j]];
      if (cmd->last_values_va && cmd->last_values_n == n &&
          !memcmp(cmd->last_values, values, n * sizeof(uint32_t))) {
         dr->values_va = cmd->last_values_va;
         dr->values = cmd->last_values_host;
      } else {
         uint32_t *w = cmd_space(cmd, n * sizeof(uint32_t), &dr->values_va);
         uint32_t *h = cmd_host(cmd, n * sizeof(uint32_t));

         if (!w || !h) {
            *why = "no memory for the vertex program's fetched values";
            return false;
         }
         memcpy(w, values, n * sizeof(uint32_t));
         memcpy(h, values, n * sizeof(uint32_t));
         dr->values = h;
         memcpy(cmd->last_values, values, n * sizeof(uint32_t));
         cmd->last_values_n = n;
         cmd->last_values_va = dr->values_va;
         cmd->last_values_host = h;
      }
   }
   /* (a value the stage doesn't read makes no variant) */
   for (unsigned k = 0; k < SGXV_VALUES_MAX; k++) {
      vkey->values[k] = BITSET_TEST(p->vs.values, k) ? key->values[k] : 0;
      /* (a hoisted one stays too, in fs.values: the draw's sa values are worked out from it,
       * sgxv_variant_xsa) */
      if (!BITSET_TEST(p->fs.values, k))
         key->values[k] = 0;
   }
   for (unsigned k = 0; k < p->n_images; k++) {
      image_unit(sgxv_cmd_descriptor(cmd, &p->image[k], NULL), &key->image[k]);
      vkey->image[k] = key->image[k];
   }
   u_foreach_bit (unit, p->vs_units | p->fs_units) {
      struct sgxv_tex_unit u = {0};

      if (!draw_tex_unit(cmd, p, unit, &u, dr, why))
         return false;
      if (p->fs_units & BITFIELD_BIT(unit))
         memcpy(&key->tex[unit], &u, sizeof(u));
      if (p->vs_units & BITFIELD_BIT(unit))
         memcpy(&vkey->tex[unit], &u, sizeof(u));
   }
   return true;
}

/* the bytes from offset to the buffer's end */
static VkDeviceSize
buffer_left(const struct sgxv_buffer *buf, VkDeviceSize offset)
{
   return offset < buf->vk.size ? buf->vk.size - offset : 0;
}

/* the channels of a PLANES color's texel a plane has (its word's) */
static unsigned
plane_channels(const struct sgxv_format *fmt)
{
   return util_format_get_nr_components(fmt->api) / fmt->planes;
}

/* the blend epilogue of a plane of a PLANES color: none (the format reports no blend), but the
 * channels of the plane's word its write mask keeps and a logic op. Whether the mask writes any of them */
static bool
plane_blend(const struct vk_dynamic_graphics_state *dyn, unsigned att, const struct sgxv_format *fmt,
            unsigned plane, struct sgxv_key *key)
{
   const unsigned per = plane_channels(fmt);
   const uint8_t mask = (dyn->cb.attachments[att].write_mask >> (plane * per)) & BITFIELD_MASK(per);
   struct sgx2_blend *b = &key->blend;

   const bool logic = dyn->cb.logic_op_enable && dyn->cb.logic_op != VK_LOGIC_OP_COPY &&
                      sgxv_format_logic_op(fmt);

   if (!mask)
      return false;
   if (mask == BITFIELD_MASK(per) && !logic)
      return true;
   b->enable = true;
   /* (a logic op on the plane's word, sgxv_lower_color) */
   if (logic)
      b->logicop = (uint8_t)(vk_logic_op_to_pipe(dyn->cb.logic_op) + SGX2_LOGICOP_BIAS);
   b->rgb_func = b->alpha_func = SGX2_BLEND_FUNC_ADD;
   b->rgb_src = b->alpha_src = SGX2_BLEND_FACTOR_ONE;
   b->rgb_dst = b->alpha_dst = SGX2_BLEND_FACTOR_ZERO;
   b->keep = (mask & VK_COLOR_COMPONENT_R_BIT ? 0 : SGX2_BLEND_KEEP_R_FLAG) |
             (mask & VK_COLOR_COMPONENT_G_BIT ? 0 : SGX2_BLEND_KEEP_G_FLAG);
   return true;
}

/*
 * Late tests. A fragment program that writes memory, without early_fragment_tests, has its depth and
 * stencil tests after it: its side effects are for every pixel the draw covers, whatever the tests
 * say. The SGX544's ISP tests a translucent draw before its pixel task (a depth-feedback draw's depth
 * test waits for it, its stencil test doesn't), so such a draw whose tests can fail is two draws:
 * the draw itself with a variant that writes no memory (DRAW_NO_STORES: its color, depth and
 * stencil), then the program with no tests and no color written (DRAW_EFFECTS: its stores and
 * atomics, once a pixel). Wrong only for a program whose color reads what its atomics return.
 */
/* The fragment program of a draw for color attachment att (sgxv_key.att) and its plane, from the draw's
 * key (its values and units), and its words: the color mask, the pass type and the samples' texture
 * words. A discard that the attachment's blend can't keep may clear the shared state's depth write
 * (st). False with *why set when it can't be drawn; the program is the caller's to let go of */
static bool
draw_fs(struct sgxv_cmd_buffer *cmd, struct sgxv_pipeline *p, unsigned att, unsigned plane,
        struct sgxv_key *keyp, bool triangles, enum draw_pass pass, struct sgxws_state *st,
        struct sgxv_draw_att *out, const char **why)
{
   struct sgxv_device *dev = container_of(cmd->vk.base.device, struct sgxv_device, vk);
   const struct vk_dynamic_graphics_state *dyn = &cmd->vk.dynamic_graphics_state;
   const struct sgxv_format *fmt = p->colors[att];
   const struct sgxv_format *target = att ? cmd->colors[att] : cmd->color;
   /* (the draw's key, its fields for one attachment set here: no copy of it a target) */
   struct sgxv_key *key = keyp;
   bool writes = pass != DRAW_EFFECTS && target && dyn->cb.attachment_count > att &&
                 dyn->cb.attachments[att].write_mask;
   const bool stores = p->fs_stores && pass != DRAW_NO_STORES;

   key->att = (uint8_t)att;
   key->plane = (uint8_t)plane;
   key->no_stores = pass == DRAW_NO_STORES;
   key->effects = pass == DRAW_EFFECTS;
   key->keeps_tile = false;
   memset(&key->blend, 0, sizeof(key->blend));
   memset(key->blend_constants, 0, sizeof(key->blend_constants));
   if (fmt && fmt->color == SGXV_COLOR_KIND_PLANES)
      writes &= plane_blend(dyn, att, fmt, plane, key);
   else
      draw_blend(dyn, att, fmt, key);
   /* (what a write mask keeps of the pixel is the program's: draw_blend) */
   out->color_mask = writes ? SGXV_ISPB_COLOR_MASK_ALL : 0;
   /* a draw that kills pixels is punch-through, triangles only, and no such pass that blends is
    * known: a program that does both, or draws lines or points, puts the tile's color back instead
    * (sgx_program_usse2.c) */
   /* (with early tests the same: the tests and their writes are the ISP's, before the program, so a
    * discarded pixel's depth and stencil are written too) */
   /* (a packed color's discard is the program's: it stores the tile's word, sgxv_lower_color; not with
    * memory writes, which a discarded pixel must not make) */
   if (p->discards && fmt && (key->blend.enable || !triangles || p->early_tests)) {
      if ((sgxv_color_packs(fmt, &key->blend) && stores) ||
          (triangles && !p->early_tests && (st->depth_write || st->stencil))) {
         *why = "a draw that discards and blends, and writes depth or memory with a packed color";
         return false;
      }
      key->keeps_tile = true;
      if (!triangles)
         st->depth_write = false; /* (the gaps would write it too) */
      if (!key->blend.enable) {
         key->blend.enable = true;
         key->blend.rgb_func = key->blend.alpha_func = SGX2_BLEND_FUNC_ADD;
         key->blend.rgb_src = key->blend.alpha_src = SGX2_BLEND_FACTOR_ONE;
         key->blend.rgb_dst = key->blend.alpha_dst = SGX2_BLEND_FACTOR_ZERO;
      }
   }
   /* a program that writes memory runs with no color to write too, the tile's kept */
   if (stores && !out->color_mask) {
      out->color_mask = SGXV_ISPB_COLOR_MASK_ALL;
      if (target) {
         /* (a discarded pixel the tile's color too: no pass type both kills and blends) */
         key->keeps_tile |= p->discards && fmt && !sgxv_color_packs(fmt, &key->blend);
         memset(&key->blend, 0, sizeof(key->blend));
         key->blend.enable = true;
         key->blend.rgb_func = key->blend.alpha_func = SGX2_BLEND_FUNC_ADD;
         key->blend.rgb_src = key->blend.alpha_src = SGX2_BLEND_FACTOR_ZERO;
         key->blend.rgb_dst = key->blend.alpha_dst = SGX2_BLEND_FACTOR_ONE;
      }
   }
   out->fs = sgxv_pipeline_variant(dev, p, false, key);
   uint32_t xsa[SGXWS_544_SA_MAX];

   out->xsa = NULL;
   if (sgxv_variant_xsa(p, out->fs, key, xsa) && (out->xsa = cmd_host(cmd, sizeof(xsa))))
      memcpy((uint32_t *)out->xsa, xsa, sizeof(xsa));
   if (!out->fs) {
      *why = "a draw whose programs don't compile for its values";
      return false;
   }
   /* a program that kills pixels is punch-through; one that blends reads the tile's color: o0
    * starts as it (sgxws_state.pass_type) */
   /* (a feedback program on lines locked the SGX545's 3D up, STATE.md "Lines and points": a line
    * or point that writes depth is not drawn) */
   if (out->fs->depth544 && !triangles) {
      *why = "a line or point draw whose program writes depth";
      return false;
   }
   if (out->fs->depth544)
      out->pass_type = SGXWS_PASS_TYPE_VAL_DEPTH_FEEDBACK;
   else if (out->fs->kill544)
      out->pass_type = SGXWS_PASS_TYPE_VAL_PUNCH_THROUGH;
   else if (key->blend.enable || stores || cmd->render_stores)
      /* (a program that writes memory too: behind a later opaque triangle its pixels wouldn't run;
       * and a draw after one, whose pixels would take its pending ones' place: render_stores) */
      out->pass_type = SGXWS_PASS_TYPE_VAL_TRANSLUCENT;
   /* the pixel task's samples, each its unit's words */
   for (unsigned k = 0; k < out->fs->n_sample544 && k < SGXWS_544_SAMPLES_MAX; k++) {
      const unsigned unit = out->fs->sample544[k].unit;

      if (unit >= SGXV_TEX_UNITS_MAX || !key->tex[unit].t[SGX544_TEX_BASE_WORD]) {
         *why = "a draw sampling a unit with no image";
         return false;
      }
      memcpy(out->tex[k], key->tex[unit].t, sizeof(out->tex[k]));
   }
   return true;
}

/* record a draw (of pass: "Late tests"): its parameters, or where the buffer has them (indirect) */
static void
record_draw(struct sgxv_cmd_buffer *cmd, const struct sgxv_draw_params *params,
            const uint8_t *indirect, uint32_t draws, uint32_t stride, enum draw_pass pass)
{
   struct sgxv_device *dev = container_of(cmd->vk.base.device, struct sgxv_device, vk);
   const struct vk_dynamic_graphics_state *dyn = &cmd->vk.dynamic_graphics_state;
   struct sgxv_pipeline *p = cmd->pipeline;
   struct sgxv_key key, vkey;
   const char *why = NULL;

   if (!cmd->rendering || !p) {
      sgxv_cmd_refuse(cmd, "a draw outside a render or without a pipeline");
      return;
   }
   if (!indirect && (!params->count || !params->instances))
      return;
   /* (the draw made where the list keeps it, zeroed there: no copy of it; taken off again when it
    * isn't made) */
   struct sgxv_cmd *slot = sgxv_cmd_add(cmd, SGXV_CMD_DRAW);

   if (!slot)
      return;
   struct sgxv_cmd_draw *dr = &slot->draw;

   dr->view = cmd->draw_view;

   if (!draw_state(cmd, &dr->state)) {
      (void)util_dynarray_pop(&cmd->cmds, struct sgxv_cmd);
      return;
   }
   if (pass == DRAW_EFFECTS) {
      /* (every pixel the draw covers, nothing but the program's memory written) */
      dr->state.depth_func = 0;
      dr->state.depth_write = false;
      dr->state.stencil = dr->state.two_sided = false;
      dr->state.depth_bias = false;
   }
   if (!draw_keys(cmd, &key, &vkey, dr, &why)) {
      (void)util_dynarray_pop(&cmd->cmds, struct sgxv_cmd);
      sgxv_cmd_refuse(cmd, why);
      return;
   }
   const bool triangles = is_triangles(dyn->ia.primitive_topology);
   struct sgxv_draw_att fs0 = {0}, att[SGXV_TARGETS_MAX];
   unsigned n_att = 0;
   const unsigned targets = sgxv_target(MAX2(cmd->n_colors, 1), 0);

   /* (the targets this render has: the planes of one color, mostly) */
   memset(att, 0, targets * sizeof(att[0]));

   dr->p = p;
   dr->vs = sgxv_pipeline_variant(dev, p, true, &vkey);
   if (!dr->vs || !draw_fs(cmd, p, 0, 0, &key, triangles, pass, &dr->state, &fs0, &why)) {
      dr->fs = fs0.fs;
      sgxv_cmd_refuse(cmd, why ? why : "a draw whose programs don't compile for its values");
      goto fail;
   }
   dr->fs = fs0.fs;
   dr->xsa = fs0.xsa;
   memcpy(dr->tex, fs0.tex, sizeof(dr->tex));
   dr->state.color_mask = fs0.color_mask;
   dr->state.pass_type = fs0.pass_type;
   /* Several color attachments, or planes: the program for each of the other targets, writing its
    * output (its plane's word) to o0 (its own render: "Several color attachments" at the replay). One
    * that the program doesn't write, or that is masked, draws target 0's program for the depth it tests
    * and writes, with no color. */
   for (unsigned t = 1; pass != DRAW_EFFECTS && t < targets; t++) {
      const unsigned k = sgxv_target_att(t), c = sgxv_target_plane(t);
      const struct sgxv_format *f = k ? cmd->colors[k] : cmd->color;

      if (!f || c >= color_planes(f))
         continue;
      n_att = t + 1;
      if (!(p->outputs & BITFIELD_BIT(k)) || dyn->cb.attachment_count <= k ||
          !dyn->cb.attachments[k].write_mask)
         continue;
      if (p->fs_stores) {
         why = "a draw into several color attachments whose program writes memory";
         goto refuse;
      }
      if (!draw_fs(cmd, p, k, c, &key, triangles, pass, &dr->state, &att[t], &why))
         goto refuse;
   }
   if (n_att > 1) {
      struct sgxv_draw_att *keep =
         vk_alloc(&cmd->vk.pool->alloc, n_att * sizeof(*keep), SGXV_ALLOC_ALIGN_BYTES, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);

      if (!keep) {
         vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
         goto fail_att;
      }
      memcpy(keep, att, n_att * sizeof(*keep));
      util_dynarray_append(&cmd->keep, keep);
      dr->att = keep;
      dr->n_att = (uint8_t)n_att;
   }
   dr->topology = dyn->ia.primitive_topology;
   dr->restart = dyn->ia.primitive_restart_enable;
   dr->fetches_max = dev->pdev->sgx_path->vertex_fetches;
   dr->params = *params;
   dr->indirect = indirect;
   dr->indirect_draws = draws;
   dr->indirect_stride = stride;
   for (unsigned k = 0; k < p->n_attrs; k++) {
      const unsigned b = p->attrs[k].binding;
      const struct sgxv_buffer *buf = cmd->vbs[b].buffer;

      if (!buf || !buf->mem || dr->vb[b].map)
         continue;
      dr->vb[b] = (struct sgxv_draw_vb){
         .map = (const uint8_t *)buf->mem->bo.map + buf->offset + cmd->vbs[b].offset,
         .va = buf->mem->bo.va + (uint32_t)(buf->offset + cmd->vbs[b].offset),
         .stride = dyn->vi_binding_strides[b],
         .bytes = buffer_left(buf, cmd->vbs[b].offset),
      };
   }
   if (params->indexed) {
      const struct sgxv_buffer *ib = cmd->ib.buffer;

      /* (no index buffer, VK_KHR_maintenance6's: no bytes, every index 0, sgxv_draw.c read_index) */
      if (!ib) {
         dr->ib = (struct sgxv_draw_ib){.type = cmd->ib.type};
         return;
      }
      if (!ib->mem) {
         sgxv_cmd_refuse(cmd, "an indexed draw with an index buffer of no memory");
         goto fail;
      }
      dr->ib = (struct sgxv_draw_ib){
         .map = (const uint8_t *)ib->mem->bo.map + ib->offset + cmd->ib.offset,
         .va = ib->mem->bo.va + (uint32_t)(ib->offset + cmd->ib.offset),
         .type = cmd->ib.type,
         .bytes = cmd->ib.size == VK_WHOLE_SIZE ? buffer_left(ib, cmd->ib.offset)
                                                : MIN2(cmd->ib.size, buffer_left(ib, cmd->ib.offset)),
      };
   }
   return;
refuse:
   sgxv_cmd_refuse(cmd, why);
fail_att:
   for (unsigned k = 1; k < targets; k++)
      sgxv_variant_unref(dev, att[k].fs);
   dr->att = NULL;
fail:
   sgxv_variant_unref(dev, dr->vs);
   sgxv_variant_unref(dev, dr->fs);
   (void)util_dynarray_pop(&cmd->cmds, struct sgxv_cmd);
}

/* whether the draw's program has side effects and tests after it that can fail ("Late tests") */
static bool
late_tests(const struct sgxv_cmd_buffer *cmd)
{
   const struct vk_dynamic_graphics_state *dyn = &cmd->vk.dynamic_graphics_state;
   const struct sgxv_pipeline *p = cmd->pipeline;

   if (!p || !p->fs_stores || p->early_tests)
      return false;
   return (cmd->has_depth && dyn->ds.depth.test_enable &&
           dyn->ds.depth.compare_op != VK_COMPARE_OP_ALWAYS) ||
          (cmd->has_stencil && dyn->ds.stencil.test_enable &&
           (dyn->ds.stencil.front.op.compare != VK_COMPARE_OP_ALWAYS ||
            dyn->ds.stencil.back.op.compare != VK_COMPARE_OP_ALWAYS));
}

static void
draw_views(struct sgxv_cmd_buffer *cmd, const struct sgxv_draw_params *params,
           const uint8_t *indirect, uint32_t draws, uint32_t stride);

/*
 * Views (multiview): a render of several views is replayed once a view, into the view's layer of every
 * attachment (sgxv_cmd.c replay_views); a draw whose programs read gl_ViewIndex is recorded once a view,
 * each with its view as the value (SGXV_VIEW_INDEX_K) and drawn in its view's replay alone; any other
 * draw is recorded once and drawn in every view's.
 */
static void
draw_common(struct sgxv_cmd_buffer *cmd, const struct sgxv_draw_params *params,
            const uint8_t *indirect, uint32_t draws, uint32_t stride)
{
   const struct sgxv_pipeline *p = cmd->pipeline;

   cmd->view = cmd->view_mask ? (uint8_t)(ffs(cmd->view_mask) - 1) : 0;
   cmd->draw_view = SGXV_VIEW_ALL;
   if (!p || !p->reads_view || util_bitcount(cmd->view_mask) < 2) {
      draw_views(cmd, params, indirect, draws, stride);
      return;
   }
   u_foreach_bit (v, cmd->view_mask) {
      cmd->view = cmd->draw_view = (uint8_t)v;
      draw_views(cmd, params, indirect, draws, stride);
   }
   cmd->draw_view = SGXV_VIEW_ALL;
}

/* a draw (for one view, or every one: cmd->draw_view) */
static void
draw_views(struct sgxv_cmd_buffer *cmd, const struct sgxv_draw_params *params,
           const uint8_t *indirect, uint32_t draws, uint32_t stride)
{
   if (!late_tests(cmd)) {
      record_draw(cmd, params, indirect, draws, stride, DRAW_ALL);
      cmd->render_stores |= cmd->pipeline && cmd->pipeline->fs_stores;
      return;
   }
   /* (the effects last: a later opaque pixel that passes its tests takes a translucent one's place
    * before its pixel task runs, so effects drawn first would run only where the draw fails) */
   record_draw(cmd, params, indirect, draws, stride, DRAW_NO_STORES);
   record_draw(cmd, params, indirect, draws, stride, DRAW_EFFECTS);
   cmd->render_stores = true;
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdDraw(VkCommandBuffer commandBuffer, uint32_t vertexCount,
             uint32_t instanceCount, uint32_t firstVertex,
             uint32_t firstInstance)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);
   const struct sgxv_draw_params pr = {
      .count = vertexCount,
      .instances = instanceCount,
      .first = firstVertex,
      .first_instance = firstInstance,
   };

   draw_common(cmd, &pr, NULL, 0, 0);
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdDrawIndexed(VkCommandBuffer commandBuffer, uint32_t indexCount,
                    uint32_t instanceCount, uint32_t firstIndex,
                    int32_t vertexOffset, uint32_t firstInstance)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);
   const struct sgxv_draw_params pr = {
      .indexed = true,
      .count = indexCount,
      .instances = instanceCount,
      .first = firstIndex,
      .vertex_offset = vertexOffset,
      .first_instance = firstInstance,
   };

   draw_common(cmd, &pr, NULL, 0, 0);
}

static void
draw_indirect(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset, uint32_t draws,
              uint32_t stride, bool indexed)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(sgxv_buffer, buf, buffer);
   const struct sgxv_draw_params pr = {.indexed = indexed};

   if (draws)
      draw_common(cmd, &pr, (const uint8_t *)buf->mem->bo.map + buf->offset + offset, draws, stride);
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdDrawIndirect(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset,
                     uint32_t drawCount, uint32_t stride)
{
   draw_indirect(commandBuffer, buffer, offset, drawCount, stride, false);
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdDrawIndexedIndirect(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset,
                            uint32_t drawCount, uint32_t stride)
{
   draw_indirect(commandBuffer, buffer, offset, drawCount, stride, true);
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdExecuteCommands(VkCommandBuffer commandBuffer, uint32_t count,
                        const VkCommandBuffer *buffers)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);

   for (uint32_t i = 0; i < count; i++) {
      struct sgxv_cmd *c = sgxv_cmd_add(cmd, SGXV_CMD_EXECUTE);

      if (c)
         c->execute = sgxv_cmd_buffer_from_handle(buffers[i]);
   }
}

/* record a dispatch: of groups, or as the buffer has them (indirect) */
static void
dispatch(struct sgxv_cmd_buffer *cmd, const uint32_t groups[3], const uint32_t base[3], const uint8_t *indirect)
{
   struct sgxv_device *dev = container_of(cmd->vk.base.device, struct sgxv_device, vk);
   struct sgxv_pipeline *p = cmd->compute, *graphics = cmd->pipeline;
   struct sgxv_bound_set sets[SGXV_SETS_MAX];
   struct sgxv_cmd_dispatch d = {.indirect = indirect};
   struct sgxv_key key, vkey;
   const char *why = NULL;
   struct sgxv_cmd *c;

   if (!p) {
      sgxv_cmd_refuse(cmd, "a dispatch without a pipeline");
      return;
   }
   if (groups)
      memcpy(d.groups, groups, sizeof(d.groups));
   if (base)
      memcpy(d.base, base, sizeof(d.base));
   /* (the keys are made of what is bound to draw with: the compute bind point's for now) */
   memcpy(sets, cmd->sets, sizeof(sets));
   memcpy(cmd->sets, cmd->compute_sets, sizeof(sets));
   cmd->pipeline = p;
   const bool ok = draw_keys(cmd, &key, &vkey, &d.draw, &why);

   for (unsigned k = 0; k < p->n_images; k++) {
      struct sgxv_image_unit u;
      struct sgxv_image *img = image_unit(sgxv_cmd_descriptor(cmd, &p->image[k], NULL), &u);

      if (img && p->images_written & BITFIELD_BIT(k))
         d.stores[d.n_stores++] = img;
   }
   cmd->pipeline = graphics;
   memcpy(cmd->sets, sets, sizeof(sets));
   if (!ok) {
      sgxv_cmd_refuse(cmd, why);
      return;
   }
   d.draw.p = p;
   d.draw.vs = sgxv_pipeline_variant(dev, p, true, &vkey);
   d.draw.fs = sgxv_pipeline_variant(dev, p, false, &key);
   uint32_t xsa[SGXWS_544_SA_MAX];

   if (sgxv_variant_xsa(p, d.draw.fs, &key, xsa) && (d.draw.xsa = cmd_host(cmd, sizeof(xsa))))
      memcpy((uint32_t *)d.draw.xsa, xsa, sizeof(xsa));
   for (unsigned k = 0; d.draw.fs && k < d.draw.fs->n_sample544 && k < SGXWS_544_SAMPLES_MAX; k++)
      memcpy(d.draw.tex[k], key.tex[d.draw.fs->sample544[k].unit].t, sizeof(d.draw.tex[k]));
   /* (fetches_max 0: the vertices are the replay's own, gathered) */
   c = d.draw.vs && d.draw.fs ? sgxv_cmd_add(cmd, SGXV_CMD_DISPATCH) : NULL;
   if (c) {
      c->dispatch = d;
      return;
   }
   sgxv_cmd_refuse(cmd, "a dispatch whose program doesn't compile for its values");
   sgxv_variant_unref(dev, d.draw.vs);
   sgxv_variant_unref(dev, d.draw.fs);
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdDispatchBase(VkCommandBuffer commandBuffer, uint32_t bx, uint32_t by, uint32_t bz, uint32_t x,
                     uint32_t y, uint32_t z)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);

   dispatch(cmd, (const uint32_t[]){x, y, z}, (const uint32_t[]){bx, by, bz}, NULL);
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdDispatchIndirect(VkCommandBuffer commandBuffer, VkBuffer buffer, VkDeviceSize offset)
{
   VK_FROM_HANDLE(sgxv_buffer, buf, buffer);

   dispatch(sgxv_cmd_buffer_from_handle(commandBuffer), NULL, NULL,
            (const uint8_t *)buf->mem->bo.map + buf->offset + offset);
}

/* what an attachment's write is, and what reads it as an input attachment or a texture */
#define SGXV_ATTACHMENT_WRITE_ACCESS (VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | \
                                      VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | \
                                      VK_ACCESS_2_MEMORY_WRITE_BIT)
#define SGXV_SHADER_READ_ACCESS (VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT | \
                                 VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_MEMORY_READ_BIT)

static bool
reads_attachment_writes(VkAccessFlags2 src, VkAccessFlags2 dst)
{
   return (src & SGXV_ATTACHMENT_WRITE_ACCESS) && (dst & SGXV_SHADER_READ_ACCESS);
}

/*
 * A barrier in a render, from its attachments' writes to a program's reads (a subpass's
 * self-dependency: a clear, then a draw that reads the attachment as an input). A program reads
 * an input attachment from memory, and a render writes its tiles there only at its end: the
 * render ends here (its depth stored too) and another begins that loads all it had.
 */
static void
split_render(struct sgxv_cmd_buffer *cmd)
{
   struct sgxv_cmd *first = NULL;

   util_dynarray_foreach_reverse (&cmd->cmds, struct sgxv_cmd, c) {
      if (c->type == SGXV_CMD_BEGIN_RENDERING) {
         first = c;
         break;
      }
   }
   /* (nothing drawn since it began: nothing to store yet) */
   if (!first || first == util_dynarray_top_ptr(&cmd->cmds, struct sgxv_cmd))
      return;
   if (first->begin.zs.img)
      first->begin.zs_store = true;
   struct sgxv_cmd_begin_rendering next = first->begin;

   next.color_clear = false;
   next.color_load = next.color.img != NULL;
   for (unsigned k = 0; k < next.n_colors; k++) {
      next.colors[k].clear = false;
      next.colors[k].load = next.colors[k].att.img != NULL;
   }
   next.depth_clear = false;
   next.zs_load = next.zs_store = next.zs.img != NULL;
   if (!sgxv_cmd_add(cmd, SGXV_CMD_END_RENDERING))
      return;
   struct sgxv_cmd *c = sgxv_cmd_add(cmd, SGXV_CMD_BEGIN_RENDERING);

   if (c)
      c->begin = next;
   cmd->layer_begin = next;
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdPipelineBarrier2(VkCommandBuffer commandBuffer,
                         const VkDependencyInfo *info)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);
   bool reads = false;

   /* (renders run in kick order, a CPU command waits for them: see the top. In a render: split_render) */
   if (!cmd->rendering || cmd->layers > 1)
      return;
   for (uint32_t i = 0; i < info->memoryBarrierCount; i++)
      reads |= reads_attachment_writes(info->pMemoryBarriers[i].srcAccessMask, info->pMemoryBarriers[i].dstAccessMask);
   for (uint32_t i = 0; i < info->imageMemoryBarrierCount; i++)
      reads |= reads_attachment_writes(info->pImageMemoryBarriers[i].srcAccessMask,
                                       info->pImageMemoryBarriers[i].dstAccessMask);
   if (reads)
      split_render(cmd);
}

/* ---- the replay ---- */

/* the color buffer of a render that has none: its own, as large as the largest such render yet */
static const struct sgxws_bo *
no_color_bo(struct sgxv_queue *q, uint32_t bytes)
{
   struct sgxv_device *dev = container_of(q->vk.base.device, struct sgxv_device, vk);

   if (sgxws_bo_valid(&q->no_color) && q->no_color_bytes >= bytes)
      return &q->no_color;
   if (sgxws_bo_valid(&q->no_color)) {
      if (sgxws_wait_idle(q->ctx, SGXV_RENDER_WAIT_MS))
         return NULL;
      sgxws_bo_free(dev->pdev->ws, &q->no_color);
      memset(&q->no_color, 0, sizeof(q->no_color));
   }
   if (sgxws_bo_alloc(dev->pdev->ws, &q->no_color, SGXWS_MEM_RENDER_TARGET, bytes,
                      SGXV_IMAGE_ALIGN_BYTES))
      return NULL;
   q->no_color_bytes = bytes;
   return &q->no_color;
}

/* A render's beginning: into b->color, and with n_also the same pixels into also[] (sgxws_target.also_va:
 * a clear of several attachments to one color) */
static VkResult
begin(struct sgxv_queue *q, const struct sgxv_cmd_begin_rendering *b, const struct sgxv_color_begin *also,
      unsigned n_also)
{
   struct sgxv_device *dev =
      container_of(q->vk.base.device, struct sgxv_device, vk);
   /* (a target's bytes are a B, G, R, A word to the winsys, whatever its format) */
   struct sgxws_target t = {
      .pbe_format = SGX544_PBE_FORMAT_VAL_BGRA8888,
      .t1_format = SGX544_T1_FORMAT_VAL_RGBA8888,
      .t1_layout = SGXV_T1_LAYOUT_VAL_STRIDED,
      .samples = b->samples,
   };
   /* (the PBE's extent of one pixel is the word that stores no color, sgx544_words.h SGX544_STORE2_*: a
    * render of a pixel is of two, the other in its row's padding) */
   const uint32_t w = b->w * b->h == 1 ? 2 : b->w;
   struct sgxws_rt *rt = sgxv_queue_rt(q, w, b->h, MAX2(b->samples, 1));

   if (!rt)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   if (b->color.img) {
      struct sgxv_image *img = b->color.img;

      t.va = sgxv_image_va(img) + (uint32_t)sgxv_attachment_at(&b->color);
      t.stride = img->level[b->color.level].stride_px;
      t.bo = &img->mem->bo;
      t.raw = sgxv_format(img->vk.format)->color == SGXV_COLOR_KIND_WORD ||
              sgxv_format(img->vk.format)->color == SGXV_COLOR_KIND_PLANES;
      img->tex_stale = img->tex;
      for (unsigned k = 0; k < n_also && k < SGXWS_TARGETS_ALSO_MAX; k++) {
         struct sgxv_image *ai = also[k].att.img;

         t.also_va[k] = sgxv_image_va(ai) + (uint32_t)sgxv_attachment_at(&also[k].att);
         t.also_stride[k] = ai->level[also[k].att.level].stride_px;
         ai->tex_stale = ai->tex;
         t.n_also = (uint8_t)(k + 1);
      }
   } else {
      const uint32_t stride = sgxv_align_tile(b->w);

      t.bo = no_color_bo(q, stride * sgxv_align_tile(b->h) * (uint32_t)sizeof(uint32_t));
      if (!t.bo)
         return VK_ERROR_OUT_OF_DEVICE_MEMORY;
      t.va = t.bo->va;
      t.stride = stride;
      t.no_color = true;
   }
   /* the depth attachment: the ZLS buffer, loaded and stored as its ops say
    * (a depth the render neither loads nor stores lives in the tiles alone) */
   if (b->zs.img && (b->zs_load || b->zs_store)) {
      struct sgxv_image *img = b->zs.img;

      t.zls_va = b->zls_va ? b->zls_va
                           : sgxv_image_va(img) + (uint32_t)sgxv_image_slice_at(img, b->zs.level, b->zs.slice);
      t.zls_load = b->zs_load;
      img->tex_stale = img->tex;
   } else {
      t.zls_nostore = b->zs.img != NULL;
   }
   /* the words a render that doesn't clear loads its target with: its background samples it (the
    * core's; none: from color 0), its bytes as they are */
   if (dev->pdev->sgx_path->target_load_words && !t.no_color &&
       !dev->pdev->sgx_path->target_load_words(VK_FORMAT_B8G8R8A8_UNORM, w, b->h, t.va, t.stride,
                                               q->render.target.tex544))
      return VK_ERROR_FORMAT_NOT_SUPPORTED;
   if (!t.no_color) {
      memcpy(t.tex544, q->render.target.tex544, sizeof(t.tex544));
      t.split_load_only = !b->color_load;
   }
   if (sgxws_begin(q->ctx, rt, &t))
      return VK_ERROR_DEVICE_LOST;
   /* the clears: color and depth together, or either alone (a write mask of
    * none clears the depth alone, sgxws_clear) */
   if (b->color_clear || b->depth_clear) {
      float rgba[SGXV_VEC4_COMPS];

      word_rgba(b->clear_word, rgba);
      if (b->color_clear) {
         q->ft.stamp = SGXV_STAMP_BASE + q->ft.clears++ % SGXV_STAMP_MOD;
         if (sgxv_debug & SGXV_DEBUG_STAMP)
            rgba[0] = (float)q->ft.stamp / SGXV_UNORM8_MAX;
      }
      if (sgxws_clear(q->ctx, rgba,
                      b->depth_clear ? b->clear_depth : 1.0f, b->depth_clear,
                      b->color_clear ? SGXV_CLEAR_WMASK_ALL : SGXV_CLEAR_WMASK_NONE,
                      -1))
         return VK_ERROR_DEVICE_LOST;
   }
   /* (begun again in its middle, it loads what it had) */
   q->render.target = t;
   q->render.target.split_load_only = false;
   q->render.target.zls_load = t.zls_va != 0;
   q->render.w = b->w;
   q->render.h = b->h;
   q->render.vis_regs = 0;
   q->render.stores = false;
   /* (the renders of several attachments before the last count no query) */
   return q->render.silent ? VK_SUCCESS : sgxv_query_render(q);
}

static const char *const cmd_names[] = {
   [SGXV_CMD_BEGIN_RENDERING] = "begin rendering",
   [SGXV_CMD_DRAW] = "draw",
   [SGXV_CMD_END_RENDERING] = "end rendering",
   [SGXV_CMD_HOST] = "host command",
   [SGXV_CMD_QUERY_BEGIN] = "begin query",
   [SGXV_CMD_QUERY_END] = "end query",
   [SGXV_CMD_EXECUTE] = "execute commands",
   [SGXV_CMD_DISPATCH] = "dispatch",
};

/* a command the CPU runs reads or writes memory the renders kicked before it may use: it waits
 * for them (the renders in flight, from earlier submits too) */
VkResult
sgxv_cpu_wait(struct sgxv_queue *q)
{
   const uint64_t t0 = os_time_get_nano();
   const VkResult r = sgxv_stores_flush(q);
   const int e = r != VK_SUCCESS || sgxws_wait_idle(q->ctx, SGXV_RENDER_WAIT_MS);

   q->ft.cpu_wait_ns += os_time_get_nano() - t0;
   q->cpu_stale &= e != 0;
   return e ? VK_ERROR_DEVICE_LOST : VK_SUCCESS;
}

VkResult
sgxv_side_render(struct sgxv_queue *q, uint32_t w, uint32_t h, const struct sgxv_cmd_draw *dr)
{
   const struct sgxv_cmd_begin_rendering b = {.w = w, .h = h, .color_clear = !dr};
   VkResult r = begin(q, &b, NULL, 0);

   if (r == VK_SUCCESS && dr)
      r = sgxv_draw_replay(q, dr, w, h, 0);
   if (r == VK_SUCCESS && sgxws_flush(q->ctx, (sgxv_debug & SGXV_DEBUG_SYNC) ? SGXV_RENDER_WAIT_MS : 0))
      r = VK_ERROR_DEVICE_LOST;
   q->render.w = q->render.h = 0;
   /* a kick writes back the caches: what the programs before it stored is in memory, what its own do
    * waits for the next (usse2-isa.md "Loads and stores from a pixel task") */
   q->stores = dr != NULL;
   q->cpu_stale |= dr != NULL;
   return r;
}

VkResult
sgxv_stores_flush(struct sgxv_queue *q)
{
   return q->stores ? sgxv_side_render(q, SGXV_IMAGE_TILE_PX, SGXV_IMAGE_TILE_PX, NULL) : VK_SUCCESS;
}

/* an image's texture made again if its rows were written since it was made from them */
static VkResult
refresh_image(struct sgxv_queue *q, struct sgxv_image *img)
{
   VkResult r = img->tex_stale ? sgxv_cpu_wait(q) : VK_SUCCESS;

   if (r == VK_SUCCESS && img->tex_stale)
      sgxv_image_refresh_tex(img);
   return r;
}

/* the images the draws from c on sample, up to their render's end, whose rows were written since the
 * sampler's chain was made from them: made again. Whether the end was found */
static bool
refresh_sampled(struct sgxv_queue *q, const struct sgxv_cmd *c, const struct sgxv_cmd *end, VkResult *r)
{
   for (; c < end && *r == VK_SUCCESS; c++) {
      if (c->type == SGXV_CMD_END_RENDERING)
         return true;
      if (c->type == SGXV_CMD_EXECUTE)
         refresh_sampled(q, util_dynarray_begin(&c->execute->cmds), util_dynarray_end(&c->execute->cmds), r);
      if (c->type != SGXV_CMD_DRAW)
         continue;
      for (unsigned k = 0; k < c->draw.n_images && *r == VK_SUCCESS; k++)
         *r = refresh_image(q, c->draw.images[k]);
      if (*r == VK_SUCCESS && q->cpu_stale && sgxv_draw_cpu_reads(&c->draw))
         *r = sgxv_cpu_wait(q);
   }
   return false;
}

/* ---- Several color attachments ----
 *
 * The pixel task has one output a pixel, o0, which every PBE emit of the end-of-tile task stores
 * (sgx544-a31.md "Several color targets on the A31"; o1 is no second output). A render of several
 * color attachments is replayed as a render for each, its commands again each time: the draws' TA work
 * is done again (no way is known to run the 3D phase twice over one TA output), and each draw runs its
 * program's variant for that attachment (sgxv_key.att: its output k moved to o0, the attachment's
 * format, blend and write mask: draw_fs at recording).
 *
 * Depth and stencil: every render tests and writes them as the draws say, from the same start, so each
 * sees the same visibility. The last render (the first attachment's) loads and stores the attachment's
 * ZLS as its ops say; the ones before it start from a copy of it (mrt_zls: copied by the CPU, once the
 * renders before are done) when it is loaded or multisampled, and from the clear otherwise, and keep
 * what they write in the copy or not at all. So nothing is stored twice and the attachment's depth is
 * the last render's alone.
 *
 * Side effects: the renders before the last count no occlusion query (their draws have none, nor do
 * their query commands run) and run no CPU command. A program that writes memory is refused for a draw
 * of several attachments (fragmentStoresAndAtomics is off: none is made today).
 *
 * A render with no draws whose attachments are all cleared to one word is one render, a PBE emit for
 * each attachment (sgxws_target.also_va).
 */

/* the planes an attachment of a render has: a target each (sgxv_target) */
static unsigned
att_planes(const struct sgxv_color_begin *cb)
{
   return cb->att.img ? cb->att.img->planes : 0;
}

/* whether a render is of several targets: color attachments, more than one or one past the first, or
 * the planes of one */
static bool
render_several(const struct sgxv_cmd_begin_rendering *b)
{
   unsigned n = 0;

   for (unsigned k = 0; k < b->n_colors; k++)
      n += att_planes(&b->colors[k]);
   return n > 1 || (n == 1 && !b->colors[0].att.img);
}

/* target t of b (sgxv_target): its attachment's plane, as it begins */
static struct sgxv_color_begin
target_begin(const struct sgxv_cmd_begin_rendering *b, unsigned t)
{
   struct sgxv_color_begin cb = b->colors[sgxv_target_att(t)];

   cb.att.plane = (uint8_t)sgxv_target_plane(t);
   cb.clear_words[0] = cb.clear_words[cb.att.plane];
   return cb;
}

/* the render of target t of b */
static struct sgxv_cmd_begin_rendering
render_of(const struct sgxv_cmd_begin_rendering *b, unsigned t)
{
   struct sgxv_cmd_begin_rendering r = *b;
   const struct sgxv_color_begin cb = target_begin(b, t);

   r.color = cb.att;
   r.color_clear = cb.clear;
   r.color_load = cb.load;
   r.clear_word = cb.clear_words[0];
   return r;
}

/* the ZLS copies of the renders before the last (n of them): the attachment's own when it is loaded.
 * Their bytes each (0: none, the renders keep no depth) */
static VkResult
mrt_zls(struct sgxv_queue *q, const struct sgxv_cmd_begin_rendering *b, unsigned n, uint32_t *bytes)
{
   struct sgxv_device *dev = container_of(q->vk.base.device, struct sgxv_device, vk);
   struct sgxv_image *img = b->zs.img;
   VkResult r = VK_SUCCESS;

   *bytes = 0;
   if (!img || (!b->zs_load && b->samples <= 1))
      return VK_SUCCESS;
   const uint32_t one = (uint32_t)img->level[b->zs.level].slice_bytes;

   if (!sgxws_bo_valid(&q->mrt_zls) || q->mrt_zls_bytes < one * n) {
      if (sgxws_bo_valid(&q->mrt_zls)) {
         if (sgxws_wait_idle(q->ctx, SGXV_RENDER_WAIT_MS))
            return VK_ERROR_DEVICE_LOST;
         sgxws_bo_free(dev->pdev->ws, &q->mrt_zls);
         memset(&q->mrt_zls, 0, sizeof(q->mrt_zls));
      }
      if (sgxws_bo_alloc(dev->pdev->ws, &q->mrt_zls, SGXWS_MEM_RENDER_TARGET, one * n, SGXV_IMAGE_ALIGN_BYTES))
         return VK_ERROR_OUT_OF_DEVICE_MEMORY;
      q->mrt_zls_bytes = one * n;
   }
   if (b->zs_load) {
      /* (the attachment as the renders before this one left it; and no render still reads a copy) */
      r = sgxv_cpu_wait(q);
      if (r != VK_SUCCESS)
         return r;
      const uint8_t *from = (const uint8_t *)sgxv_image_map(img) + sgxv_image_slice_at(img, b->zs.level, b->zs.slice);

      for (unsigned j = 0; j < n; j++)
         memcpy((uint8_t *)q->mrt_zls.map + (size_t)j * one, from, one);
   }
   *bytes = one;
   return VK_SUCCESS;
}

/* a recorded draw as the render of target att (sgxv_target) draws it: that target's program, or none of
 * its color */
static const struct sgxv_cmd_draw *
draw_for(const struct sgxv_device *dev, const struct sgxv_cmd_draw *dr, unsigned att, struct sgxv_cmd_draw *tmp)
{
   if (dr->p == dev->meta.clear) {
      if (dr->clear_att == att)
         return dr;
      *tmp = *dr;
      tmp->state.color_mask = 0;
      return tmp;
   }
   if (!att)
      return dr;
   *tmp = *dr;
   if (att < dr->n_att && dr->att[att].fs) {
      tmp->fs = dr->att[att].fs;
      tmp->xsa = dr->att[att].xsa;
      memcpy(tmp->tex, dr->att[att].tex, sizeof(tmp->tex));
      tmp->state.pass_type = dr->att[att].pass_type;
      tmp->state.color_mask = dr->att[att].color_mask;
   } else {
      tmp->state.color_mask = 0;
   }
   return tmp;
}

static VkResult replay_cmds(struct sgxv_queue *q, struct sgxv_cmd *from, struct sgxv_cmd *end);

/* the renders of a render of several attachments (c its beginning) before the last, each replayed up to
 * the render's end; then the last begun, which the caller replays */
static VkResult
begin_several(struct sgxv_queue *q, struct sgxv_cmd *c, const struct sgxv_cmd_begin_rendering *b,
              struct sgxv_cmd *end)
{
   const struct sgxv_device *dev = container_of(q->vk.base.device, struct sgxv_device, vk);
   uint8_t order[SGXV_TARGETS_MAX];
   struct sgxv_color_begin also[SGXV_TARGETS_MAX];
   unsigned n = 0, n_also = 0;
   struct sgxv_cmd *e = c + 1;
   bool same_clear = true;
   VkResult r = VK_SUCCESS;
   uint32_t zls_bytes;

   while (e < end && e->type != SGXV_CMD_END_RENDERING)
      e++;
   /* (the first target last: its render stores depth and counts the queries) */
   for (unsigned k = 0; k < b->n_colors; k++)
      for (unsigned p = 0; p < att_planes(&b->colors[k]); p++)
         order[n++] = (uint8_t)sgxv_target(k, p);
   const uint8_t last = order[0];
   const struct sgxv_color_begin last_cb = target_begin(b, last);

   memmove(order, order + 1, n - 1);
   order[n - 1] = last;
   for (unsigned j = 0; j + 1 < n; j++) {
      const struct sgxv_color_begin cb = target_begin(b, order[j]);

      same_clear &= cb.clear && last_cb.clear && cb.clear_words[0] == last_cb.clear_words[0];
      also[n_also++] = cb;
   }
   /* no draws, every attachment cleared to one word: one render, a PBE emit each */
   if (e == c + 1 && same_clear && b->samples <= 1 && n <= dev->pdev->sgx_path->render_targets &&
       !(sgxv_debug & SGXV_DEBUG_NO_MRT_CLEAR)) {
      const struct sgxv_cmd_begin_rendering rb = render_of(b, last);

      q->render.att = last;
      q->render.silent = false;
      return begin(q, &rb, also, n_also);
   }
   r = mrt_zls(q, b, n - 1, &zls_bytes);
   for (unsigned j = 0; j + 1 < n && r == VK_SUCCESS; j++) {
      struct sgxv_cmd_begin_rendering rb = render_of(b, order[j]);

      if (zls_bytes) {
         rb.zls_va = q->mrt_zls.va + j * zls_bytes;
         rb.zs_store = true;
      } else {
         rb.zs_load = rb.zs_store = false;
      }
      q->render.att = order[j];
      q->render.silent = true;
      r = begin(q, &rb, NULL, 0);
      if (r == VK_SUCCESS)
         r = replay_cmds(q, c + 1, MIN2(e + 1, end));
   }
   q->render.silent = false;
   q->render.att = last;
   if (r == VK_SUCCESS) {
      const struct sgxv_cmd_begin_rendering rb = render_of(b, last);

      r = begin(q, &rb, NULL, 0);
   }
   return r;
}

/* render b (of command c) as it begins: a render, or one a color target */
static VkResult
begin_any(struct sgxv_queue *q, struct sgxv_cmd *c, const struct sgxv_cmd_begin_rendering *b, struct sgxv_cmd *end)
{
   return render_several(b) ? begin_several(q, c, b, end) : begin(q, b, NULL, 0);
}

/* b for view v: every attachment's layer v on from its own (the view's) */
static struct sgxv_cmd_begin_rendering
view_begin(const struct sgxv_cmd_begin_rendering *b, unsigned v)
{
   struct sgxv_cmd_begin_rendering r = *b;

   if (r.color.img)
      r.color.slice += v;
   if (r.zs.img)
      r.zs.slice += v;
   for (unsigned k = 0; k < r.n_colors; k++)
      if (r.colors[k].att.img)
         r.colors[k].att.slice += v;
   return r;
}

/*
 * Views (multiview, "Views" at the recording): the render's commands replayed for each view but the last,
 * each a render of its own into the view's layers (its own END_RENDERING ends it); then the last view's
 * render begun, its commands the replay's own after this one. A draw for another view is not drawn
 * (sgxv_cmd_draw.view), and a CPU command runs in the last view's replay alone.
 */
static VkResult
begin_views(struct sgxv_queue *q, struct sgxv_cmd *c, struct sgxv_cmd *end)
{
   const struct sgxv_cmd_begin_rendering *b = &c->begin;
   const unsigned last = util_last_bit(b->view_mask) - 1;
   struct sgxv_cmd *e = c + 1;
   VkResult r = VK_SUCCESS;

   while (e < end && e->type != SGXV_CMD_END_RENDERING)
      e++;
   u_foreach_bit (v, b->view_mask) {
      if (v == last || r != VK_SUCCESS)
         break;
      const struct sgxv_cmd_begin_rendering vb = view_begin(b, v);

      q->render.view = (uint8_t)v;
      q->render.view_repeat = true;
      r = begin_any(q, c, &vb, end);
      if (r == VK_SUCCESS)
         r = replay_cmds(q, c + 1, MIN2(e + 1, end));
   }
   q->render.view = (uint8_t)last;
   q->render.view_repeat = false;
   if (r == VK_SUCCESS) {
      const struct sgxv_cmd_begin_rendering vb = view_begin(b, last);

      r = begin_any(q, c, &vb, end);
   }
   return r;
}

static VkResult
replay_cmds(struct sgxv_queue *q, struct sgxv_cmd *from, struct sgxv_cmd *end)
{
   const struct sgxv_device *dev = container_of(q->vk.base.device, struct sgxv_device, vk);
   VkResult r = VK_SUCCESS;
   struct sgxv_cmd_draw tmp;

   for (struct sgxv_cmd *c = from; c < end; c++) {
      if (sgxv_debug & SGXV_DEBUG_CMD)
         fprintf(stderr, "sgxv: %s%s\n", cmd_names[c->type], q->render.silent ? " (an attachment before the last)" : "");
      switch (c->type) {
      case SGXV_CMD_BEGIN_RENDERING:
         refresh_sampled(q, c, end, &r);
         q->render.att = 0;
         if (r == VK_SUCCESS)
            r = c->begin.view_mask ? begin_views(q, c, end)
                : render_several(&c->begin)        ? begin_several(q, c, &c->begin, end)
                                                   : begin(q, &c->begin, NULL, 0);
         break;
      case SGXV_CMD_DRAW:
         if (c->draw.view != SGXV_VIEW_ALL && c->draw.view != q->render.view)
            break;
         if (!(sgxv_debug & SGXV_DEBUG_NODRAW)) {
            const struct sgxv_cmd_draw *d = draw_for(dev, &c->draw, q->render.att, &tmp);

            /* (an opaque draw after one whose program wrote memory is translucent, as the recording's
             * render_stores makes it: here for a draw it couldn't see, of a secondary or of another
             * command buffer's part of the render) */
            if (q->render.stores && d->state.pass_type == SGXWS_PASS_TYPE_VAL_OPAQUE) {
               if (d != &tmp)
                  tmp = *d;
               tmp.state.pass_type = SGXWS_PASS_TYPE_VAL_TRANSLUCENT;
               d = &tmp;
            }
            /* (a clear is a draw here, but no query counts it) */
            r = sgxv_draw_replay(q, d, q->render.w, q->render.h,
                                 c->draw.p == dev->meta.clear || q->render.silent ? 0 : q->query.vis);
         }
         q->render.stores |= c->draw.p->fs_stores;
         break;
      case SGXV_CMD_END_RENDERING:
         /* the frame kicked (SGXV_DEBUG=sync: and waited for); later renders follow it in
          * kick order, and a CPU command waits for it (sgxv_cpu_wait) */
         r = sgxws_flush(q->ctx, (sgxv_debug & SGXV_DEBUG_SYNC) ? SGXV_RENDER_WAIT_MS : 0)
                ? VK_ERROR_DEVICE_LOST
                : VK_SUCCESS;
         q->render.w = q->render.h = 0;
         /* (sgxv_side_render) */
         q->stores = q->render.stores;
         q->cpu_stale |= q->render.stores;
         if (!q->render.silent)
            sgxv_query_harvest(q);
         break;
      case SGXV_CMD_HOST:
         if (q->render.silent || q->render.view_repeat)
            break;
         r = sgxv_cpu_wait(q);
         if (r == VK_SUCCESS)
            c->host.run(q, c->host.args);
         break;
      case SGXV_CMD_QUERY_BEGIN:
         if (!q->render.silent)
            r = sgxv_query_begin(q, c->query);
         break;
      case SGXV_CMD_QUERY_END:
         if (!q->render.silent)
            sgxv_query_end(q, c->query);
         break;
      case SGXV_CMD_EXECUTE:
         r = replay_cmds(q, util_dynarray_begin(&c->execute->cmds), util_dynarray_end(&c->execute->cmds));
         break;
      case SGXV_CMD_DISPATCH:
         for (unsigned k = 0; k < c->dispatch.draw.n_images && r == VK_SUCCESS; k++)
            r = refresh_image(q, c->dispatch.draw.images[k]);
         if (r == VK_SUCCESS && !(sgxv_debug & SGXV_DEBUG_NODRAW))
            r = sgxv_dispatch_replay(q, &c->dispatch);
         for (unsigned k = 0; k < c->dispatch.n_stores; k++)
            c->dispatch.stores[k]->tex_stale = c->dispatch.stores[k]->tex;
         break;
      }
      if (r != VK_SUCCESS)
         return r;
   }
   return VK_SUCCESS;
}

VkResult
sgxv_cmd_buffer_replay(struct sgxv_queue *q, struct sgxv_cmd_buffer *cmd)
{
   return replay_cmds(q, util_dynarray_begin(&cmd->cmds), util_dynarray_end(&cmd->cmds));
}
