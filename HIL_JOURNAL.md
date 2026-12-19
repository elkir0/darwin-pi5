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

