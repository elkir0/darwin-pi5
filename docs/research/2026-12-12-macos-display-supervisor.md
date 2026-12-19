# Mission 3, the display through our own kext (2026-12-12, night)

The third session on ADR 0018's option B, run by the supervisor (Opus 5.5) with Mistral workers and Opus sub-agents,
QEMU only. Goal: a PNG of QEMU's frame that macOS 13.5's `WindowServer` drew, through Apple's display families and a
subclass of ours. Milestones: J1 the families register their classes; J2 a kext of ours placed by `tools.prelink`
starts and loads the families through its `OSBundleLibraries`; J3 our subclass of `IOMobileFramebufferLegacy` is
registered and `WindowServer` opens it; J4 the PNG. The tvOS route (`DtvFramebuffer`, option A) is not used.

## Where the session started

`main` at `bd6cab1`, `third_party/xnu` at `37edb4f` (patches up to 0109), both clean, `make check` green. Mission 2 had
measured two walls: the macOS variant compiled two tvOS stand-ins under Apple's class names (`IOMobileFramebuffer`,
`AppleM2ScalerCSCDriver`), so loading `IOMobileGraphicsFamily` panicked on a duplicate class (`m5-v21o`); and the
families' personalities match nothing this board publishes.

## L1: the stand-ins leave the macOS variant (patch 0110)

`DtvFramebuffer.cpp` and `DtvScaler.cpp` compile to nothing in the variant and their two personalities leave
`gIOKernelConfigTables`. Checked on the unstripped images (the stripped kernel keeps only its 5,815 exported names, so
`nm` on it cannot show a driver's metaclass either way):

| Image | `IOMobileFramebuffer` | `AppleM2ScalerCSCDriver` | `DtvSurfaceRoot` | `AppleKeyStore` |
| --- | --- | --- | --- | --- |
| variant `0126`, unstripped | absent | absent | present | present |
| default `0127`, unstripped | present | present | present | present |

The default build is unchanged: 5,815 exported names, `diff` empty against `kernel.default-0125`, the same size, no
string of the profile or of the diagnostics, 0 warnings in either build.

## L2: `tools.prelink` refuses a class the kernel already has

A module of the closure that defines `__ZN<len><name>10gMetaClassE` while the kernel defines the same symbol is
refused before anything is written (`OSMetaClass` would panic at boot); `--allow-class-collision` emits anyway and
says so, and the report gains `class_collisions` and `class_collision_scope`. Because a stripped kernel keeps none of
its own drivers' metaclasses, `--kernel-symbols` takes the unstripped image of the same link (same `LC_UUID`, refused
otherwise). On the real collection the check names exactly mission 2's wall: on the default kernel the families'
closure is refused with `com.apple.driver.AppleM2ScalerCSCDriver defines class AppleM2ScalerCSCDriver` and
`com.apple.iokit.IOMobileGraphicsFamily defines class IOMobileFramebuffer`; on the variant `0126` it passes with no
collision (28 modules, 0 unresolved).

## J1: the families register their classes (`m5-v22a`)

`hfs-fam-0126.macho` (kernel `0126`, the same 28-module closure from `kc-vma2.bin`, `AppleARMCPU`'s personality
dropped), `root-mac-v18.img`, `dtv_permissive=1 ipc_control_port_options=0 dtvkextforce=1 dtvkexts=1`,
`security=PERMISSIVE-ADR0019`:

```
dtv force: com.apple.iokit.IOGraphicsFamily load 0x0 loaded 1 started 1
dtv: kext start com.apple.driver.IODARTFamily result 0x0
dtv: kext start com.apple.driver.AppleM2ScalerCSCDriver result 0x0
…  AppleAudioClockLibs, AppleIISController, IOAudio2Family, IOCECFamily, IOHDCPFamily, IOAVFamily: 0x0
dtv: kext start com.apple.iokit.IOMobileGraphicsFamily result 0x0
dtv force: com.apple.iokit.IOMobileGraphicsFamily load 0x0 loaded 1 started 1
dtv: kext start com.apple.iokit.IOGPUFamily result 0x0
dtv force: com.apple.iokit.IOGPUFamily load 0x0 loaded 1 started 1
dtv spike: metaclasses IOMobileFramebufferLegacy <ptr>, IOMobileFramebuffer <ptr>, IOGPU <ptr>
```

No panic. Every kext the two families depend on starts with `0x0`, Apple's own `AppleM2ScalerCSCDriver` among them,
and the three metaclasses are registered (non-zero; the kernel prints `<ptr>` for a kernel pointer). `WindowServer`
still dies at Q114's site (`pc − slide = 0x1852265a8`, `far = slide + 8`), then at the second one (`far 0x19`).

## L5: how a kext of ours is built and placed (ADR 0020)

Measured on the host, then decided in [ADR 0020](../decisions/0020-our-kexts-linked-at-their-final-addresses.md):
`ld -kext` on arm64 leaves only 64-bit pointer relocations (external by name, local by section; calls go through the
kext's own `__stubs`/`__got`), and accepts one `-segaddr` per segment, which makes every local pointer and every
PC-relative pair final. So `tools.prelink` plans an address at the end of each family (where the families closure
leaves 416 KiB to 8 MiB free), the kext is linked there, and the placer only resolves named 64-bit pointers. Apple's
classes are declared by a header generated at build time from the collection (slots in vtable order, Apple's mangled
names as `asm` labels, pure virtuals with a generic signature, the class padded to the size its `MetaClass`
constructor registers: `0x1650` for `IOMobileFramebufferLegacy`), never committed.

## Q114, read statically in SkyLight 13.5, and answered (patch 0111, `m5-v22b`)

An Opus sub-agent read Q114's site in the 13.5 shared cache (SkyLight's unslid base `0x1850ea000`); tags: read in the
binary, inferred, unknown.

- **The global is a heap table, not a rebased null [read].** `0x1d8c4d490` is a zero-filled pointer in SkyLight's
  `__DATA` with one store in the whole text, in the server set-up function (`SL+0x23121c`): a `calloc(1, 0x30)`
  session table whose `+0x20` is the *current session*. A session is a `calloc(1, 0x1a8)` block made by the session
  constructor (`SL+0x16d878`).
- **Why the current session is freed memory [read].** The constructor makes its new session current, runs a first
  block, and when that block fails frees the session and returns `kCGErrorFailure` without clearing the pointer; the
  set-up does not test the result, creates the HID event system, and walks the freed, reused block: `+0xc0` (the
  display preferences of `com.apple.windowserver.displays`: fault 1, `far = slide + 8`) or `+0xf8 → +0x198` (fault 2,
  `far 0x19`). Which value it finds there depends only on what reused the block, which is why the fault address
  moved between respawns of one boot.
- **What the block asks [read].** Two `mach_port_construct` calls with the session as context, the second with
  `MPO_TG_BLOCK_TRACKING` and the render-server work-interval port, then `getaudit_addr`. Earlier in the set-up,
  `WindowServer` runs `task_policy_set(mach_task_self(), TASK_CATEGORY_POLICY, TASK_GRAPHICS_SERVER)` under euid 0
  and only logs a failure. `mach_port_construct()` (`osfmk/ipc/mach_port.c:2583`) answers `KERN_DENIED` to
  `MPO_TG_BLOCK_TRACKING` unless the task's effective role is `TASK_GRAPHICS_SERVER`.
- **The kernel's part [read, by the supervisor].** `task_policy_set(TASK_CATEGORY_POLICY)` began with an embedded-only
  rule, `#if !defined(XNU_TARGET_OS_OSX)`: a task may not set its own role. The macOS variant is built as an embedded
  kernel with macOS's kext ABI, so `WindowServer`'s role was refused, its port denied, its session freed. Patch 0111
  gives the variant macOS's answer (the same pattern as patch 0100); `TASK_GRAPHICS_SERVER` still requires a
  privileged task.
- **Proof [`m5-v22b`].** Kernel `0128`, `hfs-fam-0128.macho`, the same image and switches as `m5-v22a`. No
  `WindowServer` crash at Q114's site (`pc − slide 0x1852265a8`) or its second site: each launch now lives 30–40 s,
  reaches launchd's `CONFIGURED` event, and stops further on. Nothing on Q114's path touched IOKit's display side,
  which is why the crash never depended on a display service.

## The walls after Q114 (`m5-v22b`), read statically

`m5-v22b` killed `WindowServer` six times, at two sites, always in the same order: the first instance at about 32 s on
a `SIGTRAP` (`pc − slide 0x1802868f4`), the five respawns each exactly 60 s after spawn on a `SIGABRT`
(`pc − slide 0x1803c8764`). A second static read (Opus sub-agent) explains both; they are independent.

- **Metal, the wall of every respawn (Q119) [read].** A `dispatch_once` initialiser of SkyLight (`SL+0x330ae4`, under
  the direct-display set-up at `SL+0xe3544`) calls `MTLCopyAllDevicesWithObserver`, waits 30 s for a device or a
  `MTLDeviceWasAdded` notification, logs "No suitable Metal devices present after 30 seconds." and calls `abort()`.
  No software fallback. Metal looks for services conforming to `IOAccelerator` and reads `MetalPluginName` and
  `MetalPluginClassName`; this kernel publishes only `IOAcceleratorES`, a plain `IOService` of the tvOS route
  [inferred, high]. So the PNG needs an accelerator of ours as well as a display (ADR 0018, point 2).
- **The HID event system, the first instance's wall (Q120) [read].** `WindowServer`'s own in-process
  `IOHIDEventSystem` refuses an Admin client that lacks `com.apple.private.hid.client.admin`, on a path that releases
  the event system it never retained; the session releases it again and `libdispatch` traps on the over-release. The
  binary does carry that entitlement, but `csops_audittoken(CS_OPS_DER_ENTITLEMENTS_BLOB)` answers `EINVAL` (twice in
  the `dtvtrace` ring) because the process lost `CS_VALID` on a page of the pacstripped shared cache, whose page hashes
  no longer match.

## Metal device discovery on macOS 13.5 (static read)

A third read (Opus sub-agent, `Metal.framework` and SkyLight in the 13.5 cache, the families in `kc-vma2.bin`) says
what a device of ours needs to get `WindowServer` past the 30 s wait of Q119; all [read] unless said:

- The aborting block is `___WSSystemCanCompositeWithMetal_block_invoke`: once any device is added it sets a flag and
  returns, checking nothing about the device.
- Metal matches `IOServiceMatching("IOAccelerator")` (the class only) and drops services that conform to
  `IOServiceCompatibility` or carry `SafeEjectRequested`; it reads `MetalPluginName`, looks for `<name>.bundle` in
  `/Library/GPUBundles` then `/System/Library/Extensions`, takes the class `MetalPluginClassName` (else the
  principal class), requires a subclass of `_MTLDevice`, calls `-initWithAcceleratorPort:` then
  `-_setAcceleratorService:`, then `MTLAddDevice`, which asserts `MTLDevice` and `MTLDeviceSPI` and calls
  `registryID`, `initLimits`, `argumentBuffersSupport` and `maxBufferLength`. `initLimits` accepts `featureProfile`
  6–9 and 10000–10002 only: the tvOS bundle's default `30004` would abort.
- `IOAccelerator` is a marker class of `com.apple.iokit.IOGraphicsFamily` (already in the closure): `: IOService`,
  0x88 bytes, the same 272 slots. `IOGPU` derives from it (0x308 bytes, 319 slots). No user client is opened at
  discovery unless the device class is `IOGPUMetalDevice`.
- Metal trusts a plug-in bundle through the rootless check, which our kernel answers from `SF_RESTRICTED` (ADR 0017):
  the bundle must carry the flag.
- **The plan this gives:** a class of ours under `IOAccelerator` publishing `MetalPluginName` `DtvMetal` and
  `MetalPluginClassName` `DtvMetalDevice`, our display as its child (ADR 0018, point 2); ADR 0013's `DtvMetal.bundle`
  built for macOS 13.5 with an accepted profile, `-_setAcceleratorService:` and `-acceleratorPort`; the bundle laid
  into `/System/Library/Extensions` with `SF_RESTRICTED`.

## J2 and J3: our kext, the families as its libraries, `WindowServer` on our display (`m5-v22c` to `m5-v22e`)

`kexts/DtvGraphics` (ADR 0020; written by a Mistral worker, reviewed) carries `DtvMetalAccelerator` (under Apple's
`IOAccelerator`, on `IOResources`, publishing `MetalPluginName` `DtvMetal` and `MetalPluginClassName`
`DtvMetalDevice`) and `DtvMobileFramebuffer` (under Apple's `IOMobileFramebufferLegacy`, the accelerator's child).
`scripts/build-kext.sh` generates the two headers, compiles, plans, links with `ld -kext -segaddr`, checks both
vtables against Apple's (0 mismatch) and places the kext (`kext-0130.macho`: 707 external and 104 local pointers,
299 names resolved in the kernel, 107 in `IOMobileGraphicsFamily`, 4 in `IOGraphicsFamily`).

- **J2 (`m5-v22c`):** no `dtvkextforce`; IOKit matches our accelerator on `IOResources`, loads our kext, and loads and
  starts `IOGraphicsFamily`, `IOMobileGraphicsFamily` and their libraries as its dependencies:
  `dtv: kext start com.darwintv.driver.DtvGraphics result 0x0`, `DtvMetalAccelerator: IOAccelerator::start 1,
  MetalPluginName DtvMetal, MetalPluginClassName DtvMetalDevice`, `DtvMobileFramebuffer: console 1280 x 800, rowBytes
  5120, base 0x2bf000001`. `IOMobileFramebufferLegacy::start` failed there (`start_hardware failed`): the family's
  `start_hardware` is a boolean, and the base one returns false; ours now returns true, as `AppleParavirtDisplay`'s does.
  The family also says `provider was not AppleARMIODevice` and goes on.
- **J3 (`m5-v22d`):** `IOMobileFramebufferLegacy::start 1`, then `DtvMobileFramebuffer: newUserClient type 0 pid 101
  (WindowServer)` → `0`, three times per launch, followed by `get_display_size`, `get_dot_pitch`, `get_block(0x4d, 1580
  bytes)`, `get_block(0x40, 40 bytes)` and `supported_frame_info`: `WindowServer` opens Apple's own user client on our
  display. The same boot measured two more walls, both fixed for `m5-v22e`:
  - `WindowServer` is arm64e and its dyld loads no arm64 image (`incompatible architecture`): `DtvMetal.bundle` and
    `libdtv-air.dylib` are now built arm64e, and `tools.rootimage.overlay` rewrites their PAC instructions for the A76
    as it does Apple's;
  - Metal passes `-_setAcceleratorService:` the `MTLIOAccelService` *object*; the bundle had retained it as a port,
    and the Mach port guard killed `WindowServer` (`kGUARD_EXC_INVALID_NAME`, `IOObjectRetain` of a pointer's low 32
    bits, from `MTLCopyAllDevices`). It now retains the object;
  - every launch first died on Q120's `IOHIDEventSystem` over-release: patch 0112 (ADR 0019, `dtv_permissive=1`) lets
    `csops` answer the entitlements of a process that lost `CS_VALID`.
- **`WindowServer` lives (`m5-v22e`):** kernel `0130`, `root-mac-v22.img` (our bundle and Mesa's softpipe library
  laid in with `SF_RESTRICTED`): the profile's lines, then `dtvmetal[WindowServer 101]: acceleratorService object …
  set; the accelerator port is 0x3003`, `featureProfile 10000`; `WindowServer` 101 stays `running`, no crash, no
  respawn. It composites nothing yet: no pipeline is compiled and no swap reaches the display, and the frame still
  shows the boot console (`m5-v22e-a.png`, read with `tools.qemufb`). The display announces no mode and no hot-plug,
  and the family's base `verify_swap` refuses every swap.

## Toward J4: swaps, the mode, loginwindow, the compositor (`m5-v22f` to `m5-v22i`)

- **The swap engine and the mode (L9, L9c).** Two static reads of `AppleParavirtDisplay` (APD) gave the 13.5 field map
  of `IOMobileFramebufferLegacy` (current swap at `+0x1320`, the queue at `+0x1328`, layer surfaces at
  `IOMFBSwapIORequest + 0xa00`), how APD presents and retires (a 16 ms timer that calls `swap_complete_gated`), and how
  it announces a display (`DisplayAttributes`, `Transport`, `ColorElements`, `TimingElements` built with IOAVFamily's
  exported constructors, then `hotPlug_notify(1)`). Our display does the same with a CPU copy of layer 0 into the
  console frame. `m5-v22f`: `announced mode 1280x800@60`, `WindowServer` reads the five frame formats, subscribes to
  frame-info notifications, and still presents nothing.
- **loginwindow (L13, `m5-v22f`).** The first client that draws died at every spawn on
  `NSInternalInconsistencyException: Critical error: required built-in appearance SystemAppearance not found`
  (`+[NSAppearance _initializeCoreUI]`): the root image lacked `/System/Library/CoreServices/SystemAppearance.bundle`.
  `root-mac-v23.img` adds it with AppKit's, CoreUI's, UIFoundation's, HIToolbox's, FontServices' and LoginUIKit's
  resources, ColorSync, the keyboard layouts and the base system fonts (SF, Helvetica, Lucida Grande, Menlo, Courier,
  Times, `LastResort`): 36 paths, 80 MiB, laid in by `tools.rootimage.overlay` from the author's OS volume (the list
  lives outside the repository, `~/dev/darwintv-apple/m5/paths-appkit.txt`). loginwindow no longer crashes
  (`m5-v22i`).
- **The compositor (`m5-v22i`).** With the appearance found, `WindowServer` goes further and aborts on
  `__assert_rtn("render_update", "CAWSBackend.mm", 5130, "compositor != nullptr")` in
  `WS::Displays::SLCADisplay::render_update` (read in SkyLight's own symbols): CoreAnimation built no compositor for our
  display, before asking our Metal device for any buffer or pipeline.

## J4: WindowServer's first frame in QEMU's frame (`m5-v22s`)

The walls after the compositor, in the order they fell (`m5-v22j` to `m5-v22s`):

1. **The compositor's samplers (L14, static read).** `CompositorMetal::new_compositor` needs a command queue, five
   samplers, SkyLight's shader library and a CA renderer; our device refused the samplers because its compiler
   library was not open: the guest build of `libdtv-air` is `softpipe` only, which opens only under
   `dtvmetal_software=1`. With it the device reports `the compiler library softpipe`.
2. **A kernel panic in `phystokv_range` ("illegal PA").** This port prints no backtrace on a panic; patch 0114 puts
   the return addresses into the panic string, which named a user fault → `vm_page_alloc` →
   `pmap_set_cache_attributes` → `pmap_sync_page_attributes_phys` → `flush_dcache`. The flush address was
   `pp << PAGE_SHIFT` computed in 32 bits: a page above 4 GiB (the guest has 10 GiB) came out truncated. Patch 0113
   (variant) uses `ptoa()`. The same latent bug is in the default build (Q122).
3. **Swaps dropped by our stubs.** WindowServer's swaps went through `computeCanPowerGateDCS` and
   `computeAndVerifyFinalSubtitleRegions_gated`, which our stubs answered 0; `AppleParavirtDisplay` answers 1 for the
   latter. With APD's values for every stubbed slot, swaps reach `swap_begin_gated` and our copy (`present #1 format
   0x42475241 1280x800`).
4. **A null dereference in IOMobileFramebuffer.framework.** IOKit's user-space dispatch passes an async reply of
   exactly two arguments as two values instead of (args, count); our frame-info notifications carried two
   arguments because `set_notify_tag_mask_gated` did not store the tag mask (`+0x78`) as APD does, and
   `FrameInfoNotifyFunc` read through a null "args". Fixed in the kext.
5. **Clients of the image.** `loginwindow` waited for a setup that never showed (no `/private/var/db/.AppleSetupDone`
   in the image), then its `SecurityAgent` died on `couldn't dlopen libobjc-trampolines.dylib` (an on-disk library,
   not in the shared cache). `root-mac-v26.img` adds both (the empty marker is ours; the library comes from the
   author's OS volume, rewritten for the A76).
6. **SIGILL in our own code.** Built arm64e for the default (Apple) CPU, Mesa's hashing used SHA3's `EOR3`, which the
   A76 lacks; both guest builds now pass `-mcpu=cortex-a76+pauth`. CoreAnimation also asked for specialised shader
   functions (`OS_REASON_COREANIMATION | Metal failed to specialize fragment function`): `dtvmetal_fc=1` turns on the
   bundle's function-constant hooks.

**The result.** Boot `m5-v22s`: kernel `0134` with `kexts/DtvGraphics` prelinked (`kext-0134c.macho`),
`root-mac-v26.img`, `dtv_permissive=1 ipc_control_port_options=0 dtvmetal_software=1 dtvmetal_generic=1
dtvmetal_fc=1`, `--fb 1280x800`, tags `security=PERMISSIVE-ADR0019`, `rootless=SF_RESTRICTED-ADR0017`. The log has
the line of ADR 0017 and every line of ADR 0019, one `WindowServer` (pid 101) `running` from 16:00:39 with no crash,
no exit and no respawn, `newUserClient type 0 pid 101 (WindowServer)` on our display, and our display's
`present #1`–`#3` (`BGRA`, 1280x800). `tools.qemufb read … --address 0x2bf000000 --width 1280 --height 800 --stride
5120` gives a frame with 34 distinct values in one pixel of 16: macOS's boot progress screen (the Apple logo above a
progress bar), drawn by WindowServer, composited by CoreAnimation on our Metal device (Mesa `softpipe`), swapped
through Apple's `IOMobileFramebufferLegacy` user client and copied into the frame by our subclass. The kernel runs
with `-noprogress` (a text console), and every earlier boot of the session showed that text console in the same
frame (`m5-v22e-a.png`), so the image can only have come from the swaps. The PNG (`m5-v22s-a.png`) stays outside
the repository: it is Apple's artwork.

## After J4: toward loginwindow's panel (Q121, `m5-v22t` to `m5-v22x`)

- A static read (L15) found what keeps the login panel away: SecurityAgent draws it through the authorization
  plug-in `loginwindow.bundle`, and loginwindow keeps the boot progress screen up until the panel shows. The image
  lacked `/System/Library/CoreServices/SecurityAgentPlugins`, `/System/Library/Security` (`authorization.plist`) and
  `CoreFoundation.framework`'s directory (whose absence crashed `lsd` and `UVCAssistant`: CF builds a bundle from that
  path for localization and dereferences the null result). `root-mac-v27.img` adds them with 261 small framework
  directories (`~/dev/darwintv-apple/m5/paths-login.txt`), our LaunchDaemon `com.darwintv.librarycaches` (creates
  `/Library/Caches` `root:admin 1775` and iconservicesd's store `_iconservices:admin 0711`, macOS's own modes) and our
  `com.apple.loginwindow` preferences (the 13.5 version stamps). `lsd`, `iconservicesd`, `contextstored` and
  `UVCAssistant` no longer crash (`m5-v22u`). The failed lookups of `com.apple.fonts`, `window_proxies` and
  `dock.server` happen at a Mac's login window too.
- **Where it stops now (`m5-v22v`, thread samples):** loginwindow waits in `AuthorizationCopyRights`
  (`system.login.console`) for authd's reply; authd's only busy thread reads the audit session device
  (`au_sdev_read_aia`); SecurityAgent is idle; no `authorizationhost` is ever spawned. `/var/db/auth.db` exists.

## What was verified, and what was not

- **Verified:** patch 0110 in both builds (unstripped symbol tables, default exports, sizes, warnings); the class
  collision check and `--kernel-symbols` on the real collection, both ways; J1 in `m5-v22a`.
- **Verified (J4):** WindowServer's first frame, in `m5-v22s`. **Not yet:** a login window or any client's window: the
  boot progress screen is WindowServer's own drawing; loginwindow's panel did not appear in that boot.

## Toward the login panel (Q121)

The boots after J4 (`m5-v22y` to `m5-v24j`, kernel `kext-0137.macho`, images `root-mac-v28.img` to `root-mac-v39.img`) moved
the chain from the boot progress screen to `LoginwindowUIShown`. What was in the way, in the order the boots showed it:

1. **Quarantine (patch 0115, ADR 0019).** This kernel loads no MAC policy named "Quarantine", so every
   `__mac_syscall("Quarantine", …)` answered `ENOPOLICY`. `iconservicesagent` calls 84 first thing in `main` and goes on
   only for `ENOATTR`: it exited 1 at every launch (`m5-v22y` trace: `code 381 "Quarantine" -> -103`), so SecurityAgent's
   main thread waited on IconServices, authd on SecurityAgent, loginwindow on authd (`m5-v22v` samples). `xpcproxy`
   asserts on any `responsibility_init` error but `ESRCH` ("could not exec: assertion failed: 22G74: xpcproxy + 21164
   … 0x67"), so `com.apple.ColorSyncXPCAgent` never ran and seven `WindowServer` display threads waited on ColorSync
   (`m5-v23o` samples, `m5-v23p` trace). Under the permissive profile the stand-in answers 84 and 85 with `ENOATTR`,
   87 and 181 with 0. `root-mac-v28.img` also gained `/System/Library/CoreServices/CoreTypes.bundle`: without it
   SecurityAgent aborted in `NSISIconImageRepGetCGImage` (assertion `result`, `m5-v22z`).
2. **Ownership.** The image is written by a plain user, so every catalog record carries 501:20 and patch 0046 reports
   every file of the root as root:wheel, also to processes that are not root; `chown` "works" but cannot be seen.
   `trustd` (uid 282) could not write `/private/var/protected/trustd` and exited 1 at every launch (`m5-v23i`; a probe
   daemon running as `_trustd` saw a directory it had just created as 0:0, `m5-v23m`). `tools.rootimage.owners` writes
   Apple's owners and modes into the image (root folder 0:0, everything else 0:0 unless Apple's volume or its data
   template `System/Library/Templates/Data` gives another owner; 401,595 manifest entries, 109 not 0:0), which turns
   0046's rewrite off; `trustd` stays up (`m5-v23n`, `root-mac-v34.img`). `scripts/mkroot-macos.sh` runs the tool after
   the overlay, and refuses to run when Apple's OS volume is not mounted with owners on.
3. **SecurityAgent's caller check.** SecurityAgent accepts authd's requests only when authd's code-signing status has
   `CS_VALID` and `CS_PLATFORM_BINARY` (`(status & 0xc000001) == 0x4000001`), or when
   `csr_check(CSR_ALLOW_APPLE_INTERNAL)` passes; otherwise it runs a modal `NSAlert` "Unapproved caller. SecurityAgent
   may only be invoked by Apple software." on its main queue, and the next mechanism's `dispatch_sync` to the main
   queue deadlocks (static read of `-[AgentDispatch processRequestCreateOnMainThread:withXpcObject:]`; `m5-v23v`: authd
   `final status 0x22000000` after a rewritten cache page). Moved by the cache re-hash of Q120
   (`tools.pacstrip.codesign`, run by the recipe after corecrypto).
4. **ReportCrash.** It took 6 min 22 s of the single CPU symbolicating 186 crashes of three crash-looping daemons
   (Q123) and starved the login processes (`m5-v23y`). Moved by launchd's disabled database,
   `configs/macos-root/private/var/db/com.apple.xpc.launchd/disabled.plist` with `com.apple.ReportCrash.Root` — the
   kernel's `dtvcrash` lines already record crashes (`m5-v23z`, `root-mac-v36.img`).
5. **The third authorization mechanism.** loginwindow runs 18 authorization mechanisms through authd; the third,
   `loginwindow:login`, runs in `SecurityAgentHelper-arm64` and aborted twice: AvatarKit without its resources
   (`-[NSURL initFileURLWithPath:]: nil string parameter`, `m5-v24d`) — fixed by `AvatarKit.framework`,
   `AvatarKitContent.framework` and `AvatarPersistence.framework` (`root-mac-v37.img`); then
   `-[LUI2PasswordViewController viewDidLoad]` → `+[NSButton buttonWithImage:…]` with a nil image ("Invalid parameter
   not satisfying: image != nil", `m5-v24f`) — fixed by `SFSymbols.framework` and the `CoreGlyphs.bundle` /
   `CoreGlyphsPrivate.bundle` links in `/System/Library/CoreServices` (`root-mac-v38.img`). authd logged "Evaluate
   returned -60008" and loginwindow "AuthorizationRef doesn't have a username. Exiting" for each abort, then started
   again (`m5-v24c`).
6. **The UIShown notification.** The login UI then came up in the helper (two `LUI2Window`s ordered front, "UIShown
   notification was received", `m5-v24g`), but loginwindow never heard of it: the image had no
   `/System/Library/LaunchAgents` at all, so no per-user `distnoted` agent
   (`com.apple.distributed_notifications@Uv3`, session type Background) carried the helper's
   `com.apple.SecurityAgent.consoleLogin.UIShown` distributed notification. `com.apple.distnoted.xpc.agent.plist` and
   `com.apple.cfprefsd.xpc.agent.plist` fixed it (`root-mac-v39.img`): loginwindow logs "Security Agents UI Shown
   notification received", login state `LoginwindowUIShown`, completes its progress phase, tears its transition down
   and posts session ready; "Installer Progress" orders its windows out and quits (`m5-v24i`, `m5-v24j`).

**The last wall: the retire timer.** The frame still kept the boot progress picture: `WindowServer` swapped only in
its first minute (6 to 21 swaps, `m5-v24k`, `m5-v24l`), then logged "[ Watchdog ] display 1 has become stuck after
10.00015s of unreadiness (45494 failures)" (`m5-v24m`). `DtvMobileFramebuffer::swap_begin_gated` (383) cancelled its
16 ms retire timer on entry, before testing for a swap in flight; the family calls 383 from `on_swap_queued` for
every swap queued, so a swap queued within 16 ms of the previous one left that one in flight for ever (`0x1320` set,
every later swap refused). The timer now stays armed while a swap is in flight.

**The panel (`m5-v24n`, 2026-12-13).** With that, 14,820 presents in ten minutes, one `WindowServer`, one loginwindow,
no crash; at 16:06 guest time the frame shows loginwindow's panel: a black background (the image has no desktop
picture), the name field with its insertion point, the password field below it, and the menu bar clock (kernel
`kext-0137e.macho`, image `root-mac-v39.img`; `work/m5-v24n-b.png` outside the repository, it holds Apple's
artwork). The fields' placeholder text is not drawn, and there is no account to log in with (PA-140).

## Toward an open session (Q124)

The boots after the panel (`m5-v25a` to `m5-v25u`, 2026-12-13, kernel `kext-0139a.macho` — variant kernel 0139,
patches through 0116, kexts prelinked as before — image `root-mac-v52.img`, the same command line as `m5-v24n`:
`dtv_permissive=1 ipc_control_port_options=0 dtvmetal_software=1 dtvmetal_generic=1 dtvmetal_fc=1`, `--fb 1280x800
--machine-identifier`, tag `security=PERMISSIVE-ADR0019`, tag `account=PA-140`) moved the chain from the panel to an
open user session. What was in the way, in the order the boots showed it:

1. **The account (PA-140), made only of files.** The dslocal record
   `/private/var/db/dslocal/nodes/Default/users/dtv.plist` (uid 501, gid 20, `ShadowHash`
   `SALTED-SHA512-PBKDF2`), the home folder `/Users/dtv` with its first-run SetupAssistant preferences, and
   automatic login: `autoLoginUser`/`autoLoginUserUID` in `/Library/Preferences/com.apple.loginwindow.plist` plus
   `/private/etc/kcpassword` (the password XORed with loginwindow's 11-byte key, padded to 12-byte blocks).
   Written by the new `tools.rootimage.account` from `configs/macos-account.conf`; `scripts/mkroot-macos.sh
   --account`. The lab account is `dtv` / `darwintv`, a guest-only test credential (row in `docs/security-debt.md`).
2. **Who decides the automatic login** (static read of the SecurityAgent plugin `loginwindow.bundle`,
   `-[LWUIAuthMechanismLogin _finishLWUIInitialization]` and `_CanAutoLoginUser`): the `loginwindow:login`
   mechanism, in SecurityAgentHelper, before any UI; it skips it when `com.apple.login.mcx.DisableAutoLoginClient`
   is set, a shift key is down (`CGSInputModifierKeyState`), the boot is a safe boot (`kern.safeboot` or the
   WindowServer operation state), a logged-in session exists, or this is not loginwindow's first run since
   boot. A probe (`m5-v25b`) read every condition as passing; the plugin then logged "Attempting to autologin user
   dtv", "Autologin proceeding", and "The user \"dtv\" is not allowed to authenticate".
3. **Wall 1 — Open Directory refuses every authentication without the AccountPolicy helper** (`m5-v25c`):
   `ODRecordAuthenticationAllowed` returns 5301 "Disallowed by account policy", effective policies
   `isDisabled = 1`, even with an `accountPolicyData` attribute; opendirectoryd logs that the XPC connection to
   `com.apple.AccountPolicyHelper` is invalid and "Policy evaluation unavailable, denying by default". The
   service is the XPC bundle of `/System/Library/PrivateFrameworks/AccountPolicy.framework`, whose code is in the
   dyld cache but whose bundle tree the image lacked. With the framework's tree in the image (`m5-v25d`):
   authentication allowed, password verified, `authorizationhost` starts.
4. **Wall 2 — securityd aborts at start, and the login waits for it** (`m5-v25e`): securityd logs "Installing
   MDS", then "load cssm failed: -2147414013/-1" (`CSSMERR_DL_MDS_ERROR`) and aborts; it had done so on every boot
   so far. Cause (debug log stream and probes `m5-v25f` to `m5-v25m`): MDS's `DbCreate` of
   `/private/var/db/mds/system/mdsObject.db` fails because `AtomicTempFile::create` gets NULL from
   `_amkrtemp()`. `_amkrtemp` lives in `libsystem_sandbox` and names every atomic-replace temporary file
   `path + sentinel + "-XXXXXX"`, the sentinel being the string sysctl `security.mac.sandbox.sentinel` that only
   Apple's Sandbox.kext publishes; without it `_amkrtemp` returns NULL with ENOENT, so every atomic write of
   Security.framework fails. Ruled out by probes on the guest's root: `O_EXLOCK`, `flock`, POSIX `F_SETLKW`
   locks, `fsync`, `F_FULLFSYNC`, `rename`, hard links all work. **Patch 0116** (`bsd/kern/amfi_static.c`, macOS
   variant only): our Sandbox stand-in publishes `security.mac.sandbox.sentinel` = `.sb-64747600`. Not a
   security relaxation (no check is skipped; no sandbox runs on these boards); the default build is unchanged
   (5,815 names, empty diff). With it: 0 securityd crashes (`m5-v25n`).
5. **Wall 3 — the system keychain check** (`m5-v25o`): `authorizationhost` still stopped at the same line.
   `systemkeychain -d` (launchd socket `/var/run/systemkeychaincheck.socket`) answers by running
   `/usr/libexec/security-checksystem`, a bash script that uses `/usr/bin/security`, `/usr/bin/logger`,
   `/usr/bin/grep` and `systemkeychain -C`; the image had none of the four, so systemkeychain exited 71 every ten
   seconds and the keychain call never returned. With them (`m5-v25p`): systemkeychain exits 0, the keychain writes
   commit.
6. **Wall 4 — PAM** (`m5-v25p`): "Auto-login performing PAM auth", then "no pam_deny.so found" and "pam_start
   failed: 4". The image lacked `/usr/lib/pam/*.so.2` and `/private/etc/pam.d/*` (the latter is in Apple's Data
   template, `System/Library/Templates/Data`, not on the OS volume); `scripts/mkroot-macos.sh` now reads the
   template as a source after the OS volume.
7. **The session** (`m5-v25q`): PAM verifies the credentials, launchd creates `user/501` at 16:03:01 and
   `gui/501` at 16:03:03, the SecurityAgent services leave the session, loginwindow then looks up
   `com.apple.dock.fullscreen` (it waits for the Dock); the frame is black with the cursor.
8. **The desktop** (`m5-v25r` to `m5-v25u`): added the LaunchAgents and bundles of Dock, Finder, SystemUIServer,
   ControlCenter, CoreServicesUIAgent, pboard, lsd, iconservicesagent and sharedfilelistd, the default desktop
   picture, and `TimelineUI.framework` (Finder's one library outside the cache). Then lsd (user 501) aborted:
   "Failed to create data vault URL for user 501: 28 No space left on device" — the 5 GB root had 130 MB free
   (`m5-v25s`). The root was copied into a 5.75 GB volume (897 MB free). The root cannot grow much further: the
   whole card is a RAM disk in the guest's 10 GiB, on a 16 GiB host (a 9.7 GB card does not fit).

**Result (`m5-v25u`, 2026-12-13).** The user `dtv` is logged in; the frame shows the Finder's menu bar (Apple menu,
Finder, File, Edit, View, Go, Window, Help), the startup volume's label "DarwinTV" on the desktop (its icon
image is not drawn), and a Finder alert whose text and button title are not drawn (same family as the login
panel's missing placeholder text, Q126). No wallpaper and no menu extras: Dock and ControlCenter loop on
SIGTRAP (`Dock` traps in its own code at `Dock+0x25ff28`, relaunched by launchd every ~10 s, Q125). Still
crash-looping as before: coreduetd, mDNSResponder, analyticsd (Q123). The PNG stays outside the repository
(`~/dev/darwintv-apple/m5/work/m5-v25u-full.png`, it holds Apple's artwork).

### After the result: the Dock, then WindowServer (`m5-v25v`, `m5-v25w`)

The Dock's trap at `Dock+0x25ff28` is a `brk #1` after `Bundle(url:)` returned nil for
`/System/Library/LocationBundles/TimeZone.bundle`, which its `LocationManager` force-unwraps. With that bundle
in the image (`root-mac-v53.img`) the Dock lives, and about 40 s later `WindowServer` aborts in `Metal`, called
by `MPSCore` and `MPSImage` from `SkyLight`, right after our software Metal logs the blend state of its eighth
pipeline; `sessionlogoutd` tears the session down and loginwindow starts again. Reduced transparency in the
user's preferences does not avoid it (`m5-v25w`). `root-mac-v52.img` stays the image of the open session (Q125).

### The Dock drawn (`m5-v25x`, `m5-v25y`)

With the whole `System/Library/Frameworks/MetalPerformanceShaders.framework` tree of Apple's OS volume in the
image, owners root:wheel (`root-mac-v54.img` = v53 + that tree), the abort of `m5-v25v` is gone — the image had
neither `MPSCore.framework` nor `MPSImage.framework` on disk (their code is in the dyld cache, but their
`Resources/default.metallib` is not), and `MPSDevice::GetLibrary` reports a failure of type 0 without it. But
`WindowServer` then dies of SIGSEGV at `far 0x18` in
`MPSAutoCache::MPSAutoCache(id<MTLCommandBuffer>, id<MTLTexture>)` + 164 (MPSCore, 0x18a72ed64), called from
MPSImage and `desktop_window_effects_update` + 1832, and each later `WindowServer` exits with `exit(0)` about
every 23 s (`m5-v25x`). The cause is a missing protocol declaration, not a missing kernel: the constructor
takes the command buffer's `MPSCommandBufferImageCache` from `[commandBuffer userDictionary]`, or makes one
with `-[MPSCommandBufferImageCache initWithCommandBuffer:]` (0x18a72e044), which answers nil when
`[commandBuffer conformsToProtocol:@protocol(MTLCommandBuffer)]` is NO — a failure of type 1, which the window
server's error mode ignores, so nothing is logged — and then reads +0x18 of that nil. `_MTLCommandBuffer`
declares no protocol: `class_copyProtocolList` gives 0 for `_MTLCommandBuffer`, `_MTLCommandEncoder`,
`_MTLCommandQueue` and `_MTLDevice` (measured on the host's Metal, macOS 27; the same pattern as `_MTLDevice`
on 13.5, for which `DtvMetal.bundle` already declares `MTLDeviceSPI` at run time), and MPSCore's only protocol
references are `MTLTexture`, `MTLBuffer` and `MTLCommandBuffer`.

The fix is in `DtvMetal.bundle`: `+[DtvMetalCommandBuffer load]` declares `MTLCommandBuffer` with
`class_addProtocol`, like `DtvMetalTexture` and `DtvMetalBuffer` already do for their protocols. The bundle was
rebuilt with `scripts/build-metal-macos.sh`, then installed in the image the way the earlier one was
(`python -m tools.pacstrip` on `Contents/MacOS/DtvMetal`, then `codesign -f -s -` on the bundle).

The result (`m5-v25y`, `root-mac-v54.img` with the new bundle) is the first boot with the Dock drawn: no
`WindowServer` crash and no `WindowServer` exit in 7 minutes, 10,020 presents; Dock, ControlCenter,
SystemUIServer and Finder each spawned once and never exited; the frame shows the Finder's menu bar,
ControlCenter's clock in the menu bar (16:05), the mouse pointer, and the Dock — the Finder's icon with its
running-indicator dot, the Trash, and "?" placeholders for the default Dock apps, which are not in the image.
The desktop stays black (no desktop picture drawn; Q127), and ControlCenter's trap of `m5-v25u` is not seen —
which change removed it (the `TimeZone.bundle` or the MPS tree) was not measured. Not measured either: whether
MPS's kernel itself was compiled and dispatched by our software Metal — the logged command buffers show draws
and blits, 0 dispatches. Still seen in `m5-v25y`: `coreduetd`, `mDNSResponder`, `analyticsd` crash-loop (Q123);
`com.apple.geod` (user 205) traps (SIGTRAP) in a loop; `UARPUpdaterService`, `UpdateSettingsTool` and
`IOMFB_bics_daemon` crash once each. The PNG stays outside the repository
(`~/dev/darwintv-apple/m5/work/m5-v25y-full.png`, it holds Apple's artwork).

## The desktop picture (Q127)

The boots after `m5-v25y` asked Q127: the Dock was drawn, but the desktop stayed black. The answer came in
the boots `m5-v26e` to `m5-v26u`, on image `root-mac-v54.img` (changed in place during this work) and kernel
variant 0141 (`kext-0141a.macho`, patches through 0117), with the line
`dtv_permissive=1 ipc_control_port_options=0 dtvmetal_software=1 dtvmetal_generic=1 dtvmetal_fc=1`,
`--fb 1280x800`, tags `security=PERMISSIVE-ADR0019` and `account=PA-140`.

**Who draws it.** macOS 13.5 has no WallpaperAgent; the Dock draws the desktop picture. A probe listing
WindowServer's windows from the user session (`launchctl asuser 501`) showed a Dock window named
"Desktop Picture - DefaultDesktop.heic", at the desktop level (layer -2147483624), 1280x800, on screen, but
black (`m5-v26f`). The Dock's `desktoppicture.db`, dumped in the guest (`m5-v26e`), holds one display (UUID
8859EB0C-36F6-F4E0-AFA3-E966A6EEC245), one space (the empty UUID, the main space) and no picture preference,
so the default `/System/Library/CoreServices/DefaultDesktop.heic` is used — a link to `Ventura Graphic.heic`,
a dynamic HEIC of five 6016x6016 images, of which the Dock's solar index 5 maps to image 0. How the Dock
loads it (static read of the Dock): on a background queue, `CGImageSourceCreateThumbnailAtIndex` (from the
image always, with transform, max pixel size about the screen's, no cache), then CoreGraphics draws it into
an `mmap`ped bitmap and `CARenderImageNewMipmapped` makes a render image that WindowServer's CoreAnimation
server draws.

**The decode was black.** A probe doing the Dock's call in the guest got a 1280x1280 thumbnail of image 0
that was all black, while a PNG decoded right (`m5-v26g`, `m5-v26h`). The image had no
`/System/Library/Video/Plug-Ins` at all; the software HEVC decoder of macOS is `VCPHEVC.bundle`
("VCP HEVC Decoder", arm64e slice — `AppleVideoDecoder.bundle` is the hardware decoder AVD, absent under
QEMU), and with `VCPHEVC.bundle` added, `VTDecompressionSessionCreate` still answered -12906
(`kVTCouldNotFindVideoDecoderErr`) for a 64x64 HEVC sample (`m5-v26i`). The reason was that no code
signature of the root validated: `SecStaticCodeCheckValidity` answered 100014 (EFAULT) for every Apple
binary tried (VCPHEVC, Dock, Finder, TimelineUI, trustd) whenever the executable is validated, and 0 with
`kSecCSDoNotValidateExecutable` (`m5-v26j`, `m5-v26l`). The kernel's syscall tracer (`dtvtrace=dtvsig`)
showed the failing call: Security opens the executable, sets `F_NOCACHE` (fcntl 48), and a `read` of 4096
bytes at a 16 KiB-aligned file offset returns EFAULT (`m5-v26m`); a probe reproduced it on its own — any
uncached read that misses the page cache fails with EFAULT, whatever the buffer (`m5-v26n`) — while a first
probe had wrongly concluded the opposite, having read the file without `F_NOCACHE` first (`m5-v26k`).

**The cause, and patch 0117.** `dtv_disk_strategy()` took the cluster layer's direct transfer (B_PHYS on a
B_CLUSTER buffer with a UPL and a data pointer of 0) for a raw transfer of a process and sent the blocks to
`copyout()` at address 0. Patch 0117 takes the bounce path only for a buffer without a UPL; a cluster buffer is
mapped by `buf_map()`. The driver is shared by both builds: the default build (0142) keeps its 5,815
exported names, an empty diff against `kernel.default-0140`, 0 warnings, 0 profile strings and the same size
(10,461,064 bytes) — its code changes, not its names. With 0117 (`m5-v26o`), uncached reads work,
`VCPHEVC.bundle` validates (`anchor apple`), VideoToolbox decodes the HEVC sample in software (plane mean
124.2, as on the host), and the HEIC thumbnail has its colours (mean 198 140 89) after 115 s of software
decoding under emulation; the Finder alert's text and icon and the translucent menu bar and Dock background
are drawn from then on too (`m5-v26p`, `m5-v26q`).

**Two more walls before the Dock showed it.** (a) The per-user `com.apple.trustd.agent` LaunchAgent was
missing from the image — the Dock logged "Failed to talk to trustd" (root processes use the system
`com.apple.trustd` daemon) — and was added, Apple's plist (`m5-v26q`). (b) Jetsam killed the Dock again and
again while it decoded, with `JETSAM_REASON_MEMORY_HIGHWATER` (ten Dock exits in 18 minutes, `m5-v26t`; the
kernel's thread sampler `dtvsample=Dock` showed a Dock thread in the decoder's code just before): the Dock's
soft memory limit is 260 MB in `com.apple.jetsamproperties.Mac.plist`, and the guest is under memory
pressure (the RAM disk takes about 6 GB of its 10 GiB; jetsam kills idle daemons in loops), so the limit
was raised to 1024 MB in the image's copy of that plist. A display check with a fast picture —
`DefaultDesktop.heic` pointed for one boot at Apple's `Solid Colors/Electric Blue.png` — showed the desktop
blue, with the translucent menu bar, alert and Dock over it (`m5-v26r`; the link was then put back to
`Ventura Graphic.heic`).

**The result (`m5-v26u`).** Kernel `kext-0141a.macho`, image `root-mac-v54.img` with all of the above: the
Ventura desktop picture on screen about eight minutes after boot, with the translucent menu bar tinted by
it, the Finder alert with its text, the Dock with its icons ("?" for the default apps the image lacks) and
its translucent bar, ControlCenter's menu extras and clock; no panic in 18 minutes. Still seen:
ControlCenter traps (SIGTRAP) in a loop and is relaunched — the trap is in `libswiftCore.dylib` (+225328),
called from ControlCenter's own code (ControlCenter+0x31db44), a Swift runtime stop (Q129); the Dock was
killed once by jetsam near the end, after the picture was up; `coreduetd`, `mDNSResponder` and
`analyticsd` crash-loop (Q123). The PNG stays outside the repository
(`~/dev/darwintv-apple/m5/work/m5-v26u-full.png`, it holds Apple's artwork).

**Sleep.** Every boot longer than about ten minutes ended with powerd putting the system to sleep and the
kernel panicking in the sleep path ("IOCPUSleepKernel enter", then "Kernel data abort", far 0), and
`qemuboot` stops on "panic(" (`m5-v23v`, `m5-v23y`, `m5-v25a` to `m5-v25c`, `m5-v26b`, `m5-v26c`;
`m5-v26d` already at 97 s). Apple's
`/Library/Preferences/SystemConfiguration/com.apple.PowerManagement.plist` with `SleepDisabled` and the AC
Power timers at 0 keeps the boots alive (`m5-v26e`: 12 minutes, no sleep, no panic; every later boot
too). The panic of the sleep path itself is not investigated (Q128).

**Not investigated, and a workspace incident.** The image's `/usr/libexec/trustd` is signed ad hoc (Apple's
is signed by Apple), so it fails `anchor apple` (-67050); nothing in the repository says why. The image
changes are outside the repository and not yet produced by the recipe: `VCPHEVC.bundle`, the trustd agent
plist, the power-management plist and the Dock's jetsam limit (the paths file `paths-login.txt`, outside the
repository, lists the added bundle and plist). During this work, another session freed disk space in
`~/dev/darwintv-apple/m5` (the disk had gone down to 3 GB, then 1 GB free during a boot, which was
stopped): gone from that folder are the old kernels including `kernel.default-0125`, the build folders of
both variants (the variant was rebuilt from scratch) and the images up to `root-mac-v53.img`, including the
login panel's `root-mac-v39.img`; `root-mac-v54.img`, `kernel.variant-0139`, `kernel.default-0140` and the
prelinked `kext-0139a.macho` remained.

## Sleep and the clock (Q128, Q129)

The boot after `m5-v26u` answered the two questions it left open: `m5-v26v`, kernel `kext-0143a.macho`
(variant 0143, patches through 0118), image `root-mac-v54.img` with the power-management plist of the
previous workaround removed, booted with `--sleep-disabled --host-time`, the line
`dtv_permissive=1 ipc_control_port_options=0 dtvmetal_software=1 dtvmetal_generic=1 dtvmetal_fc=1`,
`--fb 1280x800`, tags `security=PERMISSIVE-ADR0019` and `account=PA-140`.

**Q128, the sleep panic.** The panic of every long boot ("IOCPUSleepKernel enter", then "Kernel data
abort", far 0) is at `IOCPUSleepKernel()` + 440 (pc 0xfffffff00781de78 of `kernel.variant-0139`, no slide
on these boots): the instruction right after `stop_watchdog_timer()` loads through a null pointer —
`bootCPU->haltCPU()` with `bootCPU` null. `IOCPUSleepKernel()` looks in `gIOCPUs` for the `IOCPU` of the
boot CPU, to halt it last; there is none, because the prelinker drops the
`AppleARMPlatform:AppleARMCPU` personalities (the prelink recipe passes `--drop-personality
com.apple.driver.AppleARMPlatform:AppleARMCPU`), so these boards have no `IOCPU` object and cannot sleep.
Apple's way to say so is the device-tree property `/defaults/sleep-disabled`, which `IOPMrootDomain` reads
with `PE_get_default("sleep-disabled", ...)` when the boot completes (into `gSleepDisabledFlag`);
`checkSystemSleepAllowed()` then refuses every system sleep, idle and demand, as its first check, before
anything is powered down. The tools now write the property on request — `build_adt(sleep_disabled=True)`,
`tools.payload pack --sleep-disabled`, `tools.qemuboot ... --sleep-disabled`,
`scripts/mkcard-macos.sh --sleep-disabled` — off by default, trees without the option byte for byte as
before, and `/defaults` is now one node (it was two when `no_effaceable_storage` was asked, and lookups by
path found only the first). Verified in `m5-v26v`: 18 minutes with no "IOCPUSleepKernel", no "PM
notification timeout", no panic, on the image without the power-management plist that had been the
workaround of `m5-v26e` to `m5-v26u` (`SleepDisabled` in
`/Library/Preferences/SystemConfiguration/com.apple.PowerManagement.plist`); the device tree replaces it.

**Q129, ControlCenter's trap.** The trapping code is the `body` of
`ControlCenterApp.WiFiScanningAnimationView` (type name read from the Swift reflection metadata; fields
`frames`, `interval`, `_timer`, `_index`): it reads `frames[index]` (`Array.subscript(_:)`,
`$sSayxSicig`, the call before ControlCenter+0x31db44), and Swift stops the process when the index is out
of range (the trap in `libswiftCore.dylib`); the frames are SwiftUI images `wifi.menu.scanning.1` to `.3`,
present in ControlCenter's `Assets.car`. The index is computed on each timer tick (ControlCenter+0x31d5a4)
as `Int(Date.timeIntervalSinceReferenceDate / interval) % frames.count`: the reference date is 2001-01-01,
so before 2001 the quotient is negative, Swift's `%` keeps the sign, and the index is negative. The
guest's clock was at 1969-12-31, the kernel publishing no `IORTC` (patch 0018 skips the wait for one), so
the calendar starts at the epoch (Q101) — ControlCenter trapped 50 times in `m5-v26u`.

**The fix, patch 0118.** On these boards `IOKitInitializeTime()` reads `/chosen/dtv-boot-utc` (64-bit
little-endian seconds since the Unix epoch) and never starts the calendar before it; nothing changes
without the property. The tools write it on request: `build_adt(utc_time=...)`, `tools.payload pack
--utc-time SECONDS|now`, `tools.qemuboot ... --host-time` (the host's time at packing, right before the
boot), `scripts/mkcard-macos.sh --host-time` (on the board, at least the day the card was made).

**The result (`m5-v26v`).** The serial line shows "dtv clock: no RTC, the calendar starts at the
payload's time 1797177078", launchd's log lines are dated 2026-12-13, the menu bar's clock reads 08:02
(the host's time in the guest's time zone, America/Los_Angeles), and ControlCenter did not trap once in 18
minutes; the desktop picture, the Finder alert with its text and the Dock are on screen, as in `m5-v26u`
(the PNG stays outside the repository, `~/dev/darwintv-apple/m5/work/m5-v26v-full.png`). Still seen in
`m5-v26v`: `com.apple.geod` (user 205) traps 12 times; jetsam killed the Dock 7 times (reason code 5,
memory pressure; the picture came back each time); `coreduetd`, `mDNSResponder`, `analyticsd` crash-loop
(Q123). The default build is checked with both kernel changes (0144): 5,815 exported names, empty diff
against `kernel.default-0140`, 0 warnings, 0 profile strings, same size (10,461,064 bytes).

## The crash-looping daemons (Q123) and geod

The boots `m5-v26v` to `m5-v26z` answered Q123 with image changes only — no kernel change came out of this
work. The recipe was the one of `m5-v26v`: kernel `kext-0143a.macho` (variant 0143, patches up to 0118),
image `root-mac-v54.img` changed in place, `tools.qemuboot ... --sleep-disabled --host-time`, the line
`dtv_permissive=1 ipc_control_port_options=0 dtvmetal_software=1 dtvmetal_generic=1 dtvmetal_fc=1`. Each of
the three daemons of Q123 had its own missing file in the image, and each stopped crashing when its file was
added.

**mDNSResponder** aborted (SIGABRT) on an assertion in `liblangid.dylib`'s `langid_env_create`, reached from
`CFStringTokenizerCreate` through CoreNLP (`NLStringTokenizerCreate`, `NLTokenizerCreate`,
`WordDispatchTagger`, `NLLangid`) and called by OSServices' `createPosixNameFromString`, which makes the local
host name from the computer name. Apple's language-identification data `/usr/share/langid/langid.inv` was
missing from the image; with it added, no crash (`m5-v26w` onward; 61 crash lines in 18 minutes in `m5-v26v`).
**analyticsd** (user `_analyticsd`, uid 263) crashed (SIGSEGV, `strlen(NULL)`) building a `std::string` from
`[[[OSASystemConfiguration sharedInstance] pathCATasking] fileSystemRepresentation]`: `pathCATasking` was nil
because OSAnalytics' `ensureUsablePath:component:options:` could not create `/Library/CoreAnalytics` ("failed
to create directory '/Library/CoreAnalytics' ... errno=13, Permission denied", read with `log stream` in
`m5-v26x`). Apple's Data template (`System/Library/Templates/Data`) has that directory (root:wheel, 0755) but
the image's path list did not take it; with it added, no crash (`m5-v26y` onward; 56 crash lines in `m5-v26v`).
**coreduetd** aborted (SIGABRT) on an uncaught `NSInvalidArgumentException`, "-[NSURL initFileURLWithPath:]:
nil string parameter", right after its log line "Duet: com.apple.coreduet.people.CDPeopleDaemon": the People
daemon's initializer (`-[CDPeopleDaemon initWithKnowledgeStore:interactionStore:]`) sets up PeopleSuggester's
objects (`_PSSuggester`, `_PSSuggesterConfiguration`, `_PSEnsembleModel`, ...), and
`PeopleSuggester.framework` was absent from the image (64 files: its configuration plists and models in
`Resources`; the code is in the dyld cache), so a resource path was nil. CoreDuet also logged "Datavault does
not exist and could not be created ... errno: 2" for its store under `/var/db/CoreDuet/`; `/private/var/db/CoreDuet`
(root:wheel, 0755) was added and those lines went away (`m5-v26y`), and with the framework tree added, no crash
(`m5-v26z`; 64 crash lines in `m5-v26v`).

**geod, a fourth daemon of the same family**, trapped (SIGTRAP) at launch in `libsystem_secinit.dylib` (+8724),
under libSystem's initializer: it is a sandboxed app (`com.apple.security.app-sandbox`), and libsecinit asks
`com.apple.secinitd` for its profile in the process's own launchd domain; when the lookup or the reply fails it
stops the process on purpose. Apple ships `com.apple.secinitd` twice, a LaunchDaemon and a LaunchAgent (session
types Background and CryptexContainer); the image had only the LaunchDaemon. With Apple's LaunchAgents
`com.apple.secinitd` and `com.apple.containermanagerd` added, no geod trap (`m5-v26w` onward; 12 traps in 18
minutes in `m5-v26v`).

**A detour, for the record.** containermanagerd logged "Acquire sandbox extension result: 0, error = 89" and
CFPreferences "Could not issue sandbox extension", and our Sandbox stand-in answers ENOENT to the issue (5) and
consume (6) calls of `__mac_syscall("Sandbox", ...)`. A kernel change issuing tokens under the permissive
profile was built (variant 0145) and booted (`m5-v26x`), but no process called operation 5 and the crashes
stayed; it was reverted and not committed. The causes were the missing files above.

**The result (`m5-v26z`, 15 minutes):** no crash of geod, coreduetd, mDNSResponder or analyticsd (in `m5-v26v`,
18 minutes: 64, 61 and 56 crash lines for the last three, 12 geod traps; about 60 crashes each in 25 minutes in
`m5-v23y`); one crash of UpdateSettingsTool; no panic. **Still seen in `m5-v26z`:** jetsam kills under memory
pressure — coreduetd 4 exits, mDNSResponder 4, geod 5, the Dock several (each Dock respawn decodes the desktop
picture again, about two minutes, so the desktop is black for a while); the guest has 10 GiB, the card's RAM
disk takes about 6 GB of it, and jetsam reasons 4 and 5 (`OS_REASON_JETSAM`) dominate the exits — Q130. The
image changes of this work are listed in the path file `paths-login.txt`, outside the repository: the
LaunchAgents `com.apple.secinitd` and `com.apple.containermanagerd`, `/usr/share/langid/langid.inv`,
`/Library/CoreAnalytics`, `/private/var/db/CoreDuet`, `System/Library/PrivateFrameworks/PeopleSuggester.framework`.
