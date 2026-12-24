# AGENTS.md — instructions for AI coding agents

This file is the contract for AI-assisted work in darwin-pi5: macOS 27.2.1's userland on an
XNU built from source for the Raspberry Pi 5. Read it before changing anything.

The repository was imported on 2026-12-11 from DarwinTV (commit `4b3aaca`), the tvOS 16.6 port
on the same board, which is archived and paused. The board's platform (loader, kernel patches,
drivers, the GPU through Mesa) came with it; the tvOS root's tooling did not. Notes and
decisions dated before 2026-12-11 are DarwinTV's, kept as history: a tool they name that is not
here is in DarwinTV's archive.

Names in code and on the bench keep DarwinTV's: the `dtv` prefixes of the kernel's patches and
drivers, the loader's banner `DarwinTV loader` (which `hil run` and CI wait for), the bench's
`darwintv-netboot` service, `build/netboot/darwintv` and its SSH key paths. They are identifiers,
not the project's name: renaming them breaks the bench and the CI.

## Read first

1. `STATUS.md`
2. `docs/facts.md`
3. `docs/open-questions.md`
4. `docs/ai-handoff.md`
5. `README.md` and `ARCHITECTURE.md`
6. `docs/hardware/pi5.md` and `docs/boot-flow.md`
7. `docs/patches.md` and `docs/decisions/`

## Hard rules

- **Never commit Apple binaries.** No IPSWs, DMGs, kernelcaches, IM4P/IM4P payloads, device
  trees, userland, keys or certificates. `third_party/xnu/` is fetched, not committed.
- **No fraud against Apple's servers.** Do not add code whose purpose is to impersonate an Apple
  device *to Apple's servers* (an activation record, an online challenge, `albert.apple.com` or
  the like). Nothing the image runs talks to an Apple server; an IPSW is downloaded from Apple's
  public download server only at the author's request (`docs/ipsw.md`).
- **Security relaxations only under the permissive development profile** ([ADR 0019](docs/decisions/0019-permissive-development-profile.md)).
  On the macOS route a security subsystem may be made permissive, stood in for or skipped when it
  stands between the boot and a visible result, and only: in the macOS kernel variant, under
  `dtv_permissive=1` (or an explicit option of an image recipe), never in the default build or on
  the tvOS route; with a kernel line `dtv: … permissive (ADR 0019)` and the boot tag
  `security=PERMISSIVE-ADR0019`; with its row in [`docs/security-debt.md`](docs/security-debt.md),
  added in the same commit, and the test that will raise it. They are raised one at a time once
  the first visible result is proved. ADR 0015 and ADR 0017 are rows of that table.
- **Do not invent hardware facts.** Every address, IRQ or register claim must be traceable to
  `docs/hardware/pi5.md`, the Raspberry Pi DTS, a datasheet, or a captured serial log.
- **Do not break the patch model.** Kernel changes go in `patches/`, one logical change per
  patch, exported with `git format-patch`.
- **Do not run destructive commands on hardware.** No `dd` to a boot disk without an explicit
  human confirmation. No flashing, no EEPROM writes, no `rm -rf` on mounted volumes.
- **QEMU before hardware.** If a change cannot be tested under QEMU, say so and list the exact
  hardware test.

## Watch the neighbours

Check regularly what [Pectin](https://github.com/Cosmo/pectin) **and**
[Project Malum](https://github.com/Cam396/ProjectMalum) have done: at the start of a session when the
last check is more than two days old, and always before starting a driver or a subsystem.
The method and the last commit read of each are in
[`docs/neighbours-watch.md`](docs/neighbours-watch.md); update its table after each check.

## Build and test

```sh
./scripts/bootstrap.sh
source .venv/bin/activate
make check
make loader BOARD=pi5
make loader BOARD=qemu-raspi4b
make qemu                 # needs qemu-system-aarch64
```

- `make check` must pass before proposing a PR.
- New host-side Python code needs a test in `tests/`.
- New C code must build with `-Wall -Wextra -Werror` and `clang-format`.

## Style

- C11, freestanding, tabs (8 columns), `clang-format` (`.clang-format`).
- AArch64 assembly: one instruction per line, comments explain the architectural state.
- Python 3.11+, type hints, `ruff` (`.ruff.toml` via `pyproject.toml`).
- Shell: `#!/usr/bin/env bash`, `set -euo pipefail`, `shellcheck` clean.
- Markdown: one sentence per line is welcome; keep links valid for `mkdocs --strict`.

## Documentation

- **Every hardware fact** gets a row in `docs/facts.md` with a source and `A`/`B`/`C` confidence.
- A `C` fact also gets an entry in `docs/open-questions.md` with a concrete test.
- New architectural decision → `docs/decisions/NNNN-title.md` and the index.
- New hardware detail → `docs/hardware/pi5.md` and `docs/facts.md`.
- New milestone/status change → `STATUS.md`, `ROADMAP.md`, `CHANGELOG.md`.
- New research → `docs/research/YYYY-MM-DD-short-title.md`.
- If a source contradicts a fact, fix the fact and record the change in the commit.

## PRs

- Conventional Commits, DCO sign-off (`git commit -s`).
- Describe the test environment: QEMU version, board revision, EEPROM version, serial log.
- Disclose AI tools used. You are responsible for every line.
- Keep PRs small and reviewable; do not mix refactors with behavior changes.

## When unsure

Ask. A wrong register address costs days of bring-up. A question costs minutes.

## Task runner

Use `make`. There is no `justfile`; do not add a second runner.
