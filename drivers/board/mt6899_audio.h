/*
 * MediaTek MT6899 (POCO X8 Pro / klee) Audio Front-End (AFE) driver header.
 *
 * Boot-arg gated (default OFF — zero MMIO accesses when unset or 0):
 *   klee_audio=0      disabled (default)
 *   klee_audio=1      Step 1: strictly READ-ONLY probe of AFE/ETDM/ADDA/IRQ/CLK state
 *   klee_audio=2      Step 2: DL1 48 kHz 16-bit stereo Audio SRAM ring buffer setup,
 *                     speaker/mic routing helper, and darwin_audio_set_sink() wiring
 *   klee_audio_i2s=N  select I2SOUT port for speaker routing in Step 2 (0,1,2,4; default 0)
 *   klee_audio_sram=1 allow read-only probe of Audio SRAM first 16 B in Step 1 (caution:
 *                     only set once AFE/SRAM power & clock domain are known active)
 *   klee_audio_en=1   in Step 2, actually assert DL1_ON (bit 28 of AFE_DL1_CON0) and
 *                     enable selected ETDM_OUT path (default 0: configure ring + sink only,
 *                     keep DL1_ON cleared until smart PA & clocks are verified)
 *
 * Every offset and bitfield below was verified directly against official klee MiCode:
 *   refs-micode/MTK_kernel_device_modules/sound/soc/mediatek/mt6899/mt6899-reg.h
 *   refs-micode/MTK_kernel_device_modules/sound/soc/mediatek/mt6899/mt6899-afe-clk.h
 *   refs-micode/MTK_kernel_device_modules/sound/soc/mediatek/mt6899/mt6899-afe-common.h
 *   refs-micode/MTK_kernel_device_modules/sound/soc/mediatek/mt6899/mt6899-interconnection.h
 *   refs-micode/MTK_kernel_device_modules/sound/soc/mediatek/mt6899/mt6899-afe-pcm.c
 *   refs-micode/MTK_kernel_device_modules/sound/soc/mediatek/mt6899/mt6899-dai-adda.c
 *   refs-micode/MTK_kernel_device_modules/sound/soc/mediatek/mt6899/mt6899-dai-i2s.c
 *   refs-micode/MTK_kernel_device_modules/sound/soc/codecs/mt6368.h
 *   refs-micode/MTK_kernel_device_modules/sound/soc/codecs/pa_combine/fs19xx/fs1958.c
 *   refs-micode/MTK_kernel_device_modules/sound/soc/codecs/pa_combine/aw882xx/aw882xx_init.h
 *   refs-xaga/klee-hw-facts.md & hakios-klee/docs/device-proc-iomem-full.txt
 *
 * VERIFIED PHASE 4 LIVE AUDIO NODES (read-only DT & sysfs on klee):
 *   - Smart PAs: aw882xx@6-0034, aw882xx@6-0035, fs19xx@6-0050, fs19xx@6-0051
 *   - Analog switch: et7480@13-0042
 *   - Machine driver: mt6899-mt6368-sound
 *   - Audio SRAM (0x11060000) is ABSENT from /proc/iomem; ATF
 *     MTK_AUDIO_SMC_OP_SRAM_REQUEST is required before SRAM access.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Portions derived from GPL-2.0-only MediaTek kernel device module sources:
 *   Copyright (C) MediaTek Inc. (mt6899-reg.h, mt6899-afe-clk.h, mt6899-afe-pcm.c,
 *   mt6899-dai-adda.c, mt6899-dai-i2s.c)
 */
#ifndef _DARWIN_MT6899_AUDIO_H
#define _DARWIN_MT6899_AUDIO_H

#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/board/audio.h>

#include "kernel.h"
#include "log.h"

/* ============================================================================
 * Physical Bases & Interrupts (live DT / /proc/iomem on klee)
 * ============================================================================ */

#define KLEE_AUD_AFE_PHYS               0x11050000ULL   /* mt6899-afe-pcm@11050000 */
#define KLEE_AUD_AFE_SIZE               0x00010000u
#define KLEE_AUD_AFE_IRQ_SPI            0x2bdu          /* 701 decimal (from DT) */

#define KLEE_AUD_SRAM_PHYS              0x11060000ULL   /* audio-sram@11060000 */
#define KLEE_AUD_SRAM_SIZE              0x00014000u     /* 80 KiB */

#define KLEE_AUD_TOPCKGEN_PHYS          0x10000000ULL   /* TOPCKGEN (mt6899-afe-clk.h) */
#define KLEE_AUD_TOPCKGEN_SIZE          0x00001000u
#define KLEE_AUD_APMIXED_PHYS           0x1000c000ULL   /* APMIXED (mt6899-afe-clk.h) */
#define KLEE_AUD_APMIXED_SIZE           0x00001000u

#define KLEE_AUD_SMARTPA_I2C_PHYS       0x11e00000ULL   /* i2c@11e00000 */
#define KLEE_AUD_SMARTPA_I2C_SIZE       0x00001000u
#define KLEE_AUD_FS19XX_ADDR0           0x50u           /* fs19xx@6-0050 (live DT) */
#define KLEE_AUD_FS19XX_ADDR1           0x51u           /* fs19xx@6-0051 (live DT) */
#define KLEE_AUD_AW882XX_ADDR           0x34u           /* aw882xx@6-0034 (also 0x35) */
#define KLEE_AUD_ET7480_I2C13_ADDR      0x42u           /* et7480@13-0042 (live DT) */

/* ============================================================================
 * TOPCKGEN & APMIXED Clock Registers (mt6899-afe-clk.h)
 * ============================================================================ */

#define KLEE_AP_PLL_CON3                0x000cu
#define KLEE_APLL1_TUNER_CON0           0x0040u
#define KLEE_APLL2_TUNER_CON0           0x0044u
#define KLEE_APLL1_CON0                 0x0328u
#define KLEE_APLL1_CON1                 0x032cu
#define KLEE_APLL1_CON2                 0x0330u
#define KLEE_APLL1_CON4                 0x0338u
#define KLEE_APLL2_CON0                 0x033cu
#define KLEE_APLL2_CON1                 0x0340u
#define KLEE_APLL2_CON2                 0x0344u
#define KLEE_APLL2_CON4                 0x034cu

#define KLEE_TOP_CLK_CFG_UPDATE1        0x0008u
#define KLEE_TOP_CLK_CFG_9              0x00a0u
#define KLEE_TOP_CLK_CFG_11             0x00c0u
#define KLEE_TOP_CLK_CFG_12             0x00d0u
#define KLEE_TOP_CLK_CFG_13             0x00e0u
#define KLEE_TOP_CLK_AUDDIV_0           0x0320u
#define KLEE_TOP_CLK_AUDDIV_1           0x0324u
#define KLEE_TOP_CLK_AUDDIV_2           0x0328u
#define KLEE_TOP_CKSYS_AUD_TOP_CFG      0x032cu
#define KLEE_TOP_CKSYS_AUD_TOP_MON      0x0330u
#define KLEE_TOP_CLK_AUDDIV_3           0x0334u
#define KLEE_TOP_CLK_AUDDIV_4           0x0338u
#define KLEE_TOP_CLK_AUDDIV_5           0x033cu
#define KLEE_TOP_CLK_PDN_REG            0x0400u

/* ============================================================================
 * AFE Clock / Top Control & Sinegen (mt6899-reg.h lines 38448-38473)
 * ============================================================================ */

#define KLEE_AUDIO_TOP_CON0             0x0000u
#define KLEE_AUDIO_TOP_CON1             0x0004u
#define KLEE_AUDIO_TOP_CON2             0x0008u
#define KLEE_AUDIO_TOP_CON3             0x000cu
#define KLEE_AUDIO_TOP_CON4             0x0010u
#define KLEE_AUDIO_ENGEN_CON0           0x0014u
#define KLEE_AUDIO_ENGEN_CON0_USER1     0x0018u
#define KLEE_AUDIO_ENGEN_CON0_USER2     0x001cu
#define KLEE_AFE_SINEGEN_CON0           0x0020u
#define KLEE_AFE_SINEGEN_CON1           0x0024u
#define KLEE_AFE_SINEGEN_CON2           0x0028u
#define KLEE_AFE_SINEGEN_CON3           0x002cu
#define KLEE_AUDIO_ENGEN_CON0_MON       0x007cu

/* AUDIO_TOP_CON0 key PDN bits (1 = powered down / gated) */
#define KLEE_PDN_DL1_DAC_TML            (1u << 2)
#define KLEE_PDN_DL1_DAC_HIRES          (1u << 3)
#define KLEE_PDN_DL1_DAC                (1u << 4)
#define KLEE_PDN_DL1_PREDIS             (1u << 5)
#define KLEE_PDN_DL1_NLE                (1u << 6)
#define KLEE_PDN_DL0_DAC_TML            (1u << 7)
#define KLEE_PDN_DL0_DAC_HIRES          (1u << 8)
#define KLEE_PDN_DL0_DAC                (1u << 9)
#define KLEE_PDN_DL0_PREDIS             (1u << 10)
#define KLEE_PDN_DL0_NLE                (1u << 11)
#define KLEE_PDN_HW_GAIN01              (1u << 21)
#define KLEE_PDN_MTKAIFV4               (1u << 25)

/* AUDIO_TOP_CON1 key PDN bits */
#define KLEE_PDN_UL1_ADC                (1u << 19)
#define KLEE_PDN_UL0_ADC                (1u << 23)

/* AUDIO_TOP_CON2 ETDM PDN bits */
#define KLEE_PDN_ETDM_IN6               (1u << 7)
#define KLEE_PDN_ETDM_IN4               (1u << 9)
#define KLEE_PDN_ETDM_IN2               (1u << 11)
#define KLEE_PDN_ETDM_IN1               (1u << 12)
#define KLEE_PDN_ETDM_IN0               (1u << 13)
#define KLEE_PDN_ETDM_OUT6              (1u << 15)
#define KLEE_PDN_ETDM_OUT4              (1u << 17)
#define KLEE_PDN_ETDM_OUT2              (1u << 19)
#define KLEE_PDN_ETDM_OUT1              (1u << 20)
#define KLEE_PDN_ETDM_OUT0              (1u << 21)
#define KLEE_PDN_TDM_OUT                (1u << 24)

/* AUDIO_TOP_CON4 / AUDIO_ENGEN_CON0 key bits */
#define KLEE_CG_AUDIO_HOPPING_CK        (1u << 0)
#define KLEE_CG_AUDIO_F26M_CK           (1u << 1)
#define KLEE_CG_APLL1_CK                (1u << 2)
#define KLEE_CG_APLL2_CK                (1u << 3)
#define KLEE_CG_H208M_CK                (1u << 4)
#define KLEE_ENGEN_26M_EN_ON            (1u << 0)
#define KLEE_ENGEN_F3P25M_EN_ON         (1u << 1)
#define KLEE_ENGEN_APLL1_EN_ON          (1u << 2)
#define KLEE_ENGEN_APLL2_EN_ON          (1u << 3)

/* ============================================================================
 * ADDA & MTKAIFv4 Registers (mt6899-reg.h)
 * ============================================================================ */

#define KLEE_AFE_ADDA_DL_SRC_CON0       0x04d0u
#define KLEE_AFE_ADDA_DL_SRC_CON1       0x04d4u
#define KLEE_AFE_ADDA_DL_SDM_DCCOMP_CON 0x04ecu
#define KLEE_AFE_ADDA_UL0_SRC_CON0      0x0bd0u
#define KLEE_AFE_ADDA_UL1_SRC_CON0      0x0c50u
#define KLEE_AFE_MTKAIF0_CFG0           0x1190u
#define KLEE_AFE_MTKAIF0_TX_CFG0        0x1194u
#define KLEE_AFE_MTKAIF0_RX_CFG0        0x1198u
#define KLEE_AFE_ADDA_MTKAIFV4_TX_CFG0  0x1280u
#define KLEE_AFE_ADDA_MTKAIFV4_RX_CFG0  0x1288u

#define KLEE_ADDA_DL_INPUT_MODE_SFT     24u
#define KLEE_ADDA_DL_GAIN_ON_PRE        (1u << 1)
#define KLEE_ADDA_DL_SRC_ON_PRE         (1u << 0)

/* Verified from mt6899-dai-adda.c lines 59, 72, 85 */
#define KLEE_ADDA_DL_RATE_48K           10u
#define KLEE_ADDA_UL_RATE_48K           3u
#define KLEE_MTKAIF_RATE_48K            5u

/* ============================================================================
 * ETDM / I2S Registers (mt6899-reg.h lines 38788-38902)
 * ============================================================================ */

#define KLEE_ETDM_IN0_CON0              0x1300u
#define KLEE_ETDM_IN1_CON0              0x1330u
#define KLEE_ETDM_IN2_CON0              0x1360u
#define KLEE_ETDM_IN4_CON0              0x13c0u

#define KLEE_ETDM_OUT0_CON0             0x1480u
#define KLEE_ETDM_OUT0_CON4             0x1490u
#define KLEE_ETDM_OUT1_CON0             0x14c0u
#define KLEE_ETDM_OUT1_CON4             0x14d0u
#define KLEE_ETDM_OUT2_CON0             0x1500u
#define KLEE_ETDM_OUT2_CON4             0x1510u
#define KLEE_ETDM_OUT4_CON0             0x1580u
#define KLEE_ETDM_OUT4_CON4             0x1590u
#define KLEE_ETDM_OUT6_CON0             0x1600u
#define KLEE_ETDM_OUT6_CON4             0x1610u
#define KLEE_ETDM_0_3_COWORK_CON0       0x1680u
#define KLEE_ETDM_4_7_COWORK_CON0       0x1690u

/* ETDM_OUTx_CON0 bitfields (mt6899-reg.h lines 4192-4227) */
#define KLEE_ETDM_OUT_EN                (1u << 0)
#define KLEE_ETDM_OUT_SYNC_MODE         (1u << 1)
#define KLEE_ETDM_OUT_SOFT_RST          (1u << 4)
#define KLEE_ETDM_OUT_SLAVE_MODE        (1u << 5)
#define KLEE_ETDM_OUT_FMT_SFT           6u
#define KLEE_ETDM_OUT_BIT_LEN_SFT       11u     /* bits - 1 */
#define KLEE_ETDM_OUT_WORD_LEN_SFT      16u     /* bits - 1 */
#define KLEE_ETDM_OUT_CH_NUM_SFT        23u     /* channels - 1 */
#define KLEE_ETDM_OUT_RELATCH_DOM_SFT   28u

/* ETDM_OUTx_CON4 bitfields (mt6899-reg.h lines 4363-4390) */
#define KLEE_ETDM_OUT_FS_TIMING_SFT     0u
#define KLEE_ETDM_OUT_CLK_SRC_SFT       6u
#define KLEE_ETDM_RATE_48K              5u      /* verified: mt6899-dai-i2s.c line 39 */

/* ============================================================================
 * Interconnection Matrix (mt6899-reg.h & mt6899-interconnection.h)
 * ============================================================================ */

/* Input port bit positions inside *_0 (ports 0..31) and *_1 (ports 32..63) */
#define KLEE_I_ADDA_UL_CH1              16u     /* in AFE_CONNxxx_0 */
#define KLEE_I_ADDA_UL_CH2              17u     /* in AFE_CONNxxx_0 */
#define KLEE_I_DL0_CH1                  0u      /* in AFE_CONNxxx_1 (32 - 32) */
#define KLEE_I_DL0_CH2                  1u      /* in AFE_CONNxxx_1 (33 - 32) */
#define KLEE_I_DL1_CH1                  2u      /* in AFE_CONNxxx_1 (34 - 32) */
#define KLEE_I_DL1_CH2                  3u      /* in AFE_CONNxxx_1 (35 - 32) */
#define KLEE_I_I2SIN0_CH1               6u      /* in AFE_CONNxxx_4 (134 - 128) */
#define KLEE_I_I2SIN0_CH2               7u      /* in AFE_CONNxxx_4 (135 - 128) */

/* Output port route registers */
#define KLEE_AFE_CONN014_1              0x2244u /* ADDA_DL CH1 (mt6899-dai-adda.c:217) */
#define KLEE_AFE_CONN015_1              0x2264u /* ADDA_DL CH2 (mt6899-dai-adda.c:250) */
#define KLEE_AFE_CONN018_0              0x22c0u /* VUL0 CH1 (mt6899-afe-pcm.c:1852) */
#define KLEE_AFE_CONN019_0              0x22e0u /* VUL0 CH2 (mt6899-afe-pcm.c:1899) */
#define KLEE_AFE_CONN036_0              0x2500u /* VUL9 CH1 (mt6899-afe-pcm.c:2289) */
#define KLEE_AFE_CONN037_0              0x2520u /* VUL9 CH2 (mt6899-afe-pcm.c:2300) */
#define KLEE_AFE_CONN108_1              0x2e04u /* I2SOUT0 CH1 (mt6899-dai-i2s.c:1509) */
#define KLEE_AFE_CONN109_1              0x2e24u /* I2SOUT0 CH2 (mt6899-dai-i2s.c:1538) */
#define KLEE_AFE_CONN110_1              0x2e44u /* I2SOUT1 CH1 (mt6899-dai-i2s.c:1571) */
#define KLEE_AFE_CONN111_1              0x2e64u /* I2SOUT1 CH2 (mt6899-dai-i2s.c:1592) */
#define KLEE_AFE_CONN112_1              0x2e84u /* I2SOUT2 CH1 (mt6899-dai-i2s.c:1617) */
#define KLEE_AFE_CONN113_1              0x2ea4u /* I2SOUT2 CH2 (mt6899-dai-i2s.c:1638) */
#define KLEE_AFE_CONN116_1              0x2f04u /* I2SOUT4 CH1 (mt6899-dai-i2s.c:1663) */
#define KLEE_AFE_CONN117_1              0x2f24u /* I2SOUT4 CH2 (mt6899-dai-i2s.c:1691) */
#define KLEE_AFE_CONN120_1              0x2f84u /* I2SOUT6 CH1 */
#define KLEE_AFE_CONN121_1              0x2fa4u /* I2SOUT6 CH2 */
#define KLEE_AFE_CONN_24BIT_0           0x4100u
#define KLEE_AFE_CONN_24BIT_1           0x4104u

/* ============================================================================
 * MEMIF / DL0 / DL1 / VUL0 / VUL1 / VUL2 / VUL9 & SRAM Control (mt6899-reg.h)
 * ============================================================================ */

#define KLEE_AFE_MEMIF_CON0             0x4400u
#define KLEE_MEMIF_SYSRAM_SIGN          (1u << 0)
#define KLEE_MEMIF_CPU_HD_ALIGN         (1u << 1)
#define KLEE_MEMIF_CPU_COMPACT_MODE     (1u << 2) /* 0 = normal mode (16-bit/32-bit standard) */

#define KLEE_AFE_DL0_BASE_MSB           0x4440u
#define KLEE_AFE_DL0_BASE               0x4444u
#define KLEE_AFE_DL0_CUR_MSB            0x4448u
#define KLEE_AFE_DL0_CUR                0x444cu
#define KLEE_AFE_DL0_END_MSB            0x4450u
#define KLEE_AFE_DL0_END                0x4454u
#define KLEE_AFE_DL0_CON0               0x4460u

#define KLEE_AFE_DL1_BASE_MSB           0x4470u
#define KLEE_AFE_DL1_BASE               0x4474u
#define KLEE_AFE_DL1_CUR_MSB            0x4478u
#define KLEE_AFE_DL1_CUR                0x447cu
#define KLEE_AFE_DL1_END_MSB            0x4480u
#define KLEE_AFE_DL1_END                0x4484u
#define KLEE_AFE_DL1_CON0               0x4490u

#define KLEE_AFE_VUL0_BASE_MSB          0x4d60u
#define KLEE_AFE_VUL0_BASE              0x4d64u
#define KLEE_AFE_VUL0_CUR_MSB           0x4d68u
#define KLEE_AFE_VUL0_CUR               0x4d6cu
#define KLEE_AFE_VUL0_END_MSB           0x4d70u
#define KLEE_AFE_VUL0_END               0x4d74u
#define KLEE_AFE_VUL0_CON0              0x4d80u

#define KLEE_AFE_VUL1_BASE_MSB          0x4d90u
#define KLEE_AFE_VUL1_BASE              0x4d94u
#define KLEE_AFE_VUL1_CUR_MSB           0x4d98u
#define KLEE_AFE_VUL1_CUR               0x4d9cu
#define KLEE_AFE_VUL1_END_MSB           0x4da0u
#define KLEE_AFE_VUL1_END               0x4da4u
#define KLEE_AFE_VUL1_CON0              0x4db0u

#define KLEE_AFE_VUL2_BASE_MSB          0x4dc0u
#define KLEE_AFE_VUL2_BASE              0x4dc4u
#define KLEE_AFE_VUL2_CUR_MSB           0x4dc8u
#define KLEE_AFE_VUL2_CUR               0x4dccu
#define KLEE_AFE_VUL2_END_MSB           0x4dd0u
#define KLEE_AFE_VUL2_END               0x4dd4u
#define KLEE_AFE_VUL2_CON0              0x4de0u

#define KLEE_AFE_VUL9_BASE_MSB          0x4f10u
#define KLEE_AFE_VUL9_BASE              0x4f14u
#define KLEE_AFE_VUL9_CUR_MSB           0x4f18u
#define KLEE_AFE_VUL9_CUR               0x4f1cu
#define KLEE_AFE_VUL9_END_MSB           0x4f20u
#define KLEE_AFE_VUL9_END               0x4f24u
#define KLEE_AFE_VUL9_CON0              0x4f30u

#define KLEE_AFE_SRAM_BOUND             0x5620u
#define KLEE_AFE_SE_SECURE_CON0         0x5630u
#define KLEE_AFE_SE_SECURE_CON1         0x5634u
#define KLEE_AFE_SE_SECURE_CON2         0x5638u
#define KLEE_AFE_SE_SECURE_CON3         0x563cu

/* DL1_CON0 bitfields (mt6899-reg.h lines 31736-31772; identical layout for DL0/VUL*) */
#define KLEE_DL1_HD_MODE_SFT            0u      /* 0 = 16-bit, 1 = 32-bit/24-bit */
#define KLEE_DL1_HD_MODE_MASK           (0x3u << 0)
#define KLEE_DL1_HALIGN                 (1u << 2)
#define KLEE_DL1_NORMAL_MODE            (1u << 3) /* 1 = MTK_AUDIO_SRAM_NORMAL_MODE */
#define KLEE_DL1_MONO                   (1u << 4) /* 0 = stereo */
#define KLEE_DL1_PBUF_SIZE_SFT          5u      /* 0=32B, 1=64B, 2=128B, 3=256B */
#define KLEE_DL1_PBUF_SIZE_MASK         (0x3u << 5)
#define KLEE_DL1_SW_CLEAR_BUF_EMPTY     (1u << 7)
#define KLEE_DL1_SEL_FS_SFT             8u
#define KLEE_DL1_SEL_FS_MASK            (0x1fu << 8)
#define KLEE_DL1_SEL_DOMAIN_SFT         13u
#define KLEE_DL1_MAXLEN_SFT             16u     /* 0=0B, 1=16B, 2=32B, 3=64B */
#define KLEE_DL1_MINLEN_SFT             20u     /* 1=16B, 2=32B, 3=64B */
#define KLEE_DL1_ON                     (1u << 28)

/*
 * NOTE: MTK_AFE_IPM2P0_RATE_48K is referenced by mt6899-afe-control.c:73 from
 * sound/soc/mediatek/common/mtk-afe-fe-dai.h (not shipped in refs-micode).
 * Value 10 matches MTK_AFE_ADDA_DL_RATE_48K (mt6899-dai-adda.c:59) and mainline
 * MTK_AFE_RATE_48K = 10. Confirm against AFE_DL1_CON0 readback in klee_audio=1.
 */
#define KLEE_AFE_IPM2P0_RATE_48K_EST    10u

/* ============================================================================
 * AFE IRQ Control (mt6899-reg.h lines 40037-40045 & mt6899-afe-pcm.c:4350-4802)
 *   MT6899_MEMIF_DL0 -> MT6899_IRQ_0
 *   MT6899_MEMIF_DL1 -> MT6899_IRQ_1
 *   MT6899_MEMIF_VUL0 -> MT6899_IRQ_13
 *   MT6899_MEMIF_VUL1 -> MT6899_IRQ_14
 *   MT6899_MEMIF_VUL9 -> MT6899_IRQ_22
 * ============================================================================ */

#define KLEE_AFE_IRQ_MCU_EN             0x9d00u
#define KLEE_AFE_IRQ1_MCU_EN            (1u << 1)
#define KLEE_AFE_IRQ_MCU_SCP_EN         0x9d0cu
#define KLEE_AFE_IRQ_MCU_STATUS         0x9d20u
#define KLEE_AFE_IRQ0_MCU_CFG0          0x9d40u
#define KLEE_AFE_IRQ0_MCU_CFG1          0x9d44u
#define KLEE_AFE_IRQ1_MCU_CFG0          0x9d48u
#define KLEE_AFE_IRQ1_MCU_CFG1          0x9d4cu
#define KLEE_AFE_IRQ2_MCU_CFG0          0x9d50u
#define KLEE_AFE_IRQ2_MCU_CFG1          0x9d54u
#define KLEE_AFE_IRQ3_MCU_CFG0          0x9d58u
#define KLEE_AFE_IRQ3_MCU_CFG1          0x9d5cu

#define KLEE_AFE_IRQ_MCU_ON             (1u << 0)
#define KLEE_AFE_IRQ_MCU_FS_SFT         4u
#define KLEE_AFE_IRQ_MCU_DOMAIN_SFT     9u
#define KLEE_AFE_IRQ_CNT_MASK           0x00ffffffu
#define KLEE_AFE_IRQ_MISS_FLAG_CLR      (1u << 30)
#define KLEE_AFE_IRQ_CLR_CFG            (1u << 31)

/* ============================================================================
 * Smart PA (i2c@11e00000) & MT6368 Codec Init Notes (NOT executed here)
 *
 * klee DT enables both candidates on i2c@11e00000:
 *   1. FourSemi FS19xx (fs19xx_smartpa@0x50 / 0x51, status="ok"):
 *      - Driver: sound/soc/codecs/pa_combine/fs19xx/fs1958.c (16-bit BE regs)
 *      - Dev ID: FS1958_DEV_ID = 0x17 (reg FS19XX_REVID = 0x04)
 *      - Init order: soft reset (PWRCTRL 0x10 bit 1 = I2CR), wait CHIPINI
 *        (0x0E == 0x0003 or 0x0300), read dtype, program I2SCTRL (0x17, 48 kHz
 *        srate code = 0x9), PLLCTRL1..3 (0xA1..0xA3) from BCLK table, unmute
 *        DACCTRL (0x30 = 0x0310), enable OSC/VBG/PLL/BST/AMP in SYSCTRL (0x11).
 *      - Requires fs19xx.fsm vendor firmware blob for tuned speaker protection.
 *   2. Awinic AW882xx (aw882xx_smartpa@0x34, status="okay"):
 *      - Driver: sound/soc/codecs/pa_combine/aw882xx/aw882xx_init.h (16-bit regs)
 *      - Common regs: SOFT_RST=0x00 (0x55aa), SYSST=0x01, SYSINT=0x02,
 *        SYSINTM=0x03, SYSCTRL=0x04, SYSCTRL2=0x05, I2SCTRL1=0x06,
 *        VBAT=0x21, TEMP=0x22, BSTCTRL2=0x61, LOCKH=0x78, LOCKL=0x7C.
 *      - Known PIDs: 0x1852, 0x2013, 0x2032, 0x2055/0x2055A, 0x2071, 0x2113.
 *      - Requires vendor acf/monitor binary for safe boost/Vmax/thermal limits.
 *   3. MT6368 PMIC Audio Codec (SPMI, mt6368.h):
 *      - HWCID0 = 0x08
 *      - AFE_UL_DL_CON0 = 0x2388, AFE_DL_SRC2_CON0 = 0x2389,
 *        AFE_UL_SRC_CON0 = 0x238a, AFE_TOP_CON0 = 0x238e,
 *        AFE_ADDA_MTKAIF_FIFO_CFG0 = 0x23af, AFE_ADDA_MTKAIF_CFG0 = 0x23bc.
 *      - Speaker path uses external smart PA over ETDM/I2S; MT6368 handles
 *        analog mic (UL0/UL1 over MTKAIFv4) and earpiece/headset paths.
 *
 *   SMC SRAM power note (mt6899-afe-clk.c:517):
 *     Android calls arm_smccc_smc(MTK_SIP_AUDIO_CONTROL,
 *     MTK_AUDIO_SMC_OP_SRAM_REQUEST, ...) before SRAM use. Values live in
 *     external MTK ATF headers not present in refs-micode.
 * ============================================================================ */

/* DL1 48 kHz 16-bit stereo ring buffer geometry inside Audio SRAM */
#define KLEE_DL1_RING_OFFSET            0x0000u
#define KLEE_DL1_RING_BYTES             0x0000c000u     /* 48 KiB (12,288 stereo frames = 256 ms) */
#define KLEE_DL1_PERIOD_FRAMES          480u            /* 10 ms at 48 kHz */
#define KLEE_DL1_SAMPLE_RATE            48000u
#define KLEE_DL1_FRAME_BYTES            4u              /* 16-bit stereo (DARWIN_AUDIO_FRAME) */

static vm_offset_t klee_aud_afe_va;
static vm_offset_t klee_aud_sram_va;
static vm_offset_t klee_aud_top_va;
static uint32_t klee_aud_mode;
static uint32_t klee_aud_i2s_out;
static bool klee_aud_dl1_enabled;
static bool klee_aud_routed;
static bool klee_aud_sink_registered;
static uint32_t klee_aud_wr_off;        /* byte offset in [0, KLEE_DL1_RING_BYTES) */
static uint64_t klee_aud_frames_written;

static inline uint32_t
klee_aud_rd32(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static inline void
klee_aud_dsb(void)
{
	__asm__ volatile ("dsb sy" ::: "memory");
}

static inline void
klee_aud_wr32(vm_offset_t base, uint32_t off, uint32_t val)
{
	*(volatile uint32_t *)(base + off) = val;
	klee_aud_dsb();
}

static inline bool
klee_aud_i2sout_valid(uint32_t idx)
{
	return idx == 0u || idx == 1u || idx == 2u || idx == 4u || idx == 6u;
}

static inline uint32_t
klee_aud_i2sout_conn_ch1(uint32_t idx)
{
	switch (idx) {
	case 1: return KLEE_AFE_CONN110_1;
	case 2: return KLEE_AFE_CONN112_1;
	case 4: return KLEE_AFE_CONN116_1;
	case 6: return KLEE_AFE_CONN120_1;
	case 0:
	default: return KLEE_AFE_CONN108_1;
	}
}

static inline uint32_t
klee_aud_i2sout_conn_ch2(uint32_t idx)
{
	return klee_aud_i2sout_conn_ch1(idx) + 0x20u;
}

static inline uint32_t
klee_aud_etdm_out_con0(uint32_t idx)
{
	switch (idx) {
	case 1: return KLEE_ETDM_OUT1_CON0;
	case 2: return KLEE_ETDM_OUT2_CON0;
	case 4: return KLEE_ETDM_OUT4_CON0;
	case 6: return KLEE_ETDM_OUT6_CON0;
	case 0:
	default: return KLEE_ETDM_OUT0_CON0;
	}
}

/* ============================================================================
 * Step 1 (klee_audio=1): Strictly read-only hardware state probe
 * ============================================================================ */

static inline void
mt6899_audio_probe_readonly(void)
{
	uint32_t allow_sram = 0;

	PE_parse_boot_argn("klee_audio_sram", &allow_sram, sizeof(allow_sram));
	darwin_say("klee-audio: === Step 1 READ-ONLY PROBE (AFE %#llx, SRAM %#llx) ===\n",
	    KLEE_AUD_AFE_PHYS, KLEE_AUD_SRAM_PHYS);

	klee_aud_top_va = ml_io_map(KLEE_AUD_TOPCKGEN_PHYS, KLEE_AUD_TOPCKGEN_SIZE);
	if (klee_aud_top_va != 0) {
		darwin_say("klee-audio: TOPCKGEN cfg=%#x mon=%#x auddiv0..5=%#x %#x %#x %#x %#x %#x\n",
		    klee_aud_rd32(klee_aud_top_va, KLEE_TOP_CKSYS_AUD_TOP_CFG),
		    klee_aud_rd32(klee_aud_top_va, KLEE_TOP_CKSYS_AUD_TOP_MON),
		    klee_aud_rd32(klee_aud_top_va, KLEE_TOP_CLK_AUDDIV_0),
		    klee_aud_rd32(klee_aud_top_va, KLEE_TOP_CLK_AUDDIV_1),
		    klee_aud_rd32(klee_aud_top_va, KLEE_TOP_CLK_AUDDIV_2),
		    klee_aud_rd32(klee_aud_top_va, KLEE_TOP_CLK_AUDDIV_3),
		    klee_aud_rd32(klee_aud_top_va, KLEE_TOP_CLK_AUDDIV_4),
		    klee_aud_rd32(klee_aud_top_va, KLEE_TOP_CLK_AUDDIV_5));
		darwin_say("klee-audio: TOPCKGEN clk_cfg9/11/12/13=%#x %#x %#x %#x\n",
		    klee_aud_rd32(klee_aud_top_va, KLEE_TOP_CLK_CFG_9),
		    klee_aud_rd32(klee_aud_top_va, KLEE_TOP_CLK_CFG_11),
		    klee_aud_rd32(klee_aud_top_va, KLEE_TOP_CLK_CFG_12),
		    klee_aud_rd32(klee_aud_top_va, KLEE_TOP_CLK_CFG_13));
	}

	klee_aud_afe_va = ml_io_map(KLEE_AUD_AFE_PHYS, KLEE_AUD_AFE_SIZE);
	if (klee_aud_afe_va == 0) {
		darwin_say("klee-audio: ml_io_map(AFE) failed\n");
		return;
	}

	darwin_say("klee-audio: TOP_CON0..4=%#x %#x %#x %#x %#x ENGEN=%#x MON=%#x\n",
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AUDIO_TOP_CON0),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AUDIO_TOP_CON1),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AUDIO_TOP_CON2),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AUDIO_TOP_CON3),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AUDIO_TOP_CON4),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AUDIO_ENGEN_CON0),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AUDIO_ENGEN_CON0_MON));

	darwin_say("klee-audio: SGEN=%#x/%#x MEMIF_CON0=%#x SRAM_BOUND=%#x SEC0..3=%#x %#x %#x %#x\n",
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_SINEGEN_CON0),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_SINEGEN_CON1),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_MEMIF_CON0),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_SRAM_BOUND),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_SE_SECURE_CON0),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_SE_SECURE_CON1),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_SE_SECURE_CON2),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_SE_SECURE_CON3));

	darwin_say("klee-audio: DL0 base=%#x/%#x cur=%#x end=%#x con0=%#x\n",
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_DL0_BASE_MSB),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_DL0_BASE),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_DL0_CUR),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_DL0_END),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_DL0_CON0));
	darwin_say("klee-audio: DL1 base=%#x/%#x cur=%#x end=%#x con0=%#x\n",
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_DL1_BASE_MSB),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_DL1_BASE),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_DL1_CUR),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_DL1_END),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_DL1_CON0));
	darwin_say("klee-audio: VUL0=%#x VUL1=%#x VUL9=%#x (con0)\n",
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_VUL0_CON0),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_VUL1_CON0),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_VUL9_CON0));

	darwin_say("klee-audio: ADDA dl_src=%#x/%#x ul0=%#x ul1=%#x mtkaif0=%#x mtkaifv4_tx=%#x\n",
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_ADDA_DL_SRC_CON0),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_ADDA_DL_SRC_CON1),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_ADDA_UL0_SRC_CON0),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_ADDA_UL1_SRC_CON0),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_MTKAIF0_CFG0),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_ADDA_MTKAIFV4_TX_CFG0));

	darwin_say("klee-audio: ETDM_OUT0/1/2/4/6 con0=%#x %#x %#x %#x %#x\n",
	    klee_aud_rd32(klee_aud_afe_va, KLEE_ETDM_OUT0_CON0),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_ETDM_OUT1_CON0),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_ETDM_OUT2_CON0),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_ETDM_OUT4_CON0),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_ETDM_OUT6_CON0));
	darwin_say("klee-audio: ETDM_OUT0/1/2/4/6 con4=%#x %#x %#x %#x %#x cowork=%#x/%#x\n",
	    klee_aud_rd32(klee_aud_afe_va, KLEE_ETDM_OUT0_CON4),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_ETDM_OUT1_CON4),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_ETDM_OUT2_CON4),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_ETDM_OUT4_CON4),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_ETDM_OUT6_CON4),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_ETDM_0_3_COWORK_CON0),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_ETDM_4_7_COWORK_CON0));

	darwin_say("klee-audio: CONN adda_dl=%#x/%#x i2s0=%#x/%#x i2s1=%#x/%#x i2s2=%#x/%#x i2s4=%#x/%#x\n",
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_CONN014_1),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_CONN015_1),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_CONN108_1),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_CONN109_1),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_CONN110_1),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_CONN111_1),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_CONN112_1),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_CONN113_1),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_CONN116_1),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_CONN117_1));

	darwin_say("klee-audio: CONN vul0=%#x/%#x vul9=%#x/%#x 24bit=%#x/%#x\n",
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_CONN018_0),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_CONN019_0),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_CONN036_0),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_CONN037_0),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_CONN_24BIT_0),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_CONN_24BIT_1));

	darwin_say("klee-audio: IRQ en=%#x status=%#x irq0=%#x/%#x irq1=%#x/%#x\n",
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_IRQ_MCU_EN),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_IRQ_MCU_STATUS),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_IRQ0_MCU_CFG0),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_IRQ0_MCU_CFG1),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_IRQ1_MCU_CFG0),
	    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_IRQ1_MCU_CFG1));

	if (allow_sram != 0) {
		klee_aud_sram_va = ml_io_map(KLEE_AUD_SRAM_PHYS, KLEE_AUD_SRAM_SIZE);
		if (klee_aud_sram_va != 0) {
			darwin_say("klee-audio: SRAM[0..3]=%#x %#x %#x %#x\n",
			    klee_aud_rd32(klee_aud_sram_va, 0x0),
			    klee_aud_rd32(klee_aud_sram_va, 0x4),
			    klee_aud_rd32(klee_aud_sram_va, 0x8),
			    klee_aud_rd32(klee_aud_sram_va, 0xc));
		}
	} else {
		darwin_say("klee-audio: SRAM read skipped (pass klee_audio_sram=1 to probe)\n");
	}
	darwin_say("klee-audio: === Step 1 DONE (no writes performed) ===\n");
}

/* ============================================================================
 * Step 2 (klee_audio=2): DL1 48 kHz 16-bit stereo SRAM ring + audio.c sink
 * ============================================================================ */

static inline uint32_t
klee_audio_sink(const int16_t *frames, uint32_t count)
{
	uint32_t bytes, taken = 0u, cur_pa, rd_off, used, free_bytes;
	uint64_t base_pa = KLEE_AUD_SRAM_PHYS + KLEE_DL1_RING_OFFSET;
	const uint8_t *src = (const uint8_t *)frames;

	if (!klee_aud_dl1_enabled || klee_aud_afe_va == 0 ||
	    klee_aud_sram_va == 0 || frames == NULL || count == 0u) {
		return 0u;
	}

	cur_pa = klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_DL1_CUR);
	if ((uint64_t)cur_pa < base_pa || (uint64_t)cur_pa >= base_pa + KLEE_DL1_RING_BYTES) {
		return 0u;
	}
	rd_off = (uint32_t)((uint64_t)cur_pa - base_pa) & ~(KLEE_DL1_FRAME_BYTES - 1u);
	used = (klee_aud_wr_off >= rd_off)
	    ? (klee_aud_wr_off - rd_off)
	    : (KLEE_DL1_RING_BYTES - (rd_off - klee_aud_wr_off));
	/* Keep one 4-byte frame guard so wr_off == rd_off unambiguously means empty. */
	if (used + KLEE_DL1_FRAME_BYTES >= KLEE_DL1_RING_BYTES) {
		return 0u;
	}
	free_bytes = KLEE_DL1_RING_BYTES - used - KLEE_DL1_FRAME_BYTES;
	free_bytes &= ~(KLEE_DL1_FRAME_BYTES - 1u);

	bytes = count * KLEE_DL1_FRAME_BYTES;
	if (bytes > free_bytes) {
		bytes = free_bytes;
	}

	/* Non-blocking 32-bit aligned writes into the SRAM ring buffer (under audio_lock). */
	while (taken < bytes) {
		uint32_t space_to_end = KLEE_DL1_RING_BYTES - klee_aud_wr_off;
		uint32_t chunk = bytes - taken;
		volatile uint32_t *dst32;

		if (chunk > space_to_end) {
			chunk = space_to_end;
		}
		chunk &= ~(KLEE_DL1_FRAME_BYTES - 1u);
		if (chunk == 0u) {
			break;
		}
		dst32 = (volatile uint32_t *)(klee_aud_sram_va + KLEE_DL1_RING_OFFSET + klee_aud_wr_off);
		for (uint32_t i = 0; i < chunk; i += KLEE_DL1_FRAME_BYTES) {
			uint32_t word;
			memcpy(&word, src + taken + i, sizeof(word));
			dst32[i / KLEE_DL1_FRAME_BYTES] = word;
		}
		taken += chunk;
		klee_aud_wr_off += chunk;
		if (klee_aud_wr_off >= KLEE_DL1_RING_BYTES) {
			klee_aud_wr_off = 0u;
		}
	}
	klee_aud_dsb();
	klee_aud_frames_written += taken / KLEE_DL1_FRAME_BYTES;
	return taken / KLEE_DL1_FRAME_BYTES;
}

static inline void
mt6899_audio_route_dl1_to_i2sout(uint32_t idx)
{
	uint32_t c1 = klee_aud_i2sout_conn_ch1(idx);
	uint32_t c2 = klee_aud_i2sout_conn_ch2(idx);

	klee_aud_wr32(klee_aud_afe_va, c1, klee_aud_rd32(klee_aud_afe_va, c1) | (1u << KLEE_I_DL1_CH1));
	klee_aud_wr32(klee_aud_afe_va, c2, klee_aud_rd32(klee_aud_afe_va, c2) | (1u << KLEE_I_DL1_CH2));
	klee_aud_routed = true;
}

static inline void
mt6899_audio_unroute_dl1_from_i2sout(uint32_t idx)
{
	uint32_t c1 = klee_aud_i2sout_conn_ch1(idx);
	uint32_t c2 = klee_aud_i2sout_conn_ch2(idx);

	klee_aud_wr32(klee_aud_afe_va, c1, klee_aud_rd32(klee_aud_afe_va, c1) & ~(1u << KLEE_I_DL1_CH1));
	klee_aud_wr32(klee_aud_afe_va, c2, klee_aud_rd32(klee_aud_afe_va, c2) & ~(1u << KLEE_I_DL1_CH2));
	klee_aud_routed = false;
}

static inline void
mt6899_audio_setup_dl1_ring(void)
{
	uint32_t enable_hw = 0, allow_sram = 0;
	uint64_t base_pa = KLEE_AUD_SRAM_PHYS + KLEE_DL1_RING_OFFSET;
	uint64_t end_pa = base_pa + KLEE_DL1_RING_BYTES - 1ULL;
	uint32_t top_con0, engen_con0, memif_con0, dl1_con0, etdm_con0;

	PE_parse_boot_argn("klee_audio_i2s", &klee_aud_i2s_out, sizeof(klee_aud_i2s_out));
	PE_parse_boot_argn("klee_audio_en", &enable_hw, sizeof(enable_hw));
	PE_parse_boot_argn("klee_audio_sram", &allow_sram, sizeof(allow_sram));

	if (!klee_aud_i2sout_valid(klee_aud_i2s_out)) {
		darwin_say("klee-audio: invalid klee_audio_i2s=%u (valid: 0,1,2,4,6); aborting\n",
		    klee_aud_i2s_out);
		return;
	}
	if (allow_sram == 0u) {
		darwin_say("klee-audio: Step 2 refused: 0x%llx absent from /proc/iomem "
		    "(ATF MTK_AUDIO_SMC_OP_SRAM_REQUEST required; pass klee_audio_sram=1 only once active)\n",
		    KLEE_AUD_SRAM_PHYS);
		return;
	}

	klee_aud_afe_va = ml_io_map(KLEE_AUD_AFE_PHYS, KLEE_AUD_AFE_SIZE);
	if (klee_aud_afe_va == 0) {
		darwin_say("klee-audio: Step 2 failed to map AFE\n");
		return;
	}
	top_con0 = klee_aud_rd32(klee_aud_afe_va, KLEE_AUDIO_TOP_CON0);
	engen_con0 = klee_aud_rd32(klee_aud_afe_va, KLEE_AUDIO_ENGEN_CON0);
	if (top_con0 == 0xffffffffu || engen_con0 == 0xffffffffu || engen_con0 == 0u) {
		darwin_say("klee-audio: Step 2 refused: AFE clock/power inactive "
		    "(TOP_CON0=%#x ENGEN_CON0=%#x)\n", top_con0, engen_con0);
		return;
	}

	klee_aud_sram_va = ml_io_map(KLEE_AUD_SRAM_PHYS, KLEE_AUD_SRAM_SIZE);
	if (klee_aud_sram_va == 0) {
		darwin_say("klee-audio: Step 2 failed to map SRAM\n");
		return;
	}

	/* Clear SRAM ring region before arming DL1. */
	for (uint32_t off = 0; off < KLEE_DL1_RING_BYTES; off += 4u) {
		klee_aud_wr32(klee_aud_sram_va, KLEE_DL1_RING_OFFSET + off, 0u);
	}

	/* Normal SRAM mode (16-bit stereo PCM, non-compact). */
	memif_con0 = klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_MEMIF_CON0);
	memif_con0 &= ~KLEE_MEMIF_CPU_COMPACT_MODE;
	klee_aud_wr32(klee_aud_afe_va, KLEE_AFE_MEMIF_CON0, memif_con0);

	/* Ensure DL1 is stopped before reprogramming ring bounds. */
	dl1_con0 = klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_DL1_CON0);
	dl1_con0 &= ~KLEE_DL1_ON;
	klee_aud_wr32(klee_aud_afe_va, KLEE_AFE_DL1_CON0, dl1_con0);

	klee_aud_wr32(klee_aud_afe_va, KLEE_AFE_DL1_BASE_MSB, (uint32_t)(base_pa >> 32) & 0x1ffu);
	klee_aud_wr32(klee_aud_afe_va, KLEE_AFE_DL1_BASE, (uint32_t)base_pa);
	klee_aud_wr32(klee_aud_afe_va, KLEE_AFE_DL1_END_MSB, (uint32_t)(end_pa >> 32) & 0x1ffu);
	klee_aud_wr32(klee_aud_afe_va, KLEE_AFE_DL1_END, (uint32_t)end_pa);

	/* 48 kHz, 16-bit, stereo, normal SRAM mode, PBUF 32B (0), min/maxlen 16B (1). */
	dl1_con0 = KLEE_DL1_NORMAL_MODE |
	    (KLEE_AFE_IPM2P0_RATE_48K_EST << KLEE_DL1_SEL_FS_SFT) |
	    (1u << KLEE_DL1_MINLEN_SFT) |
	    (1u << KLEE_DL1_MAXLEN_SFT);
	klee_aud_wr32(klee_aud_afe_va, KLEE_AFE_DL1_CON0, dl1_con0);

	/* Route DL1 CH1/CH2 -> selected I2SOUTx CH1/CH2 (Smart PA path). */
	mt6899_audio_route_dl1_to_i2sout(klee_aud_i2s_out);

	/* Configure IRQ1 (MT6899_MEMIF_DL1) for 10 ms period; preserve toggle bits [31:30]. */
	{
		uint32_t cfg1 = klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_IRQ1_MCU_CFG1);
		uint32_t clr_toggle = cfg1 & (KLEE_AFE_IRQ_CLR_CFG | KLEE_AFE_IRQ_MISS_FLAG_CLR);

		klee_aud_wr32(klee_aud_afe_va, KLEE_AFE_IRQ1_MCU_CFG1,
		    clr_toggle | (KLEE_DL1_PERIOD_FRAMES & KLEE_AFE_IRQ_CNT_MASK));
		klee_aud_wr32(klee_aud_afe_va, KLEE_AFE_IRQ1_MCU_CFG0,
		    (KLEE_AFE_IPM2P0_RATE_48K_EST << KLEE_AFE_IRQ_MCU_FS_SFT));
		/* Clear pending IRQ1 by toggling bits [31:30] (mt6899-afe-pcm.c:267-270). */
		klee_aud_wr32(klee_aud_afe_va, KLEE_AFE_IRQ1_MCU_CFG1,
		    (clr_toggle ^ (KLEE_AFE_IRQ_CLR_CFG | KLEE_AFE_IRQ_MISS_FLAG_CLR)) |
		    (KLEE_DL1_PERIOD_FRAMES & KLEE_AFE_IRQ_CNT_MASK));
	}

	etdm_con0 = klee_aud_rd32(klee_aud_afe_va, klee_aud_etdm_out_con0(klee_aud_i2s_out));
	if (enable_hw != 0u) {
		if ((etdm_con0 & KLEE_ETDM_OUT_EN) == 0u) {
			darwin_say("klee-audio: DL1_ON refused: ETDM_OUT%u not enabled (con0=%#x)\n",
			    klee_aud_i2s_out, etdm_con0);
		} else {
			klee_aud_wr32(klee_aud_afe_va, KLEE_AFE_IRQ_MCU_EN,
			    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_IRQ_MCU_EN) | KLEE_AFE_IRQ1_MCU_EN);
			klee_aud_wr32(klee_aud_afe_va, KLEE_AFE_IRQ1_MCU_CFG0,
			    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_IRQ1_MCU_CFG0) | KLEE_AFE_IRQ_MCU_ON);
			klee_aud_wr32(klee_aud_afe_va, KLEE_AFE_DL1_CON0, dl1_con0 | KLEE_DL1_ON);
			klee_aud_dl1_enabled = true;
		}
	}

	klee_aud_wr_off = 0u;
	klee_aud_frames_written = 0u;
	if (klee_aud_dl1_enabled) {
		darwin_audio_set_sink("mt6899-dl1-sram", klee_audio_sink);
		klee_aud_sink_registered = true;
	}

	darwin_say("klee-audio: Step 2 DL1 ring [%#llx..%#llx] 48kHz 16b stereo -> I2SOUT%u "
	    "(dl1_on=%u, sink=%u, etdm_out_con0=%#x, smartpa=pending)\n",
	    base_pa, end_pa, klee_aud_i2s_out, (unsigned)klee_aud_dl1_enabled,
	    (unsigned)klee_aud_sink_registered, etdm_con0);
}

static inline void
mt6899_audio_quiesce(void)
{
	if (klee_aud_sink_registered) {
		darwin_audio_set_sink("nothing", NULL);
		klee_aud_sink_registered = false;
	}
	if (klee_aud_afe_va != 0) {
		if (klee_aud_dl1_enabled) {
			klee_aud_wr32(klee_aud_afe_va, KLEE_AFE_DL1_CON0,
			    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_DL1_CON0) & ~KLEE_DL1_ON);
			klee_aud_wr32(klee_aud_afe_va, KLEE_AFE_IRQ1_MCU_CFG0,
			    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_IRQ1_MCU_CFG0) & ~KLEE_AFE_IRQ_MCU_ON);
			klee_aud_wr32(klee_aud_afe_va, KLEE_AFE_IRQ_MCU_EN,
			    klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_IRQ_MCU_EN) & ~KLEE_AFE_IRQ1_MCU_EN);
			{
				uint32_t cfg1 = klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_IRQ1_MCU_CFG1);
				klee_aud_wr32(klee_aud_afe_va, KLEE_AFE_IRQ1_MCU_CFG1,
				    cfg1 ^ (KLEE_AFE_IRQ_CLR_CFG | KLEE_AFE_IRQ_MISS_FLAG_CLR));
			}
			klee_aud_dl1_enabled = false;
		}
		if (klee_aud_routed) {
			mt6899_audio_unroute_dl1_from_i2sout(klee_aud_i2s_out);
		}
	}
}

static inline uint32_t
mt6899_audio_dl1_cur(void)
{
	return klee_aud_afe_va != 0 ? klee_aud_rd32(klee_aud_afe_va, KLEE_AFE_DL1_CUR) : 0u;
}

static inline void
mt6899_audio_init(void)
{
	klee_aud_mode = 0;
	PE_parse_boot_argn("klee_audio", &klee_aud_mode, sizeof(klee_aud_mode));
	if (klee_aud_mode == 0) {
		return;
	}
	if (klee_aud_mode == 1) {
		mt6899_audio_probe_readonly();
	} else if (klee_aud_mode >= 2) {
		mt6899_audio_setup_dl1_ring();
	}
}

#endif /* _DARWIN_MT6899_AUDIO_H */
