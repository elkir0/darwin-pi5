# The ports of XNU to other hardware: what exists, what we take

Survey of 2026-12-06, after the first boot of our kernel on the Pi 5.
The question it answers: does DarwinTV bring something, or did it rediscover what others had
already built?

Method: the GitHub API for the dates, sizes, licences and histories (2026-12-06), then the
READMEs, the patch series and the diaries read in local clones (`third_party/refs/`, ignored by
git, `make refs`).
Web search was rate-limited that morning, so projects without a public repository were read
through a single forum post at most.
Star counts are those of 2026-12-06 and move daily.

## Verdict

For the kernel, we rediscovered a good part of it.
`ios-sweet` ports the same XNU tag as ours, `xnu-8796`, to a phone, with 81 patches under the
MIT licence, and reached the iOS home screen with Apple's unmodified userland.
Half of our 34 patches have an equivalent there, written months earlier.
What remains ours: the only tvOS target on hardware that is not Apple's that this survey found,
the Pi 5 on the kernel of tvOS 16.6 with 16 KiB pages, and a bench that measures a real board.

So the plan changes: we port their patches instead of deriving our own, and we keep as our ground
the Pi 5, tvOS and the bench.
That is [ADR 0010](../decisions/0010-port-from-the-ecosystem.md).

## The projects

| Project | What runs | XNU | Hardware | Licence | Created | Read through |
|---|---|---|---|---|---|---|
| [`dipa-studio/ios-sweet`](https://github.com/dipa-studio/ios-sweet) | iOS 16.7.16, unmodified, to the home screen (2026-10-18) | `xnu-8796`, 81 patches | Redmi Note 10 Pro (SM7150) | MIT | 2026-10-14 | full clone, commit `45263be` |
| [`oosexgang/hakios-xnu-kernel`](https://github.com/oosexgang/hakios-xnu-kernel) | iOS and Darwin 26/27 home screens, a Linux-like kernel tree | `xnu-12377.121.6` | Qualcomm phones and tablets, QEMU | MIT for its own work, APSL-2.0 for what extends XNU | 2026-10-22 | full clone, branch `common` |
| [`UniXNU/UniXNU`](https://github.com/UniXNU/UniXNU) | iOS and macOS through UEFI | not read | Qualcomm phones and tablets; a Pi 4 port has begun | BSD-2-Clause-Patent | 2026-10-19 | full clone |
| [`AFK-surf/xnulinux`](https://github.com/AFK-surf/xnulinux) | macOS 27 desktop with XNU as a Linux module | not read | arm64 Linux hosts | not read | 2026-11-20 | README only |
| [`tansanrao/xnu-on-pi`](https://github.com/tansanrao/xnu-on-pi) | XNU to launchd and a shell, own userland | `xnu-12377.121.6`, 23 commits | Pi 4 and Pi 5 | none declared | 2026-05-29 | full clones, commits `684b06f` and `0c7ff3823` |
| [`Inokinoki/xnu-bcm2711-hackintosh`](https://github.com/Inokinoki/xnu-bcm2711-hackintosh) | XNU to PID 1 under QEMU | `xnu-8796.141.3` | Pi 4 | Apache-2.0 | not read | full clone, commit `5f9dede` |
| [`alephsecurity/xnu-qemu-arm64`](https://github.com/alephsecurity/xnu-qemu-arm64) | iOS kernels under a patched QEMU | iOS 12 to 14 | QEMU | not read | 2019 | README only |
| [`yzddmr6/onepluspad-2pro-macos`](https://github.com/yzddmr6/onepluspad-2pro-macos) | macOS 27.3 beta, to the desktop (2026-12-08, by its changelog) | `xnu-12377.121.6`, 128 patches | OnePlus Pad 2 Pro (SM8750) | BSD-2-Clause-Patent for its own code | 2026-11 | clone of one commit, `f0fa2ca`; added 2026-12-07 |

## ios-sweet

The closest project, and the most useful.

It boots an unmodified iOS: the root of an iPhone X and the shared cache of iOS 16.7.16, on a
phone with six A55 cores.
Its kernel is built on GitHub's macOS runners with `blacktop/darwin-xnu-build` at
`MACOS_VERSION=13.5`, which is `xnu-8796`, without the KDK, as ours is.
Its boot chain is the phone's bootloader, a fastboot shim that loads XNU and a generated ADT, and
boot arguments.

Its 81 patches are raw diffs whose subject is the file name.
The ones that matter to us:

| Theirs | What | Ours |
|---|---|---|
| 0003 | frame buffer and serial console | 0014 |
| 0004, 0006 | machine and master configuration | 0015 |
| 0013 | random numbers without corecrypto | 0017 |
| 0014 | a kernel PRNG of its own | planned 0036 |
| 0015 | trust cache | 0018 |
| 0016, 0017 | device-tree platform expert, timer interrupt | 0019, 0021 |
| 0019 | libpthread in the kernel | 0022 |
| 0021, 0022 | mockfs and a RAM-disk root | 0024, 0025 |
| 0023 | SHA-256 in the kernel | 0026 |
| 0025 | AMFI without entitlements | 0029 |
| 0026 | HFS+ in the kernel, for Apple's root | planned 0044 |
| 0032, 0033 | SHA-1, SHA-384 and SHA-512 | planned 0039 |
| 0035, 0036, 0038 | AMFI with entitlements, AppleKeyStore | needed by tvOS |
| 0046 | IOSurface and IOMobileFramebuffer, software rendering | planned 0046 |
| 0050 | sandbox policy | not planned |
| 0058 | HID event services | planned 0047 |
| 0059, 0061 | device identity, display size | needed by tvOS |
| 0065, 0078 | secondary CPUs through PSCI | planned 0038 |

The index of all 81, the recipe that builds the iOS root, the properties their userland reads from
the ADT and their diary distilled are in [the ios-sweet notes](2026-12-06-ios-sweet-notes.md).
The patches of Inokinoki that answer ours, the licences file by file and the lists UniXNU and
HakiOS give for a new device are in
[the notes on HakiOS, UniXNU and the Pi 4 ports](2026-12-06-hakios-unixnu-notes.md).

## HakiOS

A kernel tree in the manner of Linux, with `MAINTAINERS`, `Kconfig` and defconfigs, on
`xnu-12377.121.6`.
It reached home screens of Darwin 26 and 27 on a Snapdragon 780G, and ports with unmodified iOS
16.5 on three phones and iOS 26 on a fourth.
It writes its own loader, drivers, IOKit stand-ins, file system, crypto provider and AMFI stand-in.

Its build with the `BCM2837` machine configuration is the one point of contact with our board
family: it proves that configuration compiles on a current XNU, nothing more.
Its licence is in its `README.md` and `NOTICE.md`: its own work is MIT, and what extends Apple's
kernel is APSL-2.0.
We read it and write again: a copy of its kernel parts would make our patches APSL.

## UniXNU

"iOS and macOS on non-Apple ARM64 hardware through UEFI", in the manner of OpenCore, with one
repository per device, a GPU driver for the Adreno 740 and a profile for macOS 27.
Its `LICENSE` is BSD-2-Clause-Patent.
A port to the Pi 4 has begun in [`lopro104/UniXNU-bcm2711-common`](https://github.com/lopro104/UniXNU-bcm2711-common):
a GIC-400, PSCI, no PAN on the Cortex-A72, and the architectural timer.

The Pi 4 is not the Pi 5: the Pi 5 has PAN, a different interrupt map and RP1 behind PCIe.
The contact points are the bootloader (UEFI on a Pi is a road ADR 0006 left open) and the GIC-400
driver.

## xnu-on-pi

The only other port that runs XNU on the Pi 5, by its author's account: the kernel starts, then
launchd, then a shell.
Its base is `xnu-12377.121.6`, with 4 KiB pages and a userland written from source: no Apple
binary is involved.
Its 23 commits carry the hardware knowledge of BCM2712 that we still lack: secondary CPUs
started through PSCI and indexed by their affinity, the ownership of the GIC's interrupts when
the firmware leaves them secure, PAN on the Cortex-A76, a watchdog, and entropy read from the
board and fed to the kernel's PRNG.

Its loader is a Swift program, and it needs no armstub: the firmware loads the kernel at
`0x80000`, as on our bench.
The details are in [the xnu-on-pi notes](2026-12-06-xnu-on-pi-pi5-notes.md); the earlier reading
of its boot contract is in [the reference of 2026-12-05](2026-12-05-xnu-on-pi-reference.md).

## xnulinux

XNU as a loadable module of Linux, to a macOS 27 desktop on an arm64 host.
Its README asks for PAC and at least 16 GB of RAM; the Pi 5 of the bench has 4 GB.
It is excluded as a road, and interesting as a proof that Apple's userland tolerates a kernel
running under another.

## Smaller ports

- [`Inokinoki/xnu-bcm2711-hackintosh`](https://github.com/Inokinoki/xnu-bcm2711-hackintosh) is
  the second source we may copy from: Apache-2.0, on our own tag, for the Pi 4.
  Its patches answer ours one for one (the kernel PRNG, the boot CPU as an `IOCPU`, SHA-1 and
  SHA-384/512, HFS+ in the kernel, an SD card driver, an `IOInterruptController` over the
  GIC-400), and it reaches PID 1 under QEMU.
  Its sibling for the Pi 3, `xnu-bcm2837-hackintosh`, stops at an idle IOKit.
- An `xnu-7195` Darwin on a Pi 3, to an interactive shell (r/osdev, 2026-08-11), with kexts for
  the SD card and HFS+: read through one post.
- [`alephsecurity/xnu-qemu-arm64`](https://github.com/alephsecurity/xnu-qemu-arm64) patches QEMU
  to run iOS kernels: a tool for the userland stage, not a port.
- [`palazik/ios-dodge`](https://github.com/palazik/ios-dodge), a fork of ios-sweet for the
  OnePlus 13.
- [`premkumar0184/Apple-TV`](https://github.com/premkumar0184/Apple-TV), notes on tvOS and
  PineBoard: not read.
- [`yzddmr6/onepluspad-2pro-macos`](https://github.com/yzddmr6/onepluspad-2pro-macos), macOS 27.3
  on a Snapdragon tablet, added on 2026-12-07: it answers `fsck` and `mount -P` with two scripts
  over the root, gives its machine an identity at each boot, and carries a key store in software.
  Read in [its note](2026-12-07-oneplus-pad-2pro-macos.md).

## What DarwinTV brings

1. tvOS on hardware that is not Apple's: no other project of this survey runs a TV operating
   system, or PineBoard.
2. The Pi 5 on the kernel of tvOS 16.6, with the 16 KiB pages it was built for, where xnu-on-pi
   runs a newer kernel with 4 KiB pages and its own userland.
3. A bench that measures a real board: the power, the serial line, the HDMI capture, the network
   boot, and the facts of `docs/facts.md` that came from it.

What it does not bring: the kernel series, which ios-sweet has whole and under MIT.

## What we take

| From | What | How |
|---|---|---|
| ios-sweet | the patches of its kernel series | ported into `patches/` one by one, from 0035, with their number and licence in the message |
| ios-sweet | the recipe of the root image, the ADT identity, the launchd tweaks | adapted to the tvOS IPSW |
| Inokinoki | the patches it shares with our plan, on our tag | ported, as the ones of ios-sweet (Apache-2.0) |
| xnu-on-pi | the Pi 5 commits: PSCI, GIC ownership, entropy, watchdog | read, then written for `xnu-8796` |
| UniXNU | the GIC-400 driver, the UEFI road | read |
| HakiOS | the driver tree, its bench tooling | read |
| OnePlus Pad 2 Pro | the two scripts that answer the boot tasks of `launchd` (Q70: the author decides) | rewritten, with its notice |

The order is in `docs/patches.md`; the decision and its limits are in
[ADR 0010](../decisions/0010-port-from-the-ecosystem.md).

## Where the references live

`third_party/refs/` is ignored by git: `make refs` clones the repositories there, at the commits
this survey read.
Nothing of them is committed, and nothing of them is built from inside our tree.

## Sources

- GitHub API (`gh api repos/<owner>/<repo>`), 2026-12-06: sizes, licences, dates, star counts.
- `dipa-studio/ios-sweet` at `45263be`: `README.md`, `NOTES.md`, `xnu/patches/`, `tools/`,
  `site/`.
- `tansanrao/xnu-on-pi` at `684b06f` and `tansanrao/xnu` branch `xnu-on-pi` at `0c7ff3823`:
  `README.md`, the port commits.
- `oosexgang/hakios-xnu-kernel`, branch `common`; `UniXNU/UniXNU`;
  `lopro104/UniXNU-bcm2711-common` at `a2b10aa`: READMEs and documentation.
- `AFK-surf/xnulinux`, `Inokinoki/xnu-bcm2711-hackintosh` at `5f9dede`,
  `alephsecurity/xnu-qemu-arm64`: READMEs.
- `yzddmr6/onepluspad-2pro-macos` at `f0fa2ca` (2026-12-07): `docs/research/2026-12-07-oneplus-pad-2pro-macos.md`.
- [The survey of 2026-11-08](2026-11-08-initial-survey.md), which had already seen that the
  series of ios-sweet applies to our tag.
