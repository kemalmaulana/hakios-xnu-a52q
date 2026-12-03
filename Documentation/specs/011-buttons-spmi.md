# 011 — Buttons: power and volume keys over SPMI

Status: implemented, staged bring-up pending on the phone (2026-12-02). Milestone M2a in the a52q roadmap (parity weight 3).

## Objective
Read the power key, volume up and volume down from the PMICs and turn them into input events: power locks and wakes the screen, the volume keys reach backboardd and SpringBoard (volume HUD), and later let the user navigate. Touch is not possible on this phone (spec 012, last section), so the keys are the input for now.

## Pre-check: where the keys are (2026-12-02)
Taken from the phone's own device tree (the boot image's base tree and every dtbo entry, board-ids 00 to 06); only node paths and numbers are written here.
- SPMI arbiter: `qcom,spmi@c440000`, `qcom,spmi-pmic-arb`, `qcom,ee = 0`. Blocks `core` 0xc440000 (0x1100), `chnls` 0xc600000, `obsrvr` 0xe600000, `intr` 0xe700000, `cnfg` 0xc40a000: the layout of arbiter version 5 (512 channels of 0x10000). Already in `soc.dtsi` `spmi { }`.
- Power: `qcom,pm6150@0/qcom,power-on@800`, child `qcom,pon_1` (`qcom,pon-type = 0`, `linux,code = 0x74` KEY_POWER). SPMI slave 0, registers 0x800: board value `pon = <0x008>`.
- Volume down: the same block, child `qcom,pon_2` (`qcom,pon-type = 1`, RESIN, `linux,code = 0x72` KEY_VOLUMEDOWN).
- Volume up: `gpio_keys/vol_up`, `gpios = <&pm6150l_gpios 8 1>` (active low), `linux,code = 0x73`; the pin `key_vol_up_default` is `gpio8`, `function = "normal"`, `input-enable`, `bias-pull-up` in every dtbo entry. `pm6150l_gpios` is `qcom,pm6150l@4/pinctrl@c000`: slave 4, GPIO n at 0xc000 + (n - 1) * 0x100, so GPIO8 at 0xc700: board value `volume-up = <0x4c7>`.
- The plan's first value, `pon = <0x408>`, was wrong: `qcom,pm6150l@4/qcom,power-on@800` exists but has no key children (no interrupts, no pon-type). Corrected to `0x008`.
- Bergamota's notes (patch 0060) read the same family on an SM7125 board: arbiter v5 observer reads, PON of slave 0 at 0x810 (KPDPWR/RESIN bits), a PM6150L GPIO on slave 4; marked working there.
- The arbiter path is already used on this phone every boot: `rtc.c` maps the same arbiter, reads its channel table and owners, and reads slave 0 peripheral 0x60 through the observer ("rtc: the PM6150's RTC (slave 0, registers 0x6000, channel 2, type 0x7) reads ... s"). Steps 1 and 2 below repeat accesses that are known to be safe; the PON and the PM6150L GPIO are new peripherals.
- Hazard in the tree: `qcom,pon_3` (`qcom,pon-type = 3`, power plus volume down together) has `qcom,support-reset = 1`, `s1-timer` 0x1a40 (6720 ms), `s2-timer` 0x3e8: holding power and volume down together resets the phone. Never hold them together; keep each hold short (about 1 to 2 s).

## Bergamota reference and the iOS 26 difference
Bergamota patch 0060 (`keys`) and 0082 poll the PMIC power and volume keys over SPMI, read-only. The input path on iOS 26 goes through the HID event service of the injected library, not the iOS 18 path.

## Current state (file and line references)
- `drivers/board/buttons.c`: reads PMIC keys in steps (`buttons_steps=N`), read-only. Seen working on the first phones (PMK8350 / PM7325); not yet on the a52q.
- `drivers/board/spmi.h`: the arbiter (versions 5, 7, 8), shared with `rtc.c`, the torch and the battery code.
- Events to Darwin (exists, no change needed): `hakios_touch_post(HAKIOS_BUTTON_DOWN/UP, HAKIOS_BUTTON_LOCK / VOLUME_UP / VOLUME_DOWN)` puts a record in `/dev/hakios-touch` (`drivers/board/input.c`); `userland/userland/src/inject26.c` in backboardd reads it (`input_thread`) and `send_button()` dispatches an IOHID keyboard event on the consumer page (power 0x30, volume up 0xe9, volume down 0xea, built-in) through its virtual "HakiOS buttons" service; the lock key also sets the Darwin notification state `com.hakios.button.lock` (used by `inject_sb.c` in SpringBoard).

## Design
1. Board data: `features` lists `buttons-pmic`; `buttons { pon = <0x008>; volume-up = <0x4c7>; }`. The driver still starts only with `buttons=1` (or `touchscreen=1` with no `buttons=`: not to be passed on the a52q until stage 4 is seen).
2. Staged, one boot each, every step said in the log before its access (`buttons: step N: reading SID s addr a ...`):
   - stage 0 `buttons=1 buttons_steps=1`: map the arbiter, read its version and channel count.
   - stage 1 `buttons_steps=2`: read the channel table and owners table; the channel of each peripheral and its owner system. A peripheral whose channel another system owns is not read (unless `buttons_foreign=1`): if the PON's owner is not 0, stop and look.
   - stage 2 `buttons_steps=3`: the first transfers: type and subtype of the PON (expected type 0x01) and of the GPIO (type 0x10, subtype 0x10 to 0x13).
   - stage 3 `buttons_steps=4`: the status, interrupt setup, pull-ups and debounce of the PON; mode, pull, enable and level of the GPIO; then a raw watch for `buttons_watch` seconds (300 by default) of both status registers every 20 ms, each change logged, nothing sent. The person at the phone presses each key alone during the watch.
   - stage 4 `buttons_steps=5` (or no `buttons_steps`): poll every 16 ms, report edges after two equal looks; records go to `/dev/hakios-touch` only while it is open for reading (`hakios_touch_reading()`), so a press before backboardd is up is logged and not replayed later. A look whose every read failed backs off (16 ms doubling to 1 s); more than half of 1000+ reads failed: give up, held keys released.
3. Read-only throughout: no PMIC register is written; the only writes are the arbiter's observer command words.

## Files touched
- `arch/arm64/boot/dts/a52q/board.dts` (features, `buttons { }`)
- `drivers/board/buttons.c` (owner gate, per-access step lines, raw watch, gated sending, backoff)
- `drivers/board/input.c`, `include/board/input.h` (`hakios_touch_reading()`)

## Acceptance (observed in the log or on the phone; no tests)
- Stage 4: `buttons: watch: ... power-on status 0x.. (power HELD ...)` and the change back, and the same for volume down and volume up, matching the presses.
- Stage 5: `buttons: power PRESSED at ...` / `released` lines; in backboardd's log `hakios: input: touch screen service 0x..., buttons 0x...` (buttons not NULL) and the first button records as `hakios: input: move finger N` (N = 1 power, 2 volume up, 3 volume down); the screen locks or wakes on a power press once SpringBoard runs, the volume HUD shows on a volume press.

## Risks and rollback
- A protected peripheral could reset or hang the phone on a read (spec 012). Mitigations: one stage per boot, each access logged first (through the loader's log, so a snapshot loop keeps the last line), the owner gate, bounded reads (2 ms timeout per transfer), backoff.
- Pull-ups left off by the bootloader: volume up refused at step 4 ("not an enabled input with a pull-up"), or volume down reads held for good. Fixing that is a PMIC write and needs its own yes.
- The loader on core 0 may use the arbiter too: that would show as "dropped" transfers in the summary line.
- Rollback: leave out `buttons=1`; nothing is read.

## Boot args and feature flags
`buttons=1`, `buttons_steps=N` (1 to 5), `buttons_watch=SECONDS` (with steps 4), `buttons_foreign=1` (read a peripheral another system owns). Feature `buttons-pmic` in the board file.

## Steps needing explicit permission
Build, boot, push. Any write to a PMIC register (none planned).

## Data hygiene
The device tree is the user's own firmware and is not committed; only node paths and numbers are written here and in `board.dts`.

## Status log
- 2026-11-30: spec drafted; no code yet.
- 2026-12-02: pre-check against the phone's device tree: power and volume down are the PM6150's PON (slave 0, 0x800), not the PM6150L's (0x408 was wrong); volume up is PM6150L GPIO8 (0x4c7, confirmed). Board file corrected, `buttons-pmic` listed. Driver: owner gate (`buttons_foreign`), a step line naming SID and address before every access, a raw watch at step 4 (`buttons_watch`), records sent only while backboardd reads `/dev/hakios-touch`, backoff on failed reads. Kernel built; stages 0 to 4 to be booted one by one.
