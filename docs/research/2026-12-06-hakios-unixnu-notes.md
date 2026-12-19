---
title: HakiOS, UniXNU and Inokinoki, what the three reference projects contain and under which licence
date: 2026-12-06
kind: research
sources: local clones under third_party/refs (make refs), read at four commits (HakiOS e72c3ed of 2026-12-03, UniXNU f383c9f of 2026-12-04, its Pi 4 port a2b10aa of 2026-11-12, Inokinoki 5f9dede of 2026-11-16)
confidence: A for every quoted path, name, command and licence text, read in the clones at those commits; lines marked "inferred" are deductions; nothing was built, run or fetched, and the submodules of the two UniXNU clones are empty in them
---

<!-- REUSE-IgnoreStart (the licence lines quoted below are other files') -->

# HakiOS, UniXNU and Inokinoki: notes for the tvOS port

What three reference projects contain, how each one gets a userland to run, and under which licence each part may be reused.
It completes [the survey of 2026-12-06](2026-12-06-comparable-projects.md), which read their READMEs, with a reading of the clones.
Reuse is governed by [ADR 0001](../decisions/0001-fresh-repo.md) and by [ADR 0010](../decisions/0010-port-from-the-ecosystem.md), which supersedes its point 4.
The state of our port is taken from [docs/patches.md](../patches.md) and [docs/facts.md](../facts.md); the clones are under `third_party/refs/`, ignored by git (`make refs`), and their files are cited by path, since no link reaches them.

## Summary

HakiOS is a kernel tree laid out as Linux's, on `xnu-12377.121.6`, that runs Apple's Darwin 26 and 27 user space on Qualcomm phones with stand-ins for Apple's closed kernel extensions.
Its tools, tests, device packages, `bench`, build configurations, documentation and Metal plug-in are MIT; its kernel overlay and patches, loader, userland, APFS, crypto provider and AMFI stand-in are APSL-2.0.
UniXNU boots Apple's iOS and macOS as Apple ships them, kernel extensions and trust caches included, through a UEFI loader, with one repository per device; its licence is BSD-2-Clause-Patent, plus one GPL directory we do not need.
The Pi 4 port of UniXNU is six files and an empty submodule: a GIC-400, PSCI, a 54 MHz timebase, GICv2 on, PAN off, the architectural timer on; BSD-2-Clause-Patent.
Inokinoki's `xnu-bcm2711-hackintosh` is 50 patches on our own tag, `xnu-8796.141.3`, that take a Pi 4 kernel to a userland built from sources, under QEMU, with a GIC-400 `IOInterruptController`; Apache-2.0.
Of the three kernel sides, only Inokinoki's is under a licence ADR 0010 names: HakiOS's kernel work is APSL-2.0, and UniXNU's is BSD-2-Clause-Patent.
HakiOS has no GICv2 driver and UniXNU's own `ArmCpu` targets GICv3, so the GIC-400 driver that can be read in these clones is Inokinoki's patch 0040.
What HakiOS and UniXNU have and we lack is a way to run Apple's userland with entitlements: UniXNU prelinks Apple's own kernel extensions and trust cache, HakiOS answers for them.

## Licences, exactly

### HakiOS (`oosexgang/hakios-xnu-kernel`, branch `common`, `e72c3ed`)

There is no `LICENSE` file at the root; the licence is stated in three places, which agree.

- `LICENSES/preferred/MIT` (30 lines): a file with a `Valid-License-Identifier: MIT` header, an usage guide and the licence text; the text is the MIT licence, with "Copyright (c) 2026 the hakios-arm64e-renoir contributors".
- `LICENSES/other/APSL-2.0` (376 lines): the Apple Public Source License 2.0, with an usage guide that names what it covers.
- `README.md`, section "Licence": "Our work is MIT (`LICENSES/preferred/MIT`); what extends Apple's kernel and what came from HakiOS is APSL 2.0 (`LICENSES/other/APSL-2.0`)."

`NOTICE.md` (71 lines), section "Our work", gives the list.

- Under APSL-2.0: `kernel/overlay/`, `kernel/patches/`, and the parts of the kernel's tree kept at the top (`arch/arm64/kernel/`, `arch/arm64/include/`, `arch/arm64/configs/xnu/`, `crypto/`, `fs/`, `security/`; `kernel/lib.sh` lists them), because they "modify and extend Apple's xnu" and "are distributed under the same licence".
- Under APSL-2.0: `userland/`, and `arch/arm64/boot/` and `kernel/deps/`, "which were HakiOS's `xnuloader/` and `xnu-deps/`".
- `components/`: "each file keeps the licence of where it came from": what came from `userland/` and `darwin/` keeps APSL-2.0; `components/metal/plugin/` (hakios-metal) and the files with an `SPDX-License-Identifier` say their own.
- Under MIT: `tools/`, `workbench/`, `arch/arm64/boot/dts/`, `bench`, `build.config.*` and "the documentation written for it".

`NOTICE.md` also records what keeps another licence or is not in the tree.

- `fs/apfs/libdeflate/` is libdeflate, MIT (Eric Biggers; Google LLC); `fs/apfs/libzbitmap/` is libzbitmap, "GPL-2.0+ OR MIT, taken under MIT" (Corellium LLC).
- The drivers "are written for xnu, not copied" from the Linux drivers they follow; `kernel/lx/build.sh` fetches Linux's ath11k (BSD-3-Clause-Clear) and FreeBSD's LinuxKPI headers (BSD-2-Clause), which are not in the repository.
- Findings of another port (`frxncyyy/ios-denniz`, kernel pieces under APSL-2.0) are credited "where it is used", thirteen more were taken "as ideas only", and firmware and binaries of others are never repository content (`tools/check-publishable.sh`).

Three more licence files sit inside the tree, and the SPDX headers agree with them.

- `userland/LICENSE`: APSL 2.0 (367 lines).
- `components/metal/plugin/LICENSE`: MIT, "Copyright (c) 2025-2026 the HakiOS authors"; its `NOTICE` says the Adreno numbers were taken from Mesa (MIT); `fs/apfs/libdeflate/COPYING` is MIT (Eric Biggers 2016, Google LLC 2024).
- 147 files under `components/metal/` carry `SPDX-License-Identifier: MIT`; `libzbitmap.{c,h}` in `fs/apfs/libzbitmap/` and `kernel/deps/build/lzbitmap/` carry `GPL-2.0+ OR MIT`; no file of the kernel parts or of `userland/` carries a header, so their APSL-2.0 rests on `NOTICE.md` and the README.

Two parts are excluded from our repository by a hard rule, whatever their licence: `tools/sapd/` and `components/apple-id/src/inject_mescal.m`.
`tools/sapd/README.md` says it makes the `X-Apple-ActionSignature` header with Apple's own CoreFP under emulation, so that "this phone can make one that Apple accepts".
That is a program whose purpose is to impersonate an Apple device to Apple's servers, which `AGENTS.md` forbids; the SpringBoard activation hook of `darwin/userland` (`darwin26-boot.md`, item 9) falls under the same rule, "No activation/DRM circumvention".

**Conclusion: `may copy with attribution`, in two licences.**
The MIT part is the tooling, and ADR 0010 covers it.
The APSL-2.0 part is the kernel work, the loader and the userland; our own series carries that licence too, but ADR 0010 names only MIT and Apache-2.0: admitting an APSL-2.0 source is its decision to take.

### UniXNU (`UniXNU/UniXNU`, `f383c9f`)

- `LICENSE` (51 lines), at the root: "Copyright (c) 2026, UniXNU contributors. All rights reserved." and `SPDX-License-Identifier: BSD-2-Clause-Patent`; the text is BSD-2-Clause-Patent (two conditions, a patent grant, a disclaimer).
- `README.md`, section "License": "BSD-2-Clause-Patent.", followed by a link to its `LICENSE`.
- `CONTRIBUTING.md`: "Contributions are licensed under BSD-2-Clause-Patent. The `LICENSE` file in each directory applies to that directory."
- `package/LICENSE`: byte-identical to the root's.
- `package/UniXNUPkg/Driver/UniXNURamDiskDxe/LICENSE` (36 lines): the BSD-2-Clause text with twelve copyright lines (Andrei Warkentin, Apple Inc., ARM Limited, Bingxing Wang, DuoWoA authors, Intel Corporation, Linaro Limited, Microsoft Corporation, Samuel Tulach, The Android Open Source Project, The Linux Foundation, Travis Geiselbrecht); its source says `SPDX-License-Identifier: BSD-2-Clause`.
- `scripts/appsync/LICENSE` (30 lines): "The Objective-C AppSync adaptation in this directory is licensed under GPL-3.0-or-later. The Python build tools use the repository's BSD-2-Clause-Patent license."; `scripts/appsync/ldid-library.cpp` says `AGPL-3.0-or-later`.
- An `SPDX-License-Identifier: BSD-2-Clause-Patent` line stands in 54 files (`LICENSE`, 41 under `package/`, 10 under `scripts/`, 2 under `patches/`); `MIT` in 11 (five scripts, a test, and lines the Mesa and boot-progress patches add); `Apache-2.0 WITH LLVM-exception` in one; `GPL-2.0-only` in two.
- The XNU patches (`patches/xnu/`, `patches/xnu-12377/`, `profiles/`) carry no licence line of their own: they are contributions under the root licence, and the XNU files they change stay under Apple's licence (inferred).
- `drivers/` and `kits/` are 20 submodules of separate repositories (`UniXNU/ArmCpu` and the others, listed in `.gitmodules`); their directories are empty in the clone, so their licences were not read.

**Conclusion: `may copy with attribution`** for the main repository, with one exception.
BSD-2-Clause-Patent is a permissive licence with a patent grant, and it is neither MIT nor Apache-2.0: ADR 0010 must name it before a line is copied.
`scripts/appsync/` (GPL-3.0-or-later, one file AGPL-3.0-or-later) is `reference only`.

### The Pi 4 port of UniXNU (`lopro104/UniXNU-bcm2711-common`, `a2b10aa`)

- `LICENSE` (51 lines): byte-identical to the root `LICENSE` of UniXNU, BSD-2-Clause-Patent.
- `dts/bcm2711.dtsi`, line 1: `// SPDX-License-Identifier: BSD-2-Clause-Patent`.
- `README.md`, `soc.toml`, `configs/bcm2711.config` and `patches/xnu/series` carry no header and stand under the root licence.
- `.gitmodules` points `drivers/ArmCpu` at `https://github.com/mouseos/ArmCpu`; the directory is empty in the clone, so that licence was not read.

**Conclusion: `may copy with attribution`**, under the same remark on BSD-2-Clause-Patent.
There is little to copy: five files besides `LICENSE`, 134 lines in all.

### Inokinoki (`Inokinoki/xnu-bcm2711-hackintosh`, `5f9dede`)

- `LICENSE` (201 lines): the Apache License, Version 2.0, January 2004, as published, appendix included.
- No `NOTICE`, no `COPYING`, no other licence file anywhere in the clone.
- No source file carries a licence or a copyright header: a search for `SPDX-License-Identifier`, `Licensed under the Apache` and `Copyright` over the clone finds `LICENSE` alone.
- The copyright owner is not named: the appendix's `Copyright [yyyy] [name of copyright owner]` is the unmodified template, so an attribution names the project and its commit.
- The patches change Apple's files, which stay APSL-2.0 once patched, as our own do ("Patches derived from XNU are APSL-2.0; keep Apple's notices", `docs/patches.md`).
- The sources that `0024-stage-libpthread.sh`, `0025-stage-bearssl.sh` and `0035-stage-hfs.sh` stage are fetched, not committed; a comment in patch 0025 says of BearSSL: "Upstream sources and MIT license are staged".

**Conclusion: `may copy with attribution`.**
Apache-2.0 is the one licence of these four clones that ADR 0010 names as it stands.

### What this changes in ADR 0010

The first draft of ADR 0010, and the first draft of the survey, said that HakiOS and UniXNU "declare none" at the root of their repositories.
Reading the clones corrected both the same day: UniXNU has a `LICENSE` file at its root, and HakiOS declares its two licences in the "Licence" section of its README, in `NOTICE.md` and in `LICENSES/`.
Both are sources with a licence; what the kernel part of HakiOS is not, is MIT or Apache-2.0.
The decision stands as written: `ios-sweet` (MIT) and Inokinoki (Apache-2.0) are ported; UniXNU and the MIT parts of HakiOS would be copied with their notice if a file were ever needed as it is; the APSL-2.0 parts of HakiOS are read, and are not copied without a new decision.

## HakiOS

### Tree layout

One line per top-level directory, then the root files.

| Path | What |
|---|---|
| `arch/arm64/` | `boot/` the loader, a UEFI application, and the tools that pack its payload and the phone's boot image; `boot/dts/` the boards, a `board.dts` and a `soc.dtsi` each; `kernel/` the platform, which lands in `osfmk/arm64/`; `include/pexpert/` the machine's header (`BCM2837.h`); `configs/` the defconfigs, the Kconfig fragments and the kernel's build configuration (`xnu/MASTER.arm64.bcm2837`); `tools/` `pacstrip` and `a64census` |
| `bench` | A file, not a directory: the phone on the bench |
| `build.config.*` | Eight files: what a build is |
| `components/` | One directory per subsystem of Darwin: `metal` (with `metal/plugin`), `apple-id`, `sep`, `camera`, `audio`, `brightness`, `wallpaper`, `statusbar`, `tweaks`; and `upstream.dts`, everything taken from elsewhere, at its exact version, with its licence |
| `crypto/` | The kernel's cryptography provider in place of corecrypto (`osfmk/minicrypto/`) |
| `darwin/` | Darwin 26 and 27 user space: the tools that unpack an IPSW and build the images, and the libraries inserted into programs |
| `drivers/` | `board/` the drivers (`bsd/dev/board/`, 97 entries); `iokit/` the stand-ins for Apple's closed kernel extensions (`iokit/Kernel/`, 17 source files); `Kconfig` |
| `firmware/` | A README: what `firmware/NAME/` holds is made on the machine and never committed |
| `fs/` | `apfs/` and `ramfs/`, which land in `bsd/miscfs/`; `Kconfig` |
| `include/` | `board/` the headers the drivers share with user space; `external/` the headers of Apple's closed parts that the open tree lacks |
| `init/` | The first programs Darwin runs: `stage0`, `init` (process 1 until Apple's launchd), `var_store` |
| `kernel/` | Apple's release as pinned (`UPSTREAM`), `overlay/`, `patches/` (seven, by topic), and the tools that assemble, export, verify, check and build |
| `lib/` | `libmini`, the small C library of `init/` |
| `LICENSES/`, `Documentation/` | The licences; everything else to read |
| `samples/` | Starting points to copy: a phone's own repository, a defconfig |
| `scripts/` | What a person runs by hand: `setup-ubuntu.sh`, `setup-macos.sh`, `release.sh`, `phone-day.sh`, `tests-for.py`, `new-driver.py` |
| `security/` | The AMFI stand-in (`libkern/amfi/`); `Kconfig` |
| `tools/` | What the builds and the checks run: boards, devices, images, logs, defconfigs, QEMU, the APFS tools, `sapd` |
| `userland/` | The earlier generation's user-space sources, still used or being ported: `init`, the audio plug-in, the Metal device, the shader compiler, the APFS image tools |
| `workbench/` | The tests that need no phone: the drivers on the host and under `qemu-aarch64` against models of their hardware, the loader in QEMU, the tools |
| Root files | `Makefile`, `Kconfig`, `MAINTAINERS`, `CONTRIBUTING.md`, `SECURITY.md`, `NOTICE.md`, `CHANGELOG.md`, `.clang-format`, `.github/` |

### Drivers and the stand-ins for the kernel extensions

- `drivers/board/` becomes `bsd/dev/board/` in the assembled tree and `drivers/iokit/` becomes `iokit/Kernel/`; `kernel/lib.sh` (`OVERLAY_PLACES`) says which directory is which, `kernel/assemble.sh` puts them there and `kernel/export.sh` takes the work back.
- Every driver is compiled whatever the configuration says; Kconfig (`tools/kconfig.py`, `kconfig.h`) decides which are started, and the start is one list, `drivers/board/drivers.c`, that `bsd_init()` calls once.
- A driver does nothing until its boot argument asks, and a `data` or `part` driver also needs its feature in the board's `features`; most have a "look only" level that reads and logs without writing.
- `drivers.md` classes each one by portability: `any` (no device knowledge), `data` (what differs is in the board and SoC files), `part` (one part with one wiring), `phone` (addresses of one phone in the code).
- The platform files, in `arch/arm64/kernel/`: `gic_v3_irq.c`, `psci_smp.c`, `loader_return.c`, `a64emu.c`, `cpu_idle.c`, `prof.c`, among others.
- The stand-ins: `GenericARMPE.cpp` (the platform expert), `MiniIOMobileFramebuffer.cpp`, `MiniIOSurface.cpp`, `MiniAppleKeyStore.cpp`, `MiniIONetworkStack.cpp`, `MiniIOReport.cpp`, `MiniIOHIDResource.cpp`, `BoardGPU.cpp`, `BoardBattery.cpp`, `BoardBluetooth.cpp`, `BoardHaptics.cpp`, `BoardMedia.cpp`, `BoardWLAN.cpp`, `MiniFairPlay.cpp`, with `security/amfi/` and `crypto/` beside them.
- `workbench/` compiles the drivers unchanged into host programs and runs them against models of their hardware, under `make check`, on the host and under `qemu-aarch64`; `drivers.md` says which drivers have that and what each test leaves out.
- `gic_v3_irq.c` handles a GICv3 only: `build.config.qemu` says "the kernel has no driver for version 2", which is the controller of the Pi 4 and of the Pi 5.

### How a board is described

- A board is a device package, `NAME/board.dts` and `NAME/soc.dtsi`, with a README and notes, kept on a `devices` branch and copied in by `tools/device.py add NAME`; the clone holds `_template/`, `qemu-virt/` and `redmi-note-10-je/`.
- The board file says what the device has: its SoC, `features`, `backlight { }`, `thermal { }`, `storage { }`, `loader { }` (how the loader recognises it, by the framebuffer address), `boot { }` (its boot arguments, `cpus`, the name its fastboot answers).
- The SoC file says where the blocks of the chip are: `platform { }` (interrupt controller, cores, PSCI), `clocks { }`, `pins { }`, `spmi { }`, `rpmh { }`, `smmu { }`, `ipc { }`, and the storage, display, camera and audio blocks.
- Both are written as a device tree source is, but `tools/boardfile.py` reads only a small part of that syntax, strictly, and nothing is compiled.
- `tools/boards.py new NAME --soc SOC --dts phone.dts` starts both files from a phone's Android device tree; `tools/boards.py check` refuses a board that lists a feature without the sections it needs.
- `tools/boards.py gen` makes three tables that are never committed: `build/boards/board_table.h` for the kernel, `platforms.h` for the loader, `user_boards.h` for the injected libraries.
- At boot the kernel finds its row by `/chosen/darwin-board`; a driver asks `hakios_board_has(HAKIOS_HAS_…)` and reads its addresses from `hakios_board()`; a board that is not in the table has no feature.
- The defconfigs, `arch/arm64/configs/*_defconfig`, are lists of boot arguments for one kind of run, read by `tools/defconfig.py`: `debug`, `phone_first`, `phone_look`, `phone_metal`, `phone_bt`, `phone_perf`, `phone_perf_measure`, `phone_ufs_bench`, `phone_ufs_check`, `qemu_metal`, `qemu_metal_debug`; `phone_first_defconfig` is `include debug`, `cpus=1` and a `=0` for every part of the phone.
- The Kconfig fragments, `arch/arm64/configs/kconfig/{hakios,phone,qemu,bringup}.config`, choose which drivers a kernel starts; the board configuration of the kernel itself is Apple's `BCM2837`, the Pi 3's (`MACHINE_CONFIG=BCM2837` in `build.config.arm64`, the machine's header in `arch/arm64/include/pexpert/`, `config/MASTER.arm64.bcm2837`).

### Bench tooling

`bench` is a bash script of 507 lines; `build.config.bench` is 12 lines; nothing it does is flashed, everything runs from the phone's RAM, and a reboot brings Android back.

- `./bench enter` starts the resident loader: from Android it reboots the phone into its bootloader, checks the product name against the board's, packs `loader.efi` with `arch/arm64/boot/mkpayload.py` and `mkboot.py`, and runs `fastboot boot resident.img` until the loader answers on USB as `product: xnuloader`.
- `./bench ramdisk IMAGE` sends the system image once (`fb oem ramdisk`, then `fb stage`): it stays in the phone's RAM across runs and is the root file system, `/dev/md0`; `bench ramdisk none` drops it.
- `./bench run [N]` packs the kernel, the small image mounted on `/hakios` and the identity with the run's arguments, the first two being `loader_return_after=$BENCH_SECS` and `epoch=…`, uploads it, polls `fb getvar result` until the kernel returns, fetches the log to `logs/TIME-run.log` and `logs/last.log`, and summarises it with `tools/logcheck.py`; `N` is a bring-up checkpoint to stop at.
- `build.config.bench` sets `BENCH_BOARD` (unset: the only package with a `uefi { }` node), `BENCH_SECS=180` (the time after which the kernel returns to the loader on its own; 0: never) and `BENCH_FOLLOW=10` (the interval at which the kernel's log is fetched during a run, so that a kernel which hangs leaves what it said in `logs/TIME-run.log.live`).
- The arguments of a run are the board's, then those of `BENCH_DEFCONFIG`, then `BENCH_CMDLINE`, each replacing the one of the same name.
- The kernel returns to the loader on exit and on panic (`loader_return.c`), which is how the log comes back; a loader that hears nothing from the host for 180 s lets its watchdog reset the phone.
- A run holds a lock outside every working copy; `bench state` tells where the phone is (`loader`, `fastboot`, `android`, `absent`…), `screenshot`, `recording` and `sound` fetch what the last run left, and `make day` runs each defconfig in turn through `./bench`.

### Build

- The kernel: `kernel/build.sh` (or `make kernel`), which fetches Apple's release pinned in `kernel/UPSTREAM` (`xnu-12377.121.6`, commit `ac9718fb…`), assembles `../xnu-12377-hakios` from it, the overlay and the seven patches, builds the dependencies, and produces `BUILD/obj/mach.development.bcm2837`.
- `build.config.common` and `build.config.arm64`: `KERNEL_CONFIG=DEVELOPMENT` (never RELEASE or DEBUG), `ARCH_CONFIG=ARM64`, `MACHINE_CONFIG=BCM2837`, `XNU_ARCH=arm64` (no pointer authentication), warnings not errors, no link-time optimisation.
- On macOS: Xcode's clang, the iPhoneOS SDK and Xcode's Mach-O tools (`TOOLCHAIN=apple`); `make setup-macos` checks them.
- On Linux: clang 19 or newer (the headers of xnu-12377 use `__builtin_clzg`), and either theos' cctools `ld64`, with which the team builds, or LLVM's own tools (`ld64.lld`, `llvm-libtool-darwin`), which `make kernel-check` uses.
- `ld64.lld` does not implement `-image_base`, `-segment_order` or `-static`, so `kernel/host/llvm/place-kernel.py` moves the image to the kernel's address after the link; that kernel boots in QEMU and has not been tried on a phone.
- The SDK is theos' `iPhoneOS16.5.sdk` (`DARWIN_SDK`); the Darwin libraries are built arm64e with cctools' `ld64`, because dyld refuses what `ld64.lld` makes of arm64e code.
- The loader: `arch/arm64/boot/build.sh` (`make loader`) with `clang` and `lld-link`, target `aarch64-unknown-windows`, `LOADER_BASE=0xA1000000`, freestanding, no EDK2, reproducible.
- QEMU: `build.config.qemu`, the `virt` machine with a real UEFI (`qemu-efi-aarch64` or AAVMF), `cortex-a76`, 6 GiB of RAM, TCG, `QEMU_GIC=3`; `make check` is `lint boards-check kconfig-check docs-check test`, which needs a C compiler, Python 3.12 or newer and git, nothing of Apple's.

### How Apple's userland is run

- The chain: the phone's stock fastboot, a UEFI (Mu-Silicium, or Redwood U-Boot), the loader, the kernel (Apple's release, the overlay and seven topic patches: build, platform, IOKit, Mach, VM, BSD process, VFS), Darwin.
- The loader (`arch/arm64/boot/loader.c`, one compilation unit made of parts in `src/`) finds its board by the framebuffer the UEFI reports, builds the Apple-format device tree and `boot_args`, passes `/chosen/darwin-board`, and stays resident: it receives the kernel's log and takes the next run over USB.
- The root file system and `/private/var` live in RAM: the system image is an APFS volume read in place by HakiOS's own APFS (`fs/apfs/`, read and write, in `bsd/miscfs/apfs/`), and `/private/var` is `fs/ramfs/`.
- Darwin's programs are used as Apple ships them, with one transformation: `arch/arm64/tools/pacstrip.c` rewrites PAC instructions to their plain equivalents on cores without pointer authentication, and recomputes the page hashes of every CodeDirectory it touches.
- The AMFI stand-in (`security/amfi/miniamfi.c`, `miniamfi_entitlements.cpp`) registers a table in place of the closed kext: "No trust cache contains anything, and there is no signature policy behind it"; a process holds the entitlements its signature lists, "nothing vouches for it"; the CoreEntitlements part is left empty; `bsd/kern/kern_minimac.c` answers the Sandbox's requests.
- The crypto provider (`crypto/mc_provider.c`, `mc_digests.c`, `mc_aes.c`, in `osfmk/minicrypto/`) registers a backend in place of `com.apple.kec.corecrypto`: MD5, SHA-1, SHA-256, SHA-384, SHA-512, HMAC over them, the kernel PRNG (an HMAC-DRBG seeded from the boot seed and reseeded from the entropy collector), AES in ECB, CBC and CTR; DES, 3DES and ChaCha20-Poly1305 are refused; AES-XTS, AES-GCM and RSA are not provided.
- launchd: `init/init.c` is process 1 until it hands over; it mounts a memory file system on `/private/var`, checks what the kernel can do for user space, and runs `etc/rc` of its image, usually `exec /sbin/launchd.darwin`; then `launchd → backboardd → SpringBoard → apps`; libraries of HakiOS are inserted into a few processes by the kernel (`kern.exec_inject`, `darwin/userland/inject_*.c`).
- Identity: Darwin is told which iPhone it is by the device tree of that iPhone's IPSW; `arch/arm64/boot/mkidentity.py` and the generated `identity.h` carry it, or the payload does (`src/identity_given.c`, `BENCH_IDENTITY`); it is Apple's data, never committed, and without it "iOS does not start".
- Not in the repository: Renoir's resident loader, its payload tool and its root tree (`darwin-renoir`), which are not published, so the Darwin images cannot be built from a clean checkout.

### Documentation

`Documentation/README.md` is the index; `Documentation/` holds 27 files besides it.

| File | What it answers |
|---|---|
| `README.md` | The index of the documentation |
| `layout.md` | Where everything is, and which directory of the kernel's tree each one is |
| `architecture.md` | How the boot chain, the kernel, the loader and Darwin user space fit together; what is data, what is a driver; what is not in the repository |
| `porting.md` | How to bring the project up on another Qualcomm phone, step by step |
| `building.md` | What each build needs and produces; what has been verified, and where |
| `images.md` | One image for a phone (loader, kernel, boot arguments) and which iPhone Darwin is told it is |
| `qemu.md` | The kernel in QEMU: its own root and shell, the network, a disk, sound, input, threads |
| `drivers.md` | Every driver: its part, its boot argument and feature, how tied it is to one phone |
| `chipsets.md` | The drivers common to every Snapdragon and what each needs of a chip |
| `kconfig.md` | The kernel's configuration as Linux keeps it |
| `features.md` | Every feature a board can list, the sections it needs first, and what starts it |
| `writing-a-driver.md` | How a driver is written, with an example driver and the test `make check` runs |
| `boot-args.md` | Every boot argument the kernel reads, generated from the sources |
| `darwin26-boot.md` | The lab notebook: how Darwin 26 and 27 were brought to the home screen |
| `ram-budget.md` | Fitting the Darwin system image into the phone's RAM |
| `troubleshooting.md` | What a message or a symptom means and what to do |
| `backlight.md` | Brightness and auto-brightness |
| `bluetooth.md` | Bluetooth for Darwin |
| `thermal.md` | The thermal limiter |
| `metal-glass.md` | What exists for Metal on the Adreno, and the steps to Liquid Glass |
| `metal-plugin.md` | Liquid Glass drawn by the GPU on Darwin 27, with the hakios-metal driver |
| `glossary.md` | The words of the project, of Qualcomm and of Apple, one line each |
| `migrating.md` | For existing branches and patches: where everything went |
| `whats-new.ru.md` | In Russian: what changed in the last days |
| `phone-test.ru.md` | In Russian: a day with the phone, the runs in order |
| `quickstart.ru.md` | In Russian: from a clean Ubuntu to one image |
| `darwin27-ubuntu.ru.md` | In Russian: from Ubuntu to Darwin 27 on a phone |
| `release.ru.md` | In Russian: releasing the sources |
| `assets/`, `examples/` | Two diagrams; the example driver and its test of `writing-a-driver.md` |

The index also names what is "next to the code": `arch/arm64/boot/dts/README.md` (device packages), `arch/arm64/boot/README.md` (the loader), `kernel/README.md`, `kernel/patches/README.md` (the seven topic patches), `workbench/README.md`, `tools/README.md`, `darwin/README.md`, `CONTRIBUTING.md`, `components/upstream.dts`, and `tools/sapd/README.md`.

### The five most useful to a tvOS port

**`architecture.md`**

- The boot chain and the resident loader, which returns the kernel's log over USB: the same idea as our bench, with the kernel's exit and panic routed back to the loader.
- Three layers of change: device data (a package per phone, no code), drivers for parts, and the port itself, which is the same for every device.
- What the overlay provides in the order a boot meets it: the platform (GICv3, PSCI, the return to the loader), the stand-ins for the closed kernel extensions, the file systems, the drivers, what the drivers share.
- A kernel built with no device package knows only the emulator's board, so nothing of a phone is touched on a machine nobody described.
- The last section lists what is not in the repository and why, which is the discipline our own rules ask for.

**`darwin26-boot.md`**

- On 2026-10-31 Darwin 26.6.2 boots from RAM to its home screen, with about 110 processes; the icons and what the GPU draws are missing with `gpu=0`.
- Nine obstacles, in order: the page hashes after the PAC rewrite, launchd's rule for system services, `rd=md0` read as a restore ramdisk, the FIPS self-test, launchd's job cache, platform binaries, an empty persona manifest, a migration plist, the activation state.
- Fourteen more for Darwin 27: a 4 GiB fastboot limit, a 7 GiB shared region, a sysctl libsystem needs, the `posix_spawnattr` of Darwin 27, `ATTR_CMN_FULLPATH` (without it LaunchServices registers no application), then speed.
- Under QEMU the lock screen came twelve minutes after the kernel starts, and only with the identity of the IPSW's own device and every launch watchdog disabled.
- The measurements are given with their limits, which is the habit to keep for our bench notes.

**`drivers.md`**

- The table of the stand-ins says, one line each, what a closed kernel extension is asked for: swaps and vsync for the frame buffer, a device without a passcode for AppleKeyStore, the registry entries by which Darwin finds network interfaces.
- The platform table names the files that carry a port: the interrupt controller, PSCI, the return to the loader, the platform expert, the list the drivers start from.
- A stated limit to remember: none of the user clients asks for an entitlement, and a surface can be found by its number by anybody.
- The storage table: APFS reads the Darwin images from RAM and writes the data volume; storage goes through the UEFI's driver or the controller directly.
- The last table says which drivers run on the host against a model, and what each test leaves out.

**`porting.md`**

- Eight steps: describe the board, the UEFI, the loader started once without a kernel, the first boot with nothing but the display, the hardware turned on one piece at a time, the missing drivers, Darwin user space, the send-back.
- The first boot runs on one core with every part off; then all the cores, and a hang at the second core is PSCI.
- Most drivers have a level that only reads, and each row of the hardware table gives the log line that says the part answered.
- What is still tied to the first two phones is listed plainly, with the reason.
- Its tool and data steps run on a made-up phone at every push (`workbench/porting_test.sh`), which is a test our board description could have.

**`building.md`**

- Four builds by the setup they need: the checks, the loader, the kernel, Darwin's images.
- Two toolchains for one kernel: Xcode's on macOS; clang 19 or newer with cctools' `ld64` or LLVM's own tools on Linux.
- LLVM's linker cannot lay the kernel out as XNU asks, so the image is moved after the link: a check, not a kernel for a phone.
- One kernel serves every board it was built with: `BCM2837`, `DEVELOPMENT`, plain arm64.
- The last table keeps apart "verified in CI", "run once on a date" and "not run since", which is what our `docs/facts.md` does with its confidence letters.

## UniXNU

### Architecture

Six layers, each with a repository, a build output and a handoff (`docs/porting/index.md`).

| Layer | Source | Output and handoff |
|---|---|---|
| 1. Boot image | The device repository, `./unixnu bootimg` | An Android boot image: BootShim, the firmware volume, the device tree, the payload ramdisk |
| 2. UEFI firmware | `uefi-<device>` (Mu-Silicium) | `SILICIUM_UEFI.fd`: graphics, input, block and file system services |
| 3. Boot manager | `package/UniXNUPkg` | `UniXNU.efi`: loads the drivers, the ACPI tables, the kits and the device tree, then starts the chosen entry |
| 4. XNU loader | DarwinBoot, a UEFI driver | Copies the kernel, the ADT, the trust cache and the ramdisk, builds `boot_args`, jumps to the kernel in EL1 |
| 5. Kernel | The pinned XNU source, the ordered patch series, the prelink | `kernel.macho` and its ADT: native drivers and the original kernel extensions, then launchd |
| 6. Userland | The IPSW | The `OS` and `SystemOS` images, in userdata |

- The boot manager reads `\EFI\UniXNU\unixnu.toml`, starts every `[[driver]]`, publishes every `[[block_slice]]` and merges every kit whose `[match]` matches, then builds its menu.
- DarwinBoot checks the Mach-O (`MH_MAGIC_64`, `CPU_TYPE_ARM64`, `MH_EXECUTE`, one `LC_MAIN`, segments page aligned and inside a 256 MiB window), validates the trust cache, and builds a `DARWIN_BOOT_ARGS` whose layout matches Darwin 23.
- The platform expert is the generic `ArmDTPlatform`, which requires `/cpus`, `/arm-io`, `/defaults`, `/options` and a CHRP NVRAM proxy in `/chosen`, and publishes the CPU nubs and every `arm-io` child; `ArmCpu` publishes the CPUs, the interrupt controller and the architectural timer.
- `ArmCpu`: "The catalog targets ARM GICv3 and the ARM generic timer"; each core enables SGI 0 and timer PPI 27.
- "UniXNU keeps the original Apple security components and supplies the inputs they check" (`docs/concepts/security.md`): a trust cache bundle pinned by SHA-256, a platform seed, `/chosen/amfi-only-platform-code`, and the original `AppleMobileFileIntegrity` initializer run at a prelinked address.
- The prelink (`kits/XnuPrelink/emit_prelink.py`, `docs/concepts/prelink.md`) "combines a kernel built from source with the original Apple kernelcache": the components named in `[kernel.prelink] roots` are copied into the native kernel's empty coalesced segments with their code unchanged; the roots are, among others, `com.apple.filesystems.apfs`, `com.apple.kec.corecrypto`, `AppleMobileFileIntegrity`, the sandbox, `IOHIDFamily`, `IOSurface`.
- "Prelink depends on the original kernelcache ABI": the XNU revision, the kernelcache and the ABI inputs are pinned together per profile; the profiles at this commit are `ipados-17.7.11-21H461` (arm64, `xnu-10063.141.1`), `ipados-26.5.2-23F84`, `ipados-27.0.1-24A446` and `macos-27.3-26C5035r`, none for tvOS.
- The kernel is built for the `BCM2837` machine configuration, which "carries the 4 KiB page layout"; `native-4k-signature-hash-cache` derives one 4 KiB code-signing hash per page from each verified 16 KiB block.
- The build: on macOS, Xcode and the `iphoneos` SDK; on Linux, upstream clang and an open source Mach-O toolchain that `scripts/linux/setup-toolchain.py` installs; `./unixnu` is a Python driver (`defconfig`, `fetch`, `status --json`, `tree`, `kernel`, `firmware`, `payload`, `bootimg`).

### Configuration format

- `unixnu.local.toml`, copied from `unixnu.example.toml`: a `[build]` table with the paths of the device repository, the UEFI, the DTB, the kernelcache, the trust cache, the data ramdisk, and `unique_chip_id`, `jobs`, `target` (`DEBUG` or `RELEASE`), `kernel_args`.
- The device repository's `board.toml` (`schema_version = 2`): `[board]` (`name`, `soc`, `soc_source`, `os_profile`, `kit`), `[components] include`, `[kernel]` (`defconfig`, `config_fragments`, `patch_series`), `[device_tree]`, `[firmware]`, `[bootimg]`, `[payload]`, `[package.defconfig]`, `[payload.adt]`.
- `feeds.toml`: the pinned sources, one `[[source]]` each (`name`, `kind = "soc"`, `git`, `commit`); the layers apply as ARM64, SoC, OS, device: tables merge by key and arrays replace, and a path is prefixed `arch:`, `soc:`, `os:`, `device:` or `component:<ID>/`.
- The device tree is a DTS, compiled to the firmware's DTB and converted separately into the Apple-format ADT: the Pi 4 DTSI says that nodes marked `unixnu,adt-name` are exported under `/arm-io` and that nodes without a driver are kept `disabled`.

### Device repositories

- The README's table names four: `UniXNU` (build tools, component catalog, ARM64 support, OS profiles, UEFI package, documentation), `UniXNU-sm8550-common` (shared SM8550 support), `UniXNU-sheng` (Xiaomi Pad 6S Pro), `uefi-sheng` (its firmware).
- `devices.toml` is the catalogue: 410 `[[device]]` records, each with its `repository`, `soc`, `os_profile`, `components`, `format` (1 or 2), `revision` and `record_state`; `docs/devices/` holds 412 pages.
- The first record is `sheng`, `UniXNU/UniXNU-sheng`, SM8550, `ipados-27.0.1-24A446`, record state `available`; a record can also be `invalid`; the Pi 4 is not in the catalogue at this commit.

### Porting a new device

The checklist of `docs/porting/steps.md`, eight steps, each with its expected result.

1. Collect the device inputs: SoC, CPU layout, RAM reservations, interrupt controllers, storage, panel, touch sensor, wireless chip, firmware versions; open a porting record.
2. Choose the shared support: `UniXNU/profiles/arch/arm64`, `UniXNU-<soc>-common`, `UniXNU/profiles/os/<profile>`, the component repositories, `uefi-<device>`.
3. Create the device repository from the template (`cp -R examples/device "../UniXNU-$DEVICE"`), rename the defconfig and the board DTS, complete `board.toml`, `feeds.toml`, the DTS, `proprietary-files.txt`, `porting.toml`, the README and `AGENTS.md`, and remove `board.example = true`.
4. Resolve and inspect the build: `./unixnu defconfig "${DEVICE}_defconfig" -D "../UniXNU-$DEVICE"`, then `./unixnu fetch`, `./unixnu status --json` and `./unixnu tree`.
5. Prepare the hardware description and the firmware: compile the board DTS, let the payload command generate `kernel.macho.adt`, include UniXNU, DarwinBoot and `UniXNURamDiskDxe` in the UEFI's DSC and FDF, and the firmware log exporter.
6. Adapt the drivers in dependency order: platform and memory, storage, display and brightness, input, GPU, Wi-Fi, Bluetooth, USB, then DSP, audio and power.
7. Build and start the image: kernel, package, firmware, payload, userdata when required, boot image; then the bring-up checkpoints, firmware, menu, loader, kernel and root.
8. Complete and publish the repository: check the tracked files, resolve the sources, validate the record, publish, and add the `unixnu` topic on GitHub.

A new SoC has its own five steps in `docs/porting/soc-support.md`: compare the candidates and the hardware, assign each setting to its owner, create `UniXNU-<soc>-common` (`soc.toml`, `configs/<soc>.config`, `dts/<soc>.dtsi`, `patches/xnu/series`, `kits/`), pin it in the device's `feeds.toml`, and resolve the combination with `./unixnu status --json`.

### The Pi 4 port (`lopro104/UniXNU-bcm2711-common`)

Six files: `README.md`, `soc.toml`, `configs/bcm2711.config`, `dts/bcm2711.dtsi` (103 lines), `patches/xnu/series` (a comment, no patch) and `LICENSE`.
`drivers/ArmCpu` is a submodule that points at `mouseos/ArmCpu`; its directory is empty in the clone, so the GICv2 code was not read.
The device repository is `lopro104/UniXNU-rpi4`, which was not cloned.

- **GICv2.** `configs/bcm2711.config` sets `CONFIG_XNU_ARMCPU_GICV2=y`: "GICv2 path of ArmCpu (`scripts/build-arm-driver.py` passes -DARMCPU_GICV2=1)"; ArmCpu "selects its GICv2 path from "arm,gic-400" when it is built with ARMCPU_GICV2=1".
- **The GIC-400.** The DTSI gives GICD, GICC, GICH and GICV at `0xff841000`, `0xff842000`, `0xff844000` and `0xff846000`, under the node exported to the ADT as `intc`.
- **PSCI.** "Without UEFI the Raspberry Pi firmware starts secondary cores through a spin table. The Raspberry Pi 4 UEFI firmware (github.com/pftf/RPi4) carries Trusted Firmware-A, which provides PSCI over SMC; ArmCpu needs that."
- **PAN.** `CONFIG_XNU_NATIVE_PAN=n`: "ARMv8.0 has no PAN (ARMv8.1), so the native PAN support stays off."
- **The architectural timer.** `CONFIG_XNU_NATIVE_ARCH_TIMER=y`: at 0, `architectural-timer-entry.patch` compiles the BCM2837 local interrupt router write (`0x40000040 + cpu * 4`) into `start.s`, and "on the BCM2711 the ARM local block moved to 0xff800000 and 0x40000040 is DRAM"; the timebase is `timebase-frequency = <54000000>`.
- **What is described.** Four Cortex-A72, the `gpio` and `aux` nodes that XNU's `PI3_UART` serial driver of the BCM2837 configuration looks up, an `emmc2` node, and `uart0`, `pcie0` and `watchdog` left `disabled` for the next drivers.
- **Storage.** `Rpi4Emmc2` (in the device repository) drives the SD slot "without DMA and without its interrupt (SPI 126)", and its node carries no `interrupts`: "XNU maps the interrupts of every ADT node at registry setup and panics in IODTGetICellCounts", seen on the Pi on 2026-11-12.
- **What the files do not say:** how far the kernel gets on the Pi 4, and what the device repository holds.

### A Pi 5 port of UniXNU against ours

What it would need (inferred from the checklist and the Pi 4 files).

- A UEFI firmware for the Pi 5 (`uefi-<device>`), as the Pi 4 port relies on the UEFI firmware to carry TF-A for PSCI.
- An `ArmCpu` with the GICv2 path: `mouseos/ArmCpu`, or its merge into `UniXNU/ArmCpu`, which the Pi 4 README asks for.
- A `UniXNU-bcm2712-common`: `soc.toml`, `configs/bcm2712.config` (PAN on, the Cortex-A76 being ARMv8.2), `dts/bcm2712.dtsi`, `patches/xnu/series`.
- Drivers the catalogue does not have for the Pi 5: the SoC's SDHCI controller, the display pipeline, PCIe and RP1 behind it (USB, Ethernet, GPIO).
- An OS profile for tvOS 16.6: the XNU revision `xnu-8796.141.3`, the identity of `AppleTV5,3`, the kernelcache pin, the trust caches, the prelink roots and addresses.

What ours does instead.

- No UEFI: the Pi firmware loads our loader at `0x200000`, which builds the ADT itself ([docs/boot-flow.md](../boot-flow.md)).
- No prelink, no trust cache, no kernel extension: stand-ins in the kernel image (0017, 0020, 0026, 0029, 0033, 0034), so no entitlement is ever granted and Apple's userland is not reached (planned 0045).
- 16 KiB pages, so none of the `native-4k-*` patches has an equivalent in our series; the timer taken as an IRQ through `pexpert` (0021), not as the PPI 27 of `ArmCpu`; a RAM-disk root, with mockfs and the MS-DOS file system in the image.

What their road would bring: Apple's own APFS, corecrypto, AMFI with entitlements, AppleKeyStore and sandbox, by prelinking instead of by stand-ins.
What it would cost: a kernelcache from the IPSW pinned with the kernel, a UEFI firmware, and a different loader (DarwinBoot in place of ours).

## Inokinoki

### What it reached on `xnu-8796.141.3`

Everything below was checked under QEMU (`raspi4b`, `-cpu cortex-a72`); "Real Pi 4 hardware: untested".
It is a fork of the author's `xnu-bcm2837-hackintosh` (Pi 3), retargeted at the Pi 4.

- The kernel is built with `blacktop/darwin-xnu-build` on a `macos-15` runner (Xcode 16), plain arm64, for the Cortex-A72, "with 4K pages", linked at `0xfffffff007004000`; `MACHINE_CONFIG` stays `BCM2837`, "the patches change what it means".
- The kernel builds and boots: VM, zones, IOKit, the platform expert and the boot CPU; with an HFS+ RAM disk root (`rd=md0`) a test PID 1 runs.
- The loader (`loader/main.c`, 349 lines) drops from EL3 or EL2 to EL1, unpacks the kernel, the ADT and the command line, and sets up the GIC-400: on `raspi4b` the timer is a GIC PPI, and xnu takes it as a FIQ, so `gic_init()` puts the timer PPIs in group 0 and enables FIQ signalling.
- The GIC-400 driver (patch 0040, `BCM2711GIC`): "Boot prints `BCM2711 GIC: IRQ self-test (SGI 1) OK`"; "Not done: secondary CPUs/IPIs, and the real-hardware GIC security state".
- The first consumer of a peripheral interrupt (patch 0041, `BCM2711SysTimer`): "QEMU 9.0.90's `raspi4b` does not deliver peripheral interrupts to the GIC", so the path was proved with a software-pended SPI.
- An SD card root (`rd=sdroot0`), read-write, from a raw HFS+ image on QEMU's EMMC controller; an MBR card image with a FAT32 boot partition and the root as partition 2 (patch 0046), never read by the Pi firmware.
- Graphics without a window server (patches 0047, 0048, 0049): the console mirrored on the firmware's framebuffer, an IOKit frame buffer service and a pointer service, checked from a screendump; a dyld shared cache of its own (37 dylibs) is used by every process.
- The userland is rebuilt from Apple's open sources as plain arm64 (92 Mach-O files per `docs/hardware-boot-plan.md`), with stubs for the closed pieces: a shell, the bootstrap server, notifyd.
- Still one CPU (`cpus=1`), and the userland of Apple (iOS 16) is the stated goal, not reached: "Real dyld and libsystem are still untested".

### Patch list

50 patches in `xnu/patches-8796.141.3/`, with three helper scripts, applied in number order.
Only 0043 carries a description; the others are bare diffs, so the line gives the files and what the code comments say.
The last column is our patch that answers the same need, where there is one (`docs/patches.md`); a dash means none.

| # | Patch | What it does | Ours |
|---|---|---|---|
| 0001 | `bcm2837-arm64-not-arm64e` | `makedefs/MakeInc.def`: the `BCM2837` machine built as plain arm64 | 0015, in part |
| 0002 | `bcm2837-no-ml-enable-monitor` | `arm_vm_init.c`: no monitor enable | 0012 |
| 0003 | `bcm2837-uart-without-adt` | `pe_serial.c`: the mini UART as console, with no ADT | 0014, a PL011 instead |
| 0004 | `new-clang-drop-removed-auto-var-init-flag` | The flag Xcode's newer clang no longer has, dropped | 0001 |
| 0005 | `new-clang-backport-UIO_STACKBUF` | The `UIO_STACKBUF` macro, 12 files of `bsd/` and `mac_vfs_subr.c` | 0004 |
| 0006 | `non-pac-build-fixes` | `osfmk/arm/pmap/pmap.h`: build fixes without pointer authentication | — |
| 0007 | `bcm2837-compressor-embedded-guards` | `vm_compressor.c` and its backing store guarded for the embedded build | — |
| 0008 | `bcm2837-open-source-asm-and-pmap` | `config/MASTER.arm64.bcm2837`: the arm64 sources the published tree has | 0008 |
| 0009 | `bcm2837-stub-apple-internal-headers` | Stand-ins for `sart.h`, `uat.h` and the unpublished tunables | 0009, 0010 |
| 0010 | `bcm2837-pmap-no-ppl-and-4k-commpage` | `pmap.c`: no PPL, and the commpage at 4 KiB | — |
| 0011 | `bcm2837-pmap-iommu-panic-without-ppl` | A panic that named an Apple-only accessor prints the raw entry | — |
| 0012 | `bcm2837-closed-lib-stubs-kpc-amcc` | Stubs for the closed libraries, `kpc.c`, the AMCC files | 0009, 0011 |
| 0013 | `bcm2837-closed-lib-gaps-pmap-cache-start` | Gaps of the closed libraries in `pmap_misc.c`, the caches, `machine_routines.c`, `start.s` | — |
| 0014 | `bcm2837-pid-hibernate` | `pid_hibernate` answered: SpringBoard calls it when an app leaves the foreground | — |
| 0015 | `bcm2837-drop-soc-only-exports` | The exports of Apple's SoCs removed from the list | 0013 |
| 0016 | `bcm2837-39bit-kernel-va-window` | The kernel linked inside the 39-bit window of the 4 KiB bootstrap stage | — |
| 0017 | `bcm2837-cortex-a53-cpu` | The machine built with `-mcpu=cortex-a72` (the name is the Pi 3's) | 0015, in part |
| 0018 | `bcm2837-4k-low-globals-l1` | An L2 table for the low globals, which 4 KiB pages leave unallocated | — |
| 0019 | `bcm2837-zone-map-va-size` | `zalloc.c`: the size of the zone map | — |
| 0020 | `bcm2837-kmem-rng-without-corecrypto` | `vm_kern.c`: random bytes without the crypto module | 0017 |
| 0021 | `bcm2837-kernel-hmac-prng` | `entropy.c`, `prng_random.c`: the built-in HMAC-SHA256 DRBG as the kernel PRNG, one mutex | 0020, planned 0036 |
| 0022 | `bcm2837-platform-expert` | `BCM2837PlatformExpert.cpp` and its personality | 0019 |
| 0023 | `bcm2837-boot-cpu-driver` | `BCM2837CPU.cpp`: the boot CPU as an `IOCPU` | planned 0038 |
| 0024 | `bcm2837-builtin-pthread` | libpthread in the kernel image, staged by `0024-stage-libpthread.sh` | 0022 |
| 0025 | `bcm2837-portable-aes-cbc` | AES in CBC and ECB from BearSSL's bitslice code, staged by `0025-stage-bearssl.sh` | — |
| 0026 | `bcm2837-builtin-sha256-libkern` | `corecrypto_sha2.c`: SHA-256 without the module | 0026 |
| 0027 | `bcm2837-bearssl-md5` | MD5 through BearSSL | 0033 |
| 0028 | `bcm2837-bearssl-sha1` | SHA-1 through BearSSL | planned 0039 |
| 0029 | `bcm2837-bearssl-sha384-sha512` | SHA-384 and SHA-512 through BearSSL | planned 0039 |
| 0030 | `bcm2837-mockfs-ramdisk-root` | mockfs and the root on a RAM disk | 0024, 0025 |
| 0031 | `bcm2837-ramdisk-root-without-iomedia` | The RAM-disk root without IOMedia | 0025 |
| 0032 | `bcm2837-mockfs-virtual-ramdisk-io` | mockfs reading its RAM disk through the virtual device | 0027 |
| 0033 | `bcm2837-config-mockfs` | `config/MASTER`: `mockfs` in the base file systems | 0024 |
| 0034 | `bcm2837-builtin-amfi-no-entitlements` | `sweet_amfi.c`: an AMFI interface that "honestly reports that no entitlements exist" | 0029 |
| 0035 | `bcm2837-builtin-hfs` | HFS+ in the kernel image (`bsd/sweet_hfs/`), staged by `0035-stage-hfs.sh` | planned 0044 |
| 0036 | `bcm2837-config-hfs` | `config/MASTER`: `sweet_hfs` in the base file systems | — |
| 0037 | `bcm2837-config-quota` | `config/MASTER`: `quota` in the base file systems | — |
| 0038 | `bcm2837-sd-root-device` | `bsd/dev/bcm2837_sd.c`: the SD card as a root device, 539 lines | planned 0043, in part |
| 0039 | `bcm2837-compressor-pool-fits-kernel-map` | `vm_compressor.c`: the compressor pool made to fit the kernel map | — |
| 0040 | `bcm2711-gic400-interrupt-controller` | `BCM2711GIC.cpp`: a GIC-400 `IOInterruptController` | planned 0037 |
| 0041 | `bcm2711-system-timer-gic-interrupt` | `BCM2711SysTimer.cpp`: the system timer as the first consumer of a GIC interrupt | — |
| 0042 | `bcm2837-user-vm-map-within-4k-pmap` | `pmap.c`: the user map kept inside the 4 KiB pmap | — |
| 0043 | `iokit-iorpc-kernelcontent-for-xcode16-iig` | `IORPC.h`, `IOUserServer.cpp`: the `kernelContent` field Xcode 16's `iig` reads | 0006 |
| 0044 | `bcm2837-no-root-authentication-for-sd-root` | `bsd_init.c`: no authentication of the root device | 0025, 0032 |
| 0045 | `bcm2837-bootstrap-tables-for-more-than-3g` | `pmap.h`: 20 pages of bootstrap tables instead of 8, for a window past 3 GiB | — |
| 0046 | `bcm2837-sd-mbr-partition-root` | `bcm2837_sd.c`: `sdpart=N`, an MBR partition as the root | — |
| 0047 | `bcm2837-mirror-console-on-framebuffer` | The console mirrored on the firmware's framebuffer | — |
| 0048 | `bcm2837-framebuffer-iokit-service` | `BCM2837Framebuffer.cpp`: an IOKit frame buffer service with a user client | planned 0046 |
| 0049 | `bcm2837-serial-pointer-iokit-service` | `BCM2837Pointer.cpp`: a pointer service fed from the serial port | — |
| 0050 | `bcm2837-trust-cache-query-without-runtime` | `kern_trustcache.c`: the query answered before the runtime's lock exists | 0018 |

The patches are named for the board configuration they change (`bcm2837`), not for the Pi they were written for: 0017, named for the Pi 3's core, builds for the Cortex-A72.
Those of the 4 KiB page (0010 in part, 0016, 0018, 0042, 0045) have no counterpart in our series, which keeps the 16 KiB pages of the `BCM2712` configuration; 0039 belongs with them by inference, the small kernel map being a consequence of that layout.

### The GIC-400 patch against BCM2712

What patch 0040 does (309 lines).

- It adds `iokit/Kernel/arm/BCM2711GIC.cpp`, a subclass of `IOInterruptController` under `#if defined(ARM64_BOARD_CONFIG_BCM2837)`, its personality in `iokit/KernelConfigTables.cpp` (`IOClass = BCM2711GIC`, `IOProviderClass = IOPlatformDevice`, `IONameMatch = 'arm,gic-400'`) and a line in `iokit/conf/files.arm64`.
- Its `start()` reads two properties of its provider, `gic-dist-base` and `gic-cpu-base`, maps the Distributor and the CPU interface, and runs `hwInit()`.
- `hwInit()` puts every SGI and PPI but the timer ones in group 1, every SPI in group 1 (disabled, not pending, priority `0xa0`, "routed to CPU 0"), and writes `GICD_CTLR`, `GICC_PMR` and `GICC_CTLR`: "groups 0 and 1, IAR acknowledges both (AckCtl), group 0 is signalled as FIQ".
- The timer PPIs (26, 27, 29, 30) stay in group 0, as FIQ, as the loader's `gic_init()` left them.
- It installs itself as the boot CPU's IRQ handler with `ml_install_interrupt_handler()` and registers as `bcm2711-gic`; `handleInterrupt()` reads `GICC_IAR` until the spurious id, calls the vector's handler and writes `GICC_EOIR`.
- The vector operations are the standard ones (`enableVector` writes `GICD_ISENABLER`, `disableVectorHard` `GICD_ICENABLER`, `causeVector` the SGIR or `GICD_ISPENDR`); a self-test sends SGI 1 to the boot CPU.
- The addresses are in the ADT its loader builds (`tools/pi_adt.py`): a root `gic` node with `gic-dist-base = 0xFF841000` and `gic-cpu-base = 0xFF842000`.

It could apply to the Pi 5 in principle, which has a GIC-400 too (`docs/facts.md`: node `interrupt-controller@7fff9000`, `compatible = "arm,gic-400"`), but not as it is; what follows is inferred from the patch and from our documents, and none of it was tried.

- **The guard.** The file is compiled under the `BCM2837` board configuration only; ours is `BCM2712` (`pexpert/pexpert/arm64/BCM2712.h`, patch 0015), so the guard must take it.
- **The addresses.** It reads `gic-dist-base` and `gic-cpu-base`, which our ADT does not have: our `/arm-io/gic` node carries `reg` with four pairs (`docs/boot-flow.md`), and the Pi 5's GICD and GICC are at `0x10_7fff9000` and `0x10_7fffa000`, not at the Pi 4's.
- **The timer.** It would undo patch 0021: `hwInit()` writes the group of the banked interrupts and `GICC_CTLR`, which sets the timer as a FIQ, where 0021 takes it as an IRQ.
- **The handler.** It replaces the boot CPU's IRQ handler, which on our kernel is 0021's, the one that brings the timer to `rtclock_intr()`; the timer's dispatch would have to live in its `handleInterrupt()`, or 0021 would have to stay in front.
- **One CPU.** Every SPI is routed to CPU 0 and the target list is `0x01`; there is no per-CPU interface and no IPI, which is what the README says is not done.
- **The security state.** The code assumes QEMU's single-security-state `GICC_CTLR` layout, and `docs/facts.md` records that whether our kernel runs Secure or Non-secure is not known: the same open question for both ports.
- **The match.** The personality matches an `IOPlatformDevice` by name; how it would match in our catalogue, where the platform expert is matched on the root's `compatible`, was not worked out.

`docs/hardware-boot-plan.md` states the hardware question as both ports meet it: "GIC security state (largest unknown)"; its recommended answer is an `armstub` that starts in EL3 and keeps the kernel in secure EL1, and its fallback is "move the timer to the IRQ path in the kernel", which is the choice our series made.

### Licence

Apache-2.0, stated once, in `LICENSE`; no file carries a header, and there is no `NOTICE`.
A file taken from it keeps no header to preserve: an attribution in ours must name `Inokinoki/xnu-bcm2711-hackintosh` and the commit `5f9dede`, and the licence text is committed with the first patch ported, as ADR 0010 asks.
The Apple files the patches change stay APSL-2.0.

## What we take from each, in order

1. From Inokinoki, patch 0040 (`BCM2711GIC.cpp`, Apache-2.0): the model of an `IOInterruptController` over the GIC-400 on our own tag, to port for 0037 with the changes named above (the board guard, the `reg` of our `/arm-io/gic` node, the timer and the handler left to patch 0021).
2. From Inokinoki, the patches that answer a patch we plan: 0021 (the kernel PRNG, for 0036), 0023 (the boot CPU as an `IOCPU`, for 0038), 0028 and 0029 (SHA-1, SHA-384 and SHA-512, for 0039), 0035 (HFS+ in the image, for 0044), 0038 (an SD card driver, for 0043): a second reading of each, beside ios-sweet's.
3. From Inokinoki, `docs/hardware-boot-plan.md`: the list of where a real Pi differs from QEMU (the GIC's security state, the memory the VideoCore takes, the UART's clock, the seed, the watchdog), to check against our bench notes before a hardware run.
4. From UniXNU, the idea and not the code: Apple's own kernel extensions prelinked from the IPSW's kernelcache with its trust cache, which gives entitlements, APFS, corecrypto and the sandbox at once where 0029 refuses every entitlement; a study for 0045, on a condition not established: that the XNU of tvOS 16.6 can be prelinked the same way.
5. From UniXNU, the Pi 4 port: what it records of the GIC-400 (PSCI only through a UEFI firmware that carries TF-A; an ADT node with an `interrupts` property but no interrupt controller description panics XNU in `IODTGetICellCounts`), and the `mouseos/ArmCpu` GICv2 path, to read once it is cloned.
6. From UniXNU, `docs/xnu/patch-reference.md` and `docs/porting/steps.md`: the subjects a port's patches fall into, and the eight steps of a device, as checklists against our series and our board description.
7. From HakiOS, read only for the kernel: `architecture.md`, `kernel/patches/README.md` (what seven topic patches change in Apple's files), `darwin26-boot.md` (the obstacles between Darwin and its home screen) and `drivers.md` (what each stand-in is asked for); and the rule of its drivers, nothing without a boot argument, a level that only reads, a host test against a model.
8. From HakiOS, under MIT: the form of `bench` (a resident loader that returns the kernel's log, the log followed during a run, a lock between working copies) and of its device packages, as models for our bench and for a description of the Pi 5; never `tools/sapd/` nor the Apple ID and activation pieces.

## Sources

All four are local clones under `third_party/refs/` (ignored by git, `make refs`), read at one commit each; no history was read, the clones being shallow.

- [`oosexgang/hakios-xnu-kernel`](https://github.com/oosexgang/hakios-xnu-kernel), branch `common`, `e72c3edd61e1fde30a1588fabdfb6c00b97b861e` (2026-12-03): `README.md`, `NOTICE.md`, `LICENSES/`, `Kconfig`, `Makefile`, `build.config.*`, `bench`, `MAINTAINERS`, `kernel/README.md`, `kernel/UPSTREAM`, `kernel/patches/README.md`, `arch/arm64/configs/`, the headers of `arch/arm64/kernel/gic_v3_irq.c` and `psci_smp.c`, the heads of `crypto/`, `security/amfi/`, `init/init.c`, `drivers/iokit/MiniFairPlay.cpp`, `tools/sapd/README.md`, `arch/arm64/boot/README.md` and `arch/arm64/boot/dts/README.md`; in `Documentation/`: `README.md`, `layout.md`, `architecture.md`, `building.md`, `kconfig.md`, `features.md`, `drivers.md`, `porting.md`, `images.md`, `darwin26-boot.md` in full, the first lines of `metal-plugin.md`, and the first parts of `qemu.md`, `writing-a-driver.md`, `ram-budget.md`, `troubleshooting.md`.
- [`UniXNU/UniXNU`](https://github.com/UniXNU/UniXNU), `f383c9fad229bee0e9b2161fd05c6eaf78bc858e` (2026-12-04): `README.md`, `LICENSE`, `CONTRIBUTING.md`, `.gitmodules`, `devices.toml`, `components.toml`, `feeds.toml`, `unixnu.example.toml`, `examples/device/board.toml`, `profiles/os/ipados-17.7.11-21H461/profile.toml`, the four `LICENSE` files, `docs/porting/index.md`, `steps.md`, `soc-support.md`, `docs/concepts/boot-chain.md`, `security.md`, and the first part of `docs/concepts/prelink.md`, `docs/xnu/source-and-patches.md`, `patch-reference.md`, `docs/drivers/arm-cpu.md`, `arm-dt-platform.md`, `repositories.md`, `community-native-emmc.md`, and the first parts of `docs/xnu/four-k-page-tables.md`, `docs/reference/configuration.md`, `docs/reference/qemu.md`, `docs/guide/requirements.md`.
- [`lopro104/UniXNU-bcm2711-common`](https://github.com/lopro104/UniXNU-bcm2711-common), `a2b10aac8dced97b5c77c681baa4e6399ef33712` (2026-11-12): its six files in full; the upstream of its `ArmCpu`, [`mouseos/ArmCpu`](https://github.com/mouseos/ArmCpu), was not cloned and not read.
- [`Inokinoki/xnu-bcm2711-hackintosh`](https://github.com/Inokinoki/xnu-bcm2711-hackintosh), `5f9dede44d0ad1db5113491a3fa12c9f0df72396` (2026-11-16): `README.md`, `LICENSE`, `docs/hardware-boot-plan.md`, the first part of `docs/userland-plan.md`, `KDK/README.md`, `loader/main.c` (its GIC part), `tools/pi_adt.py`, `.github/workflows/xnu-8796.141.3-bcm2711.yml`, and `xnu/patches-8796.141.3/`: the file list of each patch, patch 0040 in full, the head of 0041, the first comments of the files that 0021, 0025, 0027, 0034 and 0035 add, and the eleven smallest patches in part.
- Of our repository, for the comparison only: [docs/patches.md](../patches.md), [docs/facts.md](../facts.md), [docs/boot-flow.md](../boot-flow.md), [ADR 0001](../decisions/0001-fresh-repo.md), [ADR 0009](../decisions/0009-bcm2712-backport.md), [ADR 0010](../decisions/0010-port-from-the-ecosystem.md).

<!-- REUSE-IgnoreEnd -->
