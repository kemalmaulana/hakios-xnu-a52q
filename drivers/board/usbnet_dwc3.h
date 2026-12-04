/*
 * USB stage 3c-2 (spec 041) and stage 4c (spec 042): the DWC3 device layer. Prepares endpoint 0 from the state stage 3b
 * leaves, connects, decodes the controller's events, answers the setup requests through usbnet_setup_reply(), runs the
 * data path (bulk OUT and IN, interrupt IN) with one-shot transfers, and halts the core again for the hand-back. The
 * register constants are in usbnet_dwc3.c, each with the section of spec 041 or 042 it comes from.
 *
 * The glue (usbnet.c) calls, in order: usbnet_dwc3_set_data() (usbnet_step), usbnet_dwc3_prepare(), then
 * usbnet_dwc3_connect(), then usbnet_dwc3_poll() every 1 ms; the release (usbnet_dwc3_quiesce(), then the loader's
 * release) happens on every exit. Any function that returns negative means the caller releases.
 *
 * Threads: only the usbnet thread issues DEPCMDs and touches the TRBs. usbnet_dwc3_transmit() is the one call that
 * comes from another thread (the link's transmit, from net.c); it only touches the TX queue, under its own lock.
 */
#ifndef _HAKIOS_USBNET_DWC3_H
#define _HAKIOS_USBNET_DWC3_H

#include <mach/mach_types.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/kpi_mbuf.h>

/* spec 042 s3: the unit of the USB link (en2; net.c names every unit "en" + unit) */
#define USBNET_UNIT                     2

/* spec 041 section 5: the bounds the glue keeps, counted from RUN_STOP (connect, configure) and from the claim (release) */
#define USBNET_CONNECT_BOUND_MS         5000u   /* s5: no connect done within 5 s after RUN_STOP: release */
#define USBNET_CONFIGURE_BOUND_MS       20000u  /* s5: no SET_CONFIGURATION within 20 s after RUN_STOP: release */
#define USBNET_RELEASE_AT_MS            55000u  /* s5: the release starts at the latest 55 s after the claim was acknowledged */

/* the addresses the layer needs, from usbnet.c: the DWC3 core (mapped), the event buffer and the control page (both
 * uncached, Normal non-cacheable), with their physical addresses for the controller */
struct usbnet_hw {
	vm_offset_t dwc3, evt_va, ctl_va;
	uint64_t evt_pa, ctl_pa;
};

/* section 1 to 2 and 6: the registers and the control page are set up; 0 on success, -1 otherwise (release) */
int usbnet_dwc3_prepare(const struct usbnet_hw *hw);

/* section 2 steps 10 to 12: DEVTEN, RUN_STOP, wait for the core to run; 0 on success, -1 otherwise (release) */
int usbnet_dwc3_connect(void);

/* section 4: drains the event buffer; 1 once SET_CONFIGURATION is in effect, 0 meanwhile, -1 on a fatal error (release) */
int usbnet_dwc3_poll(void);

/* section 5 R1 to R3: ends the transfers, halts the core while acknowledging events, clears DEVTEN and DALEPENA */
void usbnet_dwc3_quiesce(void);

/* logs the counts: bus resets, setups, stalls, speed, address, configuration */
void usbnet_dwc3_summary(void);

/* spec 042 s2.2 (the link's transmit, net.h): copies the frame into a TX slot under the lock; writes no DEPCMD. The
 * packet stays the caller's. Returns false if the frame is dropped (link down, queue of 4 full, or a bad length). */
bool usbnet_dwc3_transmit(mbuf_t packet, size_t length);

/* spec 042 s2.3: 1 while the link is up (alt 1 selected and no stop since), 0 otherwise. The glue calls
 * hakios_net_link_state_unit(USBNET_UNIT, ...) when it changes. */
int usbnet_dwc3_link(void);

/* spec 042 s2.4: one counter line, when anything changed since the last one (the glue calls it every 10 s) */
void usbnet_dwc3_data_stats(void);

/* spec 042 usbnet_step: the glue MUST pass (usbnet_step == 2) here, i.e. 1 for step 2 and 0 for step 1 (or no data).
 * 0 keeps the data path off (alt 1 is only logged); non-zero lets SET_INTERFACE 1 alt 1 bring it up. Passing the raw
 * usbnet_step value would turn the data path on for step 1, which spec 042 reserves for B2. The usbnet thread calls it
 * before usbnet_dwc3_prepare(); a call with 0 while the link is up takes it down (DEPCMDs, usbnet thread). */
void usbnet_dwc3_set_data(int on);

#endif /* _HAKIOS_USBNET_DWC3_H */
