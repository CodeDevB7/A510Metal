# Matriks Kompatibilitas `metal2vulkan` -> `libvulkan_a510.dylib` (Jalur A)

> Dokumen audit Fase 0 — seluruh persyaratan Vulkan di bawah ini diverifikasi langsung dari kode `steelbrain/metal2vulkan` pada commit yang di-pin UniXNU (`963f0e64f103d2e682cd0cc454a8fe50f52c8cbb`: `device/derive.rs`, `device/description.rs`, `device/policy.rs`, `metal2vulkan-runtime/src/enables.rs`) serta [NativeTurnipSmoke.h](file:///c:/Users/Jason/Documents/unixnu-kenzo/UniXNU/drivers/AdrenoMetal/NativeTurnipSmoke.h) dan [turnip-darwin-kmd.patch](file:///c:/Users/Jason/Documents/unixnu-kenzo/UniXNU/patches/mesa/turnip-darwin-kmd.patch).

---

## 1. Temuan Utama Audit `metal2vulkan` (Kabar Sangat Baik untuk A510!)

1. **Lantai API Vulkan minimum adalah `Vulkan 1.2` (`ApiVersion::V1_2`)**, bukan 1.3 (`device/derive.rs:94`).
2. **Hampir semua fitur modern bersifat adaptif (punya fallback otomatis di `metal2vulkan`):**
   - `BufferDeviceAddress` + `ShaderInt64` memiliki dua mode: `BufferAccess::Addressed` (jika tersedia) dan **`BufferAccess::Floor` (fallback descriptor SSBO/UBO standar)** (`device/derive.rs:179-183`).
   - **Bonus:** Adreno 510 (`a5xx`) **mampu mendukung `BufferAccess::Addressed` secara penuh** karena HW A510 memakai 64-bit GPU VA (`ADDR_MODE_CNTL = 1`), `ir3 gen5` mendukung `ldg`/`stg` 64-bit global load/store, dan Mesa `nir_lower_int64` menurunkan operasi `int64` ke ALU 32-bit!
   - `shaderFloat16`, `shaderInt8`, `shaderInt16`, `8/16-bit storage`, `VK_EXT_device_generated_commands`, dan `dynamic_rendering` semuanya opsional / adaptif.
3. **Persyaratan Wajib dari `metal2vulkan-runtime` (`enables.rs:4-8`):**
   - `VkPhysicalDeviceProperties::apiVersion >= VK_API_VERSION_1_2`
   - `timelineSemaphore = VK_TRUE` (emulasi penuh tersedia di Mesa `src/vulkan/runtime/vk_sync_timeline.c`)
   - `hostQueryReset = VK_TRUE` (trivial di CPU/host query pool)
   - `VK_EXT_external_memory_host` (untuk zero-copy `IOSurface` di iPadOS -> langsung dipetakan ke `NativeAdrenoMethodBoImport` di Darwin KMD!)

---

## 2. Matriks Fitur Vulkan vs Implementasi di `libvulkan_a510.dylib`

| Fitur / Ekstensi Vulkan | Status di `metal2vulkan` | Strategi di `libvulkan_a510.dylib` (Mesa `vk_runtime` + `ir3 gen5` + `fd5`) | Tahap |
| :--- | :--- | :--- | :--- |
| **Vulkan 1.2 Core API** | **Wajib** | Disediakan oleh kerangka `src/vulkan/runtime/` Mesa | 3A |
| **`timelineSemaphore`** | **Wajib** (`runtime`) | Otomatis via `vk_sync_timeline` milik Mesa `vk_runtime` | 3A |
| **`hostQueryReset`** | **Wajib** (`runtime`) | Implementasi langsung di `a510_query` (reset slot CPU) | 3A |
| **`VK_EXT_external_memory_host`** | **Wajib** (`IOSurface` iPadOS) | Darwin KMD `NativeAdrenoMethodBoImport` (4 KiB page align, persis `tu_knl_darwin.cc`) | 3A |
| **`bufferDeviceAddress` + `shaderInt64`** | Sangat direkomendasikan (`Profile A`) | Native 64-bit IOVA (`NativeAdrenoDeviceClientIova`) + `ir3` `ldg`/`stg` + `nir_lower_int64` (Tahap 3A bisa mulai dengan `Floor` dulu untuk smoke test) | 3A / 3B |
| **`scalarBlockLayout` & `uniformBufferStandardLayout`** | Opsional (mengurangi padding Metal) | Didukung penuh oleh `nir` + `ir3` | 3A |
| **`independentBlend`** | Dibutuhkan `QuartzCore` MRT | Didukung HW A510 (`RB_MRT_BLEND_CONTROL[0..7]` di `fd5`) | 3B |
| **`fragmentStoresAndAtomics` / `vertexPipelineStoresAndAtomics`** | Opsional / Metal compute-in-render | Didukung HW A510 (SSBO / `stg` di SP `gen5`) | 3B |
| **`shaderFloat16` / `16-bit storage`** | Opsional (`HalfChainPolicy` menurunkan ke `f32`) | Mulai dengan `false` (biarkan `metal2vulkan` lower ke `f32`), aktifkan nanti jika `ir3 gen5` half-ALU teruji stabil | 3C |
| **`VK_KHR_dynamic_rendering`** | Opsional (fallback ke `VkRenderPass`) | Dapat diaktifkan gratis lewat Mesa `vk_common_CmdBeginRendering` atau pakai `VkRenderPass` standar | 3B |
| **MSAA (>1 sample)** | Dikontrol `NATIVE_METAL_SINGLE_SAMPLE=1` | Mulai dengan `1x` sample (`VK_SAMPLE_COUNT_1_BIT`) sesuai default UniXNU | 3B |
| **UBWC Compression** | Dikontrol `CAEnableIOSurfaceCompression=false` | Mulai linear/uncompressed (`ubwc_version = 0`) untuk kebenaran piksel 100% | 3B |

---

## 3. Daftar Minimal Entry Point Vulkan untuk Tahap 3A & 3B

Mengikuti kontrak langsung dari [NativeTurnipSmoke.h](file:///c:/Users/Jason/Documents/unixnu-kenzo/UniXNU/drivers/AdrenoMetal/NativeTurnipSmoke.h) dan [NativeMetalBridge.rs](file:///c:/Users/Jason/Documents/unixnu-kenzo/UniXNU/drivers/AdrenoMetal/bridge/NativeMetalBridge.rs):

### Ekspor Loader Darwin (tanpa Khronos Loader di iPadOS)
- `vk_icdGetInstanceProcAddr` dan `vkGetInstanceProcAddr` (persis seperti patch `turnip-darwin-kmd.patch`)

### Tahap 3A — Core + Memory + Compute + Transfer (Target: `nmb_selftest` Compute PASS)
- Instance/Device/Queue: `vkCreateInstance`, `vkEnumeratePhysicalDevices`, `vkGetPhysicalDeviceProperties2`, `vkGetPhysicalDeviceFeatures2`, `vkGetPhysicalDeviceMemoryProperties2`, `vkGetPhysicalDeviceQueueFamilyProperties2`, `vkGetPhysicalDeviceFormatProperties2`, `vkCreateDevice`, `vkGetDeviceQueue`, `vkDeviceWaitIdle`
- Memory & BO: `vkAllocateMemory` (termasuk `VkImportMemoryHostPointerInfoEXT`), `vkFreeMemory`, `vkMapMemory`, `vkUnmapMemory`, `vkFlushMappedMemoryRanges`, `vkInvalidateMappedMemoryRanges`, `vkGetMemoryHostPointerPropertiesEXT`
- Buffer: `vkCreateBuffer`, `vkDestroyBuffer`, `vkGetBufferMemoryRequirements2`, `vkBindBufferMemory2`, `vkGetBufferDeviceAddress`
- Pipeline & Descriptor: `vkCreateShaderModule`, `vkCreateDescriptorSetLayout`, `vkCreatePipelineLayout`, `vkCreateDescriptorPool`, `vkAllocateDescriptorSets`, `vkUpdateDescriptorSets`, `vkCreateComputePipelines`, `vkCreatePipelineCache`
- Command & Sync: `vkCreateCommandPool`, `vkAllocateCommandBuffers`, `vkBeginCommandBuffer`, `vkEndCommandBuffer`, `vkCmdBindPipeline`, `vkCmdBindDescriptorSets`, `vkCmdPushConstants`, `vkCmdDispatch`, `vkCmdFillBuffer`, `vkCmdCopyBuffer`, `vkCmdPipelineBarrier`, `vkCreateFence`, `vkWaitForFences`, `vkCreateSemaphore` (binary + timeline), `vkQueueSubmit`

### Tahap 3B — Graphics Sysmem + Image + Blit (Target: `nmb_selftest` Quad + `IOSurface` PASS)
- Image & Sampler: `vkCreateImage`, `vkDestroyImage`, `vkGetImageMemoryRequirements2`, `vkBindImageMemory2`, `vkCreateImageView`, `vkCreateSampler`
- Render Pass & Graphics Pipeline: `vkCreateRenderPass`, `vkCreateFramebuffer`, `vkCreateGraphicsPipelines` (VFD, VPC, GRAS, SP, HLSQ, RB dari referensi `src/gallium/drivers/freedreno/a5xx/` Mesa)
- Draw & Blit Commands: `vkCmdBeginRenderPass`, `vkCmdEndRenderPass`, `vkCmdBindVertexBuffers`, `vkCmdBindIndexBuffer`, `vkCmdSetViewport`, `vkCmdSetScissor`, `vkCmdDraw`, `vkCmdDrawIndexed`, `vkCmdCopyBufferToImage`, `vkCmdCopyImageToBuffer`, `vkCmdCopyImage`, `vkCmdBlitImage`

---

## 4. Rantai Kompilasi Shader (Reuse 100% Infrastruktur Mesa + UniXNU)

```text
Apple .metallib (AIR bitcode)
  └─> metal2vulkan (Rust, commit 963f0e64)
        └─> Vulkan SPIR-V (target-env vulkan1.2)
              └─> Mesa spirv_to_nir (pinned commit 85fda3b3)
                    └─> NIR lowering (nir_lower_int64, UBO/SSBO/BDA, A5xx I/O)
                          └─> Mesa ir3_compile_shader_nir(compiler[gen=5])
                                └─> Native Adreno 510 (a5xx) ISA binary
                                      └─> PM4 CP_LOAD_STATE / HLSQ_SP_*_INSTR
```

> [!NOTE]
> Karena RAM Kenzo hanya **2 GiB**, seluruh cache hasil kompilasi di atas (`m2v` + `ir3` disk cache) akan dipre-compile secara offline di host macOS/CI menggunakan infrastruktur `make-m2vpack.py` milik UniXNU pada Fase 5.
