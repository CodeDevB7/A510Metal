/* SPDX-License-Identifier: MIT */
#include "a510_vk_private.h"

#include <math.h>
#include <string.h>

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/spirv/nir_spirv.h"
#include "ir3/ir3_nir.h"
#include "vk_alloc.h"
#include "vk_pipeline.h"
#include "vk_util.h"

/* ---------- Render Pass & Framebuffer ---------- */

VKAPI_ATTR VkResult VKAPI_CALL
a510_CreateRenderPass2(VkDevice _device,
                       const VkRenderPassCreateInfo2 *pCreateInfo,
                       const VkAllocationCallbacks *pAllocator,
                       VkRenderPass *pRenderPass)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   struct a510_render_pass *rp =
      vk_object_zalloc(&dev->vk, pAllocator, sizeof(*rp), VK_OBJECT_TYPE_RENDER_PASS);
   if (!rp)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);

   rp->attachment_count = MIN2(pCreateInfo->attachmentCount, A510_MAX_RP_ATTACHMENTS);
   for (uint32_t i = 0u; i < rp->attachment_count; ++i) {
      const VkAttachmentDescription2 *a = &pCreateInfo->pAttachments[i];
      rp->attachments[i].format = a->format;
      rp->attachments[i].load_op = a->loadOp;
      rp->attachments[i].store_op = a->storeOp;
      rp->attachments[i].stencil_load_op = a->stencilLoadOp;
      rp->attachments[i].stencil_store_op = a->stencilStoreOp;
   }

   rp->subpass_count = MIN2(pCreateInfo->subpassCount, A510_MAX_SUBPASSES);
   if (rp->subpass_count == 0u) {
      rp->subpass_count = 1u;
      rp->subpasses[0].color_count = 0u;
      rp->subpasses[0].depth_attachment = VK_ATTACHMENT_UNUSED;
   } else {
      for (uint32_t s = 0u; s < rp->subpass_count; ++s) {
         const VkSubpassDescription2 *sp = &pCreateInfo->pSubpasses[s];
         struct a510_rp_subpass *dst = &rp->subpasses[s];
         dst->color_count = MIN2(sp->colorAttachmentCount, A510_MAX_COLOR_ATTACHMENTS);
         for (uint32_t i = 0u; i < dst->color_count; ++i)
            dst->color_attachments[i] = sp->pColorAttachments[i].attachment;
         dst->depth_attachment = sp->pDepthStencilAttachment
                                    ? sp->pDepthStencilAttachment->attachment
                                    : VK_ATTACHMENT_UNUSED;
      }
   }
   rp->color_count = rp->subpasses[0].color_count;
   memcpy(rp->color_attachments, rp->subpasses[0].color_attachments, sizeof(rp->color_attachments));
   rp->depth_attachment = rp->subpasses[0].depth_attachment;

   *pRenderPass = a510_render_pass_to_handle(rp);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
a510_DestroyRenderPass(VkDevice _device, VkRenderPass _rp, const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   VK_FROM_HANDLE(a510_render_pass, rp, _rp);
   if (!rp)
      return;
   vk_object_free(&dev->vk, pAllocator, rp);
}

VKAPI_ATTR void VKAPI_CALL
a510_GetRenderAreaGranularity(VkDevice _device, VkRenderPass renderPass, VkExtent2D *pGranularity)
{
   (void)_device;
   (void)renderPass;
   *pGranularity = (VkExtent2D){ 1u, 1u };
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_CreateFramebuffer(VkDevice _device,
                       const VkFramebufferCreateInfo *pCreateInfo,
                       const VkAllocationCallbacks *pAllocator,
                       VkFramebuffer *pFramebuffer)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   struct a510_framebuffer *fb =
      vk_object_zalloc(&dev->vk, pAllocator, sizeof(*fb), VK_OBJECT_TYPE_FRAMEBUFFER);
   if (!fb)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);

   fb->width = MAX2(pCreateInfo->width, 1u);
   fb->height = MAX2(pCreateInfo->height, 1u);
   fb->layers = MAX2(pCreateInfo->layers, 1u);
   fb->attachment_count = MIN2(pCreateInfo->attachmentCount, A510_MAX_RP_ATTACHMENTS);
   if (!(pCreateInfo->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT) && pCreateInfo->pAttachments) {
      for (uint32_t i = 0u; i < fb->attachment_count; ++i) {
         VK_FROM_HANDLE(a510_image_view, iv, pCreateInfo->pAttachments[i]);
         fb->attachments[i] = iv;
      }
   }

   *pFramebuffer = a510_framebuffer_to_handle(fb);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
a510_DestroyFramebuffer(VkDevice _device, VkFramebuffer _fb, const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   VK_FROM_HANDLE(a510_framebuffer, fb, _fb);
   if (!fb)
      return;
   vk_object_free(&dev->vk, pAllocator, fb);
}

/* ---------- Graphics NIR Lowering & IR3 Compilation ---------- */

struct a510_gfx_lower_ctx {
   const struct a510_pipeline_layout *layout;
   uint32_t push_base_vec4;
};

static bool
a510_lower_gfx_intrinsics_cb(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   const struct a510_gfx_lower_ctx *ctx = (const struct a510_gfx_lower_ctx *)data;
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

static bool
a510_lower_tex_derefs_cb(nir_builder *b, nir_tex_instr *tex, void *data)
{
   const struct a510_pipeline_layout *pl = (const struct a510_pipeline_layout *)data;
   (void)b;
   bool progress = false;

   int tex_idx = nir_tex_instr_src_index(tex, nir_tex_src_texture_deref);
   if (tex_idx >= 0) {
      nir_deref_instr *deref = nir_src_as_deref(tex->src[tex_idx].src);
      nir_variable *var = deref ? nir_deref_instr_get_variable(deref) : NULL;
      uint32_t slot = 0u;
      if (var && pl && var->data.descriptor_set < A510_MAX_SETS &&
          var->data.binding < A510_MAX_BINDINGS_PER_SET) {
         int8_t s = pl->tex_slot[var->data.descriptor_set][var->data.binding];
         if (s >= 0)
            slot = (uint32_t)s;
      }
      uint32_t arr_const = 0u;
      nir_def *arr_dyn = NULL;
      if (deref && deref->deref_type == nir_deref_type_array) {
         if (nir_src_is_const(deref->arr.index))
            arr_const = nir_src_as_uint(deref->arr.index);
         else
            arr_dyn = deref->arr.index.ssa;
      }
      tex->texture_index = slot + arr_const;
      nir_tex_instr_remove_src(tex, (unsigned)tex_idx);
      if (arr_dyn)
         nir_tex_instr_add_src(tex, nir_tex_src_texture_offset, arr_dyn);
      progress = true;
   }

   int samp_idx = nir_tex_instr_src_index(tex, nir_tex_src_sampler_deref);
   if (samp_idx >= 0) {
      nir_deref_instr *deref = nir_src_as_deref(tex->src[samp_idx].src);
      nir_variable *var = deref ? nir_deref_instr_get_variable(deref) : NULL;
      uint32_t slot = 0u;
      if (var && pl && var->data.descriptor_set < A510_MAX_SETS &&
          var->data.binding < A510_MAX_BINDINGS_PER_SET) {
         int8_t s = pl->samp_slot[var->data.descriptor_set][var->data.binding];
         if (s >= 0)
            slot = (uint32_t)s;
      }
      uint32_t arr_const = 0u;
      nir_def *arr_dyn = NULL;
      if (deref && deref->deref_type == nir_deref_type_array) {
         if (nir_src_is_const(deref->arr.index))
            arr_const = nir_src_as_uint(deref->arr.index);
         else
            arr_dyn = deref->arr.index.ssa;
      }
      tex->sampler_index = slot + arr_const;
      nir_tex_instr_remove_src(tex, (unsigned)samp_idx);
      if (arr_dyn)
         nir_tex_instr_add_src(tex, nir_tex_src_sampler_offset, arr_dyn);
      progress = true;
   }

   return progress;
}

struct a510_image_lower_ctx {
   const struct a510_pipeline_layout *layout;
   bool uses_input_attachment;
};

static bool
a510_lower_image_derefs_cb(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   struct a510_image_lower_ctx *ctx = (struct a510_image_lower_ctx *)data;
   const struct a510_pipeline_layout *pl = ctx->layout;
   switch (intr->intrinsic) {
   case nir_intrinsic_image_deref_load:
   case nir_intrinsic_image_deref_store:
   case nir_intrinsic_image_deref_atomic:
   case nir_intrinsic_image_deref_atomic_swap:
   case nir_intrinsic_image_deref_size:
   case nir_intrinsic_image_deref_samples: {
      nir_deref_instr *deref = nir_src_as_deref(intr->src[0]);
      nir_variable *var = deref ? nir_deref_instr_get_variable(deref) : NULL;

      /* Metal FramebufferFetch ([[color(n)]]) lowers via metal2vulkan to a
       * VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT (Dim::SubpassData OpImageRead).
       * Lower directly to a 2D txf (isam) at ivec2(gl_FragCoord.xy) + offset
       * reading the linear color attachment bound in SB4_FS_TEX. */
      if (intr->intrinsic == nir_intrinsic_image_deref_load &&
          deref && glsl_type_is_image(deref->type)) {
         enum glsl_sampler_dim dim = glsl_get_sampler_dim(deref->type);
         if (dim == GLSL_SAMPLER_DIM_SUBPASS || dim == GLSL_SAMPLER_DIM_SUBPASS_MS) {
            uint32_t slot = 0u;
            if (var && pl && var->data.descriptor_set < A510_MAX_SETS &&
                var->data.binding < A510_MAX_BINDINGS_PER_SET) {
               int8_t s = pl->tex_slot[var->data.descriptor_set][var->data.binding];
               if (s >= 0)
                  slot = (uint32_t)s;
            }
            b->cursor = nir_before_instr(&intr->instr);
            nir_def *fc = nir_f2i32(b, nir_trim_vector(b, nir_load_frag_coord(b), 2));
            nir_def *off = nir_trim_vector(b, intr->src[1].ssa, 2);
            nir_def *coord = nir_iadd(b, fc, off);

            nir_alu_type raw_dt =
               nir_get_nir_type_for_glsl_base_type(glsl_get_sampler_result_type(deref->type));
            nir_alu_type base_dt = nir_alu_type_get_base_type(raw_dt);
            if (base_dt != nir_type_float && base_dt != nir_type_int && base_dt != nir_type_uint)
               base_dt = nir_type_float;

            nir_tex_instr *tex = nir_tex_instr_create(b->shader, 2);
            tex->op = nir_texop_txf;
            tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
            tex->is_array = false;
            tex->is_shadow = false;
            tex->coord_components = 2;
            tex->texture_index = slot;
            tex->sampler_index = 0u;
            tex->can_speculate = false;
            tex->dest_type = base_dt | 32;
            tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, coord);
            tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_lod, nir_imm_int(b, 0));

            nir_def_init(&tex->instr, &tex->def, 4, 32);
            nir_builder_instr_insert(b, &tex->instr);

            nir_def *res = &tex->def;
            if (intr->def.num_components < 4)
               res = nir_trim_vector(b, res, intr->def.num_components);
            if (intr->def.bit_size == 16) {
               if (base_dt == nir_type_float)
                  res = nir_f2f16(b, res);
               else if (base_dt == nir_type_int)
                  res = nir_i2i16(b, res);
               else
                  res = nir_u2u16(b, res);
            }
            nir_def_replace(&intr->def, res);
            ctx->uses_input_attachment = true;
            return true;
         }
      }

      uint32_t slot = 0u;
      if (var && pl && var->data.descriptor_set < A510_MAX_SETS &&
          var->data.binding < A510_MAX_BINDINGS_PER_SET) {
         int8_t s = pl->image_slot[var->data.descriptor_set][var->data.binding];
         if (s >= 0)
            slot = (uint32_t)s;
      }
      b->cursor = nir_before_instr(&intr->instr);
      nir_def *img_idx = nir_imm_int(b, (int)slot);
      if (deref && deref->deref_type == nir_deref_type_array)
         img_idx = nir_iadd_imm(b, deref->arr.index.ssa, slot);
      nir_rewrite_image_intrinsic(intr, img_idx, nir_image_intrinsic_type_default);
      return true;
   }
   default:
      return false;
   }
}

bool
a510_lower_shader_tex_and_images(struct nir_shader *nir,
                                 const struct a510_pipeline_layout *pl)
{
   NIR_PASS(_, nir, nir_shader_tex_pass, a510_lower_tex_derefs_cb,
            nir_metadata_control_flow, (void *)pl);
   struct a510_image_lower_ctx ictx = {
      .layout = pl,
      .uses_input_attachment = false,
   };
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, a510_lower_image_derefs_cb,
            nir_metadata_control_flow, &ictx);
   return ictx.uses_input_attachment;
}

static VkResult
a510_compile_graphics_stage(struct a510_device *dev,
                            const VkPipelineShaderStageCreateInfo *stage_ci,
                            const struct a510_pipeline_layout *pl,
                            struct ir3_shader **out_shader,
                            struct ir3_shader_variant **out_variant,
                            A510KnlBo *out_bo,
                            uint64_t *out_iova,
                            A510KnlBo *out_const_bo,
                            uint64_t *out_const_iova,
                            uint32_t *out_push_dwords,
                            bool *out_uses_input_attachment)
{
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
      &dev->vk, 0, stage_ci, &spirv_opts,
      ir3_get_compiler_options(dev->compiler), NULL, &nir);
   if (vr != VK_SUCCESS || !nir)
      return vr != VK_SUCCESS ? vr : vk_error(dev, VK_ERROR_INVALID_SHADER_NV);

   nir->info.num_ubos = pl ? pl->num_ubos : 0u;
   nir->info.num_ssbos = pl ? pl->num_ssbos : 0u;
   nir->info.num_images = pl ? pl->num_images : 0u;

   NIR_PASS(_, nir, nir_lower_global_vars_to_local);
   NIR_PASS(_, nir, nir_split_var_copies);
   NIR_PASS(_, nir, nir_lower_vars_to_ssa);
   NIR_PASS(_, nir, nir_lower_system_values);

   ir3_nir_lower_io_vars_to_temporaries(nir);
   nir_assign_io_var_locations(nir, nir_var_shader_in);
   nir_assign_io_var_locations(nir, nir_var_shader_out);
   ir3_nir_lower_io(nir);

   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_push_const,
            nir_address_format_32bit_offset);
   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_ubo | nir_var_mem_ssbo,
            nir_address_format_32bit_index_offset);
   NIR_PASS(_, nir, nir_lower_explicit_io, nir_var_mem_global,
            nir_address_format_64bit_global);

   uint32_t upload_unit = dev->compiler->const_upload_unit; /* 4 vec4s on A510 */
   uint32_t push_vec4s = (pl && pl->push_const_size > 0u)
      ? align(DIV_ROUND_UP(pl->push_const_size, 16u), upload_unit)
      : 0u;
   if (push_vec4s > A510_MAX_PUSH_CONST_BYTES / 16u)
      push_vec4s = A510_MAX_PUSH_CONST_BYTES / 16u;
   uint32_t push_dwords = push_vec4s * 4u;
   *out_push_dwords = push_dwords;

   struct a510_gfx_lower_ctx lctx = {
      .layout = pl,
      .push_base_vec4 = 0u,
   };
   NIR_PASS(_, nir, nir_shader_intrinsics_pass, a510_lower_gfx_intrinsics_cb,
            nir_metadata_control_flow, &lctx);
   bool uses_ia = a510_lower_shader_tex_and_images(nir, pl);
   if (out_uses_input_attachment)
      *out_uses_input_attachment = uses_ia;

   nir_shader_gather_info(nir, nir_shader_get_entrypoint(nir));

   struct ir3_shader_nir_options nir_opts = { 0 };
   ir3_finalize_nir(dev->compiler, &nir_opts, nir);

   struct ir3_shader_options sopts = {
      .api_wavesize = IR3_SINGLE_OR_DOUBLE,
      .real_wavesize = IR3_SINGLE_OR_DOUBLE,
      .push_consts_type = push_vec4s ? IR3_PUSH_CONSTS_PER_STAGE : IR3_PUSH_CONSTS_NONE,
      .push_consts_base = 0u,
      .push_consts_dwords = push_dwords,
      .nir_options = nir_opts,
   };
   if (push_vec4s > 0u) {
      sopts.const_allocs.consts[IR3_CONST_ALLOC_PUSH_CONSTS].offset_vec4 = 0u;
      sopts.const_allocs.consts[IR3_CONST_ALLOC_PUSH_CONSTS].size_vec4 = push_vec4s;
      sopts.const_allocs.max_const_offset_vec4 = push_vec4s;
   }

   struct ir3_shader *sh = ir3_shader_from_nir(dev->compiler, nir, &sopts);
   if (!sh)
      return vk_error(dev, VK_ERROR_INVALID_SHADER_NV);

   struct ir3_shader_key key = { 0 };
   struct ir3_shader_variant *v = ir3_shader_create_variant(sh, &key, false);
   if (!v || !v->bin || v->info.size == 0u) {
      if (v) ralloc_free(v);
      ir3_shader_destroy(sh);
      return vk_error(dev, VK_ERROR_INVALID_SHADER_NV);
   }

   uint64_t sh_iova = a510_alloc_shader_binary(dev, v->bin, v->info.size,
                                               v->instrlen * 128u, out_bo);
   if (!sh_iova) {
      ralloc_free(v);
      ir3_shader_destroy(sh);
      return vk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);
   }

   *out_shader = sh;
   *out_variant = v;
   *out_iova = sh_iova;
   if (out_const_bo)
      memset(out_const_bo, 0, sizeof(*out_const_bo));
   if (out_const_iova)
      *out_const_iova = 0ull;
   if (v->constant_data && v->constant_data_size > 0u && out_const_bo && out_const_iova) {
      *out_const_iova = a510_alloc_shader_binary(dev, v->constant_data, v->constant_data_size,
                                                 v->constant_data_size, out_const_bo);
   }
   return VK_SUCCESS;
}

/* ---------- Fixed-Function State Translation ---------- */

static enum pc_di_primtype
a510_prim_type(VkPrimitiveTopology t)
{
   switch (t) {
   case VK_PRIMITIVE_TOPOLOGY_POINT_LIST:     return DI_PT_POINTLIST;
   case VK_PRIMITIVE_TOPOLOGY_LINE_LIST:      return DI_PT_LINELIST;
   case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP:     return DI_PT_LINESTRIP;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP: return DI_PT_TRISTRIP;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN:   return DI_PT_TRIFAN;
   case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST:
   default:                                   return DI_PT_TRILIST;
   }
}

static enum a3xx_rb_blend_opcode
a510_blend_op(VkBlendOp op)
{
   switch (op) {
   case VK_BLEND_OP_SUBTRACT:         return BLEND_SRC_MINUS_DST;
   case VK_BLEND_OP_REVERSE_SUBTRACT: return BLEND_DST_MINUS_SRC;
   case VK_BLEND_OP_MIN:              return BLEND_MIN_DST_SRC;
   case VK_BLEND_OP_MAX:              return BLEND_MAX_DST_SRC;
   case VK_BLEND_OP_ADD:
   default:                           return BLEND_DST_PLUS_SRC;
   }
}

static enum adreno_rb_blend_factor
a510_blend_factor(VkBlendFactor f)
{
   switch (f) {
   case VK_BLEND_FACTOR_ZERO:                     return FACTOR_ZERO;
   case VK_BLEND_FACTOR_ONE:                      return FACTOR_ONE;
   case VK_BLEND_FACTOR_SRC_COLOR:                return FACTOR_SRC_COLOR;
   case VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR:      return FACTOR_ONE_MINUS_SRC_COLOR;
   case VK_BLEND_FACTOR_DST_COLOR:                return FACTOR_DST_COLOR;
   case VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR:      return FACTOR_ONE_MINUS_DST_COLOR;
   case VK_BLEND_FACTOR_SRC_ALPHA:                return FACTOR_SRC_ALPHA;
   case VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA:      return FACTOR_ONE_MINUS_SRC_ALPHA;
   case VK_BLEND_FACTOR_DST_ALPHA:                return FACTOR_DST_ALPHA;
   case VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA:      return FACTOR_ONE_MINUS_DST_ALPHA;
   case VK_BLEND_FACTOR_CONSTANT_COLOR:           return FACTOR_CONSTANT_COLOR;
   case VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR: return FACTOR_ONE_MINUS_CONSTANT_COLOR;
   case VK_BLEND_FACTOR_CONSTANT_ALPHA:           return FACTOR_CONSTANT_ALPHA;
   case VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA: return FACTOR_ONE_MINUS_CONSTANT_ALPHA;
   case VK_BLEND_FACTOR_SRC_ALPHA_SATURATE:       return FACTOR_SRC_ALPHA_SATURATE;
   case VK_BLEND_FACTOR_SRC1_COLOR:               return FACTOR_SRC1_COLOR;
   case VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR:     return FACTOR_ONE_MINUS_SRC1_COLOR;
   case VK_BLEND_FACTOR_SRC1_ALPHA:               return FACTOR_SRC1_ALPHA;
   case VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA:     return FACTOR_ONE_MINUS_SRC1_ALPHA;
   default:                                       return FACTOR_ONE;
   }
}

static enum adreno_stencil_op
a510_stencil_op(VkStencilOp op)
{
   switch (op) {
   case VK_STENCIL_OP_ZERO:                return STENCIL_ZERO;
   case VK_STENCIL_OP_REPLACE:             return STENCIL_REPLACE;
   case VK_STENCIL_OP_INCREMENT_AND_CLAMP: return STENCIL_INCR_CLAMP;
   case VK_STENCIL_OP_DECREMENT_AND_CLAMP: return STENCIL_DECR_CLAMP;
   case VK_STENCIL_OP_INVERT:              return STENCIL_INVERT;
   case VK_STENCIL_OP_INCREMENT_AND_WRAP:  return STENCIL_INCR_WRAP;
   case VK_STENCIL_OP_DECREMENT_AND_WRAP:  return STENCIL_DECR_WRAP;
   case VK_STENCIL_OP_KEEP:
   default:                                return STENCIL_KEEP;
   }
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_CreateGraphicsPipelines(VkDevice _device,
                             VkPipelineCache pipelineCache,
                             uint32_t createInfoCount,
                             const VkGraphicsPipelineCreateInfo *pCreateInfos,
                             const VkAllocationCallbacks *pAllocator,
                             VkPipeline *pPipelines)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   (void)pipelineCache;

   for (uint32_t i = 0u; i < createInfoCount; ++i) {
      pPipelines[i] = VK_NULL_HANDLE;
      const VkGraphicsPipelineCreateInfo *ci = &pCreateInfos[i];
      VK_FROM_HANDLE(a510_pipeline_layout, pl, ci->layout);

      struct a510_pipeline *pipe =
         vk_object_zalloc(&dev->vk, pAllocator, sizeof(*pipe), VK_OBJECT_TYPE_PIPELINE);
      if (!pipe)
         return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
      pipe->is_graphics = true;
      pipe->layout = pl;
      pipe->prim_type = DI_PT_TRILIST;
      pipe->sample_mask = 0xffffu;

      const VkPipelineShaderStageCreateInfo *vs_ci = NULL;
      const VkPipelineShaderStageCreateInfo *fs_ci = NULL;
      for (uint32_t s = 0u; s < ci->stageCount; ++s) {
         if (ci->pStages[s].stage == VK_SHADER_STAGE_VERTEX_BIT)
            vs_ci = &ci->pStages[s];
         else if (ci->pStages[s].stage == VK_SHADER_STAGE_FRAGMENT_BIT)
            fs_ci = &ci->pStages[s];
      }
      if (!vs_ci) {
         vk_object_free(&dev->vk, pAllocator, pipe);
         return vk_error(dev, VK_ERROR_INVALID_SHADER_NV);
      }

      VkResult vr = a510_compile_graphics_stage(
         dev, vs_ci, pl, &pipe->vs_shader, &pipe->vs_variant, &pipe->vs_bo, &pipe->vs_iova,
         &pipe->vs_const_bo, &pipe->vs_const_iova, &pipe->vs_push_dwords, NULL);
      if (vr != VK_SUCCESS) {
         vk_object_free(&dev->vk, pAllocator, pipe);
         return vr;
      }

      if (fs_ci) {
         vr = a510_compile_graphics_stage(
            dev, fs_ci, pl, &pipe->fs_shader, &pipe->fs_variant, &pipe->fs_bo, &pipe->fs_iova,
            &pipe->fs_const_bo, &pipe->fs_const_iova, &pipe->fs_push_dwords, &pipe->uses_input_attachment);
         if (vr != VK_SUCCESS) {
            if (pipe->vs_bo.handle)
               (void)a510_knl_bo_free(&dev->knl, &pipe->vs_bo);
            if (pipe->vs_const_bo.handle)
               (void)a510_knl_bo_free(&dev->knl, &pipe->vs_const_bo);
            ralloc_free(pipe->vs_variant);
            ir3_shader_destroy(pipe->vs_shader);
            vk_object_free(&dev->vk, pAllocator, pipe);
            return vr;
         }
      }

      /* Vertex input state */
      if (ci->pVertexInputState) {
         const VkPipelineVertexInputStateCreateInfo *vi = ci->pVertexInputState;
         pipe->vb_count = MIN2(vi->vertexBindingDescriptionCount, A510_MAX_VERTEX_BINDINGS);
         for (uint32_t b = 0u; b < pipe->vb_count; ++b) {
            pipe->vbs[b].binding = vi->pVertexBindingDescriptions[b].binding;
            pipe->vbs[b].stride = vi->pVertexBindingDescriptions[b].stride;
            pipe->vbs[b].input_rate = vi->pVertexBindingDescriptions[b].inputRate;
         }
         pipe->va_count = MIN2(vi->vertexAttributeDescriptionCount, A510_MAX_VERTEX_ATTRIBS);
         for (uint32_t a = 0u; a < pipe->va_count; ++a) {
            pipe->vas[a].location = vi->pVertexAttributeDescriptions[a].location;
            pipe->vas[a].binding = vi->pVertexAttributeDescriptions[a].binding;
            pipe->vas[a].format = vi->pVertexAttributeDescriptions[a].format;
            pipe->vas[a].offset = vi->pVertexAttributeDescriptions[a].offset;
         }
      }

      /* Input assembly */
      if (ci->pInputAssemblyState) {
         pipe->prim_type = a510_prim_type(ci->pInputAssemblyState->topology);
         pipe->primitive_restart = ci->pInputAssemblyState->primitiveRestartEnable;
      }

      /* Rasterization state */
      pipe->gras_su_cntl = A5XX_GRAS_SU_CNTL_LINEHALFWIDTH(0.5f) |
                           A5XX_GRAS_SU_CNTL_LINE_MODE(BRESENHAM);
      pipe->pc_raster_cntl = A5XX_PC_RASTER_CNTL_POLYMODE_FRONT_PTYPE(PC_DRAW_TRIANGLES) |
                             A5XX_PC_RASTER_CNTL_POLYMODE_BACK_PTYPE(PC_DRAW_TRIANGLES);
      pipe->pc_primitive_cntl = 0u;
      /* Vulkan uses [0, 1] depth clip space -> ZERO_GB_SCALE_Z (matches fd5_rasterizer.c clip_halfz) */
      pipe->gras_cl_cntl = A5XX_GRAS_CL_CNTL_ZERO_GB_SCALE_Z;

      if (ci->pRasterizationState) {
         const VkPipelineRasterizationStateCreateInfo *rs = ci->pRasterizationState;
         pipe->rasterizer_discard = rs->rasterizerDiscardEnable;
         float lw = rs->lineWidth > 0.0f ? rs->lineWidth : 1.0f;
         pipe->gras_su_cntl = A5XX_GRAS_SU_CNTL_LINEHALFWIDTH(lw * 0.5f) |
                              A5XX_GRAS_SU_CNTL_LINE_MODE(BRESENHAM);
         if (rs->cullMode & VK_CULL_MODE_FRONT_BIT)
            pipe->gras_su_cntl |= A5XX_GRAS_SU_CNTL_CULL_FRONT;
         if (rs->cullMode & VK_CULL_MODE_BACK_BIT)
            pipe->gras_su_cntl |= A5XX_GRAS_SU_CNTL_CULL_BACK;
         if (rs->frontFace == VK_FRONT_FACE_CLOCKWISE)
            pipe->gras_su_cntl |= A5XX_GRAS_SU_CNTL_FRONT_CW;
         if (rs->depthBiasEnable)
            pipe->gras_su_cntl |= A5XX_GRAS_SU_CNTL_POLY_OFFSET;
      }

      /* Depth / stencil state */
      pipe->rb_depth_cntl = A5XX_RB_DEPTH_CNTL_ZFUNC(FUNC_ALWAYS);
      if (ci->pDepthStencilState) {
         const VkPipelineDepthStencilStateCreateInfo *ds = ci->pDepthStencilState;
         pipe->rb_depth_cntl = A5XX_RB_DEPTH_CNTL_ZFUNC((enum adreno_compare_func)ds->depthCompareOp);
         if (ds->depthTestEnable)
            pipe->rb_depth_cntl |= A5XX_RB_DEPTH_CNTL_Z_TEST_ENABLE | A5XX_RB_DEPTH_CNTL_Z_READ_ENABLE;
         if (ds->depthWriteEnable)
            pipe->rb_depth_cntl |= A5XX_RB_DEPTH_CNTL_Z_WRITE_ENABLE;
         if (ds->stencilTestEnable) {
            const VkStencilOpState *f = &ds->front;
            const VkStencilOpState *bk = &ds->back;
            pipe->rb_stencil_control =
               A5XX_RB_STENCIL_CONTROL_STENCIL_READ |
               A5XX_RB_STENCIL_CONTROL_STENCIL_ENABLE |
               A5XX_RB_STENCIL_CONTROL_STENCIL_ENABLE_BF |
               A5XX_RB_STENCIL_CONTROL_FUNC((enum adreno_compare_func)f->compareOp) |
               A5XX_RB_STENCIL_CONTROL_FAIL(a510_stencil_op(f->failOp)) |
               A5XX_RB_STENCIL_CONTROL_ZPASS(a510_stencil_op(f->passOp)) |
               A5XX_RB_STENCIL_CONTROL_ZFAIL(a510_stencil_op(f->depthFailOp)) |
               A5XX_RB_STENCIL_CONTROL_FUNC_BF((enum adreno_compare_func)bk->compareOp) |
               A5XX_RB_STENCIL_CONTROL_FAIL_BF(a510_stencil_op(bk->failOp)) |
               A5XX_RB_STENCIL_CONTROL_ZPASS_BF(a510_stencil_op(bk->passOp)) |
               A5XX_RB_STENCIL_CONTROL_ZFAIL_BF(a510_stencil_op(bk->depthFailOp));
            pipe->rb_stencilrefmask =
               A5XX_RB_STENCILREFMASK_STENCILREF(f->reference & 0xFFu) |
               A5XX_RB_STENCILREFMASK_STENCILMASK(f->compareMask & 0xFFu) |
               A5XX_RB_STENCILREFMASK_STENCILWRITEMASK(f->writeMask & 0xFFu);
            pipe->rb_stencilrefmask_bf =
               A5XX_RB_STENCILREFMASK_BF_STENCILREF(bk->reference & 0xFFu) |
               A5XX_RB_STENCILREFMASK_BF_STENCILMASK(bk->compareMask & 0xFFu) |
               A5XX_RB_STENCILREFMASK_BF_STENCILWRITEMASK(bk->writeMask & 0xFFu);
         }
      }

      /* Color blend state */
      uint32_t mrt_blend = 0u;
      for (uint32_t c = 0u; c < A510_MAX_COLOR_ATTACHMENTS; ++c) {
         pipe->rb_mrt_control[c] = A5XX_RB_MRT_CONTROL_ROP_CODE(ROP_COPY) |
                                   A5XX_RB_MRT_CONTROL_COMPONENT_ENABLE(0xFu);
         pipe->rb_mrt_blend_control[c] =
            A5XX_RB_MRT_BLEND_CONTROL_RGB_SRC_FACTOR(FACTOR_ONE) |
            A5XX_RB_MRT_BLEND_CONTROL_RGB_BLEND_OPCODE(BLEND_DST_PLUS_SRC) |
            A5XX_RB_MRT_BLEND_CONTROL_RGB_DEST_FACTOR(FACTOR_ZERO) |
            A5XX_RB_MRT_BLEND_CONTROL_ALPHA_SRC_FACTOR(FACTOR_ONE) |
            A5XX_RB_MRT_BLEND_CONTROL_ALPHA_BLEND_OPCODE(BLEND_DST_PLUS_SRC) |
            A5XX_RB_MRT_BLEND_CONTROL_ALPHA_DEST_FACTOR(FACTOR_ZERO);
      }
      if (ci->pColorBlendState) {
         const VkPipelineColorBlendStateCreateInfo *cb = ci->pColorBlendState;
         for (uint32_t c = 0u; c < MIN2(cb->attachmentCount, A510_MAX_COLOR_ATTACHMENTS); ++c) {
            const VkPipelineColorBlendAttachmentState *att = &cb->pAttachments[c];
            pipe->rb_mrt_control[c] =
               A5XX_RB_MRT_CONTROL_ROP_CODE(ROP_COPY) |
               A5XX_RB_MRT_CONTROL_COMPONENT_ENABLE(att->colorWriteMask & 0xFu);
            if (att->blendEnable) {
               pipe->rb_mrt_control[c] |= A5XX_RB_MRT_CONTROL_BLEND | A5XX_RB_MRT_CONTROL_BLEND2;
               mrt_blend |= (1u << c);
            }
            pipe->rb_mrt_blend_control[c] =
               A5XX_RB_MRT_BLEND_CONTROL_RGB_SRC_FACTOR(a510_blend_factor(att->srcColorBlendFactor)) |
               A5XX_RB_MRT_BLEND_CONTROL_RGB_BLEND_OPCODE(a510_blend_op(att->colorBlendOp)) |
               A5XX_RB_MRT_BLEND_CONTROL_RGB_DEST_FACTOR(a510_blend_factor(att->dstColorBlendFactor)) |
               A5XX_RB_MRT_BLEND_CONTROL_ALPHA_SRC_FACTOR(a510_blend_factor(att->srcAlphaBlendFactor)) |
               A5XX_RB_MRT_BLEND_CONTROL_ALPHA_BLEND_OPCODE(a510_blend_op(att->alphaBlendOp)) |
               A5XX_RB_MRT_BLEND_CONTROL_ALPHA_DEST_FACTOR(a510_blend_factor(att->dstAlphaBlendFactor));
         }
         memcpy(pipe->static_blend_constants, cb->blendConstants, sizeof(pipe->static_blend_constants));
      }
      pipe->rb_blend_cntl = A5XX_RB_BLEND_CNTL_ENABLE_BLEND(mrt_blend) |
                            A5XX_RB_BLEND_CNTL_INDEPENDENT_BLEND;
      pipe->sp_blend_cntl = A5XX_SP_BLEND_CNTL_ENABLE_BLEND(mrt_blend) |
                            A5XX_SP_BLEND_CNTL_UNK8;

      /* Dynamic state */
      if (ci->pDynamicState) {
         for (uint32_t d = 0u; d < ci->pDynamicState->dynamicStateCount; ++d) {
            VkDynamicState ds = ci->pDynamicState->pDynamicStates[d];
            if (ds == VK_DYNAMIC_STATE_VIEWPORT) pipe->dynamic_viewport = true;
            else if (ds == VK_DYNAMIC_STATE_SCISSOR) pipe->dynamic_scissor = true;
            else if (ds == VK_DYNAMIC_STATE_BLEND_CONSTANTS) pipe->dynamic_blend_constants = true;
            else if (ds == VK_DYNAMIC_STATE_STENCIL_REFERENCE) pipe->dynamic_stencil_reference = true;
         }
      }
      if (ci->pViewportState) {
         if (!pipe->dynamic_viewport && ci->pViewportState->viewportCount > 0u && ci->pViewportState->pViewports) {
            pipe->has_static_viewport = true;
            pipe->static_viewport = ci->pViewportState->pViewports[0];
         }
         if (!pipe->dynamic_scissor && ci->pViewportState->scissorCount > 0u && ci->pViewportState->pScissors) {
            pipe->has_static_scissor = true;
            pipe->static_scissor = ci->pViewportState->pScissors[0];
         }
      }

      pPipelines[i] = a510_pipeline_to_handle(pipe);
   }

   return VK_SUCCESS;
}

/* ---------- Hardware Restore & Sysmem Render Pass Emission ---------- */

void
a510_emit_restore_state(struct a510_cmd_buffer *cmd)
{
   A510IbWriter *ib = &cmd->ib;

   a510_ib_pkt7(ib, CP_SET_RENDER_MODE, 5u);
   a510_ib_push(ib, CP_SET_RENDER_MODE_0_MODE(BYPASS));
   a510_ib_push(ib, 0u);
   a510_ib_push(ib, 0u);
   a510_ib_push(ib, 0u);
   a510_ib_push(ib, 0u);

   a510_emit_uche_invalidate(ib);
   a510_ib_pkt7(ib, CP_WAIT_FOR_IDLE, 0u);

   a510_ib_pkt4(ib, REG_A5XX_HLSQ_UPDATE_CNTL, 1u);
   a510_ib_push(ib, 0x000fffffu);

   a510_ib_pkt4(ib, REG_A5XX_PC_RESTART_INDEX, 1u);
   a510_ib_push(ib, 0xffffffffu);

   a510_ib_pkt4(ib, REG_A5XX_PC_RASTER_CNTL, 1u);
   a510_ib_push(ib, 0x00000012u);

   a510_ib_pkt4(ib, REG_A5XX_GRAS_SU_POINT_MINMAX, 2u);
   a510_ib_push(ib, A5XX_GRAS_SU_POINT_MINMAX_MIN(1.0f) | A5XX_GRAS_SU_POINT_MINMAX_MAX(4092.0f));
   a510_ib_push(ib, A5XX_GRAS_SU_POINT_SIZE(0.5f));

   a510_ib_pkt4(ib, REG_A5XX_GRAS_SU_CONSERVATIVE_RAS_CNTL, 1u);
   a510_ib_push(ib, 0u);
   a510_ib_pkt4(ib, REG_A5XX_GRAS_SC_SCREEN_SCISSOR_CNTL, 1u);
   a510_ib_push(ib, 0u);
   a510_ib_pkt4(ib, REG_A5XX_SP_VS_CONFIG_MAX_CONST, 2u);
   a510_ib_push(ib, 0u);
   a510_ib_push(ib, 0u);
   a510_ib_pkt4(ib, REG_A5XX_UNKNOWN_E292, 2u);
   a510_ib_push(ib, 0u);
   a510_ib_push(ib, 0u);
   a510_ib_pkt4(ib, REG_A5XX_RB_MODE_CNTL, 1u);
   a510_ib_push(ib, 0x00000044u);
   a510_ib_pkt4(ib, REG_A5XX_RB_DBG_ECO_CNTL, 1u);
   a510_ib_push(ib, 0x00100000u);
   a510_ib_pkt4(ib, REG_A5XX_VFD_MODE_CNTL, 1u);
   a510_ib_push(ib, 0u);
   a510_ib_pkt4(ib, REG_A5XX_PC_MODE_CNTL, 1u);
   a510_ib_push(ib, 0x0000001fu);
   a510_ib_pkt4(ib, REG_A5XX_SP_MODE_CNTL, 1u);
   a510_ib_push(ib, 0x0000001eu);
   a510_ib_pkt4(ib, REG_A5XX_SP_DBG_ECO_CNTL, 1u);
   a510_ib_push(ib, 0x42000800u); /* preserve A510 bit 25 erratum */
   a510_ib_pkt4(ib, REG_A5XX_TPL1_MODE_CNTL, 1u);
   a510_ib_push(ib, 0x000004c4u); /* A510 HBB=14 */
   a510_ib_pkt4(ib, REG_A5XX_HLSQ_TIMEOUT_THRESHOLD_0, 2u);
   a510_ib_push(ib, 0x00000080u);
   a510_ib_push(ib, 0u);
   a510_ib_pkt4(ib, REG_A5XX_VPC_DBG_ECO_CNTL, 1u);
   a510_ib_push(ib, 0x00000400u);
   a510_ib_pkt4(ib, REG_A5XX_HLSQ_MODE_CNTL, 1u);
   a510_ib_push(ib, 0x00000001u);
   a510_ib_pkt4(ib, REG_A5XX_VPC_MODE_CNTL, 1u);
   a510_ib_push(ib, 0u);

   a510_ib_pkt7(ib, CP_SET_DRAW_STATE, 3u);
   a510_ib_push(ib, CP_SET_DRAW_STATE__0_COUNT(0u) |
                    CP_SET_DRAW_STATE__0_DISABLE_ALL_GROUPS |
                    CP_SET_DRAW_STATE__0_GROUP_ID(0u));
   a510_ib_push(ib, 0u);
   a510_ib_push(ib, 0u);

   a510_ib_pkt4(ib, REG_A5XX_GRAS_SC_BIN_CNTL, 1u);
   a510_ib_push(ib, 0u);
   a510_ib_pkt4(ib, REG_A5XX_VPC_FS_PRIMITIVEID_CNTL, 1u);
   a510_ib_push(ib, 0x000000ffu);
   a510_ib_pkt4(ib, REG_A5XX_VPC_SO_OVERRIDE, 1u);
   a510_ib_push(ib, A5XX_VPC_SO_OVERRIDE_SO_DISABLE);
   a510_ib_pkt4(ib, REG_A5XX_PC_GS_PARAM, 1u);
   a510_ib_push(ib, 0u);
   a510_ib_pkt4(ib, REG_A5XX_PC_HS_PARAM, 1u);
   a510_ib_push(ib, 0u);
   a510_ib_pkt4(ib, REG_A5XX_TPL1_TP_FS_ROTATION_CNTL, 1u);
   a510_ib_push(ib, 0u);
   a510_ib_pkt4(ib, REG_A5XX_UNKNOWN_E004, 1u);
   a510_ib_push(ib, 0u);
   a510_ib_pkt4(ib, REG_A5XX_GRAS_SU_LAYERED, 1u);
   a510_ib_push(ib, 0u);
   if (cmd->device->border_color_bo.handle) {
      a510_ib_pkt4(ib, REG_A5XX_TPL1_TP_BORDER_COLOR_BASE_ADDR, 2u);
      a510_ib_addr(ib, cmd->device->border_color_bo.iova);
   }
}

static inline const struct a510_rp_subpass *
a510_cur_subpass(const struct a510_cmd_buffer *cmd)
{
   if (!cmd || !cmd->render_pass)
      return NULL;
   uint32_t idx = cmd->subpass_idx;
   if (idx >= cmd->render_pass->subpass_count)
      idx = cmd->render_pass->subpass_count ? (cmd->render_pass->subpass_count - 1u) : 0u;
   return &cmd->render_pass->subpasses[idx];
}

static void
a510_emit_mrt_and_zs(struct a510_cmd_buffer *cmd)
{
   A510IbWriter *ib = &cmd->ib;
   const struct a510_rp_subpass *sp = a510_cur_subpass(cmd);
   struct a510_framebuffer *fb = cmd->framebuffer;
   if (!sp || !fb)
      return;

   /* Depth / Stencil attachment */
   struct a510_image_view *zs = NULL;
   if (sp->depth_attachment != VK_ATTACHMENT_UNUSED && sp->depth_attachment < fb->attachment_count)
      zs = fb->attachments[sp->depth_attachment];

   if (zs && zs->image) {
      enum a5xx_depth_format dfmt = zs->fmt.depth_fmt;
      uint64_t zs_iova = zs->image->iova + zs->offset;
      a510_ib_pkt4(ib, REG_A5XX_RB_DEPTH_BUFFER_INFO, 5u);
      a510_ib_push(ib, A5XX_RB_DEPTH_BUFFER_INFO_DEPTH_FORMAT(dfmt));
      a510_ib_addr(ib, zs_iova);
      a510_ib_push(ib, A5XX_RB_DEPTH_BUFFER_PITCH(zs->pitch));
      a510_ib_push(ib, A5XX_RB_DEPTH_BUFFER_ARRAY_PITCH(zs->layer_stride));

      a510_ib_pkt4(ib, REG_A5XX_GRAS_SU_DEPTH_BUFFER_INFO, 1u);
      a510_ib_push(ib, A5XX_GRAS_SU_DEPTH_BUFFER_INFO_DEPTH_FORMAT(dfmt));
   } else {
      a510_ib_pkt4(ib, REG_A5XX_RB_DEPTH_BUFFER_INFO, 5u);
      a510_ib_push(ib, A5XX_RB_DEPTH_BUFFER_INFO_DEPTH_FORMAT(DEPTH5_NONE));
      a510_ib_push(ib, 0u);
      a510_ib_push(ib, 0u);
      a510_ib_push(ib, 0u);
      a510_ib_push(ib, 0u);

      a510_ib_pkt4(ib, REG_A5XX_GRAS_SU_DEPTH_BUFFER_INFO, 1u);
      a510_ib_push(ib, A5XX_GRAS_SU_DEPTH_BUFFER_INFO_DEPTH_FORMAT(DEPTH5_NONE));
   }
   a510_ib_pkt4(ib, REG_A5XX_RB_DEPTH_FLAG_BUFFER_BASE, 3u);
   a510_ib_push(ib, 0u);
   a510_ib_push(ib, 0u);
   a510_ib_push(ib, 0u);
   a510_ib_pkt4(ib, REG_A5XX_GRAS_LRZ_BUFFER_BASE, 3u);
   a510_ib_push(ib, 0u);
   a510_ib_push(ib, 0u);
   a510_ib_push(ib, 0u);
   a510_ib_pkt4(ib, REG_A5XX_GRAS_LRZ_FAST_CLEAR_BUFFER_BASE, 2u);
   a510_ib_push(ib, 0u);
   a510_ib_push(ib, 0u);
   a510_ib_pkt4(ib, REG_A5XX_RB_STENCIL_INFO, 1u);
   a510_ib_push(ib, 0u);

   /* Color MRT attachments (0..7) */
   for (uint32_t i = 0u; i < A510_MAX_COLOR_ATTACHMENTS; ++i) {
      struct a510_image_view *iv = NULL;
      if (i < sp->color_count) {
         uint32_t att_idx = sp->color_attachments[i];
         if (att_idx != VK_ATTACHMENT_UNUSED && att_idx < fb->attachment_count)
            iv = fb->attachments[att_idx];
      }

      if (iv && iv->image) {
         uint64_t mrt_iova = iv->image->iova + iv->offset;
         a510_ib_pkt4(ib, REG_A5XX_RB_MRT_BUF_INFO(i), 5u);
         a510_ib_push(ib,
            A5XX_RB_MRT_BUF_INFO_COLOR_FORMAT(iv->fmt.rb_fmt) |
            A5XX_RB_MRT_BUF_INFO_COLOR_TILE_MODE(TILE5_LINEAR) |
            A5XX_RB_MRT_BUF_INFO_COLOR_SWAP(iv->fmt.swap) |
            COND(iv->fmt.srgb, A5XX_RB_MRT_BUF_INFO_COLOR_SRGB));
         a510_ib_push(ib, A5XX_RB_MRT_PITCH(iv->pitch));
         a510_ib_push(ib, A5XX_RB_MRT_ARRAY_PITCH(iv->layer_stride));
         a510_ib_addr(ib, mrt_iova);

         a510_ib_pkt4(ib, REG_A5XX_SP_FS_MRT_REG(i), 1u);
         a510_ib_push(ib,
            A5XX_SP_FS_MRT_REG_COLOR_FORMAT(iv->fmt.rb_fmt) |
            COND(iv->fmt.is_sint, A5XX_SP_FS_MRT_REG_COLOR_SINT) |
            COND(iv->fmt.is_uint, A5XX_SP_FS_MRT_REG_COLOR_UINT) |
            COND(iv->fmt.srgb, A5XX_SP_FS_MRT_REG_COLOR_SRGB));
      } else {
         a510_ib_pkt4(ib, REG_A5XX_RB_MRT_BUF_INFO(i), 5u);
         a510_ib_push(ib, 0u);
         a510_ib_push(ib, 0u);
         a510_ib_push(ib, 0u);
         a510_ib_push(ib, 0u);
         a510_ib_push(ib, 0u);

         a510_ib_pkt4(ib, REG_A5XX_SP_FS_MRT_REG(i), 1u);
         a510_ib_push(ib, 0u);
      }

      a510_ib_pkt4(ib, REG_A5XX_RB_MRT_FLAG_BUFFER(i), 4u);
      a510_ib_push(ib, 0u);
      a510_ib_push(ib, 0u);
      a510_ib_push(ib, 0u);
      a510_ib_push(ib, 0u);
   }

   /* MSAA 1x (disabled) */
   a510_ib_pkt4(ib, REG_A5XX_TPL1_TP_RAS_MSAA_CNTL, 2u);
   a510_ib_push(ib, A5XX_TPL1_TP_RAS_MSAA_CNTL_SAMPLES(MSAA_ONE));
   a510_ib_push(ib, A5XX_TPL1_TP_DEST_MSAA_CNTL_SAMPLES(MSAA_ONE) |
                    A5XX_TPL1_TP_DEST_MSAA_CNTL_MSAA_DISABLE);

   a510_ib_pkt4(ib, REG_A5XX_RB_RAS_MSAA_CNTL, 2u);
   a510_ib_push(ib, A5XX_RB_RAS_MSAA_CNTL_SAMPLES(MSAA_ONE));
   a510_ib_push(ib, A5XX_RB_DEST_MSAA_CNTL_SAMPLES(MSAA_ONE) |
                    A5XX_RB_DEST_MSAA_CNTL_MSAA_DISABLE);

   a510_ib_pkt4(ib, REG_A5XX_GRAS_SC_RAS_MSAA_CNTL, 2u);
   a510_ib_push(ib, A5XX_GRAS_SC_RAS_MSAA_CNTL_SAMPLES(MSAA_ONE));
   a510_ib_push(ib, A5XX_GRAS_SC_DEST_MSAA_CNTL_SAMPLES(MSAA_ONE) |
                    A5XX_GRAS_SC_DEST_MSAA_CNTL_MSAA_DISABLE);
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdBeginRenderPass2(VkCommandBuffer commandBuffer,
                         const VkRenderPassBeginInfo *pRenderPassBegin,
                         const VkSubpassBeginInfo *pSubpassBeginInfo)
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(a510_render_pass, rp, pRenderPassBegin->renderPass);
   VK_FROM_HANDLE(a510_framebuffer, fb, pRenderPassBegin->framebuffer);
   (void)pSubpassBeginInfo;

   /* Support VK_KHR_imageless_framebuffer attachment override if present. */
   const VkRenderPassAttachmentBeginInfo *att_bi =
      vk_find_struct_const(pRenderPassBegin->pNext, RENDER_PASS_ATTACHMENT_BEGIN_INFO);
   if (att_bi && att_bi->attachmentCount > 0u) {
      fb->attachment_count = MIN2(att_bi->attachmentCount, A510_MAX_RP_ATTACHMENTS);
      for (uint32_t i = 0u; i < fb->attachment_count; ++i) {
         VK_FROM_HANDLE(a510_image_view, iv, att_bi->pAttachments[i]);
         fb->attachments[i] = iv;
      }
   }

   cmd->in_render_pass = true;
   cmd->render_pass = rp;
   cmd->subpass_idx = 0u;
   cmd->framebuffer = fb;
   cmd->render_area = pRenderPassBegin->renderArea;
   a510_cmd_mark_gfx_all_dirty(cmd, true);

   /* Mark any imported host attachment BOs (e.g., IOSurface render targets) dirty for KMD writeback,
    * across ALL subpasses of this render pass so multi-subpass targets are always covered.
    * Only mark READ when LOAD_OP_LOAD or partial renderArea so KMD skips CPU->DMA copy on full CLEAR! */
   if (rp && fb) {
      bool full_area = (pRenderPassBegin->renderArea.offset.x <= 0 &&
                        pRenderPassBegin->renderArea.offset.y <= 0 &&
                        pRenderPassBegin->renderArea.extent.width >= fb->width &&
                        pRenderPassBegin->renderArea.extent.height >= fb->height);
      for (uint32_t s = 0u; s < rp->subpass_count; ++s) {
         const struct a510_rp_subpass *sp = &rp->subpasses[s];
         for (uint32_t c = 0u; c < sp->color_count; ++c) {
            uint32_t att = sp->color_attachments[c];
            if (att != VK_ATTACHMENT_UNUSED && att < fb->attachment_count &&
                fb->attachments[att] && fb->attachments[att]->image) {
               struct a510_image *im = fb->attachments[att]->image;
               a510_cmd_mark_written_mem(cmd, im->mem);
               if (!full_area || (att < rp->attachment_count &&
                                  rp->attachments[att].load_op == VK_ATTACHMENT_LOAD_OP_LOAD)) {
                  a510_cmd_mark_read_mem(cmd, im->mem);
               }
            }
         }
         if (sp->depth_attachment != VK_ATTACHMENT_UNUSED &&
             sp->depth_attachment < fb->attachment_count &&
             fb->attachments[sp->depth_attachment] && fb->attachments[sp->depth_attachment]->image) {
            uint32_t zatt = sp->depth_attachment;
            struct a510_image *zim = fb->attachments[zatt]->image;
            a510_cmd_mark_written_mem(cmd, zim->mem);
            if (!full_area || (zatt < rp->attachment_count &&
                               (rp->attachments[zatt].load_op == VK_ATTACHMENT_LOAD_OP_LOAD ||
                                rp->attachments[zatt].stencil_load_op == VK_ATTACHMENT_LOAD_OP_LOAD))) {
               a510_cmd_mark_read_mem(cmd, zim->mem);
            }
         }
      }
   }

   /* 1. Emit fd5_emit_sysmem_prep (BYPASS mode direct to linear DRAM attachments). */
   if (!a510_cmd_ensure_space(cmd, 1024u))
      return;
   a510_emit_restore_state(cmd);
   a510_emit_event_write(cmd, LRZ_FLUSH_INVALIDATE, false);
   a510_ib_pkt4(&cmd->ib, REG_A5XX_GRAS_LRZ_CNTL, 1u);
   a510_ib_push(&cmd->ib, 0u);

   a510_ib_pkt7(&cmd->ib, CP_SKIP_IB2_ENABLE_GLOBAL, 1u);
   a510_ib_push(&cmd->ib, 0u);

   a510_emit_event_write(cmd, PC_CCU_INVALIDATE_COLOR, false);
   a510_emit_event_write(cmd, PC_CCU_INVALIDATE_DEPTH, false);

   uint32_t sp_cores = cmd->device->pdev->dev_info.num_sp_cores;
   uint32_t pwr_cntl = sp_cores > 0u ? (sp_cores - 1u) : 1u;
   a510_ib_pkt4(&cmd->ib, REG_A5XX_PC_POWER_CNTL, 1u);
   a510_ib_push(&cmd->ib, pwr_cntl);
   a510_ib_pkt4(&cmd->ib, REG_A5XX_VFD_POWER_CNTL, 1u);
   a510_ib_push(&cmd->ib, pwr_cntl);

   a510_ib_pkt7(&cmd->ib, CP_WAIT_FOR_IDLE, 0u);
   a510_ib_pkt4(&cmd->ib, REG_A5XX_RB_CCU_CNTL, 1u);
   a510_ib_push(&cmd->ib, 0x10000000u); /* BYPASS */

   a510_ib_pkt4(&cmd->ib, REG_A5XX_RB_CNTL, 1u);
   a510_ib_push(&cmd->ib, A5XX_RB_CNTL_WIDTH(0u) | A5XX_RB_CNTL_HEIGHT(0u) | A5XX_RB_CNTL_BYPASS);

   uint32_t w = fb->width;
   uint32_t h = fb->height;
   a510_ib_pkt4(&cmd->ib, REG_A5XX_GRAS_SC_WINDOW_SCISSOR_TL, 2u);
   a510_ib_push(&cmd->ib, A5XX_GRAS_SC_WINDOW_SCISSOR_TL_X(0u) | A5XX_GRAS_SC_WINDOW_SCISSOR_TL_Y(0u));
   a510_ib_push(&cmd->ib, A5XX_GRAS_SC_WINDOW_SCISSOR_BR_X(w - 1u) | A5XX_GRAS_SC_WINDOW_SCISSOR_BR_Y(h - 1u));

   a510_ib_pkt4(&cmd->ib, REG_A5XX_RB_RESOLVE_CNTL_1, 2u);
   a510_ib_push(&cmd->ib, A5XX_RB_RESOLVE_CNTL_1_X(0u) | A5XX_RB_RESOLVE_CNTL_1_Y(0u));
   a510_ib_push(&cmd->ib, A5XX_RB_RESOLVE_CNTL_2_X(w - 1u) | A5XX_RB_RESOLVE_CNTL_2_Y(h - 1u));

   a510_ib_pkt4(&cmd->ib, REG_A5XX_RB_WINDOW_OFFSET, 1u);
   a510_ib_push(&cmd->ib, A5XX_RB_WINDOW_OFFSET_X(0u) | A5XX_RB_WINDOW_OFFSET_Y(0u));

   a510_ib_pkt4(&cmd->ib, REG_A5XX_VPC_SO_OVERRIDE, 1u);
   a510_ib_push(&cmd->ib, 0u);

   a510_ib_pkt7(&cmd->ib, CP_SET_VISIBILITY_OVERRIDE, 1u);
   a510_ib_push(&cmd->ib, 1u);

   a510_emit_mrt_and_zs(cmd);

   /* 2. Hardware LOAD_OP_CLEAR via exact Mesa fd5_clear (RB_CLEAR_CNTL_FAST_CLEAR + CCU_RESOLVE).
    * Runs in O(1) PM4 words (~20 dwords per attachment) at full DRAM bandwidth for 1920x1080+! */
   uint32_t rx1 = (uint32_t)CLAMP(pRenderPassBegin->renderArea.offset.x, 0, (int32_t)(w - 1u));
   uint32_t ry1 = (uint32_t)CLAMP(pRenderPassBegin->renderArea.offset.y, 0, (int32_t)(h - 1u));
   uint32_t rx2 = (pRenderPassBegin->renderArea.extent.width > 0u)
                     ? MIN2(rx1 + pRenderPassBegin->renderArea.extent.width - 1u, w - 1u)
                     : (w - 1u);
   uint32_t ry2 = (pRenderPassBegin->renderArea.extent.height > 0u)
                     ? MIN2(ry1 + pRenderPassBegin->renderArea.extent.height - 1u, h - 1u)
                     : (h - 1u);

   bool cleared_any = false;
   bool mrt0_clobbered = false;
   if (pRenderPassBegin->pClearValues && pRenderPassBegin->clearValueCount > 0u) {
      /* Clear color attachments bound to MRT 0..7 */
      for (uint32_t c = 0u; c < rp->color_count; ++c) {
         uint32_t att = rp->color_attachments[c];
         if (att == VK_ATTACHMENT_UNUSED || att >= rp->attachment_count ||
             att >= fb->attachment_count || att >= pRenderPassBegin->clearValueCount)
            continue;
         if (rp->attachments[att].load_op != VK_ATTACHMENT_LOAD_OP_CLEAR)
            continue;
         struct a510_image_view *iv = fb->attachments[att];
         if (!iv || !iv->image)
            continue;

         if (!cleared_any) {
            a510_ib_pkt4(&cmd->ib, REG_A5XX_RB_RESOLVE_CNTL_1, 2u);
            a510_ib_push(&cmd->ib, A5XX_RB_RESOLVE_CNTL_1_X(rx1) | A5XX_RB_RESOLVE_CNTL_1_Y(ry1));
            a510_ib_push(&cmd->ib, A5XX_RB_RESOLVE_CNTL_2_X(rx2) | A5XX_RB_RESOLVE_CNTL_2_Y(ry2));
            a510_ib_pkt4(&cmd->ib, REG_A5XX_RB_RENDER_CNTL, 1u);
            a510_ib_push(&cmd->ib, 0x00000000u);
            a510_ib_pkt4(&cmd->ib, REG_A5XX_GRAS_SC_CNTL, 1u);
            a510_ib_push(&cmd->ib, 0x00000008u);
         }
         uint32_t clear_dw[4] = { 0 };
         a510_pack_clear_color(&iv->fmt, &pRenderPassBegin->pClearValues[att].color, clear_dw);
#ifdef A510_ENABLE_RP_XRAY
         if (c == 0u && (fb->width >= 512u || fb->height >= 512u))
            cmd->xray.clr = clear_dw[0];
#endif
         a510_ib_pkt4(&cmd->ib, REG_A5XX_RB_BLIT_CNTL, 1u);
         a510_ib_push(&cmd->ib, A5XX_RB_BLIT_CNTL_BUF(BLIT_MRT0 + c));
         a510_ib_pkt4(&cmd->ib, REG_A5XX_RB_CLEAR_CNTL, 1u);
         a510_ib_push(&cmd->ib, A5XX_RB_CLEAR_CNTL_FAST_CLEAR | A5XX_RB_CLEAR_CNTL_MASK(0xfu));
         a510_ib_pkt4(&cmd->ib, REG_A5XX_RB_CLEAR_COLOR_DW0, 4u);
         a510_ib_push(&cmd->ib, clear_dw[0]);
         a510_ib_push(&cmd->ib, clear_dw[1]);
         a510_ib_push(&cmd->ib, clear_dw[2]);
         a510_ib_push(&cmd->ib, clear_dw[3]);
         a510_emit_event_write(cmd, CCU_RESOLVE, true);
         cleared_any = true;
      }

      /* Clear depth/stencil attachment */
      uint32_t zatt = rp->depth_attachment;
      if (zatt != VK_ATTACHMENT_UNUSED && zatt < rp->attachment_count &&
          zatt < fb->attachment_count && zatt < pRenderPassBegin->clearValueCount) {
         bool clear_d = (rp->attachments[zatt].load_op == VK_ATTACHMENT_LOAD_OP_CLEAR);
         bool clear_s = (rp->attachments[zatt].stencil_load_op == VK_ATTACHMENT_LOAD_OP_CLEAR);
         struct a510_image_view *zs = fb->attachments[zatt];
         if ((clear_d || clear_s) && zs && zs->image) {
            if (!cleared_any) {
               a510_ib_pkt4(&cmd->ib, REG_A5XX_RB_RESOLVE_CNTL_1, 2u);
               a510_ib_push(&cmd->ib, A5XX_RB_RESOLVE_CNTL_1_X(rx1) | A5XX_RB_RESOLVE_CNTL_1_Y(ry1));
               a510_ib_push(&cmd->ib, A5XX_RB_RESOLVE_CNTL_2_X(rx2) | A5XX_RB_RESOLVE_CNTL_2_Y(ry2));
               a510_ib_pkt4(&cmd->ib, REG_A5XX_RB_RENDER_CNTL, 1u);
               a510_ib_push(&cmd->ib, 0x00000000u);
               a510_ib_pkt4(&cmd->ib, REG_A5XX_GRAS_SC_CNTL, 1u);
               a510_ib_push(&cmd->ib, 0x00000008u);
            }
            const VkClearDepthStencilValue *ds = &pRenderPassBegin->pClearValues[zatt].depthStencil;
            if (zs->fmt.depth_fmt == DEPTH5_32) {
               /* Per Mesa fd5_draw.c:229, DEPTH5_32 does not use BLIT_ZS fast clear;
                * clear via MRT0 RB5_R32_FLOAT and re-emit MRT0 right after. */
               uint32_t z32 = 0u;
               memcpy(&z32, &ds->depth, sizeof(z32));
               uint64_t zs_iova = zs->image->iova + zs->offset;
               a510_ib_pkt4(&cmd->ib, REG_A5XX_RB_MRT_BUF_INFO(0), 5u);
               a510_ib_push(&cmd->ib, A5XX_RB_MRT_BUF_INFO_COLOR_FORMAT(RB5_R32_FLOAT) |
                                      A5XX_RB_MRT_BUF_INFO_COLOR_TILE_MODE(TILE5_LINEAR) |
                                      A5XX_RB_MRT_BUF_INFO_COLOR_SWAP(WZYX));
               a510_ib_push(&cmd->ib, A5XX_RB_MRT_PITCH(zs->pitch));
               a510_ib_push(&cmd->ib, A5XX_RB_MRT_ARRAY_PITCH(MAX2(zs->layer_stride, 128u)));
               a510_ib_addr(&cmd->ib, zs_iova);
               a510_ib_pkt4(&cmd->ib, REG_A5XX_RB_BLIT_CNTL, 1u);
               a510_ib_push(&cmd->ib, A5XX_RB_BLIT_CNTL_BUF(BLIT_MRT0));
               a510_ib_pkt4(&cmd->ib, REG_A5XX_RB_CLEAR_CNTL, 1u);
               a510_ib_push(&cmd->ib, A5XX_RB_CLEAR_CNTL_FAST_CLEAR | A5XX_RB_CLEAR_CNTL_MASK(0xfu));
               a510_ib_pkt4(&cmd->ib, REG_A5XX_RB_CLEAR_COLOR_DW0, 4u);
               a510_ib_push(&cmd->ib, z32);
               a510_ib_push(&cmd->ib, 0u);
               a510_ib_push(&cmd->ib, 0u);
               a510_ib_push(&cmd->ib, 0u);
               a510_emit_event_write(cmd, CCU_RESOLVE, true);
               a510_ib_pkt7(&cmd->ib, CP_WAIT_FOR_IDLE, 0u);
               a510_emit_event_write(cmd, PC_CCU_FLUSH_COLOR_TS, true);
               a510_emit_event_write(cmd, PC_CCU_INVALIDATE_DEPTH, false);
               mrt0_clobbered = true;
            } else {
               uint32_t zval = 0u;
               if (zs->fmt.depth_fmt == DEPTH5_16) {
                  zval = (uint32_t)(CLAMP(ds->depth, 0.0f, 1.0f) * 65535.0f + 0.5f);
               } else {
                  uint32_t z24 = (uint32_t)(CLAMP(ds->depth, 0.0f, 1.0f) * 16777215.0f + 0.5f);
                  zval = (z24 & 0xFFFFFFu) | ((ds->stencil & 0xFFu) << 24);
               }
               uint32_t mask = (clear_d ? 0x1u : 0u) | (clear_s ? 0x2u : 0u);
               a510_ib_pkt4(&cmd->ib, REG_A5XX_RB_BLIT_CNTL, 1u);
               a510_ib_push(&cmd->ib, A5XX_RB_BLIT_CNTL_BUF(BLIT_ZS));
               a510_ib_pkt4(&cmd->ib, REG_A5XX_RB_CLEAR_CNTL, 1u);
               a510_ib_push(&cmd->ib, A5XX_RB_CLEAR_CNTL_FAST_CLEAR | A5XX_RB_CLEAR_CNTL_MASK(mask));
               a510_ib_pkt4(&cmd->ib, REG_A5XX_RB_CLEAR_COLOR_DW0, 1u);
               a510_ib_push(&cmd->ib, zval);
               a510_emit_event_write(cmd, CCU_RESOLVE, true);
            }
            cleared_any = true;
         }
      }
   }

   if (cleared_any) {
      a510_ib_pkt4(&cmd->ib, REG_A5XX_RB_CLEAR_CNTL, 1u);
      a510_ib_push(&cmd->ib, 0u);
      a510_ib_pkt4(&cmd->ib, REG_A5XX_RB_RESOLVE_CNTL_1, 2u);
      a510_ib_push(&cmd->ib, A5XX_RB_RESOLVE_CNTL_1_X(0u) | A5XX_RB_RESOLVE_CNTL_1_Y(0u));
      a510_ib_push(&cmd->ib, A5XX_RB_RESOLVE_CNTL_2_X(w - 1u) | A5XX_RB_RESOLVE_CNTL_2_Y(h - 1u));
      if (mrt0_clobbered)
         a510_emit_mrt_and_zs(cmd);
      a510_ib_pkt7(&cmd->ib, CP_WAIT_FOR_IDLE, 0u);
   }
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdNextSubpass2(VkCommandBuffer commandBuffer,
                     const VkSubpassBeginInfo *pSubpassBeginInfo,
                     const VkSubpassEndInfo *pSubpassEndInfo)
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   (void)pSubpassBeginInfo;
   (void)pSubpassEndInfo;
   if (!a510_cmd_ensure_space(cmd, 256u))
      return;

   a510_ib_pkt7(&cmd->ib, CP_WAIT_FOR_IDLE, 0u);
   a510_emit_event_write(cmd, PC_CCU_FLUSH_COLOR_TS, true);
   a510_emit_event_write(cmd, PC_CCU_FLUSH_DEPTH_TS, true);
   a510_emit_uche_invalidate(&cmd->ib);
   a510_ib_pkt7(&cmd->ib, CP_WAIT_FOR_IDLE, 0u);

   if (cmd->render_pass && cmd->subpass_idx + 1u < cmd->render_pass->subpass_count) {
      cmd->subpass_idx++;
      a510_emit_mrt_and_zs(cmd);
   }
   a510_cmd_mark_gfx_all_dirty(cmd, true);
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdEndRenderPass2(VkCommandBuffer commandBuffer,
                       const VkSubpassEndInfo *pSubpassEndInfo)
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   (void)pSubpassEndInfo;

   if (a510_cmd_ensure_space(cmd, 64u)) {
      /* Exact fd5_emit_sysmem_fini: flush CCU color & depth caches to DRAM! */
      a510_ib_pkt7(&cmd->ib, CP_SKIP_IB2_ENABLE_GLOBAL, 1u);
      a510_ib_push(&cmd->ib, 0u);
      a510_emit_event_write(cmd, LRZ_FLUSH_INVALIDATE, false);
      a510_ib_pkt4(&cmd->ib, REG_A5XX_GRAS_LRZ_CNTL, 1u);
      a510_ib_push(&cmd->ib, 0u);

      a510_ib_pkt7(&cmd->ib, CP_WAIT_FOR_IDLE, 0u);
      a510_emit_event_write(cmd, PC_CCU_FLUSH_COLOR_TS, true);
      a510_emit_event_write(cmd, PC_CCU_FLUSH_DEPTH_TS, true);
      a510_emit_uche_invalidate(&cmd->ib);
      a510_ib_pkt7(&cmd->ib, CP_WAIT_FOR_IDLE, 0u);
   }

   cmd->in_render_pass = false;
   cmd->render_pass = NULL;
   cmd->framebuffer = NULL;
}

/* ---------- Dynamic Graphics State Commands ---------- */

VKAPI_ATTR void VKAPI_CALL
a510_CmdBindVertexBuffers(VkCommandBuffer commandBuffer,
                          uint32_t firstBinding,
                          uint32_t bindingCount,
                          const VkBuffer *pBuffers,
                          const VkDeviceSize *pOffsets)
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   for (uint32_t i = 0u; i < bindingCount; ++i) {
      uint32_t idx = firstBinding + i;
      if (idx < A510_MAX_VERTEX_BINDINGS) {
         VK_FROM_HANDLE(a510_buffer, buf, pBuffers[i]);
         cmd->vertex_buffers[idx] = buf;
         cmd->vertex_offsets[idx] = pOffsets ? pOffsets[i] : 0ull;
         cmd->gfx_vtx_dirty = true;
      }
   }
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdBindIndexBuffer(VkCommandBuffer commandBuffer,
                        VkBuffer _buffer,
                        VkDeviceSize offset,
                        VkIndexType indexType)
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(a510_buffer, buf, _buffer);
   cmd->index_buffer = buf;
   cmd->index_offset = offset;
   cmd->index_type = indexType;
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdSetViewport(VkCommandBuffer commandBuffer,
                    uint32_t firstViewport,
                    uint32_t viewportCount,
                    const VkViewport *pViewports)
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   if (firstViewport == 0u && viewportCount > 0u && pViewports) {
      cmd->viewport = pViewports[0];
      cmd->viewport_set = true;
      cmd->gfx_vp_dirty = true;
   }
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdSetScissor(VkCommandBuffer commandBuffer,
                   uint32_t firstScissor,
                   uint32_t scissorCount,
                   const VkRect2D *pScissors)
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   if (firstScissor == 0u && scissorCount > 0u && pScissors) {
      cmd->scissor = pScissors[0];
      cmd->scissor_set = true;
      cmd->gfx_sc_dirty = true;
   }
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdSetBlendConstants(VkCommandBuffer commandBuffer, const float blendConstants[4])
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   memcpy(cmd->blend_constants, blendConstants, sizeof(cmd->blend_constants));
   cmd->blend_constants_set = true;
   cmd->gfx_blend_const_dirty = true;
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdSetStencilReference(VkCommandBuffer commandBuffer, VkStencilFaceFlags faceMask, uint32_t reference)
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   if (faceMask & VK_STENCIL_FACE_FRONT_BIT)
      cmd->stencil_ref[0] = (uint8_t)(reference & 0xFFu);
   if (faceMask & VK_STENCIL_FACE_BACK_BIT)
      cmd->stencil_ref[1] = (uint8_t)(reference & 0xFFu);
   cmd->gfx_stencil_dirty = true;
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdSetLineWidth(VkCommandBuffer commandBuffer, float lineWidth)
{
   (void)commandBuffer;
   (void)lineWidth;
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdSetDepthBias(VkCommandBuffer commandBuffer, float constantFactor, float clamp, float slopeFactor)
{
   (void)commandBuffer;
   (void)constantFactor;
   (void)clamp;
   (void)slopeFactor;
}

/* ---------- Graphics Program, Resources, & Draw Emission (Exact fd5) ---------- */

static inline uint32_t
a510_next_regid(uint32_t reg, uint32_t inc)
{
   return VALIDREG(reg) ? (reg + inc) : regid(63, 0);
}

static void
a510_emit_stage_shader_preload(A510IbWriter *ib,
                               uint64_t shader_iova,
                               enum a4xx_state_block sb,
                               uint32_t instrlen_units)
{
   if (instrlen_units == 0u || shader_iova == 0ull)
      return;
   /* Exact Mesa fd5_emit_shader(SS4_INDIRECT): 4 dwords total instead of up to 2048 dwords! */
   a510_ib_pkt7(ib, CP_LOAD_STATE4, 3u);
   a510_ib_push(ib, CP_LOAD_STATE4_0_DST_OFF(0u) |
                    CP_LOAD_STATE4_0_STATE_SRC(SS4_INDIRECT) |
                    CP_LOAD_STATE4_0_STATE_BLOCK(sb) |
                    CP_LOAD_STATE4_0_NUM_UNIT(instrlen_units));
   a510_ib_push(ib, CP_LOAD_STATE4_1_STATE_TYPE(ST4_SHADER) |
                    CP_LOAD_STATE4_1_EXT_SRC_ADDR((uint32_t)(shader_iova & 0xFFFFFFFFull)));
   a510_ib_push(ib, CP_LOAD_STATE4_2_EXT_SRC_ADDR_HI((uint32_t)(shader_iova >> 32)));
}

static void
a510_emit_stage_consts(A510IbWriter *ib,
                       enum a4xx_state_block sb,
                       uint32_t dst_vec4,
                       const uint32_t *dwords,
                       uint32_t num_dwords)
{
   uint32_t aligned = align(num_dwords, 4u); /* SS4_DIRECT takes 1-vec4 (4-dword) units per Mesa fd5_emit_const_user */
   if (aligned == 0u)
      return;
   a510_ib_pkt7(ib, CP_LOAD_STATE4, 3u + aligned);
   a510_ib_push(ib, CP_LOAD_STATE4_0_DST_OFF(dst_vec4) |
                    CP_LOAD_STATE4_0_STATE_SRC(SS4_DIRECT) |
                    CP_LOAD_STATE4_0_STATE_BLOCK(sb) |
                    CP_LOAD_STATE4_0_NUM_UNIT(aligned / 4u));
   a510_ib_push(ib, CP_LOAD_STATE4_1_STATE_TYPE(ST4_CONSTANTS) |
                    CP_LOAD_STATE4_1_EXT_SRC_ADDR(0u));
   a510_ib_push(ib, 0u);
   for (uint32_t i = 0u; i < aligned; ++i)
      a510_ib_push(ib, (i < num_dwords) ? dwords[i] : 0u);
}

static uint32_t
a510_calc_constlen_4vec4(const struct ir3_shader_variant *v, uint32_t push_dwords)
{
   const struct ir3_const_state *cs = ir3_const_state(v);
   uint32_t min_vec4 = align(push_dwords, 16u) / 4u;
   uint32_t imm_end_vec4 = (v->imm_state.count > 0u)
      ? (cs->allocs.max_const_offset_vec4 + align(DIV_ROUND_UP(v->imm_state.count, 4u), 4u))
      : 0u;
   uint32_t vec4s = align(MAX2(v->constlen, MAX2(min_vec4, MAX2(imm_end_vec4, 4u))), 4u);
   return vec4s / 4u; /* HLSQ_VS/FS_CONSTLEN units = 4 * vec4 */
}

static uint32_t
a510_emit_graphics_program(struct a510_cmd_buffer *cmd,
                           uint32_t *out_vs_const_dw,
                           uint32_t *out_fs_const_dw)
{
   A510IbWriter *ib = &cmd->ib;
   struct a510_pipeline *pipe = cmd->gfx_pipeline;
   const struct ir3_shader_variant *vs = pipe->vs_variant;
   const struct ir3_shader_variant *fs = pipe->fs_variant;

   uint32_t vs_constlen = a510_calc_constlen_4vec4(vs, pipe->vs_push_dwords);
   uint32_t fs_constlen = a510_calc_constlen_4vec4(fs, pipe->fs_push_dwords);
   if (vs_constlen + fs_constlen > 128u) {
      if (vs_constlen > 64u) vs_constlen = 64u;
      if (vs_constlen + fs_constlen > 128u) fs_constlen = 128u - vs_constlen;
   }
   if (out_vs_const_dw) *out_vs_const_dw = vs_constlen * 16u;
   if (out_fs_const_dw) *out_fs_const_dw = fs_constlen * 16u;
   uint32_t vs_instrlen = vs->instrlen;
   uint32_t fs_instrlen = fs->instrlen;
   if (vs_instrlen + fs_instrlen > 64u) {
      if (fs_instrlen < 64u) vs_instrlen = 0u;
      else if (vs_instrlen < 64u) fs_instrlen = 0u;
      else { vs_instrlen = 0u; fs_instrlen = 0u; }
   }
   uint32_t vs_constoff = 0u;
   uint32_t fs_constoff = vs_constlen;
   uint32_t vs_instroff = 0u;
   uint32_t fs_instroff = 64u - fs_instrlen;

   enum a3xx_threadsize fssz = fs->info.double_threadsize ? FOUR_QUADS : TWO_QUADS;

   uint32_t pos_regid = ir3_find_output_regid(vs, VARYING_SLOT_POS);
   uint32_t psize_regid = ir3_find_output_regid(vs, VARYING_SLOT_PSIZ);
   uint32_t clip0_regid = ir3_find_output_regid(vs, VARYING_SLOT_CLIP_DIST0);
   uint32_t clip1_regid = ir3_find_output_regid(vs, VARYING_SLOT_CLIP_DIST1);
   uint32_t vertex_regid = ir3_find_sysval_regid(vs, SYSTEM_VALUE_VERTEX_ID_ZERO_BASE);
   if (!VALIDREG(vertex_regid))
      vertex_regid = ir3_find_sysval_regid(vs, SYSTEM_VALUE_VERTEX_ID);
   uint32_t instance_regid = ir3_find_sysval_regid(vs, SYSTEM_VALUE_INSTANCE_ID);

   uint32_t color_regid[8];
   if (fs->color0_mrt) {
      uint32_t r0 = ir3_find_output_regid(fs, FRAG_RESULT_COLOR);
      for (int c = 0; c < 8; ++c) color_regid[c] = r0;
   } else {
      for (int c = 0; c < 8; ++c)
         color_regid[c] = ir3_find_output_regid(fs, FRAG_RESULT_DATA0 + c);
   }

   uint32_t samp_id_regid = ir3_find_sysval_regid(fs, SYSTEM_VALUE_SAMPLE_ID);
   uint32_t samp_mask_regid = ir3_find_sysval_regid(fs, SYSTEM_VALUE_SAMPLE_MASK_IN);
   uint32_t face_regid = ir3_find_sysval_regid(fs, SYSTEM_VALUE_FRONT_FACE);
   uint32_t coord_regid = ir3_find_sysval_regid(fs, SYSTEM_VALUE_FRAG_COORD);
   uint32_t zwcoord_regid = a510_next_regid(coord_regid, 2u);
   uint32_t ij_regid[IJ_COUNT];
   for (unsigned k = 0u; k < IJ_COUNT; ++k)
      ij_regid[k] = ir3_find_sysval_regid(fs, SYSTEM_VALUE_BARYCENTRIC_PERSP_PIXEL + k);

   /* Program VS/FS private memory base registers (lazy scratch BO for spilling shaders) */
   uint64_t vs_pvt_iova = 0ull, fs_pvt_iova = 0ull;
   uint32_t vs_pvt_f = 0u, vs_pvt_sp = 0u, fs_pvt_f = 0u, fs_pvt_sp = 0u;
   if (vs->pvtmem_size > 0u &&
       a510_ensure_pvtmem(cmd->device, vs->pvtmem_size, &vs_pvt_iova, &vs_pvt_f, &vs_pvt_sp)) {
      a510_ib_pkt4(ib, REG_A5XX_SP_VS_PVT_MEM_PARAM, 4u);
      a510_ib_push(ib, A5XX_SP_VS_PVT_MEM_PARAM_MEMSIZEPERITEM(vs_pvt_f) |
                       A5XX_SP_VS_PVT_MEM_PARAM_HWSTACKOFFSET(vs_pvt_sp));
      a510_ib_addr(ib, vs_pvt_iova);
      a510_ib_push(ib, A5XX_SP_VS_PVT_MEM_SIZE_TOTALPVTMEMSIZE(vs_pvt_sp));
   } else {
      a510_ib_pkt4(ib, REG_A5XX_SP_VS_PVT_MEM_PARAM, 4u);
      for (int k = 0; k < 4; ++k) a510_ib_push(ib, 0u);
   }
   if (fs->pvtmem_size > 0u &&
       a510_ensure_pvtmem(cmd->device, fs->pvtmem_size, &fs_pvt_iova, &fs_pvt_f, &fs_pvt_sp)) {
      a510_ib_pkt4(ib, REG_A5XX_SP_FS_PVT_MEM_PARAM, 4u);
      a510_ib_push(ib, A5XX_SP_FS_PVT_MEM_PARAM_MEMSIZEPERITEM(fs_pvt_f) |
                       A5XX_SP_FS_PVT_MEM_PARAM_HWSTACKOFFSET(fs_pvt_sp));
      a510_ib_addr(ib, fs_pvt_iova);
      a510_ib_push(ib, A5XX_SP_FS_PVT_MEM_SIZE_TOTALPVTMEMSIZE(fs_pvt_sp));
   } else {
      a510_ib_pkt4(ib, REG_A5XX_SP_FS_PVT_MEM_PARAM, 4u);
      for (int k = 0; k < 4; ++k) a510_ib_push(ib, 0u);
   }

   /* HLSQ_*_CONFIG */
   a510_ib_pkt4(ib, REG_A5XX_HLSQ_VS_CONFIG, 5u);
   a510_ib_push(ib, A5XX_HLSQ_VS_CONFIG_CONSTOBJECTOFFSET(vs_constoff) |
                    A5XX_HLSQ_VS_CONFIG_SHADEROBJOFFSET(vs_instroff) |
                    A5XX_HLSQ_VS_CONFIG_ENABLED);
   a510_ib_push(ib, A5XX_HLSQ_FS_CONFIG_CONSTOBJECTOFFSET(fs_constoff) |
                    A5XX_HLSQ_FS_CONFIG_SHADEROBJOFFSET(fs_instroff) |
                    A5XX_HLSQ_FS_CONFIG_ENABLED);
   a510_ib_push(ib, A5XX_HLSQ_HS_CONFIG_CONSTOBJECTOFFSET(fs_constoff + fs_constlen) |
                    A5XX_HLSQ_HS_CONFIG_SHADEROBJOFFSET(fs_instroff));
   a510_ib_push(ib, A5XX_HLSQ_DS_CONFIG_CONSTOBJECTOFFSET(fs_constoff + fs_constlen) |
                    A5XX_HLSQ_DS_CONFIG_SHADEROBJOFFSET(fs_instroff));
   a510_ib_push(ib, A5XX_HLSQ_GS_CONFIG_CONSTOBJECTOFFSET(fs_constoff + fs_constlen) |
                    A5XX_HLSQ_GS_CONFIG_SHADEROBJOFFSET(fs_instroff));

   a510_ib_pkt4(ib, REG_A5XX_HLSQ_CS_CONFIG, 1u);
   a510_ib_push(ib, 0u);

   /* HLSQ_*_CNTL */
   bool has_images = (pipe->layout && pipe->layout->num_images > 0u);
   a510_ib_pkt4(ib, REG_A5XX_HLSQ_VS_CNTL, 5u);
   a510_ib_push(ib, A5XX_HLSQ_VS_CNTL_INSTRLEN(vs_instrlen) |
                    COND(vs->has_ssbo, A5XX_HLSQ_VS_CNTL_SSBO_ENABLE));
   a510_ib_push(ib, A5XX_HLSQ_FS_CNTL_INSTRLEN(fs_instrlen) |
                    COND(fs->has_ssbo || has_images, A5XX_HLSQ_FS_CNTL_SSBO_ENABLE));
   a510_ib_push(ib, 0u);
   a510_ib_push(ib, 0u);
   a510_ib_push(ib, 0u);

   /* SP_*_CONFIG */
   a510_ib_pkt4(ib, REG_A5XX_SP_VS_CONFIG, 5u);
   a510_ib_push(ib, A5XX_SP_VS_CONFIG_CONSTOBJECTOFFSET(vs_constoff) |
                    A5XX_SP_VS_CONFIG_SHADEROBJOFFSET(vs_instroff) |
                    A5XX_SP_VS_CONFIG_ENABLED);
   a510_ib_push(ib, A5XX_SP_FS_CONFIG_CONSTOBJECTOFFSET(fs_constoff) |
                    A5XX_SP_FS_CONFIG_SHADEROBJOFFSET(fs_instroff) |
                    A5XX_SP_FS_CONFIG_ENABLED);
   a510_ib_push(ib, A5XX_SP_HS_CONFIG_CONSTOBJECTOFFSET(fs_constoff + fs_constlen) |
                    A5XX_SP_HS_CONFIG_SHADEROBJOFFSET(fs_instroff));
   a510_ib_push(ib, A5XX_SP_DS_CONFIG_CONSTOBJECTOFFSET(fs_constoff + fs_constlen) |
                    A5XX_SP_DS_CONFIG_SHADEROBJOFFSET(fs_instroff));
   a510_ib_push(ib, A5XX_SP_GS_CONFIG_CONSTOBJECTOFFSET(fs_constoff + fs_constlen) |
                    A5XX_SP_GS_CONFIG_SHADEROBJOFFSET(fs_instroff));

   a510_ib_pkt4(ib, REG_A5XX_SP_CS_CONFIG, 1u);
   a510_ib_push(ib, 0u);

   /* HLSQ_*_CONSTLEN + INSTRLEN */
   a510_ib_pkt4(ib, REG_A5XX_HLSQ_VS_CONSTLEN, 2u);
   a510_ib_push(ib, vs_constlen);
   a510_ib_push(ib, vs_instrlen);
   a510_ib_pkt4(ib, REG_A5XX_HLSQ_FS_CONSTLEN, 2u);
   a510_ib_push(ib, fs_constlen);
   a510_ib_push(ib, fs_instrlen);
   a510_ib_pkt4(ib, REG_A5XX_HLSQ_HS_CONSTLEN, 2u);
   a510_ib_push(ib, 0u); a510_ib_push(ib, 0u);
   a510_ib_pkt4(ib, REG_A5XX_HLSQ_DS_CONSTLEN, 2u);
   a510_ib_push(ib, 0u); a510_ib_push(ib, 0u);
   a510_ib_pkt4(ib, REG_A5XX_HLSQ_GS_CONSTLEN, 2u);
   a510_ib_push(ib, 0u); a510_ib_push(ib, 0u);
   a510_ib_pkt4(ib, REG_A5XX_HLSQ_CS_CONSTLEN, 2u);
   a510_ib_push(ib, 0u); a510_ib_push(ib, 0u);

   /* SP_VS_CTRL_REG0 */
   a510_ib_pkt4(ib, REG_A5XX_SP_VS_CTRL_REG0, 1u);
   a510_ib_push(ib,
      A5XX_SP_VS_CTRL_REG0_HALFREGFOOTPRINT(vs->info.max_half_reg + 1) |
      A5XX_SP_VS_CTRL_REG0_FULLREGFOOTPRINT(vs->info.max_reg + 1) |
      COND(vs_instrlen != 0u, A5XX_SP_VS_CTRL_REG0_BUFFER) |
      0x2u |
      A5XX_SP_VS_CTRL_REG0_BRANCHSTACK(ir3_shader_branchstack_hw(vs)) |
      COND(vs->need_pixlod, A5XX_SP_VS_CTRL_REG0_PIXLODENABLE));

   /* Link VS outputs -> FS inputs */
   struct ir3_shader_linkage l = { 0 };
   ir3_link_shaders(&l, vs, fs, true);
   uint8_t clip0_loc = l.clip0_loc;
   uint8_t clip1_loc = l.clip1_loc;
   uint8_t psize_loc = 0xffu;
   uint8_t clip_mask = vs->clip_mask;
   uint8_t cull_mask = vs->cull_mask;
   uint8_t clip_cull_mask = clip_mask | cull_mask;

   a510_ib_pkt4(ib, REG_A5XX_VPC_VAR_DISABLE(0), 4u);
   a510_ib_push(ib, ~l.varmask[0]);
   a510_ib_push(ib, ~l.varmask[1]);
   a510_ib_push(ib, ~l.varmask[2]);
   a510_ib_push(ib, ~l.varmask[3]);

   /* a5xx appends POS / PSIZE / CLIP to end of linkage map */
   if (VALIDREG(pos_regid))
      ir3_link_add(&l, VARYING_SLOT_POS, pos_regid, 0xf, l.max_loc);
   if (VALIDREG(psize_regid)) {
      psize_loc = l.max_loc;
      ir3_link_add(&l, VARYING_SLOT_PSIZ, psize_regid, 0x1, l.max_loc);
   }
   if (clip0_loc == 0xffu && VALIDREG(clip0_regid) && (clip_cull_mask & 0xfu) != 0u) {
      clip0_loc = l.max_loc;
      ir3_link_add(&l, VARYING_SLOT_CLIP_DIST0, clip0_regid, clip_cull_mask & 0xfu, l.max_loc);
   }
   if (clip1_loc == 0xffu && VALIDREG(clip1_regid) && (clip_cull_mask >> 4) != 0u) {
      clip1_loc = l.max_loc;
      ir3_link_add(&l, VARYING_SLOT_CLIP_DIST1, clip1_regid, clip_cull_mask >> 4, l.max_loc);
   }

   for (unsigned i = 0u, j = 0u; i < 16u && j < l.cnt; ++i) {
      uint32_t reg = 0u;
      reg |= A5XX_SP_VS_OUT_REG_A_REGID(l.var[j].regid);
      reg |= A5XX_SP_VS_OUT_REG_A_COMPMASK(l.var[j].compmask);
      j++;
      if (j < l.cnt) {
         reg |= A5XX_SP_VS_OUT_REG_B_REGID(l.var[j].regid);
         reg |= A5XX_SP_VS_OUT_REG_B_COMPMASK(l.var[j].compmask);
      }
      j++;
      a510_ib_pkt4(ib, REG_A5XX_SP_VS_OUT_REG(i), 1u);
      a510_ib_push(ib, reg);
   }

   for (unsigned i = 0u, j = 0u; i < 8u && j < l.cnt; ++i) {
      uint32_t reg = 0u;
      reg |= A5XX_SP_VS_VPC_DST_REG_OUTLOC0(l.var[j].loc); j++;
      if (j < l.cnt) reg |= A5XX_SP_VS_VPC_DST_REG_OUTLOC1(l.var[j].loc); j++;
      if (j < l.cnt) reg |= A5XX_SP_VS_VPC_DST_REG_OUTLOC2(l.var[j].loc); j++;
      if (j < l.cnt) reg |= A5XX_SP_VS_VPC_DST_REG_OUTLOC3(l.var[j].loc); j++;
      a510_ib_pkt4(ib, REG_A5XX_SP_VS_VPC_DST_REG(i), 1u);
      a510_ib_push(ib, reg);
   }

   /* SP_VS_OBJ_START + VS shader preload */
   a510_ib_pkt4(ib, REG_A5XX_SP_VS_OBJ_START, 2u);
   a510_ib_addr(ib, pipe->vs_iova);
   a510_emit_stage_shader_preload(ib, pipe->vs_iova, SB4_VS_SHADER, vs_instrlen);

   a510_ib_pkt4(ib, REG_A5XX_PC_PRIM_VTX_CNTL, 1u);
   a510_ib_push(ib, COND(vs->writes_psize, A5XX_PC_PRIM_VTX_CNTL_PSIZE));

   a510_ib_pkt4(ib, REG_A5XX_SP_PRIMITIVE_CNTL, 1u);
   a510_ib_push(ib, A5XX_SP_PRIMITIVE_CNTL_VSOUT(l.cnt));

   a510_ib_pkt4(ib, REG_A5XX_VPC_CNTL_0, 1u);
   a510_ib_push(ib, A5XX_VPC_CNTL_0_STRIDE_IN_VPC(l.max_loc) |
                    COND(fs->total_in > 0u, A5XX_VPC_CNTL_0_VARYING) |
                    0x10000u);

   /* SP_FS_OBJ_START */
   a510_ib_pkt4(ib, REG_A5XX_SP_FS_OBJ_START, 2u);
   a510_ib_addr(ib, pipe->fs_iova);

   /* HLSQ_CONTROL_0..4 */
   a510_ib_pkt4(ib, REG_A5XX_HLSQ_CONTROL_0_REG, 5u);
   a510_ib_push(ib, A5XX_HLSQ_CONTROL_0_REG_FSTHREADSIZE(fssz) |
                    A5XX_HLSQ_CONTROL_0_REG_CSTHREADSIZE(TWO_QUADS) |
                    0x00000880u);
   a510_ib_push(ib, A5XX_HLSQ_CONTROL_1_REG_PRIMALLOCTHRESHOLD(63u));
   a510_ib_push(ib, A5XX_HLSQ_CONTROL_2_REG_FACEREGID(face_regid) |
                    A5XX_HLSQ_CONTROL_2_REG_SAMPLEID(samp_id_regid) |
                    A5XX_HLSQ_CONTROL_2_REG_SAMPLEMASK(samp_mask_regid) |
                    A5XX_HLSQ_CONTROL_2_REG_CENTERRHW(ij_regid[IJ_PERSP_CENTER_RHW]));
   a510_ib_push(ib, A5XX_HLSQ_CONTROL_3_REG_IJ_PERSP_PIXEL(ij_regid[IJ_PERSP_PIXEL]) |
                    A5XX_HLSQ_CONTROL_3_REG_IJ_LINEAR_PIXEL(ij_regid[IJ_LINEAR_PIXEL]) |
                    A5XX_HLSQ_CONTROL_3_REG_IJ_PERSP_CENTROID(ij_regid[IJ_PERSP_CENTROID]) |
                    A5XX_HLSQ_CONTROL_3_REG_IJ_LINEAR_CENTROID(ij_regid[IJ_LINEAR_CENTROID]));
   a510_ib_push(ib, A5XX_HLSQ_CONTROL_4_REG_XYCOORDREGID(coord_regid) |
                    A5XX_HLSQ_CONTROL_4_REG_ZWCOORDREGID(zwcoord_regid) |
                    A5XX_HLSQ_CONTROL_4_REG_IJ_PERSP_SAMPLE(ij_regid[IJ_PERSP_SAMPLE]) |
                    A5XX_HLSQ_CONTROL_4_REG_IJ_LINEAR_SAMPLE(ij_regid[IJ_LINEAR_SAMPLE]));

   /* SP_FS_CTRL_REG0 */
   a510_ib_pkt4(ib, REG_A5XX_SP_FS_CTRL_REG0, 1u);
   a510_ib_push(ib,
      COND(fs->total_in > 0u, A5XX_SP_FS_CTRL_REG0_VARYING) |
      0x40002u |
      COND(fs_instrlen != 0u, A5XX_SP_FS_CTRL_REG0_BUFFER) |
      A5XX_SP_FS_CTRL_REG0_THREADSIZE(fssz) |
      A5XX_SP_FS_CTRL_REG0_HALFREGFOOTPRINT(fs->info.max_half_reg + 1) |
      A5XX_SP_FS_CTRL_REG0_FULLREGFOOTPRINT(fs->info.max_reg + 1) |
      A5XX_SP_FS_CTRL_REG0_BRANCHSTACK(ir3_shader_branchstack_hw(fs)) |
      COND(fs->need_pixlod, A5XX_SP_FS_CTRL_REG0_PIXLODENABLE));

   a510_ib_pkt4(ib, REG_A5XX_HLSQ_UPDATE_CNTL, 1u);
   a510_ib_push(ib, 0x020fffffu);

   a510_ib_pkt4(ib, REG_A5XX_VPC_GS_SIV_CNTL, 1u);
   a510_ib_push(ib, 0x0000ffffu);

   a510_ib_pkt4(ib, REG_A5XX_SP_SP_CNTL, 1u);
   a510_ib_push(ib, 0x00000010u);

   uint32_t gras_cntl =
      CONDREG(ij_regid[IJ_PERSP_PIXEL], A5XX_GRAS_CNTL_IJ_PERSP_PIXEL) |
      CONDREG(ij_regid[IJ_PERSP_CENTROID], A5XX_GRAS_CNTL_IJ_PERSP_CENTROID) |
      CONDREG(ij_regid[IJ_PERSP_SAMPLE], A5XX_GRAS_CNTL_IJ_PERSP_SAMPLE) |
      CONDREG(ij_regid[IJ_LINEAR_PIXEL], A5XX_GRAS_CNTL_IJ_LINEAR_PIXEL) |
      CONDREG(ij_regid[IJ_LINEAR_CENTROID], A5XX_GRAS_CNTL_IJ_LINEAR_CENTROID) |
      CONDREG(ij_regid[IJ_LINEAR_SAMPLE], A5XX_GRAS_CNTL_IJ_LINEAR_SAMPLE) |
      COND(fs->fragcoord_compmask != 0u,
           A5XX_GRAS_CNTL_COORD_MASK(fs->fragcoord_compmask) | A5XX_GRAS_CNTL_IJ_LINEAR_PIXEL) |
      COND(fs->frag_face, A5XX_GRAS_CNTL_IJ_LINEAR_PIXEL);
   a510_ib_pkt4(ib, REG_A5XX_GRAS_CNTL, 1u);
   a510_ib_push(ib, gras_cntl);

   uint32_t rb_rc0 =
      CONDREG(ij_regid[IJ_PERSP_PIXEL], A5XX_RB_RENDER_CONTROL0_IJ_PERSP_PIXEL) |
      CONDREG(ij_regid[IJ_PERSP_CENTROID], A5XX_RB_RENDER_CONTROL0_IJ_PERSP_CENTROID) |
      CONDREG(ij_regid[IJ_PERSP_SAMPLE], A5XX_RB_RENDER_CONTROL0_IJ_PERSP_SAMPLE) |
      CONDREG(ij_regid[IJ_LINEAR_PIXEL], A5XX_RB_RENDER_CONTROL0_IJ_LINEAR_PIXEL) |
      CONDREG(ij_regid[IJ_LINEAR_CENTROID], A5XX_RB_RENDER_CONTROL0_IJ_LINEAR_CENTROID) |
      CONDREG(ij_regid[IJ_LINEAR_SAMPLE], A5XX_RB_RENDER_CONTROL0_IJ_LINEAR_SAMPLE) |
      COND(fs->fragcoord_compmask != 0u,
           A5XX_RB_RENDER_CONTROL0_COORD_MASK(fs->fragcoord_compmask) |
           A5XX_RB_RENDER_CONTROL0_IJ_LINEAR_PIXEL) |
      COND(fs->frag_face, A5XX_RB_RENDER_CONTROL0_IJ_LINEAR_PIXEL);
   uint32_t rb_rc1 =
      CONDREG(samp_mask_regid, A5XX_RB_RENDER_CONTROL1_SAMPLEMASK) |
      COND(fs->frag_face, A5XX_RB_RENDER_CONTROL1_FACENESS) |
      CONDREG(samp_id_regid, A5XX_RB_RENDER_CONTROL1_SAMPLEID);
   a510_ib_pkt4(ib, REG_A5XX_RB_RENDER_CONTROL0, 2u);
   a510_ib_push(ib, rb_rc0);
   a510_ib_push(ib, rb_rc1);

   a510_ib_pkt4(ib, REG_A5XX_SP_FS_OUTPUT_REG(0), 8u);
   for (int c = 0; c < 8; ++c) {
      a510_ib_push(ib, A5XX_SP_FS_OUTPUT_REG_REGID(color_regid[c]) |
                       COND(color_regid[c] & HALF_REG_ID, A5XX_SP_FS_OUTPUT_REG_HALF_PRECISION));
   }

   a510_ib_pkt4(ib, REG_A5XX_VPC_PACK, 1u);
   a510_ib_push(ib, A5XX_VPC_PACK_NUMNONPOSVAR(fs->total_in) |
                    A5XX_VPC_PACK_PSIZELOC(psize_loc));

   /* Interpolation modes (flat vs smooth) */
   uint32_t vinterp[8] = { 0 };
   for (int j = -1; (j = ir3_next_varying(fs, j)) < (int)fs->inputs_count; ) {
      if (fs->inputs[j].flat) {
         uint32_t loc = fs->inputs[j].inloc;
         unsigned cm = fs->inputs[j].compmask;
         for (int k = 0; k < 4; ++k) {
            if (cm & (1u << k)) {
               vinterp[loc / 16u] |= 1u << ((loc % 16u) * 2u);
               loc++;
            }
         }
      }
   }
   a510_ib_pkt4(ib, REG_A5XX_VPC_VARYING_INTERP_MODE(0), 8u);
   for (int k = 0; k < 8; ++k) a510_ib_push(ib, vinterp[k]);
   a510_ib_pkt4(ib, REG_A5XX_VPC_VARYING_PS_REPL_MODE(0), 8u);
   for (int k = 0; k < 8; ++k) a510_ib_push(ib, 0u);

   a510_ib_pkt4(ib, REG_A5XX_GRAS_VS_CL_CNTL, 1u);
   a510_ib_push(ib, A5XX_GRAS_VS_CL_CNTL_CLIP_MASK(clip_mask) |
                    A5XX_GRAS_VS_CL_CNTL_CULL_MASK(cull_mask));
   a510_ib_pkt4(ib, REG_A5XX_VPC_CLIP_CNTL, 1u);
   a510_ib_push(ib, A5XX_VPC_CLIP_CNTL_CLIP_MASK(clip_cull_mask) |
                    A5XX_VPC_CLIP_CNTL_CLIP_DIST_03_LOC(clip0_loc) |
                    A5XX_VPC_CLIP_CNTL_CLIP_DIST_47_LOC(clip1_loc));
   a510_ib_pkt4(ib, REG_A5XX_PC_CLIP_CNTL, 1u);
   a510_ib_push(ib, A5XX_PC_CLIP_CNTL_CLIP_MASK(clip_mask));

   /* Preload FS instructions */
   a510_emit_stage_shader_preload(ib, pipe->fs_iova, SB4_FS_SHADER, fs_instrlen);

   /* VFD_CONTROL_1..5 (vertex_id / instance_id delivery) */
   a510_ib_pkt4(ib, REG_A5XX_VFD_CONTROL_1, 5u);
   a510_ib_push(ib, A5XX_VFD_CONTROL_1_REGID4VTX(vertex_regid) |
                    A5XX_VFD_CONTROL_1_REGID4INST(instance_regid) |
                    0x00fc0000u);
   a510_ib_push(ib, 0x0000fcfcu);
   a510_ib_push(ib, 0x0000fcfcu);
   a510_ib_push(ib, 0x000000fcu);
   a510_ib_push(ib, 0x00000000u);

#ifdef A510_ENABLE_RP_XRAY
   if ((cmd->xray.w >= 512u || cmd->xray.h >= 512u) && !cmd->xray.has_draw) {
      cmd->xray.vs_ilen = vs_instrlen;
      cmd->xray.vs_clen = vs_constlen;
      cmd->xray.vs_ssbo = vs->has_ssbo ? 1u : 0u;
      cmd->xray.vs_pos = pos_regid;
      cmd->xray.fs_ilen = fs_instrlen;
      cmd->xray.fs_clen = fs_constlen;
      cmd->xray.fs_ssbo = fs->has_ssbo ? 1u : 0u;
      cmd->xray.fs_col0 = color_regid[0];
      cmd->xray.link_cnt = l.cnt;
      cmd->xray.link_maxloc = l.max_loc;
      cmd->xray.vtx_regid = vertex_regid;
   }
#endif

   return l.max_loc;
}

static void
a510_emit_vertex_inputs(struct a510_cmd_buffer *cmd)
{
   A510IbWriter *ib = &cmd->ib;
   struct a510_pipeline *pipe = cmd->gfx_pipeline;
   const struct ir3_shader_variant *vs = pipe->vs_variant;

   uint32_t j = 0u;
   for (unsigned i = 0u; i < vs->inputs_count; ++i) {
      if (vs->inputs[i].sysval || !vs->inputs[i].compmask)
         continue;
      /* Find matching vertex attribute by driver location (VERT_ATTRIB_GENERIC0 + loc) */
      uint32_t slot = vs->inputs[i].slot;
      uint32_t loc = (slot >= VERT_ATTRIB_GENERIC0) ? (slot - VERT_ATTRIB_GENERIC0) : slot;
      const struct a510_vertex_attrib *va = NULL;
      for (uint32_t a = 0u; a < pipe->va_count; ++a) {
         if (pipe->vas[a].location == loc) {
            va = &pipe->vas[a];
            break;
         }
      }
      if (!va)
         continue;

      const struct a510_vertex_binding *vb_desc = NULL;
      for (uint32_t b = 0u; b < pipe->vb_count; ++b) {
         if (pipe->vbs[b].binding == va->binding) {
            vb_desc = &pipe->vbs[b];
            break;
         }
      }
      if (!vb_desc || va->binding >= A510_MAX_VERTEX_BINDINGS || !cmd->vertex_buffers[va->binding])
         continue;

      struct a510_buffer *buf = cmd->vertex_buffers[va->binding];
      a510_cmd_mark_read_mem(cmd, buf->mem);
      uint64_t off = cmd->vertex_offsets[va->binding] + va->offset;
      uint64_t addr = buf->iova + off;
      uint32_t size = (buf->vk.size > off) ? (uint32_t)MIN2(buf->vk.size - off, 0xFFFFFFFFull) : 0u;
      struct a510_format_info fi = a510_get_format_info(va->format);
      bool instanced = (vb_desc->input_rate == VK_VERTEX_INPUT_RATE_INSTANCE);

      a510_ib_pkt4(ib, REG_A5XX_VFD_FETCH(j), 4u);
      a510_ib_addr(ib, addr);
      a510_ib_push(ib, size);
      a510_ib_push(ib, vb_desc->stride);

      a510_ib_pkt4(ib, REG_A5XX_VFD_DECODE(j), 2u);
      a510_ib_push(ib, A5XX_VFD_DECODE_INSTR_IDX(j) |
                       A5XX_VFD_DECODE_INSTR_FORMAT(fi.vtx_fmt) |
                       COND(instanced, A5XX_VFD_DECODE_INSTR_INSTANCED) |
                       A5XX_VFD_DECODE_INSTR_SWAP(fi.swap) |
                       A5XX_VFD_DECODE_INSTR_UNK30 |
                       COND(!fi.is_int, A5XX_VFD_DECODE_INSTR_FLOAT));
      a510_ib_push(ib, 1u); /* STEP_RATE */

      a510_ib_pkt4(ib, REG_A5XX_VFD_DEST_CNTL(j), 1u);
      a510_ib_push(ib, A5XX_VFD_DEST_CNTL_INSTR_WRITEMASK(vs->inputs[i].compmask) |
                       A5XX_VFD_DEST_CNTL_INSTR_REGID(vs->inputs[i].regid));
      j++;
   }

   a510_ib_pkt4(ib, REG_A5XX_VFD_CONTROL_0, 1u);
   a510_ib_push(ib, A5XX_VFD_CONTROL_0_VTXCNT(j));
}

void
a510_emit_storage_images(struct a510_cmd_buffer *cmd,
                         const struct a510_pipeline_layout *pl,
                         struct a510_descriptor_set *const *sets,
                         const struct ir3_shader_variant *v,
                         enum a4xx_state_block sb_tex,
                         enum a4xx_state_block sb_ssbo,
                         uint32_t *cbuf, uint32_t *max_dw)
{
   if (!pl || pl->num_images == 0u || !v)
      return;

   A510IbWriter *ib = &cmd->ib;
   const struct ir3_const_state *cs = ir3_const_state(v);
   const struct ir3_ibo_mapping *m = &v->image_mapping;

   struct a510_image_view *imgs[A510_MAX_IMAGES] = { 0 };
   for (uint32_t s = 0u; s < pl->set_count; ++s) {
      struct a510_descriptor_set *ds = sets[s];
      if (!ds || !ds->layout) continue;
      for (uint32_t bi = 0u; bi < ds->layout->binding_count; ++bi) {
         const struct a510_descriptor_binding *db = &ds->layout->bindings[bi];
         if (db->binding >= A510_MAX_BINDINGS_PER_SET) continue;
         int8_t base_is = pl->image_slot[s][db->binding];
         if (base_is < 0) continue;
         for (uint32_t e = 0u; e < db->count && db->entry_offset + e < A510_MAX_ENTRIES_PER_SET; ++e) {
            uint32_t is = (uint32_t)base_is + e;
            if (is < A510_MAX_IMAGES)
               imgs[is] = ds->entries[db->entry_offset + e].image_view;
         }
      }
   }

   bool upload_dims = (cs->image_dims.count > 0u) &&
                      ir3_const_can_upload(&cs->allocs, IR3_CONST_ALLOC_IMAGE_DIMS, v->constlen);
   uint32_t dims_base = upload_dims
                           ? (cs->allocs.consts[IR3_CONST_ALLOC_IMAGE_DIMS].offset_vec4 * 4u)
                           : 0u;

   for (uint32_t idx = 0u; idx < pl->num_images && idx < A510_MAX_IMAGES; ++idx) {
      struct a510_image_view *iv = imgs[idx];
      if (!iv || !iv->image)
         continue;
      a510_cmd_mark_read_mem(cmd, iv->image->mem);
      a510_cmd_mark_written_mem(cmd, iv->image->mem);
      uint64_t iova = iv->image->iova + iv->offset;
      uint32_t depth = (iv->view_type == VK_IMAGE_VIEW_TYPE_3D)
                          ? MAX2(iv->image->extent.depth >> iv->range.baseMipLevel, 1u)
                          : MAX2(iv->range.layerCount == VK_REMAINING_ARRAY_LAYERS
                                    ? (iv->image->array_layers - iv->range.baseArrayLayer)
                                    : iv->range.layerCount,
                                 1u);

      /* 1. Hardware texture descriptor for imageLoad() (exact Mesa fd5_image.c emit_image_tex) */
      if (idx < IR3_MAX_SHADER_IMAGES && m->image_to_tex[idx] != UAV_INVALID) {
         uint32_t tex_slot = (uint32_t)m->image_to_tex[idx] + (uint32_t)m->tex_base;
         a510_ib_pkt7(ib, CP_LOAD_STATE4, 3u + 12u);
         a510_ib_push(ib, CP_LOAD_STATE4_0_DST_OFF(tex_slot) |
                          CP_LOAD_STATE4_0_STATE_SRC(SS4_DIRECT) |
                          CP_LOAD_STATE4_0_STATE_BLOCK(sb_tex) |
                          CP_LOAD_STATE4_0_NUM_UNIT(1u));
         a510_ib_push(ib, CP_LOAD_STATE4_1_STATE_TYPE(ST4_CONSTANTS));
         a510_ib_push(ib, 0u);
         a510_ib_push(ib, iv->texconst[0]);
         a510_ib_push(ib, iv->texconst[1]);
         a510_ib_push(ib, iv->texconst[2]);
         a510_ib_push(ib, iv->texconst[3]);
         a510_ib_push(ib, (uint32_t)(iova & 0xFFFFFFFFull));
         a510_ib_push(ib, iv->texconst[5] | (uint32_t)((iova >> 32) & 0x1FFFFull));
         for (int k = 6; k < 12; ++k) a510_ib_push(ib, 0u);
      }

      /* 2. Hardware SSBO descriptor for imageStore() at slot (v->num_ssbos + idx) */
      uint32_t ssbo_slot = v->num_ssbos + idx;
      a510_ib_pkt7(ib, CP_LOAD_STATE4, 3u + 2u);
      a510_ib_push(ib, CP_LOAD_STATE4_0_DST_OFF(ssbo_slot) |
                       CP_LOAD_STATE4_0_STATE_SRC(SS4_DIRECT) |
                       CP_LOAD_STATE4_0_STATE_BLOCK(sb_ssbo) |
                       CP_LOAD_STATE4_0_NUM_UNIT(1u));
      a510_ib_push(ib, CP_LOAD_STATE4_1_STATE_TYPE(ST4_CONSTANTS));
      a510_ib_push(ib, 0u);
      a510_ib_push(ib, A5XX_SSBO_1_0_FMT(iv->fmt.tex_fmt) | A5XX_SSBO_1_0_WIDTH(iv->base_width));
      a510_ib_push(ib, A5XX_SSBO_1_1_HEIGHT(iv->base_height) | A5XX_SSBO_1_1_DEPTH(depth));

      a510_ib_pkt7(ib, CP_LOAD_STATE4, 3u + 2u);
      a510_ib_push(ib, CP_LOAD_STATE4_0_DST_OFF(ssbo_slot) |
                       CP_LOAD_STATE4_0_STATE_SRC(SS4_DIRECT) |
                       CP_LOAD_STATE4_0_STATE_BLOCK(sb_ssbo) |
                       CP_LOAD_STATE4_0_NUM_UNIT(1u));
      a510_ib_push(ib, CP_LOAD_STATE4_1_STATE_TYPE(ST4_UBO));
      a510_ib_push(ib, 0u);
      a510_ib_addr(ib, iova);

      /* 3. IR3_CONST_ALLOC_IMAGE_DIMS: { cpp, pitch, array_pitch } */
      if (upload_dims && cbuf && max_dw && (cs->image_dims.mask & (1u << idx))) {
         uint32_t off = dims_base + cs->image_dims.off[idx];
         if (off + 3u <= 1024u) {
            cbuf[off + 0u] = iv->fmt.cpp;
            cbuf[off + 1u] = iv->pitch;
            cbuf[off + 2u] = iv->layer_stride;
            if (off + 3u > *max_dw) *max_dw = off + 3u;
         }
      }
   }
}

static void
a510_emit_gfx_textures(struct a510_cmd_buffer *cmd,
                       const struct ir3_shader_variant *v,
                       enum a4xx_state_block sb,
                       uint32_t tex_count_reg)
{
   A510IbWriter *ib = &cmd->ib;
   struct a510_pipeline_layout *pl = cmd->gfx_layout ? cmd->gfx_layout : cmd->gfx_pipeline->layout;
   bool stage_uses_tex = (v && (v->num_samp > 0 || v->image_mapping.num_tex > 0));
   uint32_t total_tex = pl ? pl->num_textures : 0u;
   if (v && v->image_mapping.num_tex > total_tex)
      total_tex = v->image_mapping.num_tex;
   if (!stage_uses_tex || !pl || (total_tex == 0u && pl->num_samplers == 0u)) {
      if (cmd->gfx_prog_dirty) {
         a510_ib_pkt4(ib, tex_count_reg, 1u);
         a510_ib_push(ib, 0u);
      }
      return;
   }

   struct a510_image_view *views[A510_MAX_TEXTURES] = { 0 };
   struct a510_sampler *samps[A510_MAX_SAMPLERS] = { 0 };
   for (uint32_t s = 0u; s < pl->set_count; ++s) {
      struct a510_descriptor_set *ds = cmd->gfx_sets[s];
      const struct a510_descriptor_set_layout *sl = (ds && ds->layout) ? ds->layout : pl->sets[s];
      if (!sl)
         continue;
      for (uint32_t bi = 0u; bi < sl->binding_count; ++bi) {
         const struct a510_descriptor_binding *db = &sl->bindings[bi];
         if (db->binding >= A510_MAX_BINDINGS_PER_SET)
            continue;
         int8_t ts = pl->tex_slot[s][db->binding];
         int8_t ss = pl->samp_slot[s][db->binding];
         for (uint32_t e = 0u; e < db->count && db->entry_offset + e < A510_MAX_ENTRIES_PER_SET; ++e) {
            uint32_t idx = db->entry_offset + e;
            if (ds && ts >= 0 && (uint32_t)ts + e < A510_MAX_TEXTURES)
               views[(uint32_t)ts + e] = ds->entries[idx].image_view;
            if (ss >= 0 && (uint32_t)ss + e < A510_MAX_SAMPLERS) {
               struct a510_sampler *smp = ds ? ds->entries[idx].sampler : NULL;
               if (!smp && db->has_immutable_samplers)
                  smp = sl->immutable_samplers[idx];
               samps[(uint32_t)ss + e] = smp;
            }
         }
      }
   }

   if (pl->num_samplers > 0u) {
      a510_ib_pkt7(ib, CP_LOAD_STATE4, 3u + 4u * pl->num_samplers);
      a510_ib_push(ib, CP_LOAD_STATE4_0_DST_OFF(0u) |
                       CP_LOAD_STATE4_0_STATE_SRC(SS4_DIRECT) |
                       CP_LOAD_STATE4_0_STATE_BLOCK(sb) |
                       CP_LOAD_STATE4_0_NUM_UNIT(pl->num_samplers));
      a510_ib_push(ib, CP_LOAD_STATE4_1_STATE_TYPE(ST4_SHADER) |
                       CP_LOAD_STATE4_1_EXT_SRC_ADDR(0u));
      a510_ib_push(ib, 0u);
      for (uint32_t i = 0u; i < pl->num_samplers; ++i) {
         if (samps[i]) {
            for (int k = 0; k < 4; ++k) a510_ib_push(ib, samps[i]->texsamp[k]);
         } else {
            for (int k = 0; k < 4; ++k) a510_ib_push(ib, 0u);
         }
      }
   }

   if (pl->num_textures > 0u) {
#ifdef A510_ENABLE_RP_XRAY
      if (sb == SB4_FS_TEX && (cmd->xray.w >= 512u || cmd->xray.h >= 512u) && !cmd->xray.has_draw) {
         uint32_t tx_sample = 0u;
         for (uint32_t ti = 0u; ti < pl->num_textures && tx_sample == 0u; ++ti) {
            struct a510_image_view *tiv = views[ti];
            if (tiv && tiv->image && tiv->image->mem && tiv->image->mem->mapped) {
               uint64_t boff = tiv->image->mem_offset + tiv->offset;
               if (boff < tiv->image->mem->size) {
                  uint64_t avail = MIN2(tiv->image->total_size, tiv->image->mem->size - boff);
                  const uint32_t *tp = (const uint32_t *)((const uint8_t *)tiv->image->mem->mapped + boff);
                  uint64_t n = avail / 4ull;
                  uint64_t st = n > 256ull ? (n / 256ull) : 1ull;
                  for (uint64_t k = 0ull; k < n; k += st) {
                     if (tp[k] != 0u) { tx_sample = tp[k]; break; }
                  }
               }
            }
         }
         cmd->xray.d_tx0 = tx_sample;
      }
#endif
      a510_ib_pkt7(ib, CP_LOAD_STATE4, 3u + 12u * pl->num_textures);
      a510_ib_push(ib, CP_LOAD_STATE4_0_DST_OFF(0u) |
                       CP_LOAD_STATE4_0_STATE_SRC(SS4_DIRECT) |
                       CP_LOAD_STATE4_0_STATE_BLOCK(sb) |
                       CP_LOAD_STATE4_0_NUM_UNIT(pl->num_textures));
      a510_ib_push(ib, CP_LOAD_STATE4_1_STATE_TYPE(ST4_CONSTANTS) |
                       CP_LOAD_STATE4_1_EXT_SRC_ADDR(0u));
      a510_ib_push(ib, 0u);
      for (uint32_t i = 0u; i < pl->num_textures; ++i) {
         struct a510_image_view *iv = views[i];
         if (iv && iv->image) {
            a510_cmd_mark_read_mem(cmd, iv->image->mem);
            uint64_t iova = iv->image->iova + iv->offset;
            a510_ib_push(ib, iv->texconst[0]);
            a510_ib_push(ib, iv->texconst[1]);
            a510_ib_push(ib, iv->texconst[2]);
            a510_ib_push(ib, iv->texconst[3]);
            a510_ib_push(ib, (uint32_t)(iova & 0xFFFFFFFFull));
            a510_ib_push(ib, iv->texconst[5] | (uint32_t)((iova >> 32) & 0x1FFFFull));
            for (int k = 6; k < 12; ++k) a510_ib_push(ib, 0u);
         } else {
            for (int k = 0; k < 12; ++k) a510_ib_push(ib, 0u);
         }
      }
   }

   a510_ib_pkt4(ib, tex_count_reg, 1u);
   a510_ib_push(ib, total_tex);
}

static void
a510_emit_gfx_ubos_ssbos_consts(struct a510_cmd_buffer *cmd,
                                const struct ir3_shader_variant *v,
                                uint64_t const_iova,
                                enum a4xx_state_block sb_shader,
                                enum a4xx_state_block sb_ssbo,
                                uint32_t push_dwords,
                                uint32_t max_const_dw,
                                bool is_vs,
                                bool emit_ssbos,
                                uint32_t first_vertex,
                                uint32_t first_instance,
                                bool indexed)
{
   A510IbWriter *ib = &cmd->ib;
   struct a510_pipeline_layout *pl = cmd->gfx_layout ? cmd->gfx_layout : cmd->gfx_pipeline->layout;
   const struct ir3_const_state *cs = ir3_const_state(v);

   /* Fast path when pipeline and descriptor sets are unchanged since previous draw:
    * immediates, consts_ubo, UBOs, SSBOs, and storage images are already resident in HLSQ/SP!
    * Only push constants and VS driver params (if changed) need tiny targeted updates. */
   if (!cmd->gfx_prog_dirty && !cmd->gfx_desc_dirty) {
      if (cmd->gfx_push_dirty && push_dwords > 0u) {
         uint32_t n = MIN2(push_dwords, max_const_dw ? max_const_dw : 1024u);
         if (n > 0u)
            a510_emit_stage_consts(ib, sb_shader, 0u, (const uint32_t *)cmd->push_consts, n);
      }
      if (is_vs && ir3_const_can_upload(&cs->allocs, IR3_CONST_ALLOC_DRIVER_PARAMS, v->constlen) &&
          (!cmd->emitted_dp_valid || cmd->emitted_dp_fv != first_vertex ||
           cmd->emitted_dp_fi != first_instance || cmd->emitted_dp_idx != indexed)) {
         struct ir3_driver_params_vs dp = {
            .draw_id = 0u,
            .vtxid_base = first_vertex,
            .instid_base = first_instance,
            .vtxcnt_max = 0u,
            .is_indexed_draw = indexed ? ~0u : 0u,
         };
         uint32_t base_vec4 = cs->allocs.consts[IR3_CONST_ALLOC_DRIVER_PARAMS].offset_vec4;
         uint32_t n = MIN2(cs->allocs.consts[IR3_CONST_ALLOC_DRIVER_PARAMS].size_vec4 * 4u,
                           (uint32_t)(sizeof(dp) / 4u));
         if (n > 0u)
            a510_emit_stage_consts(ib, sb_shader, base_vec4, (const uint32_t *)&dp, n);
         cmd->emitted_dp_valid = true;
         cmd->emitted_dp_fv = first_vertex;
         cmd->emitted_dp_fi = first_instance;
         cmd->emitted_dp_idx = indexed;
      }
      return;
   }

   /* Gather bound UBO addresses/CPU pointers */
   uint64_t ubo_iova[A510_MAX_UBOS] = { 0 };
   uint64_t ubo_range[A510_MAX_UBOS] = { 0 };
   void *ubo_cpu[A510_MAX_UBOS] = { 0 };
   if (pl && pl->num_ubos > 0u) {
      for (uint32_t s = 0u; s < pl->set_count; ++s) {
         struct a510_descriptor_set *ds = cmd->gfx_sets[s];
         if (!ds || !ds->layout) continue;
         for (uint32_t bi = 0u; bi < ds->layout->binding_count; ++bi) {
            const struct a510_descriptor_binding *db = &ds->layout->bindings[bi];
            if (db->binding >= A510_MAX_BINDINGS_PER_SET) continue;
            int8_t base_slot = pl->ubo_slot[s][db->binding];
            if (base_slot < 0) continue;
            for (uint32_t elem = 0u; elem < db->count && db->entry_offset + elem < A510_MAX_ENTRIES_PER_SET; ++elem) {
               uint32_t slot = (uint32_t)base_slot + elem;
               if (slot >= A510_MAX_UBOS) break;
               uint32_t idx = db->entry_offset + elem;
               uint32_t dyn = cmd->gfx_dyn_offsets[s][idx];
               const struct a510_descriptor_entry *e = &ds->entries[idx];
               if (e->buffer)
                  a510_cmd_mark_read_mem(cmd, e->buffer->mem);
               ubo_iova[slot] = e->iova + dyn;
               ubo_range[slot] = e->whole_size
                                    ? (e->range > dyn ? (e->range - dyn) : 0ull)
                                    : e->range;
               void *base_cpu = e->cpu_ptr;
               if (!base_cpu && e->buffer && e->buffer->mem && e->buffer->mem->mapped)
                  base_cpu = (uint8_t *)e->buffer->mem->mapped + e->buffer->mem_offset + e->buf_offset;
               ubo_cpu[slot] = base_cpu ? ((uint8_t *)base_cpu + dyn) : NULL;
            }
         }
      }
   }

   /* SSBO descriptors (SB4_SSBO is shared between VS and FS; emit ONCE per dirty draw!) */
   if (emit_ssbos && pl && pl->num_ssbos > 0u) {
      uint64_t ssbo_iova[A510_MAX_SSBOS] = { 0 };
      uint32_t ssbo_size[A510_MAX_SSBOS] = { 0 };
      for (uint32_t s = 0u; s < pl->set_count; ++s) {
         struct a510_descriptor_set *ds = cmd->gfx_sets[s];
         if (!ds || !ds->layout) continue;
         for (uint32_t bi = 0u; bi < ds->layout->binding_count; ++bi) {
            const struct a510_descriptor_binding *db = &ds->layout->bindings[bi];
            if (db->binding >= A510_MAX_BINDINGS_PER_SET) continue;
            int8_t base_slot = pl->ssbo_slot[s][db->binding];
            if (base_slot < 0) continue;
            for (uint32_t elem = 0u; elem < db->count && db->entry_offset + elem < A510_MAX_ENTRIES_PER_SET; ++elem) {
               uint32_t slot = (uint32_t)base_slot + elem;
               if (slot >= A510_MAX_SSBOS) break;
               uint32_t idx = db->entry_offset + elem;
               uint32_t dyn = cmd->gfx_dyn_offsets[s][idx];
               const struct a510_descriptor_entry *e = &ds->entries[idx];
               if (e->buffer) {
                  a510_cmd_mark_read_mem(cmd, e->buffer->mem);
                  a510_cmd_mark_written_mem(cmd, e->buffer->mem);
               }
               ssbo_iova[slot] = e->iova + dyn;
               uint64_t rng = e->whole_size
                                 ? (e->range > dyn ? (e->range - dyn) : 0ull)
                                 : e->range;
               ssbo_size[slot] = (uint32_t)MIN2(rng, 0xFFFFFFFFull);
            }
         }
      }
      uint32_t cnt = pl->num_ssbos;
      a510_ib_pkt7(ib, CP_LOAD_STATE4, 3u + 2u * cnt);
      a510_ib_push(ib, CP_LOAD_STATE4_0_DST_OFF(0u) | CP_LOAD_STATE4_0_STATE_SRC(SS4_DIRECT) |
                       CP_LOAD_STATE4_0_STATE_BLOCK(sb_ssbo) | CP_LOAD_STATE4_0_NUM_UNIT(cnt));
      a510_ib_push(ib, CP_LOAD_STATE4_1_STATE_TYPE(ST4_CONSTANTS));
      a510_ib_push(ib, 0u);
      for (uint32_t i = 0u; i < cnt; ++i) {
         uint32_t sz = ssbo_size[i];
         /* Guard against A510 WIDTH==0 quirk on exact 64 KiB multiples (e.g. 262144B ring buffer). */
         if (sz > 0xFFFFu && (sz & 0xFFFFu) == 0u)
            sz -= 4u;
         a510_ib_push(ib, A5XX_SSBO_1_0_WIDTH(sz & 0xFFFFu));
         a510_ib_push(ib, A5XX_SSBO_1_1_HEIGHT(sz >> 16));
      }

      a510_ib_pkt7(ib, CP_LOAD_STATE4, 3u + 2u * cnt);
      a510_ib_push(ib, CP_LOAD_STATE4_0_DST_OFF(0u) | CP_LOAD_STATE4_0_STATE_SRC(SS4_DIRECT) |
                       CP_LOAD_STATE4_0_STATE_BLOCK(sb_ssbo) | CP_LOAD_STATE4_0_NUM_UNIT(cnt));
      a510_ib_push(ib, CP_LOAD_STATE4_1_STATE_TYPE(ST4_UBO));
      a510_ib_push(ib, 0u);
      for (uint32_t i = 0u; i < cnt; ++i)
         a510_ib_addr(ib, ssbo_iova[i]);
   }

   /* Merge ALL stage constants into one flat buffer so A510's 4-vec4 upload unit never clobbers
    * adjacent allocations (push constants, driver params, UBO ranges, UBO ptrs, immediates). */
   uint32_t cbuf[1024];
   memset(cbuf, 0, sizeof(cbuf));
   uint32_t max_dw = 0u;

   if (push_dwords > 0u) {
      uint32_t n = MIN2(push_dwords, 1024u);
      memcpy(cbuf, cmd->push_consts, n * 4u);
      if (n > max_dw) max_dw = n;
   }

   /* VS Driver params (draw_id, vtxid_base = firstVertex, instid_base = firstInstance) */
   if (is_vs && ir3_const_can_upload(&cs->allocs, IR3_CONST_ALLOC_DRIVER_PARAMS, v->constlen)) {
      struct ir3_driver_params_vs dp = {
         .draw_id = 0u,
         .vtxid_base = first_vertex,
         .instid_base = first_instance,
         .vtxcnt_max = 0u,
         .is_indexed_draw = indexed ? ~0u : 0u,
      };
      uint32_t base = cs->allocs.consts[IR3_CONST_ALLOC_DRIVER_PARAMS].offset_vec4 * 4u;
      uint32_t n = MIN2(cs->allocs.consts[IR3_CONST_ALLOC_DRIVER_PARAMS].size_vec4 * 4u,
                        (uint32_t)(sizeof(dp) / 4u));
      if (base + n <= 1024u) {
         memcpy(&cbuf[base], &dp, n * 4u);
         if (base + n > max_dw) max_dw = base + n;
      }
      cmd->emitted_dp_valid = true;
      cmd->emitted_dp_fv = first_vertex;
      cmd->emitted_dp_fi = first_instance;
      cmd->emitted_dp_idx = indexed;
   }

   /* Lowered shader constant_data (and unaligned UBO fallback only; aligned UBOs use GPU SS4_INDIRECT below
    * so vkCmdUpdateBuffer / vkCmdCopyBuffer / late CPU UBO updates are never stale at record time). */
   for (uint32_t i = 0u; i < cs->ubo_state.num_enabled; ++i) {
      const struct ir3_ubo_range *r = &cs->ubo_state.range[i];
      uint32_t dst_vec4 = r->offset / 16u;
      uint32_t base = dst_vec4 * 4u;
      uint32_t bytes = (r->end > r->start) ? (r->end - r->start) : 0u;
      if (bytes == 0u || base >= 1024u) continue;
      if (cs->consts_ubo.idx >= 0 && r->ubo.block == (uint32_t)cs->consts_ubo.idx) {
         if (v->constant_data && r->start < v->constant_data_size) {
            uint32_t avail = MIN2(bytes, v->constant_data_size - r->start);
            uint32_t dw = MIN2(DIV_ROUND_UP(avail, 4u), 1024u - base);
            memcpy(&cbuf[base], (const uint8_t *)v->constant_data + r->start, MIN2(avail, dw * 4u));
            if (base + dw > max_dw) max_dw = base + dw;
         }
      } else if (r->ubo.block < A510_MAX_UBOS && ubo_iova[r->ubo.block]) {
         uint64_t src_addr = ubo_iova[r->ubo.block] + r->start;
         if (((dst_vec4 & 3u) != 0u || (src_addr & 0xFull) != 0ull) && ubo_cpu[r->ubo.block]) {
            uint64_t max_avail = (ubo_range[r->ubo.block] > r->start) ? (ubo_range[r->ubo.block] - r->start) : 0ull;
            uint32_t copy_bytes = (uint32_t)MIN2((uint64_t)bytes, max_avail);
            uint32_t dw = MIN2(DIV_ROUND_UP(bytes, 4u), 1024u - base);
            if (copy_bytes > 0u)
               memcpy(&cbuf[base], (const uint8_t *)ubo_cpu[r->ubo.block] + r->start, MIN2(copy_bytes, dw * 4u));
            if (base + dw > max_dw) max_dw = base + dw;
         }
      }
   }

   /* UBO base pointers (for dynamic/non-lowered UBO loads and shader consts_ubo LUTs) */
   uint32_t ptr_ubos = MAX2(pl ? pl->num_ubos : 0u, cs->num_ubos);
   if (ptr_ubos > 0u &&
       ir3_const_can_upload(&cs->allocs, IR3_CONST_ALLOC_UBO_PTRS, v->constlen)) {
      uint32_t base = cs->allocs.consts[IR3_CONST_ALLOC_UBO_PTRS].offset_vec4 * 4u;
      for (uint32_t u = 0u; u < ptr_ubos && base + u * 2u + 2u <= 1024u; ++u) {
         uint64_t addr = (u < A510_MAX_UBOS) ? ubo_iova[u] : 0ull;
         if (cs->consts_ubo.idx >= 0 && u == (uint32_t)cs->consts_ubo.idx)
            addr = const_iova;
         cbuf[base + u * 2u] = (uint32_t)(addr & 0xFFFFFFFFull);
         cbuf[base + u * 2u + 1u] = (uint32_t)(addr >> 32);
      }
      if (base + ptr_ubos * 2u > max_dw) max_dw = MIN2(base + ptr_ubos * 2u, 1024u);
   }

   /* Storage images (imageLoad -> SB4_FS_TEX, imageStore -> SB4_SSBO + IMAGE_DIMS) */
   if (!is_vs && pl && pl->num_images > 0u) {
      a510_emit_storage_images(cmd, pl, cmd->gfx_sets, v, SB4_FS_TEX, sb_ssbo, cbuf, &max_dw);
   }

   /* IR3 immediate constants */
   if (v->imm_state.count > 0u) {
      uint32_t base = cs->allocs.max_const_offset_vec4 * 4u;
      uint32_t n = MIN2(v->imm_state.count, 1024u - MIN2(base, 1024u));
      if (n > 0u) {
         memcpy(&cbuf[base], v->imm_state.values, n * 4u);
         if (base + n > max_dw) max_dw = base + n;
      }
   }

   if (max_dw > 0u) {
      if (max_const_dw > 0u && max_dw > max_const_dw)
         max_dw = max_const_dw;
      a510_emit_stage_consts(ib, sb_shader, 0u, cbuf, max_dw);
   }

   /* GPU-side indirect load (SS4_INDIRECT, matching Mesa fd5_emit_const_bo) for all aligned UBO ranges. */
   uint32_t max_const_vec4 = max_const_dw / 4u;
   for (uint32_t i = 0u; i < cs->ubo_state.num_enabled; ++i) {
      const struct ir3_ubo_range *r = &cs->ubo_state.range[i];
      uint32_t dst_vec4 = r->offset / 16u;
      uint32_t bytes = (r->end > r->start) ? (r->end - r->start) : 0u;
      if (bytes == 0u || (max_const_vec4 > 0u && dst_vec4 >= max_const_vec4)) continue;
      if (cs->consts_ubo.idx >= 0 && r->ubo.block == (uint32_t)cs->consts_ubo.idx) continue;
      if (r->ubo.block < A510_MAX_UBOS && ubo_iova[r->ubo.block]) {
         uint64_t src_addr = ubo_iova[r->ubo.block] + r->start;
         if ((dst_vec4 & 3u) == 0u && (src_addr & 0xFull) == 0ull) {
            uint32_t units = align(DIV_ROUND_UP(bytes, 16u), 4u);
            if (max_const_vec4 > 0u && dst_vec4 + units > max_const_vec4)
               units = (max_const_vec4 - dst_vec4) & ~3u;
            if (units > 0u) {
               a510_ib_pkt7(ib, CP_LOAD_STATE4, 3u);
               a510_ib_push(ib, CP_LOAD_STATE4_0_DST_OFF(dst_vec4) |
                                CP_LOAD_STATE4_0_STATE_SRC(SS4_INDIRECT) |
                                CP_LOAD_STATE4_0_STATE_BLOCK(sb_shader) |
                                CP_LOAD_STATE4_0_NUM_UNIT(units));
               a510_ib_push(ib, CP_LOAD_STATE4_1_STATE_TYPE(ST4_CONSTANTS) |
                                CP_LOAD_STATE4_1_EXT_SRC_ADDR((uint32_t)(src_addr & 0xFFFFFFFFull)));
               a510_ib_push(ib, (uint32_t)(src_addr >> 32));
            }
         }
      }
   }
}

static void
a510_emit_graphics_draw_state(struct a510_cmd_buffer *cmd,
                              bool indexed,
                              uint32_t first_vertex,
                              uint32_t first_instance)
{
   A510IbWriter *ib = &cmd->ib;
   struct a510_pipeline *pipe = cmd->gfx_pipeline;
   struct a510_framebuffer *fb = cmd->framebuffer;
   const struct ir3_shader_variant *fs = pipe->fs_variant;
   const struct a510_rp_subpass *sp = a510_cur_subpass(cmd);
   uint32_t nr_cbufs = sp ? sp->color_count : 0u;

   /* 1. Render target component mask (only on renderpass/subpass/pipeline change) */
   if (cmd->gfx_rp_dirty || cmd->gfx_prog_dirty) {
      uint32_t rt_comp[8] = { 0 };
      for (uint32_t i = 0u; i < nr_cbufs && i < 8u; ++i) {
         uint32_t att_idx = sp->color_attachments[i];
         if (att_idx != VK_ATTACHMENT_UNUSED &&
             (!fb || (att_idx < fb->attachment_count && fb->attachments[att_idx])))
            rt_comp[i] = 0xfu;
      }
      a510_ib_pkt4(ib, REG_A5XX_RB_RENDER_COMPONENTS, 1u);
      a510_ib_push(ib, A5XX_RB_RENDER_COMPONENTS_RT0(rt_comp[0]) |
                       A5XX_RB_RENDER_COMPONENTS_RT1(rt_comp[1]) |
                       A5XX_RB_RENDER_COMPONENTS_RT2(rt_comp[2]) |
                       A5XX_RB_RENDER_COMPONENTS_RT3(rt_comp[3]) |
                       A5XX_RB_RENDER_COMPONENTS_RT4(rt_comp[4]) |
                       A5XX_RB_RENDER_COMPONENTS_RT5(rt_comp[5]) |
                       A5XX_RB_RENDER_COMPONENTS_RT6(rt_comp[6]) |
                       A5XX_RB_RENDER_COMPONENTS_RT7(rt_comp[7]));
   }

   /* 2. Alpha / Stencil / Depth */
   if (cmd->gfx_prog_dirty || cmd->gfx_rp_dirty) {
      a510_ib_pkt4(ib, REG_A5XX_RB_ALPHA_CONTROL, 1u);
      a510_ib_push(ib, 0u);
      a510_ib_pkt4(ib, REG_A5XX_RB_STENCIL_CONTROL, 1u);
      a510_ib_push(ib, pipe->rb_stencil_control);
      bool fragz = fs->no_earlyz || fs->has_kill || fs->writes_pos;
      a510_ib_pkt4(ib, REG_A5XX_RB_DEPTH_CNTL, 1u);
      a510_ib_push(ib, pipe->rb_depth_cntl);
      a510_ib_pkt4(ib, REG_A5XX_RB_DEPTH_PLANE_CNTL, 1u);
      a510_ib_push(ib, COND(fragz, A5XX_RB_DEPTH_PLANE_CNTL_FRAG_WRITES_Z) |
                       COND(fragz && fs->fragcoord_compmask != 0u, A5XX_RB_DEPTH_PLANE_CNTL_UNK1));
      a510_ib_pkt4(ib, REG_A5XX_GRAS_SU_DEPTH_PLANE_CNTL, 1u);
      a510_ib_push(ib, COND(fragz, A5XX_GRAS_SU_DEPTH_PLANE_CNTL_FRAG_WRITES_Z) |
                       COND(fragz && fs->fragcoord_compmask != 0u, A5XX_GRAS_SU_DEPTH_PLANE_CNTL_UNK1));
   }
   if (cmd->gfx_prog_dirty || cmd->gfx_stencil_dirty) {
      uint32_t sref_f = pipe->rb_stencilrefmask;
      uint32_t sref_b = pipe->rb_stencilrefmask_bf;
      if (pipe->dynamic_stencil_reference) {
         sref_f = (sref_f & ~0xFFu) | A5XX_RB_STENCILREFMASK_STENCILREF(cmd->stencil_ref[0]);
         sref_b = (sref_b & ~0xFFu) | A5XX_RB_STENCILREFMASK_BF_STENCILREF(cmd->stencil_ref[1]);
      }
      a510_ib_pkt4(ib, REG_A5XX_RB_STENCILREFMASK, 2u);
      a510_ib_push(ib, sref_f);
      a510_ib_push(ib, sref_b);
   }

   /* 3. Scissor & Viewport (emit CP_WAIT_FOR_IDLE + GRAS_CL_VPORT ONLY when viewport values change!) */
   uint32_t fb_w = fb ? fb->width : 64u;
   uint32_t fb_h = fb ? fb->height : 64u;
   if (cmd->gfx_sc_dirty || cmd->gfx_prog_dirty || !cmd->emitted_sc_valid) {
      VkRect2D sc = { { 0, 0 }, { fb_w, fb_h } };
      if (pipe->dynamic_scissor && cmd->scissor_set)
         sc = cmd->scissor;
      else if (pipe->has_static_scissor)
         sc = pipe->static_scissor;
      uint64_t sminx = (uint64_t)MAX2(sc.offset.x, 0);
      uint64_t sminy = (uint64_t)MAX2(sc.offset.y, 0);
      uint64_t smaxx = (sc.extent.width > 0u) ? (sminx + (uint64_t)sc.extent.width - 1ull) : sminx;
      uint64_t smaxy = (sc.extent.height > 0u) ? (sminy + (uint64_t)sc.extent.height - 1ull) : sminy;
      uint32_t minx = (uint32_t)MIN2(sminx, 16383ull);
      uint32_t miny = (uint32_t)MIN2(sminy, 16383ull);
      uint32_t maxx = (uint32_t)MIN2(smaxx, 16383ull);
      uint32_t maxy = (uint32_t)MIN2(smaxy, 16383ull);
      if (maxx < minx) maxx = minx;
      if (maxy < miny) maxy = miny;
      uint32_t cur_sc[4] = { minx, miny, maxx, maxy };
      if (!cmd->emitted_sc_valid || memcmp(cmd->emitted_sc, cur_sc, sizeof(cur_sc)) != 0) {
         a510_ib_pkt4(ib, REG_A5XX_GRAS_SC_SCREEN_SCISSOR_TL_0, 2u);
         a510_ib_push(ib, A5XX_GRAS_SC_SCREEN_SCISSOR_TL_0_X(minx) | A5XX_GRAS_SC_SCREEN_SCISSOR_TL_0_Y(miny));
         a510_ib_push(ib, A5XX_GRAS_SC_SCREEN_SCISSOR_BR_0_X(maxx) | A5XX_GRAS_SC_SCREEN_SCISSOR_BR_0_Y(maxy));
         a510_ib_pkt4(ib, REG_A5XX_GRAS_SC_VIEWPORT_SCISSOR_TL_0, 2u);
         a510_ib_push(ib, A5XX_GRAS_SC_VIEWPORT_SCISSOR_TL_0_X(minx) | A5XX_GRAS_SC_VIEWPORT_SCISSOR_TL_0_Y(miny));
         a510_ib_push(ib, A5XX_GRAS_SC_VIEWPORT_SCISSOR_BR_0_X(maxx) | A5XX_GRAS_SC_VIEWPORT_SCISSOR_BR_0_Y(maxy));
         memcpy(cmd->emitted_sc, cur_sc, sizeof(cur_sc));
         cmd->emitted_sc_valid = true;
      }
   }

   if (cmd->gfx_vp_dirty || cmd->gfx_prog_dirty || !cmd->emitted_vp_valid) {
      VkViewport vp = { 0.0f, 0.0f, (float)fb_w, (float)fb_h, 0.0f, 1.0f };
      if (pipe->dynamic_viewport && cmd->viewport_set)
         vp = cmd->viewport;
      else if (pipe->has_static_viewport)
         vp = pipe->static_viewport;

      float xscale = vp.width * 0.5f;
      float xoff = vp.x + xscale;
      float yscale = vp.height * 0.5f;
      float yoff = vp.y + yscale;
      float zscale = vp.maxDepth - vp.minDepth;
      float zoff = vp.minDepth;
      float cur_vp[6] = { xoff, xscale, yoff, yscale, zoff, zscale };
      if (!cmd->emitted_vp_valid || memcmp(cmd->emitted_vp, cur_vp, sizeof(cur_vp)) != 0) {
         a510_ib_pkt7(ib, CP_WAIT_FOR_IDLE, 0u);
         a510_ib_pkt4(ib, REG_A5XX_GRAS_CL_VPORT_XOFFSET_0, 6u);
         a510_ib_push(ib, A5XX_GRAS_CL_VPORT_XOFFSET_0(xoff));
         a510_ib_push(ib, A5XX_GRAS_CL_VPORT_XSCALE_0(xscale));
         a510_ib_push(ib, A5XX_GRAS_CL_VPORT_YOFFSET_0(yoff));
         a510_ib_push(ib, A5XX_GRAS_CL_VPORT_YSCALE_0(yscale));
         a510_ib_push(ib, A5XX_GRAS_CL_VPORT_ZOFFSET_0(zoff));
         a510_ib_push(ib, A5XX_GRAS_CL_VPORT_ZSCALE_0(zscale));
         memcpy(cmd->emitted_vp, cur_vp, sizeof(cur_vp));
         cmd->emitted_vp_valid = true;
      }
   }

   /* 4. Emit VS + FS shaders & linkage (ONLY on pipeline change!) */
   if (cmd->gfx_prog_dirty) {
      uint32_t vs_const_dw = 0u, fs_const_dw = 0u;
      cmd->gfx_cached_max_loc = a510_emit_graphics_program(cmd, &vs_const_dw, &fs_const_dw);
      cmd->gfx_cached_vs_const_dw = vs_const_dw;
      cmd->gfx_cached_fs_const_dw = fs_const_dw;
   }
   uint32_t max_loc = cmd->gfx_cached_max_loc;
   uint32_t vs_const_dw = cmd->gfx_cached_vs_const_dw;
   uint32_t fs_const_dw = cmd->gfx_cached_fs_const_dw;

   /* 5. Rasterizer & PC_PRIMITIVE_CNTL */
   if (cmd->gfx_prog_dirty || cmd->gfx_rp_dirty) {
      a510_ib_pkt4(ib, REG_A5XX_GRAS_SU_CNTL, 1u);
      a510_ib_push(ib, pipe->gras_su_cntl);
      a510_ib_pkt4(ib, REG_A5XX_GRAS_SU_POINT_MINMAX, 2u);
      a510_ib_push(ib, A5XX_GRAS_SU_POINT_MINMAX_MIN(1.0f) | A5XX_GRAS_SU_POINT_MINMAX_MAX(4092.0f));
      a510_ib_push(ib, A5XX_GRAS_SU_POINT_SIZE(1.0f));
      a510_ib_pkt4(ib, REG_A5XX_GRAS_SU_POLY_OFFSET_SCALE, 3u);
      a510_ib_push(ib, 0u); a510_ib_push(ib, 0u); a510_ib_push(ib, 0u);
      a510_ib_pkt4(ib, REG_A5XX_PC_RASTER_CNTL, 1u);
      a510_ib_push(ib, pipe->pc_raster_cntl);
      a510_ib_pkt4(ib, REG_A5XX_GRAS_CL_CNTL, 1u);
      a510_ib_push(ib, pipe->gras_cl_cntl);
   }
   if (cmd->gfx_prog_dirty || pipe->primitive_restart) {
      a510_ib_pkt4(ib, REG_A5XX_PC_PRIMITIVE_CNTL, 1u);
      a510_ib_push(ib, pipe->pc_primitive_cntl |
                       A5XX_PC_PRIMITIVE_CNTL_STRIDE_IN_VPC(max_loc) |
                       COND(pipe->primitive_restart && indexed, A5XX_PC_PRIMITIVE_CNTL_PRIMITIVE_RESTART));
   }

   /* 6. FS Output Control */
   if (cmd->gfx_prog_dirty || cmd->gfx_rp_dirty) {
      uint32_t posz_regid = ir3_find_output_regid(fs, FRAG_RESULT_DEPTH);
      uint32_t out_nr = pipe->rasterizer_discard ? 0u : nr_cbufs;
      a510_ib_pkt4(ib, REG_A5XX_RB_FS_OUTPUT_CNTL, 1u);
      a510_ib_push(ib, A5XX_RB_FS_OUTPUT_CNTL_MRT(out_nr) |
                       COND(fs->writes_pos, A5XX_RB_FS_OUTPUT_CNTL_FRAG_WRITES_Z));
      a510_ib_pkt4(ib, REG_A5XX_SP_FS_OUTPUT_CNTL, 1u);
      a510_ib_push(ib, A5XX_SP_FS_OUTPUT_CNTL_MRT(out_nr) |
                       A5XX_SP_FS_OUTPUT_CNTL_DEPTH_REGID(posz_regid) |
                       A5XX_SP_FS_OUTPUT_CNTL_SAMPLEMASK_REGID(regid(63, 0)));

      /* 7. Blend state (static per pipeline) */
      for (uint32_t i = 0u; i < A510_MAX_COLOR_ATTACHMENTS; ++i) {
         a510_ib_pkt4(ib, REG_A5XX_RB_MRT_CONTROL(i), 1u);
         a510_ib_push(ib, pipe->rb_mrt_control[i]);
         a510_ib_pkt4(ib, REG_A5XX_RB_MRT_BLEND_CONTROL(i), 1u);
         a510_ib_push(ib, pipe->rb_mrt_blend_control[i]);
      }
      a510_ib_pkt4(ib, REG_A5XX_SP_BLEND_CNTL, 1u);
      a510_ib_push(ib, pipe->sp_blend_cntl);
      a510_ib_pkt4(ib, REG_A5XX_RB_BLEND_CNTL, 1u);
      a510_ib_push(ib, pipe->rb_blend_cntl | A5XX_RB_BLEND_CNTL_SAMPLE_MASK(pipe->sample_mask));
   }

   if (cmd->gfx_prog_dirty || cmd->gfx_blend_const_dirty) {
      const float *bc = (pipe->dynamic_blend_constants && cmd->blend_constants_set)
                           ? cmd->blend_constants : pipe->static_blend_constants;
      a510_ib_pkt4(ib, REG_A5XX_RB_BLEND_RED, 8u);
      a510_ib_push(ib, A5XX_RB_BLEND_RED_FLOAT(bc[0]) |
                       A5XX_RB_BLEND_RED_UINT((uint32_t)(CLAMP(bc[0], 0.0f, 1.0f) * 255.0f)) |
                       A5XX_RB_BLEND_RED_SINT((int32_t)(CLAMP(bc[0], -1.0f, 1.0f) * 127.0f)));
      a510_ib_push(ib, A5XX_RB_BLEND_RED_F32(bc[0]));
      a510_ib_push(ib, A5XX_RB_BLEND_GREEN_FLOAT(bc[1]) |
                       A5XX_RB_BLEND_GREEN_UINT((uint32_t)(CLAMP(bc[1], 0.0f, 1.0f) * 255.0f)) |
                       A5XX_RB_BLEND_GREEN_SINT((int32_t)(CLAMP(bc[1], -1.0f, 1.0f) * 127.0f)));
      a510_ib_push(ib, A5XX_RB_BLEND_GREEN_F32(bc[1]));
      a510_ib_push(ib, A5XX_RB_BLEND_BLUE_FLOAT(bc[2]) |
                       A5XX_RB_BLEND_BLUE_UINT((uint32_t)(CLAMP(bc[2], 0.0f, 1.0f) * 255.0f)) |
                       A5XX_RB_BLEND_BLUE_SINT((int32_t)(CLAMP(bc[2], -1.0f, 1.0f) * 127.0f)));
      a510_ib_push(ib, A5XX_RB_BLEND_BLUE_F32(bc[2]));
      a510_ib_push(ib, A5XX_RB_BLEND_ALPHA_FLOAT(bc[3]) |
                       A5XX_RB_BLEND_ALPHA_UINT((uint32_t)(CLAMP(bc[3], 0.0f, 1.0f) * 255.0f)) |
                       A5XX_RB_BLEND_ALPHA_SINT((int32_t)(CLAMP(bc[3], -1.0f, 1.0f) * 127.0f)));
      a510_ib_push(ib, A5XX_RB_BLEND_ALPHA_F32(bc[3]));
   }

   /* 8. Vertex fetch buffers & VS/FS textures, SSBOs, UBOs, push constants, immediates */
   if (cmd->gfx_vtx_dirty || cmd->gfx_prog_dirty)
      a510_emit_vertex_inputs(cmd);
   if (cmd->gfx_desc_dirty || cmd->gfx_prog_dirty) {
      a510_emit_gfx_textures(cmd, pipe->vs_variant, SB4_VS_TEX, REG_A5XX_TPL1_VS_TEX_COUNT);
      a510_emit_gfx_textures(cmd, pipe->fs_variant, SB4_FS_TEX, REG_A5XX_TPL1_FS_TEX_COUNT);
   }
   a510_emit_gfx_ubos_ssbos_consts(cmd, pipe->vs_variant, pipe->vs_const_iova, SB4_VS_SHADER, SB4_SSBO,
                                   pipe->vs_push_dwords, vs_const_dw, true, true,
                                   first_vertex, first_instance, indexed);
   a510_emit_gfx_ubos_ssbos_consts(cmd, pipe->fs_variant, pipe->fs_const_iova, SB4_FS_SHADER, SB4_SSBO,
                                   pipe->fs_push_dwords, fs_const_dw, false, false,
                                   0u, 0u, false);

   /* FramebufferFetch reads the active linear color attachment through TPL1 (isam).
    * Flush prior RB/CCU writes in BYPASS mode to DRAM and invalidate UCHE/TPL1 so
    * every draw observes rasterization-ordered color attachment contents. */
   if (pipe->uses_input_attachment) {
      a510_ib_pkt7(ib, CP_WAIT_FOR_IDLE, 0u);
      a510_emit_event_write(cmd, PC_CCU_FLUSH_COLOR_TS, true);
      a510_emit_uche_invalidate(ib);
      a510_ib_pkt7(ib, CP_WAIT_FOR_IDLE, 0u);
   }

   cmd->gfx_prog_dirty = false;
   cmd->gfx_rp_dirty = false;
   cmd->gfx_vp_dirty = false;
   cmd->gfx_sc_dirty = false;
   cmd->gfx_blend_const_dirty = false;
   cmd->gfx_stencil_dirty = false;
   cmd->gfx_vtx_dirty = false;
   cmd->gfx_desc_dirty = false;
   cmd->gfx_push_dirty = false;
}

static uint32_t
a510_draw_initiator(enum pc_di_primtype prim, enum pc_di_src_sel src, enum a4xx_index_size idx)
{
   return CP_DRAW_INDX_OFFSET_0_PRIM_TYPE(prim) |
          CP_DRAW_INDX_OFFSET_0_SOURCE_SELECT(src) |
          CP_DRAW_INDX_OFFSET_0_VIS_CULL(IGNORE_VISIBILITY) |
          CP_DRAW_INDX_OFFSET_0_INDEX_SIZE(idx);
}

static bool
a510_scissor_is_empty(const struct a510_cmd_buffer *cmd)
{
   const struct a510_pipeline *pipe = cmd->gfx_pipeline;
   if (pipe->dynamic_scissor && cmd->scissor_set)
      return (cmd->scissor.extent.width == 0u || cmd->scissor.extent.height == 0u);
   if (pipe->has_static_scissor)
      return (pipe->static_scissor.extent.width == 0u || pipe->static_scissor.extent.height == 0u);
   return false;
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdDraw(VkCommandBuffer commandBuffer,
             uint32_t vertexCount,
             uint32_t instanceCount,
             uint32_t firstVertex,
             uint32_t firstInstance)
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   if (!cmd->gfx_pipeline || !cmd->gfx_pipeline->fs_variant || cmd->gfx_pipeline->rasterizer_discard ||
       vertexCount == 0u || instanceCount == 0u || a510_scissor_is_empty(cmd))
      return;
   uint32_t need_dw = (cmd->gfx_prog_dirty || cmd->gfx_desc_dirty) ? 2560u : 256u;
   if (!a510_cmd_ensure_space(cmd, need_dw))
      return;

   cmd->draw_count++;
   a510_emit_graphics_draw_state(cmd, false, firstVertex, firstInstance);
#ifdef A510_ENABLE_RP_XRAY
   if ((cmd->xray.w >= 512u || cmd->xray.h >= 512u) && !cmd->xray.has_draw) {
      struct a510_pipeline *p = cmd->gfx_pipeline;
      struct a510_pipeline_layout *pl = cmd->gfx_layout ? cmd->gfx_layout : p->layout;
      VkViewport dvp = (p->dynamic_viewport && cmd->viewport_set) ? cmd->viewport :
                       (p->has_static_viewport ? p->static_viewport : (VkViewport){0,0,(float)cmd->xray.w,(float)cmd->xray.h,0,1});
      VkRect2D dsc = (p->dynamic_scissor && cmd->scissor_set) ? cmd->scissor :
                     (p->has_static_scissor ? p->static_scissor : (VkRect2D){{0,0},{cmd->xray.w,cmd->xray.h}});
      cmd->xray.has_draw = true;
      cmd->xray.d_idx = false;
      cmd->xray.d_cnt = vertexCount;
      cmd->xray.d_va = p->va_count;
      cmd->xray.d_su = p->gras_su_cntl;
      cmd->xray.d_z = p->rb_depth_cntl;
      cmd->xray.d_st = p->rb_stencil_control;
      cmd->xray.d_bl = p->rb_mrt_control[0];
      cmd->xray.d_pt = (uint32_t)p->prim_type;
      cmd->xray.vp_x = (int32_t)dvp.x;
      cmd->xray.vp_y = (int32_t)dvp.y;
      cmd->xray.vp_w = (int32_t)dvp.width;
      cmd->xray.vp_h = (int32_t)dvp.height;
      cmd->xray.sc_w = dsc.extent.width;
      cmd->xray.sc_h = dsc.extent.height;
      cmd->xray.pc_dwords = p->vs_push_dwords;
      memcpy(&cmd->xray.pc0, cmd->push_consts, 4u);
      cmd->xray.d_tex = pl ? pl->num_textures : 0u;
      cmd->xray.d_ubo = pl ? pl->num_ubos : 0u;
      cmd->xray.d_ssbo = pl ? pl->num_ssbos : 0u;
   }
#endif

   A510IbWriter *ib = &cmd->ib;
   a510_ib_pkt4(ib, REG_A5XX_VFD_INDEX_OFFSET, 2u);
   a510_ib_push(ib, firstVertex);
   a510_ib_push(ib, firstInstance);
   a510_ib_pkt4(ib, REG_A5XX_PC_RESTART_INDEX, 1u);
   a510_ib_push(ib, 0xffffffffu);

   a510_ib_pkt4(ib, REG_A5XX_RB_RENDER_CNTL, 1u);
   a510_ib_push(ib, 0x00000008u);
   a510_ib_pkt4(ib, REG_A5XX_GRAS_SC_CNTL, 1u);
   a510_ib_push(ib, 0x00000008u);

   a510_ib_pkt7(ib, CP_DRAW_INDX_OFFSET, 3u);
   a510_ib_push(ib, a510_draw_initiator(cmd->gfx_pipeline->prim_type, DI_SRC_SEL_AUTO_INDEX, INDEX4_SIZE_32_BIT));
   a510_ib_push(ib, instanceCount);
   a510_ib_push(ib, vertexCount);
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdDrawIndexed(VkCommandBuffer commandBuffer,
                    uint32_t indexCount,
                    uint32_t instanceCount,
                    uint32_t firstIndex,
                    int32_t vertexOffset,
                    uint32_t firstInstance)
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   if (!cmd->gfx_pipeline || !cmd->gfx_pipeline->fs_variant || cmd->gfx_pipeline->rasterizer_discard ||
       !cmd->index_buffer || indexCount == 0u || instanceCount == 0u || a510_scissor_is_empty(cmd))
      return;
   uint32_t need_dw = (cmd->gfx_prog_dirty || cmd->gfx_desc_dirty) ? 2560u : 256u;
   if (!a510_cmd_ensure_space(cmd, need_dw))
      return;

   a510_cmd_mark_read_mem(cmd, cmd->index_buffer->mem);
   cmd->draw_count++;
   a510_emit_graphics_draw_state(cmd, true, (uint32_t)vertexOffset, firstInstance);
   uint32_t idx_bytes = (cmd->index_type == VK_INDEX_TYPE_UINT16) ? 2u : 4u;
   enum a4xx_index_size idx_sz = (cmd->index_type == VK_INDEX_TYPE_UINT16)
                                    ? INDEX4_SIZE_16_BIT : INDEX4_SIZE_32_BIT;
   uint64_t idx_off = cmd->index_offset + (uint64_t)firstIndex * idx_bytes;
   uint64_t idx_addr = cmd->index_buffer->iova + idx_off;
   uint64_t rem_bytes = (cmd->index_buffer->vk.size > idx_off) ? (cmd->index_buffer->vk.size - idx_off) : 0ull;
   uint32_t max_indices = (uint32_t)(rem_bytes / idx_bytes);

#ifdef A510_ENABLE_RP_XRAY
   if ((cmd->xray.w >= 512u || cmd->xray.h >= 512u) && !cmd->xray.has_draw) {
      struct a510_pipeline *p = cmd->gfx_pipeline;
      struct a510_pipeline_layout *pl = cmd->gfx_layout ? cmd->gfx_layout : p->layout;
      VkViewport dvp = (p->dynamic_viewport && cmd->viewport_set) ? cmd->viewport :
                       (p->has_static_viewport ? p->static_viewport : (VkViewport){0,0,(float)cmd->xray.w,(float)cmd->xray.h,0,1});
      VkRect2D dsc = (p->dynamic_scissor && cmd->scissor_set) ? cmd->scissor :
                     (p->has_static_scissor ? p->static_scissor : (VkRect2D){{0,0},{cmd->xray.w,cmd->xray.h}});
      cmd->xray.has_draw = true;
      cmd->xray.d_idx = true;
      cmd->xray.d_cnt = indexCount;
      cmd->xray.d_va = p->va_count;
      cmd->xray.d_su = p->gras_su_cntl;
      cmd->xray.d_z = p->rb_depth_cntl;
      cmd->xray.d_st = p->rb_stencil_control;
      cmd->xray.d_bl = p->rb_mrt_control[0];
      cmd->xray.d_pt = (uint32_t)p->prim_type;
      cmd->xray.vp_x = (int32_t)dvp.x;
      cmd->xray.vp_y = (int32_t)dvp.y;
      cmd->xray.vp_w = (int32_t)dvp.width;
      cmd->xray.vp_h = (int32_t)dvp.height;
      cmd->xray.sc_w = dsc.extent.width;
      cmd->xray.sc_h = dsc.extent.height;
      cmd->xray.idx_type = (uint32_t)cmd->index_type;
      cmd->xray.vtx_off = vertexOffset;
      for (uint32_t k = 0u; k < 4u; ++k) cmd->xray.idx_vals[k] = 999u;
      if (cmd->index_buffer->mem && cmd->index_buffer->mem->mapped) {
         const uint8_t *ip = (const uint8_t *)cmd->index_buffer->mem->mapped + cmd->index_buffer->mem_offset + idx_off;
         uint32_t cnt = MIN2(indexCount, 4u);
         for (uint32_t k = 0u; k < cnt && (k + 1u) * idx_bytes <= rem_bytes; ++k) {
            if (idx_bytes == 2u) {
               uint16_t v16 = 0u; memcpy(&v16, ip + k * 2u, 2u); cmd->xray.idx_vals[k] = v16;
            } else {
               uint32_t v32 = 0u; memcpy(&v32, ip + k * 4u, 4u); cmd->xray.idx_vals[k] = v32;
            }
         }
      }
      cmd->xray.pc_dwords = p->vs_push_dwords;
      memcpy(&cmd->xray.pc0, cmd->push_consts, 4u);
      cmd->xray.d_tex = pl ? pl->num_textures : 0u;
      cmd->xray.d_ubo = pl ? pl->num_ubos : 0u;
      cmd->xray.d_ssbo = pl ? pl->num_ssbos : 0u;
   }
#endif

   A510IbWriter *ib = &cmd->ib;
   a510_ib_pkt4(ib, REG_A5XX_VFD_INDEX_OFFSET, 2u);
   a510_ib_push(ib, (uint32_t)vertexOffset);
   a510_ib_push(ib, firstInstance);
   a510_ib_pkt4(ib, REG_A5XX_PC_RESTART_INDEX, 1u);
   a510_ib_push(ib, (cmd->index_type == VK_INDEX_TYPE_UINT16) ? 0xffffu : 0xffffffffu);

   a510_ib_pkt4(ib, REG_A5XX_RB_RENDER_CNTL, 1u);
   a510_ib_push(ib, 0x00000008u);
   a510_ib_pkt4(ib, REG_A5XX_GRAS_SC_CNTL, 1u);
   a510_ib_push(ib, 0x00000008u);

   a510_ib_pkt7(ib, CP_DRAW_INDX_OFFSET, 7u);
   a510_ib_push(ib, a510_draw_initiator(cmd->gfx_pipeline->prim_type, DI_SRC_SEL_DMA, idx_sz));
   a510_ib_push(ib, instanceCount);
   a510_ib_push(ib, indexCount);
   a510_ib_push(ib, 0u);
   a510_ib_addr(ib, idx_addr);
   a510_ib_push(ib, max_indices);
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdDrawIndirect(VkCommandBuffer commandBuffer,
                     VkBuffer _buffer,
                     VkDeviceSize offset,
                     uint32_t drawCount,
                     uint32_t stride)
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(a510_buffer, buf, _buffer);
   if (!cmd->gfx_pipeline || !cmd->gfx_pipeline->fs_variant || cmd->gfx_pipeline->rasterizer_discard ||
       !buf || drawCount == 0u || a510_scissor_is_empty(cmd))
      return;
   uint32_t need_dw = (cmd->gfx_prog_dirty || cmd->gfx_desc_dirty) ? 2560u : 256u;
   if (!a510_cmd_ensure_space(cmd, need_dw))
      return;

   a510_cmd_mark_read_mem(cmd, buf->mem);
   cmd->draw_count++;
   a510_emit_graphics_draw_state(cmd, false, 0u, 0u);
   A510IbWriter *ib = &cmd->ib;
   a510_ib_pkt4(ib, REG_A5XX_RB_RENDER_CNTL, 1u);
   a510_ib_push(ib, 0x00000008u);
   a510_ib_pkt4(ib, REG_A5XX_GRAS_SC_CNTL, 1u);
   a510_ib_push(ib, 0x00000008u);
   for (uint32_t d = 0u; d < drawCount; ++d) {
      if (!a510_cmd_ensure_space(cmd, 8u))
         return;
      ib = &cmd->ib;
      uint64_t addr = buf->iova + offset + (uint64_t)d * stride;
      a510_ib_pkt7(ib, CP_DRAW_INDIRECT, 3u);
      a510_ib_push(ib, a510_draw_initiator(cmd->gfx_pipeline->prim_type, DI_SRC_SEL_AUTO_INDEX, INDEX4_SIZE_32_BIT));
      a510_ib_addr(ib, addr);
   }
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdDrawIndexedIndirect(VkCommandBuffer commandBuffer,
                            VkBuffer _buffer,
                            VkDeviceSize offset,
                            uint32_t drawCount,
                            uint32_t stride)
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(a510_buffer, buf, _buffer);
   if (!cmd->gfx_pipeline || !cmd->gfx_pipeline->fs_variant || cmd->gfx_pipeline->rasterizer_discard ||
       !buf || !cmd->index_buffer || drawCount == 0u || a510_scissor_is_empty(cmd))
      return;
   uint32_t need_dw = (cmd->gfx_prog_dirty || cmd->gfx_desc_dirty) ? 2560u : 256u;
   if (!a510_cmd_ensure_space(cmd, need_dw))
      return;

   a510_cmd_mark_read_mem(cmd, buf->mem);
   a510_cmd_mark_read_mem(cmd, cmd->index_buffer->mem);
   cmd->draw_count++;
   a510_emit_graphics_draw_state(cmd, true, 0u, 0u);
   uint32_t idx_bytes = (cmd->index_type == VK_INDEX_TYPE_UINT16) ? 2u : 4u;
   enum a4xx_index_size idx_sz = (cmd->index_type == VK_INDEX_TYPE_UINT16)
                                    ? INDEX4_SIZE_16_BIT : INDEX4_SIZE_32_BIT;
   uint64_t idx_addr = cmd->index_buffer->iova + cmd->index_offset;
   uint64_t rem_bytes = (cmd->index_buffer->vk.size > cmd->index_offset)
                           ? (cmd->index_buffer->vk.size - cmd->index_offset) : 0ull;
   uint32_t max_indices = (uint32_t)(rem_bytes / idx_bytes);

   A510IbWriter *ib = &cmd->ib;
   a510_ib_pkt4(ib, REG_A5XX_RB_RENDER_CNTL, 1u);
   a510_ib_push(ib, 0x00000008u);
   a510_ib_pkt4(ib, REG_A5XX_GRAS_SC_CNTL, 1u);
   a510_ib_push(ib, 0x00000008u);
   for (uint32_t d = 0u; d < drawCount; ++d) {
      if (!a510_cmd_ensure_space(cmd, 12u))
         return;
      ib = &cmd->ib;
      uint64_t addr = buf->iova + offset + (uint64_t)d * stride;
      a510_ib_pkt7(ib, CP_DRAW_INDX_INDIRECT, 6u);
      a510_ib_push(ib, a510_draw_initiator(cmd->gfx_pipeline->prim_type, DI_SRC_SEL_DMA, idx_sz));
      a510_ib_addr(ib, idx_addr);
      a510_ib_push(ib, max_indices);
      a510_ib_addr(ib, addr);
   }
}
