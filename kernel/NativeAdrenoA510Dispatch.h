/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_A510_DISPATCH_H
#define NATIVE_ADRENO_A510_DISPATCH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "Msm8956GpuSmmu.h"
#include "NativeAdrenoABI_v2.h"
#include "NativeAdrenoA510Core.h"

#ifdef __cplusplus
extern "C" {
#endif

#define A510_MAX_CLIENT_BOS    256u
#define A510_MAX_CLIENT_QUEUES 16u

typedef enum {
    A510_ABI_OK = 0,
    A510_ABI_ERR_BAD_ARG = -1,
    A510_ABI_ERR_NOMEM = -2,
    A510_ABI_ERR_NOT_FOUND = -3,
    A510_ABI_ERR_BUSY = -4,
    A510_ABI_ERR_UNSUPPORTED = -5,
    A510_ABI_ERR_TIMEOUT = -6,
    A510_ABI_ERR_HW = -7,
} A510AbiStatus;

typedef struct {
    void *ctx;
    /* Allocate/pin backing physical pages for a BO (returns 0 on success, fills pa_out[0..pages-1] and cpu_va). */
    int (*alloc_bo_pages)(void *ctx, size_t page_count, bool contiguous, uint64_t *pa_out, void **cpu_va_out);
    int (*import_host_pages)(void *ctx, uint64_t user_addr, size_t page_count, uint64_t *pa_out);
    void (*free_bo_pages)(void *ctx, void *cpu_va, const uint64_t *pas, size_t page_count, bool imported);
    /* Wait for hardware fence (timeout_ns == 0 polls once). Returns 0 if completed, -1 on timeout. */
    int (*wait_fence)(void *ctx, uint64_t fence, uint64_t timeout_ns);
    /* Read 64-bit GPU always-on counter ticks. */
    uint64_t (*read_timestamp)(void *ctx);
    void (*get_status)(void *ctx, uint64_t *faults, uint64_t *suspends);
} A510DispatchBackend;

typedef struct {
    bool in_use;
    bool imported;
    bool mapped;
    bool cpu_mapped;
    uint64_t handle;
    uint64_t bytes;
    size_t page_count;
    uint64_t iova;
    uint32_t cpu_map_token;
    void *cpu_va;
    uint64_t *pas;
    uint32_t metadata_len;
    char metadata[NativeAdrenoAbiMetadataBytes];
} A510ClientBo;

typedef struct {
    bool open;
    uint64_t id;
} A510ClientQueue;

typedef struct {
    A510DispatchBackend backend;
    const A510CoreOps *core_ops;
    A510Ring *ring;
    A510SmmuDomain *smmu;
    uint64_t next_handle;
    uint32_t next_token;
    uint64_t next_queue_id;
    uint32_t priority_fg;
    uint32_t priority_bg;
    uint64_t last_fence;
    uint64_t note_count;
    A510ClientBo bos[A510_MAX_CLIENT_BOS];
    A510ClientQueue queues[A510_MAX_CLIENT_QUEUES];
} A510ClientSession;

A510AbiStatus a510_session_init(A510ClientSession *s,
                                const A510DispatchBackend *backend,
                                const A510CoreOps *core_ops,
                                A510Ring *ring,
                                A510SmmuDomain *smmu);

void a510_session_destroy(A510ClientSession *s);

/* Dispatch one fixed-size NativeAdrenoABI v2 external method call. */
A510AbiStatus a510_dispatch_call(A510ClientSession *s,
                                 uint32_t method,
                                 const void *in_buf,
                                 size_t in_size,
                                 void *out_buf,
                                 size_t out_size);

/* Helper for host/IOKit clientMemoryForType lookup by token. */
void *a510_session_lookup_cpu_va(const A510ClientSession *s, uint32_t token, uint64_t *out_bytes);

#ifdef __cplusplus
}
#endif

#endif
