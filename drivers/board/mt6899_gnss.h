/*
 * MediaTek MT6899 (POCO X8 Pro / klee) GNSS (gps_drv_dl_v051) bring-up,
 * firmware validator, EMI guard, data-link framing & NMEA bridge helper.
 *
 * Verified register-by-register against:
 *   - refs-micode/MTK_kernel_modules/connectivity/gps/data_link/plat/v051/
 *       Kbuild, inc/gps_dl_config.h, gps_dl_hw_dep_macro.h, gps_dl_hw_dep_bgf.c,
 *       gps_dl_hw_dep_gps.c, gps_dl_hw_dep_dma.c, gps_dl_hw_dep_adie_ctrl_v051_1.c,
 *       hw/inc/gps/bgf_gps_{rgu_on,cfg_on,cfg,dma}.h,
 *       hw/inc/gps/gps_{usrt_apb,l5_usrt_apb,aon_top}.h,
 *       hw/inc/conn_infra/conn_infra_{rgu_on,cfg_on,bus_cr}.h
 *   - refs-micode/MTK_kernel_modules/connectivity/gps/data_link/
 *       hw/inc/gps_dl_hw_ver.h, hw/inc/gps_dl_hw_atf.h, hw/gps_dl_hw_gps.c,
 *       hal/gps_dl_conn_infra.c, hal/gps_dl_isr.c, hal/inc/gps_dl_isr.h,
 *       hal/inc/gps_dsp_fsm.h, linux/gps_dl_linux_plat_drv.c,
 *       linux/inc/gps_dl_linux_reserved_mem.h, linux/inc/gps_dl_emi.h,
 *       inc/gps_dl_context.h
 *   - refs-xaga/klee-hw-facts.md (live DT & /proc/iomem from klee)
 *   - bsd/dev/board/mt6899_connsys.h & bsd/dev/board/mt6899_wireless_addrs.h
 *   - bsd/sys/board/loc.h (struct darwin_gnss_fix v2 ABI, no kernel FP)
 *
 * KEY MT6899 v051 ARCHITECTURAL FACTS:
 *   1. klee loads `gps_drv_dl_v051.ko` (CONNAC2, GPS_DL_HAS_MCUDL=0, GPS_DL_TFA=1),
 *      NOT the CONNAC3 `gps_mcudl` driver.
 *   2. DT `/proc/device-tree/soc/gps@18c00000` (`compatible = "mediatek,mt6899-gps"`,
 *      matched at gps_dl_linux_plat_drv.c:65) exposes 6 reg windows and 7 SPI IRQs
 *      (0x1a3..0x1a9 = 419..425).
 *   3. Expected hardware versions (gps_dl_hw_ver.h:15,28):
 *        CONN_INFRA IP_VERSION (0x18011000): 0x02050403
 *        BGF_GPS IP_VERSION    (0x18c21010): 0x020a0000
 *   4. GPS bus-to-host mapping (gps_dl_hw_gps.c:25-29):
 *        GPS bus 0x80000000..0x8008FFFF -> AP host PA 0x18C00000..0x18C8FFFF.
 *   5. Reserved EMI: `ro-gps-emi-size = 0x0a0000` (640 KiB) inside
 *      KLEE_CONSYS_EMI_PA (0x87E00000, 12 MiB emi-size / 13 MiB mblock).
 *      Partition `/dev/ufs_connsys_gnss_a` (sdc44): MKIMG 0x58881688,
 *      size 0x07fc68 (523,368 B).
 *   6. `gps_pwr.ko` / `mi_gps_pwr.ko` only hook `conn_power_throttling` (DRV_TYPE_GPS=2).
 *      `gps_scp.ko` provides a 24 x 10 KiB SCP ring buffer (`conap_scp`).
 *
 * UNRESOLVED DEPENDENCIES (explicitly flagged, NEVER guessed):
 *   1. `MTK_SIP_KERNEL_GPS_CONTROL` base SMC function ID is absent from refs-micode.
 *      Only the OPIDs (0x00..0x52, gps_dl_hw_atf.h) are verified. This header refuses
 *      to issue any unverified `smc` instruction; supply `ops->smc_gps_control` once
 *      the BL31 SIP ID is verified.
 *   2. Exact starting offset of the `ro-gps` sub-window (0x0a0000) inside
 *      KLEE_CONSYS_EMI_PA (0x87E00000) is verified in Phase 4 DT:
 *        ro-wifi = 0x000000..0x2fffff (0x300000)
 *        ro-bt   = 0x300000..0x5dffff (0x2e0000)
 *        ro-gps  = 0x5e0000..0x67ffff (0x0a0000, PA 0x883e0000)
 *        BEIF    = 0xba0000..0xba7fff (0x008000)
 *      `gps@18c00000` also specifies `emi-addr = 0x88a00000` (size 0x100000)
 *      and `b13b14-status-addr = 0x1c000008`.
 *   3. DT `gps@18c00000` `reg-names` (verified in Phase 4 DT):
 *        conn_infra_base, conn_gps_base, status_dummy_cr,
 *        tia2_gps_on, tia2_gps_rc_sel, tia2_gps_debug.
 *      (Note: earlier klee-hw-facts.md recorded reg[2..5] without names; live
 *      Phase 4 DT provides the 6 names above in order.)
 *   4. Exact `interrupt-names` order for SPI 419..425 (assumed to match enum
 *      `gps_dl_irq_index_enum` 0..6 from gps_dl_linux_plat_drv.c:559-572).
 *   5. Exact `gps_dl_hw_gps_get_bootup_info` / MVCD firmware scatter & cipher
 *      protocol inside `connsys_gnss_a` (ATF-owned via OPIDs 0x1f/0x20) and the
 *      Android userspace `mnld` protocol carried over USRT/DMA.
 *   6. Runtime read access to `/dev/ufs_connsys_gnss_a` (no vendor blob is bundled).
 *   7. External L1/L5 LNA pin/regulator control & PMIC rails (VRFIO18/VCN13/VCN33)
 *      — `GPS_DRV_CONTROL_LNA := n` in plat/v051/Kbuild:76.
 *   8. `CONN_SEMAPHORE` RFSPI index: `KLEE_SEMA_RFSPI_INDEX=12 / M2`
 *      (`mt6899_connsys.h:293`) is authoritative for MT6899. The `11 / M3`
 *      value in `plat/v051/gps_dl_hw_dep_macro.h:269` was inherited from `mt6983.h`.
 *
 * Boot-arg gating (OFF by default — zero MMIO accesses unless set):
 *   klee_gnss=0   disabled (default)
 *   klee_gnss=1   read-only status probe (strictly gated on klee_connsys ready)
 *   klee_gnss=2   + gated FW validation, EMI staging & power-state machine
 *                   (refuses unverified SMC; requires ops->smc_gps_control)
 *
 * Host testing:
 *   Compile with `-DMT6899_GNSS_HOST_TEST` for pure-C unit tests without XNU headers.
 *
 * Usage (kernel):
 *   #define MT6899_GNSS_IMPLEMENTATION
 *   #include "mt6899_gnss.h"
 *
 * Register offsets, bitfields, and ATF OPIDs derived from MediaTek GPL-2.0
 * connectivity/gps/data_link sources (Copyright (c) MediaTek Inc.).
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef _DARWIN_MT6899_GNSS_H
#define _DARWIN_MT6899_GNSS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifndef MT6899_GNSS_HOST_TEST
#include <mach/mach_types.h>
#include <sys/board/loc.h>
#include "mt6899_wireless_addrs.h"
#include "mt6899_connsys.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Error Codes, Boot-Arg & Verified MT6899 DT Hardware Constants
 * ============================================================================ */

#define KLEE_GNSS_BOOT_ARG                      "klee_gnss"
#define KLEE_GNSS_UNUSED                        __attribute__((unused))

/* Return codes (POSIX negative errno compatible) */
#define KLEE_GNSS_OK                            (0)
#define KLEE_GNSS_ERR_PERM                      (-1)
#define KLEE_GNSS_ERR_NOENT                     (-2)
#define KLEE_GNSS_ERR_IO                        (-5)
#define KLEE_GNSS_ERR_NOMEM                     (-12)
#define KLEE_GNSS_ERR_ACCES                     (-13)
#define KLEE_GNSS_ERR_NODEV                     (-19)
#define KLEE_GNSS_ERR_INVAL                     (-22)
#define KLEE_GNSS_ERR_RANGE                     (-34)
#define KLEE_GNSS_ERR_BADMSG                    (-74)
#define KLEE_GNSS_ERR_OVERFLOW                  (-75)
#define KLEE_GNSS_ERR_NOTSUP                    (-95)
#define KLEE_GNSS_ERR_TIMEDOUT                  (-110)

/* Verified live klee DT reg windows: /proc/device-tree/soc/gps@18c00000 */
#define KLEE_GNSS_DT_COMPAT                     "mediatek,mt6899-gps"

#define KLEE_GNSS_CONN_INFRA_PHYS               0x18000000ULL   /* reg[0] conn_infra_base, size 0x100000 */
#define KLEE_GNSS_CONN_INFRA_SIZE               0x00100000u
#define KLEE_GNSS_BGF_PHYS                      0x18C00000ULL   /* reg[1] conn_gps_base, size 0x100000 */
#define KLEE_GNSS_BGF_SIZE                      0x00100000u
#define KLEE_GNSS_DT_WIN2_PHYS                  0x1C000000ULL   /* reg[2] status_dummy_cr / tia2_gps_on (order per Phase 4 DT reg-names) */
#define KLEE_GNSS_DT_WIN2_SIZE                  0x00000004u
#define KLEE_GNSS_DT_WIN3_PHYS                  0x1CC00028ULL   /* reg[3] tia2_gps_on */
#define KLEE_GNSS_DT_WIN3_SIZE                  0x00000004u
#define KLEE_GNSS_DT_WIN4_PHYS                  0x1CC00030ULL   /* reg[4] tia2_gps_rc_sel */
#define KLEE_GNSS_DT_WIN4_SIZE                  0x00000004u
#define KLEE_GNSS_DT_WIN5_PHYS                  0x1CC000CCULL   /* reg[5] tia2_gps_debug, size 0x28 */
#define KLEE_GNSS_DT_WIN5_SIZE                  0x00000028u
#define KLEE_GNSS_B13B14_STATUS_ADDR            0x1C000008ULL   /* DT b13b14-status-addr */

#define KLEE_GNSS_DT_REG_COUNT                  6u

/* Verified live klee DT interrupts: SPI 0x1a3..0x1a9 (419..425, 7 IRQs) */
#define KLEE_GNSS_IRQ_COUNT                     7u
#define KLEE_GNSS_IRQ_LINK0_DATA_SPI            419u            /* 0x1a3 (order per gps_dl_isr.h:12-19) */
#define KLEE_GNSS_IRQ_LINK0_NODATA_SPI          420u            /* 0x1a4 */
#define KLEE_GNSS_IRQ_LINK0_MCUB_SPI            421u            /* 0x1a5 */
#define KLEE_GNSS_IRQ_LINK1_DATA_SPI            422u            /* 0x1a6 */
#define KLEE_GNSS_IRQ_LINK1_NODATA_SPI          423u            /* 0x1a7 */
#define KLEE_GNSS_IRQ_LINK1_MCUB_SPI            424u            /* 0x1a8 */
#define KLEE_GNSS_IRQ_DMA_SPI                   425u            /* 0x1a9 */

/* GPS bus-space mapping (gps_dl_hw_gps.c:25-29) */
#define KLEE_GNSS_GPS_BUS_BASE                  0x80000000u
#define KLEE_GNSS_GPS_BUS_SIZE                  0x00090000u

/* Partition & reserved EMI constants (klee-hw-facts.md, mt6899_wireless_addrs.h) */
#define KLEE_GNSS_FW_PARTITION_NAME             "connsys_gnss_a"
#define KLEE_GNSS_FW_PARTITION_SIZE             0x0007FC68u     /* 523,368 B (sdc44) */
#define KLEE_GNSS_MKIMG_MAGIC                   0x58881688u
#define KLEE_GNSS_MKIMG_HDR_SIZE                512u
#define KLEE_GNSS_MKIMG_NAME_LEN                32u

#ifndef KLEE_CONSYS_EMI_PA
#define KLEE_CONSYS_EMI_PA                      0x87E00000ULL
#endif
#ifndef KLEE_CONSYS_EMI_SIZE
#define KLEE_CONSYS_EMI_SIZE                    0x00C00000u     /* 12 MiB */
#endif
#ifndef KLEE_CONSYS_RO_WIFI_EMI_OFF
#define KLEE_CONSYS_RO_WIFI_EMI_OFF             0x000000u
#endif
#ifndef KLEE_CONSYS_RO_WIFI_EMI_SIZE
#define KLEE_CONSYS_RO_WIFI_EMI_SIZE            0x00300000u
#endif
#ifndef KLEE_CONSYS_RO_BT_EMI_OFF
#define KLEE_CONSYS_RO_BT_EMI_OFF               0x300000u
#endif
#ifndef KLEE_CONSYS_RO_BT_EMI_SIZE
#define KLEE_CONSYS_RO_BT_EMI_SIZE              0x002E0000u
#endif
#ifndef KLEE_CONSYS_RO_GPS_EMI_OFF
#define KLEE_CONSYS_RO_GPS_EMI_OFF              0x5E0000u       /* PA 0x883E0000 */
#endif
#ifndef KLEE_CONSYS_RO_GPS_EMI_SIZE
#define KLEE_CONSYS_RO_GPS_EMI_SIZE             0x000A0000u     /* 640 KiB */
#endif
#ifndef KLEE_GPS_EMI_PA
#define KLEE_GPS_EMI_PA                         0x88A00000ULL   /* gps@18c00000 emi-addr */
#endif
#ifndef KLEE_GPS_EMI_SIZE
#define KLEE_GPS_EMI_SIZE                       0x00100000u     /* 1 MiB */
#endif
#define KLEE_GNSS_BEIF_EMI_OFF                  0x00BA0000u
#define KLEE_GNSS_BEIF_EMI_SIZE                 0x00008000u
#define KLEE_GNSS_RO_EMI_OFF                    KLEE_CONSYS_RO_GPS_EMI_OFF
#define KLEE_GNSS_RO_EMI_SIZE                   KLEE_CONSYS_RO_GPS_EMI_SIZE
#define KLEE_GNSS_EMI_REMAP_ALIGN               0x00010000ULL   /* 64 KiB (gps_dl_conn_infra.c:21) */
#define KLEE_GNSS_EMI_REMAP_WINDOW              0x04000000ULL   /* 64 MiB (gps_dl_conn_infra.c:22) */
#define KLEE_GNSS_GPS_EMI_BUS_BASE              0x78000000u     /* gps_dl_conn_infra.c:23 */
#define KLEE_GNSS_MCU_EMI_BUS_BASE              0x70000000u     /* gps_dl_conn_infra.c:24 */

/* Sentinel for unset/invalid offset inside 0x87E00000 */
#define KLEE_GNSS_EMI_OFFSET_UNRESOLVED         UINT32_MAX

/* Legacy reserved EMI layout sizes (gps_dl_linux_reserved_mem.h:34-44, gps_dl_emi.h:11) */
#define KLEE_GNSS_ICAP_BUF_SIZE                 0x00050000u     /* 320 KiB */
#define KLEE_GNSS_EMI_PAD_SIZE                  0x00001000u     /* 4 KiB */
#define KLEE_GNSS_DL_TX_BUF_SIZE                0x00002000u     /* 8 KiB (Linux) */
#define KLEE_GNSS_DL_RX_BUF_SIZE                0x00002000u     /* 8 KiB (Linux) */
#define KLEE_GNSS_MET_BUF_SIZE                  0x00008000u     /* 32 KiB */
#define KLEE_GNSS_LEGACY_EMI_MIN_SIZE \
	(KLEE_GNSS_ICAP_BUF_SIZE + KLEE_GNSS_EMI_PAD_SIZE + \
	 2u * (KLEE_GNSS_DL_RX_BUF_SIZE + KLEE_GNSS_EMI_PAD_SIZE) + \
	 2u * (KLEE_GNSS_DL_RX_BUF_SIZE + KLEE_GNSS_EMI_PAD_SIZE) + \
	 KLEE_GNSS_MET_BUF_SIZE)                                /* 0x69000 = 420 KiB <= 640 KiB */

/* Expected hardware version IDs (gps_dl_hw_ver.h:15,28) */
#define KLEE_GNSS_CONN_INFRA_VER_EXPECT         0x02050403u
#define KLEE_GNSS_BGF_IP_VER_EXPECT             0x020A0000u

/* ============================================================================
 * 2. Verified v051 Register Offsets (relative to CONN_INFRA or BGF base)
 * ============================================================================ */

/* CONN_INFRA_RGU_ON (offset from KLEE_GNSS_CONN_INFRA_PHYS 0x18000000) */
#define KLEE_GNSS_CI_RGU_BGFYS_ON_PWR_CTL_1     0x00000028u     /* key 0x42540000, GPS en bit 7 */
#define KLEE_GNSS_CI_RGU_BGFSYS_WDT_EN          0x00000108u
#define KLEE_GNSS_CI_RGU_BGFSYS_ON_ACK_ST       0x00000414u     /* bit 24 primary, bit 25 secondary */
#define KLEE_GNSS_CI_RGU_BGFSYS_OFF_ACK_ST      0x00000424u     /* bit 24 primary, [1:0] secondary */
#define KLEE_GNSS_CI_BGFYS_PWR_KEY              0x42540000u
#define KLEE_GNSS_CI_BGFYS_GPS_EN_BIT           (1u << 7)
#define KLEE_GNSS_CI_ACK_PRIMARY_BIT            (1u << 24)
#define KLEE_GNSS_CI_ACK_SECONDARY_BIT          (1u << 25)
#define KLEE_GNSS_CI_OFF_ACK_SECONDARY_MASK     0x00000003u

/* CONN_INFRA_CFG_ON (offset from 0x18000000; block base 0x18001000) */
#define KLEE_GNSS_CI_CFG_ON_ADIE_CTL            0x00001010u
#define KLEE_GNSS_CI_CFG_ON_GPS_MANUAL_CTRL     0x0000110Cu
#define KLEE_GNSS_CI_CFG_ON_GPS_PWRCTRL0        0x0000120Cu     /* bit 0: GPS_FUNCTION_EN */
#define KLEE_GNSS_CI_CFG_ON_PWRCTRL1            0x00001210u     /* bit 16: CONN_INFRA_RDY */
#define KLEE_GNSS_CI_CFG_ON_CONN2GPS_SLP_CTRL   0x00001470u     /* bit 0 TX_EN, bit 4 RX_EN */
#define KLEE_GNSS_CI_CFG_ON_CONN2GPS_SLP_STA    0x00001474u     /* bit 22 RX_RDY, bit 23 TX_RDY */
#define KLEE_GNSS_CI_CFG_ON_GPS2CONN_SLP_CTRL   0x00001480u     /* bit 0 TX_EN, bit 4 RX_EN */
#define KLEE_GNSS_CI_CFG_ON_GPS2CONN_SLP_STA    0x00001484u     /* bit 22 RX_RDY, bit 23 TX_RDY */
#define KLEE_GNSS_CI_CFG_ON_HOST_CSR_IRQ_EN     0x00001600u
#define KLEE_GNSS_CI_CFG_ON_GPS_ON_IRQ_STA      0x00001650u
#define KLEE_GNSS_CI_GPS_FUNC_EN_BIT            (1u << 0)
#define KLEE_GNSS_CI_CONN_INFRA_RDY_BIT         (1u << 16)
#define KLEE_GNSS_CI_SLP_TX_SW_EN_BIT           (1u << 0)
#define KLEE_GNSS_CI_SLP_RX_SW_EN_BIT           (1u << 4)
#define KLEE_GNSS_CI_SLP_RX_RDY_BIT             (1u << 22)
#define KLEE_GNSS_CI_SLP_TX_RDY_BIT             (1u << 23)

/* CONN_INFRA_CFG (offset from 0x18000000; block base 0x18011000) */
#define KLEE_GNSS_CI_CFG_IP_VERSION             0x00011000u

/* CONN_INFRA_BUS_CR (offset from 0x18000000; block base 0x1804B000) */
#define KLEE_GNSS_CI_BUS_CR_REMAP_GPS_PERI      0x0004B36Cu     /* MT6899: 0x1C00 */

/* BGF_GPS_RGU_ON (offset from KLEE_GNSS_BGF_PHYS 0x18C00000; bus 0x80000000) */
#define KLEE_GNSS_BGF_RGU_L1_CR                 0x00000014u     /* bit 0 ON, bit 5 SOFT_RST_B */
#define KLEE_GNSS_BGF_RGU_L1_PRAM_PDN           0x00000048u
#define KLEE_GNSS_BGF_RGU_L1_PRAM_SLP           0x0000004Cu
#define KLEE_GNSS_BGF_RGU_L1_XRAM_PDN           0x00000050u
#define KLEE_GNSS_BGF_RGU_L1_XRAM_SLP           0x00000054u
#define KLEE_GNSS_BGF_RGU_L1_YRAM_PDN           0x00000058u
#define KLEE_GNSS_BGF_RGU_L1_YRAM_SLP           0x0000005Cu
#define KLEE_GNSS_BGF_RGU_L1_YRAM2_PDN          0x00000190u
#define KLEE_GNSS_BGF_RGU_L1_YRAM2_SLP          0x00000194u
#define KLEE_GNSS_BGF_RGU_L5_CR                 0x00000214u     /* bit 0 ON, bit 5 SOFT_RST_B */
#define KLEE_GNSS_BGF_RGU_L5_PRAM_PDN           0x00000248u
#define KLEE_GNSS_BGF_RGU_L5_PRAM_SLP           0x0000024Cu
#define KLEE_GNSS_BGF_RGU_L5_XRAM_PDN           0x00000250u
#define KLEE_GNSS_BGF_RGU_L5_XRAM_SLP           0x00000254u
#define KLEE_GNSS_BGF_RGU_L5_YRAM_PDN           0x00000258u
#define KLEE_GNSS_BGF_RGU_L5_YRAM_SLP           0x0000025Cu
#define KLEE_GNSS_BGF_RGU_L5_DLY_CHAIN_CTL      0x00000360u
#define KLEE_GNSS_BGF_RGU_ON_BIT                (1u << 0)
#define KLEE_GNSS_BGF_RGU_SOFT_RST_B_BIT        (1u << 5)

/* BGF_GPS_CFG_ON (offset from 0x18C00000; bus 0x80001000) */
#define KLEE_GNSS_BGF_CFG_ON_L1_SLP_PWR_CTL     0x00001020u     /* [3:0] CS: 4=active, 0xb=sleep */
#define KLEE_GNSS_BGF_CFG_ON_L5_SLP_PWR_CTL     0x00001024u     /* [3:0] CS: 4=active, 0xb=sleep */
#define KLEE_GNSS_BGF_CFG_ON_TOP_OFF_PWR_CTL    0x0000102Cu     /* [3:0] CS: 2=GPS_ACTIVE */
#define KLEE_GNSS_BGF_PWR_CS_MASK               0x0000000Fu
#define KLEE_GNSS_BGF_TOP_OFF_CS_ACTIVE         0x2u
#define KLEE_GNSS_BGF_DSP_CS_ACTIVE             0x4u
#define KLEE_GNSS_BGF_DSP_CS_SLEEP              0xBu

/* BGF_GPS_DMA (offset from 0x18C00000; bus 0x80010000; ch 0..3 stride 0x100) */
#define KLEE_GNSS_BGF_DMA_CH_BASE(ch)           (0x00010100u + ((uint32_t)(ch) * 0x100u))
#define KLEE_GNSS_BGF_DMA_WPPT_OFS              0x08u
#define KLEE_GNSS_BGF_DMA_WPTO_OFS              0x0Cu
#define KLEE_GNSS_BGF_DMA_COUNT_OFS             0x10u
#define KLEE_GNSS_BGF_DMA_CON_OFS               0x14u
#define KLEE_GNSS_BGF_DMA_START_OFS             0x18u           /* bit 15 STR */
#define KLEE_GNSS_BGF_DMA_INTSTA_OFS            0x1Cu           /* bit 15 INT */
#define KLEE_GNSS_BGF_DMA_ACKINT_OFS            0x20u           /* bit 15 ACK */
#define KLEE_GNSS_BGF_DMA_RLCT_OFS              0x24u
#define KLEE_GNSS_BGF_DMA_PGMADDR_OFS           0x2Cu
#define KLEE_GNSS_BGF_DMA_STATE_OFS             0x48u           /* [6:0] STATE (1=idle/stop) */

/* BGF_GPS_CFG (offset from 0x18C00000; bus 0x80021000) */
#define KLEE_GNSS_BGF_CFG_IP_VERSION            0x00021010u     /* expect 0x020a0000 */
#define KLEE_GNSS_BGF_CFG_IP_CONFIG             0x00021014u     /* expect [7:0] == 0 */
#define KLEE_GNSS_BGF_CFG_CLKGEN1_CTL           0x00021104u

/* GPS_USRT_APB (L1/DL0 = 0x18C73000, L5/DL1 = 0x18C83000) */
#define KLEE_GNSS_USRT_L1_OFS                   0x00073000u
#define KLEE_GNSS_USRT_L5_OFS                   0x00083000u
#define KLEE_GNSS_USRT_DATA_OFS                 0x00u
#define KLEE_GNSS_USRT_CTRL_OFS                 0x04u           /* bit0 RX_EN, bit1 TX_EN, bit3 BYTEN */
#define KLEE_GNSS_USRT_INTEN_OFS                0x08u           /* bit0 TXIEN, bit1 NODAIEN */
#define KLEE_GNSS_USRT_STA_OFS                  0x0Cu
#define KLEE_GNSS_USRT_MONF_OFS                 0x10u
#define KLEE_GNSS_USRT_MCUB_A2DF_OFS            0x20u
#define KLEE_GNSS_USRT_MCUB_D2AF_OFS            0x24u
#define KLEE_GNSS_USRT_MCU_A2D0_OFS             0x30u
#define KLEE_GNSS_USRT_MCU_A2D1_OFS             0x34u
#define KLEE_GNSS_USRT_MCU_D2A0_OFS             0x50u
#define KLEE_GNSS_USRT_MCU_D2A1_OFS             0x54u
#define KLEE_GNSS_USRT_STA_TX_IND_BIT           (1u << 3)
#define KLEE_GNSS_USRT_STA_NODATA_BIT           (1u << 1)
#define KLEE_GNSS_USRT_STA_RX_EMP_BIT           (1u << 29)
#define KLEE_GNSS_USRT_STA_TX_EMP_BIT           (1u << 25)

/* GPS_AON_TOP (offset from 0x18C00000; bus 0x80073000) */
#define KLEE_GNSS_AON_DSLEEP_CTL                0x00073108u
#define KLEE_GNSS_AON_WAKEUP_CTL                0x00073110u
#define KLEE_GNSS_AON_TCXO_MS_H                 0x00073114u
#define KLEE_GNSS_AON_TCXO_MS_L                 0x00073118u

/* MCUB handshake flag masks (gps_dsp_fsm.h:42-54) */
#define KLEE_GNSS_MCUB_D2AF_RAMCODE_READY       (1u << 0)
#define KLEE_GNSS_MCUB_D2AF_REG_READ_READY      (1u << 1)
#define KLEE_GNSS_MCUB_D2AF_REQ_MCU_ACTION      (1u << 2)
#define KLEE_GNSS_MCUB_D2AF_RESET_DONE          (1u << 3)
#define KLEE_GNSS_MCUB_A2DF_DCLK_79MHZ_REQ      (1u << 0)
#define KLEE_GNSS_MCUB_A2DF_DCLK_88MHZ_REQ      (1u << 1)
#define KLEE_GNSS_MCUB_A2DF_REG_READ_REQ        (1u << 2)
#define KLEE_GNSS_MCUB_A2DF_SET_CFG_REQ         (1u << 3)

/* ATF SMC OPIDs (gps_dl_hw_atf.h:10-108). Base SIP ID is UNRESOLVED! */
#define KLEE_GNSS_SMC_FUNC_ID_UNRESOLVED        0u
#define KLEE_GNSS_SMC_COMMON_ON_SET_FLAG        0x00u
#define KLEE_GNSS_SMC_WAKEUP_CONNINFRA_TOP_OFF  0x01u
#define KLEE_GNSS_SMC_COMMON_ON_PART1           0x02u
#define KLEE_GNSS_SMC_COMMON_ON_PART2           0x03u
#define KLEE_GNSS_SMC_COMMON_ON_PART3           0x04u
#define KLEE_GNSS_SMC_COMMON_ON_PART4           0x05u
#define KLEE_GNSS_SMC_COMMON_ON_PART5           0x0Au
#define KLEE_GNSS_SMC_PWR_STAT_CTRL             0x0Bu
#define KLEE_GNSS_SMC_SET_DSP_ON_AND_POLL_ACK   0x0Cu
#define KLEE_GNSS_SMC_USRT_CTRL                 0x0Du
#define KLEE_GNSS_SMC_CFG_DSP_MEM_AND_OFF       0x0Eu
#define KLEE_GNSS_SMC_COMMON_OFF_PART1          0x0Fu
#define KLEE_GNSS_SMC_COMMON_OFF_PART2          0x10u
#define KLEE_GNSS_SMC_SW_REQUEST_EMI_USAGE      0x11u
#define KLEE_GNSS_SMC_COMMON_OFF_PART3          0x12u
#define KLEE_GNSS_SMC_GET_MCUB_INFO             0x13u
#define KLEE_GNSS_SMC_CLEAR_MCUB_D2A_FLAG       0x14u
#define KLEE_GNSS_SMC_SET_DMA_START             0x16u
#define KLEE_GNSS_SMC_SET_DMA_STOP              0x1Cu
#define KLEE_GNSS_SMC_MVCD_GET_BOOT_UP_INFO     0x1Fu
#define KLEE_GNSS_SMC_MVCD_SEND_DSP_FRAGMENT    0x20u
#define KLEE_GNSS_SMC_SET_ADIE_CHIPID           0x4Au
#define KLEE_GNSS_SMC_GET_EMI_REMAP_VALUE       0x52u

/* Verified timeouts (gps_dsp_fsm.h:69-71) */
#define KLEE_GNSS_DSP_RESET_TIMEOUT_MS          180u
#define KLEE_GNSS_DSP_MVCD_TIMEOUT_MS           1000u
#define KLEE_GNSS_DSP_WAKEUP_TIMEOUT_MS         180u
#define KLEE_GNSS_DEFAULT_POLL_TRIES            20u
#define KLEE_GNSS_DEFAULT_POLL_STEP_US          500u

/* ============================================================================
 * 3. ABI-Compatible Fix Structure (mirrors bsd/sys/board/loc.h version 2)
 * ============================================================================ */

#ifdef MT6899_GNSS_HOST_TEST
#define DARWIN_GNSS_HAS_ALT     (1u << 0)
#define DARWIN_GNSS_HAS_VACC    (1u << 1)
#define DARWIN_GNSS_HAS_SPEED   (1u << 2)
#define DARWIN_GNSS_HAS_COURSE  (1u << 3)
#define DARWIN_GNSS_HAS_UTC     (1u << 4)

struct darwin_gnss_fix {
	uint32_t version;        /* 2 */
	uint32_t valid;          /* 1 when lat/lon valid */
	uint64_t lat;            /* IEEE-754 double bits, degrees (WGS 84) */
	uint64_t lon;            /* IEEE-754 double bits, degrees */
	uint32_t alt;            /* IEEE-754 float bits, metres */
	uint32_t hacc;           /* IEEE-754 float bits, metres */
	uint32_t vacc;           /* IEEE-754 float bits, metres */
	uint32_t speed;          /* IEEE-754 float bits, m/s */
	uint32_t course;         /* IEEE-754 float bits, degrees from north */
	uint32_t has;            /* DARWIN_GNSS_HAS_* */
	int64_t  utc_ms;         /* ms since 1970 (0 if unset) */
	uint32_t satellites;     /* satellites used in fix */
	uint32_t session_status; /* 0 success, 1 in progress, 2 failure, 3 timeout */
};
#endif

/* ============================================================================
 * 4. MKIMG 0x58881688 (512-byte Header) Parser & Validator
 * ============================================================================ */

struct klee_gnss_mkimg_info {
	uint32_t magic;
	uint32_t data_size;
	uint32_t load_addr;
	uint32_t mode;
	char     name[KLEE_GNSS_MKIMG_NAME_LEN + 1u];
	size_t   payload_offset;
	size_t   total_size;
};

static inline uint32_t
klee_gnss_rd_le32(const uint8_t *p)
{
	return ((uint32_t)p[0]) |
	       ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}

static inline KLEE_GNSS_UNUSED void
klee_gnss_wr_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xFFu);
	p[1] = (uint8_t)((v >> 8) & 0xFFu);
	p[2] = (uint8_t)((v >> 16) & 0xFFu);
	p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline uint16_t
klee_gnss_rd_le16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0]) | ((uint16_t)p[1] << 8));
}

static inline void
klee_gnss_wr_le16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xFFu);
	p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

/*
 * Parse and strictly validate a standard MediaTek 512-byte MKIMG header
 * (`connsys_gnss_a` / sdc44). Checks magic, non-zero payload size, integer
 * overflow on (header + data_size), buffer bounds, NUL-terminated printable
 * ASCII name, and optional EMI ceiling (`max_payload_size`, 0 = default
 * KLEE_GNSS_RO_EMI_SIZE).
 */
static inline int
klee_gnss_parse_mkimg(const uint8_t *buf, size_t buf_len,
                      size_t max_payload_size,
                      struct klee_gnss_mkimg_info *out)
{
	uint32_t magic, dsize, maddr, mode;
	size_t limit, total;
	bool saw_nul = false;

	if (buf == NULL || out == NULL) {
		return KLEE_GNSS_ERR_INVAL;
	}
	memset(out, 0, sizeof(*out));

	if (buf_len < KLEE_GNSS_MKIMG_HDR_SIZE) {
		return KLEE_GNSS_ERR_BADMSG;
	}

	magic = klee_gnss_rd_le32(buf + 0x00u);
	dsize = klee_gnss_rd_le32(buf + 0x04u);
	maddr = klee_gnss_rd_le32(buf + 0x28u);
	mode  = klee_gnss_rd_le32(buf + 0x2Cu);

	if (magic != KLEE_GNSS_MKIMG_MAGIC) {
		return KLEE_GNSS_ERR_BADMSG;
	}
	if (dsize == 0u) {
		return KLEE_GNSS_ERR_BADMSG;
	}

	/* Overflow-safe total size check: 512 + dsize */
	if ((size_t)dsize > SIZE_MAX - KLEE_GNSS_MKIMG_HDR_SIZE) {
		return KLEE_GNSS_ERR_OVERFLOW;
	}
	total = KLEE_GNSS_MKIMG_HDR_SIZE + (size_t)dsize;
	if (total > buf_len) {
		return KLEE_GNSS_ERR_BADMSG;
	}

	limit = (max_payload_size != 0u) ? max_payload_size : (size_t)KLEE_GNSS_RO_EMI_SIZE;
	if ((size_t)dsize > limit) {
		return KLEE_GNSS_ERR_RANGE;
	}

	/* Validate ASCII image name in bytes [0x08..0x27] */
	for (size_t i = 0; i < KLEE_GNSS_MKIMG_NAME_LEN; i++) {
		uint8_t c = buf[0x08u + i];
		if (c == 0u) {
			saw_nul = true;
			out->name[i] = '\0';
			break;
		}
		if (c < 0x20u || c > 0x7Eu) {
			return KLEE_GNSS_ERR_BADMSG;
		}
		out->name[i] = (char)c;
	}
	if (!saw_nul) {
		return KLEE_GNSS_ERR_BADMSG;
	}
	out->name[KLEE_GNSS_MKIMG_NAME_LEN] = '\0';

	out->magic          = magic;
	out->data_size      = dsize;
	out->load_addr      = maddr;
	out->mode           = mode;
	out->payload_offset = KLEE_GNSS_MKIMG_HDR_SIZE;
	out->total_size     = total;
	return KLEE_GNSS_OK;
}

/* ============================================================================
 * 5. Strict EMI Bounds Guard & Physical-to-Bus Remap Helper
 * ============================================================================ */

struct klee_gnss_emi_window {
	uint64_t consys_emi_pa;     /* Must equal KLEE_CONSYS_EMI_PA (0x87E00000) */
	uint32_t consys_emi_size;   /* Must equal KLEE_CONSYS_EMI_SIZE (0x00C00000) */
	uint32_t gps_offset;        /* Verified offset of ro-gps sub-window inside consys_emi_pa */
	uint32_t gps_size;          /* Must be > 0 and <= KLEE_GNSS_RO_EMI_SIZE (0x0A0000) */
	uint8_t *virt_base;         /* Optional host-mapped VA pointing to gps_offset */
};

static inline bool
klee_gnss_ranges_overlap(uint32_t a_off, uint32_t a_sz, uint32_t b_off, uint32_t b_sz)
{
	return (a_off < (b_off + b_sz)) && (b_off < (a_off + a_sz));
}

static inline int
klee_gnss_emi_validate_window(const struct klee_gnss_emi_window *w)
{
	if (w == NULL) {
		return KLEE_GNSS_ERR_INVAL;
	}
	if (w->consys_emi_pa != KLEE_CONSYS_EMI_PA) {
		return KLEE_GNSS_ERR_ACCES;
	}
	if (w->consys_emi_size == 0u || w->consys_emi_size > KLEE_CONSYS_EMI_SIZE) {
		return KLEE_GNSS_ERR_RANGE;
	}
	if (w->gps_offset == KLEE_GNSS_EMI_OFFSET_UNRESOLVED) {
		return KLEE_GNSS_ERR_NOTSUP;
	}
	if (w->gps_size == 0u || w->gps_size > KLEE_GNSS_RO_EMI_SIZE) {
		return KLEE_GNSS_ERR_RANGE;
	}
	if ((w->gps_offset & 0xFFFu) != 0u) {
		return KLEE_GNSS_ERR_INVAL;
	}
	if (w->gps_offset > w->consys_emi_size ||
	    w->gps_size > (w->consys_emi_size - w->gps_offset)) {
		return KLEE_GNSS_ERR_OVERFLOW;
	}
	/* Enforce explicit non-overlap against ro-wifi, ro-bt, and BEIF */
	if (klee_gnss_ranges_overlap(w->gps_offset, w->gps_size,
	        KLEE_CONSYS_RO_WIFI_EMI_OFF, KLEE_CONSYS_RO_WIFI_EMI_SIZE) ||
	    klee_gnss_ranges_overlap(w->gps_offset, w->gps_size,
	        KLEE_CONSYS_RO_BT_EMI_OFF, KLEE_CONSYS_RO_BT_EMI_SIZE) ||
	    klee_gnss_ranges_overlap(w->gps_offset, w->gps_size,
	        KLEE_GNSS_BEIF_EMI_OFF, KLEE_GNSS_BEIF_EMI_SIZE)) {
		return KLEE_GNSS_ERR_ACCES;
	}
	return KLEE_GNSS_OK;
}

static inline int
klee_gnss_emi_check_range(const struct klee_gnss_emi_window *w,
                          size_t offset, size_t len)
{
	int rc = klee_gnss_emi_validate_window(w);
	if (rc != KLEE_GNSS_OK) {
		return rc;
	}
	if (len == 0u) {
		return KLEE_GNSS_OK;
	}
	if (offset > (size_t)w->gps_size || len > ((size_t)w->gps_size - offset)) {
		return KLEE_GNSS_ERR_RANGE;
	}
	return KLEE_GNSS_OK;
}

static inline int
klee_gnss_emi_stage_write(const struct klee_gnss_emi_window *w,
                          size_t offset, const uint8_t *src, size_t len)
{
	int rc;

	if (src == NULL && len != 0u) {
		return KLEE_GNSS_ERR_INVAL;
	}
	rc = klee_gnss_emi_check_range(w, offset, len);
	if (rc != KLEE_GNSS_OK) {
		return rc;
	}
	if (len == 0u) {
		return KLEE_GNSS_OK;
	}
	if (w->virt_base == NULL) {
		return KLEE_GNSS_ERR_NODEV;
	}
	memcpy(w->virt_base + offset, src, len);
	return KLEE_GNSS_OK;
}

/* Overflow-safe mirror of gps_dl_emi_remap_phy_to_bus_addr_inner() */
static inline KLEE_GNSS_UNUSED int
klee_gnss_emi_phy_to_bus(uint64_t phy_base, uint64_t phy_addr,
                         uint32_t bus_base, uint32_t *bus_addr_out)
{
	uint64_t aligned_base, delta;

	if (bus_addr_out == NULL) {
		return KLEE_GNSS_ERR_INVAL;
	}
	*bus_addr_out = 0u;
	aligned_base = phy_base & ~(KLEE_GNSS_EMI_REMAP_ALIGN - 1ULL);
	if (phy_addr < aligned_base) {
		return KLEE_GNSS_ERR_RANGE;
	}
	delta = phy_addr - aligned_base;
	if (delta >= KLEE_GNSS_EMI_REMAP_WINDOW) {
		return KLEE_GNSS_ERR_RANGE;
	}
	if (delta > (uint64_t)(UINT32_MAX - bus_base)) {
		return KLEE_GNSS_ERR_OVERFLOW;
	}
	*bus_addr_out = bus_base + (uint32_t)delta;
	return KLEE_GNSS_OK;
}

/* ============================================================================
 * 6. Data-Link Transport Envelope & NMEA-0183 Pure-Integer Bridge
 * ============================================================================ */

/*
 * XNU host-side transport envelope for staging GNSS link frames (L1/DL0, L5/DL1)
 * over USRT/BGF_GPS_DMA buffers. NOTE: this is NOT claimed to be the internal
 * proprietary Android `mnld` / MVCD binary wire format (flagged unresolved).
 *
 * Wire layout (little-endian):
 *   [0..1]  magic    = 0x474E ('G', 'N') -> LE bytes { 0x4E, 0x47 }
 *   [2]     link_id  (0 = L1/DL0, 1 = L5/DL1)
 *   [3]     pkt_type (1 = NMEA, 2 = CMD, 3 = ACK, 4 = FW_CTRL)
 *   [4..5]  seq      (uint16_t)
 *   [6..7]  len      (payload bytes, 0..KLEE_GNSS_DL_MAX_PAYLOAD)
 *   [8..]   payload  (len bytes)
 *   [8+len] crc16    (CRC-16/CCITT-FALSE over bytes [0..8+len-1], LE)
 */
#define KLEE_GNSS_DL_FRAME_MAGIC                0x474Eu
#define KLEE_GNSS_DL_FRAME_HDR_SIZE             8u
#define KLEE_GNSS_DL_FRAME_CRC_SIZE             2u
#define KLEE_GNSS_DL_MAX_PAYLOAD                1024u

#define KLEE_GNSS_DL_LINK_L1                    0u
#define KLEE_GNSS_DL_LINK_L5                    1u
#define KLEE_GNSS_DL_PKT_NMEA                   1u
#define KLEE_GNSS_DL_PKT_CMD                    2u
#define KLEE_GNSS_DL_PKT_ACK                    3u
#define KLEE_GNSS_DL_PKT_FW_CTRL                4u

struct klee_gnss_dl_frame_hdr {
	uint8_t  link_id;
	uint8_t  pkt_type;
	uint16_t seq;
	uint16_t payload_len;
};

static inline uint16_t
klee_gnss_crc16_ccitt(const uint8_t *data, size_t len)
{
	uint16_t crc = 0xFFFFu;

	for (size_t i = 0; i < len; i++) {
		crc ^= (uint16_t)((uint16_t)data[i] << 8);
		for (int b = 0; b < 8; b++) {
			if ((crc & 0x8000u) != 0u) {
				crc = (uint16_t)(((unsigned int)crc << 1) ^ 0x1021u);
			} else {
				crc = (uint16_t)(crc << 1);
			}
		}
	}
	return crc;
}

static inline KLEE_GNSS_UNUSED int
klee_gnss_dl_frame_encode(const struct klee_gnss_dl_frame_hdr *hdr,
                          const uint8_t *payload, size_t payload_len,
                          uint8_t *out, size_t out_cap, size_t *out_len)
{
	size_t frame_len;
	uint16_t crc;

	if (hdr == NULL || out == NULL || out_len == NULL) {
		return KLEE_GNSS_ERR_INVAL;
	}
	if (payload_len > 0u && payload == NULL) {
		return KLEE_GNSS_ERR_INVAL;
	}
	if (hdr->link_id > KLEE_GNSS_DL_LINK_L5 || payload_len > KLEE_GNSS_DL_MAX_PAYLOAD) {
		return KLEE_GNSS_ERR_INVAL;
	}
	frame_len = KLEE_GNSS_DL_FRAME_HDR_SIZE + payload_len + KLEE_GNSS_DL_FRAME_CRC_SIZE;
	if (out_cap < frame_len) {
		return KLEE_GNSS_ERR_RANGE;
	}

	klee_gnss_wr_le16(out + 0u, KLEE_GNSS_DL_FRAME_MAGIC);
	out[2] = hdr->link_id;
	out[3] = hdr->pkt_type;
	klee_gnss_wr_le16(out + 4u, hdr->seq);
	klee_gnss_wr_le16(out + 6u, (uint16_t)payload_len);
	if (payload_len > 0u) {
		memcpy(out + KLEE_GNSS_DL_FRAME_HDR_SIZE, payload, payload_len);
	}
	crc = klee_gnss_crc16_ccitt(out, KLEE_GNSS_DL_FRAME_HDR_SIZE + payload_len);
	klee_gnss_wr_le16(out + KLEE_GNSS_DL_FRAME_HDR_SIZE + payload_len, crc);
	*out_len = frame_len;
	return KLEE_GNSS_OK;
}

static inline KLEE_GNSS_UNUSED int
klee_gnss_dl_frame_decode(const uint8_t *in, size_t in_len,
                          struct klee_gnss_dl_frame_hdr *hdr_out,
                          const uint8_t **payload_out, size_t *consumed_out)
{
	uint16_t magic, plen, got_crc, exp_crc;
	uint8_t link_id, pkt_type;
	size_t frame_len;

	if (in == NULL || hdr_out == NULL || payload_out == NULL) {
		return KLEE_GNSS_ERR_INVAL;
	}
	if (in_len < KLEE_GNSS_DL_FRAME_HDR_SIZE + KLEE_GNSS_DL_FRAME_CRC_SIZE) {
		return KLEE_GNSS_ERR_BADMSG;
	}
	magic = klee_gnss_rd_le16(in + 0u);
	if (magic != KLEE_GNSS_DL_FRAME_MAGIC) {
		return KLEE_GNSS_ERR_BADMSG;
	}
	link_id  = in[2];
	pkt_type = in[3];
	plen     = klee_gnss_rd_le16(in + 6u);
	if (link_id > KLEE_GNSS_DL_LINK_L5 || plen > KLEE_GNSS_DL_MAX_PAYLOAD) {
		return KLEE_GNSS_ERR_BADMSG;
	}
	frame_len = KLEE_GNSS_DL_FRAME_HDR_SIZE + (size_t)plen + KLEE_GNSS_DL_FRAME_CRC_SIZE;
	if (in_len < frame_len) {
		return KLEE_GNSS_ERR_BADMSG;
	}
	exp_crc = klee_gnss_crc16_ccitt(in, KLEE_GNSS_DL_FRAME_HDR_SIZE + (size_t)plen);
	got_crc = klee_gnss_rd_le16(in + KLEE_GNSS_DL_FRAME_HDR_SIZE + (size_t)plen);
	if (got_crc != exp_crc) {
		return KLEE_GNSS_ERR_BADMSG;
	}
	hdr_out->link_id     = link_id;
	hdr_out->pkt_type    = pkt_type;
	hdr_out->seq         = klee_gnss_rd_le16(in + 4u);
	hdr_out->payload_len = plen;
	*payload_out         = in + KLEE_GNSS_DL_FRAME_HDR_SIZE;
	if (consumed_out != NULL) {
		*consumed_out = frame_len;
	}
	return KLEE_GNSS_OK;
}

/* ---- Pure-integer IEEE-754 encoder (no floating-point instructions in XNU) ---- */

/* Convert (num / 10^dec_places) with optional sign into IEEE-754 double bits. */
static inline uint64_t
klee_gnss_scaled_to_f64_bits(uint64_t abs_num, uint32_t denom, bool neg)
{
	uint64_t sign_bit = neg ? (1ULL << 63) : 0ULL;
	uint64_t q, r, mant = 0ULL;
	int exp = 0;

	if (abs_num == 0ULL || denom == 0u) {
		return sign_bit;
	}

	/* Normalize quotient into [1.0, 2.0) in exact binary long division */
	q = abs_num / denom;
	r = abs_num % denom;

	if (q > 0ULL) {
		uint64_t tmp = q;
		while (tmp > 1ULL) {
			tmp >>= 1;
			exp++;
		}
		int shift = exp;
		uint64_t int_part = q;
		if (shift >= 52) {
			mant = (int_part >> (shift - 52)) & ((1ULL << 52) - 1ULL);
		} else {
			int rem_bits = 52 - shift;
			mant = (int_part & ((1ULL << shift) - 1ULL)) << rem_bits;
			for (int i = rem_bits - 1; i >= 0; i--) {
				r <<= 1;
				if (r >= denom) {
					r -= denom;
					mant |= (1ULL << i);
				}
			}
			/* Round to nearest-up */
			if ((r << 1) >= denom) {
				mant++;
				if (mant == (1ULL << 52)) {
					mant = 0ULL;
					exp++;
				}
			}
		}
	} else {
		/* Value < 1.0: shift remainder left until leading 1 bit */
		while (exp > -1022) {
			exp--;
			r <<= 1;
			if (r >= denom) {
				r -= denom;
				break;
			}
		}
		for (int i = 51; i >= 0; i--) {
			r <<= 1;
			if (r >= denom) {
				r -= denom;
				mant |= (1ULL << i);
			}
		}
		if ((r << 1) >= denom) {
			mant++;
			if (mant == (1ULL << 52)) {
				mant = 0ULL;
				exp++;
			}
		}
	}

	uint64_t biased = (uint64_t)(exp + 1023);
	return sign_bit | (biased << 52) | (mant & ((1ULL << 52) - 1ULL));
}

static inline uint32_t
klee_gnss_scaled_to_f32_bits(uint64_t abs_num, uint32_t denom, bool neg)
{
	uint32_t sign_bit = neg ? (1u << 31) : 0u;
	uint64_t d = klee_gnss_scaled_to_f64_bits(abs_num, denom, false);
	int exp64 = (int)((d >> 52) & 0x7FFu) - 1023;
	uint64_t mant64 = d & ((1ULL << 52) - 1ULL);

	if ((d & ~(1ULL << 63)) == 0ULL) {
		return sign_bit;
	}
	if (exp64 < -126) {
		return sign_bit;
	}
	if (exp64 > 127) {
		return sign_bit | (0xFFu << 23);
	}
	uint32_t mant32 = (uint32_t)(mant64 >> 29);
	if (((mant64 >> 28) & 1ULL) != 0ULL) {
		mant32++;
		if (mant32 == (1u << 23)) {
			mant32 = 0u;
			exp64++;
			if (exp64 > 127) {
				return sign_bit | (0xFFu << 23);
			}
		}
	}
	return sign_bit | ((uint32_t)(exp64 + 127) << 23) | (mant32 & 0x7FFFFFu);
}

/* ---- NMEA-0183 checksum & GGA/RMC parsing ---- */

static inline int
klee_gnss_hex_nibble(char c)
{
	if (c >= '0' && c <= '9') {
		return c - '0';
	}
	if (c >= 'A' && c <= 'F') {
		return c - 'A' + 10;
	}
	if (c >= 'a' && c <= 'f') {
		return c - 'a' + 10;
	}
	return -1;
}

/* Returns KLEE_GNSS_OK if sentence starts with '$', ends with "*XX" (optional CRLF),
 * and XOR checksum of bytes strictly between '$' and '*' matches XX. */
static inline int
klee_gnss_nmea_verify(const char *s, size_t len, size_t *body_len_out)
{
	uint8_t x = 0u;
	size_t star = 0u, end = len;
	int hi, lo;

	if (s == NULL) {
		return KLEE_GNSS_ERR_INVAL;
	}
	while (end > 0u && (s[end - 1u] == '\n' || s[end - 1u] == '\r')) {
		end--;
	}
	if (end < 6u || s[0] != '$') {
		return KLEE_GNSS_ERR_BADMSG;
	}
	for (size_t i = 1u; i < end; i++) {
		if (s[i] == '*') {
			star = i;
			break;
		}
		if ((uint8_t)s[i] < 0x20u || (uint8_t)s[i] > 0x7Eu) {
			return KLEE_GNSS_ERR_BADMSG;
		}
		x ^= (uint8_t)s[i];
	}
	if (star == 0u || star + 3u != end) {
		return KLEE_GNSS_ERR_BADMSG;
	}
	hi = klee_gnss_hex_nibble(s[star + 1u]);
	lo = klee_gnss_hex_nibble(s[star + 2u]);
	if (hi < 0 || lo < 0) {
		return KLEE_GNSS_ERR_BADMSG;
	}
	if ((uint8_t)((hi << 4) | lo) != x) {
		return KLEE_GNSS_ERR_BADMSG;
	}
	if (body_len_out != NULL) {
		*body_len_out = star - 1u;
	}
	return KLEE_GNSS_OK;
}

static inline const char *
klee_gnss_nmea_field(const char *body, size_t body_len, uint32_t idx, size_t *flen_out)
{
	uint32_t cur = 0u;
	size_t start = 0u;

	for (size_t i = 0u; i <= body_len; i++) {
		if (i == body_len || body[i] == ',') {
			if (cur == idx) {
				*flen_out = i - start;
				return body + start;
			}
			cur++;
			start = i + 1u;
		}
	}
	*flen_out = 0u;
	return NULL;
}

static inline bool
klee_gnss_parse_u32(const char *f, size_t flen, uint32_t *out)
{
	uint32_t v = 0u;

	if (f == NULL || flen == 0u) {
		return false;
	}
	for (size_t i = 0u; i < flen; i++) {
		if (f[i] < '0' || f[i] > '9') {
			return false;
		}
		uint32_t d = (uint32_t)(f[i] - '0');
		if (v > (UINT32_MAX - d) / 10u) {
			return false;
		}
		v = v * 10u + d;
	}
	*out = v;
	return true;
}

/* Parse decimal token into (abs_num, scale) where value = abs_num / scale, up to 6 fractional digits. */
static inline bool
klee_gnss_parse_dec(const char *f, size_t flen, uint64_t *num_out, uint32_t *scale_out, bool *neg_out)
{
	uint64_t n = 0ULL;
	uint32_t scale = 1u;
	size_t i = 0u;
	bool saw_dot = false, saw_digit = false, neg = false;

	if (f == NULL || flen == 0u) {
		return false;
	}
	if (f[0] == '-') {
		neg = true;
		i = 1u;
	} else if (f[0] == '+') {
		i = 1u;
	}
	for (; i < flen; i++) {
		if (f[i] == '.') {
			if (saw_dot) {
				return false;
			}
			saw_dot = true;
			continue;
		}
		if (f[i] < '0' || f[i] > '9') {
			return false;
		}
		saw_digit = true;
		if (saw_dot && scale >= 1000000u) {
			continue; /* clamp precision at 1e-6 */
		}
		uint32_t d = (uint32_t)(f[i] - '0');
		if (n > (UINT64_MAX - d) / 10ULL) {
			return false;
		}
		n = n * 10ULL + d;
		if (saw_dot) {
			scale *= 10u;
		}
	}
	if (!saw_digit) {
		return false;
	}
	*num_out   = n;
	*scale_out = scale;
	*neg_out   = neg;
	return true;
}

/* Parse NMEA ddmm.mmmm / dddmm.mmmm + hemisphere into IEEE-754 double bits (zero FP). */
static inline bool
klee_gnss_parse_nmea_coord(const char *f, size_t flen, char hemi,
                           uint32_t deg_digits, uint64_t *f64_bits_out)
{
	uint64_t deg = 0ULL, min_scaled = 0ULL;
	uint32_t scale = 1u;
	bool neg = false, saw_dot = false;

	if (f == NULL || flen <= deg_digits + 2u) {
		return false;
	}
	if (deg_digits == 2u) {
		if (hemi == 'S') {
			neg = true;
		} else if (hemi != 'N') {
			return false;
		}
	} else if (deg_digits == 3u) {
		if (hemi == 'W') {
			neg = true;
		} else if (hemi != 'E') {
			return false;
		}
	} else {
		return false;
	}

	for (uint32_t i = 0u; i < deg_digits; i++) {
		if (f[i] < '0' || f[i] > '9') {
			return false;
		}
		deg = deg * 10ULL + (uint64_t)(f[i] - '0');
	}
	for (size_t i = deg_digits; i < flen; i++) {
		if (f[i] == '.') {
			if (saw_dot) {
				return false;
			}
			saw_dot = true;
			continue;
		}
		if (f[i] < '0' || f[i] > '9') {
			return false;
		}
		if (saw_dot && scale >= 1000000u) {
			continue;
		}
		uint64_t d = (uint64_t)(f[i] - '0');
		if (min_scaled > (UINT64_MAX - d) / 10ULL) {
			return false;
		}
		min_scaled = min_scaled * 10ULL + d;
		if (saw_dot) {
			scale *= 10u;
		}
	}
	/* Range check: degrees and minutes */
	if (min_scaled >= (uint64_t)scale * 60ULL) {
		return false;
	}
	if ((deg_digits == 2u && deg > 90ULL) || (deg_digits == 3u && deg > 180ULL)) {
		return false;
	}
	if ((deg_digits == 2u && deg == 90ULL && min_scaled > 0ULL) ||
	    (deg_digits == 3u && deg == 180ULL && min_scaled > 0ULL)) {
		return false;
	}
	/* Total = (deg * 60 * scale + min_scaled) / (60 * scale) */
	uint32_t denom = 60u * scale;
	if (deg > (UINT64_MAX - min_scaled) / (uint64_t)denom) {
		return false;
	}
	uint64_t total_num = deg * (uint64_t)denom + min_scaled;
	*f64_bits_out = klee_gnss_scaled_to_f64_bits(total_num, denom, neg);
	return true;
}

/*
 * Parse a verified NMEA GGA sentence ($xxGGA) into struct darwin_gnss_fix.
 * Returns 1 if fix updated, 0 if ignored (non-GGA or no fix), <0 on malformed.
 */
static inline int
klee_gnss_nmea_apply_gga(struct darwin_gnss_fix *fix, const char *sentence, size_t len)
{
	size_t body_len = 0u, flen = 0u;
	const char *body, *f, *h;
	uint32_t qual = 0u, sats = 0u, alt_scale = 1u;
	uint64_t lat_bits = 0ULL, lon_bits = 0ULL, alt_num = 0ULL;
	bool alt_neg = false;
	int rc;

	if (fix == NULL) {
		return KLEE_GNSS_ERR_INVAL;
	}
	rc = klee_gnss_nmea_verify(sentence, len, &body_len);
	if (rc != KLEE_GNSS_OK) {
		return rc;
	}
	body = sentence + 1u;
	f = klee_gnss_nmea_field(body, body_len, 0u, &flen);
	if (f == NULL || flen != 5u || f[2] != 'G' || f[3] != 'G' || f[4] != 'A') {
		return 0; /* not GGA */
	}
	f = klee_gnss_nmea_field(body, body_len, 6u, &flen);
	if (!klee_gnss_parse_u32(f, flen, &qual)) {
		return KLEE_GNSS_ERR_BADMSG;
	}
	fix->version = 2u;
	if (qual == 0u) {
		fix->valid = 0u;
		fix->session_status = 1u; /* in progress, no fix */
		return 1;
	}

	/* lat/N, lon/E */
	f = klee_gnss_nmea_field(body, body_len, 2u, &flen);
	size_t hlen = 0u;
	h = klee_gnss_nmea_field(body, body_len, 3u, &hlen);
	if (h == NULL || hlen != 1u ||
	    !klee_gnss_parse_nmea_coord(f, flen, h[0], 2u, &lat_bits)) {
		return KLEE_GNSS_ERR_BADMSG;
	}
	f = klee_gnss_nmea_field(body, body_len, 4u, &flen);
	h = klee_gnss_nmea_field(body, body_len, 5u, &hlen);
	if (h == NULL || hlen != 1u ||
	    !klee_gnss_parse_nmea_coord(f, flen, h[0], 3u, &lon_bits)) {
		return KLEE_GNSS_ERR_BADMSG;
	}

	f = klee_gnss_nmea_field(body, body_len, 7u, &flen);
	(void)klee_gnss_parse_u32(f, flen, &sats);

	fix->lat            = lat_bits;
	fix->lon            = lon_bits;
	fix->satellites     = sats;
	fix->valid          = 1u;
	fix->session_status = 0u;

	fix->has &= ~DARWIN_GNSS_HAS_ALT;
	f = klee_gnss_nmea_field(body, body_len, 9u, &flen);
	if (klee_gnss_parse_dec(f, flen, &alt_num, &alt_scale, &alt_neg)) {
		fix->alt  = klee_gnss_scaled_to_f32_bits(alt_num, alt_scale, alt_neg);
		fix->has |= DARWIN_GNSS_HAS_ALT;
	}
	return 1;
}

/* ============================================================================
 * 7. CONNSYS-Gated Probe, Power State Machine & NMEA Bridge Context
 * ============================================================================ */

enum klee_gnss_state_id {
	KLEE_GNSS_ST_OFF = 0,
	KLEE_GNSS_ST_PROBED_RO,
	KLEE_GNSS_ST_FW_VALIDATED,
	KLEE_GNSS_ST_EMI_STAGED,
	KLEE_GNSS_ST_POWER_REQUESTED,
	KLEE_GNSS_ST_BGF_READY,
	KLEE_GNSS_ST_LINK_READY,
	KLEE_GNSS_ST_ERROR,
};

struct klee_gnss_ops {
	void     *ctx;
	bool     (*connsys_ready)(void *ctx);
	uint32_t (*rd32)(void *ctx, uint64_t phys_addr);
	void     (*wr32)(void *ctx, uint64_t phys_addr, uint32_t val);
	void     (*delay_us)(void *ctx, uint32_t usec);
	/* Optional verified TF-A SMC hook (NULL = refuse SMC with ERR_NOTSUP). */
	int      (*smc_gps_control)(void *ctx, uint32_t opid, uint64_t a1, uint64_t a2, uint64_t *r1);
	/* Optional NMEA bridge callback mirroring gnss.c state notifications. */
	void     (*on_fix)(void *ctx, const struct darwin_gnss_fix *fix);
};

struct klee_gnss_ro_snapshot {
	uint32_t ci_conn_infra_ver;
	uint32_t ci_bgf_on_ack;
	uint32_t ci_bgf_off_ack;
	uint32_t ci_gps_pwrctrl0;
	uint32_t ci_pwrctrl1;
	uint32_t ci_conn2gps_slp_sta;
	uint32_t ci_gps2conn_slp_sta;
	bool     bgf_accessible;
	uint32_t bgf_ip_ver;
	uint32_t bgf_ip_cfg;
	uint32_t bgf_clkgen1;
	uint32_t bgf_l1_pwr_ctl;
	uint32_t bgf_l5_pwr_ctl;
	uint32_t bgf_top_off_pwr_ctl;
};

struct klee_gnss_ctx {
	uint32_t                    level;
	enum klee_gnss_state_id     state;
	int                         last_err;
	bool                        connsys_gate_ok;
	bool                        smc_common_on_called;
	bool                        gps_func_enabled_by_us;
	bool                        slp_prot_cleared_by_us;
	struct klee_gnss_ops        ops;
	struct klee_gnss_ro_snapshot snap;
	struct klee_gnss_mkimg_info fw_info;
	struct klee_gnss_emi_window emi;
	struct darwin_gnss_fix      last_fix;
};

static inline bool
klee_gnss_check_connsys_gate(struct klee_gnss_ctx *c)
{
	if (c == NULL || c->ops.connsys_ready == NULL) {
		return false;
	}
	c->connsys_gate_ok = c->ops.connsys_ready(c->ops.ctx);
	return c->connsys_gate_ok;
}

static inline bool
klee_gnss_poll_eq(struct klee_gnss_ctx *c, uint64_t phys_addr,
                  uint32_t mask, uint32_t expect,
                  uint32_t tries, uint32_t step_us, uint32_t *last_out)
{
	uint32_t v = 0u;

	for (uint32_t i = 0u; i < tries; i++) {
		v = c->ops.rd32(c->ops.ctx, phys_addr);
		if ((v & mask) == expect) {
			if (last_out != NULL) {
				*last_out = v;
			}
			return true;
		}
		if (c->ops.delay_us != NULL && step_us > 0u) {
			c->ops.delay_us(c->ops.ctx, step_us);
		}
	}
	if (last_out != NULL) {
		*last_out = v;
	}
	return false;
}

/*
 * Step 1 (klee_gnss=1): Strictly read-only status probe.
 * Refuses ALL MMIO reads if CONNSYS is not ready.
 */
static inline int
klee_gnss_probe_ro(struct klee_gnss_ctx *c)
{
	struct klee_gnss_ro_snapshot *s;

	if (c == NULL || c->ops.rd32 == NULL) {
		return KLEE_GNSS_ERR_INVAL;
	}
	if (!klee_gnss_check_connsys_gate(c)) {
		c->last_err = KLEE_GNSS_ERR_NODEV;
		return KLEE_GNSS_ERR_NODEV;
	}

	s = &c->snap;
	memset(s, 0, sizeof(*s));

	s->ci_conn_infra_ver   = c->ops.rd32(c->ops.ctx, KLEE_GNSS_CONN_INFRA_PHYS + KLEE_GNSS_CI_CFG_IP_VERSION);
	s->ci_bgf_on_ack       = c->ops.rd32(c->ops.ctx, KLEE_GNSS_CONN_INFRA_PHYS + KLEE_GNSS_CI_RGU_BGFSYS_ON_ACK_ST);
	s->ci_bgf_off_ack      = c->ops.rd32(c->ops.ctx, KLEE_GNSS_CONN_INFRA_PHYS + KLEE_GNSS_CI_RGU_BGFSYS_OFF_ACK_ST);
	s->ci_gps_pwrctrl0     = c->ops.rd32(c->ops.ctx, KLEE_GNSS_CONN_INFRA_PHYS + KLEE_GNSS_CI_CFG_ON_GPS_PWRCTRL0);
	s->ci_pwrctrl1         = c->ops.rd32(c->ops.ctx, KLEE_GNSS_CONN_INFRA_PHYS + KLEE_GNSS_CI_CFG_ON_PWRCTRL1);
	s->ci_conn2gps_slp_sta = c->ops.rd32(c->ops.ctx, KLEE_GNSS_CONN_INFRA_PHYS + KLEE_GNSS_CI_CFG_ON_CONN2GPS_SLP_STA);
	s->ci_gps2conn_slp_sta = c->ops.rd32(c->ops.ctx, KLEE_GNSS_CONN_INFRA_PHYS + KLEE_GNSS_CI_CFG_ON_GPS2CONN_SLP_STA);

	/* Only read BGF window (0x18C00000) when already powered & sleep-prot clear */
	if (s->ci_conn_infra_ver == KLEE_GNSS_CONN_INFRA_VER_EXPECT &&
	    (s->ci_pwrctrl1 & KLEE_GNSS_CI_CONN_INFRA_RDY_BIT) != 0u &&
	    (s->ci_gps_pwrctrl0 & KLEE_GNSS_CI_GPS_FUNC_EN_BIT) != 0u &&
	    (s->ci_bgf_off_ack & KLEE_GNSS_CI_ACK_PRIMARY_BIT) != 0u &&
	    (s->ci_conn2gps_slp_sta & (KLEE_GNSS_CI_SLP_RX_RDY_BIT | KLEE_GNSS_CI_SLP_TX_RDY_BIT)) == 0u &&
	    (s->ci_gps2conn_slp_sta & (KLEE_GNSS_CI_SLP_RX_RDY_BIT | KLEE_GNSS_CI_SLP_TX_RDY_BIT)) == 0u) {
		s->bgf_accessible      = true;
		s->bgf_ip_ver          = c->ops.rd32(c->ops.ctx, KLEE_GNSS_BGF_PHYS + KLEE_GNSS_BGF_CFG_IP_VERSION);
		s->bgf_ip_cfg          = c->ops.rd32(c->ops.ctx, KLEE_GNSS_BGF_PHYS + KLEE_GNSS_BGF_CFG_IP_CONFIG);
		s->bgf_clkgen1         = c->ops.rd32(c->ops.ctx, KLEE_GNSS_BGF_PHYS + KLEE_GNSS_BGF_CFG_CLKGEN1_CTL);
		s->bgf_l1_pwr_ctl      = c->ops.rd32(c->ops.ctx, KLEE_GNSS_BGF_PHYS + KLEE_GNSS_BGF_CFG_ON_L1_SLP_PWR_CTL);
		s->bgf_l5_pwr_ctl      = c->ops.rd32(c->ops.ctx, KLEE_GNSS_BGF_PHYS + KLEE_GNSS_BGF_CFG_ON_L5_SLP_PWR_CTL);
		s->bgf_top_off_pwr_ctl = c->ops.rd32(c->ops.ctx, KLEE_GNSS_BGF_PHYS + KLEE_GNSS_BGF_CFG_ON_TOP_OFF_PWR_CTL);
	}

	c->state    = KLEE_GNSS_ST_PROBED_RO;
	c->last_err = KLEE_GNSS_OK;
	return KLEE_GNSS_OK;
}

static inline void
klee_gnss_rollback(struct klee_gnss_ctx *c)
{
	if (c == NULL) {
		return;
	}
	if (c->ops.wr32 != NULL && c->ops.rd32 != NULL && c->connsys_gate_ok) {
		if (c->slp_prot_cleared_by_us) {
			/* Re-enable sleep protection (mirror gps_dl_hw_gps_sleep_prot_ctrl(0)) */
			uint32_t v = c->ops.rd32(c->ops.ctx, KLEE_GNSS_CONN_INFRA_PHYS + KLEE_GNSS_CI_CFG_ON_CONN2GPS_SLP_CTRL);
			c->ops.wr32(c->ops.ctx, KLEE_GNSS_CONN_INFRA_PHYS + KLEE_GNSS_CI_CFG_ON_CONN2GPS_SLP_CTRL,
			    v | KLEE_GNSS_CI_SLP_TX_SW_EN_BIT | KLEE_GNSS_CI_SLP_RX_SW_EN_BIT);
			v = c->ops.rd32(c->ops.ctx, KLEE_GNSS_CONN_INFRA_PHYS + KLEE_GNSS_CI_CFG_ON_GPS2CONN_SLP_CTRL);
			c->ops.wr32(c->ops.ctx, KLEE_GNSS_CONN_INFRA_PHYS + KLEE_GNSS_CI_CFG_ON_GPS2CONN_SLP_CTRL,
			    v | KLEE_GNSS_CI_SLP_TX_SW_EN_BIT | KLEE_GNSS_CI_SLP_RX_SW_EN_BIT);
			c->slp_prot_cleared_by_us = false;
		}
		if (c->gps_func_enabled_by_us) {
			uint32_t v = c->ops.rd32(c->ops.ctx, KLEE_GNSS_CONN_INFRA_PHYS + KLEE_GNSS_CI_CFG_ON_GPS_PWRCTRL0);
			c->ops.wr32(c->ops.ctx, KLEE_GNSS_CONN_INFRA_PHYS + KLEE_GNSS_CI_CFG_ON_GPS_PWRCTRL0,
			    v & ~KLEE_GNSS_CI_GPS_FUNC_EN_BIT);
			c->gps_func_enabled_by_us = false;
		}
	}
	if (c->smc_common_on_called && c->ops.smc_gps_control != NULL) {
		(void)c->ops.smc_gps_control(c->ops.ctx, KLEE_GNSS_SMC_COMMON_OFF_PART1, 0ULL, 0ULL, NULL);
		(void)c->ops.smc_gps_control(c->ops.ctx, KLEE_GNSS_SMC_COMMON_OFF_PART2, 0ULL, 0ULL, NULL);
		(void)c->ops.smc_gps_control(c->ops.ctx, KLEE_GNSS_SMC_COMMON_OFF_PART3, 0ULL, 0ULL, NULL);
		c->smc_common_on_called = false;
	}
	c->state = KLEE_GNSS_ST_OFF;
}

/*
 * Step 2 (klee_gnss=2): Gated FW validation, EMI staging & power-state machine.
 * Never touches MMIO if CONNSYS is not ready, never invokes an unverified SMC.
 */
static inline KLEE_GNSS_UNUSED int
klee_gnss_power_stage(struct klee_gnss_ctx *c,
                      const uint8_t *fw_img, size_t fw_len,
                      const struct klee_gnss_emi_window *emi_win,
                      uint32_t poll_tries, uint32_t poll_step_us)
{
	int rc;
	uint32_t val = 0u;
	uint64_t smc_ver = 0ULL;

	if (c == NULL || c->ops.rd32 == NULL || c->ops.wr32 == NULL) {
		return KLEE_GNSS_ERR_INVAL;
	}
	if (!klee_gnss_check_connsys_gate(c)) {
		c->last_err = KLEE_GNSS_ERR_NODEV;
		return KLEE_GNSS_ERR_NODEV;
	}
	if (poll_tries == 0u) {
		poll_tries = KLEE_GNSS_DEFAULT_POLL_TRIES;
	}

	/* 1. Validate MKIMG firmware header & size against ro-gps-emi-size */
	rc = klee_gnss_parse_mkimg(fw_img, fw_len, KLEE_GNSS_RO_EMI_SIZE, &c->fw_info);
	if (rc != KLEE_GNSS_OK) {
		c->state    = KLEE_GNSS_ST_ERROR;
		c->last_err = rc;
		return rc;
	}
	c->state = KLEE_GNSS_ST_FW_VALIDATED;

	/* 2. Validate EMI window & stage payload strictly within ro-gps bounds */
	rc = klee_gnss_emi_validate_window(emi_win);
	if (rc != KLEE_GNSS_OK) {
		c->last_err = rc;
		klee_gnss_rollback(c);
		return rc;
	}
	rc = klee_gnss_emi_stage_write(emi_win, 0u,
	    fw_img + c->fw_info.payload_offset, c->fw_info.data_size);
	if (rc != KLEE_GNSS_OK) {
		c->last_err = rc;
		klee_gnss_rollback(c);
		return rc;
	}
	c->emi   = *emi_win;
	c->state = KLEE_GNSS_ST_EMI_STAGED;

	/* 3. Refuse unverified TF-A SMC (MTK_SIP_KERNEL_GPS_CONTROL is UNRESOLVED) */
	if (c->ops.smc_gps_control == NULL) {
		c->last_err = KLEE_GNSS_ERR_NOTSUP;
		klee_gnss_rollback(c);
		return KLEE_GNSS_ERR_NOTSUP;
	}
	rc = c->ops.smc_gps_control(c->ops.ctx, KLEE_GNSS_SMC_COMMON_ON_PART1, 0ULL, 0ULL, &smc_ver);
	if (rc != KLEE_GNSS_OK) {
		c->last_err = rc;
		klee_gnss_rollback(c);
		return rc;
	}
	c->smc_common_on_called = true;
	c->state = KLEE_GNSS_ST_POWER_REQUESTED;

	/* 4. Poll CONN_INFRA_RDY + BGFSYS_ON_TOP primary/secondary ack */
	if (!klee_gnss_poll_eq(c, KLEE_GNSS_CONN_INFRA_PHYS + KLEE_GNSS_CI_CFG_ON_PWRCTRL1,
	    KLEE_GNSS_CI_CONN_INFRA_RDY_BIT, KLEE_GNSS_CI_CONN_INFRA_RDY_BIT,
	    poll_tries, poll_step_us, &val)) {
		c->last_err = KLEE_GNSS_ERR_TIMEDOUT;
		klee_gnss_rollback(c);
		return KLEE_GNSS_ERR_TIMEDOUT;
	}
	if (!klee_gnss_poll_eq(c, KLEE_GNSS_CONN_INFRA_PHYS + KLEE_GNSS_CI_RGU_BGFSYS_ON_ACK_ST,
	    KLEE_GNSS_CI_ACK_PRIMARY_BIT | KLEE_GNSS_CI_ACK_SECONDARY_BIT,
	    KLEE_GNSS_CI_ACK_PRIMARY_BIT | KLEE_GNSS_CI_ACK_SECONDARY_BIT,
	    poll_tries, poll_step_us, &val)) {
		c->last_err = KLEE_GNSS_ERR_TIMEDOUT;
		klee_gnss_rollback(c);
		return KLEE_GNSS_ERR_TIMEDOUT;
	}

	/* 5. Enable GPS function & poll BGFSYS_OFF_TOP ack */
	val = c->ops.rd32(c->ops.ctx, KLEE_GNSS_CONN_INFRA_PHYS + KLEE_GNSS_CI_CFG_ON_GPS_PWRCTRL0);
	if ((val & KLEE_GNSS_CI_GPS_FUNC_EN_BIT) == 0u) {
		c->ops.wr32(c->ops.ctx, KLEE_GNSS_CONN_INFRA_PHYS + KLEE_GNSS_CI_CFG_ON_GPS_PWRCTRL0,
		    val | KLEE_GNSS_CI_GPS_FUNC_EN_BIT);
		c->gps_func_enabled_by_us = true;
	}
	if (!klee_gnss_poll_eq(c, KLEE_GNSS_CONN_INFRA_PHYS + KLEE_GNSS_CI_RGU_BGFSYS_OFF_ACK_ST,
	    KLEE_GNSS_CI_ACK_PRIMARY_BIT | KLEE_GNSS_CI_OFF_ACK_SECONDARY_MASK,
	    KLEE_GNSS_CI_ACK_PRIMARY_BIT | KLEE_GNSS_CI_OFF_ACK_SECONDARY_MASK,
	    poll_tries, poll_step_us, &val)) {
		c->last_err = KLEE_GNSS_ERR_TIMEDOUT;
		klee_gnss_rollback(c);
		return KLEE_GNSS_ERR_TIMEDOUT;
	}

	/* 6. Disable conn2gps / gps2conn sleep protection (gps_dl_hw_dep_bgf.c:200-232) */
	val = c->ops.rd32(c->ops.ctx, KLEE_GNSS_CONN_INFRA_PHYS + KLEE_GNSS_CI_CFG_ON_CONN2GPS_SLP_CTRL);
	c->ops.wr32(c->ops.ctx, KLEE_GNSS_CONN_INFRA_PHYS + KLEE_GNSS_CI_CFG_ON_CONN2GPS_SLP_CTRL,
	    val & ~(KLEE_GNSS_CI_SLP_TX_SW_EN_BIT | KLEE_GNSS_CI_SLP_RX_SW_EN_BIT));
	c->slp_prot_cleared_by_us = true;
	if (!klee_gnss_poll_eq(c, KLEE_GNSS_CONN_INFRA_PHYS + KLEE_GNSS_CI_CFG_ON_CONN2GPS_SLP_STA,
	    KLEE_GNSS_CI_SLP_RX_RDY_BIT | KLEE_GNSS_CI_SLP_TX_RDY_BIT, 0u,
	    poll_tries, poll_step_us, &val)) {
		c->last_err = KLEE_GNSS_ERR_TIMEDOUT;
		klee_gnss_rollback(c);
		return KLEE_GNSS_ERR_TIMEDOUT;
	}

	val = c->ops.rd32(c->ops.ctx, KLEE_GNSS_CONN_INFRA_PHYS + KLEE_GNSS_CI_CFG_ON_GPS2CONN_SLP_CTRL);
	c->ops.wr32(c->ops.ctx, KLEE_GNSS_CONN_INFRA_PHYS + KLEE_GNSS_CI_CFG_ON_GPS2CONN_SLP_CTRL,
	    val & ~(KLEE_GNSS_CI_SLP_TX_SW_EN_BIT | KLEE_GNSS_CI_SLP_RX_SW_EN_BIT));
	if (!klee_gnss_poll_eq(c, KLEE_GNSS_CONN_INFRA_PHYS + KLEE_GNSS_CI_CFG_ON_GPS2CONN_SLP_STA,
	    KLEE_GNSS_CI_SLP_RX_RDY_BIT | KLEE_GNSS_CI_SLP_TX_RDY_BIT, 0u,
	    poll_tries, poll_step_us, &val)) {
		c->last_err = KLEE_GNSS_ERR_TIMEDOUT;
		klee_gnss_rollback(c);
		return KLEE_GNSS_ERR_TIMEDOUT;
	}

	/* 7. Poll BGF IP version (0x020A0000), IP config (0), and GPS_TOP_OFF active (2) */
	if (!klee_gnss_poll_eq(c, KLEE_GNSS_BGF_PHYS + KLEE_GNSS_BGF_CFG_IP_VERSION,
	    0xFFFFFFFFu, KLEE_GNSS_BGF_IP_VER_EXPECT, poll_tries, poll_step_us, &val)) {
		c->last_err = KLEE_GNSS_ERR_IO;
		klee_gnss_rollback(c);
		return KLEE_GNSS_ERR_IO;
	}
	if (!klee_gnss_poll_eq(c, KLEE_GNSS_BGF_PHYS + KLEE_GNSS_BGF_CFG_IP_CONFIG,
	    0x000000FFu, 0u, poll_tries, poll_step_us, &val)) {
		c->last_err = KLEE_GNSS_ERR_IO;
		klee_gnss_rollback(c);
		return KLEE_GNSS_ERR_IO;
	}
	if (!klee_gnss_poll_eq(c, KLEE_GNSS_BGF_PHYS + KLEE_GNSS_BGF_CFG_ON_TOP_OFF_PWR_CTL,
	    KLEE_GNSS_BGF_PWR_CS_MASK, KLEE_GNSS_BGF_TOP_OFF_CS_ACTIVE,
	    poll_tries, poll_step_us, &val)) {
		c->last_err = KLEE_GNSS_ERR_TIMEDOUT;
		klee_gnss_rollback(c);
		return KLEE_GNSS_ERR_TIMEDOUT;
	}

	c->state    = KLEE_GNSS_ST_BGF_READY;
	c->last_err = KLEE_GNSS_OK;
	return KLEE_GNSS_OK;
}

/* Bridge hook: accept an NMEA sentence and notify gnss.c-style consumer callback. */
static inline KLEE_GNSS_UNUSED int
klee_gnss_bridge_push_nmea(struct klee_gnss_ctx *c, const char *sentence, size_t len)
{
	int rc;

	if (c == NULL) {
		return KLEE_GNSS_ERR_INVAL;
	}
	rc = klee_gnss_nmea_apply_gga(&c->last_fix, sentence, len);
	if (rc > 0 && c->ops.on_fix != NULL) {
		c->ops.on_fix(c->ops.ctx, &c->last_fix);
	}
	return rc;
}

/* Public kernel API (implemented when MT6899_GNSS_IMPLEMENTATION is defined) */
#ifndef MT6899_GNSS_HOST_TEST
int klee_gnss_init(const struct klee_gnss_ops *optional_ops);
const struct klee_gnss_ctx *klee_gnss_get_ctx(void);
#endif

/* ============================================================================
 * 8. XNU Kernel Implementation (opt-in via MT6899_GNSS_IMPLEMENTATION)
 * ============================================================================ */
#if defined(MT6899_GNSS_IMPLEMENTATION) && !defined(MT6899_GNSS_HOST_TEST)

#include <kern/clock.h>
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>

#include "board.h"
#include "kernel.h"
#include "log.h"

static struct klee_gnss_ctx g_klee_gnss;
static vm_offset_t g_klee_gnss_ci_va;
static vm_offset_t g_klee_gnss_bgf_va;

static bool
klee_gnss_kern_connsys_ready(__unused void *ctx)
{
	return klee_connsys_is_ready();
}

static uint32_t
klee_gnss_kern_rd32(__unused void *ctx, uint64_t phys_addr)
{
	if (g_klee_gnss_ci_va != 0 &&
	    phys_addr >= KLEE_GNSS_CONN_INFRA_PHYS &&
	    phys_addr < KLEE_GNSS_CONN_INFRA_PHYS + KLEE_GNSS_CONN_INFRA_SIZE) {
		return *(volatile uint32_t *)(g_klee_gnss_ci_va + (vm_offset_t)(phys_addr - KLEE_GNSS_CONN_INFRA_PHYS));
	}
	if (g_klee_gnss_bgf_va != 0 &&
	    phys_addr >= KLEE_GNSS_BGF_PHYS &&
	    phys_addr < KLEE_GNSS_BGF_PHYS + KLEE_GNSS_BGF_SIZE) {
		return *(volatile uint32_t *)(g_klee_gnss_bgf_va + (vm_offset_t)(phys_addr - KLEE_GNSS_BGF_PHYS));
	}
	return 0u;
}

static void
klee_gnss_kern_wr32(__unused void *ctx, uint64_t phys_addr, uint32_t val)
{
	if (g_klee_gnss_ci_va != 0 &&
	    phys_addr >= KLEE_GNSS_CONN_INFRA_PHYS &&
	    phys_addr < KLEE_GNSS_CONN_INFRA_PHYS + KLEE_GNSS_CONN_INFRA_SIZE) {
		*(volatile uint32_t *)(g_klee_gnss_ci_va + (vm_offset_t)(phys_addr - KLEE_GNSS_CONN_INFRA_PHYS)) = val;
		return;
	}
	if (g_klee_gnss_bgf_va != 0 &&
	    phys_addr >= KLEE_GNSS_BGF_PHYS &&
	    phys_addr < KLEE_GNSS_BGF_PHYS + KLEE_GNSS_BGF_SIZE) {
		*(volatile uint32_t *)(g_klee_gnss_bgf_va + (vm_offset_t)(phys_addr - KLEE_GNSS_BGF_PHYS)) = val;
	}
}

static void
klee_gnss_kern_delay_us(__unused void *ctx, uint32_t usec)
{
	delay((int)usec);
}

int
klee_gnss_init(const struct klee_gnss_ops *optional_ops)
{
	uint32_t level = 0u;
	int rc;

	if (darwin_board()->soc == NULL || strcmp(darwin_board()->soc, "mt6899") != 0) {
		return 0;
	}
	if (!PE_parse_boot_argn(KLEE_GNSS_BOOT_ARG, &level, sizeof(level)) || level == 0u) {
		return 0;
	}

	memset(&g_klee_gnss, 0, sizeof(g_klee_gnss));
	g_klee_gnss.level = level;
	if (optional_ops != NULL) {
		g_klee_gnss.ops = *optional_ops;
	} else {
		g_klee_gnss.ops.connsys_ready = klee_gnss_kern_connsys_ready;
		g_klee_gnss.ops.rd32          = klee_gnss_kern_rd32;
		g_klee_gnss.ops.wr32          = klee_gnss_kern_wr32;
		g_klee_gnss.ops.delay_us      = klee_gnss_kern_delay_us;
	}

	/* Strict gate: NEVER map or touch GNSS MMIO if CONNSYS is not ready */
	if (!klee_gnss_check_connsys_gate(&g_klee_gnss)) {
		darwin_say("gnss: mt6899: klee_gnss=%u blocked — CONNSYS not initialized\n", level);
		g_klee_gnss.last_err = KLEE_GNSS_ERR_NODEV;
		return KLEE_GNSS_ERR_NODEV;
	}

	if (optional_ops == NULL) {
		g_klee_gnss_ci_va  = ml_io_map((vm_offset_t)KLEE_GNSS_CONN_INFRA_PHYS, (vm_size_t)KLEE_GNSS_CONN_INFRA_SIZE);
		g_klee_gnss_bgf_va = ml_io_map((vm_offset_t)KLEE_GNSS_BGF_PHYS,        (vm_size_t)KLEE_GNSS_BGF_SIZE);
		if (g_klee_gnss_ci_va == 0 || g_klee_gnss_bgf_va == 0) {
			darwin_say("gnss: mt6899: failed to map CONN_INFRA/BGF MMIO\n");
			return KLEE_GNSS_ERR_NOMEM;
		}
	}

	rc = klee_gnss_probe_ro(&g_klee_gnss);
	darwin_say("gnss: mt6899: [1] RO probe rc=%d ci_ver=0x%08x pwrctrl0=0x%08x pwrctrl1=0x%08x "
	    "bgf_ok=%d bgf_ver=0x%08x\n",
	    rc, g_klee_gnss.snap.ci_conn_infra_ver, g_klee_gnss.snap.ci_gps_pwrctrl0,
	    g_klee_gnss.snap.ci_pwrctrl1, g_klee_gnss.snap.bgf_accessible ? 1 : 0,
	    g_klee_gnss.snap.bgf_ip_ver);
	if (rc != KLEE_GNSS_OK || level < 2u) {
		return rc;
	}

	darwin_say("gnss: mt6899: [2] FW load/power gated: connsys_gnss_a reader, EMI ro-gps offset, "
	    "and MTK_SIP_KERNEL_GPS_CONTROL SMC ID remain UNRESOLVED\n");
	return KLEE_GNSS_ERR_NOTSUP;
}

const struct klee_gnss_ctx *
klee_gnss_get_ctx(void)
{
	return &g_klee_gnss;
}

#endif /* MT6899_GNSS_IMPLEMENTATION */

#ifdef __cplusplus
}
#endif

#endif /* _DARWIN_MT6899_GNSS_H */
