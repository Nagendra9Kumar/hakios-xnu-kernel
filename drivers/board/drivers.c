/*
 * Where the kernel's drivers are started, stopped and put away: one list of each, in their order.
 *
 * bsd_init() calls darwin_drivers_init() once, when /dev is there. Every driver's start function is
 * called from here and from nowhere else, whatever the board: a driver decides for itself whether it
 * has anything to do -- its boot argument asks for it, the board lists its feature
 * (darwin_board_has()), the SoC file says where its blocks are -- and returns at once if not. So the
 * list has no conditions but one: which touch controller's driver feeds /dev/darwin-touch, since a
 * board has one.
 *
 * A new driver is one more line here, after what it needs: the board first, then the processor, then
 * what a person touches and sees, then what talks to the other processors -- and a symbol of its own in
 * drivers/board/Kconfig, which the kernel's configuration chooses (Documentation/kconfig.md): a driver
 * not chosen is compiled all the same, and never started.
 */
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/board/drivers.h>
#include <sys/board/input.h>

#include "board.h"
#include "firmware.h"
#include "kconfig.h" /* (the configuration: CONFIG_NAME 1 or 0, tools/gen_headers.py) */
#include "kernel.h"
#include "log.h"
#include "time.h"
#include "mtu3_usb.h"
#include "mali_mt6899.h"

/* MT6899 (klee) offline driver headers — all disabled by default (boot-args = 0) */
#define MT6899_CONNSYS_IMPLEMENTATION
#define MT6899_WIFI_SOC7_IMPLEMENTATION
#define MT6899_GNSS_IMPLEMENTATION
#include "mt6899_wireless_addrs.h"
#include "mt6899_connsys_probe.h"
#include "mt6899_pmic.h"
#include "mt6899_connsys.h"
#include "mt6899_wifi_soc7.h"
#include "mt6899_bt.h"
#include "mt6899_gnss.h"
#include "mt6899_mt6375_battery.h"
#include "mt6899_backlight.h"
#include "mt6899_audio.h"
#include "mt6899_thermal.h"
#include "mt6899_haptic.h"
#include "mt6899_scp_sensors.h"
#include "mt6899_vcp_vdec.h"

static void
darwin_mt6899_gnss_quiesce(void)
{
	/* Read-only probe in boot31 leaves GNSS hardware untouched; active rollback runs on init error. */
}

static void
darwin_mt6899_audio_quiesce(void)
{
	mt6899_audio_quiesce();
}

static void
darwin_mt6899_drivers_init(void)
{
	if (darwin_board() == NULL || darwin_board()->soc == NULL ||
	    strcmp(darwin_board()->soc, "mt6899") != 0) {
		return;
	}

	/* Independent low-risk / read-only platform probes (all boot-args default 0) */
	(void)darwin_mt6899_thermal_probe(NULL, NULL);    /* klee_thermal=0|1 */
	(void)darwin_mt6899_mt6375_battery_probe();       /* klee_batt=0|1 */
	(void)darwin_mt6899_backlight_probe();            /* klee_bl=0|1|2 */

	/* CONNSYS foundation followed by dependent wireless subsystems */
	darwin_mt6899_connsys_probe();                    /* connsys_probe=0|1|2 (RO) */
	darwin_mt6899_pmic_probe();                       /* klee_pmic=0|1 (RO, MT6363 rails) */
	(void)klee_connsys_init(NULL);                    /* klee_connsys=0..3 */
	(void)klee_wifi_soc7_init(NULL);                  /* klee_wifi=0..3 (gated on connsys) */
	(void)klee_bt_init();                             /* klee_bt=0..4 */
	(void)klee_gnss_init(NULL);                       /* klee_gnss=0..2 (gated on connsys) */

	/* Audio, haptics, SCP/sensors, and VCP/VDEC */
	(void)mt6899_audio_init();                        /* klee_audio=0|1|2 */
	(void)darwin_mt6899_haptic_init();                /* klee_haptic=0|1|2 */
	(void)darwin_mt6899_scp_probe();                  /* klee_scp=0|1|2 (RO) */
	darwin_mt6899_sensors_init();                     /* klee_sensors=0|1 */
	(void)mt6899_vcp_init();                          /* klee_vcp=0|1 (RO) */
}

/* The touch screen: the driver of the controller this board has, if it lists one. */
static void
touch_controller_init(void)
{
	int32_t asked = 0;

	if (darwin_board_has(DARWIN_HAS_TOUCH_FT3658U)) {
		if (CONFIG_TOUCH_FTS) {
			darwin_fts_init();
		} else {
			darwin_say("touch: this board's FocalTech FT3658U has no driver in this kernel (CONFIG_TOUCH_FTS)\n");
		}
	} else if (darwin_board_has(DARWIN_HAS_TOUCH_SYNAPTICS)) {
		if (CONFIG_TOUCH_SYNAPTICS) {
			darwin_synaptics_init();
		} else {
			darwin_say("touch: this board's Synaptics TCM touch screen has no driver in this kernel "
				   "(CONFIG_TOUCH_SYNAPTICS)\n");
		}
	} else if (darwin_board_has(DARWIN_HAS_TOUCH_FT5X06)) {
		if (CONFIG_TOUCH_FT5X06) {
			darwin_ft5x06_init();
		} else {
			darwin_say("touch: this board's FocalTech FT5x06-family touch screen has no driver in this kernel "
				   "(CONFIG_TOUCH_FT5X06)\n");
		}
	} else if (darwin_board_has(DARWIN_HAS_TOUCH_GOODIX)) {
		if (CONFIG_TOUCH_GOODIX) {
			darwin_goodix_init();
		} else {
			darwin_say(
			    "touch: this board's Goodix touch screen has no driver in this kernel (CONFIG_TOUCH_GOODIX)\n");
		}
	} else if (darwin_board_has(DARWIN_HAS_TOUCH_SPI)) {
		if (CONFIG_TOUCH_SPI) {
			darwin_touch_spi_init();
		} else {
			darwin_say("touch: this board's touch screen on SPI has no driver in this kernel (CONFIG_TOUCH_SPI)\n");
		}
	} else if (darwin_board()->soc != NULL && strcmp(darwin_board()->soc, "mt6899") == 0) {
		if (CONFIG_TOUCH_SPI) {
			darwin_touch_spi_init();
		} else {
			darwin_say(
			    "touch: this board's MT6899 SPI touch screen has no driver in this kernel (CONFIG_TOUCH_SPI)\n");
		}
	} else if (PE_parse_boot_argn("touchscreen", &asked, sizeof(asked)) && asked != 0) {
		/* boot-arg touchscreen=1 asks for the touch screen; read here only to say that this board has none */
		darwin_say(
		    "touch: touchscreen=%d, but this board's board.dts lists no touch controller (\"touch-...\")\n", asked);
	}
}

/*
 * A touch screen's driver found no controller where the board says one is, and has powered off what it powered: phones of
 * one name are sold with one maker's panel or another's, on the same wires, so the next driver of a controller on SPI is
 * tried that this kernel has and the board's touch { } says enough for, each once. (One that is there and cannot be used
 * is the answer, and its driver does not come here.)
 */
void
darwin_touch_absent(uint32_t feature)
{
	static const struct {
		uint32_t feature;
		const char *name;
		void (*start)(void);
		bool made; /* this kernel has it */
	} drivers[] = {
	    {DARWIN_HAS_TOUCH_SPI, "Synaptics and Novatek", darwin_touch_spi_init, CONFIG_TOUCH_SPI},
	    {DARWIN_HAS_TOUCH_GOODIX, "Goodix GT9916 and FocalTech FT3680", darwin_goodix_init, CONFIG_TOUCH_GOODIX},
	    {DARWIN_HAS_TOUCH_FT3658U, "FocalTech FT3658U", darwin_fts_init, CONFIG_TOUCH_FTS},
	};
	static uint32_t tried; /* (one driver at a time is at it) */
	const struct darwin_board *board = darwin_board();
	bool goodix_wired = board->touch.reset >= 0 && board->touch.io_supply != NULL && board->touch.analog_enable >= 0 &&
			    board->touch.vendor_pin[0] >= 0 && board->touch.vendor_pin[1] >= 0 && board->touch.max_x > 1 &&
			    board->touch.max_y > 1;
	bool fts_wired = board->touch.reset >= 0 && board->touch.io_supply != NULL && board->touch.analog_supply != NULL;

	tried |= feature;
	for (unsigned i = 0; i < countof(drivers); i++) {
		if ((tried & drivers[i].feature) || !drivers[i].made || board->touch.serial_engine == 0 ||
		    (drivers[i].feature == DARWIN_HAS_TOUCH_GOODIX && !goodix_wired) ||
		    (drivers[i].feature == DARWIN_HAS_TOUCH_FT3658U && !fts_wired)) {
			continue;
		}
		tried |= drivers[i].feature;
		darwin_say("touch: no controller so far; trying %s on the same wires\n", drivers[i].name);
		drivers[i].start();
		return;
	}
	darwin_say("touch: no touch controller this kernel knows answers: touching the screen does nothing\n");
}

/*
 * MediaTek MT6899 Mali-G720 MC8 (CSF v3.6) bring-up probe.
 *   mali_probe=1: read always-on mfg0_pwr_con / gpueb regs, verify /fw/mali_csffw.bin,
 *                 and read GPU_ID/CSF_ID/SHADER_PRESENT only when MFG0 is already powered on.
 *   mali_power=1: when MFG0 is off, send IPI_ID_GPUFREQ CMD_POWER_CONTROL(1) via GPUEB mbox0.
 *   mali_hold=N:  pause N seconds after printing so verbose lines stay readable on screen.
 */
static void
mt6899_mali_probe(void)
{
	uint32_t ask = 0, want_pwr = 0, hold_s = 0;
	uint32_t pwr_con = 0, mbox_send = 0, mbox_set = 0, mbox_init = 0, mbox_clr = 0, mbox_recv = 0;
	uint32_t magic = 0;
	uint64_t fw_size = 0;
	const uint8_t *fw;
	vm_offset_t pwr_va, mbox_ctl_va, mbox_mem_va, gpr_va;

	if (darwin_board()->soc == NULL || strcmp(darwin_board()->soc, "mt6899") != 0) {
		return;
	}
	if (!PE_parse_boot_argn("mali_probe", &ask, sizeof(ask)) || ask == 0) {
		return;
	}
	(void)PE_parse_boot_argn("mali_power", &want_pwr, sizeof(want_pwr));
	(void)PE_parse_boot_argn("mali_hold", &hold_s, sizeof(hold_s));

	pwr_va = ml_io_map((vm_offset_t)0x1c001f04ULL, 0x10);
	if (pwr_va != 0) {
		pwr_con = *(volatile uint32_t *)pwr_va;
	}
	gpr_va = ml_io_map((vm_offset_t)0x13c4fd1cULL, 0x64);
	if (gpr_va != 0) {
		magic = *(volatile uint32_t *)(gpr_va + 13u * 4u); /* gpueb_get_gpr_addr(13) = 0x13c4fd50 */
	}
	mbox_ctl_va = ml_io_map((vm_offset_t)0x13c62000ULL, 0x80);
	if (mbox_ctl_va != 0) {
		mbox_send = *(volatile uint32_t *)(mbox_ctl_va + 0x00);
		mbox_set = *(volatile uint32_t *)(mbox_ctl_va + 0x04);
		mbox_init = *(volatile uint32_t *)(mbox_ctl_va + 0x08);
		mbox_clr = *(volatile uint32_t *)(mbox_ctl_va + 0x74);
		mbox_recv = *(volatile uint32_t *)(mbox_ctl_va + 0x78);
	}
	mbox_mem_va = ml_io_map((vm_offset_t)0x13c4fd80ULL, 0x280);

	darwin_say("\nmali: mt6899: === PROBE ===\n");
	darwin_say("mali: mt6899: mfg0=%#x (on=%u) magic=%#x\n", pwr_con, (unsigned)((pwr_con >> 30) == 3u), magic);
	darwin_say("mali: mt6899: mbox send=%#x set=%#x init=%#x clr=%#x recv=%#x\n", mbox_send, mbox_set, mbox_init, mbox_clr,
	    mbox_recv);

	fw = darwin_image_file("fw", "mali_csffw.bin", &fw_size, NULL);
	if (fw != NULL && fw_size >= 16) {
		uint32_t fmagic = 0, fmt = 0, ver = 0;

		memcpy(&fmagic, fw + 0, 4);
		memcpy(&fmt, fw + 4, 4);
		memcpy(&ver, fw + 8, 4);
		darwin_say("mali: mt6899: fw %llu B magic=%#x fmt=%u ver=%#x\n", (unsigned long long)fw_size, fmagic, fmt, ver);
	} else {
		darwin_say("mali: mt6899: fw mali_csffw.bin NOT FOUND\n");
	}

	if (want_pwr != 0 && pwr_va != 0 && mbox_ctl_va != 0 && mbox_mem_va != 0) {
		uint32_t gpu_pre = 0;
		vm_offset_t gpu_va = ml_io_map((vm_offset_t)0x13000000ULL, 0x1000);

		if ((pwr_con >> 30) == 3u && gpu_va != 0) {
			gpu_pre = *(volatile uint32_t *)(gpu_va + 0x000);
		}
		if (magic == 0) {
			darwin_say("mali: mt6899: skip IPI power-on (magic=0)\n");
		} else if (gpu_pre != 0) {
			darwin_say("mali: mt6899: GPU already alive (GPU_ID=%#x)\n", gpu_pre);
		} else {
			/* IPI_ID_GPUFREQ (ch 1): send slot 4 (+0x10), recv slot 54+4=58 (+0xe8) */
			volatile uint32_t *tx = (volatile uint32_t *)(mbox_mem_va + 4u * 4u);
			volatile uint32_t *rx = (volatile uint32_t *)(mbox_mem_va + 58u * 4u);
			uint32_t wait_ms = 0, rbit = 0, sbit = 0, pwr_after = 0;

			tx[0] = magic;
			tx[1] = 6u; /* CMD_POWER_CONTROL */
			tx[2] = 0u;
			tx[3] = 0u;
			tx[4] = 1u; /* POWER_ON */
			tx[5] = 0u;
			tx[6] = 0u;
			tx[7] = 0u;
			__asm__ volatile("dsb sy" ::: "memory");
			*(volatile uint32_t *)(mbox_ctl_va + 0x04) = (1u << 1); /* mbox0_set */
			__asm__ volatile("dsb sy" ::: "memory");

			for (wait_ms = 0; wait_ms < 500; wait_ms++) {
				rbit = *(volatile uint32_t *)(mbox_ctl_va + 0x78);
				if (rbit & (1u << 1)) {
					break;
				}
				delay_for_interval(1, NSEC_PER_MSEC);
			}
			sbit = *(volatile uint32_t *)(mbox_ctl_va + 0x00);
			pwr_after = *(volatile uint32_t *)pwr_va;
			darwin_say(
			    "mali: mt6899: IPI(cmd=6,1) wait=%ums recv=%#x send=%#x mfg0=%#x\n", wait_ms, rbit, sbit, pwr_after);
			if (rbit & (1u << 1)) {
				darwin_say("mali: mt6899: rx %#x %#x %#x %#x %#x\n", rx[0], rx[1], rx[2], rx[3], rx[4]);
				*(volatile uint32_t *)(mbox_ctl_va + 0x74) = (1u << 1); /* mbox0_clr */
			}
			/* Also test CMD_ACTIVE_SLEEP_CONTROL(0=ACTIVE) if GPU_ID still 0 and want_pwr >= 2 */
			if (want_pwr >= 2 && gpu_va != 0 && *(volatile uint32_t *)(gpu_va + 0x000) == 0) {
				tx[0] = magic;
				tx[1] = 7u; /* CMD_ACTIVE_SLEEP_CONTROL */
				tx[2] = 0u;
				tx[3] = 0u;
				tx[4] = 0u; /* 0 = ACTIVE? (or 1) */
				tx[5] = 0u;
				tx[6] = 0u;
				tx[7] = 0u;
				__asm__ volatile("dsb sy" ::: "memory");
				*(volatile uint32_t *)(mbox_ctl_va + 0x04) = (1u << 1);
				__asm__ volatile("dsb sy" ::: "memory");
				for (wait_ms = 0; wait_ms < 500; wait_ms++) {
					rbit = *(volatile uint32_t *)(mbox_ctl_va + 0x78);
					if (rbit & (1u << 1)) {
						break;
					}
					delay_for_interval(1, NSEC_PER_MSEC);
				}
				darwin_say("mali: mt6899: IPI(cmd=7,0) wait=%ums recv=%#x rx0=%#x rx1=%#x rx4=%#x\n", wait_ms,
				    rbit, rx[0], rx[1], rx[4]);
				if (rbit & (1u << 1)) {
					*(volatile uint32_t *)(mbox_ctl_va + 0x74) = (1u << 1);
				}
			}
			pwr_con = pwr_after;
		}
	}

	if ((pwr_con >> 30) == 3u) {
		vm_offset_t gpu_va = ml_io_map((vm_offset_t)0x13000000ULL, 0x1000);

		if (gpu_va != 0) {
			uint32_t gpu_id = *(volatile uint32_t *)(gpu_va + 0x000);
			uint32_t l2_feat = *(volatile uint32_t *)(gpu_va + 0x004);
			uint32_t csf_id = *(volatile uint32_t *)(gpu_va + 0x01c);
			uint32_t sh_lo = *(volatile uint32_t *)(gpu_va + 0x100);
			uint32_t l2_lo = *(volatile uint32_t *)(gpu_va + 0x120);
			uint32_t mcu_st = *(volatile uint32_t *)(gpu_va + 0x704);

			darwin_say("mali: mt6899: GPU_ID=%#x L2=%#x CSF=%#x SH=%#x L2P=%#x MCU=%#x\n", gpu_id, l2_feat, csf_id,
			    sh_lo, l2_lo, mcu_st);
		}
	} else {
		darwin_say("mali: mt6899: MFG0 is off (bits[31:30]=%u); skipping 0x13000000\n", (unsigned)(pwr_con >> 30));
	}
	darwin_say("mali: mt6899: === END ===\n");
	if (hold_s > 0 && hold_s <= 30) {
		delay_for_interval(hold_s * 1000u, NSEC_PER_MSEC);
	}
}

void
darwin_drivers_init(void)
{
	/* (a kernel made without some drivers says so first: a part that does nothing for that is not a fault) */
	if (KCONFIG_OFF[0] != 0) {
		darwin_say("kconfig: made of %s, without %s\n", KCONFIG_MADE_OF, KCONFIG_OFF);
	}
	/* what everything else reads */
	darwin_input_init(); /* /dev/darwin-touch: the queue every source of touches and keys feeds */
	if (CONFIG_IOKIT_HID_RESOURCE) {
		darwin_hid_init(); /* /dev/darwin-hid: the HID devices programs make (drivers/input/hid.c, MiniIOHIDResource.cpp) */
	}
	darwin_board_init(); /* which board this is and what it has, in the log (board/board.c) */
	darwin_mtu3_usb_init(); /* boot-arg usb_log=1: MT6899 USB CDC-ACM live log + shell */

	/* the processor */
	if (CONFIG_QCOM_SCMI_PERF) {
		darwin_scmi_perf_init(); /* firmware performance levels and limits */
	}
	if (CONFIG_QCOM_CPUFREQ) {
		darwin_cpufreq_init(); /* boot-arg cpufreq=1: full speed; with it the memory's vote (ddr=) and cpuload=, membench= */
	}

	/* what a person touches and sees */
	if (CONFIG_VIRTIO_INPUT) {
		darwin_virtio_input_init(); /* boot-arg virtio_input=1: QEMU's pointer and keyboard */
	}
	touch_controller_init(); /* boot-arg touchscreen=1: the touch screen, by the driver of the controller the board lists */
	if (CONFIG_PROFILER) {
		darwin_prof_start(); /* boot-arg darwin_prof=NAME: a sampling profiler */
	}
	if (CONFIG_QCOM_BUTTONS) {
		darwin_buttons_init(); /* boot-arg buttons=1: the power and volume keys */
	}
	if (CONFIG_QCOM_RTC) {
		darwin_rtc_init(); /* the PMIC's clock, read once for process 1: hw.rtc_seconds (rtc=0: not read) */
	}
	if (CONFIG_BATTERY_FROM_LOADER) {
		darwin_battery_init(); /* boot-arg battery=1: the charger's state, from the loader */
	}
	if (CONFIG_QCOM_UFS) {
		darwin_ufs_init(); /* the phone's storage, read only */
	}
	darwin_net_init(); /* en0, if something carries its frames */
	if (CONFIG_DISPLAY_PROBE) {
		darwin_display_scan_init(); /* boot-args display_probe=1, display_clocks=1: a look at what the panel is sent */
	}
	mt6899_mali_probe();
	darwin_mali_mt6899_init();
	if (CONFIG_ADRENO_A6XX) {
		darwin_adreno_init(); /* boot-arg adreno=N: the GPU */
	}
	if (CONFIG_BACKLIGHT) {
		darwin_backlight_init(); /* boot-arg backlight=N: the panel's light, hw.backlight.* */
	}
	if (CONFIG_QCOM_THERMAL) {
		darwin_thermal_init(); /* boot-arg thermal=N: held back when hot, hw.thermal.* */
	}

	/* what talks to the other processors */
	if (CONFIG_WIFI_WCN6750) {
		darwin_wifi_init(); /* boot-arg wifi=1 */
	}
	if (CONFIG_AUDIO_DSP) {
		darwin_adsp_init(); /* boot-arg adsp=1: the audio DSP; sound, the microphones and the battery's details follow it */
	}
	if (CONFIG_MODEM_SM7325) {
		darwin_mpss_init(); /* boot-arg modem=1: the modem started and linked (board feature "modem-sm7325") */
	}

	/* sound, and the parts that are looked at or switched by hand */
	darwin_audio_init(); /* /dev/darwin-audio: what Darwin plays, to a sink */
	darwin_mt6899_drivers_init(); /* MT6899 (klee) drivers, all disabled by default */
	if (CONFIG_VIRTIO_SOUND) {
		darwin_virtio_sound_init(); /* boot-arg virtio_sound=1: QEMU's sound device */
	}
	if (CONFIG_SPEAKER_AMPS) {
		darwin_speaker_init(); /* boot-arg speaker_probe=N: a look at the speaker amplifiers */
	}
	if (CONFIG_HAPTIC) {
		darwin_haptic_init(); /* boot-arg haptic=N: the vibration motor */
	}
	if (CONFIG_IMU_LSM6DSO) {
		darwin_imu_init(); /* boot-arg sensors=N: the motion sensor, the phone's orientation */
	}
	if (CONFIG_TORCH) {
		darwin_torch_init(); /* boot-arg torch=N: the flashlight */
	}
	if (CONFIG_CAMERA_SM7325) {
		darwin_camera_init(); /* boot-arg cam=N: the cameras */
	}
	if (CONFIG_BT_WCN_UART) {
		darwin_bt_uart_init(); /* boot-arg bt=1: Bluetooth UART identification, after RPMh/SPMI users */
	}
	if (CONFIG_BT_WCN6750) {
		darwin_bt_wcn6750_init(); /* boot-arg bt=N: a WCN6750 wired as redwood's, for bluetoothd */
	}

	/* storage that is not the phone's own */
	if (CONFIG_VIRTIO_BLK) {
		darwin_virtio_blk_init(); /* /dev/rvblk0: a disk image of the host (QEMU) */
	}
	if (CONFIG_SPARSE_IMAGE) {
		darwin_sparse_init(); /* /dev/rsp0: part of an image too big to hold */
	}
#if APFS
	if (CONFIG_APFS_CHECK) {
		darwin_apfs_check_init(); /* mounts and walks /dev/rvblk0 once userland has /private/var up */
	}
#endif
}

void
darwin_drivers_stop(void)
{
	darwin_adreno_stop(); /* a GPU kept for the system is given back while there is a thread to wait in */
	darwin_wifi_stop();
	darwin_adsp_stop();
	darwin_mpss_stop();
}

#define PUT_AWAY(driver) {#driver, darwin_##driver##_quiesce}
static const struct {
	const char *name;
	void (*quiesce)(void);
} endings[] = {
    PUT_AWAY(bt_uart),    /* Bluetooth enable low and its power/clock votes dropped */
    PUT_AWAY(ufs),        /* this kernel's requests to the storage done, UEFI's list as it was, for the log */
    PUT_AWAY(adreno),     /* the GPU block, if it was started, has tables in memory that is about to be reused */
    PUT_AWAY(wifi),       /* the Wi-Fi DSP, if it still runs (a panic), is not left to itself */
    PUT_AWAY(bt_wcn6750), /* the WCN6750 held in reset, its UART stopped */
    PUT_AWAY(adsp),       /* nor the audio DSP */
    PUT_AWAY(mpss),       /* nor the modem */
    PUT_AWAY(ddr),        /* the vote for the memory's bandwidth taken away */
    PUT_AWAY(haptic),     /* the vibration motor's chip back into reset, if it was let out */
    PUT_AWAY(imu),        /* the motion sensor's chip powered down, if it was switched on */
    PUT_AWAY(goodix),     /* the touch controllers: the polling stopped, the chip powered off, if it was powered up ... */
    PUT_AWAY(fts),
    PUT_AWAY(synaptics),
    PUT_AWAY(ft5x06), /* ... this one's bus's pins given back as they were found */
    PUT_AWAY(touch_spi),
    PUT_AWAY(torch),     /* the flashlight off, if it was lit */
    PUT_AWAY(backlight), /* the panel's light back where the loader expects it */
    PUT_AWAY(
	display), /* the panel back on the firmware's framebuffer, the frame on it copied there (drivers/iokit/MiniIOMobileFramebuffer.cpp) */
    PUT_AWAY(thermal),    /* the processors' groups back at the rows they were found at */
    PUT_AWAY(scmi_perf),  /* ... and, where the firmware sets them (SCMI), at the levels they were found at */
    PUT_AWAY(camera),     /* the camera powered down, if it was powered up */
    PUT_AWAY(mic),        /* (what the microphones' path did, said again: it happens in the log's middle) */
    PUT_AWAY(mt6899_gnss),
    PUT_AWAY(mt6899_bt),
    PUT_AWAY(mt6899_wifi),
    PUT_AWAY(mt6899_connsys),
    PUT_AWAY(mt6899_vcp),
    PUT_AWAY(mt6899_sensors),
    PUT_AWAY(mt6899_scp),
    PUT_AWAY(mt6899_haptic),
    PUT_AWAY(mt6899_audio),
    PUT_AWAY(mt6899_backlight),
    PUT_AWAY(mt6899_battery),
    PUT_AWAY(mt6899_thermal),
    PUT_AWAY(virtio_net), /* (the emulator's devices reset: they write no more into memory about to be reused) */
    PUT_AWAY(virtio_input),
    PUT_AWAY(virtio_sound),
    PUT_AWAY(virtio_blk),
};

/*
 * Each is begun once. A panic in one of them comes back here, deeper in the same stack: what it was doing is left, and the others, whose
 * hardware writes into memory that is about to be reused, have their turn all the same.
 */
bool
darwin_drivers_quiesce(void)
{
	static unsigned next;
	static bool entered;
	const bool again = entered;

	entered = true;
	if (again && next == countof(endings)) {
		return false;
	}
	if (again) {
		darwin_say("drivers: a panic while \"%s\" was put away: on with the next\n", endings[next - 1].name);
	}
	while (next < countof(endings)) {
		endings[next++].quiesce();
	}
	return true;
}
