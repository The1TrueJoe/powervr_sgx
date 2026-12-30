/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * Samplers, descriptor set layouts, pools and sets. The SGX has no descriptor
 * hardware: a set is the driver's list of what each binding names, and a draw
 * reads it when it is recorded (sgxv_cmd.c). A uniform buffer becomes its
 * address among the program's values, an image and its sampler a texture unit (sgxv_tex.c). A pipeline
 * numbers the buffers and units its programs read (sgxv_pipeline.c), so a layout may have any.
 */

#include <string.h>

#include "util/macros.h"
#include "vk_alloc.h"
#include "vk_descriptor_update_template.h"
#include "vk_descriptors.h"
#include "vk_pipeline_layout.h"
#include "vk_util.h"

#include "sgxv_private.h"

/* ---- samplers ---- */

static uint8_t
sampler_wrap(VkSamplerAddressMode m)
{
   switch (m) {
   case VK_SAMPLER_ADDRESS_MODE_REPEAT:
      return SGXV_WRAP_REPEAT;
   case VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT:
      return SGXV_WRAP_MIRROR;
   case VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER:
      return SGXV_WRAP_BORDER;
   case VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE:
      return SGXV_WRAP_MIRROR_CLAMP;
   default:
      return SGXV_WRAP_CLAMP;
   }
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_CreateSampler(VkDevice _device, const VkSamplerCreateInfo *ci,
                   const VkAllocationCallbacks *pAllocator, VkSampler *pSampler)
{
   VK_FROM_HANDLE(sgxv_device, dev, _device);
   struct sgxv_sampler *s;

   s = vk_object_zalloc(&dev->vk, pAllocator, sizeof(*s),
                        VK_OBJECT_TYPE_SAMPLER);
   if (!s)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   s->wrap[0] = sampler_wrap(ci->addressModeU);
   s->wrap[1] = sampler_wrap(ci->addressModeV);
   s->wrap[2] = sampler_wrap(ci->addressModeW);
   s->min_linear = ci->minFilter == VK_FILTER_LINEAR;
   s->mag_linear = ci->magFilter == VK_FILTER_LINEAR;
   s->mip_linear = ci->mipmapMode == VK_SAMPLER_MIPMAP_MODE_LINEAR;
   s->bias = ci->mipLodBias;
   s->min_lod = ci->minLod;
   s->max_lod = ci->maxLod;
   s->compare = ci->compareEnable ? 1 + ci->compareOp : 0;
   s->border = ci->borderColor;
   s->unnormalized = ci->unnormalizedCoordinates;
   *pSampler = sgxv_sampler_to_handle(s);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
sgxv_DestroySampler(VkDevice _device, VkSampler _sampler,
                    const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(sgxv_device, dev, _device);
   VK_FROM_HANDLE(sgxv_sampler, s, _sampler);

   if (s)
      vk_object_free(&dev->vk, pAllocator, s);
}

/* ---- texel buffers ---- */

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_CreateBufferView(VkDevice _device, const VkBufferViewCreateInfo *ci,
                      const VkAllocationCallbacks *pAllocator, VkBufferView *pView)
{
   VK_FROM_HANDLE(sgxv_device, dev, _device);
   struct vk_buffer_view *view = vk_buffer_view_create(&dev->vk, ci, pAllocator, sizeof(*view));

   if (!view)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   *pView = vk_buffer_view_to_handle(view);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
sgxv_DestroyBufferView(VkDevice _device, VkBufferView _view, const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(sgxv_device, dev, _device);
   VK_FROM_HANDLE(vk_buffer_view, view, _view);

   if (view)
      vk_buffer_view_destroy(&dev->vk, pAllocator, view);
}

/* ---- set layouts ---- */

static bool
is_dynamic(VkDescriptorType t)
{
   return t == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC || t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
}

static bool
has_sampler(VkDescriptorType t)
{
   return t == VK_DESCRIPTOR_TYPE_SAMPLER || t == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
}

static void
set_layout_destroy(struct vk_device *vk, struct vk_descriptor_set_layout *l)
{
   struct sgxv_descriptor_set_layout *layout =
      container_of(l, struct sgxv_descriptor_set_layout, vk);

   vk_free(&vk->alloc, layout->bindings);
   vk_descriptor_set_layout_destroy(vk, l);
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_CreateDescriptorSetLayout(VkDevice _device,
                               const VkDescriptorSetLayoutCreateInfo *ci,
                               const VkAllocationCallbacks *pAllocator,
                               VkDescriptorSetLayout *pSetLayout)
{
   VK_FROM_HANDLE(sgxv_device, dev, _device);
   struct sgxv_descriptor_set_layout *layout;
   uint32_t n_bindings = 0, n_immutable = 0;

   for (uint32_t i = 0; i < ci->bindingCount; i++) {
      const VkDescriptorSetLayoutBinding *b = &ci->pBindings[i];

      if (b->binding >= SGXV_BINDING_NUMBER_MAX)
         return vk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT,
                          "sgxv: binding %u is past the driver's %u",
                          b->binding, SGXV_BINDING_NUMBER_MAX);
      n_bindings = MAX2(n_bindings, b->binding + 1);
      if (has_sampler(b->descriptorType) && b->pImmutableSamplers)
         n_immutable += b->descriptorCount;
   }
   layout = vk_descriptor_set_layout_zalloc(&dev->vk, sizeof(*layout), ci);
   if (!layout)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   layout->vk.destroy = set_layout_destroy;
   /* the bindings, then the immutable samplers they point into */
   layout->bindings = vk_zalloc(
      &dev->vk.alloc,
      n_bindings * sizeof(*layout->bindings) +
         n_immutable * sizeof(struct sgxv_sampler *),
      SGXV_ALLOC_ALIGN_BYTES, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (n_bindings && !layout->bindings) {
      vk_descriptor_set_layout_unref(&dev->vk, &layout->vk);
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   }
   layout->n_bindings = n_bindings;
   const struct sgxv_sampler **imm =
      (const struct sgxv_sampler **)(layout->bindings + n_bindings);

   /* in binding order, so a set's buffers and units follow its bindings */
   VkDescriptorSetLayoutBinding *sorted = NULL;
   VkResult r = vk_create_sorted_bindings(ci->pBindings, ci->bindingCount,
                                          &sorted, NULL, NULL);
   if (r != VK_SUCCESS) {
      vk_descriptor_set_layout_unref(&dev->vk, &layout->vk);
      return vk_error(dev, r);
   }
   for (uint32_t i = 0; i < ci->bindingCount; i++) {
      const VkDescriptorSetLayoutBinding *b = &sorted[i];
      struct sgxv_binding_layout *bl = &layout->bindings[b->binding];

      bl->type = b->descriptorType;
      bl->count = b->descriptorCount;
      bl->desc = layout->n_descs;
      bl->dyn = layout->n_dyn;
      layout->n_descs += b->descriptorCount;
      if (is_dynamic(b->descriptorType))
         layout->n_dyn += b->descriptorCount;
      if (has_sampler(b->descriptorType) && b->pImmutableSamplers) {
         bl->immutable = imm;
         for (uint32_t k = 0; k < b->descriptorCount; k++)
            *imm++ = sgxv_sampler_from_handle(b->pImmutableSamplers[k]);
      }
   }
   free(sorted);
   layout->vk.dynamic_descriptor_count = layout->n_dyn;
   *pSetLayout = sgxv_descriptor_set_layout_to_handle(layout);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
sgxv_GetDescriptorSetLayoutSupport(VkDevice _device,
                                   const VkDescriptorSetLayoutCreateInfo *ci,
                                   VkDescriptorSetLayoutSupport *support)
{
   /* (a set may hold more than a pipeline reads: sgxv_pipeline.c numbers those that are read) */
   uint32_t dyn = 0;

   for (uint32_t i = 0; i < ci->bindingCount; i++)
      if (is_dynamic(ci->pBindings[i].descriptorType))
         dyn += ci->pBindings[i].descriptorCount;
   support->supported = dyn <= SGXV_DYNAMIC_BUFFERS_MAX;
}

/* ---- pools and sets ---- */

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_CreateDescriptorPool(VkDevice _device,
                          const VkDescriptorPoolCreateInfo *ci,
                          const VkAllocationCallbacks *pAllocator,
                          VkDescriptorPool *pPool)
{
   VK_FROM_HANDLE(sgxv_device, dev, _device);
   struct sgxv_descriptor_pool *pool;

   pool = vk_object_zalloc(&dev->vk, pAllocator, sizeof(*pool),
                           VK_OBJECT_TYPE_DESCRIPTOR_POOL);
   if (!pool)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   list_inithead(&pool->sets);
   *pPool = sgxv_descriptor_pool_to_handle(pool);
   return VK_SUCCESS;
}

static void
set_free(struct sgxv_device *dev, struct sgxv_descriptor_set *set)
{
   list_del(&set->link);
   vk_descriptor_set_layout_unref(&dev->vk, &set->layout->vk);
   vk_object_free(&dev->vk, NULL, set);
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_ResetDescriptorPool(VkDevice _device, VkDescriptorPool _pool,
                         VkDescriptorPoolResetFlags flags)
{
   VK_FROM_HANDLE(sgxv_device, dev, _device);
   VK_FROM_HANDLE(sgxv_descriptor_pool, pool, _pool);

   list_for_each_entry_safe (struct sgxv_descriptor_set, set, &pool->sets,
                             link)
      set_free(dev, set);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
sgxv_DestroyDescriptorPool(VkDevice _device, VkDescriptorPool _pool,
                           const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(sgxv_device, dev, _device);
   VK_FROM_HANDLE(sgxv_descriptor_pool, pool, _pool);

   if (!pool)
      return;
   sgxv_ResetDescriptorPool(_device, _pool, 0);
   vk_object_free(&dev->vk, pAllocator, pool);
}

/* a new set's descriptors: each binding's type and its immutable samplers (descs follows the set) */
static void
set_init(struct sgxv_descriptor_set *set, struct sgxv_descriptor_set_layout *layout)
{
   set->layout = layout;
   set->descs = (struct sgxv_descriptor *)(set + 1);
   for (uint32_t b = 0; b < layout->n_bindings; b++) {
      const struct sgxv_binding_layout *bl = &layout->bindings[b];

      for (uint32_t k = 0; k < bl->count; k++) {
         set->descs[bl->desc + k].type = bl->type;
         if (bl->immutable)
            set->descs[bl->desc + k].sampler = bl->immutable[k];
      }
   }
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_AllocateDescriptorSets(VkDevice _device,
                            const VkDescriptorSetAllocateInfo *info,
                            VkDescriptorSet *pSets)
{
   VK_FROM_HANDLE(sgxv_device, dev, _device);
   VK_FROM_HANDLE(sgxv_descriptor_pool, pool, info->descriptorPool);

   for (uint32_t i = 0; i < info->descriptorSetCount; i++) {
      VK_FROM_HANDLE(sgxv_descriptor_set_layout, layout, info->pSetLayouts[i]);
      struct sgxv_descriptor_set *set;

      set = vk_object_zalloc(&dev->vk, NULL,
                             sizeof(*set) +
                                layout->n_descs * sizeof(struct sgxv_descriptor),
                             VK_OBJECT_TYPE_DESCRIPTOR_SET);
      if (!set) {
         sgxv_FreeDescriptorSets(_device, info->descriptorPool, i, pSets);
         for (uint32_t k = 0; k < info->descriptorSetCount; k++)
            pSets[k] = VK_NULL_HANDLE;
         return vk_error(dev, VK_ERROR_OUT_OF_POOL_MEMORY);
      }
      set_init(set, layout);
      vk_descriptor_set_layout_ref(&layout->vk);
      list_addtail(&set->link, &pool->sets);
      pSets[i] = sgxv_descriptor_set_to_handle(set);
   }
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
sgxv_FreeDescriptorSets(VkDevice _device, VkDescriptorPool pool,
                        uint32_t count, const VkDescriptorSet *pSets)
{
   VK_FROM_HANDLE(sgxv_device, dev, _device);

   for (uint32_t i = 0; i < count; i++) {
      VK_FROM_HANDLE(sgxv_descriptor_set, set, pSets[i]);

      if (set)
         set_free(dev, set);
   }
   return VK_SUCCESS;
}

/* the descriptor of binding b's element k, past the binding into the next
 * ones as vkUpdateDescriptorSets runs over (NULL past the set) */
static struct sgxv_descriptor *
desc_at(struct sgxv_descriptor_set *set, uint32_t b, uint32_t k)
{
   const struct sgxv_descriptor_set_layout *l = set->layout;

   while (b < l->n_bindings && k >= l->bindings[b].count) {
      k -= l->bindings[b].count;
      b++;
   }
   return b < l->n_bindings ? &set->descs[l->bindings[b].desc + k] : NULL;
}

static void
write_one(struct sgxv_descriptor *d, const VkWriteDescriptorSet *w, uint32_t k,
          bool immutable)
{
   switch (w->descriptorType) {
   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC: {
      const VkDescriptorBufferInfo *bi = &w->pBufferInfo[k];
      VK_FROM_HANDLE(sgxv_buffer, buf, bi->buffer);

      if (!buf || !buf->mem) {
         d->va = d->range = 0;
         break;
      }
      d->va = buf->mem->bo.va + (uint32_t)(buf->offset + bi->offset);
      d->range = (uint32_t)vk_buffer_range(&buf->vk, bi->offset, bi->range);
      break;
   }
   case VK_DESCRIPTOR_TYPE_SAMPLER:
   case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
   case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
   case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
   case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT: {
      const VkDescriptorImageInfo *ii = &w->pImageInfo[k];

      if (w->descriptorType != VK_DESCRIPTOR_TYPE_SAMPLER)
         d->view = sgxv_image_view_from_handle(ii->imageView);
      if (has_sampler(w->descriptorType) && !immutable)
         d->sampler = sgxv_sampler_from_handle(ii->sampler);
      break;
   }
   case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
   case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
      d->texels = vk_buffer_view_from_handle(w->pTexelBufferView[k]);
      break;
   default:
      break;
   }
}

/* one write's descriptors into set */
static void
write_set(struct sgxv_descriptor_set *set, const VkWriteDescriptorSet *w)
{
   for (uint32_t k = 0; k < w->descriptorCount; k++) {
      struct sgxv_descriptor *d = desc_at(set, w->dstBinding, w->dstArrayElement + k);

      if (d)
         write_one(d, w, k, set->layout->bindings[w->dstBinding].immutable != NULL);
   }
}

/* a template's entries (VK_KHR_descriptor_update_template), each element as a write of one descriptor
 * whose info is at its place in data */
static void
write_template(struct sgxv_descriptor_set *set, const struct vk_descriptor_update_template *t,
               const void *data)
{
   for (uint32_t e = 0; e < t->entry_count; e++) {
      const struct vk_descriptor_template_entry *en = &t->entries[e];

      for (uint32_t k = 0; k < en->array_count; k++) {
         const void *info = (const uint8_t *)data + en->offset + k * en->stride;
         const VkWriteDescriptorSet w = {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstBinding = en->binding,
            .dstArrayElement = en->array_element + k,
            .descriptorCount = 1,
            .descriptorType = en->type,
            .pImageInfo = info,
            .pBufferInfo = info,
            .pTexelBufferView = info,
         };

         write_set(set, &w);
      }
   }
}

VKAPI_ATTR void VKAPI_CALL
sgxv_UpdateDescriptorSetWithTemplate(VkDevice _device, VkDescriptorSet descriptorSet,
                                     VkDescriptorUpdateTemplate descriptorUpdateTemplate,
                                     const void *pData)
{
   VK_FROM_HANDLE(sgxv_descriptor_set, set, descriptorSet);
   VK_FROM_HANDLE(vk_descriptor_update_template, t, descriptorUpdateTemplate);

   write_template(set, t, pData);
}

/* ---- push descriptors (VK_KHR_push_descriptor) ----
 *
 * A pushed set is the command buffer's own, in its kept memory. Draws read a set's descriptors when they
 * are recorded, so every push makes a new set, starting from the one pushed before at that index when
 * its layout is the same (what a push leaves out keeps its value), and the draws before keep theirs.
 */
static struct sgxv_descriptor_set *
push_set(struct sgxv_cmd_buffer *cmd, bool compute, VkPipelineLayout _layout, uint32_t s)
{
   VK_FROM_HANDLE(vk_pipeline_layout, pl, _layout);
   struct sgxv_bound_set *bound = &(compute ? cmd->compute_sets : cmd->sets)[s];
   struct sgxv_descriptor_set_layout *layout;
   struct sgxv_descriptor_set *set;

   if (s >= SGXV_SETS_MAX || s >= pl->set_count || !pl->set_layouts[s]) {
      sgxv_cmd_refuse(cmd, "a push descriptor set past the fourth");
      return NULL;
   }
   layout = container_of(pl->set_layouts[s], struct sgxv_descriptor_set_layout, vk);
   const size_t bytes = sizeof(*set) + layout->n_descs * sizeof(struct sgxv_descriptor);

   set = sgxv_cmd_keep(cmd, bytes);
   if (!set)
      return NULL;
   memset(set, 0, bytes);
   set_init(set, layout);
   if (bound->pushed && bound->set && bound->set->layout == layout)
      memcpy(set->descs, bound->set->descs, layout->n_descs * sizeof(struct sgxv_descriptor));
   bound->set = set;
   bound->pushed = true;
   memset(bound->dyn, 0, sizeof(bound->dyn));
   return set;
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdPushDescriptorSet2KHR(VkCommandBuffer commandBuffer, const VkPushDescriptorSetInfoKHR *info)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);

   for (unsigned compute = 0; compute < 2; compute++) {
      const VkShaderStageFlags stages = compute ? VK_SHADER_STAGE_COMPUTE_BIT : VK_SHADER_STAGE_ALL_GRAPHICS;
      struct sgxv_descriptor_set *set;

      if (!(info->stageFlags & stages) || !(set = push_set(cmd, compute, info->layout, info->set)))
         continue;
      for (uint32_t i = 0; i < info->descriptorWriteCount; i++)
         write_set(set, &info->pDescriptorWrites[i]);
   }
}

VKAPI_ATTR void VKAPI_CALL
sgxv_CmdPushDescriptorSetWithTemplate2KHR(VkCommandBuffer commandBuffer,
                                          const VkPushDescriptorSetWithTemplateInfoKHR *info)
{
   VK_FROM_HANDLE(sgxv_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(vk_descriptor_update_template, t, info->descriptorUpdateTemplate);
   struct sgxv_descriptor_set *set =
      push_set(cmd, t->bind_point == VK_PIPELINE_BIND_POINT_COMPUTE, info->layout, info->set);

   if (set)
      write_template(set, t, info->pData);
}

VKAPI_ATTR void VKAPI_CALL
sgxv_UpdateDescriptorSets(VkDevice _device, uint32_t writeCount,
                          const VkWriteDescriptorSet *writes,
                          uint32_t copyCount, const VkCopyDescriptorSet *copies)
{
   for (uint32_t i = 0; i < writeCount; i++)
      write_set(sgxv_descriptor_set_from_handle(writes[i].dstSet), &writes[i]);
   for (uint32_t i = 0; i < copyCount; i++) {
      const VkCopyDescriptorSet *c = &copies[i];
      VK_FROM_HANDLE(sgxv_descriptor_set, src, c->srcSet);
      VK_FROM_HANDLE(sgxv_descriptor_set, dst, c->dstSet);

      for (uint32_t k = 0; k < c->descriptorCount; k++) {
         struct sgxv_descriptor *s =
            desc_at(src, c->srcBinding, c->srcArrayElement + k);
         struct sgxv_descriptor *d =
            desc_at(dst, c->dstBinding, c->dstArrayElement + k);

         if (s && d) {
            const struct sgxv_sampler *immutable =
               dst->layout->bindings[c->dstBinding].immutable ? d->sampler : NULL;

            *d = *s;
            if (immutable)
               d->sampler = immutable;
         }
      }
   }
}
