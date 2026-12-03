# 037 — USB stage 2: `oem usbcycle`, a hand-back test of UEFI's USB driver

Status: draft (2026-12-03). Stage 2 of spec 033 (research), reduced: the claim/ack word of the full takeover is left to
stage 3, because nothing can set it before the kernel has USB code and untested loader code is a risk.

## Objective
Find out whether UEFI's USB driver survives being stopped and started again by the loader: after `fastboot oem usbcycle`
the phone enumerates again on the Mac and answers `fastboot` commands. This is the precondition of the takeover design
(spec 033, B): the kernel hands the controller back to UEFI's driver at the end of a run.

## Bergamota reference and the iOS 26 difference
None: Bergamota has no firmware left running. This test exists because HakiOS keeps UEFI's driver and the loader's
fastboot channel for recovery.

## Current state
The loader (`src/usb.c`) is a polled client of the vendor `UsbDeviceDxe` protocol: `usb_start()` locates the protocol,
calls `start_ex()` with the descriptors and allocates two transfer buffers; the commands are taken in `fb_command()`
(`src/commands.c`). No code calls the protocol's `stop()` (`efi.h`: `efi_status (*stop)(void)`). The probe of spec 036
showed the controller in device mode, running, high speed, link state U0.

## Design
1. `src/usb.c`: new `usb_cycle()`: with the protocol located (`USB != NULL`), clear `usb_connected` and `usb_rx_queued`,
   call `USB->stop()` (log its status), wait about 500 ms with the firmware's stall service (`BS->stall`, microseconds; if
   the loader has its own delay helper use that), then call `usb_start()` again (it sets up the descriptors and the two
   transfer buffers). Returns what `usb_start()` returns; logs `usb: cycle: stop <status>, start <ok|failed>` through the
   loader's `print`.
2. `src/commands.c`: new command `oem usbcycle`, taken only when no kernel runs (`!busy`): `fb_reply("OKAY", "")`, then
   `usb_cycle()`. The reply is sent before the stop, so the host sees the command succeed and then the cable
   re-enumerate. While a kernel runs the command answers `FAIL` with `a kernel is running (oem stop ends it)`
   (add it to the existing busy list).
3. Nothing else changes: no kernel change, no new boot argument, the descriptors stay as they are.
The orchestrator builds the loader (`arch/arm64/boot/build.sh`), packs the boot image, and asks for the flash.

## Files touched
`arch/arm64/boot/src/usb.c`, `arch/arm64/boot/src/commands.c`. Build products: `loader.efi`, a boot image under `~/a52-build`.

## Acceptance
After flashing the new boot image (download mode, `heimdall flash --BOOT IMG`): `fastboot devices` shows `xnuloader`;
`fastboot oem usbcycle` answers `OKAY`; within about 10 s `fastboot devices` shows `xnuloader` again and `fastboot oem log`
works (its log ends with the `usb: cycle:` line). Repeat three times. If the phone does not come back, it needs a power
cycle (hold power and volume-down about 10 s): that result is the answer (hand-back by `stop`/`start_ex` does not work, so
design A of spec 033 or a different hand-back is needed).

## Risks and rollback
The USB link can be lost: a power cycle brings the loader back (it boots from the boot partition). A bad loader image: Samsung
download mode does not depend on the loader; the previous image `~/a52-build/boot-m1-devfused.img` and the stock `boot.img`
(`~/Downloads/A52 ROM/boot.img`) are the rollbacks (`heimdall flash --BOOT`).

## Boot args and feature flags
None (a command, not a boot argument).

## Steps needing explicit permission
Loader build (allowed) and the flash of the boot partition (the user's yes, download mode by the user).

## Data hygiene
None.

## Status log
- 2026-12-03: spec drafted.
- 2026-12-03 (implemented by a small-model implementor from the brief; the orchestrator read the diff: matches, one point checked: the command loop waits for the cable state-change event after `usb_connected` is cleared, as at the first start). Loader built (97280 bytes), boot image `boot-m2-usbcycle.img` flashed to the boot partition with heimdall (the user put the phone in download mode and said to flash).
- 2026-12-03 (acceptance met): `fastboot oem usbcycle` three times: each answered OKAY, the log shows `usb: cycle: stop 0, start ok`, and the phone answered `fastboot devices` and `oem log` about a second later. A fast poll shows a real re-enumeration: the device is gone 0.01 s after the command and back 0.86 s later, and the USB sessionID changes. So UEFI's USB driver survives `stop()` and `start_ex()`: the hand-back of the takeover design (spec 033, B) is possible. Open for stage 3: the buffers of each cycle (two 1 MB transfer buffers) are not freed, about 2 MB of firmware memory per cycle; harmless for a hand-back once per run.
