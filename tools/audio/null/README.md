<!--
SPDX-License-Identifier: MIT
Copyright (c) 2026 Project Malum contributors
Ported to darwin-pi5 from Project Malum malum-audio/null/ at b576465.
-->

# DtvNullAudio

A CoreAudio `AudioServerPlugIn` (`DtvNullAudio.driver`) that publishes one virtual stereo output
device and discards its samples, paced by `mach_absolute_time()`.

It gives macOS apps on the Raspberry Pi 5 a working output device when no hardware audio driver is
present, so apps such as Safari can play video instead of failing with an audio/media error.

Ported from Project Malum's `malum-audio/null/` (commit `b576465`, MIT). See
[CLEANROOM.md](CLEANROOM.md) for Malum's clean-room record.

## When the device exists

The device is published **only when the HDMI plug-in is not** -- the one rule of
`tools/audio/common/dtv_audio_choice.c`, the opposite answer of the HDMI side, shared by both
plug-ins so that exactly one of the two devices exists at any time and Core Audio, which picks a
default among the devices that exist, always has the right one whatever its saved preference says.
The rule is pure, given three inputs read from the IOKit registry: the `DtvHdmiAudio` service
present, the `DtvEDIDAudio` property present on the `DtvEdid` service, and its value. The HDMI
side publishes when the service is up AND (`DtvEDIDAudio` true OR no such property -- the EDID
not read, `dtvedid=0`, in which case the boot argument that asked for sound is trusted); this
plug-in publishes on the opposite answer.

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
the outstanding IO -- this plug-in's `StopIO` runs -- and calls
`PerformDeviceConfigurationChange`, and only then is the device removed from the list and the
change notified. With no IO running the hide is immediate. `StartIO` on a hidden device is
refused.

What the plug-in host's sandbox could refuse: the registry reads. A refused service lookup makes
the reader fail safe to "no HDMI", so this (the null) device publishes; a refused property read
is indistinguishable from an absent property through `IORegistryEntryCreateCFProperty` and is
read as absent (trust). Reading the registry needs no user client, so `Info.plist` names none.

## Device summary

- Name: **Raspberry Pi Null Audio**
- Manufacturer: `darwin-pi5`
- Bundle ID: `org.darwin-pi5.audio.null`
- Device UID: `org.darwin-pi5.audio.null:output`
- Format: 2 channels, 32-bit float PCM, 44.1 or 48 kHz (48 kHz default)
- Controls: output volume (-64..0 dB, reporting only) and mute

## Building

From the repository root on macOS (requires Xcode Command Line Tools):

```bash
bash tools/audio/null/build.sh          # arm64e for the Pi 5 -> build/audio/DtvNullAudio.driver
bash tools/audio/null/build.sh --host   # host arch for tests -> build/audio-host/DtvNullAudio.driver
```

The board build uses `-arch arm64e -mcpu=cortex-a76+pauth -mmacosx-version-min=13.0`, signs the
bundle ad-hoc, verifies it with `codesign --verify --strict`, and prints the bundle's CDHash.

## Testing on the host

`tests/test_null_audio.py` builds both slices, lints `Info.plist`, checks the exported
`_DtvNullAudio_Create` symbol on the `arm64e` binary, and runs `tests/null_audio_host.c` against
the host-arch bundle via `dlopen` without installing anything on the host Mac. The harness
defines `dtv_audio_platform_get()` over a fake (the host bundle leaves the symbol undefined and
dlopen resolves it from the harness), so the choice monitor is driven through both published
states, the change between them, a hide while IO runs, the bounded re-checks and a refused read,
headless, with no coreaudiod and no sound:

```bash
.venv/bin/python -m pytest -q tests/test_null_audio.py
```
