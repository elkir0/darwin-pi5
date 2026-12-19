# Building XNU

!!! note "Status"
    Built and run here on 2026-12-05 and 2026-12-06: `xnu-8796.141.3` plus `patches/0001`–`0030`
    compiles, with Xcode alone and no KDK, into the `BCM2712` configuration of the Raspberry Pi 5,
    and boots under QEMU to a first userland process: banner, platform expert, timer interrupt
    through the GIC, a RAM disk as root, a static program as process 1. Not done: IOKit matching
    (it never completes), a root with many files, console input, interrupts for drivers, secondary
    CPUs. No CI job builds it. `STATUS.md` says where things stand.

## Building xnu-12377 (macOS 27 route)

On the branch `macos-27` ([ADR 0022](decisions/0022-macos-27-on-xnu-12377-on-a-branch.md)),
`scripts/build-xnu.sh` builds `xnu-12377.121.6` (macOS 26.5) and keeps its dependencies in
`third_party/xnu-deps-12377/` (gitignored); `third_party/xnu-deps/` stays the frozen route's.
Apple's tree as published, in its arm64 virtual-machine configuration:

```sh
MACHINE_CONFIGS=VMAPPLE scripts/build-xnu.sh --no-patches -j8
# third_party/xnu/BUILD/obj/RELEASE_ARM64_VMAPPLE/kernel.release.vmapple
```

The machine configuration chooses the rest unless it is given: `XNU_PLATFORM=MacOSX` (the macOS
SDK, `PLATFORM=MacOSX`) and `XNU_ARCH=arm64e` for Apple's configurations, `iPhoneOS` and `arm64`
for ours. What the script adds for this tree, beside what Step 2 lists: `RC_DARWIN_KERNEL_VERSION=25.5.0`
(Xcode's SDKs carry no `System.kext` to read it from); a `KDKROOT` of stand-ins made by
`scripts/xnu/deps.sh` (libTrustCache's headers from `xnu-8796.141.3`, the last tree that published
them; two opaque CoreEntitlements V2 types; the four browser-engine entitlement names, taken from
BrowserEngineKit's documentation since the header is not published (Q131); an empty binary
support library); and, through XNU's `CFLAGS_EXTRA`, the warnings
Apple clang 21 raises in the published sources: `-Wreserved-identifier` off, six others kept as
warnings. The script's header lists each with its count.

Status (2026-12-13): everything compiles; the kernel does not link. `makedefs/MakeInc.def`
force-loads the KDK's `System/Library/KernelSupport/lib<machine>.os.<config>.a` for every machine
configuration, and the macOS configuration (`config/MASTER.arm64.MacOSX`) selects neither
`nos_arm_asm` nor `nos_arm_pmap`: the published arm64 assembly and pmap are left to that library.
Without a KDK, 304 symbols stay undefined (228 called by the kernel's code: the context switch,
the cache and copy routines, the PPL pmap; 76 named only by the export lists or the linker's entry
point: `__start`, the IOMMU calls of the pmap, the DART, SART and UAT descriptors,
`IOUnifiedAddressTranslator`). Selecting the published sources is a change to
Apple's configuration, the work of the rebased patches (on `xnu-8796`, patches 0008 to 0013).

Our board configuration selects those sources: with the rebased series
(`docs/patches.md`, "The series on `xnu-12377.121.6`"), the BCM2712 macOS variant links with no undefined
symbol and no warning in our code (2026-12-13):

```sh
MACHINE_CONFIGS=BCM2712 XNU_MACHINE_FLAGS=-DARM64_BOARD_CONFIG_BCM2712 \
    scripts/build-xnu.sh --no-patches -j8 DTV_KEXT_ABI_MACOSX=1
# third_party/xnu/BUILD/obj/RELEASE_ARM64_BCM2712/mach.release.bcm2712
```

## Why macOS

Apple's XNU build requires Xcode, Apple clang, the macOS SDK and Apple's build tools. It does not
build on Linux. The practical options are:

1. **A Mac** — what the bench uses; a full build takes about 92 s on an M4.
2. **GitHub Actions macOS runner** — free for public repositories; not set up here yet.
3. **A macOS VM** — check Apple's licensing; not recommended as the primary path.

The one thing the open build cannot give is the KDK. `scripts/build-xnu.sh` replaces what the
kernel needs from it (Step 2).

## Pin

```text
xnu-8796.141.3
```

This is the iOS 16.6 generation and the closest open-source match for tvOS 16.6. See
`docs/decisions/0003-target-appletv5-3-tvos-16.md`.

## Step 1 — fetch and patch

```sh
scripts/fetch-xnu.sh          # third_party/xnu at the pinned tag
scripts/apply-patches.sh      # patches/ in order
```

`third_party/xnu` is gitignored. Patches are APSL-2.0; keep Apple's notices.

## Step 2 — build (verified)

```sh
scripts/build-xnu.sh -j8                                  # RELEASE ARM64 BCM2837, the default
scripts/build-xnu.sh -j8 MACHINE_CONFIGS=BCM2712          # RELEASE ARM64 BCM2712: the Pi 5
scripts/build-xnu.sh --deps-only                          # only the dependencies
# third_party/xnu/BUILD/obj/RELEASE_ARM64_<machine>/kernel.release.<machine>
```

The script applies `patches/` itself, so it works from a fresh checkout. It needs Xcode, git and
perl, installs nothing and writes nothing outside the repository. `third_party/xnu-deps/`
(gitignored) holds what it fetches and builds; the logs are in `third_party/xnu-deps/logs/`.
`-h` lists the options. Make variables are given as `NAME=VALUE`; one that names a setting of
the script (`KERNEL_CONFIGS`, `ARCH_CONFIGS`, `MACHINE_CONFIGS`, `XNU_ARCH`, `XNU_TARGET`,
`XNU_MACHINE_FLAGS`) can come from the environment or from an argument, and sets it here too.

What stands in for the KDK (`scripts/xnu/deps.sh`):

| The KDK has | Here |
|---|---|
| `availability.pl` | `apple-oss-distributions/AvailabilityVersions`, pinned commit |
| `libfirehose_kernel.a` and its private header | compiled from `libdispatch`'s `firehose_buffer.c`, pinned commit, against the kernel tree's exported headers |
| `libcc_kext.a` | a link to Xcode's own `libclang_rt.cc_kext.a` |
| `Kernel.framework` private headers | an SDK overlay of links to the iPhoneOS SDK (plus the macOS SDK's `Kernel` and `DriverKit` frameworks for `iig`), with an empty directory where the private headers go |

Limits, all observed on the bench Mac (Xcode 27.2, clang 21):

- The kernel carries no CTF: `ctfconvert` and `ctfmerge` are not in Xcode.
- `patches/0001` to `0013` are what makes the published tree compile and link. They stand in for
  sources Apple never published (SART, UAT, the per-SoC tunables, the performance counters) and
  drop from the export list the 35 symbols nothing defines: a kext that needs one of them will
  not link against this kernel. `0014` to `0018` are the first step of the `BCM2712` port
  (Step 3).
- The board configurations compile only for the embedded platform (`PLATFORM=iPhoneOS`), so the
  kernel is named `mach.<config>.<machine>`; the script adds `kernel.<config>.<machine>` as a link.
- `XNU_TARGET=all` (XNU's default, which also builds the kext symbol sets of `config/`) does not
  work: it needs tools Xcode 27 does not ship. The script builds the `build` target only.
- `DEVELOPMENT` and `DEBUG` have not been tried.

## Step 3 — the BCM2712 configuration (first step applied)

**Base it on Apple's in-tree BCM2837 port, not on a third-party RPi4 header.** The pinned tag
already has:

- `pexpert/pexpert/arm64/BCM2837.h`
- `config/MASTER.arm64.bcm2837`
- `MACHINE_FLAGS_ARM64_BCM2837` and `SUPPORTED_ARM64_MACHINE_CONFIGS` in `makedefs/MakeInc.def`
- `#ifdef BCM2837` guards in `osfmk/arm64/start.s`, `osfmk/kern/startup.c`,
  `iokit/Kernel/IOStartIOKit.cpp` and `pexpert/arm/pe_serial.c`

That is the only in-tree example of XNU on a non-Apple SoC. BCM2837 leaves the 4 KiB granule and
carries no `-mcpu`, so clang targets `apple-m1`.

`patches/0014`–`0030` add the board beside it, in three steps (`docs/patches.md` has each one):
the machine configuration (`-mcpu=cortex-a76`, 16 KiB pages, 4 CPUs), a PL011 console that takes
its address from the device tree, three fixes the published tree needs to reach its banner; then
a platform expert, the kernel's random numbers without the crypto module, and the timer's
interrupt through a GICv2 driver; then the pthread kernel component, a RAM disk as root and what
the first process needs. The kernel is still loaded at a base that sits in a 32 MiB block as its
link base does (`0x03000000`; `docs/facts.md`, "Bootstrap image map").

Not done, in the order the boot meets them: IOKit matching, which never completes (two waits of
30 s per boot); a root with many files (mockfs holds one executable); console input; interrupts
for drivers; secondary CPUs. The kernel must also be loaded with `boot_args.deviceTreeP` as a
kernel address (`docs/facts.md`).

### Boot it under QEMU

The `virt` machine stands in for the board: Cortex-A76, GICv2, PL011, and an ADT that the packer
writes for it. The RAM disk is the first userland program, `tools/init/dtv-init`, which the
packer puts behind the kernel and names in the ADT as the root device.

```sh
scripts/build-xnu.sh -j8 MACHINE_CONFIGS=BCM2712
make -C tools/init
.venv/bin/python -m tools.payload pack \
    --kernel third_party/xnu/BUILD/obj/RELEASE_ARM64_BCM2712/kernel.release.bcm2712 \
    --phys-base 0x43000000 --mem-size 0x7D000000 --board virt --ramdisk tools/init/dtv-init \
    --cmdline "debug=0xc serial=3 cpus=1 keepsyms=1 -noprogress rd=md0 allow_static_exec" \
    --out build/xnu-virt/payload.bin
export CROSS_COMPILE="$PWD/hil_tools/cross/bin/aarch64-linux-gnu-"   # a Mac only
make qemu BOARD=qemu-virt-dtb QEMU_EXTRA="-initrd build/xnu-virt/payload.bin"
```

QEMU never exits by itself: run it in the background, read the log, kill it. Do not wait for the
word `FAULT`: the kernel's own line `... VM_PAGER_FREEZER_DEFAULT ...` contains it.

What comes out (QEMU 11.1.0), after the loader's own lines:

```text
BCM2712: GICv2 distributor 0x8000000, CPU interface 0x8010000: up to 288 interrupts, 4 CPU interfaces, security extensions 0; timer interrupt 27 on the IRQ line
Darwin Kernel Version 22.6.0: ...; .../RELEASE_ARM64_BCM2712
...
BSD root: md0, major 1, minor 0
IOSecureBSDRoot: no platform expert has matched; the root device md0 is not authenticated
load_init_program: attempting to load /sbin/launchd
dtv-init: process 1 is running, pid 1, from the RAM disk behind /sbin/launchd
dtv-init: tick 1
```

The root is mounted about 30 s after the kernel's early lines, and process 1 starts 30 s later:
those are the two IOKit waits. Before the patches of the third step the boot ended at the pthread
panic. QEMU's own exception trace (`-d int`) shows the timer IRQ the kernel takes, and deadlines
programmed through the debugger fire on time (`HIL_JOURNAL.md`, E7).

### The newer BCM2712 reference branch

`tansanrao/xnu` branch **`xnu-on-pi`** (head `0c7ff382`, 2026-09-05) already contains a BCM2712
port. It is a **backport reference**, not a base:

- the fork's history is a chain of release snapshots and the port's 23 commits sit on
  `xnu-12377.121.6`, one kernel generation past our `xnu-8796.141.3` tag. (GitHub's "merge base
  `xnu-8796.101.5`, 33 ahead / 2 behind" counts the 10 snapshots in between.);
- it uses a **4 KiB** granule and an **IOKit** GIC driver;
- we keep **16 KiB** pages for tvOS and start with the pexpert GICv2 path.

The older `xnu-on-pi5` branch (RPI4, with `pexpert/arm/pe_gicv2.c`) is on the same snapshots. See
[ADR 0009](decisions/0009-bcm2712-backport.md). Do not cherry-pick either wholesale.

### BCM2837 guards

| Guard | Pi 5 |
|---|---|
| `startup.c`: skip trust-cache init | mirrored, patch 0018 |
| `IOStartIOKit.cpp`: no RTC wait | mirrored, patch 0018 |
| `start.s`: timer routing before the MMU | not mirrored: it is Pi 3 hardware, and the BCM2712 takes its timer through the GIC (not done) |
| `pe_serial.c`: mini UART | replaced by the PL011 driver of patch 0014 |

### The variant at the macOS kext ABI (M4)

`DTV_KEXT_ABI_MACOSX=1` on make's command line compiles the same tree to the layout a macOS kext
expects, and exports the names it binds to (patches 0095 and 0096; `docs/patches.md`):

```sh
MACHINE_CONFIGS=BCM2712 XNU_MACHINE_FLAGS=-DARM64_BOARD_CONFIG_BCM2712 \
    scripts/build-xnu.sh -j8 DTV_KEXT_ABI_MACOSX=1
```

`makedefs/MakeInc.def` then adds `-DDARWIN_TV_KEXT_ABI_MACOSX` to `CFLAGS` and `SFLAGS`;
`libkern/libkern/c++/OSMetaClass.h` sets `APPLE_KEXT_VTABLE_PADDING` 1 and, with it,
`APPLE_KEXT_ALIGN_CONTAINERS` 1; `config/Makefile` adds
`config/Private.arm64.darwintv.exports` to the export lists; `osfmk/kern/kalloc.c` compiles
`kalloc_external()`/`kfree_external()` and the aliases `_kalloc`/`_kfree` name them; and
`bsd/kern/kern_csr_nvram.c` compiles Apple's `csr_check()` — this board's configuration has no
`CONFIG_CSR`.

Since M5 the variant is the kernel built for a macOS userland, and says so in two more places:

- the `quota` option (patch 0098). `SETUP/config/doconf` hands `DTV_KEXT_ABI_MACOSX` to `unifdef`
  (`-D` when make passes `=1`, `-U` otherwise, because unifdef leaves a conditional alone when its
  symbol is unknown), and `config/MASTER.arm64.bcm2712` adds `quota` to `FILESYS_BASE` under it, as
  Apple's `MASTER.arm64.MacOSX` has it. `vfs_quota.c` is compiled, and the fifteen `_dq*`/`_qf_*` names
  macOS's HFS+ kext binds are exported;
- `IOPOL_SCOPE_DARWIN_BG` (patch 0100): `iopolicysys_disk()` answers it, where an embedded kernel says
  `ENOTSUP` (`bsd/kern/kern_resource.c`). `xpcproxy` of macOS 13.5 asserts that it works.

The default build is unchanged by both: its exported set is the same 5,815 names (`nm -g
--defined-only`, diff empty, 2026-12-11).

Two things to know before switching it on:

- **`make` does not track a changed `CFLAGS`.** A build that switches the variable in the same
  `BUILD/obj/RELEASE_ARM64_<machine>` links the previous variant's names (it stops on
  `IOWorkLoop::_RESERVEDIOWorkLoop2() referenced from <initial-undefines>`) — give the variant its
  own object tree, or discard `BUILD/obj/RELEASE_ARM64_<machine>` and `all-kpi.exp` before it.
- **The default build is the embedded one**, and stays byte-for-byte what it was: 5,815 exported
  names, 10,477,440 bytes for `mach.release.bcm2712` (`nm`, diff empty, 2026-12-11).

## Step 4 — pack a payload

The loader expects a `payload.bin`:

```text
header (128 B: magic, version, totals, entry, virt/phys base, mem size,
        ADT/cmdline offsets, nsegs, CRC32)
segment table (nsegs × 40 B)
ADT (aligned 16)
command line (aligned 16, NUL-terminated)
segment data (aligned 16)
```

`tools/payload` is implemented and tested, and packs the built kernel as it is:

```sh
scripts/mkpayload.sh path/to/kernel.release.bcm2837
# or:
python -m tools.payload pack --kernel ... --out build/payload.bin
python -m tools.payload info build/payload.bin
```

The packer takes `virt_base` from the kernel itself, the address of its lowest segment (the one
of the Mach-O header, unless kexts are prelinked below it), and the entry from `LC_UNIXTHREAD`.
It refuses a `--phys-base` that does not sit in its 32 MiB block as `virt_base - 16 KiB` does in
its own: the loader refuses that one too. The loader validates the magic/CRC, prints the payload,
copies the segments to `phys_base + 16 KiB` (`0x03004000` with the default `--phys-base 0x03000000`), patches the ADT,
builds `boot_args` behind it and jumps. Checked under QEMU with the test stub and with the real
`BCM2712` kernel; not on a Pi 5.

## Step 5 — boot

- QEMU `virt` first (`BOARD=qemu-virt-dtb`): done up to process 1 (commands under "Boot it under
  QEMU").
- Pi 5 via TFTP (`docs/network-boot.md`); on the bench, the `hil_tools/` loop (`HIL_JOURNAL.md`).
- Boot args: `debug=0xc serial=3 cpus=1 keepsyms=1 -noprogress`, then `rd=md0 allow_static_exec`
  when the payload carries the RAM disk.
- Success: XNU banner, platform expert, the root mounted, `load_init_program`, then a first line
  from process 1.

## CI on a macOS runner (plan)

1. Add a workflow that fetches `xnu-8796.141.3`, applies `patches/`, and runs
   `scripts/build-xnu.sh`.
2. Run it manually (`workflow_dispatch`) or on a tag.
3. Upload the kernel as an artifact.

The workflow is intentionally not committed yet: `.github/workflows/xnu.yml` only validates that
the patch series applies on Linux, and a failing workflow is worse than no workflow.

## Build-time tips

- Cache `BUILD/obj` between CI runs; an incremental build takes about 7 s.
- Build only the kernel, not the whole SDK.
- Keep host-tool changes out of the XNU rebuild path.
- Always pass an SDK (`SDKROOT=macosx` or the overlay): without one, `xcrun` on the bench Mac
  names a CommandLineTools SDK that is not installed.

## Known unknowns

- Whether `DEVELOPMENT` or `DEBUG` builds with the same patch series.
- Whether the first patch series needs the `iokitcpp`/`libkerncpp` pieces exactly as the phone
  ports use them.
- Whether XNU's `arm_vm_init` accepts the Pi 5 memory map without a high-memory patch.
