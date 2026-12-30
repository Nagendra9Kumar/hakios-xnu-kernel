/*
 * MediaTek MT6899 (POCO X8 Pro / klee) wireless, audio, battery & backlight hardware addresses.
 *
 * Every physical address and size below was read directly from live Android /proc/device-tree
 * and /proc/iomem on klee (2511FPC34G, MT6899, ADIE 0x6637, soc7_0 gen4m_6899).
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _DARWIN_MT6899_WIRELESS_ADDRS_H
#define _DARWIN_MT6899_WIRELESS_ADDRS_H

/* Power, clock, and bus-protection controllers (MT6899 layout; several offsets/bits differ from MT6895) */
#define KLEE_TOPCKGEN_PHYS              0x10000000ULL
#define KLEE_TOPCKGEN_SIZE              0x1000u
#define KLEE_INFRACFG_AO_PHYS           0x10001000ULL
#define KLEE_INFRACFG_AO_SIZE           0x1000u
#define KLEE_GPIO_PHYS                  0x10005000ULL
#define KLEE_GPIO_SIZE                  0x1000u
#define KLEE_SCPSYS_PHYS                0x1c001000ULL
#define KLEE_SCPSYS_SIZE                0x1000u
#define KLEE_TOP_RGU_PHYS               0x1c00a000ULL   /* consys@18000000 reg[22] (mt6899_consys_reg.h:35) */
#define KLEE_TOP_RGU_SIZE               0x1000u
#define KLEE_WDT_PHYS                   0x1c00b000ULL
#define KLEE_WDT_SIZE                   0x100u
#define KLEE_SRCLKEN_RC_PHYS            0x1c00d000ULL   /* mt6899_pos.c:786; RC_CENTRAL_CFG1 = 0x1c00d004 */
#define KLEE_SRCLKEN_RC_SIZE            0x1000u

/* CONNSYS (MT6637 / ADIE 0x6637, soc7_0) MMIO windows from consys@18000000 */
#define KLEE_CONN_RGU_ON_PHYS           0x18000000ULL   /* reg[0]  size 0x480 */
#define KLEE_CONN_CFG_ON_PHYS           0x18001000ULL   /* reg[4]  size 0x658 */
#define KLEE_CFG_ON_PWRCTRL1            0x0210u         /* shared by connsys, bt, and wifi */
#define KLEE_CONN_WT_SLP_CTL_PHYS       0x18003000ULL   /* reg[5]  size 0x204 */
#define KLEE_CONN_BUS_CR_ON_PHYS        0x1800e000ULL   /* reg[6]  size 0x124 */
#define KLEE_CONN_CFG_PHYS              0x18011000ULL   /* reg[7]  size 0x138 */
#define KLEE_CONN_CLKGEN_TOP_PHYS       0x18012000ULL   /* reg[8]  size 0x98  */
#define KLEE_CONN_DBG_CTL_PHYS          0x18023000ULL   /* reg[10] size 0x1000 */
#define KLEE_CONN_THERM_CTL_PHYS        0x18040000ULL   /* reg[12] size 0x2c  */
#define KLEE_CONN_AFE_CTL_PHYS          0x18041000ULL   /* reg[13] size 0x164 */
#define KLEE_CONN_RF_SPI_MST_PHYS       0x18042000ULL   /* reg[14] size 0x324 */
#define KLEE_CONN_BUS_CR_PHYS           0x1804b000ULL   /* reg[15] size 0x414 */
#define KLEE_CONN_OFF_DBG_CTRL_AO_PHYS  0x1804d000ULL   /* reg[16] size 0x41c */
#define KLEE_CONN_MCU_CONFG_LS_PHYS     0x1804f000ULL   /* reg[17] size 0x148 */
#define KLEE_CONN_INFRA_SYSRAM_PHYS     0x18050000ULL
#define KLEE_CONN_SW_CR_ADIE_ID_PHYS    0x18053800ULL   /* reg[18] size 0x1000 */
#define KLEE_CONN_HOST_CSR_TOP_PHYS     0x18060000ULL   /* reg[19] size 0xbf8 */
#define KLEE_CONN_SEMAPHORE_PHYS        0x18070000ULL   /* reg[20] size 0x8004 */

/* Wi-Fi (soc/wifi@18000000, gen4m_6899 / soc7_0) */
#define KLEE_WIFI_BASE_PHYS             0x18000000ULL
#define KLEE_WIFI_BASE_SIZE             0x00700000u
#define KLEE_WIFI_IRQ0_SPI              437u            /* 0x1b5 */
#define KLEE_WIFI_IRQ1_SPI              430u            /* 0x1ae */

/* Bluetooth (soc/bt@18800000, 7 windows match MT6895 exactly) */
#define KLEE_BGF_REG_PHYS               0x18800000ULL
#define KLEE_BGF_INFO_PHYS              0x18812000ULL
#define KLEE_BGF_SIZE                   0x1000u
#define KLEE_BT_IRQ0_SPI                431u            /* 0x1af */
#define KLEE_BT_IRQ1_SPI                441u            /* 0x1b9 */

/* Factory CONNSYS EMI & Wi-Fi DMA reserved memory (NEVER relocate!) */
#define KLEE_CONSYS_EMI_PA              0x87e00000ULL
#define KLEE_CONSYS_EMI_MBLOCK_SIZE     0x00d00000u     /* 13 MiB */
#define KLEE_CONSYS_EMI_SIZE            0x00c00000u     /* 12 MiB (WIFI-EMI) */
#define KLEE_CONSYS_RO_EMI_SIZE         0x00680000u
#define KLEE_CONSYS_RO_WIFI_EMI_OFF     0x000000u       /* 0x87e00000..0x880fffff */
#define KLEE_CONSYS_RO_WIFI_EMI_SIZE    0x00300000u
#define KLEE_CONSYS_RO_BT_EMI_OFF       0x300000u       /* 0x88100000..0x883dffff */
#define KLEE_CONSYS_RO_BT_EMI_SIZE      0x002e0000u
#define KLEE_CONSYS_RO_GPS_EMI_OFF      0x5e0000u       /* 0x883e0000..0x8847ffff */
#define KLEE_CONSYS_RO_GPS_EMI_SIZE     0x000a0000u
#define KLEE_CONSYS_RW_EMI_SIZE         0x480000u
#define KLEE_CONSYS_PPB_EMI_OFF         0x89fff0u

#define KLEE_GPS_EMI_PA                 0x88a00000ULL   /* gps@18c00000 emi-addr */
#define KLEE_GPS_EMI_SIZE               0x00100000u     /* 1 MiB */

#define KLEE_WIFI_DMA_PA                0x88b00000ULL
#define KLEE_WIFI_DMA_SIZE              0x01400000u     /* 20 MiB */
#define KLEE_CONSYS_SCP_EMI_PA          0x89f00000ULL
#define KLEE_CONSYS_SCP_EMI_SIZE        0x00020000u     /* 128 KiB */

/* Cellular DPMAIF (exact match with MT6895 layout; CCCI control still TBD) */
#define KLEE_DPMAIF_AO_PHYS             0x10014000ULL
#define KLEE_DPMAIF_MD_MISC_PHYS        0x1022c000ULL
#define KLEE_DPMAIF_PD_PHYS             0x1022d000ULL
#define KLEE_DPMAIF_PD_SRAM_PHYS        0x1022e000ULL

/* Audio (mt6899-mt6368 + smart PA on i2c@11e00000) */
#define KLEE_AFE_PCM_PHYS               0x11050000ULL
#define KLEE_AFE_PCM_SIZE               0x00010000u
#define KLEE_AUDIO_SRAM_PHYS            0x11060000ULL
#define KLEE_AUDIO_SRAM_SIZE            0x00014000u
#define KLEE_SMARTPA_I2C_PHYS           0x11e00000ULL   /* fs19xx@0x50/0x51, aw882xx@0x34 */

/* Battery & Charger (mt6375@0x34 on i2c@11f01000) */
#define KLEE_MT6375_I2C_PHYS            0x11f01000ULL
#define KLEE_MT6375_I2C_ADDR            0x34u
#define KLEE_BATT_DESIGN_UAH            7540000u

/* Display / Backlight */
#define KLEE_DSI0_PHYS                  0x1420a000ULL
#define KLEE_BACKLIGHT_MAX              16383u          /* 0x3fff, led-mode=4 */

#endif /* _DARWIN_MT6899_WIRELESS_ADDRS_H */
