/*
 * USB stage 3c-2 (spec 041): the DWC3 device layer. Prepares endpoint 0 from the state stage 3b leaves, connects,
 * decodes the controller's events, answers the setup requests through usbnet_setup_reply() and halts the core again
 * for the hand-back. The register constants are in usbnet_dwc3.c, each with the section of spec 041 it comes from.
 *
 * The glue (usbnet.c, stage 3c-3) calls, in order: usbnet_dwc3_prepare(), then usbnet_dwc3_connect(), then
 * usbnet_dwc3_poll() every 1 ms; the release (usbnet_dwc3_quiesce(), then the loader's release) happens on every
 * exit. Any function that returns negative means the caller releases.
 */
#ifndef _HAKIOS_USBNET_DWC3_H
#define _HAKIOS_USBNET_DWC3_H

#include <mach/mach_types.h>
#include <stdint.h>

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

#endif /* _HAKIOS_USBNET_DWC3_H */
