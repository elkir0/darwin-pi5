---
title: M2 — from the single-user shell to a multiuser boot, and the two walls that stop it
date: 2026-12-10
kind: research
sources: macOS 13.5 (22G74) restore image, read-only at /private/tmp/m1cryptex; this repository; QEMU 11.1.0 `virt,gic-version=2 -cpu cortex-a76 -smp 4 -m 6G -nic none`; the bench of M1 in `~/dev/scratch/m1/`, the M2 bench in `~/dev/scratch/m2/`
confidence: every claim is tagged [VERIFIED: source], [CLAIM: who, where] or [SPECULATION: reasoning]
---

# M2: launchd leaves single-user, runs eleven boot tasks, and stops at the FIPS self-test

Mission M2 of [the report of 2026-12-09](2026-12-09-real-macos-on-pi5.md), after
[M0](2026-12-10-m0-first-attempt.md) and [M1](2026-12-10-m1-shared-cache-and-launchd.md) left a root
shell in single-user mode.

Verdict up front:
**S0 passed** — the six holes M1's note ended with are closed, five with a measurement and one with
a correction of the record.
**S1 answered, not passed** — the userland device node for the root device was already there; what
fails is a second open of it, and Apple's `fsck_hfs` reads the volume through the raw node and
reports `volumeType is 0`.
**S2 blocked** — launchd does leave single-user, runs eleven boot tasks, and panics at the twelfth,
`fips`: `cc_fips_test` runs, every algorithm test passes, and its integrity check fails with
`-74` (EBADMSG) on a MAC of Apple's that this session cannot place. **The cause is not
established**, and what this note first said about it — that the failure was not the rewrite of
corecrypto — is [retracted below](#the-fips-wall-at-the-instruction-and-at-the-value), with the
measurement that shows the experiment behind it measured nothing.
**S3 not reached** — with no job set loaded there is no daemon to count and no `launchctl` to run;
the LaunchDaemon of ours is in the root and untested.

The next step is **not** W3 on the strength of what is written here: one wall is platform-shaped
(`mount-phase-2`, an APFS volume group), the other is an unmeasured value, and
[the section that argued for W3](#is-the-next-step-w3) now says which of its two points survives.

### The rule this note works under

**An edit counts only when its bytes are in the image the guest booted.** A cache directory, a staging
tree and a boot image are three different things, and only the third is read by QEMU; an experiment
whose subject lives in the first is an experiment on the host's disk. The session that wrote this
note's first version restored corecrypto in the cache directory, booted images built hours earlier
from a tree that still held the rewritten cache, and concluded from an unchanged MAC that the rewrite
was innocent. Two things now make the rule mechanical rather than a promise:
`tools/rootimage/build.py` writes an image from a cache directory it is given (and never overwrites
one), and `tools/rootimage/fingerprint.py`, called by the bench before QEMU starts, prints the
SHA-256 of the six corecrypto code sections *as the image holds them*. A boot whose log does not
carry that line proves nothing about corecrypto.

## S0 — the known holes, closed

### S0.1 The `ldraa`/`ldrab` decoder, and the number it had hidden

- [VERIFIED: host clang 21, `-target arm64e-apple-darwin`, `otool -s __TEXT __text`, 2026-12-10]
  The four encodings of the family are `ldraa x0,[x1]` = `0xF8200420`, `ldraa x0,[x1,#-8]` =
  `0xF87FF420`, `ldrab x0,[x1,#8]` = `0xF8A01420`, `ldrab x0,[x1,#-8]` = `0xF8FFF420`; the two-at-the-
  edge forms are `ldraa x0,[x1,#2040]` = `0xF82FF420` and `ldraa x0,[x1,#-2048]` = `0xF8700420`.
  Bits 31-24 are `0xF8`, **bit 23 is the key** (0 = A, 1 = B), **bit 22 the sign of the offset**,
  bit 21 is 1, bits 20-12 are imm9 scaled by 8, bits 11-10 are `01`. Both forms load eight bytes;
  `ldrab` is not a byte load.
- [VERIFIED: the same assembler output] The family mask the tool and patch 0084 used,
  `0xFFE00C00`, keeps bits 23 and 22, so only `ldraa` with a positive offset and `ldrab` with a
  negative one were recognised. The mask that matches all four is **`0xFF200C00` against
  `0xF8200400`** — the mission's `0xFFA00C00` keeps bit 23 and would still have lost half the
  family [VERIFIED: `0xF8A01420 & 0xFFA00C00 = 0xF8A00400`].
- [VERIFIED: `python3 -m tools.pacstrip.cache ~/dev/scratch/m1/cache --check --jobs 8`] Recounted
  over the 6,585 instruction sections of the 13.5 cache: **7,687 words of the family**, of which
  **7,670 with key A and a negative offset, 3 with key B and a negative offset, 6 with key A and a
  positive offset, 8 with key B and a positive offset**; 60 lie beyond the LDUR range and have no
  one-for-one equivalent. The M1 note's "9" and the brief's "7,676" are both superseded: the brief's
  7,670 negative-offset words are exactly the (A, negative) class, and the six the old classifier did
  see are the (A, positive) ones.
- [VERIFIED: `tests/test_pacstrip.py`, 43 tests] The four encodings, the two edges, the family mask
  and a control (`ldur` is not in the family) are tests; `make check` is green.
- [VERIFIED: patch 0088, `xnu-8796.141.3-…-g60f0f08`] The EL0 fallback of patch 0084 reads the same
  four forms, and nothing else, as `ldur` with the key and the sign folded into the offset.

### S0.2 The v8.3+ classes, made visible

The M1 note's `v83=0` was an artefact of the scan's pre-filter, not a property of the cache: [VERIFIED:
`tools/pacstrip/cache.py` before this session] only words whose top byte was `0x9A, 0xD5-0xD7, 0xDA`
or `0xF8` reached the classifier, and none of the v8.3 classes has one of those.

- [VERIFIED: `python3 -m tools.pacstrip.cache ~/dev/scratch/m1/cache --census`] With the classes
  decoded and the pre-filter widened (`0x19, 0x1E, 0x59, 0x6E, 0x99, 0xCE, 0xD9` added), the same
  6,585 sections hold:

  | Class | Words | Where they are (top images) |
  |---|---|---|
  | `0xCE` — SHA-512, SHA-3, SM3, SM4 | 2,527 | ActionKit 454 + its iOSSupport copy, libwebrtc 150, BootabilityBrain 144, **dyld 144**, libMobileGestalt 144, **libcorecrypto 144**, **libcorecrypto_noasm 144** |
  | `fjcvtzs` | 789 | JavaScriptCore 442 + 327, WebCore 10 + 10 |
  | `stlur` | 86 | ActionKit 39 + 39, libsystem_m 8 |
  | `ldapur` | 61 | ActionKit 29 + 29, libsystem_m 3 |
  | `fcmla`/`fcadd` | 15 | ActionKit 6 + 6, MediaToolbox 1, BookKitFoundation 1, libsystem_m 1 |

- [VERIFIED: `llvm-mc -disassemble` of four words read from libcorecrypto's `__text`] The `0xCE`
  class is what it says: `0xCE7C83BB` is `sha512h q27, q29, v28.2d`, `0xCEC08020` is
  `sha512su0 v0.2d, v1.2d`, `0xCE78873B` is `sha512h2`, `0xCE7F88E0` is `sha512su1`.
- [VERIFIED: host clang] The classes' masks were derived from the assembler, not guessed, and two
  of the first guesses were wrong in a way the census caught: `fjcvtzs`'s old mask (`0xFFE00000`)
  also matched `fmov d0, d1` (`0x1E604020`), and the first `fcmla` mask (`0xFFC00000` against
  `0x6E800000`) also matched `sqrdmlah`/`sqrdmlsh` (`0x6E828420`/`0x6E828C20`, RDMA), which counted
  109,640 words instead of 15. The corrected masks are `0xFFFFFC00`/`0x1E7E0000`,
  `0xFFE04000`/`0x6E804000` and `0x3F600C00`/`0x19400000` (loads) or `0x19000000` (stores).
- [VERIFIED: the loader's banner, `~/dev/scratch/m2/work/m2-caps.log`] The core the guest runs on
  answers `isar0 = 0x0000100010211120`, `isar1 = 0x0000000000100001`. Against the field offsets of
  `osfmk/arm64/proc_reg.h`: AES = 2 (AES + PMULL), SHA1 = 1, **SHA2 = 1** (SHA-256, **no SHA-512**),
  CRC32 = 1, ATOMIC = 2, RDM = 1, FHM = 1, **SHA3 = 0**; DPB = 1, **LRCPC = 1**, **JSCVT = 0**,
  **FCMA = 0**.
- [VERIFIED: `osfmk/arm/commpage/commpage.c:373-470`] The kernel publishes exactly these bits to
  userland — `kHasFeatSHA3`, `kHasFeatSHA512`, `kHasFeatJSCVT`, `kHasFeatLRCPC`, `kHasFeatFCMA` —
  from `ID_AA64ISAR0_EL1` and `ID_AA64ISAR1_EL1`. It is the capability word where each class is
  gated, and the kernel does not mask it: on a core without the feature, EL0 sees 0 and reaches the
  instruction only if its library ignores the word — and Apple's own `libcorecrypto` is such a
  library: its `__text` holds 144 `0xCE` words each in `libcorecrypto` and `_noasm`, whatever the
  commpage says [VERIFIED: the census of §S0.2]. A gate a library ignores is not a gate.

Per class, with the measurement above:

| Class | Gated by | On this core | Decision |
|---|---|---|---|
| `ldapur`/`stlur` (147) | `ID_AA64ISAR1.LRCPC >= 2` | 1, **undefined** | **wrong in this note's first version** ("nothing to do; they execute"): LRCPC = 1 is `LDAPR`/`STLR` and nothing else, and the bare-metal probe below traps on both forms. Patch 0091 takes the 147 sites to the EL0 fallback |
| `fjcvtzs` (789) | `ID_AA64ISAR1.JSCVT` | 0, undefined | residual risk, JavaScriptCore only; no JavaScript in a text-mode boot |
| `fcmla`/`fcadd` (15) | `ID_AA64ISAR1.FCMA` | 0, undefined | residual risk, 15 words in five images |
| SHA-512 (2,527) | `ID_AA64ISAR0.SHA2 == 2` | 1, undefined | **residual risk with a named consequence**: `libcorecrypto` and `libcorecrypto_noasm` carry 144 each, and a SHA-384/512 digest through them is a SIGILL. Emulating SHA-512 at EL0 is not a decode of one instruction but a stateful block function; it is not in this mission |
| SHA-3/SM3/SM4 | `ID_AA64ISAR0.SHA3` | 0, undefined | residual risk, same space, no consumer found in the boot path |

A trap of any of these is not silent any more: the counter of patch 0089 names the class, the PC and
the word [VERIFIED: patch 0089].

- [VERIFIED: a bare-metal probe, `tools/bench/instruction-probe/`, run under QEMU 11.1.0 `-M virt` on
  2026-12-10, `-cpu cortex-a76` and `-cpu max` as the control] What this core actually executes,
  measured instead of read from a table: `ldapr`, `aese`, `sha256h`, `paciasp`/`autiasp` and
  `mrs S3_3_c4_c2_6` execute; `ldapur`, `stlur`, `fjcvtzs`, `sha512h`, `eor3`, `fcmla`, `ldraa`,
  `retab`, `mrs`/`msr S3_3_c4_c2_5` and `mrs S3_3_c4_c2_7` take a synchronous exception, which the
  probe's handler prints and skips. `FP`/`SIMD` is opened in `CPACR_EL1` first, so a trap below is an
  undefined encoding and not a disabled unit; under `-cpu max` every instruction of the list runs,
  which is the control that the probe itself is right. This is what makes the classes above a
  measurement rather than an inference from a feature register: the register said LRCPC = 1 and
  **two of the three RCpc forms trap anyway**, because `LDAPUR`/`STLUR` are what LRCPC = 2 names.
- The same probe adds two facts the rewrite already relied on: `paciasp`/`autiasp` are in the HINT
  space and execute as NOPs on a core without pointer authentication, while `retab` is not a HINT and
  traps; and the three `S3_3_c4_c2_5/6/7` state registers are not one class — `_5` and `_7` trap,
  `_6` runs. `tools/pacstrip` neutralises all three in the text it rewrites, and from patch 0092 the
  EL0 fallback does the same for the original text.

### S0.3 The counters of the fallback

- [VERIFIED: patch 0089, boot argument `dtvtrap=1`] One counter per class — `retaa/retab`,
  `braa/brab`, `blraa/blrab`, `ldraa/ldrab`, `pacga`, `pac/aut/xpac` — plus a class of its own for
  the words the fallback does not know, of which the first sixteen are printed with their PC and
  their word. The first hit of a class names itself; the whole table follows every 30 s of guest
  time, which is what a TCG boot needs to show a live count.
- [VERIFIED: every M2 boot log, `grep -c "dtv trap"` = 0] **No boot of this session needed the
  fallback once**: the rewrite covers the whole boot path, launchd, the boot tasks and `cc_fips_test`
  included. The counters are the measurement that will say so for the service set, when there is one.

### S0.4 The preemption-leak detector, and the Mach traps

- [VERIFIED: patch 0090, boot argument `dtvpreempt=1`] The check M1 ran by hand now lives in the
  tree at both return paths: the end of `unix_syscall()` (`bsd/dev/arm/systemcalls.c`) and, for the
  first time, after `mach_syscall()` returns in `osfmk/arm64/sleh.c`. A call that returns holding a
  preemption disable prints its kind, its number, its level and its pid; the first sixteen.
- [VERIFIED: every M2 boot log, `grep -c "dtv preempt"` = 0] No syscall and no Mach trap of these
  boots leaked one. `vm_fault()`'s `KERN_FAILURE` path is not reached by the stand-ins of M2.

### S0.5 The tvOS non-regression

**Not run, and that is a hole.** The tvOS root image of the G1a/G1b gates is not on this machine any
more: `~/dev/scratch/` holds `m0/`, `m1/` and `bergamota/`, and none of them carries the 2.5 GiB
root of tvOS 16.6 or the payload built for it [VERIFIED: `find ~/dev -name "*.img" -size +100M`].
Rebuilding it is `scripts/mktvosroot-g1b.sh` plus a prelink of the tvOS kernelcache, one to two
hours, and the session spent its budget on the walls below instead. The regression stands open:
patches 0083, 0086, 0087, 0088, 0089 and 0090 touch paths tvOS uses, and none of them has been
exercised against a tvOS root since 0082.

### S0.6 The `fips` boot task, in the M1c logs

- [VERIFIED: `~/dev/scratch/m1/work/m1-mac13.log`] In M1c the task never ran: `(fips) <Notice>: Doing
  boot task`, then `required boot task not present`, then `Boot task failed: fips - required boot task
  executable not found` and a panic. `/usr/libexec/cc_fips_test` was not in the pruned root.
- [VERIFIED: `~/dev/scratch/m2/work/s2-mu.log`, the multiuser boot of this session] It runs there,
  and the answer is in [S2](#s2-the-multiuser-boot-and-where-it-stops).

### S0.7 The record

- [VERIFIED: this commit] [The M1 note](2026-12-10-m1-shared-cache-and-launchd.md) carries an erratum
  with the two corrected numbers (the `ldraa` count and the v8.3 census).
- [VERIFIED: this commit] [The M0 note](2026-12-10-m0-first-attempt.md) names the hashes of the two
  patches as they stand now, `35f2620` and `f5252c7`, and says which commit each replaced.

## S1 — the root device, its node, and what a real `fsck` says

The mission's premise is that the root device has no userland node. It has two.

- [VERIFIED: `s1-fsck3.log`, `ls -l /dev` typed at the single-user shell] `brw------- 1 0 operator
  0x1000000 md0` and `crw------- 1 0 operator 0xb000000 rmd0`: major 1 minor 0 and major 11 minor 0,
  made by `devfs_make_node()` from `bsd/dev/memdev.c:686-709`. `/dev/console`, `null`, `zero`,
  `random`, `urandom`, `tty`, `ptmx`, `ptyp*`, `klog`, `oslog`, `pf`, `bpf*`, `fsevents` are there
  too. The M1 note's explanation of `fsck`'s exit 8 ("no `md0` node is registered") is wrong.
- [VERIFIED: same log] Apple's `/sbin/fsck` is a front end, not a checker: given a device it answers
  `fsck usage: fsck [-fdnypqL] [-l number]` and exits 22. The checker is `/sbin/fsck_hfs`, `hfs-751`.
- [VERIFIED: same log, `/sbin/fsck_hfs -n /dev/rmd0`] The real checker runs, prints
  `** /dev/rmd0 (NO WRITE)`, `** Root file system`, then **`volumeType is 0`** and exits **8**: it
  cannot read the volume header through the raw node. Its dump of the first 512 bytes is zeros,
  which is correct for an HFS+ volume (the boot blocks are zeros); the failure is at the volume
  header, 1,024 bytes in.
- [VERIFIED: same log, and `s1-fsck2.log`] The volume is not the problem: the same device read
  through the block path mounts, and every file of the root is served from it. [SPECULATION: the raw
  path of `mdevrw()` (`uiomove64()` with the `UIO_PHYS_*` flags when the device is physical, or the
  linear-map copy when it is not) is where the zeros come from; the block path `mdevstrategy()` uses
  `bcopy` and works. A patch that made `mdevrw()` copy through `phystokv()` changed nothing, because
  `IOKitBSDInit.cpp:763` registers the RAM disk with `phys = 0`, and was reverted rather than kept
  unverified.]
- [VERIFIED: `s2-mu.log`] `mount-phase-2` runs Apple's real `/sbin/mount` (renamed `mount.real` for
  the experiment of S2) and it fails at the same instruction:
  `GetMasterBlock: Error 16 opening /dev/md0`, `mount_hfs: error on mount(): error = -1`,
  `mount: / failed with 1` — **EBUSY**, from `vfs_mountedon()` in `spec_open()`'s `VBLK` case
  (`bsd/miscfs/specfs/spec_vnops.c:410`), which refuses any open of a block device that is mounted.
  The mount point it names is `/`: on a non-APFS root, phase 2 is a re-mount of the root, and the
  root is the device it would have to open.
- [VERIFIED: `s2-rw.log`, boot argument `dtv_root_rw=1`] A read-write root does not help: the kernel
  prints `dtv root: a RAM disk, mounted read-write (dtv_root_rw=1)` and `mount -P 2` fails the same
  way. The refusal is not about the mode, it is about the device being mounted.

So S1's two deliverables are: the real checker **runs** and its result is the named failure
`volumeType is 0` (exit 8), and `mount-phase-2` **runs with the real binary** and fails with
EBUSY at `vfs_mountedon()`. Neither is a stand-in; both are Apple's code refusing a root shape
macOS 13 does not expect.

## S2 — the multiuser boot, and where it stops

### Why launchd entered single-user in M1

It did not "enter" single-user on its own: the M1 boot asked for it.

- [VERIFIED: `m1-mac14.log`, the kernel's own `cmdline:` line] `debug=0xc serial=1 cpus=1
  keepsyms=1 -noprogress rd=md0 allow_static_exec -s` — the **`-s`** is in the boot arguments of the
  recorded milestone.
- [VERIFIED: same log, libignition's dump] `single user : 0x1`, and `(boot) <Notice>: Entering
  single-user mode.` follows.
- [VERIFIED: `m2-nos.log`, the same kernel and root without `-s`] `libignition: 1: single user :
  0x0`, `(system) <Notice>: entering ondemand mode`, then the boot-task list runs — and the machine
  panics at `mount-phase-2`, not at the shell. There is no spontaneous single-user mode; there was a
  boot argument.

### The boot tasks, counted

- [VERIFIED: `s2-mu.log`] Eleven tasks ran to completion before the wall, three were optional and
  absent, and the twelfth failed:

  | # | Task | Program | Result |
  |---|---|---|---|
  | 1 | `fsck` | a script of ours, `/sbin/fsck` (Apple's kept as `fsck.apple`) | 0, "skipped for the DarwinTV image" |
  | 2 | `mount-phase-1` | `/sbin/mount -P 1` | 0, `Not booted from APFS, skipping apfs_boot_util` |
  | 3 | `data-protection` | `/usr/libexec/init_data_protection` | 0, `No SEP present on this device` |
  | 4 | `detect-installed-roots` | launchd | `No cookie from system volume`, warnings, 0 |
  | 5 | `select-boot-mode` | launchd | `fsctl(APFSIOC_GET_DEV_BY_ROLE) error: 2`, 0 |
  | 6 | `commit-boot-mode` | launchd | `boot-mode committed: (null)`, 0 |
  | 7 | `auto-pivot-root` | launchd | 0 |
  | 8 | `allow-non-platform-code` | launchd | 0 |
  | — | `restore-datapartition` | — | optional, not present |
  | 9 | `mount-phase-2` | `/sbin/mount -P 2` | **exit 1**, `GetMasterBlock: Error 16` |
  | 10 | `enable-swap` | launchd | `swap enabled`, 0 |
  | 11 | `sandbox-enable-root-translation` | launchd | 0 |
  | 12 | `init-with-data-volume` | launchd | 0 |
  | — | `deferred_install` | — | optional, not present |
  | 13 | `fips` | `/usr/libexec/cc_fips_test` | **exit 230**, integrity check `-74` |

  The panic is launchd's own: `Boot task failed: fips - exited due to exit(230)`, `Panicking in 3
  seconds`, `panic(cpu 0 …): userspace panic: boot task failure: fips`.

### The FIPS wall, at the instruction and at the value

- [VERIFIED: `s2-mu.log`, `cc_fips_test`'s own lines] `cc_fips_test` loads, prints
  `[FIPSPOST][Module-ID] Apple corecrypto Module v13.0 [Apple silicon, User, Software, SL1]`, and
  runs nineteen self-tests. **Every algorithm test passes** — hmac, aes_ecb, aes_cbc, rsa_sig,
  ecdsa, ecdh, aes_ccm, aes_cmac, hkdf, pbkdf, drbg_hmac, kdf_ctr, aes_gcm, aes_xts, tdes_ecb,
  drbg_ctr, ffdh, rsa_enc_dec — and one fails:

  ```text
  fipspost_post_integrity:36: MAC generated: D03020A2CC41B7BBA3A755A31EF1030D317FB5BFA1FB9B63DF80EB12BAE47EFF
  fipspost_post_integrity:37:   In variable: CDDCC828CCDF75B7FF25F95C2ADD7BB673DC84CB5D9617D77680A4962B6D53D1
  fipspost_post:164: FAILED: fipspost_post_integrity: -74
  ```

  `-74` is `EBADMSG`. The aggregate `FIPS_POST` then returns `false`, the process exits 230, and
  launchd treats a failed required boot task the only way it can.
- **RETRACTED, 2026-12-10 (mission M2r): what stood here said the failure was not the rewrite of
  corecrypto, and that experiment measured nothing.** What was claimed: the instruction sections of
  `libcorecrypto.dylib` and `libcorecrypto_noasm.dylib` (851,620 bytes) were restored, then the whole
  span of the three corecrypto images (1,683,456 bytes), and the generated MAC stayed byte-identical
  (`D03020A2…47EFF`), so the integrity check had to hash something else. Why that could not happen:
  the bench of `~/dev/scratch/m2/boot.py` builds every boot image in `build_ram()` by copying
  `~/dev/scratch/m1/root-mac.img` into `<name>.ram.img` at offset 0x50000000; `root-mac.img` was
  written at 08:46:59 that day and rebuilt never; the restore edited `~/dev/scratch/m1/cache/`
  instead (last write 09:04:31), while `s2-fips.ram.img` had been written at 09:02 and
  `s2-fips2.ram.img` at 09:06, both from the untouched root. **The guest never read the restored
  bytes, so the invariance of the MAC was trivial.**
- [VERIFIED: `tools.rootimage.fingerprint`, this session; the output is appended to `s2-mu.log`,
  `s2-fips.log` and `s2-fips2.log`] The same sections, named: in `root-mac.img`, `s2-mu.ram.img`,
  `s2-fips.ram.img` and `s2-fips2.ram.img` alike, `libcorecrypto`'s `__text` sits at 0x72F86880 with
  SHA-256 `e71344a4cd01a0f1…` and its `__auth_stubs` at 0x72FF1C0C with `ff198397a63ab21a…` — the
  *rewritten* digests — against `ec2f7fe758af12ef…` and `0a7ac2610eb726cf…` in the pristine cache of
  the mounted restore image. Searching the whole 6 GiB of `s2-fips.ram.img` for the pristine
  sections finds none of the six.
- [VERIFIED: the same tool] How far the rewrite is from Apple's text: `libcorecrypto`'s `__text`
  holds **3,660 words that differ** (1,070 `retaa`/`retab`, 1,039 `mrs`/`msr` of the `S3_3_c4_c2_5/6/7`
  state, 973 `blraa`, 554 `pac*`/`aut*`, 24 `braa`), `_noasm` 3,624 and `_trace` 3,681, and the whole
  `__auth_stubs` section of each of the three is rewritten.
- **Where that leaves the wall: the cause of the failure is not established.** The rewrite remains
  the simplest explanation — a MAC taken over rewritten bytes is a different MAC — but nothing this
  session holds selects it over a sealed range that a boot does not reach, and the measurement that
  would decide between them does not exist yet. Mission M2r's palier 3 names the predicate with
  `otool -tv` before it boots anything.
- [VERIFIED: `strings -a /usr/libexec/cc_fips_test`] The binary carries `-N,--nointegrity` and
  `Bypass the integrity checks.` **Using it is the circumvention the mission forbids**, and it was
  not used: the self-test is not bypassed, and no expected value is recomputed.

### The root shape

- [VERIFIED: `s2-mu.log`] The root is the M1 one: one HFS+ volume, `/private/var`, `/private/etc`
  and `/private/tmp` real directories on it, `/etc`, `/var` and `/tmp` symbolic links, and
  `/System/Volumes/Data` an empty directory added this session. It boots to the twelfth boot task,
  which is further than a second RAM disk would carry it: `mount -P 2` would still open `/dev/md0`.
- [VERIFIED: the same log] The SystemOS cryptex is **not** needed by the boot-task list: the tasks
  that read it (`detect-installed-roots`, `select-boot-mode`) fail soft, and `dyld` serves every
  library from `/System/Library/dyld/`, as it has since M1. What is needed is a second *volume*, not
  a second cache.
- [CLAIM: this session's reading of `sandbox: launchd op 46` and `op 2`] A data volume would change
  nothing at `mount-phase-2` either: `vfs_mountedon()` refuses the device, not the mount point.

### What was added to the root, and what was not

The rule of the mission — add binaries on demand, keep the list — gives one line so far:

| Path | Why | State |
|---|---|---|
| `/System/Volumes/Data` (empty directory) | what a 13.5 boot expects at that path | added |
| `/System/Library/LaunchDaemons/com.darwintv.consolesh.plist` | the daemon of S3, a root shell on `/dev/console` | added, **never loaded** |
| `/sbin/mount.real` | Apple's `/sbin/mount`, kept for the shim | added |
| `/sbin/mount` | the shim of `tools/init/shim_mount.c`, answering 0 to `-P` and forwarding everything else | added, **stand-in** |

No daemon of macOS was added: the boot never asked for one.

## S3 — not reached

- [VERIFIED: `s2-mu.log`] No `service state:` line appears: launchd dies at `fips` before it loads
  the job set. There is therefore no `launchctl print system`, no `ps`, and no `launchctl list` to
  capture, and the ten-minute stability window has nothing to run in it.
- [VERIFIED: `/tmp/m2rw` before the run] The LaunchDaemon `com.darwintv.consolesh` — `RunAtLoad`,
  `/bin/sh -c 'exec /bin/sh -i < /dev/console > /dev/console 2>&1'` — is in the root and would give
  the console shell of S3 the moment the job set is reached. It is untested.

### Daemon by daemon

Nothing to tabulate: the job set was never loaded. The table the mission asks for stays empty, and
the reason is one line — `Boot task failed: fips - exited due to exit(230)`.

## The register of stand-ins

The kernel stand-ins of M2, with what removes each. Every one is behind a boot argument or a build
of a board, and every one is a patch of this series.

| # | Call or file | What macOS does | What ours does | Removed by |
|---|---|---|---|---|
| 0086 | `setaudit_addr()` | records the audit session of the process | accepts the record and records nothing | W3: the MacOSX platform configuration, which has `config_audit` |
| 0087 | `audit_session_self()` | hands the root audit session port | hands a port of the process's own | same |
| 0088 | the EL0 fallback of 0084 | no equivalent — a core with PAC executes the four forms | decodes the four `ldraa`/`ldrab` forms and does a copyin | W3, and **not** by `HAS_APPLE_PAC`: a Cortex-A76 has no pointer authentication at any exception level, so a platform kernel on this board keeps the fallback (retracted promise, 2026-12-10) |
| 0089 | the counters of the fallback | none | counts per class, prints, does nothing else | not a stand-in: a diagnostic, off unless `dtvtrap=1` |
| 0090 | the preemption check | none | prints a leak, changes nothing | not a stand-in: a diagnostic, off unless `dtvpreempt=1` |

The userland stand-ins, which are not kernel patches and are listed apart:

| Path | What macOS does | What ours does | Removed by |
|---|---|---|---|
| `/sbin/fsck` (M1) | checks the root with `fsck_hfs` | a `#!`/bin/sh script that says it skipped the check, exits 0 | W3 or a raw device that reads (S1) |
| `/sbin/mount` (M2, `tools/init/shim_mount.c`) | `-P 2` re-mounts the root of a volume group | answers 0 to `-P`, forwards everything else to `/sbin/mount.real` | W3: an APFS volume group, where the real `-P` has something to mount |

The stop-wire the mission sets — three new "security subsystem" stand-ins, or a daemon that fails
because the kernel is an embedded one — was not tripped: M2 adds no kernel stand-in at all, and the
daemon that fails is `cc_fips_test`, which fails on a *value*, not on a missing subsystem.

## Impossibilities, at the instruction

- [VERIFIED: `s2-rw.log`, `vfs_mountedon()` at `bsd/miscfs/specfs/spec_vnops.c:410`] **`mount -P 2`
  cannot re-mount its own root.** The open of `/dev/md0` is refused with EBUSY because the device is
  mounted; the mount point it wants is `/`; on a non-APFS root, phase 2 *is* that re-mount. A
  read-write root, a second device for `/System/Volumes/Data` and an empty `/etc/fstab` change
  nothing: the refusal is on the device.
- [VERIFIED: `s1-fsck3.log`] **`fsck_hfs` cannot read the volume header through `/dev/rmd0`.** It
  prints `volumeType is 0` and exits 8 while the same bytes serve the mount through the block path.
  The raw path of `mdevrw()` is the named suspect, not the volume.
- [VERIFIED: `s2-mu.log`] **The FIPS integrity check fails, and the range it hashes is unknown.**
  `MAC generated: D03020A2…47EFF` against `In variable: CDDCC828…53D1`, `-74`, exit 230: a required
  boot task, so the machine panics. Which bytes go into the digest is open (Q103), and the restores
  of this note's first version never reached the guest they were supposed to test.
- [VERIFIED: `s2-mu.log`] **launchd panics on a failed required boot task, and `fips` is one.** There
  is no "continue anyway": the only ways past are to pass the check or to bypass it, and the second
  is what `--nointegrity` is for and what this project does not do.

## Is the next step W3?

**Not on this evidence.** One of the two walls argues W3; the other is a value nobody has placed.

The mission says to conclude W3 if three new security stand-ins appear, or if a daemon fails because
the kernel is an embedded one. M2 adds **no** kernel stand-in, and the daemon that fails,
`cc_fips_test`, fails on a self-computed MAC, not on a call the kernel refuses.

The two walls were argued as properties of the *platform* macOS 13 boots on. One of them still is.

1. **`mount-phase-2` wants a volume group.** macOS 13 boots a sealed APFS system volume with a
   separate Data volume, and phase 2 re-mounts the former and mounts the latter. An HFS+ root has
   one device, and `vfs_mountedon()` says so. What removes the wall is an APFS driver and a volume
   group — the closed `AppleAPFS` kext, which only a MacOSX-platform kernel can link [CLAIM:
   the report §3.2, unchanged].
2. **The FIPS self-test does not argue W3, and the paragraph that said it did is retracted.** It said
   a kernel built with `HAS_APPLE_PAC` needs no rewrite, so `corecrypto` would run as Apple shipped
   it. Two things are wrong with that: a Cortex-A76 has no pointer authentication at any exception
   level [VERIFIED: the bare-metal probe of [§S0.2](#s02-the-v83-classes-made-visible), where
   `paciasp` executes as a HINT and `retab` traps], so a platform kernel on this board keeps the
   same static rewrite and the same fallback; and whether the MAC covers rewritten bytes is exactly
   what nobody has measured — the experiment that was meant to answer it never reached the guest
   (see [the retraction](#the-fips-wall-at-the-instruction-and-at-the-value)).

So the honest statement is narrower than the first version's: **`mount-phase-2` wants a volume group,
which is a platform property; the FIPS value is a question.** Until palier 3 of mission M2r names the
range that MAC covers, W3 is argued by the first wall alone.

What a session can still do inside M2, in order of cost:
1. Name the range the FIPS MAC covers, with `otool -tv` on `fipspost_post_integrity` and a reading of
   `cc_fips_IntegrityCheck` (hours, no boot needed), then
   [reproduce both MACs on the host](#s3-not-reached) before booting anything.
2. Make `/dev/rmd0` read, which is one of two paths in `mdevrw()` and one boot to prove.
3. Rebuild the tvOS root and run the non-regression of S0.5 (one to two hours of build, one boot).

## Sources

- Apple, read locally and never in the repository: `UniversalMac_13.5_22G74_Restore.ipsw`, its
  SystemOS cryptex mounted read-only at `/private/tmp/m1cryptex`, and the pruned root of M1 at
  `~/dev/scratch/m1/root-mac.img`.
- This repository: patches 0088, 0089 and 0090; `tools/pacstrip/rewrite.py` and `cache.py` with their
  tests; `tools/rootimage/build.py` and `fingerprint.py` with theirs; `tools/init/shim_mount.c`; the
  bare-metal probe of `tools/bench/instruction-probe/`.
- The M2 bench, outside the repository: `~/dev/scratch/m2/boot.py` (the serial line on a Unix socket,
  `-nic none`, 6 GiB, `-cpu cortex-a76 -smp 4`) and the logs it wrote in
  `~/dev/scratch/m1/work/`: `m2-caps.log`, `m2-nos.log`, `s1-fsck2.log`, `s1-fsck3.log`, `s2-rw.log`,
  `s2-mu.log`, `s2-fips.log`, `s2-fips2.log`.
- QEMU 11.1.0, host macOS 27.0.1, Xcode 27.2.
