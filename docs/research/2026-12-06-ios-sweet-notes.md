---
title: ios-sweet as a reference — iOS 16.7.16 on a Redmi Note 10 Pro, read for the tvOS port
date: 2026-12-06
kind: research
sources: local clone, `make refs`, of github.com/dipa-studio/ios-sweet at commit 45263be (2026-10-23); our docs, build script and patched tree
confidence: A for every name, command and number quoted; verdicts and tvOS notes are analysis
---

# ios-sweet as a reference: iOS 16.7.16 on a Redmi Note 10 Pro

A read-only analysis of the project closest to DarwinTV: the same XNU generation, Apple's unmodified userland, and a kernel patch series under the MIT licence.
`S/` is the local clone, `make refs` (`third_party/refs/dipa-studio_ios-sweet/`, ignored by git), at commit `45263be` of 2026-10-23; paths below are relative to it.
`X/` is our patched tree (`third_party/xnu/`), read for the comparison; nothing there was built, run or changed.
"Ours NNNN" is a patch of [the plan](../patches.md); "planned NNNN" is a row of its board series.

## 1. Summary

- **What it is.** ios-sweet ports Apple's XNU `xnu-8796` (the iOS 16 generation) to the Xiaomi Redmi Note 10 Pro (`sweet`, Qualcomm SM7150 / Snapdragon 732G), under the MIT licence.
- **What runs.** The unmodified iOS 16.7.16 (20H392) userland of the iPhone X: launchd, the system daemons, backboardd, SpringBoard and the stock apps; the home screen since 2026-10-18.
- **Boot chain.** Stock Xiaomi ABL, then `fastboot boot shim-boot.img`: a shim with the MMU off copies the kernel, the device tree and the boot arguments; XNU mounts an HFS+ root on the internal UFS; dyld maps the shared cache; launchd starts backboardd and SpringBoard.
- **Kernel.** Built on GitHub's macOS runners with `blacktop/darwin-xnu-build` at `MACOS_VERSION=13.5`, `DEVELOPMENT`, machine config `SWEET`: 81 patches and 3 staging scripts.
- **Security is off.** Permissive AMFI and Sandbox, a stub AppleKeyStore, no trust cache, SIP relaxed in the generated device tree; no Apple server is contacted.
- **Display.** CoreAnimation's CPU renderer draws through kernel IOSurface and IOMobileFramebuffer stand-ins; there is no GPU driver.
- **Licence.** MIT, Copyright (c) 2026 dipa-studio; patch 0058 embeds Apple's IOHIDFamily sources, which carry the APSL-2.0 header.
- **Commit studied.** `45263bee51df4a0f55cdf9c649af886399488ddb`, 2026-10-23, "update website".
- **Upstream.** <https://github.com/dipa-studio/ios-sweet>; documentation site <https://hackiosx.dev>.

## 2. Boot chain and build

### The kernel

- The workflow is `S/.github/workflows/xnu.yml`: `workflow_dispatch` with `macos_version` (default `13.5`), `kernel_config` (`DEVELOPMENT`), `machine_config` (`SWEET`) and `keep_going`; it also runs on a push that touches `xnu/patches/**`.
- It runs on `macos-14` because that image still ships Xcode 15.x: its `iig` matches the IORPC ABI of xnu-8796, where Xcode 16's `iig` emits `IORPC.kernelContent`.
- It fetches `https://github.com/blacktop/darwin-xnu-build` at `DXB_SHA=663906528d1cd5ea8fde7de6f16de73db9511549`, copies `xnu/patches/*.patch` and `*.sh` next to blacktop's own patches, and edits `build.sh` so that `ARCHS` and `VALID_ARCHS` also accept `arm64`, because `libfirehose_kernel` is arm64e-only and the SWEET kernel is plain arm64.
- blacktop's `build.sh` runs the staging scripts first, then applies the patches with `git apply`; `MACOS_VERSION=13.5` selects xnu-8796, which `S/xnu/README.md` calls "same generation as iOS 16.6/16.7".
- The artifacts are `xnu-kernel` (`kernel.development.sweet` and `SHA256SUMS`) and `xnu-buildtree` (the patched tree, generated headers, mig output and the SDK's platform headers), which `tools/xnu-cc.py` uses to re-run single compile commands of the CI log on a Linux host.
- The machine config is SWEET: `config/MASTER.arm64.sweet` (their 0006) is `MASTER.arm64.MacOSX` built with the open-source arm64 assembly and pmap (`nos_arm_asm`, `nos_arm_pmap`), and `pexpert/pexpert/arm64/SWEET.h` (their 0004) sets `NO_MONITOR`, `__ARM_16K_PG__`, `HAS_GIC_V3`, `__ARM_PAN_AVAILABLE__`, `PLATFORM_PANIC_LOG_DISABLED`, `SWEET_VTIMER_INTID 19` and `SWEET_IPI_SGI 1`.
- `MACHINE_FLAGS_ARM64_SWEET` is `-DARM64_BOARD_CONFIG_SWEET -march=armv8.2-a+crypto`; no KDK library is linked.

### The loader and the device tree

- The shim (`S/shim/`: `start.S`, `shim.c`, `loader.c`, `mmu.c`, `fdt.c`, `console.c`, `ufs.c`) is an arm64 Linux Image that Qualcomm's ABL boots as a kernel: entry at EL1, MMU and caches off, `x0` pointing at the FDT.
- `shim/build.sh` compiles it with `aarch64-linux-gnu-gcc` (absolute relocations are refused) and packs it with `mkbootimg --header_version 2`, the payload as the ramdisk and the phone's stock DTB.
- If the ABL ramdisk starts with the magic `SWEETXNU`, `loader_boot()` runs with the MMU off; otherwise the shim only probes (UFS, a 16 KiB-page MMU, PSCI, GICv3) and resets.
- `loader_boot()` reads `linux,initrd-start` and `linux,initrd-end` from the FDT's `/chosen`, copies each segment to `phys_base + (vmaddr - virt_base)`, zero-fills the remainder, copies the ADT behind the kernel, and fills `boot_args`: `Revision 2`, `Version 2`, 736 bytes, a 608-byte command line, and `Video` with the panel (`0x9c000000`, 1080x2400, stride 4320, 32 bits).
- It then jumps to the entry point with `x0` = the physical address of `boot_args`; `topOfKernelData` covers the kernel, the ADT and the `boot_args` page.
- The shim does not build the ADT: `tools/mkadt.py` builds it on the host from the sweet addresses, and `tools/adt.py` provides the flatten format (a node is `nprops`, `nchildren`, then properties of a 32-byte name, a size whose bit 31 marks a placeholder, and a 4-byte-aligned value) and unwraps an IM4P-wrapped Apple device tree (`bvx2` payloads through `lzfse -decode`).
- `tools/mkpayload.py KERNEL ADT OUT [--cmdline "..."] [--ramdisk IMAGE]` writes the payload: a header of magic `SWEETXNU`, version 1, segment count, `virt_base`, `entry_va`, ADT offset and size, `kernel_end`, `phys_base` and `mem_size` (both read from the ADT's `/chosen`), `cmdline[608]` at `0x48`, then a segment table at `0x2a8` of `vmaddr`, `vmsize`, `file_off`, `file_size`.
- The kernel is linked as a PIE with `LC_DYLD_CHAINED_FIXUPS`; the packer walks the chains and rewrites every rebase to its unslid target, so the shim only copies flat segments.
- `--ramdisk` appends an image after the kernel and adds `RAMDisk` = `<phys, size>` to `/chosen/memory-map`, which is how a test root boots with `rd=md0`.

### Compared with ours

Both boot the same tag through `boot_args` revision 2, version 2, the contract of [our note of 2026-12-05](2026-12-05-xnu-8796-boot-contract.md).
Ours is a `RELEASE` kernel of the embedded platform (`PLATFORM=iPhoneOS`, `XNU_TARGET_OS_OSX` undefined), built on the bench with Xcode 27.2 and no KDK, in the `BCM2712` configuration derived from `MASTER.arm64.bcm2837` (`scripts/build-xnu.sh`, [how we build](../building-xnu.md), [ADR 0003](../decisions/0003-target-appletv5-3-tvos-16.md)).
Theirs is `DEVELOPMENT`, of the macOS platform, on CI with Xcode 15.x.
That one difference removes or changes several of their patches, so it gets a table; the "ours" column was read in `X/` and in the generated makefiles of `BUILD/obj/RELEASE_ARM64_BCM2712`.

| Item | ios-sweet (`SWEET`) | Ours (`BCM2712`) | Read in |
|---|---|---|---|
| Platform | macOS: "SWEET runs the iOS userland on the macOS config" | embedded, `XNU_TARGET_OS_OSX` undefined | `S/NOTES.md`; `scripts/build-xnu.sh` |
| Kernel configuration | `DEVELOPMENT` | `RELEASE`; `DEVELOPMENT` and `DEBUG` untried | the workflow; [how we build](../building-xnu.md) |
| Interrupts | GICv3, the timer and the IPIs as Group 1 IRQs | GIC-400, the timer as an IRQ (ours 0021) | their 0004; [the plan](../patches.md) |
| Console | text drawn on the framebuffer, no UART | PL011 (ours 0014) | their 0003; [the plan](../patches.md) |
| iOS binaries at exec | refused unless `unentitled_ios_sim_launch=1` | the check sits in `#if XNU_TARGET_OS_OSX`, compiled out | `X/bsd/kern/kern_exec.c` |
| `pid_hibernate` | missing on their config (their 0070) | present: `CONFIG_EMBEDDED` is defined | `X/bsd/kern/syscalls.master`, `X/bsd/vm/vm_unix.c` |
| `do_coredump` | 1, hence their 0039 | 0: `SECURE_KERNEL` is defined | `X/bsd/kern/kern_core.c` |
| Shared cache mapping | trust-cache and SIP checks apply, hence `/chosen/asmb` | the trust-cache check is compiled out; with `CONFIG_CSR` undefined, the rule is "on the root volume or the preboot cryptex volume", owner uid 0 | `X/bsd/vm/vm_unix.c` |
| `config_ext_resolver` | in FILESYS_BASE, removed by their 0057 | not in FILESYS_BASE | `X/config/MASTER.arm64.bcm2712` |

What we could adopt: a macOS CI job on a `macos-14` runner with a pinned `blacktop/darwin-xnu-build`, which would build our series on a second toolchain; a build-tree artifact with a single-file compile replay, which the bench already has from a local build; the chained-fixup resolver of `tools/mkpayload.py` (by grep, `tools/payload/` has none, and whether our build emits chained fixups was not checked); and a QEMU runner that boots the very payload the hardware gets.

## 3. Patch index

`S/xnu/patches/` holds 81 diffs without commit headers, the subject in the file name, and three staging scripts: `0019-stage-libpthread.sh` (2,891 bytes), `0020-stage-bearssl.sh` (2,083 bytes) and `0026-stage-hfs.sh` (2,209 bytes).
Each staging script runs only for `MACHINE_CONFIG=SWEET` (0019 and 0026 also require `MACOS_VERSION=13.5`) and fetches one source at an immutable commit into the tree: `libpthread-514.100.2` at `a6c70ca0`, BearSSL at `7bea48e5`, `hfs-627.100.6` at `31d5ec23`.
In the table, paths are relative to the XNU root, braces expand to full paths, and the size is the patch file in bytes.
Verdicts: **port** = take the change for our `BCM2712` kernel, re-guarded; **adapt** = the need is ours, the code changes (addresses, the GIC-400, code we already have, tvOS values); **skip** = we have it, our configuration makes it moot, or it drives Qualcomm hardware.

| # | slug | files touched | bytes | purpose, read from the diff | verdict |
|---|---|---|---:|---|---|
| 0001 | new-clang-drop-removed-auto-var-init-flag | `makedefs/MakeInc.def` | 426 | Drops `-enable-trivial-auto-var-init-zero-knowing-it-will-be-removed-from-clang` from the kernel C flags. | skip: ours 0001 |
| 0002 | new-clang-backport-UIO_STACKBUF | `bsd/kern/{decmpfs,kpi_socket,sys_generic,uipc_syscalls}.c`, `bsd/nfs/nfs_serv.c`, `bsd/sys/uio_internal.h`, `bsd/vfs/{vfs_attrlist,vfs_lookup,vfs_quota,vfs_subr,vfs_syscalls,vfs_vnops}.c`, `security/mac_vfs_subr.c` | 13496 | Backports `UIO_STACKBUF` (newer clang rejects arrays of the over-aligned `uio_stackbuf_t`) in 13 files. | skip: ours 0004 |
| 0003 | sweet-framebuffer-serial-console | `pexpert/arm/pe_serial.c`, `pexpert/pexpert/arm/protos.h` | 4939 | A `pe_serial` function that draws kprintf text with `iso_font` on the framebuffer described by the ADT node `sweet-fbcon` (boards without a UART). | adapt: optional HDMI console |
| 0004 | sweet-machine-config | `makedefs/MakeInc.def`, `osfmk/arm64/{proc_reg.h,sleh.c,start.s}`, `pexpert/arm/pe_fiq.c`, `pexpert/pexpert/arm64/{Makefile,SWEET.h,board_config.h}` | 10417 | Adds machine config SWEET (plain arm64, `-march=armv8.2-a+crypto`), its board header, and routes the GICv3 Group 1 IRQs (timer INTID 19, SGI 1) through `sleh_irq()`. | skip: ours 0015, 0021 |
| 0005 | non-pac-build-fixes | `osfmk/arm/pmap/pmap.h` | 381 | Gives the second `reserved10` field of `struct pmap` another name. | skip: ours 0005 |
| 0006 | sweet-master-config-open-source-asm-pmap | `config/MASTER.arm64.sweet` | 7664 | New master file: `MASTER.arm64.MacOSX` built with the open-source arm64 assembly and pmap, `kpc` dropped. | skip: ours 0008 |
| 0007 | sweet-stub-apple-internal-headers | `config/MASTER.arm64.sweet`, `osfmk/arm64/ppl/{sart.h,uat.h}`, `osfmk/arm64/tunables/tunables.s`, `osfmk/kern/task.c` | 3193 | Stand-ins for what Apple does not publish: SART, UAT, the per-SoC tunables (`APPLY_TUNABLES` does nothing); drops `kperf` from the performance options. | skip: ours 0009, 0010 |
| 0008 | sweet-fill-closed-lib-gaps-kpc-stub | `config/MASTER.arm64.sweet`, `osfmk/arm/pmap/{pmap.c,pmap_misc.c}`, `osfmk/arm64/{amcc_rorgn_common.c,amcc_rorgn_ppl.c,caches_asm.s,kpc.c,machine_routines.c,start.s}` | 9708 | Fills what Apple's closed per-SoC libraries provide (AMCC read-only-region stubs, pmap and cache helpers); `kpc.c` becomes a stub without hardware counters and `kperf` stays. | skip: ours 0009 to 0012 |
| 0009 | sweet-drop-apple-soc-only-exports | `config/{Private.arm64.exports,Private.exports}` | 2829 | Removes from the export lists the Apple DART, UAT, SART and IOMMU symbols the published tree does not define. | skip: ours 0013 |
| 0010 | sweet-early-framebuffer-debug | `osfmk/arm/arm_init.c`, `osfmk/arm64/{arm_vm_init.c,start.s,sweet_early.c,sweet_early.h}`, `osfmk/conf/files.arm64`, `osfmk/kern/debug.c` | 9737 | Screen markers before any console exists: a colour band written by `start.s` with the MMU off, `SWEET EARLY n` steps in `arm_init`, an early panic hook. | skip: we have a UART |
| 0011 | sweet-physmap-alignment-padding | `osfmk/arm64/arm_vm_init.c` | 2020 | Reserves `PTOV_TABLE_SIZE * ARM_TT_TWIG_SIZE` in the physmap bound and its L1 count, so the slide of `arm_vm_physmap_slide()` cannot pass `physmap_end`. | port: generic bound fix |
| 0012 | sweet-keep-debug-console-after-ttbr0 | `osfmk/arm64/{arm_vm_init.c,sweet_early.c,sweet_early.h,Makefile}`, `osfmk/arm/arm_init.c`, `pexpert/arm/pe_serial.c` | 7653 | Maps the framebuffer at a fixed kernel VA (`VM_MIN_KERNEL_ADDRESS + ARM_TT_L2_SIZE`) so the early console survives the bootstrap TTBR0 teardown. | skip: needs 0010 |
| 0013 | sweet-kmem-rng-without-corecrypto | `osfmk/vm/vm_kern.c` | 2867 | The allocator RNG without corecrypto: SplitMix64 per CPU and size class, seeded by `early_random()`, lock-free. | skip: ours 0017, read it |
| 0014 | sweet-kernel-hmac-prng | `osfmk/prng/{prng_random.c,entropy.c}` | 9384 | Registers the built-in HMAC-SHA256 DRBG as the kernel PRNG (`register_and_init_prng`) at `EARLY_BOOT`/`FIRST` under one mutex; entropy and `write_random` hash without `g_crypto_funcs`. | port: planned 0036 |
| 0015 | sweet-unavailable-trust-cache-runtime | `bsd/kern/kern_trustcache.c` | 2443 | Keeps `trust_cache_runtime_init()` on SWEET with both runtime pointers NULL: loads answer `KERN_NOT_SUPPORTED`, queries `KERN_NOT_FOUND`, no trust granted. | adapt: ours 0018 skips |
| 0016 | sweet-device-tree-platform-expert | `iokit/KernelConfigTables.cpp`, `iokit/conf/files.arm64`, `iokit/Kernel/arm/SweetPlatformExpert.cpp` | 3590 | Built-in `IODTPlatformExpert` matched on `xiaomi,sweet` (score 10000), publishing the device-tree nodes without Apple's NVRAM `/options`. | skip: ours 0019; 0046 extends it |
| 0017 | sweet-device-tree-virtual-timer-irq | `pexpert/arm/pe_fiq.c`, `osfmk/arm64/sleh.c`, `pexpert/pexpert/arm/protos.h` | 2831 | Reads `virtual-timer-intid` from the GIC node instead of a hard-coded INTID (phone 19, QEMU `virt` 27). | skip: ours 0021, GICv2 |
| 0018 | sweet-boot-cpu-driver | `iokit/Kernel/arm/SweetCPU.cpp`, `iokit/KernelConfigTables.cpp`, `iokit/conf/files.arm64` | 6292 | Legacy `IOCPU` driver for the boot CPU: `ml_processor_register`, `processor_start`, a self-SGI that clears `SIGPdisabled`, then `ml_set_max_cpus`. | adapt: base of 0065 |
| 0019 | sweet-builtin-pthread | `bsd/conf/{files,Makefile.template}`, `bsd/sys/pthread_internal.h`, `bsd/pthread/{sweet_pthread_compat.h,sweet_pthread_init.c,sweet_pthread_support.c,sweet_pthread_synch.c}` | 4802 | Compiles Apple's libpthread-514.100.2 kernel sources into the kernel with a kext view of the headers and registers their function table. | skip: ours 0022 |
| 0020 | sweet-portable-aes-cbc | `libkern/crypto/{corecrypto_aes.c,sweet_aes.c,sweet_aes_ct.c,sweet_aes_ct_enc.c,sweet_aes_ct_dec.c,sweet_aes_ct_cbcenc.c,sweet_aes_ct_cbcdec.c}`, `libkern/conf/{files,Makefile.template}` | 9784 | AES-128/192/256 CBC and one-block ECB from BearSSL's constant-time bitslice code, behind the legacy `g_crypto_funcs` entry points; no SIMD. | port: we have no AES |
| 0021 | sweet-mockfs-ramdisk-root | `config/MASTER.arm64.sweet`, `bsd/miscfs/mockfs/mockfs_fsnode.c`, `iokit/Kernel/IOService.cpp` | 2481 | mockfs in FILESYS_BASE, `kalloc_type` on the struct and not its pointer typedef, `setRootMedia` without `IOBlockStorageDriver`. | skip: ours 0024, 0025 |
| 0022 | sweet-ramdisk-root-without-iomedia | `iokit/Kernel/IOService.cpp` | 715 | `publishHiddenMedia` does without the `IOMedia` class when no kext defines it. | skip: ours 0025 |
| 0023 | sweet-builtin-sha256-for-libkern | `libkern/crypto/corecrypto_sha2.c` | 1863 | `SHA256_Init`, `SHA256_Update` and `SHA256_Final` call `ccsha256_ltc_di` directly when no crypto table is registered. | skip: ours 0026 |
| 0024 | sweet-mockfs-virtual-ramdisk-io | `bsd/miscfs/mockfs/{mockfs_vfsops.c,mockfs_fsnode.c}` | 1621 | A virtual memory device (IOKit's RAMDisk) goes through pagein, blockmap and strategy; only a physical one is mapped zero-copy, and memdev counts 4 KiB pages. | skip: ours 0027 |
| 0025 | sweet-builtin-amfi-no-entitlements | `bsd/conf/files`, `bsd/kern/sweet_amfi.c` | 6152 | Built-in AMFI interface that grants no entitlement: every query fails, the TrustCache interface stays at version 0. | skip: ours 0029; 0035 rewrites it |
| 0026 | sweet-builtin-hfs | `config/{MASTER,MASTER.arm64.sweet}`, `bsd/conf/{files,Makefile.template}`, `bsd/kern/bsd_init.c`, `bsd/miscfs/mockfs/mockfs_vfsops.c`, `bsd/sweet_hfs/{sweet_hfs_compat.h,sweet_hfs_iokit.c}` | 13200 | Apple's open-source hfs-627.100.6 built into the kernel as `bsd/sweet_hfs` and registered before the root mount; mockfs then claims only Mach-O images. | port: planned 0044 |
| 0027 | sweet-bearssl-md5 | `libkern/conf/{files,Makefile.template}`, `libkern/crypto/{corecrypto_md5.c,sweet_md5.c,sweet_dec32le.c,sweet_enc32le.c}` | 4315 | MD5 from BearSSL behind the legacy `MD5Init`, `MD5Update` and `MD5Final`. | skip: ours 0033 |
| 0028 | sweet-ufs-root-device | `bsd/conf/files`, `iokit/bsddev/IOKitBSDInit.cpp`, `bsd/dev/sweet_ufs.c` | 16341 | Read-only root device on a GPT partition of the internal UFS: reuses the UFSHCI state the bootloader left, polled SCSI on LUN 0, `rd=ufsroot0`. | skip: Qualcomm UFS |
| 0029 | sweet-unsealed-root-volume | `bsd/kern/bsd_init.c` | 765 | Prints "root volume is not authenticated" instead of panicking at `rootvp not authenticated after mounting`. | port: any non-RAM root |
| 0030 | sweet-ufs-writes | `bsd/dev/sweet_ufs.c` | 7554 | UFS WRITE(10) with read-modify-write of partial blocks and SYNCHRONIZE CACHE, only with `ufsrw=1`. | skip: Qualcomm UFS |
| 0031 | sweet-read-write-root | `bsd/vfs/vfs_subr.c`, `bsd/sweet_hfs/core/hfs_vfsutils.c` | 1491 | Boot-arg `rootrw=1` clears `MNT_RDONLY` before the root mount; HFS accepts a dirty non-journaled root read-write. | port: planned 0041 |
| 0032 | sweet-bearssl-sha1 | `libkern/conf/{files,Makefile.template}`, `libkern/crypto/{corecrypto_sha1.c,sweet_sha1.c,sweet_dec32be.c,sweet_enc32be.c}` | 3931 | SHA-1 from BearSSL behind the legacy `SHA1Init`, `SHA1Update` and `SHA1Final`. | port: planned 0039 |
| 0033 | sweet-bearssl-sha384-sha512 | `libkern/conf/{files,Makefile.template}`, `libkern/crypto/{corecrypto_sha2.c,sweet_sha2big.c,sweet_dec64be.c,sweet_enc64be.c}` | 3872 | SHA-384 and SHA-512 from BearSSL, the context stored in the caller's `SHA384_CTX` or `SHA512_CTX`. | port: planned 0039 |
| 0034 | sweet-ufs-dma-above-4g | `bsd/dev/sweet_ufs.c` | 1584 | Checks the UFSHCI `CAP.64AS` bit before using DMA memory above 4 GiB. | skip: Qualcomm UFS |
| 0035 | sweet-amfi-entitlements-platform-binaries | `bsd/kern/{bsd_init.c,sweet_amfi.c}`, `iokit/conf/files.arm64`, `iokit/Kernel/arm/SweetEntitlements.cpp` | 16060 | AMFI with entitlements: the signature's XML entitlements become an `OSEntitlements` object; a MAC policy named "SWEET AMFI" marks every signed binary of the root filesystem `CS_PLATFORM_BINARY`. | port: launchd needs it |
| 0036 | sweet-amfi-cs-signed | `bsd/kern/sweet_amfi.c` | 1172 | Sets `CS_SIGNED` in the signature hook, so `csops` finds a blob and launchd accepts its boot tasks. | port: with 0035 |
| 0037 | sweet-config-bindfs | `config/MASTER.arm64.sweet` | 1241 | Adds `bindfs` to FILESYS_BASE: `/sbin/mount` bind-mounts the firmware directory at boot. | skip: ours has BINDFS |
| 0038 | sweet-applekeystore | `iokit/conf/files.arm64`, `iokit/KernelConfigTables.cpp`, `iokit/Kernel/arm/SweetKeyStore.cpp` | 7770 | Built-in `AppleKeyStore` and its user client: a device without a passcode whose system keybag is always unlocked; every call is logged, unknown selectors fail with `kIOReturnUnsupported`. | port: keybagd needs it |
| 0039 | sweet-coredump-default-off | `bsd/kern/kern_core.c` | 863 | `do_coredump = 0` on SWEET; the sysctl `kern.coredump` enables it again. | skip: `SECURE_KERNEL` already |
| 0040 | sweet-iowatchdog | `iokit/conf/files.arm64`, `iokit/KernelConfigTables.cpp`, `iokit/Kernel/arm/SweetWatchdog.cpp` | 3954 | Built-in `IOWatchdog` that accepts every selector with zeroed output and never fires, so `watchdogd` keeps checking in. | port: watchdogd panics |
| 0041 | sweet-hfs-link-notes | `bsd/sweet_hfs/core/hfs_catalog.c` | 1975 | Limits to 8 per boot the repair notes for hard links made without `kHFSHasLinkChainBit` (images built by Linux tools). | adapt: Linux-built images |
| 0042 | sweet-short-exec-log | `bsd/kern/kern_exec.c` | 648 | Replaces the three-line "Allowing spawn of iOS binary" notice with one `exec NAME` line. | skip: macOS platform only |
| 0043 | sweet-console-crash-log | `osfmk/kern/exception.c`, `bsd/kern/kern_exit.c`, `iokit/Kernel/arm/SweetKeyStore.cpp` | 3431 | Crash report on the console (`CRASH name` lines: signal, shared-cache slide, Mach-O header, registers, ten frame-pointer frames); AppleKeyStore selector 103 succeeds. | port: our crash channel |
| 0044 | sweet-crash-log-reason | `bsd/kern/kern_exit.c` | 750 | Adds the exit-reason namespace, code and text (the `abort_with_payload` messages) to the crash report. | port: with 0043 |
| 0045 | sweet-iowatchdog-pmu-primary | `iokit/Kernel/arm/SweetWatchdog.cpp` | 1251 | `IOWatchdog` publishes `IOPMUPrimary = 1` and accepts property writes, the PMU boot stage of `watchdogd`. | port: with 0040 |
| 0046 | sweet-iosurface-iomfb | `iokit/conf/files.arm64`, `iokit/KernelConfigTables.cpp`, `iokit/Kernel/arm/{SweetPlatformExpert.cpp,SweetSurface.h,SweetSurface.cpp,SweetFramebuffer.cpp}` | 46413 | Built-in IOSurface (`IOCoreSurfaceRoot` and its user client: selectors 13, 0, 4, 34, 35; traps 0 to 5) and `AppleCLCD`, an `IOMobileFramebuffer`, on `/arm-io/disp0`: SwapEnd copies the enabled layers into the boot framebuffer, a 60 Hz timer gives the vsync; publishes the `/arm-io` children as nubs. | adapt: planned 0046 |
| 0047 | sweet-persistent-console-log | `bsd/dev/sweet_ufs.c`, `osfmk/console/serial_console.c` | 5121 | Keeps a 4 MiB console ring and flushes it once a second to the last 4 MiB + 4 KiB of the root partition, behind a `SWEETLOG` header. | skip: we have serial |
| 0048 | sweet-devnull-tee | `bsd/dev/mem.c` | 1873 | What the processes of boot-arg `sweetnull` (default `backboardd,SpringBoard`) write to `/dev/null` goes to the console, prefixed by their name between bars. | port: shows daemon stderr |
| 0049 | sweet-iokit-trace | `iokit/Kernel/IOUserClient.cpp` | 4820 | Prints the IOKit lookups, iterators, matches and opens of the processes of boot-arg `sweetiolog` as `IOK name:` lines, 400 at most. | port: finds what daemons need |
| 0050 | sweet-sandbox-policy | `bsd/kern/sweet_amfi.c` | 2358 | Registers the permissive MAC policy "Sandbox": `__mac_syscall("Sandbox", ...)` succeeds, container and extension queries answer ENOENT. | port: launchd lookups need it |
| 0051 | sweet-crash-heap-strings | `osfmk/kern/exception.c` | 3274 | On SIGABRT of a process of boot-arg `sweetscan`, prints the printable runs of its malloc heap as `STR text`: the reason of an `NSException`. | port: crash reasons |
| 0052 | sweet-hfs-rename-swap | `bsd/vfs/kpi_vfs.c` | 847 | `renamexat` falls back to `VNOP_EXCHANGE` when `VNOP_RENAMEX(RENAME_SWAP)` answers ENOTSUP, as HFS does. | port: atomic writes |
| 0053 | sweet-crash-scan-springboard | `osfmk/kern/exception.c` | 1086 | Extends the heap-text scan to SIGTRAP and to SpringBoard. | port: with 0051 |
| 0054 | sweet-process-sampler | `bsd/conf/files`, `bsd/dev/{sweet_ufs.c,sweet_sample.c}`, `osfmk/kern/exception.c`, `iokit/Kernel/{IOUserClient.cpp,arm/SweetFramebuffer.cpp}` | 6472 | Periodic user stack sampler of the processes of boot-arg `sweetsample` (`SMP name tN pc ... bt ...`) and a swap counter; its thread is started from the UFS driver. | adapt: re-home the start |
| 0055 | sweet-aks-ext-state-sampler-depth | `iokit/Kernel/arm/SweetKeyStore.cpp`, `osfmk/kern/exception.c`, `bsd/dev/sweet_sample.c` | 2425 | AppleKeyStore selector 35 answers the selector-17 device state and 101 succeeds; the sampler prints 16 frames, 40 samples. | port: with 0038 |
| 0056 | sweet-fb-throttled-present | `iokit/Kernel/arm/SweetFramebuffer.cpp` | 2460 | A swap only records the frame; the vsync timer shows the latest one every `sweetfb_hz` ticks (default 10 Hz). | port: with 0046 |
| 0057 | sweet-no-ext-resolver | `config/MASTER.arm64.sweet` | 1228 | Removes `config_ext_resolver` from FILESYS_BASE: ACL group entries resolve without `memberd`. | skip: ours never had it |
| 0058 | sweet-hid-event-services | `iokit/conf/files.arm64`, `iokit/KernelConfigTables.cpp`, `iokit/Kernel/arm/hid/{SweetHID.cpp,ev_keymap.h,AppleHIDUsageTables.h,IOGraphicsTypes.h,IOHIDDebug.h,IOHIDDeviceKeys.h,IOHIDDeviceTypes.h,IOHIDEvent.cpp,IOHIDEvent.h,IOHIDEventData.h,IOHIDEventFieldDefs.h,IOHIDEventMacroDefs.h,IOHIDEventService.h,IOHIDEventServiceKeys.h,IOHIDEventServiceKeys_Private.h,IOHIDEventServiceQueue.cpp,IOHIDEventServiceQueue.h,IOHIDEventServiceTypes.h,IOHIDEventServiceUserClient.cpp,IOHIDEventServiceUserClient.h,IOHIDEventStructDefs.h,IOHIDEventTypes.h,IOHIDFamilyTrace.h,IOHIDKeys.h,IOHIDParameter.h,IOHIDPrivateKeys.h,IOHIDProperties.h,IOHIDShared.h,IOHIDTypes.h,IOHIDUsageTables.h,IOLLEvent.h}` (31 files) | 1023522 | Apple's IOHIDFamily-1915.140.3 user client and event queue, unchanged, over a minimal `IOHIDEventService`; `SweetHIDButtons` and `SweetHIDTouch` are fed by `sweet_hid_key()` and `sweet_hid_touch()`. | adapt: planned 0047 |
| 0059 | sweet-iphone-identity | `bsd/kern/kern_mib.c`, `iokit/Kernel/arm/SweetPlatformExpert.cpp` | 1748 | `hw.machine`, `hw.model`, `hw.target` and `hw.product` come from the device tree; the "sweet" and "Redmi Note 10 Pro" overrides go. | adapt: identity is tvOS's |
| 0060 | sweet-keys-touch-drivers | `bsd/conf/files`, `bsd/dev/{sweet_ufs.c,sweet_keys.c,sweet_touch.c}` | 24995 | Polled power and volume keys over the PMIC's SPMI arbiter, and the touch controller over GENI I2C, feeding the HID services. | skip: PMIC, GENI |
| 0061 | sweet-iphone-x-display-size | `iokit/Kernel/arm/{SweetFramebuffer.cpp,hid/SweetHID.cpp}` | 4522 | Presents the display as 1125x2436 (the iPhone X panel) and shows the centred 1080x2400 part; dot pitch 458 ppi; `sweetfb_native=1` reverts. | adapt: size is tvOS's |
| 0062 | sweet-touch-power-battery | `bsd/conf/files`, `bsd/dev/{sweet_touch.c,sweet_rpmh.c,sweet_spmi.c,sweet_spmi.h}`, `iokit/conf/files.arm64`, `iokit/KernelConfigTables.cpp`, `iokit/Kernel/arm/SweetBattery.cpp` | 32193 | RPMh vote for the touch power rail, an SPMI helper, the GPIO set-up of the touch panel, and `SweetBattery`, an `IOPMPowerSource` at 100 %. | skip: RPMh, battery |
| 0063 | sweet-goodix-geni-packing | `bsd/dev/sweet_touch.c` | 11015 | GENI serial-engine FIFO packing fix (the register address went out byte-swapped) and the Goodix GT9896 "Yellowstone" protocol. | skip: phone touch |
| 0064 | sweet-priv-work-interval | `bsd/kern/sweet_amfi.c` | 1818 | The "Sandbox" policy grants `PRIV_WORK_INTERVAL` and logs each other privilege denial once per process. | port: UIKit work intervals |
| 0065 | sweet-smp-psci | `iokit/Kernel/arm/SweetCPU.cpp`, `osfmk/arm64/{cpu.c,machine_routines.c,start.s}`, `pexpert/pexpert/arm64/SWEET.h` | 15782 | Secondary cores through PSCI `CPU_ON` by `smc`: `sweet_secondary_entry` in `start.s` (EL1 or EL2), an SGI to each core, the `cpus=` boot-arg. | adapt: planned 0038, GICv2 |
| 0066 | sweet-crash-fault-region | `osfmk/kern/exception.c` | 955 | The crash report names the mapping the faulting address falls in, or the two it falls between. | port: with 0043 |
| 0067 | sweet-console-mute | `osfmk/console/serial_console.c`, `iokit/Kernel/arm/SweetFramebuffer.cpp` | 1849 | Boot-arg `sweetfb_noconsole=1`: nothing is drawn over the GUI after the first swap; the log continues and a panic draws. | port: with 0046 |
| 0068 | sweet-surface-lookup-cached | `iokit/Kernel/arm/SweetSurface.cpp` | 2372 | A lookup of a surface the client already has maps nothing and answers "existing", which gives the framework base -1. | port: with 0046 |
| 0069 | sweet-ufs-faster | `bsd/dev/sweet_ufs.c` | 6528 | UFS command spin-then-sleep, optional cache operations and cache (`ufscache=1`, `ufswait=1`), log flush every `ufslogsecs` (default 10 s). | skip: Qualcomm UFS |
| 0070 | sweet-pid-hibernate | `bsd/kern/syscalls.master`, `bsd/vm/vm_unix.c` | 1164 | `pid_hibernate` (435) exists on SWEET; its `nosys` gave SpringBoard a SIGSYS when an app left the foreground. | skip: `CONFIG_EMBEDDED` has it |
| 0071 | sweet-touch-edge | `iokit/Kernel/arm/hid/SweetHID.cpp` | 1793 | Touches that start within 48 px of an edge carry `kIOHIDDigitizerEventFromEdgeTip`, the home and app-switcher gestures. | skip: phone gestures |
| 0072 | sweet-usb-probe | `bsd/conf/files`, `bsd/dev/{sweet_ufs.c,sweet_usb.c}` | 4937 | Read-only probe of the DWC3 controller and its clocks, as the bootloader left them. | skip: Qualcomm USB |
| 0073 | sweet-usb-device-ep0 | `bsd/dev/sweet_usb.c` | 13550 | USB device mode with endpoint 0 only (polled event buffer, the control-transfer state machine), enough to be enumerated. | skip: Qualcomm USB |
| 0074 | sweet-usb-vbus-override | `bsd/dev/sweet_usb.c` | 1671 | Forces the VBUS session in the Qualcomm wrapper so that the controller connects. | skip: Qualcomm USB |
| 0075 | sweet-usb-ecm | `bsd/dev/sweet_usb.c` | 14942 | CDC-ECM function and a kernel Ethernet interface `ue0` with 192.168.7.2/24 set from the kernel. | skip: Qualcomm USB |
| 0076 | sweet-usb-rx-mbuf | `bsd/dev/sweet_usb.c` | 1085 | Received frames go into one cluster mbuf (a zero-length first mbuf panicked). | skip: Qualcomm USB |
| 0077 | sweet-usb-live-log | `bsd/dev/{sweet_ufs.c,sweet_usb.c}` | 2954 | Streams the console ring as UDP datagrams to 192.168.7.1:5140 every 100 ms. | skip: we have serial |
| 0078 | sweet-smp-8-cores | `pexpert/pexpert/arm64/SWEET.h`, `iokit/Kernel/arm/SweetCPU.cpp`, `osfmk/arm64/machine_routines.c` | 2080 | Raises the SMP limit to the eight cores of the phone (MPIDR Aff1 0x000 to 0x700). | adapt: four cores here |
| 0079 | sweet-display-power | `iokit/Kernel/arm/SweetFramebuffer.cpp` | 2939 | Selector 12 `RequestPowerChange`: display off fades the panel to black over six vsyncs. | adapt: with 0046 |
| 0080 | sweet-net-trace | `bsd/net/rtsock.c`, `bsd/netinet/in.c` | 2087 | Logs which process adds, deletes or changes IPv4 routes and addresses. | skip: network debug |
| 0081 | sweet-usb-link-state | `bsd/dev/sweet_usb.c` | 2088 | Link state and `KEV_DL_LINK_ON` and `KEV_DL_LINK_OFF` events for `ue0`, for `configd`. | skip: Qualcomm USB |

### Our patches that duplicate theirs

| Ours | Theirs | Note |
|---|---|---|
| 0001 | 0001 | same flag |
| 0004 | 0002 | same 13 files |
| 0005 | 0005 | same field |
| 0008 | 0006 | we select the sources of `MASTER.arm64.bcm2837`; they copy `MASTER.arm64.MacOSX` |
| 0009, 0010 | 0007, 0008 | SART, UAT, AMCC, tunables |
| 0011 | 0006, 0008 | `kpc` |
| 0012 | 0008 | in part: what the closed per-SoC libraries provided |
| 0013 | 0009 | export lists |
| 0014 | 0003 | both a console in `pe_serial.c`; ours drives the UART, theirs draws text |
| 0015 | 0004, 0006 | the machine configuration |
| 0017 | 0013 | the random entry points without a crypto module; theirs is the allocator RNG, lock-free |
| 0018 | 0015 | we skip the initialisation, they make the service explicitly unavailable |
| 0019, 0032 | 0016 | the platform expert and its registration |
| 0020 | 0014 | ours keeps the early DRBG with interrupts masked; theirs registers a real PRNG |
| 0021 | 0004, 0017 | the timer interrupt, GICv2 against GICv3 |
| 0022 | 0019 | the same libpthread-514.100.2 |
| 0023 | 0020 | we switch Fast Open off, they provide AES |
| 0024 | 0021, 0026 | mockfs builds |
| 0025 | 0021, 0022, 0029 | the RAM-disk root and the unauthenticated mount |
| 0026 | 0023 | SHA-256 |
| 0027 | 0024 | the 64-bit memory-device shortcut |
| 0029 | 0025 | AMFI without entitlements |
| 0033 | 0027 | MD5 |

Ours 0002, 0003, 0006, 0007, 0016, 0028, 0030, 0031 and 0034 have no counterpart: the diagnostics of clang 21 (0006 adds the IORPC field that the older `iig` of their runner never emits), the zone array, static executables, PAN, the keys of a resource root, and MS-DOS.
Two facts of theirs bear on questions of ours: their staging script states that Apple's `distribution-macOS/macos-135/release.json` pairs `libpthread-514.100.2` with `xnu-8796.141.3`, which settles the pairing with our tag for 0022 (whether iOS 16.6 ships that kext is still unread); and no patch of theirs installs a trust cache.

## 4. The userland recipe

Per [ADR 0003](../decisions/0003-target-appletv5-3-tvos-16.md) and the tvOS notes (`docs/tvos.md`, in DarwinTV), our target is the Apple TV HD, `AppleTV5,3` (A8, `j42dap`), tvOS 16.6 (20M73); the Apple TV 4K of 2017 is `AppleTV6,2` (`j105aap`, A10X).
This note follows the ADR.
Each step says what is iOS's, what carries over, and what changes for `j42dap`; a change marked "inferred" is reasoning from their diary, not something read in the tvOS image, which was not opened.

### 4.1 Inputs

- The iPhone X IPSW gives three images, named in `BuildManifest.plist`; the diary quotes `087-86698-044.dmg` (the OS root filesystem, 4,730,814,044 bytes), `087-86593-047.dmg` (Cryptex1, SystemOS, 2,743,074,716 bytes) and `087-86715-047.dmg` (AppOS, 10 MB), all raw APFS with LZBITMAP-compressed files.
- The tvOS IPSW lists `096-56462-077.dmg` (OS: one case-sensitive APFS volume of 6.1 GB, 5.7 GB used, 203,908 files), `096-56444-077.dmg` (RestoreRamDisk) and `096-56456-077.dmg` (116 MB, a second APFS restore image that `Restore.plist` lists under `SystemRestoreImageFileSystems`; role still to verify) ([our IPSW notes](../ipsw.md)).
- No SystemOS image is listed for tvOS, so where tvOS 16.6 keeps its dyld shared cache is the first thing to establish, before step 2 is run with three arguments.
- The diary shows what dyld prints when it searches: `dylib_cache: finding shared cache on system volume: ignition level = 1, search root fd = 4, subpath = System/Library/Caches/com.apple.dyld/`.

### 4.2 Build the HFS+ root: `tools/mkiosroot.sh`

```sh
tools/mkiosroot.sh OS.dmg SystemOS.dmg AppOS.dmg ios16-root.img 16G
```

- It needs Linux, root, `apfs-fuse`, `mkfs.hfsplus` and `rsync`; `SIZE` defaults to `16G`; it refuses to overwrite an existing output.
- It mounts the three images with `apfs-fuse` as root, through links named `*.dmg`, because apfs-fuse only parses a UDIF image whose file name ends in `.dmg`.
- It creates a case-sensitive, journaled HFS+ volume (`mkfs.hfsplus -s -J -v iOSRoot`), mounted with `-o loop,force`.
- It copies the OS volume to `/`, the SystemOS volume to `/private/preboot/Cryptexes/OS` and the AppOS volume to `/private/preboot/Cryptexes/App`, with `rsync -aH --numeric-ids`: owners, modes, symlinks and hard links are kept.
- It hard-links the shared cache of the SystemOS volume (`/private/preboot/Cryptexes/OS/System/Library/Caches/com.apple.dyld`, 44 files in the diary) into `/System/Library/Caches/com.apple.dyld/`, because dyld at `ignition_level=1` searches only there.
- It hard-links every cryptex file with no counterpart in the OS root (19 in the diary, `libobjc-trampolines.dylib` among them), copying the symlinks, which Linux `hfsplus` cannot hard-link.
- It creates the stores of logd: `/private/var/db/diagnostics` (272:272, 0751), `/private/var/db/uuidtext` and `/private/var/db/diagnostics/timesync` (272:272, 0755), each with a `.migrated` file (272:272, 0644).
- It creates `/private/var/keybags` (0700, root) and `systembag.kb` (0600, root), an XML plist whose only key is `KeyBagKeys`, with the data `U1dFRVQ=`.
- It unmounts, runs `fsck.hfsplus -f -y` (Linux decomposes some non-ASCII names differently from Apple) and `fsck.hfsplus -f -n`.
- For tvOS: the mechanism carries over; the arguments depend on 4.1, and the cache hard links depend on where the cache lives.
- Their layout also satisfies the rule our kernel applies to the shared cache (section 2): the cache sits on the same volume as `/`, which is the process's root (inferred from the guards, not tested).

### 4.3 Mount it: Linux only

```sh
sudo fsck.hfsplus -fy ios16-root.img
sudo mount -t hfsplus -o loop,force ios16-root.img /mnt/iosroot
```

- A journaled volume is mounted read-write by Linux only with `-o force`, and `fsck.hfsplus -fy` comes first after a pull from the phone, which was never cleanly unmounted.
- For tvOS: generic; the host has to be Linux, and nothing says a recent macOS offers `mkfs.hfsplus` or `apfs-fuse`.

### 4.4 Apply the bring-up changes: `tools/sweet-root-tweaks.py`

```sh
sudo python3 tools/sweet-root-tweaks.py /mnt/iosroot
sudo umount /mnt/iosroot
```

- The script is idempotent, runs as root, and hard-codes `BUILD = '20H392'`, `VERSION = '16.7.16'` and `MOBILE = 501`; the preferences it writes are binary plists, mobile 501:501, mode 0600, under `/private/var/mobile/Library/Preferences/`.

| Change | File | What it writes | Why, from the diary | For tvOS 16.6 |
|---|---|---|---|---|
| Panic keys | `/System/Library/xpc/launchd.plist` | renames `_PanicOnCrash` to `_PanicOnCrasX` in every job of `LaunchDaemons` | a crashing daemon must not panic the system; seven keys on iOS: containermanagerd, usermanagerd, lockdownd, remoted, trustd, remotepairingdeviced and, unconditionally, watchdogd | carries over; the count is to be read from the tvOS plist |
| Baseband | same file | deletes the jobs whose `Label` is `com.apple.CommCenter` | without a baseband CommCenter crash-loops and Setup blocks on its CoreTelephony call | carries over; the Pi has no baseband either, and the script removes nothing if the label is absent |
| Containers | `/private/var/containers/{Bundle,Data/System,Shared/SystemGroup,Temp}` | creates them 0755, owner 33 for `Bundle` and 0 for the others | on a real device they live on the data volume; containermanagerd answered NULL without them | carries over (inferred: same userland generation) |
| Activation | `Library/internal/data_ark.plist` in the container of `com.apple.mobileactivationd`, found by its metadata plist | `-ActivationState Activated`, `-BrickState False`, `-BuildVersion`, `-ProductVersion`, `-DataMigrationCompleted True`, `-PreSydroDataMigrationCompleted True` | seeds the state; "Activated" itself comes from the Hactivation branch of section 5 | carries over with `-BuildVersion 20M73`; the script warns and skips if tvOS has no such container |
| Audio | `Library/Audio/Plug-Ins/HAL/VirtualAudio.plugin` | moves it to `HAL.disabled` | mediaserverd faulted in it: no default virtual audio device without hardware | check that tvOS ships the plug-in |
| MediaToolbox | `System/Library/Frameworks/MediaToolbox.framework/*/SubServerConfiguration.plist` | `StartRecorderServer` false (XML plist, owner and mode kept) | a camera filter prewarm calls a NULL OpenGL function; mediaserverd crash-loops | check that tvOS has the file |
| Migration | `com.apple.migration.plist` | `LastSystemVersion` = the build; `DMUserDataDisposition` = {`SyntheticDidUpgrade` false, `buildVersion`} | DataMigration ran for more than an hour on every boot | carries over with `20M73` if tvOS has datamigrator |
| FrontBoard | `com.apple.springboard.plist` | `BKNoWatchdogs` true; `FBLaunchWatchdogExceptions` = {`com.apple.purplebuddy`: 100}; `MCForceShowCloudConfigurationUI` false | the scene-create watchdog killed Setup | tvOS runs HeadBoard and PineBoard instead of SpringBoard (tvOS notes (`docs/tvos.md`, in DarwinTV)); whether the keys apply is inferred |
| Setup | `com.apple.purplebuddy.plist` | `SetupDone` and `SetupFinishedAllSteps` true, `SetupVersion` 11, `daemonizeNeedsToRun` false | skips Setup | check whether tvOS 16.6 has Setup at all |
| Setup helpers | `com.apple.purplebuddy.notbackedup.plist` | seven `ShouldRun*MiniBuddy` keys and `SilentICDPUpgrade` false | goes with the skip | same |
| Cloud configuration | `com.apple.managedconfiguration.notbackedup.plist` | `LockdownActivationIndicatesCloudConfigurationAvailable` false | no cloud-configuration UI | check that tvOS reads it |

`tools/patch-launchd-plist.py IN.plist OUT.plist LABEL...` is the older tool: it renames the panic keys, and gives the listed jobs `StandardOutPath` and `StandardErrorPath` `/dev/console` with `OS_ACTIVITY_DT_MODE=YES` and `CFLOG_FORCE_STDERR=1` in their environment.
Do not use its console redirection for `backboardd` or `SpringBoard`: the diary shows that a job pointed at `/dev/console` then fails to launch (`posix_spawn ... error 0xd`, "Permission denied"), which they found with image v8 and undid by renaming the two keys to `...PatX`.
Since their 0048, those daemons keep `/dev/null` and the kernel copies what they write to the console instead.
Their lesson on editing the image: write through the mount, never patch file contents at a raw offset.

### 4.5 The device tree identity: `tools/remotezip.py` and `tools/mkadt.py`

```sh
python3 tools/remotezip.py IPSW_URL DeviceTree.d22ap.im4p research/ipsw-x/dt
ipsw img4 im4p extract research/ipsw-x/dt/Firmware/all_flash/DeviceTree.d22ap.im4p -o research/ipsw-x/d22ap.adt
python3 tools/mkadt.py shim/out/sweet.adt --highmem
```

- `remotezip.py URL` lists the members of a remote ZIP; `remotezip.py URL PATTERN OUTDIR` extracts those whose name contains `PATTERN`, by HTTP range requests through `curl`, resuming and checking the CRC-32.
- `mkadt.py OUT.adt [--dump] [--qemu] [--highmem]` builds the whole tree and reads `research/ipsw-x/d22ap.adt` (not in git) to copy the properties of `/product`, minus the placeholders iBoot fills and the node bookkeeping; without that file it warns and emits no `/product` node.
- For tvOS: the same with `Firmware/all_flash/DeviceTree.j42dap.im4p`, and we already extract from the local IPSW with `python -m tools.ipsw extract` ([our IPSW notes](../ipsw.md)).
- Our [open questions](../open-questions.md) (Q18) record that the `j42dap` file holds `target-type J42d`, `target-sub-type J42dAP`, `compatible` `J42dAP`, `AppleTV5,3`, `AppleARM`, and `model AppleTV5,3`, an empty `board-id` and `chip-id` (`0x34` and `0x7000` per `Restore.plist`), and no `/product`.
- So for tvOS the `/product` node has to be authored or left out; the three things their userland read from it and from the root are in section 5, and the rest has to be found with the IOKit trace of their 0049, as they did.
- What the device tree must contain is the subject of section 5.

### 4.6 Pack and boot: `tools/mkpayload.py` and the boot arguments

```sh
python3 tools/mkpayload.py xnu/out/kernel.development.sweet shim/out/sweet.adt shim/out/payload.bin \
    --cmdline 'debug=0xc serial=3 cpus=6 keepsyms=1 -enable_kprintf_spam -noprogress rd=ufsroot0 unentitled_ios_sim_launch=1 ignition_level=1 wdt_test=no_user_checkin ufsrw=1 rootrw=1 launchd_unsecure_cache=1 wdt=-1 sweetfb_noconsole=1 sweetfb_hz=30'
```

- The format is in section 2; `shim/build.sh` then packs the payload, an Android boot image step we do not need.
- The less obvious arguments, and what stays for us:

| Boot-arg | Their effect | Ours |
|---|---|---|
| `rd=ufsroot0 ufsrw=1 rootrw=1` | root on the `userdata` partition, writable | our root device; `rootrw=1` is their 0031 |
| `cpus=6` | starts six A55 cores | after our 0038 |
| `launchd_unsecure_cache=1` | `launchd_cache_loader` skips the signature check and AMFI ("Using unsecure cache"); the value is read with `strtoul` base 10 | carries over (inferred: same launchd generation) |
| `wdt=-1 wdt_test=no_user_checkin` | `watchdogd` exits instead of setting a PMU boot stage | with their 0040 and 0045, or the boot-arg alone |
| `unentitled_ios_sim_launch=1` | a `DEVELOPMENT` tunable that lets the macOS-platform kernel run iOS binaries | not needed: compiled out on the embedded platform |
| `ignition_level=1` | dyld runs only its dyld_cache stage and looks in `/System/Library/Caches/com.apple.dyld/` | depends on 4.1 |
| `sweetfb_noconsole=1`, `sweetfb_hz=30` | no kernel text over the GUI; 30 presents a second | with their 0046, 0056, 0067 |
| `sweethidtest=N`, `sweetiolog`, `sweetscan`, `sweetsample`, `sweetnull` | a fake Home press every N seconds; the IOKit trace; heap strings on crash; the stack sampler; the `/dev/null` tee | with the patches that read them |

### 4.7 The two remaining tools

- `tools/unpack_bootv2.py boot.img OUTDIR` splits an Android boot image of header version 0 to 2 into `kernel`, `ramdisk`, `second`, `recovery_dtbo`, `dtb` and a `header.txt`; the shim needs the stock DTB of the phone.
  It is Android-only: the Pi 5 firmware hands us its own device tree, and it has no use for us.
- `tools/mkinit.py OBJECT OUT [ENTITLEMENTS.plist]` wraps one position-independent object (`clang -target arm64-apple-ios16.0 -c tools/sweet-init.S`) into a static arm64 Mach-O: `__PAGEZERO`, `__TEXT` at `0x100000000`, `__LINKEDIT` with an ad-hoc SHA-256 code directory over 4 KiB pages, `LC_UNIXTHREAD`, and an optional XML entitlements blob in special slot 5.
  It is how they tested AMFI with entitlements (their 0035) under QEMU before any Apple binary ran; it applies to us as it is.

### 4.8 Not established

- Whether tvOS 16.6 has cryptexes at all, where its shared cache is, and whether its `launchd.plist` carries the labels, the panic keys and the daemons the tweaks name.
- Whether `MobileGestalt` of tvOS takes the Hactivation branch from the same `/chosen` properties; whether tvOS has a Setup app; whether HeadBoard reads the `BKNoWatchdogs` keys.

A rule before that one: `AGENTS.md` forbids activation circumvention.
What ios-sweet calls its Hactivation, a device marked activated on its own with no Apple server involved, is written here as what they do; it is not ported.
If tvOS on the Pi stops at its setup for want of activation, the question goes to the author with what the logs say (Q40 of `../open-questions.md`).
- Whether the bench Mac can build the HFS+ image at all; their pipeline is Linux.

## 5. The ADT their userland needs

`tools/mkadt.py` writes one flat device tree; the shim never touches it.
"Read by" names the consumer as the diary established it; "since" is the patch or boot that made the property necessary, or "ADT" when it was added to the generator alone.

| Node | Property and value | Read by | Since |
|---|---|---|---|
| root | `compatible` = `D22AP`, `iPhone10,3`, `xiaomi,sweet`, `qcom,sm7150`, `AppleARM` | `hw.target` is the first string (MobileGestalt); the platform expert matches `xiaomi,sweet` with `IONameMatch` | their 0016, 0059 |
| root | `model` = `iPhone10,3`; `target-type` = `D22`; `target-sub-type` = `D22AP`; `manufacturer` = `Apple Inc.` | `hw.machine` and `hw.product` | their 0059 |
| `/chosen` | `dram-base`, `dram-size` (`--highmem`: `0x100000000`, `0xfcc00000`) | the kernel's RAM; `mkpayload.py` reads them for `phys_base` and `mem_size` | their 0034 |
| `/chosen` | `random-seed` (64 bytes) | the early DRBG: the bootloader seed is required | their 0014 |
| `/chosen` | `debug-enabled` = 1; `firmware-version` and `system-firmware-version` = `sweet-shim` | the kernel | ADT |
| `/chosen` | `embedded-panic-log-size` = `0x100000`, with `/pram` `reg` above `dram-size` | `check_for_panic_log()`: without it `gPanicBase` stays 0 and the kernel hangs after "kdp_core zlib memory" | ADT |
| `/chosen` | `boot-manifest-hash` = SHA-384 of a fixed string | `/sbin/mount -P 1` exits 66 without it, and launchd panics | kernel at their 0035 |
| `/chosen` | `crypto-hash-method` = `sha2-384` | cryptexd (libimg4) aborts "failed to get crypto algorithm" | kernel at their 0042 |
| `/chosen` | `display-scale` = 3 | MobileGestalt's main-screen scale; at 0 SpringBoard rejects its display mode | kernel at their 0053 |
| `/chosen` | `unique-chip-id` = `0x5357454554000001`, `chip-id` = `0x8015` | `IOPlatformUUID`; without it no ByHost preference, and DataMigration never records completion | kernel at their 0056 |
| `/chosen` | `certificate-production-status` 0, `effective-production-status-ap` 0, `certificate-security-mode` 1, `effective-security-mode-sep` 1 | MobileGestalt; mobileactivationd takes its "Hactivation" branch | kernel at their 0069 |
| `/chosen/asmb` | `lp-sip0` = `0x6f`, `lp-sip1` = 1 | SIP local policy, relaxed; let dyld map the shared cache | kernel at their 0031; not needed on ours (inferred) |
| `/chosen/memory-map` | `RAMDisk` = `<phys, size>` (added by `mkpayload.py --ramdisk`) | `IOFindBSDRoot`, with `rd=md0` | their 0021 |
| `/defaults` | the node must exist; `no-effaceable-storage` = 1 | `pmap` asserts after it looks for `/defaults`; keybagd then reads `systembag.kb` as a plain plist | ADT; their 0038 |
| `/cpus/cpuN` | `device_type` `cpu`; `compatible` `qcom,kryo470`, `ARM,v8`; `reg` = the MPIDR; `cpu-id`, `cluster-id`, `cluster-type` 0, `die-cluster-id`, `cluster-core-id`, `l2-cache-id`, `l3-cache-id`; `state`; `timebase-frequency` and five more frequencies | `ml_parse_cpu_topology`; the `IOCPU` driver matches `qcom,kryo470` | their 0018, 0065, 0078 |
| `/arm-io` | `device_type` `sweet-io`; `compatible` `sweet-io`, `arm-io`; `ranges` with parent address `0x01000000` | the parent address must not be 0, or `serial_init` gives up; 0046 publishes the children as nubs | ADT; their 0046 |
| `/arm-io/gic` | `compatible` `arm,gic-v3`; `interrupt-controller`; `virtual-timer-intid` 19 (27 under QEMU) | the GIC init of their 0004 and 0017 | their 0017 |
| `/arm-io/wdt` | `no-pmu` = 1 | `watchdogd`: no PMU boot stage to set | ADT; their 0040, 0045 |
| `/arm-io/disp0` | `device_type` `display-subsystem`; `compatible` `sweet,display`; `canvas-width` 1125, `canvas-height` 2436 | IOMobileFramebuffer.framework counts the `display-subsystem` children of `/arm-io` and reads the canvas; `AppleCLCD` matches `sweet,display` | their 0046, 0061 |
| `/sweet-fbcon` | `reg`, `width`, `height`, `stride` | the framebuffer console | their 0003 |
| `/sweet-ufs` | `compatible` `qcom,ufshc`; `reg` (phone only) | the UFS driver | their 0028 |
| `/buttons` | `button-names` `volup`, `voldown`, `hold`; `home-button-type` 2; `opposed-power-vol-buttons` 1 | MobileGestalt's HomeButtonType (2: no Home button) | their 0059 |
| `/pram` | `reg` = the panic log region | the kernel maps it and never allocates in it | ADT |
| `/product` | every property of the real D22AP tree | MobileGestalt: product type, device class, artwork | their 0059 |

For tvOS the identity rows change and the rest is ours to write for the Pi 5: `compatible` starts with `J42dAP`, `AppleTV5,3`, then our match string and `AppleARM`; `model` `AppleTV5,3`; `target-type` `J42d`; `target-sub-type` `J42dAP`; `chip-id` `0x7000` per Q18; no `home-button-type` to pretend; a `display-subsystem` child whose canvas is a size tvOS lays out on, 1920x1080 for the Apple TV HD (tvOS notes (`docs/tvos.md`, in DarwinTV)).
The panel geometry itself comes from `boot_args` (`PE_current_console()` in their 0046), not from the tree.

## 6. The diary, distilled

`S/NOTES.md` is 181 KB in 433 lines, newest first; the entries below are in chronological order, with the section or date they come from.
**Open** marks a wall we have not met yet.

1. 2026-10-14, "first XNU boot attempt": the screen stayed red; kprintf is a no-op before `STARTUP_SUB_KPRINTF`.
   Fix: their 0010, screen markers before the console. Not ours: we have the UART.
2. "Patch 0012 screen legend": `arm_vm_physmap_slide` overran `physmap_end`; fix, their 0011.
   Ours boots without it; take it before the RAM window moves (inferred).
3. Same section: the console vanished with the bootstrap TTBR0; fix, their 0012.
4. Same section: `pmap` asserts on a missing `/defaults`; fix, an empty node in the tree.
5. Same section, 2026-10-15: `read_random` jumped to 0 (`prng_funcs` never registered); fix, their 0014. **Open**: our 0020 is the stop-gap, 0036 the plan.
6. Same section: the allocator RNG faulted on a NULL `g_crypto_funcs`; fix, their 0013.
7. "Earlier active handoff snapshot": `image4 interface not available` in the trust-cache start-up; fix, their 0015.
8. Same section: "Unable to find driver for this platform"; fix, their 0016, the built-in expert.
9. Same section: QEMU wires the virtual timer to INTID 27, the phone to 19; fix, their 0017.
10. Same section: the kernel waited in `ml_wait_max_cpus`; fix, their 0018, a boot-CPU driver. **Open**: ours 0019 announces `cpus=1` only.
11. Same section: "pthread kernel extension not loaded"; fix, their 0019, Apple's libpthread in the kernel.
12. Same section: a fault in `aes_encrypt_key128` from `tcp_init`; fix, their 0020. **Open**: we switched Fast Open off instead (ours 0023).
13. Same section: mockfs, SHA-256, the virtual memory device (their 0021 to 0024), AMFI without entitlements (0025); 2026-10-15 17:16 UTC, PID 1 on the phone.
14. Same section, 17:49 UTC: PID 1 died of a SIGBUS on the phone, not under QEMU; cause, `sp` at argc is not 16-byte aligned and the EL0 alignment check raises `EXC_ARM_SP_ALIGN`; fix, `tools/sweet-init.S` aligns `sp` at entry.
   **This is our [Q36](../open-questions.md)** (process 1, exit reason namespace 2, subcode `0xa`): inferred, to be checked in `tools/init/dtv_start.S`.
15. Same section: HFS+ in the kernel (their 0026), MD5 (0027); 18:22 UTC, an HFS+ root to PID 1.
16. Same section: the shared cache is 3.10 GiB in 44 files and fastboot accepts 768 MiB, so a storage driver; their 0028 (UFS), 0029 (unsealed root), 0030, 0031 (read-write root). **Open**: 0029 for any root of ours that is not the RAM disk.
17. 2026-10-15: Apple's launchd killed, `EXEC_EXIT_REASON_WRONG_PLATFORM`; fix, `unentitled_ios_sim_launch=1`. Not ours: the embedded platform.
18. Same day: dyld's libignition failed at every level; fix, `ignition_level=1` and the cache hard-linked into `/System/Library/Caches/com.apple.dyld/` (image v2). **Open**: the tvOS cache location.
19. Same day, 0031: the shared cache refused as "not in trust cache" and "not SIP-protected"; fix, `/chosen/asmb` (image and kernel 0032). **Open**, and read first: both guards are compiled out on our kernel (section 2).
20. Same day: `SHA1Init` faulted on `lo0`; fix, their 0032 and 0033. **Open**: our 0039.
21. Same day, 0035: entitlements and platform binaries; the lesson that attaching entitlements in `adjustContextWithoutMonitor` breaks 4 KiB-page signatures on a 16 KiB kernel. **Open**.
22. Same day, 0036: launchd refused its boot tasks ("not a platform binary"): `csops` needs `CS_SIGNED`; fix, their 0036. **Open**.
23. Same day: `/sbin/mount -P 1` needs `/chosen/boot-manifest-hash`; fix in the tree. **Open**.
24. Same day, 0037: `mount` failed on `bindfs`; fix in the configuration. Not ours: we have `BINDFS`.
25. Same day, 0038: keybagd's "FATAL KEYBAG ERROR" and a reboot with no restart path; fix, their 0038, `/defaults/no-effaceable-storage` and `systembag.kb`. **Open**.
26. Same day, 0039: `launchd_cache_loader` wrote a 2.7 GB core; fix, cores off. Not ours: `SECURE_KERNEL`.
27. Same day: `launchd_cache_loader` aborts, "Unable to find AMFI"; fix, `launchd_unsecure_cache=1`. **Open**: they never wrote the real AMFI user client (selector 6 trusts a cdhash).
28. Same day, 0040: `watchdogd` exits when no `IOWatchdog` service exists, and its panic key stops the system; fix, their 0040. **Open**.
29. Same day, 0041 to 0043: HFS corrupted by panics on a non-journaled volume, so a journal; "Too many corpses" and no crash report, so their 0043. **Open**: 0043 is our only way to see a daemon die on the bench.
30. 2026-10-16, 0043 and 0044: cryptexd aborted on the crypto algorithm (`/chosen/crypto-hash-method`); `watchdogd` crashed on its PMU step (`/arm-io/wdt` `no-pmu`, `-wdt_no_pmu` ignored on customer builds, then their 0045). **Open**.
31. Same day, 0044: CommCenter and identityservicesd died in `imp_implementationWithBlock`: `libobjc-trampolines.dylib` exists only in a cryptex, which dyld does not search at `ignition_level=1`, and nineteen cryptex files had no root counterpart.
   Fix, the hard links of `mkiosroot.sh` (image v6). **Open**: the tvOS image needs the same audit.
32. Same day, 0045: logd's "Failed to migrate directory"; fix, the three stores of `mkiosroot.sh` (image v7).
33. 2026-10-17, 0046: the display wall. backboardd aborted in `StartWindowServer` and SpringBoard in `FBSDisplayMonitor` with no display; CoreAnimation only detects an `IOMobileFramebuffer` service.
   Fix, their 0046 (IOSurface and `AppleCLCD`) and the CPU renderer. **Open**: our planned 0046.
34. Same day, image v8: daemon logs pointed at `/dev/console` stopped backboardd from launching; fix, the keys renamed, then their 0048. **Open**, and a trap for our root recipe.
35. Same day, 0049 and 0050: launchd denied mach lookups with "error = 159: Sandbox restriction" and tccd died of "profile not found"; fix, their 0050, a permissive "Sandbox" policy. **Open**.
36. Same day, 0051 and v9: backboardd's `NSException` came from a NULL container path, `/private/var/containers` was absent; fix, the directories. **Open**.
37. Same day, 0052: HFS has no `RENAME_SWAP`, so Foundation's atomic writes failed; fix, `exchangedata` as the fallback. **Open**, with their 0026.
38. Same day, 0053: SpringBoard rejected "360x800 pt" (scale 0); fix, `/chosen/display-scale` = 3.
39. Same day, 0055: unsupported AppleKeyStore selectors 101, 93 and 34, and 35 asked by a dozen daemons; fix, 35 as 17 and 101 as success. **Open**.
40. Same day: DataMigration ran for an hour on every boot. `LastSystemVersion` in `com.apple.DataMigration.plist` (v10), then a ByHost file (v11) did nothing; the cause was no `IOPlatformUUID`, so no ByHost preference at all.
   Fix, `/chosen/unique-chip-id` and `chip-id`, then `LastSystemVersion` in the plain `com.apple.migration.plist` (v12). **Open**.
41. Same day: mediaserverd faulted in `VirtualAudio.plugin`; fix, the plug-in moved (v12). **Open**.
42. Same day, 0056: backboardd presented at 58 Hz and the full-frame copy starved the single CPU; fix, a present at `sweetfb_hz`. **Open**, with 0046.
43. Same day, 0057: installcoordinationd's "Failed to create data directory"; ACL-only containers and `config_ext_resolver` asking a resolver iOS does not run. Not ours: the option is absent.
44. 2026-10-17: first iOS pixels at 15:33 UTC (the data-migration screen drawn by backboardd through their 0046), Setup's "Hello" at 21:30 UTC.
45. 2026-10-18, 0058: no HID service, so backboardd's event system had nothing to open; fix, Apple's IOHIDFamily user client over their own services. **Open**: our planned 0047.
46. Same day, 0059: the device thought it was an iPod with a Home button; fix, the identity of section 5 and a reflash to clear MobileGestalt's cache. **Open**.
47. Same day, 0060 and 0062: the touch controller stayed dark until an RPMh vote powered its rail; the battery icon was empty until `IOPMPowerSource`. Not ours.
48. Same day, v13: Setup killed by the scene-create watchdog while blocked on CommCenter; fix, the jobs removed and `BKNoWatchdogs`. **Open**.
49. Same day, 0061: UIKit has no status bar for 360x800 points; fix, present the iPhone X panel. **Open**: the same trick with a tvOS size.
50. Same day, 0064: SpringBoard "Failed to create work interval"; fix, `PRIV_WORK_INTERVAL` granted. **Open**.
51. Same day, 0065: a minute of input latency on one core; fix, SMP through PSCI. **Open**: ours 0038, and [Q13](../open-questions.md) on whether the Pi 5 firmware answers `CPU_ON`.
52. Same day, 0067 to 0069: text over the GUI; a backboardd crash on a surface looked up twice; a log flush every second; three small fixes. **Open**, with 0046.
53. 2026-10-18 15:30 local: the home screen, on image v14 (Setup skipped, the data ark seeded, `StartRecorderServer` off) with the Hactivation branch chosen by the tree.
54. Same day, 0070: SpringBoard killed by SIGSYS in `pid_hibernate` when an app left the foreground. Not ours: the syscall exists.
55. Same day, 0071: no way to leave an app; fix, the edge flag on touches. Not ours.
56. Same day, 0072 to 0077: USB device mode, then CDC-ECM networking and a live log over it. Not ours; the serial line and the Ethernet stand in.
57. Same day, 0078: the two A76 cores joined as one homogeneous cluster of eight. **Open**: four cores here.
58. End of 2026-10-18: open on their side too. configd ignores the USB interface (no `IONetworkInterface`); Settings traps on a nil `URL.volumeTotalCapacity`; Phone, Photos and Messages show black; no Wi-Fi, Bluetooth, audio, camera or GPU; four minutes on the Apple logo.

## 7. Their tooling worth copying

- `tools/validate-repo.py`: patch numbering contiguous from 0001, no empty patch, diff markers present, every `tools/*.py` through `py_compile`, every script through `bash -n`. A `make check` step for us (`scripts/check.sh`).
- `tools/qemu-sweet.py` and `S/docs/QEMU_TESTING.md`: the host's copy of `loader.c`, `-M virt,gic-version=3 -cpu cortex-a76`, outputs `fb.png`, `fb.txt`, `regs.txt`, `qemu.log` and `result.json`; `--fail-on-panic` returns 2 on a visible panic and 3 on a blank screen.
  We have `make qemu` and a serial console; what to take is the exit-code contract and the QMP trick that dumps the whole message buffer (`llvm-nm KERNEL` for `_msgbufp`, then QEMU's `memsave`).
- `tools/xnu-cc.py`: re-runs the compile commands of a CI log for one file, on Linux with Apple's clang; `tools/check-exports.py` replays XNU's export check offline against `nm -gj` of the linked kernel.
- `tools/sweet-crash.py CACHE ROOT [REPORT]`: symbolicates `CRASH` lines, shared-cache addresses unslid and resolved with `ipsw dyld a2s`, main-binary ones as offsets from the Mach-O header.
- `tools/sweet-log-pull.sh` and `sweet-log.py`: read the 4 MiB console ring from the end of the partition through a recovery's `adb`. Not needed with a serial line; the ring idea is in `site/porting.html` with its variants (USB, QR codes).
- `tools/mkinit.py` and `sweet-init.S`: a signed static test executable with optional entitlements (section 4).
- `tools/remotezip.py`: range extraction from a remote IPSW, which our `tools/ipsw` lists as a future feature ([our IPSW notes](../ipsw.md)).
- `tools/sparsediff.py OLD NEW OUT.simg`: an Android sparse image of the blocks that differ, so that a 12 GB root is reflashed in seconds.
- `site/porting.html`: eight milestones (run your own code; a picture and a log; describe the hardware; the cores; storage and the system; the lock screen; touch and buttons; everything else), a table of what a symptom points to, and where each piece lives in the three projects.
  It counts, for the Pixel 6a port, "about 66" of the 81 patches as phone-independent, "about 10" as new addresses and "5" as Qualcomm drivers.
- `site/how-it-works.html`, `site/compatibility.html` and `site/future.html`: the boot chains, what is faked, which chip family to start from, and what nobody has solved (complete Metal, Bluetooth, calls, Apple services).
- `S/AGENTS.md` and the diary's method: a handoff that records every boot, the CI run IDs and the exact result, and "distinguish observations from guesses".

Sibling projects, as `site/projects.html` and `site/llms.txt` list them:

| Project | Device and system | Source |
|---|---|---|
| HackiOS (OOSEX GANG) | POCO X5 Pro 5G (Snapdragon 778G), iOS 16.5, through a Mu-Silicium UEFI and an EFI loader; GPU through Mesa freedreno, Wi-Fi, sound, camera | <https://github.com/oosexgang/hackios-xnu-kernel>, <https://github.com/oosexgang/hackios-xnu-userland> |
| ios-sweet (dipa-studio) | Redmi Note 10 Pro (Snapdragon 732G), iOS 16.7.16 | <https://github.com/dipa-studio/ios-sweet> |
| UniXNU | Xiaomi Pad 6S Pro (Snapdragon 8 Gen 2), iPadOS 17; 4 KiB pages, a native Adreno 740 driver, Metal through Vulkan | <https://github.com/UniXNU/UniXNU>, <https://github.com/UniXNU/UniXNU-sheng>, <https://unixnu.com> |
| Redmi Note 12 4G | Snapdragon 685, on ios-sweet with HackiOS glue: GPU through Mesa, Wi-Fi, sound, charging | <https://github.com/MakrSas/ios-topaz> |
| LG V60 ThinQ 5G | Snapdragon 865, on ios-sweet | <https://github.com/ch1tmdgus/ios-v60> |
| Google Pixel (2016) | Snapdragon 821, iPhone 8 firmware, Mesa on the Adreno 530, Wi-Fi, battery | <https://github.com/joranv1/ios-sailfish> |
| Google Pixel 4 | Snapdragon 855, Metal through Mesa's Vulkan driver, Wi-Fi | <https://github.com/NWylynko/ios-flame> |
| Google Pixel 6a (PixeliOS) | Tensor G1, on ios-sweet | <https://github.com/PixOS-Project/pixelios-kernel> |
| POCO M8 5G | Snapdragon 6 Gen 3, on the Redmi Note 12 port | <https://github.com/mkukarin01/ios-topaz-experiments/tree/kunzite> |
| Samsung Galaxy S7 (SM-G930F) | Exynos 8890, through a Galaxy A5 2016 fork | <https://github.com/wardevsa/ios-a5xelte/tree/herolte> |
| Community | r/hackios | <https://www.reddit.com/r/hackios/> |

## 8. What we take, in order

1. The stack-pointer alignment of `tools/sweet-init.S`: our Q36 has the same symptom, a SIGBUS on the board and not under QEMU, and the fix is one instruction in our init (inferred; the bench decides).
2. Their 0014, after reading 0013: our 0020 holds for one CPU, 0036 was already planned, and the PRNG comes before the cores.
3. Their 0026 with `0026-stage-hfs.sh`, then 0029, 0031 and 0052: tvOS needs owners, modes, links and atomic writes that mockfs and FAT cannot hold.
4. Their 0035 and 0036: entitlements read from the signature and `CS_SIGNED`; launchd refuses its boot tasks without them, and `mkinit.py` tests both under QEMU.
5. Their 0020, 0032 and 0033: AES, SHA-1, SHA-384 and SHA-512; `g_crypto_funcs` is still NULL on ours, and their kernel died in `tcp_init` and on `lo0`.
6. Their 0038, 0040 and 0045: AppleKeyStore and IOWatchdog stand-ins; keybagd and watchdogd are boot daemons with a panic key, and each stand-in logs what the userland asks for next.
7. Their 0050 and 0064: the permissive "Sandbox" policy and `PRIV_WORK_INTERVAL`; without the policy launchd denies its mach lookups, and UIKit dies at its first work interval.
8. Their 0043, 0044 and 0066, then 0048, 0049, 0051 and 0053: crash reports with a reason, then the three tracers; the serial line is our only channel on the bench, and these found every later wall.
9. Their 0046 with 0056, 0067 and 0068, and 0059 and 0061 rewritten for `AppleTV5,3`: backboardd starts no window server without an `IOMobileFramebuffer` service and an identity its UI knows.
10. Their 0058 with services for the Siri Remote, then 0065 and 0078 on our 0038 for four cores and the GIC-400: input and the cores, once the rest boots on one.

## 9. Sources

Read in the local clone, `make refs` (`third_party/refs/dipa-studio_ios-sweet/`, ignored by git), at `45263bee51df4a0f55cdf9c649af886399488ddb`:

- `README.md`, `AGENTS.md`, `LICENSE`, `NOTES.md` (all 433 lines), `xnu/README.md`.
- `xnu/patches/`: the head and the file list of the 81 patches; the first 150 lines of 0046, 0058, 0060, 0062 and 0073; the whole of the three staging scripts and of the small patches quoted.
- `tools/`: `mkiosroot.sh`, `sweet-root-tweaks.py`, `patch-launchd-plist.py`, `mkadt.py`, `adt.py`, `mkpayload.py`, `mkinit.py`, `sweet-init.S`, `unpack_bootv2.py`, `remotezip.py`, `validate-repo.py`, `sparsediff.py`, `check-exports.py`, `sweet-crash.py`, `sweet-log-pull.sh`, `sweet-log.py`, `sweet-usbnet.sh`; the head of `xnu-cc.py` and `qemu-sweet.py`.
- `shim/`: `loader.c`, `loader.h`, `start.S`, `shim.c`, `fdt.c`, `build.sh`, `shim.ld`, the head of `mmu.c` and `ufs.c`.
- `.github/workflows/xnu.yml`, `docs/QEMU_TESTING.md`, `site/llms.txt`, `site/porting.html`, `site/projects.html`, `site/how-it-works.html`.

Read on our side:

- [The patch plan](../patches.md), [how we build](../building-xnu.md), [the boot contract](2026-12-05-xnu-8796-boot-contract.md), [ADR 0003](../decisions/0003-target-appletv5-3-tvos-16.md), the tvOS notes (`docs/tvos.md`, in DarwinTV), [the IPSW notes](../ipsw.md), [the open questions](../open-questions.md), [the survey of 2026-12-06](2026-12-06-comparable-projects.md).
- `scripts/build-xnu.sh`, `scripts/check.sh`, `tools/payload/`, `tools/ipsw/`, `tools/rootfs/README.md`.
- Our patched tree `third_party/xnu/`: `bsd/kern/kern_exec.c`, `bsd/kern/mach_loader.c`, `bsd/kern/kern_core.c`, `bsd/vm/vm_unix.c`, `config/MASTER.arm64.bcm2712`, and the generated makefiles under `BUILD/obj/RELEASE_ARM64_BCM2712/`.

Upstream: <https://github.com/dipa-studio/ios-sweet> (MIT), <https://github.com/blacktop/darwin-xnu-build> (MIT), <https://hackiosx.dev>.
