# Samsung Galaxy A52 (SM-A525F, a52q): UEFI port

Status: **runs on the phone**: it is the firmware inside the boot image that `heimdall flash --BOOT` writes, and it starts the HakiOS loader (seen 2026-11-30 to 2026-12-03). `build_uefi.py -d a52q` (Mu-Silicium, in an Ubuntu 24.04
container) produced `SILICIUM_UEFI.fd` at 2,097,152 bytes, the FD size the config requires, with
`FVMAIN_COMPACT` 47% full. Outputs are in a local `out/` directory (git ignores them).

Built with the upstream `Binaries/a52q` submodule (community drivers), not the stock XBL drivers
listed below.

HakiOS changes, in `patches/hakios-shim-payload.patch`:
- **Boot shim: applied.** After copying the UEFI, it copies an `XNUP` payload to 0xF0000000 (64 MB).
  Its disassembly matches the reference phone's shim (`hakios-sm7325/firmware`) at the same addresses.
- **Memory map: applied.** `XNU Payload` at 0xF0000000, 64 MB, reserved in `MemoryMapLib.c`.
  Not checked: that this phone's DRAM covers 0xF0000000 (the merged tree's memory nodes are empty).
- **Boot manager: NOT applied.** The UEFI must start `loader.efi` from the payload instead of its
  boot menu. Until it does, this image shows Mu-Silicium's menu and does not start HakiOS.

The fastboot test needs the owner's approval for the reboot.

## What is here

- `files/`: Mu-Silicium's `Platforms/Samsung/a52qPkg` (upstream, `Project-Silicium/Mu-Silicium`):
  `a52q.dsc`, `a52q.fdf`, `a52q.dec`, `DeviceBuild.py`, `Include/`, the memory-map and
  configuration libraries, `a52q.toml`, and the upstream `Resources/DTBs/a52q.dts`.
  Its model string is `Samsung A52Q PROJECT REV03A (board-id,06)`, the same board as the phone's
  `dtbo` entry 5 (`androidboot.dtbo_idx=5`).
- The vendor drivers come from **this phone's firmware**: the stock `BL_A525FXXSCFYF1` package's
  `xbl.elf`, which holds a 2.2 MB firmware volume with the Qualcomm DXE drivers. They are not in
  this repository (git ignores them, and they are the vendor's).

## Vendor drivers in the stock XBL volume (name list)

The volume's UI names, the drivers the platform needs from the phone:
ButtonsDxe, UFSDxe, PmicDxe, SmemDxe, ClockDxe, CmdDbDxe, RpmhDxe, TsensDxe, PdcDxe, PILDxe, DisplayDxe,
ArmGicDxe, ArmTimerDxe, ArmCpuDxe, DDRInfoDxe, VariableDxe, VerifiedBootDxe, ShmBridgeDxe,
UsbDeviceDxe, UsbfnDwc3Dxe, SdccDxe, PartitionDxe, DiskIoDxe, ResetRuntimeDxe, RuntimeDxe,
CapsuleRuntimeDxe, GraphicsConsoleDxe, ConPlatformDxe, ConSplitterDxe, EnglishDxe, FontDxe,
PlatformInfoDxeDriver, DevicePathDxe, MinidumpTADxe, QcomWDogDxe, ... (59 driver-like names in all).

## Where the memory map comes from

Upstream's `MemoryMapLib.c` is the map this port uses. It differs from the reserved-memory nodes in
the phone's merged tree in a few places (for example the QSEE and PIL ranges, and the display
reservation). Upstream is the one built for this board, so it wins; differences are listed here
for review, not silently merged.

## What is not done

1. **Submodules.** `Common/Mu`, `Mu_Basecore`, `Silicon/Silicium`, `Silicon/Qualcomm` and `Binaries`
   are submodules of Mu-Silicium. They must be fetched (a full clone with submodules) before a build.
2. **Binaries.** Place the vendor drivers from `xbl.elf`'s volume in `Binaries/a52q/`. The reference
   phone's `uefi/README` says which patches the vendor drivers need (power key code, UFS cache
   coherence). Those patches are not decided for this phone yet.
3. **HakiOS changes.** The boot shim (copies the payload to 0xF0000000) and the boot manager change
   (starts the loader instead of a menu) are in the HakiOS common repository's `uefi/` directory,
   which is not in this checkout. Get them from the `devices` branch or the main repository.
4. **Build.** `DeviceBuild.py` with the a52q platform, then the `uefi { }` section in the board file
   (`fd-base` = 0x9FD00000, `fd-size` = the size of `SILICIUM_UEFI.fd`).
5. **Test.** `fastboot boot` of the UEFI on the phone, which needs the owner's approval for the reboot.

## Steps in order, when approved

1. Clone Mu-Silicium with submodules (into a scratch folder), then copy `files/` into its
   `Platforms/Samsung/a52qPkg`.
2. Extract the vendor drivers from the stock `xbl.elf` volume (the scratch copy) into `Binaries/a52q/`.
3. Apply the HakiOS boot-shim and boot-manager patches.
4. Build (needs approval), record the FD size, and set `uefi { }` in `board.dts`.
