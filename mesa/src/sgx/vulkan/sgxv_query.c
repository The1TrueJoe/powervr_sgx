/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * Occlusion queries and events.
 *
 * The ISP counts a draw's visible samples in one of eight registers a render, which the kernel
 * hands back with it (sgxws_vis_*). A query takes a register in each render it counts in; once such
 * a render is done its count is added to the query's (sgxv_query_harvest), and a query that has ended
 * with nothing left to add has its result. A render whose queries need a ninth register is kicked and
 * begun again, loading what it had.
 *
 * An event is a flag in host memory: the command buffers' sets and resets are the CPU's, once the
 * renders before them are done, and a wait looks at it from the submit's thread, which a device that
 * has events gives its queue (so that vkQueueSubmit returns to an application that sets one after).
 */

#include <string.h>

#include "util/log.h"
#include "util/os_time.h"
#include "util/u_atomic.h"
#include "util/u_math.h"
#include "vk_alloc.h"

#include "sgxv_private.h"

/* the ISP's visibility registers */
#define VIS_REGS 8u
/* the renders a count may wait before its slot is used again, with some to spare */
#define VIS_RENDERS_MAX (SGXWS_VIS_SLOTS - 16u)
/* a poll of an event or a query, and the longest a command buffer waits for an event */
#define POLL_US       200
#define EVENT_WAIT_NS (10ull * 1000 * 1000 * 1000)

/* ---- pools ---- */

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_CreateQueryPool(VkDevice _device, const VkQueryPoolCreateInfo *pCreateInfo,
                     const VkAllocationCallbacks *pAllocator, VkQueryPool *pQueryPool)
{
   VK_FROM_HANDLE(sgxv_device, dev, _device);
   struct sgxv_query_pool *pool;

   if (pCreateInfo->queryType != VK_QUERY_TYPE_OCCLUSION || !sgxws_vis_ok(dev->pdev->ws))
      return vk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT, "sgxv: no queries of type %d",
                       pCreateInfo->queryType);
   pool = vk_query_pool_create(&dev->vk, pCreateInfo, pAllocator,
                               sizeof(*pool) + pCreateInfo->queryCount * sizeof(struct sgxv_query));
   if (!pool)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   pool->queries = (struct sgxv_query *)(pool + 1);
   memset(pool->queries, 0, pCreateInfo->queryCount * sizeof(*pool->queries));
   *pQueryPool = sgxv_query_pool_to_handle(pool);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
sgxv_DestroyQueryPool(VkDevice _device, VkQueryPool queryPool, const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(sgxv_device, dev, _device);
   VK_FROM_HANDLE(sgxv_query_pool, pool, queryPool);

   if (!pool)
      return;
   /* (its submits are done; what they counted may not have been asked for) */
   simple_mtx_lock(&dev->pdev->ws_lock);
   if (dev->queue.ctx) {
      struct util_dynarray *left = &dev->queue.query.pending;
      unsigned n = 0;

      util_dynarray_foreach (left, struct sgxv_query_part, part)
         if (part->query < pool->queries || part->query >= pool->queries + pool->vk.query_count)
            *util_dynarray_element(left, struct sgxv_query_part, n++) = *part;
      left->size = n * sizeof(struct sgxv_query_part);
   }
   simple_mtx_unlock(&dev->pdev->ws_lock);
   vk_query_pool_destroy(&dev->vk, pAllocator, &pool->vk);
}

/* ---- counting: the replay's, with the winsys locked ---- */

void
sgxv_query_harvest(struct sgxv_queue *q)
{
   struct util_dynarray *left = &q->query.pending;
   unsigned n = 0;

   if (!left->size)
      return;
   util_dynarray_foreach (left, struct sgxv_query_part, part) {
      uint64_t samples = 0;

      if (!sgxws_seq_done(q->ctx, part->seq)) {
         *util_dynarray_element(left, struct sgxv_query_part, n++) = *part;
         continue;
      }
      if (sgxws_vis_sum(q->ctx, part->seq, part->seq, part->reg, &samples))
         part->query->samples += samples;
      p_atomic_dec(&part->query->pending);
   }
   left->size = n * sizeof(struct sgxv_query_part);
}

/* a register of the render being replayed for the query that counts */
static VkResult
take_register(struct sgxv_queue *q)
{
   struct sgxv_query_part part = {.query = q->query.active};
   struct sgxv_query_part *slot;

   if (q->render.vis_regs == VIS_REGS) {
      struct sgxws_rt *rt = sgxv_queue_rt(q, q->render.w * q->render.h == 1 ? 2 : q->render.w, q->render.h,
                                          MAX2(q->render.target.samples, 1));

      if (sgxws_flush(q->ctx, 0) || !rt || sgxws_begin(q->ctx, rt, &q->render.target))
         return VK_ERROR_DEVICE_LOST;
      q->render.vis_regs = 0;
   }
   /* (a count not looked at while its slot is still its own is lost) */
   if (q->query.pending.size &&
       sgxws_next_seq(q->ctx) - util_dynarray_element(&q->query.pending, struct sgxv_query_part, 0)->seq >
          VIS_RENDERS_MAX) {
      if (sgxws_wait_idle(q->ctx, SGXV_RENDER_WAIT_MS))
         return VK_ERROR_DEVICE_LOST;
      sgxv_query_harvest(q);
   }
   part.seq = sgxws_next_seq(q->ctx);
   part.reg = q->render.vis_regs++;
   slot = util_dynarray_grow(&q->query.pending, struct sgxv_query_part, 1);
   if (!slot)
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   *slot = part;
   p_atomic_inc(&part.query->pending);
   q->query.vis = 1 + part.reg;
   return VK_SUCCESS;
}

VkResult
sgxv_query_render(struct sgxv_queue *q)
{
   return q->query.active ? take_register(q) : VK_SUCCESS;
}

VkResult
sgxv_query_begin(struct sgxv_queue *q, struct sgxv_query *query)
{
   q->query.active = query;
   return q->render.w ? take_register(q) : VK_SUCCESS;
}

void
sgxv_query_end(struct sgxv_queue *q, struct sgxv_query *query)
{
   q->query.active = NULL;
   q->query.vis = 0;
   p_atomic_set(&query->ended, true);
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdBeginQuery(VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t query,
                   VkQueryControlFlags flags)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(sgxv_query_pool, pool, queryPool);
   struct sgxv_cmd *c = sgxv_cmd_add(cmd, SGXV_CMD_QUERY_BEGIN);

   if (c)
      c->query = &pool->queries[query];
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdEndQuery(VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t query)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(sgxv_query_pool, pool, queryPool);
   struct sgxv_cmd *c = sgxv_cmd_add(cmd, SGXV_CMD_QUERY_END);

   if (c)
      c->query = &pool->queries[query];
   /* in a render of views a query is as many as the views: the first counts every view's samples (each
    * view's replay counts into it), the others end with none (the spec lets the first have the total) */
   for (unsigned k = 1; k < util_bitcount(cmd->view_mask); k++)
      if ((c = sgxv_cmd_add(cmd, SGXV_CMD_QUERY_END)))
         c->query = &pool->queries[query + k];
}

/* ---- resets and results ---- */

struct query_range {
   struct sgxv_query *first;
   uint32_t count;
   /* a copy's */
   uint8_t *dst;
   VkDeviceSize stride;
   VkQueryResultFlags flags;
};

static void
run_query_reset(struct sgxv_queue *q, const void *args)
{
   const struct query_range *r = args;

   sgxv_query_harvest(q);
   memset(r->first, 0, r->count * sizeof(*r->first));
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdResetQueryPool(VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t firstQuery,
                       uint32_t queryCount)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(sgxv_query_pool, pool, queryPool);
   const struct query_range r = {.first = &pool->queries[firstQuery], .count = queryCount};

   sgxv_cmd_host(cmd, run_query_reset, &r, sizeof(r), 0);
}

/* (no submitted command uses them, so nothing waits: the renders of an ended query are done) */
VKAPI_ATTR void VKAPI_CALL
sgxv_ResetQueryPool(VkDevice device, VkQueryPool queryPool, uint32_t firstQuery, uint32_t queryCount)
{
   VK_FROM_HANDLE(sgxv_device, dev, device);
   VK_FROM_HANDLE(sgxv_query_pool, pool, queryPool);
   const struct query_range r = {.first = &pool->queries[firstQuery], .count = queryCount};

   simple_mtx_lock(&dev->pdev->ws_lock);
   run_query_reset(&dev->queue, &r);
   simple_mtx_unlock(&dev->pdev->ws_lock);
}

static bool
query_available(const struct sgxv_query *query)
{
   return p_atomic_read(&query->ended) && !p_atomic_read(&query->pending);
}

/* a query's result where the application asked for it */
static void
write_result(const struct sgxv_query *query, uint8_t *dst, VkQueryResultFlags flags)
{
   const bool ok = query_available(query), wide = flags & VK_QUERY_RESULT_64_BIT;
   const uint64_t values[] = {query->samples, ok};
   const unsigned n = flags & VK_QUERY_RESULT_WITH_AVAILABILITY_BIT ? 2 : 1;

   for (unsigned k = 0; k < n; k++) {
      const uint32_t narrow = (uint32_t)MIN2(values[k], UINT32_MAX);

      if (k == 0 && !ok && !(flags & VK_QUERY_RESULT_PARTIAL_BIT))
         continue;
      if (wide)
         memcpy(dst + k * sizeof(uint64_t), &values[k], sizeof(uint64_t));
      else
         memcpy(dst + k * sizeof(uint32_t), &narrow, sizeof(narrow));
   }
}

static void
run_query_copy(struct sgxv_queue *q, const void *args)
{
   const struct query_range *r = args;

   sgxv_query_harvest(q);
   for (uint32_t i = 0; i < r->count; i++)
      write_result(&r->first[i], r->dst + i * r->stride, r->flags);
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdCopyQueryPoolResults(VkCommandBuffer commandBuffer, VkQueryPool queryPool, uint32_t firstQuery,
                             uint32_t queryCount, VkBuffer dstBuffer, VkDeviceSize dstOffset,
                             VkDeviceSize stride, VkQueryResultFlags flags)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(sgxv_query_pool, pool, queryPool);
   VK_FROM_HANDLE(sgxv_buffer, buf, dstBuffer);
   const struct query_range r = {
      .first = &pool->queries[firstQuery],
      .count = queryCount,
      .dst = (uint8_t *)buf->mem->bo.map + buf->offset + dstOffset,
      .stride = stride,
      .flags = flags,
   };

   sgxv_cmd_host(cmd, run_query_copy, &r, sizeof(r), 0);
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_GetQueryPoolResults(VkDevice _device, VkQueryPool queryPool, uint32_t firstQuery,
                         uint32_t queryCount, size_t dataSize, void *pData, VkDeviceSize stride,
                         VkQueryResultFlags flags)
{
   VK_FROM_HANDLE(sgxv_device, dev, _device);
   VK_FROM_HANDLE(sgxv_query_pool, pool, queryPool);
   const uint64_t deadline = os_time_get_nano() + (uint64_t)SGXV_RENDER_WAIT_MS * 1000 * 1000;
   VkResult r = VK_SUCCESS;

   for (uint32_t i = 0; i < queryCount; i++) {
      const struct sgxv_query *query = &pool->queries[firstQuery + i];

      while (!query_available(query)) {
         if (vk_device_is_lost(&dev->vk))
            return VK_ERROR_DEVICE_LOST;
         simple_mtx_lock(&dev->pdev->ws_lock);
         if (dev->queue.ctx)
            sgxv_query_harvest(&dev->queue);
         simple_mtx_unlock(&dev->pdev->ws_lock);
         if (query_available(query) || !(flags & VK_QUERY_RESULT_WAIT_BIT))
            break;
         if (os_time_get_nano() > deadline)
            return vk_device_set_lost(&dev->vk, "a query's result never came");
         os_time_sleep(POLL_US);
      }
      if (!query_available(query))
         r = VK_NOT_READY;
      write_result(query, (uint8_t *)pData + i * stride, flags);
   }
   return r;
}

/* ---- events ---- */

struct sgxv_event {
   struct vk_object_base base;
   uint32_t set;
};
VK_DEFINE_NONDISP_HANDLE_CASTS(sgxv_event, base, VkEvent, VK_OBJECT_TYPE_EVENT)

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_CreateEvent(VkDevice _device, const VkEventCreateInfo *pCreateInfo,
                 const VkAllocationCallbacks *pAllocator, VkEvent *pEvent)
{
   VK_FROM_HANDLE(sgxv_device, dev, _device);
   struct sgxv_event *event =
      vk_object_zalloc(&dev->vk, pAllocator, sizeof(*event), VK_OBJECT_TYPE_EVENT);
   VkResult r = VK_SUCCESS;

   if (!event)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   if (dev->queue.ctx)
      r = vk_queue_enable_submit_thread(&dev->queue.vk);
   if (r != VK_SUCCESS) {
      vk_object_free(&dev->vk, pAllocator, event);
      return r;
   }
   *pEvent = sgxv_event_to_handle(event);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
sgxv_DestroyEvent(VkDevice _device, VkEvent _event, const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(sgxv_device, dev, _device);
   VK_FROM_HANDLE(sgxv_event, event, _event);

   if (event)
      vk_object_free(&dev->vk, pAllocator, event);
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_GetEventStatus(VkDevice _device, VkEvent _event)
{
   VK_FROM_HANDLE(sgxv_event, event, _event);

   return p_atomic_read(&event->set) ? VK_EVENT_SET : VK_EVENT_RESET;
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_SetEvent(VkDevice _device, VkEvent _event)
{
   VK_FROM_HANDLE(sgxv_event, event, _event);

   p_atomic_set(&event->set, 1);
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_ResetEvent(VkDevice _device, VkEvent _event)
{
   VK_FROM_HANDLE(sgxv_event, event, _event);

   p_atomic_set(&event->set, 0);
   return VK_SUCCESS;
}

struct event_write {
   struct sgxv_event *event;
   uint32_t set;
};

static void
run_event_write(struct sgxv_queue *q, const void *args)
{
   const struct event_write *w = args;

   p_atomic_set(&w->event->set, w->set);
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdSetEvent2(VkCommandBuffer commandBuffer, VkEvent event, const VkDependencyInfo *info)
{
   const struct event_write w = {sgxv_event_from_handle(event), 1};

   sgxv_cmd_host(sgxv_cmd_buffer_from_handle(commandBuffer), run_event_write, &w, sizeof(w), 0);
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdResetEvent2(VkCommandBuffer commandBuffer, VkEvent event, VkPipelineStageFlags2 stage)
{
   const struct event_write w = {sgxv_event_from_handle(event), 0};

   sgxv_cmd_host(sgxv_cmd_buffer_from_handle(commandBuffer), run_event_write, &w, sizeof(w), 0);
}

/* (the replay holds the winsys's lock: let go of while it waits for the host) */
static void
run_event_wait(struct sgxv_queue *q, const void *args)
{
   struct sgxv_device *dev = container_of(q->vk.base.device, struct sgxv_device, vk);
   const struct sgxv_event *event = *(struct sgxv_event *const *)args;
   const uint64_t deadline = os_time_get_nano() + EVENT_WAIT_NS;

   if (p_atomic_read(&event->set))
      return;
   simple_mtx_unlock(&dev->pdev->ws_lock);
   while (!p_atomic_read(&event->set) && os_time_get_nano() < deadline)
      os_time_sleep(POLL_US);
   simple_mtx_lock(&dev->pdev->ws_lock);
   if (!p_atomic_read(&event->set))
      mesa_loge("sgxv: an event a command buffer waits for was not set in %u s",
                (unsigned)(EVENT_WAIT_NS / (1000 * 1000 * 1000)));
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdWaitEvents2(VkCommandBuffer commandBuffer, uint32_t count, const VkEvent *pEvents,
                    const VkDependencyInfo *infos)
{
   for (uint32_t i = 0; i < count; i++) {
      struct sgxv_event *const event = sgxv_event_from_handle(pEvents[i]);

      sgxv_cmd_host(sgxv_cmd_buffer_from_handle(commandBuffer), run_event_wait, &event, sizeof(event),
                    0);
   }
}
