# 027 — Hypervisor, SMMU and firmware routes to the touch controller (research)

Status: research only (2026-12-02). Nothing was built, booted or written to the phone. This file is the only write.
Scope: why the FTS5 touch controller on SE7 (`0xa84000`, I2C 0x49) cannot be reached from EL1, and which route is most likely to work. It follows spec 012, section "Results of the phone boots".

Evidence labels:
- **VERIFIED**: read in a source file or measured in a log. The location is given.
- **INFERRED**: a conclusion drawn from verified facts.
- **UNKNOWN**: not settled.

Short source names used below:
- **Linux** = torvalds/linux master, fetched 2026-12-02: `drivers/iommu/arm/arm-smmu/arm-smmu-qcom.c`, `arm-smmu.c`, `arm-smmu.h`, `drivers/firmware/qcom/qcom_scm.[ch]`, `drivers/soc/qcom/qcom-geni-se.c`, `drivers/i2c/busses/i2c-qcom-geni.c`, `arch/arm64/boot/dts/qcom/sc7180.dtsi`.
- **SamK** = Samsung's sm7150-family downstream kernel (github `eun0115/android_kernel_samsung_sm7150`): `drivers/iommu/arm-smmu.c`, `drivers/dma/qcom/gpi.c`, `drivers/pinctrl/qcom/pinctrl-atoll.c`, `drivers/input/touchscreen/stm/fts5cu56a/fts_ts.c`.
- **QcomXBL** = Qualcomm boot_images source for SDM670 (github `Rivko/android-firmware-qti-sdm670`, `boot_images/QcomPkg/...`). This is the same UEFI driver family as the a52q binaries, one generation older.
- **Mu** = `~/a52-build/mu36/Mu-Silicium-3.6`; its a52q binaries are in `Binaries/a52q`.
- **LiveDT** = `~/a52-build/phone-live.dts`, the stock device tree, decompiled. It is not quoted beyond node names, addresses and stream IDs.

## Summary

### The most important finding: the TLMM addresses are wrong
This finding changes the conclusion of spec 012.

The reset that spec 012 blames on "protected touch pins" was most likely caused by reading the wrong address.
- **VERIFIED:** `drivers/board/tlmm.h:23` computes a pin's configuration register as `0x3400000 + 0x1000*n`.
- **VERIFIED:** `stm_fts.c:270-277` therefore read `0x3406000` and `0x3407000`.
- **VERIFIED:** On this SoC the TLMM is split into tiles. The register of pin n is `0x3400000 + tile + 0x1000*n`:
  - SamK `pinctrl-atoll.c:28` sets `NORTH 0x00500000`, and lines 1247 and 1249 put gpio6 and gpio7 in the NORTH tile.
  - Linux `pinctrl-sc7180.c` places pins 6, 7 and 9 in NORTH, and `sc7180.dtsi` gives the north tile at `0x03900000`.
  - The a52q UEFI's `Binaries/a52q/RawFiles/uefiplat.cfg:48-50` maps only `TLMM_WEST 0x3500000`, `TLMM_NORTH 0x3900000` and `TLMM_SOUTH 0x3D00000`, each 0x300000 long. Nothing is mapped at `0x3400000-0x34FFFFF`.
- So gpio6 is at **`0x3906000`**, gpio7 at `0x3907000` and gpio9 at `0x3909000`. The address the kernel read, `0x3406000`, is not a pin register at all.
- **VERIFIED:** The earlier bit-bang used the same linear formula: `i2c_gpio.h:34-35,125-126` through `tlmm.h`.
- **VERIFIED:** No log in `~/a52-build/logs/` shows any a52q TLMM access through `tlmm.h` succeeding. There is no `vibrator: pulse` line and no `stm: pins:` line.
- **INFERRED:** Both resets came from touching an address that is not a pin register. They say nothing about whether gpio6 and gpio7 are protected. Whether those pins are protected is **UNKNOWN** until they are read at the right address.
- The haptic driver (gpio57, WEST tile, correct address `0x3539000`) and any other a52q driver that includes `tlmm.h` have the same bug. **VERIFIED** for `haptic_coindc.c:26-42`.

### Verdict per route

| Route | Feasibility | Risk of a phone reset | Effort | Key evidence |
|---|---|---|---|---|
| **A**: write an SMMU stream-match entry from EL1 | **MEDIUM** | low to medium. The writes go to registers the hypervisor traps. The worst case is a reset, which can be recovered. | 1–2 days | Linux and Qualcomm's own UEFI write SMR/S2CR from EL1 on QHEE SoCs (Q1, Q2). Stream 0x4d6 matches no group (measured). |
| **B**: a hypervisor or SCM call | **LOW** | low | unknown | No documented SCM call maps a stream ID for HLOS. `restore_sec_cfg` and `hyp_assign` do other jobs (Q1). |
| **C**: a UEFI I2C service through the loader | **LOW** | medium | 3–5 days, then likely blocked | The UEFI I2C config has no entry for SE7, and its firmware load writes the QUPV3_SEC block that hung EL1 (Q4). |
| **D**: Samsung's secure-touch handover | **LOW** | none | — | The FTS5 driver's secure touch uses only `pm_runtime`, with no SMC. It is not what puts SE7 in GSI mode (Q5a). |
| **E**: other inputs | **HIGH** | none | ~1 day (E1) | The loader already serves fastboot commands while the kernel runs (`commands.c`, "a kernel is running" branch; `othercore_start.c:186`). A host-injected tap through a mailbox needs no secure resource. The SPMI buttons are under way. |
| **F** (new): bit-bang I2C at the corrected TLMM addresses | **UNKNOWN** (could be HIGH) | low for the read-only pin read; medium for writes | 1 day | The earlier "protected pins" result is explained by the wrong address (see above). This reopens decision D2 if the pins read back sane. |

**Recommended order:**
1. E1, as a working input regardless of the rest.
2. The read-only experiments X1 and X2 below.
3. Then F or A, depending on what X2 shows.

Route C, the UEFI path, is not worth building.

## Q1. The hypervisor and its interface

### Which hypervisor: QHEE (INFERRED, strong)
- **VERIFIED:** The UEFI's firmware build is `BOOT.XF.3.1-00589-SM6150LZB-2` (Mu `Binaries/a52q/README.md`). That is the SM6150/7150 boot generation (2019–2020).
- **VERIFIED:** The UEFI memory map reserves `0x80000000` for 6 MB, named "HYP" (`uefiplat.cfg:9`). A hypervisor image is resident.
- **VERIFIED:** LiveDT shows a QHEE-era (msm-4.14) system:
  - It has `qcom,tz-log` with `qcom,hyplog-enabled`.
  - `apps_smmu` is `qcom,qsmmu-v500` with `qcom,skip-init`.
  - It has `qcom,hyp_secure_alloc` heaps.
  - There is no `gunyah`, `haven` or `qcom,gh-*` node (grep).
- **UNKNOWN:** No primary source names the hypervisor of the SM7125. Gunyah is documented for newer Qualcomm platforms. Mainline LKML text speaks of "Gunyah or QHEE" without a list of SoCs.

### Its public interface from the non-secure OS
The interface is Qualcomm SCM (SMC, SIP owner). The function IDs below are **VERIFIED** in both Linux `qcom_scm.h:117-127` and Mu `QcomPkg/Include/Protocol/scm_sip_interface.h:2187-2843`.

| Call | Service / command | SMC ID | What it does |
|---|---|---|---|
| `qcom_scm_restore_sec_cfg` | MP 0x0C / 0x02 | 0x02000C02 | "Restores VMIDMT/xPU/SMMU configuration of a device's SMMU global space" (`scm_sip_interface.h:2283`). It is used after a power collapse and does not map anything. |
| `iommu_secure_ptbl_size` / `iommu_secure_ptbl_init` | MP / 0x03, 0x04 | 0x02000C03 / C04 | Page-table memory for TZ's own *secure* (content protection) SMMU contexts. |
| `iommu_set_cp_pool_size` | MP / 0x05 | 0x02000C05 | Content-protection pool. |
| `hyp_assign` (`qcom_scm_assign_mem`, `HYP_MEM_PROTECT_ASSIGN`) | MP / 0x16 | 0x02000C16 | Moves ownership of physical memory between VMIDs (`qcom_scm.c:1270-1330`). |
| `qsmmu500_wait_safe_toggle` | SMMU_PROGRAM 0x15 | — | Turns off sdm845's wait-for-safe logic (`arm-smmu-qcom.c:604`). |

**INFERRED:** None of these asks the hypervisor to map a stream ID for HLOS. Every Linux path for a non-secure master writes the SMMU registers directly, and the hypervisor traps and checks those writes (next section).

### What a non-secure EL1 write to the SMMU does under QHEE
- **VERIFIED:** The hypervisor traps and emulates the HLOS SMMU global registers:
  - `arm-smmu-qcom.c:473-479`: "the hypervisor does not correctly trap and emulate accesses to the additional registers".
  - Commit f9081b8ff593: "The firmware found in some Qualcomm platforms intercepts writes to S2CR in order to replace bypass type streams with fault; and ignore S2CR updates of type fault."
  - The v2 series names SDM845, SM8150 and SM8250.
- **VERIFIED:** Linux detects that firmware behaviour at probe (`qcom_smmu_cfg_probe`, `arm-smmu-qcom.c:451-534`):
  - It writes BYPASS to the last S2CR and reads it back.
  - If the value does not read back, it reserves the last context bank with SCTLR=0 and CBAR=S1_TRANS_S2_BYPASS.
  - It then routes every "bypass" stream as TRANS to that bank (`qcom_smmu_write_s2cr`, `:549-582`).
  - It also marks every SMR already VALID (left by the firmware) as BYPASS-owned and keeps it (`:517-531`).
- **VERIFIED:** sc7180 uses `qcom_smmu_500_impl0_data` (`arm-smmu-qcom.c` match table: `qcom,sc7180-smmu-500`). `qcom_smmu_def_domain_type` gives IDENTITY only to the listed clients: mdss, mss-pil, adreno (`:406-431`, `:584-590`). GPI is not among them.
- **VERIFIED:** Downstream `qcom,skip-init` keeps the firmware's SMR/S2CR and context banks:
  - SamK `arm-smmu.c:4400-4406` does not reset them.
  - `arm_smmu_handoff_cbs` (`:4533`) adopts the valid TRANS entries.
- **VERIFIED:** Qualcomm's own UEFI, at EL1 under the hypervisor, writes SMR and S2CR directly.
  - QcomXBL `Drivers/HALIOMMUDxe/HALIOMMU.c:67-98` (`program_smr_s2cr_to_cb`):
    - It picks the first SMR with VALID=0 below `NUMSMRG-1`.
    - It writes `SMR = stream | VALID`, then `S2CR = TYPE TRANS, CBNDX = cb`.
  - `get_free_cb` (`:133-170`) takes a bank whose CBAR is 0, S1_TRANS_S2_FAULT, or S1_TRANS_S2_BYPASS with the unused VMID, and sets it to S1_TRANS_S2_BYPASS.
  - The domains for SDC, UFS and USB are "bypass" (`HALIOMMUDxe.c:85-140`; SCTLR = `HAL_IOMMU_BYPASS_NON_CCA_SCTLR_VAL`).
- **VERIFIED:** Mu-Silicium writes S2CR and SMR from EL1 on other QHEE SoCs: `ArmSmmuDetachLib.c:115-178` (S2CR to FAULT, then SMR invalid), called on Bonito (SDM670), Kamorta, Nicobar and Palima (`PlatformSec.c`). It is commented out for RennellPkg, the a52q's.
- **VERIFIED:** Rewriting entries that already exist crashes the a52q UEFI. Mu `Binaries/a52q/README.md`:
  - HALIOMMUDxe: "IOMMUs for USB and SD Card are already present, If reset again UEFI crashes."
  - UFSDxe: "An MMU Domain is already setup by the previous firmware and gets re-set again, causing a crash."
- **INFERRED:** That crash is a stream-match conflict: a second SMR for a stream that is already matched. Our `sCR0.SMCFCFG = 1` makes a conflict fault (Q3). Stream 0x4d6 is matched by no group (measured), so a single new entry for it does not conflict.
- **What a write to a protected entry does:**
  - **VERIFIED** for S2CR: BYPASS becomes FAULT, and FAULT is ignored (commit text above).
  - **UNKNOWN** for SMR writes naming a stream that belongs to a secure VM, and for any write to sCR0. Avoid both.
  - No source documents a reset or bus error as the reaction to an ordinary HLOS SMR/S2CR write. Linux does these writes on every boot of every sc7180 board.

## Q2. How Linux makes the GPI DMA of gpi_dma1 work

- **VERIFIED, LiveDT:**
  - `gpi_dma1: qcom,gpi-dma@a00000` has `iommus = <&apps_smmu 0x4d6 0>`, `qcom,smmu-cfg = <1>` and `qcom,iova-range = <0x100000 0x100000>`.
  - `gpi_dma0` uses stream 0x56. The `qupv3_1` wrapper's `iommus` is 0x4c3.
  - `qupv3_se7_i2c: i2c@a84000` has `dmas = <&gpi_dma1 0 1 3 64 0>, <&gpi_dma1 1 1 3 64 0>`.
  - The touch node `touchscreen@49` is `stm,fts_touch` under SE7.
  - `apps_smmu` is `qcom,qsmmu-v500` with `qcom,skip-init`.
- **VERIFIED, SamK `gpi.c`:**
  - `GPI_SMMU_ATTACH BIT(0)` and `GPI_SMMU_S1_BYPASS BIT(1)` (`:603-604`).
  - Because the value is 1 (attach, not S1 bypass), `qcom,iova-range` is required (`:2978-2990`).
  - The block is attached to an `arm_iommu` mapping (`:2892`). The GPI stream is therefore **translated** by a stage-1 context bank. Linux programs that bank itself at attach time: `arm_smmu_master_alloc_smes` → `arm_smmu_find_sme` → `arm_smmu_write_sme` (Linux `arm-smmu.c:950-1028`). Neither the firmware nor the hypervisor programs it in advance.
  - The 0x4d6 entry the stock Android kernel creates is therefore not present under UEFI. That matches the measurement.
- **VERIFIED:** Linux writes S2CR first, then SMR (`arm_smmu_write_sme`, `arm-smmu.c:981-986`).
- **VERIFIED:** Mainline `sc7180.dtsi` has no GPI DMA node at all (grep), and mainline `i2c@a84000` has no `dmas`. Mainline sm7125-samsung (a52q v2 series, July 2026) lists no touchscreen and no I2C ([cover letter](https://lkml.rescloud.iu.edu/2607.0/08588.html)).
- **VERIFIED:** Mainline `i2c-qcom-geni.c:1109-1137`:
  - It loads the firmware only if the protocol is invalid.
  - It reads `GENI_IF_DISABLE_RO`. If FIFO is disabled, it uses GPI only.
- **VERIFIED:** Neither GPI driver calls `hyp_assign` or `assign_mem` (grep of SamK `gpi.c` and Linux `gpi.c`).
- **Conclusion (INFERRED):** An EL1 OS adding its own SMR/S2CR entry for 0x4d6 is exactly what Linux does on this SoC. The differences are that Linux translates, and that it does so after the hypervisor's probe-time checks. An EL1 OS may do the same, as long as it does not touch the entries that already exist.

## Q3. Decoding the measured SMMU registers, and a safe write sequence

Field positions come from Linux `arm-smmu.h:27-163`. sCR0 bits 16–23 come from Qualcomm `qbox` `smmu500_gen.h` (`SCR0_SMCFCFG` bit 21) and u-boot `developerbox.c:99-101` (`SHCFG [23:22]`, `MTCFG 20`, `MemAttr [19:16]`).

**sCR0 = 0x280406** (measured, `staged-touch2/3`):

| Field | Value | Meaning |
|---|---|---|
| CLIENTPD | 0 | the SMMU is in force |
| GFRE, GFIE | 1, 1 | global faults are reported and raise an interrupt |
| EXIDENABLE | 0 | 15-bit stream IDs, SMR layout without EXIDS |
| GCFGFRE, GCFGFIE | 0, 0 | |
| USFCFG | **1** | **unmatched streams fault** |
| VMIDPNE, PTM, FB, BSU | 0 | |
| MemAttr | 0x8 | ignored, because MTCFG = 0 |
| SMCFCFG | **1** | **stream-match conflicts fault** |
| VMID16EN | 0 | |

- Linux would have set GCFGFRE, GCFGFIE, VMIDPNE and PTM (`arm-smmu.c` `arm_smmu_device_reset`). This is the firmware's view, not one a Linux driver left.

**IDR0 = 0x4c017e47:**

| Field | Value | Meaning |
|---|---|---|
| S1TS | 1 | |
| S2TS | **0** | |
| NTS | **0** | |
| SMS | 1 | stream matching |
| ATOSNS | 1 | ATOS not supported |
| PTFS | 0 | |
| NUMIRPT | 1 | |
| CTTW | 1 | |
| NUMSIDB | 15 | 15-bit stream IDs |
| EXIDS | 0 | |
| NUMSMRG | **71** | 0x47 |

- Bits 31, 15 and 13 (values 0, 0, 1) are not decoded: `arm-smmu.h` does not name them.
- **INFERRED:** S2TS=0 and NTS=0 on an MMU-500 mean the hypervisor presents a stage-1-only view and keeps stage 2 for itself. Stage 2 is still applied by the hypervisor (nested), so a device reaches only memory the HLOS VM owns.

**IDR1 = 0x6000003d:**

| Field | Value | Meaning |
|---|---|---|
| PAGESIZE | 0 | 4 KB pages |
| NUMPAGENDXB | 6 | 128 pages; context banks start at `0x15000000 + 0x80000` |
| NUMS2CB | 0 | |
| NUMCB | **61** | |

- Context bank n is at `0x15080000 + n*0x1000`.
- GR1 (CBAR) is at `0x15001000 + 4n`.
- UEFI maps `0x15000000` for 0xD0000 bytes (`uefiplat.cfg:78`), which covers banks 0–79.
- `gpi.c:440-466` decodes these values the same way.

**The SMR as `gpi.c` decodes it:**
- VALID is bit 31, ID [14:0], MASK [30:16]. That is right for EXIDENABLE=0 with NUMSIDB=15.
- The S2CR TYPE is in [17:16]: 0 TRANS, 1 BYPASS, 2 FAULT. CBNDX is in [7:0] (Linux `arm-smmu.h:105-115`).
- "Matched by no group" means no valid SMR has `(0x4d6 ^ ID) & ~MASK == 0`. With USFCFG=1, that means fault. The decode is correct.

### Minimal safe sequence (route A)
**Preconditions** (read only; all are part of experiment X1):
1. Dump `SMR(0..70)` and `S2CR(0..70)`, plus `sGFSR` (0x48) and `sGFSYNR0/1` (0x50/0x54).
2. Confirm again that no valid SMR matches 0x4d6. SMCFCFG=1 makes a duplicate a fault.
3. Pick a **donor bank**: a context bank already referenced by a valid TRANS S2CR (UFS, USB or SD, from the previous firmware) whose `CBAR` type is 1 (S1_TRANS_S2_BYPASS) and whose `CB_SCTLR.M` is 0. Such a bank is a bypass bank the hypervisor has already accepted, and the UFS/USB DMA under UEFI proves it reaches HLOS RAM.
4. Pick the **lowest free index i**: SMR.VALID=0, and `i < 70`. HAL IOMMU stops before `NUMSMRG-1`, and Linux's probe writes the last S2CR.

**Writes** (two registers; log a `gpi: step:` line before each):
1. `S2CR(i) = (0 << 16) | donor_cb`. That is TYPE TRANS, PRIVCFG 0, CBNDX = donor. Read it back.
2. `SMR(i) = (1u << 31) | (0 << 16) | 0x4d6`. Read it back.
3. Nothing else:
   - no sCR0 write;
   - no CBAR or SCTLR write;
   - no TLBI (the donor bank has M=0, so it holds no translations).

**Verify:**
- `smmu_verdict()` now says "matched by group i … context bank N sctlr … (M=0)" and returns PASSES.
- `sGFSR` stays 0 after the first GPI transfer.

**Rollback:**
1. `SMR(i) = 0`, written first.
2. Then restore `S2CR(i)` to the value read before the write.

**Alternatives:**
- If no donor bank exists, do what Linux does in `qcom_smmu_cfg_probe:506-509`: take a free bank (CBAR raw 0, or type S1_TRANS_S2_FAULT), write `CB_SCTLR = 0`, then `CBAR = 1 << 16`. Three more writes, so higher risk.
- A direct `S2CR TYPE=BYPASS` may be silently turned into FAULT on this firmware (Q1).

**Memory and `hyp_assign`:**
- **INFERRED:** `hyp_assign` is not needed.
  - It *moves* memory away from HLOS (VMID 3) to other VMs.
  - RAM that UEFI hands the loader and kernel is already HLOS-owned, which is why UFS and USB DMA into UEFI buffers works.
  - No Linux GPI or I2C driver calls it (Q2).
- Check that the physical address `gpi.c` prints (`gpi: rings and buffers at physical …`, `gpi.c:663-677`) lies outside every reserved region in `uefiplat.cfg`: HYP `0x80000000+6M`, `MLVM_APSS 0xA9200000+0x3A00000`, TZ apps `0x82200000+0x5A00000`, and the others marked `Reserv`.

## Q4. A UEFI I2C service through the loader (route C)

**What the a52q UEFI contains** (VERIFIED, `Platforms/Samsung/a52qPkg/Include/DXE.inc`, `APRIORI.inc`):
- `I2CDxe`, `GpiDxe`, `HALIOMMUDxe`, `TLMMDxe`, `ClockDxe`, `SPMIDxe`, `ButtonsDxe`.
- `XhciDxe` and `UsbKbDxe`.
- No touch driver of any kind. Mu has no touch driver for any Qualcomm platform: `touch` appears only in Exynos `KeypadDeviceLib` files. QcomXBL has `TsFwUpgradeDxe`, a touch firmware updater that the a52q build does not ship.

**The protocol** (VERIFIED):
- `I2CDxe.efi` contains the GUID `b27ae8b1-3e10-4d07-ab5c-eb9a6dc6fa8f` in its `.data`. That is `gQcomI2CProtocolGuid` (QcomXBL `QcomPkg.dec`; edk2-msm `EFII2C.h`).
- Its depex is DALSYS (`ae37b942…`), Clock (`241afae6…`), TLMM (`ad9aec18…`) and Timer.
- The interface is `EFI_QCOM_I2C_PROTOCOL { Revision; open(instance, &h); read(h, cfg, off, off_len, buf, len, &n, timeout_ms); write(...); transfer(...); close(h); }` (QcomXBL `Include/Protocol/EFII2C.h`).

**Which buses it serves** (VERIFIED):
- The instance config comes from the DAL property `/dev/i2cN` → `config` (QcomXBL `I2CLib/i2c_config.c:17-45`).
- The a52q `DALSYSDxe.efi` defines only `/dev/i2c5`, `/dev/i2c10`, `/dev/i2c11` and `/dev/i2c12` (strings at file offsets 0x9aff–0x9b1f).
- Their `plat_device_config` structs (file offsets 0x28048–0x28187, 80 bytes each) decode to:

| Instance | SE address | SE | core_index |
|---|---|---|---|
| i2c5 | `0x890000` | QUP0 SE4 | 5 |
| i2c10 | `0xa8c000` | QUP1 SE3 | 10 |
| i2c11 | `0xa90000` | QUP1 SE4 | 11 |
| i2c12 | `0xa94000` | QUP1 SE5 | 12 |

- **No instance is `0xa84000` (SE7).** `open()` for it would fail at `plat_get_device_config` (`i2c_api.c:245`).

**How it drives a bus:**
- **VERIFIED:** `I2CDxe.efi` embeds a GENI "SEFW" image (offset 0x8110): protocol 3 (I2C), firmware version 0x103, core version 0x20050000.
- **VERIFIED:** In QcomXBL the `open` path calls `i2c_fw_load` (`i2c_iface.c:682`) → `fw_init`:
  - It writes `GENI_CFG_RAM` (`i2c_fw_load.c:209`).
  - It sets FIFO mode and `QUPV3_SEn_FIFO_IF_DISABLE = 0` (`:230`).
- **VERIFIED:** That register is in the SE's **`QUPV3_SEC`** block (QcomXBL `HALqupv3SeHwio.h:4431,4445`). The a52q DALSYS HWIO table places `QUPV3_SEC` at SE+0x2000, size 0x1000. For QUP0 SE0, for example, the subregions are `GENI4_CFG +0`, `GENI4_IMAGE_REGS +0x100`, `GENI4_DATA +0x600`, `QUPV3_SE_DMA +0xc00`, `GENI4_IMAGE +0x1000` and `QUPV3_SEC +0x2000` (`DALSYSDxe.efi` offsets 0x1c068–0x1c110).
- The kernel's read of SE+0x2004/+0x2008 hung (spec 012, boot 5). **INFERRED:** `QUPV3_SEC` is accessible only to the secure side for SE7. The UEFI driver runs at the same EL1 under the same hypervisor, so it would hang the same way. **INFERRED:** The four buses UEFI serves are exactly the ones whose `QUPV3_SEC` TZ leaves open, which is why only they have config entries.
- **INFERRED:** Patching an extra `/dev/i2cN` entry into DALSYSDxe for SE7 is possible (Mu already ships patched binaries). The patched driver would then hit the same `QUPV3_SEC` wall, and its pin set-up would write TLMM gpio6 and gpio7.

**Pre-OS use of the touch controller:**
- No a52q UEFI driver touches it (above).
- Samsung's download mode and bootloader menus are key-driven: ButtonsDxe, patched for power = ENTER (Mu README).
- **UNKNOWN:** whether ABL uses it. No evidence was found.

**Design, had it worked:**
- The loader on core 0 polls `open(…)`/`read(0x60…)` every 16 ms through a pre-built device handle.
- It posts events into a ring in a page shared with the kernel, beside `struct kernel_live` (`othercore.c:251-261`), as the battery cache already does (`othercore.c:263-290`).
- The kernel reads the ring and injects the events.
- Effort: about 3–5 days.
- Risk: UEFI services on core 0 only (already the model); a UEFI I2C timeout stalling the fastboot loop.

**Verdict:** LOW. The UEFI's GpiDxe and HALIOMMUDxe are also of no use here:
- HAL IOMMU attaches only by IORT name (`HALIOMMU.c:541-600`).
- The a52q binary's IORT lookups already fail ("…node not found in the IORT" strings), which is why Mu patched them.

## Q5. Other routes

**(a) Samsung secure touch.**
- **VERIFIED:** SamK `fts_ts.c:95-300`: `secure_touch_enable` only calls `pm_runtime_get_sync`/`put_sync` on the I2C adapter's parent and handles the IRQ through sysfs. There is no SMC and no `scm_call`. The handover to the TZ (trusted UI) happens inside TZ, not through a call from the HLOS driver.
- LiveDT has no `stm,secure_touch` property on `touchscreen@49`. It does have `qcom,i2c-touch-active` on SE7.
- **INFERRED:** Secure touch does not explain SE7's GSI-only mode. That comes from TZ's QUP firmware load. "Firmware loading for Serial Engines (SE) in the QUP hardware has traditionally been managed by TrustZone (TZ). This setup handled Serial Engines(SE) assignments and access control permissions" ([cover letter, LWN 1026657](https://lwn.net/Articles/1026657/)).
- **VERIFIED:** Linux `qcom-geni-se.c:240-241,1535-1541`: `SE_DMA_IF_EN 0x2004` and `SE_FIFO_IF_DISABLE 0x2008` are written only by the firmware loader.
- The kernel log's `fw 0x303` matches protocol 3 (I2C), version 3, the same as UEFI's SEFW version 0x103 → 0x03 (INFERRED).
- Feasibility LOW.

**(b) Taking SE ownership through TZ or the hypervisor.**
- No documented SCM call reassigns a QUP SE or switches it to FIFO. `qcom,gsi-multi-ee` and `qcom,skip-fw-load` are not in mainline (grep).
- The new mainline path (`geni_load_se_firmware`, `qcom-geni-se.c:1563`) needs `QUPV3_SEC` to be writable from HLOS, which it is not here (boot 5 hang).
- **INFERRED:** `SE_FIFO_IF_DISABLE=1` *is* TZ's "GSI-only" setting for this SE, and the `QUPV3_SEC` lock is what enforces it.
- Feasibility LOW.

**(c) Inputs that need no secure resource.**
- **E1, host-injected input:**
  - **VERIFIED:** The loader keeps serving fastboot while a kernel runs (`commands.c` "busy" branch: `oem stop`, `oem screenshot`, `oem log`; `othercore_start.c:186` `usb_poll_command()`).
  - The proposal: a new `oem tap X Y [down|up]` writes into a small event ring in the shared `kernel_live` area, next to `stop`, which is "ours to write". The kernel polls the ring and injects the events through the existing input path (`/dev/hakios-touch`, `rwtouch`).
  - About 1 day. Zero hardware risk.
- **E2, buttons over SPMI:** spec 011, in progress.
- **E3, USB HID keyboard through UEFI:**
  - `UsbKbDxe` and `XhciDxe` are present.
  - The port would have to run in host mode, which removes the fastboot channel that logging depends on.
  - MEDIUM to LOW.

## Recommended experiments (safest first)

Before every write or risky read, log a `step:` line. After a stop, run `fastboot oem stop` and `fastboot oem log`; after a reset, run `fastboot oem read logdump 0 20000` and `get_staged`.

**Telling a hang from a reset:**
- **Hang:** the loader on core 0 still answers `oem stop` and `oem log`; the heartbeat in `kernel_live` stops.
- **Reset:** the phone reboots. The last line in logdump is the step that caused it.

**X0. Offline: fix the TLMM addressing** (no phone; code change only, after review).
- `tlmm.h`: add the tile offset per pin from `pinctrl-atoll.c`. For pins 0–15 the minimum is a table: gpio6, 7, 9 → NORTH 0x500000; gpio57 → WEST 0x100000. `TLMM_SIZE` must cover `0x3400000..0x3D89000`, or map per tile.
- `stm_fts.c:271`: map `0x3900000` and read `+0x6000`, `+0x6004`, `+0x7000`, `+0x7004`.
- The orchestrator should also correct spec 012's point 3 and check `haptic_coindc.c`.

**X1. Read-only full SMMU dump** (`touch_gpi=1`, new sub-flag `touch_smmu_dump=1`).
- Code (about 20 lines in `gpi.c` next to `smmu_verdict`):
  - For i in 0..70: if `SMR(i)` bit 31 is set, print `smr`, `s2cr`, the type and the bank.
  - Count the free indices.
  - Print `sGFSR` (`+0x48`), `sGFSYNR0` (`+0x50`) and `sGFSYNR1` (`+0x54`).
  - For each bank referenced by a valid TRANS S2CR: `CBAR = rd(smmu + 0x1000 + 4*cb)` and `SCTLR = rd(smmu + 0x80000 + cb*0x1000)`.
  - No other bank pages.
- Proof line: `gpi: smmu: group N smr .. s2cr .. cb C cbar .. sctlr ..`, plus `gpi: smmu: F free groups, donor cb C`.
- Expected: entries for the UFS, USB and SD streams with TRANS → banks of CBAR type 1 and SCTLR.M=0.
- Failure: a hang on the S2CR or CBAR reads. Linux reads both, so this is unlikely.

**X2. Read-only pin and line state at the corrected addresses** (`touch_stm=-1 touch_stm_pins=1`, after X0).
- Read `0x3906000`/`0x3906004` and `0x3907000`/`0x3907004`, and the interrupt pin `0x3909000`/`0x3909004`.
- Proof line: `stm: pins: gpio6 cfg .. io .., gpio7 cfg .. io ..`.
  - `cfg[5:2]` = 1 means qup11 (I2C) is already muxed.
  - `io` bit 0 = 1 on both lines means they are pulled high, a first sign that the chip's I/O rail (L10A) is on.
- Failure: a reset here would mean the pins really are protected. That would be the first real evidence for the "secure touch pins" hypothesis.

**X3a.** If X2 shows `cfg` function 0 or lines low: route F, a bit-bang ID read.
- Use `i2c_gpio.h` at the corrected addresses: write `0x22`, read 5 bytes from 0x49.
- Proof line: `stm: chip .. id 48 36`.
- This proves the pins, the power and the chip with no SMMU involved.
- If no ACK, the next step is the RPMh votes for L10A/L7C (spec 012, Power).

**X3b.** If X2 shows `cfg` function 1 (qup11) and the lines high: route A, the SMMU write.
- Use the two-register sequence in Q3 with the donor bank (`touch_gpi=5`, a new level).
- Proof lines:
  - `gpi: smmu: wrote S2CR(i)=.. read ..; SMR(i)=.. read ..`
  - then `gpi: smmu: GPI matched by group i … untranslated`.
- Failure modes:
  - SMR reads 0: the write was ignored.
  - TYPE reads FAULT: the write was substituted.
  - A hang or reset after the step line.
- Roll back on any mismatch.

**X4.** After X3b passes: `touch_gpi=3 touch_stm=1` (identity read through GPI).
- Proof line: `stm: the touch bus runs through GPI DMA`, then the ID.
- Then check `sGFSR`=0 and the context bank FSR.

**E1** can be built in parallel with all of the above; it touches no hardware.

## What I could not determine
- A primary statement naming the SM7125 hypervisor (QHEE is inferred from the firmware generation and the device-tree markers).
- How this QHEE reacts to an SMR write for a stream that belongs to a secure VM, and to any sCR0 write. No source documents it.
- Whether this firmware substitutes BYPASS with FAULT in S2CR, as on SDM845, SM8150 and SM8250. X3b uses TRANS to a bypass bank and does not depend on it.
- Which SMR indices are free, and which banks the previous firmware left as S1-bypass (X1).
- Whether gpio6, 7 and 9 are xPU-protected at their real addresses (X2), and whether the FTS5 is powered under UEFI.
- Whether `QUPV3_SEC` of SE7 is secure-only by design, or for every SE. The four UEFI buses suggest it is per SE.
- Whether Samsung's ABL or XBL ever talks to the touch controller.
- The exact a52q I2CDxe code path: the source read is SDM670's. Only the SEFW image and the protocol GUID are verified in the a52q binary.

## Status log
- 2026-12-02: research written (read-only; no build, boot or phone access). Findings: the TLMM tile addressing in `tlmm.h` is wrong for gpio6/7 (NORTH, `0x3906000`), which most likely explains the two "protected pin" resets in spec 012. The UEFI I2C service has no SE7 entry. Route A (one S2CR + one SMR write, TRANS to a firmware bypass bank) is the hypervisor-accepted pattern. Experiments X0–X4 and E1 proposed; nothing run.
- 2026-12-02: X0 and X1 implemented and built (not booted): tile-aware TLMM (`a52q/soc.dtsi` `pins { tiles }`, `board.h`, `tools/boards.py`, `tlmm.h`), `touch_stm_pins=1` reads gpio6/7/9 at `0x3906000`/`0x3907000`/`0x3909000`, `touch_gpi=1` dumps the SMMU (read only) before the survey. Kernel `~/a52-build/obj/mach-tlmm.bcm2837`. X2/X1 boots pending; X3a/X3b not implemented (need a separate yes).
