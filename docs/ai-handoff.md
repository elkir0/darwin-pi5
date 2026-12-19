# AI handoff

You are an AI agent picking up darwin-pi5. This page tells you how to continue without guessing or
breaking the project.

## Read in this order

1. `STATUS.md` — what exists and what is blocked.
2. `docs/facts.md` — canonical facts, sources, confidence.
3. `docs/open-questions.md` — what is unknown and how to answer it.
4. `AGENTS.md` — hard rules.
5. `NEXT_TASK.md` — the mission of the next session.
6. `ARCHITECTURE.md` and `docs/boot-flow.md`.
7. `docs/patches.md` — the kernel plan.
8. [ADR 0016](decisions/0016-a-repository-for-the-macos-route.md) — what came from DarwinTV and
   what stayed there; [the two kernel roads](research/2026-12-11-two-kernel-roads.md) — the
   comparison and the path.
9. `docs/hardware/test-rig.md` — fill in the actual hardware.

## Current state in one paragraph

**Since 2026-12-19 the state is the first paragraph of `STATUS.md`.** What follows dates from 2026-12-15.

XNU `xnu-8796.141.3` plus `patches/` (0001–0119) builds with Xcode alone as the `BCM2712`
configuration of the Raspberry Pi 5 (`scripts/build-xnu.sh`), boots on a real Pi 5 to a root
shell since 2026-12-06 09:43, and carries the platform: the loader (FDT reader, ADT/boot_args,
XNU handoff), the card's SDHCI driver, Apple's HFS+ as a root, the display services in software,
the GPU through Mesa (`tools/gpu/`, gates G2a/G2b of 2026-12-08) and four CPUs. **The macOS 13.5
route is frozen at its QEMU state** (2026-12-13, [ADR 0022](decisions/0022-macos-27-on-xnu-12377-on-a-branch.md),
tag `macos-13.5-frozen`): under QEMU, on our own kernel, the login window and an open session —
the user `dtv` logged in, `WindowServer`, the Dock, the Finder, the menu bar, the desktop picture
drawn — with the walls Q120 to Q129 answered and Q130 (memory pressure) open; on the board, the
route stands at a root of macOS 13.5 out of the card to a shell (2026-12-11, 05:52) and twenty
boot tasks stopping at `EndpointSecurity` (06:13): no frame on HDMI from macOS, no GPU path
through Mesa's `v3d`, no USB input, and the image (`root-mac-v54.img`) finished by hand rather
than by the recipe. The relaxations in force are the permissive development profile of
[ADR 0019](decisions/0019-permissive-development-profile.md) (`dtv_permissive=1`, macOS variant
only, implemented from patch 0106), each a row of [the security debt](security-debt.md). **The
next route is macOS 27.2.1 (26B131) on `xnu-12377.121.6`, on the branch `macos-27`** (kernel
branch `darwintv-12377`); its first steps are ADR 0022's Consequences, and the analysis is
[the next-route note](research/2026-12-13-next-route-macos-27.md). Read
[the M5 note](research/2026-12-11-m5-macos-beyond-endpointsecurity.md) first for how the QEMU
state was reached; `scripts/mkroot-macos.sh` with `python -m tools.qemuboot` is how to reproduce
it. The tvOS route stayed with DarwinTV, which is paused; Q40 stays with DarwinTV.

On the `macos-27` branch, a boot's `os_log` is read **after** the boot, out of QEMU's RAM file:
`python -m tools.qemuboot card … --keep-ram` keeps it, then
`scripts/harvest-boot.sh --ram NAME.ram.img --meta NAME.meta.txt --out DIR [--paths FILE] [--uuidtext STORE]`
carves the card's root partition out of it (sparse; mounted read-only through a shadow file so the journal is
replayed into the shadow), copies the chosen guest paths out, and lays the guest's log store out as a
`.logarchive` (`python -m tools.qemuboot harvest` / `logarchive`) that the host's `/usr/bin/log show --archive`
prints; `python -m tools.uuidtext build --root OS --root CRYPTEX --cache DYLD_DIR --out STORE` generates the
format-string store that composes the messages from macOS's own files (`lookup` reads one string back), merged
with `--uuidtext`. The lab's `boot-card.sh` runs the harvest with `HARVEST=1`.

## Hard rules (short version, from `AGENTS.md`)

- **Never commit Apple binaries.** No IPSWs, DMGs, kernelcaches, IM4P/IM4P payloads, device
  trees, userland, keys or certificates. `third_party/xnu/` is fetched, not committed.
- **No fraud against Apple's servers.** Nothing the image runs talks to an Apple server; an IPSW
  is downloaded from Apple's public download server only at the author's request.
- **Security relaxations only under the permissive development profile of ADR 0019** (the macOS
  kernel variant, `dtv_permissive=1`, a `dtv: … permissive (ADR 0019)` line, the tag
  `security=PERMISSIVE-ADR0019`, and a row in `docs/security-debt.md` added in the same commit),
  as [ADR 0019](decisions/0019-permissive-development-profile.md) allows; they are raised one at a
  time once the first visible result is proved.
- **Do not invent hardware facts.** Every address, IRQ or register claim must be traceable to
  `docs/hardware/pi5.md`, the Raspberry Pi DTS, a datasheet, or a captured serial log.
- **Do not break the patch model.** Kernel changes go in `patches/`, one logical change per
  patch, exported with `git format-patch`.
- **Do not run destructive commands on hardware.** No `dd` to a boot disk without an explicit human
  confirmation. No flashing, no EEPROM writes, no `rm -rf` on mounted volumes.
- **QEMU before hardware.** If a change cannot be tested under QEMU, say so and list the exact
  hardware test.

## The bench

The bench is a Pi 5 (the card of macOS in its slot since 2026-12-11; the owner's NAS card, NasPi,
is out of the board), a PiKVM that serves DHCP and TFTP and captures the UART and the HDMI, and one
smart plug. `hil_tools/README.md` is the reference; `HIL_JOURNAL.md` holds every run. What an
agent must know before the first command:

- Everything that identifies the bench is in the gitignored `hil_tools/hil.env`. Never edit the
  user's `~/.ssh/config` or `~/.ssh/known_hosts`.
- The EEPROM tries the network first: whatever the PiKVM's TFTP root serves as `kernel8.img`
  replaces the card's boot. So a run starts with `./hil_tools/hil setup` and ends with the TFTP
  root emptied (`./hil_tools/hil-deploy --empty`: no `kernel8.img`, no armstub),
  `./hil_tools/hil setup --uninstall`, and the plug off (`./hil_tools/hil-power off --wait-sd 0`).
- `hil-uart` is started at least 4 s before the plug is acted on; `hil-power cycle` keeps the plug
  off for at least 3 s; `hil-power off` needs `--wait-sd 0` when an image of ours is running.
- To type into the board: `hil run --settle 4 --wait-sd 0 --send 'dtv-fork\r' --at 52`, the
  delay counting from the start of the capture. The text typed is recorded as `>> sent` lines.
- `./hil_tools/hil-deploy` with no argument deploys `build/netboot/darwintv`: always name the
  set (`./hil_tools/hil-deploy --help`).
- The card in the Pi 5 is the card of macOS (its former tvOS volumes are copied file by file in
  `~/dev/darwintv-apple/backup/card-darwintv/{BOOT,TVOS}`). A card read back after a `dd` is
  checked with `tools.cardimage --verify` **and** by comparing the files, because macOS
  auto-mounts the volumes and writes a `/.fseventsd` on the HFS+ one. Read the UART at the start of
  a session to know what is in the board.
- The loader is built at `0x80000` for the stock path of the firmware
  (`make -C bootloader BOARD=pi5 LOAD_ADDR=0x00080000 BUILD_NAME=pi5-0x80000`).
- Never run `rpi-eeprom-update` on the Pi 5 of the bench.

## Definition of done

For a code change:

- `make check` passes.
- `make loader BOARD=pi5`, `BOARD=qemu-raspi4b`, and `BOARD=qemu-virt` build.
- New host code has a test; new C code is `clang-format` clean and builds with `-Werror`.
- The change is documented in `CHANGELOG.md`; a milestone change updates `ROADMAP.md`.

For a fact/research change:

- A row in `docs/facts.md` with source and confidence.
- If the fact is `C`, an entry in `docs/open-questions.md` with a test.
- If it is a decision, an ADR in `docs/decisions/`.

## How to answer a question

1. Check `docs/facts.md` first.
2. Check `docs/open-questions.md` — someone may have tried it.
3. Check the notes under `docs/research/`: another port may have solved it.
4. Prefer a primary source: DTS line, datasheet, XNU source, measured serial log, inspected file.
5. If you cannot answer, add/keep it in `docs/open-questions.md` with a concrete test. Do not
   invent a number to "unblock" yourself.
6. If a source contradicts a fact, fix the fact and note the contradiction in the commit.

## Where to write

- New research: `docs/research/YYYY-MM-DD-short-title.md`, and a line in the navigation of
  `mkdocs.yml`.
- New fact: `docs/facts.md`.
- New unknown: `docs/open-questions.md`.
- New decision: `docs/decisions/NNNN-title.md` and the index.
- New hardware detail: `docs/hardware/pi5.md` + `docs/facts.md`.
- A run on the bench: `HIL_JOURNAL.md`.
- New milestone/status change: `STATUS.md`, `ROADMAP.md`, `CHANGELOG.md`.

## Testing protocol

- L0: `pytest`, `ruff`, `shellcheck`, `clang-format`, `mkdocs --strict` (`make check`).
- L1: QEMU `virt` with the `BCM2712` kernel: the shell of `tools/init/rootfs.img` is the
  regression test of the kernel (`docs/building-xnu.md`).
- L2: Pi 5 over TFTP, UART capture, power cycle (`docs/network-boot.md`).
- L3: driver-specific hardware runs, batched, with logs.
- L4: a graphical macOS (`WindowServer`), milestone only.

See `docs/testing.md` for the exact commands.

## Safety and legal

- 3.3 V only on the debug connector; no VCC.
- Keep a known-good payload slot and a bootable SD fallback.
- Do not distribute Apple firmware/userland; see `NOTICE`, `THIRD_PARTY_LICENSES.md`,
  `docs/ipsw.md`. Nothing the image runs talks to an Apple server.
- Nothing here is legal advice.

## If you are stuck

Record the question in `docs/open-questions.md`, state what you tried, and leave the repo in a
building state. A precise unknown is more useful than a confident guess.
After five boots that fail on the same panic or the same hang, stop patching blind: compare
with the Linux sources of the Pi 5 and with the reference ports, instrument, and write it down.
