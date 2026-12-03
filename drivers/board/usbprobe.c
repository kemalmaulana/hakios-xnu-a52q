/*
 * The USB controller, read-only (boot-arg usbprobe=1; spec 036 stage 1 of spec 033): the state the firmware leaves the
 * controller in, said in the log. The hardware is a Synopsys DWC3 USB core (its register layout is Synopsys's, as
 * mainline Linux's dwc3/core.h has it) behind a Qualcomm wrapper (the QSCRATCH registers, as dwc3-qcom.c uses them)
 * and a QUSB2 high-speed PHY, all on the SM7125. Where each number comes from (spec 033, section 2):
 *   - the GCC (clocks { gcc } in the SoC file) and its USB30_PRIM power switch and clock branches: mainline gcc-sc7180.c;
 *   - the DWC3 core and the wrapper (usb { dwc3, wrapper }): mainline sc7180.dtsi usb_1, and the stock device tree's usb0;
 *   - the HS PHY (usb { hs-phy }): the stock device tree's usb-phy node. Its page also holds the EUD: only the listed
 *     offsets are read.
 * Nothing is written. Each read is said before it is made, and the DWC3, the wrapper and the PHY are read only when the
 * power switch and the clocks before them are on: a read of a gated block can reset the phone.
 */
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdbool.h>

#include "board.h"
#include "kernel.h"
#include "log.h"
#include "mmio.h"

#define tell hakios_say

#define PAGE            0x4000u         /* the kernel's page (16 KB): the granule ml_io_map() maps in */
#define GCC_MAP_SIZE    0x84000u        /* 16 KB multiple that reaches the highest GCC register read here (+0x8201c) */
#define DWC3_MAP_SIZE   0x10000u        /* the DWC3 core's registers: 64 KB, four pages */

/* the last read, printed on the line of the next read (before it is made): each value is in the log before the next read */
static struct {
	char name[32];
	uint32_t value;
	bool set;
} last;

enum {
	D_GSNPSID, D_GCTL, D_GSTS, D_GUSB2PHYCFG, D_GUSB3PIPECTL, D_GUCTL1,
	D_GHWPARAMS0, D_GHWPARAMS1, D_GHWPARAMS2, D_GHWPARAMS3,
	D_GHWPARAMS4, D_GHWPARAMS5, D_GHWPARAMS6, D_GHWPARAMS7,
	D_DCFG, D_DCTL, D_DEVTEN, D_DSTS, D_DALEPENA,
	D_GEVNTADRLO, D_GEVNTADRHI, D_GEVNTSIZ, D_GEVNTCOUNT,
	D_COUNT
};

static const struct {
	const char *name;
	uint32_t offset;
} dwc3_regs[D_COUNT] = {
	[D_GSNPSID] = { "GSNPSID", 0xc120 },
	[D_GCTL] = { "GCTL", 0xc110 },
	[D_GSTS] = { "GSTS", 0xc118 },
	[D_GUSB2PHYCFG] = { "GUSB2PHYCFG0", 0xc200 },
	[D_GUSB3PIPECTL] = { "GUSB3PIPECTL0", 0xc2c0 },
	[D_GUCTL1] = { "GUCTL1", 0xc11c },
	[D_GHWPARAMS0] = { "GHWPARAMS0", 0xc140 },
	[D_GHWPARAMS1] = { "GHWPARAMS1", 0xc144 },
	[D_GHWPARAMS2] = { "GHWPARAMS2", 0xc148 },
	[D_GHWPARAMS3] = { "GHWPARAMS3", 0xc14c },
	[D_GHWPARAMS4] = { "GHWPARAMS4", 0xc150 },
	[D_GHWPARAMS5] = { "GHWPARAMS5", 0xc154 },
	[D_GHWPARAMS6] = { "GHWPARAMS6", 0xc158 },
	[D_GHWPARAMS7] = { "GHWPARAMS7", 0xc15c },
	[D_DCFG] = { "DCFG", 0xc700 },
	[D_DCTL] = { "DCTL", 0xc704 },
	[D_DEVTEN] = { "DEVTEN", 0xc708 },
	[D_DSTS] = { "DSTS", 0xc70c },
	[D_DALEPENA] = { "DALEPENA", 0xc720 },
	[D_GEVNTADRLO] = { "GEVNTADRLO", 0xc400 },
	[D_GEVNTADRHI] = { "GEVNTADRHI", 0xc404 },
	[D_GEVNTSIZ] = { "GEVNTSIZ", 0xc408 },
	[D_GEVNTCOUNT] = { "GEVNTCOUNT", 0xc40c },
};

/* the GCC's USB30_PRIM power switch is at +0xf004 (bit 31: on); these are the clock branches (bit 31: clock off) */
#define GDSCR_OFFSET    0xf004u

static const struct {
	const char *name;
	uint32_t offset;
	bool gate;                      /* a clock the DWC3 cannot run without: off here, the probe stops */
} clock_branches[] = {
	{ "master CBCR", 0xf010, true },
	{ "sleep CBCR", 0xf014, true },
	{ "mock_utmi CBCR", 0xf018, true },
	{ "cfg-noc axi CBCR", 0x502c, true },
	{ "aggre axi CBCR", 0x8201c, false },
	{ "ahb2phy CBCR", 0x6a004, false },
	{ "phy aux CBCR", 0xf050, false },
	{ "com_aux CBCR", 0xf054, false },
	{ "pipe CBCR", 0xf058, false },
};

static const struct {
	const char *name;
	uint32_t offset;
} qscratch[] = {
	{ "QSCRATCH+0x08", 0x08 },
	{ "QSCRATCH+0x10", 0x10 },
	{ "QSCRATCH+0x30", 0x30 },
};

/* one read: said first (with the last read's value), then made; the value is kept for the line of the next read */
static uint32_t
read_step(const char *name, vm_offset_t where, uint64_t phys)
{
	uint32_t value;

	if (last.set) {
		tell("usbprobe: step: %s at %#llx; last: %s = %#010x\n", name, (unsigned long long)phys, last.name, last.value);
	} else {
		tell("usbprobe: step: %s at %#llx\n", name, (unsigned long long)phys);
	}
	value = rd(where);
	snprintf(last.name, sizeof(last.name), "%s", name);
	last.value = value;
	last.set = true;
	return value;
}

/* the last read's value, when no read follows it */
static void
last_flush(void)
{
	if (last.set) {
		tell("usbprobe: %s = %#010x\n", last.name, last.value);
		last.set = false;
	}
}

/* the decodes, as the DWC3 databook has them (mainline dwc3/core.h) */
static const char *
prtcap_name(uint32_t v)
{
	static const char *const names[] = { "none", "host", "device", "OTG" };

	return names[v & 3];
}

static const char *
ramclk_name(uint32_t v)
{
	static const char *const names[] = { "bus clock", "pipe clock", "pipe-half clock", "reserved" };

	return names[v & 3];
}

static const char *
speed_name(uint32_t v)
{
	switch (v & 7) {
	case 0: return "high-speed";
	case 1: case 3: return "full-speed";
	case 2: return "low-speed";
	case 4: return "super-speed";
	case 5: return "super-speed plus";
	default: return "other";
	}
}

static const char *
link_name(uint32_t v)
{
	switch (v & 0xf) {
	case 0: return "U0";
	case 1: return "U1";
	case 2: return "U2";
	case 3: return "U3";
	case 5: return "Rx.Detect";
	case 7: return "Polling";
	case 8: return "Recovery";
	case 0xa: return "Compliance";
	case 0xb: return "Loopback";
	case 0xe: return "Reset";
	case 0xf: return "Resume";
	default: return "other";
	}
}

/*
 * boot-arg usbprobe=1: the GCC's USB power switch and clock branches first. If the switch or a gating clock is off, the
 * probe stops there and reads nothing else. Otherwise the DWC3 core, the wrapper's QSCRATCH and the HS PHY's listed
 * offsets are read, each said before it is made.
 */
void
hakios_usbprobe(void)
{
	uint32_t probe = 0;
	const struct hakios_board *b = hakios_board();
	uint64_t gcc_phys, wrapper_phys, phy_phys;
	vm_offset_t gcc, dwc3, wrapper_page, wrapper, phy_page, phy;
	uint32_t gdscr, cbcr[sizeof(clock_branches) / sizeof(clock_branches[0])], dv[D_COUNT];
	bool stop = false;
	size_t i;
	uint32_t off;

	if (!PE_parse_boot_argn("usbprobe", &probe, sizeof(probe)) || probe != 1) {
		return;
	}
	if (b == NULL || b->clocks.gcc == 0 || b->usb.dwc3 == 0 || b->usb.wrapper == 0 || b->usb.hs_phy == 0) {
		tell("usbprobe: not done: the SoC file needs usb { dwc3, wrapper, hs-phy } and clocks { gcc }\n");
		return;
	}

	/* step 1: the GCC */
	gcc_phys = b->clocks.gcc;
	gcc = ml_io_map((vm_offset_t)gcc_phys, GCC_MAP_SIZE);
	if (gcc == 0) {
		tell("usbprobe: stopped: the GCC cannot be mapped: nothing else read\n");
		return;
	}
	gdscr = read_step("USB30_PRIM GDSCR", gcc + GDSCR_OFFSET, gcc_phys + GDSCR_OFFSET);
	for (i = 0; i < sizeof(clock_branches) / sizeof(clock_branches[0]); i++) {
		cbcr[i] = read_step(clock_branches[i].name, gcc + clock_branches[i].offset, gcc_phys + clock_branches[i].offset);
	}
	last_flush();

	if ((gdscr >> 31) & 1) {
		tell("usbprobe: USB30_PRIM power switch: on\n");
	} else {
		tell("usbprobe: USB30_PRIM power switch: OFF\n");
		stop = true;
	}
	for (i = 0; i < sizeof(clock_branches) / sizeof(clock_branches[0]); i++) {
		if ((cbcr[i] >> 31) & 1) {
			tell("usbprobe: clock off: %s\n", clock_branches[i].name);
			stop = stop || clock_branches[i].gate;
		}
	}
	if (stop) {
		tell("usbprobe: stopped: nothing else read\n");
		return;
	}

	/* step 2: the DWC3 core */
	dwc3 = ml_io_map((vm_offset_t)b->usb.dwc3, DWC3_MAP_SIZE);
	if (dwc3 == 0) {
		tell("usbprobe: stopped: the DWC3 core cannot be mapped: nothing else read\n");
		return;
	}
	for (i = 0; i < (size_t)D_COUNT; i++) {
		dv[i] = read_step(dwc3_regs[i].name, dwc3 + dwc3_regs[i].offset, b->usb.dwc3 + dwc3_regs[i].offset);
	}
	last_flush();
	tell("usbprobe: GCTL: PRTCAPDIR %u (%s), RAMCLKSEL %u (%s)\n",
	    (dv[D_GCTL] >> 12) & 3, prtcap_name((dv[D_GCTL] >> 12) & 3),
	    (dv[D_GCTL] >> 6) & 3, ramclk_name((dv[D_GCTL] >> 6) & 3));
	tell("usbprobe: DSTS: device speed %u (%s), link state %#x (%s)\n",
	    dv[D_DSTS] & 7, speed_name(dv[D_DSTS]), (dv[D_DSTS] >> 18) & 0xf, link_name(dv[D_DSTS] >> 18));

	/* step 3: the wrapper's QSCRATCH (its registers start at 0xa6f8800, inside the 16 KB page below it) */
	wrapper_phys = b->usb.wrapper;
	wrapper_page = ml_io_map((vm_offset_t)(wrapper_phys & ~(uint64_t)(PAGE - 1)), PAGE);
	if (wrapper_page == 0) {
		tell("usbprobe: stopped: the wrapper cannot be mapped: nothing else read\n");
		return;
	}
	wrapper = wrapper_page + (vm_offset_t)(wrapper_phys & (PAGE - 1));
	for (i = 0; i < sizeof(qscratch) / sizeof(qscratch[0]); i++) {
		read_step(qscratch[i].name, wrapper + qscratch[i].offset, wrapper_phys + qscratch[i].offset);
	}
	last_flush();

	/* step 3, the HS PHY: its 16 words from +0x00 to +0x3c, and no other offset (the page holds the EUD) */
	phy_phys = b->usb.hs_phy;
	phy_page = ml_io_map((vm_offset_t)(phy_phys & ~(uint64_t)(PAGE - 1)), PAGE);
	if (phy_page == 0) {
		tell("usbprobe: stopped: the HS PHY cannot be mapped: nothing else read\n");
		return;
	}
	phy = phy_page + (vm_offset_t)(phy_phys & (PAGE - 1));
	for (off = 0; off <= 0x3c; off += 4) {
		char name[24];

		snprintf(name, sizeof(name), "HS PHY+%#04x", off);
		read_step(name, phy + off, phy_phys + off);
	}
	last_flush();

	tell("usbprobe: done (nothing written)\n");
}
