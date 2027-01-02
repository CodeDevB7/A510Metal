/* SPDX-License-Identifier: MIT */
#include "a510_vk_private.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "util/half_float.h"
#include "util/os_time.h"
#include "vulkan/vk_icd.h"
#include "vk_alloc.h"
#include "vk_common_entrypoints.h"
#include "vk_util.h"

/* ---------- Sync object backed by NativeAdrenoABI v2 hardware fences ---------- */

static VkResult
a510_sync_init(struct vk_device *vk_dev, struct vk_sync *vk_sync, uint64_t initial_value)
{
   struct a510_sync *sync = container_of(vk_sync, struct a510_sync, base);
   (void)vk_dev;
   sync->fence = 0u;
   sync->signaled = (initial_value != 0u);
   return VK_SUCCESS;
}

static void
a510_sync_finish(struct vk_device *vk_dev, struct vk_sync *vk_sync)
{
   (void)vk_dev;
   (void)vk_sync;
}

static VkResult
a510_sync_signal(struct vk_device *vk_dev, struct vk_sync *vk_sync, uint64_t value)
{
   struct a510_sync *sync = container_of(vk_sync, struct a510_sync, base);
   (void)vk_dev;
   (void)value;
   sync->fence = 0u;
   sync->signaled = true;
   return VK_SUCCESS;
}

static VkResult
a510_sync_reset(struct vk_device *vk_dev, struct vk_sync *vk_sync)
{
   struct a510_sync *sync = container_of(vk_sync, struct a510_sync, base);
   (void)vk_dev;
   sync->fence = 0u;
   sync->signaled = false;
   return VK_SUCCESS;
}

static VkResult
a510_sync_move(struct vk_device *vk_dev, struct vk_sync *vk_dst, struct vk_sync *vk_src)
{
   struct a510_sync *dst = container_of(vk_dst, struct a510_sync, base);
   struct a510_sync *src = container_of(vk_src, struct a510_sync, base);
   (void)vk_dev;
   dst->fence = src->fence;
   dst->signaled = src->signaled;
   src->fence = 0u;
   src->signaled = false;
   return VK_SUCCESS;
}

int
a510_device_wait_fence(struct a510_device *dev, uint64_t fence, uint64_t timeout_ns)
{
   if (!dev || fence == 0ull)
      return 0;
   uint64_t dirty_f = __atomic_load_n(&dev->last_dirty_import_fence, __ATOMIC_ACQUIRE);
   uint64_t synced_f = __atomic_load_n(&dev->synced_dirty_fence, __ATOMIC_ACQUIRE);
   bool needs_kmd_sync = (dirty_f > synced_f) && (synced_f < fence);

   uint64_t done = __atomic_load_n(&dev->completed_fence, __ATOMIC_ACQUIRE);
   if (fence <= done && !needs_kmd_sync)
      return 0;

   /* Bounce-safe zero-syscall StatusPage fast-path when no GPU-written imported BOs
    * require KMD syncDmaToImported() writeback for this fence. */
   if (!needs_kmd_sync) {
      uint32_t retired32 = 0u;
      if (a510_knl_poll_status_retired(&dev->knl, &retired32, NULL) &&
          (int32_t)(retired32 - (uint32_t)fence) >= 0) {
         while (fence > done &&
                !__atomic_compare_exchange_n(&dev->completed_fence, &done, fence, true,
                                             __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
         }
         return 0;
      }
   }

   int rc = a510_knl_wait_fence(&dev->knl, fence, timeout_ns);
   if (rc == 0) {
      while (fence > done &&
             !__atomic_compare_exchange_n(&dev->completed_fence, &done, fence, true,
                                          __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
      }
      uint64_t cur_sync = __atomic_load_n(&dev->synced_dirty_fence, __ATOMIC_ACQUIRE);
      while (fence > cur_sync &&
             !__atomic_compare_exchange_n(&dev->synced_dirty_fence, &cur_sync, fence, true,
                                          __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
      }
   }
   return rc;
}

void
a510_maybe_report_io_diag(struct a510_device *dev, uint64_t retired_fence)
{
   (void)dev;
   (void)retired_fence;
}

static VkResult
a510_sync_wait(struct vk_device *vk_dev,
               struct vk_sync *vk_sync,
               uint64_t wait_value,
               enum vk_sync_wait_flags wait_flags,
               uint64_t abs_timeout_ns)
{
   struct a510_device *dev = container_of(vk_dev, struct a510_device, vk);
   struct a510_sync *sync = container_of(vk_sync, struct a510_sync, base);
   (void)wait_value;
   (void)wait_flags;

   if (sync->signaled)
      return VK_SUCCESS;
   if (sync->fence == 0u)
      return VK_TIMEOUT;

   uint64_t now = os_time_get_nano();
   uint64_t rel_ns = (abs_timeout_ns == OS_TIMEOUT_INFINITE)
                        ? 5000000000ull
                        : (abs_timeout_ns > now ? abs_timeout_ns - now : 0ull);
   int rc = a510_device_wait_fence(dev, sync->fence, rel_ns);
   if (rc == 0) {
      sync->signaled = true;
      dev->wait_timeout_streak = 0u;
      a510_maybe_report_io_diag(dev, sync->fence);
      return VK_SUCCESS;
   }
   if (rel_ns >= 50000000ull) {
      dev->wait_timeout_streak++;
      if (!dev->hang_reported && (rel_ns >= 500000000ull || dev->wait_timeout_streak >= 10u)) {
         dev->hang_reported = true;
         char msg[64];
         snprintf(msg, sizeof(msg), "P A510 wait-to f=%llu dw=%u/%u sl=%u pvt=%u",
                  (unsigned long long)sync->fence,
                  dev->last_submit_dwords, dev->max_submit_dwords,
                  dev->last_submit_slices, dev->pvtmem_per_fiber);
         (void)a510_knl_report_text(&dev->knl, msg);
      }
   }
   return VK_TIMEOUT;
}

const struct vk_sync_type a510_sync_type = {
   .size = sizeof(struct a510_sync),
   .features = VK_SYNC_FEATURE_BINARY |
               VK_SYNC_FEATURE_GPU_WAIT |
               VK_SYNC_FEATURE_GPU_MULTI_WAIT |
               VK_SYNC_FEATURE_CPU_WAIT |
               VK_SYNC_FEATURE_CPU_RESET |
               VK_SYNC_FEATURE_CPU_SIGNAL,
   .init = a510_sync_init,
   .finish = a510_sync_finish,
   .signal = a510_sync_signal,
   .reset = a510_sync_reset,
   .move = a510_sync_move,
   .wait = a510_sync_wait,
};

/* ---------- Instance & Physical Device ---------- */

static const struct vk_instance_extension_table a510_instance_extensions = {
   .KHR_get_physical_device_properties2 = true,
   .KHR_external_memory_capabilities = true,
   .KHR_external_fence_capabilities = true,
   .KHR_external_semaphore_capabilities = true,
   .EXT_debug_utils = true,
};

static const struct vk_device_extension_table a510_device_extensions = {
   /* NOTE: Do NOT enable KHR_16bit_storage or KHR_buffer_device_address on Adreno 510!
    * Mesa ir3_a4xx.c (gen5) hardcodes 32-bit ldgb/stgb (corrupting 16-bit SSBO shift=1)
    * and has emit_intrinsic_{load,store}_global_ir3 == NULL. Disabling them lets
    * metal2vulkan cleanly emit 32-bit SSBO/UBO accesses (BufferAccess::Floor). */
   .KHR_bind_memory2 = true,
   .KHR_create_renderpass2 = true,
   .KHR_dedicated_allocation = true,
   .KHR_descriptor_update_template = true,
   .KHR_device_group = true,
   .KHR_driver_properties = true,
   .KHR_external_memory = true,
   .KHR_external_memory_fd = true,
   .KHR_get_memory_requirements2 = true,
   .KHR_image_format_list = true,
   .KHR_imageless_framebuffer = true,
   .KHR_maintenance1 = true,
   .KHR_maintenance2 = true,
   .KHR_maintenance3 = true,
   .KHR_relaxed_block_layout = true,
   .KHR_sampler_mirror_clamp_to_edge = true,
   .KHR_separate_depth_stencil_layouts = true,
   .KHR_shader_float16_int8 = true,
   .KHR_shader_float_controls = true,
   .KHR_shader_terminate_invocation = true,
   .KHR_spirv_1_4 = true,
   .KHR_storage_buffer_storage_class = true,
   .KHR_timeline_semaphore = true,
   .KHR_uniform_buffer_standard_layout = true,
   .KHR_zero_initialize_workgroup_memory = true,
   .EXT_attachment_feedback_loop_layout = true,
   .EXT_depth_clip_enable = true,
   .EXT_external_memory_dma_buf = true,
   .EXT_external_memory_host = true,
   .EXT_host_query_reset = true,
   .EXT_image_drm_format_modifier = true,
   .EXT_image_robustness = true,
   .EXT_primitive_topology_list_restart = true,
   .EXT_provoking_vertex = true,
   .EXT_queue_family_foreign = true,
   .EXT_rasterization_order_attachment_access = true,
   .EXT_scalar_block_layout = true,
   .EXT_shader_demote_to_helper_invocation = true,
   .ARM_rasterization_order_attachment_access = true,
};

static void
a510_physical_device_destroy(struct vk_physical_device *vk_pdev)
{
   struct a510_physical_device *pdev = container_of(vk_pdev, struct a510_physical_device, vk);
   vk_physical_device_finish(&pdev->vk);
   vk_free(&pdev->instance->vk.alloc, pdev);
}

static VkResult
a510_enumerate_devices(struct vk_instance *vk_inst)
{
   struct a510_instance *inst = container_of(vk_inst, struct a510_instance, vk);

   struct a510_physical_device *pdev =
      vk_zalloc(&inst->vk.alloc, sizeof(*pdev), 8, VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE);
   if (!pdev)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   pdev->instance = inst;
   pdev->dev_id.gpu_id = 510;
   pdev->dev_id.chip_id = 0x05010000u;

   const struct fd_dev_info *raw_info = fd_dev_info_raw(&pdev->dev_id);
   if (!raw_info) {
      vk_free(&inst->vk.alloc, pdev);
      return VK_ERROR_INCOMPATIBLE_DRIVER;
   }
   pdev->dev_info = *raw_info;

   struct vk_features features = {
      .robustBufferAccess = true,
      .independentBlend = true,
      .dualSrcBlend = true,
      .logicOp = true,
      .depthClamp = true,
      .depthBiasClamp = true,
      .fillModeNonSolid = true,
      .sampleRateShading = true,
      .alphaToOne = true,
      .shaderClipDistance = true,
      .shaderCullDistance = true,
      .shaderInt16 = true,
      .shaderFloat16 = true,
      .storageBuffer16BitAccess = false,
      .uniformAndStorageBuffer16BitAccess = false,
      .fragmentStoresAndAtomics = true,
      .vertexPipelineStoresAndAtomics = true,
      .shaderStorageImageExtendedFormats = true,
      .shaderStorageImageReadWithoutFormat = true,
      .shaderStorageImageWriteWithoutFormat = true,
      .shaderSampledImageArrayDynamicIndexing = true,
      .shaderStorageBufferArrayDynamicIndexing = true,
      .shaderUniformBufferArrayDynamicIndexing = true,
      .shaderStorageImageArrayDynamicIndexing = true,
      .shaderDemoteToHelperInvocation = true,
      .shaderTerminateInvocation = true,
      .shaderZeroInitializeWorkgroupMemory = true,
      .shaderDrawParameters = true,
      .fullDrawIndexUint32 = true,
      .multiDrawIndirect = true,
      .drawIndirectFirstInstance = true,
      .imageCubeArray = true,
      .shaderImageGatherExtended = true,
      .shaderResourceMinLod = true,
      .samplerMirrorClampToEdge = true,
      .robustImageAccess = true,
      .depthClipEnable = true,
      .primitiveTopologyListRestart = true,
      .provokingVertexLast = true,
      .rasterizationOrderColorAttachmentAccess = true,
      .rasterizationOrderDepthAttachmentAccess = true,
      .rasterizationOrderStencilAttachmentAccess = true,
      .attachmentFeedbackLoopLayout = true,
      .bufferDeviceAddress = false,
      .samplerAnisotropy = true,
      .timelineSemaphore = true,
      .hostQueryReset = true,
      .uniformBufferStandardLayout = true,
      .scalarBlockLayout = true,
      .imagelessFramebuffer = true,
      .separateDepthStencilLayouts = true,
   };

   struct vk_properties props = {
      .apiVersion = VK_MAKE_API_VERSION(0, 1, 2, 0),
      .driverVersion = vk_get_driver_version(),
      .vendorID = 0x5143u,
      .deviceID = 0x05010000u,
      .deviceType = VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU,
      .maxImageDimension1D = 16384u,
      .maxImageDimension2D = 16384u,
      .maxImageDimension3D = 2048u,
      .maxImageDimensionCube = 16384u,
      .maxImageArrayLayers = 2048u,
      .maxTexelBufferElements = 128u * 1024u * 1024u,
      .maxUniformBufferRange = 65536u,
      .maxStorageBufferRange = 64u * 1024u * 1024u,
      .maxPushConstantsSize = A510_MAX_PUSH_CONST_BYTES,
      .maxMemoryAllocationCount = 4096u,
      .maxSamplerAllocationCount = 4096u,
      .bufferImageGranularity = 64u,
      .maxBoundDescriptorSets = A510_MAX_SETS,
      .maxPerStageDescriptorSamplers = A510_MAX_SAMPLERS,
      .maxPerStageDescriptorUniformBuffers = A510_MAX_UBOS,
      .maxPerStageDescriptorStorageBuffers = A510_MAX_SSBOS,
      .maxPerStageDescriptorSampledImages = A510_MAX_TEXTURES,
      .maxPerStageDescriptorStorageImages = A510_MAX_IMAGES,
      .maxPerStageDescriptorInputAttachments = 8u,
      .maxPerStageResources = 128u,
      .maxDescriptorSetSamplers = A510_MAX_SAMPLERS,
      .maxDescriptorSetUniformBuffers = A510_MAX_UBOS,
      .maxDescriptorSetUniformBuffersDynamic = 16u,
      .maxDescriptorSetStorageBuffers = A510_MAX_SSBOS,
      .maxDescriptorSetStorageBuffersDynamic = 16u,
      .maxDescriptorSetSampledImages = A510_MAX_TEXTURES,
      .maxDescriptorSetStorageImages = A510_MAX_IMAGES,
      .maxDescriptorSetInputAttachments = 8u,
      .maxVertexInputAttributes = 16u,
      .maxVertexInputBindings = 16u,
      .maxVertexInputAttributeOffset = 4095u,
      .maxVertexInputBindingStride = 2048u,
      .maxVertexOutputComponents = 64u,
      .maxFragmentInputComponents = 64u,
      .maxFragmentOutputAttachments = 8u,
      .maxFragmentCombinedOutputResources = 16u,
      .maxComputeSharedMemorySize = 32768u,
      .maxComputeWorkGroupCount = { 65535u, 65535u, 65535u },
      .maxComputeWorkGroupInvocations = 1024u,
      .maxComputeWorkGroupSize = { 1024u, 1024u, 64u },
      .subPixelPrecisionBits = 8u,
      .subTexelPrecisionBits = 8u,
      .mipmapPrecisionBits = 8u,
      .maxDrawIndexedIndexValue = UINT32_MAX,
      .maxSamplerLodBias = 15.0f,
      .maxSamplerAnisotropy = 16.0f,
      .maxViewports = 1u,
      .maxViewportDimensions = { 16384u, 16384u },
      .viewportBoundsRange = { -32768.0f, 32767.0f },
      .minMemoryMapAlignment = 4096u,
      .minTexelBufferOffsetAlignment = 64u,
      .minUniformBufferOffsetAlignment = 64u,
      .minStorageBufferOffsetAlignment = 64u,
      .minTexelOffset = -8,
      .maxTexelOffset = 7,
      .maxFramebufferWidth = 16384u,
      .maxFramebufferHeight = 16384u,
      .maxFramebufferLayers = 2048u,
      .framebufferColorSampleCounts = VK_SAMPLE_COUNT_1_BIT,
      .framebufferDepthSampleCounts = VK_SAMPLE_COUNT_1_BIT,
      .framebufferStencilSampleCounts = VK_SAMPLE_COUNT_1_BIT,
      .framebufferNoAttachmentsSampleCounts = VK_SAMPLE_COUNT_1_BIT,
      .maxColorAttachments = 8u,
      .sampledImageColorSampleCounts = VK_SAMPLE_COUNT_1_BIT,
      .sampledImageIntegerSampleCounts = VK_SAMPLE_COUNT_1_BIT,
      .sampledImageDepthSampleCounts = VK_SAMPLE_COUNT_1_BIT,
      .sampledImageStencilSampleCounts = VK_SAMPLE_COUNT_1_BIT,
      .storageImageSampleCounts = VK_SAMPLE_COUNT_1_BIT,
      .timestampComputeAndGraphics = true,
      .timestampPeriod = 52.083333f, /* 19.2 MHz RBBM_ALWAYSON */
      .lineWidthRange = { 1.0f, 1.0f },
      .pointSizeRange = { 1.0f, 4092.0f },
      .optimalBufferCopyOffsetAlignment = 64u,
      .optimalBufferCopyRowPitchAlignment = 64u,
      .nonCoherentAtomSize = 64u,
      .minImportedHostPointerAlignment = 4096u,
      .driverID = VK_DRIVER_ID_MESA_TURNIP,
      .conformanceVersion = { 1, 2, 0, 0 },
      .subgroupSize = 64u,
      .subgroupSupportedStages = VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
      .subgroupSupportedOperations = VK_SUBGROUP_FEATURE_BASIC_BIT,
      .maxTimelineSemaphoreValueDifference = UINT64_MAX,
      .maxMemoryAllocationSize = 32u * 1024u * 1024u,
      .provokingVertexModePerPipeline = true,
   };
   snprintf(props.deviceName, sizeof(props.deviceName), "Qualcomm Adreno 510 (A510Metal)");
   snprintf(props.driverName, sizeof(props.driverName), "A510Metal");
   snprintf(props.driverInfo, sizeof(props.driverInfo), "Adreno 510 Vulkan 1.2 (UniXNU)");
   memset(props.pipelineCacheUUID, 0x51, sizeof(props.pipelineCacheUUID));

   struct vk_physical_device_dispatch_table dispatch_table;
   vk_physical_device_dispatch_table_from_entrypoints(
      &dispatch_table, &a510_physical_device_entrypoints, true);

   VkResult result = vk_physical_device_init(&pdev->vk, &inst->vk,
                                             &a510_device_extensions,
                                             &features, &props, &dispatch_table);
   if (result != VK_SUCCESS) {
      vk_free(&inst->vk.alloc, pdev);
      return result;
   }

   pdev->timeline_type = vk_sync_timeline_get_type(&a510_sync_type);
   pdev->sync_types[0] = &a510_sync_type;
   pdev->sync_types[1] = &pdev->timeline_type.sync;
   pdev->sync_types[2] = NULL;
   pdev->vk.supported_sync_types = pdev->sync_types;

   pdev->mem_props.memoryHeapCount = 1u;
   pdev->mem_props.memoryHeaps[0].size = 256ull * 1024ull * 1024ull;
   pdev->mem_props.memoryHeaps[0].flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;
   pdev->mem_props.memoryTypeCount = 1u;
   pdev->mem_props.memoryTypes[0].heapIndex = 0u;
   pdev->mem_props.memoryTypes[0].propertyFlags =
      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

   list_addtail(&pdev->vk.link, &inst->vk.physical_devices.list);
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_EnumerateInstanceVersion(uint32_t *pApiVersion)
{
   *pApiVersion = VK_MAKE_API_VERSION(0, 1, 2, 0);
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_EnumerateInstanceExtensionProperties(const char *pLayerName,
                                          uint32_t *pPropertyCount,
                                          VkExtensionProperties *pProperties)
{
   if (pLayerName)
      return vk_error(NULL, VK_ERROR_LAYER_NOT_PRESENT);
   return vk_enumerate_instance_extension_properties(
      &a510_instance_extensions, pPropertyCount, pProperties);
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_EnumerateInstanceLayerProperties(uint32_t *pPropertyCount,
                                      VkLayerProperties *pProperties)
{
   (void)pProperties;
   *pPropertyCount = 0u;
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_CreateInstance(const VkInstanceCreateInfo *pCreateInfo,
                    const VkAllocationCallbacks *pAllocator,
                    VkInstance *pInstance)
{
   if (!pAllocator)
      pAllocator = vk_default_allocator();

   struct a510_instance *inst =
      vk_zalloc(pAllocator, sizeof(*inst), 8, VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE);
   if (!inst)
      return vk_error(NULL, VK_ERROR_OUT_OF_HOST_MEMORY);

   struct vk_instance_dispatch_table dispatch_table;
   vk_instance_dispatch_table_from_entrypoints(&dispatch_table, &a510_instance_entrypoints, true);

   VkResult result = vk_instance_init(&inst->vk, &a510_instance_extensions,
                                      &dispatch_table, pCreateInfo, pAllocator);
   if (result != VK_SUCCESS) {
      vk_free(pAllocator, inst);
      return result;
   }

   inst->vk.physical_devices.try_create_for_drm = NULL;
   inst->vk.physical_devices.enumerate = a510_enumerate_devices;
   inst->vk.physical_devices.destroy = a510_physical_device_destroy;

   *pInstance = a510_instance_to_handle(inst);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
a510_DestroyInstance(VkInstance _instance, const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(a510_instance, inst, _instance);
   if (!inst)
      return;
   vk_instance_finish(&inst->vk);
   vk_free2(&inst->vk.alloc, pAllocator, inst);
}

VKAPI_ATTR void VKAPI_CALL
a510_GetPhysicalDeviceQueueFamilyProperties2(VkPhysicalDevice physicalDevice,
                                             uint32_t *pQueueFamilyPropertyCount,
                                             VkQueueFamilyProperties2 *pQueueFamilyProperties)
{
   (void)physicalDevice;
   VK_OUTARRAY_MAKE_TYPED(VkQueueFamilyProperties2, out,
                          pQueueFamilyProperties, pQueueFamilyPropertyCount);
   vk_outarray_append_typed(VkQueueFamilyProperties2, &out, p) {
      p->queueFamilyProperties = (VkQueueFamilyProperties){
         .queueFlags = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT,
         .queueCount = 1u,
         .timestampValidBits = 64u,
         .minImageTransferGranularity = { 1u, 1u, 1u },
      };
   }
}

VKAPI_ATTR void VKAPI_CALL
a510_GetPhysicalDeviceMemoryProperties2(VkPhysicalDevice physicalDevice,
                                        VkPhysicalDeviceMemoryProperties2 *pMemoryProperties)
{
   VK_FROM_HANDLE(a510_physical_device, pdev, physicalDevice);
   pMemoryProperties->memoryProperties = pdev->mem_props;
}

VKAPI_ATTR void VKAPI_CALL
a510_GetPhysicalDeviceFormatProperties2(VkPhysicalDevice physicalDevice,
                                        VkFormat format,
                                        VkFormatProperties2 *pFormatProperties)
{
   (void)physicalDevice;
   struct a510_format_info fi = a510_get_format_info(format);
   VkFormatFeatureFlags feats =
      VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
      VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
      VK_FORMAT_FEATURE_TRANSFER_DST_BIT |
      VK_FORMAT_FEATURE_BLIT_SRC_BIT |
      VK_FORMAT_FEATURE_BLIT_DST_BIT;
   if (fi.is_depth || fi.is_stencil) {
      feats |= VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT;
   } else {
      feats |= VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT |
               VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
               VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT |
               VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
   }
   pFormatProperties->formatProperties = (VkFormatProperties){
      .linearTilingFeatures = feats,
      .optimalTilingFeatures = feats,
      .bufferFeatures = VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT |
                        VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT |
                        VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT,
   };

   VkDrmFormatModifierPropertiesListEXT *mod_list =
      vk_find_struct(pFormatProperties->pNext, DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT);
   if (mod_list) {
      VK_OUTARRAY_MAKE_TYPED(VkDrmFormatModifierPropertiesEXT, out,
                             mod_list->pDrmFormatModifierProperties,
                             &mod_list->drmFormatModifierCount);
      vk_outarray_append_typed(VkDrmFormatModifierPropertiesEXT, &out, mp) {
         mp->drmFormatModifier = 0ull; /* DRM_FORMAT_MOD_LINEAR */
         mp->drmFormatModifierPlaneCount = 1u;
         mp->drmFormatModifierTilingFeatures = feats;
      }
   }

   VkDrmFormatModifierPropertiesList2EXT *mod_list2 =
      vk_find_struct(pFormatProperties->pNext, DRM_FORMAT_MODIFIER_PROPERTIES_LIST_2_EXT);
   if (mod_list2) {
      VK_OUTARRAY_MAKE_TYPED(VkDrmFormatModifierProperties2EXT, out,
                             mod_list2->pDrmFormatModifierProperties,
                             &mod_list2->drmFormatModifierCount);
      vk_outarray_append_typed(VkDrmFormatModifierProperties2EXT, &out, mp) {
         mp->drmFormatModifier = 0ull; /* DRM_FORMAT_MOD_LINEAR */
         mp->drmFormatModifierPlaneCount = 1u;
         mp->drmFormatModifierTilingFeatures = (VkFormatFeatureFlags2)feats;
      }
   }
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_GetPhysicalDeviceImageFormatProperties2(VkPhysicalDevice physicalDevice,
                                             const VkPhysicalDeviceImageFormatInfo2 *pImageFormatInfo,
                                             VkImageFormatProperties2 *pImageFormatProperties)
{
   (void)physicalDevice;
   const VkPhysicalDeviceImageDrmFormatModifierInfoEXT *mod_info =
      vk_find_struct_const(pImageFormatInfo->pNext, PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT);
   if (mod_info && mod_info->drmFormatModifier != 0ull)
      return VK_ERROR_FORMAT_NOT_SUPPORTED;

   uint32_t max_w = 16384u, max_h = 16384u, max_d = 1u, max_layers = 2048u;
   if (pImageFormatInfo->type == VK_IMAGE_TYPE_1D) {
      max_h = 1u;
   } else if (pImageFormatInfo->type == VK_IMAGE_TYPE_3D) {
      max_w = max_h = max_d = 2048u;
      max_layers = 1u;
   }
   pImageFormatProperties->imageFormatProperties = (VkImageFormatProperties){
      .maxExtent = { max_w, max_h, max_d },
      .maxMipLevels = A510_MAX_MIPS,
      .maxArrayLayers = max_layers,
      .sampleCounts = VK_SAMPLE_COUNT_1_BIT,
      .maxResourceSize = 256ull * 1024ull * 1024ull,
   };
   const VkPhysicalDeviceExternalImageFormatInfo *ext_in =
      vk_find_struct_const(pImageFormatInfo->pNext, PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO);
   VkExternalImageFormatProperties *ext =
      vk_find_struct(pImageFormatProperties->pNext, EXTERNAL_IMAGE_FORMAT_PROPERTIES);
   if (ext) {
      if (!ext_in || ext_in->handleType == 0u ||
          ext_in->handleType == VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT) {
         ext->externalMemoryProperties = (VkExternalMemoryProperties){
            .externalMemoryFeatures = VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT,
            .compatibleHandleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
         };
      } else {
         ext->externalMemoryProperties = (VkExternalMemoryProperties){ 0 };
      }
   }
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
a510_GetPhysicalDeviceExternalBufferProperties(
   VkPhysicalDevice physicalDevice,
   const VkPhysicalDeviceExternalBufferInfo *pExternalBufferInfo,
   VkExternalBufferProperties *pExternalBufferProperties)
{
   (void)physicalDevice;
   VkExternalMemoryFeatureFlags features = 0u;
   VkExternalMemoryHandleTypeFlags compat = 0u;
   if (pExternalBufferInfo &&
       pExternalBufferInfo->handleType == VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT) {
      features = VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT;
      compat = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
   }
   pExternalBufferProperties->externalMemoryProperties = (VkExternalMemoryProperties){
      .externalMemoryFeatures = features,
      .exportFromImportedHandleTypes = 0u,
      .compatibleHandleTypes = compat,
   };
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_QueueWaitIdle(VkQueue _queue)
{
   VK_FROM_HANDLE(a510_queue, q, _queue);
   struct a510_device *dev = q->device;
   if (dev->last_submitted_fence)
      (void)a510_device_wait_fence(dev, dev->last_submitted_fence, 5000000000ull);
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_DeviceWaitIdle(VkDevice _device)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   if (dev->last_submitted_fence)
      (void)a510_device_wait_fence(dev, dev->last_submitted_fence, 5000000000ull);
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_CreatePipelineCache(VkDevice _device,
                         const VkPipelineCacheCreateInfo *pCreateInfo,
                         const VkAllocationCallbacks *pAllocator,
                         VkPipelineCache *pPipelineCache)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   (void)pCreateInfo;
   struct a510_pipeline_cache *pc =
      vk_object_zalloc(&dev->vk, pAllocator, sizeof(*pc), VK_OBJECT_TYPE_PIPELINE_CACHE);
   if (!pc)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   *pPipelineCache = a510_pipeline_cache_to_handle(pc);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
a510_DestroyPipelineCache(VkDevice _device, VkPipelineCache _cache, const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   VK_FROM_HANDLE(a510_pipeline_cache, pc, _cache);
   if (pc)
      vk_object_free(&dev->vk, pAllocator, pc);
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_GetPipelineCacheData(VkDevice _device, VkPipelineCache _cache, size_t *pDataSize, void *pData)
{
   (void)_device; (void)_cache; (void)pData;
   *pDataSize = 0u;
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_MergePipelineCaches(VkDevice _device, VkPipelineCache dst, uint32_t cnt, const VkPipelineCache *srcs)
{
   (void)_device; (void)dst; (void)cnt; (void)srcs;
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_CreateEvent(VkDevice _device, const VkEventCreateInfo *pCreateInfo,
                 const VkAllocationCallbacks *pAllocator, VkEvent *pEvent)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   (void)pCreateInfo;
   struct a510_event *ev =
      vk_object_zalloc(&dev->vk, pAllocator, sizeof(*ev), VK_OBJECT_TYPE_EVENT);
   if (!ev)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   *pEvent = a510_event_to_handle(ev);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
a510_DestroyEvent(VkDevice _device, VkEvent _ev, const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   VK_FROM_HANDLE(a510_event, ev, _ev);
   if (ev)
      vk_object_free(&dev->vk, pAllocator, ev);
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_GetEventStatus(VkDevice _device, VkEvent _ev)
{
   (void)_device;
   VK_FROM_HANDLE(a510_event, ev, _ev);
   return ev->signaled ? VK_EVENT_SET : VK_EVENT_RESET;
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_SetEvent(VkDevice _device, VkEvent _ev)
{
   (void)_device;
   VK_FROM_HANDLE(a510_event, ev, _ev);
   ev->signaled = true;
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_ResetEvent(VkDevice _device, VkEvent _ev)
{
   (void)_device;
   VK_FROM_HANDLE(a510_event, ev, _ev);
   ev->signaled = false;
   return VK_SUCCESS;
}

/* ---------- Logical Device ---------- */

VKAPI_ATTR VkResult VKAPI_CALL
a510_CreateDevice(VkPhysicalDevice physicalDevice,
                  const VkDeviceCreateInfo *pCreateInfo,
                  const VkAllocationCallbacks *pAllocator,
                  VkDevice *pDevice)
{
   VK_FROM_HANDLE(a510_physical_device, pdev, physicalDevice);

   struct a510_device *dev =
      vk_zalloc2(&pdev->instance->vk.alloc, pAllocator, sizeof(*dev), 8,
                 VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (!dev)
      return vk_error(pdev, VK_ERROR_OUT_OF_HOST_MEMORY);

   dev->pdev = pdev;
   simple_mtx_init(&dev->submit_mtx, mtx_plain);
   simple_mtx_init(&dev->shader_arena_mtx, mtx_plain);
   simple_mtx_init(&dev->pvtmem_mtx, mtx_plain);

   struct vk_device_dispatch_table dispatch_table;
   vk_device_dispatch_table_from_entrypoints(&dispatch_table, &a510_device_entrypoints, true);

   VkResult result = vk_device_init(&dev->vk, &pdev->vk, &dispatch_table, pCreateInfo, pAllocator);
   if (result != VK_SUCCESS) {
      simple_mtx_destroy(&dev->submit_mtx);
      vk_free2(&pdev->instance->vk.alloc, pAllocator, dev);
      return result;
   }

   dev->vk.command_buffer_ops = &a510_cmd_buffer_ops;

   /* Open Darwin IOKit connection to AGXAccelerator (KenzoGpuKmd). */
   int krc = a510_knl_darwin_open(&dev->darwin_conn, &dev->knl);
   if (krc != 0) {
      vk_device_finish(&dev->vk);
      simple_mtx_destroy(&dev->submit_mtx);
      vk_free2(&pdev->instance->vk.alloc, pAllocator, dev);
      return vk_errorf(pdev, VK_ERROR_INITIALIZATION_FAILED,
                       "a510_knl_darwin_open failed: %d", krc);
   }

   /* Create Mesa ir3 shader compiler targeting Adreno 510 (gen=5). */
   struct ir3_compiler_options copts = {
      .disable_cache = true,
      .bindless_fb_read_descriptor = -1,
      .bindless_fb_read_slot = -1,
   };
   dev->compiler = ir3_compiler_create(NULL, &pdev->dev_id, &pdev->dev_info, &copts);
   if (!dev->compiler) {
      a510_knl_close(&dev->knl);
      a510_knl_darwin_close(dev->darwin_conn);
      vk_device_finish(&dev->vk);
      simple_mtx_destroy(&dev->submit_mtx);
      vk_free2(&pdev->instance->vk.alloc, pAllocator, dev);
      return vk_error(pdev, VK_ERROR_INITIALIZATION_FAILED);
   }
   /* Workaround Mesa gen4/gen5 bug: ir3_nir_max_offset_shift() returns 2 for SSBOs
    * even on a5xx, folding `idx << 2` into offset_shift=2, while ir3_nir_lower_io_offsets()
    * copies src[2] unshifted into store_ssbo_ir3/load_ssbo_ir3 where ir3_a4xx.c expects
    * a BYTE offset for stgb/ldgb! Disabling max_offset_shift keeps true byte offsets. */
   dev->compiler->nir_options.max_offset_shift = NULL;

   /* Allocate 4 KiB scratch BO for CP_EVENT_WRITE timestamps (PC_CCU_FLUSH_*_TS). */
   if (a510_knl_bo_alloc(&dev->knl, 4096ull, 12u, false, &dev->event_bo) != 0) {
      ir3_compiler_destroy(dev->compiler);
      a510_knl_close(&dev->knl);
      a510_knl_darwin_close(dev->darwin_conn);
      vk_device_finish(&dev->vk);
      simple_mtx_destroy(&dev->shader_arena_mtx);
      simple_mtx_destroy(&dev->submit_mtx);
      vk_free2(&pdev->instance->vk.alloc, pAllocator, dev);
      return vk_error(pdev, VK_ERROR_OUT_OF_DEVICE_MEMORY);
   }

   /* Allocate & populate 4 KiB border color BO (6 standard Vulkan border colors x 0x80B,
    * matching Mesa fd5_emit.c struct bcolor_entry layout bit-for-bit). */
   if (a510_knl_bo_alloc(&dev->knl, 4096ull, 12u, false, &dev->border_color_bo) == 0 &&
       a510_knl_bo_cpu_map(&dev->knl, &dev->border_color_bo) == 0) {
      struct __attribute__((packed)) a510_bcolor_entry {
         uint32_t fp32[4];
         uint16_t ui16[4];
         int16_t  si16[4];
         uint16_t fp16[4];
         uint16_t rgb565;
         uint16_t rgb5a1;
         uint16_t rgba4;
         uint8_t  pad0[2];
         uint8_t  ui8[4];
         int8_t   si8[4];
         uint32_t rgb10a2;
         uint32_t z24;
         uint16_t srgb[4];
         uint8_t  pad1[56];
      };
      STATIC_ASSERT(sizeof(struct a510_bcolor_entry) == 0x80u);
      memset(dev->border_color_bo.cpu_ptr, 0, 4096u);
      struct a510_bcolor_entry *tbl = (struct a510_bcolor_entry *)dev->border_color_bo.cpu_ptr;
      /* 0: FLOAT_TRANSPARENT_BLACK, 1: INT_TRANSPARENT_BLACK -> all zeroes */
      const float presets[6][4] = {
         { 0.0f, 0.0f, 0.0f, 0.0f }, /* 0: FLOAT_TRANSPARENT_BLACK */
         { 0.0f, 0.0f, 0.0f, 0.0f }, /* 1: INT_TRANSPARENT_BLACK */
         { 0.0f, 0.0f, 0.0f, 1.0f }, /* 2: FLOAT_OPAQUE_BLACK */
         { 0.0f, 0.0f, 0.0f, 1.0f }, /* 3: INT_OPAQUE_BLACK */
         { 1.0f, 1.0f, 1.0f, 1.0f }, /* 4: FLOAT_OPAQUE_WHITE */
         { 1.0f, 1.0f, 1.0f, 1.0f }, /* 5: INT_OPAQUE_WHITE */
      };
      for (int idx = 0; idx < 6; ++idx) {
         struct a510_bcolor_entry *e = &tbl[idx];
         bool is_int = (idx == 1 || idx == 3 || idx == 5);
         for (int c = 0; c < 4; ++c) {
            float f = presets[idx][c];
            if (is_int) {
               uint32_t iv = (f > 0.5f) ? 1u : 0u;
               e->fp32[c] = iv;
               e->fp16[c] = (uint16_t)iv;
               e->ui16[c] = (uint16_t)iv;
               e->si16[c] = (int16_t)iv;
               e->ui8[c] = (uint8_t)iv;
               e->si8[c] = (int8_t)iv;
            } else {
               uint32_t bits = 0u;
               memcpy(&bits, &f, 4u);
               uint16_t h = _mesa_float_to_half(f);
               e->fp32[c] = bits;
               e->fp16[c] = h;
               e->srgb[c] = h;
               e->ui16[c] = (uint16_t)(f * 65535.0f + 0.5f);
               e->si16[c] = (int16_t)(f * 32767.0f + 0.5f);
               e->ui8[c] = (uint8_t)(f * 255.0f + 0.5f);
               e->si8[c] = (int8_t)(f * 127.0f + 0.5f);
            }
         }
         if (!is_int) {
            e->rgb565 = (presets[idx][0] > 0.5f ? 0x001fu : 0u) |
                        (presets[idx][1] > 0.5f ? 0x07e0u : 0u) |
                        (presets[idx][2] > 0.5f ? 0xf800u : 0u);
            e->rgb5a1 = (presets[idx][0] > 0.5f ? 0x001fu : 0u) |
                        (presets[idx][1] > 0.5f ? 0x03e0u : 0u) |
                        (presets[idx][2] > 0.5f ? 0x7c00u : 0u) |
                        (presets[idx][3] > 0.5f ? 0x8000u : 0u);
            e->rgba4 = (presets[idx][0] > 0.5f ? 0x000fu : 0u) |
                       (presets[idx][1] > 0.5f ? 0x00f0u : 0u) |
                       (presets[idx][2] > 0.5f ? 0x0f00u : 0u) |
                       (presets[idx][3] > 0.5f ? 0xf000u : 0u);
            e->rgb10a2 = (presets[idx][0] > 0.5f ? 0x000003ffu : 0u) |
                         (presets[idx][1] > 0.5f ? 0x000ffc00u : 0u) |
                         (presets[idx][2] > 0.5f ? 0x3ff00000u : 0u) |
                         (presets[idx][3] > 0.5f ? 0xc0000000u : 0u);
            e->z24 = (presets[idx][0] > 0.5f) ? 0x00ffffffu : 0u;
         }
      }
      __sync_synchronize();
   }

   /* Allocate 4 MiB shared shader binary arena (suballocates hundreds of QuartzCore
    * shaders inside 1 KMD BO, avoiding KMD per-client BO cap exhaustion). */
   if (a510_knl_bo_alloc(&dev->knl, A510_SHADER_ARENA_BYTES, 12u, false, &dev->shader_arena_bo) == 0) {
      if (a510_knl_bo_cpu_map(&dev->knl, &dev->shader_arena_bo) != 0) {
         (void)a510_knl_bo_free(&dev->knl, &dev->shader_arena_bo);
         memset(&dev->shader_arena_bo, 0, sizeof(dev->shader_arena_bo));
      }
   }
   dev->shader_arena_off = 0ull;

   struct a510_queue *q = vk_zalloc(&dev->vk.alloc, sizeof(*q), 8, VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (!q) {
      ir3_compiler_destroy(dev->compiler);
      a510_knl_close(&dev->knl);
      a510_knl_darwin_close(dev->darwin_conn);
      vk_device_finish(&dev->vk);
      simple_mtx_destroy(&dev->submit_mtx);
      vk_free2(&pdev->instance->vk.alloc, pAllocator, dev);
      return vk_error(pdev, VK_ERROR_OUT_OF_HOST_MEMORY);
   }
   q->device = dev;
   VkDeviceQueueCreateInfo qci = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = 0u,
      .queueCount = 1u,
   };
   if (pCreateInfo->queueCreateInfoCount > 0u)
      qci = pCreateInfo->pQueueCreateInfos[0];
   result = vk_queue_init(&q->vk, &dev->vk, &qci, 0u);
   if (result != VK_SUCCESS) {
      vk_free(&dev->vk.alloc, q);
      ir3_compiler_destroy(dev->compiler);
      a510_knl_close(&dev->knl);
      a510_knl_darwin_close(dev->darwin_conn);
      vk_device_finish(&dev->vk);
      simple_mtx_destroy(&dev->submit_mtx);
      vk_free2(&pdev->instance->vk.alloc, pAllocator, dev);
      return result;
   }
   q->vk.driver_submit = a510_queue_submit;
   dev->queue = q;

   *pDevice = a510_device_to_handle(dev);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
a510_DestroyDevice(VkDevice _device, const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   if (!dev)
      return;
   if (dev->last_submitted_fence)
      (void)a510_knl_wait_fence(&dev->knl, dev->last_submitted_fence, 2000000000ull);
   if (dev->queue) {
      vk_queue_finish(&dev->queue->vk);
      vk_free(&dev->vk.alloc, dev->queue);
   }
   if (dev->pvtmem_bo.handle)
      (void)a510_knl_bo_free(&dev->knl, &dev->pvtmem_bo);
   if (dev->shader_arena_bo.handle)
      (void)a510_knl_bo_free(&dev->knl, &dev->shader_arena_bo);
   if (dev->border_color_bo.handle)
      (void)a510_knl_bo_free(&dev->knl, &dev->border_color_bo);
   if (dev->event_bo.handle)
      (void)a510_knl_bo_free(&dev->knl, &dev->event_bo);
   if (dev->compiler)
      ir3_compiler_destroy(dev->compiler);
   a510_knl_close(&dev->knl);
   if (dev->darwin_conn)
      a510_knl_darwin_close(dev->darwin_conn);
   vk_device_finish(&dev->vk);
   simple_mtx_destroy(&dev->pvtmem_mtx);
   simple_mtx_destroy(&dev->shader_arena_mtx);
   simple_mtx_destroy(&dev->submit_mtx);
   vk_free2(&dev->pdev->instance->vk.alloc, pAllocator, dev);
}

bool
a510_ensure_pvtmem(struct a510_device *dev, uint32_t pvtmem_size,
                   uint64_t *out_iova, uint32_t *out_per_fiber,
                   uint32_t *out_per_sp)
{
   if (!dev || pvtmem_size == 0u)
      return false;

   uint32_t per_fiber = align(pvtmem_size, 512u);
   uint32_t fibers_per_sp = dev->pdev->dev_info.fibers_per_sp ? dev->pdev->dev_info.fibers_per_sp : (64u * 16u);
   uint32_t num_sp = dev->pdev->dev_info.num_sp_cores ? dev->pdev->dev_info.num_sp_cores : 2u;

   simple_mtx_lock(&dev->pvtmem_mtx);
   if (!dev->pvtmem_bo.handle || dev->pvtmem_per_fiber < per_fiber) {
      uint32_t per_sp = align(per_fiber * fibers_per_sp, 4096u);
      uint64_t total = (uint64_t)per_sp * (uint64_t)num_sp;
      A510KnlBo new_bo = { 0 };
      if (a510_knl_bo_alloc(&dev->knl, total, 12u, false, &new_bo) == 0) {
         if (dev->pvtmem_bo.handle) {
            if (dev->last_submitted_fence)
               (void)a510_knl_wait_fence(&dev->knl, dev->last_submitted_fence, 2000000000ull);
            (void)a510_knl_bo_free(&dev->knl, &dev->pvtmem_bo);
         }
         dev->pvtmem_bo = new_bo;
         dev->pvtmem_per_fiber = per_fiber;
         dev->pvtmem_per_sp = per_sp;
         if (!dev->pvtmem_reported) {
            dev->pvtmem_reported = true;
            char msg[64];
            snprintf(msg, sizeof(msg), "P A510 pvtmem=%uB total=%uKiB",
                     per_fiber, (uint32_t)(total >> 10));
            (void)a510_knl_report_text(&dev->knl, msg);
         }
      }
   }
   bool ok = (dev->pvtmem_bo.handle != 0u && dev->pvtmem_per_fiber >= per_fiber);
   if (ok) {
      if (out_iova) *out_iova = dev->pvtmem_bo.iova;
      if (out_per_fiber) *out_per_fiber = dev->pvtmem_per_fiber;
      if (out_per_sp) *out_per_sp = dev->pvtmem_per_sp;
   }
   simple_mtx_unlock(&dev->pvtmem_mtx);
   return ok;
}

uint64_t
a510_alloc_shader_binary(struct a510_device *dev, const void *bin,
                         uint32_t size, uint32_t min_pad_bytes,
                         A510KnlBo *fallback_bo)
{
   memset(fallback_bo, 0, sizeof(*fallback_bo));
   if (!bin || size == 0u)
      return 0ull;

   uint64_t req_sz = MAX2((uint64_t)size, (uint64_t)min_pad_bytes);
   uint64_t aligned_sz = align64(req_sz, 128ull);
   if (dev->shader_arena_bo.handle && dev->shader_arena_bo.cpu_ptr) {
      simple_mtx_lock(&dev->shader_arena_mtx);
      if (dev->shader_arena_off + aligned_sz <= A510_SHADER_ARENA_BYTES) {
         uint64_t off = dev->shader_arena_off;
         dev->shader_arena_off += aligned_sz;
         simple_mtx_unlock(&dev->shader_arena_mtx);
         uint8_t *dst = (uint8_t *)dev->shader_arena_bo.cpu_ptr + off;
         memcpy(dst, bin, size);
         if (aligned_sz > size)
            memset(dst + size, 0, (size_t)(aligned_sz - size));
         __sync_synchronize();
         return dev->shader_arena_bo.iova + off;
      }
      simple_mtx_unlock(&dev->shader_arena_mtx);
   }

   uint64_t bo_bytes = align64(req_sz, 4096ull);
   if (a510_knl_bo_alloc(&dev->knl, bo_bytes, 12u, false, fallback_bo) != 0 ||
       a510_knl_bo_cpu_map(&dev->knl, fallback_bo) != 0) {
      (void)a510_knl_bo_free(&dev->knl, fallback_bo);
      memset(fallback_bo, 0, sizeof(*fallback_bo));
      return 0ull;
   }
   memcpy(fallback_bo->cpu_ptr, bin, size);
   if (bo_bytes > size)
      memset((uint8_t *)fallback_bo->cpu_ptr + size, 0, (size_t)(bo_bytes - size));
   __sync_synchronize();
   return fallback_bo->iova;
}

/* ---------- Device Memory & Host Import ---------- */

VKAPI_ATTR VkResult VKAPI_CALL
a510_AllocateMemory(VkDevice _device,
                    const VkMemoryAllocateInfo *pAllocateInfo,
                    const VkAllocationCallbacks *pAllocator,
                    VkDeviceMemory *pMemory)
{
   VK_FROM_HANDLE(a510_device, dev, _device);

   struct a510_device_memory *mem =
      vk_object_zalloc(&dev->vk, pAllocator, sizeof(*mem), VK_OBJECT_TYPE_DEVICE_MEMORY);
   if (!mem)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);

   uint64_t size = align64(pAllocateInfo->allocationSize, 4096ull);
   if (size == 0u)
      size = 4096ull;

   const VkImportMemoryHostPointerInfoEXT *host_info =
      vk_find_struct_const(pAllocateInfo->pNext, IMPORT_MEMORY_HOST_POINTER_INFO_EXT);

   int rc;
   if (host_info && host_info->handleType) {
      if (host_info->handleType != VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT ||
          (((uintptr_t)host_info->pHostPointer | size) & 4095u) != 0u) {
         vk_object_free(&dev->vk, pAllocator, mem);
         return vk_error(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE);
      }
      rc = a510_knl_bo_import_host(&dev->knl, host_info->pHostPointer, size, &mem->bo);
      mem->imported = true;
      mem->mapped = host_info->pHostPointer;
   } else {
      rc = a510_knl_bo_alloc(&dev->knl, size, 12u, false, &mem->bo);
      if (rc != 0 && dev->last_submitted_fence != 0ull) {
         (void)a510_device_wait_fence(dev, dev->last_submitted_fence, 2000000000ull);
         rc = a510_knl_bo_alloc(&dev->knl, size, 12u, false, &mem->bo);
      }
      mem->imported = false;
   }

   if (rc != 0) {
      if (dev->oom_reports < 4u) {
         dev->oom_reports++;
         char msg[64];
         snprintf(msg, sizeof(msg), "P A510 oom sz=%uKiB imp=%u rc=0x%x",
                  (uint32_t)(size >> 10), mem->imported ? 1u : 0u, (unsigned)rc);
         (void)a510_knl_report_text(&dev->knl, msg);
      }
      vk_object_free(&dev->vk, pAllocator, mem);
      return vk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);
   }
   mem->size = size;
   *pMemory = a510_device_memory_to_handle(mem);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
a510_FreeMemory(VkDevice _device, VkDeviceMemory _mem, const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   VK_FROM_HANDLE(a510_device_memory, mem, _mem);
   if (!mem)
      return;
   if (dev->last_submitted_fence)
      (void)a510_device_wait_fence(dev, dev->last_submitted_fence, 2000000000ull);
   (void)a510_knl_bo_free(&dev->knl, &mem->bo);
   vk_object_free(&dev->vk, pAllocator, mem);
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_MapMemory(VkDevice _device,
               VkDeviceMemory _mem,
               VkDeviceSize offset,
               VkDeviceSize size,
               VkMemoryMapFlags flags,
               void **ppData)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   VK_FROM_HANDLE(a510_device_memory, mem, _mem);
   (void)size;
   (void)flags;

   if (!mem->mapped) {
      if (a510_knl_bo_cpu_map(&dev->knl, &mem->bo) != 0)
         return vk_error(dev, VK_ERROR_MEMORY_MAP_FAILED);
      mem->mapped = mem->bo.cpu_ptr;
   }
   *ppData = (uint8_t *)mem->mapped + offset;
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
a510_UnmapMemory(VkDevice _device, VkDeviceMemory _mem)
{
   (void)_device;
   (void)_mem;
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_FlushMappedMemoryRanges(VkDevice _device, uint32_t count, const VkMappedMemoryRange *ranges)
{
   (void)_device;
   (void)count;
   (void)ranges;
   __sync_synchronize();
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_InvalidateMappedMemoryRanges(VkDevice _device, uint32_t count, const VkMappedMemoryRange *ranges)
{
   (void)_device;
   (void)count;
   (void)ranges;
   __sync_synchronize();
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_GetMemoryHostPointerPropertiesEXT(VkDevice _device,
                                       VkExternalMemoryHandleTypeFlagBits handleType,
                                       const void *pHostPointer,
                                       VkMemoryHostPointerPropertiesEXT *pProps)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   if (handleType != VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT ||
       ((uintptr_t)pHostPointer & 4095u) != 0u)
      return vk_error(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE);
   pProps->memoryTypeBits = 1u;
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_GetMemoryFdKHR(VkDevice _device,
                    const VkMemoryGetFdInfoKHR *pGetFdInfo,
                    int *pFd)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   (void)pGetFdInfo;
   if (pFd) *pFd = -1;
   return vk_error(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE);
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_GetMemoryFdPropertiesKHR(VkDevice _device,
                              VkExternalMemoryHandleTypeFlagBits handleType,
                              int fd,
                              VkMemoryFdPropertiesKHR *pMemoryFdProperties)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   (void)handleType;
   (void)fd;
   if (pMemoryFdProperties) pMemoryFdProperties->memoryTypeBits = 0u;
   return vk_error(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE);
}

/* ---------- Buffer & QueryPool ---------- */

VKAPI_ATTR VkResult VKAPI_CALL
a510_CreateBuffer(VkDevice _device,
                  const VkBufferCreateInfo *pCreateInfo,
                  const VkAllocationCallbacks *pAllocator,
                  VkBuffer *pBuffer)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   struct a510_buffer *buf =
      vk_buffer_create(&dev->vk, pCreateInfo, pAllocator, sizeof(*buf));
   if (!buf)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   *pBuffer = a510_buffer_to_handle(buf);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
a510_DestroyBuffer(VkDevice _device, VkBuffer _buffer, const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   VK_FROM_HANDLE(a510_buffer, buf, _buffer);
   if (!buf)
      return;
   vk_buffer_destroy(&dev->vk, pAllocator, &buf->vk);
}

VKAPI_ATTR void VKAPI_CALL
a510_GetBufferMemoryRequirements2(VkDevice _device,
                                  const VkBufferMemoryRequirementsInfo2 *pInfo,
                                  VkMemoryRequirements2 *pMemoryRequirements)
{
   (void)_device;
   VK_FROM_HANDLE(a510_buffer, buf, pInfo->buffer);
   pMemoryRequirements->memoryRequirements = (VkMemoryRequirements){
      .size = align64(buf->vk.size ? buf->vk.size : 4096ull, 4096ull),
      .alignment = 4096ull,
      .memoryTypeBits = 1u,
   };
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_BindBufferMemory2(VkDevice _device,
                       uint32_t bindInfoCount,
                       const VkBindBufferMemoryInfo *pBindInfos)
{
   (void)_device;
   for (uint32_t i = 0u; i < bindInfoCount; ++i) {
      VK_FROM_HANDLE(a510_buffer, buf, pBindInfos[i].buffer);
      VK_FROM_HANDLE(a510_device_memory, mem, pBindInfos[i].memory);
      buf->mem = mem;
      buf->mem_offset = pBindInfos[i].memoryOffset;
      buf->iova = mem->bo.iova + buf->mem_offset;
      buf->vk.device_address = buf->iova;
   }
   return VK_SUCCESS;
}

VKAPI_ATTR VkDeviceAddress VKAPI_CALL
a510_GetBufferDeviceAddress(VkDevice _device, const VkBufferDeviceAddressInfo *pInfo)
{
   (void)_device;
   VK_FROM_HANDLE(a510_buffer, buf, pInfo->buffer);
   return buf->iova;
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_CreateBufferView(VkDevice _device,
                      const VkBufferViewCreateInfo *pCreateInfo,
                      const VkAllocationCallbacks *pAllocator,
                      VkBufferView *pView)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   VK_FROM_HANDLE(a510_buffer, buf, pCreateInfo->buffer);
   struct a510_buffer_view *bv =
      vk_object_zalloc(&dev->vk, pAllocator, sizeof(*bv), VK_OBJECT_TYPE_BUFFER_VIEW);
   if (!bv)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   bv->buffer = buf;
   bv->format = pCreateInfo->format;
   bv->offset = pCreateInfo->offset;
   bv->range = vk_buffer_range(&buf->vk, pCreateInfo->offset, pCreateInfo->range);
   *pView = a510_buffer_view_to_handle(bv);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
a510_DestroyBufferView(VkDevice _device, VkBufferView _view, const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   VK_FROM_HANDLE(a510_buffer_view, bv, _view);
   if (bv)
      vk_object_free(&dev->vk, pAllocator, bv);
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_CreateQueryPool(VkDevice _device,
                     const VkQueryPoolCreateInfo *pCreateInfo,
                     const VkAllocationCallbacks *pAllocator,
                     VkQueryPool *pQueryPool)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   struct a510_query_pool *qp =
      vk_object_zalloc(&dev->vk, pAllocator, sizeof(*qp), VK_OBJECT_TYPE_QUERY_POOL);
   if (!qp)
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   qp->type = pCreateInfo->queryType;
   qp->count = pCreateInfo->queryCount;
   qp->values = vk_zalloc2(&dev->vk.alloc, pAllocator,
                           sizeof(uint64_t) * (qp->count ? qp->count : 1u), 8,
                           VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (!qp->values) {
      vk_object_free(&dev->vk, pAllocator, qp);
      return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
   }
   *pQueryPool = a510_query_pool_to_handle(qp);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
a510_DestroyQueryPool(VkDevice _device, VkQueryPool _qp, const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(a510_device, dev, _device);
   VK_FROM_HANDLE(a510_query_pool, qp, _qp);
   if (!qp)
      return;
   vk_free2(&dev->vk.alloc, pAllocator, qp->values);
   vk_object_free(&dev->vk, pAllocator, qp);
}

VKAPI_ATTR void VKAPI_CALL
a510_ResetQueryPool(VkDevice _device, VkQueryPool _qp, uint32_t firstQuery, uint32_t queryCount)
{
   (void)_device;
   VK_FROM_HANDLE(a510_query_pool, qp, _qp);
   if (firstQuery + queryCount <= qp->count)
      memset(&qp->values[firstQuery], 0, queryCount * sizeof(uint64_t));
}

VKAPI_ATTR VkResult VKAPI_CALL
a510_GetQueryPoolResults(VkDevice _device,
                         VkQueryPool _qp,
                         uint32_t firstQuery,
                         uint32_t queryCount,
                         size_t dataSize,
                         void *pData,
                         VkDeviceSize stride,
                         VkQueryResultFlags flags)
{
   (void)_device;
   VK_FROM_HANDLE(a510_query_pool, qp, _qp);
   uint8_t *dst = (uint8_t *)pData;
   for (uint32_t i = 0u; i < queryCount; ++i) {
      uint64_t v = (firstQuery + i < qp->count) ? qp->values[firstQuery + i] : 0u;
      if (flags & VK_QUERY_RESULT_64_BIT) {
         if ((i + 1u) * stride <= dataSize)
            *(uint64_t *)(dst + i * stride) = v;
      } else {
         if ((i + 1u) * stride <= dataSize)
            *(uint32_t *)(dst + i * stride) = (uint32_t)v;
      }
   }
   return VK_SUCCESS;
}

/* ---------- ICD & Direct Loader Entrypoints ---------- */

PUBLIC VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vk_icdGetInstanceProcAddr(VkInstance _instance, const char *pName)
{
   VK_FROM_HANDLE(a510_instance, inst, _instance);
   return vk_instance_get_proc_addr(inst ? &inst->vk : NULL,
                                    &a510_instance_entrypoints, pName);
}

PUBLIC VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vkGetInstanceProcAddr(VkInstance _instance, const char *pName)
{
   return vk_icdGetInstanceProcAddr(_instance, pName);
}
