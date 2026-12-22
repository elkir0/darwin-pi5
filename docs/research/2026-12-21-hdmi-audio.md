# BCM2712 HDMI Audio on darwin-pi5 (macOS 27.2.1)

<!-- SPDX-License-Identifier: MIT -->

Study note grounded strictly in `inputs/` (Pectin, Project Malum, and darwin-pi5's own kext/HAL sources). Deductions beyond the literal code are marked **(inferred)**; values absent from `inputs/` are marked **(unknown)**. The companion CSV register table is in `docs/research/2026-12-21-hdmi-audio-registers.csv`.

---

## 1. The Hardware Path (as Pectin Drives It)

### 1.1 Register Windows and Blocks

Pectin maps seven BCM2712 MMIO regions for the selected HDMI port (`inputs/pectin/drivers/audio/hdmi_audio_bcm2712.cpp:15-21,267-271`):

| Block | HDMI0 base | HDMI1 base | Map size | Source |
| --- | --- | --- | --- | --- |
| `HDMI` (core) | `0x107c701400` | `0x107c706400` | `0x200` | `hdmi_audio_bcm2712.cpp:16-17,268`; `pi5-hardware-hdmi-lines.txt:4-5` |
| `HDMI_PHY` | `0x107c701d00` | `0x107c706d00` | `0x58` | `hdmi_audio_bcm2712.cpp:16-17,271` |
| `HDMI_RM` (rate mgr) | `0x107c702000` | `0x107c707000` | `0x20` | `hdmi_audio_bcm2712.cpp:16-17,271` |
| `HDMI_PACKET_RAM` | `0x107c703800` | `0x107c708800` | `0xb4` | `hdmi_audio_bcm2712.cpp:16-17,36-39,269` |
| `HD_AUDIO_MAI` | `0x107c720010` (`+0x10`) | `0x107c720030` (`+0x30`) | `0x14` | `hdmi_audio_bcm2712.cpp:16-17,19,268` |
| `DVP_CLOCK` (shared) | `0x107c700000` | `0x107c700000` | `0x0c` | `hdmi_audio_bcm2712.cpp:20,270` |
| `DMA10` (DMA40 ch 10) | `0x1000010a00` | `0x1000010a00` | `0x100` | `hdmi_audio_bcm2712.cpp:21,270` |

*Note:* The HVS revision byte (`g_hvs.rd32(0) & 0xff`, `0x53` or `0x54`) is passed in from display init (`display_bcm2712.audio-lines.txt:5`; `hdmi_audio_bcm2712.cpp:210`) — HVS's own MMIO base is **(unknown)** from `inputs/`. Firmware clock IDs `kClkM2mc = 13` (HDMI HSM) and `kClkPixelBvb = 14` (HDMI Pixel BVB) exist in `vc_mailbox.hpp:13-14`, but Pectin's audio driver never calls the mailbox.

### 1.2 Power, Clocks, and Link Preconditions

Pectin assumes the firmware already initialized HDMI video, TMDS PHY/RM clocks, and packet RAM (`hdmi_audio_bcm2712.cpp:251,272,301-320`):
1. **Link check:** `HDMI+0x1c8` (`kHotplug`) bit 0 == 1, `HDMI+0xe8` (`kScheduler`) bit 1 == 1, and `HDMI+0xc4` (`kPacketConfig`) bit 16 (`kPacketEnable`) == 1 (`hdmi_audio_bcm2712.cpp:251,303,333`).
2. **DVP audio clock ungate:** `DVP_CLOCK+0x08` (`kDvpGateReg`) is **active-low**; clear bit 3 (`1<<3`) for HDMI0 or bit 4 (`1<<4`) for HDMI1 (`hdmi_audio_bcm2712.cpp:16-17,22,92-97`). Pectin records `g_ungated` to re-gate on stop (`hdmi_audio_bcm2712.cpp:99-104`).
3. **MAI idle guard:** After ungating DVP, read `MAI+0x00` (`kMaiCtl`); abort if bit 3 (`kMaiEnable`) is already set (`hdmi_audio_bcm2712.cpp:354-358`).

### 1.3 MAI Configuration, Channel Map, and Audio Packet Setup

In `configure_mai()` (`hdmi_audio_bcm2712.cpp:184-196`), written strictly in this order:
1. **`MAI+0x10` (`kMaiSmp`):** `rate.mai_divider` derived from a 108 MHz MAI clock (`hdmi_audio_format.hpp:24-34`): `2250<<8` (48 kHz), `(120000<<8)|48` (44.1 kHz), `3375<<8` (32 kHz), `1125<<8` (96 kHz), `(60000<<8)|48` (88.2 kHz), `(1125<<8)|1` (192 kHz), `(30000<<8)|48` (176.4 kHz). **(Inferred)** divider law: $f_s = 108\text{ MHz} \cdot ((val \mathbin{\&} \text{0xff}) + 1) / (val \gg 8)$.
2. **`MAI+0x00` (`kMaiCtl`) reset/flush:** write `kMaiReset(1<<0) | kMaiFlush(1<<9) | kMaiErrors((1<<15)|(1<<2)|(1<<1))` = `0x8207` (`hdmi_audio_bcm2712.cpp:31-34,186`).
3. **`MAI+0x00` (`kMaiCtl`) enable:** write `(2<<4) | (1<<12) | (1<<13) | kMaiEnable(1<<3)` = `0x3028` (`hdmi_audio_bcm2712.cpp:187`). Bits `[7:4]=2` set stereo channel count; bit 3 enables MAI; exact hardware names for bits 12 and 13 are **(unknown)** in `inputs/` **(inferred: whole-sample / channel-align flags)**.
4. **`MAI+0x08` (`kMaiFmt`):** `(2<<16) | (rate.mai_code<<8)` (`hdmi_audio_bcm2712.cpp:188`). `2<<16` **(inferred: LPCM format)**; `mai_code` is `7` (32 kHz), `8` (44.1 kHz), `9` (48 kHz), `11` (88.2 kHz), `12` (96 kHz), `14` (176.4 kHz), `15` (192 kHz) (`hdmi_audio_format.hpp:27-33`).
5. **`MAI+0x04` (`kMaiThr`):** HVS-version dependent (`hdmi_audio_bcm2712.cpp:179-182,189`):
   - `hvs_version == 0x54`: `(0x10<<23)|(0x10<<15)|(0x1c<<7)|0x1c` = `0x08080e1c`
   - `hvs_version == 0x53`: `(0x10<<24)|(0x10<<16)|(0x1c<<8)|0x1c` = `0x10101c1c`
   **(Inferred)** four FIFO thresholds (panic high/low, DREQ high/low).
6. **`HDMI+0xa8` (`kMaiConfig`):** `(1<<27) | (1<<26) | 3` = `0x0c000003` — comment: *"Reverse bit and format, stereo mask"* (`hdmi_audio_bcm2712.cpp:190`).
7. **`HDMI+0xa4` (`kChannelMap`):** `0x10` — *"Left and right in lanes 0 and 1"* (`hdmi_audio_bcm2712.cpp:191`).
8. **`HDMI+0xc0` (`kAudioPacket`):** `(1<<29) | (1<<24) | (8<<10) | 3` = `0x21002003` (`hdmi_audio_bcm2712.cpp:192`). Individual bit names beyond stereo mask `3` are **(unknown)** in `inputs/`.
9. **`HDMI+0xd0` (`kCrp`), `+0xd4` (`kCts0`), `+0xd8` (`kCts1`):** write `(1<<24) | rate.n` to `kCrp`, and `cts` to both `kCts0` and `kCts1` (`hdmi_audio_bcm2712.cpp:193-195`). Bit 24 **(inferred: external CTS / ACR enable)**; on stop, `kCrp` is written `1<<25` (*"Disable audio clock regeneration packets"*, `hdmi_audio_bcm2712.cpp:408`).

### 1.4 IEC 60958 Channel Status and Subframe Packing

Channel status is not in MMIO; it is embedded per-bit inside the 32-bit DMA words over each 192-frame block (`hdmi_audio_format.hpp:9,101-116`):
- **Channel status bytes 0..4:** `{0x04, 0x00, 0x00, iec_rate, 0x02}` (bytes 5..23 are 0): consumer LPCM (`0x04`, copyright-free), `iec_rate` = `3` (32 kHz), `0` (44.1 kHz), `2` (48 kHz), `8` (88.2 kHz), `10` (96 kHz), `12` (176.4 kHz), `14` (192 kHz), word length 16-bit (`0x02`) (`hdmi_audio_format.hpp:27-33,103`).
- **32-bit subframe word:** bits `[3:0]` = preamble (`8` = B on ch0 frame 0, `2` = M on ch0 other frames, `4` = W on ch1); bits `[27:12]` = 16-bit signed sample (`<< 12`); bits `[11:4], 28, 29` = 0; bit `30` = channel status bit; bit `31` = even parity over bits `[30:4]` (`hdmi_audio_format.hpp:104-115`).

### 1.5 Audio InfoFrame (Packet RAM Slot 4)

Slot 4 (`kAudioSlot=4`, `kAudioSlotMask=1<<4`, stride `0x24` = 9 `uint32_t` words) sits at `HDMI_PACKET_RAM + 0x90..0xb0` (`hdmi_audio_bcm2712.cpp:36-39`). Before overwriting, Pectin clears bit 4 of `kPacketConfig`, polls `kPacketStatus` bit 4 == 0 (up to 100 ms), and saves all 9 firmware words to restore on `stop()` (`hdmi_audio_bcm2712.cpp:111-161`). `stereo_info_frame()` (`hdmi_audio_format.hpp:122-125`) writes:
- Word 0 (`+0x90`): `0x000a0184` — bytes `84 01 0a 00` (Packet Type `0x84` Audio InfoFrame, Version `0x01`, Length `10`).
- Word 1 (`+0x94`): `0x00000170` — bytes `70 01 00 00` (Checksum `0x70`, PB1 `0x01` = 2 channels / refer-to-stream coding, PB2/PB3 `0x00`).
- Words 2..8 (`+0x98..0xb0`): `0x00000000` (PB4 = 0 FL/FR speaker layout, PB5 = 0).

Then bit 4 of `kPacketConfig` is set and `kPacketStatus` bit 4 == 1 is polled up to 100 ms (`hdmi_audio_bcm2712.cpp:163-177`).

### 1.6 N, CTS, and TMDS Clock Derivation

Pectin derives $f_{\text{TMDS}}$ from the live PHY PLL and Rate Manager (`hdmi_audio_format.hpp:43-53`):
- Preconditions: `(kPhyRef & 0x23ff) == 0x2036`, `(kPhyPost & 31) == 9`, `(kPhyVco & 0x400) != 0`, `div = (kPhyVco & 0x3ff) != 0`, `(kRmOffset & 0x80000000) != 0`.
- With `kRefHz = 54,000,000` and `kRmOffset[30:0]` in 9.22 fixed point representing $\text{VCO} / (2 \cdot 54\text{ MHz})$ (checked inside ~8–12 GHz):
  $$f_{\text{TMDS}} = \text{round}\!\left(\frac{(\text{kRmOffset} \mathbin{\&} \text{0x7fffffff}) \cdot 2 \cdot 54\,000\,000}{\text{div} \cdot 10 \cdot 2^{22}}\right) \in [25\text{ MHz},\, 600\text{ MHz}]$$
- **CTS formula** (`hdmi_audio_format.hpp:55-58`):
  $$\text{CTS} = \left\lfloor \frac{f_{\text{TMDS}} \cdot N + 64 \cdot f_s}{128 \cdot f_s} \right\rfloor$$

| Sample rate $f_s$ | $N$ (`hdmi_audio_format.hpp:27-29`) | CTS @ 74.25 MHz (720p60) | CTS @ 148.5 MHz (1080p60) | CTS @ 297 MHz (4K30) | CTS @ 594 MHz (4K60) |
| --- | --- | --- | --- | --- | --- |
| 32 kHz | `4096` | `74250` | `148500` | `297000` | `594000` |
| 44.1 kHz | `6272` | `82500` | `165000` | `330000` | `660000` |
| 48 kHz | `6144` | `74250` | `148500` | `297000` | `594000` |

*(Pixel clocks from `inputs/malum/display_edid.cpp:146-172`; CTS values computed from Pectin's exact formula.)*

### 1.7 DMA40 Channel 10 Self-Looping Ring

- **Allocation:** One physically contiguous, uncached (`ml_io_map` alias after cache clean+invalidate, `platform/dma.hpp:26-57`) buffer of `kDmaBytes + 32` bytes, pinned for the boot (`hdmi_audio_bcm2712.cpp:50,273`).
  - `kRingFrames = 64 * 192 = 12,288` frames (256 ms @ 48 kHz); `kDmaBytes = 12288 * 2 * 4 = 98,304` bytes (`0x18000`) (`hdmi_audio_format.hpp:8-11`).
  - One 32-byte `DmaControlBlock` is placed immediately after the ring at `ring_phys + kDmaBytes` (32-byte aligned) (`hdmi_audio_bcm2712.cpp:283`).
- **Bus addresses:** BCM2712 DMA40 uses 40-bit physical addresses directly (no RP1 PCIe offset): `samples` and `block` must be `< 0x10_00000000` (64 GiB), 16B/32B aligned, and `samples` must not cross a 4 GiB boundary (`hdmi_audio_format.hpp:132-142`). Destination `fifo = kHdAudio + port.mai_offset + kMaiData` (`0x107c72001c` HDMI0 / `0x107c72003c` HDMI1) (`hdmi_audio_bcm2712.cpp:275`).
- **DREQ & CS flags:** Read from the firmware device tree via `bootdev::hdmi_audio_route(port, dma_request)`: `dreq = dma_request & 31` (validated `1..31`), `g_dma_config = kDmaProtection(3<<8) | (dma_request & ((0xff<<16)|(3<<28)))` (`hdmi_audio_bcm2712.cpp:47-48,262,276,281`; `hdmi_audio_format.hpp:137`). Exact numeric DREQ IDs for HDMI0/HDMI1 are **(unknown)** from `inputs/` because `boot_device.*` is not included.
- **`DmaControlBlock` (32 bytes, `hdmi_audio_format.hpp:127-149`):**
  - `+0x00 transfer_info`: `kWaitResponse(1<<2) | (dreq<<9) | kDestDreq(1<<15)` (`0x8004 | (dreq<<9)`)
  - `+0x04 source`: `uint32_t(samples)`; `+0x08 source_info`: `(samples>>32) | kSourceIncrement(1<<12) | kSource128Bit(2<<13)` (`hi8 | 0x5000`)
  - `+0x0c dest`: `uint32_t(fifo)`; `+0x10 dest_info`: `uint32_t(fifo>>32)` (`0x10`, fixed address, 32-bit write)
  - `+0x14 length`: `98304` (`0x18000`)
  - `+0x18 next`: `uint32_t(block >> 5)` — **points to itself**, so DMA40 loops infinitely without CPU interrupts; `+0x1c reserved`: `0`.

### 1.8 Start and Stop Sequence

- **Start (`start()`, `hdmi_audio_bcm2712.cpp:290-393`):** Verify `!owned && !dma_stuck && link_ok && idle_dma && PACKET_CFG[16] && rate && tmds` -> latch `g_running_rm`/`g_running_vco` -> ungate DVP -> verify `!MAI_CTL[3]` -> `take_audio_slot()` -> fill ring with silent IEC 60958 subframes + `dsb sy` -> `configure_mai()` -> `enable_audio_info_frame()` -> write `kDmaCb = (phys + kDmaBytes)>>5`, `kDmaCs = g_dma_config | 1` -> poll `kDmaCs` for `ACTIVE && !ERROR` (100×10 µs). Any failure calls `stop()`.
- **Stop (`stop()`, `hdmi_audio_bcm2712.cpp:395-415`):** Clear `ACTIVE` (`wr32(kDmaCs, g_dma_config)`) -> wait `OUTSTANDING(1<<25)==0` -> `wr32(kDmaCs, 3<<8)` -> set `kDmaReset(1<<23)` in `kDmaDebug` -> wait `kDmaCb==0` (if timeout, latch `g_dma_stuck=true` permanently so the ring is never freed) -> if link still intact: disable slot 4, reset/flush MAI (`0x8207`), disable ACR (`kCrp = 1<<25`), restore saved firmware InfoFrame -> restore DVP gate.

### 1.9 Register Summary Table

| Block | Offset | Name | Value / Field | Source (`inputs/pectin/drivers/audio/`) |
| --- | --- | --- | --- | --- |
| `DVP_CLOCK` | `0x08` | `kDvpGateReg` | Active-low gate: bit 3 (HDMI0) / bit 4 (HDMI1) | `hdmi_audio_bcm2712.cpp:22,96` |
| `HD_AUDIO_MAI` | `0x00` | `kMaiCtl` | Reset `0x8207`; Enable `0x3028`; check bit 3 | `hdmi_audio_bcm2712.cpp:23,186-187` |
| `HD_AUDIO_MAI` | `0x04` | `kMaiThr` | HVS `0x54`: `0x08080e1c`; `0x53`: `0x10101c1c` | `hdmi_audio_bcm2712.cpp:23,180-181,189` |
| `HD_AUDIO_MAI` | `0x08` | `kMaiFmt` | `(2<<16) \| (mai_code<<8)` | `hdmi_audio_bcm2712.cpp:23,188` |
| `HD_AUDIO_MAI` | `0x0c` | `kMaiData` | DMA40 FIFO target (`0x107c72001c`/`3c`) | `hdmi_audio_bcm2712.cpp:23,275` |
| `HD_AUDIO_MAI` | `0x10` | `kMaiSmp` | 108 MHz divider (`rate.mai_divider`) | `hdmi_audio_bcm2712.cpp:23,185` |
| `HDMI` | `0xa4` | `kChannelMap` | `0x10` (L->lane 0, R->lane 1) | `hdmi_audio_bcm2712.cpp:24,191` |
| `HDMI` | `0xa8` | `kMaiConfig` | `0x0c000003` (rev bit/fmt, stereo mask) | `hdmi_audio_bcm2712.cpp:24,190` |
| `HDMI` | `0xc0` | `kAudioPacket` | `0x21002003` | `hdmi_audio_bcm2712.cpp:24,192` |
| `HDMI` | `0xc4` | `kPacketConfig` | Bit 16 enable check; toggle bit 4 (slot 4) | `hdmi_audio_bcm2712.cpp:25,108,272` |
| `HDMI` | `0xcc` | `kPacketStatus` | Poll bit 4 (0=idle, 1=active) | `hdmi_audio_bcm2712.cpp:25,113,171` |
| `HDMI` | `0xd0` | `kCrp` | Start `(1<<24)\|N`; Stop `1<<25` | `hdmi_audio_bcm2712.cpp:25,193,408` |
| `HDMI` | `0xd4`,`0xd8` | `kCts0`,`kCts1` | `audio_cts(tmds, rate)` | `hdmi_audio_bcm2712.cpp:26,194-195` |
| `HDMI` | `0xe8` | `kScheduler` | Read bit 1 == 1 (link active) | `hdmi_audio_bcm2712.cpp:26,251` |
| `HDMI` | `0x1c8` | `kHotplug` | Read bit 0 == 1 (HPD asserted) | `hdmi_audio_bcm2712.cpp:27,251` |
| `HDMI_PACKET_RAM` | `0x90..0xb0` | Slot 4 (9×u32) | `0x000a0184`, `0x00000170`, 7×`0` | `hdmi_audio_bcm2712.cpp:39,118` |
| `HDMI_PHY` | `0x1c,28,2c,44,54` | `Ref,Post,Vco,PllCfg,WordSel` | Read TMDS PLL state (`Vco` watched) | `hdmi_audio_bcm2712.cpp:28-29,315-319` |
| `HDMI_RM` | `0x00,18,1c` | `Control,Offset,Format` | Read RM state (`Offset` watched) | `hdmi_audio_bcm2712.cpp:30,312-314` |
| `DMA10` | `0x00,04,0c` | `Cs,Cb,Debug` | Arm/halt/reset DMA channel 10 | `hdmi_audio_bcm2712.cpp:42,383-384,398-401` |
| `DMA10` | `0x10,14,18,24,28` | `Ti,Src,SrcInfo,Len,Next` | Live position (`Src`/`SrcInfo`) & fault dump | `hdmi_audio_bcm2712.cpp:43-44,419,431-435` |

---

## 2. What Is Missing or Fragile in Pectin

### 2.1 Why "the Device Is Sometimes Missing After a Start"

`register_device()` (`hdmi_audio_iokit.cpp:444-487`) uses a one-shot `static bool attempted` guard (`line 446`): if `prepare()` or `make_classes()` fails once at boot, the device is **never retried or registered**. Several boot races directly cause `prepare()` to fail:
1. **Boot-order / EDID capture race:** `prepare()` requires `kSinkReady` (`hdmi_audio_bcm2712.cpp:260`), which is only set if `capture_boot_sink()` ran first and succeeded (`display_bcm2712.audio-lines.txt:5`). If DDC EDID probing was slow or missed at boot, `g_sink_state` stays 0 forever — even `reconnect_sink()` exits immediately when `kSinkReady` was never set (`hdmi_audio_bcm2712.cpp:234`).
2. **Modeset / HPD race during bring-up:** `display_bcm2712` calls `invalidate_link()` on any non-boot modeset (`display_bcm2712.audio-lines.txt:2`) and on transient HPD/display-state drops (`lines 6,7,9`), and `runtime.md:107` notes HDMI can briefly lose sync when switching to native mode. If `register_device()` runs while `kSinkInvalidated` is set or while `HPD`/`SCHED`/`PACKET_CFG[16]` are transiently low, `prepare()` returns `false` permanently (`hdmi_audio_bcm2712.cpp:272`).
3. **Hardcoded firmware & DMA assumptions:** `prepare()` fails permanently if `PACKET_CFG[16]` (packet RAM) was left disabled by firmware, if DMA10 is not idle, or if `bootdev::hdmi_audio_route()` fails (`hdmi_audio_bcm2712.cpp:262-272`). Also `make_classes()` asserts exact Apple class sizes (`0xe0`/`0x118`/`0x150`) via patched 26B131 KPI hooks (`hdmi_audio_iokit.cpp:94-96,401-402`).

### 2.2 Missing Capabilities and Unhandled Cases

- **No HDMI-vs-DVI sink check:** `edid_lpcm_rates()` (`hdmi_audio_format.hpp:60-85`) checks CTA-861 basic audio (`cta[3] & 0x40`) and LPCM Short Audio Descriptors, but **never checks for an HDMI VSDB** (IEEE OUI `0x000c03` for HDMI 1.4b or `0xc45dd8` for HDMI Forum 2.0/2.1), unlike Malum's `parse_edid_full()` (`inputs/malum/display_edid.cpp:228-262`). Driving audio packets to a DVI sink risks video corruption or silent failure.
- **No volume or mute controls:** `hdmi_audio_iokit.cpp` creates zero `IOAudioControl` / `IOAudioLevelControl` / `IOAudioToggleControl` objects — audio plays at fixed full-scale 0 dBFS.
- **Hot-plug is brittle:** `reconnect_sink()` (`hdmi_audio_bcm2712.cpp:232-246`) only restores audio if the reconnected monitor is on the **same port with a byte-for-byte identical EDID** (capped at 256 bytes, `line 58`, truncating >2-block EDIDs). Switching monitors, switching HDMI0↔HDMI1, or headless boot + later plug-in leaves audio dead until reboot.
- **Stereo 16-bit LPCM only:** No 24-bit depth (EDID parser only checks `cta[j+2] & 1`, `hdmi_audio_format.hpp:78`), no multi-channel (>2 ch), no compressed passthrough.
- **Fixed integer `N` & single-port capture:** `kPcmRates` has one `N` per sample rate (`hdmi_audio_format.hpp:26-34`), omitting HDMI's fractional 1000/1001 `N` values (e.g., 59.94 Hz modes); `tmds_clock()` rejects any PHY config whose `ref`/`post` differ from `0x2036`/`9` (`hdmi_audio_format.hpp:46-47`). Note also that darwin-pi5's lab capture is on **HDMI1 (`DISP1`)** (`inputs/ours/facts-hdmi-audio-lines.txt:3,5`), so port detection must never assume HDMI0.
- **Permanent failure on DMA stop timeout & no shutdown hook:** A single stop timeout sets `g_dma_stuck = true` permanently for the boot (`hdmi_audio_bcm2712.cpp:403`), and there is no `systemWillShutdown()` to cleanly halt DMA10 before power-off.

---

## 3. The macOS Side: Two Shapes and Recommendation

### Shape (a): `IOAudioFamily` Driver Inside `DtvGraphics`

- **How it works:** Subclass Apple's `IOAudioDevice` and `IOAudioEngine` (using `tools/kexthdr generate` against `kc-vma2-27.2.1.bin`, as `DtvGraphics` does for `IOEthernetController`/`IOBlockStorageDevice`, `inputs/ours/README.md:36-41,146-156`), adding `--root com.apple.iokit.IOAudioFamily` to `tools/prelink`.
- **Callbacks (from `hdmi_audio_iokit.cpp`):**
  - `performAudioEngineStart` (`lines 291-323`): silences ring, calls core `start(rate)`, calls `takeTimeStamp(false, nullptr)`, starts a 4 ms `IOTimerEventSource` watchdog to detect ring wraps (`frame < last_polled_frame` -> back-dated `takeTimeStamp(true, &ts)`), clock/link changes, and DMA stalls (64 ms threshold).
  - `getCurrentSampleFrame` (`lines 262-266`): reads live DMA10 `SRC`/`SRC_INFO` to return frame `0..12287`.
  - `clipOutputSamples` (`lines 194-211`): converts CoreAudio's float32 mix buffer into 16-bit PCM -> 32-bit IEC 60958 subframes in the uncached DMA ring + `dsb sy`. **Crucial nuance:** XNU invokes `clipOutputSamples` with SIMD/FP unavailable (`hdmi_audio_format.hpp:87`), requiring integer IEEE-754 bit math (`pcm16()`), and because BCM2712 DMA consumes 32-bit IEC 60958 words rather than raw 16-bit PCM, Pectin allocates a second 48 KiB `g_pcm` buffer for `IOAudioStream::setSampleBuffer` and writes both buffers (also overriding `eraseOutputSamples` to write silent IEC subframes rather than zero bytes, `hdmi_audio_iokit.cpp:213-221`). Sharing one buffer directly is only possible if `eraseOutputSamples` never calls the base class to zero raw bytes and stream format sizing is reconciled **(inferred)**.
- **Kernel needs & risks:** Requires `IOAudioFamily 800.1` to link, load, and run cleanly with our XNU (never tested — could require missing KPI symbols or push the 71.7 MiB image closer to the 128 MiB lab cap, `inputs/ours/README.md:174-175`), plus maintaining generated headers for `IOAudioDevice`, `IOAudioEngine`, `IOAudioStream`, and volume/mute `IOAudioControl`s.

### Shape (b): Extend `DtvNullAudio` HAL Plug-In + Kext `IOUserClient`

- **How it works:** Keep our working `DtvNullAudio` (`inputs/ours/null-audio/DtvNullAudio.c`, proven with `afplay` on the board) as the CoreAudio `AudioServerPlugIn`, and add a plain `IOService` (`DtvHDMIAudio`) + `DtvHDMIAudioUserClient` to `DtvGraphics` (same pattern as `DtvWiFiUserClient` and `DtvSMCUserClient`, `inputs/ours/README.md:122,134`).
  - The kext owns the contiguous uncached DMA ring+CB and a 4 KiB shared status page (`dma_frame`, `wrap_count`, `wrap_host_time`, `seed`, `rate_hz`, `link_ok`), mapping them into the plug-in via `IOConnectMapMemory64` (`clientMemoryForType`) and exposing external methods (`get_caps`, `set_rate`, `start`, `stop`).
  - In `DoIOOperation(kAudioServerPlugInIOOperationWriteMix)` (`DtvNullAudio.c:795-805`), user space (where normal float/NEON math is legal) applies existing `g.volume` and `g.muted` controls, encodes 32-bit IEC 60958 subframes into the mapped DMA ring, and executes a store barrier.
  - `GetZeroTimeStamp` (`DtvNullAudio.c:115-126,756-766`) reads the hardware wrap `(wrap_count * kRingFrames, wrap_host_time, seed)` from the shared page, locking CoreAudio to the real HDMI clock instead of `mach_absolute_time()` drift.

### Comparison and Recommendation

| Criterion | (a) `IOAudioFamily` in kext | (b) `DtvNullAudio` + `IOUserClient` |
| --- | --- | --- |
| New parts needed | `IOAudioFamily` closure + 3–5 generated headers + `Device`/`Engine`/`Controls` + integer-FP clipper | Plain `IOService`+`IOUserClient` + ~150 lines in existing `DtvNullAudio.c` |
| Host testability (no board) | Core only; IOKit/HAL layer needs QEMU or Pi 5 | **Both halves on Mac**: C11 core over fake + HAL plug-in via `dlopen` (`test_null_audio.py`) over fake ring |
| Needed from our kernel | Untested `IOAudioFamily 800.1` prelink + KPI symbols | **Nothing new** (plain `IOService`/`IOUserClient`, `IOBufferMemoryDescriptor`, `DtvPlatform.h`, trust-cache CDHash) |
| Primary risk | `IOAudioFamily` may fail to link/run on our XNU | `coreaudiod` helper sandbox might block `IOServiceOpen` unless permitted under `dtv_permissive=1`/sandbox patches |

**Recommendation: Choose Shape (b) (`DtvNullAudio` + `DtvHDMIAudioUserClient`).** It avoids the single largest unknown (`IOAudioFamily` linking on our XNU), reuses a working, clean-room HAL plug-in that already handles volume/mute/rates and builds/tests on the host Mac, keeps floating-point volume scaling out of the kernel, and naturally degrades to silent null output when `dtvhdmiaudio=1` is off or no HDMI sink is attached. Because the hardware logic is isolated in the C11 core `dtv_hdmiaudio.c`, switching to Shape (a) later if `coreaudiod`'s sandbox blocks user-client opening requires zero changes to the hardware core.

---

## 4. Driver Design (`dtv_hdmiaudio.c` + Shell)

Follows `dtv_fan.h`/`dtv_fan.c`/`DtvFan.cpp`/`test_dtv_fan.py` (`inputs/ours/`):

### 4.1 Core: `dtv_hdmiaudio.h` / `dtv_hdmiaudio.c`

Pure C11, zero kernel headers, zero floating point or `long long` (`test_dtv_fan.py:113-119`), caller-owned `struct dtv_hdmiaudio_state`, hardware accessed exclusively via `struct dtv_hdmiaudio_ops`:

```c
enum dtv_hdmiaudio_blk {
    DTV_HDMI_BLK_HDMI, DTV_HDMI_BLK_MAI, DTV_HDMI_BLK_PACKET,
    DTV_HDMI_BLK_DVP,  DTV_HDMI_BLK_DMA, DTV_HDMI_BLK_PHY, DTV_HDMI_BLK_RM
};
struct dtv_hdmiaudio_ops {
    uint32_t (*rd32)(void *ctx, uint32_t blk, uint32_t off);
    void     (*wr32)(void *ctx, uint32_t blk, uint32_t off, uint32_t val);
    void     (*delay_us)(void *ctx, uint32_t us);
    uint64_t (*ring_bus_addr)(void *ctx); /* 40-bit physical address of ring + 32B CB */
    int      (*fw_property)(void *ctx, uint32_t tag, void *value, uint32_t bytes);
    void     (*barrier)(void *ctx);       /* dsb sy */
    void     (*log)(void *ctx, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
};
```

**Core functions:**
- `dtv_hdmiaudio_init(state, ops, ctx, cfg, ring_va)`: validates port (`0|1`), HVS rev (`0x53|0x54`), DREQ (`1..31`), EDID checksum + **HDMI VSDB (`0x000c03` or `0xc45dd8`)** + LPCM rates (rejects DVI sinks), verifies `link_ok`, `PACKET_CFG[16]`, `idle_dma`, validates `ring_bus_addr` (alignment, `< 64 GiB`, no 4 GiB crossing), builds the self-looping 32-byte DMA40 CB at `ring_va + 98304`, fills silent IEC 60958 subframes, calls `barrier()`. Default rate: 48 kHz (else 44.1 / 32 kHz).
- `dtv_hdmiaudio_set_rate(state, rate_hz)`: rejects if running (`-EBUSY`) or unsupported by EDID (`-EINVAL`); updates `N`, `mai_divider`, `mai_code`, `iec_code`.
- `dtv_hdmiaudio_start(state)`: executes Section 1.8 start sequence (re-reading PHY/RM live so mode changes since init are picked up); rolls back via `stop()` on any failure.
- `dtv_hdmiaudio_stop(state)`: executes Section 1.8 stop sequence cleanly and idempotently; latches `dma_stuck` only on reset timeout.
- `dtv_hdmiaudio_position(state, &pos)`: reads `DMA10` `CS`/`CB`/`SRC`/`SRC_INFO`/`LEN` (and `MAI_CTL`/`PACKET_STATUS` if link is up), returning frame index `0..12287`, active/error state, and raw diagnostic words.
- Pure helpers shared with user space/tests: `dtv_hdmiaudio_parse_edid()`, `dtv_hdmiaudio_tmds_clock()`, `dtv_hdmiaudio_cts()`, `dtv_hdmiaudio_encode_subframe()`, `dtv_hdmiaudio_build_cb()`.

### 4.2 Host Test Suite (`tests/dtv_hdmiaudio_host.c` + `test_dtv_hdmiaudio.py`)

Compiled with `-std=c11 -Wall -Wextra -Werror` and `-fsanitize=address,undefined` against a strict fake of all 7 blocks + DMA40 + firmware mailbox:
1. **Register write order & values:** verifies exact sequence in `init`/`start`/`stop`, active-low DVP gate save/restore, firmware InfoFrame save/restore, `MAI_THR` for both HVS `0x53` and `0x54`, and rollback when `PACKET_STATUS` or `DMA_CS` times out.
2. **Clock & N/CTS math:** tests `tmds_clock()` acceptance/rejection and exact `N`/`CTS` outputs for 32 / 44.1 / 48 kHz (plus 88.2–192 kHz) at 74.25, 148.5, 297, and 594 MHz.
3. **DMA control block:** checks every field of the 32-byte CB (`TI`, 40-bit `SRC`/`SRC_INFO`, 40-bit `DEST`/`DEST_INFO`, `LEN=98304`, self-looping `NEXT=cb_phys>>5`) and rejects bad alignment, DREQ 0/32, `>= 64 GiB`, or 4 GiB boundary crossings.
4. **Position counter:** tests `SRC | (SRCI[7:0]<<32)` across start, mid-ring, exact end-of-ring (`phys + kDmaBytes` clamped to `12287`), wrap-around, and `ERROR`/`!ACTIVE` reporting.
5. **EDID & IEC 60958:** verifies HDMI VSDB acceptance, DVI-only rejection, B/M/W preambles over 192 frames, channel status bits per rate, and even parity over bits `[30:4]`.
6. **Hygiene checks:** standalone `-std=c11 -pedantic` compile, no `float`/`double`/`long long`, no `volatile`/`asm`/`IOLog` inside `dtv_hdmiaudio.c`.

### 4.3 IOKit Shell (`DtvHDMIAudio.cpp` + `DtvHDMIAudioUserClient`)

- **Boot argument:** **Off by default.** `start()` checks `PE_parse_boot_argn("dtvhdmiaudio", &arg, sizeof(arg))`; without `dtvhdmiaudio=1` it logs nothing and returns `false` (matching `DtvFan.cpp:299-302`). Optional `dtvhdmiaudio_port=0|1` overrides auto-detection (auto-detect probes HDMI0 and HDMI1 for `HPD[0] && SCHED[1] && PACKET_CFG[16]`, handling our lab board's HDMI1 sink).
- **Non-blocking bring-up & safety:** Runs hardware probe on a `thread_call_t` (never stalls root-disk matching); maps registers via `dtv_platform_map()`; reads EDID via `dtv_platform_fw_property(0x30020, ...)` (`vc_mailbox.cpp:909-913`) or BSC DDC (`vc_mailbox.cpp:919`); allocates the ring+CB via contiguous uncached/write-combined `IOBufferMemoryDescriptor` (kept pinned if `dma_stuck`); implements `systemWillShutdown()` to call `dtv_hdmiaudio_stop()`.
- **Modest default volume:** `DtvNullAudio` initializes `g.volume` to `-18 dB` (scalar `~0.72` on its `-64..0 dB` scale, instead of `1.0f` = 0 dBFS in `DtvNullAudio.c:70`), preventing full-scale blasts on monitors/TVs.

---

## 5. Proving It on the Board Without Listening

Because DMA10 is DREQ-paced by MAI (`kDestDreq | (dreq<<9)`), DMA10 **only** advances when the MAI FIFO drains at the programmed sample clock (`108 MHz / 2250 = 48,000 Hz`) into an active HDMI transmitter (`hdmi_audio_bcm2712.cpp:185,276`; `hdmi_audio_format.hpp:27,145`).

- **Counters to observe:**
  1. **DMA10 `SRC` (`+0x14`) + `SRC_INFO[7:0]` (`+0x18`)** (and `LEN` at `+0x24`, counting down from `98304`): advances `384,000 bytes/s` = `48,000 frames/s` (8 bytes/frame).
  2. **DMA10 `CS` (`+0x00`) & `CB` (`+0x04`):** `CS & 1 == 1` (`ACTIVE`), `CS & (1<<10) == 0` (`!ERROR`), `CB == (ring_phys + 98304) >> 5`.
  3. **MAI `CTL` (`+0x00`) & HDMI `PACKET_STATUS` (`+0xcc`):** `MAI_CTL & (1<<3) == (1<<3)` (`ENABLE`), `MAI_CTL & 0x8006 == 0` (no `kMaiErrors` underrun/overrun), `PACKET_STATUS & 0x10 == 0x10` (Audio InfoFrame transmitting). *(Exact meanings of MAI FIFO fill/empty status bits outside `kMaiErrors` are **unknown** from `inputs/`.)*
- **Avoiding 1 Hz wrap aliasing:** At 48 kHz the 12,288-frame ring wraps every **256 ms** (~3.90625 wraps/s), so reading `SRC` only once per second aliases (`48000 mod 12288 = 11136`). Instead, poll `dtv_hdmiaudio_position()` on a **20 ms** timer (~960 frames/tick), accumulate `delta = (cur >= prev) ? (cur - prev) : (12288 - prev + cur)` into `total_frames` and `wraps`, and emit **one `IOLog` line every 1000 ms**:
  ```text
  dtv hdmiaudio: port=1 rate=48000 fps=48001 total=48001 wraps=3 cs=0x... cb=0x... src_off=0x15c00 len=0x2400 mai_ctl=0x3028 pkt_st=0x10
  ```
- **Pass criterion:** `fps` steady at `48000 ± ~100`, `wraps` increasing ~4/s, `cs` active with `ERROR=0`, `mai_ctl & 0x8006 == 0`, `pkt_st & 0x10 == 0x10`. *(This proves clock, DREQ, MAI drain, and packetizer pacing; verifying sink ACR lock and click-free audio still requires an HDMI capture audio check or speakers.)*

---

## 6. Licences and Credit

- **Pectin (`inputs/pectin/LICENSE:1-21`):** MIT License — `Copyright (c) 2026 pectin contributors`. Any code or documentation derived from Pectin must retain the MIT copyright and permission notice (`LICENSE:11-12`). Credit these Pectin source files (original Pectin code only; no Apple binaries or firmware):
  - `drivers/audio/hdmi_audio_bcm2712.cpp` and `hdmi_audio_bcm2712.hpp` (BCM2712 MMIO map, MAI/HDMI/DVP/PHY/RM/DMA10 registers, start/stop & InfoFrame takeover)
  - `drivers/audio/hdmi_audio_format.hpp` (CTA LPCM parser, `kPcmRates`, `tmds_clock()`, `audio_cts()`, IEC 60958 `subframe()`, `stereo_info_frame()`, DMA40 `DmaControlBlock`)
  - `drivers/audio/hdmi_audio_iokit.cpp` (IOAudioFamily callback contract & watchdog logic, if referenced)
  - `platform/dma.hpp` (contiguous uncached DMA allocation pattern) and `platform/vc_mailbox.cpp`/`.hpp` (mailbox EDID tag `0x30020`, BSC DDC I2C, HDMI clock IDs)
- **Project Malum (`inputs/malum/LICENSE:1-28`, `inputs/ours/null-audio/CLEANROOM.md:1-6`):** MIT License — `Copyright (c) 2026 cam396` / `Copyright (c) 2026 Project Malum contributors`. Retain existing notices and `CLEANROOM.md` for `DtvNullAudio` (ported from `malum-audio/null/` at `b576465`) and credit `display_edid.cpp`/`.hpp` (itself adapted from Pectin `b428f5c`, `display_edid.cpp:1`) if its HDMI VSDB check is reused.

---

## 7. What the Board Said (2026-12-21, `m27-hw-93` to `m27-hw-101`)

- The link check, the clocks (TMDS 148.5 MHz, N 6144, CTS 148500) and the MAI set-up are right: HDMI1 carries sound.
- Section 5 counted on the DREQ. It never comes: the DMA reads 64 frames and stops. The burst length, the MAI thresholds and the DVP clock gate are ruled out (`m27-hw-94`, `-100`).
- The MAI consumes all the same. Fed by the processor it takes 47,999 frames a second, and the PiKVM's capture dongle records the tone at the expected level (`m27-hw-95`, `-96`).
- Shape (b) was built, with a plug-in of its own (`tools/audio/hdmi`) and `dtvhdmiaudio=3`. Core Audio's host opens the user client, whose class the plug-in's `Info.plist` names (`m27-hw-99`).
- The FIFO holds about 0.5 ms: a thread call is too late for it, a time-constraint thread every 150 us is not. A tone played by `afplay` is recorded whole, with Chess open too (`m27-hw-101`).
- The DREQ was another chip's. The driver took 10 and 17, from the device tree of the steppings C0/C1; the bench's HVS says revision 0x54, a D0, whose tree (`bcm2712d0-rpi-5-b.dts`) gives 12 and 13. With DREQ 13 the DMA plays (`m27-hw-103`).
- `dtvhdmiaudio=3` now goes through the DMA. A triangle wave that would show any lost or doubled frame, played by `afplay` and recorded: no step larger than 2, 47,975.5 frames a second, no underrun, the longest gap between two steps 4.5 ms, about 5 ms of processor a second (`m27-hw-109`).
- The volume acts, in the plug-in: -23.0 dBFS recorded at 100 %, -30.5 at 75, -41.1 at 50, -59.2 at 25, digital silence when muted (`m27-hw-109`).
- Not done: an endurance with sound, a television, the DMA with Chess open, a rate other than 48 kHz.
