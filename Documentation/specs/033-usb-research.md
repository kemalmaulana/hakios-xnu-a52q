# 033 — Native USB (M4) research: who owns the controller, what a kernel driver needs, staged plan

Status: research only (2026-12-02). Nothing was built, booted or written to the phone. This file is the only write.
Companion to `013-usb-device-ssh.md` (the M4 spec) and `031-roadmap.md` (M4 is next).

Labels: **[repo]** verified in this repository (file given); **[public]** verified in a public source (named);
**[local]** verified in a file kept outside the repo (the stock device tree decompiled, the Mu-Silicium tree under
`~/a52-build/`), quoted only as addresses and node names; **[inferred]** a conclusion from verified facts;
**[unknown]** not settled. Bergamota = `ry-diffusion/bergamota`, read with `gh api` (patches in `xnu/patches-11215/`).

## Summary
- Today **UEFI owns the USB controller for the whole run**. The loader has no DWC3 code: it is a polled client of the
  vendor `UsbDeviceDxe`/`UsbfnDwc3Dxe` protocol, on core 0, and UEFI never exits. The kernel has no USB code at all.
- There is **one** DWC3 (one bus address). Two drivers cannot drive it at once. A kernel USB function therefore means
  either (A) the loader carries the kernel's frames on extra endpoints of its own configuration, or (B) the kernel takes
  the controller over by agreement with the loader and hands it back at the end of the run.
- Recommended: **B**, the Bergamota shape (native DWC3 in device mode, CDC-ECM, static 192.168.7.2, UDP 5140, dropbear),
  with a small loader change for the hand-over, gated by `usbnet=1`. The SMMU needs **no write** here (unlike
  Bergamota's Poco F1): stream 0x540 already reaches memory untranslated.
- A **near-live log exists today** without code: `oem log` composes the running kernel's log, so a Mac-side loop of
  `fastboot oem log` + `fastboot get_staged` gives a log every few seconds. M4's real value is SSH and a true stream.
- First experiment: a read-only kernel probe of the GCC power/clock state, the DWC3, its Qualcomm wrapper and the HS PHY
  as UEFI leaves them (stage 1). It writes nothing to hardware.

## 1. Who owns the controller at each stage

| Stage | Owner | How | Label |
| --- | --- | --- | --- |
| UEFI (Mu-Silicium a52q, vendor DXE drivers from the stock XBL) | `UsbfnDwc3Dxe` (controller, PHY), `UsbDeviceDxe` (the protocol), `UsbConfigDxe`, `UsbPwrCtrlDxe` | listed in `arch/arm64/boot/dts/a52q/uefi/files/Include/DXE.inc` and `APRIORI.inc`; the boot image is built with the Mu-Silicium UEFI pack (the repository's build reference, `a52q-working.sh`) | [repo] |
| Loader (`loader.efi`, core 0) | client of that protocol | `src/usb.c`: `locate_protocol` of the HakiOS GUID, else Qualcomm's `QCOM_USB_DEVICE_GUID` after signalling `QCOM_USB_INIT_EVENT_GUID`; `start_ex` with its own descriptors; `send`/`handle_event` polled | [repo] |
| Kernel (core 7 + others) | nobody | no USB, DWC3 or PHY file under `drivers/board` (`ls`: only `net.c` and the virtio links) | [repo] |

- Which of the two GUIDs answers on the a52q is not in the logs read (the run log starts at `== XNULOADER run ==`).
  The HakiOS GUID is U-Boot's (`efi.h:220`), so on Mu-Silicium it is most likely Qualcomm's. [inferred]
- UEFI never exits: the loader has no `exit_boot_services` call (`efi.h:67` declares it, nothing calls it), and
  `src/block_page.h` says so for UFS ("UEFI never exits here"). The Mu patch to `UsbConfigDxe` (do not de-init USB at
  ExitBootServices, `Binaries/a52q/README.md`) is therefore not exercised. [repo] / [local]
- While the kernel runs, core 0 sits in `run_on_other_cpu` (`src/othercore_start.c:63-200`) and calls
  `usb_poll_command()` every pass. After `NOTE_SECONDS` (24 s) it masks its interrupts (DAIF, `ICC_IGRPEN1_EL1 = 0`)
  and keeps polling, so the UEFI DWC3 driver works polled. Before 24 s UEFI timer callbacks on core 0 may still run
  and may touch the controller. [repo] / [inferred for the callbacks]
- While a kernel runs, `fb_command` refuses downloads and runs but answers `oem stop`, `oem log`, `getvar`, `upload`
  (`src/commands.c:5-20,250,343`). [repo]
- The loader's event pump has one consumer: `usb_poll_command` drops notifications for any endpoint but `USB_EP_OUT`
  (`src/commands.c:385`) and `usb_wait` drops non-matching ones (`src/usb.c:118-128`). [repo]

**Can kernel and loader share it?** No, not concurrently. One DWC3 (mainline `sc7180.dtsi` has only `usb_1`;
the stock DT has only `usb0: ssusb@a600000`) [public] / [local]. Every `handle_event` by the loader reads and
acknowledges the event buffer (`GEVNTCOUNT`) and issues endpoint commands; a kernel doing the same races it. [inferred]
If the kernel owns USB, the loader's fastboot is gone for that run: no `oem log`, no `oem stop`. The loader still
watches the heartbeat, writes the log to `logdump`, and feeds the watchdog, none of which needs USB. [repo]

**Designs that keep a recovery channel**
- **A. Loader-proxied function (UEFI stays the owner).** The loader's `start_ex` descriptor set gains a second
  function (CDC-ECM: interfaces 1-2, interrupt IN + bulk IN/OUT; or one vendor bulk pair). The kernel and core 0 swap
  frames through a shared page, the same pattern as the UFS block service (`ufs_shared_pa=`, `src/block_page.h`,
  `drivers/board/ufs.c`). `include/board/net.h` already names "frames carried over the boot loader's USB channel" as
  a future link. Pros: fastboot stays for the whole run; no kernel hardware writes. Cons: [unknown] whether
  `UsbDeviceDxe` passes class requests (`SET_ETHERNET_PACKET_FILTER`) to its client or stalls them, and whether it
  supports an interrupt endpoint (macOS needs `NETWORK_CONNECTION` on it, as Bergamota 0081 sends); the loader's event
  dispatch must be rewritten (above); throughput is bounded by the core-0 loop; it never helps the exit gate.
  A vendor bulk pair avoids the class questions but needs a Mac-side bridge (libusb to `utun`), which is its own work.
- **B. Kernel takes the controller by agreement, hands it back (recommended).** With `usbnet=1`:
  1. the kernel sets a claim word in a shared page (a new field after `crumb` in `struct kernel_live`,
     `src/othercore.c:251`, with a new magic);
  2. core 0, past `NOTE_SECONDS`, aborts its queued OUT transfer (`abort_xfer`), stops calling the protocol and writes
     an acknowledgement;
  3. the kernel halts the core (`DCTL.RUN_STOP = 0`, waits `DSTS.DEVCTRLHLT`), saves UEFI's `GEVNTADR/SIZ`, `DCFG`,
     `DEVTEN`, `DALEPENA`, installs its own event buffer, keeps PHY, clocks, `GCTL` and `DEVSPD` as they are (no
     `CSFTRST`: Bergamota 0084/0089/0098), and runs. The Mac sees a disconnect and a new device;
  4. at the run's end (`loader_return.c` quiesce list, `arch/arm64/kernel/loader_return.c:47-67`) the kernel halts the
     core, restores the saved registers and clears the claim; core 0 calls `stop()` then `start_ex()` again and fastboot
     re-enumerates. Whether `UsbfnDwc3Dxe` survives `stop`+`start_ex` is [unknown]: stage 2 tests exactly that.
  5. While the kernel owns USB, the run is controlled over the network: `ssh ... stop` (a tiny tool that sets the same
     flag `oem stop` sets) and the UDP log. Optionally later a vendor interface beside ECM answering `getvar`/`oem stop`
     /`oem log` in fastboot form, so the host scripts keep working.
  If the kernel hangs while it owns USB, the phone needs a power cycle (hold power + volume down); the log is in
  `logdump` and reads back after the reboot (spec 001). That is the cost of a failed experiment, not a brick.

## 2. What exists, and what a kernel DWC3 device driver needs

**In the repo** [repo]: the loader's descriptors (`src/usb.c:24-52`: vendor class ff/42/03 fastboot interface,
bulk 0x81/0x01, 512 B at HS and 1024 B at SS, BOS, USB 2.10 and 3.0 device descriptors; VID 0x18d1), 1 MB transfer
buffers from the protocol, polling only. No register-level code, no TRBs, no interrupts. The network side (below)
is ready for a new link.

**Hardware facts**
| Item | Value | Label |
| --- | --- | --- |
| DWC3 core | `0xa600000`, size `0xcd00` (stock) / `0xe000` (mainline) | [local] [public] |
| Qualcomm wrapper (QSCRATCH) | `0xa6f8800`, size 0x400 (mainline `usb_1`); inside UEFI's `USB30_PRIM` map `0xa600000 + 0x11b000` | [public] [repo] (`MemoryMapLib.c`) |
| HS PHY (QUSB2 v2) | `0x88e3000`, size 0x400. Bergamota's `0x88e2000` is the EUD's second range on this board (stock `eud@88e0000`): do not copy | [local] [public] |
| SS PHY (QMP USB3/DP combo) | `0x88e8000`, size 0x3000 | [local] [public] |
| Speed | stock `dwc3` node: `maximum-speed = "high-speed"`, `dr_mode = "otg"`; mainline says super-speed | [local] [public] |
| Core interrupt | GIC SPI 133 = INTID 165 (stock `0x85`, mainline `GIC_SPI 133`) | [local] [public] |
| Wrapper interrupts | `pwr_event` SPI 130; `hs_phy` SPI 131 (mainline); `dp/dm_hs_phy`, `ss_phy` through the PDC | [public] |
| SMMU | stream 0x540 (`iommus = <&apps_smmu 0x540 0>`). Measured: group 2, id 0x540, TRANS into a bank with stage 1 off: passes physical addresses (spec 012, X1) | [public] [repo] |
| Power domain | GCC `USB30_PRIM_GDSC`, GDSCR `0x100000 + 0xf004` (bit 31 = on) | [public] (`gcc-sc7180.c`) |
| Clocks (CBCR, GCC + offset) | master `0xf010`, sleep `0xf014`, mock_utmi `0xf018`, cfg-noc axi `0x502c`, aggre axi `0x8201c`, ahb2phy `0x6a004`; PHY aux/com_aux/pipe `0xf050/0xf054/0xf058`. Same offsets Bergamota reads on SM7150 | [public] |
| Supplies | stock wrapper: `USB3_GDSC`, `dpdm`; HS PHY: `vdd`, `vdda18`, `vdda33`; SS PHY: `vdd`, `core` (rails behind the phandles not resolved here) | [local] |
| Bus votes | stock `qcom,msm-bus` usb0 vectors; mainline interconnects usb-ddr and apps-usb | [local] [public] |

**DMA and caches.** No SMMU write is needed while the existing group stays as UEFI left it [inferred from the dump].
Bergamota needed one on the Poco F1 (0094: identity bank for stream 0x740) but not on its SM7150 board. Treat DMA as
not coherent: UEFI's bank uses the non-CCA SCTLR value (spec 027) and the stock DT sets
`qcom,gsi-disable-io-coherency`; Bergamota cleans and invalidates by hand (0073). Buffers: kernel memory handed out by
UEFI is HLOS-owned (spec 027) [inferred]; the 128 MB `lowdma=` region (below 4 GB, `src/window.c:124-140`) is a safe
place for the event buffer, TRBs and frame buffers if a 32-bit or 36-bit bus limit shows up [inferred].

**Kernel mapping rules.** Pages are 16 KB and I/O mappings are permanent (spec 030). The 16 KB page holding the
QUSB2 PHY (`0x88e0000-0x88e3fff`) also holds the EUD: read only the PHY offsets. `0xa600000` needs four pages (`0xd000`
rounded), QSCRATCH one more at `0xa6f8000`.

**PHY, clocks, regulators, VBUS.** Fastboot works during the run, so the GDSC, clocks, PHY and VBUS session are on
while UEFI's driver runs [inferred]. Plan: touch none of them. Bergamota on SM7150 did a controller soft reset and
then needed a VBUS override in QSCRATCH (0074: `HS_PHY_CTRL` +0x10 bits 20/28, `SS_PHY_CTRL` +0x30 bit 24); without a
soft reset UEFI's session is kept [inferred]. Whether UEFI started the QMP PHY (it offers SS descriptors) is
[unknown]: read `GCTL.RAMCLKSEL`, `GUSB3PIPECTL`, `GUCTL1` bit 26 in stage 1 (Bergamota 0084/0087/0094: if the USB3 side
is clocked from a PIPE clock nobody runs, endpoint commands time out). Cable and role: the PM6150 type-C/charger is
UEFI's (`UsbPwrCtrlDxe`); the kernel does not need it while the cable stays in. Replug after a takeover needs
disconnect/reset/link-state events handled (Bergamota 1034). Mac sleep: [unknown].

**Driver work (on top of what UEFI leaves)**, about 1000 lines in Bergamota's `bergamota_usb.c`:
- map and read-check (GSNPSID `0xc120`, GCTL `0xc110`, PRTCAPDIR = device);
- event buffer (`GEVNTADRLO/HI 0xc400/4`, `GEVNTSIZ 0xc408` with bit 31 set: masked, polled; `GEVNTCOUNT 0xc40c`);
- `DCFG 0xc700` (keep DEVSPD, clear address), `DCTL 0xc704`, `DEVTEN 0xc708`, `DSTS 0xc70c`, `DALEPENA 0xc720`;
- endpoint commands (`DEPCMDPAR* / DEPCMD 0xc800 + 0x10*n`: START_CONFIG, SET_EP_CONFIG, SET_XFER_RESOURCE,
  START/END_TRANSFER, SET/CLEAR_STALL);
- TRBs (16 bytes each), ep0 control state machine (setup, data, status; GET_DESCRIPTOR, SET_ADDRESS,
  SET_CONFIGURATION, SET_INTERFACE for ECM's data alt 1, class requests acked);
- bulk IN/OUT for frames, interrupt IN for `NETWORK_CONNECTION`/`SPEED_CHANGE`;
- a polling kernel thread (Bergamota: no interrupt, sleeps on a deadline). Interrupts (INTID 165) only later: no
  driver here uses GIC SPIs yet, and the kernel reprograms the distributor's shared half [repo, spec in othercore].

## 3. The network side

- **Interface.** `drivers/board/net.c` makes `enN` with the BSD interface KPI (Ethernet family, `ether_demux`, BPF,
  one thread that calls the link's `poll`), and `include/board/net.h` defines `struct hakios_net_link`
  (`transmit`, `poll`, `hakios_net_input_unit`, `hakios_net_link_state_unit`). A USB link is a new link driver on a new
  unit: `HAKIOS_NET_UNITS` is 2 today (en0 radio/virtio, en1 modem), so it becomes 3 (en2). (The comments in both say
  `bsd/dev/board/net.c`; the file is `drivers/board/net.c`.) [repo]
- **IOKit.** `MiniIONetworkStack.cpp` only answers configd's interface namer; it makes no interfaces. configd gives a
  service only to interfaces with an IOKit object (`BoardWLAN.cpp` for the radio; `net_test.m` header). [repo]
- **Address.** Static, like Bergamota 0075: the kernel sets `192.168.7.2/24` itself with `SIOCAIFADDR` on a kernel
  socket once the link is up; the Mac is `192.168.7.1`. No DHCP server on either side. configd may later see the
  address but does not need to. [public] / [inferred that configd leaves it alone: check in stage 4]
- **UDP log.** The kernel log is `loader_log_putc`/`loader_log_line` into the head + 1 MB ring of
  `arch/arm64/kernel/loader_return.c` (`LOADER_LOG_RING`), which core 0 reads for `oem log`. A sender thread copies new
  bytes every 100 ms to `192.168.7.1:5140` through `sock_sendto`, starting with the last 64 KB; it must never print
  (it would feed itself), as Bergamota 0077 says. [repo] / [public]
- **SSH.** `darwin/userland/ssh.sh` builds dropbear (keys only, no password auth) and mksh; `root26-darwin.sh` puts
  them in `/hakios/bin` with the Mac's `authorized_keys` and host key in `/hakios/etc/ssh` (mode 700/600) unless
  `SHARE=1`; `rc.jobs.ssh` starts `dropbear -F -E -s -p 22` but is tied to Wi-Fi (`net_test wifi`). [repo]
  No dropbear binary was found in the local image trees, so it is likely not in the installed image [inferred].
  `oem dsu patch` cannot add files (same-size only, spec 001), so getting it on the phone means the md1 payload
  ramdisk (no flash, the path to try first) or a new image install (its own yes). A USB job: start dropbear without
  `net_test wifi`, then `net_test waitaddr en2`. Root is iOS's own user (the dropbear patch maps the shell); keys are
  generated on the Mac and never committed.
- **Mac side.** macOS has a class driver for CDC-ECM; Bergamota's `tools/bergamota-usbnet.sh` finds the interface by
  the host-side MAC, sets `192.168.7.1/24`, and listens on UDP 5140 [public]. RNDIS has no macOS driver; NCM is an
  option later for speed [inferred]. NAT: `sysctl -w net.inet.ip.forwarding=1` and a `pf` rule
  `nat on <uplink> from 192.168.7.0/24 -> (<uplink>)`; the phone gets a default route via 192.168.7.1 and a resolver.

**Bergamota patches 0072-0098, what each does** [public]
| Patch | USB/network content |
| --- | --- |
| 0072 usb-probe | read-only probe: GDSC + CBCRs first, then DWC3 and QUSB2 registers only if powered and clocked |
| 0073 usb-device-ep0 | device mode: event buffer (masked, polled thread), ep0 state machine, descriptors, non-coherent DMA |
| 0074 usb-vbus-override | QSCRATCH VBUS/session override (needed after its soft reset) |
| 0075 usb-ecm | CDC-ECM descriptors, bulk + interrupt endpoints, class requests, `ue0` interface, static 192.168.7.2 |
| 0076 usb-rx-mbuf | received frame into one mbuf with a cluster (fixes a "len -14" panic) |
| 0077 usb-live-log | console ring to UDP 192.168.7.1:5140 every 100 ms |
| 0080 net-trace | route add/delete trace (bring-up debugging) |
| 0081 usb-link-state | link on/off kernel events, `NETWORK_CONNECTION` on SET_INTERFACE alt 1 |
| 0084 usb-keep-gctl | restore GCTL after soft reset (RAMCLKSEL went to PIPE clock) |
| 0085 touch-bitbang-usb-diag | touch work with USB diagnostics |
| 0087 usb-utmi-pipe-clock | SDM845: run the PIPE side from UTMI (QSCRATCH GENERAL_CFG) |
| 0089 usb-no-soft-reset | take over the running controller without CSFTRST (boot-arg to force) |
| 0094 usb-guctl1-smmu | SDM845: GUCTL1 bit 26 (2.0 clock for 3.0 logic) and an SMMU identity bank for its USB stream |
| 0098 usb-keep-devspd | keep DEVSPD when not soft-resetting; clear only the address |
| 0078/79/82/82b/83/86/88/90-93/95-97 | not USB (SMP, display, keys/touch, UFS trace, battery, cpufreq, surfaces) |
Later and relevant: 0107 bus reset (END_TRANSFER on reset), 0108 speed diag, 0158 BPF attach, 1034 hot-plug/resume,
1037 extra vendor interface + IAD beside ECM (their host tool over WebUSB).

## 4. Staged plan

Each stage is accepted only by what is seen in the log or on the Mac. "HW write" means a write to PHY, clocks,
regulators or DWC3 registers by our code; those need the user's yes for that boot. Every boot needs a yes anyway.

| # | Stage | HW write | Acceptance |
| --- | --- | --- | --- |
| 0 | Mac script: loop `fastboot oem log` + `fastboot get_staged` every 2-3 s, print only new lines | no | new kernel lines appear while the kernel runs; fastboot stays responsive |
| 1 | Kernel probe `usbprobe=1`: read GDSC/CBCRs; only if all on, read DWC3 (GSNPSID, GCTL, GSTS, GUSB2PHYCFG, GUSB3PIPECTL, GUCTL1, DCFG, DCTL, DEVTEN, DSTS, DALEPENA, GEVNT*, GHWPARAMS0-7), QSCRATCH +0x08/+0x10/+0x30, QUSB2 status offsets; also once after 24 s | no | lines in `oem log`; `fastboot getvar product` still answers after the probe |
| 2 | Loader: the claim/ack word, plus `oem usbcycle` (loader only: `stop()` then `start_ex()`) to test hand-back | yes, through UEFI's driver; needs a loader flash | after `oem usbcycle`, `fastboot devices` shows the phone again within 10 s; three times in a row |
| 3 | Kernel `usbnet=1`: claim, halt, own event buffer, ep0, ECM descriptors, no data | yes (DWC3) | Mac: `ioreg -p IOUSB -l` / `system_profiler SPUSBDataType` shows the new device; `ifconfig` shows an `enN` with the phone's host-side MAC |
| 4 | Bulk endpoints, link driver on en2, static 192.168.7.2, `NETWORK_CONNECTION` | yes | `ping 192.168.7.2` answers; kernel log shows "en2 attached ... link up" |
| 5 | UDP log sender | no new | `nc -ul 5140` (or the script) streams the log live |
| 6 | dropbear on USB: md1 ramdisk with dropbear, mksh, keys; job without `net_test wifi` | no | `ssh root@192.168.7.2` gives a shell; `scp -O` works |
| 7 | Hand-back at run end, hot-plug, `stop` over SSH, Mac NAT script (`tools/usbnet-mac.sh`) | yes | after `stop`, fastboot re-enumerates; replug restores ping in 10 s; `ping 1.1.1.1` from the phone with NAT on |

**Risks and mitigations**
- Losing the loader's link (fastboot dead, needs a power cycle): any stage from 2 on. Mitigations: boot-arg gate, off by
  default; the kernel claims only after core 0 acknowledges and after `NOTE_SECONDS`; no soft reset, no PHY, clock,
  regulator or SMMU writes; the log goes to `logdump` and reads back after the reboot; a run budget so the kernel
  returns by itself; the stock boot image and the last good loader image stay as rollbacks (Samsung download mode does
  not depend on the loader).
- A hang on a register read of a gated block resets the phone: stage 1 reads GCC first and stops if anything is off.
- Reading the EUD by mistake (shares the 16 KB page with the PHY): read listed offsets only.
- Endpoint commands timing out (USB3 side unclocked): stage 1 data decides whether a `GUCTL1`/`GCTL` fix is needed
  before stage 3; that would be a further HW write with its own yes.
- A loader change needs a heimdall flash of the boot partition, which the repository rules put under its own explicit yes. The
  resident loader does not chain-load a payload's `loader.efi` (no `load_image`/`start_image` in `src/`) [repo].
- Throughput: polled thread, 2 ms idle. Bergamota reports SSH and a live log usable this way.

## 5. Effort (working days, one person, from Bergamota's code as reference)

| Stage | Days | Note |
| --- | --- | --- |
| 0 host log loop | 0.5 | no phone change |
| 1 read-only probe | 0.5-1 | one boot |
| 2 loader claim + hand-back test | 1-1.5 | one flash, the decisive unknown |
| 3 enumeration (ep0, ECM descriptors) | 2-3 | most of the debugging |
| 4 data path + en2 + static address | 1.5-2 | |
| 5 UDP log | 0.5-1 | |
| 6 dropbear over USB | 1-2 | building it, md1 ramdisk, job |
| 7 hand-back, hot-plug, NAT script | 1.5-2 | |
| Total | about 9-13 | design A instead of B: about 4-6 days to a first ping if `UsbDeviceDxe` cooperates, unknown if not |

**Recommended first experiment:** stage 1 (with stage 0 in the same session, which costs nothing). It writes nothing to
hardware, answers the open questions below in one boot, and leaves fastboot alone. Only the build and boot need a yes.

## Open questions (each answered by the stage named)
- Is the a52q link HS only (port wiring)? Is the QMP PHY running under UEFI? (stage 1: DSTS speed, GCTL, GUSB3PIPECTL)
- Which GUID does the loader get, and does `UsbfnDwc3Dxe` survive `stop`+`start_ex`? (stage 2)
- Does any UEFI timer callback touch the controller after the loader stops polling? (stage 2-3: watch GEVNTCOUNT)
- DMA address width of the USB master behind the bank (36-bit or 32-bit)? (stage 3: event buffer above and below 4 GB)
- Does configd reconfigure en2 behind the kernel's static address? (stage 4)
- Mac sleep and replug behaviour. (stage 7)

## Data hygiene
Register addresses and node names only; no init sequences, no tuning values, no firmware bytes. No keys, serials or
identity values. SSH keys stay on the Mac.

## Status log
- 2026-12-02: research written (repo, stock DT and Mu tree read-only, Bergamota and mainline Linux read through
  `gh api`). No build, boot or hardware access. Next: stage 0 and stage 1, after the user's yes for the build and boot.
