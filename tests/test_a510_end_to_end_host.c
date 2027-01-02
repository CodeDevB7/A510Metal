/* SPDX-License-Identifier: MIT */
/* End-to-end host integration test:
 *   vulkan-a510 (a510_knl + a510_compute_pm4)
 *     -> NativeAdrenoABI v2 (NativeAdrenoA510Dispatch)
 *       -> SMMUv2 4-level 4 KiB page tables (Msm8956GpuSmmu)
 *         -> Adreno 510 single ringbuffer (NativeAdrenoA510Core)
 */

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../kernel/Msm8956GpuSmmu.h"
#include "../kernel/NativeAdrenoABI_v2.h"
#include "../kernel/NativeAdrenoA510ABI.h"
#include "../kernel/NativeAdrenoA510Core.h"
#include "../kernel/NativeAdrenoA510Dispatch.h"
#include "../kernel/NativeAdrenoA510HwInit.h"
#include "../kernel/NativeAdrenoA510PM4.h"
#include "../vulkan-a510/a510_compute_pm4.h"
#include "../vulkan-a510/a510_compute_regs.h"
#include "../vulkan-a510/a510_knl.h"

#define MAX_PT_PAGES 64u
#define PT_PA_BASE   0x91000000ull
#define BO_PA_BASE   0xa0000000ull
#define IMP_PA_BASE  0xb0000000ull

typedef struct {
    /* Mock SMMU PT pool */
    uint64_t pt_pages[MAX_PT_PAGES][512];
    bool pt_used[MAX_PT_PAGES];
    /* Mock GPU registers */
    uint32_t gpu_regs[0x10000];
    /* Mock backing allocation counter */
    uint64_t next_bo_pa;
    uint64_t completed_fence;
    uint64_t timestamp_ticks;
    struct NativeAdrenoSharedStatus status_page;
    bool status_mapped;
    A510ClientSession session;
} E2eEnv;

static void *e2e_alloc_pt(void *ctx, uint64_t *out_pa) {
    E2eEnv *e = (E2eEnv *)ctx;
    for (uint32_t i = 0; i < MAX_PT_PAGES; ++i) {
        if (!e->pt_used[i]) {
            e->pt_used[i] = true;
            memset(e->pt_pages[i], 0, 4096u);
            *out_pa = PT_PA_BASE + (uint64_t)i * 4096ull;
            return e->pt_pages[i];
        }
    }
    return NULL;
}

static void e2e_free_pt(void *ctx, void *va, uint64_t pa) {
    E2eEnv *e = (E2eEnv *)ctx;
    uint32_t idx = (uint32_t)((pa - PT_PA_BASE) / 4096ull);
    assert(idx < MAX_PT_PAGES && e->pt_pages[idx] == va && e->pt_used[idx]);
    e->pt_used[idx] = false;
}

static void *e2e_pa_to_va(void *ctx, uint64_t pa) {
    E2eEnv *e = (E2eEnv *)ctx;
    uint32_t idx = (uint32_t)((pa - PT_PA_BASE) / 4096ull);
    assert(idx < MAX_PT_PAGES && e->pt_used[idx]);
    return e->pt_pages[idx];
}

static uint32_t e2e_gpu_r32(void *ctx, uint32_t reg) {
    return ((E2eEnv *)ctx)->gpu_regs[reg];
}

static void e2e_gpu_w32(void *ctx, uint32_t reg, uint32_t val) {
    E2eEnv *e = (E2eEnv *)ctx;
    e->gpu_regs[reg] = val;
    if (reg == A510_CP_RB_WPTR) {
        e->gpu_regs[A510_CP_RB_RPTR] = val;
        e->gpu_regs[A510_RBBM_STATUS] = 0u;
    }
}

static int e2e_alloc_bo_pages(void *ctx, size_t pages, bool contiguous, uint64_t *pa_out, void **cpu_va_out) {
    (void)contiguous;
    E2eEnv *e = (E2eEnv *)ctx;
    void *mem = calloc(pages, 4096u);
    if (!mem) return -1;
    for (size_t i = 0; i < pages; ++i) {
        pa_out[i] = e->next_bo_pa;
        e->next_bo_pa += 4096ull;
    }
    *cpu_va_out = mem;
    return 0;
}

static int e2e_import_host_pages(void *ctx, uint64_t user_addr, size_t pages, uint64_t *pa_out) {
    (void)ctx;
    (void)user_addr;
    for (size_t i = 0; i < pages; ++i) {
        pa_out[i] = IMP_PA_BASE + (uint64_t)i * 4096ull;
    }
    return 0;
}

static void e2e_free_bo_pages(void *ctx, void *cpu_va, const uint64_t *pas, size_t pages, bool imported) {
    (void)ctx;
    (void)pas;
    (void)pages;
    if (!imported) free(cpu_va);
}

static int e2e_wait_fence(void *ctx, uint64_t fence, uint64_t timeout_ns) {
    (void)timeout_ns;
    E2eEnv *e = (E2eEnv *)ctx;
    e->completed_fence = fence;
    return 0;
}

static uint64_t e2e_read_ts(void *ctx) {
    E2eEnv *e = (E2eEnv *)ctx;
    e->timestamp_ticks += 19200ull;
    return e->timestamp_ticks;
}

static void e2e_get_status(void *ctx, uint64_t *faults, uint64_t *suspends) {
    (void)ctx;
    *faults = 0u;
    *suspends = 0u;
}

static int transport_call(void *ctx, uint32_t method, const void *in_b, size_t in_s, void *out_b, size_t out_s) {
    E2eEnv *e = (E2eEnv *)ctx;
    return (int)a510_dispatch_call(&e->session, method, in_b, in_s, out_b, out_s);
}

static void *transport_map(void *ctx, uint32_t token, uint64_t bytes) {
    E2eEnv *e = (E2eEnv *)ctx;
    uint64_t got = 0;
    void *p = a510_session_lookup_cpu_va(&e->session, token, &got);
    assert(p && got == bytes);
    return p;
}

static const void *transport_map_status(void *ctx, uint64_t bytes) {
    E2eEnv *e = (E2eEnv *)ctx;
    assert(bytes == 4096ull);
    e->status_mapped = true;
    return &e->status_page;
}

static void transport_unmap_status(void *ctx, const void *ptr, uint64_t bytes) {
    E2eEnv *e = (E2eEnv *)ctx;
    assert(ptr == &e->status_page && bytes == 4096ull);
    e->status_mapped = false;
}

static void verify_ib_stream_parity(const uint32_t *words, size_t count) {
    size_t i = 0;
    while (i < count) {
        uint32_t hdr = words[i];
        uint32_t type = hdr & 0xf0000000u;
        if (type == A510_PM4_TYPE4_PKT) {
            uint32_t cnt = hdr & 0x7fu;
            uint32_t cnt_p = (hdr >> 7) & 1u;
            uint32_t base = (hdr >> 8) & 0x3ffffu;
            uint32_t base_p = (hdr >> 27) & 1u;
            assert((__builtin_popcount(cnt) + (int)cnt_p) % 2 == 1);
            assert((__builtin_popcount(base) + (int)base_p) % 2 == 1);
            assert(i + 1u + cnt <= count);
            i += 1u + cnt;
        } else if (type == A510_PM4_TYPE7_PKT) {
            uint32_t cnt = hdr & 0x7fffu;
            uint32_t cnt_p = (hdr >> 15) & 1u;
            uint32_t op = (hdr >> 16) & 0x7fu;
            uint32_t op_p = (hdr >> 23) & 1u;
            assert((__builtin_popcount(cnt) + (int)cnt_p) % 2 == 1);
            assert((__builtin_popcount(op) + (int)op_p) % 2 == 1);
            assert(i + 1u + cnt <= count);
            i += 1u + cnt;
        } else {
            assert(false && "Unexpected PM4 packet type in IB");
        }
    }
    assert(i == count);
}

int main(void) {
    E2eEnv *env = (E2eEnv *)calloc(1, sizeof(E2eEnv));
    uint32_t *rb_mem = (uint32_t *)calloc(A510_RING_DWORDS, sizeof(uint32_t));
    assert(env && rb_mem);
    env->next_bo_pa = BO_PA_BASE;

    A510SmmuOps smmu_ops = {
        .ctx = env,
        .alloc_pt_page = e2e_alloc_pt,
        .free_pt_page = e2e_free_pt,
        .pa_to_va = e2e_pa_to_va,
    };
    A510SmmuDomain smmu;
    assert(a510_smmu_domain_init(&smmu, &smmu_ops, 1u) == A510_SMMU_OK);

    A510CoreOps core_ops = {.ctx = env, .gpu_read32 = e2e_gpu_r32, .gpu_write32 = e2e_gpu_w32};
    A510Ring ring;
    assert(a510_ring_init(&ring, rb_mem, 0x02000000ull, 0x02010000ull, 0x02011000ull) == A510_CORE_OK);

    A510HwInitConfig hwcfg = {
        .pm4_fw_iova = 0x02020000ull,
        .pfp_fw_iova = 0x02030000ull,
        .uche_trap_iova = A510_UCHE_TRAP_BASE_IOVA,
        .clear_secvid_trust_cntl = false,
    };
    assert(a510_hw_init(&core_ops, &ring, &hwcfg) == A510_CORE_OK);

    A510DispatchBackend backend = {
        .ctx = env,
        .alloc_bo_pages = e2e_alloc_bo_pages,
        .import_host_pages = e2e_import_host_pages,
        .free_bo_pages = e2e_free_bo_pages,
        .wait_fence = e2e_wait_fence,
        .read_timestamp = e2e_read_ts,
        .get_status = e2e_get_status,
    };
    assert(a510_session_init(&env->session, &backend, &core_ops, &ring, &smmu) == A510_ABI_OK);

    /* Initialize RO shared status page before opening KNL device */
    env->status_page.magic = NativeAdrenoStatusPageMagic;
    env->status_page.version = NativeAdrenoStatusPageVer;
    env->status_page.seq = 2u;
    env->status_page.global_retired = 0u;
    env->status_page.fault_epoch = 0u;

    /* Open userspace KMD device over NativeAdrenoABI v2 */
    A510KnlTransport tr = {
        .ctx = env,
        .call_struct = transport_call,
        .map_token = transport_map,
        .map_status_page = transport_map_status,
        .unmap_status_page = transport_unmap_status,
    };
    A510KnlDevice dev;
    assert(a510_knl_open(&dev, &tr) == 0);
    assert(env->status_mapped && dev.status_page == &env->status_page);
    assert(dev.params.abi_version == NativeAdrenoAbiVersion);
    assert((dev.params.flags & NativeAdrenoParamsHostImport) != 0u);
    assert((dev.params.flags & NativeAdrenoParamsSubmitManifest) != 0u);
    assert((dev.params.flags & NativeAdrenoParamsStatusPage) != 0u);
    assert(dev.info.chip_id == A510_CHIP_ID_EXPECTED);
    assert(dev.info.gmem_bytes == 256u * 1024u);
    assert(dev.info.highest_bank_bit == 14u);

    /* Allocate shader BO and IB BO */
    A510KnlBo shader_bo = {0}, ib_bo = {0}, imp_bo = {0};
    assert(a510_knl_bo_alloc(&dev, 4096u, 12u, false, &shader_bo) == 0);
    assert(a510_knl_bo_alloc(&dev, 4096u, 12u, false, &ib_bo) == 0);
    assert(a510_knl_bo_cpu_map(&dev, &ib_bo) == 0);
    assert(ib_bo.cpu_ptr != NULL);

    /* Import a 4 KiB-aligned host page (zero-copy IOSurface path) */
    void *host_surface = NULL;
    assert(posix_memalign(&host_surface, 4096u, 8192u) == 0);
    memset(host_surface, 0x5a, 8192u);
    assert(a510_knl_bo_import_host(&dev, host_surface, 8192u, &imp_bo) == 0);
    /* Verify imported BO is mapped Non-Cacheable in SMMU and refuses CPU map */
    uint64_t pa = 0, pte = 0;
    assert(a510_smmu_translate(&smmu, imp_bo.iova, &pa, &pte));
    assert(pa == IMP_PA_BASE);
    assert(((pte >> 2) & 0x7ull) == A510_SMMU_MAIR_IDX_NC);
    assert(a510_knl_bo_cpu_map(&dev, &imp_bo) != 0);

    /* Emit a full Adreno 510 compute shader + dispatch into ib_bo */
    A510IbWriter ib;
    a510_ib_writer_init(&ib, (uint32_t *)ib_bo.cpu_ptr, ib_bo.bytes / 4u);
    A510ComputeProgramDesc prog = {
        .shader_iova = shader_bo.iova,
        .instrlen_blocks = 2u,
        .constlen_vec4 = 8u,
        .max_full_reg = 3u,
        .max_half_reg = 0u,
        .branchstack = 0u,
        .local_id_regid = 0u,
        .wgid_constid = 0xfcu,
        .double_threadsize = false,
        .has_ssbo = true,
    };
    A510ComputeDispatchDesc disp = {
        .work_dim = 1u,
        .local_size = {64u, 1u, 1u},
        .num_groups = {16u, 1u, 1u},
    };
    assert(a510_emit_compute_program(&ib, &prog));
    assert(a510_emit_compute_dispatch(&ib, &disp));
    assert(ib.count == 23u + 17u);
    verify_ib_stream_parity(ib.words, ib.count);

    /* Submit IB via NativeAdrenoABI v2 and verify ringbuffer received CP_INDIRECT_BUFFER_PFE */
    uint32_t wptr_before = ring.wptr;
    uint64_t fence = 0;
    assert(a510_knl_submit_ib(&dev, 0u, &ib_bo, 0u, ib.count * 4u, &fence) == 0);
    assert(fence == 1u);
    assert(rb_mem[wptr_before + 1u] == (uint32_t)(ib_bo.iova & 0xffffffffu));
    assert(rb_mem[wptr_before + 2u] == (uint32_t)(ib_bo.iova >> 32));
    assert(rb_mem[wptr_before + 3u] == (uint32_t)ib.count);
    assert(a510_knl_wait_fence(&dev, fence, 1000000ull) == 0);
    assert(env->completed_fence == 1u);

    /* Verify timestamp & negative ABI validation rules */
    uint64_t ts = 0;
    assert(a510_knl_get_timestamp(&dev, &ts) == 0 && ts == 19200ull);
    struct NativeAdrenoAbiPriority bad_prio = {.foreground = 3u, .background = 1u};
    assert(a510_dispatch_call(&env->session, NativeAdrenoMethodSetPriority,
                              &bad_prio, sizeof(bad_prio), NULL, 0u) == A510_ABI_ERR_BAD_ARG);
    struct NativeAdrenoAbiPriority good_prio = {.foreground = 0u, .background = 2u};
    assert(a510_dispatch_call(&env->session, NativeAdrenoMethodSetPriority,
                              &good_prio, sizeof(good_prio), NULL, 0u) == A510_ABI_OK);
    assert(a510_dispatch_call(&env->session, 999u, NULL, 0u, NULL, 0u) == A510_ABI_ERR_UNSUPPORTED);
    /* Out-of-bounds IB size must be rejected */
    assert(a510_knl_submit_ib(&dev, 0u, &ib_bo, 0u, 8192u, &fence) != 0);

    /* Verify single-syscall ScopedImports with 20 imported BOs (> legacy 15-handle cap) */
    A510KnlBo extra_imps[20];
    A510KnlScopedImport scoped[20];
    memset(extra_imps, 0, sizeof(extra_imps));
    for (uint32_t k = 0u; k < 20u; ++k) {
        assert(a510_knl_bo_import_host(&dev, host_surface, 4096u, &extra_imps[k]) == 0);
        scoped[k].handle = extra_imps[k].handle;
        scoped[k].mode = (k % 3u == 0u) ? NativeAdrenoScopedImportRead
                       : (k % 3u == 1u) ? NativeAdrenoScopedImportScanoutWrite
                                        : NativeAdrenoScopedImportReadWrite;
    }
    A510KnlIbSlice ib_slice = { &ib_bo, 0u, ib.count * 4u };
    uint64_t scoped_fence = 0u;
    assert(a510_knl_submit_ibs_scoped(&dev, 0u, &ib_slice, 1u, scoped, 20u, &scoped_fence) == 0);
    assert(scoped_fence == 2u);
    /* Invalid scoped mode or non-imported handle must be rejected */
    A510KnlScopedImport bad_mode = { imp_bo.handle, 99u };
    assert(a510_knl_submit_ibs_scoped(&dev, 0u, &ib_slice, 1u, &bad_mode, 1u, &scoped_fence) != 0);
    A510KnlScopedImport bad_handle = { shader_bo.handle, NativeAdrenoScopedImportRead };
    assert(a510_knl_submit_ibs_scoped(&dev, 0u, &ib_slice, 1u, &bad_handle, 1u, &scoped_fence) != 0);

    /* Verify RO StatusPage seqlock reader */
    uint32_t sp_ret = 0u, sp_flt = 0u;
    env->status_page.global_retired = 2u;
    env->status_page.fault_epoch = 1u;
    env->status_page.seq = 4u;
    assert(a510_knl_poll_status_retired(&dev, &sp_ret, &sp_flt));
    assert(sp_ret == 2u && sp_flt == 1u);
    env->status_page.seq = 5u; /* odd seqlock -> unstable, must return false */
    assert(!a510_knl_poll_status_retired(&dev, &sp_ret, &sp_flt));
    env->status_page.seq = 6u;
    assert(a510_knl_poll_status_retired(&dev, &sp_ret, &sp_flt));

    for (uint32_t k = 0u; k < 20u; ++k) {
        assert(a510_knl_bo_free(&dev, &extra_imps[k]) == 0);
    }

    /* Clean teardown: every SMMU page and BO must be freed with zero leaks */
    assert(a510_knl_bo_free(&dev, &imp_bo) == 0);
    assert(a510_knl_bo_free(&dev, &ib_bo) == 0);
    assert(a510_knl_bo_free(&dev, &shader_bo) == 0);
    a510_knl_close(&dev);
    assert(!env->status_mapped && dev.status_page == NULL);
    assert(smmu.mapped_pages == 0u);
    a510_session_destroy(&env->session);
    a510_smmu_domain_destroy(&smmu);
    assert(smmu.table_pages == 0u);

    free(host_surface);
    free(rb_mem);
    free(env);
    printf("PASS: test_a510_end_to_end_host (userspace -> ABI v2 -> SMMUv2 -> A510 PM4 ring)\n");
    return 0;
}
