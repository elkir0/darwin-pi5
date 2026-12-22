# BCM2712 HDMI Modes, KMS, and Underscan Study (darwin-pi5)

<!-- SPDX-License-Identifier: MIT -->

Study based strictly on `inputs/`. Deductions are marked **inferred**; gaps absent from `inputs/` are marked **unknown**.
Today on the Pi 5 bench, firmware drives HDMI1 (display ID 7) at the PiKVM capture dongle's preferred `1920x1080@60` (`148.5 MHz`, 32 bpp, pitch `7680`), while `DtvMobileFramebuffer` announces one mode (`inputs/ours/journal-edid.md:15-20`, `inputs/pectin/display_hotplug.hpp:23-29`).

## 1. Multiple Modes Without Changing the HDMI Signal

### What macOS needs from our driver
`DtvMobileFramebuffer` subclasses `IOMobileFramebufferLegacy` (`inputs/ours/DtvMobileFramebuffer.cpp:2-3`). Currently `dtvAnnounceDisplayMode()` (`inputs/ours/DtvMobileFramebuffer.cpp:1018-1184`) publishes:
- One `IOAVVideoColorElement` (ID `0` at `+0x10`, Score `1` at `+0x18`, `inputs/ours/DtvMobileFramebuffer.cpp:1120-1143`) under `ColorElements`.
- One `IOAVVideoTimingElement` (ID `0`, Score `1`, 80-byte `IOAVVideoTimingData` with width `+0x08`, line rate `+0x18`, height `+0x28`, 16.16 refresh `+0x38`, `inputs/ours/DtvMobileFramebuffer.cpp:1152-1178`) under `TimingElements`, plus `DisplayWidth`, `DisplayHeight`, and `DPTimingModeId` (`inputs/ours/DtvMobileFramebuffer.cpp:1180-1182`). With `dtvfbmode=1`, that single mode is `gConsoleVideo` (`1920x1080`, `60x34 cm`, `inputs/ours/DtvMobileFramebuffer.cpp:1026-1032`).

To offer several resolutions in System Settings > Displays (**inferred** from `inputs/malum/display_modes.hpp:3-5` and `inputs/ours/DtvMobileFramebuffer.cpp:901-912`):
1. Publish an `OSArray` of multiple `IOAVVideoTimingElement::copyProperties()` dicts under `TimingElements`, retaining each `IOAVVideoTimingElement` with a unique ID at `+0x10` and `setColorElements(gColorObjs)` called before `copyProperties()` (`inputs/ours/DtvMobileFramebuffer.cpp:379,1163-1175`).
2. Update slot 291 `set_digital_out_mode(timing, color)` (`inputs/ours/DtvMobileFramebuffer.cpp:898-912`) — which today accepts only `(0, 0)` and returns `0xe00002bc` otherwise — to look up `timing`, update `kFB_DisplayWidth` (`+0x1bf0`) / `kFB_DisplayHeight` (`+0x1bf4`, `inputs/ours/DtvMobileFramebuffer.cpp:99-100,1291-1292`) and `DisplayWidth`/`DisplayHeight`/`DPTimingModeId`, and reconfigure scanout.
3. Return active mode dimensions from slots 363/364/365 (`display_width`, `display_height`, `get_display_size`, `inputs/ours/DtvMobileFramebuffer.cpp:977-1010`), which currently return `gConsoleVideo.v_width`/`v_height` unconditionally.
4. Bound `dtvPresent()` (`inputs/ours/DtvMobileFramebuffer.cpp:1901-1906,1999-2004`) and `dtvCursorDraw()` (`inputs/ours/DtvMobileFramebuffer.cpp:2236-2241`) by active mode dimensions; note `dtv_v3d_present` (`dtvfbgpu=1`) currently runs only when `surfaceWidth == gConsoleVideo.v_width && surfaceHeight == gConsoleVideo.v_height` (`inputs/ours/DtvMobileFramebuffer.cpp:1999-2004`).

### What Malum's mode list does
`inputs/malum/display_modes.hpp` is freestanding and host-testable (`inputs/malum/display_modes.hpp:4-5`), capped at `kMaxModes = 16`, `kTimingIdBase = 1000`, `kColorIdBase = 100` (`inputs/malum/display_modes.hpp:11-13`):
- `ModeTable::build(fb_w, fb_h, active_refresh_mhz, edid128, multi_mode, base_id)` (`inputs/malum/display_modes.hpp:138-207`) parses up to 4 EDID block-0 DTDs at bytes `54 + i*18` via `parse_dtd` (rejecting interlaced, outside `640x480..4096x2160` or `23..240 Hz`, `inputs/malum/display_modes.hpp:54-91`), inserts `(fb_w, fb_h)` first as `preferred=true`, then appends remaining DTDs, EDID Standard Timings (bytes `38..53`, filtered to `<= fb_w x fb_h`, `inputs/malum/display_modes.hpp:168-189`), Established Timings (`800x600@60`, `1024x768@60`, `1280x1024@75`, `inputs/malum/display_modes.hpp:191-193`), and fallback 60 Hz modes `{1920x1080, 1600x900, 1280x720, 1024x768}` (`inputs/malum/display_modes.hpp:197-206`), deduplicating within `300 mHz` (`inputs/malum/display_modes.hpp:107-112`). On our bench dongle's EDID (`inputs/ours/journal-edid.md:17-18`), this yields `1920x1080`, `1600x900`, `1440x900`, `1280x1024`, `1280x960`, `1280x800`, `1280x720`, `1024x768`, `800x600`.
- `build_av_timing()` (`inputs/malum/display_modes.hpp:210-261`) fills the 80-byte `AvTiming` (`IOAVVideoTimingData`, `inputs/malum/display_modes.hpp:41-46`) with real DTD blanking/porch/sync/polarity or defaults (`h_fp=48, h_sw=32, h_bp=80, v_fp=3, v_sw=5, v_bp=23`), `pclk_hz` in `tail[0]`, and `ScanInformation` in `tail[2]` (`inputs/malum/display_modes.hpp:257-258`). It also computes `h.sync_rate` safely (`(v_total * refresh_16_16) / 1000`, `inputs/malum/display_modes.hpp:244`) without 32-bit overflow risk at tall modes (**inferred** vs `inputs/ours/DtvMobileFramebuffer.cpp:1154`).

### Option A (HVS plane scaling) vs Option B (Firmware mailbox reallocation)
| Dimension | Option A: HVS6 plane scaling onto unchanged `1920x1080` signal | Option B: Firmware mailbox framebuffer reallocation |
|---|---|---|
| Mechanism | Copy `modeW x modeH` into existing `gConsoleMap` (top-left, pitch `v_rowBytes`, **inferred**) and arm a scaled HVS6 dlist via `LPTRS` (`inputs/ours/dtv_hvs.c:364-391`). | Reallocate FB below `0x40000000` (`inputs/pectin/display_firmware_scanout.hpp:28,35-44`) via mailbox channel 8 (`alloc_framebuffer`: physical/virtual WH, depth, allocate/release/pitch, `inputs/malum/display_edid.hpp:72-78`). |
| Signal & FB stability | HDMI signal and `gConsoleVideo.v_baseAddr` never move; instant rollback to `f.original` (`inputs/ours/dtv_hvs.c:520-530`). | Moves firmware FB under WindowServer (`inputs/pectin/display_hotplug.hpp:258-262`), requires remapping `gConsoleMap` and updating kernel `dtv_v3d_present` (**inferred**); bounded by legacy 1080p mailbox limits (`inputs/pectin/hdmi_kms_bcm2712.hpp:5`). |
| Gaps (**unknown** in `inputs/`) | HVS6 non-UNITY scaled-plane dlist words (PPF/TPZ/LBM/destination rect): both `inputs/ours/dtv_hvs.c:55,165` and `inputs/pectin/hdmi_kms_bcm2712.cpp:459` only emit `UNITY` (1:1) planes. | Exact numeric mailbox tag IDs for FB allocate/release/physical WH/virtual WH/depth/pitch; whether VC6 firmware scales via HVS or alters HDMI timing; `DtvPlatform.h` only exposes single-tag calls (`inputs/ours/DtvPlatform.h:72-77`), whereas `FbAllocDiag` implies one multi-tag buffer (`inputs/malum/display_edid.hpp:72-78`, **inferred**). |

### Cost on our side & Recommendation
**Recommend Option A (HVS6 plane scaling).** It never moves the boot framebuffer, requires zero kernel ABI changes (`inputs/ours/DtvPlatform.h` untouched), keeps rollback trivial (`LPTRS`), and shares the exact HVS scaled-plane primitive needed for underscan (§3). Files that change:
- **New** `dtv_modes.c/.h`: freestanding C11 port of `inputs/malum/display_modes.hpp`, fed from `DtvEdid`'s `GET_EDID_BLOCK_DISPLAY (0x00030023)` block 0 (`inputs/ours/journal-edid.md:3,15-16`).
- `inputs/ours/dtv_hvs.h`, `inputs/ours/dtv_hvs.c` (plus `DtvHvs.cpp` shell, `inputs/ours/dtv_hvs.h:7`): add scaled-plane dlist builder and persistent `LPTRS` arm/restore alongside `dtv_hvs_flip_test` (`inputs/ours/dtv_hvs.c:405-537`).
- `inputs/ours/DtvMobileFramebuffer.cpp`: `dtvAnnounceDisplayMode`, slot 291, slots 363–365, `dtvPresent`, `dtvCursorDraw`.

## 2. Changing the HDMI Signal Itself (Pectin KMS)

Pectin's `inputs/pectin/hdmi_kms_bcm2712.cpp` drives BCM2712 VC6 C0 (`0x53`) and D0 (`0x54`) directly for `640x480..4096x2160`, `25–600 MHz` (`inputs/pectin/hdmi_kms_bcm2712.cpp:154-155,396-403`).

### Register banks (`inputs/pectin/hdmi_kms_bcm2712.cpp:21-32,152-173`)
- **Shared**: `HVS` `0x107c580000` (`0x1a000`, dlist `+0x4000`), `HD` `0x107c720000` (`0x100`), `DVP_CLK` `0x107c700000` (`0x10`).
- **Port 0 / Port 1** (`HDMI0->PV0->HVS ch0`, `HDMI1->PV1->HVS ch1`, `inputs/pectin/hdmi_kms_bcm2712.cpp:409`):
  - `hdmi`: `0x107c701400` / `0x107c706400` (`0x300`); `dvp_port`: `0x107c701000` / `0x107c706000` (`0x200`)
  - `phy`: `0x107c701d00` / `0x107c706d00` (`0x300`); `rm`: `0x107c702000` / `0x107c707000` (`0x80`)
  - `packet`: `0x107c703800` / `0x107c708800` (`0x200`); `csc`: `0x107c700100` / `0x107c700180` (`0x80`)
  - `pv`: `0x107c410000` / `0x107c411000` (`0x100`); `hd_vid_ctl_off`: `0x044` / `0x048`; `dvp_reset_bit`: `1` / `2`.

### Exact mode-set sequence (`disable_port` + `set_mode`)
1. **Clean disable** (`inputs/pectin/hdmi_kms_bcm2712.cpp:354-388,417`):
   - Clear `kPvVControl` (`+0x04`) bit 0 (`VIDEN`), poll `<=5 ms`, sleep `20 ms` for PV-to-HDMI FIFO drain (`inputs/pectin/hdmi_kms_bcm2712.cpp:362-364`).
   - Write `kHdmiRamPacketConfig` (`+0x0c4`) = `1<<16`; set `CLRRGB|BLANKPIX` (`(1<<23)|(1<<18)`) in `HD + hd_vid_ctl_off` (**erratum: never clear `ENABLE` bit 31, which locks the SoC**, `inputs/pectin/hdmi_kms_bcm2712.cpp:366-370`); sleep `2 ms`.
   - Clear `kPvControlEn` (`1<<0`) and set `kPvControlFifoClr` (`1<<1`) in `kPvControl` (`+0x00`, `inputs/pectin/hdmi_kms_bcm2712.cpp:372-373`).
   - If HVS `CTRL0` bit 31 is set, set `RESET` (`1<<30`) then clear `ENB` (`1<<31`, `inputs/pectin/hdmi_kms_bcm2712.cpp:375-379`).
   - Reset PHY (`kPhyResetCtl=0`, `kPhyPowerupCtl=0`, `kPhyPllPostKdiv=1<<4`, `inputs/pectin/hdmi_kms_bcm2712.cpp:207-211,381`); clear `kHdmiScramblerCtl` (`+0x1e4`) bit 0 and SCDC reg `0x20=0x00` if active (`inputs/pectin/hdmi_kms_bcm2712.cpp:382-386`).
2. **Firmware clocks & DVP reset** (`inputs/pectin/hdmi_kms_bcm2712.cpp:420-453`, `inputs/malum/display_edid.hpp:6-8`):
   - Via firmware mailbox using `max_pclk` across ports, set rate + state(1): `kClkM2mc` (13, HSM) = `max(120 MHz, 1.01*max_pclk)` clamped to max; `kClkPixelBvb` (14) = `300/150/75 MHz` (`>297`/`>148.5`/`<=148.5 MHz`); `kClkDisp` (16) = max (`>=500 MHz`).
   - Via MMIO: clear gate bit `3+port` at `DVP_CLK+0x08`, pulse `dvp_reset_bit` in `DVP_CLK+0x04` (`10 us`), write `HD+0x00=0`, set `kDvpClockStopPixel` (`1<<1`) at `dvp_port+0x0bc`.
3. **HVS6 COB, display list & channel** (`inputs/pectin/hdmi_kms_bcm2712.cpp:322-335,455-486`):
   - Once per boot: ensure `HVS+0x20` bit 31 set (`(1<<31)|(8<<18)|(15<<4)`), write `0xffffffff` to `PRI_MAP0/1` (`0x38/0x3c` D0, `0xb8/0xbc` C0), set 4K COB (`ch2 0..3840`, `ch1 3856..19200`, `ch0 19216..34560` at `hvs_cob_off`, `+0x14` D0 / `+0x10` C0, `inputs/pectin/hdmi_kms_bcm2712.cpp:150,324-334`).
   - Write 8-word UNITY RGBA8888 plane (`w0=0x490cc007` D0 / `0x4900c007` C0, `w1=0`, `w2=0x0000fff0` D0 / `0x4000fff0` C0, `w3=((h-1)<<16)|(w-1)`, `w4=0xc0c0c0c0`, `w5=(upm_base<<16)|(upm_handle<<10)|(fb_pa>>32 & 0xff)` with `base=0/256, handle=1/2`, `w6=fb_pa`, `w7=stride&0x1ffff`) + two `0x80000000` END words, `dsb sy`, write `LPTRS`, pulse `CTRL0=1<<30`, set `CTRL1` (`+0x04`) bit 8 (`BGENB`), enable `CTRL0=(1<<31)|((w-1)<<16)|(h-1)` (`inputs/pectin/hdmi_kms_bcm2712.cpp:458-486`).
4. **SCDC (>340 MHz) & VC6 PHY/PLL** (`inputs/pectin/hdmi_kms_bcm2712.cpp:186-261,337-343,488-495`):
   - If `pclk_hz > 340 MHz && scdc_supported`, write SCDC `0x20=0x03` over DDC I2C `0x54` (`inputs/malum/display_edid.hpp:68`) and set `kHdmiScramblerCtl` bit 0.
   - **Pixel clock math** (54 MHz ref): find midpoint integer `vco_div` keeping `vco_hz = pclk_hz * vco_div * 10` in `[8 GHz, 12 GHz]`; Rate Manager 9.22 fixed-point `rm_offset = (((vco_hz * 2) << 22) / 54_000_000) >> 2` (`inputs/pectin/hdmi_kms_bcm2712.cpp:187-205`).
   - Write `kPllMisc[0..8]` to `phy+0x060..0x080`, `kPhyPllRefclk` (`+0x01c`) = `(1<<13)|54`, `kPhyResetCtl` (`+0x000`) = `0x7f`, `rm+0x018` (`kRmOffset`) = `(1<<31)|rm_offset`, `kPhyPllVcoclkDiv` (`+0x02c`) = `(1<<10)|vco_div`, `kPhyPllCfg` (`+0x044`) = `0`, `kPhyPllPostKdiv` (`+0x028`) = `(2<<2)|1`, 3-band TX drive `kPhyCtl0..2/Ck` (`+0x008..0x014`: `<=222`, `222..297`, `>297 MHz`), `kPhyTmdsWordSel` (`+0x054`) = `3` (`>=340 MHz`) else `0`, `kPhyPowerupCtl` (`+0x004`) = `0x1cf`, `kPhyPllPowerupCtl` (`+0x194`) = `1`, pulse `kPhyPllResetCtl` (`+0x190`) bit 0 low `10 us` then high, sleep `2 ms` (`inputs/pectin/hdmi_kms_bcm2712.cpp:219-260`).
5. **HDMI core timing & pixel clock** (`inputs/pectin/hdmi_kms_bcm2712.cpp:497-530`):
   - Set `kSchedManualFormat|kSchedIgnoreVsyncPred` in `kHdmiSchedulerCtl` (`+0x0e8`); write `kHdmiHorza` (`+0x0ec`: `(h_fp<<16)|(vpos<<15)|(hpos<<14)|w`), `kHdmiHorzb` (`+0x0f0`: `(h_bp<<16)|h_sw`), `kHdmiVerta0`/`1` (`+0x0f4`/`+0x100`: `(v_sw<<24)|(v_fp<<16)|h`), `kHdmiVertb0` (`+0x0f8`: `v_bp`), `kHdmiVertb1` (`+0x104`: `(((w+h_blank)>>1)<<16)|v_bp`), `kHdmiDeepColorCfg1` (`+0x18c`: `INIT_PACK_PHASE=2`, 8 bpc), `kHdmiGcpWord1` (`+0x198`: `CLEAR_AVMUTE 1<<4`), `kHdmiGcpConfig` (`+0x194`: `1<<31`), `kHdmiMiscCtl` (`+0x114`: `pixel_rep=0`), and clear `dvp_port+0x0bc` (`kDvpClockStop=0`).
6. **PixelValve timing & enable** (`inputs/pectin/hdmi_kms_bcm2712.cpp:532-549`):
   - Program `kPvHorza` (`+0x0c`: `(h_bp<<16)|h_sw`), `kPvHorzb` (`+0x10`: `(h_fp<<16)|w`), `kPvVControl` (`+0x04`: `CONTINUOUS|ODD_TIMING`), `kPvVsyncdEven` (`+0x08`: `0`), `kPvVerta` (`+0x14`: `(v_bp<<16)|v_sw`), `kPvVertb` (`+0x18`: `(v_fp<<16)|h`), `kPvMuxCfg` (`+0x34`: `8<<2`), `kPvPipeInitCtrl` (`+0x94`: `0x111`), then `kPvControl` (`+0x00`: `FIFO_CLR|(46<<15)|CLR_AT_START|TRIGGER_UNDERFLOW|WAIT_HSTART`, then `|EN`).
7. **Unity CSC & FIFO master** (`inputs/pectin/hdmi_kms_bcm2712.cpp:551-562`):
   - `0x2000` RGB identity at `csc+0x004..0x018`, `dvp_port+0x0f0=0`, `+0x0f4=0x354021`, `csc+0x02c=0`, `csc+0x000=(1<<2)|3`, `kHdmiFifoCtl` (`+0x07c`) = `1`.
8. **Start video, unblank, AVI InfoFrame, FIFO recenter** (`inputs/pectin/hdmi_kms_bcm2712.cpp:262-320,564-591`):
   - Set `kPvVControlViden`; set `HD+hd_vid_ctl_off` (`ENABLE|CLRRGB|UNDERFLOW_EN|FRAMECNT_RST|BLANK_INS_EN` + inverted `VSYNC_LOW`/`HSYNC_LOW`), clear `BLANKPIX`; for HDMI set `kSchedModeHdmi`, poll `kSchedHdmiActive` (`<=200 ms`), enable RAM packets, write AVI InfoFrame (`0x82` v2, full-range RGB, aspect, VIC) to `packet` slot 2 (`+0x48`, 7 bytes / 2 words) and poll status; toggle `kFifoRecenter` (`1<<6`) twice with `2 ms` sleep and poll `kFifoRecenterDone` (`1<<14`); if `need_scdc`, re-write SCDC `0x20=0x03` after `15 ms`.

### Firmware takeover & risks
- **Taken over**: HVS6 global COB/arbiter, HVS channel `CTRL0`/`CTRL1`/`LPTRS`, PixelValve0/1, DVP gate/reset, HD video control, HDMI core/CSC/InfoFrames/scrambler, VC6 PHY/PLL/RM, and shared clocks `kClkM2mc`/`kClkPixelBvb`/`kClkDisp`. Contrast with `inputs/ours/dtv_hvs.h:12-16` ("never takes the display over").
- **Risks**: clearing `HD_VID_CTL_ENABLE` hangs the SoC (`inputs/pectin/hdmi_kms_bcm2712.cpp:367-369`); any PHY/PV/FIFO failure leaves HDMI dark with no firmware recovery (unlike `LPTRS` rollback); overwriting COB for all 3 channels (`inputs/pectin/hdmi_kms_bcm2712.cpp:331-333`) or resetting HVS desyncs VideoCore firmware state (**inferred**); modes larger than `gConsoleVideo` (`1920x1080`) need a new contiguous DMA FB (**inferred**); modes `>340 MHz` need DDC I2C SCDC (`inputs/malum/display_edid.hpp:68`), which `DtvPlatform.h` does not expose (**unknown**).

### Two-layer darwin-pi5 architecture
Mirror `inputs/ours/dtv_hvs.h:6-10,41-55`:
- **C11 core (`dtv_hdmi_kms.h/.c`)**: zero kernel headers/alloc/FP, caller-owned state, `struct dtv_hdmi_kms_ops` with banked `rd32(ctx, bank, off)`/`wr32`, `mb`, `delay_us`, `delay_ms`, `clk_get_max`/`clk_set_rate`/`clk_set_state`, optional `scdc_write` (NULL caps `pclk_hz <= 340 MHz`), and `log`. Host-testable over fake register banks to verify VCO/RM math, C0/D0 offsets, and the `HD_VID_CTL_ENABLE` erratum.
- **Thin IOKit shell (`DtvHdmiKms.cpp`)**: maps the 10 MMIO banks via `dtv_platform_map()` (`inputs/ours/DtvPlatform.h:30`), calls clock tags via `dtv_platform_fw_property()` (`inputs/ours/DtvPlatform.h:72`; clock tag IDs **unknown** in `inputs/`), gated by `dtvkms=1` (**off by default**, unlike Pectin's `pi5_kms=1` default at `inputs/pectin/hdmi_kms_bcm2712.cpp:348-349`).

## 3. Underscan (Overscanning TVs)

- **How Malum does it** (`inputs/malum/display_underscan.hpp`): scales the desktop HVS plane into a smaller centred rectangle of the unchanged HDMI timing while the HVS fills the border with background colour (`inputs/malum/display_underscan.hpp:3-5`; `BGENB` bit 8 in `CTRL1`, `inputs/pectin/hdmi_kms_bcm2712.cpp:482`). `layout()` (`inputs/malum/display_underscan.hpp:171-196`) combines two inputs:
  1. **Boot arg** (`from_boot_args`/`parse`, `inputs/malum/display_underscan.hpp:35-103`): `<pct>[.<tenth>]` up to `kMaxPermille=250` (0.75 min scale, matching `SLSDisplayGetUnderscanParameters`, `inputs/malum/display_underscan.hpp:13-14`), `<h>,<v>`, or `<l>,<t>,<r>,<b>` px, aspect-fitted by `visible_area()` with HVS 1/2 min-scale guard (`inputs/malum/display_underscan.hpp:108-132,188-189`).
  2. **macOS Displays Underscan slider**: setting `ScanInformation::Overscanned` (`1`) in `AvTiming::tail[2]` (`inputs/malum/display_modes.hpp:48-51,258`) makes `IOAVFamily` publish `IsOverscanned` so Displays shows the slider. QuartzCore then shrinks layer 0's swap destination rect; Malum reads it (`swap_destination` at record `+0x10c`, `inputs/malum/display_underscan.hpp:216-220`), validates centred `>=0.75` scale within `±2 px` (`is_underscan_destination`, `inputs/malum/display_underscan.hpp:156-169`), composes it inside `outer` via `map()`, and scales its separate HVS cursor plane with `cursor_rect()`/`shift_position()` (`inputs/malum/display_underscan.hpp:198-211`).
- **Shortest way for us**: reuse §1's HVS6 scaled-plane path with a centred destination rectangle, `CTRL1` `BGENB` (`1<<8`), and a pure-C port of `parse`+`visible_area` behind `dtvunderscan=<spec>` (off by default). Because `dtvfbcursor=1` blends the cursor into the framebuffer before HVS scanout (`inputs/ours/DtvMobileFramebuffer.cpp:2227-2277`), the HVS scales desktop and cursor together with **no `cursor_rect()` needed** (**inferred**). Optional follow-up: set `tail[2]=1` behind a flag and read layer 0's destination rect from `IOMFBSwapIORequest` (`+0x51` **inferred** from `inputs/ours/DtvMobileFramebuffer.cpp:128-130`, verify against Malum's `+0x10c`).

## 4. Ranked Plan

| Rank | Step | Size | Board test proving completion |
|---|---|---|---|
| **1** | **Multi-mode `TimingElements` + slot 291** (`dtv_modes.c/.h` from `inputs/malum/display_modes.hpp`, `DtvMobileFramebuffer.cpp` gated by `dtvfbmodes=1`) | **S** | Boot `dtvedid=1 dtvfbmode=1 dtvfbmodes=1 dtvfbcost=5`. Capture PiKVM screenshot of **System Settings > Displays** listing EDID modes (`1920x1080`, `1600x900`, `1280x720`, `1024x768`, `inputs/ours/journal-edid.md:17-18`); switch modes, verify slot 291 accepts IDs, zero watchdog hang, record images/s (`dtvfbcost=5` + moved-window fps vs `45.3–50.5` baseline, `inputs/ours/journal-edid.md:10`). |
| **2** | **HVS6 scaled-plane scanout on fixed `1920x1080` signal** (add non-UNITY plane words + persistent `LPTRS` arm/restore to `dtv_hvs.c/.h` + `DtvHvs.cpp`, wired to slot 291) | **M** | Boot with `dtvfbmodes=1` + HVS scaling arg + `dtvfbcost=5`. Capture Displays list and full-screen PiKVM frames at `1920x1080`, `1600x900`, `1280x720`, `1024x768` proving full-panel scaling and aligned cursor; record images/s at each mode (expect higher fps at `1280x720` from smaller copy, **inferred**). |
| **3** | **Underscan via HVS6 scaled plane** (port `parse`/`visible_area` behind `dtvunderscan=...`, `CTRL1` `BGENB`; optional `tail[2]=1` slider) | **S** | Boot `dtvunderscan=5`: capture PiKVM frame showing 5% black border on all 4 edges with intact aspect ratio and cursor hit-test; if slider enabled, capture Displays with Underscan slider and verify drag preserves images/s (`dtvfbcost=5`). |
| **4** | **Native BCM2712 HDMI KMS** (`dtv_hdmi_kms.c/.h` over ops table + `DtvHdmiKms.cpp` shell, `dtvkms=1` off by default, after clock tags & DMA FB) | **L** | Boot `dtvkms=1 dtvfbcost=5`: re-lock bench dongle at `1920x1080@60` (`148.5 MHz`) with zero hang; switch HDMI signal to `1280x720@60` (`74.25 MHz`) and back, confirming PiKVM reports the actual incoming timing change, Displays shows modes, and logging images/s at each mode. |

## Open Questions / Unknowns (Not in `inputs/`)
1. **HVS6 scaled-plane descriptor format** (blocks Rank 2 & 3): non-UNITY `word0` flags, destination size word, PPF/TPZ kernel/LBM fields on VC6 C0/D0 (`inputs/ours/dtv_hvs.c:14,55` only shows UNITY).
2. **Firmware mailbox clock & FB tag IDs** (blocks Rank 4; Option B): numeric tags for `get_max_clock_rate`/`set_clock_rate`/`set_clock_state` (`kClkM2mc=13`, `kClkPixelBvb=14`, `kClkDisp=16`, `inputs/malum/display_edid.hpp:6-8`) and FB allocate/release/WH/depth/pitch.
3. **Layer 0 swap destination offset on macOS 27.2.1** (optional Rank 3 slider): `inputs/ours/DtvMobileFramebuffer.cpp:130` notes `+0x51 + 16*i` vs Malum's `+0x10c` (`inputs/malum/display_underscan.hpp:218`).
4. **DDC I2C SCDC (`0x54`) & contiguous DMA FB >1080p** (blocks 4K60 in Rank 4): absent from `inputs/ours/DtvPlatform.h:1-93`; bench PiKVM caps at `1920x1080@60` (`inputs/ours/journal-edid.md:17`).
5. **`dtv_v3d_present` sub-rectangle / alternate-base support** (`inputs/ours/DtvMobileFramebuffer.cpp:184-185,1999-2004`): whether TFU copy works when `modeW x modeH < gConsoleVideo` or on a non-console DMA FB.

## 5. What the Board Said (2026-12-21, `m27-hw-107` to `m27-hw-112`)

Ranks 1 and 2 are built (`dtvfbmodes=1`; `kexts/README.md` describes them).

- Six sizes are shown full screen on the unchanged 1920x1080 signal, and photographed through the PiKVM: 1920x1080, 1600x900 and 1280x720 whole, 1440x900 and 1280x800 (shown 1728x1080) and 1024x768 (1440x1080) with black bars. Each list was taken by the HVS within two or three frames.
- Section 1 expected slot 291 to be called for every size. It is not: for most sizes WindowServer composes a smaller surface and gives it a larger rectangle on the panel, and asks nothing. For 1440x900 and 1280x800 it calls the slot, then sends a 1920x1080 surface of which only the top-left corner is drawn, the corner layer 0's rectangle names. So the scaling follows each frame's surface and rectangle, not the mode asked for.
- The cursor's coordinates come in the rectangle's space and are converted to the picture's.
- The photograph 2.5 s after the switch to 1600x900 was black: macOS was still fading. After 6 s it is right.
- Not done: the list seen and used by hand in System Settings (the sizes were changed by a program, through CoreGraphics), HiDPI modes (a surface larger than the console's frame), 800x600 (macOS offers it only as HiDPI), images a second in a scaled mode, ranks 3 and 4.
