/*
 * MediaTek MT6899 (POCO X8 Pro / klee) SCP (System Companion Processor) & Sensorhub header.
 *
 * Boot-arg gating (DISABLED by default — zero MMIO reads/writes unless explicitly passed):
 *   klee_scp=0       disabled (default)
 *   klee_scp=1       strictly READ-ONLY probe of SCP clkreg, cfgreg, core0, core1, cfgreg_ap
 *                    and (if mapped) scpsys INFRA_IRQ status. Never resets or modifies SCP.
 *   klee_scp=2       same as 1, plus READ-ONLY read of scp_sram_base[0..0x3f] to inspect
 *                    struct scp_region_info_st at offset 0x04. Only pass level 2 once level 1
 *                    confirms SCP SRAM is clocked and not access-blocked.
 *   klee_sensors=0   disabled (default)
 *   klee_sensors=1   sensorhub IPI/DRAM decoder enabled in software (live hardware binding
 *                    remains gated on the unresolved dependencies listed below).
 *
 * Every physical address and offset below was verified against live klee /proc/iomem and
 * official bsp-klee-w-oss MiCode sources:
 *   - hakios-klee/docs/device-proc-iomem-full.txt (lines 388-416)
 *   - refs-micode/MTK_kernel_device_modules/drivers/misc/mediatek/scp/rv/scp_reg.h
 *   - refs-micode/MTK_kernel_device_modules/drivers/misc/mediatek/scp/rv/scp_helper.h
 *   - refs-micode/MTK_kernel_device_modules/drivers/misc/mediatek/scp/rv/scp_helper.c
 *   - refs-micode/MTK_kernel_device_modules/drivers/misc/mediatek/scp/rv/scp_excep.c
 *   - refs-micode/MTK_kernel_device_modules/drivers/misc/mediatek/scp/rv/scp_awake.c
 *   - refs-micode/MTK_kernel_device_modules/drivers/misc/mediatek/scp/include/scp_rv.h
 *   - refs-micode/MTK_kernel_device_modules/drivers/misc/mediatek/sensor/2.0/core/hf_sensor_type.h
 *   - refs-micode/MTK_kernel_device_modules/drivers/misc/mediatek/sensor/2.0/core/hf_sensor_io.h
 *   - refs-micode/MTK_kernel_device_modules/drivers/misc/mediatek/sensor/2.0/sensorhub/sensor_comm.h
 *   - refs-micode/MTK_kernel_device_modules/drivers/misc/mediatek/sensor/2.0/sensorhub/sensor_comm.c
 *   - refs-micode/MTK_kernel_device_modules/drivers/misc/mediatek/sensor/2.0/sensorhub/share_memory.h
 *   - refs-micode/MTK_kernel_device_modules/drivers/misc/mediatek/sensor/2.0/sensorhub/share_memory.c
 *   - refs-micode/MTK_kernel_device_modules/drivers/misc/mediatek/sensor/2.0/sensorhub/ipi_comm.c
 *   - refs-micode/MTK_kernel_device_modules/drivers/misc/mediatek/sensor/2.0/sensorhub/sensor_list.c
 *   - refs-micode/MTK_kernel_device_modules/drivers/misc/mediatek/sensor/2.0/sensorhub/tiny_crc8.c
 *   - refs-micode/MTK_kernel_device_modules/drivers/misc/mediatek/sensor/2.0/sensorhub/transceiver.c
 *   - refs-micode/MTK_kernel_device_modules/drivers/misc/mediatek/sensor/2.0/mtk_nanohub/mtk_nanohub.c
 *
 * UNRESOLVED DEPENDENCIES (explicitly NOT guessed):
 *   1. Exact SCP DT `send-table` / `recv-table` mapping: `scp_mbox_layout.h` is empty in
 *      bsp-klee-w-oss; `scp_ipi_table_init()` (scp_helper.c:2491-2650) reads mbox index,
 *      slot offsets, pin bits, recv_opt, and IRQ numbers from the live device tree.
 *   2. Exact SCP `scp-mem-tbl` sub-region partition inside `mblock-30-reserve-memory-scp_share`
 *      (0x8f000000, size 0x00850000): Phase 4 live DT reports:
 *        - scp-sram-size = 0x240000, scp-dram-size = 0x190000
 *        - twohart = 1, core-nums = 1, mbox-count = 5
 *        - interrupt-names: ipc0, ipc1, mbox0..4
 *        - scp-mem-tbl sizes incl. SENS_MEM_ID (2): 0x100000, SENS_SUPER_MEM_ID (8): 0x10000,
 *          SENS_LIST_MEM_ID (9): 0x1000, SENS_DEBUG_MEM_ID (10): 0x2000,
 *          SENS_CUSTOM_W_MEM_ID (11): 0x100, SENS_CUSTOM_R_MEM_ID (12): 0x100
 *      Exact runtime base offsets within scp_share are still resolved from DT/firmware table.
 *   3. SCP firmware loading, authentication, TF-A SMC ops, and EMI MPU configuration:
 *      `MTK_SIP_TINYSYS_SCP_CONTROL` (scp_helper.h:308-455) handles reset/release/L2TCM/DRAM
 *      restore when `secure_dump` is enabled. No vendor `scp.img` blob is used or copied here.
 *   4. Physical sensor chip list and mounting matrices on `klee`: sensor drivers run inside
 *      SCP firmware (`scp.img`), not AP Linux. Actual `sensor_type`, `gain`, `name`, `vendor`
 *      are discovered dynamically via `SENS_COMM_NOTIFY_LIST_CMD` / `SHARE_MEM_LIST_PAYLOAD_TYPE`.
 *      (`sensor2@10` on `i2c@11b70000` is camera `kleesc821csultra_mipi_raw`, NOT an IMU.)
 *   5. Runtime accessibility of `scp_sram_base` (0x1c400000): may be clock-gated or
 *      DEVAPC/MPU-protected if SCP is asleep or reset; gated behind `klee_scp=2`.
 *   6. `mtk_tinysys_ipi.h` / `mtk-mbox.h` C implementations are outside the sparse checkout of
 *      MTK_kernel_device_modules; mbox slot size (4 B) and 64-slot depth (0x100 B) are verified
 *      from `scp_helper.c:2545-2548` + live `/proc/iomem` (`mboxN_base` = 0x100 B each).
 *   7. `mtk_nanohub.c:433-467` gain values (accel 1000, gyro 1e6, mag 100, press 100, light 1,
 *      prox 1) are reference defaults; `sensorhub` MUST use the runtime `share_mem_info.gain`.
 *   8. `scpsys` `INFRA_IRQ_{STA,SET,CLEAR}_OFS` (0x0b10/0x0b14/0x0b18) come from `scp_reg.h`,
 *      while MT6899 DT may route them via `infracfg_ao` syscon (`scp-scpsys-regmap`).
 *   9. `klee` `struct sensor_mount` (chip-to-Darwin signed permutation) is not yet calibrated
 *      on live hardware; callers supply it explicitly.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Notice: SCP register layout, IPI pin IDs, and sensorhub wire structs are derived from
 * official bsp-klee-w-oss MiCode GPL-2.0 Linux sources listed above. CRC-8 uses a clean-room
 * bit-by-bit reflected polynomial 0x8c loop.
 */
#ifndef _DARWIN_MT6899_SCP_SENSORS_H
#define _DARWIN_MT6899_SCP_SENSORS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "sensor_axes_core.h"
#include "sensors_core.h"

/* ============================================================================
 * Error Codes (pure C, negative POSIX-style values)
 * ============================================================================ */

#define KLEE_SCP_OK                     0
#define KLEE_SCP_ERR_ARG                (-22)   /* invalid argument / NULL / bad alignment */
#define KLEE_SCP_ERR_NOMEM              (-12)   /* buffer too small */
#define KLEE_SCP_ERR_BUSY               (-16)   /* mailbox pin busy */
#define KLEE_SCP_ERR_TIMEOUT            (-110)  /* IPI ACK timeout */
#define KLEE_SCP_ERR_IO                 (-5)    /* transport / mbox I/O failure */
#define KLEE_SCP_ERR_BADMSG             (-74)   /* CRC mismatch or bad length */
#define KLEE_SCP_ERR_ILSEQ              (-84)   /* sequence mismatch */
#define KLEE_SCP_ERR_PROTO              (-71)   /* sensor_type / command mismatch */
#define KLEE_SCP_ERR_REMOTEIO           (-121)  /* SCP returned negative ret_val */
#define KLEE_SCP_ERR_OVERFLOW           (-75)   /* integer overflow / oversize payload */
#define KLEE_SCP_ERR_UNKNOWN_SENSOR     (-93)   /* unsupported / unknown sensor type */

/* ============================================================================
 * Live klee Reserved Memory (mblock DT) & SCP Remap Window
 * ============================================================================ */

#define KLEE_SCP_RSVD_FW_PHYS           0xb8000000ULL   /* mblock-29-SCP-reserved */
#define KLEE_SCP_RSVD_FW_SIZE           0x00a20000u     /* 10.1 MiB */

#define KLEE_SCP_SHARE_PHYS             0x8f000000ULL   /* mblock-30-reserve-memory-scp_share */
#define KLEE_SCP_SHARE_SIZE             0x00850000u     /* 8.3 MiB */

#define KLEE_SCP_CONSYS_EMI_PHYS        0x89f00000ULL   /* mblock-47-consys_scp_emi-reserved */
#define KLEE_SCP_CONSYS_EMI_SIZE        0x00020000u     /* 128 KiB */

/* Phase 4 live klee DT constants */
#define KLEE_SCP_DT_SRAM_SIZE           0x00240000u     /* scp-sram-size */
#define KLEE_SCP_DT_DRAM_SIZE           0x00190000u     /* scp-dram-size */
#define KLEE_SCP_DT_TWOHART             1u              /* twohart */
#define KLEE_SCP_DT_CORE_NUMS           1u              /* core-nums */
#define KLEE_SCP_DT_MBOX_COUNT          5u              /* mbox-count (ipc0 ipc1 mbox0..4) */
#define KLEE_SCP_MEM_SZ_SENS            0x00100000u     /* SENS_MEM_ID (2) */
#define KLEE_SCP_MEM_SZ_SENS_SUPER      0x00010000u     /* SENS_SUPER_MEM_ID (8) */
#define KLEE_SCP_MEM_SZ_SENS_LIST       0x00001000u     /* SENS_LIST_MEM_ID (9) */
#define KLEE_SCP_MEM_SZ_SENS_DEBUG      0x00002000u     /* SENS_DEBUG_MEM_ID (10) */
#define KLEE_SCP_MEM_SZ_SENS_CUSTOM_W   0x00000100u     /* SENS_CUSTOM_W_MEM_ID (11) */
#define KLEE_SCP_MEM_SZ_SENS_CUSTOM_R   0x00000100u     /* SENS_CUSTOM_R_MEM_ID (12) */

/* scp_helper.c:1742-1746: fixed SCP DRAM remap window for shared memory */
#define KLEE_SCP_DRAM_REMAP_MIN         0x40000000ULL
#define KLEE_SCP_DRAM_REMAP_MAX         0x8fffffffULL

/* ============================================================================
 * Live klee /proc/iomem SCP Register & Mailbox Windows
 * (hakios-klee/docs/device-proc-iomem-full.txt:388-416)
 * ============================================================================ */

#define KLEE_SCP_SRAM_PHYS              0x1c400000ULL   /* 1c400000-1c73ffff scp_sram_base */
#define KLEE_SCP_SRAM_SIZE              0x00340000u     /* 3.25 MiB */

#define KLEE_SCP_CLKREG_PHYS            0x1cb21000ULL   /* 1cb21000-1cb21fff scp_clkreg */
#define KLEE_SCP_CLKREG_SIZE            0x00001000u

#define KLEE_SCP_CFGREG_PHYS            0x1cb24000ULL   /* 1cb24000-1cb24fff scp_cfgreg */
#define KLEE_SCP_CFGREG_SIZE            0x00001000u

#define KLEE_SCP_CORE0_PHYS             0x1cb30000ULL   /* 1cb30000-1cb30fff scp_cfgreg_core0 */
#define KLEE_SCP_CORE0_SIZE             0x00001000u

#define KLEE_SCP_CORE1_PHYS             0x1cb40000ULL   /* 1cb40000-1cb40fff scp_cfgreg_core1 */
#define KLEE_SCP_CORE1_SIZE             0x00001000u

#define KLEE_SCP_BUS_TRACKER_PHYS       0x1cb52000ULL   /* 1cb52000-1cb52fff scp_bus_tracker */
#define KLEE_SCP_BUS_TRACKER_SIZE       0x00001000u

#define KLEE_SCP_CFGREG_AP_PHYS         0x1cb54000ULL   /* 1cb54000-1cb54fff scp_cfgreg_ap */
#define KLEE_SCP_CFGREG_AP_SIZE         0x00001000u

#define KLEE_SCP_L1CREG_PHYS            0x1cb60000ULL   /* 1cb60000-1cb9ffff scp_l1creg */
#define KLEE_SCP_L1CREG_SIZE            0x00040000u     /* 256 KiB */

#define KLEE_SCP_CFGREG_SEC_PHYS        0x1cba5000ULL   /* 1cba5000-1cba5003 scp_cfgreg_sec */
#define KLEE_SCP_CFGREG_SEC_SIZE        0x00000004u

#define KLEE_SCP_SCPSYS_PHYS            0x1c001000ULL   /* SPM / scpsys (INFRA_IRQ_*) */
#define KLEE_SCP_SCPSYS_SIZE            0x00001000u

/* Mailbox init registers (1cba5020..1cba5033) */
#define KLEE_SCP_MBOX0_INIT_PHYS        0x1cba5020ULL
#define KLEE_SCP_MBOX1_INIT_PHYS        0x1cba5024ULL
#define KLEE_SCP_MBOX2_INIT_PHYS        0x1cba5028ULL
#define KLEE_SCP_MBOX3_INIT_PHYS        0x1cba502cULL
#define KLEE_SCP_MBOX4_INIT_PHYS        0x1cba5030ULL

/* Mailbox bases (64 slots * 4 bytes = 0x100 B each; set = +0x100, clr = +0x10c) */
#define KLEE_SCP_MBOX_TOTAL             5u              /* scp_rv.h:18 */
#define KLEE_SCP_MBOX_SLOT_SIZE         4u              /* 4-byte slot (256 B / 64 slots) */
#define KLEE_SCP_MBOX_SLOTS_64D         64u             /* scp_helper.c:2546 */
#define KLEE_SCP_MBOX_DATA_SIZE         0x00000100u     /* 64 * 4 bytes */
#define KLEE_SCP_MBOX_SET_OFS           0x00000100u     /* live /proc/iomem */
#define KLEE_SCP_MBOX_CLR_OFS           0x0000010cu     /* live /proc/iomem */

#define KLEE_SCP_MBOX0_BASE_PHYS        0x1cbfb000ULL
#define KLEE_SCP_MBOX1_BASE_PHYS        0x1cbfc000ULL
#define KLEE_SCP_MBOX2_BASE_PHYS        0x1cbfd000ULL
#define KLEE_SCP_MBOX3_BASE_PHYS        0x1cbfe000ULL
#define KLEE_SCP_MBOX4_BASE_PHYS        0x1cbff000ULL

/* ============================================================================
 * SCP Register Offsets (scp_reg.h & scp_helper.h)
 * ============================================================================ */

/* scp_cfgreg (0x1cb24000) */
#define KLEE_SCP_CFG_SEMAPHORE          0x0018u         /* scp_reg.h:9 */
#define KLEE_SCP_CFG_3WAY_SEMAPHORE     0x001cu         /* scp_reg.h:10 */
#define KLEE_SCP_CFG_SCP2SPM_VOL_LV     0x0020u         /* scp_reg.h:11 */
#define KLEE_SCP_CFG_TO_SPM_REG         0x0094u         /* scp_reg.h:14 */
#define KLEE_SCP_CFG_GIPC_IN_SET        0x0098u         /* scp_reg.h:16 */
#define KLEE_SCP_CFG_GIPC_IN_CLR        0x009cu         /* scp_reg.h:17 */
#define KLEE_SCP_GIPC4_SETCLR_0         (1u << 16)      /* scp_reg.h:34 (halt ISR) */

/* scp_cfgreg_core0 (0x1cb30000) / scp_cfgreg_core1 (0x1cb40000) */
#define KLEE_SCP_CORE_SW_RSTN_CLR       0x0000u         /* scp_reg.h:39-40 */
#define KLEE_SCP_CORE_SW_RSTN_SET       0x0004u         /* scp_reg.h:42-43 */
#define KLEE_SCP_CORE_DBG_CTRL          0x0010u         /* scp_reg.h:46-47 */
#define KLEE_SCP_CORE_WDT_IRQ           0x0030u         /* scp_reg.h:53-54 */
#define KLEE_SCP_WDT_IRQ_BIT            (1u << 0)       /* B_WDT_IRQ, scp_reg.h:55 */
#define KLEE_SCP_CORE_WDT_CFG           0x0034u         /* scp_reg.h:57-58 */
#define KLEE_SCP_WDT_INSTANT            0x80000000u     /* V_INSTANT_WDT, scp_reg.h:59 */
#define KLEE_SCP_CORE_WDT_CUR_VAL       0x003cu         /* scp_reg.h:61-62 */

#define KLEE_SCP_CORE_GENERAL_REG0      0x0040u         /* scp_reg.h:122 */
#define KLEE_SCP_CORE_DRAM_RESV_ADDR    0x0044u         /* GENERAL_REG1, scp_reg.h:124-125 */
#define KLEE_SCP_CORE_DRAM_RESV_SIZE    0x0048u         /* GENERAL_REG2, scp_reg.h:126-127 */
#define KLEE_SCP_CORE_EXPECTED_FREQ     0x004cu         /* GENERAL_REG3, scp_reg.h:129-130 */
#define KLEE_SCP_CORE_CURRENT_FREQ      0x0050u         /* GENERAL_REG4, scp_reg.h:132-133 */
#define KLEE_SCP_CORE_GPR_REBOOT        0x0054u         /* GENERAL_REG5, scp_reg.h:135-139 */
#define KLEE_SCP_CORE_RDY_TO_REBOOT     0x34u           /* scp_reg.h:137 */
#define KLEE_SCP_CORE_REBOOT_OK         0x01u           /* scp_reg.h:138 */
#define KLEE_SCP_CORE_GENERAL_REG6      0x0058u         /* scp_reg.h:141 */
#define KLEE_SCP_CORE_GENERAL_REG7      0x005cu         /* scp_reg.h:142 */

#define KLEE_SCP_CORE_STATUS            0x0070u         /* scp_reg.h:64,84 */
#define KLEE_SCP_CORE_GATED_BIT         (1u << 0)       /* B_CORE_GATED, scp_reg.h:65 */
#define KLEE_SCP_CORE_HALT_BIT          (1u << 1)       /* B_CORE_HALT, scp_reg.h:66 */
#define KLEE_SCP_CORE_MON_PC            0x0080u         /* scp_reg.h:67,85 */
#define KLEE_SCP_CORE_MON_LR            0x0084u         /* scp_reg.h:68,86 */
#define KLEE_SCP_CORE_MON_SP            0x0088u         /* scp_reg.h:69,87 */
#define KLEE_SCP_CORE_TBUF_WPTR         0x008cu         /* scp_reg.h:70,88 */
#define KLEE_SCP_CORE_MON_PC_LATCH      0x00d0u         /* scp_reg.h:72,90 */
#define KLEE_SCP_CORE_MON_LR_LATCH      0x00d4u         /* scp_reg.h:73,91 */
#define KLEE_SCP_CORE_MON_SP_LATCH      0x00d8u         /* scp_reg.h:74,92 */
#define KLEE_SCP_CORE_T1_MON_PC         0x0160u         /* scp_reg.h:76,94 */
#define KLEE_SCP_CORE_T1_MON_LR         0x0164u         /* scp_reg.h:77,95 */
#define KLEE_SCP_CORE_T1_MON_SP         0x0168u         /* scp_reg.h:78,96 */
#define KLEE_SCP_CORE_T1_MON_PC_LATCH   0x0170u         /* scp_reg.h:80,98 */
#define KLEE_SCP_CORE_T1_MON_LR_LATCH   0x0174u         /* scp_reg.h:81,99 */
#define KLEE_SCP_CORE_T1_MON_SP_LATCH   0x0178u         /* scp_reg.h:82,100 */

/* scp_clkreg (0x1cb21000) */
#define KLEE_SCP_CLK_SW_SEL             0x0000u         /* scp_reg.h:220 */
#define KLEE_SCP_CLK_ENABLE             0x0004u         /* scp_reg.h:226 */
#define KLEE_SCP_CLK_SAFE_ACK           0x0008u         /* scp_reg.h:228 */
#define KLEE_SCP_CLK_SYS_SAFE_ACK_BIT   (1u << 0)       /* scp_reg.h:229 */
#define KLEE_SCP_CLK_HIGH_SAFE_ACK_BIT  (1u << 1)       /* scp_reg.h:230 */
#define KLEE_SCP_CLK_SLEEP_DEBUG        0x0028u         /* scp_reg.h:211 */
#define KLEE_SCP_CLK_L1_SRAM_PD         0x002cu         /* scp_reg.h:212 */
#define KLEE_SCP_CLK_HIGH_CORE_CG       0x005cu         /* scp_reg.h:213,232 */
#define KLEE_SCP_CLK_ON_CTRL            0x006cu         /* scp_reg.h:235 */
#define KLEE_SCP_CLK_CPU0_SRAM_PD       0x0080u         /* scp_reg.h:214 */
#define KLEE_SCP_CLK_CPU1_SRAM_PD       0x0084u         /* scp_reg.h:215 */
#define KLEE_SCP_CLK_TCM_TAIL_SRAM_PD   0x0094u         /* scp_reg.h:216 */
#define KLEE_SCP_CLK_POWER_STATUS       0x0124u         /* scp_reg.h:217 */
#define KLEE_SCP_CLK_SLP_PWR_CTRL       0x0128u         /* scp_reg.h:218 */

/* scp_cfgreg_ap (0x1cb54000) */
#define KLEE_SCP_CFGAP_IPC_CLR          0x0018u         /* scp_awake.c:442, scp_helper.c:753 */

/* scp_cfgreg_sec (0x1cba5000) */
#define KLEE_SCP_SEC_CTRL               0x0000u         /* scp_reg.h:244 */
#define KLEE_SCP_SEC_C0_CACHE_DBG_EN    (1u << 28)      /* scp_reg.h:245 */
#define KLEE_SCP_SEC_C1_CACHE_DBG_EN    (1u << 29)      /* scp_reg.h:246 */

/* scpsys (0x1c001000) */
#define KLEE_SCP_INFRA_IRQ_STA_OFS      0x0b10u         /* scp_reg.h:252-253 */
#define KLEE_SCP_INFRA_IRQ_SET_OFS      0x0b14u         /* scp_reg.h:254-255 */
#define KLEE_SCP_INFRA_IRQ_CLR_OFS      0x0b18u         /* scp_reg.h:260-261 */
#define KLEE_SCP_SYS_INFRA_MON_OFS      0x0d50u         /* scp_reg.h:262 */
#define KLEE_SCP_AP_AWAKE_LOCK_BIT      (1u << 0)       /* scp_reg.h:256 */
#define KLEE_SCP_AP_AWAKE_UNLOCK_BIT    (1u << 1)       /* scp_reg.h:257 */

/* scp_sram_base (0x1c400000) */
#define KLEE_SCP_REGION_INFO_OFFSET     0x0004u         /* scp_helper.h:26 */
#define KLEE_SCP_RTOS_START_OFFSET      0x0800u         /* scp_helper.h:27 */
#define KLEE_SCP_PREFIX_PATTERN         0x53435000u     /* "SCP\0", scp_helper.h:22 */

/* ============================================================================
 * SCP IPI Pin IDs & Sensorhub Reserved Memory IDs (scp_rv.h)
 * ============================================================================ */

#define KLEE_SCP_IPI_OUT_SENSOR_CTRL    29u             /* scp_rv.h:108 */
#define KLEE_SCP_IPI_IN_SENSOR_CTRL     30u             /* scp_rv.h:109 */
#define KLEE_SCP_IPI_OUT_SENSOR_NOTIFY  31u             /* scp_rv.h:110 */
#define KLEE_SCP_IPI_IN_SENSOR_NOTIFY   32u             /* scp_rv.h:111 */

/* Pin message sizes in 4-byte mailbox slots (scp_rv.h:47-50) */
#define KLEE_SCP_PIN_OUT_SZ_SENS_CTRL   16u             /* 64 B */
#define KLEE_SCP_PIN_IN_SZ_SENS_CTRL    2u              /* 8 B */
#define KLEE_SCP_PIN_OUT_SZ_SENS_NOTIFY 7u              /* 28 B */
#define KLEE_SCP_PIN_IN_SZ_SENS_NOTIFY  7u              /* 28 B */

/* enum scp_reserve_mem_id_t (scp_rv.h:189-214) */
enum klee_scp_reserve_mem_id {
	KLEE_SCP_MEM_SECDUMP            = 0,
	KLEE_SCP_MEM_VOW                = 1,
	KLEE_SCP_MEM_SENS               = 2,            /* SHARE_MEM_DATA_PAYLOAD_TYPE */
	KLEE_SCP_MEM_LOGGER             = 3,
	KLEE_SCP_MEM_AUDIO_IPI          = 4,
	KLEE_SCP_MEM_SENS_SUPER         = 8,            /* SHARE_MEM_SUPER_DATA_PAYLOAD_TYPE */
	KLEE_SCP_MEM_SENS_LIST          = 9,            /* SHARE_MEM_LIST_PAYLOAD_TYPE */
	KLEE_SCP_MEM_SENS_DEBUG         = 10,           /* SHARE_MEM_DEBUG_PAYLOAD_TYPE */
	KLEE_SCP_MEM_SENS_CUSTOM_W      = 11,           /* SHARE_MEM_CUSTOM_W_PAYLOAD_TYPE */
	KLEE_SCP_MEM_SENS_CUSTOM_R      = 12,           /* SHARE_MEM_CUSTOM_R_PAYLOAD_TYPE */
	KLEE_SCP_MEM_NUMS               = 23,
};

/* ============================================================================
 * SCP SRAM Region Info Struct (scp_helper.h:174-195)
 * ============================================================================ */

struct klee_scp_region_info {
	uint32_t ap_loader_start;
	uint32_t ap_loader_size;
	uint32_t ap_firmware_start;
	uint32_t ap_firmware_size;
	uint32_t ap_dram_start;
	uint32_t ap_dram_size;
	uint32_t ap_dram_backup_start;
	uint32_t struct_size;
	uint32_t scp_log_thru_ap_uart;
	uint32_t task_context_ptr;
	uint32_t scpctl;
	uint32_t regdump_start;
	uint32_t regdump_size;
	uint32_t ap_params_start;
};

_Static_assert(sizeof(struct klee_scp_region_info) == 56u, "scp_region_info_st size mismatch");
_Static_assert(offsetof(struct klee_scp_region_info, struct_size) == 28u, "struct_size offset");

/* ============================================================================
 * Sensorhub Protocol Enums & Wire Structs
 * (sensor/2.0/core/hf_sensor_{type,io}.h, sensorhub/{sensor_comm,share_memory}.h)
 * ============================================================================ */

enum klee_sensor_type {
	KLEE_SENSOR_INVALID             = 0,
	KLEE_SENSOR_ACCELEROMETER       = 1,
	KLEE_SENSOR_MAGNETIC_FIELD      = 2,
	KLEE_SENSOR_ORIENTATION         = 3,
	KLEE_SENSOR_GYROSCOPE           = 4,
	KLEE_SENSOR_LIGHT               = 5,
	KLEE_SENSOR_PRESSURE            = 6,
	KLEE_SENSOR_TEMPERATURE         = 7,
	KLEE_SENSOR_PROXIMITY           = 8,
	KLEE_SENSOR_GRAVITY             = 9,
	KLEE_SENSOR_LINEAR_ACCEL        = 10,
	KLEE_SENSOR_ROTATION_VECTOR     = 11,
	KLEE_SENSOR_REL_HUMIDITY        = 12,
	KLEE_SENSOR_AMBIENT_TEMP        = 13,
	KLEE_SENSOR_MAG_UNCAL           = 14,
	KLEE_SENSOR_GAME_ROT_VEC        = 15,
	KLEE_SENSOR_GYRO_UNCAL          = 16,
	KLEE_SENSOR_ACCEL_UNCAL         = 35,
	KLEE_SENSOR_MTK_PRIVATE_BASE    = 55,
	KLEE_SENSOR_TYPE_MAX            = 106, /* SENSOR_TYPE_SENSOR_MAX in hf_sensor_type.h */
};

enum klee_sensor_action {
	KLEE_SENSOR_ACTION_DATA         = 0,
	KLEE_SENSOR_ACTION_FLUSH        = 1,
	KLEE_SENSOR_ACTION_BIAS         = 2,
	KLEE_SENSOR_ACTION_CALI         = 3,
	KLEE_SENSOR_ACTION_TEMP         = 4,
	KLEE_SENSOR_ACTION_TEST         = 5,
	KLEE_SENSOR_ACTION_RAW          = 6,
	KLEE_SENSOR_ACTION_MAX          = 7,
};

enum klee_sensor_accuracy {
	KLEE_SENSOR_ACCURACY_UNRELIABLE = 0,
	KLEE_SENSOR_ACCURACY_LOW        = 1,
	KLEE_SENSOR_ACCURACY_MEDIUM     = 2,
	KLEE_SENSOR_ACCURACY_HIGH       = 3,
};

/* Reference default gains from mtk_nanohub.c:433-467 (sensorhub uses dynamic info.gain) */
#define KLEE_SENSOR_DEFAULT_GAIN_ACCEL  1000u       /* m/s^2 * 1000 */
#define KLEE_SENSOR_DEFAULT_GAIN_GYRO   1000000u    /* rad/s * 10^6 */
#define KLEE_SENSOR_DEFAULT_GAIN_MAG    100u        /* uT * 100 */
#define KLEE_SENSOR_DEFAULT_GAIN_PRESS  100u        /* hPa * 100 */
#define KLEE_SENSOR_DEFAULT_GAIN_LIGHT  1u          /* lux * 1 */
#define KLEE_SENSOR_DEFAULT_GAIN_PROX   1u          /* cm * 1 */

/* enum sensor_comm_ctrl_cmd (sensor_comm.h:11-26) */
enum klee_sens_comm_ctrl_cmd {
	KLEE_SENS_CTRL_DISABLE          = 0,
	KLEE_SENS_CTRL_ENABLE           = 1,
	KLEE_SENS_CTRL_FLUSH            = 2,
	KLEE_SENS_CTRL_CALI             = 3,
	KLEE_SENS_CTRL_CONFIG           = 4,
	KLEE_SENS_CTRL_SELF_TEST        = 5,
	KLEE_SENS_CTRL_ENABLE_RAW       = 6,
	KLEE_SENS_CTRL_DISABLE_RAW      = 7,
	KLEE_SENS_CTRL_MASK_NOTIFY      = 8,
	KLEE_SENS_CTRL_UNMASK_NOTIFY    = 9,
	KLEE_SENS_CTRL_TIMESYNC         = 10,
	KLEE_SENS_CTRL_SHARE_MEMORY     = 11,
	KLEE_SENS_CTRL_DEBUG            = 12,
	KLEE_SENS_CTRL_MAX              = 13,
};

/* enum sensor_comm_notify_cmd (sensor_comm.h:28-39) */
enum klee_sens_comm_notify_cmd {
	KLEE_SENS_NOTIFY_DATA           = 0,
	KLEE_SENS_NOTIFY_FULL           = 1,
	KLEE_SENS_NOTIFY_SUPER_DATA     = 2,
	KLEE_SENS_NOTIFY_SUPER_FULL     = 3,
	KLEE_SENS_NOTIFY_READY          = 4,
	KLEE_SENS_NOTIFY_LIST           = 5,
	KLEE_SENS_NOTIFY_DEBUG          = 6,
	KLEE_SENS_NOTIFY_CUSTOM         = 7,
	KLEE_SENS_NOTIFY_FAST_CUST      = 8,
	KLEE_SENS_NOTIFY_MAX            = 9,
};

/* enum share_mem_payload_type (share_memory.h:11-19) */
enum klee_shm_payload_type {
	KLEE_SHM_TYPE_DATA              = 0,
	KLEE_SHM_TYPE_SUPER_DATA        = 1,
	KLEE_SHM_TYPE_LIST              = 2,
	KLEE_SHM_TYPE_DEBUG             = 3,
	KLEE_SHM_TYPE_CUSTOM_W          = 4,
	KLEE_SHM_TYPE_CUSTOM_R          = 5,
	KLEE_SHM_TYPE_MAX               = 6,
};

struct klee_sens_comm_batch {
	int64_t delay;
	int64_t latency;
} __attribute__((packed, aligned(4)));

struct klee_sens_comm_timesync {
	int64_t host_timestamp;
	int64_t host_archcounter;
	int64_t sched_clock;
	int32_t usecond;
	int32_t second;
	int32_t minute;
	int32_t hour;
	int32_t day;
	int32_t month;
} __attribute__((packed, aligned(4)));

struct klee_sens_comm_shm_entry {
	uint8_t payload_type;
	uint8_t pad[3];
	uint32_t payload_base;
} __attribute__((aligned(4)));

struct klee_sens_comm_share_mem {
	uint8_t available_num;
	struct klee_sens_comm_shm_entry base_info[4] __attribute__((aligned(4)));
} __attribute__((packed, aligned(4)));

struct klee_sens_comm_ctrl_hdr {
	uint8_t sequence;
	uint8_t sensor_type;
	uint8_t command;
	uint8_t length;
	uint8_t crc8;
	uint8_t pad[3];
} __attribute__((packed, aligned(4)));

struct klee_sens_comm_ack {
	uint8_t sequence;
	uint8_t sensor_type;
	uint8_t command;
	int8_t  ret_val;
	uint8_t crc8;
} __attribute__((packed, aligned(4)));

struct klee_sens_data_notify {
	int32_t write_position;
	int64_t scp_timestamp;
	int64_t scp_archcounter;
} __attribute__((packed, aligned(4)));

struct klee_sens_comm_notify {
	uint8_t sequence;
	uint8_t sensor_type;
	uint8_t command;
	uint8_t length;
	uint8_t crc8;
	int32_t value[5] __attribute__((aligned(4)));
} __attribute__((packed, aligned(4)));

struct klee_shm_data {
	uint8_t sensor_type;
	uint8_t action;
	uint8_t accuracy;
	uint8_t padding[1];
	int64_t timestamp;
	int32_t value[6] __attribute__((aligned(4)));
} __attribute__((packed, aligned(4)));

struct klee_shm_super_data {
	uint8_t sensor_type;
	uint8_t action;
	uint8_t accuracy;
	uint8_t padding[1];
	int64_t timestamp;
	int32_t value[16] __attribute__((aligned(4)));
} __attribute__((packed, aligned(4)));

struct klee_shm_info {
	uint8_t  sensor_type;
	uint8_t  padding[3];
	uint32_t gain;
	char     name[16];
	char     vendor[16];
} __attribute__((packed, aligned(4)));

struct klee_shm_cmd {
	uint8_t command;
	uint8_t tx_len;
	uint8_t rx_len;
	uint8_t padding[1];
	int32_t data[15] __attribute__((aligned(4)));
} __attribute__((packed, aligned(4)));

struct klee_shm_ring_hdr {
	uint32_t rp;
	uint32_t wp;
	uint32_t buffer_size;
	uint32_t item_size;
} __attribute__((packed, aligned(4)));

/* Wire ABI compile-time checks against bsp-klee-w-oss headers */
_Static_assert(sizeof(struct klee_sens_comm_batch) == 16u, "sensor_comm_batch size");
_Static_assert(sizeof(struct klee_sens_comm_timesync) == 48u, "sensor_comm_timesync size");
_Static_assert(sizeof(struct klee_sens_comm_shm_entry) == 8u, "share_mem base_info elem size");
_Static_assert(sizeof(struct klee_sens_comm_share_mem) == 36u, "sensor_comm_share_mem size");
_Static_assert(offsetof(struct klee_sens_comm_share_mem, base_info) == 4u, "base_info offset");
_Static_assert(sizeof(struct klee_sens_comm_ctrl_hdr) == 8u, "sensor_comm_ctrl header size");
_Static_assert(offsetof(struct klee_sens_comm_ctrl_hdr, crc8) == 4u, "ctrl crc8 offset");
_Static_assert(sizeof(struct klee_sens_comm_ack) == 8u, "sensor_comm_ack size");
_Static_assert(sizeof(struct klee_sens_comm_ack) == KLEE_SCP_PIN_IN_SZ_SENS_CTRL * KLEE_SCP_MBOX_SLOT_SIZE,
    "ack must fit IPI_IN_SENSOR_CTRL");
_Static_assert(sizeof(struct klee_sens_data_notify) == 20u, "data_notify size");
_Static_assert(offsetof(struct klee_sens_data_notify, scp_timestamp) == 4u, "data_notify ts offset");
_Static_assert(offsetof(struct klee_sens_data_notify, scp_archcounter) == 12u, "data_notify arch offset");
_Static_assert(sizeof(struct klee_sens_comm_notify) == 28u, "sensor_comm_notify size");
_Static_assert(offsetof(struct klee_sens_comm_notify, value) == 8u, "notify value offset");
_Static_assert(sizeof(struct klee_sens_comm_notify) == KLEE_SCP_PIN_IN_SZ_SENS_NOTIFY * KLEE_SCP_MBOX_SLOT_SIZE,
    "notify must fit IPI_IN_SENSOR_NOTIFY");
_Static_assert(sizeof(struct klee_sens_comm_ctrl_hdr) + sizeof(struct klee_sens_comm_timesync) <=
    KLEE_SCP_PIN_OUT_SZ_SENS_CTRL * KLEE_SCP_MBOX_SLOT_SIZE, "timesync ctrl must fit IPI_OUT_SENSOR_CTRL");
_Static_assert(sizeof(struct klee_shm_data) == 36u, "share_mem_data size");
_Static_assert(offsetof(struct klee_shm_data, timestamp) == 4u, "shm_data ts offset");
_Static_assert(offsetof(struct klee_shm_data, value) == 12u, "shm_data value offset");
_Static_assert(sizeof(struct klee_shm_super_data) == 76u, "share_mem_super_data size");
_Static_assert(sizeof(struct klee_shm_info) == 40u, "share_mem_info size");
_Static_assert(sizeof(struct klee_shm_cmd) == 64u, "share_mem_cmd size");
_Static_assert(sizeof(struct klee_shm_ring_hdr) == 16u, "share_mem_base header size");

/* ============================================================================
 * Clean-room reflected CRC-8/MAXIM (polynomial 0x8c, init 0)
 * Bit-by-bit implementation matching sensorhub protocol checksum.
 * ============================================================================ */

static inline uint8_t
klee_scp_tiny_crc8(const uint8_t *ptr, size_t len)
{
	uint8_t crc = 0u;

	if (ptr == NULL) {
		return 0u;
	}
	for (size_t i = 0; i < len; i++) {
		crc ^= ptr[i];
		for (unsigned bit = 0; bit < 8u; bit++) {
			if ((crc & 1u) != 0u) {
				crc = (uint8_t)((crc >> 1) ^ 0x8cu);
			} else {
				crc = (uint8_t)(crc >> 1);
			}
		}
	}
	return crc;
}

/* Explicit memory barriers for mailbox / shared-memory ordering. */
static inline void
klee_scp_io_wmb(void)
{
#if defined(KERNEL) || defined(XNU_KERNEL_PRIVATE)
	__asm__ volatile ("dsb sy" ::: "memory");
#else
	__asm__ volatile ("" ::: "memory");
#endif
}

static inline void
klee_scp_io_rmb(void)
{
#if defined(KERNEL) || defined(XNU_KERNEL_PRIVATE)
	__asm__ volatile ("dmb ish" ::: "memory");
#else
	__asm__ volatile ("" ::: "memory");
#endif
}

/* ============================================================================
 * Read-Only SCP Status Probe (host-testable via MMIO read callback)
 * ============================================================================ */

enum klee_scp_mmio_win {
	KLEE_SCP_WIN_CLKREG     = 0,
	KLEE_SCP_WIN_CFGREG     = 1,
	KLEE_SCP_WIN_CORE0      = 2,
	KLEE_SCP_WIN_CORE1      = 3,
	KLEE_SCP_WIN_CFGREG_AP  = 4,
	KLEE_SCP_WIN_SCPSYS     = 5,
	KLEE_SCP_WIN_SRAM       = 6,
	KLEE_SCP_WIN_COUNT      = 7,
};

enum klee_scp_state {
	KLEE_SCP_STATE_UNMAPPED         = 0,
	KLEE_SCP_STATE_BUS_FAULT_FF     = 1,
	KLEE_SCP_STATE_POWER_OFF        = 2,
	KLEE_SCP_STATE_HALTED           = 3,
	KLEE_SCP_STATE_GATED            = 4,
	KLEE_SCP_STATE_WDT_PENDING      = 5,
	KLEE_SCP_STATE_RUNNING          = 6,
};

struct klee_scp_ro_ops {
	void *ctx;
	uint32_t (*read32)(void *ctx, enum klee_scp_mmio_win win, uint32_t offset);
};

struct klee_scp_core_snapshot {
	uint32_t sw_rstn_set;
	uint32_t status;
	uint32_t wdt_irq;
	uint32_t mon_pc;
	uint32_t mon_lr;
	uint32_t mon_sp;
	uint32_t mon_pc_latch;
	uint32_t gpr_reboot;
	uint32_t dram_resv_addr;
	uint32_t dram_resv_size;
	uint32_t expected_freq;
	uint32_t current_freq;
	bool     dram_addr_in_window;
	enum klee_scp_state state;
};

struct klee_scp_probe_report {
	uint32_t clk_sw_sel;
	uint32_t clk_enable;
	uint32_t clk_safe_ack;
	uint32_t clk_power_status;
	uint32_t clk_l1_sram_pd;
	uint32_t clk_cpu0_sram_pd;
	uint32_t clk_cpu1_sram_pd;
	uint32_t cfg_to_spm;
	uint32_t cfg_gipc_in_set;
	uint32_t scpsys_infra_irq_sta;
	bool     has_core1;
	bool     has_scpsys;
	bool     has_sram;
	bool     sram_region_valid;
	bool     pc_progressed;
	struct klee_scp_core_snapshot core0;
	struct klee_scp_core_snapshot core1;
	struct klee_scp_region_info   region_info;
	enum klee_scp_state overall_state;
};

static inline bool
klee_scp_dram_addr_valid(uint32_t addr, uint32_t size)
{
	uint64_t end;

	if (size == 0 || addr < KLEE_SCP_DRAM_REMAP_MIN || addr > KLEE_SCP_DRAM_REMAP_MAX) {
		return false;
	}
	end = (uint64_t)addr + (uint64_t)size;
	return end > (uint64_t)addr && end <= (KLEE_SCP_DRAM_REMAP_MAX + 1ULL);
}

static inline enum klee_scp_state
klee_scp_classify_core(const struct klee_scp_core_snapshot *c)
{
	if (c->status == 0xffffffffu || c->mon_pc == 0xffffffffu ||
	    c->wdt_irq == 0xffffffffu) {
		return KLEE_SCP_STATE_BUS_FAULT_FF;
	}
	if (c->status == 0u && c->mon_pc == 0u && c->mon_lr == 0u && c->mon_sp == 0u &&
	    c->current_freq == 0u && c->dram_resv_addr == 0u) {
		return KLEE_SCP_STATE_POWER_OFF;
	}
	if ((c->wdt_irq & KLEE_SCP_WDT_IRQ_BIT) != 0u) {
		return KLEE_SCP_STATE_WDT_PENDING;
	}
	if ((c->status & KLEE_SCP_CORE_HALT_BIT) != 0u) {
		return KLEE_SCP_STATE_HALTED;
	}
	if ((c->status & KLEE_SCP_CORE_GATED_BIT) != 0u) {
		return KLEE_SCP_STATE_GATED;
	}
	if (c->mon_pc == 0u) {
		return KLEE_SCP_STATE_POWER_OFF;
	}
	return KLEE_SCP_STATE_RUNNING;
}

static inline void
klee_scp_read_core_ro(const struct klee_scp_ro_ops *ops, enum klee_scp_mmio_win win,
    struct klee_scp_core_snapshot *out, bool is_core0)
{
	memset(out, 0, sizeof(*out));
	out->sw_rstn_set  = ops->read32(ops->ctx, win, KLEE_SCP_CORE_SW_RSTN_SET);
	out->status       = ops->read32(ops->ctx, win, KLEE_SCP_CORE_STATUS);
	out->wdt_irq      = ops->read32(ops->ctx, win, KLEE_SCP_CORE_WDT_IRQ);
	out->mon_pc       = ops->read32(ops->ctx, win, KLEE_SCP_CORE_MON_PC);
	out->mon_lr       = ops->read32(ops->ctx, win, KLEE_SCP_CORE_MON_LR);
	out->mon_sp       = ops->read32(ops->ctx, win, KLEE_SCP_CORE_MON_SP);
	out->mon_pc_latch = ops->read32(ops->ctx, win, KLEE_SCP_CORE_MON_PC_LATCH);
	out->gpr_reboot   = ops->read32(ops->ctx, win, KLEE_SCP_CORE_GPR_REBOOT);
	if (is_core0) {
		out->dram_resv_addr = ops->read32(ops->ctx, win, KLEE_SCP_CORE_DRAM_RESV_ADDR);
		out->dram_resv_size = ops->read32(ops->ctx, win, KLEE_SCP_CORE_DRAM_RESV_SIZE);
		out->expected_freq  = ops->read32(ops->ctx, win, KLEE_SCP_CORE_EXPECTED_FREQ);
		out->current_freq   = ops->read32(ops->ctx, win, KLEE_SCP_CORE_CURRENT_FREQ);
		out->dram_addr_in_window = klee_scp_dram_addr_valid(out->dram_resv_addr,
		    out->dram_resv_size);
	}
	out->state = klee_scp_classify_core(out);
}

/*
 * Strictly read-only SCP status probe. Reads clkreg/cfgreg/core0 (and optionally core1,
 * scpsys, and sram region_info). Never writes any register.
 */
static inline int
klee_scp_probe_ro(const struct klee_scp_ro_ops *ops, bool read_core1, bool read_scpsys,
    bool read_sram, struct klee_scp_probe_report *rep)
{
	uint32_t pc_sample2;

	if (ops == NULL || ops->read32 == NULL || rep == NULL) {
		return KLEE_SCP_ERR_ARG;
	}
	memset(rep, 0, sizeof(*rep));

	rep->clk_sw_sel       = ops->read32(ops->ctx, KLEE_SCP_WIN_CLKREG, KLEE_SCP_CLK_SW_SEL);
	rep->clk_enable       = ops->read32(ops->ctx, KLEE_SCP_WIN_CLKREG, KLEE_SCP_CLK_ENABLE);
	rep->clk_safe_ack     = ops->read32(ops->ctx, KLEE_SCP_WIN_CLKREG, KLEE_SCP_CLK_SAFE_ACK);
	rep->clk_l1_sram_pd   = ops->read32(ops->ctx, KLEE_SCP_WIN_CLKREG, KLEE_SCP_CLK_L1_SRAM_PD);
	rep->clk_cpu0_sram_pd = ops->read32(ops->ctx, KLEE_SCP_WIN_CLKREG, KLEE_SCP_CLK_CPU0_SRAM_PD);
	rep->clk_cpu1_sram_pd = ops->read32(ops->ctx, KLEE_SCP_WIN_CLKREG, KLEE_SCP_CLK_CPU1_SRAM_PD);
	rep->clk_power_status = ops->read32(ops->ctx, KLEE_SCP_WIN_CLKREG, KLEE_SCP_CLK_POWER_STATUS);

	rep->cfg_to_spm       = ops->read32(ops->ctx, KLEE_SCP_WIN_CFGREG, KLEE_SCP_CFG_TO_SPM_REG);
	rep->cfg_gipc_in_set  = ops->read32(ops->ctx, KLEE_SCP_WIN_CFGREG, KLEE_SCP_CFG_GIPC_IN_SET);

	klee_scp_read_core_ro(ops, KLEE_SCP_WIN_CORE0, &rep->core0, true);
	pc_sample2 = ops->read32(ops->ctx, KLEE_SCP_WIN_CORE0, KLEE_SCP_CORE_MON_PC);
	rep->pc_progressed = (rep->core0.state == KLEE_SCP_STATE_RUNNING &&
	    pc_sample2 != 0u && pc_sample2 != 0xffffffffu && pc_sample2 != rep->core0.mon_pc);

	if (read_core1) {
		rep->has_core1 = true;
		klee_scp_read_core_ro(ops, KLEE_SCP_WIN_CORE1, &rep->core1, false);
	}
	if (read_scpsys) {
		rep->has_scpsys = true;
		rep->scpsys_infra_irq_sta = ops->read32(ops->ctx, KLEE_SCP_WIN_SCPSYS,
		    KLEE_SCP_INFRA_IRQ_STA_OFS);
	}
	if (read_sram && (rep->core0.state == KLEE_SCP_STATE_RUNNING ||
	    rep->core0.state == KLEE_SCP_STATE_GATED ||
	    rep->core0.state == KLEE_SCP_STATE_HALTED)) {
		uint32_t words[sizeof(struct klee_scp_region_info) / 4u];
		uint32_t all_ff = 0xffffffffu;
		uint32_t any_nz = 0u;

		rep->has_sram = true;
		for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
			words[i] = ops->read32(ops->ctx, KLEE_SCP_WIN_SRAM,
			    KLEE_SCP_REGION_INFO_OFFSET + (uint32_t)(i * 4u));
			all_ff &= words[i];
			any_nz |= words[i];
		}
		memcpy(&rep->region_info, words, sizeof(rep->region_info));
		if (all_ff != 0xffffffffu && any_nz != 0u &&
		    rep->region_info.struct_size >= 28u &&
		    rep->region_info.struct_size <= 256u &&
		    (rep->region_info.ap_dram_size == 0u ||
		     klee_scp_dram_addr_valid(rep->region_info.ap_dram_start,
		         rep->region_info.ap_dram_size))) {
			rep->sram_region_valid = true;
		}
	}

	if (rep->clk_power_status == 0xffffffffu && rep->core0.state == KLEE_SCP_STATE_BUS_FAULT_FF) {
		rep->overall_state = KLEE_SCP_STATE_BUS_FAULT_FF;
	} else {
		rep->overall_state = rep->core0.state;
	}
	return KLEE_SCP_OK;
}

/* ============================================================================
 * Pure-C SCP Mailbox & Sensorhub IPI Framing Helpers
 * ============================================================================ */

struct klee_scp_mbox_pin {
	uint8_t  mbox;          /* 0..KLEE_SCP_MBOX_TOTAL-1 */
	uint8_t  pin_index;     /* 0..31 */
	uint16_t offset;        /* start slot (4-byte units), 0..63 */
	uint16_t msg_size;      /* length in slots (4-byte units), >= 1 */
};

struct klee_scp_mbox_ops {
	void *ctx;
	int      (*write_slot)(void *ctx, uint8_t mbox, uint16_t slot, uint32_t val);
	int      (*read_slot)(void *ctx, uint8_t mbox, uint16_t slot, uint32_t *val);
	int      (*set_irq)(void *ctx, uint8_t mbox, uint32_t mask);
	uint32_t (*read_irq)(void *ctx, uint8_t mbox);
	int      (*clr_irq)(void *ctx, uint8_t mbox, uint32_t mask);
	void     (*delay_us)(void *ctx, uint32_t us);   /* optional poll backoff */
};

static inline bool
klee_scp_mbox_pin_ok(const struct klee_scp_mbox_pin *p)
{
	if (p == NULL) {
		return false;
	}
	if (p->mbox >= KLEE_SCP_MBOX_TOTAL || p->pin_index >= 32u || p->msg_size == 0u) {
		return false;
	}
	if ((uint32_t)p->offset + (uint32_t)p->msg_size > KLEE_SCP_MBOX_SLOTS_64D) {
		return false;
	}
	return true;
}

static inline int
klee_scp_ipi_slots_for_bytes(size_t nbytes, uint16_t *out_slots)
{
	size_t slots;

	if (out_slots == NULL) {
		return KLEE_SCP_ERR_ARG;
	}
	if (nbytes > (size_t)KLEE_SCP_MBOX_SLOTS_64D * KLEE_SCP_MBOX_SLOT_SIZE) {
		return KLEE_SCP_ERR_OVERFLOW;
	}
	slots = (nbytes + KLEE_SCP_MBOX_SLOT_SIZE - 1u) / KLEE_SCP_MBOX_SLOT_SIZE;
	*out_slots = (uint16_t)slots;
	return KLEE_SCP_OK;
}

/*
 * Send a raw framed payload over a mailbox pin (slot-aligned, zero-padded tail).
 * Rejects busy pin, invalid pin geometry, or payload larger than pin->msg_size * 4.
 */
static inline int
klee_scp_mbox_send(const struct klee_scp_mbox_ops *ops, const struct klee_scp_mbox_pin *pin,
    const void *buf, size_t nbytes)
{
	const uint8_t *src = (const uint8_t *)buf;
	uint16_t slots = 0;
	uint32_t irq_mask;
	int rc;

	if (ops == NULL || ops->write_slot == NULL || ops->set_irq == NULL || ops->read_irq == NULL) {
		return KLEE_SCP_ERR_ARG;
	}
	if (!klee_scp_mbox_pin_ok(pin) || (nbytes > 0 && src == NULL)) {
		return KLEE_SCP_ERR_ARG;
	}
	rc = klee_scp_ipi_slots_for_bytes(nbytes, &slots);
	if (rc != KLEE_SCP_OK) {
		return rc;
	}
	if (slots > pin->msg_size) {
		return KLEE_SCP_ERR_OVERFLOW;
	}

	irq_mask = (1u << pin->pin_index);
	if ((ops->read_irq(ops->ctx, pin->mbox) & irq_mask) != 0u) {
		return KLEE_SCP_ERR_BUSY;
	}

	for (uint16_t i = 0; i < slots; i++) {
		uint32_t word = 0u;
		size_t off = (size_t)i * KLEE_SCP_MBOX_SLOT_SIZE;
		size_t rem = nbytes - off;
		size_t take = rem < KLEE_SCP_MBOX_SLOT_SIZE ? rem : KLEE_SCP_MBOX_SLOT_SIZE;

		memcpy(&word, src + off, take);
		rc = ops->write_slot(ops->ctx, pin->mbox, (uint16_t)(pin->offset + i), word);
		if (rc != KLEE_SCP_OK) {
			return KLEE_SCP_ERR_IO;
		}
	}
	/* Ensure all mailbox payload slots are visible before raising the door-bell IRQ. */
	klee_scp_io_wmb();
	rc = ops->set_irq(ops->ctx, pin->mbox, irq_mask);
	return rc == KLEE_SCP_OK ? KLEE_SCP_OK : KLEE_SCP_ERR_IO;
}

/*
 * Receive a payload from a mailbox pin if its IRQ bit is set.
 * Returns number of bytes copied on success (<= cap), 0 if no message pending, or < 0 on error.
 */
static inline int
klee_scp_mbox_recv(const struct klee_scp_mbox_ops *ops, const struct klee_scp_mbox_pin *pin,
    void *buf, size_t cap)
{
	uint8_t *dst = (uint8_t *)buf;
	uint32_t irq_mask;
	size_t pin_bytes;

	if (ops == NULL || ops->read_slot == NULL || ops->read_irq == NULL || ops->clr_irq == NULL ||
	    dst == NULL) {
		return KLEE_SCP_ERR_ARG;
	}
	if (!klee_scp_mbox_pin_ok(pin)) {
		return KLEE_SCP_ERR_ARG;
	}
	pin_bytes = (size_t)pin->msg_size * KLEE_SCP_MBOX_SLOT_SIZE;
	if (cap < pin_bytes) {
		return KLEE_SCP_ERR_NOMEM;
	}

	irq_mask = (1u << pin->pin_index);
	if ((ops->read_irq(ops->ctx, pin->mbox) & irq_mask) == 0u) {
		return 0;
	}
	/* Order IRQ status observation before reading mailbox payload slots. */
	klee_scp_io_rmb();

	for (uint16_t i = 0; i < pin->msg_size; i++) {
		uint32_t word = 0u;
		int rc = ops->read_slot(ops->ctx, pin->mbox, (uint16_t)(pin->offset + i), &word);
		if (rc != KLEE_SCP_OK) {
			return KLEE_SCP_ERR_IO;
		}
		memcpy(dst + (size_t)i * KLEE_SCP_MBOX_SLOT_SIZE, &word, KLEE_SCP_MBOX_SLOT_SIZE);
	}
	/* Ensure payload reads complete before acknowledging/clearing the IRQ bit. */
	klee_scp_io_rmb();
	if (ops->clr_irq(ops->ctx, pin->mbox, irq_mask) != KLEE_SCP_OK) {
		return KLEE_SCP_ERR_IO;
	}
	return (int)pin_bytes;
}

/* ============================================================================
 * Sensorhub Control/ACK & Notify Codec (sensor_comm.c)
 * ============================================================================ */

static inline int
klee_scp_ctrl_pack(uint8_t seq, uint8_t sensor_type, uint8_t cmd,
    const void *payload, uint8_t payload_len, uint8_t *out_buf, size_t out_cap,
    size_t *out_wire_len)
{
	struct klee_sens_comm_ctrl_hdr hdr;
	size_t raw_len, padded_len;
	const size_t max_bytes = KLEE_SCP_PIN_OUT_SZ_SENS_CTRL * KLEE_SCP_MBOX_SLOT_SIZE;

	if (out_buf == NULL || out_wire_len == NULL) {
		return KLEE_SCP_ERR_ARG;
	}
	if (cmd >= KLEE_SENS_CTRL_MAX || sensor_type >= KLEE_SENSOR_TYPE_MAX) {
		return KLEE_SCP_ERR_ARG;
	}
	if (payload_len > 0 && payload == NULL) {
		return KLEE_SCP_ERR_ARG;
	}
	raw_len = sizeof(hdr) + (size_t)payload_len;
	if (raw_len > max_bytes) {
		return KLEE_SCP_ERR_OVERFLOW;
	}
	padded_len = (raw_len + KLEE_SCP_MBOX_SLOT_SIZE - 1u) &
	    ~(size_t)(KLEE_SCP_MBOX_SLOT_SIZE - 1u);
	if (padded_len > out_cap) {
		return KLEE_SCP_ERR_NOMEM;
	}

	memset(&hdr, 0, sizeof(hdr));
	hdr.sequence    = seq;
	hdr.sensor_type = sensor_type;
	hdr.command     = cmd;
	hdr.length      = payload_len;
	hdr.crc8        = klee_scp_tiny_crc8((const uint8_t *)&hdr,
	    offsetof(struct klee_sens_comm_ctrl_hdr, crc8));

	memset(out_buf, 0, padded_len);
	memcpy(out_buf, &hdr, sizeof(hdr));
	if (payload_len > 0) {
		memcpy(out_buf + sizeof(hdr), payload, payload_len);
	}
	*out_wire_len = padded_len;
	return KLEE_SCP_OK;
}

static inline int
klee_scp_ctrl_validate_ack(uint8_t expect_seq, uint8_t expect_type, uint8_t expect_cmd,
    const uint8_t *rx_buf, size_t rx_len, struct klee_sens_comm_ack *out_ack)
{
	struct klee_sens_comm_ack ack;
	uint8_t crc;

	if (rx_buf == NULL || rx_len != sizeof(ack)) {
		return KLEE_SCP_ERR_BADMSG;
	}
	memcpy(&ack, rx_buf, sizeof(ack));
	crc = klee_scp_tiny_crc8((const uint8_t *)&ack,
	    offsetof(struct klee_sens_comm_ack, crc8));
	if (ack.crc8 != crc) {
		return KLEE_SCP_ERR_BADMSG;
	}
	if (out_ack != NULL) {
		*out_ack = ack;
	}
	if (ack.sequence != expect_seq) {
		return KLEE_SCP_ERR_ILSEQ;
	}
	if (ack.sensor_type != expect_type || ack.command != expect_cmd) {
		return KLEE_SCP_ERR_PROTO;
	}
	if (ack.ret_val < 0) {
		return KLEE_SCP_ERR_REMOTEIO;
	}
	return KLEE_SCP_OK;
}

static inline int
klee_scp_ctrl_transact(const struct klee_scp_mbox_ops *ops,
    const struct klee_scp_mbox_pin *tx_pin, const struct klee_scp_mbox_pin *rx_pin,
    uint8_t *seq_io, uint8_t sensor_type, uint8_t cmd,
    const void *payload, uint8_t payload_len, uint32_t max_polls,
    struct klee_sens_comm_ack *out_ack)
{
	uint8_t tx_buf[KLEE_SCP_PIN_OUT_SZ_SENS_CTRL * KLEE_SCP_MBOX_SLOT_SIZE];
	uint8_t rx_buf[KLEE_SCP_PIN_IN_SZ_SENS_CTRL * KLEE_SCP_MBOX_SLOT_SIZE];
	size_t wire_len = 0;
	uint8_t seq;
	int rc;

	if (seq_io == NULL || max_polls == 0u) {
		return KLEE_SCP_ERR_ARG;
	}
	seq = *seq_io;
	rc = klee_scp_ctrl_pack(seq, sensor_type, cmd, payload, payload_len,
	    tx_buf, sizeof(tx_buf), &wire_len);
	if (rc != KLEE_SCP_OK) {
		return rc;
	}
	rc = klee_scp_mbox_send(ops, tx_pin, tx_buf, wire_len);
	if (rc != KLEE_SCP_OK) {
		return rc;
	}

	/* Match sensor_comm.c:66-72: advance sequence once TX succeeded */
	*seq_io = (uint8_t)(seq + 1u);

	bool saw_stale_seq = false;

	for (uint32_t poll = 0; poll < max_polls; poll++) {
		rc = klee_scp_mbox_recv(ops, rx_pin, rx_buf, sizeof(rx_buf));
		if (rc < 0) {
			return rc;
		}
		if (rc > 0) {
			int vrc = klee_scp_ctrl_validate_ack(seq, sensor_type, cmd,
			    rx_buf, (size_t)rc, out_ack);
			if (vrc == KLEE_SCP_ERR_ILSEQ) {
				/* Discard stale ACK and keep polling until max_polls. */
				saw_stale_seq = true;
			} else {
				return vrc;
			}
		}
		if (ops->delay_us != NULL && poll + 1u < max_polls) {
			ops->delay_us(ops->ctx, 100u);
		}
	}
	return saw_stale_seq ? KLEE_SCP_ERR_ILSEQ : KLEE_SCP_ERR_TIMEOUT;
}

static inline int
klee_scp_notify_pack(uint8_t seq, uint8_t sensor_type, uint8_t cmd,
    const void *payload, uint8_t payload_len, struct klee_sens_comm_notify *out)
{
	if (out == NULL || cmd >= KLEE_SENS_NOTIFY_MAX || sensor_type >= KLEE_SENSOR_TYPE_MAX) {
		return KLEE_SCP_ERR_ARG;
	}
	if (payload_len > sizeof(out->value) || (payload_len > 0 && payload == NULL)) {
		return KLEE_SCP_ERR_OVERFLOW;
	}
	memset(out, 0, sizeof(*out));
	out->sequence    = seq;
	out->sensor_type = sensor_type;
	out->command     = cmd;
	out->length      = payload_len;
	out->crc8        = klee_scp_tiny_crc8((const uint8_t *)out,
	    offsetof(struct klee_sens_comm_notify, crc8));
	if (payload_len > 0) {
		memcpy(out->value, payload, payload_len);
	}
	return KLEE_SCP_OK;
}

static inline int
klee_scp_notify_decode(const uint8_t *raw, size_t len, struct klee_sens_comm_notify *out)
{
	struct klee_sens_comm_notify n;
	uint8_t crc;

	if (raw == NULL || out == NULL || len != sizeof(n)) {
		return KLEE_SCP_ERR_BADMSG;
	}
	memcpy(&n, raw, sizeof(n));
	crc = klee_scp_tiny_crc8((const uint8_t *)&n,
	    offsetof(struct klee_sens_comm_notify, crc8));
	if (n.crc8 != crc) {
		return KLEE_SCP_ERR_BADMSG;
	}
	if (n.command >= KLEE_SENS_NOTIFY_MAX || n.length > sizeof(n.value)) {
		return KLEE_SCP_ERR_BADMSG;
	}
	*out = n;
	return KLEE_SCP_OK;
}

static inline int
klee_scp_data_notify_decode(const struct klee_sens_comm_notify *n,
    struct klee_sens_data_notify *out)
{
	if (n == NULL || out == NULL) {
		return KLEE_SCP_ERR_ARG;
	}
	if (n->command != KLEE_SENS_NOTIFY_DATA &&
	    n->command != KLEE_SENS_NOTIFY_FULL &&
	    n->command != KLEE_SENS_NOTIFY_SUPER_DATA &&
	    n->command != KLEE_SENS_NOTIFY_SUPER_FULL) {
		return KLEE_SCP_ERR_PROTO;
	}
	if (n->length != sizeof(*out)) {
		return KLEE_SCP_ERR_BADMSG;
	}
	memcpy(out, n->value, sizeof(*out));
	if (out->write_position < 0) {
		return KLEE_SCP_ERR_BADMSG;
	}
	return KLEE_SCP_OK;
}

/* ============================================================================
 * Share-Memory Ring-Buffer Reader (share_memory.c:149-197)
 * ============================================================================ */

static inline int
klee_scp_shm_read_items(const struct klee_shm_ring_hdr *hdr, uint32_t *rp_io,
    uint32_t wp, const uint8_t *ring_bytes, size_t ring_cap,
    uint32_t expected_item_size, void *out_items, size_t max_items, size_t *out_count)
{
	uint32_t rp, buf_sz, first, second, avail, want, to_read;
	uint8_t *dst = (uint8_t *)out_items;

	if (hdr == NULL || rp_io == NULL || ring_bytes == NULL || out_items == NULL ||
	    out_count == NULL || expected_item_size == 0u) {
		return KLEE_SCP_ERR_ARG;
	}
	*out_count = 0;

	buf_sz = hdr->buffer_size;
	if (hdr->item_size != expected_item_size) {
		return KLEE_SCP_ERR_IO;
	}
	if (expected_item_size > buf_sz / 2u || buf_sz > ring_cap ||
	    (buf_sz % expected_item_size) != 0u) {
		return KLEE_SCP_ERR_BADMSG;
	}
	rp = *rp_io;
	if (rp >= buf_sz || wp >= buf_sz ||
	    (rp % expected_item_size) != 0u || (wp % expected_item_size) != 0u) {
		return KLEE_SCP_ERR_BADMSG;
	}
	if (rp == wp || max_items == 0u) {
		return KLEE_SCP_OK;
	}

	if (wp > rp) {
		first = wp - rp;
		second = 0u;
	} else {
		first = buf_sz - rp;
		second = wp;
	}
	avail = first + second;
	if (max_items > (size_t)buf_sz / expected_item_size) {
		want = avail;
	} else {
		want = (uint32_t)(max_items * (size_t)expected_item_size);
	}
	to_read = want < avail ? want : avail;
	if (to_read < first) {
		first = to_read;
		second = 0u;
	} else {
		second = to_read - first;
	}

	/* Order producer wp observation before reading shared-memory ring payload. */
	klee_scp_io_rmb();
	memcpy(dst, ring_bytes + rp, first);
	if (second > 0u) {
		memcpy(dst + first, ring_bytes, second);
	}
	/* Ensure ring copies complete before advancing rp. */
	klee_scp_io_rmb();
	*rp_io = (rp + to_read) % buf_sz;
	klee_scp_io_wmb();
	*out_count = to_read / expected_item_size;
	return KLEE_SCP_OK;
}

/* ============================================================================
 * Sensorhub Event Decoder & sensors_core.h / sensor_axes_core.h Glue
 * ============================================================================ */

struct klee_sensor_decoded {
	uint8_t  sensor_type;
	uint8_t  action;
	uint8_t  accuracy;
	uint8_t  valid_axes;    /* 1 (scalar) or 3 (vector) */
	uint32_t gain_used;
	int64_t  timestamp_ns;
	int32_t  raw[6];
	int32_t  darwin_val[3]; /* ACCEL: milli-g; GYRO: milli-rad/s; MAG: milli-uT;
				 * PRESS: Pa; LIGHT: lux; PROX: cm */
	int32_t  aux_milli;     /* PRESS: milli-hPa; LIGHT: milli-lux; PROX: milli-cm */
	bool     prox_near;     /* PROX convenience: true when raw[0] == 0 */
};

/* Overflow-safe 64-bit signed multiply-divide rounding halves away from zero. */
static inline int
klee_scp_scale_i64_to_i32(int64_t val, int64_t num, int64_t den, int32_t *out)
{
	int64_t prod, half, res;

	if (out == NULL || den <= 0) {
		return KLEE_SCP_ERR_ARG;
	}
	if (num != 0 && (val > INT64_MAX / (num < 0 ? -num : num) ||
	    val < INT64_MIN / (num < 0 ? -num : num))) {
		return KLEE_SCP_ERR_OVERFLOW;
	}
	prod = val * num;
	half = (prod < 0 ? -den : den) / 2;
	if ((prod >= 0 && prod > INT64_MAX - half) || (prod < 0 && prod < INT64_MIN - half)) {
		return KLEE_SCP_ERR_OVERFLOW;
	}
	res = (prod + half) / den;
	if (res > INT32_MAX || res < INT32_MIN) {
		return KLEE_SCP_ERR_OVERFLOW;
	}
	*out = (int32_t)res;
	return KLEE_SCP_OK;
}

/*
 * Standard gravity is 9.80665 m/s^2 = 980665 / 100000 m/s^2.
 * For Android accel integer units (m/s^2 * gain):
 *   milli-g = raw * 1000 / (gain * 9.80665) = raw * 100000000 / (gain * 980665)
 * Reduces by GCD=5 to num=20000000, den=gain*196133.
 */
static inline struct sensor_scale
klee_sensor_accel_scale_for_gain(uint32_t gain)
{
	/* For typical gain=1000: num=20000, den=196133 (exact!). */
	if (gain == 1000u) {
		return (struct sensor_scale){ 20000, 196133 };
	}
	if (gain == 0u || gain > (uint32_t)(INT32_MAX / 196133u)) {
		return (struct sensor_scale){ 0, 0 };
	}
	return (struct sensor_scale){ 20000000, (int32_t)(gain * 196133u) };
}

static inline struct sensor_scale
klee_sensor_gyro_scale_for_gain(uint32_t gain)
{
	if (gain == 1000000u) {
		return (struct sensor_scale){ 1, 1000 };
	}
	if (gain == 0u || gain > (uint32_t)INT32_MAX) {
		return (struct sensor_scale){ 0, 0 };
	}
	return (struct sensor_scale){ 1000, (int32_t)gain };
}

static inline struct sensor_scale
klee_sensor_mag_scale_for_gain(uint32_t gain)
{
	if (gain == 100u) {
		return (struct sensor_scale){ 10, 1 };
	}
	if (gain == 0u || gain > (uint32_t)INT32_MAX) {
		return (struct sensor_scale){ 0, 0 };
	}
	return (struct sensor_scale){ 1000, (int32_t)gain };
}

/*
 * Decode one `share_mem_data` item (with optional `sensor_mount` for 3-axis sensors).
 * If `mount` is NULL, identity axes {0,1,2} / {+1,+1,+1} are used.
 * Note: Android ACCEL reports specific force (+1g up); Darwin orientation_core.h expects
 * gravity (-1g down), so board accel mounts normally negate all three axes (det = -1),
 * matching sensor_axes_core.h:sensor_gyro_mount().
 */
static inline int
klee_sensor_decode_shm_data(const struct klee_shm_data *pkt, uint32_t gain,
    const struct sensor_mount *mount, int64_t timesync_offset_ns,
    struct klee_sensor_decoded *out)
{
	struct sensor_mount id_mount = { { 0, 1, 2 }, { 1, 1, 1 } };
	const struct sensor_mount *m = (mount != NULL) ? mount : &id_mount;
	int rc;

	if (pkt == NULL || out == NULL || gain == 0u) {
		return KLEE_SCP_ERR_ARG;
	}
	if (pkt->sensor_type == KLEE_SENSOR_INVALID || pkt->sensor_type >= KLEE_SENSOR_TYPE_MAX) {
		return KLEE_SCP_ERR_UNKNOWN_SENSOR;
	}
	if (pkt->action >= KLEE_SENSOR_ACTION_MAX) {
		return KLEE_SCP_ERR_BADMSG;
	}
	if (pkt->accuracy > KLEE_SENSOR_ACCURACY_HIGH) {
		return KLEE_SCP_ERR_BADMSG;
	}
	if (mount != NULL && !sensor_mount_ok(mount)) {
		return KLEE_SCP_ERR_ARG;
	}

	memset(out, 0, sizeof(*out));
	out->sensor_type  = pkt->sensor_type;
	out->action       = pkt->action;
	out->accuracy     = pkt->accuracy;
	out->gain_used    = gain;
	if (__builtin_add_overflow(pkt->timestamp, timesync_offset_ns, &out->timestamp_ns)) {
		return KLEE_SCP_ERR_OVERFLOW;
	}
	for (int i = 0; i < 6; i++) {
		out->raw[i] = pkt->value[i];
	}

	if (pkt->action != KLEE_SENSOR_ACTION_DATA) {
		return KLEE_SCP_OK;
	}

	switch (pkt->sensor_type) {
	case KLEE_SENSOR_ACCELEROMETER:
		out->valid_axes = 3u;
		for (int i = 0; i < 3; i++) {
			int64_t signed_raw = (int64_t)m->sign[i] * pkt->value[m->axis[i]];
			rc = klee_scp_scale_i64_to_i32(signed_raw, 20000000LL,
			    (int64_t)gain * 196133LL, &out->darwin_val[i]);
			if (rc != KLEE_SCP_OK) {
				return rc;
			}
		}
		return KLEE_SCP_OK;

	case KLEE_SENSOR_GYROSCOPE:
		out->valid_axes = 3u;
		for (int i = 0; i < 3; i++) {
			int64_t signed_raw = (int64_t)m->sign[i] * pkt->value[m->axis[i]];
			rc = klee_scp_scale_i64_to_i32(signed_raw, 1000LL, (int64_t)gain,
			    &out->darwin_val[i]);
			if (rc != KLEE_SCP_OK) {
				return rc;
			}
		}
		return KLEE_SCP_OK;

	case KLEE_SENSOR_MAGNETIC_FIELD:
		out->valid_axes = 3u;
		for (int i = 0; i < 3; i++) {
			int64_t signed_raw = (int64_t)m->sign[i] * pkt->value[m->axis[i]];
			rc = klee_scp_scale_i64_to_i32(signed_raw, 1000LL, (int64_t)gain,
			    &out->darwin_val[i]);
			if (rc != KLEE_SCP_OK) {
				return rc;
			}
		}
		return KLEE_SCP_OK;

	case KLEE_SENSOR_PRESSURE:
		out->valid_axes = 1u;
		rc = klee_scp_scale_i64_to_i32((int64_t)pkt->value[0], 100LL, (int64_t)gain,
		    &out->darwin_val[0]);
		if (rc != KLEE_SCP_OK) {
			return rc;
		}
		rc = klee_scp_scale_i64_to_i32((int64_t)pkt->value[0], 1000LL, (int64_t)gain,
		    &out->aux_milli);
		return rc;

	case KLEE_SENSOR_LIGHT:
		out->valid_axes = 1u;
		rc = klee_scp_scale_i64_to_i32((int64_t)pkt->value[0], 1LL, (int64_t)gain,
		    &out->darwin_val[0]);
		if (rc != KLEE_SCP_OK) {
			return rc;
		}
		rc = klee_scp_scale_i64_to_i32((int64_t)pkt->value[0], 1000LL, (int64_t)gain,
		    &out->aux_milli);
		return rc;

	case KLEE_SENSOR_PROXIMITY:
		out->valid_axes = 1u;
		rc = klee_scp_scale_i64_to_i32((int64_t)pkt->value[0], 1LL, (int64_t)gain,
		    &out->darwin_val[0]);
		if (rc != KLEE_SCP_OK) {
			return rc;
		}
		rc = klee_scp_scale_i64_to_i32((int64_t)pkt->value[0], 1000LL, (int64_t)gain,
		    &out->aux_milli);
		if (rc != KLEE_SCP_OK) {
			return rc;
		}
		out->prox_near = (pkt->value[0] == 0);
		return KLEE_SCP_OK;

	default:
		return KLEE_SCP_ERR_UNKNOWN_SENSOR;
	}
}

/*
 * Feed a decoded accelerometer sample directly into `sensors_core.h` / `orientation_core.h`.
 * Uses `sensors_accel_raw()` with `scale = {1, 1}` if `dec` is already scaled, or callers
 * can call `sensors_accel_raw()` directly with raw `pkt->value[0..2]` and
 * `klee_sensor_accel_scale_for_gain(gain)`.
 */
static inline int
klee_sensor_feed_accel_orient(struct sensors_accel *accel, const struct klee_shm_data *pkt,
    uint32_t gain)
{
	struct sensor_scale sc;

	if (accel == NULL || pkt == NULL ||
	    pkt->sensor_type != KLEE_SENSOR_ACCELEROMETER ||
	    pkt->action != KLEE_SENSOR_ACTION_DATA) {
		return KLEE_SCP_ERR_ARG;
	}
	sc = klee_sensor_accel_scale_for_gain(gain);
	if (sc.den <= 0 || !sensor_mount_ok(&accel->mount)) {
		return KLEE_SCP_ERR_ARG;
	}
	accel->scale = sc;
	return sensors_accel_raw(accel, pkt->value[0], pkt->value[1], pkt->value[2]);
}

/* ============================================================================
 * XNU Kernel Entry Points (boot-arg gated, OFF by default)
 * ============================================================================ */

#if defined(KERNEL) || defined(XNU_KERNEL_PRIVATE)

#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>

#include "board.h"
#include "log.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

struct klee_scp_xnu_ctx {
	vm_offset_t win[KLEE_SCP_WIN_COUNT];
};

static inline uint32_t
klee_scp_xnu_read32(void *ctx, enum klee_scp_mmio_win win, uint32_t offset)
{
	const struct klee_scp_xnu_ctx *c = (const struct klee_scp_xnu_ctx *)ctx;

	if (c == NULL || (unsigned)win >= KLEE_SCP_WIN_COUNT || c->win[win] == 0) {
		return 0xffffffffu;
	}
	return *(volatile uint32_t *)(c->win[win] + offset);
}

static inline void
darwin_mt6899_scp_probe(void)
{
	uint32_t level = 0;
	struct klee_scp_xnu_ctx ctx;
	struct klee_scp_ro_ops ops;
	struct klee_scp_probe_report rep;

	if (darwin_board() == NULL || darwin_board()->soc == NULL ||
	    strcmp(darwin_board()->soc, "mt6899") != 0) {
		return;
	}
	if (!PE_parse_boot_argn("klee_scp", &level, sizeof(level)) || level == 0) {
		return;
	}

	memset(&ctx, 0, sizeof(ctx));
	ctx.win[KLEE_SCP_WIN_CLKREG] = ml_io_map((vm_offset_t)KLEE_SCP_CLKREG_PHYS,
	    (vm_size_t)KLEE_SCP_CLKREG_SIZE);
	ctx.win[KLEE_SCP_WIN_CFGREG] = ml_io_map((vm_offset_t)KLEE_SCP_CFGREG_PHYS,
	    (vm_size_t)KLEE_SCP_CFGREG_SIZE);
	ctx.win[KLEE_SCP_WIN_CORE0] = ml_io_map((vm_offset_t)KLEE_SCP_CORE0_PHYS,
	    (vm_size_t)KLEE_SCP_CORE0_SIZE);
	ctx.win[KLEE_SCP_WIN_CORE1] = ml_io_map((vm_offset_t)KLEE_SCP_CORE1_PHYS,
	    (vm_size_t)KLEE_SCP_CORE1_SIZE);
	ctx.win[KLEE_SCP_WIN_SCPSYS] = ml_io_map((vm_offset_t)KLEE_SCP_SCPSYS_PHYS,
	    (vm_size_t)KLEE_SCP_SCPSYS_SIZE);
	if (level >= 2u) {
		ctx.win[KLEE_SCP_WIN_SRAM] = ml_io_map((vm_offset_t)KLEE_SCP_SRAM_PHYS, 0x1000u);
	}

	ops.ctx = &ctx;
	ops.read32 = klee_scp_xnu_read32;
	if (klee_scp_probe_ro(&ops, ctx.win[KLEE_SCP_WIN_CORE1] != 0,
	    ctx.win[KLEE_SCP_WIN_SCPSYS] != 0,
	    level >= 2u && ctx.win[KLEE_SCP_WIN_SRAM] != 0, &rep) != KLEE_SCP_OK) {
		darwin_say("scp: mt6899: probe failed\n");
		return;
	}

	darwin_say("scp: mt6899: RO probe (level=%u) state=%u pc=%#x (prog=%d) status=%#x wdt=%#x "
	    "clk_en=%#x pwr=%#x dram=%#x+%#x (ok=%d) freq=%u/%u\n",
	    level, (unsigned)rep.overall_state, rep.core0.mon_pc, (int)rep.pc_progressed,
	    rep.core0.status, rep.core0.wdt_irq, rep.clk_enable, rep.clk_power_status,
	    rep.core0.dram_resv_addr, rep.core0.dram_resv_size,
	    (int)rep.core0.dram_addr_in_window, rep.core0.current_freq, rep.core0.expected_freq);
	if (rep.has_sram) {
		darwin_say("scp: mt6899: sram region_info valid=%d sz=%u dram=%#x+%#x fw=%#x+%#x\n",
		    (int)rep.sram_region_valid, rep.region_info.struct_size,
		    rep.region_info.ap_dram_start, rep.region_info.ap_dram_size,
		    rep.region_info.ap_firmware_start, rep.region_info.ap_firmware_size);
	}
}

static inline void
darwin_mt6899_scp_quiesce(void)
{
}

static inline void
darwin_mt6899_sensors_init(void)
{
	uint32_t level = 0;

	if (darwin_board() == NULL || darwin_board()->soc == NULL ||
	    strcmp(darwin_board()->soc, "mt6899") != 0) {
		return;
	}
	if (!PE_parse_boot_argn("klee_sensors", &level, sizeof(level)) || level == 0) {
		return;
	}
	darwin_say("sensors: mt6899: klee_sensors=%u requested; live sensorhub IPI/DRAM binding "
	    "deferred until DT send/recv pin table, scp-mem-tbl, and scp_share map are verified\n",
	    level);
}

static inline void
darwin_mt6899_sensors_quiesce(void)
{
}

#endif /* KERNEL || XNU_KERNEL_PRIVATE */

#endif /* _DARWIN_MT6899_SCP_SENSORS_H */
