# Samsung Galaxy A52 (SM-A525F) (`a52q`)

| | |
| --- | --- |
| Device | Samsung Galaxy A52 (SM-A525F) |
| SoC | Qualcomm SM7125 (Snapdragon 720G); `soc.dtsi` |
| State | HakiOS boots to the iOS 27.2 (24B119) home screen on the phone, with touch, the three keys, four to seven CPU cores at full clock, and the phone showing up on a Mac as a USB Ethernet device. Last seen working on 2026-12-03. No GPU (the screen is drawn by the CPU), no network data yet, no battery reading, no Wi-Fi, sound or camera. |

The working setup writes the boot partition (`heimdall flash --BOOT`, from download mode), not RAM:
Samsung's bootloader rejects `fastboot boot` and `fastboot flash` for this phone. A restore of Android is the
same flash with the stock `boot.img`. It needs an unlocked bootloader. This phone's user data was erased for
the system image (decision D3 of the port), so a restore of Android also needs its data set up again.
See "Working setup" below.

## State

"Compiles", "passes the host tests" and "seen working on the phone" are three different statements. Every row
says which, and the date of the last time it was seen on the phone (the Darwin build is 24B119 throughout).

| What | Feature / boot argument | State |
| --- | --- | --- |
| Boot to the real `launchd` | none | Seen on the phone, 2026-11-30. |
| Lock screen and home screen (`SpringBoard`) | none | Seen on the phone, 2026-12-02 and again 2026-12-03: the iOS 27.2 lock screen, then the home screen with widgets, the app grid and the dock; Settings opens. Reached by the project job set (kernel spec 025), the setup and migration bypass (spec 021) and the single-core framebuffer defaults (spec 025). |
| Touch (STM FTS5 on the QUP I2C bus) | `touch_stm=2 touch_bb=4 touch_avdd=2` | Seen on the phone, 2026-12-02 and again 2026-12-03: taps and swipes unlock the phone and move through Settings. The bus is driven by hand on gpio6 and gpio7 (open drain; the pin registers are in the TLMM tiles, not one linear block), and the chip's analog supply, regulator L7C at 3.0 V, is voted through RPMh. The GPI DMA route is not used. |
| Buttons (power, volume up, volume down) | `buttons=1` | Seen on the phone, 2026-12-02: each key is seen in the PMIC's status and reaches iOS (the power key locked the screen). The volume HUD was not checked. |
| CPU cores | `cpus=N` | Seen on the phone, 2026-12-03, with 4 and with 7 (every core but the firmware's core 0). |
| CPU frequency | on by default (`osm=0` turns it off) | Seen on the phone, 2026-12-03: the firmware leaves the gold cores at 652 MHz; the boot raises both clock groups through the OSM performance state: gold about 2303 MHz, silver about 1803 MHz, measured with `cpu_clock=1`. Temperature over a long run is not checked. |
| Framebuffer | `fb_filter`, `fb_threads`, `fb_scan`, `fb_hz` | Cheap defaults up to four cores (about 9.5 ms a frame in the driver on two cores). The screen is drawn by the CPU: there is no GPU path. Above four cores pass the cheap settings by hand. |
| USB | `usbnet=1 usbnet_stage=3 usbnet_step=2` | Seen on the phone, 2026-12-03, three boots in a row: the kernel takes the USB controller from the loader, a Mac sees a CDC-ECM Ethernet device ("HakiOS", a new interface with the advertised MAC), and the controller is handed back so fastboot works again. No data path yet (no ping, no SSH). |
| Fast loop | `arch/arm64/boot/a52q-dsu-install.sh`, `a52q-dsu-boot.sh` | Seen on the phone: the system image is installed in userdata once, then a boot takes about 10 s to the kernel and about four minutes to the lock screen. |
| Real-time clock | `rtc` / `rtc=1` (on by default) | Seen on the phone, 2026-11-30. |
| Code-signing service (AMFI) | none | A test-only answer: the kernel's AMFI service says "trusted" for every hash. Not for a build anyone else runs. |
| Haptics (coin motor) | `haptic-coindc` / `haptic=1` | Off. `haptic=1` stopped the boot before the first kernel output in 2026-11; not rechecked. |
| Battery and charger | none yet | Not working: no code runs. The phone's UEFI has no charger driver, and the real charger and fuel gauge are a Samsung SM5714 on a QUP I2C bus (kernel spec 039). |
| GPU | `gpu-a660` / `gpu=1` | None. Rendering is on the CPU, as in Bergamota. A port of the existing Adreno stack to the A618 is a months-long item (kernel specs 032 and 034). |
| Brightness, temperature | `backlight { }`, `thermal { }` | Not tested. |
| Sound, camera, Wi-Fi, cellular | | Not tested. |
| Dual boot (Android and HakiOS) | none yet | Planned (kernel spec 040): HakiOS from the recovery partition, which needs HakiOS's root outside userdata. Today the phone runs HakiOS only. |

`tools/boards.py status a52q` on the main branch lists every feature with what it still needs.

## Working setup (2026-12-03)

The boot image holds the UEFI for the phone and the HakiOS loader. Flash it from download mode:
`heimdall flash --BOOT IMAGE`. After that the loader answers `fastboot devices` as `xnuloader`, and:

1. Once, install the Darwin system image into userdata: `arch/arm64/boot/a52q-dsu-install.sh IMAGE SECONDS`
   (it needs the loader up; the system image is built by `tools/apfs/mkapfs.py`). This erases the phone's user data.
2. Each run: `arch/arm64/boot/a52q-dsu-boot.sh KERNEL RAMDISK SIZE_HEX "BOOT ARGS"`, with KERNEL the built
   `BUILD/obj/mach.development.bcm2837`, RAMDISK the small init image and SIZE_HEX the size of the installed
   system image. Stop a run with `fastboot oem stop`; the log comes back with `fastboot oem log` and
   `fastboot get_staged FILE`. While the kernel holds the USB controller (`usbnet=1`) fastboot is not available:
   read the log after the run.
3. Boot arguments for the full system: `devfused=1 cpus=4 touch_stm=2 touch_bb=4 touch_avdd=2 buttons=1` and the
   `exec_env=` list of the project (kernel spec 025). Every argument is documented in the kernel's
   `Documentation/boot-args.md`.

The kernel, the loader and every driver are on branch `a52q-port` of this repository (`hakios-xnu-a52q`); the
per-milestone specs and the progress report are in its `Documentation/specs/` (`030` is the progress report, `031` the
roadmap).

Known open points:

- No GPU: the screen is drawn by the CPU and copied to the panel by the kernel's framebuffer driver, which limits the
  frame rate (the display page flip and a GPU port are listed in the roadmap).
- The USB device is enumerated but carries no data yet (stage 4).
- The battery is not read; Android is not installed; dual boot is a plan.
- The AMFI answer is test-only: a build anyone else runs needs a trust cache.

## Where the values come from

For each section of `board.dts`: the node of the Android device tree, the file of the vendor's kernel or of Linux, or
what was measured on the phone. The stock device tree itself is not part of the board files; the one copy here is the
decompiled `uefi/files/Resources/DTBs/a52q.dts` that the UEFI build reads (see `BUILDING.md`).

## What a boot needs besides this package

The UEFI port for the phone (`uefi/`, built with Mu-Silicium), the firmware files taken from the same phone, and the
Darwin system image, which each user builds from their own IPSW (nothing of Apple's is published). Someone else can
reproduce the boot from this package and the `a52q-port` branch of this repository only with those three.

## Notes

What was tried and did not work, and what is left alone on purpose, is in the kernel's `Documentation/specs/`:
the touch route through GPI DMA is blocked by the SMMU (spec 012), the hypervisor options are in spec 027, and the
USB, battery and GPU research are specs 033, 039 and 032/034.
