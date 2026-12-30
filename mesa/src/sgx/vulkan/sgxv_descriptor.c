/*
 * Copyright © 2026 Andrew Haines
 * SPDX-License-Identifier: MIT
 */

/*
 * Samplers, descriptor set layouts, pools and sets. The SGX has no descriptor
 * hardware: a set is the driver's list of what each binding names, and a draw
 * reads it when it is recorded (sgxv_cmd.c). A uniform buffer becomes its
 * address among the program's values, a combined image sampler the texture
 * words of its texture unit. The programs number the buffers and the units of
 * every set together (sgxv_layout_bases), set by set in the layout's order.
 */

#include <string.h>

#include "pipe/p_defines.h"
#include "util/macros.h"
#include "vk_alloc.h"
#include "vk_descriptors.h"
#include "vk_util.h"

#include "sgxv_private.h"

/* ---- samplers ---- */

static uint8_t
pipe_wrap(VkSamplerAddressMode m, const char **unsupported)
{
   switch (m) {
   case VK_SAMPLER_ADDRESS_MODE_REPEAT:
      return PIPE_TEX_WRAP_REPEAT;
   case VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT:
      return PIPE_TEX_WRAP_MIRROR_REPEAT;
   case VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE:
      return PIPE_TEX_WRAP_CLAMP_TO_EDGE;
   default:
      /* (the texture words have no border color: sgx544_tex_words_raw) */
      *unsupported = "a border or a mirrored clamp";
      return PIPE_TEX_WRAP_CLAMP_TO_EDGE;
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
   s->wrap_s = pipe_wrap(ci->addressModeU, &s->unsupported);
   s->wrap_t = pipe_wrap(ci->addressModeV, &s->unsupported);
   s->min_linear = ci->minFilter == VK_FILTER_LINEAR ? PIPE_TEX_FILTER_LINEAR
                                                     : PIPE_TEX_FILTER_NEAREST;
   s->mag_linear = ci->magFilter == VK_FILTER_LINEAR ? PIPE_TEX_FILTER_LINEAR
                                                     : PIPE_TEX_FILTER_NEAREST;
   s->mip_filter = ci->mipmapMode == VK_SAMPLER_MIPMAP_MODE_LINEAR
                      ? PIPE_TEX_MIPFILTER_LINEAR
                      : PIPE_TEX_MIPFILTER_NEAREST;
   /* a sampler whose LOD can't leave level 0 samples level 0 alone */
   if (ci->maxLod <= 0.0f)
      s->mip_filter = PIPE_TEX_MIPFILTER_NONE;
   if (ci->compareEnable)
      s->unsupported = "a depth compare";
   if (ci->anisotropyEnable)
      s->unsupported = "anisotropic filtering";
   if (ci->unnormalizedCoordinates)
      s->unsupported = "unnormalized coordinates";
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

/* ---- set layouts ---- */

static bool
is_ubo(VkDescriptorType t)
{
   return t == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
          t == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
}

static bool
is_tex(VkDescriptorType t)
{
   return t == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
}

/* the descriptor types this driver runs */
static bool
type_ok(VkDescriptorType t)
{
   return is_ubo(t) || is_tex(t);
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

      if (b->descriptorCount && !type_ok(b->descriptorType))
         return vk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT,
                          "sgxv: descriptor type %d is not run yet",
                          b->descriptorType);
      if (b->binding >= SGXV_BINDING_NUMBER_MAX)
         return vk_errorf(dev, VK_ERROR_FEATURE_NOT_PRESENT,
                          "sgxv: binding %u is past the driver's %u",
                          b->binding, SGXV_BINDING_NUMBER_MAX);
      n_bindings = MAX2(n_bindings, b->binding + 1);
      if (b->pImmutableSamplers)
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
      bl->ubo = layout->n_ubos;
      bl->tex = layout->n_texs;
      bl->dyn = layout->n_dyn;
      layout->n_descs += b->descriptorCount;
      if (is_ubo(b->descriptorType))
         layout->n_ubos += b->descriptorCount;
      if (is_tex(b->descriptorType))
         layout->n_texs += b->descriptorCount;
      if (b->descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC)
         layout->n_dyn += b->descriptorCount;
      if (b->pImmutableSamplers) {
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
   uint32_t ubos = 0, texs = 0;
   bool ok = true;

   for (uint32_t i = 0; i < ci->bindingCount; i++) {
      const VkDescriptorSetLayoutBinding *b = &ci->pBindings[i];

      ok &= !b->descriptorCount || type_ok(b->descriptorType);
      if (is_ubo(b->descriptorType))
         ubos += b->descriptorCount;
      if (is_tex(b->descriptorType))
         texs += b->descriptorCount;
   }
   support->supported =
      ok && ubos <= SGXV_UBOS_MAX && texs <= SGXV_TEX_UNITS_MAX;
}

bool
sgxv_layout_bases(const struct vk_pipeline_layout *layout,
                  struct sgxv_layout_bases *b, const char **why)
{
   memset(b, 0, sizeof(*b));
   if (!layout)
      return true;
   if (layout->set_count > SGXV_SETS_MAX) {
      *why = "more descriptor sets than the driver binds";
      return false;
   }
   for (uint32_t s = 0; s < layout->set_count; s++) {
      const struct sgxv_descriptor_set_layout *l =
         layout->set_layouts[s]
            ? container_of(layout->set_layouts[s],
                           struct sgxv_descriptor_set_layout, vk)
            : NULL;

      b->ubo[s] = b->n_ubos;
      b->tex[s] = b->n_texs;
      b->dyn[s] = b->n_dyn;
      if (!l)
         continue;
      b->n_ubos += l->n_ubos;
      b->n_texs += l->n_texs;
      b->n_dyn += l->n_dyn;
   }
   if (b->n_ubos > SGXV_UBOS_MAX || b->n_texs > SGXV_TEX_UNITS_MAX ||
       b->n_dyn > SGXV_DYNAMIC_BUFFERS_MAX) {
      *why = "more uniform buffers or combined image samplers than a pipeline "
             "takes";
      return false;
   }
   return true;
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
      set->layout = layout;
      vk_descriptor_set_layout_ref(&layout->vk);
      set->descs = (struct sgxv_descriptor *)(set + 1);
      for (uint32_t b = 0; b < layout->n_bindings; b++) {
         const struct sgxv_binding_layout *bl = &layout->bindings[b];

         for (uint32_t k = 0; k < bl->count; k++) {
            set->descs[bl->desc + k].type = bl->type;
            if (bl->immutable)
               set->descs[bl->desc + k].sampler = bl->immutable[k];
         }
      }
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
   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC: {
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
   case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER: {
      const VkDescriptorImageInfo *ii = &w->pImageInfo[k];

      d->view = sgxv_image_view_from_handle(ii->imageView);
      if (!immutable)
         d->sampler = sgxv_sampler_from_handle(ii->sampler);
      break;
   }
   default:
      break;
   }
}

VKAPI_ATTR void VKAPI_CALL
sgxv_UpdateDescriptorSets(VkDevice _device, uint32_t writeCount,
                          const VkWriteDescriptorSet *writes,
                          uint32_t copyCount, const VkCopyDescriptorSet *copies)
{
   for (uint32_t i = 0; i < writeCount; i++) {
      const VkWriteDescriptorSet *w = &writes[i];
      VK_FROM_HANDLE(sgxv_descriptor_set, set, w->dstSet);

      for (uint32_t k = 0; k < w->descriptorCount; k++) {
         struct sgxv_descriptor *d =
            desc_at(set, w->dstBinding, w->dstArrayElement + k);

         if (d)
            write_one(d, w, k,
                      set->layout->bindings[w->dstBinding].immutable != NULL);
      }
   }
   for (uint32_t i = 0; i < copyCount; i++) {
      const VkCopyDescriptorSet *c = &copies[i];
      VK_FROM_HANDLE(sgxv_descriptor_set, src, c->srcSet);
      VK_FROM_HANDLE(sgxv_descriptor_set, dst, c->dstSet);

      for (uint32_t k = 0; k < c->descriptorCount; k++) {
         struct sgxv_descriptor *s =
            desc_at(src, c->srcBinding, c->srcArrayElement + k);
         struct sgxv_descriptor *d =
            desc_at(dst, c->dstBinding, c->dstArrayElement + k);

         if (s && d)
            *d = *s;
      }
   }
}
