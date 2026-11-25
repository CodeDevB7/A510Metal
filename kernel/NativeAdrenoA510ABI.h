/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_A510_ABI_H
#define NATIVE_ADRENO_A510_ABI_H

/* A510Metal reuses UniXNU's GPU-agnostic NativeAdrenoABI v2 wire contract verbatim
 * (see unixnu-kenzo/UniXNU/drivers/Adreno740/NativeAdrenoABI.h) so that the Darwin
 * Vulkan KMD and NativeAdrenoMetal.bundle work with zero IOKit protocol changes.
 *
 * This header defines the A510-specific constants populated in NativeAdrenoAbiDeviceInfo
 * and NativeAdrenoAbiParams when answering NativeAdrenoMethodGetDeviceInfo / Query.
 */

#include <stdint.h>
#include "NativeAdrenoA510HwInit.h"

/* GPU virtual address aperture for A510 (64-bit addressing mode, 48-bit SMMUv2 stage-1 VA).
 * Keep below 0x0001_0000_0000_0000 (48-bit) and clear of GMEM (0x0010_0000..0x0013_ffff)
 * and UCHE_TRAP_BASE (0x0100_0000). */
#define A510_SMMU_INPUT_BITS         48u
#define A510_SMMU_OUTPUT_BITS        36u
#define A510_UCHE_TRAP_BASE_IOVA     0x0000000001000000ull
#define A510_CLIENT_VA_START         0x0000000010000000ull  /* 256 MiB */
#define A510_CLIENT_VA_SIZE          0x00000000f0000000ull  /* 3.75 GiB user aperture (fits 2 GiB RAM cleanly) */

/* Conservative max single BO size on a 2 GiB RAM Kenzo unit (256 MiB). */
#define A510_MAX_BO_BYTES            (256ull * 1024ull * 1024ull)

/* UBWC disabled during initial bring-up (linear/simple tiling first; UBWC 1.0 optional later). */
#define A510_UBWC_SWIZZLE_INITIAL    0u
#define A510_MACROTILE_MODE_4CH      0u
#define A510_UBWC_VERSION_DISABLED   0u

/* Expected NativeAdrenoAbiDeviceInfo field values for Adreno 510 (MSM8956 / Kenzo):
 *   chip_id          = A510_CHIP_ID_EXPECTED    (0x05010000)
 *   gmem_bytes       = A510_GMEM_BYTES          (0x00040000 = 256 KiB)
 *   gmem_base        = A510_GMEM_BASE           (0x00100000)
 *   uche_trap_base   = A510_UCHE_TRAP_BASE_IOVA (0x01000000)
 *   va_start         = A510_CLIENT_VA_START     (0x10000000)
 *   va_size          = A510_CLIENT_VA_SIZE      (0xf0000000)
 *   highest_bank_bit = A510_HIGHEST_BANK_BIT    (14)
 *   ubwc_swizzle     = A510_UBWC_SWIZZLE_INITIAL (0)
 *   macrotile_mode   = A510_MACROTILE_MODE_4CH  (0)
 *   ubwc_version     = A510_UBWC_VERSION_DISABLED (0)
 *   flags            = NativeAdrenoDeviceClientIova (1)
 */

#endif
