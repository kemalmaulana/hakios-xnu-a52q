/*
 * USB stages 3a, 3b and 3c (spec 038, spec 041): the kernel's side of the handshake that gives it the USB controller,
 * the first writes to the controller, and the enumeration of the phone as a CDC-ECM device.
 *
 * The loader owns the controller through UEFI's USB driver and keeps its fastboot on it; a kernel that wants
 * the controller must ask first, or both would drive the same hardware. This file asks: it claims the controller
 * through the loader's mailbox (loader_usb_claim), holds it (10 s in stages 1 and 2) and gives it back.
 *
 * Stage 1 touches nothing of the controller: no DWC3 register is read or written, so a failed handshake leaves
 * the bus exactly as the loader had it.
 *
 * Stage 2 (usbnet_stage=2), after the claim is acknowledged, takes the controller's event path: it halts the DWC3
 * core, disables its endpoints, masks its device events and installs the kernel's own event buffer. The registers
 * written are DCTL, DALEPENA, DEVTEN, GEVNTADRLO/HI, GEVNTSIZ and GEVNTCOUNT. The only other writes are the endpoint
 * commands of the halt fallback (DEPCMDPAR0/1/2 and DEPCMD of physical endpoints 0 to 3), sent only when the core
 * does not halt after RUN_STOP is cleared. Nothing else (not DCFG, GCTL, the GUSB* registers, the wrapper, the PHY
 * or the GCC) is written. Every write is said before it is made. Then the hold and the release are the same as in
 * stage 1.
 *
 * Stage 3 (usbnet_stage=3) runs the stage 2 halt, then the control page before the event buffer (control_page_get),
 * the descriptors, and the DWC3 device layer (drivers/board/usbnet_dwc3.c, spec 041). The registers written by the
 * device layer are those of spec 041 sections 2 to 5: DCFG (DEVADDR bits only, then SET_ADDRESS), DCTL (RUN_STOP set
 * for enumeration and cleared again at the release), DEVTEN, DALEPENA, GEVNTCOUNT, the endpoint command registers
 * DEPCMDPAR0-2 and DEPCMD of physical endpoints 0, 1, 2, 3 and 7, and the TRBs in the control page. This file writes
 * no register of its own in stage 3. usbnet_step=1 stops before RUN_STOP (prepare only); usbnet_step=2 (the default)
 * enumerates. The bounds (spec 041 section 5): the release starts at the latest 55 s after the claim is acknowledged,
 * so claim to release stays within 60 s; if the core is not configured 20 s after the connect call, polling stops
 * there. The 5 s connect bound is the device layer's. There is no fixed hold in stage 3: enumeration runs until the
 * core is configured or a bound ends it.
 *
 * Stage 4 (usbnet_stage=4, spec 042, 4d) is stage 3 plus the network side and the data path. Before the device layer
 * is prepared, the link is made: en2 is attached down with the phone's MAC (hakios_net_attach, drivers/board/net.c)
 * and given 192.168.7.2/24 (hakios_net_set_ipv4_unit). With usbnet_step=2 (the default) the device layer then moves
 * Ethernet frames on physical endpoints 2, 3 and 7 (drivers/board/usbnet_dwc3.c, spec 042 sections 2 and 2.3), and the
 * link comes up when the host selects alt 1; usbnet_step=1 enumerates and sets the address but starts no data
 * endpoint. The controller is held for usbnet_hold seconds after the claim is acknowledged (the default is 300), so the
 * host can ping 192.168.7.2 meanwhile; the hold is cut short 15 s before loader_return_after when that is set, and the
 * cut is logged. How a run ends: at the end of the hold the link goes down, the device layer is quiesced and the
 * controller is given back, then `usbnet: done`. Ending earlier takes a power cycle (hold power and volume-down).
 * Stage 4 writes the stage 3 registers, the endpoint commands and TRBs of physical 2, 3 and 7, the control page at
 * 0x020-0x04f and 0x1000-0x380f, and the link state and address of en2.
 *
 * Boot-arg usbnet=1 turns it on; usbnet_stage=N chooses the stage (1 to 4 are implemented here); usbnet_step=N
 * (1 or 2) is read with stages 3 and 4; usbnet_hold=SECONDS is read with stage 4 only (default 300, accepted 30 to
 * 3600); usbnet_speed=0|1 is read with stage 4 only (1 asks for the optional SPEED_CHANGE notification, default 0).
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <stdbool.h>
#include <vm/memory_types.h>

#include "board.h"
#include "kernel.h"
#include "log.h"
#include <sys/board/net.h>
#include "usbnet_desc.h"
#include "usbnet_dwc3.h"
/* each write is followed by dsb sy: the register writes of stage 2 reach the device in the order of the sequence */
#define HAKIOS_MMIO_SYNC
#include "mmio.h"

/* (which goes to the loader's log as well: the kernel's own log of a run keeps only its end) */
#define tell hakios_say

extern int loader_usb_claim(unsigned timeout_ms);      /* arch/arm64/kernel/loader_return.c */
extern int loader_usb_release(unsigned timeout_ms);    /* arch/arm64/kernel/loader_return.c */

#define PAGE_BYTES      0x4000u         /* the kernel's page (16 KB): the event buffer's allocation */
#define DWC3_MAP_SIZE   0x10000u        /* the DWC3 core's registers: 64 KB, four pages (the highest one used is +0xc83c) */
#define EVENT_BYTES     4096u           /* the event buffer the controller is given (GEVNTSIZ bits 15:0) */
#define GEVNTSIZ_MASK   0x80000000u     /* GEVNTSIZ bit 31: the event interrupt masked (the kernel polls the buffer) */
#define DCTL_RUN_STOP   0x80000000u     /* DCTL bit 31 */
#define DSTS_DEVCTRLHLT 0x00400000u     /* DSTS bit 22: the controller has halted */
#define DEPCMD_ENDTRANSFER   8u                 /* DEPCMD command code (bits 3:0): end the endpoint's transfer */
#define DEPCMD_HIPRI_FORCERM (1u << 11)         /* DEPCMD bit 11: high priority, remove the transfer by force */
#define DEPCMD_CMDACT   (1u << 10)              /* DEPCMD bit 10: the command is active until the core clears it */

/* the DWC3 core's registers used here (Synopsys offsets, as the read-only probe in usbprobe.c has them) */
#define R_DCTL          0xc704u
#define R_DSTS          0xc70cu
#define R_DEVTEN        0xc708u
#define R_DALEPENA      0xc720u
#define R_GEVNTADRLO    0xc400u
#define R_GEVNTADRHI    0xc404u
#define R_GEVNTSIZ      0xc408u
#define R_GEVNTCOUNT    0xc40cu
/* physical endpoint n's command registers at R_DEPCMD_BASE + 0x10 * n: DEPCMDPAR2 +0x0, DEPCMDPAR1 +0x4, DEPCMDPAR0 +0x8, DEPCMD +0xc */
#define R_DEPCMD_BASE   0xc800u

static uint32_t usbnet_stage_wanted = 1;        /* set by hakios_usbnet_start() before the thread starts */
static uint32_t usbnet_step_wanted = 2;         /* stages 3, 4: 1 prepares (3) or enumerates, no data (4); 2 enumerates (usbnet_step=) */
static uint32_t usbnet_hold_wanted = 300;       /* stage 4 only: seconds the controller is held after the claim (usbnet_hold=) */
static uint32_t usbnet_speed_wanted = 0;        /* stage 4 only: 1 asks for the optional SPEED_CHANGE notification (usbnet_speed=) */

/*
 * en2, the USB CDC-ECM interface (spec 042, section 3). It is static because net.c keeps the pointer for the life of the
 * run. The MAC is filled at run time by usbnet_mac() (it needs usbnet_desc_init first); the link is attached down, and
 * the usbnet thread delivers frames itself, so there is no poll callback. Unit 2 is en2 (include/board/net.h).
 */
static struct hakios_net_link usbnet_link = {
	.name = "USB CDC-ECM",
	.unit = 2,
	.wireless = false,
	.up = false,
	.transmit = usbnet_dwc3_transmit,
	.poll = NULL,
};
static vm_offset_t dwc3;                        /* the DWC3 core, mapped once and never unmapped */
static uint64_t event_pa;                       /* the event buffer's physical address (below 4 GB) */
static vm_offset_t event_va;                    /* its uncached mapping, for the reads that come after stage 2 */
static uint64_t ctl_pa;                         /* the control page's physical address: the 16 KB before the event buffer */
static vm_offset_t ctl_va;                      /* its uncached mapping (stage 3) */

/*
 * The event buffer: the last 16 KB page of the loader's lowdma window (spec 038, 3b; the window is spec 033 section 2).
 * The loader keeps 128 MB of memory below 4 GB for devices that take 32-bit addresses and hands it over as boot-arg
 * lowdma=ADDRESS lowdma_mb=MB (arch/arm64/boot/src/run.c, window.c). The window is RAM outside the kernel's own memory,
 * which the kernel maps Normal non-cacheable (kernel/patches/0002-platform-arm64.patch, wimg_to_pte), so the page is
 * written through the uncached mapping below and needs no cache maintenance. Nothing is written to the controller here.
 */
static bool
event_buffer_get(void)
{
	uint64_t base = 0;
	uint32_t mb = 0;
	volatile uint32_t *p;
	size_t i;

	if (!PE_parse_boot_argn("lowdma", &base, sizeof(base)) || base == 0 ||
	    !PE_parse_boot_argn("lowdma_mb", &mb, sizeof(mb)) || mb == 0) {
		tell("usbnet: no lowdma window in the boot arguments: nothing written\n");
		return false;
	}
	event_pa = base + (uint64_t)mb * 0x100000u - PAGE_BYTES;
	event_va = ml_io_map_unmappable((vm_offset_t)event_pa, PAGE_BYTES, VM_WIMG_WCOMB);
	if (event_va == 0) {
		tell("usbnet: the event buffer at physical %#llx cannot be mapped: nothing written\n", (unsigned long long)event_pa);
		event_pa = 0;
		return false;
	}
	p = (volatile uint32_t *)event_va;
	for (i = 0; i < PAGE_BYTES / sizeof(uint32_t); i++) {
		p[i] = 0;
	}
	tell("usbnet: event buffer at physical %#llx (the last page of the lowdma window)\n", (unsigned long long)event_pa);
	return true;
}

/* the clock in milliseconds since boot, read as loader_return.c reads it */
static uint64_t
usbnet_now_ms(void)
{
	uint64_t uptime, ns;

	clock_get_uptime(&uptime);
	absolutetime_to_nanoseconds(uptime, &ns);
	return ns / NSEC_PER_MSEC;
}

/*
 * The control page (stage 3, spec 041 section 1): the 16 KB page before the event buffer, in the same lowdma window. It
 * holds the controller's TRBs, the setup packet and the control data buffers. It is written only through this uncached
 * mapping, as the event page is, so it needs no cache maintenance. Mapped and zeroed here, never unmapped. Nothing is
 * written to the controller here. It is placed by the event buffer, so it runs only after event_buffer_get().
 */
static bool
control_page_get(void)
{
	volatile uint32_t *p;
	size_t i;

	if (event_va == 0 || event_pa == 0) {
		tell("usbnet: the control page is placed after the event buffer, which is not set up: nothing written\n");
		return false;
	}
	ctl_pa = event_pa - PAGE_BYTES;
	ctl_va = ml_io_map_unmappable((vm_offset_t)ctl_pa, PAGE_BYTES, VM_WIMG_WCOMB);
	if (ctl_va == 0) {
		tell("usbnet: the control page at physical %#llx cannot be mapped: nothing written\n", (unsigned long long)ctl_pa);
		ctl_pa = 0;
		return false;
	}
	p = (volatile uint32_t *)ctl_va;
	for (i = 0; i < PAGE_BYTES / sizeof(uint32_t); i++) {
		p[i] = 0;
	}
	tell("usbnet: control page at physical %#llx\n", (unsigned long long)ctl_pa);
	return true;
}

/* one register write: the old value is read and said with the new one, before the write is made */
static void
write_step(const char *name, uint32_t offset, uint32_t value)
{
	uint32_t was = rd(dwc3 + offset);

	tell("usbnet: step: %s <- %#x (was %#x)\n", name, value, was);
	wr(dwc3 + offset, value);
}

/*
 * Waits for DSTS.DEVCTRLHLT (bit 22), which the core sets once it has stopped taking transfers after RUN_STOP is
 * cleared. Polled every 1 ms so the log says how long the halt took, and a halt that is already there costs no delay.
 */
static bool
wait_halt(unsigned max_ms)
{
	unsigned ms;
	uint32_t dsts;

	for (ms = 0;; ms++) {
		dsts = rd(dwc3 + R_DSTS);
		if ((dsts & DSTS_DEVCTRLHLT) != 0) {
			tell("usbnet: controller halted after %u ms (DSTS %#x)\n", ms, dsts);
			return true;
		}
		if (ms == max_ms) {
			tell("usbnet: not halted after %u ms (DSTS %#x)\n", ms, dsts);
			return false;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
}

/* one endpoint command register write: the old value is read and said with the new one, before the write is made */
static void
ep_write(unsigned n, const char *name, uint32_t offset, uint32_t value)
{
	uint32_t was = rd(dwc3 + offset);

	tell("usbnet: step: EP%u %s <- %#x (was %#x)\n", n, name, value, was);
	wr(dwc3 + offset, value);
}

/*
 * ENDTRANSFER with force removal on physical endpoints 0 to 3, the endpoints UEFI's driver set up. Only the endpoint
 * command registers are written: the parameters are zeroed, then the command is issued and its CMDACT bit is polled
 * for at most 20 ms. The halt can wait on a transfer that is still active (spec 038, 3b, candidate a), and the kernel
 * cannot see the firmware's transfers, so they are ended by force. rsc is the transfer resource index of the command;
 * the kernel does not know the firmware's allocation, so index 1 is tried first and index 0 after it.
 */
static void
end_transfers(uint32_t rsc)
{
	unsigned n, polls;
	uint32_t base, cmd;

	for (n = 0; n < 4; n++) {
		base = R_DEPCMD_BASE + 0x10u * n;
		ep_write(n, "DEPCMDPAR0", base + 0x8u, 0);
		ep_write(n, "DEPCMDPAR1", base + 0x4u, 0);
		ep_write(n, "DEPCMDPAR2", base + 0x0u, 0);
		ep_write(n, "DEPCMD ENDTRANSFER", base + 0xcu,
		    DEPCMD_ENDTRANSFER | DEPCMD_HIPRI_FORCERM | DEPCMD_CMDACT | (rsc << 16));
		for (polls = 0; polls < 20 && (rd(dwc3 + base + 0xcu) & DEPCMD_CMDACT) != 0; polls++) {
			delay_for_interval(1, NSEC_PER_MSEC);
		}
		cmd = rd(dwc3 + base + 0xcu);
		tell("usbnet: EP%u ENDTRANSFER rsc %u: DEPCMD %#x (status %u) after %u ms%s\n", n, rsc, cmd,
		    (cmd >> 12) & 0xfu, polls, (cmd & DEPCMD_CMDACT) != 0 ? ", still active" : "");
	}
}

/*
 * Stage 2. The order is the order the registers are written in; the reason for each is in its comment.
 *  - GEVNTCOUNT written back if the firmware's event buffer holds events, before the core is stopped: writing the
 *    count acknowledges them, so the halt is not held back by events nobody has read (spec 038, 3b candidate b).
 *  - DCTL.RUN_STOP cleared, then DSTS.DEVCTRLHLT awaited for 1 s: the core stops taking transfers, so the endpoints
 *    and the event buffer can be changed while it is not using them. The first run's 100 ms bound was too short to
 *    tell a slow halt from none.
 *  - If the core does not halt: ENDTRANSFER with force removal on each physical endpoint (end_transfers), resource
 *    index 1 then 0, each followed by a 500 ms wait; if it still does not halt, nothing more is written.
 *  - DALEPENA 0: no physical endpoint stays enabled, so nothing the loader's driver started keeps running.
 *  - DEVTEN 0: no device event (reset, connect, link change) reaches the event buffer while it is being set up.
 *  - GEVNTSIZ masked with size 0, then the buffer's address, then the size again (masked, 4 KB) and GEVNTCOUNT 0:
 *    the buffer is replaced while the event interrupt is masked, so no event is written into a half-set-up buffer.
 */
static bool
usbnet_take_controller(void)
{
	const struct hakios_board *b = hakios_board();
	uint32_t dctl, count;

	if (b == NULL || b->usb.dwc3 == 0) {
		tell("usbnet: no usb { dwc3 } in the SoC file: nothing written\n");
		return false;
	}
	if (dwc3 == 0) {
		dwc3 = ml_io_map((vm_offset_t)b->usb.dwc3, DWC3_MAP_SIZE);
		if (dwc3 == 0) {
			tell("usbnet: the DWC3 core cannot be mapped: nothing written\n");
			return false;
		}
	}
	if (event_va == 0 && !event_buffer_get()) {
		return false;
	}

	tell("usbnet: DCTL %#x DSTS %#x DALEPENA %#x DEVTEN %#x GEVNTSIZ %#x GEVNTCOUNT %#x\n",
	    rd(dwc3 + R_DCTL), rd(dwc3 + R_DSTS), rd(dwc3 + R_DALEPENA), rd(dwc3 + R_DEVTEN),
	    rd(dwc3 + R_GEVNTSIZ), rd(dwc3 + R_GEVNTCOUNT));

	count = rd(dwc3 + R_GEVNTCOUNT) & 0xffff;
	if (count != 0) {
		write_step("GEVNTCOUNT", R_GEVNTCOUNT, count);
		tell("usbnet: events pending now: %u\n", rd(dwc3 + R_GEVNTCOUNT) & 0xffff);
	}

	dctl = rd(dwc3 + R_DCTL);
	tell("usbnet: step: DCTL <- %#x (was %#x): RUN_STOP cleared\n", dctl & ~DCTL_RUN_STOP, dctl);
	wr(dwc3 + R_DCTL, dctl & ~DCTL_RUN_STOP);
	if (!wait_halt(1000)) {
		tell("usbnet: fallback: ENDTRANSFER with force removal on physical endpoints 0 to 3, resource index 1\n");
		end_transfers(1);
		if (!wait_halt(500)) {
			tell("usbnet: fallback: ENDTRANSFER with force removal on physical endpoints 0 to 3, resource index 0\n");
			end_transfers(0);
			if (!wait_halt(500)) {
				tell("usbnet: the controller does not halt: nothing more written\n");
				return false;
			}
		}
	}

	write_step("DALEPENA", R_DALEPENA, 0);
	write_step("DEVTEN", R_DEVTEN, 0);
	count = rd(dwc3 + R_GEVNTCOUNT) & 0xffff;
	if (count != 0) {
		write_step("GEVNTCOUNT", R_GEVNTCOUNT, count);
	}
	write_step("GEVNTSIZ", R_GEVNTSIZ, GEVNTSIZ_MASK);
	write_step("GEVNTADRLO", R_GEVNTADRLO, (uint32_t)(event_pa & 0xffffffffu));
	write_step("GEVNTADRHI", R_GEVNTADRHI, (uint32_t)(event_pa >> 32));
	write_step("GEVNTSIZ", R_GEVNTSIZ, GEVNTSIZ_MASK | EVENT_BYTES);
	write_step("GEVNTCOUNT", R_GEVNTCOUNT, 0);

	tell("usbnet: read back: DCTL %#x DSTS %#x DALEPENA %#x DEVTEN %#x GEVNTADRLO %#x GEVNTADRHI %#x GEVNTSIZ %#x GEVNTCOUNT %#x\n",
	    rd(dwc3 + R_DCTL), rd(dwc3 + R_DSTS), rd(dwc3 + R_DALEPENA), rd(dwc3 + R_DEVTEN),
	    rd(dwc3 + R_GEVNTADRLO), rd(dwc3 + R_GEVNTADRHI), rd(dwc3 + R_GEVNTSIZ), rd(dwc3 + R_GEVNTCOUNT));
	return true;
}

/*
 * Stage 3 (spec 041, 3c-3) and stage 4 (spec 042, 4d): the controller's event path (3b), the control page, the
 * descriptors, then the DWC3 device layer. Stage 4 adds the network side (en2) before the device layer is prepared and
 * runs the same loop until the hold ends. Returns true once the device layer has been prepared, so the release must run
 * its summary and quiesce; false when the controller was not taken or the control page is missing, and then the device
 * layer has not been called. acked is the clock when the loader acknowledged the claim: stage 3 releases at the latest
 * 55 s after it; stage 4 releases after usbnet_hold seconds (or earlier, by the loader_return_after clamp).
 */
static bool
usbnet_stage3(uint64_t acked)
{
	struct usbnet_hw hw;
	uint64_t connected, now, release_at, stats_at, ret_ms;
	uint32_t ret_after = 0;
	bool configured = false;
	bool attached = false;
	bool net_ok = false;
	bool link_up = false;
	int r;

	if (!usbnet_take_controller()) {
		tell("usbnet: stage %u did not complete\n", usbnet_stage_wanted);
		return false;
	}
	if (!control_page_get()) {
		return false;
	}
	usbnet_desc_init(hakios_board()->name);
	if (usbnet_stage_wanted == 4) {
		/*
		 * en2 (spec 042, sections 3 and 4d): the link's MAC comes from the board name, as the descriptors' does; the link
		 * is attached down, then given its address. If either fails, the enumeration still runs and the data path stays
		 * off, so the phone still shows as a CDC-ECM device and the log says why no frame moves.
		 */
		usbnet_mac(usbnet_link.address, 1);
		attached = hakios_net_attach(&usbnet_link);
		if (!attached) {
			tell("usbnet: en2 not attached: enumerating with the data path off\n");
		} else {
			/* (0 is success, an errno is a failure) */
			net_ok = hakios_net_set_ipv4_unit(2, 0xc0a80702u, 0xffffff00u) == 0;
			if (!net_ok) {
				tell("usbnet: en2 has no address 192.168.7.2/24: enumerating with the data path off\n");
			}
		}
		usbnet_dwc3_set_data(usbnet_step_wanted == 2 && net_ok);
		tell("usbnet: stage 4: hold %u s, step %u, speed notification %u\n", usbnet_hold_wanted, usbnet_step_wanted,
		    usbnet_speed_wanted);
	}
	hw.dwc3 = dwc3;
	hw.evt_va = event_va;
	hw.ctl_va = ctl_va;
	hw.evt_pa = event_pa;
	hw.ctl_pa = ctl_pa;
	if (usbnet_dwc3_prepare(&hw) != 0) {
		tell("usbnet: stage 3: the DWC3 layer did not prepare: releasing\n");
		return true;
	}
	/* stage 4 with step 1 still enumerates (and sets the address); only stage 3's step 1 stops before RUN_STOP */
	if (usbnet_stage_wanted == 3 && usbnet_step_wanted == 1) {
		tell("usbnet: stage 3 step 1: prepared only, RUN_STOP not set: releasing\n");
		return true;
	}
	/*
	 * The release time: stage 3 ends 55 s after the claim, as before. Stage 4 holds for usbnet_hold seconds. The loader
	 * takes the run back at loader_return_after (a clock from boot, armed at early boot), so the hold is cut short 15 s
	 * before it: the quiesce and the release (about 1.5 s, and the loader's 3 s wait) finish first. The cut is logged.
	 */
	release_at = acked + 55000u;
	if (usbnet_stage_wanted == 4) {
		release_at = acked + (uint64_t)usbnet_hold_wanted * 1000u;
		if (PE_parse_boot_argn("loader_return_after", &ret_after, sizeof(ret_after)) && ret_after != 0) {
			ret_ms = (uint64_t)ret_after * 1000u;
			ret_ms = ret_ms > 15000u ? ret_ms - 15000u : 0;
			if (ret_ms < release_at) {
				tell("usbnet: hold cut by loader_return_after=%u: release at %llu ms since boot, not %llu\n", ret_after,
				    (unsigned long long)ret_ms, (unsigned long long)release_at);
				release_at = ret_ms;
			}
		}
	}
	if (usbnet_dwc3_connect() != 0) {
		tell("usbnet: stage %u: the DWC3 layer did not connect: releasing\n", usbnet_stage_wanted);
		return true;
	}
	/* polled every 1 ms; keeps polling after configured, so the core is served until the release time */
	connected = usbnet_now_ms();
	stats_at = connected;
	for (;;) {
		now = usbnet_now_ms();
		if (now >= release_at) {
			if (usbnet_stage_wanted == 4) {
				tell("usbnet: release time reached: releasing\n");
			} else {
				tell("usbnet: 55 s after the claim: releasing\n");
			}
			break;
		}
		if (!configured && now - connected >= 20000) {
			tell("usbnet: not enumerated after 20 s\n");
			break;
		}
		r = usbnet_dwc3_poll();
		if (r < 0) {
			tell("usbnet: stage 3: the DWC3 layer stopped with %d: releasing\n", r);
			break;
		}
		if (r == 1 && !configured) {
			configured = true;
			tell("usbnet: enumerated: configured after %d ms\n", (int)(usbnet_now_ms() - connected));
		}
		/*
		 * stage 4: the link state follows the data path (the host's alt 1 and the bus), and the counters are said
		 * every 10 s; only once en2 is attached, since net.c has no unit to report to before that
		 */
		if (usbnet_stage_wanted == 4 && attached) {
			bool up = usbnet_dwc3_link() != 0;

			if (up != link_up) {
				link_up = up;
				hakios_net_link_state_unit(2, up);
			}
			if (now - stats_at >= 10000u) {
				stats_at = now;
				usbnet_dwc3_data_stats();
			}
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	/* the link goes down before the device layer is quiesced, so the stack sees the link end first */
	if (link_up) {
		hakios_net_link_state_unit(2, false);
		tell("usbnet: en2 link down before the release\n");
	}
	return true;
}

/*
 * The thread: 20 s after the drivers are up (the loader keeps its link for 24 s before it masks its own
 * interrupts), claim the controller, then either hold it for 10 s without touching it (stage 1), take its event
 * path and hold it for 10 s (stage 2), enumerate the phone with no fixed hold (stage 3), or enumerate and run the
 * data path for usbnet_hold seconds (stage 4). Then give it back.
 */
static void
usbnet_thread(void *arg __unused, wait_result_t wait_res __unused)
{
	uint64_t acked = 0;
	bool dwc3_prepared = false;
	int ms;

	delay_for_interval(20000, NSEC_PER_MSEC);
	tell("usbnet: step: asking the loader for the USB controller (claim)\n");
	ms = loader_usb_claim(2000);
	if (ms < 0) {
		tell("usbnet: the loader did not acknowledge in 2 s: nothing touched\n");
		return;
	}
	if (usbnet_stage_wanted >= 3) {
		acked = usbnet_now_ms();
		tell("usbnet: claim acknowledged after %d ms; stage %u: enumerating the phone (step %u)\n", ms,
		    usbnet_stage_wanted, usbnet_step_wanted);
		dwc3_prepared = usbnet_stage3(acked);
	} else {
		if (usbnet_stage_wanted == 2) {
			tell("usbnet: claim acknowledged after %d ms; stage 2: taking the controller's event path\n", ms);
			if (!usbnet_take_controller()) {
				tell("usbnet: stage 2 did not complete\n");
			}
			tell("usbnet: holding the controller for 10 s\n");
		} else {
			tell("usbnet: claim acknowledged after %d ms; holding the controller for 10 s without touching it\n", ms);
		}
		delay_for_interval(10000, NSEC_PER_MSEC);
	}
	/* once the device layer is prepared, its summary and its quiesce run in every case, before the release */
	if (dwc3_prepared) {
		usbnet_dwc3_summary();
		usbnet_dwc3_quiesce();
	}
	tell("usbnet: step: giving the controller back\n");
	ms = loader_usb_release(3000);
	if (ms < 0) {
		tell("usbnet: the loader did not acknowledge the release in 3 s\n");
	} else {
		tell("usbnet: release acknowledged after %d ms\n", ms);
	}
	tell("usbnet: done\n");
}

/* Called from hakios_drivers_init(): returns at once unless usbnet=1 asks for the handshake. */
void
hakios_usbnet_start(void)
{
	uint32_t on = 0, stage = 1, step = 2;
	thread_t thread;

	if (!PE_parse_boot_argn("usbnet", &on, sizeof(on)) || on != 1) {
		return;
	}
	PE_parse_boot_argn("usbnet_stage", &stage, sizeof(stage));
	if (stage != 1 && stage != 2 && stage != 3 && stage != 4) {
		tell("usbnet: stage %u is not implemented: 1 handshake, 2 halt, 3 enumerate, 4 data path\n", stage);
		return;
	}
	if (stage == 3 || stage == 4) {
		PE_parse_boot_argn("usbnet_step", &step, sizeof(step));
		if (step != 1 && step != 2) {
			tell("usbnet: usbnet_step %u is not 1 or 2: using 2\n", step);
			step = 2;
		}
		usbnet_step_wanted = step;
	}
	if (stage == 4) {
		uint32_t hold = usbnet_hold_wanted, speed = usbnet_speed_wanted;

		PE_parse_boot_argn("usbnet_hold", &hold, sizeof(hold));
		if (hold < 30) {
			tell("usbnet: usbnet_hold %u is under 30 s: using 30\n", hold);
			hold = 30;
		} else if (hold > 3600) {
			tell("usbnet: usbnet_hold %u is over 3600 s: using 3600\n", hold);
			hold = 3600;
		}
		usbnet_hold_wanted = hold;
		PE_parse_boot_argn("usbnet_speed", &speed, sizeof(speed));
		if (speed != 0 && speed != 1) {
			tell("usbnet: usbnet_speed %u is not 0 or 1: using 0\n", speed);
			speed = 0;
		}
		usbnet_speed_wanted = speed;
	}
	usbnet_stage_wanted = stage;
	if (kernel_thread_start(usbnet_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
