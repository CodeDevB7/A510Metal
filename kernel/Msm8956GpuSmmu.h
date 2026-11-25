/* SPDX-License-Identifier: MIT */
#ifndef MSM8956_GPU_SMMU_H
#define MSM8956_GPU_SMMU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ARM SMMUv2 (ARM IHI 0062D / MMU-500) Stage-1 Context Bank register offsets.
 * Applies directly to gfx3d_user (0x01f08000) and gfx3d_priv (0x01f0a000). */
#define SMMU_CB_SCTLR       0x000u
#define SMMU_CB_TTBR0_LO    0x020u
#define SMMU_CB_TTBR0_HI    0x024u
#define SMMU_CB_TTBR1_LO    0x028u
#define SMMU_CB_TTBR1_HI    0x02cu
#define SMMU_CB_TCR         0x030u
#define SMMU_CB_TCR2        0x010u
#define SMMU_CB_MAIR0       0x038u
#define SMMU_CB_MAIR1       0x03cu
#define SMMU_CB_FSR         0x058u
#define SMMU_CB_FAR_LO      0x060u
#define SMMU_CB_FAR_HI      0x064u
#define SMMU_CB_FSYNR0      0x068u
#define SMMU_CB_TLBIVA_LO   0x600u
#define SMMU_CB_TLBIVA_HI   0x604u
#define SMMU_CB_TLBIASID    0x610u
#define SMMU_CB_TLBSYNC     0x7f0u
#define SMMU_CB_TLBSTATUS   0x7f4u

#define SMMU_CB_SCTLR_M     (1u << 0)  /* Stage-1 MMU enable */
#define SMMU_CB_SCTLR_TRE   (1u << 1)  /* TEX remap */
#define SMMU_CB_SCTLR_AFE   (1u << 2)  /* Access flag enable */
#define SMMU_CB_SCTLR_CFIE  (1u << 6)  /* Context fault interrupt enable */
#define SMMU_CB_SCTLR_CFRE  (1u << 5)  /* Context fault report enable */
#define SMMU_CB_TLBSTATUS_SACTIVE (1u << 0)

/* MAIR0 attribute indices programmed into SMMU_CB_MAIR0 */
#define A510_SMMU_MAIR_IDX_DEVICE   0u /* 0x04: Device-nGnRE */
#define A510_SMMU_MAIR_IDX_NC       1u /* 0x44: Normal Non-Cacheable (write-combined) */
#define A510_SMMU_MAIR_IDX_WB       2u /* 0xff: Normal Write-Back RW-Allocate */
#define A510_SMMU_MAIR0_VALUE       ((0x04u << 0) | (0x44u << 8) | (0xffu << 16))

/* Permissions & cache flags matching NativeAdrenoAbiBoMap */
#define A510_SMMU_PERM_READ         (1u << 0)
#define A510_SMMU_PERM_WRITE        (1u << 1)
#define A510_SMMU_SH_NON_SHAREABLE  0u
#define A510_SMMU_SH_OUTER          2u
#define A510_SMMU_SH_INNER          3u

/* UniXNU rule: unmaps <= 512 pages use per-page TLBIVA; larger unmaps invalidate ASID. */
#define A510_SMMU_TLBIVA_PAGE_LIMIT 512u
#define A510_SMMU_PAGE_SIZE         4096ull
#define A510_SMMU_PAGE_MASK         0xfffu

typedef struct {
    void *ctx;
    /* Allocate one zeroed, 4 KiB-aligned page for a page-table level; returns CPU VA & PA. */
    void *(*alloc_pt_page)(void *ctx, uint64_t *out_pa);
    void (*free_pt_page)(void *ctx, void *va, uint64_t pa);
    /* Convert a page-table PA back to CPU VA for tree traversal. */
    void *(*pa_to_va)(void *ctx, uint64_t pa);
    /* Optional MMIO callbacks for live Context Bank programming / TLB invalidation. */
    uint32_t (*cb_read32)(void *ctx, uint32_t offset);
    void (*cb_write32)(void *ctx, uint32_t offset, uint32_t value);
    void (*udelay)(void *ctx, uint32_t usec);
} A510SmmuOps;

typedef struct {
    A510SmmuOps ops;
    uint16_t asid;
    uint64_t l0_pa;
    uint64_t *l0_va;
    uint64_t mapped_pages;
    uint64_t table_pages;
} A510SmmuDomain;

typedef enum {
    A510_SMMU_OK = 0,
    A510_SMMU_ERR_INVALID = -1,
    A510_SMMU_ERR_NOMEM = -2,
    A510_SMMU_ERR_EXISTS = -3,
    A510_SMMU_ERR_NOT_MAPPED = -4,
    A510_SMMU_ERR_TLBSYNC_TIMEOUT = -5,
} A510SmmuStatus;

/* Initialize a 4-level 48-bit VA / 4 KiB granule stage-1 page table domain. */
A510SmmuStatus a510_smmu_domain_init(A510SmmuDomain *dom, const A510SmmuOps *ops, uint16_t asid);

/* Free all allocated page-table levels. */
void a510_smmu_domain_destroy(A510SmmuDomain *dom);

/* Map `page_count` contiguous 4 KiB pages starting at `iova` -> `pa_array[i]` (or linear PA if pa_array == NULL). */
A510SmmuStatus a510_smmu_map_pages(A510SmmuDomain *dom,
                                   uint64_t iova,
                                   uint64_t linear_pa,
                                   const uint64_t *pa_array,
                                   size_t page_count,
                                   uint32_t perm,
                                   uint32_t mair_idx,
                                   uint32_t shareability);

/* Unmap `page_count` 4 KiB pages starting at `iova` and issue targeted TLB invalidation if CB ops bound. */
A510SmmuStatus a510_smmu_unmap_pages(A510SmmuDomain *dom, uint64_t iova, size_t page_count);

/* Software page-table walker (returns true and fills out_pa + out_pte if mapped). */
bool a510_smmu_translate(const A510SmmuDomain *dom, uint64_t iova, uint64_t *out_pa, uint64_t *out_pte);

/* Program ARM SMMUv2 Context Bank (TTBR0, TCR/TCR2, MAIR0, SCTLR) and invalidate ASID. */
A510SmmuStatus a510_smmu_attach_cb(const A510SmmuDomain *dom);

#ifdef __cplusplus
}
#endif

#endif
