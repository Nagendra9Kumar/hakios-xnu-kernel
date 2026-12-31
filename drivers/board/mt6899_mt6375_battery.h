/*
 * Read-only MediaTek MT6899 (POCO X8 Pro / klee) MT6375 battery & charger telemetry header.
 *
 * Verified against official klee MiCode sources:
 *   - refs-micode/MTK_kernel_device_modules/drivers/i2c/busses/i2c-mt65xx.c
 *   - refs-micode/MTK_kernel_device_modules/drivers/power/supply/mt6375-charger.c
 *   - refs-micode/MTK_kernel_device_modules/drivers/power/supply/mt6375-gauge.c
 *   - refs-micode/MTK_kernel_device_modules/drivers/power/supply/mtk_charger.h
 *   - refs-xaga/klee-hw-facts.md
 *   - hakios-klee/docs/device-proc-iomem-full.txt
 *
 * Boot-arg gating (OFF by default — zero MMIO reads/writes unless explicitly enabled):
 *   klee_batt=0   disabled (default)
 *   klee_batt=1   read-only MT6375 telemetry probe + optional polled reporting
 *
 * STRICTLY READ-ONLY:
 *   This header performs ZERO charger/gauge/ADC control writes to the MT6375 PMIC.
 *   It does NOT write RG_TM_PASCODE1 (0x107), RG_ADC_CONFG1 (0x1A4), RG_FGADC_CON3 (0x270),
 *   RG_AUXADC_CON42 (0x467), MT6375_REG_CHG_TOP1 (0x120), or any charge limit/CV/CC register.
 *
 * UNRESOLVED ITEMS (must be verified before relying on live telemetry):
 *   1. i2c@11f01000 clock gate: the infracfg_ao / imp_iic_wrap clock-gate register offset for
 *      MT6899 is not yet verified here. This helper refuses to touch the controller if
 *      OFFSET_TIMING (0x20) reads 0 (uninitialized or clock-gated).
 *   2. MT6899 I2C compat: i2c-mt65xx.c lists mt6897, mt6989, and mt6991 (all mt_i2c_regs_v2
 *      with slave_addr_ver=1 -> OFFSET_SLAVE_ADDR1=0x94), but does not list mt6899 explicitly.
 *      AP multi-host channel offset (ch_offset_i2c: 0x0, 0x100, or 0x10000) and slave_addr_ver
 *      (0x04 vs 0x94) must be confirmed on live hardware.
 *   3. MT6375 MFD wire framing: drivers/mfd/mt6375.c is outside MTK_kernel_device_modules.
 *      DT confirms mt6375@34 (7-bit addr 0x34) for bank 0x01 (CHG). MiCode logs confirm
 *      (bank << 8) | reg_off addressing (BM[0x6F]=0x26F, HK1[0x5D]=0x35D). Whether banks
 *      0x02 (BM/gauge), 0x03 (HK1), and 0x04 (HK2/AUXADC) are accessed via separate 7-bit
 *      I2C slave addresses or a 16-bit register address on 0x34 MUST be verified before
 *      enabling bank 2/3/4 reads.
 *   4. Unlatched reads: mt6375-gauge.c normally writes RG_FGADC_CON3 (0x270) to latch FGADC
 *      and RG_ADC_CONFG1 (0x1A4) bit 5 to trigger VBAT_MON. To stay strictly read-only, we do
 *      NOT write those bits and instead use a double-read stability check; values reflect the
 *      last hardware/firmware-latched snapshot.
 *   5. External AUXADC channels: battery NTC temperature (chan_bat_temp), continuous VBAT
 *      (chan_bat_volt), VBUS (ADC_CHAN_CHGVINDIV5), and charger IBAT (ADC_CHAN_IBAT) are read
 *      via an IIO ADC driver outside mt6375-gauge.c / mt6375-charger.c. Temperature defaults
 *      to unknown (-273 C) until that channel is mapped.
 *   6. OCV curve mismatch: battery_core.h's bat_ocv_table[] is calibrated for 4.40-4.45 V cells
 *      (caps at 4380 mV = 100%), whereas klee's P10_7540mah_100w cell has CV = 4510 mV.
 *
 * VERIFIED PHASE 4 LIVE FACTS (read-only DT & sysfs on klee):
 *   - Fuel gauge is TI bq28z610 on i2c1 (1-0055), NOT solely MT6375 gauge.
 *   - MT6375 charger/PMIC is on i2c5 (5-0034).
 *   - Live battery snapshot: 6567 mAh (58%, 4059 mV, -1422 mA charging, 38.1 C).
 *   - Therefore klee_batt=1 stays strictly LOG-ONLY (does NOT call darwin_battery_report()
 *     with stale VBAT_MON_RPT, ibat_ua=0, -273 C, and 4.4 V OCV curve).
 *
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Portions derived from GPL-2.0-only MediaTek kernel device module sources:
 *   Copyright (C) MediaTek Inc. (i2c-mt65xx.c, mt6375-charger.c, mt6375-gauge.c)
 */
#ifndef _DARWIN_MT6899_MT6375_BATTERY_H
#define _DARWIN_MT6899_MT6375_BATTERY_H

#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/board/battery.h>
#include <sys/errno.h>

#include "battery_core.h"
#include "board.h"
#include "kernel.h"
#include "log.h"
#include "mt6899_wireless_addrs.h"
#include "time.h"

/* --------------------------------------------------------------------------
 * klee battery & charger identity (klee-hw-facts.md)
 * -------------------------------------------------------------------------- */
#define KLEE_MT6375_I2C_BASE_PHYS       KLEE_MT6375_I2C_PHYS    /* 0x11f01000ULL */
#define KLEE_MT6375_I2C_SIZE            0x1000u                 /* 0x11f01000..0x11f01fff */
#define KLEE_MT6375_I2C_APDMA_PHYS      0x11300680ULL           /* 0x11300680..0x113006ff */
#define KLEE_MT6375_I2C_APDMA_SIZE      0x80u
#define KLEE_MT6375_SLAVE_ADDR          KLEE_MT6375_I2C_ADDR    /* 0x34u (7-bit, bank 0x01) */

/*
 * TI BQ28Z610 fuel gauge (bq28z610.h:119-135, bq28z610.c:149,750-1058).
 * Strictly READ-ONLY SMBus word reads (little-endian: data[0] = LSB, data[1] = MSB).
 * NOTE: i2c1 PA 0x11d01000 is the candidate from hakios-klee/docs/device-proc-iomem-full.txt:79,163
 * (APDMA 0x11300280..0x113002ff immediately following i2c0@11d00000); verify live DT alias!
 */
#define KLEE_BQ28Z610_I2C_PHYS          0x11d01000ULL
#define KLEE_BQ28Z610_I2C_SIZE          0x1000u
#define KLEE_BQ28Z610_SLAVE_ADDR        0x55u           /* 1-0055 */

#define KLEE_BQ28Z610_REG_TEMP          0x06u           /* 0.1 K (bq28z610.c:812: tbat - 2730) */
#define KLEE_BQ28Z610_REG_VOLT          0x08u           /* mV, uint16 LE */
#define KLEE_BQ28Z610_REG_CURR          0x0cu           /* mA, int16 LE (+charging/-discharging) */
#define KLEE_BQ28Z610_REG_RM            0x10u           /* RemainingCap, mAh, uint16 LE */
#define KLEE_BQ28Z610_REG_FCC           0x12u           /* FullChargeCap, mAh, uint16 LE */
#define KLEE_BQ28Z610_REG_SOC           0x2cu           /* Relative SOC %, uint16 LE */

#define KLEE_MT6375_DESIGN_UAH          ((int32_t)KLEE_BATT_DESIGN_UAH) /* 7540000 uAh = 7540 mAh */
#define KLEE_MT6375_CV_MV               4510                    /* P10_7540mah_100w */

/* --------------------------------------------------------------------------
 * MediaTek I2C controller registers (mt_i2c_regs_v2 from i2c-mt65xx.c)
 * Used by mt6897, mt6989, mt6991 (mt6899 not explicitly listed; verify live)
 * -------------------------------------------------------------------------- */
#define KLEE_I2C_OFF_DATA_PORT          0x00u
#define KLEE_I2C_OFF_SLAVE_ADDR         0x04u   /* slave_addr_ver == 0 */
#define KLEE_I2C_OFF_INTR_MASK          0x08u
#define KLEE_I2C_OFF_INTR_STAT          0x0cu
#define KLEE_I2C_OFF_CONTROL            0x10u
#define KLEE_I2C_OFF_TRANSFER_LEN       0x14u
#define KLEE_I2C_OFF_TRANSAC_LEN        0x18u
#define KLEE_I2C_OFF_DELAY_LEN          0x1cu
#define KLEE_I2C_OFF_TIMING             0x20u
#define KLEE_I2C_OFF_START              0x24u
#define KLEE_I2C_OFF_EXT_CONF           0x28u
#define KLEE_I2C_OFF_LTIMING            0x2cu
#define KLEE_I2C_OFF_HS                 0x30u
#define KLEE_I2C_OFF_IO_CONFIG          0x34u
#define KLEE_I2C_OFF_FIFO_ADDR_CLR      0x38u
#define KLEE_I2C_OFF_SDA_TIMING         0x3cu
#define KLEE_I2C_OFF_MCU_INTR           0x40u
#define KLEE_I2C_OFF_TRANSFER_LEN_AUX   0x44u
#define KLEE_I2C_OFF_CLOCK_DIV          0x48u
#define KLEE_I2C_OFF_SOFTRESET          0x50u
#define KLEE_I2C_OFF_HFIFO_DATA         0x70u
#define KLEE_I2C_OFF_MULTI_DMA          0x8cu
#define KLEE_I2C_OFF_SCL_MIS_COMP_POINT 0x90u
#define KLEE_I2C_OFF_SLAVE_ADDR1        0x94u   /* slave_addr_ver == 1 (mt6897/6989/6991) */
#define KLEE_I2C_OFF_DEBUGSTAT          0xe4u
#define KLEE_I2C_OFF_DEBUGCTRL          0xe8u
#define KLEE_I2C_OFF_DMA_FSM_DEBUG      0xecu
#define KLEE_I2C_OFF_FIFO_STAT          0xf4u
#define KLEE_I2C_OFF_FIFO_THRESH        0xf8u
#define KLEE_I2C_OFF_DCM_EN             0xf88u

/* OFFSET_INTR_STAT / OFFSET_INTR_MASK bits */
#define KLEE_I2C_INTR_TRANSAC_COMP      (1u << 0)
#define KLEE_I2C_INTR_ACKERR            (1u << 1)
#define KLEE_I2C_INTR_HS_NACKERR        (1u << 2)
#define KLEE_I2C_INTR_ARB_LOST          (1u << 3)
#define KLEE_I2C_INTR_RS_TRANSFER       (1u << 4)
#define KLEE_I2C_INTR_CONFERR           (1u << 9)
#define KLEE_I2C_INTR_ALL_CLR           (KLEE_I2C_INTR_CONFERR | KLEE_I2C_INTR_RS_TRANSFER | \
	                                 KLEE_I2C_INTR_ARB_LOST | KLEE_I2C_INTR_HS_NACKERR | \
	                                 KLEE_I2C_INTR_ACKERR | KLEE_I2C_INTR_TRANSAC_COMP)

/* OFFSET_CONTROL bits */
#define KLEE_I2C_CTRL_RS                (1u << 1)
#define KLEE_I2C_CTRL_DMA_EN            (1u << 2)
#define KLEE_I2C_CTRL_CLK_EXT_EN        (1u << 3)
#define KLEE_I2C_CTRL_DIR_CHANGE        (1u << 4)
#define KLEE_I2C_CTRL_ACKERR_DET_EN     (1u << 5)
#define KLEE_I2C_CTRL_DMAACK_EN         (1u << 8)
#define KLEE_I2C_CTRL_ASYNC_MODE        (1u << 9)

/* OFFSET_START / OFFSET_FIFO_ADDR_CLR / OFFSET_TRANSAC_LEN values */
#define KLEE_I2C_START_TRANSAC          (1u << 0)
#define KLEE_I2C_START_RS_MUL_TRIG      (1u << 14)
#define KLEE_I2C_SOFT_RST               0x01u
#define KLEE_I2C_FIFO_ADDR_CLR          0x01u
#define KLEE_I2C_FIFO_ADDR_CLR_MCH      0x04u
#define KLEE_I2C_WRRD_TRANSAC_LEN       2u
#define KLEE_I2C_FIFO_SIZE              16u
#define KLEE_I2C_POLL_TIMEOUT_US        50000u

/* --------------------------------------------------------------------------
 * MT6375 charger registers (bank 0x01, verified from mt6375-charger.c)
 * -------------------------------------------------------------------------- */
#define KLEE_MT6375_REG_CORE_CTRL2      0x106u
#define KLEE_MT6375_REG_TM_PAS_CODE1    0x107u  /* DO NOT WRITE (hidden mode passcode) */
#define KLEE_MT6375_REG_CHG_BATPRO      0x117u  /* F_BATINT[6:0], F_BATPROTECT_EN[7] */
#define KLEE_MT6375_REG_CHG_TOP1        0x120u  /* F_CHG_EN[0], F_BUCK_EN[1], F_HZ[3], F_BATFET_DIS[6] */
#define KLEE_MT6375_REG_CHG_TOP2        0x121u  /* F_VBUS_OV[1:0] */
#define KLEE_MT6375_REG_CHG_AICR        0x122u  /* F_IAICR[6:0], F_ILIM_EN[7] */
#define KLEE_MT6375_REG_CHG_MIVR        0x123u  /* F_VMIVR[6:0] */
#define KLEE_MT6375_REG_CHG_VCHG        0x125u  /* F_CV[6:0]: 3900..4710 mV, 10 mV/LSB; F_VREC[7] */
#define KLEE_MT6375_REG_CHG_ICHG        0x126u  /* F_CC[5:0]: 300..3150 mA, 50 mA/LSB, off 6 */
#define KLEE_MT6375_REG_CHG_EOC         0x128u  /* F_TE[1], F_IEOC[7:4] */
#define KLEE_MT6375_REG_CHG_STAT        0x134u  /* F_IC_STAT[3:0] */
#define KLEE_MT6375_REG_BC12_STAT       0x151u  /* F_PORT_STAT[3:0] */
#define KLEE_MT6375_REG_VBAT_MON_RPT    0x19Cu  /* 16-bit BE: raw * 1250 / 1000 mV */
#define KLEE_MT6375_REG_BATEND_CODE     0x19Eu
#define KLEE_MT6375_REG_ADC_CONFG1      0x1A4u  /* F_VBAT_MON_EN[5] — DO NOT WRITE */
#define KLEE_MT6375_REG_ADC_ZCV_RPT     0x1CAu
#define KLEE_MT6375_REG_CHG_STAT0       0x1E0u  /* F_ST_PWR_RDY[0] */
#define KLEE_MT6375_REG_CHG_STAT1       0x1E1u  /* F_ST_MIVR[7] */

#define KLEE_MT6375_VBAT_SCALE          1250    /* uV/LSB per ADC_FROM_VBAT_RAW */

/* F_IC_STAT values (mtk_charger.h) */
#define KLEE_MT6375_CHG_STAT_SLEEP      0u
#define KLEE_MT6375_CHG_STAT_VBUS_RDY   1u
#define KLEE_MT6375_CHG_STAT_TRICKLE    2u
#define KLEE_MT6375_CHG_STAT_PRE        3u
#define KLEE_MT6375_CHG_STAT_FAST       4u
#define KLEE_MT6375_CHG_STAT_EOC        5u
#define KLEE_MT6375_CHG_STAT_BKGND      6u
#define KLEE_MT6375_CHG_STAT_DONE       7u
#define KLEE_MT6375_CHG_STAT_FAULT      8u
#define KLEE_MT6375_CHG_STAT_OTG        15u

/* F_PORT_STAT values (mt6375-charger.c) */
#define KLEE_MT6375_PORT_NOINFO         0u
#define KLEE_MT6375_PORT_APPLE_10W      8u
#define KLEE_MT6375_PORT_SAMSUNG        9u
#define KLEE_MT6375_PORT_APPLE_5W       10u
#define KLEE_MT6375_PORT_APPLE_12W      11u
#define KLEE_MT6375_PORT_UNKNOWN_TA     12u
#define KLEE_MT6375_PORT_SDP            13u
#define KLEE_MT6375_PORT_CDP            14u
#define KLEE_MT6375_PORT_DCP            15u

/* --------------------------------------------------------------------------
 * MT6375 fuel-gauge & AUXADC registers (banks 0x02/0x04, mt6375-gauge.c)
 * -------------------------------------------------------------------------- */
#define KLEE_MT6375_RG_FGADC_ANA_ELR4   0x263u  /* [1:0] FG_GAINERR_SEL: r_fg = {50,20,10,5} */
#define KLEE_MT6375_RG_FGADC_CON2       0x26Fu  /* [7] FG_LATCHDATA_ST */
#define KLEE_MT6375_RG_FGADC_CON3       0x270u  /* [0] SW_READ_PRE, [3] SW_CLEAR — DO NOT WRITE */
#define KLEE_MT6375_RG_FGADC_CAR_CON0   0x278u  /* 32-bit coulomb accumulator (0x278..0x27B) */
#define KLEE_MT6375_RG_FGADC_IAVG_CON0  0x28Cu  /* [15:0] of 28-bit avg current */
#define KLEE_MT6375_RG_FGADC_IAVG_CON1  0x28Eu  /* [0] FG_IAVG_VLD */
#define KLEE_MT6375_RG_FGADC_IAVG_CON2  0x28Fu  /* [11:0] = [27:16] of 28-bit avg current */
#define KLEE_MT6375_RG_FGADC_CUR_CON0   0x2E7u  /* 16-bit instant current (CIC1) */
#define KLEE_MT6375_RG_FGADC_CUR_CON3   0x2EDu  /* 16-bit instant current (CIC2) */
#define KLEE_MT6375_RG_SYSTEM_INFO_CON0 0x2F9u  /* [3] BAT_PLUG_STATUS, [15:9] CON0_SOC */
#define KLEE_MT6375_RG_SYSTEM_INFO_CON1 0x2FAu  /* [6:0] CON1_UISOC, [7] CON1_VALID */

#define KLEE_MT6375_RG_AUXADC_PWRON     0x40Cu  /* [15] RDY, [14:0] raw VBAT at power-on */
#define KLEE_MT6375_RG_AUXADC_WAKEUP    0x40Eu  /* [15] RDY, [14:0] raw VBAT before chgin */
#define KLEE_MT6375_RG_AUXADC_FGADC     0x412u  /* [14:0] raw FGADC PCHR */
#define KLEE_MT6375_RG_AUXADC_PLUGIN    0x414u  /* [15] RDY, [14:0] raw VBAT at bat plugin */
#define KLEE_MT6375_RG_AUXADC_NAG       0x418u  /* [14:0] raw NAG VBAT */
#define KLEE_MT6375_RG_AUXADC_CON42     0x467u  /* RDY clear — DO NOT WRITE */

/* Scaling constants verified from mt6375-gauge.c */
#define KLEE_MT6375_UNIT_FGCURRENT_NA   610352  /* 610.352 uA/LSB (at default r_fg) */
#define KLEE_MT6375_UNIT_CHARGE_NA      85      /* 0.085 uAh/LSB */
#define KLEE_MT6375_UNIT_FG_IAVG_NA     305176  /* 305.176 uA/LSB */
#define KLEE_MT6375_AUXADC_FULL_MV      1840    /* VOLTAGE_FULL_RANGES */
#define KLEE_MT6375_AUXADC_R_DIV        40      /* R_VAL_TEMP_3 */
#define KLEE_MT6375_AUXADC_PRECISE      32768   /* 15-bit ADC_PRECISE */

/* Linux POWER_SUPPLY_STATUS_* / POWER_SUPPLY_USB_TYPE_* constants */
#define KLEE_PSY_STATUS_CHARGING        1
#define KLEE_PSY_STATUS_DISCHARGING     2
#define KLEE_PSY_STATUS_NOT_CHARGING    3
#define KLEE_PSY_STATUS_FULL            4

#define KLEE_PSY_USB_TYPE_UNKNOWN       0
#define KLEE_PSY_USB_TYPE_SDP           1
#define KLEE_PSY_USB_TYPE_DCP           2
#define KLEE_PSY_USB_TYPE_CDP           3

/* --------------------------------------------------------------------------
 * Minimal polled MTK I2C v2 FIFO helper (read-only WRRD transactions only)
 * -------------------------------------------------------------------------- */
struct klee_i2c_bus {
	vm_offset_t base;
	uint32_t ch_offset;     /* AP channel offset: 0x0 default (verify 0x0/0x100/0x10000) */
	bool slave_addr_v1;     /* true -> OFFSET_SLAVE_ADDR1 (0x94), false -> 0x04 */
};

static inline uint32_t
klee_i2c_rd32(const struct klee_i2c_bus *bus, uint32_t off)
{
	return *(volatile uint32_t *)(bus->base + bus->ch_offset + off);
}

static inline void
klee_i2c_wr32(const struct klee_i2c_bus *bus, uint32_t off, uint32_t val)
{
	*(volatile uint32_t *)(bus->base + bus->ch_offset + off) = val;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static inline void
klee_i2c_wr8(const struct klee_i2c_bus *bus, uint32_t off, uint8_t val)
{
	*(volatile uint8_t *)(bus->base + bus->ch_offset + off) = val;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static inline uint8_t
klee_i2c_rd8(const struct klee_i2c_bus *bus, uint32_t off)
{
	return *(volatile uint8_t *)(bus->base + bus->ch_offset + off);
}

static inline bool
klee_i2c_ready(const struct klee_i2c_bus *bus)
{
	uint32_t timing;

	/* Never poke a clock-gated, uninitialized, or bus-faulting controller. */
	if (bus->base == 0) {
		return false;
	}
	timing = klee_i2c_rd32(bus, KLEE_I2C_OFF_TIMING);
	return timing != 0u && timing != 0xffffffffu;
}

/*
 * Polled FIFO WRRD: writes `tx_len` bytes (register address), repeated-START, reads `rx_len`
 * bytes. Strictly capped at KLEE_I2C_FIFO_SIZE (16) bytes. Returns 0 on success, <0 on error.
 * Only ever used by klee_mt6375_read_regs() below (zero register writes to slave).
 */
static inline int
klee_i2c_wrrd_polled(const struct klee_i2c_bus *bus, uint8_t slave7,
    const uint8_t *tx, uint8_t tx_len, uint8_t *rx, uint8_t rx_len)
{
	uint32_t orig_ctrl, orig_mask, ctrl, stat, clr_fifo;
	uint32_t dbg, fifo;
	uint32_t elapsed = 0;
	int rc = 0;

	if (!klee_i2c_ready(bus) || tx == NULL || rx == NULL ||
	    tx_len == 0 || rx_len == 0 ||
	    tx_len > KLEE_I2C_FIFO_SIZE || rx_len > KLEE_I2C_FIFO_SIZE) {
		return -EINVAL;
	}

	/* Verify bus FSM and FIFO are idle before touching transfer registers. */
	dbg = klee_i2c_rd32(bus, KLEE_I2C_OFF_DEBUGSTAT);
	fifo = klee_i2c_rd32(bus, KLEE_I2C_OFF_FIFO_STAT);
	if (dbg == 0xffffffffu || fifo == 0xffffffffu) {
		return -EIO;
	}
	if ((dbg & 0xffu) != 0u || (fifo & 0x0fu) != 0u) {
		return -EBUSY;
	}

	orig_ctrl = klee_i2c_rd32(bus, KLEE_I2C_OFF_CONTROL);
	orig_mask = klee_i2c_rd32(bus, KLEE_I2C_OFF_INTR_MASK);

	/* Preserve CLK_EXT_EN and ACKERR_DET_EN; force FIFO WRRD (no DMA). */
	ctrl = orig_ctrl;
	ctrl &= ~(KLEE_I2C_CTRL_DIR_CHANGE | KLEE_I2C_CTRL_RS | KLEE_I2C_CTRL_DMA_EN |
	    KLEE_I2C_CTRL_DMAACK_EN | KLEE_I2C_CTRL_ASYNC_MODE);
	ctrl |= KLEE_I2C_CTRL_DIR_CHANGE | KLEE_I2C_CTRL_RS | KLEE_I2C_CTRL_ACKERR_DET_EN;
	klee_i2c_wr32(bus, KLEE_I2C_OFF_CONTROL, ctrl);

	klee_i2c_wr32(bus, bus->slave_addr_v1 ? KLEE_I2C_OFF_SLAVE_ADDR1 : KLEE_I2C_OFF_SLAVE_ADDR,
	    (uint32_t)(slave7 & 0x7fu) << 1);

	klee_i2c_wr32(bus, KLEE_I2C_OFF_INTR_STAT, KLEE_I2C_INTR_ALL_CLR);
	clr_fifo = KLEE_I2C_FIFO_ADDR_CLR | (bus->ch_offset != 0 ? KLEE_I2C_FIFO_ADDR_CLR_MCH : 0);
	klee_i2c_wr32(bus, KLEE_I2C_OFF_FIFO_ADDR_CLR, clr_fifo);
	klee_i2c_wr32(bus, KLEE_I2C_OFF_INTR_MASK, 0);

	klee_i2c_wr32(bus, KLEE_I2C_OFF_TRANSFER_LEN, tx_len);
	klee_i2c_wr32(bus, KLEE_I2C_OFF_TRANSFER_LEN_AUX, rx_len);
	klee_i2c_wr32(bus, KLEE_I2C_OFF_TRANSAC_LEN, KLEE_I2C_WRRD_TRANSAC_LEN);

	for (uint8_t i = 0; i < tx_len; i++) {
		klee_i2c_wr8(bus, KLEE_I2C_OFF_DATA_PORT, tx[i]);
	}

	klee_i2c_wr32(bus, KLEE_I2C_OFF_START,
	    KLEE_I2C_START_TRANSAC | KLEE_I2C_START_RS_MUL_TRIG);

	for (;;) {
		stat = klee_i2c_rd32(bus, KLEE_I2C_OFF_INTR_STAT);
		if (stat != 0) {
			break;
		}
		if (elapsed >= KLEE_I2C_POLL_TIMEOUT_US) {
			klee_i2c_wr32(bus, KLEE_I2C_OFF_FIFO_ADDR_CLR, clr_fifo);
			klee_i2c_wr32(bus, KLEE_I2C_OFF_SOFTRESET, KLEE_I2C_SOFT_RST);
			rc = -ETIMEDOUT;
			goto out;
		}
		spin_us(5);
		elapsed += 5;
	}

	if (stat == 0xffffffffu) {
		rc = -EIO;
		goto out;
	}
	klee_i2c_wr32(bus, KLEE_I2C_OFF_INTR_STAT, stat);
	if (stat & (KLEE_I2C_INTR_ACKERR | KLEE_I2C_INTR_HS_NACKERR |
	    KLEE_I2C_INTR_ARB_LOST | KLEE_I2C_INTR_CONFERR)) {
		rc = -ENXIO;
		goto out;
	}
	if (!(stat & KLEE_I2C_INTR_TRANSAC_COMP)) {
		rc = -EIO;
		goto out;
	}

	for (uint8_t i = 0; i < rx_len; i++) {
		rx[i] = klee_i2c_rd8(bus, KLEE_I2C_OFF_DATA_PORT);
	}

out:
	klee_i2c_wr32(bus, KLEE_I2C_OFF_CONTROL, orig_ctrl);
	klee_i2c_wr32(bus, KLEE_I2C_OFF_INTR_MASK, orig_mask);
	return rc;
}

/*
 * Read-only MT6375 register read helper.
 *
 * `reg_addr` uses the 12-bit regmap address from mt6375-charger.c / mt6375-gauge.c
 * (e.g. 0x134, 0x19C, 0x2E7, 0x40C). `use_16bit_addr=false` sends only (reg_addr & 0xff)
 * to `slave7` (for banked 8-bit access); `use_16bit_addr=true` sends big-endian 16-bit
 * {reg_addr >> 8, reg_addr & 0xff} (verify wire format against drivers/mfd/mt6375.c).
 */
static inline int
klee_mt6375_read_regs(const struct klee_i2c_bus *bus, uint8_t slave7,
    uint16_t reg_addr, bool use_16bit_addr, uint8_t *out, uint8_t len)
{
	uint8_t tx[2];
	uint8_t tx_len;

	if (use_16bit_addr) {
		tx[0] = (uint8_t)(reg_addr >> 8);
		tx[1] = (uint8_t)(reg_addr & 0xffu);
		tx_len = 2;
	} else {
		tx[0] = (uint8_t)(reg_addr & 0xffu);
		tx_len = 1;
	}
	return klee_i2c_wrrd_polled(bus, slave7, tx, tx_len, out, len);
}

/* Double-read stability check to reduce tearing on unlatched multi-byte gauge registers. */
static inline int
klee_mt6375_read_stable(const struct klee_i2c_bus *bus, uint8_t slave7,
    uint16_t reg_addr, bool use_16bit_addr, uint8_t *out, uint8_t len)
{
	uint8_t a[8], b[8];

	if (len == 0 || len > sizeof(a)) {
		return -1;
	}
	for (unsigned retry = 0; retry < 3; retry++) {
		int rc = klee_mt6375_read_regs(bus, slave7, reg_addr, use_16bit_addr, a, len);
		if (rc != 0) {
			return rc;
		}
		rc = klee_mt6375_read_regs(bus, slave7, reg_addr, use_16bit_addr, b, len);
		if (rc != 0) {
			return rc;
		}
		if (memcmp(a, b, len) == 0) {
			memcpy(out, b, len);
			return 0;
		}
	}
	return -EAGAIN;
}

/* --------------------------------------------------------------------------
 * Pure conversion helpers (verified against mt6375-gauge.c / mt6375-charger.c)
 * -------------------------------------------------------------------------- */
static inline int32_t
klee_mt6375_vbat_mon_to_mv(uint16_t raw_be16)
{
	return (int32_t)(((uint32_t)raw_be16 * KLEE_MT6375_VBAT_SCALE) / 1000u);
}

static inline int32_t
klee_mt6375_auxadc_to_mv(uint16_t raw15)
{
	int64_t v = (int64_t)(raw15 & 0x7fffu) * KLEE_MT6375_AUXADC_FULL_MV * KLEE_MT6375_AUXADC_R_DIV;
	return (int32_t)(v / KLEE_MT6375_AUXADC_PRECISE);
}

/* Positive = charging, negative = discharging (matches mt6375-gauge.c reg_to_current). */
static inline int32_t
klee_mt6375_cur_con_to_ua(uint16_t raw, int32_t unit_fgcurrent_na)
{
	int64_t mag;
	bool charging = true;

	if (raw == 0) {
		return 0;
	}
	if (raw > 32767u) {
		/* Per mt6375-gauge.c: negative = -(65535 - raw) */
		mag = (int64_t)(65535u - raw);
		charging = false;
	} else {
		mag = (int64_t)raw;
	}
	mag = (mag * unit_fgcurrent_na) / 1000;
	return charging ? (int32_t)mag : -(int32_t)mag;
}

/* 28-bit average current from RG_FGADC_IAVG_CON2 (hi[11:0]) & CON0 (lo[15:0]). */
static inline int32_t
klee_mt6375_iavg_to_ua(uint16_t con2, uint16_t con0, int32_t unit_iavg_na)
{
	uint32_t hi = con2 & 0x0fffu;
	uint32_t raw28 = (hi << 16) | con0;
	bool charging = (hi & (1u << 11)) == 0;
	uint32_t mag = charging ? raw28 : ((0x0fffffffu - raw28) + 1u);
	int64_t ua = ((int64_t)mag * unit_iavg_na) / 1000;

	return charging ? (int32_t)ua : -(int32_t)ua;
}

static inline int32_t
klee_mt6375_cv_reg_to_mv(uint8_t reg_vchg)
{
	return 3900 + (int32_t)(reg_vchg & 0x7fu) * 10;
}

static inline int
klee_mt6375_ic_stat_to_psy_status(uint8_t chg_stat, bool external)
{
	if (!external) {
		return KLEE_PSY_STATUS_DISCHARGING;
	}
	switch (chg_stat & 0x0fu) {
	case KLEE_MT6375_CHG_STAT_OTG:
		return KLEE_PSY_STATUS_DISCHARGING;
	case KLEE_MT6375_CHG_STAT_TRICKLE:
	case KLEE_MT6375_CHG_STAT_PRE:
	case KLEE_MT6375_CHG_STAT_FAST:
	case KLEE_MT6375_CHG_STAT_EOC:
	case KLEE_MT6375_CHG_STAT_BKGND:
		return KLEE_PSY_STATUS_CHARGING;
	case KLEE_MT6375_CHG_STAT_DONE:
		return KLEE_PSY_STATUS_FULL;
	default:
		return KLEE_PSY_STATUS_NOT_CHARGING;
	}
}

static inline int
klee_mt6375_port_stat_to_usb_type(uint8_t bc12_stat)
{
	switch (bc12_stat & 0x0fu) {
	case KLEE_MT6375_PORT_SDP:
		return KLEE_PSY_USB_TYPE_SDP;
	case KLEE_MT6375_PORT_CDP:
		return KLEE_PSY_USB_TYPE_CDP;
	case KLEE_MT6375_PORT_DCP:
	case KLEE_MT6375_PORT_APPLE_10W:
	case KLEE_MT6375_PORT_APPLE_5W:
	case KLEE_MT6375_PORT_APPLE_12W:
	case KLEE_MT6375_PORT_SAMSUNG:
		return KLEE_PSY_USB_TYPE_DCP;
	default:
		return KLEE_PSY_USB_TYPE_UNKNOWN;
	}
}

/* Snapshot of read-only MT6375 telemetry fields. */
struct klee_mt6375_sample {
	bool have_chg;          /* bank 0x01 (0x34) read succeeded */
	bool have_gauge;        /* bank 0x02/0x04 read succeeded */
	bool present;
	bool external;          /* F_ST_PWR_RDY (0x1E0 bit 0) */
	uint8_t chg_top1;       /* 0x120 */
	uint8_t chg_vchg;       /* 0x125 */
	uint8_t chg_ichg;       /* 0x126 */
	uint8_t chg_stat;       /* 0x134 [3:0] */
	uint8_t bc12_stat;      /* 0x151 [3:0] */
	uint8_t chg_stat0;      /* 0x1E0 */
	int32_t vbat_mv;        /* -1 if unavailable */
	int32_t vbus_mv;        /* -1 (needs external AUXADC channel) */
	int32_t ibat_ua;        /* > 0 charging, < 0 discharging */
	int32_t soc_percent;    /* -1 if invalid/unavailable */
	int32_t temp_c_hundredths; /* -27300 if unavailable */
};

/*
 * Convert a read-only MT6375 sample into Darwin's struct darwin_battery_state using
 * battery_core.h's OCV helper (note: bat_ocv_table[] targets 4.40-4.45 V cells; klee CV is 4510 mV).
 * Reports through darwin_battery_report(), which holds battery_report_lock, updates sysctls,
 * computes time-to-empty/full, and calls DarwinBatteryReport() (BoardBattery.cpp / HakiosBatteryReport).
 */
static inline void
klee_mt6375_sample_to_darwin(const struct klee_mt6375_sample *s,
    struct darwin_battery_state *out)
{
	int32_t discharge_ma = -(s->ibat_ua / 1000);
	int32_t tenths;
	int psy_status;

	memset(out, 0, sizeof(*out));
	if (discharge_ma < -BAT_MOST_MA || discharge_ma > BAT_MOST_MA) {
		discharge_ma = 0;
	}
	tenths = bat_estimate_tenths(s->soc_percent, s->soc_percent < 0, s->vbat_mv, discharge_ma);
	if (tenths < 0) {
		tenths = 0;
	} else if (tenths > 1000) {
		tenths = 1000;
	}
	psy_status = klee_mt6375_ic_stat_to_psy_status(s->chg_stat, s->external);

	out->percent_hundredths = tenths * 10;
	out->voltage_uv = s->vbat_mv > 0 ? s->vbat_mv * 1000 : 0;
	out->current_ua = s->ibat_ua;           /* > 0 charging in Darwin */
	out->temperature_hundredths = s->temp_c_hundredths;
	out->present = s->present ? 1 : 0;
	out->external = s->external ? 1 : 0;
	out->status = psy_status;
	out->design_uah = KLEE_MT6375_DESIGN_UAH;
	out->full_uah = KLEE_MT6375_DESIGN_UAH; /* learned FCC not yet read */
	out->charge_uah = (int32_t)(((int64_t)KLEE_MT6375_DESIGN_UAH * out->percent_hundredths) / 10000);
	out->usb_type = klee_mt6375_port_stat_to_usb_type(s->bc12_stat);
	out->usb_voltage_uv = s->vbus_mv > 0 ? s->vbus_mv * 1000 : 0;
}

/* Snapshot of read-only TI BQ28Z610 fuel-gauge telemetry. */
struct klee_bq28z610_sample {
	bool valid;
	int32_t voltage_mv;
	int32_t current_ma;         /* > 0 charging, < 0 discharging (raw TI SBS) */
	int32_t soc_percent;
	int32_t rm_mah;
	int32_t fcc_mah;
	int32_t temp_c_hundredths;  /* 0.01 C */
};

static inline uint16_t
klee_bq28z610_le16(const uint8_t b[2])
{
	return (uint16_t)((uint16_t)b[0] | ((uint16_t)b[1] << 8));
}

/* Matches bq28z610.c:812 (tbat - 2730 in 0.1 C units), scaled to 0.01 C. */
static inline int32_t
klee_bq28z610_temp_c_hundredths(uint16_t raw_deci_k)
{
	return ((int32_t)raw_deci_k - 2730) * 10;
}

static inline bool
klee_bq28z610_sample_valid(const struct klee_bq28z610_sample *g)
{
	return g != NULL &&
	    g->voltage_mv >= 2500 && g->voltage_mv <= 5000 &&
	    g->soc_percent >= 0 && g->soc_percent <= 100 &&
	    g->temp_c_hundredths >= -2000 && g->temp_c_hundredths <= 8000;
}

static inline int
klee_bq28z610_read_word(const struct klee_i2c_bus *bus, uint8_t reg, uint16_t *out)
{
	uint8_t tx = reg;
	uint8_t rx[2];
	int rc = klee_i2c_wrrd_polled(bus, KLEE_BQ28Z610_SLAVE_ADDR, &tx, 1u, rx, 2u);

	if (rc == 0) {
		*out = klee_bq28z610_le16(rx);
	}
	return rc;
}

/* Strictly read-only BQ28Z610 telemetry read (zero writes to slave 0x55). */
static inline int
klee_bq28z610_read_sample(const struct klee_i2c_bus *bus, struct klee_bq28z610_sample *out)
{
	uint16_t temp_raw = 0, volt_raw = 0, curr_raw = 0;
	uint16_t rm_raw = 0, fcc_raw = 0, soc_raw = 0;
	int rc;

	memset(out, 0, sizeof(*out));
	if ((rc = klee_bq28z610_read_word(bus, KLEE_BQ28Z610_REG_VOLT, &volt_raw)) != 0 ||
	    (rc = klee_bq28z610_read_word(bus, KLEE_BQ28Z610_REG_TEMP, &temp_raw)) != 0 ||
	    (rc = klee_bq28z610_read_word(bus, KLEE_BQ28Z610_REG_CURR, &curr_raw)) != 0 ||
	    (rc = klee_bq28z610_read_word(bus, KLEE_BQ28Z610_REG_SOC, &soc_raw)) != 0 ||
	    (rc = klee_bq28z610_read_word(bus, KLEE_BQ28Z610_REG_RM, &rm_raw)) != 0 ||
	    (rc = klee_bq28z610_read_word(bus, KLEE_BQ28Z610_REG_FCC, &fcc_raw)) != 0) {
		return rc;
	}

	out->voltage_mv = (int32_t)volt_raw;
	out->temp_c_hundredths = klee_bq28z610_temp_c_hundredths(temp_raw);
	/* bq28z610.c:996 negates raw for Linux; Darwin expects >0 charging, <0 discharging. */
	out->current_ma = (int32_t)(int16_t)curr_raw;
	out->soc_percent = (int32_t)soc_raw;
	out->rm_mah = (int32_t)rm_raw;
	out->fcc_mah = (int32_t)fcc_raw;
	out->valid = klee_bq28z610_sample_valid(out);
	return out->valid ? 0 : -ERANGE;
}

static inline void
klee_bq28z610_sample_to_darwin(const struct klee_bq28z610_sample *g,
    const struct klee_mt6375_sample *chg, struct darwin_battery_state *out)
{
	int32_t full_uah = (g->fcc_mah > 0 && g->fcc_mah <= 15000) ?
	    (g->fcc_mah * 1000) : KLEE_MT6375_DESIGN_UAH;
	int32_t chg_uah = (g->rm_mah >= 0 && g->rm_mah <= 15000) ?
	    (g->rm_mah * 1000) :
	    (int32_t)(((int64_t)full_uah * g->soc_percent) / 100);

	memset(out, 0, sizeof(*out));
	out->percent_hundredths = g->soc_percent * 100;
	out->voltage_uv = g->voltage_mv * 1000;
	out->current_ua = g->current_ma * 1000;
	out->temperature_hundredths = g->temp_c_hundredths;
	out->present = 1;
	out->design_uah = KLEE_MT6375_DESIGN_UAH;
	out->full_uah = full_uah;
	out->charge_uah = chg_uah;
	if (chg != NULL && chg->have_chg) {
		out->external = chg->external ? 1 : 0;
		out->status = klee_mt6375_ic_stat_to_psy_status(chg->chg_stat, chg->external);
		out->usb_type = klee_mt6375_port_stat_to_usb_type(chg->bc12_stat);
	} else {
		out->external = g->current_ma > 0 ? 1 : 0;
		out->status = g->current_ma > 0 ? KLEE_PSY_STATUS_CHARGING :
		    (g->soc_percent >= 100 ? KLEE_PSY_STATUS_FULL : KLEE_PSY_STATUS_DISCHARGING);
		out->usb_type = KLEE_PSY_USB_TYPE_UNKNOWN;
	}
}

/*
 * Strictly read-only MT6899 MT6375 + BQ28Z610 probe & conditional single report.
 * Gated by boot-arg `klee_batt=1` (default 0). Zero writes to MT6375 or BQ28Z610!
 */
static inline void
darwin_mt6899_mt6375_battery_probe(void)
{
	uint32_t level = 0;
	struct klee_i2c_bus bus, fg_bus;
	struct klee_mt6375_sample s;
	struct klee_bq28z610_sample fg;
	uint8_t buf[2];
	uint8_t adc_cfg1 = 0;
	uint16_t vbat_raw = 0;

	if (darwin_board()->soc == NULL || strcmp(darwin_board()->soc, "mt6899") != 0) {
		return;
	}
	if (!PE_parse_boot_argn("klee_batt", &level, sizeof(level)) || level == 0) {
		return;
	}

	memset(&bus, 0, sizeof(bus));
	memset(&fg_bus, 0, sizeof(fg_bus));
	memset(&s, 0, sizeof(s));
	memset(&fg, 0, sizeof(fg));
	s.present = true;
	s.vbat_mv = -1;
	s.vbus_mv = -1;
	s.soc_percent = -1;
	s.temp_c_hundredths = -27300;   /* external NTC AUXADC channel TBD */

	bus.base = ml_io_map((vm_offset_t)KLEE_MT6375_I2C_BASE_PHYS,
	    (vm_size_t)KLEE_MT6375_I2C_SIZE);
	bus.ch_offset = 0;
	bus.slave_addr_v1 = true;       /* mt6897/mt6989/mt6991 default (verify live) */

	if (bus.base == 0) {
		darwin_say("klee-batt: failed to map i2c@%#llx\n", KLEE_MT6375_I2C_BASE_PHYS);
		return;
	}

	uint32_t timing, io_cfg;

	/* Validate TIMING first before touching the other 5 I2C registers. */
	timing = klee_i2c_rd32(&bus, KLEE_I2C_OFF_TIMING);
	if (timing == 0u || timing == 0xffffffffu) {
		darwin_say("klee-batt: i2c@%#llx TIMING=%#x (clock-gated, uninit, or bus fault); aborting\n",
		    KLEE_MT6375_I2C_BASE_PHYS, timing);
		return;
	}

	io_cfg = klee_i2c_rd32(&bus, KLEE_I2C_OFF_IO_CONFIG);
	darwin_say("klee-batt: i2c@%#llx TIMING=%#x CTRL=%#x IO=%#x FIFO=%#x STAT=%#x DBG=%#x\n",
	    KLEE_MT6375_I2C_BASE_PHYS, timing,
	    klee_i2c_rd32(&bus, KLEE_I2C_OFF_CONTROL),
	    io_cfg,
	    klee_i2c_rd32(&bus, KLEE_I2C_OFF_FIFO_STAT),
	    klee_i2c_rd32(&bus, KLEE_I2C_OFF_INTR_STAT),
	    klee_i2c_rd32(&bus, KLEE_I2C_OFF_DEBUGSTAT));

	/* Read-only charger bank (0x01) at DT-confirmed slave 0x34. */
	if (klee_mt6375_read_regs(&bus, KLEE_MT6375_SLAVE_ADDR,
	    KLEE_MT6375_REG_CHG_TOP1, false, &s.chg_top1, 1) == 0 &&
	    klee_mt6375_read_regs(&bus, KLEE_MT6375_SLAVE_ADDR,
	    KLEE_MT6375_REG_CHG_VCHG, false, &s.chg_vchg, 1) == 0 &&
	    klee_mt6375_read_regs(&bus, KLEE_MT6375_SLAVE_ADDR,
	    KLEE_MT6375_REG_CHG_ICHG, false, &s.chg_ichg, 1) == 0 &&
	    klee_mt6375_read_regs(&bus, KLEE_MT6375_SLAVE_ADDR,
	    KLEE_MT6375_REG_CHG_STAT, false, &s.chg_stat, 1) == 0 &&
	    klee_mt6375_read_regs(&bus, KLEE_MT6375_SLAVE_ADDR,
	    KLEE_MT6375_REG_BC12_STAT, false, &s.bc12_stat, 1) == 0 &&
	    klee_mt6375_read_regs(&bus, KLEE_MT6375_SLAVE_ADDR,
	    KLEE_MT6375_REG_CHG_STAT0, false, &s.chg_stat0, 1) == 0) {
		s.have_chg = true;
		s.external = (s.chg_stat0 & 0x01u) != 0;
		(void)klee_mt6375_read_regs(&bus, KLEE_MT6375_SLAVE_ADDR,
		    KLEE_MT6375_REG_ADC_CONFG1, false, &adc_cfg1, 1);
		if (klee_mt6375_read_stable(&bus, KLEE_MT6375_SLAVE_ADDR,
		    KLEE_MT6375_REG_VBAT_MON_RPT, false, buf, 2) == 0) {
			vbat_raw = (uint16_t)(((uint16_t)buf[0] << 8) | buf[1]);
			int32_t mv = klee_mt6375_vbat_mon_to_mv(vbat_raw);
			if (mv >= 2500 && mv <= 5000) {
				s.vbat_mv = mv;
			}
		}
		darwin_say("klee-batt: mt6375@%#x top1=%#x cv=%dmV ichg_raw=%#x chg_stat=%u bc12=%u "
		    "stat0=%#x ext=%d io_cfg=%#x adc_cfg1=%#x vbat_raw=%#x vbat_mon=%dmV\n",
		    KLEE_MT6375_SLAVE_ADDR, s.chg_top1, klee_mt6375_cv_reg_to_mv(s.chg_vchg),
		    s.chg_ichg, s.chg_stat & 0x0fu, s.bc12_stat & 0x0fu,
		    s.chg_stat0, s.external ? 1 : 0, io_cfg, adc_cfg1, vbat_raw, s.vbat_mv);
	} else {
		darwin_say("klee-batt: mt6375@%#x bank-1 read failed (check ch_offset/slave_addr_v1/framing)\n",
		    KLEE_MT6375_SLAVE_ADDR);
	}

	/*
	 * Strictly read-only TI BQ28Z610 (0x55) probe on candidate i2c1@0x11d01000.
	 * Calls darwin_battery_report() ONLY if all readings pass sanity bounds
	 * (vbat 2500..5000 mV, soc 0..100%, temp -20..80 C).
	 */
	fg_bus.base = ml_io_map((vm_offset_t)KLEE_BQ28Z610_I2C_PHYS,
	    (vm_size_t)KLEE_BQ28Z610_I2C_SIZE);
	fg_bus.ch_offset = 0;
	fg_bus.slave_addr_v1 = true;

	if (fg_bus.base == 0) {
		darwin_say("klee-batt: failed to map fg i2c@%#llx\n", KLEE_BQ28Z610_I2C_PHYS);
		return;
	}
	timing = klee_i2c_rd32(&fg_bus, KLEE_I2C_OFF_TIMING);
	if (timing == 0u || timing == 0xffffffffu) {
		darwin_say("klee-batt: fg i2c@%#llx TIMING=%#x (not ready); log-only fallback\n",
		    KLEE_BQ28Z610_I2C_PHYS, timing);
		return;
	}
	darwin_say("klee-batt: fg i2c@%#llx TIMING=%#x CTRL=%#x IO=%#x FIFO=%#x STAT=%#x DBG=%#x\n",
	    KLEE_BQ28Z610_I2C_PHYS, timing,
	    klee_i2c_rd32(&fg_bus, KLEE_I2C_OFF_CONTROL),
	    klee_i2c_rd32(&fg_bus, KLEE_I2C_OFF_IO_CONFIG),
	    klee_i2c_rd32(&fg_bus, KLEE_I2C_OFF_FIFO_STAT),
	    klee_i2c_rd32(&fg_bus, KLEE_I2C_OFF_INTR_STAT),
	    klee_i2c_rd32(&fg_bus, KLEE_I2C_OFF_DEBUGSTAT));

	{
		int rc = klee_bq28z610_read_sample(&fg_bus, &fg);
		darwin_say("klee-batt: bq28z610@%#x rc=%d valid=%d vbat=%dmV curr=%dmA "
		    "soc=%d%% rm=%dmAh fcc=%dmAh temp=%d.%02dC\n",
		    KLEE_BQ28Z610_SLAVE_ADDR, rc, fg.valid ? 1 : 0,
		    fg.voltage_mv, fg.current_ma, fg.soc_percent,
		    fg.rm_mah, fg.fcc_mah,
		    fg.temp_c_hundredths / 100,
		    (fg.temp_c_hundredths < 0 ? -fg.temp_c_hundredths : fg.temp_c_hundredths) % 100);
		if (rc == 0 && fg.valid) {
			struct darwin_battery_state ds;
			klee_bq28z610_sample_to_darwin(&fg, &s, &ds);
			darwin_battery_report(&ds);
			darwin_say("klee-batt: reported live bq28z610 telemetry to darwin_battery_report\n");
		} else {
			darwin_say("klee-batt: bq28z610 unavailable/invalid; log-only fallback "
			    "(not calling darwin_battery_report)\n");
		}
	}
}

/* Strictly read-only driver: quiesce is a safe no-op. */
static inline void __attribute__((unused))
darwin_mt6899_battery_quiesce(void)
{
}

#endif /* _DARWIN_MT6899_MT6375_BATTERY_H */
