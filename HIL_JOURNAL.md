# Bench journal

One entry per session on the board: date and time, the image and the kernel, the gestures made, what
the serial port and the screen showed, and where the logs are.

The journal before 2026-12-11 (the tvOS route and missions M0 to M4 on the board) is in DarwinTV's
archive; what it measured is in `docs/facts.md`, with its log names.

## 2026-12-17 22:41-22:45 AST (2026-12-18 02:41-02:45Z) — night mission, lot F smoke run: the macOS 27.2.1 set

- Set `build/netboot/m27-desk-1` (W/mission-apfs/pi5/mk-pi5-set.sh): loader rebuilt with a 128 MiB payload cap
  (the payload is 75 401 320 bytes), `ramfsaddr=0x10000000`, `pciex4_reset=0`, framebuffer 1920x1080x32; prelink
  `W/usb/u1.macho` (the `m27-usb-1` kernel, patches 0001-0170, kext with `DtvUSBBlock`); boot line of `m27-usb-1`.
- Gestures: `hil setup`, `hil-deploy build/netboot/m27-desk-1`, `hil run --timeout 420 --wait-sd 0 --expect 'dtv
  usb-disk: unit 0'`, then `hil-deploy --empty`, `hil setup --uninstall`, `hil-power off --wait-sd 0`.
- UART (`logs/uart_20261217-224207.log`): network boot, `Loading 'payload.bin' … offset 0x10000000` at +13.9 s,
  `DarwinTV loader` at +41.7 s, **XNU banner of the macOS 27 kernel on the board** at +71.0 s
  (`Darwin Kernel Version 25.5.0 … xnu-12377.121.6-153-g81a0127`), `fb: 0x3f400000 1920x1080x32`; then
  `dtv pcie: no brcm,bcm2712-pcie node, off`, `dtv xhci: no pcie node, off`, `Waiting on … IOMedia … 368C57E1…`,
  `Still waiting for root device` and a dtv panic at +131.9 s.
- HDMI (`logs/screen_20261217-224207.jpg`): the kernel console, up to `debug_log_init`.
- Verdict: the loader cap, `ramfsaddr` and the HDMI framebuffer work; the ADT of the set has no PCIe node, so the
  RP1 xHCI never starts and no root can be found — whether an SSD is attached is still unknown.

## 2026-12-17 23:37-23:40 AST (2026-12-18 03:37-03:40Z) — night mission, lot F2: the set with the PCIe node

- Set `build/netboot/m27-desk-2`: ADT built with the new `--pcie-brcm` option of `tools.adt`/`tools.payload`
  (`/arm-io/pcie2`, `compatible = "brcm,bcm2712-pcie"`, values from `bcm2712.dtsi:591-638`), prelink
  `W/prelink/g1-hid1.macho` (kernel w27: patches up to 0170 + the USB HID work of the night, kext with `DtvUSBBlock`
  and `DtvUSBHID`), the recipe's line + `dtvsbcheck=1 dtvfbpid=1 dtvswapexact=2 dtvmetal_xrclamp=1`, `cpus=1`.
- Gestures: `hil setup`, `hil-deploy build/netboot/m27-desk-2`, `hil run --timeout 480 --wait-sd 0 --expect 'dtv
  usb-disk: unit 0'`, then `hil-deploy --empty`, `hil setup --uninstall`, `hil-power off --wait-sd 0`.
- UART (`logs/uart_20261217-233714.log`): `dtv pcie: pcie2 @ 0x1000120000 … (rc=1 dl=1 phy=1)`, link gen2 x4,
  endpoint `1:00.0 1de4:0001`, `RP1 SYSINFO chip_id 0x20001927`, mip0 + RP1 MSI-X (61 vectors), `dtv xhci: RP1 backend
  selected`, DWC3 xhci[0] with a device on PORTSC[3] (SuperSpeed), `NO OP command ok (DMA verified, MSI-X …)`;
  **a USB keyboard** `hid0: port 2 full-speed 045e:0745 … class 3/1/1` bound and registered as an IOHIDDevice by the
  kext; **the SSD**: `dtv msd: USB HIKVISION PSSD 1401: 250069680 blocks x 512 B (122104 MiB)`, `dtv usb-disk: unit
  0`; then `Still waiting for root device` (no volume `368C57E1-…` on it) and the root-wait panic at +144 s.
- Verdict: the RP1 USB stack works on the board (first time on darwin-pi5); the SSD is attached but does not hold the
  macOS image — writing it (`W/mission-apfs/pi5/WRITE-SSD.md`) is the author's step.

## 2026-12-18 05:47-06:27 AST (09:47-10:27Z) — the first macOS desktop on the Pi 5 (one core, root on the USB SSD)

- SSD: the HIKVISION PSSD (128 GB) written by the author from the Mac with `dd` of `apfs/ssd-27.2.1-gpu7c.img` (a clone
  of the lab base `gpu7c`: gpu6's wallpaper store and managed preferences, the night's DtvMetal plug-in, Dock prefs),
  69 258 444 800 bytes at 390 MB/s; the eject failed (macOS had mounted a volume) before the SSD was unplugged.
- Set `build/netboot/m27-desk-3`: prelink `W/prelink/g1-hq4.macho` (kernel w28: patches to 0172; kext with DtvUSBBlock,
  DtvUSBHID, the cursor plane), ADT `--pcie-brcm`, `cpus=1`, the boot line of QEMU's `m27-mu-58` (`dtvsbcheck=1
  dtvfbpid=1 dtvswapexact=2 dtvmetal_xrclamp=1 dtvfbcursor=1`, `dtvhidepath=…UserAccountUpdater,/usr/libexec/audiomxd`).
- Gestures: `hil setup`, `hil-deploy build/netboot/m27-desk-3`, `hil run --timeout 2400 --wait-sd 0 --no-stop --expect
  'Got boot device'`, `hil-screen` every 4 min (`logs/screen_desk3_tNN.jpg`).
- UART (`logs/uart_20261218-054710.log`): XNU banner +82 s, `dtv usb-disk: unit 0 … HIKVISION PSSD`, **`Got boot device
  = IOService:/IOResources/DtvUSBBlock/…/HIKVISION PSSD Media/IOGUIDPartitionScheme/Container@2/…`**, `apfs: mountroot
  called!`, the System volume mounted as root, `/sbin/launchd` at +85 s; then (guest clock) the first WindowServer exits
  early after 27 s, Dock 01:48:55, WallpaperAgent 01:49:03, KeyboardSetupAssistant 01:50:17; 0 panic. The serial console
  (115 200 baud, `launchd_log_serial=1`) lags the guest more and more as the log grows (≈ 6 min at the first
  WindowServer's spawn line, ≈ 16 min at the Dock's).
- HDMI (the `tNN` of the file names are labels, not minutes: the captures ran every ~4 min from ~1 min after the
  run's start): kernel console on `t08`; **from `t20` (16 min 28 s after the run's start) to `t40`, six byte-identical
  captures over 19 min, the same frame: a macOS desktop with a wallpaper drawn by macOS
  (a Golden Gate photograph), the Finder's menu bar with Spotlight, the Dock with 5 icons, the "Macintosh HD" label,
  the cursor, and the Keyboard Setup Assistant macOS opened for the USB keyboard** (`logs/screen_desk3_t36.jpg`).
- End of run: not disarmed — the 4-core run (`m27-desk-4`) followed at once.

## 2026-12-18 06:28-07:08 AST (10:28-11:08Z) — the same desktop on four cores

- Set `build/netboot/m27-desk-4`: `m27-desk-3` with `cpus=4 ml-timeout-lock-scale=100 ml-timeout-ticket-lock-scale=100`;
  the same SSD, booted a second time (the first login's work was already done by the one-core run).
- Gestures: `hil-deploy build/netboot/m27-desk-4`, `hil run --timeout 2400 --wait-sd 0 --no-stop --expect 'CPUs
  running'`, `hil-screen` every 4 min (`logs/screen_desk4_tNN.jpg`); end of run: `hil-deploy --empty`, `hil setup
  --uninstall`, `hil-power off --wait-sd 0`.
- UART (`logs/uart_20261218-062802.log`): `DtvCPU: 4 of 4 CPUs running` at +88 s, 0 panic; (guest clock) the first
  WindowServer keeps the session and draws (no early exit), Dock 5 min 01 s after the first WindowServer's spawn (one
  core: 8 min 55 s), Finder and WallpaperAgent within 4 s.
- HDMI: **the same desktop from `t16` (12 min 17 s after the run's start; one core: 16 min 28 s) to `t40`**, identical
  captures over 23 min — wallpaper, the Finder's menu bar with Spotlight,
  the Dock with 5 icons, "Macintosh HD", the Keyboard Setup Assistant's window (its content not drawn)
  (`logs/screen_desk4_t40.jpg`).

## 2026-12-18 09:03-09:24 AST (13:03-13:24Z) — the GPU driver DtvV3D under the macOS 27 kernel (probe)

- Set `build/netboot/m27-desk-5k`: `m27-desk-4` plus `dtvgpu=1` (the boot argument that starts DtvV3D, patches
  0069/0076-0078, compiled into kernel w28), `dtvmetal_software=1` kept because the SSD's `libdtv-air` (base gpu7c) is a
  softpipe-only build; `cpus=4`. Same SSD (gpu7c).
- Gestures: `hil setup`, `hil-deploy build/netboot/m27-desk-5k`, `hil run --timeout 1200 --wait-sd 0 --no-stop --expect
  'dtv gpu: ready'`, `hil-screen`; end of run: `hil-deploy --empty`, `hil setup --uninstall`, `hil-power off --wait-sd 0`.
- UART (`logs/uart_20261218-090359.log`): `dtv gpu: pm grafx=0x0000706d … (already on)`, `clock v3d … rate=500000000 Hz
  measured=1150014720 Hz`, `sms ready`, `v3d ver 71 … mmu_dbg=0x20804664 (pa=36 va=36)`, `mmu pt=… (4 KiB pages)`,
  **`dtv gpu: ready`**, `irq mode (hub INTID 282, core INTID 281)`, `fb BO handle=1 gpu=0x00101000 phys=0x3f400000
  1920x1080 stride=7680`; `DtvCPU: 4 of 4 CPUs running`; 0 panic, 0 MMU violation.
- HDMI at the end: the same desktop as `m27-desk-4` (`logs/screen_desk5k_end.jpg`).

## 2026-12-18 09:40-10:20 AST (13:40-14:20Z) — WindowServer on the V3D: the first macOS boot with the GPU

- SSD rewritten by the author with `apfs/ssd-27.2.1-gpu9.img` (base gpu9: `libdtv-air` built by
  `scripts/build-mesa.sh --macos-guest-v3d`, Mesa v3d + softpipe), 69 258 444 800 bytes at 403 MB/s, ejected cleanly.
- Set `build/netboot/m27-desk-5`: prelink `g1-hq4` (w28), `cpus=4`, `dtvgpu=1`, **no** `dtvmetal_software`, otherwise the
  `m27-desk-4` line.
- Gestures: `hil setup`, `hil-deploy build/netboot/m27-desk-5`, `hil run --timeout 2400 --wait-sd 0 --no-stop --expect
  'the compiler library'`, `hil-screen` every 4 min (`logs/screen_desk5_tNN.jpg`); end of run: `hil-deploy --empty`,
  `hil setup --uninstall`, `hil-power off --wait-sd 0`.
- UART (`logs/uart_20261218-094012.log`): `4 of 4 CPUs running`, `dtv gpu: ready`, the root on the SSD,
  **`dtvmetal[WindowServer 102]: the compiler library V3D 7.1.10.2`** at +166 s (no softpipe fallback); then from +395 s
  ten `dtv gpu: mmu violation hub_sts=0x00000010 client=L2T (0x2N) addr=0x6635xxxx …` (texture reads of unmapped GPU
  addresses), `dtv gpu: import of surface N by WindowServer refused: no such surface` (DtvV3D's import knows the tvOS
  route's surfaces, not Apple's IOSurfaces), and at +753 s WindowServer[102] died of SIGSEGV at pc 0x0 while creating
  a CoreAnimation pipeline (`com.apple.coreanimation.PBGRABsov_TimgXcn_I…`); WindowServer[1293] respawned on V3D too;
  Dock spawned; 0 kernel panic.
- HDMI: kernel console on `t08`, then **an all-black frame from `t12` to `t40`**: no desktop.
- Verdict: the GPU path opens (WindowServer runs on V3D 7.1.10.2 under the macOS kernel), but rendering faults; three
  defects to fix (the NULL callback in the v3d path, the unmapped texture addresses, the IOSurface import).

## 2026-12-18 11:02-11:27 AST (15:02-15:27Z) — V3D step 2's kernel fixes by netboot (w29)

- Set `build/netboot/m27-desk-6`: prelink `W/prelink/g1-hq5.macho` (kernel w29: a faulted job waited for at most
  500 ms, a GPU reset after a job the GPU did not finish, each MMU violation placed in a BO, Apple IOSurface imports
  refused cleanly), `cpus=4`, `dtvgpu=1`, `dtvmetal_stderr=1`; SSD unchanged (gpu9: the library without the compute guard).
- Gestures: `hil setup`, `hil-deploy build/netboot/m27-desk-6`, `hil run --timeout 1500 --wait-sd 0 --no-stop --expect
  'the compiler library'`, `hil-screen` at the end; end of run: `hil-deploy --empty`, `hil setup --uninstall`, `hil-power
  off --wait-sd 0`.
- UART (`logs/uart_20261218-110212.log`): WindowServer on `V3D 7.1.10.2`; 32 imports refused with
  `kIOReturnUnsupported` (the surface copied); 19 MMU violations, each attributed: `violation at 0x6596ba00 … in no BO,
  nor in the last 7 freed: the nearest below is BO 19 ending at 0x0152c000` (also 0xe8722300, 0x67688800, 0x67689d00):
  addresses far beyond every live BO; 0 render timeout, 0 reset needed; WindowServer[168] SIGSEGV at +605 s (the compute
  hook, fixed only in the gpu10 library); 0 panic. HDMI: black at the end.

## 2026-12-18 12:29 AST (16:29Z) — V3D step 3: the gpu11 SSD and the txf clamp

- SSD rewritten by the author with `apfs/ssd-27.2.1-gpu11.img` (base gpu11: the library with the compute guard, the
  import short cut and the opt-in txf clamp), 69 258 444 800 bytes at 412 MB/s, ejected cleanly.
- Set `build/netboot/m27-desk-7c`: prelink `g1-hq5` (w29), `cpus=4`, `dtvgpu=1`, `dtvmetal_stderr=1`,
  `dtvmetal_txfclamp=1`; `hil run --timeout 1800 --wait-sd 0 --no-stop --expect 'the compiler library'`, `hil-screen`
  every 4 min (`logs/screen_desk7c_tNN.jpg`).
- UART (`logs/uart_20261218-122916.log`): `dtvmetal[WindowServer 102]: the compiler library V3D 7.1.10.2`, no softpipe
  fallback, **one WindowServer for the whole run** (no crash, no respawn: 9 compute dispatches refused by the guard);
  WindowServer to Dock 4 min 04 s (softpipe on four cores: 5 min 01 s); still 91 MMU violations at the same addresses
  (`violation at 0x6596ba00 … in no BO, nor in the last 11 freed`): the txf clamp does not remove them; 0 panic.
- HDMI: **from `t16` to `t32` the macOS desktop rendered on the V3D**: wallpaper, the Finder's menu bar with Spotlight,
  the Dock with 5 icons, "Macintosh HD", and the Keyboard Setup Assistant drawn whole (`logs/screen_desk7c_t32.jpg`).

## 2026-12-18 13:01-13:31 AST (17:01-17:31Z) — the V3D desktop again, without the txf clamp (control)

- Set `build/netboot/m27-desk-7`: `m27-desk-7c` without `dtvmetal_txfclamp=1`; same SSD (gpu11), second V3D boot of it.
- UART (`logs/uart_20261218-130105.log`): WindowServer on `V3D 7.1.10.2`, no softpipe fallback, no WindowServer crash
  (7 compute dispatches refused by the guard), **118 MMU violations** (with the clamp: 91) at addresses far beyond every
  BO: the txf clamp is not the cause; 0 panic.
- HDMI: **the same V3D-rendered desktop from `t16` to `t32`** (`logs/screen_desk7_t32.jpg`): reproduced on a second
  boot. End of run: `hil-deploy --empty`, `hil setup --uninstall`, `hil-power off --wait-sd 0`.

## 2026-12-18 14:32-15:03 AST (18:32-19:03Z) — compute (CSD) on the V3D for WindowServer; the HDMI capture lost

- SSD rewritten by the author with `apfs/ssd-27.2.1-gpu12.img` (base gpu12: Mesa patch 0011 after ProjectMalum's 0003,
  stand-in textures and samplers, SUBMIT_CSD in dtvdrm), 69 258 444 800 bytes at 413 MB/s; unplugged before the
  forced unmount and eject had run.
- Set `build/netboot/m27-desk-8`: prelink `g1-hq6` (kernel w30, patch 0174), `cpus=4`, `dtvgpu=1`, `dtvgpu_csd=1`,
  `dtvmetal_stderr=1`; `hil run --timeout 1800 --wait-sd 0 --no-stop --expect 'the compiler library'`, `hil-screen`
  every 4 min; end of run: `hil-deploy --empty`, `hil setup --uninstall`, `hil-power off --wait-sd 0`.
- UART (`logs/uart_20261218-143257.log`): `dtv gpu: csd on (dtvgpu_csd=1) …`, **6 `csd job` lines, 0 CSD timeout, 0
  `client=CSD` fault, 0 refused dispatch** (WindowServer's compute now runs on the V3D); WindowServer on `V3D 7.1.10.2`,
  no fallback, no crash; 0 stand-in needed; **141 MMU violations** (client L2T, same addresses as before): Mesa patch
  0011 and the stand-ins do not remove them; 0 panic. The firmware saw `HDMI1/2 hotplug 1` and set the 1920x1080
  framebuffer as before.
- HDMI: **the PiKVM showed `< NO LIVE VIDEO >` from `t04` to `t32`** — the capture side had no input during the whole
  run (the previous run had a signal); the screen of this boot is unknown.

## 2026-12-18 16:29-16:53 AST (20:29-20:53Z) — the V3D desktop with compute (CSD): the window's text drawn, the wallpaper black

- The HDMI capture of the previous run: the PiKVM's USB capture stick (`345f:2130 UltraSemi USB2 Video`) had dropped off
  its USB bus at 18:32Z (`error -71`, `unable to enumerate USB device`, no `/dev/kvmd-video`, streamer source
  `online: false`): that is the `< NO LIVE VIDEO >` of `m27-desk-8`. Reseating the HDMI cable and the stick did not bring
  it back; it enumerated again after the PiKVM restarted (~20:35Z), which also ended this run's UART capture.
  `hil-screen` called the placard a signal; it now reads the streamer state and says the capture has no input.
- Set `build/netboot/m27-desk-8` again, SSD unchanged (gpu12); `hil run --timeout 1800 --wait-sd 0 --no-stop --expect
  'the compiler library'` (`logs/uart_20261218-162912.log`, the expected line seen before the PiKVM restart), then the
  console again without a power cycle, `hil-uart --timeout 1320 --no-stop` (`logs/uart_20261218-163725.log`).
- UART: `csd on`; **8 `csd job` lines by WindowServer, in pairs: 15x1x1 then 9x1x1 workgroups of 16 invocations**
  (`cfg3 0x00000110`), 450-600 us each, 0 MMU violation in them; 130 MMU violations elsewhere (client L2T, as before);
  no WindowServer crash (SettingsImportEx, mobileactivation and apsd crash, as in earlier boots); 0 panic.
- HDMI: **from 20:40:54Z to 20:52:56Z the same frame, pixel for pixel, over 4 captures** (`logs/screen_desk8b_m11.jpg`
  to `m23`): the Finder's menu bar with Spotlight, "Macintosh HD", the Dock with 5 icons, and **the Keyboard Setup
  Assistant with its text** (blank in `m27-desk-7`), window corners cut black as before — but **the wallpaper is black**
  (drawn in `m27-desk-7`).

## 2026-12-18 16:53-17:20 AST (20:53-21:20Z) — A/B without CSD: the wallpaper comes back, the text goes

- Set `build/netboot/m27-desk-8n`: `m27-desk-8` without `dtvgpu_csd=1` (the boot lines differ by that word only); same
  SSD (gpu12); `hil run --timeout 1500 --wait-sd 0 --no-stop --expect 'the compiler library'`, `hil-screen` every 4 min.
- UART (`logs/uart_20261218-165351.log`): no `csd on`, 7 compute dispatches refused by the guard (`runs no compute`),
  83 MMU violations, no WindowServer crash, 0 panic. The readback `blit 5: from texture 240x135 format 125` (an
  RGBA32Float texture, 1920x1080 / 8, copied to a buffer) appears in both boots.
- HDMI: from `t16` to `t24` the same frame, **identical to `m27-desk-7`'s `t16` (0.001 % of pixels differ)**: wallpaper
  drawn, Keyboard Setup Assistant blank.
- So Mesa patch 0011 and the stand-ins change nothing on screen; turning compute on changes what WindowServer draws: the
  window's text appears and the wallpaper turns black. The compute passes complete without a fault, but their output is
  wrong on the V3D. 16 invocations x 15 = 240 and x 9 = 144 suggest one invocation per column, then per row, of the
  240x135 image (inferred, not read from the shaders). End of run: `hil-deploy --empty`, `hil setup --uninstall`,
  `hil-power off --wait-sd 0`.

## 2026-12-18 21:24-21:47 AST (2026-12-19 01:24-01:47Z) — the compute trace on the V3D: only channel 0 is written

- SSD rewritten by the author with `apfs/ssd-27.2.1-gpu13.img` (gpu12 + the Metal plug-in with `dtvmetal_ctrace` and the
  library with `RWA_PRINT_CS`, commit 0da3093). Set `build/netboot/m27-desk-9`: `m27-desk-8` plus `dtvmetal_ctrace=64
  dtvmetal_ctrace_dump=1 dtvmetal_v3d_debug=cs` (the boot lines differ by those three words).
- The first `hil run` (21:24) powered nothing: the Kasa plug was unreachable (`No route to host`) for about a minute,
  then answered ping again. Retried at 21:25: `hil run --timeout 1800 --wait-sd 0 --no-stop --expect 'the compiler
  library'` (`logs/uart_20261218-212546.log`). The bench was disarmed at 21:47, before the end of the capture, once
  the trace and two identical captures were in.
- UART: `csd on`; one WindowServer (102) on `V3D 7.1.10.2` from +163 s, never exited; 0 panic; 59 MMU violations
  (client L2T, outside the CSD jobs, as before). **8 traced dispatches, 4 pairs of `sum_rgba_columns` (15x1x1 groups of
  16) then `sum_rgba_rows` (9x1x1 groups of 16)**, all `rc 0`, the 8 `csd job` lines 437-581 us with 0 violations.
  Bindings: `buf[0]` 12 bytes (words 0, 0, `0x008700f0`: 240 and 135), `tex[0]` the source (RGBA8Unorm 240x135, then
  the RGBA32Float result of the first pass), `tex[1]` the RGBA32Float 240x135 destination, a sampler at 0.
- **What they write**: the source is uniform (0.176, 0.176, 0.196, 1); after `sum_rgba_columns` channel 0 runs from
  0.1765 to 23.83 (0.1765 x 135) and **channels 1-3 are 0**; after `sum_rgba_rows` channel 0 reaches 5719 (23.83 x 240),
  channels 1-3 still 0. Under softpipe (QEMU `m27-mu-66`, 160x100) the same kernels sum all four channels (alpha up to
  16000 = 160 x 100).
- **Why** (the compiler dump of `V3D_DEBUG=cs`): our frontend's `image_store` carries `format=none` (Metal's
  `texture2d<float, access::write>` names no format); Mesa's v3d has `image_store_formatted = false`, and
  `v3d71_nir_lower_image_store` trims the stored vector to `util_format_get_nr_components(format)` components, one for
  `PIPE_FORMAT_NONE` (its assert is compiled out). The VIR has one `mov tmud` per store, the red sum alone; the other
  three sums are dead code. softpipe stores without a format (`image_store_formatted = true`).
- HDMI: `logs/screen_desk9_t20.jpg` and `t30`, identical pixel for pixel: **the wallpaper drawn**, the menu bar with
  Spotlight (no clock), "Macintosh HD", the Dock with 5 icons, the Keyboard Setup Assistant blank. With the same
  `dtvgpu_csd=1`, `m27-desk-8` had the text and a black wallpaper; here the first two dispatches took 8.1 s and 19.9 s
  (the compiler dump and the trace's reads), so what WindowServer draws depends on more than the compute output. Not
  settled. The texel dumps are on the SSD (`/private/var/tmp/dtvmetal-ctrace`), to be harvested when it is next on the
  Mac. End of run: `hil-deploy --empty`, `hil setup --uninstall`, `hil-power off --wait-sd 0`.

## 2026-12-18 22:35-23:24 AST (2026-12-19 02:35-03:24Z) — the compute output right on the V3D; the picture depends on the boot's rank

- SSD rewritten by the author with `apfs/ssd-27.2.1-gpu14.img` (gpu13 + the library that gives a compute state's image
  stores the bound image's format, commit e5c9553). Three boots of it, `hil run --wait-sd 0 --no-stop`, each stopped
  once its desktop was stable on HDMI:
  1. `m27-desk-10` (`m27-desk-8` plus `dtvmetal_ctrace=64`), `logs/uart_20261218-223516.log`;
  2. `m27-desk-10q` (`m27-desk-8`'s boot line exactly), `logs/uart_20261218-225745.log`;
  3. `m27-desk-10` again, `logs/uart_20261218-231034.log`.
- **All four channels are written**, in both traced boots: from the uniform (0.176, 0.176, 0.196, 1),
  `sum_rgba_columns` reaches 23.83, 23.83, 26.47 and 135 (135 rows), `sum_rgba_rows` 5719, 5719, 6352 and 32400
  (240 x 135). Every dispatch `rc 0`; the six CSD jobs of the first boot have 0 MMU violation. Without the compiler dump
  the first dispatch takes 21 ms (8.1 s in `m27-desk-9`). 0 panic in the three boots; 191, 151 and 196 MMU violations
  outside the CSD jobs.
- HDMI, two pictures, each stable over two or three captures a minute apart:
  - boot 1 (`logs/screen_desk10_02.jpg`): the wallpaper, the Keyboard Setup Assistant blank;
  - boots 2 and 3 (`logs/screen_desk10q_03.jpg`, `screen_desk10b_04.jpg`, 0.07 % of pixels apart): the wallpaper black,
    the assistant with its text, as `m27-desk-8` (0.02 % from boot 2).
- **The trace does not decide which, the boot's rank does**: boots 1 and 3 are the same set on the same SSD. The first
  boot of a freshly written SSD (WindowServer is pid 102: `m27-desk-9`, boot 1) has the wallpaper; later ones (pid
  163-168: `m27-desk-8`, boots 2 and 3) do not. `m27-desk-8n`, a later boot too (pid 161) but without CSD, had it: with
  the compute refused the later boots draw the wallpaper, on that one run.
- **The black wallpaper is not the kernels' output.** In boot 3 the source of all four pairs is the same uniform grey;
  in boot 1 the third pair's source is the photograph. On a later boot the photograph never reaches the 240x135 image
  the kernels read. Why is not known.
- This corrects the entry of 20:53Z, which blamed the wrong compute output for the black wallpaper: that output was
  wrong, and fixing it changes nothing on screen. End of run: `hil-deploy --empty`, `hil setup --uninstall`,
  `hil-power off --wait-sd 0`, no reader left on the serial port.

## 2026-12-18 23:30 AST (2026-12-19 03:30Z) — macOS's own log of the V3D boots: the wallpaper is a video, and it is delivered

No boot: the unified logs of two SSDs read on the Mac (gpu14: the three boots of the entry above; gpu12: the first
boot of `m27-desk-8`, its second, and `m27-desk-8n`), with the UART logs of eight V3D boots.

- The wallpaper is an **Aerials video still**: `WallpaperAerialsExtension` opens a `VideoPlayer`, waits for its layer,
  says "Player layer has become available. Setting it as the wallpaper", and saves a snapshot for the next runs (a
  1920x1080 BMP in the container of `com.apple.wallpaper.agent`; gpu14's holds the photograph, not black).
- **In the second boot of `m27-desk-8` (black wallpaper, stable 12 min) the player becomes ready and its layer is set
  as the wallpaper**, 17 s after the agent's start, as in the boots that show it. So the photograph is lost between that
  layer and the screen, in what WindowServer draws, not in the wallpaper agent. The logs of boots 2 and 3 of gpu14 end
  before this step (the power was cut 2 to 3 min after the desktop) and say nothing of it.
- Ruled out as markers of the black boots: every message of the `com.apple.wallpaper` subsystem (the only three that
  seemed to separate the boots differ by the mark of a slow operation), the pipelines CoreAnimation builds
  (`PBGRABdin_TimgXcn_Isrc`, seen in the black boots, is also in `m27-desk-7c`, `8n` and `9`), and the 249 distinct
  messages of our plug-in: none is in every black boot and no drawn one.
- `dtvmetal_bisect` cannot decide it as it is: it skips each group of pipelines for 5 s, once, and a still desktop
  redraws too little. What is missing is a trace of the draws into the screen's surface with the textures they sample.

## 2026-12-19 06:58-07:33 AST (10:58-11:33Z) — the wallpaper and the assistant's text together; the boot's rank decides nothing

- Meant to be the first draw trace on the Pi. The SSD had not been rewritten: its container starts at transaction 2564
  (`nx_mount: disk1 checkpoint search`), after the 2221 of gpu14's third boot, where the image of gpu16 is at 920, and
  no `dtrace` line came out. So these are **the fourth and fifth boots of gpu14**, with `m27-desk-8`'s boot line (its
  plug-in does not know `dtvmetal_dtrace`): `build/netboot/m27-desk-11` twice, `hil run --wait-sd 0 --no-stop`.
  1. `logs/uart_20261219-065824.log`: the volume clean (mounted and ejected on the Mac since the last boot),
     WindowServer pid 162. Stopped by hand at 07:17 once the screen was stable.
  2. `logs/uart_20261219-071759.log`: the volume `reloading after unclean unmount` (the power cut of boot 4).
- HDMI:
  - boot 4 (`logs/screen_desk11a_04.jpg`, three captures without a differing pixel): the wallpaper, the assistant blank;
    0.06 % of pixels from gpu14's first boot;
  - boot 5 (`logs/screen_desk11b_02.jpg`, the same to the pixel four times over three minutes): **the wallpaper and the Keyboard Setup Assistant with its text, together for
    the first time on the V3D**; 78 % of the pixels lit; the assistant's window has no pixel apart from the black boots'.
- **This refutes the entry of 02:35Z**: « the boot's rank does » is wrong. Boots 4 and 5 have CSD and a WindowServer of
  pid 16x, and both draw the wallpaper. A clean volume does not decide either: boots 2 and 3 were unclean and black,
  boot 5 is unclean and drawn.
- So the same SSD and the same set give different pictures. With CSD, on the seven boots whose screen was seen: the
  wallpaper in four (`m27-desk-9`, gpu14's 1, 4 and 5), the text in four (`m27-desk-8`, gpu14's 2, 3 and 5), both in
  one. That points to a race which each of the two can lose on its own (inferred, not traced). A copy of a surface
  taken before its owner had filled it, and that no later draw takes again, would do that to both; the draw trace is
  what can show it.
- 6 to 8 CSD jobs a boot; 190 and 171 MMU violations, as before; 0 panic. Stopped by hand once the screen was
  stable. End of run: `hil-power off --wait-sd 0`, `hil-deploy --empty`, `hil setup --uninstall`, no reader left on the
  serial port.

## 2026-12-19 10:43-11:19 AST (14:43-15:19Z) — the black wallpaper is the generic pipeline's vertex stage; the desktop in 4 minutes

Three boots of gpu17 (the plug-in with the draw trace; its container starts at transaction 978), `hil run --wait-sd 0
--no-stop`, each stopped by hand once the screen was stable.

| Boot | Set | Screen | Wallpaper | Assistant | Desktop after power-on |
|---|---|---|---|---|---|
| `uart_20261219-104354` | `m27-desk-11` (trace, `dtvmetal_generic=1`) | `screen_desk11t1_12.jpg` | black | blank | about 11 min |
| `uart_20261219-105843` | `m27-desk-11` again | `screen_desk11t2_11.jpg` | black | blank | about 11 min |
| `uart_20261219-111215` | `m27-desk-12` (the same with `dtvmetal_generic=2`) | `screen_desk12t1_05.jpg` | **drawn** | title, no body | **under 4 min** |

- **No copy was stale** in the first boot: the trace's timer, which no line limit stops, printed no `STALE` line; in the
  second it printed one, for a 512x512 surface that is almost black on both sides. The hypothesis of the entry above is
  not what loses the wallpaper. The console stops at 300 trace lines, before the photograph; the files on the SSD hold
  the rest and are not read yet.
- **Every MMU violation the trace could place follows a draw of `PBGRA_Xgc`**, CoreAnimation's generic pipeline, which it
  draws with while a configuration's own pipeline is being made. The first one is at the same address, `0x66359a00`, in
  both boots (and in `m27-desk-5`): a valid buffer plus a wild offset, 0x700 further at each draw.
- The cause, read in the command lists of a dry run (Mesa's v3d built for the Mac over a fake kernel): its vertex stage,
  `fixed_vert_lph_gen`, takes its corners out of a buffer by `[[vertex_id]]`, and the shader record said that no stage
  reads the vertex number. Nothing on our path names the system values a stage reads, which v3d goes by; and the quad's
  placeholder attribute kept v3d from feeding the vertex shader one value (GFXH-930, GFXH-1602). The other pipelines of
  the desktop fetch attributes and are not touched. Project Malum had met both (`f2e64b4`, `ffacb84`).
- **`m27-desk-12` confirms it on the board**: the generic fragment shader replaced by one that draws nothing, 32
  violations remain, so they are the vertex stage's. A layer whose last draw is the generic pipeline's is lost, which
  is why the result changed from boot to boot (inferred: it depends on when each configuration's pipeline is ready).
- **The same pipeline is the wait**: its fragment shader (38,593 instructions, 180 loops, 105 spills) was compiled twice
  a boot, 195 + 209 s in the first and 200 + 206 s in the second, with WindowServer's main thread waiting. Without it the
  longest command buffer took 3.4 s.
- Fixed in the tree and in the image gpu18, **not run on the board yet**: the two vertex faults, the compiler (Mesa
  patches 0013 and 0014: 38 s to 2.3 s for that shader on the Mac), one write-back per surface and command buffer.
- End of run: `hil-power off --wait-sd 0`, `hil-deploy --empty`, `hil setup --uninstall`.

The files of the trace, read on the Mac afterwards (`ssd-gpu17-desk11.harvest`), agree: in the two black boots the
photograph (3840x2160) is drawn at full size by the generic pipeline alone, 5 and 17 times; the specialised one only
paints bands of 23 to 33 pixels of it, in the second.

## 2026-12-19 11:55-12:26 AST (15:55-16:26Z) — gpu18: no MMU violation, the wallpaper at each boot; the generic shader blends nothing

Boots of gpu18 (its container starts at transaction 987), boot line of `m27-desk-8`, kernel w30, `hil run --wait-sd 0
--no-stop`, stopped by hand once the screen was stable.

| Boot | Set | Violations | Screen |
|---|---|---|---|
| `uart_20261219-115549` | `m27-desk-13` | 0 | `screen_desk13b1_06.jpg`: the wallpaper; the assistant's text, title bar and corners are black boxes |
| `uart_20261219-120449` | `m27-desk-13` | - | kernel panic at +83 s |
| `uart_20261219-120706` | `m27-desk-13` | 0 | `screen_desk13b3_05.jpg`: 1,112 pixels from the first, all in the title bar |
| `uart_20261219-121425` | `m27-desk-13a` (`dtvmetal_async=2`) | - | the same panic at +84 s |
| `uart_20261219-121925` | `m27-desk-13a` | 0 | `screen_desk13a2_05.jpg`: the wallpaper, more black around the window |

- **The vertex fix holds on the board**: 0 violation in three boots, where each V3D boot had 10 to 204, and the wallpaper
  in all three. The desktop is no longer a matter of chance: two boots give the same picture.
- The generic shader compiles in 15 to 19 s, against 195 to 209 s (`took N ms`), and the desktop comes 4 to 5 minutes
  after power-on, against 11.
- **The black boxes are what the generic shader draws now that it draws in the right place.** It blends in the shader, and
  CoreAnimation tells it that the framebuffer cannot be read (`fc_framebuffer_fetch` false), so it returns NaN. Apple's
  own GPU, on the Mac, does the same from the same constants. With the constant true, its pixels are those of the
  specialised pipeline with the hardware's blend. The band under the menu bar is of the same kind (`fc_blend_function`
  0x1a), and Apple's GPU draws it black too without the fetch.
- Comparing with Apple's GPU also found that our translator lost a half that goes through a vector, a copy or a select
  (`widen_16bit`): the generic vertex stage handed over a colour of 0. With both fixed, six configurations of the generic
  shader and the four that blend in a specialised one are within 0.001 of Apple's GPU. Of the 35 whole configurations of
  a boot, 30 are too as CoreAnimation gives them. The five others read the framebuffer as well, two to blend and three
  because their image is what they draw over (`fc_image_function0` 0x2a); with the fetch, all 35 match
  (`mission-apfs/reports/apple-oracle`).
- **The panic**: `Kernel data abort`, `far` 0, in `cpu_signal_internal()` from `thread_invoke()`. The boot CPU signals a
  core that runs already, and has no `IOCPU` itself yet: the cores register in any order. Two boots of eight that day,
  none in the logs of the day before. Patch 0175.
- The Dock's icons have a fault of their own, in every boot: the brightest colours turn black or white. Open.

## 2026-12-19 12:27-12:47 AST (16:27-16:47Z) — the start of the cores: ten short boots without the panic (kernel w31)

`build/netboot/m27-desk-14`: the boot line of `m27-desk-13`, prelink `g1-hq7` (kernel w31 = w30 + patch 0175). Ten times
`hil run --wait-sd 0 --stop-on 'DtvCPU: [0-9] of 4 CPUs running'`, the power cut after each; the SSD was still gpu18's.

- **Ten of ten reach `DtvCPU: 4 of 4 CPUs running`, without a panic** (`uart_20261219-122707` to `-124057`). Two boots of
  eight had died there with w30; at that rate, ten in a row without one would be 6 % of luck.
- The secondaries ask for their `CPU_ON` in three different orders over the ten (1 3 2, 1 2 3, 2 1 3), so the order the
  cores register in does change from boot to boot.
- End of run: `hil-power off --wait-sd 0`, `hil-deploy --empty`, `hil setup --uninstall`.

## 2026-12-19 13:27-14:08 AST (17:27-18:08Z) — a whole desktop, the keyboard, and two images a second (gpu19, kernel w31)

Set `m27-desk-14` (prelink `g1-hq7`), one boot of 40 minutes (`logs/uart_20261219-132749.log`, then `-135255.log`). SSD:
the author wrote `ssd-27.2.1-gpu19.img`; the plug-in and the library on it have the lab's hashes. gpu19 = gpu18 + the
framebuffer fetch of CoreAnimation's fragment shaders, halves that stay halves, one variant of the generic shader for each
configuration.

- **The desktop is whole** (`logs/screen_desk14b1_05.jpg`): the wallpaper, the assistant's text, title bar and round
  corners, shadows, the Dock's glass and its icons, no black band under the menu bar. 0 MMU violation, 0 panic, 0 GPU
  timeout in 40 minutes. Pixel for pixel the same from 13:33 to 13:38, when the author took the keyboard: the ten
  minutes asked for were not tried.
- The generic shader was never used whole: 62 variants of 33 to 45 ms, 2.1 s in all, where it took 15 to 19 s twice.
- **The keyboard works**: the author opened Spotlight with Cmd-Space (`screen_desk14b1_kbd1.jpg`), searched
  (`_kbd5.jpg`), and opened System Settings on General > About (`_kbd6.jpg`), with a `045e:0745` wireless keyboard. Its
  mouse is not seen: our xHCI core binds the first HID interface of a device, and the mouse is the second.
- **Two images a second**, four at most, over the 30 seconds in which 1 % of the screen or more changed while Spotlight and
  System Settings were used (changed images counted in the PiKVM's HDMI stream, with its own times). Spotlight was
  indexing the disk meanwhile.
- **Why**: some 250 GPU jobs an image, 390 with System Settings open, each a load and a store of the whole target. The
  library sets the framebuffer for each draw and v3d then makes a job of each. Mesa patch 0015, not on the board yet.
- WindowServer goes on drawing when nothing changes on the screen: 1,200 swaps and 473,000 jobs in the last 15 minutes,
  1.4 swaps and 520 jobs a second. Open.
- The times of the UART log do not date an event: its lines come late, by a delay that varies by more than a minute
  within the boot (launchd's own times beside them). Frame rates are not to be read from it.
- Still wrong: the « Macintosh HD » icon's image, the clock and Control Center, the Dock's brightest colours (the Finder's
  blue is a flat cyan, the Notes' yellow band is white); seen for the first time: Voice Memos' icon in Spotlight is
  coloured noise, System Settings' sidebar has no icons.
- End of run: the power cut at 14:08 for the SSD; the bench left armed for the next boots.

## 2026-12-19 14:14-14:40 AST (18:14-18:40Z) — one GPU job a target, and the mouse (gpu20, kernels w32 and w33)

SSD: the author wrote `ssd-27.2.1-gpu20.img` (gpu19 + Mesa patches 0015 and 0016, `dtvmetal_stats`); the files on it have
the lab's hashes. Frame rates are changed images counted in the PiKVM's HDMI stream, with its own times.

- **`m27-desk-15`** (prelink `g1-hq8`, kernel w32 = w31 + patch 0176, `logs/uart_20261219-141453.log`): the desktop
  comes 4 min 25 s after power-on and is gpu19's to the pixel, the cursor apart (93 pixels). 0 violation, 0 panic, no job
  refused for its binning memory. During an animation, 33 command buffers in 2.00 s: 241 draws in 132 jobs, 21 ms a
  buffer, of which the GPU 7.8 and the copy to the surface 10.9.
- **`m27-desk-16`** (prelink `g1-hq9`, kernel w33 = w32 + patch 0177, `logs/uart_20261219-142222.log`): **the mouse of the
  wireless receiver works**: `hid1` interface 1 class 3/1/2 and `hid2` interface 2 class 3/0/0 are bound beside the
  keyboard, and macOS attaches a pointer driver to the mouse. The author opened TextEdit and dragged its window
  (`logs/screen_desk16b1_mouse.jpg`). 0 violation, 0 panic.
- **The frame rate while windows are dragged: 7 images a second at the median, 18 at most** (the 21 seconds after 14:36
  in which 1 % of the screen or more changed), where gpu19 had 2 and 4 with Spotlight and System Settings. The two
  sessions did not do the same things.
- A plain buffer (9 draws) is 13 ms: the copy to the surface 9, the GPU 2.3. Some 9 of them a second all the same: the
  rest of the frame's time is outside the drawing. Buffers with glass effects take 40 to 75 ms of processor time that
  no counter names yet.
- The plug-in prints a line for each `supportsFamily: 0`, several a frame: 4,746 in ten minutes. Being removed.

## 2026-12-19 14:40 AST (18:40Z) — what the screen costs, and ten minutes untouched (gpu20, kernel w33, `dtvfbcost=2`)

`m27-desk-17`, prelink `g1-hq10` = kernel w33 + our kext with `dtvfbcost=N` (`logs/uart_20261219-144057.log`).

- **A present holds its swap 27 ms**: 10 ms to copy the 8 MB of the surface into the console frame, then a 16 ms timer
  armed after the copy. The map of the surface, its release and the sampled pixels are 0.3 ms together. Then 60 to 69 ms
  to the next frame, of which the drawing 21 to 33. The timer now counts from the take of the swap (`g1-hq11`, next boot).
- macOS came back as the author had left it: TextEdit reopened, and the Keyboard Setup Assistant did not.
- **Ten minutes untouched**: from 14:46:49 to 14:56:56, 14 captures, not a pixel of difference; 0 violation, 0 panic
  (`logs/screen_desk17b1_04.jpg` and `_hold01` to `_hold11`).

## 2026-12-19 14:58-15:21 AST (18:58-19:21Z) — the retire period, and commits that do not wait for the GPU (gpu20, kernel w33)

Nobody touched the keyboard or the mouse in these two boots: what is compared is the login's animation, the same 2 draws a
command buffer each time. The figures are the guest's own (`dtvmetal_stats=2`, `dtvfbcost=2`), at the busiest 2 seconds.

| Boot | Prelink | Arguments | Command buffers a second | Presents a second | Swap held |
|---|---|---|---|---|---|
| `m27-desk-17` (`uart_20261219-144057`) | `g1-hq10` | | 11.2 | 11.3 | 27.9 ms |
| `m27-desk-18` (`uart_20261219-145814`) | `g1-hq11` | | 15.2 | 19.0 | 17.5 ms |
| `m27-desk-18a` (`uart_20261219-151504`) | `g1-hq11` | `dtvmetal_async=2` | 23.1 | 23.2 | 17.9 ms |

- The timer that paces WindowServer now counts from the take of the swap: 17.5 to 19.4 ms held instead of 27.
- **`dtvmetal_async=2`** (a commit returns at once, the work is done by a thread of ours): half as many images again, and the
  same desktop to the pixel. 0 violation, 0 panic, 0 GPU timeout in the three boots. Not tried with windows dragged yet.
- The desktop is there 3 min 50 s after power-on (`m27-desk-18`), where gpu19 took 4 min 25 s and more.

## 2026-12-19 15:39-16:33 AST (19:39-20:33Z) — the board's own devices: the clock, the fan, the power button, the Wi-Fi chip (gpu20)

| Boot | Prelink | Arguments added | Result |
|---|---|---|---|
| `m27-hw-1` (two boots) | `g1-hw1`, kernel w34 | `dtvrtc=1`, `dtvmetal_async=2` | the desktop; the clock reads 77-78 s since power-on, battery 0 mV |
| `m27-hw-2` (`uart_20261219-160121`) | `g1-hw2`, w34 | `dtvrtc=1 dtvfan=1 dtvbutton=1`, `dtvmetal_async=2` | **WindowServer died** 27 s after the login, then a black screen |
| `m27-hw-2s` (`uart_20261219-161413`) | `g1-hw2` | the same without async | **kernel panic** at 84 s |
| `m27-hw-2s` again (`uart_20261219-161936`) | `g1-hw2` | the same | the desktop, 0 panic, 0 violation (`logs/screen_hw2t_desk.jpg`) |
| `m27-hw-3` (`uart_20261219-162858`) | `g1-hw3`, w35 | the same and `dtvwifi=1` | the Wi-Fi chip identified |

- **The fan turns**: 72.4 °C at 85 s before it, 62.0 °C 38 s after; then 54.8 to 60.9 °C by the curve, tach 8532 to 2886.
- **The power button** is seen idle and armed. Nobody has pressed it yet.
- **The panic is ours to fix in Apple's code**: `SecureDTFindEntry()` keeps its position in a global, and our drivers look
  their nodes up on four cores at once. Kernel patch 0180; a host test of eight threads makes the old code panic each time.
- **The death of WindowServer is `dtvmetal_async`'s**: `-[DtvMetalBuffer mesaBuffer]` hashed the caller's pages on the
  submission thread after CoreAnimation had given them back (far `0x11679c000`, the start of a page). The commit takes them
  now; that plug-in is in the gpu22 image, not on the SSD yet. Until it has run, boots are without async.
- **The Wi-Fi chip answers** (`dtvwifi=1`, no firmware in the payload): chip 4345 rev 6, 800 KiB of TCM, 50 MHz on four
  lines, then held in reset again. The scan needs the firmware, which is proprietary: the author's call.

## 2026-12-19 17:24-19:10 AST (21:24-23:10Z) — Ethernet, NVMe, the GPU's frame copy, and the menu bar's clock (gpu25)

The SSD holds gpu25; every change below came by the network: the kernel, the kext, and, with `dtvupdate=1`, a script run in
the guest as root whose output is on the console (`tools/guest-update`). Two boots without the SSD or stopped early are left out.

| Boot | Prelink, kernel | What was tried | Result |
|---|---|---|---|
| `m27-hw-5` (`uart_20261219-173257`) | `g1-hw4`, w35 | `dtvmetal_async=2` with the plug-in that takes the caller's pages at the commit | the desktop, 0 panic: the fault of `m27-hw-2` is gone |
| `m27-hw-8` (`uart_20261219-174245`) | `g1-hw8`, w37 | `dtvfbgpu=1` for the first time | **panic** at the first frame: the surface was not wired (patch 0183) |
| `m27-hw-8b` (`uart_20261219-174707`) | `g1-hw8` | one display identity for SkyLight and CoreAnimation | the desktop; no clock |
| `m27-hw-9` (`uart_20261219-175252`) | `g1-hw9`, w38 | 0183; `/dev/stdout` (0184); update u2 | frames copied by the GPU; the update by the network works; **en0 sends nothing** |
| `m27-hw-9b`, `9c` (`uart_20261219-175943`, `-181454`) | `g1-hw9` | u3, u4: the menu bar's log with its private fields; Control Center and MenuBarAgent started again | no clock: not the identity, not the order |
| `m27-hw-10` (`uart_20261219-182115`) | `g1-hw10`, w38 | the Ethernet opened by the family; `dtvnvme=1` | **panic** 0.3 s after the drivers start: NVMe (patches 0185, 0186) |
| `m27-hw-10b` (`uart_20261219-182614`) | `g1-hw10` | without NVMe | **panic** at the first frame received: an empty first mbuf |
| `m27-hw-11` (`uart_20261219-183119`) | `g1-hw11`, w38 | one mbuf a frame; u6: `sample` of Control Center | **the Ethernet works**; Control Center waits for `audiomxd` |
| `m27-hw-11b` (`uart_20261219-184116`) | `g1-hw11` | `audiomxd` no longer hidden | Control Center goes on; stopped 4 min 30 s in, before the clock |
| `m27-hw-12` (`uart_20261219-184642`) | `g1-hw12`, w39 | `dtvnvme=1`, 0185, 0186 | **the clock**; NVMe ends quietly. Control Center was killed once (a Mach port guard) and started again |
| `m27-hw-12b` (`uart_20261219-185357`) | `g1-hw12` | every driver on | **the clock again**, from about 4 min 45 s after power-on; Control Center not killed |
| `m27-hw-13` (`uart_20261219-190645`) | `g1-hw12` | no Apple program hidden at all; `dtv-wifi` and the update script installed by the network | `UserAccountUpdater` does not return (in `ScreenTimeUAU` now): no Dock. It stays hidden |

- **Ethernet** (`dtveth=1`): 1000 Mbit/s full duplex, 192.168.77.21 by DHCP from the bench, 20 pings of 20 (0.29 ms at
  best) and 200 of 200 with 1400 bytes; 1.1.1.1 does not answer, as the network guard wants it.
- **NVMe** (`dtvnvme=1`): the connector is empty. The link does not train in 100 ms (status `0x0001e08f`) and the driver
  stops. `m27-nvme-01`, under QEMU the same evening: 68 MiB written by macOS, the same SHA-256 read from the Mac.
- **The clock** (Q182) waited for a daemon that we hid ourselves (Q185). Three days of looking at display identities came
  from a log line that has nothing to do with it; a `sample` of the process that did not show its clock said it at once.
- **The wallpaper stayed black once** (`m27-hw-9`), while a script read the whole log during the login. Not seen again.

## 2026-12-19 19:17-22:43 AST (23:17-02:43Z) — JavaScript, the Wi-Fi's ears, the icons, and a window that moves (gpu25)

Nobody at the bench but the program: everything below came by the network. Boots that only installed an update are left out.

| Boot | Prelink, kernel | What was tried | Result |
|---|---|---|---|
| `m27-hw-14` (`uart_20261219-191725`) | `g1-hw13`, w40 | JavaScriptCore with FJCVTZS emulated (patch 0187) | `osascript -l JavaScript` runs |
| `m27-hw-15` (`uart_20261219-194648`) | `g1-hw13` | the Wi-Fi chip with its firmware, 7.45.234 | 6 networks, 2 of them in 5 GHz, at each scan; the card's interrupt refused (SPI 274) |
| `m27-hw-16` (`uart_20261219-200026`) | `g1-hw14`, w41 | patch 0188 | the card's interrupt works; the icons are found empty at their source |
| `m27-hw-17` (`uart_20261219-200624`) | `g1-hw14` | Metal for `iconservicesagent` | it loops: no `Stencil8` |
| `m27-hw-18` (`uart_20261219-201942`) | `g1-hw14` | `Stencil8` | it draws; its compute is refused above 64 threads a group |
| `m27-hw-19` (`uart_20261219-203014`) | `g1-hw15`, w42 | Mesa patch 0017 | no job fails, the icons are still empty: nothing is written back |
| `m27-hw-20` (`uart_20261219-203747`) | `g1-hw15` | a kernel's images written back | **folders and disk icons as on a Mac**; the volumes' still empty |
| `m27-hw-21` (`uart_20261219-204622`) | `g1-hw15` | `dtvgpu_import=1`, a window moved for 20 s | nothing imported (usage 5); **1.3 s an image**, 1.25 of it in the plug-in |
| `m27-hw-22b` (`uart_20261219-205948`) | `g1-hw15` | a texture over a buffer looks at it only when it changed | **20 images a second** |
| `m27-hw-23` (`uart_20261219-210531`) | `g1-hw15` | `dtvgpu_import=2` | WindowServer's surfaces drawn in place, right, 15 images a second |
| `m27-hw-24` (`uart_20261219-211144`) | `g1-hw16`, w43 | `kernelmanagerd` running | it does not know our kexts; the kernel change was dropped |
| `m27-hw-25` (`uart_20261219-211832`) | `g1-hw16` | a `sample` of WindowServer during the move | 36% of the main thread waits in `-[DtvMetalBuffer dealloc]` |
| `m27-hw-26` (`uart_20261219-212427`) | `g1-hw17`, w42 | our media name no icon | the Data volume has its icon, `/` has not |
| `m27-hw-28` (`uart_20261219-213434`) | `g1-hw17` | destruction put off, CRC-32C of the pages | **32 images a second** |
| `m27-hw-29` (`uart_20261219-214317`) | `g1-hw17` | `dtvmetal_cache=1` | the icon service writes its cache; WindowServer keeps nothing |
| `m27-hw-30` (`uart_20261219-214941`) | `g1-hw17` | the icon service's debug log | `/` and the Data volume are `com.apple.storage-internal`: the picture is in the kext nobody finds |
| `m27-hw-31`, `-32` (`uart_20261219-215623`, `-220132`) | `g1-hw16` | why WindowServer keeps nothing; `kernelmanagerd`'s log | its real user is root, Mesa refuses it in silence |
| `m27-hw-33`, `33b` (`uart_20261219-220858`, `-221352`) | `g1-hw16` | that refusal lifted; the list of the kexts put on our Preboot volume | WindowServer fills its cache (76 files); `kernelmanagerd` does not read the list |
| `m27-hw-34` (`uart_20261219-221904`) | `g1-hw16` | the cache filled; the list with our kernel's identifier | 55 shaders found of 55; the list is still not read |
| `m27-hw-35` (`uart_20261219-222953`) | `g1-hw17` | **the reference set**, every driver on, the trials taken off the disk | 30 images a second, Ethernet up, fan at 61 °C, the icons kept |
| `m27-hw-36` (`uart_20261219-223615`) | `g1-hw17` | five icons drawn from nothing | 47 and 24 s; without the cache 42 s; with it again 24 s |

- **No panic** in these boots, with the fan, the button, the Ethernet, the NVMe driver and the Wi-Fi on.
- **The power button** (19:45:55, pressed by the author): down, then up 0.48 s later, both given to macOS. Too short for its dialog.
- **The Wi-Fi's firmware** is a copy of the one of the bench's own Raspberry Pi 4, the same chip. It is in no repository. Nothing
  was joined: that takes a password, which is the author's to type.
- **What a frame costs now**, the window moving: 27 ms on the submission thread, of which 12 of drawing, 4 of waiting for the GPU,
  10 of copying the frame out of our texture; 5.3 ms for the GPU's copy to the screen.

## 2026-12-20 01:52-01:59 AST (05:52-05:59Z) — 8,192 GPU buffers (gpu25, `m27-hw-37`)

Kernel `w44` (patches through 0190), prelink `g1-hw18`, the arguments of `m27-hw-35`, the same sources for our kext; log
`uart_20261220-015225`. The guest's script moves the window, draws the icons, then runs a program (`bofill`, outside the
repository) that asks the driver for buffers of 4 KiB until it is refused, and then does the first two again.

- **Filled:** 7,575 buffers beside the 615 of the desktop, 8,190 in all, in 198 ms; handles 253 to 8191, none given twice. The
  refusal is logged, with the program and what it holds, and so are 1,024, 2,048 and 4,096.
- **Given back:** 3,788 of them, one in two, in 52 ms, and as many taken again. This leaves more free ranges of addresses than
  the old list could hold (1,024): none was dropped. The connection closed on 7,575 buffers in 54 ms. A second connection finds
  the same 7,575: nothing is lost. The old kernel's time for such a close was not measured.
- **The desktop lived through it:** WindowServer, the Finder, the Dock and the icon service kept their process numbers; the icons are drawn as before.
- **The moved window:** 32 images a second before the fill and 32 to 34 after, where `m27-hw-35` gave 30: no slower; one boot
  does not tell more. No panic, no MMU violation, no GPU reset.
- Not tried: a real application with many buffers.

## 2026-12-20 06:53-09:51 AST (10:53-13:51Z) — Chess on the GPU, the disk's icon, and a counter at 24 MHz (gpu25, `m27-hw-38` to `m27-hw-49`)

The author asked for a real application on the GPU; Apple's Chess is written for Metal, works without a network and holds nothing of
anyone's. From `m27-hw-40` on the guest runs scripts taken from the bench's TFTP root, so most trials needed no restart.

| Boot | Prelink, kernel | What was tried | Result |
|---|---|---|---|
| `m27-hw-38` (`uart_20261220-065338`) | `g1-hw18`, w44 | `Chess` in `dtvmetal_procs=` | no window; it takes all the memory in two minutes and is killed |
| `m27-hw-39` (`uart_20261220-070238`) | `g1-hw18` | its stacks | it asks OpenGL for a format, is refused, and asks again for ever |
| `m27-hw-40` (`uart_20261220-070926`) | `g1-hw18` | each step of OpenGL's start | the software renderer fails the trust check, which fails on a path that names nothing |
| `m27-hw-41` (`uart_20261220-071824`) | `g1-hw19`, w45 | patch 0191 | OpenGL works. Chess waits for the voices, they for `dasd`, it for `ospredictiond`; `dasd` restarted by hand, **Chess opens, drawn by the processor** |
| `m27-hw-42` (`uart_20261220-073127`, `-073749`) | `g1-hw19` | `launchctl disable` of that daemon; the stored prediction | macOS takes both back. **The disk's icon**, live |
| `m27-hw-43` (`uart_20261220-075234`) | `g1-hw20`, w46 | patch 0192 | `dasd` works, Chess opens by itself; still OpenGL: it wants an Apple2 GPU |
| `m27-hw-44` (`uart_20261220-075907`) | `g1-hw20` | `dtvmetal_apple2=Chess` | Metal. MetalPerformanceShaders refuses to write sRGB; then no depth texture, and a SIGBUS in the copy of the image |
| `m27-hw-45` (`uart_20261220-081548`) | `g1-hw21`, w47 | patch 0193, sRGB stores, depth textures | it waits for Game Center, which waits for `apsd`, which crashes |
| `m27-hw-46` (`uart_20261220-082437`) | `g1-hw21` | `sub-product-type` | `apsd` stays up. A black window, the GPU reads anywhere; Mesa patch 0019, live: **Chess drawn by the GPU**; then its shadows |
| `m27-hw-47` (`uart_20261220-084308`) | `g1-hw21` | all of it from cold | `apsd` stays up, and the board drowns: load 286, no idle time |
| `m27-hw-48` (`uart_20261220-090439`) | `g1-hw21` | scripts with a time limit, stacks of the two that burn | `imagent` and `axassetsd` wait in a loop, and a wait lasts 0.000 s |
| `m27-hw-49` (`uart_20261220-092609`) | `g1-hw21` | the loader sets the counter to 24 MHz | the load falls from 138 to 22 in two and a half minutes; Chess opens from cold. The wallpaper is red: it is a film, and one plane of two is taken |
| `m27-hw-49` again (`uart_20261220-094048`) | `g1-hw21`, plug-in `ae676a720014` | both planes | **the new reference** |

- **What a frame of Chess costs:** 77 ms, 62 of them on the GPU (907×680, 40 draws, a reflection and its blur, a shadow map), and
  63 ms more for the window server to show it, 46 on the GPU. So 7 images a second at the very best when the two
  take turns on one GPU. Counted over 36 s of a game from cold: 3 to 4. What holds it there beyond the cost was not looked for.
- **The moved window** (`dtv-move.js`, 20 s), the reference of the last days: 31.7 images a second on average once it is under way, 40 at the best, 16 at the worst (two seconds each); 24.1 on the boot before, whose load was still falling. The last days gave 30 to 34.
- **Wrong turns, for the record:** the blur of MetalPerformanceShaders was suspected of the first hang; Chess was said to have
  Metal off by default (it is on, a real Mac answers 1 too).
- **The screen stayed black once** (`uart_20261220-073127`): WindowServer ran and presented nothing. The next start of the same set was
  right. Not explained.
- **Not tried:** the mouse in Chess. macOS refuses events made by a program without the user's consent, and that was left alone; the
  bench's PiKVM has no USB link to the board. The game was started with the computer on both sides.
- Still in loops at each start: `mobileactivationd` and `filecoordinationd` (15 crashes each in ten minutes), and five voices of
  the speech synthesis (50 each). `PerfPowerServices` keeps one core busy, looking for the keys of an SMC there is not. `launchd`
  takes a good part of another, with its log on the serial line. On this boot the processor was 43 % idle at rest.
- **The film of the wallpaper** was seen right at rest; nobody has watched it move: the PiKVM gives single pictures.
- Not changed: QEMU's counter (62.5 MHz), where the same waits are as wrong.

## 2026-12-20 10:31-12:33 AST (14:31-16:33Z) — the services that ran for nothing (gpu25, `m27-hw-50` to `m27-hw-58`)

Each service was read by a worker of the fleet (Mistral 5 Flash, Gemini 4 Neon) over the crash reports and stacks taken here, and each answer was
tried on the board before it was believed.

| Boot | Prelink, kernel | What was tried | Result |
|---|---|---|---|
| `m27-hw-49` (`uart_20261220-103123`) | `g1-hw21`, w47 | the crash reports, DiskArbitration asked for each volume | one exception in PlugInKit for five voices and a widget; no disk has a description |
| `m27-hw-50` (`uart_20261220-104056`) | `g1-hw21` | no `launchd_log_serial=1` | `launchd` at nine minutes: 30 s of processor, not 5 min 57 s; 70 % idle, not 43 % |
| `m27-hw-51` (`uart_20261220-105646`) | `g1-hw21` | a volume at `/System/Volumes/Hardware` for `mobileactivationd` | it makes its folders, then stops at the Secure Enclave's answer. Given up |
| `m27-hw-52` (`uart_20261220-110445`) | `g1-hw22` | `IOMediaIcon` left on the disks; `mobileactivationd` hidden | **every volume has its description**, macOS mounts them, `filecoordinationd` lives |
| `m27-hw-53` (`uart_20261220-111139`) | `g1-hw23` | `AppleSMC`, `dtvsmc=1` | 57.6 C, 5083 turns a minute, "index 8 answers -4"; **`PerfPowerServices` at 0 %**, 1.6 s in all |
| `m27-hw-54` (`uart_20261220-113002`) | `g1-hw24`, w48 | the container taken from Sandbox call 0x42 | wrong: the call is never made, the voices go on dying |
| `m27-hw-55` (`uart_20261220-113746`) | `g1-hw24s`, w48t | a trace of what `MauiAUSP` asks | it gives its container with call 0 |
| `m27-hw-56` (`uart_20261220-114450`) | `g1-hw25`, w49 | patch 0194 | **no crash at all** |
| `m27-hw-57` (`uart_20261220-120959`) | `g1-hw26t`, w49 | Apple's `lifs.kext`, placed by a trial of the tool | `fskitd` stays up, **`diskutil list` in 2 s** |
| `m27-hw-58` (`uart_20261220-122518`) | `g1-hw26`, w49 | the same by the tool itself | `diskutil` in 1 s, no crash in eight minutes; **the new reference** |

- **At rest** (`m27-hw-56`): 95 % idle at three minutes, 91 to 94 % before and after the window was moved.
- **The moved window** (20 s): 36.5 to 40.8 images a second in every period of two seconds but the first; in the morning 31.7 on average, 16 at
  the worst. 1117 moves, where it made 858.
- **Chess:** 132 images in the measure, as in the morning: what holds it is its own drawing (78 ms an image, 61 on the GPU), not the processor.
- **Left on the disk of the bench:** an empty APFS volume, "Hardware" (`disk1s6`), from the trial of `m27-hw-51`. macOS mounts it and shows it on the desktop, without a
  picture. Left there: taking it off is a deletion, and the author's to say. (Deleted on 2026-12-22, see `m27-hw-143`.)
- **`diskutil` waited for ever:** `storagekitd` asks `fskitd` for the file systems that are extensions, and `fskitd` left at once with 1 for want of Apple's
  `lifs.kext`. With it in, our own kext did not fit any more: the tool now uses a hole between two of Apple's. The moved window in `m27-hw-58`: 37.0 to 40.3 images a second.
- **Not tried:** a key in FAT or exFAT. `diskutil` offers both; a disk in memory cannot be made here (`hdiutil` has no driver in our kernel).

## 2026-12-20 14:16-14:39 AST (18:16-18:39Z) — the translator's arithmetic on the real V3D (gpu25, `m27-hw-59`, `m27-hw-60`)

Project Malum's AIR test shaders, run through `tools/gpu/air` on the Mac, had shown three faults. Their corrections were tried on the board with small
kernels whose every result is known beforehand, sent over the bench's TFTP root and run as root beside the desktop. Prelink `g1-hw26` throughout.

| Boot | Update | What was run | Result |
|---|---|---|---|
| `m27-hw-59` (`uart_20261220-141642`) | `u46` | 68 kernels of 64-bit integers, 88 of 8- and 16-bit values, 5 draws | 148 of 156 exact, the draws right. **The other eight were right on softpipe** |
| the same | the library of the kit | smaller kernels around the eight | three causes: a conditional multiply (Mesa), the offsets of constant tables, threadgroup memory at address 0 |
| the same | a newer library | 24 + 68 + 88 kernels, 5 draws, then 10 more with large private arrays | **all exact**, no MMU violation; 32 before, at address 0 |
| `m27-hw-60` (`uart_20261220-142712`) | `u47` | the desktop, Chess, 46 draws with integer vertex attributes | the draws exact; moved window 38.0 to 41.0 images a second; Chess 132 images in the measure, as before; no panic, no GPU fault. **The new reference** |

- **Wrong before, on the board as well:** a negative `short` or `char` read from a buffer, a `half4` written to one (16 bytes for 8), threadgroup buffers,
  constant tables indexed at run time (the process died), 64-bit integers (the same). No log of a boot shows one of the two aborts: nothing that ran here used them.
- **The fault is Mesa's** for the conditional multiply: any integer multiply in a branch could spoil the next one. Corrected here (patch 0021), not sent anywhere.
- A program cannot load a library by `@executable_path` from `/private/var/tmp` ("security policy does not allow @ path expansion"); an absolute path is taken.

## 2026-12-20 14:45-15:07 AST (18:45-19:07Z) — the machine says its name (gpu25, `m27-hw-60`, `m27-hw-61`)

| Boot | What was tried | Result |
|---|---|---|
| `m27-hw-60` again (`uart_20261220-144510`) | "About This Mac" as it was | "Mac", chip "Unknown" (`screen_20261220-144946`) |
| `m27-hw-61` (`uart_20261220-145947`) | `product-name`, `product-description`, `product-soc-name` in `/product`; the loader writes the revision of the board, from the firmware's tree | **"Raspberry Pi 5", "Broadcom BCM2712"** (`screen_20261220-150429`); `product: Raspberry Pi 5 (Model B, Rev 1.1)` on the console. **The new reference** |

- Only the displayed names changed: `hw.model`, `hw.product` and `ProductType` answer what they did. No crash report in the five minutes after, no GPU fault. The serial number stays
  "Unavailable", as there is none.
- The window does not show the revision, which macOS has all the same (`PhysicalHardwareNameString`). The picture is macOS's own for a machine it does not know.
- Not done: the kinds of the cores and the maker of the memory for System Information, which Project Malum publishes in the live registry.

## 2026-12-20 15:48-16:18 AST (19:48-20:18Z) — Apple's applications, and the web (gpu25, `m27-hw-62`)

`m27-hw-61` with a Metal device for Safari, WebKit's GPU process, Maps and Grapher (`dtvmetal_procs=`, `dtvmetal_apple2=`). Each application was opened
from the guest, one at a time (`uart_20261220-154835`); the details are in `docs/research/2026-12-20-applications-malum-pectin.md`.

| What | Result |
|---|---|
| Safari | **not on the disk**: the recipe does not install the App cryptex |
| A `WKWebView` of ours on a local page | the content process stops in `Gigacage::ensureGigacage()` (`EXC_BREAKPOINT`, then `SIGKILL`) |
| The address space of a process | `0x102bdc000` to `0x7fffe00000`; 64 GiB refused, 32 GiB reserved at `0x380000000`, with or without the extended-addressing entitlement |
| Photos, Calculator, TextEdit, Freeform, System Settings, Activity Monitor | a window in 8 to 12 s, drawn right; the processor 75 to 95 % idle 10 s after |
| Maps | drawn through our Metal device (its grid, its panels), 73 % idle; no map, by our network guard |
| Grapher | a window on screen, nothing drawn in it (OpenGL) |
| Preview | the picture with one white rectangle over a part of it |
| QuickTime Player | no window |

- No panic, no GPU fault in the boot.
- **The script loop of the guest stopped** after its 241st script: no `curl` of it after 16:13:36. The Pi was powered off at 16:18 and the bench disarmed.
- The same web page on a Mac (27.0.1): JavaScript in 12 to 190 ms a test; canvas, WebGL, CSS and scrolling at 60 images a second.


## 2026-12-20 17:23-18:13 AST (21:23-22:13Z) — the guest's script loop, and the cores at 2.4 GHz (gpu25, `m27-hw-63` to `m27-hw-66`)

Prelink `g1-hw26` (kernel w49) for the first two boots; `g1-hw28` and `g1-hw30` are the same kernel with `DtvClock` and `DtvSysInfo` in our kext.
Each measure is the bench's `measure-desktop.sh` (a window moved for 20 s, then Chess for 40 s), run as soon as the guest takes scripts.

| Boot | Update, prelink | What was tried | Result |
|---|---|---|---|
| `m27-hw-63` (`uart_20261220-172349`) | `u48`, `g1-hw26` | the script loop started from `run.sh` in a process group of its own | the loop did not outlive the update's launchd job: not one line of it, no script read |
| `m27-hw-64` (`uart_20261220-173006`) | `u49`, `g1-hw26` | the loop as a launchd job of its own (`com.darwintv.gloop`); the reference measured | moved window 37.3 to 39.6 images a second; Chess 132 images, 78 ms an image, 61 on the GPU; **300 trivial scripts of 300 in 11 min**, and one more 22.9 min after `run.sh begins` |
| `m27-hw-65` (`uart_20261220-175638`) | `u49`, `g1-hw28` | `dtvclock=1`, `dtvsysinfo=1` | **ARM at 1,500 MHz** (min 1,500, max 2,400) in all 13 samples, 91 to 211 s after power-on; V3D 500 MHz; one core of a Perl loop 6.06 s, four at once 6.37 s |
| `m27-hw-66` (`uart_20261220-180448`) | `u49`, `g1-hw30` | `dtvclock=2`: the ARM clock asked at the firmware's maximum, with the guard | ARM asked 2,400 MHz, answered 2,400; V3D 500 → 500 MHz. **Moved window 44.8 to 47.8 images a second; Chess 213 images, 44 ms an image, 32 on the GPU**; the Perl loop 3.87 s on one core, 5.84 to 6.05 s on four; at most 68.0 C under 90 s of load on four cores, throttled word 0 |

- **Why u47's loop stopped after its 241st script:** not a count. `dtv-update.sh` gives `run.sh` 1,200 turns of its wait (`sleep 1` and a
  `kill -0`, about 22 minutes on the board) and then kills it: `run.sh ended with 143 after 1200 s` at 16:14:00, 22.5 min after
  `run.sh begins`. The loop lived inside `run.sh`. Started in a process group of its own (`u48`), it still died with the update's job;
  bootstrapped by `run.sh` as a launchd job of its own (`u49`), it lives as long as the boot. The bench's tools are outside the repository.
- **The cores ran at the firmware's minimum.** Nothing asked for more; the firmware's turbo is over before the kernel starts (85 s after
  power-on). At 2,400 MHz the processor-bound parts follow the clock (one core 1.57 times faster, Chess's engine up in 11.5 s for 15.5);
  Chess's frame, 78 to 44 ms, was mostly the processor's even in what our statistics count as the GPU's. Four cores at once gained only
  1.09 times in this loop; why is not measured (the firmware's measured clock, `GET_CLOCK_RATE_MEASURED`, answers 0 for ARM and V3D).
- **The V3D runs at its minimum too: 500 of 1,150 MHz.** It was not raised: asking the firmware for a GPU clock is the author's decision.
- **System Information** now says the memory's maker (Micron, JEDEC 0xff, read by the firmware's `readmr 5`) and the firmware's version.
  `cluster-type` "P" on the live registry changes nothing there: it reads `hw.perflevel0.name`, "Standard", and counts 4 cores.
- **`IOPrimaryInterface` on `en0`:** set before the interface is registered, it read No (`m27-hw-65`): the family writes it again from
  `isPrimaryInterface()` when it gives the interface its unit number. Set again when the interface is opened, it reads Yes (`m27-hw-66`).
- No panic, no GPU fault, no crash of WindowServer or Chess in the four boots.

## 2026-12-20 18:17-18:31 AST (22:17-22:31Z) — a 47-bit address space for every process (gpu25, `m27-hw-67`)

Kernel w51 = patches 0001 to 0195, prelink `g1-hw31` (our kext as in `g1-hw30`), the arguments of `m27-hw-66` (`dtvclock=2`). Under QEMU first: kernel w50
(the user space alone at 47 bits) hung before its first line (`m27-mu-71`); w51 (T0SZ and T1SZ 17, as `VMAPPLE.h`) ran 25 minutes to WindowServer and
loginwindow without a panic (`m27-mu-72`).

| What | `m27-hw-66` (39 bits) | `m27-hw-67` (47 bits, `uart_20261220-181712`) |
|---|---|---|
| A process's map (`kits/va.c`) | `0x102428000` to `0x7fffe00000` (507 GiB) | `0x104158000` to `0x7ffffe000000` (131,067 GiB) |
| The largest range reserved | 32 GiB at `0x380000000` (64 GiB refused) | **1,024 GiB** at `0x7f8a000000`, the same as the user |
| A `WKWebView` on the bench page (`kits/web.m`) | the content process stops in `Gigacage::ensureGigacage()` | **past the Gigacage**: the page starts and its first test runs (`js_int=6857`), then the content process dies of SIGILL |
| Moved window | 44.8 to 47.8 images a second | 43.5 to 49.0 |
| Chess | 213 images, 44 ms an image | 216 images, 44 ms |

- The SIGILL is on `0x1e684001`, `frint32z d1, d0`, in the JIT's code: FEAT_FRINTTS is Armv8.5, the Cortex-A76 does not have it, and JavaScriptCore runs it
  without asking, as it runs FJCVTZS (emulated since patch 0187). It is the next thing to emulate.
- No panic, no GPU fault in the boot; the desktop came up in 216 s.

## 2026-12-20 18:33-18:40 AST (22:33-22:40Z) — Safari on the disk, and an output device (gpu25, `m27-hw-67`)

The same boot as above. Both were installed while the desktop ran, by the bench's script loop, as root; both stay on the SSD.

| What | How | Result |
|---|---|---|
| The App cryptex (Safari and its services) | the restore image's `Cryptex1,AppOS` (`141-12233-179.dmg`, a raw APFS image of 54 MB) attached read-only on the Mac, its content carried by `ditto -c` (48 MB) and laid out in `/System/Volumes/Preboot/Cryptexes/App`, owners root | 3,254 entries; the links `/Applications/Safari.app` and `/System/Cryptexes/App` were already on the disk; `codesign --verify --strict` of Safari passes. **Safari opens in 19.5 s and draws the bench page's heading** (`screen_20261220-183634.jpg`); its content process dies of the same SIGILL (FRINT32Z) and Safari reloads the page; `SafariWidgetExtension` quits unexpectedly |
| `DtvNullAudio.driver` (`tools/audio/null`, after Project Malum) | the arm64e build in `/Library/Audio/Plug-Ins/HAL`, then `killall coreaudiod` | before: no output device; after: **"Raspberry Pi Null Audio"**, default output and system output device, 2 channels at 48,000 Hz, transport Virtual; `afplay` of a 1.49 s sound returns after 3.15 s, with the program's start |

- Nothing of the system volume was touched. The cryptex's content is Apple's and stays on the bench's disk only.

## 2026-12-20 18:51-19:12 AST (22:51-23:12Z) — the web page runs (gpu25, `m27-hw-68`)

Kernel w52 = patches 0001 to 0196 (0196: FRINT32Z, FRINT32X, FRINT64Z and FRINT64X emulated at EL0), prelink `g1-hw32`, the arguments of `m27-hw-66`.
Before the boot, `libdtv-air.dylib` built with the translator's four corrections (`tools/gpu/air`) replaced the old one on the SSD (the old kept as
`libdtv-air.dylib.u47`).

| What | Result |
|---|---|
| `kits/web.m` on `kits/bench.html` | **the content process lives**: JavaScript integers 6,821 ms, floats 2,695, sort 3,770, JSON 90, DOM 123; an idle page 60.0 images a second; **canvas 2D 60.1 images a second, worst frame 27 ms**, drawn right (`screen_20261220-190604.jpg`). WebGL: a context, then no frame in 460 s (WebKit's GPU process has no Metal device in this set) |
| Traps (`dtvtrap=1`, end of the boot) | 376,079 FRINTTS emulated, no SIGILL; 30,136,799 FJCVTZS since power-on |
| Translator: 64-bit `mad_sat` on the V3D | unsigned and signed, **256 of 256 exact** each, with six control kernels exact (`air_kernel_host` built for the board against the new library) |
| Desktop with the new library | moved window 45.3 to 47.5 images a second, Chess 211 images, 44 ms an image; no panic, no GPU fault |
| `tools/cryptex/install-app-cryptex.sh` | moved the hand-made `Cryptexes/App` aside, laid out the archive made by `tools/cryptex/app-cryptex.sh` from the restore image (3,254 of 3,254 entries), Safari's signature valid, `ok` |

- JavaScript is 35 to 550 times slower than on a Mac. The traps are the first suspect (30 million FJCVTZS), not measured apart from the processor.

## 2026-12-20 19:18-19:33 AST (23:18-23:33Z) — the clock follows the load (gpu25, `m27-hw-69`)

Kernel w52, prelink `g1-hw33` (our kext with the DtvClock governor), update `u50` (`u49` with `DtvNullAudio.driver` and the new `libdtv-air.dylib`),
`dtvclock=3`, and for this boot only a Metal device for WebKit's GPU process (`com.apple.WebKit.GPU` in `dtvmetal_procs` and `dtvmetal_apple2`).

| What | Result |
|---|---|
| The governor (`dtvclock=3`, after Pectin's) | 10 levels, 1,500 to 2,400 MHz; `ARM 1500 -> 2400 MHz (load 81.9%)` at once, back to 1,500 at 10 %; after 5 min: 89.7 s at 1,500 MHz, 208.7 s at 2,400, a few tenths at the levels between |
| Moved window, Chess | 45.0 to 48.8 images a second, Chess 214 images, 44 ms an image: **as at 2,400 MHz fixed** (`m27-hw-66`); no panic, no GPU fault |
| The cost of one emulated instruction (`kits/trapcost.c`) | FRINT32Z 240 ns, FJCVTZS 229 ns, against 1.1 ns for a native FRINTZ: the 376,079 FRINTTS of the web page cost about 0.09 s, **not** what makes its JavaScript slow |
| The web page with a Metal device for WebKit's GPU process | JavaScript as before (integers 6,904 ms); canvas 2D **39.1** images a second, worst frame 237 ms (60.1 without the device); WebGL: still no frame |

- Without a Metal device WebKit draws its canvas faster: the reference keeps WebKit's GPU process without one. WebGL goes through ANGLE, which compiles
  its shaders from source at run time; the translator takes Apple's compiled AIR only (inferred, not traced).
- `u50` installed its 14 files; the null audio device and the new library are now the update's, not only the SSD's.

## 2026-12-20 19:41-20:00 AST (23:41-00:00Z) — the HVS read by our kext (gpu25, `m27-hw-70` to `m27-hw-72`)

Kernel w52, our kext with `DtvHvs` (`dtvhvs=1` reads the HVS6's channels; `dtvhvs=2` also tries one flip to a buffer of ours and back), the governor, `u50`.

| Boot | What | Result |
|---|---|---|
| `m27-hw-70` (`uart_20261220-194153`) | `dtvhvs=2` | not one line: the shell never called its bring-up (a wiring fault no host test of the core could see) |
| `m27-hw-71` (`uart_20261220-194814.log`) | the same, bring-up called | **HVS6 layout D0, version register 0x2454.** Channel 1 scans the console frame: 1920x1080, pitch 7680, at 0x3f400000, format 7, its frame counter stepping at 60 Hz; channel 0 runs 640x480 with no plane; channel 2 is off. The flip: **refused, nothing written** (`the list is not one plane and its END word`). Moved window 44.5 to 47.0 images a second, Chess 214 images; no panic |
| `m27-hw-72` (`uart_20261220-195637.log`) | `dtvhvs=1`, the list's raw words | channel 1, list 0x3e0: `600cc007 00000000 0000fff0 0437077f 800001c2 01992000 3f400000 00001e00`, then `b0b0b0b0` |

- The firmware's plane says 32 words in its NEXT field (bits 29:24 of `0x600cc007`) where Pectin's lists count their own 9; what lies at word 32 is not read
  yet. Next: read past it, then build the list as Pectin does (the eight words, its context word, an END) and flip once.
- Not wired into the frame path: each frame is still copied by the TFU (8.5 to 9.5 ms in these boots).

## 2026-12-20 20:03-20:24 AST (00:03-00:24Z) — the JIT's signed calls, rewritten once (gpu25, `m27-hw-72`, `m27-hw-73`)

| Boot | What | JavaScript on the bench page (ms): integers, floats, sort, JSON, DOM |
|---|---|---|
| `m27-hw-68` | the JIT as macOS sets it | 6,821 · 2,695 · 3,770 · 90 · 123 |
| `m27-hw-72` (`uart_20261220-195637`) | `JSC_useJIT=0` by `launchctl setenv`: not in the content process's environment | 6,844 · 2,689 · 3,749 · 93 · 128 |
| the same | `__XPC_JSC_useJIT=0` in the client's environment: `JSC_useJIT=0` in the content process | **23,358 · 1,822 · 503 · 52 · 110**: the interpreter beats the JIT except on integers |
| `m27-hw-73` (`uart_20261220-201313.log`) | kernel w53, `dtvpacjit=1` (patch 0197) | **6,892 · 259 · 234 · 55 · 116**; canvas 2D 59.8 images a second |

- Apple's precompiled code has its PAC words rewritten once by the pager (patch 0143); the JIT's code is generated, never paged in, so each of its `retab`,
  `blraa` and `autia` trapped (about 235 ns). Patch 0197 rewrites the word in place at its first trap when the page is the process's JIT memory: 128 words and
  more in the first minute (`d65f0fff` retab → `d65f03c0` ret, `d73f0e1e` blraab → `d63f0200` blr), no crash.
- The integer test is 30,222,154 FJCVTZS emulated (the `jscvt` count went from 131 to 30,222,154 over the page): FJCVTZS has no one-word equivalent here.
- Desktop with `dtvpacjit=1`: moved window 45.0 to 47.3 images a second, Chess 210 images, no panic, no GPU fault.

## 2026-12-20 20:36-20:50 AST (00:36-00:50Z) — the first page flip on the HVS (gpu25, `m27-hw-74`, `m27-hw-75`)

Kernel w53, `dtvhvs=2`, the reference's other arguments (`dtvclock=3 dtvsysinfo=1 dtvpacjit=1`). The firmware's own list is not copied: the flip builds Pectin's list
from its eight words (word 0 with NEXT 9, word 4 the context word `0xc0c0c0c0`, the pointer words ours, two END words) at Pectin's list base, 0x600.

| Boot | Result |
|---|---|
| `m27-hw-74` (`uart_20261220-203638.log`) | **the HVS took our list**: the screen showed our buffer, a copy of the console frame at 120 s with a white band 64 pixels high across its top (`screen_20261220-203952.jpg`). It stayed there: the hold, given the core's context and reading it as its own, slept 142,844,664 ms, and the firmware's list never came back in that boot |
| `m27-hw-75` (`uart_20261220-204232.log`) | `armed list 0x600 (10 words), FRCNT 44 -> 46, LACT 0x600: taken`, 3 s on screen, then `back to the firmware's list 0x3e0, FRCNT 34 -> 36, LACT 0x3e0: taken`: **flip proved**. The desktop came up as always; moved window 43.8 to 47.5 images a second, Chess 202 images; no panic, no GPU fault |

- Each frame is still copied by the TFU (8.4 to 9.8 ms in this boot): the flip is proved, not used. Using it means two buffers WindowServer's frames go to, and a list
  armed per frame, in `DtvMobileFramebuffer`.

## 2026-12-20 20:54-21:15 AST (00:54-01:15Z) — the reference at the end of the night (gpu25, `m27-hw-76`)

Kernel w53 (patches 0001 to 0197), prelink `g1-hw39` (our kext at `455a86b`), update `u50`, the reference's arguments plus `dtvclock=3 dtvsysinfo=1 dtvpacjit=1`
(`dtvhvs` off). Log `uart_20261220-205450.log`.

| What | Result |
|---|---|
| Desktop | in 220 s; moved window 43.3 to 47.0 images a second, Chess 207 images in 40 s (44 ms an image, 32 on the GPU) |
| The bench page (`kits/web.m`) | integers 6,838 ms, floats 248, sort 234, JSON 63, DOM 143; an idle page 59.4 images a second, canvas 2D 59.9 |
| Faults | no panic, no GPU fault, no crash of WindowServer or Chess |

- The first measure of this boot gave 38.5 to 44.3 images a second: Safari, left open on the bench page in `m27-hw-73`, had been reopened at login and ran in
  the background (the processor 80 % idle before the measure, not 91 to 96). Quit, the numbers above.
- Against the morning's reference (`m27-hw-64`: 37.3 to 39.6 images a second, Chess 132 images): the cores' clock, nothing else of the frame path.
- The boot ended with a clean `shutdown -h now` (so that the session would not reopen Safari): `syncing disks... Killing all processes`, `CPU halted`, then 30 s
  later the port's known `panic ... Halt/Restart Timed Out @IOPlatformExpert.cpp:902` (this platform cannot power itself off; seen since 2026-12-07,
  `docs/open-questions.md`). The bench cut the power at 21:19 and was disarmed.

## 2026-12-20 21:54-22:20 AST (01:54-02:20Z) — the V3D asked for its maximum, and nothing faster (gpu25, `m27-hw-77`, `m27-hw-78`)

With the author's leave, `dtvclock_v3d=1` asks the V3D (clock 5) for the firmware's announced maximum, with the guard of `dtvclock=2`. Same prelink in both
boots (`g1-hw40`, kernel w53), `dtvclock=2` (ARM at 2,400 MHz), `dtvpacjit=1`.

| What | `m27-hw-77` (`uart_20261220-215434.log`): `dtvclock_v3d=1` | `m27-hw-78` (`uart_20261220-220814.log`): V3D left alone |
|---|---|---|
| V3D's rate | `asked 1150 MHz, answered 1150 MHz, reads 1150 MHz`; 1,150 in every sample | 500 MHz |
| A compute kernel of pure arithmetic (16 threads, 60 million iterations each, result exact in both) | 1.725, 1.702, 1.707 s | 1.811, 1.753, 1.756 s |
| Moved window | 46.5 to 49.0 images a second | 44.8 to 46.8 |
| Chess | 214 images, 43 ms an image, 32 on the GPU | 211 images, 45 ms, 33 on the GPU |
| Chess for 4 minutes | 56.5 to 60.9 C, throttled word 0, no GPU fault | — |

- **The firmware takes the rate and reports it, and the GPU does not run faster**: the same arithmetic kernel is 3 % quicker, within what separates two runs.
  The clock that drives the V3D's processors is not the one clock 5 names, or something else holds them (CORE, clock 4, stays at 500 MHz in both); not
  known. `GET_CLOCK_RATE_MEASURED` answers 0 and cannot tell.
- `dtvclock_v3d=1` stays off by default. No panic, no GPU fault in either boot (the panic of the first boot's log is the known halt timeout of its clean shutdown).

## 2026-12-20 22:45-23:00 AST (02:45-03:00Z) — CORE asked for its maximum too, and still nothing faster (gpu25, `m27-hw-79`)

With the author's leave, `dtvclock_core=1` asks CORE (clock 4) for the firmware's announced maximum, with the same guard. Prelink `g1-hw41`, kernel w53,
`dtvclock=2 dtvclock_v3d=1 dtvclock_core=1`. Log `uart_20261220-224523.log`.

| What | `m27-hw-79`: CORE and V3D at their maxima | `m27-hw-77`: V3D only | `m27-hw-78`: neither |
|---|---|---|---|
| Rates read back | ARM 2,400, V3D 1,150, **CORE 910** (min 500, max 910) | V3D 1,150, CORE 500 | V3D 500, CORE 500 |
| The arithmetic kernel (16 threads, 60 million iterations) | 1.778, 1.776, 1.754 s | 1.725, 1.702, 1.707 s | 1.811, 1.753, 1.756 s |
| Moved window | 45.8 to 47.8 images a second | 46.5 to 49.0 | 44.8 to 46.8 |
| Chess | 212 images, 32 ms on the GPU | 214, 32 ms | 211, 33 ms |
| Chess for 4 minutes | 59.2 C at most, throttled word 0 | 60.9 C at most | — |

- Neither clock the firmware lets us ask changes how fast the GPU computes: the rate it reports moves, the work does not. What clocks the V3D's processors on
  this board is not known; the firmware's measured clock (`GET_CLOCK_RATE_MEASURED`) answers 0, so it cannot be read.
- `dtvclock_core=1` stays off by default. No panic, no GPU fault, the guard never fired.

## 2026-12-20 23:11-23:18 AST (03:11-03:18Z) — a GPU job against the system timer: the V3D works at 1,150 MHz (gpu25, `m27-hw-76` and before)

Two compute loops of known length (16 threads, one per workgroup), their code read from the V3D compiler (`V3D_DEBUG=cs`): `alu` is 8 instructions an
iteration (five, and three branch delay slots), `alu2` 13. Results checked against the same loops computed on the Mac.

| Measure | What | Result |
|---|---|---|
| The kernel's own timer (`csd job ... done in`, from the job's start to its CSD_DONE) | `alu`, 60 million iterations | 1,669,570 to 1,669,572 us with V3D and CORE at 500 MHz (`m27-hw-78`); 1,669,572 to 1,669,577 us with V3D 1,150 and CORE 910 (`m27-hw-79`) |
| `mach_absolute_time` around dispatch and finish (timebase 125/3: the 24 MHz system timer), `m27-hw-76` (`uart_20261220-231133.log`) | `alu`, 30 million | 848.2 and 851.7 ms (predicted at 1,150 MHz: 834.8 ms and fixed costs) |
| the same | `alu2`, 30 million | 1,370.0 ms twice (predicted 1,356.5 ms and fixed costs) |
| the difference | 600 million cycles | 521.8 ms: **1.1499 GHz** |

- **The GPU executes at its maximum, 1,150 MHz, while it works**, and the firmware reports 500 for clock 5: asking it for 1,150 (or CORE for 910) could
  change nothing, which is what `m27-hw-77` to `m27-hw-79` measured. Chess's 32 ms on the GPU a frame are held by something else.
- `alu2` at 60 million iterations (2,713 ms predicted) was stopped at 2.0 s by the driver's job timeout and the GPU reset; the next job failed with it.
  Two runs were slower (1.45, 1.92 s): jobs waiting behind WindowServer's.
- The bench was disarmed at 23:18 after a clean shutdown (and the known halt timeout).

## 2026-12-20 23:26 AST to 2026-12-21 00:40 (03:26-04:40Z) — runtime Metal, OpenGL over Metal, heaps and swizzled views (gpu25, `m27-hw-80` to `m27-hw-82`)

Sets: prelinks `g1-hw41` (kernel w53, the kext of `e8fd8b8`) and `g1-hw42` (the same with `dtvgl=1`), update u50, the reference line (`m27-hw-76`) plus
`dtvmetal_apple5=mtlsrc,Grapher dtvgl=1` and, in `dtvmetal_procs`, the probes (`mtlsrc`), Grapher and `com.apple.WebKit.GPU`.

| Measure | Result |
|---|---|
| `newLibraryWithSource:` in a probe (a kernel compiled at run time, dispatched, read back), `m27-hw-80` | 0.77 s as root the first time, 0.05 s after; the values right. Runtime compilation is not what WebGL and Grapher lack |
| CGL without `dtvgl`, `m27-hw-80` | one renderer, "Apple Software Renderer"; a triangle drawn right in software |
| CGL with `dtvgl=1` and no Apple family, `m27-hw-81` | AppleMetalOpenGLRenderer loaded, then "Unknown GPU!!" and an abort (`GLDDeviceRec::initWithDisplayMask` wants Apple7 or Apple5) |
| CGL with `dtvgl=1` and `dtvmetal_apple5=` (`m27-hw-82`) | renderer "V3D 7.1.10.2", "2.1 Metal - 91.7", framebuffer complete, the clear right, the triangle not drawn: the render pipeline is refused, its functions made by `newFunctionWithGLCoreIR:`, a 76-byte record and not a module |
| Swizzled views (`tools/gpu/metal` probe `swz`, RGBA8 0.2 0.4 0.6 0.8) | (R,G,B,A), (B,G,R,A), (R,R,R,1), (0,G,1,A), each with read() and sample(): 8 of 8 right; keys 0, 0x5020304, 0x1020202, 0x5010300 |
| `MTLHeap` (`tools/gpu/metal/tests/heap_probe.m`) | 24 of 24 checks right |
| WebGL in Safari with the WebKit GPU process on our device | a context, lost at once (`isContextLost` true, `getError` 37442); the GPU process draws CoreAnimation through our device; no ANGLE pipeline is asked for. ANGLE wants Apple1 or Mac2 and hears no to both (to be tried with `dtvmetal_apple2=` naming the GPU process) |

- **A plug-in built without `--arch arm64e` stops WindowServer**: dyld refuses an arm64 bundle in the arm64e WindowServer, Metal finds no device and
  `WSSystemCanCompositeWithMetal` aborts, every 30 s. The first replacement also broke the bundle's seal (a backup left in `Contents/MacOS`). Both
  undone; the bundle in `/Library/GPUBundles` is now the arm64e build of `c30e8c9`, the library that of `627c6e9`, and the old ones are kept in
  `/private/var/tmp/plugsave` and `libdtv-air.dylib.u50`.
- Killing WindowServer twice in a row (to swap the plug-in) left the board's Ethernet silent; the loop could not fetch scripts and the board was
  powered off without a clean shutdown. A later boot replayed the last script left in the TFTP root (a shutdown): the root is emptied before each boot now.
- No panic of ours, no GPU fault.

## 2026-12-21 00:46-01:38 AST (04:46-05:38Z) — WebGL's lost context, 4x MSAA, where a Chess frame goes, Preview and QuickTime (gpu25, `m27-hw-83` to `m27-hw-86`)

| Boot | Prelink, kernel | What was tried | Result |
|---|---|---|---|
| `m27-hw-83` | `g1-hw42`, w53 | the WebKit GPU process on our device, told Apple1 and Apple2 (`dtvmetal_apple2=`) | the WebGL context is lost at once (`isContextLost` true, error 37442); CoreAnimation in the GPU process draws through our device |
| `m27-hw-84` | `g1-hw42` | the same, told Apple1 to Apple5 (`dtvmetal_apple5=`) | still lost at once; ANGLE asks our device for no library and no pipeline; the system log says nothing |
| `m27-hw-85` | `g1-hw42` | `dtvmetal_msaa=mtlsrc,Chess`, the plug-in of `a9b46b7` | `msaa_probe`: 10 of 10, 152 edge pixels strictly between (as on an M4); Chess does not ask for four samples: 206 images, 32 ms of GPU an image, the window moved at 42.5 to 47.5 images a second, as the reference |
| `m27-hw-86` | `g1-hw43`, w54 (patch 0198) | `dtvgpu_jobtime=Chess dtvgpu_jobtime_n=900`; Preview with Metal | 635 jobs of Chess, below; Preview stops in Core Image |

Chess's GPU jobs (`m27-hw-86`, medians over 134 frames; a frame is three render jobs):

| Job | Bin list, render list, BOs | Bin | Render |
|---|---|---|---|
| first | 1,805 bytes, 861, 50 | 1.71 ms (p90 2.16) | 3.68 ms (p90 5.21) |
| second | 1,443 bytes, 597, 75 | 0.75 ms (p90 0.87) | 1.91 ms (p90 2.50) |
| third, the main pass | 1,666 bytes, 777, 86 | 1.17 ms (p90 1.58) | **12.00 ms** (p90 14.43) |

- About 21 ms of the 32 ms a frame the plug-in counts on the GPU are these jobs; the rest is the reflection's blur (compute, about 0.6 ms a
  dispatch), copies, and waiting behind WindowServer's jobs on the one GPU. The main pass's tile rendering is the largest part: fragment work.
  No binner overflow, no failed job.
- **Preview**: without Metal its image view stays white, for a PNG as for a HEIC (`sips` decodes the same HEIC, 3840x2160, in 2 s). With
  Metal, Preview stops: `+[IKImageContentView _clampImageAlphaTo01:]` makes a `CIColorKernel` from a string and Core Image dereferences
  NULL in `CIKernelReflection::consolidate`. A probe that only calls `+[CIColorKernel kernelWithString:]` stops the same way on our device
  and works on an M4; our plug-in is asked nothing between the device and the fault but `supportsFamily: 1007`.
- **QuickTime Player** opens a movie given on its command line and shows its window with the first image decoded (VideoToolbox's decoder
  runs). Without a movie it showed no window in 30 s; the open panel's service logged "listener failed to activate: xpc_error=[1:
  Operation not permitted]", which was first taken for the cause. It is not: `m27-hw-87` shows an Open panel drawn whole (below).
- Safari's start page draws right in the reference configuration (WebKit's GPU process without our device). With our device in the GPU
  process, a page's content is not repainted (the address bar and the title change, the page does not).
- No panic, no GPU fault.

## 2026-12-21 01:40-03:52 AST (05:40-07:52Z) — two hours of applications, the traps counted, Chess's shadow loop unrolled, and the Open panel (gpu25, `m27-hw-87`)

Prelink `g1-hw43` (kernel w54, patches 0001-0198), the reference line (`m27-hw-76`'s), the plug-in of `a9b46b7`; log
`uart_20261221-014008` (the boot began at 01:40).

- **Two hours** (soak script outside the repository, run by the guest's loop): every round opens Calculator, TextEdit, System Settings,
  Activity Monitor, Photos and Chess (playing itself), leaves them a minute and quits them. **34 rounds in 119 minutes, all six up in every
  round**, WindowServer the same process throughout (pid 180), no new crash report, no crash or kill on the console, no panic, no GPU
  fault; the load average after each round 1.3 to 6.9, free memory 497 to 694 MB.
- **The traps counted** (`dtvtrap=1`): at +909 s, 22.9 million (17.6 million `retaa`/`retab`, 1.5 million `braa`/`brab`, 3.5 million
  `blraa`/`blrab`, 82,000 PAC instructions, 144,000 SHA-3); at +7,558 s, 116.7 million (94.7, 6.3, 15.0 million, 366,000, 361,000). Between
  the two, about 14,100 traps a second: at about 235 ns each, 3.3 ms of one core a second, 0.3 %. No FJCVTZS or FRINT32Z in this run (no web page).
- **Chess with the loop cap fixed** (`3d75310`, the library installed during the boot, Chess opened after it): 28 ms of GPU an image in two runs
  (207 and 202 images in 40 s), where `m27-hw-76`, `-79` and `-85` gave 32 to 33 ms. The number of images does not move: Chess draws when
  its pieces move (a `sample` during a game finds it waiting on its engine, the plug-in in 8 of 564 samples); a frame it draws costs 43 to 44 ms
  on the submission thread, 28 of them on the GPU. On the Mac, `fsChess`'s V3D code goes from 267 instructions and 3 loops to 253 and 1.
- **The Open panel works**: a program of ours (AppKit, `NSOpenPanel`) shows it 880x448, visible for 20 s, and the capture has it whole:
  Recents, Shared, Favorites, Documents, Cancel and Open. The "listener failed to activate" line of `m27-hw-85` is not a fault of the panel.

## 2026-12-21 04:06-04:15 AST (08:06-08:15Z) — WindowServer's surfaces drawn in place, measured again (gpu25, `m27-hw-88`)

`m27-hw-87`'s set plus `dtvgpu_import=2` (patch 0189: the GPU draws into WindowServer's IOSurfaces themselves); log `uart_20261221-040648`.
The bench's measure (a window moved for 20 s, then Chess for 40 s):

| | Reference (`m27-hw-85`) | `dtvgpu_import=2` |
|---|---|---|
| Moved window, images a second | 42.5 to 47.5 | 36.8 to 40.0 |
| Run on the submission thread, ms an image | 20 to 21 | 23 to 25 |
| Copy out of each frame, ms | 8.3 to 10.0 | 0 |
| WindowServer's GPU time, ms an image | 27 | 37 |

- The copy goes, and the GPU's time grows by more than it saved: drawing into the imported surfaces costs WindowServer 10 ms an image more
  on the GPU. The picture is right (the capture shows the desktop, Chess and Safari's start page drawn as in the reference). The copy stays.
- No panic, no GPU fault, no failed job.

## 2026-12-21 13:52-14:30 AST (17:52-18:30Z) — the reference again, and WebGL drawing in Safari (gpu25, `m27-hw-89`, `m27-hw-90`)

Prelink `g1-hw43` (kernel w54, patches 0001-0198), update u50, the reference line. `m27-hw-89` (`uart_20261221-135217`) is the
reference as it is; `m27-hw-90` (`uart_20261221-141046`) adds `com.apple.WebKit.GPU` to `dtvmetal_procs` and
`dtvmetal_mac2=com.apple.WebKit.GPU`, with the plug-in of this change installed while the board ran (the old one kept in
`/private/var/tmp/plugsave`). The pages are served inside the board by a small local server (`srv.pl`, 127.0.0.1) and report
to it, so Safari's own results are read; the network guard is unchanged.

| Measure | `m27-hw-89` (reference) | `m27-hw-90` |
|---|---|---|
| Moved window, images a second | 42.0 to 50.2 | not measured (WindowServer kept the old plug-in) |
| Chess, 40 s | 234 images, 25 ms of GPU an image | — |
| Safari's window (warm) | 8.6 s | 1.1 to 11.2 s |
| JavaScript, ms: integers, floats, sort, JSON, DOM | 6,806 · 249 · 232 · 55 · 122 | 6,737 · 259 · 232 · 56 · 118 |
| A page at rest, canvas 2D | 60.1 and 59.3 images a second | 60.1 and 38.9 (first run), 59.9 and 45.9 (second) |
| WebGL in the bench page | the page's script stops at WebGL (nothing in 140 s) | 57.3 images a second (first run), 58.0 (second); `gl_px` 13,13,26 as cleared; no context lost |
| CSS animation, scrolling | never reached | 0.5 and 45.4 (first run: pipelines compiled on first use, 3 to 4 s each), 49.4 and 58.1 (second) |

- **The cause of the lost context**: WebKit's GPU process asks our device `supportsFamily` 2002 (MTLGPUFamilyMac2) and heard no
  (`m27-hw-83`, `-84`); ANGLE takes its Metal backend on macOS only from a device that answers yes there. With
  `dtvmetal_mac2=` naming the GPU process, ANGLE makes its context, compiles its shaders at run time (pipelines `main0`) and
  submits from its `RemoteGraphicsContextGL` queue.
- **The scene known in advance** (`webgl.html`, outside the repository): a cleared canvas, an RGB triangle, a 2x2 texture
  (red, green, blue, white), a white quad and a depth test (yellow drawn first and nearer, magenta after and farther).
  WebGL 1 and WebGL 2 each: 9 of 9 pixels read back with `readPixels` as expected; `WEBGL_debug_renderer_info` names
  "Apple Inc." and "Apple GPU" (Safari's own masked strings); a rotating triangle for 60 s: 3,509 images at 58.5 a second
  (WebGL 1) and 3,513 at 58.5 (WebGL 2), no context lost.
- **What reached the screen**: at first the canvas stayed white while `readPixels` was right: the 256x256 surfaces were taken
  in and never written back, because ANGLE draws into a view of the texture it made from its IOSurface, and a view held no
  surface of its own. A view now writes back through the texture it views (`logs/screen_20261221-142414.jpg`: the scene
  whole, in Safari; about 60 write-backs a second of 256 KB).
- The page repaints while it scrolls (two captures 6 s apart differ, the text drawn in both).
- No panic, no GPU fault, no failed job in either boot.

## 2026-12-21 14:41-15:20 AST (18:41-19:20Z) — the monitor's EDID read, FJCVTZS in the vector, and the desktop with WebGL on (gpu25, `m27-hw-91`, `m27-hw-92`)

`m27-hw-91` (`uart_20261221-144106`): prelink `g1-hw44` (kernel w54 + `DtvEdid`), `m27-hw-90`'s WebGL arguments and `dtvedid=1`.
`m27-hw-92` (`uart_20261221-150441`): prelink `g1-hw45` (kernel w55, patches 0001-0200: 0199 the request's own size in a
firmware call, 0200 FJCVTZS in the EL0 vector), the same plus `dtvjscvt_fast=1`. WindowServer now runs the plug-in of `2a7f2b6`
(Mac2 for the programs named, a view written back through the texture it views).

| Measure | Reference (`m27-hw-89`) | `m27-hw-91` | `m27-hw-92` |
|---|---|---|---|
| Moved window, images a second | 42.0 to 50.2 | 42.5 to 47.3 | 45.3 to 50.5 |
| Chess, 40 s (it draws when its pieces move) | 234 images, 25 ms of GPU | 201, 25 ms | 180, 26 ms |
| JavaScript's integer test (bench page, Safari) | 6,806 ms | — | **3,357 ms** |
| A trapped FJCVTZS (`tools/bench/jscvt-probe`) | about 230 ns | — | **117 ns**, 2,000,058 of 2,000,058 right (FZ off and on) |

- **The EDID**: GET_EDID_BLOCK (0x00030020) is refused by the firmware whether the request is announced as 136 bytes or as 4
  (status 0x80000001); the per-display tag GET_EDID_BLOCK_DISPLAY (0x00030023) answers on display 7, HDMI1, where the PiKVM's
  capture is plugged. The monitor is the capture dongle: "HDMI TO USB", maker HJW, product 0x2130, EDID 1.3, one extension;
  preferred 1920x1080 at 60 Hz (148.5 MHz, +H +V), then 1280x720 at 60, the established 640x480, 800x600, 1024x768 and the
  standard 1280x800, 1280x960, 1280x1024, 1440x900, 1600x900 (and two odd ones, 1128x634 and 256x160). The firmware reports one
  display, 1920x1080, 32 bits, pitch 7680, the framebuffer macOS draws in (its windows span 1920 pixels). The extension block
  was read from display 2, where no monitor is, and came back empty: the driver now keeps the display block 0 came from.
- **FJCVTZS**: with `dtvjscvt_fast=1` the vector computes it before any register is saved (`dtv: FJCVTZS handled in the EL0
  synchronous vector itself`); `dtvtrap=1` counted 32.7 million over the bench page. The other tests of the page do not move.
- No panic, no GPU fault, no failed job in either boot.

## 2026-12-21 15:19-15:42 AST (19:19-19:42Z) — Core Image and OpenGL on the GPU, and HDMI audio that does not start (gpu25, `m27-hw-93`, `m27-hw-94`)

`m27-hw-93` (`uart_20261221-151943`): prelink `g1-hw46` (kernel w55 + `DtvHdmiAudio`), `m27-hw-92`'s line plus `dtvhdmiaudio=2`.
`m27-hw-94` (`uart_20261221-152949`): prelink `g1-hw47` (the same, with a register dump when the audio DMA does not move), plus
`dtvgl=1 dtvmetal_apple5=mtlsrc,Grapher dtvmetal_ci=com.apple.WebKit.GPU,Preview,mtlsrc` and `Preview`, `Grapher`, `mtlsrc` in
`dtvmetal_procs`; the plug-in with the Core Image and OpenGL changes installed while the board ran.

- **Core Image** (probe `ci`, a `CIColorKernel` from a string applied to a colour and read back): with the stitchable
  functions' arguments and return type answered from their AIR (`dtvmetal_ci=`), `kernelWithString:` makes its kernel,
  Metal stitches Core Image's program (`newLibraryWithStitchedDescriptor:` made, one graph) and the compute pipeline runs on
  the V3D: pixel **8 34 81 255**, the same as an M4 running the same probe (0.2, 0.4, 0.6 in sRGB, taken to linear).
  Without the change the probe stopped in `CIKernelReflection::consolidate` (`m27-hw-86`, `-90`).
- **Preview** shows a PNG (`logs/screen_20261221-153521.jpg`) and a HEIC (`logs/screen_20261221-154019.jpg`) whole, drawn
  through Core Image on our device; the HEIC fills tile by tile in about 75 s.
- **OpenGL** (`dtvgl=1`, probe `gl`, a CGL context, a clear and a triangle read back): renderer "V3D 7.1.10.2", the triangle's
  centre **0 255 0 255** and the corner 255 0 0 255, as asked. Apple's renderer gives GLCoreIR records, converted on the board
  by Apple's own converter: the fixed-function fragment record (tag 2, 76 bytes) into 2,800 bytes of AIR in 37 ms, the vertex
  one (tag 1, 228 bytes) into 2,752 in 1 ms. Grapher opens and stops at its template chooser (no input could be sent to it).
  With `dtvgl=1`, Chess, reopened at login, aborted ("Unknown GPU", as in `m27-hw-81`: a program that touches OpenGL must
  be named in `dtvmetal_apple5=`), so `dtvgl` stays out of the reference.
- **HDMI audio** (`dtvhdmiaudio=2`): the driver finds the picture on HDMI1 (hot-plug 1, TMDS 148.5 MHz from the PHY and rate
  manager), programs MAI, InfoFrame, N 6144 and CTS 148500, and starts DMA40 channel 10 on DREQ 17 (the firmware's device
  tree). The DMA reads 64 frames ahead and stops, paused on its DREQ (`cs` 0x01fa0061: active, write and DREQ paused); the
  MAI reads enabled, its FIFO empty and not busy (`ctl` 0x3428), format 0x20900, divider 0x8ca00 (108 MHz / 2250), the HDMI
  audio registers as Linux and Pectin write them, the DVP gates open. Opening the DVP gate again and the MAI thresholds of the
  steppings before D0 change nothing: the MAI asks for no sample. No sound reaches the PiKVM's capture (its USB audio input,
  48 kHz stereo, read by a script of ours: silence at -42 dBFS). The EDID's extension, now read from the right display,
  says the sink is HDMI and takes basic audio.
- No panic, no GPU fault, no failed job.

## 2026-12-21 15:47-16:04 AST (19:47-20:04Z) — the first sound on HDMI, fed by the processor (gpu25, `m27-hw-95`, `m27-hw-96`)

`m27-hw-95` (`uart_20261221-154707`): prelink `g1-hw48` (`DtvHdmiAudio` with a third experiment, `DtvMobileFramebuffer` with
`dtvfbmode=1`), the reference plus WebGL, `dtvjscvt_fast=1`, `dtvedid=1`, `dtvmetal_ci=Preview`, `dtvhdmiaudio=2`,
`dtvfbmode=1`. `m27-hw-96` (`uart_20261221-155810`): prelink `g1-hw49` (a fourth experiment), the same without `dtvfbmode`.

- **The MAI takes samples; only its DREQ is missing.** With the DMA paused, 48 words written into the MAI's FIFO by the processor
  are gone within 2 ms, and the MAI then flags data late (`ctl` 0x3028, then 0xb428): it consumes at the audio rate, and the DMA
  waits on a DREQ 17 that never comes.
- **The tone on HDMI** (experiment 4): the processor feeds the ring's 1 kHz tone to the FIFO whenever it is not full, for 30 s:
  2,879,986 words, **47,999 frames a second**. The PiKVM's capture dongle, read through its USB audio input by a script of the bench
  (`kvmcap.py`, `libasound` through `ctypes`, nothing installed), recorded for those 30 s both channels at **-23.0 dBFS RMS** (the
  tone is -20 dBFS peak) with **1,634 to 1,638 at 1 kHz** (a Goertzel filter, expected 1,638.5 for that amplitude) and nothing
  at 500 Hz or 2 kHz; silence (-42 dBFS) before and after. The first sound out of the board's HDMI under macOS. One core is busy
  feeding it: this is a proof of the path, not a driver; the DMA's pacing (the DREQ) and Core Audio are next.
- `dtvfbmode=1`: `DtvMobileFramebuffer: announced mode 1920x1080@60, 60x34 cm` (instead of 1280x800, 29x18 cm); macOS draws
  1920x1080 either way, System Settings shows "Built-in Display" with no mode list, the moved window 35.8 to 44.8 images a second
  (42.0 to 50.2 in the reference): not taken into the reference.
- No panic, no GPU fault, no failed job.

## 2026-12-21 16:04-19:16 AST (20:04-23:16Z) — three hours of applications and Safari with WebGL on (gpu25, `m27-hw-97`)

Prelink `g1-hw49` (kernel w55, patches 0001-0200), update u50, the reference line plus WebGL (`com.apple.WebKit.GPU` in
`dtvmetal_procs`, `dtvmetal_mac2=com.apple.WebKit.GPU`), `dtvjscvt_fast=1`, `dtvedid=1` and `dtvmetal_ci=Preview`, and the
plug-in with the Core Image and OpenGL changes (`15894dc`) in WindowServer and every program; log `uart_20261221-160429`.

The soak script (outside the repository) ran by the guest's loop for 10,800 s: each round opens Calculator, TextEdit, System
Settings, Activity Monitor, Photos and Chess (playing itself), then Safari on `webgl.html?v=2` (the known scene, then a rotating
triangle for 30 s) and on the bench page, then quits them all.

| | Result |
|---|---|
| Rounds | **60 in 10,900 s** (3 h 02), about 162 s each |
| Applications | all six up in every round |
| WindowServer | the same process from the first round to the last (pid 179) |
| Crash reports | **none new** (the reports' count unchanged); no `dtv crash:` line on the console |
| Panics, GPU faults | **0, 0** (the console has only the known "Halt/Restart Timed Out" of the shutdown at the end) |
| WebGL 2, each round | the scene 9 of 9 right in **60 of 60** rounds, no context lost, 56.9 to 57.9 images a second |
| JavaScript's integer test | 3,324 to 4,027 ms |
| Free memory after each round | 555 to 1,001 MB |
| The bench page | finished within its 150 s in 5 rounds of 60: the CSS animation runs at about 1 image a second at the start of every Safari launch (CoreAnimation's config variants made again by each new GPU process: "variants 61 in 3,229.9 ms", 6 disk-cache hits) |
| After the soak (`measure-desktop.sh`) | moved window 38.3 to 44.0 images a second (42.0 to 50.2 after a fresh boot), Chess 214 images in 40 s, 26 ms of GPU an image |

- WebGL in Safari, FJCVTZS in the vector, the EDID read and Core Image's stitchable reflection held three hours of use: no
  panic, no GPU fault, no crash.

## 2026-12-21 19:16-20:01 AST (23:16-00:01Z) — `afplay` heard on HDMI, whole (gpu25, `m27-hw-98` to `m27-hw-101`)

The reference line of `m27-hw-97` plus `dtvhdmiaudio=`, kernel w55, update u50; the tone is a 20 s, 1 kHz stereo file at -20 dBFS
peak played by `afplay` through the Core Audio plug-in `tools/audio/hdmi` ("Raspberry Pi HDMI", made the default output), recorded
by the PiKVM's capture dongle (expected: -23.0 dBFS RMS, 1,638.5 at 1 kHz).

| Boot | What changed | Result |
|---|---|---|
| `m27-hw-98` (`uart_20261221-191650`, `g1-hw50`) | `dtvhdmiaudio=3`: the ring shared with the plug-in, fed by a thread call | Core Audio runs the device, **no sound**: the driver never called `registerService()`, so the plug-in found no service |
| `m27-hw-99` (`uart_20261221-194136`, `g1-hw51`) | the service registered; the plug-in's `Info.plist` names the user client (`AudioServerPlugIn_IOKitUserClients`) | **sound, with holes**: 40,528 to 47,818 frames a second, the 1 kHz component 0 to 1,638 from one second to the next |
| `m27-hw-100` (`uart_20261221-194838`, `g1-hw51`) | `dtvhdmiaudio=2`, a burst length of 3 in the DMA's control block, as Linux writes | no change: the DMA reads 64 frames and stops, waiting for its DREQ; the processor alone feeds 48,001 frames a second |
| `m27-hw-101` (`uart_20261221-195401`, `g1-hw52`) | the feed on a time-constraint thread, every 150 us, which logs nothing itself | **the tone whole**, below |

`m27-hw-101`, three plays, the last two with Chess open:

| | Alone | With Chess, 1 | With Chess, 2 |
|---|---|---|---|
| Level recorded, each full second | -23.0 dBFS, both channels | -23.0 dBFS | -23.0 dBFS |
| 1 kHz component | 1,628 to 1,638 | 1,635 to 1,638 | 1,633 to 1,638 |
| 500 Hz, 2 kHz | at most 3.7, 1.1 | at most 0.2, 0.1 | at most 1.3, 0.6 |
| Wakes that found the FIFO empty | 0 | 0 | 0 |
| Longest time between two bursts | 349 us | 418 us | 316 us |

- The MAI's FIFO holds about 0.5 ms. A thread call re-armed every 100 us came later than that several times a second, and the
  driver's own line on the serial console, once a second, takes longer than the FIFO lasts. The thread sleeps between bursts; its
  cost is **not measured**: `top` reports 0.0 % of system time on this kernel, whatever runs.
- With Chess open the ring ran empty for one to four frames four times in 40 s (Core Audio's side late): not visible in
  the recorded level.
- The DMA stays without its DREQ: burst length, thresholds and clock gate are ruled out (`m27-hw-94`, `-100`).
- The variants cache of CoreAnimation (`dtvmetal_varcache=1`, tried in `m27-hw-98` before it had an argument): 37 to 52 hits for
  57 to 65 misses an interval at Safari's second launch, 31 ms a variant instead of about 53, the CSS animation unchanged at 1.3
  images a second. Off by default.
- No panic (the known "Halt/Restart Timed Out" at the shutdowns apart), no GPU fault.

## 2026-12-21 20:03-20:11 AST (00:03-00:11Z) — the updated reference, measured (gpu25, `m27-hw-102`)

Prelink `g1-hw52` (kernel w55 and the drivers of `843c713`), update u50, the line of `m27-hw-97` without `dtvhdmiaudio`; log
`uart_20261221-200319`, capture `screen_20261221-201036`. Ready for scripts at +218 s.

| | `m27-hw-102` | `m27-hw-89` (the afternoon's first boot) |
|---|---|---|
| Moved window, images a second | 41.5 to 46.3 | 42.0 to 50.2 |
| Chess, 40 s | 220 images, 26 ms of GPU an image | 234 images, 25 ms |
| Panics, GPU faults, crashes | 0, 0, 0 | 0, 0, 0 |

- Without its argument `DtvHdmiAudio` writes no line and the null device stays the default output.
- The only panic on the console is the known "Halt/Restart Timed Out" of the shutdown.
- Preview, left open by an earlier boot, came back at login and stayed on the desktop during the measure.

## 2026-12-21 20:24-22:12 AST (00:24-02:12Z) — sound by DMA, a volume that acts, six resolutions, Grapher, and Safari's CSS (gpu25, `m27-hw-103` to `m27-hw-113`)

Kernel w55, update u50, the reference line plus, from `m27-hw-109` on, `dtvhdmiaudio=3 dtvfbmodes=1 dtvgl=1
dtvmetal_apple5=Grapher,glwin`; drivers up to `g1-hw59`. `m27-hw-113` is the boot set of `-111`, with the final plug-in.

| Boot | Log | What it showed |
|---|---|---|
| `m27-hw-103` | `uart_20261221-202400` | the HVS's revision is 0x54, a D0; with its DREQ, 13, **the DMA plays** the tone |
| `m27-hw-105`, `-107` | `-203158`, `-204901` | the counted ramp through the DMA |
| `m27-hw-108` | `-205845`, `-210125` | Core Audio through the DMA (the first of the two was cut short when the bench's Mac lost its session, below) |
| `m27-hw-109` | `-211043` | sound measured, 1280x720 and 1024x768 shown, an OpenGL window; Grapher's 3D took the window server down |
| `m27-hw-110` | `-212738` | all sizes shown; Grapher's torus drawn for the first time, then the window server down |
| `m27-hw-111` | `-214319` | the new shader library's first boot; the window server down once more by Grapher |
| `m27-hw-112` | `-215219` | the old way of the variants, the reference; **Grapher stable** |
| `m27-hw-113` | `-220130` | the new way, measured against it; sound with Grapher drawing |

**Sound.** A triangle wave played by `afplay` through Core Audio, recorded by the PiKVM's capture dongle:

| | Alone, a mode change in the middle (`-109`) | With `Toroid.gcx` drawing (`-113`) |
|---|---|---|
| Frames a second recorded | 47,975.5 | 47,974.4 |
| Largest step | 2 (the wave's is 1) | 2, but for one jump 96 frames after the recording began |
| Frames silent, underruns (driver) | 0, 0 | 0, 0 |
| Longest gap between two steps of the feed | 4.5 ms | 5.0 ms |
| Processor, a second | about 5 ms | about 5.4 ms |

Volume, the 1 kHz tone: -23.0 dBFS at 100 %, -30.5 at 75, -41.1 at 50, -59.2 at 25, digital silence muted, -23.0 at 100 again.

**Resolutions.** Changed by a program through CoreGraphics; every list taken by the HVS within two or three frames, photographed
at 1920x1080 on the wire: 1280x720 (`screen_20261221-211613`), 1024x768 (`-211651`, `-213219`), 1440x900 (`-213202`), 1280x800
(`-213207`), 1600x900 (`-220036`), back to 1920x1080 (`-213225`). System Settings was not opened.

**Safari's CSS animation**, old way (`m27-hw-112`, `dtvmetal_varslow=1`) against new (`m27-hw-113`):

| | Old | New |
|---|---|---|
| The browser benchmark, 24 boxes, images a second over 6 s, longest gap | 0.9 to 1.7, 1,810 to 3,204 ms (the day's earlier boots) | **44.3**, 205 ms; again 42.1, 184 ms |
| The same boxes alone on a page: first 2 s, longest gap | 4.5, 1,535 ms | 6.0, 781 ms; again 4.5, 676 ms |
| ... then | 18.5 to 22.5 | 17.0 to 22.0 |
| Translucent boxes of 90 px: first 2 s, then | 1.0, then 3.5 to 7.0 | 1.0, then 4.0 to 7.0 |
| A variant in WebKit's GPU process | 50 ms (20 in 1,000.6 ms) | 1.0 ms (828 in 856.7 ms) to 16 ms (28 in 447.1 ms) |

- The benchmark's old figures are not from `m27-hw-112`: the benchmark was run on the new way only this evening.
- The two small pages say what is left: the first second still waits for shaders, and translucent boxes cost about 140 GPU jobs a
  frame, each waited for.
- WindowServer's footprint after two benchmarks: 308 MB.

**Grapher.** `Toroid.gcx` turns (`screen_20261221-215848`), `Primitives`, `Torus-Knot`, `Contours` (3D) and `Bessel Functions` (2D)
are drawn (`-215914` to `-220010`). 10,742 draws and 10,733 compute jobs in 2.07 s, about one image a second; 2,048 to 4,095 GPU
handles in use of 8,190, no refusal. Three window server crashes before that, all at the first allocation refused to it once
Grapher held 7,800 handles; the causes and the four corrections are in `docs/research/2026-12-21-gl-drawable.md`.

- **Three power cuts without a halt** (`m27-hw-109`, `-110`, `-111`): after the window server's crash macOS asked at the login
  window whether `curl` may use the local network, which stopped the script loop, and nothing here can click. The system was idle
  each time; the next boots were normal.
- **The bench's Mac lost its login session at 20:59:32**: a test of the OpenGL drawable crashed its window server. The call is out
  of the code, and the tests of that code now run where the window server cannot be reached.
- `locationd` crashed at the start of some boots, as earlier. No panic but the known "Halt/Restart Timed Out" of two shutdowns
  (`-105`, `-107`), no GPU fault.

## 2026-12-21 23:05 to 2026-12-22 AST — the night of daily use: the web through a relay, the GPU's queue, an endurance

All sets are netboot sets on the same SSD (macOS 27.2.1 from the USB SSD, four cores at 2.4 GHz, 1920x1080 on HDMI). The Pi's
clock shows four hours less than the bench's.

| Set | Log (`logs/uart_…`) | Kernel, prelink | What it was for | What it showed |
|---|---|---|---|---|
| `m27-hw-111` | `20261221-230530` | w55, `g1-hw59` | the figures of the start | moved window 44 to 48 images a second; translucent boxes 6.5; CSS animation 42 to 44 (earlier the same evening); Toroid 1.0 to 1.4; Chess aborted on this set |
| `m27-hw-114` | `20261221-234631` | w56, `g1-hw60` | GPU handles and memory kept for WindowServer | five attacks refused, the same WindowServer after them; renamed textures and direct reading: boxes 14, Toroid 3.3 |
| `m27-hw-115` | `20261222-001314` | w58, `g1-hw62` | the bench's loop, the relay | the loop lives through the death of WindowServer; the fault was a TFTP server that mixes files while a transfer is left open |
| `m27-hw-116` | `20261222-003036` | " | the daily profile's audio, no program named | one output, HDMI by default; Safari, Grapher, Chess and Preview open with `dtvmetal_auto=31` |
| `m27-hw-117` | `20261222-004718` | w59, `g1-hw63` | ten web sites, three bad certificates | all shown, all refused; **the root disk left one read without an answer for 5 s** (00:52) and WebKit died; SecurityAgent dies every 15 s at the login window |
| `m27-hw-118` | `20261222-010417` | " | the last change of a window | shown 3 times of 3 (0 to 2 before); the moved window falls to 23 |
| `m27-hw-119` | `20261222-011634` | " | the GPU's queue and the fence | boxes 17, Toroid 4.3; 34 minutes of mixed use, 277,499 GPU jobs, none failed; the login window is drawn after WindowServer's death |
| `m27-hw-120` | `20261222-015337`, `-020132` | w60, `g1-hw65` | the GPU's write-back, the pace of the frames | moved window 27 (pace alone), then 50 to 55 with both; Chess 243 and 251 images in 40 s; boxes 20 to 23; CSS 43 to 45; Toroid 4.3 |
| `m27-hw-120m` | `20261222-021624` | w61, `g1-hw66` | the `minimal` profile, no argument added; the USB recovery | the desktop, six applications open; no OpenGL and no HDMI sound, as the profile says |
| `m27-hw-121` | `20261222-022255` | " | the `daily` profile, no argument added | **a black screen**: the loader found no framebuffer in the firmware's log (one boot in 256, mended) |
| `m27-hw-122` | `20261222-023026` | " | the same candidate with the mended loader | the desktop; the volume, the HDMI output and the proxy kept over the restart; six applications; WebGL 58.9 images a second; Wikipedia through the relay in 8 s; then 23 minutes of mixed use, 6 rounds, 377,320 GPU jobs, none failed; boxes 21.5 to 23.5, Chess 248, the moved window 26 to 30 with the glass windows of the run still open |
| " | `20261222-030648` | " | the same, a fresh desktop | the moved window 49 to 55, with moments at 30; Chess 237 |
| " | `20261222-031503` | " | the module before the last one (`gpuout1`), a check | about nine minutes lost: the figures of Chess had been read as those of the moved window, and the last module (`gpuout2`) was wrongly suspected; it was put back |
| " | `20261222-031942` | " | **the endurance**: the `daily` profile, no argument added, begun at 03:23 for 8 h 30 | **held to its planned end, 30,631 s (8 h 30), 131 rounds** of six applications, Grapher, WebGL, CSS, two sites, the HDMI sound and a moved window; 7.4 million GPU jobs, none failed; no panic, no crash report, no step out of time, the same WindowServer; 60.4 °C at most; the memory of the kernel and of WindowServer, the GPU handles and the swap level; a clean halt by itself at 11:54. The judge says BAD for one count, the processes: 283 after macOS quit its idle services in the fourth round, 351 two hours later, 382 at the end. The 308 that the halt names have 272 different names, 257 of them once: services of macOS, among the last ones started the rare ones (`mapspushd`, `photoanalysisd`, `gamecontrollerd`); the names that repeat most are `distnoted` (17) and `cfprefsd` (8). None is a program of the endurance |
| `m27-hw-123` | `20261222-115506` | w63, `g1-hw68` | `dtvgpu_quick=3`, against `m27-hw-122` | Toroid 21,857 compute dispatches a second for 18,006 (+21 %); the boxes, the moved window, Chess, WebGL and CSS the same; no panic, no GPU fault; one run each |
| `m27-hw-122` | `20261222-121231` | w61, `g1-hw66` | the reference of that comparison | as above |
| `m27-hw-124` | `20261222-122712` | w70, `g1-sb8` | the everyday profile on the kernel of the security work; the two small iSC volumes made on the SSD | the desktop; a copy of the container kept in the guest |
| `m27-hw-125` | `20261222-123309` | " | **the first run of Apple's six security modules on the board** (`dtvapplesec=255`, SIP lifted) | no panic; stopped at about +120 s on the console: `opendirectoryd` answers nobody and its clients stop one after another; power cut |
| `m27-hw-127` | `20261222-124516` | " | the same, with the bench's loop started first | **the session opens at +132 s**; `vaults.sh`: 7 protected folders set aside, 10 good |
| `m27-hw-128` | `20261222-125527` | " | strict (SIP on, no `ipc_control_port_options`, no `dtvsbcheck`) | did not start: the serial port was still held by the run before |
| " | `20261222-130054` | " | the same | **the strict session opens on the board**; `secparity`: 54 checks as on a Mac, 5 not; some thirty dialogs "differs from previously opened versions" |
| `m27-hw-129` | `20261222-131206` | w71, `g1-sb9` | the everyday profile, patches 0219 and 0220 | ready at +127 s for about +187 s before the iSC volumes; `containers.sh`: 119 records mended |
| `m27-hw-130` | `20261222-131642` | " | strict | `secparity`: **56 checks as on a Mac, 3 not** (`wx-*` mended); a few dialogs left; the account directory silent for more than 20 s, its stacks taken |
| `m27-hw-129` | `20261222-132323` | " | everyday, the repair again | 72 more records (the services' homes, the two fields in the other order) |
| `m27-hw-131` | `20261222-132716` | " | the six modules, SIP lifted | 21 protected folders good; **a mistake of the bench**: a second pass renamed 57 files inside good ones |
| `m27-hw-130` | `20261222-133326` | " | strict | no dialog left but one crash report (`SafariLinkExtension`); Safari refused by its launch constraint |
| `m27-hw-131` | `20261222-134121` | " | SIP lifted | 49 of the 57 files put back, 2 kept aside on purpose, 6 were cache folders that no longer exist |
| `m27-hw-130` | `20261222-134832` | " | strict | the second answer of the account directory takes about 41 s |
| `m27-hw-129` | `20261222-135503`, `-140706` | " | everyday | `guard-cryptex.sh`: 8,150 files of the cryptex OS and 3,254 of App guarded |
| `m27-hw-132` | `20261222-140110` | w72, `g1-sb10` | strict, patches 0221 and 0222, `dtvbgwcel=175000 dtvbgwin=12000` | **Safari opens in 11.6 s**; WebKit's helpers still refused (the cryptex OS was not guarded yet) |
| " | `20261222-141052` | " | the same, both cryptexes guarded | **WebKit runs in Apple's Sandbox**: the page and its script run, no launch constraint broken, no crash; no WebGL: the Sandbox refuses our Metal plug-in to WebKit's GPU process |
| `m27-hw-133`, `-132` | `20261222-141731`, `-142204`, `-142658`, `-143137`, `-143622`, `-144107` | w72, `g1-sb10` | strict, without and with the larger background share, in turn | ready at +130, +183, +131, +131, +131 and +132 s; the slowest answer of the account directory 25.3, 5.1, 28.5, 45.2, 40.7 and 48.1 s: no gain; no panic; `locationd` died at its start in two of the six, `ManagedClient` and `mediaanalysisd` once each, an AppKit service in four, as the session closed |
| `m27-hw-134` | `20261222-144656` | w72, `g1-sb10`, a new loader | everyday; the seed from the hardware generator | `random:  rng200`, about 1 ms; ready for the bench at +117 s; `lskdd` never started, `mobileactivationd` ends with 78 eight times (its files are hidden by `dtvhidepath`), `dasd` at 57 % of a core just after the login |
| `m27-hw-136` | `20261222-150324` | w73, `g1-sb11` | everyday; a USB transfer sleeps until its interrupt | interrupts go missing (64 in 8 s, then three in a row): the waits poll again by themselves, no harm done |
| `m27-hw-138` | `20261222-151202` | w73 (second build), `g1-sb11` | everyday; *Event Handler Busy* cleared before each sleep | one interrupt missing in nearly three minutes of reads; 1 MiB reads at 175 to 198 MB/s, 14 to 15 % of the processors in use |
| `m27-hw-139` | `20261222-151823` | " | the same with `dtvusb_sleep=0` | 168 to 194 MB/s, 27 to 34 % in use |
| `m27-hw-140` | `20261222-152734` | w74, `g1-sb12` | everyday; the SHA-512 instructions emulated | the four give a Mac's answers; `CC_SHA512`, `shasum` and `openssl` right, without a trap |
| `m27-hw-141` | `20261222-153716` | w74 (second build), `g1-sb12` | everyday; the Metal plug-in with the memory answer, held surfaces, pipelines without a fragment function, `frexp` | the comparison of `m27-hw-122` again, nothing lost: translucent boxes about 22 images/s, CSS animation 38 to 45, Toroid 18,000 compute jobs a second, WebGL 58.6 images/s, a moved window 30 to 53 once under way; no panic, no GPU fault, no crash; one USB interrupt missing in ten minutes |
| `m27-hw-142` | `20261222-154819` | the same as `-141` | strict | ready at +121 s; the security bench as before, 56 of 59 lines like a Mac; Safari's window in 11.1 s, still no WebGL; one USB interrupt missing in five minutes; no panic, no GPU fault |
| `m27-hw-143` | `20261222-164104` | w74 (second build), `g1-sb12` | everyday with `dtvgpu_quick=3`, against `m27-hw-141` | the second trial: Toroid about 22,300 compute dispatches a second for 18,000 (+24 %); translucent boxes 17 to 23.5 images/s, then 21 to 23.5; WebGL 58.1; a moved window 30 to 51; Chess the same; no panic, no GPU fault; `locationd` died once at +104 s, as in some starts before. **The `daily` profile takes the setting.** The empty "Hardware" volume of the trial of `m27-hw-51` deleted by its UUID, a copy of its files kept in the guest; the iSC container's own "Hardware" stays |
| `m27-hw-144` | `20261222-175043` | w75 (patch 0225), `g1-sb13` | strict; may WebKit's GPU process map our driver? | it does, and the rule's five cases hold; WebGL 1 and 2 pass nine checks of nine at 32 to 35 images/s, but drawn by the processor (softpipe); 56 of 59 security lines like a Mac |
| `m27-hw-145` | `20261222-180010`, `-181025` | the same, library of `u66` | strict; a key without `pipe()` or `/dev/null` | first start: SIP refuses the update of the driver (4 files), so the old library again. Second start, after `-146`: the GPU's client opens, then `fcntl` 67 is refused; still the processor, 31.5 images/s |
| `m27-hw-146` | `20261222-180444` | the same | everyday; installs `u66` | 26 files installed, none refused; WebGL 59.1 images/s; Toroid 20,800 to 22,400 compute dispatches a second; no panic, no GPU fault |
| `m27-hw-147` | `20261222-182045` | the same, library of `u67` | strict; `dup()` in place of `F_DUPFD_CLOEXEC` | drawn by the GPU at last, nine of nine, but 24 and 27 images/s: 1,300 reports of the Sandbox on the serial port in one run |
| `m27-hw-148` | `20261222-181611`, `-183328` | the same | everyday; installs `u67`, then the final library against `-146` | 26 files installed, none refused; WebGL 57.9 images/s; Toroid 20,900 to 22,400 compute dispatches a second, no GPU job failed; no panic in the second start. In the first, `Halt/Restart Timed Out` 30 s after `CPU halted`, the volumes unmounted: the bench had not cut the power yet |
| `m27-hw-149` | `20261222-182629` | the same | strict as `-147`, without `sb_serial_reporting=1` | **WebGL under Apple's Sandbox at a Mac's pace: 57.0 and 58.3 images/s, WebGL 2 58.7, nine of nine**; the five cases again; 56 of 59 like a Mac; `PerfPowerServices` takes most of a core at rest; no panic, no GPU fault |
| `m27-hw-150` | `20261222-190110` | w75, `g1-sb14` (SMC client named `AppleSMCClient`) | strict; does `PerfPowerServices` still loop? | no: 1.89 s of processor in 10 min 53 s, where it took 85 to 92 % of a core |
| `m27-hw-151` | `20261222-185327` | the same | everyday; the draws of NotificationCenter traced (Q189) | the draws and their shaders recorded, then studied on the Mac: Mesa patch 0026 |
| `m27-hw-153` | `20261222-190550` | the same, `u68` (Mesa 0026) | everyday; the widgets | **the widgets are right**; WebGL 58.4 images/s; `PerfPowerServices` 1.84 s |
| `m27-hw-155` | `20261222-191843` | the same, `u69` (Mesa 0027) | everyday; the icons composed anew | widgets right, icons still noise: a draw that samples its target was not their cause |
| `m27-hw-156` | `20261222-192500` | the same | everyday; `iconservicesagent` traced draw by draw | recorded; the trace did not say the blending: made fuller for `m27-hw-157` |
| `m27-hw-157` | `20261222-193230`, `-193811` | the same, `u70` then `u71` (a fuller trace) | the same question | the strips of `path_distance` and `path_exterior` carry the index 65535, which our library took for a vertex |
| `m27-hw-159` | `20261222-194612` | the same, `u72` (strips cut) | everyday; the icons composed anew | **the shapes are right**, small 8-pixel dashes are left; WebGL 59.0 images/s, nine of nine; Toroid 20,000 to 21,000 compute dispatches a second |
| `m27-hw-160` | `20261222-195304` | the same | the same with the trace; then 1,600 surfaces filled by the GPU and read back | no dash under the trace; without it 3,015,593 lines of 64 bytes of 3,276,800 read as zero: the kernel did not maintain the caches |
| `m27-hw-161` | `20261222-200740`, `-202514` | w76 (patch 0226), `g1-sb15`, `u72` | everyday; the same test, the icons, the speed | **0 line of 3,276,800 at zero, the icons composed anew are right**, and still after a restart; WebGL 58.0 images/s; Toroid about 22,000; translucent boxes 21 to 23.5, opaque 35 to 45; a moved window 31 to 34 images/s, then 34 to 40, over a Finder window left open (`m27-hw-163`); no panic, no GPU fault |
| `m27-hw-162` | `20261222-202017` | the same | strict | widgets and icons right; WebGL 57.6 images/s, nine of nine; `PerfPowerServices` 2.1 s of processor in all; 56 of 59 like a Mac, the same three names; no panic |
| `m27-hw-163` | `20261222-203826`, `-210013` | as `m27-hw-161`, with `dtvgpu_prof=1` | everyday; what do the caches of patch 0226 cost a moved window? | 0.16 ms an image; 34 to 38 images/s over the active Finder window, 47.9, 36.7 and 45.7 with the Finder stopped; no panic |
| `m27-hw-164` | `20261222-204655` | the same with w75, `g1-sb14` (without patch 0226) | the same | 33 to 34 images/s over the Finder window, 41.0, 42.5 and 44.2 with the Finder stopped: **the patch costs nothing that shows**; no panic |
| `m27-hw-165` | `20261222-221701` | w77 (patch 0227), `g1-sb16`, `u72` | everyday with `dtvfbring=1`; three buffers and a flip in the place of the copy to the console's frame | **a swap held 0.8 to 3.8 ms for 6.7 to 6.9**; a moved window 49.3, 53.9 and 44.1 images/s over an inactive Finder window, 53.2 and 54.5 over the bare desktop; the cursor right, without a trace; 1280x720, 1024x768, 1600x900 and back right; WebGL 58.9 images/s, nine of nine; Toroid 21,900 to 22,900; translucent boxes 22 to 23, opaque 37 to 42.5; ended by a panic asked for |
| `m27-hw-167` | `20261222-223202` | the same | the witness: without `dtvfbring` | 30.2, 29.9 and 30.0 images/s over the Finder window, 38.5, 36.2 and 36.3 over the bare desktop; a panic asked for at the end leaves the desktop on the screen, without a text |
| `m27-hw-169` | `20261222-224208` | w78, `g1-sb17`, `u72` | `dtvfbring=2`: the GPU's jobs beside the copy | 51.7, 49.0 and 48.8, then 53.3, 51.3 and 53.6: **no gain over `dtvfbring=1`**; WebGL 58.1, Toroid 22,000, translucent boxes 22 to 23.5, opaque 36 to 44; the halt leaves the last picture whole; no panic |
| `m27-hw-171` | `20261222-225313` | w78, `g1-sb17`, `u72` | strict, with `dtvfbring=1` | the picture right; a moved window about 41 images/s; WebGL 58.4 images/s, nine of nine; no panic |
| `m27-hw-172` | `20261222-230217` | w78, `g1-sb18` (counts the surfaces), `u72` | the everyday profile as committed | 47.1, 51.9 and 51.7 images/s over the Finder window, 47.1, 53.0 and 54.5 over the bare desktop; WebGL 59.1, nine of nine; the surface of the swap before never comes back; no panic |
| `m27-hw-173`, `-174` | `20261222-231033`, `-231821` | w78, a throwaway probe in the kext | everyday; what state does the firmware leave the HEVC decoder in, and what starts its clock? | the block answers, untouched; clock 11 stays off when only its state is set, and is on once its rate is asked for (910 MHz, its maximum). In `-174`, Apple's software decoder: 1920x1080 8-bit 236 pictures/s at most, 10-bit 99, 3840x2160 56; no panic |
| `m27-hw-175` | `20261222-232616` | the same | strict; an endurance | cut by us in its first round for the next trial |
| `m27-hw-176` | `20261222-233522` | w78, `g1-cprobe` | everyday; why are the greys and the round buttons of inactive windows gone? | HDMI1's AVI packet says VIC 16 with no quantization (levels of 16 to 235) and its colour matrix is off: 0 to 255 is sent |
| `m27-hw-177` | `20261222-234047` | w78, `g1-sb19`, `dtvhdmirange=1` | everyday; the matrix on | the levels right, the three colours turned by one |
| `m27-hw-178` | `20261222-234623` | w78, `g1-sb20` | the same with the matrix's rows turned back | **the colours and the levels right, the round buttons of inactive windows seen** |
| `m27-hw-179` | `20261222-235216` | w79 (patches 0228, 0229), `g1-sb21` | everyday with `dtvhdmirange=1 dtvfbident=1 dtvisa=3` | a panic as the kext loads: its class `DtvWatchdog` was the kernel's too; renamed, `tests/test_kext_classes.py` |
| `m27-hw-180` | `20261222-235809` | w79, `g1-sb22` | the same | `isa_guest`: 44 checks, none wrong; the display's own maker, product, name and year; the fan steady at one reading a second; the colours right; no panic |
| `m27-hw-181` | `20261223-000449` | w79, `g1-sb22` | strict | the endurance of the strict profile, stopped at 7 min for the next lots: WebGL nine checks of nine |
| `m27-hw-182` | `20261223-001241` | w79, `g1-sb23`, `dtvhevc=1` | everyday; the first film by the chip's HEVC decoder | the pictures come, then a panic as the first session closes: the session core's callbacks had no context |
| `m27-hw-184` | `20261223-001753` | w79, `g1-sb24`, `dtvhevc=1` | everyday | **four films decoded by the chip, every picture the software decoder's bit for bit**; 368, 272 and 85 pictures a second; twenty programs killed and twelve damaged films, no panic; Safari plays with it |
| `m27-hw-186` | `20261223-002800` | the same | SceneKit's own calls, traced | its shaders declare buffers they do not read; it is right not to bind them |
| `m27-hw-187` | `20261223-003652` | w79, `g1-sb24`, module `u74` | strict | the decoder under Apple's Sandbox: the same checksums, Safari's GPU process opens it |
| `m27-hw-188` | `20261223-004036`, `-004659` | the same | everyday | SceneKit draws; the 16 cases of unaligned vectors right |
| `m27-hw-189` | `20261223-005238` | the same, `dtvgpu_prof=1` | Safari's film, below its glass toolbar and against it | against it 17 images a second (126 draws, 43 GPU jobs); below it the film is counted as shown and **the screen has none**: macOS gives it a plane of the display, which the driver does not show |
| `m27-hw-190` | `20261223-010023` | w79, `g1-sb25` (one layer announced) | the same film | **seen on the screen**, 40 images a second |
| `m27-hw-193` | `20261223-0120` | the same, module `u75`, `dtvgpu_prof=1` | Safari's film below its toolbar, 30 s | 46 images a second seen, 538 dropped; each frame of WindowServer is 22 draws in 5 jobs, about 14 ms of GPU, and the copy to the screen 6.3 ms beside them |
| `m27-hw-194` | `20261223-012534`, `-012949` | the same, `dtvmetal_dtrace=1` for WindowServer | its draws listed | 15 small quads a frame come with no scissor, so the GPU loads and stores the whole screen for them; `mediaanalysisd` stores into a texture made without the right to (refused) |
| `m27-hw-195` | `20261223-013726`, `-015153`, `-020018`, `-020443` | `g1-sb26` (the reviewed HEVC driver), `u75` | strict: decoder against software, five films at once, 19 programs killed while decoding, 12 damaged films | the same MD5 for the four films, no panic, 910 MHz, 63 °C; `launchd` restarts only `mobileactivationd`, `fairplayd`, `routined` and `prngseedd`; **one start of four leaves half the wallpaper black** until something is drawn there |
| `m27-hw-196` | `20261223-014435` | the same | everyday: the film; SpriteKit offscreen; Music | 50.7 images a second; shapes, textures, text, physics and shaders right, the blur of an `SKEffectNode` refused; Music waits for `fairplayd` with no window |
| `m27-hw-197` | `20261223-020922`, `-022031`, `-022437` | `g1-sb26`, module `u76` (partial texture views, textures made without a usage) | strict: the wallpaper, three starts | whole each time, where `u75` left half of it black in 3 starts of about 5 |
| `m27-hw-200` | `20261223-023405`, `-023935` | the same, module `u77` (a small draw is given to the tiles its vertices land in) | everyday: the film below Safari's toolbar | 932 of 3,729 draws narrowed, 3 us each; still 33 images composed a second: WindowServer waits for the end of the GPU's work before it swaps, then prepares the next frame |
| `m27-hw-202` | `20261223-025440`, `-025801` | `g1-sb27`, module `u78`, `dtvmetal_early=1`: a frame is swapped once it is submitted | the same film; SpriteKit; `quiet-services.sh` | **50 images composed a second instead of 33**, 226 dropped of 1,800 instead of 542, no frame replaced; one frame at Safari's start took more than a second to draw (shown as it was; the limit is ten seconds since); SpriteKit's six scenes right, the blur too |
| `m27-hw-202` | `20261223-030314` | the same, `fairplayd` and `lskdd` disabled | Music | opens with its window in seconds, instead of never |
| `m27-hw-201` | `20261223-030734` | `g1-sb27`, `u78` | strict: the wallpaper, the film | the wallpaper whole; 48 to 52 images composed a second, 199 dropped |
| `m27-hw-203` | `20261223-031319` | `g1-sb28`, `u78`, `dtvfbring=2`, `dtvgpu_prof=1` | everyday: the film, the GPU's jobs beside the copy to the screen | **52 to 55 images composed a second**, 146 dropped; a frame's 5 jobs take 0.6 ms of binning and 2.6 of rendering each: the GPU is the limit now. On in the everyday profile since |
| `m27-hw-204` | `20261223-031916` | `g1-sb28`, `u78` | strict: an endurance, stopped by hand after 7 minutes to go on | healthy when stopped |
| `m27-hw-206` | `20261223-033030`, `-033420` | `g1-sb29` (`dtvfbdamage=`, patch 0230) and its module, `dtvfbdamage=2`: only what changed is copied, and compared | the film | the first comparisons of the partial copies |
| `m27-hw-207` | `20261223-034502`, `-034827` | the same, `dtvfbdamage=1`, `dtvgpu_prof=1` | the film below Safari's toolbar | 55 to 57 images composed a second, 101 dropped of 1,800; 50 to 56 % of a frame copied |
| `m27-hw-209` | `20261223-035340` | the same, `dtvfbdamage=2` | the film, each partial copy compared with the surface | **6,358 partial copies, none wrong** |
| `m27-hw-212` | `20261223-041248`, `-041612`, `-042249` | `g1-sb30`, module `u81`, `dtvmetal_aircache=1 dtvunderscan=1` | the shaders' translations kept on disk; the Underscan slider | WindowServer's slow pipelines: 86 in 31.3 s with an empty cache, **9 in 1.4 s at the next start**; the slider is there, its value kept, and nothing shrinks: macOS insets an external display alone |
| `m27-hw-213` | `20261223-043201` | w81 (patch 0231), `g1-sb31`, `dtvgpu_overlap=1 dtvgpu_prof=1` | a job is binned while the GPU renders the one before | 3,339 to 4,251 jobs of 5,000 binned beside, no error; 54 to 58 images composed a second, 98 dropped |
| `m27-hw-214` | `20261223-043649` | the same without the overlap | the same film | 53 to 57 a second, 109 dropped: **no gain to see**, the overlap stays off |
| `m27-hw-215` | `20261223-044151` | `g1-sb32`: the display announced as external | the Underscan slider | **no desktop**: SkyLight asks the display for its `uniqueId`, finds none, and takes it for an unplugged one (`Display 1 setEnabled:0`) |
| `m27-hw-216` | `20261223-045108` | the same, with an identity (`dtvfbuuid=D77D15B0-0001-4000-8000-000000000001`) | the slider at 0.90, dragged to 0.76, back at 1.0; a film in QuickTime Player | **the desktop shrinks**, black borders, the pointer in its place, and comes back whole; QuickTime opens the film with the chip's decoder (`hvc1 (HW decoder)`) and waits for its play button |
| `m27-hw-217` | `20261223-045904` | `g1-sb33`: `dtvunderscan=1` gives the identity itself | everyday profile with the slider: the film below Safari's toolbar | the desktop is there; 48.7 images of the film a second seen, 122 dropped, 54 to 56 composed a second once it runs: the external display costs nothing |
| `m27-hw-218` | `20261223-050425` | the same in the strict profile (`dtvapplesec=255`, SIP on, `dtvunderscan=1`) | 45 minutes of the endurance script: applications, WebGL, six display sizes | **ends after 11 rounds, 2,731 s, no new crash report**, 807,012 GPU jobs, WindowServer steady at 262 to 287 MB, 55 to 59 °C; the wallpaper is whole; the slider's value of `m27-hw-217` (0.92) is lost |
| `m27-hw-220` | `20261223-055725` | module `u82` (`dtvmetal_ycbcr=1`), everyday profile | the recording targets (`ycbcr_guest`), Malum's test of neighbouring loads, the film below and under Safari's toolbar, WebGL | **477 cases, 0 failed**; 384 loads right; the film below the toolbar 46.7 pictures a second seen, 111 dropped, 53 to 57 composed; under the glass toolbar 29 to 46 composed and 374 dropped (25 GPU jobs a frame for 5); WebGL 1 at 58.4 images a second, 9 of 9 pixels; one compute job of `mediaanalysisd` runs past 2 s |
| `m27-hw-222` | `20261223-063353` | kernel `w82` (patch 0232, `dtvpower=3`), module `u83` (partial groups), prelink `g1-sb34`, everyday profile | "Restart" and "Shut Down" asked of `loginwindow` as the Apple menu does; `grid_guest` | **the board restarts by itself and the desktop is back 105 s later; it goes off without a panic**; of 16 grids 14 are right, the two with a barrier in a partial group stop the GPU for 2 s and fail; "Music" does not quit by itself and holds the restart until it is closed by force |
| `m27-hw-222` | `20261223-065025` | the same | a resolution chosen as the user of the session, then "Restart" | **1600x900 is kept**, applied by WindowServer at the login; the earlier tests chose it as `root`, whose file no session reads |
| `m27-hw-223` | `20261223-071932` | kernel `w83` (patch 0233), prelink `g1-sb35`, module `u83`, everyday profile and `dtvgpu_slice=8` | long compute jobs: `grid_guest long`, then a WebGL picture in Safari while it runs, twice | **nine grids right**, in 16 to 194 slices; the picture at 48.6 and 50.1 images a second, its longest wait 143 and 95 ms; no job fails |
| `m27-hw-224` | `20261223-072526` | the same without `dtvgpu_slice` | the same | the picture at 29.2 and 27.8 images a second, its longest wait 1,641 and 2,129 ms; two of the jobs run into the 2 s limit and fail |
| `m27-hw-226` | `20261223-073733` | kernel `w83`, module `u84` (a kernel with a barrier runs a partial grid in pieces), `dtvgpu_slice=8` now in the everyday profile | every case of `grid_guest`; a film in Safari; the WebGL picture beside long jobs | **25 grids of 25 right**, no reset of the GPU; the film at 54 to 57 images composed a second; WebGL beside the long jobs at 49.3 and 50.2 |
| `m27-hw-227` | `20261223-080258` | the same kernel, module `u85` (a grid's size at an edge), strict profile and `dtvgpu_slice=8` | every case of `grid_guest`; WebGL beside long jobs; 45 minutes of the endurance test | **25 grids of 25 right**; 49.3 and 50.2 images a second; the endurance ends after 11 rounds with **no new crash report**, no reset of the GPU, the kernel's memory steady at 0.8 to 1.0 GB, 55 °C. `locationd` crashes once before it, at the start |
| `m27-hw-229` | `20261223-090640` | kernel `w84` (`w83` and one more check of a slice's size), prelink `g1-sb36`, module `u85`, everyday profile: the lot to use | every case of `grid_guest`; the desktop; what silenced the bench's loop after the endurance | **25 grids of 25 right**, « slices on » in the kernel's log, the desktop at 1920x1080. A launchd job that opens `/dev/console` itself makes it its terminal, and at its end macOS takes the console from everybody: the loop stops. In a subshell it does not (`tools/bench/soak/soak.sh`), shown both ways |
| `m27-hw-230` | `20261223-121541` | the same kernel and module, prelink `g1-sb37` (`dtvfbmodes=2` is the list of resolutions and the Underscan slider), everyday profile: the lot to use | the slider in the everyday profile; its value over a restart; every case of `grid_guest`; Project Malum's `tests/metal/partial_groups.m` | « dtvunderscan: on », no argument more in the line (1,021 bytes). 0.92 shows the desktop in 1766x994 at 77,43 within 1 s, 1.0 brings the whole frame back. **The value is lost at a restart**, twice: `get` says 1 at the next session, the picture is whole. **25 grids of 25 right.** Malum's test: 10 cases of 12 right, the two of 45x21 in groups of 32x16 are refused (our driver says 256 threads a group at most) and write nothing; no reset of the GPU. Five programs abort in the second a session ends (« Install in Progress » twice, CursorUIViewService, chronod, duetexpertd), none during one |
| `m27-hw-230` | `20261223-134116` | the same lot, `dtv-display-keep` put in by hand | where the slider's value is lost; the program; two restarts at 0.92; the same at "Off" | WindowServer never writes the value (`docs/facts.md`). **0.92 in use after both restarts**, given back before the login. A move is kept within 0 to 6 s. From 0.92 kept, "Off" shows 1766x994 over the whole screen, a little soft, until the next restart: macOS keeps its buffers |
| `m27-hw-231` | `20261223-140415`, `-140801` | the same kernel, prelink and driver, update `u86` (`u85` and `tools/guest-update/display-keep`), trust cache `pi83`, everyday profile: the lot to use | "Off" over a restart; the program installed by the lot on a disk without it; WindowServer killed | "Off" stays "Off". « display-keep: loaded, 0 », then 0.90 kept in 5 s. `kill -9` of WindowServer: the new one has 0.90 within 5 s, and the login window comes at that size within a minute. No new crash report but `locationd`'s, once at a start, as before |
| `m27-hw-232` | `20261223-141324` | the same, strict profile | the kept value under AMFI's checks; every case of `grid_guest` | **0.90 in use**, given back before the login, so the program is trusted there too; **25 grids of 25 right**; no crash report. The slider is left at "Off" |
| `m27-hw-231` | `20261223-223826` | the everyday lot again, for the night of 2026-12-24: where the seconds go | the starts of applications; the disk; the processor and the memory by program | From the bench's cut of the power: the loader at 56 s, **28.7 s for the CRC of the payload and 5.4 to copy it**, the kernel at 90, its first picture 21.5 s later. The disk 179 MB/s in 1 MiB, 186 in 64 KiB, 37 in 4 KiB. A warm Calculator, TextEdit and System Settings show their window after **6.7, 6.2 and 7.6 s, each time the same**, their process being there in 60 ms: `libMobileGestalt` « giving up waiting for match » after 5.001 s, in `NSUserAccentHasHardwareColor` |
| `m27-hw-233` | `20261224-061722` | kernel `w84`, prelink `g1-sb37`, update `u86`; the loader with its caches and LZ4 (payload 22.6 MB), `/chosen/syscfg-v2-data` empty | the loader; the same starts; the relay with `--open` | « unpack: 102 ms, crc: 8 ms, copy: 23 ms »: **the kernel at 37 s**. Warm windows after **1.7, 1.2 and 3.0 s**, cold after 4.6, 3.4 and 4.1 (9.5, 9.0, 9.1). Le Monde opens in Safari in 4 s. No panic |
| `m27-hw-234` | `20261224-062855` | kernel `w86` (patches 0234 to 0236), prelink `g1-sb39`, 41 services at rest | the console's thread, SHA-256 by instructions, 1 MiB a command; the same measures; `dtvbt=1` | The first picture **13.2 s** after the kernel's start. The disk **299 MB/s** in 1 MiB, 241 in 64 KiB, 37 in 4 KiB. Warm windows after 1.6, 1.1 and 2.5 s. 399 processes after 7 minutes, where there were 618. Spotlight's magnifying glass was gone with `com.apple.campo`: that service runs again. YouTube opens. The Bluetooth driver was never started: `IOSerialStreamSync::attach` refuses the resource nub |
| `m27-hw-235` | `20261224-064041` | kernel `w86`, prelink `g1-sb41` (`attach` is `IOService`'s), update `u87`, trust cache `pi84` | the Bluetooth chip; `bluetoothd`; `dtv-btprobe` | **« dtv bt: firmware live (323 records, 63806 bytes) »** 1 s after the driver's start, 3 Mbaud, by interrupt, `/dev/cu.BLTH`. HCI_Reset and Read_Local_Version are answered. `bluetoothd`: « DeviceTree transport = 0x00000003 », « HCI Transport is set to H4BC », then it waits for `IOBluetoothHCIController`, of Apple's `IOBluetoothFamily`, which is not in this prelink |
| `m27-hw-236` | `20261224-113633` | kernel `w88` (patches to 0238, the boot line in two; Apple's USB stack compiled in, off), prelink `g1-sb43` with `IOBluetoothFamily`, `dtvbt=1` | the start with the split line; macOS's Bluetooth | The start as before, first picture at 13.3 s. bluetoothd finds `IOBluetoothHCIController`; **BlueTool then loads a mini-driver and asks for sectors to be erased**, without an answer: stopped by hand, the Pi halted |
| `m27-hw-237` | `20261224-114423` | the same, prelink `g1-sb44`: BlueTool never reaches the chip | the chip after that; macOS's Bluetooth | The chip answers as before. **« State: On »**, the switch and « discoverable as "Raspberry Pi 5" » in System Settings, devices found, no HCI error |
| `m27-hw-237` | the same boot | `ab.sh`, against `m27-hw-231` | A moved window at **57 images a second** (53 to 54), Chess in 353 images (313); **24 opaque boxes in CSS at 58 to 60 a second from start to end**, where they fell to 5 for 15 s; the translucent ones at 38 to 41 (32 to 37), the longest gaps 30 to 40 ms (75 to 170); WebGL 58.3, its page up in 4 s (13.8). No panic, no GPU fault |
| `m27-hw-238`, `-240` | `20261224-115444`, `-115626` | kernel `w89`, prelink `g1-sb45`, `dtvusb=apple`, then with the traces of Apple's drivers | Apple's own USB stack on the board, its first boot | Both controllers reset and shown to IOPCIFamily, `AppleUSBXHCIPCI` attaches to both and reads their capabilities, then says nothing more; the root is never found, nothing is written on the disk |
| `m27-hw-239` | `20261224-115800` | the same kernel and prelink, everyday profile: our own USB stack | nothing changes without the argument | The desktop, Bluetooth on, scripts taken 79 s after the power; warm windows after 1.6, 1.1 s |
| `m27-hw-241` | `20261224-120107` | the same, strict profile | Bluetooth under AMFI and Sandbox; `secparity`; the starts of applications | **56 checks of 59 as on a Mac**, the same three names as before; Bluetooth « State: On »; warm windows after 2.3, 1.3 and 3.1 s |
| `m27-hw-242` | `20261224-120522` | `w89`, `g1-sb45`, `dtvusb=apple dtvpanicall=1` | where Apple's driver stops | The frames of the 75 threads at the root's timeout: `AppleUSBXHCI::start` turns for ever in `IODMACommand::genIOVMSegments()`, ours for a device behind a window, on a ring that IOUSBHostFamily shortened after `prepare()` |
| `m27-hw-243` | `20261224-121835` | kernel `w90` (the loop ends), prelink `g1-sb46`, `dtvusb=apple` | Apple's USB stack with the root disk behind it | **The SSD at 5 Gbit/s, the bench's keyboard receiver and the root by Apple's stack**: launchd's tasks, 16,061 interrupts, none sent again. At 8.7 s a read and a write never end (USB Attached SCSI, a JMicron 152d:0562 bridge, many UNMAP just before); after 55 s the driver resets the disk and loses it. Power cut |
| `m27-hw-244` | `20261224-122119` | the same kernel and prelink, everyday profile | is the disk sound after that | The desktop; `fsck_apfs -n -l`: each volume and the container « appears to be OK » |
| `m27-hw-245` | `20261224-122411` | prelink `g1-sb47`, without the personality of Apple's UAS driver | Bulk-Only in place of UAS | No disk: the interface's nub chooses the protocol before a driver is looked for |
| `m27-hw-246` | `20261224-123143` | prelink `g1-sb48`: Apple's « Force BOT Protocol » for the bridge 152d:0562 | Bulk-Only | The root mounts and 10,100 interrupts pass in 3 s; **at 8.05 s, the same moment as with UAS, the SSD itself refuses a read** (« Opcode 0x28, Service response 0x02, Task status 0x02 », CHECK CONDITION), then 4,064 retries over a few addresses. What both have and our stack has not: APFS trims the free space at the mount (UNMAP). Power cut. No boot of Apple's stack on this SSD until UNMAP is off |
| `m27-hw-244` | `20261224-123333`, `-123731` | everyday profile, our own stack | the disk after that | `fsck_apfs -n -l`: every volume « appears to be OK »; the addresses that were refused are read without an error |
| `m27-hw-244` | `20261224-123731` | the same | the contents of the disk | **312,730 files of the System volume have the SHA-1 of Apple's own image**, not one differs. The Data volume has no copy to compare with: what was written there during `-243`, `-246`, `-249` and `-250` is suspect |
| `m27-hw-249` | `20261224-124734` | kernel `w91` (the bursts of the board's device tree), `dtvusb=apple sbc=0x800`: Apple's SCSI driver sends no UNMAP | UNMAP as the cause | No: not one trim, and the boot stops at the same place, a stream endpoint « halted » |
| `m27-hw-250` | `20261224-125600` | kernel `w92`: the RAM shown to RP1 at 64 GiB too (RC_BAR4) | the hole between 2 and 3 GiB | **Not a trial**: the window was open, and its record cleared before the USB stack read it. The same errors at 7.4 s. Power cut |
| `m27-hw-251` | `20261224-130333` | kernel `w93`, prelink `g1-sb52`, `dtvusb=apple sbc=0x800`: « DMA window 0x0 -> bus 0x1000000000 » | the same trial, with the window in use | **The whole desktop on Apple's own USB stack**: first picture at 13.2 s, 158,263 interrupts in a minute and none sent again, no I/O error; System Information shows the two buses, the SSD (UAS) and the receiver. 200 MiB written, purged and read back the same; `fsck_apfs` sound. Reads: 300 MB/s in 1 MiB, 183 in 64 KiB, 20 in 4 KiB one at a time (299, 241 and 37 by our own stack); writes 336 MB/s |
| `m27-hw-251` | the same boot | ten minutes of the endurance's applications, WebGL and sound on Apple's USB stack, then a shutdown | No I/O error, WebGL 2 at 59.8, the page's CSS at 59.0. **The shutdown panicked**: « Spinlock timeout », on the lock of the kernel's random generator; the first in 539 boots. Read then as the half second of macOS's report of a slow shutdown, and the wait made 10 s: wrong, and taken back, see `m27-hw-256` |
| `m27-hw-253` | `20261224-131523` | kernel `w94`, prelink `g1-sb53`, everyday profile: our own USB and Ethernet drivers on the window at 64 GiB too | nothing is lost by it | « dma_offset 0x1000000000 »; the root disk, the receiver, the network at 1 Gbit/s, Bluetooth on, scripts taken; the disk of `-251` starts without a repair |
| `m27-hw-255` | `20261224-154204` | kernel `w95` (patches to 0240), prelink `g1-sb54`, update `u87`, trust cache `pi84`, everyday profile | a site that was in no list | First picture 12.2 s after the kernel's start; Bluetooth on; raspberrypi.com whole in Safari 5.7 s after the click, by the open relay, `init.ess.apple.com` refused; clean shutdown |
| `m27-hw-256` | `20261224-154453` | the same kernel, `dtvusb=apple sbc=0x800` | an endurance on Apple's USB stack, then a shutdown | Two rounds of applications, WebGL 2 (59.8 and 59.6), sites and sound in 7 minutes, no I/O error, `fsck_apfs` sound. **The shutdown panicked again**, this time after 10 s, and the first fault can be read: the **kernel stack ran over**, on the way of a page brought in through APFS, IOStorage, SCSI, UAS and xHCI, where our `IODMACommand` allocated a page (2 KiB of 16 left) and the allocator asked for a random number |
| `m27-hw-257` | `20261224-155644` | kernel `w95`, prelink `g1-sb54`, **the strict profile** | the disk after that panic; the security; Bluetooth | `fsck_apfs` sound; 56 checks of 59 as on a Mac; Bluetooth « State: On »; clean shutdown |
| `m27-hw-259` | `20261224-160044` | kernel `w96` (patches to 0241: stacks of 32 KiB with `dtvusb=apple`, a page kept for each DMA command), prelink `g1-sb55` | the same endurance, then the shutdown that panicked twice | One round as before: WebGL 2 at 59.9, no I/O error, 943 MB of kernel memory (964 in `-256`); **a clean shutdown** |
| `m27-hw-259` | `20261224-160646` | the same lot, once more | a second start and shutdown; the starts of applications on Apple's stack | Warm windows after 1.8 to 2.1 s (Calculator) and 1.2 (TextEdit), cold after 3.4 and 2.9, as with our own stack; **a clean shutdown again** |
| `m27-hw-258` | `20261224-161013` | the same kernel and prelink, everyday profile: **the lot to use** | nothing is lost without `dtvusb=apple` | The desktop, Bluetooth on, scripts taken 90 s after the power; clean shutdown |
| `m27-hw-258` | `20261225-232524` | kernel `w96`, prelink `g1-sb55`, everyday profile | where the machine stands: the order of command buffers, the memory, the clock | `order_guest`: 5,120 words of 5,120 wrong when buffers are committed out of the order of their `-enqueue`; the calendar starts at the date of the lot; no swap: **the machine stops for good at about 2 GiB filled** |
| `m27-hw-261` | `20261225-233219` | the same, `vm_compressor=4` | the kernel's own swap | It swaps, and stops at 640 MiB: the embedded platform's limit |
| `m27-hw-262` | `20261225-234524` | kernel `w97` (files of 1 GiB), prelink `g1-sb56` | the same; programs that are not Apple's | Swap files of 1 GiB; VLC and NotepadNext die at their start, dyld refusing `@rpath` |
| `m27-hw-263` | `20261225-235700` | kernel `w98`, prelink `g1-sb57` | the disk's identity | `Solid State: Yes` |
| `m27-hw-264` | `20261226-000024` | kernel `w99`, prelink `g1-sb58`, first form | a policy of ours named « AMFI » | **Panic at the start** (« initproc failed »): the name was taken by our own stand-in. A fault of ours, mended the same hour |
| `m27-hw-264` | `20261226-000436` | the same, mended: call 90 answered in `mac_dtv_amfi.c` | VLC, NotepadNext | **VLC opens** in 12.5 s; NotepadNext is killed by SIGSYS (`semget`) |
| `m27-hw-265` | `20261226-001347` | kernel `w100` (System V IPC, encrypted swap), prelink `g1-sb59` | the same; LibreOffice; the clock | **NotepadNext and LibreOffice open** and draw right; an error of three days mended in 3 s by a server that is not Apple's; then a **panic** at the first encrypted write (`xts_start: corecrypto not registered!`) |
| `m27-hw-267` | `20261226-002342` | kernel `w101` (AES-XTS of our own), prelink `g1-sb60`, update `u88`, trust cache `pi85` | the encrypted swap; the new Metal module | Swap « (encrypted) »; `order_guest` 0 wrong, `grid_guest` 25 of 25; clean shutdown |
| `m27-hw-268` | `20261226-002752` | kernel `w102`, prelink `g1-sb61` | smaller reserves of free pages; Visual Studio Code | No gain, taken back; Visual Studio Code shows its window after 6.5 s, then quits: its helpers trap |
| `m27-hw-269` | `20261226-003600` | kernel `w103` (first swap file made ahead), prelink `g1-sb62` (reads and writes in turns) | programs opened while the memory is full | Calculator after 31.6 s; stops of 10 to 40 s are left, caught by kernel stacks |
| `m27-hw-271` | `20261226-005001` | kernel `w104` (the variable without a value), prelink `g1-sb63` | the same | **3 GiB filled in 10.5 s** (35 to 40 before), 2,304 MiB read back, no wrong word; Calculator after 10.2 s and TextEdit after 4.3 s beside a program that holds 3 GiB; clean shutdown |
| `m27-hw-272` | `20261226-005509` | the same, **the strict profile** | the four programs that are not Apple's, under Apple's AMFI and Sandbox | **All four open: Visual Studio Code too, and it stays**, its extensions running; warm starts after 6.8 s (VLC) and 3.8 s (Visual Studio Code); clean shutdown |
| `m27-hw-274` | `20261226-010533` | kernel `w105` (the swap as exported, patches to 0245), prelink `g1-sb64`, update `u88`, trust cache `pi85`, strict profile | the security, the speed, an hour of endurance | 56 checks of 59 as on a Mac; `order_guest` 0 wrong, `grid_guest` 25 of 25; 2,304 MiB read back, no wrong word; boxes 40, a page's animation 58, WebGL 59.4 images a second, as in the everyday profile. **An hour: 17 rounds of six applications, sound, eight changes of resolution and web sites, no new crash report, no GPU fault, WindowServer the same process**, 56 °C; the kernel's memory less the GPU's steady at 668 to 687 MB. Then no script answered: the endurance kit was an old one, whose end takes the console from everybody (mended on the 23rd, `m27-hw-227`). The power was cut; `fsck_apfs` sound at the next everyday start |
| `m27-hw-276` | `20261226-022703` | the same kernel and prelink, update `u89` (occlusion queries), strict profile | the new module | System Integrity Protection refuses to install it, as it should: an everyday start first; `visible_guest` 10 cases of 11 wrong with the old module |
| `m27-hw-275` | `20261226-023033` | the same, everyday profile | the disk after the power cut; occlusion queries; a full swap | `fsck_apfs` sound. **The counter gives four times the pixels**: every pass ran in the V3D's four-sample mode. WebGL 2's queries answer right in Safari; WebGPU has no adapter there. A program that asks for 15 GiB is killed when the 8 GiB of swap are full, and the desktop goes on |
| `m27-hw-277` | `20261226-024251`, `-025536` | update `u90` (one sample is 0 for Mesa), trust cache `pi87`, everyday profile | the same measures | `visible_guest` 11 of 11; eight full-screen layers in 4.77 ms (6.6 before), boxes at 42 images a second (39), Chess and the desktop right |
| `m27-hw-277` | `20261226-030202` | the same lot, the module of `u89` put back by hand, then taken out | the film of 1080p60 against Safari's glass toolbar, twice with each module | **39 to 46 images composed a second with the mend, 31 to 38 without**; 393 and 287 images lost of 1,800, against 522 and 459 |
| `m27-hw-278` | `20261226-030728` | update `u90`, strict profile | the final checks; Google Chrome | `visible_guest` 11 of 11, `order_guest`, `grid_guest` right; 56 checks of 59; the film at 39 to 43 images composed a second. Chrome opens and draws at 60 images a second, without the GPU: ANGLE is told no |
| `m27-hw-279` | `20261226-032338` | update `u91` (what stands for the boot line where a sandbox hides it), trust cache `pi88`, everyday profile | the module installed | the same three programs right; clean shutdown |
| `m27-hw-280` | `20261226-032619` | the same, strict profile | Chrome and Visual Studio Code with the GPU; the endurance once more | Chrome: WebGL 60 images a second, a film of 1080p30 at 20 % of the processor (49 without the GPU), a page's animation at 30 (60 without). Visual Studio Code, VLC and LibreOffice side by side. **48 minutes: 13 rounds of six applications, sound, changes of resolution and web sites with Visual Studio Code, VLC and LibreOffice open behind; no new crash report, no GPU fault, nothing grows**, 55 °C; scripts answer after it; clean shutdown |
| `m27-hw-281` | `20261226-072318` | the same kernel, prelink, update and trust cache, made by `set.sh` with nothing asked: **strict is now its default** (the lines are those of `m27-hw-280`, byte for byte) | the usual start | 56 checks of 59 as on a Mac; `csrutil`: enabled, and the driver's folder refuses a file; Visual Studio Code (opened again by macOS at the login), Safari (5.8 s), VLC, LibreOffice and Chrome (20.5 s) on the screen together; the only new reports are those `secparity` provokes; clean shutdown |
| `m27-hw-281` | `20261226-075704` | the same lot again | a film of the desktop for the public page | Terminal, LibreOffice, Visual Studio Code, WebGL in Chrome at 60 images a second, an HEVC film in Safari, Chess. **VLC dies each time a film starts**, in our library (`nir_lower_mem_access_bit_sizes`) |
| `m27-hw-282` | `20261226-082336` | update `u92` (Mesa patch 0032, what is read in front of a constant buffer is 0), trust cache `pi89`, everyday profile | the module installed | 31 files installed, none refused; clean shutdown |
| `m27-hw-283` | `20261226-082643` | the same, strict profile | a film in VLC | VLC plays it to its end, no crash, no GPU fault; **its picture is black** |
| `m27-hw-284` | `20261226-090408` | update `u93` (the clip volume of OpenGL's passes), trust cache `pi90`, everyday profile | the module installed | 31 files installed, none refused; clean shutdown |
| `m27-hw-285` | `20261226-090734` | the same, strict profile | VLC again, three films | **H.264: the right picture**, as VLC is out of the box; HEVC with `--codec=avcodec`: right; HEVC through the chip's decoder: green, the planes that VideoToolbox's transfer (`VTMTSComputeFunction`) should fill are empty. No crash, no GPU fault |
| `m27-hw-286` | `20261226-093720` | update `u94` (an argument's index computed from function constants), trust cache `pi91`, everyday profile | the module installed | 31 files installed, none refused; clean shutdown |
| `m27-hw-287` | `20261226-093948` | the same, strict profile | VLC, HEVC through the chip's decoder, then H.264 | HEVC: **the right picture, but it stays on the first image** for 12 s while the time goes on; H.264 moves, about 30 images a second. No crash, no GPU fault |
| `m27-hw-287` | `20261226-100314` | the same lot again | **a real Wi-Fi network, WPA2 in 5 GHz**, its passphrase typed by its owner and sealed for the board alone | **joined at the first try**: channel 36, -28 dBm, handshake right, an address after 4 s, 20 pings of 20 to the router, its name server answers. Slow: 186 ms on average, all on multiples of the driver's 100 ms poll. The web was not tried: the trial had set the address beside macOS's own service, so the system had no name server. The key was taken away and the network left |
| `m27-hw-288` | `20261226-113126` | update `u95` (loops over private memory unrolled, `unroll_private_loops`), trust cache `pi92`, prelink `g1-sb65` (the Wi-Fi card's interrupt and the order of its thread), everyday profile | the module and the driver installed | 31 files installed, none refused; clean shutdown |
| `m27-hw-289` | `20261226-113418` | the same, strict profile, up 1 h 27 min | VLC, HEVC through the chip's decoder; then **a real Wi-Fi network again**, WPA2 in 2.4 GHz, its passphrase typed by its owner and sealed for the board alone | VLC: **the film moves, about 30 images a second, with the right picture**; the GPU's `finish` takes 280 ms of every 2 s and not 1,944. Wi-Fi: **joined at the first try** on channel 9, -26 dBm, an address after 1 s. 100 pings of 100 to the router, 10 ms on average (1.7 at least, 98 at most), where it was 186 ms; 50 MB read from the web at 3.85 MB/s (31 Mbit/s); **Safari shows raspberrypi.com**, with the Wi-Fi first in macOS's order of services and the bench's cable still plugged. 35,085 frames in and 9,439 out, none dropped, 13,782 interrupts, no frame left for the poll to find. The guard refused the names of Apple's domains there too. No panic, no GPU fault, clean shutdown; the key was taken away and the network left |
| `m27-hw-289` | `20261226-132727` | the same lot again, strict profile | whether Apple's `airportd` lives, before a native Wi-Fi interface | started once and running since the boot, with `wifip2pd`, `WiFiAgent` and `wifiFirmwareLoader`; System Information reads « IO80211 Family 12.0 (1200.13.1) » and no interface. Clean shutdown |
| `m27-hw-289` | `20261226-133533` | the same lot again, strict profile | **a Bluetooth speaker**, a B&O Beoplay A1, from macOS's own settings | found under « Nearby Devices »; **paired and connected by a click with the wireless mouse**, battery 90 %, RSSI -50, services HFP, AVRCP, A2DP; its two sides are in CoreAudio (2 channels at 44.1 kHz out, 1 at 16 kHz in). Two times 10.5 s of voice and music **heard by its owner**, right; then VLC with an H.264 film of 720p30 and AAC, played in a loop: picture and sound right too. The output stays on HDMI until it is chosen. macOS refuses the clicks and the Bluetooth of our unsigned tools until someone allows them, as on a Mac |
| `m27-hw-290` | `20261226-140950` | prelink `g1-sb66` (`DtvAir`: the card as an `IO80211Controller` and an `IO80211InfraProtocol`), kernel `w105`, `dtvwifi=2`, strict profile | **macOS's own Wi-Fi card**, first start | **All the steps pass at the first try**, 0.25 s in all: CoreCapture, the controller, the station, Skywalk's queues over our own kernel. `networksetup` says « Wi-Fi, en1, On »; System Information has the card, its country and its channels; **System Settings lists the networks around, with their level and their security**; 419 scans of 3 to 11 channels in 46 minutes, asked by macOS alone, no fault, clean shutdown. Eight requests of macOS are not served, none of which it needs for this. No network joined from the menu yet |
| `m27-hw-291` | `20261226-160216` | kernel `w106` (six buffers and eight sources for the GPU's copies), prelink `g1-sb67` (`DtvScreen`), `dtvscreen2=2`, strict profile | **a second screen, on HDMI0**, with no monitor on it | **Lit at the first try**: 1920x1080 at 60 Hz beside the first, whose picture and sound are unchanged; the HVS's line buffer had room (19216 to 34560). macOS sees two displays side by side, the frames are copied by the GPU in 5 to 11 ms, none lost; a window is drawn as often on each (30 images a second); a scaled size, 1280x720, and back; asleep and awake again; dark at the halt. **But macOS took the second for the main display**, with the Dock on a port that has no monitor. Clean shutdown |
| `m27-hw-292` | `20261226-161747` | kernel `w107` (`dtv_metaclass_instance_last`), prelink `g1-sb68`: the first display is put after the second in what its class keeps, since a program is given the last one first; `dtvscreen2=2`, strict profile | which display is the main one; both busy at once | **The first display is the main one again**, with the menus and the Dock; the second is at its right. A window that moves on each, three sounds and a change of size to 1600x900 and back, all at once: 446 and 398 images drawn in 20 s, no frame lost, no gap in the sound. Clean shutdown |
| `m27-hw-293` | `20261226-162230` | the same, `dtvscreen2=1` | the second screen with no monitor on its port | macOS sees one display, the port stays dark, the three buffers wait (99 MB). Close to six hours up (console also in `20261226-182304`), 0 panic, clean halt. To be done: a monitor plugged in while it runs |
| `m27-hw-294` | `20261226-230426` | the lot 293 made again, to give the start a later date | why the services that `rest-services.sh` puts to rest run again after a start | not the clock: 40 services at rest before the halt, 1 after the start. launchd forgets them (`docs/facts.md`, "Services at rest under System Integrity Protection"). So it was since the strict profile became the usual one, that morning |
| `m27-hw-296` | `20261226-230938` | prelink `g1-sb69` (the Wi-Fi, the Bluetooth port and the Ethernet PHY after Pectin `76cb1c7` and Project Malum's request 51), kernel `w107`, `dtvscreen2=1 dtvwifi=2`, strict profile | the new drivers, and the cost of the start with every service running | Wi-Fi, Bluetooth and Ethernet (`PHY@1`) come up as before, 4 networks heard, 0 names asked for. 209 s after the start: 499 processes, 8 of the list's services in 137 MB; the four cores busy until about 280 s |
| `m27-hw-297` | `20261226-231600` | kernel `w108` (patch 0248), prelink `g1-sb70`, the blob `launchd-list` | **the services stay at rest with System Integrity Protection on**, and **Pi Companion** (`tools/companion`) | `dtv launchd: the payload's list … is in place`; 41 services at rest after the start, none running; 209 s after it: 454 processes, and the cores quiet from about 158 s. The application opens in English from the Dock, reads in 50 ms, changes nine groups in 0.3 to 0.7 s through its helper, refuses a group that is not in the list and an account that is not an administrator. Music and Safari open. Filmed. Nobody clicked in it yet, and its restart button was not tried. 0 panic, clean halts |
| `m27-ssd-01` | `20261227-075035`, 07:50 to 08:14 | **the installer's own disk** (kit `0.0.1+c2ce89d` and `dtv-wifi`, kernel `w108`, strict profile) on the USB SSD, `BOOT_ORDER=0xf2461`, **no Ethernet cable** | the first start of a board from a disk of the installer | first: the firmware finds BOOT on the disk and starts the loader, which finds no payload. Cause, by nine trials of `config.txt` over the network: a comment of exactly 98 characters makes the firmware skip the next line, `ramfsaddr`, and without it `ramfsfile` is ignored without a word. With shorter comments: **kernel 24 s after the power, session at about 70 s, a French desktop with its Dock at 1 min 45 s**, 0 panic. The desktop picture comes after about two minutes at this first start; macOS opens its Keyboard Setup Assistant, as for any keyboard that it does not know; its Wi-Fi switch does nothing (`dtvwifi=1`) |
| `m27-ssd-02` | the same, 08:16 | the same disk after a shutdown during which the SSD was unplugged for four seconds, nine seconds after the screen went dark and before the end | the second start, `dtvwifi=2` | **does not start**: `mount-phase-2` aborts, the APFS container is damaged. 353 writes had failed with errno 19, then our USB driver had gone on writing to the disk that was back. Never seen in the 343 earlier runs with a disk. Mended by patch 0249 |
| `m27-ssd-03` | the same, 08:30 to 09:12 | the disk written again, `dtvwifi=2` | macOS's Wi-Fi menu | the networks are listed; the home network asks for « a WPA3 password », then « connection failed », and macOS never asks the driver to join. 42 minutes without a fault, then the SSD pulled out while macOS ran: panic, as it must |
| `m27-ssd-04` | the same, 09:13 to 09:34 | kernel `w109` (patch 0249), prelink `g1-sb71`: a network of WPA2 and WPA3 is shown to macOS as WPA2 | the disk that was pulled out; the menu again | the disk is sound (`reloading after unclean unmount`). Still « WPA3 »: the box sends the same name twice on a channel, WPA2 and WPA3 alone. Clean shutdown |
| `m27-ssd-05` | the same, 09:35 to 09:41, and `20261227-093920` | prelink `g1-sb72`: what the driver cannot join is kept back from macOS | the menu again | macOS asks for a WPA2 password; **joined from macOS's own menu**: `macOS wants to join: authentication 1`, channel 36, the keys set 0.23 s later, `macOS says that the link is up`; Safari shows a site, the clock is set by the network |
| `m27-ssd-06` | `20261227-093920`, 09:41 | the same, restarted from the Apple menu | whether the network comes back | **joined again by macOS alone**, about 35 s after the kernel's start |
| `m27-ssd-07` | `20261227-093920`, 13:01 | the disk brought to the Mac for its start files only (kernel `w110`, prelink `g1-sb74`, WPA3 by the firmware), and the Metal bundle `u96` installed by the board itself | one everyday start that installs the bundle and restarts by itself, then the strict start | **the update works**: 4 files installed, none refused, `config.txt` strict again. The icons of System Settings have their symbols. The network is joined again in WPA2. **System Settings and the Finder die at the first live scroll**: `Failed to create performance regulator work interval (error 1)`, seen once before on 2026-12-19 |
| `m27-ssd-08` | `20261227-093920`, 13:32 to 14:10 | kernel `w112` (patches 0250 and 0251), prelink `g1-sb76`, update `u97`, WPA3 on (`dtvwifi_sae` left at 1) | one everyday start that runs the two probes and restarts, then the strict start; scrolling; WPA3 | the kernel gives **77 of the 79 answers of a Mac**, the two others on purpose (`aio_readv`, `aio_writev`). The desktop is on the screen 53 s after the firmware's first line. System Settings and its About page open, and no application has died since. **WPA3 works**: the network taken from macOS's list, `macOS wants to join: SAE`, channel 36, associated 0.6 s later, the keys made by the firmware, `macOS says that the link is up`. A first try half an hour before, by "Other…" as far as the log tells (a search for one name), ended in « incorrect security type » without a request to the driver. Seen on the way: the kernel's USB driver printed what some reports of the keyboard held (patch 0252). Said by the author the same day: **Apple's Magic Mouse** was paired by Bluetooth and works |
| `m27-ssd-09` | `20261227-172643`, `-172954`, `-173341`, 17:27 to 17:34 | the same disk, untouched; the board halted since 14:50, then its power cut for 3 s | the network after a cold start; the login window with a password typed | **joined again by macOS alone, in WPA3**: `macOS wants to join: SAE` 28 s after the kernel's first line, associated 0.7 s later, the link up at 39 s. **The author closed the session, typed the password at the login window, and the desktop came back**, with the keyboard and the pointer: said by them, and the desktop seen by the capture a few minutes later. The serial cable was out from 17:31:30 to 17:33:41, so the console does not have it. That disk opens its first session by itself: a cold start that waits at the login window was seen under QEMU only |
| `m27-ssd-10` | `20261227-173341`, 21:33 to 21:37 | **the Beta 01 kit's own disk** (kernel `w113`, prelink `g1-sb77`, module `u96`), written by the installer's `write` on the SSD, erased; the author answered its questions and typed the drive's name | the first start, as a stranger's; the SSD on the blue port next to the keyboard's receiver, on one USB controller (`xhci[1]`), where it had always been alone on the other | **no start, twice out of twice**: the loader reads the disk, the kernel sees it once (`port 3: SuperSpeed device 152d:0562, slot 2`), then `address device: completion code 4` every second, and after a minute `Failed to mount root device`. Not of this kernel: the disk scan runs before the link of the disk is up, the HID scan, which the keyboard makes last, then addresses the disk and lets it go, and a USB3 port was never reset, so that the disk kept its address and answered no other. Mended in the kernel's tree (patch 0253, kernel `w114`), **not on the board yet**; `tests/xhci_hid_host.c` has the case |
| `m27-ssd-11` | `20261227-173341`, 21:44 to 21:56 | the same disk on the other blue port | the same first start | **it starts**: root mounted 17 s after the power, the login window about 70 s after it, in French, waiting for the password of the account made by the installer: the first cold start that waits there on the board. **The author typed it, the desktop came, and joined their network in WPA3 from the menu** (associated 0.6 s after the request); the clock, which started at the hour of the disk's making, was then right. No panic. Behind the login window, the picture was green but for a corner: `VTMTSComputeFunction1x1`, refused 41 times for a threadgroup buffer without a length, which that kernel does not use there (mended in `air_metal.c`, module `u98`, not on the board yet). An extension of Notes died six times (SIGTRAP, `com.apple.Notes.…`), as at the first starts of 2026-12-19 and of this morning, then no more |
| `m27-ssd-12` | `20261228-013358`, 06:58 on | **a disk written by the installer's application**, from its download, opened by the author as a stranger would (macOS's quarantine on it), kernel `w114`, prelink `g1-sb79`, module `u98`; the SSD of 128 GB, erased | the first start, the SSD on the blue port next to the keyboard's receiver, where `m27-ssd-10` did not start | **it starts at the first try**: root mounted 14 s after the power, on `xhci[1]` with the keyboard's receiver, no `address device` refused; the login window about 90 s after the power, in French, its picture right, no green. **The author opened the session, joined their network in WPA3 from the menu** (associated 0.7 s after the request), **and says that the mouse and its scrolling work, and that « About This Mac » shows the drawing of the board.** But `firstboot.sh` never ran (no `first boot:` in the log, where `m27-ssd-11` has it 46 s after the power): an hour later a picture of the screen shows California's hour, nine minutes late, for no time server was asked. The application came from a download, macOS marks each of its files (`com.apple.quarantine`), `copyfile(3)` carries the mark over, and launchd refuses a job whose file is marked: none of ours was started. No trial had seen it: they were made from files without the mark. Mended in `tools/installer/filetree.py`; two disks made from marked files, under QEMU: launchd refuses the four jobs of the old one (`Plist has the com.apple.quarantine xattr set`, error 155) and starts those of the new one; not on the board yet. No panic, no program that died in the first nine minutes, not even the extension of Notes. The application, its Python and its engine ran from the place where the quarantine puts them, and wrote the drive. The installer now writes the time zone's link `/etc/localtime` itself too, for a login window that comes before `firstboot.sh` (not on the board yet). The evening's disk (`m27-ssd-11`) had run nine hours until its shutdown by the menu, without a panic |
| `m27-ssd-13` | `20261228-093419`, 13:35 on | **a disk written by the application of the release page** (Beta 01, `v0.1.0-beta.1`, taken with a browser by the author), kernel `w114`, prelink `g1-sb79`, module `u98`; the SSD of 128 GB, erased and written again | the first start, the SSD on the blue port next to the keyboard's receiver; do the first start's jobs run on the board? | **They do**: `first boot: done` 58 s after the power, for the first time from a disk that a download made (`m27-ssd-12` never said it). Root mounted 14.6 s after the power, no `address device` refused, the login window at 77 s at the latest, in French, its picture right. Its clock said 11:41, in the right time zone: the hour at which the disk was made, for the board has no battery and there was no network yet. The author opened the session and joined their network in WPA3 from the menu at 13:43:42; twelve seconds later a picture of the screen shows 13:43, the Mac's hour. No panic in the first eight minutes. Two things known before: the extension of Notes behind its widget died four times in a minute, and macOS caught `audiomxd` using more than half a processor for three minutes. The computer's name was set by the same script, which would have said a refusal; it was not read on the screen |
| `m27-ssd-14` | `20261228-173424`, 17:45 on | the disk of `m27-ssd-13` with a **bench account** of its own (opens by itself, `sudo` without a password, ssh with the bench's key only; never in a kit), started from kernels `w116` then `w117` (patches 0254 to 0256), prelinks `g1-sb82` to `g1-sb84`, modules `u98` then `u100`; `dtvhidserial=1` | the first runs worked from the Mac alone: keyboard and pointer over the serial line, then ssh | **The keyboard and the pointer over the serial line work on the board** (patch 0255): the restart asked for with the pointer in the login window's menu, the bench session open 45 s after the click; 0 wrong frame in 4096. **The cause of the busy core is found** (`sample` of `netbiosd`): `getvfsbyname(3)` asked for 1,836,278,895 numbers, for two file systems of our image had four letters for a number. With `w117` (patch 0256) `vfs.generic.maxtypenum` is 28 (31 on a Mac), and `netbiosd` has used 0.22 s in 8 min, against 81 s in 2 min 40 s before. **A FAT partition mounts** (FSKit, 1.6 s for BOOT): the start files were written through it from the running system, read back the same, `fsck_msdos` clean. **Disk images open** (`g1-sb84`: Apple's DiskImages kexts were never in the prelink; before, `hdiutil`: device not configured): FAT32, exFAT, APFS and HFS+ images written, detached, attached and read back the same, a compressed one too, and one opened by a double click. The probes of patches 0254 and 0256 answer as a Mac's kernel, line for line; an application built for macOS 14 scrolls (`NSScrollingConcurrentVBLMonitor`). WPA3 joined by itself at each start in the strict profile. **Seen and not explained:** Spotlight's icon of the Calculator is coloured noise, and those of System Settings' panes are missing (`u98` and `u100`; the Finder's and the Dock's are right; `RGBA16Float` pictures, it seems); in the everyday profile macOS keeps the Wi-Fi off (`Off (forced)`), twice out of twice; `dmd`, `ScreenTimeAgent` and `UsageTrackingAgent` crash every ten seconds or so for minutes after a login, and the Spotlight extensions of Notes and Voice Memos six times each |
| `m27-ssd-15` | `20261228-173424`, 20:30 on | the disk of `m27-ssd-14`, kernel `w117`, prelink `g1-sb84`, module `u101`, strict profile | are Spotlight's icons right (Q191)? | **They are**: the Calculator's, and those of System Settings' panes with their badge. A checkerboard of our own, of 64, 128 and 256 pixels, in 8 and 16 bits, is right at six sizes from 128 down to 24 points, where all below half its size were noise or nothing before; `CARenderer` in a program of ours gives 0 wrong pixels of 31,840 in each depth, as a Mac. System Settings and the Finder as before. No panic. Seen and not explained: a mounted disk image has no icon on the desktop (Q193) |
| `m27-ssd-16` | `20261228-173424`, 21:03 to 21:15 | the same disk; for the repair a bench payload with the strict profile's line and System Integrity Protection off | why do `dmd`, `ScreenTimeAgent` and `UsageTrackingAgent` end at each start of the bench account, 18 times each in 23 minutes? | **For the account's folder under `/private/var/folders` had no label.** Its first session was in the everyday profile (`m27-ssd-14`): macOS asked for the label `folders`, our stand-in said yes and wrote nothing, and with System Integrity Protection on each data vault below is refused to its owner (error 5), its own label right or not. The author's account, made in the strict profile, has the labels and never had these ends. The folder set aside, macOS made a labelled one at the next start, and the three run at the first try, no crash in two minutes. `vaults.sh` does this now. With Apple's Sandbox on and System Integrity Protection off **the Wi-Fi is joined by itself**: what keeps it off in the everyday profile is the stand-in, not the missing protection (Q192). Left: `locationd` ends once at each start |
| `m27-ssd-17` | `20261228-173424`, 21:39 to 21:43 | the same disk, its start files from a kit of this tree: the profile `open` in the place of `everyday` | does it do what `everyday` was for, without what it broke? | **Yes.** Started in `open`: Apple's Sandbox and AMFI on (`dtvapplesec=255`), the Wi-Fi joined by itself, a file written into a folder of the system's that `strict` refuses. The folders of temporary files that macOS made there for four services have their label. Back in `strict`: the write is refused, `dmd`, `ScreenTimeAgent` and `UsageTrackingAgent` run at the first try, no crash in the first minute. Not tried: an account whose very first session is in `open` |
| `m27-ssd-18` | `20261228-173424`, 21:55 on 28 December to 04:30 on 29 December | the disk of `m27-ssd-17`, strict profile, module `u101`; kernel `w117`, then `w118` to `w120` (patch 0257; prelink `g1-sb87`); hard trials before Beta 03 | what breaks when it is pushed? | **With `w117`:** 6 GB of memory asked of 4, 6 GB written and read in disorder, 20,000 small files, twelve disk images at a time, ten Wi-Fi cuts, 200 MB each way beside a busy processor, 25 services killed (they came back, `fskitd` when it was asked for), four cores and WebGL for four minutes (69 °C): no wrong byte, no panic; ten restarts of ten (the desktop at 47 to 61 s, the Wi-Fi at 52 to 76 s). But `locationd` crashed at 8 starts of 13, and a program with two threads of different priorities on one serial queue failed within seconds: Q194. **With `w120`:** `wait_owner_guest` answers as a Mac, `lost_request_guest` is right where a Mac fails (Q196), 14 mixes of 14 and 14 rounds of 14 under load are right, up to three times as many blocks a second; six restarts of six and no crash. On the way `w118` stopped at once with queues over a queue (a reference given back twice, ours) and `w119` stopped the program for ever in one round of a dozen (macOS's own rule). **Four hours of endurance with `w120`** (00:05 to 04:09, `tools/bench/soak`, 61 rounds: applications, Grapher, WebGL, web pages, another display size and back, moved windows; no sound): the same window server to the end, no crash report, no GPU fault in 6.9 million jobs, 57 °C at most, and no memory that grows. `soakread.py` says « BAD » for `procs` alone (281 after ten rounds, 347 at the end, 5.6 an hour): each is one more service of Apple's, started once, 17 of them at the same minute; at the desktop's first minutes there are 558. Its step for web sites counts connections to the bench's relay, so it said nothing here, on the Wi-Fi; the pages were open in Safari at the end. **Then the power was cut three times in the middle of heavy writes** (two files of 600 MB written over and over, folders copied and removed): the desktop came back alone in 38, 36 and 56 s, the 300 files written before each cut were right, and Apple's `fsck_apfs` finds nothing to say of the container and its volumes. **The first trials again with `w120`** (04:21 to 04:29): 6 GB of memory asked of 4 for 150 s and 6 GB of disk in disorder without a wrong word, twelve disk images of twelve, 26 services killed (23 came back alone; `iconservicesagent`, `iconservicesd` and `fskitd` when they are asked for), ten Wi-Fi cuts of ten mended in 1.1 to 2.8 s. The kernel and the module on the board are those of the kit (`kern.uuid`, MD5). One board, one drive |
| `m27-ssd-19` | `20261229-013431`, 07:07 to 07:36 on 29 December | **a disk written by the application of the release page** (Beta 03, `v0.1.0-beta.3`, taken with a browser by the author), kernel `w120`, prelink `g1-sb87`, module `u101`; the SSD of 128 GB, erased and written again | does what a stranger downloads start a board? | **It does.** Untouched: the root mounted 14.5 s after the power, `first boot: done` at 58 s, the login window in French with the hour at which the disk was made (no network yet), no crash. The author opened the session and joined their network in WPA3 from the menu at the first try, in 0.7 s. Then a bench account again (the author's yes; its first files had the trust cache of the last disk, so AMFI refused the Metal module and the window server ended ten times: ours, for the application signs the module for each disk; right with the disk's own `trust.cache`). In `strict`: `wait_owner_guest` and `work_interval_guest` answer as a Mac, `lost_request_guest` is right, ten rounds of 24 threads on six queues without a stop, 5 GB of memory asked of 4 and 3 GB of disk without a wrong word, FAT32, exFAT, APFS and HFS+ images; Safari, Notes and System Settings seen right on the screen; three restarts of three (the desktop at 49 to 53 s, the Wi-Fi at 52 to 74 s), `fsck_apfs` finds nothing. **A fault, on any account's first session:** `com.apple.Notes.SpotlightIndexExtension` ends again and again (SIGTRAP): it is given no folder, for it runs under the system's persona and not the user's (Q197). Nothing of it is seen on the screen |
| `m27-ssd-20` | `20261229-013431`, 07:46 to 08:03 on 29 December | the disk of `m27-ssd-19`, its start files with kernel `w121` (patch 0258) and prelink `g1-sb88`, then `w120` and `g1-sb87` again for the comparison | is the rule of a Mac for personas what the extension of Notes misses (Q197)? | **Yes.** `usermanagerd` gave a persona 11 times and then 23 times, none refused; with `w120` 293 were refused in three minutes and none was right. With Spotlight's index and the notes of the bench account put away, a restart and Notes opened: with `w120` the extension ended 3 times in 40 s, `FAILED_TO_FETCH_CLIENT_LAUNCH_PERSONA` each time, and that of Podcasts was refused its folders too; with `w121` it is started in each of two trials, does its work and does not end. `wait_owner_guest` and `work_interval_guest` as a Mac, `lost_request_guest` right, eight rounds of 24 threads without a stop, memory and disk right. No panic |
| `m27-ssd-21` | `20261229-013431`, 08:13 to 10:27 on 29 December | the disk of `m27-ssd-19`, kernel `w121`, prelink `g1-sb88`, module `u101`, strict profile: the kernel of Beta 04 | does it hold? | **Yes.** Two hours of endurance (30 rounds: applications, Grapher, WebGL, web pages, another display size and back, moved windows; no sound): `soakread.py` says OK, the same window server to the end, no crash report, no GPU fault in 3.4 million jobs, nothing that grows. Then the power cut three times in the middle of heavy writes: the desktop back alone in 37, 38 and 44 s, the 300 files written before each cut right, `fsck_apfs` with nothing to say of the container; four restarts of four (the desktop at 49 to 60 s, the Wi-Fi at 53 to 60 s). No panic, no crash report. One hole found by reading and seen here: a program without rights may set the clock (`settimeofday()` answers 0 where a Mac says `EPERM`), an open point of `docs/security-debt.md`. `gpu_h` rose by 84 handles an hour and `procs` by 10.5, both called flat by the reader. A new disk made by the application of Beta 04 did its first start in the emulator, `firstboot` ended with 0; `mobileactivationd` ends there again and again, as in every emulator run since 26 December, and never on the board. One board, one drive |
| `m27-ssd-22` | `20261229-013431`, 11:11 to 11:46 on 29 December | the disk of `m27-ssd-19`, kernel `w122` (patches 0259 and 0260), prelink `g1-sb89`, module `u101`, strict profile | do an ordinary program's rights and limits answer as on a Mac? | **Yes**: `tests/guest/mac_rights_guest.c`, twelve answers of twelve as macOS 27.0.1; with `w121` seven were others, of which four let a program do what a Mac refuses (the clock, a reserved port of one address in IPv4 and IPv6, the CPU limit of another process). The clock is still set from the network by itself, the Wi-Fi joined, Safari and System Settings open. 32 minutes of endurance, 8 rounds: no crash, no GPU fault, 59 °C; `soakread.py` sees the compressor and the GPU's handles rise, as in the first 8 rounds with `w120`, for the run is as long as its warm-up. `wait_owner_guest` as a Mac, `lost_request_guest` right, memory and disk without a wrong word. The two teams of a shared semaphore were not tried. A long endurance is still to be done. |
| `m27-ssd-23` | `20261229-113444`, 12:19 to 12:43 on 29 December | the disk of `m27-ssd-19`, kernel `w123` (patch 0261), prelink `g1-sb90` (`DtvHardwareReset` fed from an interrupt), `dtvwatchdog=15`; three more starts with `dtvwdogtest=1`, `2` and `3`, that stop the kernel on purpose after 120 s | does the board start again by itself, and never without a reason? | **It does.** A panic at 12:23:27: the firmware's first line 17.4 s later, the desktop back alone. The core of the timer held in its interrupt: back 12 to 17 s after. No thread call from 12:31:34 on: the firmware's first line at 12:33:46, two minutes and 12 s later. After each, `fsck_apfs` finds nothing to say of the Data volume. With the usual line the longest time between two feeds is 5.0 s, and between two thread calls 5.0 s, the first minute's load of 119 included. Then six minutes of everything at once: eight busy programs, 6 GB of memory asked of 4, the disk written and read, 24 threads on six queues, WebGL in Safari and applications opened again and again, a load of 560 with 4 GB of swap: 5.001 s between two feeds at most and 5.002 s between two thread calls, of the 15 and 120 that they have. No start again, no wrong word. A kernel that stops while it shuts down was not tried: the counter is off by then. |
| `m27-ssd-24` | `20261229-113444`, 12:57 to 14:06 on 29 December | the same disk, kernel `w124` (patch 0262), module `u103`, prelink `g1-sb91`, then `g1-sb92` (the Wi-Fi link in DDR50, `dtvwifi_ddr`) | do the five mendings of the afternoon work on the board? | **They do, the Wi-Fi at the second try.** `isa_guest`: `ldapur` and `stlur` across 16 bytes end in SIGBUS, no wrong answer left. `drawable_guest`: the texture of a layer was of no layer and Core Image drew nothing into it, for its usage read 0; both answers and both pictures are a Mac's now (`u103`). The first start with DDR50 was a panic, and so were the 16 after it, the board starting again by itself each time: `eor3` in the loop that makes the test patterns, for our drivers were compiled for an M1. The disk went to the Mac for new start files. Then: `link: DDR50, 400 Mbit/s before overhead (I/O signalling 0)` at the first try, the firmware read back, the network joined. Raw TCP, the processor 92 % idle, -32 dBm, 5 GHz, 80 MHz, four times six seconds each way: with DDR50 9.9 MB/s sent and 10.4 received; with `dtvwifi_ddr=0` 9.9 and 7.2. What is sent is held by something else, about 145 µs a packet. |
| `m27-ssd-25` | `20261229-152317` and before, 14:13 to 18:30 on 29 December | the disk of `m27-ssd-19`, kernel `w124`, prelink `g1-sb92`, module `u103`, DDR50, `dtvwatchdog=15`, strict profile: the start files of Beta 05 | does it hold? | **Yes.** Four hours of endurance (60 rounds: applications, Grapher, WebGL, web pages, another display size and back, moved windows; no sound): the same window server to the end, no crash report, no GPU fault in 6.9 million jobs, no memory that grows, 58.2 °C at most. `soakread.py` says « BAD » for `procs`, 353 at the end where `w120` had 347 with the same step at the 48th round: macOS's own services, one of each, started at their hour. Its « site failures » are ours: `soak.sh` counts the connections to the bench's relay, and the board has not used it since it is on Wi-Fi; Safari was seen on debian.org. Then the power cut three times in the middle of heavy writes: the desktop back alone in 38, 36 and 40 s, the 300 files written before each cut right, `fsck_apfs` with nothing to say; four restarts of four (the desktop at 51 to 59 s, the Wi-Fi at 57 to 76 s). No panic, DDR50 at each start. **One thing had escaped us:** `mds_stores`, Spotlight's index service, crashes while the machine goes down, at three of these four restarts. The trials read the serial log from the next start on, and missed it. The older logs have it 16 times since the evening of 28 December, always while going down and always at the same place, with the kernels of Beta 02 to 04: « without a crash » in `m27-ssd-18` and `-21` is true of the machine that runs, not of the one that stops. Search works after it, and a Mac has the same crash (Q198). A new disk made by the application of Beta 05 did its first start in the emulator, `firstboot` ended with 0. One board, one drive |
| `m27-ssd-26` | `20261230-181041`, 18:13 to 18:37 on 30 December | the disk of `m27-ssd-19`, kernel `w126` (patches 0263 and 0264), prelink `g1-sb96`, module `u103`, the loader that takes `nvram.bin`, strict profile | are macOS's NVRAM settings there after a restart? | **They are saved, and the board does not restart.** The file is read, saved and read again (`ret=00000000`, where Beta 05 has `e00002d8`); but the restart stands still at `unmount(0) /dev`, twice of twice, and only a power cut ends it. Our driver kept the start partition open by `/dev`: `fskit_helper` waited on it from the first minute (state `U`), `diskutil` saw no partition of the disk. Seen on the way: macOS puts the password of the Wi-Fi in NVRAM (`current-network`, `preferred-networks`), so it was in clear on `BOOT`. The driver was put out of the way by one word of `config.txt`, written with `dd` |
| `m27-ssd-27` | the same, 18:40 to 18:53 | the same disk, prelink `g1-sb97`: the partition as an `IOMedia`, open for a transfer only, and the secrets refused; then `dtvpanicafter=300` for one start | the same; and does a panic leave a report? | **Both do.** Three restarts of three, 67 to 71 s; a setting made just before the restart is kept; no name of a secret in the file, and those that `g1-sb96` had written are gone. The panic: the firmware's first line 15 s later, `log of the start before kept`, the checksum right, Apple's `panic-base` report 42 s after the start and the whole one (1.08 MB, "Raspberry Pi 5 Model B") within a minute; macOS says in a window that the computer was restarted because of a problem |
| `m27-ssd-28` | the same, 18:54 to 19:02 | `m27-ssd-27`'s start files, the power cut in the middle of heavy writes with a save of the NVRAM in a loop | do the files and the settings survive? | **The first cut, yes; after the second the board starts no more**, at each try: `nvram: empty (no file)`, then `load error: root image behind a compressed payload is not supported`. Read on a Mac: the first bank of `nvram.bin` was 16 KiB of zeros, a page that the SSD lost whole, the second bank right (generation 23). The loader knew the file by the header of the first |
| `m27-ssd-29` | the same, 20:14 to 20:30 | the same disk with its damaged file, kernel `w126`, prelink `g1-sb98`, the loader that knows the file by either bank: the start files of Beta 06 | does it start, and are the cuts harmless now? | **It starts at the first try from the damaged file** (`from the disk, bank 1, generation 23`). Then five cuts of five: the root after 14 to 16 s, 300 files of 300 right, `fsck_apfs` finds nothing, the newest whole bank read (generations 31 to 41). The desktop came after some 98 s: with a panic report that nobody had answered, macOS asked first whether to open the applications again, 60 s. The report ignored, a restart takes 58 s |
| `m27-ssd-30` | the same, 20:33 on 30 December to 00:36 on 31 December | the same disk, the start files of `m27-ssd-29`, untouched | does it hold? | **Yes.** Four hours of endurance (60 rounds: applications, Grapher, WebGL, web pages, another display size and back, moved windows; no sound), 14,560 s: the same window server to the end, no panic, no crash report, no step that hung, no GPU fault in 6.7 million jobs, no memory that grows, 59.3 °C at most. In the fourth round, beside it: six applications opened, 313 MB/s written, and Pectin's `window_pictures`, 20 pictures of 20 right with 1 and with 40 layers. `soakread.py` says « BAD » for `procs`, as in `m27-ssd-25`: 316 at the fourth round, 358 at 22:17, 368 at the end. `launchd.log` names them: of the 362 services alive at the end, 61 had started after 20:50, and they are all macOS's own (`backupd`, `photoanalysisd`, `ScreenTimeAgent`, `storagekitd`…), one of each, but for XProtect's plug-in: one for the user, one for the system. None is ours. Its « site failures » are the bench's relay again. The board then went off by itself, left no report, and started again: ssh after 51 s. One board, one drive |
