# Pectin and Malum on 27 December (2026-12-28)

<!-- SPDX-License-Identifier: MIT -->

Pectin `76cb1c7..5d751dd` (23 commits), its two side branches, the issues and requests of both projects touched since 2026-12-26 18:00Z.
Project Malum has no new commit since `9e7ee66`. Licence of every file named below: MIT (Pectin and Malum `LICENSE`), unless said.
Everything was read in the code. **Nothing was built, run or tried on a board.** Our side: `main` at `13e2219`.
Short names: `cyw.c` = our `kexts/DtvGraphics/dtv_cyw43455.c`; P/ = Pectin; M/ = Malum.

## First, small and safe

### 1. Bluetooth: hold back the cancel answers nobody asked for (P/ `a1ce291`) — take, about 45 lines
- Why: macOS restarts its LE scan while it waits for a paired mouse. If the mouse connects just then, the chip sends the reply to a cancel that
  macOS never sent, then a "connection complete" with status 0x02. `bluetoothd` restarts, and can lose the pairing it is saving. Same chip as
  ours, and `dtv_bt.c` has nothing for it (no `0x200e`, no cancel).
- Ours is easier than theirs: we already hold every event whole (`recv_byte_locked()` then `event_deliver_locked()`), and follow the commands sent.
- Plan:
  1. `host_command_locked()`: opcode `0x200e` gives `open_cancels++`; `DTV_BT_HCI_RESET` clears `open_cancels` and `completion_due`.
  2. `event_deliver_locked()`, before the voice route's switch. Command Complete (`event[1]==0x0e`) of `0x200e`: with `open_cancels==0`, set
     `completion_due`, count, `return 0`; else `open_cancels--`, `completion_due=false`.
  3. LE meta (`event[1]==0x3e`, `event[3]` 0x01 or 0x0a): if `completion_due && open_cancels==0 && event[4]==0x02`, drop it; in all cases clear
     `completion_due`.
  4. Two counters beside the others in `stats`; clear the state where `sent_opcode` is cleared (line 936).
- Test: `tests/bt_host.c`, five cases: asked cancel passes; unasked reply dropped; its completion dropped; a cancel sent between the two passes;
  a normal connection passes. On the board: mouse and keyboard as before. The fault itself is rare, do not expect to see it.

### 2. WPA2: repeat the element that was really sent (P/ `dbb7979`) — take, about 60 lines
- Why: a router may refuse message 2 if its RSN element is not the one of the association request, bit for bit. After a start, the firmware
  changes the capabilities in its first request (16 replay counters). We always send our constant `k_rsn_ie` (`station_arm()`), like Pectin before.
- What the user would see here: a **"wrong password"** at the first join after a start. `station_event()` and `station_service()` turn a refused
  M2 into `DTV_CYW_REFUSED_MIC`, and `linkEnded()` (`DtvAirWork.cpp`) into `DTV_WCL_STATUS_CHALLENGE`.
- Do we have it? Same code, not seen: 6 first WPA2 joins after a start in our logs of 26 and 27 December, 6 successes, most likely one router. Their firmware is
  7.45.265, ours (and the one the installer downloads) 7.45.234: ours may not do it. The readback also answers that question.
- Plan:
  1. `station_confirm_rsn(w)`: `iovar` get `assoc_info` (two LE words: request and response lengths), then `assoc_req_ies` (512 bytes, short answer
     allowed, use `exchange()` with `allow_short`); find element 48 with `ie_find()`. Ignore the response's length, as `dbb7979` learned.
  2. Accept it only if it equals `k_rsn_ie` but for the two capability bytes. Else keep ours: that is today's behaviour, so nothing gets worse.
  3. `dtv_wpa2_set_rsn()` in `dtv_wpa2.c` replaces `rsn_ie`; armed and before the first M2 only.
  4. Call it once per association at the top of `station_eapol()` when `!w->sae`, before `dtv_wpa2_process()`. No waiting state is needed (they
     needed one because their read comes with the event).
  5. One log line with the capabilities read (`0000` or `000c`), nothing else of the element.
- Test: `tests/cyw43455_host.c`, `tests/wpa2_host.c`: element with `0c 00` repeated in M2; read refused; other cipher refused. On the board: the
  network joined tonight is WPA3, which does not take this path. It needs a WPA2 network.

### 3. Wi-Fi link in DDR50, behind `dtvwifi_ddr=1`, off by default (P/ `43536f3`, better M/ `try_ddr50`) — test, about 130 lines
- Registers, voltage and tuning: next section. Take **Malum's order**, not Pectin's: it proves the link before use, and needs no voltage switch.
- Plan:
  1. `dtv_cyw43455.h`: `CCCR_UHS 0x14` (bit 2 = DDR50), `SDHCI_CAPS1 0x44` (bit 2 = DDR50).
  2. `host_timing(w, card, host)`: CCCR 0x13 bits 3:1 = card mode; clock register 0; `HOSTCTL2` = host mode; `host_clock(50 MHz)`; read 0x13 back.
  3. `dtv_cyw43455_download()`, just before `firmware_upload()` (line 2969; the chip's CPU is halted, its RAM is free): if asked and offered, go to
     DDR50, move 32 x 2 KiB of patterns each way through the TCM (`bp_transfer`, buffer `w->chunk`). A fault: `host_reset(w, 6)`, back to 25.
  4. `firmware_upload()` already reads back 643 KB: if it fails in DDR50, go back to 25 and do it once more.
  5. `w->no_ddr50` survives `dtv_cyw43455_restart()`. Log: offered, passed or not, mode in use.
- Check without a network: the upload now takes about 0.19 s for 1.29 MB both ways (three starts of 2026-12-27, stamps of 48 ms): 6.6 MB/s, a quarter
  of the wire. If DDR50 hardly shortens it, our word-by-word copy is the limit, not the wire. Then `networkQuality -I en1`, off and on.

## The Wi-Fi link in detail

| | Value | Source |
|---|---|---|
| Controller | SDIO2, SDHCI at `0x10_0110_0000`, cfg at `+0x400`, base clock 200 MHz; same host as ours | `bcm2712-ds.dtsi` `mmc@1100000`; `cyw.h` |
| Mode allowed | `sd-uhs-ddr50` alone, 4 bits; no SDR50, no SDR104, no `vqmmc-supply` | `bcm2712-rpi-5-b.dts` `&sdio2` (GPL, read only) |
| Card | CCCR 0x00 low nibble 3; 0x14 bit 2; 0x07 = 4 bits; **0x13 bits 3:1 = 4** (we write 1) | P/ `sdio_bcm2712.cpp` `bring_up()` |
| Host | clock off; 0x28 = `0x0f06` (as ours); **0x3e bits 2:0 = 4** (we write 1); clock 50 MHz (as ours) | the same |
| Tuning | none: Linux tunes for SDR50 and SDR104 only, and leaves the delay line (`cfg+0x1ac`) and the presets alone | `sdio.c`, `sdhci-brcmstb.c` |
| Voltage | P/: CMD5 with bit 24; if the card sets bit 24, CMD11, DAT0 low, clock off, 0x3e bit 3, 10 ms, clock, DAT0 high. If it fails: power off, then 25 | `switch_to_1v8()` |
| | M/: no CMD11, the I/O rail is fixed; tries 0x3e bit 3 at 0, then at 1 | M/ `wifi_sdio_bcm2712.cpp` `enter_ddr50()` |

- **The gain is not double.** Malum measured TCP on one Pi 5 (`docs/WIFI_PERF.md`): 118 to 134 Mbit/s down and 99 to 116 up from DDR50 alone (rows 14, 15).
  Its other changes (interrupt, no rest while frames move, copy by words without a barrier, DMA) give more: 84 to 118, rows 0 and 14. DMA alone gives nothing sure (rows 13, 15). We have the
  first two (P/ `e46f20b`, taken). Not the third: `sdio_transfer()` goes byte by byte through `ops->rd32`.
- Pectin uses 64-bit ADMA2 for 64 bytes and more; we have no DMA there.
- DDR50 refuses odd sizes. Ours are all rounded to 4 bytes: `sdpcm_tail()`, `frame_padded()`, `bp_transfer()`.
- **Found in ours on the way:** no transfer error resets the command and data lines (`host_reset()` is only ever called with 1). Malum does it after
  each (`reset_lines()`). After one CRC error the next command may find the lines busy. DDR50 needs it; worth having at 25 too (5 lines). Not provoked.
- Not verified: what our card answers to bit 24 of CMD5 (we never ask; the board's OCR is `b0ffff00`), and the ops' barriers in `DtvWiFi.cpp`.
- Our speed in 5 GHz was never measured. The one figure is 31 Mbit/s in 2.4 GHz.

## Take next, in this order

| What | Verdict | Size | Theirs | Ours |
|---|---|---|---|---|
| About This Mac shows the board's picture (`1397328`) | take; cosmetic, see below | 1 plist, 1 icns, 10 lines | `platform/PectinTypes.bundle` | `tools/installer/kitlist.py`, `rootfs.py` |
| NVMe behind a PCIe switch (issue 69) | later, **we have the same fault** | 250 lines | branch `project/nvme-behind-pcie-switch`, `3cf6c84`: `pcie_switch.hpp` (118 lines, apart) | `dtv_nvme_pci.c`, bus numbers 0/1/1 (line 355) |
| Voice and video first (`090247c`) | later | 120 lines | `PacketRings`, `kServiceClass`, `pack_station_data()` | `DtvAirPackets.cpp`, `DtvAirKit.h`, `dtv_cyw43455_send_data()` |
| Night Shift, Color Filters, contrast, inversion (`2aef36e`, `2f9a18b`, `bc4962e`) | later, users will notice | 600+ lines | `drivers/display/tint.hpp`, `mfws.c` | `DtvMobileFramebuffer.cpp`, slot 343: accepted and ignored |
| 5.1, 7.1, 24 bits, other rates (`d97d442`) | later, cannot be heard on our bench | 400 lines | `hdmi_audio_format.hpp`, `hdmi_audio_bcm2712.cpp` | `dtv_hdmiaudio.c`, `tools/audio/hdmi/DtvHdmiAudio.c` |

**About This Mac: yes, it works the same with our kernel, and needs nothing from it.** macOS looks for a type whose tag `com.apple.device-model-code` is the
machine's model; Pectin exports one with an icon, in `CoreTypes.bundle/Contents/Library` on the Data volume (a firmlink). Their tag is `VirtualMac2,1`.
Ours must be **`Raspberry Pi 5 Model B`**: on our route `hw.model` is `PEGetProductName()`, the `model` of the tree (`kern_mib.c`, `tools/adt/adt.py`).
- Plan: a `DtvTypes.bundle` with that one type, conforming to `com.apple.mac`; `RaspberryPi5.icns` (399 KB, MIT, from Raspberry Pi's own MIT 3D model: keep both notices);
  the kit's list; `SF_RESTRICTED` as for the Metal bundle. An existing disk takes it only from a start in `daily` (SIP).
- `housing-color` in `/chosen` only tells a CM5 or a 500 from a Pi 5. Not needed for one picture.
- Not verified: that a tag with spaces is matched. Seen on the Mac: today that name gives no declared type, `Mac15,3` gives one.

**NVMe behind a switch.** Cosmo has no such unit and waits for the reporter's test: port it when that comes back good. Theirs scans, numbers the buses, opens the
bridges, keeps the boot SSD. It has host tests (`tests/drivers/nvme_host_test.cpp`) that would carry over.

**Voice and video.** Our four queues are made by a `withPool` without a service class, and all fall in one ring at priority 0; Pectin found that macOS then does not
count them as Wi-Fi Multimedia. The other `withPool` takes classes 0, `0x100080`, `0x380100`, `0x400180`; the pool grows from 512 to 1280.

## Issue 21: audiomxd and configd at the login window

- Cause (Fynn Hicken's disassembly of 27.2.1): **a fault of macOS, not of a driver.** `BTAudioRoutingRequest _ensureXPCStarted` asks for the console user; at the login
  window it is 0, so it declares its server dead before trying, and `MXAudioAccessoryServices` starts again at once, with no pause, until a login.
- **We knew it: Q185** in `docs/open-questions.md` (18 December) has the same loop from our logs. Hiding `audiomxd` was tried and refused: it costs the menu bar.
- No fix is known. Workarounds: open the session by itself (`--autologin` of our installer), or lock the screen instead of logging out.
- Do we have it on the board? **Very likely, not proved.** In `m27-ssd-11` `audiomxd` is there 3 s after the login window; from 21:45:33 to 21:47:04 the busiest core is at 100 % and
  2400 MHz in both samples (`dtvclock: gov:`), but a start is busy anyway.
- To see it: leave the login window alone for 10 minutes. `dtvclock: gov:` still at `load 100.0%`, `tis` growing at 2400 only, is the loop. By ssh: `top -l 2 -n 5 -o cpu`.
- To try later: a small job of ours that puts `audiomxd` in the background (`taskpolicy -b -p`) while nobody is logged in. An idea, not checked.

## The other points asked

| Point | Verdict | Why |
|---|---|---|
| `8a4f7f6` volume and mute | not for us | we have both, with a ramp against clicks: `DtvHdmiAudio.c`, `wanted_gain()`, `dtv_hdmiaudio_ring_mix()` |
| `e57c197` method table | not for us | they call Apple's table by number and forgot its two-word header; ours are real C++ classes |
| `fb4a8a5`, `c981a33`, issues 70, 74: no start when the UART is off | not ours | cause now known: they give XNU an empty UART range and it faults. Our tree always has the true address, and `pl011.c` sets the UART if the firmware did not. `pexpert/arm/pe_serial.c` has no change of ours for a UART that never empties: still open, a few lines |
| Issue 76 "only starts from macOS" | nothing to learn | one sentence, no detail, no answer |
| Issue 62, request 75: installer's questions | not ours | password asked before any work and again after a slip; `unmount()` asks again; the same command goes on where it stopped |
| `03ea77b` complex numbers, unaligned atomics | have it | patch 0229, `dtvisa=3` in `daily`, included by `strict`; board log of `m27-ssd-11`: on, used 0 times |
| `cfa329b` emulated access to a device | have it | `dtv_emulate_lse2_at_el0()` refuses what is not write-back memory and never uses the kernel's alias |
| `369f94c` raw reads that share cache lines | not ours | NVMe and USB always go through a buffer of ours (`DtvNVMe.cpp`, `DtvUSBBlock.cpp`); the SD card is read without DMA |
| `4df8cad` raw disks in pieces of any size | not ours | the same buffer, filled by `readBytes`/`writeBytes`, which take split descriptors |

`DtvVirtioBlock.cpp` was not checked for the last two: QEMU only.

## The rest, one line each

- `6b27c23` LLVM of the Metal driver mixed with an app's own: not ours. Our bundle links no LLVM; `libdtv-air.dylib` exports no LLVM symbol (builds in `build/gpu` looked at).
- `8090fa5` drivers moved from FairPlay to Xsan: not for us, we put nothing in Apple's binary.
- `6c84110` chip stepping in `chip-revision`: not for us, our kernel does not read it on this platform.
- `c70e6bc`, `15b6166`, Malum 59: an add-on card may draw apps: not for us, no such card.
- `5d751dd` a line in their `AGENTS.md`: nothing.
- Branch `project/no-automatic-updates`: we already turn them off (`rootfs.py`, `add_settings()`).
- Request 73, copies of `Depth32Float_Stencil8`: test. We answer yes for that format and have the two options; run their `tests/pi/depth_stencil_copy.m` once.
- Issue 72, Apple Account refused: theirs comes from FairPlay's place and the `VirtualMac` model. Ours not compared.
- Issue 54, preparing a disk on an Intel Mac or on Windows: works for them. Our installer on Intel: not checked.
- Issues 29, 50, requests 61, 63, 66, 67, 68, 71: closed, already read or nothing for us.
- Malum 57, 60 (RK3588 boards): not for us. Cam396 reminds them that nothing may be copied from GPL drivers: our rule too.
- Malum 58 is `cfa329b`; 61 (`_IOLog` on Sonoma): not for us; 56 replaced by 57; 62: a user's story, no fault.

## Seen in our own log (`m27-ssd-11`)

- After the login, the busiest core is mostly at 100 %, at 2400 MHz, until 22:18, half an hour, then falls to 2 %. `mdworker_shared` was stopped 39 times: indexing, most
  likely. The console does not name the program.
- Apple's Wi-Fi statistics (`InfraPeers`, `LQM-WiFi`) take 14,500 of the console's 22,400 lines, about every 5 s.
