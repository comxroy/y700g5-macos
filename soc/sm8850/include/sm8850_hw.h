// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// sm8850_hw.h - SM8850 / SM8850P (kaanapali, Snapdragon 8 Elite Gen 5) hardware
// address baseline for Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur).
//
// Every constant below is cross-checked against:
//   upstream/tb323fu-linux/kernel/patches/0054-*.patch  (TB323FU board DTS)
//   upstream/UniXNU-pudding                              (dts/pudding.dts, porting.toml)
//   upstream/Mu-Silicium KaanapaliPkg.dsc.inc + Resources/DTBs/infiniti.dts
//   device/memory-map-baseline.txt
//
// Fixed names consumed by package/Baldur* (M2-CONTRACT section 2.2):
//   SM8850_GICD_BASE  SM8850_GICR_BASE  SM8850_GICR_STRIDE  SM8850_TLMM_BASE
//   SM8850_APPS_SMMU_BASE  SM8850_USB_DWC3_BASE  SM8850_USB_QSCRATCH_BASE
//   SM8850_UFS_HC_BASE  SM8850_UFS_PHY_BASE  SM8850_FB_BASE  SM8850_FB_SIZE
//   SM8850_FB_WIDTH  SM8850_FB_HEIGHT  SM8850_FB_STRIDE  SM8850_TIMEBASE_HZ
//   SM8850_VOL_UP_GPIO

#ifndef _SM8850_HW_H_
#define _SM8850_HW_H_

// ---- GICv3 (KaanapaliPkg.dsc.inc PcdGicDistributorBase/PcdGicRedistributorsBase) ----
#define SM8850_GICD_BASE        0x17000000ULL
#define SM8850_GICD_SIZE        0x00010000U
#define SM8850_GICR_BASE        0x17080000ULL
#define SM8850_GICR_SIZE        0x00200000U
#define SM8850_GICR_STRIDE      0x00040000U

// ---- TLMM (kaanapali.dtsi tlmm: pinctrl@f100000; real base is 0x0f100000) ----
#define SM8850_TLMM_BASE        0x0F100000ULL
#define SM8850_TLMM_SIZE        0x01000000U
#define SM8850_TLMM_IRQ         0xD0U
// Volume Up = TLMM GPIO 101, active low: 0x0F100000 + 101 * 0x1000 + 0x04.
#define SM8850_VOL_UP_GPIO      101U

// ---- APPS SMMU (apps-smmu@15000000, qcom,qsmmu-v500) ----
#define SM8850_APPS_SMMU_BASE   0x15000000ULL
#define SM8850_APPS_SMMU_SIZE   0x00200000U
#define SM8850_UFS_SMMU_SID     0x60U
#define SM8850_USB_SMMU_SID     0x40U

// ---- DWC3 USB (ssusb@a600000 dwc3@a600000; QSCRATCH at +0xf8800) ----
#define SM8850_USB_DWC3_BASE    0x0A600000ULL
#define SM8850_USB_DWC3_SIZE    0x0000E000U
#define SM8850_USB_QSCRATCH_BASE 0x0A6F8800ULL
#define SM8850_USB_QSCRATCH_SIZE 0x00000100U
#define SM8850_USB_GCC_BASE     0x00139000ULL
#define SM8850_USB_IRQ          133U

// ---- UFS 4.0 (ufs@1d84000 + phy@1d80000; GIC SPI 265) ----
#define SM8850_UFS_HC_BASE      0x01D84000ULL
#define SM8850_UFS_HC_SIZE      0x00003000U
#define SM8850_UFS_PHY_BASE     0x01D80000ULL
#define SM8850_UFS_PHY_SIZE     0x00002000U
#define SM8850_UFS_IRQ          265U

// ---- GCC / SPMI reference nodes ----
#define SM8850_GCC_BASE         0x00100000ULL
#define SM8850_GCC_SIZE         0x001F4200U
#define SM8850_SPMI_BUS_BASE    0x0C400000ULL
#define SM8850_SPMI_BUS_SIZE    0x00003000U

// ---- GOP splash framebuffer (simple-framebuffer, 1904x3040 a8r8g8b8) ----
#define SM8850_FB_BASE          0xFC800000ULL
#define SM8850_FB_SIZE          0x02B00000ULL
#define SM8850_FB_WIDTH         1904U
#define SM8850_FB_HEIGHT        3040U
#define SM8850_FB_STRIDE        7616U

// ---- Generic timer / Oryon SMP baseline ----
#define SM8850_TIMEBASE_HZ      19200000U
#define SM8850_CPU_COUNT        8U
#define SM8850_CPU_CLUSTER_E    6U
#define SM8850_CPU_CLUSTER_P    2U
#define SM8850_IPI_SGI          1U

#endif /* _SM8850_HW_H_ */
