/*
 * A touch screen on SPI whose maker is found out by asking: Synaptics' TouchComm controllers (S3908, S3910 and their
 * family) and Novatek's NT36523, NT36672 and NT36675. For the feature "touch-spi", and started by itself on a board that
 * lists another controller on SPI when that one does not answer (board/drivers.c, darwin_touch_absent()): the same phone
 * is sold with one maker's panel or another's.
 *
 * Nothing is taken for a controller because it was expected: a Synaptics has to send its identity in its own framing, a
 * Novatek to hold a number of this file's table. The one the phone's device tree names is asked first (boot-arg
 * touch_maker=, from the loader). The protocols are drivers/input/synaptics_tcm.h and drivers/input/novatek_ts.h, the way to the
 * chip drivers/input/touch_spi_bus.h.
 *
 * A Synaptics starts its own firmware, from its flash. A Novatek has none: its firmware is the phone's, out of what the
 * loader read from the vendor partition (fw/), and is put in its memory at every start. Neither chip's flash is written.
 *
 * NOT SEEN ON A PHONE YET: written from the vendors' drivers and tested against models of the two chips
 * (workbench/touch_spi_test.c).
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/board/drivers.h>
#include <sys/board/input.h>
#include <sys/systm.h>

#define TOUCH_BUS_NAME          "touch"
#include "firmware.h"
#include "touch_spi_bus.h"          /* the pins, the supplies, the engine's clocks, a transfer, all of it off again */
#include "synaptics_tcm.h"
#include "novatek_ts.h"

#define SPI_PIECE               2048            /* a longer write is made of pieces of this */
static uint8_t spi_tx[SPI_PIECE + 8], spi_rx[SPI_PIECE + 8];
static uint32_t flip, spi_hz = 9600000, trace;
static uint32_t panel_x, panel_y;               /* the largest coordinates: the controller's word, else the board's */
static struct { bool down; uint32_t x, y; } contact[TOUCH_CONTACTS];
static struct { uint32_t polls, reports, bad, positions; } seen;

/* spi_tx's first `length' bytes out, as many into spi_rx */
static bool
transfer(uint32_t length)
{
	bool done;

	if (__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		return false;                   /* (the run's end has the bus) */
	}
	__atomic_store_n(&in_transfer, true, __ATOMIC_SEQ_CST);
	done = spi_transfer(spi_tx, spi_rx, length);
	__atomic_store_n(&in_transfer, false, __ATOMIC_SEQ_CST);
	sleep_us(100);
	return done;
}

static void
reset_pulse(uint32_t low_ms, uint32_t high_ms)
{
	if (HAS_RESET) {
		gpio_set(PIN_RESET, false);
		touch_sleep_ms(low_ms);
		gpio_output(PIN_RESET, true, PULL_UP, 8);
	}
	touch_sleep_ms(high_ms);
}

enum found { NOT_THERE, READY, UNUSABLE };      /* UNUSABLE: it is this maker's, and cannot be used (said why) */
enum looked { NOTHING, FRAME, NONSENSE, LOST };  /* LOST: it has to be started again */

/* ---- Synaptics ------------------------------------------------------------------------------------ */

#define TCM_FIRST_READ          64              /* a report of ten fingers whole, as a rule */
#define TCM_MESSAGE_MOST        (TCM_HEADER + TCM_CONFIG_MOST + 1)

static uint8_t tcm_payload[TCM_MESSAGE_MOST], tcm_layout[TCM_CONFIG_MOST];
static uint32_t tcm_length, tcm_layout_length, tcm_objects;

/* The next message: its code, its payload in tcm_payload. False: what was read is none. */
static bool
tcm_read(uint8_t *code)
{
	uint32_t have, length, whole;

	memset(spi_tx, 0xff, TCM_FIRST_READ);
	if (!transfer(TCM_FIRST_READ) || !tcm_header(spi_rx, code, &length)) {
		return false;
	}
	tcm_length = length;
	if (length == 0) {
		return true;
	}
	whole = length + 1;                     /* (the payload and the padding behind it) */
	if (whole > sizeof(tcm_payload)) {
		return false;
	}
	have = MIN(whole, TCM_FIRST_READ - TCM_HEADER);
	memcpy(tcm_payload, spi_rx + TCM_HEADER, have);
	/* the rest (but a padding alone, which the controller does not send by itself) */
	if (whole - have > 1) {
		memset(spi_tx, 0xff, whole - have + 2);
		if (!transfer(whole - have + 2) || spi_rx[0] != TCM_MARKER || spi_rx[1] != TCM_STATUS_CONTINUED) {
			return false;
		}
		memcpy(tcm_payload + have, spi_rx + 2, whole - have);
		have = whole;
	}
	return have < whole || tcm_payload[length] == TCM_PADDING;
}

/* A message with that code, waited for; the others that come meanwhile are passed over. False: none in that time. */
static bool
tcm_wait(uint8_t wanted, uint32_t ms)
{
	uint64_t until = now_us() + (uint64_t)ms * 1000;
	uint8_t code;
	bool late;

	do {
		late = now_us() >= until;       /* (before the look: one after the limit is still taken) */
		touch_sleep_ms(5);
		if (!tcm_read(&code)) {
			continue;
		}
		if (code == wanted) {
			return true;
		}
		if (wanted == TCM_STATUS_OK && code >= TCM_STATUS_FIRST_ERROR && code < TCM_REPORT_IDENTIFY) {
			return false;                   /* (the command was refused) */
		}
	} while (!late && !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST));
	return false;
}

static bool
tcm_command(uint8_t command)
{
	spi_tx[0] = command;
	spi_tx[1] = spi_tx[2] = 0;              /* (none of those used here has a payload) */
	return transfer(3);
}

static enum found
synaptics_probe(void)
{
	struct tcm_identity who = { 0 };
	struct tcm_application app = { 0 };
	bool named;

	reset_pulse(20, 80);
	named = tcm_wait(TCM_REPORT_IDENTIFY, 200) || (tcm_command(TCM_IDENTIFY) && tcm_wait(TCM_STATUS_OK, 100));
	if (!named || !tcm_identity(tcm_payload, tcm_length, &who)) {
		return NOT_THERE;
	}
	printf("touch: Synaptics %s, firmware %u, mode %#x\n", who.part, who.build, who.mode);
	if (who.mode == TCM_MODE_HOST_DOWNLOAD || who.mode == TCM_MODE_TDDI_BOOTLOADER) {
		chip_drives_panel = true;       /* (one chip with the panel's driver: not left in reset) */
	}
	if (who.mode == TCM_MODE_BOOTLOADER || who.mode == TCM_MODE_TDDI_BOOTLOADER) {
		if (!tcm_command(TCM_RUN_APPLICATION) || !tcm_wait(TCM_REPORT_IDENTIFY, 1000) ||
		    !tcm_identity(tcm_payload, tcm_length, &who)) {
			printf("touch: Synaptics: its bootloader does not start the touch firmware\n");
			return UNUSABLE;
		}
	}
	if (who.mode != TCM_MODE_APPLICATION) {
		printf("touch: Synaptics: %s\n", who.mode == TCM_MODE_HOST_DOWNLOAD ?
		    "a chip without flash that waits for its firmware, which this driver does not send" : "its touch firmware does not run");
		return UNUSABLE;
	}
	for (unsigned attempt = 0; attempt < 10; attempt++) {
		if (tcm_command(TCM_GET_APPLICATION) && tcm_wait(TCM_STATUS_OK, 300) &&
		    tcm_application(tcm_payload, tcm_length, &app) && app.status == 0) {
			break;
		}
		app.max_x = 0;
		touch_sleep_ms(100);
	}
	if (app.max_x < 2 || app.max_y < 2) {
		printf("touch: Synaptics: the firmware does not get ready (status %#x)\n", app.status);
		return UNUSABLE;
	}
	if (!tcm_command(TCM_GET_REPORT_CONFIG) || !tcm_wait(TCM_STATUS_OK, 300) || tcm_length == 0 || tcm_length > sizeof(tcm_layout)) {
		printf("touch: Synaptics: it does not say how its reports are laid out\n");
		return UNUSABLE;
	}
	memcpy(tcm_layout, tcm_payload, tcm_length);
	tcm_layout_length = tcm_length;
	tcm_objects = app.max_objects;
	panel_x = app.max_x;
	panel_y = app.max_y;
	return READY;
}

static enum looked
synaptics_look(struct touch_frame *frame)
{
	uint8_t code;

	if (!tcm_read(&code)) {
		return NONSENSE;
	}
	if (code == TCM_REPORT_IDENTIFY) {
		return LOST;                    /* (it was reset; its layout is asked for again) */
	}
	if (code != TCM_REPORT_TOUCH) {
		return NOTHING;
	}
	return tcm_report(tcm_layout, tcm_layout_length, tcm_payload, tcm_length, tcm_objects, panel_x, panel_y, frame) ?
	    FRAME : NONSENSE;
}

/* ---- Novatek -------------------------------------------------------------------------------------- */

static const struct nvt_chip *nvt;
static const uint8_t *nvt_file;
static struct nvt_firmware nvt_parts;

static bool
nvt_window(uint32_t address)
{
	spi_tx[0] = NVT_WINDOW;
	spi_tx[1] = (uint8_t)(address >> 15);
	spi_tx[2] = (uint8_t)(address >> 7);
	return transfer(3);
}

static bool
nvt_write(uint32_t address, const uint8_t *data, uint32_t length)
{
	while (length != 0) {
		uint32_t piece = MIN(length, SPI_PIECE);

		if (!nvt_window(address)) {
			return false;
		}
		spi_tx[0] = (uint8_t)(NVT_WRITE | (address & 0x7f));
		memcpy(spi_tx + 1, data, piece);
		if (!transfer(piece + 1)) {
			return false;
		}
		address += piece;
		data += piece;
		length -= piece;
	}
	return true;
}

/* a number of so many bytes, the lowest first */
static bool
nvt_write_number(uint32_t address, uint32_t value, uint32_t bytes)
{
	uint8_t data[4] = { (uint8_t)value, (uint8_t)(value >> 8), (uint8_t)(value >> 16), (uint8_t)(value >> 24) };

	return nvt_write(address, data, bytes);
}

static bool
nvt_read(uint32_t address, uint8_t *data, uint32_t length)
{
	if (!nvt_window(address)) {
		return false;
	}
	memset(spi_tx, 0, length + NVT_READ_PREFIX);
	spi_tx[0] = (uint8_t)(address & 0x7f);
	if (!transfer(length + NVT_READ_PREFIX)) {
		return false;
	}
	memcpy(data, spi_rx + NVT_READ_PREFIX, length);
	return true;
}

/* the chip stopped in its bootloader, where its memory can be read and written */
static bool
nvt_to_bootloader(void)
{
	uint32_t restart = WIRED->novatek_register[0] ? WIRED->novatek_register[0] : NVT_RESET_REGISTER;
	uint32_t fast = WIRED->novatek_register[1] ? WIRED->novatek_register[1] : NVT_FAST_READ_REGISTER;

	if (!nvt_write_number(restart, NVT_RESET_TO_BOOTLOADER, 1)) {
		return false;
	}
	touch_sleep_ms(5);
	return nvt_write_number(fast, 0, 1);
}

/* how far the firmware has started: at least `state', within that time */
static bool
nvt_wait(uint8_t state, uint32_t ms)
{
	uint64_t until = now_us() + (uint64_t)ms * 1000;
	uint8_t is;
	bool late;

	do {
		late = now_us() >= until;       /* (as in tcm_wait()) */
		touch_sleep_ms(10);
		if (nvt_read(nvt->events + NVT_EVENTS_STATE, &is, 1) && is >= state && is <= NVT_STATE_LAST) {
			return true;
		}
	} while (!late && !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST));
	return false;
}

static bool
nvt_start(void)
{
	uint8_t check;

	if (!nvt_to_bootloader()) {
		return false;
	}
	for (unsigned i = 0; i < nvt_parts.count; i++) {
		const struct nvt_part *part = &nvt_parts.part[i];

		if (!nvt_write(part->to, nvt_file + part->from, part->length + 1)) {
			return false;
		}
	}
	/* where the program and its data are, and what they add up to: the chip checks them itself */
	return nvt_write_number(NVT_ILM_ADDRESS, nvt_parts.part[0].to, 3) &&
	       nvt_write_number(NVT_ILM_LENGTH, nvt_parts.part[0].length, nvt->length_bytes) &&
	       nvt_write_number(NVT_ILM_SUM, nvt_parts.sum[0], 4) &&
	       nvt_write_number(NVT_DLM_ADDRESS, nvt_parts.part[1].to, 3) &&
	       nvt_write_number(NVT_DLM_LENGTH, nvt_parts.part[1].length, nvt->length_bytes) &&
	       nvt_write_number(NVT_DLM_SUM, nvt_parts.sum[1], 4) &&
	       nvt_read(NVT_CHECK_ENABLE, &check, 1) && nvt_write_number(NVT_CHECK_ENABLE, check | 0x80u, 1) &&
	       nvt_write_number(nvt->events + NVT_EVENTS_STATE, 0, 1) &&
	       nvt_write_number(nvt->events + NVT_EVENTS_HOST_COMMAND, NVT_COMMAND_CHECK_FIRMWARE, 1) &&
	       nvt_write_number(NVT_BOOT_READY, 1, 1) && nvt_wait(NVT_STATE_STARTED, 300) && nvt_wait(NVT_STATE_RUNNING, 1000);
}

static bool
name_has(const char *name, const char *what)
{
	size_t n = strlen(what);

	for (; *name != 0; name++) {
		if (strncasecmp(name, what, n) == 0) {
			return true;
		}
	}
	return false;
}

/* does a file's name say its chip by the number alone ("nt36672_fw.bin" for an NT36672C)? Another letter is another chip. */
static bool
name_has_number(const char *name, const char *chip)
{
	char number[8];

	strlcpy(number, chip, sizeof(number));                  /* ("NT36672", without the letter) */
	for (; *name != 0; name++) {
		if (strncasecmp(name, number, 7) == 0) {
			char next = (char)(name[7] | 0x20);

			return next < 'a' || next > 'z';
		}
	}
	return false;
}

/*
 * The phone's firmware for the chip: the file the boot-arg touch_fw= names, else the one that can be meant of those the
 * loader read from the vendor partition. A phone has one for each maker of its panel; which is in it a name does not
 * say, and then none is sent, the names are said, and touch_fw= is for the person to set. A file for tests ("mp") is none.
 */
static bool
nvt_find_firmware(void)
{
	struct nvt_firmware parts;
	const uint8_t *data, *found = NULL;
	const char *name, *found_name = "";
	uint64_t size, found_size = 0;
	char asked[64];
	bool several = false;

	/* touch_fw=NAME: the firmware file to send a Novatek, one of those the loader read from the phone (its fw/). */
	if (PE_parse_boot_argn("touch_fw", asked, sizeof(asked)) && asked[0] != 0) {
		const char *problem = "no such file";

		data = darwin_image_file("fw", asked, &size, NULL);
		if (data == NULL || (problem = nvt_firmware_read(data, size, &nvt_parts)) != NULL) {
			printf("touch: Novatek: touch_fw=%s: %s\n", asked, problem);
			return false;
		}
		nvt_file = data;
		return true;
	}
	/* those that name this very chip, then those that give its number without a letter, then those that name none */
	for (unsigned round = 0; round < 3 && found == NULL; round++) {
		for (uint32_t i = 0; (data = darwin_firmware_pack_file(i, &name, &size)) != NULL; i++) {
			if ((!name_has(name, "novatek") && !name_has(name, "nt36")) || name_has(name, "_mp") || name_has(name, "mp_") ||
			    (round == 0 ? !name_has(name, nvt->name) : round == 1 ? !name_has_number(name, nvt->name) : name_has(name, "nt36")) ||
			    nvt_firmware_read(data, size, &parts) != NULL) {
				continue;
			}
			if (found != NULL && (size != found_size || memcmp(data, found, (size_t)size) != 0)) {
				printf("touch: Novatek: %s and %s could both be meant\n", found_name, name);
				several = true;
				continue;
			}
			if (found == NULL) {
				found = data;
				found_name = name;
				found_size = size;
				nvt_parts = parts;
			}
		}
	}
	if (found == NULL || several) {
		printf("touch: Novatek: %s\n", several ? "which is this panel's the boot-arg touch_fw=NAME has to say" :
		    "no firmware for it among the files the loader read from the phone");
		return false;
	}
	printf("touch: Novatek: firmware %s, %llu bytes in %u parts\n", found_name, found_size, nvt_parts.count);
	nvt_file = found;
	return true;
}

static enum found
novatek_probe(void)
{
	uint8_t identity[NVT_IDENTITY_BYTES], info[NVT_INFO_BYTES], version = 0;

	nvt = NULL;
	reset_pulse(1, 10);
	for (unsigned attempt = 0; attempt < 3 && nvt == NULL && nvt_to_bootloader(); attempt++) {
		if (nvt_read(NVT_IDENTITY_FIRST, identity, sizeof(identity)) && (nvt = nvt_chip_of(identity)) == NULL &&
		    nvt_read(NVT_IDENTITY_SECOND, identity, sizeof(identity))) {
			nvt = nvt_chip_of(identity);
		}
	}
	if (nvt == NULL) {
		return NOT_THERE;
	}
	chip_drives_panel = true;
	printf("touch: Novatek %s (%02x %02x %02x %02x %02x %02x)\n", nvt->name, identity[0], identity[1], identity[2], identity[3],
	    identity[4], identity[5]);
	if (nvt_file == NULL && !nvt_find_firmware()) {
		return UNUSABLE;
	}
	for (unsigned attempt = 0; attempt < 3; attempt++) {
		if (nvt_start() && nvt_read(nvt->events + NVT_EVENTS_INFO, info, sizeof(info)) &&
		    nvt_info(info, &version, &panel_x, &panel_y)) {
			printf("touch: Novatek: firmware version %#x runs\n", version);
			return READY;
		}
	}
	printf("touch: Novatek: the firmware was sent three times and does not start\n");
	return UNUSABLE;
}

static enum looked
novatek_look(struct touch_frame *frame)
{
	uint8_t report[NVT_REPORT_BYTES];

	if (!nvt_read(nvt->events, report, sizeof(report))) {
		return NONSENSE;
	}
	switch (nvt_report(report, panel_x, panel_y, frame)) {
	case NVT_FINGERS:
		return FRAME;
	case NVT_FIRMWARE_GONE:
		return LOST;
	default:
		return NONSENSE;
	}
}

/* ---- which of them it is ----------------------------------------------------------------------------- */

static const struct touch_maker {
	const char *name, *maker, *other_name;  /* (the maker as the loader says it) */
	bool waits;                             /* the interrupt line stays low until the report is read; else it pulses high */
	enum found (*probe)(void);
	enum looked (*look)(struct touch_frame *);
} makers[] = {
	/* (a Synaptics is asked first where nothing says better: asking it writes nothing a stranger would mind) */
	{ "Synaptics", "synaptics", "synaptics", true, synaptics_probe, synaptics_look },
	{ "Novatek", "novatek", "nvt", false, novatek_probe, novatek_look },
};
#define MAKERS                  (sizeof(makers) / sizeof(makers[0]))
static const struct touch_maker *maker;

/* Every maker's controller asked for over the bus as it is set up now, the one the phone's tree names first. */
static enum found
ask_all(void)
{
	char named[24] = "";

	/*
	 * touch_maker=NAME: whom to ask first, synaptics or novatek (nvt); the loader gives it from the phone's device tree.
	 * Both are asked in either case.
	 */
	PE_parse_boot_argn("touch_maker", named, sizeof(named));
	for (unsigned round = 0; round < 2; round++) {
		for (unsigned i = 0; i < MAKERS && !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST); i++) {
			bool first = strncasecmp(named, makers[i].maker, sizeof(named)) == 0 ||
			    strncasecmp(named, makers[i].other_name, sizeof(named)) == 0;
			enum found found;

			if (first != (round == 0)) {
				continue;
			}
			found = makers[i].probe();
			if (found != NOT_THERE) {
				maker = &makers[i];
				return found;
			}
		}
	}
	return NOT_THERE;
}

static enum found
bring_up(void)
{
	const char *problem;
	enum found found = NOT_THERE;

	if (!touch_power_on()) {
		return NOT_THERE;
	}
	problem = touch_engine_on(spi_hz);
	if (problem != NULL) {
		printf("touch: %s; trying the pins by hand\n", problem);
	} else if ((found = ask_all()) != NOT_THERE) {
		return found;
	}
	spi_transfer = touch_bitbang_transfer;
	touch_bitbang_init();
	found = ask_all();
	if (found == READY) {
		printf("touch: over pins driven by hand\n");
	}
	gpio_set(PIN_CS, true);
	return found;
}

/* ---- its reports ------------------------------------------------------------------------------------- */

static void
post(const struct touch_frame *frame)
{
	for (uint32_t id = 0; id < TOUCH_CONTACTS; id++) {
		uint32_t x, y;

		if (!(frame->active >> id & 1)) {
			if (contact[id].down) {
				darwin_touch_post(DARWIN_TOUCH_UP, id, contact[id].x, contact[id].y);
				contact[id].down = false;
			}
			continue;
		}
		x = (uint32_t)((uint64_t)frame->x[id] * 65535 / panel_x);
		y = (uint32_t)((uint64_t)frame->y[id] * 65535 / panel_y);
		x = flip & 1 ? 65535 - x : x;
		y = flip & 2 ? 65535 - y : y;
		if (!contact[id].down) {
			if (trace && seen.positions < 40) {
				printf("touch: finger %u DOWN at %u,%u\n", id, frame->x[id], frame->y[id]);
			}
			darwin_touch_post(DARWIN_TOUCH_DOWN, id, x, y);
		} else if (contact[id].x != x || contact[id].y != y) {
			darwin_touch_post(DARWIN_TOUCH_MOVE, id, x, y);
		}
		contact[id].down = true;
		contact[id].x = x;
		contact[id].y = y;
		seen.positions++;
	}
}

static bool
any_down(void)
{
	bool down = false;

	for (unsigned id = 0; id < TOUCH_CONTACTS; id++) {
		down |= contact[id].down;
	}
	return down;
}

/* The edge the controller announces a report with, kept by the pin until it is taken back (drivers/soc/tlmm.h). */
static void
latch_on(void)
{
	uint32_t cfg = rd(GPIO_INTR_CFG(PIN_INT)) & ~(INTR_ENABLE | INTR_POLARITY | INTR_DETECTION_MASK);

	wr(GPIO_INTR_CFG(PIN_INT), cfg | INTR_RAW_STATUS_EN | (maker->waits ? INTR_DETECTION(2) | INTR_POLARITY :
	    INTR_DETECTION(1) | INTR_POLARITY));
	wr(GPIO_INTR_STATUS(PIN_INT), 0);
}

static bool
pending(void)
{
	bool latched = (rd(GPIO_INTR_STATUS(PIN_INT)) & 1) != 0;

	if (latched) {
		wr(GPIO_INTR_STATUS(PIN_INT), 0);
	}
	return latched || (maker->waits && !gpio_get(PIN_INT));
}

#define POLL_MS                 8
#define IDLE_POLLS              10              /* (with no finger down and nothing announced: every tenth) */
#define LIFT_US                 250000          /* a finger is lifted when nothing believable was heard for so long */
#define BAD_POLLS_MOST          125             /* after so many in a row the controller is started again ... */
#define RESTARTS_MOST           3               /* ... so many times; forgotten after a minute without trouble */

static struct { unsigned bad, restarts; uint64_t heard, troubled; } trouble;

/* A look at the controller; false: it is given up. */
static bool
poll(unsigned tick)
{
	struct touch_frame frame = { 0 };
	enum looked looked = NOTHING;
	uint64_t now;

	if (!pending() && !any_down() && tick % IDLE_POLLS != 0) {
		return true;
	}
	seen.polls++;
	/* (a Synaptics may have several messages waiting: as long as its line says so) */
	for (unsigned more = 0; more < 4; more++) {
		looked = maker->look(&frame);
		if (looked == FRAME) {
			seen.reports++;
			post(&frame);
		}
		if (looked == NONSENSE || looked == LOST || !maker->waits || gpio_get(PIN_INT)) {
			break;
		}
	}
	now = now_us();
	if (looked == NOTHING || looked == FRAME) {
		trouble.bad = 0;
		trouble.heard = now;
		if (trouble.restarts != 0 && now - trouble.troubled > 60 * 1000000ull) {
			trouble.restarts = 0;
		}
		return true;
	}
	trouble.troubled = now;
	if (seen.bad++ < 4) {
		printf("touch: %s: %s: %02x %02x %02x %02x %02x %02x %02x %02x\n", maker->name, looked == LOST ? "it was reset" :
		    "a report that cannot be", spi_rx[0], spi_rx[1], spi_rx[2], spi_rx[3], spi_rx[4], spi_rx[5], spi_rx[6], spi_rx[7]);
	}
	if (looked == LOST || now - trouble.heard >= LIFT_US) {
		const struct touch_frame none = { 0 };

		post(&none);
	}
	if (looked == LOST || ++trouble.bad >= BAD_POLLS_MOST) {
		if (trouble.restarts++ >= RESTARTS_MOST || maker->probe() != READY) {
			return false;
		}
		latch_on();
		trouble.bad = 0;
		trouble.heard = now_us();
		printf("touch: %s: started again (%u of %u)\n", maker->name, trouble.restarts, RESTARTS_MOST);
	}
	return true;
}

static void
touch_thread(__unused void *parameter, __unused wait_result_t result)
{
	bool mapped = touch_map();
	enum found found;

	if (looking_only) {
		if (mapped) {
			touch_look();
		}
		thread_terminate(current_thread());
		return;
	}
	if (!touch_begin()) {
		thread_terminate(current_thread());
		return;
	}
	found = mapped ? bring_up() : NOT_THERE;
	if (found != READY) {
		touch_power_off();
		touch_done();
		printf("touch: %s\n", found == UNUSABLE ? "the controller is there and cannot be used (above: why)" :
		    "neither a Synaptics nor a Novatek controller answers");
		if (found == NOT_THERE) {
			darwin_touch_absent(DARWIN_HAS_TOUCH_SPI);
		}
		thread_terminate(current_thread());
		return;
	}
	latch_on();
	touch_done();
	printf("touch: %s touch screen ready, %u x %u, ten fingers; looked at every %u ms\n", maker->name, panel_x, panel_y, POLL_MS);
	trouble.heard = now_us();
	for (unsigned tick = 1; touch_begin(); tick++) {
		if (!poll(tick)) {
			const struct touch_frame none = { 0 };

			post(&none);
			printf("touch: %s: given up after repeated errors (%u of %u looks bad)\n", maker->name, seen.bad, seen.polls);
			touch_power_off();
			touch_done();
			break;
		}
		touch_done();
		touch_sleep_ms(POLL_MS);
	}
	/* (or the run's end has the controller: darwin_touch_spi_quiesce() powers it off) */
	thread_terminate(current_thread());
}

#if defined(__arm64__)
/* ---- MediaTek MT6899 (SPI1 + Novatek NT38771) ----------------------------------------------------- */

#define MTK_SPI1_PHYS			0x11011800UL
#define MTK_SPI1_SIZE			0x1000UL
#define MTK_PERI_PHYS			0x11036000UL
#define MTK_PERI_SIZE			0x1000UL
#define MTK_HWV_PHYS			0x10320000UL
#define MTK_HWV_SIZE			0x2000UL
#define MTK_TOP_PHYS			0x10000000UL
#define MTK_TOP_SIZE			0x1000UL
#define MTK_GPIO_PHYS			0x10005000UL
#define MTK_GPIO_SIZE			0x1000UL

/* pericfg_ao@11036000 */
#define MTK_PERI_SPI_RST_SET		0x0004U
#define MTK_PERI_SPI_RST_CLR		0x0008U
#define MTK_SPI1_RST_BIT		(1U << 17)
#define MTK_PERAO0_CG_STA		0x0010U
#define MTK_PERAO0_CG_SET		0x0024U
#define MTK_PERAO0_CG_CLR		0x0028U
#define MTK_SPI1_CG_BIT			(1U << 13)

/* hw_ccf@10320000 */
#define MTK_PERAO0_HWV_SET		0x0008U
#define MTK_PERAO0_HWV_CLR		0x000CU
#define MTK_PERAO0_HWV_STA		0x1C04U

/* topckgen@10000000 */
#define MTK_CLK_CFG_UPDATE		0x0004U
#define MTK_TOP_MUX_SPI1_UPD_BIT	(1U << 28)
#define MTK_CLK_CFG_7			0x0080U
#define MTK_CLK_CFG_7_SET		0x0084U
#define MTK_CLK_CFG_7_CLR		0x0088U
#define MTK_CLK_CFG_7_PDN_BIT		(1U << 7)

/* gpio@10005000 */
#define MTK_GPIO_DIR_BASE		0x0000U
#define MTK_GPIO_DO_BASE		0x0100U
#define MTK_GPIO_DI_BASE		0x0200U
#define MTK_GPIO_MODE_BASE		0x0300U
#define MTK_GPIO_REG_SET		0x0004U
#define MTK_GPIO_REG_CLR		0x0008U

#define MTK_PIN_TS_INT			9U
#define MTK_PIN_SPI1_CLK		50U
#define MTK_PIN_SPI1_CSB		51U
#define MTK_PIN_SPI1_MI			52U
#define MTK_PIN_SPI1_MO			53U

/* spi1@11011800 */
#define MTK_SPI_CFG0			0x0000U
#define MTK_SPI_CFG1			0x0004U
#define MTK_SPI_TX_DATA			0x0010U
#define MTK_SPI_RX_DATA			0x0014U
#define MTK_SPI_CMD			0x0018U
#define MTK_SPI_STATUS0			0x001CU
#define MTK_SPI_STATUS1			0x0020U
#define MTK_SPI_PAD_SEL			0x0024U
#define MTK_SPI_CFG2			0x0028U
#define MTK_SPI_CFG3			0x0040U
#define MTK_SPI_SLICE_EN		0x005CU
#define MTK_SPI_CFG5			0x0068U

#define MTK_SPI_CMD_ACT			(1U << 0)
#define MTK_SPI_CMD_RST			(1U << 2)
#define MTK_SPI_CMD_TXMSBF		(1U << 12)
#define MTK_SPI_CMD_RXMSBF		(1U << 13)
#define MTK_SPI_CMD_NONIDLE		(1U << 19)
#define MTK_SPI_CMD_TICKDLY_SHIFT	22U
#define MTK_SPI_CFG1_LOOP_MASK		0x0000FF00U
#define MTK_SPI_CFG1_LEN_MASK		0xFFFF0000U
#define MTK_SPI_CFG1_LEN_SHIFT		16U
#define MTK_SPI_MAX_FIFO		32U

/* TF-A SMC */
#define MTK_SIP_KERNEL_SPI_CONTROL	0xC2000542ULL
#define MTK_SPI_KERNEL_OP_REQ_INFRA	0ULL
#define MTK_SPI_KERNEL_OP_REL_INFRA	1ULL
#define MTK_SPI1_CTRL_ID		1ULL

/* Novatek NT38771 */
#define MTK_NVT_FW_NAME			"novatek_nt38771_p10_fw_tm.bin"
#define MTK_NVT_EVENT_BUF_ADDR		0x031400U
#define MTK_NVT_EVENT_HOST_CMD		(MTK_NVT_EVENT_BUF_ADDR + NVT_EVENTS_HOST_COMMAND)
#define MTK_NVT_EVENT_STATE		(MTK_NVT_EVENT_BUF_ADDR + NVT_EVENTS_STATE)
#define MTK_NVT_INFO_ADDR		(MTK_NVT_EVENT_BUF_ADDR + NVT_EVENTS_INFO)
#define MTK_NVT_THP_BUF_ADDR		(MTK_NVT_EVENT_BUF_ADDR + 0x100U)
#define MTK_NVT_TRIM_ID_ADDR		0x03F004U
#define MTK_NVT_SW_RESET_ADDR		0x03F0FEU
#define MTK_NVT_BOOT_READY_ADDR		0x03F102U
#define MTK_NVT_ILM_CRC_ADDR		0x03F7B4U
#define MTK_NVT_ILM_CRC_LEN		0x03F7B8U
#define MTK_NVT_ILM_CRC_VAL		0x03F7BCU
#define MTK_NVT_DLM_CRC_ADDR		0x03FB84U
#define MTK_NVT_DLM_CRC_LEN		0x03FB88U
#define MTK_NVT_DLM_CRC_VAL		0x03FB8CU
#define MTK_NVT_RESX_DECOUPLE_ADDR	0x03F8D4U
#define MTK_NVT_RESET_BL		0x69U

static vm_offset_t mtk_spi1, mtk_peri, mtk_hwv, mtk_top, mtk_gpio;
static bool mtk_touch_active, mtk_infra_held;
static bool (*mtk_spi_xfer)(const uint8_t *tx, uint8_t *rx, uint32_t len);

static inline uint32_t
mtk_rd32(vm_offset_t base, uint32_t off)
{
	return rd(base + off);
}

static inline void
mtk_wr32(vm_offset_t base, uint32_t off, uint32_t val)
{
	wr(base + off, val);
}

static int64_t
mtk_spi_smc(uint64_t op, uint64_t ctrl_id)
{
	register uint64_t x0 __asm__("x0") = MTK_SIP_KERNEL_SPI_CONTROL;
	register uint64_t x1 __asm__("x1") = op;
	register uint64_t x2 __asm__("x2") = ctrl_id;
	register uint64_t x3 __asm__("x3") = 0;
	register uint64_t x4 __asm__("x4") = 0;
	register uint64_t x5 __asm__("x5") = 0;
	register uint64_t x6 __asm__("x6") = 0;
	register uint64_t x7 __asm__("x7") = 0;

	__asm__ volatile("smc #0"
	    : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
	    :
	    : "memory");
	return (int64_t)x0;
}

static void
mtk_gpio_set_mode(unsigned pin, unsigned mode)
{
	uint32_t reg = MTK_GPIO_MODE_BASE + (pin / 8U) * 0x10U;
	uint32_t shift = (pin & 7U) * 4U;

	mtk_wr32(mtk_gpio, reg + MTK_GPIO_REG_CLR, 0xFU << shift);
	mtk_wr32(mtk_gpio, reg + MTK_GPIO_REG_SET, (mode & 0xFU) << shift);
}

static void
mtk_gpio_set(unsigned pin, bool val)
{
	uint32_t reg = MTK_GPIO_DO_BASE + (pin / 32U) * 0x10U;
	uint32_t bit = 1U << (pin & 31U);

	mtk_wr32(mtk_gpio, reg + (val ? MTK_GPIO_REG_SET : MTK_GPIO_REG_CLR), bit);
}

static void
mtk_gpio_dir_out(unsigned pin, bool val)
{
	uint32_t reg = MTK_GPIO_DIR_BASE + (pin / 32U) * 0x10U;
	uint32_t bit = 1U << (pin & 31U);

	mtk_gpio_set(pin, val);
	mtk_wr32(mtk_gpio, reg + MTK_GPIO_REG_SET, bit);
}

static void
mtk_gpio_dir_in(unsigned pin)
{
	uint32_t reg = MTK_GPIO_DIR_BASE + (pin / 32U) * 0x10U;
	uint32_t bit = 1U << (pin & 31U);

	mtk_wr32(mtk_gpio, reg + MTK_GPIO_REG_CLR, bit);
}

static bool
mtk_gpio_get(unsigned pin)
{
	uint32_t reg = MTK_GPIO_DI_BASE + (pin / 32U) * 0x10U;

	return (mtk_rd32(mtk_gpio, reg) & (1U << (pin & 31U))) != 0;
}

static void
mtk_spi1_hw_init(void)
{
	int64_t smc_ret;
	uint32_t cfg7, cg_sta, hwv_sta;

	printf("touch: mt6899: init mode1=%#x mode6=%#x di0_int=%u cfg7=%#x cg=%#x hwv=%#x\n",
	    mtk_rd32(mtk_gpio, MTK_GPIO_MODE_BASE + 0x10U),
	    mtk_rd32(mtk_gpio, MTK_GPIO_MODE_BASE + 0x60U),
	    mtk_gpio_get(MTK_PIN_TS_INT) ? 1U : 0U,
	    mtk_rd32(mtk_top, MTK_CLK_CFG_7),
	    mtk_rd32(mtk_peri, MTK_PERAO0_CG_STA),
	    mtk_rd32(mtk_hwv, MTK_PERAO0_HWV_STA));

	smc_ret = mtk_spi_smc(MTK_SPI_KERNEL_OP_REQ_INFRA, MTK_SPI1_CTRL_ID);
	if (smc_ret == 0) {
		__atomic_store_n(&mtk_infra_held, true, __ATOMIC_SEQ_CST);
	}
	printf("touch: mt6899: REQ_INFRA(spi1) ret=%lld\n", (long long)smc_ret);

	cfg7 = mtk_rd32(mtk_top, MTK_CLK_CFG_7);
	if (cfg7 & MTK_CLK_CFG_7_PDN_BIT) {
		mtk_wr32(mtk_top, MTK_CLK_CFG_7_CLR, MTK_CLK_CFG_7_PDN_BIT);
		mtk_wr32(mtk_top, MTK_CLK_CFG_UPDATE, MTK_TOP_MUX_SPI1_UPD_BIT);
		spin_us(10);
	}

	mtk_wr32(mtk_hwv, MTK_PERAO0_HWV_SET, MTK_SPI1_CG_BIT);
	for (unsigned i = 0; i < 100; i++) {
		if (mtk_rd32(mtk_hwv, MTK_PERAO0_HWV_STA) & MTK_SPI1_CG_BIT) {
			break;
		}
		spin_us(10);
	}
	cg_sta = mtk_rd32(mtk_peri, MTK_PERAO0_CG_STA);
	if (cg_sta & MTK_SPI1_CG_BIT) {
		mtk_wr32(mtk_peri, MTK_PERAO0_CG_CLR, MTK_SPI1_CG_BIT);
		spin_us(10);
		cg_sta = mtk_rd32(mtk_peri, MTK_PERAO0_CG_STA);
	}
	hwv_sta = mtk_rd32(mtk_hwv, MTK_PERAO0_HWV_STA);
	printf("touch: mt6899: clocks cfg7=%#x cg=%#x hwv=%#x\n",
	    mtk_rd32(mtk_top, MTK_CLK_CFG_7), cg_sta, hwv_sta);

	mtk_gpio_set_mode(MTK_PIN_SPI1_CLK, 1U);
	mtk_gpio_set_mode(MTK_PIN_SPI1_MI, 1U);
	mtk_gpio_set_mode(MTK_PIN_SPI1_MO, 1U);
	mtk_gpio_set_mode(MTK_PIN_SPI1_CSB, 0U);
	mtk_gpio_dir_out(MTK_PIN_SPI1_CSB, true);
	mtk_gpio_set_mode(MTK_PIN_TS_INT, 0U);
	mtk_gpio_dir_in(MTK_PIN_TS_INT);

	/* Hardware reset via pericfg_ao, then controller software reset */
	mtk_wr32(mtk_peri, MTK_PERI_SPI_RST_SET, MTK_SPI1_RST_BIT);
	spin_us(10);
	mtk_wr32(mtk_peri, MTK_PERI_SPI_RST_CLR, MTK_SPI1_RST_BIT);
	spin_us(10);

	mtk_wr32(mtk_spi1, MTK_SPI_CMD, MTK_SPI_CMD_RST);
	spin_us(5);
	mtk_wr32(mtk_spi1, MTK_SPI_CMD, 0U);

	/* Full-duplex single-bit mode 0, MSB first, LE, PIO (no IRQs, no DMA), pad 0 */
	mtk_wr32(mtk_spi1, MTK_SPI_PAD_SEL, 0U);
	mtk_wr32(mtk_spi1, MTK_SPI_SLICE_EN, 0x09U);
	mtk_wr32(mtk_spi1, MTK_SPI_CFG3, 0U);
	mtk_wr32(mtk_spi1, MTK_SPI_CFG2, 9U | (9U << 16));
	mtk_wr32(mtk_spi1, MTK_SPI_CFG0, 19U | (19U << 16));
	mtk_wr32(mtk_spi1, MTK_SPI_CMD,
	    MTK_SPI_CMD_NONIDLE | MTK_SPI_CMD_TXMSBF | MTK_SPI_CMD_RXMSBF | (20U << MTK_SPI_CMD_TICKDLY_SHIFT));
	printf("touch: mt6899: spi1 ready mode6=%#x cmd=%#x cfg0=%#x cfg2=%#x slice=%#x\n",
	    mtk_rd32(mtk_gpio, MTK_GPIO_MODE_BASE + 0x60U),
	    mtk_rd32(mtk_spi1, MTK_SPI_CMD),
	    mtk_rd32(mtk_spi1, MTK_SPI_CFG0),
	    mtk_rd32(mtk_spi1, MTK_SPI_CFG2),
	    mtk_rd32(mtk_spi1, MTK_SPI_SLICE_EN));
}

static bool
mtk_spi1_hw_xfer(const uint8_t *tx, uint8_t *rx, uint32_t len)
{
	uint32_t done = 0;

	if (len == 0) {
		return true;
	}
	mtk_gpio_set(MTK_PIN_SPI1_CSB, false);
	spin_us(2);
	while (done < len) {
		uint32_t chunk = MIN(MTK_SPI_MAX_FIFO, len - done);
		uint32_t cfg1 = mtk_rd32(mtk_spi1, MTK_SPI_CFG1);
		uint32_t cnt = chunk / 4U;
		uint32_t rem = chunk % 4U;
		uint32_t st1 = 0;
		uint32_t cmd;

		cfg1 &= ~(MTK_SPI_CFG1_LEN_MASK | MTK_SPI_CFG1_LOOP_MASK);
		cfg1 |= (chunk - 1U) << MTK_SPI_CFG1_LEN_SHIFT;
		mtk_wr32(mtk_spi1, MTK_SPI_CFG1, cfg1);
		mtk_wr32(mtk_spi1, MTK_SPI_CFG5, 0U);

		for (uint32_t i = 0; i < cnt; i++) {
			uint32_t word = 0;

			if (tx != NULL) {
				memcpy(&word, tx + done + i * 4U, 4);
			}
			mtk_wr32(mtk_spi1, MTK_SPI_TX_DATA, word);
		}
		if (rem > 0) {
			uint32_t word = 0;

			if (tx != NULL) {
				memcpy(&word, tx + done + cnt * 4U, rem);
			}
			mtk_wr32(mtk_spi1, MTK_SPI_TX_DATA, word);
		}

		cmd = mtk_rd32(mtk_spi1, MTK_SPI_CMD);
		mtk_wr32(mtk_spi1, MTK_SPI_CMD, cmd | MTK_SPI_CMD_ACT);

		for (unsigned i = 0; i < 200000; i++) {
			st1 = mtk_rd32(mtk_spi1, MTK_SPI_STATUS1);
			if (st1 != 0) {
				break;
			}
			spin_us(1);
		}
		if (st1 == 0) {
			printf("touch: mt6899: spi1 timeout st0=%#x st1=%#x cmd=%#x\n",
			    mtk_rd32(mtk_spi1, MTK_SPI_STATUS0), st1, mtk_rd32(mtk_spi1, MTK_SPI_CMD));
			mtk_gpio_set(MTK_PIN_SPI1_CSB, true);
			return false;
		}
		(void)mtk_rd32(mtk_spi1, MTK_SPI_STATUS0);

		for (uint32_t i = 0; i < cnt; i++) {
			uint32_t word = mtk_rd32(mtk_spi1, MTK_SPI_RX_DATA);

			if (rx != NULL) {
				memcpy(rx + done + i * 4U, &word, 4);
			}
		}
		if (rem > 0) {
			uint32_t word = mtk_rd32(mtk_spi1, MTK_SPI_RX_DATA);

			if (rx != NULL) {
				memcpy(rx + done + cnt * 4U, &word, rem);
			}
		}
		done += chunk;
	}
	mtk_gpio_set(MTK_PIN_SPI1_CSB, true);
	spin_us(50);
	return true;
}

static void
mtk_spi1_bb_init(void)
{
	mtk_gpio_set_mode(MTK_PIN_SPI1_CLK, 0U);
	mtk_gpio_set_mode(MTK_PIN_SPI1_CSB, 0U);
	mtk_gpio_set_mode(MTK_PIN_SPI1_MI, 0U);
	mtk_gpio_set_mode(MTK_PIN_SPI1_MO, 0U);
	mtk_gpio_dir_out(MTK_PIN_SPI1_CSB, true);
	mtk_gpio_dir_out(MTK_PIN_SPI1_CLK, false);
	mtk_gpio_dir_out(MTK_PIN_SPI1_MO, false);
	mtk_gpio_dir_in(MTK_PIN_SPI1_MI);
	spin_us(10);
}

static bool
mtk_spi1_bb_xfer(const uint8_t *tx, uint8_t *rx, uint32_t len)
{
	mtk_gpio_set(MTK_PIN_SPI1_CSB, false);
	spin_us(2);
	for (uint32_t i = 0; i < len; i++) {
		uint8_t out = tx != NULL ? tx[i] : 0;
		uint8_t in = 0;

		for (int bit = 7; bit >= 0; bit--) {
			mtk_gpio_set(MTK_PIN_SPI1_MO, ((out >> bit) & 1U) != 0);
			spin_us(2);
			mtk_gpio_set(MTK_PIN_SPI1_CLK, true);
			spin_us(2);
			in = (uint8_t)((in << 1) | (mtk_gpio_get(MTK_PIN_SPI1_MI) ? 1U : 0U));
			mtk_gpio_set(MTK_PIN_SPI1_CLK, false);
		}
		if (rx != NULL) {
			rx[i] = in;
		}
	}
	mtk_gpio_set(MTK_PIN_SPI1_CSB, true);
	spin_us(50);
	return true;
}

static bool
mtk_xfer(const uint8_t *tx, uint8_t *rx, uint32_t len)
{
	bool ok;

	if (__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		return false;
	}
	__atomic_store_n(&in_transfer, true, __ATOMIC_SEQ_CST);
	ok = mtk_spi_xfer(tx, rx, len);
	__atomic_store_n(&in_transfer, false, __ATOMIC_SEQ_CST);
	return ok;
}

static bool
mtk_nvt_set_page(uint32_t addr)
{
	uint8_t cmd[3] = { NVT_WINDOW, (uint8_t)(addr >> 15), (uint8_t)(addr >> 7) };

	return mtk_xfer(cmd, NULL, sizeof(cmd));
}

static bool
mtk_nvt_write(uint32_t addr, const uint8_t *data, uint32_t len)
{
	uint8_t tx[64];

	if (len + 1U > sizeof(tx) || !mtk_nvt_set_page(addr)) {
		return false;
	}
	tx[0] = (uint8_t)(NVT_WRITE | (addr & 0x7FU));
	if (len > 0) {
		memcpy(tx + 1, data, len);
	}
	return mtk_xfer(tx, NULL, len + 1U);
}

static bool
mtk_nvt_read(uint32_t addr, uint8_t *data, uint32_t len)
{
	uint8_t tx[128], rx[128];

	if (len + NVT_READ_PREFIX > sizeof(tx) || !mtk_nvt_set_page(addr)) {
		return false;
	}
	memset(tx, 0, len + NVT_READ_PREFIX);
	tx[0] = (uint8_t)(addr & 0x7FU);
	if (!mtk_xfer(tx, rx, len + NVT_READ_PREFIX)) {
		return false;
	}
	memcpy(data, rx + NVT_READ_PREFIX, len);
	return true;
}

static bool
mtk_nvt_write_buf(uint32_t addr, const uint8_t *data, uint32_t len)
{
	while (len != 0) {
		uint32_t piece = MIN(len, SPI_PIECE);

		if (!mtk_nvt_set_page(addr)) {
			return false;
		}
		spi_tx[0] = (uint8_t)(NVT_WRITE | (addr & 0x7FU));
		memcpy(spi_tx + 1, data, piece);
		if (!mtk_xfer(spi_tx, NULL, piece + 1U)) {
			return false;
		}
		addr += piece;
		data += piece;
		len -= piece;
	}
	return true;
}

static bool
mtk_nvt_read_buf(uint32_t addr, uint8_t *data, uint32_t len)
{
	if (len + NVT_READ_PREFIX > sizeof(spi_tx) || !mtk_nvt_set_page(addr)) {
		return false;
	}
	memset(spi_tx, 0, len + NVT_READ_PREFIX);
	spi_tx[0] = (uint8_t)(addr & 0x7FU);
	if (!mtk_xfer(spi_tx, spi_rx, len + NVT_READ_PREFIX)) {
		return false;
	}
	memcpy(data, spi_rx + NVT_READ_PREFIX, len);
	return true;
}

static bool
mtk_nvt_set_bld_crc_bank(uint32_t addr_reg, uint32_t dst, uint32_t len_reg, uint32_t len, uint32_t crc_reg, uint32_t crc)
{
	uint8_t b_addr[3] = { (uint8_t)dst, (uint8_t)(dst >> 8), (uint8_t)(dst >> 16) };
	uint8_t b_len[3] = { (uint8_t)len, (uint8_t)(len >> 8), (uint8_t)(len >> 16) };
	uint8_t b_crc[4] = { (uint8_t)crc, (uint8_t)(crc >> 8), (uint8_t)(crc >> 16), (uint8_t)(crc >> 24) };

	return mtk_nvt_write(addr_reg, b_addr, sizeof(b_addr)) &&
	    mtk_nvt_write(len_reg, b_len, sizeof(b_len)) &&
	    mtk_nvt_write(crc_reg, b_crc, sizeof(b_crc));
}

static bool
mtk_nvt_download_fw(void)
{
	struct nvt_firmware parts;
	const uint8_t *fw;
	const char *err;
	uint64_t fw_size = 0;
	uint8_t rst = MTK_NVT_RESET_BL;
	uint8_t resx[2] = { 0xAAU, 0x55U }, rback[2] = { 0 };
	uint8_t zero = 0, cmd_crc = NVT_COMMAND_CHECK_FIRMWARE, ready = 1;
	uint8_t state = 0, info[39];
	uint32_t elapsed_ms = 0, pid;
	bool resx_ok = false;

	fw = darwin_image_file("fw", MTK_NVT_FW_NAME, &fw_size, NULL);
	if (fw == NULL) {
		printf("touch: mt6899: firmware %s not found in md0/fw\n", MTK_NVT_FW_NAME);
		return false;
	}
	err = nvt_firmware_read(fw, fw_size, &parts);
	if (err != NULL) {
		printf("touch: mt6899: %s invalid: %s\n", MTK_NVT_FW_NAME, err);
		return false;
	}
	printf("touch: mt6899: loading %s (%llu B, %u parts: ILM %#x/%#x, DLM %#x/%#x)\n",
	    MTK_NVT_FW_NAME, (unsigned long long)fw_size, parts.count,
	    parts.part[0].to, parts.part[0].length,
	    parts.part[1].to, parts.part[1].length);

	/* nvt_bootloader_reset_resx_decouple */
	(void)mtk_nvt_write(MTK_NVT_SW_RESET_ADDR, &rst, 1);
	touch_sleep_ms(2);
	for (unsigned attempt = 0; attempt < 5; attempt++) {
		(void)mtk_nvt_write(MTK_NVT_RESX_DECOUPLE_ADDR, resx, sizeof(resx));
		memset(rback, 0, sizeof(rback));
		if (mtk_nvt_read(MTK_NVT_RESX_DECOUPLE_ADDR, rback, sizeof(rback)) &&
		    rback[0] == 0xAAU && rback[1] == 0x55U) {
			resx_ok = true;
			break;
		}
		touch_sleep_ms(2);
	}
	printf("touch: mt6899: resx decouple %s (%02x %02x)\n", resx_ok ? "ok" : "warn", rback[0], rback[1]);

	if (!mtk_nvt_set_bld_crc_bank(MTK_NVT_ILM_CRC_ADDR, parts.part[0].to, MTK_NVT_ILM_CRC_LEN,
	        parts.part[0].length, MTK_NVT_ILM_CRC_VAL, parts.sum[0]) ||
	    !mtk_nvt_set_bld_crc_bank(MTK_NVT_DLM_CRC_ADDR, parts.part[1].to, MTK_NVT_DLM_CRC_LEN,
	        parts.part[1].length, MTK_NVT_DLM_CRC_VAL, parts.sum[1])) {
		printf("touch: mt6899: BLD CRC bank setup failed\n");
		return false;
	}

	for (unsigned i = 0; i < parts.count; i++) {
		const struct nvt_part *p = &parts.part[i];

		if (!mtk_nvt_write_buf(p->to, fw + p->from, p->length + 1U)) {
			printf("touch: mt6899: upload part %u (%#x, %u B) failed\n", i, p->to, p->length + 1U);
			return false;
		}
	}

	/* nvt_fw_crc_enable + nvt_boot_ready */
	if (!mtk_nvt_write(MTK_NVT_EVENT_STATE, &zero, 1) ||
	    !mtk_nvt_write(MTK_NVT_EVENT_HOST_CMD, &cmd_crc, 1) ||
	    !mtk_nvt_write(MTK_NVT_BOOT_READY_ADDR, &ready, 1)) {
		printf("touch: mt6899: boot ready write failed\n");
		return false;
	}
	touch_sleep_ms(5);

	for (elapsed_ms = 0; elapsed_ms < 500; elapsed_ms += 10) {
		if (mtk_nvt_read(MTK_NVT_EVENT_STATE, &state, 1) &&
		    state >= NVT_STATE_STARTED && state <= NVT_STATE_LAST) {
			break;
		}
		if (__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
			return false;
		}
		touch_sleep_ms(10);
	}
	printf("touch: mt6899: fw state=%#x after %u ms\n", state, elapsed_ms);
	if (state < NVT_STATE_STARTED || state > NVT_STATE_LAST) {
		return false;
	}

	memset(info, 0, sizeof(info));
	if (!mtk_nvt_read_buf(MTK_NVT_INFO_ADDR, info, sizeof(info))) {
		printf("touch: mt6899: fw info read failed\n");
		return false;
	}
	if ((uint8_t)(info[0] + info[1]) != 0xFFU) {
		printf("touch: mt6899: fw info mismatch: %02x %02x %02x %02x\n", info[0], info[1], info[2], info[3]);
		return false;
	}
	panel_x = 1268U;
	panel_y = 2756U;
	pid = (uint32_t)info[34] | ((uint32_t)info[35] << 8);
	printf("touch: mt6899: NT38771 fw running! ver=%#x bar=%#x x_num=%u y_num=%u pid=%#x\n",
	    info[0], info[1], info[2], info[3], pid);
	return true;
}

/* NT38771 THP raw mutual-capacitance frame (17x37 matrix) */
#define MTK_THP_FRAME_BYTES		1900U
#define MTK_THP_WORDS			(MTK_THP_FRAME_BYTES / 2U)
#define MTK_THP_X_NUM			17U
#define MTK_THP_Y_NUM			37U
#define MTK_THP_NODES			(MTK_THP_X_NUM * MTK_THP_Y_NUM)
#define MTK_THP_TOUCH_THRESH		120
#define MTK_THP_MAX_FINGERS		4U

static union {
	uint8_t b[MTK_THP_FRAME_BYTES];
	int16_t w[MTK_THP_WORDS];
} mtk_thp_buf;
static int16_t mtk_thp_base[MTK_THP_WORDS];
static int32_t mtk_thp_sum[MTK_THP_WORDS];
static int16_t mtk_thp_diff[MTK_THP_NODES];
static uint8_t mtk_thp_tail[1024];

static void
mtk_thp_dump(const char *tag, const int16_t *w, uint32_t words)
{
	for (uint32_t i = 0; i < words; i += 16U) {
		char line[200];
		int n = snprintf(line, sizeof(line), "touch: mt6899: %s +%u:", tag, i * 2U);

		for (uint32_t j = 0; j < 16U && i + j < words; j++) {
			n += snprintf(line + n, sizeof(line) - (size_t)n, " %04x", (uint16_t)w[i + j]);
		}
		printf("%s\n", line);
	}
}

static void
mtk_thp_dump_map(uint32_t id)
{
	for (uint32_t px = 0; px < MTK_THP_X_NUM; px++) {
		char row[MTK_THP_Y_NUM + 1];

		for (uint32_t py = 0; py < MTK_THP_Y_NUM; py++) {
			int32_t d = (int32_t)mtk_thp_diff[px * MTK_THP_Y_NUM + py];
			int32_t a = d < 0 ? -d : d;

			if (a < 24) {
				row[py] = '.';
			} else {
				uint32_t lv = (uint32_t)a / 64U;
				const char *digits = d < 0 ? "0123456789abcdef" : "0123456789ABCDEF";

				row[py] = digits[lv > 15U ? 15U : lv];
			}
		}
		row[MTK_THP_Y_NUM] = '\0';
		printf("touch: mt6899: diag map#%u x=%u |%s|\n", id, px, row);
	}
}

static uint16_t
mtk_le16(const uint8_t *p)
{
	uint16_t v;

	memcpy(&v, p, sizeof(v));
	return v;
}

static uint32_t
mtk_le32(const uint8_t *p)
{
	uint32_t v;

	memcpy(&v, p, sizeof(v));
	return v;
}

static bool
mtk_thp_valid(const uint8_t *b, uint16_t *seq_out)
{
	uint16_t magic = mtk_le16(b + 0);
	uint16_t seq = mtk_le16(b + 2);
	uint16_t ck = mtk_le16(b + 4);
	uint32_t len_w = mtk_le32(b + 8);
	uint16_t ck_inv = mtk_le16(b + 12);
	uint32_t len_inv = mtk_le32(b + 16);

	if (magic != 0x5CA5U || (uint16_t)(ck ^ ck_inv) != 0xFFFFU ||
	    (len_w ^ len_inv) != 0xFFFFFFFFU || (len_w != 0x01D5U && len_w != 0x0509U)) {
		return false;
	}
	*seq_out = seq;
	return true;
}

static uint32_t
mtk_thp_find_matrix_start(const int16_t *base)
{
	uint32_t best_lo = 64U, best_hi = 64U, run_lo = 64U;
	uint32_t chosen = 64U;
	bool in_run = false;

	for (uint32_t k = 64U; k <= 704U; k++) {
		bool ok = (k < 704U) && (base[k] >= -40 && base[k] <= 40);

		if (ok && !in_run) {
			run_lo = k;
			in_run = true;
		} else if (!ok && in_run) {
			if (k - run_lo > best_hi - best_lo) {
				best_lo = run_lo;
				best_hi = k;
			}
			in_run = false;
		}
	}
	if (best_hi - best_lo >= MTK_THP_NODES) {
		chosen = best_lo;
		if (chosen > 704U - MTK_THP_NODES) {
			chosen = 704U - MTK_THP_NODES;
		}
	}
	printf("touch: mt6899: THP diff run +%u..+%u B (%u words), using start=+%u B\n",
	    best_lo * 2U, best_hi * 2U, best_hi - best_lo, chosen * 2U);
	return chosen;
}

static int32_t mtk_thp_thresh = MTK_THP_TOUCH_THRESH;
static int32_t mtk_thp_x_off = 0;
static int32_t mtk_thp_y_off = 0;
static int32_t mtk_thp_mat_off = 0;

static void
mtk_thp_track(const int16_t *cur, uint32_t mat_start, struct touch_frame *frame,
    int32_t *peak_val, uint32_t *peak_word)
{
	int32_t pos_max = 0;
	uint32_t best_i = 0;
	unsigned slot = 0;
	int32_t thresh = mtk_thp_thresh;
	int32_t nb_thresh = thresh / 3;

	memset(frame, 0, sizeof(*frame));
	for (uint32_t i = 0; i < MTK_THP_NODES; i++) {
		int32_t d = (int32_t)cur[mat_start + i] - (int32_t)mtk_thp_base[mat_start + i];

		mtk_thp_diff[i] = (int16_t)d;
		if (d > pos_max) {
			pos_max = d;
			best_i = i;
		}
	}
	*peak_val = pos_max;
	*peak_word = mat_start + best_i;
	if (pos_max < thresh) {
		return;
	}

	/* NT38771 THP 17x37 matrix is stored column-major with stride 37 (px * 37 + py). */
	for (int px = 0; px < (int)MTK_THP_X_NUM && slot < MTK_THP_MAX_FINGERS; px++) {
		for (int py = 0; py < (int)MTK_THP_Y_NUM && slot < MTK_THP_MAX_FINGERS; py++) {
			int32_t v = (int32_t)mtk_thp_diff[(uint32_t)px * MTK_THP_Y_NUM + (uint32_t)py];
			int nb_hits = 0;
			bool is_peak = true;

			if (v < thresh) {
				continue;
			}
			for (int dx = -1; dx <= 1 && is_peak; dx++) {
				int nx = px + dx;

				if (nx < 0 || nx >= (int)MTK_THP_X_NUM) {
					continue;
				}
				for (int dy = -1; dy <= 1; dy++) {
					int ny = py + dy;
					int32_t nv;

					if ((dx == 0 && dy == 0) || ny < 0 || ny >= (int)MTK_THP_Y_NUM) {
						continue;
					}
					nv = (int32_t)mtk_thp_diff[(uint32_t)nx * MTK_THP_Y_NUM + (uint32_t)ny];
					if (nv >= nb_thresh) {
						nb_hits++;
					}
					if (nv > v || (nv == v && (dx < 0 || (dx == 0 && dy < 0)))) {
						is_peak = false;
						break;
					}
				}
			}
			if (!is_peak || nb_hits < 2) {
				continue;
			}

			int64_t wsum = 0, xsum = 0, ysum = 0;
			const int32_t wmin = 30;

			for (int dx = -1; dx <= 1; dx++) {
				int nx = px + dx;

				if (nx < 0 || nx >= (int)MTK_THP_X_NUM) {
					continue;
				}
				for (int dy = -1; dy <= 1; dy++) {
					int ny = py + dy;
					int32_t w;

					if (ny < 0 || ny >= (int)MTK_THP_Y_NUM) {
						continue;
					}
					w = (int32_t)mtk_thp_diff[(uint32_t)nx * MTK_THP_Y_NUM + (uint32_t)ny];
					if (w > wmin) {
						wsum += w;
						xsum += (int64_t)w * nx;
						ysum += (int64_t)w * ny;
					}
				}
			}
			if (wsum > 0) {
				int64_t x_px = (xsum * (int64_t)panel_x) / (wsum * (int64_t)(MTK_THP_X_NUM - 1U)) + mtk_thp_x_off;
				int64_t y_px = (ysum * (int64_t)panel_y) / (wsum * (int64_t)(MTK_THP_Y_NUM - 1U)) + mtk_thp_y_off;

				if (x_px < 0) {
					x_px = 0;
				} else if (x_px > (int64_t)panel_x) {
					x_px = (int64_t)panel_x;
				}
				if (y_px < 0) {
					y_px = 0;
				} else if (y_px > (int64_t)panel_y) {
					y_px = (int64_t)panel_y;
				}
				frame->active |= (uint16_t)(1U << slot);
				frame->x[slot] = (uint32_t)x_px;
				frame->y[slot] = (uint32_t)y_px;
				slot++;
			}
		}
	}
}

enum mtk_probe_result { MTK_PROBE_NONE, MTK_PROBE_BOOTLOADER, MTK_PROBE_READY };

static enum mtk_probe_result
mtk_nvt_probe_once(const char *transport)
{
	uint8_t info[16], id[6], zeros[6] = { 0 };
	uint8_t rst = MTK_NVT_RESET_BL;

	memset(info, 0, sizeof(info));
	if (mtk_nvt_read(MTK_NVT_INFO_ADDR, info, sizeof(info))) {
		printf("touch: mt6899[%s]: info@0x31478 (int=%u): %02x %02x %02x %02x %02x %02x %02x %02x\n",
		    transport, mtk_gpio_get(MTK_PIN_TS_INT) ? 1U : 0U,
		    info[0], info[1], info[2], info[3], info[4], info[5], info[6], info[7]);
		if ((uint8_t)(info[0] + info[1]) == 0xFFU) {
			uint32_t mx = 0, my = 0;
			uint8_t ver = info[0];

			(void)nvt_info(info, &ver, &mx, &my);
			panel_x = mx >= 2U ? mx : 1268U;
			panel_y = my >= 2U ? my : 2756U;
			printf("touch: mt6899[%s]: Novatek NT38771 firmware already running (ver=%#x, %u x %u)\n",
			    transport, ver, panel_x, panel_y);
			return MTK_PROBE_READY;
		}
	}

	memset(id, 0, sizeof(id));
	if (mtk_nvt_read(MTK_NVT_TRIM_ID_ADDR, id, sizeof(id))) {
		printf("touch: mt6899[%s]: id@0x3f004 (nd): %02x %02x %02x %02x %02x %02x\n",
		    transport, id[0], id[1], id[2], id[3], id[4], id[5]);
		if (id[3] == 0x71U && id[4] == 0x87U && id[5] == 0x03U) {
			printf("touch: mt6899[%s]: Novatek NT38771 detected (non-destructive)\n", transport);
			return MTK_PROBE_BOOTLOADER;
		}
	}

	/* Exact nvt_ts_check_chip_ver_trim sequence */
	(void)mtk_nvt_write(MTK_NVT_SW_RESET_ADDR, &rst, 1);
	touch_sleep_ms(5);
	(void)mtk_nvt_write(MTK_NVT_TRIM_ID_ADDR, zeros, sizeof(zeros));
	memset(id, 0, sizeof(id));
	if (mtk_nvt_read(MTK_NVT_TRIM_ID_ADDR, id, sizeof(id))) {
		printf("touch: mt6899[%s]: id@0x3f004 (trim): %02x %02x %02x %02x %02x %02x\n",
		    transport, id[0], id[1], id[2], id[3], id[4], id[5]);
		if (id[3] == 0x71U && id[4] == 0x87U && id[5] == 0x03U) {
			printf("touch: mt6899[%s]: Novatek NT38771 detected (trim)\n", transport);
			return MTK_PROBE_BOOTLOADER;
		}
	}
	return MTK_PROBE_NONE;
}

static void
mtk_release_infra(void)
{
	if (__atomic_exchange_n(&mtk_infra_held, false, __ATOMIC_SEQ_CST)) {
		(void)mtk_spi_smc(MTK_SPI_KERNEL_OP_REL_INFRA, MTK_SPI1_CTRL_ID);
	}
}

static void
mt6899_touch_thread(__unused void *parameter, __unused wait_result_t result)
{
	enum mtk_probe_result found = MTK_PROBE_NONE;
	const char *transport = "spi1";

	mtk_gpio = ml_io_map(MTK_GPIO_PHYS, MTK_GPIO_SIZE);
	mtk_top = ml_io_map(MTK_TOP_PHYS, MTK_TOP_SIZE);
	mtk_peri = ml_io_map(MTK_PERI_PHYS, MTK_PERI_SIZE);
	mtk_hwv = ml_io_map(MTK_HWV_PHYS, MTK_HWV_SIZE);
	if (!looking_only) {
		mtk_spi1 = ml_io_map(MTK_SPI1_PHYS, MTK_SPI1_SIZE);
	}
	if (!mtk_gpio || !mtk_top || !mtk_peri || !mtk_hwv || (!looking_only && !mtk_spi1)) {
		printf("touch: mt6899: MMIO map failed\n");
		thread_terminate(current_thread());
		return;
	}
	if (looking_only) {
		printf("touch: mt6899: look-only mode1=%#x mode6=%#x int=%u cfg7=%#x cg=%#x hwv=%#x\n",
		    mtk_rd32(mtk_gpio, MTK_GPIO_MODE_BASE + 0x10U),
		    mtk_rd32(mtk_gpio, MTK_GPIO_MODE_BASE + 0x60U),
		    mtk_gpio_get(MTK_PIN_TS_INT) ? 1U : 0U,
		    mtk_rd32(mtk_top, MTK_CLK_CFG_7),
		    mtk_rd32(mtk_peri, MTK_PERAO0_CG_STA),
		    mtk_rd32(mtk_hwv, MTK_PERAO0_HWV_STA));
		thread_terminate(current_thread());
		return;
	}
	if (!touch_begin()) {
		thread_terminate(current_thread());
		return;
	}

	mtk_spi1_hw_init();
	mtk_spi_xfer = mtk_spi1_hw_xfer;
	found = mtk_nvt_probe_once(transport);
	if (found == MTK_PROBE_NONE && !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		printf("touch: mt6899: trying gpio-bitbang fallback\n");
		mtk_spi1_bb_init();
		mtk_spi_xfer = mtk_spi1_bb_xfer;
		transport = "gpio-bitbang";
		found = mtk_nvt_probe_once(transport);
	}
	touch_done();

	if (found == MTK_PROBE_BOOTLOADER) {
		bool started = false;

		if (touch_begin()) {
			started = mtk_nvt_download_fw();
			touch_done();
		}
		if (!started) {
			printf("touch: mt6899: NT38771 firmware upload did not start\n");
			mtk_release_infra();
			thread_terminate(current_thread());
			return;
		}
		touch_sleep_ms(500);
	} else if (found == MTK_PROBE_NONE) {
		printf("touch: mt6899: no NT38771 reply st0=%#x st1=%#x cfg7=%#x cg=%#x hwv=%#x int=%u\n",
		    mtk_rd32(mtk_spi1, MTK_SPI_STATUS0),
		    mtk_rd32(mtk_spi1, MTK_SPI_STATUS1),
		    mtk_rd32(mtk_top, MTK_CLK_CFG_7),
		    mtk_rd32(mtk_peri, MTK_PERAO0_CG_STA),
		    mtk_rd32(mtk_hwv, MTK_PERAO0_HWV_STA),
		    mtk_gpio_get(MTK_PIN_TS_INT) ? 1U : 0U);
		mtk_release_infra();
		thread_terminate(current_thread());
		return;
	}

	panel_x = 1268U;
	panel_y = 2756U;
	uint32_t base_frames = 0, mat_start = 64U, idle_frames = 0, peak_logs = 0;
	uint32_t ask_thresh = 0, diag = 0, diag_events = 0, diag_maps = 0, diag_dumps = 0;
	int32_t diag_prev_abs = 0;
	uint16_t last_seq = 0xFFFFU;
	bool was_down = false;

	(void)PE_parse_boot_argn("touch_diag", &diag, sizeof(diag));
	if (PE_parse_boot_argn("touch_thresh", &ask_thresh, sizeof(ask_thresh)) && ask_thresh >= 60U && ask_thresh <= 2000U) {
		mtk_thp_thresh = (int32_t)ask_thresh;
	} else {
		mtk_thp_thresh = 220;
	}
	(void)PE_parse_boot_argn("touch_x_off", &mtk_thp_x_off, sizeof(mtk_thp_x_off));
	(void)PE_parse_boot_argn("touch_y_off", &mtk_thp_y_off, sizeof(mtk_thp_y_off));
	(void)PE_parse_boot_argn("touch_mat_off", &mtk_thp_mat_off, sizeof(mtk_thp_mat_off));
	printf("touch: mt6899[%s]: polling THP 17x37 (%u x %u) every 8 ms (thresh=%d nb>=2 xoff=%d yoff=%d moff=%d)\n",
	    transport, panel_x, panel_y, (int)mtk_thp_thresh,
	    (int)mtk_thp_x_off, (int)mtk_thp_y_off, (int)mtk_thp_mat_off);
	for (unsigned tick = 1; touch_begin(); tick++) {
		bool irq_low = !mtk_gpio_get(MTK_PIN_TS_INT);

		if (diag && (tick % 512U) == 0U) {
			printf("touch: mt6899: diag tick=%u polls=%u reports=%u last_seq=%u irq=%u mat=%u thresh=%d\n",
			    tick, seen.polls, seen.reports, (unsigned)last_seq, irq_low ? 1U : 0U, mat_start,
			    (int)mtk_thp_thresh);
		}
		if (irq_low || any_down() || (tick % 4U == 0U)) {
			uint16_t seq = 0;

			seen.polls++;
			if (mtk_nvt_read_buf(MTK_NVT_THP_BUF_ADDR, mtk_thp_buf.b, MTK_THP_FRAME_BYTES) &&
			    mtk_thp_valid(mtk_thp_buf.b, &seq) && seq != last_seq) {
				uint8_t hdr2[4];

				if (!mtk_nvt_read(MTK_NVT_THP_BUF_ADDR, hdr2, sizeof(hdr2)) ||
				    mtk_le16(hdr2 + 0) != 0x5CA5U || mtk_le16(hdr2 + 2) != seq) {
					touch_done();
					touch_sleep_ms(8);
					continue;
				}
				last_seq = seq;
				seen.reports++;
				if (base_frames < 8U) {
					if (base_frames == 0U) {
						memset(mtk_thp_sum, 0, sizeof(mtk_thp_sum));
					}
					for (uint32_t i = 0; i < MTK_THP_WORDS; i++) {
						mtk_thp_sum[i] += mtk_thp_buf.w[i];
					}
					base_frames++;
					if (base_frames == 8U) {
						for (uint32_t i = 0; i < MTK_THP_WORDS; i++) {
							mtk_thp_base[i] = (int16_t)(mtk_thp_sum[i] / 8);
						}
						mat_start = mtk_thp_find_matrix_start(mtk_thp_base);
						if ((int32_t)mat_start + mtk_thp_mat_off >= 0 &&
						    (int32_t)mat_start + mtk_thp_mat_off + (int32_t)MTK_THP_NODES <= (int32_t)MTK_THP_WORDS) {
							mat_start = (uint32_t)((int32_t)mat_start + mtk_thp_mat_off);
						}
						printf("touch: mt6899: THP ready (seq=%u), tap 1.top-left 2.center 3.bot-right\n", seq);
						if (diag) {
							char hl[256];
							int n = snprintf(hl, sizeof(hl),
							    "touch: mt6899: diag hdr magic=%#x seq=%u ck=%#x len_w=%#x len_inv=%#x w0..23:",
							    (unsigned)mtk_le16(mtk_thp_buf.b), (unsigned)seq,
							    (unsigned)mtk_le16(mtk_thp_buf.b + 4),
							    (unsigned)mtk_le32(mtk_thp_buf.b + 8),
							    (unsigned)mtk_le32(mtk_thp_buf.b + 16));

							for (uint32_t i = 0; i < 24U; i++) {
								n += snprintf(hl + n, sizeof(hl) - (size_t)n, " %04x",
								    (uint16_t)mtk_thp_buf.w[i]);
							}
							printf("%s\n", hl);
							mtk_thp_dump("raw0", mtk_thp_buf.w, MTK_THP_WORDS);
							if (mtk_le32(mtk_thp_buf.b + 8) == 0x0509U &&
							    mtk_nvt_read_buf(MTK_NVT_THP_BUF_ADDR + MTK_THP_FRAME_BYTES,
							    mtk_thp_tail, sizeof(mtk_thp_tail))) {
								mtk_thp_dump("raw0t", (const int16_t *)(const void *)mtk_thp_tail,
								    sizeof(mtk_thp_tail) / 2U);
							}
						}
					}
				} else {
					struct touch_frame frame;
					int32_t peak_val = 0;
					uint32_t peak_word = 0;

					mtk_thp_track(mtk_thp_buf.w, mat_start, &frame, &peak_val, &peak_word);
					if (diag) {
						int32_t dmax = 0, dmin = 0;
						uint32_t wmax = 0, wmin = 0;

						for (uint32_t i = 0; i < MTK_THP_NODES; i++) {
							int32_t d = (int32_t)mtk_thp_diff[i];

							if (d > dmax) {
								dmax = d;
								wmax = i;
							}
							if (d < dmin) {
								dmin = d;
								wmin = i;
							}
						}
						int32_t amax = dmax > -dmin ? dmax : -dmin;

						if (amax >= 60 && (diag_prev_abs < 60 || diag_events < 24U)) {
							diag_events++;
							printf("touch: mt6899: diag peak#%u seq=%u pos=%d node=(%u,%u) neg=%d node=(%u,%u) active=%#x\n",
							    diag_events, (unsigned)seq, (int)dmax,
							    wmax / MTK_THP_Y_NUM, wmax % MTK_THP_Y_NUM, (int)dmin,
							    wmin / MTK_THP_Y_NUM, wmin % MTK_THP_Y_NUM, (unsigned)frame.active);
						}
						if (amax >= 120 && diag_prev_abs < 120 && diag_maps < 3U) {
							diag_maps++;
							mtk_thp_dump_map(diag_maps);
						}
						if (amax >= 150 && diag_prev_abs < 150 && diag_dumps < 2U) {
							diag_dumps++;
							mtk_thp_dump(diag_dumps == 1U ? "rawE1" : "rawE2",
							    mtk_thp_buf.w, MTK_THP_WORDS);
							if (diag_dumps == 1U && mtk_le32(mtk_thp_buf.b + 8) == 0x0509U &&
							    mtk_nvt_read_buf(MTK_NVT_THP_BUF_ADDR + MTK_THP_FRAME_BYTES,
							    mtk_thp_tail, sizeof(mtk_thp_tail))) {
								mtk_thp_dump("rawE1t", (const int16_t *)(const void *)mtk_thp_tail,
								    sizeof(mtk_thp_tail) / 2U);
							}
						}
						diag_prev_abs = amax;
					}
					if (frame.active != 0U && !was_down && peak_logs < 12U) {
						uint32_t idx = peak_word - mat_start;
						uint32_t gx = idx / MTK_THP_Y_NUM;
						uint32_t gy = idx % MTK_THP_Y_NUM;

						peak_logs++;
						printf("touch: mt6899: tap#%u node=(%u,%u) +%u B delta=%d -> (%u,%u)\n",
						    peak_logs, gx, gy, peak_word * 2U, (int)peak_val,
						    frame.x[0], frame.y[0]);
					}
					was_down = (frame.active != 0U);
					post(&frame);
					if (frame.active == 0U && peak_val < 30) {
						if ((++idle_frames & 15U) == 0U) {
							for (uint32_t i = mat_start; i < mat_start + MTK_THP_NODES; i++) {
								int32_t d = (int32_t)mtk_thp_buf.w[i] - (int32_t)mtk_thp_base[i];

								mtk_thp_base[i] = (int16_t)(mtk_thp_base[i] + d / 8);
							}
						}
					} else {
						idle_frames = 0U;
					}
				}
			}
		}
		touch_done();
		touch_sleep_ms(8);
	}
	mtk_release_infra();
	thread_terminate(current_thread());
}

static void
mt6899_touch_quiesce(void)
{
	__atomic_store_n(&leaving, true, __ATOMIC_SEQ_CST);
	for (unsigned i = 0; i < 100 && __atomic_load_n(&busy, __ATOMIC_SEQ_CST); i++) {
		spin_us(1000);
	}
	if (mtk_gpio != 0) {
		mtk_gpio_set(MTK_PIN_SPI1_CSB, true);
	}
	mtk_release_infra();
}
#endif /* __arm64__ */

void
darwin_touch_spi_init(void)
{
	int32_t enabled = 0;
	thread_t thread;

	/* boot-arg touchscreen=1: the controller started, its touches posted to /dev/darwin-touch; -1: only looked at */
	if (!PE_parse_boot_argn("touchscreen", &enabled, sizeof(enabled)) || !enabled) {
		return;
	}
	looking_only = enabled == -1;
	/*
	 * touch_flip=N: bit 0 mirrors the touches left to right, bit 1 top to bottom.
	 * touch_spi_hz=N: the SPI clock, 1 to 10 MHz (9.6 MHz otherwise).
	 * touch_trace=1: the first 40 touches' positions as the controller gives them, in the log.
	 */
	PE_parse_boot_argn("touch_flip", &flip, sizeof(flip));
	PE_parse_boot_argn("touch_trace", &trace, sizeof(trace));
	PE_parse_boot_argn("touch_spi_hz", &spi_hz, sizeof(spi_hz));
	if (spi_hz < 1000000 || spi_hz > 10000000) {
		spi_hz = 9600000;
	}
#if defined(__arm64__)
	if (darwin_board()->soc != NULL && strcmp(darwin_board()->soc, "mt6899") == 0) {
		mtk_touch_active = true;
		if (kernel_thread_start(mt6899_touch_thread, NULL, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		}
		return;
	}
#endif
	if (darwin_board()->pins.tlmm == 0 || darwin_board()->clocks.gcc == 0 || darwin_board()->rpmh.cmd_db == 0) {
		printf("touch: disabled: the SoC file does not say where the pins, the clock controller and RPMh are (pins { }, clocks { }, rpmh { })\n");
		return;
	}
	if (WIRED->serial_engine == 0) {
		printf("touch: disabled: the board file does not say how the controller is wired (touch { })\n");
		return;
	}
	if (kernel_thread_start(touch_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

/* At the run's end and on a panic's way out (osfmk/arm64/loader_return.c): no more polling, the controller powered off. */
void
darwin_touch_spi_quiesce(void)
{
#if defined(__arm64__)
	if (mtk_touch_active) {
		mt6899_touch_quiesce();
		return;
	}
#endif
	touch_quiesce();
}
