<!--
SPDX-License-Identifier: MIT
Copyright (c) 2026 Project Malum contributors
Ported to darwin-pi5 from Project Malum malum-audio/null/ at b576465, and derived from
tools/audio/null/ (same licence and provenance; see CLEANROOM.md).
-->

# DtvHdmiAudio

A CoreAudio `AudioServerPlugIn` (`DtvHdmiAudio.driver`) that publishes one stereo output device,
**Raspberry Pi HDMI**, and plays it to the Pi 5's HDMI port through the kext's `DtvHdmiAudio`
driver (boot argument `dtvhdmiaudio=3`).

Derived from `tools/audio/null/DtvNullAudio.c`: the object model, the properties and the
`mach_absolute_time` pacing are the null device's. What changes is where the mixed samples go.

## How it works

- On the first `StartIO` the plug-in opens the `DtvHdmiAudio` user client
  (`IOServiceGetMatchingService` / `IOServiceOpen`), maps the shared ring with
  `IOConnectMapMemory64` (type 0) and starts the kernel's feed (external method 0). On the last
  `StopIO` it stops the feed (method 1), unmaps and closes.
- The ring is the one of `kexts/DtvGraphics/dtv_hdmiaudio_ring.h` -- the single definition both
  sides build against: a header (magic, frames, write/read indices, playing) and 8,192 stereo
  int16 frames (~170 ms at 48 kHz).
- Each `WriteMix` applies the volume and the mute, converts the host's float frames to int16
  (clamped) and copies them into the ring at `write_index`, wrapping; the ring is never overrun --
  frames that do not fit are skipped and counted. A moved volume goes from the old gain to the new
  one over one buffer, so it does not click.
- Every 4 ms the kernel builds the IEC 60958 subframes of what the ring holds, ahead of the audio
  DMA. A stream starts 960 frames (20 ms) ahead of it: the latency the device reports.
- `Info.plist` names the user client's class in `AudioServerPlugIn_IOKitUserClients`: Core Audio's
  host refuses a custom user client that is not listed there (`CoreAudio/AudioServerPlugIn.h`).
- If the user client cannot be opened (no `dtvhdmiaudio=3`, the driver not up yet, the plug-in
  host's sandbox refusing the connection), one line goes to the system log and the device behaves
  exactly like the null device: silent, and `StartIO` never fails.

## Device summary

- Name: **Raspberry Pi HDMI**
- Manufacturer: `darwin-pi5`
- Bundle ID: `org.darwin-pi5.audio.hdmi`
- Device UID: `org.darwin-pi5.audio.hdmi:output`
- Format: 2 channels, 32-bit float PCM, 48 kHz only
- Controls: output volume (-64..0 dB) and mute, both acting

## Building

From the repository root on macOS (requires Xcode Command Line Tools):

```bash
bash tools/audio/hdmi/build.sh          # arm64e for the Pi 5 -> build/audio/DtvHdmiAudio.driver
bash tools/audio/hdmi/build.sh --host   # host arch for tests -> build/audio-host/DtvHdmiAudio.driver
```

The board build uses `-arch arm64e -mcpu=cortex-a76+pauth -mmacosx-version-min=13.0`, signs the
bundle ad-hoc, verifies it with `codesign --verify --strict`, and prints the bundle's CDHash.
Installing the bundle on the board is the supervisor's job; nothing here installs it.

## Testing on the host

The ring arithmetic this plug-in produces into (wrap, full, empty, the int16 clamp) is tested on
the host with the kernel consumer side, in `tests/test_dtv_hdmiaudio.py`:

```bash
.venv/bin/python -m pytest -q tests/test_dtv_hdmiaudio.py
```
