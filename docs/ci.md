# CI

## What CI does

| Workflow | Runs | Checks |
|---|---|---|
| `ci.yml` | push/PR | host tests, lint, docs, loader build for `pi5`, `qemu-raspi4b`, `qemu-virt`, and a QEMU `virt` smoke test with a synthetic payload (`raspi4b` is tested locally; Ubuntu 24.04 QEMU 8.2 does not expose it in the aarch64 binary) |
| `docs.yml` | push to `main` | MkDocs build + GitHub Pages deploy |
| `codeql.yml` | push/PR/weekly | Python CodeQL analysis |
| `scorecard.yml` | weekly | OpenSSF Scorecard |
| `xnu.yml` | manual | fetch XNU and apply `patches/` on Linux |

## What CI does **not** do

- It does not build XNU. That needs macOS/Xcode; see `docs/building-xnu.md`.
- It does not run on a Pi 5. Hardware tests are local or on a self-hosted runner.
- It does not download Apple IPSWs or userland.

## Adding a hardware job

A self-hosted runner on the bench's build host can run the same loop as
[Testing](testing.md), through `hil_tools/`:

```sh
make loader BOARD=pi5
make netboot
hil_tools/hil-deploy build/netboot/darwintv
hil_tools/hil run --timeout 90
```

`hil run` exits 0 when its `--expect` text (default `DarwinTV loader`) appears on the UART.
Keep the runner isolated, keep the bench's identity in the gitignored `hil_tools/hil.env`, and
never expose the UART or the TFTP server to the public internet.

## Local equivalents

```sh
make check
make loader BOARD=pi5
make loader BOARD=qemu-raspi4b
make loader BOARD=qemu-virt
make docs
make netboot
```

## Hardening

Actions are currently pinned to release tags. Pinning every `uses:` to a commit SHA is a
future hardening step; Dependabot keeps the tags current.
