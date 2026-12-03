# 018 — Tooling and parity extras: charging screen, Mac control script, jailbreak userland

Status: draft (2026-11-30). Milestone M8 in the a52q roadmap (parity weight 4). Last in the order, because each piece depends on earlier milestones.

## Objective
The phone shows a charging screen when off, and the Mac has one script that runs the boot queue, shows the live log, and flashes. Jailbreak userland is optional.

## Bergamota reference and the iOS 26 difference
Bergamota has an off-mode charging screen in Enxerto (`charge_mode.c`, `charger_start.c` on HakiOS already exists), a macOS control app (boot queue, live log, flash), and Procursus, Sileo and TrollStore under `/var/jb`. The control app is a SwiftUI app in Bergamota; HakiOS needs only a script at this stage.

## Current state (file and line references)
- `arch/arm64/boot/src/charger_start.c`: exists; off-mode charging screen, not verified on the phone.
- `tools/`: the usbnet script (spec 013) and the boot scripts `a52q-usb-boot.sh` and `a52q-dsu-boot.sh`.

## Design
1. Verify the existing charging screen on the phone (after the battery milestone, spec 017).
2. A Mac script `tools/hakios-ctl.sh`: subcommands for boot (DSU or USB), log (fetch with get_staged), stop, and status. It wraps the existing scripts; no new protocol.
3. Jailbreak userland: deferred. Procursus is a separate, large userland change; it needs its own spec when we reach it.

## Files touched
- `tools/hakios-ctl.sh` (new)
- `arch/arm64/boot/src/charger_start.c` (only if verification finds a fault)

## Acceptance (observed on the phone or Mac; no tests)
- Off-mode charging screen appears when the phone is plugged in and off.
- `tools/hakios-ctl.sh boot` and `log` each work against a running phone.

## Risks and rollback
- Low. Scripts only; the existing commands remain the fallback.

## Boot args and feature flags
None.

## Steps needing explicit permission
Build, boot, push. Jailbreak userland needs its own permission.

## Data hygiene
No keys, no device identifiers in scripts or docs.

## Status log
- 2026-11-30: spec drafted; script not written yet.
