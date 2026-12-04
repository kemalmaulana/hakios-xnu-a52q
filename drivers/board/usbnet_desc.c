/*
 * USB descriptors and the endpoint 0 request handler for the CDC-ECM
 * gadget (spec 041, stage 3c-1). The interface is in usbnet_desc.h.
 * The tables below are read by the Mac byte for byte: keep them as they
 * are, and check any edit against spec 041 section 7.
 */
#include <stddef.h>
#include <stdint.h>

#include "usbnet_desc.h"

enum {
	ST_DEFAULT = 0,
	ST_ADDRESS = 1,
	ST_CONFIGURED = 2
};

/*
 * Device descriptor, spec 041 section 7 (18 bytes). Fields: bLength 18,
 * bDescriptorType 1, bcdUSB 0x0200 (USB 2.0, so no BOS is asked for),
 * bDeviceClass 2 (CDC at device level, as Bergamota does with macOS),
 * bDeviceSubClass 0, bDeviceProtocol 0, bMaxPacketSize0 64,
 * idVendor 0x18d1, idProduct 0xd00e, bcdDevice 0x0100,
 * iManufacturer 1, iProduct 2, iSerialNumber 3, bNumConfigurations 1.
 */
static const uint8_t desc_device[18] = {
	0x12, 0x01, 0x00, 0x02, 0x02, 0x00, 0x00, 0x40,
	0xd1, 0x18, 0x0e, 0xd0, 0x00, 0x01, 0x01, 0x02,
	0x03, 0x01,
};

/*
 * Device qualifier, spec 041 section 7 (10 bytes). Fields: bLength 10,
 * bDescriptorType 6, bcdUSB 0x0200, class 2, subclass 0, protocol 0,
 * bMaxPacketSize0 64, bNumConfigurations 1, reserved 0.
 */
static const uint8_t desc_qualifier[10] = {
	0x0a, 0x06, 0x00, 0x02, 0x02, 0x00, 0x00, 0x40, 0x01, 0x00,
};

/*
 * Configuration descriptor, spec 041 section 7 (80 bytes, wTotalLength 80).
 * Each group below is one descriptor; the comment names its fields.
 */
static const uint8_t desc_config[80] = {
	/* Configuration: 2 interfaces, value 1, bus powered, 500 mA (bMaxPower 250 x 2 mA). */
	0x09, 0x02, 0x50, 0x00, 0x02, 0x01, 0x00, 0x80, 0xfa,
	/* Interface 0, alt 0: 1 endpoint, class 02 (CDC), subclass 06 (ECM), protocol 0. */
	0x09, 0x04, 0x00, 0x00, 0x01, 0x02, 0x06, 0x00, 0x00,
	/* CDC header functional descriptor: bcdCDC 0x0110. */
	0x05, 0x24, 0x00, 0x10, 0x01,
	/* CDC union: master interface 0, slave interface 1. */
	0x05, 0x24, 0x06, 0x00, 0x01,
	/* CDC Ethernet: iMACAddress 4, bmEthernetStatistics 0, wMaxSegmentSize 1514, 0 multicast filters, 0 power filters. */
	0x0d, 0x24, 0x0f, 0x04, 0x00, 0x00, 0x00, 0x00, 0xea, 0x05, 0x00, 0x00, 0x00,
	/* Endpoint 0x83: interrupt IN, 16 bytes, bInterval 9 (2^8 microframes = 32 ms). */
	0x07, 0x05, 0x83, 0x03, 0x10, 0x00, 0x09,
	/* Interface 1, alt 0: no endpoints, class 0a (CDC data). */
	0x09, 0x04, 0x01, 0x00, 0x00, 0x0a, 0x00, 0x00, 0x00,
	/* Interface 1, alt 1: 2 endpoints, class 0a. */
	0x09, 0x04, 0x01, 0x01, 0x02, 0x0a, 0x00, 0x00, 0x00,
	/* Endpoint 0x81: bulk IN, 512 bytes. */
	0x07, 0x05, 0x81, 0x02, 0x00, 0x02, 0x00,
	/* Endpoint 0x01: bulk OUT, 512 bytes. */
	0x07, 0x05, 0x01, 0x02, 0x00, 0x02, 0x00,
};

/*
 * String descriptor 0, spec 041 section 7 (4 bytes): the language list,
 * one language ID 0x0409 (US English).
 */
static const uint8_t desc_string0[4] = {
	0x04, 0x03, 0x09, 0x04,
};

/*
 * String descriptor 1 (manufacturer), spec 041 section 7: "HakiOS" as
 * UTF-16LE. Fields: bLength 14, bDescriptorType 3, then 6 characters.
 */
static const uint8_t desc_string1[14] = {
	0x0e, 0x03,
	0x48, 0x00, 0x61, 0x00, 0x6b, 0x00, 0x69, 0x00, 0x4f, 0x00, 0x53, 0x00,
};

/*
 * String descriptor 2 (product), spec 041 section 7: "HakiOS Ethernet"
 * as UTF-16LE. Fields: bLength 32, bDescriptorType 3, then 15 characters.
 */
static const uint8_t desc_string2[32] = {
	0x20, 0x03,
	0x48, 0x00, 0x61, 0x00, 0x6b, 0x00, 0x69, 0x00, 0x4f, 0x00, 0x53, 0x00,
	0x20, 0x00, 0x45, 0x00, 0x74, 0x00, 0x68, 0x00, 0x65, 0x00, 0x72, 0x00,
	0x6e, 0x00, 0x65, 0x00, 0x74, 0x00,
};

/*
 * Serial (string 3) and iMACAddress (string 4) are built by
 * usbnet_desc_init, in these buffers. Serial: "HakiOS-" plus the board
 * name, at most 30 characters, so at most 62 bytes. MAC: 12 upper-case
 * hex digits, 26 bytes.
 */
static uint8_t desc_serial[2 + 2 * 30];
static size_t desc_serial_len;
static uint8_t desc_mac[2 + 2 * 12];
static uint8_t mac_host[6];
static int desc_ready;

/* Data endpoints of the ECM function (bulk OUT 0x01, bulk IN 0x81,
 * interrupt IN 0x83). Only these get halt effects; the physical number
 * is (addr & 0xf) * 2 + (addr >> 7), which gives 2, 3 and 7. */
static int is_data_ep(uint16_t addr)
{
	return addr == 0x01 || addr == 0x81 || addr == 0x83;
}

static uint8_t phys_of(uint16_t addr)
{
	return (uint8_t)((addr & 0x0f) * 2 + (addr >> 7));
}

static int printable(char c)
{
	return c >= 0x20 && c <= 0x7e;
}

/* Widen ASCII to a UTF-16LE string descriptor. The strings are ASCII by
 * construction, so the high byte is always 0. */
static void to_utf16(uint8_t *dst, const char *src, size_t n)
{
	size_t i;

	dst[0] = (uint8_t)(2 + 2 * n);
	dst[1] = 0x03;
	for (i = 0; i < n; i++) {
		dst[2 + 2 * i] = (uint8_t)src[i];
		dst[3 + 2 * i] = 0x00;
	}
}

/* The board name is ASCII in practice; anything else becomes '?' so a
 * stray byte cannot produce a broken UTF-16 string on the Mac. */
void usbnet_desc_init(const char *board_name)
{
	static const char prefix[] = "HakiOS-";
	static const char digits[] = "0123456789ABCDEF";
	char ascii[30];
	char hex[12];
	const char *src = board_name ? board_name : "";
	uint32_t h = 0x811c9dc5u;	/* FNV-1a 32-bit offset basis */
	size_t k = 0, i, j;

	for (i = 0; prefix[i] != '\0' && k < 30; i++)
		ascii[k++] = prefix[i];
	for (i = 0; src[i] != '\0' && k < 30; i++)
		ascii[k++] = printable(src[i]) ? src[i] : '?';
	to_utf16(desc_serial, ascii, k);
	desc_serial_len = 2 + 2 * k;

	/* The hash covers the whole board name, not the truncated serial,
	 * so two names that share 30 characters still get two MACs. */
	for (i = 0; src[i] != '\0'; i++) {
		h ^= (uint8_t)src[i];
		h *= 0x01000193u;	/* FNV-1a 32-bit prime */
	}
	/* 02 makes the address locally administered and unicast; 48 is 'H'
	 * and marks it as ours. */
	mac_host[0] = 0x02;
	mac_host[1] = 0x48;
	mac_host[2] = (uint8_t)(h >> 24);
	mac_host[3] = (uint8_t)(h >> 16);
	mac_host[4] = (uint8_t)(h >> 8);
	mac_host[5] = (uint8_t)h;

	for (j = 0; j < 6; j++) {
		hex[2 * j] = digits[mac_host[j] >> 4];
		hex[2 * j + 1] = digits[mac_host[j] & 0x0f];
	}
	to_utf16(desc_mac, hex, 12);
	desc_ready = 1;
}

void usbnet_mac(uint8_t out[6], int phone)
{
	size_t i;

	for (i = 0; i < 6; i++)
		out[i] = mac_host[i];
	/* The phone's own address differs from the host's only in the last
	 * bit, so the two never collide on the same link. */
	if (phone)
		out[5] ^= 0x01;
}

/* Descriptor lookup for GET_DESCRIPTOR (section 6): returns -1 for a
 * type or index the device does not serve, which the caller stalls. */
static int descriptor_lookup(uint8_t type, uint8_t index, const uint8_t **p, size_t *n)
{
	switch (type) {
	case 1:
		*p = desc_device;
		*n = sizeof desc_device;
		return 0;
	case 2:
		*p = desc_config;
		*n = sizeof desc_config;
		return 0;
	case 3:
		switch (index) {
		case 0:
			*p = desc_string0;
			*n = sizeof desc_string0;
			return 0;
		case 1:
			*p = desc_string1;
			*n = sizeof desc_string1;
			return 0;
		case 2:
			*p = desc_string2;
			*n = sizeof desc_string2;
			return 0;
		case 3:
			if (!desc_ready)
				return -1;
			*p = desc_serial;
			*n = desc_serial_len;
			return 0;
		case 4:
			if (!desc_ready)
				return -1;
			*p = desc_mac;
			*n = sizeof desc_mac;
			return 0;
		default:
			return -1;
		}
	case 6:
		*p = desc_qualifier;
		*n = sizeof desc_qualifier;
		return 0;
	default:
		return -1;
	}
}

static const char *desc_name(uint8_t type)
{
	switch (type) {
	case 1:
		return "GET_DESCRIPTOR device";
	case 2:
		return "GET_DESCRIPTOR config";
	case 3:
		return "GET_DESCRIPTOR string";
	case 6:
		return "GET_DESCRIPTOR qualifier";
	default:
		return "GET_DESCRIPTOR";
	}
}

/* Answer an IN request with src. The reply is min(full, wLength); a
 * reply that is shorter than wLength and ends on a 64-byte boundary
 * needs a zero-length packet, which one TRB does not send, so it is
 * stalled and logged. Only descriptors can reach that case. */
static int reply_in(const uint8_t *src, size_t full, const struct usbnet_setup *s,
    uint8_t *buf, size_t cap, struct usbnet_reply *r, const char *what)
{
	size_t n = full < s->length ? full : s->length;
	size_t i;

	r->what = what;
	r->len = 0;
	if (n == 0) {
		/* wLength 0: no data stage; the request ends in the status stage. */
		r->action = UA_STATUS;
		return 0;
	}
	if (n < s->length && n % 64 == 0) {
		r->action = UA_STALL;
		r->what = "GET_DESCRIPTOR (needs ZLP, stalled)";
		return 0;
	}
	if (cap < n) {
		r->action = UA_STALL;
		r->what = "GET_DESCRIPTOR (buffer too small, stalled)";
		return -1;
	}
	for (i = 0; i < n; i++)
		buf[i] = src[i];
	r->action = UA_IN;
	r->len = (uint16_t)n;
	return 0;
}

static int get_descriptor(const struct usbnet_setup *s, uint8_t *buf, size_t cap,
    struct usbnet_reply *r)
{
	const uint8_t *p = NULL;
	size_t n = 0;
	uint8_t type = (uint8_t)(s->value >> 8);
	uint8_t index = (uint8_t)(s->value & 0xff);

	if (descriptor_lookup(type, index, &p, &n) < 0) {
		/* 0x0f BOS and 7 other-speed are not served (section 6). */
		r->action = UA_STALL;
		r->what = type == 0x0f ? "GET_DESCRIPTOR BOS (stalled)" :
		    type == 7 ? "GET_DESCRIPTOR other-speed (stalled)" :
		    "GET_DESCRIPTOR not served (stalled)";
		return 0;
	}
	return reply_in(p, n, s, buf, cap, r, desc_name(type));
}

/* Class OUT requests (bmRequestType 0x21): the ECM filter and multicast
 * settings are acknowledged and their data discarded, because no data
 * path exists in 3c. Anything longer than 64 bytes is stalled. */
static void class_out(const struct usbnet_setup *s, struct usbnet_reply *r)
{
	if (s->length == 0) {
		r->action = UA_STATUS;
		r->effect = UE_NONE;
		r->arg = s->value;	/* packet filter bits for the log */
		r->what = s->req == 0x43 ? "SET_ETHERNET_PACKET_FILTER" : "class OUT";
		return;
	}
	if (s->length <= 64) {
		r->action = UA_OUT;
		r->len = s->length;
		r->what = s->req == 0x40 ? "SET_ETHERNET_MULTICAST_FILTERS (discarded)" :
		    "class OUT data (discarded)";
		return;
	}
	r->what = "class OUT too long (stalled)";
}

int usbnet_setup_reply(const struct usbnet_setup *s, const struct usbnet_devstate *st,
    uint8_t *buf, size_t cap, struct usbnet_reply *r)
{
	r->action = UA_STALL;
	r->effect = UE_NONE;
	r->len = 0;
	r->arg = 0;
	r->arg2 = 0;
	/* Default name for anything not listed below: class and vendor
	 * requests are the ones the Mac may send that we do not know. */
	switch ((s->bm >> 5) & 3) {
	case 1:
		r->what = "class request (stalled)";
		break;
	case 2:
		r->what = "vendor request (stalled)";
		break;
	default:
		r->what = "unsupported request (stalled)";
		break;
	}

	if (s->bm == 0x21) {
		class_out(s, r);
		return 0;
	}

	switch (((unsigned)s->bm << 8) | s->req) {
	case 0x8006:	/* GET_DESCRIPTOR */
		return get_descriptor(s, buf, cap, r);

	case 0x0005:	/* SET_ADDRESS: applied after the status stage */
		if (s->value > 127 || st->state == ST_CONFIGURED) {
			r->what = "SET_ADDRESS refused (stalled)";
			break;
		}
		r->action = UA_STATUS;
		r->effect = UE_ADDRESS;
		r->arg = s->value;
		r->what = "SET_ADDRESS";
		break;

	case 0x0009:	/* SET_CONFIGURATION */
		if (s->value == 0 || (s->value == 1 && st->state == ST_ADDRESS)) {
			r->action = UA_STATUS;
			r->effect = UE_CONFIG;
			r->arg = s->value;
			r->what = s->value ? "SET_CONFIGURATION 1" : "SET_CONFIGURATION 0";
			break;
		}
		r->what = "SET_CONFIGURATION refused (stalled)";
		break;

	case 0x8008: {	/* GET_CONFIGURATION */
		uint8_t v = st->config;

		return reply_in(&v, 1, s, buf, cap, r, "GET_CONFIGURATION");
	}

	case 0x8000:	/* GET_STATUS, device */
	case 0x8100:	/* GET_STATUS, interface */
	case 0x8200: {	/* GET_STATUS, endpoint */
		static const uint8_t status_zero[2] = { 0x00, 0x00 };

		return reply_in(status_zero, sizeof status_zero, s, buf, cap, r, "GET_STATUS");
	}

	case 0x010b:	/* SET_INTERFACE: alt 0 or 1 on interface 1 */
		if (s->index == 1 && s->value <= 1) {
			r->action = UA_STATUS;
			r->effect = UE_INTERFACE;
			r->arg = 1;
			r->arg2 = s->value;
			r->what = "SET_INTERFACE 1";
			break;
		}
		if (s->index == 0 && s->value == 0) {
			r->action = UA_STATUS;
			r->what = "SET_INTERFACE 0";
			break;
		}
		r->what = "SET_INTERFACE refused (stalled)";
		break;

	case 0x810a: {	/* GET_INTERFACE: interface 0 is always alt 0 */
		uint8_t alt;

		if (s->index == 0)
			alt = 0;
		else if (s->index == 1)
			alt = st->alt[1];
		else {
			r->what = "GET_INTERFACE refused (stalled)";
			break;
		}
		return reply_in(&alt, 1, s, buf, cap, r, "GET_INTERFACE");
	}

	case 0x0201:	/* CLEAR_FEATURE(ENDPOINT_HALT): always acked */
		if (s->value != 0) {
			r->what = "CLEAR_FEATURE refused (stalled)";
			break;
		}
		r->action = UA_STATUS;
		r->what = "CLEAR_FEATURE HALT";
		/* The DWC3 clear is only meaningful on a configured data
		 * endpoint; any other endpoint is acked with no effect. */
		if (st->state == ST_CONFIGURED && is_data_ep(s->index)) {
			r->effect = UE_CLEAR_HALT;
			r->arg = s->index;
			r->arg2 = phys_of(s->index);
		}
		break;

	case 0x0003:	/* SET_FEATURE, device: only endpoint halt is served */
	case 0x0203:	/* SET_FEATURE, endpoint: halt on a data endpoint */
		if (s->bm == 0x02 && s->value == 0 && is_data_ep(s->index)) {
			r->action = UA_STATUS;
			r->effect = UE_SET_HALT;
			r->arg = s->index;
			r->arg2 = phys_of(s->index);
			r->what = "SET_FEATURE HALT";
			break;
		}
		r->what = "SET_FEATURE refused (stalled)";
		break;

	default:
		break;
	}
	return 0;
}
