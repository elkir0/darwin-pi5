# macOS on a tablet that is not Apple's: what the OnePlus Pad 2 Pro port solved

Survey of 2026-12-07, on a reference the author asked to add ("not the same hardware: it brings
diversity").
The project: [`yzddmr6/onepluspad-2pro-macos`](https://github.com/yzddmr6/onepluspad-2pro-macos),
read at `f0fa2ca` (release 0.6.2) in `third_party/refs/yzddmr6_onepluspad-2pro-macos`, which
`make refs` clones.
It is not a kernel of ours: another XNU, macOS where we run tvOS, a tablet where we have a Pi.
It met two walls that we stand at, and its answers are short.

Method: files read only, nothing built, run or fetched.
The clone holds one commit, so its history is unknown here, and what works is the project's own
word in its README and its changelog, not something measured here.
Paths below are relative to the clone.
The survey was read by AI agents: a sub-agent's report, its key lines read again by the main
session.
Nothing here is a legal opinion.

## What it is

- macOS 27.3 developer beta (build `26C5035r`), to the desktop, on the OnePlus Pad 2 Pro
  (Snapdragon 8 Elite, `SM8750`), beside Android: by its README, eight cores, the GPU through Mesa
  Turnip and a Metal translation layer in user space, touch, Wi-Fi, Bluetooth, sound, sleep.
- The kernel: Apple's `xnu-12377.121.6`, built from source on Linux with 128 patches, relinked with
  Apple's own kexts into a new kernel collection (`pins/kernel.lock.toml:5-8`).
- The root: Apple's OS disk image of the IPSW, unmodified, as APFS, with a second APFS volume of
  the project above it, and a Data volume built from the template of the OS image
  (`image/system-template.sh`, `image/data-template.sh`).
- The boot chain: the stock Android bootloader, a board UEFI, then a loader that reads one bundle
  (kernel collection, device tree, Data seed, trust cache) from the tablet's own storage, patches
  the device tree with the identity of the tablet, and jumps to the kernel (`boot/darwin/DarwinLoader.c`).
- Twelve releases between 2026-11-30 and 2026-12-08, by its changelog.

## What it answers that we ask

**The boot tasks of `launchd` on a root that is not a sealed volume (Q70).**
Above Apple's volume, the project's volume carries its own `sbin`: a copy of Apple's `sbin`, with
Apple's `mount` renamed `mount.real`, then two scripts in its place (`image/system-template.sh:25-30`):

```sh
printf '#!/bin/sh\nexit 0\n' >sbin/fsck
printf '#!/bin/sh\ncase "$1" in -P) exit 0 ;; esac\nexec /sbin/mount.real "$@"\n' >sbin/mount
```

So `fsck` and `mount -P` answer 0 and `launchd` goes on.
Two lines of shell, under BSD-2-Clause-Patent.

**The first boot.**
It never runs one: the Data volume is seeded at build time with `.AppleSetupDone`, a managed
preference that skips 28 panes of Setup Assistant, an administrator account and an auto-login
(`image/seed_settings.py:159-238`).
That is a state of macOS written to skip a step: it is read here, not ported (Q40).
The project never meets the data migration of a restore, so it says nothing on Q76.

**The identity of the machine.**
`/chosen/unique-chip-id` is written at each boot from a per-device file made by the installer: a
random chip ID, a random address for Wi-Fi, two serials (`boot/darwin/DarwinLoader.c:227-243`,
`tools/installer/identity.py`).
XNU derives the platform UUID from that property, as `docs/facts.md` says ("The platform UUID").
The board table asks for it outright: `unique_chip_id = "required"` (`boards/erhai/board.toml:5`).

**A key store without hardware.**
A software `AppleKeyStore`, adapted from `UniXNU/AppleKeyStoreState`, with a whitelist of
callers and bags keyed from `/chosen/unique-chip-id` (`drivers/common/platform/KeyStoreStandIn.cpp`,
BSD-2-Clause-Patent).
It says in its first lines what it is: not the protection of the SEP.
It is a second stand-in to read beside the one of ios-sweet (patch 0038, MIT), which our patch 0062
ports.

**A mount over the root must say `MNT_ROOTFS`.**
Otherwise `fseventsd` never finishes starting and the first session of the login window waits about
100 s (`kernel/patches/xnu-12377.121.6/droidvm/0023-union-hide-lower-the-mount-over-the-root-volume-s-ro.patch:4-11`).
A patch of macOS 27 imported from macOS-DroidVM, APSL-2.0: to read if we ever mount a volume over a
root, not to port.

## Licences

Piece by piece, as `NOTICE` and `LICENSES/` state them.

| Component | Licence | For DarwinTV |
|---|---|---|
| The project's own code: tools, boot glue, `image/`, the stand-ins, the local drivers | BSD-2-Clause-Patent, Copyright (c) 2026 yzddmr6 and contributors (`LICENSE`) | may be copied or ported with its notice |
| The 128 patches of XNU | APSL-2.0 | read; ported under APSL-2.0 if ever |
| Files and tables derived from Linux, linked into their kernel collection | GPL-2.0-only | read only |
| Mesa and Turnip patches | MIT | may be copied with its notice |
| NativeMetal, metal2vulkan, macOS-DroidVM | not stated in the clone | read only until known |
| UniXNU and its board ports, DarwinBoot, Project Mu | BSD-2-Clause-Patent, BSD-2-Clause | may be copied with their notices |
| The firmware of the tablet | `LicenseRef-OnePlus-C34-Stock`: "not a licence", no rights | neither |

The project says itself that its build outputs, which mix Apple files with GPL-2.0-only code,
must not be distributed (`NOTICE:25-41`).
Its clone carries that firmware: `third_party/refs/` stays out of any published tree.

## What we take, what we read

Take, as ideas to rewrite: the two shims of `fsck` and `mount -P` (Q70: the author decides).
Read: the identity read at each boot, the Data volume seeded from the template of the OS image,
the key store with its whitelist, the union over the root.

## Traps

- One commit in the clone: "how active" rests on the changelog.
- Most driver source is fetched at build time from more than thirty pinned repositories: the
  clone shows glue and patches, not drivers.
- The macOS is a beta: offsets and vtable slots of one build.
- Development-grade security: SIP off, root unauthenticated, auto-login with a password in the
  repository.
- It needs x86_64 Linux, Docker and an Apple Account for the SDKs and the KDK.

## Sources

All at commit `f0fa2ca`: `README.en.md`, `CHANGELOG.en.md`, `docs/ARCHITECTURE.en.md`,
`docs/BUILD.en.md`, `docs/FAQ.en.md`, `SECURITY.en.md`, `LICENSE`, `NOTICE`, `LICENSES/`,
`pins/kernel.lock.toml`, `pins/apple.lock.toml`, `boards/erhai/board.toml`,
`boot/darwin/DarwinLoader.c`, `boot/darwin/DarwinBundle.c`, `tools/installer/identity.py`,
`image/system-template.sh`, `image/data-template.sh`, `image/seed_settings.py`,
`drivers/common/platform/KeyStoreStandIn.cpp`,
`kernel/patches/xnu-12377.121.6/series` and its `droidvm/` directory.
- GitHub API (`gh api repos/yzddmr6/onepluspad-2pro-macos`), 2026-12-07: size, licence class
  "Other", 356 stars.
