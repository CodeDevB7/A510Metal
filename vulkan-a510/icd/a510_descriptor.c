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
   for (uint32_t i = 0u; i < count; ++i) {
      layout->bindings[i].binding = pCreateInfo->pBindings[i].binding;
      layout->bindings[i].type = pCreateInfo->pBindings[i].descriptorType;
      layout->bindings[i].count = pCreateInfo->pBindings[i].descriptorCount;
      layout->bindings[i].stages = pCreateInfo->pBindings[i].stageFlags;
   }
   /* Vulkan spec: pDynamicOffsets are ordered by ascending binding number. */
   for (uint32_t i = 1u; i < count; ++i) {
      struct a510_descriptor_binding key = layout->bindings[i];
      uint32_t j = i;
      while (j > 0u && layout->bindings[j - 1u].binding > key.binding) {
         layout->bindings[j] = layout->bindings[j - 1u];
         j--;
      }
      layout->bindings[j] = key;
   }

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
         if (b >= A510_MAX_BINDINGS_PER_SET)
            continue;
         VkDescriptorType dt = sl->bindings[i].type;
         if (dt == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
             dt == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) {
            if (pl->num_ssbos < A510_MAX_SSBOS)
               pl->ssbo_slot[s][b] = (int8_t)(pl->num_ssbos++);
         } else if (dt == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
                    dt == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) {
            if (pl->num_ubos < A510_MAX_UBOS)
               pl->ubo_slot[s][b] = (int8_t)(pl->num_ubos++);
         } else if (dt == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {
            if (pl->num_textures < A510_MAX_TEXTURES)
               pl->tex_slot[s][b] = (int8_t)(pl->num_textures++);
            if (pl->num_samplers < A510_MAX_SAMPLERS)
               pl->samp_slot[s][b] = (int8_t)(pl->num_samplers++);
         } else if (dt == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
                    dt == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT) {
            if (pl->num_textures < A510_MAX_TEXTURES)
               pl->tex_slot[s][b] = (int8_t)(pl->num_textures++);
         } else if (dt == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) {
            if (pl->num_images < A510_MAX_IMAGES)
               pl->image_slot[s][b] = (int8_t)(pl->num_images++);
         } else if (dt == VK_DESCRIPTOR_TYPE_SAMPLER) {
            if (pl->num_samplers < A510_MAX_SAMPLERS)
               pl->samp_slot[s][b] = (int8_t)(pl->num_samplers++);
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
      if (!set || w->dstBinding >= A510_MAX_BINDINGS_PER_SET)
         continue;
      if ((w->descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
           w->descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC ||
           w->descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
           w->descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC) &&
          w->pBufferInfo) {
         VK_FROM_HANDLE(a510_buffer, buf, w->pBufferInfo[0].buffer);
         if (!buf) {
            memset(&set->entries[w->dstBinding], 0, sizeof(set->entries[w->dstBinding]));
            set->entries[w->dstBinding].type = w->descriptorType;
            continue;
         }
         uint64_t off = w->pBufferInfo[0].offset;
         bool whole = (w->pBufferInfo[0].range == VK_WHOLE_SIZE);
         uint64_t rng = vk_buffer_range(&buf->vk, off, w->pBufferInfo[0].range);
         set->entries[w->dstBinding].type = w->descriptorType;
         set->entries[w->dstBinding].buffer = buf;
         set->entries[w->dstBinding].buf_offset = off;
         set->entries[w->dstBinding].iova = buf->iova + off;
         set->entries[w->dstBinding].range = rng;
         set->entries[w->dstBinding].whole_size = whole;
         set->entries[w->dstBinding].cpu_ptr =
            (buf->mem && buf->mem->mapped) ? ((uint8_t *)buf->mem->mapped + buf->mem_offset + off) : NULL;
      } else if ((w->descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER ||
                  w->descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ||
                  w->descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE ||
                  w->descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ||
                  w->descriptorType == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT) &&
                 w->pImageInfo) {
         VK_FROM_HANDLE(a510_image_view, iv, w->pImageInfo[0].imageView);
         VK_FROM_HANDLE(a510_sampler, samp, w->pImageInfo[0].sampler);
         set->entries[w->dstBinding].type = w->descriptorType;
         set->entries[w->dstBinding].image_view = iv;
         set->entries[w->dstBinding].sampler = samp;
      }
   }
   for (uint32_t i = 0u; i < descriptorCopyCount; ++i) {
      const VkCopyDescriptorSet *c = &pDescriptorCopies[i];
      VK_FROM_HANDLE(a510_descriptor_set, src, c->srcSet);
      VK_FROM_HANDLE(a510_descriptor_set, dst, c->dstSet);
      if (!src || !dst ||
          c->srcBinding >= A510_MAX_BINDINGS_PER_SET ||
          c->dstBinding >= A510_MAX_BINDINGS_PER_SET)
         continue;
      dst->entries[c->dstBinding] = src->entries[c->srcBinding];
   }
}
