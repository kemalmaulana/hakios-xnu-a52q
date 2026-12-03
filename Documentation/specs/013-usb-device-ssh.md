# 013 — USB networking: DWC3 device, CDC-ECM, SSH and UDP log

Status: draft (2026-11-30). Milestone M4 in the a52q roadmap (parity weight 9). Decision D1 (staged firmware exit): the USB device stack moves into the kernel.

## Objective
From the Mac: `ssh root@192.168.7.2` works, and `nc -ul 5140` streams the kernel log. This replaces the fastboot-only path for everyday debugging.

## Bergamota reference and the iOS 26 difference
Bergamota patches 0072–0098 implement a DWC3 device-mode driver in the kernel, CDC-ECM networking into mbufs, dropbear SSH (key only), a UDP 5140 log (patch 0077), and `tools/bergamota-usbnet.sh` plus `bergamota-mac-nat.sh` for internet sharing. The iOS 26 network stack is `MiniIONetworkStack` in HakiOS, not the iOS 18 IONetworkStack.

## Current state (file and line references)
- `arch/arm64/boot/src/usb.c`: loader-side fastboot server only. There is no kernel USB device driver.
- `drivers/iokit/MiniIONetworkStack.cpp`: stand-in network stack.
- The SM7125 DWC3 controller address (around `0xa600000`) is not confirmed; take it from the Samsung device tree.

## Design
1. A DWC3 device-mode driver in the kernel: controller reset, event buffer, endpoint 0, descriptors.
2. QMP PHY and HS PHY setup taken from the device tree.
3. CDC-ECM function: bulk endpoints, frames into mbufs, handed to `MiniIONetworkStack`.
4. Run dropbear on the phone at `192.168.7.2`, key-only login.
5. UDP 5140 log: a small sender that streams the kernel log buffer.
6. Mac side: `tools/bergamota-usbnet.sh`-style script that configures the interface and NAT.

## Files touched
- `drivers/board/usb_dwc3.c` (new)
- `drivers/board/usb_phy.c` (new, QMP and HS PHY)
- `drivers/iokit/MiniIONetworkStack.cpp` (ECM frames)
- `darwin/userland` (dropbear and the UDP log program in the system image)
- `tools/usbnet-mac.sh` (new, Mac side)

## Acceptance (observed on the phone or the Mac; no tests)
- `ssh root@192.168.7.2` gives a shell.
- `nc -ul 5140` shows the live kernel log.
- The Mac reaches the internet through the phone (NAT on).

## Risks and rollback
- A wrong PHY setup can hang the USB port; the stock boot path stays as the fallback (fastboot over the loader).
- The loader's fastboot path shares the controller; ownership must be handed over cleanly (see the "hc_list_is_uefis" checks in `dsu_write.c`).

## Boot args and feature flags
`usbnet=1` (off by default until verified).

## Steps needing explicit permission
Build, boot, push.

## Data hygiene
SSH keys are generated on the Mac and never committed. Device tree values stay out of the repo.

## Status log
- 2026-11-30: spec drafted; no code yet.
- 2026-12-03: stages 0 to 3 (spec 036, 037, 038, 041) are done on the phone: the near-live log script, the read-only probe, the hand-back test, and the kernel taking the controller, enumerating as CDC-ECM (the Mac shows an interface with the advertised MAC) and handing it back, three times in a row. Next: stage 4, the data path (bulk endpoints, a link on a third network unit, the static address 192.168.7.2, ping).
