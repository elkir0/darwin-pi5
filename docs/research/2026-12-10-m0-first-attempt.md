---
title: M0, first attempt — a rewritten macOS 13.5 dyld on our kernel under QEMU, no PAC
date: 2026-12-10
kind: research
sources: macOS 13.5 (22G74) restore image (SHA-256 a42a5ba1…f9d191), this repository, QEMU 11.1.0 `virt -cpu cortex-a76`, local read-only clones of ProjectMalum and Bergamota
confidence: every claim is tagged [VERIFIED: source], [CLAIM: who, where] or [SPECULATION: reasoning]
---

# M0, first attempt: the gate of [the 2026-12-09 report](2026-12-09-real-macos-on-pi5.md), run

Mission: prove or refute that a rewritten macOS 13.5 arm64e userland runs on our kernel under
QEMU `virt -cpu cortex-a76`, with three binaries: `/usr/lib/dyld`, `libSystem`, `/bin/ls`.
Verdict up front: **S1 passed, S2 passed, S3 blocked at a precisely identified point** — M0 is
franchi for the rewriter and for dyld's execution; `/bin/ls` does not print yet, for a reason
that is now known to the instruction and the data structure, not guessed.

## S1 — the rewriter exists, is tested, and reproduces the measured counts

- [VERIFIED: `tools/pacstrip/`, `tests/test_pacstrip.py`, 36 tests, `make check` passes] The
  rewriter `python3 -m tools.pacstrip IN [-o OUT] [--mark-arm64] [--check]` parses the Mach-O
  properly (fat header, segments, sections `S_ATTR_PURE_INSTRUCTIONS` /
  `S_ATTR_SOME_INSTRUCTIONS`), rewrites four bytes for four bytes inside those sections only,
  and asserts after the rewrite that zero PAC encodings remain, that the Mach-O entrails still
  parse, and that the file size is unchanged.
- [VERIFIED: encodings produced by the host clang's assembler on an arm64e target, then
  cross-checked against `otool -tv`] The table is the report's §1.2: `retab`/`retaa`→`ret`,
  `braa/b`/`braaz`→`br Xn`, `blraa/b`/`blraaz`→`blr Xn`, `pac*`/`aut*`/`xpac*` register
  forms→`nop`, `pacga`→`mov Xd, xzr` (the constant 0, Apple's own fallback `ptrauth.h:363`),
  `ldraa`/`ldrab`→`ldur` when the scaled offset fits [-256, 255], `msr`/`mrs` DIT/SSBS/TCO
  neutralised, HINT-space PAC left alone (NOP on the A76).
- [VERIFIED: run on the three extracted binaries, 2026-12-10] Counts on the arm64e slice:
  - `/usr/lib/dyld`: 128,876 instructions, 1,515 `retab`, 63 `br`, 531 `blr`, 1,135
    `pac_reg` (of which 103 `xpac*`), 52 `pacga`, 7 pstate, 2,538 HINT-PAC, 9 v8.3+;
    PAC total 3,303, which is the report's 3,193 plus exactly the 103 `xpac*` and 7 pstate
    sites its aggregate counter did not count.
  - `/bin/ls`: 4,192 instructions, 131 PAC, 22 `retab` — the report's numbers exactly.
  - `/sbin/launchd`: 87,187 instructions, 1,986 PAC (report 1,977 + 9 `xpaci`), 934 `retab`.
  - [VERIFIED: `otool -tv` per-mnemonic counts sum to the same totals] The instruction and
    `retab` counts match the report exactly; the PAC aggregates differ only by the `xpac*` and
    pstate classes, as above.
  - [VERIFIED: direct scan of all instruction sections] Zero `ldraa`/`ldrab` in the three
    binaries — the 92 no-equivalent sites of the report are cache-wide, not in M0's three.
- [VERIFIED: `tools/pacstrip --check` on every rewritten file] Clean: no PAC encoding remains
  in the rewritten sections.
- [VERIFIED: comparison with the read-only clones] ProjectMalum's `malum_xlate.py:31-63`
  encodings match ours class for class, and its PACGA mask `0x9AC03000` is correct (an early
  reading of mine said otherwise; clang-generated samples `0x9AC630A4`, `0x9AC33041`,
  `0x9ADE328A` all mask to it). Bergamota's Renegade (`tools/renegade/README.md` of the
  read-only clone at `~/dev/scratch/bergamota`) uses the same 4-for-4 table, with
  `pacga`→`eor Xd, Xn, Xm, ror #13` instead of our constant 0, and re-signs ad hoc keeping
  identifier, flags and entitlements — the same route we took.
- [VERIFIED: its tree, read again] Malum's shim does not rewrite LDRAA (its audit counts them
  as handled anyway) and its audit asserts nothing; we take its encodings, not its files, and
  we refuse the FairPlayIOKit injection, the `VirtualMac2,1` identity, anything toward Apple's
  servers, the FIPS self-test bypass and its performance numbers.
- Tests use synthetic fixtures only (a synthetic Mach-O built in the test, instruction words
  assembled by the host clang); no Apple byte enters the repository.
  [VERIFIED: `tests/test_pacstrip.py`; `git status` shows no binary under the repo root.]

## Kernel patches (0082–0084, after 0081; the G1c work 0074–0078 untouched)

- [VERIFIED: `patches/0082-…`, `third_party/xnu` commits `0f05ba9`] `grade_binary()` grades an
  arm64e slice 10 on an `ARM64_V8` host (`bsd/dev/arm/kern_machdep.c`).
- [VERIFIED: `patches/0083-…`, commit `35f2620` (the M0 commit `ad2eb1d` was amended in M1, when
  the flag was made to follow the image's label)] `ptrauth_disabled=1` is passed to dyld
  unconditionally on a `!HAS_APPLE_PAC` kernel (`bsd/kern/kern_exec.c`); upstream compiles the
  path out under `__has_feature(ptrauth_calls)`.
- [VERIFIED: `patches/0084-…`, commit `f5252c7` (the M0 commit `612b4d5` was amended in M1, and
  patch 0088 of M2 corrects its `ldraa`/`ldrab` decoder)] The EL0 trap fallback in
  `handle_uncategorized()` (`osfmk/arm64/sleh.c`) decodes the faulting word and emulates
  `retaa/retab`, `braa/brab(+z)`, `blraa/blrab(+z)`, `ldraa/ldrab` (8-byte copyin), `pacga` (0)
  and the `pac/aut/xpac` register forms before `EXC_BAD_INSTRUCTION`; EL1 still panics.
- Code signing: **choice documented** — ad hoc re-signature on the host
  (`codesign -f -s - --no-strict`) for the three fat binaries, plus patch 0047's policy, which
  marks every signed binary of the root platform without a trust-cache lookup; no kernel
  code-signing patch was needed, so the diff stays minimal. The cache-extracted dylibs keep no
  signature and load as ad hoc under `ptrauth_disabled=1`.
- [VERIFIED: `scripts/build-xnu.sh -j10 MACHINE_CONFIGS=BCM2712`] The kernel builds:
  `RELEASE_ARM64_BCM2712`, 10,444,344 bytes, 0 undefined symbols, banner
  `xnu-8796.141.3-51-gf5252c7`.
- [VERIFIED: QEMU 11.1.0 boot of the standard `tools/init/rootfs.img` with this kernel]
  Regression passes: `dtv# ` prompt, the four test programs exit 0.

## S2 — the rewritten dyld executes

- [VERIFIED: QEMU `virt -cpu cortex-a76`, 4 GiB, our loader + kernel, FAT RAM-disk root holding
  `m0launchd` as `/sbin/launchd`, rewritten `/bin/ls`, rewritten `/usr/lib/dyld`, and the
  rewritten `libSystem` closure; logs in the session scratchpad `~/dev/scratch/m0/work/`]
  The exec of `/bin/ls` is accepted (no `EBADARCH` — patch 0082 works), the kernel loads the
  rewritten dyld as its interpreter, and dyld runs: the serial line shows
  `shared_region: … [2(ls)] check_np(…) vm_shared_region_start_address() failed` twice
  (dyld's own `__shared_region_check_np` calls), then dyld's own diagnostic in the first runs:
  `dyld[2]: Library not loaded: /usr/lib/libutil.dylib … Reason: tried: '/usr/lib/libutil.dylib'
  (no such file, no dyld cache)` — a defined, observable milestone beyond dyld's entry point.
- [VERIFIED: same runs] With `ptrauth_disabled=1`, dyld demands plain arm64 slices
  (`mach-o file, but is an incompatible architecture (have 'arm64e', need 'arm64')`), so
  `tools/pacstrip --mark-arm64` relabels the rewritten slices `LIB64|ARM64_ALL`; that is the
  coherent configuration (arm64 kernel, arm64-labelled userland, keys off).

## S3 — `/bin/ls` does not print: the impossibility, precisely

- [VERIFIED: QEMU `-d int` trace of the failing run] After the two `check_np` calls, pid 2
  takes a data abort from EL0 at `ELR 0x10338e9d4`, `FAR 0x10341432e`, then another at
  `ELR 0x1033e4340`, `FAR 0x869b8c9b8`, and dies with SIGSEGV.
- [VERIFIED: load-command dump of a cache-extracted image] Images inside the dyld shared cache
  carry **no rebase info** (no `LC_DYLD_CHAINED_FIXUPS`, no `LC_DYLD_INFO*`): in the cache they
  are pre-rebased to cache addresses, and the shared-region pager re-signs their `__AUTH`
  pointers. Loaded from a file, dyld slides them away from their preferred addresses — which
  lie in the reserved shared region [0x180000000, 0x253cbc000) — so their cache-absolute data
  pointers dangle, and the `__AUTH_CONST` words keep their PAC signatures (6 of them in
  `libutil`) with nothing to strip them.
- [SPECULATION: mechanism, consistent with the two traces] The SIGSEGV is the first such
  dangling or still-signed pointer being dereferenced; the file route for cache images is
  impossible without re-deriving the rebase/auth-fixup information ourselves.
- [VERIFIED: the report §1.4 and the tvOS boots] The route that works is the one tvOS already
  uses: the kernel maps the shared cache through the shared region (patch 0044), where the
  pager handles slide and auth pointers. That means rewriting the cache images in place —
  exactly what the M0 perimeter excludes ("pas le cache entier").
- [CLAIM: Bergamota's Renegade, `tools/renegade/README.md` of the clone] The full-cache rewrite
  (`pacstrip_cache.py`, page hashes refreshed, corecrypto FIPS HMAC recomputed) is the known
  way to make the cache route work; it is the natural M1.

## What was not done

- The tvOS rehearsal boot (prelinked HFS+ kernel + tvOS root) was not re-run with the new
  patches; the plain-root regression (`dtv# `) was. [VERIFIED: the regression run]
- One QEMU run panicked in `IODTGetCellCounts` (FAR 0) early in boot; not reproduced on the
  identical re-run, and the regression boot is clean — recorded as flaky, cause not found.
  [VERIFIED: run logs; CLAIM: flakiness]
- `fjcvtzs` and the other v8.3+ sites (9 in dyld, 1 in launchd): counted statically; whether
  each sits behind a capability bit our kernel leaves clear was not established at run time —
  the EL0 fallback (0084) covers them if not. [VERIFIED: counts; SPECULATION: the rest]

## Verdict

**M0 franchi pour S1 et S2 ; S3 bloqué à un point nommé** : `/bin/ls` ne produit pas sa sortie
parce que les images extraites du cache portent des pointeurs absolus de cache et des pointeurs
`__AUTH` signés sans aucune information de rebase — la voie fichier est impossible sans
réécrire nous-mêmes les fixups ; la voie qui marche est le cache partagé réécrit, mapped par
le noyau, qui est le M1 naturel (Bergamota's Renegade fait exactement ce réécriture de cache).

## Sources

- Apple, read locally: `UniversalMac_13.5_22G74_Restore.ipsw` (SHA-256
  `a42a5ba126a4a35bae9f3dcd64565abc2232e9f3954c658cf5cab5bd92f9d191`), OS and
  `Cryptex1,SystemOS` images mounted read-only; the three binaries and the `libSystem`
  closure extracted to `~/dev/scratch/m0/`, never into the repository.
- This repository: `tools/pacstrip/`, `tests/test_pacstrip.py`, `patches/0082`–`0084`,
  `docs/research/2026-12-09-real-macos-on-pi5.md`.
- Read-only clones outside the repo: `Cam396/ProjectMalum` at `/tmp/malum-forensic/repo` (never
  executed), `ry-diffusion/Bergamota` at `~/dev/scratch/bergamota`.
- QEMU 11.1.0, `virt,gic-version=2`, `-cpu cortex-a76`; host macOS 27.0.1, Xcode 27.2.
