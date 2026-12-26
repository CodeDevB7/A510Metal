/* SPDX-License-Identifier: MIT */
#include "a510_vk_private.h"

#include <string.h>

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/spirv/nir_spirv.h"
#include "ir3/ir3_nir.h"
#include "vk_alloc.h"
#include "vk_pipeline.h"

struct a510_lower_ctx {
   const struct a510_pipeline_layout *layout;
   uint32_t push_base_vec4;
};

static bool
a510_lower_vulkan_intrinsics_cb(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   const struct a510_lower_ctx *ctx = (const struct a510_lower_ctx *)data;
   b->cursor = nir_before_instr(&intr->instr);

   switch (intr->intrinsic) {
   case nir_intrinsic_vulkan_resource_index: {
      uint32_t set = nir_intrinsic_desc_set(intr);
      uint32_t binding = nir_intrinsic_binding(intr);
      nir_descriptor_type dtype = nir_intrinsic_desc_type(intr);
      int slot = 0;
      if (ctx->layout && set < A510_MAX_SETS && binding < A510_MAX_BINDINGS_PER_SET) {
         if (dtype == nir_descriptor_type_storage_buffer) {
            if (ctx->layout->ssbo_slot[set][binding] >= 0)
               slot = ctx->layout->ssbo_slot[set][binding];
         } else {
            if (ctx->layout->ubo_slot[set][binding] >= 0)
               slot = ctx->layout->ubo_slot[set][binding];
         }
      }
      nir_def *idx = nir_iadd_imm(b, intr->src[0].ssa, (uint32_t)slot);
      if (intr->def.num_components == 1) {
         nir_def_replace(&intr->def, idx);
      } else {
         nir_def *comps[4] = { idx, nir_imm_int(b, 0), nir_imm_int(b, 0), nir_imm_int(b, 0) };
         nir_def_replace(&intr->def, nir_vec(b, comps, intr->def.num_components));
      }
      return true;
   }

   case nir_intrinsic_load_vulkan_descriptor: {
      nir_def *src = intr->src[0].ssa;
      if (src->num_components == intr->def.num_components) {
         nir_def_replace(&intr->def, src);
      } else {
         nir_def *c0 = nir_channel(b, src, 0);
         nir_def *comps[4] = { c0, nir_imm_int(b, 0), nir_imm_int(b, 0), nir_imm_int(b, 0) };
         nir_def_replace(&intr->def, nir_vec(b, comps, intr->def.num_components));
      }
      return true;
   }

   case nir_intrinsic_load_push_constant: {
      uint32_t base_dwords = (nir_intrinsic_base(intr) / 4u) + ctx->push_base_vec4 * 4u;
      nir_def *off_dwords = nir_ushr_imm(b, intr->src[0].ssa, 2);
      nir_def *load = nir_load_const_ir3(b, intr->def.num_components, intr->def.bit_size,
                                         off_dwords, .base = base_dwords);
      nir_def_replace(&intr->def, load);
      return true;
   }

   case nir_intrinsic_store_ssbo:
   case nir_intrinsic_load_ssbo:
   case nir_intrinsic_ssbo_atomic:
   case nir_intrinsic_ssbo_atomic_swap: {
      unsigned shift = nir_intrinsic_offset_shift(intr);
      if (shift > 0u) {
         unsigned off_idx = (intr->intrinsic == nir_intrinsic_store_ssbo) ? 2u : 1u;
         nir_def *byte_off = nir_ishl_imm(b, intr->src[off_idx].ssa, shift);
         nir_src_rewrite(&intr->src[off_idx], byte_off);
         nir_intrinsic_set_offset_shift(intr, 0u);
         return true;
      }
      return false;
   }

   default:
      return false;
   }
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_CreateComputePipelines(VkDevice _device,
                            VkPipelineCache pipelineCache,
                            uint32_t createInfoCount,
                            const VkComputePipelineCreateInfo *pCreateInfos,
                            const VkAllocationCallbacks *pAllocator,
                            VkPipeline *pPipelines)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   (void)pipelineCache;

   for (uint32_t i = 0u; i < createInfoCount; ++i) {
      pPipelines[i] = VK_NULL_HANDLE;
      const VkComputePipelineCreateInfo *ci = &pCreateInfos[i];
      VK_FROM_HANDLE(a510_pipeline_layout, pl, ci->layout);

      struct a510_pipeline *pipe =
         vk_object_zalloc(&dev->vk, pAllocator, sizeof(*pipe), VK_OBJECT_TYPE_PIPELINE);
      if (!pipe)
         return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
      pipe->layout = pl;

      const struct spirv_to_nir_options spirv_opts = {
         .environment = NIR_SPIRV_VULKAN,
         .ubo_addr_format = nir_address_format_32bit_index_offset,
         .ssbo_addr_format = nir_address_format_32bit_index_offset,
         .phys_ssbo_addr_format = nir_address_format_64bit_global,
         .push_const_addr_format = nir_address_format_logical,
         .shared_addr_format = nir_address_format_32bit_offset,
      };

      nir_shader *nir = NULL;
      VkResult vr = vk_pipeline_shader_stage_to_nir(
         &dev->vk, 0, &ci->stage, &spirv_opts,
         ir3_get_compiler_options(dev->compiler), NULL, &nir);
      if (vr != VK_SUCCESS || !nir) {
         vk_object_free(&dev->vk, pAllocator, pipe);
         return vr != VK_SUCCESS ? vr : vk_error(dev, VK_ERROR_INVALID_SHADER_NV);
      }

      pipe->local_size[0] = MAX2(nir->info.workgroup_size[0], 1u);
      pipe->local_size[1] = MAX2(nir->info.workgroup_size[1], 1u);
      pipe->local_size[2] = MAX2(nir->info.workgroup_size[2], 1u);

      /* Match Turnip/Freedreno bindful counts and standard NIR variable lowering. */
      nir->info.num_ubos = pl ? pl->num_ubos : 0u;
      nir->info.num_ssbos = pl ? pl->num_ssbos : 0u;
      nir->info.num_images = pl ? pl->num_images : 0u;

      NIR_PASS(_, nir, nir_lower_global_vars_to_local);
      NIR_PASS(_, nir, nir_split_var_copies);
      NIR_PASS(_, nir, nir_lower_vars_to_ssa);

      NIR_PASS(_, nir, nir_lower_system_values);
      nir_lower_compute_system_values_options csv_opts = { 0 };
      NIR_PASS(_, nir, nir_lower_compute_system_values, &csv_opts);

      /* CRITICAL: push constants use nir_address_format_32bit_offset in
       * nir_lower_explicit_io (matching tu_shader.cc), NEVER logical! */
      NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_push_const,
               nir_address_format_32bit_offset);
      NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_ubo | nir_var_mem_ssbo,
               nir_address_format_32bit_index_offset);
      NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_global,
               nir_address_format_64bit_global);
      NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_shared,
               nir_address_format_32bit_offset);

      uint32_t upload_unit = dev->compiler->const_upload_unit; /* 4 vec4s = 16 dwords on A510 */
      uint32_t push_vec4s = (pl && pl->push_const_size > 0u)
         ? align(DIV_ROUND_UP(pl->push_const_size, 16u), upload_unit)
         : 0u;
      if (push_vec4s > A510_MAX_PUSH_CONST_BYTES / 16u)
         push_vec4s = A510_MAX_PUSH_CONST_BYTES / 16u;
      uint32_t push_dwords = push_vec4s * 4u;
      pipe->push_const_base_vec4 = 0u;
      pipe->push_const_dwords = push_dwords;

      struct a510_lower_ctx lctx = {
         .layout = pl,
         .push_base_vec4 = pipe->push_const_base_vec4,
      };
      NIR_PASS(_, nir, nir_shader_intrinsics_pass, a510_lower_vulkan_intrinsics_cb,
               nir_metadata_control_flow, &lctx);
      (void)a510_lower_shader_tex_and_images(nir, pl);

      nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));

      struct ir3_shader_nir_options nir_opts = { 0 };
      ir3_finalize_nir(dev->compiler, &nir_opts, nir);

      struct ir3_shader_options sopts = {
         .api_wavesize = IR3_SINGLE_OR_DOUBLE,
         .real_wavesize = IR3_SINGLE_OR_DOUBLE,
         .push_consts_type = push_vec4s ? IR3_PUSH_CONSTS_PER_STAGE : IR3_PUSH_CONSTS_NONE,
         .push_consts_base = pipe->push_const_base_vec4 * 4u,
         .push_consts_dwords = push_dwords,
         .nir_options = nir_opts,
      };
      if (push_vec4s > 0u) {
         sopts.const_allocs.consts[IR3_CONST_ALLOC_PUSH_CONSTS].offset_vec4 = 0u;
         sopts.const_allocs.consts[IR3_CONST_ALLOC_PUSH_CONSTS].size_vec4 = push_vec4s;
         sopts.const_allocs.max_const_offset_vec4 = push_vec4s;
      }

      pipe->shader = ir3_shader_from_nir(dev->compiler, nir, &sopts);
      if (!pipe->shader) {
         vk_object_free(&dev->vk, pAllocator, pipe);
         return vk_error(dev, VK_ERROR_INVALID_SHADER_NV);
      }

      struct ir3_shader_key key = { 0 };
      pipe->variant = ir3_shader_create_variant(pipe->shader, &key, false);
      if (!pipe->variant || !pipe->variant->bin || pipe->variant->info.size == 0u) {
         if (pipe->variant)
            ralloc_free(pipe->variant);
         ir3_shader_destroy(pipe->shader);
         vk_object_free(&dev->vk, pAllocator, pipe);
         return vk_error(dev, VK_ERROR_INVALID_SHADER_NV);
      }

      /* ir3_shader_create_variant() already runs assemble_variant() and frees v->ir;
       * the assembled Adreno 510 binary lives directly in pipe->variant->bin. */
      pipe->shader_iova = a510_alloc_shader_binary(dev, pipe->variant->bin,
                                                   pipe->variant->info.size,
                                                   pipe->variant->instrlen * 128u,
                                                   &pipe->shader_bo);
      if (!pipe->shader_iova) {
         ralloc_free(pipe->variant);
         ir3_shader_destroy(pipe->shader);
         vk_object_free(&dev->vk, pAllocator, pipe);
         return vk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);
      }
      if (pipe->variant->constant_data && pipe->variant->constant_data_size > 0u) {
         pipe->shader_const_iova = a510_alloc_shader_binary(
            dev, pipe->variant->constant_data, pipe->variant->constant_data_size,
            pipe->variant->constant_data_size, &pipe->shader_const_bo);
      }

      pPipelines[i] = a510_pipeline_to_handle(pipe);
   }

   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
a510_DestroyPipeline(VkDevice _device, VkPipeline _pipeline, const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   VK_FROM_HANDLE(a510_pipeline, pipe, _pipeline);
   if (!pipe)
      return;
   bool has_owned_bo = pipe->shader_bo.handle || pipe->shader_const_bo.handle ||
                       pipe->vs_bo.handle || pipe->vs_const_bo.handle ||
                       pipe->fs_bo.handle || pipe->fs_const_bo.handle;
   if (has_owned_bo && dev->last_submitted_fence)
      (void)a510_device_wait_fence(dev, dev->last_submitted_fence, 2000000000ull);
   if (pipe->shader_bo.handle)
      (void)a510_knl_bo_free(&dev->knl, &pipe->shader_bo);
   if (pipe->shader_const_bo.handle)
      (void)a510_knl_bo_free(&dev->knl, &pipe->shader_const_bo);
   if (pipe->variant)
      ralloc_free(pipe->variant);
   if (pipe->shader)
      ir3_shader_destroy(pipe->shader);
   if (pipe->vs_bo.handle)
      (void)a510_knl_bo_free(&dev->knl, &pipe->vs_bo);
   if (pipe->vs_const_bo.handle)
      (void)a510_knl_bo_free(&dev->knl, &pipe->vs_const_bo);
   if (pipe->vs_variant)
      ralloc_free(pipe->vs_variant);
   if (pipe->vs_shader)
      ir3_shader_destroy(pipe->vs_shader);
   if (pipe->fs_bo.handle)
      (void)a510_knl_bo_free(&dev->knl, &pipe->fs_bo);
   if (pipe->fs_const_bo.handle)
      (void)a510_knl_bo_free(&dev->knl, &pipe->fs_const_bo);
   if (pipe->fs_variant)
      ralloc_free(pipe->fs_variant);
   if (pipe->fs_shader)
      ir3_shader_destroy(pipe->fs_shader);
   vk_object_free(&dev->vk, pAllocator, pipe);
}
