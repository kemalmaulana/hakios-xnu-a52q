# 015 — Display quality: MDSS page flip and panel clocks

Status: draft (2026-11-30). Milestone M7a in the a52q roadmap (parity weight 3). The cheap path (keep the UEFI framebuffer, scale and vsync from the panel) is the first step; the MDSS driver is the full path.

## Objective
Smooth scrolling: no tearing, about 60 frames per second in the log, with the UI rendered at 3x and scaled to the panel.

## Bergamota reference and the iOS 26 difference
Bergamota patch 0096 (`beryllium-mdp-probe-page-flip`) programs the SDM845 MDP/DPU source pipes (VIG/DMA, CTL_FLUSH) to flip pages, with vsync and scaled display (0090, 0091). Its panel is 1080x2246 at @3x. The A52 SM7125 uses the MDSS block (not the SDM845 MDP), so the register layout differs.

## Current state (file and line references)
- `drivers/iokit/MiniIOMobileFramebuffer.cpp`: a software copy to the UEFI framebuffer at `fb-base=0x9C000000`, with a timer as vsync.
- `arch/arm64/boot/dts/a52q/soc.dtsi`: the display clock offsets (`dispcc`, `gcc`) are marked "TO FILL IN".
- `drivers/board/backlight.c`: software dimming only.

## Design
Step 1 (cheap, now): keep the UEFI framebuffer. Render at 3x and scale in software. Use the panel's TE (tearing-effect) GPIO for vsync, instead of the timer.
Step 2 (full, later): an MDSS source-pipe page-flip driver: clocks from the device tree, source pipe programming, CTL flush, vsync from the panel.

## Files touched
- `drivers/iokit/MiniIOMobileFramebuffer.cpp` (step 1: TE vsync; step 2: MDSS path)
- `drivers/board/mdss.c` (new, step 2)
- `arch/arm64/boot/dts/a52q/soc.dtsi` (clock offsets, to fill in)

## Acceptance (observed on the phone or in the log; no tests)
- The log reports frame timing near 16 ms.
- Scrolling shows no tearing on the phone.

## Risks and rollback
- Clock offsets are unknown; a wrong write to clock registers can hang the display. Step 2 waits until the offsets are confirmed.
- Rollback: step 1 is the current behaviour with a different vsync source.

## Boot args and feature flags
None new for step 1.

## Steps needing explicit permission
Build, boot, push.

## Data hygiene
Panel and clock data are from the user's device tree, not committed.

## Status log
- 2026-11-30: spec drafted; step 1 first.
