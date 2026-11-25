#!/usr/bin/env python3
"""Fase 0 verification checks for A510Metal:
1. Cross-check extracted Kenzo DTB JSON against Msm8956GpuPlatformRegs.h.
2. Verify NativeAdrenoA510HwInit.h was generated cleanly and contains valid register offsets & HWCG/PROTECT counts.
3. Verify NativeAdrenoA510ABI.h VA layout does not overlap GMEM or UCHE_TRAP_BASE and fits within 48-bit SMMUv2 VA.
"""

from __future__ import annotations

import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def parse_c_defines(header: Path) -> dict[str, int]:
    out: dict[str, int] = {}
    text = header.read_text(encoding="utf-8")
    for m in re.finditer(r"^#define\s+([A-Z0-9_]+)\s+(0x[0-9a-fA-F]+|\d+)[uUlL]*\b", text, re.M):
        out[m.group(1)] = int(m.group(2), 0)
    return out


def main() -> int:
    dtb_json = ROOT / "docs/data/kenzo-gpu-dtb.json"
    plat_h = ROOT / "kernel/Msm8956GpuPlatformRegs.h"
    hwinit_h = ROOT / "kernel/NativeAdrenoA510HwInit.h"
    abi_h = ROOT / "kernel/NativeAdrenoA510ABI.h"

    for p in (dtb_json, plat_h, hwinit_h, abi_h):
        assert p.is_file(), f"Missing required Fase 0 artifact: {p}"

    nodes = {n["path"]: n for n in json.loads(dtb_json.read_text(encoding="utf-8"))}
    plat = parse_c_defines(plat_h)
    hwinit = parse_c_defines(hwinit_h)
    abi = parse_c_defines(abi_h)

    # 1. Cross-check DTB kgsl-3d0 against Msm8956GpuPlatformRegs.h
    kgsl = nodes["/soc/qcom,kgsl-3d0@01c00000"]["props"]
    assert int(kgsl["reg"][0], 16) == plat["MSM8956_GPU_REG_PA"]
    assert int(kgsl["reg"][1], 16) == plat["MSM8956_GPU_REG_SIZE"]
    assert int(kgsl["reg"][2], 16) == plat["MSM8956_GPU_SHADER_PA"]
    assert int(kgsl["reg"][3], 16) == plat["MSM8956_GPU_SHADER_SIZE"]
    assert int(kgsl["interrupts"][1], 16) == plat["MSM8956_GPU_GIC_SPI"]
    assert plat["MSM8956_GPU_GIC_SPI"] + 32 == plat["MSM8956_GPU_GIC_INTID"]
    chipid = int(kgsl["qcom,chipid"].split()[0], 16)
    assert chipid == hwinit["A510_CHIP_ID_EXPECTED"] == 0x05010000

    # 2. Cross-check DTB gfx_iommu (SMMUv2) & context banks
    iommu = nodes["/soc/qcom,iommu@1f00000"]
    assert int(iommu["props"]["reg"][0], 16) == plat["MSM8956_GFX_SMMU_PA"]
    cb_map = {c["props"]["label"]: int(c["props"]["reg"][0], 16) for c in iommu["children"]}
    assert cb_map["gfx3d_user"] == plat["MSM8956_GFX_SMMU_CB0_USER_PA"]
    assert cb_map["gfx3d_secure"] == plat["MSM8956_GFX_SMMU_CB1_SEC_PA"]
    assert cb_map["gfx3d_priv"] == plat["MSM8956_GFX_SMMU_CB2_PRIV_PA"]

    # 3. Cross-check Oxili GDSCs against GCC base + offset
    gx_pa = int(nodes["/soc/qcom,gdsc@185901c"]["props"]["reg"][0], 16)
    cx_pa = int(nodes["/soc/qcom,gdsc@185904c"]["props"]["reg"][0], 16)
    assert plat["MSM8956_GCC_PA"] + plat["GCC_OXILI_GX_GDSCR"] == gx_pa
    assert plat["MSM8956_GCC_PA"] + plat["GCC_OXILI_CX_GDSCR"] == cx_pa

    # 4. Verify NativeAdrenoA510HwInit.h contents
    assert hwinit["NATIVE_ADRENO_A510_HWCG_COUNT"] >= 40
    assert hwinit["NATIVE_ADRENO_A510_PROTECT_COUNT"] == 18
    assert hwinit["A510_RBBM_STATUS"] == 0x004F5
    assert hwinit["A510_RBBM_ALWAYSON_COUNTER_LO"] == 0x004D2
    assert hwinit["A510_RBBM_ALWAYSON_COUNTER_HI"] == 0x004D3
    assert hwinit["A510_UCHE_GMEM_RANGE_MIN_HI"] == hwinit["A510_UCHE_GMEM_RANGE_MIN_LO"] + 1
    assert hwinit["A510_UCHE_TRAP_BASE_HI"] == hwinit["A510_UCHE_TRAP_BASE_LO"] + 1

    # 5. Verify GPU VA aperture invariants
    gmem_end = hwinit["A510_GMEM_BASE"] + hwinit["A510_GMEM_BYTES"]
    va_start = abi["A510_CLIENT_VA_START"]
    va_end = va_start + abi["A510_CLIENT_VA_SIZE"]
    trap = abi["A510_UCHE_TRAP_BASE_IOVA"]
    assert gmem_end <= trap < va_start, "VA aperture overlaps GMEM or UCHE trap"
    assert va_end <= (1 << abi["A510_SMMU_INPUT_BITS"]), "VA aperture exceeds SMMU input bits"
    assert (va_start & 0xFFF) == 0 and (abi["A510_CLIENT_VA_SIZE"] & 0xFFF) == 0

    print(
        f"PASS: Fase 0 checks green — chip_id=0x{chipid:08x}, "
        f"HWCG={hwinit['NATIVE_ADRENO_A510_HWCG_COUNT']}, "
        f"PROTECT={hwinit['NATIVE_ADRENO_A510_PROTECT_COUNT']}, "
        f"SMMU_CB0=0x{cb_map['gfx3d_user']:08x}, "
        f"VA=[0x{va_start:x}..0x{va_end:x})"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
