/* SPDX-License-Identifier: MIT */
#ifndef A510_VK_PRIVATE_H
#define A510_VK_PRIVATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "util/list.h"
#include "util/macros.h"
#include "util/simple_mtx.h"
#include "util/u_math.h"

#include "vulkan/vulkan_core.h"
#include "vk_buffer.h"
#include "vk_command_buffer.h"
#include "vk_command_pool.h"
#include "vk_device.h"
#include "vk_device_memory.h"
#include "vk_instance.h"
#include "vk_log.h"
#include "vk_object.h"
#include "vk_physical_device.h"
#include "vk_queue.h"
#include "vk_sync.h"
#include "vk_sync_timeline.h"

#include "common/freedreno_dev_info.h"
#include "common/fd5_hw.h"
#include "ir3/ir3_compiler.h"
#include "ir3/ir3_shader.h"

#include "../a510_knl.h"
#include "../a510_knl_darwin.h"
#include "../a510_compute_pm4.h"
#include "../../kernel/NativeAdrenoA510PM4.h"

#include "a510_entrypoints.h"

#ifndef COND
#define COND(bool, val) ((bool) ? (val) : 0u)
#endif
#ifndef regid
#define regid(num, comp) (((num) << 2) | ((comp) & 0x3u))
#endif
#ifndef VALIDREG
#define VALIDREG(r) ((r) != regid(63, 0))
#endif
#ifndef CONDREG
#define CONDREG(r, val) COND(VALIDREG(r), (val))
#endif

#define A510_MAX_SETS               8u
#define A510_MAX_BINDINGS_PER_SET   64u
#define A510_MAX_ENTRIES_PER_SET    128u
#define A510_MAX_SSBOS              32u
#define A510_MAX_UBOS               32u
#define A510_MAX_TEXTURES           32u
#define A510_MAX_SAMPLERS           16u
#define A510_MAX_IMAGES             16u
#define A510_MAX_VERTEX_BINDINGS    16u
#define A510_MAX_VERTEX_ATTRIBS     16u
#define A510_MAX_COLOR_ATTACHMENTS  8u
#define A510_MAX_RP_ATTACHMENTS     12u
#define A510_MAX_SUBPASSES          8u
#define A510_MAX_MIPS               15u
#define A510_MAX_PUSH_CONST_BYTES   128u
#define A510_CMD_BO_BYTES           (128u * 1024u) /* 128 KiB per command IB chunk (chains up to 64 chunks = 8 MiB) */
#define A510_MAX_CMD_CHUNKS         64u
#define A510_MAX_TRACKED_IMPORTS    128u
#define A510_SHADER_ARENA_BYTES     (2u * 1024u * 1024u) /* 2 MiB shared shader BO */

struct a510_image_view;
struct a510_sampler;
struct nir_shader;

struct a510_format_info {
   enum a5xx_color_fmt rb_fmt;
   enum a5xx_tex_fmt tex_fmt;
   enum a5xx_vtx_fmt vtx_fmt;
   enum a5xx_depth_format depth_fmt;
   enum a3xx_color_swap swap;
   uint8_t cpp;
   bool srgb;
   bool is_depth;
   bool is_stencil;
   bool is_int;
   bool is_sint;
   bool is_uint;
   bool has_alpha;
};

struct a510_instance {
   struct vk_instance vk;
};

struct a510_physical_device {
   struct vk_physical_device vk;
   struct a510_instance *instance;
   struct fd_dev_id dev_id;
   struct fd_dev_info dev_info;
   struct vk_sync_timeline_type timeline_type;
   const struct vk_sync_type *sync_types[3];
   VkPhysicalDeviceMemoryProperties mem_props;
};

struct a510_queue {
   struct vk_queue vk;
   struct a510_device *device;
};

struct a510_rp_xray {
   uint32_t w, h, pitch, fmt, lo, clr;
   uint32_t mrt0_iova_lo;
   bool imported;
   void *mapped;
   uint64_t bytes;
   bool has_draw;
   bool d_idx;
   uint32_t d_cnt, d_va, d_su, d_z, d_st, d_bl, d_pt;
   int32_t vp_x, vp_y, vp_w, vp_h;
   uint32_t sc_w, sc_h;
   uint32_t idx_type;
   int32_t vtx_off;
   uint32_t idx_vals[4];
   uint32_t ssbo_iova_lo[2], ssbo_size[2], ssbo_dw0[2];
   uint32_t ubo0_dw0, ubo0_dw1, s0_pc0, s0_pc1;
   uint32_t pc_dwords, pc0;
   uint32_t vs_ilen, vs_clen, vs_ssbo, vs_pos;
   uint32_t fs_ilen, fs_clen, fs_ssbo, fs_col0;
   uint32_t link_cnt, link_maxloc, vtx_regid;
   uint32_t d_tex, d_ubo, d_ssbo, d_tx0;
};

struct a510_device {
   struct vk_device vk;
   struct a510_physical_device *pdev;
   struct a510_queue *queue;
   struct ir3_compiler *compiler;
   A510DarwinConn *darwin_conn;
   A510KnlDevice knl;
   A510KnlBo event_bo;        /* 4 KiB scratch BO for CP_EVENT_WRITE timestamps */
   A510KnlBo border_color_bo; /* 4 KiB standard Vulkan border color table (6 x 0x80B) */
   A510KnlBo shader_arena_bo; /* 2 MiB shared shader binary pool (avoids KMD BO exhaustion) */
   uint64_t shader_arena_off;
   simple_mtx_t shader_arena_mtx;
   A510KnlBo pvtmem_bo;       /* Lazy per-fiber private scratch memory for spilling shaders */
   uint32_t pvtmem_per_fiber;
   uint32_t pvtmem_per_sp;
   simple_mtx_t pvtmem_mtx;
   simple_mtx_t submit_mtx;
   uint64_t last_submitted_fence;
   uint64_t completed_fence;
   uint64_t last_dirty_import_fence;
   uint64_t synced_dirty_fence;
   uint32_t max_submit_dwords;
   uint32_t last_submit_dwords;
   uint32_t last_submit_slices;
   uint32_t wait_timeout_streak;
   bool hang_reported;
   bool pvtmem_reported;
   uint32_t oom_reports;
   uint32_t io_diag_rp_count;
   uint32_t io_diag_reports_sent;
   uint64_t io_diag_fence;
   struct a510_rp_xray io_xray;
};

struct a510_sync {
   struct vk_sync base;
   uint64_t fence;
   bool signaled;
};

struct a510_device_memory {
   struct vk_object_base base;
   A510KnlBo bo;
   uint64_t size;
   void *mapped;
   bool imported;
};

struct a510_buffer {
   struct vk_buffer vk;
   struct a510_device_memory *mem;
   uint64_t mem_offset;
   uint64_t iova;
};

struct a510_buffer_view {
   struct vk_object_base base;
   struct a510_buffer *buffer;
   VkFormat format;
   uint64_t offset;
   uint64_t range;
};

struct a510_image_mip {
   uint32_t offset;
   uint32_t pitch;
   uint32_t size;
   uint32_t width;
   uint32_t height;
};

struct a510_image {
   struct vk_object_base base;
   VkImageType type;
   VkFormat format;
   VkExtent3D extent;
   uint32_t mip_levels;
   uint32_t array_layers;
   VkSampleCountFlagBits samples;
   VkImageTiling tiling;
   VkImageUsageFlags usage;
   struct a510_format_info fmt;
   struct a510_image_mip mips[A510_MAX_MIPS];
   uint32_t layer_stride;
   uint64_t total_size;
   struct a510_device_memory *mem;
   uint64_t mem_offset;
   uint64_t iova;
};

struct a510_image_view {
   struct vk_object_base base;
   struct a510_image *image;
   VkImageViewType view_type;
   VkFormat format;
   struct a510_format_info fmt;
   VkImageSubresourceRange range;
   uint32_t base_width;
   uint32_t base_height;
   uint32_t pitch;
   uint32_t layer_stride;
   uint64_t offset;
   uint32_t texconst[12];
};

struct a510_sampler {
   struct vk_object_base base;
   uint32_t texsamp[4];
   bool needs_border;
};

struct a510_rp_attachment {
   VkFormat format;
   VkAttachmentLoadOp load_op;
   VkAttachmentStoreOp store_op;
   VkAttachmentLoadOp stencil_load_op;
   VkAttachmentStoreOp stencil_store_op;
};

struct a510_rp_subpass {
   uint32_t color_count;
   uint32_t color_attachments[A510_MAX_COLOR_ATTACHMENTS];
   uint32_t depth_attachment; /* VK_ATTACHMENT_UNUSED if none */
};

struct a510_render_pass {
   struct vk_object_base base;
   uint32_t attachment_count;
   struct a510_rp_attachment attachments[A510_MAX_RP_ATTACHMENTS];
   uint32_t subpass_count;
   struct a510_rp_subpass subpasses[A510_MAX_SUBPASSES];
   /* Active subpass 0 aliases for convenience */
   uint32_t color_count;
   uint32_t color_attachments[A510_MAX_COLOR_ATTACHMENTS];
   uint32_t depth_attachment; /* VK_ATTACHMENT_UNUSED if none */
};

struct a510_framebuffer {
   struct vk_object_base base;
   uint32_t width;
   uint32_t height;
   uint32_t layers;
   uint32_t attachment_count;
   struct a510_image_view *attachments[A510_MAX_RP_ATTACHMENTS];
};

struct a510_descriptor_binding {
   uint32_t binding;
   VkDescriptorType type;
   uint32_t count;
   uint32_t entry_offset;
   VkShaderStageFlags stages;
   bool has_immutable_samplers;
};

struct a510_descriptor_set_layout {
   struct vk_object_base base;
   uint32_t binding_count;
   uint32_t entry_count;
   struct a510_descriptor_binding bindings[A510_MAX_BINDINGS_PER_SET];
   int16_t binding_to_idx[A510_MAX_BINDINGS_PER_SET];
   struct a510_sampler *immutable_samplers[A510_MAX_ENTRIES_PER_SET];
};

struct a510_pipeline_layout {
   struct vk_object_base base;
   uint32_t set_count;
   struct a510_descriptor_set_layout *sets[A510_MAX_SETS];
   uint32_t push_const_size;
   /* Flat resource base slot maps: [set][binding] -> base slot index (or -1) */
   int8_t ssbo_slot[A510_MAX_SETS][A510_MAX_BINDINGS_PER_SET];
   int8_t ubo_slot[A510_MAX_SETS][A510_MAX_BINDINGS_PER_SET];
   int8_t tex_slot[A510_MAX_SETS][A510_MAX_BINDINGS_PER_SET];
   int8_t samp_slot[A510_MAX_SETS][A510_MAX_BINDINGS_PER_SET];
   int8_t image_slot[A510_MAX_SETS][A510_MAX_BINDINGS_PER_SET];
   uint32_t num_ssbos;
   uint32_t num_ubos;
   uint32_t num_textures;
   uint32_t num_samplers;
   uint32_t num_images;
};

struct a510_descriptor_entry {
   VkDescriptorType type;
   struct a510_buffer *buffer;
   uint64_t buf_offset;
   uint64_t iova;
   uint64_t range;
   bool whole_size;
   void *cpu_ptr;
   struct a510_image_view *image_view;
   struct a510_sampler *sampler;
};

struct a510_descriptor_set {
   struct vk_object_base base;
   struct a510_descriptor_set_layout *layout;
   struct a510_descriptor_entry entries[A510_MAX_ENTRIES_PER_SET];
};

struct a510_descriptor_pool {
   struct vk_object_base base;
   struct list_head sets;
};

struct a510_vertex_binding {
   uint32_t binding;
   uint32_t stride;
   VkVertexInputRate input_rate;
};

struct a510_vertex_attrib {
   uint32_t location;
   uint32_t binding;
   VkFormat format;
   uint32_t offset;
};

struct a510_pipeline {
   struct vk_object_base base;
   bool is_graphics;
   struct a510_pipeline_layout *layout;

   /* Compute shader state */
   struct ir3_shader *shader;
   struct ir3_shader_variant *variant;
   A510KnlBo shader_bo;
   uint64_t shader_iova;
   A510KnlBo shader_const_bo;
   uint64_t shader_const_iova;
   uint32_t local_size[3];
   uint32_t push_const_base_vec4;
   uint32_t push_const_dwords;

   /* Graphics VS + FS state */
   struct ir3_shader *vs_shader;
   struct ir3_shader_variant *vs_variant;
   A510KnlBo vs_bo;
   uint64_t vs_iova;
   A510KnlBo vs_const_bo;
   uint64_t vs_const_iova;
   uint32_t vs_push_dwords;

   struct ir3_shader *fs_shader;
   struct ir3_shader_variant *fs_variant;
   A510KnlBo fs_bo;
   uint64_t fs_iova;
   A510KnlBo fs_const_bo;
   uint64_t fs_const_iova;
   uint32_t fs_push_dwords;
   bool uses_input_attachment;

   /* Vertex input */
   uint32_t vb_count;
   struct a510_vertex_binding vbs[A510_MAX_VERTEX_BINDINGS];
   uint32_t va_count;
   struct a510_vertex_attrib vas[A510_MAX_VERTEX_ATTRIBS];

   /* Fixed-function graphics state */
   enum pc_di_primtype prim_type;
   bool primitive_restart;
   bool rasterizer_discard;
   uint32_t gras_su_cntl;
   uint32_t pc_raster_cntl;
   uint32_t pc_primitive_cntl;
   uint32_t gras_cl_cntl;
   uint32_t rb_depth_cntl;
   uint32_t rb_stencil_control;
   uint32_t rb_stencilrefmask;
   uint32_t rb_stencilrefmask_bf;
   uint32_t rb_mrt_control[A510_MAX_COLOR_ATTACHMENTS];
   uint32_t rb_mrt_blend_control[A510_MAX_COLOR_ATTACHMENTS];
   uint32_t rb_blend_cntl;
   uint32_t sp_blend_cntl;
   uint32_t sample_mask;
   float static_blend_constants[4];
   bool has_static_viewport;
   VkViewport static_viewport;
   bool has_static_scissor;
   VkRect2D static_scissor;
   bool dynamic_viewport;
   bool dynamic_scissor;
   bool dynamic_blend_constants;
   bool dynamic_stencil_reference;
};

struct a510_cmd_buffer {
   struct vk_command_buffer vk;
   struct a510_device *device;
   A510KnlBo ib_chunks[A510_MAX_CMD_CHUNKS];
   uint32_t ib_chunk_dwords[A510_MAX_CMD_CHUNKS];
   uint32_t ib_chunk_count; /* allocated chunks (1..A510_MAX_CMD_CHUNKS) */
   uint32_t ib_cur_chunk;   /* active recording chunk index */
   A510IbWriter ib;
   bool has_ib;
   bool ib_overflow;
   uint64_t last_submit_fence;

   /* Bound compute state */
   struct a510_pipeline *compute_pipeline;
   struct a510_pipeline_layout *compute_layout;
   struct a510_descriptor_set *sets[A510_MAX_SETS];
   uint32_t compute_dyn_offsets[A510_MAX_SETS][A510_MAX_ENTRIES_PER_SET];
   uint8_t push_consts[A510_MAX_PUSH_CONST_BYTES];
   bool compute_prog_dirty;

   /* Bound graphics state */
   struct a510_pipeline *gfx_pipeline;
   struct a510_pipeline_layout *gfx_layout;
   struct a510_descriptor_set *gfx_sets[A510_MAX_SETS];
   uint32_t gfx_dyn_offsets[A510_MAX_SETS][A510_MAX_ENTRIES_PER_SET];
   struct a510_buffer *vertex_buffers[A510_MAX_VERTEX_BINDINGS];
   uint64_t vertex_offsets[A510_MAX_VERTEX_BINDINGS];
   struct a510_buffer *index_buffer;
   uint64_t index_offset;
   VkIndexType index_type;
   VkViewport viewport;
   bool viewport_set;
   VkRect2D scissor;
   bool scissor_set;
   float blend_constants[4];
   bool blend_constants_set;
   uint8_t stencil_ref[2];
   bool gfx_prog_dirty;
   bool gfx_rp_dirty;
   bool gfx_vp_dirty;
   bool gfx_sc_dirty;
   bool gfx_blend_const_dirty;
   bool gfx_stencil_dirty;
   bool gfx_vtx_dirty;
   bool gfx_desc_dirty;
   bool gfx_push_dirty;
   bool emitted_vp_valid;
   float emitted_vp[6];
   bool emitted_sc_valid;
   uint32_t emitted_sc[4];
   bool emitted_dp_valid;
   uint32_t emitted_dp_fv;
   uint32_t emitted_dp_fi;
   bool emitted_dp_idx;
   uint32_t gfx_cached_max_loc;
   uint32_t gfx_cached_vs_const_dw;
   uint32_t gfx_cached_fs_const_dw;
   bool gfx_restore_emitted;

   /* Active render pass */
   bool in_render_pass;
   struct a510_render_pass *render_pass;
   uint32_t subpass_idx;
   struct a510_framebuffer *framebuffer;
   VkRect2D render_area;

   /* Per-command-buffer diagnostic counters for first large frame */
   uint32_t draw_count;
   uint32_t blit2d_count;
#ifdef A510_ENABLE_RP_XRAY
   struct a510_rp_xray xray;
#endif

   /* Imported host BOs written/read by this command buffer (for selective KMD bounce sync) */
   uint64_t dirty_imports[A510_MAX_TRACKED_IMPORTS];
   uint32_t dirty_import_count;
   bool dirty_import_overflow;
   uint64_t read_imports[A510_MAX_TRACKED_IMPORTS];
   uint32_t read_import_count;
   bool read_import_overflow;
};

struct a510_query_pool {
   struct vk_object_base base;
   VkQueryType type;
   uint32_t count;
   uint64_t *values;
};

struct a510_pipeline_cache {
   struct vk_object_base base;
};

struct a510_event {
   struct vk_object_base base;
   bool signaled;
};

VK_DEFINE_HANDLE_CASTS(a510_instance, vk.base, VkInstance, VK_OBJECT_TYPE_INSTANCE)
VK_DEFINE_HANDLE_CASTS(a510_physical_device, vk.base, VkPhysicalDevice, VK_OBJECT_TYPE_PHYSICAL_DEVICE)
VK_DEFINE_HANDLE_CASTS(a510_device, vk.base, VkDevice, VK_OBJECT_TYPE_DEVICE)
VK_DEFINE_HANDLE_CASTS(a510_queue, vk.base, VkQueue, VK_OBJECT_TYPE_QUEUE)
VK_DEFINE_HANDLE_CASTS(a510_cmd_buffer, vk.base, VkCommandBuffer, VK_OBJECT_TYPE_COMMAND_BUFFER)

VK_DEFINE_NONDISP_HANDLE_CASTS(a510_device_memory, base, VkDeviceMemory, VK_OBJECT_TYPE_DEVICE_MEMORY)
VK_DEFINE_NONDISP_HANDLE_CASTS(a510_buffer, vk.base, VkBuffer, VK_OBJECT_TYPE_BUFFER)
VK_DEFINE_NONDISP_HANDLE_CASTS(a510_buffer_view, base, VkBufferView, VK_OBJECT_TYPE_BUFFER_VIEW)
VK_DEFINE_NONDISP_HANDLE_CASTS(a510_image, base, VkImage, VK_OBJECT_TYPE_IMAGE)
VK_DEFINE_NONDISP_HANDLE_CASTS(a510_image_view, base, VkImageView, VK_OBJECT_TYPE_IMAGE_VIEW)
VK_DEFINE_NONDISP_HANDLE_CASTS(a510_sampler, base, VkSampler, VK_OBJECT_TYPE_SAMPLER)
VK_DEFINE_NONDISP_HANDLE_CASTS(a510_render_pass, base, VkRenderPass, VK_OBJECT_TYPE_RENDER_PASS)
VK_DEFINE_NONDISP_HANDLE_CASTS(a510_framebuffer, base, VkFramebuffer, VK_OBJECT_TYPE_FRAMEBUFFER)
VK_DEFINE_NONDISP_HANDLE_CASTS(a510_descriptor_set_layout, base, VkDescriptorSetLayout, VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT)
VK_DEFINE_NONDISP_HANDLE_CASTS(a510_pipeline_layout, base, VkPipelineLayout, VK_OBJECT_TYPE_PIPELINE_LAYOUT)
VK_DEFINE_NONDISP_HANDLE_CASTS(a510_descriptor_pool, base, VkDescriptorPool, VK_OBJECT_TYPE_DESCRIPTOR_POOL)
VK_DEFINE_NONDISP_HANDLE_CASTS(a510_descriptor_set, base, VkDescriptorSet, VK_OBJECT_TYPE_DESCRIPTOR_SET)
VK_DEFINE_NONDISP_HANDLE_CASTS(a510_pipeline, base, VkPipeline, VK_OBJECT_TYPE_PIPELINE)
VK_DEFINE_NONDISP_HANDLE_CASTS(a510_pipeline_cache, base, VkPipelineCache, VK_OBJECT_TYPE_PIPELINE_CACHE)
VK_DEFINE_NONDISP_HANDLE_CASTS(a510_event, base, VkEvent, VK_OBJECT_TYPE_EVENT)
VK_DEFINE_NONDISP_HANDLE_CASTS(a510_query_pool, base, VkQueryPool, VK_OBJECT_TYPE_QUERY_POOL)

extern const struct vk_sync_type a510_sync_type;
extern const struct vk_command_buffer_ops a510_cmd_buffer_ops;

VkResult a510_queue_submit(struct vk_queue *vk_queue, struct vk_queue_submit *submit);
int a510_device_wait_fence(struct a510_device *dev, uint64_t fence, uint64_t timeout_ns);
void a510_maybe_report_io_diag(struct a510_device *dev, uint64_t retired_fence);
bool a510_cmd_ensure_space(struct a510_cmd_buffer *cmd, size_t min_dwords);
struct a510_format_info a510_get_format_info(VkFormat format);
uint64_t a510_alloc_shader_binary(struct a510_device *dev, const void *bin,
                                  uint32_t size, uint32_t min_pad_bytes,
                                  A510KnlBo *fallback_bo);
bool a510_ensure_pvtmem(struct a510_device *dev, uint32_t pvtmem_size,
                        uint64_t *out_iova, uint32_t *out_per_fiber,
                        uint32_t *out_per_sp);
void a510_pack_clear_color(const struct a510_format_info *fi, const VkClearColorValue *c,
                           uint32_t out_dw[4]);
void a510_emit_mem_fill(A510IbWriter *ib, uint64_t iova, uint64_t bytes, uint32_t pattern);
void a510_emit_2d_buffer_copy(struct a510_cmd_buffer *cmd, uint64_t src_iova,
                              uint64_t dst_iova, uint64_t bytes);
void a510_emit_hw_clear_rect(struct a510_cmd_buffer *cmd,
                             enum a5xx_color_fmt rb_fmt, enum a3xx_color_swap swap, bool srgb,
                             uint64_t iova, uint32_t pitch, uint32_t array_pitch,
                             uint32_t x1, uint32_t y1, uint32_t x2, uint32_t y2,
                             const uint32_t clear_dw[4]);
void a510_emit_event_write(struct a510_cmd_buffer *cmd, enum vgt_event_type evt, bool timestamp);
void a510_emit_uche_invalidate(A510IbWriter *ib);
void a510_emit_restore_state(struct a510_cmd_buffer *cmd);
void a510_emit_storage_images(struct a510_cmd_buffer *cmd,
                              const struct a510_pipeline_layout *pl,
                              struct a510_descriptor_set *const *sets,
                              const struct ir3_shader_variant *v,
                              enum a4xx_state_block sb_tex,
                              enum a4xx_state_block sb_ssbo,
                              uint32_t *cbuf, uint32_t *max_dw);
bool a510_lower_shader_tex_and_images(struct nir_shader *nir,
                                      const struct a510_pipeline_layout *pl);

/* Inline PM4 helpers */
static inline bool a510_ib_push(A510IbWriter *w, uint32_t dword) {
   if (w->count >= w->capacity) return false;
   w->words[w->count++] = dword;
   return true;
}

static inline bool a510_ib_pkt4(A510IbWriter *w, uint32_t reg_dword, uint32_t count) {
   return a510_ib_push(w, a510_pm4_type4_header(reg_dword, count));
}

static inline bool a510_ib_pkt7(A510IbWriter *w, uint32_t opcode, uint32_t count) {
   return a510_ib_push(w, a510_pm4_type7_header(opcode, count));
}

static inline bool a510_ib_addr(A510IbWriter *w, uint64_t addr) {
   return a510_ib_push(w, (uint32_t)(addr & 0xFFFFFFFFull)) &&
          a510_ib_push(w, (uint32_t)(addr >> 32));
}

static inline const struct a510_descriptor_binding *
a510_dsl_find_binding(const struct a510_descriptor_set_layout *sl, uint32_t binding) {
   if (!sl || binding >= A510_MAX_BINDINGS_PER_SET)
      return NULL;
   int16_t idx = sl->binding_to_idx[binding];
   if (idx < 0 || (uint32_t)idx >= sl->binding_count)
      return NULL;
   return &sl->bindings[idx];
}

static inline void a510_cmd_mark_written_handle(struct a510_cmd_buffer *cmd, uint64_t handle) {
   if (!cmd || handle == 0ull || cmd->dirty_import_overflow) return;
   for (uint32_t i = 0u; i < cmd->dirty_import_count; ++i) {
      if (cmd->dirty_imports[i] == handle) return;
   }
   if (cmd->dirty_import_count < A510_MAX_TRACKED_IMPORTS) {
      cmd->dirty_imports[cmd->dirty_import_count++] = handle;
   } else {
      cmd->dirty_import_overflow = true;
   }
}

static inline void a510_cmd_mark_written_mem(struct a510_cmd_buffer *cmd,
                                             const struct a510_device_memory *mem) {
   if (mem && mem->imported && mem->bo.handle)
      a510_cmd_mark_written_handle(cmd, mem->bo.handle);
}

static inline void a510_cmd_mark_read_handle(struct a510_cmd_buffer *cmd, uint64_t handle) {
   if (!cmd || handle == 0ull || cmd->read_import_overflow) return;
   for (uint32_t i = 0u; i < cmd->read_import_count; ++i) {
      if (cmd->read_imports[i] == handle) return;
   }
   if (cmd->read_import_count < A510_MAX_TRACKED_IMPORTS) {
      cmd->read_imports[cmd->read_import_count++] = handle;
   } else {
      cmd->read_import_overflow = true;
   }
}

static inline void a510_cmd_mark_read_mem(struct a510_cmd_buffer *cmd,
                                          const struct a510_device_memory *mem) {
   if (mem && mem->imported && mem->bo.handle)
      a510_cmd_mark_read_handle(cmd, mem->bo.handle);
}

static inline void a510_cmd_mark_gfx_all_dirty(struct a510_cmd_buffer *cmd, bool reset_cached_vp_sc) {
   if (!cmd) return;
   cmd->gfx_prog_dirty = true;
   cmd->gfx_rp_dirty = true;
   cmd->gfx_vp_dirty = true;
   cmd->gfx_sc_dirty = true;
   cmd->gfx_blend_const_dirty = true;
   cmd->gfx_stencil_dirty = true;
   cmd->gfx_vtx_dirty = true;
   cmd->gfx_desc_dirty = true;
   cmd->gfx_push_dirty = true;
   cmd->emitted_dp_valid = false;
   if (reset_cached_vp_sc) {
      cmd->emitted_vp_valid = false;
      cmd->emitted_sc_valid = false;
   }
}

#endif
