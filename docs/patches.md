# XNU patch plan

The repository does not fork XNU. `scripts/fetch-xnu.sh` checks out `xnu-8796.141.3`, and
`scripts/apply-patches.sh` applies `patches/*.patch` in order. Each patch is one logical change.

## Applied series: build (0001–0013)

What it takes to compile and link the published `xnu-8796.141.3` with Xcode 27.2 and no KDK, in
Apple's in-tree `BCM2837` configuration. None of it is Pi 5 work. `scripts/build-xnu.sh` applies
the series and builds; the result is `RELEASE_ARM64_BCM2837`, 9.6 MB, no undefined symbol
(`docs/building-xnu.md`).

| # | Patch | What it does |
|---|---|---|
| 0001 | drop a clang flag Xcode 27 no longer has | `-enable-trivial-auto-var-init-zero-…` out of the kernel's C flags |
| 0002 | disable the warnings clang 21 adds to | `-Wno-*` for the diagnostics this compiler raises on the published code |
| 0003 | ignore `-Wformat` where a printf format reaches `os_log` | `-Wno-format` on those translation units |
| 0004 | declare uio stack buffers with `UIO_STACKBUF` | 12 files of `bsd/` and `security/mac_vfs_subr.c`: the macro the current headers expect |
| 0005 | give the two `reserved10` placeholders separate names | `struct pmap` of `arm64`: the second field shadowed the first |
| 0006 | add the `kernelContent` field of `IORPC` | at the end of the struct, in both copies of the header: the `iig` of DriverKit 440 writes it in the 17 kernel halves it generates. `IOUserServer.cpp` does not (see below) |
| 0007 | ignore `-Wnontrivial-memcall` for `OSDictionary` | `libkern/conf/Makefile.template`: clang 21 checks a `bcopy` as it does `memmove` |
| 0008 | select the arm64 sources the published tree has | `config/MASTER.arm64.bcm2837`: `nos_arm_asm` and `nos_arm_pmap`, not the `ARM_EXTRAS_BASE` objects |
| 0009 | build without Apple's SART, UAT and AMCC | stand-in headers, the AMCC lines removed |
| 0010 | stand in for the unpublished per-SoC tunables | an empty `APPLY_TUNABLES` |
| 0011 | a performance controller with no counters | `kpc.c` built without the counter accessors |
| 0012 | what a SoC does for the kernel, for a core that has none | `osfmk/arm64/kernelsupport.c`: `ml_enable_monitor` is a no-op, the PoC cleanup is a no-op, `pmap_cs_configuration` is 0, no I/O filter write |
| 0013 | export only what the published kernel defines | 35 symbols out of `config/Private.arm64.exports`: nothing in the tree defines them |

Two of these change behaviour and are written down so that they are not forgotten:

- **0006.** `IORPC.kernelContent` is added for `iig`, but `IOUserServer.cpp` still does not set it,
  so a DriverKit call would read a null pointer. No DriverKit driver is in the plan for the Pi 5;
  do not add one without finishing the DriverKit 440 backport.
- **0013.** A kext that needs one of the 35 removed symbols will not link against this kernel.
  The list is in the patch.

## Applied series: board (0014–0034)

The BCM2712 port as it stands, in four steps. The first (0014–0018) goes from a kernel that builds
to one that prints its banner; the second (0019–0021) goes from the banner to `bsd_init`, with
the timer's interrupt delivered by the GIC; the third (0022–0030) goes from there to a first
userland process, started from a RAM disk; the fourth (0031–0034) completes IOKit matching and
gives the RAM disk a file system with many files. Each patch from 0016 on answered a panic, a hang
or a wait, measured under QEMU.

| # | Patch | What it does |
|---|---|---|
| 0014 | a polled PL011 console that takes its address from the device tree | `pexpert/arm/pe_serial.c` and a new `pexpert/pexpert/arm/pl011.h`, compiled when a board defines `PL011_UART`: the console is the first node whose `compatible` is `arm,pl011`, its `reg` an offset into the SoC; 8N1 with the FIFOs, the baud divisor inherited from the firmware; polled, no interrupt |
| 0015 | the BCM2712 machine configuration | `makedefs/MakeInc.def` (`-mcpu=cortex-a76`), `osfmk/arm64/proc_reg.h` (64-byte cache lines), a new `pexpert/pexpert/arm64/BCM2712.h` (`__ARM_16K_PG__`, `PL011_UART`, `NO_MONITOR`), `board_config.h` (`MAX_CPUS 4`), and a new `config/MASTER.arm64.bcm2712`: the options of `MASTER.arm64.bcm2837` without `no_printf_str` |
| 0016 | keep the zones of a size class within the array | `osfmk/kern/kalloc.c`: a size class gets at most 31 zones; the published code asserts it and writes past the array otherwise |
| 0017 | corecrypto random without a crypto module | `libkern/crypto/corecrypto_rand.c`: the four random entry points fall back to `read_frandom()` when no table is registered |
| 0018 | skip the trust cache runtime and the RTC wait | the two `BCM2837` guards of `osfmk/kern/startup.c` and `iokit/Kernel/IOStartIOKit.cpp` take `BCM2712` too |
| 0019 | a platform expert in the kernel | `iokit/Kernel/arm/BCM2712PlatformExpert.cpp`, an `IODTPlatformExpert`, with its entry in `iokit/KernelConfigTables.cpp`: matched by the root `compatible`, `brcm,bcm2712` and `linux,dummy-virt`. Its `start()` announces the CPU count with `ml_set_max_cpus()` |
| 0020 | the early DRBG stays the generator | `osfmk/prng/prng_random.c`: `read_random()` and `write_random()` use it when no PRNG was installed, with interrupts masked around it |
| 0021 | GICv2 brings the timer's interrupt to `rtclock_intr()` | `pexpert/arm/pe_gicv2.c`, called from `pe_arm_init_interrupts()`: the controller and the interrupt come from the device tree; one handler for every IRQ of the boot CPU |
| 0022 | the kernel half of libpthread in the kernel image | `bsd/pthread/pthread_static.c` calls `pthread_start()` at start-up for the boards without kexts; `scripts/xnu/deps.sh` builds it from Apple's published libpthread, at `libpthread-514.100.2` |
| 0023 | no TCP Fast Open without the crypto module | `bsd/netinet/tcp_subr.c`: without the module there is no key, so Fast Open stays off |
| 0024 | mockfs builds for the boards without kexts | `config/MASTER` (`MOCKFS` under `nos_arm_pmap`) and three build fixes |
| 0025 | a RAM-disk root when no platform expert has matched | `iokit/bsddev/IOKitBSDInit.cpp`: `IOSecureBSDRoot()` no longer dereferences a NULL platform expert; the memory device `rd=` names is mounted, logged as not authenticated until 0032; any other root is a panic |
| 0026 | SHA-256 from the kernel's own corecrypto | `libkern/crypto/corecrypto_sha2.c`: the three `SHA256_*` functions use `ccsha256_di()` when no table is registered |
| 0027 | no memory-backed shortcut on a 64-bit kernel | `bsd/miscfs/mockfs/mockfs_vfsops.c`: the shortcut was written for a 32-bit kernel with 4 KiB pages |
| 0028 | a static executable under `allow_static_exec` | `bsd/kern/mach_loader.c`: a RELEASE kernel refuses static executables; that boot-arg lets one through |
| 0029 | an AMFI interface for the boards without its kext | `bsd/kern/amfi_static.c`: no entitlement, ever; a program that carries any is refused at exec |
| 0030 | the core of BCM2712 enforces PAN | `pexpert/pexpert/arm64/board_config.h` declares `__ARM_PAN_AVAILABLE__`, so `copyio()` clears PAN around its copies |
| 0031 | the keys a resource root has matched, without the kexts | `iokit/Kernel/IOService.cpp`: `doServiceMatch()` takes the property keys of IOResources when no personality matches, so a wait on `IOResourceMatched` is answered |
| 0032 | the expert of BCM2712 registers itself | `iokit/Kernel/IOPlatformExpert.cpp`: on BCM2712, `start()` calls `registerService()` |
| 0033 | the kernel's own MD5 without the crypto module | `libkern/crypto/md5.c` (new), `corecrypto_md5.c`, `crypto_internal.h`: `MD5Init`, `MD5Update` and `MD5Final` work when no table is registered |
| 0034 | the MS-DOS file system in the kernel image | Apple's msdosfs.kext sources (`msdosfs-529.80.4`) in `bsd/msdosfs/`, wrappers in `bsd/miscfs/msdosfs/`, tried before mockfs at root |

What these change, beyond making the kernel boot:

- **0015.** The RELEASE kernel keeps the strings of `printf()` (about 45 KB). A stock RELEASE
  kernel prints nothing of its own; `kprintf()` stays silent either way.
- **0015.** The cache line size, the CPU count and the cluster count are hard-coded for the SoC
  (`MMU_CLINE 6`, `MAX_CPUS 4`, `MAX_CPU_CLUSTERS 1`); only the addresses come from the device
  tree.
- **0016.** The types of a size class beyond its 31 zones get no zone of their own: one hardening
  of kalloc types is weaker on this kernel than its policy asks.
- **0017, 0020.** The kernel's random numbers come from the corecrypto HMAC DRBG behind
  `early_random()`, never from the crypto module's generator, and `cc_rand_generate()` answers
  "no crypto". Its seed is what the loader puts in `/chosen/random-seed`, and the loader
  builds those bytes from the counter and an xorshift. Until 0035 that DRBG was the generator
  for the whole life of the kernel, with interrupt masking as its only lock, which holds for one
  CPU, and nothing fed it the entropy the kernel collects except callers of `write_random()`.
  0036 gives the kernel a PRNG of its own (the note under 0036, below).
- **0018.** No trust cache, so nothing is trusted by signature; no wait for an RTC, so the
  calendar starts without one.
- **0019.** One class for two machines, the Pi 5 and QEMU `virt`: nothing it does differs, the
  addresses being in the tree. It announces as many CPUs as the tree has, so it is right only
  with `cpus=1`.
- **0021.** Only the boot CPU's interface is brought up and only the timer is enabled; every
  interrupt a firmware left enabled is disabled, and its pending and active state cleared. The
  timer is taken as an IRQ, not a FIQ (note of 2026-12-05 under ADR 0009). An interrupt the
  handler does not expect is acknowledged and counted, not disabled.

- **0022.** The pthread function table is linked into the kernel image, from a libpthread chosen
  by date and by what compiles against this tree (`libpthread-514.100.2`); whether it is the
  pthread of iOS 16.6 is not established.
- **0023.** `net.inet.tcp.fastopen` stays a plain integer: set by root on a kernel without the
  crypto module, the next Fast Open cookie panics.
- **0025.** The RAM disk of `rd=md0` is never authenticated: it is what the loader copied, checked
  by a CRC32.
- **0026.** SHA-384 and SHA-512 still need the crypto module.
- **0028.** Under `allow_static_exec` the kernel runs any well-formed arm64 static executable.
- **0029.** The largest relaxation of the series. A program without entitlements runs whatever
  signed it: no MAC policy is registered for the signature, so no trust is looked up. Before the
  patch the kernel crashed at the same place; nothing validated signatures then either. A program
  with any entitlement is refused; the trust-cache and CoreEntitlements entry points stay NULL, so
  a path that needs one panics.
- **0030.** PAN stays enforced; the kernel reaches a process's memory only from `copyio()`. The
  Cortex-A76 has it, and QEMU's model enforces it; the Pi 5's own `ID_AA64MMFR1_EL1.PAN` has not
  been read.
- **0031.** Not guarded by a board: the code is in every kernel built from the tree, and runs
  when the catalogue has no personality for a resource root, which is every pass of it in a
  kernel that boots without the kexts.
- **0032.** Since it the root is mounted unauthenticated without the line that said so at the
  mount: the expert says it once, when it registers. Nothing checks the root device.
- **0033.** MD5 is not a signature here: the digest gives an MS-DOS volume its UUID
  (`msdosfs_generate_volume_uuid()`) and feeds the transforms of `ah_core.c`. SHA-1, SHA-384 and
  SHA-512 still need the crypto module.
- **0034.** A FAT volume keeps no permissions, so every file of it has mode 0755 and owner 99:99
  (`msdosfs_getattr()`): any file is executable, by anyone. The root is read-only, as every root
  is (`vfs_rootmountalloc_internal()`), and nothing of the volume is verified. The image needs a
  `/dev` directory, where devfs mounts: without it nothing opens `/dev/console`.

Left alone on purpose: the `start.s` block that routes the Pi 3's timer. It is Pi 3 hardware
init, and the BCM2712 takes its timer as a GIC interrupt.

Not left alone on the bench either: the same file enables FP/SIMD with one write to `CPACR_EL1`
and no context synchronization event after it (`osfmk/arm64/start.s:763`), and on the Pi 5 the
kernel of `patches/0001`–`0030` printed nothing in nine boots. The loader enables FP/SIMD before
the jump since `bcf4ffc`. Since 0035 the kernel makes the event itself; QEMU boots with it or
without it. The bench validated it on 2026-12-06: with a loader built from `73c66c7`, which
makes no write to `CPACR_EL1`, the kernel of 0035 printed its banner and ran process 1
(`logs/uart_20261206-104044.log`; `docs/facts.md`, "FP/SIMD at the kernel's entry").

Result under QEMU (`docs/building-xnu.md`), QEMU 11.1.0, the `virt` machine with `-cpu cortex-a76`:

```text
BCM2712: the platform expert is registered; nothing answers SecureRootName, so no root device is authenticated
BSD root: md0, major 1, minor 0
load_init_program: attempting to load /sbin/launchd
launchd: 0 of 4 programs failed; adopting what is left
dtv-sh: the programs of the image, one to a line; a word without a slash
dtv#
```

The RAM disk is `tools/init/rootfs.img`, a FAT volume made by `tools/init/mkrootfs.sh`. The
`/sbin/launchd` of the image runs four test programs (`fork`, `exec` of a second program, a pipe,
three threads) and then starts `/bin/dtv-sh`, the shell of the serial console. Process 1 starts at
0.48 s, and the prompt is up at 0.55 s; before 0031 and 0032 process 1 came at 60.3 s. A RAM disk
that holds the bare executable `tools/init/dtv-init` still boots, through mockfs, with process 1
at 0.41 s. Console input is no longer a patch: it is the boot argument `serial=3`.

## Applied series: ported from the ecosystem (0035–0038)

From 0035 on, each kernel change is first looked for in the series of `ios-sweet` and of
`Inokinoki/xnu-bcm2711-hackintosh`, and ported when it is there
([ADR 0010](decisions/0010-port-from-the-ecosystem.md)). A port names its upstream patch in its
commit message and in the provenance table of `patches/README.md`, and keeps its notice.
0037 and 0038 come from a third source, the kit XnuPrelink of UniXNU, for the road of
[ADR 0011](decisions/0011-the-root-for-tvos-two-roads.md).

| # | Patch | What it does | Ported from |
|---|---|---|---|
| 0035 | a context synchronization event after the FP/SIMD enable | `osfmk/arm64/start.s`: an `isb sy` right after the write to `CPACR_EL1` in `common_start`, on the path of the boot CPU and of every CPU that `start_cpu` brings up. QEMU boots with it or without it; the bench validated it on 2026-12-06, with a loader that leaves FP/SIMD disabled | — (ours). xnu-on-pi enables FP/SIMD in its own loader too (`loader/start.S`) and has no fix on the kernel's side |
| 0036 | a PRNG of the kernel's own | `osfmk/prng/prng_random.c` and `entropy.c`, for `BCM2837` and `BCM2712`: at `EARLY_BOOT`, first rank, the built-in HMAC-SHA256 DRBG is registered as the kernel PRNG through `register_and_init_prng()`, with `entropy_provide()` as its entropy callback and one mutex for every CPU; `entropy_provide()` no longer waits for the crypto module | ios-sweet 0014, `sweet-kernel-hmac-prng` (MIT) |
| 0037 | a sparse index of the headers of a native prelink | `osfmk/kern/kalloc.c` and `config/Private.exports`: `kalloc_type_view_parse()` walks a sparse `__PRELINK_TEXT` through a section `__macho_list` that lists the headers of the kexts, instead of kext after kext, and panics on a malformed one. `kalloc_sparse_prelink_index_version` is the mark the kit looks for among the kernel's exports. A kernel without the section takes the old walk | XnuPrelink `xnu-10063.141.1-sparse-index.patch` (BSD-2-Clause-Patent) |
| 0038 | an early security initializer for a native prelink | `libkern/c++/OSKext.cpp` and `config/Private.exports`: `OSKext::start()` calls, after the module start function, the address that a prelinked security extension declares as `_NativePrelinkEarlySecurityInit`; five conditions are checked first and a breach is a panic. `native_prelink_security_init_version` is the kit's mark for that. No kext carries the property unless the kit is asked for one | XnuPrelink `xnu-10063.141.1-security-init.patch` (BSD-2-Clause-Patent) |

What these change:

- **0035.** The kernel enables FP/SIMD itself, the way the loader has since `bcf4ffc`: the write,
  then the event. Under QEMU nothing else changes, since QEMU takes the write without the event.
  On the Pi 5 the cause of the nine silent boots was read from memory dumps, never captured
  (`docs/facts.md`, "FP/SIMD at the kernel's entry", confidence B). The bench gave the proof on
  2026-12-06: with the loader built from `73c66c7`, which predates its own write and makes
  none, the kernel of this patch printed its banner at boot +25.8 s and ran process 1
  (`logs/uart_20261206-104044.log`). A secondary CPU takes the same path (`start_cpu`
  branches to `common_start`) with the `CPACR_EL1` of its own, where the workaround of the
  loader does not reach: this is why 0042 lists 0035 among its dependencies.
- **0036.** What changes for random numbers on this kernel:
  - A PRNG is installed from `EARLY_BOOT` on. `random_cpu_init()` no longer panics on a
    secondary CPU, and `read_random()` takes a mutex instead of masking interrupts for the whole
    call.
  - The generator is still the HMAC-SHA256 DRBG of the kernel image, and its seed is still the
    SHA-256 of the 64 bytes the loader puts in `/chosen/random-seed`, which the loader builds
    from the counter and an xorshift. No entropy source was added.
  - Two things reseed it: `write_random()`, and the entropy the kernel collects itself, which the
    early DRBG never saw. `entropy_collect()` takes a timebase sample at the end of every IRQ
    (`sleh_irq()`), and the refresh that `read_random()` does before each generation offers the
    samples to the DRBG, once 1024 of them have passed the filter and the health tests of the
    collector and 256 more have come. Nothing measures how much entropy a timer sample holds on
    this board: the source of the board is 0046.
  - The two entry points of 0017 that draw, `crypto_random_uniform()` and
    `crypto_random_generate()`, go to the kernel PRNG now, through `read_frandom()`. Their one
    caller in the tree is the slot pick of kmem (`kmem_get_next_slot()`), which runs with the
    kernel map locked; `kmem_get_new_chunk()`, in the same path, already takes the mutex
    `kmem_meta_lock()` under that lock.
  - One mutex for every CPU, and the generator may block. That is the contract the tree states
    for `early_random()` once the kernel PRNG is installed ("this function acquires a
    per-processor mutex"); the generator of the module has a mutex per generator, so that CPUs
    draw at the same time (`cckprng.h`), where this one has a single one. The boot under QEMU
    passes with one CPU; with secondary CPUs (0042) the callers of `early_random()` and
    `read_frandom()` that hold a spin lock are to be traced.
  - A failed entropy health test is a panic, as in the upstream patch.
  - `g_crypto_funcs` stays NULL: `cc_rand_generate()` still answers "no crypto", and SHA-1,
    SHA-384 and SHA-512 still need the module (0043).
- **0020** is superseded by 0036: from the registration on, the fallbacks of 0020 in
  `read_random()` and `write_random()` are dead code. 0020 stays in the series; it is removed in
  its own commit, with the boot that proves the replacement, as ADR 0010 asks.
- **0037, 0038.** The two kernel patches of XnuPrelink, the kit of UniXNU that prelinks the kexts
  of a kernelcache into a kernel built from source
  ([ADR 0011](decisions/0011-the-root-for-tvos-two-roads.md), gate B0). The code is theirs as it
  is; what each patch adds is one line in `config/Private.exports`. A RELEASE kernel of this tree
  links with an export list, `all-kpi.exp`, built from the `config/*.exports` files
  (`makedefs/MakeInc.def`); a DEVELOPMENT kernel has none, and UniXNU builds its own in
  DEVELOPMENT (`docs/guide/build-kernel.md` of its repository). The kit looks for the two
  constants among the exports of the kernel and refuses one that lacks them. Built without the
  line, the kernel of 0037 kept the constant private in `mach.release.bcm2712.unstripped` and had
  no such symbol in `kernel.release.bcm2712`.
  - 0037 lets `kalloc_type_view_parse()` read the kexts of a sparse `__PRELINK_TEXT`. The kit
    keeps only the kexts a root set needs, each at its offset inside the original coalesced
    segment, so the old walk stops at the first gap and the kexts behind it lose their kalloc
    types. A kernel without `__macho_list` takes the old walk.
  - 0038 gives a security extension of the prelink a call it can ask for before `mac_late` is
    set. Nothing in the series asks for one: the address UniXNU names in its profile belongs to
    the kernelcache of iPadOS 17.7.11.
  - Neither changes a kernel that boots without kexts: the image gains 48 bytes of link edit
    with 0037 and 56 more with 0038.

Both boots under QEMU end as the board series does; 0036 adds one line to the console:

```text
kernel PRNG: the HMAC-SHA256 DRBG of the kernel image, under one mutex
```

The kernels of 0037 and 0038 were booted the same way on 2026-12-06 (QEMU 11.1.0, `virt`,
`cortex-a76`), with the FAT image of the run of 0036 and with the bare `dtv-init`. Their logs
differ from those of 0036 by the banner, the size of the payload and of the link edit, one timing
line, the holes the VM bootstrap reports and the numbers of the threads: 106 serial lines with
the FAT image, 79 with `dtv-init`, and in both the line of the PRNG and of process 1, the prompt
of the shell with the first and the ticks with the second. The kernel is 10,234,000 bytes with
0037 and 10,234,056 with 0038, against 10,233,952 with 0036.

### The kit on the host (gate B0)

Run on 2026-12-06 with XnuPrelink at `34c8064`, on `kernel.release.bcm2712` of 0038 and the
decoded kernelcache of tvOS 16.6, by the plain path and with the slide `-0x1000000`. The prelinked
images stay outside the repository, as the IPSW does. No image was booted: the kit calls each one
"experimental candidate, runtime unqualified".

| Roots | Result |
|---|---|
| APFS | emitted: 8 kexts and the 7 kernel interfaces, 12,110 pointer sites, none unresolved |
| APFS, corecrypto, the zlib compressor, IOStorageFamily | emitted: 9 kexts, 7 interfaces, 12,856 sites (5,693 inside the kexts, 7,163 into 1,022 addresses of the kernel), none unresolved; 37,101,568 bytes |
| the four and AMFI, sandbox, IOHIDFamily, IOSurface | emitted: 17 kexts, 7 interfaces, 34,707 sites, none unresolved; 37,244,928 bytes |
| the six and AppleSEPKeyStore, IOMobileGraphicsFamily, AppleARMPlatform, IOStorageFamily | stops: "External PC-relative encoding at 0xfffffff0065511cc", in `com.apple.kec.Libm`: a table of 16-byte constants in `__TEXT_EXEC`, whose first word repeats four times at a stride of 16 bytes and reads as an `ADRP` |
| the 31 roots of the profile of UniXNU | stops: "Missing declared dependency com.apple.iokit.IOGPUFamily": the cache has no such kext |
| the same 31 without it | stops where the ten do |
| every entry of the cache | stops: "Codeless component must contain personalities and no executable fields", on `com.apple.driver.usb.AppleUSBHostPlatformProperties` |

The gate passes on the second row. With the slide `-0x1000000` the four kext segments lie below
the Mach-O header; asked for `0x2300000`, the kit emits the same two APFS sets with every kext
segment above the kernel, where the header is in the lowest segment again.

The second image is the one to boot. Read in the source, and in the boots of gate B1 for its first
part: the kernel takes its Mach-O header as the base of its region when bit 31 of the header's
flags is clear, and takes what lies below the header out of the memory size (`osfmk/arm64/start.s`,
the comment "to account for physical memory preceeding xnu Mach-O header"); the kernel ran with
its header at `0xfffffff007004000` as that base, and nothing went below it, where
`ml_static_vtophys()` panics. `__PRELINK_TEXT` is read from the load commands
(`osfmk/arm64/arm_vm_init.c`). The images of the kit have the bit clear. The loader's own
`payload_validate()`, run on the host on a payload of each slide, accepts both; by its code as
read, the rest of the loader needs no change for the image of the positive slide, and no change of
it can give the kernel the other.

### On the bench

Two runs of the coordinator on 2026-12-06, one per kernel, quoted from their logs (`logs/` is
not in git). The loaders are those named by the notes of the runs.

| Patch | Log | Kernel | Loader |
|---|---|---|---|
| 0035 | `logs/uart_20261206-104044.log` | `xnu-8796.141.3-2-g94441dc` | built from `73c66c7`, before its own write to `CPACR_EL1` (`bcf4ffc`) and linked for `0x80000` |
| 0036 | `logs/uart_20261206-104318.log` | `xnu-8796.141.3-3-g5baf519` | the frozen loader `c4f66d4e` |

```text
0035, banner at boot + 25.804 s
Darwin Kernel Version 22.6.0: Sun Dec  6 10:14:44 AST 2026; builder:xnu-8796.141.3-2-g94441dc/BUILD/obj/RELEASE_ARM64_BCM2712
vm_page_bootstrap: 60779 free pages, 917 wired pages, (up to 0 of which are delayed free)
dtv-init: process 1 is running, pid 1, from the RAM disk behind /sbin/launchd
dtv-init: tick 12

0036, banner at boot + 27.027 s
Darwin Kernel Version 22.6.0: Sun Dec  6 10:29:47 AST 2026; builder:xnu-8796.141.3-3-g5baf519/BUILD/obj/RELEASE_ARM64_BCM2712
vm_page_bootstrap: 60778 free pages, 918 wired pages, (up to 0 of which are delayed free)
kernel PRNG: the HMAC-SHA256 DRBG of the kernel image, under one mutex
dtv-init: process 1 is running, pid 1, from the RAM disk behind /sbin/launchd
dtv-init: tick 11
```

Neither log has a panic. The kernel of 0035 ran process 1 at boot + 26.0 s and reached its
twelfth tick at + 48.0 s. The kernel of 0036 printed the line of the PRNG at boot + 27.1 s, ran
process 1 at + 27.4 s and reached its eleventh tick at + 47.2 s. It wires one page more than
the kernel of 0035, the page its `__DATA` gained. The first ticks of the log of 0036, the
sixtieth to the sixty-second, are the kernel of 0035, still running before the power cycle of
that run.

## Applied series: the upper bank (0039)

Ours: no port of the ecosystem has it. The design is the one [Q37](open-questions.md) records, of
2026-12-06: this XNU manages one range without a hole, so the loader widens the window of a board
whose RAM is not one range to the top of its highest bank, and the kernel withholds what the
window holds that it must not use. The contract is the property `/chosen/reserved-ranges` of the
ADT: at most eight pairs of little-endian u64 (`start`, `length`), sorted, on 16 KiB pages, the
pairs in use first and the others zero. `tools.payload pack --upper-bank` writes it empty: the
mark of a payload whose kernel withholds. A payload without the property keeps the window of
before, so no older kernel is ever given the hole between two banks.

| # | Patch | What it does | Ported from |
|---|---|---|---|
| 0039 | the RAM the loader withholds is never released to the free lists | `osfmk/arm/pmap/pmap.c`: `pmap_reserved_ranges_init()` reads the property once, from `initialize_ram_ranges()`, with `SecureDTLookupEntry()` and `SecureDTGetProperty()`, the reader `arm_init.c` uses for `/chosen/dram-base`; `pmap_is_bad_ram()`, false for every page until now, answers for the pages of those ranges. `osfmk/vm/vm_resident.c`: in `pmap_startup()` such a page keeps its `vm_page`, marked `vmp_error` as a retired page is, is not written by `fill=` and is released by neither loop, so it stays wired; `pmap_steal_memory()` panics on one; `vm_page_bootstrap` prints `reserved ranges: N, P pages withheld` when there is one | — (ours) |

What it changes:

- The number of a page is its index in `vm_pages[]` plus `vm_first_phys_ppnum` on this arm64
  (`VM_PAGE_GET_PHYS_PAGE`), and `struct vm_page` carries none: a page cannot be skipped, only
  kept out of the free lists. `vm_himemory_mode` is TRUE, so the pages are released in the first
  loop of `pmap_startup()`, not in the do-while one might take for the release loop: the first is
  guarded by the predicate and the second by the mark.
- The loader refuses a withheld range that starts within 64 MiB above the end of `boot_args`
  (`FDT_WITHHELD_CLEARANCE`): the page-indexed tables of `pmap_data.c` and the early steals come
  up from there in one piece, and would not step around a hole. Under QEMU, with a window of
  0xfd000000, 1,011 pages (15.8 MiB) are taken above the image and its RAM disk before the free
  lists exist, 505 with the window of 2 GiB.
- Without the property, or with it all zero, nothing changes: the predicate answers false for
  every page, as it did, and no line is printed. On another architecture `VM_PAGE_WITHHELD` is
  FALSE, so the shared file gains no symbol.

The loader prints the ranges next to `mem:` and `ram end:` (`bootloader/src/fdt.c`,
`fdt_withheld()`): one `fdt:     withheld 0xstart+0xsize` line per range, then
`fdt:     withheld N ranges, P pages`; or the line of a refusal,
`fdt:     withheld refused 0xstart+0xsize: within 0x4000000 of the image`.

The boots under QEMU (QEMU 11.1.0, `virt`, `cortex-a76`, 2026-12-06), with the FAT image of
`tools/init/rootfs.img`, the kernel of 0039 and the loader built from the tree of this change. All
five reach `dtv# `. T2 and T3 were run again with a payload packed by `tools.payload pack
--upper-bank` itself, and the 2 GiB guest without the property with a payload packed by the changed
tool without the option: the same lines and the same counts.

| Run | Guest | Payload | Window | Withheld | `vm_page_bootstrap` |
|---|---|---|---|---|---|
| T1 | 2 GiB | without the property | 0x7d000000 | none | 125808 free pages, 2192 wired pages |
| T1 | 4 GiB | without the property | 0x7d000000 | none | 125808 free pages, 2192 wired pages |
| T2 | 4 GiB | with the property, `--mem-size 0xfe000000` | 0xfd000000 | none | 256374 free pages, 2698 wired pages |
| T2 | 2 GiB | the same | 0x7d000000 | none | 125808 free pages, 2192 wired pages |
| T3 | 4 GiB | the same, a synthetic tree | 0xfd000000 | 4 ranges, 259 pages | 256115 free pages, 2957 wired pages |

T1 is what the kernel of 0038 prints with the loader before this change and the same payload,
125808 free pages and 2192 wired pages, the 0x7d000000 of the window: the three upper gigabytes
of the guest change nothing without the property. In T2 the free and the wired pages are 259,072
in all, the 0xfd000000 of the window. The tree of T3 has a `/reserved-memory` child aligned
(`0x70000000+0x1234`), one unaligned (`0x70008001+0x37`), one below the base, one of length 0, a
reservation in the reservation block (`0x90001000+0x1000`) and a region of 4 MiB at `0x80000000`
with 55 bytes of the firmware inside it. The loader prints `0x70000000+0x4000`,
`0x70008000+0x4000`, `0x80000000+0x400000` and `0x90000000+0x4000`, then `4 ranges, 259 pages`,
and the kernel prints `reserved ranges: 4, 259 pages withheld`: 259 fewer free pages and 259 more
wired pages than T2, exactly the pages of the ranges.

QEMU cannot be given two banks: `arm_load_dtb()` (`hw/arm/boot.c` of QEMU 11.1.0) nop's every node
named `memory` or `memory@...` of a `-dtb` tree and adds `/memory@<RAM base>` with the cells of
the root. The hole of the bench is a reserved region in T3; the gap between two banks is that of
the host tests of the reader (`tests/test_loader_fdt.py`, the two boot modes of the bench and a
model that 300 random trees are checked against).

The kernel's end of the contract also runs on the host (`tests/kernel_ranges_host.c`,
`tests/test_loader_fdt.py`): the reader and the predicate are copied out of the patch as they stand
and built with the loader's walker of the ADT (`bootloader/src/adt.c`), which writes in the tree the
packer builds the ranges the loader named, on the bench, on the regions of T3, on a gap above 4 GiB
and on one random tree in ten. A first version of the reader compared the 128 bytes of the property
with the 64 bytes of its table and withheld nothing: T3 showed it under QEMU, and that test fails on
it.

### On the bench (2026-12-06, 12:50)

`build/netboot/pi5-q37` over the network (`logs/uart_20261206-124956.log`, power on at 12:50:04.6):
the loader prints `mem:     0x00000000fd000000`, `ram end: 0x0000000100000000`,
`fdt:     withheld 0x000000003f400000+0x0000000000c00000` and `fdt:     withheld 1 range, 768 pages`;
the kernel (`xnu-8796.141.3-6-g9f01424`) prints `vm_page_bootstrap: 255606 free pages, 3466 wired
pages` and `reserved ranges: 1, 768 pages withheld`, then `launchd`, the four programs and the
shell, where `dtv-fork`, typed from the Mac, ran. Free and wired sum to 259,072, the whole window:
4.2 times the 60,778 free pages of the window of 964 MiB.

## Applied series: the native prelink (0040)

Ours: no port of the ecosystem has it, and [ADR 0011](decisions/0011-the-root-for-tvos-two-roads.md)
needs it for gate B1. The image that the kit XnuPrelink emits with a positive slide keeps the four
coalesced segments above the kernel, and `__PRELINK_INFO` just above the segments of the kernel,
so below them. The kernel took the end of `__PRELINK_INFO` as the top of its slid window, and
`ml_static_slide()` answers 0, not the address, outside that window
(`osfmk/arm64/machine_routines.c`); `OSKext::slidePrelinkedExecutable()` gives it the address of
every segment and section of each prelinked kext's header (`libkern/c++/OSKext.cpp`). The
addresses became 0, and `OSKext::validateKextMapping()`, which looks for the segment of the kext
that holds `kmod_info->start`, refused every kext.

| # | Patch | What it does | Ported from |
|---|---|---|---|
| 0040 | the slid window reaches the kexts a prelink keeps above `__PRELINK_INFO` | `osfmk/arm64/arm_vm_init.c`, `arm_vm_prot_init()`: `vm_kernel_slid_top` is the highest end among `__PRELINK_INFO` and the four coalesced segments that have a size, where it was the end of `__PRELINK_INFO`. `vm_kernel_slid_base` is not touched | — (ours) |

What it changes:

- Nothing in a kernel without kexts: the four segments are empty there and are not counted.
- Nothing in a kernelcache of Apple's layout, where `__PRELINK_INFO` is the highest of the five:
  the window of the kernelcache of tvOS 16.6 is `[0xfffffff005798000, 0xfffffff007cf8000)` with
  either rule, and holds every prelink segment.
- In the image of the kit slid by `0x2300000`, the window was `[0xfffffff007004000,
  0xfffffff007a6f000)` and is `[0xfffffff007004000, 0xfffffff009df0000)`: `__PRELINK_TEXT` begins
  at `0xfffffff007a98000` and `__PRELINK_DATA` ends at `0xfffffff009df0000`.

### Under QEMU (gate B1)

Two boots on 2026-12-06 under QEMU 11.1.0 (`virt`, `gic-version=2`, `cortex-a76`, `-smp 4`,
2 GiB, `cpus=1` on the command line), with the image of the second row of the table of gate B0 at
the slide `0x2300000` (9 kexts, 7 interfaces, 12,856 sites, 37,101,568 bytes), packed with
`tools.payload pack` on the bases of the runs of 0036 (phys `0x43000000`, mem `0x7D000000`, the
RAM disk `dtv-init` as root, `rd=md0`) and booted by the loader of the coordinator's script. The
two payloads differ by their kernel only: packed again from the image of the first boot, the
command gives its payload byte for byte.

| Kernel | What the serial line shows |
|---|---|
| 0038, `xnu-8796.141.3-5-g1101aca` | every kext refused before its module start: "Kext com.apple.kec.corecrypto module start pointer is outside of kext range (start 0xfffffff00812746c - kext starts at 0xfffffff007abadc0)", and the same line for CoreAnalyticsFamily, AppleFSCompressionTypeZlib and AppleEffaceableStorage |
| 0039 and 0040, `xnu-8796.141.3-7-g854cbeb` | no line of that kind. `com.apple.security.AppleImage4` ran its module start, which prints "Darwin Image4 Validator Version 5.0.0", then `panic(cpu 0 caller 0xfffffff00814022c): failed to get crypto algorithm: 2` |

The two numbers of the first line were right: the start lies in the `__TEXT_EXEC` of corecrypto,
`0xfffffff0080df000+0x4867c`, and each is the address of the kernelcache of tvOS 16.6 plus the
slide. The pointers were right and the window was wrong.

The panic is not a drift between `xnu-8796.143.1` and `xnu-8796.141.3`. The caller is in the
`__TEXT_EXEC` of AppleImage4, `0xd22c` into the segment, on the path of the module start function of
the kext (`0xfffffff00814039c` in the image). The function at `0xfffffff00813ffd0` reads `/chosen`:
with no `use-ddi-secure-boot` set there, it must find `crypto-hash-method`, a string that names a
digest, `sha1` or `sha2-384`; the property reader of the kext answers 2 when the node has no such
property, and the function calls `panic()` with that number. The ADT of the packer has no
`crypto-hash-method`. The device tree of the IPSW (`DeviceTree.j42dap`) has it in `/chosen`, with
the value `sha1`, and has neither `use-ddi-secure-boot` nor `allow-ecid-mismatch`.

So a prelinked kext had run its module start, which the first boot never reached. On that panic
the decision of the coordinator: the tree of the IPSW explains it, not the drift of
`xnu-8796.143.1`, so the gate continues, and only with what the tree of the IPSW carries.

Three more boots, with the kernel of 0040 and the same image. Each payload packs an ADT whose
`/chosen` carries more (`tools/adt/adt.py`, `CHOSEN_OF_APPLE_KEXTS` and
`MANIFEST_PROPERTY_SLOTS`); each addition is what AppleImage4 demanded in the boot before:

| Payload | What `/chosen` of the ADT carries more | What the serial line shows |
|---|---|---|
| p1 | `crypto-hash-method`, the string `sha1` | past the first panic: "AppleImage4: failed to get digest: UDID: 2", then `panic(cpu 0 caller 0xfffffff008138f60): failed to get mix-n-match policy: 2` |
| p2 | and `mix-n-match-prevention-status`, four zero bytes | past the second: `panic(cpu 0 caller 0xfffffff0081486c4): failed to get manifest properties` |
| p3 | and the node `manifest-properties`, 50 properties named `Unused…Property…`, zero | past the third: `panic(cpu 0 caller 0xfffffff008138f8c): failed to read boot nonce hash: secure boot level = 0: 2` |

The three sources, each in `DeviceTree.j42dap`: `/chosen/crypto-hash-method` is `sha1`;
`/chosen/mix-n-match-prevention-status` is four zero bytes; `/chosen/manifest-properties` is a
node of 50 properties, `UnusedIntegerProperty0` to `19` of 8 zero bytes, `UnusedBooleanProperty0`
to `19` of 4 and `UnusedStringProperty0` to `9` of 64. `AAPL,phandle` (3 there) is left out: no
node of our trees carries one.

The three panics are called from the init function of the runtime "pmap cs" of the kext
(`0xfffffff0081388cc` in the image, the `img4_runtime_t` at `0xfffffff0090a23f0`): directly for
the first and the third, through a wrapper for the second. The function reads `/chosen` through the
IORegistry and `/chosen/manifest-properties` through `SecureDTLookupEntry()`: in `xnu-8796.141.3`
the secure tree is the tree (`pexpert/gen/device_tree.c`). The last stop asks for `BNCH`, the boot
nonce hash, 48 bytes. The kext does without it only when the security level of the chip it took is
not 0; with no `use-ddi-secure-boot` and no node `/chosen/asmb`, it takes `sha1 arm ap`, of level
0, from `crypto-hash-method`. (`lp-smb0` and `lp-smb1` of `/chosen/asmb` select `permissive arm
ap` or `reduced-security arm ap`.) The tree of the IPSW has neither `BNCH` nor `/chosen/asmb`:
neither has a source in the IPSW, and nothing was written for them.

So the gate was not passed, and it stopped there: three property fixes, and a fourth demand that
no device tree fact of the IPSW answers. The boot stopped in the first security extension, before
APFS, IOStorageFamily, AppleEffaceableStorage and the zlib compressor report what they find.

### Under QEMU, the gate resumed (2026-12-06, evening)

The author accepted a `BNCH` of our own
([ADR 0012](decisions/0012-resume-behind-two-gates.md), point 4), so the gate continued. The kit,
the four roots, the slide `0x2300000` and the bases of the payload are those of the boots above
(`tools.payload pack`, phys `0x43000000`, mem `0x7D000000`, the RAM disk `dtv-init`, `rd=md0`), on
the kernel of 0041 and 0042: the binary that booted on the board at 18:46, whose banner says
`xnu-8796.141.3-9-gac0e8ca-dirty` (the tree is at `7bb03c0`). The ADT is the one of `tools/adt`
after each change. QEMU 11.1.0 (`virt`, `gic-version=2`, `cortex-a76`, `-smp 4`, 2 GiB, `cpus=1`).

| Payload | Time | What the ADT carries more | What the serial line shows |
|---|---|---|---|
| p4 | 21:19 | `BNCH`, 48 bytes, a property of `/chosen` | the same panic as p3: `failed to read boot nonce hash: secure boot level = 0: 2` |
| p5 | 21:22 | `BNCH` in the node `/chosen/manifest-properties` instead, and gone from `/chosen` | past it: `panic(cpu 0 caller 0xfffffff00814088c): failed to get ephemeral data mode property: 19` |
| p6 | 21:24 | an empty node `/product` | past it: `panic(cpu 0 caller 0xfffffff0081408dc): unexpected nvram read return: 19` |

p4 changed nothing because the kext does not read the nonce in `/chosen`. It looks the node
`/chosen/manifest-properties` up by its path, the lookup p2 and p3 had already passed, then reads
`BNCH` in the handle it gets, with a length of 48 in and out (`0xfffffff008138a08` to
`0xfffffff008138a40` in the slid image); the other names of the manifest of the boot are strings
of the kext (`CHIP`, `CPRO`, `CSEC`, `ECID`, `EPRO`, `ESEC`). A read that fails in any way but
"not found" is the panic of p3, and "not found" is tolerated only at a security level other than 0.

p5 is the first boot past the nonce: Q53 is closed. The next demand is a node, not a property:
the kext looks `/product` up by its path (`0xfffffff0081406ec`) and stops with `ENODEV` (19) when
it does not exist, before it reads `ephemeral-data-mode` in it, which may be missing.

p6 passes that one with a node that carries nothing but its name. The demand after it is a second
node, `/options`: the kext reads its NVRAM variables there as properties of the node
(`oblit-inprogress` first) through a helper whose own error is `no options node: %d`
(`0xfffffff00813f70c`), and a variable it does not find is tolerated.

## Applied series: interrupts for drivers (0041, 0042)

Ours. [ADR 0009](decisions/0009-bcm2712-backport.md) kept the pexpert GICv2 path for the timer
and deferred an IOKit controller until a driver needs a shared peripheral interrupt (SPI). The
slot of the SD card is the first that will. The entry of the IRQ now gives every SPI to the
handler installed for its ID, and the first client is the receive interrupt of the console: XNU
read the PL011 by polling only, every 16 ms (`serial_keyboard_poll()`,
`osfmk/console/serial_general.c`), against sixteen characters of FIFO and no flow control.

| # | Patch | What it does | Ported from |
|---|---|---|---|
| 0041 | GICv2 gives each shared peripheral interrupt to its handler | `pexpert/arm/pe_gicv2.c`: the IRQ entry of 0021 keeps the timer's path and gives every other SPI to a record kept by interrupt ID, with the five values `ml_install_interrupt_handler()` stores for a CPU (on arm64 that function fills one record per CPU, and `sleh_irq()` calls it for every IRQ: there is no array by source to reuse); an SPI with no handler is counted and disabled at the Distributor, since a level-sensitive one would be acknowledged again at once. `pexpert/pexpert/arm/gicv2.h` (new): `pe_gicv2_configure()` (priority, target CPU, edge or level, pending cleared, all from the three `interrupts` cells of a device tree node), `pe_gicv2_install()`, `pe_gicv2_enable()`, `pe_gicv2_disable()`, `pe_gicv2_clear_pending()`. `pexpert/pexpert/arm/Makefile`: the header is exported | — (ours). ARM IHI 0048B.b. Inokinoki 0040 (`BCM2711GIC.cpp`) read, not taken: it writes `GICD_IGROUPR` |
| 0042 | the receive interrupt of the PL011 feeds the console's input | `pexpert/arm/pe_serial.c`: `pe_serial_take_receive_interrupt()` takes the first `interrupts` of the console's node through 0041 and unmasks RXIM and RTIM; the handler drains the FIFO into a buffer of 1024 bytes and masks at the UART only when it is full; the poll reads the buffer first and the FIFO next, interrupts masked for the take; `uartirq=0` keeps the console polled. The proof lines are the reader's. `pexpert/arm/pe_gicv2.c`: one call at the end of `pe_gicv2_init()`. `pexpert/pexpert/arm/protos.h`: the prototype. `tools/adt/adt.py`: `Board.uart_spi`, the `interrupt-parent` and `interrupts` of `uart0` | — (ours). ARM DDI 0183; Linux `amba-pl011.c` for the mask written with the UART enabled |

What it changes:

- The timer keeps its path; the software-generated interrupts (none is sent), the private
  interrupts other than the timer and every CPU but the boot one are left alone. `GICD_IGROUPR`
  is never written for an SPI.
- How a driver takes one: `pe_gicv2_configure(node, 0, priority, &intid)` reads the first triple
  of `interrupts` of the node (a shared interrupt, its number, the trigger), writes the priority,
  the CPU and the trigger and clears what is pending; `pe_gicv2_install()` puts the handler;
  `pe_gicv2_enable()` fails when the Set-Enable bit does not read back.
- What a handler must respect: it runs with the interrupts masked, on the boot CPU, before the
  end of interrupt is written; it may not write the console; a level-sensitive interrupt must be
  deasserted by its device before the handler returns, or disabled with `pe_gicv2_disable()`
  until the driver can serve it.
- The console: with `interrupt-parent` and `interrupts` on `uart0` (`Board.uart_spi` in
  `tools/adt/adt.py`) and without `uartirq=0`, what arrives is read by the interrupt.
- The lines that prove it are the reader's: through the console where it may be written, to the
  UART itself where it may not. On the board the reader is the poll, a thread continuation with
  the interrupts masked.

Under QEMU (QEMU 11.1.0, `-M virt,gic-version=2`), with the tree of `tools/adt` (the console
`interrupts = <0 1 4>`): `BCM2712: PL011 receive interrupt armed: INTID 33`, and at the first
line typed `BCM2712: PL011 receive interrupt taken (INTID 33)`, once; the command is answered and
`dtv-page` ends `ok`; with `uartirq=0` the console is polled. 117 characters typed at once arrive
whole; 1023 are taken; 1500 fill the buffer, which the tty of XNU could not have held anyway
(`MAX_INPUT` is 1024, as on the kernel without these patches).

### On the bench (2026-12-06, 16:26 to 18:47)

Ten boots, the kernel `xnu-8796.141.3-9-g7bb03c0` and its predecessors of the afternoon, the
loader `cff65f4c…`, `serial=3`, two commands typed on the serial line.

| Capture | What it showed |
|---|---|
| `logs/uart_20261206-162652.log`, `-175803.log` | with the console on SPI 121, as the trees say: `armed: INTID 153`. The line typed had nothing but its echo: the commands of these two boots were sent without their carriage return (the `>> sent` marker of the capture says it), and the proof line of the reader never came |
| `logs/uart_20261206-164036.log` | the same with the receive timeout interrupt masked: no difference. The mask was taken back |
| `logs/uart_20261206-180428.log` | the line typed with its carriage return: answered 0.2 s after it was sent. A probe that printed from the poll panicked: `Console I/O from interrupt-disabled context` |
| `logs/uart_20261206-181124.log` | the probe written to the UART itself: the UART asserts its interrupt (`UARTIMSC` `0x50`, `UARTMIS` `0x50`) and its handler has never run. The fields of the GIC of that line were void: the probe printed an array of its own |
| `logs/uart_20261206-182009.log`, `-182720.log` | the probe corrected: INTID 153 enabled, of priority `0x80`, for CPU 0, level, **not pending** while the UART asserts; `GICC_PMR` reads `0xf0`; INTID 152 is pending, with 129, 141 and 260 |
| `logs/uart_20261206-183329.log` | a handler installed for 152 runs once when the line arrives, the FIFO of the UART not empty |
| `logs/uart_20261206-183941.log` | 152 loses its pending state when `UARTIMSC` is written 0 and takes it back when the mask returns; 153 stays clear throughout |
| `logs/uart_20261206-184520.log` | the patches as committed, the tree giving `<0 120 4>`: `armed: INTID 152`; `dtv-echo 3 interrupts` sent at +62.155, `receive interrupt taken (INTID 152)` at +62.356, the command answered; `dtv-page` at `read them back, 0 wrong`, `ok` |

The line of the console is SPI 120 on that board, where the tree of the firmware and the tree of
Linux say 121 (`docs/facts.md`, the row of the bench unit, and Q54). The kernel is taken to run
in the Secure state there (Q55).

Dead ends of these boots: reading the absence of the proof line as a hang (the commands had no
carriage return, and a capture writes a line without its end only when it ends); masking the
receive timeout interrupt; a probe that prints from the poll; two static arrays of one name in
two files.

## Applied series: a root of ours on Apple's HFS+ (0043)

Ours in its mechanism, taken from ios-sweet: see the row of the provenance table. The study of the
two roads foresaw it ("if B1 shows that a prelinked file system starts on our kernel, the HFS+ root
of Road A can be mounted by it"): the evening of 2026-12-06 showed it under QEMU.

| # | Patch | What it does | Ported from |
|---|---|---|---|
| 0043 | mockfs claims only a device that holds a Mach-O | `bsd/miscfs/mockfs/mockfs_vfsops.c`: `mockfs_mountroot()` reads the first block of the root device through `buf_meta_bread()` and answers `EINVAL` unless it begins with the magic of a Mach-O, thin or fat; the block is invalidated before it is released. `vfs_mountroot()` then goes to the next file system of `vfsconf` | ios-sweet 0026, `sweet-builtin-hfs` (MIT): the function `mockfs_check_macho()` and its call |

What it changes:

- `vfs_mountroot()` (`bsd/vfs/vfs_subr.c`) calls the mountroot routine of every file system of
  `vfsconf`, in the order they registered, and keeps the first that answers 0. The ones built into
  the kernel image come first; a file system that arrives as a kext, prelinked or loaded, comes
  after. mockfs served the whole device as one executable and took any device, so nothing behind
  it could ever mount the root.
- A memory device that holds a Mach-O is mockfs's, as before: the RAM disks of the tests of the
  kernel boot the same way.

### The HFS+ of the cache on a root of ours (2026-12-06, evening)

The kit, the plain path, with the single root `com.apple.filesystems.hfs.kext`: one component, no
codeless entry, 761 pointer sites into the kernel and 649 into the kext, none unresolved;
37,011,456 bytes at the slide `0x2300000`. Apple's closed HFS+ (627.100.6) declares no kext but the
interfaces of the kernel: where APFS brings two security extensions and AppleEffaceableStorage,
HFS+ brings nothing, so none of the demands of `/chosen`, `/product` and `/options` is made on this
road.

| Payload | Kernel | Root | What the serial line shows |
|---|---|---|---|
| hfs1 | 0042, prelinked with HFS+ | the FAT RAM disk of the tests | the four programs and `dtv# `, as without the kext |
| hfs3 | the same | a RAM disk holding an HFS+ volume of 16 MB (`sbin/launchd` is `dtv-init`) | mockfs took the device and served its volume header as the program: `Process 1 exec of /sbin/launchd failed, errno 8` |
| hfs4 | 0043 (`xnu-8796.141.3-10-g2234296`), prelinked with HFS+ | the same volume, built empty by mistake | `hfs: mounted DTVROOT on device b(1, 0)`, then `errno 2`: there was no `/sbin/launchd` |
| hfs5 | the same | the volume as built, three directories and two programs | `hfs: mounted DTVROOT on device b(1, 0)`, `load_init_program`, and the ticks of `dtv-init` as process 1 |

So Apple's HFS+ starts on our kernel and mounts a volume of ours as the root, with no port of the
open-source HFS+. The volume is made on the Mac as a plain user: `hdiutil create -fs "Case-sensitive
Journaled HFS+"`, the files copied into the mount, the image copied out raw (`tools/init/mkhfsroot.sh`).

Limits of the proof, all under QEMU 11.1.0 and in five seconds of boot:

- Nothing of Apple's userland ran from such a root yet: only our static program. What launchd needs
  from the kernel is the series planned below (AMFI, the sandbox policy, the stores of Apple).
- The root is read-only, as every root is: a writable one is a planned patch.
- The volume was written by macOS and read by the kext of tvOS 16.6; the hard links, the compressed
  files and the owners of the system volume of tvOS are not in it.
- The loader takes a payload up to 64 MiB (`PAYLOAD_MAX_SIZE`, `bootloader/include/payload.h`; a
  payload of 66,375,952 bytes is taken, one of 68,473,104 is not): a root of gigabytes comes in
  another way, a RAM disk that QEMU loads at an address of its own ("Apple's launchd on a root of
  tvOS", below).
- Not tried on the Pi 5.

## Applied series: Apple's launchd on a root of tvOS (0044–0048)

The road of gate G1a is Road A with Apple's HFS+ of the kernelcache (`HIL_JOURNAL.md`, 2026-12-06
22:03). Each patch of the series lifts what the kernel asks of that root, in the order the boots
showed it. Every boot is under QEMU 11.1.0 (`virt`, GICv2, one CPU, 4 GiB), with the kernel
prelinked with HFS+ alone.

**The root.** The system volume of the IPSW copied by a plain user into a case-sensitive HFS+
volume of 2.5 GiB, outside the repository: 2.3 GiB on the volume, 26,553 entries. Left out: the
frameworks and the private frameworks (their code is in the shared cache), ten directories of data
(spelling and speech models, fonts, linguistic data, preinstalled assets, audio, photos, the
assistant, the screen reader, onboarding bundles, notifications), and the symbol file of the cache
(367 MB, for debuggers alone). The shared cache of tvOS 16.6 is in 27 subcaches.

**How it enters the guest.** Not by `-initrd` (64 MiB at most, the ceiling of the loader), and not
by `-device loader` (QEMU reads a file in one piece the size of an `int`: 2,621,440,000 bytes are
refused). The RAM of the guest is backed by a file: `-object memory-backend-file,size=4G,
mem-path=…,share=on` and `-machine memory-backend=…`. The root is laid once in a sparse file of
4 GiB at `0x50000000`, which is `0x90000000` for the guest; the device tree carries
`/reserved-memory/ramdisk@90000000` for the loader (patch 0039); the packer names the RAM disk
(`--upper-bank --ramdisk-base 0x90000000 --ramdisk-size 0x9c400000 --mem-size 0xfd000000`).
Nothing of it reaches the swap of the host. The file is written again before each boot: the guest
writes its RAM into it.

A second image, the one of tv11 to tv13, has the key `_PanicOnCrash` of its 7 jobs renamed by
`tools/tvosroot/nopanic.py` (in DarwinTV's archive): `launchd` gives the jobs that carry it a
crash behaviour that the kernel honours with a panic (`proc_handle_critical_exit()`,
`bsd/kern/kern_exit.c`), and `watchdogd`, which finds no `IOWatchdog`, took the system down at
37 s. The three images of the root live outside the repository, in `~/dev/darwintv-apple/root/`.

Three scripts carry the recipe, and `t3-tv9` (23:11) was booted with them alone:
`scripts/mktvosroot.sh` (in DarwinTV's archive) makes the image, `scripts/build-tvos-qemu.sh` (in
DarwinTV's archive) prelinks the kernel of the tree with HFS+ and packs the payload,
`scripts/boot-tvos-qemu.sh` (in DarwinTV's archive) lays the image in the RAM file, writes the
device tree and runs QEMU.

For the Pi 5, the same kit prelinks a second kext of the kernelcache, Apple's decompressor of
compressed files (`com.apple.AppleFSCompression.AppleFSCompressionTypeZlib`):
`scripts/build-tvos-qemu.sh t3-g1b-d1` (in DarwinTV's archive), with a roots file of two lines. No
patch of the kernel: decmpfs is in XNU and asks IOKit for the decompressor. With it, the root of
G1b (`scripts/mktvosroot-g1b.sh`, in DarwinTV's archive) stores compressed the nine text subcaches
of the dyld cache that must stay, and `.25` and `.26`, and the firmware reads the 651 MiB of kernel
and root from the SD card: gate G1b on the board (`HIL_JOURNAL.md`, the entry of 2026-12-07, 07:59).
What the cache must keep, and why the other three subcaches can be stubs, is in `docs/facts.md`,
"The root of tvOS from the card".

| # | Patch | What it does | Ported from |
|---|---|---|---|
| 0044 | The shared cache of a root made by a plain user maps | `bsd/vm/vm_unix.c`: on BCM2837 and BCM2712 the two checks of `_shared_region_map_and_slide()` (root owns the cache; it carries the restricted flag) report and go on | Ours |
| 0045 | The kernel's own SHA-1 | `libkern/crypto/sha1.c`, from FIPS 180-4; `SHA1Init()`, `SHA1Update()` and `SHA1Final()` use it when no crypto module has registered | Ours |
| 0046 | The files of such a root are reported as root's | `vnode_getattr()` (`bsd/vfs/kpi_vfs.c`): every file of the root file system as `root:wheel` when the root directory is not root's | Ours |
| 0047 | AMFI with entitlements, and the binaries of the root as platform binaries | `bsd/kern/amfi_static.c` and `iokit/Kernel/arm/DtvEntitlements.cpp`: the XML entitlements of a signature become its OSEntitlements; the policy "DarwinTV AMFI" marks the signature `CS_SIGNED` and every signed binary of the root `CS_PLATFORM_BINARY`; it registers before `machine_lockdown()` | ios-sweet 0035 and 0036 (MIT) | It also answers `mpo_priv_grant` from the entitlements of the calling process, `PRIV_WORK_INTERVAL` (`com.apple.private.kernel.work-interval`) first: without it `WindowServer`, a uid 88 process, keeps the NULL handle `work_interval_create` left and dies at `work_interval_instance_alloc` (`m5-v19m`).
| 0048 | A policy named "Sandbox", which runs without one | `bsd/kern/amfi_static.c`: the policy takes the syscall of the sandbox interface, lets the operations succeed, answers `ENOENT` to the four that must return data, and registers as 0047 does | ios-sweet 0050 (MIT) |

| Boot | Time | Kernel | What the serial line shows |
|---|---|---|---|
| tv2 | 22:18 | 0043 | `hfs: mounted TVOS on device b(1, 0)`; Apple's dyld runs; `shared_region: … map('dyld_shared_cache_arm64'): owned by uid=501 instead of 0` |
| tv3 | 22:27 | 0044 | the 27 subcaches map; `com.apple.xpc.launchd … <Notice>: hello`, `Darwin Bootstrapper Version 7.0.0`; `SHA1Init (corecrypto_sha1.c:43)`, from `in6_nigroup` |
| tv5 | 22:38 | 0045 | `Early boot complete. Continuing system boot.`; 636 times `Caller specified a plist with bad ownership/permissions`; no panic in 300 s |
| tv6 | 22:49 | 0046 | the 636 jobs are imported; `xpcproxy spawned with pid 3`; `userspace panic: unexpected exec of non-platform binary: /Applications/PineBoard.app/PineBoard` |
| tv7 | 22:55 | 0047, the policy registered from `bsd_init()` | `Unexpected fault in kernel static region`: `mac_policy_register (mac_base.c:718)`. The constant data of the kernel is read-only by then |
| tv8 | 23:01 | 0047 | `amfi: platform binary policy registered (0)`; the daemons of tvOS start; `watchdogd[68] exited` at 37 s |
| tv10 | 23:13 | 0047, with `wdt=-1 wdt_test=no_user_checkin` | the same panic: it is not the watchdog of the kernel, it is the key `_PanicOnCrash` of the job. And 1,629 `denied lookup: … error = 159: Sandbox restriction` |
| tv11 | 23:20 | 0047, the root with the key renamed | 153 s, no panic: 34 daemons, and the denials of the sandbox |
| tv12 | 23:26 | 0048 | `sandbox: policy registered (0)`; no denial left; `PineBoard` and `backboardd` reach `job state = running` |
| tv13 | 23:32 | 0048 | 300 s, no panic, 10,702 lines: 49 daemons spawned; `PineBoard` and `backboardd` start and leave |

tv4 is the panic of tv3: its build had failed, and the old kernel was booted.

**Gate G1a is passed on tv8:**

```
(system/com.apple.watchdogd [28]) <Notice>: service state: running
(system/com.apple.watchdogd [28]) <Notice>: Successfully spawned watchdogd[28] because semaphore
watchdogd: ERROR: failed to discover watchdog KEXT service
```

`runningboardd`, `fseventsd`, `configd`, `logd`, `notifyd`, `timed`, `keybagd`, `lockdownd`,
`mediaserverd`, `fairplayd`, `bluetoothd` and others are spawned in the first 37 seconds. `PineBoard`
and `backboardd` are exec'd, and crash: "Too many corpses being created". The boot ends when
`watchdogd`, which finds no kext `IOWatchdog`, has exited for the third time.

What the series says of itself:

- The root is made by a plain user, and the kernel bends to that (0044, 0046). The clean answer is
  a root made with root's account (Q60); the two patches then do nothing.
- With 0047, a program of the root runs whatever signed it, and carries every entitlement its
  signature declares. Nothing looks a trust cache up. It is the largest limit of the kernel.
- With the policy of 0048 and the key of the jobs renamed, the boot runs for five minutes:
  `PineBoard` and `backboardd` start and leave, `locationd`, `mediaserverd`, `watchdogd` and
  `bluetoothuserd` crash in loops. The stores of Apple (AppleKeyStore, IOWatchdog), crash reports
  with a reason, and what the two that draw need (IOSurface, the framebuffer) remain: the rows
  0047 and 0052 to 0056 of the plan, and Q61.
- These boards have no sandbox (0048): a daemon of tvOS is allowed everything it asks of the
  kernel through the interface of the sandbox.
- A MAC policy registers before `machine_lockdown()`, in a startup function of `EARLY_BOOT`: from
  `bsd_init()` the lists of the framework are read-only (`SECURITY_READ_ONLY_LATE`, in
  `__DATA_CONST`).
- Nothing of this ran on the Pi 5.

### On the board: the root does not fit (2026-12-07, after midnight)

The loader takes a root behind the payload, in the ramdisk the firmware loads (`5a7efb8`,
`6c48e03`): it names what follows the payload as `/chosen/memory-map/RAMDisk`, withholds it,
and copies nothing. Under QEMU, with the RAM of the guest backed by a file, that root boots
tvOS (`logs/qemu_20261207-g1b-q2.log`). On the board the loader reads the region the firmware
declares (`initrd: 0x0000000008000000+0x0000000000100000`), but the firmware keeps its ramdisk
in the lower bank, where about 948 MiB are free, and the cache of dyld of the root is 1.59 GiB
that dyld refuses to open with any subcache missing or cut. So G1b is not passed. What was
measured, and the three routes left, are in `docs/facts.md` ("The root of tvOS on the board")
and in `docs/open-questions.md` (Q59, Q64).

## Applied series: the GPU through Mesa, and the scaler of the display (0069 to 0078)

Ours, for gate G2a ([ADR 0012](decisions/0012-resume-behind-two-gates.md)): a program of ours
clears the screen of the Pi 5 through Mesa, with a driver of the GPU in our kernel. The facts it
rests on were read on the board first, from the loader (`docs/facts.md`, "The GPU of the bench as
the firmware leaves it"); the registers are named from Mesa's headers and Raspberry Pi's Linux
(read, never copied), the addresses from the tree of the firmware.

| # | Patch | What it does | Ported from |
|---|---|---|---|
| 0069 | a driver of the V3D 7.1 GPU of the Pi 5, `DtvV3D`, for Mesa's `v3d` driver | `iokit/Kernel/arm/DtvV3D.cpp` (the service on `IOResources` and its user client) over `dtv_v3d_hw.c` (the hardware behind a table of operations, built on the host against a fake GPU). With `dtvgpu=1`: the power domain as the firmware leaves it, the firmware's clock switched on by the mailbox and never given a rate, the SMS woken, the GPU identified (version 71); one GPU address space of 4 GiB in 4 KiB pages; buffer objects of contiguous memory, mapped write-combined into the client; the submission of a bin and a render list, polled to its end, with the binner's overflow memory given on `OUTOMEM`; the HDMI framebuffer as buffer object 1. The selectors and structures are those of Mesa's `v3d_drm.h`, by the contract `dtv_v3d_abi.h`, whose copy is `tools/gpu/dtvdrm/dtv_v3d_abi.h` | none found; `dtv_v3d_drm.h` is Mesa's `include/drm-uapi/v3d_drm.h` (MIT, Broadcom) |
| 0070 | `dtvfb_hold=1`: the display records the swaps and leaves the framebuffer to the GPU | `DtvFramebuffer.cpp` (0052): with the argument, the swaps of the clients are still recorded and answered and the vsync still sent, but no frame is copied to the framebuffer | none found |
| 0071 | `IOAcceleratorES`, so that the Metal of tvOS can find a device of ours | `iokit/Kernel/arm/DtvAccelerator.cpp`: registered on `IOResources` with no property; with `dtvmetal=1`, user space may set `MetalPluginName` = `DtvMetal` and `MetalPluginClassName` = `DtvMetalDevice`, which the Metal of tvOS 16.6 reads to open `/System/Library/Extensions/DtvMetal.bundle` (`tools/gpu/metal/`), or remove them; anything else is refused. Under QEMU, `MTLCreateSystemDefaultDevice()` returns our device (ADR 0013, step 1; `logs/qemu_20261208-g2b-c-profile30004.log`) | HakiOS, `MiniIOMobileFramebuffer.cpp` (`IOAcceleratorES`), APSL-2.0 |
| 0072 | `dtvmetal=2` publishes the names of our Metal device at start | `DtvAccelerator.cpp` (0071): with `dtvmetal=2`, `MetalPluginName` and `MetalPluginClassName` are set when the service starts, before `launchd`, so that `backboardd` takes our device at its first launch; user space may still change them as with 1. Meant with the device's `dtvmetal_procs=`. Under QEMU and on the Pi 5, `backboardd` composes the boot screen through it (ADR 0013, steps 3 and 4; `HIL_JOURNAL.md`, the entries of 06:40 and 14:20) | Ours |
| 0073 | with `dtvcrash=1`, a `SIGKILL` says whom it killed and why | `bsd/kern/kern_exit.c`: in `proc_prepareexit`, one line `dtv kill:` with the process, its pid and its exit reason (namespace, code, description), beside the `dtv crash:` lines of 0056. On the Pi 5 it names the scene-create watchdog that kills `Setup` (`0x8badf00d`) | Ours |
| 0074 | `AppleM2ScalerCSCDriver`, a scaler of ours that copies by the CPU | `iokit/Kernel/arm/DtvScaler.cpp` and `dtv_scaler_copy.c`: the service CoreAnimation of tvOS 16.6 moves each rendered frame through (`IOMFBDisplay::finish_update` → `copy_iosurface` → `IOSurfaceAcceleratorTransformSurface`, matched by name), registered on `IOResources` with the capability dictionary `IOSurfaceAccelerator.framework` reads; the transform of selector 1 (requests of `0x170` bytes) is a copy by the CPU with nearest-neighbour scaling, completed through the client's notification port; `dtvscaler=0` leaves it out. Without it every swap was cancelled and the frame stayed black. Under QEMU and on the Pi 5, the boot screen of tvOS reaches the display through it (`HIL_JOURNAL.md`, the entries of 06:50 and 08:20); the copy is tested on the host (`tests/test_dtv_scaler.py`) | Ours, from the ABI read in `IOSurfaceAccelerator` and QuartzCore of tvOS 16.6 (written by AGY Neon from a brief of Claude) |
| 0075 | diagnostics of the display: `dtvfb_stats`, `dtvsurf_stats` and `dtvfb_rendered` | `DtvFramebuffer.cpp` (0052) and `DtvSurface.cpp` (0051), off by default: `dtvfb_stats=N` counts the words of the presented layer at the first eight presents and every Nth, and the swaps begun, ended and cancelled; `dtvsurf_stats=N` counts the words of a surface at its unlocks for writing; `dtvfb_rendered=1` shows the surface `backboardd` last wrote. They found the cancelled swaps behind the black frame (`logs/qemu_20261208-sf-a-stats.log`) | Ours |
| 0076 | `DtvV3D` imports an IOSurface as a BO, so the GPU renders in place | `DtvV3D.cpp` (0069) and `dtv_v3d_abi.h`, version 2: selector 8, `DTV_V3D_SEL_IMPORT_SURFACE`, maps the pages of a surface's memory in the GPU as a BO of the caller, the surface retained until the BO is freed, one handle per surface and connection; a client maps it at the surface's own cache mode. `SUBMIT_CL` reads `bo_handles` and cleans and invalidates the data cache over each imported surface it names, before and after the job (`flush_dcache64` by physical address). With dtvdrm's `drmPrimeFDToHandle()` and Mesa patch 0010, the copy of each surface around each draw is gone: on the Pi 5 `backboardd` swaps 56 times a second instead of 28 (`HIL_JOURNAL.md`, the entry of 18:30) | Ours (written by a subagent of Claude from a brief of Claude) |
| 0077 | the scaler copies a whole frame by the GPU's TFU | `dtv_v3d_hw.c` (0069): `dtv_v3d_hw_tfu_copy()`, the TFU of V3D 7.1 (`0x700` to `0x734` of the hub, from Linux's `v3d_regs.h`) copying a raster of 4-byte texels as `R32F`, as Mesa does, polled to its end; `DtvV3D.cpp` (0076): `dtv_v3d_copy_surface()`, both surfaces mapped for the job and their caches maintained; `DtvScaler.cpp` (0074): a whole-frame 1:1 copy goes to the TFU, the rest to the CPU, `dtvscaler_gpu=0` keeps the CPU. On the Pi 5, 14,000 copies in 600 s and none failed; the scaler's CPU work drops from 2,183 to 667 us a frame, the cadence from 56 to 51 swaps a second while the driver polls. Its first job read Q57's other half: the hub's line is SPI 250 (`HIL_JOURNAL.md`, the entry of 19:45) | Ours (written by AGY Neon from a brief of Claude) |
| 0078 | the driver of the GPU waits for its jobs on the GPU's interrupts | `dtv_v3d_hw.c` and `DtvV3D.cpp`: the hub's line (SPI 250) and the core's (SPI 249), from the node `/arm-io/gpu` of the ADT (`tools/adt/adt.py`); `dtv_v3d_hw_irq()` masks the pending sources for the handler and leaves the status; the bin, the render and the TFU unmask what they wait for and sleep until the interrupt (2 ms guard); `dtvgpu_irq=0` keeps the polling. On the Pi 5, three interrupts a frame, no abort in 600 s; the cadence does not move on one CPU (`HIL_JOURNAL.md`, the entry of 20:35) | Ours (written by AGY Neon from a brief of Claude) |

On the board (2026-12-08, 06:07; `HIL_JOURNAL.md`, the entry of 01:30), from the root of the
card: `dtv gpu: ready` at boot +44.74 s, then `launchd` starts `dtv-v3d-clear`
(`tools/gpu/clear/`), which clears the 1920×1080 frame to `3080ff` through Mesa's gallium `v3d`
driver and our libdrm (`tools/gpu/dtvdrm/`): 7.8 ms with the wait on its fence, and the capture
of HDMI is that colour on every pixel sampled. The driver polls; it takes no interrupt yet, and
the core's line was read pending at SPI 249 (Q57). What remains for gate G2b is a Metal device
over Mesa that the Metal of tvOS 16.6 accepts (`NEXT_TASK.md`, step 5).

## Applied series: several CPUs (0079 to 0081)

For step 1e of the session of 2026-12-08 (`HIL_JOURNAL.md`, the entry of 21:25): the plan's row 0044,
"Secondary CPUs", landed as three patches. The ADT that names the four cores and the PSCI conduit is
written by `tools/adt/adt.py` (`/cpus/cpu0` to `cpu3`, `/psci`).

| # | Patch | What it does | Ported from |
|---|---|---|---|
| 0079 | the card's driver takes its status under a lock its handler takes too | `bsd/dev/dtv_sdhci_bcm2712.c` (0050): a spin lock shared by the handler of the card's interrupt and the take of the status, which masking the CPU's interrupts no longer protected once the handler ran on another CPU; four CPUs lost a Transfer Complete and the root with it | Ours |
| 0080 | the GICv2 brings up each CPU and carries IPIs as SGIs | `pexpert/arm/pe_gicv2.c` (0041), `pe_gicv2_sgi.h`, `pe_fiq.c`: each CPU's banked registers, interface and timer from its own start; IPIs as SGI 1 through `GICD_SGIR`, ended and handed to `cpu_signal_handler()`; shared interrupts on the boot CPU; tested on the host (`tests/test_gicv2_sgi.py`) | ios-sweet 0065 (MIT), the way only |
| 0081 | the secondary CPUs of the BCM2712, started by PSCI `CPU_ON` | `iokit/Kernel/arm/DtvCPU.cpp` (an `IOCPU` per core, `CPU_ON` through the conduit of `/psci`), `osfmk/arm64/start.s` (`dtv_secondary_entry`, EL2 or EL1), `cpu.c` (caches cleaned to PoC before a start), `machine_routines.c` (`cpus=` opt-in, 1 by default, 4 at most). On the Pi 5, `DtvCPU: 4 of 4 CPUs running`, 600 s with `cpus=4` (Q13, Q26) | ios-sweet 0018, 0065, 0078 (MIT) |

## Applied series: the arm64e shared cache, launchd and M2 (0082 to 0090)

Missions M0 and M1 ([the first attempt](research/2026-12-10-m0-first-attempt.md), [the cache and
launchd](research/2026-12-10-m1-shared-cache-and-launchd.md)): the dyld shared cache of macOS 13.5
rewritten in place by `tools/pacstrip`, mapped by our kernel, `/bin/ls` running out of it, and
Apple's `/sbin/launchd` as pid 1. 0082 to 0084 are M0's, 0085 to 0087 are M1's, and 0083 was
rewritten there. Every boot is under QEMU 11.1.0 (`virt`, GICv2, `-cpu cortex-a76`, 6 GiB).

| # | Patch | What it does | Ported from |
|---|---|---|---|
| 0082 | bsd, dev, arm: grade an arm64e slice on an ARM64_V8 host (M0) | `bsd/dev/arm/kern_machdep.c`: an arm64e slice is graded as `CPU_SUBTYPE_ARM64_V8` on a host without pointer authentication, so a binary rewritten to arm64 by `tools/pacstrip` runs; an unrewritten one still fails, at its first PAC instruction instead of at exec | Ours |
| 0083 | bsd, kern: `ptrauth_disabled=1` only for an image labelled arm64 (M0, M1) | `bsd/kern/kern_exec.c`: the flag upstream passes when it runs an arm64e image as arm64 is compiled in for a kernel without ptrauth, and it follows the label of the image. Rewritten in M1 on the evidence of `dyld: bad bind opcode 0x5A`: an image labelled arm64e keeps the arm64e ABI, so dyld reads the threaded binds of the cache, while a file relabelled arm64 (`tools/pacstrip --mark-arm64`) gets the keys-off rules of that ABI | Ours |
| 0084 | osfmk, arm64: emulate the remaining PAC encodings at EL0 (M0) | `osfmk/arm64/sleh.c`: the undefined instruction a core without `FEAT_PAuth` sends to EL1 from EL0 is decoded in `handle_uncategorized()` and emulated with the keys disabled — `retaa`/`retab`, `braa`/`brab` and their `z` forms, `blraa`/`blrab`, `ldraa`/`ldrab` by an 8-byte copyin, `pacga` as 0, and the `pac`/`aut`/`xpac` register forms as the identity; anything else stays a `SIGILL`, and kernel EL1 still panics | QEMU, `target/arm/pauth_helper.c`, read |
| 0085 | osfmk, vm: the dyld pager applies the arm64e chains without ptrauth (M1) | `osfmk/vm/vm_dyld_pager.c`: `fixupPageAuth64()`, `signPointer()` and the three arm64e pointer formats are compiled on every kernel; without a key (`dyld_a_key` 0) `signPointer()` stores the pointer unsigned, as a Mac does with JOP disabled, so `DYLD_CHAINED_PTR_ARM64E_USERLAND24` (format 12) of a 13.5 cache is served instead of refusing it as `unknown pointer_format 12` | Ours: Apple's pager, unguarded |
| 0086 | bsd, security: `setaudit_addr()` succeeds on the BCM boards (M1) | `bsd/security/audit/audit_syscalls.c`: on `BCM2837` and `BCM2712`, `setaudit_addr()` accepts the record and records nothing, because no Apple-published arm64 configuration carries `config_audit`; a `launchd` that asserts on `ENOSYS` (0x4e) takes pid 1 and the machine down | Ours |
| 0087 | bsd, security: `audit_session_self()` hands a port to launchd on the BCM boards (M1) | `bsd/security/audit/audit_session.c`: on the same two boards, the root audit session port of a kernel that has no audit session is a port of the process's own, a valid name with a receive right nobody sends to, so `launchd` no longer exits on "could not obtain root audit session port"; `ipc_port_unlock()`, exported in `osfmk/ipc/ipc_port.c` for the bsd files, releases the lock `ipc_port_alloc()` hands the port back with — without it the call returned to EL0 holding a spinlock and the next user fault panicked the machine (`vm_fault() KERN_FAILURE`, syscall 428) | Ours |
| 0088 | osfmk, arm64: read LDRAA/LDRAB's key and sign bits in the EL0 fallback (M2) | `osfmk/arm64/sleh.c`: the family of patch 0084 is `(word & 0xFF200C00) == 0xF8200400` — bit 23 is the key, bit 22 the sign of the offset, bits 11-10 are `01` — where the mask kept bits 23 and 22 and so saw only two of the four encodings; the census of the 13.5 cache finds 7,687 words of the family, 7,670 of them with key A and a negative offset. The same fix is in `tools/pacstrip/rewrite.py` | Ours, from the host assembler |
| 0089 | osfmk, arm64: count what the EL0 fallback emulates, class by class (M2) | `osfmk/arm64/sleh.c`: one counter per class of the fallback, the first hit of a class printed with its PC and its word, the table every 30 s of guest time, and a class of its own for the words it does not emulate (the first sixteen named — that line is the SIGILL a process is about to take). Off unless `dtvtrap=1` | Ours |
| 0090 | bsd, osfmk: a call that returns holding a preemption disable names itself (M2) | `bsd/dev/arm/systemcalls.c` and `osfmk/arm64/sleh.c`: the check M1 ran by hand at the end of `unix_syscall()`, now in the tree and extended to the return of `mach_syscall()`; a call that returns with a raised preemption level is named with its number, its level and its pid, the first sixteen times. Off unless `dtvpreempt=1` | Ours |
| 0091 | osfmk, arm64: emulate the RCpc accesses the A76 does not have (M2r) | `osfmk/arm64/sleh.c`: `ldapur`, `ldapurb`, `ldapurh`, `ldapursb`, `ldapursh`, `stlur`, `stlurb` and `stlurh` — the family `ID_AA64ISAR1.LRCPC = 2` names and the 147 words of the 13.5 cache that reach — are decoded at EL0 and served by a `copyin`/`copyout` of 1, 2, 4 or 8 bytes at `Xn + simm9`, simm9 signed and in bytes; bits 31-30 the size, bits 23-22 the operation, and a class counter and a named fault of their own. Measured in the guest (`tools/init/trap.c`, `tools/bench/instruction-probe/`): nine values right, no exception, and `dtvtrap=1` naming both classes | Ours, from the host assembler | M2r |
| 0092 | osfmk, arm64: give the `S3_3_c4_c2` state registers their keys-off answer (M2r) | `osfmk/arm64/sleh.c`: `mrs Xt, S3_3_c4_c2_5/6/7` gives 0 and `msr` does nothing, the answer `tools/pacstrip` has always written statically — the registers trap on this core (`_5` and `_7`; `_6` executes) and 1,039 words of `libcorecrypto`'s original `__text` read them, so the text Apple shipped cannot run without it. This is what makes the F3 experiment of M2r possible | Ours | M2r |

The stand-ins of 0086 and 0087 are of the same class as the AMFI policy (0047) and the software key
store (0062), and mark the W3 work of [the report of 2026-12-09](research/2026-12-09-real-macos-on-pi5.md):
the configuration that has the audit subsystem is a kernel built as MacOSX, and `options
CONFIG_AUDIT` in the machine configuration does not turn it on.

### The register of stand-ins

Every patch that answers for a call macOS would find, with what removes it. Mission M2 asked for the
table; 0088 to 0090 add no stand-in of their own — two are diagnostics behind a boot argument, the
third is the decoder of a form that a core with ptrauth executes.

| Patch | Call or file | What macOS does | What ours does | Removed by |
|---|---|---|---|---|
| 0047 | AMFI | a trust cache and a policy per binary | every signed binary of the root is a platform binary | W3 |
| 0062 | `AppleKeyStore` | a hardware key store, with the SEP | a store in software that says so | W3 |
| 0086 | `setaudit_addr()` | records the audit session | accepts the record, records nothing | W3: a MacOSX configuration, which has `config_audit` |
| 0087 | `audit_session_self()` | the root audit session port | a port of the process's own | W3, same |
| 0088 | the EL0 fallback's `ldraa`/`ldrab` | no equivalent: the core with PAC executes them | an 8-byte `copyin` at `Xn + simm9*8` | W3, and **not** by `HAS_APPLE_PAC`: the A76 has no pointer authentication at any exception level, so a platform kernel on this board keeps the fallback (promise retracted 2026-12-10, `docs/research/2026-12-10-m2-multiuser.md`) |

Two userland stand-ins live in a root rather than in a patch, and are kept beside these rows so that
no boot is read as more than it is:

| File | What macOS runs | What ours runs | Removed by |
|---|---|---|---|
| `/sbin/fsck` | Apple's front end, then `fsck_hfs` | a `sh` script that says it skipped the check and exits 0 | a raw device that reads (`/dev/rmd0`, M2 S1) |
| `/sbin/mount` | Apple's `mount`, whose `-P 2` re-mounts the root of a volume group | `tools/init/shim_mount.c`: 0 to `-P`, everything else to `/sbin/mount.real` | W3: an APFS volume group |

The emulations of 0091 and 0092 are not stand-ins but the instruction set of a core that lacks
ARMv8.4's: what a `mount` or an audit call answers is a *behaviour* no configuration of this board
changes, while `ldapur` is a form the board itself has (`ID_AA64ISAR1.LRCPC`) or has not, and the
fallback is what any kernel on this core would need — Apple's `HAS_APPLE_PAC` included.
They are also the only two patches of the series whose *absence* has been measured in the guest
rather than argued: `tools/bench/instruction-probe/` shows both forms taking a synchronous exception
on QEMU's `cortex-a76`, and `docs/research/2026-12-10-m2r-review.md` shows the fallback serving them
with the right values.

## Applied series: the console input and the card of macOS (0093 and 0094)

Mission M3 ([the note](research/2026-12-11-m3-macos-card.md)): the panic of `IODTResolveAddressCell`
and the number an estimate of a card's boot needs.

| # | Patch | What it does | Ported from |
|---|---|---|---|
| 0093 | iokit: an entry of the device tree with no parent ends the address walk (M3) | `iokit/Kernel/IODeviceTreeSupport.cpp`: `IODTResolveAddressCell()` asks each ancestor for its cell counts, and `copyParentEntry()` answers NULL at the top of the plane or for an entry that is not attached in it — `IODTGetCellCounts()` then makes a virtual call on a null pointer (the data abort at 0 of a single-user boot, `pc` in `IODTGetCellCounts+0x28`, `lr` in `IODTResolveAddressCell+0x158`). The walk now ends there, as it already ends one level below when a level has no `ranges`, and the entry is named once on the console | Ours |
| 0094 | bsd, dev: say what the boot read of the disk, for the estimate of a card (M3) | `bsd/dev/dtv_disk.c`: the driver counted the blocks it read and the requests that failed; `sysctl kern.dtv.disk` now answers them (`blocks_read`, `requests_failed`), which is the numerator of the estimate of a card's boot time | Ours |

## Applied series: a kernel at the kext ABI of macOS (0095 to 0108)

Mission M4 ([the note](research/2026-12-11-m4-macos-kext-abi.md)), Q107's road (a'): a macOS kext
calls the virtual methods of our libkern and IOKit objects by the index of a kernel built with
Apple's padding, and binds its pointers by the names of a kernel that exports them. Both are a
build variant of this port, off unless the build asks for it (`DTV_KEXT_ABI_MACOSX=1`); the
embedded kernel keeps exactly the 5,815 exported names it had, and is the same size.

| # | Patch | What it does | Ported from |
|---|---|---|---|
| 0095 | libkern, makedefs: the macOS kext vtable ABI, as a build variant (M4) | `libkern/libkern/c++/OSMetaClass.h`: a build that defines `DARWIN_TV_KEXT_ABI_MACOSX` gets `APPLE_KEXT_VTABLE_PADDING` 1 and, with it, `APPLE_KEXT_ALIGN_CONTAINERS` 1 — the pair Apple ships on arm64, and the layout of `OSString`, `OSNumber`, `OSSet` and `OSData` with it. `makedefs/MakeInc.def`: `DTV_KEXT_ABI_MACOSX=1` appends `-DDARWIN_TV_KEXT_ABI_MACOSX` to `CFLAGS` and `SFLAGS`. `XNU_TARGET_OS_OSX` is not touched | Ours |
| 0096 | config, kern: the export surface of a kernel at the macOS kext ABI (M4) | `config/Private.arm64.darwintv.exports`, read only by that build (`config/Makefile`): the 394 `_RESERVED*` names of Apple's own arm64 macOS export lists, the fifteen private entry points of `bsd/kern/kern_cs.c`, `bsd/kern/kern_csr.c` and `bsd/vfs/vfs_bio.c`, and the two alias lines of `config/Unsupported.arm64.MacOSX.exports:42-43`, `_kalloc:_kalloc_external` and `_kfree:_kfree_external`. `osfmk/kern/kalloc.c` compiles the two halves for the variant; `bsd/kern/kern_csr_nvram.c` compiles Apple's own `csr_check()` for it (the device-tree branch of `bsd/kern/kern_csr.c`), because this board's configuration has no `CONFIG_CSR`; the syscall tail of `kern_csr.c` is guarded by `#if CONFIG_CSR`, since `struct csrctl_args` exists only where `syscalls.master` generates it | Ours |
| 0097 | osfmk, kern: a sparse prelink does not need split-segment kexts (M4) | `osfmk/kern/kalloc.c`: `kalloc_type_view_parse()` took the next kext header's stride from the component's `__TEXT` filesize and refused a component that had no `LC_SEGMENT_SPLIT_INFO` — although with a sparse index (`__PRELINK_TEXT,__macho_list`) that stride is never used. The refusal now applies to the contiguous KCGEN layout alone. Measured: Apple's tvOS 16.6 kernelcache declares the split-segment command on all 150 of its kexts, macOS 13.5's arm64e collection on none of its 357, and the first prelinked macOS boot stopped on the panic | Ours |
| 0098 | config: quota in the macOS kext ABI variant (M5) | `SETUP/config/doconf` hands `DTV_KEXT_ABI_MACOSX` to `unifdef` (`-D` when make passes `=1`, `-U` otherwise: unifdef leaves a conditional alone when the symbol is unknown); `config/MASTER.arm64.bcm2712` adds `quota` to `FILESYS_BASE` under that symbol only, as Apple's `MASTER.arm64.MacOSX` has it; `config/Private.arm64.darwintv.exports` names the fifteen `_dq*`/`_qf_*` symbols that macOS's HFS+ kext binds. Measured: the variant exports 6,276 names (6,261 + those fifteen), the HFS+ closure has 0 unresolved name, and the default build's exported set is the 5,815 it had, diff empty | Ours |
| 0099 | osfmk, arm64: the EL0 ldraa/ldrab fallback reads the whole offset and the pre-indexed form (M5) | `osfmk/arm64/sleh.c`, `dtv_emulate_pac_at_el0()`: the mask asked for bits 11-10 = 01, so `ldraa Xt, [Xn, #simm]!` (bit 11 = W = 1) was never emulated and the C++ runtime of `tzinit` died of SIGILL on `ldraa x9, [x8, #32]!` (0xf8204d09); and the offset was `imm9` read as 9-bit signed where the architecture's is the 10-bit signed `S:imm9` (S is bit 22), scaled by 8 — equal from -2048 to 2040 bytes, different beyond. The mask is now bit 10 alone, W writes the address back to Xn, S is part of the offset. A static function: the default build's exported set is unchanged, diff empty | Ours |
| 0100 | bsd: the macOS userland's IOPOL_SCOPE_DARWIN_BG, in the variant built for it (M5) | `bsd/kern/kern_resource.c`, `iopolicysys_disk()`: `ENOTSUP` for `IOPOL_SCOPE_DARWIN_BG` unless `XNU_TARGET_OS_OSX` is defined (the embedded answer, kept); the build that passes `DTV_KEXT_ABI_MACOSX=1` answers it with `TASK_POLICY_DARWIN_BG_IOPOL`, which `osfmk/kern/task_policy.c` already carries. `xpcproxy` of macOS 13.5 asserts that `setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_DARWIN_BG, IOPOL_THROTTLE)` succeeds: 46 of them died in the first multi-user boot past the boot tasks | Ours |
| 0101 | security, bsd: macOS's rootless check answered from SF_RESTRICTED alone, in the variant (M5, ADR 0017) | `security/mac_dtv_rootless.c` (new, empty outside the variant), `bsd/kern/amfi_static.c` (the policy `Sandbox` of patch 0048 hands it call 2), `security/conf/files`: in the build that passes `DTV_KEXT_ABI_MACOSX=1`, the generic Sandbox check (call 2) of the exact shape `rootless_check_trusted_internal` builds (operation `file-write-data`, flags `0x20000005`, a path or a descriptor) gets a 64-bit result of 1 for a file with `SF_RESTRICTED`, 0 for any other; every other check (`launchd`'s `mach-lookup` checks among them) keeps the stub's answer, success with nothing written. It is what `launchd` asks of a service's plist before it lets it claim an event stream (Q109). `dtv_rootless_sf=0` turns it off; the first answer prints one line. A first version that refused the other checks denied every Mach lookup (20,283 `denied lookup … 159` in `m5-v15t`); fixed before export | Ours |
| 0102 | config: audit in the macOS kext ABI variant (M5) | `config/MASTER.arm64.bcm2712`: `config_audit` in `SECURITY_BASE` of the variant, as in Apple's `MASTER.arm64.MacOSX`. macOS's `launchd` joins the root audit session for its system services and exits on `could not re-join root audit session` (pid 1, `m5-v15s`); the variant's stand-ins of patch 0086 for `setaudit_addr()` and `audit_session_self()` are compiled out of it | Ours |
| 0103 | bsd: dtvexit=<names> prints where a named process called exit() (M5) | `bsd/kern/kern_exit.c`, `BCM2712` only: with `dtvexit=<name>[,<name>...]` and `dtvcrash=1`, a named process that calls `exit()` with a status other than 0 prints `dtv exit: name[pid] exit(N)` and the frames of the calling thread (the format of the `dtvcrash` lines, `sig 0`). Diagnostic; it found `WindowServer`'s `exit(1)` in `main` | Ours |
| 0104 | config: macOS's userland file system options in the macOS kext ABI variant (M5) | `config/MASTER.arm64.bcm2712`: `config_ext_resolver`, `config_volfs`, `config_triggers`, `config_file_leases` in `FILESYS_BASE` of the variant, from Apple's `MASTER.arm64.MacOSX`. `opendirectoryd` registers as the identity resolver with `identitysvc()` (syscall 293) and died of `SIGSYS` without `CONFIG_EXT_RESOLVER` (`m5-v16i`). `config_searchfs` does not build with this tree's warnings and is left out, as are the options that change how the root is mounted | Ours |
| 0105 | bsd, osfmk: `dtvtrace=<names>`, the last system calls of a named process, at a failed `exit()` and at a fault (M5) | `bsd/kern/dtv_trace.c` (new, `BCM2712` only), `bsd/dev/arm/systemcalls.c`, `bsd/kern/kern_exit.c`, `osfmk/kern/exception.c`; the entry points are `__private_extern__`, so the default build's 5 815 exported names do not move. Diagnostic only: it reads the arguments of the process it was asked to trace and prints a ring of 64 calls when that process dies. It named both `EACCES` walls of `m5-v19b`/`m5-v19d` and the `abort()` of `m5-v19n`. On the macOS 27 route (M27) a line quotes the second argument of the `*at` calls (218, 463 to 473, 475, 476, 488), whose path comes after a descriptor, and keeps the first 127 bytes of a longer path (`m27-b33`) | Ours |
| 0106 | osfmk, libkern: the permissive development profile of ADR 0019, one switch and one line per relaxation (M5) | `osfmk/kern/dtv_permissive.c` (new, empty outside the macOS variant), `libkern/c++/OSKext.cpp`, `osfmk/ipc/ipc_init.c` (a non-default `ipc_control_port_options` honoured only under the switch): under `dtv_permissive=1` the *start routine* of the kexts its table names is not called, their exported symbols stay; `dtv: … permissive (ADR 0019)` names each one. The rows it carries are in [`docs/security-debt.md`](security-debt.md). `com.apple.driver.AppleMobileFileIntegrity` joined the table after `m5-v21c`: its start routine writes its `mac_policy_conf` in its own `__DATA_CONST`, which `arm_vm_prot_finalize()` makes read-only before any kext starts ("Unexpected fault in kernel static region"). | Ours |
| 0107 | iokit: the display user client says what a client asks of it (M5) | `iokit/Kernel/arm/DtvFramebuffer.cpp`, the arguments only in the macOS variant: the first calls of each selector, and the scalar arguments of every selector ≥ 64, so the ABI a client of unknown version speaks can be read from the serial line. SkyLight 13.5's `WindowServer` asks 83, 79, 74, 57, 33, 29, 22, 15, 12, 17 and 0, which this driver does not implement (`m5-v19p`) | Ours |
| 0108 | bsd: the AMFI policy grants a privilege from an entitlement, the way Apple's AMFI does (M5) | `bsd/kern/amfi_static.c`, macOS variant only (the default build keeps the policy as it was): `mpo_priv_grant` answers `PRIV_WORK_INTERVAL` (`com.apple.private.kernel.work-interval`) from the entitlements of the calling process, and names once, in the log, any other privilege a process's own thread is denied. Faithful to Apple's policy, so no row of `docs/security-debt.md` | Ours |
| 0109 | osfmk, libkern, bsd: the macOS variant says which kexts of a prelinked collection load and which start, and can start one that nothing matches (M5) | `libkern/c++/OSKext.cpp` and `libkern/libkern/c++/OSKext.h`: `dtvkexts=1` prints `dtv: kext load <id>` for every module a collection adds and `dtv: kext start <id> result <code>` for every start; `OSKext::startIdentifierForDiagnostics()` and `dtv_kext_start_spike()` (`dtvkextspike=1`, asked from `bsd/kern/bsd_init.c` after IOKit's matching pass) start a kext by identifier and print the metaclasses of Apple's display classes; `dtvkextforce=1` does the same through `OSKext::load()` (`loadIdentifierForDiagnostics()`), which loads the placed image and starts the kext without asking any personality to match. Diagnostics, not relaxations: off unless the boot argument is given, macOS variant only | Ours |
| 0110 | iokit: the macOS variant leaves out the tvOS display stand-ins that carry Apple's class names (M5) | `iokit/Kernel/arm/DtvFramebuffer.cpp`, `iokit/Kernel/arm/DtvScaler.cpp` and `iokit/KernelConfigTables.cpp`: in the build that passes `DTV_KEXT_ABI_MACOSX=1` both drivers compile to nothing and their personalities (`AppleM2ScalerCSCDriver`, `DtvFramebuffer` on `darwintv,boot-framebuffer`) leave the kernel's config tables, so Apple's own `com.apple.driver.AppleM2ScalerCSCDriver` and `com.apple.iokit.IOMobileGraphicsFamily` can register those names (`m5-v21o` panicked on the duplicate; `m5-v22a` loads and starts the whole closure). ADR 0018, point 3. Patch 0107's logging, inside `DtvFramebuffer.cpp`, is compiled out with it. The default build keeps both drivers: 5,815 exported names, `diff` empty, same size (`kernel.default-0127`) | Ours |
| 0111 | osfmk: the macOS variant lets a task set its own role, as macOS does (M5) | `osfmk/kern/task_policy.c`, `task_policy_set(TASK_CATEGORY_POLICY)`: the embedded rule "you can't modify your own role" (`KERN_INVALID_ARGUMENT`) is compiled out of the build that passes `DTV_KEXT_ABI_MACOSX=1`, the answer macOS's own build (`XNU_TARGET_OS_OSX`) gives; `TASK_GRAPHICS_SERVER` still needs a privileged task. macOS's `WindowServer` sets its own role to `TASK_GRAPHICS_SERVER`, and SkyLight's session set-up then constructs a port with `MPO_TG_BLOCK_TRACKING`, which `mach_port_construct()` denies to any other role; the session was freed while still current and `WindowServer` faulted on it at Q114's site (`pc − slide 0x1852265a8`). With the patch that site is gone (`m5-v22b`). Faithful to macOS, so no row of `docs/security-debt.md`; the default build preprocesses to the same code | Ours |
| 0112 | bsd, osfmk: under the permissive profile, csops answers the entitlements of a process that lost CS_VALID (M5, ADR 0019) | `bsd/kern/kern_proc.c` (`CS_OPS_ENTITLEMENTS_BLOB`, `CS_OPS_DER_ENTITLEMENTS_BLOB`) and `osfmk/kern/dtv_permissive.c`: in the macOS variant, under `dtv_permissive=1`, a process without `CS_VALID` still gets its own entitlement blobs; the first time prints `dtv: entitlements of a process without CS_VALID permissive (ADR 0019)`. The shared cache rewritten by `tools/pacstrip` keeps Apple's page hashes, so `WindowServer` loses `CS_VALID` at its first rewritten page and its in-process `IOHIDEventSystem` refused the Admin client it is entitled to (Q120, `m5-v22d`); with the patch it lives (`m5-v22e`). A relaxation: its row is in `docs/security-debt.md` **Reverted by 0119 (2026-12-13).** | Ours |
| 0113 | osfmk: the macOS variant flushes a page above 4 GiB at its own address (M5) | `osfmk/arm/pmap/pmap.c`, `pmap_sync_page_attributes_phys()`: `pp << PAGE_SHIFT` is computed in 32 bits (`ppnum_t`) and truncates any physical page above 4 GiB; the macOS guest's 10 GiB of RAM run past it, and the first page of an object with non-default cache attributes (`softpipe`'s IOSurface and Metal buffers) flushed a truncated address and panicked in `phystokv_range` (`m5-v22j`–`m5-v22m`). The variant uses `ptoa()`; the default build keeps the line (Q122) | Ours |
| 0114 | osfmk: the macOS variant names the callers of an illegal physical address (M5) | `osfmk/arm64/arm_vm_init.c`: this port's panic path prints no backtrace and a `printf` just before a panic is still queued, so `phystokv()` and `phystokv_range()` put the kernel slide and twelve return addresses into the panic string itself. Diagnostic, variant only, acts only on that panic; it named `pmap_sync_page_attributes_phys()` | Ours |
| 0115 | security: under the permissive profile, a stand-in for macOS's Quarantine policy (M5, ADR 0019) | `security/mac_dtv_quarantine.c` (new) and `security/conf/files`: macOS loads a MAC policy named "Quarantine" from its own kext; this kernel loads none, so every `__mac_syscall("Quarantine", …)` failed with `ENOPOLICY`. In the macOS variant only, a policy of that name is registered at early boot: without `dtv_permissive=1` every call answers `ENOPOLICY`, as before; under the profile, calls 84 and 85 (a process's quarantine info) answer `ENOATTR`, calls 87 (set it) and 181 (set the process responsible for a pid, libquarantine's `responsibility_set`, which `responsibility_init` calls) answer 0 and record nothing, every other call `ENOPOLICY`; the first use prints `dtv: Quarantine (process info answered empty) permissive (ADR 0019)` and each call number is printed once (`dtv quarantine: <process> op <n>`). `iconservicesagent` calls 84 first thing in `main` and goes on only for `ENOATTR` — it exited 1 at every launch (`m5-v22y` trace: `code 381 "Quarantine" -> -103`), so SecurityAgent's main thread waited on IconServices, authd on SecurityAgent, loginwindow on authd (`m5-v22v` samples); `xpcproxy` asserts on any `responsibility_init` error but `ESRCH`, so `com.apple.ColorSyncXPCAgent` never ran and seven `WindowServer` display threads waited on ColorSync (`m5-v23o` samples, `m5-v23p` trace). A relaxation: its row is in [`docs/security-debt.md`](security-debt.md). The default build is unchanged (`kernel.default-0138`, 5,815 exported names, `diff` empty against `kernel.default-0125`, 0 warnings, 0 profile strings, same size) | Ours |
| 0116 | security: the macOS variant's Sandbox stand-in publishes `security.mac.sandbox.sentinel` (M5) | `bsd/kern/amfi_static.c`, macOS variant only: the policy of patch 0048 also publishes the string sysctl `security.mac.sandbox.sentinel` = `.sb-64747600`. `_amkrtemp()` of `libsystem_sandbox` names every atomic-replace temporary file `path + sentinel + "-XXXXXX"`, and the sentinel is that sysctl, which only Apple's Sandbox.kext publishes: without it `_amkrtemp` returns NULL with ENOENT, so every atomic write of Security.framework fails — MDS's `DbCreate` of `/private/var/db/mds/system/mdsObject.db` got NULL from `AtomicTempFile::create` and securityd aborted at start, after "Installing MDS", with "load cssm failed: -2147414013/-1" (`CSSMERR_DL_MDS_ERROR`), on every boot so far (`m5-v25e`; `O_EXLOCK`, `flock`, POSIX `F_SETLKW`, `fsync`, `F_FULLFSYNC`, `rename` and hard links all work on the guest's root, probed `m5-v25f` to `m5-v25m`). With the sentinel: 0 securityd crashes (`m5-v25n`). Not a security relaxation — no check is skipped and no sandbox runs on these boards — so no row of `docs/security-debt.md`; the default build is unchanged (5,815 exported names, `diff` empty) | Ours |
| 0117 | dtv_disk: a direct transfer of the cluster layer is not a raw transfer of a process (M5) | `bsd/dev/dtv_disk.c`, `dtv_disk_strategy()`: `B_PHYS` alone no longer sends a buffer to the bounce path — the cluster layer sets it too on its direct transfers (`CL_DIRECT_IO`, an uncached read with `F_NOCACHE`), on an `alloc_io_buf()` buffer that carries a UPL (`B_CLUSTER`) and a data pointer of 0, and those blocks went to `copyout()` at address 0, so every uncached read of the root that missed the page cache failed with EFAULT (`m5-v26n`) — among them the code-signature checks of Security.framework, which read the executable with `F_NOCACHE` (`m5-v26j`, `m5-v26m`), so no code signature of the root validated, VideoToolbox found no HEVC decoder in the software plug-in and the HEIC desktop picture decoded black; now only a buffer without a UPL takes the bounce path, a cluster buffer is mapped by `buf_map()`. With it, uncached reads, signature checks and the HEVC decode work (`m5-v26o`), and the Dock draws the desktop picture (`m5-v26u`). Shared by both builds: the default build (0142) keeps its 5,815 exported names (empty diff against `kernel.default-0140`), 0 warnings, 0 profile strings, same size (10,461,064 bytes) — the driver is shared, so the default build's code changes, not its names. Not a security relaxation — no check is skipped — so no row of [`docs/security-debt.md`](security-debt.md) | Ours |
| 0118 | iokit: on boards without an RTC, the calendar starts at the payload's time (M5) | `iokit/Kernel/IOStartIOKit.cpp`, `dtv_calendar_floor()` called from `IOKitInitializeTime()` right after `clock_initialize_calendar()`: these boards publish no `IORTC` (patch 0018 skips the wait for one), so the calendar starts at the epoch and macOS and tvOS boot on 1970-01-01, while code of Apple's assumes a date after 2001 — ControlCenter's Wi-Fi scanning animation takes `Int(Date.timeIntervalSinceReferenceDate / interval) % frames.count` for the index of its frame, which is negative before 2001, and traps on the subscript in a loop (`m5-v26u`, Q129). On these boards only, the patch reads `/chosen/dtv-boot-utc` (64 bits little-endian, seconds since the Unix epoch), the host's UTC time when the payload was packed (`tools.payload pack --utc-time`), and never starts the calendar before it; nothing changes when the property is absent. The tools write it on request (`build_adt(utc_time=...)`, `tools.qemuboot ... --host-time`, `scripts/mkcard-macos.sh --host-time`); under QEMU the payload is packed right before the boot, so the date is about right, on the board it is at least the day the card was made. With it the guest boots at the host's date and ControlCenter no longer traps (`m5-v26v`). Both builds carry it (BCM2837 and BCM2712 only): the default build (0144) keeps its 5,815 exported names (empty diff against `kernel.default-0140`), 0 warnings, 0 profile strings, same size (10,461,064 bytes). Not a security relaxation — no check is skipped — so no row of [`docs/security-debt.md`](security-debt.md) | Ours |
| 0119 | bsd, osfmk: csops no longer answers the entitlements of a process that lost CS_VALID (M5, ADR 0019) | Reverts 0112 in `bsd/kern/kern_proc.c` and `osfmk/kern/dtv_permissive.c`: the shared cache rewritten by `tools/pacstrip` is now re-hashed by `tools.pacstrip.codesign`, so no process loses `CS_VALID` (0 `cs_invalid_page` in `m5-v23w` and `m5-v24j`) and 0112's line was never printed again (`m5-v24j`). Its row of [`docs/security-debt.md`](security-debt.md) is raised. The session still opens without it (`m5-v27a`, kernel `kext-0147a.macho`); the default build (0148) keeps its 5,815 exported names (empty diff against `kernel.default-0140`), 0 warnings, 0 profile strings, same size (10,461,064 bytes) | Ours |

## The series on `xnu-12377.121.6`: the macOS 27 route (branch `macos-27`)

On the branch `macos-27` ([ADR 0022](decisions/0022-macos-27-on-xnu-12377-on-a-branch.md)) the series
applies to Apple's tag `xnu-12377.121.6`, and the clone's branch is `darwintv-12377` (cut from that tag);
`main` keeps the `xnu-8796.141.3` series above, frozen with the 13.5 route. The series was rebased on
2026-12-13 ([the first-kernel note](research/2026-12-13-macos-27-first-kernel.md)): each patch applied in
order with `git am -3`, conflicts ported to the `xnu-12377` code, then the BCM2712 macOS variant built and
every fix folded into the patch that introduced the code. A rebased patch keeps its number, subject and
author; its message gains a paragraph `Rebased onto xnu-12377.121.6:` or `Built on xnu-12377.121.6:` when
its change had to move. On this branch the macOS variant is the only kernel (ADR 0022, point 6).

**Not carried, and why:**

| # | Why |
| --- | --- |
| 0001 | `xnu-12377`'s makedefs no longer pass the clang flag it removed |
| 0003 | `xnu-12377` already ignores `-Wformat` at every `os_log_with_args`/`__doprnt` call site it touched |
| 0004 | `xnu-12377` defines `UIO_STACKBUF` the same way |
| 0005 | `xnu-12377` names the placeholders `reserved11` and `reserved13`: no duplicate `reserved10` |
| 0006 | `xnu-12377` has `IORPC.kernelContent` |
| 0008 | `xnu-12377` has no BCM2837 configuration; its fix is carried by 0015's `MASTER.arm64.bcm2712` |
| 0011 | Apple publishes `osfmk/arm64/kpc.c` and builds it only with `config_cpu_counters`, which BCM2712 does not select |
| 0052, 0053, 0070, 0074, 0107, 0110 | the tvOS display stand-ins (`DtvFramebuffer`, `DtvScaler`) and their logs: dormant here, since 0110 had compiled them out of the macOS variant, where Apple's display kexts define the same classes; the hunks of 0075 and 0077 on those two files go with them |
| 0112, 0119 | 0119 reverts 0112 |

**Changed on the way** (beyond moved context): 0002 is reduced to `-Wno-reserved-identifier` (the
chain's `CFLAGS_EXTRA` keeps Apple's six warnings as warnings, and the old list hid errors of 0022's mockfs
and 0034's msdosfs, now fixed there); 0009 comments out four unpublished AMCC sources instead of two;
0012 adds `ml_device_is_prod_fused()`; 0013 drops 36 more undefined exports; 0014 keeps only the interrupt
mask and clear of our PL011 driver, `xnu-12377`'s own driver doing the rest; 0015 takes `xnu-12377`'s
configuration attributes; 0036 and 0039 follow the PRNG's and the pmap's new start-up, and 0036's generator takes a spinlock with interrupts masked instead of a mutex, since `xnu-12377` draws random numbers with preemption disabled (Q138); 0042 feeds the
console from Apple's PL011 registers; 0056 also prints its crash line for a critical process, before the
kernel panics for it; 0065 and 0086 sit in the functions they were written for; 0087's stand-in makes its port in osfmk with `xnu-12377`'s five-argument `ipc_port_alloc()` (it called it with `xnu-8796`'s four through a local declaration; that branch of `CONFIG_AUDIT` is not compiled in the macOS variant, where 0102 turns audit on, so 0087 and 0086 are dormant there); 0106 factors the default of
`ipc_control_port_options` into `IPC_CONTROL_PORT_OPTIONS_DEFAULT`.

**New on this branch:**

| # | Patch | What it does | Ported from |
|---|---|---|---|
| 0120 | arm/pmap: the published pmap of xnu-12377 compiles in a board's configuration (M27) | declares `pmap_mark_page_for_cache_flush()`, which `pmap_data.c` defines and no published header declares | Ours |
| 0121 | libkern: the kernel's own SHA-512 without the crypto module (M27) | `SHA512_Init/Update/Final` fall back to `ccsha512_di()` when `g_crypto_funcs` is NULL: `xnu-12377`'s `entropy.c` and `write_random()` hash with SHA-512 | Ours |
| 0122 | bsd: the macOS variant publishes security.mac.lockdown_mode_state_public (M27) | the read-only Lockdown Mode state under the name macOS 27's `libsystem_darwin` reads (`os_lockdown_mode_enabled`); `xnu-12377` publishes only `security.mac.lockdown_mode_state` | Ours |
| 0123 | osfmk, arm64: the EL0 fallback takes sb, which the A76 does not have (M27) | `sb` (FEAT_SB, ARMv8.5) as a no-op at EL0: macOS 27's `dyld` runs it unconditionally in `_timingsafe_enable_if_supported` | Ours |
| 0124 | osfmk: the macOS variant gives its processes the whole 39-bit user space of its pmaps (M27) | `MACH_VM_MAX_ADDRESS_RAW` `0x7FFFE00000` (2 MiB short of the 39 bits BCM2712's pmaps cover) and every process given all of it: macOS 27's libmalloc maps its pointer ranges at a fixed `0x7180000000` and up, and `launchd` trapped without it (`m27-a4`); a first form gave the vm_map 47 bits and the kernel panicked mapping 96 TiB (`m27-b6`) | Ours |
| 0125 | osfmk: the macOS variant's shared region is 8 GiB (M27) | `SHARED_REGION_SIZE_ARM64` (and its nesting size) `0x200000000` in the variant: macOS 27.2.1's cache asks for `0x1CBB28000` bytes and slides up to `0x20000000`, 7.68 GiB in all, against `xnu-12377`'s 6 GiB | Ours |
| 0126 | osfmk: the macOS variant reserves 16 GiB of kernel address space for zones (M27) | `ZONE_MAP_VA_SIZE` 16 GiB instead of 24 in the variant: the embedded kernel's address space also holds the physical aperture, and with the 13 GiB a RAM disk of macOS 27's root needs, the zones' claim panicked (`m27-b1`) | Ours |
| 0127 | osfmk, vm: a kernel without pointer authentication slides the authenticated pointers of a shared cache (M27) | `vm_shared_region_slide_page_v5()` (and `_v3()`) wrote an authenticated pointer only under `ptrauth_calls`: without it the pointer kept its encoded form and `launchd` faulted on it (`m27-b3`); it is now stored unsigned | Ours |
| 0128 | osfmk: on these boards a panic prints the backtrace of the panicking thread first (M27) | BCM2712 kernels have no interactive debugger, and the panic log printed the panic string alone; with `dtvcrash=1` (the tunable `dtv_panic_backtrace`, read once at boot), `panic_trap_to_debugger()` first prints the panicking thread's return addresses (32 frames) on one line, `dtv panic: backtrace of the panicking thread`, for Q138; without it the panic path is Apple's. The addresses give away the kernel's slide on the serial console: a row of `docs/security-debt.md`. Diagnostic only | Ours |
| 0129 | osfmk: the macOS variant stands in for the kernel names macOS 27.2.1's kexts bind that xnu-12377 has not (M27) | `osfmk/kern/dtv_kpi_stand_ins.c` (new, `DTV_KEXT_ABI_MACOSX=1` only) and `config/Private.arm64.darwintv.exports`: twelve names that 27.2.1's kexts (linked against xnu-13432.41.4) bind and xnu-12377 does not define — five code-signing and trust-cache calls of AMFI, Image4's version-2 interface (five), `IOService::CallPlatformFunction` and `ifnet_enable_synchronous_input`. Each answers as an absent feature (no hash, not found, no match, not supported; the Image4 registration accepted and kept nowhere) and says so once on the console; none grants anything. Without them `com.apple.security.Image4`'s start jumped to the collection's address and the kernel panicked (`m27-b46`) | Ours |
| 0130 | bsd/dev: under QEMU, `dtv_mock_rw=1` writes the RAM disk in place (L9) | The host of the disk gets an optional `write()` (`bsd/dev/dtv_disk.h`); only the RAM-disk host of QEMU (`bsd/dev/dtv_disk_mock.c`) has one, and with `dtv_mock_rw=1` the disk writes the RAM disk itself instead of keeping writes in the memory of the layer (`dtv_cow=1`, which it then does not make). The RAM disk is guest memory that QEMU's RAM file keeps after the boot, so the host reads back the root the guest wrote (`scripts/harvest-boot.sh`: logd's store as a `.logarchive`, Q143), and the writes no longer take kernel memory. The card of the board has no `write()` and is never written; without the argument the disk is as before. Test facility, no security relaxation | Ours |
| 0131 | osfmk/ipc: without a message filter, a check-in to a service has nothing to check, under the permissive profile (L9) | `mach_port_is_connection_for_service()` returns `KERN_NOT_SUPPORTED` while no message filter is registered, and the filter is the Sandbox kext's, which the macOS variant does not load. libxpc asks it of every check-in to a launchd service and takes the error for a forged check-in ("Failed to verify check-in connection port was derived from the listener connection port (kr=46)", "Bogus check-in attempt. Ignoring."): the servers ignore their clients, whose connections are interrupted — `logd_helper` (so `uuidtext` stays empty), `cfprefsd`, `opendirectoryd`'s membership (Q140), `runningboardd`'s handshake (Q142) (`m27-b57`, read from the log store harvested after the boot). In the macOS variant under `dtv_permissive=1` the function answers as for a service port without a sandbox label: the service port is checked as before, the policy is 0; it says so once on the console. A row of `docs/security-debt.md` (ADR 0019) | Ours |
| 0132 | bsd: dtvexit0=1 takes the exits of status 0 too, for dtvexit and dtvtrace (L9) | `bsd/kern/kern_exit.c`, `BCM2712` only: with `dtvexit0=1`, `dtvexit=<names>` prints where a named process called `exit()` and `dtvtrace=<names>` its last system calls for the exits of status 0 as well, which no crash report and no log line describes. For `WindowServer` of macOS 27.2.1, which exits with 0 and comes back two to four times in the first minutes of a boot (`m27-b70`: pids 104, 163, 170, 177, then 213; `m27-b71`: 107, 163, then 192; the 13.5 route's desktop boots `m5-v26v`, `m5-v26w` and `m5-v26u` keep one), while a desktop boot needs one pid (B3). Diagnostic; off without the boot-argument | Ours |
| 0133 | osfmk/arm64: with `dtvsha3=1`, `eor3`, `bcax`, `rax1` and `xar` of FEAT_SHA3 are emulated at EL0 (L9) | `osfmk/arm64/sleh.c`: the SHA-3 group is on every core Apple ships macOS on since the A12 and the userland of macOS 27 runs it with no feature check (1,059 words of it in libvMisc, WebCore and corecrypto alone); the Cortex-A76 takes it as an option, and in QEMU's model of it `ID_AA64ISAR0.SHA3` is 0 and the word is undefined. The kernel publishes `kHasFeatSHA3` = 0, which vImage does not ask: the converter it creates for CoreGraphics, in the `SecurityAgent` of `m27-b73`, ends in SIGILL on `eor3.16b v0.16b, v1.16b, v0.16b, v2.16b` (`0xce000820`, vImage+0xc5a4). With the boot-argument the four words are computed on the thread's saved vector registers, which `SPILL_REGISTERS` saves at every exception and the return path reloads; the encodings are QEMU's `a64.decode` and the operations its `gengvec64.c` (`eor3`: n ^ m ^ a; `bcax`: n ^ (m & ~a); `rax1`: n ^ rol(m, 1); `xar`: ror(n ^ m, imm6), the last two a 64-bit lane at a time). A core that has the group never traps these words. The class `sha3` joins the table of `dtvtrap=1` (patch 0089). To measure in `m27-b74` | Ours |
| 0134 | security: under the permissive profile, a stand-in for AMFI's syscalls answers libxpc's code requirement check (L9) | `security/mac_dtv_amfi.c`, macOS variant only, under `dtv_permissive=1` (ADR 0019, its row of `docs/security-debt.md`): macOS's policy "AMFI" comes from `AppleMobileFileIntegrity`, whose start this kernel does not call, so `__mac_syscall("AMFI", …)` answered `ENOPOLICY`. libxpc checks a code-signing requirement for the peer of a connection with call 102 and asserts `matched == (match_result.error_code == AICMR_MATCH)`: with no one answering, `Dock` (17 times in `m27-b77`), `analyticsd` and `AirPlayXPChelper` aborted at their first requirement, and the session of uid 501 had no desktop. Under the profile call 102 answers 0 with the error code 0 (every code matches every requirement), 103 answers 0, the others `ENOPOLICY`; the first use prints `dtv: AMFI (code requirement answered match) permissive (ADR 0019)`. A relaxation, nothing is checked |
| 0135 | security: under the permissive profile, the Sandbox stand-in answers the issue of an extension with a token of ours (L9) | `bsd/kern/amfi_static.c`, macOS variant only, under `dtv_permissive=1` (ADR 0019, its row of `docs/security-debt.md`): the policy named "Sandbox" (patch 0048) stands for the kext macOS does not run here, and answered `ENOENT` to call 5, the issue of a sandbox extension. macOS's userland hands extensions around as the text that call writes: `secinitd` issues one for the `Data` folder of a sandboxed agent's container and puts it in the reply that `libsystem_secinit` waits for before `main`; with none, `libsystem_secinit` ends the process on its own `brk #1` (`WallpaperAgent` 20 times and `notificationcenterui` 15 in `m27-b80`; 280 issues failed in `m27-b79`). Under the profile call 5 answers 0 and writes `dtv-sandbox-extension` into the caller's buffer (the fifth word of its argument); without it, `ENOENT` as before; the first issue prints `dtv: Sandbox (extension issue answered with a token of ours) permissive (ADR 0019)`. Measured in `m27-b81`. |
| 0136 | security: under the permissive profile, the Sandbox stand-in consumes a token of ours (L9) | `bsd/kern/amfi_static.c`, macOS variant only, under `dtv_permissive=1` (ADR 0019, its row of `docs/security-debt.md`): call 6 of the policy named "Sandbox" (patch 0048) is the consumption of an extension (libsystem_sandbox 27.2.1 answers it from +0x1124, where it logs its failures as "sandbox_extension_consume"), and the stand-in answered `ENOENT` there, like every call that must return data. The token of 0135 made it visible: `cfprefsd`, which consumes the extension a client issues for a folder of preferences, answered "Unable to consume sandbox extension" for each, CFPreferences faulted and asked again ("cfprefsd has failed to consume a sandbox extension. Bailing out.", 1,529 times for `SecurityAgent` in `m27-b81`), and the automatic login did not complete. Under the profile call 6 answers 0 when the token it is handed is `dtv-sandbox-extension` (the first word of its argument is the address of that text); any other token answers `ENOENT`, as before; the first consumption prints `dtv: Sandbox (a token of ours is consumed) permissive (ADR 0019)`. The kernel of the first build panicked on a `NULL` given to `copyinstr` (`m27-b82`). Measured in `m27-b83`: the kernel line at the third minute, after "sandbox: cfprefsd op 6", 0 "failed to consume" in the boot, and the session of uid 501 opens. |
| 0137 | k27: the kernel names macOS 27.2.1's kexts bind are the KPIs of the macOS 27 kernel (ADR 0023) | Port of the OnePlus port's 26/40 (APSL-2.0). `osfmk/kern/dtv_kpi_stand_ins.c`: the code-signing, trust-cache and Image4 v2 names of 0129 answer as macOS 27's kernel does (the cdhash and its length, the 20-byte trust-cache and compilation-service functions, the Image4 v2 registration kept read-only-late); `query_trust_cache_with_length` answers `KERN_NOT_FOUND` while the runtime is compiled out (0018); `IOService::CallPlatformFunction` and `ifnet_enable_synchronous_input` stay stand-ins. `bsd/kern/dtv_k27_compat.c` (new): `task_get_sanitizer_config`, `vnodeop_desc_name`, the two content-protection queries of `vfs_context`, `cluster_update_range_with_callback` (real, as upstream), and `k27_sandbox_sysctlbyname`, exported, unused (its use is a relaxation of ADR 0019). The XTS-AES KPI (`xts_start`, `xts_encrypt`, `xts_decrypt`, `xts_done`) exported. The 15-root closure of ADR 0023 prelinks with no unresolved name (it had nine). |
| 0138 | k27: TrustCacheInterface_t gains queryWithLength, as macOS 27's AMFI registers it (ADR 0023) | Port of the OnePlus port's 31/40, as it is: macOS 27's AMFI registers version 5 of the interface, one pointer longer, and every later member of `amfi_t` moves by it. |
| 0139 | k27: mpo_vnode_check_lookup_preflight gains macOS 27's flags argument (ADR 0023) | Port of the OnePlus port's 33/40, as it is: macOS 27's Sandbox takes the lookup flags (bits 0-4) before the PAC discriminator; the kernel passes 0. |
| 0140 | k27: macOS 27.2's Sandbox ends a rename swap (mpo_vnode_notify_end_rename_swap) (ADR 0023) | Port of the OnePlus port's 43/44, as it is: the slot `mpo_reserved16` is the end hook that releases the two rw locks the will hook took; the rename path calls it after every rename swap. |
| 0141 | arm64: the PAC words are classified by one table, shared by the EL0 emulation and the pager (ADR 0023) | `osfmk/arm64/dtv_pac.c` (new): `dtv_pac_classify`, `dtv_pac_rewrite`, `dtv_pac_ldraa_offset` and the 4 KiB `dtv_pac_page_transform`; it compiles on the host, and `tests/test_dtv_pac_table.py` compares it with `tools/pacstrip/rewrite.py` on 3,129,400 words, with no difference. `dtv_emulate_pac_at_el0` classifies through it (0084, 0099, 0123); an `msr` immediate to the PSTATE fields is now a no-op when it traps, as the static rewrite writes it. `<arm64/dtv_pac.h>` is exported for `bsd/`. |
| 0142 | vm: apple_protect_pager_create takes a reference on the pager that won the race | Upstream XNU returned the winner of the creation race without its caller's reference, and leaked the caller's `pager_crypt_info` when it had switched to a matching one. Rare with FairPlay alone, ordinary once every executable mapping of Apple's text goes through the pager (0143). |
| 0143 | vm: with dtvpacpager=1, Apple's PAC words are rewritten after their pages are validated (ADR 0023) | `bsd/kern/dtv_pac_pager.c` (new): with `dtvpacpager=1`, executable mappings of Apple's code-signed arm64e files are switched onto `apple_protect_pager` with `dtv_pac_page_transform` as `page_decrypt`, from `map_segment()`, `mmap()` and `mprotect()` with `PROT_EXEC` and without `PROT_WRITE`, and `vm_shared_region_map_file_setup()` for the dyld shared cache (every image's instruction sections and the text-stubs sub-caches); the pristine page is validated, then copied and rewritten, and the disk keeps Apple's bytes. Data in `__TEXT` and libcorecrypto (its FIPS self-test hashes its text in memory) are never rewritten; anonymous and JIT memory, and raw Mach remaps, stay on the EL0 trap. `sysctl kern.dtv_pac_pager` counts pages, words, switches by site and refusals by reason. Off by default. Measured with `dtvpacpager=1` (`m27-g2-01`): 5,402 PAC traps in the first 30 s against 1,925,072 without it (`m27-g1-07`, same commands); 5,064 pages transformed, 120,165 words rewritten, 108 mappings switched, libcorecrypto left as Apple's. |
| 0144 | bsd: the System volume of macOS's restore image is mounted unauthenticated with rootauth=0 and an unauthenticated root allowed (ADR 0023) | `bsd/kern/bsd_init.c`, macOS variant only: when APFS refuses `FSIOC_KERNEL_ROOTAUTH` (error 80: the restore image's System volume is unsealed and no boot manifest names its root hash), the refusal is excused, and printed, only when the boot argument `rootauth=0` and `CSR_ALLOW_UNAUTHENTICATED_ROOT` (`/chosen/asmb/lp-sip1`, `tools.qemuboot --apfs-route`) are both present; without them the kernel still panics ("rootvp not authenticated after mounting", `m27-g1-03`). The boot argument is the OnePlus port's 8/40 (APSL-2.0). Its row in `docs/security-debt.md`. |
| 0145 | vm: the kernel of the macOS route looks for the shared cache's Preboot volume where macOS puts it (ADR 0023) | `bsd/vm/vm_unix.c`: the kernel of the macOS route is built for an embedded target, so its check that a shared cache outside the root volume is on the Preboot volume looked up `/private/preboot/Cryptexes` and refused the cache of the OS cryptex in `/System/Volumes/Preboot/Cryptexes` ("not on process' root volume nor preboot volume", `m27-g1-05`); with `DARWIN_TV_KEXT_ABI_MACOSX` it looks up macOS's path. Measured: dyld maps the cache and `launchd` gives a shell (`m27-g1-06`). |
| 0146 | build: the macOS variant of the kernel is built with `CONFIG_FIRMLINKS=1`, so a volume of APFS's volume group can carry firmlinks (ADR 0023) | `makedefs/MakeInc.def`: `DTV_KEXT_ABI_FLAGS` gains `-DCONFIG_FIRMLINKS=1` for `DARWIN_TV_KEXT_ABI_MACOSX` only; without it the guest's `mount` of Data panicked on `vnode_setasfirmlink` answering `ENOTSUP` (45) and the `vnode_put(NULL)` that follows (`m27-vg-04`) | a boot of `m27-vg-08` mounts Data and takes the guest pass to `CPU halted` |
| 0147 | kern: the `dtvapplesec=` mask lets a boot ask for Apple's own security kexts, bit by bit, and the stand-ins of ADR 0019 stand down for the bits it carries (ADR 0023) | `osfmk/kern/dtv_permissive.c` (`dtv_applesec()`, `dtv_applesec_on(bit)`, the bits `0x1` corecrypto, `0x2` AppleImage4, `0x8` AppleMobileFileIntegrity, the un-skip's `dtv: %s starts, dtvapplesec=0x%x` line), `osfmk/kern/startup.c` (bit `0x4`: the trust cache's runtime and its static cache), `bsd/kern/amfi_static.c` (bit `0x8`: both AMFI stand-ins stand down and say so); every addition is under `DARWIN_TV_KEXT_ABI_MACOSX`, so the embedded build is unchanged | `m27-g3-01` (bit 1, corecrypto starts and boots), `m27-g3-02` (bit 2), `m27-g3-03` (bit 8), `m27-g3-04` (bit 4); the design is [ADR 0023](decisions/0023-whole-system-on-apfs-apple-security-pac-after-validation.md) |
| 0148 | kern: with bit 8 of `dtvapplesec=`, `__PLK_DATA_CONST` and `__DATA_CONST` stay writable past `machine_lockdown()` and are made read-only again before `launchd`, once Apple's AMFI has registered (ADR 0023) | `osfmk/arm64/arm_vm_init.c` (`arm_vm_prot_finalize()`, new `dtv_static_data_lockdown()`) and `bsd/kern/bsd_init.c` (`bsdinit_task()`), macOS variant only. Measured: `m27-g3-05` (w7: the fault moves to the kernel's `__DATA_CONST`, `zone_security_array`), `m27-g3-08` (w8: with `/options` + NVRAM the AMFI conf collides with our stand-in's name, `AMFI mac policy could not be registered!`), `m27-g3-11` (w9: `registered before launchd: yes after 0 ms`, both segments read-only again before `launchd`) | `darwintv-12377` `c78b2a9`; kernels `work/kernel.variant-w7` to `w9`, prelinks `g1-h` to `g1-j` |
| 0149 | security: `mac_dtv_amfi.c` stands down under bit 8 of `dtvapplesec=`, so Apple's AppleMobileFileIntegrity can register its policy named "AMFI" (ADR 0023) | `security/mac_dtv_amfi.c`, macOS variant only; prints `amfi: the syscall stand-in of ours is off, Apple's AMFI answers (dtvapplesec=0x%x, ADR 0023)`. Measured `m27-g3-08` (the EEXIST panic without it), `m27-g3-11` (Apple's policy registers with it) | `darwintv-12377` `d9ca6fb`; kernel `w9`, prelink `g1-j` |
| 0150 | kern: the trust cache runtime and its lock are created early, before `machine_lockdown()`, and its interface checks and static cache load wait in `bsdinit_task()` for Apple's AMFI, with bit 4 of `dtvapplesec=` (ADR 0023) | `osfmk/kern/startup.c` and `bsd/kern/bsd_init.c`, macOS variant only: since turn 6, the empty trust cache runtime and its lock are created early in `kernel_bootstrap_thread()` before `machine_lockdown()` (its storage is `SECURITY_READ_ONLY_LATE`); only the interface checks (`img4if`, `amfi`) and the loading of the static cache run in `bsdinit_task()` (`dtv_trust_cache_late_init()`), after the wait for Apple's AMFI; query paths answer `KERN_NOT_FOUND` while `amfi` is NULL. Measured `m27-g3-12`/`m27-g3-13` (masks 6 and 14 panic on the stale/absent AMFI interface at the old site), `m27-g3-14` (w10: runtime up after Apple's AMFI, `attempting to load 1 external trust cache modules`, then a data abort in the AMFI kext on our xnu-8796 trust cache — Q173, open) | `darwintv-12377` `1087339`; kernel `w10`, prelink `g1-l` |
| 0151 | security: under `dtv_permissive`, the rootless check of class `KernelExtensionManagement` answers trusted for a path under `/Library/GPUBundles` (ADR 0019) | `security/mac_dtv_rootless.c`, macOS variant only, under `dtv_permissive_on()`: for class `KernelExtensionManagement` and a path (`vn_getpath`) under `/Library/GPUBundles/` or `/System/Volumes/Data/Library/GPUBundles/`, answers trusted and prints `dtv: rootless KernelExtensionManagement answered trusted for /Library/GPUBundles (ADR 0019)`; any other class, other path, or `dtv_permissive=0` keeps the `SF_RESTRICTED` answer of patch 0101. Row in `docs/security-debt.md`. Measured in `m27-mu-12` and `m27-mu-13` (kernel `w12`): trust line appears, `DtvMetal` loads in `WindowServer` and compiles CoreAnimation pipelines on softpipe (M4 proved, Q175 answered) | `darwintv-12377` `a53764a`; kernel `w12` |
| 0152 | bsd: syscall 214 is `fchflagsat` in the macOS variant (ADR 0023) | `bsd/kern/syscalls.master` declares syscall 214 `fchflagsat` under the macOS variant (stays `nosys` elsewhere) and `bsd/vfs/vfs_syscalls.c` implements it via `nameiat` + `chflags1()`. Syscall 214 exists in macOS 27 (`libsystem_kernel` 27.2.1 `_fchflagsat+0x8`, `mov w16, #214`) and killed `chflags` (`m27-gpu-02`) and `cp -Rpn` (`m27-tpl-01`) on SIGSYS while it was `nosys` in `xnu-12377`. **Exercised and proved in the guest** (`m27-fcf-01`, kernel `w14`, tag `pass=FCHFLAGSAT-CHECK`): `chflags uchg` → 0 with `uchg` in `ls -lO`, `chflags nouchg` → 0, `cp -Rpn` of `/Library/GPUBundles` → 0, `chflags -R restricted` → 0 with `restricted` on `DtvMetal.bundle`, no SIGSYS | `darwintv-12377` `2cfd139`; kernels `w12`, `w14` |
| 0153 | kern: `dtvpanicall=1` prints, at a panic, the stacks of all kernel threads and of the other tasks' threads in the kernel (ADR 0023) | `osfmk/kern/debug.c`, under `dtvpanicall=1`: at a panic, prints the stacks of all kernel threads and of other tasks' threads running in kernel mode, at most 24 frames per thread and 256 threads in total, each thread with its continuation. Diagnostic; off without the boot argument. A first draft walked `task->threads`/`tasks` as the queues of method 1 of `kern/queue.h` and printed nothing useful; fixed in kernel `w17`, which also prints each thread's continuation. **Settled Q177 with the `m27-mu-19` dump (50 threads):** the root-mount race is a deadlock in the `IOBSD` matching pass (`is_arv_enabled()` waits `IOBSD` with no timeout while holding APFS's global mutex; `reports/q177/RAPPORT.md`, bench tree) — **no kernel patch for Q177**: the fix is the prelink's order of the pass, `tools.prelink --probe-score com.apple.filesystems.apfs:com_apple_filesystems_apfs=1000` (prelink `g1-t`), measured 5/5 root mounts in `m27-mu-23` to `m27-mu-27` | `darwintv-12377` `777c4a8`; kernels `w15` to `w17` |
| 0154 | bsd: under `dtv_permissive`, the sysctl name `security.mac.img4.ignition_blob` answers `ENOENT`, as when AppleImage4 does not run (ADR 0019) | `bsd/kern/kern_newsysctl.c`, `name2oid()`: under `dtv_permissive=1` and `dtvignitionblob=0` (the default), the name `security.mac.img4.ignition_blob` answers `ENOENT`, as on a boot without AppleImage4; the first answer prints `dtv: security.mac.img4.ignition_blob hidden: …`. Q174 answered (`reports/q174`, outside the repository): `libignition` is linked into `/usr/lib/dyld` and makes a single `sysctlbyname("security.mac.img4.ignition_blob")` before its first step; AppleImage4 registers the OID but publishes the 132-byte blob only with an iBoot manifest, and its `start` stops at `root power domain not yet available: 19`, so its handler would wait forever (`lck_mtx_gate_wait` with no deadline, then `while (!flag) IOSleep(1)`). Row of `docs/security-debt.md`. Measured: `m27-g3-22` (kernel `w16`, mask 14) prints the hidden line then `libignition: 1: ignition blob not available`, and the boot goes on to `*** Single-user boot ***` | `darwintv-12377` `f196ab8`; kernel `w16` |
| 0155 | bsd: the privileges an entitlement grants are granted by the Sandbox stand-in, not the AMFI one, and read through the AMFI interface that is registered (ADR 0023) | `bsd/kern/amfi_static.c`: `mpo_priv_grant` is carried by the ops of the policy named "Sandbox" (registered at every boot, whatever `dtvapplesec=`), and the entitlement is read through `IOCurrentTaskHasEntitlement` (the AMFI interface in force). Cause (`reports/g3-privgrant`, outside the repository; `m27-mu-16`): Apple's AMFI 27.2.1 has **no** `mpo_priv_grant` slot — on macOS the grant of `PRIV_WORK_INTERVAL` (`com.apple.private.kernel.work-interval`) lives in Apple's `sandbox` kext — and our grant lived in our AMFI policy, which bit 8 of `dtvapplesec=` turns off; under G3 `WindowServer` (uid 88) then crashed in a loop (`m27-mu-16`: 9 times in 200 s, SIGSEGV `far 0x10` in `_work_interval_instance_alloc+0x4c` ← SkyLight `_SLXServer+0x440`, after `priv_check_cred(PRIV_WORK_INTERVAL)`). Faithful to Apple's layout (as 0108), so no row of `docs/security-debt.md`. **Proved and reproduced:** `m27-mu-18` (kernel `w18`, mask 15) prints `dtv: privilege 1008 granted to WindowServer by com.apple.private.kernel.work-interval`, then `dtvmetal[WindowServer 108]` and `[208]`; probe pass: `loginwindow` pid 105 `etime 11:22`, `WindowServer` pid 208 `etime 08:56`, no exit, no crash. Reproduced in `m27-mu-22` (`WindowServer[210]` from 12:27:03, alive 14 min 45 s at `launchd`'s last line 12:41:48; `loginwindow[105]` 17 min 18 s; 247 `dtvmetal` lines); non-regression without G3 on the same kernel `w18` in `m27-mu-20` (grant and Metal both present) | `darwintv-12377` `c7c6b3f`; kernel `w18` |
| 0156 | kern: the trust cache query types 0 to 3 pass to Apple's AMFI in the macOS variant (ADR 0023) | `bsd/kern/kern_trustcache.c` and `osfmk/arm/pmap/pmap.c` (kernel `w15`): query types 0 to 3 are passed to `amfi->TrustCache.query` — the AMFI of 27.2.1 asks for type 3, which the KDK header ignores — and a type-3 pass prints `dtv: trust cache query type 3 passed to Apple's AMFI (ADR 0023)`; before it the kernel itself answered `unable to query trust cache: invalid query type: 3` (`m27-g3-19` to `m27-g3-21`). Measured: `m27-g3-22` (kernel `w16`, mask 14) — `loaded external trust cache module: 0`, `__PLK_DATA_CONST and __DATA_CONST read-only now, before launchd`, the type-3 line (Q173 answered) | `darwintv-12377` `945d42d`; kernels `w15`, `w16` |
| 0157 | bsd: dtvpanicall's companion `dtvpanicafter=N` panics on request N seconds after the kernel starts (ADR 0023) | `bsd/kern/bsd_init.c`: `dtvpanicafter=N` (seconds, 0 the default: nothing) enters one thread call from `bsdinit_task()` whose deadline is N seconds after the start of the kernel; its callout panics `dtv: panic on request after N s (dtvpanicafter)`, so that `dtvpanicall=1` (0153) prints the stacks of a hang that has no timeout of its own; setting it up prints `dtv: dtvpanicafter=N, panic scheduled (ADR 0023)`. Under `DARWIN_TV_KEXT_ABI_MACOSX`. Built in kernel `w15` and later; not yet exercised by a boot | `darwintv-12377` `77f95f6`; kernels `w15` to `w18` |
| 0158 | kern: `dtvpanicname=SUBSTR` limits the stacks of `dtvpanicall` to the tasks of that name, and each user thread gets its user pc, lr and fp (ADR 0023) | `osfmk/kern/debug.c`: the dump of 0153 stops at 256 threads, kernel_task first, in the order of the tasks queue, so in an open session a recent task is never reached. With `dtvpanicname=SUBSTR`, kernel_task is left out and only the tasks whose `p_comm` contains SUBSTR are printed; each thread of a user task carries `task <pid> <name>` and the pc, lr and fp of its saved user state (`get_user_regs()`, validated with `ml_validate_nofault()`; no user memory is read in the panic context): `upc <pc> ulr <lr> ufp <fp>`. Without the argument the dump is the same, plus the name and the user registers. **Measured:** with `dtvpanicafter=2400 dtvpanicname=UserAccount`, the three threads of `UserAccountUpdater` (pid 554), the main one sleeping in a `mach_msg2` receive (`upc _mach_msg2_trap+0x8`) in its last plug-in, `com.apple.controlcenter.updater` (`m27-mu-33`, `reports/q168d` of the bench tree — Q168's chain) | `darwintv-12377` `285c896`; kernel `w19` |
| 0159 | bsd: under `dtv_permissive`, `dtvhidepath=P1,P2` makes `posix_spawn()` and `execve()` of those paths answer `ENOENT`, as if the file were absent (ADR 0019) | `bsd/kern/kern_exec.c` (at the very top of `posix_spawn()` and `__mac_execve()`, before any allocation) and `osfmk/kern/dtv_permissive.c`: up to 8 absolute paths, comma-separated, read once; under `dtv_permissive_on()` only, a call whose path is exactly one of them answers `ENOENT`, and the kernel prints once per path `dtv: posix_spawn of <path> answered ENOENT (dtvhidepath, ADR 0019)`. Once the session opens, `loginwindow` of 27.2.1 spawns `/System/Library/CoreServices/UserAccountUpdater` and waits for it with `waitpid()` and `dispatch_semaphore_wait(DISPATCH_TIME_FOREVER)`; the tool never returns under QEMU (its main thread sleeps in a `mach_msg2` receive inside its last plug-in, `m27-mu-33`/`reports/q168d`), so the Dock is never launched and the screen stays black; on the earlier HFS root the binary was missing, the launch failed with ENOENT and `loginwindow` went on in 13 ms. Apple's System volume is not changed. A relaxation: its row is in [`docs/security-debt.md`](security-debt.md). **Measured:** `m27-mu-34` (kernel `w20`) prints the ENOENT line, then the Dock, ControlCenter, SystemUIServer and the Finder start; `m27-mu-37` shows the desktop (Q168 answered) | `darwintv-12377` `5478bd0`; kernels `w20` |
| 0160 | bsd: under `dtv_permissive`, `dtvsbcheck=1` answers `sandbox_check(pid, NULL)` with 1 for app-sandbox entitled processes in an `.appex` or an `XPCServices` bundle (ADR 0019) | `bsd/kern/amfi_static.c`, Sandbox call 2 of the stand-in: the shape `{verdict, pid, operation = NULL}` that `libsystem_sandbox`'s `sandbox_check` builds gets the verdict word 1 when the target's signature carries `com.apple.security.app-sandbox` (`IOTaskHasEntitlement`) and its executable path (`vn_getpath_fsenter` on the text vnode) contains `.appex/` or `/XPCServices/`; every other call keeps the stand-in's answer. `libxpc`'s `_xpc_main` traps on a verdict of 0 ("XPC service requested sandbox, but is not sandboxed!"): the wallpaper extensions of 27.2.1 died there (Q179); with the verdict they live (`m27-mu-40`, `m27-mu-47`). Unrestricted, an entitled helper (`AmbientDisplayAgent`) held its secinit `AppSandbox` call 16 minutes and the session came at T+49 (`m27-mu-40`). The kernel prints once `dtv: sandbox_check answered 1 for an app-sandbox entitled process in an .appex or an XPCServices bundle (permissive, ADR 0019)`; its row is in `docs/security-debt.md`. |
| 0161 | iokit: `DtvCPU` starts the secondary cores under QEMU virt: no `processor_start()` on a core its registration already booted, a core that does not come up is skipped, the PSCI conduit is looked up once wherever it is first needed (Q181) | `iokit/Kernel/arm/DtvCPU.cpp`, macOS variant only: on this tree `ml_processor_register()` boots each core (`processor_boot()`, `!USE_APPLEARMSMP`) and the kext-side `processor_start()` is `processor_start_from_kext()`, which answers `KERN_FAILURE`: `startAll()` panicked on it for cpu 0 (`m27-mu-39`); it now logs and skips a core that never registered or never takes its first IPI and prints `DtvCPU: N of M CPUs running`; `dtv_psci_conduit_get()` reads `/psci` once, atomically flagged, because the per-CPU instances start in any order (`m27-mu-42`, `m27-mu-43`). With `tools.qemuboot --dtb-cpus 4` the four cores run (`m27-mu-45`, `m27-mu-46`); WindowServer's render then stalls (Q183). The card route boots `cpus=1` and never reaches `startAll()`. |
| 0162 | iokit: DtvPCIe, read-only BCM2712 PCIe2 and RP1 discovery | `iokit/Kernel/arm/DtvPCIe.cpp`, `dtv_pcie_brcm.c/.h`, `dtv_pcie_rp1.h` (new): a service on `IOResources`, off unless the ADT carries a `brcm,bcm2712-pcie` node; checks `PCIE_MISC_PCIE_STATUS` (DL_ACTIVE, PHYLINKUP) before any downstream access, decodes the firmware's outbound and inbound windows and the RC 0:00.0 header, sets the RC bus register 0x18 only when the firmware left it 0/0/0, reads RP1 1:00.0 (1de4:0001) config space, BARs and the MSI-X capability through `EXT_CFG_INDEX/DATA` with zero writes to RP1, translates BAR1 through outbound window 0, maps one page of RP1 SYSINFO, reads `chip_id` 0x20001927 and publishes `dtv_pcie_get_rp1_info()` for the drivers behind RP1. Personality in `iokit/KernelConfigTables.cpp`, sources in `iokit/conf/files.arm64`. Also repairs the tvOS (embedded) build at `5478bd0`, which no longer compiled: `bsd/kern/amfi_static.c'ss `amfi_static_sandbox_syscall()` left its `arg` unused without `DARWIN_TV_KEXT_ABI_MACOSX` (`-Werror,-Wunused-parameter`, since `7f79387`); the parameter is now `__unused` | Ported from DarwinTV patch 0104 (G3a) |
| 0163 | iokit: DtvXHCI, an xHCI host of ours that enumerates the device on the root port | `iokit/Kernel/arm/DtvXHCI.cpp`, `dtv_xhci.c/.h`, `dtv_pcie_ecam.c/.h` (new): the controller-agnostic xHCI core (reset and start, DCBAA and scratchpads, command and event rings, port reset, Enable Slot, Address Device, device and configuration descriptors, `dtv_xhci_poll()`) and the glue on the QEMU `pci-host-ecam-generic` node, whose four u64 properties `ecam-base`, `ecam-size`, `mem32-base`, `mem32-size` keep the schema `tools/adt` writes; the core enumerates the first connected root port (`dtv_xhci_attach_device()`), logs it and gives the slot back, logging a HID device as not driven. **The keyboard feed of DarwinTV 0102/0103 is not ported:** no `hid/` include, no `dtv_hid_keyboard_event`, no `ops->key`; the boot-report machinery is gone, `dtv_xhci_parse_config()` walks the configuration descriptor instead | Ported from DarwinTV patch 0103, keyboard feed dropped |
| 0164 | iokit: DtvXHCI, the RP1 DWC3 xHCI hosts on the Pi 5 | `dtv_dwc3.c/.h` (new): read-only DWC3 global register probe and host-mode quirk setup matching the Pi 5's `rp1.dtsi`; `dtv_xhci_noop()` (one No Op Command TRB) proves bidirectional DMA; `DtvXHCI.cpp` selects RP1 when a `brcm,bcm2712-pcie` node is present, waits for DtvPCIe (0162), maps RP1 USBHOST0 (+0x200000) and USBHOST1 (+0x300000) through BAR1, probes read-only first (`dtvxhci_probe=1`), configures DWC3 host mode, starts both controllers and verifies a NO OP on each, translating DMA addresses through the inbound window with `dtv_pcie_brcm_cpu_to_pcie_dma()`. The QEMU ECAM path of 0163 is unchanged | Ported from DarwinTV patch 0105 (G3d), keyboard feed dropped |
| 0165 | iokit, pexpert: the RP1 mip0 MSI-X interrupt controller for the USB hosts | `pexpert/arm/pe_gicv2.c`, `gicv2.h`: `pe_gicv2_configure_spi()` (an SPI by number, edge, priority, boot CPU, pending cleared) for the mip0 SPIs 128..188; `dtv_rp1_irq.c/.h` (new): the freestanding mip0 + RP1 PCIE_APBS + BAR0 MSI-X table controller (probe, init, enable/disable/ack_vec, register/rearm/count); `dtv_pcie_brcm.c/.h`: guarded `cfg_wr32`, the inbound BAR size encoder and `set_inbound_win` (in[bar3]), `disable_internal_msi`; `DtvPCIe.cpp`: read-only mip0/APBS/RC-MSI snapshot (`dtvrp1_irq_probe=1`, `dtvrp1_irq=0` keeps polling), in[bar3] programming, GICv2 dispatch; `dtv_xhci.c/.h`, `DtvXHCI.cpp`: IMOD cleared when irq=true, RP1 vectors 31/36 -> GIC INTID 191/196, the thread sleeps on `assert_wait_deadline` when every controller has its vector; on xnu-12377 `pe_gicv2_configure_spi()` drops DarwinTV's `gicv3_taken` guard, which this tree's `pe_gicv2.c` does not have. **The DtvEthernet hunks of DarwinTV 0106/0107 are not ported** | Ported from DarwinTV patch 0107 (G3b), Ethernet dropped |
| 0166 | iokit, bsd: USB mass storage (BOT/SCSI) over the xHCI core | `dtv_xhci.c/.h`: a second slot with its own output context and EP0 ring, bulk IN/OUT rings (X/4.8.3, 6.2.3), chained Normal TRBs cut at 32 KiB / 64 KiB with TD Size, `dtv_xhci_bulk_xfer()`, Reset Endpoint + Set TR Dequeue Pointer, control transfers on either slot with STALL answered by an EP0 reset, `dtv_xhci_attach_msd()` (scan, SuperSpeed Endpoint Companion descriptors, configure bulk endpoints), `dtv_xhci_find_msd()` (class 0x08, subclass 0x06, protocol 0x50); `dtv_usb_msd.c/.h` (new): CBW/CSW (BOT 5.1, 5.2), STALL recovery (BOT 6.7.2), BOT reset on phase error, INQUIRY, TEST UNIT READY with REQUEST SENSE, READ CAPACITY (10)/(16), READ (10)/(16) -- read-only, no WRITE CDB; `DtvXHCI.cpp`: binds the first disk, its DMA buffers, a mutex per controller, the C entry points `dtv_xhci_usb_disk_wait/ready/read()`; `bsd/dev/dtv_usb_disk.c` (new): the host `usb-msd` of `bsd/dev/dtv_disk.c`, chosen by `dtvdisk=usb`, with the `usbrate=<MiB>` bench. Under `DARWIN_TV_KEXT_ABI_MACOSX` the host is not in `dtv_disk_hosts[]`: on the macOS route the kext of 0170 owns the disk | Ported from DarwinTV patch 0110 (G3g), keyboard path dropped, bsd hookup guarded on the macOS route |
| 0167 | bsd: dtv_disk says what the reads of its host cost, every thirty seconds | `bsd/dev/dtv_disk.c`: every read asked of the host is timed with the machine clock and counted, with the longest; the calls of the strategy and of the host are counted by size in eight classes (<=4 ... <=256 KiB, more); with `dtv_cow=1` the report that wakes every thirty seconds prints the counts and the two histograms | Ported from DarwinTV patch 0111 (L35) |
| 0168 | iokit: DtvXHCI waits for a transfer on the clock, not on a timer | `iokit/Kernel/arm/DtvXHCI.cpp`: a delay under a millisecond spins on `mach_absolute_time()` until its deadline; a millisecond and more still sleeps. `IODelay()` blocks on this kernel (`ml_delay_should_spin()` answers no while `cpu_idle_latency` is 0), so each 10 us poll of a transfer waited for a timer interrupt | Ported from DarwinTV patch 0112 (L35) |
| 0169 | iokit: the xHCI core resets a USB2 port before it addresses a device again | `dtv_xhci.c`: `take_port_from()` resets a USB2 port at every call, enabled or not -- a device stays addressed once a probe has addressed it, and only a port reset brings it back to the default state where Address Device reaches it (X/4.3.3); a USB3 port still enables itself | Ported from DarwinTV patch 0113 (G3d) |
| 0170 | iokit, config: a kernel C API so a kext can use the USB disk as a block device | `iokit/Kernel/arm/DtvXHCI.cpp` under `DARWIN_TV_KEXT_ABI_MACOSX`, exported through `config/Private.arm64.darwintv.exports`: `dtv_usb_disk_count()`, `dtv_usb_disk_geometry(unit, &block_count, &block_size, vendor_product, len)`, `dtv_usb_disk_rw(unit, is_write, lba, nblocks, kbuf)` (synchronous, kernel VA, serialized on the controller's mutex, lba in native blocks) and `dtv_usb_disk_flush(unit)` (SCSI SYNCHRONIZE CACHE); when unit 0 becomes ready the kernel calls `IOService::publishResource("DtvUSBDisk")` so a kext matching IOResources with `IOResourceMatch=DtvUSBDisk` starts. `dtv_usb_msd.c/.h` gains the write path behind the same guard: `bot_command_dir()` with a Data-Out stage, WRITE(10)/(16), `dtv_usb_msd_write512()`, `dtv_usb_msd_flush()`. The default (tvOS) build is unchanged | Ours, on the ported stack of 0162-0169 |
| 0171 | iokit, config: USB HID devices over the xHCI core, and a kernel C API so a kext can feed them to IOHIDFamily | `iokit/Kernel/arm/dtv_xhci.c/.h` and `DtvXHCI.cpp` under `DARWIN_TV_KEXT_ABI_MACOSX`: a HID interface bound on its interrupt IN endpoint (own ring and endpoint context, report descriptor read with GET_DESCRIPTOR(0x22)), several devices addressed at once, no port reset on a port a HID device holds, a report FIFO per unit; resource `DtvUSBHID` and `dtv_usb_hid_units()`, `dtv_usb_hid_info()`, `dtv_usb_hid_descriptor()`, `dtv_usb_hid_register()`, `dtv_usb_hid_unregister()` exported through `config/Private.arm64.darwintv.exports` for the kext class `DtvUSBHID` | Ours, after DarwinTV's keyboard feed (`hid/dtv_hid.h`), on the stack of 0162-0170 |
| 0172 | security: under `dtv_permissive`, the Quarantine stand-in answers the responsibility calls 180 and 182 with the process itself (ADR 0019) | `security/mac_dtv_quarantine.c` (macOS variant): call 182 (`responsibility_get_responsible_audit_token_for_audit_token`, tccd) reads libquarantine's 0xc8-byte block and copies out the process's own audit token; call 180 (`responsibility_get_pid_responsible_for_pid`, WindowServer) answers the pid itself; any other shape keeps `ENOPOLICY`; kernel line `dtv: Quarantine (responsibility answered self) permissive (ADR 0019)` | Ours, extends 0115; security-debt row of the Quarantine stand-in |
| 0173 | iokit: DtvV3D on the macOS route: a faulted job is waited for, the GPU is reset after a job it did not finish, each MMU violation is placed in a BO, Apple IOSurface imports are refused cleanly | `iokit/Kernel/arm/dtv_v3d_hw.c/.h`, `DtvV3D.cpp` under `DARWIN_TV_KEXT_ABI_MACOSX`: a faulted job waited for at most 500 ms more; `dtv_v3d_hw_reset()` (SMS reset, L2T bounds, MMU and interrupt masks programmed again) after a job the GPU did not finish; each violation logged as in a BO, in one of the last 64 freed BOs, or in no mapping; `importSurface` answers `kIOReturnUnsupported` for Apple's IOSurfaces | Ours, on 0069/0076-0078; seen on the Pi 5 (`m27-desk-6`) |
| 0174 | iokit: DtvV3D on the macOS route: compute shader dispatches (CSD) behind the boot argument `dtvgpu_csd=1` | `iokit/Kernel/arm/dtv_v3d_hw.c/.h`, `DtvV3D.cpp`, `dtv_v3d_drm.h` under `DARWIN_TV_KEXT_ABI_MACOSX`, `dtv_v3d_abi.h` (selector 9, `DTV_V3D_SEL_SUBMIT_CSD`): `dtv_v3d_hw_submit_csd()` in Linux's order (caches invalidated, `QUEUED_CFG1..6`, `CFG7` = 0, `CFG0` starts the job, wait for `CSD_DONE`, TMU write combiner and L2T cleaned), as Cam396/ProjectMalum's `submit_csd_locked()` (MIT); faults handled as 0173; `SUPPORTS_CSD` answers 1 only under `dtvgpu_csd=1`; `HUB_IDENT3.IPREV` logged (Pi 5: 10, so `cfg[4]` is the exact batch count) | Ours, on 0173; not yet seen on the Pi 5 (WIP export of the clone's diff) |
| 0175 | iokit: an IPI may be sent by a core that has not registered yet (SMP start) | `iokit/Kernel/IOCPU.cpp` under `DARWIN_TV_KEXT_ABI_MACOSX`: `PE_cpu_signal()`, `PE_cpu_signal_deferred()` and `PE_cpu_signal_cancel()` use the target's `IOCPU` when the sender's is still NULL. A core is booted when its `DtvCPU` instance registers, the instances register in any order, and the boot CPU's scheduler could signal a running secondary before its own registration: a data abort in `cpu_signal_internal()`, 83 to 85 s after power-on, in 2 of 8 boots on the Pi 5 | Ours, on 0081's `DtvCPU`; ten boots of ten on the Pi 5 with it (`m27-desk-14`) |
| 0176 | iokit: 8 MiB of binner overflow memory for DtvV3D (macOS route) | `iokit/Kernel/arm/dtv_v3d_hw.h`: `DTV_V3D_OVERFLOW_COUNT` is 32 under `DARWIN_TV_KEXT_ABI_MACOSX` (4 elsewhere), BOs of 256 KiB allocated at start. Since Mesa patch 0015 a job holds all the draws of one target, and its tile lists with them: 200 draws that each cover a 1920x1080 target are some 2 MB, and a job past the pool is lost | Ours, on 0069's DtvV3D |
| 0177 | iokit: every HID interface of a composite USB device (macOS route) | `iokit/Kernel/arm/dtv_xhci.c/.h` under `DARWIN_TV_KEXT_ABI_MACOSX` (comments only in `DtvXHCI.cpp`): `dtv_xhci_find_hid_next()` walks the configuration descriptor, the first HID interface owns the device's slot and the ones after it share it, each with a ring and a unit number of its own. The core bound the first interface only, and the mouse of a wireless receiver is the second | Ours, on 0171; `tests/xhci_hid_host.c` over a fake controller |
| 0178 | iokit, config: what the kernel gives our kext of the Pi 5 (macOS route) | `iokit/Kernel/arm/DtvPlatform.cpp` and `dtv_fw_mbox.c/.h` (new), `DtvV3D.cpp`, `dtv_v3d_hw.c/.h` (one mutex for the property mailbox), `config/Private.arm64.darwintv.exports`, under `DARWIN_TV_KEXT_ABI_MACOSX`: the kernel's side of `kexts/DtvGraphics/DtvPlatform.h` (register maps, RP1 and its interrupts, BCM2712's interrupts, firmware property calls, blobs of `/chosen`). ENODEV without a `brcm,bcm2712-pcie` node | Ours, on 0069, 0162 and 0165; the mailbox's sequence checked against Project Malum's `mbox_protocol.hpp` (MIT); `tests/fw_mbox_host.c`; on the Pi 5 in `m27-hw-1` |
| 0179 | iokit: the real-time clock of the Pi 5's PMIC, `dtvrtc=1` (macOS route) | `iokit/Kernel/arm/dtv_rtc.c/.h` (new), `IOPlatformExpert.cpp` (`PEGetUTCTimeOfDay()`, `PESetUTCTimeOfDay()`), `IOStartIOKit.cpp`, under `DARWIN_TV_KEXT_ABI_MACOSX`, off by default: the calendar starts from RTC_TIME when it is not before the payload's time nor ten years after it; the system's time is written back at most once a minute. No other register can be written | Ours, on 0118 and 0178, after Project Malum's `rtc_bcm2712.cpp` and `rtc_policy.hpp` (MIT, its write limiter from Pectin); `tests/rtc_host.c`; read on the Pi 5 in `m27-hw-1` (78 s since power-on, no battery) |
| 0180 | pexpert: a device tree search keeps its own position (SMP) | `pexpert/gen/device_tree.c`: `SecureDTFindEntry()` kept its position in a file-scope variable; two drivers that looked their nodes up on two cores walked out of the tree (panic 84 s into `m27-hw-2s`, `logs/uart_20261219-161413.log`) or missed a node. The position is the caller's now. `tests/test_dt_search.py` searches one tree from eight threads under ThreadSanitizer: Apple's code panics there at once | Ours; a fault of Apple's code that Apple's callers do not meet |
| 0181 | iokit: the GPU copies each frame to the console by the TFU, `dtvfbgpu=1` (macOS route) | `iokit/Kernel/arm/dtv_v3d_hw.c/.h` (`dtv_v3d_hw_tfu_present`, `dtv_v3d_hw_present_source`, `dtv_v3d_hw_present_blit`, a table of four sources in `struct dtv_v3d_hw`), `DtvV3D.cpp` (`DtvV3D::present()`, `dtv_v3d_present()`: the boot argument `dtvfbgpu`, a lock of the presents, the source's rows cleaned by `clean_dcache64`), `dtv_v3d_kernel.h`, `config/Private.arm64.darwintv.exports` (`_dtv_v3d_present`), under `DARWIN_TV_KEXT_ABI_MACOSX`, off by default: a BGRA frame of the console's size is copied by the GPU's Texture Formatting Unit instead of the processor's `memcpy` (10 ms a frame on the board). A source stays wired while it is in the table. A job the TFU does not finish is stopped by its own reset; the GPU is reset only if that fails | Ours, on 0069, 0162, 0173 and 0178; the job's registers, their order and its ICFG after Project Malum's `v3d71_hw.cpp:966-1000, 1670-1676` and `v3d_display_mapping.hpp` (MIT; the job record of Pectin, MIT, ported with permission); `tests/dtv_v3d_host.c` (the blit through the fake's page table, a cache model that reads only what was cleaned); not run on the Pi 5 yet |
| 0182 | iokit, config: an NVMe controller for our kext, on QEMU and on PCIe 1 (macOS route) | `iokit/Kernel/arm/DtvNVMePCI.cpp`, `dtv_nvme_pci.c/.h` (new), `iokit/conf/files.arm64`, `config/Private.arm64.darwintv.exports` (`_dtv_platform_nvme`, `_dtv_platform_nvme_off`), under `DARWIN_TV_KEXT_ABI_MACOSX`: the first NVMe controller's registers and what a bus master adds to an address of RAM, on QEMU's ECAM host (its BAR at the top of the window) and on the Pi 5's external connector, brought up from reset as Project Malum does (MIT, commit `95b707d`). PCIe 2, with RP1 and the system's disk, is read once and never written. The second call cuts the controller's bus mastering. `tests/test_nvme.py` runs both root complexes over a strict fake; used under QEMU (`m27-nvme-01`), not on the board | Ours and Malum's sequence |
| 0183 | iokit: the GPU's frame copy wires its source itself (macOS route) | `iokit/Kernel/arm/DtvV3D.cpp` (`DtvV3D::present()`), a comment of `dtv_v3d_kernel.h`: the caller holds its surface with `IOSurface::prepare()`, which does not wire the descriptor; the first frame of `dtvfbgpu=1` on the board panicked ("IOGMD: not wired for the IODMACommand", `m27-hw-8`, `logs/uart_20261219-174245.log`) | Ours, corrects 0181 |
| 0184 | config: `/dev/fd`, `/dev/stdin`, `/dev/stdout` and `/dev/stderr` (macOS route) | `config/MASTER.arm64.bcm2712`: the option `fdesc`, which `config/MASTER.arm64.MacOSX` has in every configuration, in the macOS kext ABI variant. Without it `ioreg -a` says "can't open file" | Ours; Apple's option |
| 0185 | arm64: an unhandled bus error says where it happened (macOS route) | `osfmk/arm64/sleh.c`: `arm64_implementation_specific_error()` panicked with its name alone; it gives the syndrome, the address, the program counter and the thread | Ours |
| 0186 | iokit: PCIe 2's window reaches the register that is read in it (macOS route) | `iokit/Kernel/arm/dtv_nvme_pci.h`, `dtv_nvme_pci.c`: PCIe 2 was mapped for 0x1000 bytes and its status read at 0x4068; `dtvnvme=1` panicked the board at once (`m27-hw-10`, `logs/uart_20261219-182115.log`). 0x10000 bytes, as Malum's, and the four windows are checked against their registers when the kernel is built | Ours, corrects 0182 |
| 0187 | arm64: FJCVTZS is emulated at EL0 (macOS route) | `osfmk/arm64/dtv_jscvt.h` (new, integers only), `sleh.c`: JavaScriptCore runs `fjcvtzs` (FEAT_JSCVT, Armv8.3) with no feature check and the Cortex-A76 does not have it; `osascript -l JavaScript` died on it (`m27-hw-14`) and runs with the patch (`m27-hw-15`). Class `jscvt` of `dtvtrap=1`. `tests/test_jscvt.py` compares it with the instruction of the Mac that runs the tests, ten million doubles | Ours |
| 0188 | iokit: `dtv_platform_spi_irq()` takes every SPI of the GIC-400 (macOS route) | `iokit/Kernel/arm/DtvPlatform.cpp`: a table of 256 entries refused SPI 274, the Wi-Fi chip's host; 480, the most a GIC-400 has | Ours, corrects 0178 |
| 0189 | iokit: the GPU imports an IOSurface, `dtvgpu_import=1` (macOS route) | `iokit/Kernel/arm/DtvV3D.cpp` (`importAppleSurface`, `flushAppleImports`), `dtv_v3d_hw.c/.h` (when the processor's lines are cleaned, the bounds of a surface), `dtv_v3d_kernel.h` (`dtv_v3d_register_surface_ops()`), `config/Private.arm64.darwintv.exports`: a kext looks the surface up for the calling task (`kexts/DtvGraphics/DtvSurfaceOps.cpp`) and the GPU draws into it, where the plug-in copied each frame | Ours, the device logic after Project Malum (MIT) |
| 0190 | iokit: the GPU driver takes 8,192 BOs (macOS route) | `iokit/Kernel/arm/DtvV3D.cpp`, `dtv_v3d_hw.h`: the BO table had 1,024 slots for all the clients together, the desktop alone held 824 (`m27-hw-35`), and a refusal was not logged. `DTV_V3D_MAX_BOS` is 8,192 and the free list of GPU addresses takes its size from it; the lowest free handle is kept and the close of a connection reads the table once; a refusal is logged, and the count at 1,024 and at each doubling | Ours; the number is Project Malum's |
| 0191 | security: the rootless check of a path that names nothing answers instead of failing (macOS route) | `security/mac_dtv_rootless.c`: macOS lets the call succeed and writes the lookup's error where 1 means trusted (measured on 27.0.1: 2, 20, 63); ours failed, and `gpu_bundle_is_path_trusted()`, which looks in the shared cache after "not trusted", gave up. OpenGL's software renderer is in the cache alone: no program had any OpenGL (`kCGLBadCodeModule`). `EPERM`, whose value is 1, is answered 0. `tests/test_rootless.py` | Ours |
| 0192 | bsd: `dasd`'s lookup of the charging predictor is refused, as its own profile refuses it (macOS route) | `bsd/kern/amfi_static.c` (`dtv_sb_lookup_answer`): on mains power `dasd` asks `com.apple.OSIntelligence.charging`, which `ospredictiond` declares and never opens on macOS; on a Mac `com.apple.dasd.sb` refuses the lookup at once, here the question waited for ever and the scheduler of background work with it. Refuses, never grants; `dtvsblookup=0` turns it off. `tests/test_sblookup.py` | Ours |
| 0193 | pexpert: the BCM2712 has uncached normal memory (macOS route) | `pexpert/pexpert/arm64/BCM2712.h`: `HAS_UCNORMAL_MEM`, which the Cortex-A76 has. Without it the real time mapping of DRAM (`kIOMapRealTimeCache`, the images of a `CAMetalLayer`) was Device memory, where an unaligned access faults: Chess died in `memmove()` | Ours |
| 0194 | bsd: a process is told the container it gave with its profile (macOS route) | `bsd/kern/amfi_static.c` (`dtv_sb_container_set`, `dtv_sb_container_get`): `libsystem_secinit` gives the kernel the profile and the container of a sandboxed process (Sandbox call 0); PlugInKit asks for the container (call 4) and raises an exception when there is none, so every app extension died at its first message. The path is remembered for the process that gives it, told to it, to the same user and to root. Nothing is confined, nothing granted; `dtvsbcontainer=0` turns it off. `tests/test_sbcontainer.py` | Ours |
| 0195 | osfmk: the macOS variant gives its processes a 47-bit address space, T0SZ and T1SZ 17 (M27) | `pexpert/pexpert/arm64/BCM2712.h`: the macOS variant undefines `__ARM64_PMAP_SUBPAGE_L1__`, as `VMAPPLE.h` does, so T0SZ and T1SZ are 17 and the user pmaps have a full L1 table; `osfmk/mach/arm/vm_param.h`: `MACH_VM_MAX_ADDRESS_RAW` is macOS's `0x00007FFFFE000000`. WebKit's Gigacage needed more than the 32 GiB a 39-bit space left. A 47-bit user space with a 39-bit kernel (T1SZ 25) hangs at once: this pmap walks both with the same attributes (`m27-mu-71`). `m27-mu-72` (QEMU), `m27-hw-67` (the board) | Ours |
| 0196 | arm64: FRINT32Z, FRINT32X, FRINT64Z and FRINT64X are emulated at EL0 (macOS route) | `osfmk/arm64/dtv_frintts.h` (the four scalar forms, single and double, in integer arithmetic) and `osfmk/arm64/sleh.c` (`dtv_emulate_frintts_at_el0`, counted as `frintts` by `dtvtrap=1`): JavaScriptCore's JIT emits FRINT32Z with no feature check, and the Cortex-A76 lacks FEAT_FRINTTS (Armv8.5); the web content process died of SIGILL on `0x1e684001`. Modelled on 0187 (FJCVTZS). `tests/test_frintts.py` compares the header with the Mac's own instructions | Ours |
| 0197 | arm64: a PAC word that traps in JIT code is rewritten in place, once (dtvpacjit=1, macOS route) | `osfmk/arm64/sleh.c` (`dtv_pacjit_heal`): after the EL0 emulation of a PAC word, when the PC's map entry is `used_for_jit`, the word `dtv_pac_rewrite()` gives (the pager's one-for-one table) is written through the physical aperture with a compare-and-swap, then the line is cleaned and the instruction cache invalidated. JavaScriptCore's JIT code is never paged in, so the pager of 0143 never sees it; each signed call and return of it trapped. File-backed text is never written. Off by default. `m27-hw-73` | Ours |
| 0198 | iokit: the time of each GPU job of one named program, bin and render (dtvgpu_jobtime=NAME, macOS route) | `iokit/Kernel/arm/dtv_v3d_hw.c/.h` (`last_bin_us`, `last_render_us`, written on every CL job: start to FLDONE, FLDONE to FRDONE), `DtvV3D.cpp` (`dtvgpu_jobtime=NAME`, `dtvgpu_jobtime_n=N`, default 2000: one line per job of that process, with its list sizes, BO count, binner overflow and return code). A diagnostic, off without the boot-arg. On the board (`m27-hw-86`) Chess's main pass renders in 12.0 ms. |
| 0199 | iokit: a firmware property call with the request's own size (dtv_platform_fw_property_req) | `iokit/Kernel/arm/dtv_fw_mbox.c/.h` (`dtv_fw_mbox_property_req`: the tag's request-size word is the caller's, at most the buffer), `DtvPlatform.cpp` and `config/Private.arm64.darwintv.exports` (`dtv_platform_fw_property_req`, exported to our kext). The firmware refused GET_EDID_BLOCK with the whole buffer announced as the request (status 0x80000001, `m27-hw-91`); on the board the per-display tag answers with an 8-byte request (`DtvEdid`, `m27-hw-92`). Test: `tests/fw_mbox_host.c` (`test_request_size`). |
| 0200 | arm64: FJCVTZS handled in the EL0 synchronous vector itself (dtvjscvt_fast=1, macOS route) | `osfmk/arm64/locore.s` (the top of `el0_synchronous_vector_64_long`: EC 0, not single-stepping, the word read after `at s1e1r` with PAN cleared, D<n> and W<d> through jump tables, NZCV, FPSR, ELR, ERET), `osfmk/arm64/dtv_jscvt_fast.h` (the conversion with general registers only), `sleh.c` (`dtvjscvt_fast` read at the first FJCVTZS, the fast count added to `dtvtrap=1`'s column). After Project Malum `f4919d3` (MIT), which does it in its kernel's vector. Tests: `tests/test_jscvt.py` (the macro against Apple hardware, 10.2 million cases, FZ off and on); `tools/bench/jscvt-probe`. On the board (`m27-hw-92`): 2,000,058 of 2,000,058 right, 117 ns each instead of about 230; JavaScript's integer test 6,806 → 3,357 ms. |
| 0201 | iokit: the GPU keeps BO handles and memory for the window server (dtvgpu_reserve=N, dtvgpu_mem=M, macOS route) | `iokit/Kernel/arm/dtv_v3d_quota.h` (the decision, pure C), `DtvV3D.cpp`: the last N of the 8,190 buffer-object handles are given to WindowServer only (effective uid 88 and its name), the other programs together hold at most M MiB and one of them at most 3/4 of it, and no BO is made when less than 192 MiB would stay free. WindowServer aborts when Metal refuses it an object: one greedy program ended the session. Off by default. Tests: `tests/test_dtv_v3d_quota.py`; `tools/gpu/hog` on the board (`m27-hw-114`): five attacks refused, every handle given back, the same WindowServer. |
| 0202 | iokit: the GPU's counters and its clients in the registry (DtvGpu*, macOS route) | `DtvV3D.cpp`: properties `DtvGpuHandles`, `Bytes`, `Jobs`, `CsdJobs`, `Timeouts`, `Violations`, `Resets`, `Refused` and `DtvGpuClients` (name, pid, handles, bytes), made when they are read (`ioreg -r -c DtvV3D -d 1 -w 0`). What the endurance run reads. |
| 0203 | iokit: where the time of a GPU job goes (dtvgpu_prof=1, macOS route) | `dtv_v3d_hw.c/.h`, `DtvV3D.cpp`: a line per 1,000 jobs or 5 s and program with the mean time of each part of a submission (between jobs, locks, caches, bin, render, wake-ups). A diagnostic, off without the boot argument. |
| 0204 | iokit: the decisions of a job queue for the GPU, as a pure C core (macOS route) | `dtv_v3d_queue.c/.h`: first in first out for a connection, connections in turn, a job waits for the earlier ones that name the same imported surface, a freed BO is given back when no unfinished job may use it, an error is told once. No lock, no allocation. Tests: `tests/test_dtv_v3d_queue.py` (a model compared over a million steps, seven mutations caught). |
| 0205 | iokit: the GPU's jobs are queued and run by a thread of the kernel (dtvgpu_queue=1, macOS route) | `DtvV3DQueue.cpp/.h`, `DtvV3D.cpp`, `dtv_v3d_abi.h` (selectors 10 to 12: SUBMIT_CL_QUEUED, SUBMIT_CSD_QUEUED, WAIT_SEQ), `dtv_v3d_wait_surface()` for the framebuffer: a program goes on while the GPU works; MMU flushes wait for the end of the running job; a present waits for the jobs that draw its surface. Off by default: without the argument the submissions run as before. Tests: `tests/test_dtv_v3d_queue.py` (threads under TSan and ASan), `tests/test_dtv_v3d_driver.py`. |
| 0206 | iokit: what a second review of the GPU's queue, limits and profile found (macOS route) | `DtvV3D.cpp`, `dtv_v3d_hw.c`, `dtv_v3d_quota.h`: bytes of BOs being made count against the free memory, a surface named twice is flushed once, bad arguments are refused before the limits, a rejected job is not blamed for the violation of the one before it. |
| 0207 | osfmk: dtvquiet=1, fewer debug lines in the daily boot (macOS route) | `osfmk/kern/dtv_quiet.c/.h`, `DtvKeyStore.cpp`, `mac_dtv_quarantine.c`, `vm_unix.c`: of the lines printed at each call, the first 8, then totals at powers of two; an error with a new selector and result is always printed. Panics, GPU faults and refusals are untouched. Our kexts read the same argument (Wi-Fi scans, swaps). Test: `tests/test_dtv_quiet.py`. |
| 0208 | iokit: no page leaves the GPU's queue before the MMU forgets it, and what two reviews found (macOS route) | `DtvV3D.cpp` (`gpuReady()`: the pending flush or reset under the same hold of `fJobLock` as the job; `giveBack()`: unmap up to 64 BOs, flush once, then release, without a lock), `DtvV3DQueue.cpp` (the worker looks for freed BOs again before it sleeps; a wait on a closed connection answers aborted), `dtv_v3d_hw.c` (a present's source is forgotten by the MMU before it is released), `dtv_v3d_queue.c`. `dtvgpu_queue=1` with `dtvfbgpu=2` leaves the queue off and says so. Tests: `tests/test_dtv_v3d_queue.py`, `tests/test_dtv_v3d_driver.py`, each new one failing without the patch. |
| 0209 | iokit: a USB disk command that gets no answer is recovered and tried again (macOS route) | `dtv_xhci.c` (the BOT reset stops or resets each bulk endpoint by its state, then restarts both with one Configure Endpoint, Drop and Add), `dtv_usb_msd.c/.h` (a read, a write or a flush that fails in transport is tried four times in all, within 30 s; no command before a reset has succeeded; one line a retry), `DtvXHCI.cpp` (the clock it needs). An xHCI command without an answer is aborted and the command ring restarted. Seen on the Pi 5: one read without its status for 5 s, then a babble on the old transfer still on the ring. A reset is begun only when 9 s of the 30 are left, its worst case; otherwise it is owed, and the request ends at most 5 s past its deadline. A late event on EP0 no longer ends the request that follows (these two are in the kernel w62, built, not run on the board; `m27-hw-122` runs w61, without them). Tests: `tests/test_xhci_msd.py`. |
| 0210 | iokit: the GPU's queue wakes only who is served, when asked (dtvgpu_quick=N, macOS route) | `dtv_v3d_hw.c/.h` (value 1: the clean of the caches that ends a job is looked at every microsecond for the first 20 looks, then every 10 us as before, the timeout unchanged), `DtvV3DQueue.cpp/.h` (value 2: each sleeper has a node on one list and sleeps on it; the end of a job wakes those whose wait has ended and no other), `dtv_v3d_queue.c/.h` (`dtv_v3d_queue_place_due()`: a submitter that waits for a place is woken for 16 at once, and for every place once it was left asleep with one for 16 looks), `DtvV3D.cpp` (the argument). A job of a few microseconds costs 52 us with the queue, of which 15 in that clean and 29 before the next job (`dtvgpu_prof=1`). Off without the argument: with 0 the same threads wake at the same moments. The `daily` profile asks for 3 since `m27-hw-143`. Tests: `tests/test_dtv_v3d_queue.py` (the model, threads under TSan and ASan with 0 and with 2, each kind of wait woken alone, ten more bugs put in and caught; 5,000 short jobs wake about 350 sleepers instead of 8,000), `tests/test_dtv_v3d.py`. Built in the kernel w63, **not run on the board**. |
| 0211 | kern: Apple's Sandbox and Quarantine start when asked (macOS route) | `dtv_permissive.c` (bits 0x10 and 0x20 of `dtvapplesec=`, ADR 0023: with a bit set, the start of `com.apple.security.sandbox` or `com.apple.security.quarantine` is no longer skipped), `amfi_static.c` and `mac_dtv_quarantine.c` (our stand-in of the same name does not register, and says so in one line; the two sentinel sysctls of the Sandbox are registered by hand, only when the stand-in answers, because Apple's kext brings its own). With the mask at 0, the default, nothing changes. Test: `tests/test_applesec.py`. |
| 0212 | kern, iokit: what Apple's Sandbox profiles expect of a Mac's kernel (macOS route) | `sys_generic.c` (`gethostuuid()` asks the policy nothing, as on a Mac: an iPhone's kernel asks for `hw.uuid`, no macOS profile allows it, and `apsd` died of the refusal), `ipc_service_port.c` (a connection derived from a service port is told to the policy, as on a Mac), `DtvKeyStore.cpp` (the user client's class is `AppleKeyStoreUserClient`, the name the profiles know), `DtvV3D.cpp`, `dtv_v3d_abi.h` (the GPU's client opens on the Metal plug-in's `IOAccelerator` too, type `DTV_V3D_ACCELERATOR_TYPE`: the profiles know `IOAccelerator`, none knows `DtvV3D`). |
| 0213 | config: SIP's own code and csrctl(), as in macOS's kernel (macOS route) | `config/MASTER.arm64.BCM2712` (the macOS variant sets `config_csr` and `config_csr_from_dt`), `kern_csr_nvram.c` (empty then: `kern_csr.c` is compiled as Apple does). System call 483, `csrctl()`, exists: `csrutil status` has an answer, read from `/chosen/asmb/lp-sip0` and `lp-sip1`. |
| 0214 | ipc, kern: a Mac's rules for messages and plug-in hosts (macOS route) | `ipc_policy.c`, `ipc_policy.h`, `ipc_types.h`, `message.h`, `ipc_tt.c`, `task.c`, `task.h`, `thread_act.c`, `kern_exec.c`, `mach_loader.c`, `imgact.h`, `kern_proc.c`, `kern_sysctl.c`, `process_policy.c`: where Apple's source chooses a Mac's rule by `XNU_TARGET_OS_OSX`, the macOS variant now has it too. `MACH64_SEND_ANY` is accepted (macOS's `dyld` sends so: `sample` on a process that calls `dlopen()` had it killed, port guard flavor 3); the policies that follow SIP do; the port of another platform binary and a third party's movable control ports as on a Mac; a host of plug-ins is known as one, and `CS_OPS_CLEAR_LV` works for who has the entitlement (it answered `ENOTSUP`). The embedded configuration is unchanged. |
| 0215 | osfmk: Apple's EndpointSecurity and AppleSystemPolicy start when asked (macOS route) | `dtv_permissive.c`: bits 0x40 and 0x80 of `dtvapplesec=` (ADR 0023). No stand-in of ours answers for them. Test: `tests/test_applesec.py`. |
| 0216 | security: a Mac's list of policies and label slots (macOS route) | `security/_label.h` (seven slots, as on a Mac, for the macOS variant: an iPhone's three or four were all taken when `AppleSystemPolicy` registered), `mac_base.c` (the list of policies is allocated and grows). |
| 0217 | iokit/arm: the NVRAM service is announced, as IODTPlatformExpert does | `BCM2712PlatformExpert.cpp`: `processTopLevel()` calls `publishNVRAM()`, which it had lost, and leaves `/options` out of the nubs. |
| 0218 | config: vnode labels, setuid programs and libraries as on a Mac (macOS route) | `config/MASTER.arm64.BCM2712`, macOS variant: vnode labels made when a policy asks (`CONFIG_MACF_LAZY_VNODE_LABELS`), setuid programs (`config_setuid`, `config_mnt_suid`: every mount was forced to `nosuid`), library validation no more asked of every process (`config_library_validation`). `SECURE_KERNEL` stays. |
| 0219 | vm: a Mac's rules for writable and executable memory (macOS route) | `vm_map_internal.h`, `vm_map.c`, `mach_loader.c`, `kern_exec.c`: memory both writable and executable is refused outside `MAP_JIT`, as on a Mac, and a JIT region may be shared, inherited and copied. The iPhone's rule took WebKit's right to write its JIT away. |
| 0220 | security: the stand-in for AMFI says who signed a program (macOS route) | `amfi_static.c`: the validation category is "platform" for the root volume and the cryptexes, "none" for an ad hoc signature. `secinitd` writes it in each application's container. |
| 0221 | sched: a larger share for background work, when asked (macOS route) | `sched_clutch.c`: `dtvbgwcel=` and `dtvbgwin=` (microseconds) set the deadline and the window of the background bucket. Without them, Apple's values. No gain measured (`m27-hw-132` against `-133`): off. |
| 0222 | vfs, security: a program in the disk's copy of a cryptex is in a cryptex (macOS route) | `kpi_vfs.c`, `amfi_static.c`: `FSIOC_AUTH_FS` answers yes for a regular file below `/System/Volumes/Preboot/Cryptexes` that has the flag `SF_RESTRICTED` (`tools/guest-update/guard-cryptex.sh`). |
| 0223 | iokit/arm: a USB transfer sleeps until its interrupt (macOS route) | `dtv_xhci.{c,h}`, `DtvXHCI.cpp`: three quick looks at the event ring, then a sleep of 2 ms at most; *Event Handler Busy* is taken down again before it. Three interrupts missing in a row: back to polling. `dtvusb_sleep=0` polls from the start. Test: `tests/test_xhci_sleep.py`. |
| 0224 | arm64: the four SHA-512 instructions, emulated for a program (macOS route) | `sleh.c`, `dtv_sha512.h`: `sha512h`, `sha512h2`, `sha512su0`, `sha512su1` at EL0, under `dtvsha3=1`. Apple's libraries ask for the feature and do without. Test: `tests/test_sha512.py`, against a Mac's own instructions. |
| 0225 | security: our Metal driver, for the Sandbox profiles that map Apple's (macOS route) | `security/mac_dtv_gpudriver.c` (new), `mac_file.c`: when the Sandbox policy alone refuses to map a file of `/Library/GPUBundles/DtvMetal.bundle` as code, it is asked again about a file of `/System/Library/Extensions`, and that answer counts. The file must be root's, restricted by SIP and in the trust cache; the other policies' refusals stand. `dtvgpudriver=0` turns it off. Test: `tests/test_gpudriver.py`. |
| 0226 | iokit: the caches of a surface the GPU imports, above the first GiB (macOS route) | `DtvV3D.cpp`, `dtv_v3d_hw.c`: whether a surface's memory is cached is asked with the kernel's page numbers, of 16 KiB; it was asked with the GPU's, of 4 KiB, and no surface with a page above the first quarter of the memory was cleaned before a GPU job or invalidated after it. Test: `tests/dtv_v3d_host.c`. |
| 0227 | iokit: the GPU copies a frame to a buffer of the display's (macOS route) | `DtvV3D.cpp`, `dtv_v3d_kernel.h`, `config/Private.arm64.darwintv.exports`, `dtv_v3d_hw.c/.h`: a buffer of the display's is made known once, for good (`dtv_v3d_present_target`: retained, wired and mapped in the GPU, its place counted in `DTV_V3D_VA_MAX_RANGES`), then named by its index (`dtv_v3d_present_to`). With `DTV_V3D_PRESENT_BESIDE` the copy lets `fJobLock` and the queue's worker go once the source is mapped and the MMU flushed, and keeps `fPresentLock` alone, which `copySurface()` takes too; a job's timeout may reset the GPU during the copy, which `reset_count` tells and which fails it with `EIO`. The copy into the console's frame is as it was. Test: `tests/test_dtv_v3d_driver.py`. |
| 0228 | arm64: register 31 of an emulated LDAPUR or STLUR is the zero register (macOS route) | `sleh.c`: `stlur wzr` stored the stack pointer's bits and `ldapur xzr` wrote SP, for the saved registers have SP at 31; a load narrower than 8 bytes left bytes of the kernel's stack in the upper half of the register. |
| 0229 | arm64: FCMLA, FCADD, FMLAL and unaligned atomics emulated at EL0 with dtvisa= (macOS route) | `dtv_fcma.h`, `dtv_lse2.h`, `dtv_lse2_ops.h` (new), `sleh.c`, `copyio.c`, `machine_routines_asm.s`: what every Mac has and the Cortex-A76 has not. `dtvisa=1`: FEAT_FCMA and FEAT_FHM (libBLAS's `cgemm` died of SIGILL); `dtvisa=2`: an atomic, `LDAR`, `STLR` or `LDAPR` that is not aligned but stays inside 16 aligned bytes (FEAT_LSE2; it was a SIGBUS), and `LDAPUR` and `STLUR` as one access. `dtvisa=3` is both; without it nothing changes. After Project Malum's commits a278061 and e6cd5db (MIT), written again. Tests: `tests/test_fcma.py`, `tests/test_lse2.py`, against a Mac's own instructions, and `tests/guest/isa_guest.c`, to run on the Pi. |
| 0230 | iokit: what the GPU's jobs write in a surface that is shown (macOS route) | `dtv_v3d_damage.h` (new), `DtvV3D.cpp`, `dtv_v3d_abi.h`, `dtv_v3d_kernel.h`: with `dtvfbdamage=1` or `2` a render job says, in an extension of its submit (Mesa patch 0030), what it writes in each imported surface; the kernel adds that up from the moment the job is queued and gives it to the display, which copies those parts of a frame alone (`dtv_v3d_present_part`). A job that says nothing, a compute job, a surface mapped into a program: all of it. Without the argument nothing changes. Tests: `tests/test_dtv_v3d_damage.py`, `tests/test_dtv_v3d_driver.py`. |
| 0231 | iokit: a job is binned while the GPU renders the one before (macOS route) | `dtv_v3d_hw.c`, `dtv_v3d_hw.h`, `dtv_v3d_queue.c`, `dtv_v3d_queue.h`, `DtvV3DQueue.cpp`, `DtvV3DQueue.h`, `DtvV3D.cpp`: with `dtvgpu_overlap=1` (and `dtvgpu_queue=1`) the queue's worker, which waits for a render, gives the binner the next job, as Linux runs a queue for each of the two. The next job only, so the renders keep their order; not one that waits for another (`in_sync_bcl`), shares a surface with it or flushes the caches. The overflow memory is marked with its job, an MMU violation is told to the job its client is of, and a job binned early is binned again after a reset. Without the argument the registers are read and written in the same order as before. Tests: `tests/test_dtv_v3d_overlap.py` (a fake GPU whose binner and renderer run at once, threads under the sanitizers, 15 bugs put in and caught), `tests/test_dtv_v3d_queue.py`, `tests/test_dtv_v3d.py`. |
| 0232 | iokit: the board restarts and goes off when macOS asks for it (macOS route) | `DtvCPU.cpp`: with `dtvpower=1` a restart is PSCI's `SYSTEM_RESET`, with `2` a shutdown is its `SYSTEM_OFF`, `3` both. Without it the last thread spun and the kernel panicked after 30 s ("Halt/Restart Timed Out"). A panic stays on the screen as before. |
| 0233 | iokit: a long compute job runs in slices, and the frames pass between them (macOS route) | `dtv_v3d_hw.c/.h`, `dtv_v3d_queue.c/.h`, `DtvV3DQueue.cpp/.h`, `DtvV3D.cpp`: with `dtvgpu_slice=N` (1 to 100 ms, and `dtvgpu_queue=1`) a compute job of more than 1,024 batches is run one box of its grid at a time, each sized by the time the last one took. Between two the queue has the job again at the head of its connection: the jobs of the others pass, one each in turn; its own next job and what shares a surface with it wait. The 2 s limit is a slice's. Without the argument the registers are read and written in the same order as before. Tests: `tests/test_dtv_v3d*.py`; on the board `tests/guest/grid_guest.m`. |
| 0234 | osfmk: the console's UART has a thread of its own, and nobody waits for it (BCM2712) | `osfmk/console/serial_console.c`: the console ring holds 1 MiB and a thread writes it to the PL011, 28 characters at a time, asleep while the FIFO empties. Before, whoever printed a line wrote up to 1,024 characters out itself, spinning, 89 ms at 115,200 baud. A panic prints the last 32 KiB; a restart or a shutdown lets the ring go out first (`dtv_console_flush()`). `dtvcons=0` is the console as it was, `dtvcons=3` writes the time since the start at the head of each line. |
| 0235 | osfmk/corecrypto: SHA-256 by the core's own instructions (BCM2712) | `osfmk/corecrypto/ccsha256_di.c`, `osfmk/arm64/corecrypto/sha256_compress_arm64.s`: the kernel's own SHA-256, which validates every page of signed code when corecrypto's kext is not loaded, was portable C; it takes XNU's own routine with the SHA-2 instructions when `ID_AA64ISAR0_EL1` says that the core has them. |
| 0236 | iokit: a MiB a command for a SuperSpeed disk, and its data in cached memory (macOS route) | `DtvXHCI.cpp`, `dtv_xhci.c/.h`, `dtv_usb_msd.c`: a SuperSpeed disk is read and written 1 MiB a SCSI command (64 KiB before, and still for older disks), in one TD of at most 16 TRBs; the data buffer is cached, cleaned and invalidated around each transfer. On the board: 179 to 299 MB/s (`m27-hw-231`, `m27-hw-234`). Tests: `tests/test_xhci_msd.py`. |
| 0237 | iokit, bsd, vm: a Raspberry Pi 5 with 8 or 16 GB of memory (macOS route) | `DtvPlatform.cpp` (the mailbox's buffer below 1 GiB for sure), `DtvPCIe.cpp`, `dtv_pcie_brcm.c/.h` (the inbound window covers all the memory), `DtvV3D.cpp`, `dtv_v3d_quota.h` (`dtvgpu_mem=auto`), `unix_startup.c`, `vm_compressor.c`. A 4 GB board keeps its values. `docs/hardware/pi5-8gb.md`; tests: `tests/test_ram8.py`. |
| 0238 | pexpert: a second line of boot arguments, in the device tree (BCM2712) | `pexpert/gen/bootargs.c`: `/chosen/dtv-kernel-args` is looked at when `boot_args.CommandLine` (1,023 bytes) does not have an argument. `tools.bootline render --split` makes the two lines, `tools.payload pack --kernel-args` carries the second. `kern.bootargs` shows the first only. |
| 0239 | iokit: RP1 finds all of the memory, at the address of the board's device tree (BCM2712, macOS route) | `DtvPCIe.cpp`: RC_BAR4 shows the RAM to RP1 at `0x10_0000_0000`, 64 GiB, as `dma-ranges` of `pcie2` asks, and the drivers are given that window in place of the firmware's, which may show it at its own addresses: 2 to 3 GiB were then out of RP1's reach, behind the root port's own window (`docs/facts.md`). `dtvpcie_high=0` keeps the firmware's. On the board: `m27-hw-251`, `m27-hw-253`. |
| 0240 | iokit: the controllers can be left to Apple's USB stack (dtvusb=apple, macOS route) | `DtvUSBHost.cpp`, `dtv_usbhost.h`, `dtv_pci_bridge.c/.h`, `dtv_xhci_handoff.c/.h`, `dtv_dwc3.c/.h`: RP1's two xHCI controllers taken back from the firmware, their four event rings made one interrupt, and shown as functions of a PCI bus to `DtvPCIBridge` of our kext, where Apple's `AppleUSBXHCIPCI` finds them; `DtvDMAWindow.cpp/.h`, `dtv_dma_window.c/.h` and `IODMACommand.cpp`: the bus addresses and the caches of a master that is outside their coherency; `BCM2712PlatformExpert.cpp`: the devices of that stack in the power tree under their providers. Nothing changes without the argument. `docs/hardware/usb-apple-stack.md`; tests: `tests/test_usbhost.py`; on the board `m27-hw-251`. |
| 0241 | osfmk: a kernel stack of 32 KiB under Apple's USB stack (dtvusb=apple, BCM2712) | `osfmk/kern/stack.c`: the stack is doubled with that argument, for a page brought in by a file system goes down through APFS, IOStorage, SCSI, UAS, xHCI and our DMA window on one stack, and ran past its 16 KiB (`m27-hw-251`, `m27-hw-256`); `osfmk/arm64/locore.s`, `sleh.c`: the check of a kernel stack uses the size in use, not the constant. Nothing changes without `dtvusb=apple` or `kernel_stack_pages=`. |
| 0242 | vm: macOS's own swap, as on a Mac, and what it does when it is full (BCM2712, macOS route) | `osfmk/vm/vm_pageout.c`, `vm_compressor.c`, `vm_compressor_backing_store.c/_internal.h`: the macOS variant takes a Mac's rules where the embedded platform swaps only what its freezer froze, 640 MiB at most: the compressor swaps by default (`vm_compressor=32` gives the former behaviour back), files of 1 GiB in `/System/Volumes/VM` (eight on 4 GiB of RAM, five on 8, three above: each takes address space of the compressor's map), a Mac's thresholds, reserve of free pages and share of the file cache; the first file is made ahead. One line mends Apple's `compressor_needs_to_swap()`: with jetsam and swap together, which no Apple platform has, a jump passed over the first value of a variable. `bsd/kern/kern_memorystatus.c`, `_policy.c`: when no file can be added, a Mac's action (`no_paging_space_action()`), once every five seconds at most | Ours, on Apple's code |
| 0243 | iokit: the GPU may read a little past the end of a buffer (BCM2712) | `iokit/Kernel/arm/dtv_v3d_hw.c`: one more page behind each BO in the V3D's page table, the scratch page, to read only; it is cleared again at a reset. The unit that reads uniforms takes one word more than a job uses, the TFU 64 bytes | Found by Jeff Geerling, Pectin's pull request 53 (MIT); the code is ours |
| 0244 | security: a program that is not Apple's may load the libraries beside it (macOS route) | `security/mac_dtv_amfi.c`: call 90 of the stand-in for AMFI's syscalls, dyld's `amfi_check_dyld_policy_self()`, answered as a Mac does (`docs/facts.md`); without an answer dyld refuses `@rpath` and `@executable_path`, and nearly every application that is not Apple's ended there | Ours, measured on an M4 |
| 0245 | config: System V IPC, sendfile, searchfs, union mounts and an encrypted swap, as on a Mac (macOS route) | `config/MASTER.arm64.bcm2712`; `osfmk/arm64/dtv_aesxts.s` and `libkern/crypto/dtv_aesxts.h` (new): AES-XTS by the core's AES instructions, for `xts_start()`, `xts_encrypt()` and `xts_decrypt()` without corecrypto's kext (`tests/test_aesxts.py`, against OpenSSL and the vectors of IEEE 1619) | Ours |
| 0246 | iokit: the GPU sends its frames to the buffers of two displays (BCM2712, macOS route) | `iokit/Kernel/arm/dtv_v3d_kernel.h` and `dtv_v3d_hw.h`: six buffers of the display's are mapped for good instead of three, and the last eight surfaces are kept instead of four, so that two displays do not throw out each other's at every frame | Ours |
| 0247 | libkern: a published service may be put after the others of its class (macOS route) | `libkern/c++/OSMetaClass.cpp` and `config/Private.arm64.darwintv.exports`: `dtv_metaclass_instance_last()`, under the lock of the sets. A program that asks for the services that are there gets the last one first, and WindowServer takes the first display it gets for the main one (`docs/facts.md`) | Ours, seen on the board (`m27-hw-291`, `292`) |
| 0248 | bsd: launchd is given a longer list of the services that may rest (macOS route) | `bsd/kern/dtv_launchd_list.c` (new), called by `load_init_program()`: the bytes of `/chosen/dtv,blob-launchd-list` take the place, in the page cache, of those of launchd's own list of the services that may be disabled under System Integrity Protection. Same length or left out; the file on the System volume is not written. Without the blob nothing happens. The list: `tools/launchdlist.py` | Ours, seen on the board (`m27-hw-297`) |
| 0249 | iokit: a USB disk that went away while in use stays away until the next start (macOS route) | `iokit/Kernel/arm/dtv_usb_disk_use.h` (new, the decision alone), `DtvXHCI.cpp`: once a kext was given the geometry of the disk and the disk leaves its port, count answers 0 and geometry, read, write and flush ENODEV, whatever is plugged later; a request that waited for the mutex meanwhile fails too. Before it, the driver went on under the same name when the disk came back, and APFS wrote a checkpoint that names writes that were lost | Ours, after an accident on the board (`m27-ssd-02`); `tests/test_usb_disk_use.py` |
| 0250 | bsd: seven system calls of macOS 27, and the close-on-fork mark (macOS route) | `syscalls.master`, `sys_pipe.c`, `kern_descrip.c`, `vfs_syscalls.c`, `kern_aio.c`: `pipe2` (148), `dup3` (149), `getumask` (215), `fsctlat` (249), `guarded_ftruncate_np` (352) as on a Mac; `aio_readv` (246) and `aio_writev` (247) answer ENOTSUP. They were `nosys`, that is a SIGSYS. And `fcntl(2)`: `F_GETFD` and `F_SETFD` know `FD_CLOFORK`, and `F_DUPFD_CLOFORK` (115) | The calls after UniXNU's `darwin26-syscalls.patch`, told us by an issue on GitHub; the mark is ours. `tests/guest/new_syscalls_guest.c`, the same answers as a Mac's under QEMU and on the board |
| 0251 | bsd, osfmk: any application may have its work interval (macOS route) | `sys_work_interval.c`, `work_interval.c`: `work_interval_ctl(2)` asks for PRIV_WORK_INTERVAL as the kernel of macOS 27.2.1 does and as `<sys/work_interval.h>` says, not for every type: a CA_CLIENT interval needs no entitlement, and WORK_INTERVAL_FLAG_UNRESTRICTED skips the check for grouped intervals of three types. A program that is not an application gets a CA_CLIENT interval that does nothing, macOS's branch, instead of an error. AppKit asks for one at the first live scroll and aborts the application when it is refused | Ours, read in the kernel of 27.2.1; `tests/guest/work_interval_guest.c`, the same answers as a Mac's under QEMU and on the board |
| 0252 | iokit/arm: what is typed is never in the log (macOS route) | `dtv_xhci.c`: the line of the 1st, 10th, 100th… report of a USB keyboard or mouse gave its first eight bytes, one key now and then, to the kernel's log and the serial port. It gives the number of bytes only | Ours, found in our own logs (`m27-ssd-08`); `tests/test_xhci_hid.py` |
| 0253 | iokit/arm: a USB3 port is reset before its device is addressed again (macOS route) | `dtv_xhci.c`: a device keeps its address when its slot is given back, and a USB3 port was never reset: a disk that the scan for keyboards had met first was never reached again, and macOS had no root device. The ports addressed since their last reset are remembered (`port_addressed`), and reset before the next scan | Ours, found on the board (`m27-ssd-10`): the SSD beside a keyboard on one of the Pi's two USB controllers; `tests/test_xhci_hid.py` |
| 0254 | bsd, osfmk: the frames of a work interval, a guard's mark, and F_RDADVISEV (macOS route) | `sys_work_interval.c`, `work_interval.c`: `work_interval_ctl(2)` has the operations 6, 7 and 8 (start, update and finish of one instance), which the published source answers with ENOTSUP: AppKit's monitor of a scrolling (`com.apple.NSScrollingConcurrentVBLMonitor`) aborts its application when start fails. They steer Apple's performance controller, which this kernel has not: the thread's own interval is checked, and the instance gets its number. `kern_descrip.c`: `F_SETFD` on a guarded descriptor keeps the close-on-fork mark for GUARD_CLOSE only (0250 kept it for any guard); `F_RDADVISEV` (116) is `F_RDADVISE` for up to 64 ranges | Found by willmcginnis in Apple's 27.0.1 kernels (issue 10); ours, after what a Mac answers: `tests/guest/work_interval_guest.c`, `tests/guest/new_syscalls_guest.c` |
| 0255 | iokit/arm, console: a keyboard and a pointer over the serial line, for a test bench (macOS route) | `dtv_serial_hid.h`, `DtvXHCI.cpp`, `serial_general.c`: with `dtvhidserial=1`, off by default, a frame that arrives on the debug UART is not given to the console: it is the report of a virtual boot keyboard or absolute pointer, two units more in the interface that gives the USB HID devices to the kext. A damaged frame does nothing, what is held is let go a second after its last frame, and the log counts the frames and never says them. Whoever holds the UART's wires then types without a password | Ours; `tests/test_serial_hid.py`; the Mac's half is `hil hid` (`hil_tools/hilkit/hid.py`) |
| 0256 | bsd/vfs: ordinary numbers for the file systems of our image (macOS route) | `vfs_conf.c`: `msdosfs` (patch 0034) and `mockfs` (built since 0024) had four letters for a number, 'msdo' and 'mock'. `vfs_init()` makes `vfs.generic.maxtypenum` from the highest one, and `getvfsbyname(3)` asks for every number below it, one sysctl each: 1.8 billion of them, half an hour of a core, for a name that is not there yet. `netbiosd` did it after each Wi-Fi join (`smb_load_library()` asks for `smbfs`), and `mount_msdos` and `diskutil mount` did not come back for a FAT volume. They are 4 and 5 now, below what a kext is given | Ours, found with `sample` on the board; `tests/guest/vfs_names_guest.c` (compared with a Mac), `tests/test_vfs_numbers.py` |
| 0257 | bsd/kern: the guess of a queue's owner, as macOS 27's libdispatch gives it (macOS route) | `event_private.h`, `eventvar.h`, `kern_event.c`: a thread that waits in `dispatch_sync()` tells the kernel who runs the queue; macOS 27 marks a mere guess with a bit of its own (0x200 of a workloop's `fflags`), and the published kernel, of macOS 26.5, does not know it. It took the guess for a wake given in advance and kept it: the next wait of the guessed thread came back at once, before its turn. From two threads of different priorities on, two blocks of a serial queue could run together, a queue could stop for ever, or libdispatch ended the program: `locationd` ended so at 8 starts of 13. A guess is now taken only for a queue with no owner, no servicer and no request for a thread, it leaves no line, and a request takes it off again. macOS 27 also takes one beside a request; there the thread that came was sent back and the waiters stayed for ever, in one run of a dozen on the board | Ours, from what a Mac of macOS 27.0.1 answers and what its kernel does; `tests/guest/wait_owner_guest.c` (compared with a Mac), `tests/guest/lost_request_guest.c` (a Mac fails it, Q196). On the board: `m27-ssd-18` |
| 0258 | osfmk/bank: Apple's programs may take a user's persona, as on a Mac (macOS route) | `bank.c`, `bank_task_is_persona_adoption_allowed()`: on a Mac an Apple program that was started without a persona may adopt one. The rule is under `XNU_TARGET_OS_OSX`, which our embedded build does not define; it names our variant now. Without it `usermanagerd` was refused each time it gave a daemon the user's persona (293 times in three minutes, none right; `cloudd` asked again and again), an extension that a daemon starts under the system's persona found no folder of its application, and the one of Notes for Spotlight ended at each try on a new account | Apple's rule; `tests/test_mac_rules.py` keeps it, `m27-ssd-20` shows it on the board |
| 0259 | bsd: what an ordinary program may do and may not, by a Mac's rules (macOS route) | `kern_time.c`, `in_pcb.c`, `in6_pcb.c`, `process_policy.c`, `kern_memorystatus_notify.c`: XNU asks for a right on a Mac, under `XNU_TARGET_OS_OSX`, where an embedded system leaves it to its sandbox. Without these conditions any program could set the clock, take a reserved port of one address, and read or set the CPU limit of another process of the same user. The other way round, the memory pressure (`kern.memorystatus_vm_pressure_level`), which a Mac tells everybody, wanted a right. The conditions name our variant now | Apple's rules, found by reading every `XNU_TARGET_OS_OSX` of the tree (2026-12-29); `tests/guest/mac_rights_guest.c` answers as a Mac, `m27-ssd-22` |
| 0260 | bsd: a command line of 1 MiB and one name for a semaphore, as on a Mac (macOS route) | `syslimits.h`: `ARG_MAX` is 1 MiB on a Mac and 256 KiB on an embedded system: a long command (`E2BIG`) that a Mac takes was refused. The pageable map of `exec` grows by 25 MiB of addresses on a board of 4 GB, not of memory. `posix_sem.c`: a named semaphore was kept under the signing team of its maker, so programs of two teams did not find the same one | Apple's values; `tests/guest/mac_rights_guest.c`, `tests/test_mac_rules.py`, `m27-ssd-22` |
| 0261 | osfmk/kern: a heartbeat from the timer interrupt, for the hardware watchdog | `dtv_heartbeat.c` (new), `conf/files`, `Private.arm64.darwintv.exports`: `dtv_platform_heartbeat()` calls a function from the timer interrupt every few milliseconds, and no more once a panic is on its way. DtvHardwareReset feeds the BCM2712's watchdog with it: a kernel that has stopped is restarted, and a machine that is only busy is not | Ours; `tests/test_dtv_wdog.py`, and on the board a panic, a core held and threads that stop, `m27-ssd-23` |
| 0262 | arm64: LDAPUR and STLUR across 16 aligned bytes end in SIGBUS, as on a Mac (macOS route) | `sleh.c`, `dtv_emulate_lse2_at_el0()`: a Mac's processor has no such access and raises an alignment fault. The byte-by-byte emulation of 0091 took them, and the program went on with a value that two writers could have made | After Project Malum's 4797c0e (MIT); `tests/guest/isa_guest.c`, the same answers on a Mac and on the board |
| 0263 | iokit/bsddev: macOS takes xART, iSCPreboot and Hardware from the disk it starts from (macOS route) | `IOKitBSDInit.cpp`, `dtv_isc_of_the_root()`: `apfs_boot_util` takes the first partition of the type of a Mac's iBoot System Container, whatever the disk, and each disk of ours has one. Those of the other disks get another `Content Hint` in the registry once the root is known, before launchd; `dtvisc=0` turns it off. With two disks of the installer: the wrong one written at 3 starts in 4 before, at none in 4 after | After the finding of Project Malum's 88db789 (MIT), another way; QEMU, virtio and NVMe (2026-12-30), not on the board yet |
| 0264 | iokit/arm: the controller of the NVRAM is handed to the NVRAM service (macOS route) | `BCM2712PlatformExpert.cpp`, `registerNVRAMController()`: `IODTPlatformExpert`'s gives it to `dtNVRAM`, which only its own `processTopLevel()` sets and ours replaces, so a save stopped at "No _nvramController". Ours finds the `IODTNVRAM` that `publishNVRAM()` (0217) made at `/options` and hands it over, then publishes `IONVRAM` as Apple's does | Needed by `DtvNvram` (`kexts/README.md`); a setting kept across a restart on the board (2026-12-30) |

Verification: `git am` of `patches/0*.patch` on a clean `xnu-12377.121.6` gives the tree of
`darwintv-12377`, but for the path of one header in three files (`dtv_quiet.h`; last done with the 249 patches to 0264); the variant builds with no warning in our code and no undefined symbol
(`MACHINE_CONFIGS=BCM2712 XNU_MACHINE_FLAGS=-DARM64_BOARD_CONFIG_BCM2712 scripts/build-xnu.sh --no-patches
DTV_KEXT_ABI_MACOSX=1`); under QEMU it starts macOS 27.2.1's `launchd`, from the restore RAM disk (`m27-a5`) and from the system volume with its shared cache (`m27-b4`, `m27-b11`).

## Planned series (the numbers are those of the plan)

A row takes the next free number of the applied series on the day it lands: 0043 was this row's
number and landed as the mockfs patch above. The numbers below are names for the rows, used by
`NEXT_TASK.md`, `STATUS.md` and `docs/ai-handoff.md`; they are read as "the row 00NN of the plan".

| Plan | Patch | Depends on | Purpose | Ported from |
| 0043 | An `IOInterruptController` over the GIC | 0041, 0042 | a driver of IOKit owns an `IOInterruptEventSource`: the controller registers under the name `IODTMapOneInterrupt()` looks up (`IOInterruptController%08X`, the `AAPL,phandle` of `gic`: `iokit/Kernel/IODeviceTreeSupport.cpp`), reads the three cells itself (the base class takes its vector number from the first, the type), and masks at the GIC while a work loop defers; every device node of the ADT carries `interrupt-parent` and `interrupts`. A driver built into the kernel needs none of it today: `pe_gicv2_configure()`, `pe_gicv2_install()`, `pe_gicv2_enable()` | Inokinoki 0040 (`BCM2711GIC.cpp`), read: it registers under a fixed name that the tree mapping never looks up and writes `GICD_IGROUPR` |
| 0044 | Secondary CPUs | 0035, 0036, 0041 | **Landed on 2026-12-08 as patches 0079 to 0081 (the section above).** An `IOCPU` for BCM2712 (the kernel links the generic ones of `IOCPU.cpp`), PSCI `CPU_ON`, IPIs; `cpus=` above 1 | ios-sweet 0018, 0065, 0078; Inokinoki 0023 (the boot CPU as an `IOCPU`); xnu-on-pi, read: PSCI `CPU_ON` through a trampoline of the loader, the boot CPU registered first |
| 0045 | SHA-1 and SHA-384/512 without the crypto module | 0026, 0033 | `corecrypto_sha1.c` and `corecrypto_sha2.c` still read the table the module never registers. **Landed in part on 2026-12-06, as patch 0045:** the SHA-1, ours from FIPS 180-4. SHA-384 and SHA-512 remain: written and checked on the host the same night (41,670 digests against CommonCrypto), not in the tree, for no boot has asked for them; the file and its test are beside the IPSW, in `notes-t3/sha512/` of `~/dev/darwintv-apple/` | ios-sweet 0032, 0033 (BearSSL); Inokinoki 0028, 0029  |
| 0046 | Apple's user-side libpthread | 0022 | Threads were exercised through the kernel's ABI alone; Apple's libpthread needs headers the public SDK lacks | ios-sweet 0019  |
| 0047 | a writable root | 0034 | The RAM-disk root is read-only and FAT gives every file one mode. **Landed in part on 2026-12-07 as patches 0057 and 0058**, for a root on a RAM disk only (`dtv_root_rw=1`): under QEMU `containermanagerd` answers `backboardd`, which then stays up and presents. On a root of a disk `launchd` stops the boot before (Q70), and on a root nobody can write to `backboardd` still aborts on its shared system container (Q71). **0063 and 0064 on 2026-12-07, for the root of the card:** with `dtv_cow=1` the disk of 0049 keeps what is written in memory and never writes the card, and with `dtv_root_rw=1` the kernel mounts that root read-write. Under QEMU, on the root of a disk that holds the system keybag of Q94 and the mount program of Q70, `launchd` runs its boot tasks past `keybag` and `tzinit`, which a read-only root stopped (`docs/facts.md`, "The root of the card writable in memory") | ios-sweet 0029 (unsealed root), 0031 (`rootrw=1`), 0052 (atomic renames) |
| 0048 | entropy from the board | 0036 | A PRNG fed by the board, in place of the seed the loader builds | xnu-on-pi `b80a4ff`, read: the RNG200 protocol, an `entropy-source` node and the kernel reader |
| 0049 | SDHCI | 0041 | microSD block device; no QEMU model, hardware only. Since 2026-12-07 the route of G1c: the daemons that draw link the whole cache of dyld (1.59 GiB), more than the ramdisk of the firmware carries. G1b was passed without it, by a root of 616 MiB that the firmware reads from the card (`docs/facts.md`, "The root of tvOS from the card"). **Landed on 2026-12-07 as patches 0049, 0050 and 0061**: under QEMU the card is `disk0` with its MBR slices and `rd=disk0s2` mounts the second partition, behind a fake host; on the board (13:46), the card is identified at boot +44.44 s, `TVOS` is the root at +44.64 s and `launchd` says `hello` at +53.02 s; the driver reads at 4.01 MiB/s, one block by CMD17. **M4 begun on 2026-12-07 with 0067:** runs of up to 128 blocks by CMD18 with Auto CMD12, still by PIO: on the board `backboardd` opens the display at boot +82.92 s instead of +266.35 s; DMA and the high speed remain (`docs/facts.md`, "The disk of DarwinTV and its driver"). What follows `hello` is the boot task `mount -P 1` of `launchd` on a root that is not a restore environment: Q70 | Inokinoki 0038 (`bcm2837_sd.c`: the controller of the Pi 3 and 4, not the Pi 5's)  |
| 0050 | HFS+ | 0049 | tvOS root mount; `bsd/hfs` is not in the published tree. **Landed otherwise on 2026-12-06:** Apple's HFS+ of the kernelcache, prelinked by the kit with no kext but the kernel interfaces, mounts a volume of ours as the root under QEMU, and 0043 lets `vfs_mountroot()` reach it ("The HFS+ of the cache on a root of ours"). What remains of the row is a block device and a root of tvOS for the board; a pruned copy of the system volume is the root under QEMU ("Apple's launchd on a root of tvOS") | ios-sweet 0026; Inokinoki 0035 (both read; neither ported) |
| 0051 | launchd and the shared cache | 0034, 0036, 0050, 0054, 0055 | Apple's userland from a tvOS IPSW, on the HFS+ root of 0047, with the entitlements of 0051 and the policy of 0052 first. **Landed on 2026-12-06 as patches 0044 to 0047:** Apple's `launchd` is process 1 under QEMU and starts the daemons of tvOS (gate G1a). What remains is what the daemons ask of the kernel: 0054 to 0056 below | ios-sweet 0029, 0031, 0052 for the root; 0059 and 0061 for the identity and the display size |
| 0052 | Display | 0051 | `MiniIOSurface`, `MiniIOMobileFramebuffer` (adapted). **Landed on 2026-12-07 as patches 0051 to 0055**: under QEMU, on a RAM root that userland can write to (0057), the two services start, are found and opened, and `backboardd` swaps and presents; the frame is black while `PineBoard` waits on the data migration (Q76, Q77). On the board (14:42), with the loader that describes the framebuffer of the firmware: the two services start and the four bands of the service are on the capture of HDMI; userland does not reach the display there, the root of the card ending the boot before (Q70) | ios-sweet 0046, 0056; Inokinoki 0047 to 0049  |
| 0053 | HID | 0052 | `IOHIDFamily` + UART-injected events | ios-sweet 0058  |
| 0054 | AMFI with entitlements, and AppleKeyStore | 0029 | ios-sweet 0035, 0036 and 0038 replace our 0029, which refuses every entitlement: Apple's launchd needs some. **Landed in part on 2026-12-06, as patch 0047:** AMFI with entitlements and the platform binaries. **0059 on 2026-12-07:** the table answers `csops` with the XML entitlements and refuses the DER ones: two hooks were null, and a `csops` on an entitled process jumped to address 0 at 331 s. **0062 on 2026-12-07:** AppleKeyStore, a store of ours in software (ios-sweet 0038, MIT, with the part of 0043 and of 0055): it says on the console that it is software, and `dtv aks:` names each call; under QEMU 285 calls of 287 are answered, from 25 processes, and the data migration ends no more than without it: it stops on `tccd` (the root image of QEMU), then on `accountsd` (Q76, Q87, Q88). **0068 on 2026-12-08:** an `IOWatchdog` of ours, which arms nothing (ios-sweet 0040, 0045, MIT): `watchdogd` no longer dies (Q62) | ios-sweet 0038, 0040, 0045 (AppleKeyStore and watchdog stand-ins) |
| 0055 | a sandbox policy | 0054 | Apple's userland expects one where our kernel has none. **Landed on 2026-12-06 as patch 0048.** `PRIV_WORK_INTERVAL` (0064) remains | ios-sweet 0050, 0064 (the permissive policy and `PRIV_WORK_INTERVAL`) |
| 0056 | crash reports with a reason | 0051 | Apple's daemons die with a reason that the serial line must show: the bench has no other channel. **Landed on 2026-12-07 as patch 0056:** `dtvcrash=1` prints on the console a crash with its backtrace and the strings of the heap of a process (`dtvcrashscan=`), off by default; the sampler of 0060 (`dtvsample=<names>`) says where a process waits | ios-sweet 0043, 0044, 0066 |
| 0057 | AES without the crypto module | — | `g_crypto_funcs` is still NULL on ours; their kernel died in `tcp_init` and on `lo0` without it | ios-sweet 0020 |
| 0058 | a clean restart | 0019 | `PSCI_SYSTEM_RESET` in the `haltRestart` of our expert: the only restart path the reference has for BCM2712, and a clean reboot for the bench | xnu-on-pi, read |
| 0059 | what Apple's daemons ask of a root without a key store | 0054 | **Landed on 2026-12-07 as patches 0065 and 0066:** a class of data protection asked of a volume without content protection is answered as done (0065: `installcoordinationd` died of `ENOTSUP`), and with one CPU the walks of the secondary per-CPU slots are empty (0066: the first drain of the mbufs read an address of nothing, at boot +374 s under QEMU, once the daemons of the interface ran). With them and a root whose owners are those of the system volume (`tools/tvosroot/hfsowners.py`, in DarwinTV's archive), the data migration no longer stops `PineBoard` (`docs/facts.md`, "The root of the card writable in memory") | — |

The column "Ported from" names the patch of `ios-sweet` (MIT) or of `Inokinoki/xnu-bcm2711-hackintosh"`
(Apache-2.0, on our tag) that answers the row, or what is read in `xnu-on-pi` and written again
([ADR 0010](decisions/0010-port-from-the-ecosystem.md)); `—` means that none was found.
The notes of 2026-12-06 under `docs/research/` describe each one.

Console input is not in the table: the boot argument `serial=3` starts the kernel's own reader of
the UART (`docs/facts.md`, "Console input on BCM2712").

This plan changes with what each boot shows; the dependency order is the part to keep. What a
boot shows about the core itself (no PPL on this core, for instance) is fixed as it appears.

The microSD slot is on the SoC, not behind RP1: `sdio1` at `0x10_00fff000` on SPI 273, bound in
Linux by `sdhci-brcmstb.c`. So 0047 needs driver interrupts (0041) and nothing from PCIe. RP1
(USB, Ethernet, the 40-pin header) is a device of the third PCIe root complex and is not in the
table; its map is [the research note of 2026-12-06](research/2026-12-06-pi5-storage-pcie-rp1.md).

## Backport reference

The newer `tansanrao/xnu` branch **`xnu-on-pi`** (head `0c7ff382`) has a BCM2712 port. Its 23
port commits sit on `xnu-12377.121.6`, one kernel generation past our pin (the "merge base
`xnu-8796.101.5`, 33 ahead / 2 behind" of GitHub's compare view counts the 10 release snapshots
in between), it uses **4 KiB** pages, and it uses an **IOKit** GIC driver. Treat it as a reference
for files and hardware sequencing, not as a cherry-pick source. See
[ADR 0009](decisions/0009-bcm2712-backport.md).

## Interrupt path

The pexpert **GICv2** path exists: patch 0021 brings the interrupt of the timer, and 0041 gives
the entry of the IRQ every shared peripheral interrupt, with the console as the first client
(0042). A driver built into the kernel takes its own through `pe_gicv2_configure()`,
`pe_gicv2_install()` and `pe_gicv2_enable()` (`pexpert/pexpert/arm/gicv2.h`): its handler runs
with the interrupts masked, on the boot CPU, before the end of interrupt, and may not write the
console. The IOKit controller that a kext would need is planned (0043 in the table); the choice
of [ADR 0009](decisions/0009-bcm2712-backport.md) stays open until the SDHCI or the display
lands.

## Rules

- One logical change per patch; no mixed refactors.
- Export with `git -C third_party/xnu format-patch -1 --stdout > patches/NNNN-name.patch`.
- Name `NNNN-short-description.patch`.
- `scripts/apply-patches.sh` must apply the whole series to a fresh checkout.
- Patches derived from XNU are APSL-2.0; keep Apple's notices.
- Do not add a 175 MB XNU tree to git.
- Keep a `.patch` byte-exact. A unified diff has blank context lines made of one space, and no
  editor or hook may strip them: `.pre-commit-config.yaml` keeps `trailing-whitespace` and
  `end-of-file-fixer` out of `patches/`. Export, never retype.
- If a patch changes a documented fact, update `docs/facts.md`.

## Validation

```sh
scripts/fetch-xnu.sh
scripts/apply-patches.sh
scripts/build-xnu.sh            # macOS and Xcode only: the series has to compile too
```

CI's `XNU patches` workflow applies the series on Linux. Nothing compiles it there: a build is a
macOS job, which does not exist yet (`docs/building-xnu.md`).
