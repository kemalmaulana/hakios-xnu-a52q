# 044 — GPU stage G7: boot the A618's legacy GMU (design)

Status: design only, 2026-12-03. Nothing here was built, booted or written to the phone for this spec.

Labels:
- **[repo F:L]**: read in this repository at file:line (current `drivers/board/adreno.c`, after G6).
- **[public: FILE:FUNCTION]**: read today in Linux v6.17 (git.kernel.org). The files are
  `drivers/gpu/drm/msm/adreno/{a6xx_gmu.c,a6xx_gmu.h,a6xx_hfi.c,a6xx_hfi.h,a6xx_catalog.c}`,
  `drivers/gpu/drm/msm/registers/adreno/{a6xx_gmu.xml,a6xx.xml}` and `arch/arm64/boot/dts/qcom/sc7180.dtsi`.
- **[vendor: FILE:FUNCTION]**: read today in the downstream KGSL of LineageOS `android_kernel_xiaomi_sm6250` (lineage-22.2,
  atoll = SM7125, this phone's SoC): `drivers/gpu/msm/{adreno_a6xx_gmu.c,kgsl_gmu.c,kgsl_hfi.c}`. The same three files in
  `android_kernel_xiaomi_sm6150` are byte-identical (`cmp`); `kgsl_hfi.h` was read from the sm6150 tree. This is the
  A615-family driver that the stock firmware was written for.
- **[local]**: the stock a52q device tree on disk, or the phone's firmware file. Only node names, resource names, compatibles,
  stream numbers and structural sizes are quoted from it.
- **[phone]**: seen on this phone (spec 043 status log, G1 to G6).
- **[inferred]**: reasoning that was not checked. **[unverified]**: a fact that no source read today confirms.

Read first: spec 034 section 3 (the G0 to G9 table) and spec 043 (sections 4 and 5, and the status log).

## Summary
- **The firmware is one raw image.** `a618_gmu.bin` is 32 KiB of ITCM-then-DTCM contents, not the A660's block file.
  It is written word by word from GMU word 0xc00 (block +0x3000) up to +0xafff, with the processor held in reset.
- **A successful legacy boot reads as a failure today.** It ends with `fw_init_result == 0xbabeface`, and the A660 test
  `result & GMU_FAILED` (0xe00) is non-zero for that value. So steps 15 and `hfi_send` need a gen1 branch, not only a new mask.
- **The SMMU stream mask must be 0 on this phone.** G4's `idr0` gives 3-bit stream IDs, so the A660's SMR mask 0x400
  cannot be stored and the read-back in `space_on()` would fail. The GMU uses stream 5 with no mask, through context 1.
- **RSCC and PDC programs are fixed tables in both drivers.** One address in them is unexplained on this phone: Linux and
  the SM7125 KGSL both hard-code 0x30090 for the A618's third PDC command, while this phone's cmd-db has `gfx.lvl` at
  0x30050. G7d writes 0x30090 as the SoC's own driver does. A read-only lookup in G7c names what cmd-db has there first.
- **HFI v1 is a different protocol.** It uses 2 queues (ids 0 and 4), no 4-word padding, ack type 2, and the message order
  INIT, FW_VERSION, PERF_TABLE v1, BW_TABLE, TEST. There is no START and no CORE_FW_START.
- **The 3D core stays off.** G7 never sends OOB_GPU_SET, never writes `GX_SPTPRAC_POWER_CONTROL`, and never writes the
  GX GDSC. The legacy "boot" OOB comes before HFI in both references, but G7 first tries without it. If it is needed, it is
  a fallback sub-step of its own.
- **Recovery holes are fixed before the first write outside the TCM.** On gen1, `stale_stop()` never resets the GMU (its
  hub-clock test is always false there). Both stop paths compare the RSC program against the A660's first word. The stop
  sends a v2 PREPARE_SLUMBER message, which the legacy GMU does not take.
- **G7 is 8 sub-steps (G7a to G7h), one boot each.** G7f is the first that lets the GMU's processor run.

## Objective
Start from G6's state: CX on, GMU clock at 200 MHz, the GMU, RSCC and SMMU readable, TrustZone accepting the zap signature.
End with:
- the GMU processor running the phone's `a618_gmu.bin`;
- `cm3_fw_init_result == 0xbabeface`;
- `hfi_ctrl_status` bit 0 set, the HFI v1 queues up;
- the first HFI message (INIT) answered with verdict 0.

The GX half (3D core, SPTPRAC) is never powered. Every sub-step ends in a state that the next kernel's step 4
(`stale_stop()`) or the run's own `gpu_block_stop()` takes down. A panic leaves a state that `hakios_adreno_quiesce()` makes
harmless.

## 1. Reference and what differs (A660 path in adreno.c vs. the legacy GMU)

| Item | A660 path in adreno.c | Legacy GMU (A618) | Source |
| --- | --- | --- | --- |
| Firmware format | blocks {addr,size,type,value}; ITCM at 0, DTCM at 0x10004000 | one raw image, at most 0x8000 bytes, written from `CM3_ITCM_START` | [public: a6xx_gmu.c:a6xx_gmu_fw_load]; [vendor: adreno_a6xx_gmu.c:_load_legacy_gmu_fw] |
| DTCM address (GMU view) | 0x10004000 [repo :1748] | 0x40000 (16 KiB); ITCM 0x0 (16 KiB) | [public: a6xx_gmu_fw_load `dtcm_base`]; [vendor: kgsl_gmu.c gmu_vma] |
| Start test | `fw_init_result & 0x1ff == 0x100`, fail on `& 0xe00` [repo :1918-1920] | `fw_init_result == 0xbabeface` (full mask), because the DTCM version word (DTCM+0xff8 words) is ≤ 0x20010004 | [public: a6xx_gmu.c:a6xx_gmu_start] |
| GMU memory | blocks the firmware asks for; log 0x60002000; HFI 0x60006000 [repo :1750-1752] | Linux: dummy 4K at 0x60000000; debug 16K, log 16K, HFI 16K anywhere above it. KGSL: dummy 0x60000000, then one 1 MiB slot each for HFI, dump (16K) and log; also icache 0x4000 and dcache 0x44000 (240K each, privileged) | [public: a6xx_gmu.c:a6xx_gmu_init, a6xx_gmu_memory_alloc]; [vendor: kgsl_gmu.c:gmu_memory_probe, allocate_gmu_kmem] |
| SMMU stream | stream 5, SMR mask 0x400, match 1, context 1 [repo :1753-1754, :1263] | stream 5, **mask 0** (`#iommu-cells = <1>`); KGSL also has a "gmu_user" context on stream 4 | [public: sc7180.dtsi gmu `iommus = <&adreno_smmu 5>`]; [local: gmu_kernel stream 5, gmu_user stream 4] |
| RSCC program | 0xeaaae5a0... (A650 family) [repo :2049] | 0xa7a506a0, 0xa1e6a6e7, 0xa2e081e1, 0xe9a982e2, 0x0020e8a8 | [public: a6xx_gmu.c:a6xx_gmu_rpmh_init]; [vendor: same words] |
| PDC | only `gpu_enable`, `seq_start` (pdc_in_aop) | PDC sequencer program at `pdc-seq`, TCS1 (sleep) and TCS3 (wake) commands, then enable | [public: a6xx_gmu_rpmh_init] |
| When RSC/PDC are programmed | after fw start [repo step 16] | at probe, before any GMU start; then RSC stop (sleep) handshake; then RSC start (wake) handshake before the firmware load | [public: a6xx_gmu_init → a6xx_gmu_rpmh_init; a6xx_gmu_fw_start → a6xx_rpmh_start] |
| FAL10 veto (`cx_fal(next)_intf`) | written [repo :1988-1989] | not written (A650 family and A7xx only) | [public: a6xx_gmu_fw_start] |
| GBIF halt before start | written [repo :1997] | not written by the GMU path. The GBIF is in the 3D block, unread on this phone [phone G4] | [public: a6xx_gmu_fw_start] |
| AHB fence range | `1<<31 \| (0xa<<2)<<18 \| 0x8a0` | KGSL: the same value (`GMU_FENCE_RANGE_MASK`). Linux non-A7xx: `1<<31 \| 0xa<<18 \| 0xa0` | [vendor: adreno_a6xx_gmu.c]; [public: a6xx_gmu_fw_start] |
| `GMU_CHIP` (HFI_SFR_ADDR) | `adreno642_gmu_chip_id()` | Linux formula; for chip 0x06010800 both give **0x06018000** (see 1.1) | [public: a6xx_gmu_fw_start]; [repo adreno_profile.h:30-34] |
| After start | HFI_CTRL_INIT | **boot OOB first**: `BOOT_SLUMBER_OPTION` 0, `GX_VOTE_IDX`/`MX_VOTE_IDX`, set host2gmu bit 22, ack bit 30; then SPTPRAC enable; then HFI_CTRL_INIT | [public: a6xx_gmu_gfx_rail_on, a6xx_sptprac_enable]; [vendor: a6xx_gmu_fw_start under quirk HFI_USE_REG, which the stock tree sets] |
| HFI table | 3 queues, types 0/1/2, padding 0xfafafafa, read index aligned to 4 | Linux: 2 queues (cmd id 0, response id **4**), queues at HFI+4K and +8K, no padding or alignment. KGSL: 3 queues with ids 0, 4, 5 | [public: a6xx_hfi.c:a6xx_hfi_init, a6xx_hfi_queue_write/read]; [vendor: kgsl_hfi.c, HFI_MSG_IDX_LEGACY 4, HFI_DBG_IDX_LEGACY 5] |
| Ack type (header bits 19:16) | 1 [repo :2115] | **2** (`HFI_V1_MSG_ACK`). Linux does not check it | [vendor: kgsl_hfi.h, kgsl_hfi.c:hfi_v1_receiver]; [public: a6xx_hfi.h `HFI_MSG_ACK_V1 2`] |
| First messages | PERF(3-word gx entries), BW, CORE_FW_START, GX_BW_PERF_VOTE | INIT(0), FW_VERSION(1), PERF_TABLE v1 (4, 2-word entries), BW_TABLE(3, A618 fixed table), TEST(5). ACD, START and CORE_FW_START do not exist on v1 | [public: a6xx_hfi.c:a6xx_hfi_start_v1]; [vendor: kgsl_hfi.c:hfi_start] |
| Frequency change | HFI GX_BW_PERF_VOTE | registers `DCVS_PERF_SETTING`/`DCVS_BW_SETTING` + OOB DCVS (bits 23/31) | [public: a6xx_gmu_set_freq] (G8 only) |
| Stop | HFI PREPARE_SLUMBER (33) | `BOOT_SLUMBER_OPTION` 1, OOB BOOT_SLUMBER, expect `rpmh_power_state == 0x0f`; or force-off | [public: a6xx_gmu_notify_slumber, a6xx_gmu_force_off]; [vendor: same under HFI_USE_REG] |

### 1.1 Corrections to spec 043
- **`GMU_CHIP` is correct for this chip** (043 §2 marked it ✗). The Linux formula is
  `0x06010800 & 0xffff0000 | (0x06010800 << 4) & 0xf000 | (0x06010800 << 8) & 0x0f00` = 0x06010000 | 0x8000 | 0 =
  0x06018000. `adreno642_gmu_chip_id(0x06010800)` = 0x06010000 | (0x08 << 12) | (0x0 << 8) | (0x0 << 28) = 0x06018000.
  The formulas differ only in bits that are 0 here. [inferred arithmetic]
- **The PDC/RSCC row of 043 §2** is right about the program words. It misses the cmd-db address question (section 3.3).
- **The GMU's mailbox "registers"** `BOOT_SLUMBER_OPTION`, `GX_VOTE_IDX`, `MX_VOTE_IDX` and `DCVS_*` (words
  0x23f8-0x23ff) lie inside the DTCM (words 0x1c00-0x2bff), at DTCM offsets 0x1fe0-0x1ffc. They are words of the
  loaded image, written after the load. [public: a6xx_gmu.xml; inferred from the ranges]

## 2. Current state (2026-12-03, after G6) [repo] [phone]
- Cap: `ADRENO_GEN1_LAST_STEP 12` [repo :125]. Clamp: [repo :4597-4601]. Step table: [repo :4079-4083].
- Phone state at G6 [phone]:
  - CX on; GMU clock 200 MHz; AHB about 48 MHz; GX GDSC off (0x222001).
  - `cm3_sysreset` 1; `fw_init_result` 0; `rpmh_power_state` 0xf; `sptprac_pwr_clk_status` 0xd4.
  - RSCC `rsc_status0` 0, so the RSC is not asleep; `seq_mem_0` 0, so it is not loaded.
  - SMMU: 5 SMRs, 5 contexts, all `s2cr` 0x200ff (fault), all `cbar` 0.
  - cmd-db: `gfx.lvl` at 0x30050 (0 16 64 128 192 256 320 384 416), `cx.lvl` at 0x30000 (0 16 64 128 192 256 384),
    `mx.lvl` at 0x30010 (0 16 256 384).
- Existing code G7 reuses or branches [repo]:
  - Accessors and the watchdog: `get` :268, `put` :291, `rdw` :307, `set` :319, `wait_for` :332, `watch` :250.
  - Checks and cmd-db: `cx_ready` :940, `rpmh_resource` :377; the cmd-db lookup `hakios_cmd_db_levels` is in
    `drivers/board/cmd_db.h:139`.
  - GMU registers :971-989; RSCC :1063-1072 with `rscc_show` :1080; `smmu_layout` :1131.
  - SMMU and memory: PTE bits :1251-1264, `block_new` :1415, `block_uncached` :1439, `space_faulted` :1459,
    `space_stream` :1477, `space_on` :1492, `space_off` :1544.
  - GMU address constants :1747-1760; flags :1767.
  - Steps: `step_gmu_space` :1777, `step_gmu_firmware` :1826 (`GMU_ITCM` :1823), `step_gmu_start` :1941 (defines
    :1897-1920, HFI structs :1923-1932), `step_gmu_queues` :2047 (pdc block :2036, defines :2037-2044).
  - HFI: defines :2108-2116, `hfi_receive` :2137, `gmu_post_mortem` :2218, `hfi_send` :2255, `rail_vote` :2305.
  - Stop paths: `gx_off` :3048, `stale_stop` :3077, `gpu_block_stop` :3161, `hakios_adreno_quiesce` :3273.
  - `GMU_PWR_COL_KEEPALIVE` :3358; `blocks_of_board` :4487 (the board's `pdc_seq` is never read in adreno.c).
- Board data (spec 043 B1): `pdc-seq = <0x0b490000>` reaches `board->adreno.pdc_seq` [repo board.h:144], but no `struct block`
  uses it.

## 3. Design

### 3.1 The firmware file and how it maps to our code (Q1)
Inspected with `python3 -I` (structure only; no bytes in this spec):
- `a618_gmu.bin` is 32768 bytes (0x8000), the size limit Linux and KGSL check (`fw_image->size > 0x8000`,
  `MAX_GMUFW_SIZE`). It is **not** in block format: read as {addr,size,type,value} headers, the second block's size runs past
  the end of the file. [local]
- Its first word is a stack pointer inside the DTCM window 0x40000-0x43fff (near the top). Its second word is odd (Thumb) and
  lies inside the ITCM window 0-0x3fff. This is a Cortex-M3 vector table at ITCM address 0. [local; inferred from the CM3]
- Non-zero content ends at file offset 0x4663. Almost all of it is in the first 16 KiB (ITCM). A few hundred bytes go past
  0x4000 into the DTCM. The rest is zero, including the DTCM version word at 0x7fe0, so Linux's start test takes the
  0xbabeface path. [local; public: a6xx_gmu_start]
- `a630_gmu.bin` (also on the phone) has the same size and the same layout, and different bytes. Linux's catalog uses
  `a630_gmu.bin` for the A618 [public: a6xx_catalog.c]. The board data names `a618_gmu.bin` [repo, spec 043 B2]. G7 uses
  the phone's own `a618_gmu.bin`; `a630_gmu.bin` is the fallback if it does not start.

Mapping [public: a6xx_gmu_fw_load legacy branch; gmu_write_bulk with a byte count]:
- File byte `o` goes to GMU block offset `0x3000 + o`, for o < 0x8000.
- ITCM is GMU words 0xc00-0x1bff (block +0x3000 to +0x6fff); DTCM is words 0x1c00-0x2bff (+0x7000 to +0xafff).
- `GMU_ITCM` [repo :1823] and `GMU_DTCM` [repo :973] are already these offsets. `in_tcm()`, `GMU_DTCM_ADDRESS` and the
  block parser of `step_gmu_space`/`step_gmu_firmware` [repo :1770-1883] are A660-only and are not used on gen1.
- G5 proved DTCM writes at +0x7000. **ITCM (+0x3000 to +0x6fff) has never been written on this phone.**

### 3.2 The GMU's memory and the SMMU (Q2)
**What goes through which SMMU.**
- Linux: on sc7180 the GMU node has `iommus = <&adreno_smmu 5>`. The GMU's VM covers 0 to 0x80000000 on that SMMU (the
  GPU SMMU at 0x5040000); there is no separate GMU IOMMU [public: sc7180.dtsi; a6xx_gmu.c:a6xx_gmu_memory_probe].
- Stock tree: the gmu node has two context nodes, `gmu_user` (stream 4) and `gmu_kernel` (stream 5), on the
  `arm,smmu-kgsl@5040000` SMMU (`#iommu-cells = <1>`) [local].
- KGSL maps HFI, log and dump in the "noncached kernel" range (0x60000000+) of the kernel context [vendor: kgsl_gmu.c].
- So all the legacy GMU memory goes through the GPU SMMU, stream 5. Stream 4 stays unprogrammed: its `s2cr` 0x200ff faults,
  and any use of it shows up in `sgfsr`.

**Context and stream.** `gmu_space.context = 1` and `GMU_MATCH 1` stay. Linux's adreno-smmu keeps context 0 for the GPU and
gives others from 1 [inferred]. On gen1 the SMR mask must be 0:
- G4 read `idr0` 0x48016605. NUMSIDB is bits 12:9 = (0x6605 >> 9) & 0xf = 3, so stream IDs are 3 bits
  [public: arm-smmu.h `ARM_SMMU_ID0_NUMSIDB`; phone G4].
- The A660's mask 0x400 (bit 26 of the SMR) is above the implemented ID width. Expect it to read back as 0, which makes
  `space_on()` [repo :1524] and `space_stream()` [repo :1481] report "did not take" [inferred].
- Design: `#define SMMU_STREAM_MASK (GEN1 ? 0 : 0x400)` [repo :1263 becomes a macro].

**Address layout for gen1** (new constants next to [repo :1747-1754]). These are KGSL's ranges with Linux's sizes:

| Region | GMU address | Size | PTE | Why |
| --- | --- | --- | --- | --- |
| icache | 0x00004000 | 0x3c000 | `PTE_GMU` (privileged) | KGSL maps it; Linux says it "may not be necessary" for pre-650. Mapping it is cheap and avoids a fault if the firmware uses it [vendor; public comment] |
| dcache | 0x00044000 | 0x3c000 | `PTE_GMU` | same |
| dummy | 0x60000000 | 0x1000 | `PTE_GMU` | both drivers; KGSL says "must be the first alloc" |
| HFI | 0x60100000 | 0x4000 | `PTE_GMU \| PTE_UNPRIVILEGED` | its address reaches the GMU through `HFI_QTBL_ADDR` |
| debug ("dump") | 0x60200000 | 0x4000 | `PTE_GMU \| PTE_UNPRIVILEGED` | its address goes in the INIT message (`dbg_buffer_addr/size`) |
| log | 0x60300000 | 0x4000 | `PTE_GMU \| PTE_UNPRIVILEGED` | through `PWR_COL_CP_MSG` = address \| (16K/4K − 1) |

- **Privilege.** Linux maps non-fixed GMU buffers without `IOMMU_PRIV`, and io-pgtable-arm then sets AP[1] ("unprivileged
  too"); `PTE_GMU` alone allows only privileged accesses [repo :1254-1259; public: a6xx_gmu_memory_alloc]. Mapping both ways
  removes one unknown. All regions are non-cacheable (Linux `MSM_BO_WC`; `PTE_CACHED` unset) [public].
- **Memory allocation.** The 16K regions are one XNU page each (16 KiB pages), so `block_uncached()` works for HFI and log
  [repo :1439]. icache and dcache are 240K each; `block_new` takes any size [repo :1415].

### 3.3 RSCC, PDC and the vote tables (Q3)
**Blocks.**
- `rscc` [repo :1063] (0x2000 at 0x508d000) covers every RSCC word used: highest `TCS3_DRV0_STATUS` 0x53e·4 = 0x14f8.
- `pdc` [repo :2036] (0x10000 at 0xb290000) covers `GPU_ENABLE_PDC` (0x1140·4 = 0x4500) to `TCS3_CMD0_DATA` + 8 words
  (0x15e3·4 = 0x578c).
- **New:** `static struct block pdc_seq = { "pdc_seq", 0, 0x1000 };` with `pdc_seq.phys = board->adreno.pdc_seq` in
  `blocks_of_board()`. Only `MEM_0..+4` (bytes 0 to 0x13) are used. The resource is 0x10000 long [public: sc7180.dtsi
  "gmu_pdc_seq"]; one page is enough [inferred].
- Register offsets are in words [public: a6xx.xml domains A6XX_PDC and A6XX_PDC_GPU_SEQ; a6xx_gmu.xml A6XX_RSCC]:
  - PDC: `GPU_ENABLE_PDC` 0x1140, `GPU_SEQ_START_ADDR` 0x1148.
  - TCS1: `CONTROL` 0x1572, `CMD_ENABLE_BANK` 0x1573, `CMD_WAIT_FOR_CMPL_BANK` 0x1574, `CMD0_MSGID/ADDR/DATA`
    0x1575/0x1576/0x1577.
  - TCS3: `CONTROL` 0x15d6, `CMD_ENABLE_BANK` 0x15d7, `CMD_WAIT_FOR_CMPL_BANK` 0x15d8, `CMD0_MSGID/ADDR/DATA`
    0x15d9/0x15da/0x15db.
  - Command n of a TCS is at CMD0 + 4n words [public: rpmh_init "+4", "+8"; vendor `PDC_CMD_OFFSET 4`].

**Write order** [public: a6xx_gmu.c:a6xx_gmu_rpmh_init, non-A650 branch; vendor: identical words]:

1. RSCC:
   - `RSC_STATUS0_DRV0` = 1<<24; `PDC_SLAVE_ID_DRV0` = 1.
   - `HIDDEN_TCS_CMD0_DATA/ADDR` = 0/0; `CMD1` (+2 words) = 0/0; `CMD2` (+4 words): data **0x80000000**, addr 0. The A660
     code writes 0x80000021 there [repo :2073], which is A740-only in Linux.
   - `OVERRIDE_START_ADDR` 0; `PDC_SEQ_START_ADDR` 0x4520; `PDC_MATCH_VALUE_LO/HI` 0x4510/0x4514.
   - `SEQ_MEM_0_DRV0`..+4 = the 5 legacy words of section 1.
2. PDC sequencer (`pdc_seq`): `MEM_0`..+4 = 0xfebea1e1, 0xa5a4a3a2, 0x8382a6e0, 0xbce3e284, 0x002081fc.
3. PDC TCS1 (sleep):
   - `ENABLE_BANK` 7, `WAIT_FOR_CMPL_BANK` 0, `CONTROL` 0.
   - cmd0: msgid 0x10108, addr **mx** (0x30010), data 1. cmd1: 0x10108, **cx** (0x30000), 0.
   - cmd2: 0x10108, **X**, 0.
4. PDC TCS3 (wake):
   - `ENABLE_BANK` 7, `WAIT_FOR_CMPL_BANK` 0, `CONTROL` 0.
   - cmd0: 0x10108, mx, 2. cmd1: 0x10108, cx, **2** (A618 value). cmd2: 0x10108, **X**, 3.
5. PDC: `GPU_SEQ_START_ADDR` 0, `GPU_ENABLE_PDC` 0x80000001.
6. Barrier, then `a6xx_rpmh_stop`:
   - `RSCC_CONTROL_REQ` = 1; wait for `RSC_STATUS0_DRV0` bit 16 (10 ms); `RSCC_CONTROL_REQ` = 0.
7. At GMU start (cold boot), before the firmware load, `a6xx_rpmh_start`:
   - `RSCC_CONTROL_REQ` = 2; wait for `RSCC_CONTROL_ACK` bit 1; wait for `SEQ_BUSY_DRV0` == 0; `RSCC_CONTROL_REQ` = 0.

Source of the values: fixed tables in both drivers, not the firmware. The data words are RPMh level **indices** (hlvl), not
levels. The wake values on this phone's tables would be: mx index 2 = 256, cx index 2 = 64, gfx index 3 = 128 [inferred
from the G1 lists].

**The address X.** Linux uses `pdc_address_offset` 0x30090 for the A618 and A640 family (0x30080 for others)
[public: a6xx_gmu_rpmh_init]. The SM7125 KGSL writes 0x30090 for a618/a640/a680 in both TCS1 and TCS3
[vendor: adreno_a6xx_gmu.c:a6xx_load_pdc_ucode]. Their 0x30010 and 0x30000 match this phone's `mx.lvl` and `cx.lvl`
exactly. But this phone has `gfx.lvl` at **0x30050** [phone G1], so what 0x30090 is on this SoC is unexplained.
- **Rule: X = 0x30090**, the value the driver for this very SoC (and Linux) uses. Our [inferred] guess that the third
  command is the GX rail does not override two references that agree.
- G7c prints the cmd-db name at 0x30090 and at 0x30050, as a confirmation only.
- If cmd-db has **no** entry at 0x30090, the orchestrator decides before G7d. A wake command to an address RPMh does not
  know is an unknown risk; an AOP fault takes the whole SoC.

**Vote tables** [public: a6xx_gmu_rpmh_arc_votes_init]. A vote is `level << 16 | sindex << 8 | pindex`:
- pindex: the first entry of the rail's list ≥ the wanted level.
- sindex: the first entry of `mx.lvl` ≥ the level, else the highest non-zero one (`gmxc.lvl` is tried first and does not
  exist here [inferred]).

Results for this phone [inferred arithmetic on G1's lists]:

| What | Level | gfx/cx index | mx index (mx level) | Vote |
| --- | --- | --- | --- | --- |
| GX off | 0 | 0 | 0 (0) | 0x00000000 |
| GX 267 MHz | 64 (LOW_SVS) | 2 | 2 (256) | 0x00400202 |
| GX 355 MHz | 128 (SVS) | 3 | 2 (256) | 0x00800203 |
| GX 430 MHz | 192 (SVS_L1) | 4 | 2 (256) | 0x00c00204 |
| CX (GMU) off | 0 | 0 | 0 | 0x00000000 |
| CX (GMU) 200 MHz | 48 (MIN_SVS) → 64 | 2 | 2 (256) | 0x00400202 |

- GX levels come from the board's `speed-levels` [spec 043 B2]. The GMU's 200 MHz at MIN_SVS is from [public: sc7180.dtsi
  gmu_opp_table] and the stock `gmu-pwrlevel` frequencies [local].
- `rail_vote()` [repo :2305] gives the same numbers: its MX search compares against the matched rail level, not the
  wanted level, and that changes nothing on these lists. It is reused unchanged.
- MX never takes 64/128/192 because this phone's `mx.lvl` lacks them; every GX vote carries MX at 256 (NOM). Both
  references do the same.

### 3.4 Start order and HFI v1 (Q4)
**Linux order for a cold legacy boot** [public: a6xx_gmu_resume → a6xx_gmu_fw_start → a6xx_hfi_start_v1]:
1. Resume: clocks (ours: steps 4-5); `AO_HOST_INTERRUPT_CLR` ~0; `AO_HOST_INTERRUPT_MASK` ~(WDOG_BITE|AHB_BUS_ERROR|FENCE_ERR).
   Cold or warm: `GENERAL_7 == 1` means warm.
2. `fw_start`: `GENERAL_7` = 1 (TCM retention) → `rpmh_start` → firmware load → `CM3_FW_INIT_RESULT` 0 →
   `CM3_BOOT_CONFIG` 2 → `HFI_QTBL_ADDR` (HFI address), `HFI_QTBL_INFO` 1 → `AHB_FENCE_RANGE_0` → `CM3_CFG` 0x4052 →
   `HFI_SFR_ADDR` chip id → `PWR_COL_CP_MSG` (log | 3).
3. Power config: `SYS_BUS_CONFIG` 1, `ICACHE_CONFIG` 1, `DCACHE_CONFIG` 1, `PWR_COL_INTER_FRAME_CTRL` 0x9c40400, idle
   level ACTIVE (no hysteresis writes), `RPMH_CTRL` |= 0xf11.
4. `a6xx_gmu_start`: `CM3_SYSRESET` 1, `PWR_COL_CP_RESP` 0, `CM3_SYSRESET` 0, poll `FW_INIT_RESULT == 0xbabeface` (100 µs
   steps, 10 ms).
5. Legacy: `gfx_rail_on`: `BOOT_SLUMBER_OPTION` 0, `GX_VOTE_IDX`/`MX_VOTE_IDX` from the highest GX vote, OOB set bit 22,
   poll `GMU2HOST_INTR_INFO` bit 30, clear with `GMU2HOST_INTR_CLR` bit 30.
6. `sptprac_enable` (idle level < SPTP): `GX_SPTPRAC_POWER_CONTROL` (GMU **word 0x81**) = 0x778000, poll status
   `(v & 0x38) == 0x28`. Linux ignores a timeout here.
7. `hfi_start` (ctrl): `HFI_CTRL_INIT` 1, poll `HFI_CTRL_STATUS` bit 0 (10 ms).
8. `hfi_start_v1`: INIT{seg 0, dbg addr, dbg size, boot_state 1 = COLD}; FW_VERSION{0x100a0000 = 1<<28 | 1<<19 | 1<<17};
   PERF_TABLE v1; BW_TABLE; TEST (its result is ignored).
9. `GMU2HOST_INTR_CLR` ~0; `GMU2HOST_INTR_MASK` ~CM3_FAULT.

**Order for G7, and what it leaves out:**
- G7 leaves out step 5 at first (section 3.5), never does step 6, and keeps every interrupt **masked** (~0 to both masks,
  as `a6xx_gmu_irq_disable` does). This kernel polls and has no GMU interrupt handler.
- `GENERAL_7` is written right before the release (step 2's place); it must not be 1 at load time on a later boot. Linux
  would read 1 as a warm boot and skip the load. Our G7 always loads, so this only matters for Linux compatibility.

**Message format (v1)** [public: a6xx_hfi.c; vendor: kgsl_hfi.c]:
- Header: id in bits 7:0, size in words 15:8, type 19:16 (0 = command), sequence number 31:20.
- An answer: word 0 = ack header (type 2 on v1); word 1 = the request's header (its seqnum in 31:20); word 2 = error
  (0 = done); then payload.
- `F2H_MSG_ERROR` (id 100) carries a code in word 1.
- Queue writes are not padded; the read index is not rounded up to 4.

**Queue table (v1, Linux layout)** in the HFI region:
- Header: version 0, size = header + 2 queue headers (Linux writes it in **bytes**; KGSL in words. Use KGSL's words, the
  driver this firmware ships with [vendor]), qhdr0_offset 6, qhdr_size 12, num_queues 2, active_queues 2.
- Queue 0 at HFI+0x1000: type `10<<8 | 0`. Queue 1 at HFI+0x2000: type `10<<8 | 4`.
- Each queue: status 1, size 1024 words, msg_size 0, dropped 0, rx_wm 1, tx_wm 1, rx_request 1, tx_request 0, both
  indices 0.
- `struct hfi_queue` [repo :1923] has the same 12 words as Linux's header (Linux names words 5-9 dropped, rx_wm, tx_wm,
  rx_request, tx_request; ours `unused[5]`). `struct hfi_table` [repo :1926] holds 17 queue headers. Gen1 fills only 2 and
  writes `queues = active_queues = 2`. KGSL uses 3 (ids 0, 4, 5) [vendor]: if the firmware insists on a debug queue, add
  queue 2 = `40<<8 | 5` [inferred fallback].

**Reuse table** (current adreno.c):

| Function | Verdict | What changes on gen1 |
| --- | --- | --- |
| `get/put/rdw/set/wait_for/need/announce/image_file` | unchanged | — |
| `block_new`, `block_uncached`, `space_map/commit/next`, `space_faulted`, `space_off`, `to_memory`, `smmu_layout` | unchanged | — |
| `space_on`, `space_stream` | unchanged code | `SMMU_STREAM_MASK` becomes `(GEN1 ? 0 : 0x400)` |
| `rail_vote`, `rpmh_resource` | unchanged | — |
| `gx_off`, `hakios_adreno_quiesce` | unchanged | quiesce: reset + stream to fault is right for gen1 |
| `GMU_CHIP` | unchanged | gives 0x06018000 (1.1) |
| `step_gmu_space` | **branch** | G7a: file check; G7c: the memory of 3.2 and the SMMU |
| `step_gmu_firmware` | **branch** | raw load (G7a) |
| `step_gmu_start` (step 15) | **branch** → new `rpmh_init_legacy()` | on gen1 step 15 is "the GMU's RPMh channel": RSCC, PDC, RSC stop/start before the run, as Linux does at probe (3.3) |
| `step_gmu_queues` (step 16) | **branch** → new `gmu_start_legacy()` | on gen1 step 16 is "configure, run, HFI up" (3.7): no FAL, no GBIF, 0xbabeface test, interrupt masks, v1 queue table |
| `hfi_receive` | **branch** | no read-index alignment; answer = type 1 or 2 with matching seqnum; queue 1 only |
| `hfi_send` | **branch** | no 0xfafafafa padding; failure test `GEN1 ? 0 : (fw_init_result & GMU_FAILED)`; no queue-2 read |
| `gmu_post_mortem` | **branch** | skip `GMU_STATE_ADDRESS` (an A660 firmware layout); print log tail, RSCC, GX, SPTPRAC |
| `step_core_power` | not run in G7 | gen1 step 17 = new `hfi_start_legacy()` (G7g/G7h); core power is G8 |
| `stale_stop`, `gpu_block_stop` | **branch** | section 3.6 |
| new | — | `pdc_seq` block; `rpmh_init_legacy`, `rsc_wake`, `rsc_sleep`; `gmu_oob_legacy(set_bit, ack_bit)`; `gmu_force_off_legacy`; `gmu_firmware_raw`; `hfi_start_legacy`; a cmd-db reverse lookup (address → name) next to `hakios_cmd_db_levels` [repo cmd_db.h:139] for G7c |

### 3.5 Keeping the 3D core off (Q5)
**Never touched in G7:**
- `GPUCC_GX_GDSCR` (0x100c), except `gx_off()` in the stop paths when it is already on.
- `GPUCC_GX_SW_RESET`, `GX_DOMAIN_MISC`.
- `GMU_GX_SPTPRAC_POWER_CONTROL` (GMU word 0x81) and `GPU_GMU_GX_SPTPRAC_CLOCK_CONTROL` (0x80). Their `GX` prefix puts them
  in the GX domain; a write with GX off may hang the bus [inferred].
- Anything in the 3D block (0x5000000), including GBIF and `RBBM_GBIF_HALT`.
- `HOST2GMU_INTR_SET` bits 16 (OOB_GPU_SET) and 30/31 (the A660's core request).
- `GMU_PWR_COL_KEEPALIVE` with 1.

**What the legacy GMU may do by itself:**
- The boot OOB (bit 22 with `BOOT_SLUMBER_OPTION` 0) is documented as "request GMU to power GPU at given OPP"
  [vendor: a6xx_gmu_gfx_rail_on].
- Through the RSC and PDC the GMU votes the GX rail to `GX_VOTE_IDX` and MX to `MX_VOTE_IDX`. Whether it also switches on
  the GX head switch at boot is [unverified]. Linux says the GMU normally switches GX off itself [public: a6xx_gmu_stop
  comment].
- **Without** that OOB, nothing in either driver asks the GMU for GX before OOB_GPU_SET (G8).
- G7 therefore boots **without** the boot OOB (G7f). Booting HFI without it matches neither reference: **untested**.
- If `HFI_CTRL_STATUS` stays 0, or INIT is not answered, G7h adds the OOB. It needs its own go-ahead:
  - `GX_VOTE_IDX` 2 / `MX_VOTE_IDX` 2 (the lowest GX speed, not Linux's highest);
  - record `gx_gdscr`, `sptprac_pwr_clk_status` and `rpmh_power_state` before, after, and 1 s after;
  - if `gx_gdscr` shows power-on, the stop path's `gx_off()` [repo :3048] takes it down after the GMU is in reset.
    This is the order the A660 path already uses.
- **Safety on this phone:** a GX rail vote raises a voltage the SoC is built for at SVS levels. The risk is a GX head switch
  that is on with the clocks off. G3c measured gx_gmu at 0 Hz; spec 043 G2 saw the GX GDSC off. The stop paths already
  handle that case.

### 3.6 Failures and recovery (Q6)
**What exists** [repo]:
- `gpu_block_stop` :3161: HFI slumber, reset, RSC sleep (only if the A650 RSC word is loaded), SMMU streams off, CX off,
  GCC clocks back.
- `stale_stop` :3077: in the next kernel's step 4, if CX is found on.
- `hakios_adreno_quiesce` :3273: on panic or return; GMU reset plus SMMU stream to fault.
- `watch()`: names a stalled access.

**Holes for gen1:**
1. `stale_stop` tests `gpucc_running(GPUCC_HUB_AON_CBCR)`. On the A618 that register does not exist [spec 043 §4], so the
   test is always "clocks off". The GMU is never put in reset and the SMMU streams are never sent to fault; only CX is
   collapsed (seen in G3b).
   - **Fix (G7b, before the first RSCC write):** `(!GEN1 && !gpucc_running(GPUCC_HUB_AON_CBCR))`.
   - Collapsing CX under a running GMU powers the SMMU down too [public: sc7180.dtsi `adreno_smmu` power-domains = CX_GDSC].
     But the GMU's RPMh votes would stay, because the RSC was never put to sleep [inferred]. Hence the fix.
2. Both stop paths compare `RSCC_SEQ_MEM_0_DRV0` with 0xeaaae5a0 [repo :3098, :3204], and step 16's "already
   programmed" test does too [repo :2063].
   - **Fix (G7b):** `#define RSCC_PROGRAM_0 (GEN1 ? 0xa7a506a0 : 0xeaaae5a0)` and use it at :2063, :3098 and :3204.
3. `gpu_block_stop` sends v2 `PREPARE_SLUMBER` [repo :3183] when `gmu_talks`.
   - **Fix (G7f):** on gen1, call `gmu_force_off_legacy()`:
     - `PWR_COL_KEEPALIVE` 0;
     - both interrupt masks ~0;
     - wait `RSCC_TCS0..3_DRV0_STATUS` bit 0 (words 0x346, 0x3ee, 0x496, 0x53e), 10 ms each;
     - `AHB_FENCE_STATUS_CLR` 7, `AO_AHB_FENCE_CTRL` 0;
     - `CM3_SYSRESET` 1; then the RSC sleep.
   - This is [public: a6xx_gmu_force_off] without its SPTPRAC, GBIF and 3D-reset parts.
   - The graceful OOB slumber (`BOOT_SLUMBER_OPTION` 1, bit 22/30, expect `rpmh_power_state` 0x0f) is used only after the
     boot OOB was set (G7h).
4. The polls in `step_gmu_start`/`hfi_send` use raw `rd` [repo :2012, :2275, :2280]; spec 043 §1 lists them as unwatched.
   - **Fix:** gen1 code uses `rdw()` for every poll, and `watch()` around bulk writes.
5. `gmu_runs` is set before the release [repo :2008]. Keep this for gen1: quiesce then always resets.

**Invariant.** Memory the GMU can reach is only freed after the GMU is in reset **and** its stream is sent to fault. Today
nothing is ever freed (memory is leaked on purpose, as in G6), so this holds trivially. Keep it.

**Sub-steps** (one boot each; boot args in section 6; caps raise `ADRENO_GEN1_LAST_STEP`):

| Sub | Step(s), cap | Writes | Pass (in the log) | Fail means |
| --- | --- | --- | --- | --- |
| **G7a** | 13 (file check only), 14; cap 14 | GMU ITCM+DTCM (+0x3000 to +0xafff); `cm3_sysreset` 1 | `a raw image of 32768 bytes ... the legacy form`; `THE LEGACY GMU'S FIRMWARE IS LOADED: 8192 words`; `step 14: done`; `alive 20 s`; no `THE BUS HUNG` | ITCM not writable through AHB, or the file is not the expected form |
| **G7b** | 13 (file check), 14, 15 part 1 (RSCC words only); cap 15 | RSCC only (3.3 step 1, no handshake), inside the GMU block; stop-path fixes 1 and 2 (code) | the 5 words read back from `seq_mem_0_drv0` on, the first being 0xa7a506a0; `hidden_tcs_cmd2_data` 0x80000000; `rsc_status0` unchanged (no handshake); no hang | an RSCC write is refused or hangs: the RSCC at GMU+0x23000 is read-only to us; G7 stops |
| **G7c** | 13 full, 14, 15 part 2 (reads); cap 15 | SMMU: context 1 registers, CBAR/CBA2R 1, S2CR/SMR 1 (stream 5, mask 0): **first SMMU writes**; memory of 3.2; new `pdc_seq` block, **read only** | `space_on` read-backs match; `sgfsr` 0; `cb fsr` 0; PDC and PDC_SEQ read (`gpu_enable`, `seq_start`, TCS1/3 control, `MEM_0`); cmd-db names printed for 0x30000, 0x30010, 0x30050, 0x30090 and the BW addresses (0x50000, 0x5003c, 0x5000c, 0x5007c); at the end `space_off` and CX switched off | the hypervisor refuses the stream table: stop and rethink. A PDC read hangs (`watch()` names the block): the PDC is not the kernel's to touch; G7 ends |
| **G7d** | 15 full; cap 15 | PDC_SEQ, PDC TCS1/TCS3 (X resolved), PDC enable; RSC stop then start handshakes | `rsc_status0` bit 16 set after stop; `rscc_control_ack` bit 1 and `seq_busy` 0 after start; no reset in the 20 s watch | the handshake hangs: RSC/PDC mismatch; take the RSC to sleep and stop |
| **G7e** | 16 configure only; cap 16 | every 3.4 step-2/3 register except `CM3_SYSRESET` 0; `GENERAL_7` 1; v1 queue table in memory; masks ~0 | all writes read back; processor still in reset | — (rehearsal of the run boot, so that G7f changes one thing) |
| **G7f ⚠ FIRST RUN** | 16 with release; cap 16 | `CM3_SYSRESET` 0; then `HFI_CTRL_INIT` 1 | `fw_init_result = 0xbabeface` within 10 ms (allow 500 ms); `THE LEGACY GMU'S FIRMWARE RUNS`; `hfi_ctrl_status` bit 0; `sgfsr`/`cb fsr` 0; `gx_gdscr` unchanged (off); stop: force-off, `cm3_sysreset` 1, RSC asleep, CX off | not 0xbabeface: post-mortem (log tail, `cm3_fw_init_result`, `ao_host_interrupt_status`, FSR/FAR); try `a630_gmu.bin` once; then G7h |
| **G7g** | 17 = `hfi_start_legacy` part 1; cap 17 | HFI queue 0: INIT, then FW_VERSION | `the GMU accepts INIT` (verdict 0); FW_VERSION answered, the firmware's version printed | no answer: G7h; error message: printed text decides |
| **G7h** (fallback; also needed by G8) | 16 + boot OOB; 17 + PERF v1, BW (A618 table with this phone's addresses), TEST; cap 17 | DTCM mailbox words; `HOST2GMU_INTR_SET` bit 22 | OOB ack bit 30 seen; GX state recorded; PERF and BW accepted | GX powers on: the stop takes it down; report before going on |

**Order rule.** The task's rule is followed: G7a and G7b write only inside the GMU block, which G4/G5 proved (TCM, then
the RSCC at GMU+0x23000). The first SMMU writes come in G7c, the first PDC (AOSS) writes in G7d, and the first run in G7f.

**Every boot ends** through `gpu_block_stop`:
- From G7c on, `gmu_space_is_on` forces `power_off`, so CX goes off at the end of each run [repo :3213-3217].
- G7a and G7b leave CX on, with the firmware (and in G7b the RSC words) in a held processor, the RSC never handshaken.
  That is safe: the next boot's step 4 collapses CX.
- From G7d on, the RSC is put asleep (stop handshake) before CX goes off.

### 3.7 Data path inside step 16 for gen1 (G7e/G7f), in order
1. `rdw` checks: `cm3_sysreset == 1`; `rsc_status0` not asleep (G7d left it awake); `gx_gdscr` power-on bit clear.
2. Masks: `AO_HOST_INTERRUPT_CLR` ~0, `AO_HOST_INTERRUPT_MASK` ~0 (GMU word 0x9306), `GMU2HOST_INTR_CLR` ~0,
   `GMU2HOST_INTR_MASK` ~0 (0x5193).
3. HFI table (3.4) through `block_uncached(&gmu_hfi)`.
4. `GENERAL_7` 1; `CM3_FW_INIT_RESULT` 0; `CM3_BOOT_CONFIG` 2; `HFI_QTBL_ADDR` 0x60100000; `HFI_QTBL_INFO` 1;
   `AHB_FENCE_RANGE_0` (vendor value); `CM3_CFG` 0x4052; `HFI_SFR_ADDR` `GMU_CHIP`; `PWR_COL_CP_MSG` 0x60300000 | 3.
5. `SYS_BUS_CONFIG` 1, `ICACHE_CONFIG` 1, `DCACHE_CONFIG` 1, `PWR_COL_INTER_FRAME_CTRL` 0x9c40400, `RPMH_CTRL` set 0xf11.
6. (G7f) `gmu_runs = true`; `CM3_SYSRESET` 1; `PWR_COL_CP_RESP` 0; `CM3_SYSRESET` 0. Poll `rdw(FW_INIT_RESULT)` ==
   0xbabeface, every 100 µs up to 500 ms. Then `space_faulted`, `sgfsr`, `gx_gdscr`, `sptprac_pwr_clk_status`,
   `rpmh_power_state`.
7. (G7f) `HFI_CTRL_INIT` 1; `wait_for(HFI_CTRL_STATUS, 1, 1, 500)`; `get(HFI_VERSION_INFO)`; `gmu_talks = true`.

## 4. Files touched
- `drivers/board/adreno.c` (all sub-steps).
- No board data change: `pdc-seq`, `gmu-size`, `smmu-size` and the firmware names are already in the a52q package
  (spec 043 B1/B2).
- No change to `board.h`, `tools/boards.py`, `adreno_profile.h`, `MiniIOMobileFramebuffer`, `BoardGPU` or `components/metal`.
- `Documentation/specs/044-gpu-g7-legacy-gmu.md`: the status log after each sub-step.

## 5. Acceptance seen on the phone
**G7 is done** when one boot with cap 17 (G7g) shows, in order:
- `THE LEGACY GMU'S FIRMWARE IS LOADED`;
- RSC stop and start handshakes complete;
- `fw_init_result = 0xbabeface` and `THE LEGACY GMU'S FIRMWARE RUNS`;
- `hfi_ctrl_status` bit 0 set;
- `the GMU accepts INIT`;
- `gx_gdscr` still off;
- at the end, `cm3_sysreset` 1, RSC asleep, SMMU stream 5 to fault, CX off;
- no `THE BUS HUNG`, no reset within the 20 s watch, a clean `over; back to the loader`.

The next boot's step 4 then finds CX off.

## 6. Risks and rollback
**Risks:**
1. **The first run (G7f).** A firmware that runs into an unmapped address faults in the SMMU, which is recorded and harmless.
   One that drives the AHB fence or the RSC wrongly can stall the GPU block's bus. `watch()` names the stall; recovery is a
   restart (the loader resets).
2. **The PDC address X (G7d).** X = 0x30090 follows Linux and the SM7125 KGSL, but this phone's cmd-db puts `gfx.lvl` at
   0x30050. A wrong RPMh address in a wake command can crash the AOP, which takes the whole SoC. Mitigation: G7c names
   the cmd-db entry at 0x30090; if there is none, the orchestrator decides before G7d.
3. **The SMMU stream table through the hypervisor (G7c).** On the A660 phone the hypervisor passed SMR/S2CR writes through.
   On the a52q this is [unverified]; the stock `qcom,kgsl-iommu@5040000` node carries `qcom,hyp_secure_alloc` [local:
   property name only]. A refused
   write shows as a read-back mismatch, which stops the run cleanly. A trapped write may reset the phone.
4. **The boot OOB (G7h)** may power the GX head switch. Mitigation: it is recorded, and the stop path's `gx_off()` takes it
   down after the reset.
5. **`a618_gmu.bin` vs `a630_gmu.bin`.** They have the same form and different code. If one does not reach 0xbabeface,
   try the other once.
6. **HFI table size field.** Linux writes bytes, KGSL words. A firmware that checks it could refuse the table. Try words
   first (KGSL).

**Rollback.** Every sub-step is code behind `GEN1`/`legacy_gmu` and a cap. Lowering `ADRENO_GEN1_LAST_STEP` returns to the
previous sub-step. A boot without `adreno=` runs nothing [spec 043 §6]. Phone state after a failed boot: a restart clears
CX (the firmware leaves the GPU off [phone G2]).

## 7. Boot args
`cpus=2 adreno=N adreno_return=1 adreno_skip=0x1c00`, with the small image `hakios-root19-gpu.apfs`
(`fw-gpu/a618_gmu.bin`):
- **N:** 14 (G7a), 15 (G7b, G7c, G7d), 16 (G7e, G7f), 17 (G7g, G7h).
- **`adreno_skip=0x1c00`** leaves out steps 10, 11 and 12 (bit N = step N), as `gpu=1` does [repo :4587]. Without it, each
  boot hands TrustZone image 13 again and keeps another page, and a refusal there would end the run before step 13.
- `adreno_pause` and `adreno_fine` as usual. `adreno_watch` stays at its default of 20 s.

## 8. Steps needing explicit permission
- **Every sub-step boot.** Flash or install of the kernel, and the boot itself, each with the user's yes, naming the
  sub-step and its writes.
- **Separately named:**
  - G7b (the first RSCC writes);
  - G7c (the first SMMU writes, and the first reads of the AOSS PDC);
  - G7d (the first writes outside the GPU block: the AOSS PDC);
  - G7f (the first time the GMU's processor runs);
  - G7h (the boot OOB that may raise GX).
- No step here writes userdata, metadata, a boot partition, or the charger.

## 9. Data hygiene
- No byte of `a618_gmu.bin` or `a630_gmu.bin` is in this spec or in the code. Only sizes, offsets and properties are given.
- The kernel never prints firmware words; G7a prints the size and booleans only.
- The Samsung device tree is quoted only by node and resource names, compatibles and stream numbers.
- No identity values or seeds. The firmware stays in `firmware/a52q/phone-fw/` (ignored) and in the small image.

## 10. Brief for G7a (the only sub-step briefed here)
Anchor each edit on its quoted old text, not on the line number alone (spec 043 rule). Change no A660 log text.

```
Milestone: GPU G7a — spec 044-gpu-g7-legacy-gmu.md
Goal: with adreno=14 on a legacy-GMU board, step 13 checks that FW_GMU is a raw legacy image and step 14 writes it into the
      GMU's code and data memory through its registers, reads every word back, and leaves the processor in reset.
Files: drivers/board/adreno.c
Edits:
 1. Line 125. Replace `#define ADRENO_GEN1_LAST_STEP 12` with `#define ADRENO_GEN1_LAST_STEP 14`, and append to its
    comment, before the closing `*/`: `; G7a (steps 13-14: the legacy GMU's raw firmware into its code and data memory, no
    GMU memory or SMMU yet; spec 044) 12 to 14`.
 2. After line 1754 (`#define GMU_MATCH               1 ...`), add:
      #define GMU_GEN1_DTCM_ADDRESS   0x00040000u     /* a6xx_gmu_fw_load: the data memory before the 650 family */
      #define GMU_RAW_MAX             0x8000u         /* the legacy GMU's firmware: one raw image of code then data memory */
 3. In step_gmu_space() (line 1777), directly after
        if (!cx_ready()) {
            return false;
        }
    insert:
        if (GEN1) {
            uint32_t sp, start;

            announce("find the legacy GMU's firmware in the small image and check its form: one raw image of its code "
                "and data memory; no memory for the GMU and no SMMU context yet (spec 044, G7c)");
            gmu_firmware = image_file(gpu_profile->firmware_directory, FW_GMU, &gmu_firmware_size);
            if (gmu_firmware == NULL) {
                return false;
            }
            if (gmu_firmware_size < 8 || gmu_firmware_size > GMU_RAW_MAX || (gmu_firmware_size & 3)) {
                printf("adreno: %u: %llu bytes: not a legacy GMU image (at most %#x, whole words)\n", step,
                    gmu_firmware_size, GMU_RAW_MAX);
                gmu_firmware = NULL;
                return false;
            }
            memcpy(&sp, gmu_firmware, 4);
            memcpy(&start, gmu_firmware + 4, 4);
            if (sp - GMU_GEN1_DTCM_ADDRESS > GMU_TCM_SIZE || !(start & 1) || start >= GMU_TCM_SIZE) {
                printf("adreno: %u: its first two words are not a stack in the data memory and a start in the code "
                    "memory: not the legacy form\n", step);
                gmu_firmware = NULL;
                return false;
            }
            printf("adreno: %u: a raw image of %llu bytes, stack in the data memory, start in the code memory: the "
                "legacy form\n", step, gmu_firmware_size);
            return true;
        }
    (GEN1 is defined at line 759; gpu_profile is non-NULL when GEN1 is true. Do not print sp or start.)
 4. Directly before `static bool\nstep_gmu_firmware(void)` (line 1825-1826; after `#define GMU_ITCM ...` at 1823), add a new
    function:
        /*
         * The legacy GMU's firmware is one raw image (a6xx_gmu_fw_load with gmu->legacy; vendor's _load_legacy_gmu_fw):
         * written from the code memory's first word on, its second 16K lands in the data memory (+ 0x7000). The
         * processor is held in reset throughout and stays so (spec 044, G7a).
         */
        static bool
        gmu_firmware_raw(void)
        {
            uint32_t words = (uint32_t)(gmu_firmware_size / 4), wrong_code = 0, wrong_data = 0;

            announce("load the legacy GMU's firmware through its registers: the GMU's block + 0x3000 on (its code "
                "memory, not written before) into + 0x7000 on (its data memory); its processor stays in reset");
            if (get(&gmu, "cm3_fw_init_result", GMU_CM3_FW_INIT_RESULT) == 0xbabeface) {
                printf("adreno: %u: firmware is running in the GMU: leaving its memory alone\n", step);
                return false;
            }
            put(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET, 1);
            if (get(&gmu, "cm3_sysreset", GMU_CM3_SYSRESET) != 1) {
                printf("adreno: %u: the GMU's processor is not held in reset: not loading\n", step);
                return false;
            }
            snprintf(last_write, sizeof(last_write), "step %u is writing the legacy GMU's firmware", step);
            for (uint32_t i = 0; i < words; i++) {
                uint32_t word;

                memcpy(&word, gmu_firmware + 4 * i, sizeof(word));
                watch(gmu.name, gmu.phys + GMU_ITCM + 4 * i);
                wr(gmu.base + GMU_ITCM + 4 * i, word);
                watch(NULL, 0);
            }
            snprintf(last_write, sizeof(last_write), "step %u wrote the legacy GMU's firmware (%u words)", step, words);
            for (uint32_t i = 0; i < words; i++) {
                uint32_t word;

                memcpy(&word, gmu_firmware + 4 * i, sizeof(word));
                if (rdw(&gmu, GMU_ITCM + 4 * i) != word) {
                    if (4 * i < GMU_TCM_SIZE) {
                        wrong_code++;
                    } else {
                        wrong_data++;
                    }
                }
            }
            if (wrong_code || wrong_data) {
                printf("adreno: %u: words that do not read back as written: %u in the code memory (+ 0x3000), %u in the "
                    "data memory (+ 0x7000), of %u\n", step, wrong_code, wrong_data, words);
                return false;
            }
            printf("adreno: %u: THE LEGACY GMU'S FIRMWARE IS LOADED: %u words from %#x on read back as written; its "
                "processor stays in reset (cm3_sysreset %#x)\n", step, words, gmu.phys + GMU_ITCM,
                rdw(&gmu, GMU_CM3_SYSRESET));
            return true;
        }
 5. In step_gmu_firmware(), directly after
        if (!cx_ready() || gmu_firmware == NULL) {
            return false;
        }
    insert:
        if (GEN1) {
            return gmu_firmware_raw();
        }
Do not:
 - touch steps 15 and later, the SMMU code (space_*, SMMU_STREAM_MASK), block_new, the stop paths (stale_stop,
   gpu_block_stop, hakios_adreno_quiesce), or any A660 path or log text;
 - write GMU_GENERAL_7, CM3_SYSRESET 0, or any register outside the GMU block;
 - print any word of the firmware;
 - use put() in the copy loop (8192 log lines) or a single watch() around the whole loop (a false "THE BUS HUNG" after
   300 ms);
 - change board data, board.h, boards.py or adreno_profile.h.
Build: kernel/assemble.sh then kernel/build.sh (as in spec 043 (c)(3)); no warning in adreno.c.
Report: changed files, build result, the diff hunks, and any deviation from this brief.
```

**G7a acceptance** (with the user's yes for the boot): `cpus=2 adreno=14 adreno_skip=0x1c00 adreno_return=1`, small image
`hakios-root19-gpu.apfs`.
- Step 13: `fw-gpu/a618_gmu.bin: 32768 bytes`, then `a raw image of 32768 bytes ... the legacy form`.
- Step 14: `THE LEGACY GMU'S FIRMWARE IS LOADED: 8192 words from 0x506d000 on ...`, `cm3_sysreset 0x1`.
- `step 14: done`, `alive 20 s after step 14`, `over; back to the loader`. No `THE BUS HUNG`, no reset.
- CX stays on with the processor held (a run that stops where asked keeps CX, as at G3a). The next boot's step 4
  collapses it.
- If only the code-memory count is non-zero: Linux never reads ITCM back, so ITCM may be write-only over AHB. That is not
  a load failure by itself; the orchestrator decides whether to accept on the data-memory count alone.

## Sources
- **Repo:** `drivers/board/adreno.c` (lines as cited), `drivers/board/adreno_profile.h`, `drivers/board/board.h`,
  `drivers/board/cmd_db.h`; specs 034, 043.
- **Local:**
  - the stock a52q device tree: node names `qcom,gmu@506a000`, `gmu_user`, `gmu_kernel`, `arm,smmu-kgsl@5040000`;
    resource names `kgsl_gmu_reg`, `kgsl_gmu_pdc_cfg`, `kgsl_gmu_pdc_seq`; stream numbers; the property names
    `qcom,gpu-quirk-hfi-use-reg` and `qcom,gpu-quirk-secvid-set-once`;
  - `firmware/a52q/phone-fw/vendor-firmware/a618_gmu.bin` and `a630_gmu.bin`, structure only.
- **Public (Linux v6.17):**
  - `a6xx_gmu.c`: `a6xx_gmu_fw_load`, `a6xx_gmu_fw_start`, `a6xx_gmu_start`, `a6xx_gmu_gfx_rail_on`,
    `a6xx_sptprac_enable/disable`, `a6xx_gmu_rpmh_init`, `a6xx_rpmh_start/stop`, `a6xx_gmu_power_config`,
    `a6xx_gmu_resume`, `a6xx_gmu_shutdown`, `a6xx_gmu_force_off`, `a6xx_gmu_notify_slumber`, `a6xx_gmu_set_oob`,
    `a6xx_gmu_init`, `a6xx_gmu_memory_alloc`, `a6xx_gmu_memory_probe`, `a6xx_gmu_rpmh_arc_votes_init`,
    `a6xx_gmu_rpmh_votes_init`;
  - `a6xx_gmu.h`: `gmu_write_bulk`, boot states, idle levels;
  - `a6xx_hfi.c`/`.h`: queue init, read and write, `a6xx_hfi_start_v1`, `a618_build_bw_table`, message structs;
  - `a6xx_gmu.xml`, `a6xx.xml`: the A6XX_PDC and A6XX_PDC_GPU_SEQ domains;
  - `a6xx_catalog.c`: the A618 entry;
  - `sc7180.dtsi`: the `gmu`, `adreno_smmu` and `gpu` nodes and their OPP tables;
  - `arm-smmu.h`: the ID0 fields.
- **Vendor (LineageOS android_kernel_xiaomi_sm6250, lineage-22.2; identical in sm6150):**
  - `adreno_a6xx_gmu.c`: `a6xx_load_pdc_ucode`, `a6xx_load_rsc_ucode`, `_load_legacy_gmu_fw`, `a6xx_gmu_fw_start`,
    `a6xx_gmu_gfx_rail_on`, `a6xx_gmu_notify_slumber`, `GMU_FENCE_RANGE_MASK`;
  - `kgsl_gmu.c`: `gmu_vma`, `gmu_memory_probe`, `allocate_gmu_kmem`;
  - `kgsl_hfi.c`/`.h`: the legacy queue ids, `hfi_v1_receiver`, `hfi_start`.

## Status log
- 2026-12-03: design written; nothing built, booted or written to the phone.
  - Findings: `a618_gmu.bin` is a raw 32 KiB ITCM+DTCM image (not the A660 block format).
  - `0xbabeface & GMU_FAILED` is non-zero, so the A660 start and HFI failure tests misread a legacy boot.
  - The SMMU has 3-bit stream IDs (from G4's `idr0`), so the A660 SMR mask 0x400 cannot be used.
  - The PDC's third RPMh address (0x30090 in Linux and KGSL) does not match this phone's `gfx.lvl` (0x30050) and must be
    resolved before any PDC write.
  - `GMU_CHIP` is already right for 0x06010800 (correction to spec 043 §2).
  - On gen1, `stale_stop` never resets the GMU (the hub-clock test) and both stop paths compare the A650 RSC word.
  - Linux and the SM7125 KGSL (LineageOS sm6250, byte-identical to sm6150) both write 0x30090; G7d follows them, and
    G7c's cmd-db lookup confirms it.
  - Sub-steps G7a to G7h are defined in the task's order: TCM, then RSCC (G7b), then SMMU and PDC reads (G7c), then PDC
    writes (G7d). G7f is the first run of the GMU's processor.

  Next: the orchestrator hands the G7a brief (section 10); the G7a boot waits for the user's yes.
- 2026-12-03 (G7a, `cpus=2 adreno=14 adreno_skip=0x1c00 adreno_return=1`, small image `hakios-root19-gpu.apfs`; ACCEPTED): cap 14. Implemented from the section 10 brief by a small-model implementor (five edits, one file; the orchestrator read the diff: identical to the brief) and built with no error and no warning in adreno.c. Step 13 accepted `a618_gmu.bin` as the legacy raw form (the first-words check passed). Step 14 held the GMU's processor in reset (`cm3_sysreset` 0x1 read back) and wrote the 32768-byte image word by word from the GMU block + 0x3000 (code memory, never written before on this phone) through + 0x7000 (data memory), then read every word back: **"THE LEGACY GMU'S FIRMWARE IS LOADED: 8192 words from 0x506d000 on read back as written; its processor stays in reset (cm3_sysreset 0x1)"**: zero mismatches in the code memory and zero in the data memory (so the code memory is readable over AHB here, unlike the case Linux never reads it back). No hang (`THE BUS HUNG` absent), no reset, no panic, `alive 20 s after step 14`, clean return to the loader. Only the GMU block was written. CX and the clocks stay on, as after G3 (the next kernel's step 4 collapses CX). **Next: G7b** (needs its own yes): the legacy RSCC program written to the RSCC block (the first writes there) plus the stop-path fixes for the legacy GMU (spec section 3.6) so that a failed boot never leaves the GMU running.
- 2026-12-03 (G7b, `cpus=2 adreno=15 adreno_skip=0x1c00 adreno_return=1`, small image `hakios-root19-gpu.apfs`; ACCEPTED): cap 15. No G7b brief was in this spec, so the orchestrator wrote one from sections 3.3 and 3.6 (a small-model implementor made the edits, the orchestrator read the diff; build: no error, no warning in adreno.c). **Two deliberate departures from the wording of section 3.6**, because the fix as written would have made the next boot do things this spec reserves for later sub-steps: on a legacy GMU `stale_stop` (a) skips the RSC sleep handshake (not before G7d: the PDC is not programmed, nothing may hand the RSC to the sequencer, and after this stage the RSCC holds the legacy program) and (b) skips the SMMU stream table writes (not before G7c: they would have been the first SMMU writes, triggered by step 4 of this very boot since G7a left CX on). It still resets the GMU (`cm3_sysreset` 1), checks GX off and collapses CX; its clock test no longer needs the hub clock the A618 lacks (so on a legacy GMU a left-on GPU block takes the full path instead of only collapsing CX). `RSCC_PROGRAM_0` (0xa7a506a0 for gen1) is used in both stop paths. **G7d must remove the two gates.** Step 15 on a legacy GMU is `gmu_rscc_legacy()`: with the processor in reset (checked), the RSCC words of section 3.3 step 1, no handshake, no PDC. Booted: step 4 found CX on (left by G7a), took it down through the new gen1 stale path (GX off already, CX collapsed to 0x222001) and switched it on again; step 14 reloaded the firmware (8192 words read back); step 15: `rscc seq_mem` words read back **0xa7a506a0, 0xa1e6a6e7, 0xa2e081e1, 0xe9a982e2, 0x0020e8a8** (as written; before G7b `seq_mem_0` read 0 at G4), `hidden_tcs_cmd2_data` 0x80000000, `pdc_slave_id_drv0` 0x1, `rsc_status0_drv0` 0x1000000 (bit 24 set by our write, bit 16 "asleep" clear: no handshake happened, as intended), `cm3_sysreset` 0x1. "THE LEGACY GMU'S RSCC PROGRAM IS WRITTEN". No hang, no reset, no panic, clean return. So the RSCC at GMU+0x23000 is writable by this kernel. CX and the clocks stay on, the processor held, the RSC never handshaken; the next boot's step 4 collapses CX. **Next: G7c** (needs its own yes): GMU memory and SMMU stream 5 with mask 0 (the first SMMU writes), PDC and cmd-db reads.
- 2026-12-03 (G7c, `cpus=2 adreno=15 adreno_skip=0x1c00 adreno_return=1`, small image `hakios-root19-gpu.apfs`; ACCEPTED): no cap change (steps 13 to 15). No G7c brief was in this spec: the orchestrator wrote one from sections 3.2 and 3.3 (small-model implementor; diff read; build: no error, no warning in adreno.c). Step 13 on a legacy GMU now also makes the GMU's memory (dummy 0x60000000 4 KB, icache 0x4000 and dcache 0x44000 of 0x3c000 each, HFI 0x60100000, debug 0x60200000 and log 0x60300000 of 16 KB, the last three mapped for privileged and unprivileged accesses, all non-cacheable) and calls the A660 `space_on()` with `SMMU_STREAM_MASK` 0 on a legacy GMU (the SMR mask 0x400 is above this SMMU's 3-bit stream ids). **The first SMMU writes on this phone were taken by the hypervisor**: `smr[1]` read back 0x80000005 (valid, stream 5, mask 0), `s2cr[1]` 0x1 (context 1), `cbar[1]` 0x1f300, `cba2r[1]` 0x1, context 1 `sctlr` 0x1027 (on), `ttbr0` 0x10001f9908000 (our table, tagged with the context), `tcr` 0x803519, `tcr2` 0x38011, `cb fsr` 0x400 (format bit only), **`sgfsr` 0: no fault**; no "SMMU REFUSED", no "did not take what was written". Step 15: the RSCC program was rewritten and read back (idempotent), then the PDC was read for the first time (all reads answered; **nothing is programmed there yet**: `gpu_enable` 0, `gpu_seq_start_addr` 0, TCS1 and TCS3 control, enable bank, wait bank and command 0 all 0, `pdc_seq` mem all 0). **cmd-db names** (kind 3 = rails by level, kind 5 = bus clock managers): 0x30000 `cx.lvl`, 0x30010 `mx.lvl`, 0x30050 `gfx.lvl`, **0x30090 `xo.lvl`** (so the address both Linux and the vendor driver use as X in the PDC's third command is a real RPMh rail on this phone, the crystal's: the open risk of section 6 is cleared: no stop needed before G7d), 0x50000 `MC0`, 0x5003c `SH0`, 0x5000c `ACV`, 0x5007c `SN12` (the bandwidth addresses of the A618 table all exist). The end of the run took the stream down (`space_off`) and collapsed CX (`cx_gdscr` 0x222001, `cx_hw_ctrl` 0x5ff4). No hang, no reset, no panic, clean return. The wake command's third word therefore sets the XO rail's level (index 3) and the sleep command's third word 0; the earlier reading of X as a "GX-like" rail was wrong. **Next: G7d** (needs its own yes; the first writes outside the GPU block, to the PDC and its sequencer memory in AOSS, then the RSC sleep and wake handshakes; the two gates added to `stale_stop` in G7b must come out in G7d).
- 2026-12-03 (G7d, `cpus=2 adreno=15 adreno_skip=0x1c00 adreno_return=1`, small image `hakios-root19-gpu.apfs`; ACCEPTED): no cap change. No G7d brief was in this spec: the orchestrator wrote one from sections 3.3 and 3.6 (small-model implementor; diff read; build: no error, no warning in adreno.c). Step 15 on a legacy GMU is now `gmu_rscc_legacy() && gmu_pdc_look() && gmu_pdc_legacy()`. `gmu_pdc_legacy()` takes the three command addresses from RPMh's command database by name (`mx.lvl`, `cx.lvl`, `xo.lvl`; it refuses if one is missing or has too few levels: the wake data uses indices 2, 2 and 3) instead of hard-coding them, and with the processor held in reset (checked) writes: the 5 sequencer words (0xfebea1e1, 0xa5a4a3a2, 0x8382a6e0, 0xbce3e284, 0x002081fc) into `pdc_seq` (0xb490000), TCS1 (sleep: mx 1, cx 0, xo 0) and TCS3 (wake: mx 2, cx 2, xo 3) with enable bank 7, wait bank 0, control 0 and message id 0x10108 per command, `gpu_seq_start_addr` 0 and `gpu_enable` 0x80000001. **The first writes to the PDC and to AOSS memory all read back as written** ("THE LEGACY GMU'S PDC PROGRAM IS WRITTEN AND READ BACK"). Then the two handshakes (a6xx_rpmh_stop/start): control request 1 -> `rsc_status0_drv0` **0x1010006** (bit 16 "asleep" set; the sequencer took the channel); request 0; request 2 -> `rscc_control_ack` **0x3** (bit 1 set), `seq_busy_drv0` 0 (idle), `rsc_status0_drv0` **0x1000000** (awake again): "THE LEGACY GMU'S RPMh CHANNEL SLEEPS AND WAKES THROUGH THE PDC". 20 s watch: no reset. The end of the run put the RSC to sleep again by `gpu_block_stop` (`rsc_status0_drv0` 0x1010006), took the SMMU stream down and collapsed CX (`cx_gdscr` 0x222001). No hang, no reset, no panic, clean return. `stale_stop` changes in this stage: the RSC sleep on a legacy GMU now runs only if `gpu_enable` reads 0x80000001 (the PDC is programmed; so a leftover state from G7b/G7c can never hand the RSC to an empty PDC), and the SMMU stream writes, proven since G7c, are no longer gated. **The RPMh votes of the GPU's own channel (mx, cx, xo) were driven by the sequencer for the first time** (sleep 1/0/0, wake 2/2/3); nothing misbehaved. **Next: G7e** (rehearsal: every start register written with the processor still in reset, the HFI table in memory; no yes needed beyond the register writes inside the GMU block) and then **G7f, the first run of the GMU's processor** (own yes).
- 2026-12-03 (G7e, `cpus=2 adreno=16 adreno_skip=0x1c00 adreno_return=1`, small image `hakios-root19-gpu.apfs`; ACCEPTED after one correction): cap 16. No G7e brief was in this spec: the orchestrator wrote one from sections 3.4 and 3.7 (small-model implementor; diff read; build: no error, no warning in adreno.c). Step 16 on a legacy GMU is `gmu_start_legacy()`: it needs CX, the GMU's SMMU stream and the awake RPMh channel (steps 4, 13, 15 in the same run), checks the processor is in reset, the RSC awake and **GX off (`gx_gdscr` 0x222001)**, builds the HFI v1 message table in the GMU's HFI memory (version 0, 30 words, 2 queues, ids 0 and 4, queue 0 at +0x1000 and queue 1 at +0x2000, 1024 words each, rx_wm 1, tx_wm 1, rx_request 1), masks every GMU interrupt (`ao_host_interrupt_clr/mask`, `gmu2host_intr_clr/mask` all ~0) and writes the start registers: `general_7` 1, `cm3_fw_init_result` 0, `cm3_boot_config` 2, `hfi_qtbl_addr` 0x60100000, `hfi_qtbl_info` 1, `ahb_fence_range_0` 0x80a008a0, `cm3_cfg` 0x4052, `pwr_col_cp_resp` 0, `pwr_col_cp_msg` 0x60300003, `sys_bus_config` 1, `icache_config` 1, `dcache_config` 1, `pwr_col_inter_frame_ctrl` 0x9c40400, `hfi_sfr_addr` GMU_CHIP (reads back **0x06018000**, as spec section 1.1 predicted) and `rpmh_ctrl` |= 0xf11 (0 -> 0xf11). `cm3_sysreset` is never written: it reads 0x1 at the end, **the processor did not run**. First boot: 15 of 19 read back as written; the other four did not: **`sys_bus_config`, `icache_config` and `dcache_config` (the block at GMU + 0x13000, never written before on this phone) read 0 after being written 1, and `cm3_cfg` reads 0x52 after 0x4052** (bit 14 is not kept). No fault, no hang: the pattern is a write-only trigger rather than a refused write, and Linux never reads these back either. The check therefore compares only the bits meant to read back (a per-register mask: 0 for the three cache and bus registers, 0x3fff for `cm3_cfg`); what the four return is still printed. Second boot (the one accepted): "THE LEGACY GMU IS SET UP FOR ITS START: 19 registers and the message table written, read back; its processor is still in reset"; `alive 20 s after step 16`; the stop took the stream down, put the RSC to sleep and collapsed CX (`cx_gdscr` 0x222001); no hang, no reset, no panic. **What G7f must watch**: if the firmware faults early, the three cache and bus configuration registers (which we cannot verify) are the first suspects. **Next: G7f, the first run of the GMU's processor** (needs its own yes): the one new action is `cm3_sysreset` 1 then 0, then polling `cm3_fw_init_result` for 0xbabeface (up to 500 ms), then `hfi_ctrl_init` 1 and `hfi_ctrl_status` bit 0, with the interrupts masked and the 3D core off; the stop path must reset the GMU (`gmu_runs` set before the release) and use the force-off sequence of section 3.6 hole 3 instead of the A660's slumber message. G7f therefore also needs the stop-path change.
- 2026-12-03 (G7f, `cpus=2 adreno=16 adreno_skip=0x1c00 adreno_return=1`, small image `hakios-root19-gpu.apfs`; **GPU SIDE PASSED, but the phone stopped answering after the run: needs a hard restart; cause not found**). No G7f brief was in this spec: the orchestrator wrote one from sections 3.4, 3.6 and 3.7 (small-model implementor; diff read; build: no error, no warning in adreno.c). Changes: `gmu_start_legacy()` now ends with the release (`gmu_runs` set first, `cm3_sysreset` 1, `pwr_col_cp_resp` 0, `cm3_sysreset` 0, poll `cm3_fw_init_result` for 0xbabeface up to 500 ms, then `hfi_ctrl_init` 1 and `hfi_ctrl_status` bit 0); `gmu_force_off_legacy()` (keepalive 0, both interrupt masks ~0, wait for the four RSCC TCS status bits, AHB fence status clear 7, fence control 0) runs in `gpu_block_stop()` before the reset when `gmu_runs` on a legacy GMU; `gmu_talks` is never set (no HFI message is sent). **Read from the log saved by the loader (`oem read logdump`) after the restart**: **`cm3_fw_init_result` 0xbabeface: "THE LEGACY GMU'S FIRMWARE RUNS"**; `hfi_ctrl_status` 0x1 (bit 0): **"THE LEGACY GMU'S MESSAGE QUEUES ARE UP"**; `hfi_version_info` 0; `ao_host_interrupt_status` 0; `rpmh_power_state` 0xf; `sptprac_pwr_clk_status` 0xd4 (unchanged: the 3D core has no power and no clock); `ao_gpu_cx_busy_status` 0x71000000 (was 0x30000000 before the release); `gx_gdscr` 0x222001 (**GX stayed off**); `sgfsr` 0 (**no SMMU fault**); the 20 s watch passed; the stop took the documented path (force-off writes, `cm3_sysreset` 1, GX off, RSC asleep `rsc_status0_drv0` 0x1010006, stream 5 taken down, CX collapsed `cx_gdscr` 0x222001, `cx_hw_ctrl` 0x5ff4) and printed "adreno: over; back to the loader", after which the loader flushed its log. No `THE BUS HUNG`, no panic. **What went wrong:** after that return the phone showed on USB as `xnuloader` but answered no fastboot command (`getvar` failed with pipe errors e00002d6 then e00002ed, `oem log` blocked); a hard restart (Power + Volume Down) brought it back and the log above was recovered. This never happened after G7a to G7e, which ended the same way without ever running the processor, so the run is the new factor. **Hypotheses, not yet tested**: (1) state the firmware left behind that the loader's own return path trips on (the GPU's RPMh channel / PDC left programmed with the RSC asleep and `gpu_enable` still 0x80000001; a spurious GMU interrupt line after CX was collapsed with the processor having run); (2) the firmware's own side effects (it started with the 'cold boot' option, wrote to its log and HFI memory, may have armed its watchdog); (3) the USB controller or its power state disturbed by a vote change from the GPU's RSC (xo/cx/mx sleep votes 0/0/1 after a run). **Experiments to separate them, one boot each, each needing a possible hard restart:** (a) the same run without the HFI start (stop right after 0xbabeface); (b) the same run, but at the end leave CX and the RSC as a run that stops at `adreno=N` does (no collapse; the next kernel's step 4 cleans up), to see whether the collapse after a run is the trigger; (c) clear `gpu_enable` and the RSC program at the end. **Do not use this stage's end-of-run cleanup as final until one of them returns to a loader that answers.** The code is committed with this note because `adreno=16` is only reached when asked for (a legacy-GMU board is silent without `adreno=`), so a normal boot is not affected.
- 2026-12-03 (G7f experiment (b): the end of a legacy-GMU run no longer collapses CX; `cpus=2 adreno=16 adreno_skip=0x1c00 adreno_return=1`; **RESULT: the post-run hang is gone; a workaround, not an explanation**). Change: in `gpu_block_stop()` the `gmu_space_is_on` branch sets `power_off = !GEN1` instead of `true`: after a run on a legacy GMU the force-off, the GMU reset, GX check, RSC sleep (`rsc_status0_drv0` 0x1010006) and the stream take-down are all done as before, but **CX is left on** (its collapse is done by the next boot's step 4, as for the stops at G3 to G5). Runs: (1) the first boot: firmware runs (0xbabeface), queues up, clean return, **the loader answered** (`getvar product` = xnuloader 240 s later) and the log came back; (2) the second boot **panicked in step 4** (kernel data abort in `stale_stop`, the address 0x4500 in x0 and the PDC's physical 0xb294500 in x1): **a bug of G7d's `stale_stop` change**: it reads `gpu_enable` with `rdw(&pdc, ...)`, which does not map the block the way `get()` does, and `stale_stop` mapped only `gmu` and `rscc`; it had never run on a legacy GMU with CX left on before (G7d to G7f runs ended with CX collapsed). Fixed with `need(&pdc)` in `stale_stop`. The panic cost nothing: the loader returned and answered; (3) the third boot, with the fix: **step 4 found CX on after a GMU run, took the block down (`cx_gdscr` 0xf8222000 -> 0x222001: GMU reset, GX off, RSC already asleep so no handshake, stream taken down, CX collapsed), the firmware ran again (0xbabeface), the queues came up, clean return, the loader answered.** So the next-boot cleanup after a run works, and collapsing CX **mid-run** (step 4, with the GMU held in reset) is harmless; only the collapse **at the end of the run, right before the return to the loader** was followed by the hang (1 of 1, against 2 of 2 clean returns with CX left on). The mechanism is not known: it is something the loader's own return path or USB side does not tolerate after the GMU has run and CX goes down, or the CX collapse with the GPU's DRV votes just set to 'asleep'. For G8 onwards a run must still end properly (the 3D core's power, then the GMU, then CX), so this has to be understood before the GPU driver is allowed to power CX down at the end of a run; for now CX stays on at the end of every legacy-GMU run and the next boot's step 4 takes it down. **G7f is accepted on this basis** (firmware runs, HFI queues up, GX off, no SMMU fault, repeatable, the phone stays reachable). **Next: G7g** (own brief and yes): the HFI messages INIT then FW_VERSION on queue 0 and the answers on queue 1 ("the GMU accepts INIT", spec section 3.4).
- 2026-12-03 (G7g, `cpus=2 adreno=17 adreno_skip=0x1c00 adreno_return=1`, small image `hakios-root19-gpu.apfs`; **ACCEPTED: this is G7's acceptance**). Cap 17. Written by the orchestrator directly from section 3.4 (the edits are small and interlocked; the diff is 51 added lines and 8 changed). **Legacy branches of the A660 helpers** (reuse table of 3.4): `HFI_QUEUE_OFFSET(n)` (queue n's words at +0x1000 x (n+1) of the HFI page on a legacy GMU, not `HFI_QUEUE_AT`); `hfi_receive()`: the read index is not rounded to four words, an answer is type 2 (not 1), it prints the answer's words; `hfi_send()`: no padding to four words, queue 1 looked at every time (the legacy GMU's interrupts are masked), the failure test on `cm3_fw_init_result & 0xe00` is skipped on a legacy GMU (0xbabeface contains those bits: it would have read "started" as "failed"), no read of the A660's debug queue; new `hfi_start_legacy()` (step 17 on a legacy GMU; the A660's core power is not touched: `step_core_power` returns it first): needs the GMU running with its queues (`hfi_ctrl_status` bit 0, read), then **INIT** (id 0, 5 words: segment 0, debug buffer 0x60200000, 0x4000 bytes, boot state 1 = cold) and **FW_VERSION** (id 1, 2 words: 0x100a0000). `gmu_talks` is not set (no A660 slumber at the stop). Booted: firmware runs, queues up (as G7f), then **"the GMU accepts INIT"**: the answer is `0x2047e 0x100000 0, then 0xe550e55` (an ack header of 4 words: id 0x7e, type 2; word 1 echoes our header's sequence number 1; verdict 0); **"the GMU accepts FW_VERSION"**: `0x12047e 0x200001 0, then 0x10110000` (ack of message number 2, verdict 0; payload word 0x10110000: the version the firmware supports: major 1, minor 1 in the same layout as the 0x100a0000 we sent). **GX still off** (`gx_gdscr` 0x222001, `sptprac_pwr_clk_status` 0xd4 before and after), `sgfsr` 0 (no SMMU fault), no error message from the GMU, 20 s watch passed, clean return, CX left on as since G7f experiment (b), and the **loader answered afterwards** (`getvar` = xnuloader). So the legacy GMU boots from `a618_gmu.bin` on this phone, speaks HFI v1 on our queues and acknowledges the protocol; **G7 is done** apart from the optional sub-steps: G7h (the boot request that asks the GMU to power the GX rail, PERF_TABLE v1, BW_TABLE and TEST) is also what G8 needs. **Open before G8:** (1) the post-run hang that came with collapsing CX at the end of a run (workaround in place, cause unknown, see the experiment (b) entry); (2) `ao_gpu_cx_busy_status` read 0x71000000 with the firmware running (0x30000000 before), meaning not yet looked up. **Next: G8** (the 3D core's power: needs its own spec section, a brief and a yes: boot OOB, GX rail, SPTPRAC; the risky part is the first time GX has power, with the zap shader still to be authenticated at G6's second and third calls).
- 2026-12-03: the G8 design is in `045-gpu-g8-core-power.md` (core power: boot request, PERF/BW/TEST tables, GBIF, SMMU context 0, zap shader, SQE microcode, sub-steps G8a to G8i, the brief for G8a).
