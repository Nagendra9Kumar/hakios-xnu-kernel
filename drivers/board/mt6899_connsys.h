/*
 * MediaTek MT6899 (POCO X8 Pro / klee) CONNSYS bring-up & read-only nvdata parser.
 *
 * Verified register-by-register against:
 *   - refs-micode/MTK_kernel_modules/connectivity/conninfra/conn_drv/connv2/platform/mt6899/
 *       mt6899_pos.c, mt6899_pos_gen.c, mt6899_pos_gen.h, mt6899_consys_reg.h,
 *       mt6899_consys_reg_offset.h, mt6899_atf.c, mt6899_emi.c, mt6899_pmic.c, CODA headers
 *   - refs-xaga/klee-hw-facts.md (live DT & /proc/iomem from klee)
 *   - refs-xaga/hakios.mt6895_connsys.c & hakios_mt6895_connsys_nvdata.h
 *
 * CRITICAL MT6899 vs MT6895 (xaga) DIFFERENCES VERIFIED IN SOURCE:
 *   1. INFRACFG_AO (0x10001000) sleep-protect bits changed:
 *        AP2CONN_AHB_TX: MT6895 INFRASYS_PROTECT_1 (+0xC50/C58/C5C) bit 12
 *                     -> MT6899 INFRASYS_PROTECT_0 (+0xC44/C48/C4C) bit 25
 *        CONN2AP_AXI_RX: MT6895 INFRASYS_PROTECT_0 (+0xC40/C48/C4C) bit 8
 *                     -> MT6899 INFRASYS_PROTECT_0 (+0xC44/C48/C4C) bit 26
 *        (AP2CONN_AHB_RX = MCU_CONNSYS_PROTECT_0 bit 0; CONN2AP_AXI_TX = bit 1 — same)
 *      NOTE: mt6899_consys_reg.c:137 has a stale pr_info string mentioning 0x1000_1C5C[12],
 *            but its actual read on line 134 uses INFRASYS_PROTECT_RDY_STA_0 (+0xC4C) bit 25.
 *   2. CONN_CFG IP_VERSION (0x18011000):
 *        MT6895 = 0x02050100 -> MT6899 = 0x02050403
 *   3. CONN2AP_REMAP_{MCU,MD_SHARE,GPS}_EMI_BASE_ADDR MOVED & ATF-PROTECTED:
 *        MT6895: CONN_BUS_CR (0x1804B000) + 0x354 (writable directly)
 *        MT6899: CONN_HOST_CSR_TOP (0x18060000) + 0x354 / 0x35C / 0x360
 *                plus EMI_LOCK (+0x364) and MODE_SWITCH (+0x368).
 *        mt6899_atf.c calls CONNSYS_SMC_CALL_RET(SMC_CONNSYS_EMI_SET_REMAPPING_REG_OPID=70).
 *        PERI remaps stay in CONN_BUS_CR (0x1804B000) with NEW values:
 *          WF_PERI  (+0x364): 0x1000 (same)
 *          BT_PERI  (+0x368): MT6895 0x1E00 -> MT6899 0x1100
 *          GPS_PERI (+0x36C): MT6895 0x1000 -> MT6899 0x1C00
 *          SCPSYS_SRAM (+0x370): MT6895 0x1C60 -> MT6899 0x1CA0
 *   4. IOCFG_RT base:
 *        MT6895 = 0x11C30000 -> MT6899 = 0x11B50000 (verified in DT reg[3] & mt6899_pos_gen.h)
 *   5. D-die <-> A-die GPIO pinmux:
 *        MT6895: GPIO_MODE20/21, GPIO135 / G5_DOUT bit 13
 *        MT6899: GPIO_MODE24 (+0x480), GPIO_MODE25 (+0x490), GPIO_DIR6 (+0x060),
 *                GPIO_DOUT6 (+0x160); CONN_WF_CTRL2 = GPIO197 (bit 5, MODE24[22:20]),
 *                CONN_HRST_B = GPIO194 (bit 2, MODE24[10:8]).
 *   6. Bus timeout settings:
 *        CONN_BUS_CR +0x024 (OFF):     MT6895 = 0x110 -> MT6899 = 0x268 (mask 0x7F8)
 *        CONN_BUS_CR_ON +0x024 (VON):  MT6895 = 0x498 -> MT6899 = 0x010 (mask 0x7F8)
 *        CONN_BUS_CR_ON +0x038 (ON):   0x188 (mask 0x7F8) — same
 *        CONN_OFF_DEBUG_CTRL_AO +0x00: MT6895 = 0x07F40000 -> MT6899 = 0x11DF0000
 *   7. CONNSYS_HW CMDBT microcode: MT6899-specific table (521 non-zero words, 4096 B).
 *   8. Factory EMI PAs (MUST match /reserved-memory):
 *        CONSYS_EMI: MT6895 0x8E500000 (8 MiB)  -> MT6899 0x87E00000 (13 MiB mblock, 12 MiB WIFI-EMI)
 *        WIFI_DMA:   MT6895 0xBD000000 (20 MiB) -> MT6899 0x88B00000 (20 MiB)
 *        SCP_EMI:    MT6899 0x89F00000 (128 KiB)
 *   9. DT reg[22] at 0x1C00A000 is TOP_RGU (mt6899_consys_reg.h:35), NOT SRCLKEN_RC.
 *      SRCLKEN_RC is at 0x1C00D000 (RC_CENTRAL_CFG1 = 0x1C00D004).
 *  10. WFSYS power-off semaphore release (soc7_0.c:1888-1904):
 *        MT6899 pulses CONN_RGU_ON_SEMA_M0_SW_RST_B (0x18000158[0]) 0->1 instead of
 *        iterating 25 SEMAxx_M0_OWN_REL registers.
 *  11. A-die is IDENTICAL (MT6637, 0x66378A00 E1 / 0x66378A01 E2) with identical SYS_SPI_TOP map.
 *
 * UNRESOLVED RUNTIME DEPENDENCIES (flagged explicitly, never guessed):
 *   - MTK_SIP_KERNEL_CONNSYS_CONTROL SMC function ID (not present in refs-micode; only
 *     opid SMC_CONNSYS_EMI_SET_REMAPPING_REG_OPID = 70 is verified in connsys_smc.h).
 *     Therefore this driver reads EMI_REMAP + EMI_LOCK first and refuses to invoke an
 *     unverified SMC number.
 *   - MT6899 PMIF/SPMI regulator enable hook for MT6363 VRFIO18 (1.70V) / VCN13 (1.35V)
 *     and MT6368 VCN33_1/VCN33_2/VANT18 (same regulator names in mt6899_pmic.c as MT6895).
 *     Provide callbacks via mt6899_connsys_hooks before running level 3 on cold power-up.
 *   - Required follow-up before claiming CONN_INFRA_RDY live-HW readiness:
 *     mt6899_pos_gen.c also configures OSC_CTL_0/1, CONN_INFRA_CFG_RC_CTL_0/1 (plus
 *     per-subsys GPS/BT/WF/TOP RC_CTL), CONN_INFRA_CFG_PWRCTRL0[6|0] (and [15:12]/[19:16]),
 *     and SPI_MCU_RECORD_CTL before asserting CONN_INFRA_RDY. Those register writes are
 *     NOT yet mirrored here; do not claim live-HW CONN_INFRA_RDY readiness until added
 *     and verified against mt6899_pos_gen.c.
 *
 * Boot-arg gating (OFF by default — zero MMIO accesses unless set):
 *   klee_connsys=0  disabled (default)
 *   klee_connsys=1  Step 1: read-only baseline + EMI factory-PA guard
 *   klee_connsys=2  + Step 2: SPM CONN power-on + INFRACFG_AO bus_prot clear + IP_VERSION check
 *   klee_connsys=3  + Step 3: D-die cfg (CMDBT) + A-die (0x6637) detect + WIFI-EMI verify
 *
 * Usage:
 *   #define MT6899_CONNSYS_IMPLEMENTATION
 *   #include "mt6899_connsys.h"
 *
 * Contains g_klee_cmdbt_mt6899[1024] copied verbatim from MediaTek GPL-2.0
 * mt6899_pos_gen.c:32 (Copyright (c) 2024 MediaTek Inc.).
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef _DARWIN_MT6899_CONNSYS_H
#define _DARWIN_MT6899_CONNSYS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <mach/mach_types.h>

#include "mt6899_wireless_addrs.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Verified MT6899 Hardware Constants & Register Offsets
 * ============================================================================ */

#define KLEE_CONNSYS_BOOT_ARG                   "klee_connsys"

/* Base addresses (KLEE_TOP_RGU_PHYS and KLEE_SRCLKEN_RC_PHYS live in mt6899_wireless_addrs.h) */
#define KLEE_IOCFG_RT_PHYS                      0x11B50000ULL   /* DT reg[3], mt6899_pos_gen.h:106 */
#define KLEE_IOCFG_RT_SIZE                      0x00001000u
#define KLEE_SRCLKEN_RC_CENTRAL_CFG1_OFS        0x0004u         /* [0] srclken_rc_en */
#define KLEE_SYS_TIMER_13M_PHYS                 0x1CC10000ULL   /* mt6899_soc.c:127 */
#define KLEE_CONN_INFRA_SYSRAM_SIZE             0x00005000u     /* 20 KiB: 0x18050000..0x18054FFF */
#define KLEE_CONN_SW_CR_BASE_OFS                0x3800u         /* 0x18053800 inside SYSRAM */
#define KLEE_CONN_SW_CR_ADIE_ID_OFS             (KLEE_CONN_SW_CR_BASE_OFS + 0x000u)
#define KLEE_CONN_SW_CR_ADIE_EFUSE0_OFS         (KLEE_CONN_SW_CR_BASE_OFS + 0x004u)
#define KLEE_CONN_SW_CR_ADIE_EFUSE1_OFS         (KLEE_CONN_SW_CR_BASE_OFS + 0x008u)
#define KLEE_CONN_SW_CR_ADIE_EFUSE2_OFS         (KLEE_CONN_SW_CR_BASE_OFS + 0x00Cu)
#define KLEE_CONN_SW_CR_ADIE_EFUSE3_OFS         (KLEE_CONN_SW_CR_BASE_OFS + 0x010u)
#define KLEE_CONN_SW_CR_D_DIE_EFUSE_OFS         (KLEE_CONN_SW_CR_BASE_OFS + 0x020u)
#define KLEE_CONN_SW_CR_RADIO_STATUS_OFS        (KLEE_CONN_SW_CR_BASE_OFS + 0x034u)
#define KLEE_CONN_SW_CR_BUILD_MODE_OFS          (KLEE_CONN_SW_CR_BASE_OFS + 0x038u)
#define KLEE_CONN_SW_CR_CLOCK_TYPE_OFS          (KLEE_CONN_SW_CR_BASE_OFS + 0x03Cu)
#define KLEE_CONN_SW_CR_MCU_LOG_CTRL_OFS        (KLEE_CONN_SW_CR_BASE_OFS + 0x040u)

/* Expected hardware IDs */
#define KLEE_CONN_HW_VER_EXPECT                 0x02050403u     /* mt6899_consys_reg_offset.h:89 */
#define KLEE_ADIE_CHIPID_MT6637_MASK            0xFFFF0000u
#define KLEE_ADIE_CHIPID_MT6637                 0x66370000u
#define KLEE_ADIE_CHIPID_MT6637_E1              0x66378A00u
#define KLEE_ADIE_CHIPID_MT6637_E2              0x66378A01u

/* SPM (0x1C001000) — mt6899_pos_gen.h:113-117, mt6899_pos_gen.c:239-450 */
#define KLEE_SPM_POWERON_CONFIG_EN              0x0000u
#define KLEE_SPM_POWERON_CONFIG_MASK            0xFFFF0001u
#define KLEE_SPM_POWERON_CONFIG_UNLOCK          0x0B160001u
#define KLEE_SPM_CONN_PWR_CON                   0x0E04u
#define KLEE_SPM_PWR_RST_B                      (1u << 0)
#define KLEE_SPM_PWR_ISO                        (1u << 1)
#define KLEE_SPM_PWR_ON                         (1u << 2)
#define KLEE_SPM_PWR_ON_2ND                     (1u << 3)
#define KLEE_SPM_PWR_CLK_DIS                    (1u << 4)
#define KLEE_SPM_PWR_ACK                        (1u << 30)
#define KLEE_SPM_PWR_ACK_2ND                    (1u << 31)
#define KLEE_SPM_PWR_ACK_BOTH                   (KLEE_SPM_PWR_ACK | KLEE_SPM_PWR_ACK_2ND)

/* INFRACFG_AO (0x10001000) — mt6899_pos_gen.h:119-128 (DIFFERENT FROM MT6895!) */
#define KLEE_INFRA_PROT_STA_0                   0x0C40u
#define KLEE_INFRA_PROT_SET_0                   0x0C44u
#define KLEE_INFRA_PROT_CLR_0                   0x0C48u
#define KLEE_INFRA_PROT_RDY_0                   0x0C4Cu
#define KLEE_INFRA_MCU_CONNSYS_PROT_STA_0       0x0C90u
#define KLEE_INFRA_MCU_CONNSYS_PROT_SET_0       0x0C94u
#define KLEE_INFRA_MCU_CONNSYS_PROT_CLR_0       0x0C98u
#define KLEE_INFRA_MCU_CONNSYS_PROT_RDY_0       0x0C9Cu
#define KLEE_INFRA_PROT_AP2CONN_AHB_TX          (1u << 25)      /* INFRASYS_PROTECT_0 (was PROT_1 bit12 on MT6895!) */
#define KLEE_INFRA_PROT_CONN2AP_AXI_RX          (1u << 26)      /* INFRASYS_PROTECT_0 (was bit8 on MT6895!) */
#define KLEE_INFRA_PROT_AP2CONN_AHB_RX          (1u << 0)       /* MCU_CONNSYS_PROTECT_0 */
#define KLEE_INFRA_PROT_CONN2AP_AXI_TX          (1u << 1)       /* MCU_CONNSYS_PROTECT_0 */

/* GPIO (0x10005000) — mt6899_pos_gen.h:96-102 */
#define KLEE_GPIO_DIR6                          0x0060u
#define KLEE_GPIO_DOUT6                         0x0160u
#define KLEE_GPIO_MODE24                        0x0480u
#define KLEE_GPIO_MODE25                        0x0490u
#define KLEE_GPIO_CONN_HRST_B_BIT               (1u << 2)       /* GPIO194 */
#define KLEE_GPIO_CONN_WF_CTRL2_BIT             (1u << 5)       /* GPIO197 */
#define KLEE_GPIO_CONN_WF_CTRL2_MODE_MASK       0x00700000u     /* MODE24[22:20] */
#define KLEE_GPIO_CONN_WF_CTRL2_MODE_CONN       0x00100000u

/* IOCFG_RT (0x11B50000) — mt6899_pos_gen.h:104-109 */
#define KLEE_IOCFG_RT_DRV_CFG0                  0x0000u
#define KLEE_IOCFG_RT_PUPD_CFG0                 0x0070u

/* CONN_RGU_ON (0x18000000) — mt6899_pos_gen.h:183-191, CODA/conn_rgu_on.h */
#define KLEE_RGU_CONN_INFRA_OFF_TOP_PWR_CTL     0x0000u
#define KLEE_RGU_WFSYS_ON_TOP_PWR_CTL           0x0010u
#define KLEE_RGU_BGFYS_ON_TOP_PWR_CTL           0x0020u
#define KLEE_RGU_SYSRAM_HWCTL_PDN               0x0050u
#define KLEE_RGU_SYSRAM_HWCTL_SLP               0x0054u
#define KLEE_RGU_CO_EXT_MEM_HWCTL_PDN           0x0070u
#define KLEE_RGU_CO_EXT_MEM_HWCTL_SLP           0x0074u
#define KLEE_RGU_WFSYS_CPU_SW_RST_B             0x0120u
#define KLEE_RGU_SEMA_M0_SW_RST_B               0x0158u         /* MT6899/6897/6878 only */

/* CONN_CFG_ON (0x18001000) — mt6899_pos_gen.h:231-249, CODA/conn_cfg_on.h */
/* KLEE_CFG_ON_PWRCTRL1 (0x0210u) is centralized in mt6899_wireless_addrs.h */
#define KLEE_CFG_ON_ADIE_CTL                    0x0010u
#define KLEE_CFG_ON_PWRCTRL0                    0x0200u
#define KLEE_CFG_ON_PWRCTRL1_CONN_INFRA_RDY     (1u << 16)
#define KLEE_CFG_ON_WF_SLP_CTRL                 0x0440u
#define KLEE_CFG_ON_WF_SLP_STATUS               0x0444u
#define KLEE_CFG_ON_WF_SLP_SW_EN                (1u << 0)
#define KLEE_CFG_ON_WF2CONN_SLP_PROT_HW_EN      (1u << 30)
#define KLEE_CFG_ON_WF2CONN_SLP_PROT_RDY        (1u << 31)
#define KLEE_CFG_ON_CONN2WF_SLP_PROT_RDY        (1u << 29)
#define KLEE_CFG_ON_WFDMA2CONN_SLP_PROT_RDY     (1u << 25)

/* CONN_WT_SLP_CTL (0x18003000) — mt6899_pos_gen.h:193-228 */
#define KLEE_WT_SLP_WB_WF_CK_ADDR               0x0070u
#define KLEE_WT_SLP_WB_WF_WAKE_ADDR             0x0074u
#define KLEE_WT_SLP_WB_WF_ZPS_ADDR              0x0078u
#define KLEE_WT_SLP_WB_BT_CK_ADDR               0x007Cu
#define KLEE_WT_SLP_WB_BT_WAKE_ADDR             0x0080u
#define KLEE_WT_SLP_WB_TOP_CK_ADDR              0x0084u
#define KLEE_WT_SLP_WB_GPS_CK_ADDR              0x0088u
#define KLEE_WT_SLP_WB_WF_B0_CMD_ADDR           0x008Cu
#define KLEE_WT_SLP_WB_WF_B1_CMD_ADDR           0x0090u
#define KLEE_WT_SLP_WB_GPS_RFBUF_ADR            0x0094u
#define KLEE_WT_SLP_WB_GPS_L5_EN_ADDR           0x0098u
#define KLEE_WT_SLP_TOP_CK_0                    0x0120u
#define KLEE_WT_SLP_TOP_CK_1                    0x0124u
#define KLEE_WT_SLP_TOP_CK_EN_BIT               (1u << 0)
#define KLEE_WT_SLP_TOP_CK_BSY_BIT              (1u << 1)

/* CONN_BUS_CR_ON (0x1800E000) — mt6899_pos_gen.h:168-175 */
#define KLEE_BUS_CR_ON_VON_TIMEOUT_CTRL         0x0024u         /* MT6899 val 0x010 (MT6895 0x498) */
#define KLEE_BUS_CR_ON_ON_TIMEOUT_CTRL          0x0038u         /* 0x188 */
#define KLEE_BUS_CR_ON_VON_DCM_CTL_1            0x0104u
#define KLEE_BUS_CR_ON_OFF_DCM_CTL_1            0x0110u
#define KLEE_BUS_CR_ON_CKSYS_CK_CTRL            0x0120u

/* CONN_CFG (0x18011000) — mt6899_pos_gen.h:131-136, CODA/conn_cfg.h */
#define KLEE_CONN_CFG_IP_VERSION                0x0000u
#define KLEE_CONN_CFG_EFUSE                     0x0020u
#define KLEE_CONN_CFG_CMDBT_FETCH_START_ADDR0   0x0050u
#define KLEE_CONN_CFG_EMI_CTL_0                 0x0100u
#define KLEE_CONN_CFG_EMI_CTL_WF                0x0114u

/* CONN_CLKGEN_TOP (0x18012000) — mt6899_pos_gen.h:311-320 */
#define KLEE_CLKGEN_BPLL_DIV_1                  0x0000u
#define KLEE_CLKGEN_BPLL_DIV_2                  0x0004u
#define KLEE_CLKGEN_WPLL_DIV_1                  0x0008u
#define KLEE_CLKGEN_WPLL_DIV_2                  0x000Cu
#define KLEE_CLKGEN_RFSPI_CK_CTRL               0x0038u
#define KLEE_CLKGEN_BUS                         0x0050u
#define KLEE_CLKGEN_COEX_0_SET                  0x0064u
#define KLEE_CLKGEN_COEX_0_CLR                  0x0068u
#define KLEE_CLKGEN_COEX_1_SET                  0x0074u
#define KLEE_CLKGEN_COEX_1_CLR                  0x0078u

/* CONN_AFE_CTL (0x18041000) — mt6899_pos_gen.h:295-302 */
#define KLEE_AFE_RG_DIG_EN_01                   0x0000u
#define KLEE_AFE_RG_DIG_EN_02                   0x0004u
#define KLEE_AFE_RG_DIG_EN_03                   0x0008u
#define KLEE_AFE_RG_DIG_TOP_01                  0x000Cu
#define KLEE_AFE_RG_PLL_STB_TIME                0x00F4u

/* CONN_RF_SPI_MST (0x18042000) — mt6899_consys_reg_offset.h:141-157 */
#define KLEE_RFSPI_STA                          0x0000u
#define KLEE_RFSPI_TOP_ADDR                     0x0050u
#define KLEE_RFSPI_TOP_WDAT                     0x0054u
#define KLEE_RFSPI_TOP_RDAT                     0x0058u
#define KLEE_RFSPI_MCU_RECORD_CTL               0x0320u
#define KLEE_RFSPI_TOP_BUSY_BIT                 (1u << 5)
#define KLEE_RFSPI_TOP_READ_FMT                 0x0000B000u
#define KLEE_RFSPI_TOP_WRITE_FMT                0x0000A000u

/* MT6637 A-die SYS_SPI_TOP registers — mt6899_pos_gen.h:251-285 */
#define KLEE_ADIE6637_ATOP_CHIP_ID              0x002Cu
#define KLEE_ADIE6637_ATOP_TOP_XO_02            0x0B04u
#define KLEE_ADIE6637_ATOP_TOP_XO_03            0x0B08u
#define KLEE_ADIE6637_ATOP_TOP_XO_07            0x0B18u

/* CONN_BUS_CR (0x1804B000) — mt6899_pos_gen.h:157-166 (NO EMI remap here on MT6899!) */
#define KLEE_BUS_CR_OFF_TIMEOUT_CTRL            0x0024u         /* MT6899 val 0x268 (MT6895 0x110) */
#define KLEE_BUS_CR_EMI_PATH_ADDR_START         0x0070u
#define KLEE_BUS_CR_EMI_PATH_ADDR_END           0x0074u
#define KLEE_BUS_CR_REMAP_WF_PERI               0x0364u         /* 0x1000 */
#define KLEE_BUS_CR_REMAP_BT_PERI               0x0368u         /* 0x1100 (MT6895 0x1E00) */
#define KLEE_BUS_CR_REMAP_GPS_PERI              0x036Cu         /* 0x1C00 (MT6895 0x1000) */
#define KLEE_BUS_CR_SCPSYS_SRAM_BASE            0x0370u         /* 0x1CA0 (MT6895 0x1C60) */
#define KLEE_BUS_CR_LIGHT_SECURITY_CTRL         0x0374u         /* 0x0C63 */

/* CONN_HOST_CSR_TOP (0x18060000) — mt6899_pos_gen.h:148-155, CODA/conn_host_csr_top.h */
#define KLEE_HOST_CSR_WF_BAND0_LPCTL            0x0010u
#define KLEE_HOST_CSR_WF_BAND0_IRQ_ENA          0x0018u
#define KLEE_HOST_CSR_CONN_ON_MISC              0x00F0u
#define KLEE_HOST_CSR_WAKEPU_TOP                0x01A0u
#define KLEE_HOST_CSR_WAKEPU_WF                 0x01A4u
#define KLEE_HOST_CSR_REMAP_MCU_EMI             0x0354u         /* ATF-protected on MT6899! */
#define KLEE_HOST_CSR_REMAP_MD_SHARE_EMI        0x035Cu         /* ATF-protected on MT6899! */
#define KLEE_HOST_CSR_REMAP_GPS_EMI             0x0360u         /* ATF-protected on MT6899! */
#define KLEE_HOST_CSR_REMAP_EMI_LOCK            0x0364u
#define KLEE_HOST_CSR_REMAP_MODE_SWITCH         0x0368u
#define KLEE_HOST_CSR_SLP_CNT_CTL               0x0380u
#define KLEE_HOST_CSR_CONNSYS_PWR_STATES        0x0A10u
#define KLEE_HOST_CSR_WF_ON_MONFLG_EN           0x0B00u
#define KLEE_HOST_CSR_WF_ON_MONFLG_SEL          0x0B04u
#define KLEE_HOST_CSR_WF_ON_MONFLG_OUT          0x0B10u

/* CONN_SEMAPHORE (0x18070000) — CODA/conn_semaphore.h; 12/M2 is authoritative for MT6899 */
#define KLEE_SEMA_RFSPI_INDEX                   12u
#define KLEE_SEMA_M2_OWN_STA(idx)               (0x2000u + ((idx) * 4u))
#define KLEE_SEMA_M2_OWN_REL(idx)               (0x2200u + ((idx) * 4u))

/* ATF SMC opids (connsys_smc.h:69; base function ID MTK_SIP_KERNEL_CONNSYS_CONTROL UNRESOLVED) */
#define KLEE_SMC_CONNSYS_EMI_SET_REMAP_OPID     70u
#define KLEE_SMC_FUNC_ID_UNRESOLVED             0u

/* ============================================================================
 * 2. EMI Factory-PA Guard & Read-Only nvdata Structures
 *    (reused verbatim from hakios_mt6895_connsys_nvdata.h — NEVER write nvdata)
 * ============================================================================ */

#define KLEE_CONSYS_EMI_MIN_SIZE                (2ULL * 1024ULL * 1024ULL)
#define KLEE_NVDATA_BT_ADDR_MIN_LEN             6u
#define KLEE_NVDATA_WIFI_MAC_OFS                4u
#define KLEE_NVDATA_WIFI_MIN_LEN                10u

struct klee_connsys_emi_region {
	uint64_t expected_factory_pa;
	uint64_t mapped_pa;
	uint64_t size;
};

struct klee_nvdata_wireless_ids {
	uint8_t wifi_mac[6];
	uint8_t bt_bdaddr[6];
	bool    wifi_mac_valid;
	bool    bt_bdaddr_valid;
};

static inline int
klee_connsys_verify_emi_lock(const struct klee_connsys_emi_region *r)
{
	if (r == NULL || r->expected_factory_pa == 0ULL || r->size < KLEE_CONSYS_EMI_MIN_SIZE) {
		return -22; /* -EINVAL */
	}
	if ((r->mapped_pa & 0xFFFULL) != 0ULL) {
		return -22;
	}
	if (r->mapped_pa != r->expected_factory_pa) {
		return -13; /* -EACCES: EMI-MPU rejects mismatched PA */
	}
	return 0;
}

static inline bool
klee_mac_is_valid_unicast(const uint8_t mac[6])
{
	bool all_zero = true, all_ff = true;

	if (mac == NULL) {
		return false;
	}
	for (int i = 0; i < 6; i++) {
		if (mac[i] != 0x00u) {
			all_zero = false;
		}
		if (mac[i] != 0xFFu) {
			all_ff = false;
		}
	}
	if (all_zero || all_ff) {
		return false;
	}
	return (mac[0] & 0x01u) == 0u;
}

/* Optional platform hooks (e.g. MT6899 PMIF/SPMI regulator enable once wired) */
struct klee_connsys_hooks {
	int  (*pmic_enable_adie)(void);    /* MT6363 VRFIO18 (1.70V) + VCN13 (1.35V) */
	bool (*is_52m_co_clock)(void);     /* MT6685 DCXO_DIGCLK_ELR (0x7F4) bit 0 */
};

struct klee_connsys_state {
	uint32_t level;
	bool     emi_guard_ok;
	bool     conn_powered;
	bool     bus_prot_clear;
	bool     chipid_ok;
	bool     d_die_ready;
	bool     adie_ready;
	bool     is_52m;
	uint32_t conn_hw_ver;
	uint32_t adie_id;
	uint32_t emi_remap_val;
	uint32_t emi_lock_val;
	vm_offset_t spm;
	vm_offset_t infracfg;
	vm_offset_t gpio;
	vm_offset_t iocfg_rt;
	vm_offset_t rgu_on;
	vm_offset_t cfg_on;
	vm_offset_t wt_slp;
	vm_offset_t bus_cr_on;
	vm_offset_t conn_cfg;
	vm_offset_t clkgen;
	vm_offset_t afe_ctl;
	vm_offset_t rfspi;
	vm_offset_t bus_cr;
	vm_offset_t off_dbg;
	vm_offset_t sysram;
	vm_offset_t host_csr;
	vm_offset_t sema;
	vm_offset_t consys_emi;
	struct klee_connsys_emi_region consys_emi_region;
	struct klee_connsys_emi_region wifi_dma_region;
	struct klee_nvdata_wireless_ids ids;
};

/* Public API (implemented when MT6899_CONNSYS_IMPLEMENTATION is defined) */
int klee_nvdata_parse_wireless_ids(const uint8_t *wifi_nv, size_t wifi_len,
                                   const uint8_t *bt_nv, size_t bt_len,
                                   struct klee_nvdata_wireless_ids *out);
int klee_connsys_init(const struct klee_connsys_hooks *hooks);
const struct klee_connsys_state *klee_connsys_get_state(void);
void darwin_mt6899_connsys_quiesce(void);

static inline bool
klee_connsys_is_ready(void)
{
	const struct klee_connsys_state *cs = klee_connsys_get_state();

	if (cs == NULL) {
		return false;
	}
	return cs->emi_guard_ok && cs->conn_powered && cs->bus_prot_clear &&
	       cs->chipid_ok && cs->d_die_ready && cs->adie_ready;
}

/* ============================================================================
 * 3. Implementation (opt-in via MT6899_CONNSYS_IMPLEMENTATION)
 * ============================================================================ */
#ifdef MT6899_CONNSYS_IMPLEMENTATION

#include <kern/clock.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>

#include "board.h"
#include "kernel.h"
#include "log.h"

static struct klee_connsys_state g_klee_connsys;

static inline uint32_t
klee_c_rd32(vm_offset_t base, uint32_t ofs)
{
	return *(volatile uint32_t *)(base + (vm_offset_t)ofs);
}

static inline void
klee_c_wr32(vm_offset_t base, uint32_t ofs, uint32_t val)
{
	*(volatile uint32_t *)(base + (vm_offset_t)ofs) = val;
}

static inline void
klee_c_rmw32(vm_offset_t base, uint32_t ofs, uint32_t mask, uint32_t val)
{
	uint32_t v = klee_c_rd32(base, ofs);
	klee_c_wr32(base, ofs, (v & ~mask) | (val & mask));
}

static inline void
klee_c_set32(vm_offset_t base, uint32_t ofs, uint32_t bits)
{
	klee_c_wr32(base, ofs, klee_c_rd32(base, ofs) | bits);
}

static inline void
klee_c_clr32(vm_offset_t base, uint32_t ofs, uint32_t bits)
{
	klee_c_wr32(base, ofs, klee_c_rd32(base, ofs) & ~bits);
}

static bool
klee_c_poll_bit(vm_offset_t base, uint32_t ofs, uint32_t mask, uint32_t expect,
                int tries, int step_us, uint32_t *last_out)
{
	uint32_t v = 0;

	for (int i = 0; i < tries; i++) {
		v = klee_c_rd32(base, ofs);
		if ((v & mask) == expect) {
			if (last_out != NULL) {
				*last_out = v;
			}
			return true;
		}
		delay(step_us);
	}
	if (last_out != NULL) {
		*last_out = v;
	}
	return false;
}

/*
 * MT6899 CONN_INFRA CMDBT restore microcode (1024 x 32-bit = 4096 bytes),
 * extracted verbatim from mt6899_pos_gen.c (g_cmdbt_dwn_value_ary_mt6899).
 * Indices [521..1023] are zero-initialized by C.
 */
static const uint32_t g_klee_cmdbt_mt6899[1024] = {
	0x16000400u, 0x16011805u, 0x16100A00u, 0x16111805u, 0x16200075u, 0x16210000u, 0xCCCCCCCCu, 0x16002060u,
	0x16011801u, 0x1610FFFFu, 0x1611FFFFu, 0x31000100u, 0x16002070u, 0x16011801u, 0x1610FFFFu, 0x16110000u,
	0x31000100u, 0x1600C000u, 0x16011801u, 0x16100000u, 0x16110000u, 0x31000100u, 0x1600C008u, 0x16011801u,
	0x16100000u, 0x16110000u, 0x31000100u, 0x1600D00Cu, 0x16011801u, 0x161000BFu, 0x16110000u, 0x31000100u,
	0x16000758u, 0x16011805u, 0x16100D58u, 0x16111805u, 0x16200033u, 0x16210000u, 0xCCCCCCCCu, 0x16000734u,
	0x16011805u, 0x16100D34u, 0x16111805u, 0x16200009u, 0x16210000u, 0xCCCCCCCCu, 0x160005DCu, 0x16011805u,
	0x16100BDCu, 0x16111805u, 0x1620001Bu, 0x16210000u, 0xCCCCCCCCu, 0x1600C0D0u, 0x16011801u, 0x16100001u,
	0x16110000u, 0x31000100u, 0x16000648u, 0x16011805u, 0x16100C48u, 0x16111805u, 0x1620003Bu, 0x16210000u,
	0xCCCCCCCCu, 0x160005D4u, 0x16011805u, 0x16100BD4u, 0x16111805u, 0x16200002u, 0x16210000u, 0xCCCCCCCCu,
	0x1600D000u, 0x16011804u, 0x16100200u, 0x16110000u, 0x31000100u, 0x1600D000u, 0x16011804u, 0x16100200u,
	0x161111DFu, 0x31000100u, 0x1600D000u, 0x16011804u, 0x16100204u, 0x161111DFu, 0x31000100u, 0x1600D000u,
	0x16011804u, 0x1610020Cu, 0x161111DFu, 0x31000100u, 0x1600D000u, 0x16011804u, 0x1610001Cu, 0x161111DFu,
	0x31000100u, 0x06000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
	0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
	0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
	0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
	0x16000400u, 0x16011805u, 0x16100A00u, 0x16111805u, 0x16200077u, 0x16210000u, 0xBBBBBBBBu, 0x16002060u,
	0x16011801u, 0x1610FFFFu, 0x1611FFFFu, 0x31000100u, 0x16002070u, 0x16011801u, 0x1610FFFFu, 0x16110000u,
	0x31000100u, 0x160005DCu, 0x16011805u, 0x16100BDCu, 0x16111805u, 0x16200056u, 0x16210000u, 0xBBBBBBBBu,
	0x1600C000u, 0x16011801u, 0x16100000u, 0x16110000u, 0x31000100u, 0x1600C008u, 0x16011801u, 0x16100000u,
	0x16110000u, 0x31000100u, 0x16000734u, 0x16011805u, 0x16100D34u, 0x16111805u, 0x16200009u, 0x16210000u,
	0xBBBBBBBBu, 0x1600D00Cu, 0x16011801u, 0x161000BFu, 0x16110000u, 0x31000100u, 0x16000758u, 0x16011805u,
	0x16100D58u, 0x16111805u, 0x16200033u, 0x16210000u, 0xBBBBBBBBu, 0x06000000u, 0x00000000u, 0x00000000u,
	0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
	0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
	0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
	0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
	0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
	0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
	0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
	0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
	0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
	0x18041014u, 0x180410F4u, 0x1804100Cu, 0x18041040u, 0x18041044u, 0x18041100u, 0x1804115Cu, 0x18041008u,
	0x18011050u, 0x18011100u, 0x18011104u, 0x18012000u, 0x18012004u, 0x18012008u, 0x18012020u, 0x18012050u,
	0x1804B000u, 0x1804B004u, 0x1804B008u, 0x1804B010u, 0x1804B024u, 0x1804B070u, 0x1804B074u, 0x1804B350u,
	0x1804B354u, 0x1804B358u, 0x1804B35Cu, 0x1804B360u, 0x1804B364u, 0x1804B368u, 0x1804B36Cu, 0x1804B370u,
	0x1804B374u, 0x1804B378u, 0x1804B37Cu, 0x1804B380u, 0x1804B384u, 0x1804B388u, 0x1804B38Cu, 0x1804B390u,
	0x1804B394u, 0x1804B398u, 0x1804B39Cu, 0x1804B3A0u, 0x1804B3A4u, 0x1804B3A8u, 0x1804B3ACu, 0x1804B3B0u,
	0x1804B3B4u, 0x1804B3B8u, 0x1804B3BCu, 0x1804B3C0u, 0x1804B3C4u, 0x1804B3C8u, 0x1804B3CCu, 0x1804B3D0u,
	0x1804B3D4u, 0x1804B3D8u, 0x1804B3DCu, 0x1804B3E0u, 0x1804B3E4u, 0x1804B3E8u, 0x1804B3ECu, 0x18040004u,
	0x18040008u, 0x1804000Cu, 0x18040010u, 0x18040014u, 0x18040018u, 0x18040000u, 0x1804001Cu, 0x18040020u,
	0x18040024u, 0x18040028u, 0x18042008u, 0x18012030u, 0x18012038u, 0x18016308u, 0x1801630Cu, 0x18016310u,
	0x18016314u, 0x18016318u, 0x1801631Cu, 0x18016320u, 0x18016324u, 0x18016328u, 0x1801632Cu, 0x18016330u,
	0x18016334u, 0x18016338u, 0x1801633Cu, 0x18016340u, 0x18016344u, 0x18016348u, 0x1801634Cu, 0x18016350u,
	0x18016354u, 0x18016358u, 0x1801635Cu, 0x18016360u, 0x18016364u, 0x180030A8u, 0x18003120u, 0x18003124u,
	0x18003128u, 0x1800312Cu, 0x18003130u, 0x18003134u, 0x18041024u, 0x18041028u, 0x1804102Cu, 0x18041030u,
	0x18041034u, 0x18016374u, 0x18016378u, 0x1801637Cu, 0x18016380u, 0x18012060u, 0x18012070u, 0x1801C000u,
	0x1801C004u, 0x1801C008u, 0x1801C0C0u, 0x1801C0C8u, 0x1801C0D4u, 0x1801C0D8u, 0x1801C0DCu, 0x1801C0E0u,
	0x1801C0E4u, 0x1801C0E8u, 0x1801C0ECu, 0x1801C0F0u, 0x1801C0F4u, 0x1801C0F8u, 0x1801C0FCu, 0x1801C100u,
	0x1801C104u, 0x1801C108u, 0x1801C10Cu, 0x1801C110u, 0x1801C114u, 0x1801C118u, 0x1801C11Cu, 0x1801C120u,
	0x1801C124u, 0x1801C128u, 0x1801C0D0u, 0x1801C200u, 0x1801C204u, 0x1801C208u, 0x1801C214u, 0x1801C230u,
	0x1801C238u, 0x1801C23Cu, 0x1801C2C0u, 0x1801C2C4u, 0x1801C2C8u, 0x1801C2CCu, 0x1801C2D0u, 0x1801C2D4u,
	0x1801C2D8u, 0x1801C2DCu, 0x1801C400u, 0x1801C404u, 0x1801C408u, 0x1801C464u, 0x1801C468u, 0x1801C46Cu,
	0x1801C4D0u, 0x1801C530u, 0x1801C534u, 0x1801C58Cu, 0x1801C590u, 0x1801C594u, 0x1801C598u, 0x1801C59Cu,
	0x1801C5A0u, 0x1801C5A4u, 0x1801C5A8u, 0x1801C5ACu, 0x1801C5B0u, 0x1801C5B4u, 0x1801C5B8u, 0x1801C5BCu,
	0x1801C5C0u, 0x1801C5C4u, 0x1801C5C8u, 0x1801C5CCu, 0x1801C5D0u, 0x1801C5D4u, 0x1801C5D8u, 0x1801C5E0u,
	0x1801C5E4u, 0x1801C654u, 0x1801C754u, 0x1801C7B0u, 0x1801C7B4u, 0x1801C7C0u, 0x1801C7E0u, 0x1801C800u,
	0x1801C830u, 0x1801C254u, 0x1801C258u, 0x1801C294u, 0x1801C298u, 0x1801D00Cu, 0x1801D008u, 0x1801D024u,
	0x1801D028u, 0x1801D02Cu, 0x1801D03Cu, 0x1801D04Cu, 0x1801D054u, 0x1801D058u, 0x1801D000u, 0x1801D004u,
	0x1801B04Cu, 0x1801B0BCu, 0x1801B070u, 0x1801B074u, 0x1801B500u, 0x1801A000u, 0x1801A004u, 0x1801A008u,
	0x1801A00Cu, 0x1801A018u, 0x1801A024u, 0x1801A028u, 0x1801A02Cu, 0x1801A110u, 0x1801A200u, 0x1801A204u,
	0x1801A208u, 0x1801A20Cu, 0x1801A210u, 0x1801A214u, 0x1801A218u, 0x1801A21Cu, 0x1801A228u, 0x1801A22Cu,
	0x1801A230u, 0x1801A234u, 0x1801A238u, 0x1801A23Cu, 0x1801A240u, 0x1801A244u, 0x1801A248u, 0x1801A304u,
	0x1801A30Cu, 0x1801A310u, 0x1801A314u, 0x1801A604u, 0x1801A608u, 0x1801A610u, 0x1801A620u, 0x1801A630u,
	0x1801A640u, 0x1801A650u, 0x1801A660u, 0x1801C030u, 0x1801CDF0u, 0x1804107Cu, 0x18041098u, 0x18041078u,
	0x18041094u,
};

int
klee_nvdata_parse_wireless_ids(const uint8_t *wifi_nv, size_t wifi_len,
                               const uint8_t *bt_nv, size_t bt_len,
                               struct klee_nvdata_wireless_ids *out)
{
	if (out == NULL) {
		return -22;
	}
	memset(out, 0, sizeof(*out));

	if (wifi_nv != NULL && wifi_len >= KLEE_NVDATA_WIFI_MIN_LEN) {
		const uint8_t *mac = wifi_nv + KLEE_NVDATA_WIFI_MAC_OFS;
		if (klee_mac_is_valid_unicast(mac)) {
			memcpy(out->wifi_mac, mac, 6u);
			out->wifi_mac_valid = true;
		}
	}
	if (bt_nv != NULL && bt_len >= KLEE_NVDATA_BT_ADDR_MIN_LEN) {
		if (klee_mac_is_valid_unicast(bt_nv)) {
			memcpy(out->bt_bdaddr, bt_nv, 6u);
			out->bt_bdaddr_valid = true;
		}
	}
	return (out->wifi_mac_valid || out->bt_bdaddr_valid) ? 0 : -2;
}

static int
klee_connsys_step1_baseline(struct klee_connsys_state *st)
{
	uint32_t conn_con, ifr_sta0, ifr_rdy0, mcu_sta0, mcu_rdy0;
	int rc1, rc2;

	st->consys_emi_region.expected_factory_pa = KLEE_CONSYS_EMI_PA;
	st->consys_emi_region.mapped_pa           = KLEE_CONSYS_EMI_PA;
	st->consys_emi_region.size                = KLEE_CONSYS_EMI_SIZE;

	st->wifi_dma_region.expected_factory_pa   = KLEE_WIFI_DMA_PA;
	st->wifi_dma_region.mapped_pa             = KLEE_WIFI_DMA_PA;
	st->wifi_dma_region.size                  = KLEE_WIFI_DMA_SIZE;

	rc1 = klee_connsys_verify_emi_lock(&st->consys_emi_region);
	rc2 = klee_connsys_verify_emi_lock(&st->wifi_dma_region);
	st->emi_guard_ok = (rc1 == 0 && rc2 == 0);
	darwin_say("connsys: mt6899: EMI guard consys=0x%llx(0x%x) rc=%d | wifi_dma=0x%llx(0x%x) rc=%d\n",
	    (unsigned long long)KLEE_CONSYS_EMI_PA, KLEE_CONSYS_EMI_SIZE, rc1,
	    (unsigned long long)KLEE_WIFI_DMA_PA, KLEE_WIFI_DMA_SIZE, rc2);
	if (!st->emi_guard_ok) {
		return -13;
	}

	st->spm      = ml_io_map((vm_offset_t)KLEE_SCPSYS_PHYS,      (vm_size_t)KLEE_SCPSYS_SIZE);
	st->infracfg = ml_io_map((vm_offset_t)KLEE_INFRACFG_AO_PHYS, (vm_size_t)KLEE_INFRACFG_AO_SIZE);
	if (st->spm == 0 || st->infracfg == 0) {
		darwin_say("connsys: mt6899: failed to map SPM/INFRACFG_AO\n");
		return -1;
	}

	conn_con = klee_c_rd32(st->spm, KLEE_SPM_CONN_PWR_CON);
	ifr_sta0 = klee_c_rd32(st->infracfg, KLEE_INFRA_PROT_STA_0);
	ifr_rdy0 = klee_c_rd32(st->infracfg, KLEE_INFRA_PROT_RDY_0);
	mcu_sta0 = klee_c_rd32(st->infracfg, KLEE_INFRA_MCU_CONNSYS_PROT_STA_0);
	mcu_rdy0 = klee_c_rd32(st->infracfg, KLEE_INFRA_MCU_CONNSYS_PROT_RDY_0);

	st->conn_powered = (conn_con & KLEE_SPM_PWR_ACK_BOTH) == KLEE_SPM_PWR_ACK_BOTH;
	st->bus_prot_clear =
	    ((mcu_rdy0 & KLEE_INFRA_PROT_AP2CONN_AHB_RX) == 0u) &&
	    ((ifr_rdy0 & KLEE_INFRA_PROT_AP2CONN_AHB_TX) == 0u) &&
	    ((ifr_sta0 & KLEE_INFRA_PROT_CONN2AP_AXI_RX) == 0u) &&
	    ((mcu_sta0 & KLEE_INFRA_PROT_CONN2AP_AXI_TX) == 0u);

	darwin_say("connsys: mt6899: [1] SPM CONN_PWR_CON(0x0e04)=0x%08x (%s) "
	    "INFRA prot0=0x%08x/0x%08x mcu0=0x%08x/0x%08x (%s)\n",
	    conn_con, st->conn_powered ? "ON" : "OFF",
	    ifr_sta0, ifr_rdy0, mcu_sta0, mcu_rdy0,
	    st->bus_prot_clear ? "CLEAR" : "PROTECTED");
	return 0;
}

static void
klee_connsys_power_rollback(struct klee_connsys_state *st)
{
	/* Mirror of mt6899_pos_gen.c:365-449 power-off sequence */
	klee_c_wr32(st->infracfg, KLEE_INFRA_PROT_SET_0, KLEE_INFRA_PROT_AP2CONN_AHB_TX);
	(void)klee_c_poll_bit(st->infracfg, KLEE_INFRA_PROT_RDY_0,
	    KLEE_INFRA_PROT_AP2CONN_AHB_TX, KLEE_INFRA_PROT_AP2CONN_AHB_TX, 100, 500, NULL);
	klee_c_wr32(st->infracfg, KLEE_INFRA_MCU_CONNSYS_PROT_SET_0, KLEE_INFRA_PROT_AP2CONN_AHB_RX);
	(void)klee_c_poll_bit(st->infracfg, KLEE_INFRA_MCU_CONNSYS_PROT_RDY_0,
	    KLEE_INFRA_PROT_AP2CONN_AHB_RX, KLEE_INFRA_PROT_AP2CONN_AHB_RX, 100, 500, NULL);
	klee_c_wr32(st->infracfg, KLEE_INFRA_MCU_CONNSYS_PROT_SET_0, KLEE_INFRA_PROT_CONN2AP_AXI_TX);
	(void)klee_c_poll_bit(st->infracfg, KLEE_INFRA_MCU_CONNSYS_PROT_RDY_0,
	    KLEE_INFRA_PROT_CONN2AP_AXI_TX, KLEE_INFRA_PROT_CONN2AP_AXI_TX, 100, 500, NULL);
	klee_c_wr32(st->infracfg, KLEE_INFRA_PROT_SET_0, KLEE_INFRA_PROT_CONN2AP_AXI_RX);
	(void)klee_c_poll_bit(st->infracfg, KLEE_INFRA_PROT_RDY_0,
	    KLEE_INFRA_PROT_CONN2AP_AXI_RX, KLEE_INFRA_PROT_CONN2AP_AXI_RX, 100, 500, NULL);

	klee_c_set32(st->spm, KLEE_SPM_CONN_PWR_CON, KLEE_SPM_PWR_ISO);
	klee_c_clr32(st->spm, KLEE_SPM_CONN_PWR_CON, KLEE_SPM_PWR_RST_B);
	klee_c_set32(st->spm, KLEE_SPM_CONN_PWR_CON, KLEE_SPM_PWR_CLK_DIS);
	delay(1);
	klee_c_clr32(st->spm, KLEE_SPM_CONN_PWR_CON, KLEE_SPM_PWR_ON | KLEE_SPM_PWR_ON_2ND);
	st->conn_powered = false;
	st->bus_prot_clear = false;
	darwin_say("connsys: mt6899: [2] rolled back CONN power domain\n");
}

static int
klee_connsys_step2_power_on(struct klee_connsys_state *st)
{
	uint32_t conn_con = 0, rdy = 0, ver = 0;
	bool ack1, ack2, rx_ok, tx_ok;

	if (!st->conn_powered) {
		klee_c_rmw32(st->spm, KLEE_SPM_POWERON_CONFIG_EN,
		    KLEE_SPM_POWERON_CONFIG_MASK, KLEE_SPM_POWERON_CONFIG_UNLOCK);

		klee_c_set32(st->spm, KLEE_SPM_CONN_PWR_CON, KLEE_SPM_PWR_ON);
		ack1 = klee_c_poll_bit(st->spm, KLEE_SPM_CONN_PWR_CON,
		    KLEE_SPM_PWR_ACK, KLEE_SPM_PWR_ACK, 10, 500, &conn_con);
		if (!ack1) {
			darwin_say("connsys: mt6899: [2] primary PWR_ACK timeout (0x%08x)\n", conn_con);
			klee_c_clr32(st->spm, KLEE_SPM_CONN_PWR_CON, KLEE_SPM_PWR_ON);
			return -1;
		}

		klee_c_set32(st->spm, KLEE_SPM_CONN_PWR_CON, KLEE_SPM_PWR_ON_2ND);
		ack2 = klee_c_poll_bit(st->spm, KLEE_SPM_CONN_PWR_CON,
		    KLEE_SPM_PWR_ACK_2ND, KLEE_SPM_PWR_ACK_2ND, 10, 500, &conn_con);
		if (!ack2) {
			darwin_say("connsys: mt6899: [2] secondary PWR_ACK_2ND timeout (0x%08x)\n", conn_con);
			klee_c_clr32(st->spm, KLEE_SPM_CONN_PWR_CON, KLEE_SPM_PWR_ON | KLEE_SPM_PWR_ON_2ND);
			return -1;
		}

		klee_c_clr32(st->spm, KLEE_SPM_CONN_PWR_CON, KLEE_SPM_PWR_CLK_DIS);
		delay(1);
		klee_c_clr32(st->spm, KLEE_SPM_CONN_PWR_CON, KLEE_SPM_PWR_ISO);
		klee_c_set32(st->spm, KLEE_SPM_CONN_PWR_CON, KLEE_SPM_PWR_RST_B);
		delay(500);
		st->conn_powered = true;
	}

	/* Clear INFRACFG_AO sleep protect (MT6899 bits 25/26 on PROT_0, 0/1 on MCU_CONNSYS_0) */
	klee_c_wr32(st->infracfg, KLEE_INFRA_MCU_CONNSYS_PROT_CLR_0, KLEE_INFRA_PROT_AP2CONN_AHB_RX);
	rx_ok = klee_c_poll_bit(st->infracfg, KLEE_INFRA_MCU_CONNSYS_PROT_RDY_0,
	    KLEE_INFRA_PROT_AP2CONN_AHB_RX, 0u, 100, 500, &rdy);
	if (!rx_ok) {
		darwin_say("connsys: mt6899: [2] AP2CONN AHB RX prot clear timeout (0x%08x)\n", rdy);
		klee_connsys_power_rollback(st);
		return -1;
	}

	klee_c_wr32(st->infracfg, KLEE_INFRA_PROT_CLR_0, KLEE_INFRA_PROT_AP2CONN_AHB_TX);
	tx_ok = klee_c_poll_bit(st->infracfg, KLEE_INFRA_PROT_RDY_0,
	    KLEE_INFRA_PROT_AP2CONN_AHB_TX, 0u, 100, 500, &rdy);
	if (!tx_ok) {
		darwin_say("connsys: mt6899: [2] AP2CONN AHB TX prot clear timeout (0x%08x)\n", rdy);
		klee_connsys_power_rollback(st);
		return -1;
	}

	klee_c_wr32(st->infracfg, KLEE_INFRA_PROT_CLR_0, KLEE_INFRA_PROT_CONN2AP_AXI_RX);
	klee_c_wr32(st->infracfg, KLEE_INFRA_MCU_CONNSYS_PROT_CLR_0, KLEE_INFRA_PROT_CONN2AP_AXI_TX);
	delay(5000);
	st->bus_prot_clear = true;

	st->conn_cfg = ml_io_map((vm_offset_t)KLEE_CONN_CFG_PHYS, 0x1000u);
	if (st->conn_cfg == 0) {
		darwin_say("connsys: mt6899: [2] failed to map CONN_CFG (0x18011000)\n");
		klee_connsys_power_rollback(st);
		return -1;
	}
	for (int i = 0; i < 11; i++) {
		ver = klee_c_rd32(st->conn_cfg, KLEE_CONN_CFG_IP_VERSION);
		if (ver == KLEE_CONN_HW_VER_EXPECT) {
			st->chipid_ok = true;
			break;
		}
		delay(1000);
	}
	st->conn_hw_ver = ver;
	darwin_say("connsys: mt6899: [2] CONN_CFG IP_VERSION=0x%08x (expect 0x%08x) -> %s\n",
	    ver, KLEE_CONN_HW_VER_EXPECT, st->chipid_ok ? "MATCH" : "MISMATCH");
	if (!st->chipid_ok) {
		klee_connsys_power_rollback(st);
		return -1;
	}
	return 0;
}

static int
klee_connsys_step3_ddie_adie(struct klee_connsys_state *st,
                             const struct klee_connsys_hooks *hooks)
{
	uint32_t d_efuse, ck_sta = 0, spi_sta = 0, adie_id = 0;
	bool ck_ok, sema_ok, spi1_ok = false, spi2_ok = false;

	st->gpio       = ml_io_map((vm_offset_t)KLEE_GPIO_PHYS,                0x1000u);
	st->iocfg_rt   = ml_io_map((vm_offset_t)KLEE_IOCFG_RT_PHYS,            KLEE_IOCFG_RT_SIZE);
	st->rgu_on     = ml_io_map((vm_offset_t)KLEE_CONN_RGU_ON_PHYS,         0x1000u);
	st->cfg_on     = ml_io_map((vm_offset_t)KLEE_CONN_CFG_ON_PHYS,         0x1000u);
	st->wt_slp     = ml_io_map((vm_offset_t)KLEE_CONN_WT_SLP_CTL_PHYS,     0x1000u);
	st->bus_cr_on  = ml_io_map((vm_offset_t)KLEE_CONN_BUS_CR_ON_PHYS,      0x1000u);
	st->clkgen     = ml_io_map((vm_offset_t)KLEE_CONN_CLKGEN_TOP_PHYS,     0x1000u);
	st->afe_ctl    = ml_io_map((vm_offset_t)KLEE_CONN_AFE_CTL_PHYS,        0x1000u);
	st->rfspi      = ml_io_map((vm_offset_t)KLEE_CONN_RF_SPI_MST_PHYS,     0x1000u);
	st->bus_cr     = ml_io_map((vm_offset_t)KLEE_CONN_BUS_CR_PHYS,         0x1000u);
	st->off_dbg    = ml_io_map((vm_offset_t)KLEE_CONN_OFF_DBG_CTRL_AO_PHYS,0x1000u);
	st->sysram     = ml_io_map((vm_offset_t)KLEE_CONN_INFRA_SYSRAM_PHYS,   KLEE_CONN_INFRA_SYSRAM_SIZE);
	st->host_csr   = ml_io_map((vm_offset_t)KLEE_CONN_HOST_CSR_TOP_PHYS,   0x1000u);
	st->sema       = ml_io_map((vm_offset_t)KLEE_CONN_SEMAPHORE_PHYS,      0x3000u);
	st->consys_emi = ml_io_map((vm_offset_t)KLEE_CONSYS_EMI_PA,            KLEE_CONSYS_EMI_SIZE);

	if (!st->gpio || !st->iocfg_rt || !st->rgu_on || !st->cfg_on || !st->wt_slp ||
	    !st->bus_cr_on || !st->clkgen || !st->afe_ctl || !st->rfspi || !st->bus_cr ||
	    !st->off_dbg || !st->sysram || !st->host_csr || !st->sema || !st->consys_emi) {
		darwin_say("connsys: mt6899: [3] one or more MMIO/EMI windows failed to map\n");
		return -1;
	}

	/* Inspect ATF-owned EMI remap register (DO NOT call unverified SMC!) */
	st->emi_remap_val = klee_c_rd32(st->host_csr, KLEE_HOST_CSR_REMAP_MCU_EMI);
	st->emi_lock_val  = klee_c_rd32(st->host_csr, KLEE_HOST_CSR_REMAP_EMI_LOCK);
	darwin_say("connsys: mt6899: [3] HOST_CSR EMI_REMAP=0x%08x (expect 0x%05x) LOCK=0x%08x "
	    "[SMC opid=%u base_id=UNRESOLVED]\n",
	    st->emi_remap_val, (uint32_t)(KLEE_CONSYS_EMI_PA >> 16), st->emi_lock_val,
	    KLEE_SMC_CONNSYS_EMI_SET_REMAP_OPID);
	if ((st->emi_remap_val & 0xFFFFFu) != (uint32_t)(KLEE_CONSYS_EMI_PA >> 16)) {
		darwin_say("connsys: mt6899: [3] EMI_REMAP mismatch (0x%05x != 0x%05x); refusing to proceed\n",
		    st->emi_remap_val & 0xFFFFFu, (uint32_t)(KLEE_CONSYS_EMI_PA >> 16));
		return -13;
	}

	/* PERI remaps remain in CONN_BUS_CR (MT6899 values!) */
	klee_c_rmw32(st->bus_cr, KLEE_BUS_CR_REMAP_WF_PERI,    0x000FFFFFu, 0x00001000u);
	klee_c_rmw32(st->bus_cr, KLEE_BUS_CR_REMAP_BT_PERI,    0x000FFFFFu, 0x00001100u);
	klee_c_rmw32(st->bus_cr, KLEE_BUS_CR_REMAP_GPS_PERI,   0x000FFFFFu, 0x00001C00u);
	klee_c_rmw32(st->bus_cr, KLEE_BUS_CR_SCPSYS_SRAM_BASE, 0x000FFFFFu, 0x00001CA0u);

	/* D-die SYSRAM zero + EMI path + Efuse + RGU sleep ctl (mt6899_pos_gen.c:553-637) */
	klee_c_rmw32(st->bus_cr_on, KLEE_BUS_CR_ON_CKSYS_CK_CTRL, 0x3u, 0x3u);
	for (uint32_t ofs = 0; ofs < KLEE_CONN_INFRA_SYSRAM_SIZE; ofs += 4u) {
		klee_c_wr32(st->sysram, ofs, 0u);
	}
	klee_c_wr32(st->bus_cr, KLEE_BUS_CR_EMI_PATH_ADDR_START, 0x04000000u);
	klee_c_wr32(st->bus_cr, KLEE_BUS_CR_EMI_PATH_ADDR_END,   0x043FFFFFu);

	d_efuse = klee_c_rd32(st->conn_cfg, KLEE_CONN_CFG_EFUSE);
	klee_c_wr32(st->sysram, KLEE_CONN_SW_CR_D_DIE_EFUSE_OFS, d_efuse);

	klee_c_wr32(st->rgu_on, KLEE_RGU_SYSRAM_HWCTL_PDN,     0u);
	klee_c_wr32(st->rgu_on, KLEE_RGU_SYSRAM_HWCTL_SLP,     3u);
	klee_c_wr32(st->rgu_on, KLEE_RGU_CO_EXT_MEM_HWCTL_PDN, 0u);
	klee_c_wr32(st->rgu_on, KLEE_RGU_CO_EXT_MEM_HWCTL_SLP, 1u);
	klee_c_rmw32(st->rgu_on, KLEE_RGU_CONN_INFRA_OFF_TOP_PWR_CTL, 0xFFFF0040u, 0x494E0000u);
	klee_c_rmw32(st->rgu_on, KLEE_RGU_BGFYS_ON_TOP_PWR_CTL,       0xFFFF0040u, 0x42540000u);
	klee_c_rmw32(st->rgu_on, KLEE_RGU_WFSYS_ON_TOP_PWR_CTL,       0xFFFF0040u, 0x57460000u);

	/* WT_SLP 11-reg MT6637 routing table (mt6899_pos_gen.c:640-670) */
	klee_c_rmw32(st->wt_slp, KLEE_WT_SLP_WB_WF_CK_ADDR,     0x0FFF0FFFu, 0x0AF40A04u);
	klee_c_rmw32(st->wt_slp, KLEE_WT_SLP_WB_WF_WAKE_ADDR,   0x0FFF0FFFu, 0x00A00090u);
	klee_c_rmw32(st->wt_slp, KLEE_WT_SLP_WB_WF_ZPS_ADDR,    0x0FFF0FFFu, 0x009C008Cu);
	klee_c_rmw32(st->wt_slp, KLEE_WT_SLP_WB_BT_CK_ADDR,     0x00000FFFu, 0x00000A08u);
	klee_c_rmw32(st->wt_slp, KLEE_WT_SLP_WB_BT_WAKE_ADDR,   0x00000FFFu, 0x00000094u);
	klee_c_rmw32(st->wt_slp, KLEE_WT_SLP_WB_TOP_CK_ADDR,    0x00000FFFu, 0x00000A00u);
	klee_c_rmw32(st->wt_slp, KLEE_WT_SLP_WB_GPS_CK_ADDR,    0x0FFF0FFFu, 0x0AFC0A0Cu);
	klee_c_rmw32(st->wt_slp, KLEE_WT_SLP_WB_WF_B0_CMD_ADDR, 0x00000FFFu, 0x000000F0u);
	klee_c_rmw32(st->wt_slp, KLEE_WT_SLP_WB_WF_B1_CMD_ADDR, 0x00000FFFu, 0x000000F4u);
	klee_c_rmw32(st->wt_slp, KLEE_WT_SLP_WB_GPS_RFBUF_ADR,  0x00000FFFu, 0x000000FCu);
	klee_c_rmw32(st->wt_slp, KLEE_WT_SLP_WB_GPS_L5_EN_ADDR, 0x00000FFFu, 0x000000F8u);

	/* Subsys PLL 26M initial (mt6899_pos_gen.c:1671-1689) */
	klee_c_rmw32(st->afe_ctl, KLEE_AFE_RG_PLL_STB_TIME, 0x7FFF7FFFu, 0x03140521u);
	klee_c_rmw32(st->afe_ctl, KLEE_AFE_RG_DIG_EN_02,    0x000300CFu, 0x00030047u);
	klee_c_rmw32(st->afe_ctl, KLEE_AFE_RG_DIG_TOP_01,   0x00078000u, 0x00068000u);

	/* EMI DDR_EN timeout, bus DCM, security & MT6899 bus timeouts (mt6899_pos_gen.c:1921-1999) */
	klee_c_set32(st->conn_cfg, KLEE_CONN_CFG_EMI_CTL_0, (1u << 18));
	klee_c_rmw32(st->conn_cfg, KLEE_CONN_CFG_EMI_CTL_0, 0x00007FF0u, 0x00003FF0u);
	klee_c_set32(st->conn_cfg, KLEE_CONN_CFG_EMI_CTL_0, (1u << 15));

	klee_c_set32(st->bus_cr_on, KLEE_BUS_CR_ON_OFF_DCM_CTL_1, (1u << 14) | (1u << 16));
	klee_c_set32(st->bus_cr_on, KLEE_BUS_CR_ON_VON_DCM_CTL_1, (1u << 14) | (1u << 16));
	klee_c_rmw32(st->bus_cr, KLEE_BUS_CR_LIGHT_SECURITY_CTRL, 0x00000C63u, 0x00000C63u);

	klee_c_rmw32(st->bus_cr,    KLEE_BUS_CR_OFF_TIMEOUT_CTRL,    0x7F8u, 0x268u);
	klee_c_set32(st->bus_cr,    KLEE_BUS_CR_OFF_TIMEOUT_CTRL,    1u);
	klee_c_rmw32(st->bus_cr_on, KLEE_BUS_CR_ON_ON_TIMEOUT_CTRL,  0x7F8u, 0x188u);
	klee_c_set32(st->bus_cr_on, KLEE_BUS_CR_ON_ON_TIMEOUT_CTRL,  1u);
	klee_c_rmw32(st->bus_cr_on, KLEE_BUS_CR_ON_VON_TIMEOUT_CTRL, 0x7F8u, 0x010u);
	klee_c_set32(st->bus_cr_on, KLEE_BUS_CR_ON_VON_TIMEOUT_CTRL, 1u);

	klee_c_set32(st->off_dbg, 0x000u, (1u << 9));
	klee_c_rmw32(st->off_dbg, 0x000u, 0xFFFF0000u, 0x11DF0000u);
	klee_c_set32(st->off_dbg, 0x000u, (1u << 2) | (1u << 3) | (1u << 4));
	klee_c_clr32(st->off_dbg, 0x000u, (1u << 9));

	/* Clocks + CMDBT download (NO dsleep entry yet so WFSYS can access directly) */
	klee_c_set32(st->clkgen, KLEE_CLKGEN_BPLL_DIV_1, 1u);
	klee_c_set32(st->clkgen, KLEE_CLKGEN_BPLL_DIV_2, 1u);
	klee_c_set32(st->clkgen, KLEE_CLKGEN_WPLL_DIV_1, 1u);
	klee_c_set32(st->clkgen, KLEE_CLKGEN_WPLL_DIV_2, 1u);
	klee_c_clr32(st->clkgen, KLEE_CLKGEN_RFSPI_CK_CTRL, (1u << 7));
	klee_c_set32(st->clkgen, KLEE_CLKGEN_RFSPI_CK_CTRL, (1u << 6) | (1u << 4));
	klee_c_set32(st->host_csr, KLEE_HOST_CSR_SLP_CNT_CTL, (1u << 31) | 1u);
	klee_c_wr32(st->clkgen, KLEE_CLKGEN_COEX_0_SET, 0xFFFFFFFFu);
	klee_c_rmw32(st->clkgen, KLEE_CLKGEN_COEX_1_SET, 0xFFFFu, 0xFFFFu);
	klee_c_clr32(st->clkgen, KLEE_CLKGEN_BUS, 1u);

	klee_c_wr32(st->conn_cfg, KLEE_CONN_CFG_CMDBT_FETCH_START_ADDR0, 0x18050200u);
	for (uint32_t i = 0; i < 1024u; i++) {
		klee_c_wr32(st->sysram, i * 4u, g_klee_cmdbt_mt6899[i]);
	}
	st->d_die_ready = true;
	darwin_say("connsys: mt6899: [3] D-die init + CMDBT(4KiB) done (efuse=0x%08x)\n", d_efuse);

	/* Optional MT6899 PMIF regulator hook for VRFIO18 / VCN13 */
	if (hooks != NULL && hooks->pmic_enable_adie != NULL) {
		if (hooks->pmic_enable_adie() != 0) {
			darwin_say("connsys: mt6899: [3] PMIC A-die enable hook failed\n");
			return -1;
		}
	} else {
		darwin_say("connsys: mt6899: [3] NOTE: no MT6899 PMIC hook supplied (assuming VRFIO18/VCN13 already up)\n");
	}
	st->is_52m = (hooks != NULL && hooks->is_52m_co_clock != NULL) ? hooks->is_52m_co_clock() : false;

	/* Pinmux GPIO24/25 + IOCFG_RT (mt6899_pos_gen.c:150-190) */
	klee_c_rmw32(st->gpio, KLEE_GPIO_MODE24, 0x77777777u, 0x11111111u);
	klee_c_rmw32(st->gpio, KLEE_GPIO_MODE25, 0x00000777u, 0x00000111u);
	klee_c_rmw32(st->iocfg_rt, KLEE_IOCFG_RT_DRV_CFG0,  0x3FFF8FFFu, 0x09248249u);
	klee_c_rmw32(st->iocfg_rt, KLEE_IOCFG_RT_PUPD_CFG0, 0x0000000Au, 0x00000000u);

	/* Strap CONN_WF_CTRL2 (GPIO197) for 26M (low) or 52M (high) */
	klee_c_rmw32(st->gpio, KLEE_GPIO_MODE24, KLEE_GPIO_CONN_WF_CTRL2_MODE_MASK, 0u);
	if (st->is_52m) {
		klee_c_set32(st->gpio, KLEE_GPIO_DOUT6, KLEE_GPIO_CONN_WF_CTRL2_BIT);
	} else {
		klee_c_clr32(st->gpio, KLEE_GPIO_DOUT6, KLEE_GPIO_CONN_WF_CTRL2_BIT);
	}
	klee_c_set32(st->gpio, KLEE_GPIO_DIR6, KLEE_GPIO_CONN_WF_CTRL2_BIT);

	/* Enable A-die dig_top_ck + deassert reset */
	klee_c_set32(st->wt_slp, KLEE_WT_SLP_TOP_CK_0, KLEE_WT_SLP_TOP_CK_EN_BIT);
	ck_ok = klee_c_poll_bit(st->wt_slp, KLEE_WT_SLP_TOP_CK_0,
	    KLEE_WT_SLP_TOP_CK_BSY_BIT, 0u, 100, 5, &ck_sta);
	klee_c_set32(st->cfg_on, KLEE_CFG_ON_ADIE_CTL, 1u);
	delay(1000);

	/* Acquire RFSPI semaphore 12/M2 (IRQs masked while holding HW semaphore) + read A-die CHIP_ID (0x02C) */
	{
		boolean_t irq_state = ml_set_interrupts_enabled(FALSE);

		sema_ok = klee_c_poll_bit(st->sema, KLEE_SEMA_M2_OWN_STA(KLEE_SEMA_RFSPI_INDEX),
		    1u, 1u, 1000, 10, NULL);
		if (sema_ok) {
			spi1_ok = klee_c_poll_bit(st->rfspi, KLEE_RFSPI_STA,
			    KLEE_RFSPI_TOP_BUSY_BIT, 0u, 100, 50, &spi_sta);
			if (spi1_ok) {
				klee_c_wr32(st->rfspi, KLEE_RFSPI_TOP_ADDR,
				    KLEE_RFSPI_TOP_READ_FMT | KLEE_ADIE6637_ATOP_CHIP_ID);
				klee_c_wr32(st->rfspi, KLEE_RFSPI_TOP_WDAT, 0u);
				delay(1);
				spi2_ok = klee_c_poll_bit(st->rfspi, KLEE_RFSPI_STA,
				    KLEE_RFSPI_TOP_BUSY_BIT, 0u, 100, 50, &spi_sta);
				if (spi2_ok) {
					adie_id = klee_c_rd32(st->rfspi, KLEE_RFSPI_TOP_RDAT);
				}
			}
			klee_c_wr32(st->sema, KLEE_SEMA_M2_OWN_REL(KLEE_SEMA_RFSPI_INDEX), 1u);
		}
		(void)ml_set_interrupts_enabled(irq_state);
	}
	klee_c_rmw32(st->gpio, KLEE_GPIO_MODE24,
	    KLEE_GPIO_CONN_WF_CTRL2_MODE_MASK, KLEE_GPIO_CONN_WF_CTRL2_MODE_CONN);

	st->adie_id = adie_id;
	if ((adie_id & KLEE_ADIE_CHIPID_MT6637_MASK) == KLEE_ADIE_CHIPID_MT6637) {
		klee_c_wr32(st->sysram, KLEE_CONN_SW_CR_ADIE_ID_OFS, adie_id);
		st->adie_ready = true;
		darwin_say("connsys: mt6899: [3] MT6637 A-die CHIP_ID=0x%08x (%s) MATCH!\n",
		    adie_id,
		    (adie_id == KLEE_ADIE_CHIPID_MT6637_E1) ? "E1" :
		    (adie_id == KLEE_ADIE_CHIPID_MT6637_E2) ? "E2" : "unknown-rev");
		return 0;
	}
	darwin_say("connsys: mt6899: [3] A-die CHIP_ID failed: 0x%08x (ck=%d sema=%d spi1=%d spi2=%d sta=0x%08x)\n",
	    adie_id, ck_ok ? 1 : 0, sema_ok ? 1 : 0, spi1_ok ? 1 : 0, spi2_ok ? 1 : 0, spi_sta);
	return -1;
}

int
klee_connsys_init(const struct klee_connsys_hooks *hooks)
{
	uint32_t level = 0;
	int rc;

	if (darwin_board()->soc == NULL || strcmp(darwin_board()->soc, "mt6899") != 0) {
		return 0;
	}
	if (!PE_parse_boot_argn(KLEE_CONNSYS_BOOT_ARG, &level, sizeof(level)) || level == 0u) {
		return 0;
	}

	memset(&g_klee_connsys, 0, sizeof(g_klee_connsys));
	g_klee_connsys.level = level;
	darwin_say("connsys: mt6899: === BRING-UP (klee_connsys=%u) ===\n", level);

	rc = klee_connsys_step1_baseline(&g_klee_connsys);
	if (rc != 0 || level < 2u) {
		return rc;
	}
	rc = klee_connsys_step2_power_on(&g_klee_connsys);
	if (rc != 0 || level < 3u) {
		return rc;
	}
	return klee_connsys_step3_ddie_adie(&g_klee_connsys, hooks);
}

const struct klee_connsys_state *
klee_connsys_get_state(void)
{
	return &g_klee_connsys;
}

void
darwin_mt6899_connsys_quiesce(void)
{
	if (g_klee_connsys.conn_powered && g_klee_connsys.spm != 0 && g_klee_connsys.infracfg != 0) {
		klee_connsys_power_rollback(&g_klee_connsys);
		g_klee_connsys.chipid_ok = false;
		g_klee_connsys.d_die_ready = false;
		g_klee_connsys.adie_ready = false;
	}
}

#endif /* MT6899_CONNSYS_IMPLEMENTATION */

#ifdef __cplusplus
}
#endif

#endif /* _DARWIN_MT6899_CONNSYS_H */
