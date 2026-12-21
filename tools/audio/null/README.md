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
the host-arch bundle via `dlopen` without installing anything on the host Mac:

```bash
.venv/bin/python -m pytest -q tests/test_null_audio.py
```
