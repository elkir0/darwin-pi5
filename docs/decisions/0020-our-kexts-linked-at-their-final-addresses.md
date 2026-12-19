# ADR 0020 — Our kexts on the macOS route: built here, linked by Apple's linker at their final addresses, placed by `tools/prelink`

- **Status:** accepted (2026-12-12, supervisor of mission 3, within ADR 0018's route)
- **Date:** 2026-12-12
- **Deciders:** written by Claude (Opus 5.5), supervising mission 3

## Context

ADR 0018, point 2, makes our display a subclass of Apple's `IOMobileFramebufferLegacy`. Mission 2 showed it cannot be
a class of our kernel: `OSDefineMetaClassAndStructors` names the parent's metaclass as a *symbol*, and that symbol is
defined by Apple's `com.apple.iokit.IOMobileGraphicsFamily`, a kext. So the subclass is a kext of ours, and two things
were missing: a way to build it, and a way to put it into the prelinked kernel next to the closure of Apple's kexts.
`m5-v22a` (2026-12-12) proved the families themselves load and register their classes once the tvOS stand-ins left the
macOS variant (`IOMobileFramebufferLegacy`, `IOMobileFramebuffer` and `IOGPU` metaclasses non-zero, no panic).

Measured on the host before deciding (Xcode clang 21, `ld-27106`):

- `ld -kext` on arm64 leaves only **64-bit pointer relocations** (`ARM64_RELOC_UNSIGNED`, length 3): external ones by
  symbol name, local ones by section. Calls to other images go through the kext's own `__stubs` and `__got`; no branch
  relocation is left for the placer.
- `ld -kext -segaddr <segment> <address>` accepts one address per segment (`__TEXT`, `__TEXT_EXEC`, `__DATA_CONST`,
  `__DATA`, `__LINKEDIT`): local pointers come out final and every PC-relative pair between the kext's own segments is
  encoded for those addresses by the linker.
- `tools/prelink` moves the closure as one rigid body and coalesces each kind of segment into one family
  (`__PRELINK_TEXT`, `__PLK_DATA_CONST`, `__PLK_TEXT_EXEC`, `__PRELINK_DATA`, `__PLK_LINKEDIT`); in the families
  closure of `kc-vma2.bin` every family is followed by free address space before the next one (from 416 KiB after
  `__PRELINK_DATA` to 8 MiB after `__PLK_DATA_CONST`).
- The SDK's `libkmod.a` and `libkmodc++.a` carry `x86_64` and `arm64e.kernel` slices only, no `arm64`.
- A kext of the collection declares `_PrelinkExecutableSize` as the size of its `__TEXT` and keeps its `kmod_info` in
  its `__DATA`; `OSKext` fills `kmod_info.address` and `size` itself when `address` is 0.
- `sizeof(IOMobileFramebufferLegacy)` is the third argument of `OSMetaClass::OSMetaClass` in its `MetaClass`
  constructor (`0x1650` in 13.5); C++ member declarations accept an `asm` label, and a virtual declared with one puts
  that symbol in the vtable of every subclass that does not override it.

## Decision

1. **Sources in the repository, names of ours.** A kext lives in `kexts/<Name>/` (C++ sources and an `Info.plist`),
   with a `make` target. Its classes and bundle identifier are ours (`Dtv…`, `com.darwintv.…`); no Apple class name.
2. **Compiled for this kernel.** Xcode's clang, `-target arm64-apple-macos13.0` (arm64, not arm64e: the Cortex-A76 has
   no pointer authentication and the kernel is arm64), `-mkernel -fapple-kext -fno-rtti -fno-exceptions -nostdinc`,
   `-DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DDARWIN_TV_KEXT_ABI_MACOSX`, against the variant's exported headers
   (`third_party/xnu/BUILD/obj/EXPORT_HDRS/{osfmk,bsd,iokit,libkern,libsa,pexpert,security}`), so the vtable padding is
   the variant's. The kmod glue is ours (a `KMOD_EXPLICIT_DECL` and start/stop routines); the kernel runs the kext's
   static constructors itself (`OSRuntimeInitializeCPP`).
3. **Apple's classes declared by a generated header, never committed.** `tools/kexthdr` reads a class's vtable in the
   author's collection and writes, at build time and into `build/` only, a C++ declaration whose virtuals sit in the
   same slots: overrides of our kernel's base class (`IOService`) with their demangled signatures, every other slot
   as a placeholder virtual carrying Apple's mangled symbol as its `asm` label, the pure virtuals with a generic
   integer signature, and the class padded to the size its `MetaClass` constructor registers. It also checks that our
   kernel's `IOService` vtable has Apple's length and names, and can compare a built kext's vtable with Apple's slot by
   slot.
4. **Linked at its final addresses by Apple's linker, placed by `tools/prelink`.** Three steps, all deterministic for
   one kernel, collection and set of roots:
   1. `tools/prelink --external-plist <Info.plist> --external-plan plan.json` computes the closure (the kext's
      `OSBundleLibraries` added to the roots) and gives each segment of the kext an address at the 16 KiB-aligned end
      of its family;
   2. the kext is linked with `ld -kext` and one `-segaddr` per segment from that plan;
   3. `tools/prelink --external-plist … --external-kext <linked>` copies its segments to those addresses, extends the
      families over them, resolves each external pointer by name (the kernel's exports, then the closure's placed
      symbols), adds every pointer slot to the KASLR offsets, and writes its `__PRELINK_INFO` entry (its `Info.plist`
      plus the same `_Prelink*` keys a module of the closure gets) and its sparse-index entry.

   The placer refuses what it does not understand rather than guess: a relocation that is not a 64-bit unsigned
   pointer, a name nothing defines, a segment not at its planned address, a library outside the closure, a segment that
   does not fit before the next family.

## Consequences

- No Apple byte enters the repository: the generated header and the plan live in `build/`, and the tests build their
  own synthetic kexts and collections.
- The kext cannot be built without the author's collection (the header is generated from it), like the prelinked
  kernel itself.
- The linker does every instruction-level relocation; the placer handles 64-bit pointers only, so it stays small and
  testable. A kext whose segments outgrow the free space after a family is refused, and the window would then have to be
  made explicit.
- The display (`DtvMobileFramebuffer`, ADR 0018 point 2) is the first kext built this way; the accelerator subclass of
  `IOGPU` follows the same path.

## Alternatives considered

- **Relocate an `MH_KEXT_BUNDLE` linked at 0 in Python, segments moved one by one** (what `kmutil` does with
  `LC_SEGMENT_SPLIT_INFO`). It would need the split-segment format and every instruction kind it lists; the linker
  already does that work correctly when it is given the addresses.
- **Link with absolute symbol definitions for the kernel's and the closure's addresses** (`-preload`). The output would
  no longer be a kext bundle, and the host linker would need a symbol file the placer can write itself in one step.
- **Hand-written headers for Apple's classes.** 447 slots, nine of them pure: a hand-written order drifts silently, the
  generated one is checked against the binary.
- **A class of our kernel.** Impossible while the parent's metaclass is a symbol of a kext (mission 2).
