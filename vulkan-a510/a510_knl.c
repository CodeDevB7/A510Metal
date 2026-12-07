/* SPDX-License-Identifier: MIT */
#include "a510_knl.h"

#include <string.h>

static uint64_t align_up(uint64_t v, uint64_t align) {
    return (v + align - 1ull) & ~(align - 1ull);
}

static bool alloc_va(A510KnlDevice *dev, uint64_t bytes, uint64_t align, uint64_t *out_iova) {
    uint64_t addr = align_up(dev->va_cursor, align);
    if (addr < dev->va_cursor || addr > dev->va_end || bytes > dev->va_end - addr) {
        return false;
    }
    dev->va_cursor = addr + bytes;
    *out_iova = addr;
    return true;
}

int a510_knl_open(A510KnlDevice *dev, const A510KnlTransport *transport) {
    if (!dev || !transport || !transport->call_struct) {
        return -1;
    }
    memset(dev, 0, sizeof(*dev));
    dev->transport = *transport;

    if (dev->transport.call_struct(dev->transport.ctx, NativeAdrenoMethodQuery,
                                   NULL, 0u, &dev->params, sizeof(dev->params)) != 0) {
        return -2;
    }
    if (dev->params.abi_version != NativeAdrenoAbiVersion) {
        return -3;
    }
    if (dev->transport.call_struct(dev->transport.ctx, NativeAdrenoMethodGetDeviceInfo,
                                   NULL, 0u, &dev->info, sizeof(dev->info)) != 0) {
        return -4;
    }
    if ((dev->info.flags & NativeAdrenoDeviceClientIova) != 0u) {
        if (dev->info.va_size == 0u) {
            return -5;
        }
        dev->va_cursor = dev->info.va_start;
        dev->va_end = dev->info.va_start + dev->info.va_size;
    }
    return 0;
}

int a510_knl_bo_alloc(A510KnlDevice *dev,
                      uint64_t bytes,
                      uint32_t align_log2,
                      bool writeback,
                      A510KnlBo *out_bo) {
    if (!dev || !out_bo || bytes == 0u || align_log2 < 12u || align_log2 > 24u) {
        return -1;
    }
    uint64_t aligned_bytes = align_up(bytes, 4096ull);
    uint64_t iova = 0u;
    if ((dev->info.flags & NativeAdrenoDeviceClientIova) != 0u) {
        if (!alloc_va(dev, aligned_bytes, 1ull << align_log2, &iova)) {
            return -2;
        }
    }

    struct NativeAdrenoAbiBoAlloc alloc_req = {
        .bytes = aligned_bytes,
        .align_log2 = align_log2,
        .contiguous = ((dev->info.flags & NativeAdrenoDeviceClientIova) == 0u) ? 1u : 0u,
    };
    struct NativeAdrenoAbiBoAllocReply alloc_rep = {0};
    if (dev->transport.call_struct(dev->transport.ctx, NativeAdrenoMethodBoAlloc,
                                   &alloc_req, sizeof(alloc_req), &alloc_rep, sizeof(alloc_rep)) != 0) {
        return -3;
    }

    struct NativeAdrenoAbiBoMap map_req = {
        .handle = alloc_rep.handle,
        .iova = iova,
        .permissions = 3u, /* read | write */
        .writeback = writeback ? 1u : 0u,
        .shareability = writeback ? 3u : 2u,
        .reserved = 0u,
    };
    struct NativeAdrenoAbiBoMapReply map_rep = {0};
    if (dev->transport.call_struct(dev->transport.ctx, NativeAdrenoMethodBoMap,
                                   &map_req, sizeof(map_req), &map_rep, sizeof(map_rep)) != 0) {
        struct NativeAdrenoAbiBoFree free_req = {.handle = alloc_rep.handle};
        (void)dev->transport.call_struct(dev->transport.ctx, NativeAdrenoMethodBoFree,
                                         &free_req, sizeof(free_req), NULL, 0u);
        return -4;
    }

    memset(out_bo, 0, sizeof(*out_bo));
    out_bo->handle = alloc_rep.handle;
    out_bo->iova = map_rep.iova;
    out_bo->bytes = aligned_bytes;
    out_bo->imported = false;
    return 0;
}

int a510_knl_bo_import_host(A510KnlDevice *dev,
                            void *host_ptr,
                            uint64_t bytes,
                            A510KnlBo *out_bo) {
    if (!dev || !out_bo || !host_ptr || bytes == 0u ||
        ((uintptr_t)host_ptr & 0xfffu) != 0u || (bytes & 0xfffu) != 0u) {
        return -1;
    }
    if ((dev->params.flags & NativeAdrenoParamsHostImport) == 0u) {
        return -2;
    }
    uint64_t iova = 0u;
    if ((dev->info.flags & NativeAdrenoDeviceClientIova) != 0u) {
        if (!alloc_va(dev, bytes, 4096ull, &iova)) {
            return -3;
        }
    }

    struct NativeAdrenoAbiBoImport imp_req = {
        .address = (uint64_t)(uintptr_t)host_ptr,
        .bytes = bytes,
    };
    struct NativeAdrenoAbiBoAllocReply imp_rep = {0};
    if (dev->transport.call_struct(dev->transport.ctx, NativeAdrenoMethodBoImport,
                                   &imp_req, sizeof(imp_req), &imp_rep, sizeof(imp_rep)) != 0) {
        return -4;
    }

    struct NativeAdrenoAbiBoMap map_req = {
        .handle = imp_rep.handle,
        .iova = iova,
        .permissions = 3u,
        .writeback = 0u, /* non-cacheable for imported host pages per ABI */
        .shareability = 2u,
        .reserved = 0u,
    };
    struct NativeAdrenoAbiBoMapReply map_rep = {0};
    if (dev->transport.call_struct(dev->transport.ctx, NativeAdrenoMethodBoMap,
                                   &map_req, sizeof(map_req), &map_rep, sizeof(map_rep)) != 0) {
        struct NativeAdrenoAbiBoFree free_req = {.handle = imp_rep.handle};
        (void)dev->transport.call_struct(dev->transport.ctx, NativeAdrenoMethodBoFree,
                                         &free_req, sizeof(free_req), NULL, 0u);
        return -5;
    }

    memset(out_bo, 0, sizeof(*out_bo));
    out_bo->handle = imp_rep.handle;
    out_bo->iova = map_rep.iova;
    out_bo->bytes = bytes;
    out_bo->cpu_ptr = host_ptr;
    out_bo->imported = true;
    return 0;
}

int a510_knl_bo_cpu_map(A510KnlDevice *dev, A510KnlBo *bo) {
    if (!dev || !bo || bo->handle == 0u || bo->imported || !dev->transport.map_token) {
        return -1;
    }
    if (bo->cpu_ptr != NULL) {
        return 0;
    }
    struct NativeAdrenoAbiBoCpuMap req = {.handle = bo->handle};
    struct NativeAdrenoAbiBoCpuMapReply rep = {0};
    if (dev->transport.call_struct(dev->transport.ctx, NativeAdrenoMethodBoCpuMap,
                                   &req, sizeof(req), &rep, sizeof(rep)) != 0) {
        return -2;
    }
    void *ptr = dev->transport.map_token(dev->transport.ctx, rep.token, rep.bytes);
    if (!ptr) {
        struct NativeAdrenoAbiBoCpuUnmap ureq = {.handle = bo->handle, .token = rep.token, .reserved = 0u};
        (void)dev->transport.call_struct(dev->transport.ctx, NativeAdrenoMethodBoCpuUnmap,
                                         &ureq, sizeof(ureq), NULL, 0u);
        return -3;
    }
    bo->cpu_token = rep.token;
    bo->cpu_ptr = ptr;
    return 0;
}

int a510_knl_bo_free(A510KnlDevice *dev, A510KnlBo *bo) {
    if (!dev || !bo || bo->handle == 0u) {
        return -1;
    }
    if (!bo->imported && bo->cpu_ptr != NULL && bo->cpu_token != 0u) {
        if (dev->transport.unmap_token) {
            dev->transport.unmap_token(dev->transport.ctx, bo->cpu_token, bo->cpu_ptr, bo->bytes);
        }
        struct NativeAdrenoAbiBoCpuUnmap ureq = {.handle = bo->handle, .token = bo->cpu_token, .reserved = 0u};
        (void)dev->transport.call_struct(dev->transport.ctx, NativeAdrenoMethodBoCpuUnmap,
                                         &ureq, sizeof(ureq), NULL, 0u);
    }
    struct NativeAdrenoAbiBoFree req = {.handle = bo->handle};
    int rc = dev->transport.call_struct(dev->transport.ctx, NativeAdrenoMethodBoFree,
                                        &req, sizeof(req), NULL, 0u);
    memset(bo, 0, sizeof(*bo));
    return rc;
}

int a510_knl_submit_ibs(A510KnlDevice *dev,
                        uint64_t queue,
                        const A510KnlIbSlice *slices,
                        size_t slice_count,
                        uint64_t *out_fence) {
    if (!dev || !slices || slice_count == 0u || slice_count > NativeAdrenoAbiMaxBuffers) {
        return -1;
    }
    struct NativeAdrenoAbiSubmit req;
    memset(&req, 0, sizeof(req));
    req.buffer_count = (uint32_t)slice_count;
    req.queue = queue;
    for (size_t i = 0u; i < slice_count; ++i) {
        const A510KnlBo *bo = slices[i].bo;
        if (!bo || bo->handle == 0u || slices[i].size_bytes == 0u ||
            (slices[i].offset_bytes & 3u) != 0u || (slices[i].size_bytes & 3u) != 0u ||
            slices[i].offset_bytes > bo->bytes ||
            slices[i].size_bytes > bo->bytes - slices[i].offset_bytes) {
            return -1;
        }
        req.buffers[i].handle = bo->handle;
        req.buffers[i].iova = bo->iova + slices[i].offset_bytes;
        req.buffers[i].bytes = slices[i].size_bytes;
    }
    struct NativeAdrenoAbiSubmitReply rep = {0};
    if (dev->transport.call_struct(dev->transport.ctx, NativeAdrenoMethodSubmit,
                                   &req, sizeof(req), &rep, sizeof(rep)) != 0) {
        return -2;
    }
    if (out_fence) {
        *out_fence = rep.fence;
    }
    return 0;
}

int a510_knl_submit_ib(A510KnlDevice *dev,
                       uint64_t queue,
                       const A510KnlBo *ib_bo,
                       uint64_t offset_bytes,
                       uint64_t size_bytes,
                       uint64_t *out_fence) {
    A510KnlIbSlice s = {ib_bo, offset_bytes, size_bytes};
    return a510_knl_submit_ibs(dev, queue, &s, 1u, out_fence);
}

int a510_knl_wait_fence(A510KnlDevice *dev, uint64_t fence, uint64_t timeout_ns) {
    if (!dev || fence == 0u) return -1;
    struct NativeAdrenoAbiWaitFence req = {.fence = fence, .timeout_ns = timeout_ns};
    return dev->transport.call_struct(dev->transport.ctx, NativeAdrenoMethodWaitFence,
                                      &req, sizeof(req), NULL, 0u);
}

int a510_knl_get_timestamp(A510KnlDevice *dev, uint64_t *out_ticks) {
    if (!dev || !out_ticks) return -1;
    struct NativeAdrenoAbiTimestamp rep = {0};
    int rc = dev->transport.call_struct(dev->transport.ctx, NativeAdrenoMethodGetTimestamp,
                                        NULL, 0u, &rep, sizeof(rep));
    if (rc == 0) *out_ticks = rep.ticks;
    return rc;
}

int a510_knl_note(A510KnlDevice *dev, uint32_t kind, const uint32_t *words, uint32_t count) {
    if (!dev || count > NativeAdrenoNoteWords) return -1;
    struct NativeAdrenoAbiNote req;
    memset(&req, 0, sizeof(req));
    req.kind = kind;
    req.count = count;
    if (count > 0u && words) {
        memcpy(req.words, words, (size_t)count * sizeof(uint32_t));
    }
    return dev->transport.call_struct(dev->transport.ctx, NativeAdrenoMethodNote,
                                      &req, sizeof(req), NULL, 0u);
}

int a510_knl_report_text(A510KnlDevice *dev, const char *text) {
    if (!dev || !text || !text[0]) return -1;
    struct NativeAdrenoAbiMetadata req;
    memset(&req, 0, sizeof(req));
    size_t len = strlen(text);
    if (len > NativeAdrenoAbiMetadataBytes) len = NativeAdrenoAbiMetadataBytes;
    req.handle = 0ull;
    req.bytes = (uint32_t)len;
    memcpy(req.text, text, len);
    return dev->transport.call_struct(dev->transport.ctx, NativeAdrenoMethodSetMetadata,
                                      &req, sizeof(req), NULL, 0u);
}
