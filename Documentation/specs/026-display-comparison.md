# 026 Display side: Bergamota's kernel against our stand-ins

Status: research only. No code, build, phone or test changes were made.

## Method

Bergamota (a local shallow clone of Bergamota, shallow clone, read only):

- The clone holds patches, not an applied tree. The framebuffer class is therefore reconstructed from the
  hunks. `BergamotaFramebuffer.cpp` is created by **0046** (`0046-bergamota-iosurface-iomfb.patch:4-5`,
  `--- /dev/null`). The task brief said 0003 creates it; 0003 does not mention it in `patches-12377`.
- Later patches were searched for hunks that touch the class (46 files; list from
  `grep -l Framebuffer xnu/patches-12377/*.patch`) and for changes to `setProperty`, `case`, notification
  and swap code. Not every hunk was read in full, so the class state below is a hunk-level reconstruction.
- Lab notes: `NOTES.md` (line numbers cited as NOTES:n), `docs/DISPLAY_HW.md`, `docs/IOS18_PORT.md`,
  `docs/HANDOFF-2026-10-25.md`, `docs/TOPAZ_REVIEW.md`, `tools/mkadt.py` (ADT generator).
- Bergamota's targets differ from ours: the 0046 header and NOTES:1253 describe an iPhone X userland (iOS 16.7
  framework); the Bergamota disassembly for CoreAnimation is QuartzCore 22H352 (iOS 18); the hardware is a
  Poco F1 (beryllium). Our target is an iOS 26/27 userland (Darwin 26 swap record, 0x588 bytes) on the a52q.
  The comparison is of protocol behaviour, not of identical builds.

Ours (read only):

- `drivers/iokit/MiniIOMobileFramebuffer.cpp`: selector enum (48-70), `publishModes()` (571-705), `start()`
  (707-858), `registerNotificationPort()` (2147-2160), `vsync()` (2214-2262), `method()` switch (2289-2460),
  `publishDisplayNode()` (2467-2500).
- `drivers/iokit/MiniIOSurface.cpp`: selector and trap enums (47-90), unimplemented fallthrough (about 2155-2165).
- `arch/arm64/boot/src/run.c:416-421` (loader writes `/chosen display-scale` and `display-size`).
- `components/brightness/inject_brightness.c:294`, `Documentation/backlight.md`, `darwin/userland/root26-darwin.sh:359-361`.
- Log: `$HOME/a52-build/logs/staged-e49.txt`. Its kernel timestamps span 11919.6 s to 12288.8 s (about 6 minutes),
  so it is a tail of the kernel log, not a whole boot. Per-selector traces are capped at 3 calls
  (`fbtrace`, default 3). Line numbers below are from that file.

## Bergamota's display side

### Registry properties (the framebuffer node, `AppleCLCD : IOMobileFramebuffer`)

| name | type and value | where |
|---|---|---|
| IOUserClientClass | string `IOMobileFramebufferUserClient` | 0046:167 |
| external | bool false | 0046:168 |
| DisplayPipePlaneBaseAlignment | u64 64, 32 bits | 0046:169 |
| Brightness_Scale | int 65536 (16.16, 1.0), set unconditionally | 1029 hunk, lines 8-12 |

Bergamota sets nothing else on the framebuffer node. `TimingElements`, `ColorElements`, `DPTimingModeId`,
`DisplayWidth`, `DisplayHeight`, `PixelClock`, `DisplayAttributes`, `IOMFBDisplayRefresh`, `DisplayPipeStrideRequirements`,
`IOMFBUUID` and the other `IOMFB*` feature keys are **not found** in any patch or in NOTES.md. Only one
`DisplayAttributes` hit exists, the HID usage name in 0058 (`kHIDUsage_AD_DisplayAttributesReport`, unrelated).

Other values the framebuffer reports, from its code (not properties):

- Logical (presented) size 1125x2436 and dot pitch 458 (0061, "as the iPhone X panel"; the panel itself is
  1080x2400). 0100 reads the logical size from the ADT (`bergamota_canvas_size()`).
- Dot pitch 395 before 0061 (0046:70).

### IORegistry nodes created for the display

- `/arm-io/disp0` (from the ADT, `tools/mkadt.py:276-291`): `device_type` `display-subsystem`,
  `compatible` `sweet,display`, `canvas-width` = points x scale, `canvas-height` likewise. The kernel reads
  these in 0100.
- `/chosen display-scale` (`tools/mkadt.py:199-203`): u32, 3 by default, 2 with `--display-scale 2`. NOTES:1157:
  "libMobileGestalt ... reads `display-scale` (u32, default 0) ... from IODeviceTree:/chosen". Scale 0 made
  SpringBoard's mode invalid.
- `/product`: copied from the D22AP device tree (`tools/mkadt.py:96-106`, 324-331), with `artwork-display-gamut`
  forced to `sRGB` (mkadt.py:325-330).
- Touch service (not the display): `DisplayIntegrated` = true and `SurfaceWidth` (0058, 0061, 0082b).
- Backlight child service under the framebuffer (0243, 0249). Class name `AppleARMBacklight`, properties
  `backlight-control` = true and `IODisplayParameters` = { `brightness` = { min 0, max 4095, value } }.
  Published only with boot-arg `bergamotafb_blsvc=1`. 0249 lines 56-57 default it to 0 ("off until
  CoreBrightness can take it (it crashed backboardd)"); docs/HANDOFF-2026-10-25.md:57 says the same.

### User-client selectors (IOMobileFramebufferUserClient)

From 0046 (`externalMethod`, lines 387-438), with later changes noted:

| sel | name (framework) | Bergamota behaviour |
|---|---|---|
| 3 | GetLayerDefaultSurface | returns a send right to the panel's own IOSurface (fSurface) |
| 4 | SwapBegin | `++fSwapID`, returns it |
| 5 | SwapEnd | 0x46c-byte record; CPU copy of enabled layers into the panel memory. iOS 18 record of 0x514 bytes translated in 0160 (NOTES:991-1001, 0160 lines 12-16) |
| 6 | SwapWait | 0046: default branch, returns 0 at once. From 0216 on: `kIOReturnBusy` while the swap is pending, anything else (0 included) means complete (docs/DISPLAY_HW.md:227-229, 256-260) |
| 7 | GetID | returns 0 |
| 8 | GetDisplaySize | returns logical w, h |
| 12 | RequestPowerChange | 0079: fade over 6 vsyncs to black, then off/on (NOTES:1081). 0126: WLED ramp (blfade) |
| 18 | IsMainDisplay | returns 1. Listed in the 0046 header as "used by CoreAnimation" (0046 header comment, about lines 18-24) |
| 28 | GetDotPitch | 395, then 458 (0061) |
| 72 | Enable/DisableNotifications | stores {func, refcon} per type; `IOConnectSetNotificationPort` keeps one port |
| (type 5) | Vsync | 60 Hz timer; sends `values[6] = {count lo, count hi, now lo, now hi, 0, 0}` (0046:182-187), with `kIOUserNotifyOptionCanDrop` |

Everything else: accepted, logged once, zeros returned, `kIOReturnSuccess` (0046 default branch).

Notification types that the framework uses (NOTES:1172): 0 HotPlug, 1 Power, 3 FrameInfo, 4 CRC, 5 Vsync.
Bergamota only sends 5. docs/DISPLAY_HW.md:225-229: "FlipBook::swap_completed is driven from
IOMFBDisplay::collect_frame_info (frame-info notification, not sent by this driver)".

### What CoreAnimation, backboardd, BacklightServices and CoreBrightness needed before the home screen came up

Each item is a NOTES or docs line that says so:

- NOTES:1155: first iOS pixels only after backboardd could create IOSurfaces and call SwapBegin/SwapEnd/GetLayerDefaultSurface. The swap record fields are listed at NOTES:1171.
- NOTES:1156: backboardd polls `IOProviderClass IOAcceleratorES` (0 found) and AGXAccelerator, so no CoreAnimation renderer. Bergamota then ran CoreAnimation's CPU path.
- NOTES:1157 and 1158: SpringBoard's `FBSDisplayMode cannot be configured` with scale 0 (fixed by `display-scale`). NOTES:1158 names refresh rate 0 ("IOMFB timing blocks answered with zeros") as a second suspect. It is not confirmed.
- NOTES:1158: backboardd opens AppleCLCD and calls 57, 15, 22, 29, 33, 79, 74, 12, 6, 27, 17, 84, 50, then IOCoreSurfaceRoot 13.
- NOTES:1170, 1184, 1185: framework display discovery (`device_type` prefix `display-subsystem`, service matching `IOMobileFramebuffer`, `dfr`/`AppleTV`/`external` read; `canvas-width/height` optional; type 0 for the main display).
- NOTES:1186: the full selector table that the framework calls, with names.
- NOTES:1172: vsync payload is ts, t2, t3 (timestamp first).
- NOTES:469 and the 1029 hunk: CoreAnimation's `begin_update` reads `Brightness_Scale` every frame; when absent, `kern_CopyProperty` logs "not found" each time on its display thread.
- NOTES:855: CoreAnimation's luma boost depends on the panel's dimness, "with no backlight service (0249 off) CA most likely sees the panel at minimum brightness". Later NOTES:855 says this was not the cause.
- NOTES:908 and docs/DISPLAY_HW.md:227-260: CoreAnimation's IOMFBFlipBook keeps one swap in flight; SwapWait must not answer early (`can_update_` compares with Busy).
- 0249 header lines 14-23: CoreBrightness only takes a backlight-control service as the built-in display when `IOObjectConformsTo(service, "AppleARMBacklight")` holds. A class with another name made CB log "unsupported service", never start its display module or the libEDR server, and QuartzCore's libEDR clients "timed out against the missing server, 5 s a time, in the render server".
- docs/IOS18_PORT.md:331: backboardd draws the boot logo (`[BootUI]`) until SpringBoard dismisses it ("Dismissing boot logo" / "First boot is finished"), 0.2 to 2 s after backboardd starts on iOS 18.
- docs/HANDOFF-2026-10-25.md:57 and 0249: the AppleARMBacklight service is "accepted by CoreBrightness but crashes backboardd while it builds the display module, so it stays off".
- docs/TOPAZ_REVIEW.md:18-19, 49: a backlight service makes CoreBrightness enable digital dimming over every frame, which the CPU renderer cannot afford.

Not found in Bergamota (no matches in the patches, NOTES.md, or docs): `display link`/`DisplayLink` messages,
`mapping assertion`, `continuity`, `layout update`, `Missing scene`, `invalid context`, `displayID`,
`Display(id:`, `IOMFBDisplayRefresh`, `TimingElements`, `BLSBacklight`, `systemShellDidFinishLaunching`.

## Ours

### Registry properties on the framebuffer node

From `publishModes()` and `start()` (`MiniIOMobileFramebuffer.cpp`):

- 674 `TimingElements` (array with one timing; `IsPreferred`, porches made up, pixel clock computed)
- 675 `ColorElements` (8-bit RGB, sRGB colorimetry)
- 676 `DPTimingModeId` = kFBTimingID (u32)
- 677-678 `DisplayWidth`, `DisplayHeight` (u32 = fWidth, fHeight)
- 679 `PixelClock` (u64)
- 680-681 `Brightness_Scale` = `fb_bscale` (default 65536, 32 bits); skipped only when `fb_bscale=0`
- 684 `DisplayAttributes` (with an empty `ProductAttributes` dictionary)
- 692 `IOMFBDisplayRefresh` (min and max refresh interval, both 1/hz)
- 848 `IOUserClientClass`
- 850 `HakiosWaitsForGPU` = true (our own key)
- 852 `setName("disp0")`

Not set: `external`, `DisplayPipePlaneBaseAlignment`, `DisplayIntegrated`, any backlight child service,
`canvas-width/height`. Not overridden: `setProperties` (no matches on the framebuffer class), so CoreBrightness
writes to the framebuffer are dropped by the default `IOService` code.

### The disp0 node (`publishDisplayNode`, 2467-2500)

A kernel-made `IORegistryEntry` under `/arm-io`: `device_type` = `display-subsystem`, `compatible` =
`hakios,framebuffer`, `name` = `disp0`. No `canvas-width/height`.

### Loader and identity

- `run.c:418`: `/chosen display-scale` = `id.scale` (from the identity).
- `run.c:420-421`: `/chosen display-size` = `id.width x id.height`.
- `identity_given.c:66`: an identity `/product` set exists. Its contents were not read.
- Defaults in the driver if the loader gives nothing: 1125x2436 at 458 ppi (`MiniIOMobileFramebuffer.cpp:101-104`),
  the same values Bergamota presents.

### Selectors (`method()`, 2289-2460)

Implemented: 3 GetLayerDefaultSurface (2336, returns a send right to `defaultSurface()`), 4 SwapBegin (2348),
5 SwapEnd (2356, 0x46c or 0x588 with a 0x48 shift), 6 SwapWait (2377, **returns success at once**), 7 GetID
(2320, **returns 1**), 8 GetDisplaySize (2311, fWidth x fHeight), 28 GetDotPitch (2328, 458 x W / 1125),
72 Notifications (2390, per-type callbacks), 74 SupportedFrameInfo (2408, count 0), 77 GetCurrentAbsoluteTime
(2431), 79 GetBlock (2418, only block 0x40 gives colour and timing ids).

Accepted as no-ops: 12 RequestPowerChange (2386), 20 SwapSignal, 52 SwapCancel, 73 ChangeFrameInfo, 81 SwapCancelAll.

Not in the switch (default branch, 2441-2452, logs once, returns success with zeros): 15, 17, 18, 22, 25, 26,
27, 29, 33, 50, 55, 57, 68, 82, 84, 88. Log lines 725-740 show the "selector N not implemented" entries for 88, 57,
18, 15, 22, 29, 33, 25, 27, 17, 84, 50, 68 and 55. **Selector 18 (IsMainDisplay) is among them and returns 0.**

### Notifications and vsync

- `registerNotificationPort()` logs each type (2151). The staged log shows "notification port for type 7" (line 763)
  and "type 9" (line 765). It shows no type 5 registration in its window.
- `vsync()` (2214-2262) sends `{now lo, now hi, now lo, now hi, count lo, count hi}`, so the timestamp is first
  and the count last. That matches NOTES:1172. Bergamota's order is count first (0046:182-187).
- The 60 Hz timer is phase-locked to the panel's own scan (`armVSync`, 2178-2200), with a 60 Hz fallback.

### Swap and frames

- `present()`/`show()` draw the layers on the CPU into the panel with a presenter thread. Our `SwapWait` does
  not wait for anything.
- Log (`staged-e49.txt`): "120 frames in 5011 ms (23 a second)" repeated; "0 swaps came before the GPU work" and
  "the last swap's surface 1: its last GPU submission 0" (46 times, line about 6158). Early swaps name surface 0
  (`layers set 0x80000007`), the first named surface is 3 (828x1792, 'BGRA').

### Brightness and backlight path

- Kernel: no backlight service is published. The log line is `hakios-brightness: SpringBoard: the kernel has no
  backlight (none): CoreBrightness left alone` (staged log line 52; source `components/brightness/inject_brightness.c:294`).
- Userland stand-in: `libhakios-backlight.dylib` and `libhakios-brightness.dylib` answer the brightness slider
  and display-mode names (`Documentation/backlight.md:26-27`: "CoreBrightness has no panel it recognises here, so the
  library takes the two properties in setProperty:forKey: and answers them in copyPropertyForKey:").
- `darwin/userland/root26-darwin.sh:359-361`: the brightness library does nothing where the kernel has no backlight
  (boot-arg `backlight=0`).

### IOSurface root (`MiniIOSurface.cpp`)

Selectors defined: 0 Create, 4 Lookup, 5 SetYCbCrMatrix, 6 WrapClientImage, 7 WrapClientMemory, 9 SetValue,
10 CopyValue, 11 RemoveValue, 12 BindAccel, 13 Init, 19 Log, 20 SetPurgeable, 21 SetOwnership, 22 SetTiled,
24 SetTimestamp, 27 SetBulkAttachments, 32 CommPageAddress, 33 SetIndexedTimestamp, 34 LookupFromPort, 35 CreatePort,
36-41 shared events, 43 DetachModeCode, 44 SetOwnershipIdentity. Traps 0-7 (use count, lock, unlock, detach,
release, event wait, event signal). Anything else logs once and returns `kIOReturnUnsupported`.

Bergamota's IOSurface root: selectors 13, 0, 4, 34, 35 and traps 0-5 (0046 header). NOTES:1155 also says backboardd
calls IOSurface 9, 27 and 5 on the Bergamota build. It does not say what they returned.

## Table

Verdicts: **same** = both do the same thing; **we lack** = Bergamota does it, we do not; **we differ** = both
do something, not the same; "not found" = Bergamota's sources and notes do not mention it.

| # | property or selector | Bergamota | ours | verdict |
|---|---|---|---|---|
| 1 | IOUserClientClass = IOMobileFramebufferUserClient | 0046:167 | MiniIOMobileFramebuffer.cpp:848 | same |
| 2 | external = false | 0046:168 | not set; framework reads absent as false (NOTES:1170) | same (effect); we omit |
| 3 | DisplayPipePlaneBaseAlignment = 64 | 0046:169 | not set; staged log line 746 "key : DisplayPipePlaneBaseAlignment not found" | we lack |
| 4 | Brightness_Scale = 65536 | 1029 hunk lines 8-12 | 680-681 (fb_bscale default 65536) | same |
| 5 | IOMFB feature keys read by kern_CopyProperty (29 keys in our log: IOMFBUUID, IOMFBNumLayers, IOMFBSupportsRotation, IOMFBMaxSrcPixels, IOMFBScalingLimits, edrScaleinGP, maxPeakBpp, PanelLayout, DisplayContainerID, DisplayPipeStrideRequirements, etc.) | not set; not mentioned | not set; logged "not found" (staged log 720-760) | same (both absent) |
| 6 | TimingElements, ColorElements, DPTimingModeId, PixelClock | not found | 674-676, 679 | we differ (we publish) |
| 7 | DisplayWidth, DisplayHeight | not found | 677-678 | we differ (we publish) |
| 8 | DisplayAttributes (ProductAttributes) | not found (only an HID usage name) | 684 | we differ (we publish) |
| 9 | IOMFBDisplayRefresh (min/max refresh interval) | not found | 692 | we differ (we publish) |
| 10 | canvas-width / canvas-height on the disp0 node | mkadt.py:288-291; 0100 | not set (2479-2493) | we lack (framework reads it optionally, NOTES:1170) |
| 11 | disp0 node device_type = display-subsystem | mkadt.py:282 | 2479-2490 | same |
| 12 | disp0 compatible | `sweet,display` (mkadt.py:283) | `hakios,framebuffer` (2487-2488) | we differ (no consumer found) |
| 13 | disp0 name | `disp0` (mkadt.py:280) | setName `disp0` (852, 2491) | same |
| 14 | /chosen display-scale | mkadt.py:203 (3 default) | run.c:418 from identity; read at start() | same mechanism; value not read |
| 15 | /chosen display-size | not found (uses canvas) | run.c:420-421 | we differ (ours only) |
| 16 | /product node | D22AP /product copied (mkadt.py:96-106, 331) | identity_given.c:66; contents not read | not determined |
| 17 | backlight child service (class, backlight-control, IODisplayParameters) | 0243:45, 57; opt-in (0249:56; HANDOFF:57) | not found; "kernel has no backlight (none)" (staged log line 52) | we lack |
| 18 | class name AppleARMBacklight | 0249 header 14-23 | not found | we lack |
| 19 | brightness-nits (CoreBrightness request to the service) | 0249 (about line 82) | no service, nothing received | we lack |
| 20 | IOMFBBrightnessLevel set on the framebuffer by CoreBrightness | 0249 comment | no setProperties override; write dropped | we lack |
| 21 | sel 3 GetLayerDefaultSurface | 0046:387-390; panel's own surface | 2336-2346; allocated default surface | same protocol; we differ in backing |
| 22 | sel 4 SwapBegin | 0046:391-396 | 2348-2354 | same |
| 23 | sel 5 SwapEnd record | 0x46c; 0x514 (iOS 18) via 0160 | 0x46c and 0x588 (shift 0x48), 2356-2375 | we differ (0x588 path; no 0x514) |
| 24 | sel 6 SwapWait | 0046: returns 0 at once; from 0216: Busy while pending (DISPLAY_HW:227-229, 256-260) | 2377-2381: returns 0 at once | same as Bergamota at 0046; we lack the 0216 behaviour |
| 25 | sel 7 GetID | 0046:408-411: returns 0 | 2320-2326: returns 1 | we differ |
| 26 | sel 8 GetDisplaySize | 0046:412-416; logical 1125x2436 (0061) | 2311-2319: fWidth x fHeight | same mechanism; values from different sources |
| 27 | sel 18 IsMainDisplay | 0046:417-420: returns 1; named in 0046 header for CoreAnimation | not in switch; default zeros; staged log line 726 "selector 18 not implemented (..., 1 out)" | we lack (returns 0) |
| 28 | sel 28 GetDotPitch | 0046:421-424: 395, then 458 (0061) | 2328-2334: 458 x W / 1125 | same (458 at 1125 wide) |
| 29 | sel 72 Notifications | 0046:425-437: one port, per-type callbacks | 2390-2406: per-type callbacks; registration logged (2151) | same entry; we differ in storage |
| 30 | vsync (type 5) payload order | 0046:182-187: count, now, 0, 0 (no later hunk found that changes it) | 2214-2262: now, now, count (framework order, NOTES:1172) | we differ (ours matches NOTES:1172) |
| 31 | vsync timing | 60 Hz timer (0046:69), phase-locked to the panel after 0216 (DISPLAY_HW 5.4b) | panel-scan phase, 60 Hz fallback (2178-2200) | we differ |
| 32 | notification types 0, 1, 3, 4 (HotPlug, Power, FrameInfo, CRC) | not sent (DISPLAY_HW:225-229) | not sent | same |
| 33 | sel 12 RequestPowerChange | 0079: fade over 6 vsyncs, then black; 0126 WLED ramp | 2386-2388: accepted, no action; staged log shows backboardd sending 1 and then 0 | we lack |
| 34 | sel 73 ChangeFrameInfo / sel 74 SupportedFrameInfo | 74 not implemented (NOTES:1186); 73 not in 0046 | 73 accepted (2387); 74 returns count 0 (2408-2416) | same (effect) |
| 35 | sel 77 GetCurrentAbsoluteTime | not implemented | 2431-2440 | we differ (harmless) |
| 36 | sel 79 GetBlock | not implemented (NOTES:1158 lists it as called) | 2418-2429: block 0x40 gives colour and timing ids | we differ |
| 37 | sel 29 GetDisplayArea | not implemented (named in NOTES:1186) | not in switch; zeros (staged log line 727) | same (both zero) |
| 38 | sel 15, 17, 22, 25, 26, 27, 33, 50, 55, 57, 68, 84, 88 | not implemented; success with zeros | not in switch; success with zeros | same |
| 39 | sel 20 SwapSignal, 52 SwapCancel, 81 SwapCancelAll | not implemented; success with zeros | accepted no-op | same (effect) |
| 40 | swap layer mask at 0x104 | 0046 reads 0x104; 0160:14-15 says iOS 18 has no mask | 0x104 (+0x48 for 0x588); staged log shows "layers set 0x80000007" | not determined |
| 41 | logical size and dot pitch defaults | 1125x2436, 458 (0061) | 1125x2436, 458 (101-104) | same defaults; values from identity in ours |
| 42 | IOSurface root selectors | 13, 0, 4, 34, 35; traps 0-5 (0046 header); 9, 27, 5 used by backboardd (NOTES:1155) | 0, 4, 5, 9, 13, 20, 27, 34, 35, 36-44; traps 0-7; unknown returns kIOReturnUnsupported | we differ (we implement more; Bergamota's answer to 9, 27 not stated) |
| 43 | scan-out model | CPU copy into panel memory; 0216+ direct scan-out and MDP scaler | CPU draw by presenter thread into the panel | we differ (architecture) |
| 44 | disp0 display link assertion ("Failed to obtain display link mapping assertion for displayID 1") | not found | staged log, 4 lines (5408 and near) | not found (no Bergamota equivalent) |
| 45 | FBSDisplayLayoutService "continuity-display" timeout | not found | staged log, 2 lines (4292) | not found |
| 46 | CoreBrightness "No container for handle Display(id: 1)" | not found; closest is 0249 header (class name) | staged log, 3 lines (5308) | not found in Bergamota; we lack the backlight service (row 17) |

Row count: 46.

## Candidates

Ordered by how directly each one touches the symptoms. Each test is one boot, with the boot-arg or line named.

1. **No backlight service, so CoreBrightness never builds the display container and the libEDR server never starts.**
   Evidence: staged log 5308 ("No container for handle Display(id: 1)", 3 lines), log 1874 ("EDR - setup_remote_port:
   bootstrap_look_up() => unknown error code (1102)"), log 52 ("the kernel has no backlight (none)"); 0249 header 14-23;
   docs/HANDOFF-2026-10-25.md:57. Caveat: Bergamota's own final state keeps this service off because it crashed
   backboardd (0249:56; HANDOFF:57), so the test may crash backboardd.
   Test: one boot-arg-gated IOService subclass named exactly `AppleARMBacklight`, published under AppleCLCD with
   `backlight-control` = true and `IODisplayParameters` `brightness` {min 0, max 4095, value}, with no hardware writes.
   Check for the disappearance of the 1102 and "No container" lines, and for a backboardd crash.

2. **IsMainDisplay (selector 18) returns 0.**
   Evidence: staged log 726 ("selector 18 not implemented (..., 1 out)"); 0046:417-420 returns 1; 0046 header names it
   as used by CoreAnimation.
   Test: add `case 18: out[0] = 1` (one line, in the switch at 2310). Check the displayID 1 lines (log 5408).

3. **DisplayPipePlaneBaseAlignment (and external=false) not published.**
   Evidence: staged log 746 ("key : DisplayPipePlaneBaseAlignment not found"); 0046:168-169.
   Test: two `setProperty` calls in `start()` before `registerService` (around `MiniIOMobileFramebuffer.cpp:851`). Check the
   kern_CopyProperty lines and the 5408 lines. Expected effect is small; this is a cheap test.

4. **Vsync (notification type 5) enable path and timestamps.**
   Evidence: our vsync() sends ts first (matches NOTES:1172); the staged log window shows no type-5 registration and no
   selector 72 trace. That absence is not conclusive: the window is a 6-minute tail and traces are capped at 3 per selector.
   Bergamota's vsync order differs (0046:182-187) and CoreAnimation's display link depends on vsync (NOTES:485, 488).
   Test: a one-shot log in `kFBMethodNotifications` for `in[2] == 5` (no logic change) and a boot with a full-length
   log. Check whether backboardd enables type 5 at all.

5. **GetID returns 1 (Bergamota returns 0), and disp0 has no canvas.**
   Evidence: 2320-2326 against 0046:408-411; mkadt.py:288-291 (canvas on disp0). The log's "displayID 1" may be a
   match to our 1, or a mismatch. Not established.
   Test: a boot-arg that makes GetID return 0 and, separately, `canvas-width/height` on the disp0 node. Compare the 5408 lines.

6. **SwapWait answers 0 at once.**
   Evidence: 2377-2381; DISPLAY_HW:227-229 (CoreAnimation starts frame N+1 when SwapWait returns 0; 0216 changed it to Busy
   while pending); DISPLAY_HW:256 (the Busy fix). Relevance to the symptoms is indirect: it affects pacing and surface reuse.
   Test: return kIOReturnBusy while the requested swap id is newer than the last latched swap, behind a boot-arg.

7. **Power requests ignored (selector 12).**
   Evidence: 2386-2388 accepts both values; the staged log shows backboardd calling it with 1 and then 0 (traced
   twice each). Bergamota's 0079 turns the panel dark on 0 (NOTES:1081).
   Test: log the decoded value and map 0 to a black frame for one boot (0079 behaviour). If backboardd treats the panel as
   off after 0, that would explain a frozen boot overlay.

8. **GetDisplayArea (29) and GetBlock (79) answer zeros.**
   Evidence: staged log 727 ("selector 29 not implemented (structure 0 in, 8 out)"); 2418-2429 (GetBlock returns zeros except
   block 0x40). Bergamota also returns zeros for 29, so this is weak. It is the only candidate that could explain the
   `{0, 0}` widget sizes.
   Test: answer 29 with the panel rect (x, y, w, h) behind a boot-arg, and check the widget sizes.

Not chosen, and why: the mode/timing properties (rows 6-9). Bergamota does not publish them and its SpringBoard had no
mode error, and our log has no `cannot be configured` line (0 hits). The `display-scale` cause (NOTES:1157) also has no
hit in our log.

## What I could not determine

- Whether backboardd enables vsync (type 5, selector 72) in our boot. The staged log is a 6-minute tail (kernel
  timestamps 11919.6 to 12288.8 s), and selector traces are capped at 3 per selector, so early traces are missing.
- The exact display size, scale and `/product` values in our boot. They come from the identity (`identity_given.c`,
  `run.c:416-421`), and the printf line that reports them (`display %ux%u on a panel of`) is not in the captured window.
- Whether any later Bergamota hunk changes the vsync payload order (row 30). The grep found no such hunk, but the
  later patches were not all read in full.
- What the sel 9 and sel 27 IOSurface answers were on Bergamota's build (NOTES:1155 gives no return values).
- The meaning of `0x80000007` in the swap "layers set" field (bit 31 is not explained by any note we have).
- Which process creates the "Failed to obtain display link mapping assertion for displayID 1" message and what it checks.
  No Bergamota text mentions it, so it cannot be compared.
- Whether CoreAnimation in the iOS 26/27 userland matches the iOS 16/18 behaviour that Bergamota measured (QuartzCore
  22H352 for iOS 18). Bergamota's conclusions about SwapWait and the backlight service come from those builds.
- Whether Bergamota's backlight service, when enabled with the correct class name, would also stop the "No container"
  messages on iOS 26/27. Bergamota only tested it on iOS 18 and then turned it off for the crash.
- Whether the 29 IOMFB feature keys that our log reports as "not found" matter. Bergamota also lacks them and reached
  the home screen, but its SpringBoard-side symptoms were not documented well enough to rule them out.

## Status log

- 2026-12-01: research written (read only; no edits outside this file, no build, no phone, no tests). Candidates 1-8 are untested. Next step, if the orchestrator asks: pick one candidate and write a task brief for it (candidate 2 or 3 is the smallest edit).
