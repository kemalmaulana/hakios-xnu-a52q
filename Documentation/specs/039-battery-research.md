# 039 — Battery and charger research for M5 (a52q)

Status: research only (2026-12-03). No code, no build, no boot, nothing sent to the phone. Input to spec 017 (M5).
Tags: **[repo]** verified from this repository; **[local]** from a local file under `~/a52-build` or
`~/Downloads/A52 ROM` (names, compatibles, addresses and GPIOs only); **[public]** from a public source (cited);
**[inferred]** a reasoned guess, not seen.

## 0. Corrections to the starting assumptions
1. **No battery code runs on the a52q today.** [repo] `arch/arm64/boot/dts/a52q/board.dts` has no `uefi-charger`
   in `loader { }`, and its `features` lack `battery-uefi`. As a result, `charger_start()` returns at
   `!PLAT->uefi_charger`, and `hakios_battery_init()` returns at `hakios_board_has(HAKIOS_HAS_BATTERY_UEFI)`. [local]
   None of the 43 logs in `~/a52-build/logs` has a `battery:` or `HakiosBattery:` line.
2. **The a52q UEFI has no Qualcomm charger DXE.** [local] The Mu-Silicium a52q package
   (`hakios-a52q/uefi/files/Include/DXE.inc`, `APRIORI.inc`, and the driver directories under
   `~/a52-build/mu36/Mu-Silicium-3.6/Binaries/a52q/QcomPkg/Drivers`) ships neither QcomChargerDxe(LA) nor a fuel-gauge
   DXE. Only the `QcomChargerCfg.cfg` raw file is packed. Even with `uefi-charger` set, `locate_protocol` would find
   neither `QCOM_CHARGER_EX_GUID` nor `QCOM_CHARGER_GUID` [inferred from the package lists]. The loader path was
   written for another phone (its comments speak of a QG SOC and of PMIC GLINK).
   What the package does have: `PmicDxeLa` (its driver names include `pm_schg_driver.c` and
   `pm_qgauge_driver.c`, with SCHG functions such as charging status, charger port type, battery present and
   enable charger), plus `UsbPwrCtrlDxe` (port type and Type-C status through SCHG), `AdcDxe` and `I2CDxe`. [local, names only]
3. **The PMIC is not PM7250B.** [repo, local] The board is PM6150 (SPMI slave 0) plus PM6150L (slave 4):
   `board.dts` buttons and RTC, and the stock tree's `qcom,pm6150@0`. Spec 017's "PM7250B" is wrong. Correct it when
   017 is next edited (with its status log).
4. **Android does not use the PM6150's charger or gauge.** [public] The SM-A525F kernel's
   `arch/arm64/configs/a52q_defconfig` and `a52q_eur_open_defconfig` (github.com/yiesko/android_kernel_samsung_a52q)
   have `# CONFIG_QPNP_SMB5 is not set` and `# CONFIG_QPNP_QG is not set`, and `CONFIG_MFD_SM5714=y`,
   `CONFIG_CHARGER_SM5714=y`, `CONFIG_FUELGAUGE_SM5714=y`, `CONFIG_CHARGER_PCA9468=y`, `CONFIG_DIRECT_CHARGING=y`,
   `CONFIG_BATTERY_SAMSUNG=y`. The stock tree still has the PM6150 `qcom,qpnp-smb5` and `qcom,qpnp-qg` nodes, but
   no driver binds them.
5. **No audio-DSP battery manager.** [local] The live tree has no `pmic-glink`, `battery-charger` or `battmgr` node,
   so `adsp.c`'s battery-manager source (`hakios_battery_report()`) does not apply to this SoC.

## 1. What exists today

### 1a. The loader's charger cache (as designed; inactive on the a52q) [repo]
- `struct loader_battery` (`arch/arm64/boot/src/othercore.c:280`, mirrored in `drivers/board/battery.c:42`):
  `magic` "RDWBATT!", `version` 1, `size`, `sequence` (a seqlock: odd while it is being written, `dmb ish` on both
  sides, D-cache cleaned after), `flags`, `soc_percent`, `voltage_mv`, `current_ma`, `temperature_c`,
  `charger_action`, `polls`, `failures`. It is 0x2000-aligned.
- Flags: `VALID` b0, `PRESENT` b1, `CHARGER_PRESENT` b2, `VOLTAGE_VALID` b3, `CHARGING` b4 (plugged and SOC < 100),
  `SOC_ESTIMATED` b5 (from voltage, `soc_from_voltage()`).
- Update rate: `charger_start()` takes one reading at start (`run.c:191`, when `battery=1`). After that,
  `othercore_start.c:163` calls `charger_poll()` every 5 s while the kernel runs on the other core, except while the
  kernel's own UFS list is in. The physical address goes to the kernel as `battery_shared_pa=0x…` (`run.c:341`).
- Data source: `ChargerEx` (battery presence, charger presence, voltage) and `QcomCharger->get_charging_action`
  (words 2-5: SOC, current, voltage, temperature). Both are read-only; there is no TakeAction call.
- Recorded values: none for the a52q (see 0.1). The comments record a "1% on a half-full battery" seen on another
  phone.

### 1b. The kernel side [repo]
- `drivers/board/battery.c` maps the page, takes a seqlocked snapshot every 5 s, and checks it (plausible
  temperature, quiet after 60 s). It exports `kern.hakios.battery_*` sysctls (soc, voltage_mv, current_ma,
  temperature_c, present, charger_present, charging, shown, minutes, …). It logs a `battery: SOC=…` line once a
  minute and a `tl: b …` line per sample. `battery_shown=N` forces the percentage (a test). It feeds the
  power-source class below.
- `drivers/iokit/BoardBattery.cpp`: **`HakiosBattery : IOPMPowerSource`** already exists, attached to the platform
  expert, named `HakiosBattery`, registered on the first report. Through `setPSProperty` and the IOPMPowerSource
  setters it publishes `BatteryInstalled`, `ExternalConnected`, `ExternalChargeCapable`, `IsCharging`,
  `FullyCharged`, `AppleRawExternalConnected`, `CurrentCapacity` (percent), `MaxCapacity` 100, `Voltage`,
  `Amperage`, `InstantAmperage`, `Temperature` (hundredths of a degree C), `AppleRawCurrentCapacity`,
  `AppleRawMaxCapacity`, `NominalChargeCapacity`, `DesignCapacity`, `CycleCount`, `TimeRemaining`,
  `AvgTimeToEmpty`, `AvgTimeToFull`, and `AdapterDetails` (Watts, Current, Voltage, FamilyCode, IsWireless; FamilyCode 0
  when disconnected). It then calls `updateStatus()`, which sends `kIOPMMessageBatteryStatusHasChanged`. Its first
  report logs: `HakiosBattery: the battery's power source is up: N%, charging`.
- Two sources feed `HakiosBatteryReport()` under one mutex: the loader cache and the audio DSP's battery manager.
  **Neither is available on the a52q** (0.2, 0.5).
- **What iOS shows now:** no `HakiosBattery` line in any log, so no IOPMPowerSource is registered [local]. What the
  status bar draws without one is not recorded anywhere in the repo [unknown]. Check it on the next screenshot.
  Spec 024's preferences set `SBShowBatteryPercentage true` [repo].

### 1c. Can charging state be seen now with no code?
No. Nothing on the a52q reads the charger or gauge, and the loader log has no battery line. Two cautions for later
tests:
- Development always runs with the USB cable in (fastboot and log readback), so "external connected" is the normal
  case. A cable-out period has to be logged and read back after reconnecting (`fastboot oem read logdump`).
- Whether the phone charges at all under HakiOS is unknown. Samsung's bootloader may leave the SM5714 configured, or
  a charger watchdog may stop it. The only zero-code check is an inline USB-C power meter on the cable, compared with
  the meter at the Samsung download-mode screen.

## 2. The real hardware

| Item | Fact | Tag |
| --- | --- | --- |
| PMICs | PM6150 (SPMI slave 0) and PM6150L (slave 4), arbiter at `0xc440000` | repo (soc.dtsi), local |
| PM6150 charger block | `qcom,qpnp-smb5` subnodes chgr@1000, dcdc@1100, batif@1200, usb@1300, dc@1400, typec@1500, misc@1600; pdphy@1700 | local |
| PM6150 gauge block | `qcom,qpnp-qg` with qgauge@4800 and qg-sdam@b600, both "okay" in the tree | local |
| Used by Android? | No: SMB5 and QG are not built (0.4) | public |
| Switching charger, fuel gauge, PD, MUIC, flash | **SM5714** MFD (`siliconmitus,sm5714mfd`), node `sm5714@49` | local |
| Its bus | `qupv3_se4_i2c: i2c@890000` (`qcom,i2c-geni`, QUPv3 wrapper 0 `qcom,qupv3_0_geni_se@8c0000`, serial engine 4); clocks se-clk, m-ahb, s-ahb; `dmas` to `gpi_dma0` (`qcom,gpi-dma@800000`) | local |
| Pins | SDA/SCL gpio115/116, function `qup04` (TLMM WEST tile, `tiles` 115-118 → `0x100000`); SM5714 IRQ gpio33 (NORTH tile) | local, repo |
| I2C addresses | charger 0x49 (`SM5714_I2C_SADR_CHG` = 0x92>>1), fuel gauge **0x71** (0xE2>>1), MUIC 0x25 (0x4A>>1); FG and MUIC are dummy clients made by the MFD driver | public: `include/linux/mfd/sm/sm5714/sm5714-private.h`, a52q tree |
| Direct (PPS) charger | `nxp,pca9468` at 0x57 on the same bus | local |
| Samsung stack | `samsung,sec-battery` with `battery,charger_name = "sec-direct-charger"`, `fuelgauge_name = "sm5714-fuelgauge"`; `sec-direct-charger` main `sm5714-charger`, direct `pca9468-charger` | local |

**SM5714 gauge reads** [public: `drivers/battery/fuelgauge/sm5714_fuelgauge.c` of the a52q and sm7150 trees].
- Direct registers (one word each): `DEVICE_ID` 0x00, `CTRL` 0x01, `STATUS` 0x03, `SYSTEM_STATUS` 0x10.
- SOC, OCV, VBAT, current and temperature live in the gauge's SRAM: **write** the SRAM index to `SRAM_RADDR` (0x8C),
  then read `SRAM_RDATA` (0x8D). The SRAM indexes (SOC 0x00, VBAT 0x03, CURRENT 0x05, TEMPERATURE 0x07, averages
  0x08/0x09) and the scaling are in `sm5714_get_soc()` / `sm5714_get_vbat()` / `sm5714_get_curr()`. SOC is in units
  of 1/256 %; VBAT is about 2700 mV + raw·10/109.
- The percentage Samsung displays is the raw SOC rescaled by `sec_battery` (capacity max/min), so the raw value can
  differ from Android's display by a few percent.

**SM5714 charger** [public: same header]: `STATUS1`-`STATUS5` at 0x0D-0x11 (VBUS, charging and done bits, decoded in
`sm5714_charger.c`), `CNTL1`/`CNTL2` at 0x13/0x14 (writes; out of scope).

**PM6150 SMB5/QG** [public: `smb5-reg.h`, `qg-reg.h` of LineageOS `android_kernel_xiaomi_sm6150`].
- `BATTERY_CHARGER_STATUS_1` at 0x1006 (bits 2:0: inhibit, trickle, pre, fullon, taper, terminate, pause, disable).
- USBIN `INT_RT_STS` at 0x1310 (bit 4: plugin). BATIF `INT_RT_STS` at 0x1210 (bit 5: terminal missing).
  `APSD_RESULT_STATUS` at 0x1308.
- QG `PERPH_TYPE` 0x4804 (0x0D), `STATUS1` 0x4808 (bit 0: battery present), `LAST_ADC_V` 0x48C0, `LAST_ADC_I`
  0x48C2.
- The QG has no SOC register: Linux computes SOC in software and keeps it in SDAM (`qg-sdam.c`). With no QG driver
  in Android, that SDAM SOC is probably stale or empty [inferred].
- Whether VBUS even reaches the PM6150's USBIN on this board is unknown. Read-only SPMI probes settle it.

**What UEFI does** [local, names only; inferred behaviour]: there is no charger app or charger DXE. `PmicDxeLa`
offers SCHG/QG protocol functions on the PM6150 blocks, which Android leaves unused. Nothing in the package names
the SM5714. Mu-Silicium therefore probably neither charges nor gauges through the Samsung chip. Charging under
HakiOS, if it happens, is the SM5714's own hardware default or state left by Samsung's bootloader [inferred].

**Compared with Bergamota** [public: `docs/BERGAMOTA_CHARGE.md`, patches `0092-beryllium-battery-fg`,
`0095-…-sid2`, `0201-…-bergamotacharger`]:
- Bergamota's `BergamotaBattery : IOPMPowerSource` reads the PMI8998 over SPMI (SID 2), read-only: MSOC 0x4009,
  VBAT 0x41a0, IBAT 0x41a2, USBIN plug 0x1310 bit 4, charger state 0x1006. Its documented allow-list has no SCHG or
  FG writes.
- On the a52q the equivalent of its FG reads is the SM5714 over I2C, not SPMI. Only its SCHG status reads have
  counterparts here (the same SMB5 layout, 0x1006/0x1310), and those may say nothing on this board (above).
- Bergamota's later charger patches (0200-1144: Type-C Rp, JEITA, AICL rerun) are charge control and have no a52q
  equivalent yet.

## 3. Options

All options feed the existing `HakiosBattery` through `HakiosBatteryReport()`. That means a third source in
`battery.c` (or a sibling file) with its own feature flag (for example `battery-sm5714`), not the
`HAKIOS_HAS_BATTERY_UEFI` / `battery_shared_pa` gate, and no second publisher. The IOKit side needs no new keys: every
key in the brief is already set (1b). Nothing on the IOKit side has been seen working on the a52q yet.

| | What | Effort | Hardware writes | Reset risk | Value |
| --- | --- | --- | --- | --- | --- |
| **A** | Loader-cache path as is | 0 code, but **impossible** on the current UEFI (no charger DXE). Adding Qualcomm's charger DXE to the pack: 2-5 days, and it would drive the PM6150 SCHG, which Android does not use | none by the loader; an added charger DXE would write charger settings | low for reads; the DXE's writes are unknown | low: wrong chip |
| **B** | Native SPMI reads of PM6150 SCHG and QG | 0.5 day probe, 1 day source | **none** (reads through the existing arbiter channel map, which already reads the RTC at slave 0) | lowest: an unmapped PPID fails the channel lookup without touching the bus [repo spmi.h] | charger present only if VBUS reaches USBIN; SOC probably useless |
| **C** | Native I2C to the SM5714 (FG 0x71, charger 0x49) on QUP0 SE4 | 2-4 days if SE4 runs in FIFO mode with `geni_i2c.h`; more if it needs GSI DMA (spec 012: GSI faulted in the SMMU) | GENI command/config writes to SE4 (SoC side); an I2C **write of the SRAM index** (0x8C) for every SOC/VBAT/current read (device side) | SoC side: an SE4 access with its clock gated, or a guarded register (spec 012's `SE_FIFO_IF_DISABLE`), can reset the phone, so check the SE4 clock CBCR first as spec 036 did. Device side: a pointer write only; wrong addresses must never reach 0x13 (table unlock), 0x91 (reset), or 0x8E/0x8F (SRAM write) | **the real numbers**: the same values Android used |
| **D** | Charge control (SM5714 CNTL, PCA9468, PD) | weeks | yes, charger and PD registers | cell safety, not only resets | not needed for the status bar; out of M5 scope unless the phone does not charge |

Ranking: **C** for the data, preceded by **B** and C's read-only steps as cheap probes. A as written is dead on this
UEFI. D only if the meter shows no charging.

Unknowns that decide the plan:
- (U1) SE4's mode: FIFO or GSI. Linux picks it from `SE_FIFO_IF_DISABLE`; the `dmas` property alone does not force
  GSI.
- (U2) Whether UEFI leaves SE4 clocked.
- (U3) Whether PM6150 USBIN sees VBUS.
- (U4) Whether the phone charges under HakiOS.
- (U5) The reference for "correct percentage": Android is erased, so there is nothing to compare against. A
  substitute acceptance: the SM5714 SOC agrees with VBAT at rest, it rises with the cable in and falls with the cable
  out, and it matches the download-mode or bootloader charging screen if one shows a number.

## 4. Staged plan

Each stage is a boot-argument-gated step. Every access is logged before it happens (as `stm:` and `usbprobe` do), so
the last logdump line names the step if the phone resets.

| Stage | What | Writes? | Needs the user's yes |
| --- | --- | --- | --- |
| 0 | Look at the status bar on the next screenshot (no power source). Put a USB-C meter on the cable during a normal run | none | no (no code; the run is one the user already does) |
| 1 | `batprobe=1`: SPMI reads of PM6150 PPIDs 0x10 (CHGR), 0x12 (BATIF), 0x13 (USBIN), 0x48 (QG), 0xB6 (SDAM): only if the channel map has them. Log `PERPH_TYPE/SUBTYPE`, 0x1006, 0x1210, 0x1310, 0x1308, 0x4808, 0x48C0/C2, once with the cable in. Then reboot with the cable out for 60 s, logged and read back after reconnecting | none | build and boot (standing rule) |
| 2 | `batprobe=2`: read-only look at QUP0 SE4. First the GCC CBCRs of the QUP0 wrapper and SE4 (from mainline `gcc-sc7180.c`, to be verified against the stock tree's clock IDs); only if they read "on", then SE4's `GENI_FW_REVISION`, `SE_FIFO_IF_DISABLE`, `GENI_DMA_MODE_EN`, and the gpio115/116 pin config at the WEST tile | none | build and boot |
| 3 | If SE4 is FIFO-capable: I2C register **reads** with no pointer writes beyond the I2C register-address byte: FG 0x71 `DEVICE_ID`, `STATUS`, `SYSTEM_STATUS`; charger 0x49 `STATUS1`-`STATUS5` | SoC-side GENI command writes (the I2C register address goes out on the bus as a write phase) | **yes**: first transactions on a bus the kernel has never driven |
| 4 | SM5714 SRAM reads: SOC, VBAT, CURRENT, TEMPERATURE (write 0x8C, read 0x8D), every 5-10 s; feed `HakiosBatteryReport()`; acceptance line `HakiosBattery: the battery's power source is up: N%, …`, then `battery: SOC=…` lines | **fuel-gauge register write** (the SRAM index) | **yes, separately** (standing rule: any write to the fuel gauge) |
| 5 | Charging state: SM5714 `STATUS*` VBUS/charging/done bits (or stage 1's USBIN bit if it works) → `ExternalConnected`/`IsCharging`/`FullyCharged`; acceptance: the lightning bolt appears and disappears with the cable, seen in a screenshot and in the log | none beyond stage 4 | as stage 4 |
| 6 | Only if U4 says it does not charge: a charge-control spec (D) | charger writes | **yes**, with its own spec |

**Recommended first experiment:** stage 0 (free), then stage 1 (pure SPMI reads through a path proven on this
phone), together with stage 2 in the same boot. Together they answer U1-U3 with no hardware writes, and they say
whether option C can use the existing FIFO driver.

Acceptance for M5 (replacing 017's "matches the phone's own reading", see U5): the status bar shows a percentage
within a few percent of the SM5714 raw SOC; the log has the `HakiosBattery … up` line; plugging in and out toggles
charging in the log within 10 s and on screen.

## Status log
- 2026-12-03: research written. No code, build or boot. Main findings: no battery path is active on the a52q; the
  a52q UEFI lacks a charger DXE; the PMIC is PM6150, not PM7250B; the real gauge and charger are the SM5714 on QUP0
  SE4 (FG 0x71, charger 0x49); `HakiosBattery` already publishes every key iOS needs.
