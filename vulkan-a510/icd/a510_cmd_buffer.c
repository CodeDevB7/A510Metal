/* SPDX-License-Identifier: MIT */
#include "a510_vk_private.h"

#include <stdio.h>
#include <string.h>

#include "vk_alloc.h"

/* Verified bit-for-bit against Mesa src/freedreno/registers/adreno/{a5xx,adreno_pm4}.xml */
#define A510_REG_RB_CCU_CNTL                0x0cc7u
#define A510_REG_HLSQ_TIMEOUT_THRESHOLD_0   0x0e00u
#define A510_REG_HLSQ_MODE_CNTL             0x0e06u
#define A510_REG_UCHE_CACHE_INVALIDATE_MIN  0x0e91u
#define A510_REG_SP_DBG_ECO_CNTL            0x0ec0u
#define A510_REG_SP_MODE_CNTL               0x0ec2u
#define A510_REG_TPL1_MODE_CNTL             0x0f02u
#define A510_REG_RB_CNTL                    0xe140u
#define A510_REG_PC_POWER_CNTL              0xe3b0u
#define A510_REG_VFD_POWER_CNTL             0xe4f0u
#define A510_REG_SP_CS_PVT_MEM_PARAM        0xe5f5u
#define A510_REG_TPL1_CS_TEX_COUNT          0xe751u
#define A510_CP_SKIP_IB2_ENABLE_GLOBAL      0x1du
#define A510_CP_SET_RENDER_MODE             0x6cu
#define A510_CP_MEM_TO_MEM                  0x73u

#define A510_SS4_DIRECT                     0u
#define A510_SS4_INDIRECT                   2u
#define A510_SB4_CS_SHADER                  0xdu
#define A510_SB4_CS_SSBO                    0xfu
#define A510_ST4_SHADER                     0u
#define A510_ST4_CONSTANTS                  1u
#define A510_ST4_UBO                        2u

#define A510_LS4_0(dst_off, src, blk, num) \
   (((dst_off) & 0x3FFFu) | (((src) & 0x3u) << 16) | (((blk) & 0xFu) << 18) | (((num) & 0x3FFu) << 22))
#define A510_SSBO_1_0_WIDTH(w)              (((uint32_t)(w) & 0xFFFFu) << 16)
#define A510_SSBO_1_1_HEIGHT(h)             ((uint32_t)(h) & 0xFFFFu)

static void
a510_cmd_reset_state(struct a510_cmd_buffer *cmd)
{
   /* Release any overflow IB chunks (> chunk 0) back to the KMD DMA pool so pooled
    * command buffers never hoard megabytes of contiguous DMA RAM across frames. */
   if (cmd->has_ib && cmd->ib_chunk_count > 1u && cmd->device) {
      if (cmd->last_submit_fence)
         (void)a510_device_wait_fence(cmd->device, cmd->last_submit_fence, 2000000000ull);
      for (uint32_t c = 1u; c < cmd->ib_chunk_count; ++c) {
         if (cmd->ib_chunks[c].handle)
            (void)a510_knl_bo_free(&cmd->device->knl, &cmd->ib_chunks[c]);
         memset(&cmd->ib_chunks[c], 0, sizeof(cmd->ib_chunks[c]));
      }
      cmd->ib_chunk_count = 1u;
   }
   cmd->ib_cur_chunk = 0u;
   cmd->ib_overflow = false;
   memset(cmd->ib_chunk_dwords, 0, sizeof(cmd->ib_chunk_dwords));
   if (cmd->has_ib && cmd->ib_chunk_count > 0u && cmd->ib_chunks[0].cpu_ptr) {
      a510_ib_writer_init(&cmd->ib, (uint32_t *)cmd->ib_chunks[0].cpu_ptr, A510_CMD_BO_BYTES / 4u);
   } else {
      cmd->ib.count = 0u;
   }
   cmd->compute_pipeline = NULL;
   cmd->compute_layout = NULL;
   memset(cmd->sets, 0, sizeof(cmd->sets));
   memset(cmd->compute_dyn_offsets, 0, sizeof(cmd->compute_dyn_offsets));
   memset(cmd->push_consts, 0, sizeof(cmd->push_consts));
   cmd->compute_prog_dirty = true;

   cmd->gfx_pipeline = NULL;
   cmd->gfx_layout = NULL;
   memset(cmd->gfx_sets, 0, sizeof(cmd->gfx_sets));
   memset(cmd->gfx_dyn_offsets, 0, sizeof(cmd->gfx_dyn_offsets));
   memset(cmd->vertex_buffers, 0, sizeof(cmd->vertex_buffers));
   memset(cmd->vertex_offsets, 0, sizeof(cmd->vertex_offsets));
   cmd->index_buffer = NULL;
   cmd->index_offset = 0ull;
   cmd->index_type = VK_INDEX_TYPE_UINT32;
   cmd->viewport_set = false;
   cmd->scissor_set = false;
   cmd->blend_constants_set = false;
   cmd->stencil_ref[0] = 0u;
   cmd->stencil_ref[1] = 0u;
   a510_cmd_mark_gfx_all_dirty(cmd, true);
   cmd->gfx_restore_emitted = false;
   cmd->in_render_pass = false;
   cmd->render_pass = NULL;
   cmd->subpass_idx = 0u;
   cmd->framebuffer = NULL;
   cmd->draw_count = 0u;
   cmd->blit2d_count = 0u;
#ifdef A510_ENABLE_RP_XRAY
   memset(&cmd->xray, 0, sizeof(cmd->xray));
#endif
   cmd->dirty_import_count = 0u;
   cmd->dirty_import_overflow = false;
   cmd->read_import_count = 0u;
   cmd->read_import_overflow = false;
}

bool
a510_cmd_ensure_space(struct a510_cmd_buffer *cmd, size_t min_dwords)
{
   if (!cmd || !cmd->has_ib || cmd->ib_overflow)
      return false;
   if (min_dwords <= cmd->ib.capacity - cmd->ib.count)
      return true;
   if (min_dwords > (A510_CMD_BO_BYTES / 4u))
      return false;

   /* Seal current chunk at a clean packet boundary and chain a new 128 KiB chunk. */
   cmd->ib_chunk_dwords[cmd->ib_cur_chunk] = (uint32_t)cmd->ib.count;
   uint32_t next = cmd->ib_cur_chunk + 1u;
   if (next >= A510_MAX_CMD_CHUNKS) {
      cmd->ib_overflow = true;
      (void)a510_knl_report_text(&cmd->device->knl, "P A510 ib-overflow: max chunks reached");
      return false;
   }
   if (next >= cmd->ib_chunk_count) {
      struct a510_device *dev = cmd->device;
      int alloc_rc = a510_knl_bo_alloc(&dev->knl, A510_CMD_BO_BYTES, 12u, false, &cmd->ib_chunks[next]);
      if (alloc_rc != 0 && dev->last_submitted_fence != 0ull) {
         (void)a510_device_wait_fence(dev, dev->last_submitted_fence, 2000000000ull);
         alloc_rc = a510_knl_bo_alloc(&dev->knl, A510_CMD_BO_BYTES, 12u, false, &cmd->ib_chunks[next]);
      }
      if (alloc_rc != 0 ||
          a510_knl_bo_cpu_map(&dev->knl, &cmd->ib_chunks[next]) != 0) {
         (void)a510_knl_bo_free(&dev->knl, &cmd->ib_chunks[next]);
         memset(&cmd->ib_chunks[next], 0, sizeof(cmd->ib_chunks[next]));
         cmd->ib_overflow = true;
         char msg[64];
         snprintf(msg, sizeof(msg), "P A510 ib-overflow: chunk %u alloc failed", next);
         (void)a510_knl_report_text(&dev->knl, msg);
         return false;
      }
      cmd->ib_chunk_count = next + 1u;
   }
   cmd->ib_cur_chunk = next;
   a510_ib_writer_init(&cmd->ib, (uint32_t *)cmd->ib_chunks[next].cpu_ptr, A510_CMD_BO_BYTES / 4u);
   return true;
}

static VkResult
a510_cmd_create(struct vk_command_pool *pool,
                VkCommandBufferLevel level,
                struct vk_command_buffer **cmd_out)
{
   struct a510_device *dev = container_of(pool->base.device, struct a510_device, vk);
   struct a510_cmd_buffer *cmd =
      vk_zalloc(&pool->alloc, sizeof(*cmd), 8, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (!cmd)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);

   VkResult result = vk_command_buffer_init(pool, &cmd->vk, &a510_cmd_buffer_ops, level);
   if (result != VK_SUCCESS) {
      vk_free(&pool->alloc, cmd);
      return result;
   }

   cmd->device = dev;
   if (a510_knl_bo_alloc(&dev->knl, A510_CMD_BO_BYTES, 12u, false, &cmd->ib_chunks[0]) != 0 ||
       a510_knl_bo_cpu_map(&dev->knl, &cmd->ib_chunks[0]) != 0) {
      (void)a510_knl_bo_free(&dev->knl, &cmd->ib_chunks[0]);
      vk_command_buffer_finish(&cmd->vk);
      vk_free(&pool->alloc, cmd);
      return vk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);
   }
   cmd->ib_chunk_count = 1u;
   cmd->ib_cur_chunk = 0u;
   cmd->has_ib = true;
   a510_cmd_reset_state(cmd);

   *cmd_out = &cmd->vk;
   return VK_SUCCESS;
}

static void
a510_cmd_reset(struct vk_command_buffer *vk_cmd, VkCommandBufferResetFlags flags)
{
   struct a510_cmd_buffer *cmd = container_of(vk_cmd, struct a510_cmd_buffer, vk);
   (void)flags;
   vk_command_buffer_reset(&cmd->vk);
   a510_cmd_reset_state(cmd);
}

static void
a510_cmd_destroy(struct vk_command_buffer *vk_cmd)
{
   struct a510_cmd_buffer *cmd = container_of(vk_cmd, struct a510_cmd_buffer, vk);
   struct a510_device *dev = cmd->device;
   if (cmd->last_submit_fence)
      (void)a510_device_wait_fence(dev, cmd->last_submit_fence, 2000000000ull);
   if (cmd->has_ib) {
      for (uint32_t c = 0u; c < cmd->ib_chunk_count; ++c) {
         if (cmd->ib_chunks[c].handle)
            (void)a510_knl_bo_free(&dev->knl, &cmd->ib_chunks[c]);
      }
      cmd->ib_chunk_count = 0u;
   }
   vk_command_buffer_finish(&cmd->vk);
   vk_free(&cmd->vk.pool->alloc, cmd);
}

const struct vk_command_buffer_ops a510_cmd_buffer_ops = {
   .create = a510_cmd_create,
   .reset = a510_cmd_reset,
   .destroy = a510_cmd_destroy,
};

VKAPI_ATTR VkResult VKAPI_CALL
a510_BeginCommandBuffer(VkCommandBuffer commandBuffer, const VkCommandBufferBeginInfo *pBeginInfo)
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   vk_command_buffer_begin(&cmd->vk, pBeginInfo);
   a510_cmd_reset_state(cmd);
   if (cmd->vk.level == VK_COMMAND_BUFFER_LEVEL_SECONDARY && pBeginInfo && pBeginInfo->pInheritanceInfo) {
      const VkCommandBufferInheritanceInfo *inh = pBeginInfo->pInheritanceInfo;
      if (inh->renderPass) {
         VK_FROM_HANDLE(a510_render_pass, rp, inh->renderPass);
         cmd->render_pass = rp;
      }
      if (inh->framebuffer) {
         VK_FROM_HANDLE(a510_framebuffer, fb, inh->framebuffer);
         cmd->framebuffer = fb;
      }
      if (pBeginInfo->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT)
         cmd->in_render_pass = true;
   }
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_EndCommandBuffer(VkCommandBuffer commandBuffer)
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   if (cmd->vk.level == VK_COMMAND_BUFFER_LEVEL_PRIMARY && a510_cmd_ensure_space(cmd, 16u)) {
      /* Wait for any in-flight CP_EXEC_CS / shaders FIRST, then invalidate/flush UCHE, then WFI. */
      a510_ib_pkt7(&cmd->ib, A510_CP_WAIT_FOR_IDLE, 0u);
      a510_ib_pkt4(&cmd->ib, A510_REG_UCHE_CACHE_INVALIDATE_MIN, 5u);
      a510_ib_push(&cmd->ib, 0u);
      a510_ib_push(&cmd->ib, 0u);
      a510_ib_push(&cmd->ib, 0u);
      a510_ib_push(&cmd->ib, 0u);
      a510_ib_push(&cmd->ib, 0x12u);
      a510_ib_pkt7(&cmd->ib, A510_CP_WAIT_FOR_IDLE, 0u);
   }
   if (cmd->has_ib && cmd->ib_cur_chunk < A510_MAX_CMD_CHUNKS) {
      cmd->ib_chunk_dwords[cmd->ib_cur_chunk] = (uint32_t)cmd->ib.count;
   }
   __sync_synchronize();
   return vk_command_buffer_end(&cmd->vk);
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdExecuteCommands(VkCommandBuffer commandBuffer,
                        uint32_t commandBufferCount,
                        const VkCommandBuffer *pCommandBuffers)
{
   VK_FROM_HANDLE(a510_cmd_buffer, primary, commandBuffer);
   for (uint32_t i = 0u; i < commandBufferCount; ++i) {
      VK_FROM_HANDLE(a510_cmd_buffer, sec, pCommandBuffers[i]);
      if (!sec || !sec->has_ib)
         continue;
      for (uint32_t c = 0u; c <= sec->ib_cur_chunk && c < sec->ib_chunk_count; ++c) {
         uint32_t dw = (c == sec->ib_cur_chunk) ? (uint32_t)sec->ib.count : sec->ib_chunk_dwords[c];
         if (dw == 0u || !sec->ib_chunks[c].cpu_ptr)
            continue;
         if (!a510_cmd_ensure_space(primary, dw))
            break;
         memcpy(&primary->ib.words[primary->ib.count], sec->ib_chunks[c].cpu_ptr, (size_t)dw * 4u);
         primary->ib.count += dw;
      }
      if (sec->dirty_import_overflow) {
         primary->dirty_import_overflow = true;
      } else {
         for (uint32_t d = 0u; d < sec->dirty_import_count; ++d)
            a510_cmd_mark_written_handle(primary, sec->dirty_imports[d]);
      }
      if (sec->read_import_overflow) {
         primary->read_import_overflow = true;
      } else {
         for (uint32_t d = 0u; d < sec->read_import_count; ++d)
            a510_cmd_mark_read_handle(primary, sec->read_imports[d]);
      }
      a510_cmd_mark_gfx_all_dirty(primary, true);
   }
}

/* ---------- Transfer & Barrier Commands ---------- */

VKAPI_ATTR void VKAPI_CALL
a510_CmdFillBuffer(VkCommandBuffer commandBuffer,
                   VkBuffer dstBuffer,
                   VkDeviceSize dstOffset,
                   VkDeviceSize size,
                   uint32_t data)
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(a510_buffer, buf, dstBuffer);
   a510_cmd_mark_written_mem(cmd, buf->mem);

   uint64_t bytes = vk_buffer_range(&buf->vk, dstOffset, size);
   if (dstOffset != 0ull || bytes < buf->vk.size)
      a510_cmd_mark_read_mem(cmd, buf->mem);
   uint64_t addr = buf->iova + dstOffset;
   if (bytes >= 8192ull) {
      /* Align addr up to 64 bytes with a tiny CP_MEM_WRITE head, then hardware-clear in 4 KiB strips. */
      uint64_t lead = (64ull - (addr & 63ull)) & 63ull;
      if (lead > 0ull && lead <= bytes) {
         uint32_t ldw = (uint32_t)(lead / 4ull);
         if (ldw > 0u && a510_cmd_ensure_space(cmd, 3u + ldw)) {
            a510_ib_pkt7(&cmd->ib, A510_CP_MEM_WRITE, 2u + ldw);
            a510_ib_addr(&cmd->ib, addr);
            for (uint32_t i = 0u; i < ldw; ++i)
               a510_ib_push(&cmd->ib, data);
         }
         addr += lead;
         bytes -= lead;
      }
      while (bytes >= 4096ull && !cmd->ib_overflow) {
         uint32_t rows = (uint32_t)MIN2(bytes / 4096ull, 16384ull);
         uint32_t clear_dw[4] = { data, 0u, 0u, 0u };
         a510_emit_hw_clear_rect(cmd, RB5_R32_UINT, WZYX, false,
                                 addr, 4096u, 4096u * rows,
                                 0u, 0u, 1023u, rows - 1u, clear_dw);
         uint64_t done = (uint64_t)rows * 4096ull;
         addr += done;
         bytes -= done;
      }
   }
   uint64_t dwords = bytes / 4u;

   /* Emit burst CP_MEM_WRITE packets (verified on physical Adreno 510 silicon!). */
   while (dwords > 0u) {
      uint32_t chunk = (uint32_t)MIN2(dwords, 512u);
      if (!a510_cmd_ensure_space(cmd, 3u + chunk))
         break;
      a510_ib_pkt7(&cmd->ib, A510_CP_MEM_WRITE, 2u + chunk);
      a510_ib_push(&cmd->ib, (uint32_t)(addr & 0xFFFFFFFFull));
      a510_ib_push(&cmd->ib, (uint32_t)(addr >> 32));
      for (uint32_t i = 0u; i < chunk; ++i)
         a510_ib_push(&cmd->ib, data);
      addr += (uint64_t)chunk * 4u;
      dwords -= chunk;
   }
   cmd->gfx_desc_dirty = true;
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdCopyBuffer2(VkCommandBuffer commandBuffer, const VkCopyBufferInfo2 *pCopyBufferInfo)
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(a510_buffer, src, pCopyBufferInfo->srcBuffer);
   VK_FROM_HANDLE(a510_buffer, dst, pCopyBufferInfo->dstBuffer);
   a510_cmd_mark_read_mem(cmd, src->mem);
   a510_cmd_mark_written_mem(cmd, dst->mem);

   for (uint32_t r = 0u; r < pCopyBufferInfo->regionCount; ++r) {
      const VkBufferCopy2 *reg = &pCopyBufferInfo->pRegions[r];
      if (reg->dstOffset != 0ull || reg->size < dst->vk.size)
         a510_cmd_mark_read_mem(cmd, dst->mem);
      uint64_t saddr = src->iova + reg->srcOffset;
      uint64_t daddr = dst->iova + reg->dstOffset;
      if (reg->size >= 256ull) {
         a510_emit_2d_buffer_copy(cmd, saddr, daddr, reg->size);
         continue;
      }
      uint64_t dwords = reg->size / 4u;
      for (uint64_t i = 0u; i < dwords; ++i) {
         if (!a510_cmd_ensure_space(cmd, 6u))
            return;
         /* A5xx CP_MEM_TO_MEM (0x73): 1 dword copy per packet. */
         a510_ib_pkt7(&cmd->ib, A510_CP_MEM_TO_MEM, 5u);
         a510_ib_push(&cmd->ib, 0u);
         a510_ib_push(&cmd->ib, (uint32_t)((daddr + i * 4u) & 0xFFFFFFFFull));
         a510_ib_push(&cmd->ib, (uint32_t)((daddr + i * 4u) >> 32));
         a510_ib_push(&cmd->ib, (uint32_t)((saddr + i * 4u) & 0xFFFFFFFFull));
         a510_ib_push(&cmd->ib, (uint32_t)((saddr + i * 4u) >> 32));
      }
   }
   cmd->gfx_desc_dirty = true;
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdPipelineBarrier2(VkCommandBuffer commandBuffer, const VkDependencyInfo *pDependencyInfo)
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   (void)pDependencyInfo;
   cmd->gfx_desc_dirty = true;
   if (!a510_cmd_ensure_space(cmd, 32u))
      return;

   a510_ib_pkt7(&cmd->ib, A510_CP_WAIT_FOR_IDLE, 0u);
   if (cmd->in_render_pass) {
      a510_emit_event_write(cmd, PC_CCU_FLUSH_COLOR_TS, true);
      a510_emit_event_write(cmd, PC_CCU_FLUSH_DEPTH_TS, true);
   }
   a510_ib_pkt4(&cmd->ib, A510_REG_UCHE_CACHE_INVALIDATE_MIN, 5u);
   a510_ib_push(&cmd->ib, 0u);
   a510_ib_push(&cmd->ib, 0u);
   a510_ib_push(&cmd->ib, 0u);
   a510_ib_push(&cmd->ib, 0u);
   a510_ib_push(&cmd->ib, 0x12u);
   a510_ib_pkt7(&cmd->ib, A510_CP_WAIT_FOR_IDLE, 0u);
}

/* ---------- Compute Binding & Dispatch ---------- */

VKAPI_ATTR void VKAPI_CALL
a510_CmdBindPipeline(VkCommandBuffer commandBuffer,
                     VkPipelineBindPoint pipelineBindPoint,
                     VkPipeline _pipeline)
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(a510_pipeline, pipe, _pipeline);
   if (pipelineBindPoint == VK_PIPELINE_BIND_POINT_COMPUTE) {
      if (cmd->compute_pipeline != pipe) {
         cmd->compute_pipeline = pipe;
         cmd->compute_prog_dirty = true;
      }
   } else if (pipelineBindPoint == VK_PIPELINE_BIND_POINT_GRAPHICS) {
      if (cmd->gfx_pipeline != pipe) {
         cmd->gfx_pipeline = pipe;
         a510_cmd_mark_gfx_all_dirty(cmd, false);
      }
   }
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdBindDescriptorSets(VkCommandBuffer commandBuffer,
                           VkPipelineBindPoint pipelineBindPoint,
                           VkPipelineLayout layout,
                           uint32_t firstSet,
                           uint32_t descriptorSetCount,
                           const VkDescriptorSet *pDescriptorSets,
                           uint32_t dynamicOffsetCount,
                           const uint32_t *pDynamicOffsets)
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(a510_pipeline_layout, pl, layout);

   uint32_t dyn_cursor = 0u;
   for (uint32_t i = 0u; i < descriptorSetCount; ++i) {
      uint32_t set_idx = firstSet + i;
      if (set_idx >= A510_MAX_SETS)
         continue;
      VK_FROM_HANDLE(a510_descriptor_set, ds, pDescriptorSets[i]);
      uint32_t (*dyn_arr)[A510_MAX_ENTRIES_PER_SET] =
         (pipelineBindPoint == VK_PIPELINE_BIND_POINT_COMPUTE)
            ? cmd->compute_dyn_offsets
            : cmd->gfx_dyn_offsets;
      if (pipelineBindPoint == VK_PIPELINE_BIND_POINT_COMPUTE) {
         cmd->compute_layout = pl;
         cmd->sets[set_idx] = ds;
      } else if (pipelineBindPoint == VK_PIPELINE_BIND_POINT_GRAPHICS) {
         cmd->gfx_layout = pl;
         cmd->gfx_sets[set_idx] = ds;
         cmd->gfx_desc_dirty = true;
      }
      memset(dyn_arr[set_idx], 0, sizeof(dyn_arr[set_idx]));
      if (ds && ds->layout && dynamicOffsetCount > 0u && pDynamicOffsets) {
         for (uint32_t j = 0u; j < ds->layout->binding_count; ++j) {
            const struct a510_descriptor_binding *db = &ds->layout->bindings[j];
            if (db->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC ||
                db->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) {
               uint32_t cnt = MAX2(db->count, 1u);
               for (uint32_t e = 0u; e < cnt && dyn_cursor < dynamicOffsetCount; ++e) {
                  uint32_t idx = db->entry_offset + e;
                  if (idx < A510_MAX_ENTRIES_PER_SET)
                     dyn_arr[set_idx][idx] = pDynamicOffsets[dyn_cursor];
                  dyn_cursor++;
               }
            }
         }
      }
   }
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdUpdateBuffer(VkCommandBuffer commandBuffer,
                     VkBuffer dstBuffer,
                     VkDeviceSize dstOffset,
                     VkDeviceSize dataSize,
                     const void *pData)
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(a510_buffer, buf, dstBuffer);
   a510_cmd_mark_written_mem(cmd, buf->mem);
   if (dstOffset != 0ull || dataSize < buf->vk.size)
      a510_cmd_mark_read_mem(cmd, buf->mem);
   cmd->gfx_desc_dirty = true;
   const uint32_t *src = (const uint32_t *)pData;
   uint64_t dwords = dataSize / 4u;
   uint64_t addr = buf->iova + dstOffset;
   uint64_t pos = 0u;
   while (pos < dwords) {
      uint32_t chunk = (uint32_t)MIN2(dwords - pos, 512u);
      if (!a510_cmd_ensure_space(cmd, 3u + chunk))
         break;
      a510_ib_pkt7(&cmd->ib, A510_CP_MEM_WRITE, 2u + chunk);
      a510_ib_addr(&cmd->ib, addr + pos * 4u);
      for (uint32_t i = 0u; i < chunk; ++i)
         a510_ib_push(&cmd->ib, src[pos + i]);
      pos += chunk;
   }
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdResetQueryPool(VkCommandBuffer commandBuffer, VkQueryPool _qp,
                       uint32_t firstQuery, uint32_t queryCount)
{
   (void)commandBuffer;
   VK_FROM_HANDLE(a510_query_pool, qp, _qp);
   if (qp && firstQuery + queryCount <= qp->count)
      memset(&qp->values[firstQuery], 0, queryCount * sizeof(uint64_t));
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdWriteTimestamp2(VkCommandBuffer commandBuffer, VkPipelineStageFlags2 stage,
                        VkQueryPool _qp, uint32_t query)
{
   (void)commandBuffer; (void)stage;
   VK_FROM_HANDLE(a510_query_pool, qp, _qp);
   if (qp && query < qp->count)
      qp->values[query] = 1u;
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdBeginQuery(VkCommandBuffer commandBuffer, VkQueryPool qp, uint32_t query, VkQueryControlFlags flags)
{
   (void)commandBuffer; (void)qp; (void)query; (void)flags;
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdEndQuery(VkCommandBuffer commandBuffer, VkQueryPool qp, uint32_t query)
{
   (void)commandBuffer; (void)qp; (void)query;
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdCopyQueryPoolResults(VkCommandBuffer commandBuffer, VkQueryPool _qp,
                             uint32_t firstQuery, uint32_t queryCount,
                             VkBuffer dstBuffer, VkDeviceSize dstOffset,
                             VkDeviceSize stride, VkQueryResultFlags flags)
{
   (void)commandBuffer; (void)_qp; (void)firstQuery; (void)queryCount;
   (void)dstBuffer; (void)dstOffset; (void)stride; (void)flags;
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdSetEvent2(VkCommandBuffer commandBuffer, VkEvent _ev, const VkDependencyInfo *pDep)
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(a510_event, ev, _ev);
   (void)pDep;
   if (ev) ev->signaled = true;
   a510_ib_pkt7(&cmd->ib, A510_CP_WAIT_FOR_IDLE, 0u);
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdResetEvent2(VkCommandBuffer commandBuffer, VkEvent _ev, VkPipelineStageFlags2 stageMask)
{
   (void)commandBuffer; (void)stageMask;
   VK_FROM_HANDLE(a510_event, ev, _ev);
   if (ev) ev->signaled = false;
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdWaitEvents2(VkCommandBuffer commandBuffer, uint32_t eventCount, const VkEvent *pEvents,
                    const VkDependencyInfo *pDependencyInfos)
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   (void)eventCount; (void)pEvents; (void)pDependencyInfos;
   a510_ib_pkt7(&cmd->ib, A510_CP_WAIT_FOR_IDLE, 0u);
   a510_emit_uche_invalidate(&cmd->ib);
   a510_ib_pkt7(&cmd->ib, A510_CP_WAIT_FOR_ME, 0u);
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdClearAttachments(VkCommandBuffer commandBuffer, uint32_t attachmentCount,
                         const VkClearAttachment *pAttachments, uint32_t rectCount,
                         const VkClearRect *pRects)
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   if (!cmd->in_render_pass || !cmd->render_pass || !cmd->framebuffer ||
       attachmentCount == 0u || rectCount == 0u)
      return;
   if (!a510_cmd_ensure_space(cmd, 64u + 32u * rectCount * attachmentCount))
      return;
   struct a510_render_pass *rp = cmd->render_pass;
   struct a510_framebuffer *fb = cmd->framebuffer;
   A510IbWriter *ib = &cmd->ib;
   uint32_t w = fb->width, h = fb->height;

   a510_ib_pkt4(ib, REG_A5XX_RB_RENDER_CNTL, 1u);
   a510_ib_push(ib, 0x00000000u);
   a510_ib_pkt4(ib, REG_A5XX_GRAS_SC_CNTL, 1u);
   a510_ib_push(ib, 0x00000008u);

   for (uint32_t ri = 0u; ri < rectCount; ++ri) {
      const VkRect2D *rc = &pRects[ri].rect;
      if (rc->extent.width == 0u || rc->extent.height == 0u)
         continue;
      uint32_t x1 = (uint32_t)CLAMP(rc->offset.x, 0, (int32_t)(w - 1u));
      uint32_t y1 = (uint32_t)CLAMP(rc->offset.y, 0, (int32_t)(h - 1u));
      uint32_t x2 = MIN2(x1 + rc->extent.width - 1u, w - 1u);
      uint32_t y2 = MIN2(y1 + rc->extent.height - 1u, h - 1u);
      a510_ib_pkt4(ib, REG_A5XX_RB_RESOLVE_CNTL_1, 2u);
      a510_ib_push(ib, A5XX_RB_RESOLVE_CNTL_1_X(x1) | A5XX_RB_RESOLVE_CNTL_1_Y(y1));
      a510_ib_push(ib, A5XX_RB_RESOLVE_CNTL_2_X(x2) | A5XX_RB_RESOLVE_CNTL_2_Y(y2));

      for (uint32_t ai = 0u; ai < attachmentCount; ++ai) {
         const VkClearAttachment *ca = &pAttachments[ai];
         const struct a510_rp_subpass *sp =
            &rp->subpasses[MIN2(cmd->subpass_idx, rp->subpass_count ? rp->subpass_count - 1u : 0u)];
         if (ca->aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) {
            if (ca->colorAttachment >= sp->color_count)
               continue;
            uint32_t att = sp->color_attachments[ca->colorAttachment];
            if (att == VK_ATTACHMENT_UNUSED || att >= fb->attachment_count || !fb->attachments[att])
               continue;
            uint32_t clear_dw[4] = { 0 };
            a510_pack_clear_color(&fb->attachments[att]->fmt, &ca->clearValue.color, clear_dw);
            a510_ib_pkt4(ib, REG_A5XX_RB_BLIT_CNTL, 1u);
            a510_ib_push(ib, A5XX_RB_BLIT_CNTL_BUF(BLIT_MRT0 + ca->colorAttachment));
            a510_ib_pkt4(ib, REG_A5XX_RB_CLEAR_CNTL, 1u);
            a510_ib_push(ib, A5XX_RB_CLEAR_CNTL_FAST_CLEAR | A5XX_RB_CLEAR_CNTL_MASK(0xfu));
            a510_ib_pkt4(ib, REG_A5XX_RB_CLEAR_COLOR_DW0, 4u);
            a510_ib_push(ib, clear_dw[0]);
            a510_ib_push(ib, clear_dw[1]);
            a510_ib_push(ib, clear_dw[2]);
            a510_ib_push(ib, clear_dw[3]);
            a510_emit_event_write(cmd, CCU_RESOLVE, true);
         } else if ((ca->aspectMask & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) &&
                    sp->depth_attachment != VK_ATTACHMENT_UNUSED &&
                    sp->depth_attachment < fb->attachment_count &&
                    fb->attachments[sp->depth_attachment]) {
            struct a510_image_view *zs = fb->attachments[sp->depth_attachment];
            if (zs->fmt.depth_fmt != DEPTH5_32) {
               uint32_t zval = 0u;
               if (zs->fmt.depth_fmt == DEPTH5_16) {
                  zval = (uint32_t)(CLAMP(ca->clearValue.depthStencil.depth, 0.0f, 1.0f) * 65535.0f + 0.5f);
               } else {
                  uint32_t z24 = (uint32_t)(CLAMP(ca->clearValue.depthStencil.depth, 0.0f, 1.0f) * 16777215.0f + 0.5f);
                  zval = (z24 & 0xFFFFFFu) | ((ca->clearValue.depthStencil.stencil & 0xFFu) << 24);
               }
               uint32_t mask = ((ca->aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) ? 0x1u : 0u) |
                               ((ca->aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT) ? 0x2u : 0u);
               a510_ib_pkt4(ib, REG_A5XX_RB_BLIT_CNTL, 1u);
               a510_ib_push(ib, A5XX_RB_BLIT_CNTL_BUF(BLIT_ZS));
               a510_ib_pkt4(ib, REG_A5XX_RB_CLEAR_CNTL, 1u);
               a510_ib_push(ib, A5XX_RB_CLEAR_CNTL_FAST_CLEAR | A5XX_RB_CLEAR_CNTL_MASK(mask));
               a510_ib_pkt4(ib, REG_A5XX_RB_CLEAR_COLOR_DW0, 1u);
               a510_ib_push(ib, zval);
               a510_emit_event_write(cmd, CCU_RESOLVE, true);
            }
         }
      }
   }

   a510_ib_pkt4(ib, REG_A5XX_RB_CLEAR_CNTL, 1u);
   a510_ib_push(ib, 0u);
   a510_ib_pkt4(ib, REG_A5XX_RB_RESOLVE_CNTL_1, 2u);
   a510_ib_push(ib, A5XX_RB_RESOLVE_CNTL_1_X(0u) | A5XX_RB_RESOLVE_CNTL_1_Y(0u));
   a510_ib_push(ib, A5XX_RB_RESOLVE_CNTL_2_X(w - 1u) | A5XX_RB_RESOLVE_CNTL_2_Y(h - 1u));
   a510_ib_pkt7(ib, CP_WAIT_FOR_IDLE, 0u);
   a510_cmd_mark_gfx_all_dirty(cmd, true);
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdSetDepthBounds(VkCommandBuffer commandBuffer, float minDepthBounds, float maxDepthBounds)
{
   (void)commandBuffer; (void)minDepthBounds; (void)maxDepthBounds;
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdSetStencilCompareMask(VkCommandBuffer commandBuffer, VkStencilFaceFlags faceMask, uint32_t compareMask)
{
   (void)commandBuffer; (void)faceMask; (void)compareMask;
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdSetStencilWriteMask(VkCommandBuffer commandBuffer, VkStencilFaceFlags faceMask, uint32_t writeMask)
{
   (void)commandBuffer; (void)faceMask; (void)writeMask;
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdResolveImage2(VkCommandBuffer commandBuffer, const VkResolveImageInfo2 *pResolveImageInfo)
{
   (void)commandBuffer; (void)pResolveImageInfo;
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdPushConstants(VkCommandBuffer commandBuffer,
                      VkPipelineLayout layout,
                      VkShaderStageFlags stageFlags,
                      uint32_t offset,
                      uint32_t size,
                      const void *pValues)
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   (void)layout;
   (void)stageFlags;
   if (offset < A510_MAX_PUSH_CONST_BYTES) {
      uint32_t n = MIN2(size, A510_MAX_PUSH_CONST_BYTES - offset);
      memcpy(cmd->push_consts + offset, pValues, n);
      cmd->gfx_push_dirty = true;
   }
}

static void
a510_emit_cs_load_state_const(A510IbWriter *ib,
                              uint32_t dst_vec4,
                              const uint32_t *dwords,
                              uint32_t num_dwords)
{
   uint32_t aligned = align(num_dwords, 16u); /* A510 const_upload_unit = 4 vec4s = 16 dwords */
   if (aligned == 0u)
      return;
   a510_ib_pkt7(ib, A510_CP_LOAD_STATE4, 3u + aligned);
   a510_ib_push(ib, A510_LS4_0(dst_vec4, A510_SS4_DIRECT, A510_SB4_CS_SHADER, aligned / 4u));
   a510_ib_push(ib, A510_ST4_CONSTANTS);
   a510_ib_push(ib, 0u);
   for (uint32_t i = 0u; i < aligned; ++i)
      a510_ib_push(ib, (i < num_dwords) ? dwords[i] : 0u);
}

static void
a510_emit_compute_state_and_bindings(struct a510_cmd_buffer *cmd,
                                     uint32_t gx, uint32_t gy, uint32_t gz)
{
   struct a510_pipeline *pipe = cmd->compute_pipeline;
   struct ir3_shader_variant *v = pipe->variant;
   const struct ir3_info *info = &v->info;
   const struct ir3_const_state *cs = ir3_const_state(v);
   if (!a510_cmd_ensure_space(cmd, 2048u))
      return;

   if (cmd->compute_prog_dirty) {
      /* fd5_emit_restore + fd5_emit_sysmem_prep preamble for clean compute execution */
      a510_ib_pkt7(&cmd->ib, A510_CP_SET_RENDER_MODE, 5u);
      a510_ib_push(&cmd->ib, 1u); /* BYPASS */
      a510_ib_push(&cmd->ib, 0u);
      a510_ib_push(&cmd->ib, 0u);
      a510_ib_push(&cmd->ib, 0u);
      a510_ib_push(&cmd->ib, 0u);

      a510_ib_pkt4(&cmd->ib, A510_REG_UCHE_CACHE_INVALIDATE_MIN, 5u);
      a510_ib_push(&cmd->ib, 0u);
      a510_ib_push(&cmd->ib, 0u);
      a510_ib_push(&cmd->ib, 0u);
      a510_ib_push(&cmd->ib, 0u);
      a510_ib_push(&cmd->ib, 0x12u);
      a510_ib_pkt7(&cmd->ib, A510_CP_WAIT_FOR_IDLE, 0u);

      a510_ib_pkt4(&cmd->ib, 0x0e78au, 1u); /* HLSQ_UPDATE_CNTL */
      a510_ib_push(&cmd->ib, 0x000fffffu);

      a510_ib_pkt7(&cmd->ib, A510_CP_SKIP_IB2_ENABLE_GLOBAL, 1u);
      a510_ib_push(&cmd->ib, 0u);

      a510_ib_pkt7(&cmd->ib, A510_CP_WAIT_FOR_IDLE, 0u);
      uint32_t sp_cores = cmd->device->pdev->dev_info.num_sp_cores;
      uint32_t pwr_cntl = sp_cores > 0u ? (sp_cores - 1u) : 1u;
      a510_ib_pkt4(&cmd->ib, A510_REG_PC_POWER_CNTL, 1u);
      a510_ib_push(&cmd->ib, pwr_cntl);
      a510_ib_pkt4(&cmd->ib, A510_REG_VFD_POWER_CNTL, 1u);
      a510_ib_push(&cmd->ib, pwr_cntl);
      a510_ib_pkt4(&cmd->ib, A510_REG_RB_CCU_CNTL, 1u);
      a510_ib_push(&cmd->ib, 0x10000000u);
      a510_ib_pkt4(&cmd->ib, A510_REG_RB_CNTL, 1u);
      a510_ib_push(&cmd->ib, 1u << 17); /* BYPASS */
      a510_ib_pkt4(&cmd->ib, A510_REG_SP_MODE_CNTL, 1u);
      a510_ib_push(&cmd->ib, 0x0000001eu);
      a510_ib_pkt4(&cmd->ib, A510_REG_SP_DBG_ECO_CNTL, 1u);
      a510_ib_push(&cmd->ib, 0x42000800u); /* preserve A510 bit 25 erratum */
      a510_ib_pkt4(&cmd->ib, A510_REG_TPL1_MODE_CNTL, 1u);
      a510_ib_push(&cmd->ib, 0x000004c4u); /* A510 HBB=14 ((14-13)<<7) */
      a510_ib_pkt4(&cmd->ib, A510_REG_HLSQ_TIMEOUT_THRESHOLD_0, 2u);
      a510_ib_push(&cmd->ib, 0x00000080u);
      a510_ib_push(&cmd->ib, 0x00000000u);
      a510_ib_pkt4(&cmd->ib, A510_REG_HLSQ_MODE_CNTL, 1u);
      a510_ib_push(&cmd->ib, 0x00000001u);

      /* Disable graphics stages & reset VS/FS max const so CS owns the full SP/HLSQ cache. */
      a510_ib_pkt4(&cmd->ib, 0x0e78bu, 5u); /* HLSQ_VS..GS_CONFIG */
      for (int s = 0; s < 5; ++s) a510_ib_push(&cmd->ib, 0u);
      a510_ib_pkt4(&cmd->ib, 0x0e584u, 5u); /* SP_VS..GS_CONFIG */
      for (int s = 0; s < 5; ++s) a510_ib_push(&cmd->ib, 0u);
      a510_ib_pkt4(&cmd->ib, 0x0e58au, 2u); /* SP_VS_CONFIG_MAX_CONST, SP_FS_CONFIG_MAX_CONST */
      a510_ib_push(&cmd->ib, 0u);
      a510_ib_push(&cmd->ib, 0u);

      uint8_t local_id = (uint8_t)ir3_find_sysval_regid(v, SYSTEM_VALUE_LOCAL_INVOCATION_ID);
      uint8_t wgid = (uint8_t)ir3_find_sysval_regid(v, SYSTEM_VALUE_WORKGROUP_ID);
      uint32_t min_const_vec4 = align(pipe->push_const_dwords, 16u) / 4u;
      uint32_t imm_end_vec4 = cs->allocs.max_const_offset_vec4 + DIV_ROUND_UP(v->imm_state.count, 4u);
      uint32_t constlen_vec4 = align(MAX2(v->constlen, MAX2(min_const_vec4, MAX2(imm_end_vec4, 4u))), 4u);

      /* Program SP_CS_PVT_MEM_* before HLSQ_UPDATE_CNTL inside a510_emit_compute_program(). */
      uint64_t pvt_iova = 0ull;
      uint32_t pvt_fiber = 0u, pvt_sp = 0u;
      if (v->pvtmem_size > 0u &&
          a510_ensure_pvtmem(cmd->device, v->pvtmem_size, &pvt_iova, &pvt_fiber, &pvt_sp)) {
         a510_ib_pkt4(&cmd->ib, A510_REG_SP_CS_PVT_MEM_PARAM, 4u);
         a510_ib_push(&cmd->ib, A5XX_SP_CS_PVT_MEM_PARAM_MEMSIZEPERITEM(pvt_fiber) |
                                A5XX_SP_CS_PVT_MEM_PARAM_HWSTACKOFFSET(pvt_sp));
         a510_ib_addr(&cmd->ib, pvt_iova);
         a510_ib_push(&cmd->ib, A5XX_SP_CS_PVT_MEM_SIZE_TOTALPVTMEMSIZE(pvt_sp));
      } else {
         a510_ib_pkt4(&cmd->ib, A510_REG_SP_CS_PVT_MEM_PARAM, 4u);
         a510_ib_push(&cmd->ib, 0u);
         a510_ib_push(&cmd->ib, 0u);
         a510_ib_push(&cmd->ib, 0u);
         a510_ib_push(&cmd->ib, 0u);
      }

      A510ComputeProgramDesc pdesc = {
         .shader_iova = pipe->shader_iova,
         .instrlen_blocks = v->instrlen,
         .constlen_vec4 = constlen_vec4,
         .max_full_reg = (info->max_reg < 0) ? 0xffu : (uint32_t)info->max_reg,
         .max_half_reg = (info->max_half_reg < 0) ? 0xffu : (uint32_t)info->max_half_reg,
         .branchstack = ir3_shader_branchstack_hw(v),
         .local_id_regid = local_id,
         .wgid_constid = wgid,
         .double_threadsize = info->double_threadsize,
         .has_ssbo = v->has_ssbo || (pipe->layout && (pipe->layout->num_ssbos > 0u || pipe->layout->num_images > 0u)),
      };
      (void)a510_emit_compute_program(&cmd->ib, &pdesc);

      if (cmd->device->border_color_bo.handle) {
         a510_ib_pkt4(&cmd->ib, REG_A5XX_TPL1_TP_BORDER_COLOR_BASE_ADDR, 2u);
         a510_ib_addr(&cmd->ib, cmd->device->border_color_bo.iova);
      }

      /* Preload compute shader instructions via SS4_INDIRECT (4 dwords, matches Mesa fd5_emit_shader). */
      if (v->instrlen > 0u && v->instrlen <= 32u && pipe->shader_iova != 0ull) {
         a510_ib_pkt7(&cmd->ib, A510_CP_LOAD_STATE4, 3u);
         a510_ib_push(&cmd->ib, A510_LS4_0(0u, A510_SS4_INDIRECT, A510_SB4_CS_SHADER, v->instrlen));
         a510_ib_push(&cmd->ib, A510_ST4_SHADER | (uint32_t)(pipe->shader_iova & 0xFFFFFFFCull));
         a510_ib_push(&cmd->ib, (uint32_t)(pipe->shader_iova >> 32));
      }

      cmd->compute_prog_dirty = false;
      a510_cmd_mark_gfx_all_dirty(cmd, true);
   }

   uint32_t cs_min_const_vec4 = align(pipe->push_const_dwords, 16u) / 4u;
   uint32_t cs_imm_end_vec4 = cs->allocs.max_const_offset_vec4 + DIV_ROUND_UP(v->imm_state.count, 4u);
   uint32_t cs_constlen_vec4 = align(MAX2(v->constlen, MAX2(cs_min_const_vec4, MAX2(cs_imm_end_vec4, 4u))), 4u);

   /* Upload compute textures & samplers (SB4_CS_TEX) + TPL1_CS_TEX_COUNT */
   struct a510_pipeline_layout *pl = cmd->compute_layout ? cmd->compute_layout : pipe->layout;
   uint32_t cs_total_tex = pl ? pl->num_textures : 0u;
   if (v->image_mapping.num_tex > cs_total_tex)
      cs_total_tex = v->image_mapping.num_tex;
   if (pl && (pl->num_textures > 0u || pl->num_samplers > 0u)) {
      struct a510_image_view *views[A510_MAX_TEXTURES] = { 0 };
      struct a510_sampler *samps[A510_MAX_SAMPLERS] = { 0 };
      for (uint32_t s = 0u; s < pl->set_count; ++s) {
         struct a510_descriptor_set *ds = cmd->sets[s];
         const struct a510_descriptor_set_layout *sl = (ds && ds->layout) ? ds->layout : pl->sets[s];
         if (!sl) continue;
         for (uint32_t bi = 0u; bi < sl->binding_count; ++bi) {
            const struct a510_descriptor_binding *db = &sl->bindings[bi];
            if (db->binding >= A510_MAX_BINDINGS_PER_SET) continue;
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
         a510_ib_pkt7(&cmd->ib, CP_LOAD_STATE4, 3u + 4u * pl->num_samplers);
         a510_ib_push(&cmd->ib, CP_LOAD_STATE4_0_DST_OFF(0u) |
                                CP_LOAD_STATE4_0_STATE_SRC(SS4_DIRECT) |
                                CP_LOAD_STATE4_0_STATE_BLOCK(SB4_CS_TEX) |
                                CP_LOAD_STATE4_0_NUM_UNIT(pl->num_samplers));
         a510_ib_push(&cmd->ib, CP_LOAD_STATE4_1_STATE_TYPE(ST4_SHADER));
         a510_ib_push(&cmd->ib, 0u);
         for (uint32_t i = 0u; i < pl->num_samplers; ++i) {
            if (samps[i]) {
               for (int k = 0; k < 4; ++k) a510_ib_push(&cmd->ib, samps[i]->texsamp[k]);
            } else {
               for (int k = 0; k < 4; ++k) a510_ib_push(&cmd->ib, 0u);
            }
         }
      }
      if (pl->num_textures > 0u) {
         a510_ib_pkt7(&cmd->ib, CP_LOAD_STATE4, 3u + 12u * pl->num_textures);
         a510_ib_push(&cmd->ib, CP_LOAD_STATE4_0_DST_OFF(0u) |
                                CP_LOAD_STATE4_0_STATE_SRC(SS4_DIRECT) |
                                CP_LOAD_STATE4_0_STATE_BLOCK(SB4_CS_TEX) |
                                CP_LOAD_STATE4_0_NUM_UNIT(pl->num_textures));
         a510_ib_push(&cmd->ib, CP_LOAD_STATE4_1_STATE_TYPE(ST4_CONSTANTS));
         a510_ib_push(&cmd->ib, 0u);
         for (uint32_t i = 0u; i < pl->num_textures; ++i) {
            struct a510_image_view *iv = views[i];
            if (iv && iv->image) {
               a510_cmd_mark_read_mem(cmd, iv->image->mem);
               uint64_t iova = iv->image->iova + iv->offset;
               a510_ib_push(&cmd->ib, iv->texconst[0]);
               a510_ib_push(&cmd->ib, iv->texconst[1]);
               a510_ib_push(&cmd->ib, iv->texconst[2]);
               a510_ib_push(&cmd->ib, iv->texconst[3]);
               a510_ib_push(&cmd->ib, (uint32_t)(iova & 0xFFFFFFFFull));
               a510_ib_push(&cmd->ib, iv->texconst[5] | (uint32_t)((iova >> 32) & 0x1FFFFull));
               for (int k = 6; k < 12; ++k) a510_ib_push(&cmd->ib, 0u);
            } else {
               for (int k = 0; k < 12; ++k) a510_ib_push(&cmd->ib, 0u);
            }
         }
      }
   }
   a510_ib_pkt4(&cmd->ib, A510_REG_TPL1_CS_TEX_COUNT, 1u);
   a510_ib_push(&cmd->ib, cs_total_tex);

   /* Upload SSBO descriptors (fd5_emit.c emit_ssbos: SB4_CS_SSBO ST4_CONSTANTS + ST4_UBO). */
   uint64_t ubo_iova[A510_MAX_UBOS] = { 0 };
   uint64_t ubo_range[A510_MAX_UBOS] = { 0 };
   void *ubo_cpu[A510_MAX_UBOS] = { 0 };
   if (pl && pl->num_ubos > 0u) {
      for (uint32_t s = 0u; s < pl->set_count; ++s) {
         struct a510_descriptor_set *ds = cmd->sets[s];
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
               uint32_t dyn = cmd->compute_dyn_offsets[s][idx];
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

   if (pl && pl->num_ssbos > 0u) {
      uint64_t ssbo_iova[A510_MAX_SSBOS] = { 0 };
      uint32_t ssbo_size[A510_MAX_SSBOS] = { 0 };
      for (uint32_t s = 0u; s < pl->set_count; ++s) {
         struct a510_descriptor_set *ds = cmd->sets[s];
         if (!ds || !ds->layout)
            continue;
         for (uint32_t bi = 0u; bi < ds->layout->binding_count; ++bi) {
            const struct a510_descriptor_binding *db = &ds->layout->bindings[bi];
            if (db->binding >= A510_MAX_BINDINGS_PER_SET) continue;
            int8_t base_slot = pl->ssbo_slot[s][db->binding];
            if (base_slot < 0) continue;
            for (uint32_t elem = 0u; elem < db->count && db->entry_offset + elem < A510_MAX_ENTRIES_PER_SET; ++elem) {
               uint32_t slot = (uint32_t)base_slot + elem;
               if (slot >= A510_MAX_SSBOS) break;
               uint32_t idx = db->entry_offset + elem;
               uint32_t dyn = cmd->compute_dyn_offsets[s][idx];
               const struct a510_descriptor_entry *e = &ds->entries[idx];
               if (e->buffer) {
                  a510_cmd_mark_read_mem(cmd, e->buffer->mem);
                  a510_cmd_mark_written_mem(cmd, e->buffer->mem);
               }
               ssbo_iova[slot] = e->iova + dyn;
               /* Vulkan spec: dynamic offset shifts the window; explicit range is NOT reduced by dyn! */
               uint64_t rng = e->whole_size
                                 ? (e->range > dyn ? (e->range - dyn) : 0ull)
                                 : e->range;
               ssbo_size[slot] = (uint32_t)MIN2(rng, 0xFFFFFFFFull);
            }
         }
      }

      uint32_t count = pl->num_ssbos;
      a510_ib_pkt7(&cmd->ib, A510_CP_LOAD_STATE4, 3u + 2u * count);
      a510_ib_push(&cmd->ib, A510_LS4_0(0u, A510_SS4_DIRECT, A510_SB4_CS_SSBO, count));
      a510_ib_push(&cmd->ib, A510_ST4_CONSTANTS);
      a510_ib_push(&cmd->ib, 0u);
      for (uint32_t i = 0u; i < count; ++i) {
         uint32_t sz = ssbo_size[i];
         /* Guard against A510 WIDTH==0 quirk on exact 64 KiB multiples (e.g. 262144B ring buffer). */
         if (sz > 0xFFFFu && (sz & 0xFFFFu) == 0u)
            sz -= 4u;
         a510_ib_push(&cmd->ib, A510_SSBO_1_0_WIDTH(sz & 0xFFFFu));
         a510_ib_push(&cmd->ib, A510_SSBO_1_1_HEIGHT(sz >> 16));
      }

      a510_ib_pkt7(&cmd->ib, A510_CP_LOAD_STATE4, 3u + 2u * count);
      a510_ib_push(&cmd->ib, A510_LS4_0(0u, A510_SS4_DIRECT, A510_SB4_CS_SSBO, count));
      a510_ib_push(&cmd->ib, A510_ST4_UBO);
      a510_ib_push(&cmd->ib, 0u);
      for (uint32_t i = 0u; i < count; ++i) {
         a510_ib_push(&cmd->ib, (uint32_t)(ssbo_iova[i] & 0xFFFFFFFFull));
         a510_ib_push(&cmd->ib, (uint32_t)(ssbo_iova[i] >> 32));
      }
   }

   /* Merge ALL compute constants into one flat buffer so A510's 4-vec4 upload unit never clobbers
    * adjacent allocations (push constants, driver params, UBO ranges, UBO ptrs, immediates). */
   uint32_t cbuf[1024];
   memset(cbuf, 0, sizeof(cbuf));
   uint32_t max_dw = 0u;

   if (pipe->push_const_dwords > 0u) {
      uint32_t base = pipe->push_const_base_vec4 * 4u;
      uint32_t n = MIN2(pipe->push_const_dwords, 1024u - base);
      memcpy(&cbuf[base], cmd->push_consts, n * 4u);
      if (base + n > max_dw) max_dw = base + n;
   }

   if (ir3_const_can_upload(&cs->allocs, IR3_CONST_ALLOC_DRIVER_PARAMS, v->constlen)) {
      struct ir3_driver_params_cs dp = {
         .num_work_groups_x = gx,
         .num_work_groups_y = gy,
         .num_work_groups_z = gz,
         .work_dim = 3u,
         .local_group_size_x = pipe->local_size[0],
         .local_group_size_y = pipe->local_size[1],
         .local_group_size_z = pipe->local_size[2],
      };
      uint32_t base = cs->allocs.consts[IR3_CONST_ALLOC_DRIVER_PARAMS].offset_vec4 * 4u;
      uint32_t n = MIN2(cs->allocs.consts[IR3_CONST_ALLOC_DRIVER_PARAMS].size_vec4 * 4u,
                        (uint32_t)(sizeof(dp) / 4u));
      if (base + n <= 1024u) {
         memcpy(&cbuf[base], &dp, n * 4u);
         if (base + n > max_dw) max_dw = base + n;
      }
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

   uint32_t ptr_ubos = MAX2(pl ? pl->num_ubos : 0u, cs->num_ubos);
   if (ptr_ubos > 0u &&
       ir3_const_can_upload(&cs->allocs, IR3_CONST_ALLOC_UBO_PTRS, v->constlen)) {
      uint32_t base = cs->allocs.consts[IR3_CONST_ALLOC_UBO_PTRS].offset_vec4 * 4u;
      for (uint32_t u = 0u; u < ptr_ubos && base + u * 2u + 2u <= 1024u; ++u) {
         uint64_t addr = (u < A510_MAX_UBOS) ? ubo_iova[u] : 0ull;
         if (cs->consts_ubo.idx >= 0 && u == (uint32_t)cs->consts_ubo.idx)
            addr = pipe->shader_const_iova;
         cbuf[base + u * 2u] = (uint32_t)(addr & 0xFFFFFFFFull);
         cbuf[base + u * 2u + 1u] = (uint32_t)(addr >> 32);
      }
      if (base + ptr_ubos * 2u > max_dw) max_dw = MIN2(base + ptr_ubos * 2u, 1024u);
   }

   if (pl && pl->num_images > 0u) {
      a510_emit_storage_images(cmd, pl, cmd->sets, v, SB4_CS_TEX, SB4_CS_SSBO, cbuf, &max_dw);
   }

   if (v->imm_state.count > 0u) {
      uint32_t base = cs->allocs.max_const_offset_vec4 * 4u;
      uint32_t n = MIN2(v->imm_state.count, 1024u - MIN2(base, 1024u));
      if (n > 0u) {
         memcpy(&cbuf[base], v->imm_state.values, n * 4u);
         if (base + n > max_dw) max_dw = base + n;
      }
   }

   if (max_dw > 0u) {
      a510_emit_cs_load_state_const(&cmd->ib, 0u, cbuf, max_dw);
   }

   /* GPU-side indirect load (SS4_INDIRECT, matching Mesa fd5_emit_const_bo) for all aligned UBO ranges. */
   for (uint32_t i = 0u; i < cs->ubo_state.num_enabled; ++i) {
      const struct ir3_ubo_range *r = &cs->ubo_state.range[i];
      uint32_t dst_vec4 = r->offset / 16u;
      uint32_t bytes = (r->end > r->start) ? (r->end - r->start) : 0u;
      if (bytes == 0u || dst_vec4 >= cs_constlen_vec4) continue;
      if (cs->consts_ubo.idx >= 0 && r->ubo.block == (uint32_t)cs->consts_ubo.idx) continue;
      if (r->ubo.block < A510_MAX_UBOS && ubo_iova[r->ubo.block]) {
         uint64_t src_addr = ubo_iova[r->ubo.block] + r->start;
         if ((dst_vec4 & 3u) == 0u && (src_addr & 0xFull) == 0ull) {
            uint32_t units = align(DIV_ROUND_UP(bytes, 16u), 4u);
            if (dst_vec4 + units > cs_constlen_vec4)
               units = (cs_constlen_vec4 - dst_vec4) & ~3u;
            if (units > 0u) {
               a510_ib_pkt7(&cmd->ib, A510_CP_LOAD_STATE4, 3u);
               a510_ib_push(&cmd->ib, A510_LS4_0(dst_vec4, A510_SS4_INDIRECT, A510_SB4_CS_SHADER, units));
               a510_ib_push(&cmd->ib, A510_ST4_CONSTANTS | ((uint32_t)(src_addr & 0xFFFFFFFCull)));
               a510_ib_push(&cmd->ib, (uint32_t)(src_addr >> 32));
            }
         }
      }
   }
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdDispatchBase(VkCommandBuffer commandBuffer,
                     uint32_t baseGroupX,
                     uint32_t baseGroupY,
                     uint32_t baseGroupZ,
                     uint32_t groupCountX,
                     uint32_t groupCountY,
                     uint32_t groupCountZ)
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   (void)baseGroupX;
   (void)baseGroupY;
   (void)baseGroupZ;
   if (!cmd->compute_pipeline || groupCountX == 0u || groupCountY == 0u || groupCountZ == 0u)
      return;

   a510_emit_compute_state_and_bindings(cmd, groupCountX, groupCountY, groupCountZ);

   A510ComputeDispatchDesc ddesc = {
      .work_dim = 3u,
      .local_size = {
         cmd->compute_pipeline->local_size[0],
         cmd->compute_pipeline->local_size[1],
         cmd->compute_pipeline->local_size[2],
      },
      .num_groups = { groupCountX, groupCountY, groupCountZ },
   };
   (void)a510_emit_compute_dispatch(&cmd->ib, &ddesc);
}

VKAPI_ATTR void VKAPI_CALL
a510_CmdDispatchIndirect(VkCommandBuffer commandBuffer, VkBuffer _buffer, VkDeviceSize offset)
{
   VK_FROM_HANDLE(a510_cmd_buffer, cmd, commandBuffer);
   VK_FROM_HANDLE(a510_buffer, buf, _buffer);
   if (!cmd->compute_pipeline)
      return;
   a510_cmd_mark_read_mem(cmd, buf->mem);

   a510_emit_compute_state_and_bindings(cmd, 1u, 1u, 1u);

   A510ComputeDispatchDesc ddesc = {
      .work_dim = 3u,
      .local_size = {
         cmd->compute_pipeline->local_size[0],
         cmd->compute_pipeline->local_size[1],
         cmd->compute_pipeline->local_size[2],
      },
      .num_groups = { 1u, 1u, 1u },
   };
   (void)a510_emit_compute_dispatch_indirect(&cmd->ib, &ddesc, buf->iova + offset);
}

/* ---------- Queue Submission ---------- */

static void
a510_send_legacy_import_notes(A510KnlDevice *knl,
                              uint32_t kind,
                              const uint64_t *handles,
                              uint32_t count,
                              bool overflow)
{
   uint32_t words[NativeAdrenoNoteWords];
   if (overflow) {
      words[0] = 0xFFFFFFFFu;
      (void)a510_knl_note(knl, kind, words, 1u);
      return;
   }
   if (count == 0u) {
      (void)a510_knl_note(knl, kind, words, 0u);
      return;
   }
   /* Send in 15-handle chunks (30 x uint32_t per Note); KMD accumulates within a submit. */
   for (uint32_t off = 0u; off < count; off += 15u) {
      uint32_t batch = MIN2(15u, count - off);
      for (uint32_t k = 0u; k < batch; ++k) {
         words[k * 2u + 0u] = (uint32_t)(handles[off + k] & 0xFFFFFFFFull);
         words[k * 2u + 1u] = (uint32_t)(handles[off + k] >> 32);
      }
      (void)a510_knl_note(knl, kind, words, batch * 2u);
   }
}

VkResult
a510_queue_submit(struct vk_queue *vk_queue, struct vk_queue_submit *submit)
{
   struct a510_queue *q = container_of(vk_queue, struct a510_queue, vk);
   struct a510_device *dev = q->device;

   /* Wait on any input wait syncs first. */
   for (uint32_t i = 0u; i < submit->wait_count; ++i) {
      VkResult wr = vk_sync_wait(&dev->vk, submit->waits[i].sync,
                                 submit->waits[i].wait_value,
                                 VK_SYNC_WAIT_COMPLETE, OS_TIMEOUT_INFINITE);
      if (wr != VK_SUCCESS)
         return wr;
   }

   uint64_t dirty_handles[A510_MAX_TRACKED_IMPORTS];
   uint32_t dirty_count = 0u;
   bool dirty_overflow = false;
   uint64_t read_handles[A510_MAX_TRACKED_IMPORTS];
   uint32_t read_count = 0u;
   bool read_overflow = false;
   uint32_t total_dwords = 0u;
   uint32_t total_slices = 0u;
   for (uint32_t i = 0u; i < submit->command_buffer_count; ++i) {
      struct a510_cmd_buffer *cmd =
         container_of(submit->command_buffers[i], struct a510_cmd_buffer, vk);
      if (cmd->has_ib) {
         for (uint32_t c = 0u; c <= cmd->ib_cur_chunk && c < cmd->ib_chunk_count; ++c) {
            uint32_t dw = (c == cmd->ib_cur_chunk) ? (uint32_t)cmd->ib.count : cmd->ib_chunk_dwords[c];
            if (dw > 0u) {
               total_dwords += dw;
               total_slices++;
            }
         }
      }
      if (cmd->dirty_import_overflow) {
         dirty_overflow = true;
      } else if (!dirty_overflow) {
         for (uint32_t d = 0u; d < cmd->dirty_import_count; ++d) {
            uint64_t h = cmd->dirty_imports[d];
            bool dup = false;
            for (uint32_t k = 0u; k < dirty_count; ++k) {
               if (dirty_handles[k] == h) { dup = true; break; }
            }
            if (!dup) {
               if (dirty_count < A510_MAX_TRACKED_IMPORTS) dirty_handles[dirty_count++] = h;
               else dirty_overflow = true;
            }
         }
      }
      if (cmd->read_import_overflow) {
         read_overflow = true;
      } else if (!read_overflow) {
         for (uint32_t d = 0u; d < cmd->read_import_count; ++d) {
            uint64_t h = cmd->read_imports[d];
            bool dup = false;
            for (uint32_t k = 0u; k < read_count; ++k) {
               if (read_handles[k] == h) { dup = true; break; }
            }
            if (!dup) {
               if (read_count < A510_MAX_TRACKED_IMPORTS) read_handles[read_count++] = h;
               else read_overflow = true;
            }
         }
      }
   }

   /* Merge read + write handles into unified ScopedImports entries for single-syscall submit. */
   A510KnlScopedImport scoped[NativeAdrenoAbiScopedMaxBuffers];
   uint32_t scoped_count = 0u;
   bool scoped_overflow = dirty_overflow || read_overflow;
   if (!scoped_overflow) {
      for (uint32_t k = 0u; k < read_count; ++k) {
         if (scoped_count < NativeAdrenoAbiScopedMaxBuffers) {
            scoped[scoped_count].handle = read_handles[k];
            scoped[scoped_count].mode = NativeAdrenoScopedImportRead;
            scoped_count++;
         } else {
            scoped_overflow = true;
            break;
         }
      }
      for (uint32_t k = 0u; k < dirty_count && !scoped_overflow; ++k) {
         uint64_t h = dirty_handles[k];
         bool merged = false;
         for (uint32_t j = 0u; j < scoped_count; ++j) {
            if (scoped[j].handle == h) {
               scoped[j].mode = NativeAdrenoScopedImportReadWrite;
               merged = true;
               break;
            }
         }
         if (!merged) {
            if (scoped_count < NativeAdrenoAbiScopedMaxBuffers) {
               scoped[scoped_count].handle = h;
               scoped[scoped_count].mode = NativeAdrenoScopedImportScanoutWrite;
               scoped_count++;
            } else {
               scoped_overflow = true;
            }
         }
      }
   }

   const bool has_dirty_writes = dirty_overflow || (dirty_count > 0u);
   const bool use_scoped_single_call =
      ((dev->knl.params.flags & NativeAdrenoParamsSubmitManifest) != 0u) &&
      !scoped_overflow &&
      total_slices > 0u &&
      total_slices <= NativeAdrenoAbiMaxBuffers &&
      (total_slices + scoped_count) <= NativeAdrenoAbiScopedMaxBuffers;

   uint64_t fence = 0u;
   if (total_slices > 0u) {
      simple_mtx_lock(&dev->submit_mtx);
      dev->last_submit_dwords = total_dwords;
      dev->last_submit_slices = total_slices;
      if (total_dwords > dev->max_submit_dwords)
         dev->max_submit_dwords = total_dwords;

      A510KnlIbSlice slices[NativeAdrenoAbiMaxBuffers];
      size_t slice_count = 0u;
      int rc = 0;

      if (use_scoped_single_call) {
         for (uint32_t i = 0u; i < submit->command_buffer_count; ++i) {
            struct a510_cmd_buffer *cmd =
               container_of(submit->command_buffers[i], struct a510_cmd_buffer, vk);
            if (!cmd->has_ib)
               continue;
            for (uint32_t c = 0u; c <= cmd->ib_cur_chunk && c < cmd->ib_chunk_count; ++c) {
               uint32_t dw = (c == cmd->ib_cur_chunk) ? (uint32_t)cmd->ib.count : cmd->ib_chunk_dwords[c];
               if (dw == 0u)
                  continue;
               slices[slice_count].bo = &cmd->ib_chunks[c];
               slices[slice_count].offset_bytes = 0u;
               slices[slice_count].size_bytes = (uint64_t)dw * 4u;
               slice_count++;
            }
         }
         rc = a510_knl_submit_ibs_scoped(&dev->knl, 0u, slices, slice_count,
                                         scoped, scoped_count, &fence);
         if (rc == 0 && fence > dev->last_submitted_fence)
            dev->last_submitted_fence = fence;
      } else {
         bool sent_read_note = false;
         for (uint32_t i = 0u; i < submit->command_buffer_count && rc == 0; ++i) {
            struct a510_cmd_buffer *cmd =
               container_of(submit->command_buffers[i], struct a510_cmd_buffer, vk);
            if (!cmd->has_ib)
               continue;
            for (uint32_t c = 0u; c <= cmd->ib_cur_chunk && c < cmd->ib_chunk_count; ++c) {
               uint32_t dw = (c == cmd->ib_cur_chunk) ? (uint32_t)cmd->ib.count : cmd->ib_chunk_dwords[c];
               if (dw == 0u)
                  continue;
               slices[slice_count].bo = &cmd->ib_chunks[c];
               slices[slice_count].offset_bytes = 0u;
               slices[slice_count].size_bytes = (uint64_t)dw * 4u;
               slice_count++;
               if (slice_count == NativeAdrenoAbiMaxBuffers) {
                  a510_send_legacy_import_notes(&dev->knl, 0xA5100001u,
                                                dirty_handles, dirty_count, dirty_overflow);
                  a510_send_legacy_import_notes(&dev->knl, 0xA5100002u,
                                                read_handles, sent_read_note ? 0u : read_count,
                                                sent_read_note ? false : read_overflow);
                  sent_read_note = true;
                  rc = a510_knl_submit_ibs(&dev->knl, 0u, slices, slice_count, &fence);
                  if (rc == 0 && fence > dev->last_submitted_fence)
                     dev->last_submitted_fence = fence;
                  slice_count = 0u;
                  if (rc != 0)
                     break;
               }
            }
         }
         if (rc == 0 && slice_count > 0u) {
            a510_send_legacy_import_notes(&dev->knl, 0xA5100001u,
                                          dirty_handles, dirty_count, dirty_overflow);
            a510_send_legacy_import_notes(&dev->knl, 0xA5100002u,
                                          read_handles, sent_read_note ? 0u : read_count,
                                          sent_read_note ? false : read_overflow);
            rc = a510_knl_submit_ibs(&dev->knl, 0u, slices, slice_count, &fence);
            if (rc == 0 && fence > dev->last_submitted_fence)
               dev->last_submitted_fence = fence;
         }
      }
      if (rc == 0 && fence != 0ull) {
         if (has_dirty_writes) {
            uint64_t prev_df = __atomic_load_n(&dev->last_dirty_import_fence, __ATOMIC_RELAXED);
            if (fence > prev_df)
               __atomic_store_n(&dev->last_dirty_import_fence, fence, __ATOMIC_RELEASE);
         }
         for (uint32_t i = 0u; i < submit->command_buffer_count; ++i) {
            struct a510_cmd_buffer *cmd =
               container_of(submit->command_buffers[i], struct a510_cmd_buffer, vk);
            cmd->last_submit_fence = fence;
         }
      }
      simple_mtx_unlock(&dev->submit_mtx);
      if (rc != 0)
         return vk_queue_set_lost(&q->vk, "a510_knl_submit_ibs failed: %d", rc);
   }

   for (uint32_t i = 0u; i < submit->signal_count; ++i) {
      struct vk_sync *s = submit->signals[i].sync;
      if (s->type == &a510_sync_type) {
         struct a510_sync *as = container_of(s, struct a510_sync, base);
         as->fence = fence;
         as->signaled = (fence == 0u);
      } else {
         if (fence && a510_device_wait_fence(dev, fence, 5000000000ull) == 0)
            a510_maybe_report_io_diag(dev, fence);
         (void)vk_sync_signal(&dev->vk, s, submit->signals[i].signal_value);
      }
   }

   return VK_SUCCESS;
}
