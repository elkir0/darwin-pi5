# ADR 0019 — A permissive development profile on the macOS route, written down and raised later

- **Status:** accepted (2026-12-12, the author), recorded as a project rule; implemented from patch 0106 (M5)
- **Date:** 2026-12-12
- **Deciders:** the author; written by Claude (Opus 5.5)

## Context

Until now the project allowed no security subsystem to be stood in for or made permissive, with two
written exceptions (ADR 0015, the `EndpointSecurity` boot task; ADR 0017, the rootless check). Every
other wall of that kind went to the author as a question, and the work stopped there:

- Q110: the kernel FIPS self-test of corecrypto's kext panics in a prelinked kernel, so no security
  kext (AMFI, Sandbox, `EndpointSecurity`) can load.
- Q112: `IOGPUFamily` and `IOMobileGraphicsFamily`, two of the three families of ADR 0018, need
  `AppleMobileFileIntegrity`, which brings corecrypto and Q110's wall back.
- Q113: `opendirectoryd` waits forever in `gethostuuid` without a machine identifier in `/chosen`.

The author, on 2026-12-12, in his own words: « franchement j'ai envi d'assouplir les regles de
securité pour un plus persmissif, tout en documentant, et puis par la suite on les remontera, mais
obtenir un resultat visible est super important pour réussir a interresser plus de monde car en solo
c'est quand même un gros projet a porter ». Then, about this framing: « ce que je propose c'est qu'on
inscrive cette regle (permissive ++) comme regle du projet ».

## Decision

1. **The rule changes.** On the macOS route, a security subsystem may be made permissive or stood in
   for, and a security step skipped, when it stands between the boot and a visible result (first goal:
   the PNG of `WindowServer`'s framebuffer). This replaces the closed list of exceptions (ADR 0015 and
   0017), which become entries of the same list.
2. **Behind a switch, never by default.** Each relaxation is compiled only into the macOS kernel variant
   (`DTV_KEXT_ABI_MACOSX=1`) and acts only under the boot argument `dtv_permissive=1`, or, for a step of
   an image recipe, only under an explicit option of that recipe. Never in the default build, never on
   the tvOS route, never on a card or image built without asking for it.
3. **Said where it acts.** Each relaxation prints one kernel line `dtv: <what> permissive (ADR 0019)` the
   first time it acts (or the recipe says it in the image's fingerprint), and every boot that uses the
   profile carries the provenance tag `security=PERMISSIVE-ADR0019`.
4. **A debt table.** [`docs/security-debt.md`](../security-debt.md) lists every relaxation: what it relaxes,
   why, where it lives, whether it is active or raised, and the test that will let it be raised. A
   relaxation enters the table in the same commit that introduces it.
5. **Raised later, one at a time.** Once the first visible result is reached and proved, the relaxations
   are raised one at a time, each when its test passes (the real subsystem loads and the boot still
   reaches the same result), the first one written in the table first.
6. **What does not change.** The other hard rules of `AGENTS.md` hold as they are: no Apple binary in the
   repository, no fraud against Apple's servers (nothing here talks to them), no invented hardware fact,
   the patch model, no destructive command on hardware, never a push without the author. A relaxation is
   a development profile on the author's own board and QEMU, not a product.

## Consequences

- The questions that stopped on this rule can go on under the profile: Q110 (the FIPS self-test may be
  skipped), Q112 options (ii) and (iii) (AMFI's interface, the families prelinked with it), Q113 (the
  machine identifier of ours on the macOS card, a stand-in for a directory call if one is still needed).
- Each of those steps is still its own patch, its own line in the table and its own kernel message; this
  ADR authorises them, it implements none of them.
- Results obtained under the profile say so: a PNG drawn with AMFI permissive is a PNG under ADR 0019, and
  the research notes and `docs/facts.md` name the profile with the evidence.
- Raising the profile becomes work of its own, planned after the first visible result.

## Alternatives considered

- **Keep the closed list and ask for each exception.** What the project did until now; each wall cost a
  stop and a question, and Q110 alone blocks every security kext.
- **Relax without a switch.** Simpler, but the default build and the tvOS route would change silently,
  and nothing would say which results depend on the relaxation.
