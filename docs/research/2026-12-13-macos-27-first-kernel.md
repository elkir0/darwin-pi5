# macOS 27's first kernel: `xnu-12377.121.6` with our series, toward the `launchd` of macOS 27.2.1 (2026-12-13)

The first session on the branch `macos-27` ([ADR 0022](../decisions/0022-macos-27-on-xnu-12377-on-a-branch.md)).
Its goal: the kernel `xnu-12377.121.6`, with our patches rebased, starts macOS 27.2.1's userland (26B131)
under QEMU, to `launchd`, proved by a named serial log. Milestones J1 to J5, in order. Everything taken
from Apple's restore image stayed outside the repository, under `~/dev/darwintv-apple/macos27/`.

## The restore image: two volumes are encrypted

`UniversalMac_27.2.1_26B131_Restore.ipsw` (25,595,954,706 bytes, SHA-1
`834e8fd6d68520b2cabf0dc66cea28c2fc1462df`, the digest of Apple's catalog, checked) has, for the
virtual machine's identity (`vma2macosap`, "macOS Customer"):

| Part | File | State |
| --- | --- | --- |
| OS (the system volume) | `141-12228-174.dmg.aea` (11.3 GB) | AEA, profile 1 (encrypted) |
| Cryptex1,SystemOS (the dyld shared cache) | `141-12293-176.dmg.aea` (2.4 GB) | AEA, profile 1 |
| BaseSystem | `022-22150-178.dmg.aea` | AEA, profile 1 |
| Cryptex1,AppOS | `141-12233-179.dmg` | plain |
| Cryptex1,RosettaOS | `141-12278-177.dmg` | plain |
| RestoreRamDisk (erase) | `141-12288-179.dmg` (373 MB) | IM4P `rdsk`, plain APFS |
| KernelCache | `kernelcache.release.vma2` (23 MB) | IM4P `krnl`, LZFSE (`bvx2`), plain |

macOS 13.5's restore image had none of this encryption. The AEA header of both encrypted volumes names
the same key URL on Apple's public key server (`wkms-public.apple.com/fcs-keys/…`); fetching it is a
new download from Apple, which this repository's rules leave to the author (`AGENTS.md`, `docs/ipsw.md`),
so it was asked (Q132). **The author allowed it the same day**: one request for that key, no identifier
sent. The server answers with a redirect to Apple's CDN (`fcs-keys-pub-prod.cdn-apple.com`, same path),
which serves the private key; the header's `fcs-response` (`enc-request`, `wrapped-key`) is opened with
it by HPKE (P-256, HKDF-SHA256, AES-256-GCM, empty info and associated data: a few lines of CryptoKit),
which gives each archive's 32-byte key, and `aea decrypt -key` writes the disk images: the system volume
(14,289,993,728 bytes, macOS 27.2.1 26B131) and the SystemOS cryptex (2,894,069,760 bytes). The key and
the images stay outside the repository; nothing of them is written here.

What is readable:

- **The kernel collection** (`kernelcache.release.vma2`, 81,674,240 bytes once decompressed): an
  `MH_FILESET` of 216 entries (206 in 13.5's), CPU subtype `0xC0000002` (arm64e with a versioned
  pointer-authentication ABI; 13.5's was `0x2`). Its kernel is **`xnu-13432.41.4`** ("Darwin Kernel
  Version 27.2.0"): the kexts of the collection were built against a kernel one major release past the
  published `xnu-12377`. `com.apple.filesystems.hfs.encodings.kext` is gone.
- **The restore RAM disk** (erase variant): an APFS volume of 312 MB in which macOS 27.2.1
  (`SystemVersion.plist`: 27.2.1, 26B131) runs **without a shared cache**: `/sbin/launchd`, `/usr/lib/dyld`,
  `libSystem.B.dylib` and the `libsystem_*` libraries under `/usr/lib/system` are files of their own.
  Its `launchd` has nine daemons (`restored_external`, `syslogd`, `kernelmanagerd`, …). Every Mach-O
  of it is fat with two slices: `0x80000002` (arm64e) and `0x8000000c` (`arm64e.x1`, a subtype
  `xnu-12377` does not know), so the kernel picks the first.

## J1: the dyld cache

`tools.pacstrip.cache` now reads both layouts (13.5's two files, slide info 3; 27's main file and its
sub-caches, slide info 5) and has two read-only reports: `--layout` (the shared region the cache asks
for, the files, their mappings, the slide info of each mapping, the excess over a region size) and an
extended `--census` (`tools/pacstrip/census.py`: 27 classes of instructions a Cortex-A76 lacks, every
encoding checked against the host assembler, none of them claiming a word that a
`-mcpu=cortex-a76` build of ours emits). macOS 27.2.1's cache is in its encrypted SystemOS cryptex
(above): J1 was first measured on this Mac's macOS 27.0.1 (26A434) cache, read in place, then on
27.2.1's once its cryptex could be read (the second column):

```sh
python -m tools.pacstrip.cache --layout /System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/
python -m tools.pacstrip.cache --census --jobs 6 /System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/
```

| | macOS 27.0.1 (this Mac) | macOS 27.2.1 (the restore image's cryptex) |
| --- | --- | --- |
| Files | 80: the main file (one mapping, the header) and 79 sub-caches, among them `.25.dylddata`, `.26.dyldreadonly`, `.79.dyldlinkedit` | 82: the main file and 81 sub-caches |
| Images, mappings | 4,088 images, 101 mappings | 4,115 images, 103 mappings |
| Shared region asked for | start `0x180000000`, size `0x1B9B14000` (7,410,368,512 bytes, 6.90 GiB); mappings span to `0x339B10000` | size `0x1CBB28000` (7,712,440,320 bytes, 7.18 GiB); span to `0x34BB24000` |
| Largest slide | `maxSlide` `0x20000000` (512 MiB) | the same |
| Against `xnu-12377`'s 6 GiB (`SHARED_REGION_SIZE_ARM64 0x180000000`) | 967,917,568 bytes (0.90 GiB) too many; 1,504,788,480 (1.40 GiB) with the largest slide | 1,269,989,376 (1.18 GiB); 1,806,860,288 (1.68 GiB) with the largest slide |
| Slide info | version 5 only (14 mappings) | version 5 only (14 mappings) |
| Code signature | one SHA-256 CodeDirectory per file, 16 KiB pages, 429,027 code slots; `tools.pacstrip.codesign --check` reads all 80 files | |
| Instruction sections, words | 4,090 sections, 906,866,034 words (the census in 100 s with 6 processes) | 4,114 sections, 921,828,947 words |

The instructions the A76 lacks, in instruction sections:

| Class | Words | Where (largest) |
| --- | --- | --- |
| `pacga` | 763 | (as ADR 0021) |
| `fjcvtzs` | 2,161 | JavaScriptCore, WebCore |
| `fcmla` (vector of every size and by element) | 9,031 | libBLAS 8,798, libSparseBLAS 228 |
| `fcadd` | 16,239 | libBLAS only |
| `CNTVCTSS_EL0` / `CNTPCTSS_EL0` reads | 15 / 0 | VFX 10, dyld 2, libsystem_kernel 2 |
| `sb` | 7 | dyld, libcorecrypto, libMobileGestalt, … one each |
| SHA-3 `eor3` / `bcax` / `rax1` / `xar` | 1,059 / 445 / 56 / 331 | libvMisc, WebCore, corecrypto |
| SHA-512 | 1,152 | corecrypto's copy in each of eight images, 144 each |
| SME `smstart`/`smstop` | 2,829 | (as ADR 0021) |
| SME system registers | 1,716 | libBNNS, libBLAS, libLAPACK |
| words of the SME / SVE encoding spaces | 156,660 / 161,798 | libBLAS, libBNNS, libLAPACK, CorePhotogrammetry (streaming-mode code; an Apple core has no SVE outside SME's streaming mode) |
| CSSC (ARMv8.9: `abs`, `cnt`, `ctz`, `smax`, …) | 20,922 | CoreUSDEdit 11,099, Skimmer, libusd_ms, libBNNS |
| FHM (`fmlal`, …) / BF16 | 5,857 / 1,192 | vImage, libwebrtc, corecrypto / libBNNS |
| FlagM, FRINT32/64, MOPS | 6, 1, 3 | Security, libsystem_m |
| SM3, SM4, I8MM, WFxT, LS64 | 0 | |

On 27.2.1's cache the same classes count almost the same: `pacga` 767, `fjcvtzs` 2,165, `fcmla` 9,031,
`fcadd` 16,239, `CNTVCTSS` 15, `sb` 7, SHA-3 1,920, SHA-512 1,152, SME 2,829, CSSC 20,939, FHM 5,904,
BF16 1,192, and 32 I8MM words that 27.0.1's has not.

ADR 0021's "10,557 `fcmla`" was the rewrite's mask, which misses the `.2d` and by-element forms and
counts `fcadd` with `fcmla`; the census splits them. `pacga`, `fjcvtzs` and `smstart`/`smstop` are the
same numbers as ADR 0021's.

**Which of them a boot meets first.** The restore RAM disk's binaries are the same code, files of
their own; counted the same way on their arm64e slices (`dyld`, `launchd`, `libsystem_kernel`,
`libsystem_platform`, `libcorecrypto`, `libsystem_c`, `libsystem_malloc`, `libdispatch`,
`libsystem_pthread`, `libobjc`, `libsystem_darwin`), the only classes beyond data words in `__text`
are `CNTVCTSS` (dyld 2, libsystem_kernel 2), `sb` (dyld 1, libcorecrypto 1), SHA-512 and SHA-3
(corecrypto, gated by its CPU check), FHM (corecrypto) and one CSSC word in dyld. Read in place:

- `CNTVCTSS_EL0` sits in `mach_absolute_time` behind the commpage's `user_timebase_type` byte (0: trap
  to the kernel, 1: `isb` + `CNTVCT_EL0`, 2: `CNTVCTSS_EL0`, 3: Apple's counter). `xnu-12377` returns
  2 only for `__ARM_ARCH_8_6__` (`osfmk/arm64/machine_routines.c`, `user_timebase_type()`), which our
  BCM2712 configuration does not define: the speculative read is taken.
- `sb` sits in dyld's `_timingsafe_enable_if_supported`: `mrs x8, DIT`, `msr DIT, #1`, `sb`, `ret`,
  with no feature check. Our EL0 fallback already answers DIT (patch 0092); `sb` traps on the A76
  (FEAT_SB is ARMv8.5). It must be emulated.

**The decision on the shared region.** The cache of 27.0.1 needs 7.40 GiB with its largest slide;
`xnu-12377` gives 6 GiB. The macOS variant's region grows to **8 GiB**
(`SHARED_REGION_SIZE_ARM64` and its nesting size `0x200000000`, the region
`[0x180000000, 0x380000000)`): the cache with every slide it may draw, and 0.60 GiB for the growth of
later 27.x caches. It stays inside the 36-bit user space of our iPhoneOS-platform kernel
(`0xFC0000000`) and far below the commpage, and 8 GiB is a multiple of the pmap's nesting granule.
27.2.1's cache, read once the author allowed its key (Q132), needs 7.68 GiB with its slide: 8 GiB holds it
with 0.32 GiB to spare. Patch 0125 makes the variant's region 8 GiB.

## J2: Apple's `xnu-12377.121.6`, unpatched, with our chain

`scripts/build-xnu.sh` and `scripts/xnu/deps.sh` were brought to `xnu-12377`
([building XNU](../building-xnu.md), "Building xnu-12377"): the tag, a platform switch (MacOSX for
Apple's configurations, iPhoneOS for ours), the dependencies of macOS 26.5's release
(`AvailabilityVersions-157.2`, `libdispatch-1542.100.32`, `libpthread-539.100.4`), stand-ins for the
headers only the KDK ships, and the warnings Apple clang 21 raises in the published sources.

**Result: Apple's VMAPPLE configuration compiles every unit and does not link.** On `xnu-12377`,
`makedefs/MakeInc.def` force-loads the KDK's binary library
`System/Library/KernelSupport/lib<machine>.os.<config>.a` for every machine configuration, and
`config/MASTER.arm64.MacOSX` selects neither `nos_arm_asm` nor `nos_arm_pmap`: the published arm64
assembly and pmap are not compiled, the KDK's library provides them. Without a KDK, 304 symbols stay
undefined (228 called by the kernel's code: the context switch, cache and copy routines, the PPL pmap;
76 named only by the export lists or the entry point). Building those sources is a change to Apple's
configuration — the ground our board configuration covers (patches 0009 to 0015). So J2 proves the
chain and its dependencies up to the link; no published macOS configuration of `xnu-12377` links
without Apple's binary library.

## J3: the series rebased

Pass 1 (text, no build): the 119 patches applied in order with `git am -3` onto `xnu-12377.121.6`:
104 commits — 76 clean, 2 clean with hunks excluded, 26 resolved — and 15 dropped: 0001, 0003, 0004,
0005 and 0006 (their fix is upstream), 0008 (no BCM2837 configuration in `xnu-12377`; its fix is
carried by 0015), 0011 (Apple now publishes `osfmk/arm64/kpc.c`), the six tvOS display stand-ins
0052, 0053, 0070, 0074, 0107 and 0110 (dormant: on this branch the macOS variant is the only kernel,
and 0110 had compiled them out of it), and 0112 with its revert 0119.

Pass 2 (the build): the BCM2712 configuration in the macOS kext-ABI variant, for the iPhoneOS platform
and plain arm64 as on the 13.5 route:

```sh
MACHINE_CONFIGS=BCM2712 XNU_MACHINE_FLAGS=-DARM64_BOARD_CONFIG_BCM2712 \
    ./scripts/build-xnu.sh --no-patches -j8 DTV_KEXT_ABI_MACOSX=1
```

**It links `mach.release.bcm2712` with no undefined symbol and no warning in our code** (a file the series
adds, or a line it adds or changes: 0; Apple's untouched code: 439 distinct warnings of the six kinds the
chain keeps as warnings). Eight builds; each fix went into the commit of the patch that introduced the
code, so the series stays one change per patch:

- 0002 is reduced to `-Wno-reserved-identifier`: of its 28 groups, 15 are disabled by `xnu-12377`'s own
  makedefs, six are kept as warnings by the chain, and the rest hid 39 errors of our msdosfs (0034) and
  mockfs (0022), now fixed in those patches.
- 0012 adds `ml_device_is_prod_fused()` (only the KDK's library defines it; it answers a production
  device, as an Intel Mac does); 0015's configuration takes `xnu-12377`'s attribute names
  (`config_sched_timeshare_core`, `config_deferred_reclaim`, `release`; `kpc`, `pgzalloc` and two
  schedulers gone); 0056 and 0084 follow two moved interfaces (`vm_shared_region_get()`,
  `set_user_saved_state_pc()`); 0081 loses a cache clean of a symbol `xnu-12377` removed.
- Two hunks that pass 1's three-way merge had put in an identical neighbour were moved back: 0065's
  answer belongs to `F_SETPROTECTIONCLASS` (now after `xnu-12377`'s own MAC check), 0086's stand-in to
  `setaudit_addr()`.
- New at the end of the series: the published pmap's `pmap_mark_page_for_cache_flush()` declared (no
  published header declares it), and a SHA-512 of the kernel's own (`ccsha512_di()` when the crypto module
  is absent): `xnu-12377`'s `entropy.c` and `write_random()` hash with SHA-512, which 0026's SHA-256
  fallback did not cover.

Then two patches of this session, from the measurements above: the variant publishes
`security.mac.lockdown_mode_state_public`, and the EL0 fallback takes `sb`.

**The prelink of 27.2.1's HFS+ onto this kernel:** `com.apple.filesystems.hfs.kext` and
`com.apple.AppleFSCompression.AppleFSCompressionTypeZlib` of the 27.2.1 collection, rewritten for no PAC
(1,239 words), **0 unresolved** of 2,354 pointer sites. The five names the same closure missed on the 13.5
kernel (`IOMallocDataShareable` and its family, `mac_vnode_check_setflags`, `vfs_getvfs_with_vfsops`) are
all in `xnu-12377`. Two branches of the closure land in a kext outside it and are left alone, as the
prelinker reports. The kernel has grown past 13.5's anchor (`__LINKEDIT` ends at `0xfffffff007cac000`),
so the closure goes above it (`--anchor` left to the tool).

## The userland of macOS 27 against `xnu-12377`

- `libsystem_darwin.dylib` of 27.2.1 reads the sysctl `security.mac.lockdown_mode_state_public`
  (`os_lockdown_mode_enabled`); `xnu-12377` publishes only `security.mac.lockdown_mode_state`. On this
  Mac (macOS 27.0.1) both exist and `sysctl -t` reports an integer for the public one.
- User address space: in `xnu-12377`, an iPhoneOS-platform kernel limits user space to 36 bits
  (`MACH_VM_MAX_ADDRESS_RAW 0x0000000FC0000000`) unless `EXTENDED_USER_VA_SUPPORT`; a MacOSX-platform one
  gives 47 bits (`osfmk/mach/arm/vm_param.h`). Our variant is built for the iPhoneOS platform, as on 13.5.
  macOS 27.0.1's cache ends at `0x339B14000` (`0x359B14000` with its largest slide), inside 36 bits.

## J4: the kernel starts macOS 27.2.1's `launchd` under QEMU

**The root.** Without the system volume (Q132), the root of J4 is 27.2.1's own restore RAM disk: its
tree copied, every arm64e Mach-O rewritten by `tools.pacstrip` (545 files, 1,930,679 words, the way
`tools.rootimage.overlay` treats a binary) and signed ad hoc, laid into a case-sensitive HFS+ volume of
1.2 GB, Apple's owners and modes written by `tools.rootimage.owners` from a manifest read on the mounted
RAM disk. It is a macOS 27.2.1 root (26B131) with its own `launchd`, `dyld` and libraries, no shared
cache. The kernel is the variant with the series above, prelinked with 27.2.1's HFS+ and `zlib`
decompressor. The scripts that made it are outside the repository (`~/dev/darwintv-apple/macos27/bin/`).

**The boots** (`tools.qemuboot card`, QEMU `virt` with a `cortex-a76`, one CPU in use, the card as a RAM
disk, `--sleep-disabled --host-time`, no permissive profile):

| Boot | What it showed | What moved it |
| --- | --- | --- |
| `m27-a1` | the loader refuses: "kernel image would overwrite the payload" | the prelinked image spans 88 MB from `0x43000000` in `tools.qemuboot root`'s layout, past where QEMU puts the payload; the card mode starts the kernel at `0x41000000` |
| `m27-a2` | the root mounts (`hfs: mounted DTVROOT27`), `/sbin/launchd` is loaded, 27.2.1's `dyld` runs in process 1 ("Darwin Ignition Sequence Version 1.0.0 … libignition", its preboot stage fails with errno 25 and dyld goes on); then the kernel faults in `dtv_disk_mock_read()` | the guest had 4 GiB and `tools.qemuboot`'s `--mem-size` leaves out the top GiB of guest RAM (it subtracts the kernel's absolute physical base); the card's tail was outside the kernel's window: 5 GiB for the next boots (Q134) |
| `m27-a3` | `pid 1 exited -- exit reason namespace 2 subcode 0x5` (SIGTRAP) and the panic "initproc failed to start", with no crash line | `dtvcrash`'s line was printed after the point where the kernel panics for a critical process: patch 0056 now prints it before |
| `m27-a4` | `launchd[1]` traps at `libsystem_malloc` + `0x462e4`, `_xzm_main_malloc_zone_init_range_groups.cold.1`: "BUG IN LIBMALLOC: pointer range initial reservation failed" — libmalloc's xzone allocator asks `mach_vm_map()` for 24 GiB at the fixed address `0x7180000000` + a random multiple of 32 MiB (up to `0x7FFE000000`), past our 36-bit user space | patch 0124: the variant gives its processes the whole user space of its pmaps (39 bits; below) |
| **`m27-a5`** | **`launchd` lives** | — |

**`m27-a5`** (kernel `hfs-a5.macho`, patches up to 0124 in its first, 47-bit form; log `~/dev/darwintv-apple/macos27/work/m27-a5.log`):

```text
hfs: mounted DTVROOT27 on device b(2, 512)
load_init_program: attempting to load /sbin/launchd
Darwin Ignition Sequence Version 1.0.0: … root:libignition-64~29901/libignition_core/RELEASE_ARM64E
com.apple.xpc.launchd|… <Notice>: hello, launchd UUID: DC4FF715-F402-3D4C-AB44-EFA566542FAE
com.apple.xpc.launchd|… <Notice>: Darwin Bootstrapper Version 7.0.0: Sat Oct  3 17:00:42 PDT 2026; root:libxpc_executables-3298.40.28~144/launchd/RELEASE_ARM64E
com.apple.xpc.launchd|… <Notice>: Restore environment starting.
com.apple.xpc.launchd|… (boot) <Notice>: Early boot complete. Continuing system boot.
com.apple.xpc.launchd|… (system/com.apple.syslogd [3]) <Notice>: Successfully spawned syslogd[3] because speculative
com.apple.xpc.launchd|… (system/com.apple.restored_external [4]) <Notice>: Successfully spawned restored_external[4] because speculative
```

`launchd` runs its boot tasks (it does `exclaves-boot`, `commit-boot-mode`, `restore-datapartition`,
`init-with-data-volume`, and skips the rest, as a restore environment does), enters bootstrap mode,
loads the nine daemons of the RAM disk's `LaunchDaemons`, and spawns `syslogd` (pid 3) and
`restored_external` (pid 4) through `xpcproxy`. `security.mac.lockdown_mode_state_public` (0122) is read
without complaint. No word reached the EL0 fallback (`dtvtrap=1` printed nothing): the static rewrite
covered every PAC word these processes ran, and `dyld`'s `sb` path (0123) was not taken in this boot.
Under the variant, our rootless stand-in answers once (ADR 0017's line). No permissive switch was on.

## J4 and J5 on macOS 27.2.1's system volume (after the key)

**The root** is made by the recipe of the 13.5 route, `scripts/mkroot-macos.sh`, unchanged, on the two
decrypted images mounted read-only (the system volume with owners on, the SystemOS cryptex): an empty
case-sensitive HFS+ base; the cache copied from the cryptex to `/System/Library/dyld` (one of the paths
27.2.1's `dyld` searches, beside `/System/Volumes/Preboot/Cryptexes/OS/`), rewritten by
`tools.pacstrip.cache --ldraa`, corecrypto's sections put back for its FIPS self-test, and re-hashed by
`tools.pacstrip.codesign` (224,536 of 439,429 code slots); then the paths, from the system volume and its
Data template, rewritten and signed where they hold arm64e code; `SF_RESTRICTED` on the system tree
(ADR 0017); `EndpointSecurity`'s boot task neutralised (ADR 0015); Apple's owners and modes. The inputs
are made by a script outside the repository (`~/dev/darwintv-apple/macos27/bin/mkroot-sys-inputs.py`):
`launchd`, `xpcproxy`, `dyld`, the 425 plists of `/System/Library/LaunchDaemons`, the programs of ten core
daemons (`notifyd`, `syslogd`, `logd`, `configd`, `UserEventAgent`, `cfprefsd`, `opendirectoryd`,
`diskarbitrationd`, `fseventsd`, `distnoted`), the programs of `launchd`'s boot tasks (read from its
`__TEXT,__config` plist), the HFS+ and APFS mount helpers, `/System/Library/OpenDirectory`, and the readable
files of the template's `private/etc` and `private/var`. Two kinds of file are ours: the 13.5 route's
`/sbin/mount` stand-in (`tools/init/shim_mount.c`; Apple's `mount` beside it as `/sbin/mount.real`), and
the local directory node `/private/var/db/dslocal/nodes/Default`, generated from the template's
`/etc/passwd` and `/etc/group` (the template's own node is mode `0600`, which a plain user cannot read
even with owners off; the records' UUIDs follow macOS's convention for built-in accounts). The image is
7.5 GB (the cache 7.2 GB of it); the guest needs 13 GiB to hold the card above `0x90000000`.

**The boots** (card mode, 13 GiB, `--sleep-disabled --host-time`, no permissive switch; tags
`endpointsecurity=NEUTRALISED`, `rootless=SF_RESTRICTED-ADR0017`):

| Boot | What it showed | What moved it |
| --- | --- | --- |
| `m27-b1` | `kmem_range_init: ... failing for claim zones, hole 0x4b7fdc000 < size 0x600000000` | an embedded kernel's address space (-128 GiB to -16 GiB) holds the physical aperture, as large as the RAM: patch 0126, 16 GiB of address space for the zones |
| `m27-b2` | 12 GiB: a null dereference in `_memstat_consider_waking_jetsam_thread()` before the disk is probed (the card withheld 10 of the 12 GiB) | a smaller image (7.5 GB) and 13 GiB |
| `m27-b3` | the root mounts and **27.2.1's cache maps in the 8 GiB region** ("dyld cache mapped system-wide: development, auth GOTs: mapped", slide `0x1cae8000`); `launchd` then dies on SIGSEGV at `0x801e6afc62126e90` | the slide info 5 of an authenticated pointer was never written by a kernel without ptrauth: patch 0127 |
| **`m27-b4`** | **`launchd` lives on the system volume**: "hello, launchd", "Darwin Bootstrapper Version 7.0.0", then `mount-phase-1`'s program is missing | the boot tasks' programs added |
| `m27-b5` | `mount -P 2` re-mounts `/`, and `mount_hfs` gets EPERM (13.5's Q70: the root's device is mounted) | the 13.5 route's `/sbin/mount` stand-in |
| `m27-b6` | every boot task to `auearlyboot`; then the kernel panics mapping `0x600001754000` (96 TiB) | 0124's first form gave the vm_map 47 bits while BCM2712's pmaps keep 39 |
| `m27-b7` | with a full L1 table (T0SZ 17): "thread_invoke: preemption_level 1" right after `launchd`'s first lines | not followed; 0124 rewritten for 39 bits (Q138) |
| `m27-b8` | 0124 at 39 bits: "malloc: nano zone abandoned due to inability to reserve vm space", **every boot task, "Early boot complete. Continuing system boot.", "entering bootstrap mode"**, dozens of `xpcproxy` spawns; then a userspace panic "Failed to open /Local/Default" | the dslocal node generated (`m27-b9`: the same), then `/System/Library/OpenDirectory` added |
| `m27-b10` | "thread_invoke: preemption_level 1" during bootstrap (Q138) | — |
| **`m27-b11`** | **no panic in 15 minutes**: "exiting bootstrap mode"; running: `syslogd`, `logd`, `notifyd`, `opendirectoryd`, `configd`, `diskarbitrationd`, `fseventsd`, `usermanagerd`, `dirhelper`, `UserEventAgent-System` | — |

`m27-b4` proves J4 on the system volume: the kernel mounts a macOS 27.2.1 root made from its system
volume, `dyld` maps 27.2.1's shared cache in the 8 GiB region, and `launchd` lives. `m27-b11` is J5's
state: the core daemons run; the services whose programs the root does not carry exit with 78
(`xpcproxy` cannot exec them), and `endpointsecurityd` restarts in a loop (its boot task is neutralised,
ADR 0015). The cryptographic self-test of userland (`fips`, `/usr/libexec/cc_fips_test`, a required boot
task) passes on the rewritten cache with corecrypto's sections put back. The next walls are written in
Q137 to Q139: the root's content (the recipe of the 13.5 route's hand-made changes, for 27), the
generated dslocal node, and the intermittent preemption panic.

## Q138: the intermittent preemption panic, found

"thread_invoke: preemption_level 1, possible cause: blocking while holding a spinlock, or within interrupt
context" came back in `m27-b7`, `m27-b10`, `m27-b12`, `m27-b17` and `m27-b18`, and not in `m27-b8`, `m27-b9`,
`m27-b11`, `m27-b13` to `m27-b15`. It printed no backtrace, for two reasons: `tools.qemuboot` stopped QEMU
on the first "panic(", and these kernels have no interactive debugger, so the panic path prints the panic
string alone (the backtrace came out only when the path faulted a second time, in `SavePanicInfo`, a board
with no panic region). Patch 0128 makes the panic path print the panicking thread's return addresses
first, and the boot script waits 20 s after a panic before it stops QEMU; a release kernel's panic log
redacts anything shaped like a kernel pointer (`<ptr>`, even through `%llx`), so each address is printed
in two halves. `m27-b18` then gave it:

```text
panic_trap_to_debugger ← thread_invoke ← thread_block_reason ← lck_mtx_lock_contended
← builtin_prng_generate ← crypto_random_uniform ← vm_guard_object_find_space_anywhere
← vm_map_locate_space_anywhere ← vm_map_enter ← vm_map_enter_mem_object ← _Xmach_vm_map_external
← ipc_kobject_server ← ipc_kmsg_send ← mach_msg2_trap ← mach_syscall ← sleh_synchronous
```

`xnu-12377` places an anonymous mapping with a random guard (`vm_guard_object_find_space_anywhere()`) and
draws that random number inside a preemption-disabled section, as the corecrypto module's per-CPU
generators allow. Without the module, our patch 0036 registers the kernel's own HMAC DRBG, serialized by a
mutex: when another thread held it, the mutex waited, with preemption disabled. The panic was
intermittent because it needed that contention; the root of the L8 lot, with ten times more services,
made it frequent (`m27-b17`, `m27-b18`). Two leads were ruled out on the way: patch 0087's stand-in calls
`ipc_port_alloc()` with `xnu-8796`'s four arguments (`xnu-12377` takes five), a real fault but in a branch
of `CONFIG_AUDIT` the macOS variant does not compile (fixed anyway); and the receive interrupt of the
console (0042), which only fills a buffer.

**The fix** (in 0036): the generator's lock is a spinlock taken with this CPU's interrupts masked; its
generation is short, and its refresh already only tried the lock.
**Verified on three long boots** of the root that had panicked in both of its boots (`m27-b17`, `m27-b18`):
`m27-b19` (15 minutes), `m27-b20` and `m27-b21` (10 minutes each), 35 minutes in all, no panic.

**Since then, behind `dtvcrash=1`.** Patch 0128 prints the backtrace only when the kernel was booted with
`dtvcrash=1` (the tunable `dtv_panic_backtrace`, read once at boot; the same argument turns on the crash
reports of user processes); without it the panic path is Apple's. Measured on a provoked panic (a root with
no `/sbin/launchd`, "Process 1 exec of /sbin/launchd failed, errno 2"): with the argument the line comes
first (`m27-b25`, 8 frames), without it it does not (`m27-b26`). The addresses would give away the kernel's
slide; today our loader does not slide the kernel (they are its link addresses), and Apple's panic string
already names the caller's address. A row of `docs/security-debt.md`.

## L8, first increment: the services' programs and bundles

`tools.rootimage.closure` (new, `tests/test_rootimage_closure.py`) reads a mounted system volume and lists
what a root needs for the launchd plists it is given: each plist, its program (absolute, or a bare name
looked up in the system's directories), the program's whole bundle when it lives in one (`.app`, `.xpc`,
`.bundle`, `.plugin`, `.appex`, `.framework`, `.systemextension`; for a bundle inside a framework, the
framework's `Resources` too), the symlinks on the way, and the trees and paths named in include files; it
lists files and links only, reports what a plain user cannot read and the programs the volume does not have.
`configs/macos-27/` holds its inputs for macOS 27: `paths-core.txt` (launchd, dyld, xpcproxy, the boot
tasks' programs, the mount helpers) and `include-trees.txt` (`/System/Library/OpenDirectory`, the file
systems' bundles). Over the 425 plists of `/System/Library/LaunchDaemons` of 27.2.1: 4,801 paths, 406
programs, 102 bundles, 1.38 GB; 3 programs absent from the volume, 1 file unreadable.

The root made with it (`root-sys-v8.img`, 9.0 GB, 688 binaries rewritten and signed; the Data template's
files, the reconstructed local directory node and the mount stand-in still come from the lab script, Q139)
boots under QEMU with 13 GiB (14 GiB exhausts the kernel's address space, `m27-b16`). In `m27-b19` (15
minutes, kernel with the Q138 fix): **69 services run** (11 before), 10 still exit with 78, and
`endpointsecurityd` runs 268 s before it exits with 35 instead of restarting every minute (its boot task is
still neutralised, ADR 0015). `loginwindow` and `centaurid` crash in loops (15 times each): the next walls,
with the LaunchAgents of the user session (Q137).

In these boots the kernel runs with no permissive switch; the root carries ADR 0015 (the `EndpointSecurity`
boot task neutralised) and ADR 0017 (`SF_RESTRICTED` on the system tree, which patch 0101 reads for the
rootless check), both in `docs/security-debt.md`.

## L8, second increment: the ten services and `loginwindow`

Every boot below: the kernel of `m27-b19` (the Q138 fix), 13 GiB, the root's ADR 0015 and ADR 0017 as before.

**The ten `exit(78)` services all had one cause: `getpwnam` failed for their accounts** (`timed`,
`locationd`, `distnoted`, `corespeechd_system`, `uarpd`, `uarpassetmanagerd`, `accessoryupdaterd`, `appstored`,
`softwareupdated`, `iconservicesd`; `xpcproxy` logs "Service could not initialize: getpwnam(_timed), error 0x2",
then exits with 78, every 10 s). The accounts are in the template's `/etc/passwd` and in the generated node.
A probe of ours on the root (`com.darwintv.m27-dirprobe`, a LaunchDaemon that runs `id`, `dscacheutil`, `dscl`,
`ioreg`, `launchctl print` and `odutil` and writes their answers on the console; read-only, lab root only)
showed what the directory answered:

- `m27-b22` (root v9): `id root` and `id _timed` answer "no such user", `odutil` says "opendirectoryd not
  available: Connection interrupted", while `opendirectoryd` runs and never exits. The boot meant to carry our
  machine identifier did not: in card mode `tools.qemuboot` packs its own payload and the option had been given
  only to `scripts/mkcard-macos.sh` (its tags `security=PERMISSIVE-ADR0019` and `machine-identifier=OURS-ADR0019`
  claim more than it carried).
- `m27-b23` (root v9, identifier given to `tools.qemuboot` too, ADR 0019, `security=PERMISSIVE-ADR0019`):
  `IOPlatformUUID` is published (`1590C554-…`), so Q113's wait in `gethostuuid` is out of the way, and nothing
  changes: the same "no such user". Not Q113.
- `m27-b24` (root v10, same line): **every lookup answers** (`id _timed` gives uid 266 and its groups,
  `dscacheutil -q user` the whole record, `id root` too), **0 `getpwnam` failure and 0 `exit(78)` over the
  boot**; the ten services spawn, seven stay up, and three (`uarpassetmanagerd`, `accessoryupdaterd`,
  `softwareupdated`) exit with 1 after three to five minutes of running, which is no longer a start-up failure.

Root v10 added three things at once, so the one that mattered is not isolated: `/usr/share/icu` (the
`PlistFile` module formats numbers through ICU; the 13.5 route's `m5-v16j` crashed there without it, and on 27
the module seems to fail quietly instead), `/etc/master.passwd` (libinfo's file module's source; a
**reconstruction** from the template's `/etc/passwd`, since Apple's file is mode 0600 and has not been read, as
for the node, Q139) and `AccountPolicy.framework`. `odutil` still gets "Connection interrupted" and `dscl` does
not answer within a minute: the libinfo path works, the API path is not read yet.

**`loginwindow` crashed 17 times in `m27-b19` on "Library not loaded: /usr/lib/libLaunchServicesSupport.dylib"**,
a file of the SystemOS cryptex outside its dyld cache, not on the system volume. With it (`m27-b22` on),
`loginwindow` starts once and stays up for the whole boot; `centaurid`'s 17 aborts are gone in `m27-b24` too.
`tools.rootimage.closure` now finds such files itself: `--also-root` adds the cryptex's tree to the volume's,
and `--cache` follows every listed Mach-O's dylib dependencies that the cache does not hold (two on 27.2.1;
the 30 it reports missing are weak links to Apple-internal libraries and to frameworks the restore image does
not ship). Run on the real volumes, it reproduces root v10's list but for the probe's tools and the mount
stand-in. It first missed every weak dependency: the worker's `LC_LOAD_WEAK_DYLIB` read 0x18 instead of
0x80000018, and its tests built their binaries with the same constant; a test now pins the values of
`<mach-o/loader.h>`.

`configs/macos-27/include-trees.txt` also carries the login chain the 13.5 route opened its session with
(PAM's modules, the SecurityAgent mechanisms, LoginUIKit, `/System/Library/Security`, the time zones and
`TimeZone.bundle`), and `paths-core.txt` the system keychain check's tools; they are in root v10, not yet
exercised. The card's FAT volume is 128 MiB instead of 1 GiB (`--boot-size`), which gives the root that much
more of the guest's RAM, where the whole card lives.

**The next wall is `WindowServer`**: it exits with 1 at each of its 4 launches in `m27-b24`, as on the 13.5
route before its display, its port guard and its work-interval privilege were answered. Root v10 is 97 % full
of 9.4 GB; the user session's agents and the desktop (about 1.2 GB of files the 13.5 route's open session had
and 27's volume also holds) need the room the smaller FAT volume freed, or a smaller root.

## L8, third increment: the root from the repository's tools, and the LaunchAgents

**The Data template and the local node in the repository.** `tools.rootimage.datatemplate` (new,
`tests/test_rootimage_datatemplate.py`) replaces the lab script: the readable files and directories of the
Data template's `private/etc` and `private/var`, the local directory node and `/etc/master.passwd` generated
from the template's `/etc/passwd` and `/etc/group`, and the 13.5 route's `/sbin/mount` stand-in, as an
`--extra` directory of `scripts/mkroot-macos.sh`. **The node and `master.passwd` are reconstructions**, not
Apple's files (theirs are mode 0600 and have not been read, Q139); the tool writes
`/private/etc/dtv-dslocal-reconstructed` into the image to say so. Run on 27.2.1's volume it gives the lab
script's output exactly, plus that marker: 248 template files, 140 directories, 73 unreadable entries skipped,
132 users, 161 groups.

**The LaunchAgents.** `configs/macos-27/launchagents.txt` names the 20 agents the root carries: the 14 of the
13.5 route's open session that 27.2.1 still ships (Dock, Finder, SystemUIServer, ControlCenter, lsd, pboard,
sharedfilelistd, CoreServicesUIAgent, iconservicesagent, the per-user cfprefsd and distnoted, containermanagerd,
secinitd, trustd) and six that 27 adds around a session (`WindowManager`, `NotificationCenter`, `usernoted`,
`talagent`, the `UserEventAgent`s of Aqua and LoginWindow): 127 MiB with their bundles. All 487 LaunchAgents
of 27.2.1 would add 1.67 GB to a root that lives in the guest's RAM.

**Root v11** (`root-sys-v11.img`, 10.1 GB, 9.6 GB volume): the closure (LaunchDaemons and those agents,
`--also-root --cache`) and `tools.rootimage.datatemplate`, plus the lab's read-only probe; nothing else from
the lab script. `m27-b27` (10 minutes, kernel `hfs-b25`, `dtvcrash=1`, our machine identifier,
`security=PERMISSIVE-ADR0019`) behaves as `m27-b24`: every lookup answers, 0 `getpwnam` failure, 0 `exit(78)`,
`loginwindow` up for the whole boot, 82 programs started. **No agent runs yet, as expected:** launchd makes
no `gui/` or `user/` domain, because no session exists while `WindowServer` exits with 1 at each of its four
launches. The agents are in the root for the session to come; they are not exercised.

Two binaries could not be re-signed by the recipe: `Dock` (and `ManagedClient` in v9), because each bundle
holds an x86-64 XPC service or extension whose `MacOS` directory is empty on this arm64 restore image, and
`codesign` refuses to sign a bundle with an unsigned subcomponent. They stay rewritten and unsigned; neither runs
before a session. To fix in `tools.rootimage.overlay` before the Dock is needed.

Fixed on 2026-12-14 (`93049bf`): the overlay signs a bundle once its nested code is signed and makes the recipe
fail on a Mach-O left unsigned; a nested bundle without code is not copied and is listed as `dropped:`.
Built with it, the root `v14f` ends with 789 files rewritten, 789 signed, 0 failed and 1 dropped
(`com.apple.dock.external.extra.x86-64.xpc`): `Dock` and `ManagedClient` are signed there.

## L9, first increment: WindowServer opens the display of macOS 27 (m27-b28 to m27-b52)

**Where `WindowServer` stopped.** In every boot up to `m27-b27` it called `exit(1)` from its own set-up, before
`_SLXServer` (`dtvexit=WindowServer`, `m27-b28`: frames binary `+0xb68` ← `+0x74c`, the 13.5 route's set-up
at new offsets). That set-up chains `getpwuid`, `realpath` of `HOME`, `_set_user_dir_suffix("WindowServer")`, the
two `confstr` of the per-user temporary and cache directories, their `mkdir` and `realpath`, and
`sandbox_init_with_parameters("com.apple.WindowServer")`, and funnels every failure into `exit(1)` after an
`os_log` line nobody can read here. The walls, one at a time:

1. **No sandbox profiles in the root.** `/System/Library/Sandbox/Profiles` (553 profiles, 2.3 MiB) and
   `/usr/share/sandbox` were missing, as on the 13.5 route (`m5-v19g`); `auearlyboot` said so too ("Failed to
   enter sandbox"). Both trees are now in `configs/macos-27/include-trees.txt` (root v12).
2. **No `/bin/sh`.** Our LaunchDaemons run under `/bin/sh`, which execs the shell `/private/var/select/sh`
   names; without it they exit 78 at spawn (`m27-b29`). `configs/macos-27/paths-core.txt` now lists it (root v13).
3. **No membership for uid 88.** `dtvtrace=WindowServer` (`m27-b30` to `m27-b33`, patch 0105 now quoting the path
   of the `*at` calls and keeping 127 bytes of a long one) shows `confstr(_CS_DARWIN_USER_TEMP_DIR)` falling
   back to `/var/tmp/` without touching `/var/folders`, and `confstr(_CS_DARWIN_USER_CACHE_DIR)` failing with
   no fallback. A lab probe of ours that does what `WindowServer` does (`seteuid(88)`, then the two `confstr`)
   answers why (`m27-b39`): `mbr_uid_to_uuid(88)` returns `EIO`, as root as well, while `getpwuid(88)` answers;
   root's own `confstr` works, because `libsystem_info` knows root's UUID without asking. The per-user folder's
   name is computed from that UUID: `zz/zyxvpxvq6csfxvn_n00000b000002r` for `FFFFEEEE-DDDD-CCCC-BBBB-AAAA00000058`
   (recomputed here, it is the folder the 13.5 route measured), and pre-making it with owner 88 changes nothing
   while the UUID cannot be had. **Q140.** `opendirectoryd` checks in all its endpoints (`launchctl print`:
   `membership` and `api` active), its `libinfo` service answers, but its membership and API clients get
   "memberd is not reachable" and "Connection interrupted"; it logs nothing in `log stream`, and its threads
   turn in its dispatch workloops (`kevent_id` and `bsdthread_ctl`, `m27-b45`). In `libsystem_info` (read on
   this Mac's own macOS 27 cache with `dyld_info -disassemble`), `mbr_identifier_translate` computes the
   compatibility UUID `FFFFEEEE-DDDD-CCCC-BBBB-AAAA<uid>` itself when the membership service cannot be looked
   up, and that is the UUID our reconstructed node gives every account (Q139).
4. **TimeSync.** Past the set-up, `WindowServer`'s main thread waits forever in `TimeSync.framework`
   (`dtvsample=WindowServer`, symbolised against the cryptex's `dyld_shared_cache_arm64e.map`: a `dispatch_once`
   that sends a synchronous `NSXPCConnection` message), on `clocksyncd`, whose own main thread waits forever on a
   semaphore after logging "TSDDaemon waiting for daemon service to become available": it waits for the IOKit
   service `IOTimeSyncDaemonService`. `com.apple.iokit.IOTimeSyncFamily` (with `IONetworkingFamily` and
   `IOSkywalkFamily`) loads and starts in our kernel (`dtvkexts=1`, `m27-b51`), `IOTimeSyncRootService` is
   registered, but `IOTimeSyncClockManager` starts without registering (`!registered, !matched`) and no
   `IOTimeSyncDaemonService` appears. **Q141.**

**Lab changes, not in the recipe.** To see the walls after 3 and 4, two of Apple's launchd plists were changed in a
copy of the root (lab images v13e, v13f, tagged in each boot): `com.apple.opendirectoryd.plist` without its two
membership services (`membership=OFF-LAB`), so that `libsystem_info` takes the compatibility UUID, and
`com.apple.clocksyncd.plist` set aside (`clocksyncd=OFF-LAB`), so that TimeSync's lookup fails at once instead of
waiting. Neither is a fix: Q140 and Q141 are the questions, and nothing of either went into `configs/` or the
tools. The per-user folder of uid 88 was made in the same lab copy (`user-folder=LAB-WINDOWSERVER`).

**The early console swallows output.** A LaunchDaemon of ours whose `StandardOutPath` is `/dev/console` and that
starts in the first three minutes or so of the boot writes nothing: its writes block, then fail (`m27-b40`: two
probes ran 151 s and 227 s for a few seconds of work); the same daemon started later prints. The 13.5 route's
probes did not meet it because they ran later. Probes now reopen the console after 200 s.

**The graphics families of macOS 27 in our kernel.** 27.2.1's collection carries xnu-13432.41.4's kernel, newer
than our xnu-12377. Its kexts' base classes match our kernel slot for slot (24 classes compared, `OSObject` 39
slots to `IOUserClient2022` 311), so the kext ABI holds; what differs is twelve names the closure binds that
xnu-12377 does not define. Two tools changed:

- `tools.prelink --data-word ADDRESS` (`tests/test_prelink_branches.py`): `com.apple.kec.Libm` and
  `com.apple.kec.corecrypto` keep constant tables inside `__text`, and three of their words carry B/BL bits that
  land in the middle of a kernel symbol, which the tool refuses (it will not guess a name). The operator reads
  each and lists it; the tool copies it unchanged, reports it under `branches.data_words`, and refuses a listed
  address that is not such a word. On 27.2.1: Libm `0xfffffe0007f99558` (a coefficient table between
  `___sincosf_stret` and `_powf`), corecrypto `0xfffffe0009ccfefc` and `0xfffffe0009cd81bc` (`0x14292967`, the
  32nd SHA-256 round constant, inside `K256`).
- Patch 0129: the twelve names, as stand-ins of the macOS variant that answer as an absent feature (no hash, not
  found, no match, not supported; Image4's version-2 registration accepted and kept nowhere). Without them,
  `com.apple.security.Image4`'s start jumped to the collection's address of `image4_v2_interface_register` and
  the kernel panicked (`m27-b46`). Each says so on the console when called: in `m27-b47` to `m27-b52` only that
  registration is reached.

**`DtvGraphics` ported to 27.** `kexts/DtvGraphics` now targets 27.2.1's collection (the 13.5 kext is frozen with
its tag): `IOMobileFramebufferLegacy` grew from 447 to 483 slots and from 0x1650 to 0x1de0 bytes, so every slot and
every field the swap engine reads was read again in 27's `AppleParavirtDisplay` and the family (a subagent's port,
reviewed: the comment of each offset names the function of 27 it was read in; `tools/kexthdr check` 0 mismatches
for both classes). One design change: 27's `AppleParavirtDisplay` answers `kIOReturnUnsupported` to
`supported_frame_info`, and so do we. `scripts/build-kext.sh` passes `-DPRIVATE`, which xnu-12377's exported
`kern/task.h` needs. The closure is 32 modules (HFS+, IOSurface, IOHIDFamily, the graphics families,
IOTimeSyncFamily and what they bring) and the image 75 MB, over the loader's 64 MiB cap (Q135): the lab boots use
the 13.5 route's copy of the QEMU loader with a 128 MiB cap (`loader=payload-cap-128MiB-LAB`, `docs/facts.md`).

**Result (`m27-b47` to `m27-b52`).** No panic. `DtvMetalAccelerator` starts with `MetalPluginName DtvMetal`,
`DtvMobileFramebuffer` starts under `IOMobileFramebufferLegacy` (`start 1`, the 1280x800@60 mode announced), and
`dtv-metal-probe` sees the device's names on the service. With the two lab changes, `WindowServer` passes its
set-up and TimeSync, opens our display three times and asks it for its start, size, dot pitch, block 79, frame
information and notifications (`m27-b52`). Its main thread then waits in `RunningBoardServices`, under
`BoardServices`, on `runningboardd`, which runs and does not crash; `QuartzCore`'s render threads are up and wait
on their run loops (`m27-b52`). Nothing reaches the frame yet: no swap, and the frame shows the kernel's early
console. **Next:** what `runningboardd` waits for, then Q141 and Q140 answered rather than worked around.

## L9, after m27-b52: the RunningBoard wall and the logs nobody can read (m27-b53 to m27-b56); the lot paused

**`WindowServer` waits on RunningBoard's handshake (`m27-b53`, `dtvsample=runningboardd,WindowServer`).** Its main
thread is in a `dispatch_sync` on a queue of `RunningBoardServices`, under `BoardServices`; the thread that holds
that queue sleeps in `usleep` under `RunningBoardServices`, again and again: a retry loop. The cache's strings of
that framework name it: "Sending handshake request attempt #%lu to server", "Handshake failed with error: <%@>",
"BUG IN RUNNINGBOARD %d RunningBoard handshakes failed". `runningboardd` runs, does not crash, and after a busy
start under `libMobileGestalt` idles in its run loop: it answers, and refuses. The error itself is in an `os_log`
line (**Q142**).

**No way to read `os_log` yet on this route (Q143).** Three attempts, none gave a line: `log stream` with a
predicate on `WindowServer` and `runningboardd` received nothing in 25 s (`m27-b54`; `diagnosticd`, which serves
live streams, is never spawned in any boot of the route, while `logd` is); `OS_ACTIVITY_DT_MODE=YES` with each
daemon's `StandardErrorPath` sent to a file left both files empty (`m27-b55`, `m27-b56`); and the console blind
spot of the first minutes varies (a probe that reopened the console after 200 s printed nothing, after 260 s it
printed). The 13.5 route read its daemons with `log stream` (`m5-v25f` to `m5-v26x`), so something of 27, or of
this root, is missing there.

**Why the lot stops here.** From `m27-b28` to `m27-b52` each wall was named and passed (two of them only by lab
workarounds); from `m27-b53` four boots went into reading one error and none did. Three daemons now refuse or ignore
their clients — `opendirectoryd`'s membership and API (Q140), `clocksyncd`'s wait for a kernel service (Q141) and
`runningboardd`'s handshake (Q142) — and working around them one by one, with an eight-minute boot each and no
log, does not converge. **Not measured, a hypothesis to test first:** what the first and third share is a server
deciding about a client it receives through XPC, which goes through the client's audit token and, often, its
entitlements; patch 0059 answers `csops` with the XML entitlements and refuses the DER ones, which the daemons of
27 may be the first to ask for.

**The lab image these boots used** (`root-sys-v13f.img`, outside the repository, not a recipe image): root v13
of the recipe, changed in place — the per-user folder of uid 88 (`/private/var/folders/zz/zyxvpxvq6csfxvn_n00000b000002r`
with `0`, `C`, `T`, `X`, owner 88); the membership services taken out of `com.apple.opendirectoryd.plist`;
`com.apple.clocksyncd.plist` moved to `/private/var/tmp`; `OS_ACTIVITY_DT_MODE=YES` and a `StandardErrorPath`
file in the plists of `WindowServer` and `runningboardd`; and lab probes of ours (`/usr/local/bin/dtv-confstr`,
`dtv-euid-probe`, `dtv-odlog`, with Apple's `getconf`, `dsmemberutil` and `log` rewritten and signed ad hoc, and
their LaunchDaemons). Kernel `gfx-b50.macho` (patches through 0129, the closure of `kexts/README.md`), the
13.5 route's 128 MiB-cap copy of the QEMU loader.

**Two details for the next session.** The retry loop is the block of `-[RBSConnection _handshake]`
(`RunningBoardServices+0x26a4` in 27.2.1's cache; the same function at the same offset in this Mac's own macOS 27.0
framework, read with `dyld_info -disassemble`): it logs the attempt, the error, then "Sleeping for %lus before trying
to reconnect" and calls `sleep()`. And patch 0059 refuses the DER entitlements only of a signature that carries none
(it then asks for a transmuted blob it cannot make); `scripts/mkroot-macos.sh` re-signs with the host's `codesign
--preserve-metadata=entitlements`, which writes a DER blob, so a DER read of a re-signed binary should be answered.
Whether every binary of the root carries that blob is the first thing to measure for the hypothesis above.
**Measured on 2026-12-14, in the next section below: every probed binary carries both blobs (XML `0xfade7171`
and DER `0xfade7172`), and the hypothesis is refuted — the wall was the check-in itself (patch 0131).**

## L9, resumed: the log read after the boot, the check-in wall, the first swaps (m27-b57 to m27-b60)

Every boot below: QEMU `virt`, 13 GiB, 660 s, the 13.5 route's 128 MiB-cap loader copy, `security=PERMISSIVE-ADR0019`.
The kernels: `gfx-b57` (patches through 0130), `gfx-b58` (the same plus `--root com.apple.plugin.IOgPTPPlugin` in the
prelink closure: 33 modules, 0 unresolved), `gfx-b59` (`gfx-b58` plus patch 0131).

**Reading the log after the boot (Q143 answered).** Patch 0130 (`dtv_mock_rw=1`, QEMU only): the disk writes the RAM
disk in place, in QEMU's RAM file, instead of the copy-on-write layer, so after the boot the host reads the root
the guest wrote. `scripts/harvest-boot.sh` with `python -m tools.qemuboot harvest|logarchive` (tests
`tests/test_qemuboot_harvest.py`) carves partition 2 of the card out of the RAM file (sparse), mounts it
read-only through a shadow file (the journal is replayed into the shadow), copies chosen guest paths out, and turns
the guest's log store into a `.logarchive` that the host's `/usr/bin/log show --archive` reads; `--uuidtext STORE`
merges a format-string store. The `Info.plist` the host's `log` accepts was found by trial on this Mac (macOS
27.0.1): `OSArchiveVersion` 4, `ArchiveIdentifier`, `EndTimeRef`, and the five `*Metadata` dicts with
`OldestTimeRef`. The lab script `~/dev/darwintv-apple/macos27/bin/boot-card.sh` runs it with `HARVEST=1`.
`python -m tools.uuidtext build|lookup` (tests `tests/test_uuidtext.py`) generates the unified log's
format-string store from macOS's own files: per-image files (`uuidtext/XX/…`, magic `0x66778899`, version 2.1, one
entry per `__TEXT,__cstring` and `__TEXT,__oslogstring`, the image path) and the shared cache's file
(`uuidtext/dsc/<cache UUID>`, magic `0x64736368`, version 2, ranges of 24 bytes, UUID descriptors of 32 bytes; the
layout was checked against this Mac's own dsc header). For 27.2.1 (the OS volume and the SystemOS cryptex): 10176
per-image files and one dsc of 187 MB (6685 ranges, 4115 images), 357 MB in all, kept outside the repository
(`~/dev/darwintv-apple/macos27/work/uuidtext-27.2.1`). On `m27-b57`'s archive the messages that could not be
composed fell from 735738 to 1928 (the rest are our kernel's own, pid 0, whose image the store does not hold).

**The format strings of fat images were wrong until 2026-12-14.** The load commands of a fat file's slices count file
offsets from the slice (`__TEXT` at fileoff 0 in every slice, as `lipo` writes them: checked on `loginwindow` and
`launchd` of 27.2.1 and on `/usr/bin/true`, `curl`, `Finder`, `ls` and `mount` of this Mac), and `tools.uuidtext`
read each slice's sections at the whole file's offsets. Every message of a fat image (`loginwindow`, `authd`,
`storagekitd`, most daemons: all that are not thin) was composed with the string one slice below its address when
its slice was the first one, at 16 KiB, and with a string of another slice otherwise: 103 of the 116 messages of
`loginwindow` in `m27-b66` were so rendered. 9549 of the 10176 per-image files of the store differ after the fix
(test `test_fat_slices_are_read_from_their_slice`). Measured on `m27-b66`'s archive, on the 59 sender images outside
the cache and up to 40 messages each, against the strings the code references around each `senderProgramCounter`:
19 exact, 204 shifted and 872 out of comparison with the old store; 960 exact, none shifted and 135 out of
comparison with the new one. The messages of the cache's images were right throughout. The store of the lab was
rebuilt; what L9 had read through `loginwindow`'s own messages is corrected in its fourth increment.

**The recipe inputs replace the hand-made lab image.** `tools.rootimage.plistedit` with
`scripts/mkroot-macos.sh --plist-edit FILE` (tests `tests/test_rootimage_plistedit.py`): delete/set of a key of
Apple's plists and drop of a path, applied at build time and recorded in the image
(`/private/etc/dtv-plist-edits`); and `--owners FILE` (owners and modes of ours, applied after Apple's). The lab
inputs `configs/macos-27/lab/` (the probes `dtv-logread`, `dtv-csprobe`, `lab-sync`; `membership-off.edits`,
`clocksyncd-off.edits`; `windowserver-dirs.txt` and `windowserver-owners.tsv`) replace the hand-made lab image
`root-sys-v13f.img`: **no image is changed by hand any more** (NEXT_TASK step 4 done).

**`m27-b57` (root v14, kernel `gfx-b57`).** The recipe and the probes, no workaround; the probes' files were
missing from the paths list, so they did not run (the recipe copies only listed paths, extras included). The
harvest gave 810187 lines of log, none composed: the guest's `/private/var/db/uuidtext` stayed empty because
`logd` could not reach `logd_helper` ("Error connecting to logd_helper: Connection interrupted", the guest's
`/private/var/db/diagnostics/logd.0.log`), and `logd_helper` writes that store. Decoded with the generated store:
**192873 lines "Bogus check-in attempt. Ignoring."**, after "[com.apple.xpc:connection] Failed to verify check-in
connection port was derived from the listener connection port (kr=46, sandbox_message_filter_id=#0)" —
`opendirectoryd` among the servers.

**`m27-b58` (root v14b, kernel `gfx-b58`).** The recipe with the lab workarounds `membership=OFF-LAB`,
`clocksyncd=OFF-LAB`, `user-folder=LAB-WINDOWSERVER`, all through recipe inputs: it reproduces `m27-b52` exactly
(29 lines of `DtvMobileFramebuffer`, the same 7 display queries), so the hand-made image is no longer needed; the
lab script's disk guard stopped it after 232 s of user space (the host swaps 11-12 GB while a 13 GiB guest runs on
16 GB). Decoded: 91256 bogus check-ins (`cfprefsd` 64023, `remoted` 13383, `powerd` 13352, `opendirectoryd` 179,
`containermanagerd_system` 167, `runningboardd` 121, `tccd` 25), and **Q142's error**: `loginwindow` "Handshake
failed with error: <Error Domain=NSCocoaErrorDomain Code=4101>" (an invalid XPC reply: `runningboardd` ignored the
check-in).

**The cause, in the kernel.** libxpc asks `mach_port_is_connection_for_service()` of every check-in to a launchd
service; xnu-12377 answers `KERN_NOT_SUPPORTED` (46) while no Mach message filter is registered, and the filter is
the Sandbox kext's, which our macOS variant does not load. Patch 0131 (macOS variant, under `dtv_permissive=1`, ADR
0019, its row in `docs/security-debt.md`) answers as for a service port without a sandbox label: nothing to check.

**NEXT_TASK's hypothesis on patch 0059 (DER entitlements) is refuted by measurement.** The probe `dtv-csprobe`
(`csops` 0, 7, 16 on `logd`, `logd_helper`, `runningboardd`, `opendirectoryd`, `loginwindow`) got flags `0x26000001`
and both blobs (XML `0xfade7171`, DER `0xfade7172`) for every one (`m27-b59`). On macOS 27, libxpc reads a peer's
entitlements with `csops_audittoken` operation 16 (DER), read in this Mac's libxpc (`_xpc_copy_entitlements` →
`_xpc_copy_entitlements_data` with 0x10, then `_xpc_create_from_ce_der`).

**`m27-b59` (root v14b, kernel `gfx-b59`).** The line `dtv: mach_port_is_connection_for_service with no message
filter registered: nothing to check, …, permissive (ADR 0019)`; **0 bogus check-ins, 0 handshake failures**
("Handshake successful with 105"); the guest's `logd_helper` wrote 156 `uuidtext` entries itself; the log of the
boot is 34738 lines instead of 400000 to 800000. `WindowServer` goes much further: "initialization complete",
"Metal compositor activated" (our `DtvMetal`), and calls `swap_begin_gated` four times — **the first swaps of the
route** — but submits none; the frame still shows the kernel's early console. It then aborts (SIGABRT, 16 times in
the boot, respawned by launchd) after five faults of BoardServices: "domain=BKSHIDServices service=<…
BKTouchEvents> : no listener at automatic bootstrap deadline" (and `BKHIDEventDeliveryManager`, `BKTouchStream`,
`BKTouchDeliveryObservation`, `BKHIDEventDeliveryObserver`), preceded by "unable to register bootstrap port
com.apple.CARenderServer: 44f". `WindowServer`'s own launchd plist declares the Mach service
`com.apple.backboard.hid-services.xpc` (`_ExperimentalNonLaunching`): the listener it waits for is its own HID
services, which did not check in. **New open question Q144.**

**Q141, answered for its cause (`m27-b59` `ioreg`, and a static reading of 27.2.1's collection by a subagent): two
causes, neither in the kernel.** (1) `IOTimeSyncDaemonService` is not in `IOTimeSyncFamily` but in its plug-in
`com.apple.plugin.IOgPTPPlugin`, which the closure did not include; with `--root com.apple.plugin.IOgPTPPlugin` it
is "registered, matched" (its `start` publishes the resource and registers, depending on no NIC). (2)
`IOTimeSyncClockManager::start` registers only once `findTimeSyncTimeClockID` finds an `IOEthernetInterface` or
`TSNInterface` with an `IOMACAddress` (the clock ID is the MAC's OUI shifted left 40 plus 24 random bits);
otherwise it arms matching notifications on those two classes and returns true. QEMU runs with `-nic none` and
nothing we load provides an Ethernet controller, so it stays "!registered". No property, device-tree entry or boot
argument gates it (`-timesync_bringup` only replaces a `waitQuiet` by a 5 s sleep). Addresses (unslid, 27.2.1 KC):
`start` 0xfffffe00096840dc, `findTimeSyncTimeClockID` 0xfffffe0009684574, `interfaceMatched` 0xfffffe0009685b10,
`delayedClockIDLookup` 0xfffffe0009683db0, `IOTimeSyncDaemonService::start` 0xfffffe00096ba3d4. The way out: an
Ethernet controller of ours (a small kext publishing a locally administered `IOMACAddress`), not yet written;
`clocksyncd=OFF-LAB` stays. `clocksyncd` waits in turn for the daemon service, the clock manager, then the gPTP
manager (on this Mac's 27.0 `clocksyncd`): the gPTP manager is probably the stop after.

**`m27-b60` (root v14c = v14b without `membership-off.edits`, kernel `gfx-b59`).** The same as `m27-b59` without the
membership workaround: 0 "memberd is not reachable", 0 bogus check-ins, 0 handshake failures; `WindowServer` passes
its set-up (0 `exit(1)`, against 47 in `m27-b57`; "_dirhelper_update_tmpdir: old=(null), new=<private>"), reaches
`swap_begin_gated` (4) and aborts on BoardServices as in `m27-b59` (16 SIGABRT). **Q140 is answered by patch
0131** (the membership services ignored their clients' check-ins); the recipe input
`configs/macos-27/lab/membership-off.edits` has been removed. The root v14c also showed one intermittent signature
failure of the recipe (`authorizationhost`, besides the usual `Dock`): noted, nothing more.

## L9, continued: QuartzCore's shaders and the first frames of the route (m27-b61)

**Q144's cause is not BoardServices (the record of `m27-b60`, read after the boot).** The kernel's crash record of
every `WindowServer` of `m27-b60` (`dtv crash: WindowServer[107] sig 6`, the same for all 16), placed with
`python -m tools.dyldcache place … --names` in 27.2.1's dyld cache: `__pthread_kill` ← `abort` ← libsystem_c (the
noreturn end of `__assert_rtn`) ← QuartzCore+0x264e38 ← QuartzCore `CARenderOGLNew_`+0x24 ← SkyLight (nine frames,
`_SLXServer`+0x72c at the root). The instruction before QuartzCore+0x264e38 is `bl __assert_rtn` with "MetalContext",
"ogl_metal.mm", line 4076 (0xfec) and "metallib_url != nil" (QuartzCore's `__TEXT` dumped from the cache with
`tools.dyldcache` and read in Ghidra, outside the repository): CoreAnimation's Metal context asks QuartzCore's bundle
for `default.metallib`, and the root has no `/System/Library/Frameworks/QuartzCore.framework` at all — QuartzCore's
code is in the dyld cache, and `tools.rootimage.closure` follows Mach-O dependencies, not a framework's resources.
The assertion's text goes to `WindowServer`'s stderr, which nothing reads. The BoardServices faults are faults, not
the abort ("automatic bootstrapping is complete" follows them, and the abort 2.3 s later); "unable to register
bootstrap port com.apple.CARenderServer: 44f" (`BOOTSTRAP_SERVICE_ACTIVE`, launchd's "failed activation … error 37")
is not fatal either; the four `swap_begin_gated` each follow a crash record, the family's teardown of the dead
client with an empty queue.

**The metallib.** The volume's `default.metallib` (187944240 bytes) is a fat file of 21 slices: one AIR slice
(cputype 0x1000017, 2782044 bytes) and twenty AGX binaries (cputype 0x1000013); the SystemOS cryptex has a copy at
the same path (178718224 bytes, the same AIR slice, one AGX slice fewer). The recipe's order of sources (the volume
before the cryptex) takes the volume's; `DtvMetal` answers `targetDeviceArchitecture` with cpu type 0, so Metal
falls back to the AIR slice, which `libdtv-air` compiles.

**The fix, in the recipe and the lab line.** `configs/macos-27/include-trees.txt` carries
`/System/Library/Frameworks/QuartzCore.framework/` and, after the 13.5 route's `m5-v25v`,
`/System/Library/Frameworks/MetalPerformanceShaders.framework/` (85 paths more; root v14d = v14c plus these, built by
the recipe, 703 MiB free). The lab line gets back the 13.5 route's `dtvmetal_software=1 dtvmetal_generic=1
dtvmetal_fc=1`: `m27-b60` booted without them, and `libdtv-air` (a build without the V3D driver) then opens no device
("this build of the library has no GPU driver in it, only software rasterisation") and `DtvMetal` refuses every
texture, state and pipeline ("a depth/stencil state needs the compiler library"). Tag `metal=SOFTPIPE-QEMU`.

**`m27-b61` (root v14d, kernel `gfx-b59`, the lab line plus the three `dtvmetal_*`): the route's first frames.**
"dtvmetal[WindowServer 109]: the compiler library softpipe"; `DtvMobileFramebuffer: present #1 format 0x42475241
1280x800 bytesPerRow 5120` at about 09:37:50 (guest time, 105 s after launchd's first line), then presents without a stop to #18900 at
the end of the 660 s; one `WindowServer` (pid 109) for the whole boot, 0 crash records, no respawn (16 SIGABRT in
`m27-b60`). The frame read from QEMU's RAM at the end (`tools.qemufb read`) is uniformly black: the kernel's early
console is overwritten by `WindowServer`'s frames, which hold nothing — no client draws. **Q144 is answered.**

**The next wall: `loginwindow` and AppKit's appearances (`m27-b61`, 16 SIGABRT).** The harvested log:
"*** Terminating app due to uncaught exception 'NSInternalInconsistencyException', reason: 'Critical error:
required built-in appearance SystemAppearance not found'", raised in `__33+[NSAppearance _initializeCoreUI]_block_invoke`
under `+[NSAppearance _aquaAppearance]` and `-[NSSystemAppearanceProxy init]`; the kernel's record places the abort
under `objc_exception_throw` ← CoreFoundation ← AppKit in a `dispatch_once`. The root has no
`/System/Library/CoreServices/SystemAppearance.bundle` (Aqua.car and the other catalogues, 25 MB compressed): the
same class of cause as QuartzCore's shaders.

**`m27-b63` (root v14e = v14d plus `/System/Library/CoreServices/SystemAppearance.bundle/` in
`configs/macos-27/include-trees.txt`, kernel `gfx-b59`): `loginwindow` passes AppKit's appearances.** 0 crash record
of `loginwindow` (16 in `m27-b61`), one `loginwindow` (pid 106) and one `WindowServer` (pid 103) for the whole boot,
presents to #16920. `loginwindow` goes through its set-up ("Current system appearance", its check-in to the process
manager, "Registered, pid=106"), then libMobileGestalt waits for a SysCfg service and gives up ("giving up waiting
for match - runloop result is 3", "copySyscfgDictionary … enumeration … failed") at 10:05:40, 2.5 min after its
spawn; after that line `loginwindow` logs nothing more in the 7 minutes left, and the frame read at the end is still
uniformly black: nothing is drawn. **New open question Q145.** (The recipe's signing step failed this time on
`Dock`, `SystemUIServer` and `authorizationhost`: the intermittent failure noted for v14c.)

**Q141's controller (`m27-b62`, `m27-b64`).** `kexts/DtvGraphics` gained a third class, `DtvNullEthernet`, an
`IOEthernetController` with no device behind it (written by a fleet worker from a brief, reviewed: the interface is
attached unregistered, given `IOBuiltin` and `IOMACAddress` 02:44:54:56:00:01, then registered; the prior art's
mechanism is cited with its `Upstream:` line), and `tools.kexthdr generate --pure-name` names the pure slot 362
(`getHardwareAddress`) that no Apple subclass of the collection implements. In `m27-b62` (kernel `gfx-q141b`) the
boot stopped at "cannot mount root, errno = 19": `IONetworkController::start` (0xfffffe00094f2610, read in the
collection) begins with `if (!(getFeatures() & 1)) waitForService(resourceMatching("IOBSD"))`, and a controller
matched on `IOResources` waits in IOResources' matching thread, which has to start the HFS kext before `bsd_init`
can mount the root and publish IOBSD. `DtvNullEthernet` now answers `getFeatures` (slot 274) with
`kIONetworkFeatureNoBSDWait` (bit 0); with it (`gfx-q141c`, `m27-b64`) the class starts to the end: "IONetworkController::start
ok", one automatic medium, link valid and active, the interface attached then registered.
The `dtv-logread` probe's `ioreg` (300 s into the boot): `IOTimeSyncClockManager … registered, matched, active` in
`m27-b64`, against `!registered, !matched, active` in `m27-b63` (same root v14e, kernel `gfx-b59`); the rest of the
boot is `m27-b63`'s (0 crash records of `WindowServer` or `loginwindow`, presents to #16680, a black frame). **Q141
is answered**; the lab workaround `clocksyncd=OFF-LAB` is still in the root and is the next thing to lift.

## L9, third increment: an account, and an authentication that never starts (m27-b65, m27-b66)

**`m27-b65` (root v14e, kernel `gfx-q141c`, 1500 s, `dtvsample=loginwindow`): what `loginwindow` does after its
set-up.** Patch 0060 prints, 30 s after `launchd` and then every 60 s, the saved state of every thread of the named
processes and a frame-pointer backtrace, placed with `tools.dyldcache place … --names`: 16 samples. Samples 3 to 5
have the main thread in `SetupAssistantFramework` → `SystemAdministration`; samples 6 to 16 (11 minutes) in one
stack, `___ulock_wait2` ← CoreServicesInternal (`FSURLCopyResourcePropertyForKey`) ← `CFURLCopyResourcePropertyForKey`
← AppKit (`NSApplicationMain`). The harvested log says why (`m27-b64`): "No local users found"
(`com.apple.macbuddy`, `log.txt` line 9322), "Should faceless configure: false": the root v14e has no regular user
(root, the service accounts and `_mbsetupuser`), no `/private/var/db/.AppleSetupDone`, no `kcpassword`, and
`loginwindow` takes the Setup Assistant's path, as on the 13.5 route without the marker
(`docs/research/2026-12-12-macos-display-supervisor.md`). The SysCfg wait of libMobileGestalt is not the wall: bounded
to 5.5 s, on a side thread. Two more causes, measured in every boot: `/System/Library/Frameworks/CoreFoundation.framework/`
is not in the root, and `lsd` (21 SIGSEGV), `systemstatusd` (2) and `UVCAssistant` (12) die in `_CFBundleGetInfoDictionary`
under `_CFBundleCopyBundleLocalizations` (the 13.5 route's `m5-v25`); `lsd` also answers "Error -43 registering path
/System/Library/CoreServices/CoreTypes.bundle", absent too. **Q145 is answered in its causes.**

**The recipe.** `tools.rootimage.account` lays a local account in as files of ours and now writes the setup markers
with it (`/private/var/db/.AppleSetupDone`, the account's `.skipbuddy`); `scripts/mkroot-macos.sh` takes `--account`
and `--loginwindow-plist` (the plist carries the version stamps `loginwindow` compares with the running system:
`configs/macos-27/lab/loginwindow.plist` for 27.2.1). `configs/macos-27/include-trees.txt` carries CoreFoundation's
directory and `CoreTypes.bundle`, `launchagents.txt` the LaunchAgent of `WallpaperAgent` (which draws the desktop
picture on 27). Two faults of the recipe stood in the way of a root that large (7 763 directories): one `--mkdir` per
directory made the command line longer than the host's `ARG_MAX` (now `--mkdir-file`), and the signing step signed a
bundle before its nested code, or twice, or failed for good on `Dock`, whose x86-64 XPC service has an empty `MacOS`
directory on this arm64 image: the overlay now signs a bundle once its nested code is signed, re-signs twice, drops a
bundle without code (listed as `dropped:`) and fails the recipe on a Mach-O left unsigned. A failed run left its
outputs behind, which the account and plist tools refuse: the recipe removes them first.

**`m27-b66` (root v14f = v14e plus the account `dtv`/`darwintv` (uid 501), the markers, CoreFoundation's directory,
`CoreTypes.bundle`, `WallpaperAgent`'s agent and the session probe; kernel `gfx-q141c`, 1500 s,
`dtvsample=loginwindow,SecurityAgent,authorizationhos`; tags `account=DTV-AUTOLOGIN-ADR0019`,
`setup=APPLESETUPDONE`, `login-trees=COREFOUNDATION-CORETYPES-WALLPAPERAGENT`, `probes=LAB-LOGREAD-SYNC-CSPROBE-SESSION`).**
The overlay ends with 11 549 files copied, 789 rewritten, 789 signed, 0 failed, 1 dropped. In the boot: 0 "No local
users found", 0 crash record of `lsd`, `systemstatusd`, `UVCAssistant`, `apsd` or `com.apple.cmio` (21, 2, 12, 9 and
12 in `m27-b65`); `contextstored` 18, `appinstalld` 17, `Installer Progress` 4 (SIGABRT). The main thread of
`loginwindow` (pid 106): 90 s, a synchronous XPC under `SLSInitialize` (TCC); 150 and 210 s, the lock of
CoreServicesInternal; **from 270 s to 570 s its event loop** (HIToolbox `BlockUntilNextEventMatchingListInMode`):
`NSApplicationMain` is passed. Its log, read again on 2026-12-14 with the format strings right (see "Reading the
boot"): `prepareForSession` at 14:29:36, `LoginProgress startLoginProgressWithBootInstall` at 14:29:37,
`continueSessionStartup` at 14:29:40 ("'Setup Assistant' is not running", "will NOT be launching
SetupAssistantSpringboard"), then at 14:29:52.128 "about to detach thread for
invokeAuthPlugin_NORMAL_LOGIN_WAITING_ON_AUTHENTICATION": the path of a login window that waits for a password.
**No automatic login is attempted**: its log has no "autologin", and `-[Login1 do_autologin_check]` is called only at
the end of `-[Login1 doLogin]`. The thread enters `-[LoginApp invokeAuthPlugin_NORMAL_LOGIN_WAITING_ON_AUTHENTICATION]`
at 14:29:52.145 and never reaches "Login Window Started Security Agent" nor `[authRefMgr login]`
(`AuthorizationCopyRights` to `authd`, which launches `SecurityAgent`): from the 4th sample on it is in `dispatch_once`
under `+[UserInfo sharedUserInfo]`, three frames under `[[LoginAuthRefMgr alloc] init]`. The singleton's block runs on
another thread, which logged `-[UserInfo startMultiUserManagement]`: "already on thread, starting
multiUserController" at 14:29:11.872, and is from the 4th sample on in a synchronous XPC call of
`DiskManagement.framework` to `com.apple.storagekitd.dm` (connected at 14:29:19.584). `storagekitd[201]` received it at
14:29:22.030 ("Creating session for direct daemon access", "Initializing DM Manager"), connected to
`com.apple.storagekitd.dm` and to `com.apple.authd`, said nothing more and exited at 14:33:28; the client's thread is
in the same `mach_msg` seven minutes later. `launchd` creates no `user/501` (it answers `loginwindow` in `[user/88:]`),
and `authorizationhost`, `SecurityAgent` and `coreauthd` are never launched — on the 13.5 route's desktop boot
(`m5-v26u`) the three are spawned before "`(user/501) created`". The frame read at the end and the single image of the
watch are uniformly black: `tools.qemufb check` says `not-desktop` for both. **New open question Q146.** A second wall
is seen behind it: at 14:35:54 an OpenDirectory trigger says the record of `dtv` was modified, `LUIUserController`
starts a timer on the main thread (its last line), and from the 11th sample on the main thread is in
`pthread_mutex_lock` under LoginUIKit while six threads of OpenDirectory callbacks wait on a monitor (Q148).

**Reading the boot.** The first reading of `m27-b66` was wrong, and so was every reading of `loginwindow`'s own
messages before it: the store of format strings of `tools.uuidtext` gave `log show` the string one slice below the
true one for every fat image (see "The format strings of fat images were wrong until 2026-12-14"). The lines "EFI
unlock success", "all apps to be quit" and "ess_notify_lw_session_unlock" quoted in the first version of this
section were artefacts of that shift. What the kernel's samples showed stands. The sampler loses a newline at times
on the serial console and writes two records on one line: a reader cuts the log on every "dtv sample: ". The session
probe stopped after `date`: `/usr/bin/uptime` never returned (Q147); the probe now kills a command that runs
longer than 30 s.

## L9, fourth increment: the daemon that waited for itself, and the agent that cannot find AppKit (m27-b67, m27-b68)

**`m27-b67` (root v14g = v14f plus the wallpaper's trees and images and a session probe with a 30 s limit; kernel
`gfx-q141c`, 1500 s; `dtvsample=loginwindow,SecurityAgent,authorizationhos,storagekitd,configd,authd,coreauthd`; tags
`sample=LOGINWINDOW-SECURITYAGENT-AUTHORIZATIONHOST-STORAGEKITD-CONFIGD-AUTHD-COREAUTHD-0060`,
`wallpaper=TREES-IMAGES-SONOMA`, `sessionprobe=LIMIT-30S-UPTIME-LAST`).** The overlay ends with 11 587 files copied,
0 failed. The harvest (83 760 lines) is the first composed with the store of format strings rebuilt by `7af6663`.
`storagekitd[208]`: "Starting SKDaemon..." at 16:19:52, "-[SKBaseManager init]: Cocoa framework supported: NO" 41 s
later, "Creating session for direct daemon access" and "Initializing DM Manager" at 16:20:34.991, then
`getUserCurrentLocalization IntErr=1 retLoc=(null)` (DiskManagement) and two connections, to `com.apple.storagekitd.dm`
— its own endpoint — and to `authd`; nothing more. The kernel's samples 8 and 14 put a thread of the daemon's workqueue
in `xpc_connection_send_message_with_reply_sync` under Foundation, with the same frames of `DiskManagement`
(+0x42990, +0x42b08, +0x42bc4, +0xba6c, +0xb9d0, +0x42f7c) as `authd` and as the thread that initialises `UserInfo` in
`loginwindow`; the main thread waits on a condition variable inside the `dispatch_once` of the manager. `launchd` exits
the daemon for idleness after 382 s and spawns it again: the same. The host gave the reference: on 27.0.1,
`/usr/bin/log show --predicate 'process == "storagekitd"'` has "Cocoa framework supported: YES", then "Initializing
DM Manager", "Retrieve User by ID", connections to `cfprefsd` and `authd`, "Session thread", "DM Manager initialization
done" 32 ms later, and no connection to `storagekitd.dm`.

**The cause, read in the cache.** The code was read in the cache itself: an image extracted by hand for an earlier
reading was not faithful (its bytes at the counter of a log line were not the cache's). The counters of `log show
--style ndjson` (`senderProgramCounter`, `backtrace.frames[].imageOffset`) are offsets in the sender's image.
`-[SKBaseManager init]` (StorageKit+0x1a98) stores 1 at its offset 8 only when `+[NSBundle bundleWithIdentifier:]`
answers for the constant "com.apple.Cocoa" (StorageKit+0x2bbfc9b8). In `-[DMManager initWithSK_DM_Delegate:]`
(DiskManagement+0x42d80) the call at +0x42e98 is `getUserCurrentLocalization()` (+0x1f6c): `+[NSBundle
bundleWithIdentifier:]` for "com.apple.DiskManagement" (DiskManagement+0x30ce1fb8), which returns nil at once when the
bundle is not found. **At +0x42e9c `cbz x0, +0x42f74`:** with nil the manager takes the path of the samples' XPC
session (+0xb9d0 is on it), with a value it keeps the delegate's direct session (+0x42ea0 to +0x42ff8, through
`_DMIsRunningBaseSystemThusInstallationIsOngoingOrBootedToRecovery`). The daemon's own start needs the bundle of
`DiskManagement.framework`, and the root had no file of it: the volume keeps the framework's `Info.plist`
(`com.apple.DiskManagement`) and `Base.lproj` under `Versions/A/Resources`, and the lists of the closure follow code.
`190ab93` adds the directories of `Cocoa`, `DiskManagement` and `StorageKit` to `configs/macos-27/include-trees.txt`.

**`m27-b68` (root v14h = v14g plus the three directories, 11 605 files copied, 0 failed; kernel `gfx-q141c`, 1500 s;
same line, tag `bundles=COCOA-DISKMANAGEMENT-STORAGEKIT`).** `storagekitd[264]`: "Cocoa framework supported: YES" at
17:23:44.398, "Initializing DM Manager" at 17:23:44.488, "Retrieve User by ID", `cfprefsd`, `authd`, "Session thread",
**"DM Manager initialization done" at 17:23:50.979**; 42 ms later its listener takes the connection of `loginwindow`
(pid 107), which it serves in 70 ms, then `authd`'s (pid 212) and a third client's. Its first sample has nine threads,
all waiting for an event. `loginwindow[107:601]` leaves `-[LoginApp
invokeAuthPlugin_NORMAL_LOGIN_WAITING_ON_AUTHENTICATION]`: **"Login Window Started Security Agent" at 17:24:01.413**;
`authd` sets the code-signing requirement of `com.apple.SecurityAgent` on its connection at 17:24:02.118; `launchd`:
"Successfully spawned SecurityAgent[289] because ipc (mach)" at 17:24:02.391 — the first time on this route. **Q146 is
answered.** The frame stays black: no session opens.

**The next wall: `SecurityAgent` aborts.** A second after each start, 17 times (until "Too many corpses being
created"), `launchd`'s spawn returning "exited due to SIGABRT": "*** Terminating app due to uncaught exception
'NSInternalInconsistencyException', reason: 'Can't find AppKit resources.'". The crash's frames, placed in the cache,
go from `objc_terminate` through Foundation+0x15f6c8 into AppKit+0x10b20, +0x10988 and +0x10914: the code at
AppKit+0x10950 is `_NSLocateKitBundle` — `+[NSBundle bundleWithIdentifier:@"com.apple.AppKit"]` (+0x109f0), the
candidates enumerated and `+[NSBundle bundleWithPath:]` (+0x10aac), then `-[NSAssertionHandler
handleFailureInFunction:file:lineNumber:description:]` (+0x10b1c) with the constants "NSBundle
*_NSLocateKitBundle(void)", "NSApplication.m", 8364 and "Can't find AppKit resources.". No file of `AppKit.framework`
was in the root (6.5 MB on the volume: 124 plists, 97 loctables, 44 nibs, 6 asset catalogs), nor of seventeen other
frameworks in the agent's load commands whose Resources the volume holds. `f19a0c7` adds the eighteen directories
(28 MiB). **New open question Q150**, and the lesson for Q137: the closure follows code, and a framework whose code is
in the dyld cache leaves no file in the root unless its directory is named — it has stopped this route five times
(`lsd` with CoreFoundation's directory and `CoreTypes.bundle`, `loginwindow` with `SystemAppearance.bundle`,
`WindowServer` with QuartzCore's shaders, `storagekitd` with `DiskManagement.framework`, `SecurityAgent` with `AppKit`).

## L9, fifth increment: the agents Apple signed, the automatic login, and the daemon it loses (m27-b69 to m27-b74)

**`m27-b69` (root v14i = v14h plus the eighteen directories of Q150's fix, `f19a0c7`; kernel `gfx-q141c`, 1500 s).** `SecurityAgent` lives
and `authd` refuses what it answers: "the responder does not satisfy the required code identity", the requirement being
`identifier "com.apple.SecurityAgent" and anchor apple` (-67050), the same for `authorizationhost`; `loginwindow` exits
("AuthorizationRef doesn't have a username") and `WindowServer` with it, eleven times. The recipe re-signed the agents
and their plugins ad hoc, as it does every rewritten file, and no signature of ours satisfies "anchor apple". The fix
keeps Apple's signature where the file was not rewritten: the three trees of
`configs/macos-27/apple-signed-trees.txt` (`SecurityAgent.bundle`, `authorizationhost.bundle`,
`SecurityAgentPlugins/`) are copied as they are (`6028155`, `064421f`), the kernel emulating the PAC instructions of the
Mach-O arm64e that are left as Apple signed them. The relaxation of `authd` that ADR 0019 would have allowed is set
aside. **Q151.**

**`m27-b70` (root v14j = v14i plus the three trees; same kernel).** No refusal; `authorizationhost[323]` is spawned;
the automatic login is attempted and the password verified ("Authentication succeeded"). `AppSSODaemon` aborts 24 times
("Unable to get system volume len: -1", then "NULL cString"): `PlatformSSOCore` asks `sysctlbyname("kern.bootuuid")`,
which reads `/chosen/boot-uuid`, a property iBoot writes and our ADT never had; `SecurityAgent` waits for it forever.
The first `SIGSEGV` of `opendirectoryd` is seen here. `m27-b71` puts the UUID in the card's ADT (`BOOTUUID=1`): nothing
changes, because **`tools.qemuboot` repacks the payload of every boot** — the ADT in the RAM of `m27-b71` is the card's
without the UUID, while the kernel read the time from the repacked one. `1a4c116` gives `tools.qemuboot --boot-uuid`.
**`m27-b72`:** "rooting via boot-uuid from /chosen", no abort of `AppSSODaemon`; `SecurityAgent` aborts 7 times on
"NSImage requested a variant from a symbol that wasn't found in the asset catalog": the login screen of macOS 27 is
LoginUIKit's, drawn with SF Symbols, and `SFSymbols.framework` has no `CoreGlyphs.bundle` in the root. `edd62fc` adds
the tree. **Q152, Q154.**

**`m27-b73` (root v14l = v14j plus `SFSymbols.framework` and the Data template's log directories, `1b23579`; kernel
`gfx-q142a` = patch 0132; tags `sfsymbols=COREGLYPHS`, `logs=DATA-TEMPLATE-LAB`, `exit0=TRACED-0132`).** The lists of
this root exposed a fault of the lab README's recipe: `grep -v '^#' file1 file2` names the file of every line, and the
five log directories reached no merged list; `5c5e27b` corrects the recipe and adds a test. No abort of the agent: it
goes to "doing autologin because this is the first time loginwindow has been run since boot", "Attempting to autologin
user dtv", "Autologin proceeding", "Verify basic credentials", and `loginwindow` reaches `-[LoginApp
continueSessionStartup]`. Then `SecurityAgent` dies of SIGILL on `eor3.16b` (`0xce000820`, vImage+0xc5a4, under
`vImageConverter_CreateWithCGColorConversionInfo`): the userland of 27 runs the SHA-3 group with no feature check and
QEMU's `cortex-a76` has none (Q102). The exit of `WindowServer` with 0 in the first minute is read with patch 0132: it
is SkyLight's own countdown (Q153). Patch 0133 emulates the four words at EL0 under `dtvsha3=1`.

**`m27-b74` (root v14l; kernel `gfx-q142b` = patches 0132 and 0133; `dtvsha3=1 dtvtrap=1`; tags `sha3=EMULATED-0133`,
`traps=COUNTED-0089`).** The SHA-3 wall is lifted: 8 words in 25 minutes, `sigill=0`, and the agent lives 16 minutes.
The unified log of the harvest shows what the serial line could not: the automatic login **verifies the password**
(`authorizationhost`, "Authentication succeeded") and **loses the answer**: `opendirectoryd[72]` takes its SIGSEGV
(`_os_unfair_lock_lock` on a lock at 0, on a dispatch worker) at 22:04:50, leaves at 22:05:38, PAM receives
`XPC_ERROR_CONNECTION_INTERRUPTED` ("Unexpected error code from ODRecordVerifyPassword(): 10002"), `authd` goes back to
`prelogin`, and `SecurityAgent` shows the window "after an error" ("Error -14090 mapped to 3", "Authentication failure
type = 3"). The crash has the same offsets from the executable in `m27-b70` to `m27-b74`: two of them outside the
1 MiB of the binary, in an image nothing names (Q157). On the fallback window the list of users takes ten minutes
(seven "semaphore_wait waited 30s - query node internally", the nodes one by one: Q159), then the agent dies of SIGSEGV
in AvatarKit and VFX: the avatar's five trees and their 68 MiB of Resources were not in the root (Q158, `f658198`).
The session probe, meanwhile, had written one pass per boot since `m27-b70`: `sysctl hw.memsize vm.swapusage` never
returns (Q156); `4367f0f` writes the summary before the measures.

## L9, sixth increment: the guard that lets the password be answered, and the lock nobody releases (m27-b75, m27-b76)

**`m27-b75` (root v14n = v14l plus the five trees of the avatar, `f658198`; kernel `gfx-q142b`; tags
`avatars=AVATARKIT-CONTENT-VFX-TREES`, `crashscan=OPENDIRECTORYD`, `dtvsample=…,opendirectoryd`).** The trees change the
logs and not the death: with them `SecurityAgent` logs no more "`contentFrameworkBundle` is NULL" but, a second after
"Showing user list and focusing on user: DarwinTV (501)", AvatarKit's "[Cache] Shared cache is not writable",
"Condition 'perAppCacheIsWriteable' failed" and "Failed to create sudiv data cache folder", and dies of the same SIGSEGV
four seconds later, and again in its relaunch (Q158: the home of `_securityagent` is not in the root).
`opendirectoryd[72]` dies at the password's verification as in every boot since `m27-b70`, and `m27-b75` names it: the
frames outside the executable are the module PlistFile of Open Directory (mh+0x1ec000), whose symbols give the stack
`_odm_RecordVerifyPassword` → `__plistfile_verify_password_and_update_record` → `_sepCredential_list_credentials`, a tail
call to `_securetoken_helpers_list_unlockrecords` on a NULL context (the root is not APFS: "SecureTokens are not
supported for '/private/var/db/dslocal/nodes/Default'"), → `os_unfair_lock_lock(0)`. The daemon dies because the password
is right. (A first reading took the frames for anything but calls: the tool disassembled the `arm64e.x1` slice of the
universal files, where exec loads the one of subtype 2.) **Q157.**

**The guard (`9dd240a`).** `tools.rootimage.codeedit` writes instruction words of ours in a Mach-O of the root, after the
pointer-authentication rewrite and before the ad hoc signature, and only where Apple's words are as the edit file says
(`configs/macos-27/lab/sepguard.edits`, boot tag `sepcredentials=NULL-GUARD-LAB`): three words make the tail call answer
NULL when the context is NULL, what the function answers for a NULL argument and what its caller handles. The password is
verified as Apple's code verifies it: no security relaxation, a lab workaround for a root that is HFS+ on the bench and
on the board.

**`m27-b76` (root v14o = v14n plus the guard; tag `sepcredentials=NULL-GUARD-LAB`).** The guard holds: no `dtv crash:
opendirectoryd`; 35 s after "Authentication succeeded ... Adding SRP hash" the daemon logs "Post-authentication ...: not
adding first user SEP credential, user is not eligble". `loginwindow` reaches "login state: ReturnFromAuthCopy",
`-[Login1 doLogin]` for userID 501 and `launchWorkspace`, launchd creates `user/501` -- and no `gui/501` comes: the main
thread of `loginwindow` writes nothing more after securityd's "Creating login keychain", and samples 12 to 15 are the
same, `psynch_mutexwait` under `pthread_mutex_lock` of ASL's global lock, called from Security's `syslog(LOG_ERR,
"Couldn't create temp file %s: %s")`, the atomic file of the login keychain in a home without `Library/Keychains`. The
lock is held by a dispatch worker of the same process, in `asl_log` from libsystem_info ("%s called triggering group
enumeration") → the synchronous XPC call of libsystem_asl to `com.apple.analyticsd.messagetracer` (MessageTracer),
waiting for a reply that never comes: `analyticsd` exits with 1 at each of its 117 launches of the boot ("[Sandboxing]
failed to resolve user's home directory"), `nsurlsessiond` as often. A Mac's Data volume holds the home folder of each of
its 40 system accounts under `/var/db`; the root had 12. The same lack explains Q158: "GetUserDomainRootRef: Failed
looking up user domain root; url='file:///var/db/securityagent/'". **Q158, Q160.**

**The fixes.** `a0abf4d`: the account's home has `Library/Keychains`. `68345f5`: `homes-dirs.txt` and `homes-owners.tsv`,
the 28 folders with the uid, gid and mode of this Mac (tag `homes=DATA-HOMES-LAB`); with them the root no longer fits in
9600 MiB (v14o had 100 MiB left): 9900 MiB. `7341edd`: `apsd` and `mobileactivationd` left out of the image
(`push-off.edits`: "object cannot be nil (key: ProductType)", a `brk` at mh+0x5a404; both are clients of Apple's servers,
and both loop).

## L9, seventh increment: the session of uid 501 opens, and the call that kills Dock (m27-b77, m27-b78)

**`m27-b77` (root v14p = v14o plus the home folders of 28 system accounts, CoreDuet's store and the account's
`Library/Keychains`, `a0abf4d` and `68345f5`; kernel `gfx-q142b`; tags `homes=DATA-HOMES-LAB coreduet=DIR-LAB
keychains=ACCOUNT-DIR`).** The lock of ASL is not taken: the log has no "failed to resolve user's home directory" and
no "Couldn't create temp file", and 560 s after the kernel's start launchd enters `gui/501` and spawns under uid 501
`Dock[427]`, `Finder[439]`, `SystemUIServer[436]`, `ControlCenter[431]`, WindowManager, NotificationCenter, pboard,
CoreServicesUIAgent, UserEventAgent, talagentd, usernoted and iconservicesagent: the first session of a user on the
route. No desktop follows: `Dock` is aborted 17 times, `AirPlayXPChelper` 16 and `analyticsd` 15, on libxpc's assertion
`"matched == (match_result.error_code == AICMR_MATCH)"`, and `WallpaperAgent` is never spawned. `WindowServer` has four
pids (112, 162, 192 for twenty minutes, 1012): Q153 again, with 18 aborts of `contextstored`, 14 traps of
`mobileactivationd` and 12 aborts of `apsd` loading the boot.

**The cause (Q162).** libxpc checks the code requirement a process sets on its peers with `__mac_syscall("AMFI", 102,
&args)` (libxpc+0x471a0): a structure of 64 bytes (the code of 32 bytes, the address of the requirement's text and its
length, the address of a result of 0x404 bytes whose first word is an error code, 0 for a match), then a call 103 with
a NULL argument. `matched` is the call's return and that word; +0x3c504 asserts that they agree. Dock sets the
requirement from its own code (Dock+0x112768 ← +0x1014f8 ← +0x101520 ← +0xd8d50, through libswiftXPC). This kernel
loads `AppleMobileFileIntegrity.kext` without calling its start: patch 0047 registers "DarwinTV AMFI", which has no
`mpo_policy_syscall`, so `__mac_syscall` (`security/mac_base.c`) answers ENOPOLICY, the result stays as the caller
zeroed it, and the assertion kills the process.

**The workaround.** Patch 0134 (`ae17e6b`, `security/mac_dtv_amfi.c`, modelled on the "Quarantine" stand-in of patch
0115): a policy named "AMFI" whose `mpo_policy_syscall`, under `dtv_permissive=1` only, answers 0 and writes 0 to call
102 (every code matches every requirement), 0 to call 103 and ENOPOLICY to the others; the kernel line "dtv: AMFI (code
requirement answered match) permissive (ADR 0019)", the boot tag `amfi=CODE-REQ-MATCH-0134-ADR0019`, a row of
`docs/security-debt.md`. Nothing is checked: as the SEP guard's, it is the price of the lab's desktop. `66bcc1c`:
`contextstored` and `nsurlsessiond` left out of the image (`loops-off.edits`, tag `loops=OFF-LAB`) with `apsd` and
`mobileactivationd` (`push-off.edits`): B3 wants no relaunch loop, and nothing of the desktop needs them. Kernel
`kernel.variant-b62`, prelink `gfx-q142c`, root v14q.

**`m27-b78` (root v14q = v14p without `apsd`, `mobileactivationd`, `contextstored` and `nsurlsessiond`; kernel `gfx-q142c`;
tags `push=OFF-LAB loops=OFF-LAB amfi=CODE-REQ-MATCH-0134-ADR0019`).** The stand-in holds: "dtv amfi: policy registered
(0)", "dtv: AMFI (code requirement answered match) permissive (ADR 0019)", a call 102 of `analyticsd` answered, no
assertion on the console. The session lives: `gui/501` at T+566 s, then `Dock[397]`, `Finder[404]`,
`SystemUIServer[401]`, `ControlCenter[399]`, pboard, WindowManager, NotificationCenter, talagentd,
CoreServicesUIAgent and UserEventAgent, one pid each and no crash record; "App ready for Finder, and finder is to be
front" at 03:00:34 of the guest. **Still no desktop.** The frame stays black until the last minutes (2 510 pixels
not black at the end, the band of the Dock on rows 372 to 377: `Dock` began to draw eight minutes after its start);
`WallpaperAgent`, asked for at 03:08:21, exits with 1 after 50 s, 40 s and 100 s and logs nothing (Q164); at 03:11:44
`loginwindow` dies of SIGSEGV on the stack of Q158 (an avatar drawn by LoginUIKit: the lock screen), the session is
torn down and `WindowServer` leaves with 0. **Read:** an hour of TCG with no input. `loginwindow` logs "scheduling
idle timer in 759.9s" when the session opens ("targetUserIdle = 1200.0": `idleTime` of `com.apple.screensaver`), so
the screen saver was due at 03:10:08; `-[ScreenSaverDaemon idleTimePreference]` arms no timer for a value of 0
(Q163). **Read too, in the counts of launchd (Q165):** `airportd` 76 launches in exit(255), `xprotectd` 37 in exit(1)
(DataDetectorsCore's directory is not in the root), `digest-service` 23 in exit(1), `coreduetd` 17 aborts
(`/System/Library/DuetKnowledgeBase` is not in the root), `containermanagerd.system` 84 launches in exit(0), and
`cloudd` retrying 8161 times a look-up of `nsurlsessiond` that had just been left out: a daemon removed moves its
loop to its client. The first `WindowServer` leaves as before (Q153). In SkyLight the countdown is armed only while
the byte at +0x68a931a1 is 1, which the loop of the arguments clears for `-debug` (+0xc5650): the lever of B3.

**Where it stands.** The root is made by the recipe and opens the session of uid 501: in `m27-b78` `loginwindow`,
`Dock`, `Finder`, `SystemUIServer` and `ControlCenter` each keep one pid, and no desktop follows. What stands between
the session and a desktop, read in `m27-b78`: `WallpaperAgent`, which exits with 1 after 40 to 100 s; the daemons launchd relaunches in a loop (Q165); the screen saver, which locks the session at 20 minutes;
and for B3, the exits of `WindowServer` with 0 in the first minutes (Q153), whose lever is read but not yet measured.

## L9, eighth increment: one `WindowServer`, the containers' configuration, the stand-in's extension and the display that sleeps (m27-b79 to m27-b81)

**`m27-b79` (root v14r = v14p plus CoreDuet's event stream, the tree of DataDetectorsCore, `nsurlsessiond` back with
hand-made folders, `airportd` and `digest-service` out of the image; kernel `gfx-q142c`, patch 0134; tags
`wsdebug=NO-COUNTDOWN-LAB screensaver=OFF-LAB nsurlsessiond=FOLDERS-LAB xprotect=TREE-LAB coreduet=DIR-LAB`).** With
`-debug` in its arguments `WindowServer` keeps its first pid for the whole boot (`WindowServer[111]`): the countdown of
Q153 is not armed, and B3's first condition is met. With `idleTime` at 0, `loginwindow` schedules no idle timer: the
session is not locked at 20 minutes and `loginwindow` does not die in the lock screen's avatar (Q158, Q163). At 25
minutes the session of uid 501 has one pid each for `loginwindow[105]`, `Dock[365]`, `Finder[372]` and
`SystemUIServer[370]`, and no crash record for any of them. `WallpaperAgent` exits with 1 ten times, 40 to 100 s after
each launch, from libsystem_secinit's initializer: `containermanagerd` answers 149 INVALID_CONFIG_FILE to every
container query, because the configuration plists of `ContainerManagerCommon` (31 files, 120 KiB, on the volume) are not
in the root (Q164). Three hypotheses are measured wrong: `/System/Library/DuetKnowledgeBase` changes nothing for
`coreduetd` (18 aborts), the tree of `DataDetectorsCore` nothing for `xprotectd` (91 launches in exit(1)), and the
hand-made folders of `nsurlsessiond` nothing for the daemon (114 launches in exit(1), Q166). The last frame is black.

**`m27-b80` (root v14s = v14r plus the tree of `ContainerManagerCommon` (`823f532`, `cmconfig=TREES-LAB`), the tree of
`CoreDuet.framework` (`coreduet=TREES-LAB`), pkd (`3d648b5`, `pkd=LAB`), `xprotectd` without `KeepAlive` (`50b51ee`,
`xprotectd=NO-RELAUNCH-LAB`) and `nsurlsessiond` throttled to an hour (`de9120c`, `nsurlsessiond=THROTTLED-LAB`); same
kernel).** `containermanagerd` answers its clients: 0 answer 149, and the containers of `com.apple.wallpaper.agent` and
`com.apple.notificationcenterui` are made under `/Users/dtv/Library/Containers`; the daemon and its system instance are
launched once and stay. `xprotectd` and `nsurlsessiond_privileged` are launched once. `coreduetd` aborts once instead of
18 (the fault that precedes it names a resource of `PeopleSuggester.framework`: the next tree). But the session's agents
are no better for it: `WallpaperAgent` dies of SIGTRAP 19 times, `NotificationCenter` 19 times, and `ControlCenter`
aborts 8 times. The cause is read in the unified log and the cache: secinitd cannot issue the extension of the
container's `Data` ("sandbox_extension_issue_file_to_process failed … 2", 20 and 15 times), because the kernel's Sandbox
stand-in answers ENOENT to the issue of an extension by design (patch 0048 of DarwinTV: 1256 failures in this boot, 280
in `m27-b79`), and the reply that comes without the extension ends in libsystem_secinit's `_libsecinit_fatal_error`
(Q166). The black frame has its cause too: powerd starts with "display timer 10" on a root without
`/Library/Preferences/com.apple.PowerManagement.plist`, and SkyLight's policy puts the display to sleep as soon as it is
published, four minutes after the session's agents register (Q167).

**Patch 0135 (`93bc7c2`, boot tag `sbext=TOKEN-0135-ADR0019`).** In the macOS variant of the kernel, under
`dtv_permissive=1`, the stand-in of `third_party/xnu/bsd/kern/amfi_static.c` answers call 5 of
`__mac_syscall("Sandbox", …)` by writing a token of its own into the caller's buffer and returning 0, and prints once
"dtv: Sandbox (extension issue answered with a token of ours) permissive (ADR 0019)". It is a relaxation of the
permissive development profile (ADR 0019): a row of `docs/security-debt.md` names the test that raises it, a boot where
Apple's `Sandbox` policy is loaded and issues real extensions.

**`m27-b81` (root v14t = v14s plus `/Library/Preferences/com.apple.PowerManagement.plist`, `5e51490`,
`displaysleep=OFF-LAB`; kernel `kernel.variant-b63`, prelink `gfx-q142d`, patch 0135).** The two changes hold. The
kernel line is on the serial log at the second minute, after "sandbox: biomed op 5", and the boot has 0
"sandbox_extension_issue_… failed: 2" (`m27-b80`: 1256). powerd starts with "Sleep timer 1 display timer 0", the policy
WindowServer publishes is "T: 0.00", and nothing dims or sleeps the display: Q167 is answered. But the session does not
open, and the journal says why: once a token is in hand, its consumers go to the kernel for the second half. `cfprefsd`
logs "sandbox_extension_consume failed: 2 (No such file or directory)" and "Unable to consume sandbox extension" for
each extension a client issues for the folder of its preferences, CFPreferences faults ("cfprefsd has failed to consume
a sandbox extension. Bailing out.") and asks again, 1,529 times for `SecurityAgent` between 05:16:21 and 05:21:08;
`authorizationhost` verifies the password at 05:21:52, and the agent goes no further before the end of the boot. Read
again in libsystem_sandbox: the consumption is call 6 (`sandbox_extension_consume`, +0x1124: `mov w1, #6` at +0x1174),
which the stand-in answered `ENOENT` like every call that must return data; the stand-in's comment, and the message of
0135, had taken call 6 for an update and call 3 for the consumption, and no process had called 3 in `m27-b80` or
`m27-b81` to prove them wrong.

**Patch 0136 (boot tag `sbconsume=TOKEN-0136-ADR0019`).** Under the profile, call 6 answers 0 when the token it is
handed is the text call 5 wrote, and `ENOENT` for any other text; the first consumption prints "dtv: Sandbox (a token of
ours is consumed) permissive (ADR 0019)". Its argument is a word table whose first word is the address of the token's
text. The first kernel of the patch (`m27-b82`) panicked 2.5 minutes in, "Kernel data abort" with `far` 0, right after
"sandbox: cfprefsd op 6": `copyinstr` of this xnu stores through its last argument before anything else
(`osfmk/arm64/copyio.c`), and the patch had given it NULL. The commit of the patch in the kernel's tree was amended
before its patch file was committed anywhere, and the corrected kernel is `kernel.variant-b65`, prelink `gfx-q142f`.

**`m27-b83` (root v14t, kernel `kernel.variant-b65`, prelink `gfx-q142f`).** With the token consumed, the automatic
login completes: `SecurityAgent[228]` at 05:58:36 without one fault of CFPreferences (1,529 in `m27-b81`),
`authorizationhost[255]` 54 s later (`m27-b81`: 4 min 39 s), the session of uid 501 at 06:01:45, and launchd spawns
once each `Dock[302]`, `ControlCenter[303]`, `Finder[306]`, `SystemUIServer`, `NotificationCenter`, WindowManager,
pboard, CoreServicesUIAgent, UserEventAgent, talagentd and usernoted; none of them dies before the end of the boot,
`WindowServer[102]` keeps its pid, and the display is never put to sleep. Q166 is answered for the issue and the
consumption, Q167 for the display. What is not reached: the desktop. The frame stays black for the whole boot, and
`com.apple.wallpaper.agent` is never asked for. The boot cannot be read past its opening of the session: the unified
log stops at 06:01:44, 13 s before `Dock` (50 103 lines; `m27-b80`: 156 455 to the end), while logd goes on
logging in its own file; it had just logged "Time zone changed, updating file headers" a second time, after the
wall clock was adjusted at the login. Two more things are measured on the way: the root holds 367 MiB free at its
mount, and the lab's session probe has never made a second pass (`m27-b78` to `m27-b83`: its file ends at the images
of opendirectoryd), so no table of `ps` has shown a session yet. Q168 carries the three, and `m27-b84` measures
them: the probe without the images, printing `df` at each pass; a root 500 MiB larger; the tree of
`PeopleSuggester.framework` for coreduetd's last abort.

**`m27-b84` (root v14u: the session probe without the images of opendirectoryd, 500 MiB more, the tree of
`PeopleSuggester.framework`; same kernel).** The log is whole: 98 894 lines to the end of the boot, so the cut of
`m27-b83` held to the root's free space (735 MiB free at T+10 min here). `coreduetd` no longer aborts. What the log
says of the session: `loginwindow` goes to the end of the login (keychain and keybag unlocked, the transition
"already complete" at 06:56:12) and kickstarts the agents; the Dock is blocked while the per-user `lsd` seeds its
database, then logs "Bypassing wallpaper window creation in the Dock": the desktop picture is the wallpaper agent's,
and nothing asks for that agent in the boot. `iconservicesagent` aborts on the Dock's first request for an icon, six
times. The first pixels come 20 minutes in, a line of text at the top right. The agents live: one pid each for
`Dock`, `Finder`, `SystemUIServer`, `ControlCenter`, `WindowServer` and `loginwindow`, no crash, no exit. The session
probe made one pass, in 422 s.

**`m27-b85` (root v14v = v14u plus `wallpaperagent.edits`; same kernel; 2100 s).** With `RunAtLoad` the wallpaper's
agent is spawned 73 s after the session, passes secinitd, talks to the window manager, and dies nineteen minutes in on
a Swift cast: the discovery service of ExtensionFoundation answers through a bundle whose directory is not in the
root, and launchd registers a bundle's XPC services only when the bundle is there. Ten minutes before, launchd had
answered "No such process" to `com.apple.linkd.autoShortcut`. The console names four more services the session's
agents ask for and the root does not hold (`com.apple.dmd.policy`,
`com.apple.coreservices.lsbestappsuggestionmanager.xpc`, `com.apple.FileProvider`, `com.apple.fonts`), and the Dock's
design library is `CoreUI.framework`'s own resource, on the volume and not in the root. The frame keeps the text of
`m27-b84` and gains the first grey rows of the Dock's band at the end.

**`m27-b86` (root v14w = v14v plus the trees of `CoreUI` and `ExtensionFoundation`, `59d404e`, and five LaunchAgents,
`e767510`; same kernel; 2100 s).** The lookups succeed and the wallpaper's agent lives to the end of the boot, but
nothing else is drawn: the Dock's band from T+27 min, and no text, no wallpaper, no icon. The session's agents now
name what the root lacks, and all of it is data the closure does not follow: the root holds **no font** (launched,
`fontd` answers an error and CoreText ends Finder four times), no descriptor of ExtensionKit's extension points
("Found 0 Wallpaper extensions at initialization time"), the models of `dmd` (resources of `DeviceManagement`) and the
directories of the four frameworks of the icons. The RAM disk is wired whole, 10.5 GiB of the guest's 12.96, so the
whole directory of fonts (564 MiB) is not an option: the next root lists the 33 fonts of a Latin desktop.

**`m27-b87` (root v14y = v14w plus `fonts.txt`, the extension points, `DeviceManagement` and the four frameworks of
the icons, `3660c0c` and `5e30efc`; same kernel; 2100 s).** The session is stable: one pid and no crash for `Dock`,
`Finder`, `SystemUIServer`, `ControlCenter`, `WallpaperAgent`, `WindowServer` and `loginwindow`, `Finder` no longer
dies on a font, `dmd` no longer aborts, and `iconservicesagent` leaves on an idle exit (the Dock asks it for no icon).
Nothing is drawn: this session was slower than the previous one's, and the Dock and the wallpaper's agent had not
reached the steps where `m27-b86` drew its band and named its missing extension. Whether the descriptors of the
extension points let the agent find `WallpaperImageExtension` is the first thing a longer boot will tell.

**Where it stands (the work is paused since 2026-12-15; `NEXT_TASK.md` has the state and the commands).** The root
is made by the recipe and boots to the session of uid 501 on the kernel of the six patches 0131 to 0136: `loginwindow`, `WindowServer`, `Dock`, `Finder`, `SystemUIServer` and `ControlCenter` are
launched once and live (`m27-b83`), the display is not put to sleep, and no crash of the session is recorded in 25
minutes. No desktop is drawn yet, and the lab cannot read the session past its opening: the unified log of the boot
that opens it stops short, and the session probe hangs after its first pass. Under QEMU the session opens at T+11 min and the first pixels come at T+20.
Three things stand between it and the desktop, read in `m27-b84` (Q168): the wallpaper's agent is never asked
for; the Dock's first request for an icon aborts `iconservicesagent`; everything is slow. `m27-b85` starts the
agent with the session (`wallpaperagent.edits`) and boots ten minutes longer. Not reached: B1 (the verifier has
answered `not-desktop` on every boot), B2 (the wallpaper's agent), B3 (the ten minutes after the first image),
B4.
