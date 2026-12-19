# State of the art: macOS's WindowServer on hardware Apple did not make (2026-12-11)

Read on 2026-12-11, before mission M6 (WindowServer to a picture), to know what other projects
learned before we spend boots on it. Every claim below is **the project's own**, read in its README,
docs or posts; none was reproduced here, and no source file of theirs was read unless the section
says so. Several of them relax security in ways this repository forbids (AMFI or Sandbox made
permissive or stood in for, SIP off, the FIPS hash check bypassed): those parts are listed so that
they are recognised and not copied.

## Resume

Every finding below is also a record of [the database](prior-art.yaml) (`PA-NNN`: topic, source,
status, whether it holds on 13.5, use, mission step); the decision taken from it is
[ADR 0018](../decisions/0018-windowserver-display-through-apple-graphics-families.md).

- **Every project that shows WindowServer on arm64 gives macOS a real Metal device**: an accelerator
  service that names a Metal plug-in (`MetalPluginName`) and a plug-in bundle. None of them has a CPU
  fallback inside macOS; the one CPU path (xnulinux) is itself a Metal device. iOS differs: SpringBoard
  draws without Metal, which is why iOS-on-QEMU projects show a picture early.
- **We already have such a device**: ADR 0013, gate G2b (2026-12-08), `tools/gpu/metal/`
  (`DtvMetalDevice.m`, HakiOS's lineage), AIR to NIR (`tools/gpu/air`), Mesa's gallium `v3d` on the
  board and `softpipe` under QEMU, behind the kernel's `IOAcceleratorES` (`DtvAccelerator.cpp`,
  `dtvmetal=1`). It was built for tvOS. What macOS 13.5 needs is an adaptation, not a new device
  (see "What follows for the mission").
- **Most projects keep Apple's kernel** (Snapintosh, Project Malum, Anathema) under a monitor or a
  loader of their own; this repository builds its own XNU (`docs/research/2026-12-11-two-kernel-roads.md`).
- **The one wall another project hit at the exact step ahead of us:** Anathema's Intel port found that
  WindowServer stalls because `IOAcceleratorFamily2` opens the display pipe to a second client only if
  it holds an entitlement, which nobody held without a real AMFI. Our static AMFI reads the real
  entitlements of the signatures and the recipe keeps them: this is to be checked, not shimmed.

## The sources

### Snapintosh — macOS 27 on a Snapdragon X2 Elite laptop

[github.com/Snapintosh/Snapintosh](https://github.com/Snapintosh/Snapintosh) (MIT; read: README,
`docs/ARCHITECTURE.md`, `docs/STATUS.md`, `docs/KERNEL-PATCHES.md`, `docs/BOOT-CHAIN.md`).

- Apple's own J700/T8140 kernelcache, unmodified by default, under an EL2 monitor (`q1n1`, a fork of
  m1n1) that stands in for SPTM/TXM, emulates AIC, ANS2, DART and the GPU ring, and keeps the guest's
  pointer-authentication keys. States: "Boots to the desktop with GPU acceleration" (launchd,
  WindowServer, loginwindow; 46 to 60 presents a second).
- Display: `AdrenoDisplay`, "an IOMobileFramebuffer for the internal 2880x1800 eDP panel"; a codeless
  `SnapintoshBootFramebuffer` for early boot.
- GPU: `AdrenoX2`, "an IOGPUFamily accelerator", whose personality carries `MetalPluginName`;
  `AdrenoMetal.bundle`; shaders from AIR to Mesa's ir3 (`air2ir3`). States: "There is no software, CPU
  or paravirtual rendering path."
- Useful details: boot-arg `-vm_compressor_wk_sw` (software WKdm where an Apple compression instruction
  is missing); AMX hidden in `commpage_populate`; a zero root `clock-frequency` panics in
  `_enable_timebase_event_stream`.
- Security: signing policy declared out of scope; SIP, Sandbox, FIPS, audit not described.
- **For us:** the architecture to copy on the board (an `IOGPUFamily` accelerator plus a plug-in, an
  `IOMobileFramebuffer` for the panel); their AIR-to-Mesa compiler is the same idea as ours.

**Its source, read on 2026-12-11** ([SnapMetal](https://github.com/Snapintosh/SnapMetal) `8fe64cb`,
[SnapAdreno](https://github.com/Snapintosh/SnapAdreno) `a2d43d0`, both MIT, dated October 2026;
`AdrenoMetal/AdrenoMTLDevice.{h,m}`, `AdrenoMetal/Info.plist`, `Info.plist` of the kext,
`src/AdrenoDisplay.h`, `src/AdrenoX2/objects.cpp`). Their notes give Metal and SkyLight offsets of macOS
27 (26A428) and mark some findings "PROVEN"; they are to be re-read on 13.5, not assumed.

- **How macOS's Metal loads a plug-in** (comment at the top of `AdrenoMTLDevice.m`): `MTLRegisterDevices`
  → `MTLIOAccelServiceGlobalContext` (`IOServiceMatching("IOAccelerator")`) →
  `getMetalPluginClassForService`: reads `MetalPluginName`, finds the bundle with
  `gpu_bundle_find_trusted(name)` **in `libsystem_sandbox`**, which tries `/Library/GPUBundles/%s.bundle`
  then `/System/Library/Extensions/%s.bundle`; takes the class named by `MetalPluginClassName`, else the
  principal class; requires `[cls isSubclassOfClass:_MTLDevice]` → `-[MTLIOAccelService
  initWithAcceleratorPort:deviceClass:]` → `MTLAddDevice`, which asserts `MTLDevice` and `MTLDeviceSPI`
  and calls `initLimits`, `initFeatureQueries`, `initWorkarounds`. `initLimits` asserts when the limits
  it derives from `-featureProfile` sum to zero, or when `-argumentBuffersSupport` is neither 0 nor 1.
  **For us:** the word "trusted" suggests a rootless check on the bundle's path, which ADR 0017 answers
  from `SF_RESTRICTED`; to be read in 13.5's `libsystem_sandbox`.
- **The device class:** `AdrenoMTLDevice : IOGPUMetalDevice <MTLDeviceSPI>`; `MTLDeviceSPI` must be
  declared on the concrete class, because both `-[IOGPUMetalDevice initWithAcceleratorPort:options:]`
  and `MTLAddDevice` assert it and neither base class carries it at run time. `-featureProfile` answers
  10001 (Mac2 and Common1-3; 10000 to 10002 are the profiles of non-Apple GPUs). Ours, like HakiOS's
  and Malum's, subclasses `_MTLDevice` directly, which the load path accepts.
- **CoreAnimation's generic pipeline:** it blends in the shader through framebuffer fetch; a device that
  answers "no fetch" gets black rounded corners, blur and backdrops. `CA_DISABLE_GENERIC_SHADERS` makes
  CoreAnimation wait for the specialised pipeline instead.
- **The kext:** personality `AdrenoAcceleratorX2`, `IOProviderClass` = `AppleARMIODevice`,
  `IOMatchCategory` = `IOAccelerator`, `MetalPluginName` = `AdrenoMetal`, `MetalPluginClassName` =
  `AdrenoMTLDevice`; it links against Apple's `com.apple.iokit.IOGPUFamily`,
  `com.apple.iokit.IOMobileGraphicsFamily`, `com.apple.iokit.IOSurface` and `IOGraphicsFamily`.
- **The display** (`AdrenoDisplay.h`): "WindowServer can only present to an IOMobileFramebuffer service."
  It is a software subclass of Apple's `IOMobileFramebufferLegacy`, modelled on Apple's
  `AppleParavirtDisplay`: Apple's family owns the user client, the swap queue and the notifications; the
  subclass supplies nine pure virtuals, accepts every swap and retires swaps from a 16 ms timer. A
  present is a processor copy of layer 0's IOSurface into the boot framebuffer. Topology, as in
  `AppleParavirtGPU::start`: the GPU service creates the display and attaches it as its own child, so
  SkyLight finds the accelerator above it.
- **Which display SkyLight takes:** `IOMobileFramebufferGetMainDisplay` takes the first
  `IOMobileFramebuffer` whose `dfr`, `AppleTV` and `external` properties are all false and whose
  secondary-internal number is zero; the framework enumerates only when `/arm-io` holds a child of
  `device_type` `display-subsystem` (or `ext-display-subsystem`), and waits up to 30 s for as many services
  as there are such nodes.
- **How WindowServer is told apart by the GPU driver:** it holds both `com.apple.QuartzCore.secure-mode`
  and `com.apple.private.gpuwrangler`, read with `IOUserClient::copyClientEntitlement`. Our static AMFI
  must hand these from WindowServer's real signature.
- **For us, two designs to weigh before step 4:** keep our own `IOMobileFramebuffer` and `IOSurface`
  (ios-sweet's lineage, built for iOS's backboardd) and teach them what SkyLight asks; or prelink Apple's
  `IOMobileGraphicsFamily`, `IOSurface` and `IOGPUFamily` from `kc-vma2` on the kernel at macOS's kext
  ABI (M4) and subclass them, as Snapintosh does. The second gives SkyLight Apple's own user clients; it
  is a decision for the author, recorded with the mission.

### Project Malum — macOS 27.2.1 on a Raspberry Pi 5

[github.com/Cam396/ProjectMalum](https://github.com/Cam396/ProjectMalum) (read: README,
`docs/ARM64E-PI5-TRANSLATION-ARCHITECTURE.md`, `docs/MACOS-27-PI5-PORTING-GUIDE.md`,
`docs/EXECUTION-LEDGER.md`, `malum-metal/README.md`, `malum-kext/README.md`; no source file).

- Apple's `kernelcache.release.vma2` (VirtualMac2,1), patched, with a small EL2 stub. States an Aqua
  desktop (WindowServer, Finder, Dock, WallpaperAgent) and Metal on V3D.
- Display and GPU: `IOBootFramebuffer` on `RavynPi5Display`; `RavynV3DAccelerator` (a subclass of
  `IOGPU`), `IOAccelV3DUserClient` (selectors 0 to 11); `RavynV3DMetal.bundle` in `/Library/GPUBundles/`.
  No `IOMobileFramebuffer`, no `IOSurfaceRoot`, no `IOHIDSystem`.
- **Not for us:** PAC instructions rewritten to `NOP` in the kernel, the corecrypto FIPS hash check
  bypassed, `csr-active-config` 0x1fff, root-hash authentication off.
- Credibility: 32 commits; documents mixing Big Sur 11.6 and 27.2.1; one picture, no raw log.
- **For us:** the same board and GPU; worth reading its V3D accelerator and plug-in source before ours
  is extended for macOS. Licence: MIT (repository), Mesa's MIT for the packet headers.

**Its source, read on 2026-12-11** (clone at `a927bb6`; `malum-kext/malum_v3d_service.cpp`,
`malum-metal/MalumV3DMetal.m`, `malum-air2v3d/`, `THIRD_PARTY_NOTICES.md`):

- The accelerator is built at run time on `IOGPU` when `com.apple.iokit.IOGPUFamily` loads, on
  `IOAccelerator` otherwise, and publishes `IOClass` = `RavynV3DAccelerator`, `IOMatchCategory` =
  `IOAccelerator`, `MetalPluginName` = `RavynV3DMetal`, `MetalPluginClassName` = `RavynV3DMTLDevice`,
  `IOAcceleratorTypes` = 1.
- The plug-in's device is `RavynV3DMTLDevice : _MTLDevice` with `-initWithAcceleratorPort:` and
  `-initWithAcceleratorPort:options:`, which its header says macOS's Metal reaches through
  `+[MTLIOAccelDevice registerDevices]`. It encodes V3D control lists itself (Mesa's packet headers)
  and runs precompiled shaders; it does not go through Mesa's gallium driver, as ours does.
- `malum-air2v3d` (C++, AIR → NIR → Mesa's V3D backend) states 33 of 33 shaders of macOS 27's
  `SkyLightShaders.air64.metallib` compiled. A test for our AIR front end: the same library of 13.5.
- **Provenance against this repository, measured:** no 7-word sequence of comment text is shared
  between its GPU code (48 files: `malum-air2v3d`, `malum-metal`, `malum-kext`) and ours (30 files:
  `tools/gpu/air`, `tools/gpu/metal`, `DtvV3D`, `dtv_v3d_*`, `DtvAccelerator`, `DtvScaler`). The long
  identifiers both use are Mesa's, Metal's, IOKit's and the BCM2712's (`PM_GRAFX_2712`,
  `PM_V3DRSTN`, `SUBMIT_CL`). The languages and designs differ (C++ and a hand-made command stream
  there; C and gallium here). Its GPU commit is dated 2026-12-07 14:28 -0600, before our first
  `DtvV3D` commit (2026-12-08 06:15 -0400); GitHub's event list keeps its pushes only from
  2026-12-09 05:08Z, so when that code became public is not known. What the two share (a
  `_MTLDevice` subclass named by `MetalPluginName`, AIR to NIR to V3D) is what Apple's Metal and
  HakiOS's prior work dictate. A borrowing of ideas cannot be told from the code; a copy of our text
  is not there.

### xnulinux — XNU as a Linux kernel module, macOS 27 to the desktop

[github.com/AFK-surf/xnulinux](https://github.com/AFK-surf/xnulinux) (read: README,
`gpu/xnu-cpu-metal/README.md`, `docs/production.md`).

- States loginwindow, WindowServer, Dock, Finder, Safari, and that WindowServer of macOS 27 does not
  composite without a Metal device.
- `kexts/XnuCpuMetal`, an `IOAccelerator` naming `XnuCpuMetal.bundle` (in `/Library/GPUBundles`), class
  `XnuCpuMetalDevice`, a subclass of `IOGPUMetalDevice`; Metal → `metal2vulkan` → Mesa lavapipe on the
  processor. Requirements stated: the device class conforms to `MTLDeviceSPI`; the accelerator carries
  no `Removable`/`SafeEjectRequested`.
- Licences: plug-in GPL-2.0-or-later; `kexts/XnuDisplay`, `XnuInput` BSD-2-Clause-Patent; others APSL.
- **Not for us:** `amfi_get_out_of_my_way=1`, SIP relaxed for `/Library/GPUBundles`.
- **For us:** confirmation that a Metal device is the price of WindowServer on arm64, and the list of
  conditions a device must meet on a recent Metal.

### ASoftware / ios-sweet — iOS 16 and 26, tvOS 27 under QEMU

[github.com/alpersamur3/asoft-ios](https://github.com/alpersamur3/asoft-ios) (MIT; cloned and read:
`xnu/patches/` names and comments, `ios26/README.md`, `tvos/README.md`) and its Android front end
[asoft-ios-android](https://github.com/alpersamur3/asoft-ios-android).

- `xnu/patches/` are ios-sweet's 104 patches on xnu-8796, the version of this repository. We already
  ported the core (0046 → `DtvFramebuffer.cpp`/`DtvSurface.cpp`, 0050 → our 0048, 0056, 0058, 0068).
  Not ported and useful later: 0088 and 0096 (virtio input to HID, keyboard and tablet), 0085 (QEMU
  ramfb). **Not for us:** 0099 (AMFI answers "code signing enforcement disabled"), 0104 (sandbox
  extension tokens issued with no sandbox).
- iOS 16 draws on the processor (the trace shows 4 command buffers and no texture without a Metal
  driver); tvOS 27 "draws through Metal".
- iOS 26 and tvOS: Apple's own `AppleParavirtGPU` Metal driver in the guest, a paravirtual GPU device
  in QEMU (`pvg=reims`), [reims-vgpu](https://github.com/alpersamur3/reims-vgpu) and
  [metal2vulkan](https://github.com/alpersamur3/metal2vulkan) on the host.
- Checked here on our own copies: macOS 13.5's `kc-vma2.bin` holds
  `com.apple.driver.AppleParavirtGPUIOGPUFamily`, `com.apple.iokit.AppleParavirtIOSurface`,
  `com.apple.iokit.IOGPUFamily`; the 13.5 OS volume holds `AppleParavirtGPUMetalIOGPUFamily.bundle`.
  An all-Apple road under QEMU only (no paravirtual host on the board); **not taken** while our own
  Metal device covers both QEMU and the board.

### Anathema on Coffee Lake — macOS 27's Intel kernel, Metal on the UHD 630

[github.com/summythq/anathema](https://github.com/summythq/anathema) (alias
[riftaway7-code/anathema](https://github.com/riftaway7-code/anathema)); the Intel port's recipe
[0xfel1x/anathema, tools/coffeelake](https://github.com/0xfel1x/anathema/tree/main/tools/coffeelake),
upstream PRs [#45](https://github.com/summythq/anathema/pull/45) and
[#57](https://github.com/summythq/anathema/pull/57). Post on r/hackintosh "Anathema Kernel success on
Intel" (text given by the author; reddit is not readable by our tools).

- Apple's x86_64 kernel of macOS 27.2.1 from the KDK, its own UEFI loader, Tahoe 26.7.3's recovery as
  userland. Apple's own Intel framebuffer and Metal driver; "WindowServer composites with Metal".
- **Lessons for us:**
  1. The driver code of Metal (Metal and GL drivers, GPUSupport, MTLCompiler) lives in the dyld cache,
     not in the bundles: the recipe must carry the bundles' directories as well as the cache.
  2. A small Metal test program proved the GPU before WindowServer was debugged (ours exists:
     `tools/gpu/metal/dtv_metal_probe.m`).
  3. `IOAcceleratorFamily2` opens the display pipe to a second client only with an entitlement; with
     no AMFI nobody had it, and WindowServer stalled and crashed.
- **Not for us:** AMFI and Sandbox stand-ins, entitlement checks bypassed in kexts, IOMMU off.

### Lythka's HAO, kgp's X299 — macOS 27 with a Radeon VII

[InsanelyMac thread](https://www.insanelymac.com/forum/topic/363448-macos-27-golden-gate-on-intel-x299-with-lythka%E2%80%99s-hao-radeon-vii/)
(pages 1 and 2). HAO is an image and kernel-collection pipeline with OpenCore patches; Metal comes from
Apple's Vega 20 kexts and Radeon Metal plug-in taken from Tahoe. Lesson only: keep Apple's GPU stack
whole. Nothing transfers to V3D.

### Read and of no use here

- Sequoia on a Core Ultra 7 155H (r/hackintosh, text given by the author): OpenCore, a desktop first
  without acceleration (`UEFIGraphicsFB`; x86 has a CPU path arm64 lacks), then community drivers for
  Arc (`XeGfx`, `XeGfxAccel`).
- QEMU's [`vmapple`](https://www.qemu.org/docs/master/system/arm/vmapple.html) and `apple-gfx`: Apple
  Silicon hosts with HVF only; guests up to macOS 12.
- iOS on QEMU write-ups ([eShard](https://www.eshard.com/blog/emulating-ios-14-with-qemu),
  [Inferno](https://github.com/ChefKissInc/Inferno)): iOS's CPU fallback, which macOS does not have.

## What follows for the mission

In order, each one measured before the next (the M5 note, palier 3, already named items 2 and 3):

1. The wall of the moment: `launchd` exits on "could not re-join root audit session" (the kernel has
   no `CONFIG_AUDIT`).
2. **An `IOAccelerator` in the macOS variant**: macOS 13.5's `Metal.framework` matches `IOAccelerator`,
   not `IOAcceleratorES`; a class that inherits from it, publishing the same `MetalPluginName` and
   `MetalPluginClassName`, behind the same `dtvmetal=1`.
3. **Our Metal device rebuilt for macOS 13.5** and proved by `dtv_metal_probe` under QEMU (`softpipe`):
   which class Metal's `isSubclassOfClass:` test asks for, what `MTLAddDevice` asserts on macOS, and the
   bundle's directory in the image.
4. **WindowServer**: SkyLight's `IOMobileFramebuffer` selectors on our `DtvFramebuffer`, `IOSurfaceRoot`
   (ours is registered as `IOCoreSurfaceRoot`), `IOHIDSystem`, and the display-pipe entitlement through
   our AMFI's real entitlements — never a shim.
5. The picture, by `tools.qemufb`, with the log of the same boot; then the board, on `v3d`.

No step of this list needs a security relaxation; any that turns out to need one stops and is written
in `docs/open-questions.md` for the author.
