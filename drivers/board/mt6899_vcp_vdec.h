/*
 * MediaTek MT6899 (POCO X8 Pro / klee) VCP (rv_v2) & VDEC scaffold header.
 *
 * Boot-arg gating (DISABLED by default — zero MMIO reads/writes unless enabled):
 *   klee_vcp=0   disabled (default)
 *   klee_vcp=1   strictly READ-ONLY status probe on verified klee VCP windows
 *
 * Design rules:
 *   - Every hardware address and register offset cites its exact verified source
 *     (live klee /proc/iomem or official MT6899 vendor vcp/rv_v2 headers).
 *   - Unverified MT6899 hardware details (cfgreg_ap/intc_core1/sec_ctrl/vlp_ao_rsvd7
 *     bases, SMMUv3 stream IDs, BL31 SMC FIDs, SPM/TOPCKGEN/VDE CG offsets, DT
 *     mailbox pin tables) are intentionally NOT guessed here.
 *   - Reusable pure-C state machine logic is derived from hakios-xaga:
 *       * typed ioctl ABI + Annex-B H.264/HEVC validators
 *       * reserved-memory & firmware-header bounds validation
 *       * 128-entry frame FIFO ring accounting with held-slot mask
 *       * EOS/EOF drain state machine
 *       * dirty-VCP quarantine gate (never loops infinitely, refuses unsafe re-entry)
 *       * mailbox/IPI framing bounds & engine prepare/release planner
 *   - Host-testable under -DMT6899_VCP_HOST_TEST with zero XNU dependencies.
 *
 * See refs-xaga/vdec/MT6895-vs-MT6899-VCP-VDEC.md for full diff & unresolved items.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Notice: VCP rv_v2 register offsets and layout constants are derived from official
 * MT6899 MiCode GPL-2.0 Linux sources listed below.
 */
#ifndef _DARWIN_MT6899_VCP_VDEC_H
#define _DARWIN_MT6899_VCP_VDEC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifndef MT6899_VCP_HOST_TEST
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include "board.h"
#include "log.h"
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Verified Live klee (MT6899) Physical Addresses
 *    Source: hakios-klee/docs/device-proc-iomem-full.txt & live ADB facts
 * ============================================================================ */

/* Reserved DRAM (live klee ADB fact: mblock-44-me_vcp_reserved) */
#define KLEE_VCP_RESV_MEM_PA            0xbec00000ULL
#define KLEE_VCP_RESV_MEM_SIZE          0x00800000u     /* 8 MiB */

/* Phase 4 live DT facts (verified from live klee device tree) */
#define KLEE_VCP_DT_PWR_STATUS_PA       0x1c001e94ULL   /* vcp-pwr-status */
#define KLEE_VCP_DT_BUS_PROT_PA         0x1eca5450ULL   /* vcp-bus-prot */
#define KLEE_VCP_DT_BUS_PROT_SIZE       0x40u
#define KLEE_VCP_DT_CFGREG_MMU_PA       0x1e820000ULL   /* vcp-cfgreg-mmu */
#define KLEE_VCP_DT_CFGREG_MMU_SIZE     0x4u
#define KLEE_VCP_DT_SEC_GPR_PA          0x1eca5040ULL   /* vcp-sec-gpr */
#define KLEE_VCP_DT_SEC_GPR_SIZE        0x10u
#define KLEE_VCP_DT_SECURE_DUMP_OFF     0x00600000u     /* vcp-secure-dump-offset */
#define KLEE_VCP_DT_SECURE_DUMP_SIZE    0x00200000u     /* vcp-secure-dump size */
#define KLEE_VCP_DT_TWOHART             1u              /* twohart */
/* vcp-mem-tbl entries present in live DT (exact runtime base offsets resolved from DT). */

/* Exact infra2vcp <-> vcp MMIO alias delta (verified across all shared windows) */
#define KLEE_VCP_ALIAS_DELTA            0x0d600000ULL

/* 11400000.infra2vcp (device-proc-iomem-full.txt:100-111) */
#define KLEE_VCP_INFRA_SRAM_PA          0x11400000ULL
#define KLEE_VCP_SRAM_SIZE              0x00060000u     /* 384 KiB total window */
#define KLEE_VCP_INFRA_CFGREG_PA        0x11624000ULL
#define KLEE_VCP_INFRA_CORE0_PA         0x11630000ULL
#define KLEE_VCP_INFRA_INTC_CORE0_PA    0x11632000ULL
#define KLEE_VCP_INFRA_PWR_CTL_PA       0x11637000ULL
#define KLEE_VCP_INFRA_CORE1_PA         0x11640000ULL
#define KLEE_VCP_INFRA_BUS_DBG_PA       0x11651000ULL
#define KLEE_VCP_INFRA_BUS_TRK_PA       0x11652000ULL
#define KLEE_VCP_INFRA_CFGREG_SEC_PA    0x116a5000ULL   /* 4 B range in iomem */
#define KLEE_VCP_INFRA_SEC_GPR_PA       0x116a5040ULL   /* 16 B range in iomem */
#define KLEE_VCP_INFRA_BUS_PROT_PA      0x116a5450ULL   /* 64 B range in iomem */

/* 1ea00000.vcp (device-proc-iomem-full.txt:456-485) */
#define KLEE_VCP_SRAM_PA                0x1ea00000ULL
#define KLEE_VCP_CFGREG_PA              0x1ec24000ULL
#define KLEE_VCP_CORE0_PA               0x1ec30000ULL
#define KLEE_VCP_INTC_CORE0_PA          0x1ec32000ULL
#define KLEE_VCP_PWR_CTL_PA             0x1ec37000ULL
#define KLEE_VCP_CORE1_PA               0x1ec40000ULL
#define KLEE_VCP_BUS_DBG_PA             0x1ec51000ULL
#define KLEE_VCP_BUS_TRK_PA             0x1ec52000ULL
#define KLEE_VCP_MBOX0_INIT_PA          0x1eca5020ULL
#define KLEE_VCP_MBOX1_INIT_PA          0x1eca5024ULL
#define KLEE_VCP_MBOX2_INIT_PA          0x1eca5028ULL
#define KLEE_VCP_MBOX3_INIT_PA          0x1eca502cULL
#define KLEE_VCP_MBOX4_INIT_PA          0x1eca5030ULL
#define KLEE_VCP_SEC_GPR_PA             0x1eca5040ULL
#define KLEE_VCP_BUS_PROT_PA            0x1eca5450ULL

/* VCP Mailboxes 0..4 (device-proc-iomem-full.txt:471-485) */
#define KLEE_VCP_MBOX0_PA               0x1ecfb000ULL
#define KLEE_VCP_MBOX1_PA               0x1ecfc000ULL
#define KLEE_VCP_MBOX2_PA               0x1ecfd000ULL
#define KLEE_VCP_MBOX3_PA               0x1ecfe000ULL
#define KLEE_VCP_MBOX4_PA               0x1ecff000ULL
#define KLEE_VCP_MBOX_DATA_SIZE         0x100u
#define KLEE_VCP_MBOX_SET_OFF           0x100u
#define KLEE_VCP_MBOX_CLR_OFF           0x10cu

/* 16000000.vdec (device-proc-iomem-full.txt:217-230) */
#define KLEE_VDEC_BASE_PA               0x16000000ULL
#define KLEE_VDEC_RACING_CTRL_PA        0x16004000ULL
#define KLEE_VDEC_SMI_LARB5_PA          0x1600d000ULL
#define KLEE_VDEC_SOC_GCON_PA           0x1600f000ULL
#define KLEE_VDEC_LAT_MISC_PA           0x16010000ULL
#define KLEE_VDEC_LAT_VLD_PA            0x16011000ULL   /* size 0x400 */
#define KLEE_VDEC_LAT_AVC_VLD_PA        0x16012000ULL
#define KLEE_VDEC_VLD_PA                0x16020000ULL
#define KLEE_VDEC_MC_PA                 0x16021000ULL
#define KLEE_VDEC_AVC_VLD_PA            0x16022000ULL
#define KLEE_VDEC_MV_PA                 0x16023000ULL
#define KLEE_VDEC_MISC_PA               0x16025000ULL   /* size 0x4000 */
#define KLEE_VDEC_MISC_SIZE             0x00004000u
#define KLEE_VDEC_SMI_LARB4_PA          0x1602e000ULL
#define KLEE_VDEC_SYS_PA                0x1602f000ULL

/* MM/MDP IOMMU (SMMUv3) bases from klee iomem (lines 451-452); IDs unresolved */
#define KLEE_MM_IOMMU0_PA               0x1e816000ULL
#define KLEE_MM_IOMMU1_PA               0x1e81b000ULL

/* ============================================================================
 * 2. Official MT6899 Vendor rv_v2 Register Offsets
 *    Source: refs-micode/MTK_kernel_device_modules/drivers/misc/mediatek/vcp/rv_v2/vcp_reg.h
 * ============================================================================ */

/* cfgreg_ap relative offsets (vcp_reg.h:9-54; physical base unresolved in /proc/iomem) */
#define VCP_RV2_AP_GIPC_IN_SET          0x0028u         /* vcp_reg.h:9 */
#define VCP_RV2_AP_GIPC_IN_CLR          0x002cu         /* vcp_reg.h:10 */
#define   VCP_RV2_GIPC_VCP_H1_HALT      (1u << 4)       /* vcp_reg.h:16 */
#define   VCP_RV2_GIPC_VCP_H1_SWI       (1u << 5)       /* vcp_reg.h:18 */
#define   VCP_RV2_GIPC_VCP_H1_SHUT      (1u << 6)       /* vcp_reg.h:20 */
#define   VCP_RV2_GIPC_VCP_H1_DUMP      (1u << 7)       /* vcp_reg.h:22 */
#define   VCP_RV2_GIPC_MMUP_HALT        (1u << 8)       /* vcp_reg.h:24 */
#define   VCP_RV2_GIPC_MMUP_SWI         (1u << 9)       /* vcp_reg.h:26 */
#define   VCP_RV2_GIPC_MMUP_SHUT        (1u << 10)      /* vcp_reg.h:28 */
#define   VCP_RV2_GIPC_MMUP_DUMP        (1u << 11)      /* vcp_reg.h:30 */
#define   VCP_RV2_GIPC_VCP_H0_HALT      (1u << 12)      /* vcp_reg.h:32 */
#define   VCP_RV2_GIPC_VCP_H0_SWI       (1u << 13)      /* vcp_reg.h:34 */
#define   VCP_RV2_GIPC_VCP_H0_SHUT      (1u << 14)      /* vcp_reg.h:36 */
#define   VCP_RV2_GIPC_VCP_H0_DUMP      (1u << 15)      /* vcp_reg.h:38 */
#define   VCP_RV2_GIPC4_SETCLR_3        (1u << 19)      /* vcp_reg.h:42 */
#define VCP_RV2_AP_SEMAPHORE            0x0040u         /* vcp_reg.h:43 */
#define VCP_RV2_AP_CORE0_WDT_IRQ        0x0050u         /* vcp_reg.h:44 */
#define VCP_RV2_AP_CORE1_WDT_IRQ        0x0054u         /* vcp_reg.h:45 */
#define   VCP_RV2_B_WDT_IRQ             (1u << 0)       /* vcp_reg.h:46 */
#define VCP_RV2_AP_GPR0                 0x0060u         /* vcp_reg.h:47 */
#define VCP_RV2_AP_GPR1                 0x0064u         /* vcp_reg.h:48 */
#define VCP_RV2_AP_GPR2                 0x0068u         /* vcp_reg.h:49 */
#define VCP_RV2_AP_GPR3                 0x006cu         /* vcp_reg.h:52 */
#define   VCP_RV2_B_CORE_SUSPEND        (1u << 0)       /* vcp_reg.h:50,53 */
#define   VCP_RV2_B_CORE_RESUME         (1u << 1)       /* vcp_reg.h:51,54 */

/* cfgreg relative offsets (vcp_reg.h:56-64) */
#define VCP_RV2_SYS_CTRL                0x0000u         /* vcp_reg.h:56 */
#define VCP_RV2_SLP_PROT_EN             0x0008u         /* vcp_reg.h:57 */
#define VCP_RV2_TO_INFRA_TX             0x0108u         /* vcp_reg.h:58 */
#define VCP_RV2_GPR_DEBUG_HINT          0x0140u         /* vcp_reg.h:59 */
#define   VCP_RV2_B_SERR                (1u << 0)       /* vcp_reg.h:60 */
#define VCP_RV2_BUS_DEBUG_OUT           0x0150u         /* vcp_reg.h:61 */
#define VCP_RV2_DDREN_NEW_CTRL          0x01b0u         /* vcp_reg.h:62 */
#define VCP_RV2_DDREN_NEW_CTRL2         0x01b8u         /* vcp_reg.h:63 */
#define VCP_RV2_APSRC_CTRL2             0x01bcu         /* vcp_reg.h:64 */

/* cfg_core0 / cfg_core1 relative offsets (vcp_reg.h:66-171) */
#define VCP_RV2_CORE_SW_RSTN_CLR        0x0000u         /* vcp_reg.h:66,82 */
#define VCP_RV2_CORE_SW_RSTN_SET        0x0004u         /* vcp_reg.h:67,83 */
#define VCP_RV2_CORE_DBG_CTRL           0x0010u         /* vcp_reg.h:68,84 */
#define VCP_RV2_CORE_CLK_SYS_REQ        0x0020u         /* vcp_reg.h:74,85 */
#define VCP_RV2_CORE_BUS_REQ            0x0024u         /* vcp_reg.h:75,86 */
#define VCP_RV2_CORE_APSRC_REQ          0x0028u         /* vcp_reg.h:76,87 */
#define VCP_RV2_CORE_DDREN_REQ          0x002cu         /* vcp_reg.h:77,88 */
#define VCP_RV2_CORE_WDT_CFG            0x0034u         /* vcp_reg.h:78,89 */
#define   VCP_RV2_V_INSTANT_WDT         0x80000000u     /* vcp_reg.h:79 */
#define VCP_RV2_CORE_GEN_REG0           0x0040u         /* vcp_reg.h:143,157 */
#define VCP_RV2_CORE_DRAM_RESV_ADDR     0x0044u         /* vcp_reg.h:145,159 */
#define VCP_RV2_CORE_DRAM_RESV_SIZE     0x0048u         /* vcp_reg.h:147,161 */
#define VCP_RV2_CORE_DRAM_RESV_LOGGER   0x004cu         /* vcp_reg.h:149,163 */
#define VCP_RV2_CORE_GEN_REG4           0x0050u         /* vcp_reg.h:150,164 */
#define VCP_RV2_CORE_H0_REBOOT_GPR      0x0054u         /* vcp_reg.h:152,166 */
#define   VCP_RV2_CORE_RDY_TO_REBOOT    0x34u           /* vcp_reg.h:153 */
#define   VCP_RV2_CORE_REBOOT_OK        0x01u           /* vcp_reg.h:154 */
#define VCP_RV2_CORE_H1_REBOOT_GPR      0x0058u         /* vcp_reg.h:155,168 */
#define VCP_RV2_CORE_GEN_REG7           0x005cu         /* vcp_reg.h:156,169 */
#define VCP_RV2_CORE_STATUS             0x0070u         /* vcp_reg.h:91,110 */
#define   VCP_RV2_B_CORE_GATED          (1u << 0)       /* vcp_reg.h:92 */
#define   VCP_RV2_B_HART0_HALT          (1u << 1)       /* vcp_reg.h:93 */
#define   VCP_RV2_B_HART1_HALT          (1u << 2)       /* vcp_reg.h:94 */
#define   VCP_RV2_B_CORE_AXIS_BUSY      (1u << 4)       /* vcp_reg.h:95 */
#define   VCP_RV2_CORE_HALT_MASK_1H     (VCP_RV2_B_CORE_GATED | VCP_RV2_B_HART0_HALT)
#define   VCP_RV2_CORE_HALT_MASK_2H     (VCP_RV2_B_CORE_GATED | VCP_RV2_B_HART0_HALT | VCP_RV2_B_HART1_HALT)
#define VCP_RV2_CORE_MON_PC             0x0080u         /* vcp_reg.h:96,111 */
#define VCP_RV2_CORE_MON_LR             0x0084u         /* vcp_reg.h:97,112 */
#define VCP_RV2_CORE_MON_SP             0x0088u         /* vcp_reg.h:98,113 */
#define VCP_RV2_CORE_TBUF_WPTR          0x008cu         /* vcp_reg.h:99,114 */
#define VCP_RV2_CORE_MON_PC_LATCH       0x00d0u         /* vcp_reg.h:100,115 */
#define VCP_RV2_CORE_MON_LR_LATCH       0x00d4u         /* vcp_reg.h:101,116 */
#define VCP_RV2_CORE_MON_SP_LATCH       0x00d8u         /* vcp_reg.h:102,117 */
#define VCP_RV2_CORE_T1_MON_PC          0x0160u         /* vcp_reg.h:103,118 */
#define VCP_RV2_CORE_T1_MON_LR          0x0164u         /* vcp_reg.h:104,119 */
#define VCP_RV2_CORE_T1_MON_SP          0x0168u         /* vcp_reg.h:105,120 */
#define VCP_RV2_CORE_T1_MON_PC_LATCH    0x0170u         /* vcp_reg.h:106,121 */
#define VCP_RV2_CORE_T1_MON_LR_LATCH    0x0174u         /* vcp_reg.h:107,122 */
#define VCP_RV2_CORE_T1_MON_SP_LATCH    0x0178u         /* vcp_reg.h:108,123 */

/* cfg_intc_core0 / cfg_intc_core1 relative offsets (vcp_reg.h:174-200) */
#define VCP_RV2_INTC_IRQ_STA0           0x0000u         /* vcp_reg.h:174,187 */
#define VCP_RV2_INTC_IRQ_STA1           0x0004u         /* vcp_reg.h:175,188 */
#define VCP_RV2_INTC_IRQ_STA2           0x0008u         /* vcp_reg.h:176,189 */
#define VCP_RV2_INTC_IRQ_STA3           0x000cu         /* vcp_reg.h:177,190 */
#define VCP_RV2_INTC_IRQ_EN0            0x0020u         /* vcp_reg.h:178,191 */
#define VCP_RV2_INTC_IRQ_EN1            0x0024u         /* vcp_reg.h:179,192 */
#define VCP_RV2_INTC_IRQ_EN2            0x0028u         /* vcp_reg.h:180,193 */
#define VCP_RV2_INTC_IRQ_EN3            0x002cu         /* vcp_reg.h:181,194 */
#define VCP_RV2_INTC_IRQ_SLP0           0x0040u         /* vcp_reg.h:182,195 */
#define VCP_RV2_INTC_IRQ_SLP1           0x0044u         /* vcp_reg.h:183,196 */
#define VCP_RV2_INTC_IRQ_SLP2           0x0048u         /* vcp_reg.h:184,197 */
#define VCP_RV2_INTC_IRQ_SLP3           0x004cu         /* vcp_reg.h:185,198 */

/* pwr_ctl relative offsets (vcp_reg.h:203-204) */
#define VCP_RV2_PWR_SLP_EN              0x0000u         /* vcp_reg.h:203 */
#define VCP_RV2_PWR_STATUS              0x0068u         /* vcp_reg.h:204 */

/* bus_debug & bus_tracker relative offsets (vcp_reg.h:207-215) */
#define VCP_RV2_BUS_DBG_CON             0x0000u         /* vcp_reg.h:207 */
#define VCP_RV2_BUS_DBG_RESULT0         0x0408u         /* vcp_reg.h:208 */
#define VCP_RV2_BUS_TRK_CON             0x0000u         /* vcp_reg.h:211 */
#define VCP_RV2_BUS_TRK_AR_L            0x0400u         /* vcp_reg.h:212 */
#define VCP_RV2_BUS_TRK_AR_H            0x0600u         /* vcp_reg.h:213 */
#define VCP_RV2_BUS_TRK_AW_L            0x0a00u         /* vcp_reg.h:214 */
#define VCP_RV2_BUS_TRK_AW_H            0x0c00u         /* vcp_reg.h:215 */

/* cfg_sec relative offsets (vcp_reg.h:225-253) */
#define VCP_RV2_SEC_GPR0                0x0000u         /* vcp_reg.h:225 */
#define VCP_RV2_SEC_GPR1                0x0004u         /* vcp_reg.h:226 */
#define VCP_RV2_SEC_GPR2                0x0008u         /* vcp_reg.h:227 */
#define   VCP_RV2_MMUP_AP_SUSPEND       (1u << 0)       /* vcp_reg.h:228 */
#define   VCP_RV2_MMUP_WARM_BOOT        (1u << 1)       /* vcp_reg.h:229 */
#define VCP_RV2_SEC_GPR3                0x000cu         /* vcp_reg.h:230 */
#define   VCP_RV2_VCP_AP_SUSPEND        (1u << 0)       /* vcp_reg.h:231 */
#define   VCP_RV2_VCP_WARM_BOOT         (1u << 1)       /* vcp_reg.h:232 */

/* Shared VCP DRAM buffer lengths (vcp_helper.h:22-24) */
#define VCP_RV2_DRAM_VDEC_VSI_LEN       (480u * 1024u)  /* 0x78000 */
#define VCP_RV2_DRAM_VENC_VSI_LEN       (32u * 1024u)   /* 0x08000 */
#define VCP_RV2_DRAM_LOG_BUF_LEN        (1024u * 1024u) /* 0x100000 */

/* Shared IPI pin constants (vcp/include/vcp.h:11-96) */
#define VCP_RV2_MBOX_TOTAL              5u
#define VCP_RV2_PIN_OUT_SIZE_VDEC       18u
#define VCP_RV2_PIN_IN_SIZE_VDEC        18u
#define VCP_RV2_IPI_OUT_VDEC_1          0u
#define VCP_RV2_IPI_IN_VDEC_1           1u
#define VCP_RV2_IPI_OUT_C_SLEEP_0       2u
#define VCP_RV2_IPI_IN_VCP_READY_0      5u
#define VCP_RV2_IPI_IN_VCP_READY_1      26u
#define VCP_RV2_IPI_OUT_MMDVFS_MMUP     33u
#define VCP_RV2_IPI_IN_MMDVFS_MMUP      34u
#define VCP_RV2_IPI_OUT_VDISP           35u

/* ============================================================================
 * 3. Reusable hakios-xaga ABI, Error Codes & Wire Protocol Constants
 * ============================================================================ */

#define MT6899_VCP_PAGE_4K              4096u
#define MT6899_VCP_STREAM_ABI_VER       1u
#define MT6899_VCP_CODEC_H264           0u
#define MT6899_VCP_CODEC_HEVC           1u
#define MT6899_VCP_MAX_AU_BYTES         65536u
#define MT6899_VCP_MBOX_MAX_WORDS       18u             /* 72 B = 8 B hdr + <=64 B payload */
#define MT6899_VCP_VDEC_WIRE_HDR_BYTES  8u
#define MT6899_VCP_VDEC_LOGICAL_ID      1u
#define MT6899_VCP_FB_FIFO_CAP          128u            /* power of 2 */
#define MT6899_VCP_MAX_FB_SLOTS         12u             /* matches xaga VCP_IDR_FB_COUNT */
#define MT6899_VCP_QUIESCE_MAX_POLLS    64u             /* bounded poll cap (no infinite loop) */

#define MT6899_VCP_MSG_CORE_PREPARE     0xc001u
#define MT6899_VCP_MSG_CORE_RELEASE     0xc002u
#define MT6899_VCP_MSG_LAT_PREPARE      0xc003u
#define MT6899_VCP_MSG_LAT_RELEASE      0xc004u

#define MT6899_VCP_ENGINE_CORE          (1u << 0)
#define MT6899_VCP_ENGINE_LAT           (1u << 1)

enum mt6899_vcp_err {
	MT6899_VCP_OK = 0,
	MT6899_VCP_ERR_BAD_ARG = -1,
	MT6899_VCP_ERR_ALIGN = -2,
	MT6899_VCP_ERR_RANGE = -3,
	MT6899_VCP_ERR_OVERFLOW = -4,
	MT6899_VCP_ERR_NOMEM = -5,
	MT6899_VCP_ERR_NOT_READY = -6,
	MT6899_VCP_ERR_BUS_FAULT = -7,
	MT6899_VCP_ERR_BAD_PAYLOAD = -11,
	MT6899_VCP_ERR_STALE_MBOX = -12,
	MT6899_VCP_ERR_HALT_TIMEOUT = -13,
	MT6899_VCP_ERR_QUARANTINED = -14,
	MT6899_VCP_ERR_UNEXPECTED_CB = -15,
	MT6899_VCP_ERR_BUSY = -16,
	MT6899_VCP_ERR_EMPTY = -17,
};

enum mt6899_vcp_hw_state {
	MT6899_VCP_ST_OFF = 0,
	MT6899_VCP_ST_PROBE_RO,
	MT6899_VCP_ST_READY,
	MT6899_VCP_ST_DRAINING,
	MT6899_VCP_ST_DRAINED,
	MT6899_VCP_ST_STOP_REQUESTED,
	MT6899_VCP_ST_QUIESCED,
	MT6899_VCP_ST_COLD_RESET_ONLY,
	MT6899_VCP_ST_QUARANTINED,
};

enum mt6899_vcp_stream_state {
	MT6899_VCP_STREAM_CLOSED = 0,
	MT6899_VCP_STREAM_READY = 1,
	MT6899_VCP_STREAM_DRAINING = 2,
	MT6899_VCP_STREAM_DRAINED = 3,
	MT6899_VCP_STREAM_ERROR = 4,
};

struct mt6899_vcp_stream_open_req {
	uint32_t abi_version;
	uint32_t codec;         /* MT6899_VCP_CODEC_* */
	uint32_t width;
	uint32_t height;
	uint32_t bitdepth;      /* 8 or 10 */
	uint32_t flags;         /* must be 0 */
	uint32_t session_id;    /* out: 1 on success */
	uint32_t state;         /* out: MT6899_VCP_STREAM_* */
	int32_t  status;        /* out: MT6899_VCP_OK or negative */
	uint32_t reserved;      /* must be 0 */
};

struct mt6899_vcp_stream_drain_req {
	uint32_t abi_version;
	uint32_t session_id;
	uint32_t flags;         /* must be 0 */
	int32_t  status;        /* out */
	uint32_t deadline_ms;   /* in: 0 -> default 2000 */
	uint32_t reserved;      /* must be 0 */
};

struct mt6899_vcp_fw_hdr {
	uint32_t magic;         /* caller-specified expected magic */
	uint32_t version;       /* must be 1 */
	uint32_t payload_bytes; /* bytes following header */
	uint32_t flags;         /* reserved, must be 0 */
};

struct mt6899_vcp_fb_fifo {
	uint32_t slots[MT6899_VCP_FB_FIFO_CAP];
	uint32_t head;
	uint32_t tail;
	uint32_t count;
	uint32_t held_mask;
};

struct mt6899_vcp_engine_plan {
	uint32_t engine_bit;
	uint32_t next_held;
	uint32_t reply_id;
	bool prepare;
};

struct mt6899_vcp_ro_ops {
	void *ctx;
	uint32_t (*mmio_rd)(void *ctx, uint64_t phys);
	void (*udelay)(void *ctx, uint32_t us);
};

struct mt6899_vcp_probe_res {
	bool ok;
	bool use_infra_alias;
	bool bus_fault_all_ff;
	bool core0_halted;
	bool core0_axis_busy;
	bool core1_halted;
	bool core1_axis_busy;
	bool rx_valid;
	int rc;
	uint32_t core0_status;
	uint32_t core0_rstn_clr;
	uint32_t core0_rstn_set;
	uint32_t core0_resv_addr;
	uint32_t core0_resv_size;
	uint32_t core0_resv_log;
	uint32_t core0_h0_reboot;
	uint32_t core0_h1_reboot;
	uint32_t core0_mon_pc;
	uint32_t core1_status;
	uint32_t core1_rstn_clr;
	uint32_t core1_rstn_set;
	uint32_t core1_resv_addr;
	uint32_t core1_resv_size;
	uint32_t core1_resv_log;
	uint32_t core1_h0_reboot;
	uint32_t core1_h1_reboot;
	uint32_t core1_mon_pc;
	uint32_t pwr_status;
	uint32_t intc0_sta[4];
};

struct mt6899_vcp_ctx {
	enum mt6899_vcp_hw_state hw_state;
	enum mt6899_vcp_stream_state stream_state;
	bool session_open;
	bool cold_reset_only;
	bool hw_dirty;
	bool el2_pending;
	bool release_pending;
	bool rx_stale;
	bool twohart_core0;
	bool twohart_core1;
	uint32_t dma_pending;
	uint32_t engine_held;
	uint32_t served_this_au;
	uint32_t drain_mode;
	uint32_t quiesce_polls;
	int last_error;
	struct mt6899_vcp_fb_fifo fifo;
};

/* ============================================================================
 * 4. Compile-time Sanity Checks
 * ============================================================================ */

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(KLEE_VCP_SRAM_PA - KLEE_VCP_INFRA_SRAM_PA == KLEE_VCP_ALIAS_DELTA, "SRAM alias");
_Static_assert(KLEE_VCP_CFGREG_PA - KLEE_VCP_INFRA_CFGREG_PA == KLEE_VCP_ALIAS_DELTA, "cfgreg alias");
_Static_assert(KLEE_VCP_CORE0_PA - KLEE_VCP_INFRA_CORE0_PA == KLEE_VCP_ALIAS_DELTA, "core0 alias");
_Static_assert(KLEE_VCP_INTC_CORE0_PA - KLEE_VCP_INFRA_INTC_CORE0_PA == KLEE_VCP_ALIAS_DELTA, "intc0 alias");
_Static_assert(KLEE_VCP_PWR_CTL_PA - KLEE_VCP_INFRA_PWR_CTL_PA == KLEE_VCP_ALIAS_DELTA, "pwr_ctl alias");
_Static_assert(KLEE_VCP_CORE1_PA - KLEE_VCP_INFRA_CORE1_PA == KLEE_VCP_ALIAS_DELTA, "core1 alias");
_Static_assert(KLEE_VCP_BUS_DBG_PA - KLEE_VCP_INFRA_BUS_DBG_PA == KLEE_VCP_ALIAS_DELTA, "bus_dbg alias");
_Static_assert(KLEE_VCP_BUS_TRK_PA - KLEE_VCP_INFRA_BUS_TRK_PA == KLEE_VCP_ALIAS_DELTA, "bus_trk alias");
_Static_assert(KLEE_VCP_SEC_GPR_PA - KLEE_VCP_INFRA_SEC_GPR_PA == KLEE_VCP_ALIAS_DELTA, "sec_gpr alias");
_Static_assert(KLEE_VCP_BUS_PROT_PA - KLEE_VCP_INFRA_BUS_PROT_PA == KLEE_VCP_ALIAS_DELTA, "bus_prot alias");
_Static_assert((MT6899_VCP_FB_FIFO_CAP & (MT6899_VCP_FB_FIFO_CAP - 1u)) == 0u, "FIFO cap power of 2");
_Static_assert(sizeof(struct mt6899_vcp_stream_open_req) == 40u, "open ABI size");
_Static_assert(sizeof(struct mt6899_vcp_stream_drain_req) == 24u, "drain ABI size");
_Static_assert(sizeof(struct mt6899_vcp_fw_hdr) == 16u, "fw hdr size");
#endif

/* ============================================================================
 * 5. Pure-C Helpers: IOVA Pack, Bounds/Header Validation, Annex-B
 * ============================================================================ */

static inline int
mt6899_vcp_pack_iova(uint64_t iova, uint32_t *out_word)
{
	if (out_word == NULL) {
		return MT6899_VCP_ERR_BAD_ARG;
	}
	if ((iova & 0xfull) != 0ull) {
		return MT6899_VCP_ERR_ALIGN;
	}
	if (iova >= (1ull << 36)) {
		return MT6899_VCP_ERR_RANGE;
	}
	*out_word = (uint32_t)iova | (uint32_t)((iova >> 32) & 0xfull);
	return MT6899_VCP_OK;
}

static inline uint64_t
mt6899_vcp_unpack_iova(uint32_t word)
{
	return ((uint64_t)(word & 0xfffffff0u)) | (((uint64_t)(word & 0xfu)) << 32);
}

static inline uint64_t
mt6899_vcp_u64_le(uint32_t lo, uint32_t hi)
{
	return ((uint64_t)hi << 32) | (uint64_t)lo;
}

static inline int
mt6899_vcp_validate_resv_range(uint64_t base, uint64_t size,
    uint64_t resv_base, uint64_t resv_size, uint64_t align)
{
	if (size == 0ull || resv_size == 0ull || align == 0ull) {
		return MT6899_VCP_ERR_BAD_ARG;
	}
	if ((align & (align - 1ull)) != 0ull) {
		return MT6899_VCP_ERR_BAD_ARG;
	}
	if ((base & (align - 1ull)) != 0ull || (size & (align - 1ull)) != 0ull) {
		return MT6899_VCP_ERR_ALIGN;
	}
	if (base > UINT64_MAX - size || resv_base > UINT64_MAX - resv_size) {
		return MT6899_VCP_ERR_OVERFLOW;
	}
	if (base < resv_base || (base + size) > (resv_base + resv_size)) {
		return MT6899_VCP_ERR_RANGE;
	}
	return MT6899_VCP_OK;
}

static inline int
mt6899_vcp_validate_fw_buf(const uint8_t *buf, uint64_t total_len,
    uint32_t expected_magic, uint64_t target_pa,
    uint64_t resv_base, uint64_t resv_size)
{
	if (buf == NULL || total_len < sizeof(struct mt6899_vcp_fw_hdr)) {
		return MT6899_VCP_ERR_BAD_ARG;
	}
	if (resv_size == 0ull || total_len > resv_size ||
	    total_len > UINT64_MAX - (MT6899_VCP_PAGE_4K - 1ull)) {
		return MT6899_VCP_ERR_RANGE;
	}
	int rc = mt6899_vcp_validate_resv_range(target_pa,
	    (total_len + (MT6899_VCP_PAGE_4K - 1ull)) & ~(uint64_t)(MT6899_VCP_PAGE_4K - 1ull),
	    resv_base, resv_size, MT6899_VCP_PAGE_4K);
	if (rc != MT6899_VCP_OK) {
		return rc;
	}
	struct mt6899_vcp_fw_hdr hdr;
	memcpy(&hdr, buf, sizeof(hdr));
	if (hdr.magic != expected_magic || hdr.version != 1u || hdr.flags != 0u) {
		return MT6899_VCP_ERR_BAD_PAYLOAD;
	}
	if (hdr.payload_bytes == 0u ||
	    (uint64_t)hdr.payload_bytes != total_len - sizeof(hdr)) {
		return MT6899_VCP_ERR_BAD_PAYLOAD;
	}
	return MT6899_VCP_OK;
}

static inline int
mt6899_vcp_validate_open_req(const struct mt6899_vcp_stream_open_req *req)
{
	if (req == NULL) {
		return MT6899_VCP_ERR_BAD_ARG;
	}
	if (req->abi_version != MT6899_VCP_STREAM_ABI_VER ||
	    req->flags != 0u || req->reserved != 0u) {
		return MT6899_VCP_ERR_BAD_ARG;
	}
	if (req->codec != MT6899_VCP_CODEC_H264 &&
	    req->codec != MT6899_VCP_CODEC_HEVC) {
		return MT6899_VCP_ERR_BAD_ARG;
	}
	if (req->bitdepth != 8u && req->bitdepth != 10u) {
		return MT6899_VCP_ERR_BAD_ARG;
	}
	if (req->width == 0u || req->height == 0u ||
	    req->width > 4096u || req->height > 4096u) {
		return MT6899_VCP_ERR_RANGE;
	}
	return MT6899_VCP_OK;
}

static inline void
mt6899_vcp_annexb_skip_nal(const uint8_t *buf, uint32_t len, uint32_t *off, uint32_t sc)
{
	uint32_t p = *off + sc;
	while (p < len) {
		if (p + 2u < len && buf[p] == 0u && buf[p + 1u] == 0u) {
			if (buf[p + 2u] == 1u) {
				break;
			}
			if (buf[p + 2u] == 0u && p + 3u < len && buf[p + 3u] == 1u) {
				break;
			}
			if (buf[p + 2u] == 3u) {
				p += 3u;
				continue;
			}
		}
		p++;
	}
	*off = p;
}

static inline int
mt6899_vcp_validate_h264_ext(const uint8_t *buf, uint32_t len)
{
	if (buf == NULL || len < 12u || len > MT6899_VCP_MAX_AU_BYTES) {
		return 0;
	}
	uint32_t off = 0u;
	int have_sps = 0, have_pps = 0, have_idr = 0;
	while (off < len) {
		uint32_t sc = 0u;
		if (off + 4u <= len && buf[off] == 0u && buf[off + 1u] == 0u &&
		    buf[off + 2u] == 0u && buf[off + 3u] == 1u) {
			sc = 4u;
		} else if (off + 3u <= len && buf[off] == 0u && buf[off + 1u] == 0u &&
		    buf[off + 2u] == 1u) {
			sc = 3u;
		} else {
			return 0;
		}
		if (off + sc >= len) {
			return 0;
		}
		uint8_t hdr = buf[off + sc];
		if ((hdr & 0x80u) != 0u) {
			return 0;
		}
		uint8_t nt = hdr & 0x1fu;
		if (nt == 7u) {
			if (have_sps || have_pps || have_idr) return 0;
			have_sps = 1;
		} else if (nt == 8u) {
			if (!have_sps || have_pps || have_idr) return 0;
			have_pps = 1;
		} else if (nt == 6u || nt == 9u) {
			if (!have_pps) return 0;
		} else if (nt == 5u) {
			if (!have_pps) return 0;
			have_idr = 1;
		} else if (nt == 1u) {
			if (!have_idr) return 0;
		} else {
			return 0;
		}
		mt6899_vcp_annexb_skip_nal(buf, len, &off, sc);
	}
	return (have_sps && have_pps && have_idr) ? 1 : 0;
}

static inline int
mt6899_vcp_validate_hevc_ext(const uint8_t *buf, uint32_t len)
{
	if (buf == NULL || len < 12u || len > MT6899_VCP_MAX_AU_BYTES) {
		return 0;
	}
	uint32_t off = 0u;
	int have_vps = 0, have_sps = 0, have_pps = 0, have_irap = 0;
	while (off < len) {
		uint32_t sc = 0u;
		if (off + 4u <= len && buf[off] == 0u && buf[off + 1u] == 0u &&
		    buf[off + 2u] == 0u && buf[off + 3u] == 1u) {
			sc = 4u;
		} else if (off + 3u <= len && buf[off] == 0u && buf[off + 1u] == 0u &&
		    buf[off + 2u] == 1u) {
			sc = 3u;
		} else {
			return 0;
		}
		if (off + sc + 2u > len) {
			return 0;
		}
		uint8_t b0 = buf[off + sc];
		if ((b0 & 0x80u) != 0u) {
			return 0;
		}
		uint8_t nt = (uint8_t)((b0 >> 1) & 0x3fu);
		if (nt == 32u) {
			if (have_vps || have_sps || have_pps || have_irap) return 0;
			have_vps = 1;
		} else if (nt == 33u) {
			if (!have_vps || have_sps || have_pps || have_irap) return 0;
			have_sps = 1;
		} else if (nt == 34u) {
			if (!have_sps || have_pps || have_irap) return 0;
			have_pps = 1;
		} else if (nt == 35u || nt == 39u) {
			if (!have_pps || have_irap) return 0;
		} else if (nt >= 16u && nt <= 23u) {
			if (!have_pps) return 0;
			have_irap = 1;
		} else if (nt <= 31u || nt == 40u) {
			if (!have_irap) return 0;
		} else {
			return 0;
		}
		mt6899_vcp_annexb_skip_nal(buf, len, &off, sc);
	}
	return (have_vps && have_sps && have_pps && have_irap) ? 1 : 0;
}

/* ============================================================================
 * 6. Frame FIFO Ring Accounting (reused from hakios.mt6895_vcp.c:99-111)
 * ============================================================================ */

static inline void
mt6899_vcp_fifo_reset(struct mt6899_vcp_fb_fifo *f)
{
	if (f == NULL) {
		return;
	}
	f->head = 0u;
	f->tail = 0u;
	f->count = 0u;
	f->held_mask = 0u;
}

static inline void
mt6899_vcp_fifo_recompute_mask(struct mt6899_vcp_fb_fifo *f)
{
	uint32_t m = 0u;
	if (f == NULL) {
		return;
	}
	for (uint32_t i = 0u; i < f->count; i++) {
		uint32_t slot = f->slots[(f->head + i) & (MT6899_VCP_FB_FIFO_CAP - 1u)];
		if (slot < 32u) {
			m |= (1u << slot);
		}
	}
	f->held_mask = m;
}

static inline int
mt6899_vcp_fifo_push(struct mt6899_vcp_fb_fifo *f, uint32_t slot)
{
	if (f == NULL) {
		return MT6899_VCP_ERR_BAD_ARG;
	}
	if (slot >= MT6899_VCP_MAX_FB_SLOTS) {
		return MT6899_VCP_ERR_RANGE;
	}
	if (f->count >= MT6899_VCP_FB_FIFO_CAP) {
		return MT6899_VCP_ERR_OVERFLOW;
	}
	f->slots[f->tail] = slot;
	f->tail = (f->tail + 1u) & (MT6899_VCP_FB_FIFO_CAP - 1u);
	f->count++;
	f->held_mask |= (1u << slot);
	return MT6899_VCP_OK;
}

static inline int
mt6899_vcp_fifo_pop(struct mt6899_vcp_fb_fifo *f, uint32_t *out_slot)
{
	if (f == NULL || out_slot == NULL) {
		return MT6899_VCP_ERR_BAD_ARG;
	}
	if (f->count == 0u) {
		return MT6899_VCP_ERR_EMPTY;
	}
	*out_slot = f->slots[f->head];
	f->head = (f->head + 1u) & (MT6899_VCP_FB_FIFO_CAP - 1u);
	f->count--;
	mt6899_vcp_fifo_recompute_mask(f);
	return MT6899_VCP_OK;
}

/* ============================================================================
 * 7. Mailbox / IPI Framing Bounds & Engine Planner
 *    Derived from hakios.mt6895_vcp_core.c:3034-3070
 * ============================================================================ */

static inline int
mt6899_vcp_validate_mbox_frame(const uint32_t *words, uint32_t word_count,
    uint32_t expected_logical_id, uint32_t expected_payload_bytes)
{
	if (words == NULL || word_count < 2u || word_count > MT6899_VCP_MBOX_MAX_WORDS) {
		return MT6899_VCP_ERR_BAD_ARG;
	}
	if (words[0] != expected_logical_id) {
		return MT6899_VCP_ERR_BAD_PAYLOAD;
	}
	uint32_t max_payload = (word_count * 4u) - MT6899_VCP_VDEC_WIRE_HDR_BYTES;
	if (words[1] > max_payload) {
		return MT6899_VCP_ERR_OVERFLOW;
	}
	if (expected_payload_bytes != 0u && words[1] != expected_payload_bytes) {
		return MT6899_VCP_ERR_BAD_PAYLOAD;
	}
	return MT6899_VCP_OK;
}

static inline int
mt6899_vcp_engine_plan_rx(const uint32_t *rx, uint32_t words, uint64_t cookie,
    uint32_t held, struct mt6899_vcp_engine_plan *plan)
{
	if (plan == NULL) {
		return MT6899_VCP_ERR_BAD_ARG;
	}
	memset(plan, 0, sizeof(*plan));
	if (rx == NULL || cookie == 0ull ||
	    (held & ~(MT6899_VCP_ENGINE_LAT | MT6899_VCP_ENGINE_CORE)) != 0u) {
		return MT6899_VCP_ERR_BAD_ARG;
	}
	if (words < 10u || words > MT6899_VCP_MBOX_MAX_WORDS) {
		return MT6899_VCP_ERR_BAD_PAYLOAD;
	}
	if (rx[0] != MT6899_VCP_VDEC_LOGICAL_ID || rx[1] != 32u || rx[4] != 0u ||
	    mt6899_vcp_u64_le(rx[6], rx[7]) != cookie) {
		return MT6899_VCP_ERR_BAD_PAYLOAD;
	}
	uint32_t bit = 0u;
	switch (rx[2]) {
	case MT6899_VCP_MSG_CORE_PREPARE:
	case MT6899_VCP_MSG_CORE_RELEASE:
		bit = MT6899_VCP_ENGINE_CORE;
		break;
	case MT6899_VCP_MSG_LAT_PREPARE:
	case MT6899_VCP_MSG_LAT_RELEASE:
		bit = MT6899_VCP_ENGINE_LAT;
		break;
	default:
		return MT6899_VCP_ERR_UNEXPECTED_CB;
	}
	if (rx[8] != (bit == MT6899_VCP_ENGINE_LAT ? 1u : 0u)) {
		return MT6899_VCP_ERR_BAD_PAYLOAD;
	}
	bool prepare = (rx[2] == MT6899_VCP_MSG_LAT_PREPARE ||
	    rx[2] == MT6899_VCP_MSG_CORE_PREPARE);
	if (prepare == ((held & bit) != 0u)) {
		return MT6899_VCP_ERR_NOT_READY;
	}
	plan->prepare = prepare;
	plan->engine_bit = bit;
	plan->next_held = held ^ bit;
	plan->reply_id = rx[2] + 0x1000u;
	return MT6899_VCP_OK;
}

/* ============================================================================
 * 8. Dirty-VCP Quarantine Gate & EOS Drain State Machine
 *    Derived from hakios.mt6895_vcp_core.c:3972-4002,5735-5762
 * ============================================================================ */

static inline void
mt6899_vcp_ctx_init(struct mt6899_vcp_ctx *ctx)
{
	if (ctx == NULL) {
		return;
	}
	memset(ctx, 0, sizeof(*ctx));
	ctx->hw_state = MT6899_VCP_ST_OFF;
	ctx->stream_state = MT6899_VCP_STREAM_CLOSED;
	ctx->twohart_core0 = true;
	ctx->twohart_core1 = false;
	mt6899_vcp_fifo_reset(&ctx->fifo);
}

static inline bool
mt6899_vcp_can_return(const struct mt6899_vcp_ctx *ctx)
{
	if (ctx == NULL) {
		return true;
	}
	if (ctx->cold_reset_only || ctx->hw_dirty || ctx->el2_pending ||
	    ctx->release_pending || ctx->dma_pending != 0u ||
	    ctx->engine_held != 0u ||
	    ctx->hw_state == MT6899_VCP_ST_COLD_RESET_ONLY ||
	    ctx->hw_state == MT6899_VCP_ST_QUARANTINED) {
		return false;
	}
	return true;
}

static inline int
mt6899_vcp_can_open(const struct mt6899_vcp_ctx *ctx)
{
	if (ctx == NULL) {
		return MT6899_VCP_ERR_BAD_ARG;
	}
	if (!mt6899_vcp_can_return(ctx)) {
		return MT6899_VCP_ERR_QUARANTINED;
	}
	if (ctx->session_open) {
		return MT6899_VCP_ERR_BUSY;
	}
	return MT6899_VCP_OK;
}

static inline int
mt6899_vcp_stream_open(struct mt6899_vcp_ctx *ctx,
    struct mt6899_vcp_stream_open_req *req)
{
	int rc = mt6899_vcp_validate_open_req(req);
	if (rc != MT6899_VCP_OK) {
		if (req != NULL) {
			req->session_id = 0u;
			req->state = MT6899_VCP_STREAM_ERROR;
			req->status = rc;
		}
		return rc;
	}
	rc = mt6899_vcp_can_open(ctx);
	if (rc != MT6899_VCP_OK) {
		req->session_id = 0u;
		req->state = MT6899_VCP_STREAM_ERROR;
		req->status = rc;
		ctx->last_error = rc;
		return rc;
	}
	mt6899_vcp_fifo_reset(&ctx->fifo);
	ctx->session_open = true;
	ctx->served_this_au = 0u;
	ctx->drain_mode = 0u;
	ctx->hw_state = MT6899_VCP_ST_READY;
	ctx->stream_state = MT6899_VCP_STREAM_READY;
	ctx->last_error = MT6899_VCP_OK;
	req->session_id = 1u;
	req->state = MT6899_VCP_STREAM_READY;
	req->status = MT6899_VCP_OK;
	return MT6899_VCP_OK;
}

static inline int
mt6899_vcp_stream_submit_begin(struct mt6899_vcp_ctx *ctx, uint32_t au_len)
{
	if (ctx == NULL || au_len == 0u || au_len > MT6899_VCP_MAX_AU_BYTES) {
		return MT6899_VCP_ERR_BAD_ARG;
	}
	if (ctx->hw_state == MT6899_VCP_ST_QUARANTINED ||
	    ctx->hw_state == MT6899_VCP_ST_COLD_RESET_ONLY ||
	    ctx->cold_reset_only || ctx->hw_dirty ||
	    ctx->el2_pending || ctx->release_pending) {
		return MT6899_VCP_ERR_QUARANTINED;
	}
	if (!ctx->session_open || ctx->stream_state != MT6899_VCP_STREAM_READY) {
		return MT6899_VCP_ERR_NOT_READY;
	}
	if (ctx->dma_pending != 0u || ctx->engine_held != 0u) {
		return MT6899_VCP_ERR_BUSY;
	}
	if (ctx->rx_stale) {
		return MT6899_VCP_ERR_STALE_MBOX;
	}
	ctx->served_this_au = 0u;
	return MT6899_VCP_OK;
}

static inline int
mt6899_vcp_stream_drain_begin(struct mt6899_vcp_ctx *ctx,
    struct mt6899_vcp_stream_drain_req *req)
{
	if (ctx == NULL || req == NULL) {
		return MT6899_VCP_ERR_BAD_ARG;
	}
	if (req->abi_version != MT6899_VCP_STREAM_ABI_VER ||
	    req->session_id != 1u || req->flags != 0u || req->reserved != 0u) {
		req->status = MT6899_VCP_ERR_BAD_ARG;
		return MT6899_VCP_ERR_BAD_ARG;
	}
	if (ctx->hw_state == MT6899_VCP_ST_QUARANTINED ||
	    ctx->hw_state == MT6899_VCP_ST_COLD_RESET_ONLY ||
	    ctx->cold_reset_only || ctx->hw_dirty ||
	    ctx->el2_pending || ctx->release_pending) {
		req->status = MT6899_VCP_ERR_QUARANTINED;
		return MT6899_VCP_ERR_QUARANTINED;
	}
	if (!ctx->session_open ||
	    (ctx->stream_state != MT6899_VCP_STREAM_READY &&
	     ctx->stream_state != MT6899_VCP_STREAM_DRAINED)) {
		req->status = MT6899_VCP_ERR_NOT_READY;
		return MT6899_VCP_ERR_NOT_READY;
	}
	if (ctx->dma_pending != 0u || ctx->engine_held != 0u) {
		req->status = MT6899_VCP_ERR_BUSY;
		return MT6899_VCP_ERR_BUSY;
	}
	if (ctx->rx_stale) {
		req->status = MT6899_VCP_ERR_STALE_MBOX;
		return MT6899_VCP_ERR_STALE_MBOX;
	}
	ctx->hw_state = MT6899_VCP_ST_DRAINING;
	ctx->stream_state = MT6899_VCP_STREAM_DRAINING;
	req->status = MT6899_VCP_OK;
	return MT6899_VCP_OK;
}

static inline void
mt6899_vcp_quarantine(struct mt6899_vcp_ctx *ctx, int reason)
{
	if (ctx == NULL) {
		return;
	}
	ctx->hw_dirty = true;
	ctx->cold_reset_only = true;
	ctx->hw_state = MT6899_VCP_ST_QUARANTINED;
	ctx->stream_state = MT6899_VCP_STREAM_ERROR;
	ctx->last_error = reason;
}

static inline int
mt6899_vcp_stream_drain_complete(struct mt6899_vcp_ctx *ctx, int ack_status)
{
	if (ctx == NULL || ctx->stream_state != MT6899_VCP_STREAM_DRAINING) {
		return MT6899_VCP_ERR_NOT_READY;
	}
	if (ack_status != 0) {
		mt6899_vcp_quarantine(ctx, ack_status);
		return ack_status;
	}
	ctx->served_this_au = 0u;
	ctx->drain_mode = 1u;
	ctx->hw_state = MT6899_VCP_ST_DRAINED;
	ctx->stream_state = MT6899_VCP_STREAM_DRAINED;
	ctx->last_error = MT6899_VCP_OK;
	return MT6899_VCP_OK;
}

static inline int
mt6899_vcp_stream_read_slot(struct mt6899_vcp_ctx *ctx, uint32_t *out_slot)
{
	if (ctx == NULL || out_slot == NULL) {
		return MT6899_VCP_ERR_BAD_ARG;
	}
	if (!ctx->session_open) {
		return MT6899_VCP_ERR_NOT_READY;
	}
	if (ctx->served_this_au != 0u && ctx->drain_mode == 0u) {
		return MT6899_VCP_ERR_BUSY;
	}
	int rc = mt6899_vcp_fifo_pop(&ctx->fifo, out_slot);
	if (rc == MT6899_VCP_OK) {
		ctx->served_this_au = 1u;
	}
	return rc;
}

/*
 * Bounded read-only quiesce check (never loops infinitely).
 * Refuses to enter if the VCP is already quarantined, dirty, cold-reset-only, or has
 * pending EL2/release transitions — never silently clears dirty/cold_reset_only.
 * Checks R_CORE0_STATUS (and R_CORE1_STATUS when core1 enabled) for halt bits
 * AND B_CORE_AXIS_BUSY == 0 (rv_v2 requirement, vcp_helper.c:2365-2394).
 */
static inline int
mt6899_vcp_quiesce_bounded(struct mt6899_vcp_ctx *ctx,
    const struct mt6899_vcp_ro_ops *ops, bool use_infra_alias,
    uint32_t max_polls)
{
	if (ctx == NULL || ops == NULL || ops->mmio_rd == NULL) {
		return MT6899_VCP_ERR_BAD_ARG;
	}
	if (ctx->cold_reset_only || ctx->hw_dirty || ctx->el2_pending ||
	    ctx->release_pending ||
	    ctx->hw_state == MT6899_VCP_ST_COLD_RESET_ONLY ||
	    ctx->hw_state == MT6899_VCP_ST_QUARANTINED) {
		return MT6899_VCP_ERR_QUARANTINED;
	}
	if (max_polls == 0u || max_polls > MT6899_VCP_QUIESCE_MAX_POLLS) {
		max_polls = MT6899_VCP_QUIESCE_MAX_POLLS;
	}
	uint64_t c0_base = use_infra_alias ? KLEE_VCP_INFRA_CORE0_PA : KLEE_VCP_CORE0_PA;
	uint64_t c1_base = use_infra_alias ? KLEE_VCP_INFRA_CORE1_PA : KLEE_VCP_CORE1_PA;
	uint32_t c0_want = ctx->twohart_core0 ? VCP_RV2_CORE_HALT_MASK_2H : VCP_RV2_CORE_HALT_MASK_1H;
	uint32_t c1_want = ctx->twohart_core1 ? VCP_RV2_CORE_HALT_MASK_2H : VCP_RV2_CORE_HALT_MASK_1H;

	ctx->hw_state = MT6899_VCP_ST_STOP_REQUESTED;
	ctx->quiesce_polls = 0u;
	for (uint32_t i = 0u; i < max_polls; i++) {
		ctx->quiesce_polls++;
		uint32_t s0 = ops->mmio_rd(ops->ctx, c0_base + VCP_RV2_CORE_STATUS);
		uint32_t s1 = ops->mmio_rd(ops->ctx, c1_base + VCP_RV2_CORE_STATUS);
		if (s0 == 0xffffffffu || s1 == 0xffffffffu) {
			mt6899_vcp_quarantine(ctx, MT6899_VCP_ERR_BUS_FAULT);
			return MT6899_VCP_ERR_BUS_FAULT;
		}
		bool c0_ok = ((s0 & c0_want) == c0_want) && ((s0 & VCP_RV2_B_CORE_AXIS_BUSY) == 0u);
		bool c1_ok = ((s1 & c1_want) == c1_want) && ((s1 & VCP_RV2_B_CORE_AXIS_BUSY) == 0u);
		if (c0_ok && c1_ok && ctx->dma_pending == 0u && ctx->engine_held == 0u) {
			ctx->session_open = false;
			ctx->hw_dirty = false;
			ctx->cold_reset_only = false;
			ctx->hw_state = MT6899_VCP_ST_QUIESCED;
			ctx->stream_state = MT6899_VCP_STREAM_CLOSED;
			ctx->last_error = MT6899_VCP_OK;
			mt6899_vcp_fifo_reset(&ctx->fifo);
			return MT6899_VCP_OK;
		}
		if (ops->udelay != NULL) {
			ops->udelay(ops->ctx, 10u);
		}
	}
	mt6899_vcp_quarantine(ctx, MT6899_VCP_ERR_HALT_TIMEOUT);
	return MT6899_VCP_ERR_HALT_TIMEOUT;
}

static inline int
mt6899_vcp_stream_close(struct mt6899_vcp_ctx *ctx)
{
	if (ctx == NULL) {
		return MT6899_VCP_ERR_BAD_ARG;
	}
	if (ctx->hw_state == MT6899_VCP_ST_QUARANTINED ||
	    ctx->hw_state == MT6899_VCP_ST_COLD_RESET_ONLY ||
	    ctx->cold_reset_only || ctx->hw_dirty ||
	    ctx->el2_pending || ctx->release_pending ||
	    ctx->dma_pending != 0u || ctx->engine_held != 0u) {
		mt6899_vcp_quarantine(ctx, MT6899_VCP_ERR_QUARANTINED);
		return MT6899_VCP_ERR_QUARANTINED;
	}
	ctx->session_open = false;
	ctx->drain_mode = 0u;
	ctx->served_this_au = 0u;
	ctx->stream_state = MT6899_VCP_STREAM_CLOSED;
	ctx->hw_state = MT6899_VCP_ST_OFF;
	ctx->last_error = MT6899_VCP_OK;
	mt6899_vcp_fifo_reset(&ctx->fifo);
	return MT6899_VCP_OK;
}

/* Explicit recovery path ONLY after a confirmed cold reset of the VCP/SoC. */
static inline void
mt6899_vcp_ack_cold_reset(struct mt6899_vcp_ctx *ctx)
{
	mt6899_vcp_ctx_init(ctx);
}

/* ============================================================================
 * 9. Strictly Read-Only VCP Status Probe (klee_vcp=1; default klee_vcp=0)
 * ============================================================================ */

static inline int
mt6899_vcp_probe_ro_ex(const struct mt6899_vcp_ro_ops *ops, bool use_infra_alias,
    bool twohart_core0, bool twohart_core1, struct mt6899_vcp_probe_res *out)
{
	if (out == NULL) {
		return MT6899_VCP_ERR_BAD_ARG;
	}
	memset(out, 0, sizeof(*out));
	out->use_infra_alias = use_infra_alias;
	if (ops == NULL || ops->mmio_rd == NULL) {
		out->rc = MT6899_VCP_ERR_BAD_ARG;
		return out->rc;
	}

	uint64_t c0 = use_infra_alias ? KLEE_VCP_INFRA_CORE0_PA : KLEE_VCP_CORE0_PA;
	uint64_t c1 = use_infra_alias ? KLEE_VCP_INFRA_CORE1_PA : KLEE_VCP_CORE1_PA;
	uint64_t pwr = use_infra_alias ? KLEE_VCP_INFRA_PWR_CTL_PA : KLEE_VCP_PWR_CTL_PA;
	uint64_t intc0 = use_infra_alias ? KLEE_VCP_INFRA_INTC_CORE0_PA : KLEE_VCP_INTC_CORE0_PA;

	out->core0_status = ops->mmio_rd(ops->ctx, c0 + VCP_RV2_CORE_STATUS);
	out->core1_status = ops->mmio_rd(ops->ctx, c1 + VCP_RV2_CORE_STATUS);
	out->pwr_status = ops->mmio_rd(ops->ctx, pwr + VCP_RV2_PWR_STATUS);

	if (out->core0_status == 0xffffffffu || out->core1_status == 0xffffffffu ||
	    out->pwr_status == 0xffffffffu) {
		out->bus_fault_all_ff = true;
		out->rc = MT6899_VCP_ERR_BUS_FAULT;
		return out->rc;
	}

	out->core0_rstn_clr = ops->mmio_rd(ops->ctx, c0 + VCP_RV2_CORE_SW_RSTN_CLR);
	out->core0_rstn_set = ops->mmio_rd(ops->ctx, c0 + VCP_RV2_CORE_SW_RSTN_SET);
	out->core0_resv_addr = ops->mmio_rd(ops->ctx, c0 + VCP_RV2_CORE_DRAM_RESV_ADDR);
	out->core0_resv_size = ops->mmio_rd(ops->ctx, c0 + VCP_RV2_CORE_DRAM_RESV_SIZE);
	out->core0_resv_log = ops->mmio_rd(ops->ctx, c0 + VCP_RV2_CORE_DRAM_RESV_LOGGER);
	out->core0_h0_reboot = ops->mmio_rd(ops->ctx, c0 + VCP_RV2_CORE_H0_REBOOT_GPR);
	out->core0_h1_reboot = ops->mmio_rd(ops->ctx, c0 + VCP_RV2_CORE_H1_REBOOT_GPR);
	out->core0_mon_pc = ops->mmio_rd(ops->ctx, c0 + VCP_RV2_CORE_MON_PC);

	out->core1_rstn_clr = ops->mmio_rd(ops->ctx, c1 + VCP_RV2_CORE_SW_RSTN_CLR);
	out->core1_rstn_set = ops->mmio_rd(ops->ctx, c1 + VCP_RV2_CORE_SW_RSTN_SET);
	out->core1_resv_addr = ops->mmio_rd(ops->ctx, c1 + VCP_RV2_CORE_DRAM_RESV_ADDR);
	out->core1_resv_size = ops->mmio_rd(ops->ctx, c1 + VCP_RV2_CORE_DRAM_RESV_SIZE);
	out->core1_resv_log = ops->mmio_rd(ops->ctx, c1 + VCP_RV2_CORE_DRAM_RESV_LOGGER);
	out->core1_h0_reboot = ops->mmio_rd(ops->ctx, c1 + VCP_RV2_CORE_H0_REBOOT_GPR);
	out->core1_h1_reboot = ops->mmio_rd(ops->ctx, c1 + VCP_RV2_CORE_H1_REBOOT_GPR);
	out->core1_mon_pc = ops->mmio_rd(ops->ctx, c1 + VCP_RV2_CORE_MON_PC);

	for (uint32_t i = 0u; i < 4u; i++) {
		out->intc0_sta[i] = ops->mmio_rd(ops->ctx, intc0 + VCP_RV2_INTC_IRQ_STA0 + i * 4u);
	}

	uint32_t c0_want = twohart_core0 ? VCP_RV2_CORE_HALT_MASK_2H : VCP_RV2_CORE_HALT_MASK_1H;
	uint32_t c1_want = twohart_core1 ? VCP_RV2_CORE_HALT_MASK_2H : VCP_RV2_CORE_HALT_MASK_1H;
	out->core0_halted = (out->core0_status & c0_want) == c0_want;
	out->core0_axis_busy = (out->core0_status & VCP_RV2_B_CORE_AXIS_BUSY) != 0u;
	out->core1_halted = (out->core1_status & c1_want) == c1_want;
	out->core1_axis_busy = (out->core1_status & VCP_RV2_B_CORE_AXIS_BUSY) != 0u;
	out->rx_valid = true;
	out->ok = true;
	out->rc = MT6899_VCP_OK;
	return MT6899_VCP_OK;
}

static inline int
mt6899_vcp_probe_ro(const struct mt6899_vcp_ro_ops *ops, bool use_infra_alias,
    struct mt6899_vcp_probe_res *out)
{
	return mt6899_vcp_probe_ro_ex(ops, use_infra_alias, true, false, out);
}

#ifndef MT6899_VCP_HOST_TEST

struct mt6899_vcp_xnu_mmio {
	vm_offset_t core0;
	vm_offset_t core1;
	vm_offset_t pwr;
	vm_offset_t intc0;
	bool use_infra_alias;
};

static inline uint32_t
mt6899_vcp_xnu_rd(void *raw_ctx, uint64_t phys)
{
	const struct mt6899_vcp_xnu_mmio *m = (const struct mt6899_vcp_xnu_mmio *)raw_ctx;
	uint64_t c0 = m->use_infra_alias ? KLEE_VCP_INFRA_CORE0_PA : KLEE_VCP_CORE0_PA;
	uint64_t c1 = m->use_infra_alias ? KLEE_VCP_INFRA_CORE1_PA : KLEE_VCP_CORE1_PA;
	uint64_t pwr = m->use_infra_alias ? KLEE_VCP_INFRA_PWR_CTL_PA : KLEE_VCP_PWR_CTL_PA;
	uint64_t intc0 = m->use_infra_alias ? KLEE_VCP_INFRA_INTC_CORE0_PA : KLEE_VCP_INTC_CORE0_PA;

	if ((phys & 3ull) != 0ull) {
		return 0xffffffffu;
	}
	if (m->core0 != 0 && phys >= c0 && phys + 4ull <= c0 + 0x1000ull) {
		return *(volatile uint32_t *)(m->core0 + (vm_offset_t)(phys - c0));
	}
	if (m->core1 != 0 && phys >= c1 && phys + 4ull <= c1 + 0x1000ull) {
		return *(volatile uint32_t *)(m->core1 + (vm_offset_t)(phys - c1));
	}
	if (m->pwr != 0 && phys >= pwr && phys + 4ull <= pwr + 0x1000ull) {
		return *(volatile uint32_t *)(m->pwr + (vm_offset_t)(phys - pwr));
	}
	if (m->intc0 != 0 && phys >= intc0 && phys + 4ull <= intc0 + 0x1000ull) {
		return *(volatile uint32_t *)(m->intc0 + (vm_offset_t)(phys - intc0));
	}
	return 0xffffffffu;
}

static inline void
mt6899_vcp_init(void)
{
	uint32_t mode = 0u;

	if (darwin_board() == NULL || darwin_board()->soc == NULL ||
	    strcmp(darwin_board()->soc, "mt6899") != 0) {
		return;
	}
	/* Disabled by default (klee_vcp=0): zero MMIO accesses. */
	if (!PE_parse_boot_argn("klee_vcp", &mode, sizeof(mode)) || mode == 0u) {
		return;
	}
	if (mode != 1u) {
		darwin_say("vcp: mt6899: mode=%u not enabled (only klee_vcp=1 read-only probe supported)\n",
		    mode);
		return;
	}

	struct mt6899_vcp_xnu_mmio mmio;
	mmio.use_infra_alias = true;
	mmio.core0 = ml_io_map((vm_offset_t)KLEE_VCP_INFRA_CORE0_PA, 0x1000u);
	mmio.core1 = ml_io_map((vm_offset_t)KLEE_VCP_INFRA_CORE1_PA, 0x1000u);
	mmio.pwr = ml_io_map((vm_offset_t)KLEE_VCP_INFRA_PWR_CTL_PA, 0x1000u);
	mmio.intc0 = ml_io_map((vm_offset_t)KLEE_VCP_INFRA_INTC_CORE0_PA, 0x1000u);
	if (mmio.core0 == 0 || mmio.core1 == 0 || mmio.pwr == 0 || mmio.intc0 == 0) {
		darwin_say("vcp: mt6899: RO probe map failed (c0=%#lx c1=%#lx pwr=%#lx intc0=%#lx)\n",
		    (unsigned long)mmio.core0, (unsigned long)mmio.core1,
		    (unsigned long)mmio.pwr, (unsigned long)mmio.intc0);
		return;
	}

	struct mt6899_vcp_ro_ops ops = { .ctx = &mmio, .mmio_rd = mt6899_vcp_xnu_rd, .udelay = NULL };
	struct mt6899_vcp_probe_res res;
	int rc = mt6899_vcp_probe_ro(&ops, true, &res);
	darwin_say("vcp: mt6899: RO probe rc=%d all_ff=%u pwr=%#x "
	    "c0=(st=%#x halt=%u axi=%u pc=%#x resv=%#x/%#x gpr=%#x/%#x) "
	    "c1=(st=%#x halt=%u axi=%u pc=%#x resv=%#x/%#x gpr=%#x/%#x) "
	    "intc0=(%#x,%#x,%#x,%#x)\n",
	    rc, res.bus_fault_all_ff ? 1u : 0u, res.pwr_status,
	    res.core0_status, res.core0_halted ? 1u : 0u, res.core0_axis_busy ? 1u : 0u,
	    res.core0_mon_pc, res.core0_resv_addr, res.core0_resv_size,
	    res.core0_h0_reboot, res.core0_h1_reboot,
	    res.core1_status, res.core1_halted ? 1u : 0u, res.core1_axis_busy ? 1u : 0u,
	    res.core1_mon_pc, res.core1_resv_addr, res.core1_resv_size,
	    res.core1_h0_reboot, res.core1_h1_reboot,
	    res.intc0_sta[0], res.intc0_sta[1], res.intc0_sta[2], res.intc0_sta[3]);
}

/* Safe no-op quiesce hook (init is strictly read-only). */
static inline void
darwin_mt6899_vcp_quiesce(void)
{
}

#endif /* !MT6899_VCP_HOST_TEST */

#ifdef __cplusplus
}
#endif

#endif /* _DARWIN_MT6899_VCP_VDEC_H */
