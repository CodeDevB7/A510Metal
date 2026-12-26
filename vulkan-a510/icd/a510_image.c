/* SPDX-License-Identifier: MIT */
#include "a510_vk_private.h"

#include <math.h>
#include <string.h>

#include "util/half_float.h"
#include "vk_alloc.h"
#include "vk_util.h"

/* ---------- Format Mapping Table (Vulkan -> Adreno 510 RB / TEX / VFD / Depth) ---------- */

struct a510_format_info
a510_get_format_info(VkFormat format)
{
   struct a510_format_info fi = {
      .rb_fmt = RB5_R8G8B8A8_UNORM,
      .tex_fmt = TFMT5_8_8_8_8_UNORM,
      .vtx_fmt = VFMT5_8_8_8_8_UNORM,
      .depth_fmt = DEPTH5_NONE,
      .swap = WZYX,
      .cpp = 4u,
      .has_alpha = true,
   };

   switch (format) {
   /* 8-bit */
   case VK_FORMAT_R8_UNORM:
      fi.rb_fmt = RB5_R8_UNORM; fi.tex_fmt = TFMT5_8_UNORM; fi.vtx_fmt = VFMT5_8_UNORM;
      fi.cpp = 1u; fi.has_alpha = false; break;
   case VK_FORMAT_R8_SNORM:
      fi.rb_fmt = RB5_R8_SNORM; fi.tex_fmt = TFMT5_8_SNORM; fi.vtx_fmt = VFMT5_8_SNORM;
      fi.cpp = 1u; fi.has_alpha = false; break;
   case VK_FORMAT_R8_UINT:
      fi.rb_fmt = RB5_R8_UINT; fi.tex_fmt = TFMT5_8_UINT; fi.vtx_fmt = VFMT5_8_UINT;
      fi.cpp = 1u; fi.is_int = true; fi.is_uint = true; fi.has_alpha = false; break;
   case VK_FORMAT_R8_SINT:
      fi.rb_fmt = RB5_R8_SINT; fi.tex_fmt = TFMT5_8_SINT; fi.vtx_fmt = VFMT5_8_SINT;
      fi.cpp = 1u; fi.is_int = true; fi.is_sint = true; fi.has_alpha = false; break;

   /* 16-bit */
   case VK_FORMAT_R8G8_UNORM:
      fi.rb_fmt = RB5_R8G8_UNORM; fi.tex_fmt = TFMT5_8_8_UNORM; fi.vtx_fmt = VFMT5_8_8_UNORM;
      fi.cpp = 2u; fi.has_alpha = false; break;
   case VK_FORMAT_R8G8_SNORM:
      fi.rb_fmt = RB5_R8G8_SNORM; fi.tex_fmt = TFMT5_8_8_SNORM; fi.vtx_fmt = VFMT5_8_8_SNORM;
      fi.cpp = 2u; fi.has_alpha = false; break;
   case VK_FORMAT_R8G8_UINT:
      fi.rb_fmt = RB5_R8G8_UINT; fi.tex_fmt = TFMT5_8_8_UINT; fi.vtx_fmt = VFMT5_8_8_UINT;
      fi.cpp = 2u; fi.is_int = true; fi.is_uint = true; fi.has_alpha = false; break;
   case VK_FORMAT_R8G8_SINT:
      fi.rb_fmt = RB5_R8G8_SINT; fi.tex_fmt = TFMT5_8_8_SINT; fi.vtx_fmt = VFMT5_8_8_SINT;
      fi.cpp = 2u; fi.is_int = true; fi.is_sint = true; fi.has_alpha = false; break;
   case VK_FORMAT_R16_UNORM:
      fi.rb_fmt = RB5_R16_UNORM; fi.tex_fmt = TFMT5_16_UNORM; fi.vtx_fmt = VFMT5_16_UNORM;
      fi.cpp = 2u; fi.has_alpha = false; break;
   case VK_FORMAT_R16_SNORM:
      fi.rb_fmt = RB5_R16_SNORM; fi.tex_fmt = TFMT5_16_SNORM; fi.vtx_fmt = VFMT5_16_SNORM;
      fi.cpp = 2u; fi.has_alpha = false; break;
   case VK_FORMAT_R16_UINT:
      fi.rb_fmt = RB5_R16_UINT; fi.tex_fmt = TFMT5_16_UINT; fi.vtx_fmt = VFMT5_16_UINT;
      fi.cpp = 2u; fi.is_int = true; fi.is_uint = true; fi.has_alpha = false; break;
   case VK_FORMAT_R16_SINT:
      fi.rb_fmt = RB5_R16_SINT; fi.tex_fmt = TFMT5_16_SINT; fi.vtx_fmt = VFMT5_16_SINT;
      fi.cpp = 2u; fi.is_int = true; fi.is_sint = true; fi.has_alpha = false; break;
   case VK_FORMAT_R16_SFLOAT:
      fi.rb_fmt = RB5_R16_FLOAT; fi.tex_fmt = TFMT5_16_FLOAT; fi.vtx_fmt = VFMT5_16_FLOAT;
      fi.cpp = 2u; fi.has_alpha = false; break;
   case VK_FORMAT_R5G6B5_UNORM_PACK16:
      fi.rb_fmt = RB5_R5G6B5_UNORM; fi.tex_fmt = TFMT5_5_6_5_UNORM; fi.vtx_fmt = VFMT5_NONE;
      fi.swap = WXYZ; fi.cpp = 2u; fi.has_alpha = false; break;
   case VK_FORMAT_B5G6R5_UNORM_PACK16:
      fi.rb_fmt = RB5_R5G6B5_UNORM; fi.tex_fmt = TFMT5_5_6_5_UNORM; fi.vtx_fmt = VFMT5_NONE;
      fi.swap = WZYX; fi.cpp = 2u; fi.has_alpha = false; break;

   /* 32-bit RGBA/BGRA */
   case VK_FORMAT_R8G8B8A8_UNORM:
      break;
   case VK_FORMAT_R8G8B8A8_SRGB:
      fi.srgb = true; break;
   case VK_FORMAT_R8G8B8A8_SNORM:
      fi.rb_fmt = RB5_R8G8B8A8_SNORM; fi.tex_fmt = TFMT5_8_8_8_8_SNORM; fi.vtx_fmt = VFMT5_8_8_8_8_SNORM;
      break;
   case VK_FORMAT_R8G8B8A8_UINT:
      fi.rb_fmt = RB5_R8G8B8A8_UINT; fi.tex_fmt = TFMT5_8_8_8_8_UINT; fi.vtx_fmt = VFMT5_8_8_8_8_UINT;
      fi.is_int = true; fi.is_uint = true; break;
   case VK_FORMAT_R8G8B8A8_SINT:
      fi.rb_fmt = RB5_R8G8B8A8_SINT; fi.tex_fmt = TFMT5_8_8_8_8_SINT; fi.vtx_fmt = VFMT5_8_8_8_8_SINT;
      fi.is_int = true; fi.is_sint = true; break;
   case VK_FORMAT_B8G8R8A8_UNORM:
      fi.swap = WXYZ; break;
   case VK_FORMAT_B8G8R8A8_SRGB:
      fi.swap = WXYZ; fi.srgb = true; break;
   case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
      fi.rb_fmt = RB5_R10G10B10A2_UNORM; fi.tex_fmt = TFMT5_10_10_10_2_UNORM;
      fi.vtx_fmt = VFMT5_10_10_10_2_UNORM; break;
   case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
      fi.rb_fmt = RB5_R10G10B10A2_UNORM; fi.tex_fmt = TFMT5_10_10_10_2_UNORM;
      fi.vtx_fmt = VFMT5_10_10_10_2_UNORM; fi.swap = WXYZ; break;
   case VK_FORMAT_R16G16_UNORM:
      fi.rb_fmt = RB5_R16G16_UNORM; fi.tex_fmt = TFMT5_16_16_UNORM; fi.vtx_fmt = VFMT5_16_16_UNORM;
      fi.has_alpha = false; break;
   case VK_FORMAT_R16G16_SNORM:
      fi.rb_fmt = RB5_R16G16_SNORM; fi.tex_fmt = TFMT5_16_16_SNORM; fi.vtx_fmt = VFMT5_16_16_SNORM;
      fi.has_alpha = false; break;
   case VK_FORMAT_R16G16_SFLOAT:
      fi.rb_fmt = RB5_R16G16_FLOAT; fi.tex_fmt = TFMT5_16_16_FLOAT; fi.vtx_fmt = VFMT5_16_16_FLOAT;
      fi.has_alpha = false; break;
   case VK_FORMAT_R32_UINT:
      fi.rb_fmt = RB5_R32_UINT; fi.tex_fmt = TFMT5_32_UINT; fi.vtx_fmt = VFMT5_32_UINT;
      fi.is_int = true; fi.is_uint = true; fi.has_alpha = false; break;
   case VK_FORMAT_R32_SINT:
      fi.rb_fmt = RB5_R32_SINT; fi.tex_fmt = TFMT5_32_SINT; fi.vtx_fmt = VFMT5_32_SINT;
      fi.is_int = true; fi.is_sint = true; fi.has_alpha = false; break;
   case VK_FORMAT_R32_SFLOAT:
      fi.rb_fmt = RB5_R32_FLOAT; fi.tex_fmt = TFMT5_32_FLOAT; fi.vtx_fmt = VFMT5_32_FLOAT;
      fi.has_alpha = false; break;

   /* 64-bit */
   case VK_FORMAT_R16G16B16A16_UNORM:
      fi.rb_fmt = RB5_R16G16B16A16_UNORM; fi.tex_fmt = TFMT5_16_16_16_16_UNORM;
      fi.vtx_fmt = VFMT5_16_16_16_16_UNORM; fi.cpp = 8u; break;
   case VK_FORMAT_R16G16B16A16_SFLOAT:
      fi.rb_fmt = RB5_R16G16B16A16_FLOAT; fi.tex_fmt = TFMT5_16_16_16_16_FLOAT;
      fi.vtx_fmt = VFMT5_16_16_16_16_FLOAT; fi.cpp = 8u; break;
   case VK_FORMAT_R16G16B16A16_UINT:
      fi.rb_fmt = RB5_R16G16B16A16_UINT; fi.tex_fmt = TFMT5_16_16_16_16_UINT;
      fi.vtx_fmt = VFMT5_16_16_16_16_UINT; fi.cpp = 8u; fi.is_int = true; fi.is_uint = true; break;
   case VK_FORMAT_R16G16B16A16_SINT:
      fi.rb_fmt = RB5_R16G16B16A16_SINT; fi.tex_fmt = TFMT5_16_16_16_16_SINT;
      fi.vtx_fmt = VFMT5_16_16_16_16_SINT; fi.cpp = 8u; fi.is_int = true; fi.is_sint = true; break;
   case VK_FORMAT_R32G32_SFLOAT:
      fi.rb_fmt = RB5_R32G32_FLOAT; fi.tex_fmt = TFMT5_32_32_FLOAT; fi.vtx_fmt = VFMT5_32_32_FLOAT;
      fi.cpp = 8u; fi.has_alpha = false; break;
   case VK_FORMAT_R32G32_UINT:
      fi.rb_fmt = RB5_R32G32_UINT; fi.tex_fmt = TFMT5_32_32_UINT; fi.vtx_fmt = VFMT5_32_32_UINT;
      fi.cpp = 8u; fi.is_int = true; fi.is_uint = true; fi.has_alpha = false; break;
   case VK_FORMAT_R32G32_SINT:
      fi.rb_fmt = RB5_R32G32_SINT; fi.tex_fmt = TFMT5_32_32_SINT; fi.vtx_fmt = VFMT5_32_32_SINT;
      fi.cpp = 8u; fi.is_int = true; fi.is_sint = true; fi.has_alpha = false; break;

   /* 96-bit (vertex attributes) */
   case VK_FORMAT_R32G32B32_SFLOAT:
      fi.rb_fmt = RB5_NONE; fi.tex_fmt = TFMT5_NONE; fi.vtx_fmt = VFMT5_32_32_32_FLOAT;
      fi.cpp = 12u; fi.has_alpha = false; break;
   case VK_FORMAT_R32G32B32_UINT:
      fi.rb_fmt = RB5_NONE; fi.tex_fmt = TFMT5_NONE; fi.vtx_fmt = VFMT5_32_32_32_UINT;
      fi.cpp = 12u; fi.is_int = true; fi.is_uint = true; fi.has_alpha = false; break;
   case VK_FORMAT_R32G32B32_SINT:
      fi.rb_fmt = RB5_NONE; fi.tex_fmt = TFMT5_NONE; fi.vtx_fmt = VFMT5_32_32_32_SINT;
      fi.cpp = 12u; fi.is_int = true; fi.is_sint = true; fi.has_alpha = false; break;

   /* 128-bit */
   case VK_FORMAT_R32G32B32A32_SFLOAT:
      fi.rb_fmt = RB5_R32G32B32A32_FLOAT; fi.tex_fmt = TFMT5_32_32_32_32_FLOAT;
      fi.vtx_fmt = VFMT5_32_32_32_32_FLOAT; fi.cpp = 16u; break;
   case VK_FORMAT_R32G32B32A32_UINT:
      fi.rb_fmt = RB5_R32G32B32A32_UINT; fi.tex_fmt = TFMT5_32_32_32_32_UINT;
      fi.vtx_fmt = VFMT5_32_32_32_32_UINT; fi.cpp = 16u; fi.is_int = true; fi.is_uint = true; break;
   case VK_FORMAT_R32G32B32A32_SINT:
      fi.rb_fmt = RB5_R32G32B32A32_SINT; fi.tex_fmt = TFMT5_32_32_32_32_SINT;
      fi.vtx_fmt = VFMT5_32_32_32_32_SINT; fi.cpp = 16u; fi.is_int = true; fi.is_sint = true; break;

   /* Depth / Stencil */
   case VK_FORMAT_D16_UNORM:
      fi.rb_fmt = RB5_R16_UNORM; fi.tex_fmt = TFMT5_16_UNORM; fi.vtx_fmt = VFMT5_NONE;
      fi.depth_fmt = DEPTH5_16; fi.cpp = 2u; fi.is_depth = true; fi.has_alpha = false; break;
   case VK_FORMAT_D32_SFLOAT:
      fi.rb_fmt = RB5_R32_FLOAT; fi.tex_fmt = TFMT5_32_FLOAT; fi.vtx_fmt = VFMT5_NONE;
      fi.depth_fmt = DEPTH5_32; fi.cpp = 4u; fi.is_depth = true; fi.has_alpha = false; break;
   case VK_FORMAT_X8_D24_UNORM_PACK32:
      fi.rb_fmt = RB5_R8G8B8A8_UNORM; fi.tex_fmt = TFMT5_X8Z24_UNORM; fi.vtx_fmt = VFMT5_NONE;
      fi.depth_fmt = DEPTH5_24_8; fi.cpp = 4u; fi.is_depth = true; fi.has_alpha = false; break;
   case VK_FORMAT_D24_UNORM_S8_UINT:
      fi.rb_fmt = RB5_R8G8B8A8_UNORM; fi.tex_fmt = TFMT5_X8Z24_UNORM; fi.vtx_fmt = VFMT5_NONE;
      fi.depth_fmt = DEPTH5_24_8; fi.cpp = 4u; fi.is_depth = true; fi.is_stencil = true; fi.has_alpha = false; break;
   case VK_FORMAT_S8_UINT:
      fi.rb_fmt = RB5_R8_UNORM; fi.tex_fmt = TFMT5_8_UINT; fi.vtx_fmt = VFMT5_NONE;
      fi.depth_fmt = DEPTH5_NONE; fi.cpp = 1u; fi.is_stencil = true; fi.has_alpha = false; break;

   default:
      break;
   }
   return fi;
}

/* ---------- Shared Low-Level PM4 Helpers ---------- */

void
a510_emit_uche_invalidate(A510IbWriter *ib)
{
   a510_ib_pkt4(ib, REG_A5XX_UCHE_CACHE_INVALIDATE_MIN, 5u);
   a510_ib_push(ib, 0u);
   a510_ib_push(ib, 0u);
   a510_ib_push(ib, 0u);
   a510_ib_push(ib, 0u);
   a510_ib_push(ib, 0x12u);
}

void
a510_emit_event_write(struct a510_cmd_buffer *cmd, enum vgt_event_type evt, bool timestamp)
{
   a510_ib_pkt7(&cmd->ib, CP_EVENT_WRITE, timestamp ? 4u : 1u);
   a510_ib_push(&cmd->ib, CP_EVENT_WRITE_0_EVENT(evt));
   if (timestamp) {
      a510_ib_addr(&cmd->ib, cmd->device->event_bo.iova);
      a510_ib_push(&cmd->ib, 0u);
   }
}

void
a510_emit_mem_fill(A510IbWriter *ib, uint64_t iova, uint64_t bytes, uint32_t pattern)
{
   uint64_t dwords = bytes / 4u;
   uint64_t addr = iova;
   while (dwords > 0u) {
      uint32_t chunk = (uint32_t)MIN2(dwords, 512u);
      a510_ib_pkt7(ib, A510_CP_MEM_WRITE, 2u + chunk);
      a510_ib_addr(ib, addr);
      for (uint32_t i = 0u; i < chunk; ++i)
         a510_ib_push(ib, pattern);
      addr += (uint64_t)chunk * 4u;
      dwords -= chunk;
   }
}

/* ---------- Image Creation, Layout, & Memory Binding ---------- */

VKAPI_ATTR VkResult VKAPI_CALL
a510_CreateImage(VkDevice _device,
                 const VkImageCreateInfo *pCreateInfo,
                 const VkAllocationCallbacks *pAllocator,
                 VkImage *pImage)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   struct a510_image *img =
      vk_object_zalloc(&dev->vk, pAllocator, sizeof(*img), VK_OBJECT_TYPE_IMAGE);
   if (!img)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);

   img->type = pCreateInfo->imageType;
   img->format = pCreateInfo->format;
   img->extent = pCreateInfo->extent;
   if (img->extent.width == 0u) img->extent.width = 1u;
   if (img->extent.height == 0u) img->extent.height = 1u;
   if (img->extent.depth == 0u) img->extent.depth = 1u;
   img->mip_levels = CLAMP(pCreateInfo->mipLevels, 1u, A510_MAX_MIPS);
   img->array_layers = MAX2(pCreateInfo->arrayLayers, 1u);
   img->samples = pCreateInfo->samples ? pCreateInfo->samples : VK_SAMPLE_COUNT_1_BIT;
   img->tiling = pCreateInfo->tiling;
   img->usage = pCreateInfo->usage;
   img->fmt = a510_get_format_info(img->format);

   /* Support VK_EXT_image_drm_format_modifier (DRM_FORMAT_MOD_LINEAR = 0) so metal2vulkan
    * can bind IOSurfaces with explicit padded bytesPerRow directly in-place without shadows! */
   uint32_t explicit_pitch = 0u;
   uint32_t explicit_array_pitch = 0u;
   if (pCreateInfo->tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT) {
      const VkImageDrmFormatModifierExplicitCreateInfoEXT *drm_exp =
         vk_find_struct_const(pCreateInfo->pNext, IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT);
      const VkImageDrmFormatModifierListCreateInfoEXT *drm_list =
         vk_find_struct_const(pCreateInfo->pNext, IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT);
      if (drm_exp) {
         if (drm_exp->drmFormatModifier != 0ull || drm_exp->drmFormatModifierPlaneCount != 1u ||
             !drm_exp->pPlaneLayouts) {
            vk_object_free(&dev->vk, pAllocator, img);
            return vk_error(dev, VK_ERROR_INVALID_DRM_FORMAT_MODIFIER_PLANE_LAYOUT_EXT);
         }
         const VkSubresourceLayout *pl = &drm_exp->pPlaneLayouts[0];
         uint32_t min_pitch = img->extent.width * (uint32_t)img->fmt.cpp;
         if (pl->offset != 0ull || pl->rowPitch < min_pitch || (pl->rowPitch & 63ull) != 0ull) {
            vk_object_free(&dev->vk, pAllocator, img);
            return vk_error(dev, VK_ERROR_INVALID_DRM_FORMAT_MODIFIER_PLANE_LAYOUT_EXT);
         }
         explicit_pitch = (uint32_t)pl->rowPitch;
         if (img->array_layers > 1u) {
            uint64_t min_slice = (uint64_t)explicit_pitch * img->extent.height * img->extent.depth;
            if (pl->arrayPitch < min_slice || (pl->arrayPitch & 4095ull) != 0ull) {
               vk_object_free(&dev->vk, pAllocator, img);
               return vk_error(dev, VK_ERROR_INVALID_DRM_FORMAT_MODIFIER_PLANE_LAYOUT_EXT);
            }
            explicit_array_pitch = (uint32_t)pl->arrayPitch;
         }
      } else if (drm_list) {
         bool has_linear = false;
         for (uint32_t i = 0u; i < drm_list->drmFormatModifierCount; ++i) {
            if (drm_list->pDrmFormatModifiers[i] == 0ull) {
               has_linear = true;
               break;
            }
         }
         if (!has_linear) {
            vk_object_free(&dev->vk, pAllocator, img);
            return vk_error(dev, VK_ERROR_INVALID_DRM_FORMAT_MODIFIER_PLANE_LAYOUT_EXT);
         }
      }
   }

   /* Compute linear 64-byte row-aligned mip chain (compatible with Adreno 510 RB, TP, BLIT2D, IOSurface). */
   uint32_t off = 0u;
   for (uint32_t lvl = 0u; lvl < img->mip_levels; ++lvl) {
      uint32_t w = MAX2(img->extent.width >> lvl, 1u);
      uint32_t h = MAX2(img->extent.height >> lvl, 1u);
      uint32_t d = MAX2(img->extent.depth >> lvl, 1u);
      uint32_t pitch = (lvl == 0u && explicit_pitch != 0u)
                          ? explicit_pitch
                          : align(w * (uint32_t)img->fmt.cpp, 64u);
      uint32_t sz = align(pitch * h * d, 64u);
      img->mips[lvl].offset = off;
      img->mips[lvl].pitch = pitch;
      img->mips[lvl].size = sz;
      img->mips[lvl].width = w;
      img->mips[lvl].height = h;
      off += sz;
   }
   if (explicit_array_pitch != 0u) {
      img->layer_stride = explicit_array_pitch;
      img->total_size = (uint64_t)img->layer_stride * (uint64_t)img->array_layers;
   } else if (img->array_layers > 1u) {
      img->layer_stride = align(off, 4096u);
      img->total_size = (uint64_t)img->layer_stride * (uint64_t)img->array_layers;
   } else {
      img->layer_stride = align(off, 64u);
      img->total_size = (uint64_t)img->layer_stride;
   }

   *pImage = a510_image_to_handle(img);
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_GetImageDrmFormatModifierPropertiesEXT(VkDevice _device,
                                            VkImage _image,
                                            VkImageDrmFormatModifierPropertiesEXT *pProperties)
{
   (void)_device;
   (void)_image;
   pProperties->drmFormatModifier = 0ull; /* DRM_FORMAT_MOD_LINEAR */
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
a510_DestroyImage(VkDevice _device, VkImage _image, const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   VK_FROM_HANDLE(a510_image, img, _image);
   if (!img)
      return;
   vk_object_free(&dev->vk, pAllocator, img);
}

VKAPI_ATTR void VKAPI_CALL
a510_GetImageMemoryRequirements2(VkDevice _device,
                                 const VkImageMemoryRequirementsInfo2 *pInfo,
                                 VkMemoryRequirements2 *pMemoryRequirements)
{
   (void)_device;
   VK_FROM_HANDLE(a510_image, img, pInfo->image);
   pMemoryRequirements->memoryRequirements = (VkMemoryRequirements){
      .size = img->total_size ? img->total_size : 64ull,
      .alignment = 64ull,
      .memoryTypeBits = 1u,
   };
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_BindImageMemory2(VkDevice _device,
                      uint32_t bindInfoCount,
                      const VkBindImageMemoryInfo *pBindInfos)
{
   (void)_device;
   for (uint32_t i = 0u; i < bindInfoCount; ++i) {
      VK_FROM_HANDLE(a510_image, img, pBindInfos[i].image);
      VK_FROM_HANDLE(a510_device_memory, mem, pBindInfos[i].memory);
      img->mem = mem;
      img->mem_offset = pBindInfos[i].memoryOffset;
      img->iova = mem->bo.iova + img->mem_offset;
   }
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
a510_GetImageSubresourceLayout(VkDevice _device,
                               VkImage _image,
                               const VkImageSubresource *pSubresource,
                               VkSubresourceLayout *pLayout)
{
   (void)_device;
   VK_FROM_HANDLE(a510_image, img, _image);
   uint32_t lvl = MIN2(pSubresource->mipLevel, img->mip_levels - 1u);
   uint32_t layer = MIN2(pSubresource->arrayLayer, img->array_layers - 1u);
   pLayout->offset = (uint64_t)layer * img->layer_stride + img->mips[lvl].offset;
   pLayout->size = img->mips[lvl].size;
   pLayout->rowPitch = img->mips[lvl].pitch;
   pLayout->arrayPitch = img->layer_stride;
   pLayout->depthPitch = (uint64_t)img->mips[lvl].pitch * img->mips[lvl].height;
}

/* ---------- Image View (A5XX_TEX_CONST_0..11) ---------- */

static enum a5xx_tex_swiz
a510_swiz_comp(VkComponentSwizzle sw, enum a5xx_tex_swiz identity, bool bgra)
{
   if (sw == VK_COMPONENT_SWIZZLE_IDENTITY) {
      if (bgra) {
         if (identity == A5XX_TEX_X) return A5XX_TEX_Z;
         if (identity == A5XX_TEX_Z) return A5XX_TEX_X;
      }
      return identity;
   }
   switch (sw) {
   case VK_COMPONENT_SWIZZLE_ZERO: return A5XX_TEX_ZERO;
   case VK_COMPONENT_SWIZZLE_ONE:  return A5XX_TEX_ONE;
   case VK_COMPONENT_SWIZZLE_R:    return bgra ? A5XX_TEX_Z : A5XX_TEX_X;
   case VK_COMPONENT_SWIZZLE_G:    return A5XX_TEX_Y;
   case VK_COMPONENT_SWIZZLE_B:    return bgra ? A5XX_TEX_X : A5XX_TEX_Z;
   case VK_COMPONENT_SWIZZLE_A:    return A5XX_TEX_W;
   default:                        return identity;
   }
}

static enum a5xx_tex_type
a510_tex_type(VkImageViewType t)
{
   switch (t) {
   case VK_IMAGE_VIEW_TYPE_1D:
   case VK_IMAGE_VIEW_TYPE_1D_ARRAY:
      return A5XX_TEX_1D;
   case VK_IMAGE_VIEW_TYPE_3D:
      return A5XX_TEX_3D;
   case VK_IMAGE_VIEW_TYPE_CUBE:
   case VK_IMAGE_VIEW_TYPE_CUBE_ARRAY:
      return A5XX_TEX_2D; /* cube sampled as 2D array on simple path */
   default:
      return A5XX_TEX_2D;
   }
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_CreateImageView(VkDevice _device,
                     const VkImageViewCreateInfo *pCreateInfo,
                     const VkAllocationCallbacks *pAllocator,
                     VkImageView *pView)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   VK_FROM_HANDLE(a510_image, img, pCreateInfo->image);

   struct a510_image_view *iv =
      vk_object_zalloc(&dev->vk, pAllocator, sizeof(*iv), VK_OBJECT_TYPE_IMAGE_VIEW);
   if (!iv)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);

   iv->image = img;
   iv->view_type = pCreateInfo->viewType;
   iv->format = pCreateInfo->format ? pCreateInfo->format : img->format;
   iv->fmt = a510_get_format_info(iv->format);
   iv->range = pCreateInfo->subresourceRange;

   uint32_t base_mip = MIN2(iv->range.baseMipLevel, img->mip_levels - 1u);
   uint32_t mip_cnt = (iv->range.levelCount == VK_REMAINING_MIP_LEVELS)
                         ? (img->mip_levels - base_mip)
                         : MIN2(iv->range.levelCount, img->mip_levels - base_mip);
   if (mip_cnt == 0u) mip_cnt = 1u;

   uint32_t base_layer = MIN2(iv->range.baseArrayLayer, img->array_layers - 1u);
   uint32_t layer_cnt = (iv->range.layerCount == VK_REMAINING_ARRAY_LAYERS)
                           ? (img->array_layers - base_layer)
                           : MIN2(iv->range.layerCount, img->array_layers - base_layer);
   if (layer_cnt == 0u) layer_cnt = 1u;

   iv->base_width = img->mips[base_mip].width;
   iv->base_height = img->mips[base_mip].height;
   iv->pitch = img->mips[base_mip].pitch;
   iv->layer_stride = img->layer_stride;
   iv->offset = (uint64_t)base_layer * img->layer_stride + img->mips[base_mip].offset;

   bool bgra = (iv->fmt.swap == WXYZ);
   const VkComponentMapping *c = &pCreateInfo->components;
   enum a5xx_tex_swiz sx = a510_swiz_comp(c->r, A5XX_TEX_X, bgra);
   enum a5xx_tex_swiz sy = a510_swiz_comp(c->g, A5XX_TEX_Y, bgra);
   enum a5xx_tex_swiz sz = a510_swiz_comp(c->b, A5XX_TEX_Z, bgra);
   enum a5xx_tex_swiz sw = a510_swiz_comp(c->a, A5XX_TEX_W, bgra);

   iv->texconst[0] =
      A5XX_TEX_CONST_0_TILE_MODE(TILE5_LINEAR) |
      A5XX_TEX_CONST_0_FMT(iv->fmt.tex_fmt) |
      A5XX_TEX_CONST_0_SAMPLES(MSAA_ONE) |
      A5XX_TEX_CONST_0_SWIZ_X(sx) |
      A5XX_TEX_CONST_0_SWIZ_Y(sy) |
      A5XX_TEX_CONST_0_SWIZ_Z(sz) |
      A5XX_TEX_CONST_0_SWIZ_W(sw) |
      A5XX_TEX_CONST_0_MIPLVLS(mip_cnt - 1u) |
      COND(iv->fmt.srgb, A5XX_TEX_CONST_0_SRGB);

   iv->texconst[1] =
      A5XX_TEX_CONST_1_WIDTH(iv->base_width) |
      A5XX_TEX_CONST_1_HEIGHT(iv->base_height);

   iv->texconst[2] =
      A5XX_TEX_CONST_2_PITCHALIGN(0u) | /* 2^(0+6) = 64 bytes */
      A5XX_TEX_CONST_2_PITCH(iv->pitch) |
      A5XX_TEX_CONST_2_TYPE(a510_tex_type(iv->view_type));

   iv->texconst[3] = A5XX_TEX_CONST_3_ARRAY_PITCH(align(iv->layer_stride, 4096u));
   /* texconst[4..5] filled with live image->iova + iv->offset at draw time */
   iv->texconst[5] = A5XX_TEX_CONST_5_DEPTH(
      (iv->view_type == VK_IMAGE_VIEW_TYPE_3D)
         ? MAX2(img->extent.depth >> base_mip, 1u)
         : layer_cnt);

   *pView = a510_image_view_to_handle(iv);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
a510_DestroyImageView(VkDevice _device, VkImageView _view, const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   VK_FROM_HANDLE(a510_image_view, iv, _view);
   if (!iv)
      return;
   vk_object_free(&dev->vk, pAllocator, iv);
}

/* ---------- Sampler (A5XX_TEX_SAMP_0..3) ---------- */

static enum a5xx_tex_clamp
a510_wrap(VkSamplerAddressMode m, bool *needs_border)
{
   switch (m) {
   case VK_SAMPLER_ADDRESS_MODE_REPEAT:               return A5XX_TEX_REPEAT;
   case VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT:      return A5XX_TEX_MIRROR_REPEAT;
   case VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE:        return A5XX_TEX_CLAMP_TO_EDGE;
   case VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER:
      *needs_border = true;
      return A5XX_TEX_CLAMP_TO_BORDER;
   case VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE: return A5XX_TEX_MIRROR_CLAMP;
   default:                                           return A5XX_TEX_CLAMP_TO_EDGE;
   }
}

static enum a5xx_tex_filter
a510_filter(VkFilter f)
{
   return (f == VK_FILTER_LINEAR) ? A5XX_TEX_LINEAR : A5XX_TEX_NEAREST;
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_CreateSampler(VkDevice _device,
                   const VkSamplerCreateInfo *pCreateInfo,
                   const VkAllocationCallbacks *pAllocator,
                   VkSampler *pSampler)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   struct a510_sampler *s =
      vk_object_zalloc(&dev->vk, pAllocator, sizeof(*s), VK_OBJECT_TYPE_SAMPLER);
   if (!s)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);

   bool miplinear = (pCreateInfo->mipmapMode == VK_SAMPLER_MIPMAP_MODE_LINEAR);
   s->texsamp[0] =
      COND(miplinear, A5XX_TEX_SAMP_0_MIPFILTER_LINEAR_NEAR) |
      A5XX_TEX_SAMP_0_XY_MAG(a510_filter(pCreateInfo->magFilter)) |
      A5XX_TEX_SAMP_0_XY_MIN(a510_filter(pCreateInfo->minFilter)) |
      A5XX_TEX_SAMP_0_WRAP_S(a510_wrap(pCreateInfo->addressModeU, &s->needs_border)) |
      A5XX_TEX_SAMP_0_WRAP_T(a510_wrap(pCreateInfo->addressModeV, &s->needs_border)) |
      A5XX_TEX_SAMP_0_WRAP_R(a510_wrap(pCreateInfo->addressModeW, &s->needs_border)) |
      A5XX_TEX_SAMP_0_LOD_BIAS(CLAMP(pCreateInfo->mipLodBias, -16.0f, 15.99f));

   float min_lod = CLAMP(pCreateInfo->minLod, 0.0f, 14.0f);
   float max_lod = CLAMP(pCreateInfo->maxLod, min_lod, 14.0f);
   s->texsamp[1] =
      COND(pCreateInfo->unnormalizedCoordinates, A5XX_TEX_SAMP_1_UNNORM_COORDS) |
      A5XX_TEX_SAMP_1_MIN_LOD(min_lod) |
      A5XX_TEX_SAMP_1_MAX_LOD(max_lod);
   if (pCreateInfo->compareEnable)
      s->texsamp[1] |= A5XX_TEX_SAMP_1_COMPARE_FUNC((enum adreno_compare_func)pCreateInfo->compareOp);

   uint32_t bcolor_idx = 0u;
   switch (pCreateInfo->borderColor) {
   case VK_BORDER_COLOR_INT_TRANSPARENT_BLACK:   bcolor_idx = 1u; break;
   case VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK:      bcolor_idx = 2u; break;
   case VK_BORDER_COLOR_INT_OPAQUE_BLACK:        bcolor_idx = 3u; break;
   case VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE:      bcolor_idx = 4u; break;
   case VK_BORDER_COLOR_INT_OPAQUE_WHITE:        bcolor_idx = 5u; break;
   case VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK:
   default:                                      bcolor_idx = 0u; break;
   }
   s->texsamp[2] = A5XX_TEX_SAMP_2_BCOLOR_OFFSET(bcolor_idx);
   s->texsamp[3] = 0u;

   *pSampler = a510_sampler_to_handle(s);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
a510_DestroySampler(VkDevice _device, VkSampler _sampler, const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   VK_FROM_HANDLE(a510_sampler, s, _sampler);
   if (!s)
      return;
   vk_object_free(&dev->vk, pAllocator, s);
}

/* ---------- Hardware 2D Blit & Clear Commands (Adreno 510 BLIT2D) ---------- */

static bool
a510_blit2d_begin(struct a510_cmd_buffer *cmd, bool linear_scale)
{
   if (!a510_cmd_ensure_space(cmd, 128u))
      return false;
   A510IbWriter *ib = &cmd->ib;
   /* Exact Mesa fd5_emit_sysmem_prep(nondraw=true) + fd5_blitter.c emit_setup!
    * Transfer-only command buffers have not run BeginRenderPass, so restore + BYPASS CCU is required. */
   a510_emit_restore_state(cmd);
   a510_emit_event_write(cmd, PC_CCU_INVALIDATE_COLOR, false);
   uint32_t sp_cores = cmd->device->pdev->dev_info.num_sp_cores;
   uint32_t pwr_cntl = sp_cores > 0u ? (sp_cores - 1u) : 1u;
   a510_ib_pkt4(ib, REG_A5XX_PC_POWER_CNTL, 1u);
   a510_ib_push(ib, pwr_cntl);
   a510_ib_pkt4(ib, REG_A5XX_VFD_POWER_CNTL, 1u);
   a510_ib_push(ib, pwr_cntl);
   a510_ib_pkt7(ib, CP_WAIT_FOR_IDLE, 0u);
   a510_ib_pkt4(ib, REG_A5XX_RB_CCU_CNTL, 1u);
   a510_ib_push(ib, 0x10000000u); /* BYPASS */

   a510_ib_pkt4(ib, REG_A5XX_RB_RENDER_CNTL, 1u);
   a510_ib_push(ib, 0x00000008u);
   a510_ib_pkt4(ib, REG_A5XX_RB_2D_BLIT_CNTL, 1u);
   a510_ib_push(ib, 0x86000000u | COND(linear_scale, 1u << 22));
   a510_ib_pkt4(ib, REG_A5XX_GRAS_2D_BLIT_CNTL, 1u);
   a510_ib_push(ib, 0x86000000u | COND(linear_scale, 1u << 22));
   a510_ib_pkt4(ib, REG_A5XX_UNKNOWN_2184, 1u);
   a510_ib_push(ib, 0x00000009u);
   a510_ib_pkt4(ib, REG_A5XX_RB_CNTL, 1u);
   a510_ib_push(ib, A5XX_RB_CNTL_BYPASS);
   a510_ib_pkt4(ib, REG_A5XX_RB_MODE_CNTL, 1u);
   a510_ib_push(ib, 0x00000004u);
   a510_ib_pkt4(ib, REG_A5XX_SP_MODE_CNTL, 1u);
   a510_ib_push(ib, 0x0000000cu);
   a510_ib_pkt4(ib, REG_A5XX_TPL1_MODE_CNTL, 1u);
   a510_ib_push(ib, 0x000002c4u); /* A510 HBB=14 (0x80) + BLIT2D mode (0x244, matching fd5_blitter 0x344) */
   a510_ib_pkt4(ib, REG_A5XX_HLSQ_MODE_CNTL, 1u);
   a510_ib_push(ib, 0x00000002u);
   a510_ib_pkt4(ib, REG_A5XX_GRAS_CL_CNTL, 1u);
   a510_ib_push(ib, 0x00000181u);
   return true;
}

static bool
a510_blit2d_emit_one(struct a510_cmd_buffer *cmd,
                     enum a5xx_color_fmt sfmt, enum a3xx_color_swap sswap,
                     uint64_t src_iova, uint32_t src_pitch, uint32_t src_array_pitch,
                     uint32_t sx1, uint32_t sy1, uint32_t sx2, uint32_t sy2,
                     enum a5xx_color_fmt dfmt, enum a3xx_color_swap dswap,
                     uint64_t dst_iova, uint32_t dst_pitch, uint32_t dst_array_pitch,
                     uint32_t dx1, uint32_t dy1, uint32_t dx2, uint32_t dy2,
                     bool is_scale)
{
   if (!a510_cmd_ensure_space(cmd, 48u))
      return false;
   A510IbWriter *ib = &cmd->ib;
   uint32_t sap = (src_array_pitch >= 128u && src_array_pitch <= (0xFFFFu << 6)) ? src_array_pitch : 128u;
   uint32_t dap = (dst_array_pitch >= 128u && dst_array_pitch <= (0xFFFFu << 6)) ? dst_array_pitch : 128u;

   a510_ib_pkt7(ib, CP_SET_RENDER_MODE, 1u);
   a510_ib_push(ib, CP_SET_RENDER_MODE_0_MODE(BLIT2D));

   a510_ib_pkt4(ib, REG_A5XX_RB_2D_SRC_INFO, 9u);
   a510_ib_push(ib, A5XX_RB_2D_SRC_INFO_COLOR_FORMAT(sfmt) |
                    A5XX_RB_2D_SRC_INFO_TILE_MODE(TILE5_LINEAR) |
                    A5XX_RB_2D_SRC_INFO_COLOR_SWAP(sswap));
   a510_ib_addr(ib, src_iova);
   a510_ib_push(ib, A5XX_RB_2D_SRC_SIZE_PITCH(src_pitch) |
                    A5XX_RB_2D_SRC_SIZE_ARRAY_PITCH(sap));
   for (int i = 0; i < 5; ++i) a510_ib_push(ib, 0u);

   a510_ib_pkt4(ib, REG_A5XX_GRAS_2D_SRC_INFO, 1u);
   a510_ib_push(ib, A5XX_GRAS_2D_SRC_INFO_COLOR_FORMAT(sfmt) |
                    A5XX_GRAS_2D_SRC_INFO_COLOR_SWAP(sswap));

   a510_ib_pkt4(ib, REG_A5XX_RB_2D_DST_INFO, 9u);
   a510_ib_push(ib, A5XX_RB_2D_DST_INFO_COLOR_FORMAT(dfmt) |
                    A5XX_RB_2D_DST_INFO_TILE_MODE(TILE5_LINEAR) |
                    A5XX_RB_2D_DST_INFO_COLOR_SWAP(dswap));
   a510_ib_addr(ib, dst_iova);
   a510_ib_push(ib, A5XX_RB_2D_DST_SIZE_PITCH(dst_pitch) |
                    A5XX_RB_2D_DST_SIZE_ARRAY_PITCH(dap));
   for (int i = 0; i < 5; ++i) a510_ib_push(ib, 0u);

   a510_ib_pkt4(ib, REG_A5XX_GRAS_2D_DST_INFO, 1u);
   a510_ib_push(ib, A5XX_GRAS_2D_DST_INFO_COLOR_FORMAT(dfmt) |
                    A5XX_GRAS_2D_DST_INFO_COLOR_SWAP(dswap));

   a510_ib_pkt7(ib, CP_BLIT, 5u);
   a510_ib_push(ib, CP_BLIT_0_OP(is_scale ? BLIT_OP_SCALE : BLIT_OP_COPY));
   a510_ib_push(ib, CP_BLIT_1_SRC_X1(sx1) | CP_BLIT_1_SRC_Y1(sy1));
   a510_ib_push(ib, CP_BLIT_2_SRC_X2(sx2) | CP_BLIT_2_SRC_Y2(sy2));
   a510_ib_push(ib, CP_BLIT_3_DST_X1(dx1) | CP_BLIT_3_DST_Y1(dy1));
   a510_ib_push(ib, CP_BLIT_4_DST_X2(dx2) | CP_BLIT_4_DST_Y2(dy2));

   a510_ib_pkt7(ib, CP_SET_RENDER_MODE, 1u);
   a510_ib_push(ib, CP_SET_RENDER_MODE_0_MODE(END2D));
   a510_ib_pkt7(ib, CP_WAIT_FOR_IDLE, 0u);
   return true;
}

static void
a510_blit2d_end(struct a510_cmd_buffer *cmd)
{
   if (!a510_cmd_ensure_space(cmd, 40u))
      return;
   A510IbWriter *ib = &cmd->ib;
   a510_emit_event_write(cmd, PC_CCU_FLUSH_COLOR_TS, true);
   a510_emit_uche_invalidate(ib);
   /* Restore 3D/compute mode registers modified by BLIT2D setup */
   a510_ib_pkt4(ib, REG_A5XX_RB_MODE_CNTL, 1u);
   a510_ib_push(ib, 0x00000044u);
   a510_ib_pkt4(ib, REG_A5XX_SP_MODE_CNTL, 1u);
   a510_ib_push(ib, 0x0000001eu);
   a510_ib_pkt4(ib, REG_A5XX_TPL1_MODE_CNTL, 1u);
   a510_ib_push(ib, 0x000004c4u);
   a510_ib_pkt4(ib, REG_A5XX_HLSQ_MODE_CNTL, 1u);
   a510_ib_push(ib, 0x00000001u);
   a510_ib_pkt7(ib, CP_WAIT_FOR_IDLE, 0u);
   a510_cmd_mark_gfx_all_dirty(cmd, true);
}

static void
a510_blit2d_emit_linear_span(struct a510_cmd_buffer *cmd,
                             uint64_t src_iova, uint64_t dst_iova, uint64_t bytes)
{
   const uint64_t max_chunk = 0x4000ull - 0x40ull;
   /* Fast 2D 4 KiB-strip copy when src & dst share 64-byte alignment (up to 64 MiB per CP_BLIT!). */
   if (bytes >= 4096ull && (src_iova & 63ull) == (dst_iova & 63ull)) {
      uint32_t lead = (64u - (uint32_t)(src_iova & 63ull)) & 63u;
      if (lead > 0u) {
         uint32_t sh = (uint32_t)(src_iova & 63ull);
         uint32_t p = align(sh + lead, 64u);
         if (!a510_blit2d_emit_one(cmd, RB5_R8_UNORM, WZYX, src_iova & ~63ull, p, 128u,
                                   sh, 0u, sh + lead - 1u, 0u,
                                   RB5_R8_UNORM, WZYX, dst_iova & ~63ull, p, 128u,
                                   sh, 0u, sh + lead - 1u, 0u, false))
            return;
         src_iova += lead;
         dst_iova += lead;
         bytes -= lead;
      }
      while (bytes >= 4096ull) {
         uint32_t rows = (uint32_t)MIN2(bytes / 4096ull, 16384ull);
         if (!a510_blit2d_emit_one(cmd, RB5_R32_UINT, WZYX, src_iova, 4096u, 128u,
                                   0u, 0u, 1023u, rows - 1u,
                                   RB5_R32_UINT, WZYX, dst_iova, 4096u, 128u,
                                   0u, 0u, 1023u, rows - 1u, false))
            return;
         uint64_t done = (uint64_t)rows * 4096ull;
         src_iova += done;
         dst_iova += done;
         bytes -= done;
      }
   }
   uint32_t sshift = (uint32_t)(src_iova & 0x3full);
   uint32_t dshift = (uint32_t)(dst_iova & 0x3full);
   for (uint64_t off = 0ull; off < bytes; off += max_chunk) {
      uint64_t sbase = (src_iova + off) & ~0x3full;
      uint64_t dbase = (dst_iova + off) & ~0x3full;
      uint32_t w = (uint32_t)MIN2(bytes - off, max_chunk);
      uint32_t sp = align(w + sshift, 64u);
      uint32_t dp = align(w + dshift, 64u);
      if (!a510_blit2d_emit_one(cmd, RB5_R8_UNORM, WZYX, sbase, sp, 128u,
                                sshift, 0u, sshift + w - 1u, 0u,
                                RB5_R8_UNORM, WZYX, dbase, dp, 128u,
                                dshift, 0u, dshift + w - 1u, 0u, false))
         return;
   }
}

static void
a510_emit_2d_blit_rect(struct a510_cmd_buffer *cmd,
                       enum a5xx_color_fmt sfmt, enum a3xx_color_swap sswap,
                       uint64_t src_iova, uint32_t src_pitch, uint32_t src_array_pitch,
                       uint32_t sx1, uint32_t sy1, uint32_t sx2, uint32_t sy2,
                       enum a5xx_color_fmt dfmt, enum a3xx_color_swap dswap,
                       uint64_t dst_iova, uint32_t dst_pitch, uint32_t dst_array_pitch,
                       uint32_t dx1, uint32_t dy1, uint32_t dx2, uint32_t dy2,
                       bool linear_filter)
{
   bool is_scale = ((sx2 - sx1) != (dx2 - dx1)) || ((sy2 - sy1) != (dy2 - dy1));
   if (!a510_blit2d_begin(cmd, linear_filter && is_scale))
      return;
   cmd->blit2d_count++;
   (void)a510_blit2d_emit_one(cmd, sfmt, sswap, src_iova, src_pitch, src_array_pitch,
                              sx1, sy1, sx2, sy2,
                              dfmt, dswap, dst_iova, dst_pitch, dst_array_pitch,
                              dx1, dy1, dx2, dy2, is_scale);
   a510_blit2d_end(cmd);
}

void
a510_emit_2d_buffer_copy(struct a510_cmd_buffer *cmd,
                         uint64_t src_iova,
                         uint64_t dst_iova,
                         uint64_t bytes)
{
   if (bytes == 0ull || !a510_blit2d_begin(cmd, false))
      return;
   cmd->blit2d_count++;
   a510_blit2d_emit_linear_span(cmd, src_iova, dst_iova, bytes);
   a510_blit2d_end(cmd);
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdCopyBufferToImage2(VkCommandBuffer commandBuffer,
                           const VkCopyBufferToImageInfo2 *pInfo)
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(a510_buffer, buf, pInfo->srcBuffer);
   VK_FROM_HANDLE(a510_image, img, pInfo->dstImage);
   a510_cmd_mark_read_mem(cmd, buf->mem);
   a510_cmd_mark_written_mem(cmd, img->mem);

   for (uint32_t r = 0u; r < pInfo->regionCount; ++r) {
      const VkBufferImageCopy2 *reg = &pInfo->pRegions[r];
      uint32_t lvl = MIN2(reg->imageSubresource.mipLevel, img->mip_levels - 1u);
      uint32_t layer = MIN2(reg->imageSubresource.baseArrayLayer, img->array_layers - 1u);
      uint32_t w = reg->imageExtent.width;
      uint32_t h = reg->imageExtent.height;
      if (w == 0u || h == 0u)
         continue;
      if (reg->imageOffset.x != 0 || reg->imageOffset.y != 0 ||
          w < img->mips[lvl].width || h < img->mips[lvl].height || img->mip_levels > 1u || img->array_layers > 1u)
         a510_cmd_mark_read_mem(cmd, img->mem);
      uint32_t cpp = img->fmt.cpp;
      uint32_t buf_row_texels = reg->bufferRowLength ? reg->bufferRowLength : w;
      uint32_t buf_pitch = buf_row_texels * cpp;
      uint32_t dst_pitch = img->mips[lvl].pitch;
      uint64_t src_base = buf->iova + reg->bufferOffset;
      uint64_t dst_base = img->iova + (uint64_t)layer * img->layer_stride + img->mips[lvl].offset;
      uint32_t row_bytes = w * cpp;
      uint32_t s_mod = (uint32_t)(src_base & 63ull);

      if ((buf_pitch & 63u) == 0u && img->fmt.rb_fmt != RB5_NONE &&
          (s_mod == 0u || ((s_mod % cpp) == 0u && (s_mod + row_bytes) <= buf_pitch))) {
         uint32_t sx1 = s_mod / cpp;
         a510_emit_2d_blit_rect(
            cmd, img->fmt.rb_fmt, WZYX, src_base & ~63ull, buf_pitch, buf_pitch * h,
            sx1, 0u, sx1 + w - 1u, h - 1u,
            img->fmt.rb_fmt, WZYX, dst_base, dst_pitch, img->layer_stride,
            (uint32_t)reg->imageOffset.x, (uint32_t)reg->imageOffset.y,
            (uint32_t)reg->imageOffset.x + w - 1u,
            (uint32_t)reg->imageOffset.y + h - 1u,
            false);
      } else if (buf_pitch == dst_pitch && reg->imageOffset.x == 0 && row_bytes == dst_pitch) {
         uint64_t da = dst_base + (uint64_t)(uint32_t)reg->imageOffset.y * dst_pitch;
         a510_emit_2d_buffer_copy(cmd, src_base, da, (uint64_t)h * dst_pitch);
      } else if (a510_blit2d_begin(cmd, false)) {
         /* Batched single-setup BLIT2D row copies (avoids per-row setup/WFI and CP_MEM_TO_MEM IB bloat!). */
         cmd->blit2d_count++;
         for (uint32_t y = 0u; y < h && !cmd->ib_overflow; ++y) {
            uint64_t sa = src_base + (uint64_t)y * buf_pitch;
            uint64_t da = dst_base + (uint64_t)((uint32_t)reg->imageOffset.y + y) * dst_pitch +
                          (uint64_t)(uint32_t)reg->imageOffset.x * cpp;
            a510_blit2d_emit_linear_span(cmd, sa, da, row_bytes);
         }
         a510_blit2d_end(cmd);
      }
   }
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdCopyImageToBuffer2(VkCommandBuffer commandBuffer,
                           const VkCopyImageToBufferInfo2 *pInfo)
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(a510_image, img, pInfo->srcImage);
   VK_FROM_HANDLE(a510_buffer, buf, pInfo->dstBuffer);
   a510_cmd_mark_read_mem(cmd, img->mem);
   a510_cmd_mark_written_mem(cmd, buf->mem);
   a510_cmd_mark_read_mem(cmd, buf->mem);

   for (uint32_t r = 0u; r < pInfo->regionCount; ++r) {
      const VkBufferImageCopy2 *reg = &pInfo->pRegions[r];
      uint32_t lvl = MIN2(reg->imageSubresource.mipLevel, img->mip_levels - 1u);
      uint32_t layer = MIN2(reg->imageSubresource.baseArrayLayer, img->array_layers - 1u);
      uint32_t w = reg->imageExtent.width;
      uint32_t h = reg->imageExtent.height;
      if (w == 0u || h == 0u)
         continue;
      uint32_t cpp = img->fmt.cpp;
      uint32_t buf_row_texels = reg->bufferRowLength ? reg->bufferRowLength : w;
      uint32_t buf_pitch = buf_row_texels * cpp;
      uint32_t src_pitch = img->mips[lvl].pitch;
      uint64_t src_base = img->iova + (uint64_t)layer * img->layer_stride + img->mips[lvl].offset;
      uint64_t dst_base = buf->iova + reg->bufferOffset;
      uint32_t row_bytes = w * cpp;
      uint32_t d_mod = (uint32_t)(dst_base & 63ull);

      if ((buf_pitch & 63u) == 0u && img->fmt.rb_fmt != RB5_NONE &&
          (d_mod == 0u || ((d_mod % cpp) == 0u && (d_mod + row_bytes) <= buf_pitch))) {
         uint32_t dx1 = d_mod / cpp;
         a510_emit_2d_blit_rect(
            cmd, img->fmt.rb_fmt, WZYX, src_base, src_pitch, img->layer_stride,
            (uint32_t)reg->imageOffset.x, (uint32_t)reg->imageOffset.y,
            (uint32_t)reg->imageOffset.x + w - 1u,
            (uint32_t)reg->imageOffset.y + h - 1u,
            img->fmt.rb_fmt, WZYX, dst_base & ~63ull, buf_pitch, buf_pitch * h,
            dx1, 0u, dx1 + w - 1u, h - 1u,
            false);
      } else if (buf_pitch == src_pitch && reg->imageOffset.x == 0 && row_bytes == src_pitch) {
         uint64_t sa = src_base + (uint64_t)(uint32_t)reg->imageOffset.y * src_pitch;
         a510_emit_2d_buffer_copy(cmd, sa, dst_base, (uint64_t)h * src_pitch);
      } else if (a510_blit2d_begin(cmd, false)) {
         cmd->blit2d_count++;
         for (uint32_t y = 0u; y < h && !cmd->ib_overflow; ++y) {
            uint64_t sa = src_base + (uint64_t)((uint32_t)reg->imageOffset.y + y) * src_pitch +
                          (uint64_t)(uint32_t)reg->imageOffset.x * cpp;
            uint64_t da = dst_base + (uint64_t)y * buf_pitch;
            a510_blit2d_emit_linear_span(cmd, sa, da, row_bytes);
         }
         a510_blit2d_end(cmd);
      }
   }
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdCopyImage2(VkCommandBuffer commandBuffer, const VkCopyImageInfo2 *pInfo)
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(a510_image, src, pInfo->srcImage);
   VK_FROM_HANDLE(a510_image, dst, pInfo->dstImage);
   a510_cmd_mark_read_mem(cmd, src->mem);
   a510_cmd_mark_written_mem(cmd, dst->mem);

   for (uint32_t r = 0u; r < pInfo->regionCount; ++r) {
      const VkImageCopy2 *reg = &pInfo->pRegions[r];
      if (reg->extent.width == 0u || reg->extent.height == 0u)
         continue;
      uint32_t slvl = MIN2(reg->srcSubresource.mipLevel, src->mip_levels - 1u);
      uint32_t dlvl = MIN2(reg->dstSubresource.mipLevel, dst->mip_levels - 1u);
      uint32_t slay = MIN2(reg->srcSubresource.baseArrayLayer, src->array_layers - 1u);
      uint32_t dlay = MIN2(reg->dstSubresource.baseArrayLayer, dst->array_layers - 1u);
      if (reg->dstOffset.x != 0 || reg->dstOffset.y != 0 ||
          reg->extent.width < dst->mips[dlvl].width || reg->extent.height < dst->mips[dlvl].height ||
          dst->mip_levels > 1u || dst->array_layers > 1u)
         a510_cmd_mark_read_mem(cmd, dst->mem);
      uint64_t s_iova = src->iova + (uint64_t)slay * src->layer_stride + src->mips[slvl].offset;
      uint64_t d_iova = dst->iova + (uint64_t)dlay * dst->layer_stride + dst->mips[dlvl].offset;

      a510_emit_2d_blit_rect(
         cmd, src->fmt.rb_fmt, WZYX, s_iova, src->mips[slvl].pitch, src->layer_stride,
         (uint32_t)reg->srcOffset.x, (uint32_t)reg->srcOffset.y,
         (uint32_t)reg->srcOffset.x + reg->extent.width - 1u,
         (uint32_t)reg->srcOffset.y + reg->extent.height - 1u,
         dst->fmt.rb_fmt, WZYX, d_iova, dst->mips[dlvl].pitch, dst->layer_stride,
         (uint32_t)reg->dstOffset.x, (uint32_t)reg->dstOffset.y,
         (uint32_t)reg->dstOffset.x + reg->extent.width - 1u,
         (uint32_t)reg->dstOffset.y + reg->extent.height - 1u,
         false);
   }
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdBlitImage2(VkCommandBuffer commandBuffer, const VkBlitImageInfo2 *pInfo)
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(a510_image, src, pInfo->srcImage);
   VK_FROM_HANDLE(a510_image, dst, pInfo->dstImage);
   a510_cmd_mark_read_mem(cmd, src->mem);
   a510_cmd_mark_written_mem(cmd, dst->mem);

   for (uint32_t r = 0u; r < pInfo->regionCount; ++r) {
      const VkImageBlit2 *reg = &pInfo->pRegions[r];
      uint32_t slvl = MIN2(reg->srcSubresource.mipLevel, src->mip_levels - 1u);
      uint32_t dlvl = MIN2(reg->dstSubresource.mipLevel, dst->mip_levels - 1u);
      uint32_t slay = MIN2(reg->srcSubresource.baseArrayLayer, src->array_layers - 1u);
      uint32_t dlay = MIN2(reg->dstSubresource.baseArrayLayer, dst->array_layers - 1u);
      uint64_t s_iova = src->iova + (uint64_t)slay * src->layer_stride + src->mips[slvl].offset;
      uint64_t d_iova = dst->iova + (uint64_t)dlay * dst->layer_stride + dst->mips[dlvl].offset;

      uint32_t sx1 = (uint32_t)MIN2(reg->srcOffsets[0].x, reg->srcOffsets[1].x);
      uint32_t sy1 = (uint32_t)MIN2(reg->srcOffsets[0].y, reg->srcOffsets[1].y);
      uint32_t sx2 = (uint32_t)MAX2(MAX2(reg->srcOffsets[0].x, reg->srcOffsets[1].x) - 1, (int32_t)sx1);
      uint32_t sy2 = (uint32_t)MAX2(MAX2(reg->srcOffsets[0].y, reg->srcOffsets[1].y) - 1, (int32_t)sy1);
      uint32_t dx1 = (uint32_t)MIN2(reg->dstOffsets[0].x, reg->dstOffsets[1].x);
      uint32_t dy1 = (uint32_t)MIN2(reg->dstOffsets[0].y, reg->dstOffsets[1].y);
      uint32_t dx2 = (uint32_t)MAX2(MAX2(reg->dstOffsets[0].x, reg->dstOffsets[1].x) - 1, (int32_t)dx1);
      uint32_t dy2 = (uint32_t)MAX2(MAX2(reg->dstOffsets[0].y, reg->dstOffsets[1].y) - 1, (int32_t)dy1);
      if (dx1 != 0u || dy1 != 0u || dx2 + 1u < dst->mips[dlvl].width || dy2 + 1u < dst->mips[dlvl].height ||
          dst->mip_levels > 1u || dst->array_layers > 1u)
         a510_cmd_mark_read_mem(cmd, dst->mem);

      a510_emit_2d_blit_rect(
         cmd, src->fmt.rb_fmt, src->fmt.swap, s_iova, src->mips[slvl].pitch, src->layer_stride,
         sx1, sy1, sx2, sy2,
         dst->fmt.rb_fmt, dst->fmt.swap, d_iova, dst->mips[dlvl].pitch, dst->layer_stride,
         dx1, dy1, dx2, dy2,
         pInfo->filter == VK_FILTER_LINEAR);
   }
}

void
a510_pack_clear_color(const struct a510_format_info *fi, const VkClearColorValue *c, uint32_t out_dw[4])
{
   out_dw[0] = out_dw[1] = out_dw[2] = out_dw[3] = 0u;
   if (fi->is_uint) {
      if (fi->cpp == 1u) {
         out_dw[0] = c->uint32[0] & 0xFFu;
      } else if (fi->cpp == 2u) {
         out_dw[0] = (fi->rb_fmt == RB5_R8G8_UINT)
            ? ((c->uint32[0] & 0xFFu) | ((c->uint32[1] & 0xFFu) << 8))
            : (c->uint32[0] & 0xFFFFu);
      } else if (fi->cpp == 4u) {
         out_dw[0] = (fi->rb_fmt == RB5_R8G8B8A8_UINT)
            ? ((c->uint32[0] & 0xFFu) | ((c->uint32[1] & 0xFFu) << 8) |
               ((c->uint32[2] & 0xFFu) << 16) | ((c->uint32[3] & 0xFFu) << 24))
            : c->uint32[0];
      } else if (fi->cpp == 8u) {
         if (fi->rb_fmt == RB5_R16G16B16A16_UINT) {
            out_dw[0] = (c->uint32[0] & 0xFFFFu) | ((c->uint32[1] & 0xFFFFu) << 16);
            out_dw[1] = (c->uint32[2] & 0xFFFFu) | ((c->uint32[3] & 0xFFFFu) << 16);
         } else {
            out_dw[0] = c->uint32[0];
            out_dw[1] = c->uint32[1];
         }
      } else {
         memcpy(out_dw, c->uint32, 16u);
      }
      return;
   }
   if (fi->is_sint) {
      if (fi->cpp == 1u) {
         out_dw[0] = (uint32_t)c->int32[0] & 0xFFu;
      } else if (fi->cpp == 2u) {
         out_dw[0] = (fi->rb_fmt == RB5_R8G8_SINT)
            ? (((uint32_t)c->int32[0] & 0xFFu) | (((uint32_t)c->int32[1] & 0xFFu) << 8))
            : ((uint32_t)c->int32[0] & 0xFFFFu);
      } else if (fi->cpp == 4u) {
         out_dw[0] = (fi->rb_fmt == RB5_R8G8B8A8_SINT)
            ? (((uint32_t)c->int32[0] & 0xFFu) | (((uint32_t)c->int32[1] & 0xFFu) << 8) |
               (((uint32_t)c->int32[2] & 0xFFu) << 16) | (((uint32_t)c->int32[3] & 0xFFu) << 24))
            : (uint32_t)c->int32[0];
      } else if (fi->cpp == 8u) {
         if (fi->rb_fmt == RB5_R16G16B16A16_SINT) {
            out_dw[0] = ((uint32_t)c->int32[0] & 0xFFFFu) | (((uint32_t)c->int32[1] & 0xFFFFu) << 16);
            out_dw[1] = ((uint32_t)c->int32[2] & 0xFFFFu) | (((uint32_t)c->int32[3] & 0xFFFFu) << 16);
         } else {
            out_dw[0] = (uint32_t)c->int32[0];
            out_dw[1] = (uint32_t)c->int32[1];
         }
      } else {
         memcpy(out_dw, c->int32, 16u);
      }
      return;
   }

   /* Float / UNORM / SNORM formats: apply COLOR_SWAP to RB_CLEAR_COLOR_DWn matching Mesa fd5_draw.c:135! */
   VkClearColorValue sw = *c;
   if (fi->swap == WXYZ) {
      sw.float32[0] = c->float32[2];
      sw.float32[1] = c->float32[1];
      sw.float32[2] = c->float32[0];
      sw.float32[3] = c->float32[3];
   }
   c = &sw;
   switch (fi->rb_fmt) {
   case RB5_R16G16B16A16_FLOAT:
      out_dw[0] = (uint32_t)_mesa_float_to_half(c->float32[0]) |
                  ((uint32_t)_mesa_float_to_half(c->float32[1]) << 16);
      out_dw[1] = (uint32_t)_mesa_float_to_half(c->float32[2]) |
                  ((uint32_t)_mesa_float_to_half(c->float32[3]) << 16);
      break;
   case RB5_R16G16B16A16_UNORM: {
      uint32_t r = (uint32_t)(CLAMP(c->float32[0], 0.0f, 1.0f) * 65535.0f + 0.5f);
      uint32_t g = (uint32_t)(CLAMP(c->float32[1], 0.0f, 1.0f) * 65535.0f + 0.5f);
      uint32_t b = (uint32_t)(CLAMP(c->float32[2], 0.0f, 1.0f) * 65535.0f + 0.5f);
      uint32_t a = (uint32_t)(CLAMP(c->float32[3], 0.0f, 1.0f) * 65535.0f + 0.5f);
      out_dw[0] = r | (g << 16);
      out_dw[1] = b | (a << 16);
      break;
   }
   case RB5_R32_FLOAT:
      memcpy(&out_dw[0], &c->float32[0], 4u);
      break;
   case RB5_R32G32_FLOAT:
      memcpy(&out_dw[0], &c->float32[0], 8u);
      break;
   case RB5_R32G32B32A32_FLOAT:
      memcpy(&out_dw[0], &c->float32[0], 16u);
      break;
   case RB5_R16_FLOAT:
      out_dw[0] = (uint32_t)_mesa_float_to_half(c->float32[0]);
      break;
   case RB5_R16G16_FLOAT:
      out_dw[0] = (uint32_t)_mesa_float_to_half(c->float32[0]) |
                  ((uint32_t)_mesa_float_to_half(c->float32[1]) << 16);
      break;
   case RB5_R16_UNORM:
      out_dw[0] = (uint32_t)(CLAMP(c->float32[0], 0.0f, 1.0f) * 65535.0f + 0.5f);
      break;
   case RB5_R16G16_UNORM:
      out_dw[0] = (uint32_t)(CLAMP(c->float32[0], 0.0f, 1.0f) * 65535.0f + 0.5f) |
                  ((uint32_t)(CLAMP(c->float32[1], 0.0f, 1.0f) * 65535.0f + 0.5f) << 16);
      break;
   case RB5_R10G10B10A2_UNORM: {
      uint32_t r = (uint32_t)(CLAMP(c->float32[0], 0.0f, 1.0f) * 1023.0f + 0.5f);
      uint32_t g = (uint32_t)(CLAMP(c->float32[1], 0.0f, 1.0f) * 1023.0f + 0.5f);
      uint32_t b = (uint32_t)(CLAMP(c->float32[2], 0.0f, 1.0f) * 1023.0f + 0.5f);
      uint32_t a = (uint32_t)(CLAMP(c->float32[3], 0.0f, 1.0f) * 3.0f + 0.5f);
      out_dw[0] = r | (g << 10) | (b << 20) | (a << 30);
      break;
   }
   case RB5_R5G6B5_UNORM: {
      uint32_t r = (uint32_t)(CLAMP(c->float32[0], 0.0f, 1.0f) * 31.0f + 0.5f);
      uint32_t g = (uint32_t)(CLAMP(c->float32[1], 0.0f, 1.0f) * 63.0f + 0.5f);
      uint32_t b = (uint32_t)(CLAMP(c->float32[2], 0.0f, 1.0f) * 31.0f + 0.5f);
      out_dw[0] = r | (g << 5) | (b << 11);
      break;
   }
   case RB5_R8_UNORM:
      out_dw[0] = (uint32_t)(CLAMP(c->float32[0], 0.0f, 1.0f) * 255.0f + 0.5f);
      break;
   case RB5_R8G8_UNORM:
      out_dw[0] = (uint32_t)(CLAMP(c->float32[0], 0.0f, 1.0f) * 255.0f + 0.5f) |
                  ((uint32_t)(CLAMP(c->float32[1], 0.0f, 1.0f) * 255.0f + 0.5f) << 8);
      break;
   default: {
      uint32_t r = (uint32_t)(CLAMP(c->float32[0], 0.0f, 1.0f) * 255.0f + 0.5f);
      uint32_t g = (uint32_t)(CLAMP(c->float32[1], 0.0f, 1.0f) * 255.0f + 0.5f);
      uint32_t b = (uint32_t)(CLAMP(c->float32[2], 0.0f, 1.0f) * 255.0f + 0.5f);
      uint32_t a = (uint32_t)(CLAMP(c->float32[3], 0.0f, 1.0f) * 255.0f + 0.5f);
      out_dw[0] = (a << 24) | (b << 16) | (g << 8) | r;
      break;
   }
   }
}

void
a510_emit_hw_clear_rect(struct a510_cmd_buffer *cmd,
                        enum a5xx_color_fmt rb_fmt, enum a3xx_color_swap swap, bool srgb,
                        uint64_t iova, uint32_t pitch, uint32_t array_pitch,
                        uint32_t x1, uint32_t y1, uint32_t x2, uint32_t y2,
                        const uint32_t clear_dw[4])
{
   if (!a510_cmd_ensure_space(cmd, 256u))
      return;
   A510IbWriter *ib = &cmd->ib;
   a510_emit_restore_state(cmd);
   a510_ib_pkt7(ib, CP_WAIT_FOR_IDLE, 0u);
   a510_ib_pkt4(ib, REG_A5XX_RB_CCU_CNTL, 1u);
   a510_ib_push(ib, 0x10000000u); /* BYPASS */
   a510_ib_pkt4(ib, REG_A5XX_RB_CNTL, 1u);
   a510_ib_push(ib, A5XX_RB_CNTL_WIDTH(0u) | A5XX_RB_CNTL_HEIGHT(0u) | A5XX_RB_CNTL_BYPASS);
   a510_ib_pkt4(ib, REG_A5XX_RB_DEST_MSAA_CNTL, 1u);
   a510_ib_push(ib, A5XX_RB_DEST_MSAA_CNTL_SAMPLES(MSAA_ONE) | A5XX_RB_DEST_MSAA_CNTL_MSAA_DISABLE);
   a510_ib_pkt4(ib, REG_A5XX_RB_WINDOW_OFFSET, 1u);
   a510_ib_push(ib, A5XX_RB_WINDOW_OFFSET_X(0u) | A5XX_RB_WINDOW_OFFSET_Y(0u));
   a510_ib_pkt4(ib, REG_A5XX_RB_RESOLVE_CNTL_1, 2u);
   a510_ib_push(ib, A5XX_RB_RESOLVE_CNTL_1_X(x1) | A5XX_RB_RESOLVE_CNTL_1_Y(y1));
   a510_ib_push(ib, A5XX_RB_RESOLVE_CNTL_2_X(x2) | A5XX_RB_RESOLVE_CNTL_2_Y(y2));
   a510_ib_pkt4(ib, REG_A5XX_RB_MRT_BUF_INFO(0), 5u);
   a510_ib_push(ib, A5XX_RB_MRT_BUF_INFO_COLOR_FORMAT(rb_fmt) |
                    A5XX_RB_MRT_BUF_INFO_COLOR_TILE_MODE(TILE5_LINEAR) |
                    A5XX_RB_MRT_BUF_INFO_COLOR_SWAP(swap) |
                    COND(srgb, A5XX_RB_MRT_BUF_INFO_COLOR_SRGB));
   a510_ib_push(ib, A5XX_RB_MRT_PITCH(pitch));
   a510_ib_push(ib, A5XX_RB_MRT_ARRAY_PITCH(MAX2(array_pitch, 128u)));
   a510_ib_addr(ib, iova);
   a510_ib_pkt4(ib, REG_A5XX_RB_MRT_FLAG_BUFFER(0), 4u);
   for (int k = 0; k < 4; ++k) a510_ib_push(ib, 0u);
   a510_ib_pkt4(ib, REG_A5XX_RB_RENDER_CNTL, 1u);
   a510_ib_push(ib, 0x00000000u);
   a510_ib_pkt4(ib, REG_A5XX_GRAS_SC_CNTL, 1u);
   a510_ib_push(ib, 0x00000008u);
   a510_ib_pkt4(ib, REG_A5XX_RB_BLIT_CNTL, 1u);
   a510_ib_push(ib, A5XX_RB_BLIT_CNTL_BUF(BLIT_MRT0));
   a510_ib_pkt4(ib, REG_A5XX_RB_CLEAR_CNTL, 1u);
   a510_ib_push(ib, A5XX_RB_CLEAR_CNTL_FAST_CLEAR | A5XX_RB_CLEAR_CNTL_MASK(0xfu));
   a510_ib_pkt4(ib, REG_A5XX_RB_CLEAR_COLOR_DW0, 4u);
   a510_ib_push(ib, clear_dw[0]);
   a510_ib_push(ib, clear_dw[1]);
   a510_ib_push(ib, clear_dw[2]);
   a510_ib_push(ib, clear_dw[3]);
   a510_emit_event_write(cmd, CCU_RESOLVE, true);
   a510_ib_pkt4(ib, REG_A5XX_RB_CLEAR_CNTL, 1u);
   a510_ib_push(ib, 0u);
   a510_ib_pkt7(ib, CP_WAIT_FOR_IDLE, 0u);
   a510_emit_event_write(cmd, PC_CCU_FLUSH_COLOR_TS, true);
   a510_emit_uche_invalidate(ib);
   a510_ib_pkt7(ib, CP_WAIT_FOR_IDLE, 0u);
   a510_cmd_mark_gfx_all_dirty(cmd, true);
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdClearColorImage(VkCommandBuffer commandBuffer,
                        VkImage _image,
                        VkImageLayout imageLayout,
                        const VkClearColorValue *pColor,
                        uint32_t rangeCount,
                        const VkImageSubresourceRange *pRanges)
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(a510_image, img, _image);
   (void)imageLayout;
   a510_cmd_mark_written_mem(cmd, img->mem);

   uint32_t clear_dw[4] = { 0 };
   a510_pack_clear_color(&img->fmt, pColor, clear_dw);
   for (uint32_t r = 0u; r < rangeCount; ++r) {
      uint32_t base_mip = MIN2(pRanges[r].baseMipLevel, img->mip_levels - 1u);
      uint32_t mip_cnt = (pRanges[r].levelCount == VK_REMAINING_MIP_LEVELS)
                            ? (img->mip_levels - base_mip)
                            : MIN2(pRanges[r].levelCount, img->mip_levels - base_mip);
      uint32_t base_layer = MIN2(pRanges[r].baseArrayLayer, img->array_layers - 1u);
      uint32_t layer_cnt = (pRanges[r].layerCount == VK_REMAINING_ARRAY_LAYERS)
                              ? (img->array_layers - base_layer)
                              : MIN2(pRanges[r].layerCount, img->array_layers - base_layer);
      for (uint32_t l = 0u; l < layer_cnt; ++l) {
         for (uint32_t m = 0u; m < mip_cnt; ++m) {
            const struct a510_image_mip *mip = &img->mips[base_mip + m];
            uint64_t addr = img->iova + (uint64_t)(base_layer + l) * img->layer_stride + mip->offset;
            if (img->fmt.rb_fmt != RB5_NONE && mip->width > 0u && mip->height > 0u) {
               a510_emit_hw_clear_rect(cmd, img->fmt.rb_fmt, img->fmt.swap, img->fmt.srgb,
                                       addr, mip->pitch, img->layer_stride,
                                       0u, 0u, mip->width - 1u, mip->height - 1u, clear_dw);
            } else {
               a510_emit_mem_fill(&cmd->ib, addr, mip->size, clear_dw[0]);
            }
         }
      }
   }
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdClearDepthStencilImage(VkCommandBuffer commandBuffer,
                               VkImage _image,
                               VkImageLayout imageLayout,
                               const VkClearDepthStencilValue *pDepthStencil,
                               uint32_t rangeCount,
                               const VkImageSubresourceRange *pRanges)
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(a510_image, img, _image);
   (void)imageLayout;
   a510_cmd_mark_written_mem(cmd, img->mem);

   uint32_t clear_dw[4] = { 0 };
   enum a5xx_color_fmt clr_fmt = RB5_R32_UINT;
   if (img->fmt.depth_fmt == DEPTH5_32) {
      memcpy(&clear_dw[0], &pDepthStencil->depth, sizeof(uint32_t));
      clr_fmt = RB5_R32_FLOAT;
   } else if (img->fmt.depth_fmt == DEPTH5_16) {
      clear_dw[0] = (uint32_t)(CLAMP(pDepthStencil->depth, 0.0f, 1.0f) * 65535.0f + 0.5f);
      clr_fmt = RB5_R16_UNORM;
   } else {
      uint32_t z24 = (uint32_t)(CLAMP(pDepthStencil->depth, 0.0f, 1.0f) * 16777215.0f + 0.5f);
      clear_dw[0] = (z24 & 0xFFFFFFu) | ((pDepthStencil->stencil & 0xFFu) << 24);
      clr_fmt = RB5_R32_UINT;
   }

   for (uint32_t r = 0u; r < rangeCount; ++r) {
      uint32_t base_mip = MIN2(pRanges[r].baseMipLevel, img->mip_levels - 1u);
      uint32_t mip_cnt = (pRanges[r].levelCount == VK_REMAINING_MIP_LEVELS)
                            ? (img->mip_levels - base_mip)
                            : MIN2(pRanges[r].levelCount, img->mip_levels - base_mip);
      uint32_t base_layer = MIN2(pRanges[r].baseArrayLayer, img->array_layers - 1u);
      uint32_t layer_cnt = (pRanges[r].layerCount == VK_REMAINING_ARRAY_LAYERS)
                              ? (img->array_layers - base_layer)
                              : MIN2(pRanges[r].layerCount, img->array_layers - base_layer);
      for (uint32_t l = 0u; l < layer_cnt; ++l) {
         for (uint32_t m = 0u; m < mip_cnt; ++m) {
            const struct a510_image_mip *mip = &img->mips[base_mip + m];
            uint64_t addr = img->iova + (uint64_t)(base_layer + l) * img->layer_stride + mip->offset;
            if (mip->width > 0u && mip->height > 0u) {
               a510_emit_hw_clear_rect(cmd, clr_fmt, WZYX, false,
                                       addr, mip->pitch, img->layer_stride,
                                       0u, 0u, mip->width - 1u, mip->height - 1u, clear_dw);
            }
         }
      }
   }
}
