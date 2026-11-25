/* SPDX-License-Identifier: MIT */
#include "a510_compute_pm4.h"
#include "a510_compute_regs.h"
#include "../kernel/NativeAdrenoA510PM4.h"

#define A510_REGID_INVALID 0xfcu /* regid(63, 0) in Mesa ir3 */

static bool ib_reserve(A510IbWriter *ib, size_t n) {
    return ib && ib->words && (n <= ib->capacity - ib->count);
}

static inline void ib_push(A510IbWriter *ib, uint32_t word) {
    ib->words[ib->count++] = word;
}

static inline void ib_pkt4(A510IbWriter *ib, uint32_t reg, uint32_t cnt) {
    ib_push(ib, a510_pm4_type4_header(reg, cnt));
}

static inline void ib_pkt7(A510IbWriter *ib, uint32_t op, uint32_t cnt) {
    ib_push(ib, a510_pm4_type7_header(op, cnt));
}

bool a510_emit_compute_program(A510IbWriter *ib, const A510ComputeProgramDesc *prog) {
    if (!ib || !prog || prog->shader_iova == 0u || (prog->constlen_vec4 % 4u) != 0u) {
        return false;
    }
    /* Exact dword count emitted below: 2 + 2 + 2 + 2 + 2 + 2 + 3 + 3 + 2 + 3 = 23 dwords */
    if (!ib_reserve(ib, 23u)) {
        return false;
    }

    uint32_t thrsz = prog->double_threadsize ? A510_THREADSIZE_FOUR_QUADS : A510_THREADSIZE_TWO_QUADS;
    uint32_t instrlen = (prog->instrlen_blocks > 32u) ? 0u : prog->instrlen_blocks;
    uint32_t constlen = prog->constlen_vec4 / 4u;

    /* Mirrors Mesa fd5_compute.c cs_program_emit() verbatim */
    ib_pkt4(ib, REG_A510_SP_SP_CNTL, 1u);
    ib_push(ib, 0x00000000u);

    ib_pkt4(ib, REG_A510_HLSQ_CONTROL_0_REG, 1u);
    ib_push(ib, A510_HLSQ_CONTROL_0_REG_FSTHREADSIZE_VAL(A510_THREADSIZE_TWO_QUADS) |
                A510_HLSQ_CONTROL_0_REG_CSTHREADSIZE_VAL(thrsz) |
                0x00000880u);

    ib_pkt4(ib, REG_A510_SP_CS_CTRL_REG0, 1u);
    ib_push(ib, A510_SP_CS_CTRL_REG0_THREADSIZE_VAL(thrsz) |
                A510_SP_CS_CTRL_REG0_HALFREGFOOTPRINT(prog->max_half_reg + 1u) |
                A510_SP_CS_CTRL_REG0_FULLREGFOOTPRINT(prog->max_full_reg + 1u) |
                A510_SP_CS_CTRL_REG0_BRANCHSTACK(prog->branchstack) |
                ((instrlen != 0u) ? A510_SP_CS_CTRL_REG0_BUFFER : 0u) |
                0x2u);

    ib_pkt4(ib, REG_A510_HLSQ_CS_CONFIG, 1u);
    ib_push(ib, A510_HLSQ_CS_CONFIG_CONSTOBJECTOFFSET(0u) |
                A510_HLSQ_CS_CONFIG_SHADEROBJOFFSET(0u) |
                A510_HLSQ_CS_CONFIG_ENABLED);

    ib_pkt4(ib, REG_A510_HLSQ_CS_CNTL, 1u);
    ib_push(ib, A510_HLSQ_CS_CNTL_INSTRLEN(instrlen) |
                (prog->has_ssbo ? A510_HLSQ_CS_CNTL_SSBO_ENABLE : 0u));

    ib_pkt4(ib, REG_A510_SP_CS_CONFIG, 1u);
    ib_push(ib, A510_SP_CS_CONFIG_CONSTOBJECTOFFSET(0u) |
                A510_SP_CS_CONFIG_SHADEROBJOFFSET(0u) |
                A510_SP_CS_CONFIG_ENABLED);

    ib_pkt4(ib, REG_A510_HLSQ_CS_CONSTLEN, 2u);
    ib_push(ib, constlen);
    ib_push(ib, instrlen);

    ib_pkt4(ib, REG_A510_SP_CS_OBJ_START_LO, 2u);
    ib_push(ib, (uint32_t)(prog->shader_iova & 0xffffffffu));
    ib_push(ib, (uint32_t)(prog->shader_iova >> 32));

    ib_pkt4(ib, REG_A510_HLSQ_UPDATE_CNTL, 1u);
    ib_push(ib, 0x01f00000u);

    ib_pkt4(ib, REG_A510_HLSQ_CS_CNTL_0, 2u);
    ib_push(ib, A510_HLSQ_CS_CNTL_0_WGIDCONSTID(prog->wgid_constid) |
                A510_HLSQ_CS_CNTL_0_UNK0(A510_REGID_INVALID) |
                A510_HLSQ_CS_CNTL_0_UNK1(A510_REGID_INVALID) |
                A510_HLSQ_CS_CNTL_0_LOCALIDREGID(prog->local_id_regid));
    ib_push(ib, 0x1u);

    return true;
}

static bool emit_ndrange(A510IbWriter *ib, const A510ComputeDispatchDesc *disp) {
    if (!disp || disp->local_size[0] == 0u || disp->local_size[1] == 0u || disp->local_size[2] == 0u) {
        return false;
    }
    if (disp->local_size[0] > 1024u || disp->local_size[1] > 1024u || disp->local_size[2] > 1024u) {
        return false;
    }
    uint32_t work_dim = disp->work_dim ? disp->work_dim : 3u;
    if (work_dim > 3u) return false;

    /* 8 dwords (NDRANGE_0..6) + 4 dwords (KERNEL_GROUP_X..Z) = 12 dwords */
    if (!ib_reserve(ib, 12u)) {
        return false;
    }

    ib_pkt4(ib, REG_A510_HLSQ_CS_NDRANGE_0, 7u);
    ib_push(ib, A510_HLSQ_CS_NDRANGE_0_KERNELDIM(work_dim) |
                A510_HLSQ_CS_NDRANGE_0_LOCALSIZEX(disp->local_size[0] - 1u) |
                A510_HLSQ_CS_NDRANGE_0_LOCALSIZEY(disp->local_size[1] - 1u) |
                A510_HLSQ_CS_NDRANGE_0_LOCALSIZEZ(disp->local_size[2] - 1u));
    ib_push(ib, A510_HLSQ_CS_NDRANGE_1_GLOBALSIZE_X(disp->local_size[0] * disp->num_groups[0]));
    ib_push(ib, 0u);
    ib_push(ib, A510_HLSQ_CS_NDRANGE_3_GLOBALSIZE_Y(disp->local_size[1] * disp->num_groups[1]));
    ib_push(ib, 0u);
    ib_push(ib, A510_HLSQ_CS_NDRANGE_5_GLOBALSIZE_Z(disp->local_size[2] * disp->num_groups[2]));
    ib_push(ib, 0u);

    ib_pkt4(ib, REG_A510_HLSQ_CS_KERNEL_GROUP_X, 3u);
    ib_push(ib, 1u);
    ib_push(ib, 1u);
    ib_push(ib, 1u);
    return true;
}

bool a510_emit_compute_dispatch(A510IbWriter *ib, const A510ComputeDispatchDesc *disp) {
    if (!ib || !disp || !ib_reserve(ib, 17u)) {
        return false;
    }
    if (!emit_ndrange(ib, disp)) {
        return false;
    }
    ib_pkt7(ib, A510_CP_EXEC_CS, 4u);
    ib_push(ib, 0x00000000u);
    ib_push(ib, disp->num_groups[0]);
    ib_push(ib, disp->num_groups[1]);
    ib_push(ib, disp->num_groups[2]);
    return true;
}

bool a510_emit_compute_dispatch_indirect(A510IbWriter *ib,
                                         const A510ComputeDispatchDesc *disp,
                                         uint64_t indirect_iova) {
    if (!ib || !disp || indirect_iova == 0u || (indirect_iova & 3u) != 0u || !ib_reserve(ib, 17u)) {
        return false;
    }
    if (!emit_ndrange(ib, disp)) {
        return false;
    }
    ib_pkt7(ib, A510_CP_EXEC_CS_INDIRECT, 4u);
    ib_push(ib, 0x00000000u);
    ib_push(ib, (uint32_t)(indirect_iova & 0xffffffffu));
    ib_push(ib, (uint32_t)(indirect_iova >> 32));
    ib_push(ib, ((disp->local_size[0] - 1u) & 0x3ffu) |
                (((disp->local_size[1] - 1u) & 0x3ffu) << 10u) |
                (((disp->local_size[2] - 1u) & 0x3ffu) << 20u));
    return true;
}
