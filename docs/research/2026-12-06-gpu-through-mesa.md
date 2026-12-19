---
title: The GPU of the Pi 5 through Mesa, what exists elsewhere, what the tree says and what nobody has
date: 2026-12-06
kind: research
sources: the local clones under third_party/refs (make refs) at the commits of the survey of 2026-12-06 (HakiOS e72c3ed, UniXNU f383c9f, ios-sweet 45263be); the GitHub API for the histories and the licences, 2026-12-06; Mesa and Linux read in their upstream trees on 2026-12-06; the firmware device tree pinned in docs/facts.md (raspberrypi/firmware d38af811), decompiled again; the documents of this repository
confidence: A for every quoted line, size and licence read in a clone, a file header or the API; B for what the authors report of their own results and for the press reports; C for the comparisons of speed and every statement marked "not tried"
---

# The GPU of the Pi 5 through Mesa

Written on 2026-12-06, after the author had closed the work, and before he resumed it behind two
gates ([ADR 0012](../decisions/0012-resume-behind-two-gates.md)).
The question it answers: can Apple's own userland be drawn by the GPU of the Pi 5, and what is
missing for that.
Method: the graphics code of the three reference projects was measured in the local clones
(lines, files, headers, licences), their documents were read, the driver of Mesa and the driver
of Linux for this GPU were read upstream, and the node of the GPU was decompiled from the
firmware tree.
Nothing was built, run or measured on a board.

## 1. Summary

- Apple's userland draws without any GPU driver: CoreAnimation has a software renderer, with
  blur. ios-sweet runs the home screen of iOS on it, at "roughly 20–30 fps" by its account;
  HakiOS measured 14 to 29 frames a second on Darwin 26.
- Metal on a GPU that is not Apple's has been built on Mesa, twice: HakiOS through Mesa's
  generic interface (Gallium), at 60 to 82 frames a second on Darwin 27; UniXNU through Vulkan,
  with `metal2vulkan` and Turnip.
- Mesa has the GPU of the Pi 5 twice: a GLES 3.1 driver and a Vulkan 1.3 driver, both under a
  permissive licence, both conformant for V3D 7.1.
- HakiOS's first generation was written for Darwin 16, the generation of tvOS 16.6, and asks its
  work of Mesa through a written contract, so its hardware dependence is Mesa's driver and the
  shape of the kernel requests.
- What nobody has: the kernel-side driver of this GPU on XNU, Mesa's dispatches on it, a Metal
  device that tvOS 16.6 accepts, and any measurement of the GPU on our boot path.
- The firmware tree describes the GPU: three register blocks, SPI 250 and 249, its power domain
  and its reset in the PM block, its clock from the firmware of the card, which the network
  boot of the bench does not load.
- The GPU is fast enough to compose an interface and weaker than the GPUs of the phones where
  all of this runs.

## 2. Without a GPU

- ios-sweet, `README.md:32`: "**No GPU.** Everything is drawn by the CPU at roughly 20–30 fps.
  The two Cortex-A76 cores are not used yet."
- Its plan, `NOTES.md` ("GUI PLAN, decided 2026-10-16"): "CPU rendering + kernel
  IOMobileFramebuffer". Its reading of QuartzCore names the renderers: `sw_new_context`
  (`CA::OGL::SWContext`, "full CPU renderer incl. blur, images, IOSurface-backed surfaces"),
  `gles_new_context`, `metal_new_context`, `new_null_context`. Its patch 0046 is a built-in
  IOSurface (`IOCoreSurfaceRoot`) and IOMobileFramebuffer (`AppleCLCD` on `/arm-io/disp0`).
- HakiOS on Darwin 26 with `gpu=0`, `Documentation/darwin26-boot.md:174`: "page swipes 14-29
  frames a second, Search and opening Settings 10-17, a list flung up to 43".
- HakiOS on Darwin 27, `Documentation/metal-plugin.md`: "iOS 27 has no OpenGL renderer left, and
  its software renderer leaves these effects out" (Liquid Glass, CASDF shapes, the clock of the
  lock screen).
- Our side: no IOSurface, no IOMobileFramebuffer; the console of the kernel draws in the
  framebuffer of the bootloader with no patch (`docs/facts.md`). The kernelcache of tvOS 16.6
  holds `IOSurface 336.60.1` and `IOMobileGraphicsFamily 343.0.0`, and no `IOGPUFamily`
  (`docs/facts.md`, "What it holds").

## 3. HakiOS: Metal on the Adreno through Mesa

Clone `e72c3ed` (2026-12-03), branch `common`.

### What runs, by its account (confidence B)

Darwin 27.2 on a Snapdragon 780G (the Adreno 642L of "redwood"), panel at 120 Hz,
`gpu=1 metal=1`, four boots of 240 to 300 s with no crash of backboardd
(`Documentation/metal-plugin.md`):

| Scene | Frames a second | Within 18 ms | GPU time a frame |
|---|---|---|---|
| The lock screen, its clock and its glass | 60 | | |
| The home screen's pages swiped | 66–70 | 87–89 % | 10.1–10.6 ms |
| The settings list flung under the search field | 80–82 | 95–97 % | 9.7–10.1 ms |
| An app opening or closing | 12–20 | | up to 0.5 s |

"Only the window server is shown the device"; `metal_all=1` shows it to every process.

### The pieces, measured in the clone (confidence A)

| Piece | Where | Size | Licence |
|---|---|---|---|
| GPU service of the kernel | `drivers/iokit/BoardGPU.cpp`, `drivers/board/adreno.c` | 2,240 and 4,609 lines | APSL-2.0 (the kernel tree) |
| The Metal device of Darwin 16 and 26, first generation | `components/metal/src/` (`metal_driver.m` 377 KB, `metal_dev.m`, `metal_caps.m`, `metal_stubdev.m`, `metal_props.c`, `metal_plugin.plist`, tests) | 10 files | APSL-2.0: `NOTICE.md` says "the Metal device and its compiler's tests … keeps HakiOS's"; no file carries an SPDX line |
| AIR to NIR, the front end of the first generation | `components/metal/tools/mesa/air/` | 38,578 lines in 17 files | MIT (SPDX in 16 files) |
| The contract between the Metal device and Mesa | `components/metal/tools/mesa/air/air_metal.h` (the `rwa_*` functions) | 1,508 lines | MIT |
| The DRM shim of Darwin | `components/metal/tools/mesa/darwin-drm/darwin_drm.c` | 246 lines | none declared |
| `hakios-metal`, the driver and the plug-in of Darwin 27 | `components/metal/plugin/` (`src` 15,770 lines, `plugin` 14,386, `include` 8,322, `tools/mesa` 22,004, tests 72,970) | | MIT (`LICENSE`, SPDX in part) |
| The patches of Mesa | `air-frontend.patch`, `air-ir3.patch`, `air-metal.patch`, `freedreno-darwin.patch` | | |

The survey of the morning ([the comparable projects](2026-12-06-comparable-projects.md)) recorded
the Metal plug-in as MIT: that is true of `components/metal/plugin/` alone.

### The first generation, the one of Darwin 16

`Documentation/metal-glass.md`: "Metal device plug-in (`_MTLDevice` subclass, buffers, textures,
render/compute, depth/stencil, argument buffers), `components/metal/src/metal_driver.m`: written
and measured against Darwin 16 and 26's Metal; not packaged for Darwin 27". Its compiler:
"AIR → NIR → ir3 compiler (Mesa frontend): 321/321 entry points of the Darwin 16 corpus compile;
255 numerically identical to LLVM; 30 ran on an Adreno". In the document of the GPU speed:
"16.5 reached 100–118 frames a second".

How it is built, from the header of `metal_driver.m`:

- Metal finds a driver of ours by a name published on the accelerator service:
  `MetalPluginName` and `MetalPluginClassName` on `IOAcceleratorES`, in
  `MiniIOMobileFramebuffer.cpp`. "On Darwin 16.5 that was the only thing keeping Metal from
  finding a driver of ours."
- The device class is declared in source as a subclass of `_MTLDevice`; `<MTLDeviceSPI>` is
  added at run time by `class_addProtocol`, "the protocol is private and requires 337 instance
  methods". `MTLAddDevice` asserts the two conformances and four methods.
- A Metal buffer is an allocation of the kernel's GPU service, made the way the DRM shim makes
  one: msm-shaped requests through `IOConnectCallStructMethod`.
- The compiling and the dispatching are asked of a library built from Mesa
  (`/hakios/lib/libhakios-air.dylib`) through `air_metal.h`: "Ordering is Metal's, not
  Gallium's: an encoder RECORDS its dispatches and the command buffer runs them when it is
  committed."
- A count in `metal_driver.m`: 30 `pipe_`, 16 "Gallium", 5 `IOConnectCall`.

So its hardware dependence is in three places: the Gallium driver and the compiler of Mesa
(`freedreno` and `ir3` on their phones), the msm shape of the kernel requests, and the service
of the kernel with the bring-up of the Adreno ("The driver's tables are the A635's").

### History (confidence A)

The repository was created on 2026-10-22. Thirty-seven commits touch `components/metal/` from
2026-11-16 to 2026-12-03, under two author names; the first generation was developed before, on
other branches (`Documentation/migrating.md`).

## 4. UniXNU and metal2vulkan: Metal on Vulkan

- `UniXNU/AdrenoMetal`, its README: "Metal frontend through `UniXNU/metal2vulkan` and Turnip",
  the fork of `steelbrain/metal2vulkan`. Its `LICENSE` is MIT; `bridge/licenses/metal2vulkan/`
  carries the texts of GPL-2.0 and GPL-3.0.
- `steelbrain/metal2vulkan`: Rust, created 2026-07-22, "Beta", "runs Metal shaders and Metal
  programs on Vulkan. It reads Metal AIR (a metallib, or AIR bitcode) and compiles it into
  Vulkan pipelines, and it offers the Metal API itself on top of a Vulkan device." Licence:
  GPL-2.0-or-later OR LGPL-3.0-or-later.
- UniXNU's catalogue (`docs/drivers/repositories.md`) names a dozen community pairs
  `NativeMetal` and `NativeAdreno`, one for "QEMU virt" among them.

## 5. Mesa for the GPU of the Pi 5 (confidence A, the conformance B)

- `docs/drivers/v3d.rst`: "a conformant GLES3.1 driver" (`v3d`) and "a Vulkan graphics driver
  called V3DV", developed on V3D 4.2 (the Pi 4) and 7.1 (the Pi 5); both "communicate directly
  with the V3D kernel DRM driver for scheduling GPU commands".
- `src/gallium/drivers/v3d/v3d_screen.c`: a permissive header (Broadcom 2014–2017);
  `essl_feature_level = 310`, `glsl_feature_level = 330`; compute where the hardware has the
  compute unit (`caps->compute = screen->has_csd`, three grid dimensions, `max_compute_units =
  1`); indirect draws and framebuffer fetch; no tessellation stage.
- `src/broadcom/vulkan/v3dv_device.c`: a permissive header (Raspberry Pi Ltd 2019);
  `V3DV_API_VERSION VK_MAKE_VERSION(1, 3, …)`; geometry shaders on, tessellation off,
  `multiDrawIndirect` off.
- The conformance of v3dv to Vulkan 1.3 on the Pi 4 and the Pi 5 was announced with Mesa 24.3,
  in December 2024 (Phoronix).

## 6. The driver of Linux (confidence A)

`drivers/gpu/drm/v3d/v3d_drv.c`: `SPDX-License-Identifier: GPL-2.0+`, "Copyright (C) 2014-2018
Broadcom", "This driver supports the Broadcom V3D 4.2 and 7.1 GPUs".
It owns what no user space can do: an MMU of the GPU (a scratch page is allocated for it), the
clock (optional in the code), the suspend and resume of the hardware.
It is read for the behaviour of the hardware and never copied.

## 7. The GPU in the firmware tree (confidence A for what the tree says)

Decompiled again on 2026-12-06 from the pinned blob (`build/bcm2712-rpi-5-b.dtb`).

| Property | Value |
|---|---|
| Node | `/axi/gpu@1002000000`, `compatible = "brcm,2712-v3d"`, `status = "disabled"` |
| `reg` | `hub` `0x10_02000000` (0x4000), `core0` `0x10_02008000` (0x6000), `sms` `0x10_02030800` (0x700) |
| `interrupts` | `<0 250 4>` and `<0 249 4>`: GIC SPI 250 and 249, level, INTIDs 282 and 281 |
| `power-domains`, `resets` | `<1>` and `<0>` of the node `watchdog@7d200000` (`brcm,bcm2712-pm`, `reg = <0x7d200000 0x604>`): the PM block |
| `clocks` | `<5>` of `firmware_clocks` (`raspberrypi,firmware-clocks`), `clock-names = "v3d"`: a clock of the firmware, asked over the mailbox `0x7c013880` (`brcm,bcm2835-mbox`, SPI 33) |
| IOMMU | `iommu@5100` (`brcm,bcm2712-iommu`), `reg = <0x10 0x5100 0x00 0x80>`, `aperture-size = <0x01 0x00>`: 4 GiB |

The numbers of the trees are read on the board before a driver trusts them: the console taught
it (Q54).
On the bench the EEPROM bootloader starts the kernel itself and `start4.elf` is never loaded
(`docs/facts.md`), so nothing answers the mailbox today, and the clock the GPU gets is not known
(Q56).

## 8. How fast that GPU is (confidence C: other people's benchmarks, none under our stack)

- Phoronix, GLMark2 at 1920×1080: "the Raspberry Pi 5 was at 4.3x the performance of the
  Raspberry Pi 4"; YQuake2 at 1920×1080 with MSAA: "over a 230 FPS average".
- For an interface: a frame of 1080p is 2.07 million pixels; composing a dozen layers with a
  blur is far below a game at 230 frames a second.
- Against the phones: a forum post gives 76.8 GFLOPS at 800 MHz for VideoCore VII and a
  comparison site about 192 for the Adreno 618 of ios-sweet's phone; HakiOS measures on an
  Adreno 642L. The GPU of the Pi 5 is the weakest of the three, by several times.

## 9. The two designs, side by side

| | Through Gallium (HakiOS) | Through Vulkan (UniXNU) |
|---|---|---|
| What runs in Apple's processes | the Metal device of Darwin 16 (APSL-2.0), or one written again from its measurements | the bridge `AdrenoMetal` (MIT) and the runtime of `metal2vulkan` (GPL or LGPL) |
| The shaders | AIR to NIR (MIT), then the compiler of Mesa for the GPU | AIR to SPIR-V, then the compiler of the Vulkan driver |
| The back end | `v3d` | `v3dv` |
| The kernel side | a service that answers the requests the Mesa driver sends | the same |
| Measured on Darwin 16 | by its authors, on iOS 16.5 | no: the bridge carries "the iOS 17 guard" |

## 10. What nobody has, and the first tests

1. Whether the GPU answers at the clock the bootloader leaves (Q56).
2. Whether its two interrupts are where the tree puts them (Q57).
3. Whether a device reaches the RAM at its physical address through the IOMMU (Q58).
4. A driver of the GPU in our kernel: the registers of the hub, the MMU, the submission of a
   job, its end by interrupt; the numbers come from the tree, the behaviour from the driver of
   Linux, the register names from the headers of Mesa.
5. Mesa built for Darwin with `v3d` or `v3dv`, and its requests carried to that driver.
6. A Metal device that the Metal of tvOS 16.6 takes: not tried by anyone. The kernelcache of
   `AppleTV5,3` has no `IOGPUFamily`, where HakiOS's first generation finds the class
   `_MTLDevice`.
7. The Metal libraries of tvOS 16.6 through the front end, as HakiOS sweeps them.

The order and the exit gates are [ADR 0012](../decisions/0012-resume-behind-two-gates.md).

## Sources

- `oosexgang/hakios-xnu-kernel` at `e72c3ed`: `README.md`, `NOTICE.md`,
  `Documentation/metal-plugin.md`, `Documentation/metal-glass.md`,
  `Documentation/darwin26-boot.md`, `components/metal/docs/air-report.md`,
  `components/metal/src/metal_driver.m`, `components/metal/tools/mesa/air/air_metal.h`.
- `UniXNU/UniXNU` at `f383c9f`: `docs/drivers/repositories.md`, `docs/drivers/overview.md`.
- `UniXNU/AdrenoMetal`, `steelbrain/metal2vulkan`, `UniXNU/metal2vulkan`: the GitHub API and the
  READMEs, 2026-12-06.
- `dipa-studio/ios-sweet` at `45263be`: `README.md`, `NOTES.md`.
- Mesa: `docs/drivers/v3d.rst`, `src/gallium/drivers/v3d/v3d_screen.c`,
  `src/broadcom/vulkan/v3dv_device.c`, read on `main` on 2026-12-06.
- Linux: `drivers/gpu/drm/v3d/v3d_drv.c`, read on `master` on 2026-12-06.
- Phoronix, "Raspberry Pi 5 Graphics": <https://www.phoronix.com/review/raspberry-pi-5-graphics/2>;
  "Mesa 24.3 V3DV Vulkan 1.3": <https://www.phoronix.com/news/Mesa-24.3-V3DV-Vulkan-1.3>.
- The firmware tree: [docs/facts.md](../facts.md), "Firmware base DTB".
