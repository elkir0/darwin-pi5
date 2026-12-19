# ADR 0012 — Resuming behind two exit gates; the GPU through Mesa

- **Status:** accepted
- **Date:** 2026-12-06
- **Deciders:** the author, who validated the plan and its exit gates; written by the agent that made the study

## Context

The work was closed and published on 2026-12-06, evening: without a driver for the GPU the result
is a proof of concept rather than a system to use.
[The study that followed](../research/2026-12-06-gpu-through-mesa.md) changed that picture:

- Apple's userland draws without any GPU: CoreAnimation has a software renderer, on which
  ios-sweet runs the home screen of iOS.
- Metal has been run on a GPU that is not Apple's, on Mesa, by two projects. HakiOS's first
  generation was written for Darwin 16, the generation of tvOS 16.6, and asks its work of Mesa
  through a written contract.
- Mesa has the GPU of the Pi 5 twice, under a permissive licence: a GLES 3.1 driver and a Vulkan
  1.3 driver.
- Nobody has the kernel-side driver of this GPU on XNU, nor a Metal device that tvOS 16.6 takes.

What blocks today is before any of that: Apple's `launchd` has never run. Gate B1 of ADR 0011
stops at the boot nonce hash `BNCH` (Q53). The kernel has one CPU and no driver for storage,
while the system volume of tvOS 16.6 is 6.1 GB and the board has 4 GB.

## Decision

1. **The work resumes on `hil/pi5-bringup`, behind two exit gates, in this order.**
   A gate that is not passed within its budget stops the work: the bench is left neutral and the
   state is written down. A session is one mission given to agents, as `NEXT_TASK.md` carries it.
2. **Gate 1: Apple's userland, drawn by the processor.**
   - G1a, under QEMU: Apple's `launchd` of tvOS 16.6 is process 1 on our kernel and starts one
     of Apple's daemons. Budget: three or four sessions.
   - G1b, on the bench: the same on the Pi 5.
   - G1c, on the bench: a frame of Apple's interface, its setup screen or its home screen, on
     the HDMI of the Pi 5, drawn by the processor.
3. **Gate 2: the GPU through Mesa.**
   - G2a: a program of ours clears the screen of the Pi 5 through Mesa (`v3d` or `v3dv`) with a
     driver of the GPU in our kernel. Nothing of Apple is in it. Its first probes (Q56, Q57,
     Q58) may be run before gate 1 is passed, when the bench and the tree of XNU are free.
   - G2b: CoreAnimation of tvOS 16.6 draws the interface through a Metal device of ours over
     Mesa. Its budget is set when G1a is passed: until then nothing has measured the GPU on
     this board.
   - The front end is chosen at G2b between the two designs of the study.
4. **A local `BNCH`.** The author accepted it on 2026-12-06 by validating this plan, whose first
   gate needs it: a value of our own in `/chosen`, never anything from Apple. It answers the
   decision of Q53; the row closes with the boot that passes.
5. **Licences.**
   - Mesa is copied with its notice.
   - The driver of Linux (GPL-2.0+) is read for the behaviour of the hardware and never copied.
   - The first generation of HakiOS is APSL-2.0 (its Metal device) and MIT (its front end): the
     front end is ported with its notice; the Metal device is used, if it is, as a component
     apart under its licence, with our changes published under it, or written again from the
     measurements in its header.
   - `metal2vulkan` (GPL-2.0+ or LGPL-3.0+) never enters the kernel nor a file of this
     repository under MIT.
6. **Nothing else moves.** No activation bypass: Q40 stays a question to ask the author, and a
   block on activation is written down, not bypassed. Nothing talks to Apple's servers. No
   Apple binary enters the repository. The pin stays `xnu-8796.141.3`. The rules of the bench
   stand.
7. **What is published stays as it is.** The fork and the pull request show the branch at
   `f6bd7b0`. The new work stays in the local tree and on a private remote of the author until he
   asks for it to be published.

## Consequences

- If G1a is not passed within its budget, the work stops for good, with the state written as
  precisely as a passed gate.
- G1b needs the system volume of tvOS, which does not fit in the RAM of the board: a driver of
  the SD card (patch 0049 of the plan) or a pruned image in RAM comes before it.
- Gate 2 is the first Metal on this GPU: its cost is not known, and that is why its budget waits
  for G1a.
- `NEXT_TASK.md`, `STATUS.md`, `docs/ai-handoff.md` and `ROADMAP.md` follow the gates.

## Amendment (2026-12-07)

G1a was passed in one session. The budget of G2b, which point 3 of the decision left to that
moment, is set at **six sessions, G2a being passed by the third**: if the screen is not cleared
through Mesa by the end of the third session, the work stops there with the state written.
G1b and G1c carry no budget in this record; the session of 2026-12-06 proposes three and four
in `NEXT_TASK.md`, for the author to confirm or change.

## Second amendment (2026-12-07, 08:30)

G1b was passed in two sessions. The author sets the budget of G1c at **six sessions**: what he
names is `PineBoard` on the HDMI output of the Pi 5, drawn by the processor; a frame of the
setup screen still passes the gate, as the criterion says. If nothing of Apple's interface is on
the capture at the end of the sixth session, the work stops there with the state written. The
budget of G1c does not change that of gate 2.

## Third amendment (2026-12-08)

G2a was passed in the first session of gate 2 (2026-12-08, 06:07, `HIL_JOURNAL.md`). On the
board, as under QEMU, `Setup` waits on `lockdownd`, which waits on FairPlay; the author leaves
that wall standing (point 6, Q40) and G1c stays unpassed, its sessions counted in `STATUS.md`.

The author then asked for the work since `f6bd7b0` to be published: point 7 gives way, this
once. The branch goes to the fork under a name of its own, and to a separate pull request on
`Vincas94/darwintv`, opened as a draft after #13, which stays as it is. Its description names
the AI tools that wrote the work and says what the work does not do: no Apple binary is in the
repository, and no activation or DRM is bypassed (the wall of FairPlay is written down, not
crossed). Every later publication, to this pull request or to another repository, asks the
author again. Nothing goes to Mesa: the patches of `tools/gpu/mesa-patches` stay ours.

## Fourth amendment (2026-12-08, evening)

G2b was passed on the same day, in the first session of gate 2: under QEMU at 10:45 and on the
Pi 5 at 16:58, `backboardd` composes the boot screen of tvOS through our Metal device, and on the
board through Mesa's `v3d` on the GPU (ADR 0013, steps 1 to 4; `HIL_JOURNAL.md`, the entries of
06:40 and 14:20). The wall of FairPlay stands as the third amendment left it.

The author asked again for the work to be published ("je propose qu'on poste tout les PR aussi
sur le projet darwin d'origine avec un point d'état actuel"), and approved the written draft
("Publie"): point 7 gives way a second time, to the same pull request. The ten commits since
`81f8aeb` went to the fork's branch `pi5-tvos-gpu` (up to `66e44bc`), applied without `4e4ae53` as
the first time; the description of #14 on `Vincas94/darwintv` names G2b among the results and
the scaler of the `Setup` study as not in the branch; a comment on #14 gives the state: the boot
screen drawn by the GPU through Mesa, the first setup stopped at FairPlay. #13 stays as it is,
#14 stays a draft, nothing goes to Mesa. Every later publication asks the author again.

## Alternatives considered

- **Stay closed:** rejected by the author after the study.
- **The GPU first:** rejected. Gate 1 is its prerequisite and costs less.
- **A Metal driver written from nothing, without Mesa:** rejected. Two projects show the shorter
  road, and Mesa already knows this GPU.
- **Software rendering as the end:** rejected as an end, kept as gate 1.
