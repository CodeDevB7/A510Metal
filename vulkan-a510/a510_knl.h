/* SPDX-License-Identifier: MIT */
#ifndef A510_KNL_H
#define A510_KNL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../kernel/NativeAdrenoABI_v2.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Transport abstraction for userspace libvulkan_a510 -> kernel NativeAdrenoABI v2.
 * On Darwin/iPadOS this binds to IOKit IOConnectCallStructMethod + IOConnectMapMemory64;
 * on host tests this binds directly to a510_dispatch_call(). */
typedef struct {
    void *ctx;
    int (*call_struct)(void *ctx,
                       uint32_t method,
                       const void *in_buf,
                       size_t in_size,
                       void *out_buf,
                       size_t out_size);
    void *(*map_token)(void *ctx, uint32_t token, uint64_t bytes);
    void (*unmap_token)(void *ctx, uint32_t token, void *ptr, uint64_t bytes);
    const void *(*map_status_page)(void *ctx, uint64_t bytes);
    void (*unmap_status_page)(void *ctx, const void *ptr, uint64_t bytes);
} A510KnlTransport;

typedef struct {
    A510KnlTransport transport;
    struct NativeAdrenoAbiParams params;
    struct NativeAdrenoAbiDeviceInfo info;
    const volatile struct NativeAdrenoSharedStatus *status_page;
    uint64_t va_cursor;
    uint64_t va_end;
} A510KnlDevice;

typedef struct {
    uint64_t handle;
    uint64_t iova;
    uint64_t bytes;
    uint32_t cpu_token;
    void *cpu_ptr;
    bool imported;
} A510KnlBo;

int a510_knl_open(A510KnlDevice *dev, const A510KnlTransport *transport);
void a510_knl_close(A510KnlDevice *dev);
bool a510_knl_poll_status_retired(const A510KnlDevice *dev,
                                  uint32_t *out_retired,
                                  uint32_t *out_faults);
bool a510_knl_query_memory_pressure(A510KnlDevice *dev);
int a510_knl_bo_alloc(A510KnlDevice *dev,
                      uint64_t bytes,
                      uint32_t align_log2,
                      bool writeback,
                      A510KnlBo *out_bo);
int a510_knl_bo_import_host(A510KnlDevice *dev,
                            void *host_ptr,
                            uint64_t bytes,
                            A510KnlBo *out_bo);
int a510_knl_bo_cpu_map(A510KnlDevice *dev, A510KnlBo *bo);
int a510_knl_bo_free(A510KnlDevice *dev, A510KnlBo *bo);
typedef struct {
    const A510KnlBo *bo;
    uint64_t offset_bytes;
    uint64_t size_bytes;
} A510KnlIbSlice;

typedef struct {
    uint64_t handle;
    uint32_t mode; /* NativeAdrenoScopedImportRead | ScanoutWrite | ReadWrite */
} A510KnlScopedImport;

int a510_knl_submit_ibs(A510KnlDevice *dev,
                        uint64_t queue,
                        const A510KnlIbSlice *slices,
                        size_t slice_count,
                        uint64_t *out_fence);
int a510_knl_submit_ibs_scoped(A510KnlDevice *dev,
                               uint64_t queue,
                               const A510KnlIbSlice *slices,
                               size_t slice_count,
                               const A510KnlScopedImport *imports,
                               size_t import_count,
                               uint64_t *out_fence);
int a510_knl_submit_ib(A510KnlDevice *dev,
                       uint64_t queue,
                       const A510KnlBo *ib_bo,
                       uint64_t offset_bytes,
                       uint64_t size_bytes,
                       uint64_t *out_fence);
int a510_knl_wait_fence(A510KnlDevice *dev, uint64_t fence, uint64_t timeout_ns);
int a510_knl_get_timestamp(A510KnlDevice *dev, uint64_t *out_ticks);
int a510_knl_note(A510KnlDevice *dev, uint32_t kind, const uint32_t *words, uint32_t count);
int a510_knl_report_text(A510KnlDevice *dev, const char *text);

#ifdef __cplusplus
}
#endif

#endif
