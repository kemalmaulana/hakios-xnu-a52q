# 021 — Bypass Setup Assistant, activation and the first-boot migration

Status: draft (2026-12-01). Supports M1 (spec 010). Requested by the user: "why don't we just bypass it?"

## Objective
Start the system the way a finished, activated iPhone starts: no Setup Assistant, device activated, no 9-minute first-boot data migration, `SpringBoard` without watchdog kills. The goal is the home screen, and a much shorter test run.

## Bergamota reference and the iOS 26 difference
Bergamota (`tools/renegade/root_tweaks18.py`, `tools/mkadt.py`) does all of this when it builds the root image and device tree; nothing is walked through on the phone:
- Preferences in `/var/mobile/Library/Preferences/NAME.plist` (mobile, 0600): `com.apple.purplebuddy` {SetupDone, SetupFinishedAllSteps true; SetupVersion 11; daemonizeNeedsToRun false}; `com.apple.purplebuddy.notbackedup` {ShouldRunDiagnosticsMiniBuddy, ShouldRunHSA2MiniBuddy, ShouldRunKeychainSyncMiniBuddy, ShouldRunMesaMiniBuddy, ShouldRunPaymentMiniBuddy, ShouldRunStandardMiniBuddy, SilentICDPUpgrade all false}; `com.apple.migration` {LastSystemVersion = the build; DMUserDataDisposition {SyntheticDidUpgrade false, buildVersion = the build}}; `com.apple.springboard` {BKNoWatchdogs true; FBLaunchWatchdogExceptions {com.apple.purplebuddy 100.0}; MCForceShowCloudConfigurationUI false; SBShowBatteryPercentage true}; `com.apple.managedconfiguration.notbackedup` {LockdownActivationIndicatesCloudConfigurationAvailable false}.
- Activation: the device tree's `/chosen` security status "as on a dev-fused, undemoted board (tuple 0,0,1,1)": `certificate-production-status` 0, `effective-production-status-ap` 0, `certificate-security-mode` 1, `effective-security-mode-sep` 1. `mobileactivationd`'s DeviceType then takes its "Hactivation" branch: state Activated without an activation record.
- CommCenter: Bergamota keeps a real CommCenter, replaced by the non-cellular variant (`com.apple.CommCenter-noncellular.plist`, without its `_LimitLoadFromDeviceTree` condition). Without a CommCenter, SpringBoard's telephony manager looks up `com.apple.commcenter.xpc` about once a second and fails, which keeps resetting the idle timer. This is the opposite of what Experiment 6 did (removing the job).
iOS 26/27 differences to check, not assume: the preference key names (the datamigrator log line "System build version changed from (null) to 24B119" is the one to watch), and whether a dev-fused device tree changes other behaviour (AMFI, secure boot).

## Current state (facts)
- `datamigrator` log: "System build version changed from (null) to 24B119. Migration necessary"; the migration then takes about 9 minutes (LaunchServices registration).
- `SpringBoard`: "MobileActivation says the device is: [Unactivated]"; `lsd`: "Device is not activated". The `SpringBoard` shim suppresses the Setup Assistant ("wants the setup assistant; not here"), but no setup preferences exist (`com.apple.purplebuddy.plist: No such file or directory`).
- Loader (`arch/arm64/boot/src/run.c:455`): `certificate-production-status` 1, `effective-production-status-ap` 1, `certificate-security-mode` 1, `effective-security-mode-ap` 1, `secure-boot` 1, `production-cert` 1, `development-cert` 0.
- The pruned system image has no `CommCenter` binary and no `com.apple.CommCenter-noncellular.plist`; both exist in the full extracted system (`ios27/rootfs`; the binary is 40 MB). The job cache's two `CommCenter` entries were removed by Experiment 6.
- The small image (`/hakios`) supplies `/private/var` content through `etc/var.skel` (lines `d|f MODE UID GID PATH [SOURCE]`; `f` takes its source from the small image).

## Design (three stages, each testable alone)
**Stage 1: preferences (small image only).** The five plists above, binary format, into the tree at `var/mobile/Library/Preferences/NAME.plist`, and one `f 600 501 501` line per plist in `etc/var.skel` (destination `/private/var/mobile/Library/Preferences/NAME.plist`, source `/var/mobile/Library/Preferences/NAME.plist`). Build value 24B119. Image `hakios-root10.apfs`. No system-image change, no loader change.
**Stage 2: activation (loader).** In `arch/arm64/boot/src/run.c` set the four `/chosen` properties to Bergamota's tuple (production-status 0, effective-production-status-ap 0, certificate-security-mode 1, add `effective-security-mode-sep` 1), only when a boot argument says so (`devfused=1`), so the working boot stays as it is by default. Needs a loader rebuild and a flash (download mode).
**Stage 3: CommCenter (system image).** Put the real `CommCenter` (and what it needs from `CoreTelephony.framework/Support`) back into the pruned image, restore its two job entries to the cache with the non-cellular variant, and keep the other 25 missing-program removals. Image rebuild and reinstall. Spec before code, after stages 1 and 2 are seen.

## Files touched
- Stage 1: build products only (`~/a52-build/rootfs/real-tree-log6`, `~/a52-build/obj/hakios-root10.apfs`); the recipe goes into the project notes.
- Stage 2: `arch/arm64/boot/src/run.c`, `arch/arm64/boot/src/` boot-argument parsing (existing helper), `Documentation/boot-args.md`.
- Stage 3: `darwin/tools/mkimage26.py` or a tree edit, the job cache.

## Acceptance
Stage 1: the log shows "System build version unchanged from 24B119. Migration not necessary" (or `datamigrator` not running a migration), no `purplebuddy ... No such file or directory` line, the boot logo screen no longer shows the progress bar, and the run reaches the point where SpringBoard starts within about two minutes. Stage 2: "MobileActivation says the device is: [Activated]" and no `lsd` "Device is not activated" line. Stage 3: `SpringBoard`'s main thread is not blocked in CoreTelephony and no looping lookups of `com.apple.commcenter.xpc` appear.

## Risks and rollback
- Skipping the migration also skips `00LaunchServicesMigrator`, which registers the system apps: the app list may be empty. If so, LaunchServices registration must be done another way (Bergamota ships `bergamotauicache`).
- A dev-fused device tree might change AMFI or secure-boot behaviour: it is opt-in by boot argument.
- Rollback: the previous small image (`hakios-root9.apfs`), the loader boot image `boot-m0b.img`, the system image `system26-m2` / `m1`.

## Boot args and feature flags
Stage 2 adds `devfused=1` (default off).

## Steps needing explicit permission
Stage 1: boot. Stage 2: loader build and flash (download mode). Stage 3: image rebuild and reinstall (userdata, D3). No push.

## Data hygiene
No identity, serial or key material in the preference files.

## Status log
- 2026-12-01: spec drafted; stage 1 first.
- 2026-12-01 (stage 1 result): `hakios-root10`/`root11`/`root12` (preferences: purplebuddy x2, migration, springboard, managedconfiguration; three of the five `var.skel` lines already existed with mode 644 and no source files, which is why the log said "purplebuddy.plist: No such file or directory"). Acceptance met for the migration: `datamigrator` logs "System build version unchanged from 24B119. Migration not necessary." and no migration progress window appears (screen: logo only at 90 s, 180 s, 270 s). Runs are 4 to 7 minutes instead of 15. Not met: SpringBoard still does not send "did finish launching" (0 in a 10.5-minute run). "Unactivated" lines no longer appear in the log either way; stage 2 (activation) is not done. Open: whether the system apps are registered (the migration's LaunchServices step was skipped).

## Stage 3 detail (2026-12-01, written before the code)
Facts read from the tree and the backup job cache (`~/a52-build/launchd.plist.before-missingjobs`, 731 jobs; the image tree's `launchd.plist`, 704 jobs, 27 removed):
- The two removed CommCenter jobs have the same `Label` `com.apple.CommCenter`, `ProgramArguments` `/System/Library/Frameworks/CoreTelephony.framework/Support/CommCenter`, `UserName` `_wireless`. Keys: `/System/Library/LaunchDaemons/com.apple.CommCenter.plist` (`_LimitLoadToDeviceTree` baseband: loads only with a baseband) and `/System/Library/LaunchDaemons/com.apple.CommCenter-noncellular.plist` (`_LimitLoadFromDeviceTree` baseband: loads only without one; its Mach services include `com.apple.commcenter.xpc`, `com.apple.commcenter.coretelephony.xpc`).
- The a52q device tree has no baseband, so the non-cellular entry is the one that should load. Whether launchd evaluates `_LimitLoadFromDeviceTree` this way on this kernel is unverified: acceptance below checks it; if CommCenter does not start, the fallback (Bergamota's way) is to delete the `_LimitLoadFromDeviceTree` key from that one entry.
- The image tree's `.../CoreTelephony.framework/Support` has `CommCenterMobileHelper`, `CommCenterRootHelper` and some plists but no `CommCenter` and no `.pb`/`.db` data files. The image's arm64e files are the original files after `pacstrip macho SRC DST` (checked: `~/a52-build/pacstrip-image macho` reproduces the tree's `CommCenterMobileHelper` byte for byte).
Steps (Haiku, tree `~/a52-build/image-tree-umdflag` edited in place after a backup, image `obj/system26-m3.apfs`):
1. Copy `CommCenter` from `ios27/rootfs/.../Support/CommCenter` through `pacstrip-image macho SRC DST` (mode 755), then `ldid -S` is NOT applied (the other binaries are not re-signed either); copy every other file and directory of that `Support` directory that is missing in the tree (`cp -n`, plain copy, arm64e Mach-O files through pacstrip).
2. In the tree's `System/Library/xpc/launchd.plist` (plist `LaunchDaemons` dict, XML): back it up as `launchd.plist.before-commcenter`; add the two jobs, copied whole from the backup job cache under their original keys; job count must become 706; remove the other 25 jobs' absence: they stay removed.
3. Build `tools/apfs/mkapfs.py -z -o ~/a52-build/obj/system26-m3.apfs --manifest-out ~/a52-build/obj/system26-m3.manifest System=~/a52-build/image-tree-umdflag` (as for m2; about 10 minutes, 4 GB; 71 GB free).
4. Install (userdata, authorised by the user for M0/M1): `a52q-dsu-install.sh system26-m3.apfs 60` (about 4 minutes; the phone must be at the loader), then boot with `hakios-root12.apfs` and the new size.
Acceptance: the log shows CommCenter starting (pid) and no `Missing executable` for it; `com.apple.commcenter.xpc` lookups stop failing; the `Brightness_Scale` loop either stops or is no longer the only thing running; SpringBoard's main thread is not in `_CTServerConnection...`; note the effect on `systemShellDidFinishLaunching`.
Rollback: `system26-m2.apfs` (reinstall) and the backups `launchd.plist.before-commcenter`.
- 2026-12-01 (stage 3 result): `system26-m3.apfs` (4228665344 bytes, 0xfc0c5000; tree `image-tree-umdflag` with the pacstripped 40 MB `CommCenter` and both CommCenter jobs back, 706 jobs; the manifest has no CommCenter line because the file is stored compressed) installed in userdata (rollback: `system26-m2.apfs`, size 0xfb113000) and booted for 5 minutes with `hakios-root12.apfs`. Result: SpringBoard's "connection to service named com.apple.commcenter.coretelephony.xpc ... (4099)" errors, 7 in the m2 run, are gone (0): the Mach service now exists. Still present: `NSPOSIXErrorDomain Code=19` ("Operation not supported by device", 2) from `currentDataSimContext`, `Code=57` "Not connected to server" (8) in the idle timer, the `Brightness_Scale` loop (2443 lines in this 5-minute log) and no `systemShellDidFinishLaunching` (0); the screen is still the logo (md5 unchanged at 2 and 5 minutes). No CommCenter output in the log (it is not in `etc/inject.conf`, so it has no console library): whether the process runs or only launchd holds its port is not established. Next: add CommCenter to the console injection, and sample SpringBoard after the first 3 minutes.
