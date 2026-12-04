# 042 — USB stage 4: the CDC-ECM data path, en2 at 192.168.7.2, ping from the Mac (design)

Status: design (2026-12-03). Detailed design of stage 4 of spec 033/038 (spec 013, milestone M4), written after stages 0 to 3
(specs 036, 037, 038, 041) were accepted on the phone. Nothing here is built. Tags as in spec 041: **[V: source]** = checked in
that source (this repository's files; Linux `drivers/usb/dwc3/{core.h,gadget.c}` and `drivers/usb/gadget/function/f_ecm.c`,
`u_ether.h` at mainline; Bergamota `xnu/patches-11215/00NN-*.patch`, `docs/SSH_OVER_USB.md`, `tools/bergamota-usbnet.sh`; the
XNU 12377 tree the kernel is built from); **[P]** = seen on this phone (status logs of 036-041); **[I]** = inferred, with what to check.

## Objective
With `usbnet=1 usbnet_stage=4` the kernel enumerates as in 3c, attaches a third network interface `en2` (phone MAC
02:48:4d:e5:1c:4f, 192.168.7.2/24), moves Ethernet frames between the DWC3 bulk endpoints and the BSD stack, and tells the
host the link is up. Observed on the Mac: `ping 192.168.7.2` answers while the kernel holds the controller (default 300 s),
then the controller goes back to the loader and fastboot works again. Stage 5 (UDP log on 5140) and stage 6 (SSH) only need
what this stage leaves (section 7).

## Bergamota reference and the iOS 26 difference
Bergamota 0075 (`ud_configure`, `ud_rx_arm`, `ud_rx_done`, `ud_tx_kick_locked`, `ud_if_create`), 0076 (one mbuf with a
cluster), 0081 (`NETWORK_CONNECTION` on SET_INTERFACE alt 1, KEV_DL_LINK_ON/OFF, SIOCGIFMEDIA), 0107 (bus reset ends the data
transfers) run ECM against a macOS host with **one-shot TRBs**: one TRB per direction, `TRBCTL_NORMAL|HWO|LST|ISP_IMI|IOC`
(0xc13), XferComplete only, STARTTRANSFER for every frame; RX buffer 0x800 bytes, length = 0x800 - TRB size field; TX pads a
frame whose length is a multiple of 512 by one byte instead of a ZLP; the address 192.168.7.2/24 is set in the kernel with
`proto_plumb(PF_INET)` + `sock_socket` + `SIOCAIFADDR`, then IFF_UP|IFF_RUNNING [V: 0075, 0076, 0081, 0107]. Differences
here: the interface is made by `drivers/board/net.c` (unit 2, `en2`), not by the USB driver; DMA memory is the lowdma
window mapped Normal non-cacheable, so no cache maintenance (Bergamota's `ud_sync`) and no bounce copies; DWC3 commands are
issued from one thread only (Bergamota kicks TX from the stack's thread under its lock).
Linux keeps a bulk transfer alive instead: a 256-TRB ring with a link TRB, `NORMAL|CSP|IOC|HWO` per TRB (CSP on OUT), no LST,
XferInProgress events, and UPDATETRANSFER (no PAR writes, CMDACT and CMDIOC cleared: "no response") for new TRBs
[V: gadget.c `__dwc3_gadget_ep_enable` link TRB, `dwc3_prepare_one_trb`, `dwc3_send_gadget_ep_cmd`, `__dwc3_gadget_kick_transfer`].
Stage 4 takes Bergamota's pattern first (it worked with macOS, and it needs no new DEPCFG bits: 3c's bulk parameter 1 is
already XferComplete only); the Linux ring is the later throughput step 4f.

## Current state (after 3c) [V: repo] [P]
- `usbnet.c`: stage 3 claims at drivers-up + 20 s, takes the controller (3b), maps the control page at PA 0xefff8000, prepares,
  connects, polls `usbnet_dwc3_poll()` every 1 ms until 55 s after the claim, then `usbnet_dwc3_summary()`,
  `usbnet_dwc3_quiesce()`, `loader_usb_release(3000)`. Boot args `usbnet`, `usbnet_stage` (1-3), `usbnet_step` (1-2).
- `usbnet_dwc3.c`: `configure_data_eps()` (SET_CONFIGURATION 1) issues DEPSTARTCFG(2), SETEPCONFIG/SETTRANSFRESOURCE for physical
  2 (p0 0x1004, p1 0x04000100), 3 (0x21004, 0x06000100), 7 (0x60086, 0x0e080100), DALEPENA 0x8f; **no transfer**. `apply_effect`
  stores SET_INTERFACE's alt only. `bus_clean()` ENDTRANSFERs every `started[n]`, CLEARSTALLs 2/3/7 if configured, DALEPENA 0x3.
  `quiesce` R1(b) ENDTRANSFERs started physical 2..7. Every `ep_cmd`, every raw event and every GEVNTCOUNT acknowledgement is
  logged through `hakios_say` (loader log ring, 1 MB).
- `net.c` / `net.h`: `HAKIOS_NET_UNITS 2` (en0 radio/virtio, en1 modem `cell.c`); `hakios_net_attach()` once per unit, no detach;
  `net_output()` calls the link's `transmit` under the unit's `tx_lock`; `hakios_net_input_unit()` copies into one mbuf
  (`mbuf_allocpacket` with maxchunks 1, so Bergamota 0076's zero-length first mbuf cannot happen) and calls `ifnet_input`;
  offload and capabilities are 0 (no checksum offload), MTU 1500, frame max 1514; `SIOCSIFADDR` sets IFF_UP, IFF_RUNNING only
  on `SIOCSIFFLAGS`. No code in this tree sets an IPv4 address from the kernel (en1 gets one by DHCP from configd, answered by
  `cell.c` itself). configd makes no service for an interface without an IOKit object (`net_test.m` header,
  `MiniIONetworkStack.cpp`), so en2 is configured by the kernel.
- Host [P]: macOS made `en9` with ether 02:48:4d:e5:1c:4e, UP/RUNNING, during the 3c holds. Whether macOS sent
  SET_INTERFACE(1, 1) in 3c is not recorded in the spec logs [I: read a 3c log for `interface 1 alt 1`].

## Design

### 1. Memory (control page PA 0xefff8000, mapped Normal non-cacheable by `control_page_get()`)
The reserved area of spec 041 is **enough for the one-shot design**; no other page is needed in stage 4.
| Off | PA | Size | Use |
|---|---|---|---|
| 0x020 | 0xefff8020 | 16 | TRB bulk OUT (physical 2), RX |
| 0x030 | 0xefff8030 | 16 | TRB bulk IN (physical 3), TX |
| 0x040 | 0xefff8040 | 16 | TRB interrupt IN (physical 7), notifications |
| 0x050 | | 0x30 | 3 TRBs spare |
| 0x1000 | 0xefff9000 | 2048 | RX buffer (one; copied out before re-arm) |
| 0x1800 | 0xefff9800 | 4 x 2048 | TX slots 0-3 (0x1800, 0x2000, 0x2800, 0x3000) |
| 0x3800 | 0xefffb800 | 16 | notification buffer (8 B NETWORK_CONNECTION or 16 B SPEED_CHANGE) |
| 0x3810 | | to 0x3fff | spare |
2048 is a multiple of 512, as an OUT TRB must be [V: gadget.c `dwc3_needs_extra_trb`: Linux adds an alignment TRB otherwise].
TRB writes as in spec 041 s1 (`trb_put`: bpl, bph, size, `dmb oshst`, ctrl last, barrier); a TRB is never written while its
HWO is 1 (read ctrl first; if HWO is set, log and do not touch). After an event, `dmb oshld` before reading the TRB.
Ring (4f, later): 8 x 2 KB RX needs 16 KB more: the page below, PA event_pa - 0x8000 (0xefff4000), mapped the same way, holds the
eight buffers; the nine ring TRBs (8 + link) go in the control page's unused 0x600-0x68f. [I: only `usbnet.c` parses `lowdma`
in `drivers/`, but the loader's `window.c` says the sound and the Wi-Fi use the window; before 4f check `adsp.c`, `audio.c`
and the Wi-Fi allocator for anything placed at the top of the window.]

### 2. DWC3 recipe (physical n's registers as spec 041 s2; constants as there)
One-shot TRB control word for every data TRB: `TRBCTL_NORMAL<<4 | HWO | LST | ISP_IMI | IOC` = **0xc13** [V: Bergamota 0073
`ud_start` adds HWO|LST|ISP_IMI|IOC; 0075 passes TRBCTL_NORMAL].
- **Start (any data endpoint)**: `trb_put(off, buf_pa, size, 0xc13)`; STARTTRANSFER on physical n: PAR0 = 0 (TRB PA high),
  PAR1 = TRB PA low, PAR2 = 0, DEPCMD = 0x406 (|CMDACT); poll CMDACT (20 ms bound); status must be 0; save DEPCMD bits 22:16
  as `xfer_rsc[n]`, `started[n] = true` (existing `xfer_start()`, but through a quiet `ep_cmd`, section 2.4).
- **RX arm** (physical 2): TRB 0x020, buffer 0xefff9000, size 2048. Re-armed after every RX XferComplete while `data_up`.
- **TX start** (physical 3): TRB 0x030, buffer = slot PA, size = frame length (padded, below). One TRB in flight.
- **Notify** (physical 7): TRB 0x040, buffer 0xefffb800, size 8 (or 16). One in flight; the next one waits for its XferComplete.
- **End** (data down, release): ENDTRANSFER|FORCERM without CMDIOC, `0x808 | xfer_rsc[n] << 16`, not polled, 1 ms wait (existing
  `ep_cmd` rule; Linux clears TRANSFER_STARTED at once in that case [V: gadget.c `__dwc3_stop_active_transfer`]); then
  `started[n] = false` and the TRB's ctrl word is written 0.
- **Toggle reset at alt 1**: CLEARSTALL (0x405) on physical 2 and 3 before the first RX arm of an alt-1 selection [I: the
  databook's Clear Stall resets the sequence number; Linux reaches the same by disabling and re-enabling the endpoints; check
  databook 3.30a "Clear Stall"]. Harmless when not stalled; 3c's `bus_clean()` already sends it.
- **UPDATETRANSFER** is not used by the one-shot design (each frame is a new transfer; LST ends it).

#### 2.1 Events added to `drain()`/`dispatch()` (physical >= 2; today: "logged only")
Endpoint event word: phys bits 5:1, type 9:6, status 15:12 [V: core.h]. Status bits for XferComplete: BUSERR 0, SHORT 1, IOC 2,
LST 3 [V: core.h `DEPEVT_STATUS_*`]. Raw words: RX done 0x0044 | st<<12 (a short frame with IOC+LST: 0xe044), TX done
0x0046 | st<<12 (0xc046), notify done 0x004e | st<<12 (0xc04e). XferNotReady and XferInProgress are not enabled on 2/3/7
(parameter 1 = 0x100), so they do not come; any other type on 2/3/7 is counted as `bad events` and logged (first 8 only).
- **XferComplete phys 2 (RX)**: `started[2] = false`; if `!data_up` ignore. `dmb oshld`; read TRB word 2: `rem = size & 0xffffff`,
  `trbsts = size >> 28`; `len = 2048 - rem` [V: 0075 `ud_rx_done`; Linux reclaim adds the size field to `remaining`]. If BUSERR,
  `trbsts != 0`, HWO still set, `len < 14` or `len > 1514`: count `rx_bad`, log the first 8 (event word, len, trbsts), no
  delivery. Else `hakios_net_input_unit(USBNET_UNIT, rx_va, len)` (copies the frame; the buffer is ours again on return).
  Then RX arm. Never hold the TX lock here.
- **XferComplete phys 3 (TX)**: `started[3] = false`; lock; if `!data_up || !tx_busy` (a completion after `data_down()`
  emptied the queue): unlock, return. Else `tx_busy = false`, `tx_head = (tx_head+1) % 4`, `tx_count--`, `tx_frames++`;
  **unlock, then** `tx_kick()` (it takes the lock itself; `lck_mtx` is not recursive). BUSERR counts `tx_bad`.
- **XferComplete phys 7**: `started[7] = false`; if a SPEED_CHANGE is pending (optional), start it.

#### 2.2 TX queue (the only part other threads touch)
`static LCK_MTX_DECLARE(tx_lock, ...)` (the `cell.c` pattern). State: `data_up`, `tx_head`, `tx_count` (0-4), `tx_len[4]`,
`tx_busy`. `bool usbnet_dwc3_transmit(mbuf_t packet, size_t length)` is the link's `transmit` (called by `net_output()` under
net.c's own `tx_lock`, from any thread, never in interrupt context [V: net.h]): lock; if `!data_up` or `tx_count == 4`:
unlock, return false (net.c counts the drop). Slot `s = (tx_head + tx_count) % 4`; `mbuf_copydata(packet, 0, length, slot_va)`;
**ZLP rule**: if `length % 512 == 0` (only 512 and 1024 are possible with frames <= 1514), write one 0 byte at
`slot_va[length]` and `length++` (Bergamota 0075's pad; the IP length field makes the receiver ignore it [V]); `tx_len[s] =
length`; `tx_count++`; unlock; return true. **No DWC3 register is written here.**
`tx_kick()` (usbnet thread only, after every `drain()` and after a TX completion): lock; if `data_up && !tx_busy && tx_count`:
`s = tx_head`, `tx_busy = true`; unlock; TX start on slot s. If the STARTTRANSFER fails: `failed = true` (release).
RX ZLP rule: a host frame of 512 or 1024 bytes is ended by a ZLP (CDC ECM 1.2: a transfer that is a multiple of wMaxPacketSize
ends with a short or zero-length packet [I: check macOS does; the 512/1024 ping test of boot B3 shows it]). With LST+ISP_IMI
the short or zero packet completes the TRB; if a host did not send it, two frames would merge: caught by `len > 1514`.

#### 2.3 Link up and down
- **SET_INTERFACE wIndex 1 alt 1** in state CONFIGURED (in `apply_effect`, effect UE_INTERFACE, `arg == 1, arg2 == 1`), with
  `usbnet_step` 2: `data_down("alt 1 again")` if `data_up`; CLEARSTALL 2 and 3; under the lock `data_up = true`, queue empty;
  RX arm; NETWORK_CONNECTION; log `usbnet: data: alt 1: RX armed, NETWORK_CONNECTION sent`. These are four DEPCMDs of a few
  microseconds each [P: 3c, every command "0 us"], inside the SET_INTERFACE request's 50 ms status window. Nothing slow
  (interface attach, socket calls, printing of frames) runs in the handler: the network side only reads `data_up` (section 3, link state).
  With `usbnet_step` 1 the handler only logs `interface 1 alt 1` (as today).
- **`data_down(reason)`**, the one exit for every case: alt 0 on interface 1, SET_CONFIGURATION 0, bus reset and disconnect
  (called first thing in `bus_clean()`), a fatal error, and the release. Two halves: `data_stop()`: under the lock
  `data_up = false`, `tx_count = 0`, `tx_head = 0`, `tx_busy = false` (queued frames are dropped and counted); unlock.
  `data_end()`: ENDTRANSFER|FORCERM on each of 2, 3, 7 with `started[n]`; zero the three TRB ctrl words; log once with the
  reason. `data_down()` = both. At the release they are split: `data_stop()` is the first line of `usbnet_dwc3_quiesce()` (no
  new arm, no new queueing), `data_end()` runs between R1(a) (ep0 back in SETUP) and R1(b), so the ENDTRANSFERs are issued
  with ep0 in SETUP as Linux wants (risk 8). Afterwards R1(b) and `bus_clean()`'s own loop find 2/3/7 not started.
- **NETWORK_CONNECTION** (8 bytes at 0xefffb800): `a1 00 01 00 00 00 00 00`: bmRequestType 0xA1, bNotificationCode 0x00,
  wValue 1 (connected), **wIndex 0** (the communications interface, not 1), wLength 0 [V: f_ecm.c `ecm_do_notify` sets wIndex to
  `ctrl_id`; Bergamota 0075 `ud_notify_connected` writes interface 0]. Sent once per alt-1 selection, after RX is armed.
- **SPEED_CHANGE** (optional, `usbnet_speed=1`, 16 bytes, after the connection's XferComplete, as f_ecm orders them):
  `a1 2a 00 00 00 00 08 00` + DLBitRate + ULBitRate, each 425984000 LE = `00 00 64 19` (13 x 512 x 8 x 1000 x 8, Linux's
  high-speed figure) [V: f_ecm.c, u_ether.h `gether_bitrate`]. 16 bytes equal the endpoint's max packet: one packet, no ZLP
  (Linux sends exactly this) [V]. Off by default: Bergamota never sent it [V: 0075/0081].

#### 2.4 Logging (what must go quiet; otherwise the 1 MB ring wraps in minutes and stage 5 feeds itself)
- `ep_cmd()`: add `ep_cmd_q(n, cmd, p0, p1, p2)` with the same writes and polling: the **first** call per physical endpoint
  is logged in full (as `ep_cmd()`, so the TRB PA of the first STARTTRANSFER on 2, 3, 7 is in the log, risk 1); after that it
  logs only a non-zero status or a CMDACT timeout (the same TIMEOUT line as today). Use it for STARTTRANSFER and the TRB-related ENDTRANSFER on 2, 3, 7.
  CLEARSTALL and everything on 0/1 keep the logged `ep_cmd()`.
- `drain()`: the raw `usbnet: event %#x` line only for device events and physical 0/1; for 2/3/7 only the first 8 events of the
  run. The `usbnet: step: GEVNTCOUNT <- ... (acknowledged)` line only when the pass contained a device event or a physical 0/1
  event. `dispatch()`'s "EP%u event (no transfer in 3c)" line goes (physical >= 2 is now dispatched).
- One counter line every 10 s while anything changed (the glue calls `usbnet_dwc3_data_stats()`):
  `usbnet: data: rx F frames B bytes, tx F frames B bytes, dropped tx-full N, rx-bad N, tx-bad N, bad events N`.
- Frame lines: net.c's existing boot arg `net_trace=N` (first N frames each way: ARP, ICMP, ports) [V: net.c `trace_frame`].

#### 2.5 Throughput and timing [I]
One RX TRB and one TX TRB: at most one frame per direction per poll pass. The pass sleeps 1 ms (`delay_for_interval`), so about
500-1000 frames/s each way, 0.7-1.4 MB/s at full frames; ping RTT 1-3 ms (up to one pass for the request, one for the reply).
Bulk OUT is flow-controlled (the core NAKs while no TRB is armed), so a slow phone costs host retries, not lost frames; TX
frames are dropped only when 4 are queued (TCP retransmits; stage 5 paces its datagrams). 4f: while frames move, sleep 200 us
instead of 1 ms (net.c's thread does the same [V: net.c `net_thread`]), then the RX ring.

### 3. The kernel network side
- **Unit**: `include/board/net.h`: `HAKIOS_NET_UNITS 3`, comment "en2: USB CDC-ECM (board/usbnet.c)"; `#define USBNET_UNIT 2`
  in `usbnet_dwc3.h`. The name is `en2` (net.c names every unit "en" + unit [V]).
- **Link** (static in `usbnet.c`, it must stay [V: net.h]): `{ .name = "USB CDC-ECM", .unit = 2, .address = usbnet_mac(phone=1)
  = 02:48:4d:e5:1c:4f, .wireless = false, .up = false, .transmit = usbnet_dwc3_transmit, .poll = NULL }` (the usbnet thread
  delivers frames itself; net.c's per-unit thread then only prints its minute line).
- **Attach**: once, in the usbnet thread, after `usbnet_desc_init()` (the MAC needs it) and **before** `usbnet_dwc3_connect()`,
  link down: `hakios_net_attach(&usbnet_link)`. A second claim in the same run (none today) reuses it; there is no detach (net.c
  has none); at the release the link goes down and en2 stays, without traffic, for the rest of the run.
- **Address**: new in `net.c` (it alone holds the `ifnet_t`): `bool hakios_net_set_ipv4_unit(unsigned unit, uint32_t address,
  uint32_t mask)` (host order), declared in net.h:
  1. `proto_plumb(PF_INET, ifp)`; EEXIST is fine (in.c's SIOCAIFADDR also calls `in_domifattach` [V: XNU in.c `in_control`]).
  2. `sock_socket(PF_INET, SOCK_DGRAM, 0, NULL, NULL, &so)` [V: kpi_socket.h; under KERNEL_PRIVATE it is the macro for
     `sock_socket_internal`, otherwise the deprecated KPI: **check which one compiles without warning in drivers/board**].
  3. `struct ifaliasreq ifra` zeroed: name "en%u"; `ifra_addr` = AF_INET, sin_len 16, 192.168.7.2; `ifra_mask` 255.255.255.0;
     `ifra_broadaddr` 192.168.7.255; `sock_ioctl(so, SIOCAIFADDR, &ifra)`; `sock_close(so)`. `sock_ioctl` passes `kernproc`, so
     `in_control`'s `proc_suser` check passes [V: kpi_socket.c `sock_ioctl`, in.c `privileged`].
  4. `ifnet_set_flags(ifp, IFF_UP | IFF_RUNNING, IFF_UP | IFF_RUNNING)`: needed, since with no configd service nobody sends
     SIOCSIFFLAGS and net.c sets RUNNING only there [V: net.c `net_ioctl`; Bergamota 0075 does the same].
  5. `printf("net: en%u %u.%u.%u.%u/%u (SIOCAIFADDR %d)\n", ...)`; returns error == 0.
  Called by the usbnet thread right after the attach, before connect (no USB timing involved). The interface route
  192.168.7.0/24 comes with the address [I: in_ifinit; check `netstat -rn` later with SSH].
- **ARP and ICMP echo**: answered by the stack (inet attached by step 1, ether framer, `ether_demux`) [V: net.c uses the stock
  Ethernet framing; Bergamota needed nothing else]. IPv6, mDNS, router solicitations from the Mac are dropped by the stack.
- **Link state**: the glue keeps `last_up`; each loop pass `up = usbnet_dwc3_link()`; on change
  `hakios_net_link_state_unit(2, up)` (KEV_DL_LINK_ON/OFF, SIOCGIFMEDIA active [V: net.c]). Down again before the release.
- **Offload**: nothing to do: net.c sets `ifnet_set_offload(ifp, 0)` and capabilities 0, so the stack computes every checksum [V].
- **configd**: no service for en2, so it should leave the address alone [I: check with `net_test show` once SSH or the console
  works; if configd removes it, set it again on KEV changes or give en2 an IOKit object like `BoardWLAN.cpp`].

### 4. The loader's dead-man rule
**Finding: on a52q the dead-man switch is inert, so stage 4 needs no loader flash.** `arch/arm64/boot/dts/a52q/board.dts:26`
says `no-haven-watchdog`; `tools/boards.py:1283` turns it into `.haven_wdt = 0`; the generated
`build/boards/platforms.h` (30 Nov, before the flashed `boot-m3-usbhandshake.img` of 3 Dec) has `.haven_wdt = 0` for a52q;
`wdt_arm()` returns before arming when `!PLAT->haven_wdt` (`src/watchdog.c:68`), so `wdt_armed` stays 0, `wdt_pet()` never
pets, and `run.c` never appends `hv_wdt_pet=1` [V: all four]. The worry of spec 038 (status log) and spec 041 (risk 5) is an
inference the repository contradicts. The phone's own watchdog (qcom,wdt) did not end the 18-minute run of spec 010 [P].
The change below is still made, for boards with Haven, in the next loader flash that happens anyway:
- `src/othercore_start.c`, `run_on_other_cpu()`, in `if (arrived && live != NULL)`: before comparing,
  `flush_dcache((uint64_t)(uintptr_t)&live->heartbeat, (uint64_t)(uintptr_t)&live->heartbeat + 8);` (the pattern of
  `usb_poll_command()` for `magic5..usb_ack`); in the branch where the heartbeat changed, after `last_beat_at = ...`:
  `if (usb_given) { host_last_cmd = last_beat_at; }` (`usb_given` is declared at the top of this file, `host_last_cmd` in
  `othercore.c`, both included earlier in `loader.c` [V]). The kernel's heartbeat goes up every 10 s (`HV_WDT_PET_SECONDS`), so
  while the controller is given and the kernel lives, the host counts as present; a kernel that stops beating stops it.
- On a Haven board this does not extend the loader's own petting beyond `budget + 60` s (budget = `loader_return_after`, 0 when
  absent: 60 s); after that the kernel's `hv_wdt_pet` carries the run, as it does today. It cannot be tested on a52q.
What else must hold while the kernel keeps USB for minutes [V: `othercore_start.c`]: (a) the claim at drivers-up + 20 s is
before `NOTE_SECONDS` (24 s), after which core 0 masks its interrupts; the take-back (`usb_cycle()`) then runs masked, which
3c did at about 77 s [P]. (b) `SILENCE_SECONDS` 50: a heartbeat that stops for 50 s ends the run as hung, and the end-of-run
`usb_take_back()` then meets a core with RUN_STOP set (untested; power cycle). (c) With `loader_return_after=N` the kernel
returns at N s and the loader calls it hung at N + 180 s: the hold must end before N (below).
**How a run ends.** While claimed there is no `oem stop` (the loader does not read USB). New boot arg `usbnet_hold=SECONDS`
(stage 4 only; default 300, accepted 30-3600): the release starts at `acked + hold`, clamped to `uptime(loader_return_after)
- 15 s` when that boot arg is set (room for quiesce R1-R3, about 1.5 s, and `loader_usb_release(3000)`); the clamp is logged.
After the release fastboot is back while the kernel keeps running: `oem log`, `get_staged`, `oem stop` work as usual. Earlier
end: a power cycle (hold power and volume-down about 10 s). Later stages: "stop over the network" (section 7) must release
the controller first and only then end the run.

### 5. Host side (macOS)
macOS's ECM class driver makes `enN` (en9 in 3c; the number can change); with no configuration it runs DHCP and ends with a
169.254 self-assigned address [I]. New `tools/usbnet-mac.sh` (POSIX sh, Bergamota's `bergamota-usbnet.sh` as the model [V]):
- waits up to `WAIT` s (default 120) for the interface whose `ether` is 02:48:4d:e5:1c:4e
  (`ifconfig -a | awk -v m=... '/^[a-z]/{i=$1} $1=="ether" && tolower($2)==m {sub(":","",i); print i}'`);
- if run as root (`id -u` = 0): `ifconfig "$if" inet 192.168.7.1 netmask 255.255.255.0 up`; otherwise prints that command
  with `sudo` and exits 0 (it never calls sudo itself); prints the persistent alternative: `networksetup -listallhardwareports`
  to find the service name, then `sudo networksetup -setmanual "<service>" 192.168.7.1 255.255.255.0` (macOS keeps it for the
  same device across enumerations [I]);
- then `ping -c 5 192.168.7.2` (option `-n` skips it); option `-l` (stage 5): `nc -u -l 5140` (macOS nc syntax).
The address is lost at each re-enumeration (every run) unless the networksetup form is used.

## Implementation pieces (small-model implementors; one brief each)
**4a loader dead-man rule** (portability only): `arch/arm64/boot/src/othercore_start.c` as section 4. Build the loader
(`arch/arm64/boot/build.sh`); **no flash for this alone**: ship it with the next loader flash; no effect on a52q.
**4b net side**: `include/board/net.h` (`HAKIOS_NET_UNITS 3`, comment, `hakios_net_set_ipv4_unit` declaration),
`drivers/board/net.c` (the function of section 3; includes `<sys/kpi_socket.h>`, `<net/kpi_protocol.h>`). No other net.c
change. Writes: nothing at boot unless called.
**4c data path**: `drivers/board/usbnet_dwc3.{h,c}`: constants of section 1-2 (named, each once); `ep_cmd_q()`; `data_stop()`,
`data_end()`, `data_down()`; `data_up_alt1()`; `rx_arm()`, `tx_kick()`, `notify_start()`; `usbnet_data_event(ev)` called from `dispatch()` for physical >= 2;
hooks: `apply_effect` (UE_INTERFACE on interface 1, UE_CONFIG 0), `bus_clean()` (first line `data_down`), `usbnet_dwc3_quiesce()`
(first line `data_stop()`; `data_end("release")` between R1(a) and R1(b)); public `bool usbnet_dwc3_transmit(mbuf_t, size_t)`, `int usbnet_dwc3_link(void)`,
`void usbnet_dwc3_data_stats(void)`, `void usbnet_dwc3_set_data(int on)` (from `usbnet_step`); the logging changes of 2.4.
Writes (new): TRBs and buffers at control page 0x020-0x04f, 0x1000-0x380f; DEPCMDPAR0-2/DEPCMD of physical 2, 3, 7
(STARTTRANSFER, ENDTRANSFER, CLEARSTALL). Nothing else.
**4d glue**: `drivers/board/usbnet.c`: accept stage 4; parse `usbnet_hold` (default 300, clamp 30-3600, then the
`loader_return_after` clamp) and `usbnet_step` (stage 4: 1 = enumerate + en2 + address, data endpoints not started; 2 =
data path, default); `usbnet_speed` (0/1). Stage 4 = stage 3's sequence plus, after `usbnet_desc_init()`: fill the link's
MAC with `usbnet_mac(addr, 1)`, `hakios_net_attach()`, `hakios_net_set_ipv4_unit(2, 0xc0a80702, 0xffffff00)` (a failure of
either logs and goes on: enumeration still runs, data stays off); the poll loop to `release_at`, with the link-state sync and the
10 s stats line; at the end link down, summary, quiesce, release. `Documentation/boot-args.md` (`tools/bootargs.py --write`).
No new file, so the kernel file list (`0001-build.patch`) is unchanged.
**4e host script**: `tools/usbnet-mac.sh` (section 5); `sh -n` only.
**4f (later, throughput)**: the 200 us busy sleep, then the RX ring (8 TRBs `NORMAL|CSP|IOC|HWO` = 0x819 + a link TRB
`TRBCTL 8 | HWO` = 0x81 pointing at TRB 0; DEPCFG p1 of physical 2 = 0x04000300 (XferInProgress); one STARTTRANSFER; on
XferInProgress walk from `rx_next` while HWO == 0, deliver, re-arm, then UPDATETRANSFER `7 | rsc << 16` with CMDACT and CMDIOC
clear and no PAR writes [V: gadget.c]). Its own design review after B3.

### Boots (kernel only; nothing is flashed in stage 4; each boot needs the user's go-ahead)
Common args: `usbnet=1 usbnet_stage=4 cpus=4 net_trace=20`. Read the log after the release with `oem log`/`get_staged`
(`livelog.sh` cannot work while claimed).
- **B1** `usbnet_step=1 usbnet_hold=60`: no new DWC3 write beyond 3c. Log: `net: en2 attached on USB CDC-ECM, address
  02:48:4d:e5:1c:4f, link down`, `net: en2 192.168.7.2/24 (SIOCAIFADDR 0)`, the 3c enumeration, and **`usbnet: interface 1 alt 1`
  within 10 s of `enumerated`** (this answers whether macOS selects alt 1 before any bulk traffic); release, fastboot back.
  Mac: the interface appears; `tools/usbnet-mac.sh` finds it; ping fails (no data path): expected. If alt 1 never comes:
  stop and look at the setup log (the data interface descriptor, SET_INTERFACE answers); do **not** arm the endpoints at
  SET_CONFIGURATION instead.
- **B2** `usbnet_step=2 usbnet_hold=120`: **the first bulk transfers: needs the user's explicit yes** (new DWC3 writes on
  physical 2, 3, 7). Log: `data: alt 1: RX armed, NETWORK_CONNECTION sent`, `net: en2's link (USB CDC-ECM) is up`, frame
  lines (ARP in and out, ICMP in and out), the stats line with rx/tx growing and the bad counts 0, `data down (release)`,
  release. Mac: run the script as root (or its printed command); `ifconfig enN` shows `inet 192.168.7.1` and (with the
  notification) `status: active` [I]; `ping -c 20 192.168.7.2` answers, 0% loss, RTT under 5 ms; `arp -n 192.168.7.2` shows
  02:48:4d:e5:1c:4f. After the hold `fastboot devices` lists the phone.
- **B3** same with `usbnet_hold=300`, three boots in a row (the 3d rule); in one of them also `ping -c 5 -s 470` and
  `-s 982` (512- and 1024-byte frames: the ZLP rules both ways) and `-s 1472` (1514-byte frames); `rx-bad` stays 0.
- 4a is not booted on a52q (no Haven watchdog: nothing to observe). A future board with Haven tests it with a hold past 180 s.

## Risks specific to stage 4 (and the rollback)
1. **A bulk transfer on a wrong TRB address**: the core DMAs into the wrong RAM. The quiet `ep_cmd_q` still prints the TRB PA
   of the first STARTTRANSFER on each of 2, 3, 7 (once), which must be 0xefff8020/30/40; TRB writes refuse HWO=1 TRBs.
2. **Ring overrun / event overflow**: one-shot cannot overrun (NAK flow control); the event buffer (4 KB, 1024 events) gets at
   most a few events per pass; EVNTOVERFLOW is already enabled and releases.
3. **Host frames before the phone is ready**: before alt 1 the host has no data endpoints; after it, the OUT endpoint NAKs until
   the RX TRB is armed; the address is set before RUN_STOP, so the first ARP is answered.
4. **Transmit from another thread**: only the queue is shared (mutex); all DEPCMDs come from the usbnet thread; the lock is
   never held across `hakios_net_input_unit()` (the stack may transmit while handling input) nor across a DEPCMD.
5. **Polling thread throughput**: about 1 MB/s and 1-3 ms RTT (2.5); enough for ping, SSH and a 100 ms UDP log.
6. **Packet loss**: TX drops at 4 queued frames; RX frames merged by a missing host ZLP show as `rx-bad` (len > 1514).
7. **The watchdog resetting the phone**: not on a52q (section 4); the run ends by the hold, a power cycle, or
   `loader_return_after` (clamped).
8. **A hung transfer at the release**: `data_stop()` first, then, once R1(a) has ep0 in SETUP,
   `data_end()` ends 2, 3, 7 with FORCERM before R1(b); if the core still does not halt in
   R2, the release goes on (3c behaviour) and the loader's `usb_cycle()` meets an untested state: power cycle. Linux retries an
   ENDTRANSFER that timed out once ep0 is back in SETUP [V: gadget.c `DWC3_EP_DELAY_STOP`]: the release already waits for SETUP
   (R1(a)) before ending the data transfers.
9. **configd or the stack undoing the address** [I]: seen as the address missing in later `net_test show`; fallback above.
10. **Log flooding**: section 2.4; a boot that shows more than a few hundred `usbnet:` lines per minute is a review failure.
Rollback: boot without `usbnet_stage=4` (stage 3 unchanged) or without `usbnet=1`; the previous kernel; no flash involved.

## 7. How stage 4 leaves room for stages 5 and 6
- **Stage 5, UDP log**: a kernel thread started once en2 has its address: `sock_socket(PF_INET, SOCK_DGRAM)`, every 100 ms
  `sock_sendto` of the new bytes of the loader log ring (`loader_return.c`: needs a `loader_log_copy(&pos, out, max)` like
  Bergamota 0077's `bergamota_log_copy`, starting with the last 64 KB) to 192.168.7.1:5140, at most 1400 bytes per datagram and
  at most 4 datagrams per pass (the TX queue depth); it must never print (it would feed itself) [V: Bergamota 0077]. The same
  thread can read a control port (UDP 5141 on en2 only) for "stop": release the controller (quiesce, `loader_usb_release`),
  then end the run the way `loader_stop_poll()` does (set `loader_live.stop`, which that poll reads every second) [V:
  loader_return.c]. Mac: `nc -u -l 5140`.
- **Stage 6, SSH**: dropbear bound to 192.168.7.2:22 (Bergamota's job retries until the address exists [V: SSH_OVER_USB.md]);
  the binary is not in the installed image (spec 033); needs a long `usbnet_hold` and the stage 5 stop. Keys from the Mac, never
  committed.

## Files touched
Kernel: `include/board/net.h`, `drivers/board/net.c` (4b), `drivers/board/usbnet_dwc3.{h,c}` (4c), `drivers/board/usbnet.c`
(4d), `Documentation/boot-args.md` (generated). Loader: `arch/arm64/boot/src/othercore_start.c` (4a, built, flashed later).
Host: `tools/usbnet-mac.sh` (4e).

## Acceptance
Spec 013's first network line reduced to stage 4: with `usbnet=1 usbnet_stage=4` the Mac pings 192.168.7.2 with no loss while the
kernel holds the controller, and fastboot is back after `usbnet_hold`, three boots in a row; a boot with stage 3 or without
`usbnet=1` behaves as before.

## Boot args and feature flags
`usbnet_stage=4` (new value), `usbnet_step=1|2` (stage 4 meaning: 1 no data, 2 data, default 2), `usbnet_hold=SECONDS`
(default 300, 30-3600, clamped by `loader_return_after`), `usbnet_speed=0|1` (SPEED_CHANGE, default 0). Existing: `net_trace=N`.

## Steps needing explicit permission
Build (allowed by the milestone). Every boot needs the go-ahead; B2 (the first boot that starts bulk transfers) needs the user's
explicit yes for the new DWC3 writes. No flash in stage 4; 4a waits for the next loader flash (its own yes).

## Data hygiene
The MACs come from the board name (spec 041 s7). No identity values, keys or firmware content. SSH keys (stage 6) stay on the Mac.

## Status log
- 2026-12-03: design written from specs 013, 033, 036-038, 041, the repository's USB, network and loader code, Linux dwc3 and
  f_ecm, Bergamota 0073/0075/0076/0077/0081/0107 and its SSH notes; not implemented. Corrections to the stage-4 brief: the dead-man
  switch is not armed on a52q (no flash needed); NETWORK_CONNECTION's wIndex is 0, not 1.
- 2026-12-03 (implemented by five small-model implementors from briefs, one per piece: 4a loader rule and 4e host script, 4b net side, 4c data path, 4d glue; the orchestrator read the diffs and reconciled the pieces). Reconciliation: 4d's guessed names matched the real `struct hakios_net_link` (name, unit, address, wireless, up, transmit, poll), `hakios_net_attach()` returns bool and `hakios_net_link_state_unit()` exists; 4d passes a boolean to `usbnet_dwc3_set_data()` (any non-zero means on, so `step == 2` and not the raw step); `usbnet_speed` is parsed but not wired to the data path (the optional SPEED_CHANGE stays compiled off, `NOTIFY_SPEED_ENABLED` 0). The first compile found one error (4d included `"net.h"`; the tree's path is `<sys/board/net.h>`), fixed; the whole set then builds with no error and no warning in the new or changed files. The dead-man rule of section 4 was verified unnecessary on the a52q (`no-haven-watchdog` in `board.dts`, `haven_wdt = 0` in the generated platform table, `wdt_arm()` returns early); the loader still needs a flash because the kernel now uses the rebased mailbox layout (`magic5`), which the currently flashed loader does not have. Boot image for that flash: `~/a52-build/boot-m4-rebased.img` (the rebased loader with 4a). Not booted yet: B1, B2, B3 below need the flash first.
- 2026-12-03 (boots B1, B2): the merged loader (`boot-m4-rebased.img`) was flashed; the rebased tree booted to the home screen on four cores with both OSM clocks, no panic. **B1** (`usbnet_stage=4 usbnet_step=1`): enumerated in 298 ms, 24 setups, no stalls; macOS selected the data interface on its own (`SET_INTERFACE alt 0`, then `alt 1`), `en9` appeared on the Mac. Bug found: the glue read `hakios_net_set_ipv4_unit()`'s 0 (success) as a failure and kept the data path off: fixed (`== 0`). **B2** (`usbnet_step=2`), first attempt: the kernel PANICKED ("Unaligned kernel data abort", ESR 0x96000021) copying a received 90-byte frame out of the receive buffer: the loader's lowdma window was mapped as Device memory, because `hakios_normal_nc_lo/hi` (read by `wimg_to_pte` in patch 0002) were never set anywhere in this repository; my earlier stages only did aligned word stores into it. Fix: `hakios_drivers_init()` sets the range from `lowdma` and `lowdma_mb` (log line `lowdma: 0xe8000000 to 0xf0000000 is mapped Normal non-cacheable`). **B2 after the fix, twice:** no panic; the Mac showed `status: active` on `en9` (the NETWORK_CONNECTION notification works) and self-assigned a 169.254 and an IPv6 link-local address; the phone received 101 to 108 frames (about 46 to 49 KB) and sent 8 to 11 over 180 to 300 s with `dropped tx-full 0, rx-bad 0, tx-bad 0, bad events 0`; the release ended the transfer, halted and returned fastboot each time. NOT verified: a ping answer. An IPv6 link-local ping got no reply (expected: the phone's kernel gives en2 only an IPv4 address, so it has no IPv6 address to answer on), and the IPv4 test needs `sudo ifconfig en9 192.168.7.1 netmask 255.255.255.0 up` on the Mac during the hold, which was not done in time in three attempts. B3 (ping with 512-, 1024- and 1514-byte frames, three runs in a row) and stages 5 and 6 are not done.
