/* SPDX-License-Identifier: MIT */
/* Host mock-MMIO, SMMUv2 page-table walker, and PM4 parity verification suite for A510Metal.
 * Compiled with -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined. */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../kernel/Msm8956GpuPlatformRegs.h"
#include "../kernel/Msm8956GpuPower.h"
#include "../kernel/Msm8956GpuSmmu.h"
#include "../kernel/NativeAdrenoA510ABI.h"
#include "../kernel/NativeAdrenoA510Core.h"
#include "../kernel/NativeAdrenoA510HwInit.h"
#include "../kernel/NativeAdrenoA510PM4.h"

/* =========================================================================
 * 1. Mock GCC + RBBM Hardware for Msm8956GpuPower tests
 * ========================================================================= */
typedef struct {
    uint32_t gcc_regs[0x80000 / 4];
    uint32_t mem_acc_val;
    bool vdd_gfx_on;
    bool fail_gx_gdsc;
    bool freeze_counter;
    uint64_t alwayson_ticks;
    bool ahb_enabled_at_first_gpu_read;
    bool saw_gpu_read;
} MockPowerHw;

static uint32_t mock_gcc_r32(void *ctx, uint32_t off) {
    MockPowerHw *hw = (MockPowerHw *)ctx;
    assert(off < sizeof(hw->gcc_regs) && (off & 3u) == 0u);
    return hw->gcc_regs[off / 4u];
}

static void mock_gcc_w32(void *ctx, uint32_t off, uint32_t val) {
    MockPowerHw *hw = (MockPowerHw *)ctx;
    assert(off < sizeof(hw->gcc_regs) && (off & 3u) == 0u);
    hw->gcc_regs[off / 4u] = val;

    if (off == GCC_OXILI_CX_GDSCR) {
        if ((val & GDSCR_SW_COLLAPSE_BIT) == 0u) hw->gcc_regs[off / 4u] |= GDSCR_PWR_ON_BIT;
        else hw->gcc_regs[off / 4u] &= ~GDSCR_PWR_ON_BIT;
    } else if (off == GCC_OXILI_GX_GDSCR) {
        if ((val & GDSCR_SW_COLLAPSE_BIT) == 0u && !hw->fail_gx_gdsc) hw->gcc_regs[off / 4u] |= GDSCR_PWR_ON_BIT;
        else hw->gcc_regs[off / 4u] &= ~GDSCR_PWR_ON_BIT;
    } else if (off == GCC_APCS_CLK_BRANCH_ENA_VOTE) {
        if (val & GCC_GFX_TCU_VOTE_BIT) hw->gcc_regs[GCC_GFX_TCU_CBCR / 4u] &= ~CBCR_CLK_OFF_BIT;
        if (val & GCC_GFX_TBU_VOTE_BIT) hw->gcc_regs[GCC_GFX_TBU_CBCR / 4u] &= ~CBCR_CLK_OFF_BIT;
        if (val & GCC_GTCU_AHB_VOTE_BIT) hw->gcc_regs[GCC_GTCU_AHB_CBCR / 4u] &= ~CBCR_CLK_OFF_BIT;
        if (val & GCC_GFX_1_TBU_VOTE_BIT) hw->gcc_regs[GCC_GFX_1_TBU_CBCR / 4u] &= ~CBCR_CLK_OFF_BIT;
    } else if (off == GCC_OXILI_AHB_CBCR || off == GCC_OXILI_GFX3D_CBCR || off == GCC_OXILI_GMEM_CBCR ||
               off == GCC_OXILI_TIMER_CBCR || off == GCC_OXILI_AON_CBCR || off == GCC_BIMC_GFX_CBCR) {
        if (val & CBCR_CLK_ENABLE_BIT) hw->gcc_regs[off / 4u] &= ~CBCR_CLK_OFF_BIT;
        else hw->gcc_regs[off / 4u] |= CBCR_CLK_OFF_BIT;
    }
}

static uint32_t mock_pwr_gpu_r32(void *ctx, uint32_t reg) {
    MockPowerHw *hw = (MockPowerHw *)ctx;
    bool cx_on = (hw->gcc_regs[GCC_OXILI_CX_GDSCR / 4u] & GDSCR_PWR_ON_BIT) != 0u;
    bool gx_on = (hw->gcc_regs[GCC_OXILI_GX_GDSCR / 4u] & GDSCR_PWR_ON_BIT) != 0u;
    bool ahb_on = (hw->gcc_regs[GCC_OXILI_AHB_CBCR / 4u] & CBCR_CLK_OFF_BIT) == 0u;
    /* Strict bus-hang invariant: GPU MMIO must NEVER be touched before CX+GX+AHB are ON! */
    assert(cx_on && gx_on && ahb_on);
    if (!hw->saw_gpu_read) {
        hw->saw_gpu_read = true;
        hw->ahb_enabled_at_first_gpu_read = true;
    }
    if (reg == A510_RBBM_STATUS) return 0x00000010u;
    if (reg == A510_RBBM_ALWAYSON_COUNTER_LO) return (uint32_t)(hw->alwayson_ticks & 0xffffffffu);
    if (reg == A510_RBBM_ALWAYSON_COUNTER_HI) return (uint32_t)(hw->alwayson_ticks >> 32);
    return 0u;
}

static void mock_pwr_mem_acc(void *ctx, uint32_t v) { ((MockPowerHw *)ctx)->mem_acc_val = v; }
static int mock_pwr_vdd(void *ctx, bool en) { ((MockPowerHw *)ctx)->vdd_gfx_on = en; return 0; }
static void mock_pwr_udelay(void *ctx, uint32_t us) {
    MockPowerHw *hw = (MockPowerHw *)ctx;
    if (!hw->freeze_counter) hw->alwayson_ticks += (uint64_t)us * 19u + (uint64_t)(us / 5u); /* ~19.2 MHz */
}

static void test_gpu_power(void) {
    MockPowerHw *hw = (MockPowerHw *)calloc(1, sizeof(MockPowerHw));
    assert(hw != NULL);
    /* Start with all GDSCs collapsed and clocks halted */
    hw->gcc_regs[GCC_OXILI_CX_GDSCR / 4u] = GDSCR_SW_COLLAPSE_BIT;
    hw->gcc_regs[GCC_OXILI_GX_GDSCR / 4u] = GDSCR_SW_COLLAPSE_BIT;
    hw->gcc_regs[GCC_OXILI_GX_CLAMP_IO_CTRL / 4u] = 1u;
    const uint32_t halted[] = {
        GCC_GFX_TCU_CBCR, GCC_GFX_TBU_CBCR, GCC_GTCU_AHB_CBCR, GCC_GFX_1_TBU_CBCR,
        GCC_OXILI_AHB_CBCR, GCC_OXILI_GFX3D_CBCR, GCC_OXILI_GMEM_CBCR,
        GCC_OXILI_TIMER_CBCR, GCC_OXILI_AON_CBCR, GCC_BIMC_GFX_CBCR,
    };
    for (size_t i = 0; i < sizeof(halted) / sizeof(halted[0]); ++i) {
        hw->gcc_regs[halted[i] / 4u] = CBCR_CLK_OFF_BIT;
    }

    Msm8956GpuPowerOps ops = {
        .ctx = hw,
        .gcc_read32 = mock_gcc_r32,
        .gcc_write32 = mock_gcc_w32,
        .gpu_read32 = mock_pwr_gpu_r32,
        .mem_acc_write32 = mock_pwr_mem_acc,
        .udelay = mock_pwr_udelay,
        .vdd_gfx_enable = mock_pwr_vdd,
    };

    assert(msm8956_gpu_power_on(&ops, 1u) == MSM8956_PWR_OK);
    assert(hw->vdd_gfx_on == true);
    assert(hw->mem_acc_val == 1u);
    assert((hw->gcc_regs[GCC_OXILI_GX_CLAMP_IO_CTRL / 4u] & 1u) == 0u);
    assert(hw->saw_gpu_read == false); /* power_on must not touch GPU MMIO */

    Msm8956GpuProbeResult probe = {0};
    hw->alwayson_ticks = 0xffffffffull - 5000ull; /* test 32-bit LO rollover! */
    assert(msm8956_gpu_probe_liveness(&ops, &probe) == MSM8956_PWR_OK);
    assert(hw->ahb_enabled_at_first_gpu_read);
    assert(probe.rbbm_status == 0x10u);
    assert(probe.alwayson_delta == 19200ull);

    /* Counter stuck detection */
    hw->freeze_counter = true;
    assert(msm8956_gpu_probe_liveness(&ops, &probe) == MSM8956_PWR_ERR_COUNTER_STUCK);

    /* Clean shutdown */
    assert(msm8956_gpu_power_off(&ops) == MSM8956_PWR_OK);
    assert(hw->vdd_gfx_on == false);
    assert((hw->gcc_regs[GCC_OXILI_GX_GDSCR / 4u] & GDSCR_PWR_ON_BIT) == 0u);

    /* GDSC timeout path */
    hw->fail_gx_gdsc = true;
    assert(msm8956_gpu_power_on(&ops, 0u) == MSM8956_PWR_ERR_GX_GDSC_TIMEOUT);
    free(hw);
    printf("PASS: test_gpu_power\n");
}

/* =========================================================================
 * 2. Mock Page-Table Allocator + SMMUv2 CB0 for Msm8956GpuSmmu tests
 * ========================================================================= */
#define MAX_PT_PAGES 128u
typedef struct {
    uint64_t pages[MAX_PT_PAGES][512];
    bool used[MAX_PT_PAGES];
    uint32_t cb_regs[0x1000 / 4];
    uint32_t tlbiva_count;
    uint32_t tlbiasid_count;
    uint32_t tlbsync_count;
} MockSmmuHw;

#define MOCK_PT_PA_BASE 0x90000000ull

static void *mock_alloc_pt(void *ctx, uint64_t *out_pa) {
    MockSmmuHw *hw = (MockSmmuHw *)ctx;
    for (uint32_t i = 0; i < MAX_PT_PAGES; ++i) {
        if (!hw->used[i]) {
            hw->used[i] = true;
            memset(hw->pages[i], 0, 4096u);
            *out_pa = MOCK_PT_PA_BASE + (uint64_t)i * 4096ull;
            return hw->pages[i];
        }
    }
    return NULL;
}

static void mock_free_pt(void *ctx, void *va, uint64_t pa) {
    MockSmmuHw *hw = (MockSmmuHw *)ctx;
    uint32_t idx = (uint32_t)((pa - MOCK_PT_PA_BASE) / 4096ull);
    assert(idx < MAX_PT_PAGES && hw->pages[idx] == va && hw->used[idx]);
    hw->used[idx] = false;
}

static void *mock_pa_to_va(void *ctx, uint64_t pa) {
    MockSmmuHw *hw = (MockSmmuHw *)ctx;
    uint32_t idx = (uint32_t)((pa - MOCK_PT_PA_BASE) / 4096ull);
    assert(idx < MAX_PT_PAGES && hw->used[idx]);
    return hw->pages[idx];
}

static uint32_t mock_cb_r32(void *ctx, uint32_t off) {
    MockSmmuHw *hw = (MockSmmuHw *)ctx;
    return hw->cb_regs[off / 4u];
}

static void mock_cb_w32(void *ctx, uint32_t off, uint32_t val) {
    MockSmmuHw *hw = (MockSmmuHw *)ctx;
    hw->cb_regs[off / 4u] = val;
    if (off == SMMU_CB_TLBIVA_HI) hw->tlbiva_count++;
    else if (off == SMMU_CB_TLBIASID) hw->tlbiasid_count++;
    else if (off == SMMU_CB_TLBSYNC) {
        hw->tlbsync_count++;
        hw->cb_regs[SMMU_CB_TLBSTATUS / 4u] = 0u;
    }
}

static void test_gpu_smmu(void) {
    MockSmmuHw *hw = (MockSmmuHw *)calloc(1, sizeof(MockSmmuHw));
    assert(hw != NULL);

    A510SmmuOps ops = {
        .ctx = hw,
        .alloc_pt_page = mock_alloc_pt,
        .free_pt_page = mock_free_pt,
        .pa_to_va = mock_pa_to_va,
        .cb_read32 = mock_cb_r32,
        .cb_write32 = mock_cb_w32,
    };

    A510SmmuDomain dom;
    assert(a510_smmu_domain_init(&dom, &ops, 7u) == A510_SMMU_OK);
    assert(a510_smmu_attach_cb(&dom) == A510_SMMU_OK);
    assert((hw->cb_regs[SMMU_CB_SCTLR / 4u] & SMMU_CB_SCTLR_M) != 0u);
    assert(hw->cb_regs[SMMU_CB_MAIR0 / 4u] == A510_SMMU_MAIR0_VALUE);
    assert(hw->tlbiasid_count == 1u);

    /* Map 4 pages across L2 boundary (0x101fe000 .. 0x10202000) */
    uint64_t pas[4] = {0xa0000000ull, 0xa0010000ull, 0xa0020000ull, 0xa0030000ull};
    assert(a510_smmu_map_pages(&dom, 0x101fe000ull, 0ull, pas, 4u,
                               A510_SMMU_PERM_READ | A510_SMMU_PERM_WRITE,
                               A510_SMMU_MAIR_IDX_NC, A510_SMMU_SH_OUTER) == A510_SMMU_OK);
    assert(dom.mapped_pages == 4u);

    /* Verify exact translation including sub-page offset */
    uint64_t out_pa = 0, out_pte = 0;
    assert(a510_smmu_translate(&dom, 0x101fe123ull, &out_pa, &out_pte));
    assert(out_pa == 0xa0000123ull);
    assert(a510_smmu_translate(&dom, 0x10200456ull, &out_pa, &out_pte));
    assert(out_pa == 0xa0020456ull);

    /* Reject duplicate mapping */
    assert(a510_smmu_map_pages(&dom, 0x101fe000ull, 0xb0000000ull, NULL, 1u,
                               A510_SMMU_PERM_READ, A510_SMMU_MAIR_IDX_NC, A510_SMMU_SH_OUTER) == A510_SMMU_ERR_EXISTS);

    /* Small unmap (4 <= 512) must use TLBIVA */
    assert(a510_smmu_unmap_pages(&dom, 0x101fe000ull, 4u) == A510_SMMU_OK);
    assert(hw->tlbiva_count == 4u);
    assert(hw->tlbiasid_count == 1u);
    assert(!a510_smmu_translate(&dom, 0x101fe000ull, &out_pa, NULL));

    /* Large unmap (520 > 512) must switch to TLBIASID */
    assert(a510_smmu_map_pages(&dom, A510_CLIENT_VA_START, 0xb0000000ull, NULL, 520u,
                               A510_SMMU_PERM_READ | A510_SMMU_PERM_WRITE,
                               A510_SMMU_MAIR_IDX_WB, A510_SMMU_SH_INNER) == A510_SMMU_OK);
    assert(a510_smmu_unmap_pages(&dom, A510_CLIENT_VA_START, 520u) == A510_SMMU_OK);
    assert(hw->tlbiva_count == 4u);
    assert(hw->tlbiasid_count == 2u);
    assert(dom.mapped_pages == 0u);

    a510_smmu_domain_destroy(&dom);
    assert(dom.table_pages == 0u);
    for (uint32_t i = 0; i < MAX_PT_PAGES; ++i) assert(!hw->used[i]);
    free(hw);
    printf("PASS: test_gpu_smmu\n");
}

/* =========================================================================
 * 3. Mock Adreno 510 MMIO + PM4 Parity Verifier for NativeAdrenoA510Core
 * ========================================================================= */
typedef struct {
    uint32_t regs[0x10000];
    uint32_t write_count;
} MockGpuHw;

static uint32_t mock_gpu_r32(void *ctx, uint32_t reg) {
    MockGpuHw *hw = (MockGpuHw *)ctx;
    assert(reg < 0x10000u);
    return hw->regs[reg];
}

static void mock_gpu_w32(void *ctx, uint32_t reg, uint32_t val) {
    MockGpuHw *hw = (MockGpuHw *)ctx;
    assert(reg < 0x10000u);
    hw->regs[reg] = val;
    hw->write_count++;
    if (reg == A510_CP_RB_WPTR) {
        /* Simulate immediate CP consumption to idle */
        hw->regs[A510_CP_RB_RPTR] = val;
        hw->regs[A510_RBBM_STATUS] = 0u;
    }
}

static void verify_type7_parity(uint32_t hdr, uint32_t expected_op, uint32_t expected_cnt) {
    assert((hdr & 0xf0000000u) == A510_PM4_TYPE7_PKT);
    uint32_t cnt = hdr & 0x7fffu;
    uint32_t cnt_p = (hdr >> 15) & 1u;
    uint32_t op = (hdr >> 16) & 0x7fu;
    uint32_t op_p = (hdr >> 23) & 1u;
    assert(cnt == expected_cnt);
    assert(op == expected_op);
    assert((__builtin_popcount(cnt) + (int)cnt_p) % 2 == 1);
    assert((__builtin_popcount(op) + (int)op_p) % 2 == 1);
}

static void test_a510_core_and_pm4(void) {
    /* Verify Type-4 odd-parity encoding too */
    uint32_t t4 = a510_pm4_type4_header(A510_CP_RB_WPTR, 2u);
    assert((t4 & 0xf0000000u) == A510_PM4_TYPE4_PKT);
    assert((__builtin_popcount(t4 & 0x7fu) + (int)((t4 >> 7) & 1u)) % 2 == 1);
    assert((__builtin_popcount((t4 >> 8) & 0x3ffffu) + (int)((t4 >> 27) & 1u)) % 2 == 1);

    MockGpuHw *hw = (MockGpuHw *)calloc(1, sizeof(MockGpuHw));
    uint32_t *rb_mem = (uint32_t *)calloc(A510_RING_DWORDS, sizeof(uint32_t));
    assert(hw && rb_mem);
    hw->regs[A510_RB_DBG_ECO_CNTL] = (1u << 11) | 0x5u;
    hw->regs[A510_RBBM_SECVID_TRUST_CNTL] = 1u;

    A510CoreOps ops = {
        .ctx = hw,
        .gpu_read32 = mock_gpu_r32,
        .gpu_write32 = mock_gpu_w32,
    };
    A510Ring ring;
    assert(a510_ring_init(&ring, rb_mem, 0x10000000ull, 0x10010000ull, 0x10011000ull) == A510_CORE_OK);

    A510HwInitConfig cfg = {
        .pm4_fw_iova = 0x10020000ull,
        .pfp_fw_iova = 0x10030000ull,
        .uche_trap_iova = A510_UCHE_TRAP_BASE_IOVA,
        .clear_secvid_trust_cntl = true,
    };
    assert(a510_hw_init(&ops, &ring, &cfg) == A510_CORE_OK);

    /* Verify key A510 hardware invariants programmed by a510_hw_init() */
    assert(hw->regs[A510_TPL1_MODE_CNTL] == 0x80u); /* HBB=14 -> (14-13)<<7 */
    assert(hw->regs[A510_UCHE_GMEM_RANGE_MIN_LO] == 0x00100000u);
    assert(hw->regs[A510_UCHE_GMEM_RANGE_MAX_LO] == 0x0013ffffu);
    assert(hw->regs[A510_CP_MEQ_THRESHOLDS] == 0x20u);
    assert(hw->regs[A510_CP_MERCIU_SIZE] == 0x20u);
    assert((hw->regs[A510_RB_DBG_ECO_CNTL] & (1u << 11)) == 0u);
    assert(hw->regs[A510_CP_ADDR_MODE_CNTL] == 1u);
    assert(hw->regs[A510_SP_ADDR_MODE_CNTL] == 1u);
    assert(hw->regs[A510_TPL1_ADDR_MODE_CNTL] == 1u);
    assert(hw->regs[A510_CP_PFP_ME_CNTL] == 0u);
    assert(hw->regs[A510_RBBM_SECVID_TRUST_CNTL] == 0u);

    /* Verify CP_ME_INIT packet + A510 workaround word (0x00000001) + WHERE_AM_I */
    verify_type7_parity(rb_mem[0], A510_CP_ME_INIT, 8u);
    assert(rb_mem[1] == 0x0000002fu);
    assert(rb_mem[6] == 0x00000001u); /* A510 token/sync workaround */
    verify_type7_parity(rb_mem[9], A510_CP_WHERE_AM_I, 2u);
    assert(ring.wptr == 12u);

    /* Verify smoke CP_MEM_WRITE packet */
    uint32_t seq1 = 0;
    assert(a510_ring_submit_smoke_write(&ops, &ring, 0x20000000ull, 0xa510cafeu, &seq1) == A510_CORE_OK);
    assert(seq1 == 1u);
    verify_type7_parity(rb_mem[12], A510_CP_MEM_WRITE, 3u);
    assert(rb_mem[13] == 0x20000000u && rb_mem[14] == 0u && rb_mem[15] == 0xa510cafeu);
    verify_type7_parity(rb_mem[16], A510_CP_WAIT_FOR_IDLE, 0u);
    verify_type7_parity(rb_mem[17], A510_CP_EVENT_WRITE, 4u);
    assert(rb_mem[18] == (A510_EVENT_CACHE_FLUSH_TS | (1u << 31)));
    assert(rb_mem[21] == 1u);

    /* Verify multi-IB submission & ring wrap-around */
    ring.wptr = A510_RING_DWORDS - 5u;
    ring.rptr_cached = ring.wptr;
    hw->regs[A510_CP_RB_RPTR] = ring.wptr;
    A510IbDesc ibs[2] = {
        {.iova = 0x30000000ull, .dwords = 64u},
        {.iova = 0x30001000ull, .dwords = 128u},
    };
    uint32_t seq2 = 0;
    assert(a510_ring_submit_ibs(&ops, &ring, ibs, 2u, &seq2) == A510_CORE_OK);
    assert(seq2 == 2u);
    verify_type7_parity(rb_mem[A510_RING_DWORDS - 5u], A510_CP_INDIRECT_BUFFER_PFE, 3u);
    verify_type7_parity(rb_mem[A510_RING_DWORDS - 1u], A510_CP_INDIRECT_BUFFER_PFE, 3u);
    assert(rb_mem[0] == 0x30001000u); /* wrapped cleanly to index 0! */

    free(rb_mem);
    free(hw);
    printf("PASS: test_a510_core_and_pm4\n");
}

int main(void) {
    test_gpu_power();
    test_gpu_smmu();
    test_a510_core_and_pm4();
    printf("ALL A510 KERNEL HOST TESTS PASSED\n");
    return 0;
}
