# 035 — Framebuffer defaults for three and four online cores

Status: draft (2026-12-02). Supports M7a (spec 015) and the lag work of spec 032. Small change, one boot to verify.

## Objective
With `cpus=3` or `cpus=4` on the a52q the framebuffer driver puts a frame on the panel in 8 ms or less, not 15 ms.

## Bergamota reference and the iOS 26 difference
None: the driver is HakiOS' own (`MiniIOMobileFramebuffer.cpp`). Spec 034 reports a measured 14.96 ms a frame at `cpus=4`
with the multi-core defaults (bilinear filter, 4 scaler threads, scan sync, 60 Hz) and 6.9 ms with the cheap ones.
Scan sync does nothing here: the a52q has no panel readout counters.

## Current state
`fbTuneForCpus()` (`drivers/iokit/MiniIOMobileFramebuffer.cpp`) applies the cheap defaults (`gFilter 0`, `gThreads 1`,
`gScan 0`) when `processor_avail_count <= 2`, with `gRefreshHz` 10 for one core and 30 for two; three or more cores keep
the multi-core defaults. Measured at two cores: 9.56 ms against 20.7 ms (spec 032).

## Design
Raise the threshold from 2 to 4 cores: the cheap defaults apply for 1 to 4 online cores. `gRefreshHz`: 10 for one core,
30 for two, 60 for three or four. More than four cores keep the multi-core defaults (nothing measured there, and other
boards with seven cores were tuned with them). Explicit `fb_*` boot arguments still override. Update the comment above
the function with the measurement (cheap 6.9 ms against 14.96 ms at `cpus=4`, spec 034) and the reason for 4.

## Files touched
`drivers/iokit/MiniIOMobileFramebuffer.cpp` (the comment and `fbTuneForCpus()` only). No board data, no other file.

## Acceptance
Boot `cpus=4`, no `fb_*` arguments: the log line reads `4 online cpu(s): fb_filter 0 fb_threads 1 fb_scan 0 fb_hz 60`
and the driver's frame line reads 8000 us or less a frame. One boot with `cpus=2` is unchanged (30 Hz, about 9.5 ms).

## Risks and rollback
`fb_hz` 60 makes the presenter work twice as often for static screens; if `kernel_task` rises, `fb_hz=30` overrides it.
Rollback: revert the commit.

## Boot args and feature flags
None new.

## Steps needing explicit permission
Build and boot (allowed). No hardware write.

## Data hygiene
None.

## Status log
- 2026-12-02: spec drafted.
- 2026-12-02 (implemented by a small-model implementor from the brief; the orchestrator read the diff: it matches, one comment line rewrapped): `fbTuneForCpus()` now applies the cheap defaults up to four cores, `fb_hz` 10/30/60.
- 2026-12-02 (result, cpus=4, no fb_* arguments): the log line reads `4 online cpu(s): fb_filter 0 fb_threads 1 fb_scan 0 fb_hz 60` (acceptance met for the defaults). The driver's frame line read 10.7 to 11.6 ms a frame at 10 frames a second in the last samples: below the 14.96 ms of the multi-core defaults but not the 6.9 ms of spec 034, and the 8 ms acceptance is NOT met. Not known whether a swipe was going on during those samples. Open: `fb_small` (default on) binds the presenter to the slower cores, which on the a52q are the silver ones at 1516 MHz; `fb_small=0` is the next test, and the low frame count points at CoreAnimation's software rendering in backboardd as the real limit.
