# A510Metal — Native Apple Metal untuk Snapdragon 650 (Adreno 510) di UniXNU

**A510Metal** adalah proyek anakan dari `unixnu-kenzo` yang bertujuan menjalankan **Apple Metal** secara native pada GPU **Qualcomm Adreno 510** (Snapdragon 650 / MSM8956, Xiaomi Redmi Note 3 `kenzo`) di bawah lingkungan **UniXNU** (`iPadOS 17.7.11 / 21H461`).

## Arsitektur (Jalur A — Minimal A510 Vulkan ICD)

Karena Mesa Turnip hanya mendukung Adreno 6xx/7xx/8xx (`a6xx+`), proyek ini memisahkan tanggung jawab secara bersih sambil me-reuse ~95% lapisan Metal milik UniXNU:

```text
iPadOS 17.7.11 App / QuartzCore / CARenderServer
  └─> NativeAdrenoMetal.bundle (UniXNU AdrenoMetal ObjC++ frontend)
        └─> metal2vulkan (Apple AIR -> SPIR-V + Metal-on-Vulkan runtime)
              └─> libvulkan_a510.dylib (Mesa vk_runtime + spirv_to_nir + ir3 gen5 + A5xx PM4)
                    └─> IOKit NativeAdrenoABI v2
                          └─> Adreno510.kext (GCC Oxili + SMMUv2 + CP pm4/pfp + Single Ring)
                                └─> Adreno 510 HW (0x01c00000, IRQ 65, GMEM 256 KiB)
```

## Struktur Proyek

- [docs/msm8956-a510-hw.md](docs/msm8956-a510-hw.md) — Spesifikasi hardware terverifikasi dari DTB fisik Kenzo, Linux `gcc-msm8976.c`, dan `a5xx_gpu.c`.
- [docs/metal2vulkan-a510.md](docs/metal2vulkan-a510.md) — Matriks fitur & entry point Vulkan 1.2 `metal2vulkan` -> `libvulkan_a510.dylib`.
- [kernel/Msm8956GpuPlatformRegs.h](kernel/Msm8956GpuPlatformRegs.h) — Konstanta alamat fisik MMIO GPU, SMMUv2, GCC Oxili, dan SPMI PM8004 `vdd_gfx`.
- [kernel/NativeAdrenoA510HwInit.h](kernel/NativeAdrenoA510HwInit.h) — 66 register dword A510, 186 entri HWCG, dan 18 `CP_PROTECT` (auto-generated dari Mesa `a5xx.xml` & Linux `a5xx_gpu.c`).
- [kernel/NativeAdrenoA510PM4.h](kernel/NativeAdrenoA510PM4.h) — 15 opcode PM4 Type-4/Type-7 + odd-parity encoder & 2 event VGT (auto-generated dari Mesa `adreno_pm4.xml`).
- [kernel/NativeAdrenoABI_v2.h](kernel/NativeAdrenoABI_v2.h) & [kernel/NativeAdrenoA510ABI.h](kernel/NativeAdrenoA510ABI.h) — Kontrak wire `NativeAdrenoABI v2` (binary-exact mirror UniXNU) & konstanta profil A510.
- [kernel/Msm8956GpuPower.h](kernel/Msm8956GpuPower.h) / [kernel/Msm8956GpuPower.c](kernel/Msm8956GpuPower.c) — Sequencer power/clock GCC Oxili (CX/GX GDSC, SMMU APCS vote, 6 branch clock) + probe 19.2 MHz `RBBM_ALWAYSON_COUNTER`.
- [kernel/Msm8956GpuSmmu.h](kernel/Msm8956GpuSmmu.h) / [kernel/Msm8956GpuSmmu.c](kernel/Msm8956GpuSmmu.c) — Engine page table ARMv8 VMSAv8-64 4 KiB 4-level (48-bit VA) + SMMUv2 Context Bank (`TLBIVA` <= 512 halaman, `TLBIASID` > 512).
- [kernel/NativeAdrenoA510Core.h](kernel/NativeAdrenoA510Core.h) / [kernel/NativeAdrenoA510Core.c](kernel/NativeAdrenoA510Core.c) — `a510_hw_init()`, single ringbuffer (`num_rings = 1`), `CP_ME_INIT` (workaround A510 `0x00000001`), smoke test `CP_MEM_WRITE`, & multi-IB submit.
- [kernel/NativeAdrenoA510Dispatch.h](kernel/NativeAdrenoA510Dispatch.h) / [kernel/NativeAdrenoA510Dispatch.c](kernel/NativeAdrenoA510Dispatch.c) — Dispatcher 18 method `NativeAdrenoABI v2` (Query, DeviceInfo, BO Alloc/Import/Map/CpuMap/Free, Queue, Priority, Submit, Fence, Timestamp, Metadata).
- [vulkan-a510/a510_compute_regs.h](vulkan-a510/a510_compute_regs.h) — 22 register & 31 bitfield compute A5xx (auto-generated dari Mesa `a5xx.xml`).
- [vulkan-a510/a510_compute_pm4.h](vulkan-a510/a510_compute_pm4.h) / [vulkan-a510/a510_compute_pm4.c](vulkan-a510/a510_compute_pm4.c) — Emitter PM4 compute shader & dispatch (`CP_EXEC_CS` / `CP_EXEC_CS_INDIRECT`, 1:1 dari Mesa `fd5_compute.c`).
- [vulkan-a510/a510_knl.h](vulkan-a510/a510_knl.h) / [vulkan-a510/a510_knl.c](vulkan-a510/a510_knl.c) — Layer transport KMD userspace (`NativeAdrenoABI v2` + allocator IOVA 48-bit + zero-copy host import).
- [vulkan-a510/README.md](vulkan-a510/README.md) — Desain modul Mesa `libvulkan_a510.dylib` (Jalur A).
- [scripts/extract-kenzo-gpu-dtb.py](scripts/extract-kenzo-gpu-dtb.py), [scripts/derive-a510-hwinit.py](scripts/derive-a510-hwinit.py), [scripts/derive-a510-pm4.py](scripts/derive-a510-pm4.py), [scripts/derive-a510-compute-regs.py](scripts/derive-a510-compute-regs.py) — Generator & audit otomatis dari sumber ter-pin.
- [tests/check_phase0.py](tests/check_phase0.py), [tests/test_a510_kernel_host.c](tests/test_a510_kernel_host.c), & [tests/test_a510_end_to_end_host.c](tests/test_a510_end_to_end_host.c) — Suite verifikasi host lengkap (Clang `-Werror` + GCC ASan/UBSan).

## Status Fase & Hardware Gates

- [x] **Fase 0:** Audit hardware MSM8956/Kenzo, audit kontrak Vulkan `metal2vulkan`, generator register & PM4 A510, scaffolding repo.
- [x] **Fase 1–2 (Host-Verified Core + ABI v2):** `Msm8956GpuPower`, `Msm8956GpuSmmu`, `NativeAdrenoA510Core`, & `NativeAdrenoA510Dispatch` (18 method ABI v2) lulus Clang `-Werror` & GCC ASan/UBSan.
- [x] **Fase 3A Fondasi (Host-Verified):** `a510_compute_regs.h`, `a510_compute_pm4`, & `a510_knl` lulus test end-to-end (`userspace -> ABI v2 -> SMMUv2 -> A510 PM4 ring`) di Clang & GCC ASan/UBSan.
- [ ] **Hardware Gates (MENUNGGU `unixnu-kenzo` stabil di HP fisik Kenzo — sengaja TIDAK dikarang):**
  1. **Gate #1 (SPMI `vdd_gfx` / `pm8004_s5`):** Cek apakah `aboot` meninggalkan rail `vdd_gfx` menyala atau perlu voting SPMI PMIC Arbiter sebelum `oxili_gx_gdsc` ON, lalu verifikasi `RBBM_ALWAYSON_COUNTER` naik ~19.200 ticks/ms.
  2. **Gate #2 (SMMUv2 Global Space):** Cek apakah register global SMR/S2CR (`0x01f00000`) sudah dikonfigurasi TZ/HYP atau bisa ditulis dari EL1 untuk CB0 (`0x01f08000`, SID `0`) & CB2 (`0x01f0a000`, SID `1`).
  3. **Gate #3 (Secure Mode Exit & Firmware CP):** Verifikasi SHA-256 `a530_pm4.fw` + `a530_pfp.fw` dan uji apakah `RBBM_SECVID_TRUST_CNTL = 0` diizinkan dari EL1 (tanpa XPU fault) + jalankan `a510_ring_submit_smoke_write` (`0xA510CAFE`).
- [ ] **Fase 3:** `libvulkan_a510.dylib` (Mesa `vk_runtime` + `ir3 gen5` + A5xx PM4 emitter) -> lolos `nmb_selftest`.
- [ ] **Fase 4:** Integrasi `NativeAdrenoMetal.bundle` & `CARenderServer` pada `unixnu-kenzo`.
- [ ] **Fase 5:** Offline shader priming & tuning RAM 2 GiB + GMEM 256 KiB.

## Protokol Keselamatan Perangkat Keras

- Pengujian pada Xiaomi Redmi Note 3 (`kenzo`) **SELALU** menggunakan `fastboot boot <image>` (RAM-only). **Jangan pernah** menggunakan `fastboot flash` pada partisi sistem/boot permanen.
