# 045 — GPU stage G8: power the A618's 3D core and start its command processor (design)

Status: design only, 2026-12-03. Nothing here was built, booted or written to the phone for this spec.

Labels (as in spec 044):
- **[repo F:L]**: read today in this repository at file:line (`drivers/board/adreno.c` after G7g, 5271 lines).
- **[public: FILE:FUNCTION]**: read today in Linux v6.17 (raw files from the `v6.17` tag):
  `drivers/gpu/drm/msm/adreno/{a6xx_gmu.c,a6xx_gmu.h,a6xx_gpu.c,a6xx_gpu.h,a6xx_hfi.c,a6xx_hfi.h,adreno_gpu.c,a6xx_catalog.c}`,
  `drivers/gpu/drm/msm/msm_gpu.h`, `drivers/gpu/drm/msm/registers/adreno/{a6xx_gmu.xml,a6xx.xml,adreno_common.xml}`,
  `drivers/soc/qcom/mdt_loader.c`, `arch/arm64/boot/dts/qcom/sc7180.dtsi`.
- **[vendor: FILE:FUNCTION]**: read today in LineageOS `android_kernel_xiaomi_sm6250` (lineage-22.2, SM7125 KGSL):
  `drivers/gpu/msm/{adreno_a6xx_gmu.c,adreno_a6xx.c,adreno.c,kgsl_gmu.c,kgsl_gmu.h,kgsl_gmu_core.h,kgsl_hfi.c,a6xx_reg.h}`.
- **[local]**: the phone's own firmware files and stock device tree on disk. Only structure (sizes, ELF header fields,
  flags), node names, compatibles and stream numbers are given. No firmware bytes.
- **[phone]**: seen on this phone (spec 043 and 044 status logs).
- **[inferred]**: reasoning not checked against a source. **[unverified]**: no source read today confirms it.

Read first: spec 034 section 3 (G8 = "steps 18-21: CP ring, `a630_sqe.fw`, zap load, out of secure mode, one
`CP_MEM_WRITE`; the word lands"; G9 = `HakiosGPU`, plug-in, first compute fill, then CA's lock screen), and spec 044
(all of it, especially sections 3.4 to 3.6 and the status log).

## Summary
- **Two different OOB requests can be the one that powers the 3D core (GX).** One is the "boot" OOB (bit 22, ack 30, with
  `BOOT_SLUMBER_OPTION` 0 and the vote indices in the GMU's mailbox). The other is GPU_SET (bit 16, ack 24).
  - The vendor says the first is "request GMU to power GPU at given OPP" and the second is "Send OOB request to turn on
    the GX".
  - G8d sends only the boot OOB, alone, and records what powers up. G8d's result fixes the order of G8e and G8f.
- **Linux and the vendor send the boot OOB before `HFI_CTRL_INIT`.** G7 started HFI without it and the firmware accepted
  INIT and FW_VERSION. G8d puts the boot OOB at the reference position, step 16, behind a new boot arg `adreno_gx=1`.
- **PERF_TABLE v1, BW_TABLE and TEST are plain HFI messages on the queue G7g proved.**
  - G8a sends them before any power request.
  - Formats: PERF v1 is 43 words, BW is 160 words, TEST is 1 word. The A618 values are in 3.2.
- **The A660 stop path writes the wrong bit on a legacy GMU.** `gpu_block_stop` releases the core with `host2gmu_intr_set`
  bit 31 [repo :3740-3743]. On gen1, bit 31 is the DCVS ack. The legacy release is bit 24 (clear GPU_SET); the boot
  mode ends with bit 30. A gen1 branch is required before `core_is_on` is ever set.
- **The zap image is relocatable and needs 0x1000 bytes.** `a615_zap.mdt` has one loadable segment: paddr 0x5000, filesz
  = memsz = 0x7c0, flag 27 set, align 1 MiB [local]. `qcom_mdt_get_size` gives 0x1000. `PAS_MEM_SETUP` is called only
  because the image is relocatable [public: mdt_loader.c:qcom_mdt_pas_init].
  - The A660 code's fixed `ZAP_MEMORY` 0x8b71a000 is the A660 phone's. On this phone the stock tree reserves an 8 KiB
    `no-map` region named `gpu_region` (alias `pil_gpu_mem`) [local: names and size].
  - Its address becomes board data, not a constant in adreno.c.
- **Several A660 values of step 20 are wrong for the A618** (list in 3.6):
  - QSB_SIDE / GBIF client QoS: the A618 writes `RBBM_VBIF_CLIENT_QOS_CNTL` (word 0x10) = 3 instead;
  - `CP_APRIV_CNTL`, `CP_LPAC_PROG_FIFO_SIZE`, `CP_CHICKEN_DBG`: not on the A618;
  - ROQ thresholds 0x010000c0 / 0x8040362c;
  - stream 1 (LPAC): not on the A618.
- **The post-run hang (spec 044, G7f) has a concrete candidate.** When CX is collapsed at the end of a run,
  `gpu_block_stop` also turns off the GCC branches the run claimed: DDRSS GPU AXI, MEMNOC GFX, SNOC DVM and the GPLL
  vote [repo :3815-3829]. No GBIF/AXI halt happens first. The mid-run collapse in `stale_stop` never touches GCC.
  - Linux halts GBIF in force-off and turns the GMU's clocks off **before** the CX GDSC.
  - A two-arm experiment (G8x) tests this. Until it does, CX stays on at the end of a run.
- **G8 is 9 sub-steps (G8a to G8i), one boot each**, plus the optional experiment G8x:
  - G8a, G8b and G8c never power GX;
  - G8d is the first power request, alone;
  - G8i is G8's acceptance: `CP_MEM_WRITE` lands in our memory.

## Objective
Start from G7g's state: firmware running (0xbabeface), HFI v1 up, INIT and FW_VERSION accepted, GX never powered.
End with one boot (cap 21) in which, in order:
- the GMU has accepted PERF_TABLE v1, BW_TABLE and TEST;
- the boot request powered GX, and SPTPRAC is on;
- GPU_SET was granted and RBBM answers;
- the SMMU context 0 translates stream 0;
- `a630_sqe.fw` runs and `CP_ME_INIT` retires;
- TrustZone has authenticated the zap shader, and `CP_SET_SECURE_MODE 0` retires;
- `CP_MEM_WRITE` of 0x600dc0de reads back from our scratch page;
- the stop then takes GX, the GMU, the RSC and the streams down, leaves CX on, and the loader answers.

No draw, no 2D blit, no `step_frame` (G9).

## 1. Reference and what differs (A660 steps 17-22 in adreno.c vs the legacy GMU and the A618)

| Item | A660 path [repo] | Legacy GMU / A618 | Source |
| --- | --- | --- | --- |
| Request to power GX | `host2gmu_intr_set` bit 30, grant `gmu2host_intr_info` bit 31 [:2883-2884, :2976] | (1) boot OOB: `BOOT_SLUMBER_OPTION` 0, `GX_VOTE_IDX` = vote & 0xff, `MX_VOTE_IDX` = (vote >> 8) & 0xff, set bit 22, ack bit 30, ack cleared via `GMU2HOST_INTR_CLR` bit 30; (2) GPU_SET: set bit 16, ack bit 24 | [public: a6xx_gmu.c:a6xx_gmu_gfx_rail_on, a6xx_gmu_oob_bits, a6xx_gmu_set_oob]; [vendor: adreno_a6xx_gmu.c:a6xx_gmu_gfx_rail_on, a6xx_gmu_oob_set: a615 family set = BIT(req+16), check = BIT(req+24); kgsl_gmu_core.h: oob_gpu 0, oob_boot_slumber 6, oob_dcvs 7] |
| Release | bit 31 [:3741] | clear GPU_SET = `HOST2GMU_INTR_SET` bit 24; leave boot mode = bit 30 ("Take the GMU out of its special boot mode") | [public: a6xx_gmu_clear_oob, a6xx_gpu.c:hw_init end]; [vendor: a6xx_gmu_oob_clear, adreno.c:_adreno_start] |
| Bit table conflict | — | `a6xx_gmu.xml` bitset `A6XX_GMU_OOB` names GPU_SET 18/26. The Linux **code** uses 16/24 for legacy, and so does the vendor. Use 16/24; the xml set is not used by the legacy path. | [public: a6xx_gmu.xml vs a6xx_gmu.c]; [vendor] |
| Mailbox | — | `BOOT_SLUMBER_OPTION` GMU word 0x23f8, `GX_VOTE_IDX` 0x23f9, `MX_VOTE_IDX` 0x23fa, `DCVS_*` 0x23fc-0x23ff, inside the DTCM (words 0x1c00-0x2bff) | [public: a6xx_gmu.xml]; [vendor: a6xx_reg.h 0x1CBF8 = the same byte address from the 3D block] |
| SPTPRAC | none | CPU writes `GX_SPTPRAC_POWER_CONTROL` (GMU word 0x81) = 0x778000; poll status `(v & 0x38) == 0x28` (Linux, timeout ignored) or bit 3 (vendor, 10 ms). Off: GX GDSCR bit 11 (retention) set, write 0x778001, poll bit 2 | [public: a6xx_sptprac_enable/disable]; [vendor: a6xx_gmu_sptprac_enable/disable] |
| When | after HFI tables | after 0xbabeface, **before** `HFI_CTRL_INIT`: boot OOB, then SPTPRAC, then HFI | [public: a6xx_gmu_fw_start]; [vendor: a6xx_gmu_fw_start under ADRENO_QUIRK_HFI_USE_REG, which the stock tree sets per spec 044] |
| HFI after start | PERF (3-word gx entries), BW, CORE_FW_START, START, GX_BW_PERF_VOTE [:2966-2992] | INIT, FW_VERSION, PERF_TABLE v1 (2-word entries), BW_TABLE, TEST. No START, no CORE_FW_START | [public: a6xx_hfi_start_v1]; [vendor: kgsl_hfi.c:hfi_start] |
| Frequency | GX_BW_PERF_VOTE | `DCVS_ACK_OPTION` 0, `DCVS_PERF_SETTING` = 3 << 28 \| index, OOB DCVS (bit 23, ack 31) | [public: a6xx_gmu_set_freq]; not in G8 |
| Slumber | HFI PREPARE_SLUMBER (33) [:3745] | `BOOT_SLUMBER_OPTION` 1, set bit 22, ack 30, clear bit 30; expect `rpmh_power_state` 0x0f | [public: a6xx_gmu_notify_slumber]; [vendor: same; it also writes `GX_VOTE_IDX`/`MX_VOTE_IDX` = perf and bus index] |
| GBIF | `RBBM_GBIF_HALT`, `GBIF_HALT` 1/2/0 [:3693-3718] | the same; the A618 has a GBIF (`a6xx_has_gbif` is false only for the A630). The vendor halts the CX side unconditionally and the GX side only when GX is on | [public: a6xx_gpu.h:a6xx_has_gbif, a6xx_bus_clear_pending_transactions]; [vendor: a6xx_gmu_suspend, do_gbif_halt] |
| Zap order | before SQE start (step 19 before 20) | vendor: in `a6xx_microcode_load`, before `CP_SQE_CNTL` 1. Linux: after `CP_ME_INIT` | [vendor: adreno_a6xx.c:a6xx_rb_start]; [public: a6xx_gpu.c:hw_init] |
| SMMU stream | stream 0 (context 0), plus stream 1 (LPAC) | stream 0 only. Stock tree: `gfx3d_user` stream 0, `gfx3d_secure` stream 2, `gmu_user` 4, `gmu_kernel` 5; no stream 1 | [local: node names, streams]; [public: sc7180.dtsi gpu `iommus = <&adreno_smmu 0>`] |

## 2. Current state (2026-12-03, after G7g) [repo] [phone]

**Code** [repo `drivers/board/adreno.c`]:
- Cap `ADRENO_GEN1_LAST_STEP 17` :125. Clamp :5184-5188. Step table :4665-4670: step 17 `step_core_power`, 18
  `step_core_space`, 19 `step_zap_load`, 20 `step_core_start`, 21 `step_core_commands`, 22 `step_frame`.
- `GEN1` :791. GPUCC: `GX_GDSCR` 0x100c :524, `GX_DOMAIN_MISC` :536, GDSC bits :539-541.
- GMU defines :1004-1021 (`GMU_AO_GPU_CX_BUSY_STATUS` :1020) and :2041-2067 (start registers). Also
  `GMU_PWR_COL_KEEPALIVE` / `GMU_AHB_FENCE_STATUS_CLR` :3923-3924.
- Blocks: `gbif` :1028 (`gbif.phys = gpu + 4 * 0x3c00`, set in `blocks_of_board` :5073), `gpu` :2877.
- PTE bits :1284-1292; GMU addresses :1780-1798; flags :1812.
- G7 code:
  - `gmu_start_legacy` :2419. Release and `HFI_CTRL_INIT` :2518-2556;
  - HFI defines :2624-2632; `struct hfi_perf_table` (v2, 3-word entries) :2634; `struct hfi_bw_table` :2643 (the same
    layout as Linux's `a6xx_hfi_msg_bw_table`);
  - `hfi_receive` :2653, `hfi_send` :2774, `hfi_start_legacy` :2829, `rail_vote` :2860 (defined after
    `hfi_start_legacy`).
- A660 steps:
  - `step_core_power` :2897 (gen1 returns `hfi_start_legacy()` :2906-2908);
  - core constants :3018-3064;
  - `core_space` and `second_space` :3087-3092;
  - ring helpers :3101-3167;
  - `step_core_space` :3177;
  - `ZAP_MEMORY` :3255, `zap_unload` :3260, `step_zap_load` :3269;
  - `step_core_start` :3337, `step_core_commands` :3451, `step_frame` :3530.
- Stop paths:
  - `gx_off` :3606, `stale_stop` :3635, `core_bus_halt` :3693, `gpu_block_stop` :3723 (`power_off = !GEN1` :3782;
    the GCC branch disables :3815-3829);
  - `hakios_adreno_quiesce` :3838, `gmu_force_off_legacy` :3932.

**Phone** [phone, spec 044 log]:
- After the release: `cm3_fw_init_result` 0xbabeface; `hfi_ctrl_status` 0x1; `rpmh_power_state` 0xf;
  `sptprac_pwr_clk_status` 0xd4; `gx_gdscr` 0x222001; `sgfsr` 0.
- `ao_gpu_cx_busy_status` 0x30000000 before the release, 0x71000000 after.
- INIT answer `0x2047e 0x100000 0, then 0xe550e55`. FW_VERSION answer `0x12047e 0x200001 0, then 0x10110000`.
- cmd-db: `gfx.lvl` 0x30050 (0 16 64 128 192 256 320 384 416); `cx.lvl` 0x30000 (0 16 64 128 192 256 384); `mx.lvl`
  0x30010 (0 16 256 384); `xo.lvl` 0x30090; `MC0` 0x50000, `SH0` 0x5003c, `ACV` 0x5000c, `SN12` 0x5007c.
- SMMU: G4 `idr0` 0x48016605 (3-bit stream IDs); 5 SMRs and 5 contexts; G7c context 1 / stream 5 programmed and taken.
- GBIF (0x500f000) and every 3D-core register: **never read on this phone**.

**Firmware files** [local, structure only]:
- `a630_sqe.fw`: 32304 bytes. The first word is not microcode (Linux copies from byte 4). It passes Linux's
  `a6xx_ucode_check_version` test for `a630_sqe.fw` (checked locally, boolean only).
- `a615_zap.mdt` (6860 bytes), program headers:

  | # | Type | Offset | paddr | filesz | memsz | Notes |
  | --- | --- | --- | --- | --- | --- | --- |
  | 0 | PT_NULL | 0 | 0 | 0x94 | 0 | ELF header |
  | 1 | PT_NULL | 0x1000 | 0x6000 | 0x1a38 | 0x2000 | hash segment, type bits 2 |
  | 2 | PT_LOAD | 0x3000 | 0x5000 | 0x7c0 | 0x7c0 | flags bit 27 (relocatable) set, align 0x100000 |

  So `.b02` (1984 = 0x7c0 bytes) is the only image to place. The 0x2000 the task asked about is the hash segment's
  memsz, which is not loaded.

**Stock tree** [local, names only]:
- `qcom,kgsl-hyp` (`qcom,pil-tz-generic`, pas-id 13, firmware-name a615_zap) has no `memory-region` property.
- The reserved-memory node `gpu_region` (alias `pil_gpu_mem`) is `removed-dma-pool`, `no-map`, 0x2000 bytes; its address
  is in its node name.
- `qcom,kgsl-iommu@5040000` carries `qcom,hyp_secure_alloc` and `qcom,retention`.

## 3. Design

### 3.1 Answers to the open issues

**(1) End-of-run order with GX powered, and the CX issue.** Order for every legacy run (gen1 branch of
`gpu_block_stop`). Each line runs only if the matching flag says it was done:
1. **3D core** (`core_runs`): log RBBM status. `core_bus_halt(core_stuck)`: RBBM side only if stuck, then GBIF CX
   client + arbiter halt, then release [repo :3693].
2. **Zap** (`zap_is_loaded`): `PAS_SHUTDOWN` while GX is still on, the CP idle and the GMU running. This **changes the
   A660 order**, which unloads after `gx_off` [repo :3762].
   - Reason [inferred]: if TrustZone's shutdown touches GPU registers, it must find them powered. A bus hang inside
     TrustZone is not watched and means a hard restart.
   - Which order TZ needs is [unverified]. G8h records the answer and the time it took.
3. **GPU_SET** (`core_is_on`): gen1 writes `HOST2GMU_INTR_SET` bit 24, never bit 31.
4. **SPTPRAC** (`sptprac_on`): `gx_gdscr |= 1 << 11`, then `GX_SPTPRAC_POWER_CONTROL` 0x778001, then wait for status
   bit 2 (10 ms).
5. **Boot mode and slumber** (`gx_booted`):
   - `HOST2GMU_INTR_SET` bit 30 (leave boot mode);
   - then `BOOT_SLUMBER_OPTION` 1, bit 22, wait for ack bit 30 (10 ms), `GMU2HOST_INTR_CLR` bit 30, `HOST2GMU_INTR_SET`
     bit 30;
   - read `rpmh_power_state` (expect 0x0f), `gx_gdscr`, `sptprac_pwr_clk_status`;
   - wait up to 10 ms for `ao_gpu_cx_busy_status` bit 23 to be 0.
6. **GMU** (`gmu_runs`): `gmu_force_off_legacy()`, then `CM3_SYSRESET` 1, then a GBIF halt as Linux's force-off does
   (`a6xx_bus_clear_pending_transactions(.., true)`). Its trigger is "`gx_booted`, or `gx_gdscr` reads on", not "step 18
   ran". The RBBM side is halted only while GX reads on. The code exists from G8b on. Then `gx_off()`, improved (below),
   only if GX still reads on.

**Mapping rule.** `core_bus_halt` uses raw `rd`/`wr` on `gpu.base` and `gbif.base` [repo :3693-3718]. In a cap-17 run
(G8d, G8e) step 18 never runs, so those blocks would be unmapped (base 0). That is the same data abort as G7f
experiment (b)'s `rdw(&pdc)` in `stale_stop` [044 log].
- Therefore `need(&gpu); need(&gbif);` is called in `gmu_boot_oob_legacy()` **before** the boot request (G8d), so that
  `gpu_block_stop` and `hakios_adreno_quiesce` (panic context, where mapping is not allowed) find them mapped.
- `gpu_block_stop` also calls `need()` on both before its first raw access. `stale_stop` does too (below).
- `hakios_adreno_quiesce` on gen1: if `gx_booted` and `gx_gdscr` reads on and `gbif.base != 0`, call
  `core_bus_halt(true)`. Today it does so only when `core_runs` [repo :3847-3856].
7. **RSC**: sleep handshake [repo :3768-3777].
8. **SMMU**: stream 0 / context 0 (`core_space`) and stream 5 / context 1 (`gmu_space`) to fault [repo :3778-3798].
9. **CX: left on** (policy since G7f experiment (b)). The GCC branches stay on too.

`gx_off()` improvement for gen1 [public: a6xx_sptprac_disable rmw of GX_GDSCR bit 11; vendor: a6xx_gmu_suspend]:
- read `gx_gdscr` and log `GDSC_HW_CONTROL` (bit 1). A GDSC under hardware control may ignore `SW_COLLAPSE`;
- set bit 11 (retention) before the collapse;
- after the collapse, log `GX_DOMAIN_MISC` bit 0 (the vendor's "GMEM CLAMP IO" check while the GFX rail is off).

`stale_stop()` (next boot's step 4) for gen1 must add:
- after `cm3_sysreset` 1, if `gx_gdscr` has `GDSC_POWER_ON`: `need(&gpu); need(&gbif); core_bus_halt(true)` before
  `gx_off()`. Today it goes straight to `gx_off()` [repo :3655-3656]. A panic after the boot OOB would otherwise collapse
  a GX that may be mid-transaction;
- the SMMU loop already covers matches 0-2 [repo :3667].

**The CX issue (G8x, optional, can run any time after G8b).** Facts:
- `gpu_block_stop` collapses CX and, when `cx_off`, turns off the four GCC items step 5 claimed (`gcc_ours`)
  [repo :3815-3829]. `stale_stop` never touches GCC [repo :3635-3679].
- Linux `a6xx_gmu_stop`: GMU shutdown or force-off (with GBIF halt), then the bus vote removed, then GX off, then
  `clk_bulk_disable_unprepare` (its clocks include `GCC_DDRSS_GPU_AXI_CLK` and `GCC_GPU_MEMNOC_GFX_CLK` [public:
  sc7180.dtsi gmu clocks]), and only then the CX GDSC (`pm_runtime_put_sync`) [public: a6xx_gmu_stop].
- Linux also documents a GEMNoC hazard on two parts: "GEMNoC can power collapse whilst the GPU is being powered down ...
  can prevent CX_GDSC from collapsing" [public: a6xx_gemnoc_workaround, for A621 and 7c3 only].
- G7a-G7e also collapsed CX and turned GCC off at the end, but the GMU never ran (no AXI traffic). G7f was the first run
  with GMU traffic and the first hang.

Hypothesis H4 [inferred]: turning off DDRSS_GPU_AXI / MEMNOC_GFX with GPU-side AXI state not drained (no GBIF halt)
wedges the NoC path that the loader's USB later needs.

Hidden dependency: since experiment (b), step 5 finds the GCC branches already on (they are never collapsed any more), so
`gcc_ours` stays empty. A plain "collapse CX again" boot would not reproduce G7f. G8x is therefore three boots, each
after a G7g-like run:
- **arm 1**: collapse CX at the end, GCC untouched. Needs a code switch `adreno_cxoff=1` that sets `power_off` but skips
  the GCC block.
- **arm 2**: first a run that leaves the GCC branches off (one G7e-style boot: cap 16 without release, with
  `adreno_cxoff=2` = collapse CX and GCC off), then the G7g-like run with `adreno_cxoff=2`. This reproduces G7f.
- **arm 3**: as arm 2, but with the GBIF CX halt (G8b) after the GMU reset and before CX/GCC go off (Linux's order).

Reading:
- arm 1 clean and arm 2 hangs → the GCC disable is the trigger;
- arm 3 clean → the Linux order is the fix, and the stop may collapse CX again;
- arm 1 hangs → the CX collapse itself after a run is the trigger (then compare with the RSC asleep vs awake).

Every arm may need a hard restart. Until arm 3 passes, the CX-on policy stays.

**(2) `ao_gpu_cx_busy_status` 0x71000000.** Bits set: 30, 28, 24 and 29; before the release 0x30000000 (bits 28, 29).
- Bit 23 = `GPUBUSYIGNAHB`, the bit Linux tests for "idle" [public: a6xx_gmu.xml, a6xx_gmu_isidle]. It is **clear**, so
  Linux would call this GPU idle.
- Bit 30 = `CX_GX_CPU_BUSY_IGN_AHB` [public: a6xx_gmu.xml bitset A6XX_GMU_GPU_IDLE_STATUS]. The vendor polls this same
  register for bit 30 == 0 before slumber (`CXGXCPUBUSYIGNAHB`) [vendor: a6xx_gmu_wait_for_idle].
  - Reading [inferred]: bit 30 turned on when the GMU's processor started running. The vendor writes
    `GMU_CX_GMU_WFI_CONFIG` 0 before the release (GMU word 0x5002 [vendor a6xx_reg.h 0x1F802]); Linux does not.
  - So the vendor's pre-slumber wait may not complete on our setup. G8d's slumber logs it and does not depend on it.
- Bits 24, 28, 29: **no public name found** in the sources read. Both drivers write `AO_GPU_CX_BUSY_MASK` = 0xff000000 to
  "count busy ticks" [public: hw_init; vendor: a6xx_start], so bits 31:24 are busy sources for a power counter
  [inferred]. Their individual meaning is [unverified].
- G8a reads `ao_gpu_cx_busy_status2` (word 0x930d) and `ao_gpu_cx_busy_mask` (0x930e) to add data.

**(3) Reuse of steps 17-22** (detail in 3.6):

| Step | Verdict | Why |
| --- | --- | --- |
| 17 `step_core_power` | **gen1 branch stays** (`hfi_start_legacy`, extended in G8a); A660 body unusable | v2 perf struct, CORE_FW_START/START/GX_BW_PERF_VOTE do not exist on v1; bits 30/31 are A660 OOB |
| 18 `step_core_space` | **reuse with a gen1 branch** | the gate `core_is_on` becomes `gmu_runs` on gen1 (SMMU before GX, as the vendor starts the MMU before `oob_gpu`); `adreno_stream1` forced 0, `gpu_private` forced 0 (no APRIV on A618). New gen1 parts around it: GBIF (G8b) and GPU_SET + RBBM (G8f) |
| 19 `step_zap_load` | **gen1 branch** | segment name from `zap_mdt` (`a615_zap.b02`), memory from board data, `MEM_SETUP` only if relocatable, size from the mdt (0x1000), no print of image bytes; the unload's position changes (3.1 (1)) |
| 20 `step_core_start` | **gen1 branch (new register list)** | A615-family hw_init values differ (3.6); `CP_ME_INIT`, `CP_RB_CNTL` value, address modes and the ring helpers are reusable |
| 21 `step_core_commands` | **reuse unchanged** | `CP_SET_SECURE_MODE 0` and `CP_MEM_WRITE` are the same packets [public: hw_init; repo :3459-3467] |
| 22 `step_frame` | G9 | 2D blit values are A660/Mesa ones; G9 decides |

### 3.2 PERF_TABLE v1, BW_TABLE, TEST (G8a)
Header for all: id bits 7:0, size in words 15:8 (including the header), type 0 in 19:16, sequence number 31:20
[public: a6xx_hfi_send_msg]. `hfi_send` builds it [repo :2781].

**PERF_TABLE v1** (id 4, 43 words) [public: a6xx_hfi.h `a6xx_hfi_msg_perf_table_v1`, a6xx_hfi_send_perf_table_v1;
vendor: hfi_send_dcvstbl_v1]:
- `header, num_gpu_levels, num_gmu_levels`, then `{vote, freq_khz} gx[16]`, then `{vote, freq_khz} cx[4]`;
- level 0 is "off" (Linux adds it: `a6xx_gmu_build_freq_table`). The vendor's level 0 is its DT's lowest level. We follow
  Linux, which our profile already does (`speeds[0]` = {0, 0} [repo adreno_profile.h]);
- votes: `rail_vote()` [repo :2860] with `gfx.lvl` / `mx.lvl` for GX and `cx.lvl` / `mx.lvl` for the GMU. Same results
  as Linux's `a6xx_gmu_rpmh_arc_votes_init` on these lists (spec 044 §3.3).

| Entry | kHz | Vote |
| --- | --- | --- |
| gx[0] | 0 | 0x00000000 |
| gx[1] | 267000 | 0x00400202 |
| gx[2] | 355000 | 0x00800203 |
| gx[3] | 430000 | 0x00c00204 |
| cx[0] | 0 | 0x00000000 |
| cx[1] | 200000 | 0x00400202 (level 48 asked, 64 matched) |

- `num_gpu_levels` = `gpu_profile->speed_count` (4 on the a52q); `num_gmu_levels` = 2 (stock `qcom,gmu-pwrlevels` has
  two entries, 0 and 200 MHz [local: property names]).

**BW_TABLE** (id 3, 160 words) [public: a6xx_hfi.h `a6xx_hfi_msg_bw_table`, a618_build_bw_table]:
- `struct hfi_bw_table` [repo :2643] has exactly this layout. Fill (A618, "the 618 GMU doesn't do bus scaling"):
  - `levels` 1; `ddr_commands` 3; `ddr_wait` **0x01** (not the A660 code's 7);
  - `ddr_address` = {MC0, SH0, ACV} in that order;
  - `ddr_data[0][0..2]` = 0x40000000;
  - `cnoc_commands` 1; `cnoc_wait` 0x01; `cnoc_address[0]` = SN12;
  - `cnoc_data[0][0]` = 0x40000000, `cnoc_data[1][0]` = 0x60000001.
- The addresses are looked up in cmd-db by name, and the run is refused unless they equal Linux's constants (0x50000,
  0x5003c, 0x5000c, 0x5007c). G7c saw all four [phone].

**TEST** (id 5, 1 word: the header only) [public: a6xx_hfi_send_test; vendor: hfi_send_test]:
- Linux ignores its result. The vendor (the driver this firmware ships with) fails `hfi_start` if it is refused.
- **Pass rule: the vendor's.** TEST must be answered with verdict 0. A TEST without an answer is reported, and the
  orchestrator decides (Linux would go on).

### 3.3 The boot request, SPTPRAC, GPU_SET (G8d-G8f)
**Boot request** (new `gmu_boot_oob_legacy()`, called in `gmu_start_legacy` right after "THE LEGACY GMU'S FIRMWARE
RUNS" and before `HFI_CTRL_INIT` [repo :2542-2543], only with boot arg `adreno_gx=1`):
1. Read `gx_gdscr`, `sptprac_pwr_clk_status`, `rpmh_power_state`, and the three mailbox words.
2. `BOOT_SLUMBER_OPTION` = 0; `GX_VOTE_IDX` = 2; `MX_VOTE_IDX` = 2. That is the **lowest** GX speed (267 MHz, vote
   0x00400202), not Linux's highest; spec 034 says start at 267-430 MHz. Read the three back.
3. `gx_booted = true` (before the request, so every stop path takes it down); `HOST2GMU_INTR_SET` = 1 << 22.
4. Poll `GMU2HOST_INTR_INFO` bit 30 with `rdw`, every 100 µs, up to 100 ms (Linux 10 ms; allow more the first time).
   Then `GMU2HOST_INTR_CLR` = 1 << 30.
   - Since G7e every GMU interrupt is masked (`gmu2host_intr_mask` ~0) [repo :2489]. Whether INFO shows raw or masked
     status is settled by G8a (3.8).
   - If masked: before the request, clear bits 30 and 24 in `gmu2host_intr_mask` (we poll; no handler is needed), and
     set them again in the stop.
5. Read and print right away, again after 1 ms, and again after 100 ms:
   - `gx_gdscr`;
   - `sptprac_pwr_clk_status`, decoded: bit 2 SPTPRAC off, 3 on, 4 SP clock off, 5 GMU up, 6 GX HM GDSC off, 7 GX HM
     clock off [public: a6xx_gmu.xml];
   - `rpmh_power_state`, `gx_domain_misc`, `ao_gpu_cx_busy_status`;
   - the measured `gx_gfx3d` and `gx_gmu` clocks (`measure_quietly`, debug mux 0x0c / 0x10 on gen1 [repo :808-809]);
   - `sgfsr`.
6. No register of the 3D block is touched. `HFI_CTRL_INIT` follows as before.

**SPTPRAC** (G8e, only if G8d shows GX on): in `gmu_start_legacy` after the boot request, before `HFI_CTRL_INIT`:
- write GMU word 0x81 = 0x778000;
- poll `sptprac_pwr_clk_status` for `(v & 0x38) == 0x28` (Linux; bits 3 and 5), up to 10 ms;
- `sptprac_on = true`. Its off path is in 3.1 (1).

**GPU_SET** (G8f): gen1 part of step 18, after the SMMU context:
- `HOST2GMU_INTR_SET` = 1 << 16; poll bit 24 (100 ms); `GMU2HOST_INTR_CLR` = 1 << 24; `core_is_on = true`;
- then the first 3D reads: `RBBM_STATUS` (word 0x210), `RBBM_INT_0_STATUS` (0x201), `RBBM_CLOCK_CNTL` (0xae), `CP_RB_BASE`
  (0x800);
- then, as Linux hw_init does first: `GBIF_HALT` 0, `RBBM_GBIF_HALT` 0, each read back.

**If G8d leaves GX off** (ack seen, `gx_gdscr` bit 31 clear, status bits 6/7 set): GPU_SET becomes the first power action.
- G8e is redone as "GPU_SET alone, no 3D read", isolated like G8d.
- SPTPRAC moves after it, and only after a GX-on reading.
- The orchestrator rewrites G8e/G8f from G8d's log.

**If G8d's ack never comes**: the GMU did not take the request. Post-mortem (log tail, `gmu2host_intr_info`, the
mailbox). Try once with Linux's highest vote (430 MHz: GX 4, MX 2). Then stop and rethink.

### 3.4 The SMMU context 0 for the 3D core (G8c)
- Reuse `step_core_space` [repo :3177] and `space_on(&core_space, CORE_MATCH 0, CORE_STREAM 0)`:
  - context 0 with `SMMU_SCTLR_SERVE_AFTER_FAULT` (HUPCF) [repo :3086-3087];
  - TTBR0 = our three-level 4K table, the same `space_*` code G7c proved on context 1 [phone].
- AP bits [repo :1284-1292, :3020-3021; public: msm iommu mapping]:
  - ring, scratch: `PTE_CORE` = `PTE_GMU | PTE_UNPRIVILEGED` (AP[1] = 1: the 3D core's accesses are unprivileged);
  - SQE: `PTE_CORE | PTE_READ_ONLY` (AP[2]) (Linux `MSM_BO_GPU_READONLY`);
  - `gpu_private` must stay 0 on gen1: the A618 has no `hw_apriv`, so Linux never writes `CP_APRIV_CNTL` and maps the
    ring unprivileged [public: hw_init `if (gpu->hw_apriv)`]. A privileged-only ring would fault every fetch [inferred].
- SMR mask 0 (`SMMU_STREAM_MASK` is 0 on gen1 since G7c). Stream 1 is not routed: no LPAC on the A618 (no
  `CP_LPAC_PROG_FIFO_SIZE` outside the A660 family [public: hw_init]), and no stream 1 in the stock tree [local].
  `adreno_stream1` is forced to 0 on gen1.
- Memory: ring 0x01000000 (32 KiB, `CP_RB_CNTL` = 12 | 2 << 8 | 1 << 27, Linux's `MSM_GPU_RB_CNTL_DEFAULT |
  NO_UPDATE` for parts without APRIV [public: msm_gpu.h, hw_init]); SQE 0x01100000 (file size − 4 = 32300 bytes);
  scratch 0x01200000.
- Microcode check (new, gen1): the Linux test for `a630_sqe.fw` on the copied words. Print only "passes" / "too old".
- Hypervisor [unverified]: the stock tree's `hyp_secure_alloc` concerns the secure context (stream 2). Stream 0 / context
  0 are expected to pass as stream 5 / context 1 did at G7c. A refusal shows as a read-back mismatch.

### 3.5 The zap shader (G8h)
Sequence [public: mdt_loader.c:qcom_mdt_pas_init, __qcom_mdt_load; adreno_gpu.c:zap_shader_load_mdt; repo :3269]:
1. `zap_unload()` (`PAS_SHUTDOWN`, 13). TZ answers 0 with or without a shader (A660 experience [repo :3247-3252]).
2. `PAS_INIT_IMAGE` (13, our page with the 6860-byte header; G6 proved it [phone]).
3. Only because segment 2 has flag bit 27: `PAS_MEM_SETUP` (13, `zap_memory`, 0x1000). The size is `qcom_mdt_get_size` =
   ALIGN(0x5000 + 0x7c0, 4K) − 0x5000 = 0x1000.
4. Map `zap_memory` write-combined, write `.b02`'s 0x7c0 bytes at offset 0 (paddr 0x5000 − min paddr 0x5000), then zero
   to 0x1000. Linux zeroes memsz − filesz only, which is 0 here.
5. `PAS_AUTH_AND_RESET` (13). Then `zap_is_loaded = true`.

Where:
- the vendor loads it in `a6xx_rb_start` → `a6xx_microcode_load`: after `CP_RB_BASE`/`CP_SQE_INSTR_BASE`, before
  `CP_SQE_CNTL` 1 [vendor];
- Linux loads it after `CP_ME_INIT` [public];
- the repo's step order (19 before 20) is the vendor's;
- G8g first runs the CP **without** the zap (step 19 skipped, Linux shows `CP_ME_INIT` works in secure mode); G8h adds
  it in the vendor order.

Memory:
- `zap_memory` is new board data (`gpu { zap-memory = <...>; }`, the `gpu_region` reserved node's base, 0x2000). It is
  added in **G8c** (a code and data change with no TrustZone call), so that G8h's boot has only TrustZone as new.
- A660 boards keep 0x8b71a000 as the default when the field is 0.
- **Pre-check (in G8c's boot, no access to the region):** print whether `zap_memory .. +0x2000` lies inside the memory XNU
  manages (`pmap_valid_page` on its pages, or the gPhysBase..gPhysBase+gPhysSize range; which one this XNU exports is
  [unverified]). If it does, XNU can hand those pages out, and a TrustZone-locked page would crash someone later: G8h
  must not run until the loader excludes the region.
- The region is never read before `MEM_SETUP` returns 0 (it may already be protected [inferred]). Nothing from the image
  is printed (the A660 code prints the segment's first bytes [repo :3314-3316]; the gen1 branch must not).

### 3.6 Step 20 for the A618 (G8g)
In Linux `hw_init` order [public: a6xx_gpu.c:hw_init; vendor: a6xx_start, a6xx_rb_start]. "Same" means the
`step_core_start` line can be kept for gen1.

| Register (word) | A660 code [repo :3348-3392] | A618 |
| --- | --- | --- |
| `GBIF_HALT`, `RBBM_GBIF_HALT` 0 | same | same (done in G8f) |
| `RBBM_SECVID_TSB_CNTL` 0, `TRUSTED_BASE` 0, `TRUSTED_SIZE` 0 | same | same |
| 12 address-mode registers = 1 | list :3339-3340 | same list (Linux's non-A7xx list) |
| `GBIF_QSB_SIDE0..3` 0x71620; `RBBM_GBIF_CLIENT_QOS_CNTL` (0x11) 3 | written | **not written**; `RBBM_VBIF_CLIENT_QOS_CNTL` (0x10) = 3 |
| `RBBM_PERFCTR_GPU_BUSY_MASKED` ~0 | same | same |
| `UCHE_WRITE_RANGE_MAX` trap + 0xfc0, `TRAP_BASE`, `WRITE_THRU_BASE` 0x1fffffffff000 | same | same (`uche_trap_base` [public]; vendor writes the same) |
| `UCHE_GMEM_RANGE_MIN/MAX` (0xe0b/0xe0d) | not written | 0x100000 / 0x100000 + 512K − 1 (G8 can omit; G9 needs it) |
| `UCHE_FILTER_CNTL` 0x804, `UCHE_CACHE_WAYS` 4 | same | same |
| `CP_ROQ_THRESHOLDS_2/1` | 0x02000140 / 0x8040362c | **0x010000c0 / 0x8040362c** |
| `CP_LPAC_PROG_FIFO_SIZE` 0x20 | written | **not written** |
| `CP_MEM_POOL_SIZE` 128 | same | same |
| `PC_DBG_ECO_CNTL` | profile fifo \| 0x200 | **profile fifo only** (0x00180000 = vendor 0x300 << 11) |
| `CP_AHB_CNTL` 1, `RBBM_PERFCTR_CNTL` 1 | same | same |
| UBWC `*_NC_MODE_CNTL`, `UCHE_MODE_CNTL` | A660 values | omit in G8 (no draw); G9 from Linux's ubwc config for sc7180 [unverified, file not read] |
| `RBBM_INTERFACE_HANG_INT_CNTL` | 1 << 30 \| profile | same (Linux 0x1fffff, vendor 0xcfffff) |
| `UCHE_CLIENT_PF` | 1 << 7 \| 1 | same (Linux) |
| `UCHE_CMDQ_CONFIG` | profile, 0 = skip | skipped (0) |
| `CP_CHICKEN_DBG` 1; `RBBM_GBIF_CLIENT_QOS_CNTL` 0 | A660 family only | **not written** |
| `CP_APRIV_CNTL` | written | **not written** (no `hw_apriv`) |
| `RB_DBG_ECO_CNTL` 0x04100000 (Mesa A660) | written | **not written** (not in Linux hw_init) |
| `AO_GPU_CX_BUSY_MASK` 0xff000000; `POWER_COUNTER_ENABLE` 1 | not written | optional; no effect on G8 |
| hwcg (`a615_hwcg`), CP protect (`a630_protect`) | not written | not in G8: clock gating off costs power; protect matters once user programs submit (G9) [spec 034] |
| `CP_SQE_INSTR_BASE`, `CP_RB_BASE`, `CP_RB_CNTL` | same | same |
| `CP_SQE_CNTL` 1, then `CP_ME_INIT` (8 words) | same [:3410-3443] | same (Linux `a6xx_cp_init`; the vendor's 11-ordinal form is not used) |

`ring_run`'s idle test (`RBBM_STATUS & ~1` == 0, read pointer == write pointer) is Linux's `_a6xx_check_idle` without the
GMU half [public; repo :3152-3157]. Reusable.

### 3.7 Sub-steps
One boot each. Boot args in section 7. Every boot ends through `gpu_block_stop` with CX left on, and the next boot's
step 4 cleans up.

| Sub | Cap, args | New action (the only one) | Pass (log) | Failure looks like / recovery |
| --- | --- | --- | --- | --- |
| **G8a** | 17 | step 17: read the mailbox and busy words; send PERF_TABLE v1, BW_TABLE, TEST | `the GMU accepts` the speed table, the bus table and TEST (verdict 0); votes printed as in 3.2; `gx_gdscr` 0x222001 and `sptprac` 0xd4 before and after; `sgfsr` 0; loader answers | "says no" (verdict printed) or `THE GMU REPORTS AN ERROR`: the format or a value is wrong; post-mortem runs; the stop is G7g's. Restart not expected (no new power) |
| **G8b** | 18 | step 18 gen1 part 1: first reads of GBIF (`halt`, `halt_ack`, CX side) with GX off; then halt client (bit 0) + arbiter (bit 1), wait for ack, release 0 | the two reads answered; ack 3 within 100 ms; `halt` 0 after; no `THE BUS HUNG` | a read hangs (`watch` names gbif): GBIF is GX-gated on this part, so it must only be touched with GX on; the next boot's step 4 recovers. **A hard restart is likely if the bus hangs** |
| **G8c** | 18 | step 18 part 2: SMMU context 0 / stream 0 (first writes to SMR/S2CR 0 and context 0) and the ring, SQE, scratch memory; SQE version test; the `zap_memory` board data added and its range pre-checked (no access); stop-path code of 3.1 (1) present (gen1 bit 24 release, slumber, SPTPRAC off, `need()` rule), with GX-off branches logged | `space_on` read-backs match (`smr[0]` 0x80000000, `s2cr[0]` 0); `sgfsr` 0; "the microcode passes"; zap region "outside XNU's memory"; stop: stream 0 to fault | read-back mismatch: the hypervisor keeps stream 0 (stop, rethink). Zap region inside XNU's memory: G8h blocked until the loader reserves it. No restart expected |
| **G8d ⚠ FIRST GX POWER** | 17, `adreno_gx=1` | step 16: `need(&gpu)`, `need(&gbif)` (map only), then the boot request (mailbox 0/2/2, bit 22) | ack bit 30; GX state recorded 3 times; then G7g's HFI works on top; stop: boot mode cleared, slumber ack 30, `rpmh_power_state` 0x0f, `gx_gdscr` off (by the GMU or by `gx_off`); loader answers | no ack (see 3.3). GX on but no slumber: `gx_off` takes it down after the reset (A660 order). Bus hang or reset while GX is on: **hard restart**; then the next boot's step 4 must show GX found on and the GBIF halts done |
| **G8e** | 17, `adreno_gx=1` | step 16: SPTPRAC on (only if G8d saw GX on; otherwise GPU_SET alone, 3.3) | `(status & 0x38) == 0x28` within 10 ms; stop: SPTPRAC off (status bit 2) before slumber | timeout: logged (Linux goes on); stop as G8d |
| **G8f** | 18, `adreno_gx=1` | step 18 part 3: GPU_SET (16/24), the first 3D register reads, `GBIF_HALT` / `RBBM_GBIF_HALT` 0 | ack bit 24; `rbbm_status` answers (no hang), "THE 3D CORE HAS POWER AND ANSWERS"; stop: bit 24 written, never bit 31 | no ack: GX state decides. RBBM read hangs: GX not really up (clocks off), `watch` names it; **hard restart likely** |
| **G8g** | 20, `adreno_gx=1 adreno_skip=0x81c00` (19 skipped) | step 20 gen1: the A618 register list (3.6), `CP_SQE_CNTL` 1, `CP_ME_INIT` | "THE 3D CORE TAKES COMMANDS" (read pointer = write pointer, status idle); `sgfsr` and context 0 FSR 0 | ring not read: SQE not fetched (FSR shows the address) or wrong microcode; CP fault: `CP_HW_FAULT` printed. The stop halts GBIF (`core_stuck`). Restart possible |
| **G8h** | 20, `adreno_gx=1` | step 19 gen1: zap (3.5), then step 20 as G8g | `PAS_MEM_SETUP` 0, `TRUSTZONE HAS AUTHENTICATED AND STARTED THE ZAP SHADER`; G8g's pass again; stop: "TrustZone has given it up" (unload before GX off) | `MEM_SETUP` refused: placement or size wrong; nothing was written. `AUTH_AND_RESET` refused: the image or the memory. A TZ call that never returns: **hard restart** |
| **G8i = G8 acceptance** | 21, `adreno_gx=1` | step 21 (unchanged): `CP_SET_SECURE_MODE 0`, then `CP_MEM_WRITE` 0x600dc0de | "THE 3D CORE WRITES OUR MEMORY ON COMMAND" | secure-mode exit does not retire: zap not effective; the word does not land: SMMU or AP bits (FSR/FAR printed) |
| G8x (optional) | 17 | CX collapse arms (3.1 (1)) | the loader answers after each arm | hang: hard restart; the arm that hangs names the cause |

**Order rule** (the task's):
- G8a writes only to the HFI queue (proven at G7g).
- G8b touches a new block (GBIF) without power changes.
- G8c writes only to the SMMU (proven at G7c) and our memory.
- G8d is the only sub-step whose new action can power GX, and nothing else is new in it.
- The first 3D-register access (G8f) and the first TZ call with memory (G8h) each have their own boot.

### 3.8 What is still unverified, and what G8a must settle
**G8a settles:**
1. Whether the legacy firmware takes PERF_TABLE, BW_TABLE and TEST **before** any boot OOB. Linux sends them after it.
   - If refused, the three messages move behind the boot request (they then run in G8d, which no longer changes only one
     thing). The orchestrator decides before G8d.
2. The mailbox words at rest after boot. If the firmware has written them, G8d's write must keep its other bits, and the
   brief changes from writes to read-modify-writes.
3. `ao_gpu_cx_busy_status2` and `busy_mask`, as data for issue (2).
4. Whether the PERF answer carries a payload (printed by `hfi_receive`).
5. Whether `gmu2host_intr_info` shows raw status while every GMU interrupt is masked.
   - G8a ORs every value `hfi_send` polls and prints it once. Bit 0 (a message for us) seen means raw.
   - Never seen means masked, and G8d must unmask bits 30 and 24 first (3.3). Otherwise G8d would read "no ack" on a
     request the GMU took.

**G8d settles:** which OOB powers GX, and therefore the order and content of G8e/G8f (3.3). Also whether slumber returns
0x0f.

**Unverified until their sub-step:**
- GBIF is readable with GX off (G8b);
- the hypervisor passes stream 0 / context 0 (G8c);
- the zap region is outside XNU's memory, and which XNU symbol tells (G8c);
- the A618 `RBBM_STATUS` idle pattern (G8g);
- TZ's handling of `PAS_MEM_SETUP` and `PAS_AUTH_AND_RESET` from EL1, and whether `PAS_SHUTDOWN` needs GX on (G8h);
- whether the GMU programs a GX clock at boot without a DCVS OOB (G8d measures it; DCVS is G9);
- the GPU's DDR path without a CPU-side bandwidth vote. Linux casts one via OPP/interconnect (`a6xx_gmu_set_initial_bw`,
  "Remove the bus vote" in stop); we cast none. The A618 GMU's BW table is "off" only, so the 3D core's DDR bandwidth
  relies on other masters keeping the NoC up [inferred]. It matters at G8g at the earliest;
- UBWC values for sc7180/SM7125 (G9).

### 3.9 G9 (outline only)
G9 starts from G8i's state with `adreno_keep=1`:
- `HakiosGPU` with chip id 0x06010800 and GMEM base 0x100000 (512 KiB; `UCHE_GMEM_RANGE_*` written);
- the CP protect table (`a630_protect`) and hwcg (`a615_hwcg`) added;
- frequency set by the DCVS OOB (bit 23/31) instead of the boot vote;
- UBWC registers from Linux's sc7180 data;
- the plug-in built with the A618 switch (spec 034 §2.2).

First a compute or 2D fill into a target buffer (the A660 `step_frame` blit values re-checked against Mesa's A618 path),
then CA's lock screen with `gpu=1 metal=1`. Acceptance as spec 034 G9.

## 4. Files touched
- `drivers/board/adreno.c`: every sub-step.
- G8c (data only; first used in G8h):
  - `drivers/board/board.h` (`gpu.zap_memory`);
  - `tools/boards.py` (`zap-memory` property, emitted into the table);
  - `drivers/board/adreno_profile.h` (`zap_memory` in the profile);
  - the a52q device package (`gpu { zap-memory = <base>; }`, local ignored copy and the `devices` branch, as whole
    files: spec 043 note).
- G8x only: none beyond adreno.c (a boot arg).
- `Documentation/specs/045-gpu-g8-core-power.md`: the status log after each sub-step.

## 5. Acceptance seen on the phone
**G8 is done** when one boot `cpus=2 adreno=21 adreno_gx=1 adreno_skip=0x1c00 adreno_return=1` shows, in order:
- `the GMU accepts` the speed table, the bus table and TEST;
- the boot request acknowledged, `gx_gdscr` with `GDSC_POWER_ON`, and SPTPRAC on;
- GPU_SET acknowledged, then `THE 3D CORE HAS POWER AND ANSWERS`;
- the context 0 read-backs, `sgfsr` 0;
- `TRUSTZONE HAS AUTHENTICATED AND STARTED THE ZAP SHADER`;
- `THE 3D CORE TAKES COMMANDS`;
- `THE 3D CORE WRITES OUR MEMORY ON COMMAND`;
- at the end:
  - the zap given up;
  - GPU_SET cleared with bit 24;
  - SPTPRAC off;
  - slumber `rpmh_power_state` 0x0f;
  - `gx_gdscr` off;
  - `cm3_sysreset` 1;
  - RSC asleep;
  - streams 0 and 5 to fault;
  - CX left on;
- no `THE BUS HUNG`, no reset in the 20 s watch, `over; back to the loader`, and the loader answering `getvar`.

## 6. Risks and rollback
**Risks:**
1. **First GX power (G8d).**
   - A GX rail vote from an RSC we programmed by hand, plus a GX head switch the GMU drives. A GX left on with clocks
     off, or a slumber the firmware does not complete, can stall the bus at the stop.
   - Mitigations:
     - lowest vote;
     - `gx_booted` set before the request;
     - graceful slumber, then the `gx_off` fallback (retention bit, HW_CONTROL logged);
     - `stale_stop` halts GBIF before collapsing a leftover GX.
   - A hard restart is the likely recovery if anything hangs.
2. **TrustZone with memory (G8h).** `PAS_MEM_SETUP` / `AUTH_AND_RESET` take a physical region. If that region is XNU's,
   or is touched afterwards, an xPU violation resets the SoC, possibly later and somewhere unrelated.
   - Mitigations: the G8c range pre-check, board data instead of a constant, no access before `MEM_SETUP`, unload at
     every stop.
   - A run that dies with the zap loaded leaves the region locked until the next step 19's unload or a cold restart.
3. **The post-run hang returns once the 3D core runs.** More AXI traffic (CP fetches, SMMU walks for context 0) makes the
   G7f class of hang more likely if anything in the stop powers or clocks down early.
   - Mitigations: CX and GCC stay on, the GBIF halts come before the GMU reset, and G8x looks for the cause.
4. The PERF/BW/TEST order before the boot OOB is not the references' order (G8a decides).
5. The A660 bit-31 release on gen1 [repo :3741]. It must be branched in the same change that first sets `core_is_on` on
   gen1 (G8f). It is listed in G8c's brief so that it is in place before any GX run.
6. The stock tree's `hyp_secure_alloc` for the GPU SMMU: a trapped context-0 write could reset the phone (G8c).

**Rollback.**
- Every sub-step is behind `GEN1`, the cap, and (from G8d) `adreno_gx=1`.
- Without `adreno_gx` a boot runs G7g plus the tables and the GX-free parts of step 18.
- Lowering `ADRENO_GEN1_LAST_STEP` or omitting `adreno=` returns to the previous behaviour.
- Phone state after a failed boot: the next boot's step 4 collapses CX (GMU reset, GX off, RSC asleep, streams to fault).
  A hard restart clears everything except a TrustZone-held zap region (G8h on).

## 7. Boot args
Base: `cpus=2 adreno=N adreno_return=1 adreno_skip=0x1c00`, small image `hakios-root19-gpu.apfs` (`fw-gpu/` has all
files).
- **N:** 17 (G8a, G8d, G8e, G8x), 18 (G8b, G8c, G8f), 20 (G8g, G8h), 21 (G8i).
- **`adreno_gx=1`** (new): the boot request in step 16 (G8d on). Default 0.
- **`adreno_skip=0x81c00`** for G8g (step 19 skipped); `0x1c00` otherwise.
- **`adreno_cxoff=1|2`** (new, G8x only): 1 = collapse CX at the end, GCC untouched; 2 = collapse CX and turn off the GCC
  branches it claimed.
- `adreno_stream1` and `gpu_private` are ignored on gen1 (forced 0). `adreno_watch` stays at 20 s.

## 8. Steps needing explicit permission
- **Every sub-step boot** (flash or install of the kernel, and the boot), each with the user's yes naming the sub-step and
  its new action.
- **Separately named:**
  - G8b: the first access to GBIF in the 3D block;
  - G8c: the first writes to SMMU context 0 and stream 0, plus the board-data change (`zap-memory`);
  - **G8d: the first time the 3D core can get power;**
  - G8f: the first 3D-core register access;
  - G8h: TrustZone takes physical memory (`PAS_MEM_SETUP`, `AUTH_AND_RESET`);
  - each G8x arm (a likely hard restart).
- No step writes userdata, metadata, a boot partition, or the charger.

## 9. Data hygiene
- No byte of `a630_sqe.fw`, `a618_gmu.bin` or the `a615_zap` files is in this spec or printed by the kernel.
  - The gen1 zap branch drops the A660 print of the image's first bytes.
  - The SQE check prints a boolean.
- The Samsung device tree is quoted by node names (`gpu_region`, `pil_gpu_mem`, `qcom,kgsl-hyp`, `gfx3d_user`,
  `gfx3d_secure`, `gmu_user`, `gmu_kernel`), properties' names, sizes and stream numbers only. The zap region's address
  goes into the device package's board data, not into adreno.c or this spec.
- No identity values or seeds.

## 10. Brief for G8a (the only sub-step briefed here)
Anchor each edit on its quoted old text, not on the line number alone (spec 043 rule). Change no A660 log text.

```
Milestone: GPU G8a — spec 045-gpu-g8-core-power.md
Goal: with adreno=17 on a legacy-GMU board, step 17 also reads the GMU's mailbox and busy words and sends PERF_TABLE v1,
      BW_TABLE (the A618's one-level table) and TEST after INIT and FW_VERSION, each answered with verdict 0; nothing asks
      for the 3D core's power.
Files: drivers/board/adreno.c
Edits:
 1. Line 125: keep `#define ADRENO_GEN1_LAST_STEP 17` and append to its comment, before the closing `*/`:
    `; G8a (step 17 on a legacy GMU: also PERF_TABLE v1, BW_TABLE and TEST, and reads of the mailbox; spec 045) at the same cap`
 2. Directly after the line
        #define GMU_AO_GPU_CX_BUSY_STATUS GMU_WORD(0x930c)
    add:
        #define GMU_AO_GPU_CX_BUSY_STATUS2 GMU_WORD(0x930d)     /* a6xx_gmu.xml */
        #define GMU_AO_GPU_CX_BUSY_MASK GMU_WORD(0x930e)
        #define GMU_BOOT_SLUMBER_OPTION GMU_WORD(0x23f8)        /* in the data memory: the legacy GMU's mailbox (a6xx_gmu.xml) */
        #define GMU_GX_VOTE_IDX         GMU_WORD(0x23f9)
        #define GMU_MX_VOTE_IDX         GMU_WORD(0x23fa)
 3. Directly after the line
        #define HFI_PERF_TABLE          4
    add:
        #define HFI_TEST                5               /* the legacy GMU's: no more messages until the next boot (a6xx_hfi.h) */
 4. Directly after the end of struct hfi_bw_table, i.e. after
        	uint32_t cnoc_address[6], cnoc_data[2][6], ddr_address[8], ddr_data[16][8];
        };
    add:
        /* the legacy GMU's table of speeds (a6xx_hfi.h a6xx_hfi_msg_perf_table_v1): two words a level, 43 in all */
        struct hfi_perf_table_v1 {
        	uint32_t header, gpu_levels, gmu_levels;
        	struct {
        		uint32_t vote, khz;
        	} gpu[16], gmu[4];
        };
 5. Directly before the comment that begins
        /*
         * The legacy GMU's first messages (Linux a6xx_hfi_start_v1; spec 044 section 3.4, G7g):
    add the prototype (rail_vote is defined further down):
        static bool rail_vote(uint32_t level, const uint16_t *rail, unsigned rail_levels, const uint16_t *mx,
            unsigned mx_levels, uint32_t *vote);
 6. Directly after the line
        static uint32_t hfi_number;
    add:
        static uint32_t hfi_info_seen;          /* every gmu2host_intr_info value hfi_send() polled, OR-ed (spec 045, G8a) */
    and in hfi_send(), directly after the line
        		waiting = rd(gmu.base + GMU_GMU2HOST_INTR_INFO);
    add:
        		hfi_info_seen |= waiting;
 7. In hfi_start_legacy():
    a. Replace the declarations
        	uint32_t init[5] = { 0, 0, GMU_GEN1_DEBUG_ADDRESS, GMU_GEN1_BUFFER_SIZE, 1 };
        	uint32_t version[2] = { 0, 0x100a0000 };
       with
        	uint32_t init[5] = { 0, 0, GMU_GEN1_DEBUG_ADDRESS, GMU_GEN1_BUFFER_SIZE, 1 };
        	uint32_t version[2] = { 0, 0x100a0000 };
        	uint32_t test[1] = { 0 };
        	static struct hfi_perf_table_v1 perf;
        	static struct hfi_bw_table bw;
        	static const uint32_t linux_bw[4] = { 0x50000, 0x5003c, 0x5000c, 0x5007c };      /* a618_build_bw_table */
        	uint16_t gfx[16], cx[16], mx[16];
        	unsigned gfx_levels = 0, cx_levels = 0, mx_levels = 0;
    b. Replace the announce text
        	announce("send the legacy GMU its first messages: INIT (its debug buffer, cold boot), then FW_VERSION (the protocol's version); "
        	    "nothing that asks for the 3D core");
       with
        	announce("send the legacy GMU its first messages: INIT (its debug buffer, cold boot), FW_VERSION, then its tables: "
        	    "PERF_TABLE v1 (speeds and votes), BW_TABLE (the A618's one level) and TEST; nothing that asks for the 3D core");
    c. Replace
        	get(&gpucc, "gx_gdscr", GPUCC_GX_GDSCR);
        	if (!hfi_send("INIT", 0, init, 5) || !hfi_send("FW_VERSION", 1, version, 2)) {
        		return false;
        	}
       with
        	get(&gpucc, "gx_gdscr", GPUCC_GX_GDSCR);
        	get(&gmu, "boot_slumber_option (mailbox, at rest)", GMU_BOOT_SLUMBER_OPTION);
        	get(&gmu, "gx_vote_idx (mailbox, at rest)", GMU_GX_VOTE_IDX);
        	get(&gmu, "mx_vote_idx (mailbox, at rest)", GMU_MX_VOTE_IDX);
        	get(&gmu, "ao_gpu_cx_busy_status", GMU_AO_GPU_CX_BUSY_STATUS);
        	get(&gmu, "ao_gpu_cx_busy_status2", GMU_AO_GPU_CX_BUSY_STATUS2);
        	get(&gmu, "ao_gpu_cx_busy_mask", GMU_AO_GPU_CX_BUSY_MASK);
        	if (!hfi_send("INIT", 0, init, 5) || !hfi_send("FW_VERSION", 1, version, 2)) {
        		return false;
        	}

        	/* G8a: the tables (Linux a6xx_hfi_send_perf_table_v1, a618_build_bw_table, a6xx_hfi_send_test; spec 045 section 3.2) */
        	if (gpu_profile->speed_count > 16 || !rpmh_resource("gfx.lvl", gfx, &gfx_levels) ||
        	    !rpmh_resource("cx.lvl", cx, &cx_levels) || !rpmh_resource("mx.lvl", mx, &mx_levels)) {
        		printf("adreno: %u: RPMh's list lacks one of the rails, or too many speeds\n", step);
        		return false;
        	}
        	perf.gpu_levels = gpu_profile->speed_count;     /* (speeds[0] is "off", as Linux's table) */
        	for (unsigned i = 0; i < perf.gpu_levels; i++) {
        		perf.gpu[i].khz = gpu_profile->speeds[i].khz;
        		if (!rail_vote(gpu_profile->speeds[i].level, gfx, gfx_levels, mx, mx_levels, &perf.gpu[i].vote)) {
        			printf("adreno: %u: RPMh has no level %u for the 3D core's rail\n", step, gpu_profile->speeds[i].level);
        			return false;
        		}
        	}
        	perf.gmu_levels = 2;
        	perf.gmu[0].khz = 0;
        	perf.gmu[1].khz = 200000;
        	if (!rail_vote(0, cx, cx_levels, mx, mx_levels, &perf.gmu[0].vote) ||
        	    !rail_vote(48, cx, cx_levels, mx, mx_levels, &perf.gmu[1].vote)) {
        		return false;
        	}
        	printf("adreno: %u: votes (v1): 3D core %#x %#x %#x %#x (%u levels), GMU %#x %#x\n", step, perf.gpu[0].vote,
        	    perf.gpu[1].vote, perf.gpu[2].vote, perf.gpu[3].vote, perf.gpu_levels, perf.gmu[0].vote, perf.gmu[1].vote);
        	bw.levels = 1;
        	bw.ddr_commands = 3;
        	bw.ddr_wait = 1;
        	bw.ddr_address[0] = rpmh_resource("MC0", NULL, NULL);
        	bw.ddr_address[1] = rpmh_resource("SH0", NULL, NULL);
        	bw.ddr_address[2] = rpmh_resource("ACV", NULL, NULL);
        	bw.ddr_data[0][0] = bw.ddr_data[0][1] = bw.ddr_data[0][2] = 0x40000000;
        	bw.cnoc_commands = 1;
        	bw.cnoc_wait = 1;
        	bw.cnoc_address[0] = rpmh_resource("SN12", NULL, NULL);
        	bw.cnoc_data[0][0] = 0x40000000;
        	bw.cnoc_data[1][0] = 0x60000001;
        	printf("adreno: %u: RPMh's bus resources: MC0 %#x, SH0 %#x, ACV %#x, SN12 %#x (Linux's A618 table: 0x50000, 0x5003c, "
        	    "0x5000c, 0x5007c)\n", step, bw.ddr_address[0], bw.ddr_address[1], bw.ddr_address[2], bw.cnoc_address[0]);
        	if (bw.ddr_address[0] != linux_bw[0] || bw.ddr_address[1] != linux_bw[1] || bw.ddr_address[2] != linux_bw[2] ||
        	    bw.cnoc_address[0] != linux_bw[3]) {
        		printf("adreno: %u: the bus resources are not Linux's A618 ones: not sending the table\n", step);
        		return false;
        	}
        	if (!hfi_send("the table of speeds (v1)", HFI_PERF_TABLE, &perf.header, sizeof(perf) / 4) ||
        	    !hfi_send("the table of bus votes (one level)", HFI_BW_TABLE, &bw.header, sizeof(bw) / 4) ||
        	    !hfi_send("TEST", HFI_TEST, test, 1)) {
        		return false;
        	}
        	get(&gmu, "boot_slumber_option (mailbox, after the tables)", GMU_BOOT_SLUMBER_OPTION);
        	get(&gmu, "gx_vote_idx (mailbox, after the tables)", GMU_GX_VOTE_IDX);
        	get(&gmu, "mx_vote_idx (mailbox, after the tables)", GMU_MX_VOTE_IDX);
        	get(&gmu, "ao_gpu_cx_busy_status", GMU_AO_GPU_CX_BUSY_STATUS);
    d. Replace
        	printf("adreno: %u: THE LEGACY GMU ANSWERS ITS FIRST MESSAGES: INIT and FW_VERSION accepted\n", step);
       with
        	printf("adreno: %u: gmu2host_intr_info bits seen while its interrupts are masked: %#x (%s)\n", step, hfi_info_seen,
        	    (hfi_info_seen & 1) ? "bit 0 seen: it shows raw status" : "bit 0 never seen: it may show masked status");
        	printf("adreno: %u: THE LEGACY GMU ANSWERS ITS FIRST MESSAGES: INIT, FW_VERSION, PERF_TABLE v1, BW_TABLE and TEST "
        	    "accepted; the 3D core not asked for\n", step);
    (gpu_profile is non-NULL whenever GEN1 is true. sizeof(perf) / 4 must be 43 and sizeof(bw) / 4 must be 160: both fit
    the header's 8-bit size field. Keep the existing lines after 7.c unchanged: the gx_gdscr, sptprac_pwr_clk_status and
    sgfsr reads, and the return.)
Do not:
 - write the mailbox words (BOOT_SLUMBER_OPTION, GX_VOTE_IDX, MX_VOTE_IDX) or any DCVS word; set any host2gmu_intr_set bit
   other than what hfi_send writes (bit 0);
 - change hfi_send() beyond the one OR line of edit 6;
 - touch gmu_start_legacy (step 16), step_core_space and later steps, the stop paths, the A660 body of step_core_power
   (its struct hfi_perf_table and its BW fill stay as they are), or any A660 log text;
 - change the cap, board data, board.h, boards.py or adreno_profile.h;
 - print any firmware word.
Build: kernel/assemble.sh then kernel/build.sh (as in spec 043 (c)(3)); no warning in adreno.c.
Report: changed files, build result, the diff hunks, and any deviation from this brief.
```

**G8a acceptance** (with the user's yes for the boot): `cpus=2 adreno=17 adreno_skip=0x1c00 adreno_return=1`, small
image `hakios-root19-gpu.apfs`.
- As G7g: firmware runs, queues up, `the GMU accepts INIT`, `the GMU accepts FW_VERSION`.
- The mailbox and busy words printed (values recorded in the status log).
- `votes (v1): 3D core 0 0x400202 0x800203 0xc00204 (4 levels), GMU 0 0x400202`.
- `RPMh's bus resources: MC0 0x50000, SH0 0x5003c, ACV 0x5000c, SN12 0x5007c`.
- `the GMU accepts the table of speeds (v1)`, `the GMU accepts the table of bus votes (one level)`, `the GMU accepts
  TEST`, then `THE LEGACY GMU ANSWERS ITS FIRST MESSAGES: ... accepted`.
- `gmu2host_intr_info bits seen while its interrupts are masked: ...`: the value and whether bit 0 was seen are recorded
  in the status log. G8d's brief depends on it (3.3, 3.8 item 5).
- `gx_gdscr` 0x222001 and `sptprac_pwr_clk_status` 0xd4 at the end; `sgfsr` 0.
- 20 s watch passed, clean return, the loader answers `getvar`.
- If TEST alone is unanswered, record it and stop for the orchestrator (3.2 rule).

## Sources
Every fact above carries its source label with file and function. In short:
- **Repo:** `drivers/board/adreno.c` (lines as cited), `adreno_profile.h`, `board.h`, `cmd_db.h`; specs 034, 043, 044.
- **Local:** `a615_zap.*` and `a630_sqe.fw` (structure and the Linux version test as a boolean); stock a52q tree node,
  alias and property names, and stream numbers (section 9 lists them).
- **Public (Linux v6.17):** `a6xx_gmu.c`, `a6xx_hfi.c`/`.h`, `a6xx_gpu.c`/`.h`, `adreno_gpu.c`, `a6xx_catalog.c`,
  `msm_gpu.h`, `mdt_loader.c`, the register xml files, `sc7180.dtsi`.
- **Vendor (LineageOS android_kernel_xiaomi_sm6250, lineage-22.2):** `adreno_a6xx_gmu.c`, `adreno_a6xx.c`, `adreno.c`
  (`_adreno_start`), `kgsl_gmu.c`/`.h`, `kgsl_gmu_core.h` (`enum oob_request`), `kgsl_hfi.c`, `a6xx_reg.h`.

## Status log
- 2026-12-03: design written; nothing built, booted or written to the phone.
  - Findings:
    - two OOB requests can power GX on the legacy GMU (boot, bit 22/30; GPU_SET, bit 16/24). G8d isolates the boot
      request;
    - the A660 stop releases the core with bit 31, which on gen1 is the DCVS ack: it must be branched before
      `core_is_on` is set on gen1;
    - the zap image is one relocatable segment (paddr 0x5000, 0x7c0 bytes), so `PAS_MEM_SETUP` is (13, region, 0x1000).
      The region comes from the stock tree's 8 KiB `gpu_region` and must become board data;
    - several A660 step-20 values are wrong for the A618 (3.6);
    - `ao_gpu_cx_busy_status` 0x71000000: bit 23 (Linux's busy bit) is clear, bit 30 is `CX_GX_CPU_BUSY_IGN_AHB`, and bits
      24, 28, 29 have no public name;
    - candidate cause of the G7f post-run hang: the GCC branch disables after the CX collapse with no GBIF halt
      (experiment G8x, three arms).
  - Sub-steps G8a to G8i defined; G8d is the first GX power.

  Next: the orchestrator hands the G8a brief (section 10); the G8a boot waits for the user's yes.
- 2026-12-03 (G8a, `cpus=2 adreno=17 adreno_skip=0x1c00 adreno_return=1`, small image `hakios-root19-gpu.apfs`; **ACCEPTED**). Applied from section 10 by a small-model implementor reading the brief from this file (one file, 89 lines added; the orchestrator read the diff; build: no error, no warning in adreno.c; `sizeof(perf)/4` 43 and `sizeof(bw)/4` 160 as the spec says). Booted: firmware runs, queues up (as G7g), INIT and FW_VERSION accepted again, then **"votes (v1): 3D core 0 0x400202 0x800203 0xc00204 (4 levels), GMU 0 0x400202"** (as predicted in 044), **"RPMh's bus resources: MC0 0x50000, SH0 0x5003c, ACV 0x5000c, SN12 0x5007c"** (exactly Linux's A618 table), and **the GMU accepted the table of speeds (v1), the table of bus votes (one level) and TEST, all with verdict 0** (the acks: `0x22047e 0x300004 0`, `0x32047e 0x400003 0`, `0x42047e 0x500005 0`, the payload word 0x0e550e55 in each, a constant of the firmware; the FW_VERSION ack payload 0x10110000 as in G7g). "THE LEGACY GMU ANSWERS ITS FIRST MESSAGES: INIT, FW_VERSION, PERF_TABLE v1, BW_TABLE and TEST accepted; the 3D core not asked for". **GX stayed off**: `gx_gdscr` 0x222001, `sptprac_pwr_clk_status` 0xd4, `sgfsr` 0; clean return; 20 s watch; **the loader answered** afterwards (CX left on). **The three questions G8a had to settle**: (1) *does the firmware take the tables before any boot request*: **yes**, all of them with verdict 0 with the mailbox untouched; (2) *the mailbox at rest* (the data memory at GMU + 0x23f8 .. 0x23fa, here 0x5072fe0..8): `boot_slumber_option` 0, `gx_vote_idx` 0, `mx_vote_idx` 0, unchanged after the tables; (3) *does `gmu2host_intr_info` show raw status while the interrupts are masked*: **yes, raw**: bit 0 was seen with both masks at ~0 (the OR of every value polled was 0x1), so G8d does NOT need to unmask bits 30 and 24 first to see its acknowledgement. **Busy words**: `ao_gpu_cx_busy_status` 0x30000000 before the messages and 0x71000000 after them (so the 0x71000000 seen in G7f appears once the firmware has talked, not when it starts); `ao_gpu_cx_busy_status2` 0x12 and `ao_gpu_cx_busy_mask` 0, both read once, not yet interpreted: bit 23 (Linux's busy test) is clear in both values, bit 30 is `CX_GX_CPU_BUSY_IGN_AHB`. **Next: G8b** (the first GBIF reads with GX off, then a halt and release handshake; needs its own brief and a yes).
- 2026-12-03 (G8b, `cpus=2 adreno=18 adreno_skip=0x1c00 adreno_return=1`, small image `hakios-root19-gpu.apfs`; **ACCEPTED, with the limit below**). No G8b brief was in this spec: the orchestrator wrote and applied it directly (section 3.7 row: step 18 on a legacy GMU is, so far, `gbif_probe_legacy()`; cap 18; build: no error, no warning in adreno.c; the first build failed for want of a forward declaration, fixed). With `gx_gdscr` 0x222001 (**3D core off**, checked first; the function refuses if GX has power) it makes the first accesses to the 3D core's block on this phone, all through the watched `get`/`put`/`wait_for`: **GBIF at 0x500f000 (the 3D block + 0x3c00 words) answers with GX off**: `halt` (0x500f114) 0, `halt_ack` (0x500f118) **0x3**, `scache_cntl0` (0x500f004) 0; then `halt` 1 (client): `halt_ack` 0x3; `halt` 2 (arbiter): `halt_ack` 0x3; `halt` 0 (released): reads back 0, `halt_ack` 0x3. "THE 3D CORE'S BUS INTERFACE ANSWERS WITH THE 3D CORE OFF: halted and released, acknowledgement 0x3". No hang, no `THE BUS HUNG`, no panic; 20 s watch; clean return; **the loader answered** afterwards (CX left on). **The limit: `halt_ack` already reads 0x3 before anything is halted**, and stays 0x3 through the halt and the release, so with GX off the ack bits are just "idle" status: **this run proves GBIF's registers are readable and writable with GX off, not that its halt handshake responds**; the handshake can only be tested with GX powered (G8d to G8f), and `core_bus_halt()`'s wait loops will pass instantly there too if the bits are always set: a check of the real behaviour needs a read of `halt_ack` with `halt` 0 while GX is on. The answer to the spec's question (3.8: "GBIF is readable with GX off") is **yes**: the stop paths and `stale_stop` can halt the CX side of the bus interface even when GX is off, which is what the CX-collapse experiments (G8x arm 3, spec 045 3.1 (1)) need. **Next: G8c** (SMMU context 0 for the 3D core, the ring, microcode and scratch memory, the zap region check; needs its own brief and a yes).
- 2026-12-03 (G8c, `cpus=2 adreno=18 adreno_skip=0x1c00 adreno_return=1`, small image `hakios-root19-gpu.apfs`; **ACCEPTED**). No G8c brief was in this spec: the orchestrator wrote it from sections 3.4 and 3.5 and split it: a small-model implementor added the board key **`zap-memory`** (optional, 4096-aligned, below 4 GiB; `board.h` gpu struct, `tools/boards.py` schema, check and generated C, `adreno_profile.h`, the local `board.dts`; `tools/boards.py check`: `3 boards, 3 SoCs: ok`), and the orchestrator wrote `core_space_legacy()` in `adreno.c` (step 18 on a legacy GMU is now `gbif_probe_legacy() && core_space_legacy()`; cap stays 18; build: no error, no warning in adreno.c). **The A52's zap region**, from the stock tree's reserved-memory node (`gpu_region@93b15000`, `no-map`, 0x2000 bytes, the zap node's `memory-region`): **0x93b15000**, set in the a52q `board.dts` gpu block (the A660 code's constant 0x8b71a000 was another phone's). **Pre-check, no access to the region**: it is only 4 KB aligned and this kernel's pages are 16 KB, so the check covers the whole pages that hold it (0x93b14000..0x93b17fff) with `pmap_valid_page`: **"XNU does not manage them (outside its memory): it can be given to TrustZone"**. (Neighbouring reserved regions share those 16 KB pages, so TrustZone locking the region does not take memory away from XNU.) **3D core memory and SMMU**: ring 0x01000000 (32 KB), microcode 0x01100000 (the 32304-byte `a630_sqe.fw` minus its first word: 32300 bytes, read-only for the core), scratch 0x01200000; then `space_on` for context 0 and stream 0 with mask 0: **`smr[0]` 0x80000000 (valid, stream 0, mask 0), `s2cr[0]` 0 (context 0), `cbar[0]` 0x1f300, `cba2r[0]` 0x1, context 0 `sctlr` 0x1127 (on, with the serve-after-fault bit), `ttbr0` 0x1f9956000 (our table, tagged context 0), `tcr` 0x803519, `tcr2` 0x38011, `cb fsr` 0x400 (format bit only), `sgfsr` 0**: the hypervisor takes stream 0 / context 0 as it took stream 5 / context 1 (the open question of 3.4: no refusal, no "did not take what was written", no SMMU fault). "THE 3D CORE'S SMMU CONTEXT IS SET UP ... nothing runs". GX stayed off (`gx_gdscr` 0x222001, checked first by the G8b probe which runs before it), 20 s watch passed, the stream was taken down at the stop, clean return, **the loader answered**. **Not done, deliberately**: (1) the microcode version check of 3.4 ("the Linux test for a630_sqe.fw"): its exact condition is not in this spec and was not invented; the microcode's first word is not printed (firmware); Linux refuses a microcode that is too old, so G8g must add the check before it starts the processor; (2) the stop-path code of 3.1 (1) (the bit-24 release, slumber, SPTPRAC off, `need()` rule): it is for a run that has powered GX, so it goes with G8d, the first sub-step that can. **Next: G8d, the first GX power** (needs its own brief and your yes: the boot request behind the new boot arg `adreno_gx=1`, with its stop-path support; the riskiest sub-step of G8, hard restart likely if the bus hangs).
- 2026-12-03 (**G8d: THE FIRST POWER OF THE 3D CORE ON THIS PHONE**, `cpus=2 adreno=17 adreno_gx=1 adreno_skip=0x1c00 adreno_return=1`, small image `hakios-root19-gpu.apfs`; **ACCEPTED**). No G8d brief was in this spec: the orchestrator wrote and applied it directly from 3.1 (1) and 3.3 (build: no error, no warning in adreno.c; two compile fixes on the way). New: boot arg `adreno_gx=1` (documented in the file header and `Documentation/boot-args.md`), `gx_booted`, `gmu_boot_oob_legacy()` called in step 16 right after "THE LEGACY GMU'S FIRMWARE RUNS" and before `HFI_CTRL_INIT` (`need(&gpu)` and `need(&gbif)` first: the mapping rule; mailbox `boot_slumber_option` 0, `gx_vote_idx` 2, `mx_vote_idx` 2 written and read back; `gx_booted` set BEFORE the request; request = `host2gmu_intr_set` bit 22; poll `gmu2host_intr_info` bit 30; `gx_report()` snapshots at once, 1 ms and 100 ms later); stop path: `gmu_slumber_legacy()` (leave boot mode bit 30, `boot_slumber_option` 1, request bit 22, wait for the ack, clear it, read the state), then `gmu_force_off_legacy()`, `cm3_sysreset` 1, the bus interface halt (`core_bus_halt(GX on?)`), `gx_off()` as before; `stale_stop` halts the bus interface before collapsing a GX it finds with power; `hakios_adreno_quiesce` does the same when `gx_booted` and GX has power. **Result, with `gx_gdscr` 0x222001 (off), `sptprac_pwr_clk_status` 0xd4 and `rpmh_power_state` 0xf before the request: "gmu2host_intr_info 0x40000000 after the request: THE GMU ANSWERED THE BOOT REQUEST (bit 30)", `gx_gdscr` 0xf8222000 ("THE 3D CORE'S SWITCH SAYS IT HAS POWER": bit 31 set), `sptprac_pwr_clk_status` 0x28 (bits 3 and 5: the 3D core's SPTPRAC is ON; the GMU did this itself, no separate G8e write was needed), `rpmh_power_state` 0xf, `gx_domain_misc` 0x3c0000 (was 0x1), the measured `gx_gfx3d` clock 9,600,108 Hz and `gx_gmu` 0 Hz, `sgfsr` 0.** The three snapshots (at once, 1 ms, 100 ms) were identical: the state is stable. With GX on, G7g's HFI exchange and all of G8a's table messages (INIT, FW_VERSION, PERF_TABLE v1, BW_TABLE, TEST) were accepted as before, and the 20 s watch passed with the 3D core powered. **No 3D-core register was touched** (only the GMU block, the GPU clock controller and the SMMU global status). **The stop**: "the slumber request: gmu2host_intr_info 0x800000 (NOT ANSWERED within 10 ms)": bit 30 was not seen (the value read has bit 23 set instead); yet the GMU DID take the core down: right after it `rpmh_power_state` 0xf, `sptprac_pwr_clk_status` 0xd4 (SPTPRAC off), `ao_gpu_cx_busy_status` 0x30000000 (back to its rest value) and **`gx_gdscr` 0x222801 (bit 31 clear: GX off; bit 11 set: the retention bit, written by the GMU)**; the force-off, `cm3_sysreset` 1 and the bus interface halt followed ("the bus interface halt: acknowledged"), `gx_gdscr` stayed 0x222801, RSC asleep (0x1010006), streams to fault, CX left on, "adreno: over; back to the loader", **and the loader answered afterwards** (`getvar` = xnuloader). So: (1) a legacy GMU powers the A618's 3D core on request with the lowest vote, no hard restart, no bus hang; (2) the answer to the slumber request is not bit 30 of `gmu2host_intr_info` within 10 ms (maybe later, maybe another bit: bit 23 was set: to find in `a6xx_gmu.xml`), but the effect (GX collapsed by the GMU) is there, so for the stop the bit is not needed; to be read properly before the stop is called final; (3) **GX's switch is reported by the GMU after the request, and GX stays ON between the boot request and the slumber**: the 3D core's registers can now be read (G8f's GPU_SET may not be needed to power it: the boot request did; G8f must still send GPU_SET as the vendor does before the core is used, and the reads must happen while GX is on); (4) the G8e plan (SPTPRAC on by a write to GMU word 0x81) is **not needed**: the GMU enabled SPTPRAC itself (status 0x28); do NOT write it. **Open before G8f**: `gx_domain_misc` 0x3c0000 and the retention bit at the end are not interpreted; the post-run CX hang is not looked at (CX still left on). **Next: G8f** (the first 3D-core register reads, with GX on; GPU_SET per the vendor; needs its own brief and a yes; the first access to RBBM: a hang there needs a hard restart).
- 2026-12-03 (**G8f: THE FIRST READS OF THE 3D CORE'S REGISTERS**, `cpus=2 adreno=18 adreno_gx=1 adreno_skip=0x1c00 adreno_return=1`, small image `hakios-root19-gpu.apfs`; **ACCEPTED, with an open question**). No G8f brief was in this spec: the orchestrator wrote and applied it directly from 3.3 (build: no error, no warning in adreno.c). Step 18 on a legacy GMU is now: the G8b bus-interface probe only for a core WITHOUT power (it refuses a powered one), then `core_space_legacy()` (G8c), then new `gpu_set_legacy()`: with `adreno_gx=1`, GX reading as powered, GPU_SET (`host2gmu_intr_set` bit 16, `core_is_on` set first so the stop releases it), the answer from bit 24 of `gmu2host_intr_info`, then four reads of the 3D core's own registers, each watched, then the two bus-interface halt registers written 0 and read back. The release of GPU_SET in `gpu_block_stop` is now bit 24 on a legacy GMU (bit 31 is that GMU's DCVS ack: it is the A660 code's value). **Result**: with `gx_gdscr` 0xf8222800 (GX has power; bit 11 retention set), **"THE GMU ANSWERED GPU_SET (gmu2host_intr_info 0x1000000)"** (bit 24); **the first reads of the 3D core's registers answered, no stall, no `THE BUS HUNG`**: `rbbm_status` (0x5000840) **0x1**, `rbbm_int_0_status` (0x5000804) 0, `rbbm_clock_cntl` (0x50002b8) 0, `cp_rb_base` (0x5002000) 0; GBIF `halt` (0x500f114) 0; `sgfsr` 0, no SMMU fault. "THE 3D CORE HAS POWER AND ANSWERS: its registers read; nothing runs". **The open question**: the two registers `rbbm_gbif_halt` (0x5000058) and `rbbm_gbif_halt_ack` (0x500005c), read back after writing the first to 0, both return **0xdeafbead**, a pattern that is not a value of a register (the bus answers it for an address that has nothing, or whose block is not ready): so either these two registers (word 0x16 and 0x17 of the 3D block, the A660's `RBBM_GBIF_HALT`) do not exist on the A618's GX block, or they only answer once the core's clocks are on (the `rbbm_clock_cntl` is 0). Consequences: (1) their writes in G8f may have gone nowhere; (2) **`core_bus_halt(true)` (the GX-side halt, used by the stop paths when GX has power) waits for ack bit 0 of this register: it reads 0xdeafbead, whose bit 0 is 1, so the wait passes at once and proves nothing**; the halt handshake of the 3D core's own side is therefore NOT verified; the CX side (GBIF at 0x500f000) is, with GX on or off, but its ack also reads 0x3 at rest (G8b). Do not rely on these acknowledgements for G8g onwards: either find where the A618's GX-side halt lives (Linux's a6xx_bus_clear_pending_transactions uses `REG_A6XX_RBBM_GBIF_HALT` for GBIF parts when the core is on: its address on this part may differ) or accept that the stop's order (slumber first) is what protects the bus. **The stop** this time: "the slumber request: gmu2host_intr_info 0x40000000 (answered)" (bit 30 seen, unlike G8d), `rpmh_power_state` 0xf, `gx_gdscr` 0x222801 (GX off), the bus interface halt acknowledged, RSC asleep, streams to fault, CX left on, clean return, **the loader answered**. The 20 s watch passed with GX powered and the core held by GPU_SET. **Next: G8g** (the A618's register list, the microcode start and `CP_ME_INIT`: the first writes to the 3D core; it needs its own brief, the microcode version check that G8c left out, and a yes; the zap shader (G8h) is still to come, so the core stays in its secure mode: Linux shows CP_ME_INIT works in that mode).
- 2026-12-03 (**G8g: THE 3D CORE TAKES COMMANDS**, `cpus=2 adreno=20 adreno_gx=1 adreno_skip=0x81c00 adreno_return=1` (step 19 skipped), small image `hakios-root19-gpu.apfs`; **ACCEPTED**). No G8g brief was in this spec: the orchestrator wrote and applied it directly from 3.6 (build: no error, no warning in adreno.c). New `core_start_legacy()` (step 20 on a legacy GMU; it needs the core powered and held by GPU_SET, adreno_gx=1, and its SMMU context): **the microcode version check of Linux's `a6xx_ucode_check_version` for `a630_sqe.fw`** (read from Linux v6.17 for this: on the microcode copy, which is the file minus its first word, as Linux's buffer is: `((w0 & 0xf) == 0xa && (w2 & 0xf) >= 1) || (w0 & 0xfff) >= 0x190`; only the verdict is printed): **"the microcode passes Linux's version check"**; then the A618 register list of 3.6 (the bus interface halts 0, the secure video registers, the 12 address modes, `RBBM_VBIF_CLIENT_QOS_CNTL` 3, the UCHE ranges and filters, `CP_ROQ_THRESHOLDS_2` 0x010000c0 and `_1` 0x8040362c, `CP_MEM_POOL_SIZE` 128, `PC_DBG_ECO_CNTL` the profile's primitive FIFO alone, `CP_AHB_CNTL` 1, the hang interrupt, `UCHE_CLIENT_PF`; NOT written: the A660's memory-bus QoS, LPAC FIFO, chicken register, APRIV, Mesa ECO value, clock gating, CP protection, UBWC), then `CP_SQE_INSTR_BASE` (reads back 0x1100000), `CP_RB_BASE` (0x1000000), `CP_RB_CNTL` (**0x0800020c** = 12 | 2 << 8 | 1 << 27), `CP_SQE_CNTL` 1 with `core_runs` set first. **After the start: status 0x1, interrupts 0, command processor fault 0, interrupts 0, protection 0, ring read up to 0, `sgfsr` 0, no SMMU fault on context 0**; then `CP_ME_INIT` (8 words) on the ring: **"the 3D core has done it (ring read up to 9, status 0x1)"** and **"THE 3D CORE TAKES COMMANDS"**: the command processor fetched its microcode and our ring through SMMU context 0 and consumed the whole packet (9 words: header and 8). No hang, no reset, no panic. **Safety fix in the same change**: step 19 (the zap shader) is still the A660 code with the other phone's memory address hard-coded; on a legacy GMU it now returns at once ("the zap shader is not loaded on a legacy GMU yet") so that no run, with or without the skip mask, can hand TrustZone that address before G8h. **The stop with the command processor running**: GPU_SET released with bit 24, "the slumber request: gmu2host_intr_info 0x40000000 (answered)", `rpmh_power_state` 0xf, `gx_gdscr` 0x222801 (GX off), "the bus interface halt: acknowledged", RSC asleep, streams to fault, CX left on, clean return, **the loader answered**. Not yet looked at: whether the 3D core's own GX-side bus halt works (`rbbm_gbif_halt` reads 0xdeafbead, see the G8f entry), what `rbbm_status` 0x1 means (bit 0 is probably the always-idle bit that the idle test masks), and the microcode was never checked past this version test. **Next: G8h** (the zap shader: `PAS_MEM_SETUP` and `PAS_AUTH_AND_RESET` with the A52's zap-memory 0x93b15000, then step 20 again; needs its own brief and a yes: TrustZone takes physical memory, the riskiest TrustZone interaction; an xPU violation resets the SoC, possibly later and elsewhere).
- 2026-12-03 (**G8h, first attempt: THE KERNEL HUNG INSIDE TRUSTZONE**, `cpus=2 adreno=20 adreno_gx=1 adreno_zap=1 adreno_skip=0x1c00 adreno_return=1`; **NOT ACCEPTED; a hard restart (Power + Volume Down) is needed**). New in the code (build: no error, no warning in adreno.c): boot arg `adreno_zap=1` (default 0: without it step 19 does nothing on a legacy GMU, so no run can hand TrustZone memory by accident), `zap_load_legacy()` (the segment file's name made from the profile's `.mdt` name: `a615_zap.b02`; the sequence of 3.5: `PAS_SHUTDOWN` to give up a leftover, `PAS_INIT_IMAGE` (the header), `PAS_MEM_SETUP` (13, the board's zap-memory 0x93b15000, 0x1000), map the region only after that returned 0 (checked in the XNU source: `io_map` returns the mapping plus the in-page offset, so the write lands at 0x93b15000, not in the neighbours), write the image zero-filled to 0x1000, `PAS_AUTH_AND_RESET`; nothing of the image printed); the stop gives the shader back (`PAS_SHUTDOWN`) BEFORE GPU_SET is released and the GMU slumbers, as 3.1 (1) says. **What happened**: everything up to step 18 ran as in G8g (the boot request answered, GPU_SET answered, SMMU context 0, "THE 3D CORE HAS POWER AND ANSWERS", the zap region "outside its memory"); step 19 opened `fw-gpu/a615_zap.b02` (1984 bytes), then **"about to ask TrustZone to give up the zap shader: smc 0x42000206, arguments 0xd"** was the last line the kernel logged: **the SMC never returned.** The log stayed at the same size (41,296 bytes, heartbeat 1) for more than two minutes while the loader on the other core went on answering fastboot (`xnuloader`). So `PAS_SHUTDOWN` for the GPU, which TrustZone answered with 0 "with or without a shader" in the A660 experience (spec 043 / 3.5), **does not return when the 3D core has power (GX on, GMU running, GPU_SET held)** on this phone. Nothing else was called: no `PAS_MEM_SETUP`, no write to the zap region, no `PAS_AUTH_AND_RESET`. **Conclusions and the next steps** (for the orchestrator): (1) the first "give up a leftover" call is a precaution this phone does not need on a fresh start and it is what hung: drop it for the first load; (2) **the unload at the stop is the same call and may hang the same way** while the core has power; the stop therefore must NOT call it with GX powered until it is shown safe: it needs its own experiment with GX OFF (G8h0: only `PAS_SHUTDOWN` at the very start of a run, before the boot request, to see that it returns when the core has no power; and then, separately, with the core powered but no zap loaded); (3) a hang in an SMC cannot be recovered from the kernel: every such experiment costs a hard restart and must be run one question at a time; (4) the order in the vendor driver (zap before the command processor, after the power request) is not contradicted: the question is only the unload.
- 2026-12-03/04 (**INCIDENT after G8h's first attempt: bootloop, then a restore to LineageOS**). (1) The hang inside `PAS_SHUTDOWN` needed a hard restart (Power + Volume Down). After it, **the phone looped: Samsung logo, then a restart, before the loader appeared** (`xnuloader` never enumerated; download mode and the Lineage recovery still worked, the battery read 100%). (2) **Tried, in order, none of which helped**: re-flash of the same loader image (`boot-m4-rebased.img`); the stock/Lineage `boot.img` (Android's kernel starts, fails for want of a valid userdata, and falls back to the recovery's "Can't load Android system": so the BOOT partition path, the storage and the hardware were fine); the loader again; the loader zero-padded to the partition's full 96 MB (in case the unused tail, left holding the stock image, mattered); the older loader `boot-m3-usbhandshake.img` (same UEFI). **All of our UEFI + loader images looped, so it was not a regression of the newest build.** The cause was never found: the only unusual event was the hung secure-world call with the 3D core powered. (3) On the user's word ("restore"), the phone was **restored to the official LineageOS 24.0 build of 2026-11-23** (the user's own `boot.img` and `dtbo.img` were hash-identical to that build): the official `recovery.img` flashed with heimdall, userdata formatted in the recovery, the signed zip sideloaded (1275 MB; sha256 of every file verified against the official build list before use; files kept in `~/Downloads/lineage-a52q-20261123/`); it then rebooted into LineageOS. **This wiped the phone's userdata, so the 4 GB HakiOS system image is gone** (it can be rebuilt, ~10 min + a ~4 min install), and our UEFI loader is no longer in the BOOT partition. (4) **Lessons**: (a) a TrustZone call that never returns costs a hard restart and, here, apparently more: until the cause is known, no SMC that can touch a powered 3D core is to be run again; (b) the `PAS_SHUTDOWN` at the start of `zap_load_legacy()` and the one at the stop with GX powered are both unsafe until shown otherwise: the experiment `adreno_zap=2` (only `PAS_SHUTDOWN`, 3D core without power) was written and built but **NOT run**; (c) a boot-partition flash of an image smaller than the partition leaves the old tail: for clean states flash a zero-padded full-size image (`boot-m4-rebased-padded.img` is built in `~/a52-build/`); (d) never run `heimdall print-pit` before a flash in the same download-mode session (the protocol initialisation then fails; re-plug). **Next steps, when the user says so**: confirm Lineage runs; flash our loader (`boot-m4-rebased-padded.img`) via download mode and see whether `xnuloader` appears on this clean phone (it tells whether the loop was state left by the hang or something in our images); only then rebuild userdata and consider G8h again, starting with `adreno_zap=2`.
