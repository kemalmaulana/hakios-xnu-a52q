# 034 — hakios-metal (the Metal driver stack) and what it would take on the a52q's Adreno 618 (research)

Status: research only, 2026-12-02. Nothing was built, booted, tested or written to the phone for this spec.
Labels: **[repo]** verified in this repository or a surviving phone log of this project; **[public]** read from a
public source today (named); **[inferred]** reasoning, not checked. Home-directory paths are written `~/...`.
Read first: spec 032 (GPU research). This spec adds the upstream project, the A618 deltas and corrections to 032.

## Summary
- **"The GPU is not running well" has a plain answer: no GPU runs on the a52q at all.** CoreAnimation's software
  renderer draws every frame in backboardd. Our framebuffer driver then scales each frame on the CPU into the panel.
  What feels like "GPU lag" is CPU cost. The exact causes are in section 2.4.
- The newest log has a cheap, measured fix that needs no hardware write. With `cpus=4`, the framebuffer falls back to
  its multi-core defaults: 14.96 ms a frame. The cheap defaults on 2 cores took 6.9 ms (section 4, item R1).
- hakios-metal is a working Metal driver, but **for one chip only**: Adreno 642L / A635, chip 0x06030500. The
  standalone GitHub repo has been frozen since 2026-11-05 and points to the kernel repo. Our `components/metal` is
  identical to upstream `common` as of 2026-11-22. Upstream has moved on since then: 49 commits, about 12 of them
  Metal or GPU.
- On the A618, the Metal side is a small, well-defined constant port. Mesa puts the A618 in `a6xx_base + a6xx_gen1`,
  which is closer to the A635 than the A610 that a contributor already ported. The kernel side is the real work. The
  A618 has a legacy GMU (raw firmware, HFI v1, manual SPTPRAC), a different RSCC placement, different clocks, the
  GMEM at 0x100000, a 0x10000-byte GPU SMMU, and the `a615_zap` image. `adreno.c` is written for the A660 family
  only. Estimate: **6-10 weeks** with the phone in the loop, gated by whether Samsung's TZ loads the zap.

## 1. What hakios-metal is

### 1.1 The standalone repository (github.com/oosexgang/hakios-metal) [public, read with `gh api` today]
| Item | Fact |
| --- | --- |
| State | Description: "Moved into the kernel". Last push 2026-11-05 (`d36f329e Moved: ...`, README only). One branch (`main`), no tags, no releases. **0 issues and 0 PRs ever.** MIT license, 41 stars, 17 forks. Commits from 2026-10-20 (`air: the suite runs on the Adreno`), about 200 or more |
| README | Says the code now lives at `hakios-xnu-kernel/hakios-metal`. **That path is 404 today.** The code is at `components/metal` on the kernel repo's `common` branch |
| Layout | `include/hakios-metal/` (`pm4.hpp`, `a6xx.hpp` 374 KB of registers under Mesa's names, `gpu.hpp`, `command.hpp`, `compute.hpp`, `render.hpp`, `texture.hpp`, `compiler.hpp`, `metallib.hpp`, `hakios_metal.h` C API, `fake_gpu.hpp`); `src/` (C++ core, `iokit_transport.cpp`); `plugin/HakiosMetal.m` (the iOS 16 plug-in); `tests/` (fake-GPU tests, about 100 AIR/bitcode fixtures); `tools/` (`probe.cpp` on-device probe, `check-a6xx.py`, `sweep.cpp`, `ir3-kernel`, `mesa/ir3-dump.patch`, `kernels/*.ll`); `window-server/` (docs `metal-plan.md`, `reference/metal.md`, `metal-measurements.md`; the kernel driver copies `drivers/gpu/hakios.adreno.c` and `hakios.gpu.cpp`; Mesa AIR front end and patches; Turnip/metal2vulkan patches) |
| Build (theirs) | `make ios [MESA=1]` with the cross toolchain of the kernel tree. Their fake-GPU test targets exist, but this project does not run tests (rule) |
| GPUs | "the phone's Adreno GPU (an Adreno 7c+ Gen 3, chip id 0x06030500)". `window-server/drivers/gpu/conf`: "the Adreno 642L of the SC7280". Reference doc: "No other Adreno has run either path" |
| Results (theirs, POCO X5 Pro 5G) | hakios-metal path: page swipes 100-104 fps at full resolution, 107-118 at `fbscale=2`. metal2vulkan (Turnip) path: 50-57. "120 frames a second has not been reached" |

### 1.2 How it plugs into iOS [repo: `Documentation/metal-plugin.md`, `MiniIOMobileFramebuffer.cpp:2624-2730`; public: `reference/metal.md`]
- **Discovery.** Metal reads `MetalPluginName` and `MetalPluginClassName` from the `IOAcceleratorES` service. We set
  them to `HakiosMetal` and `HakiosMetalDevice`, only with `metal=1`. Metal then loads
  `/System/Library/Extensions/HakiosMetal.bundle`. AGX (`AGXMetalA13`, the AGX user client) is neither used nor
  emulated. The plug-in subclasses Metal's private base classes. Only the window server sees the device by default.
- **Kernel service `HakiosGPU`** (`drivers/iokit/BoardGPU.cpp` here). It speaks Linux msm DRM requests by number:
  GET_PARAM (chip id, GMEM), GEM, submit, fences. It adds two requests of its own:
  - `0x7e`: an IOSurface's memory as a GPU buffer, found by surface ID;
  - `0x7d`: userptr, the caller's own pages.
  - The CPU cache is cleaned at each submission that names a surface.
- **Display interplay.** The window server's frame is an IOSurface (`MiniIOSurface`). The GPU draws into it through
  `0x7e`. `MiniIOMobileFramebuffer` waits for that surface's last GPU fence, then copies the frame to the panel, or
  flips it on upstream (1.4).
- **Compiler.** Apple's AIR (LLVM bitcode in `.metallib`) goes to NIR through the project's front end
  (`tools/mesa/air`), then to ir3 through Mesa 25.0.7, inside the process at pipeline creation. Compiled stages are
  cached on disk.
- **Encoder.** Metal's command model is turned into a6xx PM4 directly: turnip's register order, fd6 as second witness.
  It covers sysmem and GMEM (binned) passes, blits through CP and the 2D engine, and compute.

### 1.3 Relation to our copy [repo, public]
- The local `components/metal` tree is `43c182b6`, equal to upstream `common` at `62e09f85` (2026-11-22).
  `git log 62e09f85..HEAD` shows no local commit touching `components/metal`, `adreno.c` or `BoardGPU.cpp`.
- Upstream `common` today: 49 commits ahead (compare API). The Metal and GPU ones include:
  - `8aa0667c`: frames shown by address, Maps' passes in GMEM, GPU state cached per pass;
  - `0cd34060` and `044aa095`: static groups, then turned off because "the command processor loses draws with them";
  - `a84c96de`: widgets on the GPU;
  - `a1818701`: iOS 27 IOSurface values;
  - `22e6af71`: one plane of a surface as a texture;
  - `46dae65a` and `09c12530`: lifetime fixes;
  - `adreno.c` +191 lines: a bus-hang watchdog (`THE BUS HUNG`), `gpu_fair_ms`, `kern.hakios.gpu_memory`, and a
    read-only display-pipe probe.
- So: **ours is older than upstream, and the standalone repo is older than both.** Nothing in either supports a
  chip other than the A635.
- Out of tree, unmerged: PR #62 on the kernel repo (open, by a contributor) and the fork branch
  `pr/10-adreno-610` (`d5bf9b9d`). They add `HAKIOS_CHIP_A610` (`make ios CHIP=a610`), which `#if`s a second set of
  chip constants, gates the gen4-only compute registers on `kHasLpac`, and adds `kGmemBase`. The author says it ran
  on a Redmi Note 13 4G "with another kernel", not on HakiOS. **It is the best template for an A618 build switch.**
  Its values are not ours: the A610 is `gen1_low`, the A618 is not.

### 1.4 Upstream problems relevant to us [public]
The upstream issue tracker has 0 issues. In the kernel repo:
- PR #62: GMEM bins laid from the wrong origin (draws missing near tile edges), and a VSC overflow word read at a fixed
  32 pipes.
- Issue #40: apps stuck at 60 Hz without `CA_HEARTBEAT_RATE`.
- Commit `044aa095`: static draw-state groups lose draws.
- Known gaps listed in `reference/metal.md`:
  - 8-14 ms waits on GPU fences while a finger drags (cause not found);
  - the wallpaper must be frozen to reach 92 fps (50 fps without);
  - tearing with a single panel buffer;
  - "No other Adreno has run either path".

Keyword searches for `618`, `SM7125` and `sc7180` found nothing. `a6xx` matched only #62, #64 and #61. The other
results (lag, glass) were elided in my output and are not claimed.

## 2. Running it on the a52q's Adreno 618

### 2.1 The a52q's GPU facts [device package, local: stock tree `arch/arm64/boot/dts/a52q/uefi/.../a52q.dts`; public: mainline Linux]
| Item | a52q value | Redwood (what the code assumes) |
| --- | --- | --- |
| Chip | `qcom,chipid = <0x6010800>`, A618, Linux family `ADRENO_6XX_GEN1` | 0x06030500, A635, gen4 |
| 3D core | 0x5000000, size 0x40000; cx_misc 0x509e000; cx_dbgc 0x5061000 | 0x3d00000 |
| GMU | 0x506a000, size **0x31000**; PDC cfg 0xb290000, PDC seq 0xb490000; GMU clock 200 MHz | 0x3d6a000, `adreno.c` maps **0x34000** |
| RSCC | inside the GMU block at +0x23000 (Linux `a6xx_gmu.c`: `gmu->rscc = gmu->mmio + 0x23000` for pre-650) | its own block at 0x3de0000 |
| GPU SMMU | `arm,smmu-kgsl@5040000`, size **0x10000** (`qcom,dynamic`, 3-level tables) | 0x3da0000, `adreno.c` maps **0x20000** |
| GPU clock controller | 0x5090000 (`qcom,atoll-gpucc`); CX GDSC +0x106c, GX GDSC +0x100c (same offsets as `adreno.c`) | 0x3d90000 |
| GPU frequencies | bin 0: 825, 800, 650, 565, 430, 355, 267 MHz, initial level 267 MHz. Speed-bin fuse: the node's `qcom,gpu-speed-bin` (a qfprom word) | 315/450/550 |
| GMEM | 512 KiB (Linux `a6xx_catalog.c`); **GMEM base 0x100000** (`adreno_gpu.c`: below `6XX_GEN3` the answer is 0x100000; `a6xx_gpu.c` writes `UCHE_GMEM_RANGE_MIN` = 1 MB for non-650 chips) | 512 KiB at base 0 |
| Firmware | SQE `a630_sqe.fw`; GMU `a630_gmu.bin` (Linux) or the vendor's `a618_gmu.bin`, 32 KB; zap `a615_zap` (`qcom,kgsl-hyp`, PAS id 13). All present locally: `firmware/a52q/fw/gpu/` holds the SQE and GMU; the `a615_zap` set is under `phone-fw/firmware_mnt-image/` (as spec 032 said). The `fw/` README's "missing" refers to an `a618_zap`, which this phone does not use. Names only; contents stay out of git | `a660_sqe.fw`, `a660_gmu.bin`, `a660_zap.*` |
| GMU quirks | `qcom,gpu-quirk-hfi-use-reg`, `qcom,gpu-quirk-secvid-set-once` | none |

### 2.2 Metal side (`components/metal/plugin`): what is chip-specific [repo; values from Mesa 25.0.7 `freedreno_devices.py`, fetched]
The A618 row in Mesa is `GPUId(615/616/618/619)`, built from `[a6xx_base, a6xx_gen1]`.
- **Change:**
  - `kChipId` 0x06030500 → 0x06010800. Mesa's 0x060108ff wildcard row matches it [inferred from the A610 branch's
    note on `dev_id_compare`].
  - `kHasLpac` true → **false**. The gen4-only writes `SP_CS_CNTL_0/1` and `HLSQ_CS_CTRL_REG1` must be gated. The A610
    branch's `hlsqCopies = kHasLpac` does that.
  - `kInstrCacheSize` 127 → **64**. Keeping 127 preloads past the cache; Mesa notes that 128 hangs.
  - `kFibersPerSp` 4096 → 2048. **There is a second, hard-coded copy at `src/command.cpp:700`.**
  - `kNumSpCores` and `kNumCcu` 2 → 1.
  - `kTileAlignH` 16 → **32**.
  - The magic registers: `TPL1_DBG_ECO_CNTL` 0x00108000, `GRAS_DBG_ECO_CNTL` 0x880, `SP_CHICKEN_BITS` 0x430,
    `UCHE_CLIENT_PF` 4, `PC_POWER_CNTL` 0, `HLSQ_DBG_ECO_CNTL` 0x80000, `RB_UNKNOWN_8E01` 1, `VPC_DBG_ECO_CNTL` 0,
    `SP_DBG_ECO_CNTL` 0, `UCHE_UNKNOWN_0E12` 1. `PC_MODE_CNTL` 0x1f and `RB_DBG_ECO_CNTL` 0x04100000 are unchanged.
  - **`kGmemBase` = 0x100000.** `render.cpp:679` assumes "0 on this chip". The GMEM-relative addresses, the
    framebuffer fetch in a tile, and the kernel's `MSM_PARAM_GMEM_BASE` answer and `UCHE_GMEM_RANGE_MIN/MAX` must all
    agree.
  - `kGmemCcuColorOffset` is derived and follows from the above (`a6xx.hpp:4095`). The `static_assert(... ==
    0x3c400000)` must become per-chip.
  - Also check: `reg_size_vec4` 96 against gen4's 64, and the gen1 quirks `indirect_draw_wfm_quirk` and
    `depth_bounds_require_depth_test_quirk` (the encoder does not branch on them today [inferred]).
- **Same as the A635 (nothing to do):** double threadsize, GMEM fast clear, FS texture prefetch, 64 KiB sysmem CCU
  caches, QUARTER colour-cache fraction, 32 VSC pipes, 32 KiB compute shared memory, wave granularity 2, tile maximum
  1024x1008, GMEM 512 KiB.
- **Compiler:** `compiler.cpp:83` passes `kChipId` to ir3, and the refusal strings name 0x06030500. Mesa has an A618
  backend, so this is a constant change. The stage cache key must include the chip; upstream keys it "by what the
  compiler is" (`67ea8769`).
- **Gate:** `hakios_metal_chip_known()` (`c_api.cpp:235`) accepts 0 or `kChipId`. **Hazard [repo]:**
  `adreno.c:3208` makes the kernel answer `GPU_CHIP_ID` 0x06030500 when no profile exists, so a mis-set board could
  pass the A635 tables to an A618. The A618 port must make the kernel answer the real `qcom,chipid` and nothing else.

### 2.3 Kernel side (`drivers/board/adreno.c` 4420 lines, `adreno_profile.h`, `BoardGPU.cpp`) [repo + public]
- **Gating.**
  - Profiles exist only with board feature `gpu-a660` and a `gpu { }` section (`adreno_profile.h:43`).
  - The SoC file needs an `adreno { }` block with `gpu`, `gmu`, `gpucc`, `cx-misc`, `rscc`, `smmu`, `pdc` and
    `qfprom`.
  - **The a52q has neither** (`board.dts` features are `haptic-coindc` and `buttons-pmic`; `soc.dtsi` has no
    `adreno`).
  - A new family gate (gen1/legacy GMU) is needed, not a second A660 profile.
- **Hard-coded A660-family facts to parameterise:**
  - the firmware names `a660_gmu.bin`, `a660_sqe.fw`, `a660_zap.mdt` (`adreno.c:1652, 4207`; comments 36-45);
  - `GMU_DTCM_ADDRESS` 0x10004000, "the 650 family's" (`:1617`);
  - the block-format GMU firmware parser (`:1692-1750`);
  - the block sizes: GMU 0x34000 vs 0x31000, SMMU 0x20000 vs 0x10000, RSCC as a separate block;
  - `adreno642_gmu_chip_id()`. Linux encodes the GMU chip id as `chip & 0xffff0000 | (chip << 4 & 0xf000) |
    (chip << 8 & 0x0f00)` (`a6xx_gmu.c:1028-1030`), and the A642 variant also moves a nibble to bits 31:28. The
    a630-family path must be read before reuse.
- **The legacy GMU (Linux `a6xx_gmu.c`, read today):**
  - pre-650 GMU firmware is written raw into the ITCM, refused above 0x8000 bytes (`:900-908`);
  - a630 family is "HFI v1, has sptprac" (`:2430-2431`): HFI v1 messages and manual SPTPRAC power control, not the
    v2 sequence step 16-17 speaks;
  - no icache/dcache allocation, only a 16 KiB debug region.
- **Clocks.** Mainline `gpucc-sc7180.c` has PLL1 at 0x100, GMU RCG 0x1120, `cx_gmu` 0x1098, `cxo` 0x109c,
  `cxo_aon` 0x1004, `crc_ahb` 0x107c, `cx_snoc_dvm` 0x108c, GDSCs 0x106c/0x100c, `hw_ctrl` 0x1540. **It has no
  `GPUCC_AHB_CBCR` 0x1078 and no `HUB_*` clocks (0x1170-0x1204), which `adreno.c` turns on.** Whether those offsets
  exist on SM7125 is unknown, so treat them as reset hazards. GCC offsets (`0x71004` etc.) and the debug-mux values
  were **not** checked against `gcc-sc7180.c`.
- **The 3D core's static registers (step 20)** [repo + public]. `adreno.c` writes a short A635 set:
  - UCHE trap and write-through ranges (`:2672-2675`);
  - `PC_DBG_ECO_CNTL` from the profile's `primitive_fifo`, default 0x00200000 (`:2681`).
  It writes no hardware clock-gating table and no CP protect table; it only reads `RBBM_CLOCK_CNTL`.
  For the A618, Linux's catalog entry gives:
  - `a615_hwcg` and `a630_protect`;
  - `gmu_cgc_mode` 0x222;
  - `prim_fifo_threshold` 0x00180000;
  - the quirks `CACHED_COHERENT` and `4GB_VA`;
  - `UCHE_GMEM_RANGE_MIN/MAX` = 1 MB .. 1 MB + 512 KiB - 1, which the A635 path never writes.
  A wrong FIFO value or a missing GMEM range is a hang risk at G8 and G9 [inferred]. Clock gating left off costs power,
  not correctness [inferred].
- **Zap segments.** `adreno.c` loads `a660_zap.mdt` plus the single segment `.b02` (`:2550, 2592`). The `a615_zap`
  set has `.b00`-`.b02`. Which segment is loadable must be read from the `.mdt` program headers, not assumed
  [inferred].
- **Power.** CX/GX/MX through RPMh: cmd-db is known on the a52q (spec 030 L7C vote: "done" in 1045 us). The GPU's own
  votes go through the GMU's RSC/PDC, at different addresses as above.
- **Secure world.** Steps 11/12/19 ask TZ for PAS 13 (`a615_zap`). The vendor DT names it, so Samsung's TZ knows the
  image. Whether it accepts the request from our EL1 is the largest unknown (spec 032). Spec 027: the hypervisor traps
  the apps SMMU's global registers; the GPU's own SMMU at 0x5040000 is separate and was never read.
- **What is generic already:**
  - the step framework (announce, read before write, `adreno=N`, `adreno_only`, `adreno_skip`, `adreno_pause`);
  - the GDSC offsets;
  - the CP ring and PM4 submission and the fences;
  - `BoardGPU.cpp`'s msm-shaped interface (GEM, submit, IOSurface 0x7e, userptr 0x7d);
  - the SMMU v2 page-table code. **Its context-bank offset must come from `IDR1`, not from redwood's 0x20000.**
- **No chip-ID register.** `adreno.c`'s own header says there is no register that holds the chip ID. The
  read-only identification is the speed-bin fuse, the cmd-db names and the gpucc state.
- **Correction to spec 032:** it calls step 10 a read. `adreno.c` step 10 *writes* two words into GMU memory and reads
  them back.

### 2.4 Why the current a52q build "is not running well", concretely [repo; logs]
The logs under `~/a52-build/logs` were not all cleaned. `c4full.txt`, `fast1.txt`, `fb2.txt`, `cpu2.txt` and others
survive; they are cited by name only.
1. **No GPU in the path.** Every surviving log has backboardd's `[WindowServer] Failed to initialize Metal or OpenGLES
   contexts!`.
   - No boot passes `gpu=` or `metal=`.
   - Even with them, `adreno_profile_for_board()` returns NULL on the a52q, and the plug-in would have no device.
   - The framebuffer line says `after 0 us waiting for the GPU` (1 us in `c4full`).
   - Liquid Glass, CASDF shapes and the large clock are therefore missing or approximated (`metal-plugin.md`).
2. **CA's software renderer** costs 40-50% of a core in backboardd while animating (spec 032). In `c4full`,
   backboardd used +1536 ms per 5 s block.
3. **The CPU copy to the panel.**
   - `c4full.txt` (`cpus=4`): `4 online cpu(s): fb_filter 1 fb_threads 4 fb_scan 1 fb_hz 60`, then `189 frames in
     5073 ms (37 a second), 14960 us each`. `fbTuneForCpus()` keeps the cheap defaults only up to 2 cores. With 4
     cores it returns to bilinear filtering, 4 threads and scan sync. Scan sync does nothing here: the a52q has no
     panel readout counters (`0 of them, 0 us for the next refresh`).
   - `fast1.txt` (2 cores, raised clock, cheap defaults): `6921 us each`.
   - `fb2.txt` (before the clock raise): `9555 us each` at 10 fps.
4. **Scheduling.** With `cpus=4`, two A55 cores (1516 MHz) join the two A76 cores (2303 MHz). This XNU runs without
   AMP awareness, so backboardd lands on an A55 as often as on an A76. Upstream measured 46 against 69 fps for this on
   redwood (`17101b57`) [inferred to apply here].

## 3. Staged plan for the A618 (each phone step needs the user's go for that boot)

Hazard reminder [repo, spec 030]: a read of an address with nothing behind it reset this phone, and a read of a block
whose clock is off hangs the bus (upstream `adreno.c` comment, `202436-run.log`). No GPU or GMU register may be read
before CX is on.
- **Today**, `adreno=` or `gpu=1` on the a52q does nothing. `adreno.c:4247-4250` refuses when the board has no
  `adreno { }` block, so no address 0 is mapped [repo].
- That guard goes away as soon as G0 adds the block. From then on every `adreno=N` boot is a deliberate step.

**Prerequisite P0** (code, no hardware write): port upstream's `THE BUS HUNG` watchdog (`adreno.c`
+191 lines) so a hang is named in the log before the reset.

| Step | What | Writes hardware? | Acceptance (log) | Effort |
| --- | --- | --- | --- | --- |
| G0 | Desk work: an `adreno { }` block for sm7125 from the stock DT (2.1); a gen1 family gate; every `GPUCC_`/`GCC_` define diffed against mainline `gpucc-sc7180.c`/`gcc-sc7180.c`; block sizes 0x31000/0x10000; RSCC = GMU+0x23000; firmware names from the profile | no | builds; no line changes on a boot without `adreno=` | 2-3 days |
| G1 | `adreno=2`: step 1 (GCC GPU clock branches at offsets checked against `gcc-sc7180.c`, cmd-db names `gfx.lvl`/`cx.lvl`/`mx.lvl`), step 2 (qfprom speed-bin word) | no writes, but **the first qfprom read on this phone** and GCC offsets not yet checked [inferred safe]: needs a yes | `adreno: 1: ... gfx.lvl at ...`; a speed bin that names a `qcom,gpu-pwrlevels-N` | 1 day + 1 boot |
| G2 | `adreno_only=3`: read gpucc 0x5090000 as the UEFI left it (GDSCRs 0x106c/0x100c, only the clocks mainline lists) | no, but **first MMIO in the GPU's area**: needs a yes | `cx_gdscr = ...` lines; no `THE BUS HUNG` | 1 boot |
| G3 | steps 4-5: CX GDSC on, GMU/AHB/CXO clocks on, frequency counter | **YES** (CX power, clocks) | `cx_gdscr` bit 31 set; GMU clock measured near 200 MHz | 2-3 days |
| G4 | steps 6-9 with CX on: GMU registers (a counter that counts, `hfi_version_info`), RSCC at +0x23000, GPU SMMU `IDR0/1/2` (size must agree with 0x10000), context banks | no (reads, after G3) | SMMU `IDR1` page size and number of banks fit 0x10000; GMU counter advances | 1-2 days |
| G5 | step 10: two words into GMU DTCM and back (legacy addresses) | **YES** (GMU memory) | words read back equal | 1 boot |
| G6 | steps 11-12: TZ calls that pass no memory, then PAS 13 init with the `a615_zap.mdt` header | **YES** (TZ state; reversible) | TZ answers "supported" and authenticates PAS 13. **If it refuses, stop: no GPU route** | 2-4 days |
| G7 | steps 13-17 in legacy form: SMMU context for the GMU, raw ITCM firmware load (`a618_gmu.bin` or `a630_gmu.bin`), SPTPRAC, RPMh/PDC, HFI v1, GX on | **YES** (GMU, RPMh votes, GX power) | GMU `fw_init_result` 0xbabeface; HFI v1 init acknowledged; GX GDSC on | 2-3 weeks |
| G8 | steps 18-21: CP ring, `a630_sqe.fw`, zap load, out of secure mode, one `CP_MEM_WRITE` | **YES** | the word lands; fence retires | 1 week |
| G9 | `HakiosGPU` with the real chip id and GMEM base 0x100000; plug-in built with an A618 switch (2.2); first a compute fill, then CA's lock screen with `gpu=1 metal=1` | yes (normal GPU use) | `HakiosMetal[backboardd ...]` lines, no `refused:` storm; framebuffer line shows non-zero `waiting for the GPU` | 2-4 weeks |

Risk of resets: steps G2-G8 can reset or hang the phone; that is recoverable by reboot. The GMU or TZ may also leave
the GPU in a state that only a cold boot clears [inferred]. Heat: the A618's top bins (800/825 MHz) are not to be
used before a thermal reading exists. Start at 267-430 MHz.
**Total estimate: 6-10 weeks**, and the whole route can fail at G6.

**Recommended first GPU experiment:** G0 then G1 (no hardware write). Then G2 with the watchdog in place and the
user's yes. It answers "does the gpucc at 0x5090000 answer under this hypervisor" for one boot.

## 4. What can still improve without the GPU, and how it meets a GPU later
| # | Change | Expected | Writes hardware? | With a GPU later |
| --- | --- | --- | --- | --- |
| R1 | **Recommended first experiment overall.** Framebuffer defaults by core kind, not core count: on the a52q take `fb_filter 0` or 1, `fb_threads` 1-2 and `fb_scan 0` at any core count (no counters), and `fb_hz` 30-60. One boot with `cpus=4 fb_filter=0 fb_threads=1 fb_scan=0 fb_hz=60`, then `fb_filter=1` | 14.96 → about 7 ms a frame (`fast1`'s 6.9 ms). Acceptance: the periodic line reads `<= 8000 us each`; more frames a second than 37 while swiping | no | the copy remains the ceiling until page flip; the GPU path keeps it |
| R2 | Port upstream's **frames shown by address**. It is in `common`'s `drivers/iokit/MiniIOMobileFramebuffer.cpp`, with 10 hits for `fb_flip`/`fb_scanout`/`scanout_pipe`; there are 0 in ours. It came from redwood commits `8aa0667c` and `c580699d` through merge `67441619`, and adds a board's `scanout_pipe`, `scanout_flush_bit` and `ctl0`. Spec 015 step 2, already written upstream for SM7325 (vig0 0xae05000, bit 0, ctl0 0xae16000). First run upstream's read-only display-pipe probe on the a52q to find which SSPP the UEFI scans from | copy → about 0 for a single full-screen surface (the common case) | **yes** (SSPP address, flush); probe first: reads with clocks forced (a write) | needed by the GPU too: redwood's ceiling with the GPU was the copy (`metal-plugin.md`, 120 Hz) |
| R3 | Dirty-band skip in the copy (spec 032 S3) | idle screens 1-3 ms; nothing during full-screen motion | no | superseded by R2 where flips work; still useful for multi-layer frames |
| R4 | AMP scheduling from `common` (`17101b57`). `common`'s `arch/arm64/include/pexpert/BCM2837.h` defines `__ARM_AMP__`, which ours lacks; also `kernel/env.sh` ARMv8.2 flags, cluster types E/P from the loader, and the Edge scheduler. The A76/A55 are ARMv8.2 too | backboardd kept on the A76s; redwood went 46 → 69 fps | no | the window server's render thread on a P core matters equally with Metal |
| R5 | `CA_HEARTBEAT_RATE` from `fb_hz` (issue #40) once `fb_hz` > 60 is real | apps stop capping at 60 | no | same |
| R6 | Silver clocks (`osm_domains=all`) and a temperature check | small | **yes** (OSM perf-state) | the GPU adds heat; measure before G9 |

How they interact:
- Every GPU frame still has to reach the panel. Without R2 the GPU path keeps the CPU copy, which was redwood's frame
  ceiling (about 92 fps there).
- R2 also changes `IOSurface` ownership: the scanned surface must not be reused while the display reads it. Upstream
  solved this together with the GPU's fence wait (`IOSurfaceLock waits for the GPU`), so porting R2 now prepares the
  GPU path.

## 5. Unknowns and what I could not read
- Not read in full:
  - upstream `metal-plan.md`, `metal-measurements.md` and `window-server/drivers/gpu/hakios.adreno.c`;
  - the full diffs of upstream's Metal commits since `62e09f85` (file lists and messages only);
  - `gcc-sc7180.c` and `sc7180.dtsi`;
  - Linux's `a6xx_hfi.c` (the HFI v1 messages);
  - the a630-family branch of `a6xx_gmu_fw_start`;
  - the elided keyword-search results.
- Not known:
  - whether TZ accepts PAS 13 from our kernel;
  - whether the `HUB`/`AHB` gpucc offsets exist on SM7125;
  - whether `a618_gmu.bin` (vendor) or `a630_gmu.bin` (mainline) is the right image for HFI v1 here;
  - the GPU SMMU's state as the UEFI leaves it;
  - the A618's real frame rate (inferred lower than the A642L's);
  - whether the encoder relies on gen4-only behaviour beyond the constants listed (a register-by-register audit
    against fd6/turnip for gen1 is part of G9).
- Mesa values are from 25.0.7, the version the plug-in links. Linux values are from current mainline, not the vendor
  kernel.

## Sources
- Repo:
  - `components/metal/plugin/include/hakios-metal/a6xx.hpp`, `src/c_api.cpp`, `src/compiler.cpp`,
    `src/command.cpp`, `src/render.cpp`;
  - `drivers/board/adreno.c`, `adreno_profile.h`, `board.h`, `drivers/iokit/BoardGPU.cpp`,
    `MiniIOMobileFramebuffer.cpp`;
  - `arch/arm64/boot/dts/a52q/{board.dts,soc.dtsi}`, the stock tree under `dts/a52q/uefi/`, `_template/soc.dtsi`;
  - `firmware/a52q/fw/README.md` (file names only);
  - `Documentation/metal-plugin.md`, specs 025, 026, 030, 031, 032;
  - logs `c4full.txt`, `fast1.txt`, `fb2.txt` in `~/a52-build/logs`.
- Public:
  - github.com/oosexgang/hakios-metal (README, tree, commits, `window-server/README.md`, `drivers/gpu/conf`,
    `docs/reference/metal.md`);
  - github.com/oosexgang/hakios-xnu-kernel (compare `62e09f85...common`, commits `8aa0667c`, `c580699d`,
    `17101b57`, PR #62, issue #40, issue list);
  - the contributor fork's branch `pr/10-adreno-610`;
  - Mesa 25.0.7 `src/freedreno/common/freedreno_devices.py` (gitlab.freedesktop.org);
  - Linux mainline `drivers/gpu/drm/msm/adreno/{a6xx_gmu.c,a6xx_catalog.c,adreno_gpu.c,a6xx_gpu.c}` and
    `drivers/clk/qcom/gpucc-sc7180.c`.

## Status log
- 2026-12-02: research written. Nothing built, booted, tested or written to the phone. Changes to spec 032:
  - Correction: adreno step 10 writes (into GMU memory).
  - New measurement: 032 listed 3 or more cores as "not measured". `c4full.txt` now measures `cpus=4` on the
    multi-core defaults: 14.96 ms a frame.

  Next: the user decides on R1's boot, and on whether G0 (desk work only) starts.
