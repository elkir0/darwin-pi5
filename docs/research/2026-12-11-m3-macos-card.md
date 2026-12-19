---
title: M3 — the console input was a bit, the panic did not come back, and the card of macOS
date: 2026-12-11
kind: research
sources: this repository; the macOS 13.5 (22G74) restore image, read-only at /private/tmp/m1os and /private/tmp/m1cryptex; the arm64e kernel collection the earlier sessions decoded at ~/dev/darwintv-apple/macos135/kc-mac14g.bin; QEMU 11.1.0 `virt,gic-version=2 -cpu cortex-a76 -smp 4`; the bench logs of `~/dev/scratch/m3/`
confidence: every claim is tagged [VERIFIED: source], [CLAIM: who, where] or [SPECULATION: reasoning]
---

# M3: what the mission asked, what the bench said

Mission M3, written on 2026-12-10, asks for four things in order: close Q106, understand the
intermittent kernel panic that M2r left, write the image of a macOS card, and try Apple's
`EndpointSecurity` kext in our kernel. This note is the record of each, and of where the line stops.

The verdict first.
**Palier 1 done** — the console input was never switched on: `serial=` is a mask, `serial=1` has bit
1 clear, and every "mute" payload of M2r carried it. Two boots measure it, the bench's default line
is `serial=3`, and Q106 is closed.
**Palier 2 done, with a `did not reproduce` in it** — twenty boots of a clean `HEAD` and eight of the
payload that panicked did *not* panic this time (then one did: 1 in 8, the same `pc` and the same
`far`); the null parent the abort comes from is a real path of `IODTResolveAddressCell` and is now
closed by patch 0093, which names the entry it happens on. Thirty boots after it: no panic, and no
line either — the path was not taken in those boots.
**Palier 3 done under QEMU** — `tools.cardimage` writes the whole card (MBR, a 1 GiB FAT32 volume, an
HFS+ root), `scripts/mkcard-macos.sh` puts the repository's pieces in it, and one boot mounts
`disk0s2` out of the image itself.
**Palier 4 stopped on a shape** — Apple's 13.5 kernel collection is a fileset whose `__TEXT_EXEC` is
full of kexts and immediately followed by `__PRELINK_INFO` and `__DATA`, so the prelinker of this
bench cannot lay our kernel's code down; and the kext Apple publishes no source for cannot be built.
The multiuser line stops there, as the mission says it does.

## Palier 1 — Q106: `serial=` is a mask, and bit 1 is the input

- [VERIFIED: `osfmk/arm/arm_init.c:534`, `osfmk/console/serial_general.c:57`,
  `osfmk/console/serial_protos.h`] The argument is read once and its bits are the modes:
  `SERIALMODE_OUTPUT` 0x01 puts `printf` on the port, `SERIALMODE_INPUT` 0x02 is what
  `serial_keyboard_init()` tests before starting the poll that reads the PL011. With bit 1 clear the
  function returns at its first line: no reader, no echo, no command.
- [VERIFIED: `~/dev/scratch/m3/work/m3-q106-serial1.log`, `-serial3b.log`] Two QEMU boots, one root
  (`root-mac-m3.img`, and `tools.rootimage.fingerprint` on `root-mac-m4.img` finds the same six
  pristine corecrypto sections, one copy each: `ec2f7fe7…`, `0a7ac261…`, `27ecac19…`, `9f090792…`,
  `4cf94158…`, `b0e696c7…`), one prelink, one line
  but for that bit, in single-user:

  | Boot | `serial=` | Typed | What came back |
  |---|---|---|---|
  | `m3-q106-serial1` | 1 | `echo S1-TYPED-AT-150` at 150 s, `…-AT-180` at 180 s | nothing: no echo, no output, the log's last bytes are the shell's prompt and the journal's own lines |
  | `m3-q106-serial3b` | 3 | `echo S3-TYPED-AT-75`, `echo S3_$((6*7))_OK` | `S3-TYPED-AT-75`, then `S3_42_OK`, with the kernel's `PL011 receive interrupt taken (INTID 33)` before them |

- [VERIFIED: `docs/open-questions.md`, `docs/facts.md`] Q106 is closed with that answer; a fact row
  gives the bits; the default line of `tools/adt` and `tools/payload` is `serial=3`, and so are the
  operational pages that quote it (`docs/boot-flow.md`, `docs/building-xnu.md`, `docs/testing.md`,
  `docs/updates.md`); the M2r note carries a dated correction and withdraws its rule that a typed
  command had to be a program installed in the image.

## Palier 2 — the panic: reproduced once in eight, and the path named

- [VERIFIED: `~/dev/scratch/m1/work/rev-s3m2r.log`, and `~/dev/scratch/m3/work/m3-old-6.log`] The
  panic is real and is not gone: with `payload-rev-s3m2r.bin` (the kernel of the dirty tree of
  M2r) it came back once in eight boots tonight, with the same `pc 0xfffffff007780d88`, the same
  `lr 0xfffffff007781048`, `x0 = 0`, `esr 0x96000005`, `far 0`, in the same place: after
  `VM Swap Subsystem is ON`, before `load_init_program`.
- [VERIFIED: `iokit/Kernel/IODeviceTreeSupport.cpp:1236`, `:1168`; the register set of the panic]
  `IODTResolveAddressCell` walks up through `ranges`, and at each level it asks the *parent* for its
  cell counts. Nothing tests that parent: `copyParentEntry()` answers NULL at the top of the plane
  or for an entry that is not attached in it, and `IODTGetCellCounts()` then calls
  `regEntry->copyProperty()`, a virtual call on a null pointer — the `x0 = 0`, the read at `far 0`.
  The `x0 = 0`, `x1` an `OSSymbol`, `x2`/`x3` two stack addresses of the caller are exactly the
  arguments of `IODTGetCellCounts(regEntry = NULL, sizeSel, sizeCount, addressCount)`.
- [VERIFIED: patch 0093; `~/dev/scratch/m3/work/after-224559.txt`, `m3-p3-1.log` to `m3-p3-30.log`]
  The fix ends the walk where
  Apple's own code ends it one level below — no `ranges` above means the address the walk has built
  stands — and it names the entry once on the console, so a boot says which node has no parent.
  Thirty boots of the patched kernel (`xnu-8796.141.3-60-g6e9d118`, the `-dirty` of its banner being
  0094 applied but not yet committed: the two patches' bytes are in `patches/0093` and `0094` and
  `git -C third_party/xnu status --short` is empty): each of the thirty reaches `-sh-3.2#`, none
  panics, and the line appears in none of them, which says the path was not taken in those boots —
  the same silence as the twenty boots of a clean `HEAD` that came before. Fifty boots, no panic:
  **the null dereference is closed, and the rate of the path under QEMU is below one boot in fifty**;
  what the boot that does take it prints is in the log of the first one that does.
- [VERIFIED: `~/dev/scratch/m3/work/m3-clean.log`] The dirty word is gone from the record: with both
  patches committed, `scripts/build-xnu.sh MACHINE_CONFIGS=BCM2712` (and XNU's own `make build`,
  which is what actually relinked it) produces `xnu-8796.141.3-61-g6bea729`, no `-dirty`, and that
  kernel prelinked with Apple's HFS+ (`~/dev/darwintv-apple/prelink/m3-hfs5/kernel.macho`, 37,187,584
  bytes) boots the macOS root to `-sh-3.2#` with the banner `Darwin Kernel Version 22.6.0: Thu Dec 10
  23:52:57 AST 2026; builder:xnu-8796.141.3-61-g6bea729/…`, and `dtv-sysctl` answers.
- **What is not claimed here:** that the patch is what stopped the panic. It was not seen again to be
  stopped: 1 in 8 with the payload of M2r, 0 in 20 on the clean tree, 0 in 30 on the patched one. The
  honest statement is a rate too small to measure with fifty boots under QEMU, and a null
  dereference that cannot happen any more whatever the rate.

## Palier 3 — the image of a macOS card

- [VERIFIED: `tools/cardimage` (14 tests, and its `--verify` mode), `scripts/mkcard-macos.sh`,
  `~/dev/darwintv-apple/card/card-macos-5g-m7.img`] The image: a master boot record with two primary
  entries as `bsd/dev/dtv_disk.c` reads it, `p1` FAT32 1 GiB holding the loader linked for 0x80000,
  the firmware's device tree, `config.txt`, `cmdline.txt` and the payload, `p2` HFS+ carrying the
  root `tools.rootimage.build` wrote. 5,047,844,864 bytes, and the two slices read back out of the
  image by `python3 -m tools.cardimage --verify`, which is also what reads a card back after `dd`:

  ```text
  p1 FAT32 2048+2097152      1073741824 bytes  a0dccdfb3644a06c354733c2c3180e4acb3b96f58521db372ec63a25da72629c
  p2 HFS+  2099200+7759872   3973054464 bytes  b455dfb18dc87713f7092f36bb2f37553e614b0b96984d8fdc5670254b8080a0
  ```

  The image was built three times in the night, each for a reason a boot named: `m4` (the kernel of
  0093 and 0094, before the three Apple commands went into the root), `m5` (that root plus
  `/usr/bin/uname`, `/usr/bin/vm_stat`, `/usr/sbin/sysctl` and the rebuilt `dtv-sysctl`), and `m6`,
  and `m7`, the one of the record, which is `m6`'s recipe with the clean kernel of `HEAD`
  (`xnu-8796.141.3-61-g6bea729`) instead of the one that reported `-dirty`. `m5`, `m6` and `m7` share
  their `p2`; only `p1` moves.

  `p2` holds `root-mac-m4.img` byte for byte: its first 3,972,844,544 bytes hash to `ce80c418…`,
  the root image's own SHA-256, and the rest of the slice is the zero padding the tool writes.
- [VERIFIED: the same image, mounted read-only on the Mac] `p1` holds exactly six files — the loader
  (`kernel8.img`, 39,380 bytes), the payload (37,246,112 bytes — the same bytes as the
  `payload-macos-pi5.bin` the script also leaves outside the repository, repacked when the line
  gained `allow_static_exec`), the firmware's device
  tree, `config.txt`, `cmdline.txt`, `README.txt` — with no AppleDouble and no `.fseventsd`. That
  cleanliness is not free: the *first* image of the night (`card-macos-5g.img`) was mounted
  read-write to look inside, macOS wrote a `.fseventsd` onto its FAT volume, and its `p1` digest
  moved from `99539294…` to `8596eef9…`. The rebuild is clean, and the check above was made on a
  read-only attachment. `p2` holds `bin/sh` (the real 99,424-byte universal `sh`, not a probe),
  `sbin/launchd`, `usr/lib/dyld`, `bin/dtv-sysctl` and the two files of the arm64e dyld shared cache,
  3.2 GiB used, and `tools.rootimage.fingerprint` finds the six pristine corecrypto sections in it,
  one copy each.
- [VERIFIED: `scripts/mkcard-macos.sh`; `docs/facts.md`, the driver's rate] The command line of the
  payload, argument by argument, is in the script's header: `debug=0xc`, `serial=3` (palier 1),
  `cpus=1`, `keepsyms=1`, `-noprogress`, `rd=disk0s2`, `dtv_cow=1`, `dtv_root_rw=1`, `-s`; the ADT
  is the board's, `--upper-bank`, so the kernel gets the whole 4 GB in one window. The estimate of
  a boot on the card is the boot's reads divided by the driver's 4.01 MiB/s, and the number of reads
  is what `dtv-sysctl kern.dtv.disk.blocks_read` answers from patch 0094 (the counters are registered
  under `_kern`).

### The reference boot of the card, and what it reads

- [VERIFIED: `~/dev/scratch/m3/work/m3-card-4.log`, `m3-card-5.log`] `cardboot.py` hands the whole
  card image to the guest as the mock medium (`dtvdisk=ramdisk`) and boots the same command line as
  the board would, plus `dtvdisk=ramdisk` and `allow_static_exec`; the guest says, in this order:

  ```text
  dtv_disk: mock: the RAM disk at 0x90000000 is the image of the disk: 0x12ce00000 bytes
  dtv_disk: disk0: master boot record: signature 0x55aa at byte 510
  dtv_disk: disk0: entry 1: type 0x0c (FAT32 (LBA)), first block 2048, 2097152 blocks (1024 MiB)
  dtv_disk: disk0: entry 2: type 0xaf (Apple HFS, HFS+), first block 2099200, 7759872 blocks (3789 MiB)
  dtv_disk: the root device is disk0s2: b(2, 512), 7759872 blocks of 512 bytes
  dtv root: the disk of DarwinTV over what is written kept in memory, mounted read-write (dtv_cow=1, dtv_root_rw=1)
  -sh-3.2#
  ```

  and, typed into that shell with `serial=3`, as the mission asks:

  ```text
  -sh-3.2# uname -a
  Darwin localhost 22.6.0 Darwin Kernel Version 22.6.0: Thu Dec 10 22:39:52 AST 2026; builder:xnu-8796.141.3-60-g6e9d118-dirty/BUILD/obj/RELEASE_ARM64_BCM2712 QEMU
  -sh-3.2# sysctl hw.pagesize
  hw.pagesize: 16384
  -sh-3.2# vm_stat
  Mach Virtual Memory Statistics: (page size of 16384 bytes)
  Pages free: …   Pageins: 3953.   Pageouts: 0.
  -sh-3.2# dtv-sysctl kern.dtv.disk.blocks_read
  dtv-sysctl: kern.dtv.disk.blocks_read = 123032
  -sh-3.2# dtv-sysctl kern.dtv.disk.requests_failed
  dtv-sysctl: kern.dtv.disk.requests_failed = 0
  ```

  (`/usr/bin/uname`, `/usr/bin/vm_stat` and `/usr/sbin/sysctl` are Apple's 13.5 binaries, rewritten by
  `tools.pacstrip` and ad-hoc signed, put in the root on 2026-12-11 at 23:26 for exactly this; the
  tree the root was built from did not carry them.)
- [VERIFIED: `m3-card-6.log`, the boot of `card-macos-5g-m7.img` with the clean kernel; patch 0094]
  **The boot reads 123,032 blocks of 512 bytes of its root, 60.1 MiB**, and `requests_failed` stayed
  at 0 on the boot that asked (`m3-card-5.log`, 122,448 blocks with the kernel of `-60-g6e9d118`: the
  few hundred blocks between the two are the kernel's own pages). At the driver's measured 4.01 MiB/s
  (`docs/facts.md`) those reads are **about 15 s** — an estimate, not a measurement: both boots read
  them out of QEMU's RAM, and the board's figure needs the board.
- [VERIFIED: `m3-card-4.log` against `m3-card-5.log`] A wall found here and named: the first card of
  the night carried a command line **without `allow_static_exec`**, and every run of `dtv-sysctl`
  printed `Killed: 9` and nothing else, while Apple's three dynamic binaries ran; the kernel refuses a
  static image (`EXEC_EXIT_REASON_BAD_MACHO`), which is a SIGKILL. The flag added, the same binary
  answers. `scripts/mkcard-macos.sh` carries it since, with that reason in its header.

## Palier 4 — `EndpointSecurity`: the exact errors, and why the road stops

- [VERIFIED: `kmutil inspect`, `git ls-remote`, the GitHub API] Three premises of the mission are
  wrong, and each one costs a road:
  1. the kext is **`com.apple.iokit.EndpointSecurity`**, not `com.apple.kec.EndpointSecurity`
     (zero hits for the latter in both collections);
  2. in the *x86_64* collection of the restore image (`/private/tmp/m1os/…/SystemKernelExtensions.kc`,
     `cputype 0x01000007`), it is not even present: it lives in `BootKernelExtensions.kc`. The arm64e
     collection is the one an earlier session decoded as `~/dev/darwintv-apple/macos135/kc-mac14g.bin`
     (96,550,912 bytes, `MH_FILESET`, `cpusubtype 2`, 357 entries, entry 213);
  3. **Apple publishes no source for it**: `apple-oss-distributions` has 509 repositories and none
     named `EndpointSecurity` or `endpointsecurity` (`git ls-remote` fails on both spellings, the
     org's search API answers 0). Road (1b) of the mission — build it from published source — cannot
     be taken at all.
- [VERIFIED: `tools.pacstrip`, in place on the collection; the kc's own tables] The rewrite half
  works: pacstrip rewrites the kext's `__TEXT_EXEC,__text` and `__auth_stubs` inside the collection
  itself (3,521 words changed, all inside `__TEXT_EXEC`, `--check` clean; 1,858 `pacibsp`, 155
  `autibsp`, 962 `retab` rewritten to 655 `blr`, 66 `br`, 2,012 hints). Extracted standalone,
  the same image is a consistent `MH_KEXT_BUNDLE arm64e` that `file` and `nm` accept.
- [VERIFIED: the kc's chained fixups, decoded] Its pointers are `DYLD_CHAINED_PTR_64_KERNEL_CACHE`
  (format 8), 873,575 sites over 2 segments, `imports_count = 0`, 0 binds, and every site at
  `cacheLevel` 0 except at least one at `0xfffffe0007ee55b0` (level 3). The kext's own `__LINKEDIT`
  is a slice of the collection-wide one (19 MB), its `LC_SYMTAB` has **no undefined symbol at all**
  (`nundefsym = 0`): nothing in this file says *which* symbol a pointer slot means. Re-binding it
  for our kernel therefore needs the collection's address→name table inverted first.
- [VERIFIED: XnuPrelink at `34c8064`, run four times, `~/dev/scratch/m3/`] The prelinker's own
  errors, in the order they came:
  1. `ValueError: Only cache level 0 is supported` (`kc_image.py:162`) — it refuses the collection
     for one site in another image than ours;
  2. with that site counted and skipped, `ValueError: Unbacked address 0xaf54` — its rebase walks
     every fileset entry of the collection;
  3. `ValueError: Native code would collide with collection data` (`fileset_layout.py:115`) — this
     is the one that decides: the kexts' code fills `__TEXT_EXEC` (0x8400000..0xb37c000) and
     `__PRELINK_INFO` (0xb37c000) and `__DATA` (0xb6c0000) follow it immediately, so the kernel's
     code has nowhere to go; a slide moves the collection *with* the kernel and changes nothing.
     Same answer with one root (`EndpointSecurity` alone) and with two (`+ HFS+`), slide `0x2400000`,
     `0x4000000` and `0x6000000`.
- **What a prelink of this collection would need**, in the mission's terms (the "liaisons non
  résolues"): a re-layout of the collection that moves every retained kext out of `__TEXT_EXEC`
  before the native kernel is placed; then an inversion of the collection's symbol table to give
  each of the 873,575 pointer slots a name; then the names our kernel does not export, listed as
  unresolved. That is a linker of our own, not a parameter of the kit.


## The EndpointSecurity wall, measured again (2026-12-11, 06:20)

The wall of palier 4 was described as a *shape*. It is not: the shape is a second, smaller problem.
The wall is the **symbol surface of our kernel**, and it is now counted.

- **The dependency graph of the kext is closed and plausible.** [VERIFIED: `kc_image` on
  `kc-mac14g.bin`, all 357 fileset entries] `com.apple.iokit.EndpointSecurity` (44,884 B) declares
  9 libraries: `AppleMobileFileIntegrity`, `security.quarantine` and seven `com.apple.kpi.*`
  pseudo-kexts (`OSKernelResource`, no Mach-O: their symbols live in `com.apple.kernel`). The
  transitive closure is **11 kexts**, all present. Of the **18,088** chained-fixup sites inside
  those 11 images, **8,267 point inside the closure**, **9,821 into `com.apple.kernel`**, **0 into
  another kext of the collection**, **0 unmapped**: nothing reaches outside the closure, so the
  dependency terminates.
- **The 9,821 kernel sites name 1,087 distinct symbols**, and every one of them lands exactly on a
  symbol start in the collection's `LC_SYMTAB` (interior hits: 0) — the address→name inversion the
  earlier note asked for is done, and it is not ambiguous.
- **Our kernel exports 919 of the 1,087** (`nm` of the built `mach.release.bcm2712`: 5,815 exported
  names). The **168 that it does not** fall into two families, and neither is a nuisance:
  1. **151 libkern/IOKit vtable-padding slots** — `_RESERVEDIOService0…47` (48), `_RESERVEDIORegistryEntry0…31`
     (32), `_RESERVEDIOUserClient0…15`, `_RESERVEDOSObject0…15`, `_RESERVEDIOEventSource0…7`,
     `_RESERVEDOSMetaClass0…7`, `_RESERVEDOSMetaClassBase0…7` (minus slot 3). The source declares
     them (`OSMetaClassDeclareReservedUnused`, 446 uses in the headers) but **neither our kernel
     image nor the unstripped link carries one** (`nm` on `mach.release.bcm2712.unstripped`, 34,336
     symbols: 0 hits). Apple's own *tvOS* kernelcache has none either (5,872 names, 0 hits); the
     *macOS* collection keeps them. *What stood here said LTO drops them; it does not — the
     embedded build declares no padding at all, a vtable ABI (see "Corrections after review" below).*
  2. **17 macOS-platform entry points**: the `_csfg_get_supplement_*` family (7),
     `_csproc_*` (5: `check_invalid_allowed`, `disable_enforcement`, `forced_lv`, `hardened_runtime`,
     `mark_invalid_allowed`), `_csr_check`, `_bufattr_delayidlesleep`,
     `_cs_vm_supports_4k_translations`, `_kalloc`, `_kfree`. Fifteen of them are listed in
     `config/Private.arm64.MacOSX.exports` and in **no** embedded list; the source has them
     (`bsd/kern/kern_cs.c:1128` for the first). Our kernel is built `PLATFORM=iPhoneOS`, so its
     export surface is the *embedded* one: `osfmk/Makefile`-level `config/Makefile:48-50` picks
     `$(symbolset).arm64.$(PLATFORM).exports`, and the macOS variants are never used.
- **The fileset shape is unsatisfiable for this kernel, for a measured reason.** [VERIFIED: XNU
  `libkern/libkern/kernel_mach_header.h:91`, `osfmk/arm64/arm_vm_init.c:2024-2060`, and the kit's
  `fileset_layout.py`] XNU defines the prelinked kext range of a fileset kernel as everything in the
  collection's `__TEXT_EXEC` **above the kernel's own `__LAST`** (`:2036-2037`), and the kext const
  range as everything in `__DATA_CONST` above `end(__LASTDATA_CONST)` (`:2045-2046`). Our kernel's
  `__LASTDATA_CONST` **ends at 0xfffffff0078ac000, exactly where `__LAST` starts**: the const slot
  between them is **0 bytes**, while the closure's const→code gap is fixed at 0x125c3a0 (18.36 MiB)
  by its own geometry. No uniform delta can satisfy both, and our kernel carries no relocation
  records, so it cannot be moved. Closing that needs the kernel **relinked** so that
  `end(__LASTDATA_CONST)` sits at least 7,160,152 B below `__LAST` (Apple's own kernel leaves 16.73
  MiB there) — a change of `makedefs/MakeInc.def:827`, not a parameter of the kit.
- **But that geometry does not have to be solved at all.** Our emitted image has
  `flags 0x200001`: `MH_DYLIB_IN_CACHE` clear, so `kernel_mach_header_is_in_fileset()` is false and
  XNU takes the **old prelink path** (`__PRELINK_TEXT`, `__PLK_TEXT_EXEC`, `__PLK_DATA_CONST`,
  `__PRELINK_DATA`), which is exactly how Apple's HFS+ and `AppleFSCompressionTypeZlib` kexts ride
  on the board today. A macOS kext can be prelinked into those segments; `fileset_layout`'s
  invariant is simply not the one that applies. What blocks the road is the 168 names, not the
  segment map.
- *Corrected after review (below): step (1) does not need `PLATFORM=MacOSX`, and step (2) cannot
  be a keep-list.* **What would open the road**, in the order this work would take it: (1) build the kernel with the
  **macOS export surface** — `PLATFORM=MacOSX` picks `config/*.arm64.MacOSX.exports` and compiles in
  the `_cs*` family; the tree has no macOS SDK under `third_party/xnu-deps/sdk` (only
  `iPhoneOS.xnu.sdk`), and the host's SDKs are 26/27, so this is a build to be made deliberately,
  not a flag to flip; (2) keep the **151 padding slots alive** (they must exist as symbols at the
  addresses the kext's own vtables point to), which means a keep-list at link time, since today's
  build drops them; (3) then prelink the closure into `__PLK_TEXT_EXEC` / `__PLK_DATA_CONST` with
  one delta for the whole group and the address→name table above. Steps (1) and (2) are decisions
  about what kernel this port *is* — a kernel built for an embedded Apple platform, or one built for
  macOS — and they belong to the author.

*Corrected after review (below): the file this paragraph names is in the bench's own overlay SDK,
and no network was needed.* **And road (a) does not start on this Mac, for a named file.** `make PLATFORM=MacOSX
OBJROOT=/tmp/xnu-mac/obj SDKROOT=…/MacOSX27.0.sdk KERNEL_CONFIGS=RELEASE ARCH_CONFIGS=ARM64
MACHINE_CONFIGS=BCM2712 build` fails at the first generator, before a single source file is compiled:

```text
GENERATE bsd/sys/_symbol_aliasing.h
Unable to locate /Library/Developer/CommandLineTools/SDKs/MacOSX27.0.sdk//usr/local/libexec/availability.pl (or not executable)
make[5]: *** [_symbol_aliasing.h] Error 1
```

`availability.pl` is a tool of the **macOS kernel SDK**, and it is in none of the four SDKs this Mac
carries (`CommandLineTools/SDKs/MacOSX26.5.sdk`, `MacOSX27.0.sdk`, `Xcode.app/…/MacOSX27.2.sdk`), nor
in the XNU tree. So the macOS-platform build needs an SDK the bench does not have; obtaining one is
outside the network permission of this mission (`AGENTS.md`, the mission's §3), and it is a decision
for the author. The embedded build is the only one this bench can make tonight.

## Palier 5 — the bench, at 05:14 on 2026-12-11

The bench answered at 05:14 (it had not, all night), and the two phases were run with the one card,
in the order the mission gives: the tvOS side as it stood, then the card rewritten as the card of
macOS. Every line below is in `HIL_JOURNAL.md` of 05:14 to 05:58, with its log.

- **Phase A, and it is not a pass.** With a payload built from `HEAD` (`m3-tvos`: Apple's HFS+ and
  `AppleFSCompressionTypeZlib`) and the card's own line, the board reads the card, mounts
  `TVOS` (`hfs: mounted TVOS on device b(1, 512)`), runs `launchd` and its first boot task, and dies
  at `MACH Reboot` → `Halt/Restart Timed Out @IOPlatformExpert.cpp:902`: Apple's `/sbin/fsck`, which
  is the binary on that volume, cannot read the volume's information, `launchd` asks for a restart,
  and the port cannot restart the board. The log of 2026-12-08 on the same root ran 160 services,
  so this is a difference that the night does not explain; it is written down as the next thing to
  look at. *After review: the two boots do not share their command line (see "Corrections after
  review" below); the line is the first suspect, not the kernel.*
- **The real A76's registers, for the record.** `isar0: 0x0000100010211120`, `isar1:
  0x0000000000100001` — the exact values QEMU's `cortex-a76` presents, so the model is not the
  difference in anything those registers describe.
- **Phase B, and it passes.** The image of the night was written to the card by the author, read
  back (`p1` identical, and every one of the image's 422 files with the same SHA-256; the card
  differs by the `/.fseventsd` macOS wrote when it auto-mounted the volume after the write), and
  booted with the tree `build/netboot/darwintv-macos`: `the root device is disk0s2: b(1, 512)`,
  `hfs: mounted DTVROOT`, `dtv root: … mounted read-write (dtv_cow=1, dtv_root_rw=1)`, `-sh-3.2#` at
  83.6 s, then `uname -a` (`Darwin localhost 22.6.0 … 61-g6bea729 …`), `dtv-sysctl
  kern.dtv.disk.blocks_read` = 123032 with 0 failed requests, `sysctl hw.pagesize` = 16384,
  `vm_stat` (`Pages free: 248726`) and `ls /` = `System etc tmp`. **A root of macOS 13.5, out of a
  card, on the real Pi 5, with a shell** — and no `dtv trap:` line, because nothing on this path
  asks the CPU for an encoding the A76 lacks.
- **What phase B does not show**: no multiuser boot (palier 4 stopped at `EndpointSecurity`), no
  network, no display beyond the framebuffer (`logs/screen_20261211-0558-macos-card.jpg` is 1920×1080
  of a console that is mostly black), and the board has 4 GB, so `vm_stat`'s 248,726 free pages are
  the whole machine, not a large one.

## Corrections after review (2026-12-11)

A review of this note against the XNU tree, the bench's build notes and the night's own logs, the
same day, found four statements wrong. The measurements stand; what was concluded from three of
them does not, and one difference called unexplained has a named suspect.

- **The 151 `_RESERVED*` slots are a vtable ABI, not symbols LTO dropped.** [VERIFIED:
  `libkern/libkern/c++/OSMetaClass.h:165-169`, `:184-189`, `:935-947`] `APPLE_KEXT_VTABLE_PADDING` is
  0 whenever `XNU_TARGET_OS_OSX` is not set, so our kernel and Apple's tvOS kernelcache declare no
  padding slots at all. `OSMetaClassBase` carries eight of them on macOS arm64, so every virtual
  method of every `OSObject` subclass sits at another vtable index in a macOS kext than in our
  kernel. A keep-list cannot change that, and the census above cannot see it: the kext's virtual
  calls into kernel objects are offsets in its code, not fixups. Forcing padding on also has to keep
  `APPLE_KEXT_ALIGN_CONTAINERS` at 1, its macOS arm64 value, or the layouts of `OSString`,
  `OSNumber`, `OSSet` and `OSData` change with it. Apple ships that pair on arm64 in every
  Apple-silicon Mac, so the sources support it.
- **The seventeen entry points do not need `PLATFORM=MacOSX`.** [VERIFIED: `bsd/kern/kern_cs.c`,
  `bsd/kern/kern_csr.c`, `bsd/vfs/vfs_bio.c`; `config/Unsupported.arm64.MacOSX.exports:42-43`;
  `osfmk/kern/kalloc.c:2503-2512`] Fifteen are compiled with no platform gate and are dropped only
  because no embedded export list names them; `_kalloc` and `_kfree` alias `kalloc_external` and
  `kfree_external`, compiled only under `XNU_PLATFORM_MacOSX`. An export patch and two shims.
- **`availability.pl` was on the bench all along.** [VERIFIED:
  `third_party/xnu-deps/sdk/iPhoneOS.xnu.sdk/usr/local/libexec/availability.pl`,
  `third_party/xnu-deps/NOTES.md`, `docs/facts.md`] The overlay SDK the build script uses is the
  macOS SDK plus `usr/local`, and it holds the tool from `AvailabilityVersions`; the build above
  pointed `SDKROOT` at the bare Command Line Tools SDK. `PLATFORM=MacOSX` was tried on 2026-12-05 and
  stops on the embedded `MASTER` configuration, which is the real reason not to take it.
- **The HFS+ of this card cannot follow a padded kernel.** [VERIFIED:
  `docs/research/2026-12-10-m1-shared-cache-and-launchd.md`; the fileset entries of `kc-mac14g.bin`]
  `m3-hfs5` prelinks the HFS+ of the tvOS 16.6 kernelcache, an embedded-ABI kext. The macOS
  collection carries `com.apple.filesystems.hfs.kext`, `com.apple.filesystems.hfs.encodings.kext`
  and `AppleFSCompressionTypeZlib`: the macOS route takes them from there once its kernel is padded,
  and the tvOS route keeps the embedded build.
- **Phase A ran another command line than the boot it is compared with.** [VERIFIED: the
  `boot-args` lines of `logs/uart_20261208-223921.log` and `logs/uart_20261211-052110.log`] The boot
  of 2026-12-08 (160 services) had `dtv_cow=1 dtv_root_rw=1 launchd_unsecure_cache=1
  launchd_log_serial=1` and `cpus=4`, and no `fsck` boot task appears in its log; the boot of
  2026-12-11 had none of the four, no `dtv root: … mounted read-write` line, and its `fsck` task
  printed `fsck: not booting main or diagnostic OS. Skipping fsck on OS container` before
  `MACH Reboot`. [SPECULATION: the line, most likely `launchd_unsecure_cache=1`, which selects the
  job cache the tvOS root was built with] Two boots under QEMU, one line each, will say which.
  *Answered by M4 the same day (Q108): the line was the cause, but not that flag — `dtv_cow=1
  dtv_root_rw=1` decide it, the boot does not stop at `fsck` but at `keybag`, which cannot validate
  the system keybag on a root mounted read-only and asks a reboot into recovery.*

**Q107** is rewritten accordingly (`docs/open-questions.md`): the road to `EndpointSecurity` is a
kernel of ours with macOS's vtable layout, seventeen exports, macOS's own HFS+, and a prelinker of
ours for the `__PLK_*` segments.

## What this note does not claim

- That the panic is fixed. It is closed on a path that cannot fault any more; its rate under QEMU
  (1 in 8 with the M2r payload) is too low to say a boot never takes it.
- That the macOS card boots multi-user on the board: it boots to a shell (palier 5), and its
  multi-user half stops at `EndpointSecurity`.
- That `EndpointSecurity` can be prelinked with the kit as it stands: it cannot, for the reason
  above.
- That the estimate of the boot's time on the card is a measurement. It is an estimate, and the note
  that carries it says so.

## Sources

- This repository: patches 0093 and 0094, `tools/cardimage/`, `scripts/mkcard-macos.sh`,
  `tests/test_cardimage.py`, `docs/patches.md`, `docs/facts.md`.
- The bench, outside the repository: `~/dev/scratch/m3/run.py`, `cardboot.py`, `rate.sh`,
  `after.sh`, and the logs in `~/dev/scratch/m3/work/`: `m3-q106-serial1.log`,
  `m3-q106-serial3b.log`, `m3-p2-1…20.log`, `m3-old-1…8.log`, `m3-p3-1…30.log`, `m3-card-*.log`.
- Apple, read locally and never in the repository: `UniversalMac_13.5_22G74_Restore.ipsw`, the
  SystemOS cryptex at `/private/tmp/m1cryptex`, the kernel collections at `/private/tmp/m1os`, and
  `~/dev/darwintv-apple/macos135/kc-mac14g.bin`.
- UniXNU's kit `XnuPrelink` at `34c8064`, in `third_party/refs/`, read and run with two local
  patches that count a foreign cache level and name the entry that failed.
