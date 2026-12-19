---
title: The root for Apple's tvOS userland — copy the system volume into HFS+, or prelink Apple's kexts
date: 2026-12-06
kind: research
sources: the IPSW on the bench Mac; our patched tree `third_party/xnu/` and the kernel it built; UniXNU at f383c9f and its kit XnuPrelink at 34c8064; ios-sweet at 45263be; Inokinoki at 5f9dede; xnu-on-pi
confidence: A for every number quoted, read on a file or measured with the command given; B and C as marked; nothing was built, flashed or run under QEMU, no kext was prelinked, and the kit was read, not run
---

# The root for Apple's tvOS userland: two roads

Step C of [the plan](../patches.md) needs a root for the userland of tvOS 16.6.
Road A copies the files of the IPSW's system volume into an HFS+ root of our own, as [ADR 0010](../decisions/0010-port-from-the-ecosystem.md) decides and `tools/rootfs/README.md` plans.
Road B takes Apple's own kernel extensions out of the IPSW's kernelcache and prelinks them into our kernel, as UniXNU does, and makes the system volume the root as it is.
This note says what each needs, what was measured on both, and in which order to try them.
`U/` is the clone `third_party/refs/UniXNU__UniXNU/`, `K/` its kit `U/kits/XnuPrelink/` (fetched with `git submodule update --init kits/XnuPrelink`), `X/` our patched tree, `S/` the clone of ios-sweet; see [the notes on UniXNU](2026-12-06-hakios-unixnu-notes.md) and [those on ios-sweet](2026-12-06-ios-sweet-notes.md).

## Summary

- **The kernelcache is the format the kit's plain path takes.** `kernelcache.release.j42d` decodes to a static-prelink `MH_EXECUTE`, plain arm64: 150 kexts, 6 codeless entries and 7 kernel interfaces, each a plain Mach-O.
- **It was not built from our pin.** Its banner says `xnu-8796.143.1~1/RELEASE_ARM64_T7000`; our tree is `xnu-8796.141.3`, 8796.143.1 is not published, and the two differ by three exported functions. The condition UniXNU names, "the original kernelcache ABI", cannot be met exactly.
- **What the kit needs of our kernel is nearly there.** Our build already has the five empty segments; every kernel symbol that the kexts of a root set import is exported by our kernel, by name.
- **What is missing is small and known:** two patches of the kit written for `xnu-10063`, a packer and a loader that accept a segment below the header, the trust cache guard of patch 0018 reversed.
- **Road A's ownership question has a plain answer.** macOS mounts the image with owners ignored; `-owners on` shows them: 25 uids, 26 gids, 97 per cent root:wheel. A plain user cannot preserve them: one `sudo rsync`, a catalog rewriter, a Linux VM or a repair at boot are the four ways.
- **Recommendation.** Walk Road B as gated steps B0 to B3, about four working days to a decisive result, and keep Road A whole until one fails: its first need is 0044 (HFS+) and a root image.

## 1. The kernelcache of tvOS 16.6

Extracted with the repository's tool and decoded with a decoder written for this note; every row is A.

| Fact | Value | How it was read |
|---|---|---|
| Entry | `kernelcache.release.j42d`, 18,961,716 bytes, SHA-256 `d1879aeb…f75948d`, the same bytes as the copy already in `../darwintv-apple/extract/` | `python -m tools.ipsw extract … --out /tmp/dtv-S/kc` |
| Container | IM4P of type `krnl`, `KernelCacheBuilder_release-2429.140.2`; one OCTET STRING of 18,961,653 bytes at offset 63 | a DER walk |
| Payload | not LZFSE: magic `complzss`, Adler-32 `0xefbbd5f1`, uncompressed 38,617,088, compressed 18,912,117 (big-endian), then zeros to +0x180 where the LZSS stream starts | `compression_tool -decode` from byte 64 fails: "could not auto-detect compression type" |
| Decoder | flags LSB first, a set bit is a literal, a match is two bytes of Okumura's LZSS.C in a 4096-byte ring that starts empty, cursor at 4078; the output has the size and the Adler-32 of the header | `/tmp/dtv-S/scripts/lzss.py` |
| Mach-O | `MH_MAGIC_64`, `CPU_TYPE_ARM64`, subtype 0, `MH_EXECUTE` (not `MH_FILESET`), 25 commands, 18 of them segments, flags `0x00200001` | `otool -h` |
| Banner | `Darwin Kernel Version 22.6.0: Thu Jun 29 20:26:18 PDT 2023; root:xnu-8796.143.1~1/RELEASE_ARM64_T7000`, twice in the image | search of the decoded image |
| Source | the tags of `apple-oss-distributions/xnu` under `xnu-8796` are 8796.101.5, 8796.121.2 and 8796.141.3 | `api.github.com/repos/apple-oss-distributions/xnu/git/matching-refs/tags/xnu-8796` |
| Build | `LC_BUILD_VERSION`: platform 3, 16.6.0, sdk 16.6.0; UUID `43a447b9-5227-315e-8780-2fd53f69a588` | `/tmp/dtv-S/scripts/kc_info.py` |
| Symbols | one `LC_SYMTAB`, 5,872 symbols | same |
| Prelink info | `__PRELINK_INFO` of 2,129,920 bytes: 163 entries, 276,718 pointer sites in `_PrelinkLinkKASLROffsets`, 4 with `AppleSecurityExtension` | same |
| Entries | 150 kexts with code, each an `MH_KEXT_BUNDLE` at its `_PrelinkExecutableLoadAddr`; 6 codeless; 7 `OSKernelResource` (`com.apple.kpi.*`) | same |
| Compression inside | none: no LZFSE, YAA, zlib or LZSS magic in any segment of a kext | same |

The segments: the kernel's own at `0xfffffff007004000`, then the coalesced ones.

| Segment | Address | Size |
|---|---|---|
| `__PRELINK_TEXT` | `0xfffffff005798000` | 5.70 MiB |
| `__PLK_TEXT_EXEC` | `0xfffffff005d4c000` | 16.16 MiB |
| `__PLK_DATA_CONST` | `0xfffffff006d74000` | 2.56 MiB, ends at `0xfffffff007004000` |
| `__PRELINK_DATA` | `0xfffffff0079d8000` | 1.09 MiB |
| `__PRELINK_INFO` | `0xfffffff007af0000` | 2.03 MiB |

Every size is a multiple of 16 KiB.

### The entries that matter

| Need | Bundle identifier | Version | Bytes | Note |
|---|---|---|---|---|
| APFS | `com.apple.filesystems.apfs` | 2142.140.9 | 240,376 | 13 strings `root_hash` in its code |
| HFS+ | `com.apple.filesystems.hfs.kext` | 627.100.6 | 50,008 | Apple's closed HFS+ is in this cache too |
| corecrypto | `com.apple.kec.corecrypto` | 12.0 | 99,448 | |
| AMFI | `com.apple.driver.AppleMobileFileIntegrity` | 1.0.5 | 39,337 | security extension; the only holder of `amfi-only-platform-code` |
| Sandbox | `com.apple.security.sandbox` | 300.0 | 959,740 | security extension |
| Image4, CoreTrust | `com.apple.security.AppleImage4`, `com.apple.kext.CoreTrust` | 5.0.0, 1 | 52,932, 5,005 | security extensions |
| HID, surfaces | `com.apple.iokit.IOHIDFamily`, `com.apple.iokit.IOSurface` | 2.0.0, 336.60.1 | 25,114, 23,045 | |
| Frame buffer family | `com.apple.iokit.IOMobileGraphicsFamily` | 343.0.0 | 33,592 | no kext is named AppleMobileFramebuffer |
| AppleKeyStore | `com.apple.driver.AppleSEPKeyStore` | 2 | 15,025 | the class `AppleKeyStore` is its personality; its closure brings `AppleSEPManager` and `AppleA7IOP` |
| Platform | `com.apple.driver.AppleARMPlatform` | 1.0.2 | 60,446 | 16 personalities: `AppleARMPE` (`IONameMatch` `AppleARM`), `AppleARMCPU`, NVRAM, backlight |
| Interrupts | `com.apple.driver.AppleInterruptController` | 1.0.0d1 | 3,372 | Apple's controller |
| t7000 | `com.apple.driver.AppleT7000` and its five siblings, `usb.AppleUSBHostT7000`, `AppleCycloneErrorHandler` | | | SoC kexts: not for a Pi |
| Absent | `com.apple.iokit.IOGPUFamily`, a root of UniXNU's profile; any cryptex | | | |

## 2. What XnuPrelink does and needs

- **Two paths.** A fileset cache (filetype 12) goes to `K/fileset_emit.py` with symbol matching; anything else goes to `emit()`, the "ordinary ARM64 prelink" of `U/docs/concepts/prelink.md` (`K/emit_prelink.py:332`, `:380`). Our cache takes the plain path, the one UniXNU uses for `ipados-17.7.11-21H461` (`U/profiles/os/ipados-17.7.11-21H461/profile.toml`).
- **Inputs.** `--kernel`, the native kernel with one symbol table; `--prelinked`, the decoded cache; `--root` per bundle; `--slide`; `--early-security-init BUNDLE=ADDRESS`; the board pins the cache by SHA-256 (`K/emit_prelink.py:309-322`, `U/docs/concepts/prelink.md:66-75`).
- **Selection.** The roots and what they declare in `OSBundleLibraries`, transitively; a declared dependency that is missing is an error (`K/native_prelink.py:146-159`).
- **Copy.** The kext segments are copied at their offset inside the original coalesced segment, into a new segment at the original address plus the slide, with the original size and protection (`K/emit_prelink.py:183-204`); `__PRELINK_TEXT` takes the kexts' `__TEXT`, `__PLK_TEXT_EXEC` their `__TEXT_EXEC`, `__PLK_DATA_CONST` their `__DATA_CONST`, `__PRELINK_DATA` their `__DATA` (`:27-28`).
- **Addresses.** Every pointer site owned by a kept kext is rewritten (`:209-210`): into a kept kext it gets the slide; into the kernel it is bound again by name, which must be the name of exactly one export of the native kernel (`K/native_prelink.py:122-127`, `:213-224`); into a kext that is not kept it is an error.
- **Code.** No instruction is patched: a PC-relative instruction whose target leaves the kept kexts stops the emission (`K/emit_prelink.py:74-114`), and a last check compares the `__TEXT_EXEC` bytes (`:293-301`).
- **Its own verdict.** "Experimental candidate … runtime unqualified" (`:2`, `:384`), `loadable: False` (`:305`).

| The native kernel must have | Why | In our build |
|---|---|---|
| Five empty segments of one section: `__PRELINK_TEXT,__text`, `__PRELINK_INFO,__info`, `__PLK_TEXT_EXEC,__text`, `__PRELINK_DATA,__data`, `__PLK_DATA_CONST,__data` | `K/emit_prelink.py:166-168` | present: `X/makedefs/MakeInc.def:666-668` and `:819-823` create them from `/dev/null` in every arm64 build; `otool -l` on `mach.release.bcm2712.unstripped` shows the five, of size 0 |
| `__PRELINK_TEXT` at `0xfffffff004004000`, the kernel at `0xfffffff007004000` | "48MB range for kexts" (`X/makedefs/MakeInc.def:781-793`, `:358-359`) | the same values; no setting of `scripts/build-xnu.sh` touches them |
| The export `_kalloc_sparse_prelink_index_version` | `K/emit_prelink.py:120-126` | absent: `K/patches/xnu-10063.141.1-sparse-index.patch` adds it; to port |
| The export `_native_prelink_security_init_version` | `:139-145` | absent: `K/patches/xnu-10063.141.1-security-init.patch`; to port |
| A slide and segments aligned to 4 KiB | `K/native_prelink.py:131-132`, `K/emit_prelink.py:161-162` | met: every size is a multiple of 16 KiB |
| Every kernel symbol the kexts import | by-name binding | measured in section 3 |

The two patches have their places in our tree: `X/osfmk/kern/kalloc.c:960-1108` walks `__PRELINK_TEXT` as the patch expects, `X/libkern/c++/OSKext.cpp:8284` has the call after which the other inserts, and `mac_late` is at `X/security/mac_base.c:151`.
The kit is BSD-2-Clause-Patent ("Copyright (c) 2026, UniXNU contributors", `K/LICENSE`), which [ADR 0010](../decisions/0010-port-from-the-ecosystem.md) point 4 lets us take with its notice, recorded in `THIRD_PARTY_LICENSES.md`; the Apple files the patches change stay APSL-2.0.

## 3. Measured on the pair

A script of mine (`/tmp/dtv-S/scripts/kc_info.py`) applies the rules of `plan()` to the decoded cache and to our `RELEASE_ARM64_BCM2712` kernel, which exports 5,813 external symbols. The kit itself was not run.

| Roots | Kexts kept | Pointer sites into the kernel | Into kept kexts | Kept kext bytes |
|---|---|---|---|---|
| The 31 of UniXNU's profile | 29, and the codeless `IOHIDEventDriver` | 39,301, all bound | 22,998 | 6.79 MiB |
| APFS, corecrypto, the zlib compressor, IOStorageFamily | 9 | 7,163, all bound | 5,693 | 2.15 MiB |
| APFS, corecrypto, AMFI, sandbox, IOHIDFamily, IOSurface | 17 | 23,293, all bound | 11,414 | 4.65 MiB |
| The six above and AppleSEPKeyStore, IOMobileGraphicsFamily, AppleARMPlatform, IOStorageFamily | 31 | 46,356, all bound | 25,171 | 7.35 MiB |
| Every entry with code | 150 and 6 codeless | 176,191, of which 37 | 100,490 | 25.13 MiB |

- Of the 37 unbound sites, 34 are in `FairPlayIOKit` and point at kernel addresses that the cache's symbol table does not name; 3 are in `IOSkywalkFamily` and name `_kern_packet_set_fpd_command`, `_kern_packet_set_fpd_context_id`, `_kern_packet_set_fpd_sequence_number`, which are nowhere in our source: the kernel of 143.1 has functions that 141.3 lacks. Neither kext is in a root set we would take.
- The cache's kernel exports 5,872 symbols and ours 5,813; 59 names have no counterpart, the three above and the Skywalk memory classes and the IOMMU and DART of Apple's SoCs, which our configuration and our patch 0013 leave out (B, by their names).
- The smallest set brings `AppleARMPlatform`, because AMFI declares `ApplePMGR`, which declares it.
- APFS alone brings two security extensions, `AppleImage4` and `CoreTrust`, and `AppleEffaceableStorage`.
- Geometry (B): with the slide of UniXNU's profile, `-0x1000000`, the five segments run from `0xfffffff004798000` to `0xfffffff006cf8000`, inside the window, and meet none of ours (`0xfffffff007004000` to `0xfffffff007ce0000`); at slide 0, `__PRELINK_DATA` and `__PRELINK_INFO` fall inside our link edit, and the kit refuses a collision.

## 4. What the kernel then needs at boot

| Need | Where XNU reads it | State in our tree |
|---|---|---|
| A trust cache in the memory map | `/chosen/memory-map` and its `TrustCache` property: absent, nothing happens; present, it must sit below the kernel, where it joins the extra data after the device tree, or a RELEASE kernel panics | `X/osfmk/arm64/arm_vm_init.c:1272-1317` |
| Its loading | `load_static_trust_cache`: without the property it prints "no external trust caches found" and returns | `X/bsd/kern/kern_trustcache.c:758-803` |
| The runtime | compiled out for BCM2712, with the loading, by our patch 0018 | `X/osfmk/kern/startup.c:737-747`; `U/patches/xnu/native-trust-cache-runtime.patch` reverses it for BCM2837 |
| The AMFI and image4 interfaces | `trust_cache_runtime_init` panics while either is missing; a kext registers through `amfi_interface_register`, which panics if one is already set | `X/bsd/kern/kern_trustcache.c:233-272`, `X/libkern/amfi/amfi.c:5-14`; our patch 0029 registers a stand-in, which cannot stay with the kext |
| The security extensions started | libsa loads every kext marked `AppleSecurityExtension`, before `mac_late` | `X/libsa/bootstrap.cpp:504-563` |
| The chip id | `/chosen/unique-chip-id` is copied into `gPlatformECID`; the platform expert reads the property too | `X/pexpert/arm/pe_init.c:487-493`, `X/iokit/Kernel/IOPlatformExpert.cpp:2201` |
| `amfi-only-platform-code` | not in the published tree; the string is in AppleMobileFileIntegrity alone | measured in the decoded cache |
| `crypto-hash-method`, `certificate-production-status`, `certificate-security-mode`, `effective-production-status-ap`, `effective-security-mode-sep` | not in the published tree either: AppleImage4, AppleMobileApNonce, AppleSEPManager | same |
| A root hash | `root-hash` in the kernel's own data and in APFS, `root_hash` 13 times in APFS | same; what APFS does without one is not known |

The packer and the loader assume that the Mach-O header is in the lowest segment: `tools/payload/payload.py:232-233` and `:267-268`, `bootloader/src/boot.c:176-186`.
A prelinked kernel has three segments below its header (B); both files are being edited by other workers.

## 5. Road A on this Mac

`hdiutil attach -readonly -nobrowse -noautoopen` mounts the image with `noowners`: all 203,907 entries then belong to 501:20.
With `-owners on` added, still read-only and without sudo, the owners are honoured; the table is from that mount (A).

| Fact | Value |
|---|---|
| Volume | case-sensitive APFS, 6.1 GB, 5.7 GB used; 162,198 files, 41,520 directories, 189 symlinks, 7,037,372,483 bytes of file data |
| Distinct owners | 25 uids, 26 gids, 29 pairs |
| root:wheel | 197,814 of the 203,903 entries read |
| root:admin | 6,026: the 28 files of the shared cache (1.93 GiB in `/System/Library/Caches/com.apple.dyld`), the `.appex` bundles of the apps, assets of `Setup.app` |
| The rest | 63, nearly all directories of `/private/var`, one per service (uid 24 to 284), and `mobile` (501) |
| Modes | 20, from `-rw-r--r--` (156,958) to one set-uid root binary, `bin/ps` |
| Flags | `UF_COMPRESSED` on 158,528 files, nothing else |
| Links, xattrs, names | no hard link; no extended attribute on any entry; names all ASCII, the longest 141 bytes; no two names of one directory differ by case only |
| Not readable as 501 | 19 directories under `/private/var` |

- **What cares.** The source of launchd is not in the repository, so its checks were not read (C). ios-sweet copies as root (`S/tools/mkiosroot.sh:11`, `:83`: `sudo rsync -aH --numeric-ids`) and records what it met: logd "checks owner _logd (272) and mode" of `/private/var/db/diagnostics` and crashes (`:113-121`); containers owned by uid 33 (`S/tools/sweet-root-tweaks.py:74-82`); every plist it rewrites keeps its owner (`:41-45`).
- **The kernel** lets only the superuser change the owner of a file (`X/bsd/vfs/vfs_subr.c:10357`, `:10504-10550`); the authentication that `X/bsd/kern/bsd_init.c:925` panics about is that of the device, not of its files.
- **The other references.** Inokinoki, on macOS: `hdiutil create`, `hdiutil attach -owners on`, `sudo rsync -a`, `sudo chown -R 0:0` (`tools/mkroot.sh:35-43`); xnu-on-pi repairs the owners at boot (`userspace/rc:5-6`); HakiOS reads the APFS image in RAM with a driver of its own.

| Option | What it is | Hours | What could sink it |
|---|---|---|---|
| 1. A Linux VM | `limactl` 2.2.0 is installed; `mkiosroot.sh` needs `apfs-fuse`, `mkfs.hfsplus`, `rsync` and root (`:27-38`); tvOS has no cryptex, so three images become one | 2 to 4, and 1 per image | Nothing technical: a VM has to be started; `apfs-fuse` is slow |
| 2. A catalog rewriter | Copy as a plain user, then write owner, group and mode in the file and folder records of the HFS+ catalog | 8 to 16 | The B-tree, a journal replayed over the edits, hard links added later; checked by `fsck_hfs -n` and by a read-only `-owners on` mount compared with the table above |
| 3. One sudo | `hdiutil create -size 8g -fs "Case-sensitive Journaled HFS+"`; `hdiutil attach -readwrite -owners on`; `hdiutil attach -readonly -owners on` the IPSW image; `sudo rsync -aH --numeric-ids` from one to the other; `sudo` again for the tweaks | under 1 | Nothing technical; it needs the owner's hand |
| 4. Repaired at boot | Copy as a plain user; a manifest of the 6,089 entries that are not root:wheel, applied by our first process before launchd, as xnu-on-pi does | 3 to 5 | A writable root (0041) first, and a first process of ours |
| Measured here | `hdiutil create` makes a case-sensitive HFS+ image as a plain user (diskutil says `Case-sensitive HFS+`, not journaled); `/sbin/newfs_hfs` refuses a plain file; `ditto`, `rsync` 3.5.0, `7zz`, `fsck_hfs` and QEMU are installed, `mkfs.hfsplus`, `apfs-fuse` and `dmg2img` are not; 246 GiB free | | |

## 6. Recommendation

**Road B first, as gated experiments; Road A stays whole until a gate fails.**

- Three conditions hold today: the format is the one the plain path takes, our kernel has the empty segments, and every kernel symbol of a root set is exported by name.
- One cannot be met: the cache is `xnu-8796.143.1` and that source is not published. The two revisions already differ by three exported functions (section 3); names may hold where layouts do not, since the kexts reach kernel structures through `com.apple.kpi.private` (C).
- Road B never replaces the stand-in for AppleKeyStore, whose class lives with the Secure Enclave kexts, nor the frame buffer driver, nor the answer to Q40.
- With Apple's AMFI nothing runs that the trust caches do not hold, our own helpers included; whether the closed kext has a debug switch was not established (C).
- The cache holds Apple's HFS+ too (`com.apple.filesystems.hfs.kext`): if B1 shows that a prelinked file system starts on our kernel, the HFS+ root of Road A can be mounted by it, and 0044 can wait.
- If it works it removes 0044, the root pipeline, the stand-ins of 0029, 0048 and 0049, and changes point 5 of ADR 0010: a new decision.
- If it fails, Road A needs first 0044 and a root image by option 3 or 4, then 0041, 0048, 0049 and 0045 as planned: about two weeks on a trodden path.

| Order | Step | Cost | The result that kills it |
|---|---|---|---|
| B0 | Port the two patches to `xnu-8796`, build, run the kit with the APFS root set and the slide `-0x1000000` | 0.5 day | The kit stops: a missing symbol, an external PC-relative encoding, a collision |
| B1 | Teach the packer and the loader a segment below the header; boot under QEMU on the RAM-disk root, patch 0029 kept, no trust cache | 1 day | No "Loading security extension" on the serial line, or a panic whose frame is in `__PLK_TEXT_EXEC` |
| B2 | An IOKit block driver for the disk of QEMU; the system image as a raw disk (`hdiutil convert -format UDRW`, not run); APFS mounts it as root | 2 to 3 days | APFS panics or refuses: the root hash, a compressed file, a structure that changed between 141.3 and 143.1 |
| B3 | The four trust caches of the IPSW after the device tree, the `/chosen` properties, 0029 out, 0018 reversed, the personalities of `AppleARMPlatform` dropped, launchd from the real root | 1 to 2 days | launchd killed for every binary, or a crash loop without a reason (0051 first) |

## Sources

- The IPSW: `python -m tools.ipsw list` and `extract`; `xxd` of the entry; `/tmp/dtv-S/scripts/lzss.py` (decoder, four variants tried, one matched); `otool -h` and `otool -l`; `/tmp/dtv-S/scripts/kc_info.py`, `kc_segs.py`, `kc_entries.py`, `kc_strings.py`, `kc_unbound2.py` (segments, entries, personalities, strings, the unbound sites).
- Our kernel: `otool -l` of `third_party/xnu/BUILD/obj/RELEASE_ARM64_BCM2712/mach.release.bcm2712.unstripped`; its symbol table, read by the same script.
- [UniXNU](https://github.com/UniXNU/UniXNU) at `f383c9f`: `docs/concepts/prelink.md`, `security.md`, `profiles/os/ipados-17.7.11-21H461/` (`profile.toml`, `patches/xnu/series`, `configs/ipados.config`), `profiles/arch/arm64/`, `patches/xnu/native-trust-cache-runtime.patch`, `null-root-media.patch`, `source-corecrypto14-bootstrap.patch`.
- [XnuPrelink](https://github.com/UniXNU/XnuPrelink) at `34c8064`: `LICENSE`, `README.md`, `emit_prelink.py`, `native_prelink.py`, the two patches; `fileset_*.py` listed, not read in full.
- `X/`: the files and lines cited; `third_party/xnu-deps` not read.
- `S/tools/mkiosroot.sh`, `sweet-root-tweaks.py`, `patch-launchd-plist.py`; Inokinoki `tools/mkroot.sh`, `tools/mkhfsroot.py`; xnu-on-pi `userspace/rc`.
- The volume: `hdiutil attach` with and without `-owners on`, `diskutil info`, `/tmp/dtv-S/scripts/own_stats.py` and `own_detail.py`; each attach followed by its detach.
- [docs/ipsw.md](../ipsw.md), [docs/patches.md](../patches.md), [ADR 0010](../decisions/0010-port-from-the-ecosystem.md), `tools/rootfs/README.md`, `tools/payload/payload.py`, `bootloader/src/boot.c`.
