/*
 * USB descriptors and the endpoint 0 request handler for the CDC-ECM
 * gadget (spec 041, stage 3c-1). Pure C: no registers, no kernel headers.
 * The DWC3 layer (3c-2) applies what this code decides; nothing here
 * touches hardware.
 *
 * Interface:
 *   usbnet_desc_init(name)    once, before any request: builds the serial
 *                             and MAC strings from the board name.
 *   usbnet_setup_reply(...)   answers one SETUP packet. Sets the action
 *                             (what the DWC3 layer does next), the effect
 *                             (a device-state change it must apply), the
 *                             reply length and a log name in r->what.
 *                             The handler reads st and never writes it;
 *                             the caller updates st from the effect.
 *   usbnet_mac(out, phone)    host-side (phone 0) or phone-side (phone 1)
 *                             MAC address; usbnet_desc_init must run first.
 *
 * Effect arguments (r->arg, r->arg2):
 *   UE_ADDRESS                arg = address (0..127).
 *   UE_CONFIG                 arg = configuration value; 0 = deconfigure.
 *   UE_INTERFACE              arg = interface, arg2 = alternate setting.
 *   UE_CLEAR_HALT, UE_SET_HALT
 *                             arg = USB endpoint address, arg2 = physical
 *                             endpoint, (addr & 0xf) * 2 + (addr >> 7):
 *                             0x01 -> 2, 0x81 -> 3, 0x83 -> 7.
 *   UE_NONE, class OUT with wLength 0: arg = wValue (packet filter bits).
 *
 * Action UA_OUT means the host sends r->len bytes of data; they land in
 * the DWC3 layer's OUT buffer, not in buf. cap applies to UA_IN only.
 *
 * Sizes: the largest reply is 80 bytes (the configuration descriptor);
 * strings are at most 62 bytes (serial and MAC both fit). A cap of 80
 * is always enough; with less, usbnet_setup_reply returns -1.
 */
#ifndef HAKIOS_USBNET_DESC_H
#define HAKIOS_USBNET_DESC_H

#include <stddef.h>
#include <stdint.h>

struct usbnet_setup {
	uint8_t bm, req;
	uint16_t value, index, length;
};

enum usbnet_action {
	UA_STALL,
	UA_IN,
	UA_OUT,
	UA_STATUS
};

enum usbnet_effect {
	UE_NONE,
	UE_ADDRESS,
	UE_CONFIG,
	UE_INTERFACE,
	UE_CLEAR_HALT,
	UE_SET_HALT
};

struct usbnet_reply {
	enum usbnet_action action;
	enum usbnet_effect effect;
	uint16_t len, arg, arg2;
	const char *what;
};

/* state: 0 default, 1 address, 2 configured. */
struct usbnet_devstate {
	uint8_t state;
	uint8_t config;
	uint8_t alt[2];
};

void usbnet_desc_init(const char *board_name);
int usbnet_setup_reply(const struct usbnet_setup *s, const struct usbnet_devstate *st,
    uint8_t *buf, size_t cap, struct usbnet_reply *r);
void usbnet_mac(uint8_t out[6], int phone);

#endif /* HAKIOS_USBNET_DESC_H */
