# `vulkan-a510` — Minimal Adreno 510 Vulkan 1.2 ICD (`libvulkan_a510.dylib`)

Modul ini mengimplementasikan jalur userspace **Jalur A** di dalam pohon Mesa yang di-pin UniXNU (`commit 85fda3b36405bcaea8bffc64aa4f2651dc90770d`), dengan target cross-compile `arm64-apple-ios17.0` untuk dijalankan langsung oleh `NativeAdrenoMetal.bundle` (`metal2vulkan-runtime`).

## Mengapa di Dalam Pohon Mesa?

Di dalam Mesa commit `85fda3b36405`, seluruh infrastruktur berat sudah tersedia dan siap dipakai ulang:
1. `src/vulkan/runtime/` — Manajemen instance, physical device, device, command pool, `vk_sync_timeline`, `dynamic_rendering` emulation, dan dispatch table.
2. `src/compiler/spirv/` (`spirv_to_nir`) & `src/compiler/nir/` (`nir_lower_int64`, dll.).
3. `src/freedreno/ir3/` — **Compiler backend `ir3` sudah mendukung penuh `gen == 5` (Adreno 510)** termasuk 64-bit `ldg`/`stg`!
4. `src/freedreno/registers/adreno/a5xx.xml` — Definisi register & bitfield lengkap Adreno 5xx.
5. `src/gallium/drivers/freedreno/a5xx/` (`fd5`) — Referensi 1:1 yang sudah teruji untuk paket PM4 draw, compute, GMEM, blit, texture (`A5XX_TEX_CONST`), sampler, VFD, VPC, GRAS, SP, HLSQ, dan RB.

## Pembagian Modul yang Direncanakan (Fase 3)

| File | Tanggung Jawab | Referensi Utama |
| :--- | :--- | :--- |
| `a510_knl_darwin.cc` | Transport IOKit `NativeAdrenoABI v2` (BO alloc/import/map, submit, fence) | UniXNU `turnip-darwin-kmd.patch` (`tu_knl_darwin.cc`) |
| `a510_device.cc` | `VkInstance`, `VkPhysicalDevice` (Vulkan 1.2, A510 limits), `VkDevice`, `VkQueue`, `vkGetInstanceProcAddr` | `vk_runtime` + `docs/metal2vulkan-a510.md` |
| `a510_memory.cc` | `VkDeviceMemory`, `VK_EXT_external_memory_host`, IOVA allocator 48-bit, `VkBuffer` (BDA) | `NativeAdrenoA510ABI.h` |
| `a510_shader.cc` | `spirv_to_nir` -> NIR lowering (`int64`, UBO/SSBO/BDA) -> `ir3_compile_shader_nir(gen=5)` + disk cache | Mesa `src/freedreno/ir3/` & `fd5_program.cc` |
| `a510_cmd_compute.cc` | `CP_TYPE4`/`CP_TYPE7` CS emitter: `HLSQ_CS_*`, `SP_CS_*`, `CP_EXEC_CS`, `vkCmdFillBuffer`, `vkCmdCopyBuffer` | Mesa `fd5_compute.cc` |
| `a510_cmd_graphics.cc` | Sysmem render pass, VFD/VPC/GRAS/RB/TPL1 state emission, `vkCmdDraw*`, `vkCmdBlitImage` | Mesa `fd5_draw.cc`, `fd5_emit.cc`, `fd5_blitter.cc` |
| `a510_gmem.cc` | Optimasi tile rendering GMEM 256 KiB (Tahap 3C / Fase 5) | Mesa `fd5_gmem.cc` |
