/*
 * MediaTek MT6899 (POCO X8 Pro / klee) Awinic AW86927 LRA haptic driver header.
 *
 * Verified against official klee MiCode vendor sources (bsp-klee-w-oss):
 *   - refs-micode/MTK_kernel_device_modules/drivers/input/misc/aw_haptic/aw86927.h
 *   - refs-micode/MTK_kernel_device_modules/drivers/input/misc/aw_haptic/aw86927.c
 *   - refs-micode/MTK_kernel_device_modules/drivers/input/misc/aw_haptic/aw_haptic.h
 *   - refs-micode/MTK_kernel_device_modules/drivers/input/misc/aw_haptic/aw_haptic.c
 *   - refs-micode/MTK_kernel_device_modules/drivers/input/misc/aw_haptic/aw_config.h
 *   - refs-micode/MTK_kernel_device_modules/drivers/i2c/busses/i2c-mt65xx.c
 *   - hakios-klee/docs/device-proc-iomem-full.txt (lines 78, 162: i2c@11d00000 + APDMA 0x11300200)
 *
 * Reuses design & semantics from xnu-12377-darwin/bsd/dev/board/haptic.c without modifying it:
 *   - /dev/darwin-haptic effect/tap/loop state semantics (HAPTIC_MAX_MS=1000, max gain 0x80)
 *   - Fault monitoring mask (SYSINT_FAULTS = 0xE6: BST_SCP|BST_OVP|UVL|OCD|OT)
 *   - Matching hook signatures: darwin_mt6899_haptic_{init,quiesce,pretend}()
 *
 * Parameterizes the MT65xx I2C v2 polled helper pattern from mt6899_mt6375_battery.h for
 * i2c@11d00000 (slave 0x5A, APDMA 0x11300200..0x1130027F) without modifying the battery header.
 *
 * Boot-arg gating (DISABLED by default — zero MMIO reads/writes unless explicitly enabled):
 *   klee_haptic=0       disabled (default)
 *   klee_haptic=1       strictly read-only chip-ID / qualify / status / standby probe
 *                       (does NOT read RC register SYSINT 0x02, avoiding clear-on-read side effect!)
 *   klee_haptic=2       full AW86927 init with klee DT params + safety checks + optional CONT trigger
 *   klee_haptic_rst=0|1 independent gate (default 0): when klee_haptic >= 1 && klee_haptic_rst == 1,
 *                       release gpio22(rst) HIGH via atomic DO0_SET (0x0104), wait 8 ms, probe,
 *                       and roll back to original state via DO0_CLR/DO0_SET if probe fails.
 *                       With klee_haptic=1, AW86927 I2C registers remain strictly read-only.
 *
 * Live klee DT facts (verified via read-only ADB / Phase 4 DT dump):
 *   - Input device: awinic_haptic (event4), bound to 0-005a -> 11d00000.i2c/i2c-0/0-005a
 *   - DT node: /proc/device-tree/soc/i2c@11d00000/aw8697_haptic@5a
 *   - compatible = "awinic,awinic_haptic", reg = 0x5a, status = ok
 *   - i2c@11d00000: clocks = <0x4e 0x01 0x56 0x26> ("main", "dma"), 400 kHz, SPI 564
 *   - APDMA range: 0x11300200..0x1130027f
 *   - pinctrl (mediatek,mt6899-pinctrl, phandle 0xba): base 0x10005000, size 0x100000
 *   - reset-gpio = phandle 0xba, pin 22 (0x16), flags 0
 *   - irq-gpio   = phandle 0xba, pin 21 (0x15), flags 0
 *   - Vendor blobs on Android /vendor/firmware/: aw8697_haptic.bin, aw8697_rtp_1.bin
 *     (NOT copied or committed into this repository)
 *
 * UNRESOLVED ITEMS (must be verified before enabling klee_haptic=2 on live hardware):
 *   1. i2c@11d00000 (I2C0) clock gating: infracfg_ao / imp_iic_wrap clock-gate register
 *      offset for MT6899 I2C0 (clocks <0x4e 0x01 0x56 0x26> main/dma) is not yet verified.
 *      The polled helper refuses to touch the controller if OFFSET_TIMING (0x20) reads
 *      0 or 0xffffffff (uninitialized, clock-gated, or bus fault).
 *   2. MT6899 I2C compat: i2c-mt65xx.c lists mt6897, mt6989, and mt6991 (mt_i2c_regs_v2,
 *      slave_addr_ver=1 -> OFFSET_SLAVE_ADDR1=0x94, fifo_size=16), but does not list
 *      mt6899 explicitly. Verify ch_offset_i2c, slave_addr_ver, and auto_restart live.
 *   3. GPIO pinmux offsets/values: pinctrl base (0x10005000, size 0x100000, phandle 0xba)
 *      and pins (reset=22, irq=21) are verified, but direction/output/mode register offsets
 *      for MT6899 are not yet wired. Hardware reset release relies on Android leaving the
 *      chip awake or a future GPIO ops callback.
 *   4. Firmware loading: aw8697_haptic.bin (RAM waveform library) and aw8697_rtp_1.bin are
 *      not in the repo; RAM playback requires supplying the validated blob from /fw at runtime.
 *   5. Live runtime chip ID readback: confirm 0x57:0x58 == 0x9270 and EFCFG6 (0x61) bit 7 == 1
 *      on live klee hardware using klee_haptic=1.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Notice: AW86927 register map, bitfields, and initialization sequence are derived from
 * official klee MiCode GPL-2.0 Linux sources listed above.
 */
#ifndef _DARWIN_MT6899_HAPTIC_H
#define _DARWIN_MT6899_HAPTIC_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifndef KLEE_HAPTIC_HOST_TEST
#include <kern/locks.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include "board.h"
#include "kernel.h"
#include "log.h"
#include "time.h"
#endif

/* --------------------------------------------------------------------------
 * klee platform / bus constants (verified from live Phase 4 DT)
 * -------------------------------------------------------------------------- */
#define KLEE_HAP_I2C_PHYS               0x11d00000ULL   /* 11d00000.i2c (i2c-0) */
#define KLEE_HAP_I2C_SIZE               0x1000u         /* 0x11d00000..0x11d00fff */
#define KLEE_HAP_I2C_FREQ_HZ            400000u         /* DT clock-frequency */
#define KLEE_HAP_I2C_SPI_IRQ            564u            /* DT GIC SPI interrupt */
#define KLEE_HAP_I2C_APDMA_PHYS         0x11300200ULL   /* APDMA for i2c@11d00000 */
#define KLEE_HAP_I2C_APDMA_SIZE         0x80u           /* 0x11300200..0x1130027f */
#define KLEE_HAP_SLAVE_ADDR             0x5au           /* 7-bit I2C address (aw86927.c:46) */
#define KLEE_HAP_PINCTRL_PHYS           0x10005000ULL   /* mediatek,mt6899-pinctrl (phandle 0xba) */
#define KLEE_HAP_PINCTRL_SIZE           0x00100000u     /* 1 MiB */
#define KLEE_HAP_GPIO_PHANDLE           0xbau           /* DT reset/irq-gpio controller phandle */
#define KLEE_HAP_RESET_GPIO_PIN         22u             /* DT 0x16 */
#define KLEE_HAP_IRQ_GPIO_PIN           21u             /* DT 0x15 */

/* Safety / haptic.c-compatible limits */
#define KLEE_HAP_MAX_PLAY_MS            1000u           /* HAPTIC_MAX_MS in haptic.c:236 */
#define KLEE_HAP_SAFE_MAX_GAIN          0x80u           /* Android nominal max gain (haptic.c) */
#define KLEE_HAP_COMP_MAX_GAIN          ((128u * 4000u) / 3000u) /* 170 (aw86927.c:1520) */
#define KLEE_HAP_STANDBY_POLL_MAX       40u             /* aw86927_haptic_stop:1694 */
#define KLEE_HAP_STANDBY_POLL_US        2000u           /* aw86927.c:267 */
#define KLEE_HAP_READ_ID_RETRIES        5u              /* AW_READ_CHIPID_RETRIES (aw_haptic.h:43) */
#define KLEE_HAP_SW_RESET_WAIT_US       2500u           /* awinic_sw_reset (aw_haptic.c:350) */
#define KLEE_HAP_HW_RESET_LOW_US        5000u           /* awinic_hw_reset (aw_haptic.c:387) */
#define KLEE_HAP_HW_RESET_WAIT_US       8000u           /* awinic_hw_reset (aw_haptic.c:390) */
#define KLEE_HAP_DET_WAIT_US            3500u           /* vbat/rl det wait (aw86927.c:1082) */

/* MT6899 gpio@10005000 offsets (verified in touch_spi.c:758-763, mt6899_connsys.h:162-165) */
#define KLEE_HAP_GPIO_DIR_BASE          0x0000u         /* stride 0x10 per 32 pins */
#define KLEE_HAP_GPIO_DO_BASE           0x0100u         /* stride 0x10 per 32 pins */
#define KLEE_HAP_GPIO_DI_BASE           0x0200u         /* stride 0x10 per 32 pins */
#define KLEE_HAP_GPIO_MODE_BASE         0x0300u         /* stride 0x10 per 8 pins, 4b/pin */
#define KLEE_HAP_GPIO_REG_SET           0x0004u         /* atomic W1S (touch_spi.c:762) */
#define KLEE_HAP_GPIO_REG_CLR           0x0008u         /* atomic W1C (touch_spi.c:763) */
#define KLEE_HAP_GPIO_DO0_SET           (KLEE_HAP_GPIO_DO_BASE + KLEE_HAP_GPIO_REG_SET) /* 0x0104u */
#define KLEE_HAP_GPIO_DO0_CLR           (KLEE_HAP_GPIO_DO_BASE + KLEE_HAP_GPIO_REG_CLR) /* 0x0108u */

/* --------------------------------------------------------------------------
 * MediaTek I2C v2 controller registers (i2c-mt65xx.c:243-273)
 * Distinct names from mt6899_mt6375_battery.h to allow co-inclusion in one TU.
 * -------------------------------------------------------------------------- */
#define KLEE_HAP_I2C_OFF_DATA_PORT      0x00u
#define KLEE_HAP_I2C_OFF_SLAVE_ADDR     0x04u           /* slave_addr_ver == 0 */
#define KLEE_HAP_I2C_OFF_INTR_MASK      0x08u
#define KLEE_HAP_I2C_OFF_INTR_STAT      0x0cu
#define KLEE_HAP_I2C_OFF_CONTROL        0x10u
#define KLEE_HAP_I2C_OFF_TRANSFER_LEN   0x14u
#define KLEE_HAP_I2C_OFF_TRANSAC_LEN    0x18u
#define KLEE_HAP_I2C_OFF_TIMING         0x20u
#define KLEE_HAP_I2C_OFF_START          0x24u
#define KLEE_HAP_I2C_OFF_LTIMING        0x2cu           /* OFFSET_LTIMING (i2c-mt65xx.c:256) */
#define KLEE_HAP_I2C_OFF_HS             0x30u           /* OFFSET_HS (i2c-mt65xx.c:257) */
#define KLEE_HAP_I2C_OFF_IO_CONFIG      0x34u           /* OFFSET_IO_CONFIG (i2c-mt65xx.c:258) */
#define KLEE_HAP_I2C_OFF_FIFO_ADDR_CLR  0x38u
#define KLEE_HAP_I2C_OFF_TRANS_LEN_AUX  0x44u
#define KLEE_HAP_I2C_OFF_CLOCK_DIV      0x48u           /* OFFSET_CLOCK_DIV (i2c-mt65xx.c:263) */
#define KLEE_HAP_I2C_OFF_SOFTRESET      0x50u           /* OFFSET_SOFTRESET (i2c-mt65xx.c:264) */
#define KLEE_HAP_I2C_OFF_SLAVE_ADDR1    0x94u           /* slave_addr_ver == 1 */
#define KLEE_HAP_I2C_OFF_DEBUGSTAT      0xe4u
#define KLEE_HAP_I2C_OFF_FIFO_STAT      0xf4u

#define KLEE_HAP_I2C_IO_OPEN_DRAIN      0x0003u         /* I2C_IO_CONFIG_OPEN_DRAIN (i2c-mt65xx.c:51) */
#define KLEE_HAP_I2C_SOFT_RST           0x01u           /* I2C_SOFT_RST (i2c-mt65xx.c:53) */

#define KLEE_HAP_I2C_INTR_TRANSAC_COMP  (1u << 0)
#define KLEE_HAP_I2C_INTR_ACKERR        (1u << 1)
#define KLEE_HAP_I2C_INTR_HS_NACKERR    (1u << 2)
#define KLEE_HAP_I2C_INTR_ARB_LOST      (1u << 3)
#define KLEE_HAP_I2C_INTR_RS_TRANSFER   (1u << 4)
#define KLEE_HAP_I2C_INTR_CONFERR       (1u << 9)
#define KLEE_HAP_I2C_INTR_ALL_CLR       (KLEE_HAP_I2C_INTR_CONFERR | \
	                                 KLEE_HAP_I2C_INTR_RS_TRANSFER | \
	                                 KLEE_HAP_I2C_INTR_ARB_LOST | \
	                                 KLEE_HAP_I2C_INTR_HS_NACKERR | \
	                                 KLEE_HAP_I2C_INTR_ACKERR | \
	                                 KLEE_HAP_I2C_INTR_TRANSAC_COMP)
#define KLEE_HAP_I2C_INTR_ERR_MASK      (KLEE_HAP_I2C_INTR_ACKERR | \
	                                 KLEE_HAP_I2C_INTR_HS_NACKERR | \
	                                 KLEE_HAP_I2C_INTR_ARB_LOST | \
	                                 KLEE_HAP_I2C_INTR_CONFERR)

#define KLEE_HAP_I2C_CTRL_RS            (1u << 1)
#define KLEE_HAP_I2C_CTRL_DMA_EN        (1u << 2)
#define KLEE_HAP_I2C_CTRL_CLK_EXT_EN    (1u << 3)
#define KLEE_HAP_I2C_CTRL_DIR_CHANGE    (1u << 4)
#define KLEE_HAP_I2C_CTRL_ACKERR_DET_EN (1u << 5)
#define KLEE_HAP_I2C_CTRL_DMAACK_EN     (1u << 8)
#define KLEE_HAP_I2C_CTRL_ASYNC_MODE    (1u << 9)

#define KLEE_HAP_I2C_START_TRANSAC      (1u << 0)
#define KLEE_HAP_I2C_START_RS_MUL_TRIG  (1u << 14)
#define KLEE_HAP_I2C_FIFO_CLR           0x01u
#define KLEE_HAP_I2C_FIFO_CLR_MCH       0x04u
#define KLEE_HAP_I2C_WRRD_TRANSAC_LEN   2u
#define KLEE_HAP_I2C_FIFO_SIZE          16u
#define KLEE_HAP_I2C_POLL_TIMEOUT_US    50000u

/* --------------------------------------------------------------------------
 * Error codes (negative POSIX-style values, self-contained for host tests)
 * -------------------------------------------------------------------------- */
#define KLEE_HAP_OK                     0
#define KLEE_HAP_ERR_ARG                (-1)
#define KLEE_HAP_ERR_IO                 (-2)
#define KLEE_HAP_ERR_TIMEOUT            (-3)
#define KLEE_HAP_ERR_NACK               (-4)
#define KLEE_HAP_ERR_NOT_READY          (-5)
#define KLEE_HAP_ERR_BAD_ID             (-6)
#define KLEE_HAP_ERR_UNQUALIFIED        (-7)
#define KLEE_HAP_ERR_FAULT              (-8)
#define KLEE_HAP_ERR_BAD_FW             (-9)
#define KLEE_HAP_ERR_RANGE              (-10)
#define KLEE_HAP_ERR_NO_GPIO            (-11)

/* --------------------------------------------------------------------------
 * AW86927 / AW8697 Chip IDs (aw_haptic.h:36-39, aw86927.h:363-364)
 * -------------------------------------------------------------------------- */
#define AW8697_CHIP_ID_VAL              0x97u           /* reg 0x00 (aw_haptic.c:422) */
#define AW86927_CHIP_ID_VAL             0x9270u         /* reg 0x57:0x58 (aw_haptic.c:434) */
#define AW86927_SW_RESET_VAL            0xaau           /* aw_haptic.c:349 */
#define AW86927_VBAT_REFER_MV           4000u           /* aw_haptic.h:40 */
#define AW86927_VBAT_MIN_MV             3000u           /* aw_haptic.h:41 */
#define AW86927_VBAT_MAX_MV             4500u           /* aw_haptic.h:42 */
#define AW86927_RAM_BASE_MAX            0x1fffu         /* RAMADDRH[4:0]:RAMADDRL[7:0] */
#define AW86927_RAM_SIZE_MAX            (128u * 1024u)  /* aw86927.c:3958 */

/* --------------------------------------------------------------------------
 * AW86927 register map (verified from aw86927.h:275-376)
 * -------------------------------------------------------------------------- */
#define AW86927_REG_RSTCFG              0x00u
#define AW86927_REG_SYSST               0x01u   /* RO */
#define AW86927_REG_SYSINT              0x02u   /* RC (clear-on-read!) */
#define AW86927_REG_SYSINTM             0x03u   /* RW (0=enabled, 1=masked) */
#define AW86927_REG_SYSST2              0x04u   /* RO */
#define AW86927_REG_SYSER               0x05u
#define AW86927_REG_PLAYCFG1            0x06u   /* [7] BST_MODE, [6:0] BST_VOUT_VREFSET */
#define AW86927_REG_PLAYCFG2            0x07u   /* [7:0] GAIN */
#define AW86927_REG_PLAYCFG3            0x08u   /* [4] AUTO_BST, [3] STOP_MODE, [2] BRK_EN, [1:0] PLAY_MODE */
#define AW86927_REG_PLAYCFG4            0x09u   /* [1] STOP_ON, [0] GO_ON */
#define AW86927_REG_WAVCFG1             0x0au   /* seq 1..8 = 0x0a..0x11 */
#define AW86927_REG_WAVCFG2             0x0bu
#define AW86927_REG_WAVCFG9             0x12u   /* loop 1..8 = 0x12..0x15 */
#define AW86927_REG_CONTCFG1            0x18u   /* [6] BRK_BST_MD, [5] EN_F0_DET, [1] SIN_MODE */
#define AW86927_REG_CONTCFG2            0x19u
#define AW86927_REG_CONTCFG3            0x1au   /* cont_drv_width */
#define AW86927_REG_CONTCFG4            0x1bu   /* cont_wait_num */
#define AW86927_REG_CONTCFG5            0x1cu   /* [7:4] BST_BRK_GAIN, [3:0] BRK_GAIN */
#define AW86927_REG_CONTCFG6            0x1du   /* [7] TRACK_EN, [6:0] DRV1_LVL */
#define AW86927_REG_CONTCFG7            0x1eu   /* [6:0] DRV2_LVL */
#define AW86927_REG_CONTCFG8            0x1fu   /* cont_drv1_time */
#define AW86927_REG_CONTCFG9            0x20u   /* cont_drv2_time */
#define AW86927_REG_CONTCFG10           0x21u   /* cont_brk_time */
#define AW86927_REG_CONTCFG11           0x22u   /* cont_track_margin */
#define AW86927_REG_CONTCFG13           0x24u   /* [7:4] TSET, [3:0] BEMF_SET */
#define AW86927_REG_CONTCFG14           0x25u   /* F_LRA_F0_H */
#define AW86927_REG_CONTCFG15           0x26u   /* F_LRA_F0_L */
#define AW86927_REG_CONTCFG16           0x27u   /* CONT_F0_H */
#define AW86927_REG_CONTCFG17           0x28u   /* CONT_F0_L */
#define AW86927_REG_RTPCFG1             0x2du   /* [6] TWORTP_EN, [4:0] BASE_ADDR_H */
#define AW86927_REG_RTPCFG2             0x2eu   /* BASE_ADDR_L */
#define AW86927_REG_RTPCFG3             0x2fu   /* [7:4] FIFO_AEH, [3:0] FIFO_AFH */
#define AW86927_REG_RTPCFG4             0x30u   /* FIFO_AEL */
#define AW86927_REG_RTPCFG5             0x31u   /* FIFO_AFL */
#define AW86927_REG_RTPDATA             0x32u   /* data port */
#define AW86927_REG_TRGCFG1             0x33u
#define AW86927_REG_TRGCFG4             0x36u
#define AW86927_REG_TRGCFG7             0x39u
#define AW86927_REG_TRGCFG8             0x3au
#define AW86927_REG_GLBRD5              0x3fu   /* [3:0] GLB_STATE */
#define AW86927_REG_RAMADDRH            0x40u   /* [4:0] RAMADDRH */
#define AW86927_REG_RAMADDRL            0x41u   /* [7:0] RAMADDRL */
#define AW86927_REG_RAMDATA             0x42u   /* data port */
#define AW86927_REG_SYSCTRL3            0x45u   /* [5] STANDBY, [2] EN_RAMINIT */
#define AW86927_REG_SYSCTRL4            0x46u   /* [6:5] WAVDAT_MODE, [4] INT_EDGE, [3] INT_MODE, [0] GAIN_BYPASS */
#define AW86927_REG_SYSCTRL5            0x47u   /* init val 0x5A */
#define AW86927_REG_PWMCFG1             0x48u   /* [7] PRC_EN, init val 0xA0 */
#define AW86927_REG_PWMCFG2             0x49u   /* [6] PRCT_MODE (0=valid, 1=invalid) */
#define AW86927_REG_PWMCFG3             0x4au   /* [7] PR_EN */
#define AW86927_REG_PWMCFG4             0x4bu
#define AW86927_REG_VBATCTRL            0x4cu   /* [6] VBAT_MODE (1=HW, 0=SW) */
#define AW86927_REG_DETCFG1             0x4du   /* [3:2] ADC_FS, [1:0] DET_GO */
#define AW86927_REG_DETCFG2             0x4eu   /* [6:3] DET_SEQ0, [2:0] D2S_GAIN */
#define AW86927_REG_DETRD1              0x4fu   /* [1:0] high 2 bits of 10-bit ADC */
#define AW86927_REG_DETRD2              0x50u   /* [7:0] low 8 bits of 10-bit ADC */
#define AW86927_REG_IDH                 0x57u   /* RO: 0x92 on AW86927 */
#define AW86927_REG_IDL                 0x58u   /* RO: 0x70 on AW86927 */
#define AW86927_REG_TMCFG               0x5bu   /* 0x7D unlock, 0x00 lock analog regs */
#define AW86927_REG_EFCFG6              0x61u   /* [7] chip qualify bit */
#define AW86927_REG_ANACFG12            0x71u   /* [7] BST_SKIP (1=shutdown) */
#define AW86927_REG_ANACFG13            0x72u   /* [7:4] PEAKCUR */
#define AW86927_REG_ANACFG15            0x74u   /* [7] BST_PEAK_MODE (1=peak back) */
#define AW86927_REG_ANACFG16            0x75u   /* [4] BST_SRC (0=3ns) */
#define AW86927_REG_ANACFG20            0x79u   /* [5:0] TRIM_LRA */

/* --------------------------------------------------------------------------
 * AW86927 register bitfields (verified from aw86927.h:380-820)
 * -------------------------------------------------------------------------- */
/* SYSST (0x01) & SYSINT (0x02) fault/status bits */
#define AW86927_BIT_SYS_BST_SCP         (1u << 7)
#define AW86927_BIT_SYS_BST_OVP         (1u << 6)
#define AW86927_BIT_SYS_UVL             (1u << 5)
#define AW86927_BIT_SYS_FF_AE           (1u << 4)
#define AW86927_BIT_SYS_FF_AF           (1u << 3)
#define AW86927_BIT_SYS_OCD             (1u << 2)
#define AW86927_BIT_SYS_OT              (1u << 1)
#define AW86927_BIT_SYS_DONE            (1u << 0)
#define AW86927_SYS_FAULT_MASK          (AW86927_BIT_SYS_BST_SCP | \
	                                 AW86927_BIT_SYS_BST_OVP | \
	                                 AW86927_BIT_SYS_UVL | \
	                                 AW86927_BIT_SYS_OCD | \
	                                 AW86927_BIT_SYS_OT)   /* 0xE6 */

/* SYSINTM (0x03): 0=ON, 1=OFF; aw86927_interrupt_setup enables SCP/UVL/OCD/OT, disables OVP */
#define AW86927_SYSINTM_BST_SCP_OFF     (1u << 7)
#define AW86927_SYSINTM_BST_OVP_OFF     (1u << 6)
#define AW86927_SYSINTM_UVL_OFF         (1u << 5)
#define AW86927_SYSINTM_FF_AE_OFF       (1u << 4)
#define AW86927_SYSINTM_FF_AF_OFF       (1u << 3)
#define AW86927_SYSINTM_OCD_OFF         (1u << 2)
#define AW86927_SYSINTM_OT_OFF          (1u << 1)
#define AW86927_SYSINTM_DONE_OFF        (1u << 0)

/* SYSST2 (0x04) */
#define AW86927_BIT_SYSST2_BST_OK       (1u << 4)
#define AW86927_BIT_SYSST2_VBG_OK       (1u << 3)
#define AW86927_BIT_SYSST2_LDO_OK       (1u << 2)

/* PLAYCFG1 (0x06) */
#define AW86927_PLAYCFG1_BST_MODE_BIT   (1u << 7)
#define AW86927_PLAYCFG1_BST_VOUT_MASK  0x7fu
#define AW86927_PLAYCFG1_BST_VOUT_6P0V  0x28u           /* aw86927.h:447 */
#define AW86927_PLAYCFG1_BST_VOUT_10P5V 0x70u           /* aw86927.h:446 */

/* PLAYCFG3 (0x08) */
#define AW86927_PLAYCFG3_AUTO_BST_BIT   (1u << 4)
#define AW86927_PLAYCFG3_BRK_EN_BIT     (1u << 2)
#define AW86927_PLAYCFG3_MODE_MASK      0x03u
#define AW86927_PLAYCFG3_MODE_RAM       0x00u
#define AW86927_PLAYCFG3_MODE_RTP       0x01u
#define AW86927_PLAYCFG3_MODE_CONT      0x02u
#define AW86927_PLAYCFG3_MODE_STOP      0x03u

/* PLAYCFG4 (0x09) */
#define AW86927_PLAYCFG4_GO_ON          (1u << 0)
#define AW86927_PLAYCFG4_STOP_ON        (1u << 1)

/* WAVCFG9 (0x12) */
#define AW86927_WAVLOOP_INF_SEQ1        (0x0fu << 4)    /* 0xF0 */

/* CONTCFG1 (0x18), CONTCFG5 (0x1C), CONTCFG6 (0x1D), CONTCFG13 (0x24) */
#define AW86927_CONTCFG1_BRK_BST_MD_BIT (1u << 6)
#define AW86927_CONTCFG1_EN_F0_DET_BIT  (1u << 5)
#define AW86927_CONTCFG5_BST_BRK_MASK   0xf0u
#define AW86927_CONTCFG5_BRK_GAIN_MASK  0x0fu
#define AW86927_CONTCFG6_TRACK_EN_BIT   (1u << 7)
#define AW86927_CONTCFG6_DRV1_LVL_MASK  0x7fu
#define AW86927_CONTCFG13_TSET_MASK     0xf0u
#define AW86927_CONTCFG13_BEMF_MASK     0x0fu

/* RTPCFG1 (0x2D), RTPCFG3 (0x2F) */
#define AW86927_RTPCFG1_BASE_H_MASK     0x1fu
#define AW86927_RTPCFG3_FIFO_AEH_MASK   0xf0u
#define AW86927_RTPCFG3_FIFO_AFH_MASK   0x0fu

/* GLBRD5 (0x3F) global FSM states (aw86927.h:616-628) */
#define AW86927_GLB_STATE_MASK          0x0fu
#define AW86927_GLB_STATE_STANDBY       0x00u
#define AW86927_GLB_STATE_WAKEUP        0x01u
#define AW86927_GLB_STATE_STARTUP       0x02u
#define AW86927_GLB_STATE_WAIT          0x03u
#define AW86927_GLB_STATE_CONT_GO       0x06u
#define AW86927_GLB_STATE_RAM_GO        0x07u
#define AW86927_GLB_STATE_RTP_GO        0x08u
#define AW86927_GLB_STATE_TRIG_GO       0x09u
#define AW86927_GLB_STATE_I2S_GO        0x0au
#define AW86927_GLB_STATE_BRAKE         0x0bu
#define AW86927_GLB_STATE_END           0x0cu

/* SYSCTRL3 (0x45), SYSCTRL4 (0x46), SYSCTRL5 (0x47), PWMCFG1..3 (0x48..0x4A) */
#define AW86927_SYSCTRL3_STANDBY_BIT    (1u << 5)
#define AW86927_SYSCTRL3_RAMINIT_BIT    (1u << 2)
#define AW86927_SYSCTRL4_WAVDAT_MASK    (0x03u << 5)
#define AW86927_SYSCTRL4_WAVDAT_24K     (0x00u << 5)
#define AW86927_SYSCTRL4_WAVDAT_48K     (0x01u << 5)
#define AW86927_SYSCTRL4_WAVDAT_12K     (0x02u << 5)
#define AW86927_SYSCTRL4_INT_EDGE_BIT   (1u << 4)       /* 0=pos, 1=both */
#define AW86927_SYSCTRL4_INT_MODE_BIT   (1u << 3)       /* 0=level, 1=edge */
#define AW86927_SYSCTRL4_GAIN_BYPASS    (1u << 0)       /* 1=changeable */
#define AW86927_SYSCTRL5_INIT_VAL       0x5au           /* aw86927.h:673 */
#define AW86927_PWMCFG1_PRC_EN_BIT      (1u << 7)
#define AW86927_PWMCFG1_INIT_VAL        0xa0u           /* aw86927.h:683 */
#define AW86927_PWMCFG2_PRCT_INVALID    (1u << 6)       /* 0=valid */
#define AW86927_PWMCFG3_PR_EN_BIT       (1u << 7)

/* VBATCTRL (0x4C), DETCFG1 (0x4D), DETCFG2 (0x4E) */
#define AW86927_VBATCTRL_HW_MODE_BIT    (1u << 6)       /* 0=SW, 1=HW */
#define AW86927_DETCFG1_ADC_FS_MASK     (0x03u << 2)
#define AW86927_DETCFG1_ADC_FS_96K      (0x01u << 2)
#define AW86927_DETCFG1_DET_GO_MASK     0x03u
#define AW86927_DETCFG1_DET_GO_SEQ0     0x01u
#define AW86927_DETCFG2_SEQ0_MASK       (0x0fu << 3)
#define AW86927_DETCFG2_SEQ0_VBAT       (0x00u << 3)
#define AW86927_DETCFG2_SEQ0_RL         (0x03u << 3)
#define AW86927_DETCFG2_D2S_GAIN_MASK   0x07u
#define AW86927_DETCFG2_D2S_GAIN_40     0x07u

/* TMCFG (0x5B), EFCFG6 (0x61), ANACFG12..20 (0x71..0x79) */
#define AW86927_TMCFG_UNLOCK            0x7du           /* aw86927.h:768 */
#define AW86927_TMCFG_LOCK              0x00u           /* aw86927.h:769 */
#define AW86927_EFCFG6_QUAL_BIT         0x80u           /* aw86927.h:772 */
#define AW86927_ANACFG12_BST_SKIP_OFF   (1u << 7)       /* aw86927.h:782 */
#define AW86927_ANACFG13_PEAKCUR_MASK   0xf0u           /* aw86927.h:785 */
#define AW86927_ANACFG13_PEAKCUR_LIMIT  0x90u           /* aw_config.h:8 */
#define AW86927_ANACFG13_PEAKCUR_3P45A  (6u << 4)       /* 0x60, aw_config.h:9 */
#define AW86927_ANACFG15_BST_PEAK_BACK  (1u << 7)       /* aw86927.h:797 */
#define AW86927_ANACFG16_BST_SRC_BIT    (1u << 4)       /* 0=3ns, aw86927.h:801 */
#define AW86927_ANACFG20_TRIM_LRA_MASK  0x3fu           /* aw86927.h:805 */

/* Working modes (aw86927.h:78-85) */
enum aw86927_work_mode {
	KLEE_HAP_MODE_STANDBY  = 0,
	KLEE_HAP_MODE_RAM      = 1,
	KLEE_HAP_MODE_RTP      = 2,
	KLEE_HAP_MODE_TRIG     = 3,
	KLEE_HAP_MODE_CONT     = 4,
	KLEE_HAP_MODE_RAM_LOOP = 5,
};

/* --------------------------------------------------------------------------
 * klee DT parameters (exact values from live /proc/device-tree/soc/i2c@11d00000/aw8697_haptic@5a)
 * -------------------------------------------------------------------------- */
struct klee_hap_params {
	uint32_t mode;                  /* aw86927_vib_mode = 0 (RAM) */
	uint32_t f0_pre;                /* 0x6a4 (1700 = 170.0 Hz) */
	uint32_t f0_cali_percen;        /* 7 (%) */
	uint8_t  bst_vol_default;       /* 0x5c */
	uint8_t  bst_vol_ram;           /* 0x5c */
	uint8_t  bst_vol_rtp;           /* 0x5c */
	uint8_t  comp_gain_temp;        /* 0xb6 */
	uint8_t  d2s_gain;              /* 4 (raw reg field written to DETCFG2[2:0]) */
	uint8_t  brk_bst_md;            /* 0 */
	uint8_t  cont_bemf_set;         /* 2 */
	uint8_t  cont_brk_gain;         /* 8 */
	uint8_t  cont_brk_time;         /* 8 */
	uint8_t  cont_bst_brk_gain;     /* 5 */
	uint8_t  cont_drv1_lvl;         /* 0x7f */
	uint8_t  cont_drv1_time;        /* 4 */
	uint8_t  cont_drv2_lvl;         /* 0x36 */
	uint8_t  cont_drv2_time;        /* 6 */
	uint8_t  cont_drv_width;        /* 0x6a */
	uint8_t  cont_track_margin;     /* 0x0c */
	uint8_t  cont_tset;             /* 6 */
	uint8_t  cont_wait_num;         /* 6 */
	uint8_t  effect_id_boundary;    /* 0x0b (11) */
	uint8_t  effect_max;            /* 0xc5 (197) */
};

static inline void
klee_hap_klee_defaults(struct klee_hap_params *p)
{
	p->mode = 0u;
	p->f0_pre = 0x6a4u;
	p->f0_cali_percen = 7u;
	p->bst_vol_default = 0x5cu;
	p->bst_vol_ram = 0x5cu;
	p->bst_vol_rtp = 0x5cu;
	p->comp_gain_temp = 0xb6u;
	p->d2s_gain = 4u;
	p->brk_bst_md = 0u;
	p->cont_bemf_set = 2u;
	p->cont_brk_gain = 8u;
	p->cont_brk_time = 8u;
	p->cont_bst_brk_gain = 5u;
	p->cont_drv1_lvl = 0x7fu;
	p->cont_drv1_time = 4u;
	p->cont_drv2_lvl = 0x36u;
	p->cont_drv2_time = 6u;
	p->cont_drv_width = 0x6au;
	p->cont_track_margin = 0x0cu;
	p->cont_tset = 6u;
	p->cont_wait_num = 6u;
	p->effect_id_boundary = 0x0bu;
	p->effect_max = 0xc5u;
}

/* --------------------------------------------------------------------------
 * Hardware-abstracted ops (shared identically by XNU MMIO and host mock tests)
 * -------------------------------------------------------------------------- */
struct klee_hap_ops {
	void *ctx;
	int (*read_regs)(void *ctx, uint8_t reg, uint8_t *buf, uint8_t len);
	int (*write_regs)(void *ctx, uint8_t reg, const uint8_t *buf, uint8_t len);
	void (*delay_us)(void *ctx, uint32_t us);
	uint64_t (*now_us)(void *ctx);
	int (*set_reset_gpio)(void *ctx, bool high);    /* optional; NULL if GPIO unmapped */
	int (*get_irq_gpio)(void *ctx, bool *high);     /* optional; NULL if GPIO unmapped */
};

struct klee_hap_probe_info {
	uint8_t  id0;           /* reg 0x00 (AW8697 check) */
	uint8_t  idh;           /* reg 0x57 */
	uint8_t  idl;           /* reg 0x58 */
	uint16_t chip_id;       /* (idh << 8) | idl, or 0x97 for AW8697 */
	uint8_t  efcfg6;        /* reg 0x61 ([7] qualify) */
	uint8_t  sysst;         /* reg 0x01 (RO status, no RC side effect) */
	uint8_t  sysst2;        /* reg 0x04 (RO BST/VBG/LDO OK) */
	uint8_t  glbrd5;        /* reg 0x3F ([3:0] FSM state) */
	bool     qualified;
	bool     is_aw86927;
	bool     is_aw8697;
	bool     fault_active;
};

struct klee_hap_ram_header {
	uint16_t checksum_hdr;  /* big-endian bytes [0..1] */
	uint16_t checksum_calc; /* sum of bytes [2..size-1] mod 2^16 */
	uint16_t base_addr;     /* big-endian bytes [2..3] */
	uint8_t  version;       /* byte [4] */
	uint16_t first_wave;    /* big-endian bytes [5..6] */
	uint16_t wave_count;    /* (first_wave - base_addr - 1) / 4 */
	uint32_t payload_len;   /* size - 4 */
	uint16_t fifo_ae;       /* base_addr >> 1 */
	uint16_t fifo_af;       /* base_addr - (base_addr >> 2) */
};

struct klee_hap_dev {
	struct klee_hap_ops ops;
	struct klee_hap_params params;
	uint16_t chip_id;
	uint8_t  play_mode;
	uint8_t  last_gain;
	uint8_t  last_irq;
	uint8_t  last_glb_state;
	uint32_t states_seen;
	bool     initialized;
	bool     faulted;
	bool     playing;
	uint64_t play_start_us;
};

/* --------------------------------------------------------------------------
 * Pure helpers (gain clamp, F0/VBAT conversion, RAM container parser)
 * -------------------------------------------------------------------------- */
static inline uint8_t
klee_hap_clamp_bst_vol(uint8_t bst_vol)
{
	if (bst_vol > AW86927_PLAYCFG1_BST_VOUT_10P5V) {
		return AW86927_PLAYCFG1_BST_VOUT_10P5V;
	}
	if (bst_vol < AW86927_PLAYCFG1_BST_VOUT_6P0V) {
		return AW86927_PLAYCFG1_BST_VOUT_6P0V;
	}
	return bst_vol;
}

static inline uint8_t
klee_hap_clamp_gain(uint32_t gain, uint32_t max_gain)
{
	if (max_gain > 0xffu) {
		max_gain = 0xffu;
	}
	return (uint8_t)(gain > max_gain ? max_gain : gain);
}

/* Matches aw86927.c:1089: vbat_mv = 5 * 1215 * code / 1024, clamped [3000, 4500]. */
static inline uint32_t
klee_hap_vbat_code_to_mv(uint8_t detrd1, uint8_t detrd2)
{
	uint32_t code = (((uint32_t)(detrd1 & 0x03u)) << 8) | detrd2;
	uint32_t mv = (5u * 1215u * code) / 1024u;

	if (mv > AW86927_VBAT_MAX_MV) {
		return AW86927_VBAT_MAX_MV;
	}
	if (mv < AW86927_VBAT_MIN_MV) {
		return AW86927_VBAT_MIN_MV;
	}
	return mv;
}

/* Matches aw86927.c:309: f0 (0.1 Hz units) = 384000 * 10 / f0_reg. */
static inline uint32_t
klee_hap_f0_reg_to_decihz(uint8_t f0_h, uint8_t f0_l)
{
	uint32_t f0_reg = (((uint32_t)f0_h) << 8) | f0_l;

	if (f0_reg == 0u) {
		return 0u;
	}
	return (384000u * 10u) / f0_reg;
}

static inline uint16_t
klee_hap_be16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

/*
 * Validate an AW86927 RAM container (aw8697_haptic.bin format) WITHOUT storing any blob:
 *   [0..1] big-endian 16-bit additive checksum of bytes [2..size-1]
 *   [2..3] big-endian 16-bit base_addr (1..0x1fff)
 *   [4]    version byte
 *   [5..]  4-byte waveform entries {start_h, start_l, end_h, end_l}
 * Verified against aw86927.c:3860-3980 and aw86927.c:1704-1738.
 */
static inline int
klee_hap_parse_ram_header(const uint8_t *buf, uint32_t size, struct klee_hap_ram_header *out)
{
	uint16_t sum = 0;
	uint16_t hdr_sum, base_addr, first_wave, table_bytes;
	uint16_t wave_count;

	if (buf == NULL || out == NULL || size < 11u || size > AW86927_RAM_SIZE_MAX) {
		return KLEE_HAP_ERR_BAD_FW;
	}
	for (uint32_t i = 2u; i < size; i++) {
		sum = (uint16_t)(sum + buf[i]);
	}
	hdr_sum = klee_hap_be16(buf + 0);
	if (sum != hdr_sum) {
		return KLEE_HAP_ERR_BAD_FW;
	}
	base_addr = klee_hap_be16(buf + 2);
	if (base_addr == 0u || base_addr > AW86927_RAM_BASE_MAX) {
		return KLEE_HAP_ERR_BAD_FW;
	}
	first_wave = klee_hap_be16(buf + 5);
	if (first_wave <= (uint16_t)(base_addr + 1u)) {
		return KLEE_HAP_ERR_BAD_FW;
	}
	table_bytes = (uint16_t)(first_wave - base_addr - 1u);
	if ((table_bytes % 4u) != 0u) {
		return KLEE_HAP_ERR_BAD_FW;
	}
	wave_count = (uint16_t)(table_bytes / 4u);
	if (wave_count == 0u || (uint32_t)(5u + (uint32_t)wave_count * 4u) > size) {
		return KLEE_HAP_ERR_BAD_FW;
	}
	/* Validate every waveform entry start/end stays within container payload. */
	for (uint16_t w = 0; w < wave_count; w++) {
		const uint8_t *e = buf + 5u + (uint32_t)w * 4u;
		uint16_t wstart = klee_hap_be16(e + 0);
		uint16_t wend = klee_hap_be16(e + 2);
		uint32_t payload_end = base_addr + (size - 4u);

		if (wend < wstart || wstart < first_wave || (uint32_t)wend >= payload_end) {
			return KLEE_HAP_ERR_BAD_FW;
		}
	}

	out->checksum_hdr = hdr_sum;
	out->checksum_calc = sum;
	out->base_addr = base_addr;
	out->version = buf[4];
	out->first_wave = first_wave;
	out->wave_count = wave_count;
	out->payload_len = size - 4u;
	out->fifo_ae = (uint16_t)(base_addr >> 1);
	out->fifo_af = (uint16_t)(base_addr - (base_addr >> 2));
	return KLEE_HAP_OK;
}

/* --------------------------------------------------------------------------
 * Register access helpers over klee_hap_ops
 * -------------------------------------------------------------------------- */
static inline int
klee_hap_reg_read(const struct klee_hap_dev *d, uint8_t reg, uint8_t *val)
{
	if (d == NULL || d->ops.read_regs == NULL || val == NULL) {
		return KLEE_HAP_ERR_ARG;
	}
	return d->ops.read_regs(d->ops.ctx, reg, val, 1u);
}

static inline int
klee_hap_reg_write(const struct klee_hap_dev *d, uint8_t reg, uint8_t val)
{
	if (d == NULL || d->ops.write_regs == NULL) {
		return KLEE_HAP_ERR_ARG;
	}
	return d->ops.write_regs(d->ops.ctx, reg, &val, 1u);
}

static inline int
klee_hap_reg_update(const struct klee_hap_dev *d, uint8_t reg, uint8_t mask, uint8_t val)
{
	uint8_t cur = 0;
	int rc = klee_hap_reg_read(d, reg, &cur);

	if (rc != KLEE_HAP_OK) {
		return rc;
	}
	cur = (uint8_t)((cur & (uint8_t)(~mask)) | (val & mask));
	return klee_hap_reg_write(d, reg, cur);
}

static inline void
klee_hap_delay_us(const struct klee_hap_dev *d, uint32_t us)
{
	if (d != NULL && d->ops.delay_us != NULL) {
		d->ops.delay_us(d->ops.ctx, us);
	}
}

static inline bool
klee_hap_i2c_timing_valid(uint32_t timing)
{
	return timing != 0u && timing != 0xffffffffu;
}

static inline int
klee_hap_i2c_classify_stat(uint32_t stat)
{
	if (stat == 0xffffffffu) {
		return KLEE_HAP_ERR_IO;
	}
	if ((stat & (KLEE_HAP_I2C_INTR_ACKERR | KLEE_HAP_I2C_INTR_HS_NACKERR)) != 0u) {
		return KLEE_HAP_ERR_NACK;
	}
	if ((stat & KLEE_HAP_I2C_INTR_ERR_MASK) != 0u) {
		return KLEE_HAP_ERR_IO;
	}
	if ((stat & KLEE_HAP_I2C_INTR_TRANSAC_COMP) == 0u) {
		return KLEE_HAP_ERR_IO;
	}
	return KLEE_HAP_OK;
}

/* --------------------------------------------------------------------------
 * Strictly READ-ONLY probe (safe for klee_haptic=1)
 * NOTE: Does NOT read SYSINT (0x02) because it is RC (clear-on-read).
 *       Reads SYSST (0x01) / SYSST2 (0x04) / GLBRD5 (0x3F) / IDH / IDL / EFCFG6.
 *       No unlock/page write is required to read AW86927 chip ID (aw_haptic.c:408-437).
 * -------------------------------------------------------------------------- */
static inline int
klee_hap_probe_readonly(struct klee_hap_dev *d, struct klee_hap_probe_info *info)
{
	int rc;

	if (d == NULL || info == NULL || d->ops.read_regs == NULL) {
		return KLEE_HAP_ERR_ARG;
	}
	memset(info, 0, sizeof(*info));

	/* Check AW8697 ID at reg 0x00 first (aw_haptic.c:419-425). */
	rc = klee_hap_reg_read(d, AW86927_REG_RSTCFG, &info->id0);
	if (rc != KLEE_HAP_OK) {
		return rc;
	}
	if (info->id0 == AW8697_CHIP_ID_VAL) {
		info->chip_id = AW8697_CHIP_ID_VAL;
		info->is_aw8697 = true;
		d->chip_id = info->chip_id;
		return KLEE_HAP_OK;
	}

	/* Read AW86927 IDH (0x57) and IDL (0x58) as two separate 1-byte reads. */
	if ((rc = klee_hap_reg_read(d, AW86927_REG_IDH, &info->idh)) != KLEE_HAP_OK ||
	    (rc = klee_hap_reg_read(d, AW86927_REG_IDL, &info->idl)) != KLEE_HAP_OK) {
		return rc;
	}
	info->chip_id = (uint16_t)(((uint16_t)info->idh << 8) | info->idl);
	if (info->chip_id != AW86927_CHIP_ID_VAL) {
		return KLEE_HAP_ERR_BAD_ID;
	}
	info->is_aw86927 = true;
	d->chip_id = info->chip_id;

	/* Read-only qualify & status registers (avoid RC SYSINT 0x02!). */
	if ((rc = klee_hap_reg_read(d, AW86927_REG_EFCFG6, &info->efcfg6)) != KLEE_HAP_OK ||
	    (rc = klee_hap_reg_read(d, AW86927_REG_SYSST, &info->sysst)) != KLEE_HAP_OK ||
	    (rc = klee_hap_reg_read(d, AW86927_REG_SYSST2, &info->sysst2)) != KLEE_HAP_OK ||
	    (rc = klee_hap_reg_read(d, AW86927_REG_GLBRD5, &info->glbrd5)) != KLEE_HAP_OK) {
		return rc;
	}
	info->qualified = (info->efcfg6 & AW86927_EFCFG6_QUAL_BIT) != 0u;
	info->fault_active = (info->sysst & AW86927_SYS_FAULT_MASK) != 0u;
	d->last_glb_state = (uint8_t)(info->glbrd5 & AW86927_GLB_STATE_MASK);
	if (!info->qualified) {
		return KLEE_HAP_ERR_UNQUALIFIED;
	}
	return KLEE_HAP_OK;
}

/* --------------------------------------------------------------------------
 * Standby, Stop, IRQ clear, and fault checks
 * -------------------------------------------------------------------------- */
static inline int
klee_hap_wait_standby(struct klee_hap_dev *d, uint32_t max_polls)
{
	uint8_t st = 0xffu;
	int rc;

	d->states_seen = 0u;
	for (uint32_t i = 0; i < max_polls; i++) {
		rc = klee_hap_reg_read(d, AW86927_REG_GLBRD5, &st);
		if (rc != KLEE_HAP_OK) {
			return rc;
		}
		st &= AW86927_GLB_STATE_MASK;
		d->last_glb_state = st;
		d->states_seen |= (1u << st);
		if (st == AW86927_GLB_STATE_STANDBY) {
			return KLEE_HAP_OK;
		}
		if (i + 1u < max_polls) {
			klee_hap_delay_us(d, KLEE_HAP_STANDBY_POLL_US);
		}
	}
	return KLEE_HAP_ERR_TIMEOUT;
}

static inline int
klee_hap_force_standby(struct klee_hap_dev *d)
{
	int rc;

	/* aw86927_force_enter_standby (aw86927.c:240-250): set then clear SYSCTRL3[5] */
	rc = klee_hap_reg_update(d, AW86927_REG_SYSCTRL3,
	    AW86927_SYSCTRL3_STANDBY_BIT, AW86927_SYSCTRL3_STANDBY_BIT);
	if (rc != KLEE_HAP_OK) {
		return rc;
	}
	return klee_hap_reg_update(d, AW86927_REG_SYSCTRL3,
	    AW86927_SYSCTRL3_STANDBY_BIT, 0u);
}

static inline int
klee_hap_stop(struct klee_hap_dev *d)
{
	int rc;

	d->play_mode = KLEE_HAP_MODE_STANDBY;
	d->playing = false;
	rc = klee_hap_reg_write(d, AW86927_REG_PLAYCFG4, AW86927_PLAYCFG4_STOP_ON);
	if (rc != KLEE_HAP_OK) {
		return rc;
	}
	rc = klee_hap_wait_standby(d, KLEE_HAP_STANDBY_POLL_MAX);
	if (rc == KLEE_HAP_ERR_TIMEOUT) {
		/* Escalate to forced standby (aw86927.c:1696-1700), then confirm. */
		int frc = klee_hap_force_standby(d);
		if (frc != KLEE_HAP_OK) {
			return frc;
		}
		rc = klee_hap_wait_standby(d, KLEE_HAP_STANDBY_POLL_MAX);
	}
	return rc;
}

/* Reads & clears SYSINT (0x02). Returns KLEE_HAP_ERR_FAULT if SCP/OVP/UVL/OCD/OT latched. */
static inline int
klee_hap_check_and_clear_irq(struct klee_hap_dev *d, uint8_t *irq_out)
{
	uint8_t irq = 0;
	int rc = klee_hap_reg_read(d, AW86927_REG_SYSINT, &irq);

	if (rc != KLEE_HAP_OK) {
		return rc;
	}
	d->last_irq = irq;
	if (irq_out != NULL) {
		*irq_out = irq;
	}
	if ((irq & AW86927_SYS_FAULT_MASK) != 0u) {
		d->faulted = true;
		(void)klee_hap_stop(d);
		return KLEE_HAP_ERR_FAULT;
	}
	return KLEE_HAP_OK;
}

static inline int
klee_hap_sw_reset(struct klee_hap_dev *d)
{
	int rc = klee_hap_reg_write(d, AW86927_REG_RSTCFG, AW86927_SW_RESET_VAL);

	if (rc != KLEE_HAP_OK) {
		return rc;
	}
	klee_hap_delay_us(d, KLEE_HAP_SW_RESET_WAIT_US);
	d->initialized = false;
	d->faulted = false;
	d->playing = false;
	d->play_mode = KLEE_HAP_MODE_STANDBY;
	return KLEE_HAP_OK;
}

/* --------------------------------------------------------------------------
 * Mode, boost, peak current, gain, brake, and IRQ configuration (aw86927.c)
 * -------------------------------------------------------------------------- */
static inline int
klee_hap_set_bst_vol(struct klee_hap_dev *d, uint8_t bst_vol)
{
	uint8_t clamped = klee_hap_clamp_bst_vol(bst_vol);

	return klee_hap_reg_update(d, AW86927_REG_PLAYCFG1,
	    AW86927_PLAYCFG1_BST_VOUT_MASK, clamped);
}

static inline int
klee_hap_set_bst_mode(struct klee_hap_dev *d, bool boost_on)
{
	return klee_hap_reg_update(d, AW86927_REG_PLAYCFG1,
	    AW86927_PLAYCFG1_BST_MODE_BIT,
	    boost_on ? AW86927_PLAYCFG1_BST_MODE_BIT : 0u);
}

static inline int
klee_hap_set_bst_peak_cur(struct klee_hap_dev *d, uint8_t peak_cur)
{
	int rc, lrc;

	if (peak_cur > AW86927_ANACFG13_PEAKCUR_LIMIT) {
		peak_cur = AW86927_ANACFG13_PEAKCUR_LIMIT;
	}
	if ((rc = klee_hap_reg_write(d, AW86927_REG_TMCFG, AW86927_TMCFG_UNLOCK)) != KLEE_HAP_OK) {
		return rc;
	}
	rc = klee_hap_reg_update(d, AW86927_REG_ANACFG13,
	    AW86927_ANACFG13_PEAKCUR_MASK, peak_cur);
	lrc = klee_hap_reg_write(d, AW86927_REG_TMCFG, AW86927_TMCFG_LOCK);
	return rc != KLEE_HAP_OK ? rc : lrc;
}

static inline int
klee_hap_set_auto_brake(struct klee_hap_dev *d, bool enable)
{
	return klee_hap_reg_update(d, AW86927_REG_PLAYCFG3,
	    AW86927_PLAYCFG3_BRK_EN_BIT,
	    enable ? AW86927_PLAYCFG3_BRK_EN_BIT : 0u);
}

static inline int
klee_hap_set_brake_config(struct klee_hap_dev *d, uint8_t brk_bst_md,
    uint8_t brk_time, uint8_t bst_brk_gain, uint8_t brk_gain)
{
	int rc;

	if ((rc = klee_hap_reg_update(d, AW86927_REG_CONTCFG1,
	    AW86927_CONTCFG1_BRK_BST_MD_BIT,
	    brk_bst_md ? AW86927_CONTCFG1_BRK_BST_MD_BIT : 0u)) != KLEE_HAP_OK ||
	    (rc = klee_hap_reg_write(d, AW86927_REG_CONTCFG10, brk_time)) != KLEE_HAP_OK ||
	    (rc = klee_hap_reg_update(d, AW86927_REG_CONTCFG5,
	    AW86927_CONTCFG5_BST_BRK_MASK, (uint8_t)(bst_brk_gain << 4))) != KLEE_HAP_OK ||
	    (rc = klee_hap_reg_update(d, AW86927_REG_CONTCFG5,
	    AW86927_CONTCFG5_BRK_GAIN_MASK, brk_gain)) != KLEE_HAP_OK) {
		return rc;
	}
	return KLEE_HAP_OK;
}

static inline int
klee_hap_set_gain(struct klee_hap_dev *d, uint32_t gain)
{
	uint8_t g = klee_hap_clamp_gain(gain, KLEE_HAP_SAFE_MAX_GAIN);
	int rc = klee_hap_reg_write(d, AW86927_REG_PLAYCFG2, g);

	if (rc == KLEE_HAP_OK) {
		d->last_gain = g;
	}
	return rc;
}

static inline int
klee_hap_set_play_mode(struct klee_hap_dev *d, uint8_t mode)
{
	int rc;

	switch (mode) {
	case KLEE_HAP_MODE_STANDBY:
		return klee_hap_stop(d);
	case KLEE_HAP_MODE_RAM:
		rc = klee_hap_reg_update(d, AW86927_REG_PLAYCFG3,
		    AW86927_PLAYCFG3_MODE_MASK, AW86927_PLAYCFG3_MODE_RAM);
		if (rc == KLEE_HAP_OK) {
			rc = klee_hap_set_bst_mode(d, true);
		}
		break;
	case KLEE_HAP_MODE_RAM_LOOP:
		rc = klee_hap_reg_update(d, AW86927_REG_SYSCTRL4,
		    AW86927_SYSCTRL4_GAIN_BYPASS, AW86927_SYSCTRL4_GAIN_BYPASS);
		if (rc == KLEE_HAP_OK) {
			rc = klee_hap_reg_update(d, AW86927_REG_PLAYCFG3,
			    AW86927_PLAYCFG3_MODE_MASK, AW86927_PLAYCFG3_MODE_RAM);
		}
		if (rc == KLEE_HAP_OK) {
			rc = klee_hap_set_auto_brake(d, false);
		}
		if (rc == KLEE_HAP_OK) {
			rc = klee_hap_set_bst_mode(d, false);
		}
		break;
	case KLEE_HAP_MODE_RTP:
		rc = klee_hap_reg_update(d, AW86927_REG_PLAYCFG3,
		    AW86927_PLAYCFG3_MODE_MASK, AW86927_PLAYCFG3_MODE_RTP);
		if (rc == KLEE_HAP_OK) {
			rc = klee_hap_set_bst_mode(d, true);
		}
		break;
	case KLEE_HAP_MODE_CONT:
		rc = klee_hap_reg_update(d, AW86927_REG_PLAYCFG3,
		    AW86927_PLAYCFG3_MODE_MASK, AW86927_PLAYCFG3_MODE_CONT);
		if (rc == KLEE_HAP_OK) {
			rc = klee_hap_set_bst_mode(d, false);
		}
		break;
	default:
		return KLEE_HAP_ERR_ARG;
	}
	if (rc == KLEE_HAP_OK) {
		d->play_mode = mode;
	}
	return rc;
}

static inline int
klee_hap_setup_irq(struct klee_hap_dev *d)
{
	uint8_t irq = 0;
	int rc;

	/* Matches aw86927_interrupt_setup (aw86927.c:796-823): clear, edge pos, enable SCP/UVL/OCD/OT. */
	if ((rc = klee_hap_reg_read(d, AW86927_REG_SYSINT, &irq)) != KLEE_HAP_OK) {
		return rc;
	}
	d->last_irq = irq;
	if ((irq & AW86927_SYS_FAULT_MASK) != 0u) {
		d->faulted = true;
		(void)klee_hap_stop(d);
		return KLEE_HAP_ERR_FAULT;
	}
	if ((rc = klee_hap_reg_update(d, AW86927_REG_SYSCTRL4,
	    AW86927_SYSCTRL4_INT_MODE_BIT, AW86927_SYSCTRL4_INT_MODE_BIT)) != KLEE_HAP_OK ||
	    (rc = klee_hap_reg_update(d, AW86927_REG_SYSCTRL4,
	    AW86927_SYSCTRL4_INT_EDGE_BIT, 0u)) != KLEE_HAP_OK) {
		return rc;
	}
	/* Mask bits: 0=ON, 1=OFF. Keep OVP/FF_AE/FF_AF/DONE masked (0x59). */
	return klee_hap_reg_update(d, AW86927_REG_SYSINTM,
	    (uint8_t)(AW86927_SYSINTM_BST_SCP_OFF | AW86927_SYSINTM_BST_OVP_OFF |
	              AW86927_SYSINTM_UVL_OFF | AW86927_SYSINTM_OCD_OFF |
	              AW86927_SYSINTM_OT_OFF | AW86927_SYSINTM_FF_AE_OFF |
	              AW86927_SYSINTM_FF_AF_OFF | AW86927_SYSINTM_DONE_OFF),
	    (uint8_t)(AW86927_SYSINTM_BST_OVP_OFF | AW86927_SYSINTM_FF_AE_OFF |
	              AW86927_SYSINTM_FF_AF_OFF | AW86927_SYSINTM_DONE_OFF));
}

/* --------------------------------------------------------------------------
 * Full AW86927 init sequence (aw86927_haptic_init + misc_para_init, aw86927.c:1250-1353, 4462-4489)
 * -------------------------------------------------------------------------- */
static inline int
klee_hap_init(struct klee_hap_dev *d)
{
	struct klee_hap_probe_info info;
	int rc, lrc;

	if (d == NULL || d->ops.read_regs == NULL || d->ops.write_regs == NULL) {
		return KLEE_HAP_ERR_ARG;
	}
	rc = klee_hap_probe_readonly(d, &info);
	if (rc != KLEE_HAP_OK) {
		return rc;
	}
	if (!info.is_aw86927) {
		return KLEE_HAP_ERR_BAD_ID;
	}
	if (info.fault_active) {
		d->faulted = true;
		return KLEE_HAP_ERR_FAULT;
	}

	/* Standby first */
	if ((rc = klee_hap_stop(d)) != KLEE_HAP_OK) {
		return rc;
	}
	/* PWM 24 kHz (aw86927.c:4470) */
	if ((rc = klee_hap_reg_update(d, AW86927_REG_SYSCTRL4,
	    AW86927_SYSCTRL4_WAVDAT_MASK, AW86927_SYSCTRL4_WAVDAT_24K)) != KLEE_HAP_OK) {
		return rc;
	}

	/* misc_para_init (aw86927.c:1250-1334) */
	if ((rc = klee_hap_reg_write(d, AW86927_REG_TMCFG, AW86927_TMCFG_UNLOCK)) != KLEE_HAP_OK) {
		return rc;
	}
	rc = klee_hap_reg_write(d, AW86927_REG_SYSCTRL5, AW86927_SYSCTRL5_INIT_VAL);
	if (rc == KLEE_HAP_OK) {
		rc = klee_hap_reg_update(d, AW86927_REG_ANACFG12,
		    AW86927_ANACFG12_BST_SKIP_OFF, AW86927_ANACFG12_BST_SKIP_OFF);
	}
	if (rc == KLEE_HAP_OK) {
		rc = klee_hap_reg_update(d, AW86927_REG_ANACFG15,
		    AW86927_ANACFG15_BST_PEAK_BACK, AW86927_ANACFG15_BST_PEAK_BACK);
	}
	if (rc == KLEE_HAP_OK) {
		rc = klee_hap_reg_update(d, AW86927_REG_ANACFG16,
		    AW86927_ANACFG16_BST_SRC_BIT, 0u);
	}
	if (rc == KLEE_HAP_OK) {
		rc = klee_hap_reg_write(d, AW86927_REG_PWMCFG1, AW86927_PWMCFG1_INIT_VAL);
	}
	if (rc == KLEE_HAP_OK) {
		rc = klee_hap_set_brake_config(d, d->params.brk_bst_md, d->params.cont_brk_time,
		    d->params.cont_bst_brk_gain, d->params.cont_brk_gain);
	}
	if (rc == KLEE_HAP_OK) {
		rc = klee_hap_reg_update(d, AW86927_REG_CONTCFG13,
		    AW86927_CONTCFG13_TSET_MASK, (uint8_t)(d->params.cont_tset << 4));
	}
	if (rc == KLEE_HAP_OK) {
		rc = klee_hap_reg_update(d, AW86927_REG_CONTCFG13,
		    AW86927_CONTCFG13_BEMF_MASK, d->params.cont_bemf_set);
	}
	if (rc == KLEE_HAP_OK) {
		rc = klee_hap_reg_update(d, AW86927_REG_DETCFG2,
		    AW86927_DETCFG2_D2S_GAIN_MASK, d->params.d2s_gain);
	}
	lrc = klee_hap_reg_write(d, AW86927_REG_TMCFG, AW86927_TMCFG_LOCK);
	if (rc != KLEE_HAP_OK) {
		return rc;
	}
	if (lrc != KLEE_HAP_OK) {
		return lrc;
	}

	/* GAIN_BYPASS = changeable (aw86927.c:1331-1333) */
	if ((rc = klee_hap_reg_update(d, AW86927_REG_SYSCTRL4,
	    AW86927_SYSCTRL4_GAIN_BYPASS, AW86927_SYSCTRL4_GAIN_BYPASS)) != KLEE_HAP_OK) {
		return rc;
	}
	/* CONT drive levels/timings from klee DT */
	if ((rc = klee_hap_reg_write(d, AW86927_REG_CONTCFG3, d->params.cont_drv_width)) != KLEE_HAP_OK ||
	    (rc = klee_hap_reg_write(d, AW86927_REG_CONTCFG4, d->params.cont_wait_num)) != KLEE_HAP_OK ||
	    (rc = klee_hap_reg_update(d, AW86927_REG_CONTCFG6,
	    AW86927_CONTCFG6_DRV1_LVL_MASK, d->params.cont_drv1_lvl)) != KLEE_HAP_OK ||
	    (rc = klee_hap_reg_write(d, AW86927_REG_CONTCFG7, d->params.cont_drv2_lvl)) != KLEE_HAP_OK ||
	    (rc = klee_hap_reg_write(d, AW86927_REG_CONTCFG8, d->params.cont_drv1_time)) != KLEE_HAP_OK ||
	    (rc = klee_hap_reg_write(d, AW86927_REG_CONTCFG9, d->params.cont_drv2_time)) != KLEE_HAP_OK ||
	    (rc = klee_hap_reg_write(d, AW86927_REG_CONTCFG11, d->params.cont_track_margin)) != KLEE_HAP_OK) {
		return rc;
	}
	/* Boost voltage & peak current (aw86927.c:4472-4473) */
	if ((rc = klee_hap_set_bst_vol(d, d->params.bst_vol_default)) != KLEE_HAP_OK ||
	    (rc = klee_hap_set_bst_peak_cur(d, AW86927_ANACFG13_PEAKCUR_3P45A)) != KLEE_HAP_OK) {
		return rc;
	}
	/* Motor protect enable (aw86927_haptic_swicth_motor_protect_config(EN, 0), aw86927.c:1438-1447) */
	if ((rc = klee_hap_reg_update(d, AW86927_REG_PWMCFG2,
	    AW86927_PWMCFG2_PRCT_INVALID, 0u)) != KLEE_HAP_OK ||
	    (rc = klee_hap_reg_update(d, AW86927_REG_PWMCFG1,
	    AW86927_PWMCFG1_PRC_EN_BIT, AW86927_PWMCFG1_PRC_EN_BIT)) != KLEE_HAP_OK ||
	    (rc = klee_hap_reg_update(d, AW86927_REG_PWMCFG3,
	    AW86927_PWMCFG3_PR_EN_BIT, AW86927_PWMCFG3_PR_EN_BIT)) != KLEE_HAP_OK) {
		return rc;
	}
	/* auto_bst=false, auto_brake=false, vbat_mode=SW (aw86927.c:4475-4477) */
	if ((rc = klee_hap_reg_update(d, AW86927_REG_PLAYCFG3,
	    AW86927_PLAYCFG3_AUTO_BST_BIT, 0u)) != KLEE_HAP_OK ||
	    (rc = klee_hap_set_auto_brake(d, false)) != KLEE_HAP_OK ||
	    (rc = klee_hap_reg_update(d, AW86927_REG_VBATCTRL,
	    AW86927_VBATCTRL_HW_MODE_BIT, 0u)) != KLEE_HAP_OK) {
		return rc;
	}
	/* Interrupt setup + clear + fault check */
	if ((rc = klee_hap_setup_irq(d)) != KLEE_HAP_OK ||
	    (rc = klee_hap_check_and_clear_irq(d, NULL)) != KLEE_HAP_OK) {
		return rc;
	}
	d->initialized = true;
	d->faulted = false;
	return KLEE_HAP_OK;
}

/* --------------------------------------------------------------------------
 * CONT buzz play, F0 readback, VBAT readback
 * -------------------------------------------------------------------------- */
static inline int
klee_hap_play_cont(struct klee_hap_dev *d, uint32_t gain, uint32_t duration_ms)
{
	uint64_t start_us, limit_us;
	uint32_t max_iters, iters;
	int rc, rrc;

	if (d == NULL) {
		return KLEE_HAP_ERR_ARG;
	}
	if (!d->initialized || d->faulted) {
		return d->faulted ? KLEE_HAP_ERR_FAULT : KLEE_HAP_ERR_NOT_READY;
	}
	if (duration_ms == 0u || d->ops.now_us == NULL || d->ops.delay_us == NULL) {
		return KLEE_HAP_ERR_ARG;
	}
	if (duration_ms > KLEE_HAP_MAX_PLAY_MS) {
		duration_ms = KLEE_HAP_MAX_PLAY_MS;
	}
	if ((rc = klee_hap_check_and_clear_irq(d, NULL)) != KLEE_HAP_OK ||
	    (rc = klee_hap_set_play_mode(d, KLEE_HAP_MODE_CONT)) != KLEE_HAP_OK ||
	    (rc = klee_hap_set_gain(d, gain)) != KLEE_HAP_OK ||
	    (rc = klee_hap_reg_update(d, AW86927_REG_CONTCFG6,
	    (uint8_t)(AW86927_CONTCFG6_TRACK_EN_BIT | AW86927_CONTCFG6_DRV1_LVL_MASK),
	    (uint8_t)(AW86927_CONTCFG6_TRACK_EN_BIT | (d->params.cont_drv1_lvl & 0x7fu)))) != KLEE_HAP_OK ||
	    (rc = klee_hap_reg_write(d, AW86927_REG_CONTCFG7, d->params.cont_drv2_lvl)) != KLEE_HAP_OK ||
	    (rc = klee_hap_reg_write(d, AW86927_REG_CONTCFG9, 0xffu)) != KLEE_HAP_OK) {
		return rc;
	}
	if ((rc = klee_hap_reg_write(d, AW86927_REG_PLAYCFG4, AW86927_PLAYCFG4_GO_ON)) != KLEE_HAP_OK) {
		(void)klee_hap_reg_write(d, AW86927_REG_CONTCFG9, d->params.cont_drv2_time);
		return rc;
	}

	d->playing = true;
	start_us = d->ops.now_us(d->ops.ctx);
	d->play_start_us = start_us;
	limit_us = (uint64_t)duration_ms * 1000u;
	max_iters = duration_ms + 16u;
	iters = 0u;

	while ((d->ops.now_us(d->ops.ctx) - start_us) < limit_us) {
		if (iters >= max_iters) {
			rc = KLEE_HAP_ERR_TIMEOUT;
			break;
		}
		rc = klee_hap_check_and_clear_irq(d, NULL);
		if (rc != KLEE_HAP_OK) {
			break;
		}
		klee_hap_delay_us(d, 2000u);
		iters++;
	}

	/* Always stop and restore CONTCFG9 regardless of how the loop exited. */
	rrc = klee_hap_stop(d);
	if (rc == KLEE_HAP_OK && rrc != KLEE_HAP_OK) {
		rc = rrc;
	}
	rrc = klee_hap_reg_write(d, AW86927_REG_CONTCFG9, d->params.cont_drv2_time);
	if (rc == KLEE_HAP_OK && rrc != KLEE_HAP_OK) {
		rc = rrc;
	}
	if (rc != KLEE_HAP_OK) {
		return rc;
	}
	return klee_hap_check_and_clear_irq(d, NULL);
}

static inline int
klee_hap_read_f0(const struct klee_hap_dev *d, uint32_t *lra_f0_dhz, uint32_t *cont_f0_dhz)
{
	uint8_t hi = 0, lo = 0;
	int rc;

	if (lra_f0_dhz != NULL) {
		if ((rc = klee_hap_reg_read(d, AW86927_REG_CONTCFG14, &hi)) != KLEE_HAP_OK ||
		    (rc = klee_hap_reg_read(d, AW86927_REG_CONTCFG15, &lo)) != KLEE_HAP_OK) {
			return rc;
		}
		*lra_f0_dhz = klee_hap_f0_reg_to_decihz(hi, lo);
	}
	if (cont_f0_dhz != NULL) {
		if ((rc = klee_hap_reg_read(d, AW86927_REG_CONTCFG16, &hi)) != KLEE_HAP_OK ||
		    (rc = klee_hap_reg_read(d, AW86927_REG_CONTCFG17, &lo)) != KLEE_HAP_OK) {
			return rc;
		}
		*cont_f0_dhz = klee_hap_f0_reg_to_decihz(hi, lo);
	}
	return KLEE_HAP_OK;
}

static inline int
klee_hap_read_vbat_mv(struct klee_hap_dev *d, uint32_t *vbat_mv)
{
	uint8_t r1 = 0, r2 = 0;
	int rc, rrc;

	if (vbat_mv == NULL) {
		return KLEE_HAP_ERR_ARG;
	}
	if ((rc = klee_hap_stop(d)) != KLEE_HAP_OK ||
	    (rc = klee_hap_reg_update(d, AW86927_REG_SYSCTRL3,
	    AW86927_SYSCTRL3_RAMINIT_BIT, AW86927_SYSCTRL3_RAMINIT_BIT)) != KLEE_HAP_OK) {
		return rc;
	}
	rc = klee_hap_reg_update(d, AW86927_REG_DETCFG2,
	    AW86927_DETCFG2_SEQ0_MASK, AW86927_DETCFG2_SEQ0_VBAT);
	if (rc == KLEE_HAP_OK) {
		rc = klee_hap_reg_update(d, AW86927_REG_DETCFG1,
		    AW86927_DETCFG1_DET_GO_MASK, AW86927_DETCFG1_DET_GO_SEQ0);
	}
	if (rc == KLEE_HAP_OK) {
		klee_hap_delay_us(d, KLEE_HAP_DET_WAIT_US);
		rc = klee_hap_reg_update(d, AW86927_REG_DETCFG1,
		    AW86927_DETCFG1_DET_GO_MASK, 0u);
	}
	if (rc == KLEE_HAP_OK) {
		rc = klee_hap_reg_read(d, AW86927_REG_DETRD1, &r1);
	}
	if (rc == KLEE_HAP_OK) {
		rc = klee_hap_reg_read(d, AW86927_REG_DETRD2, &r2);
	}
	rrc = klee_hap_reg_update(d, AW86927_REG_SYSCTRL3,
	    AW86927_SYSCTRL3_RAMINIT_BIT, 0u);
	if (rc != KLEE_HAP_OK) {
		return rc;
	}
	if (rrc != KLEE_HAP_OK) {
		return rrc;
	}
	*vbat_mv = klee_hap_vbat_code_to_mv(r1, r2);
	return KLEE_HAP_OK;
}

/* --------------------------------------------------------------------------
 * MT65xx I2C v2 polled backend for i2c@11d00000 (XNU only)
 * Parameterized copy of mt6899_mt6375_battery.h pattern, adding WR-only FIFO.
 * -------------------------------------------------------------------------- */
#ifndef KLEE_HAPTIC_HOST_TEST

struct klee_hap_i2c_bus {
	vm_offset_t base;
	uint32_t    ch_offset;      /* 0x0 default; verify live */
	uint8_t     slave7;         /* 0x5a */
	bool        slave_addr_v1;  /* true -> OFFSET_SLAVE_ADDR1 (0x94) */
	bool        auto_restart;   /* true on mt6897/mt6989/mt6991 */
	lck_mtx_t  *lock;           /* serializes I2C0 controller access */
	/* Diagnostic snapshot of the last transfer attempt */
	uint32_t    last_io;
	uint32_t    last_ctrl;
	uint32_t    last_clkdiv;
	uint32_t    last_slave;
	uint32_t    last_start;
	uint32_t    last_stat;
};

static inline void
klee_hap_i2c_lock(const struct klee_hap_i2c_bus *bus)
{
	if (bus != NULL && bus->lock != NULL) {
		lck_mtx_lock(bus->lock);
	}
}

static inline void
klee_hap_i2c_unlock(const struct klee_hap_i2c_bus *bus)
{
	if (bus != NULL && bus->lock != NULL) {
		lck_mtx_unlock(bus->lock);
	}
}

static inline uint32_t
klee_hap_i2c_rd32(const struct klee_hap_i2c_bus *bus, uint32_t off)
{
	return *(volatile uint32_t *)(bus->base + bus->ch_offset + off);
}

static inline void
klee_hap_i2c_wr32(const struct klee_hap_i2c_bus *bus, uint32_t off, uint32_t val)
{
	*(volatile uint32_t *)(bus->base + bus->ch_offset + off) = val;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static inline uint8_t
klee_hap_i2c_rd8(const struct klee_hap_i2c_bus *bus, uint32_t off)
{
	return *(volatile uint8_t *)(bus->base + bus->ch_offset + off);
}

static inline void
klee_hap_i2c_wr8(const struct klee_hap_i2c_bus *bus, uint32_t off, uint8_t val)
{
	*(volatile uint8_t *)(bus->base + bus->ch_offset + off) = val;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static inline bool
klee_hap_i2c_ready(const struct klee_hap_i2c_bus *bus)
{
	/* Never poke a clock-gated, uninitialized, or bus-faulted (0xffffffff) controller. */
	return bus != NULL && bus->base != 0 &&
	    klee_hap_i2c_timing_valid(klee_hap_i2c_rd32(bus, KLEE_HAP_I2C_OFF_TIMING));
}

static inline int
klee_hap_i2c_poll_stat(struct klee_hap_i2c_bus *bus)
{
	uint32_t elapsed = 0, stat = 0;

	for (;;) {
		stat = klee_hap_i2c_rd32(bus, KLEE_HAP_I2C_OFF_INTR_STAT);
		if (stat != 0u) {
			break;
		}
		if (elapsed >= KLEE_HAP_I2C_POLL_TIMEOUT_US) {
			uint32_t clr_fifo = KLEE_HAP_I2C_FIFO_CLR |
			    (bus->ch_offset != 0u ? KLEE_HAP_I2C_FIFO_CLR_MCH : 0u);
			bus->last_stat = 0u;
			klee_hap_i2c_wr32(bus, KLEE_HAP_I2C_OFF_FIFO_ADDR_CLR, clr_fifo);
			klee_hap_i2c_wr32(bus, KLEE_HAP_I2C_OFF_SOFTRESET, KLEE_HAP_I2C_SOFT_RST);
			spin_us(2u);
			klee_hap_i2c_wr32(bus, KLEE_HAP_I2C_OFF_SOFTRESET, 0u);
			return KLEE_HAP_ERR_TIMEOUT;
		}
		spin_us(5u);
		elapsed += 5u;
	}
	bus->last_stat = stat;
	if (stat == 0xffffffffu) {
		return KLEE_HAP_ERR_IO;
	}
	klee_hap_i2c_wr32(bus, KLEE_HAP_I2C_OFF_INTR_STAT, stat);
	return klee_hap_i2c_classify_stat(stat);
}

static inline int
klee_hap_i2c_read_regs(void *ctx, uint8_t reg, uint8_t *buf, uint8_t len)
{
	struct klee_hap_i2c_bus *bus = (struct klee_hap_i2c_bus *)ctx;
	uint32_t orig_ctrl, orig_mask, orig_io, dbg, fifo, ctrl, clr_fifo, slave_val, start;
	int rc;

	if (buf == NULL || len == 0u || len > KLEE_HAP_I2C_FIFO_SIZE) {
		return KLEE_HAP_ERR_ARG;
	}
	if (bus == NULL) {
		return KLEE_HAP_ERR_NOT_READY;
	}
	klee_hap_i2c_lock(bus);
	if (!klee_hap_i2c_ready(bus)) {
		klee_hap_i2c_unlock(bus);
		return KLEE_HAP_ERR_NOT_READY;
	}
	dbg = klee_hap_i2c_rd32(bus, KLEE_HAP_I2C_OFF_DEBUGSTAT);
	fifo = klee_hap_i2c_rd32(bus, KLEE_HAP_I2C_OFF_FIFO_STAT);
	if (dbg == 0xffffffffu || fifo == 0xffffffffu) {
		klee_hap_i2c_unlock(bus);
		return KLEE_HAP_ERR_IO;
	}
	if ((dbg & 0xffu) != 0u || (fifo & 0x0fu) != 0u) {
		klee_hap_i2c_unlock(bus);
		return KLEE_HAP_ERR_TIMEOUT;
	}

	orig_ctrl = klee_hap_i2c_rd32(bus, KLEE_HAP_I2C_OFF_CONTROL);
	orig_mask = klee_hap_i2c_rd32(bus, KLEE_HAP_I2C_OFF_INTR_MASK);
	orig_io = klee_hap_i2c_rd32(bus, KLEE_HAP_I2C_OFF_IO_CONFIG);
	bus->last_clkdiv = klee_hap_i2c_rd32(bus, KLEE_HAP_I2C_OFF_CLOCK_DIV);
	/* Ensure open-drain (0x3) when controller reset left IO_CONFIG=0 (i2c-mt65xx.c:51,1056). */
	if (orig_io == 0u) {
		klee_hap_i2c_wr32(bus, KLEE_HAP_I2C_OFF_IO_CONFIG, KLEE_HAP_I2C_IO_OPEN_DRAIN);
	}
	bus->last_io = klee_hap_i2c_rd32(bus, KLEE_HAP_I2C_OFF_IO_CONFIG);

	ctrl = orig_ctrl;
	ctrl &= ~(KLEE_HAP_I2C_CTRL_DIR_CHANGE | KLEE_HAP_I2C_CTRL_RS |
	    KLEE_HAP_I2C_CTRL_DMA_EN | KLEE_HAP_I2C_CTRL_DMAACK_EN |
	    KLEE_HAP_I2C_CTRL_ASYNC_MODE);
	ctrl |= KLEE_HAP_I2C_CTRL_DIR_CHANGE | KLEE_HAP_I2C_CTRL_RS |
	    KLEE_HAP_I2C_CTRL_ACKERR_DET_EN;
	klee_hap_i2c_wr32(bus, KLEE_HAP_I2C_OFF_CONTROL, ctrl);
	bus->last_ctrl = ctrl;

	slave_val = ((uint32_t)(bus->slave7 & 0x7fu)) << 1;
	klee_hap_i2c_wr32(bus,
	    bus->slave_addr_v1 ? KLEE_HAP_I2C_OFF_SLAVE_ADDR1 : KLEE_HAP_I2C_OFF_SLAVE_ADDR,
	    slave_val);
	bus->last_slave = slave_val;
	klee_hap_i2c_wr32(bus, KLEE_HAP_I2C_OFF_INTR_STAT, KLEE_HAP_I2C_INTR_ALL_CLR);
	clr_fifo = KLEE_HAP_I2C_FIFO_CLR | (bus->ch_offset != 0u ? KLEE_HAP_I2C_FIFO_CLR_MCH : 0u);
	klee_hap_i2c_wr32(bus, KLEE_HAP_I2C_OFF_FIFO_ADDR_CLR, clr_fifo);
	klee_hap_i2c_wr32(bus, KLEE_HAP_I2C_OFF_INTR_MASK, 0u);

	klee_hap_i2c_wr32(bus, KLEE_HAP_I2C_OFF_TRANSFER_LEN, 1u);
	klee_hap_i2c_wr32(bus, KLEE_HAP_I2C_OFF_TRANS_LEN_AUX, len);
	klee_hap_i2c_wr32(bus, KLEE_HAP_I2C_OFF_TRANSAC_LEN, KLEE_HAP_I2C_WRRD_TRANSAC_LEN);
	klee_hap_i2c_wr8(bus, KLEE_HAP_I2C_OFF_DATA_PORT, reg);

	start = KLEE_HAP_I2C_START_TRANSAC |
	    (bus->auto_restart ? KLEE_HAP_I2C_START_RS_MUL_TRIG : 0u);
	bus->last_start = start;
	klee_hap_i2c_wr32(bus, KLEE_HAP_I2C_OFF_START, start);

	rc = klee_hap_i2c_poll_stat(bus);
	if (rc == KLEE_HAP_OK) {
		for (uint8_t i = 0; i < len; i++) {
			buf[i] = klee_hap_i2c_rd8(bus, KLEE_HAP_I2C_OFF_DATA_PORT);
		}
	}
	klee_hap_i2c_wr32(bus, KLEE_HAP_I2C_OFF_IO_CONFIG, orig_io);
	klee_hap_i2c_wr32(bus, KLEE_HAP_I2C_OFF_CONTROL, orig_ctrl);
	klee_hap_i2c_wr32(bus, KLEE_HAP_I2C_OFF_INTR_MASK, orig_mask);
	klee_hap_i2c_unlock(bus);
	return rc;
}

static inline int
klee_hap_i2c_write_regs(void *ctx, uint8_t reg, const uint8_t *buf, uint8_t len)
{
	struct klee_hap_i2c_bus *bus = (struct klee_hap_i2c_bus *)ctx;
	uint32_t orig_ctrl, orig_mask, orig_io, dbg, fifo, ctrl, clr_fifo, slave_val, start;
	int rc;

	if (buf == NULL || len == 0u || (uint32_t)(1u + len) > KLEE_HAP_I2C_FIFO_SIZE) {
		return KLEE_HAP_ERR_ARG;
	}
	if (bus == NULL) {
		return KLEE_HAP_ERR_NOT_READY;
	}
	klee_hap_i2c_lock(bus);
	if (!klee_hap_i2c_ready(bus)) {
		klee_hap_i2c_unlock(bus);
		return KLEE_HAP_ERR_NOT_READY;
	}
	dbg = klee_hap_i2c_rd32(bus, KLEE_HAP_I2C_OFF_DEBUGSTAT);
	fifo = klee_hap_i2c_rd32(bus, KLEE_HAP_I2C_OFF_FIFO_STAT);
	if (dbg == 0xffffffffu || fifo == 0xffffffffu) {
		klee_hap_i2c_unlock(bus);
		return KLEE_HAP_ERR_IO;
	}
	if ((dbg & 0xffu) != 0u || (fifo & 0x0fu) != 0u) {
		klee_hap_i2c_unlock(bus);
		return KLEE_HAP_ERR_TIMEOUT;
	}

	orig_ctrl = klee_hap_i2c_rd32(bus, KLEE_HAP_I2C_OFF_CONTROL);
	orig_mask = klee_hap_i2c_rd32(bus, KLEE_HAP_I2C_OFF_INTR_MASK);
	orig_io = klee_hap_i2c_rd32(bus, KLEE_HAP_I2C_OFF_IO_CONFIG);
	bus->last_clkdiv = klee_hap_i2c_rd32(bus, KLEE_HAP_I2C_OFF_CLOCK_DIV);
	if (orig_io == 0u) {
		klee_hap_i2c_wr32(bus, KLEE_HAP_I2C_OFF_IO_CONFIG, KLEE_HAP_I2C_IO_OPEN_DRAIN);
	}
	bus->last_io = klee_hap_i2c_rd32(bus, KLEE_HAP_I2C_OFF_IO_CONFIG);

	ctrl = orig_ctrl;
	ctrl &= ~(KLEE_HAP_I2C_CTRL_DIR_CHANGE | KLEE_HAP_I2C_CTRL_RS |
	    KLEE_HAP_I2C_CTRL_DMA_EN | KLEE_HAP_I2C_CTRL_DMAACK_EN |
	    KLEE_HAP_I2C_CTRL_ASYNC_MODE);
	ctrl |= KLEE_HAP_I2C_CTRL_ACKERR_DET_EN;
	klee_hap_i2c_wr32(bus, KLEE_HAP_I2C_OFF_CONTROL, ctrl);
	bus->last_ctrl = ctrl;

	slave_val = ((uint32_t)(bus->slave7 & 0x7fu)) << 1;
	klee_hap_i2c_wr32(bus,
	    bus->slave_addr_v1 ? KLEE_HAP_I2C_OFF_SLAVE_ADDR1 : KLEE_HAP_I2C_OFF_SLAVE_ADDR,
	    slave_val);
	bus->last_slave = slave_val;
	klee_hap_i2c_wr32(bus, KLEE_HAP_I2C_OFF_INTR_STAT, KLEE_HAP_I2C_INTR_ALL_CLR);
	clr_fifo = KLEE_HAP_I2C_FIFO_CLR | (bus->ch_offset != 0u ? KLEE_HAP_I2C_FIFO_CLR_MCH : 0u);
	klee_hap_i2c_wr32(bus, KLEE_HAP_I2C_OFF_FIFO_ADDR_CLR, clr_fifo);
	klee_hap_i2c_wr32(bus, KLEE_HAP_I2C_OFF_INTR_MASK, 0u);

	klee_hap_i2c_wr32(bus, KLEE_HAP_I2C_OFF_TRANSFER_LEN, (uint32_t)(1u + len));
	klee_hap_i2c_wr32(bus, KLEE_HAP_I2C_OFF_TRANSAC_LEN, 1u);
	klee_hap_i2c_wr8(bus, KLEE_HAP_I2C_OFF_DATA_PORT, reg);
	for (uint8_t i = 0; i < len; i++) {
		klee_hap_i2c_wr8(bus, KLEE_HAP_I2C_OFF_DATA_PORT, buf[i]);
	}

	start = KLEE_HAP_I2C_START_TRANSAC |
	    (bus->auto_restart ? KLEE_HAP_I2C_START_RS_MUL_TRIG : 0u);
	bus->last_start = start;
	klee_hap_i2c_wr32(bus, KLEE_HAP_I2C_OFF_START, start);
	rc = klee_hap_i2c_poll_stat(bus);
	klee_hap_i2c_wr32(bus, KLEE_HAP_I2C_OFF_IO_CONFIG, orig_io);
	klee_hap_i2c_wr32(bus, KLEE_HAP_I2C_OFF_CONTROL, orig_ctrl);
	klee_hap_i2c_wr32(bus, KLEE_HAP_I2C_OFF_INTR_MASK, orig_mask);
	klee_hap_i2c_unlock(bus);
	return rc;
}

static inline void
klee_hap_xnu_delay_us(void *ctx, uint32_t us)
{
	(void)ctx;
	spin_us(us);
}

static inline uint64_t
klee_hap_xnu_now_us(void *ctx)
{
	(void)ctx;
	return now_us();
}

/* --------------------------------------------------------------------------
 * XNU hooks matching haptic.c / /dev/darwin-haptic conventions
 * Gated by boot-arg `klee_haptic=0|1|2` (default 0: completely inert).
 * -------------------------------------------------------------------------- */
static LCK_GRP_DECLARE(klee_hap_i2c_lck_grp, "klee-haptic-i2c");
static LCK_MTX_DECLARE(klee_hap_i2c_lck_mtx, &klee_hap_i2c_lck_grp);
static struct klee_hap_dev klee_hap_global;
static struct klee_hap_i2c_bus klee_hap_global_bus;
static bool klee_hap_active;

static inline void
darwin_mt6899_haptic_init(void)
{
	uint32_t level = 0, rst_en = 0, timing;
	uint32_t orig_mode = 0, orig_dir = 0, orig_out = 0;
	const uint32_t rst_bit = 1u << KLEE_HAP_RESET_GPIO_PIN;
	const uint32_t mode2_off = KLEE_HAP_GPIO_MODE_BASE +
	    (KLEE_HAP_RESET_GPIO_PIN / 8u) * 0x10u;
	const uint32_t mode_shift = (KLEE_HAP_RESET_GPIO_PIN & 7u) * 4u;
	vm_offset_t gpio = 0;
	bool rst_applied = false;
	struct klee_hap_probe_info info;
	int rc;

	if (darwin_board() == NULL || darwin_board()->soc == NULL ||
	    strcmp(darwin_board()->soc, "mt6899") != 0) {
		return;
	}
	if (!PE_parse_boot_argn("klee_haptic", &level, sizeof(level)) || level == 0u) {
		return;
	}
	(void)PE_parse_boot_argn("klee_haptic_rst", &rst_en, sizeof(rst_en));

	memset(&klee_hap_global, 0, sizeof(klee_hap_global));
	memset(&klee_hap_global_bus, 0, sizeof(klee_hap_global_bus));
	klee_hap_klee_defaults(&klee_hap_global.params);

	klee_hap_global_bus.base = ml_io_map((vm_offset_t)KLEE_HAP_I2C_PHYS,
	    (vm_size_t)KLEE_HAP_I2C_SIZE);
	klee_hap_global_bus.ch_offset = 0u;
	klee_hap_global_bus.slave7 = KLEE_HAP_SLAVE_ADDR;
	klee_hap_global_bus.slave_addr_v1 = true;
	klee_hap_global_bus.auto_restart = true;
	klee_hap_global_bus.lock = &klee_hap_i2c_lck_mtx;

	if (klee_hap_global_bus.base == 0) {
		darwin_say("klee-haptic: failed to map i2c@%#llx\n", KLEE_HAP_I2C_PHYS);
		return;
	}
	/* Read and validate TIMING first before touching the remaining I2C registers. */
	timing = klee_hap_i2c_rd32(&klee_hap_global_bus, KLEE_HAP_I2C_OFF_TIMING);
	if (!klee_hap_i2c_timing_valid(timing)) {
		darwin_say("klee-haptic: i2c@%#llx TIMING=%#x (clock-gated, uninit, or bus fault); aborting\n",
		    KLEE_HAP_I2C_PHYS, timing);
		return;
	}
	darwin_say("klee-haptic: i2c@%#llx TIMING=%#x CTRL=%#x IO=%#x CLK_DIV=%#x "
	    "LTIMING=%#x HS=%#x FIFO=%#x STAT=%#x DBG=%#x\n",
	    KLEE_HAP_I2C_PHYS,
	    timing,
	    klee_hap_i2c_rd32(&klee_hap_global_bus, KLEE_HAP_I2C_OFF_CONTROL),
	    klee_hap_i2c_rd32(&klee_hap_global_bus, KLEE_HAP_I2C_OFF_IO_CONFIG),
	    klee_hap_i2c_rd32(&klee_hap_global_bus, KLEE_HAP_I2C_OFF_CLOCK_DIV),
	    klee_hap_i2c_rd32(&klee_hap_global_bus, KLEE_HAP_I2C_OFF_LTIMING),
	    klee_hap_i2c_rd32(&klee_hap_global_bus, KLEE_HAP_I2C_OFF_HS),
	    klee_hap_i2c_rd32(&klee_hap_global_bus, KLEE_HAP_I2C_OFF_FIFO_STAT),
	    klee_hap_i2c_rd32(&klee_hap_global_bus, KLEE_HAP_I2C_OFF_INTR_STAT),
	    klee_hap_i2c_rd32(&klee_hap_global_bus, KLEE_HAP_I2C_OFF_DEBUGSTAT));

	/* Snapshot reset-gpio (pin 22) and irq-gpio (pin 21) on gpio@10005000. */
	gpio = ml_io_map((vm_offset_t)KLEE_HAP_PINCTRL_PHYS, 0x1000u);
	if (gpio != 0) {
		uint32_t dir0 = *(volatile uint32_t *)(gpio + KLEE_HAP_GPIO_DIR_BASE);
		uint32_t do0 = *(volatile uint32_t *)(gpio + KLEE_HAP_GPIO_DO_BASE);
		uint32_t di0 = *(volatile uint32_t *)(gpio + KLEE_HAP_GPIO_DI_BASE);
		uint32_t mode2 = *(volatile uint32_t *)(gpio + mode2_off);

		orig_mode = (mode2 >> mode_shift) & 0xfu;
		orig_dir = (dir0 >> KLEE_HAP_RESET_GPIO_PIN) & 1u;
		orig_out = (do0 >> KLEE_HAP_RESET_GPIO_PIN) & 1u;
		darwin_say("klee-haptic: gpio22(rst) mode=%u dir=%u out=%u in=%u; "
		    "gpio21(irq) mode=%u dir=%u in=%u\n",
		    orig_mode, orig_dir, orig_out,
		    (di0 >> KLEE_HAP_RESET_GPIO_PIN) & 1u,
		    (mode2 >> ((KLEE_HAP_IRQ_GPIO_PIN & 7u) * 4u)) & 0xfu,
		    (dir0 >> KLEE_HAP_IRQ_GPIO_PIN) & 1u,
		    (di0 >> KLEE_HAP_IRQ_GPIO_PIN) & 1u);

		/*
		 * Independently gated hardware reset release (klee_haptic_rst=1).
		 * Uses verified atomic SET/CLR registers (touch_spi.c:758-763).
		 * Wait 8 ms (aw_haptic.c:371,390) — single bounded wait, zero loop.
		 */
		if (level >= 1u && rst_en == 1u) {
			if (orig_mode != 0u) {
				*(volatile uint32_t *)(gpio + mode2_off + KLEE_HAP_GPIO_REG_CLR) =
				    0xfu << mode_shift;
			}
			/* Drive latch HIGH before enabling output direction if currently input. */
			*(volatile uint32_t *)(gpio + KLEE_HAP_GPIO_DO0_SET) = rst_bit;
			if (orig_dir == 0u) {
				*(volatile uint32_t *)(gpio + KLEE_HAP_GPIO_DIR_BASE +
				    KLEE_HAP_GPIO_REG_SET) = rst_bit;
			}
			__asm__ volatile ("dsb sy" ::: "memory");
			rst_applied = true;
			spin_us(KLEE_HAP_HW_RESET_WAIT_US);
			{
				uint32_t ndir = (*(volatile uint32_t *)(gpio + KLEE_HAP_GPIO_DIR_BASE) >>
				    KLEE_HAP_RESET_GPIO_PIN) & 1u;
				uint32_t nout = (*(volatile uint32_t *)(gpio + KLEE_HAP_GPIO_DO_BASE) >>
				    KLEE_HAP_RESET_GPIO_PIN) & 1u;
				uint32_t nin = (*(volatile uint32_t *)(gpio + KLEE_HAP_GPIO_DI_BASE) >>
				    KLEE_HAP_RESET_GPIO_PIN) & 1u;
				uint32_t nmode = (*(volatile uint32_t *)(gpio + mode2_off) >>
				    mode_shift) & 0xfu;
				darwin_say("klee-haptic: gpio22(rst) released (DO0_SET=0x%x, wait=%uus): "
				    "mode=%u dir=%u out=%u in=%u\n",
				    KLEE_HAP_GPIO_DO0_SET, KLEE_HAP_HW_RESET_WAIT_US,
				    nmode, ndir, nout, nin);
			}
		}
	} else if (rst_en == 1u) {
		darwin_say("klee-haptic: warning: klee_haptic_rst=1 but gpio@%#llx map failed\n",
		    KLEE_HAP_PINCTRL_PHYS);
	}

	klee_hap_global.ops.ctx = &klee_hap_global_bus;
	klee_hap_global.ops.read_regs = klee_hap_i2c_read_regs;
	klee_hap_global.ops.write_regs = klee_hap_i2c_write_regs;
	klee_hap_global.ops.delay_us = klee_hap_xnu_delay_us;
	klee_hap_global.ops.now_us = klee_hap_xnu_now_us;

	rc = klee_hap_probe_readonly(&klee_hap_global, &info);
	if (rc != KLEE_HAP_OK) {
		darwin_say("klee-haptic: xfer fail rc=%d (%s) IO=%#x CTRL=%#x SLAVE_ADDR=%#x "
		    "CLOCK_DIV=%#x START=%#x INTR_STAT=%#x\n",
		    rc,
		    rc == KLEE_HAP_ERR_NACK ? "NACK" :
		    rc == KLEE_HAP_ERR_TIMEOUT ? "TIMEOUT" :
		    rc == KLEE_HAP_ERR_BAD_ID ? "BAD_ID" :
		    rc == KLEE_HAP_ERR_UNQUALIFIED ? "UNQUALIFIED" : "ERR",
		    klee_hap_global_bus.last_io,
		    klee_hap_global_bus.last_ctrl,
		    klee_hap_global_bus.last_slave,
		    klee_hap_global_bus.last_clkdiv,
		    klee_hap_global_bus.last_start,
		    klee_hap_global_bus.last_stat);
		if (rst_applied) {
			/* Roll back gpio22(rst) to its original state on probe failure. */
			*(volatile uint32_t *)(gpio + (orig_out ? KLEE_HAP_GPIO_DO0_SET :
			    KLEE_HAP_GPIO_DO0_CLR)) = rst_bit;
			if (orig_dir == 0u) {
				*(volatile uint32_t *)(gpio + KLEE_HAP_GPIO_DIR_BASE +
				    KLEE_HAP_GPIO_REG_CLR) = rst_bit;
			}
			if (orig_mode != 0u) {
				*(volatile uint32_t *)(gpio + mode2_off + KLEE_HAP_GPIO_REG_CLR) =
				    0xfu << mode_shift;
				*(volatile uint32_t *)(gpio + mode2_off + KLEE_HAP_GPIO_REG_SET) =
				    orig_mode << mode_shift;
			}
			__asm__ volatile ("dsb sy" ::: "memory");
			darwin_say("klee-haptic: gpio22(rst) rollback (probe rc=%d): "
			    "mode=%u dir=%u out=%u in=%u\n",
			    rc,
			    (*(volatile uint32_t *)(gpio + mode2_off) >> mode_shift) & 0xfu,
			    (*(volatile uint32_t *)(gpio + KLEE_HAP_GPIO_DIR_BASE) >>
			        KLEE_HAP_RESET_GPIO_PIN) & 1u,
			    (*(volatile uint32_t *)(gpio + KLEE_HAP_GPIO_DO_BASE) >>
			        KLEE_HAP_RESET_GPIO_PIN) & 1u,
			    (*(volatile uint32_t *)(gpio + KLEE_HAP_GPIO_DI_BASE) >>
			        KLEE_HAP_RESET_GPIO_PIN) & 1u);
		}
	}
	darwin_say("klee-haptic: probe rc=%d id=0x%02x id0=%#x efcfg6=%#x sysst=%#x sysst2=%#x "
	    "glbrd5=%#x qual=%d fault=%d\n",
	    rc, info.chip_id, info.id0, info.efcfg6, info.sysst, info.sysst2,
	    info.glbrd5, info.qualified ? 1 : 0, info.fault_active ? 1 : 0);
	/* Keep klee_haptic=1 strictly read-only on AW86927 I2C registers even when klee_haptic_rst=1. */
	if (level == 1u || rc != KLEE_HAP_OK || !info.is_aw86927) {
		return;
	}

	uint64_t t_init = now_us();
	uint32_t buzz = 0u, vbat_mv = 0u;

	rc = klee_hap_init(&klee_hap_global);
	if (rc != KLEE_HAP_OK) {
		darwin_say("klee-haptic: init failed rc=%d dt=%lluus\n",
		    rc, (unsigned long long)(now_us() - t_init));
		return;
	}
	klee_hap_active = true;
	(void)klee_hap_read_vbat_mv(&klee_hap_global, &vbat_mv);
	darwin_say("klee-haptic: AW86927 initialized (bst_vol=%#x drv1=%#x drv2=%#x d2s=%u "
	    "vbat=%umV dt=%lluus)\n",
	    klee_hap_global.params.bst_vol_default, klee_hap_global.params.cont_drv1_lvl,
	    klee_hap_global.params.cont_drv2_lvl, klee_hap_global.params.d2s_gain,
	    vbat_mv, (unsigned long long)(now_us() - t_init));

	/* Optional single bounded buzz check (klee_haptic_buzz=1, default 0) */
	if (PE_parse_boot_argn("klee_haptic_buzz", &buzz, sizeof(buzz)) && buzz == 1u) {
		uint64_t t_buzz = now_us();
		int brc = klee_hap_play_cont(&klee_hap_global, 0x50u, 40u);
		darwin_say("klee-haptic: boot buzz rc=%d gain=0x50 dur=40ms dt=%lluus\n",
		    brc, (unsigned long long)(now_us() - t_buzz));
		if (brc != KLEE_HAP_OK) {
			(void)klee_hap_stop(&klee_hap_global);
		}
	}
}

static inline void
darwin_mt6899_haptic_pretend(uint32_t peak)
{
	uint32_t gain;

	if (!klee_hap_active || peak <= 256u) {
		return;
	}
	gain = peak >= (32767u / 3u) ? KLEE_HAP_SAFE_MAX_GAIN :
	    (KLEE_HAP_SAFE_MAX_GAIN * 5u / 8u) +
	    ((KLEE_HAP_SAFE_MAX_GAIN - (KLEE_HAP_SAFE_MAX_GAIN * 5u / 8u)) * peak) / (32767u / 3u);
	(void)klee_hap_play_cont(&klee_hap_global, gain, 20u);
}

static inline void
darwin_mt6899_haptic_quiesce(void)
{
	if (!klee_hap_active) {
		return;
	}
	(void)klee_hap_stop(&klee_hap_global);
	klee_hap_active = false;
}

#endif /* !KLEE_HAPTIC_HOST_TEST */

#endif /* _DARWIN_MT6899_HAPTIC_H */
