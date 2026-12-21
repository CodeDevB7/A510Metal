/* SPDX-License-Identifier: MIT */
#include "a510_vk_private.h"

#include <string.h>

#include "vk_alloc.h"
#include "vk_util.h"

VKAPI_ATTR VkResult VKAPI_CALL
a510_CreateDescriptorSetLayout(VkDevice _device,
                               const VkDescriptorSetLayoutCreateInfo *pCreateInfo,
                               const VkAllocationCallbacks *pAllocator,
                               VkDescriptorSetLayout *pSetLayout)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   struct a510_descriptor_set_layout *layout =
      vk_object_zalloc(&dev->vk, pAllocator, sizeof(*layout),
                       VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT);
   if (!layout)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);

   uint32_t count = MIN2(pCreateInfo->bindingCount, A510_MAX_BINDINGS_PER_SET);
   layout->binding_count = count;
   for (uint32_t b = 0u; b < A510_MAX_BINDINGS_PER_SET; ++b)
      layout->binding_to_idx[b] = -1;

   /* Sort binding indices by ascending binding number (Vulkan dynamic offset order). */
   uint32_t order[A510_MAX_BINDINGS_PER_SET];
   for (uint32_t i = 0u; i < count; ++i)
      order[i] = i;
   for (uint32_t i = 1u; i < count; ++i) {
      uint32_t key = order[i];
      uint32_t j = i;
      while (j > 0u && pCreateInfo->pBindings[order[j - 1u]].binding > pCreateInfo->pBindings[key].binding) {
         order[j] = order[j - 1u];
         j--;
      }
      order[j] = key;
   }

   uint32_t entry_cursor = 0u;
   for (uint32_t i = 0u; i < count; ++i) {
      const VkDescriptorSetLayoutBinding *src = &pCreateInfo->pBindings[order[i]];
      uint32_t cnt = src->descriptorCount;
      uint32_t avail = (entry_cursor < A510_MAX_ENTRIES_PER_SET)
                          ? (A510_MAX_ENTRIES_PER_SET - entry_cursor) : 0u;
      uint32_t alloc_cnt = MIN2(cnt, avail);
      layout->bindings[i].binding = src->binding;
      layout->bindings[i].type = src->descriptorType;
      layout->bindings[i].count = alloc_cnt;
      layout->bindings[i].entry_offset = entry_cursor;
      layout->bindings[i].stages = src->stageFlags;
      layout->bindings[i].has_immutable_samplers = false;
      if (src->binding < A510_MAX_BINDINGS_PER_SET)
         layout->binding_to_idx[src->binding] = (int16_t)i;
      if (src->pImmutableSamplers &&
          (src->descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER ||
           src->descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)) {
         layout->bindings[i].has_immutable_samplers = true;
         for (uint32_t e = 0u; e < alloc_cnt; ++e) {
            VK_FROM_HANDLE(a510_sampler, samp, src->pImmutableSamplers[e]);
            layout->immutable_samplers[entry_cursor + e] = samp;
         }
      }
      entry_cursor += alloc_cnt;
   }
   layout->entry_count = entry_cursor;

   *pSetLayout = a510_descriptor_set_layout_to_handle(layout);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
a510_DestroyDescriptorSetLayout(VkDevice _device,
                                VkDescriptorSetLayout _layout,
                                const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   VK_FROM_HANDLE(a510_descriptor_set_layout, layout, _layout);
   if (!layout)
      return;
   vk_object_free(&dev->vk, pAllocator, layout);
}

VKAPI_ATTR void VKAPI_CALL
a510_GetDescriptorSetLayoutSupport(VkDevice _device,
                                   const VkDescriptorSetLayoutCreateInfo *pCreateInfo,
                                   VkDescriptorSetLayoutSupport *pSupport)
{
   (void)_device;
   (void)pCreateInfo;
   pSupport->supported = VK_TRUE;
   VkDescriptorSetVariableDescriptorCountLayoutSupport *var =
      vk_find_struct(pSupport->pNext, DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_LAYOUT_SUPPORT);
   if (var)
      var->maxVariableDescriptorCount = A510_MAX_BINDINGS_PER_SET;
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_CreatePipelineLayout(VkDevice _device,
                          const VkPipelineLayoutCreateInfo *pCreateInfo,
                          const VkAllocationCallbacks *pAllocator,
                          VkPipelineLayout *pPipelineLayout)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   struct a510_pipeline_layout *pl =
      vk_object_zalloc(&dev->vk, pAllocator, sizeof(*pl), VK_OBJECT_TYPE_PIPELINE_LAYOUT);
   if (!pl)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);

   memset(pl->ssbo_slot, -1, sizeof(pl->ssbo_slot));
   memset(pl->ubo_slot, -1, sizeof(pl->ubo_slot));
   memset(pl->tex_slot, -1, sizeof(pl->tex_slot));
   memset(pl->samp_slot, -1, sizeof(pl->samp_slot));
   memset(pl->image_slot, -1, sizeof(pl->image_slot));

   pl->set_count = MIN2(pCreateInfo->setLayoutCount, A510_MAX_SETS);
   for (uint32_t s = 0u; s < pl->set_count; ++s) {
      VK_FROM_HANDLE(a510_descriptor_set_layout, sl, pCreateInfo->pSetLayouts[s]);
      pl->sets[s] = sl;
      if (!sl)
         continue;
      for (uint32_t i = 0u; i < sl->binding_count; ++i) {
         uint32_t b = sl->bindings[i].binding;
         uint32_t cnt = MAX2(sl->bindings[i].count, 1u);
         if (b >= A510_MAX_BINDINGS_PER_SET)
            continue;
         VkDescriptorType dt = sl->bindings[i].type;
         if (dt == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
             dt == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) {
            if (pl->num_ssbos < A510_MAX_SSBOS) {
               pl->ssbo_slot[s][b] = (int8_t)pl->num_ssbos;
               pl->num_ssbos = MIN2(pl->num_ssbos + cnt, A510_MAX_SSBOS);
            }
         } else if (dt == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
                    dt == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
            if (pl->num_ubos < A510_MAX_UBOS) {
               pl->ubo_slot[s][b] = (int8_t)pl->num_ubos;
               pl->num_ubos = MIN2(pl->num_ubos + cnt, A510_MAX_UBOS);
            }
         } else if (dt == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {
            if (pl->num_textures < A510_MAX_TEXTURES) {
               pl->tex_slot[s][b] = (int8_t)pl->num_textures;
               pl->num_textures = MIN2(pl->num_textures + cnt, A510_MAX_TEXTURES);
            }
            if (pl->num_samplers < A510_MAX_SAMPLERS) {
               pl->samp_slot[s][b] = (int8_t)pl->num_samplers;
               pl->num_samplers = MIN2(pl->num_samplers + cnt, A510_MAX_SAMPLERS);
            }
         } else if (dt == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
                    dt == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT) {
            if (pl->num_textures < A510_MAX_TEXTURES) {
               pl->tex_slot[s][b] = (int8_t)pl->num_textures;
               pl->num_textures = MIN2(pl->num_textures + cnt, A510_MAX_TEXTURES);
            }
         } else if (dt == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) {
            if (pl->num_images < A510_MAX_IMAGES) {
               pl->image_slot[s][b] = (int8_t)pl->num_images;
               pl->num_images = MIN2(pl->num_images + cnt, A510_MAX_IMAGES);
            }
         } else if (dt == VK_DESCRIPTOR_TYPE_SAMPLER) {
            if (pl->num_samplers < A510_MAX_SAMPLERS) {
               pl->samp_slot[s][b] = (int8_t)pl->num_samplers;
               pl->num_samplers = MIN2(pl->num_samplers + cnt, A510_MAX_SAMPLERS);
            }
         }
      }
   }

   for (uint32_t i = 0u; i < pCreateInfo->pushConstantRangeCount; ++i) {
      uint32_t end = pCreateInfo->pPushConstantRanges[i].offset +
                     pCreateInfo->pPushConstantRanges[i].size;
      if (end > pl->push_const_size)
         pl->push_const_size = MIN2(end, A510_MAX_PUSH_CONST_BYTES);
   }

   *pPipelineLayout = a510_pipeline_layout_to_handle(pl);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
a510_DestroyPipelineLayout(VkDevice _device,
                           VkPipelineLayout _layout,
                           const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   VK_FROM_HANDLE(a510_pipeline_layout, pl, _layout);
   if (!pl)
      return;
   vk_object_free(&dev->vk, pAllocator, pl);
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_CreateDescriptorPool(VkDevice _device,
                          const VkDescriptorPoolCreateInfo *pCreateInfo,
                          const VkAllocationCallbacks *pAllocator,
                          VkDescriptorPool *pDescriptorPool)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   (void)pCreateInfo;
   struct a510_descriptor_pool *pool =
      vk_object_zalloc(&dev->vk, pAllocator, sizeof(*pool), VK_OBJECT_TYPE_DESCRIPTOR_POOL);
   if (!pool)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   list_inithead(&pool->sets);
   *pDescriptorPool = a510_descriptor_pool_to_handle(pool);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
a510_DestroyDescriptorPool(VkDevice _device,
                           VkDescriptorPool _pool,
                           const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   VK_FROM_HANDLE(a510_descriptor_pool, pool, _pool);
   if (!pool)
      return;
   vk_object_free(&dev->vk, pAllocator, pool);
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_ResetDescriptorPool(VkDevice _device, VkDescriptorPool _pool, VkDescriptorPoolResetFlags flags)
{
   (void)_device;
   (void)_pool;
   (void)flags;
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_AllocateDescriptorSets(VkDevice _device,
                            const VkDescriptorSetAllocateInfo *pAllocateInfo,
                            VkDescriptorSet *pDescriptorSets)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   for (uint32_t i = 0u; i < pAllocateInfo->descriptorSetCount; ++i) {
      VK_FROM_HANDLE(a510_descriptor_set_layout, layout, pAllocateInfo->pSetLayouts[i]);
      struct a510_descriptor_set *set =
         vk_object_zalloc(&dev->vk, NULL, sizeof(*set), VK_OBJECT_TYPE_DESCRIPTOR_SET);
      if (!set)
         return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
      set->layout = layout;
      /* Pre-populate immutable samplers (Metal constexpr samplers) from layout! */
      if (layout) {
         for (uint32_t b = 0u; b < layout->binding_count; ++b) {
            const struct a510_descriptor_binding *db = &layout->bindings[b];
            for (uint32_t e = 0u; e < db->count && db->entry_offset + e < A510_MAX_ENTRIES_PER_SET; ++e) {
               uint32_t idx = db->entry_offset + e;
               set->entries[idx].type = db->type;
               if (db->has_immutable_samplers)
                  set->entries[idx].sampler = layout->immutable_samplers[idx];
            }
         }
      }
      pDescriptorSets[i] = a510_descriptor_set_to_handle(set);
   }
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_FreeDescriptorSets(VkDevice _device,
                        VkDescriptorPool descriptorPool,
                        uint32_t descriptorSetCount,
                        const VkDescriptorSet *pDescriptorSets)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   (void)descriptorPool;
   for (uint32_t i = 0u; i < descriptorSetCount; ++i) {
      VK_FROM_HANDLE(a510_descriptor_set, set, pDescriptorSets[i]);
      if (set)
         vk_object_free(&dev->vk, NULL, set);
   }
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
a510_UpdateDescriptorSets(VkDevice _device,
                          uint32_t descriptorWriteCount,
                          const VkWriteDescriptorSet *pDescriptorWrites,
                          uint32_t descriptorCopyCount,
                          const VkCopyDescriptorSet *pDescriptorCopies)
{
   (void)_device;
   (void)descriptorCopyCount;
   (void)pDescriptorCopies;
   for (uint32_t i = 0u; i < descriptorWriteCount; ++i) {
      const VkWriteDescriptorSet *w = &pDescriptorWrites[i];
      VK_FROM_HANDLE(a510_descriptor_set, set, w->dstSet);
      if (!set || !set->layout)
         continue;
      const struct a510_descriptor_binding *db = a510_dsl_find_binding(set->layout, w->dstBinding);
      if (!db)
         continue;
      for (uint32_t e = 0u; e < w->descriptorCount; ++e) {
         uint32_t elem = w->dstArrayElement + e;
         if (elem >= db->count)
            break;
         uint32_t idx = db->entry_offset + elem;
         if (idx >= A510_MAX_ENTRIES_PER_SET)
            break;
         if ((w->descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
              w->descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC ||
              w->descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
              w->descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) &&
             w->pBufferInfo) {
            VK_FROM_HANDLE(a510_buffer, buf, w->pBufferInfo[e].buffer);
            if (!buf) {
               memset(&set->entries[idx], 0, sizeof(set->entries[idx]));
               set->entries[idx].type = w->descriptorType;
               continue;
            }
            uint64_t off = w->pBufferInfo[e].offset;
            bool whole = (w->pBufferInfo[e].range == VK_WHOLE_SIZE);
            uint64_t rng = vk_buffer_range(&buf->vk, off, w->pBufferInfo[e].range);
            set->entries[idx].type = w->descriptorType;
            set->entries[idx].buffer = buf;
            set->entries[idx].buf_offset = off;
            set->entries[idx].iova = buf->iova + off;
            set->entries[idx].range = rng;
            set->entries[idx].whole_size = whole;
            set->entries[idx].cpu_ptr =
               (buf->mem && buf->mem->mapped) ? ((uint8_t *)buf->mem->mapped + buf->mem_offset + off) : NULL;
         } else if ((w->descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER ||
                     w->descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ||
                     w->descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
                     w->descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ||
                     w->descriptorType == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT) &&
                    w->pImageInfo) {
            VK_FROM_HANDLE(a510_image_view, iv, w->pImageInfo[e].imageView);
            VK_FROM_HANDLE(a510_sampler, samp, w->pImageInfo[e].sampler);
            set->entries[idx].type = w->descriptorType;
            if (w->descriptorType != VK_DESCRIPTOR_TYPE_SAMPLER)
               set->entries[idx].image_view = iv;
            if (db->has_immutable_samplers) {
               set->entries[idx].sampler = set->layout->immutable_samplers[idx];
            } else if (w->descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER ||
                       w->descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {
               set->entries[idx].sampler = samp;
            }
         }
      }
   }
   for (uint32_t i = 0u; i < descriptorCopyCount; ++i) {
      const VkCopyDescriptorSet *c = &pDescriptorCopies[i];
      VK_FROM_HANDLE(a510_descriptor_set, src, c->srcSet);
      VK_FROM_HANDLE(a510_descriptor_set, dst, c->dstSet);
      if (!src || !dst || !src->layout || !dst->layout)
         continue;
      const struct a510_descriptor_binding *sdb = a510_dsl_find_binding(src->layout, c->srcBinding);
      const struct a510_descriptor_binding *ddb = a510_dsl_find_binding(dst->layout, c->dstBinding);
      if (!sdb || !ddb)
         continue;
      for (uint32_t e = 0u; e < c->descriptorCount; ++e) {
         uint32_t se = c->srcArrayElement + e;
         uint32_t de = c->dstArrayElement + e;
         if (se >= sdb->count || de >= ddb->count)
            break;
         uint32_t si = sdb->entry_offset + se;
         uint32_t di = ddb->entry_offset + de;
         if (si >= A510_MAX_ENTRIES_PER_SET || di >= A510_MAX_ENTRIES_PER_SET)
            break;
         dst->entries[di] = src->entries[si];
         if (ddb->has_immutable_samplers)
            dst->entries[di].sampler = dst->layout->immutable_samplers[di];
      }
   }
}
