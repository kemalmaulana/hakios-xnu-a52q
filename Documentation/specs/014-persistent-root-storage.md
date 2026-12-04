# 014 — Persistent root and storage: native UFS, dedicated partition, flashing

Status: draft (2026-11-30). Milestone M6 in the a52q roadmap (parity weight 6). Decision D3: dedicated partition / all of userdata. This erases Android and makes LineageOS hard to restore, so the first write needs separate, explicit confirmation.

## Objective
A cold boot reaches SpringBoard with no image sent over USB, and changes in `/var` survive a reboot. The kernel mounts the root from UFS itself; the loader's RAM copy is no longer the root.

## Bergamota reference and the iOS 26 difference
Bergamota boots from userdata (`rd=ufsroot0`) with its own UFS driver, HFS+ built into the kernel (patch 0026), and delta flashing by block hash in Enxerto. HakiOS's UFS code exists but is unused in the boot (`drivers/board/ufs.c`, `ufshc.c`). The root format on iOS 26 is APFS, not HFS+.

## Current state (file and line references)
- `drivers/board/ufs.c`, `ufshc.c`: UFS host controller and block access; not exercised in the boot.
- `arch/arm64/boot/src/ufs_service.c`: the loader's UFS service (storage access through UEFI).
- The system image is currently loaded into RAM over USB or through `oem dsu load` (spec 001).

## Design
1. Make the kernel's UFS driver a block device for the root (native, not through UEFI).
2. Put the APFS system volume in a dedicated partition (or a contiguous region of userdata, per D3), with a partition-guard check so only the designated region is written.
3. Mount `rd=` pointing at that partition instead of the RAM disk.
4. Fastboot-style flash for the root partition, with a guard that refuses other partitions, and delta by block hash (following the idea in Bergamota's Enxerto).

## Files touched
- `drivers/board/ufs.c`, `ufshc.c` (native block access)
- `arch/arm64/boot/src/own_partition.c` (the guard, extended to the root region)
- `arch/arm64/boot/src/commands.c` (flash command for the root region)
- `darwin/tools/mkimage26.py` (partition layout)

## Acceptance (observed on the phone or in the log; no tests)
- Cold boot (no USB image upload) reaches SpringBoard.
- A file written under `/var` before a reboot is still there after it.
- A flash to a non-designated partition is refused with a message.

## Risks and rollback
- D3 erases Android user data. Confirm before the first write (explicit, per action).
- Rollback: stock boot image through heimdall; LineageOS restore only when the user says "restore".

## Boot args and feature flags
`rd=` pointing at the new partition.

## Steps needing explicit permission
Every destructive step (the first userdata write, any reflash), build, boot, push.

## Data hygiene
The partition layout and any serial numbers stay out of the repo.

## Status log
- 2026-11-30: spec drafted; D3 confirmation required before any write.
