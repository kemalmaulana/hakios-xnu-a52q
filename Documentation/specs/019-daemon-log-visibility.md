# 019 — Daemon log visibility: see why SpringBoard waits

Status: draft (2026-12-01). Supports M1 (spec 010). Not a Bergamota feature; it is the tooling M1 needs, because the boot ends at the Apple logo with an empty progress bar and nothing readable says why.

## Objective
Make the log output of `SpringBoard`, `backboardd` and `datamigrator` (and any daemon) readable on the host after a run, without a panic.

## Bergamota reference and the iOS 26 difference
Bergamota streams the kernel log over UDP 5140 and reads status over SSH (its USB networking, spec 013), so daemon problems are read live. HakiOS has no network yet, so the only channels are the console part of the loader log and the kernel stand-ins' `loader_log_line`.

## Current state (facts, read from the image and the logs on 2026-12-01)
- `SpringBoard` and `backboardd` jobs (job cache `System/Library/xpc/launchd.plist`, 731 jobs) have no `StandardOutPath` or `StandardErrorPath`: their stdio is `/dev/null`. `logd` is `RunAtLoad` and `KeepAlive`.
- The pruned system image has no `/usr/bin/log`, `/usr/bin/syslog`, `/bin/sh`, `/bin/cat` or `/bin/launchctl`; it has `logd`, `diagnosticd` and `syslogd`. So no stock tool can print the unified log.
- Boot-time tasks (`MKB_INIT`, `UMD_INIT`, `auearlyboot`) do print, because boot tasks inherit the console.
- The kernel's own message ring (the timestamped `IOLog` lines) comes back only in a panic dump. `loader_log_line(const char *)` (declared in `drivers/board/log.h`) always reaches the loader log.
- The key-store trace (spec 010) shows `SpringBoard` talks to the key store, and the screen (`oem screenshot`) shows the Apple logo with an empty bar, 70-75 s into a run. Runs have so far been stopped at 70-90 s.

## Options (ranked; the choice is made after Experiment 2)
1. **Experiment 2, no code: run longer.** A first boot after an update runs `datamigrator` before the progress bar moves; on one slow core it may need minutes. Take a screenshot every two minutes for six minutes. If the bar or the screen changes, the gap is smaller than assumed.
2. **Kernel-side visibility of what the daemons ask for.** Stand-ins already log unimplemented calls (framebuffer selectors, key store). Extend the same `loader_log_line` path to the Mach service lookups that fail (bootstrap_look_up of a name no job provides) and the IOKit services a daemon asks for and does not find. Kernel change only; no image rebuild.
3. **An injected logging library.** A small dylib, loaded into named processes by the existing injection (`inject.conf` in the small image), that wraps the `os_log` send path and writes each message to `/dev/console`. Needs the userland build (`darwin/userland/inj26.sh`) and the PAC rewrite; the injection mechanism's state on this boot is unverified.
4. **A log-streaming job added to the job cache.** Needs a program to read the unified log (none in the image), an image rebuild (about 10 min and 4 GB) and a reinstall (about 4 min).

5. **The project's own console-log mechanism (found 2026-12-01; chosen).** `darwin/userland/console_log.c` builds `libhakios-console.dylib`, whose constructor points the program's standard error at `/dev/console`. The kernel inserts it into programs by file name (`kern.exec_inject`, set by `init/init.c` from the small image's `etc/inject.conf`, one line `LIBRARY NAME NAME ...`, read before `rc` hands over to the real launchd). The boot argument `exec_env=NAME,NAME:OS_ACTIVITY_DT_MODE=1` (kernel patch `0006-bsd-process.patch`, documented in `Documentation/boot-args.md`) makes those programs' `os_log` go to stderr. `root26-darwin.sh` has the same switches as `CONSOLE_LOG="NAME ..."` and `LOGGING_DEBUG="SUBSYSTEM ..."`. No kernel change, no system-image rebuild: only the small image (about 4 MB, sent with `oem ramdisk` at each boot) and one boot argument.

## Design (chosen: option 5)
1. Small image: a copy of the current small-image tree (`~/a52-build/rootfs/real-tree`, which has no `lib/` and an empty `etc/inject.conf`) with `lib/libhakios-console.dylib` (from `~/a52-build/obj`, mode 755) and one line in `etc/inject.conf`: `/hakios/lib/libhakios-console.dylib SpringBoard backboardd com.apple.datamigrator usermanagerd lsd runningboardd` (program file names as the job cache has them: `SpringBoard`, `backboardd`, `usermanagerd`, `lsd`, `runningboardd`; `com.apple.datamigrator` is the name the key-store trace printed for datamigrator). Packed with `tools/apfs/mkapfs.py -o OUT hakios=TREE` (volume name `hakios`, as `root26-darwin.sh` does) to `~/a52-build/obj/hakios-root5.apfs`.
2. Boot argument, through the fourth argument of `a52q-dsu-boot.sh`: `exec_env=SpringBoard,backboardd,com.apple.datamigrator,usermanagerd,lsd,runningboardd:OS_ACTIVITY_DT_MODE=1`.
3. Boot with `hakios-root5.apfs` as the RAMDISK argument, `identity=SEED` and `aks_trace=1`.

## Files touched
- New tree `~/a52-build/rootfs/real-tree-log` and image `~/a52-build/obj/hakios-root5.apfs` (build products, not in the repo).
- No repository source change. If it works, the recipe goes into the project notes.

## Acceptance
Experiment 3 (option 5): a run stopped with `oem stop` (no panic) returns, in the console part of `oem log`, `os_log` output from at least `SpringBoard` and `backboardd`, and the log shows `init: library insertion: ...` naming the library. If the lines are there, what SpringBoard waits for is read from them. If they are not, the status log says which of the three steps (library not loaded, `exec_env` not applied, names not matching) failed.
Experiment 2: the screenshots at 2, 4 and 6 minutes are compared byte for byte and by eye; the result is written to the status log.
Chosen option: a run that does not panic returns a log in which the failing lookups, or the daemons' own messages, are readable.

## Risks and rollback
Experiment 2 changes nothing on the phone. Options 2 to 4 are kernel or image changes; the working kernel and image stay as rollback.

## Boot args and feature flags
`identity=SEED` (from `tools/identity.py a52q`) for repeatable boots; `aks_trace=1` for the key-store trace.

## Steps needing explicit permission
Boot (allowed for M1 by the user), image rebuild and reinstall, push.

## Data hygiene
The identity seed stays in `~/.config/hakios/identity/`, never in the repo or a spec.

## Status log
- 2026-12-01: spec drafted. Experiment 2 pending.
- 2026-12-01 (Experiment 2 result): boot from userdata with `identity=SEED aks_trace=1`, screenshots at 2, 4 and 6 minutes: all three byte-for-byte identical (md5 equal), and identical to the 75-second screenshot of the earlier run (Apple logo, empty progress bar). The screen is stuck, not slow. The display path is alive (the framebuffer stand-in logs swaps alternating between two surfaces about every 42 ms at kernel time 302 s). The run ended in the `watchdogd` panic (about 300 s), so its full kernel ring came back: no message names a waiting daemon. launchd logs eight "Missing executable" jobs (`CommCenter`, `assistantd`, `bluetoothd`, `fairplayd.H2`, `identityservicesd`, `locationd`, `passd`, `remindd`), none of which is shown to block SpringBoard; no crash of SpringBoard or backboardd is logged (only `watchdogd`). The stackshot in the panic dump could not be extracted (no zlib or raw-deflate stream with the kcdata marker was found in the log). Option 1 is ruled out; option 5 chosen.
- 2026-12-01 (Experiment 3 result, ACCEPTED): booted from userdata with the new small image `hakios-root5.apfs` (tree `real-tree-log`: `lib/libhakios-console.dylib` plus one `etc/inject.conf` line) and `exec_env=SpringBoard,backboardd,com.apple.datamigrator,usermanagerd,lsd,runningboardd:OS_ACTIVITY_DT_MODE=1`, `identity=SEED`, `aks_trace=1`; stopped with `oem stop` at 90 s (no panic). The log shows `init: library insertion: ...` and `exec: SpringBoard gets DYLD_INSERT_LIBRARIES=...`, and the daemons' own os_log output reaches the console: SpringBoard 22 lines, backboardd 259, datamigrator 237, usermanagerd 15, lsd 1640, runningboardd 22 (2914 lines in all against about 650 before). The recipe works without any repository change.
