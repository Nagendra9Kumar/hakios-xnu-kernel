/*
 * MediaTek MT6899 (POCO X8 Pro / klee) soc7_0 Wi-Fi (gen4m_6899) bring-up & XNU glue.
 *
 * Verified register-by-register against:
 *   - refs-micode/MTK_kernel_modules/connectivity/wlan/core/gen4m/chips/soc7_0/soc7_0.c
 *   - refs-micode/MTK_kernel_modules/connectivity/wlan/core/gen4m/chips/soc7_0/hal_dmashdl_soc7_0.c
 *   - refs-micode/MTK_kernel_modules/connectivity/wlan/core/gen4m/Kbuild.6899
 *   - refs-micode/MTK_kernel_modules/connectivity/conninfra/conn_drv/connv2/platform/mt6899/include/CODA/ headers
 *   - refs-xaga/hakios.mt6895_connsys.c (all 5 verified gen4m fixes preserved)
 *   - bsd/sys/board/net.h & bsd/sys/board/sta.h
 *
 * PRESERVED GEN4M FIXES (from hakios.mt6895_connsys.c):
 *   1. MMPDU management TX uses MCU_Q1_INDEX (q_idx = 1), NOT AC0/ALTX by default.
 *   2. Country code "CN" in little-endian ASCII: buf[0]='C' (0x43), buf[1]='N' (0x4E) = 0x00004E43.
 *   3. CMD_SET_BSS_INFO rBssRlmParam (starts at offset 68, 22 B) corrected offsets:
 *        +13 (81) ucUseShortPreamble = 1
 *        +14 (82) ucUseShortSlotTime = 1
 *        +20 (88) ucTxNss = 1
 *        +21 (89) ucRxNss = 1
 *   4. CMD_UPDATE_STA_RECORD u2PfmuId = 0xFFFF at offset 94 (and ucBMCWlanIndex = 0xFF at 55).
 *   5. Infrastructure STA TX0 frames (ToDS=1) NEVER set DW2 BIT(10) BMC — even for ARP/DHCP broadcast.
 *
 * MT6899-SPECIFIC DIFFERENCES FROM MT6895:
 *   - WFSYS power-off semaphore release (soc7_0.c:1888-1904): pulses CONN_RGU_ON_SEMA_M0_SW_RST_B
 *     (0x18000158[0]) 0->1 instead of iterating 25 SEMAxx_M0_OWN_REL registers.
 *   - WF HIF DRAM base: KLEE_WIFI_DMA_PA = 0x88B00000 (20 MiB), NOT 0xBD000000.
 *   - IRQs (DT soc/wifi@18000000): GIC SPI 437 (0x1B5) and SPI 430 (0x1AE).
 *   - CONN_HW_VER check inside wake_up_conninfra_off() expects 0x02050403 (not 0x02050100).
 *
 * UNRESOLVED RUNTIME DEPENDENCIES (explicitly flagged, never guessed or fabricated):
 *   1. WIFI_RAM_CODE_soc7_0 / soc7_0_ram_wmmcu_1_1_hdr.bin extraction from `connsys_wifi_a`
 *      (MKIMG 0x58881688, size 0x18fa5c = 1,636,956 B, /dev/ufs_connsys_wifi_a) + scatter-ROM /
 *      TX16-RAM downloader wiring (KLEE_CONSYS_RO_WIFI_EMI_OFF = 0x000000, size 0x300000).
 *      Supply buffers via struct klee_wifi_fw_bundle.
 *   2. ATF SMC function ID for SMC_WLAN_ENABLE_FWDL_MODE_OPID / SMC_WLAN_PCCIF_ON_OPID /
 *      SMC_WLAN_PCCIF_OFF_OPID (BL31 CFG_WLAN_ATF_SUPPORT=1). This driver refuses unverified
 *      KLEE_WFDMA_PDA_CONFG (0x02A0) fallback writes when hooks->enable_fwdl is NULL.
 *   3. WPA2-PSK 4-way handshake crypto (`lx_wpa` is not yet in xnu-12377-darwin).
 *      Open networks work directly; WPA2-PSK returns ENOTSUP until RSN IE + handshake +
 *      EAPOL + CMD_SET_KEY are wired.
 *   4. GIC SPI 437 / SPI 430 IRQ wiring (bring-up uses bounded polling loop; IRQ mode optional).
 *
 * Boot-arg gating (OFF by default — zero MMIO accesses unless set):
 *   klee_wifi=0   disabled (default)
 *   klee_wifi=1   WFSYS power-on + WFDMA host DMA0 / DMASHDL init & probe
 *   klee_wifi=2   + INIT_CMD (TOP_HVR/FVR) + FW download gate (returns -ENOTSUP until wired)
 *   klee_wifi=3   + post-start init (NIC_CAP_V2, BASIC_CONFIG, "CN" domain, BSS_ACTIVATE)
 *                   + darwin_net_attach() + darwin_sta_attach() (polling RX0..RX3)
 *
 * Usage:
 *   #define MT6899_WIFI_SOC7_IMPLEMENTATION
 *   #include "mt6899_wifi_soc7.h"
 *
 * Register definitions and sequences derived from MediaTek soc7_0.c / hal_dmashdl_soc7_0.c
 * (Copyright (c) 2021 MediaTek Inc., SPDX-License-Identifier: BSD-2-Clause).
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */
#ifndef _DARWIN_MT6899_WIFI_SOC7_H
#define _DARWIN_MT6899_WIFI_SOC7_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <mach/mach_types.h>
#include <sys/board/net.h>
#include <sys/board/sta.h>

#include "mt6899_connsys.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Verified soc7_0 WFDMA / DMASHDL / WFSYS Register Map
 * ============================================================================ */

#define KLEE_WIFI_BOOT_ARG                      "klee_wifi"

/* WFSYS & HIF MMIO bases (verified in soc7_0.c:236-299, 2704-2712) */
#define KLEE_WF_WFDMA_HOST_DMA0_PHYS            0x18024000ULL
#define KLEE_WF_WFDMA_HOST_DMA0_SIZE            0x00001000u
#define KLEE_WF_HIF_DMASHDL_PHYS                0x18026000ULL
#define KLEE_WF_HIF_DMASHDL_SIZE                0x00001000u
#define KLEE_WF_CONN_DBG_CTL_PHYS               0x18023000ULL
#define KLEE_WF_CONN_DBG_CTL_SIZE               0x00001000u
#define KLEE_WF_MCU_BUS_CR_PHYS                 0x18400000ULL
#define KLEE_WF_MCU_BUS_CR_SIZE                 0x00001000u
#define KLEE_WF_TOP_CFG_PHYS                    0x184B0000ULL
#define KLEE_WF_TOP_CFG_SIZE                    0x00001000u
#define KLEE_WF_TOP_CFG_ON_PHYS                 0x184C1000ULL
#define KLEE_WF_TOP_CFG_ON_SIZE                 0x00001000u
#define KLEE_WF_TOP_SLPPROT_ON_PHYS             0x184C3000ULL
#define KLEE_WF_TOP_SLPPROT_ON_SIZE             0x00001000u
#define KLEE_WF_MCU_CONFG_LS_PHYS               0x184F0000ULL
#define KLEE_WF_MCU_CONFG_LS_SIZE               0x00001000u
#define KLEE_WF_AP2WF_REMAP1_WIN_PHYS           0x18500000ULL
#define KLEE_WF_AP2WF_REMAP1_WIN_SIZE           0x00010000u     /* 64 KiB */

/* WFSYS power/reset expectations */
#define KLEE_WF_IP_VER_EXPECT                   0x02040100u     /* soc7_0.c:2803 */
#define KLEE_WF_MCU_ROM_DONE_EXPECT             0x00001D1Eu     /* soc7_0.c:1717 */
#define KLEE_WF_WFSYS_ON_TOP_KEY                0x57460000u
#define KLEE_WF_WFSYS_ON_TOP_PWR_ON             (1u << 7)
#define KLEE_WF_CONNSYS_PWR_RGU_OFF_BIT         (1u << 30)      /* 0x18060A10[30] */
#define KLEE_WF_SLPPROT_SRC1_BIT                (1u << 23)      /* 0x184C300C[23] */
#define KLEE_WF_SLPPROT_SRC2_BIT                (1u << 21)      /* 0x184C300C[21] */
#define KLEE_WF_DBG_PC_LOG_OFS                  0x0610u         /* 0x18023610 */

/* WFDMA Host DMA0 register offsets (base 0x18024000, verified soc7_0.c:320-430, 1078-1141) */
#define KLEE_WFDMA_SW_INT_STA                   0x01F0u
#define KLEE_WFDMA_SW_INT_ENA                   0x01F4u
#define KLEE_WFDMA_HOST_INT_STA                 0x0200u
#define KLEE_WFDMA_HOST_INT_ENA                 0x0204u
#define KLEE_WFDMA_GLO_CFG                      0x0208u
#define KLEE_WFDMA_RST_DTX_PTR                  0x020Cu
#define KLEE_WFDMA_HOST_INT_ENA_SET             0x0228u
#define KLEE_WFDMA_HOST_INT_ENA_CLR             0x022Cu
#define KLEE_WFDMA_RST_DRX_PTR                  0x0280u
#define KLEE_WFDMA_PDA_CONFG                    0x02A0u         /* UNVERIFIED: confirm vs wf_wfdma_host_dma0.h (BIT(31) FWDL mode, non-ATF) */

#define KLEE_WFDMA_TX0_BASE                     0x0300u         /* AP DATA0 */
#define KLEE_WFDMA_TX0_CNT                      0x0304u
#define KLEE_WFDMA_TX0_CIDX                     0x0308u
#define KLEE_WFDMA_TX0_DIDX                     0x030Cu
#define KLEE_WFDMA_TX15_BASE                    0x03F0u         /* AP CMD + MGMT */
#define KLEE_WFDMA_TX15_CNT                     0x03F4u
#define KLEE_WFDMA_TX15_CIDX                    0x03F8u
#define KLEE_WFDMA_TX15_DIDX                    0x03FCu
#define KLEE_WFDMA_TX16_BASE                    0x0400u         /* FWDL */
#define KLEE_WFDMA_TX16_CNT                     0x0404u
#define KLEE_WFDMA_TX16_CIDX                    0x0408u
#define KLEE_WFDMA_TX16_DIDX                    0x040Cu

#define KLEE_WFDMA_RX0_BASE                     0x0500u         /* AP DATA0 */
#define KLEE_WFDMA_RX0_CNT                      0x0504u
#define KLEE_WFDMA_RX0_CIDX                     0x0508u
#define KLEE_WFDMA_RX0_DIDX                     0x050Cu
#define KLEE_WFDMA_RX1_BASE                     0x0510u         /* AP DATA1 */
#define KLEE_WFDMA_RX1_CNT                      0x0514u
#define KLEE_WFDMA_RX1_CIDX                     0x0518u
#define KLEE_WFDMA_RX1_DIDX                     0x051Cu
#define KLEE_WFDMA_RX2_BASE                     0x0520u         /* AP EVENT + MGMT */
#define KLEE_WFDMA_RX2_CNT                      0x0524u
#define KLEE_WFDMA_RX2_CIDX                     0x0528u
#define KLEE_WFDMA_RX2_DIDX                     0x052Cu
#define KLEE_WFDMA_RX3_BASE                     0x0530u         /* AP TDONE */
#define KLEE_WFDMA_RX3_CNT                      0x0534u
#define KLEE_WFDMA_RX3_CIDX                     0x0538u
#define KLEE_WFDMA_RX3_DIDX                     0x053Cu

/* WFDMA Manual Prefetch EXT_CTRL (soc7_0.c:1078-1141) */
#define KLEE_WFDMA_TX0_EXT_CTRL                 0x0600u
#define KLEE_WFDMA_TX1_EXT_CTRL                 0x0604u
#define KLEE_WFDMA_TX2_EXT_CTRL                 0x0608u
#define KLEE_WFDMA_TX8_EXT_CTRL                 0x0620u
#define KLEE_WFDMA_TX9_EXT_CTRL                 0x0624u
#define KLEE_WFDMA_TX10_EXT_CTRL                0x0628u
#define KLEE_WFDMA_TX14_EXT_CTRL                0x0638u
#define KLEE_WFDMA_TX15_EXT_CTRL                0x063Cu
#define KLEE_WFDMA_TX16_EXT_CTRL                0x0640u
#define KLEE_WFDMA_RX0_EXT_CTRL                 0x0680u
#define KLEE_WFDMA_RX1_EXT_CTRL                 0x0684u
#define KLEE_WFDMA_RX2_EXT_CTRL                 0x0688u
#define KLEE_WFDMA_RX3_EXT_CTRL                 0x068Cu
#define KLEE_WFDMA_RX4_EXT_CTRL                 0x0690u
#define KLEE_WFDMA_RX5_EXT_CTRL                 0x0694u
#define KLEE_WFDMA_RX6_EXT_CTRL                 0x0698u
#define KLEE_WFDMA_RX7_EXT_CTRL                 0x069Cu

#define KLEE_WFDMA_INT_ENA_SOC7                 0x2EC8007Fu

/* DMASHDL register offsets (base 0x18026000, verified hal_dmashdl_soc7_0.c) */
#define KLEE_DMASHDL_OPTIONAL_CTRL              0x0008u
#define KLEE_DMASHDL_PAGE_SETTING               0x000Cu
#define KLEE_DMASHDL_REFILL_CTRL                0x0010u
#define KLEE_DMASHDL_PACKET_MAX_SIZE            0x001Cu
#define KLEE_DMASHDL_GROUP0_CTRL                0x0020u
#define KLEE_DMASHDL_GROUP15_CTRL               0x005Cu
#define KLEE_DMASHDL_QUEUE_MAP0                 0x0060u
#define KLEE_DMASHDL_SCHED_SET0                 0x0070u

/* HIF DRAM ring/buffer layout inside KLEE_WIFI_DMA_PA (0x88B00000, 20 MiB reserved) */
#define KLEE_WF_HIF_DRAM_PA                     KLEE_WIFI_DMA_PA
#define KLEE_WF_HIF_DRAM_MAP_SIZE               0x00300000u     /* 3 MiB */
#define KLEE_WF_RING_CNT                        128u
#define KLEE_WF_PKT_BUF_STRIDE                  0x001000u
#define KLEE_WF_TX15_RING_OFS                   0x000000u
#define KLEE_WF_TX16_RING_OFS                   0x004000u
#define KLEE_WF_RX2_RING_OFS                    0x008000u
#define KLEE_WF_RX0_RING_OFS                    0x00C000u
#define KLEE_WF_RX1_RING_OFS                    0x010000u
#define KLEE_WF_TX0_RING_OFS                    0x014000u
#define KLEE_WF_RX3_RING_OFS                    0x016000u
#define KLEE_WF_TX_BUF_BASE_OFS                 0x018000u
#define KLEE_WF_RX2_BUF_BASE_OFS                0x030000u
#define KLEE_WF_RX0_BUF_BASE_OFS                0x100000u
#define KLEE_WF_RX1_BUF_BASE_OFS                0x180000u
#define KLEE_WF_TX0_BUF_BASE_OFS                0x200000u
#define KLEE_WF_TX0_BUF_CNT                     KLEE_WF_RING_CNT
#define KLEE_WF_TX0_BUF_STRIDE                  0x000800u
#define KLEE_WF_RX3_BUF_BASE_OFS                0x240000u

_Static_assert(KLEE_WF_TX0_BUF_BASE_OFS + KLEE_WF_TX0_BUF_CNT * KLEE_WF_TX0_BUF_STRIDE <= KLEE_WF_RX3_BUF_BASE_OFS,
    "TX0 buffers overlap RX3 buffers");
_Static_assert(KLEE_WF_RX3_BUF_BASE_OFS + KLEE_WF_RING_CNT * KLEE_WF_PKT_BUF_STRIDE <= KLEE_WF_HIF_DRAM_MAP_SIZE,
    "RX3 buffers exceed HIF DRAM map size");

/* WTBL indices & gen4m protocol constants */
#define KLEE_WF_BMC_WLAN_IDX                    4u
#define KLEE_WF_AP_WLAN_IDX                     5u
#define KLEE_WF_TXQ_MCU_Q1                      1u              /* Fix #1: vendor MMPDU TC4 -> MCU_Q1 */
#define KLEE_WF_COUNTRY_0                       ((uint8_t)'C')  /* Fix #2: "CN" = 0x00004E43 LE */
#define KLEE_WF_COUNTRY_1                       ((uint8_t)'N')
#define KLEE_WF_RLM_OFS_SHORT_PREAMBLE          81u             /* Fix #3: 68 + 13 */
#define KLEE_WF_RLM_OFS_SHORT_SLOT              82u             /* Fix #3: 68 + 14 */
#define KLEE_WF_RLM_OFS_TX_NSS                  88u             /* Fix #3: 68 + 20 */
#define KLEE_WF_RLM_OFS_RX_NSS                  89u             /* Fix #3: 68 + 21 */
#define KLEE_WF_STAREC_OFS_PFMU_ID              94u             /* Fix #4: u2PfmuId = 0xFFFF */
#define KLEE_WF_STAREC_OFS_BMC_WIDX             55u             /* WTBL_RESERVED_ENTRY = 0xFF */

/* Unresolved firmware scatter offset (must be extracted from connsys_wifi_a MKIMG) */
#define KLEE_WF_ROM_EMI_OFFSET_UNRESOLVED       0xFFFFFFFFu

/* ============================================================================
 * 2. Firmware Bundle & Optional Platform Hooks (explicit unresolved deps)
 * ============================================================================ */

struct klee_wifi_fw_region {
	uint32_t file_off;
	uint32_t dest_addr;
	uint32_t byte_len;
	uint8_t  feature_set;   /* bit7=EMI, bit6=NOT_DL */
};

struct klee_wifi_fw_bundle {
	const uint32_t                  *rom_words;
	uint32_t                         rom_word_count;
	uint32_t                         rom_emi_offset; /* relative to KLEE_CONSYS_EMI_PA */
	const uint32_t                  *phy_tlv_words;
	uint32_t                         phy_tlv_bytes;
	const uint32_t                  *ram_words;
	uint32_t                         ram_word_count;
	const struct klee_wifi_fw_region *ram_regions;
	uint32_t                         ram_region_count;
};

struct klee_wifi_hooks {
	const struct klee_wifi_fw_bundle *fw;
	int (*pccif_on)(void);       /* Optional ATF SMC_WLAN_PCCIF_ON_OPID */
	int (*pccif_off)(void);      /* Optional ATF SMC_WLAN_PCCIF_OFF_OPID */
	int (*enable_fwdl)(void);    /* Optional ATF SMC_WLAN_ENABLE_FWDL_MODE_OPID */
	int (*pmic_enable_wifi)(void); /* MT6368 VCN33_2 + VANT18 */
	uint8_t mac_override[6];     /* From read-only nvdata if valid */
	bool    has_mac_override;
	/* Optional WPA2-PSK 4-way handshake hook (lx_wpa not yet in xnu-12377-darwin) */
	int (*wpa2_handshake)(const struct darwin_sta_join *join,
	                      const struct darwin_sta_bss *bss,
	                      const uint8_t own_mac[6],
	                      uint8_t ptk_out[16], uint8_t gtk_out[32],
	                      uint8_t *gtk_len_out, uint8_t *gtk_idx_out,
	                      uint8_t gtk_rsc_out[8]);
};

struct klee_wifi_state {
	uint32_t    level;
	bool        wfsys_on;
	bool        wfdma_ready;
	bool        fw_downloaded;
	bool        fw_ready;
	bool        powered;
	bool        scanning;
	bool        joining;
	bool        joined;
	bool        protected_link;
	bool        needs_bss_reset;
	uint8_t     mac_addr[6];
	uint32_t    tx0_cidx, tx15_cidx, tx16_cidx;
	uint32_t    rx0_cidx, rx1_cidx, rx2_cidx, rx3_cidx;
	uint32_t    tx_buf_slot, tx0_buf_slot, tx0_token;
	uint16_t    mgmt_seq;
	uint8_t     cmd_seq, scan_seq, ch_token;
	vm_offset_t wfdma, dmashdl, wf_bus, wf_top_cfg, wf_slpprot, wf_mcu_ls;
	vm_offset_t wf_remap, dbg_ctl, host_csr, rgu_on, cfg_on, conn_cfg, clkgen, hif_dram;
	struct darwin_sta_bss joined_bss;
};

int  klee_wifi_soc7_init(const struct klee_wifi_hooks *hooks);
void klee_wifi_soc7_deinit(void);
void darwin_mt6899_wifi_quiesce(void);
const struct klee_wifi_state *klee_wifi_soc7_get_state(void);

/* ============================================================================
 * 3. Implementation (opt-in via MT6899_WIFI_SOC7_IMPLEMENTATION)
 * ============================================================================ */
#ifdef MT6899_WIFI_SOC7_IMPLEMENTATION

#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>

#include "board.h"
#include "kernel.h"
#include "log.h"

#define KLEE_WF_BSS_MAX 64u

static struct klee_wifi_state g_klee_wf;
static const struct klee_wifi_hooks *g_klee_wf_hooks;
static LCK_GRP_DECLARE(g_klee_wf_lck_grp, "klee-wifi-soc7");
static LCK_MTX_DECLARE(g_klee_wf_lock, &g_klee_wf_lck_grp);
static LCK_MTX_DECLARE(g_klee_wf_tx0_lock, &g_klee_wf_lck_grp);
static LCK_MTX_DECLARE(g_klee_wf_tx15_lock, &g_klee_wf_lck_grp);
static LCK_MTX_DECLARE(g_klee_wf_rx3_lock, &g_klee_wf_lck_grp);
static struct darwin_sta_bss g_klee_wf_bss[KLEE_WF_BSS_MAX];
static unsigned g_klee_wf_bss_cnt;
static uint8_t  g_klee_wf_tx_buf[DARWIN_NET_FRAME_MAX];

static inline void
klee_wf_dsb(void)
{
#if defined(__aarch64__)
	__asm__ volatile("dsb sy" ::: "memory");
#endif
}

static inline uint32_t
klee_wf_rd32(vm_offset_t b, uint32_t o)
{
	return *(volatile uint32_t *)(b + (vm_offset_t)o);
}

static inline void
klee_wf_wr32(vm_offset_t b, uint32_t o, uint32_t v)
{
	*(volatile uint32_t *)(b + (vm_offset_t)o) = v;
}

static inline void
klee_wf_set32(vm_offset_t b, uint32_t o, uint32_t bits)
{
	klee_wf_wr32(b, o, klee_wf_rd32(b, o) | bits);
}

static inline void
klee_wf_clr32(vm_offset_t b, uint32_t o, uint32_t bits)
{
	klee_wf_wr32(b, o, klee_wf_rd32(b, o) & ~bits);
}

static inline uint16_t
klee_wf_get_le16(const uint8_t *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t
klee_wf_get_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void
klee_wf_put_le16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xFFu);
	p[1] = (uint8_t)(v >> 8);
}

static inline void
klee_wf_put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xFFu);
	p[1] = (uint8_t)((v >> 8) & 0xFFu);
	p[2] = (uint8_t)((v >> 16) & 0xFFu);
	p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static bool
klee_wf_poll_bit(vm_offset_t base, uint32_t ofs, uint32_t mask, uint32_t expect,
                 int tries, int step_us, uint32_t *last_out)
{
	uint32_t v = 0;

	for (int i = 0; i < tries; i++) {
		v = klee_wf_rd32(base, ofs);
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

static int
klee_wf_wake_conninfra_off(struct klee_wifi_state *h)
{
	uint32_t v = 0;

	klee_wf_set32(h->host_csr, KLEE_HOST_CSR_WAKEPU_WF, 1u);
	delay(200);
	if (!klee_wf_poll_bit(h->conn_cfg, KLEE_CONN_CFG_IP_VERSION,
	    0xFFFFFFFFu, KLEE_CONN_HW_VER_EXPECT, 11, 1000, &v)) {
		darwin_say("wifi: soc7_0: CONN_CFG IP_VERSION timeout (0x%08x != 0x%08x)\n",
		    v, KLEE_CONN_HW_VER_EXPECT);
		return -1;
	}
	if (!klee_wf_poll_bit(h->cfg_on, KLEE_CFG_ON_PWRCTRL1,
	    KLEE_CFG_ON_PWRCTRL1_CONN_INFRA_RDY, KLEE_CFG_ON_PWRCTRL1_CONN_INFRA_RDY,
	    11, 500, &v)) {
		darwin_say("wifi: soc7_0: CMDBT restore timeout (0x%08x)\n", v);
		return -1;
	}
	return 0;
}

static int
klee_wf_power_on_mcu(struct klee_wifi_state *h)
{
	uint32_t v = 0;
	bool wfsys_pwr_set = false;

	if (klee_wf_wake_conninfra_off(h) != 0) {
		klee_wf_clr32(h->host_csr, KLEE_HOST_CSR_WAKEPU_WF, 1u);
		return -1;
	}

	/* PTA clocks (soc7_0.c:1375-1384) */
	klee_wf_wr32(h->clkgen, KLEE_CLKGEN_COEX_0_SET, 0x01010101u);
	klee_wf_wr32(h->clkgen, KLEE_CLKGEN_COEX_1_SET, 0x00000101u);

	/* Assert WM CPU SW reset, disable WF sleep protect, turn on WFSYS_ON_TOP */
	klee_wf_clr32(h->rgu_on, KLEE_RGU_WFSYS_CPU_SW_RST_B, 1u);
	klee_wf_clr32(h->cfg_on, KLEE_CFG_ON_WF_SLP_CTRL, KLEE_CFG_ON_WF_SLP_SW_EN);
	v = klee_wf_rd32(h->rgu_on, KLEE_RGU_WFSYS_ON_TOP_PWR_CTL);
	v &= ~(0xFFFF0000u | KLEE_WF_WFSYS_ON_TOP_PWR_ON);
	v |= KLEE_WF_WFSYS_ON_TOP_KEY | KLEE_WF_WFSYS_ON_TOP_PWR_ON;
	klee_wf_wr32(h->rgu_on, KLEE_RGU_WFSYS_ON_TOP_PWR_CTL, v);
	wfsys_pwr_set = true;

	if (!klee_wf_poll_bit(h->host_csr, KLEE_HOST_CSR_CONNSYS_PWR_STATES,
	    KLEE_WF_CONNSYS_PWR_RGU_OFF_BIT, KLEE_WF_CONNSYS_PWR_RGU_OFF_BIT, 11, 500, &v)) {
		darwin_say("wifi: soc7_0: wfsys rgu off poll fail (0x%08x)\n", v);
		goto fail;
	}
	if (!klee_wf_poll_bit(h->cfg_on, KLEE_CFG_ON_WF_SLP_STATUS,
	    KLEE_CFG_ON_WF2CONN_SLP_PROT_RDY | KLEE_CFG_ON_CONN2WF_SLP_PROT_RDY,
	    0u, 101, 500, &v)) {
		darwin_say("wifi: soc7_0: wf2conn slpprot fail (0x%08x)\n", v);
		goto fail;
	}
	if (!klee_wf_poll_bit(h->wf_slpprot, 0x00Cu,
	    KLEE_WF_SLPPROT_SRC1_BIT | KLEE_WF_SLPPROT_SRC2_BIT, 0u, 101, 500, &v)) {
		darwin_say("wifi: soc7_0: wfdma2conn slpprot fail (0x%08x)\n", v);
		goto fail;
	}
	if (!klee_wf_poll_bit(h->wf_top_cfg, 0x010u,
	    0xFFFFFFFFu, KLEE_WF_IP_VER_EXPECT, 11, 500, &v)) {
		darwin_say("wifi: soc7_0: WFSYS IP version fail (0x%08x != 0x%08x)\n",
		    v, KLEE_WF_IP_VER_EXPECT);
		goto fail;
	}

	/* Bus timeout & debug_ctrl_ao (soc7_0.c:1590-1695) */
	v = klee_wf_rd32(h->wf_mcu_ls, 0x440u);
	v = (v & ~0xFFu) | 0x03u | (1u << 28) | (1u << 31);
	klee_wf_wr32(h->wf_mcu_ls, 0x440u, v);

	klee_wf_wr32(h->wf_bus, 0x120u, 0x810F0000u);
	klee_wf_set32(h->wf_remap, 0x000u, (1u << 3) | (1u << 9));
	klee_wf_clr32(h->wf_remap, 0x000u, (1u << 9));
	v = (klee_wf_rd32(h->wf_remap, 0x000u) & 0x0000FFFFu) | 0x04F50000u;
	klee_wf_wr32(h->wf_remap, 0x000u, v | (1u << 4) | (1u << 3) | (1u << 2));
	klee_wf_set32(h->wf_remap, 0x00Cu, 0x00000100u);

	/* Enable monflg mailbox & deassert WM CPU SW reset */
	klee_wf_set32(h->host_csr, KLEE_HOST_CSR_WF_ON_MONFLG_EN, 1u);
	v = (klee_wf_rd32(h->host_csr, KLEE_HOST_CSR_WF_ON_MONFLG_SEL) & ~0x1Fu) | 0x0Cu;
	klee_wf_wr32(h->host_csr, KLEE_HOST_CSR_WF_ON_MONFLG_SEL, v);
	klee_wf_set32(h->rgu_on, KLEE_RGU_WFSYS_CPU_SW_RST_B, 1u);

	if (!klee_wf_poll_bit(h->host_csr, KLEE_HOST_CSR_WF_ON_MONFLG_OUT,
	    0xFFFFFFFFu, KLEE_WF_MCU_ROM_DONE_EXPECT, 1001, 1000, &v)) {
		darwin_say("wifi: soc7_0: WFSYS ROM idle timeout (0x%08x != 0x%08x)\n",
		    v, KLEE_WF_MCU_ROM_DONE_EXPECT);
		goto fail;
	}
	klee_wf_clr32(h->host_csr, KLEE_HOST_CSR_WAKEPU_WF, 1u);
	h->wfsys_on = true;
	darwin_say("wifi: soc7_0: WFSYS MCU reached ROM idle (0x%08x)\n", v);
	return 0;

fail:
	if (wfsys_pwr_set) {
		klee_wf_clr32(h->rgu_on, KLEE_RGU_WFSYS_CPU_SW_RST_B, 1u);
		klee_wf_set32(h->cfg_on, KLEE_CFG_ON_WF_SLP_CTRL, KLEE_CFG_ON_WF_SLP_SW_EN);
		v = klee_wf_rd32(h->rgu_on, KLEE_RGU_WFSYS_ON_TOP_PWR_CTL);
		v &= ~(0xFFFF0000u | KLEE_WF_WFSYS_ON_TOP_PWR_ON);
		v |= KLEE_WF_WFSYS_ON_TOP_KEY;
		klee_wf_wr32(h->rgu_on, KLEE_RGU_WFSYS_ON_TOP_PWR_CTL, v);
		(void)klee_wf_poll_bit(h->host_csr, KLEE_HOST_CSR_CONNSYS_PWR_STATES,
		    KLEE_WF_CONNSYS_PWR_RGU_OFF_BIT, 0u, 11, 500, &v);
		klee_wf_wr32(h->clkgen, KLEE_CLKGEN_COEX_0_CLR, 0x01010101u);
		klee_wf_wr32(h->clkgen, KLEE_CLKGEN_COEX_1_CLR, 0x00000101u);
	}
	klee_wf_clr32(h->host_csr, KLEE_HOST_CSR_WAKEPU_WF, 1u);
	h->wfsys_on = false;
	return -1;
}

static int
klee_wf_power_off_mcu(struct klee_wifi_state *h)
{
	uint32_t v = 0;

	if (klee_wf_wake_conninfra_off(h) != 0) {
		return -1;
	}
	klee_wf_set32(h->cfg_on, KLEE_CFG_ON_WF_SLP_CTRL, KLEE_CFG_ON_WF_SLP_SW_EN);
	(void)klee_wf_poll_bit(h->cfg_on, KLEE_CFG_ON_WF_SLP_STATUS,
	    KLEE_CFG_ON_WFDMA2CONN_SLP_PROT_RDY, KLEE_CFG_ON_WFDMA2CONN_SLP_PROT_RDY, 101, 500, &v);
	(void)klee_wf_poll_bit(h->cfg_on, KLEE_CFG_ON_WF_SLP_STATUS,
	    KLEE_CFG_ON_WF2CONN_SLP_PROT_RDY | KLEE_CFG_ON_WF2CONN_SLP_PROT_HW_EN,
	    KLEE_CFG_ON_WF2CONN_SLP_PROT_RDY | KLEE_CFG_ON_WF2CONN_SLP_PROT_HW_EN, 101, 500, &v);

	v = klee_wf_rd32(h->rgu_on, KLEE_RGU_WFSYS_ON_TOP_PWR_CTL);
	v &= ~(0xFFFF0000u | KLEE_WF_WFSYS_ON_TOP_PWR_ON);
	v |= KLEE_WF_WFSYS_ON_TOP_KEY;
	klee_wf_wr32(h->rgu_on, KLEE_RGU_WFSYS_ON_TOP_PWR_CTL, v);

	if (!klee_wf_poll_bit(h->host_csr, KLEE_HOST_CSR_CONNSYS_PWR_STATES,
	    KLEE_WF_CONNSYS_PWR_RGU_OFF_BIT, 0u, 11, 500, &v)) {
		darwin_say("wifi: soc7_0: wfsys rgu off clear fail (0x%08x)\n", v);
		return -1;
	}

	/* MT6899/6897/6878 semaphore release (soc7_0.c:1888-1904): pulse 0x18000158[0] 0->1 */
	klee_wf_clr32(h->rgu_on, KLEE_RGU_SEMA_M0_SW_RST_B, 1u);
	klee_wf_set32(h->rgu_on, KLEE_RGU_SEMA_M0_SW_RST_B, 1u);

	klee_wf_wr32(h->clkgen, KLEE_CLKGEN_COEX_0_CLR, 0x01010101u);
	klee_wf_wr32(h->clkgen, KLEE_CLKGEN_COEX_1_CLR, 0x00000101u);
	klee_wf_clr32(h->host_csr, KLEE_HOST_CSR_WAKEPU_WF, 1u);
	h->wfsys_on = false;
	return 0;
}

static void
klee_wf_dmashdl_init(vm_offset_t d)
{
	/* soc7_0DmashdlInit (hal_dmashdl_soc7_0.c) */
	klee_wf_wr32(d, KLEE_DMASHDL_PACKET_MAX_SIZE, (0x18u << 16) | 0x01u);
	klee_wf_wr32(d, KLEE_DMASHDL_REFILL_CTRL, 0xFFF00000u);
	klee_wf_wr32(d, KLEE_DMASHDL_GROUP0_CTRL + 0u,  0x02000010u);
	klee_wf_wr32(d, KLEE_DMASHDL_GROUP0_CTRL + 4u,  0x02000010u);
	klee_wf_wr32(d, KLEE_DMASHDL_GROUP0_CTRL + 8u,  0x02000010u);
	klee_wf_wr32(d, KLEE_DMASHDL_GROUP0_CTRL + 12u, 0x01FF0010u);
	for (uint32_t g = 4u; g < 15u; g++) {
		klee_wf_wr32(d, KLEE_DMASHDL_GROUP0_CTRL + g * 4u, 0u);
	}
	klee_wf_wr32(d, KLEE_DMASHDL_GROUP15_CTRL, 0x00300030u);
	klee_wf_wr32(d, KLEE_DMASHDL_QUEUE_MAP0 + 0u,  0x21112000u);
	klee_wf_wr32(d, KLEE_DMASHDL_QUEUE_MAP0 + 4u,  0x21112000u);
	klee_wf_wr32(d, KLEE_DMASHDL_QUEUE_MAP0 + 8u,  0x11111000u);
	klee_wf_wr32(d, KLEE_DMASHDL_QUEUE_MAP0 + 12u, 0x11111000u);
	klee_wf_wr32(d, KLEE_DMASHDL_SCHED_SET0 + 0u,  0x76543210u);
	klee_wf_wr32(d, KLEE_DMASHDL_SCHED_SET0 + 4u,  0xFEDCBA98u);
	klee_wf_clr32(d, KLEE_DMASHDL_PAGE_SETTING, (1u << 16));
	klee_wf_wr32(d, KLEE_DMASHDL_OPTIONAL_CTRL, (0x4u << 16) | 0x8007u);
	klee_wf_dsb();
}

static void
klee_wf_rx_ring_fill(vm_offset_t dram, uint32_t ring_ofs, uint32_t buf_base_ofs)
{
	for (uint32_t i = 0; i < KLEE_WF_RING_CNT; i++) {
		const uint32_t desc_ofs = ring_ofs + i * 16u;
		const uint32_t buf_ofs  = buf_base_ofs + i * KLEE_WF_PKT_BUF_STRIDE;
		const uint32_t buf_pa   = (uint32_t)KLEE_WF_HIF_DRAM_PA + buf_ofs;
		for (uint32_t w = 0; w < 16u; w++) {
			klee_wf_wr32(dram, buf_ofs + w * 4u, 0u);
		}
		klee_wf_wr32(dram, desc_ofs + 0u,  buf_pa);
		klee_wf_wr32(dram, desc_ofs + 4u,  (KLEE_WF_PKT_BUF_STRIDE << 16));
		klee_wf_wr32(dram, desc_ofs + 8u,  0u);
		klee_wf_wr32(dram, desc_ofs + 12u, 0u);
	}
}

static void
klee_wf_wfdma_init(struct klee_wifi_state *h)
{
	uint32_t v = 0;

	klee_wf_clr32(h->wfdma, KLEE_WFDMA_GLO_CFG,
	    (1u << 0) | (1u << 2) | (1u << 15) | (1u << 21) | (1u << 27) | (1u << 28));
	(void)klee_wf_poll_bit(h->wfdma, KLEE_WFDMA_GLO_CFG, (1u << 1) | (1u << 3), 0u, 100, 1000, &v);

	for (uint32_t i = 0; i < (KLEE_WF_RING_CNT * 4u); i++) {
		klee_wf_wr32(h->hif_dram, KLEE_WF_TX0_RING_OFS  + i * 4u, 0u);
		klee_wf_wr32(h->hif_dram, KLEE_WF_TX15_RING_OFS + i * 4u, 0u);
		klee_wf_wr32(h->hif_dram, KLEE_WF_TX16_RING_OFS + i * 4u, 0u);
	}
	klee_wf_rx_ring_fill(h->hif_dram, KLEE_WF_RX0_RING_OFS, KLEE_WF_RX0_BUF_BASE_OFS);
	klee_wf_rx_ring_fill(h->hif_dram, KLEE_WF_RX1_RING_OFS, KLEE_WF_RX1_BUF_BASE_OFS);
	klee_wf_rx_ring_fill(h->hif_dram, KLEE_WF_RX2_RING_OFS, KLEE_WF_RX2_BUF_BASE_OFS);
	klee_wf_rx_ring_fill(h->hif_dram, KLEE_WF_RX3_RING_OFS, KLEE_WF_RX3_BUF_BASE_OFS);
	klee_wf_dsb();

	h->tx0_cidx = h->tx15_cidx = h->tx16_cidx = 0u;
	h->rx0_cidx = h->rx1_cidx = h->rx2_cidx = h->rx3_cidx = KLEE_WF_RING_CNT - 1u;

	klee_wf_wr32(h->wfdma, KLEE_WFDMA_TX0_BASE,  (uint32_t)KLEE_WF_HIF_DRAM_PA + KLEE_WF_TX0_RING_OFS);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_TX0_CNT,   KLEE_WF_RING_CNT);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_TX0_CIDX,  0u);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_TX15_BASE, (uint32_t)KLEE_WF_HIF_DRAM_PA + KLEE_WF_TX15_RING_OFS);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_TX15_CNT,  KLEE_WF_RING_CNT);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_TX15_CIDX, 0u);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_TX16_BASE, (uint32_t)KLEE_WF_HIF_DRAM_PA + KLEE_WF_TX16_RING_OFS);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_TX16_CNT,  KLEE_WF_RING_CNT);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_TX16_CIDX, 0u);

	klee_wf_wr32(h->wfdma, KLEE_WFDMA_RX0_BASE,  (uint32_t)KLEE_WF_HIF_DRAM_PA + KLEE_WF_RX0_RING_OFS);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_RX0_CNT,   KLEE_WF_RING_CNT);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_RX0_CIDX,  h->rx0_cidx);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_RX1_BASE,  (uint32_t)KLEE_WF_HIF_DRAM_PA + KLEE_WF_RX1_RING_OFS);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_RX1_CNT,   KLEE_WF_RING_CNT);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_RX1_CIDX,  h->rx1_cidx);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_RX2_BASE,  (uint32_t)KLEE_WF_HIF_DRAM_PA + KLEE_WF_RX2_RING_OFS);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_RX2_CNT,   KLEE_WF_RING_CNT);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_RX2_CIDX,  h->rx2_cidx);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_RX3_BASE,  (uint32_t)KLEE_WF_HIF_DRAM_PA + KLEE_WF_RX3_RING_OFS);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_RX3_CNT,   KLEE_WF_RING_CNT);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_RX3_CIDX,  h->rx3_cidx);

	/* soc7_0asicConnac2xWfdmaManualPrefetch */
	klee_wf_clr32(h->wfdma, KLEE_WFDMA_GLO_CFG, (1u << 15));
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_RX0_EXT_CTRL,  0x00000004u);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_RX1_EXT_CTRL,  0x00400004u);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_RX2_EXT_CTRL,  0x00800004u);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_RX3_EXT_CTRL,  0x00C00004u);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_RX4_EXT_CTRL,  0x01000004u);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_RX5_EXT_CTRL,  0x01400004u);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_RX6_EXT_CTRL,  0x01800004u);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_RX7_EXT_CTRL,  0x01C00004u);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_TX0_EXT_CTRL,  0x02000004u);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_TX1_EXT_CTRL,  0x02400004u);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_TX2_EXT_CTRL,  0x02800004u);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_TX15_EXT_CTRL, 0x02C00004u);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_TX16_EXT_CTRL, 0x03000004u);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_TX8_EXT_CTRL,  0x03400004u);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_TX9_EXT_CTRL,  0x03800004u);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_TX10_EXT_CTRL, 0x03C00004u);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_TX14_EXT_CTRL, 0x04000004u);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_RST_DTX_PTR, 0xFFFFFFFFu);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_RST_DRX_PTR, 0xFFFFFFFFu);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_RX0_CIDX, h->rx0_cidx);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_RX1_CIDX, h->rx1_cidx);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_RX2_CIDX, h->rx2_cidx);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_RX3_CIDX, h->rx3_cidx);
	klee_wf_dsb();

	klee_wf_dmashdl_init(h->dmashdl);

	klee_wf_set32(h->wfdma, KLEE_WFDMA_GLO_CFG,
	    (1u << 0) | (1u << 2) | (3u << 4) | (1u << 6) | (1u << 10) |
	    (1u << 12) | (1u << 15) | (1u << 21) | (1u << 26) | (1u << 28) | (1u << 30));
	klee_wf_set32(h->host_csr, KLEE_HOST_CSR_WF_BAND0_IRQ_ENA, 1u);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_SW_INT_ENA, 0xFFFFu);
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_HOST_INT_ENA_SET, KLEE_WFDMA_INT_ENA_SOC7);
	klee_wf_dsb();
	h->wfdma_ready = true;
}

static bool
klee_wf_send_init_cmd(struct klee_wifi_state *h, uint32_t ring_idx, uint8_t cid,
                      const uint32_t *body_words, uint32_t body_bytes)
{
	const uint32_t total = (64u + body_bytes + 3u) & ~3u;
	uint32_t *cidx_ptr     = (ring_idx == 15u) ? &h->tx15_cidx : &h->tx16_cidx;
	const uint32_t ring_ofs = (ring_idx == 15u) ? KLEE_WF_TX15_RING_OFS : KLEE_WF_TX16_RING_OFS;
	const uint32_t cidx_reg = (ring_idx == 15u) ? KLEE_WFDMA_TX15_CIDX : KLEE_WFDMA_TX16_CIDX;
	const uint32_t didx_reg = (ring_idx == 15u) ? KLEE_WFDMA_TX15_DIDX : KLEE_WFDMA_TX16_DIDX;
	bool ok = false;

	if (total > KLEE_WF_PKT_BUF_STRIDE) {
		return false;
	}
	lck_mtx_lock(&g_klee_wf_tx15_lock);
	{
		const uint32_t slot = *cidx_ptr;
		const uint32_t next_slot = (slot + 1u) % KLEE_WF_RING_CNT;
		uint32_t didx = klee_wf_rd32(h->wfdma, didx_reg) & 0xFFFu;
		if (next_slot == didx) {
			lck_mtx_unlock(&g_klee_wf_tx15_lock);
			return false;
		}
		const uint32_t bslot = (h->tx_buf_slot++) & 0xFu;
		const uint32_t buf_ofs = KLEE_WF_TX_BUF_BASE_OFS + bslot * KLEE_WF_PKT_BUF_STRIDE;
		const uint32_t buf_pa  = (uint32_t)KLEE_WF_HIF_DRAM_PA + buf_ofs;
		const uint32_t desc_ofs = ring_ofs + slot * 16u;
		const uint8_t seq = ++h->cmd_seq;

		for (uint32_t w = 0; w < 16u; w++) {
			klee_wf_wr32(h->hif_dram, buf_ofs + w * 4u, 0u);
		}
		klee_wf_wr32(h->hif_dram, buf_ofs + 0u,  (total & 0xFFFFu) | (2u << 23));
		klee_wf_wr32(h->hif_dram, buf_ofs + 4u,  (1u << 16));
		klee_wf_wr32(h->hif_dram, buf_ofs + 32u, ((total - 32u) & 0xFFFFu) | (0x8000u << 16));
		klee_wf_wr32(h->hif_dram, buf_ofs + 36u, (uint32_t)cid | (0xA0u << 8) | ((uint32_t)seq << 24));
		for (uint32_t w = 16u; w < (total / 4u); w++) {
			klee_wf_wr32(h->hif_dram, buf_ofs + w * 4u,
			    (body_words != NULL) ? body_words[w - 16u] : 0u);
		}
		klee_wf_wr32(h->hif_dram, desc_ofs + 0u, buf_pa);
		klee_wf_wr32(h->hif_dram, desc_ofs + 4u, ((total & 0x3FFFu) << 16) | (1u << 30));
		klee_wf_wr32(h->hif_dram, desc_ofs + 8u, 0u);
		klee_wf_wr32(h->hif_dram, desc_ofs + 12u, 0u);
		klee_wf_dsb();
		*cidx_ptr = next_slot;
		klee_wf_wr32(h->wfdma, cidx_reg, *cidx_ptr);
		klee_wf_dsb();
		for (unsigned i = 0; i < 400u; i++) {
			didx = klee_wf_rd32(h->wfdma, didx_reg) & 0xFFFu;
			if (didx == *cidx_ptr) {
				ok = true;
				break;
			}
			delay(1000);
		}
	}
	lck_mtx_unlock(&g_klee_wf_tx15_lock);
	return ok;
}

static bool
klee_wf_send_wifi_cmd(struct klee_wifi_state *h, uint8_t cid, bool set_query,
                      const void *body, uint32_t body_bytes)
{
	const uint32_t total = (64u + body_bytes + 3u) & ~3u;
	const uint8_t *bp = (const uint8_t *)body;
	bool ok = false;

	if (total > KLEE_WF_PKT_BUF_STRIDE) {
		return false;
	}
	lck_mtx_lock(&g_klee_wf_tx15_lock);
	{
		const uint32_t slot = h->tx15_cidx;
		const uint32_t next_slot = (slot + 1u) % KLEE_WF_RING_CNT;
		if (next_slot == (klee_wf_rd32(h->wfdma, KLEE_WFDMA_TX15_DIDX) & 0xFFFu)) {
			lck_mtx_unlock(&g_klee_wf_tx15_lock);
			return false;
		}
		const uint32_t bslot = (h->tx_buf_slot++) & 0xFu;
		const uint32_t buf_ofs = KLEE_WF_TX_BUF_BASE_OFS + bslot * KLEE_WF_PKT_BUF_STRIDE;
		const uint32_t buf_pa  = (uint32_t)KLEE_WF_HIF_DRAM_PA + buf_ofs;
		const uint32_t desc_ofs = KLEE_WF_TX15_RING_OFS + slot * 16u;
		const uint8_t seq = ++h->cmd_seq;

		for (uint32_t w = 0; w < 16u; w++) {
			klee_wf_wr32(h->hif_dram, buf_ofs + w * 4u, 0u);
		}
		klee_wf_wr32(h->hif_dram, buf_ofs + 0u,  (total & 0xFFFFu) | (2u << 23));
		klee_wf_wr32(h->hif_dram, buf_ofs + 4u,  (1u << 16));
		klee_wf_wr32(h->hif_dram, buf_ofs + 32u, ((total - 32u) & 0xFFFFu) | (0x8000u << 16));
		klee_wf_wr32(h->hif_dram, buf_ofs + 36u,
		    (uint32_t)cid | (0xA0u << 8) | ((set_query ? 1u : 0u) << 16) | ((uint32_t)seq << 24));
		for (uint32_t off = 0; off < body_bytes; off += 4u) {
			uint32_t w = 0;
			for (uint32_t b = 0; b < 4u && (off + b) < body_bytes; b++) {
				w |= ((uint32_t)bp[off + b]) << (b * 8u);
			}
			klee_wf_wr32(h->hif_dram, buf_ofs + 64u + off, w);
		}
		klee_wf_wr32(h->hif_dram, desc_ofs + 0u, buf_pa);
		klee_wf_wr32(h->hif_dram, desc_ofs + 4u, ((total & 0x3FFFu) << 16) | (1u << 30));
		klee_wf_wr32(h->hif_dram, desc_ofs + 8u, 0u);
		klee_wf_wr32(h->hif_dram, desc_ofs + 12u, 0u);
		klee_wf_dsb();
		h->tx15_cidx = next_slot;
		klee_wf_wr32(h->wfdma, KLEE_WFDMA_TX15_CIDX, h->tx15_cidx);
		klee_wf_dsb();
		for (unsigned i = 0; i < 400u; i++) {
			if ((klee_wf_rd32(h->wfdma, KLEE_WFDMA_TX15_DIDX) & 0xFFFu) == h->tx15_cidx) {
				ok = true;
				break;
			}
			delay(1000);
		}
	}
	lck_mtx_unlock(&g_klee_wf_tx15_lock);
	return ok;
}

static bool
klee_wf_send_mgmt_frame(struct klee_wifi_state *h, const uint8_t *frm, uint32_t flen,
                        uint8_t wlan_idx, uint8_t band, uint8_t pid)
{
	/* Fix #1: always send MMPDU on MCU_Q1_INDEX (1) with PKT_FORMAT_COMMAND (2) */
	const uint32_t tx_bytes = 32u + flen;
	const uint32_t dma_len  = (tx_bytes + 3u) & ~3u;
	const uint16_t fc       = (flen >= 2u) ? klee_wf_get_le16(frm) : 0u;
	const uint32_t ftype    = (uint32_t)((fc >> 2) & 0x3u);
	const uint32_t fsub     = (uint32_t)((fc >> 4) & 0xFu);
	const uint32_t rate     = (band == 2u) ? 0x004Bu : 0x0000u;
	bool ok = false;

	if (dma_len > KLEE_WF_PKT_BUF_STRIDE || flen < 24u) {
		return false;
	}
	lck_mtx_lock(&g_klee_wf_tx15_lock);
	{
		const uint32_t slot = h->tx15_cidx;
		const uint32_t next_slot = (slot + 1u) % KLEE_WF_RING_CNT;
		if (next_slot == (klee_wf_rd32(h->wfdma, KLEE_WFDMA_TX15_DIDX) & 0xFFFu)) {
			lck_mtx_unlock(&g_klee_wf_tx15_lock);
			return false;
		}
		const uint32_t bslot    = (h->tx_buf_slot++) & 0xFu;
		const uint32_t buf_ofs  = KLEE_WF_TX_BUF_BASE_OFS + bslot * KLEE_WF_PKT_BUF_STRIDE;
		const uint32_t buf_pa   = (uint32_t)KLEE_WF_HIF_DRAM_PA + buf_ofs;
		const uint32_t desc_ofs = KLEE_WF_TX15_RING_OFS + slot * 16u;

		klee_wf_wr32(h->hif_dram, buf_ofs + 0u,
		    (tx_bytes & 0xFFFFu) | (((8u + 24u) >> 1) << 16) | (2u << 23) | (KLEE_WF_TXQ_MCU_Q1 << 25));
		klee_wf_wr32(h->hif_dram, buf_ofs + 4u,
		    ((uint32_t)wlan_idx & 0x3FFu) | (1u << 10) | ((24u >> 1) << 11) | (2u << 16) | (1u << 31));
		klee_wf_wr32(h->hif_dram, buf_ofs + 8u, fsub | (ftype << 4) | (32u << 16) | (1u << 31));
		klee_wf_wr32(h->hif_dram, buf_ofs + 12u, (7u << 11) | (1u << 28));
		klee_wf_wr32(h->hif_dram, buf_ofs + 16u, 0u);
		klee_wf_wr32(h->hif_dram, buf_ofs + 20u, (pid != 0u) ? ((uint32_t)pid | (1u << 9)) : 0u);
		klee_wf_wr32(h->hif_dram, buf_ofs + 24u, (rate & 0x3FFFu) << 16);
		klee_wf_wr32(h->hif_dram, buf_ofs + 28u, (fsub << 16) | (ftype << 20));
		for (uint32_t off = 0; off < flen; off += 4u) {
			uint32_t w = 0;
			for (uint32_t b = 0; b < 4u && (off + b) < flen; b++) {
				w |= ((uint32_t)frm[off + b]) << (b * 8u);
			}
			klee_wf_wr32(h->hif_dram, buf_ofs + 32u + off, w);
		}
		klee_wf_wr32(h->hif_dram, desc_ofs + 0u, buf_pa);
		klee_wf_wr32(h->hif_dram, desc_ofs + 4u, ((dma_len & 0x3FFFu) << 16) | (1u << 30));
		klee_wf_wr32(h->hif_dram, desc_ofs + 8u, 0u);
		klee_wf_wr32(h->hif_dram, desc_ofs + 12u, 0u);
		klee_wf_dsb();
		h->tx15_cidx = next_slot;
		klee_wf_wr32(h->wfdma, KLEE_WFDMA_TX15_CIDX, h->tx15_cidx);
		klee_wf_dsb();
		for (unsigned i = 0; i < 200u; i++) {
			if ((klee_wf_rd32(h->wfdma, KLEE_WFDMA_TX15_DIDX) & 0xFFFu) == h->tx15_cidx) {
				ok = true;
				break;
			}
			delay(500);
		}
	}
	lck_mtx_unlock(&g_klee_wf_tx15_lock);
	return ok;
}

static bool
klee_wf_cmd_set_domain_cn(struct klee_wifi_state *h, bool single_sku)
{
	/* Fix #2: Country "CN" packed little-endian ('C' low byte, 'N' high byte = 0x4E43) */
	if (single_sku) {
		static const uint16_t ch2g[13] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13 };
		static const uint16_t ch5g[9]  = { 36, 40, 44, 48, 149, 153, 157, 161, 165 };
		uint8_t buf[12 + 22 * 8];
		uint32_t off = 12u;

		memset(buf, 0, sizeof(buf));
		buf[0] = KLEE_WF_COUNTRY_0;
		buf[1] = KLEE_WF_COUNTRY_1;
		buf[4] = 1u; buf[5] = 1u;
		buf[8] = 13u; buf[9] = 9u;
		for (unsigned i = 0; i < 13u; i++, off += 8u) {
			klee_wf_put_le16(buf + off, ch2g[i]);
		}
		for (unsigned i = 0; i < 9u; i++, off += 8u) {
			klee_wf_put_le16(buf + off, ch5g[i]);
		}
		return klee_wf_send_wifi_cmd(h, 0x0Fu, true, buf, (uint32_t)sizeof(buf));
	} else {
		uint8_t buf[4 + 6 * 8 + 4];
		memset(buf, 0, sizeof(buf));
		buf[0] = KLEE_WF_COUNTRY_0;
		buf[1] = KLEE_WF_COUNTRY_1;
		buf[4] = 81u;  buf[5] = 1u;  buf[6] = 1u;  buf[7] = 1u;   buf[8] = 13u;
		buf[12] = 115u; buf[13] = 2u; buf[14] = 4u; buf[15] = 36u; buf[16] = 4u;
		buf[20] = 125u; buf[21] = 2u; buf[22] = 4u; buf[23] = 149u; buf[24] = 5u;
		buf[52] = 1u; buf[53] = 1u;
		return klee_wf_send_wifi_cmd(h, 0x0Fu, true, buf, (uint32_t)sizeof(buf));
	}
}

static bool
klee_wf_cmd_set_bss_info(struct klee_wifi_state *h, const struct darwin_sta_bss *bss,
                         uint8_t conn_state, uint8_t auth_mode, uint8_t enc_status,
                         uint8_t ch, uint8_t band)
{
	uint8_t cmd[116];
	memset(cmd, 0, sizeof(cmd));
	cmd[1] = conn_state;
	if (bss != NULL) {
		uint8_t slen = (bss->ssid_length <= 32u) ? bss->ssid_length : 32u;
		cmd[3] = slen;
		memcpy(cmd + 4u, bss->ssid, slen);
		memcpy(cmd + 36u, bss->bssid, 6u);
	}
	cmd[42] = 1u;
	klee_wf_put_le16(cmd + 44u, (band == 2u) ? 0x0FF0u : 0x0FFFu);
	klee_wf_put_le16(cmd + 46u, (band == 2u) ? 0x0150u : 0x000Fu);
	cmd[48] = (bss != NULL) ? 0u : 0xFFu;
	klee_wf_put_le16(cmd + 50u, (band == 2u) ? 0x004Bu : 0x0000u);
	cmd[52] = (band == 2u) ? 3u : 1u;
	cmd[53] = auth_mode;
	cmd[54] = enc_status;
	cmd[55] = (band == 2u) ? 0x18u : 0x13u;
	cmd[58] = KLEE_WF_BMC_WLAN_IDX;
	cmd[69] = band;
	cmd[70] = ch;
	/* Fix #3: corrected rBssRlmParam offsets (+13/+14/+20/+21 from 68) */
	cmd[KLEE_WF_RLM_OFS_SHORT_PREAMBLE] = 1u;
	cmd[KLEE_WF_RLM_OFS_SHORT_SLOT]     = 1u;
	cmd[KLEE_WF_RLM_OFS_TX_NSS]         = 1u;
	cmd[KLEE_WF_RLM_OFS_RX_NSS]         = 1u;
	cmd[90] = 0xFFu;
	cmd[93] = 1u;
	return klee_wf_send_wifi_cmd(h, 0x12u, true, cmd, (uint32_t)sizeof(cmd));
}

static bool
klee_wf_cmd_update_sta_record(struct klee_wifi_state *h, const uint8_t bssid[6],
                              uint8_t sta_state, uint16_t aid, uint8_t band)
{
	uint8_t cmd[208];
	memset(cmd, 0, sizeof(cmd));
	cmd[1] = 0x41u;
	memcpy(cmd + 2u, bssid, 6u);
	klee_wf_put_le16(cmd + 8u, aid);
	klee_wf_put_le16(cmd + 10u, 10u);
	cmd[13] = (band == 2u) ? 0x18u : 0x13u;
	klee_wf_put_le16(cmd + 14u, (band == 2u) ? 0x0FF0u : 0x0FFFu);
	klee_wf_put_le16(cmd + 16u, (band == 2u) ? 0x0150u : 0x000Fu);
	cmd[18] = 1u;
	cmd[20] = sta_state;
	cmd[21] = 0xFFu;
	cmd[24] = 0xFFu;
	cmd[54] = KLEE_WF_AP_WLAN_IDX;
	cmd[KLEE_WF_STAREC_OFS_BMC_WIDX] = 0xFFu;
	klee_wf_put_le16(cmd + 74u, (band == 2u) ? 0x004Bu : 0x0000u);
	/* Fix #4: u2PfmuId = 0xFFFF at offset 94 */
	klee_wf_put_le16(cmd + KLEE_WF_STAREC_OFS_PFMU_ID, 0xFFFFu);
	return klee_wf_send_wifi_cmd(h, 0x13u, true, cmd, (uint32_t)sizeof(cmd));
}

static bool
klee_wf_cmd_bss_activate(struct klee_wifi_state *h, bool active)
{
	uint8_t cmd[12];
	memset(cmd, 0, sizeof(cmd));
	cmd[1] = active ? 1u : 0u;
	if (active) {
		memcpy(cmd + 4u, h->mac_addr, 6u);
	}
	cmd[10] = KLEE_WF_BMC_WLAN_IDX;
	return klee_wf_send_wifi_cmd(h, 0x11u, true, cmd, (uint32_t)sizeof(cmd));
}

static int
klee_wf_rx_pop_ring(struct klee_wifi_state *h, uint32_t ring_idx, uint8_t *out, uint32_t cap)
{
	uint32_t *cidx_ptr, ring_ofs, buf_base, cidx_reg;
	uint32_t next, desc_ofs, w1, rxlen, copy_len, buf_ofs, buf_pa;

	if (ring_idx == 0u) {
		cidx_ptr = &h->rx0_cidx; ring_ofs = KLEE_WF_RX0_RING_OFS;
		buf_base = KLEE_WF_RX0_BUF_BASE_OFS; cidx_reg = KLEE_WFDMA_RX0_CIDX;
	} else if (ring_idx == 1u) {
		cidx_ptr = &h->rx1_cidx; ring_ofs = KLEE_WF_RX1_RING_OFS;
		buf_base = KLEE_WF_RX1_BUF_BASE_OFS; cidx_reg = KLEE_WFDMA_RX1_CIDX;
	} else {
		cidx_ptr = &h->rx2_cidx; ring_ofs = KLEE_WF_RX2_RING_OFS;
		buf_base = KLEE_WF_RX2_BUF_BASE_OFS; cidx_reg = KLEE_WFDMA_RX2_CIDX;
	}
	next = (*cidx_ptr + 1u) % KLEE_WF_RING_CNT;
	desc_ofs = ring_ofs + next * 16u;
	w1 = klee_wf_rd32(h->hif_dram, desc_ofs + 4u);
	if ((w1 & (1u << 31)) == 0u) {
		return 0;
	}
	/* Acquire barrier: ensure DDONE observation orders before reading RX payload words */
	klee_wf_dsb();
	rxlen = (w1 >> 16) & 0x3FFFu;
	copy_len = (rxlen < cap) ? rxlen : cap;
	buf_ofs = buf_base + next * KLEE_WF_PKT_BUF_STRIDE;
	buf_pa  = (uint32_t)KLEE_WF_HIF_DRAM_PA + buf_ofs;
	for (uint32_t off = 0; off < copy_len; off += 4u) {
		uint32_t w = klee_wf_rd32(h->hif_dram, buf_ofs + off);
		for (uint32_t b = 0; b < 4u && (off + b) < copy_len; b++) {
			out[off + b] = (uint8_t)((w >> (b * 8u)) & 0xFFu);
		}
	}
	klee_wf_wr32(h->hif_dram, desc_ofs + 0u, buf_pa);
	klee_wf_wr32(h->hif_dram, desc_ofs + 4u, (KLEE_WF_PKT_BUF_STRIDE << 16));
	klee_wf_wr32(h->hif_dram, desc_ofs + 8u, 0u);
	klee_wf_wr32(h->hif_dram, desc_ofs + 12u, 0u);
	klee_wf_dsb();
	*cidx_ptr = next;
	klee_wf_wr32(h->wfdma, cidx_reg, *cidx_ptr);
	klee_wf_dsb();
	return (int)copy_len;
}

static void
klee_wf_rx3_drain(struct klee_wifi_state *h)
{
	lck_mtx_lock(&g_klee_wf_rx3_lock);
	for (unsigned i = 0; i < 32u; i++) {
		uint32_t next = (h->rx3_cidx + 1u) % KLEE_WF_RING_CNT;
		uint32_t desc_ofs = KLEE_WF_RX3_RING_OFS + next * 16u;
		if ((klee_wf_rd32(h->hif_dram, desc_ofs + 4u) & (1u << 31)) == 0u) {
			break;
		}
		klee_wf_dsb();
		uint32_t buf_pa = (uint32_t)KLEE_WF_HIF_DRAM_PA +
		                  KLEE_WF_RX3_BUF_BASE_OFS + next * KLEE_WF_PKT_BUF_STRIDE;
		klee_wf_wr32(h->hif_dram, desc_ofs + 0u, buf_pa);
		klee_wf_wr32(h->hif_dram, desc_ofs + 4u, (KLEE_WF_PKT_BUF_STRIDE << 16));
		klee_wf_wr32(h->hif_dram, desc_ofs + 8u, 0u);
		klee_wf_wr32(h->hif_dram, desc_ofs + 12u, 0u);
		klee_wf_dsb();
		h->rx3_cidx = next;
		klee_wf_wr32(h->wfdma, KLEE_WFDMA_RX3_CIDX, h->rx3_cidx);
		klee_wf_dsb();
	}
	lck_mtx_unlock(&g_klee_wf_rx3_lock);
}

static uint32_t
klee_wf_rxd_payload_ofs(const uint8_t *pkt, uint32_t rxlen, bool *hdr_tran_out)
{
	uint32_t dw1 = klee_wf_get_le32(pkt + 4u);
	uint32_t dw2 = klee_wf_get_le32(pkt + 8u);
	uint32_t grp = (dw1 >> 11) & 0x1Fu;
	uint32_t ofs = 24u + (((dw2 >> 14) & 3u) << 1);

	if (hdr_tran_out != NULL) {
		*hdr_tran_out = ((dw2 & (1u << 13)) != 0u);
	}
	if (grp & (1u << 3)) { ofs += 16u; }
	if (grp & (1u << 0)) { ofs += 16u; }
	if (grp & (1u << 1)) { ofs += 8u;  }
	if (grp & (1u << 2)) { ofs += 8u;  }
	if (grp & (1u << 4)) { ofs += 64u; }
	return (ofs <= rxlen) ? ofs : rxlen;
}

static bool
klee_wf_send_data_locked(struct klee_wifi_state *h, const uint8_t *eth,
                         uint32_t eth_len, bool protect)
{
	uint32_t bslot, buf_ofs, buf_pa, slot, desc_ofs, token;

	if (!h->fw_ready || !h->powered || eth_len < 14u || eth_len > (KLEE_WF_TX0_BUF_STRIDE - 64u)) {
		return false;
	}
	klee_wf_rx3_drain(h);
	slot     = h->tx0_cidx;
	if (((slot + 1u) % KLEE_WF_RING_CNT) == (klee_wf_rd32(h->wfdma, KLEE_WFDMA_TX0_DIDX) & 0xFFFu)) {
		return false;
	}
	bslot    = (h->tx0_buf_slot++) % KLEE_WF_TX0_BUF_CNT;
	buf_ofs  = KLEE_WF_TX0_BUF_BASE_OFS + bslot * KLEE_WF_TX0_BUF_STRIDE;
	buf_pa   = (uint32_t)KLEE_WF_HIF_DRAM_PA + buf_ofs;
	desc_ofs = KLEE_WF_TX0_RING_OFS + slot * 16u;
	token    = (h->tx0_token++ & 0x3FFu);

	/* Fix #5: never set DW2 BIT(10) BMC on Infrastructure STA TX0 frames */
	klee_wf_wr32(h->hif_dram, buf_ofs + 0u,
	    ((32u + eth_len) & 0xFFFFu) | (((12u + 8u) >> 1) << 16));
	klee_wf_wr32(h->hif_dram, buf_ofs + 4u,
	    KLEE_WF_AP_WLAN_IDX | (1u << 10) | (1u << 15) | (1u << 31));
	klee_wf_wr32(h->hif_dram, buf_ofs + 8u, (32u << 16));
	klee_wf_wr32(h->hif_dram, buf_ofs + 12u, (protect ? (1u << 1) : 0u) | (7u << 11));
	for (uint32_t w = 4u; w < 8u; w++) {
		klee_wf_wr32(h->hif_dram, buf_ofs + w * 4u, 0u);
	}
	klee_wf_wr32(h->hif_dram, buf_ofs + 32u, token | 0x8000u);
	klee_wf_wr32(h->hif_dram, buf_ofs + 36u, 0u);
	klee_wf_wr32(h->hif_dram, buf_ofs + 40u, buf_pa + 64u);
	klee_wf_wr32(h->hif_dram, buf_ofs + 44u, (eth_len & 0x0FFFu) | 0x8000u);
	for (uint32_t w = 12u; w < 16u; w++) {
		klee_wf_wr32(h->hif_dram, buf_ofs + w * 4u, 0u);
	}
	for (uint32_t off = 0; off < eth_len; off += 4u) {
		uint32_t w = 0;
		for (uint32_t b = 0; b < 4u && (off + b) < eth_len; b++) {
			w |= ((uint32_t)eth[off + b]) << (b * 8u);
		}
		klee_wf_wr32(h->hif_dram, buf_ofs + 64u + off, w);
	}
	klee_wf_wr32(h->hif_dram, desc_ofs + 0u, buf_pa);
	klee_wf_wr32(h->hif_dram, desc_ofs + 4u, (64u << 16) | (1u << 30));
	klee_wf_wr32(h->hif_dram, desc_ofs + 8u, 0u);
	klee_wf_wr32(h->hif_dram, desc_ofs + 12u, 0u);
	klee_wf_dsb();
	h->tx0_cidx = (slot + 1u) % KLEE_WF_RING_CNT;
	klee_wf_wr32(h->wfdma, KLEE_WFDMA_TX0_CIDX, h->tx0_cidx);
	klee_wf_dsb();
	return true;
}

static uint16_t
klee_wf_ch_to_freq(uint8_t ch, uint8_t rf_band)
{
	if (rf_band == 0u && ch >= 1u && ch <= 13u) {
		return (uint16_t)(2407u + (uint16_t)ch * 5u);
	}
	if (rf_band == 0u && ch == 14u) {
		return 2484u;
	}
	if (ch >= 36u && ch <= 177u) {
		return (uint16_t)(5000u + (uint16_t)ch * 5u);
	}
	return 2412u;
}

static void
klee_wf_freq_to_ch_band(uint16_t freq, uint8_t *ch_out, uint8_t *band_out)
{
	if (freq >= 2412u && freq <= 2472u) {
		*ch_out = (uint8_t)((freq - 2407u) / 5u); *band_out = 1u; return;
	}
	if (freq == 2484u) {
		*ch_out = 14u; *band_out = 1u; return;
	}
	if (freq >= 5180u && freq <= 5885u) {
		*ch_out = (uint8_t)((freq - 5000u) / 5u); *band_out = 2u; return;
	}
	*ch_out = 1u; *band_out = 1u;
}

static void
klee_wf_record_beacon(const uint8_t *pkt, uint32_t rxlen)
{
	bool ht = false;
	uint32_t ofs, flen, ie_len;
	const uint8_t *frm;
	uint8_t ch, band, ssid_len = 0, ds_ch = 0, ssid[32];
	int16_t rssi = -60;
	unsigned idx;

	if (rxlen < 24u) {
		return;
	}
	ofs = klee_wf_rxd_payload_ofs(pkt, rxlen, &ht);
	if (ht || ofs + 36u > rxlen) {
		return;
	}
	frm = pkt + ofs;
	flen = rxlen - ofs;
	if (frm[0] != 0x80u && frm[0] != 0x50u) {
		return;
	}
	band = (uint8_t)((klee_wf_get_le32(pkt + 4u) >> 28) & 1u);
	ch   = (uint8_t)((klee_wf_get_le32(pkt + 12u) >> 8) & 0xFFu);
	ie_len = flen - 36u;
	if (ie_len > DARWIN_STA_ELEMENTS_MOST) {
		ie_len = DARWIN_STA_ELEMENTS_MOST;
	}
	memset(ssid, 0, sizeof(ssid));
	for (uint32_t p = 0; p + 2u <= ie_len; ) {
		uint8_t tag = frm[36u + p], tlen = frm[36u + p + 1u];
		if (p + 2u + tlen > ie_len) {
			break;
		}
		if (tag == 0u && tlen <= 32u) {
			ssid_len = tlen;
			if (tlen > 0u) {
				memcpy(ssid, frm + 36u + p + 2u, tlen);
			}
		} else if (tag == 3u && tlen == 1u) {
			ds_ch = frm[36u + p + 2u];
		}
		p += 2u + tlen;
	}

	lck_mtx_lock(&g_klee_wf_lock);
	for (idx = 0; idx < g_klee_wf_bss_cnt; idx++) {
		if (memcmp(g_klee_wf_bss[idx].bssid, frm + 16u, 6u) == 0) {
			break;
		}
	}
	if (idx == g_klee_wf_bss_cnt) {
		if (g_klee_wf_bss_cnt >= KLEE_WF_BSS_MAX) {
			lck_mtx_unlock(&g_klee_wf_lock);
			return;
		}
		idx = g_klee_wf_bss_cnt++;
		memset(&g_klee_wf_bss[idx], 0, sizeof(g_klee_wf_bss[idx]));
		memcpy(g_klee_wf_bss[idx].bssid, frm + 16u, 6u);
	}
	if (ssid_len > 0u || g_klee_wf_bss[idx].ssid_length == 0u) {
		memcpy(g_klee_wf_bss[idx].ssid, ssid, ssid_len);
		g_klee_wf_bss[idx].ssid_length = ssid_len;
	}
	g_klee_wf_bss[idx].frequency       = klee_wf_ch_to_freq((ds_ch != 0u && band == 0u) ? ds_ch : ch, band);
	g_klee_wf_bss[idx].rssi            = rssi;
	g_klee_wf_bss[idx].beacon_interval = klee_wf_get_le16(frm + 32u);
	g_klee_wf_bss[idx].capability      = klee_wf_get_le16(frm + 34u);
	g_klee_wf_bss[idx].elements_length = (uint16_t)ie_len;
	memcpy(g_klee_wf_bss[idx].elements, frm + 36u, ie_len);
	lck_mtx_unlock(&g_klee_wf_lock);
}

/* ---- darwin_net_link + darwin_sta_ops glue (matching sys/board/net.h & sta.h) ---- */

static bool
klee_wf_net_transmit(mbuf_t packet, size_t length)
{
	bool ok, can_tx, protect;

	if (length < 14u || length > sizeof(g_klee_wf_tx_buf)) {
		return false;
	}
	lck_mtx_lock(&g_klee_wf_lock);
	can_tx = g_klee_wf.fw_ready && g_klee_wf.powered &&
	         g_klee_wf.joined && !g_klee_wf.scanning && !g_klee_wf.joining;
	protect = g_klee_wf.protected_link;
	lck_mtx_unlock(&g_klee_wf_lock);
	if (!can_tx) {
		return false;
	}
	lck_mtx_lock(&g_klee_wf_tx0_lock);
	if (mbuf_copydata(packet, 0, length, g_klee_wf_tx_buf) != 0) {
		lck_mtx_unlock(&g_klee_wf_tx0_lock);
		return false;
	}
	ok = klee_wf_send_data_locked(&g_klee_wf, g_klee_wf_tx_buf,
	    (uint32_t)length, protect);
	lck_mtx_unlock(&g_klee_wf_tx0_lock);
	return ok;
}

static unsigned
klee_wf_net_poll(void)
{
	static uint8_t pkt[2048];
	unsigned got = 0;
	bool can_rx;

	lck_mtx_lock(&g_klee_wf_lock);
	can_rx = g_klee_wf.fw_ready && g_klee_wf.joined &&
	         !g_klee_wf.scanning && !g_klee_wf.joining;
	lck_mtx_unlock(&g_klee_wf_lock);
	if (!can_rx) {
		return 0u;
	}
	for (uint32_t r = 0; r < 2u; r++) {
		int len;
		while ((len = klee_wf_rx_pop_ring(&g_klee_wf, r, pkt, sizeof(pkt))) > 0) {
			bool ht = false;
			uint32_t ofs = klee_wf_rxd_payload_ofs(pkt, (uint32_t)len, &ht);
			if (ht && ofs + 14u <= (uint32_t)len && (uint32_t)len - ofs <= DARWIN_NET_FRAME_MAX) {
				darwin_net_input(pkt + ofs, (size_t)((uint32_t)len - ofs));
				got++;
			}
		}
	}
	klee_wf_rx3_drain(&g_klee_wf);
	return got;
}

static int
klee_wf_sta_power(bool on)
{
	bool notify_down = false;

	lck_mtx_lock(&g_klee_wf_lock);
	g_klee_wf.powered = on;
	if (!on && g_klee_wf.joined) {
		g_klee_wf.joined = false;
		g_klee_wf.protected_link = false;
		notify_down = true;
	}
	lck_mtx_unlock(&g_klee_wf_lock);
	if (notify_down) {
		darwin_net_link_state(false);
	}
	return 0;
}

static int
klee_wf_sta_scan(const struct darwin_sta_scan *what)
{
	static uint8_t pkt[2048];
	static const uint8_t def_ch[22][2] = {
		{1,1},{1,2},{1,3},{1,4},{1,5},{1,6},{1,7},{1,8},{1,9},{1,10},{1,11},{1,12},{1,13},
		{2,36},{2,40},{2,44},{2,48},{2,149},{2,153},{2,157},{2,161},{2,165}
	};
	/* struct wf_cmd_scan_req_v2 compact header + 32 ch + 600 IE tail (matches gen4m) */
	static uint8_t req[1200];
	bool done = false;

	if (!g_klee_wf.fw_ready || !g_klee_wf.powered) {
		return EIO;
	}
	memset(req, 0, sizeof(req));
	req[0] = ++g_klee_wf.scan_seq;
	req[2] = (what != NULL && what->passive) ? 0u : 1u;
	req[3] = 1u; /* WILDCARD */
	if (what != NULL && what->ssid_length > 0u && what->ssid_length <= 32u) {
		req[3] = (1u << 2); /* SPECIFIED */
		req[4] = 1u;
		klee_wf_put_le32(req + 8u, what->ssid_length);
		memcpy(req + 12u, what->ssid, what->ssid_length);
	}
	req[5] = 2u; /* num_probe_req */
	req[7] = 1u; /* version */
	klee_wf_put_le16(req + 154u, (what != NULL && what->dwell_ms != 0u) ? what->dwell_ms : 50u);
	klee_wf_put_le16(req + 156u, 5000u);
	req[158] = 4u;  /* SCAN_CHANNEL_SPECIFIED */
	req[159] = 22u;
	memcpy(req + 160u, def_ch, sizeof(def_ch));

	lck_mtx_lock(&g_klee_wf_lock);
	g_klee_wf_bss_cnt = 0u;
	g_klee_wf.scanning = true;
	lck_mtx_unlock(&g_klee_wf_lock);

	while (klee_wf_rx_pop_ring(&g_klee_wf, 2u, pkt, sizeof(pkt)) > 0) {}
	if (!klee_wf_send_wifi_cmd(&g_klee_wf, 0x03u, true, req, (uint32_t)sizeof(req))) {
		lck_mtx_lock(&g_klee_wf_lock);
		g_klee_wf.scanning = false;
		lck_mtx_unlock(&g_klee_wf_lock);
		return EIO;
	}
	for (unsigned t = 0; t < 5500u && !done; t += 10u) {
		int len;
		while ((len = klee_wf_rx_pop_ring(&g_klee_wf, 2u, pkt, sizeof(pkt))) > 0) {
			uint16_t sw = (len >= 24) ? (uint16_t)((klee_wf_get_le32(pkt) >> 16) & 0x380Fu) : 0u;
			if (sw == 0x3801u) {
				klee_wf_record_beacon(pkt, (uint32_t)len);
			} else if (sw == 0x3800u && len >= 36 && pkt[28] == 0x0Du) {
				done = true;
				break;
			}
		}
		if (!done) {
			delay_for_interval(10, NSEC_PER_MSEC);
		}
	}
	lck_mtx_lock(&g_klee_wf_lock);
	g_klee_wf.scanning = false;
	lck_mtx_unlock(&g_klee_wf_lock);
	return done ? 0 : ETIMEDOUT;
}

static void
klee_wf_sta_heard(void (*each)(const struct darwin_sta_bss *bss, void *context), void *context)
{
	struct darwin_sta_bss snap;

	for (unsigned i = 0; i < KLEE_WF_BSS_MAX; i++) {
		bool ok = false;
		lck_mtx_lock(&g_klee_wf_lock);
		if (i < g_klee_wf_bss_cnt) {
			snap = g_klee_wf_bss[i];
			ok = true;
		}
		lck_mtx_unlock(&g_klee_wf_lock);
		if (!ok) {
			break;
		}
		each(&snap, context);
	}
}

static int
klee_wf_sta_leave(void)
{
	struct klee_wifi_state *h = &g_klee_wf;
	uint8_t bssid[6], own_mac[6];
	uint16_t freq, seq;
	bool was_joined;

	lck_mtx_lock(&g_klee_wf_lock);
	was_joined = h->joined;
	memcpy(bssid, h->joined_bss.bssid, 6u);
	memcpy(own_mac, h->mac_addr, 6u);
	freq = h->joined_bss.frequency;
	seq = h->mgmt_seq++;
	h->joined = false;
	h->protected_link = false;
	lck_mtx_unlock(&g_klee_wf_lock);

	if (was_joined) {
		uint8_t deauth[26], ch = 1u, band = 1u;
		klee_wf_freq_to_ch_band(freq, &ch, &band);
		memset(deauth, 0, sizeof(deauth));
		deauth[0] = 0xC0u;
		memcpy(deauth + 4u, bssid, 6u);
		memcpy(deauth + 10u, own_mac, 6u);
		memcpy(deauth + 16u, bssid, 6u);
		klee_wf_put_le16(deauth + 22u, (uint16_t)((seq & 0x0FFFu) << 4));
		klee_wf_put_le16(deauth + 24u, 3u);
		(void)klee_wf_send_mgmt_frame(h, deauth, sizeof(deauth), KLEE_WF_AP_WLAN_IDX, band, 0u);
		(void)klee_wf_cmd_set_bss_info(h, NULL, 1u, 0u, 1u, 1u, 1u);
		(void)klee_wf_cmd_bss_activate(h, false);
		(void)klee_wf_cmd_bss_activate(h, true);
		darwin_net_link_state(false);
	}
	return 0;
}

static int
klee_wf_sta_join(const struct darwin_sta_join *what)
{
	static uint8_t pkt[2048];
	static const uint8_t rates_2g[10] = { 1u, 8u, 0x82u, 0x84u, 0x8Bu, 0x96u, 0x0Cu, 0x12u, 0x18u, 0x24u };
	static const uint8_t rates_5g[10] = { 1u, 8u, 0x8Cu, 0x12u, 0x98u, 0x24u, 0xB0u, 0x48u, 0x60u, 0x6Cu };
	struct klee_wifi_state *h = &g_klee_wf;
	struct darwin_sta_bss bss;
	bool found = false, auth_ok = false, assoc_ok = false, ready;
	uint8_t ch = 1u, band = 1u, ch_tok, own_mac[6];
	uint16_t aid = 1u, seq_auth, seq_assoc;
	int rc = 0;

	if (what == NULL || what->ssid_length > 32u) {
		return EINVAL;
	}
	/* WPA2-PSK RSN IE + 4-way handshake + EAPOL + CMD_SET_KEY are not yet wired. */
	if (what->security == DARWIN_STA_WPA2_PSK) {
		darwin_say("wifi: soc7_0: WPA2-PSK not supported (RSN IE + handshake + EAPOL + CMD_SET_KEY not wired)\n");
		return ENOTSUP;
	}

	lck_mtx_lock(&g_klee_wf_lock);
	ready = h->fw_ready && h->powered;
	memcpy(own_mac, h->mac_addr, 6u);
	lck_mtx_unlock(&g_klee_wf_lock);
	if (!ready) {
		return EIO;
	}
	if (!klee_mac_is_valid_unicast(own_mac)) {
		darwin_say("wifi: soc7_0: refusing join with unset/invalid own MAC address\n");
		return EINVAL;
	}

	lck_mtx_lock(&g_klee_wf_lock);
	for (unsigned i = 0; i < g_klee_wf_bss_cnt; i++) {
		if (g_klee_wf_bss[i].ssid_length == what->ssid_length &&
		    memcmp(g_klee_wf_bss[i].ssid, what->ssid, what->ssid_length) == 0 &&
		    (!found || g_klee_wf_bss[i].rssi > bss.rssi)) {
			bss = g_klee_wf_bss[i];
			found = true;
		}
	}
	if (found) {
		h->joining = true;
		h->joined_bss = bss;
		seq_auth = h->mgmt_seq++;
		seq_assoc = h->mgmt_seq++;
	}
	lck_mtx_unlock(&g_klee_wf_lock);
	if (!found) {
		return ENOENT;
	}

	klee_wf_freq_to_ch_band(bss.frequency, &ch, &band);
	if (!klee_wf_cmd_set_bss_info(h, &bss, 1u, 0u, 1u, ch, band)) {
		rc = EIO;
		goto out;
	}

	ch_tok = ++h->ch_token;
	{
		uint8_t ch_cmd[24];
		memset(ch_cmd, 0, sizeof(ch_cmd));
		ch_cmd[1] = ch_tok; ch_cmd[3] = ch; ch_cmd[5] = band; ch_cmd[10] = 0xFFu;
		klee_wf_put_le32(ch_cmd + 12u, 4000u);
		if (!klee_wf_send_wifi_cmd(h, 0x1Cu, true, ch_cmd, (uint32_t)sizeof(ch_cmd))) {
			rc = EIO;
			goto out;
		}
	}
	if (!klee_wf_cmd_update_sta_record(h, bss.bssid, 0u, 0u, band)) {
		rc = EIO;
		goto out;
	}

	/* Open Authentication over MCU_Q1 */
	{
		uint8_t auth[30];
		memset(auth, 0, sizeof(auth));
		auth[0] = 0xB0u;
		memcpy(auth + 4u, bss.bssid, 6u);
		memcpy(auth + 10u, own_mac, 6u);
		memcpy(auth + 16u, bss.bssid, 6u);
		klee_wf_put_le16(auth + 22u, (uint16_t)((seq_auth & 0x0FFFu) << 4));
		klee_wf_put_le16(auth + 26u, 1u);
		if (!klee_wf_send_mgmt_frame(h, auth, sizeof(auth), KLEE_WF_AP_WLAN_IDX, band, 1u)) {
			rc = EIO;
			goto out;
		}
	}
	for (unsigned t = 0; t < 500u && !auth_ok; t += 5u) {
		int len;
		while ((len = klee_wf_rx_pop_ring(h, 2u, pkt, sizeof(pkt))) > 0) {
			uint32_t ofs = (len >= 24) ? klee_wf_rxd_payload_ofs(pkt, (uint32_t)len, NULL) : (uint32_t)len;
			if (ofs + 30u <= (uint32_t)len && pkt[ofs] == 0xB0u &&
			    memcmp(pkt + ofs + 10u, bss.bssid, 6u) == 0 &&
			    memcmp(pkt + ofs + 16u, bss.bssid, 6u) == 0 &&
			    klee_wf_get_le16(pkt + ofs + 26u) == 2u &&
			    klee_wf_get_le16(pkt + ofs + 28u) == 0u) {
				auth_ok = true;
				break;
			}
		}
		if (!auth_ok) {
			delay_for_interval(5, NSEC_PER_MSEC);
		}
	}
	if (!auth_ok) {
		rc = ETIMEDOUT;
		goto out;
	}

	/* Association Request over MCU_Q1 (includes SSID IE tag 0 + Supported Rates IE tag 1) */
	{
		uint8_t assoc[128];
		uint32_t pos = 28u;
		const uint8_t *rates = (band == 2u) ? rates_5g : rates_2g;
		memset(assoc, 0, sizeof(assoc));
		assoc[0] = 0x00u;
		memcpy(assoc + 4u, bss.bssid, 6u);
		memcpy(assoc + 10u, own_mac, 6u);
		memcpy(assoc + 16u, bss.bssid, 6u);
		klee_wf_put_le16(assoc + 22u, (uint16_t)((seq_assoc & 0x0FFFu) << 4));
		klee_wf_put_le16(assoc + 24u, (uint16_t)(0x0001u | (bss.capability & 0x0420u)));
		klee_wf_put_le16(assoc + 26u, 10u);
		assoc[pos++] = 0u; assoc[pos++] = bss.ssid_length;
		if (bss.ssid_length > 0u) {
			memcpy(assoc + pos, bss.ssid, bss.ssid_length);
			pos += bss.ssid_length;
		}
		memcpy(assoc + pos, rates, sizeof(rates_2g));
		pos += (uint32_t)sizeof(rates_2g);
		if (!klee_wf_send_mgmt_frame(h, assoc, pos, KLEE_WF_AP_WLAN_IDX, band, 2u)) {
			rc = EIO;
			goto out;
		}
	}
	for (unsigned t = 0; t < 500u && !assoc_ok; t += 5u) {
		int len;
		while ((len = klee_wf_rx_pop_ring(h, 2u, pkt, sizeof(pkt))) > 0) {
			uint32_t ofs = (len >= 24) ? klee_wf_rxd_payload_ofs(pkt, (uint32_t)len, NULL) : (uint32_t)len;
			if (ofs + 30u <= (uint32_t)len && pkt[ofs] == 0x10u &&
			    memcmp(pkt + ofs + 10u, bss.bssid, 6u) == 0 &&
			    memcmp(pkt + ofs + 16u, bss.bssid, 6u) == 0 &&
			    klee_wf_get_le16(pkt + ofs + 26u) == 0u) {
				aid = klee_wf_get_le16(pkt + ofs + 28u) & 0x3FFFu;
				assoc_ok = true;
				break;
			}
		}
		if (!assoc_ok) {
			delay_for_interval(5, NSEC_PER_MSEC);
		}
	}
	if (!assoc_ok) {
		rc = ETIMEDOUT;
		goto out;
	}

	if (!klee_wf_cmd_update_sta_record(h, bss.bssid, 2u, aid, band) ||
	    !klee_wf_cmd_set_bss_info(h, &bss, 0u, 0u, 1u, ch, band)) {
		rc = EIO;
		goto out;
	}

	lck_mtx_lock(&g_klee_wf_lock);
	h->joining = false;
	h->joined = true;
	h->protected_link = false;
	h->joined_bss = bss;
	lck_mtx_unlock(&g_klee_wf_lock);
	darwin_net_link_state(true);
	return 0;

out:
	lck_mtx_lock(&g_klee_wf_lock);
	h->joining = false;
	lck_mtx_unlock(&g_klee_wf_lock);
	return rc;
}

static void
klee_wf_sta_state(struct darwin_sta_state *state)
{
	memset(state, 0, sizeof(*state));
	state->country[0] = (char)KLEE_WF_COUNTRY_0;
	state->country[1] = (char)KLEE_WF_COUNTRY_1;
	lck_mtx_lock(&g_klee_wf_lock);
	if (!g_klee_wf.fw_ready || !g_klee_wf.powered) {
		state->phase = DARWIN_STA_OFF;
	} else if (g_klee_wf.joined) {
		state->phase = DARWIN_STA_JOINED;
		state->bss = g_klee_wf.joined_bss;
	} else if (g_klee_wf.joining) {
		state->phase = DARWIN_STA_JOINING;
		state->bss = g_klee_wf.joined_bss;
	} else if (g_klee_wf.scanning) {
		state->phase = DARWIN_STA_SCANNING;
	} else {
		state->phase = DARWIN_STA_IDLE;
	}
	lck_mtx_unlock(&g_klee_wf_lock);
}

static unsigned
klee_wf_sta_channels(struct darwin_sta_channel *channels, unsigned most)
{
	static const uint16_t freqs[] = {
		2412, 2417, 2422, 2427, 2432, 2437, 2442, 2447, 2452, 2457, 2462, 2467, 2472,
		5180, 5200, 5220, 5240, 5745, 5765, 5785, 5805, 5825,
	};
	unsigned n = (unsigned)(sizeof(freqs) / sizeof(freqs[0]));
	if (n > most) {
		n = most;
	}
	for (unsigned i = 0; i < n; i++) {
		channels[i].frequency = freqs[i];
		channels[i].flags = 0u;
	}
	return n;
}

static struct darwin_net_link g_klee_wf_net_link = {
	.name     = "mt6899-soc7-wifi",
	.unit     = 0,
	.wireless = true,
	.up       = false,
	.transmit = klee_wf_net_transmit,
	.poll     = klee_wf_net_poll,
};

static struct darwin_sta_ops g_klee_wf_sta_ops = {
	.power    = klee_wf_sta_power,
	.scan     = klee_wf_sta_scan,
	.heard    = klee_wf_sta_heard,
	.join     = klee_wf_sta_join,
	.leave    = klee_wf_sta_leave,
	.state    = klee_wf_sta_state,
	.channels = klee_wf_sta_channels,
};

int
klee_wifi_soc7_init(const struct klee_wifi_hooks *hooks)
{
	uint32_t level = 0;
	struct klee_wifi_state *h = &g_klee_wf;
	uint32_t acc[3] = { 0u, 0x88000000u, 0u };
	uint32_t sync_val = 0;

	if (darwin_board()->soc == NULL || strcmp(darwin_board()->soc, "mt6899") != 0) {
		return 0;
	}
	if (!PE_parse_boot_argn(KLEE_WIFI_BOOT_ARG, &level, sizeof(level)) || level == 0u) {
		return 0;
	}
	if (!klee_connsys_is_ready()) {
		darwin_say("wifi: soc7_0: klee_wifi=%u blocked — CONNSYS not ready\n", level);
		return -ENODEV;
	}

	memset(h, 0, sizeof(*h));
	g_klee_wf_hooks = hooks;
	h->level = level;
	darwin_say("wifi: soc7_0: === BRING-UP (klee_wifi=%u) ===\n", level);

	h->wfdma      = ml_io_map((vm_offset_t)KLEE_WF_WFDMA_HOST_DMA0_PHYS, KLEE_WF_WFDMA_HOST_DMA0_SIZE);
	h->dmashdl    = ml_io_map((vm_offset_t)KLEE_WF_HIF_DMASHDL_PHYS,     KLEE_WF_HIF_DMASHDL_SIZE);
	h->wf_bus     = ml_io_map((vm_offset_t)KLEE_WF_MCU_BUS_CR_PHYS,      KLEE_WF_MCU_BUS_CR_SIZE);
	h->wf_top_cfg = ml_io_map((vm_offset_t)KLEE_WF_TOP_CFG_PHYS,         KLEE_WF_TOP_CFG_SIZE);
	h->wf_slpprot = ml_io_map((vm_offset_t)KLEE_WF_TOP_SLPPROT_ON_PHYS,  KLEE_WF_TOP_SLPPROT_ON_SIZE);
	h->wf_mcu_ls  = ml_io_map((vm_offset_t)KLEE_WF_MCU_CONFG_LS_PHYS,    KLEE_WF_MCU_CONFG_LS_SIZE);
	h->wf_remap   = ml_io_map((vm_offset_t)KLEE_WF_AP2WF_REMAP1_WIN_PHYS,KLEE_WF_AP2WF_REMAP1_WIN_SIZE);
	h->dbg_ctl    = ml_io_map((vm_offset_t)KLEE_WF_CONN_DBG_CTL_PHYS,    KLEE_WF_CONN_DBG_CTL_SIZE);
	h->host_csr   = ml_io_map((vm_offset_t)KLEE_CONN_HOST_CSR_TOP_PHYS,  0x1000u);
	h->rgu_on     = ml_io_map((vm_offset_t)KLEE_CONN_RGU_ON_PHYS,        0x1000u);
	h->cfg_on     = ml_io_map((vm_offset_t)KLEE_CONN_CFG_ON_PHYS,        0x1000u);
	h->conn_cfg   = ml_io_map((vm_offset_t)KLEE_CONN_CFG_PHYS,           0x1000u);
	h->clkgen     = ml_io_map((vm_offset_t)KLEE_CONN_CLKGEN_TOP_PHYS,    0x1000u);
	h->hif_dram   = ml_io_map((vm_offset_t)KLEE_WF_HIF_DRAM_PA,          KLEE_WF_HIF_DRAM_MAP_SIZE);

	if (!h->wfdma || !h->dmashdl || !h->wf_bus || !h->wf_top_cfg || !h->wf_slpprot ||
	    !h->wf_mcu_ls || !h->wf_remap || !h->dbg_ctl || !h->host_csr || !h->rgu_on ||
	    !h->cfg_on || !h->conn_cfg || !h->clkgen || !h->hif_dram) {
		darwin_say("wifi: soc7_0: MMIO/DMA map failed\n");
		return -1;
	}

	if (hooks != NULL && hooks->pmic_enable_wifi != NULL && hooks->pmic_enable_wifi() != 0) {
		darwin_say("wifi: soc7_0: PMIC Wi-Fi enable hook failed\n");
		return -1;
	}

	if (klee_wf_power_on_mcu(h) != 0) {
		return -1;
	}
	if (hooks != NULL && hooks->pccif_on != NULL) {
		(void)hooks->pccif_on();
	}
	klee_wf_wfdma_init(h);
	if (level < 2u) {
		return 0;
	}

	/* Level 2: INIT_CMD probe + FW download (explicitly reports unresolved FW extraction) */
	if (!klee_wf_send_init_cmd(h, 15u, 0x03u, acc, sizeof(acc))) {
		darwin_say("wifi: soc7_0: TX15 INIT_CMD did not advance\n");
		return -1;
	}
	if (hooks == NULL || hooks->fw == NULL || hooks->fw->ram_words == NULL ||
	    hooks->fw->rom_emi_offset == KLEE_WF_ROM_EMI_OFFSET_UNRESOLVED) {
		darwin_say("wifi: soc7_0: [UNRESOLVED] WIFI_RAM_CODE_soc7_0 bundle missing "
		    "(extract from connsys_wifi_a MKIMG 0x58881688)\n");
		return -ENOTSUP;
	}
	if (hooks->enable_fwdl == NULL) {
		darwin_say("wifi: soc7_0: [UNRESOLVED] enable_fwdl hook missing; refusing unverified PDA_CONFG (0x02A0) write\n");
		return -ENOTSUP;
	}
	if (hooks->enable_fwdl() != 0) {
		darwin_say("wifi: soc7_0: enable_fwdl hook failed\n");
		return -EIO;
	}
	if (hooks->fw->phy_tlv_words != NULL && hooks->fw->phy_tlv_bytes > 0u) {
		if (!klee_wf_send_init_cmd(h, 15u, 0x08u,
		    hooks->fw->phy_tlv_words, hooks->fw->phy_tlv_bytes)) {
			darwin_say("wifi: soc7_0: INIT_CMD 0x08 (PHY TLV) failed\n");
			return -EIO;
		}
	}
	/* Scatter-ROM / TX16-RAM downloader is not yet wired; never skip straight to WIFI_START (0x41). */
	if (!h->fw_downloaded) {
		darwin_say("wifi: soc7_0: [UNRESOLVED] FW scatter-ROM/TX16-RAM downloader not wired; refusing WIFI_START (0x41)\n");
		return -ENOTSUP;
	}
	{
		uint32_t start_body[2] = { 0u, 0u };
		if (!klee_wf_send_init_cmd(h, 15u, 0x41u, start_body, sizeof(start_body))) {
			darwin_say("wifi: soc7_0: INIT_CMD 0x41 (WIFI_START) failed\n");
			return -EIO;
		}
	}
	if (!klee_wf_poll_bit(h->host_csr, KLEE_HOST_CSR_CONN_ON_MISC, 0x3u, 0x3u, 3000, 1000, &sync_val)) {
		darwin_say("wifi: soc7_0: WIFI_START sw_sync0 timeout (0x%08x)\n", sync_val);
		return -1;
	}
	h->fw_ready = true;
	h->powered = true;
	if (level < 3u) {
		return 0;
	}

	/* Level 3: BASIC_CONFIG + Country "CN" + BSS_ACTIVATE + attach en0 / sta */
	if (hooks->has_mac_override && klee_mac_is_valid_unicast(hooks->mac_override)) {
		memcpy(h->mac_addr, hooks->mac_override, 6u);
	}
	if (!klee_mac_is_valid_unicast(h->mac_addr)) {
		darwin_say("wifi: soc7_0: refusing level 3 attach with unset/invalid own MAC address\n");
		return -EINVAL;
	}
	{
		uint8_t basic_cfg[12];
		memset(basic_cfg, 0, sizeof(basic_cfg));
		(void)klee_wf_send_wifi_cmd(h, 0x02u, true, basic_cfg, sizeof(basic_cfg));
	}
	(void)klee_wf_cmd_set_domain_cn(h, false);
	(void)klee_wf_cmd_bss_activate(h, true);

	memcpy(g_klee_wf_net_link.address, h->mac_addr, 6u);
	memcpy(g_klee_wf_sta_ops.address, h->mac_addr, 6u);
	(void)darwin_net_attach(&g_klee_wf_net_link);
	darwin_sta_attach(&g_klee_wf_sta_ops);
	darwin_say("wifi: soc7_0: attached darwin_net_link + darwin_sta_ops (polling RX, SPI 437/430 unused)\n");
	return 0;
}

const struct klee_wifi_state *
klee_wifi_soc7_get_state(void)
{
	return &g_klee_wf;
}

void
klee_wifi_soc7_deinit(void)
{
	struct klee_wifi_state *h = &g_klee_wf;

	if (!h->wfsys_on) {
		return;
	}
	if (h->joined) {
		(void)klee_wf_sta_leave();
	}
	if (g_klee_wf_hooks != NULL && g_klee_wf_hooks->pccif_off != NULL) {
		(void)g_klee_wf_hooks->pccif_off();
	}
	(void)klee_wf_power_off_mcu(h);
	h->wfdma_ready = false;
	h->fw_ready = false;
	h->powered = false;
}

void
darwin_mt6899_wifi_quiesce(void)
{
	if (!g_klee_wf.wfsys_on) {
		return;
	}
	klee_wifi_soc7_deinit();
}

#endif /* MT6899_WIFI_SOC7_IMPLEMENTATION */

#ifdef __cplusplus
}
#endif

#endif /* _DARWIN_MT6899_WIFI_SOC7_H */
