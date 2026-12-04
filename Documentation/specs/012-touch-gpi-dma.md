# 012 — Touch: STM FTS5 over I2C through GPI DMA

Status: pre-checks passed, driver written and built (2026-12-02); first boot pending. Milestone M2b in the a52q roadmap (parity weight 7). Decision D2: GPI DMA driver, not bit-banged I2C.

## Objective
Taps reach the screen. The STM FTS5 touch controller sits at I2C bus 23 (QUP SE7, `0xa84000`), address `0x49`. It is read through the serial engine with GPI DMA, and its events go to the input path (`/dev/hakios-touch`).

## Bergamota reference and the iOS 26 difference
Bergamota patch 0085 bit-bangs I2C on plain GPIOs (about 100 kHz), because its QUP SE14 runs GSI-only and it had no GPI driver. HakiOS takes the other route, a real GPI driver, as decided (D2). Bergamota's NT36672A is a different chip; the A52 uses an STM FTS5 (`fts5cu56a`). Bergamota's lesson that carries over: its first I2C attempt timed out because the touch chip was unpowered (an LDO needed an RPMh vote) (NOTES.md, kernel 0060).

## Current state (file and line references)
- `drivers/board/gpi.c` (new) and `drivers/board/gpi.h`: the GPI DMA path. It has a read-only survey, then GPII set-up and polled I2C transfers.
- `drivers/board/geni_i2c.h`: FIFO-mode I2C, plus `geni_i2c_xfer()`, which goes through GPI when `geni_i2c_gpi_mode` is set. `geni_i2c_init()` still refuses an engine whose `GENI_IF_DISABLE_RO` bit 0 is set, without writing anything.
- `drivers/board/stm_fts.c`: rewritten for the FTS5 protocol (see Design 3), with the GPI bus description and the boot arguments.
- `kernel/patches/0001-build.patch`: `bsd/dev/board/gpi.c standard`.
- An earlier software bit-bang over the TLMM pins reset the phone. That is the reason for D2. The reserved-range check below does **not** explain that reset (pins 6 and 7 are not reserved), so the GPI path does no TLMM access at all. The one exception is the opt-in, read-only `touch_stm_pins=1`.

## Pre-check results (2026-12-01; blocking checks passed)
Sources: the stock `boot.img` base tree (`qcom,atoll-ab-idp`), decompiled with dtc. The Samsung `dtbo.img`, entry 5 (the board's `dtbo_idx`), decompiled with dtc. The mainline A52/A72 series "arm64: dts: qcom: sm7125-samsung: add initial device tree" (v2, July 2026, `sm7125-samsung-common.dtsi`). Linux mainline `drivers/dma/qcom/gpi.c`, `drivers/i2c/busses/i2c-qcom-geni.c`, `drivers/soc/qcom/qcom-geni-se.c`, `drivers/clk/qcom/gcc-sc7180.c`. The downstream msm `drivers/dma/qcom/gpi.c` and `msm_gpi_mmio.h`, from a Samsung SM7150 kernel mirror. No firmware or identity value enters the repository; only addresses, channel and interrupt numbers do.

1. **Bus pins vs `gpio-reserved-ranges`: pass.**
   - The I2C pins are gpio6 (SDA) and gpio7 (SCL), function `qup11`. Evidence: dtbo fragment@82, node `qupv3_se7_i2c_active_tsp`; base node `qupv3_se7_i2c_active`.
   - The interrupt pin is gpio9, configured as an input with no pull. Evidence: dtbo `tsp_int`, and `stm,irq_gpio = <&tlmm 9 0x2008>`, which is level-low, one-shot.
   - The STM node has no reset GPIO.
   - Neither the base `tlmm` node (`pinctrl@3400000`) nor any dtbo entry has `gpio-reserved-ranges`.
   - Mainline `sm7125-samsung-common.dtsi` reserves only `<59 4>` ("Fingerprint sensor SPI").
2. **GPI/GSI block and channel ownership: pass (the hardware state is read again at run time).**
   - The bus node `i2c@a84000` has `dmas = <&gpi_dma1 0 1 3 64 0>, <&gpi_dma1 1 1 3 64 0>`.
   - The downstream xlate reads these cells as channel (tx 0, rx 1), serial-engine index 1, protocol 3 (`QCOM_GPI_I2C`), 64 TREs, priority 0.
   - `gpi_dma1` is `qcom,gpi-dma@a00000`, with `reg <0xa00000 0x60000>` and `qcom,gpii-mask = <0x3f>`. GPIIs 0 to 5 are the application processor's (the HLOS EE); the others belong to other execution environments.
   - `qcom,max-num-gpii = <10>`, `qcom,gpi-ee-offset = <0x10000>` (both Linux drivers subtract it), `qcom,ev-factor = <2>`.
   - Interrupts: one per GPII, SPI 0x285 to 0x28e.
   - The QUP wrapper is `qupv3_1` at `0xac0000`.
   - The serial engine is not TrustZone's. EL1 read SE7's registers without a fault: `fw 0x303, if-disable 0x1, hw-param-0 0x20102864` (log `staged-id2.txt`).
   - At run time the driver uses a GPII only if it is in the mask and its two channels and event ring all read state 0 (not allocated).
3. **Clocks** (GCC at `0x100000`; Linux `gcc-sc7180.c`, which sm7125 uses):
   - The branch registers are wrap1 core 2x `0x18004`, core `0x18008`, master AHB `0x1800c`, slave AHB `0x18010`, and engine s1 `0x18144` (RCG `0x18148`).
   - The vote register is `0x52008`, bits 18, 19, 20, 21 and 23.
   - The base tree's SE7 `clocks = <&gcc 0x4e>, <&gcc 0x5a>, <&gcc 0x5b>`.
   - The driver reads all of these before it reads the GPI block, because an unclocked block stalls the bus. It votes only at `touch_gpi=3`, and only by OR.
4. **SMMU:**
   - `gpi_dma1` has `iommus = <&apps_smmu 0x4d6 0>`, `qcom,smmu-cfg = <1>` and `qcom,iova-range = <0x100000 0x100000>`. Under Linux the GPI block is therefore translated.
   - `qupv3_1`'s `geni-se-cb` has stream `0x4c3`. `apps_smmu` is at `0x15000000`.
   - Under UEFI the state is unknown. The driver reads it (SCR0, SMRs, S2CR, the context bank's SCTLR) and writes TREs only if the stream reaches memory untranslated (`touch_gpi=4` overrides this). The SMMU is never written.
5. **Power:**
   - dvdd = `pm6150_l10` (L10A, 1.8 V); avdd = `pm6150l_l7` (L7C, 3.0 V). Evidence: dtbo `touchscreen@49`, `dvdd-supply`/`avdd-supply`.
   - L7C has `regulator-boot-on` (fragment@81). L10A is shared with other parts.
   - This change sends no RPMh votes. A chip that does not acknowledge its address is probably unpowered, and the next step would then be RPMh votes for L10A and L7C.
6. **Another node at 0x49 on this bus:** dtbo fragment@107 puts `sm5714-fled` (`reg = <0x49>`) under `qupv3_se7_i2c`. Its MFD, `sm5714@49`, is on SE4 (fragment@97), so the fled node most likely rides on that MFD and does not talk on SE7. Even so, nothing beyond the identity read is sent to the chip unless its device ID reads `48 36` (FTS5).

## Design
1. **GPI block** (`gpi.c`). This is a port of Linux `gpi.c` for one GPII and its two channels:
   - TX channel 0 is out, RX channel 1 is in; protocol GPI, serial-engine index 1, I2C. There is one event ring.
   - Commands run in Linux's order: ALLOCATE, context, START.
   - The interrupt registers are set as `gpi_config_interrupts(DEFAULT)` sets them (IRQ mode, MSI 0). The GIC line is never enabled: completion is polled.
   - Every wait is bounded: commands 250 ms, transfers 200 ms, 50 µs polls.
   - The event ring loop takes at most one ring's worth per look, and never follows a read pointer that lies outside the ring.
   - After a failure, the channels are stopped, reset, reprogrammed and restarted (`gpi_terminate_all`). If that fails, the bus is given up until the next boot.
   - Rings and buffers live in one 16 KB contiguous allocation, seen through a second, uncached (write-combining) mapping, as `lx.c` does.
2. **I2C TREs** (`geni_i2c_gpi_xfer`):
   - A write is CONFIG0 (100 kHz from 19.2 MHz: divider 7, high 10, low 12, cycle 26; tx/rx packing), then GO (write; stretch when a read follows; chain), then DMA (IEOT).
   - A read is GO (read) on TX with LINK, plus DMA (IEOT) on RX; the RX doorbell is rung first.
   - The engine is switched to GSI mode first, as `geni_se_select_gpi_mode` does: irq clear, `SE_IRQ_EN 0`, `DMA_MODE_EN 1`, `GSI_EVENT_EN |= 0xf`.
3. **FTS5 protocol** (`stm_fts.c`, from Samsung's `fts5cu56a` `fts_ts.[ch]`). The earlier FTS4 commands are gone: on this chip, 0xa0 means "scan mode".
   - Identity: device ID `0x22` (5 bytes; `48 36` means FTS5) and firmware version `0x24`.
   - Start: system reset `FA 20 00 00 24 81` and wait for the "ready" status event; clear events `0x62`; touch types `30 61 00`; calibration `0x13`; clear events `0x62`; scan mode `A0 00 01`.
   - Events: read one with `0x60` (16 bytes); byte 7 [4:0] says how many are left, which are then read with `0x61`.
   - A coordinate event has ID in byte 0 [5:2] and action in [7:6] (1 press, 2 move, 3 release). x = b1<<4 | b3>>4, y = b2<<4 | b3&0xf, on a 4096 grid, scaled to 0..65535.
4. **Polled, not interrupt-driven:** polls every 16 ms, and every 50 ms after 2 s without an event. gpio9 is not read (spec rule: no TLMM access).

## Files touched
- `drivers/board/gpi.c` (new), `drivers/board/gpi.h` (new)
- `drivers/board/geni_i2c.h` (`geni_i2c_xfer`, GPI branch)
- `drivers/board/stm_fts.c` (FTS5 protocol, GPI bus data, boot arguments). Contrary to the first draft, `stm_fts.c` had to change above the I2C layer: it spoke FTS4.
- `kernel/patches/0001-build.patch` (gpi.c in `bsd/conf/files`)
- `arch/arm64/boot/dts/a52q/soc.dtsi`: comments only. The GPI numbers are in `stm_fts.c`'s bus table, because no `soc.dtsi` key for a GPI block exists yet.

## Acceptance (observed on the phone or in the log; no tests)
- **M2b-1:** the log shows `stm: the touch bus runs through GPI DMA`, then `stm: chip .. .. ('..') id 48 36 ..: an FTS5`.
- **M2b-2:** with `touch_stm=2`, a tap shows `stm: touch N down at X,Y (of 4095)` and `stm: touch N up at ...`.
- **M2b-3:** once SpringBoard runs (M1), a tap acts on the screen.

## Risks and rollback
- **A GSI channel owned by another EE** would stall or reset the phone. Mitigation: only GPIIs in `qcom,gpii-mask`, and only when all their states read 0.
- **An unclocked GPI block** stalls the bus. Mitigation: the GCC is read first.
- **DMA through an SMMU that faults or translates.** Mitigation: the read-only verdict, and no TREs unless the stream passes untranslated.
- **Reading the SMMU under the hypervisor** is a risk that is not ruled out. Linux reads the same registers at probe.
- Each group of writes is said in the log first (`gpi: step: ...`), so after a reset `fastboot oem read logdump` names the last step.
- **Rollback:** `touch_stm` absent (the default) runs nothing. `touch_gpi` absent means the GPI path is not even surveyed.

## Boot args and feature flags
- `touch_stm`: -1 looks only (with GPI: the survey, nothing written); 1 identity; 2 identity, then start and touches.
- `touch_gpi`: 1 survey (read only); 2 run; 3 run and vote the bus clocks; 4 also ignore the SMMU verdict.
- `touch_gpii=N`: use GPII N instead of the first free one.
- `touch_stm_pins=1`: read gpio6 and gpio7's configuration (read only).
- `touch_fifo`: 1 votes the bus clocks, picks the engine's 19.2 MHz clock level, and switches the engine back to FIFO mode as Linux's `geni_se_select_fifo_mode()` and `geni_configure_xfer_mode(FIFO)` do. 2 also clears `SE_FIFO_IF_DISABLE` (+0x2008), which `geni_load_se_fw()` writes. That register may be guarded by the secure side, and a guarded access would reset the phone. Each write is logged before it is done and read back afterwards. It takes precedence over `touch_gpi`. With `touch_stm=-1` nothing is written.

## Steps needing explicit permission
Build, boot, push.

## Data hygiene
Interrupt, channel and register numbers come from the user's own device tree and from Linux, not from committed firmware. No firmware, identity value or device-tree blob is in the repository.

## Status log
- 2026-11-30: spec drafted; pre-check pending.
- 2026-12-01: pre-checks done (results above): pins 6/7/9 not reserved, the GPI block's GPIIs 0-5 are the HLOS EE's, SE7's registers are readable. Found that the chip is Samsung's FTS5 (`fts5cu56a`), not the FTS4 protocol `stm_fts.c` spoke. Wrote `gpi.c`/`gpi.h`, the GPI branch of `geni_i2c.h`, and the FTS5 `stm_fts.c`; added gpi.c to `0001-build.patch`.  Open: whether the touch chip is powered under UEFI (no RPMh votes yet), the SMMU state of stream 0x4d6, and the clock state.
- 2026-12-02: review fixes: a hardware-gated clock counts as running only when its vote is taken; a `gpi: step:` line before the first GCC, SMMU and GPI-block reads; the FTS5 check needs only ID byte 0x48 (both bytes said). Kernel `~/a52-build/xnu-bscale/BUILD/obj/mach.development.bcm2837` built clean (20318416 bytes). Not booted yet. Open: chip power under UEFI (no RPMh votes), SMMU state of stream 0x4d6, clock state, the engine's source rate (100 kHz assumes 19.2 MHz), the coordinate grid and orientation, CPU cost of polling.
- 2026-12-02 (boots `staged-touch1..3`): clocks were voted (GCC+0x52008 |= 0xbc0000) and the engine read `fw 0x303 if-disable 0x1 dma-mode 0x1 gsi-events 0xf m-clk-cfg 0x11`. The SMMU (`scr0 0x280406`) has no stream match for 0x4d6 (GPI) or 0x4c3 (QUP), and unmatched streams fault. **GPI DMA is therefore blocked by the SMMU**; `touch_gpi=4` is rejected. GPIIs 0-5 read state 0. Next: the FIFO path (`touch_fifo`).
  - In Linux, `GENI_IF_DISABLE_RO` (0x64) reflects `SE_FIFO_IF_DISABLE` (0x2008), which only the firmware loader (`geni_load_se_fw`) sets. The mode switch alone (`touch_fifo=1`) will most likely leave it at 1. `touch_fifo=2` clears 0x2008 itself, at the risk of a guarded register.
  - The FIFO clock: the engine's RCG is in DFS mode (`dfsr 0x21`). Its level giving 19.2 MHz goes to `SE_GENI_CLK_SEL` (`geni_se_clk_freq_match`). `M_CLK_CFG` becomes 0x71 (divider 7) and `SCL_COUNTERS` becomes high 10, low 12, cycle 26 (`geni_i2c_clk_map_19p2mhz`; the old FIFO code had low 11).
  - Built clean (20318664 bytes). Not booted.
- 2026-12-02 (spec 027 follow-ups, code built, not booted): research in `027-hypervisor-smmu-research.md`. (1) TLMM addressing made tile-aware: `a52q/soc.dtsi` `pins { tiles }` (25 runs of pins: first, last, tile offset), `board.h` `pins.tile_ranges/tiles[]`, `tools/boards.py` (key, check, table), `tlmm.h` (`tlmm_pin_offset()`, `tlmm_pin_phys()`, `tlmm_span()`; boards without tiles compute what they did). (2) `touch_stm_pins=1` now reads gpio6, gpio7 and gpio9 at their tile addresses, each through its own 4 KB mapping (`0x3906000`, `0x3907000`, `0x3909000`). (3) `touch_gpi=1` now dumps the SMMU read-only first: every stream-match group (SMR/S2CR decoded), the free ones, CBAR of every bank, SCTLR/FSR of the banks valid groups use, sGFSR/sGFSYNR0..2 (no QUP clock needed). Kernel `~/a52-build/obj/mach-tlmm.bcm2837`. Next boots: X2 `touch_stm=-1 touch_stm_pins=1`, X1 `touch_stm=-1 touch_gpi=1`. Not done (need a separate yes): the SMMU write (027 X3b) and a bit-bang at the corrected pins (027 X3a).
- 2026-12-02 (route F, user said yes; built, not booted): `touch_bb=N` in `stm_fts.c`: I2C by hand on gpio6/gpio7 at their tile addresses (each pin's 16 KB block mapped once, never unmapped), open drain (released = function 0, output off, pull as found; low = output enable on with the level word 0; never driven high), gpio9 only read. 5 us half clock by a spin, clock stretch 1 ms at most, 20 ms per transaction, bus recovery (9 clocks + STOP) only if SDA reads low before the first transaction. Each transaction takes the pins and gives them back as found (cfg/io written back) on every path; those writes are said before they are done for the first 12 transactions, then one line every 500. Stages: 1 probe of 0x49 (ACK/NACK; on NACK 0x48 and 0x4a once each), 2 also the identity (0x22, 0x24), 3 also the event polling (16/50 ms; stops after 20 failed transactions in a row; touch_stm=2 starts the chip's scan first). touch_stm=-1 touch_bb=N only reads the pins. Kernel `~/a52-build/obj/mach-bb.bcm2837`. Next boots: `touch_stm=1 touch_bb=1`, then `touch_stm=1 touch_bb=2`, then `touch_stm=2 touch_bb=3`.
- 2026-12-02 (stage 3 seen: bus fine, no coordinates; built, not booted): Samsung's fts5cu56a driver read (fts_ts.[ch], fts_fwu.c, fts_sec.c of the sm7150 kernel) and STM's FTM5 event table: `43 01 xx` is the echo of command xx; `43 05 rr` a forced calibration with reason rr (01 sense on, 11 mutual pure raw, 30 invalid mutual); `49 01 01` a status event, information, wet mode ON. The chip recalibrating on invalid/raw mutual data and declaring water points at bad mutual sensing (most likely the analog supply avdd = L7C 3.0 V, or the scan's display sync), not at a missing command. Our start already matched fts_init's commands; Samsung's open adds `9b 01` (scan synchronised to the display) and `3c NN` (temperature), and waits for each echo. `touch_bb=4` (new) starts the chip that way, each command said and each event decoded, with `touch_bb_hsync=0|1|2`; reads back 0x23 panel info, 0x30 touch types, 0x31 operating mode, 0x32 charger mode; while polling it says the interrupt pin's changes (200 at most) and one line a second. Kernel `~/a52-build/obj/mach-bb2.bcm2837`. Next boot: `touch_stm=2 touch_bb=4`.
- 2026-12-02 (L7C vote, user said yes; built, not booted): `touch_avdd=N` in `stm_fts.c`, run before the touch start-up. L7C from the stock tree: `rpmh-regulator-ldoc7` (resource "ldoc7", pmic5-ldo), `pm6150l_l7` min = max = init 3000000 uV, init-mode 2 = LPM (PMIC5 LDO mode 4), supported LPM/HPM, `regulator-boot-on`; Samsung's fts_power_ctrl only enables it. The a52q SoC file got `rpmh { }` (cmd-db 0x80820000 + 0x20000 from the UEFI map "AOP CMD DB"; apps_rsc 0x18220000, tcs-offset 0xd00; tcs-config lists the two ACTIVE slot sets first); no a52q feature uses it, so nothing changes by default. 1 reads the command database's "ldoc7" entry, the sequencer's version and slot set 0 as left, and says what 2 writes; 2 sends one VRM request (voltage 3000 mV, mode 4 by default or `touch_avdd_mode=7`, enable 1), each write said first, then waits `touch_avdd_wait` ms (20). The RPMh path (board/rpmh.h, cmd_db.h) has never run on this phone. Kernel `~/a52-build/obj/mach-l7c.bcm2837`. Next boot: `touch_stm=2 touch_bb=4 touch_avdd=2`.
- 2026-12-02 (touch works with `touch_stm=2 touch_bb=4 touch_avdd=2`; polling policy changed, built, not booted): `touch_poll=1` (new default) reads gpio9 (INT, active low: low while an event waits, high once read) every 2 ms with one MMIO read and a 2 ms thread sleep; the bus is used only when INT is low, every 8 ms while a finger is down (last coordinate event press/move), and every 250 ms regardless (safety). INT low with no events 10 times in a row is taken as stuck low (said once) until it reads high; a poll that finds events while INT read high is said once. The per-second line adds bus transactions, INT-low, safety and finger-down poll counts. `touch_poll=0` restores the fixed 16/50 ms polling. The bit-bang half period is now `BB_HALF_US` = 3 us (was 5). Kernel `~/a52-build/obj/mach-poll.bcm2837`.

## Results of the phone boots (2026-12-02): every path to the touch controller is blocked by the platform's protections
Kernel `xnu-bscale` (the Opus build of 2026-12-02), `hakios-root19`, `system26-m6`; logs `~/a52-build/logs/staged-touch1..4.txt`, `snaps*/`.
1. `touch_stm=-1 touch_gpi=1`: read-only survey. Engine clock `GCC+0x18144` off, votes `GCC+0x52008 = 0x493c43c0` lack `0xbc0000`: the GPI block is not read (the driver refuses: an unclocked block stalls the bus).
2. `touch_stm=1 touch_gpi=3`: the clock votes work (`GCC+0x52008 |= 0xbc0000`, the engine clock then reads `on`, all votes taken); engine `0xa84000`: `fw 0x303 if-disable 0x1 dma-mode 0x1 gsi-events 0xf`; the GPI block's registers read fine and all six GPIIs are free (`GPII 0 is free`); **but the apps SMMU (`0x15000000`, `scr0 0x280406`) has no stream-match for the GPI stream 0x4d6: "unmatched streams fault"**, so a GPI DMA would fault; the driver correctly writes nothing. `touch_gpi=4` (go on regardless) was not tried (a faulting DMA may reset the phone).
3. `touch_stm=1 touch_fifo=1 touch_stm_pins=1`: **the phone reset within a second of the touch driver's first step, `stm: step: reading TLMM gpio6/gpio7`** (a read-only read of the pin configuration). **Corrected 2026-12-02 (spec 027): the read was of the wrong address.** It read `0x3406000`/`0x3407000` (`tlmm.h`: tlmm + 0x1000 n). The SM7125's TLMM is three tiles, and gpio6/7/9 are in the NORTH tile, `0x3400000 + 0x500000 + 0x1000 n` = `0x3906000`/`0x3907000`/`0x3909000` (Samsung `pinctrl-atoll.c`, mainline `pinctrl-sc7180.c`; the UEFI maps only `0x3500000`, `0x3900000`, `0x3D00000`). Nothing is at `0x3400000-0x34FFFFF`, so the reset most likely came from touching a non-existent address, not from protected pins; the earlier bit-bang (`i2c_gpio.h` through `tlmm.h`) used the same wrong addresses. Whether gpio6/7 are protected is unknown until they are read at the right address (spec 027, X2). `tlmm.h` is now tile-aware (soc.dtsi `pins { tiles }`).
4. `touch_stm=1 touch_fifo=1` (no pin read): runs to the end without a fault. The mode switch (`GSI_EVENT_EN` 0, `DMA_MODE_EN` 0, the IRQ registers; each read back correctly) works: the engine's ordinary registers are writable from EL1. `if-disable` stays 1 (as Linux predicts: it is `SE_FIFO_IF_DISABLE` at `+0x2008`, written only by the firmware loader), so the engine stays GSI-only.
5. `touch_stm=1 touch_fifo=2` (also reads/clears `+0x2004/+0x2008`): **the kernel hangs on the read** of the loader registers (no reset; the loader on core 0 still answers; `oem stop` returns). So the firmware-loader registers of the engine are protected too.

Conclusion (as written on 2026-12-02 before spec 027; its third point is withdrawn: see point 3): the three possible ways to the FTS5 are closed from EL1 without help from the secure side: FIFO mode (the enable register is not accessible), GPI DMA (the SMMU, owned by the hypervisor, faults the GPI stream), and direct pin access (the TLMM pin registers reset the phone). All three fit one explanation: the touch controller (Samsung's secure touch, TSP) is under TrustZone/hypervisor control on the A52.
Options: (a) the hypervisor's SMMU mapping call for stream 0x4d6 (not documented here); (b) run the loader/kernel at a higher level or replace the hypervisor (not possible without the firmware keys); (c) a different input for the port: the buttons (M2a, PMIC over SPMI), and the test gestures `rwtouch` injects from an rc job (`Documentation/darwin26-boot.md`, `RC_JOBS`); (d) USB input from the Mac once USB networking exists (M4).

## Results of the corrected read-only boots (2026-12-02, kernel `mach-tlmm3.bcm2837`; logs `~/a52-build/logs/x1`, `x2c`)
- **The pin resets were our wrong address, not protection** (spec 027): reading the NORTH-tile addresses works. Two bugs of the new pin-read code had to be fixed first, both ours: the 4 KB mapping was not aligned to this kernel's 16 KB pages (`write_pte_fast: PTE write is unaligned`), and `ml_io_unmap` of the mapping panics (`Attempting to remove permanent VM map entry`: I/O mappings are permanent here). `stm_pins()` now maps the 16 KB block and never unmaps.
- **X2, `touch_stm=-1 touch_stm_pins=1`:** `gpio6 (SDA) at 0x3906000 cfg 0 (function 0, pull 0, 2 mA, output 0) io 0x1 (in 1)`, `gpio7 (SCL) 0x3907000 cfg 0, in 1`, `gpio9 (interrupt) 0x3909000 cfg 0x1 (function 0, pull 1 = down) io 0 (in 0)`. The firmware left the pins as plain GPIOs (function 0), not muxed to qup11; the bus lines idle high (external pull-ups powered); the interrupt line reads low.
- **X1, `touch_stm=-1 touch_gpi=1` (SMMU dump, nothing written):** `scr0 0x280406 idr0 0x4c017e47 idr1 0x6000003d`, no global fault; 71 stream-match groups, 61 context banks; the firmware (UEFI) has 5 valid groups, each TRANS into its own context bank whose stage 1 is off (`sctlr M 0: passes physical addresses`): group 0 id 0x60 (sdhc_1), 1 id 0x80 (sdhc_2), 2 id 0x540 (USB), 3 id 0xa0 (UFS), 4 id 0x800 mask 0x2 (display); 66 groups free (the lowest free: 5); the GPI stream 0x4d6 and the QUP stream 0x4c3 have no group.
- **What follows:** (F) bit-bang I2C over gpio6/7 at the corrected addresses needs only TLMM writes (a pin's configuration and level words: no SMMU, no DMA, no GPI); (A) the GPI path needs the pin mux written to function 1 (qup11), an SMR+S2CR for stream 0x4d6 into one of the existing pass-through banks, then the GPI run. Both are writes to hardware: they wait for the user's yes.
