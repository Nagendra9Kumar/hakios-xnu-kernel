/*
 * Read-only MediaTek MT6899 (klee) CONNSYS / Wi-Fi / BT probe.
 *
 * Boot-args (OFF by default — zero MMIO reads/writes unless explicitly passed):
 *   connsys_probe=1   read SCPSYS (0x1c001000), INFRACFG_AO (0x10001000), and
 *                     factory WIFI-EMI (0x87e00000) / wifi-dma (0x88b00000) headers.
 *   connsys_probe=2   also read CONN_CFG (0x18011000), SW_CR_ADIE_ID (0x18053800),
 *                     CONN_HOST_CSR_TOP (0x18060000), and BGF_INFO (0x18812000).
 *                     Only pass level 2 once level 1 confirms CONN domain is powered.
 *
 * Strictly READ-ONLY: zero register writes, zero nvdata writes, zero firmware mutation.
 *
 * Register offsets and bit definitions derived from MediaTek conninfra sources in
 * bsp-klee-w-oss (mt6899_pos_gen.h / mt6899_consys_reg.h).
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef _DARWIN_MT6899_CONNSYS_PROBE_H
#define _DARWIN_MT6899_CONNSYS_PROBE_H

#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "board.h"
#include "kernel.h"
#include "log.h"
#include "mt6899_wireless_addrs.h"

/* MT6899 INFRACFG_AO (0x10001000) sleep-protect registers (mt6899_pos_gen.h:119-128) */
#define KLEE_PROBE_INFRA_PROT_STA_0             0x0C40u
#define KLEE_PROBE_INFRA_PROT_RDY_0             0x0C4Cu
#define KLEE_PROBE_INFRA_MCU_CONNSYS_PROT_STA_0 0x0C90u
#define KLEE_PROBE_INFRA_MCU_CONNSYS_PROT_RDY_0 0x0C9Cu
#define KLEE_PROBE_INFRA_AP2CONN_AHB_TX         (1u << 25)
#define KLEE_PROBE_INFRA_CONN2AP_AXI_RX         (1u << 26)
#define KLEE_PROBE_INFRA_AP2CONN_AHB_RX         (1u << 0)
#define KLEE_PROBE_INFRA_CONN2AP_AXI_TX         (1u << 1)

static inline uint32_t
klee_conn_rd(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static __attribute__((unused)) void
darwin_mt6899_connsys_probe(void)
{
	uint32_t level = 0;
	uint32_t conn_pwr_con = 0;
	bool conn_powered = false;
	bool bus_prot_clear = false;
	vm_offset_t spm, infra, emi, dma;

	if (darwin_board()->soc == NULL || strcmp(darwin_board()->soc, "mt6899") != 0) {
		return;
	}
	if (!PE_parse_boot_argn("connsys_probe", &level, sizeof(level)) || level == 0) {
		return;
	}

	darwin_say("\nconnsys: mt6899: === READ-ONLY PROBE (level=%u) ===\n", level);
	spm   = ml_io_map((vm_offset_t)KLEE_SCPSYS_PHYS,      (vm_size_t)KLEE_SCPSYS_SIZE);
	infra = ml_io_map((vm_offset_t)KLEE_INFRACFG_AO_PHYS, (vm_size_t)KLEE_INFRACFG_AO_SIZE);
	emi   = ml_io_map((vm_offset_t)KLEE_CONSYS_EMI_PA,    0x1000u);
	dma   = ml_io_map((vm_offset_t)KLEE_WIFI_DMA_PA,      0x1000u);

	if (spm != 0) {
		conn_pwr_con = klee_conn_rd(spm, 0x0e04);
		conn_powered = ((conn_pwr_con >> 30) == 3u);
		darwin_say("connsys: mt6899: SPM[0x0e00..0x0e0c] = %#x %#x %#x %#x (conn=%s)\n",
		    klee_conn_rd(spm, 0x0e00), conn_pwr_con,
		    klee_conn_rd(spm, 0x0e08), klee_conn_rd(spm, 0x0e0c),
		    conn_powered ? "ON" : "OFF");
		darwin_say("connsys: mt6899: SPM[0x0ef0..0x0efc] = %#x %#x %#x %#x\n",
		    klee_conn_rd(spm, 0x0ef0), klee_conn_rd(spm, 0x0ef4),
		    klee_conn_rd(spm, 0x0ef8), klee_conn_rd(spm, 0x0efc));
	} else {
		darwin_say("connsys: mt6899: failed to map SCPSYS\n");
	}

	if (infra != 0) {
		uint32_t ifr_sta0 = klee_conn_rd(infra, KLEE_PROBE_INFRA_PROT_STA_0);
		uint32_t ifr_rdy0 = klee_conn_rd(infra, KLEE_PROBE_INFRA_PROT_RDY_0);
		uint32_t mcu_sta0 = klee_conn_rd(infra, KLEE_PROBE_INFRA_MCU_CONNSYS_PROT_STA_0);
		uint32_t mcu_rdy0 = klee_conn_rd(infra, KLEE_PROBE_INFRA_MCU_CONNSYS_PROT_RDY_0);
		bus_prot_clear =
		    ((mcu_rdy0 & KLEE_PROBE_INFRA_AP2CONN_AHB_RX) == 0u) &&
		    ((ifr_rdy0 & KLEE_PROBE_INFRA_AP2CONN_AHB_TX) == 0u) &&
		    ((ifr_sta0 & KLEE_PROBE_INFRA_CONN2AP_AXI_RX) == 0u) &&
		    ((mcu_sta0 & KLEE_PROBE_INFRA_CONN2AP_AXI_TX) == 0u);
		darwin_say("connsys: mt6899: INFRA[0x0c40/0x0c4c/0x0c90/0x0c9c] = %#x %#x %#x %#x (prot=%s)\n",
		    ifr_sta0, ifr_rdy0, mcu_sta0, mcu_rdy0,
		    bus_prot_clear ? "CLEAR" : "PROTECTED");
	} else {
		darwin_say("connsys: mt6899: failed to map INFRACFG_AO\n");
	}

	if (emi != 0) {
		darwin_say("connsys: mt6899: EMI@0x87e00000 = %#x %#x %#x %#x\n",
		    klee_conn_rd(emi, 0x00), klee_conn_rd(emi, 0x04),
		    klee_conn_rd(emi, 0x08), klee_conn_rd(emi, 0x0c));
	}
	if (dma != 0) {
		darwin_say("connsys: mt6899: DMA@0x88b00000 = %#x %#x %#x %#x\n",
		    klee_conn_rd(dma, 0x00), klee_conn_rd(dma, 0x04),
		    klee_conn_rd(dma, 0x08), klee_conn_rd(dma, 0x0c));
	}

	if (level >= 2) {
		if (!conn_powered || !bus_prot_clear) {
			darwin_say("connsys: mt6899: refusing level>=2 reads of 0x18xxxxxx (pwr_ack_both=%d bus_prot_clear=%d)\n",
			    conn_powered ? 1 : 0, bus_prot_clear ? 1 : 0);
			darwin_say("connsys: mt6899: === END ===\n");
			return;
		}
		vm_offset_t cfg  = ml_io_map((vm_offset_t)KLEE_CONN_CFG_PHYS,          0x1000u);
		vm_offset_t adie = ml_io_map((vm_offset_t)KLEE_CONN_SW_CR_ADIE_ID_PHYS, 0x1000u);
		vm_offset_t hcsr = ml_io_map((vm_offset_t)KLEE_CONN_HOST_CSR_TOP_PHYS, 0x1000u);
		vm_offset_t bgfi = ml_io_map((vm_offset_t)KLEE_BGF_INFO_PHYS,          0x1000u);

		if (cfg != 0) {
			darwin_say("connsys: mt6899: CONN_CFG[0x00/0x04/0x08/0x10] = %#x %#x %#x %#x\n",
			    klee_conn_rd(cfg, 0x00), klee_conn_rd(cfg, 0x04),
			    klee_conn_rd(cfg, 0x08), klee_conn_rd(cfg, 0x10));
		}
		if (adie != 0) {
			darwin_say("connsys: mt6899: ADIE_ID@0x18053800 = %#x %#x %#x %#x\n",
			    klee_conn_rd(adie, 0x00), klee_conn_rd(adie, 0x04),
			    klee_conn_rd(adie, 0x08), klee_conn_rd(adie, 0x0c));
		}
		if (hcsr != 0) {
			darwin_say("connsys: mt6899: HOST_CSR[0x00/0x10/0x200] = %#x %#x %#x\n",
			    klee_conn_rd(hcsr, 0x00), klee_conn_rd(hcsr, 0x10),
			    klee_conn_rd(hcsr, 0x200));
		}
		if (bgfi != 0) {
			darwin_say("connsys: mt6899: BGF_INFO[0x00/0x04/0x08] = %#x %#x %#x\n",
			    klee_conn_rd(bgfi, 0x00), klee_conn_rd(bgfi, 0x04),
			    klee_conn_rd(bgfi, 0x08));
		}
	}

	darwin_say("connsys: mt6899: === END ===\n");
}

#endif /* _DARWIN_MT6899_CONNSYS_PROBE_H */
