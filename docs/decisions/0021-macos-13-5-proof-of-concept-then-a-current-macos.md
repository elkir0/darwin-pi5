# ADR 0021 — macOS 13.5 to a working proof of concept, published, then frozen; the next route on macOS 27, or 26

- **Status:** accepted (2026-12-13, the author), recorded as a project rule. The criteria of a
  "correct" image (Decision, point 1) are the writer's proposal; the author may amend them.
  **Points 1 to 4 amended by [ADR 0022](0022-macos-27-on-xnu-12377-on-a-branch.md) (2026-12-13):**
  13.5 frozen at its QEMU state, the proof-of-concept criteria and the publication moved to the next
  route, which is macOS 27 on `xnu-12377`.
- **Date:** 2026-12-13
- **Deciders:** the author; written by Claude (Opus 5.5)

## Context

macOS 13.5 was chosen on 2026-12-09
([the real-macOS note](../research/2026-12-09-real-macos-on-pi5.md), V4) as the least walled target:
its kernel is the tree we build (`xnu-8796.141.3`), it needs no SPTM, TXM or exclaves, and its
shared cache fits our kernel's 4 GiB shared region. That tree was also the tvOS 16 generation, so
one kernel served both routes; since DarwinTV is paused ([ADR 0016](0016-a-repository-for-the-macos-route.md)),
that advantage no longer weighs on the choice of a version.

macOS 13 no longer receives security updates, a user sees the version first, and Project Malum
claims macOS 27.2.1 on a Raspberry Pi 5 with Apple's binary kernel (`docs/research/prior-art.yaml`;
its claims are not reproduced). The question was whether to climb now to a "boundary" version —
the last before SPTM's interface, which appears in `xnu-10063.101.15` (macOS 14.4) — or to finish on
13.5 first.

The author, on 2026-12-13, in the author's own words: « oui fais la mesure sur le cache de macOS 27
et on inscrit cette règle d'obtenir une image "correcte" de 13.5 fonctionnel comme preuve de
concept, une fois qu'on à ça on publie tout dans un github public. puis on le laisse tel quel pour
passer à macos27 (ou 26 si on a pas le XNU de 27 dispo) ».

### What was measured (2026-12-13)

Read only, on the 13.5 cache (the cryptex of Apple's restore image) and on this Mac's own macOS 27.0.1 cache, with a
scanner outside the repository that reuses `tools.pacstrip.rewrite.classify_word`. On 13.5 it finds
the same 437,443,448 instructions as `tools.pacstrip.cache`. `tools.pacstrip.cache` itself refuses
macOS 27's cache: it reads 13.5's layout only.

| | macOS 13.5 | macOS 27.0.1 |
| --- | --- | --- |
| Cache files, size on disk | 2, 3.43 GB | 80 (79 sub-caches), 7.04 GB |
| Shared region the cache asks for | 3.31 GiB | 6.90 GiB |
| Slide info | version 3 only | version 5 only |
| Words of the executable mappings | 571,707,392 | 1,146,601,472 |
| PAC instructions outside the hint space | 13,650,989 (2.39 %) | 31,281,934 (2.73 %) |
| PAC hint-space instructions (no-ops on the A76) | 6,101,293 | 13,465,166 |
| `pacga` in instruction sections | 598 | 763 (Foundation 334, CoreGraphics 212, CoreFoundation 106, JavaScriptCore 70 and 35, libobjc 4) |
| `fcmla` (ARMv8.3, absent from the A76) in instruction sections | 15 | 10,557 (libBLAS 10,476) |
| `fjcvtzs` (ARMv8.3) in instruction sections | 789 | 2,161 (JavaScriptCore, WebCore) |
| SME `smstart`/`smstop` | 0 | 2,829 |

The PAC density barely moves (2.4 % to 2.7 % of executable words), so the static rewrite of
`tools.pacstrip` scales; the cache doubles. `pacga`, which a rewrite cannot turn into a no-op, stays
rare. `fcmla` arrives with Accelerate's BLAS and needs emulation. The SME words sit on code paths
taken only when the CPU reports SME.

In Apple's published kernel source:

- The newest tag is `xnu-12377.121.6`, the macOS 26 generation; macOS 27's source is not published.
- Its `config/MASTER.arm64.MacOSX` turns SPTM on only under `MASTER_CONFIG_ENABLE_SPTM`. The default
  branch is `config_pmap_ppl`, and `osfmk/arm/pmap/pmap.c` is still built without SPTM: the path our
  BCM2712 build already takes.
- Its arm64 shared region is 6 GiB (`SHARED_REGION_SIZE_ARM64 0x180000000`, against 4 GiB in
  `xnu-8796`). macOS 27's cache asks for 6.90 GiB, so it does not fit that kernel as published.

## Decision

1. **The 13.5 route goes on to a proof of concept: a "correct" working image.** Proposed criteria,
   all required:
   - the image is made end to end by the recipe (`scripts/mkroot-macos.sh`) from Apple's 13.5
     restore image, with no step by hand;
   - it boots on the Raspberry Pi 5 itself to the user's session on HDMI: `WindowServer`, the Dock,
     the Finder and the menu bar, with their texts drawn;
   - the frames are drawn by the GPU, through Mesa's `v3d` in the guest's `libdtv-air`;
   - a USB keyboard and mouse drive the session (gate G3d of [ADR 0014](0014-pcie-and-rp1.md));
   - the session stays up for 30 minutes with no crash of `WindowServer` or of the session's agents;
   - `make check` passes, and every relaxation in force has its row in `docs/security-debt.md`.

   Desirable, not required: Ethernet (G3c) and writes to the card that survive a reboot (G3f).
2. **Once it is reached, the repository is published on a public GitHub**, on the author's word at
   that moment. Before that, the pass [ADR 0016](0016-a-repository-for-the-macos-route.md) asks for
   (what the repository says of other projects) is done, along with these checks:
   - no Apple bytes in the tree or its history;
   - no personal data;
   - every imported file keeps its licence and notice;
   - pictures holding Apple's artwork stay outside;
   - the lab account's known password is listed in `docs/security-debt.md`.

   The published state is tagged.
3. **Then the 13.5 route is frozen as published.** It gets no new features; the work moves on.
4. **The next route targets macOS 27 if Apple has published its XNU source by then, otherwise
   macOS 26** with the newest published XNU (`xnu-12377.121.6` today). Its own ADR decides its base
   configuration and where it lives (a branch or a repository). The writer recommends the macOS
   base that `ROADMAP.md` names as the durable road.
5. **No intermediate version.** No stop on macOS 14 or 15.

## Consequences

- Until the proof of concept, the work stays on 13.5. What concerns the next route is written as
  notes and does not change the 13.5 tree.
- Most of the work carries over to the next route: the board's drivers, the Metal device and Mesa,
  the prelinker, the recipe, and `tools.pacstrip`'s method. The kernel patches are rebased.
  `tools.pacstrip.cache` must learn the new cache layout (sub-caches, slide info version 5). The
  Metal bundle, which subclasses Metal's private classes, is measured again.
- Walls already known for the next route:
  - macOS 27's 6.90 GiB shared region against the 6 GiB of `xnu-12377`, so macOS 27 needs its own
    source or a larger region;
  - `fcmla` (10,557 sites) and `pacga` (763) emulated by the kernel, `pacga`'s frequency at run time
    not yet measured;
  - SME not reported by the kernel;
  - a cache twice as large on a bench board of 4 GB.
- The tvOS route no longer constrains the choice of the XNU version.

## Alternatives considered

- **Move to macOS 26 or 27 now:** polishes nothing on an old version, but restarts every wall before
  any proof that the whole chain works on the board. Rejected by the author's order of work.
- **A boundary version, macOS 14.3** (the last before SPTM's interface in `xnu-10063.101.15`): it is
  out of security support too, it gains few applications, and `xnu-12377`'s macOS configuration does
  not force SPTM anyway. Rejected.
- **Stay on 13.5 for good:** an unsupported system. Rejected.
