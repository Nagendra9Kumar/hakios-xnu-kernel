/*
 * MediaTek MT6899 (POCO X8 Pro / klee) p10_36_02_0a DSI backlight probe & DCS 0x51 helper.
 *
 * Verified against official klee MiCode sources:
 *   - refs-micode/MTK_kernel_device_modules/drivers/gpu/drm/panel/panel-p10-36-02-0a-dsc-vdo.c
 *   - refs-micode/MTK_kernel_device_modules/drivers/gpu/drm/panel/include/panel-p10-36-02-0a-dsc-vdo.h
 *   - refs-micode/MTK_kernel_device_modules/drivers/gpu/drm/panel/include/panel_p10_36_02_0a_alpha_data.h
 *     (note: alpha_data.h holds only giroff/giron_alpha_set[2048] LUTs, not the DCS 0x51 cmd)
 *   - refs-micode/MTK_kernel_device_modules/drivers/leds/leds-mtk-disp.c
 *   - refs-micode/MTK_kernel_device_modules/drivers/gpu/drm/mediatek/mediatek_v2/mtk_dsi.c
 *     (mt6899_dsi_driver_data lines 15713-15741)
 *   - refs-xaga/klee-hw-facts.md
 *   - hakios-klee/docs/device-proc-iomem-full.txt
 *
 * Boot-arg gating (OFF by default — zero MMIO reads/writes unless explicitly enabled):
 *   klee_bl=0         disabled (default)
 *   klee_bl=1         strictly READ-ONLY probe of dsi0@1420a000 registers (safe first test)
 *   klee_bl=2         enable DCS 0x51 backlight write (requires prior klee_bl=1 verification!)
 *   klee_bl_level=N   target perceptual level 0..1000 when klee_bl=2 (default: lk_backlight ~270)
 *
 * Panel facts (p10_36_02_0a, 1268x2756 DSC video-mode OLED):
 *   - Backlight device: /sys/class/leds/lcd-backlight (mtk-leds/backlight, led-mode=4)
 *   - Command: MIPI DCS Set Display Brightness (0x51), 2-byte MSB-first DBV payload:
 *       { 0x51, (raw >> 8) & 0xff, raw & 0xff }   (verified in lcm_setbacklight_cmdq())
 *   - Range: 0..16383 (0x3fff, 14-bit); FACTORY_MAX_BRIGHTNESS=8191 (0x1fff)
 *   - lk_backlight=0x4cd (1229); doze_hbm=808, doze_lbm=56
 *
 * LIVE-HARDWARE CHECKS REQUIRED BEFORE ENABLING klee_bl=2:
 *   1. Confirm dispsys-config (0x14200000) / disp1-mutex0 (0x14201000) clock & bus state:
 *      Android normally dispatches DCS updates via GCE/CMDQ synchronized to EVENT_VDO_CABC_EOF.
 *   2. Confirm DSI_MODE_CTRL (0x014) bits [1:0] via klee_bl=1: p10_36_02_0a is a video-mode
 *      (dsc-vdo) panel; direct CMDQ0 (0xd00) writes are unsafe while video mode is active —
 *      video mode must use the VM_CMD path (0x200 / 0x208 + DSI_START.VM_CMD_START).
 *   3. Verify LP vs HS behavior: mtk_dsi_vm_cmdq() sets VM_CMD_EN | TS_VFP_EN (and VM_LONG_PACKET
 *      for tx_len > 2), transmitting in VFP blanking. Verify on live hardware that the panel
 *      latches 0x51 cleanly in VFP without flicker or underrun, and verify HSTX_CKLP_EN in
 *      DSI_TXRX_CTRL (0x018).
 *   4. Verify DSI_CON_CTRL (0x010) bit 4 (DSI_DUAL_EN): if dual-DSI is active, both pipes
 *      must be updated together.
 *   5. Verify panel power rails (disp_vci 3.0 V / disp_vddi 1.8 V) are active and doze_enable=0.
 *
 * VERIFIED PHASE 4 LIVE PANEL (read-only DT & sysfs on klee):
 *   - Active panel: panel-p10-42-02-0b-dsc-vdo (vdo mode, DSC, 14-bit 1..16383 via lcd-backlight)
 *   - DT slots: panel1@0 = p10_36_02_0a, panel2@1 = p10_42_02_0b
 *
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Portions derived from GPL-2.0-only MediaTek kernel device module sources:
 *   Copyright (C) MediaTek Inc. (mtk_dsi.c, panel-p10-36-02-0a-dsc-vdo.c)
 */
#ifndef _DARWIN_MT6899_BACKLIGHT_H
#define _DARWIN_MT6899_BACKLIGHT_H

#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "backlight_core.h"
#include "board.h"
#include "kernel.h"
#include "log.h"
#include "mt6899_wireless_addrs.h"
#include "time.h"

/* --------------------------------------------------------------------------
 * p10_36_02_0a panel backlight parameters
 * -------------------------------------------------------------------------- */
#define KLEE_BL_DCS_CMD                 DCS_SET_DISPLAY_BRIGHTNESS  /* 0x51 */
#define KLEE_BL_RAW_MIN                 1u      /* non-zero floor; 0 = OLED off */
#define KLEE_BL_RAW_MAX                 KLEE_BACKLIGHT_MAX          /* 16383 (0x3fff) */
#define KLEE_BL_FACTORY_MAX             8191u                       /* 0x1fff */
#define KLEE_BL_LK_DEFAULT              0x04cdu                     /* 1229 */
#define KLEE_BL_LED_MODE                4u

/* --------------------------------------------------------------------------
 * MT6899 DSI0 registers (mt6899_dsi_driver_data in mtk_dsi.c)
 * reg_20_ofs = 0, reg_30_ofs = 0, reg_40_ofs = 0
 * -------------------------------------------------------------------------- */
#define KLEE_DSI0_BASE_PHYS             KLEE_DSI0_PHYS  /* 0x1420a000ULL */
#define KLEE_DSI0_SIZE                  0x1000u         /* 0x1420a000..0x1420afff */

#define KLEE_DSI_START                  0x000u
#define   KLEE_DSI_START_EN             (1u << 0)   /* START_FLD_REG_START (mtk_dsi.c:102) */
#define   KLEE_DSI_START_VM_CMD         (1u << 16)

#define KLEE_DSI_INTEN                  0x008u

#define KLEE_DSI_INTSTA                 0x00cu
#define   KLEE_DSI_INT_LPRX_RD_RDY      (1u << 0)
#define   KLEE_DSI_INT_CMD_DONE         (1u << 1)
#define   KLEE_DSI_INT_TE_RDY           (1u << 2)
#define   KLEE_DSI_INT_VM_DONE          (1u << 3)
#define   KLEE_DSI_INT_FRAME_DONE       (1u << 4)
#define   KLEE_DSI_INT_VM_CMD_DONE      (1u << 5)
#define   KLEE_DSI_INT_BUSY             (1u << 31)

#define KLEE_DSI_CON_CTRL               0x010u
#define   KLEE_DSI_CON_RESET            (1u << 0)
#define   KLEE_DSI_CON_EN               (1u << 1)
#define   KLEE_DSI_CON_PHY_RESET        (1u << 2)
#define   KLEE_DSI_CON_DUAL_EN          (1u << 4)
#define   KLEE_DSI_CON_CM_WAIT_LINE     (1u << 24)  /* DSI_CM_MODE_WAIT_DATA_EVERY_LINE_EN (mtk_dsi.c:139) */

#define KLEE_DSI_MODE_CTRL              0x014u
#define   KLEE_DSI_MODE_MASK            0x3u
#define   KLEE_DSI_MODE_CMD             0u
#define   KLEE_DSI_MODE_SYNC_PULSE_VDO  1u
#define   KLEE_DSI_MODE_SYNC_EVENT_VDO  2u
#define   KLEE_DSI_MODE_BURST_VDO       3u

#define KLEE_DSI_TXRX_CTRL              0x018u
#define   KLEE_DSI_TXRX_HSTX_CKLP_EN    (1u << 16)

#define KLEE_DSI_PSCTRL                 0x01cu
#define KLEE_DSI_SIZE_CON               0x038u

#define KLEE_DSI_CMDQ_CON               0x060u
#define   KLEE_DSI_CMDQ_SIZE_MASK       0xffu
#define   KLEE_DSI_CMDQ_SIZE_SEL        (1u << 15)

#define KLEE_DSI_VM_CMD_CON             0x200u  /* reg_vm_cmd_con_ofs */
#define   KLEE_DSI_VM_CMD_EN            (1u << 0)
#define   KLEE_DSI_VM_LONG_PACKET       (1u << 1)
#define   KLEE_DSI_VM_TS_VFP_EN         (1u << 5)
#define KLEE_DSI_VM_CMD_DATA0           0x208u  /* reg_vm_cmd_data0_ofs */
#define KLEE_DSI_VM_CMD_DATA10          0x218u
#define KLEE_DSI_VM_CMD_DATA20          0x228u
#define KLEE_DSI_VM_CMD_DATA30          0x238u

#define KLEE_DSI_SHADOW_DEBUG           0xc00u
#define KLEE_DSI_CMDQ0                  0xd00u  /* reg_cmdq0_ofs */
#define KLEE_DSI_CMDQ1                  0xd04u  /* reg_cmdq1_ofs */

/* CMDQ0 packet header fields (mtk_dsi.c mtk_dsi_cmdq()) */
#define KLEE_DSI_CFG_SHORT              0x00u
#define KLEE_DSI_CFG_LONG               0x02u
#define KLEE_DSI_DT_DCS_SHORT_0         0x05u
#define KLEE_DSI_DT_DCS_SHORT_1         0x15u
#define KLEE_DSI_DT_DCS_LONG            0x39u

/* Official mtk_dsi.c timings:
 *   mtk_dsi_host_send_vm_cmd() / mtk_dsi_poll_for_idle(): 100 * 1000 looks, udelay(1) apart -> 100 ms
 *   mtk_dsi_wait_idle(dsi, flag, 2000, NULL): 2000 us idle wait before a command-mode send
 *   panel reset delays: 10 ms (usleep_range(10*1000, ...)), 1 ms (udelay(1000)) */
#define KLEE_DSI_POLL_TIMEOUT_US        100000u /* 100 * 1000 * 1 us */
#define KLEE_DSI_IDLE_TIMEOUT_US        2000u   /* mtk_dsi_wait_idle(..., 2000, NULL) */

static vm_offset_t g_klee_bl_dsi;
static bool g_klee_bl_modified;
static bool g_klee_bl_was_cmd_mode;
static uint32_t g_klee_bl_pre_vm_con;
static uint32_t g_klee_bl_post_vm_con;
static uint32_t g_klee_bl_pre_intsta;
static uint32_t g_klee_bl_post_intsta;
static bool g_klee_bl_vm_con_restored;

static inline uint32_t
klee_dsi_rd32(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static inline void
klee_dsi_wr32(vm_offset_t base, uint32_t off, uint32_t val)
{
	*(volatile uint32_t *)(base + off) = val;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static inline void
klee_dsi_mask32(vm_offset_t base, uint32_t off, uint32_t mask, uint32_t val)
{
	uint32_t cur = klee_dsi_rd32(base, off);
	klee_dsi_wr32(base, off, (cur & ~mask) | (val & mask));
}

/*
 * Perceptual slider level (0..1000) -> 14-bit p10_36_02_0a DBV (1..16383)
 * using bl_light_q16() from backlight_core.h.
 */
static inline uint32_t
klee_bl_level_to_raw(uint32_t level)
{
	uint32_t q16 = bl_light_q16(level);
	uint32_t raw = KLEE_BL_RAW_MIN +
	    (uint32_t)(((uint64_t)(KLEE_BL_RAW_MAX - KLEE_BL_RAW_MIN) * q16 + 32767u) / 65535u);

	return raw > KLEE_BL_RAW_MAX ? KLEE_BL_RAW_MAX : raw;
}

/*
 * Pack a MIPI DCS short (len 1..2) or long (len 3..16) write into MTK DSI_CMDQ0 (0xd00+)
 * matching mtk_dsi_cmdq() in mtk_dsi.c. Does NOT start transmission.
 */
static inline int
klee_dsi_pack_cmdq(vm_offset_t dsi, uint8_t dt, const uint8_t *buf, uint32_t len)
{
	uint32_t hdr, cmdq_size, cmdq_off;

	if (dsi == 0 || buf == NULL || len == 0 || len > 16u) {
		return -1;
	}
	if (len > 2u) {
		cmdq_size = 1u + (len + 3u) / 4u;
		cmdq_off = 4u;
		hdr = (len << 16) | ((uint32_t)dt << 8) | KLEE_DSI_CFG_LONG;
	} else {
		cmdq_size = 1u;
		cmdq_off = 2u;
		hdr = ((uint32_t)dt << 8) | KLEE_DSI_CFG_SHORT;
		if (len >= 1u) {
			hdr |= (uint32_t)buf[0] << 16;
		}
		if (len >= 2u) {
			hdr |= (uint32_t)buf[1] << 24;
		}
	}

	klee_dsi_wr32(dsi, KLEE_DSI_CMDQ0, hdr);
	if (len > 2u) {
		for (uint32_t i = 0; i < len; i += 4u) {
			uint32_t w = 0;
			for (uint32_t j = 0; j < 4u && (i + j) < len; j++) {
				w |= (uint32_t)buf[i + j] << (j * 8u);
			}
			klee_dsi_wr32(dsi, KLEE_DSI_CMDQ0 + cmdq_off + i, w);
		}
	}
	klee_dsi_mask32(dsi, KLEE_DSI_CMDQ_CON, KLEE_DSI_CMDQ_SIZE_MASK | KLEE_DSI_CMDQ_SIZE_SEL,
	    cmdq_size | KLEE_DSI_CMDQ_SIZE_SEL);
	return 0;
}

static inline bool
klee_dsi_wait_int(vm_offset_t dsi, uint32_t bit, uint32_t timeout_us)
{
	/* mtk_dsi_host_send_vm_cmd() / mtk_dsi_poll_for_idle(): up to 100 * 1000 looks, udelay(1) apart */
	for (uint32_t looks = 0; looks < timeout_us; looks++) {
		uint32_t st = klee_dsi_rd32(dsi, KLEE_DSI_INTSTA);
		if (st == 0xffffffffu) {
			return false;
		}
		if (st & bit) {
			return true;
		}
		spin_us(1);
	}
	return false;
}

/* mtk_dsi_poll_for_idle(): wait until DSI_BUSY (INTSTA bit 31) is clear, 1 us apart */
static inline bool
klee_dsi_wait_idle(vm_offset_t dsi, uint32_t timeout_us)
{
	for (uint32_t looks = 0; looks < timeout_us; looks++) {
		uint32_t st = klee_dsi_rd32(dsi, KLEE_DSI_INTSTA);
		if (st == 0xffffffffu) {
			return false;
		}
		if (!(st & KLEE_DSI_INT_BUSY)) {
			return true;
		}
		spin_us(1);
	}
	return false;
}

/*
 * Send DCS 0x51 (2-byte MSB-first DBV) in CMD mode via DSI_CMDQ0 (0xd00).
 * Refuses to run if DSI is disabled, busy, dual-DSI, or in video mode.
 */
static inline int
klee_dsi_set_bl_cmd_mode(vm_offset_t dsi, uint32_t raw)
{
	uint8_t pkt[3];
	uint32_t con, mode;
	bool ok;

	if (dsi == 0) {
		return -1;
	}
	con = klee_dsi_rd32(dsi, KLEE_DSI_CON_CTRL);
	mode = klee_dsi_rd32(dsi, KLEE_DSI_MODE_CTRL) & KLEE_DSI_MODE_MASK;
	if (!(con & KLEE_DSI_CON_EN) || (con & KLEE_DSI_CON_DUAL_EN) ||
	    mode != KLEE_DSI_MODE_CMD) {
		return -2;
	}
	if (klee_dsi_rd32(dsi, KLEE_DSI_INTSTA) & KLEE_DSI_INT_BUSY) {
		if (!klee_dsi_wait_idle(dsi, KLEE_DSI_IDLE_TIMEOUT_US)) {
			return -3;
		}
	}

	/* 0 = panel dark (the display-off path of hw.backlight.power), up to the panel's 14-bit maximum */
	if (raw > KLEE_BL_RAW_MAX) {
		raw = KLEE_BL_RAW_MAX;
	}
	pkt[0] = KLEE_BL_DCS_CMD;
	pkt[1] = (uint8_t)((raw >> 8) & 0xffu);
	pkt[2] = (uint8_t)(raw & 0xffu);

	if (klee_dsi_pack_cmdq(dsi, KLEE_DSI_DT_DCS_LONG, pkt, sizeof(pkt)) != 0) {
		return -4;
	}
	/* INTSTA is write-0-to-clear (W0C): write ~bit directly, never RMW. */
	klee_dsi_wr32(dsi, KLEE_DSI_INTSTA, ~KLEE_DSI_INT_CMD_DONE);
	/* mtk_dsi_start(): 0 then 1, and mtk_dsi_host_send_cmd(): DSI_START back to 0 after the trigger */
	klee_dsi_wr32(dsi, KLEE_DSI_START, 0);
	klee_dsi_wr32(dsi, KLEE_DSI_START, KLEE_DSI_START_EN);
	klee_dsi_wr32(dsi, KLEE_DSI_START, 0);
	ok = klee_dsi_wait_int(dsi, KLEE_DSI_INT_CMD_DONE, KLEE_DSI_POLL_TIMEOUT_US) &&
	    klee_dsi_wait_idle(dsi, KLEE_DSI_IDLE_TIMEOUT_US);
	klee_dsi_wr32(dsi, KLEE_DSI_INTSTA, ~KLEE_DSI_INT_CMD_DONE);
	return ok ? 0 : -5;
}

/*
 * Check whether the DSI controller is active without relying solely on CON_CTRL.DSI_EN.
 * Verified in mtk_dsi.c:7848-7852 (mtk_dsi_analysis reports running state via DSI_START
 * bit 0 and DSI_INTSTA.DSI_BUSY bit 31) and confirmed live on klee (CON=0x1000000 with
 * MODE=3, INTSTA=0x800b0798 DSI_BUSY=1, SIZE=0xac401a7, VM_CON=0x25).
 */
static inline bool
klee_dsi_is_active(uint32_t con, uint32_t start, uint32_t intsta)
{
	return (con & KLEE_DSI_CON_EN) != 0u ||
	    (start & KLEE_DSI_START_EN) != 0u ||
	    (intsta & KLEE_DSI_INT_BUSY) != 0u;
}

/*
 * Send DCS 0x51 (2-byte MSB-first DBV) in VIDEO mode via VM_CMD (0x200 / 0x208),
 * matching mtk_dsi_vm_cmdq() + VM_CMD_START in mtk_dsi.c:8761-8817, 11195-11252.
 * Note: DSI_INTSTA.DSI_BUSY (bit 31) is normally 1 during active video scanout;
 * VM_CMD with TS_VFP_EN is designed to transmit in VFP blanking while video is running
 * (mtk_dsi.c:8879-8915, 11250-11252 never gate VM_CMD on !DSI_BUSY).
 * Refuses to run if DSI is inactive, dual-DSI, or in CMD mode.
 */
static inline int
klee_dsi_set_bl_vdo_mode(vm_offset_t dsi, uint32_t raw)
{
	uint32_t con, start, intsta, mode, data0, orig_vm_con, vm_con, vm_con_mask, vm_con_val;
	bool ok;

	if (dsi == 0) {
		return -1;
	}
	con = klee_dsi_rd32(dsi, KLEE_DSI_CON_CTRL);
	start = klee_dsi_rd32(dsi, KLEE_DSI_START);
	intsta = klee_dsi_rd32(dsi, KLEE_DSI_INTSTA);
	mode = klee_dsi_rd32(dsi, KLEE_DSI_MODE_CTRL) & KLEE_DSI_MODE_MASK;
	orig_vm_con = klee_dsi_rd32(dsi, KLEE_DSI_VM_CMD_CON);
	g_klee_bl_pre_vm_con = orig_vm_con;
	g_klee_bl_post_vm_con = orig_vm_con;
	g_klee_bl_pre_intsta = intsta;
	g_klee_bl_post_intsta = intsta;
	g_klee_bl_vm_con_restored = false;

	if (con == 0xffffffffu || start == 0xffffffffu || intsta == 0xffffffffu ||
	    orig_vm_con == 0xffffffffu || !klee_dsi_is_active(con, start, intsta) ||
	    (con & KLEE_DSI_CON_DUAL_EN) || mode == KLEE_DSI_MODE_CMD) {
		return -2;
	}

	/* 0 = panel dark (hw.backlight.power=0), up to the panel's 14-bit maximum */
	if (raw > KLEE_BL_RAW_MAX) {
		raw = KLEE_BL_RAW_MAX;
	}
	/* Little-endian word for 3-byte payload: {0x51, raw_hi, raw_lo, 0x00} */
	data0 = (uint32_t)KLEE_BL_DCS_CMD |
	    (((raw >> 8) & 0xffu) << 8) |
	    ((raw & 0xffu) << 16);
	/* Preserve unknown/reserved VM_CMD_CON bits (e.g. bit 2 seen in live VM_CON=0x25). */
	vm_con_mask = (0xffu << 16) | (0xffu << 8) |
	    KLEE_DSI_VM_LONG_PACKET | KLEE_DSI_VM_CMD_EN | KLEE_DSI_VM_TS_VFP_EN;
	vm_con_val = (3u << 16) | ((uint32_t)KLEE_DSI_DT_DCS_LONG << 8) |
	    KLEE_DSI_VM_LONG_PACKET | KLEE_DSI_VM_CMD_EN | KLEE_DSI_VM_TS_VFP_EN;
	vm_con = (orig_vm_con & ~vm_con_mask) | vm_con_val;

	klee_dsi_wr32(dsi, KLEE_DSI_VM_CMD_DATA0, data0);
	klee_dsi_wr32(dsi, KLEE_DSI_VM_CMD_CON, vm_con);
	/* INTSTA is write-0-to-clear (W0C): write ~bit directly, never RMW. */
	klee_dsi_wr32(dsi, KLEE_DSI_INTSTA, ~KLEE_DSI_INT_VM_CMD_DONE);
	klee_dsi_mask32(dsi, KLEE_DSI_START, KLEE_DSI_START_VM_CMD, 0);
	klee_dsi_mask32(dsi, KLEE_DSI_START, KLEE_DSI_START_VM_CMD, KLEE_DSI_START_VM_CMD);
	ok = klee_dsi_wait_int(dsi, KLEE_DSI_INT_VM_CMD_DONE, KLEE_DSI_POLL_TIMEOUT_US);
	g_klee_bl_post_intsta = klee_dsi_rd32(dsi, KLEE_DSI_INTSTA);
	klee_dsi_mask32(dsi, KLEE_DSI_START, KLEE_DSI_START_VM_CMD, 0);
	klee_dsi_wr32(dsi, KLEE_DSI_INTSTA, ~KLEE_DSI_INT_VM_CMD_DONE);
	if (!ok) {
		klee_dsi_wr32(dsi, KLEE_DSI_VM_CMD_CON, orig_vm_con);
		g_klee_bl_vm_con_restored = true;
		g_klee_bl_post_vm_con = klee_dsi_rd32(dsi, KLEE_DSI_VM_CMD_CON);
		return -5;
	}
	g_klee_bl_post_vm_con = klee_dsi_rd32(dsi, KLEE_DSI_VM_CMD_CON);
	return 0;
}

/* One brightness command, whichever mode the controller is in: 0 sent, negative on refusal/timeout.
 * Used by the hw.backlight driver (bsd/dev/board/backlight.c, backend "mtk"). */
static inline int
klee_dsi_bl_send(vm_offset_t dsi, bool cmd_mode, uint32_t raw)
{
	return cmd_mode ? klee_dsi_set_bl_cmd_mode(dsi, raw) : klee_dsi_set_bl_vdo_mode(dsi, raw);
}

/*
 * Boot-arg entry point:
 *   klee_bl=0   disabled (default)
 *   klee_bl=1   read-only dsi0@1420a000 register dump
 *   klee_bl=2   write DCS 0x51 brightness using klee_bl_level=0..1000 (default: lk_backlight=0x4cd)
 */
static inline void
darwin_mt6899_backlight_probe(void)
{
	uint32_t mode = 0, start, con, dsi_mode, intsta, raw;
	bool active;
	vm_offset_t dsi;

	if (darwin_board()->soc == NULL || strcmp(darwin_board()->soc, "mt6899") != 0) {
		return;
	}
	if (!PE_parse_boot_argn("klee_bl", &mode, sizeof(mode)) || mode == 0) {
		return;
	}

	dsi = ml_io_map((vm_offset_t)KLEE_DSI0_BASE_PHYS, (vm_size_t)KLEE_DSI0_SIZE);
	if (dsi == 0) {
		darwin_say("klee-bl: failed to map dsi0@%#llx\n", KLEE_DSI0_BASE_PHYS);
		return;
	}

	con = klee_dsi_rd32(dsi, KLEE_DSI_CON_CTRL);
	if (con == 0xffffffffu) {
		darwin_say("klee-bl: dsi0@%#llx CON=0xffffffff (clock-gated or bus fault); aborting\n",
		    KLEE_DSI0_BASE_PHYS);
		return;
	}
	start = klee_dsi_rd32(dsi, KLEE_DSI_START);
	dsi_mode = klee_dsi_rd32(dsi, KLEE_DSI_MODE_CTRL);
	intsta = klee_dsi_rd32(dsi, KLEE_DSI_INTSTA);
	active = klee_dsi_is_active(con, start, intsta);
	darwin_say("klee-bl: dsi0@%#llx START=%#x CON=%#x(%s%s%s%s) MODE=%#x(%u) INTSTA=%#x "
	    "TXRX=%#x PS=%#x SIZE=%#x CMDQ_CON=%#x VM_CON=%#x\n",
	    KLEE_DSI0_BASE_PHYS, start, con,
	    active ? "ACTIVE" : "OFF",
	    (con & KLEE_DSI_CON_EN) ? ",CON_EN" : "",
	    (intsta & KLEE_DSI_INT_BUSY) ? ",BUSY" : "",
	    (con & KLEE_DSI_CON_CM_WAIT_LINE) ? ",WAIT_LINE" : "",
	    dsi_mode, dsi_mode & KLEE_DSI_MODE_MASK, intsta,
	    klee_dsi_rd32(dsi, KLEE_DSI_TXRX_CTRL),
	    klee_dsi_rd32(dsi, KLEE_DSI_PSCTRL),
	    klee_dsi_rd32(dsi, KLEE_DSI_SIZE_CON),
	    klee_dsi_rd32(dsi, KLEE_DSI_CMDQ_CON),
	    klee_dsi_rd32(dsi, KLEE_DSI_VM_CMD_CON));
	if (con & KLEE_DSI_CON_DUAL_EN) {
		darwin_say("klee-bl: warning: DSI_DUAL_EN set\n");
	}

	if (mode < 2u) {
		darwin_say("klee-bl: read-only probe complete (klee_bl=1); zero writes issued\n");
		return;
	}

	g_klee_bl_dsi = dsi;
	g_klee_bl_was_cmd_mode = ((dsi_mode & KLEE_DSI_MODE_MASK) == KLEE_DSI_MODE_CMD);

	{
		uint32_t level = 0;

		if (PE_parse_boot_argn("klee_bl_level", &level, sizeof(level))) {
			raw = klee_bl_level_to_raw(level);
		} else {
			raw = KLEE_BL_LK_DEFAULT;
		}
	}

	{
		int rc = g_klee_bl_was_cmd_mode ?
		    klee_dsi_set_bl_cmd_mode(dsi, raw) :
		    klee_dsi_set_bl_vdo_mode(dsi, raw);
		if (rc == 0) {
			g_klee_bl_modified = true;
		}
		if (g_klee_bl_was_cmd_mode) {
			darwin_say("klee-bl: DCS 0x51 cmd raw=%u (%#x) rc=%d\n", raw, raw, rc);
		} else {
			darwin_say("klee-bl: DCS 0x51 vdo raw=%u (%#x) rc=%d "
			    "VM_CON=%#x->%#x%s INTSTA=%#x->%#x\n",
			    raw, raw, rc,
			    g_klee_bl_pre_vm_con, g_klee_bl_post_vm_con,
			    g_klee_bl_vm_con_restored ? "(restored)" : "",
			    g_klee_bl_pre_intsta, g_klee_bl_post_intsta);
		}
	}
}

/* Restore lk_backlight (0x4cd) on quiesce only if this driver modified the backlight. */
static inline void __attribute__((unused))
darwin_mt6899_backlight_quiesce(void)
{
	if (!g_klee_bl_modified || g_klee_bl_dsi == 0) {
		return;
	}
	(void)(g_klee_bl_was_cmd_mode ?
	    klee_dsi_set_bl_cmd_mode(g_klee_bl_dsi, KLEE_BL_LK_DEFAULT) :
	    klee_dsi_set_bl_vdo_mode(g_klee_bl_dsi, KLEE_BL_LK_DEFAULT));
	g_klee_bl_modified = false;
}

#endif /* _DARWIN_MT6899_BACKLIGHT_H */
