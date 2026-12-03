# 036 — USB stages 0 and 1: a near-live log script and a read-only controller probe

Status: draft (2026-12-02). Implements stages 0 and 1 of spec 033 (research) for M4 / spec 013. Nothing here writes to hardware.

## Objective
(0) A Mac script prints the running kernel's log every few seconds without stopping it. (1) A kernel boot argument
`usbprobe=1` reads, and logs, the state the firmware leaves the USB controller in, so the takeover design (spec 033, B)
can be checked against facts.

## Bergamota reference and the iOS 26 difference
Bergamota streams the log over UDP and SSH (patches 0072-0098); this spec is only the read-only groundwork. Register
meanings are Synopsys DWC3 and Qualcomm's wrapper as in mainline Linux (`dwc3/core.h`, `dwc3-qcom.c`).

## Current state
The loader owns USB through UEFI's driver; the kernel has no USB code (spec 033, section 1). `oem log` and `get_staged`
give a log snapshot while the kernel runs. Board data has a `gcc` base in the a52q SoC file and a `cpus { }` section
as the pattern for a new optional section (commit d4cb1dd7: `drivers/board/board.h`, `tools/boards.py`).

## Design
**Stage 0.** New `tools/livelog.sh` (POSIX sh, shellcheck clean): loops `fastboot oem log` then `fastboot get_staged FILE`
every N seconds (default 3), compares with the previous snapshot by line number of the longest common prefix of the last
snapshot's final line, and prints only lines not yet shown; stops on Ctrl-C or when the loader says no kernel runs.
**Stage 1.** New optional SoC section `usb { dwc3 = <0xa600000>; wrapper = <0xa6f8800>; hs-phy = <0x88e3000>; }` parsed
by `tools/boards.py` into `pins`-like data in `board.h` as `hakios_board()->usb.{dwc3,wrapper,hs_phy,gcc}` (0 = absent);
the a52q SoC file gets the section with a comment naming the sources (spec 033, hardware facts table).
New kernel file `drivers/board/usbprobe.c`, started from `hakios_drivers_init()` like `psci_survey()`. With `usbprobe=1`
(else nothing happens) it logs each read before doing it and:
1. Maps GCC (16 KB aligned, never unmapped) and reads the USB30_PRIM GDSCR (GCC + 0xf004) and the CBCRs (GCC + 0xf010,
   0xf014, 0xf018, 0x502c, 0x8201c, 0x6a004, 0xf050, 0xf054, 0xf058); decodes bit 31 (GDSC on) and each CBCR's
   bit 31 (clock off). If the GDSC or any of the master, sleep, mock_utmi or cfg-noc clocks is off, it logs why and stops:
   **no further block is read** (a read of a gated block can reset the phone).
2. Otherwise maps the DWC3 core (4 pages from 0xa600000) and reads: GSNPSID 0xc120, GCTL 0xc110, GSTS 0xc118,
   GUSB2PHYCFG0 0xc200, GUSB3PIPECTL0 0xc2c0, GUCTL1 0xc11c, GHWPARAMS0-7 (0xc140 to 0xc15c), DCFG 0xc700, DCTL 0xc704,
   DEVTEN 0xc708, DSTS 0xc70c, DALEPENA 0xc720, GEVNTADRLO/HI 0xc400/0xc404, GEVNTSIZ 0xc408, GEVNTCOUNT 0xc40c; decodes
   PRTCAPDIR (GCTL bits 13:12), device speed (DSTS bits 2:0), link state (DSTS bits 21:18), RAMCLKSEL (GCTL bits 7:6).
3. Maps the wrapper's page (0xa6f8000) and reads QSCRATCH + 0x08, +0x10, +0x30 (the offsets of spec 033); maps the HS PHY's
   16 KB page (0x88e0000) and reads **only** the offsets 0x3000 + {0x00..0x3c, step 4} (this page also holds the EUD: no
   other offset).
4. Logs `usbprobe: done (nothing written)`.
Every log line starts `usbprobe:`; reads in step order; at most 80 lines. No writes of any kind.

## Files touched
`tools/livelog.sh` (new), `drivers/board/usbprobe.c` (new), `drivers/board/drivers.c` (one call, one declaration),
`drivers/board/board.h`, `tools/boards.py` (optional `usb` section), `arch/arm64/boot/dts/a52q/soc.dtsi` (ignored
device package: edited, not committed), `Documentation/boot-args.md` (regenerate: `tools/bootargs.py --write`).
The orchestrator adds `usbprobe.c` to the kernel's file list and exports the build patch.

## Acceptance
Stage 0: `tools/livelog.sh` run during a boot prints new kernel lines every few seconds, each once.
Stage 1: a boot with `usbprobe=1` logs the GDSC and clock states, and (if all on) the DWC3, wrapper and PHY readings, ending
`usbprobe: done (nothing written)`; or logs which clock is off and stops. Without the argument the log has no `usbprobe:` line.

## Risks and rollback
A read of a gated block can reset the phone: step 1 checks every power and clock bit first. EUD in the PHY page: only the
listed offsets are read. Rollback: do not pass `usbprobe=1`; revert the commit.

## Boot args and feature flags
`usbprobe=1` (default off).

## Steps needing explicit permission
Build and boot (allowed). No hardware write.

## Data hygiene
Register values are data; no firmware contents.

## Status log
- 2026-12-02: spec drafted.
- 2026-12-02 (implemented by small-model implementors from briefs, reviewed by the orchestrator): `tools/livelog.sh` (sh -n clean, shellcheck not installed; deviations accepted: whole log on the first poll, retries instead of stopping when the loader does not answer, a repeated last line could skip lines between), `drivers/board/usbprobe.c` and the `usb { }` board section. The orchestrator added the file to the kernel's file list (`0001-build.patch`), and corrected the include (`kernel.h` declares `ml_io_map`, as in the other drivers). Memory map checked before the boot: GCC (0x100000, 2 MB), USB30_PRIM (0xa600000 to 0xa71b000) and PERIPH_SS (0x8800000, 2 MB, holds the PHY page) are all mapped by the firmware.
- 2026-12-02 (stage 0 result): `tools/livelog.sh 2` against the running kernel printed the whole log once (13171 lines) and then only new lines, no duplicated heartbeat line.
- 2026-12-02 (stage 1 result, `usbprobe=1 cpus=4`, nothing reset, nothing written): USB30_PRIM power switch on (GDSCR 0xf8222000); master, sleep, mock_utmi, cfg-noc, aggre, phy aux, com_aux and pipe clocks on; ahb2phy clock off (not a gate). DWC3 GSNPSID 0x5533330a (3.30a), GCTL 0x00112000: PRTCAPDIR 2 (device), RAMCLKSEL 0 (bus clock); DSTS 0x00834d80: high-speed, link state U0; DCTL 0x90f00000 (run bit set), DEVTEN 0x277, DALEPENA 0xf, GEVNTADR 0xa4073000, GEVNTSIZ 0x80001000 (masked, 4 KB), GEVNTCOUNT 0; GUSB2PHYCFG0 0x2400, GUSB3PIPECTL0 0x0b080002, GUCTL1 0x810c1802; QSCRATCH +0x08 0x4, +0x10 0x10100000, +0x30 0x01000000. Meaning: the firmware leaves the controller in device mode, running and linked at high speed on the bus clock, which supports the takeover design (B) without a reset and without the QMP PHY.
