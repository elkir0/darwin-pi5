<!-- Read-only study of 2026-12-15 written for ADR 0023 by a research agent; kept as it was handed back, home paths shortened. -->

# The OnePlus Pad 2 Pro port's security kexts, APFS root and kernel collection, read for darwin-pi5 (2026-12-15)

Read-only study of `yzddmr6/onepluspad-2pro-macos` at `5c7882b` (v0.10.1), checked out at
`third_party/refs/yzddmr6_onepluspad-2pro-macos-5c7882b/` (abbreviated **OPP/** below), against
darwin-pi5 `macos-27` (abbreviated **D/**, our XNU tree **X/** = `third_party/xnu`, branch
`darwintv-12377`). It continues `docs/research/2026-12-14-oneplus-pad-series-map.md` (the "map
note") and does not repeat its tables. Series numbers `#n` are positions in
`OPP/kernel/patches/xnu-12377.121.6/series`, as in the map note.

Nothing of either project was built or run. Three read-only measurements were made with scripts
written for this note (in the scratchpad, `tools/kcinfo.py`, `tools/classify.py`) over our own copy
of macOS 27.2.1's collection `~/dev/darwintv-apple/macos27/extract/kc-vma2-27.2.1.bin`: closure
sizes, segment protections and an instruction-class count. They are marked **[measured]**.

Newer upstream: a shallow clone of `0.11.0` (`50d5355`, 2026-12-15) was diffed against `5c7882b`.
Every file this note relies on is byte-identical there (`tools/build-support/kc/`, `kernel.py`,
`image/apple_trust.py`, `image/trust_gate.py`, `image/macho_inventory.c`, `image/system_disk.py`,
`image/build_volumes.py`, `image/system-cryptex.sh`, `kernel/config/desktop-kc-keep.txt`,
`boot/darwin/`, `boot/adt/`). 0.11.0 only adds two drivers to `collection.py:24-26`'s module list,
drops `vm_compression_limit` from `tools/boot-build-kc.py:21`, and appends ten `local/` patches
(VM/compressor, cache info, SSBS, inner-shareable, and `arm64-commpage-crypto-from-isar0.patch`, §6).

Licences, unchanged from the map note: tools and image code BSD-2-Clause-Patent; every XNU patch
APSL-2.0; **`OPP/image/apfs-tools/` is GPL-2.0-or-later** (`OPP/image/apfs-tools/ORIGIN.toml:5-6`,
imported from Droid-VM/macOS-DroidVM): read only, never copied.

## 0. Corrections to the map note

1. **#2 is not "merge scaffolding, n/a".** `droidvm/0002-merge-our-port-diff-…patch` (6,100 lines)
   carries most of what this note is about: the libTrustCache headers (`:206-1358`, later replaced by
   KDK headers in #3), the explicit APFS kext load before `vfs_mountroot` (`:1677-1690`, `:1784`), the
   owner chain that mounts Preboot/Data before launchd (`:2017-2250`), the owner boot manifest
   (`:4325-4378`), and the permissive MAC filters that #40 later removes (`:5911-6100`).
2. **The 0106 AMFI wall is probably not a layout wall.** See §3.2: in XNU, security extensions start
   in `mac_policy_initmach()` before `machine_lockdown()`; our `m5-v21c` log shows AMFI starting
   *after* `MAC Framework successfully initialized` (i.e. after `bsd_init` began), which is an
   ordering problem, not something only a fileset KC avoids.
3. **The map note's "risk: prelink size (Q135)" does not grow with this closure** [measured, §1.9].

## 1. How they build their kernel collection, and what our prelink lacks

### 1.1 The scheme: Apple's collection as a donor, their kernel dropped into its holes

They do not relink Apple's kexts from objects. They take Apple's own `MH_FILESET` kernel collection
of macOS 27.3 (26C5035r), `kernelcache.release.mac17j` (Mac17,x; `OPP/pins/kernel-build.lock.toml:38-41`),
keep the kexts of the keep-list **at the donor's addresses**, zero the dropped ones and Apple's kernel,
and copy their source-built kernel into Apple's kernel slots:

- `OPP/tools/build-support/kc/kc-build.py:3-14` (docstring): kept kexts "stay exactly where they are";
  the whole collection then moves by one shift to `VM_KERNEL_LINK_ADDRESS` (`:31`, `:136`), file offset
  = vmaddr − base.
- The kernel is *linked* at final addresses inside the donor's holes: `kc27-layout.py:3-13` computes
  `-segaddr` for each kernel segment (its `__TEXT` grows into `__PRELINK_TEXT`, `__TEXT,__cstring` is
  renamed into `__TEXT_EXEC` to fit, `:26-33`, `:96-111`); the resulting offsets are pinned
  (`OPP/pins/kernel-build.lock.toml:66-84`) and passed to the XNU link
  (`OPP/tools/build-support/kernel.py:178-200`; the makedefs hook is droidvm #7,
  `droidvm/0007-…patch:97-110`, `XNU_KC_SEGADDRS`).
- Kernel build: arm64e, DEVELOPMENT, BCM2837 machine file, `-DXNU_TARGET_OS_OSX` with the iPhoneOS SDK
  and KDK 26.5.2 headers (`kernel.py:108-109`, `:185-200`; `OPP/pins/kernel-build.lock.toml:18-21`;
  the builder's `k27/x12377/build-kernel.sh:25-26` at Droid-VM/macOS-DroidVM `854aac22`, read through
  the GitHub API, sets `KERNEL_CONFIGS=DEVELOPMENT`). Link flags `-no_fixup_chains -threaded_starts_section`
  (`kernel.py:190`).
- Driver: `OPP/tools/build-support/collection.py:398-459` → `normalize-bluetooth-codeless.py` →
  `evict()` (`:306-395`, moves kept kexts' `__TEXT_EXEC` out of the way where the bigger kernel
  overlaps it, rewriting ADRPs, chained targets, symbols and `LC_FUNCTION_STARTS`) → `kc27-layout.py`
  (check) → `kc-build273.py` (wrapper, `:38-80`) → `kc-build.py` → `compact-kc-linkedit.py` →
  `verify_bluetooth_stack()` and `readback()` (`collection.py:119-140`: every `OSBundleLibraries` entry
  present, every keep-list bundle present, no overlapping segments).

### 1.2 Closure and KPI resolution

- Closure: keep-list (`OPP/kernel/config/desktop-kc-keep.txt`, 36 roots) plus every native driver's
  `libraries`, closed over `OSBundleLibraries`, minus kexts a native driver `stands_in_for`
  (`kc-build.py:121-130`, `:147-155`).
- References from kept kexts into Apple's kernel are recovered **by symbol name** (the kexts carry no
  relocations, `kc_reloc.py:1-10`): direct `b/bl` into the old kernel are retargeted instruction by
  instruction (`kc_reloc.py:74-97`, exact symbol only; a branch that hits no symbol is data and is
  skipped, `:78-87`); chained pointers into the old kernel are remapped by name, **with symbol+offset
  allowed** (`kc_reloc.py:39-54`, `kc-build.py:240-244`, interior uses printed at `:221-222`). A name
  must be defined exactly once in the new kernel (`kc_reloc.py:47-54`), else the build stops
  (`kc-build.py:210-211`). ADRP into the kernel's pages is only reported: none in the 217 kexts of 26.5
  (`kc_reloc.py:8-9`, `:94-96`).
- KPI pseudo-kexts (`com.apple.kpi.*`, `OSKernelResource`) are carried over from the donor's
  `__PRELINK_INFO` unchanged (`kc-build.py:447-448`), so version checks see 27's KPI versions.
- KPIs 27's kexts bind that `xnu-12377` lacks are defined in the kernel: `bsd/kern/k27_compat.c`
  (#26, `droidvm/0026-…patch:23-189`; #27 adds `IOService::CallPlatformFunction`; #110 adds
  `k27_sandbox_sysctlbyname`). See §3.1 and the comparison with our 0129 in §7.
- A native kext may stand in for an Apple kext: every pointer and branch of the kept kexts into the
  stood-in kext is rebound by name to the stand-in's symbol (`kc-build.py:606-650`).

### 1.3 GOT-slot rebinding

`KEPT_POINTER_REBINDS` (`kc-build.py:40`, applied `:245-251`): a list of (site, kernel symbol); the
site keeps its PAC fields and gets another target. Two are used:

- AMFI's single chained pointer to `_PAGE_SHIFT_CONST` → `_k27_amfi_page_shift` (= 31)
  (`kc-build273.py:25-35`, `:55-58`; #37, `droidvm/0037-…patch:23-30`). Needed only because their
  kernel has 4 KiB pages (see §3.1).
- Sandbox's single chained pointer to `_sysctlbyname`/`_kernel_sysctlbyname` →
  `_k27_sandbox_sysctlbyname` (`collection.py:35-36`, `:59-75`; #110). The finder refuses unless
  exactly one site lies in the kext's segments (`collection.py:65-68`).

### 1.4 vtable / ABI padding

- The kernel gets Apple's kext vtable padding by compiling with `-DXNU_TARGET_OS_OSX`
  (`kernel.py:109`, `:198`); our equivalent is the `DARWIN_TV_KEXT_ABI_MACOSX` variant (D/
  `patches/0095-…`, `0096-…`).
- Their own kexts derived from Apple classes are checked slot by slot against the base class's chained
  vtable (`kc-build.py:653-683`, `check_vtable`; e.g. `NativeRamBlock` vs `IOBlockStorageDevice`, 326
  slots, `OPP/drivers/common/ramblock/NativeRamBlock.json` "vtable"). `check-family-abi.py:3-13`
  compares families across two collections; `kc-vtable.py` and `ptrauth_disc.py` are diagnostics.

### 1.5 Chained fixups

- Input: the donor's `LC_DYLD_CHAINED_FIXUPS`, format 8 (`DYLD_CHAINED_PTR_64_KERNEL_CACHE`) only,
  single-start pages only (`fileset_kc.py:86-115`, `:97-98`, `:104-105`).
- The kernel's own arm64e threaded rebases (`__TEXT,__thread_starts`) are decoded, binds refused
  (`kc-build.py:89-118`), and re-encoded with the kexts' sites as format-8 chains per 16 KiB page of
  `__DATA_CONST` and `__DATA` (`kc-build.py:409-531`; targets must sit in a 1 GiB window, `:412-413`).
  XNU's fileset path only runs `kernel_collection_slide()` (X/`osfmk/arm/arm_init.c:264`).
- `kmod_info.address` is the one raw absolute address per kext and is shifted by hand
  (`kc-build.py:552-557`); headers, symbols and `__PRELINK_INFO` addresses are shifted (`:439-441`,
  `:814-841`).

### 1.6 Two byte patches inside Apple's code

- **FIPS re-seal** (`kc-build.py:720-731`, called per kept kext at `:218`): corecrypto's POST checks
  HMAC-SHA256, key = one zero byte, of the kext's `__TEXT_EXEC,__text` against
  `__TEXT,__fips_hmacs`; the collection builder fills that value after layout (their comment cites
  `fipspost_get_hmac.c`, `hmacfiletool`). Since retargeted branches change `__text`, they recompute and
  write the 32 bytes. [measured] In 27.2.1 the only module with such a section is
  `com.apple.kec.corecrypto` (`__TEXT,__fips_hmacs`, 0x20 bytes).
- **CoreEntitlements stack check** (`kc_reloc.py:100-121`): the 6-instruction idiom
  `sp & ((1<<PAGE_SHIFT_CONST)-1) < 128` is turned into a comparison that never holds. 4 KiB-page
  specific (their stacks sit 4 KiB above an aligned boundary). n/a for us: our kernel stack is 16 KiB
  (X/`osfmk/mach/arm/vm_param.h:388-395`: 4×4096 bytes without KASAN/DEBUG; X/`osfmk/kern/stack.c:162`,
  guard pages `:193`) on 16 KiB pages, which is Apple's case.

### 1.7 Resulting size

Not stated in the tree. Bounds: the collection is a flat image whose segments run to `__LINKINFO` at
offset `0x5d3c000` (~93 MiB, `OPP/pins/kernel-build.lock.toml:84`) plus a compacted `__LINKEDIT`
(`compact-kc-linkedit.py:3-17`: ~25 MB of dropped kexts' symbols removed, "the RAM image has to stay
under the UEFI's 256 MiB kernel region"); the boot image is capped at 240 MiB
(`OPP/tools/boot-build-kc.py:244-246`). The dropped kexts' space stays as zeros in the file
(`kc-build.py:157-164`), so the size is the donor's span whatever the keep-list.

### 1.8 Comparison with `tools/prelink`

| Function | OPP | darwin-pi5 |
|---|---|---|
| Output container | `MH_FILESET` KC, kexts in place, one shift (`kc-build.py:3-14`) | legacy prelinked `MH_EXECUTE`, closure moved rigidly into `__PRELINK_TEXT`/`__PLK_*` (D/`tools/prelink/layout.py:1-11`, `:41-50`, `emit.py:1-28`) |
| Kernel | arm64e, linked into donor holes | arm64, our own link; closure appended (`emit.py:202-410`) |
| Pointers | format-8 chains, auth bits kept (signed at boot by PAC kernels) | rewritten to plain 64-bit addresses + `_PrelinkLinkKASLROffsets` (`emit.py:623-660`) |
| Branches into kernel | by name, exact | by name, exact (`emit.py:733-…`) |
| Pointer into the middle of a kernel symbol | allowed, logged (`kc_reloc.py:39-54`) | **refused** (`emit.py:686-693`) |
| GOT rebind per kext | yes (`kc-build.py:245-251`) | **no** |
| FIPS HMAC re-seal | yes (`kc-build.py:720-731`) | **no** (Q110) |
| PAC instructions | untouched (PAC hardware) | rewritten (`tools/prelink/pac.py:42-59`, `--rewrite-pac`) |
| Data words inside `__text` | branch-looking words that hit no symbol are skipped (`kc_reloc.py:78-87`) | explicit `--data-word` list (D/`kexts/README.md:58-66`) |
| Own kexts | in-tree static linker for arm64e objects (`kc_native.py:1-40`) + vtable check | `ld -kext` at planned addresses (ADR 0020, `tools/prelink/external.py`) + `tools/kexthdr check` |
| Stand-in kexts by name | yes (`kc-build.py:606-650`) | no |

### 1.9 What we lack for apfs + sandbox + AMFI + AppleImage4 + quarantine

[measured] On `kc-vma2-27.2.1.bin`, our current 11-root closure (D/`kexts/README.md:58-66`) is 33
modules and **already contains** `AppleMobileFileIntegrity`, `AppleImage4`, `Image4`, `CoreTrust` and
`corecrypto` (as Q112 says). Adding the roots `com.apple.filesystems.apfs`,
`com.apple.security.sandbox`, `com.apple.security.quarantine`,
`com.apple.AppleFSCompression.AppleFSCompressionTypeDataless` (and `com.apple.kec.pthread`, which we
should *not* add, see §7) adds 7 modules: apfs (1.83 MiB mapped), sandbox (1.03), quarantine (0.05),
`AppleEffaceableStorage`, `AppleMatch`, Dataless, pthread. The per-family spans of the rigid move do
not change (TEXT 6.7, TEXT_EXEC 29.6, DATA_CONST 5.5, DATA 1.3 MiB before and after): every new module
lies inside spans the current closure already covers. **The image stays ~71.7 MiB** (D/
`kexts/README.md:74-75`): Q135 is neither better nor worse.

[measured] Instruction classes in the new and the security modules (our `tools/pacstrip` classifier):
apfs, sandbox, quarantine, AppleMatch, AppleEffaceableStorage, Dataless, AMFI, AppleImage4, Image4 and
CoreTrust have only RET/BR/BLR/PAC_REG/HINT_PAC words — **no `LDRAA_NO_EQUIV`, no LRCPC2/FCMLA/v8.3+
crypto** — so the rewrite covers them. corecrypto alone has 274 `V83_CRYPTO` words (SHA-512/SHA-3
class) and 21 `PSTATE` words.

Missing in our tool, in order of need:

1. **FIPS re-seal** of corecrypto after the PAC rewrite *and* the branch relocation (our corecrypto
   `__text` differs from Apple's on both counts; Q110 saw `-2074`).
2. **Per-module GOT rebind** (`MODULE:OLDSYM=NEWSYM`, exactly one site) for #110.
3. **Interior pointer targets** (symbol+delta), only if the new closure reports `kernel-symbol`
   failures inside a symbol; theirs needs it.
4. A way to keep each kext's `__DATA_CONST` writable until lockdown, **only if** §3.2's ordering test
   shows AMFI really starts after its segment is protected (in 27.2.1 every security kext's
   `__DATA_CONST` is `maxprot 3 / initprot 3`, [measured], so per-kext protection in
   `OSKext::setVMAttributes` alone leaves it RW).
5. Kernel KPIs: the k27_compat.c set our 0129 lacks (§7 item B1).

## 2. APFS as the root

### 2.1 Disk image (build side)

- Apple's OS container from the IPSW (`141-22233-021.dmg`, component `OS`; `OPP/pins/apple.lock.toml:197-212`)
  is copied into the main container of a GPT disk; an iBoot System Container (ISC) with
  `xART` and `Hardware` volumes is created beside it ("launchd's mount phase looks for [them] in a
  container of its own") (`OPP/image/system_disk.py:1-16`, `:52-58`, `:65-87`, `:108-120`).
- Data (role D), Preboot (B) and VM (V) are added to the main container; Data is grouped with the
  System volume (index 0) — only the System volume's group UUID changes (`system_disk.py:122-141`;
  offline volume addition by GPL code `image/apfs-tools/scripts/apfs-add-volumes.py:1-20`).
  Volume UUIDs are fixed (`OPP/image/build_volumes.py:40-45`); `trust_gate.py:99-106` reads roles
  System 0x1, Preboot 0x10, Data 0x40.
- Cryptexes are not grafted: the OS cryptex is **unpacked** into `Preboot/Cryptexes/OS` (minus x86 and
  AOT caches) and the App cryptex into `Preboot/Cryptexes/App`, where the System volume's
  `/System/Cryptexes/*` links point (`OPP/image/system-cryptex.sh:6-29`; `build_volumes.py:4-8`);
  `--cryptex-in-system` (off by default) lays the OS cryptex over the System volume instead.
- The System volume is otherwise untouched (`OPP/docs/ARCHITECTURE.en.md:56`, `:100`).
- macOS hosts can build only the project image; the system disk is built on Linux in a QEMU guest
  with the Linux APFS driver (`OPP/image/apfs_macos.py:1-8`, `OPP/docs/BUILD.en.md:16`).

### 2.2 Kernel side: how the root mounts

- **Block device → IOMedia.** Their `NativeRamBlock` is an `IOBlockStorageDevice` subclass linked
  against Apple's `IOStorageFamily` (`OPP/drivers/common/ramblock/NativeRamBlock.json`: libraries,
  vtable check; `NativeRamBlock.cpp:91`, `:840`, `:918-938`). Apple's IOStorageFamily supplies the
  rest: [measured] its 27.2.1 personalities are `IOBlockStorageDriver`, `IOGUIDPartitionScheme`,
  `IOFDiskPartitionScheme`, `IOApplePartitionScheme`, `IOAppleLabelScheme`, `IOMediaBSDClient`. APFS's
  personalities match IOMedia by content hint (container `7C3457EF-…`, ISC `69646961-…`, recovery) and
  also **a whole-disk IOMedia** (`AppleAPFSContainerSchemeWholeDisk`, `Whole = true`), and the kext
  itself on `IOResources`; `OSBundleRequired = Local-Root`.
- **APFS loaded before mountroot:** `offline-apfs-load=1` makes `bsd_init` call
  `OSKextLoadKextWithIdentifier("com.apple.filesystems.apfs")` right after `vfsinit()` and check that
  the `apfs` vfs registered (#2, `droidvm/0002-…patch:1677-1690`, `:1784`; DEVELOPMENT/DEBUG only).
- **Root selection:** `/chosen/root-matching` = an IOMedia match on `UUID` = the System volume's UUID
  (`OPP/boot/adt/unixnu/devicetree.py:332-335`; value `OPP/boards/erhai/board.toml:7`).
- **Seal / root-hash:** not authenticated. `rootauth=0` skips `FSIOC_KERNEL_ROOTAUTH` (#8,
  `droidvm/0008-…patch:26-35`, BCM2837 only) and `/chosen/asmb/lp-sip1 = 1` gives
  `CSR_ALLOW_UNAUTHENTICATED_ROOT` (`board.toml:36-43`; X/`bsd/kern/kern_csr.c:224-228`). The
  `XNU_OWNER_ROOT_AUDIT/TRUST` alternative in #2 (`droidvm/0002-…patch:1847-1880`) is not built (not
  in `kernel.py:185-188`'s flags), and its "verified block" check returns 1 for every device
  (`droidvm/0008-…patch:143-146`). **No snapshot mount, no `root-snapshot` handling: not found.** The
  live System volume is mounted read-only. The IPSW's `SystemVolume` root hash
  (`Firmware/141-22233-021.dmg.aea.root_hash`, 229 bytes) is pinned (`OPP/pins/apple.lock.toml:63-72`)
  but nothing in `tools/`, `image/` or `boot/` reads it (searched): it is the object a real boot
  chain would give APFS to verify the seal, and the place to start if the seal is ever checked. `SECURITY.en.md:9` says it: no sealed boot can be claimed.
- **Before launchd** (`load_init_program`, kern_exec.c, DEVELOPMENT only — `#error` on RELEASE,
  `droidvm/0002-…patch:2017`, `:2177`, `:4325`):
  - Preboot, found by `/chosen/owner-preboot-uuid` (`board.toml:18-19`), mounted read-only at
    `/System/Volumes/Preboot`, marked a system mount, and launchd told
    `DYLD_SHARED_CACHE_DIR=/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld`
    (#135, `local/bsd-mount-the-Preboot-volume-…patch:94-132`, `:190`). That directory is already in
    our tree's allowed list (X/`bsd/vm/vm_unix.c:763-766`).
  - Data, by UUID (`XNU_OWNER_DATA_VOLUME_UUID`, #8 `:48-52`), at `/System/Volumes/Data` with macOS's
    layout (#39), real firmlinks into it (#38), system mount (#134).
  - The project image (their own userland, read-only APFS volume in the boot bundle) shown over its
    directories (#99).
  - libignition runs as on a Mac; `/chosen/boot-uuid` = the volume group UUID, as iBoot gives it
    (`board.toml:20-23`; #135 header `:15-29`).
- launchd's own mount phases still run and are logged (`stdio-log=apfs_boot_util`,
  `OPP/tools/build:1277-1278`).

### 2.3 Root-related boot-args and `/chosen`

| Item | Value | Where |
|---|---|---|
| boot-args | `native-ufs-root=1 offline-apfs-load=1 rootauth=0 data-persist=2 stdio-log=apfs_boot_util` (+ `project-image=1`) | `OPP/tools/build:1262-1278`; `OPP/tools/boot-build-kc.py:184-191` |
| `/chosen/root-matching` | IOMedia `UUID` = System volume | `devicetree.py:332-335`, `board.toml:7` |
| `/chosen/boot-uuid` | volume group (= Data) UUID | `board.toml:20-23` |
| `/chosen/owner-preboot-uuid` | Preboot UUID | `board.toml:18-19` |
| `/chosen/boot-manifest-hash` | 48 zero bytes (replaced at boot, §4) | `board.toml:31-32` |
| `/chosen/crypto-hash-method` | `sha2-384` | `board.toml:17` |
| `/chosen/osenvironment` | `main` | `board.toml:16` |
| `/chosen/asmb/lp-sip0`, `lp-sip1` | 2 (SIP filesystem protection off), 1 (unauthenticated root) | `board.toml:36-43`; X/`bsd/kern/kern_csr.c:189-193` |
| `/chosen/ephemeral-storage` | 1 when the Data volume is not persistent | `devicetree.py:336-337` |
| `/chosen/memory-map/{PackedRAMDisk,TrustCache}` | 16-byte slots the loader fills | `devicetree.py:344-348` |
| `/defaults/vmm-present` | 0 | `board.toml:45-47` |
| NVRAM | empty V3 bank; loader sets only `MLB`/`ROM` | `devicetree.py:23-51`; `OPP/boot/darwin/DarwinLoader.c:231-237` |

No APFS-specific NVRAM variable was found.

## 3. AMFI

### 3.1 What lets Apple's 27 AMFI start on their xnu-12377

1. **The collection layout and the boot order.** Security extensions (`AppleSecurityExtension = true`:
   [measured] AMFI, Sandbox, AppleImage4, Image4, CoreTrust, quarantine, AppleSystemPolicy in 27.2.1)
   are loaded by `KLDBootstrap::loadSecurityExtensions()` (X/`libsa/bootstrap.cpp:505-556`) from
   `mac_policy_initmach()` (X/`security/mac_base.c:365-378`, called at X/`osfmk/kern/startup.c:831-832`),
   before `trust_cache_init` (`startup.c:866-876`) and `machine_lockdown()` (`startup.c:895-896`),
   which is where `arm_vm_prot_finalize()` makes kext `__DATA_CONST` read-only
   (X/`osfmk/arm64/arm_vm_init.c:1720-1722`). In a fileset, OSKext does not protect kext segments at
   all (X/`libkern/c++/OSKext.cpp:8032-8036`). So AMFI writes its `mac_policy_conf` while it is still
   writable. No patch of theirs touches `mac_policy_register`, `amfi_interface_register` or `mac_late`
   (searched: none).
2. **The amfi_t v5 layout (#31):** `TrustCacheInterface_t` gains `queryWithLength` at its end
   (`droidvm/0031-…patch:22-46`); without it everything after `TrustCache` in `amfi_t` (OSEntitlements,
   MTE) is 8 bytes off, which on their PAC cores panicked in `IOCurrentTaskHasEntitlement`
   (`:6-8`). On our core the same error is a silent call to the wrong function.
3. **Real KPI semantics (#26):** `csblob_get_cdhash_with_length` returns the 20-byte cdhash,
   `query_trust_cache_with_length` forwards 20-byte queries, the compilation-service functions forward,
   `image4_v2_*` answer 27's macOS stubs (8, or 3 for NULL) (`droidvm/0026-…patch:48-189`).
4. **Page shift (#37)** and the stack check (§1.6): 4 KiB-page fixes; n/a with our 16 KiB pages —
   `_PAGE_SHIFT_CONST` is exported (X/`config/Libkern.arm64.exports:3`) and is 14 on our kernel.
5. **The trust cache runtime is on:** the BCM2837 guard around `trust_cache_runtime_init()` /
   `load_static_trust_cache()` (#1, `droidvm/0001-…patch:647-655`) is opened by
   `-DXNU_NATIVE_TRUST_CACHE=1`, set by the builder (Droid-VM `k27/x12377/build-kernel.sh:15`, `:20`,
   default `XNU_TRUST_CACHE_RUNTIME=1`). The runtime needs Image4's interface registered first
   (X/`bsd/kern/kern_trustcache.c:582-592`), hence §4.
6. **MAC hook signatures:** #33 (`mpo_vnode_check_lookup_preflight` gains `int flags`, pass 0,
   `droidvm/0033-…patch:20-38`) and #43 (`mpo_reserved16` becomes `mpo_vnode_notify_end_rename_swap`)
   are Sandbox's (§5); none is AMFI's.
7. **Config:** `second_static_trust_cache` in `SECURITY_BASE`, library validation per signature as on
   a Mac (#104, `local/config-take-the-code-signing-…patch:1-22`, `:94-100`).

### 3.2 Our 0106 AMFI wall, re-read

`docs/facts.md:704` and `docs/security-debt.md:21` say `arm_vm_prot_finalize()` protects
`__PLK_DATA_CONST` "before any kext starts". The log they cite does not show that: in
`~/dev/darwintv-apple/m5/work/m5-v21c.log`, `MAC Framework successfully initialized` (line 94, printed
by `mac_policy_initbsd()`, i.e. inside `bsd_init()`, after `machine_lockdown()`) and the zlib kext's
start come **before** the AMFI fault (line 106, `far 0xfffffff008328d70` in AMFI's `__PLK_DATA_CONST`).
So in that boot AMFI was not started by `loadSecurityExtensions()` at `mac_policy_initmach()`, but later
(by IOKit matching or as a library of IOGPUFamily). The protection itself is Apple's and comes after
the right moment; our legacy layout is not the cause, because per-kext protection uses each kext's
`initprot`, and 27.2.1's AMFI `__DATA_CONST` is `3/3` [measured] (X/`OSKext.cpp:8097-8098`).

Test that decides it: one boot with AMFI's start enabled and OSKext logging (`kextlog=` with load
flags), checking for `Loading security extension com.apple.driver.AppleMobileFileIntegrity`
(X/`libsa/bootstrap.cpp:549-552`) before `mac_policy_initmach`/`machine_lockdown` in the bootstrap
log; if it is absent, find why our prelinked AMFI is not picked up there (its dependencies, AppleImage4
and corecrypto, whose starts 0106 skips, are the first suspects).

### 3.3 Boot-args

No `amfi=`, no `amfi_get_out_of_my_way`, no `cs_enforcement_disable` anywhere in the tree (searched).
`mac-amfi-launch-permissive` (drops AMFI launch-constraint denials and fatal verdicts, #2
`droidvm/0002-…patch:5940`, `:6005-6027`) survives #40 but is not set by their builds
(`OPP/tools/build:1262-1325`). AMFI-adjacent relaxations that are set: `k27-deny-exec=` for
`mobileactivationd`, `watchdogd`, `PerfPowerServices` (`OPP/tools/build:1268`, #35),
`panic_on_crash_disabled=1` (`:1269`), `acm_fastsim=1` (AppleCredentialManager in software,
`:1270-1273`). `SECURITY.en.md:10`: "Ad-hoc signed arm64 programs are supported" — through the trust
cache, below.

### 3.4 Trust caches

- **Format.** Version-2 modules: header `<u32 version=2, 16-byte UUID, u32 count>`, 24-byte entries
  `cdhash[20], hash_type, flags, constraint_category, reserved`; bundled as
  `trust_cache_offsets_t` `<u32 num_caches, u32 offsets[]>` followed by the modules
  (`OPP/image/apple_trust.py:41-47`, `OPP/image/trust_gate.py:252-311`; kernel side
  X/`bsd/kern/kern_trustcache.c:1167-1290`).
- **Apple's caches.** From the pinned IPSW: `StaticTrustCache` (IM4P type `trst`,
  `Firmware/141-22233-021.dmg.aea.trustcache`), `Cryptex1,SystemTrustCache` (`trcs`,
  `Firmware/141-22145-021.dmg.aea.trustcache`), `Cryptex1,AppTrustCache` (`trca`,
  `Firmware/141-22106-021.dmg.trustcache`) (`OPP/pins/apple.lock.toml:89-135`); the IM4P DER is unwrapped and the payload checked to be v2
  (`apple_trust.py:26-47`). Signatures are not checked by anyone.
- **Their own binaries.** The final disk's System, Preboot and Data volumes and the project image are
  mounted read-only and every Mach-O slice's best CodeDirectory is exported (`macho_inventory.c:1-2`);
  the cdhash is chosen in XNU's order SHA-384 > SHA-256 > SHA-256 truncated > SHA-1
  (`trust_gate.py:33-75`). Unsigned arm64 user code fails the build; GPU shaders, boot kernels and
  unselected x86 slices are listed apart (`trust_gate.py:274-301`). Every cdhash not already in
  Apple's caches goes into **one new module placed first** (`trust_gate.py:297-311`), with flags and
  constraint category 0.
- **Load order matters:** module 0 is loaded as the **static** trust cache, module 1 as the second
  static one when `CONFIG_SECOND_STATIC_TRUST_CACHE` allows it, every later module as an
  **engineering** cache, skipped unless `TRUST_CACHE_INCLUDE_INTERNAL_CODE` — which only DEVELOPMENT
  and DEBUG define (X/`kern_trustcache.c:1246-1266`; X/`bsd/sys/trust_caches.h:31-33`). Their kernel is
  DEVELOPMENT, so Apple's Cryptex caches (modules 2 and 3) load; on a RELEASE kernel they would be
  skipped. Their own binaries become platform binaries by sitting in the static cache.
- **Gate.** Before a bundle is written, every user Mach-O must be in the bundle's trust cache
  (`trust_gate.py:337-362`; `OPP/tools/boot-build-kc.py:254-259`).
- **Hand-off.** `BOOT.BIN` = four sizes + 1024-byte command line + KC + ADT + seed + trust cache
  (`boot-build-kc.py:229-235`). DarwinLoader copies the trust cache to a page after the seed and
  writes `(pa, size)` into `/chosen/memory-map/TrustCache` (`OPP/boot/darwin/DarwinLoader.c:200-201`,
  `:291-298`); `load_static_trust_cache()` reads that `DTTrustCacheRange` and hands each module to
  AMFI's `TrustCache.loadModule` (X/`kern_trustcache.c:1189-1205`, `:1270-1274`).
- libTrustCache is header-only for the runtime init (`trustCacheInitializeRuntime` is `static inline`,
  `droidvm/0002-…patch:240-252`; same in our copy
  `third_party/xnu-deps-12377/kdk/System/Library/KernelSupport/TrustCache/API.h:28-29`). They use KDK
  26.5.2's headers; ours are xnu-8796's (D/`scripts/xnu/deps.sh:73-77`, `:165-188`). The kernel
  allocates `TrustCache_t`/`TrustCacheRuntime_t` and AMFI's implementation fills them, so the two
  layouts must agree; whether 8796's `Types.h:238-325` matches 27's is **not determined here**.

## 4. AppleImage4 boot manifest and the corecrypto FIPS self-test

**Owner boot manifest (#32 with #2, #44, #135).**
1. At kext start the ADT already carries `/chosen/boot-manifest-hash` = 48 zero bytes
   (`board.toml:31-32`) and `crypto-hash-method = sha2-384` (`board.toml:17`). #32's comment says the
   placeholder is there "so that macOS 27's Image4 kext can initialize its magazine"
   (`droidvm/0032-…patch:23-24`). That this is what cures our `failed to get previous splat manifest
   hash: 19` (D/`docs/security-debt.md:18`) is the likely reading, **not shown** (the string is in
   neither tree).
2. In `load_init_program`, after the Preboot mount is accepted,
   `native_owner_publish_boot_manifest()` computes
   `SHA-384("VerifiedRoot.OwnerBootSet.v1\0" ‖ 0x01 ‖ SHA-384(root UUID text) ‖ 0x02 ‖ SHA-384(Preboot UUID text))`
   and sets `boot-manifest-hash` and `owner-boot-manifest-domain` in the IORegistry's `/chosen`,
   then reads it back through `IOGetBootManifestHash()` (#2 `droidvm/0002-…patch:4325-4378`; #32
   lets it replace the all-zero placeholder, `droidvm/0032-…patch:18-31`; UUIDs from the mounted root
   and `/chosen/owner-preboot-uuid`, #44 and #135). The per-volume "manifest digest" is the SHA-384 of
   the UUID string (`droidvm/0008-…patch:150-160`): an identity, not an authentication. Userland reads
   it as `kern.bootobjectspath`'s fallback (X/`bsd/kern/kern_sysctl.c:3190-3205`,
   X/`iokit/bsddev/IOKitBSDInit.cpp:545-575`).
3. Everything above is `#error` on RELEASE (`droidvm/0002-…patch:4325`).

**corecrypto FIPS (our Q110).** They do not skip the POST; they re-seal it (§1.6,
`kc-build.py:720-731`). This is exactly the "recomputed sealed value" Q110 names, and it is what
Apple's own collection builder does after layout. On our side the HMAC must be computed over the
final `__text` (after PAC rewrite and the 1,274 branch relocations). Our `-2074` (= `-74` − 2000,
integrity) fits a seal mismatch.

## 5. Sandbox

What the 27 Sandbox kext needs from xnu-12377, from their tree:

- **#33** the `flags` argument of `mpo_vnode_check_lookup_preflight` (Sandbox reads bits 0-4), pass 0.
- **#43** `mpo_reserved16` → `mpo_vnode_notify_end_rename_swap`, called after every rename swap;
  without it the first `RENAME_SWAP` returns to userspace with two rw locks held
  (`droidvm/0043-…patch:6-18`, `:26-55`, `:109-140`).
- **#110 + rebind:** Sandbox reads `kern.hv_vmm_present` once through `_sysctlbyname` and caches it for
  the `(system-attribute virtual-device)` predicate; the kernel answers 1 only through Sandbox's rebound
  GOT slot, so AMFI, IOCryptoAcceleratorFamily and userland still see 0
  (`local/k27-answer-kern.hv_vmm_present-…patch:9-55`; `collection.py:59-75`;
  `/defaults/vmm-present = 0`, `board.toml:47`). Why: WebKit/Chromium GPU-process profiles admit
  non-Apple GPU and decoder user clients through their virtual-device rules (`OPP/CHANGELOG.en.md:228`).
  It widens what sandboxed processes may open — a relaxation in ADR 0019's sense.
- **#40** the permissive MAC filters go; 27's Sandbox runs 27's profiles (`droidvm/0040-…patch:6-9`).
- Layout the profiles assume: Data at `/System/Volumes/Data` with firmlinks (#38, #39), no `MNT_UNION`
  on the root (#38 then #135), Preboot where macOS mounts it (#135).
- **#105/#106** `PRIV_WORK_INTERVAL` left to the MAC policies, macOS's CREATE2 selection.
- **#112** nullfs (App Translocation once quarantine is loaded).
- [measured] Sandbox's libraries in 27.2.1: AMFI, CoreAnalyticsFamily, IOStorageFamily, corecrypto,
  AppleMatch; quarantine's: CoreAnalyticsFamily, AppleMatch, Sandbox.

What the real kext provides that our stand-ins fake: the Mach message filter (0131), extension issue
and consume (0135, 0136), `security.mac.sandbox.sentinel` (0116), rootless answers (0101), the policy
name itself (0048). Our in-kernel "Sandbox" and "AMFI" policies and the static `amfi` interface
(0029, 0047, 0059, 0108, 0134) must be off when the kexts load: `amfi_interface_register` may be
called once (X/`libkern/libkern/amfi/amfi.h:320-333`), and two policies of one name would both answer.

## 6. PAC: what in their tree assumes it, and what that means on a Cortex-A76

| Item | Where | On the A76 |
|---|---|---|
| Kernel built arm64e with threaded rebases | `kernel.py:108`, `:190`, `:195`; `kc-build.py:89-118` | our kernel is arm64; a KC builder in their style would have to read our kernel's own fixups instead of `__thread_starts` |
| Format-8 chains with auth/diversity/key | `kc-build.py:409-516`; `fileset_kc.py:86-115` | harmless: a non-PAC XNU writes the raw target (`HAS_APPLE_PAC` branches of X/`osfmk/mach/dyld_kernel_fixups.h:74-99`, `:539-575`) |
| Apple kexts' non-HINT PAC instructions left as shipped | `kc-build.py` touches only branches, two GOT slots, stack checks, FIPS | would fault: needs our `tools/pacstrip` pass (D/`tools/prelink/pac.py:42-59`), **then** the FIPS re-seal |
| Native kexts linked with `AUTHENTICATED_POINTER` relocations; start/stop signed with diversity 0xe4fe | `kc_native.py:1-12`, `:25`; `kc-build.py:387-388` | n/a (our kexts are arm64, `ld -kext`) |
| PAC diversity tools | `ptrauth_disc.py`, `kc-vtable.py`, `check-family-abi.py` | diagnostics only |
| User JOP keys, A-keys off, all keys off, plugin hosts keys off | #9, #45, #100, #101 | n/a; ours: 0083, 0084, 0088, 0099 |
| Shared-region pager shares signed cache pages with fixed keys | #97 | n/a; ours: 0127 slides auth pointers unsigned |
| Signed Block descriptors from macOS kexts re-signed in libclosure | #130 (`local/libkern-support-signed-macos-block-descriptors.patch`) | n/a: pacstrip turns the kexts' `pac*`/`aut*` into NOP, descriptors stay raw |
| `os/base.h` `__ptrauth` defines for kalloc type views | #7 (`droidvm/0007-…patch:80-95`) | n/a on an arm64 build |
| #31 / #33 comments about PAC discriminators | `droidvm/0031-…patch:6-8`, `droidvm/0033-…patch:27` | the fixes still apply; only the failure mode changes (wrong call instead of PAC panic) |
| `PACGA`-based checks in kexts | pacstrip makes `pacga` return 0 (D/`tools/pacstrip/rewrite.py:194-196`) | consistent sign/verify; nothing in their tree depends on it |

Related CPU features (not PAC): corecrypto has 274 SHA-512/SHA-3-class words [measured]; it is safe
only if it dispatches on the CPU capability bits, which XNU's commpage reads from `ID_AA64ISAR0_EL1`
for SHA-512/SHA-3 (0.11.0's `arm64-commpage-crypto-from-isar0.patch` header says so, and adds AES,
PMULL, SHA-1, SHA-256, which the A76 has). Watch the first corecrypto start.

## 7. Ordered adaptation list for darwin-pi5

Each item keeps ADR 0019's discipline: own patch, own `dtv: … permissive (ADR 0019)` line if it
relaxes anything, own debt row, raised one at a time. "Ours" names the file or patch to change.

| # | Theirs → ours | Expected effect | Risk |
|---|---|---|---|
| A1 | FIPS re-seal `kc-build.py:720-731` → `tools/prelink/emit.py` (after `_rewrite_branches`, over the PLK_TEXT_EXEC bytes of `com.apple.kec.corecrypto`'s `__TEXT_EXEC,__text`, write `__TEXT,__fips_hmacs`; verify in `_verify`) | corecrypto's start runs without `-2074`; raises the corecrypto row of 0106 (Q110) | low; if the kernel POST hashes another range, still `-2074` (then measure). An author decision: it recomputes an Apple seal, as Apple's builder does |
| A2 | `KEPT_POINTER_REBINDS` → `emit._bind` option `--rebind MODULE:OLD=NEW`, one site exactly | enables B6's Sandbox `sysctlbyname` | low |
| A3 | Interior pointer targets `kc_reloc.py:39-54` → `emit._bind` (pointers only, logged) | only if the new closure reports sites inside kernel symbols | medium: struct offsets must match |
| A4 | Keep-list roots → our `--root` list (`kexts/README.md:58-66`): add `com.apple.filesystems.apfs`, `com.apple.security.sandbox`, `com.apple.security.quarantine`, `…AppleFSCompressionTypeDataless`; **not** `com.apple.kec.pthread` (our 0022 links the kernel half statically) | +6 modules, image stays ~71.7 MiB [measured]; new `--data-word`s to read if the branch scan stops | low |
| B1 | #26/#27/#110 `k27_compat.c` → rework **0129**: real `csblob_get_cdhash_with_length`, `query_trust_cache_with_length`, `match/set_compilation_service_cdhash_with_length`; add `task_get_sanitizer_config`, `vnodeop_desc_name`, `vfs_context_ignores_content_protection`, `vfs_context_is_strict_content_protection`, `cluster_update_range_with_callback`, `k27_sandbox_sysctlbyname`; exports in `config/Private.arm64.darwintv.exports` | AMFI computes real cdhashes; APFS's and Sandbox's names resolve (confirm with the tool's unresolved list on 27.2.1, theirs was written for 27.0.1/27.3) | medium: 0129's "absent feature" answers deny code signing once real AMFI runs |
| B2 | #31 → new patch to `libkern/libkern/amfi/amfi.h` (`queryWithLength` at the end of `TrustCacheInterface_t`) | `amfi->OSEntitlements.*` and MTE members at the right offsets | low |
| B3 | #33, #43 → new patch (`security/mac_policy.h`, `mac_vfs.c`, `mac_framework.h`, `bsd/kern/policy_check.c`, `bsd/vfs/vfs_syscalls.c`) | 27's Sandbox hooks called with the right arguments; no rw locks leaked by `RENAME_SWAP` | low |
| B4 | `/chosen/boot-manifest-hash` (48 bytes) and `crypto-hash-method = sha2-384` (`board.toml:17`, `:31-32`) → `tools/adt/adt.py` `CHOSEN_OF_APPLE_KEXTS` (we have `sha1`, `adt.py:58-61`); value: zeros as theirs, or a SHA-384 of a sentence of ours as `BNCH` (ADR 0012) | AppleImage4's start without "previous splat manifest hash" (hypothesis, §4); raises the AppleImage4 row of 0106 | medium: the link is a comment, not a measurement |
| B5 | Trust cache runtime (builder `-DXNU_NATIVE_TRUST_CACHE=1`) → narrow **0018** (`osfmk/kern/startup.c:866-876`) so the macOS variant initializes the runtime when AMFI and Image4 registered; add `second_static_trust_cache` to the variant's `SECURITY_BASE` (as #104) | static trust caches loaded; `amfi->TrustCache.*` used | medium: header layout (8796 vs 27, §3.4); a static-cache load failure panics (`kern_trustcache.c:1280-1282`) |
| B6 | AMFI start → first run §3.2's ordering test; if AMFI is not loaded at `mac_policy_initmach`, fix that (dependencies, 0106's skips of AppleImage4/corecrypto); only if still needed, keep kext `__DATA_CONST` writable until lockdown in the emitted headers | AMFI's own policy registers before lockdown; raises the AMFI row of 0106 | medium |
| C1 | Trust caches: `apple_trust.py:26-47` + `trust_gate.py:297-311` → a new `tools/` step of ours (own code, BSD-licensed idea): Apple's `trst`, `trcs`, `trca` from the 27.2.1 IPSW + a module of our own cdhashes (our tools, our shims). **On RELEASE, merge everything into module 0** (or two static modules), since engineering modules are skipped (`kern_trustcache.c:1259-1262`). Carry it as `/chosen/memory-map/TrustCache` with our loader (`bootloader/src/boot.c:324-326` does the same for `RAMDisk`) and withhold it in `/chosen/reserved-ranges` | real platform-binary decisions from Apple's caches; our binaries trusted by cdhash, not by path (replaces 0047's "binaries of the root as platform binaries") | medium: sorted entries per module; payload size vs Q135 |
| C2 | Gate the stand-ins: 0029/0047/0059/0108/0134 (static AMFI), 0048/0101/0116/0131/0135/0136 (Sandbox), 0115 (Quarantine) → off when the matching kext is in the image | no double registration; one answer per policy | medium |
| C3 | IOMedia provider: `NativeRamBlock` (`IOBlockStorageDevice` subclass, vtable-checked) → a kext of ours in `kexts/` (ADR 0020) over the SD host of 0050/0067 and over the RAM disk, instead of BSD-only `dtv_disk` (0049); IOStorageFamily gives the driver, GPT scheme and BSD client [measured] | APFS can match a container; `rd=`/`root-matching` by IOMedia UUID | **high**: new storage driver; QEMU first |
| C4 | Disk: `system_disk.py`/`build_volumes.py`/`system-cryptex.sh` → our `tools/rootimage`: Apple's OS container from the 27.2.1 IPSW, ISC (xART, Hardware), Data/Preboot/VM in a volume group, cryptexes unpacked into Preboot. Not with their GPL `apfs-add-volumes.py`; on this Mac, `hdiutil`/`diskutil apfs addVolume`/`asr` (root: the author) | Apple's System volume as root, untouched | high: tooling, ~14.5 GB OS image (`OPP/pins/apple.lock.toml`, OS member) |
| C5 | Root mount: `offline-apfs-load` (#2 `:1677-1690`), `/chosen/root-matching`, `rootauth=0` (#8) or our 0049 excuse widened to an APFS root on our disk, `/chosen/asmb lp-sip1=1`, `boot-uuid` = volume group UUID (ours is a random UUID, `tools/adt/adt.py:161-171`) → new patch + `tools/adt` | root on APFS; libignition finds its Preboot group | high; `rootauth`/`lp-sip1` (and `lp-sip0=2` if taken) are relaxations to table |
| C6 | Preboot/Data/firmlinks before launchd (#135, #39, #38, #134) → either a patch of ours (macOS-variant code, not `DEVELOPMENT`: theirs `#error`s on RELEASE) or launchd's own `apfs_boot_util` mount phases | macOS's layout for Sandbox profiles and dirhelper (Q140) | high |
| D1 | Sandbox: A2 + B1 + B3 + C2, with the Data layout of C6 → prelink `com.apple.security.sandbox` and raise 0131, 0135, 0136, 0116, 0101, 0048; table #110's virtual-device answer as its own row if adopted | Q140/Q142/Q143 check-ins through the real message filter | medium |
| D2 | Quarantine: after D1, with nullfs (#112) → raise 0115 | iconservicesagent, xpcproxy `responsibility_init` answered by the kext | low-medium |
| D3 | Optional: #104's MacOSX code-signing options (drop `config_library_validation`) → our variant config | ad-hoc programs load their own libraries as on a Mac | policy change: record it |

Order rationale: A1-A4 change no boot; B2-B4 are small kernel/ADT changes that let corecrypto,
AppleImage4 and AMFI start; C1-C2 give AMFI real answers; C3-C6 (APFS) are the largest and can
proceed in parallel under QEMU; Sandbox (D1) is better tried on the macOS layout C6 gives.

## Not found or not determined

- The string "previous splat manifest hash" and any direct statement tying it to
  `/chosen/boot-manifest-hash`: not found in either tree.
- Any root snapshot handling, root-hash/seal verification code, cryptex grafting: not found (they
  unpack cryptexes and mount the live System volume unauthenticated).
- The final size of their kernel collection: not stated (§1.7 bounds).
- Whether xnu-8796's `TrustCache/Types.h` layouts match 27.2.1's AMFI: not determined.
- Why AMFI started after `bsd_init` in `m5-v21c`: not determined (§3.2 gives the test).
