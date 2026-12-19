# ADR 0016 — A repository of its own for the macOS route, imported from DarwinTV with a fresh history

- **Status:** accepted (2026-12-11, the author: "créer un nouveau repo pour cette branche purement
  macOS et plus vraiment tvOS pour assainir la situation (on laisse de côté la branche tvOS pour le
  moment pour se focaliser sur macOS)")
- **Date:** 2026-12-11
- **Deciders:** the author; written by Claude (Opus 5.5)

## Context

DarwinTV was the port of tvOS 16.6 to the Raspberry Pi 5. From 2026-12-09 its branch
`hil/pi5-bringup` carried a second route: macOS 13.5's userland on the same kernel (missions M0 to
M4). By 2026-12-11 that route was the main line: a macOS root on the card to a shell and to twenty
boot tasks, a kernel variant at macOS's kext ABI, a prelinker of ours. The tvOS route was stopped at
its first setup, and the repository's living documents (`STATUS.md`, `ROADMAP.md`, `docs/facts.md`,
`docs/open-questions.md`) mixed the two. DarwinTV's public fork, meanwhile, promises tvOS to the
people it recruits.

The author also means to make the macOS route public. The history of `hil/pi5-bringup` holds working
notes of the tvOS route that have no place here.

## Decision

1. **The macOS route has its own repository**, imported from DarwinTV at commit `4b3aaca` in a
   single commit, **with a fresh history**: neither a fork nor a filtered copy of
   `hil/pi5-bringup`. DarwinTV keeps the whole history and is the archive.
2. **What came:** the board's platform as it was — the loader, the kernel patches 0001 to 0097, the
   drivers, the GPU through Mesa (`tools/gpu`), QEMU, the card and payload tools, the prelinker, the
   bench tools, the tests — and the notes and decisions, as history.
3. **What stayed in DarwinTV:** the tvOS root's tooling (`tools/tvosroot`, `tools/rootfs`, the
   `*tvos*` scripts, `scripts/make-rootfs.sh`) and its how-to (`docs/tvos.md`), the bench journal
   before 2026-12-11, the tvOS missions (`NEXT_TASK.md`), and its working notes
   (Q40 here is a pointer).
4. **DarwinTV is paused, not abandoned.** Its last commit is tagged; when the tvOS route resumes, it
   takes the platform back from this repository, where the platform now moves.
5. **This repository is private first.** It is published only on the author's word, after a pass
   over what it says of other projects.

## Consequences

- The living documents describe macOS only; `docs/facts.md` and `docs/open-questions.md` keep the
  platform's facts and questions and set the tvOS route's apart as inherited.
- Notes and decisions dated before 2026-12-11 name tools and files that are not here: they are
  history, and `AGENTS.md` says where those tools are.
- The kernel keeps, for now, the embedded build as its default and the macOS kext ABI as a variant
  (`DTV_KEXT_ABI_MACOSX=1`). Making the variant the default, and dropping the tvOS build's
  non-regression check, is a later change with its own measurement.
- The platform now lives in two places. Fixes to the board's platform are made here; DarwinTV
  takes them when it resumes.

## Alternatives considered

- **A fork of DarwinTV, or `hil/pi5-bringup` pushed as it is:** carries the history that is not to
  be published. Rejected.
- **The same history filtered (`git filter-repo`):** keeps authorship and blame, but the private
  text was edited into shared files (`AGENTS.md`, `docs/open-questions.md`) and would survive in
  older revisions unless every one were rewritten. Rejected as costly and fragile.
- **A directory for macOS inside DarwinTV:** does not separate the two routes' documents or
  audiences. Rejected.
