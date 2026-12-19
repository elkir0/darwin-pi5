# ADR 0018 — WindowServer's display through Apple's own graphics families, prelinked, under subclasses of ours

- **Status:** accepted (2026-12-11, the author: "etape 4 -> option B on consigne ça comme ça on y
  revient plus")
- **Date:** 2026-12-11
- **Deciders:** the author; written by Claude (Opus 5.5)

## Context

On the macOS route, WindowServer is the next goal after the multi-user boot (M5). What it needs to
present was read in other projects' code before any boot was spent on it
([the state of the art](../research/2026-12-11-state-of-the-art-windowserver-off-apple.md),
[the database](../research/prior-art.yaml)):

- "WindowServer can only present to an IOMobileFramebuffer service" (Snapintosh, `AdrenoDisplay.h`,
  macOS 27). SkyLight talks to that service through the user client, the swap queue and the
  notifications of Apple's `IOMobileGraphicsFamily`.
- Our kernel carries an `IOMobileFramebuffer` and an IOSurface root of its own (`DtvFramebuffer.cpp`,
  `DtvSurface.cpp`), from ios-sweet's patch 0046, written for iOS's and tvOS's `backboardd`. Serving
  SkyLight with them means rewriting, by guess and by trial, the user-client interface of Apple's
  family as SkyLight 13.5 uses it.
- Snapintosh does the other thing: its display is a software subclass of Apple's
  `IOMobileFramebufferLegacy`, modelled on Apple's `AppleParavirtDisplay`; Apple's family owns the
  user client, the swap queue and the notifications, the subclass supplies nine pure virtuals. Its
  kext links against Apple's `IOGPUFamily`, `IOMobileGraphicsFamily` and `IOSurface`.
- macOS 13.5's VM kernel collection (`kc-vma2.bin`, the author's copy) holds those families and
  Apple's own paravirtual display and GPU drivers built on them; the kernel variant at macOS's kext
  ABI (`DTV_KEXT_ABI_MACOSX=1`, M4) and `tools/prelink` already run Apple's HFS+ closure on our kernel.

Two options were put to the author: (A) teach our own `IOMobileFramebuffer` and `IOSurface` what
SkyLight asks; (B) prelink Apple's families and subclass them.

## Decision

1. **Option B.** On the macOS route, WindowServer's display and surfaces go through Apple's own
   `com.apple.iokit.IOMobileGraphicsFamily`, `com.apple.iokit.IOSurface` and
   `com.apple.iokit.IOGPUFamily`, taken from the author's 13.5 kernel collection by `tools/prelink`
   onto the kernel variant at macOS's kext ABI. Nothing of Apple's enters the repository.
2. Our code is the subclasses: a display that subclasses Apple's `IOMobileFramebufferLegacy` (the pure
   virtuals, swaps accepted and retired, the present a copy of the swapped IOSurface into the
   framebuffer the boot console uses) and an accelerator that subclasses `IOGPU` (or `IOAccelerator`)
   and names our Metal plug-in (`MetalPluginName`, `MetalPluginClassName`). The display is the
   accelerator's child, as in `AppleParavirtGPU::start`.
3. The tvOS route keeps `DtvFramebuffer` and `DtvSurface` as they are; on the macOS variant they stop
   registering where Apple's families take their place.
4. This decision is final for step 4 of the mission (the author: "on y revient plus"). It does not
   change ADR 0013's Metal device (Mesa through gallium, `softpipe` under QEMU, `v3d` on the board);
   that device learns to import Apple's IOSurfaces instead of ours.
5. Not part of it, and still forbidden: any stand-in, any security subsystem made permissive. If the
   closure of these families brings a kext that hits Q110's FIPS wall or asks for something outside
   ADRs 0015 and 0017, the work stops there and the question goes to the author.

## Amendment (2026-12-12): IOSurface alone first

Q112 found that `IOGPUFamily` and `IOMobileGraphicsFamily` list `AppleMobileFileIntegrity` among their libraries,
which brings corecrypto and the FIPS wall of Q110 (point 5's stop condition). The author's answer: "IOSurface seul
d'abord". `com.apple.iokit.IOSurface` is prelinked alone now, beside the HFS+ closure; the two other families wait,
with options (ii) to (iv) of Q112 still open. First boot: Apple's `IOSurfaceRoot` registers and matches on our
kernel, beside our `DtvSurfaceRoot` (they do not collide: macOS's `IOSurface.framework` looks the root up by its class,
`IOSurfaceRoot`, and ours registers as class `DtvSurfaceRoot` named `IOCoreSurfaceRoot`); no client opened it,
because `WindowServer` still waits on `opendirectoryd` (Q113) (`m5-v18a`). Point 3 (ours stop registering on the
macOS variant) is not applied yet; it becomes needed when something on the macOS root opens a surface.

Since ADR 0019 (2026-12-12), point 5's stop condition no longer stops the work: AMFI and the FIPS
self-test may be relaxed under the permissive development profile, each relaxation with its row in
`docs/security-debt.md`.

## Consequences

- SkyLight is served by Apple's own user clients; the nine virtuals and the accelerator are ours, with
  their interfaces read in Apple's binaries and in Snapintosh's MIT code.
- The prelinked closure grows by three families and whatever they depend on; `tools/prelink` has to
  place them, relocate their branches and keep the export surface of the variant complete.
- Our Metal device and `DtvV3D` need the IOSurface objects of Apple's family (their memory descriptors)
  where they took ours.
- The device tree of the macOS root needs one `/arm-io` child of `device_type` `display-subsystem`:
  `IOMobileFramebuffer.framework` enumerates displays only when one exists (Snapintosh, macOS 27; to be
  read again on 13.5).

## Alternatives considered

- **(A) Our own `IOMobileFramebuffer` and `IOSurface`, extended for SkyLight.** No prelinking, but the
  interface of Apple's family would be rewritten from what SkyLight calls, one failure at a time.
  Refused by the author.
- **Apple's paravirtual GPU and display drivers (`AppleParavirtGPU*`), unchanged.** All Apple, but they
  need a paravirtual GPU device that exists only under QEMU or Apple's hypervisor, never on the board.
