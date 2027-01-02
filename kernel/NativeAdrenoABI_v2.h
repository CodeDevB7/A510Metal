/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_ABI_V2_H
#define NATIVE_ADRENO_ABI_V2_H
#include <stdint.h>

/* Binary-exact mirror of UniXNU's NativeAdrenoABI.h (version 2, synced with
 * UniXNU/Adreno740@9bf916094502 and CodeDevB7/UniXNU-kenzo) for standalone
 * A510Metal host/kernel/ICD builds. All struct sizes are checked at compile
 * time with _Static_assert / static_assert. */

enum {
    NativeAdrenoAbiVersion = 2,
    NativeAdrenoAbiMaxBuffers = 128,
    NativeAdrenoAbiScopedMaxBuffers = 160,
    NativeAdrenoMethodQuery = 1,
    NativeAdrenoMethodBoAlloc = 2,
    NativeAdrenoMethodBoMap = 3,
    NativeAdrenoMethodBoFree = 4,
    NativeAdrenoMethodSubmit = 5,
    NativeAdrenoMethodWaitFence = 6,
    NativeAdrenoMethodGetTimestamp = 7,
    NativeAdrenoMethodGetStatus = 8,
    NativeAdrenoMethodSetMetadata = 9,
    NativeAdrenoMethodGetMetadata = 10,
    NativeAdrenoMethodCreateQueue = 11,
    NativeAdrenoMethodCloseQueue = 12,
    NativeAdrenoMethodBoCpuMap = 13,
    NativeAdrenoMethodBoCpuUnmap = 14,
    NativeAdrenoMethodGetDeviceInfo = 15,
    NativeAdrenoMethodBoImport = 16,
    NativeAdrenoMethodSetPriority = 17,
    NativeAdrenoMethodNote = 18,
    NativeAdrenoMethodSubmitManifest = 19,
    NativeAdrenoMethodGetSurfaceGen = 20,
    NativeAdrenoMethodSubmitManifestFlex = 21,
    NativeAdrenoAbiMaxManifestAccesses = 40,
    NativeAdrenoAbiMaxManifestLegacyAccesses = 60,
    NativeAdrenoAbiMaxManifestFlexBuffers = 32,
    NativeAdrenoAbiMaxManifestFlexAccesses = 160,
    NativeAdrenoAbiMaxManifestFlexEntries = 168,
    NativeAdrenoAbiMaxManifestFlexWireBytes = 4080,
    NativeAdrenoAbiMetadataBytes = 64
};

struct NativeAdrenoAbiParams {
    uint32_t abi_version;
    uint32_t input_bits;
    uint32_t output_bits;
    uint32_t flags;
    uint64_t max_bo_bytes;
};

enum {
    NativeAdrenoParamsHostImport = 1,
    NativeAdrenoParamsOwnedCoherent = 2,
    NativeAdrenoParamsMemoryPressure = 4,
    NativeAdrenoParamsSubmitManifest = 8,
    NativeAdrenoParamsSubmitManifestSeed = 16,
    NativeAdrenoParamsStatusPage = 32,
    NativeAdrenoParamsSubmitManifestFlex = 64,
    NativeAdrenoParamsImportRwCoherent = 128,
    NativeAdrenoParamsImportUncachedProbe = 256,
    NativeAdrenoParamsScanoutCancelReturn = 512,
    NativeAdrenoParamsUbwcCompanionState = 4096
};

struct NativeAdrenoAbiBoAlloc {
    uint64_t bytes;
    uint32_t align_log2;
    uint32_t contiguous;
};

struct NativeAdrenoAbiBoAllocReply {
    uint64_t handle;
};

struct NativeAdrenoAbiBoImport {
    uint64_t address;
    uint64_t bytes;
};

struct NativeAdrenoAbiBoMap {
    uint64_t handle;
    uint64_t iova;
    uint32_t permissions;
    uint32_t writeback;
    uint32_t shareability;
    uint32_t reserved;
};

struct NativeAdrenoAbiBoMapReply {
    uint64_t iova;
};

struct NativeAdrenoAbiBoFree {
    uint64_t handle;
};

#define NativeAdrenoSubmitScopedImports      0x80000000u
#define NativeAdrenoSubmitScopedImportMask   0x0000ffffu
#define NativeAdrenoScopedImportRead         1u
#define NativeAdrenoScopedImportScanoutWrite 2u
#define NativeAdrenoScopedImportReadWrite    3u

struct NativeAdrenoAbiSubmitBuffer {
    uint64_t handle;
    uint64_t iova;
    uint64_t bytes;
};

struct NativeAdrenoAbiSubmit {
    uint32_t buffer_count;
    uint32_t reserved;
    uint64_t queue;
    uint64_t wait_fence;
    uint64_t wait_timeout_ns;
    struct NativeAdrenoAbiSubmitBuffer buffers[NativeAdrenoAbiMaxBuffers];
};

struct NativeAdrenoAbiSubmitScoped {
    uint32_t buffer_count;
    uint32_t reserved;
    uint64_t queue;
    uint64_t wait_fence;
    uint64_t wait_timeout_ns;
    struct NativeAdrenoAbiSubmitBuffer buffers[NativeAdrenoAbiScopedMaxBuffers];
};

struct NativeAdrenoAbiMetadata {
    uint64_t handle;
    uint32_t bytes;
    uint32_t reserved;
    char text[NativeAdrenoAbiMetadataBytes];
};

struct NativeAdrenoAbiSubmitReply {
    uint64_t fence;
};

struct NativeAdrenoAbiWaitFence {
    uint64_t fence;
    uint64_t timeout_ns;
};

struct NativeAdrenoAbiTimestamp {
    uint64_t ticks;
};

struct NativeAdrenoAbiBoCpuMap {
    uint64_t handle;
};

struct NativeAdrenoAbiBoCpuMapReply {
    uint32_t token;
    uint32_t reserved;
    uint64_t bytes;
};

struct NativeAdrenoAbiBoCpuUnmap {
    uint64_t handle;
    uint32_t token;
    uint32_t reserved;
};

struct NativeAdrenoAbiPriority {
    uint32_t foreground;
    uint32_t background;
};

enum { NativeAdrenoNoteWords = 30, NativeAdrenoNotePass = 1, NativeAdrenoNotePipeline = 2 };

struct NativeAdrenoAbiNote {
    uint32_t kind;
    uint32_t count;
    uint32_t words[NativeAdrenoNoteWords];
};

struct NativeAdrenoAbiQueue {
    uint64_t queue;
};

struct NativeAdrenoAbiQueueReply {
    uint64_t queue;
};

struct NativeAdrenoAbiStatus {
    uint64_t faults;
    uint64_t suspends;
};

enum {
    NativeAdrenoDeviceClientIova = 1,
    NativeAdrenoDeviceCachedCoherent = 2
};

struct NativeAdrenoAbiDeviceInfo {
    uint32_t chip_id;
    uint32_t gmem_bytes;
    uint64_t gmem_base;
    uint64_t uche_trap_base;
    uint64_t va_start;
    uint64_t va_size;
    uint32_t highest_bank_bit;
    uint32_t ubwc_swizzle;
    uint32_t macrotile_mode;
    uint32_t ubwc_version;
    uint32_t flags;
    uint32_t reserved;
};

enum {
    NativeAdrenoManifestFlagHasManifest   = 1u << 0,
    NativeAdrenoManifestFlagComplete      = 1u << 1,
    NativeAdrenoManifestFlagHasCpuTags    = 1u << 2,
    NativeAdrenoManifestFlagKnownMask     = 0x0000ff07u,
    NativeAdrenoManifestReasonShift       = 8,
    NativeAdrenoManifestReasonMask        = 0xffu,
    NativeAdrenoAccessFlagRead            = 1u << 30,
    NativeAdrenoAccessFlagWrite           = 1u << 31,
    NativeAdrenoAccessPageCountMask       = 0x3fffffffu
};

struct NativeAdrenoAbiSubmitAccessLegacy {
    uint64_t handle;
    uint32_t offset_pages;
    uint32_t pages_and_flags;
};

struct NativeAdrenoAbiSubmitAccess {
    uint64_t handle;
    uint32_t offset_pages;
    uint32_t pages_and_flags;
    uint64_t cpu_tag;
};

struct NativeAdrenoAbiSubmitManifest {
    struct NativeAdrenoAbiSubmit base;
    uint32_t manifest_flags;
    uint32_t access_count;
    uint64_t manifest_seq;
    struct NativeAdrenoAbiSubmitAccess accesses[NativeAdrenoAbiMaxManifestAccesses];
};

struct NativeAdrenoAbiSubmitManifestFlexHdr {
    uint32_t buffer_count;
    uint32_t access_count;
    uint32_t manifest_flags;
    uint32_t reserved;
    uint64_t queue;
    uint64_t wait_fence;
    uint64_t wait_timeout_ns;
    uint64_t manifest_seq;
};

struct NativeAdrenoAbiSurfaceGenQuery {
    uint64_t handle;
};

struct NativeAdrenoAbiSurfaceGenReply {
    uint64_t gen;
};

enum {
    NativeAdrenoStatusPageType   = 0x53544154u, /* 'STAT' for IOConnectMapMemory64 */
    NativeAdrenoStatusPageMagic  = 0x41445253u, /* 'ADRS' */
    NativeAdrenoStatusPageVer    = 1u,
    NativeAdrenoStatusIrqRetire  = 1u << 0,
    NativeAdrenoStatusPoisoned   = 1u << 1,
    NativeAdrenoStatusPreemption = 1u << 2
};

struct NativeAdrenoSharedStatus {
    uint32_t magic;
    uint32_t version;
    uint32_t seq;
    uint32_t flags;
    uint32_t submitted;
    uint32_t global_retired;
    uint32_t ring_retired[2];
    uint32_t fault_epoch;
    uint32_t suspends;
    uint32_t recovery_epoch;
    uint32_t reserved[5];
};

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct NativeAdrenoAbiDeviceInfo) == 64, "ABI device info layout");
_Static_assert(sizeof(struct NativeAdrenoAbiParams) == 24, "ABI params layout");
_Static_assert(sizeof(struct NativeAdrenoAbiBoAlloc) == 16, "ABI alloc layout");
_Static_assert(sizeof(struct NativeAdrenoAbiBoMap) == 32, "ABI map layout");
_Static_assert(sizeof(struct NativeAdrenoAbiBoImport) == 16, "ABI import layout");
_Static_assert(sizeof(struct NativeAdrenoAbiSubmitBuffer) == 24, "ABI buffer layout");
_Static_assert(sizeof(struct NativeAdrenoAbiSubmit) == 32 + 24 * NativeAdrenoAbiMaxBuffers, "ABI submit layout");
_Static_assert(sizeof(struct NativeAdrenoAbiSubmitScoped) == 32 + 24 * NativeAdrenoAbiScopedMaxBuffers, "ABI submit scoped layout");
_Static_assert(sizeof(struct NativeAdrenoAbiSubmitScoped) + 8 <= 4096, "ABI scoped submit plus tunnel header fits MIG inband");
_Static_assert(sizeof(struct NativeAdrenoAbiSubmitAccess) == 24, "ABI manifest access layout");
_Static_assert(sizeof(struct NativeAdrenoAbiSubmitAccessLegacy) == 16, "ABI legacy manifest access layout");
_Static_assert(sizeof(struct NativeAdrenoAbiSubmitManifest) == 4080, "ABI submit manifest layout");
_Static_assert(sizeof(struct NativeAdrenoAbiSubmitManifestFlexHdr) == 48, "ABI submit manifest flex hdr layout");
_Static_assert(sizeof(struct NativeAdrenoAbiSurfaceGenQuery) == 8, "ABI surface gen query layout");
_Static_assert(sizeof(struct NativeAdrenoAbiSurfaceGenReply) == 8, "ABI surface gen reply layout");
_Static_assert(sizeof(struct NativeAdrenoSharedStatus) == 64, "ABI shared status layout");
_Static_assert(sizeof(struct NativeAdrenoAbiBoCpuMap) == 8, "ABI cpu map layout");
_Static_assert(sizeof(struct NativeAdrenoAbiBoCpuMapReply) == 16, "ABI cpu map reply layout");
_Static_assert(sizeof(struct NativeAdrenoAbiBoCpuUnmap) == 16, "ABI cpu unmap layout");
_Static_assert(sizeof(struct NativeAdrenoAbiQueue) == 8, "ABI queue layout");
_Static_assert(sizeof(struct NativeAdrenoAbiQueueReply) == 8, "ABI queue reply layout");
_Static_assert(sizeof(struct NativeAdrenoAbiMetadata) == 80, "ABI metadata layout");
_Static_assert(sizeof(struct NativeAdrenoAbiWaitFence) == 16, "ABI wait layout");
_Static_assert(sizeof(struct NativeAdrenoAbiTimestamp) == 8, "ABI timestamp layout");
_Static_assert(sizeof(struct NativeAdrenoAbiStatus) == 16, "ABI status layout");
#endif

#endif
