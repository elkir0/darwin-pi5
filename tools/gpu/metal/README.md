# DarwinTV Metal device bundle (`tools/gpu/metal`)

Steps 1 and 2 of Gate G2b ([ADR 0013](../../../docs/decisions/0013-g2b-metal-through-gallium.md)):
DarwinTV's full Metal device bundle (`DtvMetal.bundle`), ported from HakiOS's first-generation
Metal driver for tvOS 16.6, together with its discovery probe (`dtv-metal-probe`). This repository
builds both for macOS 13.5 ([below](#macos-135-build)); the tvOS build, with its triangle test
program, is in DarwinTV's archive.

## What the device is now

`DtvMetal.bundle` exports `DtvMetalDevice` (a subclass of Metal's private `_MTLDevice`) and the
full Metal object graph (`DtvMetalBuffer`, `DtvMetalTexture`, `DtvMetalSampler`,
`DtvMetalDepthStencilState`, `DtvMetalComputePipeline`, `DtvMetalRenderPipeline`,
`DtvMetalCommandQueue`, `DtvMetalCommandBuffer`, `DtvMetalRenderEncoder`,
`DtvMetalComputeEncoder`, `DtvMetalBlitEncoder`, `DtvMetalArgumentEncoder`,
`DtvMetalFunctionHandle`, `DtvMetalVisibleFunctionTable`).

- Declares conformance to both `MTLDeviceSPI` and `MTLDevice` at load / init time so tvOS 16.6's
  `MTLAddDevice` accepts the device.
- `DtvMetalCommandBuffer` declares `MTLCommandBuffer` at load time (`+[DtvMetalCommandBuffer load]`,
  `class_addProtocol`, in both builds), because `_MTLCommandBuffer` declares no protocol and
  MetalPerformanceShaders refuses a command buffer that does not conform
  (`-[MPSCommandBufferImageCache initWithCommandBuffer:]` answers nil; the macOS window server needs it, Q125).
- Loads `/usr/local/lib/libdtv-air.dylib` at run time via `dlopen` (never linked) and calls its
  `rwa_*` C contract (`air_metal.h`) for buffer/texture/sampler/depth-stencil allocation, AIR
  compilation, compute dispatch, render passes, blits, argument buffers, function constants, and
  fencing.
- Has **no** IOKit GPU user client or msm GEM fallback: if `libdtv-air.dylib` is absent or refuses
  to open a device, `DtvMetalDevice` still answers discovery queries and refuses buffer/pipeline
  creation with a `dtvmetal[<progname> <pid>]:` log line instead of crashing.
- Imports `IOSurface` drawables via `drawable.m` (`rwa_texture_from_surface` when exported by
  `libdtv-air.dylib`), falling back to CPU-copied textures with read-in / write-back synchronization
  when zero-copy import is unavailable (such as under QEMU `softpipe`).

## Heaps

`-[DtvMetalDevice newHeapWithDescriptor:]` makes `DtvMetalHeap` objects (the `MTLHeap`
conformance declared at load, as the buffer declares `MTLBuffer`; automatic type only -- a
placement heap is refused by name with the plug-in's log, and one deduplicated line per heap
made carries its size and storage mode). A heap here is accounting, not suballocation: every
resource made from it is an ordinary buffer or texture of the device -- its own Mesa
allocation, made by the device's own entry points -- and the heap accounts its size against
the descriptor's, refusing an allocation that does not fit what is left (nil, as Metal does)
and giving the space back when the resource is released. Resources made from a heap answer
`-heap` and `-heapOffset`; `-makeAliasable` stays a no-op and `-isAliasable` NO, because no
memory is ever shared. The heap answers the same storage mode, cache mode and hazard tracking
as its resources (shared, write-combined, untracked: what was asked for does not change what
was given), and the device's size-and-align methods answer what the heap accounts with. The
accounting arithmetic is pure C in `heap_account.h`, checked on the host by
`tests/heap_account_host.c` under ASan/UBSan; `tests/heap_probe.m`, built as `<dir>/heap-probe`
by `scripts/build-metal-macos.sh`, is the board-side test (a 4 MiB heap, three buffers written
and read back, `usedSize` checked, one freed and allocated again, a texture, an over-commit
refused). Textures are accounted with `ctrace.h`'s bytes-per-texel table, so a pixel format
outside it is refused from a heap by name.

## Files and licences

| File | Purpose | Licence |
| --- | --- | --- |
| `DtvMetalDevice.m` | Full Metal device and object graph (`DtvMetalDevice` and `DtvMetal*` classes). Ported from `oosexgang/hakios-xnu-kernel` (`components/metal/src/metal_driver.m`). | APSL-2.0 |
| `answers.h` | Which image hears yes to which GPU family (`dtvmetal_auto=N`): pure C, checked on the host by `tests/answers_host.c` and `tests/test_metal_answers.py`. | MIT |
| `drawable.h` | Public interface for the IOSurface-to-texture bridge. Ported from `oosexgang/hakios-xnu-kernel` (`userland/userland/src/board/drawable.h`). | APSL-2.0 |
| `drawable.m` | IOSurface metadata validation and `rwa_texture_from_surface` bridge. Ported from `oosexgang/hakios-xnu-kernel` (`userland/userland/src/drawable.m`). | APSL-2.0 |
| `gldrawable.h`, `gldrawable.m` | `DtvMetalGLDrawable`, what an OpenGL context attached to a window draws into (`-newGLDrawable`), behind `dtvgl=1`; without a surface client in the kernel it shows the frames of a layer-backed `NSOpenGLView` itself (`docs/research/2026-12-21-gl-drawable.md`). | MIT |
| `rw_null.metal` | Stand-in discard fragment shader embedded as `rw_null_air.h` at build time for `dtvmetal_generic=2`. Ported from `oosexgang/hakios-xnu-kernel` (`components/metal/src/rw_null.metal`). | APSL-2.0 |
| `rw_depth.metal` | Empty fragment shader embedded as `rw_depth_air.h` at build time, for a pipeline with no fragment function and no colour attachment (a shadow map). | MIT |
| `air_metal.h` | C ABI contract (`rwa_*`) with `libdtv-air.dylib`. Copied from `oosexgang/hakios-xnu-kernel` (`components/metal/tools/mesa/air/air_metal.h`). | MIT |
| `dtv_metal_probe.m` | `dtv-metal-probe`: toggles `MetalPluginName`/`MetalPluginClassName` on `IOAcceleratorES`, queries Metal discovery, and clears the properties. Adapted from `oosexgang/hakios-xnu-kernel` (`components/metal/src/metal_props.c`). | APSL-2.0 |
| `tests/float_probe.m` | `float-probe`: what the GPU answers for NaN, infinities, zeros and tiny numbers — one table of entries run in a compute kernel and in a fragment shader, each compiled with fast math and with safe math, in float and in half, plus target-conversion and blending read-backs (RGBA16Float, RG16Float, RGBA8Unorm; source-over and (One, Zero) over NaN- and infinity-cleared targets). Built as `<dir>/float-probe` by `scripts/build-metal-macos.sh`; `--source` prints its shader and exits before any Metal call. | MIT |
| `Info-macos.plist` | `DtvMetal.bundle` bundle metadata for the macOS 13.5 build (`NSPrincipalClass` = `DtvMetalDevice`, `CFBundleSupportedPlatforms` `MacOSX`, `LSMinimumSystemVersion` `13.0`). | MIT |
| `README.md` | This document. | MIT |

## Boot arguments

All HakiOS `metal_*` boot arguments are renamed to `dtvmetal_*` (read from `kern.bootargs`):

| Boot argument | Default | Meaning |
| --- | --- | --- |
| `dtvmetal_profile=N` | `30004` on tvOS, `10000` on macOS | Value returned by `-featureProfile` (`30004` = `MTLFeatureSet_tvOS_GPUFamily1_v4`; tvOS 16.6 aborts on HakiOS's `0`/`1`. macOS 13.5's `initLimits` accepts `6`–`9` and `10000`–`10002` only, so the macOS build answers `10000` = `MTLFeatureSet_macOS_GPUFamily1_v1`). |
| `dtvmetal_procs=a,b,...` | unset (all) | Comma-separated allowlist of process names (`getprogname()`) that receive a `DtvMetalDevice`; other processes get `nil`. |
| `dtvmetal_apple2=a,b,...` | unset (none) | Comma-separated list of process names told yes when they ask `-supportsFamily:` for `MTLGPUFamilyApple2`, and for `MTLGPUFamilyApple1`. The truthful answer stays no for everybody else (no tile shading, no extended-range formats). For a program whose use of the family is served: Apple's Chess needs it to choose Metal over OpenGL and to write a `BGRA8Unorm_sRGB` texture from a kernel. |
| `dtvmetal_auto=N` | `0` (off) | The answers follow the image that asks (`answers.h`), not the name of the program. A sum: `1` OpenGL's renderer hears yes to Apple1 to Apple5 (`dtvmetal_apple5=`); `2` ANGLE and WebCore hear yes to Mac2 (`dtvmetal_mac2=`); `4` Core Image's stitchable functions are described in every program (`dtvmetal_ci=`); `8` the applications of macOS itself hear yes to Apple1 and Apple2, and so does Metal's table of formats once they have (`dtvmetal_apple2=`); `16` every process gets a device, which is already so without `dtvmetal_procs=`: the bit does nothing by itself. A list that is on the boot line wins over its rule. One line per process says the first yes a rule gave. See [the note](../../../docs/research/2026-12-22-metal-answers-by-caller.md). |
| `dtvmetal_fc=1` | `0` (off) | Enables `_MTLFunctionInternal` specialization hooks so function constant values are registered with `rwa_constants_register`. |
| `dtvmetal_generic=0\|1\|2` | `2` | Controls CoreAnimation's generic uber shader (`fc_generic`): `0` refuses it, `1` compiles it, `2` substitutes `rw_null_fragment` (discard). |
| `dtvmetal_fetch=0` | on | CoreAnimation's fragment shaders are given `fc_framebuffer_fetch` true: those that blend by themselves, or whose image is what they draw over, return NaN or black without it. `0` leaves the constant as CoreAnimation gives it. |
| `dtvmetal_sync=1` | `0` (off) | Logs each draw before submission and calls `rwa_finish` after every draw. |
| `dtvmetal_fence=1` | `0` (off) | With `dtvmetal_async=1\|2\|3` and the kernel's queue of GPU jobs (`dtvgpu_queue=1`): a command buffer's run ends when its work is submitted, and a second thread waits for the GPU, writes the surfaces back, and then says "scheduled" and "completed". With `dtvmetal_async=2`, a `-commit` that waits lasts until the surface is written. At most 3 buffers of a queue are under way. Off, with one line that says why, when one of the two is missing, with an older `libdtv-air`, or with a trace. |
| `dtvmetal_wrapper=1\|2` | `0` (off) | `MTLCopyDeviceForRegistryID`, which CoreDisplay and VFX ask for the device of a display, answers this device in every process but WindowServer (`1`), in WindowServer too (`2`). Without it the answer is nil: once WindowServer has died, the login window's animated picture uses a freed manager and SecurityAgent dies every 15 s. One line per process says when it answers. |
| `dtvmetal_gpuout=1` | `0` (off) | With the kernel's half of `dtvgpu_import=1`: what is drawn into the copy of a surface goes back to the surface by a GPU job, not by the processor. The drawing itself stays in the copy, also for the surfaces `dtvgpu_import=1` alone would have drawn in place (`dtvgpu_import=2` still does). A surface the GPU cannot take (planes, rows of no multiple of 64 bytes, another size than the texture, memory that may be taken away), one the kernel refuses, and one whose copy failed once are written by the processor, with one line for each reason; so is, alone, a frame whose surface somebody else locked to write while the GPU copied it. |
| `dtvmetal_syncdisp=1` | `0` (off) | Read by `libdtv-air`: each compute dispatch is flushed and waited for, as before the command buffer's one `rwa_finish` spoke for the dispatches too. |
| `dtvmetal_gpucopy=0` | on | Read by `libdtv-air`: with `0` a texture is copied into another by the processor, as before, and not drawn into it by the GPU (`rwa_texture_copy`). |
| `dtvmetal_skip=pat[:N],...` | unset (none) | Comma-separated substrings of `vertex/fragment` pipeline names (with optional `:N` vertex-count threshold) whose draws are skipped. Unlike HakiOS (which defaulted to `uber_vertex:4` for an Adreno 830 hang), unset skips nothing. |
| `dtvmetal_tiny=pat[:N],...` | unset (none) | Same pattern syntax as `dtvmetal_skip=`, rendering matching draws with a 1x1 scissor. |
| `dtvmetal_bisect=S` | unset (off) | Starts timed pipeline-group bisection after `S` seconds of uptime (optionally reading label names from `/usr/local/share/dtv-metal/bisect.txt`). |
| `dtvmetal_bisect_names=a,b,...` | unset | Comma-separated pipeline label substrings defining bisection phases. |
| `dtvmetal_bisect_group=G` | `-1` (all) | Refines bisection within hash group `G`. |
| `dtvmetal_cache=1` | `0` (off) | The shaders compiled for the V3D are kept on the disk for the next boot (Mesa's disk cache, `tools/gpu/mesa-patches/0018`), in `com.darwintv.gpu` of the per-user cache directory: the user's own, mode 0700, 64 MB at most. An entry of another build, or altered, is compiled again. |
| `dtvmetal_stats=N` | `0` (off) | Two lines of per-second counters of what a frame costs, printed at the end of a command buffer's run every N seconds (1 to 60) while something is drawn; off costs one test of a static per counted place. See "Per-second counters" below. |

Notes on HakiOS's non-`metal_*` boot arguments:

- `gpu=1`: DarwinTV has no `HakiosGPU` IOKit client; kernel Metal discovery is gated by `dtvmetal=1`,
  and runtime GPU/software dispatch is governed by `/usr/local/lib/libdtv-air.dylib`.
- `rwa_software=`: read inside `libdtv-air.dylib` (outside `tools/gpu/metal/`), not by
  `DtvMetal.bundle`.

## Tracing compute dispatches

A compute kernel on the Pi 5's v3d can produce a different result from the same kernel on
softpipe -- the window server's wallpaper comes out black where softpipe draws it -- and the two
runs are compared from their logs, line by line. Three boot arguments. The `ctrace` lines are
`rw_print` lines, which reach the console on their own; the library's NIR (`dtvmetal_print_cs`)
goes to the process's `stderr`, and needs `dtvmetal_stderr=1` to reach the console at all.

| Boot argument | Meaning |
| --- | --- |
| `dtvmetal_ctrace=N` | Trace the first `N` compute dispatches of the process (`0` or absent: off, and off costs one compare per dispatch). Each traced dispatch prints `ctrace K: fn ...` with the kernel's name, label and geometry; `buf[i] length/offset/hash` and, for a buffer of at most 256 bytes, its first 64 bytes as words and as floats; `tex[i] WxHxD format F` and its level-0 slice-0 contents; `samplers at i,j`; then `rc`, the dispatch's own microseconds, and what each bound texture and buffer holds *afterwards*, `changed` or `unchanged`. `rwa_dispatch_buffers` waits for the GPU before it returns, so the "out" lines are the kernel's output. |
| `dtvmetal_ctrace_dump=1` | With `dtvmetal_ctrace`, also write each traced texture's level-0 slice-0 texels, tightly packed, to `/private/var/tmp/dtvmetal-ctrace/<pid>-<K>-t<i>-in.raw` and `...-out.raw` (only for images of at most 4 MiB). A file that cannot be written is said once and is never fatal. |
| `dtvmetal_print_cs=SUBSTR` | What the library hands the Gallium driver for one compute state (`RWA_PRINT_CS`, `air_metal.c`): the resource list and the NIR, for the kernels whose entry point contains `SUBSTR`, or for all of them with `1` or `*`. |

One dispatch's trace, in the order the lines are printed:

```
dtvmetal[WindowServer 102]: ctrace 1: fn KERNEL label - groups 15x1x1 size 16x1x1 threads 0x0x0
dtvmetal[WindowServer 102]: ctrace 1: tex[0] 240x135x1 format 125 type 2 levels 1 usage 1
dtvmetal[WindowServer 102]: ctrace 1: tex[0] in: 32400 texels, 32300 zero, c0 [0 .. 0.25] mean 0.000771605 nan 0 inf 0, c1 [0 .. 0.5] mean 0.00154321 nan 0 inf 0, c2 [0 .. 0.75] mean 0.00231481 nan 0 inf 0, c3 [0 .. 1] mean 0.00308642 nan 0 inf 0, hash dff8138492edc125
dtvmetal[WindowServer 102]: ctrace 1: rc 0 in 842 us
dtvmetal[WindowServer 102]: ctrace 1: tex[0] out: ... hash 8a1f... (changed)
```

(`threads` is `0x0x0` for `-dispatchThreadgroups:`, which counts groups; `KERNEL` and the numbers
above are placeholders in the shape of a run, not a captured one.) A channel with no finite value prints `[- .. -] mean -`
rather than a zero, since a NaN in a mean would hide the rest of the row.

`dtvmetal_print_cs=1` prints, per new compute state:

```
rwa: compute ir for a group of 4x4x1 (RWA_PRINT_CS): 1 resources
rwa:   resource 0: device-buffer index 0 read 1 write 1 name out type int
rwa: the NIR of ir follows
shader: MESA_SHADER_COMPUTE
...
rwa: end of the NIR of ir
```

The arithmetic behind the texture lines is `ctrace.h` in this directory, pure C so that it is
checked on the host (`tests/ctrace_host.c`, `tests/test_ctrace.py`) rather than only on a guest.
A traced dispatch reads its textures through `rwa_texture_read` and not `-[DtvMetalTexture
getBytes:...]`: the run holds the compiler library's context lock, which `-getBytes:` takes
again.

## Tracing draws

The window server's wallpaper is a photograph another process hands it in an IOSurface, and on the
Pi 5 the same binaries draw it on some boots and draw black on others. Three boot arguments trace
what each draw samples, into what, and whether the copy of a surface it sampled was stale. They
are off by default and, off, cost one compare per draw.

| Boot argument | Meaning |
| --- | --- |
| `dtvmetal_dtrace=1` | Trace every draw of the process to `/private/var/tmp/dtvmetal-dtrace/<pid>.log`, or `<pid>-2.log` and on when an earlier boot's process of the same pid left one. One block per draw: its pipeline label and its two function names, its target and that target's level and slice, the clear, the viewport, the scissor, the vertex and instance counts, each source's identity and what its sampled bands hold, and the first floats of the first four vertex and fragment buffers. After the command buffer's finish, one line per distinct colour target. |
| `dtvmetal_dtrace=2` | The same, and also each draw's target read **after that draw**. That finishes the GPU's work draw by draw, where the library submits a command buffer's draws together and waits for them once: **level 2 can change the picture**. Compare two boots at level 1; use level 2 to ask what one draw wrote. |
| `dtvmetal_dtrace_dump=1` | With either of the above, also write an image's full texels, tightly packed, the first time its sampled content is seen: `<pid>-<NNN>-<hash>-<W>x<H>-f<F>.raw`, for images of at least 200x100 texels and of at most 16 MiB, at most 60 files a process. An image whose sampled texels are all zero is not written. |
| `dtvmetal_dtrace_only=NAME,NAME` | Only the programs named are traced (`iconservicesagent`, `Finder`...), and `dtvmetal_dtrace_dump=1` then writes their small images too. Without it, every program is. |

The file, and the console. The console is a 115200 baud UART, so it gets one terse line per NEW
signature -- a draw it has not seen, a target whose sampled content changed -- and at most 300 of
them per process; the file gets every draw, in blocks of its own, each written with one `write(2)`
and fsynced at the end of a command buffer at most once a second, because the board's power is cut
at the end of a run. The file stops at 48 MiB, with one line saying `full`. A trace that cannot
write its file says so once and is never fatal.

One draw's block, in the file (`LABEL`, `NAMES`, the numbers and the hashes are placeholders in the
shape of a run, not a captured one):

```
[123.456] cb 7 draw 12 LABEL (VERTEX_FUNCTION/FRAGMENT_FUNCTION) -> target 3 s41 1920x1080 f80 level 0 slice 0 clear 0x0 (0 0 0 0) viewport 0,0 1920x1080 scissor 0,0 1920x1080 vertices 4 x 1
  src 0 tex 5 s77 1920x1080 f80: 61440 texels, 0 zero, 61440 lit, c0 [0.1 .. 1] mean 0.42 nan 0 inf 0, ..., hash 0123456789abcdef
  vbuf 0 +0: -0.5 -0.5 0.5 0.5 0 0 0 0
  fbuf 0 +0: 0 0 1 1 0 0 0 0 1 1 1 1
```

and, once the buffer's draws have finished and before their copies are written back to the
surfaces:

```
[123.789] cb 7 target 3 s41 1920x1080 f80: 61440 texels, 0 zero, 31000 lit, c0 [0 .. 1] mean 0.31 nan 0 inf 0, ..., hash fedcba9876543210
```

A pass that only cleared and a blit get one line each, and a draw that was skipped (an indirect
draw with no arguments, `dtvmetal_skip`, `dtvmetal_bisect`) or failed says which and why -- a draw
missing from a file that is otherwise complete would be worse than no file. The console's line for
a draw is the same draw in one line, with the means of each source's colour channels and the share
of its sampled texels that is not black:

```
dtvmetal[WindowServer 102]: dtrace cb 7 draw 12 LABEL -> 3 s41 1920x1080: 5 s77 1920x1080 f80 mean 0.42 0.38 0.3 1 lit 100%
```

**STALE.** On this kernel the plug-in cannot hand a surface's memory to the GPU, so a texture over
a surface is a copy of it (`-copyFromSurface:`), refreshed only when a draw asks for the texture
(`-mesaTexture`). A photograph that lands after the last draw that samples it leaves the copy
black, and the draw's own line then says "the copy is black", which is true and useless. So a
source that is a copy of a surface has the LIVE surface sampled on the same bands, and a hash that
differs from the copy's is a `STALE` line in the file and on the console:

```
  src 0 STALE: live 61440 texels, 0 zero, 61440 lit, ..., hash fedcba9876543210, copied 812 ms ago, seed 41 now 42
dtrace cb 7 draw 12 src 0 STALE s77: live mean 0.42 0.38 0.3 1 lit 100%, copied 812 ms ago, seed 41 now 42
```

The console says it once per surface and live content, the file at every draw. An RGBA16Float copy is
not checked under `dtvmetal_xrclamp=1`, which changes such a copy on purpose. Nor is a surface this process
draws into: its copy is the newer of the two until the command buffer writes it back.

Between draws, the last 32 surfaces of at least 200x100 pixels that were copied in are watched by a
timer of its own, every ten seconds: an entry whose live surface no longer hashes what its copy
does is reported once per change, on the console and in the file, and never twice for the same
change:

```
dtrace STALE s77 1920x1080 f80: live mean 0.42 0.38 0.3 1 lit 100%; the copy of tex 5, 43 s old, has mean 0 0 0 0 lit 0%
```

That timer takes the copies' own lock and nothing else: no context lock, no Mesa call, no texture
object, so it cannot delay a frame. A `STALE` line therefore answers the two questions a black
wallpaper leaves open: which draws sampled the photograph, and whether the copy they sampled was
what the surface held when they sampled it.

The arithmetic behind the lines is `ctrace.h` in this directory, pure C, checked on the host
(`tests/ctrace_host.c`, `tests/test_ctrace.py`): the bands an image is sampled in, the pixel
formats it decodes, the share of the sampled texels that is not black, and the table that says
whether a draw's signature has been printed. A traced draw reads textures through
`rwa_texture_read` and not `-[DtvMetalTexture getBytes:...]`, which would take the context lock
again.

## Per-second counters (`dtvmetal_stats=N`)

Two lines through `rw_print` at the end of a command buffer's run once at least N seconds (1 to 60) have passed since the last, so an idle desktop prints nothing and the first line after an idle time says the real elapsed time. The second line follows the first immediately; the first line does not change.
Off (absent, 0, out of range) nothing is counted and each counted place costs one test of a static; on, the counters are atomic because several threads may hash or copy, and no lock is added to a path that has none.
The first line's GPU figures are the totals since the process started.

```
stats 1.00 s: 14 buffers 212 draws 3 dispatches 1 blits | run 613 ms max 71 | gpu 96 jobs 402 ms, 1 csd 0.6 ms, 0 failed | in 12 copies 41.2 MB 88 ms | out 14 copies 110.9 MB 190 ms | hash 41 in 22 ms | compile 2 in 310 ms | draws a buffer 15.1
```

- `1.00 s` is the real time since the last line; `14 buffers 212 draws 3 dispatches 1 blits` are the command buffers run and the work items in them (a clear-only pass is neither a draw nor a dispatch).
- `run 613 ms max 71` is the runs' time summed and the longest single run, on the same clock as the slow-buffer line, from after the wait for the context lock; it includes the write-backs, which happen inside the run.
- `gpu 96 jobs 402 ms, 1 csd 0.6 ms, 0 failed` are the SUBMIT_CL and SUBMIT_CSD calls since the last line, the nanoseconds inside those kernel calls (the kernel is synchronous: that time is the GPU's, waiting included), and how many failed; `gpu -` when the library has no `rwa_gpu_stats` or the screen has no V3D.
- `in` / `out` are the `-copyFromSurface:` / `-writeBackToSurface` copies that really happened (a hash that matched copied nothing), with their bytes and their time; a copy's time excludes its hash, which counts itself in `hash 41 in 22 ms`.
- `compile 2 in 310 ms` are the pipelines made (render and compute) and their time from before the library call; a refused pipeline counts nothing.
- `draws a buffer 15.1` is draws per buffer (`-` when no buffer ran); ms truncate to one decimal with `.0` dropped, MB = 1,000,000 bytes, and the line is at most 400 characters.

A second line is printed right after the first, at most 400 characters like it:

```
stats+ draw 45 ms setup 20.1 ms finish 3 ms | textures 4 in 18.2 ms | away 900 ms max 120 | bo 12 new 33.1 MB 41 ms, 12 mapped 3 ms, 9 closed 1.2 ms, other 120 in 0.8 ms | variants 2 in 70.1 ms | import 3 draws 2 | cache 5 hits 2 misses
```

- `draw` is the time inside `MESA(render_draw, ...)`; `setup` is the rest of a draw's work in the plug-in, from the start of its item in the run to that call (it makes and refreshes textures, finds buffers); `finish` is the time inside the `rwa_finish` at the end of a run. The GPU's time is inside `draw` or `finish`, whichever submitted the job, and a shader v3d compiles at a draw because the state it was compiled for changed is inside `draw`.
- `textures` are the Mesa textures made and their time, counted at `-newTextureWithDescriptor:`, the one call every creation in this file goes through; that time is part of `setup` when the texture is made there, and falls outside a run otherwise.
- `away` is the time from one run's end (where `-dtvRunWork` releases the context lock) to the next run's start, summed, and the longest (`max`).
- `bo` are dtvdrm's kernel calls since the last line: the BOs created (count, bytes, time in the call), mapped into the process, closed, and every other kernel call together; a call counts whether it succeeded or failed, except the bytes of a create, which only a successful one has.
- `variants` are the config variants `libdtv-air` compiled inside a draw (`config_variant_for` in air_metal.c). `bo -` and `variants -` when there are no GPU figures, as the first line's `gpu -`.
- `import N draws M` counts the surfaces imported (`dtvgpu_import=1`: textures made over one) and the buffers that drew into one.
- `cache N hits M misses` is the disk cache's delta for the interval (`dtvmetal_cache=1`, or `RWA_SHADER_CACHE=1` on the Mac): shaders the disk gave and shaders compiled because it had none, read through `rwa_shader_cache_stats`; `cache -` when the library has no such function.

Not included: the wait for the context lock before a run, `-copyFromBuffer:` copies, and time spent outside these methods.
The arithmetic is `stats.h`, pure C and checked on the host (`tests/stats_host.c`, `tests/test_stats.py`); the GPU figures are `dtvdrm_get_stats` read through `rwa_gpu_stats`, which also carries the `bo` and `variants` totals.

## Changes from HakiOS for tvOS 16.6 and AppleTVOS SDK

1. **Class, bundle, error-domain, and log naming:** renamed `HakiosMetal*` classes and internal
   helpers to `DtvMetal*` / `dtv*`, `HakiosSpecialized_` to `DtvSpecialized_`, error domain to
   `@"DtvMetal"`, library path to `/usr/local/lib/libdtv-air.dylib`, bisect list path to
   `/usr/local/share/dtv-metal/bisect.txt`, and log prefix to `dtvmetal[<progname> <pid>]:`
   (written to `stderr`, plus `/dev/console` when `stderr` is not a TTY).
2. **`air_metal.h` contract include:** copied HakiOS's `air_metal.h` and `#include`d it directly in
   `DtvMetalDevice.m` and `drawable.h`, removing the hand-copied `struct rwa_*` duplicates and
   renaming `struct rw_stage_in` / `struct rw_linked_function` to `struct rwa_stage_in` /
   `struct rwa_linked_function`.
3. **tvOS 16.6 `-featureProfile` and protocol setup:** kept `DtvMetalDevice`'s default profile
   `30004` (`dtvmetal_profile=`) and added both `MTLDeviceSPI` and `MTLDevice` in `ensure_spi`.
4. **No `HakiosGPU` / msm GEM fallback:** removed `_gpu`, `gpu_param`, `known_chips`, `kMsm*` /
   `kDrmGemClose`, and `kHakiosSurface`. `DtvMetalBuffer` allocates exclusively through
   `rwa_buffer_create` and refuses with a clear log line if `libdtv-air.dylib` is unavailable.
   `-[DtvMetalDevice name]` returns `rwa_device_name(_mesa)` when loaded, or
   `"DarwinTV V3D (no GPU library)"`. `drawable.m` reads `IOSurface` geometry directly through
   `IOSurface.framework` instead of `kHakiosSurface`, and drops the Adreno-specific 64-byte pitch
   check.
5. **AppleTVOS SDK and `-Wall -Wextra -Werror` fixes:**
   - Guarded `<IOKit/IOKitLib.h>` with `#if __has_include(...)` and declared `io_object_t`,
     `io_registry_entry_t`, `io_service_t`, `kIOReturnSuccess`, `IOObjectRetain`,
     `IOObjectRelease`, and `IORegistryEntryGetRegistryEntryID` (adding
     `_IORegistryEntryGetRegistryEntryID` to the `IOKit.tbd` stub of the tvOS build, in DarwinTV's
     archive: the AppleTVOS SDK has no `IOKit.framework`).
   - Replaced `[MTLCommandQueueDescriptor alloc]` (marked tvOS 18.0+ in AppleTVOS SDK headers)
     with runtime lookup of `MTLCommandQueueDescriptorInternal` / `MTLCommandQueueDescriptor` so
     tvOS 16.6 does not fail dyld binding on a missing class symbol.
   - Replaced deprecated `[descriptor sampleCount]` with `[descriptor rasterSampleCount]`.
   - Typed `sid` as `MTLStageInputOutputDescriptor *` in `-pipelineForFunction:` so `attributes` /
     `layouts` resolve to the right Objective-C selector signatures.
   - Sequenced `++rw_times_` before `rw_times_ - 1` in `RW_AGAIN` (`-Wunsequenced`), silenced
     unused `_cmd` in `rw_tolerant_forward`, added missing forward method declarations on the
     private `_MTL*` and `DtvMetal*` interfaces, and replaced multi-char FourCC literals in
     `drawable.m` with a `DTV_FOURCC` macro.
   - Added `"DtvMetalBlitEncoder"` to `rw_make_tolerant()`'s class list.
   - Removed HakiOS's Adreno 830 default `"uber_vertex:4"` from `dtvmetal_skip=`.

## macOS 13.5 build

The same device and the same probe, built for macOS 13.5 (Q119: `WindowServer` waits 30 s for
a Metal device and aborts without one). The source is shared -- `TARGET_OS_OSX` switches the
answers that differ and nothing else changes for either platform:

```sh
bash scripts/build-metal-macos.sh --arch arm64    # build/gpu/metal-macos/
bash scripts/build-metal-macos.sh --arch arm64e   # build/gpu/metal-macos-arm64e/
```

`--arch` picks the Mach-O slice (`arm64` by default). Apple's `WindowServer` is arm64e -- on the
macOS 13.5 route as on macOS 27.2.1, and dyld loads no arm64 image in an arm64e process -- so the
bundle a `WindowServer` loads is the `arm64e` one, compiled and linked with
`-mcpu=cortex-a76+pauth` like `libdtv-air.dylib` (`scripts/build-mesa.sh --macos-guest`).

Outputs, in `<dir>` = `build/gpu/metal-macos` for `arm64` and `build/gpu/metal-macos-arm64e` for
`arm64e`:

- `<dir>/DtvMetal.bundle/Contents/MacOS/DtvMetal` (ad-hoc signed `MH_BUNDLE`)
- `<dir>/DtvMetal.bundle/Contents/Info.plist` (from `tools/gpu/metal/Info-macos.plist`:
  `CFBundleExecutable` `DtvMetal`, `NSPrincipalClass` `DtvMetalDevice`, `CFBundleSupportedPlatforms`
  `MacOSX`, `LSMinimumSystemVersion` `13.0`)
- `<dir>/rw_null_air.h` (Metal 3.0 / macOS 13.0 AIR, embedded in the device; the AIR does not
  depend on the architecture and is rebuilt in each tree)
- `<dir>/dtv-metal-probe` (ad-hoc signed `MH_EXECUTE`)

It builds with `xcrun --sdk macosx` and `-target <arch>-apple-macos13.0` (`<arch>` = `arm64` or
`arm64e`), with `-Wall -Wextra -Werror` and no exception: the macOS SDK ships IOKit.framework and Metal.tbd
complete, so no `.tbd` stub is generated. `rw_null.metal` is compiled with
`-std=metal3.0 -mmacosx-version-min=13.0` and embedded in the device as `<dir>/rw_null_air.h`. On
Xcode 26/27, where `Metal.xctoolchain` is mounted from a cryptex, the script invokes the `metal`
binary beside `xcrun --sdk macosx -f metallib` when it is there, because
`XcodeDefault.xctoolchain/usr/bin/metal` is a shim that can fail to find it.

What macOS asks that tvOS does not:

| Answer | Where it is | Why |
| --- | --- | --- |
| `-featureProfile` returns `10000` (`macOS_GPUFamily1_v1`) | `-featureProfile`, under `#if TARGET_OS_OSX` | macOS 13.5's `-[_MTLDevice initLimits]` accepts `6`, `7`, `8`, `9` and `10000`–`10002` only and aborts on anything else; the tvOS default `30004` would kill `WindowServer` at discovery. `dtvmetal_profile=N` still overrides it. |
| `-_setAcceleratorService:` | stores the service, retaining it and releasing the previous one, on the same ivar `-initWithAcceleratorPort:` keeps | Metal sends it to the device it built from this bundle, after the initialiser and before `MTLAddDevice`. tvOS never sends it, where the port from the initialiser is all there is. |
| `-acceleratorPort` | answers that stored service | `_MTLDevice`'s own answers `0`, which reads as "no accelerator", and SkyLight matches a display's accelerator by that answer: the device has to name the service it was created for. |

Both SPI methods are declared in `DtvMetalDevice`'s own interface: there is no private header to
import, and copying one in would pin Apple's own ivar offsets.

`libdtv-air.dylib` is not built here and is absent on the macOS root. The device is still accepted
at discovery and answers what `MTLAddDevice` asks it (`registryID`, `initLimits`,
`argumentBuffersSupport`, `maxBufferLength`); it refuses buffers and pipelines with a
`dtvmetal[<progname> <pid>]:` line and never crashes.

On the root the bundle goes at `/System/Library/Extensions/DtvMetal.bundle`, and its files must
carry `SF_RESTRICTED`: our kernel's rootless policy (ADR 0017) trusts only files that do. The macOS
`dtv-metal-probe` matches the `IOAccelerator` service macOS's Metal matches (`IOAcceleratorES` on
tvOS) and reads the plug-in names back instead of setting them, because the kernel publishes them.

## Running `dtv-metal-probe`

Every line starts with `dtv-metal-probe:` (stdout is line-buffered; stderr is unbuffered):

- Exits `2` if no `IOAcceleratorES` service is published in IORegistry.
- Otherwise sets `MetalPluginName=DtvMetal` and `MetalPluginClassName=DtvMetalDevice`, calls
  `MTLCreateSystemDefaultDevice()` and `MTLCopyAllDevices()`, clears both properties, and exits
  `0` if `DtvMetalDevice` was returned (`1` otherwise).
