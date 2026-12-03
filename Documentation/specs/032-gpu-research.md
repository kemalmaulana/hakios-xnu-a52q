# 032 — Why the a52q feels laggy, and the GPU (Adreno 618) options (research)

Status: research only, 2026-12-02. Nothing was built, booted or written to the phone for this spec.
Labels: **[repo]** verified from this repository or from a phone log of this project; **[public]** from a public
source (named); **[inferred]** reasoning, not checked. Paths under the build machine's home are written `~/...`.

## Summary
- Today no part of the iOS 27 render path touches a GPU. backboardd says `Failed to initialize Metal or OpenGLES
  contexts!`, and CoreAnimation's **software renderer** draws every frame into ordinary RAM. Our framebuffer stand-in
  then **scales each frame on the CPU** from 828x1792 to the 1080x2400 panel. That copy takes about 20.6 ms a frame.
- The cheapest win is to retune the framebuffer. With `fb_filter=0 fb_threads=1 fb_scan=0` the same copy took
  9.6 ms a frame (spec 025). The current boot gets the multi-core defaults, which cost about twice that.
- **The unknown with the largest possible effect is the CPU clock.** The a52q boots without `cpufreq`. On redwood,
  every core then sat at 300 MHz. Nobody has measured what UEFI leaves the a52q at.
- A real GPU path exists in this repo for the Adreno 642L (A635 tables, `gpu-a660` family). It is a complete stack:
  kernel bring-up, IOKit GPU service, Metal plug-in, and an AIR to ir3 compiler.
  - **Porting it to the A618 (a6xx gen1) is the only realistic GPU route.** It is weeks to months of work, not days.
  - It does **not** remove the CPU copy to the panel. On redwood that copy is the frame-rate ceiling. MDSS page flip
    with the hardware scaler (spec 015 step 2) is needed on both the CPU and the GPU paths.
- Reduce Transparency and Reduce Motion were measured on redwood and made **no measurable difference**. `fbscale=2`
  hangs Darwin 27 at the spinner. Rank both low.

## 1. What in the render path would use a GPU, and what happens now

| Stage | On a real iPhone | In our a52q boot today | Evidence |
| --- | --- | --- | --- |
| Metal device for the window server | AGX driver (`AGXMetalA13.bundle` for iPhone 11) over the AGX kernel driver | **none.** No AGX kernel service. `IOAcceleratorES` names our plug-in only with `metal=1`, and the a52q boots without `metal=1` and without `gpu=1` | [repo] `MiniIOMobileFramebuffer.cpp:2603-2760`. The cmdline in `~/a52-build/logs/cpu2.txt` has no `gpu=`/`metal=`. `board.dts` features are only `haptic-coindc`, `buttons-pmic` |
| CoreAnimation renderer in backboardd | Metal renderer (`CA::OGL::new_metal_context`) | **CA software renderer (CPU).** Log: `[WindowServer] Failed to initialize Metal or OpenGLES contexts!` | [repo] `cpu2.txt` line ~1084. `darwin26-boot.md` item 10 |
| What the software renderer leaves out | n/a | Liquid Glass, CASDF shapes, the large lock-screen clock. The Mercury poster (Metal) would be black, so the Stripe collections poster is forced | [repo] `darwin26-boot.md` items 8 and 10. `metal-plugin.md` line 3 |
| IOSurface (window server back buffers) | GPU-visible surfaces | `MiniIOSurface`. Two to three 828x1792 BGRA surfaces of 5,963,776 bytes in **cached** kernel memory (`IOBufferMemoryDescriptor`, default cache mode) with a CPU write-back for a GPU that is not there. Selectors 9 and 27 fail (`0xe00002c2`, `0xe00002f0`) without visible harm | [repo] `MiniIOSurface.cpp:219-252`. `cpu2.txt` lines ~1085-1113 |
| Display size iOS is told | the iPhone's | 828x1792 at scale 2 (iPhone 11 identity, needed for a known screen class) | [repo] `cpu2.txt`: `main display width 828 height 1792 ... scale 2` |
| IOMobileFramebuffer swap | DCP/display pipe flips to the surface; scaler in hardware | `MiniIOMobileFramebuffer` **copies and scales on the CPU** into the UEFI framebuffer at `fb-base 0x9C000000`. MDSS keeps scanning the UEFI buffer. There is no page flip and no TE vsync (spec 015 not done) | [repo] `MiniIOMobileFramebuffer.cpp:1078-1210`. `board.dts` `loader { fb-base }`. Spec 015 |
| Wait for GPU before showing | yes | trivially 0. No surface was ever named by a GPU submission | [repo] log `after 0 us waiting for the GPU`, `its last GPU submission 0 (0: none ever named it)` |
| Panel refresh model (`fb_scan`) | n/a | No readout counters are known for the a52q panel, so the model never locks. Log: `0 of them, 0 us for the next refresh` | [repo] log line. The counters are read in `adreno.c`'s display part for A660-family boards [inferred: none on a52q] |

Per-frame cost measured on the phone [repo, `cpu2.txt`]:

```
MiniIOMobileFramebuffer: 87 frames in 5012 ms (17 a second), 20749 us each in the driver, after 0 us waiting for the GPU ...
```

- The copy runs at 17 frames a second at 20.7 ms each. That is roughly 36% of one core in `kernel_task` while
  animating. The figure is approximate: "us each in the driver" is the presenter's wall time, and several scaler
  threads share it. The ~14% average for `kernel_task` is consistent with this: most seconds have few frames.
- The rest of the frame cost, 40-50% of a core, is backboardd: CoreAnimation compositing in software.

Software Metal on the device: **none in the image** [repo]. `~/a52-build/image-tree-umdflag/System/Library/Extensions`
holds `AGXMetalA13.bundle`, `AppleMetalGLRenderer.bundle`, the AGX counter bundles and our `HakiosMetal.bundle` link.
There is no `MTLSim*`, `AppleParavirtGPU` or other software Metal driver. A "Paravirtual device" appears only as the
`productName` our first-generation driver reported to MPS (`metal-glass.md`, pieces table). iOS 27 has no OpenGL ES
renderer left in CoreAnimation (`metal-plugin.md` line 3). The OSMesa/EAGL route that Bergamota uses on iOS 18 therefore
cannot help CoreAnimation here [repo + public: Bergamota README, "OpenGL ES over Mesa freedreno, then Metal"].

## 2. Software-side wins that need no GPU (ranked by expected gain per effort)

| # | Change | Expected gain | Effort | Hardware write? | Confidence |
| --- | --- | --- | --- | --- | --- |
| S1 | Framebuffer boot args: `fb_filter=0 fb_threads=1` (or 2) `fb_scan=0`, keep `fb_hz=30` | copy 20.7 → ~10 ms a frame (about half of `kernel_task`'s share); fewer threads fighting backboardd on 2 cores | minutes (cmdline only) | no (a normal boot) | high [repo: spec 025 measured 9615 us/frame with exactly these on one core] |
| S2 | Measure, then raise, the CPU clock (cpufreq for SM7125) | **unknown, possibly the largest.** On redwood, no `cpufreq` meant 300 MHz on every core. If the a52q's A76 runs well below its 2.3 GHz top, every number in this report scales | measure: hours. Enable: 1-3 days | measure: no. Enable: **yes** (a perf-state register write) | medium [repo: `darwin26-boot.md` item 9. Spec 016 says `cpufreq.c` is untested here. Sizes are inferred] |
| S3 | Skip rows that did not change (dirty bands) in the copy | static screens (lock screen with a ticking clock, a list at rest): copy → 1-3 ms. Full-screen animations: no gain | 2-4 days (driver code) | no | medium [inferred] |
| S4 | Cheaper scaler inner loop: NEON for the nearest-neighbour path and the bilinear path, 64-byte stores to the panel | 20-40% of the copy | 2-5 days | no | medium [inferred] |
| S5 | Check how the panel memory is mapped | if it is Device memory, a large copy gain (one bus access per word). If Normal non-cacheable/write-combined, nothing | 1 boot to check | no | low-medium [repo: patch 0002 maps the boot framebuffer write-combined under `defined(BCM2837)`. This kernel is built with `ARM64_BOARD_CONFIG_BCM2837` (`kernel/build.sh:252`), and `arch/arm64/include/pexpert/BCM2837.h:11` does `#define BCM2837`. `wimg_to_pte` gives Normal-NC only when `is_dram_addr(0x9C000000)` or inside `hakios_normal_nc_lo..hi`, otherwise Device. Which one applies on a52q is **not known**] |
| S6 | Window server / UIKit rate: try `dl_max=0` (UIKit's in-process animation link back to its own 20..30) and `fb_hz` 30 vs 24 | small CPU saving in SpringBoard and backboardd; the feel trades against it | minutes | no | medium [repo: `inject_sb.c:1165-1193`] |
| S7 | Scheduler placement: keep backboardd and the copy threads on the A76 cores (`bootcpu=7` is an A76; which core the second one is, is not logged) | large if the second core is an A55 and backboardd lands there | 1-2 days | no | medium [repo: `metal-plugin.md` "The small cores": `cpus=4` big-only gave 51.5 vs 47.8 fps on redwood] |
| S8 | CoreAnimation switches through `caenv=` (e.g. `CA_DISABLE_BACKDROP_CACHE`, `CA_DISABLE_FILTER_MERGING`, `CA_FORCE_DOUBLE_BUFFERING`) | unknown. These mostly concern the GPU renderer | minutes each | no | low [repo: `inject.c:2172-2190`, `inject26.c:898`. Effect inferred] |
| S9 | Reduce Transparency / Reduce Motion as defaults in the small image's preferences | **none measured** on redwood | 1 hour | no | high that it is small [repo: `darwin26-boot.md` item 9: "made no measurable difference"] |
| S10 | `fbscale=2` (fewer pixels) | not usable. Darwin 27 stays at the boot spinner. The phone already renders at @2x | n/a | n/a | [repo: `darwin26-boot.md` item 9] |

Notes on S1:
- **The multi-core defaults are on.** `fbTuneForCpus()` (`MiniIOMobileFramebuffer.cpp:734-762`) picks the cheap
  settings only when `processor_avail_count <= 1` when the framebuffer starts. With `cpus=2` the a52q gets bilinear
  filtering, 4 scaler threads on 2 cores, and the scan model with no counters behind it.
- Its `printf` line (`online cpu(s): fb_filter ...`) is **not in the saved log**. The values actually used are
  therefore inferred from the doubled per-frame time [inferred]. Making that line reach the log (an `IOLog`) is a
  one-line follow-up.
- `fb_filter=0` means nearest neighbour. On the 828 to 1080 scale it is visibly rougher on text than bilinear
  (comment at `:160-170`). Try `fb_filter=1 fb_threads=1 fb_scan=0` too, and compare.
- **Spec 031 says the defaults "must be relaxed with M3"**. The measured data says the opposite for 2 cores: they
  should be cheaper, not richer.

Notes on S3:
- **Where the comparison runs matters.** The comparison must be on the *source* surface (cached RAM). Reading the
  panel back is slow: `fb_diff=1` says so at `:502`.
- **Comparing is cheap.** One 828x1792 frame is 5.9 MB. A `memcmp` against the previous frame (or a per-band hash
  kept with the surface) costs far less than scaling it.
- **The bands must be in panel rows.** Changed rows map to a range of panel rows plus one row of bilinear spread.
- **The panel then keeps the rest from the frame before.** That is only safe while nothing else writes the panel
  memory (the console, `rec_*`, soft backlight redraw). Soft backlight dimming (`toPanel`) must force a full frame.

"Swap pointers instead of copy": not possible in software alone.
- The panel scans a fixed UEFI buffer.
- Pointing MDSS at the IOSurface instead needs MDSS source-pipe (SSPP) register writes and its scaler, because the
  surface is 828x1792 and the panel is 1080x2400. That is spec 015 step 2.
- Bergamota does exactly this on the MDP ("page flipping on the MDP. CPU rendering") [public: Bergamota README].
  Spec 026 row 43 [repo] records the same: Bergamota began with a CPU copy into panel memory, and from its patch
  0216 on it scans out directly with the MDP scaler. Our design is the CPU copy. Bergamota's patch series is
  therefore the reference implementation for this step.
- It would remove the copy completely (20 ms → ~0), which makes it the largest single CPU saving after the clock.
  It writes display registers, so it needs a yes and the clock offsets from spec 015.

## 3. Real GPU options for the Adreno 618

### What the repo already has (A660 family, redwood) [repo]

| Layer | File | State |
| --- | --- | --- |
| Kernel bring-up, step by step: clocks, GDSCs, RPMh lookups, GMU, SMMU, TZ zap, SQE | `drivers/board/adreno.c` (4420 lines), `adreno_profile.h` | works on A642L (redwood) and A642 (renoir). Gated by board feature `gpu-a660` and a `gpu { }` board section. a52q has neither |
| GPU service for user space (msm-shaped GEM/submit/fences through IOKit) | `drivers/iokit/BoardGPU.cpp` | works on redwood |
| Metal plug-in (`MTLDevice`, CA's subset) and Metal-to-a6xx command encoder | `components/metal/plugin/` (`HakiosMetalCA.m`, `render.cpp`, `texture.cpp`, `compute.cpp`, `command.cpp`) | works on redwood: lock screen at 60 fps, home pages 66-70 fps, glass drawn (`metal-plugin.md`, "State") |
| AIR → NIR → ir3 compiler (Mesa 25.0.7 + project front end) | `components/metal/plugin/src/compiler.cpp`, `tools/mesa/air` | QuartzCore 27.2: 39/39 vertex, 154/156 fragment, 8/54 kernels (the 46 left are tile shaders CA does not need without `supportsTileShaders`) |
| Chip hard-coding | `include/hakios-metal/a6xx.hpp:30` `kChipId = 0x06030500`. `:1413` `kGmemBytes = 512 KiB`. `kNumCcu`, CCU offsets. `c_api.cpp:235` `hakios_metal_chip_known` refuses any other chip | A635 only. `metal-plugin.md`: "refuses another chip by name rather than hang it" |

How Metal finds a driver [repo]:
- Metal reads `MetalPluginName` / `MetalPluginClassName` on the `IOAcceleratorES` service.
- It loads `/System/Library/Extensions/<name>.bundle`.
- The plug-in subclasses Metal's private base classes. The AGX userland ABI (AGXMetalA13 and the AGX kernel user
  client) is Apple-GPU specific and is not used or emulated.
- So "a replacement Metal driver" is exactly what `HakiosMetal` is. The port is about the chip below it, not the
  interface above it.

### What the A618 needs

| Item | A618 / SM7125 fact | Source |
| --- | --- | --- |
| Chip | rev 6.1.8 (chip id 0x06010800 [inferred from rev]). a6xx **gen1** in Mesa (with A615/A630): `num_ccu = 1`, one SP core. A635 (7c+ Gen 3) is **gen4**, `num_ccu = 2` | [public] Mesa `freedreno_devices.py` (22.0-era snapshot, via search). Linux `adreno_device.c` 6.1 |
| GMEM | 512 KiB, the same as the A635 | [public] Linux `adreno_device.c` 6.1 (`SZ_512K`) |
| Firmware | SQE `a630_sqe.fw`. GMU: Linux mainline names `a630_gmu.bin` for A618, and the phone's vendor tree has `a618_gmu.bin` and `a630_gmu.bin`. Zap `a615_zap.mdt` + `.b00-.b02`. All are present locally under `firmware/a52q/` (names only here; contents stay out of git) | [public] Linux 6.1 `adreno_device.c`. [repo] file names |
| Register blocks | GPU 0x5000000, GMU 0x506a000, GPU clock controller 0x5090000, the GPU's own SMMU (adreno-smmu) 0x5040000 | [public, from mainline `sc7180.dtsi` as recalled; **check before use**] |
| GDSCs | CX GDSC 0x106c and GX GDSC 0x100c in the GPU CC: the same offsets `adreno.c` uses for the A660 family | [inferred: sc7180 gpucc uses the same layout; check `gpucc-sc7180.c`] |
| Power | CX/GX/MX levels by RPMh. The GMU votes through its own RSC (`adreno.c` step 7 reads it). EL1 RPMh writes are accepted on this phone: the L7C vote answered "done" in 1045 us | [repo] spec 030 (touch L7C) |
| Secure world | GPU zap shader through TZ (PAS). Spec 027: the hypervisor (QHEE, inferred) traps the **apps** SMMU's global registers. Linux gives the adreno client an identity domain in the apps SMMU (`qcom_smmu_def_domain_type`). The GPU's own SMMU has `qcom,skip-init`-style firmware state | [repo] spec 027 Q1. [public] Linux `arm-smmu-qcom.c` |
| Upstream proof | A618 runs in mainline Linux and Mesa (sc7180 Chromebooks: freedreno/turnip). postmarketOS ships an SM7125 mainline kernel. **Whether its GPU runs with the phone TZ's zap on SM7125 was not confirmed.** pmOS dropped `a615_zap` for some SM7150 phones because it crashed them | [public] pmOS package `linux-postmarketos-qcom-sm7125` and pmaports history (search results) |
| Bergamota | Same gen1 family (A630). GPU is "working on" status, not done | [public] Bergamota README |

### Options, ranked

| Rank | Option | Gives | Effort (honest) | Main risks |
| --- | --- | --- | --- | --- |
| G1 | **MDSS page flip + MDSS scaler** (spec 015 step 2). Not a GPU, but required by every GPU option to pass redwood's ceiling | copy cost → ~0. Real vsync (TE). No tearing | 1-3 weeks | unknown dispcc clock offsets (spec 015). A wrong write blanks or hangs the display. Recoverable by reboot |
| G2 | **Port the redwood stack to the A618**, in this order: (a) kernel profile (board `gpu { }`, a gen1 gate in place of `gpu-a660`, register bases, GMU/HFI differences per Linux `a6xx_gmu.c`/`a6xx_hfi.c`, the A618's bus-bandwidth table); (b) the plug-in parameterised by chip (`kChipId`, `kNumCcu`, CCU/GMEM layout, gen1 vs gen4 register "magic" and features, all diffed against Mesa's freedreno/turnip for A618); (c) the ir3 compiler built for 0x06010800 (Mesa supports it; a config change) | glass drawn as designed. backboardd's CPU share falls sharply. Redwood went from 20 to 60-80 fps with the GPU [repo]. A618 has fewer units than the A642L, so expect less [inferred] | kernel to "a submit retires": 2-4 weeks. Plug-in gen1 audit until CA's lock screen draws: 3-6 weeks. Total **~2-3 months** with the phone in the loop [inferred from redwood's history in `metal-glass.md`/CHANGELOG] | TZ refuses the zap (GPU stuck in secure mode; no workaround short of the TZ). GMU firmware/HFI mismatch hangs the GMU. GPU hangs and resets. Heat (redwood's GPU reached 69 °C at 490 MHz). RAM taken by Mesa and the plug-in (spec 023: no jetsam). gen1 lacks some gen4 features the encoder may assume |
| G3 | Software Metal (the plug-in over llvmpipe/softpipe-style CPU execution) | correctness only (glass drawn). It already runs this way under QEMU on softpipe | 1-3 weeks to package for the phone | **slower** than CA's own software renderer on 2 cores (30 s first compiles under QEMU). Not a performance option |
| G4 | OpenGL ES (OSMesa/freedreno + EAGL shim, Bergamota's iOS 18 route) | nothing for CA on iOS 27 (no GL renderer) | n/a | n/a |
| G5 | Emulate AGX's userland ABI | none realistic | years | Apple-GPU ISA and firmware protocol |

## 4. Recommended order and first experiments

Every step that boots the phone needs the user's go for that boot (repo rule). Steps marked **HW WRITE** also write
hardware registers beyond what a normal boot does, and need their own explicit yes right before.

### Item 1 — Framebuffer retune (S1, S6, S7). No hardware write.
- **First experiment.** One boot with the current images and this cmdline change:
  `fb_filter=0 fb_threads=1 fb_scan=0 fb_hz=30` (the second run swaps in `fb_filter=1`). Keep `ktop=2`.
- **Acceptance (log).**
  - The periodic framebuffer line reads `<= 11000 us each in the driver`, against 20,749 now.
  - `ktop` shows `kernel_task` below ~8% at the lock screen and backboardd unchanged or lower.
  - Swiping the lock screen gives more frames a second than 17.
- **Follow-up (code, no hardware write).**
  - Make `fbTuneForCpus` log through `IOLog` so the chosen values are in the saved log.
  - Make the 2-core defaults the cheap ones.
  - Log which CPU number and kind (MIDR) the second core is.

### Item 2 — CPU clock (S2). Measure first (read-only), then **HW WRITE**.
- **First experiment (system registers only, no MMIO).**
  - On each online core, count cycles against the generic timer (`CNTVCT`): a PMU cycle-counter read over a fixed
    timer interval, printed once at boot.
  - If the hypervisor traps PMU access, time a known-length chain of dependent adds instead. The A76 does about one
    add per cycle.
  - Also log `MIDR_EL1`, to tell A76 from A55.
  - Only after its base is checked against mainline `sc7180.dtsi`, read (not write) the perf-state index of the
    cpufreq hardware block. Spec 030 shows that a read of an unmapped address resets this phone. `cpufreq.c`
    already has an OSM layout for SDM845..SM8250.
- **Acceptance.** A log line `cpuN: ~XXXX MHz` for both cores.
  - If the A76 is near 2.2-2.3 GHz, drop this item.
  - If it is low (for example 300-1000 MHz), go to the write.
- **Then (HW WRITE).** Add an a52q `cpufreq { }` section to `soc.dtsi` and set the big cluster's top row with
  `cpufreq=1`. Acceptance: the measured MHz near the top row; backboardd's share and the framebuffer's per-frame time
  both fall; no thermal reset in a 15-minute run.

### Item 3 — Copy reduction, then the display page flip (S3, S4; then G1).
- **First experiment (code, no hardware write).** Dirty-band skip in `MiniIOMobileFramebuffer::drawLayer`.
  - Compare each 16-row band of the source surface with the last frame shown.
  - Scale only the changed bands.
  - Force a full frame on soft-backlight changes and on layer or geometry change.
  - Add `skipped N of M bands` to the periodic line.
- **Acceptance.** At the idle lock screen, the per-frame driver time is under 3 ms and at least 80% of bands are
  skipped. During swipes there is no stale band on screen (`fastboot oem screenshot` during motion, compared by eye).
- **Then (HW WRITE).** Spec 015 step 1 (TE vsync, read-only), then step 2: SSPP source address and scaler pointed at
  the IOSurface, which removes the copy. Acceptance from spec 015: about 60 fps in the log, no tearing.

### Item 4 (after 1-3) — A618 GPU, read-only probe first (G2)
- **First experiment.** Run `adreno.c` steps 1-10 with an A618 profile. Behind a new flag, it stops before step 11.
  - Steps 1-2 read: the RPMh command database and the fuses.
  - Steps 3-6 **write** (HW WRITE): they switch the CX GDSC on and turn on the GMU and SMMU clocks.
  - Steps 7-10 read: the GMU's RSC, and the GPU SMMU's ID and context registers.
  - **Every register base is recalled, not verified.** Spec 030 showed that a read of a wrong address resets this
    phone, and reading GPU blocks before CX is on may hang. Even the read-only steps therefore need the user's yes
    and checked bases.
- **Acceptance (log).** `adreno:` lines that show:
  - `gfx.lvl`/`cx.lvl` found in cmd-db;
  - the gpucc registers answering;
  - the GPU SMMU's `IDR0/IDR1` layout matching 0x5040000's size;
  - the GMU's `hfi_version_info`.
- **Steps 11 and later need their own yes.** These are the TZ queries, the zap load, and the GMU/SQE firmware load.
  Only then follows the plug-in's gen1 port.

## Uncertainties (honest list)
- The `fbTuneForCpus` values actually used on the a52q are inferred, not logged.
- The CPU frequency on the a52q is not known at all.
- The memory type of the panel mapping (Normal-NC vs Device) is not known.
- The SM7125 register bases quoted here are from memory of mainline `sc7180.dtsi`. Check them before any write.
- The gen1/gen4 property differences come from an older Mesa snapshot. Current Mesa must be read before porting.
- Whether Samsung's TZ on this phone accepts the A615 zap from a non-Android kernel is unknown. It is the largest
  single risk of the GPU route.
- A618 throughput relative to the A642L is inferred, not measured.

## Sources
- Repo: `Documentation/metal-plugin.md`, `metal-glass.md`, `darwin26-boot.md` (items 8-10, 12-14), specs 015, 023,
  025, 026 (row 43: scan-out model), 027, 030, 031; MAINTAINERS "GPU AND METAL" (owner files and the
  `gpu-a660` key); `drivers/iokit/MiniIOMobileFramebuffer.cpp`, `MiniIOSurface.cpp`; `drivers/board/adreno.c`,
  `adreno_profile.h`, `cpufreq.c`; `components/metal/plugin/include/hakios-metal/a6xx.hpp`, `src/compiler.cpp`,
  `src/c_api.cpp`; `userland/userland/src/inject.c`, `inject26.c`, `inject_sb.c`;
  `kernel/patches/0002-platform-arm64.patch`; `kernel/build.sh`; phone log `~/a52-build/logs/cpu2.txt`.
- Public:
  - Bergamota README (github.com/ry-diffusion/bergamota).
  - Linux `drivers/gpu/drm/msm/adreno/adreno_device.c` (6.1, sources.debian.org).
  - Mesa `src/freedreno/common/freedreno_devices.py` (22.0-era snapshot, found by search).
  - postmarketOS `linux-postmarketos-qcom-sm7125` package and pmaports history (search results).
  - Linux `arm-smmu-qcom.c` (via spec 027).

## Status log
- 2026-12-02: research written. Nothing built, booted or written. Next: the user decides on Item 1's boot.
- 2026-12-02 (items 1 and 2 of spec 032 section 2; built, not booted): `MiniIOMobileFramebuffer.cpp` `fbTuneForCpus()` now applies the cheap defaults (`fb_filter 0, fb_threads 1, fb_scan 0`) when `processor_avail_count <= 2` (was 1): measured on the a52q with 2 online cores, 9.56 ms a frame in the driver against 20.7 ms with the multi-core defaults; 3 or more cores keep the multi-core defaults (not measured). Default `fb_hz` 10 with 1 core, 30 with 2. Boot arguments still override. Its line `MiniIOMobileFramebuffer: N online cpu(s): ...` now goes to the loader's log through `loader_log_line()` (printf alone only reached the kernel message buffer at that point of the boot). New `cpu_clock=1` (board/bench.c, helpers in psci_smp.c): 20 s after the drivers start, each online core's MIDR_EL1 (decoded), CNTFRQ_EL0 and an estimate of its clock from a timed loop of 200 million dependent adds (min and median of 3, preemption off), each other core reached by binding the thread to it; nothing written. Kernel `~/a52-build/obj/mach-clk.bcm2837` (includes psci_survey and the touch polling).
- 2026-12-02 (cpufreq plan step 1 read-only, step 2 built behind its own arguments; not booted): the a52q SoC file has `cpufreq { block = "osm"; domains = <0x18323000 0x18325800>; domain-cores = <6 2>; }` (stock tree qcom,cpucc@18321000 "qcom,clk-cpu-osm-atoll": osm_pwrcl_base 0x18323000 silver, osm_perfcl_base 0x18325800 gold; mainline sc7180.dtsi cpufreq@18323000 freq-domain0 cpu0-5, freq-domain1 cpu6-7). Both blocks are inside the UEFI's map ("APSS_ACTPM_WRAP" 0x18300000 + 0xB0000, a52qPkg MemoryMapLib.c). The board.dts still lists no "cpufreq-epss": the generic cpufreq path stays off. `osm_dump=1` (board/cpufreq.c, hakios_osm_init) reads per group enable +0x0, DCVS control +0xbc, the limits' vote +0x704, PERF_STATE +0x920 and the table (+0x110 frequency, +0x114 voltage, 32 bytes a row, 40 rows at most: Linux qcom-cpufreq-hw.c qcom_soc_data), decodes each row (MHz, mV, turbo) and checks the table (rising, 400-1100 mV, top <= 2.5 GHz gold / 2.0 GHz silver, hardware in charge). `osm_write=1` with `cpufreq=1` and `osm_dump=1` writes the gold group's PERF_STATE to its top non-turbo row (`osm_domains=all`: silver too), said first, read back after 50 ms; refused unless the table looked sane. LMh blocks not read. Kernel `~/a52-build/obj/mach-osm.bcm2837`. Measured before: cores 6 and 7 (Kryo 4XX Gold) about 652 MHz.
- 2026-12-02 (OSM raise made the a52q default; built, not booted): the gold write worked on the phone (652 -> 2303 MHz, lasting, no reset), so `hakios_osm_init()` now runs without any boot argument on a board whose SoC file has an OSM `cpufreq { }` (only the a52q): both tables read and checked (first, last and in-force rows said; `osm_dump=1`: every row), the gold group's PERF_STATE set to its top non-turbo row once its table reads sane, read back 50 ms later. `osm=0` reads and writes nothing; `osm_write=0` reads only; `osm_domains=all` adds silver. `cpufreq=1` is no longer needed for it (the old `osm_dump=1 osm_write=1 cpufreq=1` still does the same). Boards without such a section: nothing. Kernel `~/a52-build/obj/mach-osm2.bcm2837`.
- 2026-12-03: clocks (item 2 of the recommended order): both OSM groups now rise by default on the a52q (gold 652 -> 2303 MHz, silver 1516 -> 1803 MHz, measured with `cpu_clock=1`). The framebuffer at `cpus=4` costs 9.4 to 12.1 ms a frame in the driver at an idle 10 frames a second; the swipe test under load is still open (the last runs registered no touches in the window).
