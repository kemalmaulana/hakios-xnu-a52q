# 038 — USB stage 3: the kernel takes the controller and enumerates as a CDC-ECM device

Status: draft (2026-12-03). Stage 3 of spec 033 (research), after stage 1 (spec 036, the probe) and stage 2 (spec 037, the
hand-back test, accepted). Split in four sub-stages so each one is one boot and the riskiest register work comes last.

## Objective
With `usbnet=1` the kernel takes the USB controller from the loader by agreement, presents its own descriptors (CDC-ECM, no data
yet), and hands the controller back at the end of the run so fastboot works again. Observed on the Mac: a new USB device and a
new network interface appear while the kernel runs, and `fastboot devices` shows the phone again after the run.

## Bergamota reference and the iOS 26 difference
Bergamota's `bergamota_usb.c` (patches 0072-0098) drives the DWC3 in device mode with no firmware left running; here UEFI's
driver and the loader's fastboot stay for recovery. Lessons taken (0084/0089/0098): no controller soft reset, and PHY, clocks,
GCTL and DEVSPD are left as the firmware set them. Differences: no SMMU write is needed (stream 0x540 passes physical
addresses, spec 012), and the HS PHY is at 0x88e3000, not Bergamota's 0x88e2000 (the EUD on this board).

## Current state
- The loader owns the controller through UEFI's `UsbDeviceDxe` protocol, polled from core 0 while the kernel runs
  (`usb_poll_command()` in `src/commands.c`, called every pass of `run_on_other_cpu()`); `abort_xfer(endpoint)` and `stop()`
  exist in the protocol; `usb_cycle()` (spec 037) stops and restarts it and was verified: the host re-enumerates in under a second.
- The kernel reads the loader's mailbox `struct kernel_live` (loader: `src/othercore.c`; kernel: `struct loader_live` in
  `arch/arm64/kernel/loader_return.c`). It ends with `crumb`; `stop` is the loader's to write. Both structures are laid out the same;
  `magic2` says "what follows is there".
- Spec 036's probe: the controller is in device mode, running, high speed, link state U0, on the bus clock, with its event buffer
  at an address in firmware memory, interrupts masked, and the registers of spec 033 section 2 readable. No kernel USB code exists.

## Design

### 3a — the handshake (no DWC3 access at all)
Add to both structures, after `crumb`, three 64-bit fields and a third magic: `magic3` ("XNULIVE3": what follows is there),
`usb_claim` (the kernel's to write: 1 = I want the controller, 0 = I give it back), `usb_ack` (the loader's to write: 1 = I
have let go of it, 0 = I own it). Loader (`src/othercore.c` struct, `src/othercore_start.c` or `src/commands.c` in
`usb_poll_command()`): if `running_live->magic3` is set and `usb_claim == 1` and `usb_ack == 0`: `USB->abort_xfer(USB_EP_OUT)`
and `USB->abort_xfer(USB_EP_IN)` (ignore errors), set a loader flag `usb_given`, set `usb_ack = 1` and from then
on `usb_poll_command()` returns at once without touching `USB`. When `usb_claim` returns to 0 while `usb_given` is set: call
`usb_cycle()` (spec 037), clear `usb_given`, set `usb_ack = 0`. At the end of a run (the kernel gone, `oem stop` unavailable
while given) the loader also runs `usb_cycle()` if `usb_given` is still set, so fastboot is back whatever the kernel did.
While given, the loader's `fb_command` is unreachable (nothing receives): `oem stop` is not possible; the run budget and the
kernel's own return end the run. The kernel (`loader_return.c` or a new file `drivers/board/usbnet.c`): with `usbnet=1`, once
the drivers are up and 20 s after start (the loader keeps its link for 24 s before it masks its interrupts): set
`usb_claim = 1`, wait up to 2 s for `usb_ack == 1` (log `usbnet: claim acknowledged after N ms` or `usbnet: the loader did
not acknowledge: nothing touched` and stop), log, wait 10 s, set `usb_claim = 0`, wait up to 3 s for `usb_ack == 0`, log.
Acceptance of 3a: a boot with `usbnet=1 usbnet_stage=1`: the log shows the claim and the ack; the Mac's `fastboot devices` shows
nothing for the 10 s and the phone again after the release; the run ends normally. This needs a **new boot image (flash)**.

### 3b — stop UEFI's use and take the event buffer
(`usbnet_stage=2`, kernel only.) After the ack: map the DWC3 core (4 pages, never unmapped); clear DCTL.RUN_STOP and wait for
DSTS.DEVCTRLHLT (bit 22) with a 100 ms bound; end the transfers of the endpoints UEFI configured (DEPCMD ENDTRANSFER on
physical endpoints 0 to 3 with the resource index from DEPCMD where needed) and write DALEPENA = 0; allocate the kernel's
event buffer (4 KB, physically contiguous, below 4 GB, cache-clean, e.g. from the 128 MB `lowdma` region) and write GEVNTADRLO/HI,
GEVNTSIZ (4 KB, bit 31 set: masked, polled) and clear GEVNTCOUNT. Log every register write before it is made
(`usbnet: step: DCTL <- ... (was ...)`). At the end restore nothing (the handback `usb_cycle()` re-initialises UEFI's driver).
Acceptance of 3b: the log lists the writes and the controller's DSTS reads halted; the Mac sees the device gone; the release
brings fastboot back (so UEFI's driver recovers from this state). If it does not, the kernel must restore the registers the
probe read (spec 036 result) before the release: the next design step.

### 3c — endpoint 0 and the ECM descriptors
(`usbnet_stage=3`, kernel only.) New file `drivers/board/usbnet_dwc3.c` or inside `usbnet.c`: the DWC3 device state machine as
Linux's `dwc3/gadget.c` and Bergamota's driver do it, kept to what enumeration needs: START_NEW_CONFIG, SET_EP_CONFIG and
SET_XFER_RESOURCE for physical endpoints 0 and 1; TRBs for ep0 (setup, data, status, 16 bytes each, in the kernel's event/TRB
page); DCFG keep DEVSPD, device address cleared; DEVTEN (disconnect, reset, connect done, link status change); DCTL.RUN_STOP = 1;
a polling kernel thread (2 ms sleep; no interrupt) draining the event buffer: device reset (set address 0, reconfigure ep0),
connect done (read the speed), setup packet. Setup requests answered: GET_DESCRIPTOR (device, configuration, string,
device qualifier, BOS), SET_ADDRESS (DCFG.DEVADDR), SET_CONFIGURATION (configure the bulk IN, bulk OUT and interrupt IN
endpoints; no traffic), SET_INTERFACE (data alt 1), CDC class requests acknowledged with a zero-length status (SET_ETHERNET_PACKET_FILTER),
anything else STALL. Descriptors: VID 0x18d1 (the loader's), PID 0xd00e (the loader's fastboot is 0xd00d), strings "HakiOS"
and a serial built from the board name; configuration with a CDC control interface (header, union, ethernet-networking
functional descriptors, one interrupt IN endpoint 0x83), a data interface with alt 0 (no endpoints) and alt 1 (bulk IN 0x81,
bulk OUT 0x01), `iMACAddress` a locally administered address derived from the board name (no identity or serial of the phone).
Acceptance of 3c: on the Mac, `system_profiler SPUSBDataType` lists the device (name "HakiOS") and `ifconfig -a` shows a new
`enN` interface with a MAC address (the interface is down and unconfigured: no data path yet); the kernel's log shows the setup
requests and `SET_CONFIGURATION`.

### 3d — hand-back
After 3c the kernel removes its function: DCTL.RUN_STOP = 0, DALEPENA = 0, then `usb_claim = 0`; the loader's `usb_cycle()` brings
UEFI's driver back. Acceptance: after the run `fastboot devices` shows `xnuloader` and `oem log` works; the log shows
the claim, the enumeration and the release in order. Repeat three times.

## Files touched
Loader: `arch/arm64/boot/src/othercore.c` (struct), `arch/arm64/boot/src/commands.c` (`usb_poll_command()`, `usb_given`),
`arch/arm64/boot/src/othercore_start.c` (the end-of-run `usb_cycle()`). Kernel: `arch/arm64/kernel/loader_return.c` (struct),
new `drivers/board/usbnet.c` (claim, stage control, then the DWC3 driver, in `usbnet_dwc3.c` if large), `drivers/board/drivers.c`
(one call), `kernel/patches/0001-build.patch` (file list, by `kernel/export.sh`), `Documentation/boot-args.md` (generated).
Board data: the `usb { dwc3, wrapper, hs-phy }` section of spec 036 is enough.

## Acceptance
Each sub-stage's own line above. Overall: with `usbnet=1` the Mac shows the HakiOS Ethernet device while the kernel runs, and
fastboot is back after the run, three times in a row, and a boot without `usbnet=1` behaves exactly as before.

## Risks and rollback
- Losing the loader's USB link (the loader or UEFI cannot recover it): a power cycle brings the phone back to the loader
  (hold power and volume-down about 10 s); stage 2 showed the restart of UEFI's driver works from a clean state, 3b tests it
  from the kernel's state.
- A kernel hang while the controller is claimed: the loader's watch still runs on core 0 and `usb_cycle()` runs when it
  notices the run ended; `logdump` has the log.
- A wrong DWC3 write could hang the bus: every write is logged first, in the order of this spec, and the registers written are
  limited to DCTL, DALEPENA, DEVTEN, DCFG, GEVNT*, DEPCMD*; no PHY, wrapper, clock or SMMU write.
- Rollback: boot without `usbnet=1`; the previous boot image (`boot-m2-usbcycle.img`) and `boot-m1-devfused.img`, the stock `boot.img`.

## Boot args and feature flags
`usbnet=1` (default off) and `usbnet_stage=N` (1 handshake, 2 take the event buffer, 3 enumerate; default 1 when usbnet=1);
generated into `Documentation/boot-args.md`.

## Steps needing explicit permission
Build and boot (allowed). Flash of a new boot image for 3a (the user's yes, download mode by the user). DWC3 register writes
(3b onward): the user's yes for the first boot of each of 3b and 3c.

## Data hygiene
The MAC address and serial are derived from the board name, not from the phone's identity.

## Status log
- 2026-12-03: spec drafted.
- 2026-12-03 (3a implemented by two small-model implementors from briefs, loader side and kernel side; the orchestrator read both diffs). Review notes: the loader's fall-through when magic3 is set but nothing is claimed is the right behaviour (the brief said the opposite by mistake: commands must keep working); the cache-flush range arithmetic is in bytes; a claim withdrawn just before the acknowledgement is taken back on the next pass. `usbnet.c` added to the file list through the tree (`0001-build.patch`); boot args documented. New loader flashed (`boot-m3-usbhandshake.img`; the first flash attempt did not happen: the phone had left download mode).
- 2026-12-03 (3a acceptance met): `usbnet=1 cpus=4`: `usbnet: claim acknowledged after 1 ms; holding ... 10 s`, loader `usb: let go of the controller for the kernel`, kernel `release acknowledged after 642 ms`, loader `usb: cycle: stop 0, start ok` and `usb: taken back`, `usbnet: done`. Correction to the spec's expectation: during the 10 s hold the Mac still lists the phone (UEFI's driver stays enumerated; the loader only stops polling); the only gap on the Mac is the 0.9 s re-enumeration of the take-back (31.5 s to 32.4 s after the boot start). The device only disappears from the host when the kernel halts the controller (3b).
- 2026-12-03 (open for 3b and later): while the kernel holds the controller for a whole run, the loader's dead-man switch (watchdog fed only while the host spoke within 180 s, `HOST_SILENCE_SECONDS`) would reset the phone: 3b onward needs a rule (for example, a claim counts as host contact while the kernel's heartbeat goes up).
- 2026-12-03 (3b, first boot): the implementor's code (halt, DALEPENA, DEVTEN, event buffer) was reviewed and built. Boot 1: the event buffer allocation below 4 GB failed (no contiguous RAM there), nothing written; fix: use the last 16 KB page of the loader's lowdma window, mapped uncached (`ml_io_map_unmappable`), as the kernel already treats that window (0002 patch, `hakios_normal_nc_lo`).
- 2026-12-03 (3b, second boot, `usbnet=1 usbnet_stage=2`): event buffer at physical 0xefffc000; starting values DCTL 0x90f00000, DSTS 0x2b570 (running, U0, high speed), DALEPENA 0xf, DEVTEN 0x277, GEVNTSIZ 0x80001000, GEVNTCOUNT 0x4 (four events pending); write `DCTL <- 0x10f00000` (RUN_STOP cleared). Result: the phone left the Mac's USB bus at that moment (21.4 s) and came back 11 s later after the take-back (`usb_cycle()`, release acknowledged after 632 ms): so clearing RUN_STOP disconnects, and UEFI's driver recovers from it. But DSTS.DEVCTRLHLT (bit 22) did not set within 100 ms, so the stage stopped before any further write (DALEPENA, DEVTEN, event buffer). Not hung, not reset.
- 2026-12-03 (3b, open): why the core does not report halted. Candidates: (a) the databook and Linux end the active transfers (ENDTRANSFER with the resource index of each) before clearing RUN_STOP, and wait up to 500 ms or more for DEVCTRLHLT; the kernel does not know the resource indexes of the firmware's transfers; (b) four events were pending in the firmware's event buffer (GEVNTCOUNT 4): the core may wait for them to be acknowledged; (c) 100 ms is shorter than Linux's wait. Next experiment (kernel only): wait up to 1 s and log DSTS at the end, acknowledge the pending events first (write GEVNTCOUNT back) before clearing RUN_STOP, and if still not halted try ENDTRANSFER with force-removal on physical endpoints 0 to 3 with resource index 0 and then 1, each logged first.
- 2026-12-03 (3b, third boot, ACCEPTED): the second-iteration code (implemented by a small-model implementor from a brief; diff verified on disk): acknowledge the pending events (GEVNTCOUNT written back) before clearing RUN_STOP, wait up to 1 s for the halt, ENDTRANSFER fallback. Result with `usbnet=1 usbnet_stage=2 cpus=4`: claim acknowledged after 2 ms; event buffer at physical 0xefffc000 (last page of the lowdma window); start DCTL 0x90f00000, DSTS 0x38410, DALEPENA 0xf, DEVTEN 0x277, GEVNTSIZ 0x80001000, GEVNTCOUNT 0x4; `GEVNTCOUNT <- 0x4`, `events pending now: 0`; `DCTL <- 0x10f00000`: `controller halted after 0 ms (DSTS 0xd3a62c)` (the ENDTRANSFER fallback was not needed: the unread events had been what held the halt back); DALEPENA 0, DEVTEN 0, GEVNTSIZ 0x80000000, GEVNTADRLO 0xefffc000 (was 0xa4073000), GEVNTADRHI 0, GEVNTSIZ 0x80001000, GEVNTCOUNT 0; read-back: DCTL 0x10f00000, DALEPENA 0, DEVTEN 0, GEVNTADRLO 0xefffc000, GEVNTSIZ 0x80001000, GEVNTCOUNT 0. Held 10 s; release acknowledged after 622 ms (`usb_cycle()`); fastboot returned; no reset, no hang. The Mac: the phone left the bus at 21.4 s and was back at 32.3 s. So UEFI's driver recovers after the kernel has halted the controller and replaced its event buffer, which answers the question of 3b. Next: 3c (endpoint 0, descriptors, enumeration).
- 2026-12-03 (3c and 3d ACCEPTED): see spec 041's status log. `usbnet=1 usbnet_stage=3 usbnet_step=2 cpus=4` enumerated the phone as a CDC-ECM device (macOS created en9 with the advertised MAC; configured after 303 ms; 25 setup requests, no stalls) and handed the controller back so fastboot returned, three boots in a row. Not done: the data path (stage 4: bulk endpoints, the network link on a third unit, 192.168.7.2), and the loader's dead-man switch for a kernel that holds the controller for a whole run (the hold here is 55 s).
