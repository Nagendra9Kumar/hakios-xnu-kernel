/*
 * Read-only MediaTek MT6899 (POCO X8 Pro / klee) thermal telemetry header.
 *
 * Verified against official klee MiCode sources:
 *   - refs-micode/MTK_kernel_device_modules/drivers/thermal/mediatek/thermal_interface.h
 *   - refs-micode/MTK_kernel_device_modules/drivers/thermal/mediatek/thermal_interface.c
 *   - refs-micode/MTK_kernel_device_modules/drivers/thermal/mediatek/thermal_trace.c
 *   - refs-micode/MTK_kernel_device_modules/drivers/thermal/mediatek/thermal_trace_local.h
 *   - refs-micode/MTK_kernel_device_modules/drivers/thermal/mediatek/soc_temp_lvts.h
 *   - refs-micode/MTK_kernel_device_modules/drivers/thermal/mediatek/soc_temp_lvts.c
 *   - hakios-klee/docs/device-proc-iomem-full.txt
 *
 * Reuses arithmetic and conventions from:
 *   - xnu-12377-darwin/bsd/dev/board/thermal_core.h (th_hottest, th_next_step, TH_NONE,
 *     TH_PLAUSIBLE_LOW/HIGH, tenths of degree Celsius)
 *   - xnu-12377-darwin/bsd/dev/board/thermal.c ("tl: h" format, hold-on-silence policy)
 *
 * Boot-arg gating (OFF by default -- zero MMIO reads/writes unless explicitly enabled):
 *   klee_thermal=0   disabled (default)
 *   klee_thermal=1   strictly read-only therm_sram / therm_cputcm probe + optional poll
 *
 * STRICTLY READ-ONLY:
 *   This header performs ZERO writes to therm_sram (0x00114000), therm_cputcm (0x0c0dcf50),
 *   LVTS controllers, or any cooling/TTJ/power-budget/emulator register.
 *
 * UNRESOLVED ITEMS (must be verified on live klee hardware before enabling policy action):
 *   1. Cold-boot SRAM producer: soc_temp_lvts.c does NOT populate therm_sram temperature
 *      slots (it only writes debug words at 0x0E0/0x120/0x0EC on stage-3 HW reboot IRQ) and
 *      lvts_probe() does NOT call device_enable_and_init_v6() or init_controller_v5().
 *      Whether ATF / LK / SSPM / MCUPM already populates therm_sram / therm_cputcm before
 *      XNU boots (or whether SRAM is zero/blank without Linux thermal firmware handoff)
 *      MUST be probed live with klee_thermal=1.
 *   2. therm_sram vs therm_cputcm selection: Linux therm_intf_probe() writes 1 to
 *      therm_sram + TCM_BUF_OFFSET (0x0C8) when therm_cputcm is present in DT. XNU does
 *      NOT write 0x0C8; we read it read-only and fall back to therm_sram if 0 or blank.
 *      (Note: vendor thermal_trace.c line 203 mistakenly reads cputcm+0xC8 while line 328
 *      reads csram+0xC8; thermal_interface.c line 2563 confirms csram+0xC8 is authoritative.)
 *   3. UTC_COUNT semantics: thermal_interface.h defines UTC_COUNT_OFFSET (0x27C) and
 *      UTC_COUNT_TCM_OFFSET (0x134), and thermal_interface.c exposes utc_count_show,
 *      but the vendor kernel source does NOT show what writes it or its tick cadence.
 *      We treat changes in UTC_COUNT as an advisory liveness signal only when it holds a
 *      non-zero, non-sentinel value.
 *   4. LVTS domain-to-base mapping: /proc/iomem lists 4 LVTS 4 KiB windows (0x10315000,
 *      0x10316000, 0x13ff0000, 0x19004000), matching mt6899_lvts_domain (AP, MCU, APU,
 *      GPU), but the MT6899 DT is not present in refs-micode to confirm window ordering.
 *   5. APU mailbox window: thermal_interface.h defines APU_MBOX_TEMP_OFFSET (0x708) in a
 *      separate apu_mbox MMIO region (outside 1 KiB therm_sram). Its physical address is
 *      not listed in device-proc-iomem-full.txt; we read APU_TEMP_OFFSET (0x190) from
 *      therm_sram instead (matching thermal_interface.c line 1091 fallback).
 *   6. CPU core/cluster mapping: Android thermal zones show cpu-little-core0..3,
 *      cpu-medium-core4..6, cpu-big-core7, cpu-dsu0..3. Confirm CPU0..7 ordering in
 *      therm_sram/therm_cputcm matches cores 0..7 and CPU_MAX_TEMP_OFFSET (+0/+4/+8)
 *      corresponds to LL/BL/B (little/medium/big).
 *   7. NTC / PMIC / board zones: thermal-ntc1/2/3 (0x1cc00554/58/5c) and pmic_temp
 *      require MT6685 TIA/AUXADC calibration data from DT/efuse; not read here.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Notice: register layout, SRAM/CPUTCM offsets, and sentinel constants are derived from
 * official klee MiCode GPL-2.0 Linux sources listed above.
 */
#ifndef _DARWIN_MT6899_THERMAL_H
#define _DARWIN_MT6899_THERMAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef MT6899_THERMAL_HOST_TEST
#include <stdio.h>
#include <string.h>
#else
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "board.h"
#include "kernel.h"
#include "log.h"
#include "time.h"
#endif

#include "thermal_core.h"

/* --------------------------------------------------------------------------
 * klee / MT6899 physical windows (hakios-klee/docs/device-proc-iomem-full.txt)
 * -------------------------------------------------------------------------- */
#define KLEE_THERM_SRAM_PHYS                0x00114000ULL   /* 114000.therm-intf therm_sram */
#define KLEE_THERM_SRAM_SIZE                0x400u          /* 0x00114000..0x001143ff (1 KiB) */

#define KLEE_THERM_CPUTCM_PHYS              0x0c0dcf50ULL   /* 114000.therm-intf therm_cputcm */
#define KLEE_THERM_CPUTCM_SIZE              0x400u          /* 0x0c0dcf50..0x0c0dd34f (1 KiB) */
/*
 * NOTE: KLEE_THERM_CPUTCM_PHYS (0x0c0dcf50) is NOT 4 KiB page-aligned (page offset 0xf50,
 * spans two 4 KiB pages 0x0c0dc000..0x0c0ddfff). Mapping it requires post-KMEM ml_io_map(),
 * which returns the page-aligned mapping plus the sub-page offset.
 */

/* Reference-only LVTS & NTC windows from /proc/iomem (NOT accessed by read-only SRAM driver) */
#define KLEE_LVTS_WIN0_PHYS                 0x10315000ULL
#define KLEE_LVTS_WIN1_PHYS                 0x10316000ULL
#define KLEE_LVTS_WIN2_PHYS                 0x13ff0000ULL
#define KLEE_LVTS_WIN3_PHYS                 0x19004000ULL
#define KLEE_LVTS_WIN_SIZE                  0x1000u
#define KLEE_THERM_NTC1_PHYS                0x1cc00554ULL
#define KLEE_THERM_NTC2_PHYS                0x1cc00558ULL
#define KLEE_THERM_NTC3_PHYS                0x1cc0055cULL

/* --------------------------------------------------------------------------
 * Verified therm_sram offsets (thermal_interface.h:9-56, thermal_trace_local.h:9-40)
 * All words are 32-bit little-endian; temperatures are signed int32_t in milli-Celsius (mC).
 * -------------------------------------------------------------------------- */
#define KLEE_TH_SRAM_CPU_TEMP               0x000u  /* 8 x s32 mC (0x000..0x01F) */
#define KLEE_TH_SRAM_CPU_HEADROOM           0x020u  /* 8 x s32 */
#define KLEE_TH_SRAM_CPU_HEADROOM_RATIO     0x040u  /* 8 x u32 */
#define KLEE_TH_SRAM_CPU_PREDICT_TEMP       0x060u  /* 8 x s32 mC */
#define KLEE_TH_SRAM_AP_NTC_HEADROOM        0x080u  /* s32 */
#define KLEE_TH_SRAM_TPCB                   0x084u  /* s32 mC */
#define KLEE_TH_SRAM_TARGET_TPCB            0x088u  /* s32 mC */
#define KLEE_TH_SRAM_SPORTS_MODE            0x090u  /* s32 */
#define KLEE_TH_SRAM_VTSKIN                 0x094u  /* s32 mC */
#define KLEE_TH_SRAM_DSU_AVG_TEMP           0x098u  /* s32 mC */
#define KLEE_TH_SRAM_CG_POLICY_MODE         0x09Cu  /* s32 */
#define KLEE_TH_SRAM_DSU_CEILING_FREQ       0x0C4u  /* s32 KHz */
#define KLEE_TH_SRAM_TCM_BUF                0x0C8u  /* u32: 1 if Linux enabled therm_cputcm */
#define KLEE_TH_SRAM_TTJ                    0x100u  /* CPU/GPU/APU target Tj (3 x u32 mC) */
#define KLEE_TH_SRAM_POWER_BUDGET           0x110u  /* CPU/GPU/APU power budget (3 x u32) */
#define KLEE_TH_SRAM_CPU_MIN_OPP_HINT       0x120u  /* 3 clusters (LL/BL/B) */
#define KLEE_TH_SRAM_GPU_ST0_FREQ           0x15Cu  /* 6 x s32 KHz */
#define KLEE_TH_SRAM_GPU_TEMP               0x180u  /* s32 mC */
#define KLEE_TH_SRAM_GPU_LIMIT_FREQ         0x184u  /* u32 KHz */
#define KLEE_TH_SRAM_GPU_CUR_FREQ           0x188u  /* u32 KHz */
#define KLEE_TH_SRAM_APU_TEMP               0x190u  /* s32 mC (fallback when no apu_mbox) */
#define KLEE_TH_SRAM_APU_LIMIT_OPP          0x194u  /* s32 */
#define KLEE_TH_SRAM_APU_CUR_OPP            0x198u  /* s32 */
#define KLEE_TH_SRAM_EMUL_TEMP              0x1B0u  /* cpu/gpu/apu/vcore (4 x s32 mC) */
#define KLEE_TH_SRAM_CPU_LIMIT_FREQ         0x200u  /* 3 clusters (LL/BL/B), u32 KHz */
#define KLEE_TH_SRAM_CPU_CUR_FREQ           0x210u  /* 3 clusters (LL/BL/B), u32 KHz */
#define KLEE_TH_SRAM_CPU_MAX_TEMP           0x220u  /* 3 clusters (LL/BL/B), s32 mC */
#define KLEE_TH_SRAM_CPU_LIMIT_OPP          0x260u  /* 3 clusters (LL/BL/B), s32 */
#define KLEE_TH_SRAM_UTC_COUNT              0x27Cu  /* u32/s32 counter (cadence unresolved) */
#define KLEE_TH_SRAM_INFOB                  0x2C4u  /* s32 */
#define KLEE_TH_SRAM_COLD_INT_EN            0x398u  /* u32 */
#define KLEE_TH_SRAM_REBOOT_TEMP            0x39Cu  /* s32 mC */
#define KLEE_TH_SRAM_GPU_COOLER_BASE        0x3A0u
#define KLEE_TH_SRAM_CPU_COOLER_BASE        0x3D0u  /* 12 x u32 (0x3D0..0x3FF) */

/* --------------------------------------------------------------------------
 * Verified therm_cputcm offsets (thermal_interface.h:67-118, thermal_trace_local.h:49-65)
 * -------------------------------------------------------------------------- */
#define KLEE_TH_TCM_CPU_TEMP                0x000u  /* 8 x s32 mC (0x000..0x01F) */
#define KLEE_TH_TCM_CPU_HEADROOM            0x020u  /* 8 x s32 */
#define KLEE_TH_TCM_CPU_PREDICT_TEMP        0x060u  /* 8 x s32 mC */
#define KLEE_TH_TCM_TPCB                    0x084u  /* s32 mC */
#define KLEE_TH_TCM_TARGET_TPCB             0x088u  /* s32 mC */
#define KLEE_TH_TCM_VTSKIN                  0x094u  /* s32 mC */
#define KLEE_TH_TCM_DSU_AVG_TEMP            0x098u  /* s32 mC */
#define KLEE_TH_TCM_TTJ                     0x0A0u  /* CPU TTJ (s32 mC) */
#define KLEE_TH_TCM_POWER_BUDGET            0x0A4u  /* CPU PB */
#define KLEE_TH_TCM_CPU_MIN_OPP_HINT        0x0A8u  /* 3 clusters */
#define KLEE_TH_TCM_CPU_LIMIT_FREQ          0x0D4u  /* 3 clusters, u32 KHz */
#define KLEE_TH_TCM_CPU_CUR_FREQ            0x0E4u  /* 3 clusters, u32 KHz */
#define KLEE_TH_TCM_CPU_MAX_TEMP            0x0F4u  /* 3 clusters (LL/BL/B), s32 mC */
#define KLEE_TH_TCM_CPU_LIMIT_OPP           0x124u  /* 3 clusters, s32 */
#define KLEE_TH_TCM_UTC_COUNT               0x134u  /* u32/s32 counter */
#define KLEE_TH_TCM_MONITOR_TJ_LVTS         0x138u  /* LVTS1..16 (0x138..0x177) */
#define KLEE_TH_TCM_MONITOR_TJ_CORE         0x188u  /* CORE0..7 (0x188..0x1A7) */
#define KLEE_TH_TCM_DSU_CEILING_FREQ        0x220u  /* s32 KHz */
#define KLEE_TH_TCM_ABNORMAL_TEMP           0x23Cu  /* u32 */

/* Compile-time bounds checks against 1 KiB window size */
_Static_assert(KLEE_TH_SRAM_CPU_TEMP + 8u * 4u <= KLEE_TH_SRAM_CPU_HEADROOM, "CPU temp overlaps headroom");
_Static_assert(KLEE_TH_SRAM_CPU_COOLER_BASE + 12u * 4u <= KLEE_THERM_SRAM_SIZE, "SRAM cooler OOB");
_Static_assert(KLEE_TH_SRAM_UTC_COUNT + 4u <= KLEE_THERM_SRAM_SIZE, "SRAM UTC_COUNT OOB");
_Static_assert(KLEE_TH_TCM_ABNORMAL_TEMP + 4u <= KLEE_THERM_CPUTCM_SIZE, "TCM abnormal temp OOB");
_Static_assert(KLEE_TH_TCM_MONITOR_TJ_CORE + 8u * 4u <= KLEE_THERM_CPUTCM_SIZE, "TCM monitor core OOB");

/* --------------------------------------------------------------------------
 * Units, sentinels, and thresholds (verified from vendor sources + thermal_core.h)
 * -------------------------------------------------------------------------- */
#define KLEE_TH_TEMP_INVALID_MC             (-274000)       /* Linux THERMAL_TEMP_INVALID; thermal_interface.c:2461 */
#define KLEE_TH_CSRAM_INIT_VAL              0x27bc86aaU     /* thermal_interface.c:44 */
#define KLEE_TH_ALL_ONES_U32                0xffffffffU

/* Plausible bounds aligned with thermal_core.h (-40.0 C .. +150.0 C) */
#define KLEE_TH_PLAUSIBLE_LOW_MC            (TH_PLAUSIBLE_LOW * 100)    /* -40000 mC */
#define KLEE_TH_PLAUSIBLE_HIGH_MC           (TH_PLAUSIBLE_HIGH * 100)   /* 150000 mC */

/* Reference MT6899 firmware thresholds */
#define KLEE_TH_DEFAULT_TTJ_MC              95000           /* thermal_interface.c:2641-2643 */
#define KLEE_TH_MIN_TTJ_MC                  63000           /* thermal_interface.c:2647 */
#define KLEE_TH_HW_REBOOT_MC                119000          /* soc_temp_lvts.c:7136 */

/* Default thermal.c policy in tenths of degree C */
#define KLEE_TH_DEFAULT_TRIP_TENTHS         700             /* 70.0 C */
#define KLEE_TH_DEFAULT_CLEAR_TENTHS        620             /* 62.0 C */
#define KLEE_TH_DEFAULT_CRITICAL_TENTHS     950             /* 95.0 C */
#define KLEE_TH_DEFAULT_POLL_MS             1000u
#define KLEE_TH_DEFAULT_STALE_MS            5000u
#define KLEE_TH_DEFAULT_MAX_CONSEC_INVALID  3u

/* Channel layout */
#define KLEE_TH_NUM_CPUS                    8u
#define KLEE_TH_NUM_CLUSTERS                3u              /* LL (0..3), BL (4..6), B (7) */

enum klee_therm_chan {
	KLEE_TH_CH_CPU0 = 0,
	KLEE_TH_CH_CPU1,
	KLEE_TH_CH_CPU2,
	KLEE_TH_CH_CPU3,
	KLEE_TH_CH_CPU4,
	KLEE_TH_CH_CPU5,
	KLEE_TH_CH_CPU6,
	KLEE_TH_CH_CPU7,
	KLEE_TH_CH_CPU_MAX_LL,
	KLEE_TH_CH_CPU_MAX_BL,
	KLEE_TH_CH_CPU_MAX_B,
	KLEE_TH_CH_DSU_AVG,
	KLEE_TH_CH_GPU,
	KLEE_TH_CH_APU,
	KLEE_TH_CH_TPCB,
	KLEE_TH_CH_VTSKIN,
	KLEE_TH_CH_COUNT
};

enum klee_therm_status {
	KLEE_TH_OK = 0,
	KLEE_TH_ERR_ARGS = -1,
	KLEE_TH_ERR_BLANK = -2,         /* all temperature words are 0, 0xFF, CSRAM_INIT_VAL, or -274000 */
	KLEE_TH_ERR_NO_VALID = -3,      /* non-blank buffer, but no plausible channel reading */
	KLEE_TH_ERR_STALE = -4,         /* heartbeat unchanged past stale_timeout_ms */
};

struct klee_therm_snapshot {
	bool from_cputcm;
	bool cputcm_blank;                              /* TCM_BUF=1 was set, but TCM temp words were blank */
	uint32_t tcm_buf_flag;                          /* therm_sram[0x0C8] */
	uint32_t utc_count;                             /* therm_sram[0x27C] or cputcm[0x134] */
	bool utc_valid;                                 /* non-zero, non-0xFF, non-CSRAM_INIT_VAL */

	/* Raw 32-bit words (for blank/sentinel diagnostics) */
	uint32_t raw_cpu_mc[KLEE_TH_NUM_CPUS];
	uint32_t raw_cpu_max_mc[KLEE_TH_NUM_CLUSTERS];
	uint32_t raw_dsu_mc;
	uint32_t raw_gpu_mc;
	uint32_t raw_apu_mc;
	uint32_t raw_tpcb_mc;
	uint32_t raw_vtskin_mc;

	/* Auxiliary telemetry (KHz / OPP) */
	uint32_t cpu_limit_freq_khz[KLEE_TH_NUM_CLUSTERS];
	uint32_t cpu_cur_freq_khz[KLEE_TH_NUM_CLUSTERS];
	int32_t cpu_limit_opp[KLEE_TH_NUM_CLUSTERS];
	uint32_t gpu_limit_freq_khz;
	uint32_t gpu_cur_freq_khz;
	int32_t apu_limit_opp;
	int32_t apu_cur_opp;

	/* Validated readings in tenths of a degree C (TH_NONE when invalid) */
	int32_t tenths[KLEE_TH_CH_COUNT];
	uint32_t valid_mask;                            /* bit (1u << enum klee_therm_chan) */
	uint32_t valid_count;
	bool is_blank;
	int status;                                     /* enum klee_therm_status */
};

struct klee_therm_state {
	struct th_policy policy;
	uint32_t step;
	uint32_t most;
	uint32_t answered_mask;                         /* channels that have returned a valid reading before */
	uint32_t silent_mask;                           /* previously-answered channels currently TH_NONE */
	int32_t last_hottest_tenths;
	uint32_t last_hottest_ch;

	/* Liveness / staleness tracking */
	bool have_utc;
	uint32_t last_utc;
	uint64_t last_utc_change_ms;
	uint32_t stale_timeout_ms;
	bool stale;

	/* Consecutive invalid/blank recovery tracking */
	uint32_t consec_invalid;
	uint32_t max_consec_invalid;
	bool faulted;
};

/* --------------------------------------------------------------------------
 * Pure-C helpers (shared between host unit tests and XNU kernel)
 * -------------------------------------------------------------------------- */
static inline bool
klee_th_word_is_sentinel(uint32_t raw)
{
	return raw == KLEE_TH_ALL_ONES_U32 ||
	    raw == KLEE_TH_CSRAM_INIT_VAL ||
	    (int32_t)raw == KLEE_TH_TEMP_INVALID_MC;
}

static inline bool
klee_th_is_opp_limited(int32_t opp)
{
	/* Matches thermal_interface.c:45 */
	return opp > 0 && (uint32_t)opp != KLEE_TH_CSRAM_INIT_VAL &&
	    (uint32_t)opp != KLEE_TH_ALL_ONES_U32;
}

static inline bool
klee_th_utc_is_valid(uint32_t utc)
{
	return utc != 0u && utc != KLEE_TH_ALL_ONES_U32 && utc != KLEE_TH_CSRAM_INIT_VAL;
}

/* Convert a raw signed 32-bit mC word to tenths of degree C, or TH_NONE if invalid/sentinel. */
static inline int32_t
klee_th_mc_word_to_tenths(uint32_t raw)
{
	int32_t mc;

	if (klee_th_word_is_sentinel(raw)) {
		return TH_NONE;
	}
	mc = (int32_t)raw;
	if (mc < KLEE_TH_PLAUSIBLE_LOW_MC || mc > KLEE_TH_PLAUSIBLE_HIGH_MC) {
		return TH_NONE;
	}
	/* Symmetric round-to-nearest hundredth-of-a-degree (100 mC = 1 tenth C) */
	if (mc >= 0) {
		return (mc + 50) / 100;
	}
	return -(((-mc) + 50) / 100);
}

/* Read a little-endian uint32_t from a bounded byte buffer. */
static inline bool
klee_th_buf_rd32(const uint8_t *buf, size_t len, uint32_t off, uint32_t *out)
{
	if (buf == NULL || out == NULL || off > len || (len - off) < 4u) {
		return false;
	}
	*out = (uint32_t)buf[off] |
	    ((uint32_t)buf[off + 1u] << 8) |
	    ((uint32_t)buf[off + 2u] << 16) |
	    ((uint32_t)buf[off + 3u] << 24);
	return true;
}

/*
 * True when every word in `words[0..n-1]` is either 0 or a sentinel (0xFFFFFFFF,
 * 0x27bc86aa, -274000). This rejects all-zero, all-sentinel, AND mixed zero+sentinel
 * unpopulated SRAM/TCM buffers so 0 is never misread as 0.0 C when no real reading exists.
 */
static inline bool
klee_th_words_all_blank(const uint32_t *words, unsigned n)
{
	if (words == NULL || n == 0u) {
		return true;
	}
	for (unsigned i = 0; i < n; i++) {
		if (words[i] != 0u && !klee_th_word_is_sentinel(words[i])) {
			return false;
		}
	}
	return true;
}

static inline bool
klee_th_temps_all_blank(const struct klee_therm_snapshot *s)
{
	uint32_t words[KLEE_TH_CH_COUNT];
	unsigned n = 0;

	for (unsigned i = 0; i < KLEE_TH_NUM_CPUS; i++) {
		words[n++] = s->raw_cpu_mc[i];
	}
	for (unsigned i = 0; i < KLEE_TH_NUM_CLUSTERS; i++) {
		words[n++] = s->raw_cpu_max_mc[i];
	}
	words[n++] = s->raw_dsu_mc;
	words[n++] = s->raw_gpu_mc;
	words[n++] = s->raw_apu_mc;
	words[n++] = s->raw_tpcb_mc;
	words[n++] = s->raw_vtskin_mc;

	return klee_th_words_all_blank(words, n);
}

static inline bool
klee_th_cpu_temps_all_blank(const struct klee_therm_snapshot *s)
{
	uint32_t words[KLEE_TH_NUM_CPUS + KLEE_TH_NUM_CLUSTERS + 3u];
	unsigned n = 0;

	for (unsigned i = 0; i < KLEE_TH_NUM_CPUS; i++) {
		words[n++] = s->raw_cpu_mc[i];
	}
	for (unsigned i = 0; i < KLEE_TH_NUM_CLUSTERS; i++) {
		words[n++] = s->raw_cpu_max_mc[i];
	}
	words[n++] = s->raw_dsu_mc;
	words[n++] = s->raw_tpcb_mc;
	words[n++] = s->raw_vtskin_mc;

	return klee_th_words_all_blank(words, n);
}

static inline void
klee_th_snapshot_init(struct klee_therm_snapshot *s)
{
	memset(s, 0, sizeof(*s));
	for (unsigned i = 0; i < KLEE_TH_CH_COUNT; i++) {
		s->tenths[i] = TH_NONE;
	}
	s->status = KLEE_TH_ERR_BLANK;
}

/*
 * Parse therm_sram (1 KiB) and optional therm_cputcm (1 KiB) byte snapshots.
 * Pure C, zero MMIO, safe for both host unit tests and kernel use.
 */
static inline int
klee_th_parse_buffers(const uint8_t *sram, size_t sram_len,
    const uint8_t *cputcm, size_t cputcm_len,
    bool prefer_cputcm, struct klee_therm_snapshot *out)
{
	bool use_tcm;

	if (out == NULL) {
		return KLEE_TH_ERR_ARGS;
	}
	klee_th_snapshot_init(out);

	if (sram == NULL || sram_len < KLEE_THERM_SRAM_SIZE) {
		out->status = KLEE_TH_ERR_ARGS;
		return out->status;
	}

	(void)klee_th_buf_rd32(sram, sram_len, KLEE_TH_SRAM_TCM_BUF, &out->tcm_buf_flag);
	use_tcm = (cputcm != NULL && cputcm_len >= KLEE_THERM_CPUTCM_SIZE) &&
	    (prefer_cputcm || out->tcm_buf_flag == 1u);

	/*
	 * CPU/DSU/CPU_MAX/UTC come from cputcm when active. Track cputcm blankness separately
	 * from therm_sram GPU/APU so a blank/sentinel TCM falls back cleanly to therm_sram
	 * for CPU temps even when GPU/APU in therm_sram hold valid readings.
	 */
	if (use_tcm) {
		out->from_cputcm = true;
		for (unsigned i = 0; i < KLEE_TH_NUM_CPUS; i++) {
			(void)klee_th_buf_rd32(cputcm, cputcm_len,
			    KLEE_TH_TCM_CPU_TEMP + i * 4u, &out->raw_cpu_mc[i]);
		}
		for (unsigned i = 0; i < KLEE_TH_NUM_CLUSTERS; i++) {
			uint32_t opp_raw = 0;

			(void)klee_th_buf_rd32(cputcm, cputcm_len,
			    KLEE_TH_TCM_CPU_MAX_TEMP + i * 4u, &out->raw_cpu_max_mc[i]);
			(void)klee_th_buf_rd32(cputcm, cputcm_len,
			    KLEE_TH_TCM_CPU_LIMIT_FREQ + i * 4u, &out->cpu_limit_freq_khz[i]);
			(void)klee_th_buf_rd32(cputcm, cputcm_len,
			    KLEE_TH_TCM_CPU_CUR_FREQ + i * 4u, &out->cpu_cur_freq_khz[i]);
			(void)klee_th_buf_rd32(cputcm, cputcm_len,
			    KLEE_TH_TCM_CPU_LIMIT_OPP + i * 4u, &opp_raw);
			out->cpu_limit_opp[i] = (int32_t)opp_raw;
		}
		(void)klee_th_buf_rd32(cputcm, cputcm_len, KLEE_TH_TCM_DSU_AVG_TEMP, &out->raw_dsu_mc);
		(void)klee_th_buf_rd32(cputcm, cputcm_len, KLEE_TH_TCM_TPCB, &out->raw_tpcb_mc);
		(void)klee_th_buf_rd32(cputcm, cputcm_len, KLEE_TH_TCM_VTSKIN, &out->raw_vtskin_mc);
		(void)klee_th_buf_rd32(cputcm, cputcm_len, KLEE_TH_TCM_UTC_COUNT, &out->utc_count);
		if (klee_th_cpu_temps_all_blank(out)) {
			out->cputcm_blank = true;
			out->from_cputcm = false;
			use_tcm = false;
		}
	}
	if (!use_tcm) {
		for (unsigned i = 0; i < KLEE_TH_NUM_CPUS; i++) {
			(void)klee_th_buf_rd32(sram, sram_len,
			    KLEE_TH_SRAM_CPU_TEMP + i * 4u, &out->raw_cpu_mc[i]);
		}
		for (unsigned i = 0; i < KLEE_TH_NUM_CLUSTERS; i++) {
			uint32_t opp_raw = 0;

			(void)klee_th_buf_rd32(sram, sram_len,
			    KLEE_TH_SRAM_CPU_MAX_TEMP + i * 4u, &out->raw_cpu_max_mc[i]);
			(void)klee_th_buf_rd32(sram, sram_len,
			    KLEE_TH_SRAM_CPU_LIMIT_FREQ + i * 4u, &out->cpu_limit_freq_khz[i]);
			(void)klee_th_buf_rd32(sram, sram_len,
			    KLEE_TH_SRAM_CPU_CUR_FREQ + i * 4u, &out->cpu_cur_freq_khz[i]);
			(void)klee_th_buf_rd32(sram, sram_len,
			    KLEE_TH_SRAM_CPU_LIMIT_OPP + i * 4u, &opp_raw);
			out->cpu_limit_opp[i] = (int32_t)opp_raw;
		}
		(void)klee_th_buf_rd32(sram, sram_len, KLEE_TH_SRAM_DSU_AVG_TEMP, &out->raw_dsu_mc);
		(void)klee_th_buf_rd32(sram, sram_len, KLEE_TH_SRAM_TPCB, &out->raw_tpcb_mc);
		(void)klee_th_buf_rd32(sram, sram_len, KLEE_TH_SRAM_VTSKIN, &out->raw_vtskin_mc);
		(void)klee_th_buf_rd32(sram, sram_len, KLEE_TH_SRAM_UTC_COUNT, &out->utc_count);
	}

	/* GPU & APU are always read from therm_sram (thermal_interface.c:1056, 1091 fallback). */
	{
		uint32_t apu_lim_raw = 0, apu_cur_raw = 0;

		(void)klee_th_buf_rd32(sram, sram_len, KLEE_TH_SRAM_GPU_TEMP, &out->raw_gpu_mc);
		(void)klee_th_buf_rd32(sram, sram_len, KLEE_TH_SRAM_GPU_LIMIT_FREQ, &out->gpu_limit_freq_khz);
		(void)klee_th_buf_rd32(sram, sram_len, KLEE_TH_SRAM_GPU_CUR_FREQ, &out->gpu_cur_freq_khz);
		(void)klee_th_buf_rd32(sram, sram_len, KLEE_TH_SRAM_APU_TEMP, &out->raw_apu_mc);
		(void)klee_th_buf_rd32(sram, sram_len, KLEE_TH_SRAM_APU_LIMIT_OPP, &apu_lim_raw);
		(void)klee_th_buf_rd32(sram, sram_len, KLEE_TH_SRAM_APU_CUR_OPP, &apu_cur_raw);
		out->apu_limit_opp = (int32_t)apu_lim_raw;
		out->apu_cur_opp = (int32_t)apu_cur_raw;
	}

	out->utc_valid = klee_th_utc_is_valid(out->utc_count);

	/* Reject completely blank (all-0 / all-0xFF / all-CSRAM_INIT_VAL / all-INVALID) buffers. */
	if (klee_th_temps_all_blank(out)) {
		out->is_blank = true;
		out->status = KLEE_TH_ERR_BLANK;
		return out->status;
	}

	/* Validate each channel individually. */
	for (unsigned i = 0; i < KLEE_TH_NUM_CPUS; i++) {
		out->tenths[KLEE_TH_CH_CPU0 + i] = klee_th_mc_word_to_tenths(out->raw_cpu_mc[i]);
	}
	for (unsigned i = 0; i < KLEE_TH_NUM_CLUSTERS; i++) {
		out->tenths[KLEE_TH_CH_CPU_MAX_LL + i] = klee_th_mc_word_to_tenths(out->raw_cpu_max_mc[i]);
	}
	out->tenths[KLEE_TH_CH_DSU_AVG] = klee_th_mc_word_to_tenths(out->raw_dsu_mc);
	out->tenths[KLEE_TH_CH_GPU] = klee_th_mc_word_to_tenths(out->raw_gpu_mc);
	out->tenths[KLEE_TH_CH_APU] = klee_th_mc_word_to_tenths(out->raw_apu_mc);
	out->tenths[KLEE_TH_CH_TPCB] = klee_th_mc_word_to_tenths(out->raw_tpcb_mc);
	out->tenths[KLEE_TH_CH_VTSKIN] = klee_th_mc_word_to_tenths(out->raw_vtskin_mc);

	for (unsigned i = 0; i < KLEE_TH_CH_COUNT; i++) {
		if (out->tenths[i] != TH_NONE) {
			out->valid_mask |= (1u << i);
			out->valid_count++;
		}
	}

	out->status = out->valid_count > 0u ? KLEE_TH_OK : KLEE_TH_ERR_NO_VALID;
	return out->status;
}

static inline void
klee_th_state_init(struct klee_therm_state *st, uint32_t most,
    const struct th_policy *policy, uint32_t stale_timeout_ms)
{
	memset(st, 0, sizeof(*st));
	if (policy != NULL) {
		st->policy = *policy;
	} else {
		st->policy.trip = KLEE_TH_DEFAULT_TRIP_TENTHS;
		st->policy.clear = KLEE_TH_DEFAULT_CLEAR_TENTHS;
		st->policy.critical = KLEE_TH_DEFAULT_CRITICAL_TENTHS;
	}
	st->most = most;
	st->last_hottest_tenths = TH_NONE;
	st->stale_timeout_ms = stale_timeout_ms ? stale_timeout_ms : KLEE_TH_DEFAULT_STALE_MS;
	st->max_consec_invalid = KLEE_TH_DEFAULT_MAX_CONSEC_INVALID;
}

/* Return hottest valid silicon channel (CPU0..7, CPU_MAX_*, DSU, GPU, APU) using thermal_core.h. */
static inline int32_t
klee_th_hottest_soc_tenths(const struct klee_therm_snapshot *s, unsigned *which_out)
{
	static const unsigned soc_count = KLEE_TH_CH_APU + 1u; /* excludes board TPCB/VTSKIN */
	int32_t hot = th_hottest(s->tenths, soc_count);

	if (which_out != NULL) {
		*which_out = 0;
		for (unsigned i = 0; i < soc_count && hot != TH_NONE; i++) {
			if (s->tenths[i] == hot) {
				*which_out = i;
				break;
			}
		}
	}
	return hot;
}

/*
 * Feed a parsed snapshot into thermal_core.h's th_next_step() state machine.
 * Enforces thermal.c's safety invariants:
 *   - Blank / invalid / all-TH_NONE snapshots NEVER step down throttle state.
 *   - Previously-answered SoC sensors going silent prevent stepping down.
 *   - Valid UTC_COUNT failing to advance past stale_timeout_ms flags `st->stale`
 *     and prevents stepping down (still allows stepping UP if a hot reading appears).
 */
static inline uint32_t
klee_th_state_update(struct klee_therm_state *st,
    const struct klee_therm_snapshot *s, uint64_t now_ms_val)
{
	static const uint32_t soc_mask = (1u << (KLEE_TH_CH_APU + 1u)) - 1u;
	uint32_t next;
	unsigned which = 0;
	int32_t hottest;

	if (st == NULL || s == NULL) {
		return 0;
	}

	/* Track UTC_COUNT liveness if firmware exposes a non-zero, non-sentinel counter. */
	if (s->utc_valid) {
		if (!st->have_utc || s->utc_count != st->last_utc) {
			st->have_utc = true;
			st->last_utc = s->utc_count;
			st->last_utc_change_ms = now_ms_val;
			st->stale = false;
		} else if (now_ms_val >= st->last_utc_change_ms &&
		    (now_ms_val - st->last_utc_change_ms) >= (uint64_t)st->stale_timeout_ms) {
			st->stale = true;
		}
	}

	if (s->status != KLEE_TH_OK) {
		st->consec_invalid++;
		if (st->consec_invalid >= st->max_consec_invalid) {
			st->faulted = true;
		}
		st->last_hottest_tenths = TH_NONE;
		st->silent_mask = st->answered_mask;
		/* Hold current throttle step safely (never treat missing data as cool). */
		return st->step;
	}

	st->consec_invalid = 0;
	st->faulted = false;

	hottest = klee_th_hottest_soc_tenths(s, &which);
	st->last_hottest_tenths = hottest;
	st->last_hottest_ch = which;

	st->answered_mask |= (s->valid_mask & soc_mask);
	st->silent_mask = st->answered_mask & ~(s->valid_mask & soc_mask);

	next = th_next_step(st->step, st->most, hottest, &st->policy);

	/* Hold throttle if any previously-active SoC sensor went silent or UTC is stale. */
	if ((st->silent_mask != 0u || st->stale) && next < st->step) {
		next = st->step;
	}
	st->step = next;
	return st->step;
}

static inline const char *
klee_th_tenths_str(int32_t t, char *buf, size_t size)
{
	int32_t whole = t / 10;
	int32_t frac = t % 10;

	if (t == TH_NONE) {
		snprintf(buf, size, "none");
		return buf;
	}
	if (whole < 0) {
		whole = -whole;
	}
	if (frac < 0) {
		frac = -frac;
	}
	snprintf(buf, size, "%s%d.%d", t < 0 ? "-" : "", whole, frac);
	return buf;
}

/*
 * Format a thermal.c-compatible "tl: h" diagnostic line for hw.thermal / log tooling:
 *   "tl: h at <us> hottest <tenths> sensor <ch> limit <ll,bl,b> asked <ll,bl,b> gpu <mhz>"
 */
static inline int
klee_th_format_tl_line(char *buf, size_t size, uint64_t now_us_val,
    const struct klee_therm_snapshot *s, int32_t hottest_tenths, unsigned ch)
{
	return snprintf(buf, size,
	    "tl: h at %llu hottest %d sensor %u limit %u,%u,%u asked %u,%u,%u gpu %u\n",
	    (unsigned long long)now_us_val,
	    hottest_tenths,
	    ch,
	    s->cpu_limit_freq_khz[0] / 1000u,
	    s->cpu_limit_freq_khz[1] / 1000u,
	    s->cpu_limit_freq_khz[2] / 1000u,
	    s->cpu_cur_freq_khz[0] / 1000u,
	    s->cpu_cur_freq_khz[1] / 1000u,
	    s->cpu_cur_freq_khz[2] / 1000u,
	    s->gpu_cur_freq_khz / 1000u);
}

/* --------------------------------------------------------------------------
 * XNU kernel read-only MMIO probe & optional poll (gated by klee_thermal=1)
 * -------------------------------------------------------------------------- */
#ifndef MT6899_THERMAL_HOST_TEST

struct klee_therm_hw {
	bool mapped;
	vm_offset_t sram_va;
	vm_offset_t cputcm_va;
	struct klee_therm_state state;
};

static inline void
klee_th_copy_mmio(vm_offset_t src_va, uint8_t *dst, size_t size)
{
	const volatile uint32_t *src = (const volatile uint32_t *)src_va;

	__asm__ volatile ("dmb sy" ::: "memory");
	for (size_t i = 0; i < size / 4u; i++) {
		uint32_t word = src[i];

		memcpy(dst + i * 4u, &word, sizeof(word));
	}
	__asm__ volatile ("dmb sy" ::: "memory");
}

/*
 * Strictly read-only snapshot from mapped therm_sram (and optional therm_cputcm).
 * Zero writes to any MMIO address.
 */
static inline int
darwin_mt6899_thermal_read_once(const struct klee_therm_hw *hw,
    struct klee_therm_snapshot *snap, uint64_t now_ms_val,
    struct klee_therm_state *state_opt)
{
	_Alignas(4) uint8_t sram_buf[KLEE_THERM_SRAM_SIZE];
	_Alignas(4) uint8_t tcm_buf[KLEE_THERM_CPUTCM_SIZE];
	int rc;

	if (hw == NULL || !hw->mapped || hw->sram_va == 0 || snap == NULL) {
		return KLEE_TH_ERR_ARGS;
	}
	klee_th_copy_mmio(hw->sram_va, sram_buf, sizeof(sram_buf));
	if (hw->cputcm_va != 0) {
		klee_th_copy_mmio(hw->cputcm_va, tcm_buf, sizeof(tcm_buf));
		rc = klee_th_parse_buffers(sram_buf, sizeof(sram_buf),
		    tcm_buf, sizeof(tcm_buf), false, snap);
	} else {
		rc = klee_th_parse_buffers(sram_buf, sizeof(sram_buf),
		    NULL, 0, false, snap);
	}
	if (state_opt != NULL) {
		(void)klee_th_state_update(state_opt, snap, now_ms_val);
	}
	return rc;
}

/*
 * Strictly read-only MT6899 thermal probe.
 * Gated by boot-arg `klee_thermal=1` (default 0). Zero writes anywhere!
 * Must be called post-KMEM so ml_io_map() can map unaligned therm_cputcm (0x0c0dcf50).
 */
static inline int
darwin_mt6899_thermal_probe(struct klee_therm_hw *hw_opt, struct klee_therm_snapshot *snap_opt)
{
	uint32_t level = 0;
	struct klee_therm_hw local_hw;
	struct klee_therm_snapshot local_snap;
	struct klee_therm_hw *hw = hw_opt != NULL ? hw_opt : &local_hw;
	struct klee_therm_snapshot *snap = snap_opt != NULL ? snap_opt : &local_snap;
	char hot_s[16], gpu_s[16], apu_s[16], dsu_s[16], tpcb_s[16];
	int32_t hottest;
	unsigned which = 0;
	int rc;

	if (darwin_board() == NULL || darwin_board()->soc == NULL ||
	    strcmp(darwin_board()->soc, "mt6899") != 0) {
		return KLEE_TH_ERR_ARGS;
	}
	if (!PE_parse_boot_argn("klee_thermal", &level, sizeof(level)) || level == 0) {
		return 0;
	}

	memset(hw, 0, sizeof(*hw));
	klee_th_state_init(&hw->state, 0, NULL, KLEE_TH_DEFAULT_STALE_MS);

	hw->sram_va = ml_io_map((vm_offset_t)KLEE_THERM_SRAM_PHYS,
	    (vm_size_t)KLEE_THERM_SRAM_SIZE);
	if (hw->sram_va == 0) {
		darwin_say("klee-thermal: failed to map therm_sram@%#llx\n",
		    KLEE_THERM_SRAM_PHYS);
		return KLEE_TH_ERR_ARGS;
	}
	hw->cputcm_va = ml_io_map((vm_offset_t)KLEE_THERM_CPUTCM_PHYS,
	    (vm_size_t)KLEE_THERM_CPUTCM_SIZE);
	hw->mapped = true;

	rc = darwin_mt6899_thermal_read_once(hw, snap, now_ms(), &hw->state);
	hottest = klee_th_hottest_soc_tenths(snap, &which);

	darwin_say("klee-thermal: src=%s tcm_flag=%u utc=%u(%s) status=%d valid=%u/%u "
	    "hot=%sC(ch%u) dsu=%sC gpu=%sC apu=%sC tpcb=%sC (read-only)\n",
	    snap->from_cputcm ? "cputcm" : "sram",
	    snap->tcm_buf_flag,
	    snap->utc_count,
	    snap->utc_valid ? "ok" : "inv",
	    rc,
	    snap->valid_count,
	    KLEE_TH_CH_COUNT,
	    klee_th_tenths_str(hottest, hot_s, sizeof(hot_s)),
	    which,
	    klee_th_tenths_str(snap->tenths[KLEE_TH_CH_DSU_AVG], dsu_s, sizeof(dsu_s)),
	    klee_th_tenths_str(snap->tenths[KLEE_TH_CH_GPU], gpu_s, sizeof(gpu_s)),
	    klee_th_tenths_str(snap->tenths[KLEE_TH_CH_APU], apu_s, sizeof(apu_s)),
	    klee_th_tenths_str(snap->tenths[KLEE_TH_CH_TPCB], tpcb_s, sizeof(tpcb_s)));
	if (rc == KLEE_TH_ERR_BLANK) {
		darwin_say("klee-thermal: SRAM/TCM appears blank (pre-kernel firmware did not populate therm_sram?)\n");
	}
	return rc;
}

/* Safe no-op quiesce hook (driver is strictly read-only). */
static inline void
darwin_mt6899_thermal_quiesce(void)
{
}

#endif /* !MT6899_THERMAL_HOST_TEST */

#endif /* _DARWIN_MT6899_THERMAL_H */
