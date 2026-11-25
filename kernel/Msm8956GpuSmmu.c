/* SPDX-License-Identifier: MIT */
#include "Msm8956GpuSmmu.h"

/* ARMv8 VMSAv8-64 4 KiB granule descriptor bits */
#define PTE_TYPE_MASK    0x3ull
#define PTE_TYPE_TABLE   0x3ull
#define PTE_TYPE_PAGE    0x3ull
#define PTE_ADDR_MASK    0x0000fffffffff000ull
#define PTE_ATTRIDX(idx) (((uint64_t)(idx) & 0x7ull) << 2)
#define PTE_AP_RW_EL0    (1ull << 6)  /* AP[2:1] = 01 (EL1/EL0 RW) */
#define PTE_AP_RO_EL0    (3ull << 6)  /* AP[2:1] = 11 (EL1/EL0 RO) */
#define PTE_SH(sh)       (((uint64_t)(sh) & 0x3ull) << 8)
#define PTE_AF           (1ull << 10) /* Access Flag */
#define PTE_NG           (1ull << 11) /* Non-global (uses ASID) */
#define PTE_PXN          (1ull << 53)
#define PTE_UXN          (1ull << 54)

#define VA_MAX_48BIT     (1ull << 48)
#define TLBSYNC_ITERS    200u

static inline uint32_t l0_index(uint64_t va) { return (uint32_t)((va >> 39) & 0x1ffu); }
static inline uint32_t l1_index(uint64_t va) { return (uint32_t)((va >> 30) & 0x1ffu); }
static inline uint32_t l2_index(uint64_t va) { return (uint32_t)((va >> 21) & 0x1ffu); }
static inline uint32_t l3_index(uint64_t va) { return (uint32_t)((va >> 12) & 0x1ffu); }

static A510SmmuStatus tlb_sync(const A510SmmuDomain *dom) {
    if (!dom->ops.cb_write32 || !dom->ops.cb_read32) {
        return A510_SMMU_OK;
    }
    dom->ops.cb_write32(dom->ops.ctx, SMMU_CB_TLBSYNC, 0u);
    for (uint32_t i = 0; i < TLBSYNC_ITERS; ++i) {
        if ((dom->ops.cb_read32(dom->ops.ctx, SMMU_CB_TLBSTATUS) & SMMU_CB_TLBSTATUS_SACTIVE) == 0u) {
            return A510_SMMU_OK;
        }
        if (dom->ops.udelay) {
            dom->ops.udelay(dom->ops.ctx, 1u);
        }
    }
    return A510_SMMU_ERR_TLBSYNC_TIMEOUT;
}

static A510SmmuStatus ensure_table(A510SmmuDomain *dom, uint64_t *entry, uint64_t **out_next_va) {
    uint64_t val = *entry;
    if ((val & PTE_TYPE_MASK) == PTE_TYPE_TABLE) {
        uint64_t next_pa = val & PTE_ADDR_MASK;
        *out_next_va = (uint64_t *)dom->ops.pa_to_va(dom->ops.ctx, next_pa);
        return (*out_next_va != NULL) ? A510_SMMU_OK : A510_SMMU_ERR_INVALID;
    }
    uint64_t new_pa = 0;
    uint64_t *new_va = (uint64_t *)dom->ops.alloc_pt_page(dom->ops.ctx, &new_pa);
    if (!new_va || (new_pa & A510_SMMU_PAGE_MASK) != 0u) {
        return A510_SMMU_ERR_NOMEM;
    }
    *entry = (new_pa & PTE_ADDR_MASK) | PTE_TYPE_TABLE;
    dom->table_pages++;
    *out_next_va = new_va;
    return A510_SMMU_OK;
}

A510SmmuStatus a510_smmu_domain_init(A510SmmuDomain *dom, const A510SmmuOps *ops, uint16_t asid) {
    if (!dom || !ops || !ops->alloc_pt_page || !ops->free_pt_page || !ops->pa_to_va) {
        return A510_SMMU_ERR_INVALID;
    }
    dom->ops = *ops;
    dom->asid = asid;
    dom->mapped_pages = 0;
    dom->table_pages = 0;
    dom->l0_pa = 0;
    dom->l0_va = (uint64_t *)ops->alloc_pt_page(ops->ctx, &dom->l0_pa);
    if (!dom->l0_va || (dom->l0_pa & A510_SMMU_PAGE_MASK) != 0u) {
        return A510_SMMU_ERR_NOMEM;
    }
    dom->table_pages = 1;
    return A510_SMMU_OK;
}

static void free_level(A510SmmuDomain *dom, uint64_t *table_va, uint64_t table_pa, int level) {
    if (level < 3) {
        for (uint32_t i = 0; i < 512u; ++i) {
            uint64_t e = table_va[i];
            if ((e & PTE_TYPE_MASK) == PTE_TYPE_TABLE) {
                uint64_t child_pa = e & PTE_ADDR_MASK;
                uint64_t *child_va = (uint64_t *)dom->ops.pa_to_va(dom->ops.ctx, child_pa);
                if (child_va) {
                    free_level(dom, child_va, child_pa, level + 1);
                }
            }
        }
    }
    dom->ops.free_pt_page(dom->ops.ctx, table_va, table_pa);
    if (dom->table_pages > 0) {
        dom->table_pages--;
    }
}

void a510_smmu_domain_destroy(A510SmmuDomain *dom) {
    if (!dom || !dom->l0_va) {
        return;
    }
    free_level(dom, dom->l0_va, dom->l0_pa, 0);
    dom->l0_va = NULL;
    dom->l0_pa = 0;
    dom->mapped_pages = 0;
}

A510SmmuStatus a510_smmu_map_pages(A510SmmuDomain *dom,
                                   uint64_t iova,
                                   uint64_t linear_pa,
                                   const uint64_t *pa_array,
                                   size_t page_count,
                                   uint32_t perm,
                                   uint32_t mair_idx,
                                   uint32_t shareability) {
    if (!dom || !dom->l0_va || page_count == 0u || (iova & A510_SMMU_PAGE_MASK) != 0u) {
        return A510_SMMU_ERR_INVALID;
    }
    if ((perm & A510_SMMU_PERM_READ) == 0u || mair_idx > 7u || shareability > 3u) {
        return A510_SMMU_ERR_INVALID;
    }
    uint64_t byte_len = (uint64_t)page_count * A510_SMMU_PAGE_SIZE;
    if (iova >= VA_MAX_48BIT || byte_len > VA_MAX_48BIT - iova) {
        return A510_SMMU_ERR_INVALID;
    }

    uint64_t attr = PTE_TYPE_PAGE | PTE_AF | PTE_NG | PTE_PXN | PTE_UXN |
                    PTE_ATTRIDX(mair_idx) | PTE_SH(shareability) |
                    ((perm & A510_SMMU_PERM_WRITE) ? PTE_AP_RW_EL0 : PTE_AP_RO_EL0);

    for (size_t i = 0; i < page_count; ++i) {
        uint64_t va = iova + (uint64_t)i * A510_SMMU_PAGE_SIZE;
        uint64_t pa = pa_array ? pa_array[i] : (linear_pa + (uint64_t)i * A510_SMMU_PAGE_SIZE);
        if ((pa & A510_SMMU_PAGE_MASK) != 0u) {
            return A510_SMMU_ERR_INVALID;
        }

        uint64_t *l1 = NULL, *l2 = NULL, *l3 = NULL;
        A510SmmuStatus st = ensure_table(dom, &dom->l0_va[l0_index(va)], &l1);
        if (st != A510_SMMU_OK) return st;
        st = ensure_table(dom, &l1[l1_index(va)], &l2);
        if (st != A510_SMMU_OK) return st;
        st = ensure_table(dom, &l2[l2_index(va)], &l3);
        if (st != A510_SMMU_OK) return st;

        uint32_t idx3 = l3_index(va);
        if (l3[idx3] != 0u) {
            return A510_SMMU_ERR_EXISTS;
        }
        l3[idx3] = (pa & PTE_ADDR_MASK) | attr;
        dom->mapped_pages++;
    }
    return A510_SMMU_OK;
}

A510SmmuStatus a510_smmu_unmap_pages(A510SmmuDomain *dom, uint64_t iova, size_t page_count) {
    if (!dom || !dom->l0_va || page_count == 0u || (iova & A510_SMMU_PAGE_MASK) != 0u) {
        return A510_SMMU_ERR_INVALID;
    }
    uint64_t byte_len = (uint64_t)page_count * A510_SMMU_PAGE_SIZE;
    if (iova >= VA_MAX_48BIT || byte_len > VA_MAX_48BIT - iova) {
        return A510_SMMU_ERR_INVALID;
    }

    for (size_t i = 0; i < page_count; ++i) {
        uint64_t va = iova + (uint64_t)i * A510_SMMU_PAGE_SIZE;
        uint64_t e0 = dom->l0_va[l0_index(va)];
        if ((e0 & PTE_TYPE_MASK) != PTE_TYPE_TABLE) return A510_SMMU_ERR_NOT_MAPPED;
        uint64_t *l1 = (uint64_t *)dom->ops.pa_to_va(dom->ops.ctx, e0 & PTE_ADDR_MASK);
        uint64_t e1 = l1[l1_index(va)];
        if ((e1 & PTE_TYPE_MASK) != PTE_TYPE_TABLE) return A510_SMMU_ERR_NOT_MAPPED;
        uint64_t *l2 = (uint64_t *)dom->ops.pa_to_va(dom->ops.ctx, e1 & PTE_ADDR_MASK);
        uint64_t e2 = l2[l2_index(va)];
        if ((e2 & PTE_TYPE_MASK) != PTE_TYPE_TABLE) return A510_SMMU_ERR_NOT_MAPPED;
        uint64_t *l3 = (uint64_t *)dom->ops.pa_to_va(dom->ops.ctx, e2 & PTE_ADDR_MASK);
        uint32_t idx3 = l3_index(va);
        if (l3[idx3] == 0u) return A510_SMMU_ERR_NOT_MAPPED;
        l3[idx3] = 0u;
        dom->mapped_pages--;
    }

    if (dom->ops.cb_write32) {
        if (page_count <= A510_SMMU_TLBIVA_PAGE_LIMIT) {
            for (size_t i = 0; i < page_count; ++i) {
                uint64_t va = iova + (uint64_t)i * A510_SMMU_PAGE_SIZE;
                uint64_t op = ((uint64_t)dom->asid << 48) | ((va >> 12) & 0x0000ffffffffffffull);
                dom->ops.cb_write32(dom->ops.ctx, SMMU_CB_TLBIVA_LO, (uint32_t)(op & 0xffffffffu));
                dom->ops.cb_write32(dom->ops.ctx, SMMU_CB_TLBIVA_HI, (uint32_t)(op >> 32));
            }
        } else {
            dom->ops.cb_write32(dom->ops.ctx, SMMU_CB_TLBIASID, (uint32_t)dom->asid);
        }
        return tlb_sync(dom);
    }
    return A510_SMMU_OK;
}

bool a510_smmu_translate(const A510SmmuDomain *dom, uint64_t iova, uint64_t *out_pa, uint64_t *out_pte) {
    if (!dom || !dom->l0_va || iova >= VA_MAX_48BIT) {
        return false;
    }
    uint64_t e0 = dom->l0_va[l0_index(iova)];
    if ((e0 & PTE_TYPE_MASK) != PTE_TYPE_TABLE) return false;
    uint64_t *l1 = (uint64_t *)dom->ops.pa_to_va(dom->ops.ctx, e0 & PTE_ADDR_MASK);
    uint64_t e1 = l1[l1_index(iova)];
    if ((e1 & PTE_TYPE_MASK) != PTE_TYPE_TABLE) return false;
    uint64_t *l2 = (uint64_t *)dom->ops.pa_to_va(dom->ops.ctx, e1 & PTE_ADDR_MASK);
    uint64_t e2 = l2[l2_index(iova)];
    if ((e2 & PTE_TYPE_MASK) != PTE_TYPE_TABLE) return false;
    uint64_t *l3 = (uint64_t *)dom->ops.pa_to_va(dom->ops.ctx, e2 & PTE_ADDR_MASK);
    uint64_t pte = l3[l3_index(iova)];
    if ((pte & PTE_TYPE_MASK) != PTE_TYPE_PAGE) return false;
    if (out_pa) {
        *out_pa = (pte & PTE_ADDR_MASK) | (iova & A510_SMMU_PAGE_MASK);
    }
    if (out_pte) {
        *out_pte = pte;
    }
    return true;
}

A510SmmuStatus a510_smmu_attach_cb(const A510SmmuDomain *dom) {
    if (!dom || !dom->l0_va || !dom->ops.cb_write32 || !dom->ops.cb_read32) {
        return A510_SMMU_ERR_INVALID;
    }
    /* Clear any stale fault status before enabling translation. */
    uint32_t fsr = dom->ops.cb_read32(dom->ops.ctx, SMMU_CB_FSR);
    if (fsr != 0u) {
        dom->ops.cb_write32(dom->ops.ctx, SMMU_CB_FSR, fsr);
    }

    /* TTBR0 = (ASID << 48) | l0_pa */
    uint64_t ttbr0 = ((uint64_t)dom->asid << 48) | (dom->l0_pa & PTE_ADDR_MASK);
    dom->ops.cb_write32(dom->ops.ctx, SMMU_CB_TTBR0_LO, (uint32_t)(ttbr0 & 0xffffffffu));
    dom->ops.cb_write32(dom->ops.ctx, SMMU_CB_TTBR0_HI, (uint32_t)(ttbr0 >> 32));
    dom->ops.cb_write32(dom->ops.ctx, SMMU_CB_TTBR1_LO, 0u);
    dom->ops.cb_write32(dom->ops.ctx, SMMU_CB_TTBR1_HI, 0u);

    /* TCR: T0SZ=16 (48-bit VA), IRGN0=WBWA(1), ORGN0=WBWA(1), SH0=Inner(3), TG0=4KiB(0), EPD1=1 */
    const uint32_t tcr = (16u << 0) | (1u << 8) | (1u << 10) | (3u << 12) | (0u << 14) | (1u << 23);
    /* TCR2: SEP=3 (48-bit sign-ext), PASize=1 (36-bit PA = 64 GiB), AS=1 (16-bit ASID) */
    const uint32_t tcr2 = (3u << 15) | (1u << 0) | (1u << 4);
    dom->ops.cb_write32(dom->ops.ctx, SMMU_CB_TCR2, tcr2);
    dom->ops.cb_write32(dom->ops.ctx, SMMU_CB_TCR, tcr);

    dom->ops.cb_write32(dom->ops.ctx, SMMU_CB_MAIR0, A510_SMMU_MAIR0_VALUE);
    dom->ops.cb_write32(dom->ops.ctx, SMMU_CB_MAIR1, 0u);

    /* Invalidate ASID before enabling Stage-1 MMU. */
    dom->ops.cb_write32(dom->ops.ctx, SMMU_CB_TLBIASID, (uint32_t)dom->asid);
    A510SmmuStatus st = tlb_sync(dom);
    if (st != A510_SMMU_OK) {
        return st;
    }

    const uint32_t sctlr = SMMU_CB_SCTLR_M | SMMU_CB_SCTLR_TRE | SMMU_CB_SCTLR_AFE |
                           SMMU_CB_SCTLR_CFIE | SMMU_CB_SCTLR_CFRE;
    dom->ops.cb_write32(dom->ops.ctx, SMMU_CB_SCTLR, sctlr);
    return A510_SMMU_OK;
}
