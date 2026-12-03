/*
 * The STM FTS5 touch controller of the a52q: "stm,fts_touch" on I2C bus 23 (qupv3_se7, the engine at 0xa84000),
 * address 0x49 (the phone's dtbo entry: qupv3_se7_i2c, touchscreen@49; firmware name tsp_stm/fts5cu56a_a52.bin).
 *
 * I2C runs on the serial engine. This engine's FIFO interface is disabled by the firmware, so the transfers go
 * through the QUP's GPI DMA block (board/gpi.c, spec 012); on an engine with a FIFO, through the FIFO
 * (board/geni_i2c.h). On those paths no pin is touched by hand and the TLMM block is not written. The chip's events
 * are polled, not interrupt-driven: the interrupt pin (gpio9) is at most read (touch_stm_pins, touch_bb).
 *
 * Protocol: Samsung's fts5cu56a driver (drivers/input/touchscreen/stm/fts5cu56a/fts_ts.[ch] in Samsung's
 * kernels, read 2026-12-01; the mainline stmfts.c speaks FTS4 and its 0x80/0xa0/0x91/0x93 mean other things
 * here): device ID 0x22 (5 bytes: two letters, then 0x48 0x36 for an FTS5), firmware version 0x24, one event
 * 0x60 and the rest 0x61 (16 bytes each; byte 7's low five bits say how many are left), clear events 0x62,
 * system reset FA 20 00 00 24 81, touch types 30 61 00, calibration 0x13, scan mode A0 00 01. A coordinate
 * event: byte 0 [1:0] 0, [5:2] the touch's ID, [7:6] 1 press, 2 move, 3 release; x = byte 1 << 4 | byte 3 >> 4,
 * y = byte 2 << 4 | byte 3 & 0xf (the panel's grid is 4096 by 4096: stm,max_coords = <0xfff 0xfff>).
 *
 * On this phone the engine's FIFO is disabled and the GPI block's stream is refused by the SMMU (2026-12-01, log
 * staged-touch3): touch_fifo takes the engine back to FIFO mode instead (board/geni_i2c.h, geni_i2c_fifo_reclaim).
 *
 * touch_bb (spec 027 route F): I2C by hand on gpio6/gpio7 instead, as open drain at about 100 kHz (the firmware leaves
 * them plain GPIOs idling high; nothing else of the SoC is touched): see "I2C by hand" below.
 *
 * Boot-arg touch_stm: 0 (or absent) off; -1 looks only (on this bus that is the GPI survey: nothing is written);
 * 1 reads the chip's identity through the bus and stops; 2 identity, then (only if it is an FTS5) the chip is
 * reset, set up and its touches posted to /dev/hakios-touch (sys/board/input.h).
 */
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>

#include "board.h"
#include "kernel.h"
#include "log.h"
#include "mmio.h"
#include "time.h"
#define HAKIOS_TLMM_WHERE_ONLY         /* where a pin's registers are (tlmm_pin_phys()); this file maps each page itself */
#include "tlmm.h"
#include "rpmh.h"                       /* one request through the application processor's first slot set (touch_avdd) */
#include "cmd_db.h"                     /* a resource's RPMh address by its name */

HAKIOS_DEFINE_SAY(true)

#define STM_SE_PHYS             0xa84000        /* qupv3_se7: the serial engine of the touch bus */
#define STM_SE_SIZE             0x4000
#define STM_ADDRESS             0x49

#define FTS_READ_DEVICE_ID      0x22
#define FTS_READ_FW_VERSION     0x24
#define FTS_READ_ONE_EVENT      0x60
#define FTS_READ_ALL_EVENT      0x61
#define FTS_CLEAR_ALL_EVENT     0x62
#define FTS_FORCE_CALIBRATION   0x13
#define FTS_SET_TOUCHTYPE       0x30
#define FTS_TOUCHTYPE_DEFAULT   0x61            /* touch, palm, wet (FTS_TOUCHTYPE_DEFAULT_ENABLE) */
#define FTS_SET_SCAN_MODE       0xa0
#define FTS_SCAN_MS_SS          0x01            /* FTS_SCAN_MODE_DEFAULT */
#define FTS_ID0                 0x48            /* "fts5c: ID0: 0x48" */
#define FTS_ID1                 0x36
#define FTS_EVENT_SIZE          16
#define FTS_FIFO_MAX            31

#define EVENT_COORDINATE        0
#define EVENT_STATUS            1
#define STATUS_INFORMATION      2
#define INFO_READY              0x00
#define ACTION_PRESS            1
#define ACTION_MOVE             2
#define ACTION_RELEASE          3
#define FTS_GRID                4095u           /* stm,max_coords */

#define STM_POLL_MS             16
#define STM_IDLE_POLL_MS        50              /* after two seconds without an event */
#define STM_IDLE_POLLS          125
#define STM_INT_SAMPLE_MS       2               /* touch_poll=1: the interrupt pin read every 2 ms (one MMIO read, no bus) */
#define STM_FINGER_US           8000            /* ... the bus every 8 ms while a finger is down */
#define STM_SAFETY_US           250000          /* ... and every 250 ms whatever the pin says */

static vm_offset_t se;                  /* the serial engine, mapped (geni_i2c.h's `se') */
static int touch_mode;                  /* boot-arg touch_stm, as given */

#include "geni_i2c.h"

/* The touch bus on its GPI block: the numbers are the phone's device tree's (spec 012, "Pre-check results"). */
static const struct hakios_gpi_bus stm_bus = {
	.name = "touch bus (qupv3_se7_i2c: QUP 1, engine 1)",
	.se_phys = STM_SE_PHYS,
	.gpi_phys = 0xa00000,                   /* gpi_dma1: qcom,gpi-dma@a00000, reg <0xa00000 0x60000> */
	.gpi_size = 0x60000,
	.ee_offset = 0x10000,                   /* qcom,gpi-ee-offset */
	.gpii_mask = 0x3f,                      /* qcom,gpii-mask: GPIIs 0 to 5 are the application processor's */
	.seid = 1,                              /* i2c@a84000: dmas = <&gpi_dma1 0 1 3 64 0>, <&gpi_dma1 1 1 3 64 0> */
	.gpi_spi_base = 0x285,                  /* gpi_dma1 interrupts: SPI 0x285 to 0x28e, one per GPII */
	.gcc_phys = 0x100000,                   /* the SoC file's clocks { gcc } */
	.gcc_vote = 0x52008,                    /* GCC_APCS_CLOCK_BRANCH_ENA_VOTE_1 (Linux gcc-sc7180.c) */
	.vote_bits = (1u << 18) | (1u << 19) | (1u << 20) | (1u << 21) | (1u << 23),
	.cbcr = { 0x18004, 0x18008, 0x1800c, 0x18010, 0x18144 },  /* wrap1 core 2x, core, m-ahb, s-ahb, s1 */
	.smmu_phys = 0x15000000,                /* apps-smmu@0x15000000 */
	.smmu_size = 0x100000,
	.gpi_stream = 0x4d6,                    /* gpi_dma1: iommus = <&apps_smmu 0x4d6 0x0> */
	.qup_stream = 0x4c3,                    /* qupv3_1's geni-se-cb: iommus = <&apps_smmu 0x4c3 0x0> */
};

/*
 * ---- I2C by hand on the bus's own pins (touch_bb; spec 027 route F) -------------------------------------------
 *
 * The firmware leaves gpio6 (SDA) and gpio7 (SCL) as plain GPIOs (function 0, input, no pull) with the bus idling
 * high on its external pull-ups (spec 012, X2). So the lines are driven open-drain by hand:
 *  - "released": the pin an input (function 0, output enable off, its pull as found), and the pull-up makes it high;
 *  - "low": output enable on, with the level word (io bit 1) left at 0.
 * The SoC never drives a line high. Only gpio6 and gpio7 are ever written; gpio9 (the interrupt) is only read.
 * Each pin's 16 KB block is mapped once and never unmapped (this kernel's pages are 16 KB; its I/O mappings are
 * permanent). Each transaction takes the two pins (the level word set to 0, then the configuration "released"),
 * and gives them back as found at its end and on every error path. Those writes are said before they are done
 * (the first BB_LOUD transactions, then one line every BB_SAY_EVERY); the toggles of the output enable inside a
 * transaction (released <-> low, one write per line change) are announced by the take line, not one by one,
 * because a line of log per clock edge would be the whole transfer's time many times over.
 * Timing: BB_HALF_US (3 us) per half clock by a spin, never a sleep, inside a transaction; a device holding
 * the clock low is waited for 1 ms at most; a whole transaction 20 ms at most. Linux's i2c-algo-bit is the model.
 */
#define BB_SDA                  6
#define BB_SCL                  7
#define BB_INT                  9
#define BB_HALF_US              3       /* half a clock period: 3 us (about 166 kHz before overhead; the FTS5 takes 400 kHz). 2 would do too; 5 was the first boots' */
#define BB_STRETCH_US           1000
#define BB_XFER_US              20000
#define BB_LOUD                 12      /* transactions whose pin writes are each said */
#define BB_SAY_EVERY            500     /* after those: one summary line every so many */
#define BB_ERRORS_MAX           20      /* touch_bb=3: consecutive failed transactions after which polling stops */
#define BB_READ_MAX             (FTS_EVENT_SIZE * 8)    /* bytes in one read: 8 events fit the 20 ms bound */
#define BB_CFG_FUNCTION         (0xfu << 2)
#define BB_CFG_OUTPUT           (1u << 9)

struct bb_pin {
	unsigned pin;
	const char *what;
	vm_offset_t cfg;                /* the pin's configuration word; its level word is 4 further */
	uint32_t found_cfg, found_io;   /* as the firmware left them (read once, at set-up) */
	uint32_t released;              /* function 0, output off, the pull as found */
};

static struct bb_pin bb_pin[3] = { { BB_SDA, "SDA", 0, 0, 0, 0 }, { BB_SCL, "SCL", 0, 0, 0, 0 }, { BB_INT, "interrupt", 0, 0, 0, 0 } };
#define BB_P_SDA                (&bb_pin[0])
#define BB_P_SCL                (&bb_pin[1])
#define BB_P_INT                (&bb_pin[2])
static bool stm_bb;                     /* the transfers go by hand (touch_bb >= 1, bus set up) */
static unsigned bb_transactions, bb_errors_in_row;
static uint64_t bb_deadline;
static const char *bb_why;              /* why the last transaction failed */

/* a pin's configuration word, mapped: its 16 KB block once (blocks already mapped are reused), never unmapped */
static vm_offset_t
bb_map(unsigned pin)
{
	static struct { uint64_t block; vm_offset_t va; } mapped[3];
	uint64_t pa = tlmm_pin_phys(pin), block = pa & ~0x3fffULL;

	for (unsigned i = 0; i < 3; i++) {
		if (mapped[i].va != 0 && mapped[i].block == block) {
			return mapped[i].va + (vm_offset_t)(pa - block);
		}
	}
	for (unsigned i = 0; i < 3; i++) {
		if (mapped[i].va == 0) {
			mapped[i].va = ml_io_map((vm_offset_t)block, 0x4000);
			if (mapped[i].va == 0) {
				return 0;
			}
			mapped[i].block = block;
			return mapped[i].va + (vm_offset_t)(pa - block);
		}
	}
	return 0;
}

static inline bool
bb_level(const struct bb_pin *p)
{
	return rd(p->cfg + 4) & 1;
}

static void
bb_say_levels(const char *when)
{
	say("stm: bb: levels %s: gpio6 (SDA) %u, gpio7 (SCL) %u, gpio9 (interrupt) %u\n", when, bb_level(BB_P_SDA),
	    bb_level(BB_P_SCL), bb_level(BB_P_INT));
}

/* the three pins mapped and their words read; nothing written. False when the board or a mapping is missing. */
static bool
bb_setup(void)
{
	if (hakios_board() == NULL || hakios_board()->pins.tlmm == 0) {
		say("stm: bb: the board has no pins { } in its SoC file: no bit-bang\n");
		return false;
	}
	for (unsigned i = 0; i < 3; i++) {
		struct bb_pin *p = &bb_pin[i];

		say("stm: bb: step: mapping gpio%u (%s) at %#llx (its 16 KB block); reading it, nothing written\n", p->pin,
		    p->what, tlmm_pin_phys(p->pin));
		p->cfg = bb_map(p->pin);
		if (p->cfg == 0) {
			say("stm: bb: gpio%u could not be mapped: no bit-bang\n", p->pin);
			return false;
		}
		p->found_cfg = rd(p->cfg);
		p->found_io = rd(p->cfg + 4);
		p->released = p->found_cfg & ~(BB_CFG_FUNCTION | BB_CFG_OUTPUT);
		say("stm: bb: gpio%u (%s) found cfg %#x io %#x%s\n", p->pin, p->what, p->found_cfg, p->found_io,
		    i < 2 ? "" : " (only ever read)");
	}
	return true;
}

static bool
bb_loud(void)
{
	return bb_transactions <= BB_LOUD;
}

/* the two bus pins taken: level word 0 (nothing is driven while the output is off), then "released" */
static void
bb_take(void)
{
	bb_transactions++;
	if (bb_transactions == BB_LOUD + 1) {
		say("stm: bb: the pin writes of each transaction are no longer said one by one (the same as above); one line "
		    "every %u transactions\n", BB_SAY_EVERY);
	} else if (!bb_loud() && bb_transactions % BB_SAY_EVERY == 0) {
		say("stm: bb: %u transactions, %u failed in a row now\n", bb_transactions, bb_errors_in_row);
	}
	for (unsigned i = 0; i < 2; i++) {
		struct bb_pin *p = &bb_pin[i];

		if (bb_loud()) {
			say("stm: bb: step: gpio%u io write 0 (was %#x); gpio%u cfg write %#x (was %#x) -- released; inside the "
			    "transaction it toggles between %#x (released) and %#x (low)\n", p->pin, rd(p->cfg + 4), p->pin,
			    p->released, rd(p->cfg), p->released, p->released | BB_CFG_OUTPUT);
		}
		wr(p->cfg + 4, 0);
		wr(p->cfg, p->released);
	}
}

/* the two bus pins back as the firmware left them (level word first, then the configuration) */
static void
bb_give_back(void)
{
	for (unsigned i = 0; i < 2; i++) {
		struct bb_pin *p = &bb_pin[i];

		if (bb_loud()) {
			say("stm: bb: step: gpio%u cfg write %#x (was %#x) -- restored; io write %#x\n", p->pin, p->found_cfg,
			    rd(p->cfg), p->found_io & 2);
		}
		wr(p->cfg + 4, p->found_io & 2);
		wr(p->cfg, p->found_cfg);
	}
}

static inline void
bb_half(void)
{
	spin_us(BB_HALF_US);
}

static inline void
bb_low(struct bb_pin *p)
{
	wr(p->cfg, p->released | BB_CFG_OUTPUT);
}

static inline void
bb_release(struct bb_pin *p)
{
	wr(p->cfg, p->released);
}

static bool
bb_late(void)
{
	if (now_us() > bb_deadline) {
		bb_why = bb_why ? bb_why : "the transaction took more than 20 ms";
		return true;
	}
	return false;
}

/* SCL released, and waited for until it is high (a device may hold it low: 1 ms at most) */
static bool
bb_scl_high(void)
{
	uint64_t until;

	bb_release(BB_P_SCL);
	if (bb_level(BB_P_SCL)) {
		return !bb_late();
	}
	until = now_us() + BB_STRETCH_US;
	while (!bb_level(BB_P_SCL)) {
		if (now_us() > until) {
			bb_why = "the clock stayed low for more than 1 ms (held by a device, or the line is stuck)";
			return false;
		}
	}
	return !bb_late();
}

/* START from a bus at rest (both lines high) */
static bool
bb_start(void)
{
	bb_release(BB_P_SDA);
	if (!bb_scl_high()) {
		return false;
	}
	bb_half();
	if (!bb_level(BB_P_SDA)) {
		bb_why = "the data line is held low: the bus is not at rest";
		return false;
	}
	bb_low(BB_P_SDA);
	bb_half();
	bb_low(BB_P_SCL);
	bb_half();
	return true;
}

/* a repeated START, with the clock low on entry */
static bool
bb_restart(void)
{
	bb_release(BB_P_SDA);
	bb_half();
	if (!bb_scl_high()) {
		return false;
	}
	bb_half();
	bb_low(BB_P_SDA);
	bb_half();
	bb_low(BB_P_SCL);
	bb_half();
	return true;
}

/* STOP, with the clock low on entry; best effort (it is also the way out of a failed transaction) */
static void
bb_stop(void)
{
	bb_low(BB_P_SDA);
	bb_half();
	(void)bb_scl_high();
	bb_half();
	bb_release(BB_P_SDA);
	bb_half();
}

/* one bit: `out' 1 releases SDA (and then the bit read is the other side's); false on a stuck clock or a late transaction */
static bool
bb_bit(bool out, bool *in)
{
	if (out) {
		bb_release(BB_P_SDA);
	} else {
		bb_low(BB_P_SDA);
	}
	bb_half();
	if (!bb_scl_high()) {
		return false;
	}
	bb_half();
	*in = bb_level(BB_P_SDA);
	bb_low(BB_P_SCL);
	return true;
}

/* a byte out; *ack true when the device pulled SDA low on the ninth clock */
static bool
bb_write_byte(uint8_t byte, bool *ack)
{
	bool in;

	for (int bit = 7; bit >= 0; bit--) {
		bool out = (byte >> bit) & 1;

		if (!bb_bit(out, &in)) {
			return false;
		}
		if (out && !in) {
			bb_why = "the data line was low where we let it go high (another master, or a stuck line)";
			return false;
		}
	}
	if (!bb_bit(true, &in)) {
		return false;
	}
	*ack = !in;
	return true;
}

/* a byte in; `more': acknowledged (another one is wanted) */
static bool
bb_read_byte(uint8_t *byte, bool more)
{
	bool in;

	*byte = 0;
	for (int bit = 7; bit >= 0; bit--) {
		if (!bb_bit(true, &in)) {
			return false;
		}
		*byte = (uint8_t)(*byte << 1 | in);
	}
	return bb_bit(!more, &in);
}

/*
 * One transaction: START, address + W, `wn' bytes; then (when rn > 0) a repeated START, address + R, `rn' bytes;
 * STOP. The pins are taken first and given back last, on every path. *nack: the address was not acknowledged.
 */
static bool
bb_xfer(uint8_t address, const uint8_t *w, unsigned wn, uint8_t *r, unsigned rn, bool *nack)
{
	bool ack = false, ok = false, started = false;

	*nack = false;
	bb_why = NULL;
	bb_deadline = now_us() + BB_XFER_US;
	bb_take();
	bb_half();
	if (!bb_start()) {
		goto out;
	}
	started = true;
	if (wn > 0 || rn == 0) {
		if (!bb_write_byte((uint8_t)(address << 1), &ack)) {
			goto out;
		}
		if (!ack) {
			*nack = true;
			bb_why = "the address was not acknowledged";
			goto out;
		}
		for (unsigned i = 0; i < wn; i++) {
			if (!bb_write_byte(w[i], &ack)) {
				goto out;
			}
			if (!ack) {
				bb_why = "a byte written was not acknowledged";
				goto out;
			}
		}
		if (rn > 0 && !bb_restart()) {
			goto out;
		}
	}
	if (rn > 0) {
		if (!bb_write_byte((uint8_t)(address << 1 | 1), &ack)) {
			goto out;
		}
		if (!ack) {
			*nack = true;
			bb_why = "the address (read) was not acknowledged";
			goto out;
		}
		for (unsigned i = 0; i < rn; i++) {
			if (!bb_read_byte(&r[i], i + 1 < rn)) {
				goto out;
			}
		}
	}
	ok = true;
out:
	if (started) {
		bb_stop();
	}
	bb_give_back();
	bb_errors_in_row = ok ? 0 : bb_errors_in_row + 1;
	if (!ok && bb_loud()) {
		say("stm: bb: transaction to 0x%02x failed: %s\n", address, bb_why ? bb_why : "?");
	}
	return ok;
}

/*
 * Before the first transaction, and only if SDA reads low with SCL high: a device stopped in the middle of a byte;
 * up to nine clocks until it lets SDA go, then a STOP (Linux's i2c_generic_scl_recovery). Said step by step.
 */
static bool
bb_recover(void)
{
	unsigned clocks = 0;
	bool ok;

	if (bb_level(BB_P_SDA)) {
		return true;
	}
	if (!bb_level(BB_P_SCL)) {
		say("stm: bb: SDA and SCL both read low: the bus is not usable (unpowered pull-ups, or held): no recovery\n");
		return false;
	}
	say("stm: bb: step: SDA reads low with SCL high: bus recovery, up to 9 clocks then a STOP\n");
	bb_deadline = now_us() + BB_XFER_US;
	bb_take();
	while (!bb_level(BB_P_SDA) && clocks < 9) {
		bb_low(BB_P_SCL);
		bb_half();
		if (!bb_scl_high()) {
			break;
		}
		bb_half();
		clocks++;
	}
	ok = bb_level(BB_P_SDA);
	if (ok) {
		bb_low(BB_P_SCL);
		bb_half();
		bb_stop();
	}
	bb_give_back();
	say("stm: bb: recovery after %u clocks: SDA %s\n", clocks, ok ? "released" : "still low");
	return ok;
}

/* one command byte, then `count' bytes back (a repeated start between them) */
static bool
stm_read(uint8_t cmd, uint8_t *out, unsigned count)
{
	bool nack;

	if (stm_bb) {
		return bb_xfer(STM_ADDRESS, &cmd, 1, out, count, &nack);
	}
	return geni_i2c_xfer(STM_ADDRESS, &cmd, 1, out, count);
}

static bool
stm_write(const uint8_t *bytes, unsigned count)
{
	bool nack;

	if (stm_bb) {
		return bb_xfer(STM_ADDRESS, bytes, count, NULL, 0, &nack);
	}
	return geni_i2c_xfer(STM_ADDRESS, bytes, count, NULL, 0);
}

static bool
stm_write1(uint8_t cmd)
{
	return stm_write(&cmd, 1);
}

/* The chip's identity (fts_read_chip_id): true when it is an FTS5; its firmware's version is said as it comes. */
static bool
stm_info(bool *is_fts5)
{
	uint8_t id[5] = { 0 }, version[9] = { 0 };

	*is_fts5 = false;
	if (!stm_read(FTS_READ_DEVICE_ID, id, sizeof(id))) {
		if (stm_bb) {
			say("stm: the chip does not answer the device-ID command (0x22) by bit-bang: %s\n", bb_why ? bb_why : "?");
		} else {
			say("stm: the chip does not answer the device-ID command (0x22): not powered, or nobody at 0x%02x "
			    "(engine m-irq status %#x%s)\n", STM_ADDRESS, geni_i2c_gpi_mode ? 0 : geni_i2c_last_status,
			    geni_i2c_gpi_mode ? ", GPI" : "");
		}
		return false;
	}
	/* (Samsung's check accepts either byte; the first, 0x48, is the FTS5's family: required here, the second said) */
	*is_fts5 = id[2] == FTS_ID0;
	say("stm: chip %02x %02x ('%c%c') id %02x %02x %02x: %s\n", id[0], id[1], (id[0] >= 0x20 && id[0] < 0x7f) ? id[0] : '?',
	    (id[1] >= 0x20 && id[1] < 0x7f) ? id[1] : '?', id[2], id[3], id[4],
	    *is_fts5 ? (id[3] == FTS_ID1 ? "an FTS5" : "an FTS5 (second ID byte not 36)") : "not the FTS5 expected (48 ..): nothing more is sent to it");
	if (stm_read(FTS_READ_FW_VERSION, version, sizeof(version))) {
		say("stm: firmware %02x %02x %02x %02x %02x %02x %02x %02x %02x\n", version[0], version[1], version[2],
		    version[3], version[4], version[5], version[6], version[7], version[8]);
	}
	return true;
}

static uint32_t
scale(uint32_t v)
{
	return v >= FTS_GRID ? 65535 : v * 65535 / FTS_GRID;
}

static unsigned moves_said, others_said, stm_events_seen;
static uint32_t stm_fingers;            /* a bit per touch ID that is down (its last coordinate event a press or a move) */

/*
 * What an event of the chip is, in words (for the log). Sources: Samsung's fts5cu56a fts_ts.h (FTS_EVENT_STATUS_REPORT
 * 0x43, FTS_EVENT_JITTER_RESULT 0x49, FTS_EVENT_ERROR_REPORT 0xF3; byte 0 [1:0] the event: 0 coordinate, 1 status,
 * 2 gesture, 3 vendor; a status event's [5:2] its type: 0 command-driven, 1 error (id 1 queue full, 2 ESD),
 * 2 information (id 0 ready, 1 wet mode, 2 noise mode, 4 xenosensor), 3 user input, 7 vendor info) and its
 * fts_event_handler_type_b(), fts_fw_wait_for_echo_event() (0x43 01 = the echo of a command); and STMicro's FTM5
 * ftsSoftware.h/fts.c, the same firmware family (0x43 = status update: 01 echo, 03 frame drop, 05 force calibration
 * with its reason in byte 2, 06 water, 09 noise; 0xF3 = error: 02 hard fault, 06 watchdog, 20..23 config/panel CRC,
 * 60..68 ITO shorts/opens, A0..A6 CX CRC / flash, F0 ESD).
 */
static const char *
stm_force_cal_reason(uint8_t r)
{
	switch (r) {
	case 0x01: return "sense on";
	case 0x02: return "host command";
	case 0x10: return "mutual frame drop";
	case 0x11: return "mutual pure raw";
	case 0x20: return "self detect negative";
	case 0x21: return "self touch negative";
	case 0x22: return "self detect frame flatness";
	case 0x23: return "self touch frame flatness";
	case 0x30: return "invalid mutual";
	case 0x31: return "invalid differential mutual";
	case 0x32: return "invalid self";
	case 0x33: return "invalid self island";
	case 0x34: return "invalid self force touch";
	case 0x35: return "mutual frame flatness";
	default: return "reason not known";
	}
}

static void
stm_decode(const char *where, const uint8_t *e)
{
	uint32_t eid = e[0] & 3, stype = (e[0] >> 2) & 0xf;

	if (e[0] == 0x43) {
		if (e[1] == 0x01) {
			say("stm: %s: event 43 01 %02x %02x %02x %02x: status, echo of command %02x %02x %02x %02x\n", where,
			    e[2], e[3], e[4], e[5], e[2], e[3], e[4], e[5]);
		} else if (e[1] == 0x05) {
			say("stm: %s: event 43 05 %02x %02x %02x: status, force calibration (%s)\n", where, e[2], e[3], e[4],
			    stm_force_cal_reason(e[2]));
		} else {
			say("stm: %s: event 43 %02x %02x %02x %02x: status update, type %02x (%s)\n", where, e[1], e[2], e[3],
			    e[4], e[1], e[1] == 0x03 ? "frame drop" : e[1] == 0x06 ? "water" : e[1] == 0x09 ? "noise" :
			    e[1] == 0x02 ? "charger detected" : "not known");
		}
	} else if (e[0] == 0xf3) {
		say("stm: %s: event f3 %02x %02x %02x %02x: ERROR, code %02x (%s)\n", where, e[1], e[2], e[3], e[4], e[1],
		    e[1] == 0x02 ? "hard fault" : e[1] == 0x06 ? "watchdog" : (e[1] >= 0x20 && e[1] <= 0x23) ?
		    "config/panel CRC" : (e[1] >= 0x60 && e[1] <= 0x68) ? "ITO short/open" :
		    (e[1] >= 0xa0 && e[1] <= 0xa8) ? "CX/flash" : e[1] == 0xf0 ? "ESD" : "not known");
	} else if (eid == 0) {
		say("stm: %s: event %02x ..: coordinate, touch %u, action %u, x %u, y %u\n", where, e[0], (e[0] >> 2) & 0xf,
		    e[0] >> 6, ((uint32_t)e[1] << 4) | (e[3] >> 4), ((uint32_t)e[2] << 4) | (e[3] & 0xf));
	} else if (eid == 1) {
		const char *what = "status";

		if (stype == 1) {
			what = e[1] == 1 ? "status, error: event queue full" : e[1] == 2 ? "status, error: ESD" : "status, error";
		} else if (stype == 2) {
			what = e[1] == 0 ? "status, information: ready" : e[1] == 1 ? (e[2] ? "status, information: wet mode ON" :
			    "status, information: wet mode off") : e[1] == 2 ? "status, information: noise mode (byte 2: [7:4] on, [3:0] why)" :
			    e[1] == 4 ? "status, information: xenosensor" : "status, information";
		} else if (stype == 0) {
			what = "status, command-driven";
		} else if (stype == 3) {
			what = "status, user input";
		} else if (stype == 7) {
			what = "status, vendor information";
		}
		say("stm: %s: event %02x %02x %02x %02x %02x: %s\n", where, e[0], e[1], e[2], e[3], e[4], what);
	} else if (eid == 2) {
		say("stm: %s: event %02x %02x %02x %02x: gesture (type %u, id %02x)\n", where, e[0], e[1], e[2], e[3], stype, e[1]);
	} else {
		say("stm: %s: event %02x %02x %02x %02x %02x %02x %02x %02x: vendor\n", where, e[0], e[1], e[2], e[3], e[4], e[5],
		    e[6], e[7]);
	}
}

/* one event of the chip: a contact, a move or a lift is posted to /dev/hakios-touch and said */
static void
stm_event(const uint8_t *e)
{
	uint32_t kind = e[0] & 3, id = (e[0] >> 2) & 0xf, action = e[0] >> 6;
	uint32_t x = ((uint32_t)e[1] << 4) | (e[3] >> 4), y = ((uint32_t)e[2] << 4) | (e[3] & 0xf);

	if (kind == EVENT_COORDINATE && action != 0) {
		switch (action) {
		case ACTION_PRESS:
			stm_fingers |= 1u << id;
			hakios_touch_post(HAKIOS_TOUCH_DOWN, id, scale(x), scale(y));
			say("stm: touch %u down at %u,%u (of 4095)\n", id, x, y);
			break;
		case ACTION_MOVE:
			stm_fingers |= 1u << id;
			hakios_touch_post(HAKIOS_TOUCH_MOVE, id, scale(x), scale(y));
			if (moves_said++ % 16 == 0) {
				say("stm: touch %u moves to %u,%u\n", id, x, y);
			}
			break;
		default:
			stm_fingers &= ~(1u << id);
			hakios_touch_post(HAKIOS_TOUCH_UP, id, scale(x), scale(y));
			say("stm: touch %u up at %u,%u\n", id, x, y);
			break;
		}
		return;
	}
	if (others_said++ < 200) {
		stm_decode("poll", e);
	}
}

static bool
all_zero(const uint8_t *e)
{
	for (unsigned i = 0; i < FTS_EVENT_SIZE; i++) {
		if (e[i] != 0) {
			return false;
		}
	}
	return true;
}

/* the chip's events: one, then as many more as it says it has (fts_interrupt_handler); true when there were any */
static bool
stm_poll(void)
{
	uint8_t e[FTS_EVENT_SIZE * FTS_FIFO_MAX];
	unsigned left;

	if (!stm_read(FTS_READ_ONE_EVENT, e, FTS_EVENT_SIZE) || all_zero(e)) {
		return false;
	}
	left = e[7] & 0x1f;
	if (left >= FTS_FIFO_MAX) {
		left = FTS_FIFO_MAX - 1;
	}
	if (stm_bb && (left + 1) * FTS_EVENT_SIZE > BB_READ_MAX) {
		left = BB_READ_MAX / FTS_EVENT_SIZE - 1;        /* (a bit-banged read stays within 20 ms; the rest comes next poll) */
	} else if (!stm_bb && !geni_i2c_gpi_mode && left * FTS_EVENT_SIZE > geni_i2c_fifo_depth * 4) {
		left = geni_i2c_fifo_depth * 4 / FTS_EVENT_SIZE;      /* (a FIFO read is one FIFO's worth; the rest comes next poll) */
	}
	if (left > 0 && !stm_read(FTS_READ_ALL_EVENT, e + FTS_EVENT_SIZE, FTS_EVENT_SIZE * left)) {
		left = 0;
	}
	for (unsigned i = 0; i <= left; i++) {
		stm_event(e + i * FTS_EVENT_SIZE);
	}
	stm_events_seen += left + 1;
	return true;
}

/* after the system reset: the chip's "ready" status event, within half a second (fts_wait_for_ready) */
static bool
stm_wait_ready(void)
{
	uint8_t e[FTS_EVENT_SIZE];

	for (int i = 0; i < 50; i++) {
		if (stm_read(FTS_READ_ONE_EVENT, e, sizeof(e)) && (e[0] & 3) == EVENT_STATUS &&
		    ((e[0] >> 2) & 0xf) == STATUS_INFORMATION && e[1] == INFO_READY) {
			return true;
		}
		sleep_ms(10);
	}
	return false;
}

/* fts_reinit and the end of fts_init, as Samsung's driver does it at probe */
static bool
stm_start(void)
{
	static const uint8_t reset[] = { 0xfa, 0x20, 0x00, 0x00, 0x24, 0x81 };
	static const uint8_t touchtype[] = { FTS_SET_TOUCHTYPE, FTS_TOUCHTYPE_DEFAULT, 0x00 };
	static const uint8_t scan[] = { FTS_SET_SCAN_MODE, 0x00, FTS_SCAN_MS_SS };

	say("stm: step: system reset (fa 20 00 00 24 81)\n");
	if (!stm_write(reset, sizeof(reset))) {
		return false;
	}
	sleep_ms(20);
	if (!stm_wait_ready()) {
		say("stm: no \"ready\" event after the reset: going on\n");
	}
	say("stm: step: clear events, touch types 30 61 00, calibration 0x13, clear events, scan mode a0 00 01\n");
	if (!stm_write1(FTS_CLEAR_ALL_EVENT) || !stm_write(touchtype, sizeof(touchtype))) {
		return false;
	}
	sleep_ms(10);
	if (!stm_write1(FTS_FORCE_CALIBRATION)) {
		return false;
	}
	sleep_ms(300);
	if (!stm_write1(FTS_CLEAR_ALL_EVENT) || !stm_write(scan, sizeof(scan))) {
		return false;
	}
	sleep_ms(20);
	return true;
}

/*
 * touch_stm_pins=1: the bus pins' and the interrupt pin's configuration and level as the firmware left them, read
 * (TLMM gpio6 SDA, gpio7 SCL, gpio9 interrupt), nothing written. Where each pin is comes from board/tlmm.h: on the
 * a52q the three are in the TLMM's NORTH tile, 0x3906000, 0x3907000, 0x3909000 (spec 027; the read of the linear
 * 0x3406000 that reset the phone was not of a pin). Each pin's 16 KB block (the kernel's page size) is mapped by itself, and only the
 * pin's two words are read.
 */
static void
stm_pins(void)
{
	static const struct { unsigned pin; const char *what; } pin[3] = { { 6, "SDA" }, { 7, "SCL" }, { 9, "interrupt" } };

	if (hakios_board() == NULL || hakios_board()->pins.tlmm == 0) {
		say("stm: pins: the board has no pins { } in its SoC file: not read\n");
		return;
	}
	for (unsigned i = 0; i < 3; i++) {
		uint64_t pa = tlmm_pin_phys(pin[i].pin);
		vm_offset_t page;
		uint32_t cfg, io;

		say("stm: step: reading TLMM gpio%u (%s) at %#llx (configuration) and %#llx (level); nothing written\n",
		    pin[i].pin, pin[i].what, pa, pa + 4);
		/*
		 * (this kernel's pages are 16 KB: the pmap refuses a mapping that is not 16 KB aligned -- "write_pte_fast: PTE
		 * write is unaligned" -- so the 16 KB block that holds the pin is mapped, and only the pin's two words are read)
		 */
		uint64_t block = pa & ~0x3fffULL;

		page = ml_io_map((vm_offset_t)block, 0x4000);
		if (page == 0) {
			say("stm: pins: gpio%u could not be mapped\n", pin[i].pin);
			return;
		}
		cfg = rd(page + (pa - block));
		io = rd(page + (pa - block) + 4);
		/* (no ml_io_unmap: this kernel's I/O mappings are permanent, unmapping one panics in vm_map_delete) */
		/* cfg: [1:0] pull (0 none, 1 down, 2 keeper, 3 up), [5:2] function (1 = qup11, the I2C bus, for gpio6/7), [8:6] drive (2 mA steps - 1), [9] output enable; io: bit 0 the level read, bit 1 the level driven */
		say("stm: pins: gpio%u (%s) cfg %#x (function %u, pull %u, drive %u mA, output %u) io %#x (in %u)\n",
		    pin[i].pin, pin[i].what, cfg, (cfg >> 2) & 0xf, cfg & 3, (((cfg >> 6) & 7) + 1) * 2, (cfg >> 9) & 1, io,
		    io & 1);
	}
}

/*
 * touch_bb=4: the chip started as Samsung's driver starts it, step by step (fts_reinit/fts_init and fts_input_open
 * in fts5cu56a fts_ts.c): system reset and wait for "ready" (fts_systemreset, fts_wait_for_ready); clear events with
 * its echo (fts_command(CLEAR_ALL_EVENT, echo)); touch types 30 61 00 (no echo, 10 ms); force calibration 0x13 with
 * its echo (fts_init); clear events with its echo; scan mode a0 00 01 with its echo (fts_set_scanmode); then what
 * fts_input_open adds: the scan synchronised to the display, 9b 01 (fts_set_hsync_scanmode(NPM_SYNC_SCAN)), and the
 * temperature, 3c NN (fts_set_temp, forced; Samsung's is the battery's in degrees: 25 here). Sense on (0x10) is
 * never sent by Samsung's driver at start (the scan mode starts the scan). Every command is said before it is sent;
 * every event read while waiting is said, decoded (stm_decode).
 */
static uint32_t bb_hsync = 1;           /* touch_bb_hsync: 1 sends 9b 01 (Samsung's), 0 sends 9b 00 (not synchronised), 2 nothing */

static void
stm_bytes(char *out, size_t size, const uint8_t *b, unsigned n)
{
	size_t at = 0;

	out[0] = 0;
	for (unsigned i = 0; i < n && at + 4 < size; i++) {
		at += (size_t)snprintf(out + at, size - at, "%s%02x", i ? " " : "", b[i]);
	}
}

/* a command, said first; false when the bus refused it */
static bool
stm_send(const char *what, const uint8_t *cmd, unsigned n)
{
	char text[32];

	stm_bytes(text, sizeof(text), cmd, n);
	say("stm: bb: step: %s: write %s\n", what, text);
	if (!stm_write(cmd, n)) {
		say("stm: bb: %s: the write failed: %s\n", what, bb_why ? bb_why : "?");
		return false;
	}
	return true;
}

/* fts_fw_wait_for_echo_event: the command, then events read (each said) until its echo 43 01 <command>; `tries' reads, 10 ms apart when empty */
static bool
stm_echo(const char *what, const uint8_t *cmd, unsigned n, unsigned tries)
{
	uint8_t e[FTS_EVENT_SIZE];
	unsigned m = n > 4 ? 4 : n;

	if (!stm_send(what, cmd, n)) {
		return false;
	}
	for (unsigned i = 0; i < tries; i++) {
		if (!stm_read(FTS_READ_ONE_EVENT, e, sizeof(e))) {
			say("stm: bb: %s: reading an event failed: %s\n", what, bb_why ? bb_why : "?");
			return false;
		}
		if (all_zero(e)) {
			sleep_ms(10);
			continue;
		}
		stm_decode(what, e);
		if (e[0] == 0x43 && e[1] == 0x01 && memcmp(e + 2, cmd, m) == 0) {
			return true;
		}
	}
	say("stm: bb: %s: no echo after %u reads\n", what, tries);
	return false;
}

/* fts_wait_for_ready: events read every 20 ms (each said) until "ready" (a status event, information, id 0) */
static bool
stm_ready(void)
{
	uint8_t e[FTS_EVENT_SIZE];

	for (unsigned i = 0; i < 25; i++) {
		if (!stm_read(FTS_READ_ONE_EVENT, e, sizeof(e))) {
			return false;
		}
		if (!all_zero(e)) {
			stm_decode("reset", e);
			if ((e[0] & 3) == EVENT_STATUS && ((e[0] >> 2) & 0xf) == STATUS_INFORMATION && e[1] == INFO_READY) {
				return true;
			}
		}
		sleep_ms(20);
	}
	return false;
}

/* the chip's settings read back once (each a command byte written, then a read after a repeated START); nothing set */
static void
stm_dump(void)
{
	uint8_t b[11] = { 0 };

	say("stm: bb: step: read 0x23 (panel information, 11 bytes: fts_get_channel_info)\n");
	if (stm_read(0x23, b, 11)) {
		say("stm: bb: panel information %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x: %u force (TX) and %u sense (RX) "
		    "channels\n", b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[8], b[9]);
	}
	say("stm: bb: step: read 0x30 (touch types, 2 bytes: FTS_CMD_SET_GET_TOUCHTYPE)\n");
	if (stm_read(FTS_SET_TOUCHTYPE, b, 2)) {
		say("stm: bb: touch types %02x %02x (bits: 0 touch, 1 hover, 2 cover, 3 glove, 4 stylus, 5 palm, 6 wet, 7 proximity; "
		    "set 61 00)\n", b[0], b[1]);
	}
	say("stm: bb: step: read 0x31 (operating mode, 1 byte: FTS_CMD_SET_GET_OPMODE)\n");
	if (stm_read(0x31, b, 1)) {
		say("stm: bb: operating mode %02x (0 normal, 1 low power)\n", b[0]);
	}
	say("stm: bb: step: read 0x32 (charger mode, 1 byte: FTS_CMD_SET_GET_CHARGER_MODE)\n");
	if (stm_read(0x32, b, 1)) {
		say("stm: bb: charger mode %02x (0 none, 1 wired, 2 wireless, 3 battery pack)\n", b[0]);
	}
}

static bool
stm_start_samsung(void)
{
	static const uint8_t reset[] = { 0xfa, 0x20, 0x00, 0x00, 0x24, 0x81 };
	static const uint8_t clear[] = { FTS_CLEAR_ALL_EVENT };
	static const uint8_t touchtype[] = { FTS_SET_TOUCHTYPE, FTS_TOUCHTYPE_DEFAULT, 0x00 };
	static const uint8_t calibrate[] = { FTS_FORCE_CALIBRATION };
	static const uint8_t scan[] = { FTS_SET_SCAN_MODE, 0x00, FTS_SCAN_MS_SS };
	static const uint8_t temperature[] = { 0x3c, 25 };
	uint8_t hsync[2] = { 0x9b, bb_hsync == 0 ? 0x00 : 0x01 };

	if (!stm_send("system reset (fts_systemreset)", reset, sizeof(reset))) {
		return false;
	}
	sleep_ms(10);
	if (!stm_ready()) {
		say("stm: bb: no \"ready\" event within half a second after the reset: going on\n");
	}
	if (!stm_echo("clear events", clear, sizeof(clear), 100)) {
		return false;
	}
	if (!stm_send("touch types (touch, palm, wet)", touchtype, sizeof(touchtype))) {
		return false;
	}
	sleep_ms(10);
	if (!stm_echo("force calibration (fts_init)", calibrate, sizeof(calibrate), 300)) {
		say("stm: bb: going on without the calibration's echo\n");
	}
	if (!stm_echo("clear events", clear, sizeof(clear), 100) ||
	    !stm_echo("scan mode: mutual and self sense (fts_set_scanmode)", scan, sizeof(scan), 100)) {
		return false;
	}
	if (bb_hsync <= 1 &&
	    !stm_send(bb_hsync ? "scan synchronised to the display (fts_set_hsync_scanmode NPM sync)" :
	    "scan not synchronised to the display (touch_bb_hsync=0)", hsync, sizeof(hsync))) {
		return false;
	}
	if (!stm_send("temperature 25 C (fts_set_temp)", temperature, sizeof(temperature))) {
		return false;
	}
	sleep_ms(50);
	stm_dump();
	return true;
}

/*
 * ---- the touch controller's analog supply (touch_avdd; spec 012, 2026-12-02) ------------------------------------
 *
 * avdd = L7C of the PM6150L, "pm6150l_l7": the phone's device tree (touchscreen@49 avdd-supply = <&pm6150l_l7>;
 * rpmh-regulator-ldoc7: qcom,resource-name "ldoc7", qcom,regulator-type "pmic5-ldo", regulator-min-microvolt =
 * regulator-max-microvolt = qcom,init-voltage = 3000000, qcom,init-mode = <2> = RPMH_REGULATOR_MODE_LPM,
 * qcom,supported-modes LPM and HPM, qcom,set 3, regulator-boot-on). Samsung's fts_power_ctrl() only enables it
 * (regulator_enable: no voltage, no load asked), so Android runs it at its init voltage and init mode.
 * The vote is a VRM request (Linux/Samsung rpmh-regulator.c): resource address + 0 voltage in mV, + 4 enable,
 * + 8 mode (PMIC5 LDO: 4 LPM, 7 HPM). RPMh cannot be asked what is voted now: level 1 reads what can be read (the
 * command database's entry, the sequencer's version and its first slot set as left) and says what level 2 writes.
 */
#define AVDD_NAME               "ldoc7"
#define AVDD_MICROVOLTS         3000000u        /* regulator-min-microvolt = regulator-max-microvolt */
#define AVDD_MODE_LPM           4               /* RPMH_REGULATOR_MODE_PMIC5_LDO_LPM: what qcom,init-mode <2> maps to */
#define AVDD_MODE_HPM           7               /* RPMH_REGULATOR_MODE_PMIC5_LDO_HPM */
#define VRM_VOLTAGE_REG         0
#define VRM_ENABLE_REG          4
#define VRM_MODE_REG            8

static void
stm_avdd(uint32_t level)
{
	const struct hakios_board *b = hakios_board();
	const struct cmd_db_header *db;
	const struct cmd_db_entry *entry;
	vm_offset_t rsc, tcs;
	uint32_t base, mode = AVDD_MODE_LPM, wait_ms = 20, drv_id;
	unsigned slave = 0, length = 0;

	/* touch_avdd_mode=N with touch_avdd=2: the PMIC5 LDO mode voted, 4 (low power: Android's, the default) or 7 (high power) */
	PE_parse_boot_argn("touch_avdd_mode", &mode, sizeof(mode));
	/* touch_avdd_wait=MS with touch_avdd=2: how long the supply is given to come up after the vote (default 20 ms, at most 1000) */
	PE_parse_boot_argn("touch_avdd_wait", &wait_ms, sizeof(wait_ms));
	if (mode != AVDD_MODE_LPM && mode != AVDD_MODE_HPM) {
		say("stm: avdd: touch_avdd_mode=%u is neither 4 (LPM) nor 7 (HPM): 4\n", mode);
		mode = AVDD_MODE_LPM;
	}
	wait_ms = wait_ms > 1000 ? 1000 : wait_ms;
	if (b == NULL || b->rpmh.cmd_db == 0 || b->rpmh.rsc == 0 || b->rpmh.cmd_db_size < sizeof(struct cmd_db_header)) {
		say("stm: avdd: the SoC file has no rpmh { }: nothing read, nothing voted\n");
		return;
	}
	say("stm: avdd: step: mapping the command database at %#x (%#x bytes) and the sequencer at %#x; reading only\n",
	    b->rpmh.cmd_db, b->rpmh.cmd_db_size, b->rpmh.rsc);
	db = (const struct cmd_db_header *)ml_io_map_wcomb(b->rpmh.cmd_db, b->rpmh.cmd_db_size);
	rsc = ml_io_map(b->rpmh.rsc, 0x10000);
	if (db == NULL || rsc == 0) {
		say("stm: avdd: could not be mapped\n");
		return;
	}
	if (!hakios_cmd_db_valid(db)) {
		say("stm: avdd: no command database there (magic %02x %02x %02x %02x): nothing voted\n", db->magic[0], db->magic[1],
		    db->magic[2], db->magic[3]);
		return;
	}
	entry = hakios_cmd_db_find(db, b->rpmh.cmd_db_size, AVDD_NAME, CMD_DB_ANY, &slave);
	if (entry == NULL) {
		say("stm: avdd: the command database has no \"%s\": nothing voted\n", AVDD_NAME);
		return;
	}
	(void)hakios_cmd_db_data(db, b->rpmh.cmd_db_size, slave, entry, &length);
	base = entry->address;
	say("stm: avdd: \"%s\" (pm6150l_l7, L7C): RPMh address %#x (kind %u: %s), priority %#x %#x, %u bytes of its own data\n",
	    AVDD_NAME, base, db->slave[slave].id, db->slave[slave].id == CMD_DB_VRM ? "a regulator asked for by voltage" :
	    "NOT a regulator", entry->priority[0], entry->priority[1], length);
	drv_id = rd(rsc + RSC_DRV_ID);
	tcs = rsc + b->rpmh.tcs_offset;
	say("stm: avdd: sequencer DRV_ID %#x (version %u); first slot set (an active one): status %#x (1 idle), control %#x, "
	    "commands enabled %#x\n", drv_id, RSC_MAJOR(drv_id), rd(tcs + RPMH_LAYOUT_V2.status), rd(tcs + RPMH_LAYOUT_V2.control),
	    rd(tcs + RPMH_LAYOUT_V2.cmd_enable));
	for (unsigned i = 0; i < 4; i++) {
		uint32_t at = rd(tcs + RPMH_LAYOUT_V2.msgid + RPMH_LAYOUT_V2.stride * i + 4);

		say("stm: avdd: slot set 0 command %u as left: msgid %#x address %#x data %#x%s\n", i,
		    rd(tcs + RPMH_LAYOUT_V2.msgid + RPMH_LAYOUT_V2.stride * i), at,
		    rd(tcs + RPMH_LAYOUT_V2.msgid + RPMH_LAYOUT_V2.stride * i + 8),
		    (at & ~0xfu) == base ? " (L7C's)" : "");
	}
	say("stm: avdd: RPMh cannot be asked what is voted: touch_avdd=2 writes %#x <- %u (mV: %u uV), %#x <- %u (mode: %s), "
	    "%#x <- 1 (enable), in one request\n", base + VRM_VOLTAGE_REG, AVDD_MICROVOLTS / 1000, AVDD_MICROVOLTS,
	    base + VRM_MODE_REG, mode, mode == AVDD_MODE_LPM ? "LPM, Android's" : "HPM", base + VRM_ENABLE_REG);
	if (level < 2) {
		return;
	}
	if (db->slave[slave].id != CMD_DB_VRM || ((base >> 16) & 0xf) != CMD_DB_VRM) {
		say("stm: avdd: %#x is not a VRM regulator's address: nothing voted\n", base);
		return;
	}
	{
		uint32_t address[3] = { base + VRM_VOLTAGE_REG, base + VRM_MODE_REG, base + VRM_ENABLE_REG };
		uint32_t data[3] = { AVDD_MICROVOLTS / 1000, mode, 1 };
		const char *problem;
		uint64_t t0;

		say("stm: avdd: step: RPMh write %#x <- %u (L7C voltage, mV = %u uV), %#x <- %u (mode), %#x <- 1 (enable), "
		    "through slot set 0 at %#llx\n", address[0], data[0], AVDD_MICROVOLTS, address[1], data[1], address[2],
		    (unsigned long long)b->rpmh.rsc + b->rpmh.tcs_offset);
		t0 = now_us();
		hakios_rpmh_lock();
		problem = hakios_rpmh_send_rsc(rsc, b->rpmh.tcs_offset, address, data, 3);
		hakios_rpmh_unlock();
		say("stm: avdd: RPMh %s after %llu us\n", problem == NULL ? "answered: done (the slot set's completion bit)" : problem,
		    now_us() - t0);
		say("stm: avdd: step: waiting %u ms for the supply to come up (touch_avdd_wait)\n", wait_ms);
		sleep_ms(wait_ms);
	}
}

/* touch_bb: the probe of the address, the identity, then the touches, by hand on gpio6/gpio7 (see the transport above) */
static void
stm_bb_run(uint32_t level)
{
	static const uint8_t others[2] = { 0x48, 0x4a };
	bool nack, is_fts5 = false;
	unsigned idle = 0;

	if (!bb_setup()) {
		return;
	}
	bb_say_levels("before");
	if (touch_mode == -1) {
		say("stm: touch_stm=-1 writes nothing: touch_bb only read the pins (touch_stm=1 touch_bb=N drives the bus)\n");
		return;
	}
	if (!bb_level(BB_P_SCL) && !bb_level(BB_P_SDA)) {
		say("stm: bb: both lines read low at rest: not driven (no pull-up power?)\n");
		return;
	}
	if (!bb_recover()) {
		bb_say_levels("after the recovery");
		return;
	}
	say("stm: bb: step: probe of address 0x%02x (START, address + write, its ACK bit, STOP)\n", STM_ADDRESS);
	if (bb_xfer(STM_ADDRESS, NULL, 0, NULL, 0, &nack)) {
		say("stm: bb: address 0x%02x ACK\n", STM_ADDRESS);
	} else if (nack) {
		say("stm: bb: address 0x%02x NACK (the lines behave: the chip is unpowered, asleep, or elsewhere)\n", STM_ADDRESS);
		for (unsigned i = 0; i < 2; i++) {
			say("stm: bb: step: probe of address 0x%02x (once)\n", others[i]);
			if (bb_xfer(others[i], NULL, 0, NULL, 0, &nack)) {
				say("stm: bb: address 0x%02x ACK\n", others[i]);
			} else {
				say("stm: bb: address 0x%02x %s\n", others[i], nack ? "NACK" : bb_why ? bb_why : "failed");
			}
		}
		bb_say_levels("after");
		return;
	} else {
		say("stm: bb: probe of 0x%02x failed: %s\n", STM_ADDRESS, bb_why ? bb_why : "?");
		bb_say_levels("after");
		return;
	}
	bb_say_levels("after the probe");
	if (level < 2) {
		return;
	}
	stm_bb = true;
	say("stm: bb: step: identity (0x22, then 0x24), each a write of the command and a read after a repeated START\n");
	if (!stm_info(&is_fts5)) {
		bb_say_levels("after");
		return;
	}
	bb_say_levels("after the identity");
	if (level < 3 || !is_fts5) {
		return;
	}
	if (level >= 4) {
		/* touch_bb_hsync=N with touch_bb=4: 1 (the default) sends 9b 01 as Samsung's driver does at open, 0 sends 9b 00 (the scan not synchronised to the display), 2 sends neither */
		PE_parse_boot_argn("touch_bb_hsync", &bb_hsync, sizeof(bb_hsync));
		say("stm: bb: step: the chip started as Samsung's driver starts it (touch_bb=4)\n");
		if (!stm_start_samsung()) {
			say("stm: bb: the chip did not take its start commands: no touches\n");
			bb_say_levels("after");
			return;
		}
	} else if (touch_mode == 2 && !stm_start()) {
		say("stm: bb: the chip did not take its start commands: no touches\n");
		bb_say_levels("after");
		return;
	}
	say("stm: bb: running: events polled by hand every %u ms (%u ms when idle)%s; stops after %u failed transactions in a row\n",
	    STM_POLL_MS, STM_IDLE_POLL_MS, touch_mode == 2 ? "" : " (the chip as the firmware left it: touch_stm=2 starts its scan first)",
	    BB_ERRORS_MAX);
	{
		uint64_t start = now_us(), second = start + 1000000;
		unsigned polls = 0, polls_with = 0, events_then = stm_events_seen, int_said = 0;
		unsigned tx_then = bb_transactions, int_low_polls = 0, safety_polls = 0, finger_polls = 0, int_low_empty = 0;
		uint32_t policy = 1;
		bool int_level = bb_level(BB_P_INT), int_stuck_low = false, said_int_blind = false;
		uint64_t last_bus = start, next_safety = start + STM_SAFETY_US;

		/* touch_poll=N with touch_bb=3/4: 1 (the default) reads the interrupt pin every 2 ms and goes to the bus only when it is low (active low: an event waits), every 8 ms while a finger is down, and every 250 ms regardless; 0: the old fixed polling, every 16 ms (50 ms when idle) */
		PE_parse_boot_argn("touch_poll", &policy, sizeof(policy));
		say("stm: bb: interrupt pin (gpio9) %u at the start of polling; its changes are said (200 at most), and one line a second\n",
		    int_level);
		say("stm: bb: polling: %s\n", policy ? "the interrupt pin every 2 ms (no bus traffic); the bus when it is low (an event "
		    "waits), every 8 ms while a finger is down, every 250 ms regardless (touch_poll=1)" :
		    "fixed, every 16 ms (50 ms when idle) (touch_poll=0)");
		for (;;) {
			bool got = false, now_int, bus = true;
			uint64_t now;

			if (policy) {
				sleep_ms(STM_INT_SAMPLE_MS);    /* (a sleep: the core is iOS's between samples) */
				now_int = bb_level(BB_P_INT);
				now = now_us();
				if (now_int) {
					int_stuck_low = false;
				}
				if (!now_int && !int_stuck_low) {
					int_low_polls++;
				} else if (stm_fingers != 0 && now - last_bus >= STM_FINGER_US) {
					finger_polls++;
				} else if (now >= next_safety) {
					safety_polls++;
				} else {
					bus = false;
				}
			} else {
				now_int = bb_level(BB_P_INT);
				now = now_us();
			}
			if (bus) {
				bool int_before = now_int;

				got = stm_poll();
				polls++;
				polls_with += got;
				last_bus = now_us();
				next_safety = last_bus + STM_SAFETY_US;
				if (policy && !int_before && !int_stuck_low) {
					int_low_empty = got ? 0 : int_low_empty + 1;
					if (int_low_empty >= 10) {
						int_stuck_low = true;
						int_low_empty = 0;
						say("stm: bb: the interrupt pin reads low but the chip has no events (10 times in a row): taken as "
						    "stuck low until it reads high again; meanwhile the bus every 250 ms (8 ms with a finger down)\n");
					}
				}
				if (policy && got && int_before && !said_int_blind && stm_fingers == 0) {
					said_int_blind = true;
					say("stm: bb: a poll found events while the interrupt pin read high: if the pin never goes low, touches are "
					    "only seen by the 250 ms safety polls (touch_poll=0 polls every 16 ms)\n");
				}
				now_int = bb_level(BB_P_INT);
				now = now_us();
			}
			if (now_int != int_level) {
				if (int_said < 200) {
					say("stm: bb: interrupt pin %u -> %u at %llu ms\n", int_level, now_int, (now - start) / 1000);
				} else if (int_said == 200) {
					say("stm: bb: interrupt pin: 200 changes said; no more\n");
				}
				int_said++;
				int_level = now_int;
			}
			if (now >= second) {
				say("stm: bb: last second: %u polls, %u with events, %u events; bus transactions %u, INT-low polls %u, "
				    "safety polls %u, finger-down polls %u; interrupt pin %u, %u changes so far\n", polls, polls_with,
				    stm_events_seen - events_then, bb_transactions - tx_then, int_low_polls, safety_polls, finger_polls,
				    now_int, int_said);
				polls = polls_with = int_low_polls = safety_polls = finger_polls = 0;
				events_then = stm_events_seen;
				tx_then = bb_transactions;
				second = now + 1000000;
			}
			if (got) {
				idle = 0;
			} else if (bus && idle < STM_IDLE_POLLS) {
				idle++;
			}
			if (bb_errors_in_row >= BB_ERRORS_MAX) {
				say("stm: bb: %u transactions failed in a row (last: %s): polling stops\n", bb_errors_in_row,
				    bb_why ? bb_why : "?");
				bb_say_levels("at the stop");
				return;
			}
			if (!policy) {
				sleep_ms(idle < STM_IDLE_POLLS ? STM_POLL_MS : STM_IDLE_POLL_MS);
			}
		}
	}
}

static void
stm_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint32_t gpi_level = 0, pins = 0, fifo = 0, bb = 0, avdd = 0;
	int gpii_wanted = -1;
	bool is_fts5;
	const char *why;
	unsigned idle = 0;

	/* touch_gpi=N on an engine without a FIFO: 1 surveys the GPI path (reads only; also dumps the SMMU's stream-match groups, the banks they use and its fault registers: spec 027 X1), 2 runs it, 3 also votes its clocks, 4 also when the SMMU's verdict is not "untranslated" (board/gpi.h) */
	PE_parse_boot_argn("touch_gpi", &gpi_level, sizeof(gpi_level));
	/* touch_gpii=N uses GPII N of the GPI block (one of its qcom,gpii-mask), instead of the first free one */
	PE_parse_boot_argn("touch_gpii", &gpii_wanted, sizeof(gpii_wanted));
	/* touch_fifo=N on an engine the firmware gave to the GSI: its clocks voted, then 1 switches it back to FIFO mode as Linux's geni_se_select_fifo_mode() does, 2 also clears the firmware loader's FIFO-disable bit (+0x2008, which the secure side may guard); each write said first; then the FIFO path, no GPI, no SMMU */
	PE_parse_boot_argn("touch_fifo", &fifo, sizeof(fifo));
	/* touch_stm_pins=1 reads the bus pins' and the interrupt pin's configuration and level (gpio6, gpio7, gpio9; board/tlmm.h's tiles) and says them; nothing is written */
	PE_parse_boot_argn("touch_stm_pins", &pins, sizeof(pins));
	/* touch_bb=N: I2C by hand on the bus's pins gpio6/gpio7 (open drain, about 100 kHz), instead of the serial engine; needs touch_stm=1 or 2 (with touch_stm=-1 only the pins are read): 1 probes address 0x49 (START, address, ACK, STOP; on a NACK 0x48 and 0x4a once each), 2 also reads the identity (0x22, 0x24), 3 also polls the touches (touch_stm=2 first starts the chip's scan), 4 starts the chip as Samsung's driver does (echo waits, 9b sync scan, 3c temperature; reads back panel info, touch types, operating and charger modes) and polls; while polling the interrupt pin's changes and one line a second are said; every pin write said first (spec 027 route F) */
	PE_parse_boot_argn("touch_bb", &bb, sizeof(bb));
	/* touch_avdd=N, before anything else of the touch: 1 reads what can be known of the touch controller's analog supply (L7C, "ldoc7": the command database's entry, the RPMh sequencer as left) and says what 2 would write; 2 also votes it on through RPMh at the device tree's 3.0 V (each write said first), then waits touch_avdd_wait ms; with touch_stm=-1 only 1 is done */
	PE_parse_boot_argn("touch_avdd", &avdd, sizeof(avdd));
	if (avdd != 0) {
		if (touch_mode == -1 && avdd > 1) {
			say("stm: touch_stm=-1 writes nothing: touch_avdd only reads\n");
			avdd = 1;
		}
		stm_avdd(avdd);
	}

	se = ml_io_map(STM_SE_PHYS, STM_SE_SIZE);
	if (pins == 1) {
		stm_pins();
	}
	if (bb != 0) {
		/* (the serial engine is not used at all on this path: no GPI, no FIFO, no SMMU) */
		stm_bb_run(bb);
		thread_terminate(current_thread());
	}
	why = geni_i2c_init();
	if (why != 0 && (rd(GENI_I2C_IF_DISABLE_RO) & 1) &&
	    ((rd(GENI_I2C_FW_REVISION_RO) >> 8) & 0xff) == GENI_I2C_PROTOCOL) {
		/* the engine belongs to the GSI: taken back to FIFO mode (touch_fifo), or GPI DMA, or nothing */
		if (fifo != 0 && touch_mode == -1) {
			say("stm: touch_stm=-1 writes nothing: touch_fifo is not done\n");
			thread_terminate(current_thread());
		}
		if (fifo != 0) {
			int level;

			if (!hakios_gpi_clocks(&stm_bus, true)) {
				say("stm: fifo: the bus's clocks do not run: nothing more is written\n");
				thread_terminate(current_thread());
			}
			level = hakios_gpi_engine_level(&stm_bus, 19200000);
			if (level < 0) {
				say("stm: fifo: no 19.2 MHz level for the engine's clock: nothing more is written\n");
				thread_terminate(current_thread());
			}
			geni_i2c_clk_sel = (uint32_t)level;
			say("stm: fifo: step: engine %#x back to FIFO mode (touch_fifo=%u), clock level %d\n", STM_SE_PHYS, fifo, level);
			if (!geni_i2c_fifo_reclaim(fifo)) {
				say("stm: fifo: the engine stays GSI-only: no touch over FIFO\n");
				thread_terminate(current_thread());
			}
			why = geni_i2c_init();
			if (why != 0) {
				say("stm: fifo: the engine is still not usable: %s\n", why);
				thread_terminate(current_thread());
			}
			say("stm: the touch bus runs in FIFO mode (fifo depth %u words)\n", geni_i2c_fifo_depth);
		} else {
			if (touch_mode == -1 && gpi_level > HAKIOS_GPI_SURVEY) {
				say("stm: touch_stm=-1 writes nothing: the GPI path is only surveyed\n");
				gpi_level = HAKIOS_GPI_SURVEY;
			}
			if (gpi_level == 0) {
				say("stm: the touch bus's FIFO is disabled: it needs GPI DMA (touch_gpi=1 surveys it, touch_gpi=2 runs it)\n");
				thread_terminate(current_thread());
			}
			if (gpi_level == HAKIOS_GPI_SURVEY) {
				(void)hakios_gpi_survey(&stm_bus, gpi_level, gpii_wanted);
				thread_terminate(current_thread());
			}
			why = hakios_gpi_i2c_start(&stm_bus, gpi_level, gpii_wanted);
			if (why != NULL) {
				say("stm: the touch bus through GPI DMA is not ready: %s: nothing is touched\n", why);
				thread_terminate(current_thread());
			}
			geni_i2c_gpi_mode = true;
			say("stm: the touch bus runs through GPI DMA\n");
		}
	} else if (why != 0) {
		/* (reads only: the three registers the check looks at, as the engine has them) */
		say("stm: the touch bus is not ready: %s (fw 0x%08x, if-disable 0x%08x, hw-param-0 0x%08x): nothing is touched\n",
		    why, rd(GENI_I2C_FW_REVISION_RO), rd(GENI_I2C_IF_DISABLE_RO), rd(GENI_I2C_HW_PARAM_0));
		thread_terminate(current_thread());
	}
	if (!stm_info(&is_fts5) || touch_mode != 2 || !is_fts5) {
		/* touch_stm=-1 or 1: the identity only; the chip is left as it was */
		thread_terminate(current_thread());
	}
	if (!stm_start()) {
		say("stm: the chip did not take its start commands: no touches\n");
		thread_terminate(current_thread());
	}
	say("stm: running: touches to /dev/hakios-touch (polled every %u ms)\n", STM_POLL_MS);
	hakios_gpi_quiet(true);
	for (;;) {
		if (stm_poll()) {
			idle = 0;
		} else if (idle < STM_IDLE_POLLS) {
			idle++;
		}
		sleep_ms(idle < STM_IDLE_POLLS ? STM_POLL_MS : STM_IDLE_POLL_MS);
	}
}

void
hakios_stm_fts_init(void)
{
	thread_t thread;

	/* touch_stm=N: -1 looks only (nothing written), 1 reads the STM chip's identity, 2 also runs it and posts its touches */
	if (!PE_parse_boot_argn("touch_stm", &touch_mode, sizeof(touch_mode)) || touch_mode == 0) {
		return;
	}
	if (kernel_thread_start(stm_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		say("stm: could not start the touch thread\n");
	}
}
