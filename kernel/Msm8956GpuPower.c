/* SPDX-License-Identifier: MIT */
#include "Msm8956GpuPower.h"
#include "Msm8956GpuPlatformRegs.h"
#include "NativeAdrenoA510HwInit.h"

#define POLL_MAX_ITERS 500u
#define POLL_STEP_US   10u

static bool enable_gdsc(const Msm8956GpuPowerOps *ops, uint32_t gdscr_off) {
    uint32_t val = ops->gcc_read32(ops->ctx, gdscr_off);
    val &= ~GDSCR_SW_COLLAPSE_BIT;
    ops->gcc_write32(ops->ctx, gdscr_off, val);

    for (uint32_t i = 0; i < POLL_MAX_ITERS; ++i) {
        if ((ops->gcc_read32(ops->ctx, gdscr_off) & GDSCR_PWR_ON_BIT) != 0u) {
            return true;
        }
        ops->udelay(ops->ctx, POLL_STEP_US);
    }
    return false;
}

static void disable_gdsc(const Msm8956GpuPowerOps *ops, uint32_t gdscr_off) {
    uint32_t val = ops->gcc_read32(ops->ctx, gdscr_off);
    val |= GDSCR_SW_COLLAPSE_BIT;
    ops->gcc_write32(ops->ctx, gdscr_off, val);
}

static bool enable_cbcr(const Msm8956GpuPowerOps *ops, uint32_t cbcr_off) {
    uint32_t val = ops->gcc_read32(ops->ctx, cbcr_off);
    val |= CBCR_CLK_ENABLE_BIT;
    ops->gcc_write32(ops->ctx, cbcr_off, val);

    for (uint32_t i = 0; i < POLL_MAX_ITERS; ++i) {
        if ((ops->gcc_read32(ops->ctx, cbcr_off) & CBCR_CLK_OFF_BIT) == 0u) {
            return true;
        }
        ops->udelay(ops->ctx, POLL_STEP_US);
    }
    return false;
}

static void disable_cbcr(const Msm8956GpuPowerOps *ops, uint32_t cbcr_off) {
    uint32_t val = ops->gcc_read32(ops->ctx, cbcr_off);
    val &= ~CBCR_CLK_ENABLE_BIT;
    ops->gcc_write32(ops->ctx, cbcr_off, val);
}

static bool poll_cbcr_unhalted(const Msm8956GpuPowerOps *ops, uint32_t halt_reg) {
    for (uint32_t i = 0; i < POLL_MAX_ITERS; ++i) {
        if ((ops->gcc_read32(ops->ctx, halt_reg) & CBCR_CLK_OFF_BIT) == 0u) {
            return true;
        }
        ops->udelay(ops->ctx, POLL_STEP_US);
    }
    return false;
}

static uint64_t read_alwayson_64(const Msm8956GpuPowerOps *ops) {
    /* Latch-safe 64-bit counter read: retry if HI rolls over across LO read. */
    for (uint32_t attempt = 0; attempt < 4u; ++attempt) {
        uint32_t hi0 = ops->gpu_read32(ops->ctx, A510_RBBM_ALWAYSON_COUNTER_HI);
        uint32_t lo = ops->gpu_read32(ops->ctx, A510_RBBM_ALWAYSON_COUNTER_LO);
        uint32_t hi1 = ops->gpu_read32(ops->ctx, A510_RBBM_ALWAYSON_COUNTER_HI);
        if (hi0 == hi1) {
            return ((uint64_t)hi0 << 32) | (uint64_t)lo;
        }
    }
    uint32_t hi = ops->gpu_read32(ops->ctx, A510_RBBM_ALWAYSON_COUNTER_HI);
    uint32_t lo = ops->gpu_read32(ops->ctx, A510_RBBM_ALWAYSON_COUNTER_LO);
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

Msm8956GpuPowerStatus msm8956_gpu_power_on(const Msm8956GpuPowerOps *ops, uint32_t corner_mem_acc) {
    if (!ops || !ops->gcc_read32 || !ops->gcc_write32 || !ops->udelay) {
        return MSM8956_PWR_ERR_INVALID_ARG;
    }

    /* 1. Optional board rail hook (PM8004 S5 vdd_gfx via SPMI) */
    if (ops->vdd_gfx_enable) {
        if (ops->vdd_gfx_enable(ops->ctx, true) != 0) {
            return MSM8956_PWR_ERR_VDD_GFX;
        }
    }

    /* 2. Memory accelerator corner selection (0 for corners 1..3, 1 for corners 4..9) */
    if (ops->mem_acc_write32) {
        ops->mem_acc_write32(ops->ctx, corner_mem_acc & 0x3u);
    }

    /* 3. Enable Oxili CX GDSC first, then GX GDSC (deassert CLAMP_IO) */
    if (!enable_gdsc(ops, GCC_OXILI_CX_GDSCR)) {
        return MSM8956_PWR_ERR_CX_GDSC_TIMEOUT;
    }
    if (!enable_gdsc(ops, GCC_OXILI_GX_GDSCR)) {
        return MSM8956_PWR_ERR_GX_GDSC_TIMEOUT;
    }
    /* Clear GX CLAMP_IO bit (matching Linux gdsc CLAMP_IO handling) */
    uint32_t clamp = ops->gcc_read32(ops->ctx, GCC_OXILI_GX_CLAMP_IO_CTRL);
    clamp &= ~1u;
    ops->gcc_write32(ops->ctx, GCC_OXILI_GX_CLAMP_IO_CTRL, clamp);

    /* 4. Vote SMMU GFX clocks via APCS clock branch enable register (0x4500c) */
    const uint32_t smmu_votes =
        GCC_GFX_TCU_VOTE_BIT | GCC_GFX_TBU_VOTE_BIT | GCC_GTCU_AHB_VOTE_BIT | GCC_GFX_1_TBU_VOTE_BIT;
    uint32_t apcs = ops->gcc_read32(ops->ctx, GCC_APCS_CLK_BRANCH_ENA_VOTE);
    ops->gcc_write32(ops->ctx, GCC_APCS_CLK_BRANCH_ENA_VOTE, apcs | smmu_votes);

    const uint32_t smmu_halts[] = {
        GCC_GFX_TCU_CBCR,
        GCC_GFX_TBU_CBCR,
        GCC_GTCU_AHB_CBCR,
        GCC_GFX_1_TBU_CBCR,
    };
    for (uint32_t i = 0; i < (sizeof(smmu_halts) / sizeof(smmu_halts[0])); ++i) {
        if (!poll_cbcr_unhalted(ops, smmu_halts[i])) {
            return MSM8956_PWR_ERR_SMMU_CLK_TIMEOUT;
        }
    }

    /* 5. Enable Oxili branch clocks (AHB interface clock FIRST before any GPU MMIO) */
    const uint32_t oxili_clks[] = {
        GCC_OXILI_AHB_CBCR,
        GCC_OXILI_GFX3D_CBCR,
        GCC_OXILI_GMEM_CBCR,
        GCC_OXILI_TIMER_CBCR,
        GCC_OXILI_AON_CBCR,
        GCC_BIMC_GFX_CBCR,
    };
    for (uint32_t i = 0; i < (sizeof(oxili_clks) / sizeof(oxili_clks[0])); ++i) {
        if (!enable_cbcr(ops, oxili_clks[i])) {
            return MSM8956_PWR_ERR_OXILI_CLK_TIMEOUT;
        }
    }

    return MSM8956_PWR_OK;
}

Msm8956GpuPowerStatus msm8956_gpu_probe_liveness(const Msm8956GpuPowerOps *ops,
                                                 Msm8956GpuProbeResult *out) {
    if (!ops || !ops->gcc_read32 || !ops->gpu_read32 || !ops->udelay || !out) {
        return MSM8956_PWR_ERR_INVALID_ARG;
    }

    out->cx_gdscr = ops->gcc_read32(ops->ctx, GCC_OXILI_CX_GDSCR);
    out->gx_gdscr = ops->gcc_read32(ops->ctx, GCC_OXILI_GX_GDSCR);
    out->rbbm_status = ops->gpu_read32(ops->ctx, A510_RBBM_STATUS);
    out->alwayson_t0 = read_alwayson_64(ops);
    ops->udelay(ops->ctx, 1000u); /* 1 ms (~19,200 ticks at 19.2 MHz XO) */
    out->alwayson_t1 = read_alwayson_64(ops);
    out->alwayson_delta = out->alwayson_t1 - out->alwayson_t0;

    if (out->alwayson_delta == 0u) {
        return MSM8956_PWR_ERR_COUNTER_STUCK;
    }
    return MSM8956_PWR_OK;
}

Msm8956GpuPowerStatus msm8956_gpu_power_off(const Msm8956GpuPowerOps *ops) {
    if (!ops || !ops->gcc_read32 || !ops->gcc_write32) {
        return MSM8956_PWR_ERR_INVALID_ARG;
    }

    const uint32_t oxili_clks[] = {
        GCC_BIMC_GFX_CBCR,
        GCC_OXILI_AON_CBCR,
        GCC_OXILI_TIMER_CBCR,
        GCC_OXILI_GMEM_CBCR,
        GCC_OXILI_GFX3D_CBCR,
        GCC_OXILI_AHB_CBCR,
    };
    for (uint32_t i = 0; i < (sizeof(oxili_clks) / sizeof(oxili_clks[0])); ++i) {
        disable_cbcr(ops, oxili_clks[i]);
    }

    uint32_t clamp = ops->gcc_read32(ops->ctx, GCC_OXILI_GX_CLAMP_IO_CTRL);
    ops->gcc_write32(ops->ctx, GCC_OXILI_GX_CLAMP_IO_CTRL, clamp | 1u);
    disable_gdsc(ops, GCC_OXILI_GX_GDSCR);
    disable_gdsc(ops, GCC_OXILI_CX_GDSCR);

    if (ops->vdd_gfx_enable) {
        ops->vdd_gfx_enable(ops->ctx, false);
    }
    return MSM8956_PWR_OK;
}
