# 040 — M9: dual boot (Android and HakiOS on the same phone)

Status: draft (2026-12-03). New milestone, requested by the user. Research and design first; nothing here is built or flashed yet.

## Objective
The phone starts Android (LineageOS) or HakiOS depending on how it is started (a key combination or the boot menu), without
reflashing, and each system keeps its own data.

## Bergamota reference and the iOS 26 difference
Bergamota is **not** a dual boot. Its README says it "installs into `userdata` and erases Android's user data"; its boot image
(`enxerto`) is started from the phone's fastboot with `fastboot boot enxerto/out/bergamota-fastboot.img` (RAM boot: nothing is
written to the boot partition, so the stock boot partition still starts Android, whose data is gone). That works on the Poco F1
because its bootloader accepts `fastboot boot`. **Samsung's bootloader rejects `fastboot boot`** (the project's build notes): HakiOS is started
from a flashed image today (`heimdall flash --BOOT`), which replaces what starts Android.

## Current state (facts)
- The HakiOS loader image lives in the **boot** partition (`boot-m3-usbhandshake.img`); Android's boot image is replaced. The
  stock `boot.img` and `boot-m1-devfused.img` are kept for rollback. Android cannot start from the boot partition now.
- The system image HakiOS runs from is installed in **userdata** (D3, confirmed 2026-11-30: Android's data was erased). Android
  would reformat userdata on its first start and destroy the image.
- The loader already has the idea of an own partition: `arch/arm64/boot/src/own_partition.c` guards writes to one partition named
  `darwin` (type GUID, unique GUID, first and last LBA from the board's `storage { }` section); spec 014 (M6, persistent root) is
  about moving the root there. The a52q has no such partition and no `storage { }` section yet.
- Samsung download mode (Odin protocol, `heimdall`) does not depend on any of this and stays the recovery path.
- The phone has the partitions of a Samsung non-A/B device with a `recovery` partition [inferred: to be read with the loader's
  read-only partition survey (`oem dsu`, `ufs_survey.c`) before anything is planned on it].

## Design (options, ranked)
Three prerequisites, whatever the option: (1) two entry points, (2) HakiOS's root outside userdata, (3) Android's userdata back.
1. **Entry point: the `recovery` partition for HakiOS, the `boot` partition for Android.** Samsung starts recovery from a
   key combination (power plus volume up from off); a plain power-on starts the boot partition. So: restore Android's boot image
   into `boot`, flash the HakiOS loader image into `recovery` (`heimdall flash --RECOVERY`). Needs checking: whether the bootloader
   verifies a recovery image the way it did the boot image (the boot flash works, so the verification is relaxed; vbmeta state is
   to be read), and whether this phone's recovery partition is large enough (the loader image is about 8.7 MB).
   *Alternative:* keep one loader in `boot` that asks (a key held at start) and starts either HakiOS or chain-loads Android's kernel
   from a saved copy: more work (the loader does not chain-load, spec 033), and the saved Android boot image must stay in sync.
2. **HakiOS's root outside userdata.** (a) A new partition (`darwin`, as `own_partition.c` expects), made by shrinking userdata in
   the GPT: **a repartition of the phone's UFS: destructive and the most dangerous step here**, needs its own explicit yes, a full
   backup of the partition table first and a recovery plan (Samsung download mode with the stock firmware); (b) or a root on the
   microSD card (the firmware exposes its controller, `sdhc_2` stream 0x80 in the SMMU dump of spec 012) if the loader can read it;
   (c) or a file inside a partition HakiOS may own. This is M6's work (spec 014): dual boot depends on M6.
3. **Android's userdata back:** reinstall LineageOS (recovery sideload or the stock `heimdall` flow) once HakiOS no longer
   uses userdata. **LineageOS is restored only when the user says "restore"** (standing rule).

## Files touched (when built)
`arch/arm64/boot/dts/a52q/board.dts` (a `storage { }` section: ignored device package), `arch/arm64/boot/src/own_partition.c`
and the loader's partition code (M6), a host script `tools/dualboot.sh` (flash recovery, restore boot, check state), and
documentation. Possibly the loader's start-up (a key check) for the alternative entry point.

## Acceptance
Power on: Android (LineageOS) starts, with its data. Power plus volume up: HakiOS starts to the lock screen. Both survive three
alternations; Samsung download mode still works.

## Risks and rollback
- Repartitioning the UFS (option 2a) can brick the phone if the table is wrong: Samsung download mode and the stock firmware are the
  way back; a backup of the partition table and a read-only survey come first; separate yes.
- A bad recovery image: the phone can still start Android from `boot` and enter download mode.
- Android's verified boot may refuse a modified `vbmeta`/`boot`: the state of those must be read before flashing the stock `boot` back.
- The user's data: none of Android's is left (erased on 2026-11-30); a restored Android starts fresh.

## Boot args and feature flags
None for the entry point (a partition choice). Whatever M6 adds for the root partition.

## Steps needing explicit permission
Flash of `recovery` and `boot` (the user, download mode); any GPT change (explicit yes at that step); the Android restore (only on the word "restore").

## Data hygiene
No Android data, firmware or partition-table dumps in the repository (numbers as data only).

## Status log
- 2026-12-03: spec drafted. Next: the read-only partition survey (`oem dsu` and the loader's survey) to confirm the `recovery` partition and its size, and read the verified-boot state; then decide between 2a and 2b.
