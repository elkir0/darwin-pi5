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

## When the device exists

The device is published **only when the `DtvHdmiAudio` service is registered AND the sink is known
to take sound** -- the one rule of `tools/audio/common/dtv_audio_choice.c`, shared with the null
plug-in (which publishes on the opposite answer), so that exactly one of the two devices exists at
any time and Core Audio, which picks a default among the devices that exist, always has the right
one whatever its saved preference says. The rule is pure, given three inputs read from the IOKit
registry: the service present, the `DtvEDIDAudio` property present on the `DtvEdid` service, and
its value (true when the sink takes 2-channel LPCM at 48 kHz, published by the kext's `DtvEdid`
with `dtvedid=1`). `DtvEDIDAudio` false means no device; no `DtvEdid` service or no such property
means the EDID was not read (`dtvedid=0`, or the read has not finished) and the boot argument that
asked for sound is trusted.

After `Initialize` the answer is re-read when a watched service is published
(`IOServiceAddMatchingNotification` on a dispatch queue, for `DtvHdmiAudio` and `DtvEdid`) and at
1, 2, 5, 10 and 30 s after start -- then nothing, no endless timer; the re-checks exist because
the `DtvEDIDAudio` property appears about a second after the `DtvEdid` service registers, and a
property change fires no matching notification. A change is told to the host with
`PropertiesChanged` on `kAudioPlugInPropertyDeviceList` and `kAudioObjectPropertyOwnedObjects`
(the box list stays empty and the translate-UID property answers `kAudioObjectUnknown` while
hidden, so all four agree in both states), and one line goes to the system log per change of the
published state, no more.

A hide never removes the device while IO runs on it: with IO running, the plug-in asks the host
with `RequestDeviceConfigurationChange` (the contract of `AudioServerPlugIn.h`); the host stops
the outstanding IO -- this plug-in's `StopIO` runs, closing the feed and the ring -- and calls
`PerformDeviceConfigurationChange`, and only then is the device removed from the list and the
change notified. With no IO running the hide is immediate. `StartIO` on a hidden device is
refused.

What the plug-in host's sandbox could refuse: the registry reads. A refused service lookup makes
the reader fail safe to "no HDMI", so this device stays hidden and the null one publishes; a
refused property read is indistinguishable from an absent property through
`IORegistryEntryCreateCFProperty` and is read as absent (trust). Reading the registry needs no
user client; the user client this plug-in opens is the one `Info.plist` names.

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
the host with the kernel consumer side, in `tests/test_dtv_hdmiaudio.py`, which also loads the
host-arch bundle in-process (`tests/hdmi_audio_host.c`) and drives the choice monitor over a fake
platform -- the host bundle leaves `dtv_audio_platform_get()` undefined and the harness defines
it -- through both published states, the change between them, the trust rule, a refused read and
a hide while IO runs, headless, with no coreaudiod and no sound:

```bash
.venv/bin/python -m pytest -q tests/test_dtv_hdmiaudio.py
```
