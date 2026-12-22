# MalumNullAudio: where the code comes from

This is Project Malum's clean-room provenance record for `malum-audio/null/` (commit `b576465`,
`SPDX-License-Identifier: MIT`, Copyright (c) 2026 Project Malum contributors), kept with the
darwin-pi5 port in `tools/audio/null/` and, derived from that port, in `tools/audio/hdmi/`.

`tools/audio/hdmi/DtvHdmiAudio.c` is `tools/audio/null/DtvNullAudio.c` with the device renamed
("Raspberry Pi HDMI", 48 kHz only) and one addition written for darwin-pi5: the HDMI connection
(`ha_open`/`ha_close`/`ha_write_mix`), which opens the `DtvHdmiAudio` user client, maps the
shared ring of `kexts/DtvGraphics/dtv_hdmiaudio_ring.h` and copies the mixed frames into it.
Everything else -- the object model, the property replies, the timing -- is the null device's
code unchanged. No sample or third-party driver source was read for the addition either: only
the public IOKit user-client API of the same SDK (`IOKitLib.h`: `IOServiceGetMatchingService`,
`IOServiceOpen`, `IOConnectMapMemory64`, `IOConnectCallScalarMethod`, `IOConnectUnmapMemory64`,
`IOServiceClose`) and the project's own ring header.

`MalumNullAudio.c`, `null_audio_probe.c`, `Info.plist` and `build.sh` were written from scratch for Project
Malum on 2026-12-18 and are MIT licensed like the rest of the repo.

## What was read

Only the public API contract, from the macOS SDK that ships with the Command Line Tools 27.3
(`MacOSX.sdk` 27.3, build `26C57`):

| Header | Used for | sha256 |
|---|---|---|
| `CoreAudio.framework/Headers/AudioServerPlugIn.h` | Plug-in packaging rules, host and driver interfaces, IO operation IDs, the zero time stamp contract (period of at least 10923 frames), clock properties | `de0ecbec543ac46b051ea731968ded0706401991ebec6d7976063e19651947e8` |
| `CoreAudio.framework/Headers/AudioHardwareBase.h` | Class IDs, property selectors and the documented data type of each property, error codes | `cbac54e8edb7ee99bf10c18a2db044e01c47645985b2f2824623f3f8371a7c4e` |
| `CoreAudio.framework/Headers/AudioHardware.h` | Client-side selectors used by the probe tool (default output device, UID translation) | `a699437248e079d9ebe47078ef3861492d8253fef1a6007e476031031d3535ca` |
| `CoreAudioTypes.framework/Headers/CoreAudioBaseTypes.h` | What `CA_REALTIME_API` expands to | `f58c4e2bccc86193afa89160bba76ab57989138e8885bed1c068d41ebe2b5c86` |
| `CoreFoundation.framework/Headers/CFPlugInCOM.h` | COM result codes and `IUnknownUUID` | `b55e8944691eaae29ee56de475f29d91d5dafefb13e3e95ee240763f892d3d7c` |

Behaviour was then checked by running the bundle on an Apple silicon Mac (`system_profiler`, `afplay`, `say`,
the system volume, and the probe tool) and reading `coreaudiod`'s log.

## What was not read

No sample or third-party driver source: not Apple's `NullAudio` or `SimpleAudio` samples, and not BlackHole,
Soundflower, eqMac, BackgroundMusic or any other virtual audio driver. No code was copied or adapted from
anywhere.

## Design choices that are our own

- One `describe_*` function per object writes every property through a `Reply` that either counts bytes or
  copies them, so `HasProperty`, `GetPropertyDataSize` and `GetPropertyData` share one answer.
- The zero time stamp is computed in closed form from a start anchor (`floor(elapsed / period)`), not
  advanced by a counter, so `GetZeroTimeStamp` needs no lock and no stored state beyond atomics.
- Rate changes carry the new rate as the configuration change action.
- The volume control is linear in dB over -64..0 dB and only reports; samples are dropped either way.
