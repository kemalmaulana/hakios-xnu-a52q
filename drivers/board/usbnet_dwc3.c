/*
 * USB stage 3c-2 (spec 041, sections 1 to 6): the DWC3 device layer.
 *
 * From the state stage 3b leaves (core halted, the kernel's event buffer installed) it prepares endpoint 0 and the
 * physical endpoints 0 and 1 (usbnet_dwc3_prepare), connects (usbnet_dwc3_connect), decodes the events of the event
 * buffer and answers the setup requests through usbnet_setup_reply() (usbnet_dwc3_poll), and halts the core again for
 * the hand-back (usbnet_dwc3_quiesce).
 *
 * Registers written: DCFG (DEVADDR bits only), DCTL (RUN_STOP only), DEVTEN, DALEPENA, GEVNTCOUNT (acknowledgement),
 * and the endpoint command registers of physical endpoints 0, 1, 2, 3 and 7. Nothing else. The TRBs live in the control
 * page. Every register write is said before it is made.
 *
 * Readings chosen where spec 041 was open are marked "reading:" next to the code.
 */
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <stdbool.h>
#include <stdint.h>

#include "cache.h"
#include "kernel.h"
#include "log.h"
#include "usbnet_desc.h"
#include "usbnet_dwc3.h"
/* each register write is followed by dsb sy (mmio.h): the order of the sequence is the order on the bus */
#define HAKIOS_MMIO_SYNC
#include "mmio.h"

/* (which goes to the loader's log as well) */
#define tell hakios_say

/* ---- section 1: the control page (16 KB at PA event_pa - 0x4000, set up by usbnet.c) ---- */
#define CTL_PAGE_BYTES          0x4000u /* s1: the control page */
#define TRB_BYTES               16u     /* s1: a TRB is 16 bytes, 16-byte aligned */
#define TRB_EP0_OUT_OFF         0x000u  /* s1: TRB of ep0 OUT (physical 0): SETUP, OUT data, OUT status */
#define TRB_EP0_IN_OFF          0x010u  /* s1: TRB of ep0 IN (physical 1): IN data, IN status */
#define TRB_STAGE4_OFF          0x020u  /* s1: six TRBs reserved for stage 4 (not used in 3c) */
#define TRB_STAGE4_BYTES        0x60u   /* s1: the reserved TRBs */
#define SETUP_BUF_OFF           0x100u  /* s1: setup packet buffer, written by the core */
#define SETUP_LEN               8u      /* s1: the setup packet is 8 bytes */
#define SETUP_BUF_BYTES         64u     /* s1: the setup packet buffer */
#define EP0_IN_BUF_OFF          0x200u  /* s1: ep0 IN data buffer (descriptor replies) */
#define EP0_BUF_BYTES           512u    /* s1: the ep0 IN and OUT buffers */
#define EP0_OUT_BUF_OFF         0x400u  /* s1: ep0 OUT data buffer */
#define STAGE4_BUF_OFF          0x1000u /* s1: reserved for stage 4 (not used in 3c) */
#define STAGE4_BUF_BYTES        0x3000u /* s1: 12 KB, reserved for stage 4 */
#define EVT_BUF_BYTES           4096u   /* s1, s4: the event buffer (GEVNTSIZ 0x1000) */
#define OUT_DATA_BYTES          64u     /* s3, s6: an OUT data stage is always 64 bytes (a multiple of max packet) */

/* ---- section 2: register offsets from the DWC3 base (Synopsys layout; the offsets of usbnet.c's 3b code) ---- */
#define R_GTXFIFOSIZ0          0xc300u  /* s2 step 1: GTXFIFOSIZ0..3 at +4n (read only) */
#define R_GRXFIFOSIZ0          0xc380u  /* s2 step 1: GRXFIFOSIZ0 (read only) */
#define R_GEVNTCOUNT           0xc40cu  /* s4: the event count (bytes), acknowledged by writing it */
#define R_DCFG                 0xc700u  /* s2 step 2: DCFG (Synopsys offset; not listed in spec 041) */
#define R_DCTL                 0xc704u  /* s2 steps 1, 11: DCTL */
#define R_DEVTEN               0xc708u  /* s2 step 10: DEVTEN */
#define R_DSTS                 0xc70cu  /* s2 steps 1, 12: DSTS */
#define R_DALEPENA             0xc720u  /* s2 step 8: DALEPENA */
#define R_DEPCMD_BASE          0xc800u  /* s2: endpoint command registers of physical endpoint n at base + 0x10 n */
#define DEPCMD_STRIDE          0x10u    /* s2: the stride between physical endpoints */
#define DEPCMD_OFF_PAR2        0x0u     /* s2: DEPCMDPAR2 */
#define DEPCMD_OFF_PAR1        0x4u     /* s2: DEPCMDPAR1 */
#define DEPCMD_OFF_PAR0        0x8u     /* s2: DEPCMDPAR0 */
#define DEPCMD_OFF_CMD         0xcu     /* s2: DEPCMD */

/* DEPCMD command codes (s2) */
#define DEPCMD_SETEPCONFIG          1u  /* s2: SETEPCONFIG */
#define DEPCMD_SETTRANSFRESOURCE    2u  /* s2: SETTRANSFRESOURCE */
#define DEPCMD_SETSTALL             4u  /* s2: SETSTALL */
#define DEPCMD_CLEARSTALL           5u  /* s2: CLEARSTALL */
#define DEPCMD_STARTTRANSFER        6u  /* s2: STARTTRANSFER */
#define DEPCMD_ENDTRANSFER          8u  /* s2: ENDTRANSFER */
#define DEPCMD_DEPSTARTCFG          9u  /* s2: DEPSTARTCFG */
#define DEPCMD_CODE_MASK            0xfu    /* s2: the command code, bits 3:0 */
#define DEPCMD_CMDACT              (1u << 10)   /* s2: CMDACT, bit 10: the command is active until the core clears it */
#define DEPCMD_CMDIOC              (1u << 8)    /* s2: CMDIOC, bit 8: interrupt on completion */
#define DEPCMD_HIPRI_FORCERM       (1u << 11)   /* s2: HIPRI_FORCERM, bit 11: remove the transfer by force */
#define DEPCMD_RSC_SHIFT           16u      /* s2: the parameter (resource index) field, bits 22:16 */
#define DEPCMD_RSC_MASK            0x7fu    /* s2: bits 22:16 */
#define DEPCMD_STATUS_SHIFT        12u      /* s2: status, bits 15:12 */
#define DEPCMD_STATUS_MASK         0xfu     /* s2: bits 15:12 */
#define DEPCMD_POLL_MAX            2000u    /* s2: CMDACT polled at most 2000 times, every 10 us: 20 ms */
#define DEPCMD_POLL_US            10u       /* s2: the polling interval */
#define DEPCMD_NOPOLL_MS          1u        /* s2: ENDTRANSFER without CMDIOC is not polled: wait 1 ms (Linux) */

/* DEPCFG parameter 0 and 1 (s2): the fields, for the values below */
#define DEPCFG_TYPE_CONTROL         0u      /* s2: EP_TYPE 0 (bits 2:1) */
#define DEPCFG_TYPE_BULK            2u      /* s2: EP_TYPE 2 (bits 2:1) */
#define DEPCFG_TYPE_INTERRUPT       3u      /* s2: EP_TYPE 3 (bits 2:1) */
#define DEPCFG_ACTION_INIT          0u      /* s2: ACTION 0 (bits 31:30) */
#define DEPCFG_ACTION_MODIFY        2u      /* s2: ACTION 2 (bits 31:30) */
#define DEPCFG_ACTION_SHIFT         30u     /* s2: ACTION bits 31:30 */
#define DEPCFG_XFER_COMPLETE_EN     (1u << 8)   /* s2: XFER_COMPLETE_EN, bit 8 of parameter 1 */
#define DEPCFG_XFER_IN_PROGRESS_EN  (1u << 9)   /* s2: XFER_IN_PROGRESS_EN, bit 9 of parameter 1 */
#define DEPCFG_XFER_NOT_READY_EN    (1u << 10)  /* s2: XFER_NOT_READY_EN, bit 10 of parameter 1 */
#define DEPCFG_EP_NUMBER_SHIFT      25u     /* s2: EP_NUMBER (physical), bits 29:25 of parameter 1 */

/* the endpoint 0 and endpoint 1 configuration of section 2 */
#define EP0_SETEPCONFIG_P0      0x00001000u /* s2 step 4: INIT, control, 512 bytes, FIFO 0 */
#define EP0_SETEPCONFIG_P1      0x00000500u /* s2 step 4: XferComplete and XferNotReady, endpoint 0 */
#define EP1_SETEPCONFIG_P0      0x00001000u /* s2 step 6: INIT, FIFO 0 */
#define EP1_SETEPCONFIG_P1      0x02000500u /* s2 step 6: XferComplete and XferNotReady, endpoint 1 */
#define RESOURCE_ONE            1u          /* s2 steps 5, 7; s6: SETTRANSFRESOURCE parameter 0 */
#define DEPSTARTCFG_RSC_ALL     0u          /* s2 step 3: XferRscIdx 0, all resources reset */
#define DEPSTARTCFG_RSC_NONCONTROL 2u       /* s6: XferRscIdx 2, non-control resources only (cmd 0x00020409) */
#define DALEPENA_EP0            0x3u        /* s2 step 8: physical endpoints 0 and 1 enabled */
#define DALEPENA_DATA           0x8fu       /* s6: bits 0, 1, 2, 3, 7 */

/* DCFG, DCTL, DSTS and DEVTEN (s2) */
#define DCFG_DEVADDR_MASK       0x3f8u      /* s2 step 2: DEVADDR, bits 9:3 */
#define DCFG_DEVADDR_SHIFT      3u          /* s2 step 2: DEVADDR shift */
#define DCTL_RUN_STOP           0x80000000u /* s2 step 11: RUN_STOP, bit 31 */
#define DCTL_KEEP_CONNECT       0x00080000u /* s2 step 11: KEEP_CONNECT, bit 19 (cleared) */
#define DSTS_DEVCTRLHLT         0x00400000u /* s2 steps 1, 12: DEVCTRLHLT, bit 22 (the core is halted) */
#define DSTS_CONNECTSPD_MASK    0x7u        /* s4: the connection speed, bits 2:0 */
#define DSTS_RUN_BOUND_MS       500u        /* s2 step 12: the core must run within 500 ms */
#define DSTS_POLL_MS            1u          /* s2 step 12: polled every 1 ms */
#define DEVTEN_DISCONNEVTEN     0x001u      /* s2 step 10: DISCONNEVTEN, bit 0 */
#define DEVTEN_USBRSTEN         0x002u      /* s2 step 10: USBRSTEN, bit 1 */
#define DEVTEN_CONNECTDONEEN    0x004u      /* s2 step 10: CONNECTDONEEN, bit 2 */
#define DEVTEN_ULSTCNGEN        0x008u      /* s2 step 10: ULSTCNGEN, bit 3 (link changes, for the log) */
#define DEVTEN_ERRTICERREN      0x200u      /* s2 step 10: ERRTICERREN, bit 9 */
#define DEVTEN_EVNTOVERFLOWEN   0x800u      /* s2 step 10: EVNTOVERFLOWEN, bit 11 */
#define DEVTEN_VALUE            0xa0fu      /* s2 step 10: the sum of the six bits above */
#define DEVTEN_OFF              0u          /* s2 R3 (s5): nothing enabled */
#define DCFG_EXPECTED_STEP2     0x00480804u /* s2 step 2: the expected DCFG after the write (logged only) */
#define DCTL_EXPECTED_STEP11    0x90f00000u /* s2 step 11: the expected DCTL after RUN_STOP (logged only) */

/* the bounds of section 5 and the release (R1 to R3) */
#define EP0_SETUP_BOUND_MS      500u        /* s5 R1(a): ep0 back in SETUP within 500 ms */
#define HALT_BOUND_MS           1000u       /* s5 R2: the core halted within 1 s */

/* ---- section 3: TRB words and control values (s3; the bit positions of core.h) ---- */
#define TRB_HWO                 0x1u        /* s3: HWO, bit 0 (the core owns the TRB) */
#define TRB_LST                 0x2u        /* s3: LST, bit 1 (last TRB of the stage) */
#define TRB_ISP_IMI             0x400u      /* s3: ISP_IMI, bit 10 */
#define TRB_IOC                 0x800u      /* s3: IOC, bit 11 */
#define TRB_TRBCTL_SHIFT        4u          /* s3: TRBCTL, bits 9:4 */
#define TRBCTL_NORMAL           1u          /* s3: normal */
#define TRBCTL_CONTROL_SETUP    2u          /* s3: control-setup */
#define TRBCTL_CONTROL_STATUS2  3u          /* s3: control-status-2 */
#define TRBCTL_CONTROL_STATUS3  4u          /* s3: control-status-3 */
#define TRBCTL_CONTROL_DATA     5u          /* s3: control-data */
#define TRB_CTRL_SETUP          0xc23u      /* s3: setup: HWO|LST|ISP_IMI|IOC, TRBCTL 2 */
#define TRB_CTRL_DATA           0xc53u      /* s3: data: TRBCTL 5 */
#define TRB_CTRL_STATUS2       0xc33u      /* s3: two-stage status: TRBCTL 3 */
#define TRB_CTRL_STATUS3       0xc43u      /* s3: three-stage status: TRBCTL 4 */
#define TRB_SIZE_MASK           0xffffffu   /* s3: size, bits 23:0 (after completion: the remaining count) */
#define TRB_STS_SHIFT           28u         /* s3: TRBSTS, bits 31:28 */
#define TRBSTS_SETUP_PENDING    2u          /* s3: TRBSTS 2: a new SETUP came */

/* XferNotReady status bits (s3, s4): the low two bits are the kind, bit 3 is "transfer active" */
#define NR_KIND_MASK            0x3u        /* s3 e: the kind, bits 1:0 of the status */
#define NR_KIND_DATA            1u          /* s3 e: DATA phase */
#define NR_KIND_STATUS          2u          /* s3 e: STATUS phase */
#define NR_ACTIVE               0x8u        /* s3 e: transfer active, bit 3 (logged only) */

/* ---- section 4: events (s4; the layout of core.h) ---- */
#define EVT_ENDPOINT_BIT        0x1u        /* s4: bit 0 = 0 for an endpoint event (1 for a device event) */
#define EVT_PHYS_SHIFT          1u          /* s4: physical endpoint, bits 5:1 */
#define EVT_PHYS_MASK           0x1fu       /* s4: bits 5:1 */
#define EVT_TYPE_SHIFT          6u          /* s4: endpoint event type, bits 9:6 */
#define EVT_TYPE_MASK           0xfu        /* s4: bits 9:6 */
#define EVT_STATUS_SHIFT        12u         /* s4: status, bits 15:12 */
#define EVT_STATUS_MASK         0xfu        /* s4: bits 15:12 */
#define EVT_EP_XFER_COMPLETE    1u          /* s4: XferComplete */
#define EVT_EP_XFER_IN_PROGRESS 2u          /* s4: XferInProgress */
#define EVT_EP_XFER_NOT_READY   3u          /* s4: XferNotReady */
#define EVT_EP_CMD_COMPLETE     7u          /* s4: EPCMDCMPLT */
#define EVT_DEV_MARK            0x01u       /* s4: a device event has bits 7:0 = 0x01 */
#define EVT_DEV_BYTE_MASK       0xffu       /* s4: bits 7:0 */
#define EVT_DEV_TYPE_SHIFT      8u          /* s4: device event type, bits 11:8 */
#define EVT_DEV_TYPE_MASK       0xfu        /* s4: bits 11:8 */
#define EVT_DEV_INFO_SHIFT      16u         /* s4: event info, bits 24:16 */
#define EVT_DEV_INFO_MASK       0x1ffu      /* s4: bits 24:16 */
#define EVT_LINK_MASK           0xfu        /* s4: the link state is info & 0xf */
#define DEV_EVT_DISCONNECT      0u          /* s4: device event 0 */
#define DEV_EVT_USB_RESET       1u          /* s4: device event 1 */
#define DEV_EVT_CONNECT_DONE    2u          /* s4: device event 2 */
#define DEV_EVT_LINK_CHANGE     3u          /* s4: device event 3 */
#define DEV_EVT_WAKEUP          4u          /* s4: device event 4 */
#define DEV_EVT_SUSPEND         6u          /* s4: device event 6 */
#define DEV_EVT_ERRATIC         9u          /* s4: device event 9 */
#define DEV_EVT_CMD_COMPLETE    10u         /* s4: device event 10 */
#define DEV_EVT_OVERFLOW        11u         /* s4: device event 11 */
#define SPEED_HIGH              0u          /* s4: DSTS speed 0 */
#define SPEED_FULL              1u          /* s4: DSTS speed 1 */
#define SPEED_SUPER             4u          /* s4: DSTS speed 4 */
#define LINK_U0                 0u          /* s4: link state 0 (U0, on) */
#define LINK_SLEEP              2u          /* s4: link state 2 */
#define LINK_SUSPEND            3u          /* s4: link state 3 */
#define LINK_SS_DIS             4u          /* s4: link state 4 */
#define LINK_EARLY_SUSPEND      5u          /* s4: link state 5 */
#define GEVNTCOUNT_MASK         0xfffcu     /* s4: the byte count read from GEVNTCOUNT, as the spec masks it */
/* reading: spec 041 section 4 marks bit 31 of GEVNTCOUNT (EHB) as [I]; it is not read or written here */
#define GEVNTCOUNT_EHB          0x80000000u /* inferred: check against Linux core.h */

/* the state of the device (the struct usbnet_devstate's state field; the values are chosen here, see the report) */
#define DWC3_DEV_DEFAULT        0u
#define DWC3_DEV_ADDRESS        1u
#define DWC3_DEV_CONFIGURED     2u

/* the endpoint 0 state machine (s3): SETUP, DATA, WAIT_STATUS2, WAIT_STATUS3, STATUS */
#define DWC3_EP0_IDLE           0u          /* not armed yet (before prepare's step 9) */
#define DWC3_EP0_SETUP          1u          /* a SETUP TRB is armed on physical 0 */
#define DWC3_EP0_DATA           2u          /* a data TRB is armed (physical 1 for IN, 0 for OUT) */
#define DWC3_EP0_WAIT_STATUS2   3u          /* two-stage: the status starts on XferNotReady */
#define DWC3_EP0_WAIT_STATUS3   4u          /* three-stage: the status starts on XferNotReady */
#define DWC3_EP0_STATUS         5u          /* the status TRB is armed */

/* ---- section 6: the data endpoints (USB address, physical endpoint, parameter 0 and 1) ---- */
#define USB_EP_BULK_OUT         0x01u       /* s6: bulk OUT 512 */
#define USB_EP_BULK_IN          0x81u       /* s6: bulk IN 512, FIFO 1 */
#define USB_EP_INT_IN           0x83u       /* s6: interrupt IN 16, FIFO 3, bInterval 9 */
#define PHYS_BULK_OUT           2u          /* s6: physical endpoint of 0x01 */
#define PHYS_BULK_IN            3u          /* s6: physical endpoint of 0x81 */
#define PHYS_INT_IN             7u          /* s6: physical endpoint of 0x83 */
#define DATA_BULK_OUT_P0        0x00001004u /* s6: bulk OUT, 512 bytes, FIFO 0 */
#define DATA_BULK_OUT_P1        0x04000100u /* s6: bulk OUT, physical 2, XferComplete */
#define DATA_BULK_IN_P0         0x00021004u /* s6: bulk IN, 512 bytes, FIFO 1 */
#define DATA_BULK_IN_P1         0x06000100u /* s6: bulk IN, physical 3, XferComplete */
#define DATA_INT_IN_P0          0x00060086u /* s6: interrupt IN, 16 bytes, FIFO 3 */
#define DATA_INT_IN_P1          0x0e080100u /* s6: interrupt IN, physical 7, bInterval 9 (m1 8) */
#define EP_MODIFY_HS_P0         0x80000200u /* s4 connect done: MODIFY (ACTION 2), 64 bytes, control */
#define CONFIG_VALUE            1u          /* s6: SET_CONFIGURATION 1 */

/* ---- state ---- */
static struct usbnet_hw cur;                /* the addresses from usbnet.c (copied by prepare) */
static struct usbnet_devstate dev;          /* the device state the request handler sees (s6) */
static bool prepared;                       /* prepare finished: the core may run */
static bool failed;                        /* a fatal error: the glue releases */
static bool connected;                      /* the link is attached (disconnect clears it) */
static bool setup_pending;                  /* a new SETUP came during a stage (s3 d, e) */
static bool started[8];                     /* an active transfer on physical n */
static uint32_t xfer_rsc[8];                /* the resource index of the active transfer on physical n */
static uint32_t last_rsc;                   /* the resource index DEPCMD reported after the last command */
static uint32_t ep0_state;                  /* DWC3_EP0_* */
static uint32_t data_phys;                  /* the physical endpoint of the armed data TRB */
static uint32_t evt_pos;                    /* the position of the next event in the buffer (bytes) */
static uint32_t last_ev;                    /* the last event word read (for the repeats of XferNotReady) */
static uint32_t addr;                       /* the device address (SET_ADDRESS) */
static uint32_t speed;                      /* the speed of the connection (DSTS, at connect done) */
static bool speed_known;
static uint32_t n_resets, n_setups, n_stalls;

/* the data endpoints of section 6, in the order they are configured */
struct data_ep {
	uint32_t usb;
	uint32_t phys;
	uint32_t p0;
	uint32_t p1;
	const char *name;
};
static const struct data_ep data_eps[3] = {
	{ USB_EP_BULK_OUT, PHYS_BULK_OUT, DATA_BULK_OUT_P0, DATA_BULK_OUT_P1, "bulk OUT 0x01" },
	{ USB_EP_BULK_IN, PHYS_BULK_IN, DATA_BULK_IN_P0, DATA_BULK_IN_P1, "bulk IN 0x81" },
	{ USB_EP_INT_IN, PHYS_INT_IN, DATA_INT_IN_P0, DATA_INT_IN_P1, "interrupt IN 0x83" },
};

/* ---- helpers ---- */

static volatile uint32_t *
ctl_word(uint32_t off)
{
	return (volatile uint32_t *)(cur.ctl_va + off);
}

static const char *
cmd_name(uint32_t cmd)
{
	switch (cmd & DEPCMD_CODE_MASK) {
	case DEPCMD_SETEPCONFIG:       return "SETEPCONFIG";
	case DEPCMD_SETTRANSFRESOURCE: return "SETTRANSFRESOURCE";
	case DEPCMD_SETSTALL:          return "SETSTALL";
	case DEPCMD_CLEARSTALL:        return "CLEARSTALL";
	case DEPCMD_STARTTRANSFER:     return "STARTTRANSFER";
	case DEPCMD_ENDTRANSFER:       return "ENDTRANSFER";
	case DEPCMD_DEPSTARTCFG:       return "DEPSTARTCFG";
	default:                       return "CMD?";
	}
}

static const char *
link_name(uint32_t l)
{
	switch (l) {
	case LINK_U0:           return "U0";
	case LINK_SLEEP:        return "sleep";
	case LINK_SUSPEND:      return "suspend";
	case LINK_SS_DIS:       return "SS.disabled";
	case LINK_EARLY_SUSPEND: return "early suspend";
	default:                return "other";
	}
}

static const char *
speed_name(uint32_t s)
{
	switch (s) {
	case SPEED_HIGH:  return "high";
	case SPEED_FULL:  return "full";
	case SPEED_SUPER: return "super";
	default:          return "other";
	}
}

static const char *
action_name(enum usbnet_action a)
{
	switch (a) {
	case UA_STALL:  return "STALL";
	case UA_IN:     return "IN data";
	case UA_OUT:    return "OUT data";
	case UA_STATUS: return "status only";
	default:        return "?";
	}
}

/* the physical endpoint of a configured data endpoint, or -1 */
static int
usb_to_phys(uint32_t addr_ep)
{
	unsigned i;

	for (i = 0; i < 3; i++) {
		if (data_eps[i].usb == (addr_ep & 0xffu)) {
			return (int)data_eps[i].phys;
		}
	}
	return -1;
}

/* one register write: the old value is read and said with the new one, before the write is made */
static void
reg_step(const char *name, uint32_t off, uint32_t val)
{
	uint32_t was = rd(cur.dwc3 + off);

	tell("usbnet: step: %s <- %#x (was %#x)\n", name, val, was);
	wr(cur.dwc3 + off, val);
}

/*
 * One endpoint command (s2): one log line, then PAR0, PAR1, PAR2 and DEPCMD = cmd | CMDACT, then CMDACT is polled
 * every 10 us for at most 20 ms. The result is returned: 0 or the status (1 to 15) on completion, -1 on a timeout.
 * An ENDTRANSFER without CMDIOC is not polled: 1 ms, then DEPCMD is logged. The resource index of the completed
 * command is left in last_rsc. Every write is covered by the line before them.
 */
static int
ep_cmd(unsigned n, uint32_t cmd, uint32_t p0, uint32_t p1, uint32_t p2)
{
	uint32_t base = R_DEPCMD_BASE + DEPCMD_STRIDE * n;
	uint32_t val = 0;
	uint32_t status;
	unsigned polls = 0;
	bool polled = !((cmd & DEPCMD_CODE_MASK) == DEPCMD_ENDTRANSFER && (cmd & DEPCMD_CMDIOC) == 0);

	tell("usbnet: EP%u %s par0 %#x par1 %#x par2 %#x cmd %#x\n", n, cmd_name(cmd), p0, p1, p2, cmd);
	wr(cur.dwc3 + base + DEPCMD_OFF_PAR0, p0);
	wr(cur.dwc3 + base + DEPCMD_OFF_PAR1, p1);
	wr(cur.dwc3 + base + DEPCMD_OFF_PAR2, p2);
	wr(cur.dwc3 + base + DEPCMD_OFF_CMD, cmd | DEPCMD_CMDACT);

	if (!polled) {
		delay_for_interval(DEPCMD_NOPOLL_MS, NSEC_PER_MSEC);
		tell("usbnet:   -> not polled (ENDTRANSFER without IOC), DEPCMD %#x after 1 ms\n",
		    rd(cur.dwc3 + base + DEPCMD_OFF_CMD));
		return 0;
	}
	for (;;) {
		val = rd(cur.dwc3 + base + DEPCMD_OFF_CMD);
		if ((val & DEPCMD_CMDACT) == 0) {
			break;
		}
		if (polls == DEPCMD_POLL_MAX) {
			tell("usbnet:   -> TIMEOUT after %u us, DEPCMD %#x still active; PAR0 %#x PAR1 %#x PAR2 %#x; DSTS %#x DCTL %#x GEVNTCOUNT %#x\n",
			    polls * DEPCMD_POLL_US, val, rd(cur.dwc3 + base + DEPCMD_OFF_PAR0),
			    rd(cur.dwc3 + base + DEPCMD_OFF_PAR1), rd(cur.dwc3 + base + DEPCMD_OFF_PAR2),
			    rd(cur.dwc3 + R_DSTS), rd(cur.dwc3 + R_DCTL), rd(cur.dwc3 + R_GEVNTCOUNT));
			return -1;
		}
		polls++;
		delay_for_interval(DEPCMD_POLL_US, NSEC_PER_USEC);
	}
	last_rsc = (val >> DEPCMD_RSC_SHIFT) & DEPCMD_RSC_MASK;
	status = (val >> DEPCMD_STATUS_SHIFT) & DEPCMD_STATUS_MASK;
	/* reading: the time is the poll count times 10 us, a lower bound (the reads and the delays take longer) */
	tell("usbnet:   -> status %u after %u us, DEPCMD %#x (resource %u)\n", status, polls * DEPCMD_POLL_US, val, last_rsc);
	return (int)status;
}

/* a transfer on physical n from the TRB at off in the control page: STARTTRANSFER, PA high in par0, PA low in par1 */
static int
xfer_start(unsigned phys, uint32_t trb_off)
{
	uint64_t pa = cur.ctl_pa + trb_off;
	int rc = ep_cmd(phys, DEPCMD_STARTTRANSFER, (uint32_t)(pa >> 32), (uint32_t)pa, 0);

	if (rc == 0) {
		started[phys] = true;
		xfer_rsc[phys] = last_rsc;
	}
	return rc;
}

/*
 * A TRB (s1, s3): bpl, bph, size, a store barrier, then ctrl with HWO last (the core owns the TRB only when HWO is
 * set, so the other words must be there first), then the full barrier.
 */
static void
trb_put(uint32_t off, uint64_t buf_pa, uint32_t size, uint32_t ctrl)
{
	volatile uint32_t *t = ctl_word(off);

	t[0] = (uint32_t)buf_pa;
	t[1] = (uint32_t)(buf_pa >> 32);
	t[2] = size & TRB_SIZE_MASK;
	__asm__ volatile ("dmb oshst" ::: "memory");
	t[3] = ctrl;
	hakios_barrier();
}

/* the armed SETUP (s3 a): the TRB at 0x000 points at the setup buffer, STARTTRANSFER on physical 0 */
static void
ep0_setup_start(void)
{
	trb_put(TRB_EP0_OUT_OFF, cur.ctl_pa + SETUP_BUF_OFF, SETUP_LEN, TRB_CTRL_SETUP);
	if (xfer_start(0, TRB_EP0_OUT_OFF) != 0) {
		failed = true;
		return;
	}
	ep0_state = DWC3_EP0_SETUP;
}

/* a stall (s3 c): SETSTALL on physical 0 only, then the SETUP is armed again */
static void
ep0_stall(void)
{
	n_stalls++;
	if (ep_cmd(0, DEPCMD_SETSTALL, 0, 0, 0) != 0) {
		failed = true;
		return;
	}
	ep0_setup_start();
}

/* the status TRB (s3 e): on the endpoint the XferNotReady names; two-stage is status-2, three-stage status-3 */
static void
ep0_status_start(unsigned ep)
{
	uint32_t off = (ep == 1) ? TRB_EP0_IN_OFF : TRB_EP0_OUT_OFF;
	uint32_t ctrl = (ep0_state == DWC3_EP0_WAIT_STATUS2) ? TRB_CTRL_STATUS2 : TRB_CTRL_STATUS3;

	trb_put(off, cur.ctl_pa + EP0_IN_BUF_OFF, 0, ctrl);
	if (xfer_start(ep, off) != 0) {
		failed = true;
		return;
	}
	ep0_state = DWC3_EP0_STATUS;
}

static int configure_data_eps(void);

/* the effect of a request the handler answered (s6): DCFG for the address, the endpoints for the configuration */
static void
apply_effect(const struct usbnet_reply *r)
{
	uint32_t dcfg, phys_i;
	int phys;

	switch (r->effect) {
	case UE_ADDRESS:
		/* reading: the address is written before the status stage (the core applies it after the status) */
		dcfg = rd(cur.dwc3 + R_DCFG);
		reg_step("DCFG", R_DCFG, (dcfg & ~DCFG_DEVADDR_MASK) | ((r->arg & 0x7fu) << DCFG_DEVADDR_SHIFT));
		addr = r->arg;
		dev.state = DWC3_DEV_ADDRESS;
		break;
	case UE_CONFIG:
		if (r->arg == 0) {
			reg_step("DALEPENA", R_DALEPENA, DALEPENA_EP0);
			dev.state = DWC3_DEV_ADDRESS;
			dev.config = 0;
		} else {
			if (configure_data_eps() != 0) {
				failed = true;
				return;
			}
			dev.state = DWC3_DEV_CONFIGURED;
			dev.config = (uint8_t)r->arg;
		}
		break;
	case UE_INTERFACE:
		/* reading: arg is the interface (wIndex), arg2 the alternate setting (value); no traffic in 3c */
		phys_i = r->arg;
		if (phys_i < 2) {
			dev.alt[phys_i] = (uint8_t)r->arg2;
		}
		tell("usbnet: interface %u alt %u\n", (unsigned)r->arg, (unsigned)r->arg2);
		break;
	case UE_CLEAR_HALT:
	case UE_SET_HALT:
		/* reading: arg is the endpoint address (wIndex) */
		phys = usb_to_phys(r->arg);
		if (phys < 0 || dev.state != DWC3_DEV_CONFIGURED) {
			tell("usbnet: endpoint %#x not configured: acknowledged only\n", (unsigned)r->arg);
			break;
		}
		if (ep_cmd((unsigned)phys, r->effect == UE_SET_HALT ? DEPCMD_SETSTALL : DEPCMD_CLEARSTALL, 0, 0, 0) != 0) {
			failed = true;
		}
		break;
	default:
		break;
	}
}

/* SET_CONFIGURATION 1 (s6): the start of the configuration, then the three endpoints, then DALEPENA 0x8f */
static int
configure_data_eps(void)
{
	unsigned i;

	tell("usbnet: SET_CONFIGURATION %u: the data endpoints (no traffic in 3c)\n", CONFIG_VALUE);
	if (ep_cmd(0, DEPCMD_DEPSTARTCFG | (DEPSTARTCFG_RSC_NONCONTROL << DEPCMD_RSC_SHIFT), 0, 0, 0) != 0) {
		return -1;
	}
	for (i = 0; i < 3; i++) {
		if (ep_cmd(data_eps[i].phys, DEPCMD_SETEPCONFIG, data_eps[i].p0, data_eps[i].p1, 0) != 0) {
			return -1;
		}
		if (ep_cmd(data_eps[i].phys, DEPCMD_SETTRANSFRESOURCE, RESOURCE_ONE, 0, 0) != 0) {
			return -1;
		}
	}
	reg_step("DALEPENA", R_DALEPENA, DALEPENA_DATA);
	return 0;
}

/* the setup packet (s3 b): read it, answer it through the pure handler, then apply the answer */
static void
ep0_on_setup(void)
{
	uint8_t raw[SETUP_LEN];
	struct usbnet_setup s;
	struct usbnet_reply r;
	uint32_t i, n;
	int rc;

	__asm__ volatile ("dmb oshld" ::: "memory");
	for (i = 0; i < SETUP_LEN; i++) {
		raw[i] = *(volatile uint8_t *)(cur.ctl_va + SETUP_BUF_OFF + i);
	}
	started[0] = false;
	s.bm = raw[0];
	s.req = raw[1];
	s.value = (uint16_t)(raw[2] | (raw[3] << 8));
	s.index = (uint16_t)(raw[4] | (raw[5] << 8));
	s.length = (uint16_t)(raw[6] | (raw[7] << 8));
	n_setups++;
	tell("usbnet: setup bm %#x req %#x wValue %#x wIndex %#x wLength %u\n",
	    s.bm, s.req, s.value, s.index, (unsigned)s.length);

	/* reading: the handler returns 0 when it answered; any other value is taken as an error: STALL */
	rc = usbnet_setup_reply(&s, &dev, (uint8_t *)(cur.ctl_va + EP0_IN_BUF_OFF), EP0_BUF_BYTES, &r);
	if (rc != 0) {
		tell("usbnet: the request handler returned %d: STALL\n", rc);
		ep0_stall();
		return;
	}
	if (r.action == UA_STALL) {
		tell("usbnet: answer: STALL (%s)\n", r.what != NULL ? r.what : "-");
		ep0_stall();
		return;
	}
	tell("usbnet: answer: %s, %u bytes (%s)\n", action_name(r.action), (unsigned)r.len,
	    r.what != NULL ? r.what : "-");

	if (r.effect != UE_NONE) {
		apply_effect(&r);
		if (failed) {
			return;
		}
	}
	if (s.length == 0 || r.action == UA_STATUS) {
		/* two-stage: nothing is started; the status starts when the host asks for it (XferNotReady) */
		ep0_state = DWC3_EP0_WAIT_STATUS2;
		return;
	}
	if (r.action == UA_IN) {
		n = (r.len < s.length) ? r.len : s.length;
		trb_put(TRB_EP0_IN_OFF, cur.ctl_pa + EP0_IN_BUF_OFF, n, TRB_CTRL_DATA);
		if (xfer_start(1, TRB_EP0_IN_OFF) != 0) {
			failed = true;
			return;
		}
		data_phys = 1;
		ep0_state = DWC3_EP0_DATA;
		return;
	}
	/* OUT data: a 64-byte stage; a longer one is stalled (s3 b) */
	if (s.length > OUT_DATA_BYTES) {
		tell("usbnet: OUT data of %u bytes: STALL\n", (unsigned)s.length);
		ep0_stall();
		return;
	}
	trb_put(TRB_EP0_OUT_OFF, cur.ctl_pa + EP0_OUT_BUF_OFF, OUT_DATA_BYTES, TRB_CTRL_DATA);
	if (xfer_start(0, TRB_EP0_OUT_OFF) != 0) {
		failed = true;
		return;
	}
	data_phys = 0;
	ep0_state = DWC3_EP0_DATA;
}

/* XferComplete in DATA (s3 d): the remaining count and TRBSTS, then the status stage is waited for */
static void
ep0_on_data_done(void)
{
	uint32_t off = (data_phys == 1) ? TRB_EP0_IN_OFF : TRB_EP0_OUT_OFF;
	uint32_t word = *ctl_word(off + 8);
	uint32_t rem = word & TRB_SIZE_MASK;
	uint32_t sts = (word >> TRB_STS_SHIFT) & 0xfu;

	__asm__ volatile ("dmb oshld" ::: "memory");
	started[data_phys] = false;
	tell("usbnet: data stage done on EP%u: %u bytes left, TRBSTS %u\n", data_phys, rem, sts);
	if (data_phys == 1 && rem != 0) {
		/* s3 d: an IN stage that sent less than asked is stalled (Linux ep0.c) */
		tell("usbnet: IN stage sent less than asked: STALL (Linux)\n");
		ep0_stall();
		return;
	}
	if (sts == TRBSTS_SETUP_PENDING) {
		setup_pending = true;
		tell("usbnet: a new SETUP came during the data stage\n");
	}
	ep0_state = DWC3_EP0_WAIT_STATUS3;
}

/* XferComplete in STATUS (s3 f): the TRBSTS is said, then the SETUP is armed again */
static void
ep0_on_status_done(unsigned ep)
{
	uint32_t off = (ep == 1) ? TRB_EP0_IN_OFF : TRB_EP0_OUT_OFF;
	uint32_t sts = (*ctl_word(off + 8) >> TRB_STS_SHIFT) & 0xfu;

	__asm__ volatile ("dmb oshld" ::: "memory");
	started[ep] = false;
	if (sts == TRBSTS_SETUP_PENDING) {
		tell("usbnet: status stage done with a new SETUP pending (noted)\n");
	}
	ep0_setup_start();
}

/* XferNotReady on endpoint 0 (s3 e) */
static void
ep0_on_not_ready(unsigned ep, uint32_t st)
{
	uint32_t kind = st & NR_KIND_MASK;

	if (kind == NR_KIND_DATA) {
		/* the DATA phase: only the other direction matters (the host moved on): end the data stage, then stall */
		if (ep0_state == DWC3_EP0_DATA && ep != data_phys) {
			tell("usbnet: data stage: EP%u not ready while EP%u is armed: ending the data stage\n", ep, data_phys);
			if (ep_cmd(data_phys, DEPCMD_ENDTRANSFER | DEPCMD_CMDIOC | (xfer_rsc[data_phys] << DEPCMD_RSC_SHIFT),
			    0, 0, 0) != 0) {
				failed = true;
				return;
			}
			started[data_phys] = false;
			ep0_stall();
		}
		return;
	}
	if (kind == NR_KIND_STATUS) {
		if (ep0_state != DWC3_EP0_WAIT_STATUS2 && ep0_state != DWC3_EP0_WAIT_STATUS3) {
			return;
		}
		if (setup_pending) {
			setup_pending = false;
			ep0_stall();
			return;
		}
		ep0_status_start(ep);
	}
}

/* an endpoint event on physical 0 or 1 (s3, s4) */
static void
ep0_event(uint32_t ev)
{
	uint32_t ep = (ev >> EVT_PHYS_SHIFT) & EVT_PHYS_MASK;
	uint32_t type = (ev >> EVT_TYPE_SHIFT) & EVT_TYPE_MASK;
	uint32_t st = (ev >> EVT_STATUS_SHIFT) & EVT_STATUS_MASK;

	switch (type) {
	case EVT_EP_XFER_COMPLETE:
		if (ep0_state == DWC3_EP0_SETUP && ep == 0) {
			started[0] = false;
			ep0_on_setup();
		} else if (ep0_state == DWC3_EP0_DATA) {
			ep0_on_data_done();
		} else if (ep0_state == DWC3_EP0_STATUS) {
			ep0_on_status_done(ep);
		} else {
			tell("usbnet: XferComplete on EP%u in the state %u: logged only\n", ep, ep0_state);
		}
		break;
	case EVT_EP_XFER_NOT_READY:
		ep0_on_not_ready(ep, st);
		break;
	case EVT_EP_XFER_IN_PROGRESS:
	case EVT_EP_CMD_COMPLETE:
	default:
		break;
	}
}

/* the cleanup of a bus reset or a disconnect (s4, s3 a): the transfers end, the device goes back to DEFAULT */
static void
bus_clean(const char *reason)
{
	unsigned n;

	tell("usbnet: %s: ending the outstanding transfers\n", reason);
	for (n = 0; n < 8; n++) {
		if (!started[n]) {
			continue;
		}
		if (n == 0 && ep0_state == DWC3_EP0_SETUP) {
			continue; /* the armed SETUP is kept */
		}
		(void)ep_cmd(n, DEPCMD_ENDTRANSFER | DEPCMD_HIPRI_FORCERM | (xfer_rsc[n] << DEPCMD_RSC_SHIFT), 0, 0, 0);
		started[n] = false;
	}
	if (dev.state == DWC3_DEV_CONFIGURED) {
		for (n = 0; n < 3; n++) {
			if (ep_cmd(data_eps[n].phys, DEPCMD_CLEARSTALL, 0, 0, 0) != 0) {
				failed = true;
				return;
			}
		}
	}
	reg_step("DCFG", R_DCFG, rd(cur.dwc3 + R_DCFG) & ~DCFG_DEVADDR_MASK);
	reg_step("DALEPENA", R_DALEPENA, DALEPENA_EP0);
	dev.state = DWC3_DEV_DEFAULT;
	dev.config = 0;
	dev.alt[0] = 0;
	dev.alt[1] = 0;
	addr = 0;
	setup_pending = false;
	if (ep0_state != DWC3_EP0_SETUP) {
		ep0_setup_start();
	}
}

/* a device event (s4) */
static void
dev_event(uint32_t ev)
{
	uint32_t type = (ev >> EVT_DEV_TYPE_SHIFT) & EVT_DEV_TYPE_MASK;
	uint32_t info = (ev >> EVT_DEV_INFO_SHIFT) & EVT_DEV_INFO_MASK;
	uint32_t s;

	switch (type) {
	case DEV_EVT_USB_RESET:
		n_resets++;
		tell("usbnet: bus reset #%u\n", n_resets);
		bus_clean("bus reset");
		break;
	case DEV_EVT_DISCONNECT:
		tell("usbnet: disconnect (link %s)\n", link_name(info & EVT_LINK_MASK));
		connected = false;
		bus_clean("disconnect");
		break;
	case DEV_EVT_CONNECT_DONE:
		s = rd(cur.dwc3 + R_DSTS) & DSTS_CONNECTSPD_MASK;
		speed = s;
		speed_known = true;
		connected = true;
		tell("usbnet: connect done: speed %u (%s)\n", s, speed_name(s));
		if (s == SPEED_SUPER) {
			tell("usbnet: SuperSpeed link: not supported in 3c\n");
			failed = true;
			break;
		}
		if (s == SPEED_FULL) {
			tell("usbnet: full speed: not expected, configured as the high speed endpoints\n");
		} else if (s != SPEED_HIGH) {
			tell("usbnet: speed %u is not known: release\n", s);
			failed = true;
			break;
		}
		if (ep_cmd(0, DEPCMD_SETEPCONFIG, EP_MODIFY_HS_P0, EP0_SETEPCONFIG_P1, 0) != 0 ||
		    ep_cmd(1, DEPCMD_SETEPCONFIG, EP_MODIFY_HS_P0, EP1_SETEPCONFIG_P1, 0) != 0) {
			failed = true;
		}
		break;
	case DEV_EVT_LINK_CHANGE:
		tell("usbnet: link state %s (%u)\n", link_name(info & EVT_LINK_MASK), info & EVT_LINK_MASK);
		break;
	case DEV_EVT_ERRATIC:
	case DEV_EVT_OVERFLOW:
		tell("usbnet: device event %u (erratic or overflow): release\n", type);
		failed = true;
		break;
	default:
		tell("usbnet: device event %u (logged only)\n", type);
		break;
	}
}

/* the kind of event the spec's repeats are about: an ep0 XferNotReady(DATA) */
static bool
is_ep0_nr_data(uint32_t ev)
{
	return (ev & EVT_ENDPOINT_BIT) == 0 &&
	    ((ev >> EVT_PHYS_SHIFT) & EVT_PHYS_MASK) <= 1 &&
	    ((ev >> EVT_TYPE_SHIFT) & EVT_TYPE_MASK) == EVT_EP_XFER_NOT_READY &&
	    ((ev >> EVT_STATUS_SHIFT) & NR_KIND_MASK) == NR_KIND_DATA;
}

static void
dispatch(uint32_t ev)
{
	uint32_t ep;

	if ((ev & EVT_ENDPOINT_BIT) == 0) {
		ep = (ev >> EVT_PHYS_SHIFT) & EVT_PHYS_MASK;
		if (ep <= 1) {
			ep0_event(ev);
		} else {
			tell("usbnet: EP%u event (no transfer in 3c): logged only\n", ep);
		}
	} else if ((ev & EVT_DEV_BYTE_MASK) == EVT_DEV_MARK) {
		dev_event(ev);
	} else {
		tell("usbnet: unknown event: logged only\n");
	}
}

/*
 * Drains the event buffer (s4): n = GEVNTCOUNT & 0xfffc bytes; for each word at evt_pos: the raw word is logged
 * (except a repeat of an ep0 XferNotReady(DATA)), dispatched, cleared, and the position advances with the wrap at
 * 4096. Then GEVNTCOUNT is written with the bytes handled. With dispatch_events false (the quiesce's halt wait) the
 * events are acknowledged and not dispatched.
 */
static uint32_t
drain(bool dispatch_events)
{
	uint32_t cnt, handled = 0, ev;

	cnt = rd(cur.dwc3 + R_GEVNTCOUNT) & GEVNTCOUNT_MASK;
	if (cnt == 0) {
		return 0;
	}
	__asm__ volatile ("dmb oshld" ::: "memory");
	while (handled < cnt) {
		ev = *(volatile uint32_t *)(cur.evt_va + evt_pos);
		if (!(ev == last_ev && is_ep0_nr_data(ev))) {
			tell("usbnet: event %#x\n", ev);
		}
		last_ev = ev;
		if (ev == 0) {
			/* reading: spec 041 s4 [I]: a zero word where an event is expected means the position is wrong */
			tell("usbnet: a zero word at byte %u of the event buffer: the position is wrong\n", evt_pos);
		} else if (dispatch_events && !failed) {
			dispatch(ev);
		}
		*(volatile uint32_t *)(cur.evt_va + evt_pos) = 0;
		evt_pos = (evt_pos + 4) % EVT_BUF_BYTES;
		handled += 4;
		if (failed && dispatch_events) {
			break;
		}
	}
	tell("usbnet: step: GEVNTCOUNT <- %#x (acknowledged)\n", handled);
	wr(cur.dwc3 + R_GEVNTCOUNT, handled);
	return handled;
}

/* ---- public API ---- */

/* steps 1 to 9 (s2): read and check the core, configure endpoint 0 and 1, start the SETUP */
int
usbnet_dwc3_prepare(const struct usbnet_hw *hw)
{
	uint32_t dcfg, dctl, dsts, i;
	unsigned n;

	if (hw == NULL || hw->dwc3 == 0 || hw->ctl_va == 0 || hw->evt_va == 0) {
		tell("usbnet: prepare: no mapping: nothing written\n");
		return -1;
	}
	cur = *hw;
	prepared = false;
	failed = false;
	connected = false;
	setup_pending = false;
	for (n = 0; n < 8; n++) {
		started[n] = false;
		xfer_rsc[n] = 0;
	}
	ep0_state = DWC3_EP0_IDLE;
	data_phys = 0;
	evt_pos = 0;
	last_ev = 0;
	addr = 0;
	speed_known = false;
	dev.state = DWC3_DEV_DEFAULT;
	dev.config = 0;
	dev.alt[0] = 0;
	dev.alt[1] = 0;

	/* step 1: read and log; the core must be halted and DCTL.RUN_STOP clear */
	dcfg = rd(cur.dwc3 + R_DCFG);
	dctl = rd(cur.dwc3 + R_DCTL);
	dsts = rd(cur.dwc3 + R_DSTS);
	tell("usbnet: prepare: DCFG %#x DCTL %#x DSTS %#x\n", dcfg, dctl, dsts);
	for (i = 0; i < 4; i++) {
		tell("usbnet: prepare: GTXFIFOSIZ%u %#x\n", i, rd(cur.dwc3 + R_GTXFIFOSIZ0 + 4 * i));
	}
	tell("usbnet: prepare: GRXFIFOSIZ0 %#x GEVNTCOUNT %#x\n", rd(cur.dwc3 + R_GRXFIFOSIZ0),
	    rd(cur.dwc3 + R_GEVNTCOUNT));
	if ((dsts & DSTS_DEVCTRLHLT) == 0 || (dctl & DCTL_RUN_STOP) != 0) {
		tell("usbnet: prepare: the core is not halted as expected: nothing more written\n");
		return -1;
	}

	/* step 2 */
	reg_step("DCFG", R_DCFG, dcfg & ~DCFG_DEVADDR_MASK);
	tell("usbnet: prepare: DCFG expected %#x after step 2\n", DCFG_EXPECTED_STEP2);

	/* step 3 */
	if (ep_cmd(0, DEPCMD_DEPSTARTCFG | (DEPSTARTCFG_RSC_ALL << DEPCMD_RSC_SHIFT), 0, 0, 0) != 0) {
		return -1;
	}
	/* step 4 */
	if (ep_cmd(0, DEPCMD_SETEPCONFIG, EP0_SETEPCONFIG_P0, EP0_SETEPCONFIG_P1, 0) != 0) {
		return -1;
	}
	/* step 5 */
	if (ep_cmd(0, DEPCMD_SETTRANSFRESOURCE, RESOURCE_ONE, 0, 0) != 0) {
		return -1;
	}
	/* step 6 */
	if (ep_cmd(1, DEPCMD_SETEPCONFIG, EP1_SETEPCONFIG_P0, EP1_SETEPCONFIG_P1, 0) != 0) {
		return -1;
	}
	/* step 7 */
	if (ep_cmd(1, DEPCMD_SETTRANSFRESOURCE, RESOURCE_ONE, 0, 0) != 0) {
		return -1;
	}
	/* step 8 */
	reg_step("DALEPENA", R_DALEPENA, DALEPENA_EP0);
	/* step 9: the SETUP is armed (its TRB is at the control page's offset 0, the setup buffer at 0x100) */
	ep0_setup_start();
	if (failed) {
		return -1;
	}
	tell("usbnet: prepare: SETUP armed, resource %u\n", xfer_rsc[0]);
	prepared = true;
	return 0;
}

/* steps 10 to 12 (s2): DEVTEN, DCTL (KEEP_CONNECT cleared, RUN_STOP set), then the core is awaited running */
int
usbnet_dwc3_connect(void)
{
	uint32_t dctl, dsts;
	unsigned ms;

	if (!prepared) {
		return -1;
	}
	/* step 10 */
	reg_step("DEVTEN", R_DEVTEN, DEVTEN_VALUE);
	/* step 11: RUN_STOP set, KEEP_CONNECT cleared, the rest as read */
	dctl = rd(cur.dwc3 + R_DCTL);
	reg_step("DCTL", R_DCTL, (dctl & ~DCTL_KEEP_CONNECT) | DCTL_RUN_STOP);
	tell("usbnet: connect: DCTL expected %#x after step 11\n", DCTL_EXPECTED_STEP11);
	/* step 12 */
	for (ms = 0;; ms++) {
		dsts = rd(cur.dwc3 + R_DSTS);
		if ((dsts & DSTS_DEVCTRLHLT) == 0) {
			tell("usbnet: running after %u ms (DSTS %#x)\n", ms, dsts);
			return 0;
		}
		if (ms == DSTS_RUN_BOUND_MS) {
			tell("usbnet: not running after %u ms (DSTS %#x): release\n", ms, dsts);
			return -1;
		}
		delay_for_interval(DSTS_POLL_MS, NSEC_PER_MSEC);
	}
}

/* section 4: the event loop, one pass; the glue calls it every 1 ms */
int
usbnet_dwc3_poll(void)
{
	if (!prepared) {
		return -1;
	}
	(void)drain(true);
	if (failed) {
		return -1;
	}
	return (dev.state == DWC3_DEV_CONFIGURED) ? 1 : 0;
}

/* section 5, R1 to R3 (every exit): the transfers end, the core halts while the events are acknowledged */
void
usbnet_dwc3_quiesce(void)
{
	unsigned ms, n;
	uint32_t dsts, got = 0;
	bool halted = false;

	if (cur.dwc3 == 0) {
		tell("usbnet: release: no controller mapped: nothing written\n");
		return;
	}
	tell("usbnet: release: R1 to R3\n");

	/* R1(a): ep0 back in SETUP, events dispatched meanwhile; else stall and re-arm (s5) */
	if (prepared && ep0_state != DWC3_EP0_IDLE) {
		for (ms = 0;; ms++) {
			(void)drain(!failed);
			if (ep0_state == DWC3_EP0_SETUP) {
				break;
			}
			if (ms == EP0_SETUP_BOUND_MS) {
				tell("usbnet: ep0 not in SETUP after %u ms: stall and re-arm\n", ms);
				ep0_stall();
				break;
			}
			delay_for_interval(DSTS_POLL_MS, NSEC_PER_MSEC);
		}
		/* R1(b): ENDTRANSFER with force removal on physical 2 and up that have a started transfer (none in 3c) */
		for (n = 2; n < 8; n++) {
			if (started[n]) {
				tell("usbnet: release: ending the transfer on EP%u\n", n);
				(void)ep_cmd(n, DEPCMD_ENDTRANSFER | DEPCMD_HIPRI_FORCERM | (xfer_rsc[n] << DEPCMD_RSC_SHIFT), 0, 0, 0);
				started[n] = false;
			}
		}
	} else {
		tell("usbnet: release: no transfer was armed: R1 skipped\n");
	}

	/* R2: RUN_STOP cleared; the halt is awaited for 1 s, and events are acknowledged (not dispatched) meanwhile */
	reg_step("DCTL", R_DCTL, rd(cur.dwc3 + R_DCTL) & ~DCTL_RUN_STOP);
	for (ms = 0;; ms++) {
		dsts = rd(cur.dwc3 + R_DSTS);
		if ((dsts & DSTS_DEVCTRLHLT) != 0) {
			halted = true;
			tell("usbnet: halted after %u ms (DSTS %#x)\n", ms, dsts);
			break;
		}
		if (ms == HALT_BOUND_MS) {
			tell("usbnet: NOT halted after %u ms (DSTS %#x): the release goes on anyway\n", ms, dsts);
			break;
		}
		n = rd(cur.dwc3 + R_GEVNTCOUNT) & GEVNTCOUNT_MASK;
		if (n != 0) {
			wr(cur.dwc3 + R_GEVNTCOUNT, n);
			got += n;
		}
		delay_for_interval(DSTS_POLL_MS, NSEC_PER_MSEC);
	}
	if (got != 0) {
		tell("usbnet: %u event bytes acknowledged during the halt, not dispatched\n", got);
	}

	/* R3: no device event and no physical endpoint enabled; the event buffer address stays ours */
	reg_step("DEVTEN", R_DEVTEN, DEVTEN_OFF);
	reg_step("DALEPENA", R_DALEPENA, 0);
	prepared = false;
	tell("usbnet: release: R1 to R3 done (halted %s)\n", halted ? "yes" : "no");
}

/* the counts and the state, for the log */
void
usbnet_dwc3_summary(void)
{
	tell("usbnet: summary: bus resets %u, setups %u, stalls %u, speed %s, address %u, configuration %u%s\n",
	    n_resets, n_setups, n_stalls, speed_known ? speed_name(speed) : "none", addr, (unsigned)dev.config,
	    failed ? " (a fatal error was seen)" : "");
}
