# ADR 0022 — The 13.5 route frozen at its QEMU state; the next route is macOS 27 on `xnu-12377`, on a branch

- **Status:** accepted (2026-12-13, the author). Amends points 1 to 4 of
  [ADR 0021](0021-macos-13-5-proof-of-concept-then-a-current-macos.md). Point 6 of the Decision (the
  default build) is the writer's proposal; the author may amend it.
- **Date:** 2026-12-13
- **Deciders:** the author; written by Claude (Opus 5.5)

## Context

ADR 0021 put the order of work as: a proof of concept of macOS 13.5 on the board, then publication, then
a freeze, then macOS 27 if its kernel source is published, else macOS 26. On 2026-12-13 the 13.5 route
had, under QEMU and on our own kernel, the login window and an open session: `WindowServer`, the Dock,
the Finder, the menu bar and the desktop picture, with the walls of the session's daemons answered
(Q120 to Q129; Q130, memory pressure, open). It had not reached the board: no frame on HDMI from macOS,
no GPU path through Mesa's `v3d`, no USB input, and the image was finished by hand (`root-mac-v54.img`
changed in place) rather than by the recipe.

The author, on 2026-12-13 (dictated; the transcription's errors corrected): « On va passer à la phase
accélérée suivante : nouvelle branche pour [un] macOS plus récent, donc phase préalable d'analyse +
nettoyage du repo actuel ». Asked the four questions below, the author chose, the same day: macOS 27 on
`xnu-12377`; freeze 13.5 now; the four lots of cleanup; the downloads of the kernel tag and of the
macOS 27.2.1 restore image.

### What was found (2026-12-13, read only)

The analysis is [the next-route note](../research/2026-12-13-next-route-macos-27.md). In short:

- **macOS 27's kernel source is still not published.** The newest tag of Apple's `xnu` is
  `xnu-12377.121.6`; Apple's distribution maps it to macOS 26.5 (`macos-265`), and nothing newer exists.
  Under ADR 0021's point 4 the target would have been macOS 26.5.
- **macOS 27's userland runs on that published kernel elsewhere.** `Jakjjeong/UniXNU-gts8wifi` runs
  macOS 27.3 (26C5035r) natively on a Galaxy Tab S8; its kernel patch series opens with "macOS 27.3
  (xnu-12377) on SM8450": 16 patches over the published `xnu-12377`, among them a 47-bit user address
  range for a 4 KiB kernel and the `security.mac.lockdown_mode_state_public` sysctl that Darwin 26's
  launchd needs. UniXNU's macOS 27 profile follows the kernel patches of `macOS-DroidVM`. A third project,
  `yrlmz14/MacOS-on-Raspberry-Pi`, runs macOS 27.2.1 on a Raspberry Pi 5 without XNU (high-level
  emulation), and lists the instructions the Cortex-A76 lacks for macOS 27. None of their code is taken.
- **This Mac runs macOS 27.0.1 (26A434)**: its own dyld cache can be measured without a download.
- **The rebase:** our 118 patches add 69 files (27,808 lines) and touch 97 upstream files (+3,219/−159,
  288 hunks); between `xnu-8796.141.3` and `xnu-12377.121.6`, 84 of those 97 changed, 11 did not, and 2
  moved (`osfmk/kern/task_policy.c`, `libkern/conf/Makefile.template`).

## Decision

1. **The 13.5 route is frozen now, at its QEMU state.** Its last state on `main` is tagged
   `macos-13.5-frozen` (a local tag, pushed only on the author's word) after the cleanup of point 5. It
   gets no new features; `main` takes only fixes to its documents until the next route replaces it.
2. **ADR 0021's proof-of-concept criteria move to the next route.** A "correct" macOS 27 image is: made
   end to end by the recipe from Apple's restore image; booted on the Raspberry Pi 5 to the user's
   session on HDMI; drawn by the GPU through Mesa's `v3d`; driven by a USB keyboard and mouse (G3d);
   up 30 minutes with no crash of `WindowServer` or of the session's agents; `make check` passing and
   every relaxation in force in `docs/security-debt.md`.
3. **Publication waits for that proof of concept**, with the pass of ADR 0021's point 2 (no Apple bytes,
   no personal data, licences and notices kept, pictures outside, the lab password listed) and the
   pass of [ADR 0016](0016-a-repository-for-the-macos-route.md) over what the repository says of other
   projects. The identity of the patches' and commits' author is settled in that pass, not before.
4. **The next route is macOS 27.2.1 (26B131) on `xnu-12377.121.6`**, with our patches rebased and the
   kernel changes macOS 27 needs on that tree written by us (amends ADR 0021's point 4). It moves to a
   newer macOS 27 tree if Apple publishes one. The other projects' patches are read as references only.
5. **It lives on the branch `macos-27` of this repository**, cut from `main` after the cleanup; the kernel
   tree `third_party/xnu` gets the branch `darwintv-12377`, cut from the tag `xnu-12377.121.6`. The branch becomes
   `main` when its proof of concept is reached, on the author's word.
6. **On the branch, the macOS kernel variant is the only kernel.** The default build (the embedded
   configuration at tvOS's kext ABI) and its non-regression check stay on `main` with the frozen route:
   they serve the paused tvOS route (ADR 0016) and are of the `xnu-8796` generation. The macOS variant's
   switches (`DTV_KEXT_ABI_MACOSX` and the rest) become the branch's default.
7. **What does not change:** relaxations only through [ADR 0019](0019-permissive-development-profile.md)
   (the macOS variant, `dtv_permissive=1`, a "permissive (ADR 0019)" line, a row in
   `docs/security-debt.md`); no Apple bytes in the tree or its history; patches numbered and exported.

## Consequences

- The first steps on the branch, in order:
  1. measure macOS 27's cache (this Mac's 27.0.1, then 27.2.1's): the shared region it asks for against
     `xnu-12377`'s 6 GiB, the sub-caches and slide info version 5, and the instructions the A76 lacks
     (`fcmla`, `fjcvtzs`, `pacga`, `CNTVCTSS_EL0`/`CNTPCTSS_EL0`, `SB`, SHA3's `EOR3`/`BCAX`/`RAX1`/`XAR`,
     SME);
  2. build Apple's `xnu-12377.121.6` without our patches, in Apple's VMAPPLE configuration (the
     board's configuration is ours, added by our patches), and count what breaks;
  3. rebase the patches in three groups: boot and board, memory and VM, then the macOS variant's
     policies; dormant or superseded patches are dropped rather than carried;
  4. teach `tools.pacstrip.cache` the new layout and the prelinker macOS 27's kernel collection;
  5. boot under QEMU to the shell, then to `WindowServer`, with the recipe carrying the image changes
     the 13.5 route made by hand (the path list, the Data template's directories, the LaunchAgents, the
     power and jetsam settings, `--sleep-disabled` and `--host-time`).
- Our kernel uses 16 KiB pages, not the tablet's 4 KiB: whether macOS 27's mappings need a wider user
  range from our kernel is measured, not copied.
- The guest grows: macOS 27's cache is 7.04 GB against 13.5's 3.43 GB, and the bench board has 4 GB. A
  root on a virtual disk instead of a RAM disk becomes necessary under QEMU, and memory on the board is a
  wall to measure early.
- Work on `main` and on the branch is not merged back and forth: a fix of the shared platform found on
  the branch stays there.

## Alternatives considered

- **macOS 26.5 (25F71), the exact pair of the published kernel:** the safer pairing, but a second
  migration to 27 later, and none of the projects around us runs it. The author chose 27.
- **Finish 13.5's proof of concept on the board first (ADR 0021 as written):** the board's work (GPU
  through `v3d`, USB, HDMI) serves the next route as much, so doing it on 13.5 first spends it on a
  version about to be frozen. The author chose to freeze now.
- **A new repository for the next route:** ADR 0016 already gave the macOS route its own repository; a
  branch keeps its history and its tools. The author asked for a branch.
