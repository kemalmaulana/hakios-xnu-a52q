# 041 — USB stage 3c: endpoint 0, the ECM descriptors and enumeration (design)

Status: design (2026-12-03). Detailed design of stage 3c of spec 038, written after 3a and 3b were accepted on the phone.
Nothing here is built. Tags: **[V: source]** = checked in that source (Linux `drivers/usb/dwc3/{core.h,gadget.h,gadget.c,ep0.c}`
at mainline, Bergamota `enxerto/usb_dwc3.c`, `xnu/patches-11215/00NN-*.patch`, `docs/*.md`); **[P]** = read from this phone
(spec 036 probe, spec 038 status log); **[I]** = inferred, with what to check.

## Objective
From the state 3b leaves (core halted, kernel event buffer installed), the Mac enumerates the phone as a CDC-ECM device
("HakiOS Ethernet", VID 0x18d1, PID 0xd00e, a new `enN` with a MAC address, no data path), then the kernel halts the core and
gives it back to the loader, which restarts fastboot (`usb_cycle()`, spec 037).

## Bergamota reference and the iOS 26 difference
Bergamota's xnu driver (`bergamota_usb.c`, patches 0073, 0075, 0081, 0084, 0089, 0098, 0107) enumerates CDC-ECM on a DWC3
with macOS as the host ([V: docs/SSH_OVER_USB.md], the Mac side at 192.168.7.1). Lessons that apply here:
- No soft reset when the firmware left the core running: GCTL.CORESOFTRESET and DCTL.CSFTRST are never written; halt and
  take over instead [V: 0089]. GCTL is kept as the firmware left it (RAMCLKSEL bus clock) [V: 0084].
- DCFG.DEVSPD is kept as read (4 on a USB3-capable core whose port links at high speed); only DEVADDR is cleared [V: 0098].
- A USB reset or disconnect must end the outstanding transfers and put ep0 back in the SETUP stage, or a second reset leaves
  the device dead until reboot [V: 0107 `ud_bus_reset`].
- Device class 0x02 in the device descriptor, ECM config of 80 bytes, interrupt interval 9 [V: 0075 `ud_cfg_desc`].
Not applicable: the VBUS override in QSCRATCH (patch 0074, `enxerto` step 8), the QUSB2 power-up, the PIPE/UTMI clock
switch, GUCTL1 and SMMU programming (patch 0094): UEFI left the link up and the SMMU stream passes physical addresses
(spec 012, spec 038). Bergamota's loader-side `enxerto/usb_dwc3.c` does a soft reset (it starts from ABL's state after
`fastboot boot`): not copied. Difference from Bergamota: DMA here is not cache-coherent and not identity-cached; all DMA
memory is in the lowdma window mapped Normal non-cacheable, so no cache maintenance and no bounce copies.

## Current state (after 3b) [P]
DCTL 0x10f00000 (RUN_STOP 0), DSTS 0xd3a62c (DEVCTRLHLT bit 22 and COREIDLE bit 23 set; link state 4; CONNECTSPD 4 is
stale while disconnected [I]), DALEPENA 0, DEVTEN 0, GEVNTADRLO 0xefffc000, GEVNTADRHI 0, GEVNTSIZ 0x80001000, GEVNTCOUNT 0.
DCFG (from the probe, not written by 3b) 0x0048080c: DEVSPD 4, DEVADDR 1 (UEFI's), bits 11:10 = 2 (periodic frame interval),
NUMP 4, LPM_CAP (bit 22) set. GCTL 0x00112000, GUSB2PHYCFG0 0x2400 (SUSPHY bit 6 and ENBLSLPM bit 8 both 0: the 3.30a
programming-guide rule "clear them before an endpoint command" [V: gadget.c `dwc3_send_gadget_ep_cmd`] already holds, so no
GUSB2PHYCFG write is ever needed). GSNPSID 0x5533330a (3.30a).

### GHWPARAMS [P], decoded with core.h macros [V: core.h] unless marked
| Reg | Value | Decode | Matters for 3c |
|---|---|---|---|
| 0 | 0x4020400a | MODE 2 (DRD), MBUS_TYPE 1 [I: AXI], MDWIDTH 64 bits, SDWIDTH 32, AWIDTH 64 | TRB bph is honoured; our PAs are < 4 GB |
| 1 | 0x0162493b | NUM_INT (bits 20:15) 4, EN_PWROPT 1 (clock gating), ENDBC 0 | 4 event buffers exist; only buffer 0 is used, every DEPCFG INT_NUM = 0 |
| 2 | 0x30013c32 | user ID | nothing |
| 3 | 0x10420085 | SSPHY_IFC 1 (USB3 gen1), HSPHY_IFC 1 (UTMI), FSPHY 0, NUM_EPS 32, NUM_IN_EPS 16; bits 30:23 = 32 [I: total transfer resources, check databook GHWPARAMS3] | physical eps 2, 3, 7 exist; 16 TX FIFOs, so FIFO numbers 0, 1, 3 exist |
| 4 | 0x47a2200c | HIBER_SCRATCHBUFS 1; bits 5:0 = 12 [I: databook] | hibernation unused (GCTL bit 1 is 0) |
| 5 | 0x04202088 | buffer depths [I] | nothing |
| 6 | 0x07ea0020 | MDWIDTH high bits 0 (so MDWIDTH stays 64); bits 31:16 0x7ea [I: RAM0 depth] | nothing |
| 7 | 0x03080a65 | RAM1_DEPTH 0x0a65 = 2661 x 8 B = 21288 B (TX FIFOs); RAM2_DEPTH 0x308 = 776 x 8 B = 6208 B (RX FIFO) | room for 512-byte bulk; Linux would set NUMP 6 (`dwc3_gadget_setup_nump`), 4 is kept (SS only) |
The TX FIFO sizes are not reprogrammed (Linux leaves reset values unless `tx-fifo-resize`, [V: gadget.c conndone comment
"reset values should be sufficient"]). 3c logs GTXFIFOSIZ0..3 (0xc300 + 4n) and GRXFIFOSIZ0 (0xc380), read only.

## Design

### 1. Memory: the page before the event buffer
lowdma = 0xe8000000, 128 MB [P: boot args], so the event page is 0xefffc000 and the **control page** is PA 0xefff8000
(16 KB), mapped once with `ml_io_map_unmappable(pa, 0x4000, VM_WIMG_WCOMB)` as the event page is (Normal non-cacheable),
zeroed, never unmapped. Layout (offsets in the control page; TRBs 16-byte aligned [I: databook TRB alignment; Linux allocates
them aligned]):
| Off | Size | Use |
|---|---|---|
| 0x000 | 16 | TRB ep0 OUT (physical 0): SETUP, OUT data, OUT status |
| 0x010 | 16 | TRB ep0 IN (physical 1): IN data, IN status |
| 0x020 | 0x60 | 6 TRBs reserved for stage 4 (bulk OUT/IN, interrupt) |
| 0x100 | 64 | setup packet buffer (8 bytes written by the core) |
| 0x200 | 512 | ep0 IN data buffer (descriptor replies) |
| 0x400 | 512 | ep0 OUT data buffer (an OUT data stage is always started with a multiple of 64 bytes) |
| 0x1000 | 12 KB | reserved for stage 4 |
CPU order for a TRB: write bpl, bph, size, then `dmb oshst`, then ctrl (HWO last), then `dsb sy`, then the DEPCMD writes
(mmio.h's `wr` with HAKIOS_MMIO_SYNC already ends each register write with `dsb sy`). After an event, `dmb oshld` before
reading the TRB the core wrote back.

### 2. Register recipe (numbered; every write is logged before it is made)
Offsets from the DWC3 base 0xa600000. Endpoint command registers of physical endpoint n: DEPCMDPAR2 0xc800+0x10n,
DEPCMDPAR1 0xc804+0x10n, DEPCMDPAR0 0xc808+0x10n, DEPCMD 0xc80c+0x10n [V: core.h]. DEPCMD codes [V: core.h]:
SETEPCONFIG 1, SETTRANSFRESOURCE 2, SETSTALL 4, CLEARSTALL 5, STARTTRANSFER 6, ENDTRANSFER 8, DEPSTARTCFG 9; CMDACT bit 10,
CMDIOC bit 8, HIPRI_FORCERM bit 11, parameter (resource index) bits 22:16, status bits 15:12. DEPCFG param0 [V: gadget.h]:
EP_TYPE bits 2:1 (0 control, 2 bulk, 3 interrupt), MAX_PACKET_SIZE bits 13:3, FIFO_NUMBER bits 21:17 (IN only = phys>>1),
BURST bits 25:22 (SS only), ACTION bits 31:30 (0 INIT, 2 MODIFY). param1: INT_NUM 4:0, XFER_COMPLETE_EN bit 8,
XFER_IN_PROGRESS_EN 9, XFER_NOT_READY_EN 10, BINTERVAL_M1 bits 23:16, EP_NUMBER (physical) bits 29:25.

**`ep_cmd(n, cmd, p0, p1, p2)`**: one log line `usbnet: EP<n> <NAME> par0 .. par1 .. par2 .. cmd ..` (then the four writes:
PAR0, PAR1, PAR2, DEPCMD = cmd|CMDACT), poll DEPCMD.CMDACT every 10 us for at most 20 ms (Linux polls 5000 reads with no delay,
Bergamota 50 ms [V: gadget.c, usb_dwc3.c]); result line `-> status S after N us, DEPCMD X`; for STARTTRANSFER also the
resource index (DEPCMD bits 22:16 after completion [V: core.h DWC3_DEPCMD_GET_RSC_IDX]). Exception: ENDTRANSFER without
CMDIOC is not polled; Linux waits 1 ms and goes on [V: gadget.c `dwc3_send_gadget_ep_cmd`]; do that and log DEPCMD after.

Prepare (core halted; Linux does the same before RUN_STOP: `__dwc3_gadget_start` then `dwc3_gadget_run_stop` [V: gadget.c]):
1. Read and log DCFG, DCTL, DSTS, GTXFIFOSIZ0..3, GRXFIFOSIZ0, GEVNTCOUNT. Abort (to the release, section 5) unless
   DSTS bit 22 is set and DCTL bit 31 is clear.
2. `DCFG <- DCFG & ~0x3f8` (DEVADDR bits 9:3 cleared; DEVSPD, NUMP, LPM_CAP, everything else as read). Expected 0x00480804.
3. `EP0 DEPSTARTCFG`: p0=p1=p2=0, cmd 0x409 (XferRscIdx 0: all resources reset [V: gadget.c `dwc3_gadget_start_config`]).
4. `EP0 SETEPCONFIG` INIT, max packet 512 (Linux starts at the SS default and fixes it at connect done [V: gadget.c
   `__dwc3_gadget_start`]): p0 = 0x00001000, p1 = 0x00000500 (XferComplete, XferNotReady, ep 0), p2 = 0, cmd 0x401.
5. `EP0 SETTRANSFRESOURCE`: p0 = 1, cmd 0x402.
6. `EP1 SETEPCONFIG` INIT: p0 = 0x00001000 (FIFO 0), p1 = 0x02000500 (ep 1), cmd 0x401 on physical 1.
7. `EP1 SETTRANSFRESOURCE`: p0 = 1, cmd 0x402.
8. `DALEPENA <- 0x3` [V: gadget.c `__dwc3_gadget_ep_enable`].
9. Start SETUP (section 3a): TRB at ctl+0x000 = {bpl 0xefff8100, bph 0, size 8, ctrl 0xc23}; `EP0 STARTTRANSFER`
   p0 = 0 (PA high), p1 = 0xefff8000 (PA low), p2 = 0, cmd 0x406 [V: ep0.c `dwc3_ep0_start_trans`: param0 upper, param1 lower].
   Save the resource index. (`usbnet_step=1` stops here: log TRB words and DALEPENA, go to the release.)
Connect:
10. `DEVTEN <- 0x00000a0f`: DISCONNEVTEN bit 0, USBRSTEN 1, CONNECTDONEEN 2, ULSTCNGEN 3 (link state changes, for the log),
    ERRTICERREN 9, EVNTOVERFLOWEN 11 [V: core.h]. Not enabled: WKUPEVTEN 4, U3L2L1SUSPEN 6, SOFEN 7, CMDCMPLTEN 10 (Linux on
    3.30a enables 0, 1, 2, 4, 6, 9, 10, 11 and not 3 [V: gadget.c `dwc3_gadget_enable_irq`]; 3 is our choice for diagnosis;
    if the log floods with link events, drop it).
11. `DCTL <- (DCTL & ~(1<<19)) | (1<<31)`: RUN_STOP set, KEEP_CONNECT (bit 19) clear, TRGTULST untouched (only for <= 1.87a),
    everything else as read [V: gadget.c `dwc3_gadget_run_stop`]. Expected 0x10f00000 -> 0x90f00000, UEFI's own value [P].
    INITU1ENA/INITU2ENA (10, 12) stay 0; ACCEPTU1ENA/ACCEPTU2ENA (9, 11) are only for SuperSpeed (Linux sets them at
    SET_CONFIGURATION [V: ep0.c `dwc3_ep0_set_config`]); not set at high speed [I: harmless either way at HS].
12. Poll DSTS for bit 22 clear, 1 ms steps, 500 ms bound; log `running after N ms (DSTS ..)` or abort.
13. Event loop (section 4) until enumerated or a bound (section 5).
Never written: GCTL, GUCTL1, GUSB2PHYCFG, GUSB3PIPECTL, GRXTHRCFG, GTXFIFOSIZ, DEV_IMOD, QSCRATCH, PHY, GCC, SMMU.
Linux's soft connect does a core soft reset before RUN_STOP after a device-initiated disconnect (DWC_usb31 1.90a guide 4.1.9
[V: gadget.c `dwc3_gadget_soft_connect`]); we cannot (Bergamota 0089, and the firmware's PHY setup would be lost). Older Linux
re-ran without it [I: check `git log -S soft_connect drivers/usb/dwc3/gadget.c`]. Risk 1 in section 5.

### 3. Endpoint 0 (Linux ep0.c state machine, kept to one TRB per direction)
TRB words [V: core.h]: bpl, bph, size (bits 23:0 length; after completion the remaining count; TRBSTS bits 31:28, 2 =
SETUP_PENDING), ctrl: HWO 0, LST 1, CHN 2, CSP 3, TRBCTL bits 9:4 (1 normal, 2 control-setup, 3 status-2, 4 status-3,
5 control-data), ISP_IMI 10, IOC 11. Every ep0 TRB is HWO|LST|ISP_IMI|IOC plus TRBCTL [V: ep0.c `dwc3_ep0_prepare_one_trb`]:
setup 0xc23, data 0xc53, status-2 0xc33, status-3 0xc43.
a. **SETUP**: TRB on physical 0, buffer ctl+0x100, size 8, ctrl 0xc23, STARTTRANSFER on physical 0. State SETUP.
b. **XferComplete on ep 0 in SETUP**: read the 8 bytes; log `setup bm req wValue wIndex wLength`; call
   `usbnet_setup_reply()` (section 6). STALL -> c. Otherwise apply its effect (DCFG address, endpoint config) now, then:
   wLength == 0 (two-stage): state WAIT_STATUS2, nothing started [V: ep0.c `dwc3_ep0_inspect_setup` sets NRDY_STATUS].
   wLength > 0 and IN: data TRB on physical 1 at once (Linux starts the data stage right away, never waiting for
   XferNotReady(DATA) [V: ep0.c `__dwc3_gadget_ep0_queue` comment]), buffer ctl+0x200, size = min(reply, wLength),
   ctrl 0xc53; state DATA. wLength > 0 and OUT: data TRB on physical 0, buffer ctl+0x400, size 64 (an OUT stage is always a
   multiple of max packet [V: ep0.c `__dwc3_ep0_do_control_data`]; wLength > 64 is stalled), ctrl 0xc53; state DATA.
c. **STALL**: `EP0 SETSTALL` (p0..2 = 0, cmd 0x404) on physical 0 only ("stall is always issued on EP0" [V: ep0.c
   `dwc3_ep0_stall_and_restart`]), then a. The core clears the stall on the next SETUP [I: databook; Linux never clears it].
d. **XferComplete in DATA**: read TRB size (remaining) and TRBSTS; if TRBSTS = 2 a new SETUP came instead: mark
   `setup_pending` [V: ep0.c `dwc3_ep0_complete_data`]. An IN stage that sent less than asked is stalled by Linux
   (`(epnum & 1) && actual < length`) [V]. State WAIT_STATUS3.
e. **XferNotReady** (status bits 15:12; low 2 bits: 1 = DATA, 2 = STATUS; bit 3 = transfer active [V: core.h]):
   DATA phase: ignore unless the event's endpoint (0 OUT, 1 IN) differs from the data direction: then ENDTRANSFER of the
   data stage (cmd 0x108 | rsc<<16, CMDIOC [V: ep0.c `dwc3_ep0_end_control_data`]) and c. STATUS phase: only in
   WAIT_STATUS2/WAIT_STATUS3, else ignore [V: ep0.c `dwc3_ep0_xfernotready`]; if `setup_pending`: c. Otherwise start the
   status TRB **on the endpoint the event names** (two-stage: IN, physical 1; after an IN data stage: OUT, physical 0),
   size 0, buffer ctl+0x100, ctrl 0xc33 (two-stage) or 0xc43 (three-stage); state STATUS.
f. **XferComplete in STATUS**: if TRBSTS = 2 note it; go to a [V: ep0.c `dwc3_ep0_complete_status`].
g. EPCMDCMPLT (type 7) and XferInProgress (2): log only.

### 4. Events [V: core.h structs]
Endpoint event (bit 0 = 0): bits 5:1 physical ep, 9:6 type (1 XferComplete, 2 XferInProgress, 3 XferNotReady, 7
EPCMDCMPLT), 15:12 status, 31:16 parameters. Device event (bits 7:0 = 0x01): bits 11:8 type (0 disconnect, 1 USB reset,
2 connect done, 3 link state change, 4 wakeup, 6 suspend, 9 erratic error, 10 command complete, 11 overflow), bits 24:16
event info (link state = info & 0xf; 0 U0/ON, 2 sleep, 3 suspend, 4 SS_DIS, 5 early suspend [V: core.h link states]).
Raw words to expect in the log (derived from the layout above): disconnect 0x00000001, USB reset 0x00000101, connect done
0x00000201, link change `(state << 16) | 0x301`; ep0 OUT XferComplete `0x40 | status << 12` (e.g. 0xc040: IOC+LST), ep0 IN
XferComplete `0x42 | ...`, XferNotReady(DATA) on 0 / 1: 0x10c0 / 0x10c2 (plus 0x8000 if a transfer is active),
XferNotReady(STATUS) on 0 / 1: 0x20c0 / 0x20c2.
Loop: `n = GEVNTCOUNT & 0xfffc` (bytes); `dmb`; for each word at `pos` (event VA + pos): log raw word if not an ep0
XferNotReady(DATA) repeat, dispatch, write 0 to the slot (a 0 word later means our position is wrong [I]),
`pos = (pos + 4) % 4096` (GEVNTSIZ 0x1000; the wrap is software only [V: gadget.c `dwc3_process_event_buf`]); then
`GEVNTCOUNT <- n` (acknowledge exactly the bytes handled [V: gadget.c `dwc3_check_event_buf`]). pos starts at 0 because 3b
wrote the address and count [I: Linux resets lpos the same way in `dwc3_event_buffers_setup`]. GEVNTSIZ stays 0x80001000
(masked, polled); bit 31 of GEVNTCOUNT (EHB) only matters with IMOD, which is off [I]. Poll every 1 ms (USB 2.0 9.2.6.4 gives
50 ms for a no-data request and 500 ms per data stage; the core NAKs while no TRB is ready [I]).
Device events:
- **USB reset (1)**: [V: gadget.c `dwc3_gadget_reset_interrupt`, Bergamota 0107] ENDTRANSFER (0x808 | rsc<<16, i.e.
  FORCERM, no IOC) on every physical ep with a started transfer except a physical-0 SETUP already armed; for data eps also
  CLEARSTALL (0x405) and `DALEPENA <- 0x3`; `DCFG <- DCFG & ~0x3f8`; device state DEFAULT, config 0, alt 0; if ep0 is not
  armed in SETUP, a. Log `bus reset #k`.
- **Connect done (2)**: speed = DSTS & 7 [V: gadget.c `dwc3_gadget_conndone_interrupt`]: 0 high speed: `EP0 SETEPCONFIG`
  MODIFY p0 = 0x80000200 (64 B), p1 = 0x00000500, then `EP1 SETEPCONFIG` MODIFY p0 = 0x80000200, p1 = 0x02000500 (no transfer
  resource again: Linux skips it once allocated [V]). 1 full speed: same values, log it (not expected). 4 SuperSpeed: log
  `SuperSpeed link: not supported in 3c` and release (a bcdUSB 0x0200 device must not run at SS). The board has a QMP
  USB3/DP PHY and UEFI offers SS descriptors (spec 033), and whether the port is wired HS-only is open there; but UEFI, with
  the same DEVSPD 4, linked at HS to the Mac [P], so HS is expected [I]. The LPM/HIRD part of conndone (DCFG.LPM_CAP, DCTL HIRD_THRES) is left as
  the firmware set it: with bcdUSB 0x0200 and no BOS the host never sends LPM [I].
- **Disconnect (0)**: same clean-up as reset, state ATTACHED, log. **Link change (3)**: log state. **Erratic (9) /
  overflow (11)**: log and release.

### 5. Bounds, release and the hand-back
Bounds from RUN_STOP (step 11): no connect done within 5 s -> release; no SET_CONFIGURATION within 20 s -> release; the
release (R1) starts at the latest 55 s after the claim was acknowledged, so claim to `loader_usb_release()` stays within
60 s including prepare (about 2 s) and R1-R3 (at most about 1.5 s) (the Mac needs a few seconds to show `enN`). Any DEPCMD timeout or
non-zero status during prepare -> release before RUN_STOP; after RUN_STOP, a timeout logs DEPCMD, DEPCMDPAR0..2, DSTS, DCTL,
GEVNTCOUNT and releases.
Release (always the same, also on every abort; Linux `dwc3_gadget_soft_disconnect` order [V: gadget.c]):
R1. (a) If ep0 is not in SETUP, keep dispatching events up to 500 ms until it is; if it still is not, c (stall and re-arm
    SETUP) [V: gadget.c `dwc3_gadget_soft_disconnect` waits for `ep0_in_setup`, then `dwc3_ep0_reset_state`]. (b) ENDTRANSFER
    (0x808 | rsc<<16) on physical endpoints 2 and up that have a started transfer (none in 3c): Linux's
    `dwc3_stop_active_transfers` starts at ep 2 [V: gadget.c], following databook 3.30a 4.1.8 Table 4-7 (end active
    transfers before clearing RUN_STOP). The armed ep0 SETUP TRB is **not** ended before the halt (ep0/ep1 are torn down only
    after it, in `__dwc3_gadget_stop` [V]); it is left armed: 3b showed `usb_cycle()` recovers with the firmware's transfers
    never ended [P].
R2. `DCTL <- DCTL & ~(1<<31)`; poll DSTS bit 22 up to 1 s, and **during the wait acknowledge any events** (`GEVNTCOUNT <- n`
    without dispatching): pending events hold the halt back (Linux comment in `dwc3_gadget_soft_disconnect` [V]; seen on this
    phone in 3b [P]).
R3. `DEVTEN <- 0`, `DALEPENA <- 0`. The event buffer address stays ours (the halted core writes no events; UEFI's restart
    reprograms it, as 3b proved [P]). The two pages are never reused.
R4. `loader_usb_release(3000)` (existing). The loader's `usb_cycle()` restarts UEFI's driver.
Must the kernel clear RUN_STOP before the release? **Yes.** The only verified hand-back state is "halted, DEVTEN 0, DALEPENA
0, kernel event buffer" (3b [P]); `usb_cycle()` from a running core with the kernel's endpoints and buffer is untested, and
UEFI's `stop()` clearing RUN_STOP itself is unknown [I]. A kernel that dies while RUN_STOP is set leaves exactly that
untested state to the loader's end-of-run `usb_cycle()`; the fallback is a power cycle (spec 038 risks).

### 6. Setup requests and the order macOS uses
The handler is pure (no registers): it returns an action (STALL, IN data of n bytes, OUT data, status only) and an effect
(none, SET_ADDRESS a, SET_CONFIGURATION c, SET_INTERFACE i/a, CLEAR_HALT ep) that the DWC3 layer applies.
| bmRequestType bRequest | Answer |
|---|---|
| 80 06 GET_DESCRIPTOR | type 1 device (18), 2 config (80), 3 string (index 0..4), 6 device qualifier (10); reply = min(len, wLength). 7 other-speed, 0x0f BOS and anything else: STALL [I: a bcdUSB 0x0200 device is not asked for BOS; STALL is the USB 2.0 answer] |
| 00 05 SET_ADDRESS | status only; effect `DCFG <- (DCFG & ~0x3f8) | (a << 3)` written **before** the status stage: the core applies it after the status [V: ep0.c `dwc3_ep0_set_address`; usb_dwc3.c comment]. a > 127 or state CONFIGURED: STALL |
| 00 09 SET_CONFIGURATION | value 1 in ADDRESS state: effect configure (below), state CONFIGURED; value 0: DALEPENA <- 0x3, state ADDRESS; else STALL |
| 80 08 GET_CONFIGURATION | 1 byte: config |
| 80/81/82 00 GET_STATUS | 2 bytes 0 |
| 01 0B SET_INTERFACE | wIndex 1, value 0 or 1: store alt (no traffic in 3c); wIndex 0 value 0: ack; else STALL |
| 81 0A GET_INTERFACE | 1 byte: alt of wIndex (0 for interface 0) |
| 02 01 CLEAR_FEATURE(ENDPOINT_HALT) | effect `CLEARSTALL` (0x405) on that physical ep if it is configured; ack |
| 00/02 03 SET_FEATURE | ENDPOINT_HALT on a data ep: SETSTALL 0x404 and ack; others (TEST_MODE, remote wakeup) STALL |
| 21 xx class, OUT, wLength 0 | ack (SET_ETHERNET_PACKET_FILTER 0x43, wValue = filter bits); log the filter [V: Bergamota 0075 acks all such] |
| 21 xx class, wLength 1..64 | accept the OUT data (discarded), ack (e.g. SET_ETHERNET_MULTICAST_FILTERS 0x40, not expected with wNumberMCFilters 0) |
| A1 xx class IN, vendor, others | STALL |
Configure (SET_CONFIGURATION 1) [V: ep0.c `dwc3_ep0_set_config`; Bergamota 0075 `ud_configure`]: `EP0 DEPSTARTCFG` with
XferRscIdx 2 (cmd 0x00020409: resets non-control resources only [V: gadget.c comment]); then per endpoint SETEPCONFIG INIT and
SETTRANSFRESOURCE (p0 = 1):
| USB ep | phys | p0 | p1 |
|---|---|---|---|
| 0x01 bulk OUT 512 | 2 | 0x00001004 | 0x04000100 |
| 0x81 bulk IN 512, FIFO 1 | 3 | 0x00021004 | 0x06000100 |
| 0x83 interrupt IN 16, FIFO 3, bInterval 9 -> m1 8 | 7 | 0x00060086 | 0x0e080100 |
(p1: XferComplete only, as Bergamota uses single TRBs with LST; Linux sets XferInProgress for non-control [V: gadget.c
`dwc3_gadget_set_ep_config`]; stage 4 decides.) Then `DALEPENA <- 0x8f` (bits 0, 1, 2, 3, 7). No transfer started in 3c.
SET_INTERFACE alt 1 in stage 4 must also reset the bulk data toggles (CLEARSTALL on 2 and 3) [I: Linux does it by disabling
and re-enabling the endpoints].
Order on the Mac [I: from USB 2.0 chapter 9 and Linux/macOS behaviour; check against the 3c log]: bus reset, connect done,
GET_DESCRIPTOR(device) at address 0 (wLength 8 or 64), possibly a second reset, SET_ADDRESS, GET_DESCRIPTOR(device, 18),
GET_DESCRIPTOR(config, 9) then (config, 80), string 0 then strings 1, 2, 3 (sometimes wLength 2 first, then the full
length), device qualifier, SET_CONFIGURATION(1), then from the ECM driver: string 4 (iMACAddress), SET_INTERFACE(1, 0) and/or
(1, 1), SET_ETHERNET_PACKET_FILTER. Every request must be answered at any time and after any reset.
Zero-length packet: a reply shorter than wLength whose length is a multiple of 64 needs a ZLP, which one TRB does not send
[I: Linux adds a second TRB only for `zero`]. No 3c reply hits it: lengths 18, 10, 80, 4, 26 and strings of at most 30
characters (62 bytes); the descriptor file keeps strings <= 30 characters and the handler STALLs (and logs) such a reply.

### 7. Descriptors, byte for byte
Device (18): `12 01 00 02 02 00 00 40 d1 18 0e d0 00 01 01 02 03 01` (bcdUSB 0x0200; class 0x02 at device level as Bergamota
0075 does with macOS [V]; max packet 64; VID 0x18d1, PID 0xd00e, bcdDevice 0x0100; strings 1, 2, 3; 1 configuration).
Device qualifier (10): `0a 06 00 02 02 00 00 40 01 00`. BOS: none (STALL, section 6).
Configuration (80 = 0x50):
```
09 02 50 00 02 01 00 80 fa      config: 2 interfaces, value 1, bus powered, 500 mA
09 04 00 00 01 02 06 00 00      interface 0 alt 0: 1 ep, CDC (02) ECM (06), protocol 0
05 24 00 10 01                  CDC header, bcdCDC 1.10
05 24 06 00 01                  union: master 0, slave 1
0d 24 0f 04 00 00 00 00 ea 05 00 00 00   ethernet: iMACAddress 4, statistics 0, max segment 1514, 0 MC filters, 0 power filters
07 05 83 03 10 00 09            ep 0x83 interrupt IN, 16 B, bInterval 9 (2^8 microframes = 32 ms)
09 04 01 00 00 0a 00 00 00      interface 1 alt 0: no endpoints, CDC data (0a)
09 04 01 01 02 0a 00 00 00      interface 1 alt 1: 2 endpoints
07 05 81 02 00 02 00            ep 0x81 bulk IN, 512
07 05 01 02 00 02 00            ep 0x01 bulk OUT, 512
```
Strings: 0 = `04 03 09 04`; 1 "HakiOS"; 2 "HakiOS Ethernet"; 3 serial = "HakiOS-" + board name (`hakios_board()->name`,
e.g. "a52q" -> "HakiOS-a52q"), truncated to 30 characters; 4 = iMACAddress, 12 upper-case hex digits. All UTF-16LE.
MAC: FNV-1a 32 (offset 0x811c9dc5, prime 0x01000193) of the board name's bytes = h; iMACAddress (the host side's address, as
Bergamota 0075 says and Linux `cdc_ether` uses it [V: 0075 comment]) = 02 48 h[31:24] h[23:16] h[15:8] h[7:0]: 0x02 makes it
locally administered unicast. The phone's own address (stage 4) = the same with the last byte XOR 1. For "a52q": h =
0x4de51c4e, string "02484DE51C4E", phone 02:48:4d:e5:1c:4f. Nothing comes from the phone's identity or serial.

## Implementation pieces (each one brief, each one boot or none)
**3c-1 descriptors and the request handler** (no registers, no boot). New `drivers/board/usbnet_desc.h` and
`drivers/board/usbnet_desc.c`. Types: `struct usbnet_setup { uint8_t bm, req; uint16_t value, index, length; }`,
`enum usbnet_action { UA_STALL, UA_IN, UA_OUT, UA_STATUS }`, `enum usbnet_effect { UE_NONE, UE_ADDRESS, UE_CONFIG,
UE_INTERFACE, UE_CLEAR_HALT, UE_SET_HALT }`, `struct usbnet_reply { action, effect; uint16_t len, arg, arg2; const char
*what; }`, `struct usbnet_devstate { uint8_t state /* default, address, configured */, config, alt[2]; }`. Functions:
`void usbnet_desc_init(const char *board_name)` (serial and MAC strings into static buffers), `int usbnet_setup_reply(const
struct usbnet_setup *s, const struct usbnet_devstate *st, uint8_t *buf, size_t cap, struct usbnet_reply *r)` (fills `buf`
for UA_IN, never touches hardware, all of section 6's table), `void usbnet_mac(uint8_t out[6], int phone)`. Byte tables
`static const uint8_t` exactly as section 7. Plain C, no kernel headers beyond `<stdint.h>`, `<stddef.h>`, `<stdbool.h>`,
so it can be syntax-checked alone (`clang -fsyntax-only`). Acceptance: the orchestrator compares the tables with section 7
byte for byte and walks the table of section 6 through the code; the kernel builds. Writes: nothing.
**3c-2 the DWC3 device layer.** New `drivers/board/usbnet_dwc3.h`, `drivers/board/usbnet_dwc3.c`. Input `struct usbnet_hw
{ vm_offset_t dwc3, evt_va, ctl_va; uint64_t evt_pa, ctl_pa; }`. Functions: `static void reg_step(name, off, val)` (log then
write, like `write_step`), `static int ep_cmd(...)` (section 2), `static void trb_put(...)`, `static void ep0_setup_start()`,
`static void ep0_stall()`, `static void ep0_event(ev)`, `static void dev_event(ev)`, `static void bus_clean(reason)`,
`static int configure_data_eps()`, public `int usbnet_dwc3_prepare(const struct usbnet_hw *)` (steps 1-9),
`int usbnet_dwc3_connect(void)` (10-12), `int usbnet_dwc3_poll(void)` (drains events; returns 1 once configured, <0 on a
fatal error), `void usbnet_dwc3_quiesce(void)` (R1-R3), `void usbnet_dwc3_summary(void)` (counts: resets, setups, stalls,
speed, address, config). Writes exactly the registers of sections 2-5 (DCFG, DCTL, DEVTEN, DALEPENA, GEVNTCOUNT,
DEPCMDPAR0-2/DEPCMD of physical 0, 1, 2, 3, 7) and TRBs in the control page. Acceptance: builds; reviewed against
sections 2-5 value by value (each constant above appears once, named).
**3c-3 the glue in `drivers/board/usbnet.c`.** `hakios_usbnet_start()`: accept stage 3; parse `usbnet_step` (1 prepare
only, 2 enumerate; default 2). `control_page_get()` next to `event_buffer_get()` (PA = event_pa - 0x4000, same mapping,
zeroed, logged). Thread for stage 3: claim (existing), `usbnet_take_controller()` (3b, unchanged), `usbnet_desc_init(
hakios_board()->name)`, `usbnet_dwc3_prepare()`; step 1: quiesce and release; step 2: `usbnet_dwc3_connect()`, poll every
1 ms with the bounds of section 5 (5 s connect, 20 s configured, release started 55 s after the claim ack), log `usbnet: enumerated: address A, configured
after N ms` once, keep polling to the 55 s point, then `usbnet_dwc3_quiesce()`, summary, `loader_usb_release(3000)`, `done`.
Also: the four new files in the kernel's file list (orchestrator: `kernel/patches/0001-build.patch` through
`kernel/export.sh`), `usbnet_step` in `Documentation/boot-args.md` (`tools/bootargs.py --write`). Writes: none of its own
beyond 3b's and the calls.

Boots (each needs the go-ahead of spec 038; nothing is flashed: kernel only):
- **Boot A** `usbnet=1 usbnet_stage=3 usbnet_step=1 cpus=4`: commands on the halted core, no RUN_STOP. Expected log: every
  DEPCMD `status 0` in well under 20 ms, a resource index for the SETUP STARTTRANSFER, DALEPENA 0x3, the TRB at 0xefff8000
  still `ctrl 0xc23` (HWO set: nothing received), then the release and fastboot back; the Mac sees what 3b saw (gone at about
  21 s, back after the release). Low risk: the bus never sees the device.
- **Boot B** `usbnet_step=2`: the **first boot that can enumerate, the risky one**. Expected log: `running after N ms`,
  `bus reset #1`, `connect done: speed 0 (high)`, ep0 MODIFY status 0, the setup lines of section 6 in about that order,
  `address A`, `SET_CONFIGURATION 1`, `enumerated`, then the release. On the Mac during the hold:
  `system_profiler SPUSBDataType` lists "HakiOS Ethernet" (manufacturer HakiOS, serial HakiOS-a52q, VID 0x18d1 PID 0xd00e),
  `ifconfig -a` shows a new `enN` with ether 02:48:4d:e5:1c:4e, inactive; after the release `fastboot devices` lists the
  phone. Read the log with the usual `oem stop`/`oem log`/`get_staged` after the release (livelog cannot work while claimed).
- **Boots C, D**: the same twice more (3d's "three times"), without changes.
If B shows no reset event: section 5 releases after 5 s; next look is DSTS link state in the log (risk 1).

## Risks specific to 3c
1. **RUN_STOP without a soft reset does not reconnect** (the usb31 guide wants CSFTRST after a device-initiated
   disconnect). Seen as: DSTS stays halted, or running with no reset/connect-done event in 5 s. The 5 s bound releases; the
   loader's restart is the verified 3b path. A CSFTRST is not tried in 3c (spec 038 forbids it; it would reset the
   firmware's PHY-side setup, Bergamota 0089); it would need its own spec.
2. **A wrong DEPCMD**: CMDACT never clears (the core waits on a resource or clock), or status 1 (no resource) / other. Each
   command logs before, and after: status, elapsed us, DEPCMD; a timeout also logs PAR0-2, DSTS, DCTL, GEVNTCOUNT and
   releases. A bad TRB address can make the core DMA into the wrong RAM: the TRB PA is printed in the command's log line and
   must be 0xefff8000 or 0xefff8010; stale firmware transfers on physical 0-3 are cleared by DEPSTARTCFG(0) and DALEPENA 0
   [I: if the first STARTTRANSFER fails with status 1, ENDTRANSFER with FORCERM on physicals 0 and 1, rsc 0 then 1, as 3b's
   fallback, and retry once].
3. **The host never enumerates** (descriptor error, a request answered wrongly): bounds of section 5 (5 s, 20 s, 55 s) end
   in the same release; the log lists every setup and its answer, which is what the next iteration needs.
4. **RUN_STOP left set at release**: forbidden by R2; R2 also acknowledges events while waiting (the 3b lesson). If the
   halt fails within 1 s, log it, still write DEVTEN 0 and DALEPENA 0 and release (the loader's `stop()`/`start()` is the
   only recovery left; power cycle otherwise).
5. **Loader's dead-man switch**: the watchdog is fed only while the host spoke within 180 s (`HOST_SILENCE_SECONDS`,
   `arch/arm64/boot/src/othercore.c`); while claimed the loader receives nothing. 3c claims at 20 s and holds it at most 60 s
   (claim to release, section 5), so the host's last command (the boot upload or `oem log` just before
   the claim) is at most about 80 s old at the release: safe. Stage 4+ (a claim for the whole run) needs the loader to count
   "claimed and the kernel's heartbeat goes up" as host contact (spec 038 status log, open item).
6. **Log speed**: every register write is logged through `hakios_say`; if a line costs milliseconds, a status stage could
   miss the 50 ms rule. The log of boot B shows timestamps per setup; if late, log one line per command (already so) and
   drop the raw event lines first.
7. **SuperSpeed**: DEVSPD 4 lets the core try SS first; on this USB 2.0 port it falls back to HS as UEFI's did [P]. A
   connect done with speed 4 releases (section 4).

## Files touched
New: `drivers/board/usbnet_desc.{c,h}` (3c-1), `drivers/board/usbnet_dwc3.{c,h}` (3c-2). Changed: `drivers/board/usbnet.c`
(3c-3), `kernel/patches/0001-build.patch` (file list), `Documentation/boot-args.md` (generated). Loader: none.

## Acceptance
Spec 038's 3c line: on the Mac, `system_profiler SPUSBDataType` lists HakiOS Ethernet and `ifconfig -a` shows a new `enN`
with the MAC above, while the kernel log shows the setup requests and `SET_CONFIGURATION 1`; after the release fastboot is
back. Three boots in a row. A boot without `usbnet=1`, or with stages 1 and 2, behaves as before.

## Boot args and feature flags
`usbnet_stage=3` (new value), `usbnet_step=1|2` (new, default 2; only read with stage 3).

## Steps needing explicit permission
Build and boot (allowed by the milestone). The first boot with step 1 and the first with step 2 each need the user's yes
(DWC3 writes, spec 038). No flash.

## Data hygiene
The serial and the MAC come from the board name only. Register values are data. No firmware content.

## Status log
- 2026-12-03: design written from spec 038 (3a, 3b accepted), the probe values of spec 036, Linux dwc3 (core.h, gadget.h,
  gadget.c, ep0.c) and Bergamota's driver; not implemented.
- 2026-12-03 (implemented by three small-model implementors from briefs, one per piece: 3c-1 `usbnet_desc.{h,c}`, 3c-2 `usbnet_dwc3.{h,c}`, 3c-3 the glue in `usbnet.c`; the orchestrator read the diffs). Review: 3c-1's configuration descriptor decoded from the code is byte for byte section 7 (80 bytes, ECM layout valid, MAC string 02484DE51C4E for a52q); 3c-2's constants match Linux's core.h/gadget.h as far as checked (DEPCFG parameters, DCFG DEVADDR mask, the command codes), its ep_cmd and the prepare/connect/quiesce sequences follow the recipe; interface points between the pieces were checked (return convention 0/-1, halt-effect `arg` as the USB endpoint address, device-state numbers). The four-file set builds with no error or warning on its first compile (kernel with `usbnet_desc.c` and `usbnet_dwc3.c` in the file list, `0001-build.patch`).
- 2026-12-03 (Boot A, `usbnet=1 usbnet_stage=3 usbnet_step=1 cpus=4`, ACCEPTED): after the 3b steps: `DCFG <- 0x480804 (was 0x48080c)`; `EP0 DEPSTARTCFG` status 0; `EP0 SETEPCONFIG par0 0x1000 par1 0x500` status 0; `EP0 SETTRANSFRESOURCE` status 0 (resource 1); `EP1 SETEPCONFIG par0 0x1000 par1 0x2000500` status 0; `EP1 SETTRANSFRESOURCE` status 0 (resource 2); `DALEPENA <- 0x3`; `EP0 STARTTRANSFER par0 0 par1 0xefff8000` status 0, resource index 0; `SETUP armed`; every command completed on the first poll (0 us counted). Control page at physical 0xefff8000. FIFO sizes read: GTXFIFOSIZ0 0x42, 1 0x420184, 2 0x1c60184, 3 0x34a0184, GRXFIFOSIZ0 0x305. Release: quiesce R1 to R3 (halted after 0 ms), release acknowledged after 622 ms, fastboot back; the Mac saw only the take-back's re-enumeration. Note for Boot B: the SETUP STARTTRANSFER reported resource index 0 (Linux typically gets a non-zero index; the status was 0): if the host's first SETUP never arrives, check whether an ENDTRANSFER with that index (0) is needed or whether the index is simply 0 for ep0. Boot B (`usbnet_step=2`) is the first boot that sets RUN_STOP and can enumerate: it needs the user's yes.
- 2026-12-03 (Boot B, `usbnet_step=2`, ACCEPTED, then repeated twice): the first boot with the run bit. Log: `DEVTEN <- 0xa0f`, `DCTL <- 0x90f00000 (was 0x10f00000)`, running after 0 ms; link-state events (early suspend, SS.disabled, U0, suspend) as the link trains; `bus reset #1`; `connect done: speed 0 (high)`; ep0 `SETEPCONFIG par0 0x80000200` (MODIFY to 64 bytes) status 0; the host's setup requests answered: SET_ADDRESS (address 2: `DCFG <- 0x480814`), GET_DESCRIPTOR device (18 bytes, data stage done on EP1, 0 bytes left, TRBSTS 0), the string descriptors, the configuration, SET_CONFIGURATION 1. `usbnet: enumerated: configured after 303 ms`; summary `bus resets 1, setups 25, stalls 0, speed high, address 2, configuration 1`; then quiesce (halted after 0 ms) and `release acknowledged after 622 ms`; fastboot back at about 77 s. On the Mac: `ioreg -p IOUSB` listed "HakiOS" from 21.6 s to 76.5 s; macOS created a new interface (`en9`) with `ether 02:48:4d:e5:1c:4e` (the iMACAddress the descriptor gives), flags UP, BROADCAST, RUNNING, SIMPLEX, MULTICAST, mtu 1500, present at 30, 40 and 50 s after boot start and gone after the release. `system_profiler SPUSBDataType` printed no HakiOS entry in the one sample taken (timing: it takes about 20 s to run); `ifconfig` is the evidence. Answers to the open questions of this spec: RUN_STOP reconnects without a core soft reset (risk 1 of section 5 did not happen); DEPSTARTCFG(0) cleared the firmware's leftover resources (no endpoint command failed); the SETUP STARTTRANSFER's resource index 0 is normal for ep0 (the first SETUP arrived and was answered); the port links at high speed; the log rate was enough for the control-transfer limits (no timeout, no stall).
- 2026-12-03 (acceptance of 3c and of 3d, hand-back): Boots B, C and D, the same arguments: each enumerated (interface appeared at 21.8 s, disappeared at about 76.7 s), each released and brought fastboot back at about 77.8 s without a power cycle. Three in a row.
