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
#include "ir3/ir3_compiler.h"
#include "ir3/ir3_shader.h"

#include "../a510_knl.h"
#include "../a510_knl_darwin.h"
#include "../a510_compute_pm4.h"
#include "../../kernel/NativeAdrenoA510PM4.h"

#include "a510_entrypoints.h"

#define A510_MAX_SETS               4u
#define A510_MAX_BINDINGS_PER_SET   16u
#define A510_MAX_SSBOS              16u
#define A510_MAX_UBOS               16u
#define A510_MAX_PUSH_CONST_BYTES   128u
#define A510_CMD_BO_BYTES           (256u * 1024u) /* 256 KiB per command IB */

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

struct a510_device {
   struct vk_device vk;
   struct a510_physical_device *pdev;
   struct a510_queue *queue;
   struct ir3_compiler *compiler;
   A510DarwinConn *darwin_conn;
   A510KnlDevice knl;
   simple_mtx_t submit_mtx;
   uint64_t last_submitted_fence;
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

struct a510_descriptor_binding {
   uint32_t binding;
   VkDescriptorType type;
   uint32_t count;
   VkShaderStageFlags stages;
};

struct a510_descriptor_set_layout {
   struct vk_object_base base;
   uint32_t binding_count;
   struct a510_descriptor_binding bindings[A510_MAX_BINDINGS_PER_SET];
};

struct a510_pipeline_layout {
   struct vk_object_base base;
   uint32_t set_count;
   struct a510_descriptor_set_layout *sets[A510_MAX_SETS];
   uint32_t push_const_size;
   /* Flat SSBO / UBO slot map: [set][binding] -> slot index (or -1) */
   int8_t ssbo_slot[A510_MAX_SETS][A510_MAX_BINDINGS_PER_SET];
   int8_t ubo_slot[A510_MAX_SETS][A510_MAX_BINDINGS_PER_SET];
   uint32_t num_ssbos;
   uint32_t num_ubos;
};

struct a510_descriptor_entry {
   VkDescriptorType type;
   uint64_t iova;
   uint64_t range;
   void *cpu_ptr;
};

struct a510_descriptor_set {
   struct vk_object_base base;
   struct a510_descriptor_set_layout *layout;
   struct a510_descriptor_entry entries[A510_MAX_BINDINGS_PER_SET];
};

struct a510_descriptor_pool {
   struct vk_object_base base;
   struct list_head sets;
};

struct a510_pipeline {
   struct vk_object_base base;
   struct a510_pipeline_layout *layout;
   struct ir3_shader *shader;
   struct ir3_shader_variant *variant;
   A510KnlBo shader_bo;
   uint32_t local_size[3];
   uint32_t push_const_base_vec4;
   uint32_t push_const_dwords;
};

struct a510_cmd_buffer {
   struct vk_command_buffer vk;
   struct a510_device *device;
   A510KnlBo ib_bo;
   A510IbWriter ib;
   bool has_ib;

   /* Bound compute state */
   struct a510_pipeline *compute_pipeline;
   struct a510_pipeline_layout *compute_layout;
   struct a510_descriptor_set *sets[A510_MAX_SETS];
   uint8_t push_consts[A510_MAX_PUSH_CONST_BYTES];
   bool compute_prog_dirty;
};

struct a510_query_pool {
   struct vk_object_base base;
   VkQueryType type;
   uint32_t count;
   uint64_t *values;
};

VK_DEFINE_HANDLE_CASTS(a510_instance, vk.base, VkInstance, VK_OBJECT_TYPE_INSTANCE)
VK_DEFINE_HANDLE_CASTS(a510_physical_device, vk.base, VkPhysicalDevice, VK_OBJECT_TYPE_PHYSICAL_DEVICE)
VK_DEFINE_HANDLE_CASTS(a510_device, vk.base, VkDevice, VK_OBJECT_TYPE_DEVICE)
VK_DEFINE_HANDLE_CASTS(a510_queue, vk.base, VkQueue, VK_OBJECT_TYPE_QUEUE)
VK_DEFINE_HANDLE_CASTS(a510_cmd_buffer, vk.base, VkCommandBuffer, VK_OBJECT_TYPE_COMMAND_BUFFER)

VK_DEFINE_NONDISP_HANDLE_CASTS(a510_device_memory, base, VkDeviceMemory, VK_OBJECT_TYPE_DEVICE_MEMORY)
VK_DEFINE_NONDISP_HANDLE_CASTS(a510_buffer, vk.base, VkBuffer, VK_OBJECT_TYPE_BUFFER)
VK_DEFINE_NONDISP_HANDLE_CASTS(a510_descriptor_set_layout, base, VkDescriptorSetLayout, VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT)
VK_DEFINE_NONDISP_HANDLE_CASTS(a510_pipeline_layout, base, VkPipelineLayout, VK_OBJECT_TYPE_PIPELINE_LAYOUT)
VK_DEFINE_NONDISP_HANDLE_CASTS(a510_descriptor_pool, base, VkDescriptorPool, VK_OBJECT_TYPE_DESCRIPTOR_POOL)
VK_DEFINE_NONDISP_HANDLE_CASTS(a510_descriptor_set, base, VkDescriptorSet, VK_OBJECT_TYPE_DESCRIPTOR_SET)
VK_DEFINE_NONDISP_HANDLE_CASTS(a510_pipeline, base, VkPipeline, VK_OBJECT_TYPE_PIPELINE)
VK_DEFINE_NONDISP_HANDLE_CASTS(a510_query_pool, base, VkQueryPool, VK_OBJECT_TYPE_QUERY_POOL)

extern const struct vk_sync_type a510_sync_type;
extern const struct vk_command_buffer_ops a510_cmd_buffer_ops;

VkResult a510_queue_submit(struct vk_queue *vk_queue, struct vk_queue_submit *submit);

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

#endif
