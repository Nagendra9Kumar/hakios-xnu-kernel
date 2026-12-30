/*
 * MediaTek MT6899 (klee, POCO X8 Pro, ADIE 0x6637) Bluetooth driver for XNU.
 *
 * Verified against:
 *   - refs-micode/MTK_kernel_modules/connectivity/bt/mt66xx/include/btif/platform_6899.h
 *   - refs-micode/MTK_kernel_modules/connectivity/bt/mt66xx/include/btif/platform_6895.h (diffed!)
 *   - refs-micode/MTK_kernel_modules/connectivity/bt/mt66xx/6899/btif/{Kbuild,btmtk_beif.c,btmtk_btif_main.c,btmtk_mt66xx.c}
 *   - refs-micode/MTK_kernel_modules/connectivity/conninfra/conn_drv/connv2/platform/mt6899/include/mt6899_consys_reg.h
 *   - refs-xaga/{hakios.mt6895_bt.c,hakios_mt6895_bt_wmt.h,hakios_mt6895_bt_pio.h,klee-hw-facts.md}
 *   - xnu-12377-darwin/bsd/dev/board/{bt_host.c,bt_hci.h} and bsd/sys/board/bt.h
 *
 * KEY MT6899 vs MT6895 DIFFERENCES (from platform_6899.h & 6899/btif/Kbuild):
 *   - SUPPORT_BEIF = 1         (native EMI shared ring buffer at emi+0xBA0000, 32 KiB; doorbell 0x1803F00C)
 *   - SUPPORT_BIN2IMG = 1      (EMI image download support alongside CONNAC2 WMT sectioned patches)
 *   - CFG_BT_ATF_SUPPORT = 0   (direct MMIO power on/off and fw_own; no TF-A SMC calls)
 *   - DTS_REORDERED = 1        (DT reg index order differs; we map by explicit PA to stay immune)
 *   - BT_COREDUMP_CHECK = 1
 *   - CONN_INFRA_CFG_ID        0x02050100 (6895) -> 0x02050403 (6899) at 0x18011000
 *   - BGF_IP_VER_ID            0x02060000 (6895) -> 0x020A0000 (6899) at 0x18812000
 *   - BGF_CON_CR_AHB_STOP      0x00000004 (6895) -> 0x00000304 (6899) (adds con_cr_btif_stop[1:0])
 *   - BGF_DRIVER_DUMP_BASE     0x18023000 (6895) -> 0x18023A00 (6899) (direct offset)
 *   - CONN_INFRA_RGU_ON_SEMA_M1_SW_RST_B  0x1800015C BIT(0)          (NEW on 6899, power_off)
 *   - CONN_INFRA_CFG_HOST_CSR             0x18001600 clr 0x3FF       (NEW on 6899)
 *   - BGF_FW2AP_NOTIFY                    0x1803F010 BIT(3)          (NEW on 6899)
 *   - BGF_MCUCIRQ                         0x1803F00C BIT(0)|BIT(1)   (NEW on 6899, BEIF doorbell)
 *   - BGF2AP_CCIF4_PCCIF_ACK              0x1803E014 write 0xFF      (NEW on 6899, power_on)
 *   - bgfsys_check_conninfra_ready()      1 try (6895) -> 3 retries (6899)
 *   - bgfsys_power_off()                  adds 0x18053858 dump, 0x1883401C BIT(8) RF go2idle,
 *                                         0x18003128[0] check, and SEMA_M1_SW_RST_B toggle.
 *
 * Boot-args:
 *   klee_bt=0            (default) disabled, zero MMIO touches
 *   klee_bt=1            Step 1: read-only BGF/CONNINFRA/EMI/BTIF probe (zero writes)
 *   klee_bt=2            Step 2: Step 1 + bgfsys_check_conninfra_ready + bgfsys_power_on
 *   klee_bt=3            Step 3: Step 2 + BEIF (or BTIF PIO) init + WMT 0xFC6F + patch loader ready
 *   klee_bt=4            Step 4: Step 3 + HCI init + board_bt_start() handoff to bt_host.c
 *   klee_bt_transport=0  (default) BEIF EMI ring buffer (MT6899 native SUPPORT_BEIF=1)
 *   klee_bt_transport=1  legacy BTIF PIO fallback at 0x1100C000 (from hakios_mt6895_bt_pio.h)
 *   klee_bt_bcm=1        spoof Read_Local_Version (0x1001) to Broadcom 0x000F / 0x4383 for iOS 27 bluetoothd
 *   klee_bt_flavor=0|1|a|b  firmware flavor override (unresolved default: 0)
 *
 * Unresolved dependencies (intentionally explicit, NOT guessed):
 *   1. Exact firmware flavor (`soc7_0_ram_{bt,mcu}_{1,1a,1b}_1_hdr.bin`) from DT `flavor_bin`.
 *   2. Firmware source: `connsys_bt_a` MKIMG partition (0x0bacf8 B) vs `/vendor/firmware/soc7_0_ram_bt_*`
 *      (2.7 MiB each) + `soc7_0_ram_mcu_*` (140-144 KiB each).
 *   3. DeviceTree `/product/product-id` check to prevent iOS `bluetoothd` respawn loop.
 *   4. `/chosen/mac-address-bluetooth0` must be populated for `BoardBluetooth.cpp` to publish
 *      the "bluetooth" IORegistry service (otherwise `board_bt_start()` returns ENXIO).
 *   5. `0x1803F000` (`BGF_MCUCIRQ` / `BGF_SW_IRQ_*`) is absent from `consys@18000000` DT reg list
 *      in klee-hw-facts.md; Step 1 intentionally skips reading it directly to avoid an abort.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Portions derived from GPL-2.0-only MediaTek kernel module sources:
 *   Copyright (C) MediaTek Inc. (platform_6899.h, btmtk_beif.c, btmtk_mt66xx.c)
 */
#ifndef _DARWIN_MT6899_BT_H
#define _DARWIN_MT6899_BT_H

#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/board/bt.h>
#include <sys/errno.h>
#include <vm/memory_types.h>

#include "bt_hci.h"
#include "kernel.h"
#include "log.h"
#include "time.h"

/* ============================================================================
 * 1. MT6899 Physical Bases, Expected IDs & EMI Layout (platform_6899.h / DT)
 * ============================================================================ */

#ifndef KLEE_BT_BIT
#define KLEE_BT_BIT(n)                          (1u << (n))
#endif
#ifndef KLEE_BT_BITS
#define KLEE_BT_BITS(lo, hi)                    ((~((1u << (lo)) - 1u)) & (((1u << (hi)) - 1u) | (1u << (hi))))
#endif

/* CONNSYS / BGFSYS MMIO bases (explicit PA — immune to MT6899 DTS_REORDERED=1) */
#define KLEE_BT_RGU_PHYS                        0x18000000ULL   /* conn_infra_rgu_on */
#define KLEE_BT_RGU_SIZE                        0x1000u
#define KLEE_BT_CFG_ON_PHYS                     0x18001000ULL   /* conn_infra_cfg_on */
#define KLEE_BT_CFG_ON_SIZE                     0x1000u
#define KLEE_BT_WT_SLP_PHYS                     0x18003000ULL   /* conn_wt_slp_ctl_reg */
#define KLEE_BT_WT_SLP_SIZE                     0x1000u
#define KLEE_BT_CFG_PHYS                        0x18011000ULL   /* conn_infra_cfg */
#define KLEE_BT_CFG_SIZE                        0x1000u
#define KLEE_BT_DBG_CTL_PHYS                    0x18023000ULL   /* conn_dbg_ctl (dump base +0xA00) */
#define KLEE_BT_DBG_CTL_SIZE                    0x1000u
#define KLEE_BT_CCIF4_PHYS                      0x1803E000ULL   /* ccif_bgf2ap_swirq */
#define KLEE_BT_CCIF4_SIZE                      0x1000u
#define KLEE_BT_SWIRQ_PHYS                      0x1803F000ULL   /* BGF_MCUCIRQ / BGF_SW_IRQ_* (not in DT reg list) */
#define KLEE_BT_SWIRQ_SIZE                      0x1000u
#define KLEE_BT_INFRA_SYS_PHYS                  0x18051000ULL   /* soc/bt window 3 */
#define KLEE_BT_INFRA_SYS_SIZE                  0x1000u
#define KLEE_BT_SYSRAM_SW_PHYS                  0x18053000ULL   /* 0x18053858 BTSYS status dump */
#define KLEE_BT_SYSRAM_SW_SIZE                  0x1000u
#define KLEE_BT_HOST_CSR_PHYS                   0x18060000ULL   /* conn_host_csr_top */
#define KLEE_BT_HOST_CSR_SIZE                   0x1000u
#define KLEE_BT_SEMA_PHYS                       0x18071000ULL   /* conn_semaphore (0x18071200..0x18071260) */
#define KLEE_BT_SEMA_SIZE                       0x1000u
#define KLEE_BT_BGF_PHYS                        0x18800000ULL   /* BGFSYS control */
#define KLEE_BT_BGF_SIZE                        0x1000u
#define KLEE_BT_BGF_INFO_PHYS                   0x18812000ULL   /* BGF_REG_INFO_BASE_ADDR (platform_base.h + DT) */
#define KLEE_BT_BGF_INFO_SIZE                   0x1000u
#define KLEE_BT_BGF_CFG_PHYS                    0x18820000ULL   /* BGF_MCUSYS_DLY_CHAIN_CTL (+0x284) */
#define KLEE_BT_BGF_CFG_SIZE                    0x1000u
#define KLEE_BT_BGF_RF_PHYS                     0x18834000ULL   /* RF go2idle (+0x01C) */
#define KLEE_BT_BGF_RF_SIZE                     0x1000u
#define KLEE_BT_INFRACFG_AO_PHYS                0x10001000ULL   /* infracfg_ao (+0xBF0 CCIF on/off) */
#define KLEE_BT_INFRACFG_AO_SIZE                0x1000u
#define KLEE_BT_BGF2MD_PHYS                     0x1025C000ULL   /* PCCIF5 RX ACK (+0x14) */
#define KLEE_BT_BGF2MD_SIZE                     0x1000u

/* Legacy BTIF PIO window (optional fallback when klee_bt_transport=1) */
#define KLEE_BT_BTIF_PHYS                       0x1100C000ULL
#define KLEE_BT_BTIF_SIZE                       0x1000u

/* Reserved Memory (mblock-45-consys_emi_reserved from klee-hw-facts.md / mt6899_wireless_addrs.h)
 * Layout inside 0x87e00000 (12 MiB emi-size within 13 MiB mblock):
 *   [0x000000, 0x300000) ro-wifi (3 MiB)
 *   [0x300000, 0x5e0000) ro-bt   (0x2e0000 B)
 *   [0x5e0000, 0x680000) ro-gps  (0x0a0000 B)
 *   0x89fff0             PPB
 *   [0xba0000, 0xba8000) BEIF shared ring buffer (32 KiB)
 */
#define KLEE_BT_EMI_PHYS                        0x87e00000ULL
#define KLEE_BT_EMI_RESERVE_SIZE                0x00d00000u     /* 13 MiB mblock-45 */
#define KLEE_BT_EMI_SIZE                        0x00c00000u     /* 12 MiB emi-size */
#define KLEE_BT_EMI_RO_WIFI_OFFSET              0x00000000u
#define KLEE_BT_EMI_RO_WIFI_SIZE                0x00300000u     /* ro-wifi-emi-size */
#define KLEE_BT_EMI_RO_BT_OFFSET                0x00300000u     /* ro-bt start (after ro-wifi) */
#define KLEE_BT_EMI_RO_BT_SIZE                  0x002e0000u     /* ro-bt-emi-size */
#define KLEE_BT_EMI_RO_GPS_OFFSET               0x005e0000u     /* ro-gps start (after ro-bt) */
#define KLEE_BT_EMI_RO_GPS_SIZE                 0x000a0000u     /* ro-gps-emi-size */
#define KLEE_BT_EMI_PPB_OFFSET                  0x0089fff0u     /* PPB offset */

/* MT6899 BEIF shared EMI ring buffer (platform_6899.h) */
#define KLEE_BT_BEIF_EMI_OFFSET                 0x00ba0000u     /* 0x87e00000 + 0xBA0000 = 0x889A0000 */
#define KLEE_BT_BEIF_EMI_SIZE                   (1024u * 32u)   /* 32 KiB */
#define KLEE_BT_BEIF_HEADER_KEY                 0x55665566u
#define KLEE_BT_BEIF_HEADER_VERSION             0u
#define KLEE_BT_BEIF_GUARD_PATTERN              0xDEADBEEFu
#define KLEE_BT_BEIF_GUARD_BYTES                32u

_Static_assert(KLEE_BT_EMI_RO_BT_OFFSET >= KLEE_BT_EMI_RO_WIFI_OFFSET + KLEE_BT_EMI_RO_WIFI_SIZE,
               "ro-bt must be disjoint from ro-wifi");
_Static_assert(KLEE_BT_EMI_RO_BT_OFFSET + KLEE_BT_EMI_RO_BT_SIZE <= KLEE_BT_EMI_RO_GPS_OFFSET,
               "ro-bt must be disjoint from ro-gps");
_Static_assert(KLEE_BT_EMI_RO_GPS_OFFSET + KLEE_BT_EMI_RO_GPS_SIZE <= KLEE_BT_EMI_PPB_OFFSET,
               "ro-gps must end before PPB");
_Static_assert(KLEE_BT_EMI_PPB_OFFSET < KLEE_BT_BEIF_EMI_OFFSET,
               "PPB must precede BEIF ring");
_Static_assert(KLEE_BT_BEIF_EMI_OFFSET + KLEE_BT_BEIF_EMI_SIZE <= KLEE_BT_EMI_SIZE &&
               KLEE_BT_EMI_SIZE <= KLEE_BT_EMI_RESERVE_SIZE,
               "BEIF ring must fit inside reserved EMI");

/* Expected Hardware IDs (MT6899 DIFF vs MT6895!) */
#define KLEE_BT_CONN_INFRA_CFG_ID               0x02050403u     /* MT6895 was 0x02050100 */
#define KLEE_BT_BGF_IP_VER_ID                   0x020A0000u     /* MT6895 was 0x02060000 */
#define KLEE_BT_MCU_SW_DBG_READY                0x00001D1Eu
#define KLEE_BT_CHIP_ID                         0x6899u
#define KLEE_BT_ADIE_ID                         0x6637u         /* same MT6637 as xaga */

/* Register Offsets */
/* RGU (0x18000000) */
#define KLEE_RGU_BGFSYS_ON_TOP_PWR_CTL          0x0020u
#define KLEE_RGU_BGFSYS_CPU_SW_RST              0x0124u
#define KLEE_RGU_ON_SEMA_M1_SW_RST_B            0x015Cu         /* NEW on MT6899 */
#define KLEE_RGU_BGFSYS_ON_TOP_PWR_ACK_ST       0x0414u
#define KLEE_RGU_BGFSYS_OFF_TOP_PWR_ACK_ST      0x0424u
#define KLEE_BGF_PWR_ON_KEY                     0x42540080u
#define KLEE_BGF_PWR_OFF_KEY                    0x42540000u
#define KLEE_BGF_PWR_CTL_B                      KLEE_BT_BIT(7)
#define KLEE_BGF_CPU_SW_RST_B                   KLEE_BT_BIT(0)
#define KLEE_SEMA_M1_SW_RST_B                   KLEE_BT_BIT(0)
#define KLEE_BGF_ON_PWR_ACK_B                   KLEE_BT_BITS(24, 25)
#define KLEE_BGF_OFF_PWR_ACK_B                  KLEE_BT_BIT(24)
#define KLEE_BGF_OFF_PWR_ACK_S                  KLEE_BT_BIT(0)

/* CONN_INFRA_CFG_ON (0x18001000) */
#define KLEE_CFG_ON_BT_MANUAL_CTRL              0x0108u
#define KLEE_CFG_ON_BT_PWRCTLCR0                0x0208u
#ifndef KLEE_CFG_ON_PWRCTRL1
#define KLEE_CFG_ON_PWRCTRL1                    0x0210u
#endif
#define KLEE_CFG_ON_EMI_CTL_BT_EMI_REQ_BT       0x0418u
#define KLEE_CFG_ON_CONN2BT_GALS_SLP_CTL        0x0450u
#define KLEE_CFG_ON_CONN2BT_GALS_SLP_STATUS     0x0454u
#define KLEE_CFG_ON_BT2CONN_GALS_SLP_CTL        0x0460u
#define KLEE_CFG_ON_BT2CONN_GALS_SLP_STATUS     0x0464u
/* Reserved for platform_6899.h bgfsys_clr_host_csr() (not yet invoked here) */
#define KLEE_CFG_ON_HOST_CSR                    0x0600u         /* NEW on MT6899 */
#define KLEE_BT_CFG_HOST_CSR_CLR                0x000003FFu
#define KLEE_BT_FUNC_EN_B                       KLEE_BT_BIT(0)
#define KLEE_CONN_INFRA_RDY                     KLEE_BT_BIT(16)
#define KLEE_SLP_PROT_TX_EN_B                   KLEE_BT_BIT(0)
#define KLEE_SLP_PROT_RX_EN_B                   KLEE_BT_BIT(4)
#define KLEE_SLP_PROT_RX_ACK_B                  KLEE_BT_BIT(22)
#define KLEE_SLP_PROT_TX_ACK_B                  KLEE_BT_BIT(23)

/* CONN_INFRA_CFG (0x18011000) */
#define KLEE_CFG_VERSION                        0x0000u
#define KLEE_CFG_EMI_CTL_BT_REQ                 0x0118u         /* 0x18011118 (power_off clear) */
#define KLEE_BT_EMI_CTRL_BIT                    KLEE_BT_BIT(0)
#define KLEE_BT_SW_CONN_SRCCLKENA_BT            KLEE_BT_BIT(1)
#define KLEE_BT_SW_CONN_AP_BUS_REQ_BT           KLEE_BT_BIT(2)
#define KLEE_BT_SW_CONN_APSRC_REQ_BT            KLEE_BT_BIT(3)
#define KLEE_BT_INFRA_CTRL_BIT                  KLEE_BT_BIT(5)

/* CONN_WT_SLP_CTL_REG (0x18003000) */
#define KLEE_WT_SLP_WB_SLP_TOP_CK_2             0x0128u

/* CONN_DBG_CTL (0x18023000; MT6899 BGF_DRIVER_DUMP_BASE = 0x18023A00) */
#define KLEE_DBG_DUMP_OFF                       0x0A00u         /* MT6895 was 0x0000 (+0xA00 in code) */
#define KLEE_DBG_DUMP_PC_SEL                    0x0A04u
#define KLEE_DBG_DUMP_E20_OFF                   0x0E20u

/* CCIF4 & BGF SWIRQ (0x1803E000 / 0x1803F000) */
#define KLEE_CCIF4_BGF2AP_PCCIF_ACK             0x0014u         /* 0x1803E014, NEW on MT6899 */
#define KLEE_SWIRQ_MCUCIRQ                      0x000Cu         /* 0x1803F00C, NEW on MT6899 BEIF doorbell */
#define KLEE_SWIRQ_STATUS                       0x0010u         /* 0x1803F010 */
#define KLEE_SWIRQ_RESET                        0x0014u         /* 0x1803F014 */
#define KLEE_BGF_BTIF0_WAKEUP_OUT_B             (KLEE_BT_BIT(0) | KLEE_BT_BIT(1))
#define KLEE_BGF_FW_LOG_NOTIFY                  KLEE_BT_BIT(0)
#define KLEE_BGF_SUBSYS_CHIP_RESET              KLEE_BT_BIT(1)
#define KLEE_BGF_WHOLE_CHIP_RESET               KLEE_BT_BIT(2)
#define KLEE_BGF_FW2AP_NOTIFY                   KLEE_BT_BIT(3)  /* NEW on MT6899 */

/* CONN_HOST_CSR_TOP (0x18060000) */
#define KLEE_HCSR_BGF_LPCTL                     0x0030u
#define KLEE_HCSR_BGF_IRQ_STAT                  0x0034u
#define KLEE_HCSR_BGF_IRQ_EN                    0x0038u
#define KLEE_HCSR_BGF_IRQ_STAT2                 0x003Cu
#define KLEE_HCSR_CONN_SLP_PROT_CTRL            0x0184u
#define KLEE_HCSR_CONN_INFRA_WAKEUP_BT          0x01A8u
#define KLEE_HCSR_CONN_REMAP_ADDR               0x01C4u
#define KLEE_HCSR_CONN_MCU_PC                   0x022Cu
#define KLEE_HCSR_MAILBOX_STATUS                0x0268u
#define KLEE_HCSR_CONNSYS_PWR_STATES            0x0A10u
#define KLEE_HCSR_BGF_MONFLG_ON_OUT             0x0C00u
#define KLEE_HCSR_HOSTCSR2BGF_ON_DBG_SEL        0x0C04u
#define KLEE_BGF_HOST_SET_FW_OWN_B              KLEE_BT_BIT(0)
#define KLEE_BGF_HOST_CLR_FW_OWN_B              KLEE_BT_BIT(1)
#define KLEE_BGF_OWNER_STATE_SYNC_B             KLEE_BT_BIT(2)
#define KLEE_BGF_IRQ_FW_OWN_SET_B               KLEE_BT_BIT(0)
#define KLEE_BGFSYS_ON_ISO_EN_MASK              KLEE_BT_BITS(18, 19)
#define KLEE_BGFSYS_ON_ISO_EN_VAL               KLEE_BT_BIT(18)
#define KLEE_CONNINFRA_READY_B                  KLEE_BT_BIT(15)

/* BGFSYS Control (0x18800000) & Info (0x18812000) */
#define KLEE_BGF_MCCR                           0x0100u
#define KLEE_BGF_MCCR_SET                       0x0104u
#define KLEE_BGF_MCU_CFG_SW_DBG_CTL             0x016Cu
#define KLEE_BGF_CON_CR_AHB_AUTO_DIS            KLEE_BT_BIT(31)
#define KLEE_BGF_CON_CR_AHB_STOP                0x00000304u     /* MT6895 was BIT(2)=0x04! */
#define KLEE_BGF_INFO_IP_VER                    0x0000u
#define KLEE_BGF_INFO_HCLK_FRZ_WIN_EN           0x0100u
#define KLEE_BGF_HCLK_SWITCH_FRZ_WIN_B          KLEE_BT_BIT(2)
#define KLEE_BGF_CFG_MCUSYS_DLY_CHAIN_CTL       0x0284u
#define KLEE_BGF_RF_STATE_CTL                   0x001Cu         /* 0x1883401C BIT(8) go2idle */
#define KLEE_SYSRAM_BTSYS_DUMP                  0x0858u         /* 0x18053858 */
#define KLEE_INFRACFG_CCIF_ON_OFF               0x0BF0u         /* 0x10001BF0 BITS(24,31) */
#define KLEE_BGF2MD_PCCIF5_ACK                  0x0014u         /* 0x1025C014 0xFF */

/* Polling Limits (platform_base.h) */
#define KLEE_BT_POS_POLL_RTY                    100
#define KLEE_BT_IDLE_LOOP_RTY                   100

/* Legacy BTIF PIO Register Offsets (from hakios_mt6895_bt_pio.h) */
#define KLEE_BTIF_RBR                           0x00u
#define KLEE_BTIF_THR                           0x00u
#define KLEE_BTIF_IER                           0x04u
#define KLEE_BTIF_IIR                           0x08u
#define KLEE_BTIF_FIFOCTRL                      0x08u
#define KLEE_BTIF_FAKELCR                       0x0Cu
#define KLEE_BTIF_LSR                           0x14u
#define KLEE_BTIF_DMA_EN                        0x4Cu
#define KLEE_BTIF_TRI_LVL                       0x60u
#define KLEE_BTIF_WAK                           0x64u
#define KLEE_BTIF_HANDSHAKE                     0x6Cu
#define KLEE_BTIF_IER_RXFEN                     KLEE_BT_BIT(0)
#define KLEE_BTIF_IER_TXEEN                     KLEE_BT_BIT(1)
#define KLEE_BTIF_IIR_RX                        KLEE_BT_BIT(2)
#define KLEE_BTIF_LSR_DR                        KLEE_BT_BIT(0)
#define KLEE_BTIF_LSR_THRE                      KLEE_BT_BIT(5)
#define KLEE_BTIF_LSR_TEMT                      KLEE_BT_BIT(6)
#define KLEE_BTIF_FIFOCTRL_CLR_RX               KLEE_BT_BIT(1)
#define KLEE_BTIF_FIFOCTRL_CLR_TX               KLEE_BT_BIT(2)
#define KLEE_BTIF_DMA_EN_AUTORST                KLEE_BT_BIT(2)

/* ============================================================================
 * 2. WMT (0xFC6F), Patch Container & HCI Constants (hakios_mt6895_bt_wmt.h)
 * ============================================================================ */

#define KLEE_MTK_FW_PATCH_HDR_SIZE              32u
#define KLEE_MTK_FW_GD_SIZE                     64u
#define KLEE_MTK_FW_SEC_MAP_SIZE                64u
#define KLEE_MTK_SEC_MAP_COMMON_SIZE            12u
#define KLEE_MTK_SEC_MAP_SEND_SIZE              52u
#define KLEE_MTK_WMT_MAX_CHUNK                  250u
#define KLEE_MTK_WMT_MAX_HCI_PAYLOAD            255u

#define KLEE_HCI_OP_SET_EVENT_MASK              0x0C01u
#define KLEE_HCI_OP_RESET                       0x0C03u
#define KLEE_HCI_OP_READ_LOCAL_VER              0x1001u
#define KLEE_HCI_OP_LE_SET_EVENT_MASK           0x2001u
#define KLEE_HCI_OP_SET_BDADDR                  0xFC1Au
#define KLEE_HCI_OP_WMT                         0xFC6Fu

#define KLEE_WMT_OP_PATCH_DWNLD                 0x01u
#define KLEE_WMT_OP_FUNC_CTRL                   0x06u
#define KLEE_WMT_OP_RST                         0x07u
#define KLEE_WMT_OP_SEMAPHORE                   0x17u

#define KLEE_WMT_PKT_HEADER                     0x00u
#define KLEE_WMT_PKT_START                      0x01u
#define KLEE_WMT_PKT_CONTINUE                   0x02u
#define KLEE_WMT_PKT_END                        0x03u

#define KLEE_WMT_PATCH_UNDONE                   0u
#define KLEE_WMT_PATCH_PROGRESS                 1u
#define KLEE_WMT_PATCH_DONE                     2u
#define KLEE_WMT_ON_DONE                        3u
#define KLEE_WMT_ON_UNDONE                      4u
#define KLEE_WMT_ON_PROGRESS                    5u
#define KLEE_WMT_INVALID                        0xFFu

/* Optional Broadcom spoof target for iOS 27 bluetoothd (klee_bt_bcm=1) */
#define KLEE_BT_BCM_MANUFACTURER                0x000Fu
#define KLEE_BT_BCM_LMP_SUBVER                  0x4383u

#define KLEE_BT_BIN_MCU_PREFIX                  "soc7_0_ram_mcu_1"
#define KLEE_BT_BIN_BT_PREFIX                   "soc7_0_ram_bt_1"

/* MT6899 BEIF EMI structures (btmtk_beif.c) */
struct klee_beif_header {
	uint32_t key;
	uint32_t version;
	uint32_t host_ctrl_offset;
	uint32_t fw_ctrl_offset;
	uint32_t h2c_buf_offset;
	uint32_t h2c_buf_size;
	uint32_t c2h_buf_offset;
	uint32_t c2h_buf_size;
};

struct klee_beif_ctrl {
	uint32_t tx_push;
	uint32_t rx_pop;
	uint32_t dir;
	uint32_t mode;
	uint32_t burst_size;
	uint32_t packet_size;
	uint32_t status;
	uint32_t guardp;
};

/* MT6899 EMI patch header (btmtk_mt66xx.c: 48 bytes) */
struct __attribute__((packed)) klee_fw_patch_emi_hdr {
	uint8_t  date_time[16];
	uint8_t  plat[4];
	uint16_t hw_ver;
	uint16_t sw_ver;
	uint8_t  emi_addr[4];
	uint32_t subsys_id;
	uint8_t  reserved[14];
	uint16_t crc;
};

_Static_assert(sizeof(struct klee_beif_header) == 32, "beif_header must be 32B");
_Static_assert(sizeof(struct klee_beif_ctrl) == 32, "beif_ctrl must be 32B");
_Static_assert(sizeof(struct klee_fw_patch_emi_hdr) == 48, "fw_patch_emi_hdr must be 48B");

/* ============================================================================
 * 3. Driver State
 * ============================================================================ */

enum klee_bt_transport_kind {
	KLEE_BT_XPORT_BEIF = 0,         /* MT6899 native SUPPORT_BEIF=1 */
	KLEE_BT_XPORT_BTIF = 1,         /* legacy BTIF PIO fallback */
};

struct klee_bt_state {
	uint32_t mode;                  /* boot-arg klee_bt=0..4 */
	uint32_t transport;             /* klee_bt_transport=0 (BEIF) | 1 (BTIF) */
	uint32_t bcm_spoof;             /* klee_bt_bcm=1 -> 0x000F / 0x4383 */
	uint32_t flavor;                /* '0' (auto/unset), '1', 'a', 'b' */

	bool probed;
	bool powered;
	bool xport_ready;
	bool hci_ready;
	bool host_started;

	/* Mapped MMIO bases */
	vm_offset_t rgu;                /* 0x18000000 */
	vm_offset_t cfg_on;             /* 0x18001000 */
	vm_offset_t wt_slp;             /* 0x18003000 */
	vm_offset_t cfg;                /* 0x18011000 */
	vm_offset_t dbg_ctl;            /* 0x18023000 */
	vm_offset_t ccif4;              /* 0x1803E000 */
	vm_offset_t swirq;              /* 0x1803F000 (deferred until Step 2+) */
	vm_offset_t sysram_sw;          /* 0x18053000 */
	vm_offset_t host_csr;           /* 0x18060000 */
	vm_offset_t sema;               /* 0x18071000 */
	vm_offset_t bgf;                /* 0x18800000 */
	vm_offset_t bgf_info;           /* 0x18812000 */
	vm_offset_t bgf_cfg;            /* 0x18820000 */
	vm_offset_t bgf_rf;             /* 0x18834000 */
	vm_offset_t infracfg_ao;        /* 0x10001000 */
	vm_offset_t bgf2md;             /* 0x1025C000 */
	vm_offset_t btif;               /* 0x1100C000 (optional) */
	vm_offset_t emi;                /* 0x87e00000 (mapped lazily for BEIF/EMI FW) */

	/* BEIF ring pointers */
	volatile uint8_t *beif_base;
	volatile struct klee_beif_header *beif_hdr;
	volatile struct klee_beif_ctrl *beif_host;
	volatile struct klee_beif_ctrl *beif_fw;
	uint32_t beif_h2c_off;
	uint32_t beif_h2c_size;
	uint32_t beif_c2h_off;
	uint32_t beif_c2h_size;

	/* H4 RX reassembly buffer (sized to BT_H4_MOST in BSS; drains oversized frames) */
	uint8_t rx_reasm[BT_H4_MOST];
	uint32_t rx_reasm_len;
	uint32_t rx_discard_rem;

	/* Probed IDs & identity */
	uint32_t conn_cfg_id;
	uint32_t bgf_ip_ver;
	uint32_t pwr_states;
	uint32_t mcu_dbg_ctl;
	uint32_t btif_lsr;
	uint32_t real_mfr;
	uint32_t real_lmp_subver;
	uint8_t  bdaddr[6];
	bool     bdaddr_valid;

	/* Firmware loader bookkeeping */
	uint32_t fw_sections;
	bool     fw_loaded;

	/* Cross-thread wake signal for bt_host.c carry() */
	volatile int kick_flag;
	bool     lock_inited;
	lck_grp_t *lck_grp;
	lck_mtx_t *tx_lock;
	lck_mtx_t *rx_lock;
};

static struct klee_bt_state g_klee_bt;

/* ============================================================================
 * 4. Low-Level MMIO & Barrier Helpers
 * ============================================================================ */

static inline uint32_t
klee_bt_rd32(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + (vm_offset_t)off);
}

static inline void
klee_bt_wr32(vm_offset_t base, uint32_t off, uint32_t val)
{
	*(volatile uint32_t *)(base + (vm_offset_t)off) = val;
}

static inline void
klee_bt_set32(vm_offset_t base, uint32_t off, uint32_t bits)
{
	klee_bt_wr32(base, off, klee_bt_rd32(base, off) | bits);
}

static inline void
klee_bt_clr32(vm_offset_t base, uint32_t off, uint32_t bits)
{
	klee_bt_wr32(base, off, klee_bt_rd32(base, off) & ~bits);
}

static inline void
klee_bt_dmb(void)
{
	__asm__ volatile("dmb sy" ::: "memory");
}

static inline uint16_t
klee_bt_le16_rd(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint16_t
klee_bt_be16_rd(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline uint32_t
klee_bt_le32_rd(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void
klee_bt_le16_wr(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xFFu);
	p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void
klee_bt_ensure_lock(struct klee_bt_state *st)
{
	if (!st->lock_inited) {
		st->lck_grp = lck_grp_alloc_init("klee-bt", LCK_GRP_ATTR_NULL);
		if (st->lck_grp != NULL) {
			st->tx_lock = lck_mtx_alloc_init(st->lck_grp, LCK_ATTR_NULL);
			st->rx_lock = lck_mtx_alloc_init(st->lck_grp, LCK_ATTR_NULL);
		}
		st->lock_inited = (st->tx_lock != NULL && st->rx_lock != NULL);
	}
}

static inline void
klee_bt_tx_lock(struct klee_bt_state *st)
{
	if (st->tx_lock != NULL) {
		lck_mtx_lock(st->tx_lock);
	}
}

static inline void
klee_bt_tx_unlock(struct klee_bt_state *st)
{
	if (st->tx_lock != NULL) {
		lck_mtx_unlock(st->tx_lock);
	}
}

static inline void
klee_bt_rx_lock(struct klee_bt_state *st)
{
	if (st->rx_lock != NULL) {
		lck_mtx_lock(st->rx_lock);
	}
}

static inline void
klee_bt_rx_unlock(struct klee_bt_state *st)
{
	if (st->rx_lock != NULL) {
		lck_mtx_unlock(st->rx_lock);
	}
}

/* Poll (rd32(base, off) & mask) == expect; returns 0 on match, -ETIMEDOUT otherwise. */
static inline int
klee_bt_poll_eq(vm_offset_t base, uint32_t off, uint32_t mask, uint32_t expect,
                int retries, uint32_t us_step, uint32_t *out_last)
{
	uint32_t v = 0;

	for (int i = 0; i < retries; i++) {
		v = klee_bt_rd32(base, off);
		if ((v & mask) == expect) {
			if (out_last != NULL) {
				*out_last = v;
			}
			return 0;
		}
		if (us_step >= 1000u) {
			sleep_ms(us_step / 1000u);
		} else {
			sleep_us(us_step);
		}
	}
	if (out_last != NULL) {
		*out_last = v;
	}
	return -ETIMEDOUT;
}

/* ============================================================================
 * 5. Step 1: Mapping & Read-Only Probe (zero MMIO writes)
 * ============================================================================ */

static inline bool
klee_bt_map_core(struct klee_bt_state *st)
{
	if (st->rgu == 0)         st->rgu         = ml_io_map(KLEE_BT_RGU_PHYS, KLEE_BT_RGU_SIZE);
	if (st->cfg_on == 0)      st->cfg_on      = ml_io_map(KLEE_BT_CFG_ON_PHYS, KLEE_BT_CFG_ON_SIZE);
	if (st->wt_slp == 0)      st->wt_slp      = ml_io_map(KLEE_BT_WT_SLP_PHYS, KLEE_BT_WT_SLP_SIZE);
	if (st->cfg == 0)         st->cfg         = ml_io_map(KLEE_BT_CFG_PHYS, KLEE_BT_CFG_SIZE);
	if (st->dbg_ctl == 0)     st->dbg_ctl     = ml_io_map(KLEE_BT_DBG_CTL_PHYS, KLEE_BT_DBG_CTL_SIZE);
	if (st->ccif4 == 0)       st->ccif4       = ml_io_map(KLEE_BT_CCIF4_PHYS, KLEE_BT_CCIF4_SIZE);
	if (st->sysram_sw == 0)   st->sysram_sw   = ml_io_map(KLEE_BT_SYSRAM_SW_PHYS, KLEE_BT_SYSRAM_SW_SIZE);
	if (st->host_csr == 0)    st->host_csr    = ml_io_map(KLEE_BT_HOST_CSR_PHYS, KLEE_BT_HOST_CSR_SIZE);
	if (st->sema == 0)        st->sema        = ml_io_map(KLEE_BT_SEMA_PHYS, KLEE_BT_SEMA_SIZE);
	if (st->bgf == 0)         st->bgf         = ml_io_map(KLEE_BT_BGF_PHYS, KLEE_BT_BGF_SIZE);
	if (st->bgf_info == 0)    st->bgf_info    = ml_io_map(KLEE_BT_BGF_INFO_PHYS, KLEE_BT_BGF_INFO_SIZE);
	if (st->bgf_cfg == 0)     st->bgf_cfg     = ml_io_map(KLEE_BT_BGF_CFG_PHYS, KLEE_BT_BGF_CFG_SIZE);
	if (st->bgf_rf == 0)      st->bgf_rf      = ml_io_map(KLEE_BT_BGF_RF_PHYS, KLEE_BT_BGF_RF_SIZE);
	if (st->infracfg_ao == 0) st->infracfg_ao = ml_io_map(KLEE_BT_INFRACFG_AO_PHYS, KLEE_BT_INFRACFG_AO_SIZE);
	if (st->bgf2md == 0)      st->bgf2md      = ml_io_map(KLEE_BT_BGF2MD_PHYS, KLEE_BT_BGF2MD_SIZE);

	if (st->transport == KLEE_BT_XPORT_BTIF && st->btif == 0) {
		st->btif = ml_io_map(KLEE_BT_BTIF_PHYS, KLEE_BT_BTIF_SIZE);
	}

	return (st->rgu != 0 && st->cfg_on != 0 && st->cfg != 0 &&
	        st->host_csr != 0 && st->bgf != 0 && st->bgf_info != 0);
}

static inline int
klee_bt_probe_readonly(struct klee_bt_state *st)
{
	uint32_t wakeup, pwrctrl1, off_ack, on_ack, lpctl, mcu_pc, mbox, beif_key = 0;

	if (!klee_bt_map_core(st)) {
		darwin_say("klee-bt: core MMIO map failed\n");
		return -ENOMEM;
	}

	/* Strictly read-only CSR snapshot (no writes; skips 0x1803F000 which is absent from DT). */
	st->conn_cfg_id = 0u;
	st->pwr_states  = klee_bt_rd32(st->host_csr, KLEE_HCSR_CONNSYS_PWR_STATES);
	wakeup          = klee_bt_rd32(st->host_csr, KLEE_HCSR_CONN_INFRA_WAKEUP_BT);
	pwrctrl1        = klee_bt_rd32(st->cfg_on, KLEE_CFG_ON_PWRCTRL1);
	lpctl           = klee_bt_rd32(st->host_csr, KLEE_HCSR_BGF_LPCTL);
	mcu_pc          = klee_bt_rd32(st->host_csr, KLEE_HCSR_CONN_MCU_PC);
	mbox            = klee_bt_rd32(st->host_csr, KLEE_HCSR_MAILBOX_STATUS);
	on_ack          = klee_bt_rd32(st->rgu, KLEE_RGU_BGFSYS_ON_TOP_PWR_ACK_ST);
	off_ack         = klee_bt_rd32(st->rgu, KLEE_RGU_BGFSYS_OFF_TOP_PWR_ACK_ST);

	/* Only read CONN_INFRA_CFG version (0x18011000) when wakeup and CONN_INFRA_RDY are asserted. */
	if (wakeup != 0u && (pwrctrl1 & KLEE_CONN_INFRA_RDY) != 0u) {
		st->conn_cfg_id = klee_bt_rd32(st->cfg, KLEE_CFG_VERSION);
	} else {
		darwin_say("klee-bt: CONN_INFRA_RDY not asserted (wake=0x%08x pwrctrl1=0x%08x); "
		           "skipping 0x18011000 read\n", wakeup, pwrctrl1);
	}

	/* Only read BGFSYS IP version / sw_dbg_ctl if ISO_EN indicates BGF is already powered. */
	if ((st->pwr_states & KLEE_BGFSYS_ON_ISO_EN_MASK) == KLEE_BGFSYS_ON_ISO_EN_VAL) {
		st->bgf_ip_ver  = klee_bt_rd32(st->bgf_info, KLEE_BGF_INFO_IP_VER);
		st->mcu_dbg_ctl = klee_bt_rd32(st->bgf, KLEE_BGF_MCU_CFG_SW_DBG_CTL);
	}

	if (st->btif != 0) {
		st->btif_lsr = klee_bt_rd32(st->btif, KLEE_BTIF_LSR);
	}

	/* Read-only EMI bounds check (mblock-45 = 0x87e00000, size 0x00d00000, ro-bt = 0x002e0000). */
	if ((KLEE_BT_BEIF_EMI_OFFSET + KLEE_BT_BEIF_EMI_SIZE) <= KLEE_BT_EMI_SIZE &&
	    KLEE_BT_EMI_SIZE <= KLEE_BT_EMI_RESERVE_SIZE) {
		if (st->emi == 0) {
			st->emi = ml_io_map(KLEE_BT_EMI_PHYS + KLEE_BT_BEIF_EMI_OFFSET,
			                    KLEE_BT_BEIF_EMI_SIZE);
		}
		if (st->emi != 0) {
			beif_key = klee_bt_rd32(st->emi, 0);
		}
	}

	darwin_say("klee-bt: probe ro: cfg_id=0x%08x(exp 0x%08x) pwr=0x%08x wake=0x%08x "
	           "on_ack=0x%08x off_ack=0x%08x lpctl=0x%08x pc=0x%08x mbox=0x%08x "
	           "bgf_ver=0x%08x(exp 0x%08x) dbg=0x%08x beif@0x%llx key=0x%08x btif_lsr=0x%08x\n",
	           st->conn_cfg_id, KLEE_BT_CONN_INFRA_CFG_ID,
	           st->pwr_states, wakeup, on_ack, off_ack, lpctl, mcu_pc, mbox,
	           st->bgf_ip_ver, KLEE_BT_BGF_IP_VER_ID, st->mcu_dbg_ctl,
	           (unsigned long long)(KLEE_BT_EMI_PHYS + KLEE_BT_BEIF_EMI_OFFSET),
	           beif_key, st->btif_lsr);
	darwin_say("klee-bt: emi layout: base=0x%llx reserve=0x%x emi=0x%x ro_bt=0x%x "
	           "beif_off=0x%x beif_sz=0x%x xport=%s bcm_spoof=%u flavor=%c\n",
	           (unsigned long long)KLEE_BT_EMI_PHYS, KLEE_BT_EMI_RESERVE_SIZE,
	           KLEE_BT_EMI_SIZE, KLEE_BT_EMI_RO_BT_SIZE,
	           KLEE_BT_BEIF_EMI_OFFSET, KLEE_BT_BEIF_EMI_SIZE,
	           st->transport == KLEE_BT_XPORT_BEIF ? "BEIF" : "BTIF-PIO",
	           st->bcm_spoof, (char)(st->flavor ? st->flavor : '0'));

	st->probed = true;
	return 0;
}

/* ============================================================================
 * 6. Step 2: CONNINFRA Ready, BGF Power On/Off & FW-Own (platform_6899.h)
 * ============================================================================ */

static inline bool
klee_bt_is_bus_timeout(const struct klee_bt_state *st)
{
	uint32_t mbox = klee_bt_rd32(st->host_csr, KLEE_HCSR_MAILBOX_STATUS);

	if (mbox != 0u && (mbox & 0xFF000000u) != 0x87000000u) {
		darwin_say("klee-bt: BGF bus timeout mailbox=0x%08x\n", mbox);
		return true;
	}
	return false;
}

static inline int
klee_bt_check_conninfra_ready(struct klee_bt_state *st)
{
	uint32_t v = 0;

	/* MT6899 retries wakeup up to 3 times (MT6895 only tried once). */
	for (int outer = 0; outer < 3; outer++) {
		bool id_ready = false;

		klee_bt_set32(st->host_csr, KLEE_HCSR_CONN_INFRA_WAKEUP_BT, KLEE_BT_BIT(0));
		sleep_us(200);

		for (int i = 0; i < 10; i++) {
			v = klee_bt_rd32(st->host_csr, KLEE_HCSR_CONN_INFRA_WAKEUP_BT);
			if (v != 0u) {
				break;
			}
			klee_bt_set32(st->host_csr, KLEE_HCSR_CONN_INFRA_WAKEUP_BT, KLEE_BT_BIT(0));
			sleep_ms(1);
		}

		for (int i = 0; i < 10; i++) {
			v = klee_bt_rd32(st->cfg, KLEE_CFG_VERSION);
			if (v == KLEE_BT_CONN_INFRA_CFG_ID) {
				st->conn_cfg_id = v;
				id_ready = true;
				break;
			}
			sleep_ms(1);
		}

		if (id_ready) {
			if (klee_bt_poll_eq(st->cfg_on, KLEE_CFG_ON_PWRCTRL1,
			                    KLEE_CONN_INFRA_RDY, KLEE_CONN_INFRA_RDY,
			                    10, 500, &v) == 0) {
				return 0;
			}
			darwin_say("klee-bt: conninfra pwrctrl1 not ready (0x%08x), try %d/3\n",
			           v, outer + 1);
		} else {
			darwin_say("klee-bt: conninfra cfg_id=0x%08x != 0x%08x, try %d/3\n",
			           v, KLEE_BT_CONN_INFRA_CFG_ID, outer + 1);
		}
	}

	return -EIO;
}

static inline void
klee_bt_dump_power_error(struct klee_bt_state *st)
{
	uint32_t pc = klee_bt_rd32(st->host_csr, KLEE_HCSR_CONN_MCU_PC);
	uint32_t pwr = klee_bt_rd32(st->host_csr, KLEE_HCSR_CONNSYS_PWR_STATES);
	uint32_t off_ack = klee_bt_rd32(st->rgu, KLEE_RGU_BGFSYS_OFF_TOP_PWR_ACK_ST);
	uint32_t h0 = 0, h1 = 0, h2 = 0;

	if (st->dbg_ctl != 0) {
		h0 = klee_bt_rd32(st->dbg_ctl, KLEE_DBG_DUMP_OFF + 0x0u);
		h1 = klee_bt_rd32(st->dbg_ctl, KLEE_DBG_DUMP_OFF + 0x4u);
		h2 = klee_bt_rd32(st->dbg_ctl, KLEE_DBG_DUMP_OFF + 0x8u);
	}
	darwin_say("klee-bt: err dump pc=0x%08x pwr=0x%08x off_ack=0x%08x "
	           "dbg_ctl[A00..A08]=0x%08x 0x%08x 0x%08x\n",
	           pc, pwr, off_ack, h0, h1, h2);
}

static inline int
klee_bt_bgfsys_power_off(struct klee_bt_state *st)
{
	uint32_t v = 0;
	int rc = 0;

	if (klee_bt_check_conninfra_ready(st) != 0) {
		return -EIO;
	}

	/* MT6899 additions: BTSYS status read + RF go2idle pulse */
	if (st->sysram_sw != 0) {
		darwin_say("klee-bt: btsys 0x18053858=0x%08x\n",
		           klee_bt_rd32(st->sysram_sw, KLEE_SYSRAM_BTSYS_DUMP));
	}
	if (st->bgf_rf != 0) {
		klee_bt_set32(st->bgf_rf, KLEE_BGF_RF_STATE_CTL, KLEE_BT_BIT(8));
		sleep_us(15);
		klee_bt_clr32(st->bgf_rf, KLEE_BGF_RF_STATE_CTL, KLEE_BT_BIT(8));
	}

	/* Enable GALS sleep protect: bt2conn TX/RX, then conn2bt TX/RX.
	 * Abort before destructive power/reset steps if any ACK times out. */
	klee_bt_set32(st->cfg_on, KLEE_CFG_ON_BT2CONN_GALS_SLP_CTL, KLEE_SLP_PROT_TX_EN_B);
	if (klee_bt_poll_eq(st->cfg_on, KLEE_CFG_ON_BT2CONN_GALS_SLP_STATUS,
	                    KLEE_SLP_PROT_TX_ACK_B, KLEE_SLP_PROT_TX_ACK_B,
	                    KLEE_BT_POS_POLL_RTY, 500, &v) != 0) {
		darwin_say("klee-bt: power_off abort: bt2conn TX GALS timeout (0x%08x)\n", v);
		klee_bt_clr32(st->host_csr, KLEE_HCSR_CONN_INFRA_WAKEUP_BT, KLEE_BT_BIT(0));
		return -ETIMEDOUT;
	}
	klee_bt_set32(st->cfg_on, KLEE_CFG_ON_BT2CONN_GALS_SLP_CTL, KLEE_SLP_PROT_RX_EN_B);
	if (klee_bt_poll_eq(st->cfg_on, KLEE_CFG_ON_BT2CONN_GALS_SLP_STATUS,
	                    KLEE_SLP_PROT_RX_ACK_B, KLEE_SLP_PROT_RX_ACK_B,
	                    KLEE_BT_POS_POLL_RTY, 500, &v) != 0) {
		darwin_say("klee-bt: power_off abort: bt2conn RX GALS timeout (0x%08x)\n", v);
		klee_bt_clr32(st->host_csr, KLEE_HCSR_CONN_INFRA_WAKEUP_BT, KLEE_BT_BIT(0));
		return -ETIMEDOUT;
	}
	klee_bt_set32(st->cfg_on, KLEE_CFG_ON_CONN2BT_GALS_SLP_CTL, KLEE_SLP_PROT_TX_EN_B);
	if (klee_bt_poll_eq(st->cfg_on, KLEE_CFG_ON_CONN2BT_GALS_SLP_STATUS,
	                    KLEE_SLP_PROT_TX_ACK_B, KLEE_SLP_PROT_TX_ACK_B,
	                    KLEE_BT_POS_POLL_RTY, 500, &v) != 0) {
		darwin_say("klee-bt: power_off abort: conn2bt TX GALS timeout (0x%08x)\n", v);
		klee_bt_clr32(st->host_csr, KLEE_HCSR_CONN_INFRA_WAKEUP_BT, KLEE_BT_BIT(0));
		return -ETIMEDOUT;
	}
	klee_bt_set32(st->cfg_on, KLEE_CFG_ON_CONN2BT_GALS_SLP_CTL, KLEE_SLP_PROT_RX_EN_B);
	if (klee_bt_poll_eq(st->cfg_on, KLEE_CFG_ON_CONN2BT_GALS_SLP_STATUS,
	                    KLEE_SLP_PROT_RX_ACK_B, KLEE_SLP_PROT_RX_ACK_B,
	                    KLEE_BT_POS_POLL_RTY, 500, &v) != 0) {
		darwin_say("klee-bt: power_off abort: conn2bt RX GALS timeout (0x%08x)\n", v);
		klee_bt_clr32(st->host_csr, KLEE_HCSR_CONN_INFRA_WAKEUP_BT, KLEE_BT_BIT(0));
		return -ETIMEDOUT;
	}

	/* Disable BT function & power off BGFSYS ON & assert n10 CPU reset */
	klee_bt_clr32(st->cfg_on, KLEE_CFG_ON_BT_PWRCTLCR0, KLEE_BT_FUNC_EN_B);
	v = KLEE_BGF_PWR_OFF_KEY |
	    (klee_bt_rd32(st->rgu, KLEE_RGU_BGFSYS_ON_TOP_PWR_CTL) &
	     ~(KLEE_BT_BITS(16, 31) | KLEE_BGF_PWR_CTL_B));
	klee_bt_wr32(st->rgu, KLEE_RGU_BGFSYS_ON_TOP_PWR_CTL, v);
	klee_bt_clr32(st->rgu, KLEE_RGU_BGFSYS_CPU_SW_RST, KLEE_BGF_CPU_SW_RST_B);
	sleep_ms(1);

	/* Disable A-die top_ck_en_2 (0x18003128) */
	if (st->wt_slp != 0) {
		(void)klee_bt_rd32(st->wt_slp, KLEE_WT_SLP_WB_SLP_TOP_CK_2);
		sleep_us(55);
		klee_bt_clr32(st->wt_slp, KLEE_WT_SLP_WB_SLP_TOP_CK_2, KLEE_BT_BIT(0));
		if (klee_bt_poll_eq(st->wt_slp, KLEE_WT_SLP_WB_SLP_TOP_CK_2,
		                    KLEE_BT_BIT(1), 0u, KLEE_BT_POS_POLL_RTY, 500, &v) != 0) {
			rc = -ETIMEDOUT;
		}
	}

	/* Release BTSYS semaphores 0x18071200..0x18071260 + MT6899 SEMA_M1_SW_RST_B */
	if (st->sema != 0) {
		for (uint32_t off = 0x200u; off <= 0x260u; off += 4u) {
			klee_bt_set32(st->sema, off, 1u);
		}
	}
	klee_bt_clr32(st->rgu, KLEE_RGU_ON_SEMA_M1_SW_RST_B, KLEE_SEMA_M1_SW_RST_B);
	klee_bt_set32(st->rgu, KLEE_RGU_ON_SEMA_M1_SW_RST_B, KLEE_SEMA_M1_SW_RST_B);

	/* Clear bt_emi_req (0x18011118) */
	klee_bt_set32(st->cfg, KLEE_CFG_EMI_CTL_BT_REQ, KLEE_BT_EMI_CTRL_BIT);
	klee_bt_clr32(st->cfg, KLEE_CFG_EMI_CTL_BT_REQ, KLEE_BT_EMI_CTRL_BIT);
	klee_bt_set32(st->cfg, KLEE_CFG_EMI_CTL_BT_REQ, KLEE_BT_SW_CONN_SRCCLKENA_BT);
	klee_bt_clr32(st->cfg, KLEE_CFG_EMI_CTL_BT_REQ,
	              KLEE_BT_SW_CONN_SRCCLKENA_BT | KLEE_BT_SW_CONN_AP_BUS_REQ_BT |
	              KLEE_BT_SW_CONN_APSRC_REQ_BT);
	klee_bt_set32(st->cfg, KLEE_CFG_EMI_CTL_BT_REQ, KLEE_BT_INFRA_CTRL_BIT);
	klee_bt_clr32(st->cfg, KLEE_CFG_EMI_CTL_BT_REQ, KLEE_BT_INFRA_CTRL_BIT);

	/* MD coex CCIF off */
	if (st->infracfg_ao != 0) {
		klee_bt_wr32(st->infracfg_ao, KLEE_INFRACFG_CCIF_ON_OFF, KLEE_BT_BITS(24, 31));
	}
	if (st->bgf2md != 0) {
		klee_bt_wr32(st->bgf2md, KLEE_BGF2MD_PCCIF5_ACK, 0xFFu);
	}

	klee_bt_clr32(st->host_csr, KLEE_HCSR_CONN_INFRA_WAKEUP_BT, KLEE_BT_BIT(0));
	st->powered = false;
	return rc;
}

static inline int
klee_bt_bgfsys_power_on(struct klee_bt_state *st)
{
	uint32_t v = 0;
	bool bgf_on_enabled = false;
	int rc;

	/* 0. Ensure CONNINFRA is awake and CFG ID matches MT6899 (0x02050403). */
	rc = klee_bt_check_conninfra_ready(st);
	if (rc != 0) {
		darwin_say("klee-bt: conninfra wakeup failed\n");
		return rc;
	}

	/* 1. MD coex CCIF on (0x10001BF0[31:24] = 0xFF). */
	if (st->infracfg_ao != 0) {
		klee_bt_wr32(st->infracfg_ao, KLEE_INFRACFG_CCIF_ON_OFF, KLEE_BT_BITS(24, 31));
	}

	/* 2. Assert n10 CPU SW reset. */
	klee_bt_clr32(st->rgu, KLEE_RGU_BGFSYS_CPU_SW_RST, KLEE_BGF_CPU_SW_RST_B);

	/* 3. Power on BGFSYS ON domain. */
	v = KLEE_BGF_PWR_ON_KEY |
	    (klee_bt_rd32(st->rgu, KLEE_RGU_BGFSYS_ON_TOP_PWR_CTL) &
	     ~(KLEE_BT_BITS(16, 31) | KLEE_BGF_PWR_CTL_B));
	klee_bt_wr32(st->rgu, KLEE_RGU_BGFSYS_ON_TOP_PWR_CTL, v);
	bgf_on_enabled = true;

	/* 4. Poll BGFSYS_ON ISO_EN state. */
	if (klee_bt_poll_eq(st->host_csr, KLEE_HCSR_CONNSYS_PWR_STATES,
	                    KLEE_BGFSYS_ON_ISO_EN_MASK, KLEE_BGFSYS_ON_ISO_EN_VAL,
	                    KLEE_BT_POS_POLL_RTY, 500, &v) != 0) {
		darwin_say("klee-bt: timeout waiting BGFSYS_ON_ISO_EN (0x%08x)\n", v);
		goto err;
	}

	/* 5. Enable BT function. */
	klee_bt_set32(st->cfg_on, KLEE_CFG_ON_BT_PWRCTLCR0, KLEE_BT_FUNC_EN_B);

	/* 6. Poll BGFSYS OFF top power ACKs (BIT(24) then BIT(0)). */
	if (klee_bt_poll_eq(st->rgu, KLEE_RGU_BGFSYS_OFF_TOP_PWR_ACK_ST,
	                    KLEE_BGF_OFF_PWR_ACK_B, KLEE_BGF_OFF_PWR_ACK_B,
	                    KLEE_BT_POS_POLL_RTY, 500, &v) != 0 ||
	    klee_bt_poll_eq(st->rgu, KLEE_RGU_BGFSYS_OFF_TOP_PWR_ACK_ST,
	                    KLEE_BGF_OFF_PWR_ACK_S, KLEE_BGF_OFF_PWR_ACK_S,
	                    KLEE_BT_POS_POLL_RTY, 500, &v) != 0) {
		darwin_say("klee-bt: timeout waiting BGFSYS OFF PWR_ACK (0x%08x)\n", v);
		goto err;
	}

	/* 7. Release GALS sleep protection (CONN2BT RX/TX, then BT2CONN RX/TX). */
	klee_bt_clr32(st->cfg_on, KLEE_CFG_ON_CONN2BT_GALS_SLP_CTL, KLEE_SLP_PROT_RX_EN_B);
	if (klee_bt_poll_eq(st->cfg_on, KLEE_CFG_ON_CONN2BT_GALS_SLP_STATUS,
	                    KLEE_SLP_PROT_RX_ACK_B, 0u, KLEE_BT_POS_POLL_RTY, 500, &v) != 0) {
		goto err_slp;
	}
	klee_bt_clr32(st->cfg_on, KLEE_CFG_ON_CONN2BT_GALS_SLP_CTL, KLEE_SLP_PROT_TX_EN_B);
	if (klee_bt_poll_eq(st->cfg_on, KLEE_CFG_ON_CONN2BT_GALS_SLP_STATUS,
	                    KLEE_SLP_PROT_TX_ACK_B, 0u, KLEE_BT_POS_POLL_RTY, 500, &v) != 0) {
		goto err_slp;
	}
	klee_bt_clr32(st->cfg_on, KLEE_CFG_ON_BT2CONN_GALS_SLP_CTL, KLEE_SLP_PROT_RX_EN_B);
	if (klee_bt_poll_eq(st->cfg_on, KLEE_CFG_ON_BT2CONN_GALS_SLP_STATUS,
	                    KLEE_SLP_PROT_RX_ACK_B, 0u, KLEE_BT_POS_POLL_RTY, 500, &v) != 0) {
		goto err_slp;
	}
	klee_bt_clr32(st->cfg_on, KLEE_CFG_ON_BT2CONN_GALS_SLP_CTL, KLEE_SLP_PROT_TX_EN_B);
	if (klee_bt_poll_eq(st->cfg_on, KLEE_CFG_ON_BT2CONN_GALS_SLP_STATUS,
	                    KLEE_SLP_PROT_TX_ACK_B, 0u, KLEE_BT_POS_POLL_RTY, 500, &v) != 0) {
		goto err_slp;
	}

	sleep_us(420);

	/* 8. Verify MT6899 BGF IP version (0x020A0000; MT6895 was 0x02060000). */
	st->bgf_ip_ver = klee_bt_rd32(st->bgf_info, KLEE_BGF_INFO_IP_VER);
	if (st->bgf_ip_ver != KLEE_BT_BGF_IP_VER_ID) {
		darwin_say("klee-bt: unexpected BGF IP version 0x%08x (exp 0x%08x)\n",
		           st->bgf_ip_ver, KLEE_BT_BGF_IP_VER_ID);
		goto err;
	}

	/* 9. Clear AHB auto-dis; set AHB + BTIF stop bits (0x304 on MT6899 vs 0x04 on MT6895!). */
	klee_bt_clr32(st->bgf, KLEE_BGF_MCCR, KLEE_BGF_CON_CR_AHB_AUTO_DIS);
	klee_bt_wr32(st->bgf, KLEE_BGF_MCCR_SET, KLEE_BGF_CON_CR_AHB_STOP);

	/* 10. MCU mem PDN delay chain dummy CR. */
	if (st->bgf_cfg != 0) {
		v = 0x80000u | (klee_bt_rd32(st->bgf_cfg, KLEE_BGF_CFG_MCUSYS_DLY_CHAIN_CTL) &
		                ~KLEE_BT_BITS(16, 19));
		klee_bt_wr32(st->bgf_cfg, KLEE_BGF_CFG_MCUSYS_DLY_CHAIN_CTL, v);
	}

	/* 11. Enable HCLK switch freeze window. */
	klee_bt_set32(st->bgf_info, KLEE_BGF_INFO_HCLK_FRZ_WIN_EN, KLEE_BGF_HCLK_SWITCH_FRZ_WIN_B);

	/* 12. Debug mux select & wait for conn_infra cmdbt restore done. */
	v = 0x300001u |
	    (klee_bt_rd32(st->host_csr, KLEE_HCSR_HOSTCSR2BGF_ON_DBG_SEL) & KLEE_BT_BITS(22, 31));
	klee_bt_wr32(st->host_csr, KLEE_HCSR_HOSTCSR2BGF_ON_DBG_SEL, v);
	if (klee_bt_poll_eq(st->host_csr, KLEE_HCSR_BGF_MONFLG_ON_OUT,
	                    KLEE_CONNINFRA_READY_B, KLEE_CONNINFRA_READY_B,
	                    KLEE_BT_POS_POLL_RTY, 500, &v) != 0) {
		darwin_say("klee-bt: timeout waiting conn_infra_rdy monflg (0x%08x)\n", v);
		goto err;
	}

	/* 13. Clear FW-own IRQs & ack AP2BGF CCIF4 (NEW on MT6899). */
	klee_bt_wr32(st->host_csr, KLEE_HCSR_BGF_IRQ_STAT, KLEE_BGF_IRQ_FW_OWN_SET_B);
	klee_bt_wr32(st->host_csr, KLEE_HCSR_BGF_IRQ_STAT2, KLEE_BGF_IRQ_FW_OWN_SET_B);
	if (st->ccif4 != 0) {
		klee_bt_wr32(st->ccif4, KLEE_CCIF4_BGF2AP_PCCIF_ACK, 0xFFu);
	}

	/* 14. Release n10 CPU reset & clear debug mux select. */
	klee_bt_set32(st->rgu, KLEE_RGU_BGFSYS_CPU_SW_RST, KLEE_BGF_CPU_SW_RST_B);
	v = klee_bt_rd32(st->host_csr, KLEE_HCSR_HOSTCSR2BGF_ON_DBG_SEL) & KLEE_BT_BITS(22, 31);
	klee_bt_wr32(st->host_csr, KLEE_HCSR_HOSTCSR2BGF_ON_DBG_SEL, v);

	/* 15. Poll BGF_MCU_CFG_SW_DBG_CTL == 0x1D1E (ROM init done, max ~500 ms). */
	if (klee_bt_poll_eq(st->bgf, KLEE_BGF_MCU_CFG_SW_DBG_CTL,
	                    0xFFFFFFFFu, KLEE_BT_MCU_SW_DBG_READY,
	                    KLEE_BT_IDLE_LOOP_RTY, 5000, &st->mcu_dbg_ctl) != 0) {
		darwin_say("klee-bt: MCU ROM did not reach 0x1D1E (got 0x%08x)\n", st->mcu_dbg_ctl);
		goto err;
	}

	/* 16. Map 0x1803F000 (BEIF doorbell / SW IRQ) only after BGF ROM is live. */
	if (st->swirq == 0) {
		st->swirq = ml_io_map(KLEE_BT_SWIRQ_PHYS, KLEE_BT_SWIRQ_SIZE);
	}
	if (st->swirq != 0) {
		klee_bt_wr32(st->swirq, KLEE_SWIRQ_RESET,
		             KLEE_BGF_FW_LOG_NOTIFY | KLEE_BGF_SUBSYS_CHIP_RESET);
	}

	/* Release CONN_INFRA force-on now that power-on finished. */
	klee_bt_clr32(st->host_csr, KLEE_HCSR_CONN_INFRA_WAKEUP_BT, KLEE_BT_BIT(0));
	st->powered = true;
	darwin_say("klee-bt: bgfsys_power_on OK (cfg=0x%08x bgf=0x%08x dbg=0x%08x)\n",
	           st->conn_cfg_id, st->bgf_ip_ver, st->mcu_dbg_ctl);
	return 0;

err_slp:
	darwin_say("klee-bt: timeout clearing GALS sleep protect (0x%08x)\n", v);
err:
	klee_bt_dump_power_error(st);
	klee_bt_clr32(st->host_csr, KLEE_HCSR_CONN_INFRA_WAKEUP_BT, KLEE_BT_BIT(0));
	if (bgf_on_enabled) {
		(void)klee_bt_bgfsys_power_off(st);
	}
	return -EIO;
}

static inline int
klee_bt_fw_own_clr(struct klee_bt_state *st)
{
	uint32_t v = 0;

	if (!st->powered || st->host_csr == 0) {
		return -ENODEV;
	}
	klee_bt_wr32(st->host_csr, KLEE_HCSR_BGF_LPCTL, KLEE_BGF_HOST_CLR_FW_OWN_B);
	if (klee_bt_poll_eq(st->host_csr, KLEE_HCSR_BGF_LPCTL,
	                    KLEE_BGF_OWNER_STATE_SYNC_B, 0u, 100, 1000, &v) != 0) {
		darwin_say("klee-bt: fw_own_clr timeout (lpctl=0x%08x)\n", v);
		return -ETIMEDOUT;
	}
	return 0;
}

/* ============================================================================
 * 7. Step 3: Transports — BEIF (MT6899 native) & BTIF PIO (fallback)
 * ============================================================================ */

static inline void
klee_bt_beif_notify_fw(const struct klee_bt_state *st)
{
	if (st->swirq != 0) {
		klee_bt_dmb();
		klee_bt_wr32(st->swirq, KLEE_SWIRQ_MCUCIRQ, KLEE_BGF_BTIF0_WAKEUP_OUT_B);
	}
}

static inline int
klee_bt_beif_reset(struct klee_bt_state *st)
{
	uint32_t buf_size = (KLEE_BT_BEIF_EMI_SIZE - (uint32_t)sizeof(struct klee_beif_header) -
	                     ((uint32_t)sizeof(struct klee_beif_ctrl) + KLEE_BT_BEIF_GUARD_BYTES) * 2u) / 2u;

	if (st->beif_base == NULL || buf_size < 1024u) {
		return -EINVAL;
	}

	st->beif_hdr  = (volatile struct klee_beif_header *)st->beif_base;
	st->beif_host = (volatile struct klee_beif_ctrl *)(st->beif_base + sizeof(struct klee_beif_header));
	st->beif_fw   = (volatile struct klee_beif_ctrl *)(st->beif_base + sizeof(struct klee_beif_header) +
	                                                   sizeof(struct klee_beif_ctrl));

	st->beif_h2c_off  = (uint32_t)(sizeof(struct klee_beif_header) + 2u * sizeof(struct klee_beif_ctrl));
	st->beif_h2c_size = buf_size;
	st->beif_c2h_off  = st->beif_h2c_off + st->beif_h2c_size + KLEE_BT_BEIF_GUARD_BYTES;
	st->beif_c2h_size = buf_size;

	st->beif_hdr->key              = KLEE_BT_BEIF_HEADER_KEY;
	st->beif_hdr->version          = KLEE_BT_BEIF_HEADER_VERSION;
	st->beif_hdr->host_ctrl_offset = (uint32_t)sizeof(struct klee_beif_header);
	st->beif_hdr->fw_ctrl_offset   = (uint32_t)(sizeof(struct klee_beif_header) +
	                                            sizeof(struct klee_beif_ctrl));
	st->beif_hdr->h2c_buf_offset   = st->beif_h2c_off;
	st->beif_hdr->h2c_buf_size     = st->beif_h2c_size;
	st->beif_hdr->c2h_buf_offset   = st->beif_c2h_off;
	st->beif_hdr->c2h_buf_size     = st->beif_c2h_size;

	st->beif_host->tx_push = 0;
	st->beif_host->rx_pop  = 0;
	st->beif_host->guardp  = KLEE_BT_BEIF_GUARD_PATTERN;
	st->beif_fw->tx_push   = 0;
	st->beif_fw->rx_pop    = 0;
	st->beif_fw->guardp    = KLEE_BT_BEIF_GUARD_PATTERN;

	for (uint32_t i = 0; i < buf_size; i++) {
		st->beif_base[st->beif_h2c_off + i] = 0;
		st->beif_base[st->beif_c2h_off + i] = 0;
	}
	for (uint32_t i = 0; i < KLEE_BT_BEIF_GUARD_BYTES / 4u; i++) {
		volatile uint32_t *g_h2c = (volatile uint32_t *)(st->beif_base + st->beif_h2c_off + buf_size + i * 4u);
		volatile uint32_t *g_c2h = (volatile uint32_t *)(st->beif_base + st->beif_c2h_off + buf_size + i * 4u);
		*g_h2c = KLEE_BT_BEIF_GUARD_PATTERN;
		*g_c2h = KLEE_BT_BEIF_GUARD_PATTERN;
	}
	klee_bt_dmb();
	st->rx_reasm_len = 0;
	st->rx_discard_rem = 0;
	return 0;
}

static inline int
klee_bt_beif_send(struct klee_bt_state *st, const uint8_t *buf, uint32_t len)
{
	if (st->beif_hdr == NULL || st->beif_host == NULL || st->beif_fw == NULL ||
	    st->beif_h2c_size == 0u || len == 0u || len >= st->beif_h2c_size) {
		return -EINVAL;
	}
	if (st->beif_hdr->key != KLEE_BT_BEIF_HEADER_KEY) {
		darwin_say("klee-bt: BEIF header key corrupt (0x%08x)\n", st->beif_hdr->key);
		return -EIO;
	}
	for (int retry = 0; retry < 100; retry++) {
		uint32_t push = st->beif_host->tx_push;
		uint32_t pop  = st->beif_fw->rx_pop;
		uint32_t space;

		if (push >= st->beif_h2c_size || pop >= st->beif_h2c_size) {
			darwin_say("klee-bt: BEIF H2C corrupt indices push=%u pop=%u size=%u\n",
			           push, pop, st->beif_h2c_size);
			return -EIO;
		}
		space = (push >= pop)
		    ? (st->beif_h2c_size - (push - pop) - 1u)
		    : (pop - push - 1u);

		if (space >= len) {
			for (uint32_t i = 0; i < len; i++) {
				st->beif_base[st->beif_h2c_off + ((push + i) % st->beif_h2c_size)] = buf[i];
			}
			klee_bt_dmb();
			st->beif_host->tx_push = (push + len) % st->beif_h2c_size;
			klee_bt_beif_notify_fw(st);
			return 0;
		}
		sleep_us(100);
	}
	return -ENOBUFS;
}

static inline int32_t
klee_bt_beif_pull_bytes(struct klee_bt_state *st, uint8_t *out, uint32_t cap)
{
	uint32_t push, pop, avail, take, i;

	if (st->beif_hdr == NULL || st->beif_host == NULL || st->beif_fw == NULL ||
	    st->beif_c2h_size == 0u) {
		return -EINVAL;
	}
	if (st->beif_hdr->key != KLEE_BT_BEIF_HEADER_KEY) {
		darwin_say("klee-bt: BEIF header key corrupt (0x%08x)\n", st->beif_hdr->key);
		return -EIO;
	}
	push = st->beif_fw->tx_push;
	pop  = st->beif_host->rx_pop;
	if (push >= st->beif_c2h_size || pop >= st->beif_c2h_size) {
		darwin_say("klee-bt: BEIF C2H corrupt indices push=%u pop=%u size=%u\n",
		           push, pop, st->beif_c2h_size);
		return -EIO;
	}
	if (push == pop || cap == 0u) {
		return 0;
	}
	klee_bt_dmb();
	avail = (push > pop) ? (push - pop) : (st->beif_c2h_size - pop + push);
	take  = (avail < cap) ? avail : cap;
	for (i = 0; i < take; i++) {
		out[i] = st->beif_base[st->beif_c2h_off + ((pop + i) % st->beif_c2h_size)];
	}
	klee_bt_dmb();
	st->beif_host->rx_pop = (pop + take) % st->beif_c2h_size;
	return (int32_t)take;
}

/* Legacy BTIF PIO helpers (hakios_mt6895_bt_pio.h rules: read-back sync & 0x08 RMW). */
static inline void
klee_btif_wr_sync(vm_offset_t base, uint32_t off, uint32_t val)
{
	klee_bt_wr32(base, off, val);
	(void)klee_bt_rd32(base, off);
}

static inline int
klee_btif_init_pio(struct klee_bt_state *st)
{
	uint32_t iir;

	if (st->btif == 0) {
		st->btif = ml_io_map(KLEE_BT_BTIF_PHYS, KLEE_BT_BTIF_SIZE);
	}
	if (st->btif == 0) {
		return -ENOMEM;
	}
	klee_btif_wr_sync(st->btif, KLEE_BTIF_FAKELCR, 0u);
	iir = klee_bt_rd32(st->btif, KLEE_BTIF_IIR);
	klee_btif_wr_sync(st->btif, KLEE_BTIF_FIFOCTRL,
	                  iir | KLEE_BTIF_FIFOCTRL_CLR_TX | KLEE_BTIF_FIFOCTRL_CLR_RX);
	klee_btif_wr_sync(st->btif, KLEE_BTIF_TRI_LVL, (8u << 0) | (1u << 4));
	klee_btif_wr_sync(st->btif, KLEE_BTIF_HANDSHAKE, 1u);
	klee_btif_wr_sync(st->btif, KLEE_BTIF_IER, KLEE_BTIF_IER_RXFEN | KLEE_BTIF_IER_TXEEN);
	klee_btif_wr_sync(st->btif, KLEE_BTIF_DMA_EN, KLEE_BTIF_DMA_EN_AUTORST);
	return 0;
}

static inline int
klee_btif_send_pio(struct klee_bt_state *st, const uint8_t *buf, uint32_t len)
{
	if (st->btif == 0) {
		return -ENODEV;
	}
	/* 0 -> 1 edge asserts wake */
	klee_btif_wr_sync(st->btif, KLEE_BTIF_WAK, 0u);
	klee_btif_wr_sync(st->btif, KLEE_BTIF_WAK, 1u);

	for (uint32_t i = 0; i < len; i++) {
		bool sent = false;

		for (uint32_t s = 0; s < 200000u; s++) {
			uint32_t lsr = klee_bt_rd32(st->btif, KLEE_BTIF_LSR);
			if ((lsr & (KLEE_BTIF_LSR_THRE | KLEE_BTIF_LSR_TEMT)) != 0u) {
				/* THR (0x00) is write-only; never read it back (that pops RBR). */
				klee_bt_wr32(st->btif, KLEE_BTIF_THR, buf[i]);
				sent = true;
				break;
			}
		}
		if (!sent) {
			return -ETIMEDOUT;
		}
	}
	return 0;
}

static inline int32_t
klee_btif_pull_bytes(struct klee_bt_state *st, uint8_t *out, uint32_t cap)
{
	uint32_t got = 0;

	if (st->btif == 0) {
		return -ENODEV;
	}
	while (got < cap) {
		uint32_t lsr = klee_bt_rd32(st->btif, KLEE_BTIF_LSR);
		uint32_t iir = klee_bt_rd32(st->btif, KLEE_BTIF_IIR);

		if ((lsr & KLEE_BTIF_LSR_DR) == 0u && (iir & KLEE_BTIF_IIR_RX) == 0u) {
			break;
		}
		out[got++] = (uint8_t)(klee_bt_rd32(st->btif, KLEE_BTIF_RBR) & 0xFFu);
	}
	return (int32_t)got;
}

static inline int
klee_bt_xport_init(struct klee_bt_state *st)
{
	if (st->transport == KLEE_BT_XPORT_BEIF) {
		if (st->swirq == 0) {
			darwin_say("klee-bt: BEIF requires swirq (0x%llx) mapped\n",
			           (unsigned long long)KLEE_BT_SWIRQ_PHYS);
			return -ENODEV;
		}
		if (st->emi == 0) {
			st->emi = ml_io_map(KLEE_BT_EMI_PHYS + KLEE_BT_BEIF_EMI_OFFSET,
			                    KLEE_BT_BEIF_EMI_SIZE);
		}
		if (st->emi == 0) {
			darwin_say("klee-bt: BEIF EMI map failed\n");
			return -ENOMEM;
		}
		st->beif_base = (volatile uint8_t *)st->emi;
		if (klee_bt_beif_reset(st) != 0) {
			darwin_say("klee-bt: BEIF reset failed\n");
			return -EIO;
		}
		st->xport_ready = true;
		darwin_say("klee-bt: BEIF ready @0x%llx h2c=%uB c2h=%uB irq=0x%llx\n",
		           (unsigned long long)(KLEE_BT_EMI_PHYS + KLEE_BT_BEIF_EMI_OFFSET),
		           st->beif_h2c_size, st->beif_c2h_size,
		           (unsigned long long)(KLEE_BT_SWIRQ_PHYS + KLEE_SWIRQ_MCUCIRQ));
		return 0;
	}

	if (klee_btif_init_pio(st) != 0 || st->btif == 0) {
		darwin_say("klee-bt: BTIF PIO init failed\n");
		return -EIO;
	}
	st->xport_ready = true;
	darwin_say("klee-bt: BTIF PIO ready @0x%llx\n", (unsigned long long)KLEE_BT_BTIF_PHYS);
	return 0;
}

/* Optional Broadcom Read_Local_Version (0x1001) spoof for iOS 27 bluetoothd. */
static inline void
klee_bt_maybe_spoof_version(struct klee_bt_state *st, uint8_t *h4, unsigned len)
{
	if (len >= 15u && h4[0] == BT_H4_EVENT && h4[1] == 0x0Eu &&
	    h4[4] == 0x01u && h4[5] == 0x10u && h4[6] == 0x00u) {
		st->real_mfr        = klee_bt_le16_rd(&h4[11]);
		st->real_lmp_subver = klee_bt_le16_rd(&h4[13]);
		if (st->bcm_spoof != 0u) {
			klee_bt_le16_wr(&h4[11], KLEE_BT_BCM_MANUFACTURER);
			klee_bt_le16_wr(&h4[13], KLEE_BT_BCM_LMP_SUBVER);
		}
	}
}

static inline int
klee_bt_h4_send_locked(struct klee_bt_state *st, const uint8_t *h4, unsigned len)
{
	if (!st->xport_ready || h4 == NULL || len == 0u) {
		return -ENODEV;
	}
	if (st->transport == KLEE_BT_XPORT_BEIF) {
		return klee_bt_beif_send(st, h4, len);
	}
	return klee_btif_send_pio(st, h4, len);
}

static inline int
klee_bt_h4_recv(struct klee_bt_state *st, uint8_t *h4, unsigned room, unsigned wait_ms)
{
	uint64_t deadline = now_ms() + wait_ms;

	if (!st->xport_ready || h4 == NULL || room < 3u) {
		return -ENODEV;
	}

	for (;;) {
		int ret_rc = 0;
		bool have_result = false;

		klee_bt_rx_lock(st);

		/* Drain tail of any previously discarded oversized frame. */
		if (st->rx_discard_rem > 0u) {
			uint8_t sink[256];
			uint32_t want = (st->rx_discard_rem < sizeof(sink))
			    ? st->rx_discard_rem : (uint32_t)sizeof(sink);
			int32_t got = (st->transport == KLEE_BT_XPORT_BEIF)
			    ? klee_bt_beif_pull_bytes(st, sink, want)
			    : klee_btif_pull_bytes(st, sink, want);
			if (got < 0) {
				klee_bt_rx_unlock(st);
				return got;
			}
			st->rx_discard_rem -= (uint32_t)got;
			if (st->rx_discard_rem > 0u) {
				klee_bt_rx_unlock(st);
				if (__atomic_exchange_n(&st->kick_flag, 0, __ATOMIC_ACQ_REL) != 0) {
					return 0;
				}
				if (wait_ms == 0u || now_ms() >= deadline) {
					return 0;
				}
				sleep_ms(1);
				continue;
			}
		}

		/* Pull any available transport bytes into reassembly buffer. */
		if (st->rx_reasm_len < sizeof(st->rx_reasm)) {
			uint32_t space = (uint32_t)sizeof(st->rx_reasm) - st->rx_reasm_len;
			int32_t got = (st->transport == KLEE_BT_XPORT_BEIF)
			    ? klee_bt_beif_pull_bytes(st, st->rx_reasm + st->rx_reasm_len, space)
			    : klee_btif_pull_bytes(st, st->rx_reasm + st->rx_reasm_len, space);
			if (got < 0) {
				klee_bt_rx_unlock(st);
				return got;
			}
			st->rx_reasm_len += (uint32_t)got;
		}

		/* Check if we hold a complete H4 packet from the controller. */
		if (st->rx_reasm_len > 0u) {
			uint8_t t = st->rx_reasm[0];
			if (t != BT_H4_ACL && t != BT_H4_SCO && t != BT_H4_EVENT && t != BT_H4_ISO) {
				/* Resync: discard one stray byte. */
				memmove(st->rx_reasm, st->rx_reasm + 1, st->rx_reasm_len - 1u);
				st->rx_reasm_len--;
				klee_bt_rx_unlock(st);
				continue;
			}
			unsigned full = bt_h4_length(st->rx_reasm, st->rx_reasm_len);
			if (full > sizeof(st->rx_reasm)) {
				/* Oversized frame exceeds reassembly buffer: discard & drain tail. */
				st->rx_discard_rem = full - st->rx_reasm_len;
				st->rx_reasm_len = 0u;
				ret_rc = -EMSGSIZE;
				have_result = true;
			} else if (full > 0u && full <= st->rx_reasm_len) {
				if (full > room) {
					memmove(st->rx_reasm, st->rx_reasm + full, st->rx_reasm_len - full);
					st->rx_reasm_len -= full;
					ret_rc = -EMSGSIZE;
					have_result = true;
				} else {
					memcpy(h4, st->rx_reasm, full);
					memmove(st->rx_reasm, st->rx_reasm + full, st->rx_reasm_len - full);
					st->rx_reasm_len -= full;
					klee_bt_maybe_spoof_version(st, h4, full);
					ret_rc = (int)full;
					have_result = true;
				}
			}
		}

		klee_bt_rx_unlock(st);

		if (have_result) {
			return ret_rc;
		}
		if (__atomic_exchange_n(&st->kick_flag, 0, __ATOMIC_ACQ_REL) != 0) {
			return 0;
		}
		if (wait_ms == 0u || now_ms() >= deadline) {
			return 0;
		}
		sleep_ms(1);
	}
}

/* ============================================================================
 * 8. WMT (0xFC6F) Framing & Patch Loader (CONNAC2 sectioned + EMI 48B image)
 * ============================================================================ */

static inline int
klee_bt_build_wmt_cmd(uint8_t *out, size_t cap, uint8_t op, uint8_t flag,
                      const uint8_t *data, uint16_t dlen)
{
	size_t total = 5u + (size_t)dlen;

	if (out == NULL || total > cap || total > KLEE_MTK_WMT_MAX_HCI_PAYLOAD) {
		return -EINVAL;
	}
	out[0] = 0x01u; /* Host -> Chip */
	out[1] = op;
	klee_bt_le16_wr(&out[2], (uint16_t)(dlen + 1u));
	out[4] = flag;
	if (dlen > 0u && data != NULL) {
		memcpy(out + 5, data, dlen);
	}
	return (int)total;
}

static inline uint8_t
klee_bt_parse_wmt_evt(const uint8_t *evt, size_t len, uint8_t expected_op)
{
	if (evt == NULL || len < 5u || evt[0] != 0x02u || evt[1] != expected_op) {
		return KLEE_WMT_INVALID;
	}
	if ((size_t)klee_bt_le16_rd(&evt[2]) > len - 4u || klee_bt_le16_rd(&evt[2]) == 0u) {
		return KLEE_WMT_INVALID;
	}
	switch (expected_op) {
	case KLEE_WMT_OP_SEMAPHORE:
		return (evt[4] == 2u) ? KLEE_WMT_PATCH_UNDONE : KLEE_WMT_PATCH_DONE;
	case KLEE_WMT_OP_FUNC_CTRL:
		if (len < 7u) {
			return evt[4] ? KLEE_WMT_ON_UNDONE : KLEE_WMT_ON_DONE;
		}
		{
			uint16_t sts = (uint16_t)(((uint16_t)evt[5] << 8) | evt[6]);
			if (sts == 0x0404u) return KLEE_WMT_ON_DONE;
			if (sts == 0x0420u) return KLEE_WMT_ON_PROGRESS;
			return KLEE_WMT_ON_UNDONE;
		}
	case KLEE_WMT_OP_PATCH_DWNLD:
		if (evt[4] == 2u) return KLEE_WMT_PATCH_DONE;
		if (evt[4] == 1u) return KLEE_WMT_PATCH_PROGRESS;
		return KLEE_WMT_PATCH_UNDONE;
	case KLEE_WMT_OP_RST:
		return KLEE_WMT_ON_DONE;
	default:
		return KLEE_WMT_INVALID;
	}
}

static inline int
klee_bt_hci_cmd_sync(struct klee_bt_state *st, uint16_t opcode,
                     const uint8_t *pl, uint16_t pl_len,
                     uint8_t *evt_out, uint16_t evt_cap, unsigned wait_ms)
{
	uint8_t tx[4u + KLEE_MTK_WMT_MAX_HCI_PAYLOAD];
	int rc;

	if (pl_len > KLEE_MTK_WMT_MAX_HCI_PAYLOAD || evt_out == NULL || evt_cap < 7u) {
		return -EINVAL;
	}
	tx[0] = BT_H4_COMMAND;
	tx[1] = (uint8_t)(opcode & 0xFFu);
	tx[2] = (uint8_t)((opcode >> 8) & 0xFFu);
	tx[3] = (uint8_t)pl_len;
	if (pl_len > 0u && pl != NULL) {
		memcpy(tx + 4, pl, pl_len);
	}

	klee_bt_tx_lock(st);
	rc = klee_bt_h4_send_locked(st, tx, 4u + pl_len);
	klee_bt_tx_unlock(st);
	if (rc != 0) {
		return rc;
	}

	{
		uint64_t deadline = now_ms() + wait_ms;
		while (now_ms() < deadline) {
			int got = klee_bt_h4_recv(st, evt_out, evt_cap, 50u);
			if (got < 0) {
				return got;
			}
			if (got >= 3 && evt_out[0] == BT_H4_EVENT &&
			    (size_t)got == 3u + (size_t)evt_out[2]) {
				if (evt_out[1] == 0x0Eu && got >= 6 &&
				    klee_bt_le16_rd(&evt_out[4]) == opcode) {
					return got;
				}
				if (evt_out[1] == 0xFFu && opcode == KLEE_HCI_OP_WMT &&
				    got >= 8 && evt_out[3] == 0x02u) {
					return got;
				}
			}
		}
	}
	return -ETIMEDOUT;
}

static inline int
klee_bt_wmt_sync(struct klee_bt_state *st, uint8_t op, uint8_t flag,
                 const uint8_t *data, uint16_t dlen, uint8_t *out_status)
{
	uint8_t wmt[KLEE_MTK_WMT_MAX_HCI_PAYLOAD];
	uint8_t evt[128];
	int wlen = klee_bt_build_wmt_cmd(wmt, sizeof(wmt), op, flag, data, dlen);
	int elen;
	size_t off, wmt_len;
	uint8_t sts;

	if (wlen < 0) {
		return wlen;
	}
	elen = klee_bt_hci_cmd_sync(st, KLEE_HCI_OP_WMT, wmt, (uint16_t)wlen, evt, sizeof(evt), 1000u);
	if (elen < 3) {
		return (elen < 0) ? elen : -EIO;
	}
	if (evt[0] != BT_H4_EVENT || (size_t)elen != 3u + (size_t)evt[2]) {
		return -EIO;
	}
	if (evt[1] == 0xFFu) {
		off = 3u;
	} else if (evt[1] == 0x0Eu && elen >= 7 && evt[6] == 0x00u) {
		off = 7u;
	} else {
		return -EIO;
	}
	if ((size_t)elen <= off) {
		return -EIO;
	}
	wmt_len = (size_t)elen - off;
	if (wmt_len < 5u || evt[off] != 0x02u) {
		return -EIO;
	}
	{
		uint16_t field_len = klee_bt_le16_rd(&evt[off + 2u]);
		if (field_len == 0u || (size_t)field_len > wmt_len - 4u) {
			return -EIO;
		}
	}
	sts = klee_bt_parse_wmt_evt(evt + off, wmt_len, op);
	if (out_status != NULL) {
		*out_status = sts;
	}
	return (sts == KLEE_WMT_INVALID) ? -EIO : 0;
}

static inline int
klee_bt_validate_wmt_patch(const uint8_t *fw, size_t fw_size, uint32_t *out_sections)
{
	uint32_t sec_num;
	size_t table_bytes;

	if (fw == NULL || out_sections == NULL ||
	    fw_size < (size_t)(KLEE_MTK_FW_PATCH_HDR_SIZE + KLEE_MTK_FW_GD_SIZE)) {
		return -EINVAL;
	}
	sec_num = klee_bt_le32_rd(fw + KLEE_MTK_FW_PATCH_HDR_SIZE + 12u);
	if (sec_num == 0u || sec_num > 1024u) {
		return -EINVAL;
	}
	table_bytes = (size_t)sec_num * KLEE_MTK_FW_SEC_MAP_SIZE;
	if (fw_size < (size_t)(KLEE_MTK_FW_PATCH_HDR_SIZE + KLEE_MTK_FW_GD_SIZE) + table_bytes) {
		return -EINVAL;
	}
	*out_sections = sec_num;
	return 0;
}

/* Stream a CONNAC2 sectioned WMT patch (`soc7_0_ram_bt_1*` / `soc7_0_ram_mcu_1*`). */
static inline int __attribute__((unused))
klee_bt_download_wmt_patch(struct klee_bt_state *st, const uint8_t *fw, size_t fw_size)
{
	uint32_t sections = 0;
	int rc = klee_bt_validate_wmt_patch(fw, fw_size, &sections);

	if (rc != 0) {
		return rc;
	}
	st->fw_sections = sections;

	for (uint32_t i = 0; i < sections; i++) {
		size_t map_off = (size_t)(KLEE_MTK_FW_PATCH_HDR_SIZE + KLEE_MTK_FW_GD_SIZE) +
		                 (size_t)i * KLEE_MTK_FW_SEC_MAP_SIZE;
		const uint8_t *sec_map = fw + map_off;
		uint32_t sec_off = klee_bt_le32_rd(sec_map + 4u);
		uint32_t dl_size = klee_bt_le32_rd(sec_map + 16u);
		uint8_t desc[1u + KLEE_MTK_SEC_MAP_SEND_SIZE];
		uint8_t sts = KLEE_WMT_INVALID;
		bool ready = false;

		if (dl_size == 0u) {
			continue;
		}
		if ((size_t)sec_off > fw_size || (size_t)dl_size > fw_size - (size_t)sec_off) {
			return -EINVAL;
		}
		desc[0] = 0x00u;
		memcpy(desc + 1, sec_map + KLEE_MTK_SEC_MAP_COMMON_SIZE, KLEE_MTK_SEC_MAP_SEND_SIZE);

		for (int retry = 0; retry < 20; retry++) {
			rc = klee_bt_wmt_sync(st, KLEE_WMT_OP_PATCH_DWNLD, KLEE_WMT_PKT_HEADER,
			                      desc, (uint16_t)sizeof(desc), &sts);
			if (rc != 0) {
				return rc;
			}
			if (sts == KLEE_WMT_PATCH_UNDONE) {
				ready = true;
				break;
			}
			if (sts == KLEE_WMT_PATCH_DONE) {
				goto next_sec;
			}
			if (sts == KLEE_WMT_PATCH_PROGRESS) {
				sleep_ms(100);
			} else {
				return -EIO;
			}
		}
		if (!ready) {
			return -ETIMEDOUT;
		}

		const uint8_t *p = fw + sec_off;
		uint32_t rem = dl_size;
		bool first = true;
		while (rem > 0u) {
			uint16_t chunk = (rem > KLEE_MTK_WMT_MAX_CHUNK)
			    ? KLEE_MTK_WMT_MAX_CHUNK : (uint16_t)rem;
			uint8_t flag = first ? KLEE_WMT_PKT_START
			    : (rem == chunk ? KLEE_WMT_PKT_END : KLEE_WMT_PKT_CONTINUE);
			first = false;
			rc = klee_bt_wmt_sync(st, KLEE_WMT_OP_PATCH_DWNLD, flag, p, chunk, &sts);
			if (rc != 0 || sts == KLEE_WMT_PATCH_PROGRESS) {
				return -EIO;
			}
			p += chunk;
			rem -= chunk;
		}
next_sec:
		continue;
	}
	sleep_ms(100);
	st->fw_loaded = true;
	return 0;
}

/* Copy a 48B-header EMI firmware image (`SUPPORT_BIN2IMG=1`) strictly inside ro-bt EMI. */
static inline int __attribute__((unused))
klee_bt_load_emi_patch_buf(struct klee_bt_state *st, const uint8_t *img, size_t img_size)
{
	const struct klee_fw_patch_emi_hdr *hdr;
	const uint8_t *src;
	uint32_t emi_off, rel_off, body_size, i;
	vm_offset_t dst;

	if (img == NULL || img_size <= sizeof(struct klee_fw_patch_emi_hdr)) {
		return -EINVAL;
	}
	hdr = (const struct klee_fw_patch_emi_hdr *)img;
	/* Validate FW EMI prefix (0xF0xxxxxx) and 256-byte alignment (btmtk_mt66xx.c). */
	if (hdr->emi_addr[0] != 0u || hdr->emi_addr[3] != 0xF0u) {
		darwin_say("klee-bt: EMI patch invalid emi_addr 0x%02x%02x%02x%02x\n",
		           hdr->emi_addr[3], hdr->emi_addr[2],
		           hdr->emi_addr[1], hdr->emi_addr[0]);
		return -EINVAL;
	}
	emi_off = ((uint32_t)hdr->emi_addr[2] << 16) | ((uint32_t)hdr->emi_addr[1] << 8);
	body_size = (uint32_t)(img_size - sizeof(struct klee_fw_patch_emi_hdr));

	if (emi_off < KLEE_BT_EMI_RO_BT_OFFSET ||
	    emi_off >= KLEE_BT_EMI_RO_BT_OFFSET + KLEE_BT_EMI_RO_BT_SIZE) {
		darwin_say("klee-bt: EMI patch outside ro-bt off=0x%x (ro-bt=0x%x..0x%x)\n",
		           emi_off, KLEE_BT_EMI_RO_BT_OFFSET,
		           KLEE_BT_EMI_RO_BT_OFFSET + KLEE_BT_EMI_RO_BT_SIZE);
		return -EINVAL;
	}
	rel_off = emi_off - KLEE_BT_EMI_RO_BT_OFFSET;
	if (body_size > KLEE_BT_EMI_RO_BT_SIZE - rel_off) {
		darwin_say("klee-bt: EMI patch overflows ro-bt off=0x%x size=0x%x\n",
		           emi_off, body_size);
		return -EINVAL;
	}

	dst = ml_io_map_unmappable(KLEE_BT_EMI_PHYS + emi_off, body_size, VM_WIMG_IO);
	if (dst == 0) {
		return -ENOMEM;
	}
	src = img + sizeof(struct klee_fw_patch_emi_hdr);
	/* Volatile 32-bit word copy + byte tail onto Device MMIO (no memcpy). */
	for (i = 0; i + 4u <= body_size; i += 4u) {
		uint32_t word;
		memcpy(&word, src + i, sizeof(word));
		*(volatile uint32_t *)(dst + i) = word;
	}
	for (; i < body_size; i++) {
		*(volatile uint8_t *)(dst + i) = src[i];
	}
	klee_bt_dmb();
	darwin_io_unmap(dst, body_size);
	st->fw_loaded = true;
	darwin_say("klee-bt: EMI patch loaded off=0x%x size=%uB plat=%.4s hw=0x%04x sw=0x%04x\n",
	           emi_off, body_size, (const char *)hdr->plat,
	           klee_bt_be16_rd((const uint8_t *)&hdr->hw_ver),
	           klee_bt_be16_rd((const uint8_t *)&hdr->sw_ver));
	return 0;
}

static inline void __attribute__((unused))
klee_bt_set_bdaddr_bytes(const uint8_t bdaddr[6])
{
	if (bdaddr != NULL) {
		memcpy(g_klee_bt.bdaddr, bdaddr, 6);
		g_klee_bt.bdaddr_valid = true;
	}
}

/* ============================================================================
 * 9. Step 4: HCI Init & board_bt_controller Handoff to bt_host.c
 * ============================================================================ */

static inline int
klee_bt_hci_init(struct klee_bt_state *st)
{
	static const uint8_t evt_mask[8]    = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xBF, 0x3D };
	static const uint8_t le_evt_mask[8] = { 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00 };
	uint8_t evt[64];
	uint8_t sts = 0xFFu;
	uint8_t func_on = 1u;
	int rc;

	/* Refuse to start controller/HCI without firmware loaded (no false success). */
	if (!st->fw_loaded) {
		darwin_say("klee-bt: refusing Step 4 HCI init: firmware not loaded\n");
		return -ENOENT;
	}

	/* Enable BT subsystem over WMT. */
	rc = klee_bt_wmt_sync(st, KLEE_WMT_OP_FUNC_CTRL, 0u, &func_on, 1u, &sts);
	darwin_say("klee-bt: WMT FUNC_CTRL(on) rc=%d sts=0x%02x (fw_loaded=%d)\n",
	           rc, sts, (int)st->fw_loaded);
	if (rc != 0 || sts != KLEE_WMT_ON_DONE) {
		return (rc != 0) ? rc : -EIO;
	}

	/* HCI Reset */
	rc = klee_bt_hci_cmd_sync(st, KLEE_HCI_OP_RESET, NULL, 0u, evt, sizeof(evt), 1500u);
	if (rc < 7 || evt[6] != 0x00u) {
		darwin_say("klee-bt: HCI Reset failed (rc=%d sts=0x%02x)\n",
		           rc, (rc >= 7) ? evt[6] : 0xFFu);
		return -EIO;
	}

	/* Read_Local_Version_Information (0x1001) — optionally spoofed to BCM 0x000F / 0x4383 */
	rc = klee_bt_hci_cmd_sync(st, KLEE_HCI_OP_READ_LOCAL_VER, NULL, 0u, evt, sizeof(evt), 1000u);
	if (rc >= 15 && evt[6] == 0x00u) {
		darwin_say("klee-bt: HCI ver=%u rev=0x%04x lmp=%u mfr=0x%04x subver=0x%04x "
		           "(real 0x%04x/0x%04x bcm_spoof=%u)\n",
		           evt[7], klee_bt_le16_rd(&evt[8]), evt[10],
		           klee_bt_le16_rd(&evt[11]), klee_bt_le16_rd(&evt[13]),
		           st->real_mfr, st->real_lmp_subver, st->bcm_spoof);
	} else {
		darwin_say("klee-bt: Read_Local_Version failed (rc=%d)\n", rc);
		return -EIO;
	}

	/* Optional BD_ADDR (only accepted after WMT FUNC_CTRL on). */
	if (st->bdaddr_valid) {
		rc = klee_bt_hci_cmd_sync(st, KLEE_HCI_OP_SET_BDADDR, st->bdaddr, 6u,
		                          evt, sizeof(evt), 1000u);
		darwin_say("klee-bt: Set_BD_ADDR %02x:%02x:%02x:%02x:%02x:%02x rc=%d\n",
		           st->bdaddr[0], st->bdaddr[1], st->bdaddr[2],
		           st->bdaddr[3], st->bdaddr[4], st->bdaddr[5], rc);
	}

	rc = klee_bt_hci_cmd_sync(st, KLEE_HCI_OP_SET_EVENT_MASK, evt_mask, sizeof(evt_mask),
	                          evt, sizeof(evt), 1000u);
	if (rc < 7 || evt[6] != 0x00u) {
		darwin_say("klee-bt: SET_EVENT_MASK failed (rc=%d sts=0x%02x)\n",
		           rc, (rc >= 7) ? evt[6] : 0xFFu);
		return -EIO;
	}
	rc = klee_bt_hci_cmd_sync(st, KLEE_HCI_OP_LE_SET_EVENT_MASK, le_evt_mask, sizeof(le_evt_mask),
	                          evt, sizeof(evt), 1000u);
	if (rc < 7 || evt[6] != 0x00u) {
		darwin_say("klee-bt: LE_SET_EVENT_MASK failed (rc=%d sts=0x%02x)\n",
		           rc, (rc >= 7) ? evt[6] : 0xFFu);
		return -EIO;
	}

	st->hci_ready = true;
	return 0;
}

static inline int
klee_bt_ctrl_send(const uint8_t *h4, unsigned length)
{
	int rc;

	klee_bt_tx_lock(&g_klee_bt);
	rc = klee_bt_h4_send_locked(&g_klee_bt, h4, length);
	klee_bt_tx_unlock(&g_klee_bt);
	return (rc < 0) ? -rc : rc;   /* board_bt_controller.send returns positive errno */
}

static inline int
klee_bt_ctrl_receive(uint8_t *h4, unsigned room, unsigned wait_ms)
{
	return klee_bt_h4_recv(&g_klee_bt, h4, room, wait_ms);
}

static inline void
klee_bt_ctrl_kick(void)
{
	__atomic_store_n(&g_klee_bt.kick_flag, 1, __ATOMIC_RELEASE);
}

static struct board_bt_controller klee_bt_controller = {
	.name    = "mt6899-beif-bt",
	.send    = klee_bt_ctrl_send,
	.receive = klee_bt_ctrl_receive,
	.kick    = klee_bt_ctrl_kick,
};

/* ============================================================================
 * 10. Public Entry Points (gated by klee_bt=N, default 0)
 * ============================================================================ */

static inline void __attribute__((unused))
darwin_mt6899_bt_quiesce(void)
{
	struct klee_bt_state *st = &g_klee_bt;

	if (!st->powered) {
		return;
	}
	st->hci_ready = false;
	st->xport_ready = false;
	(void)klee_bt_bgfsys_power_off(st);
}

static inline int __attribute__((unused))
klee_bt_init(void)
{
	struct klee_bt_state *st = &g_klee_bt;
	uint32_t mode = 0, xport = 0, bcm = 0;
	char flavor_str[4] = { 0 };
	int rc;

	if (!PE_parse_boot_argn("klee_bt", &mode, sizeof(mode)) || mode == 0u) {
		return 0;   /* disabled by default: zero MMIO touches */
	}
	(void)PE_parse_boot_argn("klee_bt_transport", &xport, sizeof(xport));
	(void)PE_parse_boot_argn("klee_bt_bcm", &bcm, sizeof(bcm));
	(void)PE_parse_boot_argn("klee_bt_flavor", flavor_str, sizeof(flavor_str));

	st->mode      = mode;
	st->transport = (xport == 1u) ? KLEE_BT_XPORT_BTIF : KLEE_BT_XPORT_BEIF;
	st->bcm_spoof = (bcm != 0u) ? 1u : 0u;
	st->flavor    = (uint32_t)(uint8_t)flavor_str[0];
	klee_bt_ensure_lock(st);

	darwin_say("klee-bt: init klee_bt=%u xport=%u bcm_spoof=%u flavor=%c "
	           "(MT6899 ADIE 0x%04x)\n",
	           st->mode, st->transport, st->bcm_spoof,
	           (char)(st->flavor ? st->flavor : '0'), KLEE_BT_ADIE_ID);

	/* Step 1: read-only probe */
	rc = klee_bt_probe_readonly(st);
	if (rc != 0 || mode == 1u) {
		return rc;
	}

	/* Step 2: bgfsys power-on (MT6899 sequence) */
	if (klee_bt_is_bus_timeout(st)) {
		return -EIO;
	}
	rc = klee_bt_bgfsys_power_on(st);
	if (rc != 0 || mode == 2u) {
		return rc;
	}

	/* Step 3: transport init + WMT/patch loader readiness */
	rc = klee_bt_fw_own_clr(st);
	if (rc != 0) {
		return rc;
	}
	rc = klee_bt_xport_init(st);
	if (rc != 0 || mode == 3u) {
		return rc;
	}

	/* Step 4: HCI init + handoff to bt_host.c (iOS bluetoothd via Skywalk H4BC) */
	klee_bt_controller.name = (st->transport == KLEE_BT_XPORT_BEIF)
	    ? "mt6899-beif-bt" : "mt6899-btif-bt";
	rc = klee_bt_hci_init(st);
	if (rc != 0) {
		return rc;
	}
	rc = board_bt_start(&klee_bt_controller);
	if (rc != 0) {
		darwin_say("klee-bt: board_bt_start failed (%d) "
		           "(check /chosen/mac-address-bluetooth0 & /product/product-id)\n", rc);
		return rc;
	}
	st->host_started = true;
	darwin_say("klee-bt: handed off to bt_host.c (H4BC Skywalk ready for bluetoothd)\n");
	return 0;
}

#endif /* _DARWIN_MT6899_BT_H */
