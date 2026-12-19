---
title: M1 — the shared cache rewritten and mapped, /bin/ls on our kernel, launchd as pid 1
date: 2026-12-10
kind: research
sources: macOS 13.5 (22G74) restore image (SHA-256 a42a5ba1…f9d191), this repository, QEMU 11.1.0 `virt -cpu cortex-a76` with 6 GiB, local read-only clones of Bergamota, the XnuPrelink kit of `third_party/refs/UniXNU__UniXNU`
confidence: every claim is tagged [VERIFIED: source], [CLAIM: who, where] or [SPECULATION: reasoning]
---

# M1: the cache rewritten and mapped, and Apple's launchd as pid 1

Mission M1 of [the report of 2026-12-09](2026-12-09-real-macos-on-pi5.md), after
[the M0 attempt](2026-12-10-m0-first-attempt.md) left S3 blocked: prove that the route which works
is the **dyld shared cache rewritten in place and mapped by the kernel**, then take macOS 13.5 to
its first real process.

Verdict up front:
**M1a passed** — the cache rewriter exists, is tested, and rewrote 13,630,305 PAC encodings in
437,443,448 instruction words of the 13.5 cache with an audit at zero and file sizes unchanged.
**M1b passed** — the S3 gate is closed: `/bin/ls` of macOS 13.5, arm64e and rewritten, lists `/` on
the serial line under QEMU and exits 0, with our kernel, the rewritten cache mapped through the
shared region.
**M1c passed** — Apple's `/sbin/launchd` of macOS 13.5 is pid 1 on a pruned macOS root: it runs its
ignition sequence, its own boot-task list (`fsck`, `mount-phase-1`, `data-protection`, `fips`, …),
and gives a **root shell on the serial line** (`-sh-3.2#`) in single-user mode. Three kernel
changes were needed on the way (0085 for the chained fixups, 0086 and 0087 for the audit calls, and
the port lock 0087 first forgot), plus two userland ones (`/sbin/fsck`, a script of ours, and
`/usr/libexec/xpcproxy`, which had to be there), each named below.
**M2** — the ordered list of the walls left towards a frame is the last section.

## M1a — the cache rewriter

[tools/pacstrip/cache.py](https://github.com/elkir0/darwintv/blob/main/tools/pacstrip/cache.py) reads the cache the way its
header describes it: the main file's image table (2,499 entries at 0x1C0 in 13.5), the sub-cache
array at 0x188, and the mapping table of every file. An instruction section is found through the
Mach-O of its image, its `section_64.addr` translated to a (file, file offset) through the mapping
tables, and rewritten four bytes for four bytes with the same classifier as the file rewriter.

- [VERIFIED: `python3 -m tools.pacstrip.cache ~/dev/scratch/m1/cache --jobs 8`, 2026-12-10] The
  cache of 13.5 is two files of 1,592,393,728 and 1,833,435,136 bytes, 12 mappings, 2,499 images,
  6,585 instruction sections, **437,443,448 words (1,668 MiB of code)** — the report's "437 M
  instructions" exactly.
- [VERIFIED: same run] **13,630,305 PAC encodings rewritten**: 3,591,127 `retab`/`retaa`, 2,207,028
  `braa`-family, 2,753,481 `blraa`-family, 5,074,697 `pac*`/`aut*`/`xpac*` register forms, 598
  `pacga`, 3,374 DIT/SSBS pstate accesses. 54,486 4 KiB pages changed (32,691 in the main file,
  21,795 in `.01`), and the two file sizes are unchanged.
- [VERIFIED: same run] **6,101,250 HINT-space PAC** words (`pacibsp` and friends) are left alone —
  they execute as `nop` on the A76 — and **7,687 `ldraa`/`ldrab`** are left to the EL0 trap fallback
  of patch 0084 (7,673 with a negative offset, 14 positive), because the cache builder strips
  `LC_DATA_IN_CODE` and a literal inside `__text` can look like one; rewriting a jump-table word
  would be a silent corruption, a trap is not. The run of 2026-12-10 counted **6**, not 7,687: its
  classifier only knew two of the four encodings of the family. The erratum at the end of this note
  says which, and why the tool now counts them all.
- [VERIFIED: `python3 -m tools.pacstrip.cache … --check --jobs 8`, exit 0] **The audit is at zero**:
  no PAC encoding of any rewritten class remains in any instruction section of the cache.
- [VERIFIED: independent byte comparison against the read-only IPSW mount, `~/dev/scratch/m1/verify_cache.py`]
  Exactly **13,630,305 words changed, none unexpected**: every changed word was classified as a PAC
  encoding and received the table's replacement, and **no byte outside an instruction section
  differs** — headers, image table, bind streams, `__AUTH` pointers and code signatures of the cache
  are byte-identical to Apple's.
- [VERIFIED: 19 tests, `tests/test_pacstrip_cache.py`] The tests build a synthetic cache (main file,
  sub-cache, image table, two segments, a `__const` holding a word that looks like `retab`) and
  cover the counts, the replacements, the audit, the sizes, idempotence, the refusals (bad magic, a
  missing sub-cache, an overlapping mapping, a section outside its mapping) and the CLI. The suite
  is 511 tests, `make check` green.
- [VERIFIED: run time] 20 s to rewrite the 3.4 GiB and 17 s to audit them, 8 processes: the scan is
  a top-byte pre-filter (`0x9A, 0xD5, 0xD6, 0xD7, 0xDA, 0xF8`) before the classifier.

What the rewriter does **not** do, and why it does not need to:
- The `__AUTH` pointers of the cache are not re-signed. On a kernel without ptrauth the shared
  region pager writes `target + slide` raw (`vm_shared_region.c`, the `#if __has_feature(ptrauth_calls)`
  block compiled out) and the cache's slide is 0, so the raw value is the pointer the code expects.
- The cache's own code signature is not refreshed: our AMFI is the stub of patch 0047 and reports
  `cs_invalid_page(...), allowing (remove VALID) page` instead of refusing. [VERIFIED: the boot log
  of M1b, line `CODE SIGNING: cs_invalid_page(0x19b86c000): p=2[ls] … allowing`]

## M1b — S3 closed: `/bin/ls` prints and exits 0

The bench: our kernel `xnu-8796.141.3-51-gf5252c7` prelinked with Apple's HFS+ of the tvOS 16.6
kernelcache (`com.apple.filesystems.hfs.kext`, the XnuPrelink kit, 37,220,352 bytes), packed as a
37,228,896-byte payload; QEMU `virt,gic-version=2`, `-cpu cortex-a76`, **6 GiB** of guest RAM with
the root at 0x90000000; a case-sensitive HFS+ root of 3,600 MiB holding the rewritten cache under
`/System/Library/dyld/`, the rewritten `/usr/lib/dyld`, `/bin/ls`, and the M0 test program as
`/sbin/launchd`.

- [VERIFIED: `~/dev/scratch/m1/work/m1-arm64e1.log`] The serial line:
  ```
  hfs: mounted DTVROOT on device b(1, 0)
  load_init_program: attempting to load /sbin/launchd
  m0launchd: process 1, pid 1; exec /bin/ls /
  shared_region: … [2(ls)] check_np(…) vm_shared_region_start_address() failed
  CODE SIGNING: cs_invalid_page(0x1b5974000): p=2[ls] … allowing (remove VALID) page
  ls(2,0x104604240) malloc: nano zone abandoned due to inability to reserve vm space.
  System	bin	dev	etc	sbin	tmp	usr
  m0launchd: /bin/ls exited with 0
  ```
  The listing is the root of the image (`System bin dev etc sbin tmp usr`), the exit status is 0,
  and dyld has mapped the cache through `shared_region_map_and_slide_np` — the first `check_np`
  fails because nothing is mapped yet, then the pager fixes the cache's chains and serves the pages.
- [VERIFIED: same log] `ls` runs **from the cache**: `/bin/ls` links `libSystem`, `libutil`,
  `libncurses` and `libobjc`, none of which is a file of the root — dyld found all of them in the
  cache, by the image table, not on disk.
- [VERIFIED: `malloc` line above] The one remaining message is malloc's nano zone giving up on a
  large reservation (`nano zone abandoned due to inability to reserve vm space`): `/bin/ls` still
  runs, so the reservation our kernel refuses is not fatal; it is a wall for later, not for this
  gate. [SPECULATION: the reservation is the 8 GiB nano zone of libmalloc, and our `mmap` refuses a
  range that overlaps the shared region.]

### The discovery that made it work: the flag follows the ABI label

M0 relabelled the rewritten files plain arm64 (`tools/pacstrip --mark-arm64`) because dyld, told
`ptrauth_disabled=1`, refused arm64e slices; patch 0083 passed that flag to every exec.

- [VERIFIED: `~/dev/scratch/m1/work/m1-hfs1.log`, `m1-hfs2.log`] With that configuration the cache
  maps and dyld starts its bindings, then aborts: **`dyld[2]: bad bind opcode 0x5A`**. 0x5A is the
  uleb of the first bind opcode of Apple's arm64e `/bin/ls`, `0xD0 0x5A` —
  `BIND_OPCODE_THREADED_SET_BIND_ORDINAL_TABLE_SIZE_ULEB`, the threaded bind stream the arm64e ABI
  uses. An arm64 process does not read it, and dyld's arm64 parser stops on it.
- [VERIFIED: `otool -l` of the pristine and of the rewritten `/bin/ls`] The arm64e slice's bind
  stream starts `d0 5a 11 40 5f 68 75 6d …` (`… _humanize_number`) in both; our rewrite never
  touches `__LINKEDIT`.
- [VERIFIED: patch 0083, regenerated] The flag now follows the **label of the image**: an image
  labelled arm64e keeps the arm64e ABI (no flag, dyld reads the threaded binds, the cache is arm64e
  and its images are arm64e), and a file relabelled arm64 gets the keys-off rules dyld applies to
  that ABI. `/bin/ls` and `/usr/lib/dyld` go back to their arm64e label, rewritten, ad hoc signed.
- [VERIFIED: the boot log above] With the flag following the label, `/bin/ls` runs.
- [CLAIM: dyld-1066.10 `DyldProcessConfig.cpp`, cited by the report §1.4] `ptrauth_disabled=1`
  turns dyld's keys off and switches it to the arm64 rules; the label is what dyld acts on, so the
  two must agree.

## M1c — Apple's launchd as pid 1, and a root shell: passed

The root: a pruned macOS 13.5 system volume — `/sbin/launchd` (rewritten, 1,986 PAC), `/bin/{sh,ls,bash}`,
`/usr/lib/dyld`, the rewritten cache, the 384 plists of `/System/Library/LaunchDaemons`, a hand-made
`/private/etc/{passwd,group}`, `/private/var/{db,log,run,tmp,root}` and the `/etc`, `/var`, `/tmp`
links — on a 3,700 MiB HFS+ image. The Data volume of a Mac (where `/private/etc` lives) does not
exist in a restore image; the firmlinks are stood in for by those links.

- [VERIFIED: `~/dev/scratch/m1/work/m1-mac1.log`] Apple's launchd runs as pid 1 and prints its own
  ignition sequence:
  ```
  load_init_program: attempting to load /sbin/launchd
  Darwin Ignition Sequence Version 1.0.0: Wed Jul  5 22:16:22 PDT 2023; root:libignition-51~1893/libignition_core/RELEASE_ARM64E
  libignition: 1:   hardware target     : linux,dummy-virt
  libignition: 1:        hello: commence primary ignition
  libignition: 1:        hello: hello from launchd.1
  libignition: 1:      goodbye: ignition sequence complete
  ```
  That is the real binary of 13.5, rewritten, running on our kernel — the deepest any comparable of
  this tree has gone with macOS.
- [VERIFIED: same log] Then the boot stopped at **`fixup_page(): unknown pointer_format 12`**.
  Format 12 is `DYLD_CHAINED_PTR_ARM64E_USERLAND24`, the 24-bit-ordinal arm64e format of macOS 13;
  `vm_dyld_pager.c` routes it to `fixupPageAuth64()`, and that whole block — the three arm64e cases
  and `signPointer()` — sat under `#if defined(HAS_APPLE_PAC)`, compiled out of our kernel.
- [VERIFIED: patch 0085, `~/dev/scratch/m1/work/m1-mac2.log`] The pager now applies the three
  arm64e formats on every kernel; without a key (`dyld_a_key == 0`) `signPointer()` stores the
  pointer unsigned, which is what the same pager does on a Mac when JOP is disabled for the process.
  `fixup_page(): unknown pointer_format 12` is gone and launchd goes on to its own `main`.
- [VERIFIED: `m1-mac3.log`] The next stop, and **the point M1c is blocked at**:
  ```
  com.apple.xpc.launchd|1970-01-01 00:00:01.754486 <Notice>: hello
  com.apple.xpc.launchd|… <Notice>: Darwin Bootstrapper Version 7.0.0: Wed Jun 28 22:08:20 PDT 2023; root:libxpc_executables-2462.141.1~2/launchd/RELEASE_ARM64E
  com.apple.xpc.launchd|… <Notice>: boot-args = debug=0xc serial=1 cpus=1 keepsyms=1 -noprogress rd=md0 allow_static_exec
  com.apple.xpc.launchd|… <Notice>: System Integrity Protection is engaged.
  pid 1 exited -- exit reason namespace 7 subcode 0x1, description assertion failed: 99Z999: launchd + 89116 […] : 0x4e
  ```
  The offset 89116 = 0x15C1C is the `os_assert_log(errno)` site that `launchd`'s `main()` branches
  to when **`setaudit_addr()` returns -1** (`cmn w0, #0x1; b.eq 0x100015c10`, `otool -tv` of the
  arm64e slice); 0x4e is ENOSYS.
- [VERIFIED: `BUILD/obj/RELEASE_ARM64_BCM2712/bsd/RELEASE/config_audit.h`] `#define CONFIG_AUDIT 0`:
  `bsd/conf/files` makes the sources of `bsd/security/audit` optional on `config_audit`, and the
  arm64 `SECURITY_BASE` of `config/MASTER.arm64` is `[config_macf kernel_integrity
  config_secure_bsd_root]` — the audit subsystem is in no Apple-published arm64 configuration, so
  `setaudit_addr` and `audit_session_self` are `nosys()`.
- [VERIFIED: patch 0086, `bsd/security/audit/audit_syscalls.c`] On the two BCM boards
  `setaudit_addr()` now accepts the record and records nothing — a stand-in of the same kind as the
  AMFI policy (0047) and the software key store (0062), marked as the W3 work: a kernel built as
  MacOSX is the configuration that *has* the audit subsystem. Writing `options CONFIG_AUDIT` in the
  machine configuration does not turn it on: the configuration tool of this tree does not honour it,
  which is why the stand-in is a patch and not an option.

### The port lock 0087 left raised, and the panic it caused

- [VERIFIED: `~/dev/scratch/m1/work/m1-mac5.log`] With 0086 and 0087 in, launchd prints its four
  notices — `hello`, `Darwin Bootstrapper Version 7.0.0`, the boot-args and `System Integrity
  Protection is engaged.` — and the kernel panics on the next thing it does:
  `panic(cpu 0 caller 0xfffffff0073005a8): vm_fault() KERN_FAILURE from user fault on thread … @sleh.c:1477`.
- [VERIFIED: `osfmk/arm64/sleh.c:1477`, `osfmk/vm/vm_fault.c`] That `KERN_FAILURE` has one source on
  this path: `vm_fault()` refuses to fault for user space when `get_preemption_level() != 0`, and
  its comment names the cause — "we're leaking preemption disables somewhere in the kernel".
- [VERIFIED: `~/dev/scratch/m1/work/m1-mac8.log`, `trace.int` (QEMU `-d int`)] The fault is a
  **prefetch abort from EL0**: `Taking exception 3 [Prefetch Abort] … ESR 0x20/0x82000007, FAR
  0x1025eab14`, the page `0x1025e8000` of the panic — launchd had jumped to a page nobody had
  mapped. The address moves from run to run, so the fault is not the cause: it is the first page the
  thread touched after the leak.
- [VERIFIED: three instrumented builds, `m1-m1dbg6.log`/`m1-m1dbg9.log`] Naming the leak took three
  hooks, each one narrowing the window: `sleh_synchronous()` at entry (preemption count **0**, so
  it is raised during the exception), just before `vm_fault()` (still **0**, so `arm_fast_fault()`
  is innocent), and the end of `unix_syscall()`, which fires —
  `DTVDEBUG syscall 428 err 0 leaves preempt 1 args …`. 428 is `SYS_audit_session_self`.
- [VERIFIED: `osfmk/ipc/ipc_port.c`, `ipc_port_alloc()`] The allocation hands its port back
  **locked** — it unlocks the space, not the port — and the caller must unlock it (`ipc_tt.c:1460`
  does). Patch 0087 never did, so the port's spinlock stayed held and the thread carried preemption
  level 1 out of the system call, into EL0, and into its next fault.
- [VERIFIED: patch 0087, amended; `m1-mac14.log`] The stand-in now calls `ipc_port_unlock()`, a
  one-line export of `ip_mq_unlock()` for the bsd files, which have no `<ipc/ipc_port.h>` in their
  include graph; with the port released launchd runs on.

### The boot tasks, the stand-in for fsck, and the shell

- [VERIFIED: `m1-m1dbg9.log`] With the port released, launchd enters its ondemand mode (`(system)
  <Notice>: entering ondemand mode`, `created`) and runs its boot-task list, then stops at
  `Boot task failed: fsck - required boot task executable not found` and panics as pid 1.
- [VERIFIED: `/sbin/launchd` of 13.5, the plist embedded in the binary] The list and the program of
  each task: `fsck`/`fsck-safe` → `/sbin/fsck`; `mount-phase-1`/`mount-phase-2` → `/sbin/mount`;
  `fips` → `/usr/libexec/cc_fips_test`; `data-protection` → `/usr/libexec/init_data_protection`;
  `auearlyboot` → `MobileAccessoryUpdater`'s `auearlyboot` and `/usr/libexec/dirs_cleaner`;
  `tzinit`, `dirhelper`, `systemstats`, `rootless-init`, `xpcroleaccountd`,
  `finish-obliteration` → `/usr/libexec/mobile_obliterator`, `cache-tag`/`cache-start` →
  `/usr/sbin/BootCacheControl`, and `rc.trampoline` → `/System/Library/CoreServices/rc.trampoline`,
  `/usr/libexec/init_featureflags`, `/usr/libexec/prng_seedctl`, `/usr/libexec/endpointsecurityd`.
- [VERIFIED: `m1-mac13.log`] All of them, rewritten and ad hoc signed, run on our kernel: Apple's
  `/sbin/mount` prints `Not booted from APFS, skipping apfs_boot_util`, and `detect-installed-roots`,
  `select-boot-mode` (`fsctl(APFSIOC_GET_DEV_BY_ROLE) error: 2`), `commit-boot-mode`,
  `auto-pivot-root` and `allow-non-platform-code` all fail soft and the boot goes on.
- [VERIFIED: `m1-mac13.log`] Two more pieces had to be there. `/usr/libexec/xpcproxy`, because
  launchd spawns the single-user shell through it — without it, `Could not spawn shell: 2: No such
  file or directory`. And `/sbin/fsck`: Apple's exits 8 on our image, which launchd treats as a
  failed required task (there is no userland node for `md0` yet — the kernel mounts `devfs` at
  `/dev` through `devfs_kernel_mount()` in `bsd_init`, and no `md0` node is registered), so
  `/sbin/fsck` is a `#!/bin/sh` script of ours that says it skipped the check, exits 0, and keeps
  Apple's binary as `/sbin/fsck.apple`.
- [VERIFIED: `~/dev/scratch/m1/work/m1-mac14.log`, the boot with the clean kernel] The milestone, on
  the serial line:
  ```text
  com.apple.xpc.launchd|… (boot) <Notice>: Entering single-user mode.
  CODE SIGNING: cs_invalid_page(0x1a7bd8000): p=2[xpcproxy] … allowing (remove VALID) page
  *** Single-user boot ***
  Root device is mounted read-only
  MAC enforcement has been neutered for debugging purposes and will be restored upon exiting single-user mode.
  …
  sh(2,…) malloc: nano zone abandoned due to inability to reserve vm space.
  com.apple.xpc.launchd|… (system) <Warning>: failed lookup: name = com.apple.system.opendirectoryd.libinfo, …
  -sh-3.2#
  ```
  pid 1 is Apple's launchd, pid 2 is `/bin/bash` 3.2 as root on `/dev/console`, and the banner is
  Apple's own single-user text. **M1c is passed.**

What M1c proves, and what it does not:
- [VERIFIED: the logs above] The exec, the rewritten cache, dyld, libSystem, libdispatch, XPC, the
  Mach and BSD system calls under them, `posix_spawn` through `xpcproxy`, and the whole boot-task
  list of launchd 13.5 work on our kernel. That is macOS's own pid 1, on a Mac's own root.
- It does **not** give a full boot yet: single-user is a mode launchd grants *instead* of the job
  set, and `exit` from that shell goes back to the boot tasks (mount-phase-2, the Data volume, the
  cryptexes) that our root does not have. [VERIFIED: no `service state:` line in the logs]

## Impossibilities, at the instruction

- [VERIFIED: `m1-hfs1.log`, `m1-hfs2.log`] **An arm64-labelled main executable cannot run with its
  threaded bind stream.** `d0 5a` is the first opcode of `/bin/ls`'s arm64e bind stream; under the
  arm64 rules dyld reads it as `0x5A` and aborts. The coherent configuration is arm64e throughout,
  with the PAGs rewritten and the keys off — not arm64.
- [VERIFIED: `m1-mac1.log`] **A kernel without the arm64e chained-fixup paths cannot map a 13.5
  cache.** `DYLD_CHAINED_PTR_ARM64E_USERLAND24` pages are fixed up by `vm_dyld_pager`, and the
  kernel refuses them by name (`unknown pointer_format 12`) rather than corrupting them.
- [VERIFIED: `m1-mac5.log`, the three instrumented runs of the 2026-12-10 bench] **A system call that
  returns with a spinlock held takes pid 1 down at its next user fault.** `ipc_port_alloc()` hands
  its port back locked; a caller that does not unlock it returns to EL0 with preemption level 1,
  `vm_fault()` answers `KERN_FAILURE` by design, and the panic lands at `sleh.c:1477` with no trace
  of the system call that caused it. Naming it took an instrumented kernel, not a reading of the
  panic: the count is raised *inside* the system call, so only a check at its end sees it.
- [VERIFIED: `m1-mac3.log`, `otool -tv`] **A `nosys()` syscall is fatal to pid 1.** `setaudit_addr`
  answering `ENOSYS` is enough: launchd asserts, and a pid 1 that asserts panics the machine
  (`initproc exited`). The lesson of the tvOS gate too — the assert patch 0044's note records
  (`launchd + 66148`) is the same `setaudit_addr` failure, not an XPC problem.

## M2 — the walls left towards a frame, in order

Each with its proof, its cost and its order; the first four are the ones this session's evidence
touches, and the first two are the ones M1c handed over.

1. **A userland device namespace: a node for the root device, and `devfs` rules that give it.** Proof:
   Apple's `/sbin/fsck` exits 8 on our image (`m1-mac13.log`) because the `devfs` the kernel mounts at
   `/dev` has no `md0` node, and `/sbin/fsck` is a script stand-in for M1c. Cost: register the block
   device with `devfs` (`bsd/dev/…`), plus the `/dev/disk` aliases a Mac has — a day or two. Order:
   first, because it decides whether the real boot tasks (fsck, mount-phase-2) can run at all.
2. **The full boot path: mount-phase-2, the Data volume, the cryptexes.** Proof: `m1-mac13.log`'s
   `select-boot-mode` and `detect-installed-roots` warnings, `Not booted from APFS`; the restore
   image has no Data volume. Cost: a Data volume (or the firmlinks of the report §3.3),
   `/System/Volumes/Data`, `Preboot`, then the driver of APFS (see 5) — days to weeks. Order: after
   1, before any daemon that reads `/var` or `/Library`.
3. **launchd's job set, on a root that can carry it.** Proof: no `service state: running` yet, and
   single-user mode is what launchd grants *instead* of the job set. Cost: the wall already met by
   tvOS (patches 0046 ownership, 0048 sandbox, 0062 key store, the watchdog); days, and the same work
   as tvOS's G1a [CLAIM: `docs/patches.md`, tvOS section].
4. **The audit subsystem, properly.** Proof: patches 0086 and 0087 are stand-ins, and the MacOSX
   platform configuration is the one that has `config_audit` (W3 of the report). Cost: days. Order:
   anywhere before a security-sensitive daemon, not a gate for the shell.
5. **The root shape macOS expects.** Proof: `/private/etc` is empty on the restore image; the Data
   volume does not exist. Cost: a Data volume (or the firmlinks of the report §3.3), `/System/Volumes/Data`,
   `Preboot`; the cryptex-shaped alternative is yzddmr6's (macOS 27, APFS plus a union). Days to
   weeks. Order: before any daemon that reads `/var` or `/Library`, and before WindowServer.
6. **A MacOSX-platform kernel with Apple's closed kexts.** Proof: report §3.1–3.2; our kernel is an
   embedded kernel whose IOKit has no APFS, no IOSurface, no IOGPUFamily. Cost: 20–40 days
   [CLAIM: the report's table]. Order: parallel with 4, needed by 7.
7. **WindowServer, backboardd and loginwindow.** Proof: report §7; nothing of the desktop has run
   yet. Cost: 20–40 days. Order: after 5 and 7.
8. **A Metal device WindowServer accepts.** Proof: report §6; our `IOAcceleratorES` (tVOS) is the
   starting point, and it speaks no Metal. Cost: 30–60 days. Order: before 6, after 5.
9. **SEP stand-ins.** Proof: `AppleKeyStore` is ours (patch 0062), `AppleVPKeyStore` is what 13.5's
   virtual Mac uses; `mobileactivationd` must be refused, `.AppleSetupDone` seeded locally. Cost:
   5–10 days. Order: before the desktop, after the shell.

The critical path of the report is unchanged, and this session moves it two gates on: the cache
rewritten and mapped, `/bin/ls` running, and macOS's own pid 1 giving a root shell. What is left
between that shell and a frame is the list above — the root shape, the closed kexts and the Metal
device, in that order.

## Errata (2026-12-10, mission M2)

Two numbers of this note were wrong, both from the same tool, and both are corrected here rather
than in the body, so that the record of what M1 ran is kept.

- **The `ldraa`/`ldrab` count was 6, not 9, and the family is 7,687.** The classifier of
  `tools/pacstrip/rewrite.py` looked for `0xF8200400` and `0xF8E00400` under the mask `0xFFE00C00`,
  which keeps bit 23 (the key) and bit 22 (the sign of the offset): it saw only `ldraa` with a
  positive offset and `ldrab` with a negative one. The four encodings of the ARM ARM, produced by
  the host assembler, are `ldraa x0,[x1]` = `0xF8200420`, `ldraa x0,[x1,#-8]` = `0xF87FF420`,
  `ldrab x0,[x1,#8]` = `0xF8A01420`, `ldrab x0,[x1,#-8]` = `0xF8FFF420`; the family mask is
  `0xFF200C00` against `0xF8200400`. Recounted on 2026-12-10 over the same 6,585 sections: **7,687**
  words, 7,670 with key A and a negative offset, 3 with key B and a negative offset, 6 with key A
  and a positive offset, 8 with key B and a positive offset; 60 of them lie beyond the LDUR range.
  The fix is in the tool and in patch 0088.
- **The v8.3+ census read zero because the tool never looked.** `cache.py` classified only words
  whose top byte was in `0x9A, 0xD5-0xD7, 0xDA, 0xF8`; `fjcvtzs` (`0x1E7E0000`), `ldapur`/`stlur`
  (`0xD9…`, `0x19…`, `0x59…`, `0x99…`), `fcmla`/`fcadd` (`0x6E…`) and the SHA-3/SHA-512 space
  (`0xCE…`) never reached the classifier, so the line printed `v83=0` and the note's "counted but
  not rewritten" described a count that did not happen. Measured on 2026-12-10 with the classes
  visible: 2,527 crypto (0xCE), 15 `fcmla`/`fcadd`, 789 `fjcvtzs`, 61 `ldapur`, 86 `stlur` — see
  [the M2 note](2026-12-10-m2-multiuser.md), which also says what each class costs.

## Sources

- Apple, read locally: `UniversalMac_13.5_22G74_Restore.ipsw` (SHA-256
  `a42a5ba126a4a35bae9f3dcd64565abc2232e9f3954c658cf5cab5bd92f9d191`), the OS and
  `Cryptex1,SystemOS` images mounted read-only; every Apple binary stayed in `~/dev/scratch/m1/`,
  never in the repository.
- This repository: `tools/pacstrip/cache.py`, `tests/test_pacstrip_cache.py`, patches 0082–0087,
  `docs/patches.md`, `docs/facts.md`; the boot scripts and logs of the bench live in
  `~/dev/scratch/m1/` (`build-boot.sh`, `prelink-pack.sh`, `boot-macN.sh`, `work/m1-mac*.log`,
  `work/trace.int`), outside the repository.
- QEMU 11.1.0, `virt,gic-version=2`, `-cpu cortex-a76`, 6 GiB, host macOS 27.0.1, Xcode 27.2.
