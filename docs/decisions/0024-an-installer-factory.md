# ADR 0024 — An installer factory: a kit without anything of Apple's, a disk made on the user's Mac without root

- **Status:** accepted for the tooling (2026-12-24); no kit is published by it
- **Date:** 2026-12-24
- **Deciders:** the author (the need); written by Claude (Opus 5.6)

## Context

A disk of this project is made by hand in a lab: an image written once on an SSD, five passes as root in a guest under
QEMU (volume group, owners, Apple's Data template, protection flags), then the kernel by network from a bench. The
author wants a system that makes an installer, on the public repository, even before it is used. Nothing of Apple's may
be distributed (`AGENTS.md`), so the disk has to be made by the user, from their own restore image.

Project Malum and Pectin have guided installers for the same macOS on the same board. They use `sudo` on the Mac for
owners and for the private call that groups System and Data.

## Decision

1. **Two halves.** `python -m tools.installer kit` makes a zip from a **closed list** of files (`kitlist.py`), refused
   as a whole when one is Apple's or points at a person (`refuse.py`); the same inputs give the same bytes. The kit's
   `darwin-pi5-install` makes the disk with the Python 3.9 that a Mac has, standard library only.
2. **No root and no guest pass.** The volumes are made and filled by the user's own `diskutil`; what only root may write
   (owner, mode, flags, the role xART, the volume group) is of a fixed size in APFS's blocks, so it is written in the
   detached file with its checksums (`apfs.py`), and `fsck_apfs -n` judges. Only writing a whole drive needs `sudo`.
3. **The disk starts alone:** GPT with BOOT (EFI type, FAT32, first), iSC, and macOS last so that it can grow. BOOT has
   both profiles, everyday and strict, as two payloads; a line of `config.txt` chooses.
4. **The same kernel for all:** the kit has the kernel and our kext linked for it; the user's Mac joins Apple's kexts
   from their collection, and must get the digest that the maintainer recorded.
5. **No EEPROM write, no default password, no publication by a workflow.**

## Consequences

- The offline writing depends on the form of APFS. It refuses a volume that is encrypted or sealed, a block whose
  checksum is wrong and an inode that it does not find, and it never touches a drive or Apple's System volume.
- Data has the owners, flags and attributes of Apple's template from the start: `protect-data.sh`, `isc-volumes.sh` and
  `guard-cryptex.sh` have nothing left to do on such a disk.
- Builds have to be free of the builder's paths. The factory can overwrite them (`--scrub`), which changes the bytes of
  what was tested on the board; a build with `-ffile-prefix-map` is the right cure.

## Alternatives considered

- **`sudo` on the Mac**, as the neighbours do: simple and proved, but a long program then runs as root on the user's Mac.
- **The lab's guest pass, automated:** asks for QEMU, a second loader and 6 GB of memory, for what is a field to write.
- **A ready image:** Apple's software inside; excluded.
