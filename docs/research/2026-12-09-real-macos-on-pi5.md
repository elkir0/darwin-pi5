---
title: A real macOS on the Raspberry Pi 5 — walls, measurements, costs and a verdict
date: 2026-12-09
kind: research
sources: macOS 13.5 (22G74) restore image (SHA-256 a42a5ba1…f9d191), this repository and its xnu-8796.141.3 tree, the local clones of `make refs`, public sources listed at the end
confidence: every claim is tagged [VERIFIED: source], [CLAIM: who, where] or [SPECULATION: reasoning]
---

# A real macOS on the Raspberry Pi 5? Walls, measurements, costs and a verdict

The author asked on 2026-12-09 whether a **real** macOS (Apple's `dyld`, WindowServer and Finder, not a lookalike) can run on the Pi 5 of the bench, and at what cost.
This note answers wall by wall. It measures what it can, cites what it cannot measure, and says where it is guessing.
The verdicts V1 to V6 the brief asks for are at the end, after the costs.

## The answer on one screen

- **The central wall is pointer authentication (PAC), and it can be crossed in software, but only by rewriting Apple's code before it runs.** Every macOS ARM binary is arm64e. Our kernel refuses arm64e in `exec` (`EBADARCH`), and the first `retab` in `dyld` would fault on the Cortex-A76. In the macOS 13.5 shared cache, 13,157,672 instructions (3.0 % of its code) are PAC instructions the A76 does not have. **All but 92 of them have a one-for-one non-PAC replacement** (99.9993 %).
- **Trapping and emulating them instead is too slow for a desktop.** Measured on Apple's arm64 userland of tvOS 16.6, **1 instruction in 47 to 69** executed in user space is a return, call or branch that would be an authenticated one in arm64e. At the A76's measured exception cost, that gives a **4× to 29×** slowdown of all user code.
- **macOS 13.5 is the least walled target.** Its kernel source is the tree we already build (`xnu-8796.141.3`). It needs no SPTM, TXM or exclaves. Its shared cache (3.3 GiB) fits our kernel's 4 GiB shared region, where macOS 27's (7.4 GB) does not.
- **It has been done once for iOS.** Bergamota runs the unmodified arm64e userland of iOS 18.7.8 to SpringBoard on a Snapdragon 845, an ARMv8.2 core without PAC, by exactly this rewrite. Its own README says so; nobody has reproduced it. No one has shown macOS on a core without PAC.
- **After PAC, the walls are long but known.** They are a macOS-platform kernel and Apple's closed kexts (also arm64e), a cryptex-shaped root on writable storage, a Metal device that WindowServer accepts, and the Pi 5's USB and Ethernet behind RP1. A comparable project (yzddmr6, on a Snapdragon *with* PAC) has crossed every one of them except PAC.
- **The 4 GB of RAM are not the first brake.** They become one only because our root cannot write to its card yet: a macOS desktop writes 1.5 to 1.8 GiB in its first ten minutes.
- **Cost:** about **160 to 325 qualified person-days** to a usable desktop, 70 to 140 of them shared with work tvOS needs anyway. The first milestone, a macOS 13.5 command running on our kernel under QEMU without PAC, is a bounded **20 to 40 person-days**, and it decides the rest.

## Corrections to the brief

The brief carries four statements that the repository contradicts; this note uses the repository's.

| The brief says | The repository says | Source |
|---|---|---|
| "kernelcache AppleTV5,3 — A10X generation" | `AppleTV5,3` is the Apple TV HD, an **A8**; the A10X is `AppleTV6,2`, kept as the secondary target. Both are arm64 without PAC | `docs/decisions/0003-target-appletv5-3-tvos-16.md` |
| "a real Pi 5 … 8 GB" | the bench unit is a **4 GB** Pi 5 (`c04171`); the 8 GB `d04171` was the unit recorded first | `docs/facts.md` ("The bench unit"), Q3 |
| "kernelcache patched (~78 patches)" | the kernel is **built from the `xnu-8796.141.3` sources** with patches 0001–0078; Apple's closed kexts enter only by prelinking (HFS+, AppleFSCompression) | `docs/patches.md`, `scripts/build-xnu.sh` |
| "rehearsal under QEMU raspi4b" | the rehearsal of tvOS runs on QEMU **`virt`** with `-cpu cortex-a76` (no PAC, like the board); `raspi4b` only proves the loader's banner | `scripts/run-qemu.sh`, `scripts/boot-tvos-qemu.sh` |

None of the four changes the verdict.
The third matters for wall 1: the kernel we run is ours, and it is built without pointer authentication.

## Method

- **Read-only toward the world.** No account, no post, no issue, no contact with anyone. GitHub was read through `gh api` GET requests and public pages; the local clones of `make refs` were read in place.
- **One download, on the author's word in the brief.** `UniversalMac_13.5_22G74_Restore.ipsw` (12,893,195,726 bytes) came from Apple's public CDN (`updates.cdn-apple.com`). It is anonymous and personal to nobody, and no device identity was sent. The file went into `../darwintv-apple/`, outside the repository, and its SHA-256 matched the published one. Its OS image and its `Cryptex1,SystemOS` image were mounted read-only. Nothing of Apple's enters the repository.
- **Measurements on this Mac**, with throwaway scripts kept outside the repository:
  - A classifier of A64 encodings, run over every instruction section (`S_ATTR_PURE_INSTRUCTIONS` or `S_ATTR_SOME_INSTRUCTIONS`) of Mach-O files, kernel collections and split dyld shared caches. It was validated against `otool`: 169,637 instructions and 1,771 `retab` in the arm64e slice of this Mac's `/usr/lib/dyld`, the same counts both ways.
  - A QEMU TCG plugin that counts the returns, indirect branches and calls executed by Apple's arm64 userland of tvOS 16.6, booting on our kernel under QEMU `virt` with `-cpu cortex-a76`.
- **Research by three read-only subagents** (Opus 5.5): the prior art project by project, the literature of pointer authentication, and the walls of macOS other than PAC. The main session read their load-bearing claims again before using them.

## Wall 1 — arm64e and pointer authentication

### 1.0 Our kernel refuses arm64e before the first PAC instruction

- [VERIFIED: `third_party/xnu/osfmk/arm64/cpu.c:708-715`] XNU sets the CPU's subtype from the architecture it reads: `CPU_SUBTYPE_ARM64_V8` for `CPU_ARCH_ARMv8`, and `CPU_SUBTYPE_ARM64E` only for `CPU_ARCH_ARMv8E`. The A76 is the former.
- [VERIFIED: `third_party/xnu/bsd/dev/arm/kern_machdep.c:84-104`] `grade_binary()` grades an `arm64e` slice only when the host subtype is `ARM64E`. On an `ARM64_V8` host it grades `ARM64_V8` and `ARM64_ALL` slices and nothing else.
- [VERIFIED: `third_party/xnu/bsd/kern/kern_exec.c:1241-1245`] A slice graded 0 ends `exec` with `EBADARCH`. The binaries of macOS 13.5 are fat files of `x86_64` and `arm64e` (`dyld` also carries `i386`), so they offer no slice our kernel accepts. `launchd`, `dyld` and every command stop there.
- [VERIFIED: `third_party/xnu/bsd/dev/arm/kern_machdep.c:57-58`; `kern_exec.c:6091-6096`] An arm64e slice of a *future* ABI version is graded 11 and run like an arm64 slice, and the kernel then passes `ptrauth_disabled=1` to `dyld`. That is the kernel's own path for "arm64e code without keys". It sits under `#if __has_feature(ptrauth_calls)`, so our kernel compiles it out, and the M0 patch must add it.
- [SPECULATION: one `case` in `grade_binary()`] Letting the kernel grade `arm64e` on a V8 host takes a patch of a few lines. It only moves the failure to the first `retab` of `dyld`.

### 1.1 How much PAC there is: measured

Instructions in instruction sections. "PAC (undefined on A76)" counts only the PAC instructions outside the HINT space. The HINT-space ones (`pacibsp`, `autibsp`, …) execute as NOP on the A76 and are left out.

| Image (arm64e) | Instructions | PAC (undefined on A76) | Per 10,000 | Of which `retab` |
|---|---:|---:|---:|---:|
| macOS 13.5 `/usr/lib/dyld` | 128,876 | 3,193 | 248 | 1,515 |
| macOS 13.5 `/bin/ls` | 4,192 | 131 | 313 | 22 |
| macOS 13.5 `/sbin/launchd` | 87,187 | 1,977 | 227 | 934 |
| macOS 13.5 shared cache (2,499 images) | 437,443,448 | 13,157,672 | 301 | 3,591,127 |
| macOS 13.5 kernel collection `vma2` (Apple's virtual Mac, 206 entries) | 8,624,192 | 383,523 | 445 | 66,345 |
| — of which the kernel itself | 2,029,969 | 50,172 | 247 | — |
| macOS 13.5 kernel collection `mac14g` (M2, 357 entries) | 12,432,397 | 622,151 | 500 | 94,673 |
| *macOS 27 shared cache, this Mac, for comparison* | 906,866,034 | 28,968,731 | 319 | 6,708,773 |

[VERIFIED: measured on the 13.5 image and on this Mac, 2026-12-09.] The HINT-space PAC instructions of the 13.5 cache, harmless on the A76, number 6,103,013.

### 1.2 What each instruction becomes on the A76

| arm64e instruction | In the 13.5 cache | Non-PAC replacement | One for one? |
|---|---:|---|---|
| `retab`, `retaa` | 3,591,127 | `ret` | yes |
| `blraa`, `blrab`, `blraaz` | 2,753,481 | `blr Xn` | yes |
| `braa`, `brab`, `braaz` | 2,207,028 | `br Xn` | yes |
| `pac*`, `aut*` (register forms) | 4,597,685 | `nop` | yes |
| `pacga` | 598 | a constant (Apple's own `ptrauth.h` fallback defines `ptrauth_sign_generic_data` as 0) | yes |
| `ldraa`, `ldrab` | 7,753 | `ldur` 7,627; `ldr` 14; `ldr` pre-index 20 | **92 have no single equivalent** (offsets below −256 or a writeback outside ±256) |
| **Total** | **13,157,672** | | **99.9993 %** |

- [VERIFIED: measured; the encodings come from LLVM's `AArch64InstrInfo.td` (llvmorg-19.1.0, lines 1638–1824), read by a subagent] The table's counts and encodings.
- [VERIFIED: `third_party/xnu/EXTERNAL_HEADERS/ptrauth.h:363`] Apple's fallback for `pacga` when ptrauth is off.
- [VERIFIED: QEMU `target/arm/tcg/pauth_helper.c` v9.1.0, lines 490–495] When a key's enable bit is clear, the signing instructions return their input unchanged. Turning `pac*`/`aut*` into `nop` reproduces that architectural "key disabled" state.

### 1.3 Road (a): trap and emulate

**The mechanism.**
- [VERIFIED: `third_party/xnu/osfmk/arm64/sleh.c:882-960`] An undefined instruction from EL0 reaches `handle_uncategorized()`. It copies the instruction in and raises `EXC_BAD_INSTRUCTION`, which becomes a `SIGILL`. The same function **panics** on an undefined instruction at EL1.
- [SPECULATION: design] An emulator would decode the word there, before the exception is raised:
  - `retab` → PC = X30;
  - `braa` → PC = Xn;
  - `blraa` → X30 = PC + 4, then PC = Xn;
  - `ldraa` → a `copyin` of 8 bytes, with writeback if the instruction asks for it;
  - `pac*`/`aut*` → PC + 4;
  - `pacga` → 0.
- Apple's arm64e kexts would need the same decoder at EL1. If the kernel itself is Apple's (road K2 below), the exception vector is arm64e code, so trapping cannot work there at all.

**The cost of one trap on the Pi 5.**
- [VERIFIED: https://l4re.org/performance.html] L4Re measures a null system call on a Raspberry Pi 5, with its kernel at EL1, at 138 cycles. That is about 58 ns at 2.4 GHz.
- [VERIFIED: OSADL's Pi 5 UnixBench page, https://osadl.org/monitoring/benchmarks-html/r2s7-bench.html, dated 2026-12-09; SPECULATION: arithmetic] The UnixBench system-call mix scores 894,632 loops/s at five calls per loop. That is about 224 ns, or 537 cycles, per Linux system call including its work.
- [SPECULATION: from those two figures] A hand-written fast path at the exception vector costs 150 to 250 cycles. XNU's generic `sleh` path, which saves the whole user state, costs 500 to 1,000. Emulation in user space through `SIGILL` costs 5,000 to 10,000.

**How often user code would trap: measured.**
- [VERIFIED: two QEMU plugin runs, 2026-12-09] Our kernel booted Apple's tvOS 16.6 userland under QEMU `virt` (`-cpu cortex-a76`, four vCPUs). That userland is arm64, and of the same generation as macOS 13.
  - **Run 1:** 66 s, **24.19 billion** user instructions. 1.038 % were returns from functions that had saved LR (they would be `retab` in arm64e). 0.925 % were `br x16`/`br x17` (stubs and `objc_msgSend`, `braa` in arm64e). 0.164 % were `blr` (`blraa`). Together that is **2.126 %, one instruction in 47**.
  - **Run 2:** the payload's spinlock timeout raised to 9 s (`slto_us`, in a copy), 1,070 s, **217.3 billion** user instructions. The average is **1.458 %, one instruction in 69** (0.923 % non-leaf returns, 0.343 % `br x16`/`x17`, 0.191 % `blr`). Between snapshots it ranged from 1.05 % to 2.02 % with the phase of the boot.
  - Both runs ended with a spinlock timeout, which the plugin's slowdown caused: the same payload boots without the plugin.
  - The workload is a boot (`launchd` and its daemons), not a desktop. In the second run `backboardd` had not presented yet.
- [VERIFIED: measured, 13.5 cache] Statically, the data-pointer instructions (`autda`, `pacda`, `pacia` …) add 54 % to the branch-class count.
- [SPECULATION: same ratio applied to execution] With that ratio, the total would be about 3.3 % of user instructions.
- [VERIFIED: static count in `dyld`] 58 % of return sites are `retab`. The plugin's heuristic found 50 % of returns executed to be non-leaf, which agrees.

**The slowdown.**
[SPECULATION: model `slowdown = 1 + r × C × IPC`, with IPC = 1.2. r covers the branch class as measured (1.46 % to 2.13 %), then the same scaled by 1.54 for the data-pointer instructions (2.25 % to 3.27 %).]

| Trap path | C (cycles) | r = 1.46–2.13 % | r = 2.25–3.27 % |
|---|---:|---:|---:|
| Hand-written fast path | 150–200 | 3.6–6.1× | 5.0–8.9× |
| XNU's generic exception path | 700 | 13.2–18.9× | 19.9–28.5× |
| `SIGILL` and a user-space handler | 7,000 | 124–180× | 190–276× |

**Kernel alone.** Our kernel has no PAC instruction: it boots on the A76. It would trap zero times. [VERIFIED: the board boots.]
The cost appears only with Apple's arm64e kexts, which hold 4.4 % (`vma2`) to 5.0 % (`mac14g`) PAC instructions.

**Verdict on (a).** It is a fallback for what a static rewrite cannot reach: runtime JIT code, the 92 loads without an equivalent, and any site the rewrite misses. It is not a way to run a desktop.

### 1.4 Road (b): static translation arm64e → arm64

- **It is mechanically possible**: 99.9993 % of the sites are one-for-one (table 1.2). The 92 `ldraa` without an equivalent go to a branch island or to the trap fallback.
- **Apple already runs its arm64e system code with three of the four signing keys disabled.**
  - [VERIFIED: `kern_exec.c:1271-1281`; `proc_reg.h:550,635`; Cai et al., USENIX Security 2023, §5.2, read by a subagent] Third-party arm64 processes get `IMGPF_NOJOP`, and XNU clears the IA, DA and DB enable bits for them. The arm64e shared cache then runs in those processes with those keys acting as the identity.
  - [VERIFIED: `third_party/xnu/osfmk/vm/vm_shared_region.c:1188-1189`] Such processes get a shared-region pager with `jop_key` 0, so the authenticated pointers of the cache stay unsigned.
  - [SPECULATION] A rewrite to `nop` adds only the IB key (return addresses, local to each function) and `pacga` to a configuration Apple exercises on every Mac.
- **The kernel side is already right on a kernel without ptrauth.**
  - [VERIFIED: `third_party/xnu/osfmk/vm/vm_shared_region.c:3217-3246`, read by a subagent] The shared-region pager signs authenticated pointers of slide info v3 only under `#if __has_feature(ptrauth_calls)`. Our kernel writes the raw `target + slide + value_add`.
  - [VERIFIED: measured] The 13.5 cache spans 0x180000000 to 0x253cbc000, 3.31 GiB, inside the 4 GiB region of `osfmk/mach/shared_region.h:90-91`.
- **What breaks, from the literature and the sources.**
  - [VERIFIED: objc4 tags, read by a subagent] The `pacga` hash of the named-class table exists from objc4-906 (macOS 14) on. objc4-876 of macOS 13 does not use it.
  - [VERIFIED: WebKit `Signals.cpp:227-243`, read by a subagent] WTF hashes saved thread state with `pacga`. A constant keeps it consistent.
  - [VERIFIED: WebKit `ARM64EAssembler.h`] JavaScriptCore emits PAC instructions at run time. A static rewrite cannot reach them, so either the JIT is turned off or the trap fallback must exist.
  - [VERIFIED: dyld-1066.10 `DyldProcessConfig.cpp:617-653`] `dyld` turns its keys off when the kernel passes `ptrauth_disabled=1` or the main program is arm64.
  - [VERIFIED: dyld `Architecture.cpp:315-331`] With keys on, `dyld` accepts only arm64e ABI version 0.
  - [SPECULATION] Rewriting invalidates code-signature page hashes and trust caches. The kernel must either stop enforcing code signatures or accept a trust cache of our own for the rewritten files.
  - [SPECULATION] Code that relies on a signed `nullptr` being non-zero would see 0. `dyld` signs null pointers on purpose, so this needs an audit.
  - [SPECULATION] The volume to rewrite is 2,499 images and 437 M instructions in the cache, plus every executable on the OS volume, plus the kexts kept. It is a tool and a test bench, not a one-off.
- **Public tools do it for iOS.**
  - [VERIFIED: `ry-diffusion/Bergamota` README, read 2026-12-09] Bergamota's Renegade rewrites 4 bytes for 4 bytes, every Mach-O of the root and the whole shared cache, with the table of 1.2. It uses `eor Xd, Xn, Xm, ror #13` for `pacga`. It then re-signs ad hoc, recomputes corecrypto's FIPS HMAC, and lets its kernel load arm64e and emulate `fjcvtzs`.
  - ProjectMalum rewrites lazily, page by page, on first trap ("State of the art").
  - [CLAIM: darlinghq/darling-objc4 PR #9] Darling strips signed metadata pointers at read sites in an objc runtime.

### 1.5 Road (c): an EL2 hypervisor in the manner of Snapintosh

- [VERIFIED: Snapintosh `docs/FEASIBILITY.md:9-31`, `docs/BOOT-CHAIN.md:189-208`, read by a subagent] Snapintosh's EL2 layer exists for two things: 16 KiB pages that the Snapdragon X2's MMU cannot walk (it keeps 4 KiB shadow tables), and Apple's monitor calls (SPTM/TXM) that the stock macOS 27 kernel makes. That kernel and its userland run arm64e natively, because the Snapdragon's cores implement PAC.
- **On the A76, EL2 brings nothing to PAC.** An EL2 layer cannot add an instruction the core does not implement.
  - [SPECULATION: Arm exception model, by a subagent] An undefined instruction at EL0 is taken to EL1. The hypervisor's PAC trap controls (`HCR_EL2.API/APK`) exist only on cores with FEAT_PAuth.
  - [SPECULATION: same source] The A76 also lacks FEAT_NV2, which Snapintosh relies on to run XNU at EL1 under its monitor.
- The other two reasons do not apply to us:
  - [VERIFIED: `docs/facts.md` rows 14, 78, 114] The A76 implements the 16 KiB granule, and our XNU already runs 16 KiB pages on the board.
  - [VERIFIED: tree survey of apple-oss-distributions/xnu by a subagent] `xnu-8796.141.3` has no SPTM, TXM or exclave code. SPTM's interface appears in `xnu-10063.101.15`, which is macOS 14.4.

### 1.6 "There is no arm64 build of macOS": checked

- [VERIFIED: census of the 13.5 OS volume and of this Mac's macOS 27, 2026-12-09] macOS's system userland is arm64e.
  - On the 13.5 OS volume, 4,574 Mach-O files are `arm64e` + `x86_64`, 48 are `arm64e` alone and 96 `x86_64` alone. Only 59 carry a plain arm64 slice:
    - Rosetta's runtime and `oahd-helper`;
    - the three `libsystem_*` libraries Rosetta links;
    - `file`, `ktrace`, `mobileassetd` and `codesign_allocate`;
    - Xsan's `acfs.fs` tools;
    - a few application stubs.
  - On macOS 27, `/bin`, `/sbin` and `/System/Applications` are entirely arm64e (plus a new `arm64e.x1` variant).
- The shared cache exists only as `dyld_shared_cache_arm64e` on both 13.5 and 27.
- [VERIFIED: Apple, "Preparing your app to work with pointer authentication"; CLAIM: Apple Developer Forums thread 652340, June 2020] The Developer Transition Kit (A12Z) of Big Sur already showed `x86_64 arm64e` for `/bin/ls`.
- [SPECULATION] No arm64 build of macOS was ever published. That is a negative and cannot be proven.
- **Where the road "our XNU without arm64e plus Apple's macOS userland" breaks, in order:**
  1. `exec` refuses the slice (1.0).
  2. Once grading is patched, the first `retab` of `dyld` faults (1.1).
  3. Once `dyld` is rewritten, every library of the arm64e cache faults on its first authenticated branch.
  4. Once the cache is rewritten, the JIT and the 92 loads remain (1.4).

  Steps 2 to 4 are what road (b) solves.

### 1.7 Beyond PAC: other instructions the A76 lacks

arm64e assumes at least an A12 (ARMv8.3), and Apple's Macs start at the M1.
- [VERIFIED: Arm Cortex-A76 TRM 100798 r3p1, p. A1-26, read by a subagent] The A76 is Armv8.2 plus LDAPR (from v8.3), dot product and SSBS.

The 13.5 cache holds other instructions outside that set:

| Extension | Sites in the 13.5 cache |
|---|---:|
| Apple AMX (matrix coprocessor, proprietary encodings) | 185,041 |
| DIT (`msr`/`mrs DIT`) | 3,374 |
| SHA-512 / SHA-3 | 1,154 / 1,101 |
| `fjcvtzs` (JSCVT) | 789 |
| BF16 | 564 |
| LDAPUR/STLUR (RCPC2) | 147 |
| FCMA (`fcmla`, `fcadd`) | 116 |

- [VERIFIED: `otool` of the 13.5 `dyld` at 0x741e4–0x74208] `dyld` reads the 64-bit capabilities of the commpage (`0xfffff0000c010`) and tests bit 57 before it touches `DIT`.
- [VERIFIED: `third_party/xnu/osfmk/arm/commpage/commpage.c:540-552`] Our kernel sets that bit, like the SHA-3, SHA-512 and FHM bits, from the CPU's ID registers. On the A76 they stay 0.
- [VERIFIED: grep of the tree] Nothing in our kernel announces AMX.
- [SPECULATION] Most of these sites therefore sit behind run-time checks that steer around them. A residual of unconditional uses (JavaScriptCore's `fjcvtzs` is the first suspect) would reach the trap fallback. Each must be found by running; this is part of the M0 gate.

## Wall 2 — 16 KiB pages: not an issue on the A76

- [VERIFIED: Arm Cortex-A76 TRM p. A5-62 and B2-224; `docs/facts.md` row "16K translation granule"] The A76 implements the 4, 16 and 64 KiB granules.
- [VERIFIED: `docs/facts.md` rows "The hole between the banks is withheld" and "A page of the upper bank under a program"; `logs/uart_20261206-134354.log`] Our XNU already runs 16 KiB pages on the board: 259,072 pages of 16 KiB fill its window, and `dtv-page` wrote and read back 163,840 of them.
- [VERIFIED: `docs/facts.md` rows 535–536] V3D maps 4 KiB GPU pages and already serves 16 KiB CPU pages for tvOS.
- The walls that 16 KiB pages raised elsewhere come from cores or hypervisors that do not offer 16 KiB to the guest:
  - [VERIFIED: Snapintosh `docs/FEASIBILITY.md`] On the Snapdragon X2, Snapintosh keeps 4 KiB shadow tables at EL2.
  - [VERIFIED: yzddmr6 `docs/ARCHITECTURE.en.md:31`] yzddmr6 runs a 4 KiB kernel under Gunyah.
  - [VERIFIED: `docs/facts.md` row "`xnu-on-pi` page size"] tansanrao's Pi 5 port chose 4 KiB pages.
- We have none of these constraints: the loader owns the MMU.

## Wall 3 — the kernel platform, the root, and Apple's closed kexts

### 3.1 Our kernel is an embedded kernel; macOS wants a macOS one

- [VERIFIED: `scripts/build-xnu.sh:132-133,162`] DarwinTV builds XNU with `PLATFORM=iPhoneOS`, so `XNU_TARGET_OS_OSX` is undefined.
- [VERIFIED: grep by a subagent over `bsd`, `osfmk`, `iokit`, `libkern`, `pexpert`, `security`] XNU branches on `XNU_TARGET_OS_OSX` 820 times across 140 files.
- [VERIFIED: option sets of `config/MASTER.arm64.MacOSX` and `config/MASTER.arm64.bcm2712`, expanded for RELEASE] Options only the macOS configuration has:
  - firmlinks, the read-only system volume at startup (`config_rosv_startup`), the Preboot/Recovery mounts, the VM volume;
  - SIP (`config_csr`, `config_csr_from_dt`), Image4 (`config_img4`), the second static trust cache;
  - `reslide_shared_cache`, union mounts, `nullfs`, SysV IPC, the `medium` sizing.

  Options only ours has: `config_embedded`, `jetsam`, `freeze`, `xsmall`, `no_kextd`, and library validation.
- [CLAIM: `docs/research/2026-12-06-ios-sweet-notes.md:37`; VERIFIED: `kern_exec.c:7388-7420`] ios-sweet built its kernel from `MASTER.arm64.MacOSX` and runs iOS binaries on it through `unentitled_ios_sim_launch`.
- [SPECULATION] So one kernel can serve both tvOS and macOS, but it takes deliberate work.

### 3.2 Two kernel strategies

- **K1 — our kernel, macOS-flavoured, plus Apple's kexts.**
  - Build `xnu-8796.141.3` for BCM2712 as a MacOSX platform, carry the 78 patches over, then prelink Apple's closed kexts from the 13.5 kernel collection (APFS, IOSurface, IOGPUFamily, AMFI, Sandbox, IOMobileGraphicsFamily …), rewritten without PAC.
  - [VERIFIED: `docs/research/2026-12-07-oneplus-pad-2pro-macos.md`; `pins/kernel.lock.toml:5-8` of the clone] yzddmr6 does exactly this on a core *with* PAC: `xnu-12377` built from source, relinked with Apple's kexts.
  - [VERIFIED: STATUS.md, road B] Our own road B prelinked nine tvOS kexts with 12,856 binding sites and none unresolved (B0), then stopped at AppleImage4 (B1).
- **K2 — Apple's own virtual-Mac kernel collection, rewritten without PAC.**
  - [VERIFIED: `__PRELINK_INFO` of `kernelcache.release.vma2`, 13.5] The 13.5 collection for Apple's virtual Mac carries:
    - `AppleARMGICv2` (`IONameMatch "ARM,gicv2"`, as well as `ARM,gicv3`), `ApplePSCI` (`ARM,psci`) and `ApplePL031RTC`;
    - `AppleVirtualPlatformARMPE` (matched on `AppleVirtualPlatformARM`);
    - `AppleVPKeyStore` (a key store with no SEP), `AppleVPCredentialManager`, `AppleVPBootPolicy` and `AppleVirtualPlatformXART`;
    - virtio drivers, and a paravirtual GPU (`AppleParavirtGPU`).

    It has **no `AppleSEPManager`**. The Pi 5's interrupt controller is a GIC-400, which is a GICv2.
  - [SPECULATION] A Pi 5 that presents itself to that kernel as an `AppleVirtualPlatformARM` would get Apple's own interrupt, PSCI and key-store drivers. Three obstacles remain:
    - the whole kernel must be rewritten without PAC, the exception vector included. That is 50,172 sites, plus the writes to the PAC key registers, which do not exist on the A76.
    - its device tree must imitate the one Apple's `AVPBooter` builds.
    - our drivers become kexts against a binary ABI, with no KDK: downloading the KDK means signing in to Apple's developer site, which the project's rule excludes.
  - It is the radical road. K1 keeps the project's investment.

### 3.3 Root authentication, SIP, trust caches and cryptexes

- **Root authentication.**
  - [VERIFIED: `xnu-8796.141.3/bsd/kern/bsd_init.c#L909-L925` upstream] Upstream macOS on arm64 requires an authenticated root unless it boots from an image.
  - [VERIFIED: `third_party/xnu/bsd/kern/bsd_init.c:927-945`] Ours already excuses an HFS+ root on our own disk.
  - [VERIFIED: yzddmr6 `droidvm/0008…patch:23-35`, read by a subagent] yzddmr6 uses `rootauth=0`.
- **SIP.**
  - [VERIFIED: `third_party/xnu/bsd/kern/kern_csr.c:163-218`] On arm64, SIP comes from `/chosen/asmb` (`lp-sip0`, `lp-sip1`, `lp-sip2`), not from NVRAM.
  - [SPECULATION] Without iBoot, our loader writes it, and nothing filters the boot arguments.
  - [VERIFIED: yzddmr6 `boards/erhai/board.toml:15-38`] yzddmr6 ships `lp-sip0 = 2` and `lp-sip1 = 1`.
- **The shared cache.**
  - [VERIFIED: `third_party/xnu/bsd/vm/vm_unix.c:408-413`] The macOS kernel looks for the shared cache under `/System/Library/dyld/` first, then under the Preboot cryptex path.
  - [VERIFIED: `vm_unix.c:2414-2555`] It accepts a cache listed in a trust cache of type Cryptex1BootOS, Static or Engineering. Otherwise the cache must be root-owned and `SF_RESTRICTED`, unless SIP allows an unrestricted filesystem.
- **Cryptex grafting.**
  - [VERIFIED: `vfs_syscalls.c:595-736`] Grafting a cryptex needs an entitlement and APFS's `FSIOC_GRAFT_FS` with a manifest.
  - [VERIFIED: yzddmr6 `image/system-cryptex.sh:9-16`] yzddmr6 copies the SystemOS cryptex into a writable volume and links `Preboot/Cryptexes/OS` to `/`.
  - [CLAIM: ios-sweet `NOTES.md:168-170`] ios-sweet copies the cryptexes into an HFS+ root.
  - [VERIFIED: `docs/facts.md:145`] tvOS 16.6 has no cryptex: this is new ground for us.
- **An HFS+ root.**
  - [SPECULATION] A single-volume HFS+ root could boot, with real `/Users`, `/Applications`, `/Library` and `/private`, a `mount -P` shim (Q70), the cache in `/System/Library/dyld/`, and the Data and Preboot paths faked by links. `diskutil`, Spotlight's volume logic, updates and FileVault would degrade.
  - No comparable has shown an HFS+ macOS root. yzddmr6 uses APFS plus a union, and Apple's `apfs` kext is in the 13.5 collections (K1 would prelink it).

**Verdict: blocking without work, solvable in software. Precedent: yzddmr6 (macOS 27) and ios-sweet (iOS 16).**

## Wall 4 — no Secure Enclave: degrading, not blocking

- [VERIFIED: the 13.5 `vma2` collection] **Apple itself runs macOS 13 without a SEP**: its virtual Mac has no `AppleSEPManager`, and uses `AppleVPKeyStore` and `AppleVPCredentialManager` instead.
- [VERIFIED: Apple Platform Security, FileVault page] On Apple silicon, FileVault keys live in the SEP. FileVault, hardware passkeys and Touch ID are therefore lost.
- What yzddmr6 needed in place of the SEP:
  - [VERIFIED: yzddmr6 `drivers/common/platform/KeyStoreStandIn.cpp:1-14`] a software `AppleKeyStore`;
  - [VERIFIED: yzddmr6 `tools/build:1305-1308`; `CHANGELOG.en.md:176`] `acm_fastsim=1`, without which System Settings rejected correct passwords;
  - [VERIFIED: yzddmr6 `image/seed_settings.py:197-203`] SecureToken turned off.
- [VERIFIED: `docs/facts.md:435-453,484`] We already have a software key store (0062) and a system keybag of ours (Q94) for tvOS.
- [VERIFIED: support.apple.com 102861 and 103265] Ventura supports Intel Macs with no T1 or T2 chip, so macOS 13 runs without a SEP as a product, on x86_64.

## Wall 5 — activation: not in the booted system's way

- [VERIFIED: support.apple.com HT212030; Apple Platform Security PDF] Apple silicon Macs do have an activation gate. After an erase in recoveryOS the Mac must activate online, and without a certified UIK it cannot create a LocalPolicy.
- [SPECULATION] That gate lives in recoveryOS and in the LocalPolicy that LLB and iBoot check. Our loader runs neither, so it never meets the gate.
- [VERIFIED: yzddmr6 `tools/build:1303`; `image/seed_settings.py:159-171,216`] In the booted system, yzddmr6 refuses to exec `mobileactivationd`. It seeds `.AppleSetupDone`, `SkipSetupItems` and an administrator account, and reaches the desktop.
- [VERIFIED: `docs/facts.md:511-515`] tvOS is the opposite case: `lockdownd` and FairPlay block its Setup.
- **The brief's statement is therefore half right.** The booted userland has no blocking per-boot activation check that any comparable met. The hardware boot chain does have one, and we never run it.
- **Rejected under the project's rule** (zero contact with Apple's servers):
  - activation in recoveryOS;
  - installing through Virtualization.framework, which may personalise against Apple's servers [SPECULATION: not confirmed];
  - fetching a KDK;
  - letting `mobileactivationd`, `apsd`, `softwareupdated` and the account daemons reach the network.

  The road is a local Setup seed, the activation daemon denied, and no network until those daemons are fenced.

## Wall 6 — GPU and Metal: the closest of the hard walls

- **WindowServer needs a Metal device.**
  - [CLAIM: Snapintosh `docs/GUI-BOOT-ROADMAP.md:107-113`] On macOS 27, WindowServer waits 30 s for one, then aborts; SkyLight has no software-compositor path.
  - [VERIFIED: the 13.5 `vma2` collection; this Mac's `/System/Library/Extensions`] Even Apple's virtual Mac gets a Metal device, through `AppleParavirtGPUIOGPUFamily`.
- **The device need not have a GPU behind it.**
  - [VERIFIED: STATUS.md] Our own Metal device composed tvOS through `softpipe` under QEMU.
  - [SPECULATION] An `llvmpipe` fallback would work for macOS, slowly.
- **What macOS asks beyond tvOS.**
  - [VERIFIED: `docs/decisions/0013-g2b-metal-through-gallium.md:43-44`] Our tvOS device registers as `IOAcceleratorES`.
  - [VERIFIED: yzddmr6 `tools/build-support/graphics.py:33-47`; Snapintosh README] The comparables register through `IOAccelerator`/IOGPUFamily.
  - [VERIFIED: yzddmr6 `tools/build-support/drivers.py:222-238`; `CHANGELOG.en.md:12`] The display driver must subclass `IOMobileFramebuffer` with the build's exact ABI, and get SkyLight's swap records right.
  - [VERIFIED: yzddmr6 `metal-app-compat.patch:320-333`] yzddmr6 answers `MTLGPUFamilyApple1` to `Apple3` and reports `Mac2` only to browsers.
- [SPECULATION] macOS 13 asks less than macOS 27. An Apple2/3-class device on V3D 7.1 is plausible; framebuffer fetch on V3D is the item to check first.

## Wall 7 — the desktop userland: long, but already mapped

yzddmr6's changelog lists, release by release, what a desktop needed after the kernel and the GPU [VERIFIED: yzddmr6 `CHANGELOG.en.md`, lines cited by a subagent]:
- 0.1.x: Setup skipped and auto-login, paged GPU memory, `acm_fastsim`, `usermanagerd`;
- 0.1.2: the 1970 clock, NVRAM persistence, a per-device identity;
- 0.2.x: library validation off, the work-interval privilege, xHCI interrupts;
- 0.4.0: `EVFILT_WORKLOOP`, a keybag for `bluetoothd`;
- 0.6.x: the Metal bundle in `/System/Library/Extensions`, `MTLCompilerService`, `nullfs`, a read-only `SysCfg` for Safari, the `IOMFBSwapRec` offset.

Snapintosh adds two more [CLAIM: Snapintosh `docs/GUI-BOOT-ROADMAP.md:159-214`]: the time-sync clock, and Accelerate's AMX paths, which crashed until AMX was reported absent.
[SPECULATION] Our kernel never reports AMX, as 1.7 shows.

**Verdict: degrading. A known list of a few dozen items, each solved once elsewhere.**

## Wall 8 — the Pi 5's peripherals

- [VERIFIED: `docs/open-questions.md:45`; `docs/research/2026-12-06-pi5-storage-pcie-rp1.md:173-177`] USB is behind RP1: two DWC3 xHCI blocks inside RP1's PCI window, with MSI-X interrupts through `mip0`.
- [VERIFIED: the 13.5 collections] `AppleUSBXHCIPCI` is in them.
- [VERIFIED: its `Info.plist`, on this Mac's macOS 27] It matches the PCI class of an xHCI function.
- [SPECULATION] RP1's controllers are not PCI functions of that class, so a glue driver over `AppleUSBXHCI` is needed. [VERIFIED: yzddmr6 `collection.py:17-22`] yzddmr6 built `PianoDwc3`/`PianoXhciHost` for the same reason.
- [VERIFIED: `docs/decisions/0014-pcie-and-rp1.md`] The PCIe and RP1 work (gates G3a to G3f) is the same for tvOS and macOS.
- [SPECULATION] The Cadence GEM Ethernet needs a driver of ours either way.
- **macOS-only items.**
  - [VERIFIED: yzddmr6 `boards/erhai/board.toml:9-56`] A Mac identity: `model`, `board-id`, serial, MLB, `unique-chip-id`.
  - [CLAIM: yzddmr6 `droidvm/0042…patch`] CoreAudio assumes a 24 MHz timebase. [VERIFIED: `docs/facts.md:74`] The Pi 5's counter runs at 54 MHz.
  - [VERIFIED: yzddmr6 `seed_settings.py:41-46`] `watchdogd`, `PerfPowerServices` and `AppSSODaemon` are turned off.
- [VERIFIED: `docs/facts.md:391`] The card reads at 4,107 KiB/s by PIO today. A root of 10 GiB or more makes the card's DMA (G3f), or an NVMe disk, effectively mandatory.

## The 4 GB of RAM: the fourth brake, not the first

- [VERIFIED: `docs/facts.md:77-78`] The bench kernel manages about 3.9 GiB (255,606 free pages of 16 KiB).
- [CLAIM: Apple's VM sample code, via a mirror; VERIFIED: https://www.qemu.org/docs/master/system/arm/vmapple.html] Apple's sample sets a 4 GB baseline for a macOS VM, and QEMU's `vmapple` example gives a macOS 12 guest 4 GB.
- [VERIFIED: support.apple.com 111883] No Apple silicon Mac shipped with less than 8 GB.
- [CLAIM: yzddmr6 `tools/build:1228-1235`] A macOS desktop writes 1.5 to 1.8 GiB to its Data volume in its first ten minutes.
- [VERIFIED: `docs/facts.md:497`] Our root keeps its writes in RAM (`dtv_cow`), capped at a quarter of memory.
- [SPECULATION] **That is where 4 GB bites:** the in-RAM write layer cannot hold a macOS session, so the root must write to its storage. With writes on the card and the in-memory compressor (`vm_compressor=2`, as yzddmr6 sets), a 1080p desktop and Finder should fit. Safari will thrash with no swap. An 8 or 16 GB Pi 5 removes this brake without code.

## State of the art

The table separates what each project demonstrates from what it only claims. It also records whether its cores have PAC, which decides what it proves for the A76. Rows read by the prior-art subagent through `gh api` and public pages are marked (a); the main session re-read the ones marked (m).

| Project | Cores; PAC? | Reached | Evidence | What it proves for a non-PAC A76 |
|---|---|---|---|---|
| [`ry-diffusion/Bergamota`](https://github.com/ry-diffusion/Bergamota), a fork of `dipa-studio/ios-sweet`, MIT, pushed 2026-11-28 (m) | Snapdragon 845 (A75 + A55, ARMv8.2); **no PAC** | **the unmodified arm64e userland of iOS 18.7.8 (iPhone XR) to SpringBoard**, CPU rendering | [CLAIM: README] one Reddit photo; the rewrite tool (Renegade) is public | **The only on-device precedent of Apple's arm64e running without PAC, by static rewrite** |
| [`Cam396/ProjectMalum`](https://github.com/Cam396/ProjectMalum), MIT, 25 commits, 2026-11-16 to 12-09 (a) | Pi 5 (A76); no PAC | [CLAIM] macOS 27.2.1 to an Aqua desktop with V3D Metal | framebuffer PNGs only, no logs in the tree, no video, no image | A design, not a proof (below) |
| [Snapintosh](https://github.com/Snapintosh), 112 commits, MIT (a) | Snapdragon X2 Elite (Oryon); **PAC present** (APA3 = 5, GPA3 = 1) but no 16 KiB granule | [CLAIM] stock macOS 27.0 to the desktop with Adreno Metal | full source; a photo gallery; a third-party Surface port | Nothing about PAC; its EL2 layer answers 16 KiB pages and SPTM/TXM (1.5) |
| [UniXNU](https://github.com/UniXNU/UniXNU), 1,152 commits (a) | Qualcomm; its arm64e profile **requires FEAT_PAuth** | [VERIFIED: `docs/porting/arm64e.md:39-42`] macOS 27.3 "in development" on SM8550 | code and docs | Devices without PAC stay on arm64 iOS 16 / iPadOS 17 [VERIFIED: `devices.toml:1010-1020`] |
| [`lopro104/UniXNU-bcm2711-common`](https://github.com/lopro104/UniXNU-bcm2711-common), 4 commits (a) | Pi 4 (A72, ARMv8.0); no PAC | a panic on the EMMC2 node | a device tree and a config | Under UniXNU's rule, only an arm64 iOS target |
| [`yzddmr6/onepluspad-2pro-macos`](https://github.com/yzddmr6/onepluspad-2pro-macos), 545 commits (a) | SM8750 (Oryon); **native PAC** | macOS 27.3 beta to the desktop, EL1 under Gunyah, 4 KiB pages | photos, 16 releases, a detailed changelog | The map of walls 3 to 8, crossed with PAC hardware |
| [`AFK-surf/xnulinux`](https://github.com/AFK-surf/xnulinux), 395 commits (a) | the host **must have FEAT_PAuth**; `fki.ko` refuses a host without it | [CLAIM] WindowServer, Finder and Safari at EL0 | screenshots | Excludes non-PAC hosts by design |
| [`dvg987/twilight-xnu`](https://github.com/dvg987/twilight-xnu), 40 commits (a) | S905X5M (A55, ARMv8.2); no PAC | tvOS 16.5 (A10X userland, arm64) | two photos, [CLAIM] Metal and HEVC | Our own road (non-PAC tvOS) works elsewhere |
| [Inokinoki PR #15](https://github.com/Inokinoki/xnu-bcm2837-hackintosh/pull/15) (a) | QEMU raspi3b (A53); no PAC | iOS 16.7 (A11, arm64) to the lock screen and Settings | nothing run on hardware | Nothing about PAC; a 16K→4K signature shim |
| [tansanrao, xnu-on-pi](https://tansanrao.com/writing/2026/12/xnu-on-real-raspberry-pi-5) (a) | Pi 5 (A76) | an open-source Darwin userland: `launchd`, `zsh` | serial excerpts | XNU boots on BCM2712; no Apple binary involved |
| [`anurodhp/xnu-iokit-pi3`](https://github.com/anurodhp/xnu-iokit-pi3), 1,087 commits (a) | Pi 3B (A53) | Darwin 20.3 + GNUstep/X11 desktop | three SD-image releases | Road C is viable; not macOS |
| [`SongXiaoXi/Reductant`](https://github.com/SongXiaoXi/Reductant) (a) | iPhone 7 Plus (A10); no PAC | [CLAIM] runs macOS binaries | a Geekbench run with no baseline | Runtime trap-and-patch exists in code |

**ProjectMalum, read in depth (a).**
- **The kernel half.** It rewrites one instruction for one over a hardcoded range of one kernel collection: RETA*→RET, BRA*/BLRA*→BR/BLR, PAC/AUT/XPAC→NOP, PACGA→zero, and SB, TLBI-range and DIT neutralised [VERIFIED: `malum-xlate/malum_xlate.py:18-63`].
  - LDRAA/LDRAB are not rewritten [VERIFIED: l.37-38]. Its own audit nonetheless counts them as handled [VERIFIED: `malum_audit.py:69-84`].
- **The user half.** It rewrites on first trap: a hook in `sleh_synchronous` rewrites the whole 16 KiB code page in place on its first undefined-instruction fault, then re-runs the instruction [VERIFIED: `malum_el1_shim.c:377-399`]. It emulates LDRAA, FJCVTZS, LDAPUR and SHA-3 on every trap [VERIFIED: l.430-555].
  - [SPECULATION] Rewriting on first trap is complete by construction, and costs about one trap per code page. It ignores section boundaries, so constant data that shares a page with code can be corrupted. Its own design document calls for a section-bounds table (§7.2) that the shim does not implement.
- **Red flags.**
  - [VERIFIED: README; Raspberry Pi documentation] It claims "16 QPUs @ 1.0 GHz" for a "12-core VideoCore VII" at 960 MHz.
  - [VERIFIED: commit `105f4dca`] A launch figure of 246.4 GFLOPS was later "calibrated".
  - [VERIFIED: gh api] The macOS 27 work lands in one commit of +27,024 lines on 2026-12-07.
  - [VERIFIED: tree] Logs cited by its documents are absent.
- [SPECULATION] **Verdict:** a coherent design, partly careful (correct encodings, a GIC-400 MMIO shim), that nobody has reproduced. It is a road to read, not a proof.

**PAC trap emulation, measured anywhere: none found** [SPECULATION: negative search by a subagent].
- The community threads propose an undefined-instruction handler without numbers [CLAIM: r/hackintosh, nhtshot 2026-06-21 and TheNullDeref 2026-07-07; InsanelyMac thread 363213].
- Bergamota reports only the cost of its offline rewrite: 38 s of scan and about 45 s over 2,378 MiB of code [CLAIM: `docs/IOS18_PORT.md:246-249`].
- The dynamic rates of section 1.3 are therefore, as far as this study found, the first measured anywhere.

**Apple and the Raspberry Pi, history** [CLAIM: Hacker News 18644905 (2018) and 25064593 (2020), read through the Algolia API].
- Apple's public arm64 XNU sources of 2018 carry a `BCM2837.h`, dated 2016 in its header.
- Commenters (beltex, saagarjha, Siguza, my123) disagree on why, and on whether 2017 sources had it already.

## Strategies compared

| Strategy | PAC | Kernel | Speed of user code | Main risk | Verdict |
|---|---|---|---|---|---|
| S1: trap and emulate only | every authenticated branch traps | ours | 4×–29× slower (1.3) | unusable for a desktop | fallback only |
| S1b: rewrite each code page on its first trap (ProjectMalum) | rewritten lazily, in place | ours or Apple's | ≈ native after warm-up | data sharing a page with code; pages already validated by code signing | a variant of S2, to compare in M0 |
| **S2: static rewrite + K1** (our XNU as MacOSX + Apple's kexts rewritten) | rewritten once, 99.9993 % one for one | ours, macOS-flavoured | ≈ native | the closed kexts' ABI against our build; semantic corners (1.4) | **dominant** |
| S3: static rewrite + K2 (Apple's `vma2` collection rewritten) | rewritten, kernel included | Apple's | ≈ native | rewriting Apple's exception vector; a device tree that mimics `AVPBooter`; kexts with no KDK | radical alternative |
| S4: an EL2 hypervisor (Snapintosh-style) | still needs S1 or S2 | Apple's stock | as S1 or S2, minus the cost of EL2 | brings nothing without PAC hardware (1.5) | rejected on the A76 |
| S5: Road C, Darwin + GNUstep/X11 | none (open-source userland built arm64) | ours | native | not macOS | out of the brief's scope |
| S6: other hardware with PAC and 16 KiB pages | native | stock or ours | native | not a Pi 5 | V5 |

## Costs and the critical path

Estimates in person-days of an engineer qualified in XNU and AArch64 (8 h days). [SPECULATION: each range is a judgment, anchored on the size measured above and on how long the comparables took per item.]

| Work | Person-days | Shared with tvOS? |
|---|---:|---|
| W1: static rewriter (Mach-O, kernel collection, split cache), branch islands for the 92 loads, tests — Bergamota's Renegade (MIT) is a starting point for the user half | 5–15 | no |
| W1: kernel — arm64e graded on V8, `ptrauth_disabled`, code-signing policy or our trust cache, EL0 trap fallback | 10–15 | no |
| **W1: the M0 gate** — 13.5's `dyld`, `libSystem` and `/bin/ls` run on our kernel under QEMU `-cpu cortex-a76` | 5–10 | no |
| W3: a MacOSX-platform BCM2712 kernel, the 78 patches carried over | 15–30 | partly |
| W3: Apple's closed kexts rewritten and prelinked (APFS, IOSurface, IOGPUFamily, AMFI, Sandbox, IOMobileGraphicsFamily …) or stood in for | 20–40 | no |
| W3: the root — cryptex placement, Data layout, firmlinks, trust caches, root authentication | 10–20 | no |
| Storage writes and DMA (G3f) | 10–20 | yes |
| W4: SEP stand-ins (key store, credential manager, SecureToken) | 5–10 | partly |
| W5: local Setup seed, activation daemon denied | 2–5 | no |
| W6: a macOS Metal device on V3D (IOGPU/IOAccelerator, IOMFB swaps, feature set) | 30–60 | partly |
| W7: the desktop triage (WindowServer, loginwindow, Finder, Dock, daemons) | 20–40 | no |
| W8: PCIe/RP1, xHCI glue, HID, GEM Ethernet | 30–60 | yes |
| **Total to a usable desktop** | **≈ 160–325** | ≈ 70–140 shared |

**The critical path** runs:
1. the M0 gate (PAC rewritten and proven on `dyld`);
2. the MacOSX-platform kernel with Apple's kexts rewritten;
3. a cryptex-shaped root on writable storage;
4. a Metal device WindowServer accepts;
5. the desktop triage.

RP1 (input, network) runs in parallel and is shared with tvOS.
A macOS 13.5 shell on our kernel under QEMU is milestone 1 (about 60–115 person-days). A WindowServer frame on HDMI is milestone 2 (another 60–120).

## Verdicts

**V1 — Is a real macOS feasible on the Pi 5, at EL1 or EL2, and by which strategy?**
- **At EL1: feasible in principle, unproven for macOS.** The same static rewrite brought iOS 18's arm64e userland to SpringBoard on an ARMv8.2 core (Bergamota, self-reported). No feature the A76 lacks is required at run time:
  - 99.9993 % of the PAC sites have a one-for-one replacement;
  - the ARMv8.3+ instructions sit mostly behind capability bits our kernel already clears;
  - 16 KiB pages are native;
  - `xnu-8796` needs no monitor.
- **At EL2: no gain on this core.**
- **The dominant strategy is S2**: static rewrite of the userland and of Apple's kexts, our kernel built as MacOSX, a trap fallback at EL0 for JIT and stragglers.
- The M0 gate turns "in principle" into a fact or into a documented impossibility.

**V2 — Cost per wall and critical path.** About 160 to 325 person-days to a usable desktop, 70 to 140 of them shared with tvOS. M0 is the first 20–40 (table above).

**V3 — Performance with PAC trap-emulation.**
- **Kernel alone: 1×.** Our kernel has no PAC instruction. Apple's arm64e kexts trapping at EL1 are not a workable road.
- **System: 4×–29× slower user code** (measured rate 1.5 % to 2.1 %, scaled 2.3 % to 3.3 %, at 150–700 cycles per trap), and 120×–280× through `SIGILL`.
- **With a static rewrite: about 1×**, plus rare traps.

**V4 — The best macOS version to target: 13.5 (22G74).**
- Its kernel is our tree (`xnu-8796.141.3`).
- It has no SPTM, TXM or exclaves (`xnu-10063+` has them).
- Its cache fits the 4 GiB shared region (3.31 GiB; macOS 27's spans 7.4 GB).
- It uses slide info v3 only, and objc4-876 has no `pacga` hash.
- Apple's own virtual-Mac kexts of 13.5 already speak GICv2 and PSCI and live without a SEP.

**V5 — If the A76 had been a no: the minimal hardware, and what carries over.**
- What is needed is a core with FEAT_PAuth and the 16 KiB granule. [CLAIM: Arm Architecture Reference Manual] FEAT_PAuth is mandatory from Armv8.3, so every Armv9 core has it.
- [VERIFIED: Snapintosh] The Snapdragon X2 has PAC but no 16 KiB granule, which costs an EL2 layer.
- [SPECULATION] An Armv9 core of Arm's own design with a 16 KiB granule (Cortex-A710/A720 class) is the minimal target. Its TRM must be checked for the granule before buying a board.
- What carries over:
  - the loader, the ADT writer, the payload tooling and the bench;
  - the macOS userland work (walls 3 to 7);
  - the Metal-over-Mesa approach, if its GPU has a Mesa driver.

  The rewriter is no longer needed. The Pi-specific drivers (SDHCI, V3D, RP1) do not carry over.

**V6 — Go or no-go, against finishing tvOS and against Road C.**
- **Go for the M0 gate alone.** It is bounded at 20–40 person-days, decisive, and needs no hardware. Start it from Bergamota's Renegade (MIT), and compare static and first-trap rewriting there.
- **No-go on a macOS programme until tvOS's gates close.**
  - About 40 % of macOS's cost (storage writes, PCIe/RP1/USB, half of the GPU work) is work tvOS needs anyway, and it is better spent there first.
  - The other 60 % is macOS-only and has no product goal behind it yet.
- **Road C (Darwin + GNUstep/X11)** reaches a desktop sooner, but it is not macOS, and the brief rules it out as an answer.

## What this study could not verify

- That a rewritten `dyld` and cache actually run. That is the M0 gate itself.
- The cost of one emulated trap measured on the board. The figures come from L4Re and UnixBench.
- Execution rates of macOS UI code: the plugin measured tvOS's boot, not a macOS desktop.
- Which of the 789 `fjcvtzs` and other ARMv8.3+ sites run without a capability check.
- Whether macOS 13's `dyld` honours `ignition_level` as iOS 16's does, and whether SkyLight 13 has a software compositor.
- Whether the A76 revision of the Pi 5 (r4p1) differs from the r3p1 TRM read.
- Ventura's measured idle memory on a desktop of this size.

## Sources

- **Apple, read locally:** `UniversalMac_13.5_22G74_Restore.ipsw` (SHA-256 `a42a5ba126a4a35bae9f3dcd64565abc2232e9f3954c658cf5cab5bd92f9d191`): `096-63007-081.dmg` (OS), `096-62994-081.dmg` (`Cryptex1,SystemOS`), `kernelcache.release.vma2` and `.mac14g` (`KernelManagement_host-354.140.3`). This Mac's macOS 27.0.1 (`/usr/lib/dyld`, `/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld`).
- **This repository:** `third_party/xnu` (`xnu-8796.141.3` + patches): `osfmk/arm64/cpu.c`, `bsd/dev/arm/kern_machdep.c`, `bsd/kern/kern_exec.c`, `osfmk/arm64/sleh.c`, `osfmk/mach/shared_region.h`, `osfmk/vm/vm_shared_region.c`, `osfmk/arm/commpage/commpage.c`, `bsd/vm/vm_unix.c`, `bsd/kern/kern_csr.c`, `bsd/kern/bsd_init.c`, `config/MASTER.arm64.MacOSX`, `config/MASTER.arm64.bcm2712`; `docs/facts.md`, `STATUS.md`, `docs/decisions/0003`, `0013`, `0014`, `docs/research/2026-12-06-*`, `2026-12-07-oneplus-pad-2pro-macos.md`, and DarwinTV's scan of the ecosystem of 2026-12-09.
- **Local clones of `make refs`:** `yzddmr6_onepluspad-2pro-macos` (`f0fa2ca`), `UniXNU__UniXNU`, `lopro104_UniXNU-bcm2711-common`, `dipa-studio_ios-sweet`, `Inokinoki_xnu-bcm2711-hackintosh`, `tansanrao_xnu-on-pi`, `oosexgang__hakios-xnu-kernel`.
- **Public:**
  - Arm Cortex-A76 TRM 100798 r3p1;
  - LLVM `AArch64InstrInfo.td`, `AArch64Processors.td` (llvmorg-19.1.0); clang's PointerAuthentication documentation;
  - QEMU `pauth_helper.c`, `translate-a64.c` (v9.1.0);
  - L4Re performance page; OSADL Pi 5 UnixBench page;
  - apple-oss-distributions: `objc4-876` and later, `dyld-1066.10`, `libplatform-288`, `libdispatch`, WebKit;
  - Apple Platform Security (FileVault, operating-system integrity, boot policy); support.apple.com HT212030, 102861, 103265, 111883;
  - Cai et al., USENIX Security 2023;
  - the Snapintosh repository (`940eeb9`); `ry-diffusion/Bergamota` (README, read through `gh api` on 2026-12-09); `Cam396/ProjectMalum`, read through `gh api`;
  - QEMU `vmapple` documentation;
  - Apple Developer Forums thread 652340.
