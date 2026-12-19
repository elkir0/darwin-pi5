# ADR 0010 — Port the ecosystem's patches instead of deriving them

- **Status:** accepted
- **Date:** 2026-12-06
- **Deciders:** the author (elkir0), after the survey of 2026-12-06 and the first boot on the Pi 5

## Context

The 34 patches of `patches/` were derived one panic at a time, on two nights of QEMU and bench
runs.
[The survey of 2026-12-06](../research/2026-12-06-comparable-projects.md) found that `ios-sweet`
ports the same tag, `xnu-8796`, to a phone with 81 patches under the MIT licence, and runs Apple's
unmodified iOS to its home screen.
Twelve of our 34 patches have an equivalent there, written before ours: the console, the machine
configuration, the random numbers, the trust cache, the platform expert, the timer interrupt,
libpthread, mockfs, the RAM-disk root, SHA-256, AMFI without entitlements, MD5.
What ios-sweet has and we lack is the whole road to Apple's userland: a PRNG of the kernel,
secondary CPUs, HFS+, SHA-1 and SHA-384/512, AMFI with entitlements, AppleKeyStore, a sandbox
policy, IOSurface and a frame buffer, HID.

ADR 0001, point 4, made of these projects "references, not forks".
That kept the repository clean, and it cost two nights of rediscovery.

What no other project of the survey has: tvOS as a target, the Pi 5 on the kernel of tvOS 16.6
with its 16 KiB pages, and a bench that measures a real board.

the author on 2026-12-06: this branch may diverge widely from `Vincas94/darwintv`; gathering here
what the other projects already know matters more than staying close to the original repository.

Licences, as the GitHub API and the clones report them on 2026-12-06:
`ios-sweet` is MIT (its `LICENSE`, copyright 2026 dipa-studio); `Inokinoki/xnu-bcm2711-hackintosh`
is Apache-2.0; `UniXNU` is BSD-2-Clause-Patent; HakiOS is MIT for its own work and APSL-2.0 for
what extends XNU (its `NOTICE.md`); `tansanrao/xnu-on-pi` and `tansanrao/xnu` declare none.
[The notes on HakiOS and UniXNU](../research/2026-12-06-hakios-unixnu-notes.md) go file by file.

## Decision

1. **The repository stays its own.** Our tree, our series `patches/`, tvOS as the target, the
   bench: ADR 0001 stands on all of that but its point 4.
2. **A patch is ported when one exists.** From `0035` on, each kernel change is first looked for
   in the series of `ios-sweet` (MIT) and of `Inokinoki/xnu-bcm2711-hackintosh` (Apache-2.0):
   both are written on our tag, and the second on a Pi. When it is there, it is ported, not
   rewritten.
   The commit message names the upstream patch (number and subject), its repository and its
   licence, and states what was changed for `BCM2712` or for tvOS.
   The patch is exported from our tree with `git format-patch`, as every patch of `patches/`.
3. **Code under MIT or Apache-2.0 keeps its notice.** A file copied whole keeps the header of its
   source, and `patches/README.md` carries a provenance table: our number, upstream number,
   licence.
   The licence text of each source is committed with the first patch ported from it.
4. **A source without a licence is read and written again.** No line of `xnu-on-pi` or of the
   `xnu-on-pi` branch of `tansanrao/xnu` is copied.
   HakiOS and UniXNU are read the same way: their licences would allow a copy with notice, but
   what they wrote answers other boards. The day a file of theirs is needed as it is, it is copied
   under its own licence with its notice (BSD-2-Clause-Patent for UniXNU, MIT for the tools of
   HakiOS) and recorded in `THIRD_PARTY_LICENSES.md`; the parts of HakiOS under APSL-2.0 are never
   copied without a new decision, and nothing that touches Apple's activation is read for reuse.
   What their code says of the Pi 5 (an address, an interrupt, a register) is a lead, not a fact:
   it enters `docs/facts.md` at confidence `C`, with an open question, until the Raspberry Pi
   device tree, a datasheet or a captured serial log confirms it.
5. **The userland follows the recipe of ios-sweet, adapted to tvOS.** The system volume of tvOS
   16.6 is APFS and no published driver reads it, so the files are copied into an HFS+ root of our
   own (`docs/ipsw.md`), with the identity of `AppleTV5,3` (`J42d`, `J42dAP`) in the ADT.
6. **The base stays `xnu-8796.141.3`.** ios-sweet is on the same tag, which makes ADR 0002 and
   ADR 0009 stronger, not weaker.

## Consequences

- The road to Apple's userland shortens by what ios-sweet already solved.
- Their patches are written for the machine configuration of their phone and for the userland of
  an iPhone X: each one is read before it is ported, and the hardware parts are rewritten for
  BCM2712 (a GIC-400, PSCI through the firmware, no UFS).
- Some of our patches are superseded on the way: 0029 (AMFI without entitlements) by their 0035,
  0036 and 0038, and 0020 (the early DRBG kept for good) by their 0014.
  A superseded patch is removed from the series in its own commit, with the boot that proves the
  replacement.
- `docs/patches.md` plans the series from 0035 with the upstream number beside each entry.
- ADR 0001, point 4, is superseded by this decision.
- A pull request to `Vincas94/darwintv` is no longer a goal of this branch; nothing is pushed to
  it.

## Alternatives considered

- **Keep deriving each patch:** rejected; it is what the survey called rediscovering a continent.
- **Fork ios-sweet and move it to tvOS and the Pi 5:** rejected; their goal is iOS on phones, and
  this repository holds what they do not have (the bench, the facts, tvOS).
  Porting their patches gives the benefit without the move.
- **Follow xnu-on-pi and HakiOS onto a current XNU:** rejected for now; the userland of tvOS 16.6
  is built for the kernel of `xnu-8796` (ADR 0003).
- **Fork `tansanrao/xnu`:** rejected, as in ADR 0001, and it declares no licence.
