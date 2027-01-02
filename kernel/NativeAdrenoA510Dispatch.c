/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoA510Dispatch.h"
#include "NativeAdrenoA510ABI.h"

#include <stdlib.h>
#include <string.h>

static A510ClientBo *find_bo(A510ClientSession *s, uint64_t handle) {
    if (handle == 0u) return NULL;
    for (uint32_t i = 0; i < A510_MAX_CLIENT_BOS; ++i) {
        if (s->bos[i].in_use && s->bos[i].handle == handle) {
            return &s->bos[i];
        }
    }
    return NULL;
}

static A510ClientBo *alloc_bo_slot(A510ClientSession *s) {
    for (uint32_t i = 0; i < A510_MAX_CLIENT_BOS; ++i) {
        if (!s->bos[i].in_use) {
            return &s->bos[i];
        }
    }
    return NULL;
}

static bool queue_is_open(const A510ClientSession *s, uint64_t qid) {
    if (qid == 0u) return true; /* default queue 0 is open at connection creation */
    for (uint32_t i = 0; i < A510_MAX_CLIENT_QUEUES; ++i) {
        if (s->queues[i].open && s->queues[i].id == qid) return true;
    }
    return false;
}

static void release_bo(A510ClientSession *s, A510ClientBo *bo) {
    if (!bo->in_use) return;
    if (bo->mapped) {
        (void)a510_smmu_unmap_pages(s->smmu, bo->iova, bo->page_count);
        bo->mapped = false;
    }
    if (s->backend.free_bo_pages) {
        s->backend.free_bo_pages(s->backend.ctx, bo->cpu_va, bo->pas, bo->page_count, bo->imported);
    }
    free(bo->pas);
    memset(bo, 0, sizeof(*bo));
}

A510AbiStatus a510_session_init(A510ClientSession *s,
                                const A510DispatchBackend *backend,
                                const A510CoreOps *core_ops,
                                A510Ring *ring,
                                A510SmmuDomain *smmu) {
    if (!s || !backend || !backend->alloc_bo_pages || !core_ops || !ring || !smmu) {
        return A510_ABI_ERR_BAD_ARG;
    }
    memset(s, 0, sizeof(*s));
    s->backend = *backend;
    s->core_ops = core_ops;
    s->ring = ring;
    s->smmu = smmu;
    s->next_handle = 1u;
    s->next_token = 1u;
    s->next_queue_id = 1u;
    s->priority_fg = 1u; /* MTLGPUPriorityNormal */
    s->priority_bg = 3u; /* MTLGPUPriorityDisabled */
    return A510_ABI_OK;
}

void a510_session_destroy(A510ClientSession *s) {
    if (!s) return;
    for (uint32_t i = 0; i < A510_MAX_CLIENT_BOS; ++i) {
        if (s->bos[i].in_use) {
            release_bo(s, &s->bos[i]);
        }
    }
    memset(s->queues, 0, sizeof(s->queues));
}

void *a510_session_lookup_cpu_va(const A510ClientSession *s, uint32_t token, uint64_t *out_bytes) {
    if (!s || token == 0u) return NULL;
    for (uint32_t i = 0; i < A510_MAX_CLIENT_BOS; ++i) {
        if (s->bos[i].in_use && s->bos[i].cpu_mapped && s->bos[i].cpu_map_token == token) {
            if (out_bytes) *out_bytes = s->bos[i].bytes;
            return s->bos[i].cpu_va;
        }
    }
    return NULL;
}

A510AbiStatus a510_dispatch_call(A510ClientSession *s,
                                 uint32_t method,
                                 const void *in_buf,
                                 size_t in_size,
                                 void *out_buf,
                                 size_t out_size) {
    if (!s) return A510_ABI_ERR_BAD_ARG;

    switch (method) {
    case NativeAdrenoMethodQuery: {
        if (in_size != 0u || !out_buf || out_size != sizeof(struct NativeAdrenoAbiParams)) {
            return A510_ABI_ERR_BAD_ARG;
        }
        struct NativeAdrenoAbiParams p = {
            .abi_version = NativeAdrenoAbiVersion,
            .input_bits = A510_SMMU_INPUT_BITS,
            .output_bits = A510_SMMU_OUTPUT_BITS,
            .flags = (s->backend.import_host_pages ? NativeAdrenoParamsHostImport : 0u) |
                     NativeAdrenoParamsSubmitManifest |
                     NativeAdrenoParamsStatusPage,
            .max_bo_bytes = A510_MAX_BO_BYTES,
        };
        memcpy(out_buf, &p, sizeof(p));
        return A510_ABI_OK;
    }

    case NativeAdrenoMethodGetDeviceInfo: {
        if (in_size != 0u || !out_buf || out_size != sizeof(struct NativeAdrenoAbiDeviceInfo)) {
            return A510_ABI_ERR_BAD_ARG;
        }
        struct NativeAdrenoAbiDeviceInfo info = {
            .chip_id = A510_CHIP_ID_EXPECTED,
            .gmem_bytes = A510_GMEM_BYTES,
            .gmem_base = A510_GMEM_BASE,
            .uche_trap_base = A510_UCHE_TRAP_BASE_IOVA,
            .va_start = A510_CLIENT_VA_START,
            .va_size = A510_CLIENT_VA_SIZE,
            .highest_bank_bit = A510_HIGHEST_BANK_BIT,
            .ubwc_swizzle = A510_UBWC_SWIZZLE_INITIAL,
            .macrotile_mode = A510_MACROTILE_MODE_4CH,
            .ubwc_version = A510_UBWC_VERSION_DISABLED,
            .flags = NativeAdrenoDeviceClientIova,
            .reserved = 0u,
        };
        memcpy(out_buf, &info, sizeof(info));
        return A510_ABI_OK;
    }

    case NativeAdrenoMethodBoAlloc: {
        if (!in_buf || in_size != sizeof(struct NativeAdrenoAbiBoAlloc) ||
            !out_buf || out_size != sizeof(struct NativeAdrenoAbiBoAllocReply)) {
            return A510_ABI_ERR_BAD_ARG;
        }
        struct NativeAdrenoAbiBoAlloc req;
        memcpy(&req, in_buf, sizeof(req));
        if (req.bytes == 0u || (req.bytes & 0xfffu) != 0u || req.bytes > A510_MAX_BO_BYTES ||
            req.align_log2 < 12u || req.align_log2 > 24u || req.contiguous > 1u) {
            return A510_ABI_ERR_BAD_ARG;
        }
        A510ClientBo *bo = alloc_bo_slot(s);
        if (!bo) return A510_ABI_ERR_NOMEM;
        size_t pages = (size_t)(req.bytes >> 12);
        uint64_t *pas = (uint64_t *)calloc(pages, sizeof(uint64_t));
        if (!pas) return A510_ABI_ERR_NOMEM;
        void *cpu_va = NULL;
        if (s->backend.alloc_bo_pages(s->backend.ctx, pages, req.contiguous != 0u, pas, &cpu_va) != 0) {
            free(pas);
            return A510_ABI_ERR_NOMEM;
        }
        bo->in_use = true;
        bo->imported = false;
        bo->handle = s->next_handle++;
        bo->bytes = req.bytes;
        bo->page_count = pages;
        bo->cpu_va = cpu_va;
        bo->pas = pas;
        struct NativeAdrenoAbiBoAllocReply rep = {.handle = bo->handle};
        memcpy(out_buf, &rep, sizeof(rep));
        return A510_ABI_OK;
    }

    case NativeAdrenoMethodBoImport: {
        if (!s->backend.import_host_pages) return A510_ABI_ERR_UNSUPPORTED;
        if (!in_buf || in_size != sizeof(struct NativeAdrenoAbiBoImport) ||
            !out_buf || out_size != sizeof(struct NativeAdrenoAbiBoAllocReply)) {
            return A510_ABI_ERR_BAD_ARG;
        }
        struct NativeAdrenoAbiBoImport req;
        memcpy(&req, in_buf, sizeof(req));
        if (req.address == 0u || (req.address & 0xfffu) != 0u ||
            req.bytes == 0u || (req.bytes & 0xfffu) != 0u || req.bytes > A510_MAX_BO_BYTES) {
            return A510_ABI_ERR_BAD_ARG;
        }
        A510ClientBo *bo = alloc_bo_slot(s);
        if (!bo) return A510_ABI_ERR_NOMEM;
        size_t pages = (size_t)(req.bytes >> 12);
        uint64_t *pas = (uint64_t *)calloc(pages, sizeof(uint64_t));
        if (!pas) return A510_ABI_ERR_NOMEM;
        if (s->backend.import_host_pages(s->backend.ctx, req.address, pages, pas) != 0) {
            free(pas);
            return A510_ABI_ERR_NOMEM;
        }
        bo->in_use = true;
        bo->imported = true;
        bo->handle = s->next_handle++;
        bo->bytes = req.bytes;
        bo->page_count = pages;
        bo->pas = pas;
        struct NativeAdrenoAbiBoAllocReply rep = {.handle = bo->handle};
        memcpy(out_buf, &rep, sizeof(rep));
        return A510_ABI_OK;
    }

    case NativeAdrenoMethodBoMap: {
        if (!in_buf || in_size != sizeof(struct NativeAdrenoAbiBoMap) ||
            !out_buf || out_size != sizeof(struct NativeAdrenoAbiBoMapReply)) {
            return A510_ABI_ERR_BAD_ARG;
        }
        struct NativeAdrenoAbiBoMap req;
        memcpy(&req, in_buf, sizeof(req));
        if (req.reserved != 0u || (req.permissions & A510_SMMU_PERM_READ) == 0u ||
            (req.permissions & ~(A510_SMMU_PERM_READ | A510_SMMU_PERM_WRITE)) != 0u ||
            req.writeback > 1u || (req.shareability != 2u && req.shareability != 3u)) {
            return A510_ABI_ERR_BAD_ARG;
        }
        A510ClientBo *bo = find_bo(s, req.handle);
        if (!bo) return A510_ABI_ERR_NOT_FOUND;
        if (bo->mapped) return A510_ABI_ERR_BUSY;
        if ((req.iova & 0xfffu) != 0u || req.iova < A510_CLIENT_VA_START ||
            req.iova > A510_CLIENT_VA_START + A510_CLIENT_VA_SIZE ||
            bo->bytes > (A510_CLIENT_VA_START + A510_CLIENT_VA_SIZE) - req.iova) {
            return A510_ABI_ERR_BAD_ARG;
        }
        /* Imported host pages must always be mapped non-cacheable for GPU per NativeAdrenoABI.h */
        uint32_t mair = (bo->imported || req.writeback == 0u) ? A510_SMMU_MAIR_IDX_NC : A510_SMMU_MAIR_IDX_WB;
        A510SmmuStatus st = a510_smmu_map_pages(
            s->smmu, req.iova, 0ull, bo->pas, bo->page_count, req.permissions, mair, req.shareability);
        if (st != A510_SMMU_OK) {
            return (st == A510_SMMU_ERR_NOMEM) ? A510_ABI_ERR_NOMEM : A510_ABI_ERR_BAD_ARG;
        }
        bo->mapped = true;
        bo->iova = req.iova;
        struct NativeAdrenoAbiBoMapReply rep = {.iova = req.iova};
        memcpy(out_buf, &rep, sizeof(rep));
        return A510_ABI_OK;
    }

    case NativeAdrenoMethodBoFree: {
        if (!in_buf || in_size != sizeof(struct NativeAdrenoAbiBoFree) || out_size != 0u) {
            return A510_ABI_ERR_BAD_ARG;
        }
        struct NativeAdrenoAbiBoFree req;
        memcpy(&req, in_buf, sizeof(req));
        A510ClientBo *bo = find_bo(s, req.handle);
        if (!bo) return A510_ABI_ERR_NOT_FOUND;
        release_bo(s, bo);
        return A510_ABI_OK;
    }

    case NativeAdrenoMethodBoCpuMap: {
        if (!in_buf || in_size != sizeof(struct NativeAdrenoAbiBoCpuMap) ||
            !out_buf || out_size != sizeof(struct NativeAdrenoAbiBoCpuMapReply)) {
            return A510_ABI_ERR_BAD_ARG;
        }
        struct NativeAdrenoAbiBoCpuMap req;
        memcpy(&req, in_buf, sizeof(req));
        A510ClientBo *bo = find_bo(s, req.handle);
        if (!bo) return A510_ABI_ERR_NOT_FOUND;
        if (bo->imported || bo->cpu_mapped) return A510_ABI_ERR_BAD_ARG;
        bo->cpu_mapped = true;
        bo->cpu_map_token = s->next_token++;
        struct NativeAdrenoAbiBoCpuMapReply rep = {
            .token = bo->cpu_map_token,
            .reserved = 0u,
            .bytes = bo->bytes,
        };
        memcpy(out_buf, &rep, sizeof(rep));
        return A510_ABI_OK;
    }

    case NativeAdrenoMethodBoCpuUnmap: {
        if (!in_buf || in_size != sizeof(struct NativeAdrenoAbiBoCpuUnmap) || out_size != 0u) {
            return A510_ABI_ERR_BAD_ARG;
        }
        struct NativeAdrenoAbiBoCpuUnmap req;
        memcpy(&req, in_buf, sizeof(req));
        if (req.reserved != 0u) return A510_ABI_ERR_BAD_ARG;
        A510ClientBo *bo = find_bo(s, req.handle);
        if (!bo || !bo->cpu_mapped || bo->cpu_map_token != req.token) return A510_ABI_ERR_BAD_ARG;
        bo->cpu_mapped = false;
        bo->cpu_map_token = 0u;
        return A510_ABI_OK;
    }

    case NativeAdrenoMethodCreateQueue: {
        if (!in_buf || in_size != sizeof(struct NativeAdrenoAbiQueue) ||
            !out_buf || out_size != sizeof(struct NativeAdrenoAbiQueueReply)) {
            return A510_ABI_ERR_BAD_ARG;
        }
        struct NativeAdrenoAbiQueue req;
        memcpy(&req, in_buf, sizeof(req));
        if (req.queue != 0u) return A510_ABI_ERR_BAD_ARG;
        for (uint32_t i = 0; i < A510_MAX_CLIENT_QUEUES; ++i) {
            if (!s->queues[i].open) {
                s->queues[i].open = true;
                s->queues[i].id = s->next_queue_id++;
                struct NativeAdrenoAbiQueueReply rep = {.queue = s->queues[i].id};
                memcpy(out_buf, &rep, sizeof(rep));
                return A510_ABI_OK;
            }
        }
        return A510_ABI_ERR_NOMEM;
    }

    case NativeAdrenoMethodCloseQueue: {
        if (!in_buf || in_size != sizeof(struct NativeAdrenoAbiQueue) || out_size != 0u) {
            return A510_ABI_ERR_BAD_ARG;
        }
        struct NativeAdrenoAbiQueue req;
        memcpy(&req, in_buf, sizeof(req));
        if (req.queue == 0u) return A510_ABI_ERR_BAD_ARG;
        for (uint32_t i = 0; i < A510_MAX_CLIENT_QUEUES; ++i) {
            if (s->queues[i].open && s->queues[i].id == req.queue) {
                s->queues[i].open = false;
                s->queues[i].id = 0u;
                return A510_ABI_OK;
            }
        }
        return A510_ABI_ERR_NOT_FOUND;
    }

    case NativeAdrenoMethodSubmit: {
        if (!in_buf ||
            (in_size != sizeof(struct NativeAdrenoAbiSubmit) &&
             in_size != sizeof(struct NativeAdrenoAbiSubmitScoped)) ||
            !out_buf || out_size != sizeof(struct NativeAdrenoAbiSubmitReply)) {
            return A510_ABI_ERR_BAD_ARG;
        }
        const uint32_t max_slots = (in_size == sizeof(struct NativeAdrenoAbiSubmitScoped))
            ? NativeAdrenoAbiScopedMaxBuffers : NativeAdrenoAbiMaxBuffers;
        const struct NativeAdrenoAbiSubmit *req = (const struct NativeAdrenoAbiSubmit *)in_buf;
        const bool scoped = (req->reserved & NativeAdrenoSubmitScopedImports) != 0u;
        const uint32_t import_count = scoped ? (req->reserved & NativeAdrenoSubmitScopedImportMask) : 0u;
        if (req->buffer_count == 0u || req->buffer_count > NativeAdrenoAbiMaxBuffers ||
            (!scoped && req->reserved != 0u) ||
            (scoped && (req->reserved & ~(NativeAdrenoSubmitScopedImports | NativeAdrenoSubmitScopedImportMask)) != 0u) ||
            (scoped && import_count > (max_slots - req->buffer_count)) ||
            !queue_is_open(s, req->queue)) {
            return A510_ABI_ERR_BAD_ARG;
        }
        if (req->wait_fence != 0u && s->backend.wait_fence) {
            if (s->backend.wait_fence(s->backend.ctx, req->wait_fence, req->wait_timeout_ns) != 0) {
                return A510_ABI_ERR_TIMEOUT;
            }
        }
        const struct NativeAdrenoAbiSubmitBuffer *slots =
            (const struct NativeAdrenoAbiSubmitBuffer *)((const uint8_t *)in_buf + 32u);
        if (scoped) {
            for (uint32_t i = 0; i < import_count; ++i) {
                const struct NativeAdrenoAbiSubmitBuffer *imp = &slots[req->buffer_count + i];
                if (imp->iova != 0ull ||
                    (imp->bytes != NativeAdrenoScopedImportRead &&
                     imp->bytes != NativeAdrenoScopedImportScanoutWrite &&
                     imp->bytes != NativeAdrenoScopedImportReadWrite)) {
                    return A510_ABI_ERR_BAD_ARG;
                }
                A510ClientBo *bo = find_bo(s, imp->handle);
                if (!bo || !bo->mapped || !bo->imported) {
                    return A510_ABI_ERR_BAD_ARG;
                }
            }
        }
        A510IbDesc ibs[NativeAdrenoAbiMaxBuffers];
        for (uint32_t i = 0; i < req->buffer_count; ++i) {
            const struct NativeAdrenoAbiSubmitBuffer *b = &slots[i];
            if (b->bytes == 0u || (b->bytes & 3u) != 0u || (b->iova & 3u) != 0u) {
                return A510_ABI_ERR_BAD_ARG;
            }
            A510ClientBo *bo = find_bo(s, b->handle);
            if (!bo || !bo->mapped) return A510_ABI_ERR_NOT_FOUND;
            if (b->iova < bo->iova || b->iova > bo->iova + bo->bytes ||
                b->bytes > (bo->iova + bo->bytes) - b->iova) {
                return A510_ABI_ERR_BAD_ARG;
            }
            ibs[i].iova = b->iova;
            ibs[i].dwords = (uint32_t)(b->bytes >> 2);
        }
        uint32_t seqno = 0u;
        A510CoreStatus cst = a510_ring_submit_ibs(s->core_ops, s->ring, ibs, req->buffer_count, &seqno);
        if (cst != A510_CORE_OK) {
            return A510_ABI_ERR_HW;
        }
        s->last_fence = seqno;
        struct NativeAdrenoAbiSubmitReply rep = {.fence = seqno};
        memcpy(out_buf, &rep, sizeof(rep));
        return A510_ABI_OK;
    }

    case NativeAdrenoMethodWaitFence: {
        if (!in_buf || in_size != sizeof(struct NativeAdrenoAbiWaitFence) || out_size != 0u) {
            return A510_ABI_ERR_BAD_ARG;
        }
        struct NativeAdrenoAbiWaitFence req;
        memcpy(&req, in_buf, sizeof(req));
        if (req.fence == 0u) return A510_ABI_ERR_BAD_ARG;
        if (s->backend.wait_fence) {
            return (s->backend.wait_fence(s->backend.ctx, req.fence, req.timeout_ns) == 0)
                       ? A510_ABI_OK
                       : A510_ABI_ERR_TIMEOUT;
        }
        return A510_ABI_OK;
    }

    case NativeAdrenoMethodGetTimestamp: {
        if (in_size != 0u || !out_buf || out_size != sizeof(struct NativeAdrenoAbiTimestamp)) {
            return A510_ABI_ERR_BAD_ARG;
        }
        struct NativeAdrenoAbiTimestamp ts = {
            .ticks = s->backend.read_timestamp ? s->backend.read_timestamp(s->backend.ctx) : 0ull,
        };
        memcpy(out_buf, &ts, sizeof(ts));
        return A510_ABI_OK;
    }

    case NativeAdrenoMethodGetStatus: {
        if (in_size != 0u || !out_buf || out_size != sizeof(struct NativeAdrenoAbiStatus)) {
            return A510_ABI_ERR_BAD_ARG;
        }
        struct NativeAdrenoAbiStatus st = {0, 0};
        if (s->backend.get_status) {
            s->backend.get_status(s->backend.ctx, &st.faults, &st.suspends);
        }
        memcpy(out_buf, &st, sizeof(st));
        return A510_ABI_OK;
    }

    case NativeAdrenoMethodSetMetadata: {
        if (!in_buf || in_size != sizeof(struct NativeAdrenoAbiMetadata) || out_size != 0u) {
            return A510_ABI_ERR_BAD_ARG;
        }
        struct NativeAdrenoAbiMetadata req;
        memcpy(&req, in_buf, sizeof(req));
        if (req.reserved != 0u || req.bytes > NativeAdrenoAbiMetadataBytes) return A510_ABI_ERR_BAD_ARG;
        A510ClientBo *bo = find_bo(s, req.handle);
        if (!bo) return A510_ABI_ERR_NOT_FOUND;
        bo->metadata_len = req.bytes;
        memcpy(bo->metadata, req.text, req.bytes);
        return A510_ABI_OK;
    }

    case NativeAdrenoMethodGetMetadata: {
        if (!in_buf || in_size != sizeof(struct NativeAdrenoAbiMetadata) ||
            !out_buf || out_size != sizeof(struct NativeAdrenoAbiMetadata)) {
            return A510_ABI_ERR_BAD_ARG;
        }
        struct NativeAdrenoAbiMetadata req, rep;
        memcpy(&req, in_buf, sizeof(req));
        if (req.reserved != 0u || req.bytes > NativeAdrenoAbiMetadataBytes) return A510_ABI_ERR_BAD_ARG;
        A510ClientBo *bo = find_bo(s, req.handle);
        if (!bo) return A510_ABI_ERR_NOT_FOUND;
        memset(&rep, 0, sizeof(rep));
        rep.handle = bo->handle;
        rep.bytes = (bo->metadata_len < req.bytes) ? bo->metadata_len : req.bytes;
        memcpy(rep.text, bo->metadata, rep.bytes);
        memcpy(out_buf, &rep, sizeof(rep));
        return A510_ABI_OK;
    }

    case NativeAdrenoMethodSetPriority: {
        if (!in_buf || in_size != sizeof(struct NativeAdrenoAbiPriority) || out_size != 0u) {
            return A510_ABI_ERR_BAD_ARG;
        }
        struct NativeAdrenoAbiPriority req;
        memcpy(&req, in_buf, sizeof(req));
        if (req.foreground > 5u || req.foreground == 3u || req.background > 5u) {
            return A510_ABI_ERR_BAD_ARG;
        }
        s->priority_fg = req.foreground;
        s->priority_bg = req.background;
        return A510_ABI_OK;
    }

    case NativeAdrenoMethodNote: {
        if (!in_buf || in_size != sizeof(struct NativeAdrenoAbiNote) || out_size != 0u) {
            return A510_ABI_ERR_BAD_ARG;
        }
        struct NativeAdrenoAbiNote req;
        memcpy(&req, in_buf, sizeof(req));
        if ((req.kind != NativeAdrenoNotePass && req.kind != NativeAdrenoNotePipeline) ||
            req.count > NativeAdrenoNoteWords) {
            return A510_ABI_ERR_BAD_ARG;
        }
        s->note_count++;
        return A510_ABI_OK;
    }

    default:
        return A510_ABI_ERR_UNSUPPORTED;
    }
}
