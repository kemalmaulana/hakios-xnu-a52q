# 001 — Fast loop: boot from the image kept in userdata, and log readback

Status: draft (2026-11-30). Milestone M0 in the a52q roadmap (parity weight 3).

## Objective
Stop re-sending the ~4 GB system image over USB on every boot. Boot from an image that already sits in userdata (`oem dsu load`), patch only the files that changed (in place), and read the kernel log back after a panic.

## Bergamota reference and the iOS 26 difference
Bergamota boots from its own UFS root (`rd=ufsroot0`) and uses delta flashing by block hash. HakiOS keeps the DSU path that the loader already has. This is a smaller, local version of the same idea. No iOS-18 mechanism carries over.

## Current state (file and line references)
- `arch/arm64/boot/src/dsu.c`, `dsu_write.c`, `dsu_extents.c`, `dsu_place.c`: image in userdata, `oem dsu load`, `oem dsu patch OFF` (in-place write).
- `arch/arm64/boot/src/logstore.c`: log written raw to the `logdump` partition; writes at least 64 KiB.
- `arch/arm64/boot/src/usb.c`: fastboot server; `oem run` starts the kernel.
- `arch/arm64/boot/a52q-usb-boot.sh`: the reproducible USB path (stage payload, ramdisk, system image, run) that M0 avoids.
- `darwin/tools/mkimage26.py`: builds the system volume. M0 needs the file offsets of each patchable file recorded.

## Design
1. A script `a52q-dsu-boot.sh` runs `oem dsu load` then `oem run` (no image upload). Documented next to `a52q-usb-boot.sh`.
2. `oem dsu patch OFF` replaces one file in the DSU image. The offset comes from a manifest written by `mkimage26.py` (path → offset, length). Only files on the manifest can be patched.
3a. Host tool `arch/arm64/boot/a52q-dsu-patch.sh MANIFEST IMAGE_PATH NEWFILE` (contract, written before the code):
   - finds IMAGE_PATH in the manifest (`mkapfs.py --manifest-out`: `OFFSET SIZE VOLUME /path`); a path that is not there (compressed files are not) is refused;
   - accepts only a NEWFILE of exactly the recorded SIZE (the in-place patch cannot change a file's size record);
   - pads it with zeros to the file's whole 4096-byte blocks, runs `fastboot oem dsu patch OFFSET` then `fastboot stage`, then reads the bytes back with `fastboot oem read userdata OFFSET LEN` and compares them with NEWFILE;
   - prints "patched and verified" or fails; never touches anything outside the file's blocks.
3. After a panic, `fastboot get_staged` returns the last logdump blocks. Records are already written raw; M0 only adds the readback command and a documented read path.

## Files touched
- `arch/arm64/boot/a52q-dsu-boot.sh` (new)
- `arch/arm64/boot/src/dsu.c`, `dsu_write.c` (manifest lookup, patch bounds check)
- `arch/arm64/boot/src/logstore.c` (readback after a panic)
- `darwin/tools/mkimage26.py` (write `dsu-manifest.txt` next to the image)

## Acceptance (observed on the phone or in the log; no tests)
- `fastboot oem dsu load` followed by `fastboot oem run` boots to the launchd log with no 4 GB upload.
- After a deliberate kernel panic and reboot, `fastboot get_staged` returns the previous panic text.
- A patch to a file not on the manifest is refused with a clear message.
- `a52q-dsu-patch.sh` on a same-size file prints "patched and verified", and a read of the same offset from userdata returns the new bytes.

## Risks and rollback
- Writing to the wrong partition. Mitigation: the guard in `own_partition.c` must stay in place; DSU writes only inside the DSU image.
- A bad in-place patch can break the image. Rollback: `oem dsu load` of the last good image, or stock `boot.img` via heimdall.
- The logdump write may need a firmware call to flush before a reset (unverified).

## Boot args and feature flags
None new. Uses the existing `bootcpu=7 vtimer=1 timer_intid=19 rtc=1`.

## Steps needing explicit permission
Build (kernel and loader), boot, flash the loader boot image, and any push. Not covered by plan approval alone.

## Data hygiene
Firmware, the Android device tree, identity values and the DSU contents never enter the repo. Pushes go to private repos only.

## Status log
- 2026-11-30: spec drafted.
- 2026-11-30: build status. The loader already has `oem dsu load`, `oem dsu patch` and the logdump write with read-back (`write_logs`), so no loader C change was needed for the fast loop. Added `arch/arm64/boot/a52q-dsu-boot.sh` (syntax-checked with `sh -n`; not run). Not yet done, so M0's acceptance is NOT met:
  1. **Install path missing.** Nothing puts the system image into userdata as a DSU image. The loader only reads an image that already exists. An install step (a fastboot command or host tool that writes the image and its `lp_metadata`) is needed before `a52q-dsu-boot.sh` can run.
  2. **Offset manifest missing.** `mkapfs.py` does not record where each file's bytes sit in the image, so `oem dsu patch` cannot yet target one file. Needs an APFS extent dump (a `--manifest-out` option in `mkapfs.py`, or a separate parser).
  3. **Log readback after a panic** is implemented in `write_logs` but not yet observed on the phone.
  Items 1 and 2 are each a separate spec-sized change; they are the honest remaining M0 work.
- 2026-11-30 (later): manifest done. `mkapfs.py --manifest-out` built `system26-m0.apfs` and its manifest (2539 whole-file entries). Checked 300 sampled entries against the image's bytes: 300/300 match.
- 2026-11-30 (later): D3 confirmed by the user: erase all of userdata for the HakiOS install (Android data and LineageOS are lost).
- Still open for M0: (a) the install writer: a loader command that streams the image into userdata from fastboot download chunks, and writes the lp_metadata that `dsu_extents.c` reads back; (b) a host tool that builds that lp_metadata from the manifest. Then `a52q-dsu-boot.sh` runs.
- 2026-11-30 (install done): flashed `boot-m0.img` (new loader, `src/dsu_install.c`) with heimdall; the new loader answers `oem install` with its usage text. Installed `system26-m0.apfs` (4212215808 bytes, 67 chunks of 60 MB; the loader's max-download-size is 0x3f00000) with `a52q-dsu-install.sh`: no FAILED reply; every chunk was read back by the loader. The loader log says `dsu: lp_metadata at 0 of metadata: system_gsi 4212215808 bytes in 1 extents, the first at sector 0`. Userdata is erased and the start of the metadata partition is overwritten (D3).
- 2026-11-30 (boot from userdata): `a52q-dsu-boot.sh` loaded the image from userdata in 8 s (`oem dsu load`), 10 s for the whole start, with no image upload (the USB path takes about two minutes). The loader log shows the resident image as the root (md0), `launchd` running and "Early boot complete. Continuing system boot." at 8 s. M0's first acceptance line is met.
- Open for M0: (1) log readback after a panic is not yet observed; this boot was stopped at 150 s and `get_staged` returned only the loader's 92 lines, with no kernel log, so whether the kernel was still running at the stop is unknown; (2) `oem dsu patch` with the manifest is not exercised yet.
- The "logger freeze at 24 s" is not a freeze: `NOTE_SECONDS` is 24 in `src/othercore.c`, which ends the loader's live notes.
- 2026-11-30 (patch tool, first run): `a52q-dsu-patch.sh` was reviewed (matches the contract) and run on a same-size app icon. Its read-back failed. By hand: the bytes read back from userdata equal the bytes sent except the first four, which are zero. Cause (existing loader bug, found by this run): in the download handler `src/commands.c` the loader clears `payload_header.magic` (the first `uint32` of the download buffer, `PAYLOAD_BASE`) at line 224, before `dsu_write(data, dsu_patch_offset, dest, total)` writes that same buffer at line 229. Every `oem dsu patch` therefore writes zeros over the first four bytes of its data, and the loader's own read-back passes because it compares the written blocks with the already-zeroed buffer. The install path is not affected (it returns before that line).
- Fix (spec, before code): the payload magic must be cleared AFTER the patch has been written, never before. Same behaviour otherwise: a partial download and a finished patch both leave the area with no payload magic, so `oem run` still refuses them. Acceptance: the same icon patch verifies (`patched and verified`), and a read of the offset returns all bytes including the first four. Needs the loader rebuilt and flashed again (download mode).
- 2026-11-30 (fix built): `src/commands.c` now clears the payload magic after the patch is written (diff reviewed against the contract: only the intended lines changed in this fix; loader builds with 0 errors and 0 warnings). Boot image with the fixed loader: `~/a52-build/boot-m0b.img`. Not yet flashed: needs download mode. Acceptance (the icon patch verifies, first four bytes included) is pending that flash.
- 2026-11-30 (log readback): the panic/previous-run log needs no loader change. The logdump partition keeps the last run's loader and kernel log (73 `launchd` lines in the one read), and it reads back with `fastboot oem read logdump 0 LEN` then `fastboot get_staged FILE` (LEN in hex, whole blocks, at most 2 MB per call). Verified across fastboot sessions. A power cycle between the run and the read is not yet exercised; the partition is flash and the loader reads each write back before it reports it.
- 2026-12-01 (loader fix flashed and verified): flashed `boot-m0b.img` (loader with the patch-magic fix), rebooted; `xnuloader` up in about 21 s and `oem dsu` still finds the installed image. By hand: `oem dsu patch 5066000`, `stage` of the padded icon, `oem read userdata 5066000 2000`: 0 differing bytes in 8192, the PNG magic (89 50 4e 47) intact. The first-four-bytes bug is fixed.
- 2026-12-01 (script defect): `a52q-dsu-patch.sh` still printed "verify failed" although the bytes matched. Cause: macOS `cmp -s -n N` fails ("EOF") when N equals the length of the shorter file, which is the normal case (N is the file's own size). Contract unchanged ("compares the read-back with NEWFILE"); the comparison must not use `cmp -n`. Fix: compare `head -c CMP_N` of the read-back with `head -c CMP_N` of NEWFILE (written to a temp file, removed on exit), piped into `cmp -s`. Acceptance: the icon patch prints "patched and verified", for a changed copy and for the original.
