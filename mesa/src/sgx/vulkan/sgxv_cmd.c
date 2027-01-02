/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * Command buffers. Recording keeps a list of commands with everything they
 * read resolved (addresses, the draw's state, its programs); a queue submit
 * replays the list into the queue's render context: vkCmdBeginRendering begins
 * a frame into the attachments (sgxws_begin, then sgxws_clear for a clear load
 * op), each draw is an sgxws_draw, and vkCmdEndRendering kicks the frame
 * without waiting for it (SGXV_DEBUG=sync: waiting). The GPU runs a context's
 * renders in kick order, so a render sees what the renders before it wrote; a
 * copy runs on the CPU at its place in the list, once the renders in flight are
 * done (cpu_wait). Barriers have nothing to do.
 *
 * A draw's programs are the pipeline's variants for the draw's values (the
 * SGX544's uniforms are immediates, sgxv_pipeline.c): the push constants and
 * the uniform buffers' addresses as they are when the draw is recorded, and for
 * the pixel program the texture words of its units. A uniform buffer's
 * contents are read by the GPU when the draw runs.
 */

#include <stdio.h>
#include <string.h>

#include "util/os_time.h"
#include "util/u_math.h"
#include "vk_alloc.h"
#include "vk_buffer.h"
#include "vk_format.h"
#include "vk_render_pass.h"
#include "vk_util.h"

#include "sgx_tex544.h"

#include "sgxv_private.h"

/* sgxws_state.depth_func: GL's compare functions, in VkCompareOp's order */
#define SGXV_DEPTH_FUNC_BASE SGXWS_NEVER
/* a 16-bit index's bytes */
#define SGXV_INDEX16_BYTES 2u
/*
 * An instanced draw is drawn in batches of instances, each a list of the draw's own 16-bit
 * indices, the vertex's number and the instance's in a batch each a field of its own: the
 * vertex DMAs AND the index with the field of theirs, then multiply it by their stride (the
 * SGX544's vertex PDS has the AND and the MUL16, no shift is known), so the field's shift
 * must divide the stride. Two forms (struct sgxv_batch): the instance in the low bits (every
 * per-instance attribute as it is; a per-vertex one's stride a multiple of the vertex
 * field's 2^m; gl_VertexIndex from a table of j >> m) or the vertex in the low bits (the other
 * way round). The vertex field has k bits, the vertex count's, at least 1; the instance field
 * the other 16 - k. A batch never makes the index 0xffff (a primitive restart's).
 */
#define SGXV_BATCH_VERTEX_BITS_MIN 1u
#define SGXV_BATCH_INDEX_MASK      (SGXV_BATCH_INDICES - 1u)
#define SGXV_BATCH_VERTICES_MAX    (SGXV_BATCH_INDICES / 2u)
/* the most a stride may be (the MUL16 of index by stride is 16 x 16 bits) */
#define SGXV_FETCH_STRIDE_MAX   0xffffu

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

static void
cmd_buffer_reset(struct vk_command_buffer *vk, VkCommandBufferResetFlags flags)
{
   struct sgxv_cmd_buffer *cmd = container_of(vk, struct sgxv_cmd_buffer, vk);

   keep_free(cmd);
   clear_bos_free(cmd);
   vk_command_buffer_reset(&cmd->vk);
   util_dynarray_clear(&cmd->cmds);
   cmd->pipeline = NULL;
   memset(cmd->vbs, 0, sizeof(cmd->vbs));
   memset(&cmd->ib, 0, sizeof(cmd->ib));
   memset(cmd->sets, 0, sizeof(cmd->sets));
   memset(cmd->push, 0, sizeof(cmd->push));
   cmd->rendering = false;
   cmd->has_depth = false;
}

static void
cmd_buffer_destroy(struct vk_command_buffer *vk)
{
   struct sgxv_cmd_buffer *cmd = container_of(vk, struct sgxv_cmd_buffer, vk);

   keep_free(cmd);
   clear_bos_free(cmd);
   util_dynarray_fini(&cmd->clear_bos);
   util_dynarray_fini(&cmd->keep);
   util_dynarray_fini(&cmd->cmds);
   vk_command_buffer_finish(&cmd->vk);
   vk_free(&cmd->vk.pool->alloc, cmd);
}

const struct vk_command_buffer_ops sgxv_cmd_buffer_ops = {
   .create = cmd_buffer_create,
   .reset = cmd_buffer_reset,
   .destroy = cmd_buffer_destroy,
};

static struct sgxv_cmd *
cmd_add(struct sgxv_cmd_buffer *cmd, enum sgxv_cmd_type type)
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

static void
refuse(struct sgxv_cmd_buffer *cmd, const char *what)
{
   vk_errorf(cmd, VK_ERROR_FEATURE_NOT_PRESENT, "sgxv: %s is not run yet",
             what);
   vk_command_buffer_set_error(&cmd->vk, VK_ERROR_FEATURE_NOT_PRESENT);
}

/* a refusal after the BEGIN was added leaves it half built; it replays as the harmless flush
 * of an END (as a refused draw does) */
static void
refuse_begin(struct sgxv_cmd_buffer *cmd, struct sgxv_cmd *c, const char *what)
{
   c->type = SGXV_CMD_END_RENDERING;
   refuse(cmd, what);
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_BeginCommandBuffer(VkCommandBuffer commandBuffer,
                        const VkCommandBufferBeginInfo *info)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);

   cmd_buffer_reset(&cmd->vk, 0);
   vk_command_buffer_begin(&cmd->vk, info);
   if (cmd->vk.level == VK_COMMAND_BUFFER_LEVEL_SECONDARY)
      refuse(cmd, "a secondary command buffer");
   return vk_command_buffer_get_record_result(&cmd->vk);
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_EndCommandBuffer(VkCommandBuffer commandBuffer)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);

   return vk_command_buffer_end(&cmd->vk);
}

/* ---- clears of part of a color attachment: the clear pipeline's draw (sgxv_meta.c) ---- */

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
   cmd->clear_used = 0;
}

/* room for one clear's vertices: their CPU map and device address; NULL when there is none */
static float *
clear_vertices(struct sgxv_cmd_buffer *cmd, uint32_t *va)
{
   struct sgxv_device *dev = container_of(cmd->vk.base.device, struct sgxv_device, vk);
   struct sgxws_bo *bo = util_dynarray_num_elements(&cmd->clear_bos, struct sgxws_bo)
                            ? util_dynarray_top_ptr(&cmd->clear_bos, struct sgxws_bo)
                            : NULL;

   if (!bo || cmd->clear_used + SGXV_CLEAR_BYTES > SGXV_CLEAR_BO_BYTES) {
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
      cmd->clear_used = 0;
   }
   *va = bo->va + cmd->clear_used;
   float *v = (float *)((uint8_t *)bo->map + cmd->clear_used);

   cmd->clear_used += SGXV_CLEAR_BYTES;
   return v;
}

/* the render's color attachment set to rgba over the rectangle (in the target), every
 * component, whatever the bound pipeline and dynamic state are: a draw of its own */
static void
clear_rect(struct sgxv_cmd_buffer *cmd, const float rgba[SGXV_VEC4_COMPS], const VkRect2D *rect)
{
   struct sgxv_device *dev = container_of(cmd->vk.base.device, struct sgxv_device, vk);
   static const struct sgxv_key zero_key;
   static const float corners[SGXV_CLEAR_VERTICES][2] = {
      {-1.0f, -1.0f}, {SGXV_CLEAR_TRI_FAR, -1.0f}, {-1.0f, SGXV_CLEAR_TRI_FAR},
   };
   struct sgxv_pipeline *p = sgxv_meta_clear_pipeline(dev);
   const int64_t x0 = MAX2(rect->offset.x, 0), y0 = MAX2(rect->offset.y, 0);
   const int64_t x1 = MIN2((int64_t)rect->offset.x + rect->extent.width, (int64_t)cmd->fb_w);
   const int64_t y1 = MIN2((int64_t)rect->offset.y + rect->extent.height, (int64_t)cmd->fb_h);
   uint32_t va;
   float *v;

   if (x0 >= x1 || y0 >= y1)
      return;
   if (!p) {
      refuse(cmd, "a clear of part of the attachment (no clear pipeline)");
      return;
   }
   const struct sgxws_prog *vs = sgxv_pipeline_variant(dev, p, true, &zero_key);
   const struct sgxws_prog *fs = sgxv_pipeline_variant(dev, p, false, &zero_key);

   if (!vs || !fs || !(v = clear_vertices(cmd, &va))) {
      refuse(cmd, "a clear of part of the attachment (its draw not made)");
      return;
   }
   for (unsigned i = 0; i < SGXV_CLEAR_VERTICES; i++) {
      float *o = v + i * (SGXV_CLEAR_VERTEX_BYTES / sizeof(float));

      o[0] = corners[i][0];
      o[1] = corners[i][1];
      o[2] = 0.0f;
      o[3] = 1.0f;
      memcpy(o + SGXV_VEC4_COMPS, rgba, SGXV_VEC4_COMPS * sizeof(float));
   }
   struct sgxv_cmd *c = cmd_add(cmd, SGXV_CMD_DRAW);

   if (!c)
      return;
   memset(&c->draw, 0, sizeof(c->draw));
   c->draw.vs = vs;
   c->draw.fs = fs;
   c->draw.prim = p->prim;
   c->draw.vertex_count = SGXV_CLEAR_VERTICES;
   /* the viewport the whole target, depth untouched, the rectangle the pixels reached */
   struct sgxws_state *st = &c->draw.state;

   st->color_mask = p->color_mask;
   st->line_width = 1.0f;
   st->vp_scale[0] = cmd->fb_w / 2.0f;
   st->vp_scale[1] = cmd->fb_h / 2.0f;
   st->vp_scale[2] = 0.5f;
   st->vp_translate[0] = cmd->fb_w / 2.0f;
   st->vp_translate[1] = cmd->fb_h / 2.0f;
   st->vp_translate[2] = 0.5f;
   st->clip.x0 = (uint32_t)x0;
   st->clip.y0 = (uint32_t)y0;
   st->clip.x1 = (uint32_t)x1;
   st->clip.y1 = (uint32_t)y1;
   for (unsigned k = 0; k < p->n_attrs; k++) {
      const struct sgxv_vertex_attr *a = &p->attrs[k];

      c->draw.fetch[c->draw.n_fetch++] = (struct sgxws_fetch){
         .va = va + a->offset,
         .stride = SGXV_CLEAR_VERTEX_BYTES,
         .dwords = a->dwords,
         .reg = a->reg,
         .defaults = a->defaults,
         .idx_op = SGXWS_IDX,
      };
   }
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdClearAttachments(VkCommandBuffer commandBuffer, uint32_t attachmentCount,
                         const VkClearAttachment *pAttachments, uint32_t rectCount,
                         const VkClearRect *pRects)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);

   if (!cmd->rendering) {
      refuse(cmd, "a clear of attachments outside a render");
      return;
   }
   for (uint32_t i = 0; i < attachmentCount; i++) {
      const VkClearAttachment *a = &pAttachments[i];

      if (a->aspectMask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) {
         refuse(cmd, "a depth clear of part of the attachment");
         return;
      }
      if (!(a->aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) || a->colorAttachment)
         continue;
      for (uint32_t r = 0; r < rectCount; r++)
         clear_rect(cmd, a->clearValue.color.float32, &pRects[r].rect);
   }
}

/* ---- rendering ---- */

static bool
area_is_whole(const VkRect2D *a, uint32_t w, uint32_t h)
{
   return !a->offset.x && !a->offset.y && a->extent.width == w &&
          a->extent.height == h;
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdBeginRendering(VkCommandBuffer commandBuffer,
                       const VkRenderingInfo *info)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);
   const VkRenderingAttachmentInfo *da =
      info->pDepthAttachment && info->pDepthAttachment->imageView
         ? info->pDepthAttachment
         : NULL;
   struct sgxv_cmd *c;
   bool part_clear = false;

   if (info->colorAttachmentCount > 1 ||
       (info->pStencilAttachment && info->pStencilAttachment->imageView &&
        !(da && info->pStencilAttachment->imageView == da->imageView)) ||
       info->layerCount > 1 || info->viewMask) {
      refuse(cmd, "rendering to more than one color attachment, or to stencil");
      return;
   }
   c = cmd_add(cmd, SGXV_CMD_BEGIN_RENDERING);
   if (!c)
      return;
   c->begin.area = info->renderArea;
   if (info->colorAttachmentCount && info->pColorAttachments[0].imageView) {
      const VkRenderingAttachmentInfo *a = &info->pColorAttachments[0];
      VK_FROM_HANDLE(sgxv_image_view, view, a->imageView);
      struct sgxv_image *img =
         container_of(view->vk.image, struct sgxv_image, vk);

      if (a->resolveMode != VK_RESOLVE_MODE_NONE) {
         refuse_begin(cmd, c, "a resolve");
         return;
      }
      if (img->layout != SGXV_IMAGE_LAYOUT_ROWS) {
         refuse_begin(cmd, c, "rendering to an image that is not a color attachment");
         return;
      }
      c->begin.color = img;
      c->begin.clear = a->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR;
      memcpy(c->begin.clear_rgba, a->clearValue.color.float32,
             sizeof(c->begin.clear_rgba));
      cmd->fb_w = img->vk.extent.width;
      cmd->fb_h = img->vk.extent.height;
      /* a clear of the whole target is the render's (sgxws_clear); of less, the target is
       * loaded and the area drawn over (clear_rect) */
      if (c->begin.clear && !area_is_whole(&info->renderArea, cmd->fb_w, cmd->fb_h)) {
         c->begin.clear = false;
         part_clear = true;
      }
   } else {
      refuse_begin(cmd, c, "rendering with no color attachment");
      return;
   }
   cmd->has_depth = false;
   if (da) {
      VK_FROM_HANDLE(sgxv_image_view, view, da->imageView);
      struct sgxv_image *img =
         container_of(view->vk.image, struct sgxv_image, vk);

      /* the ZLS buffer is the render's tile-padded size: the same as the
       * color attachment's */
      if (img->layout != SGXV_IMAGE_LAYOUT_ZLS ||
          img->vk.extent.width != cmd->fb_w ||
          img->vk.extent.height != cmd->fb_h ||
          da->resolveMode != VK_RESOLVE_MODE_NONE) {
         refuse_begin(cmd, c, "a depth attachment of another size than the color one");
         return;
      }
      c->begin.depth = img;
      c->begin.depth_clear = da->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR;
      c->begin.depth_load = da->loadOp == VK_ATTACHMENT_LOAD_OP_LOAD;
      c->begin.depth_store = da->storeOp == VK_ATTACHMENT_STORE_OP_STORE;
      c->begin.clear_depth = da->clearValue.depthStencil.depth;
      if (c->begin.depth_clear &&
          !area_is_whole(&info->renderArea, cmd->fb_w, cmd->fb_h)) {
         refuse_begin(cmd, c, "a depth clear of part of the attachment");
         return;
      }
      cmd->has_depth = true;
   }
   cmd->rendering = true;
   if (part_clear)
      clear_rect(cmd, info->pColorAttachments[0].clearValue.color.float32, &info->renderArea);
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdEndRendering(VkCommandBuffer commandBuffer)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);

   cmd_add(cmd, SGXV_CMD_END_RENDERING);
   cmd->rendering = false;
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdBindPipeline(VkCommandBuffer commandBuffer,
                     VkPipelineBindPoint bindPoint, VkPipeline _pipeline)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(sgxv_pipeline, p, _pipeline);

   if (bindPoint != VK_PIPELINE_BIND_POINT_GRAPHICS) {
      refuse(cmd, "a compute pipeline");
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

   if (strides) {
      refuse(cmd, "dynamic vertex strides");
      return;
   }
   for (uint32_t i = 0; i < count && first + i < SGXV_VERTEX_BINDINGS_MAX;
        i++) {
      cmd->vbs[first + i].buffer = sgxv_buffer_from_handle(buffers[i]);
      cmd->vbs[first + i].offset = offsets[i];
   }
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdBindIndexBuffer(VkCommandBuffer commandBuffer, VkBuffer buffer,
                        VkDeviceSize offset, VkIndexType indexType)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);

   cmd->ib.buffer = sgxv_buffer_from_handle(buffer);
   cmd->ib.offset = offset;
   cmd->ib.type = indexType;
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
   uint32_t d = 0;

   if (bindPoint != VK_PIPELINE_BIND_POINT_GRAPHICS)
      return;
   for (uint32_t i = 0; i < count; i++) {
      VK_FROM_HANDLE(sgxv_descriptor_set, set, sets[i]);
      const uint32_t s = firstSet + i;

      if (s >= SGXV_SETS_MAX) {
         refuse(cmd, "a descriptor set past the fourth");
         return;
      }
      cmd->sets[s].set = set;
      memset(cmd->sets[s].dyn, 0, sizeof(cmd->sets[s].dyn));
      for (uint32_t k = 0; set && k < set->layout->n_dyn; k++) {
         const uint32_t off = d < dynamicOffsetCount ? dynamicOffsets[d++] : 0;

         if (k < ARRAY_SIZE(cmd->sets[s].dyn))
            cmd->sets[s].dyn[k] = off;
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
      refuse(cmd, "push constants past 128 bytes");
      return;
   }
   memcpy((uint8_t *)cmd->push + offset, values, size);
}

/* the draw's state from the pipeline and the dynamic state */
static bool
draw_state(struct sgxv_cmd_buffer *cmd, struct sgxws_state *st)
{
   const struct sgxv_pipeline *p = cmd->pipeline;
   const struct vk_dynamic_graphics_state *dyn =
      &cmd->vk.dynamic_graphics_state;
   const VkViewport *vp = &dyn->vp.viewports[0];
   const VkRect2D *sc = &dyn->vp.scissors[0];
   float x0, x1, y0, y1;

   memset(st, 0, sizeof(*st));
   st->cull = p->cull;
   st->front_ccw = p->front_ccw;
   st->color_mask = p->color_mask;
   st->line_width = 1.0f;
   /* depth: the attachment's test and write (a render without one has none) */
   if (cmd->has_depth && dyn->ds.depth.test_enable) {
      st->depth_func = SGXV_DEPTH_FUNC_BASE + dyn->ds.depth.compare_op;
      st->depth_write = dyn->ds.depth.write_enable;
   }
   /* the viewport as GL's for a framebuffer object (sgxv_pipeline.c): NDC -1 at
    * the first row in memory, depth -1 to 1 onto minDepth to maxDepth */
   st->vp_scale[0] = vp->width / 2.0f;
   st->vp_scale[1] = vp->height / 2.0f;
   st->vp_scale[2] = (vp->maxDepth - vp->minDepth) / 2.0f;
   st->vp_translate[0] = vp->x + vp->width / 2.0f;
   st->vp_translate[1] = vp->y + vp->height / 2.0f;
   st->vp_translate[2] = (vp->maxDepth + vp->minDepth) / 2.0f;
   /* the pixels it reaches: the viewport's rectangle and the scissor, in the
    * target */
   x0 = MIN2(vp->x, vp->x + vp->width);
   x1 = MAX2(vp->x, vp->x + vp->width);
   y0 = MIN2(vp->y, vp->y + vp->height);
   y1 = MAX2(vp->y, vp->y + vp->height);
   st->clip.x0 =
      (uint32_t)CLAMP(MAX2(x0, (float)sc->offset.x), 0.0f, (float)cmd->fb_w);
   st->clip.y0 =
      (uint32_t)CLAMP(MAX2(y0, (float)sc->offset.y), 0.0f, (float)cmd->fb_h);
   st->clip.x1 = (uint32_t)CLAMP(
      MIN2(x1, (float)sc->offset.x + sc->extent.width), 0.0f, (float)cmd->fb_w);
   st->clip.y1 =
      (uint32_t)CLAMP(MIN2(y1, (float)sc->offset.y + sc->extent.height), 0.0f,
                      (float)cmd->fb_h);
   return st->clip.x0 < st->clip.x1 && st->clip.y0 < st->clip.y1;
}

/* VkBlendFactor's as the blend epilogue's (enum sgx2_blend_factor, GL's order); the dual-source
 * ones have none (state_refusal, sgxv_pipeline.c) */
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
};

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

/* the color attachment's blend (VkBlendOp's order is the epilogue's, enum sgx2_blend_func), the
 * blend constants only when a factor reads them (one variant for every other color) */
static void
draw_blend(const struct vk_dynamic_graphics_state *dyn, struct sgx2_blend *b)
{
   const struct vk_color_blend_attachment_state *a = &dyn->cb.attachments[0];

   if (!dyn->cb.attachment_count || !a->blend_enable)
      return;
   b->enable = true;
   b->rgb_func = (uint8_t)a->color_blend_op;
   b->alpha_func = (uint8_t)a->alpha_blend_op;
   b->rgb_src = blend_factor[a->src_color_blend_factor];
   b->rgb_dst = blend_factor[a->dst_color_blend_factor];
   b->alpha_src = blend_factor[a->src_alpha_blend_factor];
   b->alpha_dst = blend_factor[a->dst_alpha_blend_factor];
   if (blend_reads_constant(a->src_color_blend_factor) ||
       blend_reads_constant(a->dst_color_blend_factor) ||
       blend_reads_constant(a->src_alpha_blend_factor) ||
       blend_reads_constant(a->dst_alpha_blend_factor)) {
      const float *k = dyn->cb.blend_constants;

      b->color = (uint32_t)float_to_ubyte(k[3]) << SGXV_BLEND_COLOR_A_SHIFT |
                  (uint32_t)float_to_ubyte(k[0]) << SGXV_BLEND_COLOR_R_SHIFT |
                  (uint32_t)float_to_ubyte(k[1]) << SGXV_BLEND_COLOR_G_SHIFT |
                  (uint32_t)float_to_ubyte(k[2]) << SGXV_BLEND_COLOR_B_SHIFT;
   }
}

/* the draw's values and texture words (struct sgxv_key) from the bound sets
 * and push constants; false with *why set when a descriptor can't be read */
static bool
draw_key(struct sgxv_cmd_buffer *cmd, struct sgxv_key *key, const char **why)
{
   const struct sgxv_pipeline *p = cmd->pipeline;

   memset(key, 0, sizeof(*key));
   draw_blend(&cmd->vk.dynamic_graphics_state, &key->blend);
   memcpy(key->values, cmd->push,
          MIN2(p->push_dwords, SGXV_PUSH_DWORDS_MAX) * sizeof(uint32_t));
   for (uint32_t s = 0; s < SGXV_SETS_MAX; s++) {
      const struct sgxv_descriptor_set *set = cmd->sets[s].set;

      if (!set)
         continue;
      for (uint32_t b = 0; b < set->layout->n_bindings; b++) {
         const struct sgxv_binding_layout *bl = &set->layout->bindings[b];

         for (uint32_t k = 0; k < bl->count; k++) {
            const struct sgxv_descriptor *d = &set->descs[bl->desc + k];

            if (d->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
                d->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
               const uint32_t u = p->bases.ubo[s] + bl->ubo + k;

               if (u >= SGXV_UBOS_MAX || !(p->ubos & BITFIELD_BIT(u)))
                  continue;
               if (!d->va) {
                  *why = "a draw reading a uniform buffer that isn't written";
                  return false;
               }
               key->values[SGXV_UBO_BASE_K + u] =
                  d->va + (d->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC
                              ? cmd->sets[s].dyn[bl->dyn + k]
                              : 0);
            } else if (d->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {
               const uint32_t unit = p->bases.tex[s] + bl->tex + k;

               if (unit >= SGXV_TEX_UNITS_MAX ||
                   !(p->tex_units & BITFIELD_BIT(unit)))
                  continue;
               if (!d->view) {
                  *why = "a draw sampling an image that isn't written";
                  return false;
               }
               if (!sgxv_view_tex_words(d->view, d->sampler, key->tex[unit],
                                        why))
                  return false;
               const VkFormat vf = d->view->vk.view_format;
               const struct sgxv_format *fmt = sgxv_format(vf);
               const struct sgxv_image *vimg =
                  container_of(d->view->vk.image, struct sgxv_image, vk);

               /* an sRGB image kept decoded: half floats in R, G, B, A order, read as F32,
                * nothing to decode or put in order */
               if (vimg->srgb_half) {
                  key->tex_float |= BITFIELD_BIT(unit);
                  continue;
               }
               if (sgx544_tex_raw_is_color(vk_format_to_pipe_format(vf)))
                  key->bgra |= BITFIELD_BIT(unit);
               if (fmt && fmt->srgb)
                  key->srgb |= BITFIELD_BIT(unit);
            }
         }
      }
   }
   return true;
}

/* an instanced draw's batch form: each field's shift and mask, and the instances a batch */
struct sgxv_batch {
   unsigned vshift, ishift;
   uint32_t vmask, imask;
   uint32_t per;
};

static bool
divides(uint32_t stride, unsigned shift)
{
   return !(stride & BITFIELD_MASK(shift));
}

/* the form of a batched draw of count vertices (SGXV_BATCH_*); NULL, or why there is none */
static const char *
batch_plan(const struct sgxv_pipeline *p, uint32_t count, int64_t base, struct sgxv_batch *b)
{
   const unsigned k = MAX2(SGXV_BATCH_VERTEX_BITS_MIN, util_logbase2_ceil(count));
   const unsigned m = SGXV_BATCH_INDEX_BITS - k;
   bool low_instance = p->vertex_id_reg < 0 || !base, low_vertex = true;

   if (count > SGXV_BATCH_VERTICES_MAX)
      return "an instanced draw of more vertices than a batch's index";
   for (unsigned a = 0; a < p->n_attrs; a++) {
      const uint32_t stride = p->binding_stride[p->attrs[a].binding];

      if (p->attrs[a].per_instance)
         low_vertex &= divides(stride, k);
      else
         low_instance &= divides(stride, m);
   }
   if (low_instance)
      *b = (struct sgxv_batch){.vshift = m, .ishift = 0};
   else if (low_vertex)
      *b = (struct sgxv_batch){.vshift = 0, .ishift = k};
   else
      return "an instanced draw whose strides suit no batch form";
   b->vmask = BITFIELD_MASK(k) << b->vshift;
   b->imask = BITFIELD_MASK(m) << b->ishift;
   /* (not the last instance number of the field: no index 0xffff) */
   b->per = BITFIELD_MASK(m);
   return NULL;
}

/* an instanced draw's batches: c, its fetches set for the first instance, becomes the first
 * batch, and each further one a copy of it, its per-instance attributes from that batch's
 * first instance on */
static void
draw_batches(struct sgxv_cmd_buffer *cmd, struct sgxv_cmd *c, uint32_t count,
             uint32_t instances, const struct sgxv_batch *bp)
{
   const struct sgxv_pipeline *p = cmd->pipeline;
   const uint32_t per = MIN2(instances, bp->per);
   struct sgxv_cmd_draw first;
   uint16_t *ix;

   /* the indices, the same for every batch (the last's a prefix) */
   ix = vk_alloc(&cmd->vk.pool->alloc, (size_t)per * count * sizeof(*ix),
                 SGXV_ALLOC_ALIGN_BYTES, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (!ix) {
      vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      return;
   }
   util_dynarray_append(&cmd->keep, ix);
   for (uint32_t i = 0; i < per; i++)
      for (uint32_t v = 0; v < count; v++)
         ix[i * count + v] = (uint16_t)(i << bp->ishift | v << bp->vshift);
   first = c->draw;
   first.indices = ix;
   for (uint32_t done = 0; done < instances; done += per) {
      const uint32_t n = MIN2(per, instances - done);
      struct sgxv_cmd *b = done ? cmd_add(cmd, SGXV_CMD_DRAW) : c;

      if (!b)
         return;
      b->draw = first;
      b->draw.n_indices = n * count;
      /* (the vertices the indices reach: up to the largest) */
      b->draw.vertex_count = ((n - 1) << bp->ishift | (count - 1) << bp->vshift) + 1;
      /* the per-instance attributes from this batch's first instance (the fetches are the
       * attributes' in order, draw_common) */
      for (unsigned k = 0; k < p->n_attrs; k++)
         if (p->attrs[k].per_instance)
            b->draw.fetch[k].va += done * p->binding_stride[p->attrs[k].binding];
   }
}

/* record a draw of count vertices, from first (an index buffer's: its first
 * index; vertex_offset added to every index) */
static void
draw_common(struct sgxv_cmd_buffer *cmd, uint32_t count, uint32_t instances,
            uint32_t first_instance, uint32_t first, bool indexed,
            int32_t vertex_offset)
{
   struct sgxv_device *dev =
      container_of(cmd->vk.base.device, struct sgxv_device, vk);
   struct sgxv_pipeline *p = cmd->pipeline;
   struct sgxv_cmd *c;
   struct sgxws_state st;
   struct sgxv_key key, vkey;
   const char *why = NULL;
   /* the vertex a fetch's index 0 is: a plain draw's first, an indexed one's
    * vertex offset */
   const int64_t base = indexed ? vertex_offset : first;

   if (!cmd->rendering || !p) {
      refuse(cmd, "a draw outside a render or without a pipeline");
      return;
   }
   /* a batch of instances (instances 1: a per-instance attribute is its first_instance's,
    * stride 0) */
   const bool batched = instances > 1;
   struct sgxv_batch bp = {0};

   if (!instances)
      return;
   if (batched && indexed) {
      refuse(cmd, "an instanced indexed draw");
      return;
   }
   if (batched && (why = batch_plan(p, count, base, &bp))) {
      refuse(cmd, why);
      return;
   }
   if (count > SGXWS_MAX_INDICES) {
      refuse(cmd, "a draw past the VDM's index limit");
      return;
   }
   if (base < 0 || (p->vertex_id_reg >= 0 &&
                    (uint64_t)base + (indexed ? SGXWS_MAX_INDICES + 1u : count) >
                       SGXV_VERTEX_ID_ENTRIES)) {
      refuse(cmd, "a draw from past the vertex index table");
      return;
   }
   if (!count || !draw_state(cmd, &st))
      return;
   if (!draw_key(cmd, &key, &why)) {
      refuse(cmd, why);
      return;
   }
   /* (the vertex program reads no texture: its variants share the values) */
   vkey = key;
   memset(vkey.tex, 0, sizeof(vkey.tex));
   vkey.bgra = vkey.srgb = vkey.tex_float = 0;
   memset(&vkey.blend, 0, sizeof(vkey.blend));
   c = cmd_add(cmd, SGXV_CMD_DRAW);
   if (!c)
      return;
   c->draw.vs = sgxv_pipeline_variant(dev, p, true, &vkey);
   c->draw.fs = sgxv_pipeline_variant(dev, p, false, &key);
   /* a blend reads the tile's color: o0 starts as it (sgxws_state.pass_type) */
   if (key.blend.enable)
      st.pass_type = SGXWS_PASS_TYPE_VAL_TRANSLUCENT;
   if (!c->draw.vs || !c->draw.fs) {
      c->type = SGXV_CMD_END_RENDERING; /* (never replayed: the buffer fails) */
      refuse(cmd, "a draw whose programs don't compile for its values");
      return;
   }
   c->draw.prim = p->prim;
   c->draw.vertex_count = count;
   c->draw.state = st;
   if (indexed) {
      const struct sgxv_buffer *ib = cmd->ib.buffer;

      if (!ib || !ib->mem || cmd->ib.type != VK_INDEX_TYPE_UINT16) {
         refuse(cmd, "a draw with other than 16-bit indices");
         return;
      }
      c->draw.idx_va = ib->mem->bo.va +
                       (uint32_t)(ib->offset + cmd->ib.offset +
                                  (uint64_t)first * SGXV_INDEX16_BYTES);
      c->draw.n_indices = count;
   }
   /* each attribute's DMA from its buffer, from the draw's base vertex */
   for (unsigned k = 0; k < p->n_attrs; k++) {
      const struct sgxv_vertex_attr *a = &p->attrs[k];
      const struct sgxv_buffer *buf = cmd->vbs[a->binding].buffer;
      uint32_t stride = p->binding_stride[a->binding];

      if (!buf || !buf->mem) {
         refuse(cmd, "a draw with an unbound vertex buffer");
         return;
      }
      const uint64_t from = a->per_instance ? first_instance : base;
      uint32_t fstride = stride;

      /* (a field's index, its bits where they are: the stride over their shift) */
      if (a->per_instance)
         fstride = batched ? stride >> bp.ishift : 0;
      else if (batched)
         fstride = stride >> bp.vshift;
      if (fstride > SGXV_FETCH_STRIDE_MAX) {
         refuse(cmd, "a vertex stride past the fetch's 16 bits");
         return;
      }
      c->draw.fetch[c->draw.n_fetch++] = (struct sgxws_fetch){
         .va = buf->mem->bo.va +
               (uint32_t)(buf->offset + cmd->vbs[a->binding].offset +
                          a->offset + from * stride),
         .stride = fstride,
         .dwords = a->dwords,
         .reg = a->reg,
         .defaults = a->defaults,
         .idx_op = batched ? SGXWS_IDX_AND : SGXWS_IDX,
         .idx_arg = (uint16_t)(a->per_instance ? bp.imask : bp.vmask),
      };
   }
   /* gl_VertexIndex: the device's table of indices, from the base vertex (a batch whose
    * vertex field is shifted: the table of j >> its shift, base 0) */
   uint32_t vid_va = dev->vertex_id.va + (uint32_t)base * sizeof(uint32_t);

   if (p->vertex_id_reg >= 0 && bp.vshift &&
       !(vid_va = sgxv_vertex_id_shifted(dev, bp.vshift))) {
      refuse(cmd, "a batch's vertex index table not made");
      return;
   }
   if (p->vertex_id_reg >= 0)
      c->draw.fetch[c->draw.n_fetch++] = (struct sgxws_fetch){
         .va = vid_va,
         .stride = sizeof(uint32_t),
         .dwords = 1,
         .reg = (uint8_t)p->vertex_id_reg,
         .defaults = false, /* (an integer scalar: x alone is read) */
         .idx_op = batched ? SGXWS_IDX_AND : SGXWS_IDX,
         .idx_arg = (uint16_t)bp.vmask,
      };
   if (sgxv_pipeline_streams(p) > dev->pdev->sgx_path->vertex_fetches) {
      refuse(cmd, "a draw with more vertex fetches than the core's streams");
      return;
   }
   /* the pixel task's samples, each its unit's words */
   for (unsigned k = 0; k < c->draw.fs->n_sample544 && k < SGXWS_544_SAMPLES_MAX;
        k++) {
      const unsigned unit = c->draw.fs->sample544[k].unit;

      if (unit >= SGXV_TEX_UNITS_MAX || !key.tex[unit][SGX544_TEX_BASE_WORD]) {
         refuse(cmd, "a draw sampling a unit with no image");
         return;
      }
      memcpy(c->draw.tex[k], key.tex[unit], sizeof(c->draw.tex[k]));
   }
   if (batched)
      draw_batches(cmd, c, count, instances, &bp);
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdDraw(VkCommandBuffer commandBuffer, uint32_t vertexCount,
             uint32_t instanceCount, uint32_t firstVertex,
             uint32_t firstInstance)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);

   draw_common(cmd, vertexCount, instanceCount, firstInstance, firstVertex,
               false, 0);
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdDrawIndexed(VkCommandBuffer commandBuffer, uint32_t indexCount,
                    uint32_t instanceCount, uint32_t firstIndex,
                    int32_t vertexOffset, uint32_t firstInstance)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);

   draw_common(cmd, indexCount, instanceCount, firstInstance, firstIndex, true,
               vertexOffset);
}

/* ---- copies, on the CPU at their place in the replay ---- */

static bool
copy_region_ok(struct sgxv_cmd_buffer *cmd, const struct sgxv_image *img,
               const VkBufferImageCopy2 *r)
{
   if (r->imageSubresource.aspectMask != VK_IMAGE_ASPECT_COLOR_BIT ||
       r->imageOffset.z || r->imageExtent.depth != 1 ||
       img->layout == SGXV_IMAGE_LAYOUT_ZLS || !img->mem) {
      refuse(cmd, "a copy of other than a color image's 2D region");
      return false;
   }
   return true;
}

static void
image_copy(struct sgxv_cmd_buffer *cmd, enum sgxv_cmd_type type,
           const struct sgxv_image *img, const struct sgxv_buffer *buf,
           const VkBufferImageCopy2 *r)
{
   const struct sgxv_format *fmt = sgxv_format(img->vk.format);
   const uint32_t row_texels =
      r->bufferRowLength ? r->bufferRowLength : r->imageExtent.width;
   struct sgxv_cmd *c;

   if (!copy_region_ok(cmd, img, r))
      return;
   c = cmd_add(cmd, type);
   if (!c)
      return;
   c->image_copy = (struct sgxv_cmd_image_copy){
      .img = img,
      .level = r->imageSubresource.mipLevel,
      .at = r->imageOffset,
      .size = r->imageExtent,
      .rows = (uint8_t *)buf->mem->bo.map + buf->offset + r->bufferOffset,
      .row_bytes = row_texels * fmt->cpp,
   };
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdCopyImageToBuffer2(VkCommandBuffer commandBuffer,
                           const VkCopyImageToBufferInfo2 *info)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(sgxv_image, img, info->srcImage);
   VK_FROM_HANDLE(sgxv_buffer, buf, info->dstBuffer);

   for (uint32_t i = 0; i < info->regionCount; i++)
      image_copy(cmd, SGXV_CMD_COPY_IMAGE_TO_BUFFER, img, buf,
                 &info->pRegions[i]);
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdCopyBufferToImage2(VkCommandBuffer commandBuffer,
                           const VkCopyBufferToImageInfo2 *info)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(sgxv_buffer, buf, info->srcBuffer);
   VK_FROM_HANDLE(sgxv_image, img, info->dstImage);

   for (uint32_t i = 0; i < info->regionCount; i++)
      image_copy(cmd, SGXV_CMD_COPY_BUFFER_TO_IMAGE, img, buf,
                 &info->pRegions[i]);
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdCopyBuffer2(VkCommandBuffer commandBuffer,
                    const VkCopyBufferInfo2 *info)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(sgxv_buffer, src, info->srcBuffer);
   VK_FROM_HANDLE(sgxv_buffer, dst, info->dstBuffer);

   for (uint32_t i = 0; i < info->regionCount; i++) {
      struct sgxv_cmd *c = cmd_add(cmd, SGXV_CMD_COPY_BUFFER);

      if (!c)
         return;
      c->copy = (struct sgxv_cmd_copy){
         .dst = (uint8_t *)dst->mem->bo.map + dst->offset +
                info->pRegions[i].dstOffset,
         .src = (const uint8_t *)src->mem->bo.map + src->offset +
                info->pRegions[i].srcOffset,
         .rows = 1,
         .row_bytes = (uint32_t)info->pRegions[i].size,
      };
   }
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdUpdateBuffer(VkCommandBuffer commandBuffer, VkBuffer dstBuffer,
                     VkDeviceSize dstOffset, VkDeviceSize size,
                     const void *data)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(sgxv_buffer, dst, dstBuffer);
   struct sgxv_cmd *c;
   void *keep;

   /* the bytes kept with the command buffer (its pool's), copied at the
    * command's place in the replay */
   keep = vk_alloc(&cmd->vk.pool->alloc, size, SGXV_ALLOC_ALIGN_BYTES,
                   VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (!keep) {
      vk_command_buffer_set_error(&cmd->vk, VK_ERROR_OUT_OF_HOST_MEMORY);
      return;
   }
   memcpy(keep, data, size);
   util_dynarray_append(&cmd->keep, keep);
   c = cmd_add(cmd, SGXV_CMD_COPY_BUFFER);
   if (!c)
      return;
   c->copy = (struct sgxv_cmd_copy){
      .dst = (uint8_t *)dst->mem->bo.map + dst->offset + dstOffset,
      .src = keep,
      .rows = 1,
      .row_bytes = (uint32_t)size,
   };
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdFillBuffer(VkCommandBuffer commandBuffer, VkBuffer dstBuffer,
                   VkDeviceSize dstOffset, VkDeviceSize size, uint32_t data)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(sgxv_buffer, dst, dstBuffer);
   struct sgxv_cmd *c = cmd_add(cmd, SGXV_CMD_FILL_BUFFER);

   if (!c)
      return;
   size = vk_buffer_range(&dst->vk, dstOffset, size);
   c->fill = (struct sgxv_cmd_fill){
      .dst =
         (uint32_t *)((uint8_t *)dst->mem->bo.map + dst->offset + dstOffset),
      .dwords = (uint32_t)(size / sizeof(uint32_t)),
      .value = data,
   };
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdPipelineBarrier2(VkCommandBuffer commandBuffer,
                         const VkDependencyInfo *info)
{
   /* (renders run in kick order, a CPU command waits for them: see the top) */
}

/* ---- the replay ---- */

static VkResult
begin(struct sgxv_queue *q, const struct sgxv_cmd_begin_rendering *b)
{
   struct sgxv_device *dev =
      container_of(q->vk.base.device, struct sgxv_device, vk);
   const struct sgxv_image *img = b->color;
   const struct sgxv_format *fmt = sgxv_format(img->vk.format);
   const uint32_t w = img->vk.extent.width, h = img->vk.extent.height;
   struct sgxws_target t = {
      .va = sgxv_image_va(img),
      .stride = img->stride_px,
      .bo = &img->mem->bo,
      .pbe_format = fmt->pbe_format,
      .t1_format = fmt->t1_format,
      .t1_layout = SGXV_T1_LAYOUT_VAL_STRIDED,
   };
   struct sgxws_rt *rt = sgxv_queue_rt(q, w, h);

   if (!rt)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   /* the depth attachment: the ZLS buffer, loaded and stored as its ops say
    * (a depth the render neither loads nor stores lives in the tiles alone) */
   if (b->depth) {
      t.zls_va = sgxv_image_va(b->depth);
      t.zls_load = b->depth_load;
      t.zls_nostore = !b->depth_load && !b->depth_store;
      if (t.zls_nostore)
         t.zls_va = 0;
   }
   /* a render that doesn't clear starts from what the target holds: its
    * background samples it (the core's words; none: from color 0) */
   if (!b->clear && dev->pdev->sgx_path->target_load_words &&
       !dev->pdev->sgx_path->target_load_words(img->vk.format, w, h, t.va,
                                               img->stride_px, t.tex544))
      return VK_ERROR_FORMAT_NOT_SUPPORTED;
   if (sgxws_begin(q->ctx, rt, &t))
      return VK_ERROR_DEVICE_LOST;
   /* the clears: color and depth together, or either alone (a write mask of
    * none clears the depth alone, sgxws_clear) */
   if (b->clear || b->depth_clear) {
      float rgba[SGXV_VEC4_COMPS];

      memcpy(rgba, b->clear_rgba, sizeof(rgba));
      if (b->clear) {
         q->ft.stamp = SGXV_STAMP_BASE + q->ft.clears++ % SGXV_STAMP_MOD;
         if (sgxv_debug & SGXV_DEBUG_STAMP)
            rgba[0] = (float)q->ft.stamp / SGXV_UNORM8_MAX;
      }
      if (sgxws_clear(q->ctx, rgba,
                      b->depth_clear ? b->clear_depth : 1.0f, b->depth_clear,
                      b->clear ? SGXV_CLEAR_WMASK_ALL : SGXV_CLEAR_WMASK_NONE,
                      -1))
         return VK_ERROR_DEVICE_LOST;
   }
   return VK_SUCCESS;
}

static VkResult
draw(struct sgxv_queue *q, const struct sgxv_cmd_draw *dr)
{
   struct sgxws_draw d = {
      .prim = dr->prim,
      .count = dr->vertex_count,
      .idx_va = dr->idx_va,
      .n_indices = dr->n_indices,
      .indices = dr->indices,
      .fetch = dr->fetch,
      .n_fetch = dr->n_fetch,
      .vs = dr->vs,
      .fs = dr->fs,
      .state = &dr->state,
      .tex = dr->fs->n_sample544 ? dr->tex : NULL,
   };

   return sgxws_draw(q->ctx, &d) ? VK_ERROR_DEVICE_LOST : VK_SUCCESS;
}

static void
copy(const struct sgxv_cmd_copy *c)
{
   for (uint32_t y = 0; y < c->rows; y++)
      memcpy((uint8_t *)c->dst + (size_t)y * c->dst_pitch,
             (const uint8_t *)c->src + (size_t)y * c->src_pitch, c->row_bytes);
}

static const char *const cmd_names[] = {
   [SGXV_CMD_BEGIN_RENDERING] = "begin rendering",
   [SGXV_CMD_DRAW] = "draw",
   [SGXV_CMD_END_RENDERING] = "end rendering",
   [SGXV_CMD_COPY_IMAGE_TO_BUFFER] = "copy image to buffer",
   [SGXV_CMD_COPY_BUFFER_TO_IMAGE] = "copy buffer to image",
   [SGXV_CMD_COPY_BUFFER] = "copy buffer",
   [SGXV_CMD_FILL_BUFFER] = "fill buffer",
};

/* a command the CPU runs reads or writes memory the renders kicked before it may use: it waits
 * for them (the renders in flight, from earlier submits too) */
static VkResult
cpu_wait(struct sgxv_queue *q)
{
   const uint64_t t0 = os_time_get_nano();
   const int e = sgxws_wait_idle(q->ctx, SGXV_RENDER_WAIT_MS);

   q->ft.cpu_wait_ns += os_time_get_nano() - t0;
   return e ? VK_ERROR_DEVICE_LOST : VK_SUCCESS;
}

VkResult
sgxv_cmd_buffer_replay(struct sgxv_queue *q, struct sgxv_cmd_buffer *cmd)
{
   VkResult r = VK_SUCCESS;

   util_dynarray_foreach (&cmd->cmds, struct sgxv_cmd, c) {
      if (sgxv_debug & SGXV_DEBUG_CMD)
         fprintf(stderr, "sgxv: %s\n", cmd_names[c->type]);
      switch (c->type) {
      case SGXV_CMD_BEGIN_RENDERING:
         r = begin(q, &c->begin);
         break;
      case SGXV_CMD_DRAW:
         r = (sgxv_debug & SGXV_DEBUG_NODRAW) ? VK_SUCCESS : draw(q, &c->draw);
         break;
      case SGXV_CMD_END_RENDERING:
         /* the frame kicked (SGXV_DEBUG=sync: and waited for); later renders follow it in
          * kick order, and a CPU command waits for it (cpu_wait) */
         r = sgxws_flush(q->ctx, (sgxv_debug & SGXV_DEBUG_SYNC) ? SGXV_RENDER_WAIT_MS : 0)
                ? VK_ERROR_DEVICE_LOST
                : VK_SUCCESS;
         break;
      default:
         break;
      }
      if (r != VK_SUCCESS)
         return r;
      switch (c->type) {
      case SGXV_CMD_COPY_IMAGE_TO_BUFFER:
      case SGXV_CMD_COPY_BUFFER_TO_IMAGE:
      case SGXV_CMD_COPY_BUFFER:
      case SGXV_CMD_FILL_BUFFER:
         r = cpu_wait(q);
         break;
      default:
         break;
      }
      if (r != VK_SUCCESS)
         return r;
      switch (c->type) {
      case SGXV_CMD_COPY_IMAGE_TO_BUFFER:
      case SGXV_CMD_COPY_BUFFER_TO_IMAGE:
         sgxv_image_copy_rows(c->image_copy.img, c->image_copy.level,
                              &c->image_copy.at, &c->image_copy.size,
                              c->image_copy.rows, c->image_copy.row_bytes,
                              c->type == SGXV_CMD_COPY_BUFFER_TO_IMAGE);
         break;
      case SGXV_CMD_COPY_BUFFER:
         copy(&c->copy);
         break;
      case SGXV_CMD_FILL_BUFFER:
         for (uint32_t i = 0; i < c->fill.dwords; i++)
            c->fill.dst[i] = c->fill.value;
         break;
      default:
         break;
      }
      if (r != VK_SUCCESS)
         return r;
   }
   return VK_SUCCESS;
}
