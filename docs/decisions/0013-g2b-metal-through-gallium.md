# ADR 0013 — Gate G2b: a Metal device of ours through Gallium, on HakiOS's first generation

- **Status:** accepted (2026-12-08, 07:20: the author's "Enchaîne" to step 2, with this record
  named as accepted by it)
- **Date:** 2026-12-08
- **Deciders:** the author; written by the agent that took gate 2

## Context

G2a was passed on 2026-12-08 in the first session of gate 2: on the Pi 5, Mesa's gallium `v3d`
driver clears the HDMI frame through `DtvV3D`, the driver of the GPU in our kernel (patches 0069
and 0070). G2b asks more: CoreAnimation of tvOS 16.6 draws the interface through a Metal device
of ours over Mesa. ADR 0012 left the front end to be chosen here, between the two designs of
[the study](../research/2026-12-06-gpu-through-mesa.md), section 9: Gallium, as HakiOS's first
generation does it, or Vulkan, as UniXNU does it with `metal2vulkan`.

What the Metal of tvOS 16.6 asks, read on 2026-12-08 in the dyld cache of the IPSW
(`Metal.framework`, version 306.6.6; offsets from the image):

- `+0xfa3d8` takes every service matching `IOServiceMatching("IOAcceleratorES")`. For each, it
  asks `+0xfa2a8` for a class, makes `[[class alloc] initWithAcceleratorPort:service]`, and hands
  the object to `MTLAddDevice`.
- `+0xfa2a8` reads the property `MetalPluginName` of the service (a string), opens with `NSBundle
  bundleWithPath:` the path built from it and `.bundle`, then takes the class named by
  `MetalPluginClassName` (`classNamed:`), or else the principal class of the bundle, and keeps it
  only if `isSubclassOfClass:` a class of Metal answers yes.
- `MTLAddDevice` (`+0xa0c2c`) asserts two `conformsToProtocol:`, then calls `initLimits` and
  `initFeatureQueries`; an assertion that fails stops the process.

This is the path HakiOS measured on Metal 306.6.4 (Darwin 16) and wrote in the header of its
`metal_driver.m`: a subclass of `_MTLDevice`, the private protocol `MTLDeviceSPI` added at run
time, four methods that `MTLAddDevice` needs, and the service of the kernel that names the
bundle. tvOS 16.6 ships `AGXMetalA8.bundle`, the driver of the Apple TV's own GPU, which needs
Apple's kext and hardware: it is never named on this board.

## Decision

1. **The Gallium road.** The Metal device compiles and dispatches through a library built from
   Mesa, over the gallium driver we already run on the board (`v3d`). The Vulkan road stays the
   fallback if Mesa's NIR compiler for `v3d` cannot take the shaders of CoreAnimation; its
   runtime `metal2vulkan` (GPL-2.0+ or LGPL-3.0+) still never enters this repository.
2. **Four pieces, each with its licence (ADR 0012, point 5).**
   - The kernel: a service `IOAcceleratorES` that publishes `MetalPluginName` and
     `MetalPluginClassName`, only with a boot argument (`dtvmetal=1`): the conditions Metal puts
     on a device are assertions, and a daemon that aborts on them is started again by `launchd`,
     in a loop. A patch of ours, ported from HakiOS's `MiniIOMobileFramebuffer.cpp`
     (APSL-2.0, like the kernel).
   - The Metal device: HakiOS's first generation (`components/metal/src/metal_driver.m`,
     APSL-2.0), as a component apart in `tools/gpu/metal/` under its licence and notice, our
     changes published under it. Its buffers become buffer objects of `DtvV3D` (the contract
     `dtv_v3d_abi.h`), in place of the requests shaped for `msm`.
   - The compiler and the dispatcher: HakiOS's front end from AIR to NIR and its `air_metal.c`
     (MIT), ported to our Mesa (`bad94c39`) with their notice, behind their contract
     `air_metal.h`.
   - The bundle and the programs that test it, ours, put on the root by `tools/tvosroot`.
3. **QEMU first, then the board** (ADR 0004). The library runs on `softpipe` under QEMU, which
   has no GPU, and on `v3d` on the Pi 5. The steps:
   1. Under QEMU, discovery: with `dtvmetal=1` and a device that answers what `MTLAddDevice`
      asks, `MTLCreateSystemDefaultDevice()` returns our device in a test program.
   2. Under QEMU, a test program draws a triangle into an `IOSurface` through Metal and
      `softpipe`.
   3. Under QEMU, `backboardd` composes through Metal.
   4. On the Pi 5, the same through `v3d`: CoreAnimation draws the interface through the GPU
      (G2b).
4. **What is measured before it is trusted:** every method `MTLAddDevice` and CoreAnimation call
   on the device, logged by the device itself, as HakiOS's stub device does; the shaders of
   QuartzCore's Metal libraries through the front end, counted as HakiOS counts its corpus.

## Consequences

- Gate 2 has five sessions left of six. If no step of point 3 is passed by the end of the
  fourth session of gate 2, the work stops with the state written, as ADR 0012 says.
- The repository holds one directory under APSL-2.0 (`tools/gpu/metal/`) beside its MIT code,
  as ADR 0012 allows; `NOTICE`-style credit to HakiOS goes with it.
- Nothing of this touches activation or FairPlay: what CoreAnimation draws is whatever the
  processes already draw by the processor.
- The patches of Mesa grow (AIR front end, the library); they keep the trailer `Generated-by:
  LLM` and are not sent upstream.

## Alternatives considered

- **The Vulkan road (`v3dv`, AIR to SPIR-V):** its runtime is GPL or LGPL and cannot enter the
  repository; nobody has run it on Darwin 16. Kept as the fallback of point 1.
- **A Metal device written from nothing:** HakiOS measured the same version of Metal to within
  two minor versions; writing its 9,000 lines again would spend the budget of the gate.
- **CoreAnimation's software renderer for good:** that is gate 1; G2b exists to leave it.
