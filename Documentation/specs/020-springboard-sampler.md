# 020 — SpringBoard sampler: what does SpringBoard's launch wait on?

Status: draft (2026-12-01). Supports M1 (spec 010, last section).

## Objective
Name what `SpringBoard` waits on. `backboardd` keeps the boot overlay until `SpringBoard` sends `systemShellDidFinishLaunching`; that never happens in 13- and 18-minute runs, and `SpringBoard`'s log has long quiet gaps. A backtrace of each of its threads, taken from inside the process while it is stuck, shows where its main thread is blocked.

## Bergamota reference and the iOS 26 difference
None: Bergamota reads status over SSH (spec 013). HakiOS has no network yet, so the sampler writes to the console, which comes back in the loader log (`oem log`).

## Current state
- Daemon logs reach the console (spec 019): `libhakios-console.dylib` plus `exec_env=...:OS_ACTIVITY_DT_MODE=1`.
- The kernel inserts a library into a program by file name from the small image's `etc/inject.conf` (`init/init.c`, `kern.exec_inject`); `SpringBoard` already has several inserted libraries (one `inject.conf` line each).
- Libraries are built with `$DYN` of `darwin/userland/env.sh` (arm64e, `xnu-clang`, the 16.5 SDK, ld64), as `inj26.sh` does for `libhakios-console.dylib`; `pacstrip` is applied to the arm64e files when the image is made (see how `inj26.sh` finishes).

## Design
New source `darwin/userland/sample_threads.c`, built as `libhakios-sample.dylib` (install name `/hakios/lib/libhakios-sample.dylib`), no framework beyond libSystem.
1. A constructor starts one detached `pthread` (the sampler) and returns.
2. The sampler sleeps `HAKIOS_SAMPLE_START` seconds (environment variable; default 300), then every `HAKIOS_SAMPLE_EVERY` seconds (default 150) takes one sample, and stops after 6 samples.
3. A sample, in two phases, so no lock is taken while a thread is stopped:
   - **Capture (threads stopped).** `task_threads(mach_task_self(), &list, &n)`. For each thread other than the sampler's own (`mach_thread_self()`): `thread_suspend`; `thread_get_state(t, ARM_THREAD_STATE64, ...)`; `thread_info(t, THREAD_BASIC_INFO, ...)` for `run_state`; `thread_info(t, THREAD_IDENTIFIER_INFO, ...)` for the thread id; then walk the frame-pointer chain: starting at `__fp`, for up to 32 frames read 16 bytes at `fp` with `vm_read_overwrite(mach_task_self(), fp, 16, (vm_address_t)buf, &size)` (the iOS SDK has no `mach_vm.h`; on arm64 the `vm_*` calls are 64-bit) (stop on failure, when `fp` is not 16-byte aligned, or when the next `fp` is not above the current one); the second word is the return address. Store `pc`, `lr`, `sp`, `x0..x3` and the return addresses in a static array. `thread_resume` at once. No `printf`, `malloc`, `dladdr` or Objective-C call in this phase.
   - **Report (threads running).** For each stored thread print lines with one `write(fd, ...)` per line to `/dev/console` (opened `O_WRONLY|O_NOCTTY`, closed after the sample): `hakios-sample: r<round> thread <i> tid=0x<id> run_state=<n> x0=0x.. x1=0x.. x2=0x.. x3=0x..` then one line per address (the `pc`, then the return addresses) `hakios-sample:   #<k> 0x<addr> <image basename>+0x<offset> <symbol>+0x<offset>` using `dladdr` (the offset is `addr - dli_fbase`; the symbol part only when `dli_sname` is set). `run_state` 3 is TH_STATE_WAITING: a thread there is blocked in the kernel, and its `pc` names the wait trap (`mach_msg`, semaphore, kevent ...).
4. Round header line: `hakios-sample: round <r> pid <pid> threads <n>`.
5. The library must be harmless in other processes: if the process name is not the one it was inserted into, it still works the same (it is only inserted where `inject.conf` names it).

## Files touched
- `darwin/userland/sample_threads.c` (new).
- `darwin/userland/inj26.sh`: one build line, next to the `libhakios-console.dylib` line, so the library is rebuilt with the others.
- Build products (not in the repo): `~/a52-build/obj/libhakios-sample.dylib`, small-image tree `~/a52-build/rootfs/real-tree-log3` (a copy of `real-tree-log2` plus `lib/libhakios-sample.dylib` and one `etc/inject.conf` line `/hakios/lib/libhakios-sample.dylib SpringBoard`), image `~/a52-build/obj/hakios-root7.apfs`.

## Acceptance
A 16-minute run, `oem stop`, `oem log`: the log has `hakios-sample:` blocks for `SpringBoard` (at least the rounds at about 5, 7.5, 10 and 12.5 minutes of uptime), each with its threads. The main thread (the one whose frames end in `main` / `UIApplicationMain` / `_dyld_start`) shows a `pc` and frames. The status log then names what the main thread waits on: the wait trap, the caller chain, and the first frames outside the system libraries.

## Risks and rollback
- Suspending SpringBoard's threads for a few milliseconds every 150 s is harmless to the run; `thread_suspend` of a thread inside the kernel can leave it unreadable (the state read fails: print `state unavailable`, do not retry).
- A frame-pointer walk can stop early in functions without frames; the `pc`, `lr` and `x0..x3` are printed anyway.
- Rollback: remove the `inject.conf` line (small image only; the system image is untouched).

## Boot args and feature flags
`exec_env=SpringBoard:HAKIOS_SAMPLE_START=300` is optional (it overrides the default start); no kernel change.

## Steps needing explicit permission
Boot (allowed for M1), push. No image reinstall: only the 4 MiB small image changes.

## Data hygiene
No identity, firmware or keys in the library or the spec.

## Status log
- 2026-12-01: spec drafted.
- 2026-12-01: source written by the implementer (reviewed: the capture phase takes only Mach traps while threads are stopped; bounds checked). Build notes: the project scripts need bash (zsh breaks `BASH_SOURCE`); `env.sh` sourced from the space-free copy with `IOS` and `OBJ` set selects `xnu-clang` with the arm64 + pointer-authentication flags; the theos 16.5 SDK has no Mach headers, so this library is compiled against the Xcode iPhoneOS 27.2 SDK with the same flags (it needs only libSystem), then `pac_strip` and `ldid -S` as `inj26.sh` does. `mach_vm_read_overwrite` became `vm_read_overwrite` (no `mach_vm.h` on iOS).

## Revision 2 (2026-12-01): the sampler was silent in the Experiment 6 run
Evidence: with the system image `system26-m2` (27 missing-program jobs removed) the screen shows the migration, then black at 9.5 minutes, then the logo again; backboardd still never says "did finish launching"; SpringBoard logs only 20 lines (silent from 23:16:40 to 23:28:21) and the sampler printed no round at all, though it did in the previous run. The console log also shows `backboardd` repeating "kern_CopyProperty key : Brightness_Scale not found" 9536 times (about 1400 lines a minute from 23:26), which overwrites the log ring: only the last 7 minutes survive.
Working explanation (unverified): a SpringBoard thread is in an uninterruptible kernel wait, and `thread_suspend` on it never returns, so the capture never finishes and nothing is printed.
Changes (contract for the next build):
1. **Pre-pass without stopping any thread:** for each thread print at once `hakios-sample: r<round> pre <i> tid=0x.. run_state=<n> flags=0x.. suspend_count=<n> sleep_time=<n> cpu=<user_time>/<system_time>` from `THREAD_BASIC_INFO` and `THREAD_IDENTIFIER_INFO` (neither needs the thread stopped). `run_state` 4 is TH_STATE_UNINTERRUPTIBLE.
2. **Capture only stoppable threads:** skip (and say so in the pre line) any thread whose run_state is 4; before each `thread_suspend` write one line `hakios-sample: r<round> capturing <i> tid=0x..` so that if a call hangs, the last such line names the thread.
3. **Schedule:** defaults `HAKIOS_SAMPLE_START` 90 s, `HAKIOS_SAMPLE_EVERY` 60 s, up to 12 samples (the log ring keeps only the last minutes when something spams it, so frequent short samples survive better than a few late ones).
4. Keep the capture phase free of libc and dyld calls; the pre-pass prints between `thread_info` calls (nothing is stopped then, so printing is safe).
Acceptance: a run of 17 minutes returns pre lines for every round; a hung capture is attributed to a thread by the last "capturing" line; for stoppable threads the backtraces are as before.

## Result of the first working sample (2026-12-01) and Revision 3
With the setup and migration bypass (spec 021, stage 1: `hakios-root11.apfs`, `system26-m2`, 7-minute run) the sampler printed round 2 for SpringBoard (pid 31, 14 threads): the main thread (tid 0xd2, run state 3, waiting) is in `mach_msg2_trap` <- `mach_msg` <- `dispatch_mach_send_with_result_and_wait_for_reply` <- `xpc_connection_send_message_with_reply_sync` <- `Foundation+0x37e34`, a four-instruction wrapper (`pacibsp; stp x29,x30; mov x29,sp; bl xpc_connection_send_message_with_reply_sync; ldp; ret`, function at cache address 0x180b18e24, Foundation base 0x180ae1000). So SpringBoard's main thread waits in a synchronous NSXPC call. The frame-pointer walk ended at that wrapper, so the caller chain and the target service are not known. Of the 14 threads, 5 were in run state 1 (running), the rest 3 (waiting).
Revision 3 (contract for the next build):
1. **Stack scan.** In the capture phase, after the frame walk, also read up to 768 bytes at `sp` (one `vm_read_overwrite` of 768 bytes into a static array of 96 words; if it fails, retry with half the size down to 64 bytes) and store the words.
2. **Report.** After the frame lines of a thread, print `hakios-sample:   stack <k> 0x<word> <image basename>+0x<offset> <symbol>` for each stored word that `dladdr` resolves to an image, is 4-byte aligned and not equal to the previous printed word, at most 40 lines per thread. (Data pointers also resolve; they are filtered offline against the image's text size.)
3. **Registers.** Also print `x4..x7` and `lr` on the thread line (the `mach_msg2` arguments are in them) so the message and port can be traced.
4. Schedule: defaults `HAKIOS_SAMPLE_START` 60 s, `HAKIOS_SAMPLE_EVERY` 60 s, 12 samples.
Acceptance: the main thread's block has stack lines whose first resolved entries above the wrapper are SpringBoard / UIKit / Foundation addresses; the call chain from SpringBoard's code to the sync call can be read.
