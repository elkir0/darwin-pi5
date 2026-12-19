# ADR 0009 — Backport the BCM2712 work to the pinned XNU tag

- **Status:** accepted
- **Date:** 2026-11-08
- **Deciders:** DarwinTV maintainers

## Context

Apple's `xnu-8796.141.3` already ships a **BCM2837** board port:

- `pexpert/pexpert/arm64/BCM2837.h`
- `config/MASTER.arm64.bcm2837`
- `MACHINE_FLAGS_ARM64_BCM2837` and `SUPPORTED_ARM64_MACHINE_CONFIGS` in `makedefs/MakeInc.def`
- guards in `osfmk/arm64/start.s`, `osfmk/kern/startup.c`, `iokit/Kernel/IOStartIOKit.cpp`,
  `pexpert/arm/pe_serial.c`

This is the closest in-tree example of XNU on a non-Apple SoC with no Apple CPU registers and no
trust cache.

A newer prior-art branch, `tansanrao/xnu` **`xnu-on-pi`** (head `0c7ff382`, 2026-09-05), contains a
BCM2712 port (`MASTER.arm64.bcm2712`, `BCM2712.h`, `BCM2712PlatformExpert.cpp`,
`BCM2712InterruptController.cpp`, `BCM2712Serial.cpp`, `BCM2712CPU.cpp`,
`machine_routines_bcm2712.c`). It **diverges** from our pin: its merge base is `aca3bea`
(`xnu-8796.101.5`), 33 commits ahead and 2 behind `rel/xnu-8796`. It is not descended from
`xnu-8796.141.3`.

> **Correction, 2026-12-05.** The paragraph above is true of ancestry only. The fork's history
> is a chain of single-parent release snapshots, and the port's 23 commits sit on the last of
> them, `xnu-12377.121.6`; the other 10 of the 33 are the snapshots between that and
> `aca3bea`. The backport therefore carries every hunk across one kernel generation, not
> across 33 commits. The decision is unchanged; its cost is higher than it looked. See
> `docs/facts.md` ("`xnu-on-pi` base") and `docs/research/2026-12-05-xnu-on-pi-reference.md`.

That branch also:

- uses a **4 KiB** granule and explicitly says not to define `__ARM_16K_PG__`;
- uses an **IOKit** interrupt controller (`BCM2712InterruptController.cpp`), not
  `pexpert/arm/pe_gicv2.c`.

The older `xnu-on-pi5` branch is still the RPI4 port (`RPI4.h`, `pe_gicv2.c`,
`MASTER.arm64.rpi4.MacOSX`).

## Decision

1. **Stay pinned to `xnu-8796.141.3`.** It is a tag, reproducible, and matches the tvOS 16.6
   generation. Do not repin to a moving research branch.
2. **Backport the BCM2712 work** from `xnu-on-pi` as a reference, not a cherry-pick. Each patch
   must be rebased onto the pin and reviewed against Apple's `BCM2837` precedent.
3. **Keep 16 KiB pages** (`__ARM_16K_PG__`) because the tvOS userland is laid out for 16 KiB.
   Do not reuse the prior art's 4 KiB VA layout; adapt its CPU/platform code instead.
4. **Interrupt path:** start with the pexpert **GICv2** path (`pe_gicv2.c`) for the timer and
   console, because it is the smallest path to a serial boot. Evaluate the IOKit
   `BCM2712InterruptController.cpp` for full SPI/userland support; record that choice in a later
   ADR or open question.
5. **Mirror only the BCM2837 guards the Pi 5 needs:** no trust cache, no RTC wait, timer routing
   before the MMU, and the serial path. The mini-UART guard is not needed (the Pi 5 has a PL011).

## Consequences

- The kernel remains reproducible at one tag.
- The BCM2712 port is a visible, reviewable patch series rather than a second fork.
- 16 KiB pages constrain the VA layout and bootstrap mapping; the prior art's 4 KiB code cannot
  be used verbatim.
- The first interrupt implementation is deliberately minimal; a second IOKit path may replace it
  later for userland drivers.
- The `xnu-on-pi` branch is a reference, not a dependency; if it moves, our patches do not.

## Alternatives considered

- **Repin to `xnu-on-pi` head:** rejected; moving branch, different base, 4 KiB, unrelated
  commits, no tvOS alignment.
- **Fork `xnu-on-pi` as the main tree:** rejected; same reasons, plus the loader/docs/tools would
  be hidden in a 175 MB tree.
- **Adopt 4 KiB pages:** rejected for tvOS; the userland is 16 KiB. A 4 KiB kernel would need a
  different userland or a page-size translation layer.
- **IOKit GIC first:** deferred; more complete but a larger first step than the timer/console
  path. Revisit when SDHCI/display IRQs land.

> **Note, 2026-12-05.** The pexpert GICv2 path of point 4 exists: `patches/0021`
> (`pexpert/arm/pe_gicv2.c`) brings the timer's interrupt to `rtclock_intr()` for the boot CPU, and
> nothing else is enabled. It takes that interrupt as an **IRQ**, not as a FIQ: the timer stays in
> Group 0 with `FIQEn` 0, or is Group 1 in a Non-secure view, so it goes through `fleh_irq` and the
> handler of `ml_install_interrupt_handler()`, and nothing changes in osfmk. A FIQ would need the
> acknowledge and the end of interrupt written inside `sleh_fiq()`. The IOKit controller remains the
> path for drivers: it attaches where patch 0021 does and publishes the SPIs. The decision is
> unchanged.

> **Note, 2026-12-06.** The pexpert path carries more than the timer since `patches/0041`: the
> entry of the IRQ gives every shared peripheral interrupt to the handler installed for its ID,
> and `patches/0042` makes the receive interrupt of the console the first client (taken on the
> board at 18:46). A driver built into the kernel takes its own through `pe_gicv2_configure()`,
> `pe_gicv2_install()` and `pe_gicv2_enable()`. The IOKit controller stays planned (0043 in
> `docs/patches.md`): the decision is unchanged, and the SPIs work before it.
