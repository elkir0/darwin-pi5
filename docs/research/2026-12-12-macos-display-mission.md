# Mission 2, the display through Apple's families (2026-12-12, evening)

The second session of the WindowServer mission, QEMU only. Its route is ADR 0018's option B: Apple's
`com.apple.iokit.IOMobileGraphicsFamily` and `com.apple.iokit.IOGPUFamily`, with our own subclass of
`IOMobileFramebufferLegacy` as the display. The tvOS route's `DtvFramebuffer` is not used, not extended
and its selectors are not read (the mission's non-goal, and the supervisor's review of the first session).

## Where the session started

`m5-v20a` (kernel `kernel.variant-0111`, prelink `hfs-ios-hid-0111.macho`: HFS+, `IOSurface`,
`IOHIDFamily`) boots `root-mac-v18.img` with `--machine-identifier` and
`dtv_permissive=1 ipc_control_port_options=0`, prints the lines of ADR 0017 and ADR 0019 and the
work-interval privilege, kills nothing with `EXC_GUARD`, panics nowhere, and `WindowServer` still dies
inside `_SLXServer` (Q114). The families' own road had stopped at `m5-v19k`: with corecrypto's and
AppleImage4's starts skipped, `com.apple.driver.AppleARMPlatform` panicked with
`CPU configuration in device tree is invalid` at `AppleARMCPU.cpp:111`.

## Lot A: the two baselines, reproduced

| Boot | Kernel | Expectation | Result |
| --- | --- | --- | --- |
| `m5-v21a` | `hfs-ios-hid-0111.macho` | the state of `m5-v20a` | same crash site: `pc SkyLight+0x13c5a8`, `lr SkyLight+0x13c65c`, `bt SkyLight+0x1ac9a4 SkyLight+0x232414 SkyLight+0x33d350 binary+0x33bc`, `far 0x8`, no panic, ADR 0017 and 0019 lines present |
| `m5-v21b` | `hfs-fam-0111.macho` (28 modules) | the panic of `m5-v19k` | identical: `panic(cpu 0 caller …): "CPU configuration in device tree is invalid" @AppleARMCPU.cpp:111`, log line 101 |

A trap worth recording: the families' closure must be prelinked from **`kc-vma2.bin`**, not from
`kc-mac14g.bin`. With the latter, `tools.prelink` refuses a branch of `com.apple.kec.Libm` that lands
inside a kernel symbol of that collection ("the tool will not guess a name") — the symbol tables of the
two collections do not agree. `hfs-perm-0106b` of the first session was built from `kc-vma2.bin`, and
`hfs-fam-0111.macho` here is 28 modules from 7 roots, 0 unresolved, 34,272 branches relocated.

## Lot B: taking a kext's personality out of the prelink, and the wall behind it

`tools.prelink` gained `--drop-personality BUNDLE_ID:IOClass`: it removes the named IOKit personality
from the module's entry in the emitted `__PRELINK_INFO` and keeps the module's code, its symbols and its
exports. A pair that matches no personality is an error, so a typo cannot pass for a change. Two tests
in `tests/test_prelink_emit.py` cover the removal (one personality kept, the module still placed, the
report names what was dropped) and the refusal.

`tools.prelink` later gained `--probe-score BUNDLE_ID:IOClass=N` (2026-12-16, Q177): it poses
`IOProbeScore = N` in that one personality of the emitted `__PRELINK_INFO`, so IOKit sorts that
service first in its matching pass — in the `IOBSD` pass that AMFI's `start` delays, APFS's
`start` must run before a container mount in another thread takes APFS's global mutex, or the
boot interblocs and panics `Failed to mount root device`.

With `com.apple.driver.AppleARMPlatform:AppleARMCPU` dropped (`hfs-fam-0111-a.macho`), the boot went
past `AppleARMCPU` and panicked in the next kext of the closure:

```
panic(cpu 0 caller 0xfffffff0078e430c): Unexpected fault in kernel static region
 at pc 0xfffffff0093317f8, far 0xfffffff008328d70, esr 0x9600004f   (m5-v21c)
```

Read with the placement of the same closure, both addresses belong to one module:
`com.apple.driver.AppleMobileFileIntegrity` — `pc` in its `__PLK_TEXT_EXEC`, `far` in its
`__PLK_DATA_CONST`. The instruction at `pc` is `strb wzr, [x20, #0xd70]`, a zeroing store into its own
constant data: Apple's AMFI registers its MAC policy by writing its `mac_policy_conf`, and this kernel
makes the whole `__PLK_DATA_CONST` read-only with the rest of the static region before any kext starts
(`arm_vm_prot_finalize()`, `osfmk/arm64/arm_vm_init.c`). Apple's kernel does the same; its kexts never
write that segment — ours is Apple's own AMFI, which does.

## Lot C: the families start, no panic

The permissive profile of ADR 0019 skips the *start* of `com.apple.driver.AppleMobileFileIntegrity`
(patch 0106's table, its row in `docs/security-debt.md`): its code and exports stay — the kernel's own
static AMFI (patch 0047) keeps answering signature, entitlement and platform-binary questions — and the
boot no longer faults in the static region.

- `m5-v21d` (`hfs-fam-0112.macho`, kernel `kernel.variant-0112`): **no panic**, the ADR 0017 line, the
  `ipc_control_port_options` line, `dtv: AppleMobileFileIntegrity's policy registration permissive (ADR
  0019)` and `dtv: privilege 1008 granted to WindowServer by com.apple.private.kernel.work-interval`.
  The closure's 28 kexts are in the kernel and nothing faults.
- `WindowServer` is unchanged by any of it: same crash site as `m5-v21a`, `SkyLight+0x13c5a8` under
  `_SLXServer+0x404`, with the families loaded and with none.

## Lot C': what the families' kexts do in the guest

Two diagnostics of the macOS variant answer what no `kextstat` can (the image has none): `dtvkexts=1`
names every module of a prelinked collection as it is created and every start with its result
(`libkern/c++/OSKext.cpp`, `addKextsFromKextCollection()` and `start()`).

`m5-v21i` (`hfs-fam-0114.macho`, kernel `kernel.variant-0114`): 28 modules and 7 kernel interfaces
created; **15 modules started, every one `0x0`**; **13 never start**, and the list is exact:

- three because the ADR 0019 profile skips their start — `com.apple.kec.corecrypto`,
  `com.apple.security.AppleImage4`, `com.apple.driver.AppleMobileFileIntegrity`;
- ten because no personality of theirs matches any service this board publishes —
  `IOGPUFamily`, `IOMobileGraphicsFamily`, `AppleM2ScalerCSCDriver`, `IOAVFamily`, `IOAudio2Family`,
  `IOCECFamily`, `IOHDCPFamily`, `IODARTFamily`, `AppleAudioClockLibs`, `AppleIISController`.

`m5-v21n` adds the second half of the diagnosis (`created` / `loaded` on every line): **all 28 modules
are created** and none is loaded at that instant; loading is a later step, and it is the step the two
display families never reach. `m5-v21m` shows it directly: started by hand from `bsd_init`,
`com.apple.iokit.IOGraphicsFamily` returns `0x0` — it *is* loaded, matched by the platform's own
`IOPlatformExpertDevice` — while `IOMobileGraphicsFamily` and `IOGPUFamily` answer `0xdc008005`
(`kOSKextReturnInvalidArgument`) with `Attempt to start nonloaded kext com.apple.iokit.IOMobileGraphicsFamily.`
in the log. IOKit loads a prelinked kext when a personality of it matches a service; the personalities of
the display families name `arm-io` display nodes (`display-subsystem`, `ext-display-subsystem`,
`display-presentation`) that this board's device tree does not publish, so they are never loaded, never
started, and the classes they carry never register.

That is the wall, measured rather than inferred: the display families are **loaded by nobody and never
started**, so no `IOMobileFramebuffer` and no `IOGPU` service exists (the registry of `m5-v21g` shows
`IOHIDSystem` and `IOSurfaceRoot` `registered, matched, active` and neither of them), and `WindowServer`
has nothing to open. No panic in any of those boots, and `WindowServer` dies at Q114's site in all of them.

## Lot D: the class Apple's display expects, read out of the collection

`IOMobileFramebufferLegacy` is in `com.apple.iokit.IOMobileGraphicsFamily` of `kc-vma2.bin`; its vtable
(`__ZTV25IOMobileFramebufferLegacy`, `0xfffffe0007a0d338`, `__DATA_CONST`) has **447 slots**, decoded
from the collection's chained fixups and symbolicated against all 206 entries:

- `IOService`'s own virtuals, then `IOMobileFramebuffer`'s (`has_multiple_dcp` at 274),
- the Legacy class's own from **275** (`swapping_client_did_start`, `swap_submit`, `swap_start`,
  `set_canvas_size`, `hdcp_send_request`…) to 446; the class implements its own `newUserClient`,
  swap queue, fences and HDCP paths, so a display of ours inherits the user client ABI of macOS 13.5
  instead of guessing it (Q117),
- **nine slots hold `___cxa_pure_virtual`: 317, 319, 349, 350, 401, 402, 430, 431, 437** — the nine
  pure virtuals of the mission's brief, and the whole of what a subclass must implement.

A class of our kernel cannot name that class as its superclass: `OSDefineMetaClassAndStructors` needs
the parent's metaclass as a *symbol*, the family's metaclass exists only once its kext starts, and its
kext never starts. `m5-v21l` and `m5-v21m` tried the other way round — `dtvkextspike=1` starts
`IOGraphicsFamily`, `IOMobileGraphicsFamily` and `IOGPUFamily` by hand from `bsd_init`, after IOKit's
matching pass. `IOGraphicsFamily` starts (`0x0`); the two display families answer `0xdc008005`
(`kOSKextReturnInvalidArgument`, "attempt to start nonloaded kext"), and `IOMobileFramebufferLegacy` and
`IOGPU` are absent from the metaclass table (`IOMobileFramebuffer` resolves to *our* class of that name,
the option A one). Starting them needs a service their personalities match first (Q118).

## Lot E: forcing a load, and the reason the families cannot register anything

`load()` is the call that loads a prelinked kext's placed image and starts it, without asking any
personality to match. `dtvkextforce=1` (a third diagnostic, `OSKext::loadIdentifierForDiagnostics()`)
asked `bsd_init` to load `IOGraphicsFamily`, `IOMobileGraphicsFamily` and `IOGPUFamily` that way.
`m5-v21o`:

```
dtv force: com.apple.iokit.IOGraphicsFamily load 0x0 loaded 1 started 1
panic(cpu 0 caller 0xfffffff00775ac48): OSMetaClass: Kext com.apple.driver.AppleM2ScalerCSCDriver
 class AppleM2ScalerCSCDriver is a duplicate; kext __kernel__ already has a class by that name.
 @OSMetaClass.cpp:896
```

`IOGraphicsFamily` loads and starts; `IOMobileGraphicsFamily` starts its dependencies, and its
dependency `com.apple.driver.AppleM2ScalerCSCDriver` registers `AppleM2ScalerCSCDriver` — a name **this
kernel already has**, because the tvOS route's stand-in of that name is compiled in (patch 0074,
`iokit/Kernel/arm/DtvScaler.cpp`). `OSMetaClass` panics on a duplicate, so the family stops there. Our
kernel also defines `IOMobileFramebuffer` itself (patch 0071's file, `DtvFramebuffer.cpp`), which is the
parent class of `IOMobileFramebufferLegacy`: the same collision waits one kext later.

That is the real prerequisite of the families route on this kernel, and it explains every earlier
observation at once: the families cannot register a single class while the tvOS display stand-ins carry
their names, so no display service can exist no matter how the matching is driven. The macOS variant must
compile the tvOS display drivers out (`DtvFramebuffer.cpp`, `DtvScaler.cpp`'s `AppleM2ScalerCSCDriver`,
`DtvAccelerator.cpp`'s `IOAcceleratorES` where it collides), and the personalities of
`KernelConfigTables.cpp` that name them must go with them.

## The wall the route now stands at

Two walls stand between the kernel and a display on this route, and the first one is ours.

**The names.** The tvOS route's display stand-ins are compiled into this kernel under Apple's own class
names: `AppleM2ScalerCSCDriver` (patch 0074) and `IOMobileFramebuffer` (patch 0071's file). `OSMetaClass`
panics on a duplicate, so the moment any of Apple's display kexts runs its constructors the boot dies
(`m5-v21o`). No amount of matching, node publishing or forcing can get a family class registered until the
macOS variant stops compiling those classes and the `KernelConfigTables.cpp` personalities that name them.

**The matching.** Behind that, the two families' personalities name `arm-io` display nodes
(`display-subsystem`, `ext-display-subsystem`, `display-presentation`) this board does not publish, so
nothing loads them and nothing starts them (`dtvkexts=1`, `m5-v21i`/`m5-v21n`).

Even with them started, `IOMobileFramebufferLegacy` is abstract: its nine pure virtuals (317, 319, 349,
350, 401, 402, 430, 431, 437 of the 447-slot vtable) drive the hardware and have no implementation on this
board. The subclass (ADR 0018, point 2) cannot be a class of *this kernel* — the parent's metaclass is a
symbol only the kext registers — so it must be a kext of ours, and `tools.prelink` places only the modules
of Apple's collection: it has no way, yet, to lay out an external `MH_KEXT_BUNDLE`, resolve its fixups
against the kernel's exports and the closure's, and add its kmod and `__PRELINK_INFO` entry.

Two shapes of the next step follow from that, in this order:

1. take the tvOS display drivers and their personalities out of the macOS variant, then make the families
   load and start — publish the `arm-io` display nodes their personalities match, then (with the diagnostics
   of patch 0109) watch `dtvkexts=1` list `IOMobileGraphicsFamily` as loaded and started, and
   `IOMobileFramebufferLegacy` appear in the metaclass table;
2. with the classes registered, either subclass them from a kext that `tools.prelink` learns to place, or —
   if the family's own user client is enough — drive the display through a service that publishes the
   personalities SkyLight matches.

Without a display service, `WindowServer` dies at `SkyLight+0x13c5a8` — the site of Q114 — in every boot of
this session, with the families loaded and with none, and no surface ever reaches the frame buffer.

## What was verified, and what was not

- **Verified under QEMU:** the reproductions of Lot A; the `--drop-personality` option and its two tests; the
  AMFI static-region panic and the ownership of its two addresses; a families boot with no panic and every
  ADR line of the profile (`m5-v21d`); the created/loaded/started census of the closure (`m5-v21i`,
  `m5-v21n`); `IOGraphicsFamily` starting by hand and the two display families refusing as not loaded
  (`m5-v21m`); `make check` passing; the default build's exported set unchanged.
- **Verified on the host:** the 447-slot vtable of `IOMobileFramebufferLegacy`, its nine pure virtuals and
  the start of the class's own virtuals at 275, decoded from `kc-vma2.bin`.
- **Not verified:** any drawing; a display service of any kind on the macOS route; the families' classes in
  the registry (`ioreg -c` filters nothing in this image, and `kextstat` is absent).
- **Not attempted:** making the device tree publish the display nodes (shape 1 above); the external kext and
  its placement in `tools.prelink` (shape 2); Q114's writer in SkyLight (Lot E was planned and not reached).

## Supervisor's review (2026-12-12, after the session)

The session's results were checked against its logs and the collection before being committed.

- **The claims hold.** `m5-v21o` carries the duplicate-class panic word for word, `m5-v21c` the static-region
  fault, and `m5-v21m` the three spike lines (`IOGraphicsFamily 0x0`, the two display families `0xdc008005`)
  and `IOMobileFramebufferLegacy 0`, `IOGPU 0`. `0xdc008005` is `libkern_kext_err(0x5)`,
  `kOSKextReturnInvalidArgument` (`libkern/libkern/OSKextLib.h:110`), the code `OSKext::start()` returns with
  "Attempt to start nonloaded kext".
- **Q114's site is the same, numerically.** `WindowServer`'s faulting `pc` minus the shared cache slide is
  `0x1852265a8` in `m5-v20a`, `m5-v21a`, `m5-v21d` and `m5-v21n`, with the same `lr` and backtrace. In every one
  the fault address is the slide plus 8 (`far 0x1d238008` for slide `0x1d238000` in `m5-v20a`): the code reads
  offset 8 of a pointer that equals the slide itself, which is what a zero pointer becomes once the slide is added
  to it. That is a lead for Q114, not a conclusion.
- **Which kernel classes collide with Apple's.** The kernel defines five IOKit classes under Apple names
  (`iokit/Kernel/arm/`): `IOMobileFramebuffer`, `AppleM2ScalerCSCDriver`, `AppleKeyStore`, `IOAcceleratorES` and
  `IOWatchdog`. Against the metaclass symbols of `kc-vma2.bin` (`__ZN<len><name>10gMetaClassE`):
  `IOMobileFramebuffer` and `AppleM2ScalerCSCDriver` are defined by kexts of the families' closure and collide now;
  `AppleKeyStore` is defined by a kext of the collection outside the closure, a collision that waits for the day that
  kext is placed; `IOAcceleratorES` and `IOWatchdog` are not defined in the collection, so the session's note that
  `IOAcceleratorES` may collide does not apply to this collection.
- **One deviation corrected.** The prelink loop of `OSKext::addKextsFromKextCollection()` kept the result of
  `withPrelinkedInfoDict()` in a local in every build; it is now kept only in the macOS variant, so the default
  build's code is the original. The default build was rebuilt after the change (`kernel.default-0125`): 5,815
  exported names, `diff` empty against `kernel.default-0111`, the same size, 0 warnings, and no string of the
  profile or of the diagnostics.
- **The patch table.** The note on AMFI had landed in the "Ported from" column of 0106's row; it is now part of the
  description, and rows 0105 to 0109 carry "Ours".
- **The route this opens.** Apple's families need no personality of their own to match. A kext that lists them in
  its `OSBundleLibraries` loads them as dependencies, as `m5-v21o` shows: `IOMobileGraphicsFamily` brought
  `AppleM2ScalerCSCDriver` in. So the subclass of ADR 0018, point 2, written as a kext of ours that matches a
  service this board publishes, brings the families in with it. That needs no `arm-io` display node of Apple's
  hardware, which would also call in Apple's display drivers. The order is therefore:
  1. compile the colliding stand-ins out of the macOS variant;
  2. prove the families register their classes (`dtvkextforce=1`, `IOMobileFramebufferLegacy` and `IOGPU`
     non-zero);
  3. teach `tools.prelink` to place an external kext;
  4. write the subclass.
