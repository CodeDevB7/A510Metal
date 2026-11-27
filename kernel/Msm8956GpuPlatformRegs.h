/* SPDX-License-Identifier: MIT */
#ifndef MSM8956_GPU_PLATFORM_REGS_H
#define MSM8956_GPU_PLATFORM_REGS_H
#include <stdint.h>

/* Verified physical hardware addresses for Xiaomi Redmi Note 3 (kenzo) / MSM8956.
 * Sources:
 *   1. Live device dump: unixnu-kenzo/kenzo-dump/extracted_dtb_0.dtb, iomem.txt, interrupts.txt
 *   2. Mainline Linux:   drivers/clk/qcom/gcc-msm8976.c
 */

/* ---- Adreno 510 GPU (kgsl-3d0) ---- */
#define MSM8956_GPU_REG_PA           0x01c00000ull
#define MSM8956_GPU_REG_SIZE         0x00040000ull  /* 256 KiB: kgsl_3d0_reg_memory */
#define MSM8956_GPU_SHADER_PA        0x01c40000ull
#define MSM8956_GPU_SHADER_SIZE      0x00010000ull  /*  64 KiB: kgsl_3d0_shader_memory */
#define MSM8956_QFPROM_PA            0x000a0000ull
#define MSM8956_QFPROM_SIZE          0x00004800ull
#define MSM8956_GPU_GIC_SPI          33u            /* 0x21 -> GICv2 INTID 65 */
#define MSM8956_GPU_GIC_INTID        65u

/* ---- GPU SMMUv2 / ARM MMU-500 (gfx_iommu) ---- */
#define MSM8956_GFX_SMMU_PA          0x01f00000ull
#define MSM8956_GFX_SMMU_SIZE        0x00010000ull
#define MSM8956_GFX_SMMU_NS_SPI      43u            /* 0x2b -> INTID 75 (global_cfg_NS_irq) */
#define MSM8956_GFX_SMMU_S_SPI       42u            /* 0x2a -> INTID 74 (global_cfg_S_irq) */

/* Context banks under 0x01f00000 (4 KiB each): */
#define MSM8956_GFX_SMMU_CB0_USER_PA 0x01f08000ull  /* gfx3d_user   (NS): SID=0, mask=0x400, SPI 0xf0 */
#define MSM8956_GFX_SMMU_CB1_SEC_PA  0x01f09000ull  /* gfx3d_secure (S):  SID=2, mask=0x401, SPI 0xf1 */
#define MSM8956_GFX_SMMU_CB2_PRIV_PA 0x01f0a000ull  /* gfx3d_priv   (NS): SID=1, mask=0x400, SPI 0xf2 */
#define MSM8956_GFX_SMMU_CB_SIZE     0x00001000ull
#define MSM8956_GFX_SMMU_CB0_SPI     0xf0u          /* INTID 272 */
#define MSM8956_GFX_SMMU_CB2_SPI     0xf2u          /* INTID 274 */

/* ---- Global Clock Controller (GCC @ 0x01800000) ---- */
#define MSM8956_GCC_PA               0x01800000ull
#define MSM8956_GCC_SIZE             0x00080000ull

/* Oxili Power Domains (GDSCs) - offsets relative to MSM8956_GCC_PA */
#define GCC_OXILI_GX_GDSCR           0x5901cu       /* PA 0x0185901c; supply: vdd_gfx (PM8004 S5) */
#define GCC_OXILI_GX_CLAMP_IO_CTRL   0x5b00cu       /* PA 0x0185b00c; CLAMP_IO flag */
#define GCC_OXILI_CX_GDSCR           0x5904cu       /* PA 0x0185904c; VOTABLE */

#define GDSCR_SW_COLLAPSE_BIT        (1u << 0)
#define GDSCR_PWR_ON_BIT             (1u << 31)

/* Oxili / GFX3D Clocks - offsets relative to MSM8956_GCC_PA */
#define GCC_GFX3D_CMD_RCGR           0x59000u
#define GCC_GFX3D_CFG_RCGR           0x59004u
#define GCC_OXILI_GFX3D_CBCR         0x59020u       /* core_clk      (BIT(0) enable, BIT(31) CLK_OFF) */
#define GCC_OXILI_GMEM_CBCR          0x59024u       /* mem_clk       */
#define GCC_OXILI_AHB_CBCR           0x59028u       /* iface_clk     */
#define GCC_OXILI_TIMER_CBCR         0x59040u       /* rbbmtimer_clk (parent: XO 19.2 MHz) */
#define GCC_OXILI_AON_CBCR           0x59044u       /* aon_clk       */
#define GCC_BIMC_GFX_CBCR            0x59048u       /* mem_iface_clk */

/* APCS Voted SMMU Clocks (GCC_APCS_CLOCK_BRANCH_ENA_VOTE) — silicon-verified from stock Kenzo boot.img */
#define GCC_APCS_CLK_BRANCH_ENA_VOTE 0x4500cu
#define GCC_GFX_TCU_VOTE_BIT         (1u << 1)      /* halt_reg 0x12018 */
#define GCC_GFX_TBU_VOTE_BIT         (1u << 2)      /* halt_reg 0x12020 */
#define GCC_GFX_1_TBU_VOTE_BIT       (1u << 3)      /* halt_reg 0x12010 */
#define GCC_GTCU_AHB_VOTE_BIT        (1u << 10)     /* halt_reg 0x12034 */
#define GCC_APSS_TCU_VOTE_BIT        (1u << 13)     /* halt_reg 0x12044 */
#define GCC_SMMU_CFG_VOTE_BIT        (1u << 20)     /* halt_reg 0x1209c (REQUIRED iface_clk for 0x01F00000!) */

#define GCC_GFX_1_TBU_CBCR           0x12010u
#define GCC_GFX_TCU_CBCR             0x12018u
#define GCC_GFX_TBU_CBCR             0x12020u
#define GCC_GTCU_AHB_CBCR            0x12034u
#define GCC_APSS_TCU_CBCR            0x12044u
#define GCC_SMMU_CFG_CBCR            0x1209cu
#define GCC_OXILI_BCR                0x59014u
#define MSM8956_GFX_SMMU_SEC_ID      0x12u          /* qcom,iommu-secure-id for TZ_RESTORE_SEC_CFG (0x42000C02) */

#define CBCR_CLK_ENABLE_BIT          (1u << 0)
#define CBCR_CLK_OFF_BIT             (1u << 31)

/* ---- Memory Accelerator & PMIC Supply (vdd_gfx) ---- */
#define MSM8956_MEM_ACC_GFX_PA       0x01944130ull  /* bits [1:0]: 0 for corners 1..3, 1 for corners 4..9 */
#define MSM8956_CPR2_GFX_PA          0x00098000ull
#define MSM8956_SPMI_CORE_PA         0x0200f000ull
#define MSM8956_SPMI_CHNLS_PA        0x02400000ull
#define MSM8956_SPMI_OBSRVR_PA       0x02c00000ull
#define MSM8956_SPMI_CNFG_PA         0x0200a000ull
#define MSM8956_VDD_GFX_SPMI_SID     5u             /* PM8004 slave ID 5 */
#define MSM8956_VDD_GFX_SPMI_PERIPH  0x2000u        /* qpnp-regulator@2000 (pm8004_s5, 500..1165 mV) */

/* Safe initial OPP from Kenzo DTB qcom,gpu-speed-config@0 (pwrlevel 5 = 266.67 MHz, corner 3) */
#define MSM8956_GPU_INIT_FREQ_HZ     266666667u
#define MSM8956_GPU_MAX_FREQ_HZ      600000000u

/* Continuous splash framebuffer verified in unixnu-kenzo */
#define KENZO_SPLASH_FB_PA           0x83000000ull
#define KENZO_SPLASH_FB_SIZE         0x02800000ull  /* 40 MiB */
#define KENZO_DISPLAY_WIDTH          1080u
#define KENZO_DISPLAY_HEIGHT         1920u

#endif
