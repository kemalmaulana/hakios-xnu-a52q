# 017 — Battery and charger: native PM7250B and the Samsung fuel gauge

Status: draft (2026-11-30). Milestone M5 in the a52q roadmap (parity weight 5). Depends on the firmware exit gate (D1).

## Objective
The status bar shows the correct battery percentage and charging state, published as a power source the system understands.

## Bergamota reference and the iOS 26 difference
Bergamota patches 0062, 0092, 0095 read the PMI8998 fuel gauge and SMB2 charger over SPMI and publish them through IOPMPowerSource. That hardware is PMI8998 only. The A52 uses PM7250B and a Samsung fuel gauge, so the register map is different and must come from the Samsung device tree and Android kernel sources.

## Current state (file and line references)
- `arch/arm64/boot/src/charger.c`: reads the charger through the firmware's UEFI protocols today (works while UEFI runs).
- `drivers/board/battery.c`: battery reads through UEFI; untested natively.
- `drivers/iokit/BoardBattery.cpp`: the IOPMPowerSource publisher.

## Design
1. Keep the UEFI-protocol path while the firmware runs (it works now).
2. After the exit gate, read the PM7250B charger over SPMI natively, and the Samsung fuel gauge over its interface (register map from the Android source).
3. Publish both through `BoardBattery.cpp`.

## Files touched
- `drivers/board/battery.c`
- `drivers/board/charger_native.c` (new, after the exit gate)
- `drivers/iokit/BoardBattery.cpp`

## Acceptance (observed on the phone; no tests)
- The status bar percentage matches the phone's own reading within a few percent.
- Plugging in shows the charging state.

## Risks and rollback
- Wrong fuel-gauge writes can mis-report or damage the cell's settings. Reads only until the register map is confirmed.
- Rollback: UEFI-protocol path.

## Boot args and feature flags
None new.

## Steps needing explicit permission
Build, boot, push. Any write to the charger or fuel gauge needs separate confirmation.

## Data hygiene
Register maps and battery identifiers stay out of the repo.

## Status log
- 2026-11-30: spec drafted; blocked on the exit gate.
- 2026-12-03 (corrections from the research in spec 039): the PMIC is a PM6150 plus PM6150L, not a PM7250B; no battery code runs on the a52q today (`board.dts` has no `uefi-charger` in `loader { }` and no `battery-uefi` feature, so the loader's `charger_start()` and the kernel's `hakios_battery_init()` stop at once); the a52q's UEFI has no Qualcomm charger DXE (only its config file), so the loader-cache design (A) of this spec cannot work on this firmware; the real hardware is a Samsung SM5714 (charger, fuel gauge, USB-PD, MUIC) on the QUP I2C bus `i2c@890000` (pins gpio115/116, interrupt gpio33; charger 0x49, gauge 0x71). A gauge reading first writes an index register: it needs its own yes. `drivers/iokit/BoardBattery.cpp` (IOPMPowerSource) already sets the keys iOS needs and only lacks a data source.
