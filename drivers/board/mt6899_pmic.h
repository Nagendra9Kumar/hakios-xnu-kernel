/*
 * Read-only MediaTek MT6899 PMIF -> MT6363 (SPMI SID 4) rail probe for klee.
 *
 * Boot-arg: klee_pmic=1 (OFF by default — zero MMIO accesses unless set)
 *
 * Why this exists: the MTK connsys bring-up (conn_drv/connv2/platform/consys_hw.c)
 * turns on the A-die rails through pmic_mng_common_power_ctrl(1) BEFORE
 * consys_plt_a_die_cfg / CHIP_ID read:
 *   VRFIO18 = 1.70 V, VCN13 = 1.35 V, VS2 buck = 1.45 V
 * (mt6899_pmic.c consys_plt_pmic_common_power_ctrl_mt6899). The XNU driver has
 * no PMIC hook yet, and klee_connsys=3 reads the MT6637 A-die CHIP_ID as
 * 0xffffffff with a clean RFSPI transaction (sema=1 spi1=1 spi2=1 sta=0) —
 * the signature of an unpowered A-die. This probe prints the rail registers
 * so the hypothesis is checked on hardware before any PMIC write is added.
 *
 * Transport: PMIF SWINF_2 at 0x1cc04000, the same channel the MT6363 buttons
 * backend uses (buttons.c): one byte per transfer, EXT_REG_LONG read class.
 * Strictly READ-ONLY (no writes, no PMIC state changes).
 *
 * Register addresses are the ones the MTK connsys PMIC driver itself uses
 * (refs-micode/.../platform/mt6899/include/mt6899_pmic.h):
 *   VRFIO18 : MON 0x1bd1, SW_OP_EN 0x1bd4
 *   VCN13   : MON 0x1d0b, VOSEL_SLEEP 0x1d0d, SW_OP_EN 0x1d16
 *   VS2 buck: TOP_VRCTL_VOSEL_VBOCK0 0x024c, VOTER_CON0_SET 0x149b, CLR 0x149c
 * mt6899_pmic.c sets bit 7 of the *_SW_OP_EN bytes and writes 0x74 (116 x
 * 12.5 mV = 1.45 V) to TOP_VRCTL_VOSEL_VBOCK0.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef _DARWIN_MT6899_PMIC_H
#define _DARWIN_MT6899_PMIC_H

#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "board.h"
#include "kernel.h"
#include "log.h"

/* PMIF (0x1cc04000) — same SWINF_2 channel + layout as buttons.c MT6363 backend */
#define KLEE_PMIC_PMIF_PHYS             0x1cc04000ULL
#define KLEE_PMIC_PMIF_SIZE             0x1000u
#define KLEE_PMIC_PMIF_INIT_DONE        0x0000u
#define KLEE_PMIC_SWINF2_ACC            0x0880u
#define KLEE_PMIC_SWINF2_RDATA          0x0894u
#define KLEE_PMIC_SWINF2_VLD_CLR        0x08A4u
#define KLEE_PMIC_SWINF2_STA            0x08A8u
#define KLEE_PMIC_SWINF_FSM(sta)        (((sta) >> 1) & 0x7u)
#define KLEE_PMIC_SWINF_ERR(sta)        (((sta) >> 18) & 0x1u)
#define KLEE_PMIC_SWINF_IDLE            0u
#define KLEE_PMIC_SWINF_WFVLDCLR        6u
#define KLEE_PMIC_CMD_EXT_REG_LONG      3u

#define KLEE_PMIC_SID                   4u      /* pmic@4 = MT6363 */
#define KLEE_PMIC_REG_VRFIO18_MON       0x1bd1u
#define KLEE_PMIC_REG_VRFIO18_SW_OP_EN  0x1bd4u
#define KLEE_PMIC_REG_VCN13_MON         0x1d0bu
#define KLEE_PMIC_REG_VCN13_VOSEL_SLEEP 0x1d0du
#define KLEE_PMIC_REG_VCN13_SW_OP_EN    0x1d16u
#define KLEE_PMIC_REG_VS2_VOSEL_VBOCK0  0x024cu
#define KLEE_PMIC_REG_VS2_VOTER_SET     0x149bu
#define KLEE_PMIC_REG_VS2_VOTER_CLR     0x149cu
#define KLEE_PMIC_SW_OP_EN_BIT          7u      /* 1 << 7 in *_SW_OP_EN */
#define KLEE_PMIC_VS2_VOSEL_1450MV      0x74u   /* 116 x 12.5 mV */

static inline uint64_t
klee_pmic_ns_since(uint64_t start)
{
	uint64_t ns = 0;

	absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
	return ns;
}

/* One PMIF EXT_REG_LONG byte read; returns NULL on success or a reason string. */
static __attribute__((unused)) const char *
klee_pmif_read_byte(vm_offset_t base, uint8_t sid, uint16_t addr, uint8_t *out)
{
	volatile uint32_t *acc = (volatile uint32_t *)(base + KLEE_PMIC_SWINF2_ACC);
	volatile uint32_t *rdata = (volatile uint32_t *)(base + KLEE_PMIC_SWINF2_RDATA);
	volatile uint32_t *vld_clr = (volatile uint32_t *)(base + KLEE_PMIC_SWINF2_VLD_CLR);
	volatile uint32_t *sta_reg = (volatile uint32_t *)(base + KLEE_PMIC_SWINF2_STA);
	const char *problem = "busy";
	uint32_t sta, cmd, val;

	for (unsigned attempt = 0; attempt < 3u; attempt++) {
		uint64_t start = mach_absolute_time();

		problem = NULL;
		sta = *sta_reg;
		if (KLEE_PMIC_SWINF_FSM(sta) == KLEE_PMIC_SWINF_WFVLDCLR) {
			*vld_clr = 1u;
			__asm__ volatile("dmb sy" ::: "memory");
		}
		while (KLEE_PMIC_SWINF_FSM(*sta_reg) != KLEE_PMIC_SWINF_IDLE) {
			if (klee_pmic_ns_since(start) > 10000000ULL) {
				problem = "PMIF SWINF_2 IDLE timeout";
				break;
			}
			__builtin_arm_yield();
		}
		if (problem != NULL) {
			continue;
		}
		cmd = (KLEE_PMIC_CMD_EXT_REG_LONG << 30) | ((uint32_t)sid << 24) | addr;
		*acc = cmd;
		__asm__ volatile("dmb sy" ::: "memory");
		while (KLEE_PMIC_SWINF_FSM((sta = *sta_reg)) != KLEE_PMIC_SWINF_WFVLDCLR) {
			if (klee_pmic_ns_since(start) > 10000000ULL) {
				problem = "PMIF SWINF_2 WFVLDCLR timeout";
				break;
			}
			__builtin_arm_yield();
		}
		if (problem != NULL) {
			continue;
		}
		val = *rdata;
		*vld_clr = 1u;
		__asm__ volatile("dmb sy" ::: "memory");
		if (KLEE_PMIC_SWINF_ERR(sta)) {
			problem = "PMIF SWINF_2 transfer error";
			continue;
		}
		*out = (uint8_t)(val & 0xffu);
		return NULL;
	}
	return problem;
}

static __attribute__((unused)) void
darwin_mt6899_pmic_probe(void)
{
	uint32_t level = 0, init_done = 0;
	vm_offset_t base;
	uint8_t vrf_mon = 0, vrf_op = 0, vcn_mon = 0, vcn_slp = 0, vcn_op = 0;
	uint8_t vs2_vosel = 0, vs2_set = 0, vs2_clr = 0;
	const char *err = NULL, *first_err = NULL;

	if (darwin_board() == NULL || darwin_board()->soc == NULL ||
	    strcmp(darwin_board()->soc, "mt6899") != 0) {
		return;
	}
	if (!PE_parse_boot_argn("klee_pmic", &level, sizeof(level)) || level == 0u) {
		return;
	}

	base = ml_io_map((vm_offset_t)KLEE_PMIC_PMIF_PHYS, KLEE_PMIC_PMIF_SIZE);
	if (base == 0) {
		darwin_say("pmic: mt6363: PMIF@0x%llx map failed\n", KLEE_PMIC_PMIF_PHYS);
		return;
	}
	init_done = *(volatile uint32_t *)(base + KLEE_PMIC_PMIF_INIT_DONE);
	darwin_say("pmic: mt6363: === PROBE (klee_pmic=%u) PMIF@0x%llx INIT_DONE=%u ===\n",
	    level, KLEE_PMIC_PMIF_PHYS, init_done);

#define KLEE_PMIC_RD(reg, var) \
	do { \
		err = klee_pmif_read_byte(base, KLEE_PMIC_SID, (reg), &(var)); \
		if (err != NULL && first_err == NULL) { \
			first_err = err; \
		} \
	} while (0)

	KLEE_PMIC_RD(KLEE_PMIC_REG_VRFIO18_MON, vrf_mon);
	KLEE_PMIC_RD(KLEE_PMIC_REG_VRFIO18_SW_OP_EN, vrf_op);
	KLEE_PMIC_RD(KLEE_PMIC_REG_VCN13_MON, vcn_mon);
	KLEE_PMIC_RD(KLEE_PMIC_REG_VCN13_VOSEL_SLEEP, vcn_slp);
	KLEE_PMIC_RD(KLEE_PMIC_REG_VCN13_SW_OP_EN, vcn_op);
	KLEE_PMIC_RD(KLEE_PMIC_REG_VS2_VOSEL_VBOCK0, vs2_vosel);
	KLEE_PMIC_RD(KLEE_PMIC_REG_VS2_VOTER_SET, vs2_set);
	KLEE_PMIC_RD(KLEE_PMIC_REG_VS2_VOTER_CLR, vs2_clr);
#undef KLEE_PMIC_RD

	if (first_err != NULL) {
		darwin_say("pmic: mt6363: read failed (%s); values below are incomplete\n", first_err);
	}
	darwin_say("pmic: mt6363: VRFIO18 MON=0x%02x SW_OP_EN=0x%02x (bit7=%u) [expect 1.70V]\n",
	    vrf_mon, vrf_op, (vrf_op >> KLEE_PMIC_SW_OP_EN_BIT) & 1u);
	darwin_say("pmic: mt6363: VCN13   MON=0x%02x VOSEL_SLEEP=0x%02x SW_OP_EN=0x%02x (bit7=%u) [expect 1.35V]\n",
	    vcn_mon, vcn_slp, vcn_op, (vcn_op >> KLEE_PMIC_SW_OP_EN_BIT) & 1u);
	darwin_say("pmic: mt6363: VS2     VOSEL_VBOCK0=0x%02x (%u x 12.5mV = %u mV) VOTER_SET=0x%02x VOTER_CLR=0x%02x [expect 0x%02x = 1450mV]\n",
	    vs2_vosel, (unsigned)vs2_vosel, (unsigned)vs2_vosel * 125u / 10u, vs2_set, vs2_clr,
	    KLEE_PMIC_VS2_VOSEL_1450MV);
	darwin_say("pmic: mt6363: === END ===\n");
}

#endif /* _DARWIN_MT6899_PMIC_H */
