/* SPDX-License-Identifier: MIT */
#ifndef MSM8956_GPU_POWER_H
#define MSM8956_GPU_POWER_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MSM8956_PWR_OK = 0,
    MSM8956_PWR_ERR_INVALID_ARG = -1,
    MSM8956_PWR_ERR_VDD_GFX = -2,
    MSM8956_PWR_ERR_CX_GDSC_TIMEOUT = -3,
    MSM8956_PWR_ERR_GX_GDSC_TIMEOUT = -4,
    MSM8956_PWR_ERR_SMMU_CLK_TIMEOUT = -5,
    MSM8956_PWR_ERR_OXILI_CLK_TIMEOUT = -6,
    MSM8956_PWR_ERR_COUNTER_STUCK = -7,
} Msm8956GpuPowerStatus;

/* Hardware I/O abstraction: bound to IOMemoryMap in XNU kext or mock MMIO in host tests. */
typedef struct {
    void *ctx;
    uint32_t (*gcc_read32)(void *ctx, uint32_t offset);
    void (*gcc_write32)(void *ctx, uint32_t offset, uint32_t value);
    uint32_t (*gpu_read32)(void *ctx, uint32_t dword_offset);
    void (*gpu_write32)(void *ctx, uint32_t dword_offset, uint32_t value);
    void (*mem_acc_write32)(void *ctx, uint32_t value); /* optional: PA 0x01944130 */
    void (*udelay)(void *ctx, uint32_t usec);
    /* Optional board hook to enable PM8004 S5 (vdd_gfx) via SPMI.
     * Kept as an explicit callback until SPMI rail state at boot is observed on physical Kenzo. */
    int (*vdd_gfx_enable)(void *ctx, bool enable);
} Msm8956GpuPowerOps;

typedef struct {
    uint32_t rbbm_status;
    uint64_t alwayson_t0;
    uint64_t alwayson_t1;
    uint64_t alwayson_delta;
    uint32_t cx_gdscr;
    uint32_t gx_gdscr;
} Msm8956GpuProbeResult;

/* Bring up Oxili CX/GX GDSCs, SMMU APCS-voted clocks, and Oxili branch clocks in strict
 * Linux gcc-msm8976.c order (never touches GPU MMIO 0x01c00000 before AHB clock is unhalted). */
Msm8956GpuPowerStatus msm8956_gpu_power_on(const Msm8956GpuPowerOps *ops, uint32_t corner_mem_acc);

/* Read-only liveness probe: reads RBBM_STATUS and samples the 19.2 MHz RBBM_ALWAYSON_COUNTER
 * across a 1 ms delay to prove GPU clocks, GDSCs, and bus path are alive. */
Msm8956GpuPowerStatus msm8956_gpu_probe_liveness(const Msm8956GpuPowerOps *ops,
                                                 Msm8956GpuProbeResult *out);

/* Clean shutdown: gate Oxili branch clocks, then collapse GX and CX GDSCs. */
Msm8956GpuPowerStatus msm8956_gpu_power_off(const Msm8956GpuPowerOps *ops);

#ifdef __cplusplus
}
#endif

#endif
