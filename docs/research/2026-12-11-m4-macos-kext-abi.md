---
title: M4 — Q108 closed on the mount's writability, and a kernel of ours at the kext ABI of macOS
date: 2026-12-11
kind: research
sources: this repository; the macOS 13.5 (22G74) arm64e collection read-only at ~/dev/darwintv-apple/macos135/kc-mac14g.bin; the tvOS 16.6 kernelcache of ~/dev/darwintv-apple/extract/kernelcache.release.j42d.macho; the roots of ~/dev/darwintv-apple/root/; QEMU 11.1.0 `virt,gic-version=2 -cpu cortex-a76`; the QEMU bench of this mission, ~/dev/scratch/m4/ (run.py, cardboot.py, mockboot.py, work/*.log)
confidence: every claim is tagged [VERIFIED: source], [CLAIM: who, where] or [SPECULATION: reasoning]
---

# M4: what the mission asked, what the bench said

Mission M4, written on 2026-12-11, takes Q107's road (a′): a kernel of ours built to the vtable ABI
of macOS's kexts, the seventeen entry points those kexts bind to, macOS's own HFS+ laid into our
`__PLK_*` segments by a prelinker of ours, then the closure of `EndpointSecurity`. It also asks for
Q108 to be closed on the bench under QEMU.

The verdict first.
**Palier 1 done, and the question was put to the wrong suspect.** The tvOS card's boot does not end
at its first boot task: `fsck` prints `not booting main or diagnostic OS. Skipping fsck on OS
container` and the boot goes on through twenty-odd tasks. It ends at `keybag`, where `keybagd`
cannot validate `/private/var/keybags/systembag.kb` and asks a reboot into recovery that this port
cannot perform. What decides that is the pair of boot arguments `dtv_cow=1 dtv_root_rw=1`, which
mount the root read-write: with them, the mount carries `MNT_RDONLY` clear (`NO CPROTECT:0x480d000`)
and `MKB_INIT` completes; without them it is `0x480d001` and the boot asks its reboot. Measured under
QEMU on six boots, against the two board logs.
**Palier 2 not run**: the mission does not authorise it.
**Palier 3 done under QEMU.** Two patches (0095, 0096) give the tree a build variant at the macOS
kext ABI — vtable padding, aligned containers, and the export surface of the seventeen entry points
and the padding slots — without touching `XNU_TARGET_OS_OSX` and without changing the embedded
build: the default kernel keeps exactly its 5,815 exported names, and the variant boots to process 1
and to a shell on the root that needs no prelinked kext.
**Palier 4 in progress, and gated by one segment.** The prelinker is written (`tools/prelink/`, nine
modules, 47 tests), the HFS+ closure is measured (2,685 sites, 15 names unresolved, all of the quota
subsystem), the `EndpointSecurity` closure is measured (18,088 sites, **0 unresolved**), and the
gate's first two boots named two walls in order: a kernel refusal that a sparse prelink does not
need (patch 0097), then the closure's `__LINKEDIT`, which the tool does not place yet
(`page 0xfffffff00c198000 is not backed by physical memory`). **The gate — `hfs: mounted DTVROOT`
on the padded kernel — is not passed.**
**Palier 5 not reached**: it needs palier 4's gate, and its premise is now measured (0 unresolved
names for its 11 kexts).
**Palier 6 not run**: the bench was not declared free for this mission and nothing physical was done.

## Palier 1 — Q108: the mount's writability, not `fsck`

The M3 note read the board's log as "runs `launchd` and its first boot task, and dies at `MACH
Reboot`". The log says more than that, and the difference is the whole answer.

- [VERIFIED: `logs/uart_20261211-052110.log`] After `(fsck) … Doing boot task` and
  `fsck: not booting main or diagnostic OS. Skipping fsck on OS container`, the boot tasks that
  follow are `mount-phase-1` (answered by our shim: `dtv shim: mount -P answers 0`), `data-protection`,
  `finish-obliteration` (`Obliterator: No obliteration needed, continue booting, returning 0`),
  `detect-installed-roots`, `commit-boot-mode`, `restore-datapartition`, `mount-phase-2`,
  `init-with-data-volume`, `MSUEarlyBootTask`, and then `keybag`. Twenty-odd tasks, not one; `fsck`
  is a passenger.
- [VERIFIED: the same log, and `logs/uart_20261208-223921.log`] The boot ends inside `keybag`:
  `MKB_INIT: mount is with NO CPROTECT:0x480d001 on (/private/var/)`, `MKB_INIT:
  /private/var/keybags/systembag.kb missing wipeID`, `MKB_INIT: Failed to validate keybag file: -1,
  0`, `MKB_INIT: Could not open /private/var/keybags/systembag.kb.writing: No such file or
  directory`, `FATAL KEYBAG ERROR: kb_load`, `REBOOTING INTO RECOVERY MODE`, `MACH Reboot`, and
  `Halt/Restart Timed Out` at +85.7 s because this port cannot restart the board. The boot of
  2026-12-08 on the same card has `NO CPROTECT:0x480d000`, `MKB_INIT: System Keybag loaded`,
  `dtv protect: keybagd asked class 4 … answered as done` and `****** DONE MKB_INIT ****`, then 160
  services.
- [VERIFIED: `docs/facts.md`, `HIL_JOURNAL.md` 2026-12-11 05:14–05:58] `0x480d001` is
  `MNT_RDONLY` (bit 0) set, `0x480d000` is it clear: the two boots differ in whether the root is
  mounted read-only, and the two command lines differ in exactly the arguments that ask for a
  writable root, `dtv_cow=1 dtv_root_rw=1`.
- [VERIFIED: `~/dev/scratch/m4/work/m4-q108-*.log`] Six boots under QEMU, one card, one kernel
  (`m4-tvos`: the kernel of `HEAD`, `xnu-8796.141.3-61-g6bea729`, prelinked with Apple's HFS+ and
  `AppleFSCompressionTypeZlib` of the tvOS 16.6 kernelcache), the tvOS 16.6 root of G1b as
  `disk0s2`:

  | Boot | Line | The root's mount | The `fsck` boot task | Where it stopped |
  |---|---|---|---|---|
  | `m4-q108-a` | the line of 2026-12-11 | `read-only, host mock` | present, and it passes | `mount-phase-1` → `mount_hfs: Operation not permitted`, exit 66 (no shim in the G1b image) |
  | `m4-q108-a4` | the line of 2026-12-11 plus the four flags of 2026-12-08 | `mounted read-write (dtv_cow=1, dtv_root_rw=1)` | **absent** | `mount-phase-1`, the same exit 66 (no shim) |
  | `m4-q108-ro` | the line of 2026-12-11, on a root carrying the shim | read-only | present, and it passes | `finish-obliteration`: `mobile_obliterator` is a stub in the pruned root, not in the card's |
  | `m4-q108-rw` | the same plus `dtv_cow=1 dtv_root_rw=1` only | `mounted read-write` | **absent** | the same stub |
  | `m4-q108-b`, `-b1` | the line of 2026-12-08, `cpus=4` then `cpus=1` | — | — | a data abort in the display stand-in's start (`pc 0xfffffff00785e060`, `esr 0x96000010`), before the BSD root: the GPU arguments of that line are what stops it, not the root |

  So the two questions the review asked are answered by two different arguments, and neither is
  `fsck`: **`dtv_cow=1 dtv_root_rw=1` decide the mount's writability, and the writability is what
  puts the `fsck` boot task out of the list** (`m4-q108-rw` has no `launchd_unsecure_cache=1` and no
  `fsck` task; `m4-q108-a` has neither flag and both). `launchd_unsecure_cache=1` is not the
  decider.
- **The line for the next tvOS card**, corrected: `debug=0xc serial=3 cpus=1 keepsyms=1 -noprogress
  rd=disk0s2 allow_static_exec dtvfb_pattern=1 dtvcrash=1 dtv_cow=1 dtv_root_rw=1
  launchd_log_serial=1`. The root carries the mount shim (`scripts/tvosroot-mount-shim.sh`) and the
  system keybag (`scripts/tvosroot-keybag.sh`, the author's decision of 2026-12-07, Q94). Without the
  pair, the boot ends in recovery; with it, the boot of 2026-12-08 is what it was.
- **What this does not say.** That `dtv_cow=1 dtv_root_rw=1` is enough to reach 160 services on the
  card: that boot is the 2026-12-08 log, not tonight's. The pair is necessary; the keybag file's
  presence is the other half, and it is a state of security the author decides on (Q94). No keybag
  was written in this mission.
- **Two root differences found on the way**, and they matter for any QEMU reproduction of the card:
  the G1b image carries neither the mount shim nor the system keybag (both are card-time steps), and
  its `/usr/libexec/mobile_obliterator` is a stub — the pruned root replaced a file the boot task
  executes, so a G1b boot cannot go past `finish-obliteration`. The full root
  (`~/dev/darwintv-apple/root/tvos-root.img`) has the real binary.

## Palier 2 — not run

The mission's §5 says the local neutralisation of the `EndpointSecurity` boot task (road (c) as a
one-boot diagnostic) is **not authorised** while that line says otherwise. Nothing was neutralised
and no boot task was removed.

## Palier 3 — the kernel at the macOS kext ABI

Two patches, both off unless the build asks for them.

- **0095 `libkern, makedefs: the macOS kext vtable ABI, as a build variant`.**
  [VERIFIED: `libkern/libkern/c++/OSMetaClass.h`, `makedefs/MakeInc.def`] A build that passes
  `DTV_KEXT_ABI_MACOSX=1` compiles every kernel source with `-DDARWIN_TV_KEXT_ABI_MACOSX`; the
  header then sets `APPLE_KEXT_VTABLE_PADDING` to 1 and, with it, `APPLE_KEXT_ALIGN_CONTAINERS` to
  1 — the pair Apple ships on arm64. `XNU_TARGET_OS_OSX` is not touched, and `PLATFORM` stays
  `iPhoneOS`: this is a variant of this port's build, not a platform of Apple's.
- **0096 `config, kern: the export surface of a kernel at the macOS kext ABI`.**
  [VERIFIED: `config/Private.arm64.darwintv.exports`, `config/Makefile`,
  `bsd/kern/kern_csr_nvram.c`, `bsd/conf/files`, `bsd/kern/kern_csr.c`, `osfmk/kern/kalloc.c`,
  `config/Unsupported.arm64.MacOSX.exports:42-43`] The variant's export list carries the 394
  `_RESERVED*` names of Apple's own arm64 macOS lists, the fifteen entry points, and the two alias
  lines of macOS's Unsupported list, `_kalloc:_kalloc_external` and `_kfree:_kfree_external`.
  Fourteen of the fifteen are already in this tree's objects (`bsd/kern/kern_cs.c`,
  `bsd/vfs/vfs_bio.c`) and were dropped only for want of a list that names them; `_csr_check` is not
  compiled at all, because `bsd/conf/files:395` asks for the option `CONFIG_CSR` and
  `config/MASTER.arm64.bcm2712` does not set it. `bsd/kern/kern_csr_nvram.c` compiles Apple's own
  `kern_csr.c` for the variant — its device-tree branch, the arm64 one.
- **The proofs the mission asks for.**
  - [VERIFIED: `nm` of the padded `mach.release.bcm2712`, `xnu-8796.141.3-63-g7b77c61`] The padded
    kernel has **427 `_RESERVED*` symbols in its global table** (455 exist in the link; the rest stay
    local for want of a name in a list) and **all seventeen** entry points: `_kalloc`, `_kfree`,
    `_csr_check`, `_bufattr_delayidlesleep`, `_cs_vm_supports_4k_translations`, the seven
    `_csfg_get_supplement_*` and the five `_csproc_*`.
  - [VERIFIED: two builds of the same tree, `nm -g --defined-only | sort -u`, `diff`] The embedded
    build's exported set is **5,815 names before the series and 5,815 after, diff empty**, and the
    kernel binary has the same size, 10,477,440 bytes. The variant is a build, the default is
    untouched.
  - [VERIFIED: `~/dev/scratch/m4/work/m4-abi-mock2.log`] The padded kernel **boots under QEMU to
    process 1** on the smallest root that needs no prelinked kext (`rd=md0`, `tools/init/rootfs.img`):
    `BSD root: md0`, `launchd: process 1, pid 1; 4 programs`, `launchd: 0 of 4 programs failed`,
    `dtv#`, and two typed commands answered (`dtv-echo: argv[1] = M4-PADDED`, `= 63-g7b77c61`).
- **The wall that was not written.** The mission expected a part of the tree to refuse the padding.
  [VERIFIED: the two builds] The tree compiles and links with it, 0 undefined symbols. The 24
  `OSMetaClassDeclareReservedUnused` declarations of the tree that have no
  `OSMetaClassDefineReservedUnused` beside them are of four classes that live in kexts (AppleMacIO,
  AppleMacIODevice, AppleNMI, ApplePlatformExpert) and of `OSMetaClass`, whose eight slots are
  defined by hand (`libkern/c++/OSMetaClass.cpp:469-504`); none of them is instantiated in this
  kernel, so none is a hole in a vtable here.
- **A build-hygiene fact that cost a build**: `make` does not track a changed `CFLAGS`. Switching
  `DTV_KEXT_ABI_MACOSX` between two runs of the same object tree leaves the previous variant's
  `all-kpi.exp` and its objects in place, and the link then reports `IOWorkLoop::_RESERVEDIOWorkLoop2()
  referenced from <initial-undefines>`. A variant needs its own `BUILD/obj/<config>` or a discarded
  one; the patch's message says so.
- **The `_csr_check` attempt that failed, kept for the record**: including `kern_csr.c` with
  `CONFIG_CSR_FROM_DT 0` stops at `kern_csr.c:272`, `no member named 'flags' in 'struct boot_args'`
  — the NVRAM flavour is x86's. The device-tree flavour compiles; its syscall tail
  (`struct csrctl_args`) does not, because `syscalls.master:743` generates that struct only where
  `CONFIG_CSR` is set, so the tail is now guarded by `#if CONFIG_CSR` (a no-op for every
  configuration that compiles the file today).

## Palier 4 — the prelinker of ours: why a tool, what it measures, and the two walls of the gate

The mission leaves the choice to the kit's licence. [VERIFIED: `LICENSE` of the kit] XnuPrelink is
BSD-2-Clause-Patent: a fork would be legal with its notice. It is not what this repository can
deliver: `third_party/refs/` is git-ignored (`.gitignore:24`), so an extension of the kit would
live outside every commit, every review and `make check`. The tool therefore goes under
`tools/prelink/` (nine modules, 47 tests on synthetic fixtures, `tests/prelink_fixtures.py`), written
to the specification the kit documents — an honest reading of a BSD-2-Clause-Patent reference, never
committed and never copied.

**What it does.** A non-fileset kernel whose five coalesced segments are empty, and an `MH_FILESET`
collection: it closes the `--root`s over `OSBundleLibraries` (the `com.apple.kpi.*` entries are
interfaces, not modules), inverts the `com.apple.kernel` `LC_SYMTAB` address→name so that every
pointer site is named, places the closure's `__TEXT`/`__TEXT_EXEC`/`__DATA_CONST`/`__DATA` into
`__PRELINK_TEXT`/`__PLK_TEXT_EXEC`/`__PLK_DATA_CONST`/`__PRELINK_DATA` at one delta for the whole
closure, rewrites every chained-fixup site of format 8 (target inside the closure → translated;
target in `com.apple.kernel` → the address of the same name in our kernel; otherwise listed), rebuilds
`__PRELINK_INFO` and `_PrelinkLinkKASLROffsets`, adds the `__PRELINK_TEXT,__macho_list` index, and
re-reads the image it wrote before returning it.

**The reports, measured twice (once by the tool's author, once by me).**

- [VERIFIED: `python -m tools.prelink … --root com.apple.filesystems.hfs.kext --root
  com.apple.filesystems.hfs.encodings.kext --root
  com.apple.AppleFSCompression.AppleFSCompressionTypeZlib --allow-missing`] 3 modules, 12 extents,
  **2,685 pointer sites** (1,167 into the closure, 1,503 into our kernel, 755 distinct kernel names),
  **15 unresolved**: `_dqfileclose`, `_dqfileinit`, `_dqfileopen`, `_dqflush`, `_dqget`,
  `_dqhashinit`, `_dqisinitialized`, `_dqlock`, `_dqreclaim`, `_dqrele`, `_dqsync`,
  `_dqsync_orphans`, `_dqunlock`, `_qf_get`, `_qf_put`. They are the quota subsystem: `bsd/vfs/
  vfs_quota.c` is `optional quota` (`bsd/conf/files:135`) and this board's configuration sets no
  `QUOTA` (`config/MASTER:132`), so this kernel has no `dq*` at all. The tool leaves those 15 sites
  at their collection addresses and names them; whether a boot reaches one is the gate's question.
- [VERIFIED: the same tool, `--root com.apple.iokit.EndpointSecurity`] **11 modules, 45 extents,
  18,088 sites, 1,087 distinct kernel names, and 0 unresolved.** The whole closure of
  `EndpointSecurity` binds against the export surface patch 0096 added — the 168 names M3 counted as
  missing are all there. That is palier 5's premise, measured before any boot.

**The gate of palier 4.3, attempted once, and the two walls it found.**

- [VERIFIED: `~/dev/scratch/m4/work/m4-gate-hfs2.log`] First boot, the card's own line
  (`dtv_cow=1 dtv_root_rw=1 rd=disk0s2 -s`), phys base `0x41000000`: the kernel boots with the
  prelinked image and stops at
  `panic: kalloc_type_view_parse: No support for non-split seg KCs @kalloc.c:1155`. **Measured
  cause**: Apple's tvOS 16.6 kernelcache declares `LC_SEGMENT_SPLIT_INFO` on each of its 150 kext
  headers; Apple's arm64e collection of macOS 13.5 declares it on **none** of its 357. XNU required
  it while walking the kext headers of `__PRELINK_TEXT`, although the stride it serves is not used
  when a sparse index names every header. Patch 0097 lifts the refusal for a sparse prelink alone.
- [VERIFIED: `~/dev/scratch/m4/work/m4-gate-hfs3.log`, patch 0097 in the image] Second boot: the
  panic is gone, and all three kexts fail to load with the next wall, named:
  `Kext com.apple.filesystems.hfs.encodings.kext - page 0xfffffff00c198000 is not backed by physical
  memory`, then `start failed (result 0xdc008007)`, `failed to load (0xdc008017)`, the same for the
  other two, then `Couldn't alloc class "com_apple_filesystems_hfs"` and
  `dtv root: the root of the disk of DarwinTV could not be mounted read-write (error 22)` in a loop.
  The page is the closure's `__LINKEDIT`: in this collection every kext's `__LINKEDIT` is a slice of
  one 19 MB region (`com.apple.kernel`'s), the tool does not place it, and `OSKext::start()` reads it.
  **What the gate needs next**: place that region, once, into the kernel's empty `__PLK_LINKEDIT`
  segment (it exists: `otool -l` of the padded kernel), and re-run the gate. That is one more family
  in `tools/prelink/layout.py` and `emit.py`, with one more test.

**What the tool does not do yet, and the record of the one bug I fixed in it**: the emitted
`__PRELINK_INFO` declared a filesize of its aligned size while the file stopped at the payload's last
byte, so `tools.payload pack` refused the image (`segment __PRELINK_INFO extends past the file`); the
emitter now zero-fills to the declared size and its own verification checks that no segment claims
more than the file holds. Two deviations the tool takes deliberately, both reported and both
refusable with a flag: a module is not 16 KiB aligned (the collection does not align them and one
delta is mandatory — `--require-aligned-modules` refuses instead), and `IOStorageFamily`'s
`__LINKINFO` goes to `__PLK_LINKEDIT` rather than stretching `__PLK_DATA_CONST` into `__PLK_TEXT_EXEC`.


## Palier 5 — not reached, and the wall it will start with

Nothing of the closure was prelinked, so nothing is measured about AMFI or Sandbox here. What
follows is the wall the mission asks to be written as it falls, and it has not fallen:
[SPECULATION: the argument of the mission, §4 palier 5] the closure brings AppleMobileFileIntegrity,
Sandbox, Quarantine, AppleImage4 and CoreTrust; our root is made of binaries rewritten by
`tools.pacstrip` and ad-hoc signed, whose cdhashes are in no Apple trust cache. The first of the two
to refuse an exec will be named with its check (cdhash, trust cache, entitlement, MACF policy) and
with the argument that would make it permissive — and that argument will not be set: it is a
security subsystem switched off, and the mission's §5 reserves that decision to the author.

## Palier 6 — not run

The bench was not declared free for this mission (`NEXT_TASK.md` §5) and no physical gesture was
made: no power cycle, no TFTP deployment, no card written, no EEPROM touched. The card of macOS
stays in the Pi 5, and the plug is off.

## What this note does not claim

- That the tvOS card boots multi-user again: the pair of arguments is measured to decide the mount
  and the `fsck` task on the board's logs and under QEMU, and the read-write mount is what the boot
  of 2026-12-08 had; no boot on the board was run.
- That the padded kernel hosts a kext: it boots to a shell and its symbol table has the names a
  macOS kext binds to; no kext was loaded into it.
- That the prelinker works: it is written and its closure is measured; the gate of palier 4 (a
  mounted macOS HFS+ on the padded kernel) has not been passed.

## Sources

- This repository: patches 0095 and 0096, `docs/patches.md`, `docs/facts.md`,
  `docs/open-questions.md` (Q107, Q108), `logs/uart_20261208-223921.log`,
  `logs/uart_20261211-052110.log`.
- The QEMU bench of this mission, outside the repository: `~/dev/scratch/m4/run.py`,
  `cardboot.py`, `mockboot.py`, and `~/dev/scratch/m4/work/m4-q108-{a,a4,ro,rw,b,b1}.log`,
  `m4-abi-mock{,2}.log`.
- Apple, read locally and never in the repository: the arm64e collection
  `~/dev/darwintv-apple/macos135/kc-mac14g.bin`, the tvOS 16.6 kernelcache of
  `~/dev/darwintv-apple/extract/`, the roots of `~/dev/darwintv-apple/root/`.
- UniXNU's kit `XnuPrelink`, read as the specification of the coalesced path:
  `third_party/refs/UniXNU__UniXNU/kits/XnuPrelink/` (`emit_prelink.py`, `native_prelink.py`,
  `kc_image.py`), BSD-2-Clause-Patent, never committed.
