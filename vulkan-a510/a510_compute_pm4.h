/* SPDX-License-Identifier: MIT */
#ifndef A510_COMPUTE_PM4_H
#define A510_COMPUTE_PM4_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t *words;
    size_t capacity;
    size_t count;
} A510IbWriter;

/* Parameters mirroring Mesa fd5_compute.c cs_program_emit() */
typedef struct {
    uint64_t shader_iova;          /* GPU VA of compiled ir3 gen5 compute binary */
    uint32_t instrlen_blocks;      /* shader size in 16-instruction (128-byte) blocks; >32 disables preload */
    uint32_t constlen_vec4;        /* constant register footprint in vec4 units (multiple of 4) */
    uint32_t max_full_reg;         /* ir3_info::max_reg (or 0xff -> 0 footprint) */
    uint32_t max_half_reg;         /* ir3_info::max_half_reg */
    uint32_t branchstack;          /* ir3_shader_branchstack_hw(v) */
    uint8_t local_id_regid;        /* regid for SYSTEM_VALUE_LOCAL_INVOCATION_ID (0xfc if unused) */
    uint8_t wgid_constid;          /* const regid for SYSTEM_VALUE_WORKGROUP_ID (0xfc if unused) */
    bool double_threadsize;        /* false = TWO_QUADS, true = FOUR_QUADS */
    bool has_ssbo;
} A510ComputeProgramDesc;

/* Parameters mirroring Mesa fd5_compute.c fd5_launch_grid() */
typedef struct {
    uint32_t work_dim;             /* 1..3 (defaults to 3 if 0) */
    uint32_t local_size[3];        /* workgroup size X,Y,Z (each >= 1) */
    uint32_t num_groups[3];        /* dispatch group count X,Y,Z */
} A510ComputeDispatchDesc;

static inline void a510_ib_writer_init(A510IbWriter *w, uint32_t *buf, size_t capacity_dwords) {
    w->words = buf;
    w->capacity = capacity_dwords;
    w->count = 0u;
}

/* Emit Adreno 510 compute shader state registers (fd5_compute.c cs_program_emit). */
bool a510_emit_compute_program(A510IbWriter *ib, const A510ComputeProgramDesc *prog);

/* Emit Adreno 510 NDRANGE + CP_EXEC_CS dispatch packets (fd5_compute.c fd5_launch_grid). */
bool a510_emit_compute_dispatch(A510IbWriter *ib, const A510ComputeDispatchDesc *disp);

/* Emit Adreno 510 indirect compute dispatch (CP_EXEC_CS_INDIRECT). */
bool a510_emit_compute_dispatch_indirect(A510IbWriter *ib,
                                         const A510ComputeDispatchDesc *disp,
                                         uint64_t indirect_iova);

#ifdef __cplusplus
}
#endif

#endif
