# The user side of the HEVC decoder (`tools/video/hevc`)

The HEVC decoder of BCM2712, the Raspberry Pi 5's, seen from a program of macOS: a decoder of
VideoToolbox that runs in the process and gives its pictures to the kernel through the Metal
plug-in's IOAccelerator. Nothing is shown here: the pictures go where VideoToolbox takes them.

It is Pectin's ([Cosmo/pectin](https://github.com/Cosmo/pectin), MIT, `83945a2`): `media/hevc/lib`,
`media/hevc/src`, `media/hevc/plugin/hook.c` and `drivers/video/hevc_layout.c`, kept file by file so
that their later changes can be merged. Each file's first comment says where it comes from and what
was changed here. `lib/check.*` is not here: the kernel takes it
([`kexts/DtvGraphics/dtv_hevc_check.c`](../../../kexts/DtvGraphics/dtv_hevc_check.c)).

| Directory | What | From |
| --- | --- | --- |
| `lib/` | The front end (`hevcfe.h`): VPS, SPS, PPS, slice headers, picture order, reference sets, the decoded picture buffer, output order, and the register commands (`emit.c`, `cabac.h`). No allocation, no global state. | `media/hevc/lib/`, `drivers/video/hevc_layout.c` |
| `src/engine.c` | One stream: jobs in decode order, the kernel session and its buffers, the take-over by the software decoder. | `media/hevc/src/` |
| `src/kept.c` | Copies of the compressed samples since the last key picture, for that take-over. | idem |
| `src/provider.c` | The VideoToolbox decoder: the entries, the sessions, the pixel buffers, the fall to Apple's software decoder. | idem |
| `src/software.c` | Apple's software decoder inside ours. | idem |
| `src/sand.c` | The decoder's columns (SAND128) to two linear planes, NEON. | idem |
| `src/kern_dtv.c`, `kern.h` | The kernel's service: ten calls of IOKit on `DtvMetalAccelerator`. | `kern_v3d.c` |
| `src/hevc_uapi.h` | Includes `kexts/DtvGraphics/dtv_hevc_uapi.h`: the kernel and the decoder share one layout. | `hevc_uapi.h` |
| `spi/dtv_vt_spi.h` | What VideoToolbox asks of a decoder that lives in the process; the SDK declares none of it. | ours (Pectin: WebKit's headers) |
| `plugin/hook.c` | The constructor: waits for VideoToolbox, loads nothing. | idem |

## The path of a picture

1. The plug-in is loaded with the Metal device bundle (`DtvMetal.bundle`, by
   `scripts/build-metal-macos.sh`). Its constructor (`plugin/hook.c`) does nothing but register
   dyld's callback for images loaded; when VideoToolbox's image is there (at once in most
   programs) `provider.c` registers five entries: `hvc1`, `hev1`, `dvhe` with hardware (rating
   1000) when the kernel service answers, and `hev1`, `dvhe` without (rating 100: Apple has no
   decoder for `hev1`).
2. VideoToolbox makes a session for one of them (`startSession`): the `hvcC` is parsed by the
   front end (`mhe_probe`), and the engine opens a session of the kernel with the frames and the
   bitstreams it needs (`MH_SEL_OPEN`: the coded size, the depth, the handles).
3. `VTDecompressionSessionDecodeFrame` calls `decodeFrame`: the sample's NAL units go through the
   front end (`hfe_nal`): parameter sets, then the slices of one picture, which give picture
   order, references and the slice segments; `emit.c` turns them into the decoder's register
   commands.
4. The engine copies the NAL units into a bitstream buffer, makes the CPU's lines current
   (`MH_SEL_SYNC`, the bytes used), and gives the job (`MH_SEL_SUBMIT`: the `mh_job` and its
   commands) to the kernel, which copies the commands and starts the decoder.
5. On the worker thread, when the job is `MH_DONE` (`MH_SEL_WAIT`), the frame is made current
   (`MH_SEL_SYNC`, the span of the picture) and `sand_convert` writes the visible part into a pixel
   buffer of the session's pool; `VTDecoderSessionEmitDecodedFrame` hands it over, in decode order
   as Apple's decoders do (VideoToolbox does not reorder; a player shows by the times).

Buffers are the connection's (`MH_SEL_BUFFER`: whole host pages, zeroed; mapped cached with
`IOConnectMapMemory64(..., kIOMapAnywhere)`); a session holds its frames until `MH_SEL_CLOSE` and
the end of its last job, and `MH_SEL_FREE` gives a buffer back once nothing holds it.

## Switches

- `DTV_HEVC=0` in the environment: the constructor leaves the plug-in out, without a rebuild.
- The kernel service: no `DtvMetalAccelerator`, or an open refused (a program of Apple, in its
  Sandbox: nothing is said), and no entry with hardware is registered. On the Mac of a developer
  there is none: the tests put one in the process.

## Limits

Main and Main 10, 4:2:0, 8 or 10 bits, a coding tree block of 16 or more. The size is the kernel's
answer in `mh_caps`: 4096x2176 at most and 8,912,896 luma samples (level 5.1's); a stream that
declares a higher level is not refused for that (Apple's aerial files declare 6.1). At most
20 frames and 4 bitstreams a session, 32 buffers a connection, 8192 commands a picture, 600
slice segments, 20x22 tiles. One sample is one picture.

## What falls back

Apple's software decoder, through the entry without hardware of ours or directly:

- the whole stream, when the front end refuses it and `startSession` answers
  `kVTVideoDecoderUnsupportedDataFormatErr`: 12 bits, 4:2:2 or 4:4:4, a profile other than Main,
  Main 10 or Main Still Picture, a size or a coding tree block outside the limits, tiles with
  wavefront, more than 600 slices, the range, 3D and screen content extensions, no `hvcC`, and
  Dolby Vision (`dvhe` is registered only so that VideoToolbox asks, and is refused);
- from a damaged sample on: the kernel's `MH_ERROR` on a job makes the engine give the samples
  since the last key picture to Apple's software decoder ("software decoder for now"), and the
  hardware is tried again at the next key picture that can go to it;
- for good: a job that is never answered (the engine waits 500 ms) or `MH_DEAD`: software until a
  key picture, or until the machine starts again.

## Tests and measures

`tests/test_hevc_user.py` runs all of it on a Mac, under a sandbox that refuses WindowServer
([`tests/video/`](../../../tests/video/)): Pectin's three tests, the proof of the private interface,
the constructor, `hevc-probe` against Apple's own decoders and ffmpeg's framemd5, and whole
sessions over a stand-in kernel that checks every argument and writes the reference's picture in
the decoder's columns: 320x176 and 1920x1080, 8 and 10 bits, B frames, slices, tiles, a conformance
window, `hvc1` and `hev1`; a jump, a session closed while jobs run, ten sessions at once, no
service, a refused open, the three faults; the same under ASan and UBSan; the engine alone in an
arm64e process (there CoreMedia refuses a decoder's table of plain C: `EXC_ARM_PAC_FAIL`; the
board's kernel turns the authentication into plain moves, ADR 0023).

Measured here on an M4 (`tests/video/sand.m`, `hookload`): `sand_convert` of a 1920x1080 picture
takes 0.18 ms at 8 bits and 0.35 ms at 10 bits, one thread (6 MiB moved: bound by the memory, not
by the processor; nothing to propose); the constructor costs 3 ms, of which VideoToolbox's two
registrations are 2 ms and the walk of the 390 images 0.03 ms (1.5 ms by `dladdr`, as Pectin's
did). On this Mac the closure of CoreFoundation brings VideoToolbox with it, so there is no
process with the plug-in and without VideoToolbox to measure.

On the Raspberry Pi 5 (`m27-hw-184`, 2026-12-23; the figures and the checksums are in
[docs/facts.md](../../../docs/facts.md)): every picture of four films is Apple's software decoder's,
bit for bit, at 8 and at 10 bits; the chip decodes 368 pictures a second of 1920x1080 where the four
cores decode 236, and 85 of 3840x2160 where they decode 56, with next to no processor.
